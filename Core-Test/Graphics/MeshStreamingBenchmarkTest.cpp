// The geometry runtime's benchmarks (M9a decisions 46, 58; pieces R9a and R9b; AssetManager-Design §8.5's "Finalize <= 0.2 ms
// per mesh whatever its size", reported as a target, never a failure): what the GpuGeometry pool costs the main thread, over
// its fake device side (CFakeGeometryDevice, timed) and the fake I/O backend's GPU buffer writes, behind a streamable
// manager whose pools the test registers as the renderer does. Every case runs in Release too, and joins the nightly's
// registry filter as a new figure (judged by RelativePerf from the next milestone).
//
// R9a's pool cases: the meshes are admitted to the pool the way frt.Mesh's Finalize admits them (Admit under the slot, its
// streams TAssetSpans over CAssetHeap blocks), from synthetic meshes (FakeGeometryDevice.h's MakeSyntheticMesh).
// - SixtyFourCookedMeshesFinalizeThroughThePool: 64 meshes of 256 vertices and 768 indices (with the RT stream), one untimed
//   warm-up pass, then the median of 5 passes, each a new manager, dispatcher and pool; a pass admits the 64 meshes, adds a
//   GPU use of each and runs frames - the full Pump, then the GPU tick - until all 64 published (decision 26: the tick waits
//   for its batch and publishes in it, so one frame). Figures: IssueUsPerMesh (the GPU ticks' main-thread CPU time per mesh:
//   the buffers created in use order, each stream's writes, the dispatcher's and the backend's Issue, the wait, publication,
//   less the fake device's own calls) and DeviceUsPerMesh (those calls' CPU time, which allocate and zero each buffer: not
//   the pool's cost, reported). Each pass checks that every mesh published, in one batch, and that a mesh's streams on the
//   fake GPU are its own bytes.
// - IdlePumpWithTwoHundredResidentMeshes: 200 small meshes published, a BLAS built over each and compacted, then the median
//   of 1000 idle frames - the full Pump, which ticks the pool's CPU side, and the GPU tick (IdlePumpUs): what every frame
//   pays for 200 resident meshes.
// R9b's cases, once frt.Mesh loads: the meshes loaded through it over loose cooked chunks the test writes (WriteCookedMesh
// and the chunk writer, read through CLooseChunkSource), FinalizeUsPerMesh in the first case (target 200 us), and
// OneLargeCookedMeshFinalizesWithoutACopy (FinalizeUsLargeMesh: one Sponza-sized mesh of 192k vertices, target 200 us).
//
// Clocks: IdlePumpUs is wall time; IssueUsPerMesh and DeviceUsPerMesh are the main thread's CPU time (QueryThreadCycleTime,
// test::dataset::GetThreadCpuSeconds), so the tick's wait for the fake backend's completion thread is not counted and a
// preemption while other builds run is not either; without a thread clock they fall back to wall time.
//
// Guards: none yet. Decision 59's guards are set by the orchestrator from its runs on the merged tip (three whole Development
// and Release Core-Test runs, ten runs alone), in a named commit; until then each figure is reported. Headless builds
// compile no pool.
#include <gtest/gtest.h>

#if !defined(FRT_HEADLESS)

#include <algorithm>
#include <chrono>
#include <optional>
#include <span>
#include <vector>

#include "TestCommon.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Runtime/DataAssetFixture.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Graphics/FakeGeometryDevice.h"

#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MeshType.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Graphics/Render/Scene/GpuGeometryPool.h"

using namespace frt;
using namespace frt::assets;
using bench::CheckBudget;
using bench::SBudget;
using frt::graphics::EGeometryStream;
using frt::test::MakeSyntheticMesh;
using frt::test::SSyntheticMesh;


