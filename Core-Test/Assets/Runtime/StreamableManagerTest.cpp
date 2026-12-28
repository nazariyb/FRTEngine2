// The streamable manager (Assets/Runtime/StreamableManager.h; AssetManager-Design §8.2-§8.5, §8.7, §8.9, §8.11; M6
// decisions 19-23, 36, 51-53; piece G6, first half) over the fake catalog, the fake build provider, the fake I/O backend
// and the test asset types (FakeCatalog.h, TestAssetTypes.h). Invariants:
// - V10, the state table: a load goes Building (dev) -> Reading -> Decoding -> WaitingDeps -> Finalizing -> Ready, a
//   resident asset is complete at once, zero refs make Ready Cached (a transient, or an asset changed while held, is
//   freed instead) and a request or a ref revives it (waiting in
//   WaitingDeps while a dependency it lost while Cached loads again; an owner whose payload names that dependency's slot
//   loads again in its own slot instead, M9a decision 2: StreamableTransientTest.cpp), a load nobody wants
//   any more is freed (never Failed); a real error is Failed with its Failed placeholder and one LOADxxx line, stays silent
//   when asked again, and loads again after its asset changed or (a failed build) after Retry; a DDC read failure is a
//   miss rebuilt once per load (decision 36), a second one fails, and over a cooked catalog a failed read is LOAD003; a
//   read the backend refused fails its load at once with one LOAD001 (LOAD003 cooked) naming the refusal and is no miss:
//   nothing is rebuilt (M8 decision 17).
//   (Reloading and Unbound: StreamableResidencyTest.cpp, with the reload swap and the barrier.)
// - V17: two requests of one asset share its HAsset; the first instigated the load; cancelling it in any state (Building,
//   Reading, Decoding, WaitingDeps, Finalizing; Queued: StreamableResidencyTest.cpp) leaves the asset loading for the other, which
//   completes with no Failed change, its callback once, the cancelled one's never; a loading owner a ref still holds
//   keeps its hard dependency loading when the request that pinned both goes (the owner holds it, §8.7).
// - V18: a freed slot's index comes back with a new generation; a stale I/O group, decode output and build result of the
//   earlier occupant are discarded; the occupant's payload is its own and the heap's counters return to zero; a discarded
//   worker-built payload (a cancel while its output waits, a completion dropped unrun) is destroyed with its type's Unload.
// - Decisions 52 and 53: an id unknown while the scan runs stays Queued without LOAD001 and loads once the scan commits it;
//   unknown after the scan it fails with LOAD001 once, and so does an unknown path-only constant (one slot per path); a
//   record a wait commits does not mark the slot that wait loads from it as changed; a
//   backend completing on its own thread wakes a wait at once; a wait
//   nothing can end returns false with one "wait cannot progress" line; a callback's nested LoadNow publishes in the same
//   GetChanges and its own callback runs a frame later.
// - A request that ends drops its callbacks last, when its record is whole again and free, so what a callback owns may go with
//   it: the request's own handle, or an object that makes or ends other requests as it goes. The same at a module barrier (every
//   callback of the image is destroyed, one registered meanwhile too) and when the manager goes (no request stays open).
// - Nested waits run no callback and publish nothing; a LoadNow inside Finalize asserts (in a child process: were the assert
//   gone, the parent's 10 s wait and kill would fail the test instead of hanging the suite); a phase's end waits for its
//   requests; a sync load outside a phase is counted and logged once (LOAD002 an error under SyncLoadPolicy=Fail);
//   Combine, bytes-weighted progress and SetPriority on work not yet issued; Clone copies a payload and keeps its source;
//   zstd chunks, worker-built payloads and RegisterTransient load like the rest, and a transient whose load starts again
//   (a new pool epoch) decodes its own chunks again.
// - A type's Finalize and Unload may make slots (a non-waiting Request): the load's record keeps its address, so its
//   Continue step, TLSF delta, decoded input and failure all land in it (cross-piece review G4-1; xf4's review, finding
//   1); a Finalize that cancels its own load's last request ends that load only once the call returned (finding 2).
// - M8 decision 49: the manager evicts every registered pool's Cached slots in step 8 while that pool is over budget, in
//   §8.7's order, each a real slot unload (a re-request decodes and finalizes again), leaving other pools' slots alone; it
//   holds a Normal request while the pool its asset loads into is over budget and admits it after the eviction, and a
//   High one goes at once with its overrun logged naming the pool (a second pool of the tests' own, StreamablePools); a
//   request CpuData held is admitted in the step 8 that freed CpuData while another pool stays over budget, a wait on a
//   request only another pool holds returns at once, and TrimPool evicts one pool's Cached slots in that order.
// - M9a decision 23, M9b decision 9: every slot's CPU bytes are charged, whatever its pool, in the CpuData pool's one figure
//   (GetResidentBytes, the budget's, eviction's and admission's input; the soft cache's bytes are every Cached slot's) - so a
//   held mesh-like slot (another pool's, its CPU copy resident) above CpuData's budget evicts CpuData's Cached slots and holds
//   a Normal CpuData request, until its own release lets CpuData's walk evict it too, both its charges going with it (M9b
//   decision 10). Decision 24:
//   ComputeGpuPoolBudgets gives 1344 and 576 MB at the defaults, the textures' share rounded to whole KiB as M8's pool
//   rounds it, the two summing to the total exactly.
// - M8 decision 19: Finalize's and Unload's contexts carry the owner - a reload's shadow finalizes for the live slot it
//   swaps into, a superseded shadow unloads for it unswapped - and the swap unloads the old payload bSwapped
//   (StreamableReloadContexts).
// - A change that the catalog holds back (ICatalog::HoldsChangeOf; StreamableHeldChange): a load that has read nothing and a
//   reload wait for its end, in frames and in a wait, and then have what the asset depends on by then, whether the change is
//   listed or not; a load that has it already just goes on. What is resident is there all the time.
// Every wait is bounded (M7 decisions 39, 40): a load and its wait is test::LoadNowWithin (BoundedWaits.h) with the
// tests' 10 s; LoadNow itself is called only where it is the subject: its sync-load counts, on an asset already resident
// or failed, so it never waits, and its assert inside Finalize, on an asset not loaded, in a child process the parent
// waits for 10 s and kills.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Runtime/BoundedWaits.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Log/LogCapture.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRefConst.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "BuildConfig.h"
#include "Memory/MemoryPool.h"
#include "Platform/BlockingIoBackend.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;
using test::CFakeIoBackend;
using test::CStreamableTestWorld;
using test::SStreamableWorldDesc;
using test::TestId;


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

// Pumps the manager's waits (no frame) until Done holds, at most 10 s.
bool WaitFor (CStreamableTestWorld& World, TFunctionRef<bool()> Done)
{
	return World.Get().PumpUntil(Done, 10.0);
}

// The read of Count groups reached the fake (ManualStep): the dispatcher's open tasks ran and it issued them.
bool WaitForReads (CStreamableTestWorld& World, uint32 Count)
{
	return WaitFor(World, [&] { return World.Fake.GetPendingGroupCount() >= Count; });
}
}


// ---------------- V10: the state table ----------------

// A cold dev load, held at each step: Building (the provider), Reading (ManualStep), Decoding (the type's gate), then
// Finalize publishes Ready with ContentVersion 1 and one Published change; the payload is the chunks' text.
TEST(StreamableStateTable, AColdDevLoadGoesBuildingReadingDecodingReady)
{
	CStreamableTestWorld world(ManualDev());
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "alpha", "bulk" });
	world.Provider.SetBuilding(a, test::CFakeBuildProvider::Held);
	world.Types.Blob.DecodeGate.Close();

	CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	const HAsset slot = handle.GetSlot();
	ASSERT_TRUE(slot.IsValid());
	EXPECT_EQ(world.StateOf(slot), EAssetState::Building);
	EXPECT_EQ(world.TextOf(slot), "Test.Blob:loading")
		<< "the Loading placeholder serves from the slot's creation (decision 23)";
	EXPECT_FALSE(handle.IsComplete());

	world.Provider.Finish(a);
	world.Pump();
	EXPECT_EQ(world.StateOf(slot), EAssetState::Reading);
	ASSERT_TRUE(WaitForReads(world, 1u));
	ASSERT_TRUE(world.Fake.CompleteNext());
	// The decode task is submitted when a wait round drains the group; a worker entering the gate wakes nothing, so the
	// gate is waited for on its own condition.
	ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(slot) == EAssetState::Decoding; }));
	ASSERT_TRUE(world.Types.Blob.DecodeGate.WaitForEntered(1u));
	world.Types.Blob.DecodeGate.Open();
	ASSERT_TRUE(handle.WaitUntilComplete(10.0));
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slot), "alpha|bulk");
	EXPECT_EQ(assets::detail::GetContentVersion(slot), 1u);
	EXPECT_FALSE(handle.HasFailures());
	world.Pump();
	ASSERT_EQ(world.Get().GetChanges().size(), 1u);
	EXPECT_EQ(world.Get().GetChanges()[0].Change, EAssetChange::Published);
	EXPECT_EQ(world.Get().GetChanges()[0].Slot, slot);
	EXPECT_EQ(world.Fake.ViolationCount(), 0u);
}

// Resident: a second request of a Ready asset is complete at once, takes no read and publishes nothing new. Zero refs:
// Ready goes Cached in the next Pump (TryGet still finds it), a ref taken through TryGet makes it Ready again, and a request
// revives it at once.
TEST(StreamableStateTable, AResidentAssetIsCompleteAtOnceAndZeroRefsMakeItCachedUntilARefRevivesIt)
{
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "alpha" });
	const HAsset slot = test::LoadNowWithin(world.Get(), a, 10.0);
	ASSERT_TRUE(slot.IsValid());
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	const uint64 issued = world.Fake.GetIssuedGroupCount();

	{
		CStreamableHandle again = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
		EXPECT_TRUE(again.IsComplete()) << "everything was resident";
		EXPECT_EQ(again.GetSlot(), slot);
	}
	EXPECT_EQ(world.Fake.GetIssuedGroupCount(), issued);
	world.Pump();
	EXPECT_EQ(world.StateOf(slot), EAssetState::Cached) << "no counts left: the soft cache";
	EXPECT_EQ(assets::detail::FindResident(a), slot);

	// A ref outside a request (TryGet's path): Ready again at the next Pump; dropped: Cached again.
	assets::detail::AddPublicRef(slot);
	world.Pump();
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	assets::detail::ReleasePublicRef(slot);
	world.Pump();
	EXPECT_EQ(world.StateOf(slot), EAssetState::Cached);

	CStreamableHandle revived = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	EXPECT_TRUE(revived.IsComplete());
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready) << "a request revives a Cached slot at once";
	EXPECT_EQ(world.Fake.GetIssuedGroupCount(), issued);
	EXPECT_EQ(world.Types.Blob.Decodes, 1u);
}

// WaitingDeps and Finalizing: an owner decoded before its dependency waits for it; a Continue type stays Finalizing for its
// steps, one per Pump; a dependency finalizes before its owner, and a Ready owner holds a private ref on it, released while
// the owner is Cached.
TEST(StreamableStateTable, AnOwnerWaitsForItsDependencyAndAContinueTypeStaysFinalizingForItsSteps)
{
	CStreamableTestWorld world(ManualDev());
	const SAssetId64 owner = TestId(1u);
	const SAssetId64 dep = TestId(2u);
	const SAssetId64 big = TestId(3u);
	world.AddAsset(
		owner, test::STestAssetTypes::ModelIndex, { FString::Format("model hard {}", test::TestGuid(2u).ToString()) });
	world.AddAsset(dep, test::STestAssetTypes::BlobIndex, { "dep" });
	world.AddAsset(big, test::STestAssetTypes::ContinueIndex, { "table" });
	world.Catalog.AddHardDependency(owner, dep);
	world.Types.Blob.DecodeGate.Close();
	world.Types.Continue.ContinueSteps = 2u;

	CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
	const HAsset ownerSlot = handle.GetSlot();
	const HAsset depSlot = world.Table.Find(dep);
	ASSERT_TRUE(depSlot.IsValid()) << "the closure walk made the dependency's slot";
	EXPECT_EQ(world.CountOf(depSlot, ESlotCount::InFlight), 1u) << "pinned by the request";
	ASSERT_TRUE(WaitForReads(world, 2u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(world, [&]
	{
		return world.StateOf(ownerSlot) == EAssetState::WaitingDeps && world.StateOf(depSlot) == EAssetState::Decoding;
	}));
	ASSERT_TRUE(world.Types.Blob.DecodeGate.WaitForEntered(1u));
	world.Types.Blob.DecodeGate.Open();
	ASSERT_TRUE(handle.WaitUntilComplete(10.0));
	EXPECT_EQ(world.StateOf(depSlot), EAssetState::Ready);
	const auto* model = static_cast<const test::STestModel*>(assets::detail::GetPayload(ownerSlot));
	ASSERT_EQ(model->Deps.size(), 1u);
	EXPECT_EQ(model->Deps[0], depSlot);
	EXPECT_TRUE(model->bDepsSettled) << "dependencies first";
	EXPECT_EQ(world.CountOf(depSlot, ESlotCount::Private), 1u) << "the owner's private ref";
	EXPECT_EQ(world.CountOf(depSlot, ESlotCount::InFlight), 0u) << "the complete request dropped its pins";

	handle.Release();
	world.Pump();
	EXPECT_EQ(world.StateOf(ownerSlot), EAssetState::Cached);
	EXPECT_EQ(world.StateOf(depSlot), EAssetState::Cached) << "a Cached owner releases its private refs";
	CStreamableHandle revived = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
	EXPECT_EQ(world.StateOf(depSlot), EAssetState::Ready);
	EXPECT_EQ(world.CountOf(depSlot, ESlotCount::Private), 1u) << "revived with its private refs";

	CStreamableHandle table = world.Get().Request(std::span<const SAssetId64>(&big, 1u));
	const HAsset tableSlot = table.GetSlot();
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	// A wait round calls Finalize at most once per slot, and so does a Pump: stop right after the first call.
	ASSERT_TRUE(WaitFor(world, [&] { return world.Types.Continue.Finalizes == 1u; }));
	std::vector<EAssetState> states { world.StateOf(tableSlot) };
	for (uint32 i = 0u; i < 3u && world.StateOf(tableSlot) != EAssetState::Ready; ++i)
	{
		world.Pump();
		states.push_back(world.StateOf(tableSlot));
	}
	const std::vector<EAssetState> expected { EAssetState::Finalizing, EAssetState::Finalizing, EAssetState::Ready };
	EXPECT_EQ(states, expected) << "Continue twice, one step per call, then Done";
	EXPECT_EQ(world.Types.Continue.Finalizes, 3u);
	EXPECT_EQ(world.TextOf(tableSlot), "table");
}


namespace
{
// A model owning one blob, both loaded, released and Cached; then the blob's asset changes, which frees the unheld Cached
// blob. Returns the model's slot. The model's payload names no slot (no "hard" line: the dependency is the catalog's edge
// alone), so it revives in place; one whose payload names the slot loads again in its own slot instead (M9a decision 2,
// StreamableTransientTest.cpp).
HAsset CacheOwnerAndChangeItsDependency (CStreamableTestWorld& World, SAssetId64 Owner, SAssetId64 Dep)
{
	World.AddAsset(Owner, test::STestAssetTypes::ModelIndex, { "model of ids" });
	World.AddAsset(Dep, test::STestAssetTypes::BlobIndex, { "dep v1" });
	World.Catalog.AddHardDependency(Owner, Dep);
	{
		CStreamableHandle first = World.Get().Request(std::span<const SAssetId64>(&Owner, 1u));
		EXPECT_TRUE(WaitForReads(World, 2u));
		World.Fake.CompleteAll();
		EXPECT_TRUE(first.WaitUntilComplete(10.0));
	}
	World.Pump();
	const HAsset ownerSlot = World.Table.Find(Owner);
	const HAsset oldDep = World.Table.Find(Dep);
	EXPECT_EQ(World.StateOf(ownerSlot), EAssetState::Cached);
	EXPECT_EQ(World.StateOf(oldDep), EAssetState::Cached);
	World.SetChunks(Dep, { "dep v2" });
	World.Republish(Dep);
	World.Catalog.MarkChanged(Dep);
	World.Pump();
	EXPECT_FALSE(World.Table.IsLive(oldDep)) << "the changed Cached dependency went";
	EXPECT_EQ(World.StateOf(ownerSlot), EAssetState::Cached);
	return ownerSlot;
}
}


// §8.7: a request reviving a Cached owner whose hard dependency went meanwhile makes the dependency again; the owner, whose
// payload names no slot, waits in WaitingDeps with its payload (not decoded or finalized again, ContentVersion unchanged)
// and is Ready - completing the request - only once the dependency loaded its new data.
TEST(StreamableStateTable, ARevivedOwnerWaitsForTheDependencyItLostWhileCached)
{
	CStreamableTestWorld world(ManualDev());
	const SAssetId64 owner = TestId(1u);
	const SAssetId64 dep = TestId(2u);
	const HAsset ownerSlot = CacheOwnerAndChangeItsDependency(world, owner, dep);

	CStreamableHandle revived = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
	EXPECT_FALSE(revived.IsComplete()) << "the owner waits for the dependency it lost";
	EXPECT_EQ(world.StateOf(ownerSlot), EAssetState::WaitingDeps);
	EXPECT_TRUE(world.TextOf(ownerSlot).StartsWith("model")) << "its payload stays";
	const HAsset newDep = world.Table.Find(dep);
	ASSERT_TRUE(newDep.IsValid()) << "made again by the revival's walk";
	EXPECT_EQ(world.CountOf(newDep, ESlotCount::Private), 1u) << "the reviving owner holds it";
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(revived.WaitUntilComplete(10.0));
	EXPECT_EQ(world.StateOf(ownerSlot), EAssetState::Ready);
	EXPECT_EQ(world.StateOf(newDep), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(newDep), "dep v2");
	EXPECT_EQ(world.Types.Model.Decodes, 1u);
	EXPECT_EQ(world.Types.Model.Finalizes, 1u);
	EXPECT_EQ(assets::detail::GetContentVersion(ownerSlot), 1u);
	world.Pump();
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Published), 1u)
		<< "the dependency's; a revival publishes nothing";
}

// The same through a ref outside a request (TryGet's path): the next Pump revives the owner through a walk of its own,
// which makes the lost dependency again; the owner is Ready once it loaded.
TEST(StreamableStateTable, AnOwnerRevivedByARefWaitsForTheDependencyItLostWhileCached)
{
	CStreamableTestWorld world(ManualDev());
	const SAssetId64 owner = TestId(1u);
	const SAssetId64 dep = TestId(2u);
	const HAsset ownerSlot = CacheOwnerAndChangeItsDependency(world, owner, dep);

	assets::detail::AddPublicRef(ownerSlot);
	world.Pump();
	EXPECT_EQ(world.StateOf(ownerSlot), EAssetState::WaitingDeps);
	const HAsset newDep = world.Table.Find(dep);
	ASSERT_TRUE(newDep.IsValid());
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(ownerSlot) == EAssetState::Ready; }));
	EXPECT_EQ(world.TextOf(newDep), "dep v2");
	EXPECT_EQ(world.CountOf(newDep, ESlotCount::Private), 1u);
	EXPECT_EQ(world.CountOf(newDep, ESlotCount::InFlight), 0u) << "the revival walk's pins went";
	assets::detail::ReleasePublicRef(ownerSlot);
}

