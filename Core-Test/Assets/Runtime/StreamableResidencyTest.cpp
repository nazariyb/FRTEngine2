// The streamable manager's second half (Assets/Runtime/StreamableManager.h, CpuDataPool.h; AssetManager-Design §6.7, §8.5,
// §8.7, §8.9, §8.11, §9.1; M6 decisions 20, 23, 24, 37; piece G6, G6b) over the fake catalog, provider and I/O backend and
// the test asset types (FakeCatalog.h, TestAssetTypes.h). Invariants:
// - V10's Reloading row (decision 37): a held Ready asset whose asset changes reloads as a shadow load at High while its
//   old payload serves (across waits too), and the full Pump's step 7 swaps the new payload into the same slot -
//   ContentVersion + 1, one Reloaded change, the old payload unloaded - moving the owner's hard references to the closure
//   its asset now has; a failed reload keeps the old payload and logs LOAD001 once; a changed asset still loading, or Failed
//   and held, loads again in place; an asset that went or became another type is never decoded into its old slot (whose
//   type columns are fixed): the load fails once, and the next request after release makes the slot again.
// - The CpuData pool (§8.7): slots are charged when they publish; Cached slots are evicted by (priority, last-used frame,
//   reload cost); budget trims ignore SoftCacheMinFrames, opportunistic ones wait for it; the full Pump evicts over budget,
//   a nested wait never does; the TLSF high-water mark is only noted inside the allocation and trims in the next Pump.
// - Admission (decision 20): a Background or Normal request made over budget is held with no pin, so the eviction that
//   admits it can run (even on its own dependency), unless it starts no load (Ready or loading already); two held requests
//   share a reserved Queued slot, and cancelling the first leaves the load to the second (V17's Queued row); a reserved
//   slot whose asset changed type or went fails at admission, so its request completes; a phase's end escalates and so
//   ends within 1 s.
// - The barrier (§6.7 as amended, decisions 23, 24; V10's Unbound row): ReleaseImage unloads the image's payloads with
//   their type's code and points their slots - placeholders included - at the Unbound sentinel; the resume frees what
//   nothing holds, loads again in place what its type is back for (Reloaded) - judged by its own types, its closure then
//   taken from the module loaded now, a transient from what it was registered with - and leaves the rest Unbound with one
//   LOAD001 saying why; no walk starts an Unbound slot whose type is gone, a reserved one included; the image's callbacks are
//   destroyed, the ModuleAssets set cleared, loads in flight issued again; an empty-image barrier at a first module load is
//   one barrier too (M5's N6); Debug asserts on a typed read of an Unbound slot and on a Global set holding a request from
//   the image.
// - Frame-scope waits (decision 6's exit wait, §8.11): each round is a full Pump, so undelivered changes, queued reloads
//   and swaps drain inside one and IsIdle can hold; deterministic mode finishes every load in issue order within it.
// - The diagnostics: ExplainResidency names the sets, requests and owners that hold a slot and since which frame, DumpLoaded
//   lists bytes and sets, the leak report names first requesters and sets.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <source_location>
#include <thread>
#include <vector>

#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Log/LogCapture.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/Manager/LoadSet.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "BuildConfig.h"
#include "Memory/MemoryPool.h"
#include "Platform/ModuleRelease.h"

using namespace frt;
using namespace frt::assets;
using test::CFakeIoBackend;
using test::CStreamableTestWorld;
using test::SStreamableWorldDesc;
using test::TestId;


// One data type in two builds of a module (decision 26's base -> layout): the first has a field of a nested struct, the
// second, under the same name, has not.
namespace streamabletest
{
struct SNested
{
	int32 Value = 1;
};


struct SItemV1
{
	SNested Inner;
};


struct SItemV2
{
	int32 Count = 2;
};
}


FRT_DECLARE_TYPE(streamabletest::SNested, "StreamableTest.Nested");
FRT_DECLARE_TYPE(streamabletest::SItemV1, "StreamableTest.Item");
FRT_DECLARE_TYPE(streamabletest::SItemV2, "StreamableTest.Item");

FRT_REFLECT_STRUCT(streamabletest::SNested)
	FRT_FIELD(Value)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(streamabletest::SItemV1)
	FRT_FIELD(Inner)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(streamabletest::SItemV2)
	FRT_FIELD(Count)
FRT_REFLECT_END()


namespace
{
uint32 CountLines (const test::CLogCapture& Capture, FStringView Needle)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Needle) ? 1u : 0u;
	}
	return count;
}

FString Repeat (uint32 Count, char Ch)
{
	FString text;
	for (uint32 i = 0u; i < Count; ++i)
	{
		text += Ch;
	}
	return text;
}

uint32 CountChanges (std::span<const SStreamableChange> Changes, EAssetChange Change)
{
	return static_cast<uint32>(std::count_if(
		Changes.begin(), Changes.end(), [&] (const SStreamableChange& Entry) { return Entry.Change == Change; }));
}

SStreamableWorldDesc ManualDev ()
{
	SStreamableWorldDesc desc;
	desc.Mode = CFakeIoBackend::EMode::ManualStep;
	desc.bProvider = true;
	return desc;
}

// Pumps the manager's waits (no frame) until Done holds, at most 10 s. A bare predicate escalates no request.
bool WaitFor (CStreamableTestWorld& World, TFunctionRef<bool()> Done)
{
	return World.Get().PumpUntil(Done, 10.0);
}

// The read of Count groups reached the fake (ManualStep).
bool WaitForReads (CStreamableTestWorld& World, uint32 Count)
{
	return WaitFor(World, [&] { return World.Fake.GetPendingGroupCount() >= Count; });
}

CStreamableHandle RequestOne (
	CStreamableTestWorld& World,
	SAssetId64 Id,
	ELoadPriority Priority = ELoadPriority::Normal)
{
	return World.Get().Request(std::span<const SAssetId64>(&Id, 1u), Priority);
}

// A request at its own priority, completed by bare waits (WaitUntilComplete would escalate it to High).
CStreamableHandle LoadAt (CStreamableTestWorld& World, SAssetId64 Id, ELoadPriority Priority)
{
	CStreamableHandle handle = RequestOne(World, Id, Priority);
	EXPECT_TRUE(WaitFor(World, [&] { return handle.IsComplete(); }));
	return handle;
}

// A request over the ManualStep fake: its read completed by hand, then waited for.
CStreamableHandle LoadManual (CStreamableTestWorld& World, SAssetId64 Id)
{
	CStreamableHandle handle = RequestOne(World, Id);
	EXPECT_TRUE(WaitForReads(World, 1u));
	World.Fake.CompleteAll();
	EXPECT_TRUE(handle.WaitUntilComplete(10.0));
	return handle;
}

const SStreamableChange* FindChange (std::span<const SStreamableChange> Changes, HAsset Slot, EAssetChange Change)
{
	const auto it = std::find_if(
		Changes.begin(), Changes.end(),
		[&] (const SStreamableChange& Entry) { return Entry.Slot == Slot && Entry.Change == Change; });
	return it != Changes.end() ? &*it : nullptr;
}
}


// ---------------- V10's Reloading row: the shadow load and the swap (decision 37) ----------------

// A held Ready asset whose asset changes reloads as a shadow load at High: the old payload serves - the same slot,
// ContentVersion and raw pointer - while the reload reads, decodes and finalizes, a wait included; the full Pump's step 7
// swaps the new payload into the same slot (ContentVersion + 1, one Reloaded change), the old payload unloaded with its
// type's code, the handle unchanged. Released afterwards, it is current again and goes Cached.
TEST(StreamableReload, AHeldAssetThatChangesSwapsItsNewPayloadIntoTheSameSlotInStepSeven)
{
	CStreamableTestWorld world(ManualDev());
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "v1" });
	CStreamableHandle held = LoadManual(world, a);
	const HAsset slot = held.GetSlot();
	ASSERT_EQ(world.TextOf(slot), "v1");
	const void* const before = assets::detail::GetPayload(slot);
	world.Pump();
	const uint32 ensures = world.Provider.Ensures;

	world.SetChunks(a, { "v2" });
	world.Republish(a);
	world.Catalog.MarkChanged(a);
	world.Pump();
	ASSERT_GT(world.Provider.Ensures, ensures) << "the reload ensured its values";
	EXPECT_EQ(world.Provider.EnsurePriorities.back(), ELoadPriority::High) << "re-requested at High";
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slot), "v1") << "the old payload serves while the reload reads";
	EXPECT_FALSE(world.Get().IsIdle()) << "a reload in flight";
	FString explained;
	world.Get().ExplainResidency(a, explained);
	EXPECT_TRUE(explained.Contains("reloading")) << explained.CStr();

	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(world, [&] { return world.Types.Blob.Finalizes == 2u; }));
	EXPECT_EQ(assets::detail::GetPayload(slot), before) << "finalized, not swapped: a wait swaps nothing (§8.11)";
	EXPECT_EQ(assets::detail::GetContentVersion(slot), 1u);
	EXPECT_EQ(world.Types.Blob.Destroyed, 0u);

	world.Pump();
	EXPECT_EQ(held.GetSlot(), slot) << "the same slot, the same handle";
	EXPECT_EQ(world.TextOf(slot), "v2");
	EXPECT_EQ(assets::detail::GetContentVersion(slot), 2u);
	EXPECT_EQ(world.Types.Blob.Destroyed, 1u) << "the old payload, unloaded with its type's code";
	const std::span<const SStreamableChange> changes = world.Get().GetChanges();
	EXPECT_EQ(CountChanges(changes, EAssetChange::Reloaded), 1u);
	const SStreamableChange* reloaded = FindChange(changes, slot, EAssetChange::Reloaded);
	ASSERT_NE(reloaded, nullptr);
	EXPECT_EQ(reloaded->ContentVersion, 2u);
	EXPECT_EQ(reloaded->Id, a);
	EXPECT_TRUE(world.Get().IsIdle());

	held.Release();
	world.Pump();
	EXPECT_EQ(world.StateOf(slot), EAssetState::Cached) << "swapped in, it is current again: soft-cached";
}

