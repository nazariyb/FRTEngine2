// The GpuGeometry pool's BLAS queue (Graphics/Render/Scene/GpuGeometryPool.h; AssetManager-Design §8.5, §8.7, §8.10; M9b
// decisions 15-18, sub-pieces K1 and K2): every BLAS build goes through one first-in-first-out queue with one build site,
// ServeBlasQueue, which the GPU scene's Update calls once, right after its EnsureModel loop, and which builds at most
// [Assets] BlasBuildsPerFrame records a call (16 by default, 0 unlimited; K2). Two worlds: the pool over Core-Test's
// FakeGeometryDevice and CFakeIoBackend with a slot table of the test's own, attached with a count of the case's choosing,
// and the GPU scene over the same device with a streamable test world and cooked models (Graphics/GpuSceneWorld.h).
// Invariants (K1's):
// - EnsureBlas never builds; ServeBlasQueue builds the queue in first-ask order (the order the models asked, not the meshes'
//   use order), and a record asked for in a later Update after the ones of an earlier one.
// - A BLAS ServeBlasQueue built is named by the same Update's TLAS instance: the GPU scene reads each frame instance's BLAS
//   from the pool after serving (decision 16, [17]), so the Update that builds the BLAS is the one whose TLAS instance names
//   it (its model entry holds the built structure); without that read the model would still be an instance (a published
//   model is one whatever its BLAS, decision 17), an inactive one until the next Update.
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
// Invariants (K2's, decisions 16 and 18):
// - The count: a call builds at most N records from the queue's head (five asked in one Update at N = 2 build 2, 2 and 1
//   over three Updates, in first-ask order); what is left goes before the records a later Update asks for; N = 0 builds every
//   queued record in one call, and the default (16) at most 16. A build that waited past the call after its record joined
//   the queue counts in BlasDeferred, and BlasQueued and IsIdle count the records left.
// - A rebuild (a model's opacity flipped: a new key's record) is queued and counted like a first build; the model names no
//   BLAS until its new record is built.
// - A record whose model still holds it but was not drawn this Update is built all the same.
// - Compactions do not count against N.
// - 100 seeded runs (the slots' indices, the meshes' intake and use orders and the fake backend's report delays drawn from
//   the seed) build in the one sequence of the asks: no order depends on time, completion or map iteration.
// - The RT stream is the version's flag, never its CPU copy: bHasRtStream false with a non-empty RtVertices span makes no
//   RT buffer, writes no RT byte and builds no BLAS (the model is drawn in raster); bHasRtStream true with an empty span is
//   an RT stream the pool sizes from the vertex count and cannot write until M12's file-source writes, so its mesh fails in
//   one LOAD001 line and nothing is built over it; with its copy it builds.
// Invariants (K2F's, decision 43 item 6: the signal that restarts the path-traced histories when a model's BLAS lands):
// - The GPU scene's HasDeferredBlasLanded is raised in an Update in which a frame instance's model gets the BLAS it lacked
//   the last time it was an instance (an inactive instance, drawn in raster): in each Update that lands one (several in
//   consecutive Updates each raise it), never for a model whose BLAS is built in the Update it is first an instance (so on
//   the templates never at the default 16, and at N = 0 only for a model drawn without a BLAS for another reason - its build
//   failed, or its mesh has no RT stream - once a new version of its mesh gets one), never for a failed build, and not
//   carried into the next Update.
// - It follows the model, not its record's wait: a model whose key changed while its record waited lands when its new
//   record is built, in that record's first serve; a record built while its model is not drawn raises nothing then, and
//   lands in the Update that draws the model with it again.
// - What the renderer does with it (CRenderer::RecordRaytracing, K2G: in path-traced frames the denoiser's and the temporal
//   upscaler's histories start over, and every radiance cache cell sampled in that frame restarts its running mean
//   through a one-frame resolve window, every cell kept: a partial restart, which that function's comment details;
//   nothing in raster) needs a device and the whole renderer, so no case here reaches it: the engine runs of
//   decision 43 judge it.
// The fake device's Violations and the fake backend's ViolationCount() stay 0 (no BLAS over unpublished or released
// buffers). How each was seen to fail is in the case's comment. Not in Headless, whose Core compiles no pool.
#include <gtest/gtest.h>

#include "TestCommon.h"

#if !defined(FRT_HEADLESS)
#include <algorithm>
#include <initializer_list>
#include <optional>
#include <span>
#include <utility>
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
#include "Graphics/Render/RHI/GpuHeapAllocator.h"
#include "Graphics/Render/RHI/RHIConstants.h"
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
constexpr uint32 DefaultBlasBuildsPerFrame = SGpuResidencyDesc {}.BlasBuildsPerFrame;

CFakeIoBackend::SDesc FakeDesc (uint64 Seed, double MaxDelayMs)
{
	CFakeIoBackend::SDesc desc;
	desc.Seed = Seed;
	desc.MaxDelayMs = MaxDelayMs;
	return desc;
}

