// The geometry runtime's benchmarks (M9a decisions 46, 58; pieces R9a and R9b; AssetManager-Design §8.5's "Finalize <= 0.2 ms
// per mesh whatever its size", reported as a target, never a failure): what the GpuGeometry pool costs the main thread, over
// its fake device side (CFakeGeometryDevice, timed) and the fake I/O backend's GPU buffer writes, behind a streamable
// manager whose pools the test registers as the renderer does. Every case runs in Release too, and joins the nightly's
// registry filter as a new figure (judged by RelativePerf from the next milestone).
//
// R9b's cooked cases load synthetic meshes through frt.Mesh over loose chunks written by the test and read through
// CLooseChunkSource. The loader is registered in the test's own registry, beside the process's.
// - SixtyFourCookedMeshesFinalizeThroughThePool: 64 meshes of 256 vertices and 768 indices (with the RT stream), one untimed
//   warm-up pass, then the median of 5 passes, each a new manager, dispatcher and pool; a pass loads the 64 meshes, adds a
//   GPU use of each and runs frames - the full Pump, then the GPU tick - until all 64 published (decision 26: the tick waits
//   for its batch and publishes in it, so one frame). Figures: IssueUsPerMesh (the GPU ticks' main-thread CPU time per mesh:
//   the buffers created in use order, each stream's writes, the dispatcher's and the backend's Issue, the wait, publication,
//   less the fake device's own calls) and DeviceUsPerMesh (those calls' CPU time, which allocate and zero each buffer: not
//   the pool's cost, reported), and FinalizeUsPerMesh (including admission to the pool, target 200 us). Each pass checks
//   that every mesh published in one batch and that every mesh's streams on the fake GPU are its own bytes.
// - OneLargeCookedMeshFinalizesWithoutACopy: one Sponza-sized mesh of 192k vertices and 576k indices, the same warm-up
//   and five passes (FinalizeUsLargeMesh, target 200 us). Each pass checks the payload sizes and the live heap footprint.
// R9a's pool case admits synthetic meshes directly, as frt.Mesh's Finalize does.
// - IdlePumpWithTwoHundredResidentMeshes: 200 small meshes published, a BLAS built over each and compacted, then the median
//   of 1000 idle frames - the full Pump, which ticks the pool's CPU side, and the GPU tick (IdlePumpUs): what every frame
//   pays for 200 resident meshes. Its pool is attached with BlasBuildsPerFrame 0 (unlimited, M9b decision 37), so the 200
//   BLASes are built in the first frame, as before M9b's count.
// - DISABLED_IdlePumpWithTwoHundredResidentMeshesOverTheGeometryBudget (M9b decision 5's one-off figure, never a guard, not in
//   the normal suite or the nightly: run with --gtest_also_run_disabled_tests in an orchestrator window): the same, the pool
//   attached with a geometry budget below its 200 meshes' charge, every mesh used, so each TickCpu finds the pool over
//   budget with nothing kept (the LRU's one comparison more, never a sort); IdlePumpUs reported beside the unpressured one.
//
// Clocks: IdlePumpUs is wall time. The Finalize, Issue and Device figures use main-thread CPU time (QueryThreadCycleTime,
// test::dataset::GetThreadCpuSeconds), excluding time spent waiting for fake backend completions or preempted by other
// threads. Without a thread clock they fall back to wall time.
//
// Guards (decision 59), from the orchestrator's runs on the merged tip ae450903 on 2026-12-09 (m8_guards.ps1: ten runs
// of the suite alone, CCD0, high priority, and three whole Core-Test runs per build; no build running, the ASUS
// ITERHPGen crash loop active): max(2x the largest reading alone, 2x the median whole-suite reading, 1.25x the largest
// whole-suite reading), rounded up, in Development and Release; each case's comment gives the formula's values.
// DeviceUsPerMesh is the fake device's cost, not the pool's, and stays reported only. Headless builds compile no pool.
#include <gtest/gtest.h>