// Failed: a decode error publishes the Failed placeholder with one LOAD001 line naming the instigator chain; asking again
// is silent; after its asset changed the held slot loads again at its next request and is Ready.
TEST(StreamableStateTable, AFailedLoadIsSilentWhenAskedAgainAndLoadsAgainAfterItsAssetChanged)
{
	CStreamableTestWorld world;
	const SAssetId64 owner = TestId(1u);
	const SAssetId64 bad = TestId(2u);
	world.AddAsset(owner, test::STestAssetTypes::ModelIndex, { "owner" });
	world.AddAsset(bad, test::STestAssetTypes::BlobIndex, { "fail-decode please" });
	world.Catalog.AddHardDependency(owner, bad);
	test::CLogCapture capture;

	CStreamableHandle first = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
	ASSERT_TRUE(first.WaitUntilComplete(10.0));
	EXPECT_FALSE(first.HasFailures()) << "the owner finalizes past its Failed dependency";
	const HAsset badSlot = world.Table.Find(bad);
	EXPECT_EQ(world.StateOf(badSlot), EAssetState::Failed);
	EXPECT_EQ(world.TextOf(badSlot), "Test.Blob:failed");
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	EXPECT_EQ(
		CountLines(
			capture,
			FString::Format("/Project/Test/{:016x} \xE2\x86\x92 /Project/Test/{:016x}", owner.Value, bad.Value)),
		1u)
		<< "the instigator chain, root first";
	world.Pump();
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Failed), 1u);

	CStreamableHandle again = world.Get().Request(std::span<const SAssetId64>(&bad, 1u));
	world.Pump();
	EXPECT_TRUE(again.IsComplete());
	EXPECT_TRUE(again.HasFailures());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "silent until the asset changes";

	world.SetChunks(bad, { "fixed" });
	world.Republish(bad);
	world.Catalog.MarkChanged(bad);
	world.Pump();
	CStreamableHandle retried = world.Get().Request(std::span<const SAssetId64>(&bad, 1u));
	ASSERT_TRUE(retried.WaitUntilComplete(10.0));
	EXPECT_FALSE(retried.HasFailures());
	EXPECT_EQ(retried.GetSlot(), badSlot) << "held by the earlier handles: the same slot loads again";
	EXPECT_EQ(world.TextOf(badSlot), "fixed");
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
}

// A failed build: LOAD001 with the provider's reason, silent when asked again while the provider still fails it, and after
// IBuildProvider::Retry the next request builds and loads it.
TEST(StreamableStateTable, AFailedBuildLoadsAgainAfterRetry)
{
	CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "built" });
	world.Provider.SetFailed(a, "the builder threw up");
	test::CLogCapture capture;

	const HAsset slot = test::LoadNowWithin(world.Get(), a, 10.0);
	EXPECT_EQ(world.StateOf(slot), EAssetState::Failed);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	EXPECT_EQ(CountLines(capture, "the builder threw up"), 1u);
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&a, 1u)));
	world.Pump();
	EXPECT_EQ(world.StateOf(slot), EAssetState::Failed);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);

	world.Provider.Retry(a);
	CStreamableHandle retried = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	EXPECT_EQ(world.StateOf(slot), EAssetState::Building);
	ASSERT_TRUE(retried.WaitUntilComplete(10.0));
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slot), "built");
}

// A held Failed slot loads again in place only as what it was made as: an id that was unknown (no runtime type) and an
// asset whose catalog entry now names another type stay Failed - no read, no decode - while a handle holds them, even after
// their asset changed; once nothing holds them, the next request makes each again from the catalog and it loads.
TEST(StreamableStateTable, AHeldFailedSlotOfAnUnknownIdOrAChangedTypeStaysFailedUntilReleased)
{
	CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
	const SAssetId64 unknown = TestId(1u);
	const SAssetId64 retyped = TestId(2u);
	world.AddAsset(retyped, test::STestAssetTypes::BlobIndex, { "fail-decode as a blob" });
	test::CLogCapture capture;

	CStreamableHandle first = world.Get().Request(std::span<const SAssetId64>(&unknown, 1u));
	CStreamableHandle firstRetyped = world.Get().Request(std::span<const SAssetId64>(&retyped, 1u));
	ASSERT_TRUE(first.WaitUntilComplete(10.0));
	ASSERT_TRUE(firstRetyped.WaitUntilComplete(10.0));
	const HAsset unknownSlot = first.GetSlot();
	const HAsset retypedSlot = firstRetyped.GetSlot();
	EXPECT_EQ(world.StateOf(unknownSlot), EAssetState::Failed);
	EXPECT_EQ(world.StateOf(retypedSlot), EAssetState::Failed);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 2u);

	// Both assets change while the first handles hold the Failed slots: the unknown id appears, the blob becomes a model.
	world.AddAsset(unknown, test::STestAssetTypes::BlobIndex, { "arrived" });
	world.SetChunks(retyped, { "now a model" });
	world.Catalog.Add(
		retyped, test::STestAssetTypes::ModelIndex, reflect::InvalidTypeId,
		FString::Format("/Project/Test/{:016x}", retyped.Value));
	world.Republish(retyped);
	world.Catalog.MarkChanged(unknown);
	world.Catalog.MarkChanged(retyped);
	world.Pump();
	const uint64 issued = world.Fake.GetIssuedGroupCount();
	{
		CStreamableHandle again = world.Get().Request(std::span<const SAssetId64>(&unknown, 1u));
		CStreamableHandle againRetyped = world.Get().Request(std::span<const SAssetId64>(&retyped, 1u));
		ASSERT_TRUE(again.WaitUntilComplete(10.0));
		ASSERT_TRUE(againRetyped.WaitUntilComplete(10.0));
		EXPECT_EQ(again.GetSlot(), unknownSlot);
		EXPECT_EQ(againRetyped.GetSlot(), retypedSlot);
		EXPECT_TRUE(again.HasFailures());
		EXPECT_TRUE(againRetyped.HasFailures());
	}
	EXPECT_EQ(world.Fake.GetIssuedGroupCount(), issued) << "nothing read while held";
	EXPECT_EQ(world.Types.Blob.Decodes, 1u) << "only the first, failed decode";
	EXPECT_EQ(world.Types.Model.Decodes, 0u) << "never decoded by the old slot's type";
	EXPECT_EQ(CountLines(capture, "LOAD001"), 2u);

	first.Release();
	firstRetyped.Release();
	world.Pump();
	CStreamableHandle loaded = world.Get().Request(std::span<const SAssetId64>(&unknown, 1u));
	CStreamableHandle loadedRetyped = world.Get().Request(std::span<const SAssetId64>(&retyped, 1u));
	ASSERT_TRUE(loaded.WaitUntilComplete(10.0));
	ASSERT_TRUE(loadedRetyped.WaitUntilComplete(10.0));
	EXPECT_FALSE(loaded.HasFailures());
	EXPECT_FALSE(loadedRetyped.HasFailures());
	EXPECT_EQ(world.TextOf(loaded.GetSlot()), "arrived");
	EXPECT_EQ(world.TextOf(loadedRetyped.GetSlot()), "now a model");
	EXPECT_EQ(world.Table.GetAssetType(loadedRetyped.GetSlot()), test::STestAssetTypes::ModelIndex)
		<< "made again with its new type";
	EXPECT_EQ(world.Types.Model.Decodes, 1u);
}

// At zero refs a slot nothing could revive, or whose payload is stale, is freed rather than Cached: a released transient
// (no id lookup finds it) and a Ready asset whose asset changed while a handle held it, released before its reload swapped
// in (the reload's decode held at the type's gate, then dropped with the slot) - each payload unloaded, Unloaded listed,
// the soft cache empty - and a request then loads the changed asset's new data.
TEST(StreamableStateTable, AReleasedTransientAndAnAssetChangedWhileHeldAreFreedNotCached)
{
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "v1" });
	SAssetHeapBlock bytes = world.Heap.Allocate(9u, 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
	std::memcpy(bytes.GetData(), "transient", 9u);
	CStreamableHandle transient = world.Engine().RegisterTransient(
		SDerivedIdentity { "Test.Generator", 9u }, test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId,
		std::span<const SAssetHeapBlock>(&bytes, 1u));
	CStreamableHandle held = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	ASSERT_TRUE(transient.WaitUntilComplete(10.0));
	ASSERT_TRUE(held.WaitUntilComplete(10.0));
	const HAsset transientSlot = transient.GetSlot();
	const HAsset slot = held.GetSlot();
	world.SetChunks(a, { "v2" });
	world.Republish(a);
	world.Catalog.MarkChanged(a);
	world.Types.Blob.DecodeGate.Close();
	world.Pump();
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready) << "held: the old payload serves while its reload loads";
	EXPECT_EQ(world.TextOf(slot), "v1");

	transient.Release();
	held.Release();
	world.Pump();
	world.Types.Blob.DecodeGate.Open();
	EXPECT_FALSE(world.Table.IsLive(transientSlot));
	EXPECT_FALSE(world.Table.IsLive(slot));
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unloaded), 2u);
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Reloaded), 0u) << "the reload went with its slot";
	EXPECT_EQ(world.Types.Blob.Destroyed, 2u);
	EXPECT_EQ(world.Get().GetStats().SoftCacheCount, 0u);
	CStreamableHandle again = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	ASSERT_TRUE(again.WaitUntilComplete(10.0));
	EXPECT_EQ(world.TextOf(again.GetSlot()), "v2");
}

// Cancel and Release never fail a slot: a cancelled read stops at once and its slot is freed; a released load is freed at
// the next Pump's zero-ref drain; neither publishes Failed.
TEST(StreamableStateTable, CancelAndReleaseFreeALoadNobodyWantsWithoutFailingIt)
{
	CStreamableTestWorld world(ManualDev());
	const SAssetId64 a = TestId(1u);
	const SAssetId64 b = TestId(2u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "a" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "b" });

	CStreamableHandle cancelled = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	const HAsset slotA = cancelled.GetSlot();
	ASSERT_TRUE(WaitForReads(world, 1u));
	cancelled.Cancel();
	EXPECT_FALSE(world.Table.IsLive(slotA)) << "freed at once";

	CStreamableHandle released = world.Get().Request(std::span<const SAssetId64>(&b, 1u));
	const HAsset slotB = released.GetSlot();
	released.Release();
	EXPECT_TRUE(world.Table.IsLive(slotB)) << "Release lets the next Pump decide";
	world.Pump();
	EXPECT_FALSE(world.Table.IsLive(slotB));
	world.Fake.CompleteAll();
	world.Pump();
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Failed), 0u);
	EXPECT_EQ(world.Get().GetStats().FailedTotal, 0u);
	EXPECT_TRUE(world.Get().IsIdle());
}

// Decision 36 over the fake provider: a failed group is a miss - the provider rebuilds (ReportReadFailure once) and the
// load reads the new chunks, with no Failed change; a second miss in the same load is Failed with LOAD001. Over a cooked
// catalog (no provider) a failed read is LOAD003.
TEST(StreamableStateTable, AFailedDevReadIsAMissRebuiltOnceAndACookedOneIsLoad003)
{
	{
		CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
		const SAssetId64 a = TestId(1u);
		const SAssetId64 b = TestId(2u);
		world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "first" });
		world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "second" });
		const FString fileA = world.FileOf(a);
		const FString fileB = world.FileOf(b);
		uint32 failsA = 1u;
		// a's first read fails (the rebuild republishes the same file, which then reads); every read of b's file fails.
		world.Fake.SetFaultHook([&] (const CFakeIoBackend::SReadInfo& Read)
		{
			CFakeIoBackend::SReadFault fault;
			if (Read.Path == fileA && failsA > 0u)
			{
				--failsA;
				fault.bFail = true;
			}
			fault.bFail = fault.bFail || Read.Path == fileB;
			return fault;
		});
		test::CLogCapture capture;
		const HAsset slotA = test::LoadNowWithin(world.Get(), a, 10.0);
		EXPECT_EQ(world.StateOf(slotA), EAssetState::Ready);
		EXPECT_EQ(world.TextOf(slotA), "first");
		EXPECT_EQ(world.Provider.ReadFailures, 1u) << "rebuilt once";
		EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
		const HAsset slotB = test::LoadNowWithin(world.Get(), b, 10.0);
		EXPECT_EQ(world.StateOf(slotB), EAssetState::Failed) << "the second miss of one load fails";
		EXPECT_EQ(world.Provider.ReadFailures, 2u);
		EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
		world.Pump();
		EXPECT_EQ(world.Get().GetStats().ReadFailuresTotal, 3u);
		EXPECT_EQ(world.Fake.ViolationCount(), 0u);
	}
	{
		CStreamableTestWorld world;
		const SAssetId64 a = TestId(1u);
		world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "cooked" });
		world.Fake.SetFaultHook([] (const CFakeIoBackend::SReadInfo&)
		{
			return CFakeIoBackend::SReadFault { 0.0, true };
		});
		test::CLogCapture capture;
		const HAsset slot = test::LoadNowWithin(world.Get(), a, 10.0);
		EXPECT_EQ(world.StateOf(slot), EAssetState::Failed);
		EXPECT_EQ(CountLines(capture, "LOAD003"), 1u);
		EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
	}
}


namespace
{
/**
 * A CBlockingIoBackend that refuses every read of the files it was told to (M8 decision 17's refusal, as a backend that
 * never takes a destination or codec reports it): such a group fails with bRefused, its first read named, nothing read;
 * every other group is the blocking backend's, reported in the same call. The world's fake wraps it.
 */
class CRefusingIoBackend final : public platform::IIoBackend
{
public:
	void Refuse (FStringView Path)
	{
		const std::lock_guard lock(Mutex);
		RefusedPaths.insert(FString(Path));
	}

	[[nodiscard]] virtual FStringView GetName () const noexcept override { return "Refusing"; }
	[[nodiscard]] virtual uint32 GetMaxReadBytes () const override { return Inner.GetMaxReadBytes(); }

	virtual platform::HIoFile OpenFile (FStringView Path, FString* OutError) override
	{
		const platform::HIoFile file = Inner.OpenFile(Path, OutError);
		const std::lock_guard lock(Mutex);
		if (file.IsValid() && RefusedPaths.contains(FString(Path)))
		{
			RefusedFiles.insert(file.Value);
		}
		return file;
	}

	virtual void CloseFile (platform::HIoFile File) override
	{
		{
			const std::lock_guard lock(Mutex);
			RefusedFiles.erase(File.Value);
		}
		Inner.CloseFile(File);
	}

	virtual void AttachGpuDevice (void* /*NativeDevice*/) override {}

	virtual platform::HIoBatch Issue (
		std::span<const platform::SIoRead> Reads,
		std::span<const uint32> GroupEnds,
		platform::EIoPriority Priority,
		platform::IIoCompletionSink& Sink) override
	{
		struct SOneGroup final : public platform::IIoCompletionSink
		{
			virtual void OnGroupsComplete (
				platform::HIoBatch,
				std::span<const platform::SIoGroupStatus> Groups) override
			{
				Status = Groups[0];
			}
			platform::SIoGroupStatus Status;
		};
		std::vector<platform::SIoGroupStatus> statuses;
		uint32 begin = 0u;
		for (uint32 group = 0u; group < GroupEnds.size(); ++group)
		{
			const uint32 end = GroupEnds[group];
			std::optional<uint32> refused;
			{
				const std::lock_guard lock(Mutex);
				for (uint32 read = begin; read < end && !refused; ++read)
				{
					refused =
						RefusedFiles.contains(Reads[read].File.Value) ? std::optional<uint32>(read) : std::nullopt;
				}
			}
			if (refused)
			{
				statuses.push_back(platform::SIoGroupStatus { group, true, *refused, true });
			}
			else
			{
				SOneGroup one;
				const uint32 ends[] = { end - begin };
				(void)Inner.Issue(Reads.subspan(begin, end - begin), ends, Priority, one);
				one.Status.Group = group;
				one.Status.FirstFailure += one.Status.bFailed ? begin : 0u;
				statuses.push_back(one.Status);
			}
			begin = end;
		}
		const platform::HIoBatch batch { ++NextBatch };
		if (!statuses.empty())
		{
			Sink.OnGroupsComplete(batch, statuses);
		}
		return batch;
	}

	virtual void Cancel (uint64 TagMask, uint64 TagValue) override { Inner.Cancel(TagMask, TagValue); }

	virtual bool GetGpuFence (platform::HIoBatch /*Batch*/, platform::SNativeFence& /*Out*/) const override
	{
		return false;
	}

	[[nodiscard]] virtual platform::SIoBackendStats GetStats () const override { return Inner.GetStats(); }

private:
	platform::CBlockingIoBackend Inner;
	std::mutex Mutex;
	std::set<FString> RefusedPaths;
	std::set<uint64> RefusedFiles;
	uint64 NextBatch = 0u;
};
}


// M8 decision 17: a group the backend refused is no DDC miss. In dev it fails its load at once with one LOAD001 naming the
// refusal - the provider hears no read failure and rebuilds nothing, the manager counts no read failure - and asking again
// stays silent; over a cooked catalog it is LOAD003. The request's other asset loads.
TEST(StreamableStateTable, ARefusedReadFailsOnceWithLoad001AndIsNotRebuilt)
{
	for (const bool bDev : { true, false })
	{
		SCOPED_TRACE(bDev ? "dev" : "cooked");
		CRefusingIoBackend refusing;
		CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = bDev, .Inner = &refusing, .Name = "Refusal" });
		const SAssetId64 a = TestId(1u);
		const SAssetId64 b = TestId(2u);
		world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "refused", "bulk" });
		world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "read" });
		refusing.Refuse(world.FileOf(a));
		test::CLogCapture capture;
		const HAsset slotA = test::LoadNowWithin(world.Get(), a, 10.0);
		const HAsset slotB = test::LoadNowWithin(world.Get(), b, 10.0);
		EXPECT_EQ(world.StateOf(slotA), EAssetState::Failed);
		EXPECT_EQ(world.StateOf(slotB), EAssetState::Ready);
		EXPECT_EQ(world.TextOf(slotB), "read");
		const FStringView code = bDev ? FStringView("LOAD001") : FStringView("LOAD003");
		EXPECT_EQ(CountLines(capture, code), 1u);
		EXPECT_EQ(CountLines(capture, "its read was refused"), 1u);
		EXPECT_EQ(CountLines(capture, bDev ? FStringView("LOAD003") : FStringView("LOAD001")), 0u);
		EXPECT_EQ(world.Provider.ReadFailures, 0u) << "a refusal is no DDC miss";
		EXPECT_EQ(world.Provider.Builds, 0u) << "nothing was rebuilt";
		(void)test::LoadNowWithin(world.Get(), a, 10.0);
		EXPECT_EQ(CountLines(capture, code), 1u) << "asking again stays silent";
		world.Pump();
		EXPECT_EQ(world.Get().GetStats().ReadFailuresTotal, 0u);
		EXPECT_EQ(world.Fake.ViolationCount(), 0u);
	}
}


// ---------------- V17: one load, two requests, one cancelled ----------------


namespace
{
enum class ECancelAt : uint8
{
	Building,
	Reading,
	Decoding,
	WaitingDeps,
	Finalizing,
};

void RunCancelCase (ECancelAt At)
{
	CStreamableTestWorld world(ManualDev());
	const SAssetId64 a = TestId(1u);
	const SAssetId64 dep = TestId(2u);
	const bool bDeps = At == ECancelAt::WaitingDeps;
	world.AddAsset(
		a, At == ECancelAt::Finalizing ? test::STestAssetTypes::ContinueIndex : test::STestAssetTypes::ModelIndex,
		{ "shared" });
	if (bDeps)
	{
		world.AddAsset(dep, test::STestAssetTypes::BlobIndex, { "dep" });
		world.Catalog.AddHardDependency(a, dep);
		world.Types.Blob.DecodeGate.Close();
	}
	if (At == ECancelAt::Building)
	{
		world.Provider.SetBuilding(a, test::CFakeBuildProvider::Held);
	}
	if (At == ECancelAt::Decoding)
	{
		world.Types.Model.DecodeGate.Close();
	}
	world.Types.Continue.ContinueSteps = 2u;

	uint32 firstRuns = 0u;
	uint32 secondRuns = 0u;
	CStreamableHandle first = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	first.OnComplete([&] (CStreamableHandle&) { ++firstRuns; });
	CStreamableHandle second = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	second.OnComplete([&] (CStreamableHandle&) { ++secondRuns; });
	const HAsset slot = first.GetSlot();
	ASSERT_TRUE(slot.IsValid());
	EXPECT_EQ(second.GetSlot(), slot) << "one asset, one HAsset";
	const SSlotRequester requester = world.Table.GetFirstRequester(slot);
	EXPECT_TRUE(requester.File.EndsWith("StreamableManagerTest.cpp")) << "the first request instigated the load";

	// Bring the load to the state, and prove it is there before the cancel.
	switch (At)
	{
		case ECancelAt::Building: ASSERT_EQ(world.StateOf(slot), EAssetState::Building); break;
		case ECancelAt::Reading:
			ASSERT_TRUE(WaitForReads(world, 1u));
			ASSERT_EQ(world.StateOf(slot), EAssetState::Reading);
			break;
		case ECancelAt::Decoding:
			ASSERT_TRUE(WaitForReads(world, 1u));
			world.Fake.CompleteAll();
			ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(slot) == EAssetState::Decoding; }));
			ASSERT_TRUE(world.Types.Model.DecodeGate.WaitForEntered(1u));
			break;
		case ECancelAt::WaitingDeps:
			ASSERT_TRUE(WaitForReads(world, 2u));
			world.Fake.CompleteAll();
			ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(slot) == EAssetState::WaitingDeps; }));
			break;
		case ECancelAt::Finalizing:
			ASSERT_TRUE(WaitForReads(world, 1u));
			world.Fake.CompleteAll();
			ASSERT_TRUE(WaitFor(world, [&] { return world.Types.Continue.Finalizes == 1u; }));
			ASSERT_EQ(world.StateOf(slot), EAssetState::Finalizing);
			break;
	}
	first.Cancel();
	EXPECT_TRUE(world.Table.IsLive(slot)) << "the other request still pins it";

	// Let it finish.
	if (At == ECancelAt::Building)
	{
		world.Provider.Finish(a);
	}
	world.Types.Model.DecodeGate.Open();
	world.Types.Blob.DecodeGate.Open();
	std::vector<SStreamableChange> changes;
	for (uint32 frame = 0u; frame < 50u && !(second.IsComplete() && secondRuns == 1u); ++frame)
	{
		world.Fake.CompleteAll();
		(void)world.Get().PumpUntil(
			[&] { return world.Fake.GetPendingGroupCount() > 0u || world.StateOf(slot) == EAssetState::Ready; }, 1.0);
		world.Fake.CompleteAll();
		world.Pump();
		changes.insert(changes.end(), world.Get().GetChanges().begin(), world.Get().GetChanges().end());
	}
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slot), "shared");
	EXPECT_EQ(CountChanges(changes, EAssetChange::Failed), 0u);
	world.Pump();
	EXPECT_EQ(secondRuns, 1u) << "the surviving callback runs once";
	EXPECT_EQ(firstRuns, 0u) << "the cancelled one never runs";
	EXPECT_EQ(world.Fake.ViolationCount(), 0u);
}
}


