// CLoadSet::Transition (Assets/Manager/LoadSet.h; AssetManager-Design §10.5; GEA's Table 7.2) over the fake catalog and I/O
// backend. Invariants, for X = {A, B, C} replaced by Y = {B, C, D, E}:
// - B and C stay where they are, read once: the same slots, payloads and content versions; A has left its pool when the call
//   returns, whatever the soft cache's minimum age says.
// - At every charge of a pool - CpuData, and a GPU-like one - what sets and handles refer to is at most the larger of the two
//   sets, and what is resident at most the larger of these and the budget. Two sets in the increment-new, decrement-old order
//   (LoadSetTest.cpp) hold both at their peak.
// - What the two sets share is found through their closures and their bundles too, and while it still loads.
// - It lets go of Old's assets and nobody else's: what something else holds stays, and so does another user's zero until the
//   next Pump. A failure in the new set does not bring the old one back.
// - It is refused (an assert) where nothing may unload: inside a Finalize, a wait, a module barrier.
#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <vector>

#include "Asserts.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Log/LogCapture.h"

#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Platform/ModuleRelease.h"

using namespace frt;
using namespace frt::assets;
using test::CFakeIoBackend;
using test::CStreamableTestWorld;
using test::SStreamableWorldDesc;
using test::TestGuid;
using test::TestId;


namespace
{
std::vector<SAssetId64> Ids (std::initializer_list<uint32> Numbers)
{
	std::vector<SAssetId64> ids;
	for (const uint32 number : Numbers)
	{
		ids.push_back(TestId(number));
	}
	return ids;
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Needle)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Needle) ? 1u : 0u;
	}
	return count;
}


// A pool of the blobs' own, as a GPU pool is: it charges each its size (Sizes, by id) from Finalize to Unload.
class CGpuLikePool final : public IResidencyPool
{
public:
	[[nodiscard]] virtual FStringLiteral GetName () const override { return "Test.Gpu"; }
	[[nodiscard]] virtual uint64 GetBudgetBytes () const override { return Budget; }
	[[nodiscard]] virtual uint64 GetResidentBytes () const override { return Resident; }
	virtual void TickCpu (const SResidencyContext& /*Context*/) override {}
	virtual uint64 Trim (uint64 /*BytesToFree*/, ETrimReason /*Reason*/) override { return 0u; }
	[[nodiscard]] virtual bool IsIdle () const override { return true; }

	uint64 Budget = ~0ull;
	uint64 Resident = 0u;
	std::map<uint32, std::pair<HAsset, uint64>> Charges;   // by slot index
};


class CTransitionWorld
{
public:
	explicit CTransitionWorld (const SStreamableWorldDesc& Desc = {})
		: World(Desc)
		, Manager(SAssetManagerDesc { .Catalog = &World.Catalog, .Streamable = &World.Get() })
	{
		World.Fake.SetFaultHook([this] (const CFakeIoBackend::SReadInfo& Read)
		{
			++Reads[FString(Read.Path)];
			return CFakeIoBackend::SReadFault {};
		});
	}

	~CTransitionWorld () { World.ShutDown(); }

	void AddBlob (uint32 Number, uint32 Bytes = 10u)
	{
		FString text = FString::Format("{} ", Number);
		while (text.Len() < Bytes)
		{
			text += '.';
		}
		World.AddAsset(TestId(Number), test::STestAssetTypes::BlobIndex, { text });
		Sizes[TestId(Number).Value] = Bytes;
	}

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

	// Samples, at every charge, what is resident and what of it something refers to: the state each earlier charge left. With
	// Gpu, the blobs are that pool's; else the figures are CpuData's.
	void Watch (CGpuLikePool* Gpu)
	{
		World.Types.Blob.FinalizeHook = [this, Gpu] (const SFinalizeContext& Ctx)
		{
			Sample(Gpu);
			if (Gpu != nullptr)
			{
				Gpu->Charges[Ctx.Owner.Index] = { Ctx.Owner, Sizes[Ctx.Id.Value] };
				Gpu->Resident += Sizes[Ctx.Id.Value];
			}
		};
		if (Gpu != nullptr)
		{
			World.Types.Blob.Pool = Gpu;
			World.Types.Blob.UnloadHook = [Gpu] (const SUnloadContext& Ctx)
			{
				if (const auto it = Gpu->Charges.find(Ctx.Owner.Index); it != Gpu->Charges.end() && !Ctx.bSwapped)
				{
					Gpu->Resident -= it->second.second;
					Gpu->Charges.erase(it);
				}
			};
			World.Engine().RegisterPool(*Gpu);
		}
	}

