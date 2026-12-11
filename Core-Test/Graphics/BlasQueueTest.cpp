// The GpuGeometry pool's BLAS queue (Graphics/Render/Scene/GpuGeometryPool.h; AssetManager-Design §8.5, §8.7, §8.10; M9b
// decisions 15, 16 and 18, sub-piece K1): every BLAS build goes through one first-in-first-out queue with one build site,
// ServeBlasQueue, which the GPU scene's Update calls once, right after its EnsureModel loop; K1 serves it in full every
// Update. Two worlds: the pool over Core-Test's FakeGeometryDevice and CFakeIoBackend with a slot table of the test's own,
// and the GPU scene over the same device with a streamable test world and cooked models (Graphics/GpuSceneWorld.h).
// Invariants:
// - EnsureBlas never builds; ServeBlasQueue builds the queue in first-ask order (the order the models asked, not the meshes'
//   use order), and a record asked for in a later Update after the ones of an earlier one.
// - A BLAS ServeBlasQueue built is named by the same Update's TLAS instance: the GPU scene reads each frame instance's BLAS
//   from the pool after serving (decision 16, [17]), so the model is an instance in the Update its BLAS was built.
// - A scene Update with no residency tick still serves: a model drawn again over its kept mesh (its BLAS went with its
//   entry, M9b decision 6) gets its BLAS built in that Update, with no write.
// - IsIdle is false while a record waits in the queue and true once it is served (decision 18); BlasQueued counts it.
// - A failed build is settled: not queued again, no idle held, logged once, not built again for its key.
// - Queue lifetimes ([76]): a record whose only model releases it while queued is never built; a mesh replaced while its
//   record is queued builds only the new key's record (the old one, still named by a model that did not ask again, leaves
//   the queue unbuilt); a queued record whose mesh's buffers the LRU released is dropped unbuilt, and builds nothing over
//   released buffers.
// - No BLAS over a kept version (decision 6), whatever the caller's order: a record queued over a mesh whose last use went is
//   not built while the mesh is kept, holds no idle, and is built once a use is back and its model asks again.
// - The detach drain drops the BLAS queue with the write queue, so the pool is idle once its batches report.
// The fake device's Violations and the fake backend's ViolationCount() stay 0 (no BLAS over unpublished or released
// buffers). How each was seen to fail is in the case's comment. Not in Headless, whose Core compiles no pool.
#include <gtest/gtest.h>

#include "TestCommon.h"

#if !defined(FRT_HEADLESS)
#include <initializer_list>
#include <optional>
#include <span>
#include <vector>

#include "Assets/Runtime/FakeIoBackend.h"
#include "Graphics/FakeGeometryDevice.h"
#include "Graphics/GpuSceneTestAccess.h"
#include "Graphics/GpuSceneWorld.h"
#include "Log/LogCapture.h"

#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MeshType.h"
#include "BuildConfig.h"
#include "Graphics/Model.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/Scene/GpuGeometryPool.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Jobs/WorkerPool.h"

using namespace frt;
using namespace frt::assets;
using frt::graphics::CGpuGeometryPool;
using frt::graphics::SBlasEntry;
using frt::graphics::SBlasInputs;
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

// The dispatcher's chunk source: the pool's writes come from memory, so nothing resolves.
class CNoChunkSource final : public IChunkSource
{
public:
	bool Resolve (const SIoChunkId& /*Id*/, SIoChunkLocation& /*Out*/) const override { return false; }
	bool OpenFile (uint32 /*FileIndex*/, FString& /*OutPath*/) const override { return false; }
	uint32 GetChunkCount (SAssetId64 /*Asset*/) const override { return 0u; }
};

/**
 * The pool as the renderer sets it up, over the fake device and the fake backend, attached with the renderer's defaults,
 * installed; a slot table of the test's own, current, whose slots are the owners. Tick() is one GPU tick of a new frame;
 * Ask() is EnsureBlas as the GPU scene's EnsureModel calls it (every section opaque unless Opaque says otherwise). The
 * destructor is the renderer's detach.
 */