TEST(StreamableCancel, CancellingTheInstigatingRequestWhileBuildingLeavesTheLoadToTheOther)
{
	RunCancelCase(ECancelAt::Building);
}

TEST(StreamableCancel, CancellingTheInstigatingRequestWhileReadingLeavesTheLoadToTheOther)
{
	RunCancelCase(ECancelAt::Reading);
}

TEST(StreamableCancel, CancellingTheInstigatingRequestWhileDecodingLeavesTheLoadToTheOther)
{
	RunCancelCase(ECancelAt::Decoding);
}

TEST(StreamableCancel, CancellingTheInstigatingRequestWhileWaitingForDepsLeavesTheLoadToTheOther)
{
	RunCancelCase(ECancelAt::WaitingDeps);
}

TEST(StreamableCancel, CancellingTheInstigatingRequestWhileFinalizingLeavesTheLoadToTheOther)
{
	RunCancelCase(ECancelAt::Finalizing);
}

// A loading owner holds its hard dependencies itself (§8.7): a ref taken on it mid-load (CLoadSet::AddSlot) keeps its
// dependency loading after the request that pinned both is released or cancelled, and the owner finalizes after it, with
// it, failing nothing.
TEST(StreamableCancel, AnOwnerHeldMidLoadKeepsItsDependencyWhenItsRequestGoes)
{
	for (const bool bCancel : { false, true })
	{
		SCOPED_TRACE(bCancel ? "Cancel" : "Release");
		CStreamableTestWorld world(ManualDev());
		const SAssetId64 owner = TestId(1u);
		const SAssetId64 dep = TestId(2u);
		world.AddAsset(
			owner, test::STestAssetTypes::ModelIndex,
			{ FString::Format("model hard {}", test::TestGuid(2u).ToString()) });
		world.AddAsset(dep, test::STestAssetTypes::BlobIndex, { "dep" });
		world.Catalog.AddHardDependency(owner, dep);
		world.Types.Blob.DecodeGate.Close();

		CStreamableHandle request = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
		const HAsset ownerSlot = request.GetSlot();
		const HAsset depSlot = world.Table.Find(dep);
		ASSERT_TRUE(WaitForReads(world, 2u));
		world.Fake.CompleteAll();
		ASSERT_TRUE(WaitFor(world, [&]
		{
			return world.StateOf(ownerSlot) == EAssetState::WaitingDeps
				&& world.StateOf(depSlot) == EAssetState::Decoding;
		}));
		ASSERT_TRUE(world.Types.Blob.DecodeGate.WaitForEntered(1u));
		EXPECT_EQ(world.CountOf(depSlot, ESlotCount::Private), 1u) << "the loading owner's own ref";

		CLoadSet keep("Keep");
		keep.AddSlot(ownerSlot);
		if (bCancel)
		{
			request.Cancel();
		}
		else
		{
			request.Release();
		}
		world.Pump();
		EXPECT_TRUE(world.Table.IsLive(depSlot)) << "the dependency goes on loading";
		world.Types.Blob.DecodeGate.Open();
		ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(ownerSlot) == EAssetState::Ready; }));
		EXPECT_EQ(world.StateOf(depSlot), EAssetState::Ready);
		const auto* model = static_cast<const test::STestModel*>(assets::detail::GetPayload(ownerSlot));
		ASSERT_EQ(model->Deps.size(), 1u);
		EXPECT_EQ(model->Deps[0], depSlot);
		EXPECT_TRUE(model->bDepsSettled) << "dependencies first, and still there";
		EXPECT_EQ(world.CountOf(depSlot, ESlotCount::Private), 1u);
		world.Pump();
		EXPECT_EQ(world.Get().GetStats().FailedTotal, 0u);
		keep.Clear();
	}
}


// ---------------- V18: a reused slot and stale results ----------------

// The slot of a cancelled load comes back (LIFO free list) with a new generation for another asset; the earlier
// occupant's I/O group, decode output and build result, delivered after the reuse, are each discarded; the occupant's
// payload is its own and, after the world shuts down, the heap's counters are back at zero.
TEST(StreamableReuse, AStaleGroupDecodeAndBuildResultOfAFreedSlotsEarlierOccupantAreDiscarded)
{
	auto world = std::make_unique<CStreamableTestWorld>(ManualDev());
	const SAssetId64 old1 = TestId(1u);
	const SAssetId64 old2 = TestId(2u);
	const SAssetId64 old3 = TestId(3u);
	const SAssetId64 next = TestId(4u);
	world->AddAsset(old1, test::STestAssetTypes::BlobIndex, { "old-io" });
	world->AddAsset(old2, test::STestAssetTypes::ModelIndex, { "old-decode" });
	world->AddAsset(old3, test::STestAssetTypes::BlobIndex, { "old-build" });
	world->AddAsset(next, test::STestAssetTypes::WorkerIndex, { "occupant" });

	// A stale I/O group: the read held, the load cancelled, the index reused, then the old group reported.
	CStreamableHandle stale = world->Get().Request(std::span<const SAssetId64>(&old1, 1u));
	const HAsset oldSlot = stale.GetSlot();
	ASSERT_TRUE(WaitForReads(*world, 1u));
	stale.Cancel();
	CStreamableHandle occupant = world->Get().Request(std::span<const SAssetId64>(&next, 1u));
	const HAsset slot = occupant.GetSlot();
	EXPECT_EQ(slot.Index, oldSlot.Index);
	EXPECT_NE(slot.Generation, oldSlot.Generation);
	// The cancelled group reported at the cancel (as DirectStorage may report a cancelled read late); the dispatcher hands it
	// back only now, after the reuse, tagged with the earlier occupant.
	ASSERT_TRUE(WaitForReads(*world, 1u));
	(void)world->Get().PumpUntil([] { return false; }, 0.05);
	EXPECT_GE(world->Dispatcher.GetStats().StaleResults, 1u) << "the earlier occupant's group came back";
	EXPECT_EQ(world->StateOf(slot), EAssetState::Reading) << "and changed nothing";

	// A stale decode output: the old load's decode held at the gate, the load cancelled, its slot reused, then released.
	world->Types.Model.DecodeGate.Close();
	CStreamableHandle decoding = world->Get().Request(std::span<const SAssetId64>(&old2, 1u));
	const HAsset decodeSlot = decoding.GetSlot();
	ASSERT_TRUE(WaitForReads(*world, 2u));
	world->Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(*world, [&] { return world->StateOf(decodeSlot) == EAssetState::Decoding; }));
	ASSERT_TRUE(world->Types.Model.DecodeGate.WaitForEntered(1u));
	decoding.Cancel();
	world->Provider.SetBuilding(old3, test::CFakeBuildProvider::Held);
	CStreamableHandle building = world->Get().Request(std::span<const SAssetId64>(&old3, 1u));
	const HAsset buildSlot = building.GetSlot();
	EXPECT_EQ(buildSlot.Index, decodeSlot.Index) << "the decoding slot's index, reused";
	EXPECT_EQ(world->StateOf(buildSlot), EAssetState::Building);
	world->Types.Model.DecodeGate.Open();
	(void)world->Get().PumpUntil([&] { return world->Types.Model.Decodes == 1u; }, 5.0);
	(void)world->Get().PumpUntil([] { return false; }, 0.05);
	EXPECT_EQ(world->StateOf(buildSlot), EAssetState::Building) << "the stale decode output changed nothing";
	EXPECT_EQ(world->Types.Model.Finalizes, 0u);

	// A stale build result: the building load cancelled, then its build finishes.
	building.Cancel();
	world->Provider.Finish(old3);
	ASSERT_TRUE(occupant.WaitUntilComplete(10.0));
	world->Pump();
	EXPECT_EQ(world->TextOf(slot), "occupant") << "the occupant's own bytes";
	EXPECT_EQ(world->Table.Find(old3), HAsset {}) << "nothing loaded the cancelled asset";
	EXPECT_EQ(world->Types.Blob.Finalizes, 0u);
	EXPECT_EQ(world->Fake.ViolationCount(), 0u);

	occupant.Release();
	world->ShutDown();
	for (const EAssetHeapClass heapClass : { EAssetHeapClass::Io, EAssetHeapClass::Decode, EAssetHeapClass::Payload })
	{
		EXPECT_EQ(world->Heap.GetClassCounters(heapClass).Bytes, 0u) << static_cast<int>(heapClass);
	}
	EXPECT_EQ(world->Heap.GetTotal().Blocks, 0u);
	EXPECT_EQ(world->LeakedSlots, 0u);
}


// A worker-built payload nobody finalizes is destroyed with its type's Unload before its blocks go (the destructor counter
// moves), both when its load is cancelled while the manager holds its decode output (WaitingDeps) and when its decode
// finishes after the cancel (the completion dropped unrun hands the job back); afterwards the heap's counters are zero.
TEST(StreamableReuse, ADiscardedWorkerBuiltPayloadIsDestroyedWithItsTypesCode)
{
	auto world = std::make_unique<CStreamableTestWorld>(ManualDev());
	const SAssetId64 waiting = TestId(1u);
	const SAssetId64 dep = TestId(2u);
	const SAssetId64 late = TestId(3u);
	world->AddAsset(waiting, test::STestAssetTypes::WorkerIndex, { "waits for its dependency" });
	world->AddAsset(dep, test::STestAssetTypes::BlobIndex, { "dep" });
	world->AddAsset(late, test::STestAssetTypes::WorkerIndex, { "decoded after its cancel" });
	world->Catalog.AddHardDependency(waiting, dep);
	world->Types.Blob.DecodeGate.Close();

	CStreamableHandle first = world->Get().Request(std::span<const SAssetId64>(&waiting, 1u));
	const HAsset slot = first.GetSlot();
	ASSERT_TRUE(WaitForReads(*world, 2u));
	world->Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(*world, [&] { return world->StateOf(slot) == EAssetState::WaitingDeps; }));
	ASSERT_EQ(world->Types.Worker.Decodes, 1u);
	first.Cancel();
	EXPECT_EQ(world->Types.Worker.Destroyed, 1u) << "the held decode output's payload, destroyed at the cancel";
	EXPECT_EQ(world->Types.Worker.Unloads, 1u);
	world->Types.Blob.DecodeGate.Open();

	world->Types.Worker.DecodeGate.Close();
	CStreamableHandle second = world->Get().Request(std::span<const SAssetId64>(&late, 1u));
	const HAsset lateSlot = second.GetSlot();
	ASSERT_TRUE(WaitForReads(*world, 1u));
	world->Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(*world, [&] { return world->StateOf(lateSlot) == EAssetState::Decoding; }));
	ASSERT_TRUE(world->Types.Worker.DecodeGate.WaitForEntered(2u));
	second.Cancel();
	world->Types.Worker.DecodeGate.Open();
	EXPECT_TRUE(WaitFor(*world, [&] { return world->Types.Worker.Destroyed == 2u; }))
		<< "the dropped completion's payload";
	EXPECT_EQ(world->Types.Worker.Decodes, 2u);
	EXPECT_EQ(world->Types.Worker.Finalizes, 0u);
	EXPECT_EQ(world->Fake.ViolationCount(), 0u);

	world->ShutDown();
	for (const EAssetHeapClass heapClass : { EAssetHeapClass::Io, EAssetHeapClass::Decode, EAssetHeapClass::Payload })
	{
		EXPECT_EQ(world->Heap.GetClassCounters(heapClass).Bytes, 0u) << static_cast<int>(heapClass);
	}
	EXPECT_EQ(world->Types.Worker.Destroyed, 2u) << "nothing destroyed twice";
}


// ---------------- Decisions 52 and 53 ----------------

// An id the catalog adds only when its scan completes stays Queued (no slot, no LOAD001) and loads in the Pump after;
// an id still unknown after the scan fails with LOAD001 once, and asking again is silent.
TEST(StreamableScan, AnIdNotKnownYetWaitsForTheScanAndAnUnknownOneFailsOnceAfterIt)
{
	CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
	const SAssetId64 later = TestId(1u);
	const SAssetId64 never = TestId(2u);
	world.Catalog.SetInitialScanComplete(false);
	test::CLogCapture capture;
	CStreamableHandle pending = world.Get().Request(std::span<const SAssetId64>(&later, 1u));
	CStreamableHandle unknown = world.Get().Request(std::span<const SAssetId64>(&never, 1u));
	world.Pump();
	world.Pump();
	EXPECT_FALSE(pending.IsComplete());
	EXPECT_FALSE(pending.GetSlot().IsValid()) << "no slot while not known yet";
	EXPECT_FALSE(unknown.IsComplete());
	EXPECT_FALSE(world.Get().IsIdle());
	EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);

	world.AddAsset(later, test::STestAssetTypes::BlobIndex, { "committed by the scan" });
	world.Catalog.SetInitialScanComplete(true);
	world.Pump();
	ASSERT_TRUE(pending.WaitUntilComplete(10.0));
	EXPECT_FALSE(pending.HasFailures());
	EXPECT_EQ(world.TextOf(pending.GetSlot()), "committed by the scan");
	ASSERT_TRUE(unknown.WaitUntilComplete(10.0));
	EXPECT_TRUE(unknown.HasFailures());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	CStreamableHandle again = world.Get().Request(std::span<const SAssetId64>(&never, 1u));
	world.Pump();
	EXPECT_TRUE(again.HasFailures());
	EXPECT_EQ(again.GetSlot(), unknown.GetSlot());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
}

// A path-only constant still unknown after the scan is one Failed slot, like an unknown id: asked again by any number of
// load sets it is the same slot and LOAD001 is logged once; once the path exists, the next request loads it and the
// path's Failed slot goes.
TEST(StreamableScan, AnUnknownPathIsOneFailedSlotLoggedOnceHoweverOftenItIsAsked)
{
	constexpr SAssetRefConst missing = FRT_ASSET("/Project/Data/Missing.bin");
	CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
	test::CLogCapture capture;
	const auto failedSlots = [&]
	{
		uint32 count = 0u;
		world.Table.ForEachLive([&] (HAsset Slot) { count += world.StateOf(Slot) == EAssetState::Failed ? 1u : 0u; });
		return count;
	};
	for (uint32 i = 0u; i < 3u; ++i)
	{
		CLoadSet level("Level");
		level.Preload({ missing });
		ASSERT_TRUE(level.WaitUntilComplete(10.0));
		world.Pump();
	}
	EXPECT_EQ(world.Table.GetLiveCount(), 1u) << "one slot for the path";
	EXPECT_EQ(failedSlots(), 1u);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "logged once";

	const SAssetId64 id = TestId(1u);
	world.AddAsset(id, test::STestAssetTypes::BlobIndex, { "found" });
	world.Catalog.Add(id, test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId, "/Project/Data/Missing.bin");
	CLoadSet found("Found");
	found.Preload({ missing });
	ASSERT_TRUE(found.WaitUntilComplete(10.0));
	EXPECT_EQ(failedSlots(), 0u) << "the path's Failed slot went";
	EXPECT_EQ(world.TextOf(world.Table.Find(id)), "found");
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
}

// An unknown id or path is a content error, not decision 51's wrong type: the typeless Failed slot made for it gives every
// typed accessor - a typed load (test::LoadNowWithin, then LoadNow<T> of the Failed slot), CStreamableHandle::Get<T>,
// TAssetRef<T>::Get, a typed handle made from the path's slot - an empty handle or null and takes no ref; the log holds
// only each failure's own LOAD001 line, no "a handle of type ..." line, and Debug does not assert (an assert would end
// this process).
TEST(StreamableScan, TypedAccessToAnUnknownIdOrPathIsEmptyWithItsOneLoad001LineAndNoAssert)
{
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	constexpr SAssetRefConst missingPath = FRT_ASSET("/Project/Data/Gone.bin");
	CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
	const SAssetId64 gone = TestId(7u);
	test::CLogCapture capture;

	const TAssetPtr<test::STestBlob> loaded =
		test::LoadNowWithin(world.Get(), TSoftAssetRef<test::STestBlob> { gone }, 10.0);
	EXPECT_FALSE(loaded.IsValid()) << "a reference that does not resolve is empty";
	const HAsset slot = world.Table.Find(gone);
	ASSERT_TRUE(world.Table.IsLive(slot)) << "the unknown id's Failed slot stays (one per id, §8.9)";
	EXPECT_EQ(world.StateOf(slot), EAssetState::Failed);
	CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&gone, 1u));
	ASSERT_TRUE(handle.WaitUntilComplete(10.0));
	EXPECT_TRUE(handle.HasFailures());
	const uint32 publicRefs = world.CountOf(slot, ESlotCount::Public);
	EXPECT_FALSE(handle.Get<test::STestBlob>().IsValid());
	EXPECT_FALSE(world.Get().LoadNow(TSoftAssetRef<test::STestBlob> { gone }).IsValid())
		<< "LoadNow<T> of the Failed slot: complete at once, empty";
	EXPECT_EQ(TAssetRef<test::STestBlob> { gone }.Get(), nullptr) << "a hard reference to a deleted asset reads null";
	EXPECT_EQ(world.CountOf(slot, ESlotCount::Public), publicRefs) << "no typed handle took a ref";

	CLoadSet level("Level");
	level.Preload({ missingPath });
	ASSERT_TRUE(level.WaitUntilComplete(10.0));
	HAsset pathSlot;
	world.Table.ForEachLive([&] (HAsset Live) { pathSlot = Live != slot ? Live : pathSlot; });
	ASSERT_TRUE(world.Table.IsLive(pathSlot)) << "the unknown path's Failed slot";
	EXPECT_EQ(world.StateOf(pathSlot), EAssetState::Failed);
	EXPECT_FALSE(TAssetPtr<test::STestBlob>::FromSlot(pathSlot).IsValid());
	EXPECT_FALSE(assets::detail::IsSlotOfType(pathSlot, test::CScopedTestTypes::Find<test::STestBlob>()));

	EXPECT_EQ(CountLines(capture, "LOAD001"), 2u) << "one line per failure: the id's and the path's";
	EXPECT_EQ(CountLines(capture, "a handle of"), 0u) << "no wrong-type line";
	world.Pump();
}