// A reload that fails keeps the old payload and logs LOAD001 once, naming the slot (decision 37): Ready with its
// ContentVersion, no Failed and no Reloaded change. It stays marked changed: released, it is freed rather than Cached.
TEST(StreamableReload, AFailedReloadKeepsTheOldPayloadAndLogsOnce)
{
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "v1" });
	CStreamableHandle held = RequestOne(world, a);
	ASSERT_TRUE(held.WaitUntilComplete(10.0));
	const HAsset slot = held.GetSlot();
	world.Pump();
	test::CLogCapture capture;

	world.SetChunks(a, { "fail-decode v2" });
	world.Republish(a);
	world.Catalog.MarkChanged(a);
	std::vector<SStreamableChange> changes;
	for (uint32 frame = 0u; frame < 50u && CountLines(capture, "LOAD001") == 0u; ++frame)
	{
		world.Pump();
		changes.insert(changes.end(), world.Get().GetChanges().begin(), world.Get().GetChanges().end());
		(void)world.Get().PumpUntil([&] { return world.Types.Blob.Decodes >= 2u; }, 1.0);
	}
	world.Pump();
	changes.insert(changes.end(), world.Get().GetChanges().begin(), world.Get().GetChanges().end());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	EXPECT_EQ(CountLines(capture, "its reload failed"), 1u);
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slot), "v1") << "the old payload stays";
	EXPECT_EQ(assets::detail::GetContentVersion(slot), 1u);
	EXPECT_EQ(CountChanges(changes, EAssetChange::Failed), 0u);
	EXPECT_EQ(CountChanges(changes, EAssetChange::Reloaded), 0u);
	EXPECT_TRUE(world.Get().IsIdle());

	held.Release();
	world.Pump();
	EXPECT_FALSE(world.Table.IsLive(slot)) << "stale: freed, not Cached";
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unloaded), 1u);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
}

// A changed asset that is still loading loads again in place - its read in flight cancelled, a new LoadEpoch, the new data
// published once (Published, not Reloaded) - and a held Failed slot whose asset changed loads again in the Pump that
// drained the change, with no new request (V10: Failed retried after a change).
TEST(StreamableReload, ALoadingAssetThatChangesLoadsAgainAndAHeldFailedOneRetriesAtOnce)
{
	CStreamableTestWorld world(ManualDev());
	const SAssetId64 a = TestId(1u);
	const SAssetId64 b = TestId(2u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "v1" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "fail-decode" });

	CStreamableHandle loading = RequestOne(world, a);
	const HAsset slotA = loading.GetSlot();
	ASSERT_TRUE(WaitForReads(world, 1u));
	const uint32 epoch = world.Table.GetLoadEpoch(slotA);
	world.SetChunks(a, { "v2" });
	world.Republish(a);
	world.Catalog.MarkChanged(a);
	world.Pump();
	EXPECT_GT(world.Table.GetLoadEpoch(slotA), epoch) << "it loads again";
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(loading.WaitUntilComplete(10.0));
	EXPECT_EQ(world.TextOf(slotA), "v2");
	EXPECT_EQ(world.Types.Blob.Decodes, 1u) << "the cancelled read was never decoded";
	world.Pump();
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Published), 1u);
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Reloaded), 0u);
	EXPECT_EQ(world.Fake.ViolationCount(), 0u);

	CStreamableHandle failed = LoadManual(world, b);
	const HAsset slotB = failed.GetSlot();
	ASSERT_EQ(world.StateOf(slotB), EAssetState::Failed);
	world.SetChunks(b, { "fixed" });
	world.Republish(b);
	world.Catalog.MarkChanged(b);
	world.Pump();
	EXPECT_NE(world.StateOf(slotB), EAssetState::Failed) << "held: loading again at once";
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(slotB) == EAssetState::Ready; }));
	EXPECT_EQ(world.TextOf(slotB), "fixed");
	EXPECT_EQ(failed.GetSlot(), slotB);
}

