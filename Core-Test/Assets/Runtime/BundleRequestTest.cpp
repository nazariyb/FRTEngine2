// Requests for primary assets and bundles (CAssetManager::LoadPrimary, LoadPrimaries, LoadByQuery, LoadRows, ChangeBundles;
// CStreamableHandle::Combine; AssetManager-Design §8.4, §10.3, §10.4) over the fake catalog, provider and I/O backend.
// Invariants:
// - A bundle belongs to the request: two handles on one primary asset hold and release their own members.
// - The expansion is the primary assets in the caller's order, then breadth first the members of each named bundle by id, and
//   those of the members that are primary themselves under the same name; each asset once, whatever the records' order. What a
//   bundle leaves out and a name no type declares are each said once per request, and fail nothing.
// - Nothing is read from a catalog that still scans or while a module is replaced: until then the request is not complete.
// - Admission decides for the whole expansion, and an admitted one goes to the disk as one batch; deterministic streaming
//   publishes it, its changes and a transition in one order whatever order the reads complete in.
// - ChangeBundles goes from one set to the other without a moment in which a shared member has no ref: what is new loads,
//   what leaves goes once the new part has settled, or at once when admission holds that part. A live request follows its
//   primary assets' records, and its module's types.
// - Combine holds the slots its sources hold, not what their ids name now.
// - A public wait on something unfinished outside a loading phase is one synchronous load, named by who asked for it.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <source_location>
#include <thread>
#include <vector>

#include "Assets/BenchmarkBudget.h"
#include "Assets/Manager/ManagerTestTypes.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Log/LogCapture.h"
#include "TestCommon.h"

#include "Assets/AssetRefConst.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Timestamp.h"
#include "UI/LoadedAssetsPanel.h"

using namespace frt;
using namespace frt::assets;
using test::CFakeIoBackend;
using test::CStreamableTestWorld;
using test::SStreamableWorldDesc;
using test::TestGuid;
using test::TestId;


namespace
{
constexpr FStringLiteral Alias = "BundleTest.Weapon";
constexpr uint32 LastNumber = 120u;   // the tests' assets are TestId(1) to TestId(LastNumber)

uint32 NumberOf (SAssetId64 Id)
{
	for (uint32 number = 1u; number <= LastNumber; ++number)
	{
		if (TestId(number) == Id)
		{
			return number;
		}
	}
	return 0u;
}

std::vector<uint32> NumbersOf (const CStreamableHandle& Handle)
{
	std::vector<uint32> numbers;
	for (uint32 i = 0u; i < Handle.GetNum(); ++i)
	{
		numbers.push_back(NumberOf(Handle.GetId(i)));
	}
	return numbers;
}

// Numbers in the order of their ids: how a bundle lists its members.
std::vector<uint32> ById (std::vector<uint32> Numbers)
{
	std::sort(Numbers.begin(), Numbers.end(), [] (uint32 A, uint32 B) { return TestId(A).Value < TestId(B).Value; });
	return Numbers;
}

std::vector<uint32> Join (std::initializer_list<std::vector<uint32>> Lists)
{
	std::vector<uint32> all;
	for (const std::vector<uint32>& list : Lists)
	{
		all.insert(all.end(), list.begin(), list.end());
	}
	return all;
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Needle, std::optional<log::ELevel> Level = {})
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Needle) && (!Level.has_value() || entry.Level == *Level) ? 1u : 0u;
	}
	return count;
}

FString Describe (const test::CLogCapture& Capture)
{
	FString text;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		text += entry.Line;
		text += "\n";
	}
	return text;
}

// The places the open requests have in the issue order.
std::vector<uint64> PlacesOf (CStreamableManager& Manager)
{
	ui::CLoadedAssetsModel model;
	model.Refresh(Manager);
	std::vector<uint64> places;
	for (uint32 i = 0u; i < model.GetRequestCount(); ++i)
	{
		places.push_back(model.DescribeRequest(i).Sequence);
	}
	return places;
}

SPrimaryAssetId Weapon (FStringView Name)
{
	return SPrimaryAssetId { InternPrimaryAlias(Alias), FString(Name) };
}

// The barrier of a module replaced by itself, up to its resume: Inside runs while every request waits. With an empty image no
// type goes; the assets of a type registered from Image are unloaded, and load again after the resume.
void ReplaceModule (CStreamableTestWorld& World, TFunctionRef<void()> Inside, const platform::SModuleImage& Image = {})
{
	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&World] { World.Pool.CancelAllAndDrain(); };
	platform::RunModuleRelease(Image, steps);
	World.Pool.BumpEpoch();
	Inside();
	World.Engine().OnModuleLoaded();
}


// The manager over the test world, its assets named by their numbers.
class CBundleWorld
{
public:
	explicit CBundleWorld (const SStreamableWorldDesc& Desc = {})
		: World(Desc)
		, Manager(SAssetManagerDesc { .Catalog = &World.Catalog, .Streamable = &World.Get() })
	{
		World.Fake.SetFaultHook([this] (const CFakeIoBackend::SReadInfo& Read)
		{
			++Reads[FString(Read.Path)];
			return CFakeIoBackend::SReadFault {};
		});
	}

	~CBundleWorld () { World.ShutDown(); }

	void AddBlobs (uint32 First, uint32 Last)
	{
		for (uint32 number = First; number <= Last; ++number)
		{
			World.AddAsset(TestId(number), test::STestAssetTypes::BlobIndex, { FString::Format("asset {}", number) });
		}
	}

	// A model that hard-references Needs.
	void AddModel (uint32 Number, std::initializer_list<uint32> Needs)
	{
		FString text("model");
		for (const uint32 need : Needs)
		{
			text += FString::Format(" hard {}", TestGuid(need).ToString());
			World.Catalog.AddHardDependency(TestId(Number), TestId(need));
		}
		World.AddAsset(TestId(Number), test::STestAssetTypes::ModelIndex, { text });
	}

	void AddWeapon (uint32 Number, FStringView Name)
	{
		if (!World.Catalog.Contains(TestId(Number)))
		{
			AddBlobs(Number, Number);
		}
		World.Catalog.AddPrimary(Alias, Name, TestId(Number));
	}

	void SetBundle (uint32 Owner, FStringView Bundle, const std::vector<uint32>& Members)
	{
		std::vector<SAssetId64> ids;
		for (const uint32 member : Members)
		{
			ids.push_back(TestId(member));
		}
		World.Catalog.SetBundle(TestId(Owner), Bundle, ids);
	}

	[[nodiscard]] HAsset SlotOf (uint32 Number) const { return World.Table.Find(TestId(Number)); }

	[[nodiscard]] EAssetState StateOf (uint32 Number) const
	{
		const HAsset slot = SlotOf(Number);
		return World.Table.IsLive(slot) ? World.StateOf(slot) : EAssetState::Registered;
	}

	[[nodiscard]] uint32 PublicOf (uint32 Number) const
	{
		const HAsset slot = SlotOf(Number);
		return World.Table.IsLive(slot) ? World.CountOf(slot, ESlotCount::Public) : 0u;
	}

	[[nodiscard]] uint32 ReadsOf (uint32 Number)
	{
		const auto it = Reads.find(World.FileOf(TestId(Number)));
		return it != Reads.end() ? it->second : 0u;
	}

	// The reads of Count groups have reached the ManualStep fake.
	[[nodiscard]] bool WaitForReads (uint32 Count)
	{
		return World.Get().PumpUntil([&] { return World.Fake.GetPendingGroupCount() >= Count; }, 10.0);
	}

	// Waits as nobody's synchronous load: a bare predicate, which escalates nothing and counts nothing.
	[[nodiscard]] bool Finish (const CStreamableHandle& Handle)
	{
		return World.Get().PumpUntil([&] { return Handle.IsComplete(); }, 10.0);
	}

	// The same over a ManualStep fake: whatever is read is completed.
	[[nodiscard]] bool FinishByHand (const CStreamableHandle& Handle)
	{
		return World.Get().PumpUntil([&]
		{
			World.Fake.CompleteAll();
			return Handle.IsComplete();
		}, 10.0);
	}

	// The refs and pins of every slot, for a test that everything was let go.
	[[nodiscard]] uint32 CountRefs () const
	{
		uint32 refs = 0u;
		World.Table.ForEachLive([&] (HAsset Slot)
		{
			refs += World.CountOf(Slot, ESlotCount::Public) + World.CountOf(Slot, ESlotCount::Private)
				+ World.CountOf(Slot, ESlotCount::InFlight);
		});
		return refs;
	}

	CStreamableTestWorld World;
	CAssetManager Manager;
	std::map<FString, uint32> Reads;   // per file
};


// A second residency pool, as a GPU pool is to the manager: it charges each slot of the type it is attached to the same few
// bytes, from Finalize to Unload.
class CFakePool final : public IResidencyPool
{
public:
	[[nodiscard]] virtual FStringLiteral GetName () const override { return "Test.Gpu"; }
	[[nodiscard]] virtual uint64 GetBudgetBytes () const override { return Budget; }
	[[nodiscard]] virtual uint64 GetResidentBytes () const override { return Resident; }
	virtual void TickCpu (const SResidencyContext& /*Context*/) override {}
	virtual uint64 Trim (uint64 /*BytesToFree*/, ETrimReason /*Reason*/) override { return 0u; }
	[[nodiscard]] virtual bool IsIdle () const override { return true; }

	void Attach (CStreamableTestWorld& World, test::CTestAssetType& Type)
	{
		Type.Pool = this;
		Type.FinalizeHook = [this] (const SFinalizeContext& Ctx)
		{
			Resident += ChargePerSlot;
			++Charges[(static_cast<uint64>(Ctx.Owner.Generation) << 32u) | Ctx.Owner.Index];
		};
		Type.UnloadHook = [this] (const SUnloadContext& Ctx)
		{
			if (!Ctx.bSwapped
				&& Charges.erase((static_cast<uint64>(Ctx.Owner.Generation) << 32u) | Ctx.Owner.Index) != 0u)
			{
				Resident -= ChargePerSlot;
			}
		};
		World.Engine().RegisterPool(*this);
	}

	static constexpr uint64 ChargePerSlot = 10u;

	uint64 Budget = ~0ull;
	uint64 Resident = 0u;

private:
	std::map<uint64, uint32> Charges;
};
}


// ---------------- The expansion ----------------

// UI and World of one weapon, asked for by two handles: each holds the weapon, its own members and what both bundles list, and
// lets go of its own alone.
TEST(BundleRequest, TwoHandlesOnOneWeaponHoldAndReleaseTheirOwnMembers)
{
	CBundleWorld world;
	world.AddBlobs(1u, 4u);
	world.AddWeapon(1u, "Rifle");
	world.SetBundle(1u, "UI", { 2u, 3u });
	world.SetBundle(1u, "World", { 3u, 4u });

	CStreamableHandle ui = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	CStreamableHandle play = world.Manager.LoadPrimary(TestId(1u), { "world" });
	ASSERT_TRUE(world.Finish(ui));
	ASSERT_TRUE(world.Finish(play));
	EXPECT_FALSE(ui.HasFailures());
	EXPECT_EQ(NumbersOf(ui), Join({ { 1u }, ById({ 2u, 3u }) }));
	EXPECT_EQ(NumbersOf(play), Join({ { 1u }, ById({ 3u, 4u }) }));
	EXPECT_EQ(world.World.TextOf(ui.GetSlot(0u)), "asset 1");
	const auto counts = [&]
	{
		return std::vector<uint32> { world.PublicOf(1u), world.PublicOf(2u), world.PublicOf(3u), world.PublicOf(4u) };
	};
	EXPECT_EQ(counts(), (std::vector<uint32> { 2u, 1u, 2u, 1u }));

	ui.Release();
	world.World.Pump();
	EXPECT_EQ(counts(), (std::vector<uint32> { 1u, 0u, 1u, 1u })) << "3 and the weapon are the other handle's too";
	EXPECT_EQ(world.StateOf(2u), EAssetState::Cached);
	EXPECT_EQ(world.StateOf(3u), EAssetState::Ready);
	EXPECT_TRUE(play.IsComplete());
	play.Release();
	world.World.Pump();
	EXPECT_EQ(world.CountRefs(), 0u);
	for (uint32 number = 1u; number <= 4u; ++number)
	{
		EXPECT_EQ(world.ReadsOf(number), 1u) << number;
	}
}

