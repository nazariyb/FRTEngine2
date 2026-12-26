// The GpuGeometry pool under budget pressure (Graphics/Render/Scene/GpuGeometryPool.h; AssetManager-Design §8.5, §8.7; M9b
// decisions 4-8 and 14, sub-piece L). Pressure comes from a small SGpuResidencyDesc (ComputeGpuPoolBudgets' Geometry: a
// 1 MiB total whose texture share leaves geometry 0, 512 or 640 KiB; every buffer is charged whole 64 KiB ranges) and from
// Trim(Bytes, ETrimReason::Budget), never from the dev budget seam, so every case runs in Release too. Two worlds: the pool
// over Core-Test's FakeGeometryDevice and CFakeIoBackend with a slot table of the test's own (owners, ids and kept ticks of
// the test's choosing), and the GPU scene over the same device with a streamable test world holding Core's frt.Mesh,
// frt.Model and frt.Material loaders and cooked models in its catalog (Graphics/GpuSceneWorld.h). Invariants:
// - A kept version (published at zero uses) re-used by a new use writes nothing: no create, no write, the stats' published,
//   uploaded and cooked uploads unmoved.
// - The walk (TickCpu, while the pool is over budget and keeps something) releases kept versions in EvictsBefore's order -
//   the oldest kept tick first, then the fewest bytes, then the owner's id - until the pool is within its budget, and never a
//   used mesh, nor anything when nothing is kept; KeptBytes is the kept versions' charges after every step; a queued
//   version whose last use goes is unqueued and never created.
// - LRU, not FIFO: a version kept, re-used and kept again ranks by its last kept tick, after a version kept in between;
//   while re-used it is not kept, so no walk can take it.
// - Trim(Bytes) frees whole kept versions until at least Bytes are freed, or every kept one, and returns the bytes.
// - 100 seeded runs, each with its intake, use, RemoveGpuUse and report orders drawn from its seed, release the same versions
//   in the same order, a collision pair included: two transients of one Id64, equal bytes and kept tick, ordered by their
//   slot whichever the pool took in first.
// - A version the LRU released and a use asks for again is written again from the same CPU blocks, its model's BLAS built
//   once over the new buffers (the fake's build input: the new set), and a second ask builds nothing.
// - The GPU scene's pressure override (decision 7): an entry undrawn for one Update goes while the pool is over budget, and
//   stays 600 Updates while it is not; an entry drawn in the last Update keeps its use and its BLAS; the budget is read when
//   ReleaseUndrawnModels runs, after this Update's publications, so a publication that takes the pool over releases an
//   undrawn entry in that same Update. No BLAS names a kept or released version, and the walk moves no BLAS count or bytes.
// - No BLAS on a kept version (decision 6) when a drawn model's mesh changes either: its BLAS goes before the old mesh's use,
//   even when the new mesh builds none (no RT stream).
// - The order under pressure (decision 5): kept buffers first, in the pool's TickCpu, then the manager's walk over Cached
//   mesh slots; through TrimPool (dev seam) the pool's Trim first, then the walk for the rest.
// The fake device's Violations and the fake backend's ViolationCount() stay 0. How each was seen to fail is in the case's
// comment. Not in Headless, whose Core compiles no pool.
#include <gtest/gtest.h>

#include "TestCommon.h"

#if !defined(FRT_HEADLESS)
#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/FakeIoBackend.h"
#include "Graphics/FakeGeometryDevice.h"
#include "Graphics/GpuSceneTestAccess.h"
#include "Graphics/GpuSceneWorld.h"
#include "Graphics/ModelTestWorld.h"

#include "Assets/AssetId.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/EvictionOrder.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "Assets/Types/ModelType.h"
#include "BuildConfig.h"
#include "Graphics/Model.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Graphics/Render/Scene/GpuGeometryPool.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Jobs/WorkerPool.h"

using namespace frt;
using namespace frt::assets;
using frt::graphics::CGpuGeometryPool;
using frt::test::CFakeGeometryDevice;
using frt::test::CFakeIoBackend;
using frt::test::CGpuSceneTestAccess;
using frt::test::CGpuSceneWorld;
using frt::test::MakeSyntheticMesh;
using frt::test::SSyntheticMesh;
using EOp = frt::test::CFakeGeometryDevice::EOp;


namespace
{
constexpr double WaitSeconds = 10.0;
constexpr uint64 KiB = 1024u;
constexpr uint64 Range = graphics::rhi::GpuBufferPlacementAlignment;   // 64 KiB: every buffer is charged whole ranges

// A 1 MiB GPU total, no staging, the textures' share TextureShare: geometry's budget is the rest (ComputeGpuPoolBudgets).
SGpuResidencyDesc GeometryBudget (float TextureShare)
{
	SGpuResidencyDesc desc;
	desc.DeterministicGpuBudgetMB = 1u;
	desc.IoStagingMB = 0u;
	desc.GpuTextureShare = TextureShare;
	return desc;
}


// The dispatcher's chunk source: the pool's writes come from memory, so nothing resolves.
class CNoChunkSource final : public IChunkSource
{
public:
	virtual bool Resolve (const SIoChunkId& /*Id*/, SIoChunkLocation& /*Out*/) const override { return false; }
	virtual bool OpenFile (uint32 /*FileIndex*/, FString& /*OutPath*/) const override { return false; }
	virtual uint32 GetChunkCount (SAssetId64 /*Asset*/) const override { return 0u; }
};


CFakeIoBackend::SDesc FakeDesc (uint64 Seed, double MaxDelayMs)
{
	CFakeIoBackend::SDesc desc;
	desc.Seed = Seed;
	desc.MaxDelayMs = MaxDelayMs;
	return desc;
}


/**
 * The pool as the renderer sets it up, over the fake device and the fake backend (its writes report after a delay drawn
 * from Seed, up to MaxDelayMs: a seeded report order), attached with Gpu, installed; a slot table of the test's own, current,
 * whose slots are the owners (an id of the test's choosing: two slots may share one, as a collision pair does). Tick() is
 * one GPU tick, TickCpu() the pool's CPU tick (a full Pump's step 8: the walk). The destructor is the renderer's detach.
 */
class CPressurePool
{
public:
	explicit CPressurePool (const SGpuResidencyDesc& Gpu, uint64 Seed = 1u, double MaxDelayMs = 0.0)
		: Fake(FakeDesc(Seed, MaxDelayMs))
		, Dispatcher(Fake, Source, Workers, &Heap)
	{
		Table.StartUp();
		Pool.Initialize(Device);
		Fake.AttachGpuDevice(&DeviceToken);
		Pool.Attach(Dispatcher, Gpu);
		Installed.emplace(Pool);
		Render.ExternalWaits = &Waits;
#if FRT_WITH_DEV_TOOLS
		Pool.SetReportTimeoutForTest(WaitSeconds);   // a tick that must publish fails within the test's bound
#endif
	}

