// The reload cutoff (AssetManager-Design §7.4's early cutoff carried to the slot, §9.1's "stops at every mesh and material
// whose intermediate bytes did not change"; M9a decision 33; the G4 amendment) over the fake catalog and build provider,
// the real CDdcChunkSource (each value published with its raw bytes' hash, as the build service publishes it) and the test
// asset types (FakeCatalog.h, TestAssetTypes.h). Invariants:
// - a held asset whose rebuild publishes the values its payload was decoded from - at another location too - does not
//   reload: nothing is read or decoded, no Finalize runs (where a GPU type admits its replacement, M8 decision 19, M9a
//   decision 33) and nothing swaps - the same payload pointer and ContentVersion, no Reloaded change - and the slot is
//   current again (released, it is Cached, not freed as stale); a rebuild with other bytes reloads as before, and its
//   values become the baseline the next rebuild is measured against;
// - equal values still reload where they can make another payload: a hard closure that changed (the new dependency then
//   loads and its owner holds it), an id the payload resolved that resolves elsewhere now (a renamed label's alias), a
//   module barrier since the payload's decode (the worker pool's epoch moved: other code may decode it), a type that
//   declares EReloadPolicy::RefinalizeDependents, and values with no raw hash (a transient build's blocks in memory, among
//   them two of one size, and the stored output that replaces them).
// A rebuild that fails behind the same last good output stays a failed reload (LOAD001), never a cutoff: that order is
// AssetStageTest.RewritingALoadedDocumentReloadsItInTheSameSlotAndAMalformedRewriteKeepsTheOldPayload's and
// CompanionReload's malformed-buffer case's, over the real build service. Every wait bounded (10 s).
#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"

#include "Assets/AssetTypes.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"

using namespace frt;
using namespace frt::assets;
using test::CStreamableTestWorld;
using test::SStreamableWorldDesc;
using test::TestGuid;
using test::TestId;


namespace
{
SStreamableWorldDesc CutoffDesc (const CAssetTypeRegistry* Types = nullptr)
{
	SStreamableWorldDesc desc;
	desc.bProvider = true;
	desc.Name = "Cutoff";
	desc.AssetTypes = Types;
	return desc;
}


/**
 * One held slot as a test watches it: its Reloaded and Failed changes, counted per frame, and what each step left - the
 * payload's address, ContentVersion and text, the type's Decode and Finalize calls, the I/O groups the dispatcher issued and
 * the provider's Ensure calls.
 */
struct SWatch
{
	HAsset Slot;
	const test::CTestAssetType* Type = nullptr;
	uint32 Reloaded = 0u;
	uint32 Failed = 0u;


	struct SState
	{
		const void* Payload = nullptr;
		uint32 Version = 0u;
		FString Text;
		uint32 Decodes = 0u;
		uint32 Finalizes = 0u;
		uint64 Groups = 0u;
		uint32 Ensures = 0u;
		uint32 Reloaded = 0u;
	};