// 2 and 1 are asked for, in that order. 3 is primary too and refers back to 1 (a cycle); it is reached under World from both
// (a diamond) and under UI from 1, so its own members of both names follow. 13 hard-references 4, which is primary: that loads
// 4 and expands nothing of it.
TEST(BundleRequest, TheExpansionIsBreadthFirstUnderEachNameAndListsAnAssetOnce)
{
	std::vector<std::vector<uint32>> orders;
	for (const bool bReversed : { false, true })
	{
		CBundleWorld world;
		std::vector<std::function<void()>> records {
			[&] { world.AddBlobs(10u, 12u); },
			[&] { world.AddBlobs(14u, 15u); },
			[&] { world.AddModel(13u, { 4u }); },
			[&] { world.AddWeapon(1u, "Rifle"); },
			[&] { world.AddWeapon(2u, "Bow"); },
			[&] { world.AddWeapon(3u, "Owner"); },
			[&] { world.AddWeapon(4u, "Hidden"); },
			[&] { world.SetBundle(1u, "World", { 10u, 3u }); },
			[&] { world.SetBundle(1u, "UI", { 3u }); },
			[&] { world.SetBundle(2u, "World", { 13u, 3u, 10u }); },
			[&] { world.SetBundle(2u, "UI", { 15u }); },
			[&] { world.SetBundle(3u, "World", { 1u, 11u }); },
			[&] { world.SetBundle(3u, "UI", { 12u }); },
			[&] { world.SetBundle(4u, "World", { 14u }); }
		};
		if (bReversed)
		{
			std::reverse(records.begin(), records.end());
		}
		for (const std::function<void()>& add : records)
		{
			add();
		}
		const SAssetId64 ids[] = { TestId(2u), TestId(1u) };
		CStreamableHandle handle = world.Manager.LoadPrimaries(ids, { "World", "UI" });
		ASSERT_TRUE(world.Finish(handle));
		EXPECT_FALSE(handle.HasFailures());
		EXPECT_EQ(NumbersOf(handle), Join({ { 2u, 1u }, ById({ 3u, 10u, 13u }), { 15u, 11u, 12u } }));
		orders.push_back(NumbersOf(handle));
		EXPECT_EQ(world.StateOf(4u), EAssetState::Ready) << "a dependency";
		EXPECT_EQ(world.PublicOf(4u), 0u) << "which is all it is";
		EXPECT_EQ(world.StateOf(14u), EAssetState::Registered) << "a primary asset a closure reaches is not expanded";
	}
	EXPECT_EQ(orders[0], orders[1]);
}

// A name no type of the primary assets declares: one warning per request. A declared bundle without members: no news. A member
// the cook does not ship: one line, for information; one that names no asset: one warning. None of them is a failure, and a
// change of the request says none of it again.
TEST(BundleRequest, WhatIsLeftOutIsSaidOncePerRequest)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CBundleWorld world;
	world.AddBlobs(2u, 9u);
	for (const uint32 weapon : { 1u, 5u })
	{
		world.World.AddAsset(
			TestId(weapon), test::STestAssetTypes::BlobIndex, { "a weapon" }, EChunkCodec::None, types.Weapon);
		world.AddWeapon(weapon, weapon == 1u ? "Rifle" : "Bow");
		world.SetBundle(weapon, "UI", { 2u });
		world.World.Catalog.SetOmittedBundleMembers(TestId(weapon), "UI", { TestId(8u), TestId(100u) });
	}
	const SAssetId64 ids[] = { TestId(1u), TestId(5u) };
	test::CLogCapture capture;
	CStreamableHandle handle = world.Manager.LoadPrimaries(ids, { "ui", "World", "Typo", "typo" });
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_FALSE(handle.HasFailures());
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 1u, 5u, 2u }));
	const FString shipped = FString::Format("/Project/Test/{:016x}, which the cook does not ship", TestId(8u).Value);
	const FString unknown = FString::Format("{:016x}, which names no asset", TestId(100u).Value);
	const auto check = [&] (uint32 Requests)
	{
		EXPECT_EQ(CountLines(capture, "declares the bundle Typo", log::ELevel::Warning), Requests)
			<< Describe(capture).CStr();
		EXPECT_EQ(CountLines(capture, shipped, log::ELevel::Info), Requests) << Describe(capture).CStr();
		EXPECT_EQ(CountLines(capture, unknown, log::ELevel::Warning), Requests) << Describe(capture).CStr();
		EXPECT_EQ(CountLines(capture, "the bundle World"), 0u) << "declared, without members";
		EXPECT_EQ(CountLines(capture, "BundleRequestTest.cpp"), 3u * Requests) << "each names who asked";
	};
	check(1u);
	world.Manager.ChangeBundles(handle, {}, { "World" });
	world.World.Catalog.MarkChanged(TestId(1u));
	world.World.Pump();
	check(1u);
	CStreamableHandle again = world.Manager.LoadPrimaries(ids, { "UI", "Typo" });
	check(2u);
}

// ---------------- When it expands ----------------

// The catalog knows the primary asset at once and its bundle three frames later: read before the scan's end, the bundle would
// have been short without a word. A query's request has no entry at all to wait for, and waits all the same.
TEST(BundleRequest, ARequestWaitsForTheScanAndThenLoadsWhatItFound)
{
	CBundleWorld world;
	world.World.Catalog.SetInitialScanComplete(false);
	world.AddWeapon(1u, "Rifle");
	test::CLogCapture capture;
	CStreamableHandle byName = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	CStreamableHandle byId = world.Manager.LoadPrimary(TestId(1u), { "UI" });
	CStreamableHandle nobody = world.Manager.LoadPrimary(Weapon("Sword"), { "UI" });
	CStreamableHandle none = world.Manager.LoadPrimaries({}, { "UI" });
	CStreamableHandle query = world.Manager.LoadByQuery(SAssetQuery().OfType("frt.Texture"));
	CStreamableHandle* const all[] = { &byName, &byId, &nobody, &none, &query };
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		world.World.Pump();
		for (CStreamableHandle* handle : all)
		{
			EXPECT_FALSE(handle->IsComplete());
			EXPECT_LT(handle->GetProgress(), 1.0f);
		}
	}
	EXPECT_EQ(NumbersOf(byId), (std::vector<uint32> { 1u })) << "what it was asked for, until then";
	EXPECT_EQ(NumbersOf(byName), (std::vector<uint32> { 0u }));
	EXPECT_EQ(world.World.Table.GetLiveCount(), 0u) << "nothing loads";
	EXPECT_TRUE(capture.GetEntries().empty()) << Describe(capture).CStr();

	world.AddBlobs(2u, 3u);
	world.SetBundle(1u, "UI", { 2u, 3u });
	world.World.Catalog.SetInitialScanComplete(true);
	world.World.Pump();
	for (CStreamableHandle* handle : all)
	{
		ASSERT_TRUE(world.Finish(*handle));
	}
	EXPECT_EQ(NumbersOf(byName), Join({ { 1u }, ById({ 2u, 3u }) }));
	EXPECT_EQ(NumbersOf(byId), NumbersOf(byName));
	EXPECT_FALSE(byName.HasFailures());
	EXPECT_TRUE(nobody.HasFailures());
	EXPECT_EQ(CountLines(capture, "BundleTest.Weapon:Sword"), 1u) << Describe(capture).CStr();
	EXPECT_EQ(none.GetNum(), 0u);
	EXPECT_FALSE(none.HasFailures());
	EXPECT_EQ(query.GetNum(), 0u);
}

// A wait for a request the scan still keeps goes on until the scan, which runs inside it, has ended.
TEST(BundleRequest, AWaitGoesOnThroughTheScan)
{
	CBundleWorld world;
	world.World.Catalog.SetInitialScanComplete(false);
	world.AddWeapon(1u, "Rifle");
	uint32 ticks = 0u;
	world.World.Catalog.NextDeadline = 0.0;   // the scan has work now: a wait does not sleep
	world.World.Catalog.OnTick = [&] (EPumpScope /*Scope*/)
	{
		if (++ticks == 3u)
		{
			world.AddBlobs(2u, 2u);
			world.SetBundle(1u, "UI", { 2u });
			world.World.Catalog.SetInitialScanComplete(true);
			world.World.Catalog.NextDeadline = -1.0;
		}
	};
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	EXPECT_TRUE(handle.WaitUntilComplete(10.0));
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 1u, 2u }));
	EXPECT_GE(ticks, 3u);
	world.World.Catalog.OnTick = nullptr;
}

TEST(BundleRequest, ARequestMadeWhileAModuleIsReplacedExpandsWhenItIsBack)
{
	CBundleWorld world;
	world.AddBlobs(2u, 3u);
	world.AddWeapon(1u, "Rifle");
	world.SetBundle(1u, "UI", { 2u });
	CStreamableHandle handle;
	CStreamableHandle none;
	CStreamableHandle query;
	ReplaceModule(world.World, [&]
	{
		test::CLogCapture capture;
		handle = world.Manager.LoadPrimary(TestId(1u), { "UI" });
		none = world.Manager.LoadPrimaries({}, { "UI" });
		query = world.Manager.LoadByQuery(SAssetQuery().OfType("frt.Texture"));
		EXPECT_FALSE(handle.IsComplete());
		EXPECT_FALSE(none.IsComplete()) << "nothing says yet that it is empty";
		EXPECT_FALSE(query.IsComplete()) << "the query runs when the module is back";
		EXPECT_TRUE(capture.GetEntries().empty()) << Describe(capture).CStr();
		EXPECT_EQ(world.StateOf(1u), EAssetState::Registered);
		world.SetBundle(1u, "UI", { 3u });   // what the module's types say now
	});
	ASSERT_TRUE(world.Finish(handle));
	ASSERT_TRUE(world.Finish(none));
	ASSERT_TRUE(world.Finish(query));
	EXPECT_EQ(query.GetNum(), 0u);
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 1u, 3u }));
	EXPECT_EQ(world.StateOf(2u), EAssetState::Registered);
}

// ---------------- Admission, batches, order ----------------

// The primary asset is CpuData's, its members a pool's that is over its budget: held whole, not half loaded. What is admitted
// later is what the catalog says then. A High request goes at once and says so.
TEST(BundleRequest, AdmissionDecidesForTheWholeExpansion)
{
	CFakePool pool;
	CBundleWorld world;
	pool.Attach(world.World, world.World.Types.Blob);
	world.AddBlobs(2u, 5u);
	world.AddModel(1u, {});
	world.AddWeapon(1u, "Rifle");
	world.SetBundle(1u, "UI", { 2u, 3u });
	CStreamableHandle full = world.World.Get().Request(std::vector<SAssetId64> { TestId(5u) });
	ASSERT_TRUE(world.Finish(full));
	pool.Budget = 5u;
	const uint64 issued = world.World.Fake.GetIssuedGroupCount();

	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		world.World.Pump();
	}
	EXPECT_FALSE(handle.IsComplete());
	EXPECT_EQ(world.World.Get().GetStats().AdmissionWaiting, 1u);
	EXPECT_EQ(world.World.Fake.GetIssuedGroupCount(), issued)
		<< "the primary asset's own pool has room: held with its members";
	EXPECT_EQ(world.CountRefs(), 4u) << "5's, and the held request's on the slots kept for its three";

	world.SetBundle(1u, "UI", { 3u, 4u });
	world.World.Catalog.MarkChanged(TestId(1u));
	full.Release();
	for (uint32 frame = 0u; frame < 3u && world.World.Get().GetStats().AdmissionWaiting != 0u; ++frame)
	{
		world.World.Pump();
	}
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_EQ(NumbersOf(handle), Join({ { 1u }, ById({ 3u, 4u }) }));
	EXPECT_EQ(world.ReadsOf(2u), 0u) << "in the bundle no more when the request was admitted";

	EXPECT_EQ(pool.Resident, 20u);
	world.SetBundle(1u, "World", { 5u });
	test::CLogCapture capture;
	CStreamableHandle high = world.Manager.LoadPrimary(Weapon("Rifle"), { "World" }, ELoadPriority::High);
	ASSERT_TRUE(world.Finish(high));
	EXPECT_EQ(CountLines(capture, "is admitted anyway"), 1u);
	world.World.Engine().UnregisterPool(pool);
}

// A module is replaced while admission holds a live request and a combined one, and their bundle lists something else when it is
// back; no change of a record says so. Whatever admits them first - the host's resume, a wait or a frame, with room in the pool
// again, or a raised priority without it - admits what the bundle lists now.
TEST(BundleRequest, WhatAdmissionHoldsIsReadAgainOnceAModuleIsBack)
{
	enum class EFirst : uint8
	{
		Resume,
		Priority,
		Wait,
		Frame
	};
	for (const EFirst first : { EFirst::Resume, EFirst::Priority, EFirst::Wait, EFirst::Frame })
	{
		SCOPED_TRACE(static_cast<uint32>(first));
		CFakePool pool;
		CBundleWorld world;
		pool.Attach(world.World, world.World.Types.Blob);
		world.AddBlobs(2u, 5u);
		world.AddModel(1u, {});
		world.AddWeapon(1u, "Rifle");
		world.SetBundle(1u, "UI", { 2u, 3u });
		CStreamableHandle full = world.World.Get().Request(std::vector<SAssetId64> { TestId(5u) });
		ASSERT_TRUE(world.Finish(full));
		pool.Budget = 5u;
		CStreamableHandle live;
		CStreamableHandle combined;
		ReplaceModule(world.World, [&]
		{
			live = world.Manager.LoadPrimary(TestId(1u), { "UI" });
			CStreamableHandle source = world.Manager.LoadPrimary(TestId(1u), { "UI" });
			combined = CStreamableHandle::Combine(std::span<CStreamableHandle>(&source, 1u));
		});
		world.World.Pump();
		ASSERT_EQ(world.World.Get().GetStats().AdmissionWaiting, 2u);
		ASSERT_EQ(NumbersOf(combined), Join({ { 1u }, ById({ 2u, 3u }) }));

		platform::SModuleReleaseSteps steps;
		steps.DrainPool = [&] { world.World.Pool.CancelAllAndDrain(); };
		platform::RunModuleRelease({}, steps);
		world.World.Pool.BumpEpoch();
		world.SetBundle(1u, "UI", { 3u, 4u });
		pool.Budget = first == EFirst::Priority ? 5u : ~0ull;
		if (first == EFirst::Resume || first == EFirst::Priority)
		{
			world.World.Engine().OnModuleLoaded();
		}
		if (first == EFirst::Priority)
		{
			live.SetPriority(ELoadPriority::High);
			combined.SetPriority(ELoadPriority::High);
		}
		if (first == EFirst::Frame)
		{
			world.World.Pump();
		}
		ASSERT_TRUE(world.Finish(live));
		ASSERT_TRUE(world.Finish(combined));
		EXPECT_EQ(NumbersOf(live), Join({ { 1u }, ById({ 3u, 4u }) }));
		EXPECT_EQ(NumbersOf(combined), Join({ { 1u }, ById({ 3u, 4u }) }));
		EXPECT_EQ(world.ReadsOf(2u), 0u);
		world.World.Engine().UnregisterPool(pool);
	}
}