#if !defined(FRT_HEADLESS)

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Runtime/DataAssetFixture.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/FakeIoBackend.h"
#include "Graphics/FakeGeometryDevice.h"

#include "Assets/AssetId.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/ChunkWriter.h"
#include "Assets/Cook/CookedRegistryWriter.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Io/LooseChunkSource.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/EvictionOrder.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Targets.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "Containers/String.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Graphics/Render/Scene/GpuGeometryPool.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/IoBackend.h"
#include "Platform/Process.h"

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
	virtual graphics::SGeometryGpu Create (const graphics::SGeometryCreateDesc& Desc) override
	{
		const double start = ThreadSeconds();
		const graphics::SGeometryGpu gpu = Device.Create(Desc);
		Seconds += ThreadSeconds() - start;
		return gpu;
	}

	virtual void Publish (
		const graphics::SGeometryGpu& Geometry,
		const platform::SNativeFence& Fence,
		graphics::CRenderContext& Render) override
	{
		const double start = ThreadSeconds();
		Device.Publish(Geometry, Fence, Render);
		Seconds += ThreadSeconds() - start;
	}

	virtual void Release (const graphics::SGeometryGpu& Geometry) override
	{
		const double start = ThreadSeconds();
		Device.Release(Geometry);
		Seconds += ThreadSeconds() - start;
	}

	virtual graphics::SBlasGpu BuildBlas (
		const graphics::SBlasBuildDesc& Desc,
		graphics::CRenderContext& Render) override
	{
		return Device.BuildBlas(Desc, Render);
	}

	virtual uint64 RequestCompaction (const graphics::SBlasGpu& Blas) override
	{
		return Device.RequestCompaction(Blas);
	}

	virtual graphics::SBlasGpu Compact (
		const graphics::SBlasGpu& Blas,
		uint64 CompactedBytes,
		graphics::CRenderContext& Render) override
	{
		return Device.Compact(Blas, CompactedBytes, Render);
	}

	virtual void ReleaseBlas (const graphics::SBlasGpu& Blas) override { Device.ReleaseBlas(Blas); }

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
	// Gpu: the pool's attach settings (its budget: ComputeGpuPoolBudgets' Geometry), the renderer's defaults unless a case
	// asks for budget pressure.
	explicit CMeshRun (const SGpuResidencyDesc& Gpu = SGpuResidencyDesc {})
		: World(MakeWorldDesc())
	{
		Pool.Initialize(Device);
		World.Engine().RegisterPool(Pool);
		World.Engine().AttachGpuDevice(&DeviceToken);
		Pool.Attach(World.Engine().GetIoDispatcher(), Gpu);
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
	// (No BLAS is asked for: the pool is idle once they are published, M9b decision 18.)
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


// A loose cook shared by the warm-up and measured passes.
class CCookedMeshes
{
public:
	CCookedMeshes (uint32 Count, uint32 Vertices, uint32 Indices)
		: Root(
			std::filesystem::temp_directory_path()
			/ FString::Format("FRT Меші {} {}", platform::GetCurrentProcessId(), NextRoot.fetch_add(1u)).ToPath())
	{
		std::error_code ec;
		std::filesystem::create_directories(Root / "Values", ec);
		if (ec)
		{
			ADD_FAILURE() << "could not create the mesh cook directory: " << ec.message();
			return;
		}
		SCookedRegistryDesc desc;
		desc.Target = GetCurrentTarget();
		const std::optional<SCookedTypeDesc> assetType = DescribeCookedAssetType(EAssetTypeIndex::Mesh);
		if (!assetType.has_value())
		{
			ADD_FAILURE() << "missing frt.Mesh cook metadata";
			return;
		}
		desc.Types.push_back(*assetType);
		const std::optional<SCookedTypeDesc> reflected =
			DescribeCookedReflectedType(GetReflectedTypeOf(EAssetTypeIndex::Mesh));
		if (reflected.has_value())
		{
			desc.Types.push_back(*reflected);
		}
		CAssetHeap syntheticHeap;
		for (uint32 i = 0u; i < Count; ++i)
		{
			SSyntheticMesh& mesh =
				Meshes.emplace_back(MakeSyntheticMesh(Vertices, Indices, 1u, i + 1u, true, &syntheticHeap));
			const SAssetId id { MakeGuid(i), 0u };
			Ids.push_back(MakeAssetId64(id));

			SCookedMesh cooked;
			cooked.VertexCount = Vertices;
			cooked.IndexCount = Indices;
			cooked.VertexLayout = EVertexLayout::Vertex72;
			cooked.RtLayout = ERtVertexLayout::Rt28;
			cooked.Flags = MeshFlagHasRtStream;
			const auto& min = mesh.Streams.BoundsMin;
			const auto& max = mesh.Streams.BoundsMax;
			cooked.BoundsMin[0] = min.x;
			cooked.BoundsMin[1] = min.y;
			cooked.BoundsMin[2] = min.z;
			cooked.BoundsMax[0] = max.x;
			cooked.BoundsMax[1] = max.y;
			cooked.BoundsMax[2] = max.z;
			cooked.Sections = std::move(mesh.Sections);
			mesh.Streams = {};   // keep the reference bytes, release the synthetic heap blocks
			std::vector<uint8> header;
			FString error;
			if (!WriteCookedMesh(cooked, header, &error))
			{
				ADD_FAILURE() << error.CStr();
				return;
			}

			const std::filesystem::path values = Root / "Values" / FString::Format("{}.bin", i).ToPath();
			const std::array<std::span<const uint8>, 4> chunks {
				header, mesh.VertexBytes, mesh.IndexBytes, mesh.RtVertexBytes
			};
			std::array<SChunkCopy, chunks.size()> copies;
			std::vector<uint8> bytes;
			for (size_t c = 0u; c < chunks.size(); ++c)
			{
				const std::span<const uint8> chunk = chunks[c];
				SChunkCopy& copy = copies[c];
				copy.File = values;
				copy.Offset = bytes.size();
				copy.StoredSize = static_cast<uint32>(chunk.size());
				copy.RawSize = copy.StoredSize;
				copy.Codec = EChunkCodec::None;
				copy.RawHash = hash::HashContent(chunk);
				copy.Kind = c == 0u ? EIoChunkKind::Header : EIoChunkKind::Bulk;
				bytes.insert(bytes.end(), chunk.begin(), chunk.end());
			}
			if (!platform::WriteFileBytes(values, bytes))
			{
				ADD_FAILURE() << "could not write the value file for mesh " << i;
				return;
			}
			const SChunkFileResult written =
				WriteLooseChunkFile(GetContent() / GetLooseChunkPath(Ids.back()).ToPath(), copies);
			if (!written.bWritten)
			{
				ADD_FAILURE() << written.Error.CStr();
				return;
			}
			SCookedRecordDesc& record = desc.Records.emplace_back();
			record.Id = id;
			record.AssetType = MeshTypeName;
			record.Type = reflected.has_value() ? reflected->Name : FString();
			record.DebugName = FString::Format("/Project/Meshes/M{}.gltf#mesh:#flat", i);
			record.Paths = { record.DebugName };
			record.Chunks = written.Chunks;
		}
		std::vector<uint8> bytes;
		FString error;
		if (!WriteCookedRegistry(desc, bytes, nullptr, &error))
		{
			ADD_FAILURE() << error.CStr();
			return;
		}
		SCookedMountOptions options;
		options.Target = GetCurrentTarget();
		SDiagnostic mountError;
		bMounted = Registry.MountBytes(std::move(bytes), options, "meshes.bin", &mountError);
		EXPECT_TRUE(bMounted) << mountError.Message.CStr();
	}

	~CCookedMeshes ()
	{
		std::error_code ec;
		std::filesystem::remove_all(Root, ec);
	}

	CCookedMeshes (const CCookedMeshes&) = delete;
	CCookedMeshes& operator= (const CCookedMeshes&) = delete;

	[[nodiscard]] std::filesystem::path GetContent () const { return Root / "Content"; }

	std::filesystem::path Root;
	std::vector<SSyntheticMesh> Meshes;
	std::vector<SAssetId64> Ids;
	CCookedRegistry Registry;
	bool bMounted = false;

private:
	static SGuid MakeGuid (uint32 Index)
	{
		SGuid guid;
		guid.Bytes[0] = 0x7Eu;
		guid.Bytes[1] = 0x4Du;
		std::memcpy(guid.Bytes + 4u, &Index, sizeof(Index));
		guid.Bytes[15] = 0x01u;
		return guid;
	}

	static inline std::atomic<uint32> NextRoot { 0u };
};


class CTimedMeshType final : public IAssetType
{
public:
	CTimedMeshType ()
		: Inner(GetMeshAssetType())
		, Info(Inner.GetInfo())
	{
		Info.Runtime = this;
	}

	virtual const SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
	{
		return Inner.Decode(In, Out);
	}

	virtual EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		const double start = ThreadSeconds();
		const EFinalizeResult result = Inner.Finalize(Context, std::move(In), InOutPayload);
		FinalizeSeconds += ThreadSeconds() - start;
		++Finalizes;
		return result;
	}

	virtual void Unload (void* Payload, SUnloadContext& Context) const override { Inner.Unload(Payload, Context); }

	virtual const void* GetPlaceholder (EPlaceholder Kind, reflect::TypeId Type, reflect::TypeId RowType) const override
	{
		return Inner.GetPlaceholder(Kind, Type, RowType);
	}

	virtual IResidencyPool* GetPool () const override { return Inner.GetPool(); }
	virtual uint64 GetReloadCost (const void* Payload) const override { return Inner.GetReloadCost(Payload); }

	mutable double FinalizeSeconds = 0.0;
	mutable uint32 Finalizes = 0u;

private:
	const IAssetType& Inner;
	SAssetTypeInfo Info;
};