SGpuResidencyDesc WithBlasBuildsPerFrame (uint32 Count)
{
	SGpuResidencyDesc desc;
	desc.BlasBuildsPerFrame = Count;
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


/**
 * The pool as the renderer sets it up, over the fake device and the fake backend (its writes report after a delay drawn from
 * Seed, up to MaxDelayMs), attached with the renderer's defaults but BlasBuildsPerFrame (16 unless the case says otherwise),
 * installed; a slot table of the test's own, current, whose slots are the owners. Tick() is one GPU tick of a new frame;
 * Ask() is EnsureBlas as the GPU scene's EnsureModel calls it (every section opaque unless Opaque says otherwise). The
 * destructor is the renderer's detach.
 */
class CQueueWorld
{
public:
	explicit CQueueWorld (
		uint32 BlasBuildsPerFrame = DefaultBlasBuildsPerFrame,
		uint64 Seed = 1u,
		double MaxDelayMs = 0.0)
		: Fake(FakeDesc(Seed, MaxDelayMs))
		, Dispatcher(Fake, Source, Workers, &Heap)
	{
		Table.StartUp();
		Pool.Initialize(Device);
		Fake.AttachGpuDevice(&DeviceToken);
		Pool.Attach(Dispatcher, WithBlasBuildsPerFrame(BlasBuildsPerFrame));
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

	[[nodiscard]] SSyntheticMesh Mesh (
		uint32 Vertices,
		uint32 Indices,
		uint32 Sections,
		uint32 Seed,
		bool bRtStream = true)
	{
		return MakeSyntheticMesh(Vertices, Indices, Sections, Seed, bRtStream, &Heap);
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
assets::TAssetPtr<graphics::SRenderModel> LoadModel (
	CGpuSceneWorld& World,
	std::vector<CStreamableHandle>& Handles,
	uint32 N)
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


// ---------------- K2: the count (M9b decision 16), the flag (decision 18) ----------------

// The count: five models asked for in one Update at BlasBuildsPerFrame = 2 build 2, 2 and 1 over three Updates (each asking
// again, as the scene's Update does), in first-ask order (C, A, E, B, D, against the meshes' use order); BlasQueued and IsIdle
// count what is left, BlasDeferred the three builds that waited, and each record is built in the Update that served it. Seen
// failing with the count not applied (K1's serve, unlimited): all five in the first Update, nothing deferred.
TEST(BlasQueueTest, AtTwoBuildsPerUpdateFiveRecordsAskedInOneUpdateBuildTwoTwoAndOneInFirstAskOrder)
{
	CQueueWorld world(2u);
	const char* const names[] = { "A", "B", "C", "D", "E" };
	std::vector<HAsset> meshes;
	std::vector<HAsset> models;
	std::vector<SSyntheticMesh> data;
	for (uint32 i = 0u; i < 5u; ++i)
	{
		data.push_back(world.Mesh(20u + 4u * i, 60u + 12u * i, 1u, i + 1u));
	}
	for (uint32 i = 0u; i < 5u; ++i)
	{
		meshes.push_back(world.AddMesh(names[i], data[i]));
		models.push_back(world.NewSlot(FString::Format("Model {}", names[i]).View()));
		world.Pool.AddGpuUse(meshes.back());
	}
	world.Tick();
	const uint32 askOrder[] = { 2u, 0u, 4u, 1u, 3u };   // C, A, E, B, D
	const auto update = [&] ()
	{
		for (const uint32 i : askOrder)
		{
			(void)world.Ask(models[i], meshes[i], FString::Format("Model {}", names[i]).View());
		}
		world.Pool.ServeBlasQueue(world.Render);
	};
	update();
	EXPECT_EQ(world.Device.NamesOf(EOp::BuildBlas), Names({ "Model C", "Model A" }));
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 3u);
	EXPECT_FALSE(world.Pool.IsIdle()) << "three records wait";
	EXPECT_EQ(world.Pool.GetStats().BlasDeferred, 0u);
	EXPECT_NE(world.Pool.FindBlas(models[2]), nullptr);
	EXPECT_EQ(world.Pool.FindBlas(models[4]), nullptr) << "queued past this Update";
	world.Tick();
	update();
	EXPECT_EQ(world.Device.NamesOf(EOp::BuildBlas), Names({ "Model C", "Model A", "Model E", "Model B" }));
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 1u);
	EXPECT_FALSE(world.Pool.IsIdle());
	EXPECT_EQ(world.Pool.GetStats().BlasDeferred, 2u);
	world.Tick();
	update();
	EXPECT_EQ(world.Device.NamesOf(EOp::BuildBlas), Names({ "Model C", "Model A", "Model E", "Model B", "Model D" }));
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 0u);
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(world.Pool.GetStats().BlasBuilt, 5u);
	EXPECT_EQ(world.Pool.GetStats().BlasDeferred, 3u) << "E, B and D waited";
	const uint64 frames[] = { 1u, 1u, 2u, 2u, 3u };
	for (size_t b = 0u; b < world.Device.Blases.size(); ++b)
	{
		EXPECT_EQ(world.Device.Blases[b].BuildFrame, frames[b]) << "build " << b;
	}
	world.Tick();
	update();
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 5u) << "nothing left";
	for (const HAsset model : models)
	{
		EXPECT_NE(world.Pool.FindBlas(model), nullptr);
	}
	ExpectClean(world);
}