// Twenty members that each need a blob of their own, with their primary asset: one batch at the backend.
TEST(BundleRequest, AnExpansionWithItsClosuresIsOneBatch)
{
	CBundleWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep, .bSharedFile = true });
	std::vector<uint32> members;
	world.AddBlobs(40u, 59u);
	for (uint32 i = 0u; i < 20u; ++i)
	{
		world.AddModel(10u + i, { 40u + i });
		members.push_back(10u + i);
	}
	world.AddBlobs(60u, 60u);
	world.AddWeapon(1u, "Rifle");
	world.SetBundle(1u, "World", members);
	// The shared file's open answers first, so that what follows is not split by it.
	CStreamableHandle open = world.World.Get().Request(std::vector<SAssetId64> { TestId(60u) });
	ASSERT_TRUE(world.WaitForReads(1u));
	ASSERT_TRUE(world.FinishByHand(open));

	const uint64 batches = world.World.Fake.GetStats().BatchesIssued;
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "World" });
	ASSERT_TRUE(world.WaitForReads(41u));
	EXPECT_EQ(world.World.Fake.GetPendingGroupCount(), 41u) << "the weapon, twenty members and what each needs";
	EXPECT_EQ(world.World.Fake.GetStats().BatchesIssued, batches + 1u);
	ASSERT_TRUE(world.FinishByHand(handle));
	EXPECT_EQ(handle.GetNum(), 21u);
	EXPECT_FALSE(handle.HasFailures());
}


namespace
{
struct SDeterministicRun
{
	std::vector<FString> Sequence;   // "frame:asset:change", in GetChanges order
	std::vector<uint64> Orders;      // the order the reads completed in
	uint64 Waits = 0u;
};


// LoadPrimaries with bundles in frame 1, its bundles changed while it loads (2), a second request (3), the bundles changed
// back in part (4), a transition between two sets (5), a member added to a live bundle (6), until frame 14.
SDeterministicRun RunBundleScript (uint64 Seed)
{
	SDeterministicRun result;
	SStreamableWorldDesc desc;
	desc.Seed = Seed;
	desc.LateFraction = 0.1;
	desc.LateDelayMs = 4.0;
	desc.bSharedFile = true;
	desc.Name = "BundleOrder";
	CBundleWorld world(desc);
	world.AddBlobs(10u, 49u);
	for (uint32 i = 0u; i < 5u; ++i)
	{
		world.AddModel(50u + i, { 30u + i, 31u + i });
	}
	world.AddWeapon(1u, "Rifle");
	world.AddWeapon(2u, "Bow");
	world.AddWeapon(3u, "Owner");
	world.SetBundle(1u, "UI", { 10u, 11u, 12u, 50u });
	world.SetBundle(1u, "World", { 12u, 13u, 14u, 51u, 3u });
	world.SetBundle(2u, "UI", { 15u, 16u, 52u });
	world.SetBundle(2u, "World", { 16u, 17u, 53u });
	world.SetBundle(3u, "World", { 18u, 19u, 1u });
	world.SetBundle(3u, "UI", { 20u, 54u });
	world.World.Engine().SetDeterministic(true, 2u);

	const auto pump = [&]
	{
		world.World.Pump();
		for (const SStreamableChange& change : world.World.Get().GetChanges())
		{
			result.Sequence.push_back(
				FString::Format("{}:{}:{}", world.World.Frame, NumberOf(change.Id), static_cast<int>(change.Change)));
		}
	};
	CLoadSet before("Before");
	CLoadSet after("After");
	std::vector<SAssetId64> old;
	std::vector<SAssetId64> next;
	for (uint32 i = 0u; i < 6u; ++i)
	{
		old.push_back(TestId(21u + i));
		next.push_back(TestId(24u + i));
	}
	before.Preload(old, ELoadPriority::Normal);
	const SAssetId64 weapons[] = { TestId(2u), TestId(1u) };
	CStreamableHandle handle = world.Manager.LoadPrimaries(weapons, { "UI" });
	pump();
	world.Manager.ChangeBundles(handle, { "World" }, { "UI" });
	pump();
	CStreamableHandle owner = world.Manager.LoadPrimary(TestId(3u), { "UI", "World" });
	pump();
	world.Manager.ChangeBundles(handle, { "UI" }, {});
	pump();
	next.push_back(TestId(3u));
	CLoadSet::Transition(before, after, next);
	pump();
	world.SetBundle(3u, "UI", { 20u, 54u, 40u, 41u });
	world.World.Catalog.MarkChanged(TestId(3u));
	while (world.World.Frame < 14u)
	{
		pump();
	}
	EXPECT_TRUE(handle.IsComplete());
	EXPECT_TRUE(owner.IsComplete());
	EXPECT_TRUE(after.IsComplete());
	result.Waits = world.World.Get().GetStats().DeterministicWaitsTotal;
	handle.Release();
	owner.Release();
	before.Clear();
	after.Clear();
	world.World.ShutDown();
	result.Orders = world.World.Fake.CompletionOrders();
	EXPECT_EQ(world.World.Fake.ViolationCount(), 0u) << "seed " << Seed;
	return result;
}
}


TEST(BundleRequest, FiftySeedsPublishARequestItsChangesAndATransitionInOneOrder)
{
	const SDeterministicRun first = RunBundleScript(1u);
	ASSERT_GE(first.Sequence.size(), 30u);
	std::set<std::vector<uint64>> orders { first.Orders };
	uint64 waits = first.Waits;
	for (uint64 seed = 2u; seed <= 50u; ++seed)
	{
		const SDeterministicRun run = RunBundleScript(seed);
		ASSERT_EQ(run.Sequence, first.Sequence) << "seed " << seed;
		orders.insert(run.Orders);
		waits += run.Waits;
	}
	EXPECT_GE(orders.size(), 25u) << "the seeds must change the completion order";
	EXPECT_GT(waits, 0u) << "the deterministic wait never blocked: the test would prove nothing";
}

// ---------------- What the calls answer ----------------

TEST(BundleRequest, TryGetFindsAPrimaryAssetWhileARequestKeepsItLoaded)
{
	// A budget of one byte: what nothing holds is evicted in the next Pump.
	CBundleWorld world(SStreamableWorldDesc {
		.Mode = CFakeIoBackend::EMode::ManualStep,
		.CpuDataBudgetBytes = 1u,
		.SoftCacheMinFrames = 0u
	});
	world.AddWeapon(1u, "Rifle");
	world.World.Catalog.AddFormerPrimary(Alias, "Musket", TestId(1u));
	EXPECT_FALSE(world.Manager.TryGetSlot(Weapon("Rifle")).IsValid());
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Musket"));
	ASSERT_TRUE(world.WaitForReads(1u));
	EXPECT_FALSE(world.Manager.TryGetSlot(Weapon("Rifle")).IsValid()) << "it still loads";
	ASSERT_TRUE(world.FinishByHand(handle));
	EXPECT_EQ(world.Manager.TryGetSlot(Weapon("rifle")), handle.GetSlot(0u));
	EXPECT_EQ(world.Manager.TryGetSlot(Weapon("Musket")), handle.GetSlot(0u)) << "by a former name";
	ASSERT_TRUE(handle.GetSlot(0u).IsValid());
	handle.Release();
	world.World.Pump();
	world.World.Pump();
	EXPECT_FALSE(world.Manager.TryGetSlot(Weapon("Rifle")).IsValid());
}

// Every id keeps its place: the null one, the one nothing knows, the one that is not primary (each a failure and one line),
// and the one asked for twice.
TEST(BundleRequest, LoadPrimariesKeepsEveryIdsPlace)
{
	CBundleWorld world;
	world.AddBlobs(2u, 9u);
	world.AddWeapon(1u, "Rifle");
	world.AddWeapon(3u, "Bow");
	world.SetBundle(1u, "UI", { 4u, 5u });
	world.SetBundle(3u, "UI", { 5u, 6u });
	world.SetBundle(1u, "World", { 7u });
	const SAssetId64 ids[] = { TestId(1u), SAssetId64 {}, TestId(99u), TestId(2u), TestId(1u), TestId(3u) };
	const std::vector<uint32> asked { 1u, 0u, 99u, 2u, 1u, 3u };
	test::CLogCapture capture;
	CStreamableHandle handle = world.Manager.LoadPrimaries(ids, { "UI" });
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_TRUE(handle.HasFailures());
	EXPECT_EQ(NumbersOf(handle), Join({ asked, ById({ 4u, 5u }), { 6u } }));
	EXPECT_EQ(handle.GetSlot(0u), world.SlotOf(1u));
	EXPECT_FALSE(handle.GetSlot(1u).IsValid());
	EXPECT_EQ(world.World.StateOf(handle.GetSlot(2u)), EAssetState::Failed);
	EXPECT_FALSE(handle.GetSlot(3u).IsValid()) << "not primary: not loaded";
	EXPECT_EQ(handle.GetSlot(4u), world.SlotOf(1u));
	EXPECT_EQ(world.StateOf(2u), EAssetState::Registered);
	EXPECT_EQ(CountLines(capture, "number 1 of them is null", log::ELevel::Error), 1u) << Describe(capture).CStr();
	EXPECT_EQ(CountLines(capture, "is not one, so it is not loaded", log::ELevel::Error), 1u);
	EXPECT_EQ(CountLines(capture, "LOAD003"), 1u) << "the unknown one, in a package";
	EXPECT_EQ(capture.GetEntries().size(), 3u) << Describe(capture).CStr();

	world.Manager.ChangeBundles(handle, { "World" }, { "UI" });
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_EQ(NumbersOf(handle), Join({ asked, { 7u } }));
	EXPECT_EQ(capture.GetEntries().size(), 3u) << Describe(capture).CStr();

	const SAssetId64 null[] = { TestId(1u), SAssetId64 {} };
	CStreamableHandle withNull = world.Manager.LoadPrimaries(null, {});
	ASSERT_TRUE(world.Finish(withNull));
	world.World.Pump();
	EXPECT_TRUE(withNull.HasFailures()) << "a place without a slot stays failed";
}

// A primary asset that is none: one error, a completed handle whose entry failed. A name nothing has: the same, as LOAD001 in
// dev and LOAD003 in a package, said once however often it is asked for, until the name exists.
TEST(BundleRequest, LoadPrimaryOfSomethingElseIsACompletedFailedHandle)
{
	for (const bool bDev : { true, false })
	{
		CBundleWorld world(SStreamableWorldDesc { .bProvider = bDev });
		world.AddBlobs(2u, 2u);
		test::CLogCapture capture;
		CStreamableHandle plain = world.Manager.LoadPrimary(TestId(2u), { "UI" });
		EXPECT_TRUE(plain.IsValid());
		EXPECT_TRUE(plain.IsComplete());
		EXPECT_TRUE(plain.HasFailures());
		EXPECT_EQ(plain.GetNum(), 1u);
		EXPECT_FALSE(plain.GetSlot(0u).IsValid());
		EXPECT_EQ(CountLines(capture, "is not one, so it is not loaded", log::ELevel::Error), 1u);
		EXPECT_EQ(capture.GetEntries().size(), 1u) << Describe(capture).CStr();

		CStreamableHandle unknown = world.Manager.LoadPrimary(Weapon("Sword"), { "UI" });
		CStreamableHandle again = world.Manager.LoadPrimary(Weapon("SWORD"));
		ASSERT_TRUE(world.Finish(unknown));
		ASSERT_TRUE(world.Finish(again));
		EXPECT_TRUE(unknown.HasFailures());
		EXPECT_TRUE(again.HasFailures());
		EXPECT_EQ(world.World.StateOf(unknown.GetSlot(0u)), EAssetState::Failed);
		EXPECT_EQ(CountLines(capture, bDev ? "LOAD001" : "LOAD003"), 2u)
			<< "one per spelling: " << Describe(capture).CStr();
		EXPECT_EQ(CountLines(capture, "the name BundleTest.Weapon:Sword names no asset"), 1u);
		CStreamableHandle third = world.Manager.LoadPrimary(Weapon("Sword"));
		EXPECT_EQ(CountLines(capture, "the name BundleTest.Weapon:Sword names no asset"), 1u) << "asked again: silent";

		world.AddWeapon(7u, "Sword");
		CStreamableHandle found = world.Manager.LoadPrimary(Weapon("Sword"));
		ASSERT_TRUE(world.Finish(found));
		EXPECT_FALSE(found.HasFailures());
		EXPECT_EQ(found.GetSlot(0u), world.SlotOf(7u));
	}
}