class CCookedMeshRun
{
public:
	explicit CCookedMeshRun (CCookedMeshes& Cook)
		: Blocking(platform::CreateBlockingIoBackend())
		, Workers(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT MeshBench" })
		, Source(Cook.Registry, Cook.GetContent())
		, Dispatcher(Fake, Source, Workers, &Heap)
	{
		Fake.SetInner(Blocking.get());
		Table.StartUp();
		const CAssetTypeRegistry& core = CAssetTypeRegistry::Get();
		for (uint32 index = 0u; index < static_cast<uint32>(EAssetTypeIndex::Mesh); ++index)
		{
			SAssetTypeInfo info;
			info.Name = core.Get(static_cast<EAssetTypeIndex>(index)).Name;
			(void)Types.Register(info);
		}
		EXPECT_EQ(Types.Register(Timed.GetInfo()), EAssetTypeIndex::Mesh);
		SStreamableDesc desc;
		desc.Catalog = &Cook.Registry;
		desc.Dispatcher = &Dispatcher;
		desc.AssetTypes = &Types;
		desc.WorkerPool = &Workers;
		desc.Heap = &Heap;
		Manager = std::make_unique<CStreamableManager>(desc);
		Pool.Initialize(Device);
		Engine().RegisterPool(Pool);
		Engine().AttachGpuDevice(&DeviceToken);
		Pool.Attach(Engine().GetIoDispatcher(), SGpuResidencyDesc {});
		Installed.emplace(Pool);
		Render.ExternalWaits = &Waits;
	}

	~CCookedMeshRun ()
	{
		EXPECT_TRUE(Pool.DrainForDetach(WaitSeconds));
		Engine().UnregisterPool(Pool);
		Installed.reset();
		Pool.ReleaseAll();
		Engine().AttachGpuDevice(nullptr);
		Handle.Release();
		(void)Engine().UnloadAll();
		Dispatcher.DrainForBarrier();
		(void)Dispatcher.DrainCompletions([] (SIoGroupResult&) {});
		Workers.CancelAllAndDrain();
		Manager.reset();
		(void)Dispatcher.DrainCompletions([] (SIoGroupResult&) {});
		(void)Table.ShutDown();
		EXPECT_EQ(Fake.ViolationCount(), 0u);
		EXPECT_EQ(Device.Device.Violations, 0u);
	}

	CCookedMeshRun (const CCookedMeshRun&) = delete;
	CCookedMeshRun& operator= (const CCookedMeshRun&) = delete;

	bool LoadAll (std::span<const SAssetId64> Ids)
	{
		Handle = Manager->Request(Ids, ELoadPriority::Normal);
		return Manager->PumpUntil([this] { return Handle.IsComplete(); }, WaitSeconds);
	}

	bool UseAll ()
	{
		const uint32 count = Handle.GetNum();
		for (uint32 i = 0u; i < count; ++i)
		{
			Pool.AddGpuUse(Handle.GetSlot(i));
		}
		const double deadline = NowSeconds() + WaitSeconds;
		while (Pool.GetStats().Published < count || Pool.GetStats().PendingCount != 0u)
		{
			if (NowSeconds() > deadline)
			{
				return false;
			}
			Frame();
		}
		return true;
	}

	[[nodiscard]] bool HoldsItsBytes (uint32 Index, const SSyntheticMesh& Mesh) const
	{
		const graphics::SGeometryBuffers* const buffers = Pool.GetBuffers(Handle.GetSlot(Index));
		if (buffers == nullptr || buffers->Gpu.Index >= Device.Device.Sets.size())
		{
			return false;
		}
		const test::CFakeGeometryDevice::SBufferSet& set = Device.Device.Sets[buffers->Gpu.Index];
		return set.Read(EGeometryStream::Vertices) == Mesh.VertexBytes
			&& set.Read(EGeometryStream::Indices) == Mesh.IndexBytes
			&& set.Read(EGeometryStream::RtVertices) == Mesh.RtVertexBytes;
	}

	CAssetHeap Heap;
	std::unique_ptr<platform::IIoBackend> Blocking;
	test::CFakeIoBackend Fake;
	CSlotTable Table { 64u * 1024u };
	jobs::CWorkerPool Workers;
	CLooseChunkSource Source;
	CIoDispatcher Dispatcher;
	CTimedMeshType Timed;
	CAssetTypeRegistry Types;
	std::unique_ptr<CStreamableManager> Manager;
	CTimedGeometryDevice Device;
	graphics::CGpuGeometryPool Pool;
	std::optional<CScopedGeometryPool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	CStreamableHandle Handle;
	uint64 FrameNumber = 0u;
	double TickSeconds = 0.0;
	int DeviceToken = 0;

private:
	[[nodiscard]] CStreamableManager::CEngineAccess Engine () { return test::CStreamableTestAccess::Engine(*Manager); }

	void Frame ()
	{
		Engine().Pump(SPumpParams { ++FrameNumber, 1000.0 });
		Render.FrameNumber = FrameNumber;
		const double start = ThreadSeconds();
		Engine().TickGpu(Render);
		TickSeconds += ThreadSeconds() - start;
		Waits.clear();
	}
};
}