// What a count leaves goes first in the next Update, before the records that Update asks for: at N = 2, A, B and C asked for in
// one Update build A and B; the next Update asks for a new D first, then A, B and C again: C builds before D. Seen failing
// with the queue served from its tail (C and B first, then D) and with the count not applied (all three in the first
// Update).
TEST(BlasQueueTest, WhatTheCountLeftIsBuiltBeforeTheRecordsALaterUpdateAsksFor)
{
	CQueueWorld world(2u);
	std::vector<SSyntheticMesh> data;
	for (uint32 i = 0u; i < 4u; ++i)
	{
		data.push_back(world.Mesh(20u + 4u * i, 60u + 12u * i, 1u, 10u + i));
	}
	const HAsset meshA = world.AddMesh("A", data[0]);
	const HAsset meshB = world.AddMesh("B", data[1]);
	const HAsset meshC = world.AddMesh("C", data[2]);
	const HAsset meshD = world.AddMesh("D", data[3]);
	const HAsset modelA = world.NewSlot("Model A");
	const HAsset modelB = world.NewSlot("Model B");
	const HAsset modelC = world.NewSlot("Model C");
	const HAsset modelD = world.NewSlot("Model D");
	for (const HAsset mesh : { meshA, meshB, meshC, meshD })
	{
		world.Pool.AddGpuUse(mesh);
	}
	world.Tick();
	(void)world.Ask(modelA, meshA, "Model A");
	(void)world.Ask(modelB, meshB, "Model B");
	(void)world.Ask(modelC, meshC, "Model C");
	world.Pool.ServeBlasQueue(world.Render);
	ASSERT_EQ(world.Device.NamesOf(EOp::BuildBlas), Names({ "Model A", "Model B" }));
	world.Tick();
	(void)world.Ask(modelD, meshD, "Model D");
	(void)world.Ask(modelA, meshA, "Model A");
	(void)world.Ask(modelB, meshB, "Model B");
	(void)world.Ask(modelC, meshC, "Model C");
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_EQ(world.Device.NamesOf(EOp::BuildBlas), Names({ "Model A", "Model B", "Model C", "Model D" }))
		<< "C, left, before D, new";
	EXPECT_EQ(world.Pool.GetStats().BlasDeferred, 1u) << "C waited; D was built in the Update that asked for it";
	EXPECT_TRUE(world.Pool.IsIdle());
	ExpectClean(world);
}

// N = 0 is unlimited: twenty records asked for in one Update are built in that Update, none deferred; at the default (16) the
// same twenty build 16, then 4 in the next Update (deferred 4). Seen failing with 0 read as a count (nothing built at 0) and
// with the count not applied (twenty at the default, nothing deferred).
TEST(BlasQueueTest, ZeroBuildsEveryQueuedRecordInOneUpdateAndTheDefaultSixteenAtMost)
{
	for (const uint32 count : { 0u, DefaultBlasBuildsPerFrame })
	{
		CQueueWorld world(count);
		std::vector<HAsset> meshes;
		std::vector<HAsset> models;
		std::vector<SSyntheticMesh> data;
		for (uint32 i = 0u; i < 20u; ++i)
		{
			data.push_back(world.Mesh(12u, 36u, 1u, 100u + i));
		}
		for (uint32 i = 0u; i < 20u; ++i)
		{
			meshes.push_back(world.AddMesh(FString::Format("M{}", i).View(), data[i]));
			models.push_back(world.NewSlot(FString::Format("Model {}", i).View()));
			world.Pool.AddGpuUse(meshes.back());
		}
		world.Tick();
		const auto update = [&] ()
		{
			for (size_t i = 0u; i < models.size(); ++i)
			{
				(void)world.Ask(models[i], meshes[i], FString::Format("Model {}", i).View());
			}
			world.Pool.ServeBlasQueue(world.Render);
		};
		update();
		const uint32 first = count == 0u ? 20u : 16u;
		EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), first) << "BlasBuildsPerFrame " << count;
		EXPECT_EQ(world.Pool.GetStats().BlasQueued, 20u - first) << "BlasBuildsPerFrame " << count;
		EXPECT_EQ(world.Pool.IsIdle(), count == 0u) << "BlasBuildsPerFrame " << count;
		world.Tick();
		update();
		EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 20u) << "BlasBuildsPerFrame " << count;
		EXPECT_EQ(world.Pool.GetStats().BlasDeferred, 20u - first) << "BlasBuildsPerFrame " << count;
		EXPECT_TRUE(world.Pool.IsIdle());
		ExpectClean(world);
	}
}

// A rebuild is queued and counted as a first build is (decision 16: one rule): at N = 1, model A built; then A's opacity
// flips (a new key's record) and a new model B asks in the same Update: A's new record is built (first asked), B's waits for
// the next Update. A names no BLAS from the flip until its new record is built (its old record went at once, released at the
// next tick). Seen failing with the count not applied (two builds in the flip's Update, B's too) and with the queue served
// from its tail (B before the rebuild).
TEST(BlasQueueTest, ARebuildIsQueuedAndCountedAgainstTheCount)
{
	CQueueWorld world(1u);
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset modelA = world.NewSlot("Model A");
	const HAsset modelB = world.NewSlot("Model B");
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	(void)world.Ask(modelA, meshA, "Model A");
	world.Pool.ServeBlasQueue(world.Render);
	ASSERT_NE(world.Pool.FindBlas(modelA), nullptr);

	world.Tick();
	EXPECT_EQ(world.Ask(modelA, meshA, "Model A", { 0u, 1u }), nullptr) << "the flip: a new key's record, queued";
	EXPECT_EQ(world.Pool.FindBlas(modelA), nullptr) << "its old record went at once";
	(void)world.Ask(modelB, meshB, "Model B");
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 2u);
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 2u) << "the rebuild alone in this Update: it counts";
	ASSERT_NE(world.Pool.FindBlas(modelA), nullptr);
	EXPECT_EQ(world.Device.Blases.back().OpaqueSections, (std::vector<uint8> { 0u, 1u })) << "the new key's";
	EXPECT_EQ(world.Pool.FindBlas(modelB), nullptr) << "B waits";
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::ReleaseBlas), 1u) << "the old record's BLAS, released at this tick";
	(void)world.Ask(modelA, meshA, "Model A", { 0u, 1u });
	(void)world.Ask(modelB, meshB, "Model B");
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_EQ(world.Device.NamesOf(EOp::BuildBlas), Names({ "Model A", "Model A", "Model B" }));
	EXPECT_EQ(world.Pool.GetStats().BlasBuilt, 3u) << "the rebuild counts as a build";
	EXPECT_EQ(world.Pool.GetStats().BlasDeferred, 1u) << "B's";
	EXPECT_TRUE(world.Pool.IsIdle());
	ExpectClean(world);
}