// A wait drives the catalog's commits (Tick(Wait)): a LoadNow of an id the "registry" commits during the wait waits for
// exactly that record, not for the whole scan. (LoadNow's High request and wait, the wait bounded: a regression fails the
// test instead of spinning on the catalog's deadline for good.)
TEST(StreamableScan, ALoadNowDrivesTheCatalogsCommitsUntilItsOwnRecordArrives)
{
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	world.Catalog.SetInitialScanComplete(false);
	uint32 waitTicks = 0u;
	world.Catalog.OnTick = [&] (EPumpScope Scope)
	{
		if (Scope == EPumpScope::Wait && ++waitTicks == 3u)
		{
			world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "font" });   // the delta with the record commits
		}
	};
	world.Catalog.NextDeadline = 0.0;   // the registry has more to commit at once
	CStreamableHandle load = world.Get().Request(std::span<const SAssetId64>(&a, 1u), ELoadPriority::High);
	ASSERT_TRUE(load.WaitUntilComplete(10.0));
	const HAsset slot = load.GetSlot();
	world.Catalog.NextDeadline = -1.0;
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slot), "font");
	EXPECT_FALSE(world.Catalog.IsInitialScanComplete()) << "the scan is still running: only the record was waited for";
	EXPECT_GE(waitTicks, 3u);
}

// Decision 52's commits inside a wait are drained in that wait: the record a wait commits for the request it waits for does
// not mark the slot that wait then loads as changed - released, it stays Cached; held and Failed, asking again stays
// silent - while a slot that predates such a commit still takes its change at the next Pump (Cached: freed, then loaded
// anew).
TEST(StreamableScan, ARecordCommittedInsideAWaitDoesNotMarkWhatThatWaitLoadedAsChanged)
{
	CStreamableTestWorld world;
	const SAssetId64 font = TestId(1u);
	const SAssetId64 broken = TestId(2u);
	const SAssetId64 earlier = TestId(3u);
	const SAssetId64 extra = TestId(4u);
	world.AddAsset(earlier, test::STestAssetTypes::BlobIndex, { "earlier v1" });
	world.AddAsset(extra, test::STestAssetTypes::BlobIndex, { "extra" });
	{
		CStreamableHandle first = world.Get().Request(std::span<const SAssetId64>(&earlier, 1u));
		ASSERT_TRUE(first.WaitUntilComplete(10.0));
	}
	world.Pump();
	const HAsset earlierSlot = world.Table.Find(earlier);
	ASSERT_EQ(world.StateOf(earlierSlot), EAssetState::Cached);

	// What the "registry" commits at the next Wait tick, each with the change note a commit makes.
	world.Catalog.SetInitialScanComplete(false);
	std::vector<std::function<void()>> commits;
	world.Catalog.OnTick = [&] (EPumpScope Scope)
	{
		if (Scope == EPumpScope::Wait && !commits.empty())
		{
			std::vector<std::function<void()>> now;
			now.swap(commits);
			for (const std::function<void()>& commit : now)
			{
				commit();
			}
		}
	};
	test::CLogCapture capture;
	commits.push_back([&]
	{
		world.AddAsset(font, test::STestAssetTypes::BlobIndex, { "font" });
		world.Catalog.MarkChanged(font);
	});
	{
		CStreamableHandle load = world.Get().Request(std::span<const SAssetId64>(&font, 1u), ELoadPriority::High);
		ASSERT_TRUE(load.WaitUntilComplete(10.0));
	}
	const HAsset fontSlot = world.Table.Find(font);
	world.Pump();
	EXPECT_TRUE(world.Table.IsLive(fontSlot));
	EXPECT_EQ(world.StateOf(fontSlot), EAssetState::Cached) << "loaded from the committed record: not changed since";
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unloaded), 0u);

	commits.push_back([&]
	{
		world.AddAsset(broken, test::STestAssetTypes::BlobIndex, { "fail-decode" });
		world.Catalog.MarkChanged(broken);
	});
	CStreamableHandle held = world.Get().Request(std::span<const SAssetId64>(&broken, 1u), ELoadPriority::High);
	ASSERT_TRUE(held.WaitUntilComplete(10.0));
	EXPECT_TRUE(held.HasFailures());
	world.Pump();
	const uint32 decodes = world.Types.Blob.Decodes;
	CStreamableHandle again = world.Get().Request(std::span<const SAssetId64>(&broken, 1u));
	ASSERT_TRUE(again.WaitUntilComplete(10.0));
	EXPECT_TRUE(again.HasFailures());
	EXPECT_EQ(world.Types.Blob.Decodes, decodes) << "not retried: its asset did not change after it loaded";
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);

	commits.push_back([&]
	{
		world.SetChunks(earlier, { "earlier v2" });
		world.Republish(earlier);
		world.Catalog.MarkChanged(earlier);
	});
	{
		CStreamableHandle other = world.Get().Request(std::span<const SAssetId64>(&extra, 1u), ELoadPriority::High);
		ASSERT_TRUE(other.WaitUntilComplete(10.0));
	}
	EXPECT_TRUE(commits.empty()) << "committed inside that wait";
	world.Pump();
	EXPECT_FALSE(world.Table.IsLive(earlierSlot))
		<< "it predates the commit: changed, and freed as an unheld Cached slot";
	CStreamableHandle reloaded = world.Get().Request(std::span<const SAssetId64>(&earlier, 1u));
	ASSERT_TRUE(reloaded.WaitUntilComplete(10.0));
	EXPECT_EQ(world.TextOf(reloaded.GetSlot()), "earlier v2");
}

// Decision 53's wake: a group the backend reports on another thread, 50 ms after its read was issued, wakes the waiting
// PumpUntil within 10 ms of the report (the best of three tries, so one descheduled moment on a loaded machine does not
// fail it); the report itself is made by a helper thread through the ManualStep fake, so the Windows timer's granularity
// cannot delay it. The wait is LoadNow's (a High request and its wait) with a 5 s timeout, so a broken wake fails the test
// instead of hanging the run.
TEST(StreamableWake, AGroupReportedOnAnotherThreadWakesTheWaitAtOnce)
{
	double best = 1e9;
	for (uint32 attempt = 0u; attempt < 3u && best > 0.010; ++attempt)
	{
		CStreamableTestWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
		const SAssetId64 a = TestId(1u + attempt);
		world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "late" });
		std::atomic<int64> reportedAt { 0 };
		const auto start = std::chrono::steady_clock::now();
		std::thread backend([&] ()
		{
			if (!test::WaitUntil([&] { return world.Fake.GetPendingGroupCount() == 1u; }, std::chrono::seconds(10)))
			{
				return;
			}
			std::this_thread::sleep_until(start + std::chrono::milliseconds(50));
			reportedAt = std::chrono::steady_clock::now().time_since_epoch().count();
			(void)world.Fake.CompleteNext();
		});
		CStreamableHandle load = world.Get().Request(std::span<const SAssetId64>(&a, 1u), ELoadPriority::High);
		const bool bLoaded = load.WaitUntilComplete(5.0);
		const auto end = std::chrono::steady_clock::now();
		backend.join();
		EXPECT_TRUE(bLoaded);
		EXPECT_EQ(world.StateOf(load.GetSlot()), EAssetState::Ready);
		ASSERT_NE(reportedAt.load(), 0);
		EXPECT_GE(std::chrono::duration<double>(end - start).count(), 0.050) << "it waited for the report";
		const double latency = std::chrono::duration<double>(
			end.time_since_epoch() - std::chrono::steady_clock::duration(reportedAt.load())).count();
		best = std::min(best, latency);
	}
	EXPECT_LT(best, 0.010) << "the wait woke within 10 ms of the report (best of three: " << best << " s)";
}

// A wait nothing can end returns false at once - long before its timeout, which only bounds a regression - with one
// "wait cannot progress" line and the dump.
TEST(StreamableWake, AWaitOnABuildThatFailedReturnsFalseWithoutATimeout)
{
	CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "never" });
	world.Provider.SetFailed(a, "no");
	test::CLogCapture capture;
	CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	const HAsset slot = handle.GetSlot();
	const auto start = std::chrono::steady_clock::now();
	EXPECT_FALSE(world.Get().PumpUntil([&] { return assets::detail::IsReady(slot); }, 10.0));
	EXPECT_LT(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), 2.0);
	EXPECT_EQ(world.StateOf(slot), EAssetState::Failed);
	EXPECT_EQ(CountLines(capture, "wait cannot progress"), 1u);
	EXPECT_EQ(CountLines(capture, "Failed"), 1u) << "the dump lists the Failed slot";
}

// A callback that LoadNows a second asset: both appear in that Pump's GetChanges; the second's callback, made ready inside
// the nested wait, runs once, in the next Pump.
TEST(StreamableCallbacks, ACallbacksNestedLoadNowPublishesInTheSamePumpAndItsCallbackRunsAFrameLater)
{
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	const SAssetId64 b = TestId(2u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "a" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "b" });
	uint32 aRuns = 0u;
	uint32 bRuns = 0u;
	uint64 bFrame = 0u;
	CStreamableHandle inner;
	CStreamableHandle outer = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	outer.OnComplete([&] (CStreamableHandle& Handle)
	{
		++aRuns;
		EXPECT_TRUE(Handle.IsComplete());
		inner = world.Get().Request(std::span<const SAssetId64>(&b, 1u));
		inner.OnComplete([&] (CStreamableHandle&)
		{
			++bRuns;
			bFrame = world.Frame;
		});
		EXPECT_TRUE(inner.WaitUntilComplete(10.0)) << "a nested wait inside a callback is allowed";
	});
	ASSERT_TRUE(world.Get().PumpUntil([&] { return assets::detail::IsReady(world.Table.Find(a)); }, 10.0));
	EXPECT_EQ(aRuns, 0u) << "a wait runs no callback";
	world.Pump();
	EXPECT_EQ(aRuns, 1u);
	EXPECT_EQ(bRuns, 0u) << "made ready inside step 9: not in its local list";
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Published), 2u) << "both in one GetChanges";
	const uint64 frame = world.Frame;
	world.Pump();
	EXPECT_EQ(bRuns, 1u);
	EXPECT_EQ(bFrame, frame + 1u);
	world.Pump();
	EXPECT_EQ(aRuns, 1u);
	EXPECT_EQ(bRuns, 1u);
}

// A nested wait (a load and its wait outside the Pump: test::LoadNowWithin) runs no ready callback, publishes nothing
// (GetChanges keeps the last Pump's list) and frees nothing a released handle left at zero; the next Pump does all three.
TEST(StreamableCallbacks, ANestedWaitRunsNoCallbackPublishesNothingAndFreesNothing)
{
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	const SAssetId64 b = TestId(2u);
	const SAssetId64 c = TestId(3u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "a" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "b" });
	world.AddAsset(c, test::STestAssetTypes::BlobIndex, { "c" });
	uint32 runs = 0u;
	CStreamableHandle first = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	first.OnComplete([&] (CStreamableHandle&) { ++runs; });
	ASSERT_TRUE(first.WaitUntilComplete(10.0));
	world.Pump();
	ASSERT_EQ(runs, 1u);
	ASSERT_EQ(world.Get().GetChanges().size(), 1u);

	CStreamableHandle second = world.Get().Request(std::span<const SAssetId64>(&b, 1u));
	second.OnComplete([&] (CStreamableHandle&) { ++runs; });
	ASSERT_TRUE(second.WaitUntilComplete(10.0));
	first.Release();
	const HAsset slotA = world.Table.Find(a);
	const HAsset slotC = test::LoadNowWithin(world.Get(), c, 10.0);
	EXPECT_TRUE(assets::detail::IsReady(slotC));
	EXPECT_EQ(runs, 1u);
	ASSERT_EQ(world.Get().GetChanges().size(), 1u) << "still the last Pump's list";
	EXPECT_EQ(world.Get().GetChanges()[0].Id, a);
	EXPECT_EQ(world.StateOf(slotA), EAssetState::Ready) << "no zero-ref drain inside a wait";
	world.Pump();
	EXPECT_EQ(runs, 2u);
	EXPECT_EQ(world.Get().GetChanges().size(), 2u) << "b and c";
	EXPECT_EQ(world.StateOf(slotA), EAssetState::Cached);
}


namespace
{
CStreamableHandle RequestBlob (CStreamableTestWorld& World, uint32 Number)
{
	const SAssetId64 id = TestId(Number);
	if (!World.Catalog.Contains(id))
	{
		World.AddAsset(id, test::STestAssetTypes::BlobIndex, { FString::Format("blob {}", Number) });
	}
	return World.Get().Request(std::span<const SAssetId64>(&id, 1u));
}

// A request whose callback owns the handle, as an object does that holds its handle and is kept by its callback.
std::weak_ptr<CStreamableHandle> RequestOwnedByItsCallback (CStreamableTestWorld& World, uint32 Number)
{
	const auto owner = std::make_shared<CStreamableHandle>(RequestBlob(World, Number));
	owner->OnComplete([owner] (CStreamableHandle&) {});
	return owner;
}

// What a callback holds that does something as it goes.
std::shared_ptr<void> AtEnd (std::function<void()> Run)
{
	return std::shared_ptr<void>(nullptr, [run = std::move(Run)] (void*) { run(); });
}

// Open requests are open, no more and no fewer, and each of the next ones has a record of its own.
void ExpectRequestsWhole (CStreamableTestWorld& World, uint32 Open)
{
	EXPECT_EQ(World.Get().GetStats().Requests, Open);
	std::vector<CStreamableHandle> next;
	for (uint32 number = 91u; number <= 94u; ++number)
	{
		next.push_back(RequestBlob(World, number));
	}
	for (uint32 number = 91u; number <= 94u; ++number)
	{
		EXPECT_EQ(next[number - 91u].GetId(), TestId(number)) << "another request has its record";
	}
	EXPECT_EQ(World.Get().GetStats().Requests, Open + 4u);
}

// A callback whose code is, for the test, in the image of a game module: ImageOf's. What it holds goes with it.
TUniqueFunction<void(CStreamableHandle&)> MakeModuleCallback (std::shared_ptr<void> Held, uint32& Runs)
{
	return [held = std::move(Held), &Runs] (CStreamableHandle&) { ++Runs; };
}

platform::SModuleImage ImageOf (const TUniqueFunction<void(CStreamableHandle&)>& Callback)
{
	const uint8* const invoker = static_cast<const uint8*>(Callback.GetInvoker());
	return platform::SModuleImage { invoker, invoker + 1 };
}

void RunBarrier (CStreamableTestWorld& World, const platform::SModuleImage& Image)
{
	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&World] { World.Pool.CancelAllAndDrain(); };
	platform::RunModuleRelease(Image, steps);
	World.Pool.BumpEpoch();
}
}


// The callback of a request owns the request's handle, so ending the request destroys the very handle it is ended through. The
// request ends once: its record is free once, and nothing is written into the handle that is gone.
TEST(StreamableCallbacks, ACallbackThatOwnsItsRequestsHandleGoesWithTheRequest)
{
	enum class EEnd
	{
		Release,
		Cancel,
		NewRequest
	};
	for (const EEnd end : { EEnd::Release, EEnd::Cancel, EEnd::NewRequest })
	{
		SCOPED_TRACE(static_cast<int>(end));
		CStreamableTestWorld world;
		CStreamableHandle other = RequestBlob(world, 3u);
		const std::weak_ptr<CStreamableHandle> owned = RequestOwnedByItsCallback(world, 1u);
		CStreamableHandle* const handle = owned.lock().get();
		ASSERT_NE(handle, nullptr);
		switch (end)
		{
			case EEnd::Release: handle->Release(); break;
			case EEnd::Cancel: handle->Cancel(); break;
			case EEnd::NewRequest:
				*handle = RequestBlob(world, 2u);   // the first request ends, and with the handle the new one
				break;
		}
		EXPECT_TRUE(owned.expired());
		ExpectRequestsWhole(world, 1u);
		for (const uint32 number : { 1u, 2u })
		{
			const HAsset slot = world.Table.Find(TestId(number));
			EXPECT_TRUE(!world.Table.IsLive(slot) || world.CountOf(slot, ESlotCount::Public) == 0u) << number;
		}
		EXPECT_TRUE(other.WaitUntilComplete(10.0));
		EXPECT_FALSE(other.HasFailures());
	}
}

// A barrier destroys the image's callbacks while the module is still there. The first one here owns its request: the request ends
// with it, and with the request the engine's callback behind it. Nothing else changes.
TEST(StreamableCallbacks, ABarrierEndsARequestThatACallbackOfTheImageOwns)
{
	CStreamableTestWorld world;
	uint32 moduleRuns = 0u;
	uint32 otherRuns = 0u;
	auto owner = std::make_shared<CStreamableHandle>(RequestBlob(world, 1u));
	const std::weak_ptr<CStreamableHandle> owned = owner;
	const auto engineObject = std::make_shared<uint32>(0u);
	TUniqueFunction<void(CStreamableHandle&)> callback = MakeModuleCallback(owner, moduleRuns);
	const platform::SModuleImage image = ImageOf(callback);
	owner->OnComplete(std::move(callback));
	owner->OnComplete([engineObject] (CStreamableHandle&) { ++*engineObject; });
	owner.reset();
	CStreamableHandle other = RequestBlob(world, 2u);
	other.OnComplete([&] (CStreamableHandle&) { ++otherRuns; });

	RunBarrier(world, image);
	EXPECT_TRUE(owned.expired());
	EXPECT_EQ(engineObject.use_count(), 1) << "the engine's callback went with its request";
	EXPECT_EQ(world.Get().GetStats().Requests, 1u);
	world.Engine().OnModuleLoaded();
	ExpectRequestsWhole(world, 1u);
	ASSERT_TRUE(other.WaitUntilComplete(10.0));
	world.Pump();
	EXPECT_EQ(moduleRuns, 0u);
	EXPECT_EQ(*engineObject, 0u);
	EXPECT_EQ(otherRuns, 1u);
}

// A callback of the image that dies may register another one, here on a request the barrier has looked at already: that one goes
// too, since its code goes with the module.
TEST(StreamableCallbacks, ABarrierDropsWhatADyingCallbackOfTheImageRegisters)
{
	CStreamableTestWorld world;
	uint32 moduleRuns = 0u;
	uint32 otherRuns = 0u;
	CStreamableHandle first = RequestBlob(world, 1u);
	CStreamableHandle second = RequestBlob(world, 2u);
	const auto kept = std::make_shared<uint32>(0u);
	first.OnComplete([&] (CStreamableHandle&) { ++otherRuns; });
	TUniqueFunction<void(CStreamableHandle&)> callback =
		MakeModuleCallback(AtEnd([&] { first.OnComplete(MakeModuleCallback(kept, moduleRuns)); }), moduleRuns);
	const platform::SModuleImage image = ImageOf(callback);
	second.OnComplete(std::move(callback));

	RunBarrier(world, image);
	EXPECT_EQ(kept.use_count(), 1) << "a callback of the image is left";
	world.Engine().OnModuleLoaded();
	ASSERT_TRUE(first.WaitUntilComplete(10.0));
	ASSERT_TRUE(second.WaitUntilComplete(10.0));
	world.Pump();
	EXPECT_EQ(moduleRuns, 0u);
	EXPECT_EQ(otherRuns, 1u);
}

// The manager goes with requests open: it ends each of them, one whose callback owns its handle too, and one that a dying callback
// makes, whichever record it gets. No slot keeps a ref.
TEST(StreamableCallbacks, NoRequestOutlivesTheManager)
{
	CStreamableTestWorld world;
	const std::weak_ptr<CStreamableHandle> owned = RequestOwnedByItsCallback(world, 1u);
	CStreamableManager& manager = world.Get();   // the world lets go of it before it ends
	const SAssetId64 last = TestId(3u);
	world.AddAsset(last, test::STestAssetTypes::BlobIndex, { "asked for at the end" });
	CStreamableHandle made;
	CStreamableHandle handle = RequestBlob(world, 2u);
	handle.OnComplete(
		[end = AtEnd([&] { made = manager.Request(std::span<const SAssetId64>(&last, 1u)); })] (CStreamableHandle&) {});
	test::CLogCapture capture;
	world.ShutDown();
	EXPECT_TRUE(owned.expired());
	EXPECT_TRUE(made.IsValid()) << "the callback of the second request was not dropped";
	EXPECT_EQ(CountLines(capture, "the streamable manager goes with 2 request(s) still open"), 1u);
	EXPECT_EQ(world.LeakedSlots, 0u) << "a request made while the manager ended the others keeps its refs";
	EXPECT_EQ(world.Fake.ViolationCount(), 0u);
}

