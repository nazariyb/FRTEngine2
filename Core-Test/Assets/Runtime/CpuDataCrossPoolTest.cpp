// The CpuData pool's cross-pool rule (Assets/Runtime/CpuDataPool.{h,cpp}; AssetManager-Design §8.7; M9b decisions 9-13,
// sub-piece L), over a streamable test world: the test types' model (CpuData's; its Finalize names its hard dependencies'
// slots through FindSlot, as frt.Model does), a mesh-like Blob charged to a GPU-like pool of the test's own (its decode output
// keeps its text in heap bytes, as a mesh's keeps its streams), and a texture-like slot - Core's frt.Texture over a stub
// GpuTextures pool, whose decode output keeps no heap bytes (its bulk goes to the pool). Pressure comes from
// CCpuDataPool::SetBudgetBytes and from Trim, never a dev seam, so every case runs in Release too. Invariants:
// - One sum (decision 9): CpuData's GetResidentBytes is every slot's CPU charge, whatever its pool; GetSoftCacheBytes every
//   Cached slot's.
// - The walk (decision 10): under CpuData's budget pressure it evicts its own Cached slots and another pool's Cached slots
//   that keep heap bytes (a mesh-like slot: both its charges drop), never a texture-like one; the high-water trim keeps to
//   CpuData's own; a GPU pool's walk keeps to its own; an eviction counts the target's bytes, so a mesh-like slot with large
//   GPU bytes and few CPU bytes does not end CpuData's walk early.
// - A Cached mesh inside its model entry's 600 Updates (GPU use and BLAS held) is evicted with its Cached model under
//   CpuData pressure: Remove releases its BLAS and buffers, and the entry's later ReleaseBlas and RemoveGpuUse are no-ops;
//   so with two Cached models sharing one BLAS record over it (M9b decision 15): the shared record goes with the mesh.
// - Admission (decision 11): CpuData over budget holds a Normal request of a GPU pool's type; a High one passes with one
//   overrun line naming CpuData; the held one is admitted once the walk brought CpuData under its budget.
// - Decision 12: a budget walk that ends still over budget logs one warning line per crossing, again only after an
//   under-budget Pump.
// - G4-2 (decision 13): a Cached owner whose payload names a slot that was freed answers not Ready and not resident (TryGet's
//   FindResident empty) until a request revives it - a new Finalize, ContentVersion + 1, the bit clear; one level only: an
//   owner over a Cached owner whose dependency went still answers Ready.
// How each was seen to fail is in the case's comment.
#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <span>
#include <vector>

#include "TestCommon.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Graphics/FakeTextureDevice.h"
#include "Log/LogCapture.h"

#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/EvictionOrder.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/TextureType.h"
#include "BuildConfig.h"
#include "Memory/MemoryPool.h"

#if !defined(FRT_HEADLESS)
#include "Graphics/GpuSceneTestAccess.h"
#include "Graphics/GpuSceneWorld.h"
#include "Graphics/ModelTestWorld.h"
#endif

using namespace frt;
using namespace frt::assets;
using test::CStreamableTestWorld;
using test::SStreamableWorldDesc;
using test::TestGuid;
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

// The test model's text naming each of Guids in a "hard" line (its Finalize names their slots: FindSlot), padded to Length.
FString ModelText (uint32 Length, std::initializer_list<SGuid> Guids)
{
	FString text("model");
	for (const SGuid& guid : Guids)
	{
		text += FString::Format(" hard {}", guid.ToString());
	}
	while (text.Len() < Length)
	{
		text += ' ';
	}
	return text;
}


// A GPU-like pool of the test's own (mesh-like): Type's slots charged GpuBytes each from Finalize, dropped by their Unload
// (not a swap's), every unload recorded. Its budget is ~0 unless the test sets it.
class CMeshLikePool final : public IResidencyPool
{
public:
	[[nodiscard]] virtual FStringLiteral GetName () const override { return "Test.MeshLike"; }
	[[nodiscard]] virtual uint64 GetBudgetBytes () const override { return Budget; }
	[[nodiscard]] virtual uint64 GetResidentBytes () const override { return Resident; }
	virtual void TickCpu (const SResidencyContext& /*Context*/) override {}
	virtual uint64 Trim (uint64 /*BytesToFree*/, ETrimReason /*Reason*/) override { return 0u; }
	[[nodiscard]] virtual bool IsIdle () const override { return true; }

	void Attach (test::CTestAssetType& Type)
	{
		Type.Pool = this;
		Type.FinalizeHook = [this] (const SFinalizeContext& Ctx) { Charge(Ctx.Owner, GpuBytes); };
		Type.UnloadHook = [this] (const SUnloadContext& Ctx)
		{
			Unloads.push_back(Ctx.Id);
			if (!Ctx.bSwapped && Ctx.Slot == Ctx.Owner)
			{
				Charge(Ctx.Owner, 0u);
			}
		};
	}