// A record whose model still holds it but was not drawn this Update is built all the same (decision 16: the queue builds what
// it holds, whoever asks): at N = 1, A and B asked for in one Update build A; the next Update draws A alone, and B's record is
// built. Seen failing with the count not applied (B built in the first Update) and with the queue served from its tail (B
// first).
TEST(BlasQueueTest, ARecordWhoseModelHoldsItButWasNotDrawnThisUpdateIsBuilt)
{
	CQueueWorld world(1u);
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset modelA = world.NewSlot("Model A");
	const HAsset modelB = world.NewSlot("Model B");
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	(void)world.Ask(modelA, meshA, "Model A");
	(void)world.Ask(modelB, meshB, "Model B");
	world.Pool.ServeBlasQueue(world.Render);
	ASSERT_EQ(world.Pool.FindBlas(modelB), nullptr);
	world.Tick();
	EXPECT_NE(world.Ask(modelA, meshA, "Model A"), nullptr);   // B is not drawn this Update
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_NE(world.Pool.FindBlas(modelB), nullptr) << "built though its model was not drawn";
	EXPECT_EQ(world.Device.NamesOf(EOp::BuildBlas), Names({ "Model A", "Model B" }));
	EXPECT_TRUE(world.Pool.IsIdle());
	ExpectClean(world);
}

// Compactions are copies, not builds ([88]): at N = 1, the Update in which A's BLAS is compacted (its build frame +
// MaxFramesInFlight + 1, before the asks, as the scene runs UpdateCompaction) still builds B's record, asked for in it. Seen
// failing with the count started at 1 once a compaction had run (as if compactions counted): B waited.
TEST(BlasQueueTest, CompactionsDoNotCountAgainstTheCount)
{
	CQueueWorld world(1u);
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset modelA = world.NewSlot("Model A");
	const HAsset modelB = world.NewSlot("Model B");
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	(void)world.Ask(modelA, meshA, "Model A");
	world.Pool.ServeBlasQueue(world.Render);
	const uint64 builtAt = world.Frame;
	while (world.Frame + 1u < builtAt + graphics::rhi::MaxFramesInFlight + 1u)
	{
		world.Tick();
		world.Pool.UpdateCompaction(world.Render);
		(void)world.Ask(modelA, meshA, "Model A");
		world.Pool.ServeBlasQueue(world.Render);
	}
	ASSERT_EQ(world.Pool.GetStats().Compacted, 0u) << "not before its frame";
	world.Tick();
	world.Pool.UpdateCompaction(world.Render);
	ASSERT_EQ(world.Pool.GetStats().Compacted, 1u) << "compacted in this Update";
	(void)world.Ask(modelA, meshA, "Model A");
	(void)world.Ask(modelB, meshB, "Model B");
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_NE(world.Pool.FindBlas(modelB), nullptr) << "the compaction took nothing of the count";
	EXPECT_EQ(world.Device.Blases.back().BuildFrame, world.Frame);
	EXPECT_EQ(world.Pool.GetStats().BlasBuilt, 2u);
	world.Pool.ReleaseBlas(modelA);
	world.Pool.ReleaseBlas(modelB);
	ExpectClean(world);
}

// Decision 16's determinism: 100 seeded runs at N = 2, each with the slots' indices moved by a seeded number of other slots
// made first, the meshes' slots made, admitted and used in seeded orders, and the fake backend's writes reporting after a
// seeded delay, build in the one order of the asks (M3, M1, M6, M2, M5, M4) over three Updates, with the same deferred count.
// Seen failing with the queue served in the meshes' key order: the sequence followed the seed.
TEST(BlasQueueTest, HundredSeededRunsBuildTheOneSequenceOfTheAsks)
{
	uint64 differentUseOrders = 0u;
	for (uint64 seed = 1u; seed <= 100u; ++seed)
	{
		CQueueWorld world(2u, seed, 0.2);
		uint64 state = seed;
		for (uint64 filler = 0u; filler < seed % 7u; ++filler)
		{
			(void)world.NewSlot("Filler");
		}
		std::vector<uint32> order { 0u, 1u, 2u, 3u, 4u, 5u };
		std::vector<HAsset> meshes(6u);
		std::vector<SSyntheticMesh> data;
		for (uint32 i = 0u; i < 6u; ++i)
		{
			data.push_back(world.Mesh(16u + 4u * i, 48u + 12u * i, 1u, 50u + i));
		}
		const auto shuffle = [&state] (std::vector<uint32>& Items)
		{
			for (size_t i = Items.size(); i > 1u; --i)
			{
				state += 0x9E3779B97F4A7C15ull;
				uint64 z = state;
				z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ull;
				z = (z ^ (z >> 27u)) * 0x94D049BB133111EBull;
				z ^= z >> 31u;
				std::swap(Items[i - 1u], Items[static_cast<size_t>(z % i)]);
			}
		};
		shuffle(order);
		for (const uint32 i : order)
		{
			meshes[i] = world.NewSlot(FString::Format("M{}", i + 1u).View());
		}
		shuffle(order);
		for (const uint32 i : order)
		{
			world.Admit(meshes[i], FString::Format("M{}", i + 1u).View(), data[i]);
		}
		shuffle(order);
		differentUseOrders += order != std::vector<uint32> { 0u, 1u, 2u, 3u, 4u, 5u } ? 1u : 0u;
		for (const uint32 i : order)
		{
			world.Pool.AddGpuUse(meshes[i]);
		}
		std::vector<HAsset> models(6u);
		for (uint32 i = 0u; i < 6u; ++i)
		{
			models[i] = world.NewSlot(FString::Format("Model M{}", i + 1u).View());
		}
		world.Tick();
		const uint32 asks[] = { 2u, 0u, 5u, 1u, 4u, 3u };
		for (uint32 update = 0u; update < 4u; ++update)
		{
			for (const uint32 i : asks)
			{
				(void)world.Ask(models[i], meshes[i], FString::Format("Model M{}", i + 1u).View());
			}
			world.Pool.ServeBlasQueue(world.Render);
			world.Tick();
		}
		ASSERT_EQ(
			world.Device.NamesOf(EOp::BuildBlas),
			Names({ "Model M3", "Model M1", "Model M6", "Model M2", "Model M5", "Model M4" }))
			<< "seed " << seed;
		EXPECT_EQ(world.Pool.GetStats().BlasDeferred, 4u) << "seed " << seed;
		ExpectClean(world);
	}
	EXPECT_GT(differentUseOrders, 50u) << "the seeds did not move the use order";
}