	~CPressurePool ()
	{
		(void)Pool.DrainForDetach(WaitSeconds);
		Installed.reset();
		Pool.ReleaseAll();
		Fake.AttachGpuDevice(nullptr);
		Dispatcher.DrainForBarrier();
		(void)Table.ShutDown();
	}

	CPressurePool (const CPressurePool&) = delete;
	CPressurePool& operator= (const CPressurePool&) = delete;

	[[nodiscard]] SSyntheticMesh Mesh (uint32 Vertices, uint32 Indices, uint32 Sections, uint32 Seed)
	{
		return MakeSyntheticMesh(Vertices, Indices, Sections, Seed, true, &Heap);
	}

	// A mesh slot named Name (id Id, or the next one), published once (ContentVersion 1), not yet admitted.
	HAsset NewSlot (FStringView Name, uint64 Id = 0u)
	{
		SSlotInit init;
		init.Id64 = SAssetId64 { Id != 0u ? Id : 1000u + ++NextId };
		init.DebugName = Name;
		init.bMapId = false;
		const HAsset slot = Table.CreateSlot(init);
		EXPECT_TRUE(slot.IsValid());
		(void)Table.BumpContentVersion(slot);
		return slot;
	}

	// Slot's mesh admitted as a mesh type admits it.
	void Admit (HAsset Slot, FStringView Name, const SSyntheticMesh& Mesh, bool bTransient = false)
	{
		SGeometryStreams streams = Mesh.Streams;
		streams.bTransient = bTransient;
		streams.DebugName = Name;
		Pool.Admit(Slot, SIssueOrder { ++NextOrder, 0u }, streams);
	}

	HAsset AddMesh (FStringView Name, const SSyntheticMesh& Mesh, uint64 Id = 0u, bool bTransient = false)
	{
		const HAsset slot = NewSlot(Name, Id);
		Admit(slot, Name, Mesh, bTransient);
		return slot;
	}

	void Tick ()
	{
		++Frame;
		Render.FrameNumber = Frame;
		Pool.TickGpu(SResidencyContext { Frame, false, 120u }, Render);
		Waits.clear();
	}

	void TickCpu () { Pool.TickCpu(SResidencyContext { Frame + 1u, false, 120u }); }

	// The sum of the kept versions' charges, by their slot states: what KeptBytes must be after every step ([41]).
	[[nodiscard]] uint64 SumKept (std::initializer_list<HAsset> Meshes) const
	{
		uint64 bytes = 0u;
		for (const HAsset mesh : Meshes)
		{
			const SGeometryPoolSlotState state = Pool.GetSlotState(mesh);
			bytes += state.bKept ? state.Bytes : 0u;
		}
		return bytes;
	}

	// Declared first, destroyed last: every block goes back into it. The fake comes before any block (liveness).
	CAssetHeap Heap;
	CFakeIoBackend Fake;
	CSlotTable Table { 4096u };
	jobs::CWorkerPool Workers { jobs::SWorkerPoolDesc { .ThreadCount = 1u, .Name = "FRT GeometryPressureTest" } };
	CNoChunkSource Source;
	CIoDispatcher Dispatcher;
	CFakeGeometryDevice Device;
	CGpuGeometryPool Pool;
	std::optional<CScopedGeometryPool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	uint64 Frame = 0u;
	uint64 NextId = 0u;
	uint64 NextOrder = 0u;
	int DeviceToken = 0;
};


void ExpectClean (const CPressurePool& World)
{
	EXPECT_EQ(World.Device.Violations, 0u);
	EXPECT_EQ(World.Device.PublishedBeforeFence, 0u);
	EXPECT_EQ(World.Device.CountWritesAfterRelease(), 0u);
	EXPECT_EQ(World.Fake.ViolationCount(), 0u);
}

std::vector<FString> Names (std::initializer_list<const char*> List)
{
	std::vector<FString> names;
	for (const char* name : List)
	{
		names.push_back(FString(name));
	}
	return names;
}

// ---- The GPU scene world's helpers ----

// A cooked model of Quads quads (its mesh three 64 KiB ranges, 192 KiB, while Quads stays small) Ready in World, its handle
// kept in Handles; N picks its GUID.
assets::TAssetPtr<graphics::SRenderModel> LoadModel (
	CGpuSceneWorld& World,
	std::vector<CStreamableHandle>& Handles,
	uint32 N,
	uint32 Quads = 1u)
{
	const SAssetId64 id = World.Models.AddCookedModel(test::TestGuid(300u + N), Quads);
	CStreamableHandle& handle = Handles.emplace_back(World.World().Get().Request(std::span<const SAssetId64>(&id, 1u)));
	EXPECT_TRUE(handle.WaitUntilComplete(WaitSeconds));
	return handle.Get<graphics::SRenderModel>(0u);
}

// As LoadModel, but the model's mesh has no RT stream, as a cook for a target without an RHI writes it (RtLayout None, no
// flag, no RtVertices chunk): its buffers publish with their sections, and no BLAS record is made over them.
assets::TAssetPtr<graphics::SRenderModel> LoadModelWithoutRtStream (
	CGpuSceneWorld& World,
	std::vector<CStreamableHandle>& Handles,
	uint32 N)
{
	test::CModelTestWorld& models = World.Models;
	const SGuid guid = test::TestGuid(300u + N);
	const SAssetId64 modelId = MakeAssetId64(SAssetId { guid, 0u });
	const SAssetId64 meshId = MakeAssetId64(SAssetId { guid, MakeSubId(FlatMeshLabel) });
	SCookedModel model;
	model.Imports = { { guid, MakeSubId(FlatMeshLabel) } };
	model.MeshImport = 0u;
	std::vector<uint8> modelHeader;
	EXPECT_TRUE(WriteCookedModel(model, modelHeader));
	SCookedMesh mesh;
	mesh.VertexCount = 4u;
	mesh.IndexCount = 6u;
	mesh.RtLayout = ERtVertexLayout::None;
	mesh.Flags = 0u;
	graphics::SMeshSection& section = mesh.Sections.emplace_back();
	section.IndexCount = mesh.IndexCount;
	section.VertexCount = mesh.VertexCount;
	std::vector<uint8> meshHeader;
	EXPECT_TRUE(WriteCookedMesh(mesh, meshHeader));
	std::vector<FString> chunks = test::CModelTestWorld::CookedQuadsChunks(1u);   // Header, Vertices, Indices, RtVertices
	chunks[0] = test::CModelTestWorld::ChunkText(meshHeader);
	chunks.pop_back();
	models.World.AddAsset(
		meshId, models.MeshIndex, chunks, EChunkCodec::None, assets::detail::FindRefTypeId(MeshTypeName));
	models.World.AddAsset(
		modelId, models.ModelIndex, { test::CModelTestWorld::ChunkText(modelHeader) }, EChunkCodec::None,
		assets::detail::FindRefTypeId(ModelTypeName));
	models.World.Catalog.AddHardDependency(modelId, meshId);
	CStreamableHandle& handle =
		Handles.emplace_back(World.World().Get().Request(std::span<const SAssetId64>(&modelId, 1u)));
	EXPECT_TRUE(handle.WaitUntilComplete(WaitSeconds));
	return handle.Get<graphics::SRenderModel>(0u);
}

graphics::SSceneInstance Instance (const assets::TAssetPtr<graphics::SRenderModel>& Model)
{
	return test::InstanceOf(Model, Model.GetSlot().Index + 1u);
}

std::vector<graphics::SSceneInstance> Instances (
	std::initializer_list<const assets::TAssetPtr<graphics::SRenderModel>*> Models)
{
	std::vector<graphics::SSceneInstance> instances;
	for (const assets::TAssetPtr<graphics::SRenderModel>* model : Models)
	{
		instances.push_back(Instance(*model));
	}
	return instances;
}

HAsset MeshOf (const assets::TAssetPtr<graphics::SRenderModel>& Model)
{
	return Model.IsReady() ? Model->Mesh.Handle : HAsset {};
}

// Model has its entry, a GPU use of its mesh and its BLAS - or, when bReleased, none of them: no entry, and no BLAS record
// (FindBlas null: decision 6, a kept or released version has none).
::testing::AssertionResult HoldsEntry (
	const CGpuSceneWorld& World,
	const assets::TAssetPtr<graphics::SRenderModel>& Model)
{
	const HAsset slot = Model.GetSlot();
	if (!CGpuSceneTestAccess::HasModelEntry(World.Scene, slot))
	{
		return ::testing::AssertionFailure() << "no entry for model slot " << slot.Index;
	}
	if (!CGpuSceneTestAccess::ModelEntry(World.Scene, slot).bMeshUsed
		|| World.Scene.GetGeometry().FindBlas(slot) == nullptr)
	{
		return ::testing::AssertionFailure() << "model slot " << slot.Index << "'s entry lacks its use or its BLAS";
	}
	return ::testing::AssertionSuccess();
}

::testing::AssertionResult ReleasedEntry (
	const CGpuSceneWorld& World,
	const assets::TAssetPtr<graphics::SRenderModel>& Model)
{
	const HAsset slot = Model.GetSlot();
	if (CGpuSceneTestAccess::HasModelEntry(World.Scene, slot))
	{
		return ::testing::AssertionFailure() << "model slot " << slot.Index << " still has its entry";
	}
	if (World.Scene.GetGeometry().FindBlas(slot) != nullptr)
	{
		return ::testing::AssertionFailure() << "model slot " << slot.Index << " still names a BLAS";
	}
	return ::testing::AssertionSuccess();
}
}