	uint64 GpuBytes = 1024u * 1024u;
	uint64 Budget = ~0ull;
	uint64 Resident = 0u;
	std::vector<SAssetId64> Unloads;

private:
	void Charge (HAsset Slot, uint64 Bytes)
	{
		const uint64 key = (static_cast<uint64>(Slot.Generation) << 32u) | Slot.Index;
		const auto it = std::find_if(
			Charges.begin(), Charges.end(),
			[key] (const std::pair<uint64, uint64>& Entry) { return Entry.first == key; });
		const uint64 old = it != Charges.end() ? it->second : 0u;
		Resident = Resident - old + Bytes;
		if (it != Charges.end())
		{
			it->second = Bytes;
		}
		else
		{
			Charges.emplace_back(key, Bytes);
		}
	}

	std::vector<std::pair<uint64, uint64>> Charges;
};


// The GpuTextures pool as frt.Texture's Finalize and Unload see it, without a GPU: it takes each texture (its bulk freed at
// once) and records each Remove (an eviction's unload).
class CStubTexturePool final : public ITexturePool
{
public:
	[[nodiscard]] virtual FStringLiteral GetName () const override { return "GpuTextures"; }
	[[nodiscard]] virtual uint64 GetBudgetBytes () const override { return ~0ull; }
	[[nodiscard]] virtual uint64 GetResidentBytes () const override { return 0u; }
	virtual void TickCpu (const SResidencyContext& /*Context*/) override {}
	virtual uint64 Trim (uint64 /*BytesToFree*/, ETrimReason /*Reason*/) override { return 0u; }
	[[nodiscard]] virtual bool IsIdle () const override { return true; }

	virtual void Admit (
		HAsset /*Owner*/,
		SIssueOrder /*Order*/,
		const graphics::STexture& /*Desc*/,
		std::span<const SCookedTextureMip> /*Mips*/,
		std::vector<SAssetHeapBlock>&& /*Bulk*/) override
	{}

	virtual void Remove (HAsset Owner) override { Removes.push_back(Owner); }
	virtual void CancelReplacement (HAsset /*Owner*/) override {}
	[[nodiscard]] virtual STexturePoolSlotState GetSlotState (HAsset /*Owner*/) const override { return {}; }
	[[nodiscard]] virtual STexturePoolStats GetStats () const override { return {}; }

	std::vector<HAsset> Removes;
};


/**
 * The world: the test types (the model CpuData's, the Blob mesh-like through MeshLike), frt.Texture over the stub pool
 * (installed for the world's life), a CpuData budget of Budget bytes. Load(Id, Priority) loads an asset and keeps its handle
 * until Drop.
 */
class CCrossPoolWorld
{
public:
	explicit CCrossPoolWorld (uint64 Budget = 512ull * 1024u * 1024u)
		: World(SStreamableWorldDesc { .Name = "CpuDataCrossPool", .CpuDataBudgetBytes = Budget })
	{
		TextureIndex = World.Types.Registry.Register(GetTextureAssetType().GetInfo());
		MeshLike.Attach(World.Types.Blob);
		World.Engine().RegisterPool(MeshLike);
	}

	~CCrossPoolWorld ()
	{
		World.Handles.clear();
		World.Engine().UnregisterPool(MeshLike);
		World.ShutDown();
	}

	CCrossPoolWorld (const CCrossPoolWorld&) = delete;
	CCrossPoolWorld& operator= (const CCrossPoolWorld&) = delete;

	[[nodiscard]] CCpuDataPool& Cpu () { return GetCpuDataPool(World.Get()); }

	HAsset Load (SAssetId64 Id, ELoadPriority Priority = ELoadPriority::Normal)
	{
		CStreamableHandle& handle =
			World.Handles.emplace_back(World.Get().Request(std::span<const SAssetId64>(&Id, 1u), Priority));
		EXPECT_TRUE(World.Get().PumpUntil([&handle] { return handle.IsComplete(); }, 10.0)) << "asset " << Id.Value;
		EXPECT_FALSE(handle.HasFailures()) << "asset " << Id.Value;
		return handle.GetSlot();
	}

	// Every handle dropped, and a Pump: what nothing else holds goes Cached.
	void DropAll ()
	{
		World.Handles.clear();
		World.Pump();
	}

	// The sum of every live slot's CPU charge, and of the Cached ones'.
	[[nodiscard]] uint64 SumCharges (bool bCachedOnly)
	{
		uint64 bytes = 0u;
		World.Table.ForEachLive([&] (HAsset Slot)
		{
			if (!bCachedOnly || World.Table.GetState(Slot) == EAssetState::Cached)
			{
				bytes += Cpu().GetCharge(Slot);
			}
		});
		return bytes;
	}

	CStubTexturePool Textures;
	CScopedTexturePool InstalledTextures { Textures };
	CMeshLikePool MeshLike;
	CStreamableTestWorld World;
	EAssetTypeIndex TextureIndex = EAssetTypeIndex::Invalid;
};
}