TEST(MeshStreamingBenchmarkTest, SixtyFourCookedMeshesFinalizeThroughThePool)
{
	FRT_TEST_MEMORY_POOL();
	constexpr uint32 Count = 64u;
	constexpr uint32 Passes = 5u;
	CCookedMeshes cook(Count, 256u, 768u);
	ASSERT_TRUE(cook.bMounted);
	std::vector<double> finalizeUs;
	std::vector<double> issueUs;
	std::vector<double> deviceUs;
	for (uint32 pass = 0u; pass <= Passes; ++pass)
	{
		CCookedMeshRun run(cook);
		ASSERT_TRUE(run.LoadAll(cook.Ids)) << "pass " << pass;
		ASSERT_FALSE(run.Handle.HasFailures()) << "pass " << pass;
		ASSERT_EQ(run.Timed.Finalizes, Count);
		const uint64 batchesBefore = run.Fake.GetStats().BatchesIssued;
		ASSERT_TRUE(run.UseAll()) << "pass " << pass;
		const SGeometryPoolStats stats = run.Pool.GetStats();
		EXPECT_EQ(stats.Published, Count);
		EXPECT_EQ(stats.BuffersCreated, 3u * Count);
		EXPECT_EQ(stats.Failed, 0u);
		EXPECT_EQ(run.Device.Device.CountOps(test::CFakeGeometryDevice::EOp::Publish), Count)
			<< "every mesh published once";
		EXPECT_EQ(run.FrameNumber, 1u) << "one frame: the tick waited for its one batch and published it";
		EXPECT_EQ(run.Fake.GetStats().BatchesIssued - batchesBefore, 1u);
		for (uint32 i = 0u; i < Count; ++i)
		{
			EXPECT_TRUE(run.HoldsItsBytes(i, cook.Meshes[i])) << "mesh " << i;
		}
		if (pass == 0u)
		{
			continue;   // the warm-up
		}
		finalizeUs.push_back(run.Timed.FinalizeSeconds * 1e6 / Count);
		issueUs.push_back((run.TickSeconds - run.Device.Seconds) * 1e6 / Count);
		deviceUs.push_back(run.Device.Seconds * 1e6 / Count);
	}
	// Guards (decision 59, the merge's runs on ae450903; the formula's value in Development, then Release): Finalize 1.48
	// and 1.31 us -> 2 us; Issue 3.26 and 3.09 us -> 4 us.
	CheckBudget(
		Prefix, "FinalizeUsPerMesh", Median(finalizeUs), SBudget { 200.0, -1.0, 2.0, 2.0 }, "us",
		"(median of 5 passes: frt.Mesh's Finalize per mesh, including the pool's Admit)");
	CheckBudget(
		Prefix, "IssueUsPerMesh", Median(issueUs), SBudget { -1.0, -1.0, 4.0, 4.0 }, "us",
		"(median of 5 passes: the GPU ticks' CPU time per mesh, less the fake device's calls; 64 meshes of 256 vertices)");
	CheckBudget(
		Prefix, "DeviceUsPerMesh", Median(deviceUs), SBudget {}, "us",
		"(median of 5 passes: the fake device's calls' CPU time inside those ticks, not the pool's cost)", false);
}