// An id that nothing had when it was asked for keeps its failed entry while anybody holds it, so when its asset appears its
// bundles stay away too: the request that is there and one made meanwhile load nothing for it, whether they ask for the asset
// or find it in the bundle of another one. Asked for after all let go, it loads with its members.
TEST(BundleRequest, AnAssetThatAppearsUnderAHeldUnknownIdBringsNoMembers)
{
	CBundleWorld world(SStreamableWorldDesc { .bProvider = true });
	world.AddBlobs(2u, 4u);
	world.AddWeapon(3u, "Bow");
	world.SetBundle(3u, "UI", { 4u });
	world.AddWeapon(5u, "Rack");
	world.SetBundle(5u, "UI", { 1u });
	const SAssetId64 ids[] = { TestId(1u), TestId(3u) };
	uint32 runs = 0u;
	CStreamableHandle handle = world.Manager.LoadPrimaries(ids, { "UI" });
	handle.OnComplete([&] (CStreamableHandle&) { ++runs; });
	ASSERT_TRUE(world.Finish(handle));
	world.World.Pump();
	EXPECT_TRUE(handle.HasFailures());
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 1u, 3u, 4u }));

	world.AddWeapon(1u, "Rifle");
	world.SetBundle(1u, "UI", { 2u });
	world.World.Catalog.MarkChanged(TestId(1u));
	world.World.Pump();
	EXPECT_TRUE(handle.IsComplete());
	EXPECT_TRUE(handle.HasFailures());
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 1u, 3u, 4u }));
	CStreamableHandle meanwhile = world.Manager.LoadPrimary(TestId(1u), { "UI" });
	ASSERT_TRUE(world.Finish(meanwhile));
	EXPECT_TRUE(meanwhile.HasFailures());
	EXPECT_EQ(NumbersOf(meanwhile), (std::vector<uint32> { 1u }));
	CStreamableHandle asMember = world.Manager.LoadPrimary(TestId(5u), { "UI" });
	ASSERT_TRUE(world.Finish(asMember));
	EXPECT_TRUE(asMember.HasFailures());
	EXPECT_EQ(NumbersOf(asMember), (std::vector<uint32> { 5u, 1u }));
	const SAssetId64 bothIds[] = { TestId(1u), TestId(5u) };
	CStreamableHandle asBoth = world.Manager.LoadPrimaries(bothIds, { "UI" });
	ASSERT_TRUE(world.Finish(asBoth));
	EXPECT_TRUE(asBoth.HasFailures());
	EXPECT_EQ(NumbersOf(asBoth), (std::vector<uint32> { 1u, 5u })) << "asked for: no member besides";
	world.World.Pump();
	EXPECT_EQ(world.ReadsOf(1u), 0u);
	EXPECT_EQ(world.ReadsOf(2u), 0u) << "a member was loaded for an asset that cannot be";
	EXPECT_EQ(runs, 1u);

	handle.Release();
	meanwhile.Release();
	asMember.Release();
	asBoth.Release();
	CStreamableHandle found = world.Manager.LoadPrimary(TestId(1u), { "UI" });
	ASSERT_TRUE(world.Finish(found));
	EXPECT_FALSE(found.HasFailures());
	EXPECT_EQ(NumbersOf(found), (std::vector<uint32> { 1u, 2u }));
	EXPECT_EQ(world.PublicOf(2u), 1u);
	asMember = world.Manager.LoadPrimary(TestId(5u), { "UI" });
	ASSERT_TRUE(world.Finish(asMember));
	EXPECT_FALSE(asMember.HasFailures());
	EXPECT_EQ(NumbersOf(asMember), (std::vector<uint32> { 5u, 1u, 2u }));
}

// Admission holds a request for a primary asset whose failed entry somebody else still holds. Whether the members come is
// decided when the request is admitted: with the entry released by then it gets the asset and its members, else neither. The
// same for a handle combined from such a request.
TEST(BundleRequest, WhatAdmissionHoldsTakesTheMembersOnceTheFailedEntryIsLetGo)
{
	for (const bool bLetGo : { true, false })
	{
		SCOPED_TRACE(bLetGo);
		CFakePool pool;
		CBundleWorld world(SStreamableWorldDesc { .bProvider = true });
		pool.Attach(world.World, world.World.Types.Blob);
		world.AddBlobs(2u, 5u);
		CStreamableHandle full = world.World.Get().Request(std::vector<SAssetId64> { TestId(5u) });
		CStreamableHandle unknown = world.World.Get().Request(std::vector<SAssetId64> { TestId(1u) });
		ASSERT_TRUE(world.Finish(full));
		ASSERT_TRUE(world.Finish(unknown));
		ASSERT_EQ(world.StateOf(1u), EAssetState::Failed);
		pool.Budget = 5u;
		world.AddWeapon(1u, "Rifle");
		world.SetBundle(1u, "UI", { 2u });
		world.World.Catalog.MarkChanged(TestId(1u));
		world.World.Pump();

		CStreamableHandle live = world.Manager.LoadPrimary(TestId(1u), { "UI" });
		CStreamableHandle source = world.Manager.LoadPrimary(TestId(1u), { "UI" });
		CStreamableHandle combined = CStreamableHandle::Combine(std::span<CStreamableHandle>(&source, 1u));
		source.Release();
		world.World.Pump();
		ASSERT_EQ(world.World.Get().GetStats().AdmissionWaiting, 2u);
		if (bLetGo)
		{
			unknown.Release();
		}
		world.World.Pump();
		EXPECT_EQ(world.World.Get().GetStats().AdmissionWaiting, 2u) << "still no room";
		EXPECT_EQ(world.ReadsOf(1u), 0u);

		pool.Budget = ~0ull;
		ASSERT_TRUE(world.Finish(live));
		ASSERT_TRUE(world.Finish(combined));
		const std::vector<uint32> expected = bLetGo ? std::vector<uint32> { 1u, 2u } : std::vector<uint32> { 1u };
		EXPECT_EQ(NumbersOf(live), expected);
		EXPECT_EQ(NumbersOf(combined), expected);
		EXPECT_EQ(live.HasFailures(), !bLetGo);
		EXPECT_EQ(combined.HasFailures(), !bLetGo);
		EXPECT_EQ(world.ReadsOf(2u), bLetGo ? 1u : 0u);
		world.World.Engine().UnregisterPool(pool);
	}
}

// An id that nothing had becomes another name of an asset (a consolidation). Its failed entry stays, but the asset has a slot
// of its own: as a member of another primary asset's bundle it comes in there, with its members.
TEST(BundleRequest, AnAssetUnderAHeldUnknownAliasStillLoadsAsAMember)
{
	CBundleWorld world(SStreamableWorldDesc { .bProvider = true });
	world.AddBlobs(2u, 2u);
	world.AddWeapon(1u, "Rifle");
	world.SetBundle(1u, "UI", { 2u });
	world.AddWeapon(3u, "Rack");
	world.SetBundle(3u, "UI", { 1u });
	const SAssetId64 ids[] = { TestId(99u), TestId(3u) };
	CStreamableHandle handle = world.Manager.LoadPrimaries(ids, { "UI" });
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 99u, 3u, 1u, 2u }));
	const HAsset failed = handle.GetSlot(0u);

	world.World.Catalog.AddAlias(TestId(99u), TestId(1u));
	world.World.Catalog.MarkChanged(TestId(99u));
	world.World.Pump();
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_TRUE(handle.HasFailures());
	EXPECT_EQ(handle.GetSlot(0u), failed);
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 99u, 3u, 1u, 2u }));
	EXPECT_EQ(world.StateOf(1u), EAssetState::Ready);
	EXPECT_EQ(world.PublicOf(2u), 1u);
}

// A primary asset that failed keeps its members, since it loads in its slot once it is mended; one that became another type
// meanwhile does not load in that slot, and its members go, until it is of its former type again. The same for one that is
// itself a member.
TEST(BundleRequest, AFailedPrimaryAssetOfAnotherTypeLetsItsMembersGo)
{
	CBundleWorld world(SStreamableWorldDesc { .bProvider = true });
	world.AddBlobs(2u, 2u);
	world.World.AddAsset(TestId(1u), test::STestAssetTypes::BlobIndex, { "fail-decode" });
	world.AddWeapon(1u, "Rifle");
	world.SetBundle(1u, "UI", { 2u });
	world.AddWeapon(3u, "Rack");
	world.SetBundle(3u, "UI", { 1u });
	CStreamableHandle handle = world.Manager.LoadPrimary(TestId(1u), { "UI" });
	CStreamableHandle rack = world.Manager.LoadPrimary(TestId(3u), { "UI" });
	ASSERT_TRUE(world.Finish(handle));
	ASSERT_TRUE(world.Finish(rack));
	EXPECT_EQ(world.StateOf(1u), EAssetState::Failed);
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 1u, 2u }));
	EXPECT_EQ(NumbersOf(rack), (std::vector<uint32> { 3u, 1u, 2u }));
	world.World.Catalog.MarkChanged(TestId(1u));
	world.World.Pump();
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 1u, 2u })) << "of the same type: it may load yet";

	world.AddModel(1u, {});
	world.World.Catalog.MarkChanged(TestId(1u));
	world.World.Pump();
	ASSERT_TRUE(world.Finish(handle));
	ASSERT_TRUE(world.Finish(rack));
	EXPECT_EQ(world.StateOf(1u), EAssetState::Failed);
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 1u }));
	EXPECT_EQ(NumbersOf(rack), (std::vector<uint32> { 3u, 1u }));
	world.World.Pump();
	EXPECT_EQ(world.PublicOf(2u), 0u);

	world.World.SetChunks(TestId(1u), {});   // its next data is a file of its own, as a build's is
	world.AddBlobs(1u, 1u);
	world.World.Catalog.MarkChanged(TestId(1u));
	world.World.Pump();
	for (uint32 frame = 0u; frame < 1000u && world.StateOf(1u) != EAssetState::Ready; ++frame)
	{
		world.World.Pump();
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	ASSERT_EQ(world.StateOf(1u), EAssetState::Ready);
	ASSERT_TRUE(world.Finish(handle));
	ASSERT_TRUE(world.Finish(rack));
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 1u, 2u }));
	EXPECT_EQ(NumbersOf(rack), (std::vector<uint32> { 3u, 1u, 2u }));
	EXPECT_EQ(world.PublicOf(2u), 2u);
	world.World.Pump();
	EXPECT_FALSE(handle.HasFailures());
	EXPECT_FALSE(rack.HasFailures());
}

TEST(BundleRequest, LoadRowsReadsATableOnce)
{
	CBundleWorld world;
	world.AddBlobs(1u, 2u);
	const SRowKey rows[] = {
		SRowKey { TestId(2u), 5u },
		SRowKey { TestId(1u), 1u },
		SRowKey {},
		SRowKey { TestId(2u), 9u }
	};
	CStreamableHandle handle = world.Manager.LoadRows(rows);
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 2u, 1u })) << "the tables, as the rows first name them";
	EXPECT_FALSE(handle.HasFailures());
	EXPECT_EQ(world.ReadsOf(1u), 1u);
	EXPECT_EQ(world.ReadsOf(2u), 1u);
}

// ---------------- ChangeBundles ----------------


namespace
{
// Rifle's UI is 2 and 3, its World 3 and 4, its Extra 5, its Bad 6, whose decode fails.
void AddRifle (CBundleWorld& World)
{
	World.AddBlobs(2u, 5u);
	World.World.AddAsset(TestId(6u), test::STestAssetTypes::BlobIndex, { "fail-decode" });
	World.AddModel(1u, {});
	World.AddWeapon(1u, "Rifle");
	World.SetBundle(1u, "UI", { 2u, 3u });
	World.SetBundle(1u, "World", { 3u, 4u });
	World.SetBundle(1u, "Extra", { 5u });
	World.SetBundle(1u, "Bad", { 6u });
	World.SetBundle(1u, "Empty", {});
}
}