	void Sample (const CGpuLikePool* Gpu)
	{
		uint64 resident = 0u;
		uint64 referenced = 0u;
		World.Table.ForEachLive([&] (HAsset Slot)
		{
			uint64 bytes = 0u;
			if (Gpu == nullptr)
			{
				bytes = World.Table.GetResidentBytes(Slot, CpuDataPoolColumn);
			}
			else if (const auto it = Gpu->Charges.find(Slot.Index);
				it != Gpu->Charges.end() && it->second.first == Slot)
			{
				bytes = it->second.second;
			}
			resident += bytes;
			const bool bReferred = World.CountOf(Slot, ESlotCount::Public) + World.CountOf(Slot, ESlotCount::Private)
					+ World.CountOf(Slot, ESlotCount::InFlight)
				!= 0u;
			referenced += bReferred ? bytes : 0u;
		});
		PeakResident = std::max(PeakResident, resident);
		PeakReferenced = std::max(PeakReferenced, referenced);
		++Samples;
	}

	[[nodiscard]] HAsset SlotOf (uint32 Number) const { return World.Table.Find(TestId(Number)); }

	// Registered: no slot at all.
	[[nodiscard]] EAssetState StateOf (uint32 Number) const
	{
		const HAsset slot = SlotOf(Number);
		return World.Table.IsLive(slot) ? World.StateOf(slot) : EAssetState::Registered;
	}

	[[nodiscard]] uint32 ReadsOf (uint32 Number) { return Reads[World.FileOf(TestId(Number))]; }

	[[nodiscard]] bool Finish (const CLoadSet& Set)
	{
		return World.Get().PumpUntil([&]
		{
			World.Fake.CompleteAll();   // a ManualStep fake's; no more than a push for a Scheduled one
			return Set.IsComplete();
		}, 10.0);
	}

	CStreamableTestWorld World;
	CAssetManager Manager;
	std::map<FString, uint32> Reads;
	std::map<uint64, uint64> Sizes;
	uint64 PeakResident = 0u;
	uint64 PeakReferenced = 0u;
	uint32 Samples = 0u;
};


constexpr uint32 AssetA = 1u;
constexpr uint32 AssetB = 2u;
constexpr uint32 AssetC = 3u;
constexpr uint32 AssetD = 4u;
constexpr uint32 AssetE = 5u;
constexpr uint64 BytesOfX = 6000u;   // A 4000, B 1000, C 1000
constexpr uint64 BytesOfY = 5900u;   // B, C, D 2500, E 1400

void AddTable72 (CTransitionWorld& World)
{
	World.AddBlob(AssetA, 4000u);
	World.AddBlob(AssetB, 1000u);
	World.AddBlob(AssetC, 1000u);
	World.AddBlob(AssetD, 2500u);
	World.AddBlob(AssetE, 1400u);
}
}


// ---------------- GEA's Table 7.2 ----------------