TEST(MeshStreamingBenchmarkTest, OneLargeCookedMeshFinalizesWithoutACopy)
{
	FRT_TEST_MEMORY_POOL();
	constexpr uint32 Vertices = 192000u;
	constexpr uint32 Indices = 576000u;
	constexpr uint32 Passes = 5u;
	constexpr uint64 RtBytes = uint64 { Vertices } * SRtVertexBytes;
	constexpr uint64 StreamBytes = uint64 { Vertices } * SVertexBytes + uint64 { Indices } * sizeof(uint32) + RtBytes;
	CCookedMeshes cook(1u, Vertices, Indices);
	ASSERT_TRUE(cook.bMounted);
	std::vector<double> finalizeUs;
	for (uint32 pass = 0u; pass <= Passes; ++pass)
	{
		CCookedMeshRun run(cook);
		ASSERT_TRUE(run.LoadAll(cook.Ids)) << "pass " << pass;
		ASSERT_FALSE(run.Handle.HasFailures()) << "pass " << pass;
		ASSERT_EQ(run.Timed.Finalizes, 1u);
		const auto* const mesh = static_cast<const graphics::SMesh*>(assets::detail::GetPayload(run.Handle.GetSlot()));
		ASSERT_NE(mesh, nullptr);
		EXPECT_EQ(mesh->Vertices.size(), Vertices);
		EXPECT_EQ(mesh->Indices.size(), Indices);
		EXPECT_EQ(mesh->RtVertices.size(), RtBytes);
		// A second live copy of the vertex stream alone would exceed this allowance.
		EXPECT_LT(run.Heap.GetTotal().Bytes, StreamBytes + 1024u * 1024u);
		if (pass != 0u)
		{
			finalizeUs.push_back(run.Timed.FinalizeSeconds * 1e6);
		}
	}
	// Guard (decision 59, the merge's runs on ae450903): the formula gives 10.6 us in both builds -> 12 us.
	CheckBudget(
		Prefix, "FinalizeUsLargeMesh", Median(finalizeUs), SBudget { 200.0, -1.0, 12.0, 12.0 }, "us",
		"(median of 5 passes: frt.Mesh's Finalize for one mesh of 192000 vertices, including the pool's Admit)");
}