	[[nodiscard]] SState Now (CStreamableTestWorld& World) const
	{
		return SState {
			assets::detail::GetPayload(Slot), assets::detail::GetContentVersion(Slot), World.TextOf(Slot),
			Type->Decodes.load(), Type->Finalizes.load(), World.Dispatcher.GetStats().GroupsIssued,
			World.Provider.Ensures, Reloaded
		};
	}
};


// One frame (a full Pump), Watch's slot's changes counted.
void Frame (CStreamableTestWorld& World, SWatch& Watch)
{
	World.Pump();
	for (const SStreamableChange& change : World.Get().GetChanges())
	{
		if (change.Slot == Watch.Slot)
		{
			Watch.Reloaded += change.Change == EAssetChange::Reloaded ? 1u : 0u;
			Watch.Failed += change.Change == EAssetChange::Failed ? 1u : 0u;
		}
	}
}

// One frame at least (the change feeds drain in a full Pump), then frames until the manager and the provider are idle (at
// most 10 s), then 10 more: a late reload would show.
bool Settle (CStreamableTestWorld& World, SWatch& Watch)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	do
	{
		if (std::chrono::steady_clock::now() > deadline)
		{
			return false;
		}
		Frame(World, Watch);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	while (!(World.Get().IsIdle() && World.Provider.IsIdle()));
	for (uint32 i = 0u; i < 10u; ++i)
	{
		Frame(World, Watch);
	}
	return true;
}

/**
 * A rebuild of Id as the build service runs one for a changed source: the catalog lists it changed, Ensure answers Building
 * for two ticks, then its values publish (OnBuilt: Republish) - Chunks when given, at a new location (SetChunks moves the
 * file), else the same values at the same location - and the frames settle.
 */
bool Rebuild (
	CStreamableTestWorld& World,
	SAssetId64 Id,
	SWatch& Watch,
	std::optional<std::vector<FString>> Chunks = std::nullopt)
{
	if (Chunks.has_value())
	{
		World.SetChunks(Id, std::move(*Chunks));
	}
	World.Provider.SetBuilding(Id, 2u);
	World.Catalog.MarkChanged(Id);
	return Settle(World, Watch);
}

CStreamableHandle Hold (CStreamableTestWorld& World, SAssetId64 Id)
{
	CStreamableHandle handle = World.Get().Request(std::span<const SAssetId64>(&Id, 1u), ELoadPriority::High);
	EXPECT_TRUE(handle.WaitUntilComplete(10.0));
	EXPECT_FALSE(handle.HasFailures());
	return handle;
}

const test::STestModel& ModelOf (HAsset Slot)
{
	return *static_cast<const test::STestModel*>(assets::detail::GetPayload(Slot));
}

// Blocks in World's heap holding Chunks' bytes: a transient build's outputs (decision 25), published as memory locations.
std::vector<SAssetHeapBlock> MemoryBlocks (CStreamableTestWorld& World, std::initializer_list<FStringView> Chunks)
{
	std::vector<SAssetHeapBlock> blocks;
	for (const FStringView chunk : Chunks)
	{
		SAssetHeapBlock block = World.Heap.Allocate(chunk.Len(), 16u, SAssetHeapTag { EAssetHeapClass::Test });
		std::memcpy(block.GetData(), chunk.GetData(), chunk.Len());
		blocks.push_back(std::move(block));
	}
	return blocks;
}
}