// Decision 18: the RT stream is the version's flag, never its CPU copy. (a) bHasRtStream false with a non-empty RtVertices
// span: the mesh is published with no RT buffer and no RT write (its charge the vertex and index buffers'), and its model asks
// for no record: nothing queued, nothing built, the pool idle - the model is drawn in raster. (b) bHasRtStream true with an
// empty span: the pool sizes the RT stream from the vertex count and has no CPU copy to write it from (the one source until
// M12's file-source writes), so the mesh fails at its issue in one LOAD001 line naming the missing copy, makes no buffer and
// has nothing built over it. (c) The flag with its copy builds. Seen failing at K1's code (the stream read from the span):
// (a) made an RT buffer, wrote it and built a BLAS; (b) published with no RT buffer.
TEST(BlasQueueTest, TheRtStreamIsTheFlagNeverTheCpuCopy)
{
	CQueueWorld world;
	const test::CLogCapture capture;
	SSyntheticMesh noFlag = world.Mesh(40u, 120u, 2u, 1u, true);
	noFlag.Streams.bHasRtStream = false;
	SSyntheticMesh noCopy = world.Mesh(30u, 90u, 1u, 2u, false);
	noCopy.Streams.bHasRtStream = true;
	const SSyntheticMesh both = world.Mesh(20u, 60u, 1u, 3u, true);
	ASSERT_FALSE(noFlag.Streams.RtVertices.empty());
	ASSERT_TRUE(noCopy.Streams.RtVertices.empty());
	const HAsset meshNoFlag = world.AddMesh("No flag", noFlag);
	const HAsset meshNoCopy = world.AddMesh("No copy", noCopy);
	const HAsset meshBoth = world.AddMesh("Both", both);
	const HAsset modelNoFlag = world.NewSlot("Model no flag");
	const HAsset modelNoCopy = world.NewSlot("Model no copy");
	const HAsset modelBoth = world.NewSlot("Model both");
	for (const HAsset mesh : { meshNoFlag, meshNoCopy, meshBoth })
	{
		world.Pool.AddGpuUse(mesh);
	}
	world.Tick();

	// (a)
	const graphics::SGeometryBuffers* const published = world.Pool.GetBuffers(meshNoFlag);
	ASSERT_NE(published, nullptr) << "drawn in raster";
	const CFakeGeometryDevice::SBufferSet& set = world.Device.Sets[published->Gpu.Index];
	EXPECT_EQ(set.Sizes[static_cast<uint32>(graphics::EGeometryStream::RtVertices)], 0u) << "no RT buffer";
	EXPECT_EQ(set.Buffers[static_cast<uint32>(graphics::EGeometryStream::RtVertices)], nullptr);
	EXPECT_EQ(published->Gpu.RtVertexSrv, ~0u);
	const auto placed = [] (uint64 Bytes)
	{
		const uint64 alignment = graphics::rhi::GpuBufferPlacementAlignment;
		return (Bytes + alignment - 1u) / alignment * alignment;
	};
	EXPECT_EQ(
		world.Pool.GetSlotState(meshNoFlag).Bytes, placed(noFlag.VertexBytes.size()) + placed(noFlag.IndexBytes.size()))
		<< "charged for the raster streams alone";
	EXPECT_EQ(world.Ask(modelNoFlag, meshNoFlag, "Model no flag"), nullptr);
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 0u) << "no record asked for";
	EXPECT_TRUE(world.Pool.IsIdle());

	// (b)
	EXPECT_EQ(world.Pool.GetBuffers(meshNoCopy), nullptr);
	EXPECT_TRUE(world.Pool.GetSlotState(meshNoCopy).bFailed);
	EXPECT_EQ(CountLines(capture, "has no CPU copy of its size"), 1u);
	EXPECT_EQ(world.Device.NamesOf(EOp::Create), Names({ "No flag", "Both" }))
		<< "no buffer made for the mesh that cannot be written";
	EXPECT_EQ(world.Ask(modelNoCopy, meshNoCopy, "Model no copy"), nullptr);

	// (c)
	EXPECT_EQ(world.Ask(modelBoth, meshBoth, "Model both"), nullptr);
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_EQ(world.Device.NamesOf(EOp::BuildBlas), Names({ "Model both" })) << "the flag with its copy builds, alone";
	EXPECT_NE(world.Pool.FindBlas(modelBoth), nullptr);
	EXPECT_EQ(world.Pool.FindBlas(modelNoFlag), nullptr);
	EXPECT_EQ(world.Pool.FindBlas(modelNoCopy), nullptr);
	EXPECT_TRUE(world.Pool.IsIdle());
	world.Pool.ReleaseBlas(modelBoth);
	ExpectClean(world);
}

// ---------------- The GPU scene's read after serving ----------------