TEST(LoadSetTransition, TheSharedAssetsStayAndNoChargeExceedsTheLargerSet)
{
	for (const bool bGpu : { false, true })
	{
		CGpuLikePool gpu;
		gpu.Budget = BytesOfX;
		SStreamableWorldDesc desc;
		desc.CpuDataBudgetBytes = bGpu ? 512ull * 1024u * 1024u : BytesOfX;
		CTransitionWorld world(desc);
		AddTable72(world);
		world.Watch(bGpu ? &gpu : nullptr);
		{
			CLoadSet x("World:X");
			CLoadSet y("World:Y");
			x.Preload(Ids({ AssetA, AssetB, AssetC }));
			ASSERT_TRUE(world.Finish(x));
			world.World.Pump();
			world.Sample(bGpu ? &gpu : nullptr);
			ASSERT_EQ(world.PeakReferenced, BytesOfX);
			const HAsset b = world.SlotOf(AssetB);
			const HAsset c = world.SlotOf(AssetC);
			const void* const payloads[] = { assets::detail::GetPayload(b), assets::detail::GetPayload(c) };
			const uint64 evictions = world.World.Get().GetStats().EvictionsTotal;
			test::CLogCapture capture;

			CLoadSet::Transition(x, y, Ids({ AssetB, AssetC, AssetD, AssetE }));
			EXPECT_TRUE(x.IsEmpty());
			EXPECT_FALSE(y.IsEmpty());
			EXPECT_EQ(world.StateOf(AssetA), EAssetState::Registered) << "gone with the call, however young";
			EXPECT_EQ(world.World.Get().GetStats().EvictionsTotal, evictions + (bGpu ? 0u : 1u))
				<< "CpuData's count: another pool keeps its own";
			EXPECT_EQ(world.StateOf(AssetB), EAssetState::Ready);
			ASSERT_TRUE(world.Finish(y));
			world.Sample(bGpu ? &gpu : nullptr);
			EXPECT_LE(world.PeakReferenced, BytesOfX) << bGpu;
			EXPECT_LE(world.PeakResident, BytesOfX) << bGpu;
			EXPECT_GE(world.Samples, 7u) << "one per charge, and the ends";
			EXPECT_EQ(CountLines(capture, "over its budget"), 0u);

			EXPECT_EQ(world.SlotOf(AssetB), b);
			EXPECT_EQ(world.SlotOf(AssetC), c);
			EXPECT_EQ(assets::detail::GetPayload(b), payloads[0]);
			EXPECT_EQ(assets::detail::GetPayload(c), payloads[1]);
			EXPECT_EQ(assets::detail::GetContentVersion(b), 1u);
			for (const uint32 number : { AssetA, AssetB, AssetC, AssetD, AssetE })
			{
				EXPECT_EQ(world.ReadsOf(number), 1u) << number;
			}
			EXPECT_EQ(world.World.CountOf(b, ESlotCount::Public), 1u);
			EXPECT_EQ(world.World.CountOf(b, ESlotCount::InFlight), 0u) << "the transition's own pin is gone";
			EXPECT_EQ(world.World.Get().GetStats().SyncLoadsInGameplay, 0u) << "it starts loads and waits for none";
			CLoadSet::Transition(y, x, {});
			EXPECT_EQ(world.World.Table.GetLiveCount(), 0u) << "to nothing: every asset of the old set leaves its pool";
			EXPECT_TRUE(x.IsEmpty()) << "nothing was asked for";
		}
		if (bGpu)
		{
			EXPECT_EQ(gpu.Resident, 0u);
			world.World.Engine().UnregisterPool(gpu);
		}
	}
}

// ---------------- What the sets share ----------------

// Two weapons whose bundles name the same reticle, under different members of their own.
TEST(LoadSetTransition, AMemberOfBothSetsBundlesIsReadOnce)
{
	CTransitionWorld world;
	for (const uint32 number : { 1u, 2u, 3u, 4u, 5u })
	{
		world.AddBlob(number);
	}
	world.World.Catalog.AddPrimary("TransitionTest.Weapon", "Rifle", TestId(1u));
	world.World.Catalog.AddPrimary("TransitionTest.Weapon", "Bow", TestId(2u));
	world.World.Catalog.SetBundle(TestId(1u), "UI", { TestId(3u), TestId(4u) });
	world.World.Catalog.SetBundle(TestId(2u), "UI", { TestId(3u), TestId(5u) });
	CLoadSet rifle("Rifle");
	CLoadSet bow("Bow");
	rifle.Add(world.Manager.LoadPrimaries(Ids({ 1u }), { "UI" }));
	ASSERT_TRUE(world.Finish(rifle));
	const HAsset shared = world.SlotOf(3u);

	CLoadSet::Transition(rifle, bow, Ids({ 2u }), { "ui" });
	EXPECT_EQ(world.StateOf(1u), EAssetState::Registered);
	EXPECT_EQ(world.StateOf(4u), EAssetState::Registered);
	EXPECT_EQ(world.SlotOf(3u), shared);
	ASSERT_TRUE(world.Finish(bow));
	EXPECT_EQ(world.ReadsOf(3u), 1u);
	for (const uint32 number : { 2u, 3u, 5u })
	{
		EXPECT_EQ(world.StateOf(number), EAssetState::Ready) << number;
		EXPECT_EQ(world.World.Table.GetSets(world.SlotOf(number)).size(), 1u) << "the new set's: " << number;
	}
	// The set's request is one for primary assets: it follows their records.
	world.World.Catalog.SetBundle(TestId(2u), "UI", { TestId(5u) });
	world.World.Catalog.MarkChanged(TestId(2u));
	world.World.Pump();
	EXPECT_EQ(world.World.CountOf(shared, ESlotCount::Public), 0u);
	EXPECT_TRUE(world.World.Table.GetSets(shared).empty());

	// An asset that is not primary has no bundles: its place fails, and says so.
	test::CLogCapture capture;
	CLoadSet::Transition(bow, rifle, Ids({ 1u, 4u }), { "UI" });
	ASSERT_TRUE(world.Finish(rifle));
	EXPECT_EQ(CountLines(capture, "is not one, so it is not loaded"), 1u);
	EXPECT_EQ(world.StateOf(1u), EAssetState::Ready);
	EXPECT_EQ(world.StateOf(4u), EAssetState::Ready) << "a member of 1's bundle";
}