// UI to World: 3, which both have, keeps its slot, its ref and its payload throughout; 2 stays until 4 is there; 4 alone is
// read. The callback registered while it was complete runs in the next Pump, the one registered during the change after it.
TEST(BundleRequest, ASwapKeepsWhatBothHaveAndLetsTheRestGoOnceTheNewPartIsThere)
{
	CBundleWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
	AddRifle(world);
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	ASSERT_TRUE(world.FinishByHand(handle));
	uint32 early = 0u;
	uint32 late = 0u;
	handle.OnComplete([&] (CStreamableHandle&) { ++early; });
	world.World.Pump();
	EXPECT_EQ(early, 1u);
	const HAsset shared = world.SlotOf(3u);
	const void* const payload = assets::detail::GetPayload(shared);

	world.Manager.ChangeBundles(handle, { "World" }, { "ui" });
	EXPECT_TRUE(handle.IsValid());
	EXPECT_FALSE(handle.IsComplete());
	EXPECT_EQ(NumbersOf(handle), Join({ { 1u }, ById({ 3u, 4u }) }));
	handle.OnComplete([&] (CStreamableHandle& Handle)
	{
		++late;
		EXPECT_TRUE(Handle.IsComplete());
		EXPECT_EQ(world.StateOf(4u), EAssetState::Ready);
	});
	for (uint32 frame = 0u; frame < 4u; ++frame)
	{
		world.World.Pump();
		EXPECT_EQ(world.PublicOf(3u), 1u) << "never without a ref";
		EXPECT_EQ(world.PublicOf(2u), 1u) << "until 4 is there";
		EXPECT_EQ(late, 0u);
		EXPECT_LT(handle.GetProgress(), 1.0f);
	}
	FString explained;
	world.World.Get().ExplainResidency(TestId(2u), explained);
	EXPECT_TRUE(explained.Contains("holds it until its new assets have loaded")) << explained.CStr();
	ASSERT_TRUE(world.FinishByHand(handle));
	EXPECT_FALSE(handle.HasFailures());
	EXPECT_EQ(world.PublicOf(2u), 0u);
	EXPECT_EQ(world.PublicOf(4u), 1u);
	world.World.Pump();
	EXPECT_EQ(late, 1u);
	EXPECT_EQ(early, 1u);
	EXPECT_EQ(world.StateOf(2u), EAssetState::Cached);
	EXPECT_EQ(world.SlotOf(3u), shared);
	EXPECT_EQ(assets::detail::GetPayload(shared), payload);
	for (uint32 number = 1u; number <= 4u; ++number)
	{
		EXPECT_EQ(world.ReadsOf(number), 1u) << number;
	}
}

TEST(BundleRequest, AddingLoadsTheNewPartAloneAndRemovingIsDoneAtOnce)
{
	CBundleWorld world;
	AddRifle(world);
	CStreamableHandle handle = world.Manager.LoadPrimary(TestId(1u));
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 1u })) << "no bundle named: the asset alone";
	world.Manager.ChangeBundles(handle, { "UI", "Extra" }, {});
	EXPECT_FALSE(handle.IsComplete());
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_EQ(NumbersOf(handle), Join({ { 1u }, ById({ 2u, 3u }), { 5u } }));
	world.Manager.ChangeBundles(handle, {}, { "UI" });
	EXPECT_TRUE(handle.IsComplete()) << "nothing to load";
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 1u, 5u }));
	EXPECT_EQ(world.PublicOf(2u) + world.PublicOf(3u), 0u);
	EXPECT_EQ(world.ReadsOf(1u), 1u);
}

// Changed back before the new part was there: what was about to leave is a member again, in its slot, read once; the load that
// is not wanted any more stops. The request is complete at once, and its pending callback runs once.
TEST(BundleRequest, AChangeTakenBackBeforeItLoadedKeepsTheOldMembers)
{
	CBundleWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
	AddRifle(world);
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	ASSERT_TRUE(world.FinishByHand(handle));
	const HAsset leaving = world.SlotOf(2u);
	world.Manager.ChangeBundles(handle, { "World" }, { "UI" });
	uint32 runs = 0u;
	handle.OnComplete([&] (CStreamableHandle&) { ++runs; });
	ASSERT_TRUE(world.WaitForReads(1u));
	ASSERT_EQ(world.StateOf(4u), EAssetState::Reading);

	world.Manager.ChangeBundles(handle, { "UI" }, { "World" });
	EXPECT_TRUE(handle.IsComplete());
	EXPECT_EQ(NumbersOf(handle), Join({ { 1u }, ById({ 2u, 3u }) }));
	EXPECT_EQ(world.SlotOf(2u), leaving);
	EXPECT_EQ(world.PublicOf(2u), 1u);
	world.World.Pump();
	EXPECT_EQ(world.StateOf(4u), EAssetState::Registered) << "its load stopped";
	EXPECT_EQ(runs, 1u);
	world.World.Pump();
	EXPECT_EQ(runs, 1u);
	EXPECT_EQ(world.ReadsOf(2u), 1u);
}

// Two changes before anything loaded: the request completes when all of the last target is there, and its callback runs then,
// once. What left in the first change waits for the second's additions too.
TEST(BundleRequest, TwoChangesBeforeItIsCompleteCompleteItOnce)
{
	CBundleWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
	AddRifle(world);
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	ASSERT_TRUE(world.FinishByHand(handle));
	uint32 runs = 0u;
	world.Manager.ChangeBundles(handle, { "World" }, { "UI" });
	handle.OnComplete([&] (CStreamableHandle&) { ++runs; });
	ASSERT_TRUE(world.WaitForReads(1u));
	world.Manager.ChangeBundles(handle, { "Extra" }, {});
	ASSERT_TRUE(world.WaitForReads(2u));
	ASSERT_TRUE(world.World.Fake.CompleteNext());
	ASSERT_TRUE(world.World.Get().PumpUntil(
		[&] { return (world.StateOf(4u) == EAssetState::Ready) != (world.StateOf(5u) == EAssetState::Ready); }, 10.0));
	world.World.Pump();
	EXPECT_FALSE(handle.IsComplete());
	EXPECT_EQ(world.PublicOf(2u), 1u);
	EXPECT_EQ(runs, 0u);
	ASSERT_TRUE(world.FinishByHand(handle));
	EXPECT_EQ(NumbersOf(handle), Join({ { 1u }, ById({ 3u, 4u }), { 5u } }));
	EXPECT_EQ(world.PublicOf(2u), 0u);
	world.World.Pump();
	world.World.Pump();
	EXPECT_EQ(runs, 1u);
}

// World is added, and UI taken away while World still loads: UI's own member stays until World's is there, as in one call that
// does both. That the request read its bundles again in between, for a record that changed, makes no difference.
TEST(BundleRequest, WhatAnEarlierChangeAddedIsWaitedForToo)
{
	for (const bool bReadAgain : { false, true })
	{
		CBundleWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
		AddRifle(world);
		world.AddWeapon(3u, "Scope");
		CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
		ASSERT_TRUE(world.FinishByHand(handle));
		world.Manager.ChangeBundles(handle, { "World" }, {});
		ASSERT_TRUE(world.WaitForReads(1u));
		if (bReadAgain)
		{
			world.World.Catalog.MarkChanged(TestId(3u));
			world.World.Pump();
		}
		ASSERT_EQ(world.StateOf(4u), EAssetState::Reading);
		world.Manager.ChangeBundles(handle, {}, { "UI" });
		for (uint32 frame = 0u; frame < 3u; ++frame)
		{
			EXPECT_EQ(world.PublicOf(2u), 1u) << "4 still loads: " << bReadAgain << " " << frame;
			world.World.Pump();
		}
		EXPECT_FALSE(handle.IsComplete());
		ASSERT_TRUE(world.FinishByHand(handle));
		EXPECT_EQ(NumbersOf(handle), Join({ { 1u }, ById({ 3u, 4u }) }));
		EXPECT_EQ(world.PublicOf(2u), 0u);
		EXPECT_EQ(world.ReadsOf(4u), 1u);
	}
}

// The first of three callbacks adds a bundle: the others wait for the request to be complete again, before the one registered
// meanwhile. A change that leaves the request complete holds nobody up.
TEST(BundleRequest, ACallbackAfterOneThatChangedTheRequestWaitsForTheNewPart)
{
	CBundleWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
	AddRifle(world);
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	ASSERT_TRUE(world.FinishByHand(handle));
	std::vector<uint32> ran;
	const auto later = [&] (uint32 Number)
	{
		return [&, Number] (CStreamableHandle& Handle)
		{
			ran.push_back(Number);
			EXPECT_TRUE(Handle.IsComplete()) << Number;
			EXPECT_EQ(world.StateOf(4u), EAssetState::Ready) << Number;
		};
	};
	handle.OnComplete([&] (CStreamableHandle& Handle)
	{
		ran.push_back(1u);
		world.Manager.ChangeBundles(Handle, { "World" }, {});
		Handle.OnComplete(later(4u));
	});
	handle.OnComplete(later(2u));
	handle.OnComplete(later(3u));
	world.World.Pump();
	world.World.Pump();
	EXPECT_EQ(ran, (std::vector<uint32> { 1u }));
	EXPECT_FALSE(handle.IsComplete());
	ASSERT_TRUE(world.FinishByHand(handle));
	world.World.Pump();
	EXPECT_EQ(ran, (std::vector<uint32> { 1u, 2u, 3u, 4u }));

	handle.OnComplete([&] (CStreamableHandle& Handle)
	{
		ran.push_back(5u);
		world.Manager.ChangeBundles(Handle, {}, { "UI" });
	});
	handle.OnComplete(later(6u));
	world.World.Pump();
	EXPECT_EQ(ran, (std::vector<uint32> { 1u, 2u, 3u, 4u, 5u, 6u }));
}

TEST(BundleRequest, AChangeThatChangesNothingIsNone)
{
	CBundleWorld world;
	AddRifle(world);
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	ASSERT_TRUE(world.Finish(handle));
	world.World.Pump();
	uint32 runs = 0u;
	const auto issued = world.World.Fake.GetIssuedGroupCount();
	const auto explain = [&]
	{
		FString text;
		world.World.Get().ExplainResidency(TestId(2u), text);
		return text;
	};
	const FString explained = explain();   // the request's number and frame are in it
	world.Manager.ChangeBundles(handle, { "ui" }, { "Nothing" });
	EXPECT_TRUE(handle.IsComplete());
	world.Manager.ChangeBundles(handle, { "Empty" }, {});
	EXPECT_TRUE(handle.IsComplete()) << "a bundle without members adds none";
	world.Manager.ChangeBundles(handle, {}, {});
	EXPECT_EQ(explain(), explained) << "it keeps its place in the issue order";
	world.World.Catalog.MarkChanged(TestId(40u));
	world.World.Catalog.MarkChanged(TestId(1u));
	world.World.Pump();
	EXPECT_EQ(NumbersOf(handle), Join({ { 1u }, ById({ 2u, 3u }) }));
	EXPECT_EQ(world.PublicOf(2u), 1u);
	handle.OnComplete([&] (CStreamableHandle&) { ++runs; });
	world.World.Pump();
	EXPECT_EQ(runs, 1u);
	EXPECT_LE(world.World.Fake.GetIssuedGroupCount(), issued + 1u)
		<< "at most the weapon's own reload, which its record's change asks for";
}

// The same for requests that admission holds: neither goes behind the one asked for after it, though the held one of the two
// that names a loaded asset holds no ref on it, and the other names a primary asset nobody has.
TEST(BundleRequest, AChangeThatChangesNothingKeepsAHeldRequestsPlace)
{
	CBundleWorld world(SStreamableWorldDesc { .CpuDataBudgetBytes = 1u });
	AddRifle(world);
	CStreamableHandle loaded = world.World.Get().Request(std::vector<SAssetId64> { TestId(2u) }, ELoadPriority::High);
	ASSERT_TRUE(world.Finish(loaded));
	CStreamableHandle rifle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	CStreamableHandle nobody = world.Manager.LoadPrimary(Weapon("Sword"), { "UI" });
	CStreamableHandle after = world.World.Get().Request(std::vector<SAssetId64> { TestId(5u) });
	ASSERT_EQ(world.World.Get().GetStats().AdmissionWaiting, 3u);
	ASSERT_EQ(world.PublicOf(2u), 1u) << "the held request takes none";
	const std::vector<uint64> places = PlacesOf(world.World.Get());
	ASSERT_EQ(places.size(), 4u);
	world.Manager.ChangeBundles(rifle, { "Empty" }, {});
	world.Manager.ChangeBundles(nobody, { "Empty" }, {});
	EXPECT_EQ(PlacesOf(world.World.Get()), places);

	world.Manager.ChangeBundles(rifle, { "World" }, {});
	EXPECT_NE(PlacesOf(world.World.Get()), places) << "4 is new";
	rifle.SetPriority(ELoadPriority::High);
	nobody.SetPriority(ELoadPriority::High);
	ASSERT_TRUE(world.Finish(rifle));
	ASSERT_TRUE(world.Finish(nobody));
	EXPECT_EQ(NumbersOf(rifle), Join({ { 1u }, ById({ 2u, 3u }), { 4u } }));
	EXPECT_FALSE(rifle.HasFailures());
	EXPECT_TRUE(nobody.HasFailures());
	EXPECT_EQ(world.ReadsOf(2u), 1u);
	after.Cancel();
}