// Equal, then changed, then equal again: only the changed rebuild reads, decodes, finalizes and swaps (one shadow Finalize
// for the slot - where a GPU type admits its replacement - and one old payload unloaded as swapped); the two unchanged ones
// leave the payload, its ContentVersion and the slot's changes alone, read nothing, and the second is measured against the
// changed rebuild's values. Released at the end, the slot is current: Cached.
TEST(StreamableReloadCutoff, AnUnchangedRebuildSwapsNothingAndAChangedOneSwapsAndBecomesTheNextBaseline)
{
	uint32 shadowFinalizes = 0u;   // before the world: its shutdown's unloads run the hooks
	uint32 swappedUnloads = 0u;
	uint32 cancelledShadows = 0u;
	CStreamableTestWorld world(CutoffDesc());
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "header v1", "bulk v1" });
	world.Types.Blob.FinalizeHook = [&] (const SFinalizeContext& Context)
	{
		shadowFinalizes += Context.Slot != Context.Owner ? 1u : 0u;
	};
	world.Types.Blob.UnloadHook = [&] (const SUnloadContext& Context)
	{
		swappedUnloads += Context.bSwapped ? 1u : 0u;
		cancelledShadows += Context.Slot != Context.Owner ? 1u : 0u;
	};
	CStreamableHandle held = Hold(world, a);
	SWatch watch { held.GetSlot(), &world.Types.Blob };
	ASSERT_TRUE(Settle(world, watch));
	const SWatch::SState first = watch.Now(world);
	ASSERT_EQ(first.Text, "header v1|bulk v1");

	// 1. The same bytes, published at another location.
	ASSERT_TRUE(Rebuild(world, a, watch, std::vector<FString> { "header v1", "bulk v1" }));
	const SWatch::SState equal = watch.Now(world);
	EXPECT_GT(equal.Ensures, first.Ensures) << "the change reached the provider: the reload was considered";
	EXPECT_EQ(equal.Payload, first.Payload) << "the same payload";
	EXPECT_EQ(equal.Version, first.Version) << "no ContentVersion + 1";
	EXPECT_EQ(watch.Reloaded, 0u) << "no Reloaded change";
	EXPECT_EQ(equal.Groups, first.Groups) << "nothing read";
	EXPECT_EQ(equal.Decodes, first.Decodes) << "nothing decoded";
	EXPECT_EQ(equal.Finalizes, first.Finalizes) << "no Finalize";
	EXPECT_EQ(shadowFinalizes, 0u);
	EXPECT_EQ(swappedUnloads + cancelledShadows, 0u) << "no payload went";
	EXPECT_EQ(world.StateOf(watch.Slot), EAssetState::Ready);

	// 2. Other bytes: a reload, as before.
	ASSERT_TRUE(Rebuild(world, a, watch, std::vector<FString> { "header v2", "bulk v2" }));
	const SWatch::SState changed = watch.Now(world);
	EXPECT_EQ(changed.Text, "header v2|bulk v2");
	EXPECT_NE(changed.Payload, first.Payload) << "a new payload swapped in";
	EXPECT_EQ(changed.Version, first.Version + 1u);
	EXPECT_EQ(watch.Reloaded, 1u);
	EXPECT_EQ(changed.Groups, first.Groups + 1u) << "one read";
	EXPECT_EQ(changed.Decodes, first.Decodes + 1u);
	EXPECT_EQ(changed.Finalizes, first.Finalizes + 1u);
	EXPECT_EQ(shadowFinalizes, 1u) << "one shadow Finalize for the slot (a GPU type's replacement)";
	EXPECT_EQ(swappedUnloads, 1u) << "the old payload unloaded as swapped";
	EXPECT_EQ(cancelledShadows, 0u);

	// 3. The changed bytes again, at yet another location: measured against them, not against the first ones.
	ASSERT_TRUE(Rebuild(world, a, watch, std::vector<FString> { "header v2", "bulk v2" }));
	const SWatch::SState again = watch.Now(world);
	EXPECT_GT(again.Ensures, changed.Ensures);
	EXPECT_EQ(again.Payload, changed.Payload);
	EXPECT_EQ(again.Version, changed.Version);
	EXPECT_EQ(watch.Reloaded, 1u);
	EXPECT_EQ(again.Groups, changed.Groups);
	EXPECT_EQ(again.Decodes, changed.Decodes);
	EXPECT_EQ(again.Finalizes, changed.Finalizes);
	EXPECT_EQ(shadowFinalizes, 1u);
	EXPECT_EQ(swappedUnloads + cancelledShadows, 1u);
	EXPECT_EQ(watch.Failed, 0u);

	held.Release();
	world.Pump();
	EXPECT_EQ(world.StateOf(watch.Slot), EAssetState::Cached) << "current again: soft-cached, not freed as stale";
}