// ---------------- The pool's LRU ----------------

// Decision 4: a kept version re-used writes nothing. Seen failing at M9a's code, which released the buffers at zero uses and
// wrote them again (a second create and write).
TEST(GeometryBudgetPressureTest, AKeptVersionReUsedWritesNothing)
{
	CPressurePool world(SGpuResidencyDesc {});
	const SSyntheticMesh a = world.Mesh(100u, 300u, 1u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	const SGeometryPoolStats before = world.Pool.GetStats();
	world.Pool.RemoveGpuUse(mesh);
	ASSERT_TRUE(world.Pool.GetSlotState(mesh).bKept);
	world.Tick();
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	const SGeometryPoolStats after = world.Pool.GetStats();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 1u) << "no create";
	EXPECT_EQ(world.Device.CountOps(EOp::Publish), 1u) << "no second publication";
	EXPECT_EQ(world.Device.CountOps(EOp::Release), 0u);
	EXPECT_EQ(after.Published, before.Published);
	EXPECT_EQ(after.UploadedBytes, before.UploadedBytes) << "no write";
	EXPECT_EQ(after.UploadsCooked, before.UploadsCooked);
	EXPECT_EQ(after.KeptBytes, 0u) << "re-used: out of the kept set";
	EXPECT_TRUE(world.Pool.GetSlotState(mesh).bPublished);
	ExpectClean(world);
}