// Decision 9: one sum. CpuData's resident bytes are every slot's CPU charge - its own model's, the mesh-like slot's, the
// texture's - and its soft-cache bytes every Cached slot's, whatever its pool. Seen failing at M9a's code (two sums): the
// resident figure was the model's alone, and the soft cache's bytes the Cached model's alone.
TEST(CpuDataCrossPoolTest, CpuDatasResidentBytesAreEverySlotsChargeAndItsSoftCacheEveryCachedSlotsWhateverItsPool)
{
	FRT_TEST_MEMORY_POOL();   // frt.Texture's Finalize allocates its payload from it
	CCrossPoolWorld world;
	const SAssetId64 model = TestId(1u);
	const SAssetId64 mesh = TestId(2u);
	const SAssetId64 texture = TestId(3u);
	world.World.AddAsset(model, test::STestAssetTypes::ModelIndex, { ModelText(40u, {}) });
	world.World.AddAsset(mesh, test::STestAssetTypes::BlobIndex, { Repeat(3000u, 'm') });
	world.World.AddAsset(
		texture, world.TextureIndex,
		test::MakeSyntheticTexture(16u, 16u, 0u, ETextureColorSpace::Linear, 1u).GetChunkTexts());
	const HAsset modelSlot = world.Load(model);
	const HAsset meshSlot = world.Load(mesh);
	(void)world.Load(texture);
	CCpuDataPool& cpu = world.Cpu();
	EXPECT_GE(cpu.GetCharge(meshSlot), 3000u) << "the mesh-like slot's heap bytes at least";
	EXPECT_GT(cpu.GetCharge(modelSlot), 0u);
	EXPECT_EQ(cpu.GetResidentBytes(), world.SumCharges(false)) << "every slot's charge";
	EXPECT_GT(cpu.GetResidentBytes(), cpu.GetCharge(modelSlot)) << "not CpuData's own slots' alone";
	EXPECT_EQ(world.World.Get().GetStats().CpuDataResidentBytes, cpu.GetResidentBytes());
	EXPECT_EQ(cpu.GetSoftCacheBytes(), 0u) << "nothing Cached";

	world.DropAll();
	ASSERT_EQ(world.World.Get().GetStats().SoftCacheCount, 3u);
	EXPECT_EQ(cpu.GetSoftCacheBytes(), world.SumCharges(true)) << "every Cached slot's charge";
	EXPECT_EQ(cpu.GetSoftCacheBytes(), cpu.GetResidentBytes());
	EXPECT_EQ(world.World.Get().GetStats().SoftCacheBytes, cpu.GetSoftCacheBytes());
}

// Decision 10: under CpuData's budget pressure (a budget of 0) its walk evicts its own Cached model and the mesh-like slot of
// another pool, whose CPU charge keeps heap bytes - both the mesh-like slot's charges drop, its pool's and CpuData's - but
// never the Cached texture-like slot, whose charge keeps none. Seen failing: at M9a's code the walk took CpuData's own slots
// alone (the mesh-like slot stayed); with the heap-bytes clause dropped (every other pool's Cached slot taken), the texture
// was evicted too.
TEST(CpuDataCrossPoolTest, UnderCpuDataPressureTheWalkEvictsAMeshLikeSlotOfAnotherPoolButNeverATextureLikeOne)
{
	FRT_TEST_MEMORY_POOL();   // frt.Texture's Finalize allocates its payload from it
	CCrossPoolWorld world;
	const SAssetId64 model = TestId(1u);
	const SAssetId64 mesh = TestId(2u);
	const SAssetId64 texture = TestId(3u);
	world.World.AddAsset(model, test::STestAssetTypes::ModelIndex, { ModelText(40u, {}) });
	world.World.AddAsset(mesh, test::STestAssetTypes::BlobIndex, { Repeat(3000u, 'm') });
	world.World.AddAsset(
		texture, world.TextureIndex,
		test::MakeSyntheticTexture(16u, 16u, 0u, ETextureColorSpace::Linear, 1u).GetChunkTexts());
	(void)world.Load(model);
	(void)world.Load(mesh);
	const HAsset textureSlot = world.Load(texture);
	world.DropAll();
	ASSERT_EQ(world.World.Get().GetStats().SoftCacheCount, 3u);
	ASSERT_EQ(world.MeshLike.Resident, world.MeshLike.GpuBytes);
	const uint64 textureCharge = world.Cpu().GetCharge(textureSlot);

	world.Cpu().SetBudgetBytes(0u);
	world.World.Pump();   // step 8: CpuData's walk
	EXPECT_FALSE(assets::detail::FindResident(model).IsValid()) << "its own Cached slot";
	EXPECT_FALSE(assets::detail::FindResident(mesh).IsValid()) << "the mesh-like slot of another pool (heap bytes)";
	EXPECT_EQ(world.MeshLike.Unloads, std::vector<SAssetId64>({ mesh })) << "a real slot unload";
	EXPECT_EQ(world.MeshLike.Resident, 0u) << "its pool's charge went with it";
	EXPECT_TRUE(assets::detail::FindResident(texture).IsValid())
		<< "a texture-like slot keeps no heap bytes: never evicted for CpuData";
	EXPECT_EQ(world.World.StateOf(textureSlot), EAssetState::Cached);
	EXPECT_TRUE(world.Textures.Removes.empty());
	EXPECT_EQ(world.Cpu().GetResidentBytes(), textureCharge) << "the evicted slots' CPU charges went with them";
	EXPECT_EQ(world.Cpu().GetEvictionsTotal(), 2u);
	world.Cpu().SetBudgetBytes(512ull * 1024u * 1024u);
}