namespace
{
// IdlePumpWithTwoHundredResidentMeshes' run, its pool attached with Gpu but BlasBuildsPerFrame 0 (unlimited: M9b decision 37,
// so its 200 BLASes are built in the first frame and the setup and the measured state stay as before M9b's count): 200
// meshes published, a BLAS over each, compacted; then 1000 idle frames. OutMedian: the median idle frame in microseconds.
void MeasureIdlePump (const SGpuResidencyDesc& Gpu, bool bOverBudget, double& OutMedian)
{
	constexpr uint32 Count = 200u;
	constexpr uint32 IdleCalls = 1000u;
	SGpuResidencyDesc gpu = Gpu;
	gpu.BlasBuildsPerFrame = 0u;
	CMeshRun run(gpu);
	run.AddMeshes(Count, 64u, 96u);
	ASSERT_TRUE(run.UseAll());
	// A BLAS over each mesh (its model's), as the GPU scene's Updates ask for them (M9b decision 16: every record asked for,
	// then the queue served), then the frames up to their compaction (the build's frame + MaxFramesInFlight + 1).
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
		run.Pool.ServeBlasQueue(run.Render);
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
	EXPECT_EQ(after.LruReleases, 0u) << "every mesh used: nothing kept, nothing for the LRU";
	EXPECT_EQ(IsOverBudget(run.Pool), bOverBudget);
	EXPECT_TRUE(run.Pool.IsIdle());
	OutMedian = Median(idle);
}
}