// The sets name different models that need the same mesh; the old one's owner goes before what only it needs.
TEST(LoadSetTransition, ASharedDependencyStaysAndTheRestOfTheOldClosureGoes)
{
	CTransitionWorld world;
	for (const uint32 number : { 20u, 21u, 22u, 23u })
	{
		world.AddBlob(number);
	}
	world.AddModel(12u, { 23u });
	world.AddModel(10u, { 12u, 20u, 21u });
	world.AddModel(11u, { 21u, 22u });
	CLoadSet old("Old");
	CLoadSet next("Next");
	old.Preload(Ids({ 10u }));
	ASSERT_TRUE(world.Finish(old));
	const HAsset shared = world.SlotOf(21u);
	CLoadSet::Transition(old, next, Ids({ 11u }));
	for (const uint32 number : { 10u, 12u, 20u, 23u })
	{
		EXPECT_EQ(world.StateOf(number), EAssetState::Registered) << number;
	}
	EXPECT_EQ(world.SlotOf(21u), shared);
	EXPECT_EQ(world.StateOf(21u), EAssetState::Ready);
	ASSERT_TRUE(world.Finish(next));
	EXPECT_EQ(world.ReadsOf(21u), 1u);
	EXPECT_EQ(world.StateOf(11u), EAssetState::Ready);
}

// Old still loads: what both name goes on loading, its read neither cancelled nor made twice; the rest stops.
TEST(LoadSetTransition, AnAssetThatStillLoadsForBothGoesOnLoading)
{
	CTransitionWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
	world.AddBlob(1u);
	world.AddBlob(2u);
	world.AddBlob(3u);
	world.AddBlob(6u);
	world.AddModel(4u, { 2u });
	world.AddModel(5u, { 6u });
	CLoadSet old("Old");
	CLoadSet next("Next");
	old.Preload(Ids({ 1u, 4u, 5u }));
	ASSERT_TRUE(world.World.Get().PumpUntil([&] { return world.World.Fake.GetPendingGroupCount() >= 5u; }, 10.0));
	const HAsset shared = world.SlotOf(2u);
	CLoadSet::Transition(old, next, Ids({ 2u, 3u }));
	for (const uint32 number : { 1u, 4u, 5u, 6u })
	{
		EXPECT_EQ(world.StateOf(number), EAssetState::Registered) << number;
	}
	EXPECT_EQ(world.SlotOf(2u), shared);
	EXPECT_EQ(world.StateOf(2u), EAssetState::Reading);
	ASSERT_TRUE(world.Finish(next));
	EXPECT_EQ(world.ReadsOf(2u), 1u);
	EXPECT_EQ(world.StateOf(3u), EAssetState::Ready);
	EXPECT_EQ(world.World.Fake.ViolationCount(), 0u);
}

// In dev the catalog may still scan when a level changes: what the new set needs is known once it is done, and waiting for that
// is no synchronous load of the caller's.
TEST(LoadSetTransition, ItWaitsForTheScanBeforeItLooks)
{
	CTransitionWorld world;
	world.AddBlob(1u);
	world.AddBlob(2u);
	CLoadSet old("Old");
	CLoadSet next("Next");
	old.Preload(Ids({ 1u, 2u }));
	ASSERT_TRUE(world.Finish(old));
	world.World.Catalog.SetInitialScanComplete(false);
	world.World.Catalog.NextDeadline = 0.0;
	uint32 ticks = 0u;
	world.World.Catalog.OnTick = [&] (EPumpScope /*Scope*/)
	{
		if (++ticks == 3u)
		{
			world.AddModel(3u, { 2u });
			world.World.Catalog.SetInitialScanComplete(true);
			world.World.Catalog.NextDeadline = -1.0;
		}
	};
	CLoadSet::Transition(old, next, Ids({ 3u }));
	world.World.Catalog.OnTick = nullptr;
	EXPECT_EQ(ticks, 3u);
	EXPECT_EQ(world.StateOf(1u), EAssetState::Registered);
	EXPECT_EQ(world.StateOf(2u), EAssetState::Ready) << "3 needs it";
	ASSERT_TRUE(world.Finish(next));
	EXPECT_EQ(world.ReadsOf(2u), 1u);
	EXPECT_EQ(world.World.Get().GetStats().SyncLoadsInGameplay, 0u);
}