// HasFailures is about what a request holds: once every asset that failed has loaded in its slot after all, a completed request
// has none. It is complete all the while and its callback does not run again. An asset that was loaded and fails on a reload goes
// on with its payload, which is no failure of the request.
TEST(StreamableReload, ACompletedRequestHasNoFailuresOnceAllItHoldsIsLoaded)
{
	CStreamableTestWorld world(ManualDev());
	const SAssetId64 ids[] = { TestId(1u), TestId(2u), TestId(3u) };
	world.AddAsset(ids[0], test::STestAssetTypes::BlobIndex, { "good" });
	world.AddAsset(ids[1], test::STestAssetTypes::BlobIndex, { "fail-decode" });
	world.AddAsset(ids[2], test::STestAssetTypes::BlobIndex, { "fail-decode" });
	uint32 runs = 0u;
	CStreamableHandle handle = world.Get().Request(ids);
	handle.OnComplete([&] (CStreamableHandle&) { ++runs; });
	ASSERT_TRUE(WaitForReads(world, 3u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(handle.WaitUntilComplete(10.0));
	world.Pump();
	EXPECT_TRUE(handle.HasFailures());
	EXPECT_EQ(runs, 1u);

	// The asset's data changes, and its slot has loaded it, or refused it, when this returns.
	const auto change = [&] (SAssetId64 Id, FStringView Text)
	{
		const uint32 decodes = world.Types.Blob.Decodes;
		world.SetChunks(Id, { FString(Text) });
		world.Republish(Id);
		world.Catalog.MarkChanged(Id);
		world.Pump();
		EXPECT_TRUE(WaitForReads(world, 1u));
		EXPECT_TRUE(handle.IsComplete());
		world.Fake.CompleteAll();
		EXPECT_TRUE(WaitFor(world, [&] { return world.Types.Blob.Decodes > decodes; }));
		for (uint32 frame = 0u; frame < 1000u && !world.Get().IsIdle(); ++frame)
		{
			world.Pump();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		EXPECT_TRUE(world.Get().IsIdle());
		world.Pump();
		EXPECT_TRUE(handle.IsComplete());
	};
	change(ids[1], "fixed");
	EXPECT_EQ(world.TextOf(handle.GetSlot(1u)), "fixed");
	EXPECT_TRUE(handle.HasFailures()) << "the third still failed";
	change(ids[2], "fixed too");
	EXPECT_EQ(world.TextOf(handle.GetSlot(2u)), "fixed too");
	EXPECT_FALSE(handle.HasFailures());
	change(ids[0], "fail-decode");
	EXPECT_EQ(world.TextOf(handle.GetSlot(0u)), "good");
	EXPECT_FALSE(handle.HasFailures());
	EXPECT_EQ(runs, 1u);
	EXPECT_EQ(world.Fake.ViolationCount(), 0u);
}

// A slot's type columns are fixed: an asset that becomes another type while its slot reads is never decoded by the type the
// slot was made as - the restarted load fails before it reads, once, with LOAD001, and its request completes with failures
// - and the slot stays marked changed, so once released it is freed (not kept Failed) and the next request makes it again
// from the catalog and loads the new type.
TEST(StreamableReload, AnAssetRetypedWhileItsSlotReadsFailsOnceAndTheNextRequestLoadsTheNewType)
{
	CStreamableTestWorld world(ManualDev());
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "a blob" });
	test::CLogCapture capture;
	CStreamableHandle loading = RequestOne(world, a);
	const HAsset slot = loading.GetSlot();
	ASSERT_TRUE(WaitForReads(world, 1u));

	world.SetChunks(a, { "now a model" });
	world.Catalog.Add(
		a, test::STestAssetTypes::ModelIndex, reflect::InvalidTypeId,
		FString::Format("/Project/Test/{:016x}", a.Value));
	world.Republish(a);
	world.Catalog.MarkChanged(a);
	world.Pump();   // step 2: the change restarts the load, which fails before it reads
	ASSERT_TRUE(WaitFor(world, [&] { return loading.IsComplete(); }));
	EXPECT_TRUE(loading.HasFailures());
	EXPECT_EQ(world.StateOf(slot), EAssetState::Failed);
	EXPECT_EQ(world.Types.Blob.Decodes, 0u) << "the cancelled read was never decoded";
	EXPECT_EQ(world.Types.Model.Decodes, 0u) << "never decoded into a blob slot";
	EXPECT_EQ(CountLines(capture, "cannot hold"), 1u);

	loading.Release();
	world.Pump();
	EXPECT_FALSE(world.Table.IsLive(slot)) << "marked changed: freed at zero refs";
	CStreamableHandle again = RequestOne(world, a);
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(again.WaitUntilComplete(10.0));
	EXPECT_FALSE(again.HasFailures());
	EXPECT_EQ(world.Table.GetAssetType(again.GetSlot()), test::STestAssetTypes::ModelIndex)
		<< "made again with its new type";
	EXPECT_EQ(world.TextOf(again.GetSlot()), "now a model");
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
}

// A reload pins the closure its asset now has (§9.1): an owner whose changed record names another hard dependency makes
// and pins it before the swap; after the swap the owner's payload and private ref name the new dependency, the reload's
// pins are gone, and the old dependency, held by nothing, drops to the soft cache.
TEST(StreamableReload, AReloadPinsItsNewClosureAndTheSwapMovesTheOwnersHardReferences)
{
	CStreamableTestWorld world;
	const SAssetId64 owner = TestId(1u);
	const SAssetId64 first = TestId(2u);
	const SAssetId64 second = TestId(3u);
	world.AddAsset(
		owner, test::STestAssetTypes::ModelIndex, { FString::Format("model hard {}", test::TestGuid(2u).ToString()) });
	world.AddAsset(first, test::STestAssetTypes::BlobIndex, { "first" });
	world.AddAsset(second, test::STestAssetTypes::BlobIndex, { "second" });
	world.Catalog.AddHardDependency(owner, first);
	CStreamableHandle held = RequestOne(world, owner);
	ASSERT_TRUE(held.WaitUntilComplete(10.0));
	const HAsset ownerSlot = held.GetSlot();
	const HAsset firstSlot = world.Table.Find(first);
	ASSERT_EQ(world.CountOf(firstSlot, ESlotCount::Private), 1u);
	world.Pump();

	world.SetChunks(owner, { FString::Format("model hard {}", test::TestGuid(3u).ToString()) });
	world.Republish(owner);
	world.Catalog.Remove(owner);
	world.Catalog.Add(
		owner, test::STestAssetTypes::ModelIndex, reflect::InvalidTypeId,
		FString::Format("/Project/Test/{:016x}", owner.Value));
	world.Catalog.AddHardDependency(owner, second);
	world.Catalog.MarkChanged(owner);
	world.Pump();
	const HAsset secondSlot = world.Table.Find(second);
	ASSERT_TRUE(secondSlot.IsValid()) << "the reload's walk made its new dependency";
	EXPECT_GE(world.CountOf(secondSlot, ESlotCount::InFlight), 1u) << "pinned by the reload";
	ASSERT_TRUE(WaitFor(world, [&] { return world.Types.Model.Finalizes == 2u; }));
	EXPECT_TRUE(world.TextOf(ownerSlot).Contains(test::TestGuid(2u).ToString())) << "not swapped before step 7";

	world.Pump();
	EXPECT_TRUE(world.TextOf(ownerSlot).Contains(test::TestGuid(3u).ToString()));
	const auto* model = static_cast<const test::STestModel*>(assets::detail::GetPayload(ownerSlot));
	ASSERT_EQ(model->Deps.size(), 1u);
	EXPECT_EQ(model->Deps[0], secondSlot);
	EXPECT_TRUE(model->bDepsSettled) << "its new dependency first";
	EXPECT_EQ(world.CountOf(secondSlot, ESlotCount::Private), 1u) << "the owner's private ref moved with the swap";
	EXPECT_EQ(world.CountOf(secondSlot, ESlotCount::InFlight), 0u) << "the reload's pins are gone";
	EXPECT_EQ(world.CountOf(firstSlot, ESlotCount::Private), 0u);
	world.Pump();
	EXPECT_EQ(world.StateOf(firstSlot), EAssetState::Cached) << "the old dependency, held by nothing";
}


// ---------------- The CpuData pool: charges and eviction (§8.7) ----------------

// §8.7's eviction order over Cached slots: the lower load priority first, then the longest unused (last-used frame), then
// the cheapest to load again (the test types' reload cost: the payload's text length). Budget trims ignore
// SoftCacheMinFrames (here 120 frames: none of them is that old).
TEST(StreamableEviction, TrimsEvictByPriorityThenLastUsedFrameThenReloadCost)
{
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);   // Normal, cached first
	const SAssetId64 b = TestId(2u);   // Background, cached last
	const SAssetId64 c = TestId(3u);   // Background, cached first, costly
	const SAssetId64 d = TestId(4u);   // Background, cached first, cheap
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "aaaa" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "bb" });
	world.AddAsset(c, test::STestAssetTypes::BlobIndex, { "cccccc" });
	world.AddAsset(d, test::STestAssetTypes::BlobIndex, { "d" });
	{
		CStreamableHandle ha = LoadAt(world, a, ELoadPriority::Normal);
		CStreamableHandle hc = LoadAt(world, c, ELoadPriority::Background);
		CStreamableHandle hd = LoadAt(world, d, ELoadPriority::Background);
		CStreamableHandle hb = LoadAt(world, b, ELoadPriority::Background);
		ha.Release();
		hc.Release();
		hd.Release();
		world.Pump();
		world.Pump();
	}
	world.Pump();
	CCpuDataPool& pool = GetCpuDataPool(world.Get());
	ASSERT_EQ(world.Get().GetStats().SoftCacheCount, 4u);
	EXPECT_EQ(pool.GetSoftCacheBytes(), 13u) << "each charged with the bytes its payload keeps";

	const SAssetId64 ids[] = { a, b, c, d };
	std::vector<SAssetId64> order;
	for (uint32 i = 0u; i < 4u; ++i)
	{
		EXPECT_GT(pool.Trim(1u, ETrimReason::Budget), 0u);
		for (const SAssetId64 id : ids)
		{
			if (!assets::detail::FindResident(id).IsValid() && std::find(order.begin(), order.end(), id) == order.end())
			{
				order.push_back(id);
			}
		}
		EXPECT_EQ(order.size(), i + 1u) << "one eviction per trim of a byte";
	}
	const std::vector<SAssetId64> expected { d, c, b, a };
	EXPECT_EQ(order, expected);
	EXPECT_EQ(world.Get().GetStats().EvictionsTotal, 4u);
	EXPECT_EQ(world.Get().GetStats().CpuDataResidentBytes, 0u);
	world.Pump();
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unloaded), 4u);
}

// SoftCacheMinFrames (5 here) applies to opportunistic trims only: they leave a slot used in the last 5 frames, and take it
// once it is older; a budget trim takes a slot cached this very frame (§8.7: pressure overrides it).
TEST(StreamableEviction, OpportunisticTrimsWaitForSoftCacheMinFramesAndBudgetTrimsDoNot)
{
	SStreamableWorldDesc desc;
	desc.SoftCacheMinFrames = 5u;
	CStreamableTestWorld world(desc);
	const SAssetId64 a = TestId(1u);
	const SAssetId64 b = TestId(2u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "older" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "newer" });
	CStreamableHandle ha = LoadAt(world, a, ELoadPriority::Normal);
	CStreamableHandle hb = LoadAt(world, b, ELoadPriority::Normal);
	ha.Release();
	world.Pump();   // a Cached in frame 1
	world.Pump();
	world.Pump();
	world.Pump();
	hb.Release();
	world.Pump();   // b Cached in frame 5
	CCpuDataPool& pool = GetCpuDataPool(world.Get());
	EXPECT_EQ(pool.Trim(~0ull, ETrimReason::Opportunistic), 0u) << "a is 4 frames unused, b 0";
	world.Pump();   // frame 6
	EXPECT_GT(pool.Trim(~0ull, ETrimReason::Opportunistic), 0u);
	EXPECT_FALSE(assets::detail::FindResident(a).IsValid()) << "5 frames unused";
	EXPECT_TRUE(assets::detail::FindResident(b).IsValid()) << "1 frame unused";
	EXPECT_GT(pool.Trim(1u, ETrimReason::Budget), 0u);
	EXPECT_FALSE(assets::detail::FindResident(b).IsValid()) << "pressure overrides SoftCacheMinFrames";
}

// The pool charges a slot when it publishes and, once over budget, evicts Cached slots in the full Pump's step 8 - never in
// a nested wait (§8.11) - and the stats show the budget, the resident and soft-cache bytes and the evictions.
TEST(StreamableEviction, ThePumpEvictsTheSoftCacheOverBudgetAndANestedWaitEvictsNothing)
{
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	const SAssetId64 b = TestId(2u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { Repeat(12u, 'a') });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { Repeat(12u, 'b') });
	CCpuDataPool& pool = GetCpuDataPool(world.Get());
	CStreamableHandle ha = RequestOne(world, a);
	ASSERT_TRUE(ha.WaitUntilComplete(10.0));
	const HAsset slotA = ha.GetSlot();
	EXPECT_EQ(pool.GetCharge(slotA), 12u);
	EXPECT_EQ(world.Get().GetStats().CpuDataResidentBytes, 12u);
	pool.SetBudgetBytes(18u);
	ha.Release();
	world.Pump();
	EXPECT_EQ(world.StateOf(slotA), EAssetState::Cached) << "under budget: it stays";
	EXPECT_EQ(world.Get().GetStats().SoftCacheBytes, 12u);

	CStreamableHandle hb = RequestOne(world, b);
	ASSERT_TRUE(hb.WaitUntilComplete(10.0));
	EXPECT_TRUE(pool.IsOverBudget());
	(void)world.Get().PumpUntil([] { return false; }, 0.02);
	EXPECT_EQ(world.StateOf(slotA), EAssetState::Cached) << "a wait never evicts";
	world.Pump();
	EXPECT_FALSE(world.Table.IsLive(slotA)) << "the Pump's step 8 evicts over budget";
	EXPECT_EQ(world.StateOf(hb.GetSlot()), EAssetState::Ready) << "a held slot is never evicted";
	const SStreamingStats stats = world.Get().GetStats();
	EXPECT_EQ(stats.EvictionsTotal, 1u);
	EXPECT_EQ(stats.CpuDataResidentBytes, 12u);
	EXPECT_EQ(stats.CpuDataBudgetBytes, 18u);
	EXPECT_EQ(stats.SoftCacheBytes, 0u);
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unloaded), 1u);
}