// While a module is replaced only the names change; what they ask for is read once it is back.
TEST(BundleRequest, AChangeWhileAModuleIsReplacedTakesEffectWhenItIsBack)
{
	CBundleWorld world;
	AddRifle(world);
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	ASSERT_TRUE(world.Finish(handle));
	uint32 runs = 0u;
	ReplaceModule(world.World, [&]
	{
		world.Manager.ChangeBundles(handle, { "World" }, { "UI" });
		handle.OnComplete([&] (CStreamableHandle&) { ++runs; });
		EXPECT_FALSE(handle.IsComplete()) << "its new members are not known yet";
		EXPECT_EQ(NumbersOf(handle), Join({ { 1u }, ById({ 2u, 3u }) }));
		EXPECT_EQ(world.StateOf(4u), EAssetState::Registered);
		FString explained;
		world.World.Get().ExplainResidency(TestId(2u), explained);
		EXPECT_TRUE(explained.Contains("a bundle of BundleTest.Weapon:Rifle it no longer asks for"))
			<< explained.CStr();
	});
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_EQ(NumbersOf(handle), Join({ { 1u }, ById({ 3u, 4u }) }));
	world.World.Pump();
	EXPECT_EQ(runs, 1u);
	EXPECT_EQ(world.PublicOf(2u), 0u);
}

// A phase waits for what is requested in it: a request from before it whose bundles change in it is one of these.
TEST(BundleRequest, ALoadingPhaseWaitsForARequestChangedInIt)
{
	CBundleWorld world(SStreamableWorldDesc { .MaxDelayMs = 2.0 });
	AddRifle(world);
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	ASSERT_TRUE(world.Finish(handle));
	SLoadingPhaseScope phase = world.World.Get().BeginLoadingPhase("Equip");
	world.Manager.ChangeBundles(handle, { "World" }, {});
	EXPECT_FALSE(handle.IsComplete());
	EXPECT_TRUE(phase.End(10.0));
	EXPECT_TRUE(handle.IsComplete());
	EXPECT_EQ(world.StateOf(4u), EAssetState::Ready);
}

// Each handle that has no bundles to change: one error that says why, and the handle as it was.
TEST(BundleRequest, AHandleWithoutBundlesOfItsOwnIsRefused)
{
	CBundleWorld world;
	AddRifle(world);
	CStreamableHandle plain = world.World.Get().Request(std::vector<SAssetId64> { TestId(2u) });
	CStreamableHandle query = world.Manager.LoadByQuery(SAssetQuery().OfType("frt.Texture"));
	CStreamableHandle rifle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	CStreamableHandle rows = world.Manager.LoadRows(std::vector<SRowKey> { SRowKey { TestId(3u), 1u } });
	CStreamableHandle released = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	CStreamableHandle cancelled = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	CStreamableHandle empty;
	std::vector<CStreamableHandle> sources;
	sources.push_back(world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" }));
	CStreamableHandle combined = CStreamableHandle::Combine(sources);
	// Of a source that knew its bundles already, a combined handle holds the assets; of one that waits for the scan, its bundles.
	world.World.Catalog.SetInitialScanComplete(false);
	sources[0] = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	CStreamableHandle combinedEarly = CStreamableHandle::Combine(sources);
	world.World.Catalog.SetInitialScanComplete(true);
	released.Release();
	cancelled.Cancel();
	for (const CStreamableHandle* handle : { &plain, &query, &rifle, &rows, &combined, &combinedEarly })
	{
		ASSERT_TRUE(world.Finish(*handle));
	}
	const std::pair<CStreamableHandle*, FStringView> refused[] = {
		{ &plain, "plain assets" },
		{ &query, "a query's request" },
		{ &rows, "plain assets" },
		{ &combined, "plain assets" },
		{ &combinedEarly, "a combined request" },
		{ &released, "empty, released or cancelled" },
		{ &cancelled, "empty, released or cancelled" },
		{ &empty, "empty, released or cancelled" }
	};
	for (const auto& [handle, why] : refused)
	{
		test::CLogCapture capture;
		const std::vector<uint32> numbers = NumbersOf(*handle);
		const bool bValid = handle->IsValid();
		world.Manager.ChangeBundles(*handle, { "World" }, { "UI" });
		EXPECT_EQ(capture.GetEntries().size(), 1u) << why.GetData();
		EXPECT_EQ(CountLines(capture, "ChangeBundles", log::ELevel::Error), 1u);
		EXPECT_EQ(CountLines(capture, why), 1u) << Describe(capture).CStr();
		EXPECT_EQ(NumbersOf(*handle), numbers);
		EXPECT_EQ(handle->IsValid(), bValid);
		EXPECT_EQ(handle->IsComplete(), true);
	}
	EXPECT_EQ(world.StateOf(4u), EAssetState::Registered);
}

// The members about to leave are what keeps their pool over its budget. Were they to wait for the held part, the held part
// would wait for them, for good.
TEST(BundleRequest, ANormalSwapInAPoolItsOldMembersFillGoesThrough)
{
	CFakePool pool;
	CBundleWorld world;
	pool.Attach(world.World, world.World.Types.Blob);
	AddRifle(world);
	world.SetBundle(1u, "World", { 4u });
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	ASSERT_TRUE(world.Finish(handle));
	ASSERT_EQ(pool.Resident, 20u);
	pool.Budget = 15u;
	world.Manager.ChangeBundles(handle, { "World" }, { "UI" });
	EXPECT_FALSE(handle.IsComplete());
	EXPECT_EQ(world.World.Get().GetStats().AdmissionWaiting, 1u);
	EXPECT_EQ(world.PublicOf(2u) + world.PublicOf(3u), 0u);
	const double deadline = platform::TimestampToSeconds(platform::ReadTimestamp()) + 10.0;
	while (!handle.IsComplete() && platform::TimestampToSeconds(platform::ReadTimestamp()) < deadline)
	{
		world.World.Pump();
	}
	EXPECT_TRUE(handle.IsComplete());
	EXPECT_EQ(NumbersOf(handle), (std::vector<uint32> { 1u, 4u }));
	EXPECT_EQ(pool.Resident, 10u);
	EXPECT_EQ(world.World.Get().GetStats().AdmissionWaiting, 0u);
	world.World.Engine().UnregisterPool(pool);
}

TEST(BundleRequest, ANewMemberThatFailsLetsTheOldOnesGo)
{
	CBundleWorld world;
	AddRifle(world);
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_FALSE(handle.HasFailures());
	world.Manager.ChangeBundles(handle, { "Bad" }, { "UI" });
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_TRUE(handle.HasFailures());
	EXPECT_EQ(world.StateOf(6u), EAssetState::Failed);
	EXPECT_EQ(world.PublicOf(2u) + world.PublicOf(3u), 0u);
	world.Manager.ChangeBundles(handle, { "UI" }, { "Bad" });
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_FALSE(handle.HasFailures()) << "it speaks of what it asks for now";
}

// A deterministic wait finalizes what was issued up to the newest place it waits for: a changed request takes a new one, or the
// wait would never see its new members.
TEST(BundleRequest, ADeterministicWaitForAChangedRequestEnds)
{
	for (const bool bWhileLoading : { true, false })
	{
		CBundleWorld world(SStreamableWorldDesc { .MaxDelayMs = 1.0 });
		AddRifle(world);
		world.AddBlobs(20u, 22u);
		world.World.Engine().SetDeterministic(true, 2u);
		CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
		if (!bWhileLoading)
		{
			ASSERT_TRUE(handle.WaitUntilComplete(10.0));
		}
		CStreamableHandle later = world.World.Get().Request(std::vector<SAssetId64> { TestId(20u), TestId(21u) });
		world.Manager.ChangeBundles(handle, { "World", "Extra" }, { "UI" });
		EXPECT_TRUE(handle.WaitUntilComplete(10.0)) << bWhileLoading;
		EXPECT_EQ(NumbersOf(handle), Join({ { 1u }, ById({ 3u, 4u }), { 5u } }));
		EXPECT_TRUE(later.IsComplete()) << "asked for before the change, so issued before it";
	}
}

// The same for a change made while the wait runs, where no wait may be but a request may change: in a type's Finalize, and in a
// registry callback.
TEST(BundleRequest, ADeterministicWaitForARequestThatChangesInsideItEnds)
{
	for (const bool bInFinalize : { true, false })
	{
		CBundleWorld world(SStreamableWorldDesc { .MaxDelayMs = 1.0 });
		AddRifle(world);
		world.AddBlobs(20u, 21u);
		world.World.Engine().SetDeterministic(true, 2u);
		CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
		CStreamableHandle between = world.World.Get().Request(std::vector<SAssetId64> { TestId(20u) });
		uint32 changes = 0u;
		const auto change = [&]
		{
			if (changes++ == 0u)
			{
				world.Manager.ChangeBundles(handle, { "World" }, {});
			}
		};
		if (bInFinalize)
		{
			world.World.Types.Blob.FinalizeHook = [&] (const SFinalizeContext& /*Ctx*/) { change(); };
		}
		else
		{
			world.World.Catalog.OnTick = [&] (EPumpScope /*Scope*/) { change(); };
		}
		EXPECT_TRUE(handle.WaitUntilComplete(10.0)) << bInFinalize;
		world.World.Types.Blob.FinalizeHook = nullptr;
		world.World.Catalog.OnTick = nullptr;
		EXPECT_GE(changes, 1u);
		EXPECT_EQ(NumbersOf(handle), Join({ { 1u }, ById({ 2u, 3u }), { 4u } }));
		EXPECT_EQ(world.StateOf(4u), EAssetState::Ready) << bInFinalize;
		EXPECT_TRUE(between.IsComplete()) << "asked for before the change, so issued before it";
	}
}

// Release drops every ref and pin the request has, a leaving member's too, and the next Pump stops the load nothing holds any
// more, whose own refs go with it; Cancel does all of it at once; the handle's end is a Release.
TEST(BundleRequest, EndingARequestDuringAChangeLetsEverythingGo)
{
	for (uint32 way = 0u; way < 3u; ++way)
	{
		CBundleWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
		AddRifle(world);
		world.AddModel(4u, { 7u });
		world.AddBlobs(7u, 7u);
		CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
		ASSERT_TRUE(world.FinishByHand(handle));
		world.Manager.ChangeBundles(handle, { "World" }, { "UI" });
		ASSERT_TRUE(world.WaitForReads(2u));
		EXPECT_NE(world.CountRefs(), 0u);
		way == 0u ? handle.Release() : way == 1u ? handle.Cancel() : static_cast<void>(handle = CStreamableHandle {});
		for (uint32 number = 1u; number <= 4u; ++number)
		{
			EXPECT_EQ(world.PublicOf(number), 0u) << way << " " << number;
		}
		EXPECT_EQ(world.CountRefs(), way == 1u ? 0u : 1u)
			<< way << ": what is left is the stopped load's own ref on what it needs";
		world.World.Pump();
		EXPECT_EQ(world.CountRefs(), 0u) << way;
		EXPECT_EQ(world.StateOf(4u), EAssetState::Registered);
		EXPECT_EQ(world.StateOf(7u), EAssetState::Registered);
		EXPECT_EQ(world.StateOf(2u), EAssetState::Cached);
		EXPECT_EQ(world.World.Get().GetStats().Requests, 0u);
	}
}

// ---------------- A live request follows its data ----------------

// A member added to the bundle of a primary asset the request reached (nested here), as an editor's save does: it loads, the
// one taken out leaves, and the handle is as it was. A change of any other record is no concern of the request.
TEST(BundleRequest, ARecordsNewMembersReachALiveRequest)
{
	CBundleWorld world;
	world.AddBlobs(8u, 12u);
	world.AddWeapon(1u, "Rifle");
	world.AddWeapon(7u, "Owner");
	world.SetBundle(1u, "World", { 7u, 10u });
	world.SetBundle(7u, "World", { 8u, 11u });
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "World" });
	ASSERT_TRUE(world.Finish(handle));
	const HAsset kept = world.SlotOf(11u);
	world.World.Pump();
	uint32 runs = 0u;

	world.SetBundle(7u, "World", { 11u, 9u });
	world.World.Pump();
	EXPECT_TRUE(handle.IsComplete()) << "nobody said that the record changed";
	world.World.Catalog.MarkChanged(TestId(7u));
	world.World.Pump();
	handle.OnComplete([&] (CStreamableHandle&) { ++runs; });
	ASSERT_TRUE(world.Finish(handle));
	EXPECT_EQ(NumbersOf(handle), Join({ { 1u }, ById({ 7u, 10u }), ById({ 9u, 11u }) }));
	EXPECT_EQ(world.SlotOf(11u), kept);
	EXPECT_EQ(world.PublicOf(8u), 0u);
	EXPECT_EQ(world.PublicOf(9u), 1u);
	world.World.Pump();
	EXPECT_EQ(runs, 1u);
}