class CQueueWorld
{
public:
	CQueueWorld ()
		: Dispatcher(Fake, Source, Workers, &Heap)
	{
		Table.StartUp();
		Pool.Initialize(Device);
		Fake.AttachGpuDevice(&DeviceToken);
		Pool.Attach(Dispatcher, SGpuResidencyDesc {});
		Installed.emplace(Pool);
		Render.ExternalWaits = &Waits;
#if FRT_WITH_DEV_TOOLS
		Pool.SetReportTimeoutForTest(WaitSeconds);   // a tick that must publish fails within the test's bound
#endif
	}

	~CQueueWorld ()
	{
		(void)Pool.DrainForDetach(WaitSeconds);
		Installed.reset();
		Pool.ReleaseAll();
		Fake.AttachGpuDevice(nullptr);
		Dispatcher.DrainForBarrier();
		(void)Table.ShutDown();
	}

	CQueueWorld (const CQueueWorld&) = delete;
	CQueueWorld& operator= (const CQueueWorld&) = delete;

	[[nodiscard]] SSyntheticMesh Mesh (uint32 Vertices, uint32 Indices, uint32 Sections, uint32 Seed)
	{
		return MakeSyntheticMesh(Vertices, Indices, Sections, Seed, true, &Heap);
	}

	// A slot named Name, published once (ContentVersion 1).
	HAsset NewSlot (FStringView Name)
	{
		SSlotInit init;
		init.Id64 = SAssetId64 { 1000u + ++NextId };
		init.DebugName = Name;
		init.bMapId = false;
		const HAsset slot = Table.CreateSlot(init);
		EXPECT_TRUE(slot.IsValid());
		(void)Table.BumpContentVersion(slot);
		return slot;
	}

	void Admit (HAsset Slot, FStringView Name, const SSyntheticMesh& Mesh)
	{
		SGeometryStreams streams = Mesh.Streams;
		streams.DebugName = Name;
		Pool.Admit(Slot, SIssueOrder { ++NextOrder, 0u }, streams);
	}

	HAsset AddMesh (FStringView Name, const SSyntheticMesh& Mesh)
	{
		const HAsset slot = NewSlot(Name);
		Admit(slot, Name, Mesh);
		return slot;
	}

	// A reload's replacement and its swap, before the frame's GPU tick.
	void Replace (HAsset Slot, FStringView Name, const SSyntheticMesh& Mesh)
	{
		Admit(Slot, Name, Mesh);
		(void)Table.BumpContentVersion(Slot);
	}

	void Tick ()
	{
		++Frame;
		Render.FrameNumber = Frame;
		Pool.TickGpu(SResidencyContext { Frame, false, 120u }, Render);
		Waits.clear();
	}

	const SBlasEntry* Ask (HAsset Model, HAsset Mesh, FStringView Name, std::vector<uint8> Opaque = {})
	{
		const graphics::SGeometryBuffers* const buffers = Pool.GetBuffers(Mesh);
		if (Opaque.empty())
		{
			Opaque.assign(buffers != nullptr ? buffers->Sections.size() : 0u, uint8 { 1u });
		}
		uint64 signature = 1u;
		for (const uint8 flag : Opaque)
		{
			signature = signature * 31u + flag;
		}
		SBlasInputs inputs;
		inputs.Mesh = Mesh;
		inputs.OpaqueSections = Opaque;
		inputs.OpacitySignature = signature;
		inputs.DebugName = Name;
		return Pool.EnsureBlas(Model, inputs, Render);
	}

	// Declared first, destroyed last: every block goes back into it. The fake comes before any block (liveness).
	CAssetHeap Heap;
	CFakeIoBackend Fake;
	CSlotTable Table { 4096u };
	jobs::CWorkerPool Workers { jobs::SWorkerPoolDesc { .ThreadCount = 1u, .Name = "FRT BlasQueueTest" } };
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

void ExpectClean (const CQueueWorld& World)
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

uint32 CountLines (const test::CLogCapture& Capture, FStringView Needle)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Needle) ? 1u : 0u;
	}
	return count;
}