// §8.7's high-water mark: when the watched TLSF pool passes it, the callback only notes it - nothing is evicted inside the
// allocation, so raw payload pointers stay valid - and the next full Pump's CpuData tick trims the soft cache, under budget
// as it is, until the pool is below the mark again or the soft cache is empty (here: empty, the trims free no TLSF).
TEST(StreamableEviction, TheHighWaterMarkTrimsTheSoftCacheInTheNextPumpNotInsideTheAllocation)
{
	memory::CMemoryPool tlsf(4ull * 1024u * 1024u);
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	const SAssetId64 b = TestId(2u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "aaaa" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "bbbb" });
	{
		CStreamableHandle ha = LoadAt(world, a, ELoadPriority::Normal);
		CStreamableHandle hb = LoadAt(world, b, ELoadPriority::Normal);
	}
	world.Pump();
	ASSERT_EQ(world.Get().GetStats().SoftCacheCount, 2u);
	CCpuDataPool& pool = GetCpuDataPool(world.Get());
	ASSERT_FALSE(pool.IsOverBudget());
	pool.WatchHighWater(&tlsf, 64u * 1024u);

	void* const block = tlsf.Allocate(100u * 1024u);
	ASSERT_NE(block, nullptr);
	EXPECT_TRUE(pool.IsHighWaterPending());
	EXPECT_EQ(world.Get().GetStats().SoftCacheCount, 2u) << "nothing evicted inside the allocation";
	world.Pump();
	EXPECT_FALSE(pool.IsHighWaterPending());
	EXPECT_EQ(world.Get().GetStats().SoftCacheCount, 0u);
	EXPECT_EQ(world.Get().GetStats().EvictionsTotal, 2u);
	tlsf.Free(block);
	pool.WatchHighWater(nullptr, 0u);
}


// ---------------- Admission (decision 20) ----------------

// A Background request made while the pool is over budget is held: no closure walked, no pin, its dependency untouched, a
// reserved slot for its root - so the step-8 eviction that brings the pool under budget may evict that very dependency;
// the request is admitted in the same tick and its walk makes the dependency again.
TEST(StreamableAdmission, ABackgroundRequestHeldByAdmissionPinsNothingSoTheEvictionThatAdmitsItRuns)
{
	CStreamableTestWorld world;
	const SAssetId64 owner = TestId(1u);
	const SAssetId64 dep = TestId(2u);
	const SAssetId64 filler = TestId(3u);
	world.AddAsset(
		owner, test::STestAssetTypes::ModelIndex, { FString::Format("model hard {}", test::TestGuid(2u).ToString()) });
	world.AddAsset(dep, test::STestAssetTypes::BlobIndex, { Repeat(12u, 'd') });
	world.AddAsset(filler, test::STestAssetTypes::BlobIndex, { Repeat(12u, 'f') });
	world.Catalog.AddHardDependency(owner, dep);
	CCpuDataPool& pool = GetCpuDataPool(world.Get());
	CStreamableHandle held = RequestOne(world, filler, ELoadPriority::High);
	ASSERT_TRUE(held.WaitUntilComplete(10.0));
	{
		CStreamableHandle once = RequestOne(world, dep, ELoadPriority::High);
		ASSERT_TRUE(once.WaitUntilComplete(10.0));
	}
	const HAsset depSlot = world.Table.Find(dep);
	pool.SetBudgetBytes(pool.GetResidentBytes() - 1u);
	ASSERT_TRUE(pool.IsOverBudget());

	CStreamableHandle level = RequestOne(world, owner, ELoadPriority::Background);
	EXPECT_FALSE(level.IsComplete());
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 1u);
	EXPECT_EQ(world.Get().GetStats().AdmissionWaitsTotal, 1u);
	const HAsset ownerSlot = level.GetSlot();
	ASSERT_TRUE(ownerSlot.IsValid()) << "a reserved slot for its root";
	EXPECT_EQ(world.StateOf(ownerSlot), EAssetState::Queued);
	EXPECT_EQ(world.CountOf(depSlot, ESlotCount::InFlight), 0u) << "held: no pin on its closure";
	EXPECT_EQ(world.Types.Model.Decodes, 0u);

	world.Pump();   // step 1: the dependency goes Cached; step 8: over budget, evicted; then the request is admitted
	EXPECT_FALSE(world.Table.IsLive(depSlot)) << "the dependency the held request wants was evictable";
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 0u);
	EXPECT_EQ(world.Get().GetStats().EvictionsTotal, 1u);
	ASSERT_TRUE(WaitFor(world, [&] { return level.IsComplete(); }));
	EXPECT_FALSE(level.HasFailures());
	EXPECT_EQ(level.GetSlot(), ownerSlot) << "the reserved slot loaded";
	EXPECT_EQ(world.Types.Blob.Decodes, 3u) << "the filler, the dependency, and the dependency again";
	const HAsset newDep = world.Table.Find(dep);
	EXPECT_NE(newDep, depSlot);
	EXPECT_EQ(world.StateOf(newDep), EAssetState::Ready);
}

// Decision 20 throttles loads: over budget, a Normal request for an asset that is Ready already, or loading for a request
// admitted before, starts nothing and adds nothing, so it is admitted at once - the Ready one completes in the call, like
// any request of a resident asset, and its callback runs in the next Pump; one for an asset that would load, or for a
// Cached one (reviving it would keep the eviction that admits requests from taking it), is held.
TEST(StreamableAdmission, ARequestThatStartsNoLoadIsAdmittedOverBudgetAndOneThatWouldLoadIsHeld)
{
	CStreamableTestWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
	const SAssetId64 ready = TestId(1u);
	const SAssetId64 loading = TestId(2u);
	const SAssetId64 cached = TestId(3u);
	const SAssetId64 fresh = TestId(4u);
	world.AddAsset(ready, test::STestAssetTypes::BlobIndex, { "ready" });
	world.AddAsset(loading, test::STestAssetTypes::BlobIndex, { "loading" });
	world.AddAsset(cached, test::STestAssetTypes::BlobIndex, { "cached" });
	world.AddAsset(fresh, test::STestAssetTypes::BlobIndex, { "fresh" });
	CStreamableHandle holdsReady = LoadManual(world, ready);
	{
		CStreamableHandle once = LoadManual(world, cached);
	}
	world.Pump();
	ASSERT_EQ(world.StateOf(world.Table.Find(cached)), EAssetState::Cached);
	CStreamableHandle holdsLoading = RequestOne(world, loading, ELoadPriority::High);
	ASSERT_TRUE(WaitForReads(world, 1u));
	CCpuDataPool& pool = GetCpuDataPool(world.Get());
	pool.SetBudgetBytes(pool.GetResidentBytes() - 1u);
	ASSERT_TRUE(pool.IsOverBudget());

	CStreamableHandle forReady = RequestOne(world, ready);
	EXPECT_TRUE(forReady.IsComplete()) << "a resident asset's request completes at once";
	EXPECT_FALSE(forReady.HasFailures());
	CStreamableHandle forLoading = RequestOne(world, loading);
	EXPECT_FALSE(forLoading.IsComplete());
	CStreamableHandle forCached = RequestOne(world, cached);
	CStreamableHandle forFresh = RequestOne(world, fresh);
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 2u) << "the Cached and the new asset's";
	EXPECT_EQ(world.Get().GetStats().AdmissionWaitsTotal, 2u);

	world.Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(world, [&] { return forLoading.IsComplete(); }));
	EXPECT_EQ(world.TextOf(forLoading.GetSlot()), "loading");
	EXPECT_FALSE(forCached.IsComplete()) << "a bare wait admits nothing over budget";
	uint32 runs = 0u;
	forReady.OnComplete([&] (CStreamableHandle&) { ++runs; });
	world.Pump();
	EXPECT_EQ(runs, 1u);
}