namespace
{
constexpr const char* Prefix = "[meshes]";
constexpr double WaitSeconds = 20.0;

[[nodiscard]] double NowSeconds ()
{
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The calling thread's CPU time in seconds where the platform has a thread clock (Windows), else the wall clock.
[[nodiscard]] double ThreadSeconds ()
{
	const double cpu = test::dataset::GetThreadCpuSeconds();
	return cpu >= 0.0 ? cpu : NowSeconds();
}

[[nodiscard]] double Median (std::vector<double> Values)
{
	std::sort(Values.begin(), Values.end());
	return Values.empty() ? 0.0 : Values[Values.size() / 2u];
}

// The fake device, timed: the CPU time its calls take (Create allocates and zeroes each buffer's bytes). Main thread.
class CTimedGeometryDevice final : public graphics::IGeometryDeviceOps
{
public:
	graphics::SGeometryGpu Create (const graphics::SGeometryCreateDesc& Desc) override
	{
		const double start = ThreadSeconds();
		const graphics::SGeometryGpu gpu = Device.Create(Desc);
		Seconds += ThreadSeconds() - start;
		return gpu;
	}
	void Publish (const graphics::SGeometryGpu& Geometry, const platform::SNativeFence& Fence, graphics::CRenderContext& Render) override
	{
		const double start = ThreadSeconds();
		Device.Publish(Geometry, Fence, Render);
		Seconds += ThreadSeconds() - start;
	}
	void Release (const graphics::SGeometryGpu& Geometry) override
	{
		const double start = ThreadSeconds();
		Device.Release(Geometry);
		Seconds += ThreadSeconds() - start;
	}
	graphics::SBlasGpu BuildBlas (const graphics::SBlasBuildDesc& Desc, graphics::CRenderContext& Render) override
	{
		return Device.BuildBlas(Desc, Render);
	}
	uint64 RequestCompaction (const graphics::SBlasGpu& Blas) override { return Device.RequestCompaction(Blas); }
	graphics::SBlasGpu Compact (const graphics::SBlasGpu& Blas, uint64 CompactedBytes, graphics::CRenderContext& Render) override
	{
		return Device.Compact(Blas, CompactedBytes, Render);
	}
	void ReleaseBlas (const graphics::SBlasGpu& Blas) override { Device.ReleaseBlas(Blas); }

	test::CFakeGeometryDevice Device;
	double Seconds = 0.0;   // CPU time
};

/**
 * One run of the renderer's geometry set-up: the test's streamable world (a manager over the fake I/O backend, its
 * dispatcher and slot table), the pool over the timed fake device registered with the manager, attached to its dispatcher
 * and installed, the fake backend given a device, a render context whose external waits are cleared after each frame as
 * the renderer clears them. Meshes are owned by slots of the world's table, admitted as frt.Mesh's Finalize admits them.
 * Torn down as the renderer's detach does it (M8 decision 16), the slots freed before the world goes.
 */
class CMeshRun
{
public:
	CMeshRun ()
		: World(MakeWorldDesc())
	{
		Pool.Initialize(Device);
		World.Engine().RegisterPool(Pool);
		World.Engine().AttachGpuDevice(&DeviceToken);
		Pool.Attach(World.Engine().GetIoDispatcher(), SGpuResidencyDesc {});
		Installed.emplace(Pool);
		Render.ExternalWaits = &Waits;
	}

	~CMeshRun ()
	{
		(void)Pool.DrainForDetach(WaitSeconds);
		World.Engine().UnregisterPool(Pool);
		Installed.reset();
		Pool.ReleaseAll();
		World.Engine().AttachGpuDevice(nullptr);
		Meshes.clear();   // their blocks go back into the world's heap
		for (const HAsset slot : Slots)
		{
			World.Table.FreeSlot(slot);
		}
		EXPECT_EQ(Device.Device.Violations, 0u);
	}

	CMeshRun (const CMeshRun&) = delete;
	CMeshRun& operator= (const CMeshRun&) = delete;

	// A published slot (ContentVersion 1).
	HAsset NewSlot ()
	{
		SSlotInit init;
		init.Id64 = SAssetId64 { 0x6D65736800000000ull + ++NextId };
		init.bMapId = false;
		const HAsset slot = World.Table.CreateSlot(init);
		(void)World.Table.BumpContentVersion(slot);
		Slots.push_back(slot);
		return slot;
	}

	// Count meshes (each its own seed) admitted under slots of their own, a model slot each beside them.
	void AddMeshes (uint32 Count, uint32 Vertices, uint32 Indices)
	{
		for (uint32 i = 0u; i < Count; ++i)
		{
			Meshes.push_back(MakeSyntheticMesh(Vertices, Indices, 1u, i + 1u, true, &World.Heap));
			const HAsset mesh = NewSlot();
			MeshSlots.push_back(mesh);
			ModelSlots.push_back(NewSlot());
			Pool.Admit(mesh, SIssueOrder { ++NextOrder, 0u }, Meshes.back().Streams);
		}
	}

	// One frame: the full Pump, then the GPU tick (its CPU time into TickSeconds), the waits cleared.
	void Frame ()
	{
		World.Pump();
		Render.FrameNumber = World.Frame;
		const double start = ThreadSeconds();
		World.Engine().TickGpu(Render);
		TickSeconds += ThreadSeconds() - start;
		Waits.clear();
	}

	// A GPU use of every mesh, then frames until all are published and nothing waits to be written; false after WaitSeconds.
	// (The pool is not idle until each drawn model has its BLAS, which this does not build.)
	bool UseAll ()
	{
		for (const HAsset mesh : MeshSlots)
		{
			Pool.AddGpuUse(mesh);
		}
		const double deadline = NowSeconds() + WaitSeconds;
		while (Pool.GetStats().Published < MeshSlots.size() || Pool.GetStats().PendingCount != 0u)
		{
			if (NowSeconds() > deadline)
			{
				return false;
			}
			Frame();
		}
		return true;
	}

	// Whether mesh Index's streams on the fake GPU are its own bytes.
	[[nodiscard]] bool HoldsItsBytes (size_t Index) const
	{
		const graphics::SGeometryBuffers* const buffers = Pool.GetBuffers(MeshSlots[Index]);
		if (buffers == nullptr || buffers->Gpu.Index >= Device.Device.Sets.size())
		{
			return false;
		}
		const test::CFakeGeometryDevice::SBufferSet& set = Device.Device.Sets[buffers->Gpu.Index];
		const SSyntheticMesh& mesh = Meshes[Index];
		return set.Read(EGeometryStream::Vertices) == mesh.VertexBytes && set.Read(EGeometryStream::Indices) == mesh.IndexBytes
			&& set.Read(EGeometryStream::RtVertices) == mesh.RtVertexBytes;
	}

	test::CStreamableTestWorld World;
	CTimedGeometryDevice Device;
	graphics::CGpuGeometryPool Pool;
	std::optional<CScopedGeometryPool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	std::vector<SSyntheticMesh> Meshes;
	std::vector<HAsset> MeshSlots;
	std::vector<HAsset> ModelSlots;
	std::vector<HAsset> Slots;
	double TickSeconds = 0.0;   // the GPU ticks' CPU time
	uint64 NextId = 0u;
	uint64 NextOrder = 0u;
	int DeviceToken = 0;

private:
	static test::SStreamableWorldDesc MakeWorldDesc ()
	{
		test::SStreamableWorldDesc desc;
		desc.Name = "MeshBench";
		return desc;
	}
};
}


TEST(MeshStreamingBenchmarkTest, SixtyFourCookedMeshesFinalizeThroughThePool)
{
	FRT_TEST_MEMORY_POOL();
	constexpr uint32 Count = 64u;
	constexpr uint32 Passes = 5u;
	std::vector<double> issueUs;
	std::vector<double> deviceUs;
	for (uint32 pass = 0u; pass <= Passes; ++pass)
	{
		CMeshRun run;
		run.AddMeshes(Count, 256u, 768u);
		ASSERT_TRUE(run.UseAll()) << "pass " << pass;
		const SGeometryPoolStats stats = run.Pool.GetStats();
		EXPECT_EQ(stats.Published, Count);
		EXPECT_EQ(stats.BuffersCreated, 3u * Count);
		EXPECT_EQ(stats.Failed, 0u);
		EXPECT_EQ(run.Device.Device.CountOps(test::CFakeGeometryDevice::EOp::Publish), Count) << "every mesh published once";
		EXPECT_EQ(run.World.Frame, 1u) << "one frame: the tick waited for its one batch and published it";
		EXPECT_TRUE(run.HoldsItsBytes(Count - 1u));
		if (pass == 0u)
		{
			continue;   // the warm-up
		}
		issueUs.push_back((run.TickSeconds - run.Device.Seconds) * 1e6 / Count);
		deviceUs.push_back(run.Device.Seconds * 1e6 / Count);
	}
	CheckBudget(Prefix, "IssueUsPerMesh", Median(issueUs), SBudget {}, "us",
		"(median of 5 passes: the GPU ticks' CPU time per mesh, less the fake device's calls; 64 meshes of 256 vertices)");
	CheckBudget(Prefix, "DeviceUsPerMesh", Median(deviceUs), SBudget {}, "us",
		"(median of 5 passes: the fake device's calls' CPU time inside those ticks, not the pool's cost)", false);
}

TEST(MeshStreamingBenchmarkTest, IdlePumpWithTwoHundredResidentMeshes)
{
	FRT_TEST_MEMORY_POOL();
	constexpr uint32 Count = 200u;
	constexpr uint32 IdleCalls = 1000u;
	CMeshRun run;
	run.AddMeshes(Count, 64u, 96u);
	ASSERT_TRUE(run.UseAll());
	// A BLAS over each mesh (its model's), then the frames up to their compaction (the build's frame + MaxFramesInFlight + 1).
	std::vector<uint8> opaque(1u, uint8 { 1u });
	for (uint32 frame = 0u; frame <= graphics::rhi::MaxFramesInFlight + 1u; ++frame)
	{
		for (size_t i = 0u; i < run.MeshSlots.size(); ++i)
		{
			graphics::SBlasInputs inputs;
			inputs.Mesh = run.MeshSlots[i];
			inputs.OpaqueSections = opaque;
			inputs.OpacitySignature = 1u;
			(void)run.Pool.EnsureBlas(run.ModelSlots[i], inputs, run.Render);
		}
		run.Pool.UpdateCompaction(run.Render);
		run.Frame();
	}
	const SGeometryPoolStats settled = run.Pool.GetStats();
	ASSERT_EQ(settled.ResidentCount, Count);
	ASSERT_EQ(settled.BlasBuilt, Count);
	ASSERT_EQ(settled.Compacted, Count);
	(void)run.Pool.TakePublishedCount();
	std::vector<double> idle;
	idle.reserve(IdleCalls);
	for (uint32 call = 0u; call < IdleCalls; ++call)
	{
		const double start = NowSeconds();
		run.Frame();
		idle.push_back((NowSeconds() - start) * 1e6);
	}
	EXPECT_EQ(run.Pool.TakePublishedCount(), 0u) << "an idle frame publishes nothing";
	const SGeometryPoolStats after = run.Pool.GetStats();
	EXPECT_EQ(after.Released, settled.Released) << "an idle frame releases nothing";
	EXPECT_EQ(after.BuffersCreated, settled.BuffersCreated);
	EXPECT_TRUE(run.Pool.IsIdle());
	CheckBudget(Prefix, "IdlePumpUs", Median(idle), SBudget {}, "us",
		"(median of 1000 frames: the full Pump and the GPU tick, 200 meshes published with their BLASes, nothing to do)");
}

#endif