// A cooked model of N quads (Graphics/ModelTestWorld.h's), Ready, its handle kept in Handles.
assets::TAssetPtr<graphics::SRenderModel> LoadModel (CGpuSceneWorld& World, std::vector<CStreamableHandle>& Handles, uint32 N)
{
	const SAssetId64 id = World.Models.AddCookedModel(test::TestGuid(500u + N), N);
	CStreamableHandle& handle = Handles.emplace_back(World.World().Get().Request(std::span<const SAssetId64>(&id, 1u)));
	EXPECT_TRUE(handle.WaitUntilComplete(WaitSeconds));
	return handle.Get<graphics::SRenderModel>(0u);
}
}


// EnsureBlas finds or queues and never builds; ServeBlasQueue builds from the queue's head, in the order the models asked
// (C, A, B here, against the meshes' use order A, B, C), and a later Update's asks after it. Seen failing with EnsureBlas
// building a new record at once (M9a's build site): three builds before any serve; and with the queue served from its tail:
// B, A, C.
TEST(BlasQueueTest, EnsureBlasNeverBuildsAndServeBlasQueueBuildsInFirstAskOrder)
{
	CQueueWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const SSyntheticMesh c = world.Mesh(20u, 60u, 1u, 3u);
	const SSyntheticMesh d = world.Mesh(10u, 30u, 1u, 4u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset meshC = world.AddMesh("C", c);
	const HAsset meshD = world.AddMesh("D", d);
	for (const HAsset mesh : { meshA, meshB, meshC })
	{
		world.Pool.AddGpuUse(mesh);
	}
	world.Tick();
	const HAsset modelA = world.NewSlot("Model A");
	const HAsset modelB = world.NewSlot("Model B");
	const HAsset modelC = world.NewSlot("Model C");
	EXPECT_EQ(world.Ask(modelC, meshC, "Model C"), nullptr);
	EXPECT_EQ(world.Ask(modelA, meshA, "Model A"), nullptr);
	EXPECT_EQ(world.Ask(modelB, meshB, "Model B"), nullptr);
	EXPECT_EQ(world.Ask(modelA, meshA, "Model A"), nullptr) << "asked again: still queued, still not built";
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 0u) << "EnsureBlas never builds";
	EXPECT_EQ(world.Pool.GetStats().BlasBuilt, 0u);
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 3u);
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_EQ(world.Device.NamesOf(EOp::BuildBlas), Names({ "Model C", "Model A", "Model B" })) << "first-ask order";
	for (const HAsset model : { modelA, modelB, modelC })
	{
		EXPECT_NE(world.Pool.FindBlas(model), nullptr);
	}
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 0u);

	// A later Update: D's model asks first, then A's again (built: nothing to queue), then a new model over B.
	world.Pool.AddGpuUse(meshD);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	const HAsset modelD = world.NewSlot("Model D");
	const HAsset modelB2 = world.NewSlot("Model B2");
	EXPECT_EQ(world.Ask(modelD, meshD, "Model D"), nullptr);
	EXPECT_NE(world.Ask(modelA, meshA, "Model A"), nullptr) << "built already";
	EXPECT_EQ(world.Ask(modelB2, meshB, "Model B2", { 0u }), nullptr);
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_EQ(world.Device.NamesOf(EOp::BuildBlas), Names({ "Model C", "Model A", "Model B", "Model D", "Model B2" }));
	EXPECT_EQ(world.Device.Blases[3].BuildFrame, world.Frame) << "built in the Update that served it";
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 5u) << "an empty queue builds nothing";
	ExpectClean(world);
}