// V17's Queued row: two requests held by admission share the reserved slot of their asset, the first its instigator;
// cancelling the first while Queued leaves the slot to the second, which is admitted once the Pump's eviction makes room
// and completes with no Failed change - its callback once, the cancelled one's never.
TEST(StreamableCancel, CancellingTheInstigatingRequestWhileQueuedLeavesTheLoadToTheOther)
{
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	const SAssetId64 filler = TestId(2u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "shared" });
	world.AddAsset(filler, test::STestAssetTypes::BlobIndex, { Repeat(12u, 'f') });
	{
		CStreamableHandle once = RequestOne(world, filler, ELoadPriority::High);
		ASSERT_TRUE(once.WaitUntilComplete(10.0));
	}
	CCpuDataPool& pool = GetCpuDataPool(world.Get());
	pool.SetBudgetBytes(pool.GetResidentBytes() - 1u);

	uint32 firstRuns = 0u;
	uint32 secondRuns = 0u;
	CStreamableHandle first = RequestOne(world, a);
	first.OnComplete([&] (CStreamableHandle&) { ++firstRuns; });
	CStreamableHandle second = RequestOne(world, a);
	second.OnComplete([&] (CStreamableHandle&) { ++secondRuns; });
	const HAsset slot = first.GetSlot();
	ASSERT_TRUE(slot.IsValid());
	EXPECT_EQ(second.GetSlot(), slot) << "one asset, one HAsset";
	EXPECT_EQ(world.StateOf(slot), EAssetState::Queued);
	EXPECT_TRUE(world.Table.GetFirstRequester(slot).File.EndsWith("StreamableResidencyTest.cpp"))
		<< "the first request instigated it";
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 2u);

	first.Cancel();
	EXPECT_TRUE(world.Table.IsLive(slot)) << "the other request still holds it";
	EXPECT_EQ(world.StateOf(slot), EAssetState::Queued);
	std::vector<SStreamableChange> changes;
	for (uint32 frame = 0u; frame < 50u && !(second.IsComplete() && secondRuns == 1u); ++frame)
	{
		world.Pump();
		changes.insert(changes.end(), world.Get().GetChanges().begin(), world.Get().GetChanges().end());
		(void)world.Get().PumpUntil([&] { return second.IsComplete(); }, 1.0);
	}
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slot), "shared");
	EXPECT_EQ(CountChanges(changes, EAssetChange::Failed), 0u);
	world.Pump();
	EXPECT_EQ(secondRuns, 1u) << "the surviving callback runs once";
	EXPECT_EQ(firstRuns, 0u) << "the cancelled one never runs";
}

// Decision 20 meets a catalog change: the reserved slots of two held requests whose assets change while they wait - one
// becomes another type, one goes - start no read and no decode when the requests are admitted; each fails once (the
// retyped one as a slot that cannot hold its asset, the removed one as unknown), so both requests complete with failures
// instead of waiting for a load nothing would start; the retyped asset, once released, loads as its new type.
TEST(StreamableAdmission, AReservedSlotWhoseAssetIsRetypedOrRemovedWhileHeldFailsAtAdmissionAndItsRequestCompletes)
{
	CStreamableTestWorld world;
	const SAssetId64 retyped = TestId(1u);
	const SAssetId64 removed = TestId(2u);
	const SAssetId64 filler = TestId(3u);
	world.AddAsset(retyped, test::STestAssetTypes::BlobIndex, { "a blob" });
	world.AddAsset(removed, test::STestAssetTypes::BlobIndex, { "removed" });
	world.AddAsset(filler, test::STestAssetTypes::BlobIndex, { Repeat(12u, 'f') });
	CStreamableHandle fill = RequestOne(world, filler, ELoadPriority::High);
	ASSERT_TRUE(fill.WaitUntilComplete(10.0));
	CCpuDataPool& pool = GetCpuDataPool(world.Get());
	pool.SetBudgetBytes(pool.GetResidentBytes() - 1u);
	CStreamableHandle heldRetyped = RequestOne(world, retyped);
	CStreamableHandle heldRemoved = RequestOne(world, removed);
	const HAsset retypedSlot = heldRetyped.GetSlot();
	const HAsset removedSlot = heldRemoved.GetSlot();
	ASSERT_EQ(world.StateOf(retypedSlot), EAssetState::Queued) << "reserved";
	ASSERT_EQ(world.StateOf(removedSlot), EAssetState::Queued) << "reserved";
	ASSERT_EQ(world.Get().GetStats().AdmissionWaiting, 2u);
	test::CLogCapture capture;

	world.SetChunks(retyped, { "now a model" });
	world.Catalog.Add(
		retyped, test::STestAssetTypes::ModelIndex, reflect::InvalidTypeId,
		FString::Format("/Project/Test/{:016x}", retyped.Value));
	world.Republish(retyped);
	world.Catalog.Remove(removed);
	world.Catalog.MarkChanged(retyped);
	world.Catalog.MarkChanged(removed);
	const uint64 issued = world.Fake.GetIssuedGroupCount();
	pool.SetBudgetBytes(1024u * 1024u);
	world.Pump();   // step 8: under budget, both admitted
	ASSERT_TRUE(WaitFor(world, [&] { return heldRetyped.IsComplete() && heldRemoved.IsComplete(); }));
	EXPECT_TRUE(heldRetyped.HasFailures());
	EXPECT_TRUE(heldRemoved.HasFailures());
	EXPECT_EQ(heldRetyped.GetSlot(), retypedSlot);
	EXPECT_EQ(heldRemoved.GetSlot(), removedSlot);
	EXPECT_EQ(world.Fake.GetIssuedGroupCount(), issued) << "nothing read";
	EXPECT_EQ(world.Types.Blob.Decodes, 1u) << "only the filler";
	EXPECT_EQ(world.Types.Model.Decodes, 0u);
	EXPECT_EQ(CountLines(capture, "cannot hold"), 1u);
	EXPECT_EQ(CountLines(capture, "names no asset the catalog holds"), 1u);

	heldRetyped.Release();
	world.Pump();
	EXPECT_FALSE(world.Table.IsLive(retypedSlot));
	CStreamableHandle again = RequestOne(world, retyped);
	ASSERT_TRUE(again.WaitUntilComplete(10.0));
	EXPECT_FALSE(again.HasFailures());
	EXPECT_EQ(world.TextOf(again.GetSlot()), "now a model");
}

// Every wait escalates (decision 20): with the 1 MB budget filled by Cached data (the budget lowered after they were cached,
// so no Pump has evicted them yet), a Normal request made inside a loading phase is held by admission, and the phase's end
// admits it at once (the overrun said once) and ends within 1 s, interactively and in deterministic mode; the wait evicts
// nothing.
TEST(StreamableAdmission, ANormalRequestInsideALoadingPhaseEndsThePhaseWithinOneSecondOverAFullBudget)
{
	for (const bool bDeterministic : { false, true })
	{
		SCOPED_TRACE(bDeterministic ? "deterministic" : "interactive");
		CStreamableTestWorld world;
		const SAssetId64 cached[] = { TestId(1u), TestId(2u), TestId(3u) };
		const SAssetId64 needed = TestId(4u);
		for (uint32 i = 0u; i < 3u; ++i)
		{
			world.AddAsset(
				cached[i], test::STestAssetTypes::BlobIndex, { Repeat(400u * 1024u, static_cast<char>('a' + i)) });
		}
		world.AddAsset(needed, test::STestAssetTypes::BlobIndex, { "needed" });
		{
			CStreamableHandle all = world.Get().Request(std::span<const SAssetId64>(cached, 3u), ELoadPriority::High);
			ASSERT_TRUE(all.WaitUntilComplete(10.0));
		}
		world.Pump();
		ASSERT_EQ(world.Get().GetStats().SoftCacheCount, 3u);
		CCpuDataPool& pool = GetCpuDataPool(world.Get());
		pool.SetBudgetBytes(1024u * 1024u);
		ASSERT_TRUE(pool.IsOverBudget());
		world.Engine().SetDeterministic(bDeterministic, 0u);
		test::CLogCapture capture;

		const auto start = std::chrono::steady_clock::now();
		SLoadingPhaseScope phase = world.Get().BeginLoadingPhase("Level");
		CStreamableHandle request = RequestOne(world, needed, ELoadPriority::Normal);
		EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 1u) << "held by admission";
		EXPECT_TRUE(phase.End(10.0));
		const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		EXPECT_LT(seconds, 1.0);
		EXPECT_TRUE(request.IsComplete());
		EXPECT_FALSE(request.HasFailures());
		EXPECT_EQ(CountLines(capture, "admitted anyway"), 1u);
		EXPECT_EQ(world.Get().GetStats().SoftCacheCount, 3u) << "a wait evicts nothing";
	}
}


// ---------------- The barrier (§6.7, decisions 23 and 24) ----------------