#if FRT_ASSERTIONS_ENABLED
namespace
{
// The failed assert's exit code (platform::ExitOnCrash) in the child below.
constexpr int32 LoadNowInFinalizeAssertExit = 71;

// "Core-Test --frt-test-child=streamable-loadnow-in-finalize": a's Finalize calls LoadNow for b, which is not loaded, so
// the LoadNow would wait inside Finalize. Its assert ends the process with LoadNowInFinalizeAssertExit; 0 means the LoadNow
// returned, 1 that a's load ended without it asserting.
int RunLoadNowInFinalize (std::span<const FString>)
{
	platform::ExitOnCrash(LoadNowInFinalizeAssertExit);
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	const SAssetId64 b = TestId(2u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "a" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "b" });
	bool bReturned = false;
	world.Types.Blob.FinalizeHook = [&] (const SFinalizeContext&)
	{
		if (!bReturned)
		{
			bReturned = true;   // b's own Finalize, should the LoadNow load it, calls no LoadNow again
			(void)world.Get().LoadNowSlot(b);
			std::fputs("the LoadNow inside Finalize returned\n", stderr);
			std::fflush(stderr);
			std::_Exit(0);
		}
	};
	CStreamableHandle request = world.Get().Request(std::span<const SAssetId64>(&a, 1u), ELoadPriority::High);
	(void)request.WaitUntilComplete(10.0);   // a's Finalize runs the LoadNow under test
	std::fputs("a's load ended and its Finalize called no LoadNow\n", stderr);
	std::fflush(stderr);
	std::_Exit(1);
}

const bool bLoadNowInFinalizeRegistered =
	test::RegisterChildMode("streamable-loadnow-in-finalize", &RunLoadNowInFinalize);
}


// §8.11: a LoadNow from inside Finalize would wait for work only the waiting thread can do - it asserts. In a child process
// rather than a GoogleTest death test, whose parent waits with no deadline: were the assert gone, the LoadNow could wait
// inside Finalize for good, and the parent's 10 s wait and kill fail the test instead.
TEST(StreamableCallbacks, ALoadNowInsideFinalizeAssertsInAChildTheParentWaitsForWithADeadline)
{
	const FString arguments[] = { FString(test::ChildModeSwitch) + "streamable-loadnow-in-finalize" };
	test::CTestProcess child;
	FString error;
	ASSERT_TRUE(child.Start(platform::GetExecutablePath(), arguments, false, {}, &error)) << error.CStr();
	child.CloseInput();
	const int32 code = child.Wait(std::chrono::seconds(10));
	if (code == -1)
	{
		child.Kill();
		FAIL() << "the child did not end within 10 s: the LoadNow inside Finalize waited instead of asserting\n"
			<< child.ReadOutput().CStr() << child.ReadErrors().CStr();
	}
	const FString errors = child.ReadErrors();
	EXPECT_EQ(code, LoadNowInFinalizeAssertExit) << child.ReadOutput().CStr() << errors.CStr();
	EXPECT_TRUE(errors.Contains("ASSERT FAILED")) << errors.CStr();
}
#endif


// ---------------- Slots made inside Finalize (M9a cross-piece review G4-1) ----------------


namespace
{
// CLoadRecords::ChunkSize: the manager makes load records in chunks of this many, as a slot index first needs one.
constexpr uint32 LoadRecordChunk = 256u;

/**
 * A Continue-type load (ContinueSteps 1) whose first Finalize call makes OtherCount slots - one request of that many other
 * assets, so the closure walk makes a slot for each - and takes a 1 MiB TLSF block (inside the call, so its TLSF delta
 * counts it), with the manager's finalize pass interactive or deterministic. The manager holds the load's record across
 * the call while the slots it makes add records (past the first chunk's 256 when OtherCount is past 255: new chunks under
 * the held record); the load being finalized must come through whole.
 */
void RunSlotsMadeInsideFinalize (bool bDeterministic, uint32 OtherCount = 64u)
{
	FRT_TEST_MEMORY_POOL();
	CStreamableTestWorld world;
	const SAssetId64 table = TestId(1u);
	world.AddAsset(table, test::STestAssetTypes::ContinueIndex, { "table bytes" });
	std::vector<SAssetId64> others;
	for (uint32 i = 0u; i < OtherCount; ++i)
	{
		others.push_back(TestId(100u + i));
		world.AddAsset(others.back(), test::STestAssetTypes::BlobIndex, { "other" });
	}
	if (bDeterministic)
	{
		world.Engine().SetDeterministic(true, 0u);
	}
	world.Types.Continue.ContinueSteps = 1u;
	constexpr uint64 BlockBytes = 1024u * 1024u;
	memory::CMemoryPool* const tlsf = &testMemoryPool;
	void* block = nullptr;
	std::vector<CStreamableHandle> made;
	world.Types.Continue.FinalizeHook = [&] (const SFinalizeContext& Ctx)
	{
		if (Ctx.Step == 0u && block == nullptr)
		{
			block = tlsf->Allocate(BlockBytes);
			made.push_back(world.Get().Request(std::span<const SAssetId64>(others)));
		}
	};

	CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&table, 1u));
	const HAsset slot = handle.GetSlot();
	ASSERT_TRUE(handle.WaitUntilComplete(10.0));
	ASSERT_NE(block, nullptr) << "the first Finalize call made the slots";
	ASSERT_EQ(made.size(), 1u);
	uint32 highest = 0u;
	for (const SAssetId64 id : others)
	{
		EXPECT_TRUE(world.Table.Find(id).IsValid()) << "a slot for each asset the request inside Finalize named";
		highest = std::max(highest, world.Table.Find(id).Index);
	}
	if (OtherCount >= 2u * LoadRecordChunk)
	{
		EXPECT_LT(slot.Index, LoadRecordChunk) << "the load's record is in the first chunk";
		EXPECT_GE(highest, 2u * LoadRecordChunk)
			<< "and the call made slots whose records are in a third: two chunks were "
				"added while the manager held the load's record";
	}
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.Types.Continue.Finalizes, 2u)
		<< "ContinueSteps + 1: the Continue step counted in its own record, not "
			"in one the growth moved (which would run step 0 again and make a second partial payload)";
	EXPECT_EQ(world.TextOf(slot), "table bytes") << "the last step read its decoded bytes whole";
	const uint64 charge = world.Table.GetResidentBytes(slot, CpuDataPoolColumn);
	EXPECT_GE(charge, BlockBytes + FStringView("table bytes").Len())
		<< "the first call's TLSF delta (the 1 MiB block) is in "
			"the record that publishes, with the decoded bytes";
	EXPECT_LT(charge, 2u * BlockBytes) << "and nothing counted twice";
	ASSERT_TRUE(made[0].WaitUntilComplete(10.0));
	EXPECT_FALSE(made[0].HasFailures());
	made.clear();
	handle.Release();
	world.ShutDown();
	EXPECT_EQ(world.Types.Continue.Destroyed, 1u) << "the one payload Finalize made, published and unloaded";
	tlsf->Free(block);
}
}


// G4-1 (S0 request 15): a Request, a non-waiting CLoadSet::Preload or a Pump-form RegisterTransient inside a type's Finalize
// may make slots, and with them load records. Finalize is handed its decoded input and payload as locals, and the record
// the manager holds across the call stays where it is (CLoadRecords: chunks that never move, xf4's review, finding 1),
// so the load's Continue step, its TLSF delta (the CPU charge, §8.7) and its decoded input all reach the record that
// publishes. Seen failing with the records in one growing array, before G4-1's fix: the step counted in the moved-from
// record, Finalize ran three times and the 1 MiB delta was lost (interactive), and the deterministic pass's pointer into
// the old records crashed.
TEST(StreamableFinalize, SlotsMadeInsideFinalizeLeaveItsLoadWholeInTheInteractivePass)
{
	RunSlotsMadeInsideFinalize(false);
}

TEST(StreamableFinalize, SlotsMadeInsideFinalizeLeaveItsLoadWholeInTheDeterministicPass)
{
	RunSlotsMadeInsideFinalize(true);
}

// xf4's refix review, finding 2: the 64 slots above fit in the first chunk of 256 records, made with the load's own record,
// so they never add a chunk under the record the manager holds. 600 do: the call adds the second chunk (index 256) and
// the third (512) while FinalizeOne holds the load's record, which must stay where it is. Seen failing with the chunks
// kept by value (std::vector<std::array<SSlotLoad, 256>>, which moves every record as it grows): FinalizeOne's check that
// the slot's record is still the one it holds asserted in both passes (Debug, Development); the 64-slot cases passed.
TEST(StreamableFinalize, SlotsMadeInsideFinalizePastTwoChunksOfRecordsLeaveItsLoadWholeInTheInteractivePass)
{
	RunSlotsMadeInsideFinalize(false, 600u);
}

TEST(StreamableFinalize, SlotsMadeInsideFinalizePastTwoChunksOfRecordsLeaveItsLoadWholeInTheDeterministicPass)
{
	RunSlotsMadeInsideFinalize(true, 600u);
}


namespace
{
/**
 * A type whose load fails with two payloads to unload: Decode builds one in its heap block (as Test.Worker's does) and
 * Finalize makes a partial one of its own, then fails without adopting the first. Unload calls UnloadHook first, then
 * destroys the payload (the worker-built one in place: its block goes with the discarded decode output).
 */
class CFailingWithPayloadsType final : public IAssetType
{
public:
	std::function<void()> UnloadHook;
	mutable std::atomic<uint32> Unloads { 0u };
	mutable std::atomic<uint32> Destroyed { 0u };

	CFailingWithPayloadsType ()
	{
		Info.Name = "Test.FailingWithPayloads";
		Info.Runtime = this;
	}

	[[nodiscard]] virtual const SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
	{
		SAssetHeapBlock block = In.Heap->Allocate(sizeof(test::STestBlob), alignof(test::STestBlob), In.Tag);
		if (!block)
		{
			Out.ErrorText = "no memory";
			return EDecodeResult::Failed;
		}
		auto* payload = new (block.GetData()) test::STestBlob("worker-built", &Destroyed);
		payload->Number = WorkerBuilt;
		Out.WorkerPayload = payload;
		Out.Blocks.push_back(std::move(block));
		return EDecodeResult::Ok;
	}

	virtual EFinalizeResult Finalize (SFinalizeContext& Ctx, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		(void)In;
		InOutPayload = new test::STestBlob("partial", &Destroyed);
		Ctx.ErrorText = "the test type fails after making a partial payload";
		return EFinalizeResult::Failed;
	}

	virtual void Unload (void* Payload, SUnloadContext&) const override
	{
		++Unloads;
		if (UnloadHook)
		{
			UnloadHook();
		}
		auto* payload = static_cast<test::STestBlob*>(Payload);
		if (payload->Number == WorkerBuilt)
		{
			payload->~STestBlob();
		}
		else
		{
			delete payload;
		}
	}

	[[nodiscard]] virtual const void* GetPlaceholder (
		EPlaceholder Kind,
		reflect::TypeId,
		reflect::TypeId) const override
	{
		return Kind == EPlaceholder::Loading ? &Loading : &Failed;
	}

	[[nodiscard]] virtual IResidencyPool* GetPool () const override { return nullptr; }

private:
	static constexpr int32 WorkerBuilt = 1;
	SAssetTypeInfo Info;
	test::STestBlob Loading { "failing:loading" };
	test::STestBlob Failed { "failing:failed" };
};


// The test family's Model and Blob at their indices (1, 2), the failing type at 3.
struct SFailingWithPayloadsTypes
{
	test::CTestAssetType Model { test::CTestAssetType::EKind::Model, "Test.Model" };
	test::CTestAssetType Blob { test::CTestAssetType::EKind::Blob, "Test.Blob" };
	CFailingWithPayloadsType Failing;
	CAssetTypeRegistry Registry;

	static constexpr EAssetTypeIndex FailingIndex = static_cast<EAssetTypeIndex>(3u);

	SFailingWithPayloadsTypes ()
	{
		SAssetTypeInfo unknown;
		unknown.Name = "Test.Unknown";
		(void)Registry.Register(unknown);
		(void)Registry.Register(Model.GetInfoRef());
		(void)Registry.Register(Blob.GetInfoRef());
		(void)Registry.Register(Failing.GetInfo());
	}
};


/**
 * A failed load's two Unloads - FinalizeOne's of the partial payload, then FailSlot's discard of the worker-built one -
 * each request PerUnload other assets, a slot each, while the manager holds the load's record.
 */
void RunSlotsMadeInsideAFailedLoadsUnloads (uint32 PerUnload)
{
	SFailingWithPayloadsTypes types;
	SStreamableWorldDesc desc;
	desc.AssetTypes = &types.Registry;
	CStreamableTestWorld world(desc);
	const SAssetId64 failing = TestId(1u);
	world.AddAsset(failing, SFailingWithPayloadsTypes::FailingIndex, { "failing bytes" });
	std::vector<SAssetId64> others;
	for (uint32 i = 0u; i < 2u * PerUnload; ++i)
	{
		others.push_back(TestId(100u + i));
		world.AddAsset(others.back(), test::STestAssetTypes::BlobIndex, { "other" });
	}
	std::vector<CStreamableHandle> made;
	types.Failing.UnloadHook = [&] ()
	{
		const size_t first = made.size() * PerUnload;
		if (first < others.size())
		{
			made.push_back(world.Get().Request(std::span<const SAssetId64>(others).subspan(first, PerUnload)));
		}
	};

	CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&failing, 1u));
	const HAsset slot = handle.GetSlot();
	ASSERT_TRUE(handle.WaitUntilComplete(10.0));
	EXPECT_TRUE(handle.HasFailures());
	EXPECT_EQ(world.StateOf(slot), EAssetState::Failed);
	EXPECT_EQ(world.TextOf(slot), "failing:failed") << "its Failed placeholder";
	EXPECT_EQ(types.Failing.Unloads, 2u)
		<< "the partial payload (FinalizeOne), then the worker-built one (FailSlot's discard)";
	EXPECT_EQ(types.Failing.Destroyed, 2u);
	ASSERT_EQ(made.size(), 2u) << "each Unload made its slots";
	uint32 highest[2] = { 0u, 0u };
	for (size_t i = 0u; i < others.size(); ++i)
	{
		EXPECT_TRUE(world.Table.Find(others[i]).IsValid()) << "a slot for each asset a request inside Unload named";
		highest[i / PerUnload] = std::max(highest[i / PerUnload], world.Table.Find(others[i]).Index);
	}
	if (PerUnload >= LoadRecordChunk)
	{
		EXPECT_LT(slot.Index, LoadRecordChunk) << "the load's record is in the first chunk";
		EXPECT_GE(highest[0], LoadRecordChunk) << "the first Unload added a chunk of records under the held record";
		EXPECT_GE(highest[1], 2u * LoadRecordChunk) << "and the second another";
	}
	for (CStreamableHandle& request : made)
	{
		ASSERT_TRUE(request.WaitUntilComplete(10.0));
		EXPECT_FALSE(request.HasFailures());
	}
	for (const SAssetId64 id : others)
	{
		EXPECT_EQ(world.TextOf(world.Table.Find(id)), "other");
	}
	made.clear();
	handle.Release();
	world.ShutDown();
	EXPECT_EQ(types.Failing.Unloads, 2u) << "nothing of the failed load unloaded again";
	EXPECT_EQ(types.Failing.Destroyed, 2u);
	EXPECT_EQ(world.LeakedSlots, 0u);
	EXPECT_EQ(world.Fake.ViolationCount(), 0u);
}
}


// xf4's review, finding 1: a type's Unload may make slots too (nothing forbids a non-waiting Request in it), and the manager
// holds the load's record across it - here a failed load's two Unloads, each of which requests 64 other assets, a slot
// each. The records never move (CLoadRecords), so the failure lands in the load's own record: Failed, each payload
// unloaded and destroyed once, and the other loads intact. Seen failing with the records in one growing array (41658316's
// and f69ce4d5's): the writes after each Unload went to the moved-from records.
TEST(StreamableFinalize, SlotsMadeInsideAFailedLoadsUnloadsLeaveItsRecordWhole)
{
	RunSlotsMadeInsideAFailedLoadsUnloads(64u);
}

// xf4's refix review, finding 2: the 128 slots above fit in the first chunk of records, made with the load's own; 300 per
// Unload add the second chunk (index 256) in the first Unload and the third (512) in the second, each under the record
// the manager holds. Seen failing with the chunks kept by value (std::vector<std::array<SSlotLoad, 256>>, which moves
// every record as it grows): the writes after the Unloads went to freed records - an access violation in Debug, heap
// corruption in Development; the 64-per-Unload case passed.
TEST(StreamableFinalize, SlotsMadeInsideAFailedLoadsUnloadsPastTwoChunksOfRecordsLeaveItsRecordWhole)
{
	RunSlotsMadeInsideAFailedLoadsUnloads(300u);
}


namespace
{
/**
 * A Continue-type load (ContinueSteps 1) whose first Finalize call cancels the request that is its only holder, then
 * requests 64 other assets - so, were its slot freed by the cancel, the first of them would take its index - with the
 * manager's finalize pass interactive or deterministic. With bCancelOwnIdInStep1 (ContinueSteps 2), its second call - with
 * nothing holding the load any more, reached through a wait that runs no zero-ref drain - requests its own id and cancels
 * that request too, while the load's partial payload exists.
 */
void RunFinalizeCancelsItsOwnLoad (bool bDeterministic, bool bCancelOwnIdInStep1 = false)
{
	CStreamableTestWorld world;
	const SAssetId64 table = TestId(1u);
	world.AddAsset(table, test::STestAssetTypes::ContinueIndex, { "table bytes" });
	std::vector<SAssetId64> others;
	for (uint32 i = 0u; i < 64u; ++i)
	{
		others.push_back(TestId(100u + i));
		world.AddAsset(others.back(), test::STestAssetTypes::BlobIndex, { "other" });
	}
	if (bDeterministic)
	{
		world.Engine().SetDeterministic(true, 0u);
	}
	world.Types.Continue.ContinueSteps = bCancelOwnIdInStep1 ? 2u : 1u;
	CStreamableHandle handle;
	std::vector<CStreamableHandle> made;
	uint32 countsInside = ~0u;
	bool bOwnIdCancelled = false;
	HAsset slot;
	world.Types.Continue.FinalizeHook = [&] (const SFinalizeContext& Ctx)
	{
		if (Ctx.Step == 0u && made.empty())
		{
			handle.Cancel();
			countsInside = world.CountOf(slot, ESlotCount::Public) + world.CountOf(slot, ESlotCount::Private);
			made.push_back(world.Get().Request(std::span<const SAssetId64>(others)));
		}
		else if (bCancelOwnIdInStep1 && Ctx.Step == 1u && !bOwnIdCancelled)
		{
			bOwnIdCancelled = true;
			EXPECT_EQ(world.CountOf(slot, ESlotCount::Public) + world.CountOf(slot, ESlotCount::Private), 0u)
				<< "nothing holds the load in its second call: step 0's cancel dropped its only holder";
			CStreamableHandle own = world.Get().Request(std::span<const SAssetId64>(&table, 1u));
			own.Cancel();
			EXPECT_TRUE(world.Table.IsLive(slot) && world.StateOf(slot) == EAssetState::Finalizing)
				<< "a cancel of its own id inside its Finalize leaves its slot to the call";
			EXPECT_EQ(world.Types.Continue.Destroyed, 0u)
				<< "and does not unload the partial payload the running Finalize holds";
		}
	};

	handle = world.Get().Request(std::span<const SAssetId64>(&table, 1u));
	slot = handle.GetSlot();
	// A wait's rounds run no zero-ref drain (§8.11): the interactive pass's second call runs in the next round of this one.
	ASSERT_TRUE(WaitFor(world, [&] { return bCancelOwnIdInStep1 ? bOwnIdCancelled : !made.empty(); }));
	EXPECT_EQ(countsInside, 0u) << "the cancel dropped the load's only holder inside its Finalize";
	ASSERT_TRUE(made[0].WaitUntilComplete(10.0));
	EXPECT_FALSE(made[0].HasFailures());
	for (const SAssetId64 id : others)
	{
		const HAsset other = world.Table.Find(id);
		EXPECT_NE(other.Index, slot.Index)
			<< "no slot made inside the Finalize took the index of the slot it finalizes";
		EXPECT_EQ(world.TextOf(other), "other") << "and none was handed its decoded input or partial payload";
	}
	// The cancel acts once the call returned: its zero refs are the next Pump's (step 1), which stops a load still
	// finalizing and frees its slot, or makes one that published meanwhile Cached.
	world.Pump();
	world.Pump();
	EXPECT_TRUE(!world.Table.IsLive(slot) || world.StateOf(slot) == EAssetState::Cached)
		<< "state " << static_cast<int32>(world.StateOf(slot));
	EXPECT_LE(world.Types.Continue.Finalizes, world.Types.Continue.ContinueSteps + 1u);
	made.clear();
	world.ShutDown();
	EXPECT_EQ(world.Types.Continue.Destroyed, 1u) << "its one partial payload, destroyed once";
	EXPECT_EQ(world.LeakedSlots, 0u);
	EXPECT_EQ(world.Fake.ViolationCount(), 0u);
}
}