// [17]: a BLAS ServeBlasQueue built is named by the TLAS instance of the Update that built it: the scene reads each frame
// instance's BLAS from the pool after serving, so that Update's instance names it (its entry holds the built structure:
// here the fake's bytes). Before it the model is no instance because nothing is published yet; at the default its mesh
// publishes in the Update its record is built. Seen failing with that read removed (the entry keeping EnsureBlas's answer,
// null while queued): the model is still an instance in the Update that built the BLAS, an inactive one (decision 17), so
// TlasInstances is 1 all the same and the case fails on the entry's BLAS (bBlas false, BlasBytes 0). The scene's part
// runs Update's own model sequence (CGpuScene::UpdateModelEntries through CGpuSceneTestAccess::UpdateModels): seen failing
// too with ServeBlases moved above the EnsureModel loop in that member (nothing built in the Update that published).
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
			EXPECT_EQ(update.TlasInstances, 0u) << "frame " << frame << ": not published yet";
			continue;
		}
		EXPECT_EQ(world.Stats().BlasBuilt, 1u);
		EXPECT_EQ(update.TlasInstances, 1u) << "the Update that built the BLAS names it";
		EXPECT_TRUE(update.bChanged);
		const CGpuSceneTestAccess::SModelEntryView entry =
			CGpuSceneTestAccess::ModelEntry(world.Scene, model.GetSlot());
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

	const CGpuSceneTestAccess::SModelUpdate update = CGpuSceneTestAccess::UpdateModels(
		world.Scene, world.Render, std::span<const graphics::SSceneInstance>(&instance, 1u), [] {});
	const SGeometryPoolStats after = world.Stats();
	EXPECT_EQ(after.BlasBuilt, before.BlasBuilt + 1u) << "built in the Update with no residency tick";
	EXPECT_EQ(update.TlasInstances, 1u);
	EXPECT_EQ(after.BuffersCreated, before.BuffersCreated) << "the kept mesh re-used: no write";
	EXPECT_EQ(after.UploadedBytes, before.UploadedBytes);
	EXPECT_EQ(after.BlasQueued, 0u);
	EXPECT_TRUE(pool.IsIdle());
	EXPECT_EQ(world.Device.Violations, 0u);
}


// ---------------- K2F: the landing that restarts the path-traced histories (M9b decision 43 item 6) ----------------


namespace
{
// A transient masked material (AlphaMode Mask: its sections are not opaque, so a model of it keys another BLAS record than
// the same mesh under an opaque material), Ready on return.
assets::TAssetPtr<graphics::SMaterial> MakeMaskedMaterial (CGpuSceneWorld& World, uint64 Identity)
{
	graphics::SMaterial material;
	material.AlphaMode = graphics::EAlphaMode::Mask;
	const SAssetHeapBlock chunk = MakeTransientMaterialChunk(material);
	CStreamableHandle handle = CAssetStage::RegisterTransient(
		World.World().Get(), SDerivedIdentity { "BlasQueueTest", Identity }, FStringView("frt.Material"),
		std::span<const SAssetHeapBlock>(&chunk, 1u));
	return handle.Get<graphics::SMaterial>(0u);
}


// Three fans of 1 to 3 triangles (A, B, C), one transient material, as instances of keys 1, 2, 3, over a scene whose pool is
// attached at BlasBuildsPerFrame Count.
struct SFanScene
{
	explicit SFanScene (uint32 Count)
		: World(WithBlasBuildsPerFrame(Count))
	{
		Material = test::MakeMaterial(World, 0.5f, 60u);
		for (uint32 triangles = 1u; triangles <= 3u; ++triangles)
		{
			Models.push_back(graphics::SRenderModel::FromMesh(test::MakeFan(triangles, 1.0f), Material));
			EXPECT_TRUE(Models.back().IsReady());
			Instances.push_back(test::InstanceOf(Models.back(), triangles));
		}
	}

	// Frames drawing all three until they are TLAS instances (at most eight); that Update's result.
	CGpuSceneTestAccess::SModelUpdate Publish ()
	{
		CGpuSceneTestAccess::SModelUpdate update;
		for (uint32 frame = 0u; frame < 8u && update.TlasInstances == 0u; ++frame)
		{
			update = World.Frame(Instances);
		}
		return update;
	}

	CGpuSceneWorld World;
	assets::TAssetPtr<graphics::SMaterial> Material;
	std::vector<assets::TAssetPtr<graphics::SRenderModel>> Models;
	std::vector<graphics::SSceneInstance> Instances;
};


// The same three fans drawn for eight Updates at BlasBuildsPerFrame Count (bFailTheFirstWaitingBuild: the fake fails the
// first build after the publishing Update's): per Update, the scene's HasDeferredBlasLanded, whether the Update changed the
// scene (UpdateModels' bChanged, Update's own rule), its TLAS instance count and the pool's BlasDeferred after it.
struct SThreeFans
{
	std::vector<bool> Landed;
	std::vector<bool> Changed;
	std::vector<uint32> Instances;
	std::vector<uint32> Deferred;
	uint32 BlasBuilt = 0u;
};


SThreeFans DrawThreeFans (uint32 Count, bool bFailTheFirstWaitingBuild)
{
	SFanScene scene(Count);
	SThreeFans drawn;
	bool bPublished = false;
	for (uint32 frame = 0u; frame < 8u; ++frame)
	{
		const CGpuSceneTestAccess::SModelUpdate update = scene.World.Frame(scene.Instances);
		drawn.Landed.push_back(update.bDeferredBlasLanded);
		drawn.Changed.push_back(update.bChanged);
		drawn.Instances.push_back(update.TlasInstances);
		drawn.Deferred.push_back(scene.World.Stats().BlasDeferred);
		EXPECT_EQ(update.bDeferredBlasLanded, scene.World.Scene.HasDeferredBlasLanded());
		if (!bPublished && update.TlasInstances != 0u && bFailTheFirstWaitingBuild)
		{
			scene.World.Device.FailBuilds = 1u;   // the next build: the first that waited
		}
		bPublished = bPublished || update.TlasInstances != 0u;
	}
	drawn.BlasBuilt = scene.World.Stats().BlasBuilt;
	EXPECT_TRUE(scene.World.Scene.GetGeometry().IsIdle()) << "BlasBuildsPerFrame " << Count;
	EXPECT_EQ(scene.World.Device.Violations, 0u);
	return drawn;
}

// The Update the three fans first publish in (the first with TLAS instances), or Landed.size() when none did.
size_t PublishingUpdate (const SThreeFans& Drawn)
{
	return static_cast<size_t>(
		std::find_if(Drawn.Instances.begin(), Drawn.Instances.end(), [] (uint32 N) { return N != 0u; })
		- Drawn.Instances.begin());
}
}