// §6.7 step 5 and the resume, over CScopedTestTypes' synthetic image: the barrier unloads every payload of the image's type
// with its type's code (the destructor counter) and points every such slot - Ready, Cached, and a load in flight showing
// its placeholder - at the Unbound sentinel (Unbound, ContentVersion and handles kept, Unbound listed); a slot of no image
// type is untouched. After a module load without the type, the held slots stay Unbound with one LOAD001 each (their
// requests complete with failures) and the unheld Cached one is freed; once the type is registered again, the held slots
// load again in place - Reloaded for the one that had published, Published for the one that had not.
TEST(StreamableBarrier, ReleaseImageUnbindsTheImagesSlotsAndTheResumeLoadsTheHeldOnesAgainOnceTheirTypeIsBack)
{
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId blobType = test::CScopedTestTypes::Find<test::STestBlob>();
	CStreamableTestWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
	const SAssetId64 held = TestId(1u);
	const SAssetId64 cached = TestId(2u);
	const SAssetId64 loading = TestId(3u);
	const SAssetId64 engine = TestId(4u);
	world.AddAsset(held, test::STestAssetTypes::BlobIndex, { "held" }, EChunkCodec::None, blobType);
	world.AddAsset(cached, test::STestAssetTypes::BlobIndex, { "cached" }, EChunkCodec::None, blobType);
	world.AddAsset(loading, test::STestAssetTypes::BlobIndex, { "loading" }, EChunkCodec::None, blobType);
	world.AddAsset(engine, test::STestAssetTypes::BlobIndex, { "engine" });
	CStreamableHandle heldHandle = LoadManual(world, held);
	CStreamableHandle engineHandle = LoadManual(world, engine);
	{
		CStreamableHandle once = LoadManual(world, cached);
	}
	world.Pump();
	const HAsset heldSlot = heldHandle.GetSlot();
	const HAsset engineSlot = engineHandle.GetSlot();
	const HAsset cachedSlot = world.Table.Find(cached);
	ASSERT_EQ(world.StateOf(cachedSlot), EAssetState::Cached);
	const TAssetPtr<test::STestBlob> typed = heldHandle.Get<test::STestBlob>();
	ASSERT_TRUE(typed.IsValid());
	EXPECT_EQ(typed->Text, "held");
	CStreamableHandle inFlight = RequestOne(world, loading);
	const HAsset loadingSlot = inFlight.GetSlot();
	ASSERT_TRUE(WaitForReads(world, 1u));
	ASSERT_EQ(world.StateOf(loadingSlot), EAssetState::Reading);
	const uint32 version = assets::detail::GetContentVersion(heldSlot);
	test::CLogCapture capture;

	types.Release();   // the module-release barrier for the scope's image: its types become released stubs
	for (const HAsset slot : { heldSlot, cachedSlot, loadingSlot })
	{
		EXPECT_EQ(world.StateOf(slot), EAssetState::Unbound);
		EXPECT_EQ(world.Table.GetPayload(slot), CSlotTable::GetUnboundSentinel())
			<< "a payload or a placeholder, repointed";
		EXPECT_FALSE(assets::detail::IsBound(slot));
	}
	EXPECT_EQ(world.Types.Blob.Destroyed, 2u) << "held's and cached's payloads, destroyed with the old code";
	EXPECT_EQ(assets::detail::GetContentVersion(heldSlot), version);
	EXPECT_EQ(heldHandle.GetSlot(), heldSlot) << "handles kept";
	EXPECT_TRUE(assets::detail::IsBound(engineSlot));
	EXPECT_EQ(world.TextOf(engineSlot), "engine");
#if !FRT_BUILD_DEBUG
	EXPECT_EQ(typed.Get(), nullptr) << "a typed read of an Unbound slot is null in Development and Release";
#endif
	EXPECT_EQ(CountLines(capture, "module barrier: 3 slot(s) unbound"), 1u);

	world.Engine().OnModuleLoaded();   // the module loaded again, without the type
	EXPECT_FALSE(world.Table.IsLive(cachedSlot)) << "an Unbound slot nothing holds is freed";
	EXPECT_EQ(world.StateOf(heldSlot), EAssetState::Unbound);
	EXPECT_EQ(world.StateOf(loadingSlot), EAssetState::Unbound);
	EXPECT_EQ(CountLines(capture, "its type is gone"), 2u);
	world.Pump();
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unbound), 3u);
	EXPECT_TRUE(inFlight.IsComplete());
	EXPECT_TRUE(inFlight.HasFailures()) << "its type gone: an answer, like Failed";

	test::CScopedTestTypes again { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(again.IsRegistered());
	ASSERT_EQ(test::CScopedTestTypes::Find<test::STestBlob>(), blobType) << "the same name rebinds the same TypeId";
	world.Engine().OnModuleLoaded();
	EXPECT_NE(world.StateOf(heldSlot), EAssetState::Unbound);
	ASSERT_TRUE(WaitForReads(world, 2u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(world, [&]
	{
		return world.StateOf(heldSlot) == EAssetState::Ready && world.StateOf(loadingSlot) == EAssetState::Ready;
	}));
	EXPECT_EQ(world.TextOf(heldSlot), "held");
	EXPECT_EQ(typed->Text, "held") << "the same typed handle reads the payload again";
	EXPECT_EQ(world.TextOf(loadingSlot), "loading");
	EXPECT_EQ(assets::detail::GetContentVersion(heldSlot), version + 1u);
	world.Pump();
	EXPECT_NE(FindChange(world.Get().GetChanges(), heldSlot, EAssetChange::Reloaded), nullptr);
	EXPECT_NE(FindChange(world.Get().GetChanges(), loadingSlot, EAssetChange::Published), nullptr);
	EXPECT_TRUE(inFlight.IsComplete());
	EXPECT_FALSE(inFlight.HasFailures()) << "what it holds is loaded now";
	EXPECT_EQ(CountLines(capture, "LOAD001"), 2u);
	EXPECT_EQ(world.Fake.ViolationCount(), 0u);
}


namespace
{
uint32 GImageCallbackRuns = 0u;

void CallbackInTheImage (CStreamableHandle& /*Handle*/)
{
	++GImageCallbackRuns;
}
}


// §6.7 steps 1-4 over an image that holds one callback's code: Discard remembers the loads whose reads are in flight (back
// to Queued under a new LoadEpoch, issued again after the resume, completing normally); Callbacks destroys the pending
// callback whose function lies in the image - it never runs - keeps the others, and clears the stage's ModuleAssets set;
// ReleaseImage unbinds nothing that is not the image's.
TEST(StreamableBarrier, ABarrierDropsTheImagesCallbacksClearsTheModuleSetAndIssuesItsLoadsAgain)
{
	CLoadSet module("Module");
	SStreamableWorldDesc desc = ManualDev();
	desc.ModuleSet = &module;
	CStreamableTestWorld world(desc);
	const SAssetId64 a = TestId(1u);
	const SAssetId64 m = TestId(2u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "remembered" });
	world.AddAsset(m, test::STestAssetTypes::BlobIndex, { "module" });
	module.Preload(std::span<const SAssetId64>(&m, 1u));
	uint32 otherRuns = 0u;
	GImageCallbackRuns = 0u;
	CStreamableHandle request = RequestOne(world, a);
	request.OnComplete(&CallbackInTheImage);
	request.OnComplete([&] (CStreamableHandle&) { ++otherRuns; });
	ASSERT_TRUE(WaitForReads(world, 2u));
	const HAsset slot = request.GetSlot();
	const uint32 epoch = world.Table.GetLoadEpoch(slot);
	test::CLogCapture capture;

	const platform::SModuleImage image {
		reinterpret_cast<const void*>(&CallbackInTheImage), reinterpret_cast<const uint8*>(&CallbackInTheImage) + 1
	};
	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&] { world.Pool.CancelAllAndDrain(); };
	platform::RunModuleRelease(image, steps);
	world.Pool.BumpEpoch();
	EXPECT_TRUE(module.IsEmpty()) << "the stage's ModuleAssets set, cleared";
	EXPECT_EQ(world.StateOf(slot), EAssetState::Queued)
		<< "remembered: its read came back cancelled, it reads again after the resume";
	EXPECT_EQ(world.Table.GetLoadEpoch(slot), epoch) << "nothing of that load is left in flight to tell apart";
	EXPECT_EQ(world.Fake.GetPendingGroupCount(), 0u) << "the dispatcher's drain: every read reported";
	EXPECT_EQ(CountLines(capture, "module barrier: 0 slot(s) unbound, 2 load(s) to issue again"), 1u);

	world.Engine().OnModuleLoaded();
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(request.WaitUntilComplete(10.0));
	EXPECT_EQ(world.TextOf(slot), "remembered");
	world.Pump();
	EXPECT_EQ(GImageCallbackRuns, 0u) << "its code was in the image: destroyed, never run";
	EXPECT_EQ(otherRuns, 1u);
	EXPECT_FALSE(assets::detail::FindResident(m).IsValid()) << "the cleared set's load went";
	EXPECT_EQ(world.Fake.ViolationCount(), 0u);
}

// M5's N6: CGameModule::Load runs a barrier with an empty image before a first module's types register (nothing to release,
// but the pool drains). It is one barrier like any other - one "module barrier" line - that unbinds nothing, and a load
// whose read was in flight is issued again after the resume and finishes; a Cached slot stays.
TEST(StreamableBarrier, AnEmptyImageBarrierAtAFirstModuleLoadUnbindsNothingAndItsLoadsFinish)
{
	CStreamableTestWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
	const SAssetId64 a = TestId(1u);
	const SAssetId64 c = TestId(2u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "in flight" });
	world.AddAsset(c, test::STestAssetTypes::BlobIndex, { "cached" });
	{
		CStreamableHandle once = LoadManual(world, c);
	}
	world.Pump();
	CStreamableHandle request = RequestOne(world, a);
	ASSERT_TRUE(WaitForReads(world, 1u));
	test::CLogCapture capture;

	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&] { world.Pool.CancelAllAndDrain(); };
	platform::RunModuleRelease(platform::SModuleImage {}, steps);
	world.Pool.BumpEpoch();
	EXPECT_EQ(CountLines(capture, "module barrier: 0 slot(s) unbound, 1 load(s) to issue again"), 1u);
	world.Engine().OnModuleLoaded();
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(request.WaitUntilComplete(10.0));
	EXPECT_EQ(world.TextOf(request.GetSlot()), "in flight");
	world.Pump();
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unbound), 0u);
	EXPECT_EQ(world.StateOf(world.Table.Find(c)), EAssetState::Cached);
}