// Decision 10: the high-water trim keeps M9a's candidates, CpuData's own Cached slots: it evicts the Cached model and leaves
// the Cached mesh-like slot. Seen failing with the cross-pool clause applied to the high-water trim too: the mesh-like slot
// went with it.
TEST(CpuDataCrossPoolTest, AHighWaterTrimEvictsCpuDatasOwnCachedSlotsAndNoMeshLikeOne)
{
	memory::CMemoryPool tlsf(4ull * 1024u * 1024u);
	CCrossPoolWorld world;
	const SAssetId64 model = TestId(1u);
	const SAssetId64 mesh = TestId(2u);
	world.World.AddAsset(model, test::STestAssetTypes::ModelIndex, { ModelText(40u, {}) });
	world.World.AddAsset(mesh, test::STestAssetTypes::BlobIndex, { Repeat(3000u, 'm') });
	(void)world.Load(model);
	(void)world.Load(mesh);
	world.DropAll();
	ASSERT_EQ(world.World.Get().GetStats().SoftCacheCount, 2u);
	CCpuDataPool& cpu = world.Cpu();
	ASSERT_FALSE(cpu.IsOverBudget());
	cpu.WatchHighWater(&tlsf, 64u * 1024u);
	void* const block = tlsf.Allocate(100u * 1024u);
	ASSERT_NE(block, nullptr);
	ASSERT_TRUE(cpu.IsHighWaterPending());
	world.World.Pump();
	EXPECT_FALSE(cpu.IsHighWaterPending());
	EXPECT_FALSE(assets::detail::FindResident(model).IsValid()) << "CpuData's own Cached slot";
	EXPECT_TRUE(assets::detail::FindResident(mesh).IsValid()) << "the high-water trim takes no mesh-like slot";
	EXPECT_TRUE(world.MeshLike.Unloads.empty());
	tlsf.Free(block);
	cpu.WatchHighWater(nullptr, 0u);
}

// Decision 10: an eviction for CpuData counts CpuData's bytes. The mesh-like slot (1 MiB of GPU bytes, a few CPU bytes) goes
// first - the cheapest to load again - and a trim of its CPU bytes plus one goes on to the model: had the eviction counted
// the mesh-like slot's own pool's drop (1 MiB), the walk would have stopped after it. Seen failing with EvictCached measuring
// the slot's own pool (M9a's): the model stayed.
TEST(CpuDataCrossPoolTest, AnEvictionForCpuDataCountsCpuDatasBytesSoAMeshLikeSlotsGpuBytesNeverEndTheWalkEarly)
{
	CCrossPoolWorld world;
	const SAssetId64 model = TestId(1u);
	const SAssetId64 mesh = TestId(2u);
	world.World.AddAsset(model, test::STestAssetTypes::ModelIndex, { ModelText(400u, {}) });   // the dearer to load again
	world.World.AddAsset(mesh, test::STestAssetTypes::BlobIndex, { Repeat(16u, 'm') });
	const HAsset modelSlot = world.Load(model);
	const HAsset meshSlot = world.Load(mesh);
	world.DropAll();
	CCpuDataPool& cpu = world.Cpu();
	const uint64 meshCpu = cpu.GetCharge(meshSlot);
	const uint64 modelCpu = cpu.GetCharge(modelSlot);
	ASSERT_GT(meshCpu, 0u);
	ASSERT_LT(meshCpu, world.MeshLike.GpuBytes);

	EXPECT_EQ(cpu.Trim(meshCpu + 1u, ETrimReason::Budget), meshCpu + modelCpu) << "CpuData's bytes";
	EXPECT_FALSE(assets::detail::FindResident(mesh).IsValid());
	EXPECT_FALSE(assets::detail::FindResident(model).IsValid())
		<< "the walk went on past the mesh-like slot's GPU bytes";
	EXPECT_EQ(world.MeshLike.Resident, 0u);
}