// The scene reports a landing in each Update in which a model that was an inactive instance gets its BLAS, and only then: at
// BlasBuildsPerFrame = 1, three models published in one Update build one BLAS an Update, so HasDeferredBlasLanded reads false
// in the publishing Update (its one build is the first model's, an instance with its BLAS from its first Update), true in
// each of the next two (two landings in consecutive Updates, each raising it), and false again once every model has its BLAS
// (not carried over), every true Update one BlasDeferred increment; at 0 (unlimited) all three are built in the publishing
// Update and it never reads true. From the publishing Update on, an Update changes the scene (bChanged: the path tracer's
// accumulation restarts) when it publishes or lands a BLAS, and not after the last landing. Seen failing with the flag never
// raised (false in the two landing Updates), with it kept from Update to Update (true after the last landing), with an
// entry's inactive mark never cleared (true after it), and with a new entry taken for an inactive instance (true in the
// publishing Update, at 0 too); and, for bChanged, with CGpuScene::UpdateModelEntries' BlasBuilt check moved above its
// ServeBlases (Update's own sequence, which UpdateModels runs: false in both landing Updates at 1).
TEST(BlasQueueTest, TheSceneReportsADeferredLandingInEachUpdateThatBuildsOneAndNeverAtZero)
{
	FRT_TEST_MEMORY_POOL();
	const SThreeFans one = DrawThreeFans(1u, false);
	const SThreeFans unlimited = DrawThreeFans(0u, false);
	const size_t published = PublishingUpdate(one);
	ASSERT_LT(published + 4u, one.Landed.size()) << "published too late in eight Updates";
	EXPECT_EQ(PublishingUpdate(unlimited), published) << "the queue moves no publication";
	for (size_t update = 0u; update < one.Landed.size(); ++update)
	{
		const bool bLanding = update == published + 1u || update == published + 2u;
		EXPECT_EQ(static_cast<bool>(one.Landed[update]), bLanding)
			<< "Update " << update << " at 1 (published in " << published << ")";
		EXPECT_EQ(one.Deferred[update], update <= published ? 0u : update == published + 1u ? 1u : 2u)
			<< "Update " << update << " at 1";
		EXPECT_FALSE(unlimited.Landed[update]) << "Update " << update << " at 0";
		EXPECT_EQ(unlimited.Deferred[update], 0u) << "Update " << update << " at 0";
		if (update >= published)
		{
			EXPECT_EQ(static_cast<bool>(one.Changed[update]), update == published || bLanding)
				<< "Update " << update << " at 1: a landing changes the scene";
			EXPECT_EQ(static_cast<bool>(unlimited.Changed[update]), update == published)
				<< "Update " << update << " at 0";
		}
	}
	EXPECT_EQ(one.BlasBuilt, 3u);
	EXPECT_EQ(unlimited.BlasBuilt, 3u);
}

// A failed build lands nothing in the scene either: at BlasBuildsPerFrame = 1, the three models' second build (the first that
// waited) fails, so the Update that tried it reads false; the third, which waited and succeeds, reads true in the next; the
// failed model stays an inactive instance, never built again, and never reads as a landing. Seen failing with an inactive
// instance's mark read without its BLAS (true in the failing Update and every one after).
TEST(BlasQueueTest, TheSceneReportsNoLandingForAFailedBuildThatWaited)
{
	FRT_TEST_MEMORY_POOL();
	const test::CLogCapture capture;
	const SThreeFans drawn = DrawThreeFans(1u, true);
	const size_t published = PublishingUpdate(drawn);
	ASSERT_LT(published + 3u, drawn.Landed.size()) << "published too late in eight Updates";
	for (size_t update = 0u; update < drawn.Landed.size(); ++update)
	{
		EXPECT_EQ(static_cast<bool>(drawn.Landed[update]), update == published + 2u)
			<< "Update " << update << " (published in " << published << ")";
		EXPECT_EQ(drawn.Deferred[update], update < published + 2u ? 0u : 1u) << "Update " << update;
	}
	EXPECT_EQ(drawn.BlasBuilt, 2u) << "the failed one is settled";
	EXPECT_EQ(CountLines(capture, "could not be built"), 1u);
}