// The owner's bytes stay while the catalog lists one more hard dependency (an edge its bytes do not name): its closure
// changed, so it reloads - and the new dependency loads and is held by its owner.
TEST(StreamableReloadCutoff, AnUnchangedRebuildOfAnOwnerWhoseHardClosureChangedStillReloads)
{
	CStreamableTestWorld world(CutoffDesc());
	const SAssetId64 a = TestId(1u);
	const SAssetId64 extra = TestId(2u);
	const SAssetId64 owner = TestId(10u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "a" });
	world.AddAsset(extra, test::STestAssetTypes::BlobIndex, { "extra" });
	world.AddAsset(
		owner, test::STestAssetTypes::ModelIndex, { FString::Format("model hard {}", TestGuid(1u).ToString()) });
	world.Catalog.AddHardDependency(owner, a);
	CStreamableHandle held = Hold(world, owner);
	SWatch watch { held.GetSlot(), &world.Types.Model };
	ASSERT_TRUE(Settle(world, watch));
	const HAsset slotA = world.Table.Find(a);
	ASSERT_EQ(ModelOf(watch.Slot).Deps, std::vector<HAsset> { slotA });
	ASSERT_FALSE(world.Table.Find(extra).IsValid()) << "the premise: nothing loaded the extra asset";
	const SWatch::SState before = watch.Now(world);

	world.Catalog.AddHardDependency(owner, extra);
	ASSERT_TRUE(Rebuild(world, owner, watch));
	EXPECT_EQ(watch.Reloaded, 1u) << "another closure: reloaded";
	EXPECT_EQ(watch.Now(world).Version, before.Version + 1u);
	const HAsset slotExtra = world.Table.Find(extra);
	ASSERT_TRUE(slotExtra.IsValid()) << "the new dependency was made";
	EXPECT_EQ(world.StateOf(slotExtra), EAssetState::Ready) << "and loaded";
	EXPECT_EQ(world.CountOf(slotExtra, ESlotCount::Private), 1u) << "and its owner holds it";
	EXPECT_EQ(ModelOf(watch.Slot).Deps, std::vector<HAsset> { slotA }) << "its payload names what its bytes name";
}

// The owner's bytes import a label of its own ("this asset", §4.5) that a rename's alias carried to another sub-entry: the
// same bytes resolve to another id now, so it reloads and its payload holds the new id.
TEST(StreamableReloadCutoff, AnUnchangedRebuildOfAnOwnerAnIdOfWhichResolvesElsewhereStillReloads)
{
	CStreamableTestWorld world(CutoffDesc());
	const SGuid guid = TestGuid(20u);
	const SAssetId64 owner = MakeAssetId64(SAssetId { guid, 0u });
	const SAssetId64 first = MakeAssetId64(SAssetId { guid, 7u });
	const SAssetId64 second = MakeAssetId64(SAssetId { guid, 8u });
	const SAssetId64 label = MakeAssetId64(SAssetId { guid, MakeSubId("material:Body") });
	world.Catalog.Add(
		SAssetId { guid, 0u }, test::STestAssetTypes::ModelIndex, reflect::InvalidTypeId, "/Project/Test/Owner");
	world.Catalog.Add(
		SAssetId { guid, 7u }, test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId, "/Project/Test/Owner#7");
	world.Catalog.Add(
		SAssetId { guid, 8u }, test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId, "/Project/Test/Owner#8");
	world.Catalog.AddAlias(label, first);
	world.AddChunks(owner, { "model\nimport-own material:Body" });
	world.AddChunks(first, { "first" });
	world.AddChunks(second, { "second" });
	CStreamableHandle held = Hold(world, owner);
	SWatch watch { held.GetSlot(), &world.Types.Model };
	ASSERT_TRUE(Settle(world, watch));
	ASSERT_EQ(ModelOf(watch.Slot).OwnIds, std::vector<SAssetId64> { first });
	const SWatch::SState before = watch.Now(world);

	world.Catalog.AddAlias(label, second);   // the label renamed onto the other sub-entry
	ASSERT_TRUE(Rebuild(world, owner, watch));
	EXPECT_EQ(watch.Reloaded, 1u) << "an id it names resolves elsewhere: reloaded";
	EXPECT_EQ(watch.Now(world).Version, before.Version + 1u);
	EXPECT_EQ(ModelOf(watch.Slot).OwnIds, std::vector<SAssetId64> { second });
}