// Decision 11: every slot charges CpuData, so CpuData over its budget (a held mesh-like slot's CPU bytes) holds a Normal request
// of a GPU pool's type that pool itself would admit; a High one passes with one overrun line naming CpuData; once the held
// slot is let go, CpuData's walk evicts it and the Normal request is admitted in that Pump. Seen failing at M9a's code: the
// Normal request was admitted at once (its type's pool alone was asked), and CpuData was never over its budget.
TEST(CpuDataCrossPoolTest, CpuDataOverBudgetHoldsANormalRequestOfAGpuPoolsTypeAndAHighOnePassesWithOneOverrunLine)
{
	CCrossPoolWorld world(1000u);
	const SAssetId64 held = TestId(1u);
	const SAssetId64 normal = TestId(2u);
	const SAssetId64 high = TestId(3u);
	world.World.AddAsset(held, test::STestAssetTypes::BlobIndex, { Repeat(3000u, 'h') });
	world.World.AddAsset(normal, test::STestAssetTypes::BlobIndex, { "normal" });
	world.World.AddAsset(high, test::STestAssetTypes::BlobIndex, { "high" });
	CStreamableHandle heldHandle = world.World.Get().Request(std::span<const SAssetId64>(&held, 1u));
	ASSERT_TRUE(world.World.Get().PumpUntil([&] { return heldHandle.IsComplete(); }, 10.0));
	ASSERT_TRUE(world.Cpu().IsOverBudget()) << "the held slot's 3000 CPU bytes, over 1000";
	ASSERT_FALSE(IsOverBudget(world.MeshLike)) << "its own pool is within its budget";

	CStreamableHandle normalHandle =
		world.World.Get().Request(std::span<const SAssetId64>(&normal, 1u), ELoadPriority::Normal);
	world.World.Pump();
	EXPECT_FALSE(normalHandle.IsComplete());
	EXPECT_EQ(world.World.Get().GetStats().AdmissionWaiting, 1u) << "held: CpuData is one of its pools";

	const test::CLogCapture capture;
	CStreamableHandle highHandle =
		world.World.Get().Request(std::span<const SAssetId64>(&high, 1u), ELoadPriority::High);
	ASSERT_TRUE(world.World.Get().PumpUntil([&] { return highHandle.IsComplete(); }, 10.0));
	EXPECT_FALSE(highHandle.HasFailures()) << "High goes at once over budget";
	EXPECT_EQ(CountLines(capture, "CpuData is over its budget ("), 1u);
	EXPECT_EQ(CountLines(capture, "a High request"), 1u);

	heldHandle.Release();
	world.World.Pump();   // step 1: Cached; step 8: CpuData's walk evicts it, then the held request is admitted
	EXPECT_FALSE(assets::detail::FindResident(held).IsValid());
	EXPECT_EQ(world.World.Get().GetStats().AdmissionWaiting, 0u) << "admitted in the Pump that freed CpuData";
	ASSERT_TRUE(world.World.Get().PumpUntil([&] { return normalHandle.IsComplete(); }, 10.0));
	EXPECT_FALSE(normalHandle.HasFailures());
	world.World.Handles.push_back(std::move(normalHandle));
	world.World.Handles.push_back(std::move(highHandle));
}

// Decision 12: CpuData over its budget with nothing evictable (a held mesh-like slot) logs its warning once per crossing - not
// at every Pump while it stays over - and again only after an under-budget Pump. Seen failing with the once-per-crossing flag
// left out: a line every Pump.
TEST(CpuDataCrossPoolTest, CpuDataOverBudgetWithNothingEvictableWarnsOncePerCrossing)
{
	CCrossPoolWorld world(1000u);
	const SAssetId64 held = TestId(1u);
	world.World.AddAsset(held, test::STestAssetTypes::BlobIndex, { Repeat(3000u, 'h') });
	const test::CLogCapture capture;
	(void)world.Load(held);
	constexpr FStringLiteral Line = "warning: CpuData is over its budget with nothing evictable (";
	world.World.Pump();
	world.World.Pump();
	world.World.Pump();
	EXPECT_EQ(CountLines(capture, Line), 1u) << "once per crossing";
	EXPECT_EQ(CountLines(capture, "MiB held, of which meshes "), 1u);
	EXPECT_EQ(CountLines(capture, "): Background and Normal requests wait; raise [Assets] CpuDataBudgetMB"), 1u);

	world.Cpu().SetBudgetBytes(1024u * 1024u);
	world.World.Pump();   // under budget: the next crossing logs again
	world.Cpu().SetBudgetBytes(1000u);
	world.World.Pump();
	world.World.Pump();
	EXPECT_EQ(CountLines(capture, Line), 2u) << "again after an under-budget Pump, once";
}

// Decision 10: a GPU pool's walk keeps to its own Cached slots: the mesh-like pool over its budget evicts its Cached slot, and
// neither CpuData's Cached model nor the Cached texture. Seen failing with the cross-pool clause applied to every target: the
// model went too.
TEST(CpuDataCrossPoolTest, AGpuPoolsWalkStillTakesOnlyItsOwnCachedSlots)
{
	FRT_TEST_MEMORY_POOL();   // frt.Texture's Finalize allocates its payload from it
	CCrossPoolWorld world;
	const SAssetId64 model = TestId(1u);
	const SAssetId64 mesh = TestId(2u);
	const SAssetId64 texture = TestId(3u);
	world.World.AddAsset(model, test::STestAssetTypes::ModelIndex, { ModelText(40u, {}) });
	world.World.AddAsset(mesh, test::STestAssetTypes::BlobIndex, { Repeat(3000u, 'm') });
	world.World.AddAsset(
		texture, world.TextureIndex,
		test::MakeSyntheticTexture(16u, 16u, 0u, ETextureColorSpace::Linear, 1u).GetChunkTexts());
	(void)world.Load(model);
	(void)world.Load(mesh);
	(void)world.Load(texture);
	world.DropAll();
	world.MeshLike.Budget = 0u;
	world.World.Pump();
	EXPECT_FALSE(assets::detail::FindResident(mesh).IsValid()) << "its own";
	EXPECT_TRUE(assets::detail::FindResident(model).IsValid()) << "CpuData's is not that pool's";
	EXPECT_TRUE(assets::detail::FindResident(texture).IsValid());
	EXPECT_EQ(world.Cpu().GetEvictionsTotal(), 0u);
	world.MeshLike.Budget = ~0ull;
}