// xf4's review, finding 2: a Finalize may cancel the last request that holds its own load, and Cancel acts at once (§8.4) -
// it freed the slot inside the call, and a slot the same Finalize made next took its index, so the manager's work after the
// call (the decoded input and payload moved back, the step counted) went to that other load. The manager holds the slot
// (one InFlight count) while its type runs: the cancel leaves it to the zero-ref drain of the next Pump, as a Release
// would. Seen failing before the pin: FinalizeOne's check that the slot is still the load's asserted in Debug and
// Development (Release has no such check: the input, payload and step would go to the other load's record).
TEST(StreamableFinalize, AFinalizeThatCancelsItsOwnLoadEndsItAfterTheCallInTheInteractivePass)
{
	RunFinalizeCancelsItsOwnLoad(false);
}

TEST(StreamableFinalize, AFinalizeThatCancelsItsOwnLoadEndsItAfterTheCallInTheDeterministicPass)
{
	RunFinalizeCancelsItsOwnLoad(true);
}

// xf4's refix review, finding 1: a load can reach its Finalize with nothing holding it - a Continue step after an
// earlier step cancelled its last holder (the deterministic pass runs every step in one pass; a wait's rounds run no
// zero-ref drain, so the interactive pass's next step runs in the next round) - and that Finalize may still request its
// own id and cancel the request. The manager pins every slot it finalizes but a reload's shadow, so the cancel leaves
// the slot to the call. Seen failing at 9d39aa49, whose pin was only on a slot already holding a count: the cancel
// aborted the load inside the call - its partial payload unloaded under the running Finalize - and freed its slot, and
// FinalizeOne's check that the slot is still the load's asserted (Debug, Development; in Release the hook's checks
// failed).
TEST(StreamableFinalize, AStepThatCancelsItsOwnIdAfterItsLastHolderWentKeepsItsLoadInTheInteractivePass)
{
	RunFinalizeCancelsItsOwnLoad(false, true);
}

TEST(StreamableFinalize, AStepThatCancelsItsOwnIdAfterItsLastHolderWentKeepsItsLoadInTheDeterministicPass)
{
	RunFinalizeCancelsItsOwnLoad(true, true);
}

// xf4's refix review, finding 1 (the wait): a deterministic wait finalizes, in issue order, every load keyed up to the
// newest request it waits for (§8.4) - a load whose request was Released earlier in the frame included, since a wait
// runs no zero-ref drain - so that load's Finalize runs with nothing holding it. A cancel of its own id inside that
// Finalize leaves the slot to the call (the manager's pin), and the load publishes whole; the next Pump's drain makes
// it Cached, as for any load released before it published. Seen failing at 9d39aa49 as the case above: the partial
// payload unloaded inside the call and the slot freed, then FinalizeOne's assert (Debug, Development).
TEST(StreamableFinalize, ADeterministicWaitFinalizesALoadReleasedBeforeItWholeThoughItsFinalizeCancelsItsOwnId)
{
	CStreamableTestWorld world;
	const SAssetId64 table = TestId(1u);
	const SAssetId64 later = TestId(2u);
	world.AddAsset(table, test::STestAssetTypes::ContinueIndex, { "table bytes" });
	world.AddAsset(later, test::STestAssetTypes::BlobIndex, { "later" });
	world.Engine().SetDeterministic(true, 0u);
	world.Types.Continue.ContinueSteps = 2u;
	HAsset slot;
	bool bOwnIdCancelled = false;
	world.Types.Continue.FinalizeHook = [&] (const SFinalizeContext& Ctx)
	{
		if (Ctx.Step == 1u && !bOwnIdCancelled)
		{
			bOwnIdCancelled = true;
			EXPECT_EQ(world.CountOf(slot, ESlotCount::Public) + world.CountOf(slot, ESlotCount::Private), 0u)
				<< "nothing holds the load: its request was released before the wait";
			CStreamableHandle own = world.Get().Request(std::span<const SAssetId64>(&table, 1u));
			own.Cancel();
			EXPECT_TRUE(world.Table.IsLive(slot) && world.StateOf(slot) == EAssetState::Finalizing)
				<< "a cancel of its own id inside its Finalize leaves its slot to the call";
			EXPECT_EQ(world.Types.Continue.Destroyed, 0u)
				<< "and does not unload the partial payload the running Finalize holds";
		}
	};

	CStreamableHandle first = world.Get().Request(std::span<const SAssetId64>(&table, 1u));
	slot = first.GetSlot();
	CStreamableHandle second = world.Get().Request(std::span<const SAssetId64>(&later, 1u));
	first.Release();   // its zero is queued for the next Pump's drain, which the wait below does not run
	ASSERT_TRUE(second.WaitUntilComplete(10.0));
	EXPECT_TRUE(bOwnIdCancelled) << "the wait finalized the released load, keyed before the request it waits for";
	EXPECT_EQ(world.Types.Continue.Finalizes, 3u) << "ContinueSteps + 1, each step counted in the load's own record";
	ASSERT_TRUE(world.Table.IsLive(slot));
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slot), "table bytes") << "its last step read its decoded bytes whole";
	world.Pump();
	EXPECT_EQ(world.StateOf(slot), EAssetState::Cached) << "nothing holds it: the drain keeps it in the soft cache";
	second.Release();
	world.ShutDown();
	EXPECT_EQ(world.Types.Continue.Destroyed, 1u) << "its one partial payload, published and unloaded once";
	EXPECT_EQ(world.LeakedSlots, 0u);
	EXPECT_EQ(world.Fake.ViolationCount(), 0u);
}


// ---------------- Phases, sync loads, handles ----------------

// A phase's end waits for every request issued inside it (escalated) and nothing else; synchronous loads inside it are not
// gameplay's. Outside a phase each sync load is counted and its location logged once: LOAD002 a warning, an error under
// SyncLoadPolicy=Fail.
TEST(StreamablePhases, APhasesEndWaitsForItsRequestsAndASyncLoadOutsideOneIsLoad002)
{
	CStreamableTestWorld world(SStreamableWorldDesc { .MaxDelayMs = 2.0 });
	for (uint32 i = 1u; i <= 4u; ++i)
	{
		world.AddAsset(TestId(i), test::STestAssetTypes::BlobIndex, { FString::Format("asset {}", i) });
	}
	const SAssetId64 inside[] = { TestId(1u), TestId(2u) };
	const SAssetId64 outside = TestId(3u);
	// Every LoadNow below finds its asset resident, so none waits (M7 decision 40): 4 is loaded here, before the phase, by a
	// bounded wait LoadNow's counts never see; 1 and 2 by the phase. The counts and the LOAD002 lines are the subject.
	ASSERT_TRUE(test::LoadNowWithin(world.Get(), TestId(4u), 10.0).IsValid());
	CStreamableHandle before =
		world.Get().Request(std::span<const SAssetId64>(&outside, 1u), ELoadPriority::Background);
	{
		SLoadingPhaseScope phase = world.Get().BeginLoadingPhase("BuildWorld");
		EXPECT_TRUE(world.Get().IsInLoadingPhase());
		world.Handles.push_back(world.Get().Request(inside, ELoadPriority::Background));
		(void)world.Get().LoadNowSlot(TestId(4u));
		EXPECT_TRUE(phase.End(10.0));
		EXPECT_FALSE(phase.IsActive());
	}
	EXPECT_TRUE(world.Handles.back().IsComplete());
	EXPECT_FALSE(world.Get().IsInLoadingPhase());
	EXPECT_EQ(world.Get().GetStats().SyncLoadsInGameplay, 0u);

	test::CLogCapture capture;
	world.Handles.clear();
	for (uint32 i = 0u; i < 2u; ++i)
	{
		(void)world.Get().LoadNowSlot(TestId(1u));   // one location, twice
	}
	EXPECT_EQ(world.Get().GetStats().SyncLoadsInGameplay, 2u);
	EXPECT_EQ(world.Get().GetStats().LoadNowTotal, 3u);
	EXPECT_EQ(CountLines(capture, "LOAD002"), 1u) << "logged once per location";
	EXPECT_EQ(capture.GetEntries().back().Level, log::ELevel::Warning);

	world.Engine().SetSyncLoadPolicy(ESyncLoadPolicy::Fail);
	(void)world.Get().LoadNowSlot(TestId(2u));
	EXPECT_EQ(CountLines(capture, "LOAD002"), 2u);
	EXPECT_EQ(capture.GetEntries().back().Level, log::ELevel::Error);
	(void)before.WaitUntilComplete(10.0);
}

// Combine is one handle over the ids of several (each keeps its own request); progress is bytes-weighted; SetPriority
// raises work not yet issued - a queued build is escalated in the provider - and leaves an issued read alone.
TEST(StreamableHandles, CombineProgressAndSetPriorityOnQueuedWork)
{
	CStreamableTestWorld world(ManualDev());
	const SAssetId64 smallAsset = TestId(1u);
	const SAssetId64 largeAsset = TestId(2u);
	world.AddAsset(smallAsset, test::STestAssetTypes::BlobIndex, { Repeat(100u, 's') });
	world.AddAsset(largeAsset, test::STestAssetTypes::BlobIndex, { Repeat(300u, 'l') });
	world.Provider.SetBuilding(largeAsset, test::CFakeBuildProvider::Held);

	CStreamableHandle a = world.Get().Request(std::span<const SAssetId64>(&smallAsset, 1u), ELoadPriority::Background);
	CStreamableHandle b = world.Get().Request(std::span<const SAssetId64>(&largeAsset, 1u), ELoadPriority::Background);
	CStreamableHandle handles[] = { std::move(a), std::move(b) };
	CStreamableHandle both = CStreamableHandle::Combine(handles);
	ASSERT_EQ(both.GetNum(), 2u);
	EXPECT_EQ(both.GetSlot(0u), handles[0].GetSlot());
	EXPECT_EQ(both.GetSlot(1u), handles[1].GetSlot());

	handles[1].SetPriority(ELoadPriority::Critical);
	ASSERT_FALSE(world.Provider.Escalations.empty());
	EXPECT_EQ(world.Provider.Escalations.back().first, largeAsset);
	EXPECT_EQ(world.Provider.Escalations.back().second, ELoadPriority::Critical);

	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(handles[0].WaitUntilComplete(10.0));
	world.Provider.Finish(largeAsset);
	world.Pump();   // the build is done: largeAsset reads (300 bytes) while smallAsset (100) is Ready
	ASSERT_EQ(world.StateOf(handles[1].GetSlot()), EAssetState::Reading);
	EXPECT_NEAR(both.GetProgress(), 0.25f, 0.002f) << "bytes-weighted: 100 of 400";
	EXPECT_FALSE(both.IsComplete());
	handles[0].Release();
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(both.WaitUntilComplete(10.0));
	EXPECT_FLOAT_EQ(both.GetProgress(), 1.0f);
	EXPECT_EQ(world.TextOf(both.GetSlot(0u)), Repeat(100u, 's')) << "the combined handle kept smallAsset loaded";
}

// Typed handles: CStreamableHandle::Get and LoadNow<T> (of a resident asset, which never waits) check the slot's type
// once (decision 51); Clone copies the payload and keeps a TAssetPtr to its source; a worker-built payload and a zstd
// chunk load like the rest; RegisterTransient publishes from memory without I/O.
TEST(StreamableHandles, TypedHandlesClonesWorkerPayloadsZstdChunksAndTransients)
{
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId blobType = test::CScopedTestTypes::Find<test::STestBlob>();
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	const SAssetId64 packed = TestId(2u);
	const SAssetId64 built = TestId(3u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "typed" }, EChunkCodec::None, blobType);
	world.AddAsset(
		packed, test::STestAssetTypes::BlobIndex, { Repeat(4000u, 'z'), Repeat(3000u, 'q') }, EChunkCodec::Zstd,
		blobType);
	world.AddAsset(built, test::STestAssetTypes::WorkerIndex, { "built on a worker" }, EChunkCodec::None, blobType);

	const TAssetPtr<test::STestBlob> ptr = test::LoadNowWithin(world.Get(), TSoftAssetRef<test::STestBlob> { a }, 10.0);
	ASSERT_TRUE(ptr.IsValid());
	EXPECT_TRUE(ptr.IsReady());
	EXPECT_EQ(ptr->Text, "typed");
	EXPECT_EQ(world.Get().LoadNow(TSoftAssetRef<test::STestBlob> { a }), ptr)
		<< "LoadNow<T> of the resident asset: its slot, at once";
	TAssetClone<test::STestBlob> clone = ptr.Clone();
	clone->Text = "edited";
	EXPECT_EQ(ptr->Text, "typed") << "the payload is untouched";
	EXPECT_EQ(clone.Source, ptr) << "the clone keeps its source";
	EXPECT_EQ(world.CountOf(ptr.GetSlot(), ESlotCount::Public), 2u);

	CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&packed, 1u));
	ASSERT_TRUE(handle.WaitUntilComplete(10.0));
	const TAssetPtr<test::STestBlob> fromHandle = handle.Get<test::STestBlob>();
	EXPECT_EQ(fromHandle->Text, Repeat(4000u, 'z') + "|" + Repeat(3000u, 'q')) << "zstd decompressed by the decoder";

	const TAssetPtr<test::STestBlob> worker =
		test::LoadNowWithin(world.Get(), TSoftAssetRef<test::STestBlob> { built }, 10.0);
	ASSERT_TRUE(worker.IsValid());
	EXPECT_EQ(worker->Text, "built on a worker");

	SAssetHeapBlock bytes = world.Heap.Allocate(9u, 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
	std::memcpy(bytes.GetData(), "transient", 9u);
	const uint64 issued = world.Fake.GetIssuedGroupCount();
	CStreamableHandle transient = world.Engine().RegisterTransient(
		SDerivedIdentity { "Test.Generator", 42u }, test::STestAssetTypes::BlobIndex, blobType,
		std::span<const SAssetHeapBlock>(&bytes, 1u));
	ASSERT_TRUE(transient.WaitUntilComplete(10.0));
	EXPECT_EQ(world.TextOf(transient.GetSlot()), "transient");
	EXPECT_EQ(world.Fake.GetIssuedGroupCount(), issued) << "no I/O";
	EXPECT_FALSE(assets::detail::FindResident(transient.GetId()).IsValid())
		<< "never found by id: transients stay out of the id map (M9b decision 19)";
	world.Handles.push_back(std::move(transient));
}

// A transient's chunks exist only in memory: when its load starts again because the worker pool's epoch moved while it
// decoded (what a module barrier does), it decodes them again - no Ensure, no read, no LOAD001 or LOAD003.
TEST(StreamableHandles, ATransientStartedAgainByANewEpochDecodesItsChunksAgain)
{
	CStreamableTestWorld world;
	SAssetHeapBlock bytes = world.Heap.Allocate(9u, 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
	std::memcpy(bytes.GetData(), "transient", 9u);
	world.Types.Blob.DecodeGate.Close();
	test::CLogCapture capture;
	CStreamableHandle transient = world.Engine().RegisterTransient(
		SDerivedIdentity { "Test.Generator", 7u }, test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId,
		std::span<const SAssetHeapBlock>(&bytes, 1u));
	ASSERT_TRUE(world.Types.Blob.DecodeGate.WaitForEntered(1u));
	(void)world.Pool.BumpEpoch();
	world.Types.Blob.DecodeGate.Open();
	ASSERT_TRUE(transient.WaitUntilComplete(10.0));
	EXPECT_FALSE(transient.HasFailures());
	EXPECT_EQ(world.TextOf(transient.GetSlot()), "transient");
	// Counted at the gate: the first decode's worker may not have run on yet, and nothing waits for a decode that was dropped.
	EXPECT_EQ(world.Types.Blob.DecodeGate.GetEntered(), 2u) << "the first decode was of the old epoch: decoded again";
	EXPECT_EQ(world.Fake.GetIssuedGroupCount(), 0u) << "no I/O";
	EXPECT_EQ(CountLines(capture, "LOAD001") + CountLines(capture, "LOAD003"), 0u);
	world.Handles.push_back(std::move(transient));
}


// ---------------- Every pool's eviction and admission (M8 decision 49) ----------------


namespace
{
/**
 * A second residency pool, as a GPU pool is to the manager: the test type whose Pool it is charges each of its slots
 * ChargePerSlot bytes, by the payload's owner, in Finalize (the finalize hook) and drops the charge in Unload (the unload
 * hook) - synchronously, as decision 49 requires of a pool's type - and Budget is what the test sets.
 */
class CFakeResidencyPool final : public IResidencyPool
{
public:
	static constexpr uint64 ChargePerSlot = 10u;

	[[nodiscard]] virtual FStringLiteral GetName () const override { return "Test.Pool"; }
	[[nodiscard]] virtual uint64 GetBudgetBytes () const override { return Budget; }
	[[nodiscard]] virtual uint64 GetResidentBytes () const override { return Resident; }
	virtual void TickCpu (const SResidencyContext& /*Context*/) override { ++Ticks; }
	virtual uint64 Trim (uint64 /*BytesToFree*/, ETrimReason /*Reason*/) override { return 0u; }
	[[nodiscard]] virtual bool IsIdle () const override { return true; }

	// Routes Type's charges here: Finalize charges the owner, an Unload of a payload that is not a swap's old one or an
	// unswapped shadow's drops it, and every unload is recorded in order.
	void Attach (test::CTestAssetType& Type)
	{
		Type.Pool = this;
		Type.FinalizeHook = [this] (const SFinalizeContext& Ctx) { Charge(Ctx.Owner); };
		Type.UnloadHook = [this] (const SUnloadContext& Ctx)
		{
			Unloads.push_back(Ctx.Id);
			if (!Ctx.bSwapped && Ctx.Slot == Ctx.Owner)
			{
				Drop(Ctx.Owner);
			}
		};
	}

	uint64 Budget = ~0ull;
	uint64 Resident = 0u;
	uint32 Ticks = 0u;
	std::vector<SAssetId64> Unloads;

private:
	static uint64 KeyOf (HAsset Slot) noexcept { return (static_cast<uint64>(Slot.Generation) << 32u) | Slot.Index; }

	void Charge (HAsset Slot)
	{
		uint64& charge = Charges[KeyOf(Slot)];
		Resident = Resident - charge + ChargePerSlot;
		charge = ChargePerSlot;
	}

	void Drop (HAsset Slot)
	{
		const auto it = Charges.find(KeyOf(Slot));
		if (it != Charges.end())
		{
			Resident -= it->second;
			Charges.erase(it);
		}
	}

	std::map<uint64, uint64> Charges;
};


CStreamableHandle RequestAt (CStreamableTestWorld& World, SAssetId64 Id, ELoadPriority Priority)
{
	return World.Get().Request(std::span<const SAssetId64>(&Id, 1u), Priority);
}

// A request at its own priority, completed by bare waits (WaitUntilComplete would escalate it to High).
CStreamableHandle LoadAt (CStreamableTestWorld& World, SAssetId64 Id, ELoadPriority Priority)
{
	CStreamableHandle handle = RequestAt(World, Id, Priority);
	EXPECT_TRUE(WaitFor(World, [&] { return handle.IsComplete(); }));
	return handle;
}
}


// Decision 49: the manager evicts a second pool's Cached slots in the full Pump's step 8 while that pool is over budget, in
// §8.7's order (load priority, last-used frame, reload cost, id), each a real slot unload that drops the pool's charge;
// a re-request of an evicted asset decodes and finalizes it again; the CpuData pool's own Cached slot is left alone.
TEST(StreamablePools, AnotherPoolsCachedSlotsAreEvictedInEvictionOrderWhileItIsOverBudget)
{
	CFakeResidencyPool pool;
	CStreamableTestWorld world;
	pool.Attach(world.Types.Blob);
	world.Engine().RegisterPool(pool);
	const SAssetId64 a = TestId(1u);   // Normal, cached first
	const SAssetId64 b = TestId(2u);   // Background, cached last
	const SAssetId64 c = TestId(3u);   // Background, cached first, costly
	const SAssetId64 d = TestId(4u);   // Background, cached first, cheap
	const SAssetId64 m = TestId(5u);   // a CpuData asset (the model type names no pool)
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "aaaa" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "bb" });
	world.AddAsset(c, test::STestAssetTypes::BlobIndex, { "cccccc" });
	world.AddAsset(d, test::STestAssetTypes::BlobIndex, { "d" });
	world.AddAsset(m, test::STestAssetTypes::ModelIndex, { "model" });
	{
		CStreamableHandle hm = LoadAt(world, m, ELoadPriority::Background);
		CStreamableHandle ha = LoadAt(world, a, ELoadPriority::Normal);
		CStreamableHandle hc = LoadAt(world, c, ELoadPriority::Background);
		CStreamableHandle hd = LoadAt(world, d, ELoadPriority::Background);
		CStreamableHandle hb = LoadAt(world, b, ELoadPriority::Background);
		hm.Release();
		ha.Release();
		hc.Release();
		hd.Release();
		world.Pump();
		world.Pump();
	}
	world.Pump();
	ASSERT_EQ(world.Get().GetStats().SoftCacheCount, 5u);
	ASSERT_EQ(pool.Resident, 4u * CFakeResidencyPool::ChargePerSlot);
	EXPECT_GT(pool.Ticks, 0u) << "a registered pool is ticked in step 8";
	const uint64 cpuBytes = world.Get().GetStats().CpuDataResidentBytes;
	const uint64 modelBytes = GetCpuDataPool(world.Get()).GetCharge(world.Table.Find(m));
	EXPECT_GT(modelBytes, 0u);
	EXPECT_GT(cpuBytes, modelBytes) << "every slot's CPU bytes, the other pool's slots' too (M9b decision 9)";
	EXPECT_EQ(cpuBytes, GetCpuDataPool(world.Get()).GetSoftCacheBytes())
		<< "all five Cached: the soft cache's bytes are every Cached slot's";

	pool.Budget = 25u;   // two of the four must go
	world.Pump();
	EXPECT_EQ(pool.Unloads, std::vector<SAssetId64>({ d, c }))
		<< "Background before Normal, then the cheaper of the older";
	EXPECT_LE(pool.Resident, pool.Budget);
	EXPECT_EQ(pool.Resident, 2u * CFakeResidencyPool::ChargePerSlot) << "no more than the budget asks for";
	EXPECT_FALSE(assets::detail::FindResident(d).IsValid());
	EXPECT_TRUE(assets::detail::FindResident(b).IsValid());
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unloaded), 2u);

	pool.Budget = 0u;
	world.Pump();
	EXPECT_EQ(pool.Unloads, std::vector<SAssetId64>({ d, c, b, a })) << "b, last used later, then a, the Normal one";
	EXPECT_EQ(pool.Resident, 0u);
	EXPECT_TRUE(assets::detail::FindResident(m).IsValid()) << "CpuData's Cached slot is not this pool's to evict";
	EXPECT_EQ(world.Get().GetStats().CpuDataResidentBytes, modelBytes)
		<< "the evicted slots' CPU charges went with them";
	EXPECT_EQ(GetCpuDataPool(world.Get()).GetEvictionsTotal(), 0u);
	EXPECT_EQ(world.Get().GetStats().EvictionsTotal, 0u) << "the stats count CpuData's evictions, as before";

	pool.Budget = ~0ull;
	const uint32 decodes = world.Types.Blob.Decodes;
	const uint32 finalizes = world.Types.Blob.Finalizes;
	CStreamableHandle again = LoadAt(world, d, ELoadPriority::Normal);
	EXPECT_FALSE(again.HasFailures());
	EXPECT_EQ(world.TextOf(again.GetSlot()), "d");
	EXPECT_EQ(world.Types.Blob.Decodes, decodes + 1u) << "an evicted asset loads anew: decoded";
	EXPECT_EQ(world.Types.Blob.Finalizes, finalizes + 1u) << "and finalized again";
	EXPECT_EQ(pool.Resident, CFakeResidencyPool::ChargePerSlot);
	world.Handles.push_back(std::move(again));
	world.Engine().UnregisterPool(pool);
}