// Decision 5's walk: over budget (512 KiB), the kept versions go in EvictsBefore's order - the oldest kept tick, then the
// fewest bytes, then the id (K3b's id is the lower though its slot came later) - until the pool is within its budget; a used
// mesh is never released, nor anything once nothing is kept (over budget all the same); a queued version whose last use went
// is unqueued and never created. KeptBytes follows every step. Seen failing: at M9a's code nothing was kept (each last use
// released at once); with the walk's sort by kept tick alone (the bytes key dropped), K2a went before K2b.
TEST(
	GeometryBudgetPressureTest,
	TheWalkReleasesKeptVersionsOldestFirstThenFewestBytesThenIdUntilWithinBudgetAndNeverAUsedOne)
{
	CPressurePool world(GeometryBudget(0.5f));
	ASSERT_EQ(world.Pool.GetBudgetBytes(), 512u * KiB);
	const SSyntheticMesh little = world.Mesh(100u, 300u, 1u, 1u);   // 7200 + 1200 + 2800 bytes: three ranges, 192 KiB
	const SSyntheticMesh big = world.Mesh(1000u, 3000u, 2u, 2u);    // 72000 + 12000 + 28000 bytes: four ranges, 256 KiB
	const HAsset u = world.AddMesh("U", little);
	const HAsset k1 = world.AddMesh("K1", little);
	const HAsset k2a = world.AddMesh("K2a", big);
	const HAsset k2b = world.AddMesh("K2b", little);
	const HAsset k3a = world.AddMesh("K3a", little, 100u);
	const HAsset k3b = world.AddMesh("K3b", little, 50u);
	const HAsset q = world.AddMesh("Q", little);
	const auto kept = [&] { return world.SumKept({ u, k1, k2a, k2b, k3a, k3b, q }); };
	for (const HAsset mesh : { u, k1, k2a, k2b, k3a, k3b })
	{
		world.Pool.AddGpuUse(mesh);
	}
	world.Tick();   // TickSerial 2: all six published
	ASSERT_EQ(world.Pool.GetResidentBytes(), 5u * 3u * Range + 4u * Range);
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, 0u);

	world.Pool.RemoveGpuUse(k1);   // kept at 2
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, kept());
	EXPECT_EQ(kept(), 3u * Range);
	world.Tick();
	world.Pool.RemoveGpuUse(k2a);   // kept at 3
	world.Pool.RemoveGpuUse(k2b);
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, kept());
	world.Tick();
	world.Pool.RemoveGpuUse(k3a);   // kept at 4
	world.Pool.RemoveGpuUse(k3b);
	world.Pool.AddGpuUse(q);
	world.Pool.RemoveGpuUse(q);   // queued, then unqueued
	EXPECT_FALSE(world.Pool.GetSlotState(q).bQueued);
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, kept());
	EXPECT_EQ(world.Pool.GetSlotState(k1).KeptTick, 2u);
	EXPECT_EQ(world.Pool.GetSlotState(k2b).KeptTick, 3u);
	EXPECT_EQ(world.Pool.GetSlotState(k3b).KeptTick, 4u);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 1216u * KiB) << "kept versions stay charged";
	EXPECT_EQ(world.Device.CountOps(EOp::Release), 0u);

	world.TickCpu();
	EXPECT_EQ(world.Pool.GetResidentBytes(), 384u * KiB) << "within the budget: no more than it asks for";
	EXPECT_EQ(world.Pool.GetStats().LruReleases, 4u);
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, kept());
	EXPECT_EQ(kept(), 3u * Range) << "K3a alone stays kept";
	EXPECT_TRUE(world.Pool.GetSlotState(k3a).bKept);
	EXPECT_TRUE(world.Pool.GetSlotState(u).bPublished) << "a used mesh is never released";
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Release), Names({ "K1", "K2b", "K2a", "K3b" }));
	EXPECT_EQ(world.Device.NamesOf(EOp::Create), Names({ "U", "K1", "K2a", "K2b", "K3a", "K3b" })) << "Q never created";

	// Over budget with used meshes alone: the walk takes K3a, then stops with nothing kept; U, V and W stay.
	const HAsset v = world.AddMesh("V", big);
	const HAsset w = world.AddMesh("W", little);
	world.Pool.AddGpuUse(v);
	world.Pool.AddGpuUse(w);
	world.Tick();
	ASSERT_EQ(world.Pool.GetResidentBytes(), 832u * KiB);
	world.TickCpu();
	EXPECT_EQ(world.Pool.GetStats().LruReleases, 5u);
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, 0u);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 640u * KiB) << "over budget, and nothing kept to release";
	world.TickCpu();
	EXPECT_EQ(world.Pool.GetStats().LruReleases, 5u);
	for (const HAsset used : { u, v, w })
	{
		EXPECT_TRUE(world.Pool.GetSlotState(used).bPublished) << "a used mesh is never released";
	}
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Release), Names({ "K1", "K2b", "K2a", "K3b", "K3a" }));
	ExpectClean(world);
}

// LRU, not FIFO ([41]): X kept at t1, re-used at t2 (out of the kept set: not kept, so no walk can take it) and kept again
// at t3 ranks by t3, after Y kept at t2; the first Trim takes Y, the second X. Seen failing with the kept tick kept from the
// first RemoveGpuUse (FIFO): X went first.
TEST(GeometryBudgetPressureTest, AVersionKeptReUsedAndKeptAgainRanksByItsLastKeptTick)
{
	CPressurePool world(SGpuResidencyDesc {});
	const SSyntheticMesh little = world.Mesh(100u, 300u, 1u, 1u);
	const HAsset x = world.AddMesh("X", little);
	const HAsset y = world.AddMesh("Y", little);
	const auto kept = [&] { return world.SumKept({ x, y }); };
	world.Pool.AddGpuUse(x);
	world.Pool.AddGpuUse(y);
	world.Tick();                 // TickSerial 2
	world.Pool.RemoveGpuUse(x);   // t1 = 2
	EXPECT_EQ(world.Pool.GetSlotState(x).KeptTick, 2u);
	world.Tick();                 // 3
	world.Pool.RemoveGpuUse(y);   // t2 = 3
	world.Pool.AddGpuUse(x);      // re-used at t2
	EXPECT_FALSE(world.Pool.GetSlotState(x).bKept) << "a re-used version is no candidate";
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, kept());
	EXPECT_EQ(kept(), 3u * Range) << "Y alone";
	world.Tick();                 // 4
	world.Pool.RemoveGpuUse(x);   // t3 = 4
	EXPECT_EQ(world.Pool.GetSlotState(x).KeptTick, 4u) << "its last kept tick";
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, kept());

	EXPECT_EQ(world.Pool.Trim(1u, ETrimReason::Budget), 3u * Range);
	EXPECT_FALSE(world.Pool.GetSlotState(y).bPublished) << "Y, kept at t2, first";
	EXPECT_TRUE(world.Pool.GetSlotState(x).bKept);
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, kept());
	EXPECT_EQ(world.Pool.Trim(1u, ETrimReason::Budget), 3u * Range);
	EXPECT_FALSE(world.Pool.GetSlotState(x).bPublished);
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, 0u);
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Release), Names({ "Y", "X" }));
	ExpectClean(world);
}

// Trim(Bytes) frees whole kept versions, lowest rank first, until at least Bytes are freed, or every kept version, and
// returns the bytes; with nothing kept it frees nothing. Seen failing at S0's Trim, which returned 0.
TEST(GeometryBudgetPressureTest, TrimFreesAtLeastItsBytesOrEverythingKept)
{
	CPressurePool world(SGpuResidencyDesc {});
	const SSyntheticMesh little = world.Mesh(100u, 300u, 1u, 1u);
	const SSyntheticMesh big = world.Mesh(1000u, 3000u, 2u, 2u);
	const HAsset a = world.AddMesh("A", little);
	const HAsset b = world.AddMesh("B", big);
	const HAsset c = world.AddMesh("C", little);
	const HAsset used = world.AddMesh("Used", little);
	for (const HAsset mesh : { a, b, c, used })
	{
		world.Pool.AddGpuUse(mesh);
	}
	world.Tick();
	for (const HAsset mesh : { a, b, c })
	{
		world.Pool.RemoveGpuUse(mesh);   // one kept tick: A and C (192 KiB) before B (256 KiB)
	}
	EXPECT_EQ(world.Pool.Trim(1u, ETrimReason::Budget), 3u * Range) << "one whole version for a byte";
	EXPECT_EQ(world.Pool.Trim(3u * Range + 1u, ETrimReason::Budget), 3u * Range + 4u * Range)
		<< "at least the bytes asked";
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, 0u);
	EXPECT_EQ(world.Pool.Trim(~0ull, ETrimReason::Budget), 0u) << "nothing kept is left";
	EXPECT_TRUE(world.Pool.GetSlotState(used).bPublished);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 3u * Range);
	EXPECT_EQ(world.Pool.GetStats().LruReleases, 3u);
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Release), Names({ "A", "C", "B" }));
	ExpectClean(world);
}