// Decision 13 (G4-2): a Cached owner whose Finalize named its dependency's slot (FindSlot) answers not Ready and not resident
// once CpuData's walk evicted that dependency - the slot table's bit, which FreeSlotNow set from the owner's NamedSlots;
// TryGet's lookup (FindResident) finds nothing, while its state is still Cached. A request revives it by the revive rule: a
// new Finalize in its own slot, ContentVersion + 1, its dependency made again, the bit clear. One level only ([87]): an owner
// over that owner (its own payload names a live slot) still answers Ready. Seen failing at M9a's code: the owner answered
// Ready and FindResident found it.
TEST(CpuDataCrossPoolTest, ACachedOwnerWhoseNamedDependencyWasEvictedIsNotReadyUntilARequestLoadsItAgain)
{
	CCrossPoolWorld world;
	const SAssetId64 top = TestId(1u);
	const SAssetId64 owner = TestId(2u);
	const SAssetId64 mesh = TestId(3u);
	world.World.AddAsset(top, test::STestAssetTypes::ModelIndex, { ModelText(600u, { TestGuid(2u) }) });
	world.World.AddAsset(owner, test::STestAssetTypes::ModelIndex, { ModelText(500u, { TestGuid(3u) }) });
	world.World.AddAsset(mesh, test::STestAssetTypes::BlobIndex, { Repeat(16u, 'm') });   // the cheapest to load again: evicted first
	world.World.Catalog.AddHardDependency(top, owner);
	world.World.Catalog.AddHardDependency(owner, mesh);
	const HAsset topSlot = world.Load(top);
	const HAsset ownerSlot = world.World.Table.Find(owner);
	const HAsset meshSlot = world.World.Table.Find(mesh);
	ASSERT_TRUE(ownerSlot.IsValid() && meshSlot.IsValid());
	world.DropAll();
	ASSERT_EQ(world.World.StateOf(topSlot), EAssetState::Cached);
	ASSERT_EQ(world.World.StateOf(ownerSlot), EAssetState::Cached);
	ASSERT_EQ(world.World.StateOf(meshSlot), EAssetState::Cached);
	ASSERT_TRUE(assets::detail::IsReady(ownerSlot));
	const uint32 version = assets::detail::GetContentVersion(ownerSlot);

	// CpuData's budget is its charge less the mesh-like slot's: the walk evicts it and stops.
	CCpuDataPool& cpu = world.Cpu();
	cpu.SetBudgetBytes(cpu.GetResidentBytes() - cpu.GetCharge(meshSlot));
	world.World.Pump();
	ASSERT_FALSE(world.World.Table.IsLive(meshSlot)) << "the walk evicted the mesh-like slot";
	ASSERT_TRUE(world.World.Table.IsLive(ownerSlot));
	EXPECT_EQ(world.World.StateOf(ownerSlot), EAssetState::Cached) << "its state stays Cached";
	EXPECT_TRUE(world.World.Table.HasDependencyGone(ownerSlot));
	EXPECT_FALSE(assets::detail::IsReady(ownerSlot)) << "its payload names a freed slot";
	EXPECT_FALSE(assets::detail::FindResident(owner).IsValid()) << "TryGet finds nothing";
	EXPECT_FALSE(assets::detail::FindLoaded(owner).IsValid());
	EXPECT_TRUE(assets::detail::IsReady(topSlot)) << "one level: the top owner's payload names the owner's live slot";
	EXPECT_TRUE(assets::detail::FindResident(top).IsValid());
	cpu.SetBudgetBytes(512ull * 1024u * 1024u);

	world.World.Types.Model.ResetCounters();
	const HAsset again = world.Load(owner);
	EXPECT_EQ(again, ownerSlot) << "its own slot";
	EXPECT_EQ(world.World.Types.Model.Finalizes, 1u) << "a new Finalize";
	EXPECT_EQ(assets::detail::GetContentVersion(ownerSlot), version + 1u);
	EXPECT_FALSE(world.World.Table.HasDependencyGone(ownerSlot)) << "the revival's state change cleared the bit";
	EXPECT_TRUE(assets::detail::IsReady(ownerSlot));
	EXPECT_TRUE(assets::detail::FindResident(owner).IsValid());
	EXPECT_TRUE(world.World.Table.Find(mesh).IsValid()) << "its dependency made again";
}