// IsIdle is false while a record waits in the queue and true once it is served (decision 18), and BlasQueued counts the
// queue. Seen failing with IsIdle left at "no write queued, no batch in flight": idle while the record waited.
TEST(BlasQueueTest, IsIdleIsFalseWhileARecordIsQueuedAndTrueOnceItIsServed)
{
	CQueueWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	const HAsset model = world.NewSlot("Model");
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	EXPECT_TRUE(world.Pool.IsIdle()) << "published, nothing asked for";
	EXPECT_EQ(world.Ask(model, mesh, "Model"), nullptr);
	EXPECT_FALSE(world.Pool.IsIdle()) << "its record waits";
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 1u);
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 0u);
	EXPECT_NE(world.Pool.FindBlas(model), nullptr);
	ExpectClean(world);
}

// A failed build is settled: it leaves the queue, holds no idle, logs one line, and the same key asked for again in later
// Updates is neither queued nor built again; another key is. Seen failing with a failed record put back at the queue's tail:
// the pool never went idle and the build was tried again at every serve.
TEST(BlasQueueTest, AFailedBuildIsSettledNotQueuedAndHoldsNoIdle)
{
	CQueueWorld world;
	const test::CLogCapture capture;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	const HAsset model = world.NewSlot("Model");
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	world.Device.FailBuilds = 1u;
	(void)world.Ask(model, mesh, "Model");
	EXPECT_FALSE(world.Pool.IsIdle());
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_EQ(world.Pool.FindBlas(model), nullptr) << "its build failed";
	EXPECT_TRUE(world.Pool.IsIdle()) << "settled";
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 0u);
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		world.Tick();
		EXPECT_EQ(world.Ask(model, mesh, "Model"), nullptr);
		EXPECT_TRUE(world.Pool.IsIdle()) << "frame " << frame << ": not queued again";
		world.Pool.ServeBlasQueue(world.Render);
	}
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 1u) << "not built again for its key";
	EXPECT_EQ(CountLines(capture, "could not be built"), 1u);
	EXPECT_EQ(world.Pool.GetStats().BlasBuilt, 0u);

	(void)world.Ask(model, mesh, "Model", { 0u, 1u });   // another key
	EXPECT_FALSE(world.Pool.IsIdle());
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_NE(world.Pool.FindBlas(model), nullptr);
	EXPECT_EQ(world.Pool.GetStats().BlasBuilt, 1u);
	ExpectClean(world);
}

// [76]: a record whose only model releases it while it is queued leaves the queue then and is never built. Seen failing with
// ReleaseBlas keeping a record its last model let go: it was built at the next serve.
TEST(BlasQueueTest, ARecordWhoseOnlyModelReleasesItWhileQueuedIsNeverBuilt)
{
	CQueueWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	const HAsset model = world.NewSlot("Model");
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	(void)world.Ask(model, mesh, "Model");
	ASSERT_FALSE(world.Pool.IsIdle());
	world.Pool.ReleaseBlas(model);
	EXPECT_TRUE(world.Pool.IsIdle()) << "out of the queue";
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 0u);
	world.Pool.ServeBlasQueue(world.Render);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 0u);
	EXPECT_EQ(world.Device.CountOps(EOp::ReleaseBlas), 0u);
	EXPECT_EQ(world.Pool.FindBlas(model), nullptr);
	ExpectClean(world);
}