// Decision 24 for a slot admission reserved (decision 20): the barrier unbinds the reserved slot of a held request, and
// after a module load without its type it stays Unbound; when the pool has room again and the request is admitted, its walk
// starts no load - no placeholder of a released type, no read, no decode - the slot keeps the sentinel and the request
// completes with failures. Once the type is back, the next resume loads the slot (no longer reserved) in place.
TEST(StreamableBarrier, AReservedSlotLeftUnboundStaysUnboundWhenItsRequestIsAdmittedAndLoadsOnceItsTypeIsBack)
{
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId blobType = test::CScopedTestTypes::Find<test::STestBlob>();
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	const SAssetId64 filler = TestId(2u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "reserved" }, EChunkCodec::None, blobType);
	world.AddAsset(filler, test::STestAssetTypes::BlobIndex, { Repeat(12u, 'f') });
	CStreamableHandle fill = RequestOne(world, filler, ELoadPriority::High);
	ASSERT_TRUE(fill.WaitUntilComplete(10.0));
	CCpuDataPool& pool = GetCpuDataPool(world.Get());
	pool.SetBudgetBytes(pool.GetResidentBytes() - 1u);
	CStreamableHandle held = RequestOne(world, a, ELoadPriority::Normal);
	const HAsset slot = held.GetSlot();
	ASSERT_TRUE(slot.IsValid());
	ASSERT_EQ(world.StateOf(slot), EAssetState::Queued) << "reserved by admission";
	test::CLogCapture capture;

	types.Release();
	EXPECT_EQ(world.StateOf(slot), EAssetState::Unbound);
	world.Engine().OnModuleLoaded();   // the module loaded again, without the type
	EXPECT_EQ(world.StateOf(slot), EAssetState::Unbound);
	EXPECT_EQ(CountLines(capture, "its type is gone"), 1u);
	const uint64 issued = world.Fake.GetIssuedGroupCount();
	pool.SetBudgetBytes(1024u * 1024u);
	world.Pump();   // step 8: under budget, the held request is admitted
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 0u);
	EXPECT_EQ(world.StateOf(slot), EAssetState::Unbound) << "its type is gone: no load starts";
	EXPECT_EQ(world.Table.GetPayload(slot), CSlotTable::GetUnboundSentinel());
	EXPECT_TRUE(WaitFor(world, [&] { return held.IsComplete(); }));
	EXPECT_TRUE(held.HasFailures());
	EXPECT_EQ(world.Fake.GetIssuedGroupCount(), issued) << "nothing read";
	EXPECT_EQ(world.Types.Blob.Decodes, 1u) << "only the filler was ever decoded";

	test::CScopedTestTypes again { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(again.IsRegistered());
	world.Engine().OnModuleLoaded();
	ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(slot) == EAssetState::Ready; }));
	EXPECT_EQ(world.TextOf(slot), "reserved");
	world.Pump();
	EXPECT_NE(FindChange(world.Get().GetChanges(), slot, EAssetChange::Published), nullptr) << "it had never published";
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
}

// Decision 24 after a reload whose layout drops a nested struct (decision 26's base -> layout): a held slot of a type whose
// field was a struct of the image loads again once its type is back under the same TypeId, although the nested struct
// stays a released stub - no "type gone" LOAD001 - and its code-type closure becomes the one the new module's type has,
// by which the next barrier still finds it.
TEST(StreamableBarrier, AHeldSlotWhoseTypeLostANestedStructInTheReloadLoadsAgain)
{
	test::CScopedTestTypes first { test::TypeDescOf<streamabletest::SItemV1>() };
	ASSERT_TRUE(first.IsRegistered());
	const reflect::TypeId itemType = test::CScopedTestTypes::Find<streamabletest::SItemV1>();
	const reflect::TypeId nestedType = test::CScopedTestTypes::Find<streamabletest::SNested>();
	ASSERT_NE(nestedType, reflect::InvalidTypeId);
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "item" }, EChunkCodec::None, itemType);
	CStreamableHandle held = RequestOne(world, a);
	ASSERT_TRUE(held.WaitUntilComplete(10.0));
	const HAsset slot = held.GetSlot();
	const std::span<const reflect::TypeId> closure = world.Table.GetCodeTypeClosure(slot);
	ASSERT_NE(std::find(closure.begin(), closure.end(), nestedType), closure.end())
		<< "its field's struct is code it runs";
	test::CLogCapture capture;

	first.Release();
	ASSERT_EQ(world.StateOf(slot), EAssetState::Unbound);
	test::CScopedTestTypes second { test::TypeDescOf<streamabletest::SItemV2>() };
	ASSERT_TRUE(second.IsRegistered());
	ASSERT_EQ(test::CScopedTestTypes::Find<streamabletest::SItemV2>(), itemType)
		<< "the same name rebinds the same TypeId";
	EXPECT_FALSE(reflect::CTypeRegistry::Get().IsBound(nestedType)) << "the nested struct stays a released stub";
	world.Engine().OnModuleLoaded();
	ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(slot) == EAssetState::Ready; }));
	EXPECT_EQ(world.TextOf(slot), "item");
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
	const std::span<const reflect::TypeId> refreshed = world.Table.GetCodeTypeClosure(slot);
	EXPECT_EQ(std::find(refreshed.begin(), refreshed.end(), nestedType), refreshed.end())
		<< "its closure as the new layout has it";
	EXPECT_NE(std::find(refreshed.begin(), refreshed.end(), itemType), refreshed.end());
	world.Pump();
	EXPECT_NE(FindChange(world.Get().GetChanges(), slot, EAssetChange::Reloaded), nullptr);

	second.Release();
	EXPECT_EQ(world.StateOf(slot), EAssetState::Unbound) << "the next barrier finds it by the type it has now";
}

// A held transient of a game type after a hot reload that brings its type back loads again from what it was registered with,
// though it is in no catalog: Reloaded, with the same content; and goes once released. A held slot whose asset the reload
// removed stays Unbound and says why, once, and not that its type is gone.
TEST(StreamableBarrier, AHeldTransientWhoseTypeIsBackLoadsAgainWhileARemovedAssetStaysUnbound)
{
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId blobType = test::CScopedTestTypes::Find<test::STestBlob>();
	CStreamableTestWorld world;
	const SAssetId64 removed = TestId(1u);
	world.AddAsset(removed, test::STestAssetTypes::BlobIndex, { "removed" }, EChunkCodec::None, blobType);
	CStreamableHandle heldRemoved = RequestOne(world, removed);
	ASSERT_TRUE(heldRemoved.WaitUntilComplete(10.0));
	SAssetHeapBlock bytes = world.Heap.Allocate(9u, 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
	std::memcpy(bytes.GetData(), "transient", 9u);
	CStreamableHandle transient = world.Engine().RegisterTransient(
		SDerivedIdentity { "Test.Inspector", 3u }, test::STestAssetTypes::BlobIndex, blobType,
		std::span<const SAssetHeapBlock>(&bytes, 1u));
	ASSERT_TRUE(transient.WaitUntilComplete(10.0));
	const HAsset transientSlot = transient.GetSlot();
	const HAsset removedSlot = heldRemoved.GetSlot();
	test::CLogCapture capture;

	types.Release();
	EXPECT_EQ(world.StateOf(transientSlot), EAssetState::Unbound);
	world.Catalog.Remove(removed);   // the rebuilt module's project has it no more
	test::CScopedTestTypes again { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(again.IsRegistered());
	world.Engine().OnModuleLoaded();
	ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(transientSlot) == EAssetState::Ready; }));
	EXPECT_EQ(world.TextOf(transientSlot), "transient");
	EXPECT_EQ(world.StateOf(removedSlot), EAssetState::Unbound);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "the removed asset's, not the transient's";
	EXPECT_EQ(CountLines(capture, "its type is gone"), 0u);
	EXPECT_EQ(CountLines(capture, "its asset is gone or now another type"), 1u);
	world.Pump();
	const SStreamableChange* const reloaded =
		FindChange(world.Get().GetChanges(), transientSlot, EAssetChange::Reloaded);
	ASSERT_NE(reloaded, nullptr);
	EXPECT_EQ(reloaded->ContentVersion, 2u);
	world.Engine().OnModuleLoaded();
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "said once";

	transient.Release();
	world.Pump();
	EXPECT_FALSE(world.Table.IsLive(transientSlot)) << "released: freed";
}

#if FRT_BUILD_DEBUG
namespace
{
void ReadAnUnboundSlotThroughATypedHandle ()
{
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	const reflect::TypeId blobType = test::CScopedTestTypes::Find<test::STestBlob>();
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "typed" }, EChunkCodec::None, blobType);
	const TAssetPtr<test::STestBlob> typed = world.Get().LoadNow(TSoftAssetRef<test::STestBlob> { a });
	types.Release();
	(void)typed.Get();
}