#if !defined(FRT_HEADLESS)
// [47]: a Cached model and its Cached mesh, inside the model entry's 600 Updates (its GPU use and BLAS record still held), are
// evicted under CpuData pressure: the mesh's Unload (IGeometryPool::Remove) releases its BLAS record and buffers whatever use
// the entry holds; no instance names the freed buffers, and the entry's later ReleaseBlas and RemoveGpuUse (the 600-Update
// rule) are no-ops. Seen failing at M9a's code: the mesh was not CpuData's to evict, so it stayed Cached with its buffers.
TEST(CpuDataCrossPoolTest, ACachedMeshInsideItsModelEntrysWaitIsEvictedUnderCpuDataPressureWithItsBuffersAndBlas)
{
	FRT_TEST_MEMORY_POOL();
	test::CGpuSceneWorld world;
	const SAssetId64 modelId = world.Models.AddCookedModel(TestGuid(401u), 2u);
	HAsset modelSlot;
	HAsset meshSlot;
	{
		CStreamableHandle handle = world.World().Get().Request(std::span<const SAssetId64>(&modelId, 1u));
		ASSERT_TRUE(handle.WaitUntilComplete(10.0));
		const TAssetPtr<graphics::SRenderModel> model = handle.Get<graphics::SRenderModel>(0u);
		ASSERT_TRUE(model.IsReady());
		modelSlot = model.GetSlot();
		meshSlot = model->Mesh.Handle;
		const graphics::SSceneInstance instance = test::InstanceOf(model, 1u);
		ASSERT_TRUE(world.FramesUntilDrawn(std::span<const graphics::SSceneInstance>(&instance, 1u), 1u));
		ASSERT_NE(world.Scene.GetGeometry().FindBlas(modelSlot), nullptr);
	}
	(void)world.Frame();   // undrawn: the entry keeps its use and BLAS; the Pump made the model and its mesh Cached
	ASSERT_EQ(assets::detail::GetState(modelSlot), EAssetState::Cached);
	ASSERT_EQ(assets::detail::GetState(meshSlot), EAssetState::Cached);
	ASSERT_TRUE(test::CGpuSceneTestAccess::HasModelEntry(world.Scene, modelSlot));
	ASSERT_EQ(world.Scene.GetGeometry().GetSlotState(meshSlot).Uses, 1u);
	ASSERT_GT(world.Stats().BlasBytes, 0u);

	CCpuDataPool& cpu = GetCpuDataPool(world.World().Get());
	cpu.SetBudgetBytes(0u);
	(void)world.Frame();   // step 8: CpuData's walk evicts the model and the mesh
	cpu.SetBudgetBytes(512ull * 1024u * 1024u);
	EXPECT_FALSE(world.World().Table.IsLive(modelSlot));
	EXPECT_FALSE(world.World().Table.IsLive(meshSlot));
	EXPECT_FALSE(world.Scene.GetGeometry().GetSlotState(meshSlot).bAdmitted) << "Remove forgot it, whatever its use";
	EXPECT_EQ(world.Stats().BlasBytes, 0u) << "its BLAS record went with it";
	EXPECT_EQ(world.Scene.GetGeometry().GetResidentBytes(), 0u);
	EXPECT_EQ(world.Scene.GetGeometry().FindBlas(modelSlot), nullptr);
	ASSERT_TRUE(test::CGpuSceneTestAccess::HasModelEntry(world.Scene, modelSlot))
		<< "the entry waits for its 600 Updates";

	const uint32 builtBefore = world.Stats().BlasBuilt;
	test::CGpuSceneTestAccess::SkipUpdates(world.Scene, 600u);
	EXPECT_EQ(world.Frame().TlasInstances, 0u) << "no instance names the freed buffers";
	EXPECT_FALSE(test::CGpuSceneTestAccess::HasModelEntry(world.Scene, modelSlot))
		<< "the rule's ReleaseBlas and RemoveGpuUse: no-ops";
	EXPECT_EQ(world.Stats().BlasBuilt, builtBefore);
	EXPECT_EQ(world.Device.GetLiveSetCount(), 0u) << "its buffers released";
	EXPECT_EQ(world.Device.GetLiveBlasCount(), 0u) << "its BLAS released";
	EXPECT_EQ(world.Device.Violations, 0u);
}


namespace
{
// A cooked model of GUID ModelGuid over the cooked mesh of MeshGuid's model (its `mesh:#flat`, CModelTestWorld::AddCookedModel's),
// the mesh a hard dependency of it: a second model of one mesh. The model's id.
SAssetId64 AddCookedModelOver (test::CModelTestWorld& Models, const SGuid& ModelGuid, const SGuid& MeshGuid)
{
	const SAssetId64 modelId = MakeAssetId64(SAssetId { ModelGuid, 0u });
	const SAssetId64 meshId = MakeAssetId64(SAssetId { MeshGuid, MakeSubId(FlatMeshLabel) });
	SCookedModel model;
	model.Imports = { { MeshGuid, MakeSubId(FlatMeshLabel) } };
	model.MeshImport = 0u;
	std::vector<uint8> header;
	EXPECT_TRUE(WriteCookedModel(model, header));
	Models.World.AddAsset(
		modelId, Models.ModelIndex, { test::CModelTestWorld::ChunkText(header) }, EChunkCodec::None,
		assets::detail::FindRefTypeId(ModelTypeName));
	Models.World.Catalog.AddHardDependency(modelId, meshId);
	return modelId;
}
}


