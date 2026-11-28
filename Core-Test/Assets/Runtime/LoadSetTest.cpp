// CLoadSet (Assets/Manager/LoadSet.h; AssetManager-Design §10.5; M6 decision 28, V14; piece G6). Invariants:
// - GEA Table 7.2 without Transition (decision 28): X = {A, B, C}, then Y = {B, C, D, E} preloaded, then X cleared - the
//   increment-new, decrement-old order - gives the public counts of A..E 1,1,1,0,0 -> 1,2,2,1,1 -> 0,1,1,1,1, row by row;
//   B and C are read once in the whole test; A drops to the soft cache (Cached) in the next Pump.
// - A set's Preload is one Request, WaitUntilComplete one wait over every request of the set; progress and IsComplete
//   follow its requests; AddSlot holds one more public ref; FRT_ASSET constants preload by GUID or, path-only, through the
//   catalog's path index; Clear drops everything and a destroyed set clears itself.
// Every wait is bounded (M7 decisions 39, 40): WaitUntilComplete with a deadline or test::LoadNowWithin (BoundedWaits.h).
#include <gtest/gtest.h>

#include <map>

#include "Assets/Runtime/BoundedWaits.h"
#include "Assets/Runtime/FakeCatalog.h"

#include "Assets/AssetRefConst.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Runtime/SlotApi.h"

using namespace frt;
using namespace frt::assets;
using test::CFakeIoBackend;
using test::CStreamableTestWorld;
using test::TestId;


TEST(LoadSet, GeaTable72TwoSetsInTheIncrementNewDecrementOldOrderReloadNothingTheyShare)
{
	CStreamableTestWorld world;
	const char* const names[] = { "A", "B", "C", "D", "E" };
	SAssetId64 ids[5];
	for (uint32 i = 0u; i < 5u; ++i)
	{
		ids[i] = TestId(i + 1u);
		world.AddAsset(ids[i], test::STestAssetTypes::BlobIndex, { names[i] });
	}
	// The read counter: reads per asset file.
	std::map<FString, uint32> reads;
	world.Fake.SetFaultHook([&] (const CFakeIoBackend::SReadInfo& Read)
	{
		++reads[FString(Read.Path)];
		return CFakeIoBackend::SReadFault {};
	});
	const auto counts = [&] ()
	{
		std::vector<uint32> row;
		for (const SAssetId64 id : ids)
		{
			const HAsset slot = world.Table.Find(id);
			row.push_back(world.Table.IsLive(slot) ? world.CountOf(slot, ESlotCount::Public) : 0u);
		}
		return row;
	};

	CLoadSet x("World:X");
	CLoadSet y("World:Y");
	x.Preload(std::span<const SAssetId64>(ids, 3u));
	ASSERT_TRUE(x.WaitUntilComplete(10.0));
	EXPECT_EQ(counts(), (std::vector<uint32> { 1u, 1u, 1u, 0u, 0u }));

	y.Preload(std::span<const SAssetId64>(ids + 1u, 4u));
	ASSERT_TRUE(y.WaitUntilComplete(10.0));
	EXPECT_EQ(counts(), (std::vector<uint32> { 1u, 2u, 2u, 1u, 1u }));

	x.Clear();
	EXPECT_EQ(counts(), (std::vector<uint32> { 0u, 1u, 1u, 1u, 1u }));
	world.Pump();
	const HAsset a = world.Table.Find(ids[0]);
	EXPECT_EQ(world.StateOf(a), EAssetState::Cached) << "A drops to the soft cache";
	EXPECT_EQ(assets::detail::FindResident(ids[0]), a);
	for (uint32 i = 1u; i < 5u; ++i)
	{
		EXPECT_EQ(world.StateOf(world.Table.Find(ids[i])), EAssetState::Ready) << names[i];
	}
	for (uint32 i = 0u; i < 5u; ++i)
	{
		EXPECT_EQ(reads[world.FileOf(ids[i])], 1u) << names[i] << " is read exactly once";
	}
	EXPECT_EQ(world.Types.Blob.Decodes, 5u);
	EXPECT_EQ(world.Fake.ViolationCount(), 0u);
}

TEST(LoadSet, PreloadWaitProgressAddSlotConstantsAndClear)
{
	CStreamableTestWorld world(test::SStreamableWorldDesc { .MaxDelayMs = 1.0 });
	const SAssetId64 a = TestId(1u);
	const SAssetId64 b = TestId(2u);
	const SAssetId64 c = TestId(3u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "a" });
	world.AddAsset(b, test::STestAssetTypes::BlobIndex, { "b" });
	world.AddAsset(c, test::STestAssetTypes::BlobIndex, { "c" });

	auto set = std::make_unique<CLoadSet>("Play");
	EXPECT_EQ(set->GetName(), "Play");
	EXPECT_TRUE(set->IsEmpty());
	EXPECT_TRUE(set->IsComplete());
	// A GUID constant (no lookup) and a path-only one (the catalog's path index).
	world.Catalog.Add(b, test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId, "/Project/Data/B.bin");
	constexpr SAssetRefConst byGuid = FRT_ASSET("a56c0000010000000000000000000001", "/Project/Test/hint");   // test::TestGuid(1u)
	constexpr SAssetRefConst byPath = FRT_ASSET("/Project/Data/B.bin");
	ASSERT_EQ(GetIdOf(byGuid), a);
	set->Preload({ byGuid, byPath }, ELoadPriority::Normal);
	EXPECT_FALSE(set->IsEmpty());
	ASSERT_TRUE(set->WaitUntilComplete(10.0));
	EXPECT_TRUE(set->IsComplete());
	EXPECT_FLOAT_EQ(set->GetProgress(), 1.0f);
	const HAsset slotA = world.Table.Find(a);
	const HAsset slotB = world.Table.Find(b);
	EXPECT_EQ(world.TextOf(slotA), "a");
	EXPECT_EQ(world.TextOf(slotB), "b");
	EXPECT_EQ(set->GetResidentBytes(), 2u) << "the CpuData pool's charges of its slots: a's and b's one byte each";

	const HAsset slotC = test::LoadNowWithin(world.Get(), c, 10.0);
	ASSERT_TRUE(slotC.IsValid());
	assets::detail::AddPublicRef(slotC);   // the caller's ref (what a TAssetPtr from a load holds)
	set->AddSlot(slotC);
	assets::detail::ReleasePublicRef(slotC);
	world.Pump();
	EXPECT_EQ(world.StateOf(slotC), EAssetState::Ready) << "held by the set";
	EXPECT_EQ(world.CountOf(slotC, ESlotCount::Public), 1u);
	EXPECT_EQ(set->GetResidentBytes(), 3u);
	EXPECT_EQ(world.Table.GetSets(slotC).size(), 1u) << "the slot lists the set that holds it";

	set->Clear();
	EXPECT_TRUE(set->IsEmpty());
	EXPECT_TRUE(world.Table.GetSets(slotC).empty()) << "and stops listing it once cleared";
	EXPECT_TRUE(world.Table.GetSets(slotA).empty());
	world.Pump();
	EXPECT_EQ(world.StateOf(slotA), EAssetState::Cached);
	EXPECT_EQ(world.StateOf(slotC), EAssetState::Cached);

	set->Preload(std::span<const SAssetId64>(&a, 1u));
	set.reset();   // a destroyed set clears itself
	EXPECT_EQ(world.CountOf(slotA, ESlotCount::Public), 0u);
}