// A module comes back with a type whose bundle has another name: no record changed, and every live request reads its bundles
// again.
TEST(BundleRequest, ABundleRenamedInTheTypeReachesALiveRequest)
{
	CBundleWorld world;
	AddRifle(world);
	CStreamableHandle old = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	CStreamableHandle renamed = world.Manager.LoadPrimary(Weapon("Rifle"), { "HUD" });
	ASSERT_TRUE(world.Finish(old));
	ASSERT_TRUE(world.Finish(renamed));
	EXPECT_EQ(NumbersOf(renamed), (std::vector<uint32> { 1u }));
	ReplaceModule(world.World, [&]
	{
		world.World.Catalog.RemoveBundle(TestId(1u), "UI");
		world.SetBundle(1u, "HUD", { 2u, 5u });
	});
	world.World.Pump();
	ASSERT_TRUE(world.Finish(old));
	ASSERT_TRUE(world.Finish(renamed));
	EXPECT_EQ(NumbersOf(old), (std::vector<uint32> { 1u }));
	EXPECT_EQ(NumbersOf(renamed), Join({ { 1u }, ById({ 2u, 5u }) }));
	EXPECT_EQ(world.PublicOf(3u), 0u);
	EXPECT_EQ(world.ReadsOf(2u), 1u);
}