// [76]: a mesh replaced while its record is queued builds only the new key's record. Two models share the queued record;
// the replacement publishes; one model asks again (the new key's record, queued), the other does not (it still names the old
// record): serving builds the new record over the new buffers and drops the old one unbuilt. Seen failing with serving left
// unchecked against the mesh's published version: the old record was built too (two builds).
TEST(BlasQueueTest, AMeshReplacedWhileItsRecordIsQueuedBuildsOnlyTheNewKeysRecord)
{
	CQueueWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh a2 = world.Mesh(44u, 132u, 2u, 2u);
	const HAsset mesh = world.AddMesh("A", a);
	const HAsset asksAgain = world.NewSlot("Asks again");
	const HAsset hidden = world.NewSlot("Hidden");
	world.Pool.AddGpuUse(mesh);
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	(void)world.Ask(asksAgain, mesh, "Asks again");
	(void)world.Ask(hidden, mesh, "Hidden");
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 1u);

	world.Replace(mesh, "A", a2);
	world.Tick();
	const uint32 newSet = world.Pool.GetBuffers(mesh)->Gpu.Index;
	EXPECT_TRUE(world.Pool.IsIdle()) << "the queued record's version went: serving would drop it, no work";
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 0u);
	(void)world.Ask(asksAgain, mesh, "Asks again");
	EXPECT_FALSE(world.Pool.IsIdle());
	world.Pool.ServeBlasQueue(world.Render);
	ASSERT_EQ(world.Device.CountOps(EOp::BuildBlas), 1u) << "the new key's record alone";
	EXPECT_EQ(world.Device.Blases[0].Set, newSet) << "over the new buffers";
	EXPECT_NE(world.Pool.FindBlas(asksAgain), nullptr);
	EXPECT_EQ(world.Pool.FindBlas(hidden), nullptr) << "its record left the queue unbuilt";
	EXPECT_TRUE(world.Pool.IsIdle());
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 1u);
	world.Pool.ReleaseBlas(hidden);
	world.Pool.ReleaseBlas(asksAgain);
	ExpectClean(world);
}

// [76]: a queued record whose mesh's buffers the LRU released (its last use went before serving, then budget pressure) is
// dropped unbuilt: no build over released buffers, no idle held. Asked for again once the mesh is written again, a new
// record is built over the new buffers. Seen failing with serving left unchecked against the mesh's published buffers: the
// fake recorded a BLAS over a released set (a violation).
TEST(BlasQueueTest, AQueuedRecordWhoseMeshTheLruReleasedIsDropped)
{
	CQueueWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	const HAsset model = world.NewSlot("Model");
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	(void)world.Ask(model, mesh, "Model");
	world.Pool.RemoveGpuUse(mesh);
	ASSERT_TRUE(world.Pool.GetSlotState(mesh).bKept);
	EXPECT_GT(world.Pool.Trim(1u, ETrimReason::Budget), 0u) << "the LRU released the kept buffers";
	EXPECT_EQ(world.Pool.GetStats().LruReleases, 1u);
	EXPECT_TRUE(world.Pool.IsIdle()) << "the queued record would be dropped: no work";
	world.Pool.ServeBlasQueue(world.Render);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 0u) << "dropped unbuilt";
	EXPECT_EQ(world.Pool.FindBlas(model), nullptr);

	world.Pool.AddGpuUse(mesh);
	world.Tick();
	const uint32 newSet = world.Pool.GetBuffers(mesh)->Gpu.Index;
	(void)world.Ask(model, mesh, "Model");
	world.Pool.ServeBlasQueue(world.Render);
	ASSERT_NE(world.Pool.FindBlas(model), nullptr);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 1u);
	EXPECT_EQ(world.Device.Blases[0].Set, newSet);
	world.Pool.ReleaseBlas(model);
	ExpectClean(world);
}