// After a module barrier (the worker pool's epoch moved: the type's code may be another's) the same bytes reload once, and
// the reload is the baseline under the new epoch; a type that declares EReloadPolicy::RefinalizeDependents (§9.2: its
// payload copies data out of its dependencies) reloads on every change.
TEST(StreamableReloadCutoff, AnUnchangedRebuildStillReloadsAfterAModuleBarrierAndForATypeThatRefinalizesItsDependents)
{
	{
		CStreamableTestWorld world(CutoffDesc());
		const SAssetId64 a = TestId(1u);
		world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "a" });
		CStreamableHandle held = Hold(world, a);
		SWatch watch { held.GetSlot(), &world.Types.Blob };
		ASSERT_TRUE(Settle(world, watch));
		const SWatch::SState before = watch.Now(world);

		(void)world.Pool.BumpEpoch();   // what a game-module reload's barrier does to the worker pool (§6.7)
		ASSERT_TRUE(Rebuild(world, a, watch));
		EXPECT_EQ(watch.Reloaded, 1u) << "decoded under another epoch: reloaded";
		EXPECT_EQ(watch.Now(world).Decodes, before.Decodes + 1u);
		ASSERT_TRUE(Rebuild(world, a, watch));
		EXPECT_EQ(watch.Reloaded, 1u) << "the reload decoded it under this epoch";
		EXPECT_EQ(watch.Now(world).Version, before.Version + 1u);
	}
	{
		test::CTestAssetType refinalizing { test::CTestAssetType::EKind::Blob, "Test.Refinalizing" };
		CAssetTypeRegistry types;
		SAssetTypeInfo unknown;
		unknown.Name = "Test.Unknown";
		(void)types.Register(unknown);
		SAssetTypeInfo info = refinalizing.GetInfoRef();
		info.Reload = EReloadPolicy::RefinalizeDependents;
		const EAssetTypeIndex index = types.Register(info);
		ASSERT_EQ(index, static_cast<EAssetTypeIndex>(1u));
		CStreamableTestWorld world(CutoffDesc(&types));
		const SAssetId64 a = TestId(1u);
		world.AddAsset(a, index, { "a" });
		CStreamableHandle held = Hold(world, a);
		SWatch watch { held.GetSlot(), &refinalizing };
		ASSERT_TRUE(Settle(world, watch));
		const SWatch::SState before = watch.Now(world);
		ASSERT_TRUE(Rebuild(world, a, watch));
		ASSERT_TRUE(Rebuild(world, a, watch));
		EXPECT_EQ(watch.Reloaded, 2u) << "a type that finalizes from its dependencies reloads every time";
		EXPECT_EQ(watch.Now(world).Version, before.Version + 2u);
		held.Release();
		world.ShutDown();
	}
}

// A transient build's values are blocks in memory with no raw hash (decision 25): nothing is compared, so each publication
// reloads - the same bytes as the file's, then two different builds of one size - and so does the stored output that
// replaces the last one, although its bytes are the first ones.
TEST(StreamableReloadCutoff, AValueWithNoRawHashAlwaysReloadsATransientBuildsAndTheStoredOutputThatReplacesThem)
{
	CStreamableTestWorld world(CutoffDesc());
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "v1" });
	CStreamableHandle held = Hold(world, a);
	SWatch watch { held.GetSlot(), &world.Types.Blob };
	ASSERT_TRUE(Settle(world, watch));
	const SWatch::SState before = watch.Now(world);

	uint32 expected = 0u;
	for (const FStringView text : { FStringView("v1"), FStringView("v2"), FStringView("v3") })
	{
		ASSERT_TRUE(world.Source.PublishTransient(a, MemoryBlocks(world, { text })));
		world.Provider.MarkChanged(a);   // the provider's feed: a transient build published
		ASSERT_TRUE(Settle(world, watch));
		++expected;
		EXPECT_EQ(watch.Reloaded, expected) << FString(text).CStr();
		EXPECT_EQ(world.TextOf(watch.Slot), FString(text));
	}
	world.Republish(a);   // the stored output again: the transient dropped
	world.Provider.MarkChanged(a);
	ASSERT_TRUE(Settle(world, watch));
	EXPECT_EQ(watch.Reloaded, expected + 1u) << "the stored output replaces a transient's payload";
	EXPECT_EQ(world.TextOf(watch.Slot), "v1");
	EXPECT_EQ(watch.Now(world).Version, before.Version + expected + 1u);
}