// ---------------- The sets themselves ----------------

TEST(LoadSetTransition, TheNewSetKeepsWhatItHeldAndMayBeTheOldOne)
{
	CTransitionWorld world;
	for (const uint32 number : { 1u, 2u, 3u, 9u })
	{
		world.AddBlob(number);
	}
	CLoadSet old("Old");
	CLoadSet next("Next");
	old.Preload(Ids({ 1u, 2u }));
	next.Preload(Ids({ 9u }));
	ASSERT_TRUE(world.Finish(old));
	ASSERT_TRUE(world.Finish(next));
	CLoadSet::Transition(old, next, Ids({ 2u }));
	ASSERT_TRUE(world.Finish(next));
	EXPECT_EQ(world.StateOf(9u), EAssetState::Ready);
	EXPECT_EQ(world.StateOf(1u), EAssetState::Registered);

	const HAsset two = world.SlotOf(2u);
	CLoadSet::Transition(next, next, Ids({ 2u, 3u }));
	EXPECT_FALSE(next.IsEmpty());
	ASSERT_TRUE(world.Finish(next));
	EXPECT_EQ(world.StateOf(9u), EAssetState::Registered) << "what it held before went, as an old set's";
	EXPECT_EQ(world.SlotOf(2u), two);
	EXPECT_EQ(world.StateOf(3u), EAssetState::Ready);
	EXPECT_EQ(world.World.CountOf(two, ESlotCount::Public), 1u);
	EXPECT_EQ(world.ReadsOf(2u), 1u);

	CLoadSet::Transition(next, old, {});
	EXPECT_EQ(world.StateOf(2u), EAssetState::Registered) << "no ids: a Clear that evicts";
	EXPECT_EQ(world.StateOf(3u), EAssetState::Registered);
	EXPECT_TRUE(old.IsComplete());
	EXPECT_EQ(world.World.Table.GetLiveCount(), 0u);
	EXPECT_TRUE(old.IsEmpty());

	// The same from a set to itself, with a bundle name, and to a set that holds something, which keeps it.
	old.Preload(Ids({ 1u }));
	ASSERT_TRUE(world.Finish(old));
	CLoadSet::Transition(old, old, {}, { "UI" });
	EXPECT_TRUE(old.IsEmpty());
	EXPECT_EQ(world.World.Table.GetLiveCount(), 0u);
	EXPECT_EQ(world.World.Get().GetStats().Requests, 0u) << "no empty request stays open";
	next.Preload(Ids({ 9u }));
	CLoadSet::Transition(old, next, {});
	ASSERT_TRUE(world.Finish(next));
	EXPECT_FALSE(next.IsEmpty());
	EXPECT_EQ(world.StateOf(9u), EAssetState::Ready);
	EXPECT_EQ(world.World.Get().GetStats().Requests, 1u);
}

// 2 is held by a handle beside the old set, 7 was let go by another user just now and waits for the next Pump: neither is the
// transition's to unload. A slot a set holds by a ref of its own is.
TEST(LoadSetTransition, OnlyWhatTheOldSetAloneHeldGoes)
{
	CTransitionWorld world;
	for (const uint32 number : { 1u, 2u, 3u, 4u, 7u })
	{
		world.AddBlob(number);
	}
	CLoadSet old("Old");
	CLoadSet next("Next");
	old.Preload(Ids({ 1u, 2u }));
	ASSERT_TRUE(world.Finish(old));
	CStreamableHandle other = world.World.Get().Request(Ids({ 2u }));
	CStreamableHandle released = world.World.Get().Request(Ids({ 7u, 4u }));
	ASSERT_TRUE(world.World.Get().PumpUntil([&] { return released.IsComplete(); }, 10.0));
	old.AddSlot(world.SlotOf(4u));
	released.Release();
	CLoadSet::Transition(old, next, Ids({ 3u }));
	EXPECT_EQ(world.StateOf(1u), EAssetState::Registered);
	EXPECT_EQ(world.StateOf(4u), EAssetState::Registered);
	EXPECT_EQ(world.StateOf(2u), EAssetState::Ready);
	EXPECT_EQ(world.World.CountOf(world.SlotOf(2u), ESlotCount::Public), 1u);
	EXPECT_EQ(world.StateOf(7u), EAssetState::Ready) << "its zero waits for the next Pump";
	world.World.Pump();
	EXPECT_EQ(world.StateOf(7u), EAssetState::Cached);
	ASSERT_TRUE(world.Finish(next));
}