// Decision 49: a Normal request is held while the pool its asset loads into is over budget - a request of another pool's
// asset is not - and admitted in the step 8 that evicted enough; a High request goes at once, its overrun logged naming the
// pool.
TEST(StreamablePools, ANormalRequestIsHeldWhileItsAssetsPoolIsOverBudgetAndAdmittedAfterTheEviction)
{
	CFakeResidencyPool pool;
	CStreamableTestWorld world;
	pool.Attach(world.Types.Blob);
	world.Engine().RegisterPool(pool);
	const SAssetId64 a = TestId(1u);
	const SAssetId64 b = TestId(2u);
	const SAssetId64 c = TestId(3u);
	const SAssetId64 d = TestId(4u);
	const SAssetId64 m = TestId(5u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "aaaa" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "bbbb" });
	world.AddAsset(c, test::STestAssetTypes::BlobIndex, { "cccc" });
	world.AddAsset(d, test::STestAssetTypes::BlobIndex, { "dddd" });
	world.AddAsset(m, test::STestAssetTypes::ModelIndex, { "model" });
	pool.Budget = 15u;
	CStreamableHandle ha = LoadAt(world, a, ELoadPriority::Normal);
	CStreamableHandle hb = LoadAt(world, b, ELoadPriority::Normal);
	ASSERT_EQ(pool.Resident, 20u) << "over budget, every slot held";
	world.Pump();
	EXPECT_EQ(pool.Resident, 20u) << "a held slot is never evicted";

	CStreamableHandle hc = RequestAt(world, c, ELoadPriority::Normal);
	EXPECT_FALSE(hc.IsComplete());
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 1u) << "held: its pool is over budget";
	EXPECT_EQ(world.StateOf(hc.GetSlot()), EAssetState::Queued) << "a reserved slot, no load";
	CStreamableHandle hm = LoadAt(world, m, ELoadPriority::Normal);
	EXPECT_FALSE(hm.HasFailures()) << "CpuData is under its budget: another pool's pressure holds nothing of it";
	EXPECT_FALSE(hc.IsComplete()) << "a wait round admits nothing while the pool stays over budget";
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 1u);

	ha.Release();
	world.Pump();   // step 1: a goes Cached; step 8: evicted, the pool back under budget, then c admitted
	EXPECT_FALSE(assets::detail::FindResident(a).IsValid());
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 0u);
	ASSERT_TRUE(WaitFor(world, [&] { return hc.IsComplete(); }));
	EXPECT_FALSE(hc.HasFailures());
	EXPECT_EQ(world.TextOf(hc.GetSlot()), "cccc");
	EXPECT_EQ(pool.Resident, 20u);

	test::CLogCapture capture;
	CStreamableHandle hd = LoadAt(world, d, ELoadPriority::High);
	EXPECT_FALSE(hd.HasFailures()) << "High goes at once over budget";
	EXPECT_EQ(CountLines(capture, "Test.Pool is over its budget (20 of 15 bytes): a High request"), 1u);
	world.Handles.push_back(std::move(hb));
	world.Handles.push_back(std::move(hc));
	world.Handles.push_back(std::move(hd));
	world.Handles.push_back(std::move(hm));
	world.Engine().UnregisterPool(pool);
}

// Decision 49 with CpuData's behaviour kept exactly: a request CpuData's budget holds is admitted in the very step 8 whose
// eviction brought CpuData back under its budget, as before M8, even while another pool stays over budget - that pool holds
// only the requests of its own assets (AdmitRequest asks each request's pools).
TEST(StreamablePools, ACpuDataRequestIsAdmittedInTheStepEightThatFreedCpuDataWhileAnotherPoolStaysOverBudget)
{
	CFakeResidencyPool pool;
	CStreamableTestWorld world;
	pool.Attach(world.Types.Blob);
	world.Engine().RegisterPool(pool);
	const SAssetId64 a = TestId(1u);
	const SAssetId64 b = TestId(2u);
	const SAssetId64 m1 = TestId(5u);
	const SAssetId64 m2 = TestId(6u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "aaaa" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "bbbb" });
	world.AddAsset(m1, test::STestAssetTypes::ModelIndex, { "model one" });
	world.AddAsset(m2, test::STestAssetTypes::ModelIndex, { "model two" });
	pool.Budget = 15u;
	CStreamableHandle ha = LoadAt(world, a, ELoadPriority::Normal);
	CStreamableHandle hb = LoadAt(world, b, ELoadPriority::Normal);
	ASSERT_EQ(pool.Resident, 20u) << "the second pool over its budget, every slot of it held";
	CStreamableHandle h1 = LoadAt(world, m1, ELoadPriority::Normal);
	ASSERT_FALSE(h1.HasFailures());
	CCpuDataPool& cpu = GetCpuDataPool(world.Get());
	const uint64 cpuBudget = cpu.GetBudgetBytes();
	// CpuData over its budget too, by m1's charge: its resident bytes are every slot's (M9b decision 9), the other pool's held
	// slots' included, which m1's eviction leaves within the budget.
	cpu.SetBudgetBytes(cpu.GetResidentBytes() - cpu.GetCharge(h1.GetSlot()));
	world.Pump();

	CStreamableHandle h2 = RequestAt(world, m2, ELoadPriority::Normal);
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 1u) << "held: CpuData is over its budget";
	h1.Release();
	world.Pump();   // step 1: m1 goes Cached; step 8: evicted, CpuData under its budget again, then m2 admitted
	EXPECT_FALSE(assets::detail::FindResident(m1).IsValid()) << "m1 evicted";
	EXPECT_EQ(pool.Resident, 20u) << "the other pool still over its budget";
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 0u) << "admitted in the Pump that freed CpuData, not the next";
	cpu.SetBudgetBytes(cpuBudget);
	ASSERT_TRUE(WaitFor(world, [&] { return h2.IsComplete(); }));
	EXPECT_FALSE(h2.HasFailures());
	world.Handles.push_back(std::move(ha));
	world.Handles.push_back(std::move(hb));
	world.Handles.push_back(std::move(h2));
	world.Engine().UnregisterPool(pool);
}

// Decision 49 in a wait round: a request held only by another pool's budget cannot progress in a wait (a wait never
// evicts, §8.11), so a bounded wait on it returns false at once, with one "wait cannot progress" line, while CpuData is
// under its budget - long before its timeout, which only bounds a regression.
TEST(StreamablePools, AWaitOnARequestHeldByAnotherPoolsBudgetReturnsAtOnceWhileCpuDataIsUnderItsBudget)
{
	CFakeResidencyPool pool;
	CStreamableTestWorld world;
	pool.Attach(world.Types.Blob);
	world.Engine().RegisterPool(pool);
	const SAssetId64 a = TestId(1u);
	const SAssetId64 b = TestId(2u);
	const SAssetId64 c = TestId(3u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "aaaa" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "bbbb" });
	world.AddAsset(c, test::STestAssetTypes::BlobIndex, { "cccc" });
	pool.Budget = 15u;
	CStreamableHandle ha = LoadAt(world, a, ELoadPriority::Normal);
	CStreamableHandle hb = LoadAt(world, b, ELoadPriority::Normal);
	ASSERT_EQ(pool.Resident, 20u);
	CStreamableHandle hc = RequestAt(world, c, ELoadPriority::Normal);
	ASSERT_EQ(world.Get().GetStats().AdmissionWaiting, 1u);
	const CCpuDataPool& cpu = GetCpuDataPool(world.Get());
	ASSERT_LE(cpu.GetResidentBytes(), cpu.GetBudgetBytes()) << "CpuData under its budget: only the other pool holds c";

	test::CLogCapture capture;
	const auto start = std::chrono::steady_clock::now();
	EXPECT_FALSE(world.Get().PumpUntil([&] { return hc.IsComplete(); }, 10.0));
	EXPECT_LT(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), 2.0)
		<< "at once, not at the timeout";
	EXPECT_EQ(CountLines(capture, "wait cannot progress"), 1u);
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 1u) << "still held";
	world.Handles.push_back(std::move(ha));
	world.Handles.push_back(std::move(hb));
	world.Handles.push_back(std::move(hc));
	world.Engine().UnregisterPool(pool);
}

#if FRT_WITH_DEV_TOOLS
// The dev seam (decision 49): CEngineAccess::TrimPool runs the manager's eviction walk over one pool - with ~0ull and
// Budget every Cached slot of it, in §8.7's order, each a real slot unload - and leaves another pool's Cached slots alone;
// a bounded trim stops once it freed its bytes.
TEST(StreamablePools, TrimPoolEvictsEveryCachedSlotOfItsPoolInOrderAndNoneOfAnother)
{
	CFakeResidencyPool pool;
	CStreamableTestWorld world;
	pool.Attach(world.Types.Blob);
	world.Engine().RegisterPool(pool);
	const SAssetId64 a = TestId(1u);   // Normal, cached first
	const SAssetId64 b = TestId(2u);   // Background, cached last
	const SAssetId64 c = TestId(3u);   // Background, cached first, costly
	const SAssetId64 d = TestId(4u);   // Background, cached first, cheap
	const SAssetId64 m = TestId(5u);   // a CpuData asset
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "aaaa" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "bb" });
	world.AddAsset(c, test::STestAssetTypes::BlobIndex, { "cccccc" });
	world.AddAsset(d, test::STestAssetTypes::BlobIndex, { "d" });
	world.AddAsset(m, test::STestAssetTypes::ModelIndex, { "model" });
	{
		CStreamableHandle hm = LoadAt(world, m, ELoadPriority::Background);
		CStreamableHandle ha = LoadAt(world, a, ELoadPriority::Normal);
		CStreamableHandle hc = LoadAt(world, c, ELoadPriority::Background);
		CStreamableHandle hd = LoadAt(world, d, ELoadPriority::Background);
		CStreamableHandle hb = LoadAt(world, b, ELoadPriority::Background);
		hm.Release();
		ha.Release();
		hc.Release();
		hd.Release();
		world.Pump();
		world.Pump();
	}
	world.Pump();
	ASSERT_EQ(world.Get().GetStats().SoftCacheCount, 5u);
	ASSERT_EQ(pool.Resident, 4u * CFakeResidencyPool::ChargePerSlot) << "under its budget: step 8 evicted nothing";
	const uint64 modelBytes = GetCpuDataPool(world.Get()).GetCharge(world.Table.Find(m));

	EXPECT_EQ(world.Engine().TrimPool(pool, 1u, ETrimReason::Budget), CFakeResidencyPool::ChargePerSlot)
		<< "one slot frees the byte";
	EXPECT_EQ(pool.Unloads, std::vector<SAssetId64>({ d }));
	EXPECT_EQ(world.Engine().TrimPool(pool, ~0ull, ETrimReason::Budget), 3u * CFakeResidencyPool::ChargePerSlot);
	EXPECT_EQ(pool.Unloads, std::vector<SAssetId64>({ d, c, b, a })) << "§8.7's order, every Cached slot";
	EXPECT_EQ(pool.Resident, 0u);
	EXPECT_FALSE(assets::detail::FindResident(a).IsValid());
	EXPECT_TRUE(assets::detail::FindResident(m).IsValid()) << "CpuData's Cached slot is not this pool's";
	EXPECT_EQ(world.Get().GetStats().CpuDataResidentBytes, modelBytes)
		<< "the evicted slots' CPU charges went with them (M9b decision 9)";
	world.Pump();
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unloaded), 4u) << "each a real slot unload";
	world.Engine().UnregisterPool(pool);
}
#endif

// M9b decisions 9-11 (M9a decision 23's charge, switched): a mesh-like slot (another pool's, its CPU copy resident with its
// payload: heap bytes) is charged its CPU bytes in CpuData's one figure, GetResidentBytes, which the budget, the eviction walk
// and admission read: held, with more bytes than CpuData's whole budget, it makes CpuData's walk evict CpuData's Cached slot
// and holds a Normal CpuData request; released (Cached), CpuData's walk evicts it too - its CPU charge and its own pool's go
// with it - and the held request is admitted in that Pump. How it was seen to fail: at M9a's code (two sums) the mesh's bytes
// were outside GetResidentBytes, so m1 stayed Cached, m2 was admitted at once and the mesh was never CpuData's to evict.
TEST(StreamablePools, AnotherPoolsCpuBytesCountInCpuDataSoAHeldMeshLikeSlotHoldsANormalRequestUntilCpuDatasWalkEvictsIt)
{
	CFakeResidencyPool pool;
	CStreamableTestWorld world(SStreamableWorldDesc { .CpuDataBudgetBytes = 1000u });
	pool.Attach(world.Types.Blob);
	world.Engine().RegisterPool(pool);
	const SAssetId64 mesh = TestId(1u);   // the other pool's, 4000 CPU bytes: four times CpuData's budget
	const SAssetId64 m1 = TestId(5u);     // CpuData's (the model type names no pool)
	const SAssetId64 m2 = TestId(6u);
	world.AddAsset(mesh, test::STestAssetTypes::BlobIndex, { Repeat(4000u, 'g') });
	world.AddAsset(m1, test::STestAssetTypes::ModelIndex, { "model one" });
	world.AddAsset(m2, test::STestAssetTypes::ModelIndex, { "model two" });
	CCpuDataPool& cpu = GetCpuDataPool(world.Get());
	{
		CStreamableHandle once = LoadAt(world, m1, ELoadPriority::Normal);
	}
	world.Pump();
	const HAsset m1Slot = world.Table.Find(m1);
	ASSERT_EQ(world.StateOf(m1Slot), EAssetState::Cached);
	const uint64 m1Charge = cpu.GetCharge(m1Slot);
	ASSERT_GT(m1Charge, 0u);
	ASSERT_LE(m1Charge, cpu.GetBudgetBytes());
	EXPECT_EQ(cpu.GetResidentBytes(), m1Charge);
	EXPECT_EQ(cpu.GetSoftCacheBytes(), m1Charge);

	CStreamableHandle hm = LoadAt(world, mesh, ELoadPriority::Normal);
	ASSERT_FALSE(hm.HasFailures());
	const HAsset meshSlot = hm.GetSlot();
	const uint64 meshCharge = cpu.GetCharge(meshSlot);
	EXPECT_GE(meshCharge, 4000u) << "its CAssetHeap bytes at least";
	EXPECT_EQ(cpu.GetResidentBytes(), m1Charge + meshCharge) << "every slot's CPU bytes, whatever its pool";
	EXPECT_EQ(world.Get().GetStats().CpuDataResidentBytes, m1Charge + meshCharge);
	EXPECT_TRUE(cpu.IsOverBudget());
	EXPECT_EQ(pool.Resident, CFakeResidencyPool::ChargePerSlot) << "its own pool's charge is its type's";

	world.Pump();   // step 8: CpuData's walk evicts its Cached m1; the held mesh-like slot stays, so CpuData stays over its budget
	EXPECT_FALSE(assets::detail::FindResident(m1).IsValid())
		<< "the Cached CpuData slot goes for the other pool's slot's CPU bytes";
	EXPECT_TRUE(assets::detail::FindResident(mesh).IsValid()) << "held: never evicted";
	EXPECT_EQ(cpu.GetEvictionsTotal(), 1u);
	EXPECT_EQ(cpu.GetResidentBytes(), meshCharge);
	CStreamableHandle h2 = RequestAt(world, m2, ELoadPriority::Normal);
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 1u) << "a Normal CpuData request is held";
	EXPECT_FALSE(h2.IsComplete());

	hm.Release();
	world.Pump();   // step 1: the mesh-like slot goes Cached; step 8: CpuData's walk evicts it (heap bytes), then m2 is admitted
	EXPECT_FALSE(assets::detail::FindResident(mesh).IsValid()) << "evicted for CpuData's pressure";
	EXPECT_EQ(pool.Unloads, std::vector<SAssetId64>({ mesh })) << "a real slot unload";
	EXPECT_EQ(pool.Resident, 0u) << "its own pool's charge went with it";
	EXPECT_EQ(cpu.GetEvictionsTotal(), 2u);
	EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 0u) << "admitted in the Pump that freed CpuData";
	ASSERT_TRUE(WaitFor(world, [&] { return h2.IsComplete(); }));
	EXPECT_FALSE(h2.HasFailures());
	EXPECT_EQ(cpu.GetResidentBytes(), cpu.GetCharge(h2.GetSlot())) << "its CPU charge went with it";
	world.Handles.push_back(std::move(h2));
	world.Engine().UnregisterPool(pool);
}