// Decision 6 against the queue: a record queued over a mesh whose last use then went is not built while the mesh is kept,
// so no BLAS names a kept version (the LRU's walk asserts it before it releases one); it holds no idle. With the use back
// (the kept buffers re-used, no write), the same key asked for again joins the queue again and is built once over those
// buffers. No GPU scene path drops a use before its model's record (the scene releases the BLAS first); the pool's rule
// holds for any caller. Seen failing with serving blind to the use count: the record was built over the kept version; and
// with a dropped record left out of the queue when asked for again: never built.
TEST(BlasQueueTest, AQueuedRecordWhoseMeshLostItsLastUseIsNotBuiltUntilAUseIsBack)
{
	CQueueWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	const HAsset model = world.NewSlot("Model");
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	const uint32 set = world.Pool.GetBuffers(mesh)->Gpu.Index;
	(void)world.Ask(model, mesh, "Model");
	ASSERT_FALSE(world.Pool.IsIdle());
	world.Pool.RemoveGpuUse(mesh);
	ASSERT_TRUE(world.Pool.GetSlotState(mesh).bKept);
	EXPECT_TRUE(world.Pool.IsIdle()) << "a record over a kept version is no work";
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 0u);
	world.Pool.ServeBlasQueue(world.Render);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 0u) << "no BLAS over a kept version";
	EXPECT_EQ(world.Pool.FindBlas(model), nullptr);
	EXPECT_EQ(world.Ask(model, mesh, "Model"), nullptr) << "asked for while still kept";
	EXPECT_TRUE(world.Pool.IsIdle());
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 0u);

	world.Pool.AddGpuUse(mesh);
	EXPECT_FALSE(world.Pool.GetSlotState(mesh).bKept);
	EXPECT_EQ(world.Pool.GetBuffers(mesh)->Gpu.Index, set) << "the kept buffers re-used";
	EXPECT_EQ(world.Ask(model, mesh, "Model"), nullptr);
	EXPECT_FALSE(world.Pool.IsIdle()) << "the same key, asked for again: queued again";
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 1u);
	world.Pool.ServeBlasQueue(world.Render);
	ASSERT_NE(world.Pool.FindBlas(model), nullptr);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 1u);
	EXPECT_EQ(world.Device.Blases[0].Set, set) << "over the buffers it was keyed by";
	EXPECT_TRUE(world.Pool.IsIdle());
	world.Pool.ReleaseBlas(model);
	ExpectClean(world);
}

// The detach drain (M8 decision 16's order) drops the BLAS queue with the write queue: every queued record goes unbuilt, its
// models naming none, so the pool is idle once its batches report (decision 18: idle is the queue too) and the renderer's
// wait for an idle manager ends; a built record stays until ReleaseAll. K1 serves the queue in full every Update, so this
// needs a record asked for outside an Update; K2's count leaves records queued between Updates. Seen failing with the drain
// leaving the BLAS queue: not idle after the drain.
TEST(BlasQueueTest, TheDetachDrainDropsTheBlasQueue)
{
	CQueueWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset built = world.NewSlot("Built");
	const HAsset queued = world.NewSlot("Queued");
	const HAsset sharer = world.NewSlot("Sharer");
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	(void)world.Ask(built, meshA, "Built");
	world.Pool.ServeBlasQueue(world.Render);
	ASSERT_NE(world.Pool.FindBlas(built), nullptr);
	(void)world.Ask(queued, meshB, "Queued");
	(void)world.Ask(sharer, meshB, "Sharer");
	ASSERT_FALSE(world.Pool.IsIdle());

	EXPECT_TRUE(world.Pool.DrainForDetach(WaitSeconds));
	EXPECT_TRUE(world.Pool.IsIdle()) << "the queued record went with the drain";
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 0u);
	EXPECT_EQ(world.Pool.FindBlas(queued), nullptr);
	EXPECT_EQ(world.Pool.FindBlas(sharer), nullptr);
	EXPECT_NE(world.Pool.FindBlas(built), nullptr) << "a built record stays until ReleaseAll";
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 1u) << "nothing left to build";
	world.Pool.ReleaseBlas(sharer);   // no-ops: they name none
	world.Pool.ReleaseBlas(queued);
	EXPECT_NE(world.Pool.FindBlas(built), nullptr);
	ExpectClean(world);
}


// ---------------- The GPU scene's read after serving ----------------