namespace
{
// Fisher-Yates over Items, its draws a splitmix64 stream advanced in State: an order of the seed's own, the same on every
// standard library.
void ShuffleBySeed (std::vector<HAsset>& Items, uint64& State)
{
	for (size_t i = Items.size(); i > 1u; --i)
	{
		State += 0x9E3779B97F4A7C15ull;
		uint64 z = State;
		z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ull;
		z = (z ^ (z >> 27u)) * 0x94D049BB133111EBull;
		z ^= z >> 31u;
		std::swap(Items[i - 1u], Items[static_cast<size_t>(z % i)]);
	}
}
}


// 100 seeded runs ([52]): what the release order must not depend on is drawn from the seed - the pool's intake order (its
// write order and the insertion order of its entry map, which the walk collects its candidates from), the use order, the
// order of each tick's RemoveGpuUse calls, and the order the writes report in - and every run releases the same versions in
// the same order: kept ticks are counts, the walk's ranks are unique. A collision pair included: two transients of one Id64
// (registered apart, M9b decision 19), of equal bytes and kept tick, ordered by their slot, whichever the pool took in first
// (both orders occur over the seeds). The budget is 0, so the TickCpu releases every kept version. Seen failing with the slot
// keys dropped from the rank: seed 1 passed (its draws happened to leave the pair in slot order), seed 2 released Pair 2
// before Pair 1; with the bytes key dropped, seed 1 released K2 before K1.
TEST(
	GeometryBudgetPressureTest,
	SeededRunsWithRandomIntakeUseAndReportOrdersReleaseTheSameSequenceACollisionPairIncluded)
{
	uint32 pairTwoFirst = 0u;   // runs whose pool took Pair 2's mesh in before Pair 1's
	for (uint64 seed = 1u; seed <= 100u; ++seed)
	{
		CPressurePool world(GeometryBudget(1.0f), seed, 0.2);
		ASSERT_EQ(world.Pool.GetBudgetBytes(), 0u);
		const SSyntheticMesh little = world.Mesh(100u, 300u, 1u, 1u);
		const SSyntheticMesh big = world.Mesh(1000u, 3000u, 2u, 2u);
		const HAsset k1 = world.NewSlot("K1", 70u);
		const HAsset k2 = world.NewSlot("K2", 60u);
		const HAsset pairOne = world.NewSlot("Pair 1", 50u);
		const HAsset k3 = world.NewSlot("K3", 40u);
		const HAsset pairTwo = world.NewSlot("Pair 2", 50u);
		ASSERT_EQ(world.Table.GetId64(pairOne), world.Table.GetId64(pairTwo)) << "one Id64";
		ASSERT_LT(pairOne.Index, pairTwo.Index);
		const auto nameOf = [&] (HAsset Mesh) -> FStringView
		{
			return Mesh == k1 ? FStringView("K1")
				: Mesh == k2 ? FStringView("K2")
				: Mesh == k3 ? FStringView("K3")
				: Mesh == pairOne ? FStringView("Pair 1")
				: FStringView("Pair 2");
		};
		uint64 state = seed;
		std::vector<HAsset> intake { k1, k2, pairOne, k3, pairTwo };
		ShuffleBySeed(intake, state);
		for (const HAsset mesh : intake)
		{
			world.Admit(mesh, nameOf(mesh), mesh == k2 ? big : little, mesh == pairOne || mesh == pairTwo);
		}
		pairTwoFirst +=
			std::find(intake.begin(), intake.end(), pairTwo) < std::find(intake.begin(), intake.end(), pairOne)
				? 1u
				: 0u;
		std::vector<HAsset> uses = intake;
		ShuffleBySeed(uses, state);
		for (const HAsset mesh : uses)
		{
			world.Pool.AddGpuUse(mesh);
		}
		world.Tick();
		std::vector<HAsset> going { k1, k2 };   // kept at TickSerial 2
		ShuffleBySeed(going, state);
		for (const HAsset mesh : going)
		{
			world.Pool.RemoveGpuUse(mesh);
		}
		world.Tick();
		going = { k3, pairOne, pairTwo };   // kept at TickSerial 3
		ShuffleBySeed(going, state);
		for (const HAsset mesh : going)
		{
			world.Pool.RemoveGpuUse(mesh);
		}
		world.TickCpu();
		world.Tick();
		// The first tick's pair: K1 (fewer bytes) before K2; then K3 (the lower id) and the pair in slot order.
		ASSERT_EQ(world.Device.NamesOf(EOp::Release), Names({ "K1", "K2", "K3", "Pair 1", "Pair 2" }))
			<< "seed " << seed;
		EXPECT_EQ(world.Pool.GetStats().LruReleases, 5u) << "seed " << seed;
		ExpectClean(world);
	}
	EXPECT_GT(pairTwoFirst, 0u) << "no seed took Pair 2's mesh in first";
	EXPECT_LT(pairTwoFirst, 100u) << "no seed took Pair 1's mesh in first";
}