// A set's request follows too, and what it holds is the set's: a new member lists the set, one that left lists it only while
// something else of the set holds it.
TEST(BundleRequest, ALoadSetHoldsWhatItsRequestBecomes)
{
	CBundleWorld world;
	AddRifle(world);
	CLoadSet set("Equipment");
	set.Add(world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" }));
	set.Preload(std::vector<SAssetId64> { TestId(3u) });
	ASSERT_TRUE(set.WaitUntilComplete(10.0));
	const uint64 before = set.GetResidentBytes();
	EXPECT_EQ(world.World.Table.GetSets(world.SlotOf(2u)).size(), 1u);
	world.SetBundle(1u, "UI", { 4u, 5u });
	world.World.Catalog.MarkChanged(TestId(1u));
	world.World.Pump();
	ASSERT_TRUE(set.WaitUntilComplete(10.0));
	EXPECT_EQ(world.World.Table.GetSets(world.SlotOf(4u)).size(), 1u);
	EXPECT_EQ(world.World.Table.GetSets(world.SlotOf(5u)).size(), 1u);
	EXPECT_TRUE(world.World.Table.GetSets(world.SlotOf(2u)).empty()) << "nothing of the set holds it";
	EXPECT_EQ(world.World.Table.GetSets(world.SlotOf(3u)).size(), 1u) << "its other request does";
	EXPECT_GT(set.GetResidentBytes(), before);
	set.Clear();
	EXPECT_EQ(world.CountRefs(), 0u);
}

// ---------------- Combine ----------------

// A transient has no id a lookup finds: a combined handle that looked its entries up again would hold nothing of it.
TEST(BundleRequest, CombineHoldsATransientsSlot)
{
	CBundleWorld world;
	world.AddBlobs(1u, 1u);
	SAssetHeapBlock bytes = world.World.Heap.Allocate(4u, 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
	std::memcpy(bytes.GetData(), "made", 4u);
	std::vector<CStreamableHandle> sources;
	sources.push_back(world.World.Engine().RegisterTransient(
		SDerivedIdentity { "Test.Transient", 1u }, test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId,
		std::span<const SAssetHeapBlock>(&bytes, 1u), {}, ETransientPublish::Now));
	sources.push_back(world.World.Get().Request(std::vector<SAssetId64> { TestId(1u) }));
	const HAsset transient = sources[0].GetSlot(0u);
	ASSERT_TRUE(transient.IsValid());
	test::CLogCapture capture;
	CStreamableHandle both = CStreamableHandle::Combine(sources);
	ASSERT_TRUE(world.Finish(both));
	EXPECT_FALSE(both.HasFailures());
	ASSERT_EQ(both.GetNum(), 2u);
	EXPECT_EQ(both.GetSlot(0u), transient);
	EXPECT_EQ(both.GetSlot(1u), world.SlotOf(1u));
	sources.clear();
	world.World.Pump();
	EXPECT_EQ(world.World.StateOf(transient), EAssetState::Ready) << "held by the combined handle";
	EXPECT_EQ(world.World.TextOf(transient), "made");
	EXPECT_TRUE(capture.GetEntries().empty()) << Describe(capture).CStr();
	both.Release();
	world.World.Pump();
	EXPECT_FALSE(world.World.Table.IsLive(transient));
}

// Sources the scan still keeps: the combined handle asks for what they ask for, each part at its source's place, and ends with
// the scan as they do.
TEST(BundleRequest, CombineTakesOverWhatItsSourcesStillWaitFor)
{
	CBundleWorld world;
	world.AddBlobs(20u, 21u);
	CStreamableHandle done = world.World.Get().Request(std::vector<SAssetId64> { TestId(20u) });
	ASSERT_TRUE(world.Finish(done));
	world.World.Catalog.SetInitialScanComplete(false);
	world.AddWeapon(1u, "Rifle");
	std::vector<CStreamableHandle> sources;
	sources.push_back(std::move(done));
	sources.push_back(world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" }));
	sources.push_back(world.World.Get().Request(std::vector<SAssetId64> { TestId(22u), TestId(21u) }));   // 22 is not known yet
	CStreamableHandle all = CStreamableHandle::Combine(sources);
	EXPECT_FALSE(all.IsComplete());
	EXPECT_EQ(all.GetNum(), 4u);
	const std::vector<CStreamableHandle> kept = std::move(sources);
	world.World.Pump();
	EXPECT_FALSE(all.IsComplete());
	world.AddBlobs(2u, 3u);
	world.AddBlobs(22u, 22u);
	world.SetBundle(1u, "UI", { 2u, 3u });
	world.World.Catalog.SetInitialScanComplete(true);
	world.World.Pump();
	ASSERT_TRUE(world.Finish(all));
	EXPECT_FALSE(all.HasFailures());
	EXPECT_EQ(NumbersOf(all), Join({ { 20u, 1u }, ById({ 2u, 3u }), { 22u, 21u } }));
	for (const uint32 number : { 1u, 2u, 3u, 20u, 21u, 22u })
	{
		EXPECT_EQ(world.ReadsOf(number), 1u) << number;
		EXPECT_EQ(world.PublicOf(number), 2u) << number;
	}
}

// The combined handle alone keeps a closure that still loads.
TEST(BundleRequest, CombinePinsWhatItsSourcesStillLoad)
{
	CBundleWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
	world.AddBlobs(3u, 4u);
	world.AddModel(2u, { 3u, 4u });
	world.AddWeapon(1u, "Rifle");
	world.SetBundle(1u, "World", { 2u });
	std::vector<CStreamableHandle> sources;
	sources.push_back(world.Manager.LoadPrimary(Weapon("Rifle"), { "World" }));
	ASSERT_TRUE(world.WaitForReads(4u));
	CStreamableHandle all = CStreamableHandle::Combine(sources);
	EXPECT_FALSE(all.IsComplete());
	sources[0].Cancel();
	world.World.Pump();
	for (uint32 number = 1u; number <= 4u; ++number)
	{
		EXPECT_EQ(world.StateOf(number), EAssetState::Reading) << number;
		EXPECT_EQ(world.World.CountOf(world.SlotOf(number), ESlotCount::InFlight), 1u)
			<< number << ": pinned, as a closure is while it loads";
	}
	ASSERT_TRUE(world.FinishByHand(all));
	EXPECT_FALSE(all.HasFailures());
	EXPECT_EQ(NumbersOf(all), (std::vector<uint32> { 1u, 2u }));
	for (uint32 number = 1u; number <= 4u; ++number)
	{
		EXPECT_EQ(world.ReadsOf(number), 1u) << number;
	}
	all.Release();
	world.World.Pump();
	for (uint32 number = 1u; number <= 4u; ++number)
	{
		EXPECT_EQ(world.World.CountOf(world.SlotOf(number), ESlotCount::InFlight), 0u) << number;
	}
}

TEST(BundleRequest, CombineKeepsWhatASourceLetsGoOfLater)
{
	CBundleWorld world;
	AddRifle(world);
	std::vector<CStreamableHandle> sources;
	sources.push_back(world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" }));
	ASSERT_TRUE(world.Finish(sources[0]));
	CStreamableHandle all = CStreamableHandle::Combine(sources);
	EXPECT_TRUE(all.IsComplete());
	world.Manager.ChangeBundles(sources[0], { "World" }, { "UI" });
	world.SetBundle(1u, "UI", { 5u });
	world.World.Catalog.MarkChanged(TestId(1u));
	world.World.Pump();
	ASSERT_TRUE(world.Finish(sources[0]));
	EXPECT_EQ(NumbersOf(all), Join({ { 1u }, ById({ 2u, 3u }) }));
	EXPECT_EQ(world.PublicOf(2u), 1u);
	EXPECT_TRUE(all.IsComplete());
}

// An id nothing knows fails in its entry's place in the issue order, not ahead of the loads the request asks for before it.
TEST(BundleRequest, AnUnknownIdFailsAfterTheLoadsAskedForBeforeIt)
{
	CBundleWorld world;
	world.AddBlobs(1u, 3u);
	world.World.Engine().SetDeterministic(true, 0u);
	CStreamableHandle handle =
		world.World.Get().Request(std::vector<SAssetId64> { TestId(1u), TestId(2u), TestId(99u), TestId(3u) });
	std::vector<uint32> order;
	for (uint32 frame = 0u; frame < 5u; ++frame)
	{
		world.World.Pump();
		for (const SStreamableChange& change : world.World.Get().GetChanges())
		{
			order.push_back(NumberOf(change.Id));
		}
	}
	EXPECT_TRUE(handle.IsComplete());
	EXPECT_EQ(order, (std::vector<uint32> { 1u, 2u, 99u, 3u }));
}

// The unknown id is what the first asset needs, and is asked for by itself after it: it keeps the place the first asset's walk
// gave it, before its owner. Behind it, neither could be finalized in issue order, ever.
TEST(BundleRequest, AnUnknownDependencyAskedForAgainStaysAheadOfItsOwner)
{
	for (const bool bFirstToo : { false, true })
	{
		CBundleWorld world;
		world.AddModel(4u, { 99u });
		world.World.Engine().SetDeterministic(true, 0u);
		std::vector<SAssetId64> ids { TestId(4u), TestId(99u) };
		if (bFirstToo)
		{
			ids.insert(ids.begin(), TestId(99u));
		}
		CStreamableHandle handle = world.World.Get().Request(ids);
		CStreamableHandle later = world.World.Get().Request(std::vector<SAssetId64> { TestId(4u) });
		std::vector<uint32> order;
		for (uint32 frame = 0u; frame < 5u; ++frame)
		{
			world.World.Pump();
			for (const SStreamableChange& change : world.World.Get().GetChanges())
			{
				order.push_back(NumberOf(change.Id));
			}
		}
		EXPECT_TRUE(handle.IsComplete()) << bFirstToo;
		EXPECT_TRUE(later.IsComplete()) << bFirstToo;
		EXPECT_EQ(order, (std::vector<uint32> { 99u, 4u })) << bFirstToo;
		EXPECT_EQ(world.StateOf(4u), EAssetState::Ready);
	}
}

// Admission holds the first request, so a later, urgent one is the first to load what both ask for. A wait for the first one
// takes that to the first one's place, whatever the catalog says of the asset by then: a deterministic wait finalizes nothing
// asked for later.
TEST(BundleRequest, AWaitForAHeldRequestTakesWhatALaterOneLoadsToItsPlace)
{
	enum class EAsset : uint8
	{
		UnknownName,   // no primary asset is called that
		UnknownId,
		Reserved,   // known only while a later request, held too, reserved its slot
		Loading,    // known only until the later one loaded it, with what it needs
	};
	for (const EAsset asset : { EAsset::UnknownName, EAsset::UnknownId, EAsset::Reserved, EAsset::Loading })
	{
		SCOPED_TRACE(static_cast<uint32>(asset));
		CBundleWorld world(SStreamableWorldDesc { .CpuDataBudgetBytes = 1u });
		world.AddBlobs(1u, 1u);
		world.World.Engine().SetDeterministic(true, 2u);
		CStreamableHandle full = world.World.Get().Request(std::vector<SAssetId64> { TestId(1u) }, ELoadPriority::High);
		ASSERT_TRUE(world.Finish(full));

		const auto ask = [&] (ELoadPriority Priority)
		{
			return asset == EAsset::UnknownName
				? world.Manager.LoadPrimary(Weapon("Sword"), { "UI" }, Priority)
				: world.World.Get().Request(std::vector<SAssetId64> { TestId(4u) }, Priority);
		};
		CStreamableHandle first = ask(ELoadPriority::Normal);
		CStreamableHandle later;
		if (asset == EAsset::Reserved)
		{
			world.AddBlobs(4u, 4u);
			later = ask(ELoadPriority::Normal);
			ASSERT_EQ(world.World.Get().GetStats().AdmissionWaiting, 2u);
			ASSERT_TRUE(world.World.Table.IsLive(world.SlotOf(4u)));
		}
		else
		{
			if (asset == EAsset::Loading)
			{
				world.AddBlobs(5u, 5u);
				world.AddModel(4u, { 5u });
			}
			later = ask(ELoadPriority::High);
			ASSERT_EQ(world.World.Get().GetStats().AdmissionWaiting, 1u);
			ASSERT_FALSE(later.IsComplete());
		}
		world.World.Catalog.Remove(TestId(4u));
		std::vector<uint32> finalized;
		world.World.Types.Model.FinalizeHook = [&] (const SFinalizeContext& Ctx)
		{
			finalized.push_back(NumberOf(Ctx.Id));
		};
		world.World.Types.Blob.FinalizeHook = world.World.Types.Model.FinalizeHook;

		EXPECT_TRUE(first.WaitUntilComplete(10.0));
		world.World.Types.Model.FinalizeHook = nullptr;
		world.World.Types.Blob.FinalizeHook = nullptr;
		EXPECT_EQ(first.HasFailures(), asset != EAsset::Loading);
		EXPECT_EQ(finalized, asset == EAsset::Loading ? std::vector<uint32>({ 5u, 4u }) : std::vector<uint32>())
			<< "what it needs, then itself";
		later.Cancel();
	}
}

// ---------------- Loads that start again ----------------


namespace
{
uint8 GModuleBytes[16];   // a module's image: a type is the module's because it was registered from it
}


// What a module's release unloaded loads again when the module is back. The requests that wait for it were made before that: one
// combined while the module was away, one that was loading when it went, and one whose bundles changed meanwhile to ones that
// add nothing. A deterministic wait finalizes only what was asked for up to its request, so the assets, with what they need,
// load in that request's place.
TEST(BundleRequest, ADeterministicWaitEndsForWhatLoadsAgainOnceAModuleIsBack)
{
	enum class ERequest : uint8
	{
		Combined,
		Loading,
		Changed
	};
	for (const ERequest which : { ERequest::Combined, ERequest::Loading, ERequest::Changed })
	{
		SCOPED_TRACE(static_cast<uint32>(which));
		test::CTestAssetType gadget { test::CTestAssetType::EKind::Model, "BundleTest.Gadget" };
		const platform::SModuleImage image { GModuleBytes, GModuleBytes + sizeof(GModuleBytes) };
		CBundleWorld world;
		const EAssetTypeIndex type = world.World.Types.Registry.RegisterModuleType(
			gadget.GetInfoRef(), reflect::SRegisterContext { image, platform::SCodeStamp {}, "BundleTest" });
		ASSERT_NE(type, EAssetTypeIndex::Invalid);
		world.World.AddAsset(TestId(2u), type, { "a part" });
		world.World.AddAsset(TestId(1u), type, { FString::Format("a gadget hard {}", TestGuid(2u).ToString()) });
		world.World.Catalog.AddHardDependency(TestId(1u), TestId(2u));
		world.AddWeapon(1u, "Gadget");
		world.SetBundle(1u, "Empty", {});
		world.AddBlobs(3u, 3u);
		world.World.Engine().SetDeterministic(true, 2u);
		CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Gadget"), {});
		if (which != ERequest::Loading)
		{
			ASSERT_TRUE(handle.WaitUntilComplete(10.0));
		}
		CStreamableHandle combined;
		ReplaceModule(world.World, [&]
		{
			ASSERT_EQ(world.StateOf(1u), EAssetState::Unbound);
			if (which == ERequest::Combined)
			{
				combined = CStreamableHandle::Combine(std::span<CStreamableHandle>(&handle, 1u));
			}
			else if (which == ERequest::Changed)
			{
				world.Manager.ChangeBundles(handle, { "Empty" }, {});
			}
		}, image);
		CStreamableHandle later = world.World.Get().Request(std::vector<SAssetId64> { TestId(3u) });
		CStreamableHandle& waited = which == ERequest::Combined ? combined : handle;
		ASSERT_FALSE(waited.IsComplete());
		EXPECT_TRUE(waited.WaitUntilComplete(10.0));
		EXPECT_FALSE(waited.HasFailures());
		EXPECT_FALSE(later.IsComplete()) << "asked for after it, so not this wait's";
		EXPECT_EQ(world.StateOf(2u), EAssetState::Ready);
		EXPECT_EQ(world.StateOf(1u), EAssetState::Ready);
		if (world.StateOf(1u) != EAssetState::Ready)
		{
			continue;
		}
		EXPECT_TRUE(static_cast<const test::STestModel*>(assets::detail::GetPayload(waited.GetSlot(0u)))->bDepsSettled)
			<< "what it needs came first";
	}
}

// The same for an asset that had failed: a request holds it beside one that still loads, and it loads again before the wait,
// because its asset changed or because a later request asks for it once it can be built.
TEST(BundleRequest, ADeterministicWaitEndsForAFailedAssetThatLoadsAgain)
{
	for (const bool bChanged : { true, false })
	{
		CBundleWorld world(SStreamableWorldDesc { .bProvider = true });
		world.AddBlobs(1u, 2u);
		world.World.Provider.SetFailed(TestId(1u), "the test builder refuses it");
		world.World.Engine().SetDeterministic(true, 2u);
		CStreamableHandle failed =
			world.World.Get().Request(std::vector<SAssetId64> { TestId(1u) }, ELoadPriority::High);
		ASSERT_TRUE(world.Finish(failed));
		ASSERT_EQ(world.StateOf(1u), EAssetState::Failed);
		CStreamableHandle both =
			world.World.Get().Request(std::vector<SAssetId64> { TestId(2u), TestId(1u) }, ELoadPriority::High);
		world.World.Provider.SetReady(TestId(1u));
		CStreamableHandle again;
		if (bChanged)
		{
			world.World.Catalog.MarkChanged(TestId(1u));
			world.World.Pump();
		}
		else
		{
			again = world.World.Get().Request(std::vector<SAssetId64> { TestId(1u) }, ELoadPriority::High);
		}
		ASSERT_FALSE(both.IsComplete()) << bChanged;
		ASSERT_NE(world.StateOf(1u), EAssetState::Failed) << bChanged;
		EXPECT_TRUE(both.WaitUntilComplete(10.0)) << bChanged;
		EXPECT_FALSE(both.HasFailures()) << bChanged;
		EXPECT_EQ(world.StateOf(1u), EAssetState::Ready) << bChanged;
		EXPECT_EQ(world.StateOf(2u), EAssetState::Ready) << bChanged;
	}
}

// ---------------- Synchronous loads ----------------

// A wait on something unfinished, outside a loading phase: one synchronous load, reported where the request was made. A wait
// that finds it finished is none, nor is one in a phase, nor the end of one.
TEST(BundleRequest, AWaitOnAnUnfinishedRequestIsOneSynchronousLoad)
{
	CBundleWorld world(SStreamableWorldDesc { .MaxDelayMs = 1.0 });
	world.AddBlobs(2u, 12u);
	world.AddWeapon(1u, "Rifle");
	world.SetBundle(1u, "UI", { 2u });
	const auto loads = [&] { return world.World.Get().GetStats().SyncLoadsInGameplay; };
	test::CLogCapture capture;
	const uint32 line = std::source_location::current().line() + 1u;
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	EXPECT_TRUE(handle.WaitUntilComplete(10.0));
	EXPECT_EQ(loads(), 1u);
	EXPECT_EQ(CountLines(capture, FString::Format("BundleRequestTest.cpp:{}", line), log::ELevel::Warning), 1u)
		<< Describe(capture).CStr();
	EXPECT_EQ(CountLines(capture, "LOAD002"), 1u);
	EXPECT_TRUE(handle.WaitUntilComplete(10.0));
	EXPECT_EQ(loads(), 1u) << "nothing to wait for";

	CLoadSet set("Level");
	set.Preload(std::vector<SAssetId64> { TestId(3u), TestId(4u) });
	set.Preload(std::vector<SAssetId64> { TestId(5u) });
	EXPECT_TRUE(set.WaitUntilComplete(10.0));
	EXPECT_EQ(loads(), 2u) << "one, however many requests";
	EXPECT_EQ(CountLines(capture, "(load set Level)", log::ELevel::Warning), 1u) << Describe(capture).CStr();
	EXPECT_TRUE(set.WaitUntilComplete(10.0));
	EXPECT_EQ(loads(), 2u);

	{
		SLoadingPhaseScope phase = world.World.Get().BeginLoadingPhase("Level");
		CStreamableHandle inside = world.World.Get().Request(std::vector<SAssetId64> { TestId(6u) });
		EXPECT_TRUE(inside.WaitUntilComplete(10.0));
		CStreamableHandle atEnd = world.World.Get().Request(std::vector<SAssetId64> { TestId(7u) });
		EXPECT_TRUE(phase.End(10.0));
		EXPECT_TRUE(atEnd.IsComplete());
	}
	{
		SLoadingPhaseScope unused = world.World.Get().BeginLoadingPhase("Nothing");
	}
	EXPECT_EQ(loads(), 2u);
	const SLoadingPhaseTotals totals = world.World.Engine().GetLoadingPhaseTotals();
	EXPECT_EQ(totals.Count, 1u) << "the one that held a request";
	EXPECT_EQ(totals.Names, (std::vector<FString> { "Level" }));
	EXPECT_GT(totals.Seconds, 0.0);

	world.World.Engine().SetSyncLoadPolicy(ESyncLoadPolicy::Fail);
	CStreamableHandle refused = world.World.Get().Request(std::vector<SAssetId64> { TestId(8u) });
	EXPECT_TRUE(refused.WaitUntilComplete(10.0)) << "an error, and it loads all the same";
	EXPECT_EQ(world.StateOf(8u), EAssetState::Ready);
	EXPECT_EQ(CountLines(capture, "LOAD002", log::ELevel::Error), 1u);
	EXPECT_EQ(loads(), 3u);
}

// LoadNow counts itself, once, whichever way it names its asset, and says where it was called.
TEST(BundleRequest, OneLoadNowIsOneSynchronousLoad)
{
	CBundleWorld world;
	world.AddBlobs(1u, 2u);
	world.AddWeapon(3u, "Rifle");
	world.World.Catalog.Add(
		TestId(2u), test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId, "/Project/Data/B.bin");
	const auto loads = [&] { return world.World.Get().GetStats().SyncLoadsInGameplay; };
	constexpr SAssetRefConst byGuid = FRT_ASSET("a56c0000010000000000000000000001", "/Project/Test/hint");   // TestGuid(1)
	constexpr SAssetRefConst byPath = FRT_ASSET("/Project/Data/B.bin");
	test::CLogCapture capture;
	EXPECT_EQ(world.World.StateOf(world.Manager.LoadNowSlot(byGuid)), EAssetState::Ready);
	EXPECT_EQ(loads(), 1u);
	EXPECT_EQ(world.World.StateOf(world.Manager.LoadNowSlot(byPath)), EAssetState::Ready);
	EXPECT_EQ(loads(), 2u);
	EXPECT_EQ(world.World.StateOf(world.Manager.LoadNowSlot("BundleTest.Weapon:Rifle")), EAssetState::Ready);
	EXPECT_EQ(loads(), 3u);
	EXPECT_EQ(world.World.Get().GetStats().LoadNowTotal, 3u);
	EXPECT_EQ(CountLines(capture, "LOAD002"), 3u) << Describe(capture).CStr();
	EXPECT_EQ(CountLines(capture, "BundleRequestTest.cpp:"), 3u);
}

// ---------------- What the diagnostics say ----------------

TEST(BundleRequest, TheDiagnosticsNameTheBundleAndThePrimaryAssetARequestHoldsAnAssetFor)
{
	CBundleWorld world;
	AddRifle(world);
	CStreamableHandle handle = world.Manager.LoadPrimary(Weapon("Rifle"), { "UI" });
	CStreamableHandle plain = world.World.Get().Request(std::vector<SAssetId64> { TestId(2u) });
	ASSERT_TRUE(world.Finish(handle));
	ASSERT_TRUE(world.Finish(plain));
	FString member;
	world.World.Get().ExplainResidency(TestId(2u), member);
	EXPECT_TRUE(member.Contains("holds it as bundle UI of BundleTest.Weapon:Rifle")) << member.CStr();
	FString root;
	world.World.Get().ExplainResidency(TestId(1u), root);
	EXPECT_TRUE(root.Contains("holds it as the primary asset BundleTest.Weapon:Rifle")) << root.CStr();
	FString dump;
	world.World.Get().DumpLoaded(dump);
	uint32 named = 0u;
	for (uint32 at = dump.Find("as bundle UI of BundleTest.Weapon:Rifle"); at != FStringView::NotFound;
		at = dump.Find("as bundle UI of BundleTest.Weapon:Rifle", at + 1u))
	{
		++named;
	}
	EXPECT_EQ(named, 2u) << dump.CStr();
	EXPECT_TRUE(dump.Contains("as the primary asset BundleTest.Weapon:Rifle")) << dump.CStr();
}