// M9a decision 24: one split of the GPU total. The total gives up the staging first; the textures' share is rounded to
// whole KiB, bit for bit as M8's GpuTextures pool rounds it (1344 MB at the defaults although 0.7f is not 0.7); geometry
// takes the rest (576 MB), so the two sum to the total exactly, whatever the share and whatever its rounding.
TEST(StreamablePools, ComputeGpuPoolBudgetsGivesTexturesTheirShareAndGeometryTheRestSummingToTheTotalExactly)
{
	constexpr uint64 MiB = 1024u * 1024u;
	const SGpuPoolBudgets defaults = ComputeGpuPoolBudgets(SGpuResidencyDesc {});
	EXPECT_EQ(defaults.Textures, 1344u * MiB);
	EXPECT_EQ(defaults.Geometry, 576u * MiB);

	struct SCase
	{
		uint32 TotalMB = 0u;
		uint32 StagingMB = 0u;
		float Share = 0.0f;
		uint64 Textures = 0u;
	};
	const SCase cases[] = {
		{ 2048u, 128u, 0.7f, 1344u * MiB },
		{ 1024u, 8u, 0.5f, 508u * MiB },
		{ 2048u, 128u, 0.3f, 576u * MiB },              // 589824.02 KiB
		{ 3u, 0u, 0.33f, 1014u * 1024u },               // 1013.76 KiB, rounded up
		{ 2048u, 128u, 0.0f, 0u },
		{ 2048u, 128u, 1.0f, 1920u * MiB },
		{ 128u, 128u, 0.7f, 0u },                       // the staging takes it all
		{ 100u, 200u, 0.7f, 0u },
	};
	for (const SCase& test : cases)
	{
		SCOPED_TRACE(
			FString::Format("{} MB, {} MB staging, share {}", test.TotalMB, test.StagingMB, test.Share).CStr());
		SGpuResidencyDesc desc;
		desc.DeterministicGpuBudgetMB = test.TotalMB;
		desc.IoStagingMB = test.StagingMB;
		desc.GpuTextureShare = test.Share;
		const SGpuPoolBudgets budgets = ComputeGpuPoolBudgets(desc);
		const uint64 total =
			test.TotalMB > test.StagingMB ? (static_cast<uint64>(test.TotalMB) - test.StagingMB) * MiB : 0u;
		EXPECT_EQ(budgets.Textures, test.Textures);
		EXPECT_EQ(budgets.Textures % 1024u, 0u) << "whole KiB";
		EXPECT_EQ(budgets.Textures + budgets.Geometry, total) << "exactly the total";
	}
}


// ---------------- The reload contexts (M8 decision 19) ----------------


namespace
{
struct SFinalizeSeen
{
	HAsset Slot;
	HAsset Owner;
	SIssueOrder Order;
};


struct SUnloadSeen
{
	HAsset Slot;
	HAsset Owner;
	bool bSwapped = false;
};


// Records what the Blob type's Finalize and Unload were told.
struct SContextRecorder
{
	std::vector<SFinalizeSeen> Finalizes;
	std::vector<SUnloadSeen> Unloads;

	void Attach (test::CTestAssetType& Type)
	{
		Type.FinalizeHook = [this] (const SFinalizeContext& Ctx)
		{
			Finalizes.push_back(SFinalizeSeen { Ctx.Slot, Ctx.Owner, Ctx.IssueOrder });
		};
		Type.UnloadHook = [this] (const SUnloadContext& Ctx)
		{
			Unloads.push_back(SUnloadSeen { Ctx.Slot, Ctx.Owner, Ctx.bSwapped });
		};
	}
};
}


// Decision 19: a load's Finalize is told its own slot as Owner and its issue order; a reload's shadow, a hidden slot of its
// own, finalizes with the live slot it swaps into as Owner; the swap unloads the old payload with that slot, bSwapped.
TEST(StreamableReloadContexts, AShadowFinalizesForItsOwnerAndTheSwapsUnloadSaysSwapped)
{
	CStreamableTestWorld world(ManualDev());
	SContextRecorder seen;
	seen.Attach(world.Types.Blob);
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "v1" });
	CStreamableHandle held = RequestAt(world, a, ELoadPriority::Normal);
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(held.WaitUntilComplete(10.0));
	const HAsset slot = held.GetSlot();
	ASSERT_EQ(seen.Finalizes.size(), 1u);
	EXPECT_EQ(seen.Finalizes[0].Slot, slot);
	EXPECT_EQ(seen.Finalizes[0].Owner, slot) << "Owner is Slot for every load but a shadow's";
	EXPECT_NE(seen.Finalizes[0].Order.Request, ~0ull) << "the load's place in issue order";
	world.Pump();

	world.SetChunks(a, { "v2" });
	world.Republish(a);
	world.Catalog.MarkChanged(a);
	world.Pump();
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(world, [&] { return world.Types.Blob.Finalizes == 2u; }));
	ASSERT_EQ(seen.Finalizes.size(), 2u);
	EXPECT_NE(seen.Finalizes[1].Slot, slot) << "the shadow is a hidden slot of its own";
	EXPECT_EQ(seen.Finalizes[1].Owner, slot) << "it finalizes for the slot it swaps into";
	EXPECT_GT(seen.Finalizes[1].Order, seen.Finalizes[0].Order) << "issued after the first load";
	EXPECT_TRUE(seen.Unloads.empty());

	world.Pump();   // step 7: the swap
	ASSERT_EQ(world.TextOf(slot), "v2");
	ASSERT_EQ(seen.Unloads.size(), 1u);
	EXPECT_EQ(seen.Unloads[0].Slot, slot) << "the old payload unloads with its own slot";
	EXPECT_EQ(seen.Unloads[0].Owner, slot);
	EXPECT_TRUE(seen.Unloads[0].bSwapped);
	world.Handles.push_back(std::move(held));
}

// Decision 19: a finalized shadow that a newer change supersedes before its swap unloads with its own slot and its owner -
// Slot != Owner, not swapped - and the newer shadow's swap then unloads the old payload, bSwapped.
TEST(StreamableReloadContexts, ASupersededShadowUnloadsForItsOwnerUnswapped)
{
	CStreamableTestWorld world(ManualDev());
	SContextRecorder seen;
	seen.Attach(world.Types.Blob);
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "v1" });
	CStreamableHandle held = RequestAt(world, a, ELoadPriority::Normal);
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(held.WaitUntilComplete(10.0));
	const HAsset slot = held.GetSlot();
	world.Pump();

	world.SetChunks(a, { "v2" });
	world.Republish(a);
	world.Catalog.MarkChanged(a);
	world.Pump();
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(world, [&] { return world.Types.Blob.Finalizes == 2u; }));   // a wait swaps nothing (§8.11)
	const HAsset firstShadow = seen.Finalizes.back().Slot;

	world.SetChunks(a, { "v3" });
	world.Republish(a);
	world.Catalog.MarkChanged(a);
	world.Pump();   // the newer change wins: the finalized shadow is freed before it swaps
	ASSERT_EQ(seen.Unloads.size(), 1u);
	EXPECT_EQ(seen.Unloads[0].Slot, firstShadow);
	EXPECT_EQ(seen.Unloads[0].Owner, slot) << "a shadow's payload, for the slot it would have swapped into";
	EXPECT_FALSE(seen.Unloads[0].bSwapped);
	EXPECT_EQ(world.TextOf(slot), "v1") << "the published payload untouched";

	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(world, [&] { return world.Types.Blob.Finalizes == 3u; }));
	world.Pump();
	EXPECT_EQ(world.TextOf(slot), "v3");
	ASSERT_EQ(seen.Unloads.size(), 2u);
	EXPECT_EQ(seen.Unloads[1].Slot, slot);
	EXPECT_EQ(seen.Unloads[1].Owner, slot);
	EXPECT_TRUE(seen.Unloads[1].bSwapped);
	world.Handles.push_back(std::move(held));
}


// ---------------- A change that the catalog holds back ----------------


namespace
{
// Load completes within 10 s, in frames or in one wait, which a thread wakes as a worker of the registry does.
bool CompletesWithin10Seconds (CStreamableTestWorld& World, CStreamableHandle& Load, bool bInWait)
{
	const std::jthread registry([&World] (std::stop_token Stop)
	{
		while (!Stop.stop_requested())
		{
			World.Pool.NotifyExternal();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	});
	if (bInWait)
	{
		return Load.WaitUntilComplete(10.0);
	}
	const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (!Load.IsComplete() && std::chrono::steady_clock::now() < end)
	{
		World.Pump();
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return Load.IsComplete();
}
}


// While a scan moves assets, a reference may lead nowhere, and at its end the asset may be what it was when it was listed last:
// nothing tells the load to look again.
TEST(StreamableHeldChange, ALoadThatWaitedHasTheDependenciesOfTheEnd)
{
	for (const bool bInWait : { false, true })
	{
		for (const bool bDeterministic : { false, true })
		{
			SCOPED_TRACE(FString::Format("in a wait: {}, deterministic: {}", bInWait, bDeterministic).CStr());
			CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
			world.Engine().SetDeterministic(bDeterministic, bDeterministic ? 2u : 0u);
			const SAssetId64 owner = TestId(1u);
			const SAssetId64 dep = TestId(2u);
			world.AddAsset(owner, test::STestAssetTypes::ModelIndex, { "model of ids" });
			world.AddAsset(dep, test::STestAssetTypes::BlobIndex, { "dep" });
			world.Catalog.SetHeldBack(owner, true);
			uint32 ticks = 0u;
			world.Catalog.OnTick = [&] (EPumpScope)
			{
				if (++ticks == 5u)
				{
					world.Catalog.AddHardDependency(owner, dep);
					world.Catalog.SetHeldBack(owner, false);
				}
			};
			CStreamableHandle load = world.Get().Request(std::span<const SAssetId64>(&owner, 1u), ELoadPriority::High);
			ASSERT_TRUE(CompletesWithin10Seconds(world, load, bInWait));
			EXPECT_GE(ticks, 5u);
			EXPECT_FALSE(load.HasFailures());
			EXPECT_EQ(world.StateOf(load.GetSlot()), EAssetState::Ready);
			const HAsset depSlot = world.Table.Find(dep);
			ASSERT_TRUE(world.Table.IsLive(depSlot));
			EXPECT_EQ(world.StateOf(depSlot), EAssetState::Ready);
			EXPECT_EQ(world.CountOf(depSlot, ESlotCount::Private), 1u);
		}
	}
}

TEST(StreamableHeldChange, ALoadWhoseAssetIsAtNoPlaceForAWhileDoesNotFail)
{
	CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "a" });
	world.Provider.SetBuilding(a, test::CFakeBuildProvider::Held);
	test::CLogCapture capture;
	CStreamableHandle load = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	world.Pump();
	ASSERT_EQ(world.StateOf(load.GetSlot()), EAssetState::Building);

	world.Catalog.MarkChanged(a);
	world.Catalog.Remove(a);
	world.Catalog.SetHeldBack(a, true);
	for (uint32 i = 0u; i < 5u; ++i)
	{
		world.Pump();
		EXPECT_EQ(world.StateOf(load.GetSlot()), EAssetState::Building);
	}
	world.Provider.SetReady(a);
	world.Catalog.Add(a, test::STestAssetTypes::BlobIndex);
	world.Catalog.SetHeldBack(a, false);
	ASSERT_TRUE(load.WaitUntilComplete(10.0));
	EXPECT_FALSE(load.HasFailures());
	EXPECT_EQ(world.TextOf(load.GetSlot()), "a");
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
}

// One whose dependencies are the ones that it has goes on: after a move that is nearly each.
TEST(StreamableHeldChange, ALoadThatWaitedDoesNotStartAgainWithoutReason)
{
	CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
	const SAssetId64 owner = TestId(1u);
	const SAssetId64 dep = TestId(2u);
	world.AddAsset(owner, test::STestAssetTypes::ModelIndex, { "model of ids" });
	world.AddAsset(dep, test::STestAssetTypes::BlobIndex, { "dep" });
	world.Catalog.AddHardDependency(owner, dep);
	world.Catalog.SetHeldBack(owner, true);
	CStreamableHandle load = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
	for (uint32 i = 0u; i < 5u; ++i)
	{
		world.Pump();
	}
	EXPECT_EQ(world.StateOf(load.GetSlot()), EAssetState::Building);
	const uint32 epoch = world.Table.GetLoadEpoch(load.GetSlot());
	world.Catalog.SetHeldBack(owner, false);
	ASSERT_TRUE(load.WaitUntilComplete(10.0));
	EXPECT_EQ(world.StateOf(load.GetSlot()), EAssetState::Ready);
	EXPECT_EQ(world.Table.GetLoadEpoch(load.GetSlot()), epoch);
}

// Two assets that need each other: the walk ignores the edge back, so the second one has fewer dependencies than are listed.
// That is no change of it. Started again it would wait for the first one, which waits for it.
TEST(StreamableHeldChange, TwoThatNeedEachOtherDoNotWaitForEachOther)
{
	for (const bool bInWait : { false, true })
	{
		SCOPED_TRACE(bInWait);
		CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
		const SAssetId64 a = TestId(1u);
		const SAssetId64 b = TestId(2u);
		world.AddAsset(a, test::STestAssetTypes::ModelIndex, { "model a" });
		world.AddAsset(b, test::STestAssetTypes::ModelIndex, { "model b" });
		world.Catalog.AddHardDependency(a, b);
		world.Catalog.AddHardDependency(b, a);
		world.Catalog.SetHeldBack(a, true);
		world.Catalog.SetHeldBack(b, true);
		CStreamableHandle load = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
		for (uint32 i = 0u; i < 5u; ++i)
		{
			world.Pump();
		}
		const HAsset slotOfB = world.Table.Find(b);
		ASSERT_TRUE(world.Table.IsLive(slotOfB));
		EXPECT_EQ(world.StateOf(load.GetSlot()), EAssetState::Building);
		EXPECT_EQ(world.StateOf(slotOfB), EAssetState::Building);
		world.Catalog.SetHeldBack(a, false);
		world.Catalog.SetHeldBack(b, false);
		ASSERT_TRUE(CompletesWithin10Seconds(world, load, bInWait));
		EXPECT_EQ(world.StateOf(load.GetSlot()), EAssetState::Ready);
		EXPECT_EQ(world.StateOf(slotOfB), EAssetState::Ready);
	}
}

// A dependency's file is away when its build is asked for, and there again at the end: it is asked for again.
TEST(StreamableHeldChange, ADependencyThatFailedMeanwhileIsAskedForAgain)
{
	for (const bool bInWait : { false, true })
	{
		SCOPED_TRACE(bInWait);
		CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
		const SAssetId64 owner = TestId(1u);
		const SAssetId64 dep = TestId(2u);
		world.AddAsset(owner, test::STestAssetTypes::ModelIndex, { "model" });
		world.AddAsset(dep, test::STestAssetTypes::BlobIndex, { "dep" });
		world.Catalog.AddHardDependency(owner, dep);
		world.Catalog.SetHeldBack(owner, true);
		world.Provider.SetFailed(dep, "its file is not there");
		CStreamableHandle load = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
		const HAsset depSlot = world.Table.Find(dep);
		ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(depSlot) == EAssetState::Failed; }));
		EXPECT_EQ(world.StateOf(load.GetSlot()), EAssetState::Building);
		world.Provider.SetReady(dep);
		world.Catalog.SetHeldBack(owner, false);
		ASSERT_TRUE(CompletesWithin10Seconds(world, load, bInWait));
		EXPECT_EQ(world.StateOf(load.GetSlot()), EAssetState::Ready);
		EXPECT_EQ(world.StateOf(depSlot), EAssetState::Ready);
	}
}

// A resident asset is there at once, wherever its file is just now.
TEST(StreamableHeldChange, ARequestForAResidentAssetDoesNotWait)
{
	CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "a" });
	CStreamableHandle first = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	ASSERT_TRUE(first.WaitUntilComplete(10.0));
	world.Catalog.Remove(a);
	world.Catalog.SetHeldBack(a, true);
	const CStreamableHandle second = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	EXPECT_TRUE(second.IsComplete());
	EXPECT_FALSE(second.HasFailures());
	EXPECT_EQ(second.GetSlot(), first.GetSlot());
}

// The change that is held back comes while the reload for the one before it reads: that reload is not the last word.
TEST(StreamableHeldChange, AHeldChangeIsNotForgottenForTheReloadBeforeIt)
{
	CStreamableTestWorld world(ManualDev());
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "v1" });
	CStreamableHandle load = world.Get().Request(std::span<const SAssetId64>(&a, 1u));
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	ASSERT_TRUE(load.WaitUntilComplete(10.0));
	const auto change = [&] (FStringView Text)
	{
		world.SetChunks(a, { FString(Text) });
		world.Republish(a);
		world.Catalog.MarkChanged(a);
	};
	change("v2");
	world.Pump();
	ASSERT_TRUE(WaitForReads(world, 1u));

	change("v3");
	world.Catalog.SetHeldBack(a, true);
	world.Pump();
	world.Fake.CompleteAll();
	for (uint32 i = 0u; i < 5u; ++i)
	{
		world.Pump();
		EXPECT_EQ(world.TextOf(load.GetSlot()), "v1");
	}

	world.Catalog.SetHeldBack(a, false);
	world.Pump();
	ASSERT_TRUE(WaitForReads(world, 1u));
	world.Fake.CompleteAll();
	EXPECT_TRUE(world.Get().PumpUntil([&] { return world.TextOf(load.GetSlot()) == "v3"; }, 10.0, EPumpScope::Frame));
}

// A reload is asked for, or runs already, and then its asset is at no place for a while. The old payload serves until the end,
// and a wait in frames sleeps meanwhile.
TEST(StreamableHeldChange, AReloadThatWaitedHasTheDependenciesOfTheEnd)
{
	for (const bool bRuns : { false, true })
	{
		SCOPED_TRACE(FString::Format("runs already: {}", bRuns).CStr());
		CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
		const SAssetId64 owner = TestId(1u);
		const SAssetId64 dep = TestId(2u);
		world.AddAsset(owner, test::STestAssetTypes::ModelIndex, { "model v1" });
		world.AddAsset(dep, test::STestAssetTypes::BlobIndex, { "dep" });
		test::CLogCapture capture;
		CStreamableHandle load = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
		ASSERT_TRUE(load.WaitUntilComplete(10.0));
		const HAsset slot = load.GetSlot();
		const uint32 version = world.Table.GetContentVersion(slot);
		const auto goAway = [&]
		{
			world.Catalog.Remove(owner);
			world.Catalog.SetHeldBack(owner, true);
		};

		world.SetChunks(owner, { "model v2" });
		world.Provider.SetBuilding(owner, test::CFakeBuildProvider::Held);
		world.Catalog.MarkChanged(owner);
		if (!bRuns)
		{
			goAway();
		}
		world.Pump();
		if (bRuns)
		{
			goAway();
		}
		world.Provider.Finish(owner);
		for (uint32 i = 0u; i < 5u; ++i)
		{
			world.Pump();
			EXPECT_EQ(world.TextOf(slot), "model v1");
		}
		uint32 rounds = 0u;
		world.Catalog.OnTick = [&] (EPumpScope) { ++rounds; };
		EXPECT_FALSE(world.Get().PumpUntil([] { return false; }, 0.3, EPumpScope::Frame));
		EXPECT_LT(rounds, 100u);
		world.Catalog.Add(owner, test::STestAssetTypes::ModelIndex);
		world.Catalog.AddHardDependency(owner, dep);
		world.Catalog.SetHeldBack(owner, false);
		const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (world.TextOf(slot) != "model v2" && std::chrono::steady_clock::now() < end)
		{
			world.Pump();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		EXPECT_EQ(world.TextOf(slot), "model v2");
		const HAsset depSlot = world.Table.Find(dep);
		ASSERT_TRUE(world.Table.IsLive(depSlot));
		EXPECT_EQ(world.StateOf(depSlot), EAssetState::Ready);
		EXPECT_EQ(world.CountOf(depSlot, ESlotCount::Private), 1u);
		for (uint32 i = 0u; i < 5u; ++i)
		{
			world.Pump();
		}
		EXPECT_EQ(world.Table.GetContentVersion(slot), version + 1u) << "once";
		EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
	}
}