// Re-use after release ([44]): the LRU released the version; a use writes it again, from the same CPU blocks (the version's
// streams still hold them: no new block), and its model's BLAS is built once over the new buffers (the fake's build input is
// the new set) - a second ask builds nothing. Seen failing with S0's Trim (releasing nothing): the use re-used the old set,
// no new buffers, no new BLAS.
TEST(
	GeometryBudgetPressureTest,
	AVersionTheLruReleasedIsWrittenAgainFromTheSameBlocksAndItsModelsBlasBuiltOnceOverTheNewBuffers)
{
	CPressurePool world(SGpuResidencyDesc {});
	const SSyntheticMesh a = world.Mesh(100u, 300u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	const HAsset model =
		world.Table.CreateSlot(SSlotInit { .Id64 = SAssetId64 { 9u }, .DebugName = "Model A", .bMapId = false });
	std::vector<uint8> opaque(2u, uint8 { 1u });
	graphics::SBlasInputs inputs;
	inputs.Mesh = mesh;
	inputs.OpaqueSections = opaque;
	inputs.OpacitySignature = 1u;
	inputs.DebugName = "Model A";
	// The GPU scene's Update for the model (M9b decision 16): its record asked for, the queue served, its BLAS read.
	const auto blas = [&world, model, &inputs] ()
	{
		(void)world.Pool.EnsureBlas(model, inputs, world.Render);
		world.Pool.ServeBlasQueue(world.Render);
		return world.Pool.FindBlas(model);
	};
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	ASSERT_NE(blas(), nullptr);
	const uint32 firstSet = world.Pool.GetBuffers(mesh)->Gpu.Index;
	EXPECT_EQ(a.Streams.Vertices.Block.GetRefCount(), 3u) << "the test's span, the version's and the published view's";

	// The GPU scene's order (decision 6): the model's BLAS, then its use; then the LRU.
	world.Pool.ReleaseBlas(model);
	world.Pool.RemoveGpuUse(mesh);
	EXPECT_EQ(world.Pool.Trim(1u, ETrimReason::Budget), 3u * Range);
	EXPECT_EQ(a.Streams.Vertices.Block.GetRefCount(), 2u) << "the version keeps its CPU blocks";
	world.Tick();

	world.Pool.AddGpuUse(mesh);
	world.Tick();
	const graphics::SGeometryBuffers* const buffers = world.Pool.GetBuffers(mesh);
	ASSERT_NE(buffers, nullptr);
	EXPECT_NE(buffers->Gpu.Index, firstSet) << "new buffers";
	EXPECT_EQ(a.Streams.Vertices.Block.GetRefCount(), 3u)
		<< "written again from the same blocks: no other block holds the bytes";
	const CFakeGeometryDevice::SBufferSet& set = world.Device.Sets[buffers->Gpu.Index];
	EXPECT_TRUE(set.AtPublish[0] == a.VertexBytes);
	EXPECT_TRUE(set.AtPublish[1] == a.IndexBytes);
	EXPECT_TRUE(set.AtPublish[2] == a.RtVertexBytes);
	const uint32 built = world.Pool.GetStats().BlasBuilt;
	ASSERT_NE(blas(), nullptr);
	EXPECT_EQ(world.Pool.GetStats().BlasBuilt, built + 1u) << "built once over the new buffers";
	EXPECT_EQ(world.Device.Blases.back().Set, buffers->Gpu.Index) << "the build's input: the new set";
	ASSERT_NE(blas(), nullptr);
	EXPECT_EQ(world.Pool.GetStats().BlasBuilt, built + 1u) << "a second ask builds nothing";
	world.Pool.ReleaseBlas(model);
	ExpectClean(world);
}


// ---------------- The GPU scene's pressure override (decision 7) ----------------

// A 640 KiB budget: three cooked models' meshes (192 KiB each) fit, four do not. An entry undrawn for one Update stays 600
// Updates while the pool is within its budget and goes in its 601st; drawn again, its kept buffers are re-used. With the pool
// over budget (D's publication), an entry drawn in the last Update keeps its use and its BLAS, and one undrawn for one
// Update goes at the end of that Update - its BLAS, then its use, so its buffers are kept with no BLAS (decision 6) - and the
// next Pump's walk releases them, moving no BLAS count or bytes. The budget is read when ReleaseUndrawnModels runs: E's
// publication in an Update takes the pool over, and D, undrawn in that Update alone, goes in it. Seen failing: with the
// override removed (UndrawnModelFrames always), C kept its entry through step 5 and D through step 7.
TEST(
	GeometryBudgetPressureTest,
	OverBudgetAnEntryUndrawnForOneUpdateGoesWhileOneDrawnStaysAndTheBudgetIsReadAfterThePublications)
{
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world(GeometryBudget(0.375f));
	ASSERT_EQ(world.Scene.GetGeometry().GetBudgetBytes(), 640u * KiB);
	std::vector<CStreamableHandle> handles;
	const auto a = LoadModel(world, handles, 1u);
	const auto b = LoadModel(world, handles, 2u);
	const auto c = LoadModel(world, handles, 3u);
	const auto d = LoadModel(world, handles, 4u);
	const auto e = LoadModel(world, handles, 5u);
	ASSERT_TRUE(a.IsReady() && b.IsReady() && c.IsReady() && d.IsReady() && e.IsReady());
	CGpuGeometryPool& pool = world.Scene.GetGeometry();

	// 1. Three drawn: 576 KiB, within the budget.
	ASSERT_TRUE(world.FramesUntilDrawn(Instances({ &a, &b, &c }), 3u));
	ASSERT_EQ(pool.GetResidentBytes(), 576u * KiB);
	const uint32 uploads = world.Stats().UploadsCooked;

	// 2. C undrawn: within the budget it keeps its entry for 600 Updates and goes in the 601st, its buffers kept.
	EXPECT_EQ(world.Frame(Instances({ &a, &b })).TlasInstances, 2u);
	EXPECT_TRUE(HoldsEntry(world, c)) << "undrawn for one Update, within the budget";
	CGpuSceneTestAccess::SkipUpdates(world.Scene, 598u);
	(void)world.Frame(Instances({ &a, &b }));
	EXPECT_TRUE(HoldsEntry(world, c)) << "undrawn for 600 Updates, within the budget";
	(void)world.Frame(Instances({ &a, &b }));
	EXPECT_TRUE(ReleasedEntry(world, c)) << "the 601st";
	EXPECT_TRUE(pool.GetSlotState(MeshOf(c)).bKept);
	EXPECT_EQ(world.Stats().KeptBytes, 3u * Range);

	// 3. Drawn again: its kept buffers re-used, no upload.
	EXPECT_EQ(world.Frame(Instances({ &a, &b, &c })).TlasInstances, 3u);
	EXPECT_TRUE(HoldsEntry(world, c));
	EXPECT_EQ(world.Stats().UploadsCooked, uploads);

	// 4. D drawn too: its publication takes the pool over budget (768 KiB); every entry drawn in this Update stays.
	EXPECT_EQ(world.Frame(Instances({ &a, &b, &c, &d })).TlasInstances, 4u);
	ASSERT_TRUE(IsOverBudget(pool));
	for (const auto* model : { &a, &b, &c, &d })
	{
		EXPECT_TRUE(HoldsEntry(world, *model)) << "drawn in the last Update: its use and its BLAS stay";
	}

	// 5. C undrawn for one Update, over budget: it goes at the end of that Update; its buffers are kept, with no BLAS.
	EXPECT_EQ(world.Frame(Instances({ &a, &b, &d })).TlasInstances, 3u);
	EXPECT_TRUE(ReleasedEntry(world, c)) << "over budget: one undrawn Update is enough";
	EXPECT_TRUE(pool.GetSlotState(MeshOf(c)).bKept);
	for (const auto* model : { &a, &b, &d })
	{
		EXPECT_TRUE(HoldsEntry(world, *model));
	}

	// 6. The next Pump's walk releases C's kept buffers; it moves no BLAS count or bytes.
	const uint64 blasBytes = world.Stats().BlasBytes;
	const uint32 liveBlases = world.Device.GetLiveBlasCount();
	world.World().Pump();
	EXPECT_EQ(world.Stats().LruReleases, 1u);
	EXPECT_FALSE(pool.GetSlotState(MeshOf(c)).bPublished);
	EXPECT_EQ(pool.GetResidentBytes(), 576u * KiB);
	EXPECT_EQ(world.Stats().BlasBytes, blasBytes) << "the walk releases no BLAS: no kept version has one";
	EXPECT_EQ(world.Device.GetLiveBlasCount(), liveBlases);

	// 7. E drawn, D not: within the budget when the Update starts (576 KiB), E's publication takes it over (768 KiB), and D,
	// undrawn in this Update alone, goes in it.
	EXPECT_EQ(world.Frame(Instances({ &a, &b, &e })).TlasInstances, 3u);
	EXPECT_TRUE(ReleasedEntry(world, d)) << "the budget read after this Update's publications";
	EXPECT_TRUE(pool.GetSlotState(MeshOf(d)).bKept);
	EXPECT_EQ(world.Stats().KeptBytes, 3u * Range);
	world.World().Pump();
	EXPECT_EQ(world.Stats().LruReleases, 2u);
	EXPECT_FALSE(IsOverBudget(pool));
	EXPECT_EQ(world.Device.Violations, 0u);
}


// ---------------- No BLAS on a kept version (decision 6) ----------------

// A drawn model whose payload comes to name another mesh (a model reload's swap) releases its BLAS before its old mesh's use,
// as ReleaseUndrawnModels does, so the old mesh, kept now, has no BLAS record, whatever the new mesh builds: here it publishes
// its sections but has no RT stream, so EnsureModel builds nothing over it (the model is drawn in raster, an inactive TLAS
// instance: M9b decision 17, sub-piece K2; before K2 it was no instance). The LRU then
// releases the kept buffers. Seen failing at L's first code, which dropped the old mesh's use alone: the model's record over
// the kept mesh stayed (FindBlas non-null, its bytes still counted), and the LRU's release of that mesh would then hit
// decision 6's assertion (assertion builds) or leave the record over released buffers (Release).
TEST(GeometryBudgetPressureTest, AModelWhoseMeshChangesReleasesItsBlasBeforeTheOldMeshsUseSoTheKeptVersionHasNone)
{
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world;
	std::vector<CStreamableHandle> handles;
	const auto a = LoadModel(world, handles, 21u);
	const auto noRt = LoadModelWithoutRtStream(world, handles, 22u);
	ASSERT_TRUE(a.IsReady() && noRt.IsReady());
	CGpuGeometryPool& pool = world.Scene.GetGeometry();
	const HAsset meshA = MeshOf(a);
	ASSERT_TRUE(world.FramesUntilDrawn(Instances({ &a }), 1u));
	ASSERT_NE(pool.FindBlas(a.GetSlot()), nullptr);
	ASSERT_GT(world.Stats().BlasBytes, 0u);

	// A's slot drawn with the other payload: its mesh moves to one with no RT stream.
	graphics::SSceneInstance swapped = Instance(a);
	swapped.Model = noRt.Get();
	const CGpuSceneTestAccess::SModelUpdate update = world.Frame({ swapped });
	EXPECT_EQ(update.TlasInstances, 1u) << "drawn in raster";
	EXPECT_EQ(update.InactiveInstances, 1u)
		<< "a mesh with no RT stream builds no BLAS: an inactive TLAS instance (M9b decision 17)";
	EXPECT_TRUE(pool.GetSlotState(MeshOf(noRt)).bPublished) << "its sections published";
	EXPECT_EQ(CGpuSceneTestAccess::ModelEntry(world.Scene, a.GetSlot()).Mesh, MeshOf(noRt));
	ASSERT_TRUE(pool.GetSlotState(meshA).bKept) << "A's mesh lost its last use";
	ASSERT_EQ(pool.FindBlas(a.GetSlot()), nullptr) << "the model's BLAS over its old mesh went before that mesh's use";
	EXPECT_EQ(world.Stats().BlasBytes, 0u);

	// The LRU releases the kept buffers: no BLAS named them.
	EXPECT_EQ(pool.Trim(1u, ETrimReason::Budget), 3u * Range);
	EXPECT_EQ(world.Stats().LruReleases, 1u);
	EXPECT_FALSE(pool.GetSlotState(meshA).bPublished);
	(void)world.Frame({ swapped });
	EXPECT_EQ(world.Device.Violations, 0u);
}


// ---------------- The order under GpuGeometry pressure (decision 5) ----------------


namespace
{
/**
 * A 640 KiB budget and, within it: A drawn; B's entry gone by the 600-Update rule a Update before C's (B kept at the older
 * tick), B's model held, so its mesh is Ready; C's model let go, so C's model and mesh are Cached, its mesh's buffers kept.
 * 576 KiB charged, KeptBytes 384 KiB.
 */
struct SOrderWorld
{
	explicit SOrderWorld (CGpuSceneWorld& InWorld)
		: World(InWorld)
	{
		A = LoadModel(World, Handles, 11u);
		B = LoadModel(World, Handles, 12u);
		C = LoadModel(World, Handles, 13u);
		EXPECT_TRUE(World.FramesUntilDrawn(Instances({ &A, &B, &C }), 3u));
		(void)World.Frame(Instances({ &A, &C }));   // B's last draw was the Update before
		CGpuSceneTestAccess::SkipUpdates(World.Scene, 599u);
		(void)World.Frame(Instances({ &A }));
		EXPECT_TRUE(ReleasedEntry(World, B)) << "B's 601st undrawn Update";
		EXPECT_TRUE(HoldsEntry(World, C));
		(void)World.Frame(Instances({ &A }));
		EXPECT_TRUE(ReleasedEntry(World, C)) << "C's, one Update later";
		MeshB = MeshOf(B);
		MeshC = MeshOf(C);
		ModelC = C.GetSlot();
		C.Reset();
		Handles[2].Release();
		World.World().Pump();   // step 1: C's model Cached, then its mesh
		EXPECT_EQ(assets::detail::GetState(ModelC), EAssetState::Cached);
		EXPECT_EQ(assets::detail::GetState(MeshC), EAssetState::Cached);
		const CGpuGeometryPool& pool = World.Scene.GetGeometry();
		EXPECT_LT(pool.GetSlotState(MeshB).KeptTick, pool.GetSlotState(MeshC).KeptTick);
		EXPECT_EQ(pool.GetResidentBytes(), 576u * KiB);
		EXPECT_EQ(pool.GetStats().KeptBytes, 384u * KiB);
	}

	CGpuSceneWorld& World;
	std::vector<CStreamableHandle> Handles;
	assets::TAssetPtr<graphics::SRenderModel> A;
	assets::TAssetPtr<graphics::SRenderModel> B;
	assets::TAssetPtr<graphics::SRenderModel> C;
	HAsset MeshB;
	HAsset MeshC;
	HAsset ModelC;
};
}


// Pump step 8 under GpuGeometry pressure: the pool's TickCpu releases kept buffers first, least recently used first (B),
// and stops within the budget, so the manager's walk leaves C's Cached mesh slot alone; when releasing every kept version is
// not enough, the walk evicts the Cached mesh slot after its buffers went to the LRU. Seen failing with S0's TickCpu (no LRU):
// the manager's walk evicted C's slot while B's buffers stayed, LruReleases 0; and with FreeSlotNow's G4-2 marking left out,
// C's model still answered Ready.
TEST(GeometryBudgetPressureTest, UnderPressureTickCpuReleasesKeptBuffersFirstAndTheManagersWalkThenTakesACachedMeshSlot)
{
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world(GeometryBudget(0.375f));
	SOrderWorld order(world);
	CGpuGeometryPool& pool = world.Scene.GetGeometry();
	const auto d = LoadModel(world, order.Handles, 14u);
	const auto e = LoadModel(world, order.Handles, 15u);
	const auto f = LoadModel(world, order.Handles, 16u);

	// D drawn: 768 KiB, over by 128. The next Pump's TickCpu releases B's kept buffers (the older) and stops: 576 KiB.
	EXPECT_EQ(world.Frame(Instances({ &order.A, &d })).TlasInstances, 2u);
	ASSERT_TRUE(IsOverBudget(pool));
	world.World().Pump();
	EXPECT_EQ(world.Stats().LruReleases, 1u);
	EXPECT_FALSE(pool.GetSlotState(order.MeshB).bPublished) << "B's kept buffers first";
	EXPECT_EQ(assets::detail::GetState(order.MeshB), EAssetState::Ready) << "a pool-only release: its slot stays Ready";
	EXPECT_TRUE(world.World().Table.IsLive(order.MeshC)) << "within the budget: the manager's walk took nothing";
	EXPECT_TRUE(pool.GetSlotState(order.MeshC).bKept);
	EXPECT_EQ(pool.GetResidentBytes(), 576u * KiB);

	// E and F drawn: the used meshes alone take 768 KiB. The LRU releases C's kept buffers, and the manager's walk then evicts
	// C's Cached mesh slot (its GPU bytes already freed).
	EXPECT_EQ(world.Frame(Instances({ &order.A, &d, &e, &f })).TlasInstances, 4u);
	world.World().Pump();
	EXPECT_EQ(world.Stats().LruReleases, 2u) << "C's buffers went to the LRU first";
	EXPECT_FALSE(world.World().Table.IsLive(order.MeshC)) << "then the walk evicted its Cached slot";
	EXPECT_EQ(world.Stats().Released, 2u) << "two buffer sets, both the LRU's";
	EXPECT_EQ(pool.GetResidentBytes(), 768u * KiB) << "over budget with used meshes alone: nothing more to take";
	EXPECT_FALSE(assets::detail::IsReady(order.ModelC)) << "C's model names a freed slot (M9b decision 13)";
	EXPECT_EQ(world.Device.Violations, 0u);
}

// CEngineAccess::TrimPool (the dev seam) runs the same sequence: the pool's Trim first - the kept buffers, lowest rank first -
// then the manager's walk over Cached mesh slots for what Trim did not free. A trim of one byte takes B's kept buffers and
// nothing else; a trim of two meshes' bytes takes C's kept buffers (192 KiB), then evicts C's Cached mesh slot for the rest.
// Dev builds (TrimPool is a dev seam; Release reaches the same sequence through Pump step 8, the case above). Seen failing at
// S0's Trim (returning 0): the first trim evicted C's slot and left B's buffers.
TEST(GeometryBudgetPressureTest, TrimPoolRunsThePoolsLruFirstThenTheManagersWalkOverCachedMeshSlots)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "CEngineAccess::TrimPool is a dev seam";
#else
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world(GeometryBudget(0.375f));
	SOrderWorld order(world);
	CGpuGeometryPool& pool = world.Scene.GetGeometry();
	ASSERT_FALSE(IsOverBudget(pool));

	EXPECT_EQ(world.Engine().TrimPool(pool, 1u, ETrimReason::Budget), 3u * Range);
	EXPECT_FALSE(pool.GetSlotState(order.MeshB).bPublished) << "B's kept buffers";
	EXPECT_TRUE(world.World().Table.IsLive(order.MeshC)) << "and nothing else";
	EXPECT_TRUE(pool.GetSlotState(order.MeshC).bKept);
	EXPECT_EQ(world.Stats().LruReleases, 1u);

	EXPECT_EQ(world.Engine().TrimPool(pool, 2u * 3u * Range, ETrimReason::Budget), 3u * Range)
		<< "C's buffers; its slot's eviction frees no GPU bytes";
	EXPECT_EQ(world.Stats().LruReleases, 2u);
	EXPECT_FALSE(world.World().Table.IsLive(order.MeshC)) << "the walk evicted C's Cached mesh slot";
	EXPECT_EQ(assets::detail::GetState(order.MeshB), EAssetState::Ready) << "B's is held";
	EXPECT_EQ(pool.GetResidentBytes(), 3u * Range) << "A's";
	EXPECT_EQ(world.Device.Violations, 0u);
#endif
}

#endif