// [17]: a BLAS ServeBlasQueue built is named by the TLAS instance of the Update that built it: the scene reads each frame
// instance's BLAS from the pool after serving, so the model is an instance in that Update (and its entry holds the built
// structure: here the fake's bytes). Seen failing with that read removed (the entry keeping EnsureBlas's answer, null while
// queued): no instance in the Update that built the BLAS, one in the next.
TEST(BlasQueueTest, ABlasTheQueueBuiltIsNamedByTheTlasInstanceOfTheUpdateThatBuiltIt)
{
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world;
	std::vector<CStreamableHandle> handles;
	const auto model = LoadModel(world, handles, 2u);
	ASSERT_TRUE(model.IsReady());
	const graphics::SSceneInstance instance = test::InstanceOf(model, 1u);
	bool bBuilt = false;
	for (uint32 frame = 0u; frame < 50u && !bBuilt; ++frame)
	{
		const CGpuSceneTestAccess::SModelUpdate update = world.Frame({ instance });
		bBuilt = world.Stats().BlasBuilt != 0u;
		if (!bBuilt)
		{
			EXPECT_EQ(update.TlasInstances, 0u) << "frame " << frame << ": nothing built yet";
			continue;
		}
		EXPECT_EQ(world.Stats().BlasBuilt, 1u);
		EXPECT_EQ(update.TlasInstances, 1u) << "the Update that built the BLAS names it";
		EXPECT_TRUE(update.bChanged);
		const CGpuSceneTestAccess::SModelEntryView entry = CGpuSceneTestAccess::ModelEntry(world.Scene, model.GetSlot());
		EXPECT_TRUE(entry.bBlas);
		EXPECT_EQ(entry.BlasBytes, world.Device.Blases.back().Bytes) << "the structure just built";
		const SBlasEntry* const blas = world.Scene.GetGeometry().FindBlas(model.GetSlot());
		ASSERT_NE(blas, nullptr);
		EXPECT_EQ(blas->Gpu.Index, static_cast<uint32>(world.Device.Blases.size() - 1u));
		EXPECT_EQ(blas->RequestFrame, world.Render.FrameNumber) << "built in this Update";
	}
	EXPECT_TRUE(bBuilt);
	EXPECT_TRUE(world.Scene.GetGeometry().IsIdle());
	EXPECT_EQ(world.Device.Violations, 0u);
}

// A scene Update with no residency tick still serves the queue: the model's entry went by the 600-Update rule (its BLAS,
// then its use: the mesh kept), and drawn again in an Update whose residency tick does nothing, its kept mesh is re-used with
// no write and its new record is built and named by that Update's TLAS instance. Seen failing with the queue served from the
// pool's GPU tick instead of the scene's Update: nothing built in that Update.
TEST(BlasQueueTest, ASceneUpdateWithNoResidencyTickStillServesTheQueue)
{
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world;
	std::vector<CStreamableHandle> handles;
	const auto model = LoadModel(world, handles, 3u);
	ASSERT_TRUE(model.IsReady());
	const graphics::SSceneInstance instance = test::InstanceOf(model, 1u);
	ASSERT_TRUE(world.FramesUntilDrawn(std::span<const graphics::SSceneInstance>(&instance, 1u), 1u));
	CGpuGeometryPool& pool = world.Scene.GetGeometry();
	const HAsset mesh = model->Mesh.Handle;

	CGpuSceneTestAccess::SkipUpdates(world.Scene, 600u);
	(void)world.Frame();   // undrawn past the rule: the entry releases its BLAS, then its use
	ASSERT_FALSE(CGpuSceneTestAccess::HasModelEntry(world.Scene, model.GetSlot()));
	ASSERT_TRUE(pool.GetSlotState(mesh).bKept);
	ASSERT_EQ(pool.FindBlas(model.GetSlot()), nullptr);
	const SGeometryPoolStats before = world.Stats();

	const CGpuSceneTestAccess::SModelUpdate update = CGpuSceneTestAccess::UpdateModels(world.Scene, world.Render,
		std::span<const graphics::SSceneInstance>(&instance, 1u), [] {});
	const SGeometryPoolStats after = world.Stats();
	EXPECT_EQ(after.BlasBuilt, before.BlasBuilt + 1u) << "built in the Update with no residency tick";
	EXPECT_EQ(update.TlasInstances, 1u);
	EXPECT_EQ(after.BuffersCreated, before.BuffersCreated) << "the kept mesh re-used: no write";
	EXPECT_EQ(after.UploadedBytes, before.UploadedBytes);
	EXPECT_EQ(after.BlasQueued, 0u);
	EXPECT_TRUE(pool.IsIdle());
	EXPECT_EQ(world.Device.Violations, 0u);
}

#endif