TEST(MeshStreamingBenchmarkTest, IdlePumpWithTwoHundredResidentMeshes)
{
	FRT_TEST_MEMORY_POOL();
	// Guard (decision 59, the merge's runs on ae450903): the formula gives 2.4 us in Development and 2.2 us in Release, at
	// the timer's 0.1 us steps -> 3 us in both builds.
	double idlePumpUs = 0.0;
	MeasureIdlePump(SGpuResidencyDesc {}, false, idlePumpUs);
	CheckBudget(
		Prefix, "IdlePumpUs", idlePumpUs, SBudget { -1.0, -1.0, 3.0, 3.0 }, "us",
		"(median of 1000 frames: the full Pump and the GPU tick, 200 meshes published with their BLASes, nothing to do)");
}

// M9b decision 5's one-off figure (decision 37: never a guard): the same idle frames with the pool over its geometry budget -
// a 32 MiB total, half of it geometry's (16 MiB), below the 200 meshes' 37.5 MiB charge - every mesh used, so each TickCpu
// compares and finds nothing kept. Reported, not budgeted.
TEST(MeshStreamingBenchmarkTest, DISABLED_IdlePumpWithTwoHundredResidentMeshesOverTheGeometryBudget)
{
	FRT_TEST_MEMORY_POOL();
	SGpuResidencyDesc gpu;
	gpu.DeterministicGpuBudgetMB = 32u;
	gpu.IoStagingMB = 0u;
	gpu.GpuTextureShare = 0.5f;
	double unpressured = 0.0;
	double pressured = 0.0;
	MeasureIdlePump(SGpuResidencyDesc {}, false, unpressured);
	MeasureIdlePump(gpu, true, pressured);
	CheckBudget(
		Prefix, "IdlePumpUsUnpressured", unpressured, SBudget {}, "us", "(median of 1000 frames, the defaults' budget)",
		false);
	CheckBudget(
		Prefix, "IdlePumpUsOverBudget", pressured, SBudget {}, "us",
		"(median of 1000 frames, the pool over a 16 MiB geometry budget with every mesh used: the LRU's comparison, nothing kept)",
		false);
}

#endif