// The landing follows the model, not its record's wait (K2F review): at BlasBuildsPerFrame = 1, A, B and C publish in one
// Update (A built, B and C inactive instances) and B lands in the next. In the one after, C's model flips its opacity while
// its record still waits (its payload now names the same fan - deduplicated into C's mesh slot, decision 19 - under a masked
// material: a new key), so that record goes unbuilt and C's new record is built in its first serve. No build waited in that
// Update (BlasDeferred stays at B's 1), yet C enters the TLAS after Updates as an inactive instance, so the scene reports a
// landing there. Seen failing with the flag taken from the serve's builds that waited (K2F's first rule, the pool's
// BlasDeferred increment): false in C's Update.
TEST(BlasQueueTest, AModelWhoseKeyChangedWhileItsRecordWaitedLandsWhenItsNewRecordIsBuiltInItsFirstServe)
{
	FRT_TEST_MEMORY_POOL();
	SFanScene scene(1u);
	const assets::TAssetPtr<graphics::SMaterial> masked = MakeMaskedMaterial(scene.World, 61u);
	const assets::TAssetPtr<graphics::SRenderModel> flipped =
		graphics::SRenderModel::FromMesh(test::MakeFan(3u, 1.0f), masked);
	ASSERT_TRUE(flipped.IsReady());
	ASSERT_EQ(flipped->Mesh.Handle, scene.Models[2]->Mesh.Handle)
		<< "the same fan shares C's mesh slot: only the opacity differs";

	CGpuSceneTestAccess::SModelUpdate update = scene.Publish();
	ASSERT_EQ(update.TlasInstances, 3u);
	EXPECT_EQ(update.InactiveInstances, 2u) << "A built in its first serve; B and C wait";
	EXPECT_FALSE(update.bDeferredBlasLanded);
	update = scene.World.Frame(scene.Instances);
	EXPECT_TRUE(update.bDeferredBlasLanded) << "B lands";
	EXPECT_EQ(update.InactiveInstances, 1u) << "C still waits";
	EXPECT_EQ(scene.World.Stats().BlasDeferred, 1u);

	// C's slot, its payload swapped for the flipped one (as a reload's payload swap hands it to extraction).
	std::vector<graphics::SSceneInstance> swapped = scene.Instances;
	swapped[2].Model = flipped.Get();
	const uint32 builtBefore = scene.World.Stats().BlasBuilt;
	update = scene.World.Frame(swapped);
	EXPECT_EQ(scene.World.Stats().BlasBuilt, builtBefore + 1u) << "C's new record, built in its first serve";
	EXPECT_EQ(scene.World.Stats().BlasDeferred, 1u) << "no build waited: C's old record went unbuilt";
	ASSERT_EQ(update.TlasInstances, 3u);
	EXPECT_EQ(update.InactiveInstances, 0u);
	EXPECT_TRUE(update.bDeferredBlasLanded) << "C was an inactive instance and has its BLAS now";
	update = scene.World.Frame(swapped);
	EXPECT_FALSE(update.bDeferredBlasLanded) << "not carried over";
	EXPECT_EQ(scene.World.Stats().BlasBuilt, 3u) << "A's, B's and C's new record; C's first went unbuilt";
	EXPECT_EQ(scene.World.Device.CountOps(EOp::BuildBlas), 3u);
	EXPECT_TRUE(scene.World.Scene.GetGeometry().IsIdle());
	EXPECT_EQ(scene.World.Device.Violations, 0u);
}

// A record built while its model is not drawn lands when the model is drawn with it again (K2F review): at
// BlasBuildsPerFrame = 1, A, B and C publish in one Update (A built, B and C inactive instances); the next two Updates draw A
// and B only. The first lands B (true). In the second C's record is built though C is not drawn (decision 16): no instance
// gains a BLAS, so no landing is reported while C is absent from both images. The Update that draws C again names its BLAS
// from its first ask, and C was an inactive instance the last time it was one, so that Update reports the landing. Seen
// failing with the flag taken from the serve's builds that waited (true while C was not drawn, false when it came back), and
// with an entry's inactive mark dropped in an Update that does not draw its model (false when C came back).
TEST(BlasQueueTest, ARecordBuiltWhileItsModelIsNotDrawnLandsInTheUpdateThatDrawsTheModelAgain)
{
	FRT_TEST_MEMORY_POOL();
	SFanScene scene(1u);
	const std::vector<graphics::SSceneInstance> withoutC = { scene.Instances[0], scene.Instances[1] };

	CGpuSceneTestAccess::SModelUpdate update = scene.Publish();
	ASSERT_EQ(update.TlasInstances, 3u);
	EXPECT_EQ(update.InactiveInstances, 2u) << "A built in its first serve; B and C wait";
	EXPECT_FALSE(update.bDeferredBlasLanded);
	update = scene.World.Frame(withoutC);
	EXPECT_TRUE(update.bDeferredBlasLanded) << "B lands";
	EXPECT_EQ(update.TlasInstances, 2u);
	EXPECT_EQ(scene.World.Stats().BlasDeferred, 1u);
	const uint32 builtBefore = scene.World.Stats().BlasBuilt;
	update = scene.World.Frame(withoutC);
	EXPECT_EQ(scene.World.Stats().BlasBuilt, builtBefore + 1u) << "C's record, built though C is not drawn";
	EXPECT_EQ(scene.World.Stats().BlasDeferred, 2u) << "it waited";
	EXPECT_FALSE(update.bDeferredBlasLanded) << "no instance gained a BLAS: C is in neither image";
	update = scene.World.Frame(withoutC);
	EXPECT_FALSE(update.bDeferredBlasLanded);
	update = scene.World.Frame(scene.Instances);
	ASSERT_EQ(update.TlasInstances, 3u);
	EXPECT_EQ(update.InactiveInstances, 0u);
	EXPECT_TRUE(update.bDeferredBlasLanded) << "C, an inactive instance when it was last drawn, is in the TLAS now";
	update = scene.World.Frame(scene.Instances);
	EXPECT_FALSE(update.bDeferredBlasLanded) << "not carried over";
	EXPECT_EQ(scene.World.Stats().BlasBuilt, 3u);
	EXPECT_TRUE(scene.World.Scene.GetGeometry().IsIdle());
	EXPECT_EQ(scene.World.Device.Violations, 0u);
}

#endif