void ReleaseAnImageAGlobalSetRequestedFrom ()
{
	CLoadSet global("Global");
	SStreamableWorldDesc desc;
	desc.GlobalSet = &global;
	CStreamableTestWorld world(desc);
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "global" });
	const std::source_location where = std::source_location::current();
	global.Preload(std::span<const SAssetId64>(&a, 1u), ELoadPriority::High, where);
	const platform::SModuleImage image { where.file_name(), where.file_name() + 1 };
	platform::RunModuleRelease(image, platform::SModuleReleaseSteps {});
}
}


// §8.9: a typed read of an Unbound slot asserts in Debug (Development and Release read null, tested above).
TEST(StreamableBarrierDeathTest, ATypedReadOfAnUnboundSlotAssertsInDebug)
{
	EXPECT_DEATH(ReadAnUnboundSlotThroughATypedHandle(), "ASSERT FAILED");
}

// §6.7 step 4, §10.5: the engine's Global set is not game-visible; a request in it made from the released image asserts.
TEST(StreamableBarrierDeathTest, AGlobalSetHoldingARequestFromTheReleasedImageAssertsInDebug)
{
	EXPECT_DEATH(ReleaseAnImageAGlobalSetRequestedFrom(), "ASSERT FAILED");
}
#endif


// ---------------- Frame-scope waits (decision 6's exit wait, §8.11) ----------------

// The exit barrier (decision 6: no module load follows) lists an Unbound change for the game slot, and only a full Pump
// publishes it: a Wait-scope PumpUntil(IsIdle) cannot progress and says so, naming the undelivered change; a Frame-scope
// one - the exit's PumpUntil(IsIdle, 10 s) in CRenderer::AttachAssets(nullptr) - runs full Pumps, so IsIdle holds after its
// first round and GetChanges lists the Unbound change it published.
TEST(StreamableFrameWait, AFrameScopeWaitPublishesTheExitBarriersChangesSoIsIdleHolds)
{
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId blobType = test::CScopedTestTypes::Find<test::STestBlob>();
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "game" }, EChunkCodec::None, blobType);
	CStreamableHandle held = RequestOne(world, a);
	ASSERT_TRUE(held.WaitUntilComplete(10.0));
	world.Pump();
	ASSERT_TRUE(world.Get().IsIdle());
	test::CLogCapture capture;

	types.Release();
	const auto idle = [&] { return world.Get().IsIdle(); };
	EXPECT_FALSE(world.Get().PumpUntil(idle, 10.0, EPumpScope::Wait)) << "a Wait-scope wait publishes nothing";
	EXPECT_EQ(CountLines(capture, "wait cannot progress"), 1u);
	EXPECT_EQ(CountLines(capture, "1 undelivered change(s)"), 1u);
	const auto start = std::chrono::steady_clock::now();
	EXPECT_TRUE(world.Get().PumpUntil(idle, 10.0, EPumpScope::Frame));
	EXPECT_LT(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), 1.0);
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unbound), 1u);
	EXPECT_EQ(CountLines(capture, "wait cannot progress"), 1u);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u) << "an exit resumes silently";
}

// A reload is full-Pump work (decision 37: started in step 2, swapped in step 7): a Frame-scope PumpUntil(IsIdle) after an
// asset changed starts the shadow load, swaps the new payload in and returns once it published Reloaded - its GetChanges
// lists what all its rounds published - all within one frame number.
TEST(StreamableFrameWait, AFrameScopeWaitStartsAndSwapsAReloadUntilIsIdleHolds)
{
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "v1" });
	CStreamableHandle held = RequestOne(world, a);
	ASSERT_TRUE(held.WaitUntilComplete(10.0));
	const HAsset slot = held.GetSlot();
	world.Pump();
	world.SetChunks(a, { "v2" });
	world.Republish(a);
	world.Catalog.MarkChanged(a);
	const uint32 version = assets::detail::GetContentVersion(slot);

	EXPECT_TRUE(world.Get().PumpUntil([&] { return world.Get().IsIdle(); }, 10.0, EPumpScope::Frame));
	EXPECT_EQ(world.TextOf(slot), "v2");
	EXPECT_EQ(assets::detail::GetContentVersion(slot), version + 1u);
	EXPECT_NE(FindChange(world.Get().GetChanges(), slot, EAssetChange::Reloaded), nullptr);
	EXPECT_EQ(world.Types.Blob.Destroyed, 1u) << "the old payload unloaded at the swap";
}

// Deterministic mode with a latency window of 2 frames publishes a load no earlier than 2 frames after its issue frame -
// but a Frame-scope wait is a wait (no frame passes in it): it waits for every load, publishes in issue order and returns,
// rather than waiting for frames that never come.
TEST(StreamableFrameWait, AFrameScopeWaitInDeterministicModeFinishesEveryLoadInIssueOrderWithinTheFrame)
{
	CStreamableTestWorld world;
	const SAssetId64 ids[] = { TestId(1u), TestId(2u), TestId(3u) };
	for (uint32 i = 0u; i < 3u; ++i)
	{
		world.AddAsset(ids[i], test::STestAssetTypes::BlobIndex, { FString::Format("asset {}", i) });
	}
	world.Engine().SetDeterministic(true, 2u);
	world.Pump();
	std::vector<CStreamableHandle> requests;
	for (const SAssetId64 id : ids)
	{
		requests.push_back(RequestOne(world, id, ELoadPriority::Background));
	}
	const auto start = std::chrono::steady_clock::now();
	EXPECT_TRUE(world.Get().PumpUntil([&] { return world.Get().IsIdle(); }, 10.0, EPumpScope::Frame));
	EXPECT_LT(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), 1.0);
	std::vector<HAsset> published;
	for (const SStreamableChange& change : world.Get().GetChanges())
	{
		if (change.Change == EAssetChange::Published)
		{
			published.push_back(change.Slot);
		}
	}
	ASSERT_EQ(published.size(), 3u);
	for (uint32 i = 0u; i < 3u; ++i)
	{
		EXPECT_TRUE(requests[i].IsComplete());
		EXPECT_EQ(published[i], requests[i].GetSlot()) << "issue order";
	}
}


// ---------------- Diagnostics (decision 29, §8.11) ----------------

// ExplainResidency names the sets, requests and owners that hold a slot and since which frame; DumpLoaded lists each slot
// with its CpuData bytes and sets; a set's resident bytes are its slots' charges; the leak report names each slot a public
// ref still holds with its first requester and the sets that hold it.
TEST(StreamableDiagnostics, ExplainResidencyDumpLoadedAndTheLeakReportNameWhatHoldsASlot)
{
	CStreamableTestWorld world;
	const SAssetId64 owner = TestId(1u);
	const SAssetId64 dep = TestId(2u);
	world.AddAsset(
		owner, test::STestAssetTypes::ModelIndex, { FString::Format("model hard {}", test::TestGuid(2u).ToString()) });
	world.AddAsset(dep, test::STestAssetTypes::BlobIndex, { "dep" });
	world.Catalog.AddHardDependency(owner, dep);
	CLoadSet level("Level:Diagnostics");
	level.Preload(std::span<const SAssetId64>(&owner, 1u));
	ASSERT_TRUE(level.WaitUntilComplete(10.0));
	world.Pump();
	world.Pump();
	const HAsset ownerSlot = world.Table.Find(owner);

	FString explained;
	world.Get().ExplainResidency(owner, explained);
	EXPECT_TRUE(explained.Contains("set Level:Diagnostics: holds it")) << explained.CStr();
	EXPECT_TRUE(explained.Contains("StreamableResidencyTest.cpp")) << explained.CStr();
	EXPECT_TRUE(explained.Contains("resident since frame")) << explained.CStr();
	FString explainedDep;
	world.Get().ExplainResidency(dep, explainedDep);
	EXPECT_TRUE(explainedDep.Contains(FString::Format("owner /Project/Test/{:016x}", owner.Value)))
		<< explainedDep.CStr();
	EXPECT_TRUE(explainedDep.Contains("a hard reference")) << explainedDep.CStr();
	EXPECT_EQ(level.GetResidentBytes(), GetCpuDataPool(world.Get()).GetCharge(ownerSlot));
	EXPECT_GT(level.GetResidentBytes(), 0u);
	FString dump;
	world.Get().DumpLoaded(dump);
	EXPECT_TRUE(dump.Contains("sets Level:Diagnostics")) << dump.CStr();
	EXPECT_TRUE(dump.Contains("CpuData")) << dump.CStr();

	assets::detail::AddPublicRef(ownerSlot);   // a leak
	FString leaks;
	EXPECT_EQ(world.Engine().ReportLeaks(leaks), 2u) << "the set's and the leak";
	EXPECT_TRUE(leaks.Contains("StreamableResidencyTest.cpp")) << leaks.CStr();
	EXPECT_TRUE(leaks.Contains("held by set Level:Diagnostics")) << leaks.CStr();
	level.Clear();
	FString after;
	EXPECT_EQ(world.Engine().ReportLeaks(after), 1u);
	EXPECT_FALSE(after.Contains("Level:Diagnostics")) << after.CStr();
	assets::detail::ReleasePublicRef(ownerSlot);
}