// The ids of the next level are read from an asset only the old set holds, as a level definition's reference to the next one is:
// unloading that asset takes them away in the middle of the call.
TEST(LoadSetTransition, TheIdsMayLieInAnAssetOfTheOldSet)
{
	for (const bool bBundles : { false, true })
	{
		CTransitionWorld world;
		world.AddBlob(1u);
		world.AddBlob(2u);
		world.World.Catalog.AddPrimary("TransitionTest.Level", "Next", TestId(2u));
		std::vector<SAssetId64> inPayload = Ids({ 2u });
		uint32 unloads = 0u;
		world.World.Types.Blob.UnloadHook = [&] (const SUnloadContext& Ctx)
		{
			if (Ctx.Id == TestId(1u))
			{
				++unloads;
				inPayload.front() = SAssetId64 {};   // its memory is anybody's from here on
			}
		};
		CLoadSet old("Old");
		CLoadSet next("Next");
		old.Preload(Ids({ 1u }));
		ASSERT_TRUE(world.Finish(old));
		bBundles ? CLoadSet::Transition(old, next, inPayload, { "UI" }) : CLoadSet::Transition(old, next, inPayload);
		EXPECT_EQ(unloads, 1u) << "inside the call";
		ASSERT_TRUE(world.Finish(next));
		EXPECT_EQ(world.StateOf(2u), EAssetState::Ready) << bBundles;
		world.World.Types.Blob.UnloadHook = nullptr;
	}
}

TEST(LoadSetTransition, AFailureInTheNewSetDoesNotBringTheOldOneBack)
{
	CTransitionWorld world;
	world.AddBlob(1u);
	world.AddBlob(2u);
	world.World.AddAsset(TestId(3u), test::STestAssetTypes::BlobIndex, { "fail-decode" });
	CLoadSet old("Old");
	CLoadSet next("Next");
	old.Preload(Ids({ 1u, 2u }));
	ASSERT_TRUE(world.Finish(old));
	CLoadSet::Transition(old, next, Ids({ 2u, 3u }));
	ASSERT_TRUE(world.Finish(next));
	EXPECT_EQ(world.StateOf(3u), EAssetState::Failed);
	EXPECT_EQ(world.StateOf(2u), EAssetState::Ready);
	EXPECT_EQ(world.StateOf(1u), EAssetState::Registered);
	EXPECT_TRUE(old.IsEmpty());
}

// ---------------- Where it is refused ----------------

#if FRT_ASSERTIONS_ENABLED
namespace
{
enum class EPlace : uint8
{
	Finalize,
	Wait,
	ModuleBarrier
};

void TransitionInside (EPlace Place)
{
	CTransitionWorld world;
	world.AddBlob(1u);
	world.AddBlob(2u);
	CLoadSet old("Old");
	CLoadSet next("Next");
	old.Preload(Ids({ 1u }));
	(void)world.Finish(old);
	const auto transition = [&] { CLoadSet::Transition(old, next, Ids({ 2u })); };
	switch (Place)
	{
		case EPlace::Finalize:
			world.World.Types.Blob.FinalizeHook = [&] (const SFinalizeContext& /*Ctx*/) { transition(); };
			next.Preload(Ids({ 2u }));
			(void)world.Finish(next);
			break;
		case EPlace::Wait:
			(void)world.World.Get().PumpUntil([&]
			{
				transition();
				return true;
			}, 1.0);
			break;
		case EPlace::ModuleBarrier:
		{
			platform::SModuleReleaseSteps steps;
			steps.DrainPool = [&] { world.World.Pool.CancelAllAndDrain(); };
			platform::RunModuleRelease(platform::SModuleImage {}, steps);
			transition();
			break;
		}
	}
}
}


TEST(LoadSetTransitionDeathTest, ItAssertsWhereNothingMayUnload)
{
	EXPECT_DEATH(TransitionInside(EPlace::Finalize), "ASSERT FAILED");
	EXPECT_DEATH(TransitionInside(EPlace::Wait), "ASSERT FAILED");
	EXPECT_DEATH(TransitionInside(EPlace::ModuleBarrier), "ASSERT FAILED");
}
#endif