// [47] with a shared record (M9b decision 15, sub-piece K1): two Cached models over one Cached mesh, inside their entries' 600
// Updates (each entry holds a GPU use of the mesh, and both models name one BLAS record), are evicted under CpuData pressure:
// the mesh's Unload (IGeometryPool::Remove) releases the shared record and the buffers whatever the two entries hold; no
// instance names them, and both entries' later ReleaseBlas and RemoveGpuUse are no-ops. Seen failing with Remove leaving the
// records over its mesh: the shared record's BLAS stayed counted and named by both models.
TEST(
	CpuDataCrossPoolTest,
	TwoCachedModelsSharingABlasRecordAreEvictedWithTheirCachedMeshAndTheRecordUnderCpuDataPressure)
{
	FRT_TEST_MEMORY_POOL();
	test::CGpuSceneWorld world;
	const SAssetId64 firstId = world.Models.AddCookedModel(TestGuid(411u), 2u);
	const SAssetId64 secondId = AddCookedModelOver(world.Models, TestGuid(412u), TestGuid(411u));
	graphics::CGpuGeometryPool& pool = world.Scene.GetGeometry();
	HAsset first;
	HAsset second;
	HAsset meshSlot;
	{
		const SAssetId64 ids[] = { firstId, secondId };
		CStreamableHandle handle = world.World().Get().Request(std::span<const SAssetId64>(ids));
		ASSERT_TRUE(handle.WaitUntilComplete(10.0));
		const TAssetPtr<graphics::SRenderModel> a = handle.Get<graphics::SRenderModel>(0u);
		const TAssetPtr<graphics::SRenderModel> b = handle.Get<graphics::SRenderModel>(1u);
		ASSERT_TRUE(a.IsReady() && b.IsReady());
		ASSERT_EQ(a->Mesh.Handle, b->Mesh.Handle) << "one mesh";
		first = a.GetSlot();
		second = b.GetSlot();
		meshSlot = a->Mesh.Handle;
		const graphics::SSceneInstance instances[] = { test::InstanceOf(a, 1u), test::InstanceOf(b, 2u) };
		ASSERT_TRUE(world.FramesUntilDrawn(std::span<const graphics::SSceneInstance>(instances), 2u));
		ASSERT_NE(pool.FindBlas(first), nullptr);
		ASSERT_EQ(pool.FindBlas(second), pool.FindBlas(first)) << "one record";
		ASSERT_EQ(world.Stats().BlasBuilt, 1u);
	}
	(void)world.Frame();   // undrawn: both entries keep their use and the record; the Pump made the models and the mesh Cached
	ASSERT_EQ(assets::detail::GetState(first), EAssetState::Cached);
	ASSERT_EQ(assets::detail::GetState(second), EAssetState::Cached);
	ASSERT_EQ(assets::detail::GetState(meshSlot), EAssetState::Cached);
	ASSERT_EQ(pool.GetSlotState(meshSlot).Uses, 2u);
	ASSERT_GT(world.Stats().BlasBytes, 0u);

	CCpuDataPool& cpu = GetCpuDataPool(world.World().Get());
	cpu.SetBudgetBytes(0u);
	(void)world.Frame();   // step 8: CpuData's walk evicts the models and the mesh
	cpu.SetBudgetBytes(512ull * 1024u * 1024u);
	EXPECT_FALSE(world.World().Table.IsLive(first));
	EXPECT_FALSE(world.World().Table.IsLive(second));
	EXPECT_FALSE(world.World().Table.IsLive(meshSlot));
	EXPECT_FALSE(pool.GetSlotState(meshSlot).bAdmitted) << "Remove forgot it, whatever its two uses";
	EXPECT_EQ(world.Stats().BlasBytes, 0u) << "the shared record went with its mesh";
	EXPECT_EQ(pool.FindBlas(first), nullptr);
	EXPECT_EQ(pool.FindBlas(second), nullptr);
	ASSERT_TRUE(test::CGpuSceneTestAccess::HasModelEntry(world.Scene, first))
		<< "the entries wait for their 600 Updates";
	ASSERT_TRUE(test::CGpuSceneTestAccess::HasModelEntry(world.Scene, second));

	const uint32 builtBefore = world.Stats().BlasBuilt;
	test::CGpuSceneTestAccess::SkipUpdates(world.Scene, 600u);
	EXPECT_EQ(world.Frame().TlasInstances, 0u) << "no instance names the freed buffers";
	EXPECT_FALSE(test::CGpuSceneTestAccess::HasModelEntry(world.Scene, first))
		<< "the rule's ReleaseBlas and RemoveGpuUse: no-ops";
	EXPECT_FALSE(test::CGpuSceneTestAccess::HasModelEntry(world.Scene, second));
	EXPECT_EQ(world.Stats().BlasBuilt, builtBefore);
	EXPECT_EQ(world.Device.GetLiveSetCount(), 0u) << "its buffers released";
	EXPECT_EQ(world.Device.GetLiveBlasCount(), 0u) << "the shared BLAS released, once";
	EXPECT_EQ(world.Device.CountOps(test::CFakeGeometryDevice::EOp::ReleaseBlas), 1u);
	EXPECT_EQ(world.Device.Violations, 0u);
}
#endif
