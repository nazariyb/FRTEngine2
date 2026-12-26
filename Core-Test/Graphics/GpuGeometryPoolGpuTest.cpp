// The GpuGeometry pool on the hardware adapter (Graphics/Render/Scene/GpuGeometryPool.h; AssetManager-Design §8.5-§8.7; M9a
// decisions 24-28, 30, 47; piece R9a): the pool initialized as the renderer does it (CGpuGeometryPool::Initialize(CDevice&,
// IGpuBackend&): the nvrhi device ops, the device's "GpuGeometry" allocator), over the real CDevice, the host's
// CDirectStorageIoBackend (attached to the device, behind the real CIoDispatcher) and the D3D12 debug layer with GPU-based
// validation, driven frame by frame as CGpuScene::Update drives it (the GPU tick, UpdateCompaction, EnsureBlas, then
// ServeBlasQueue, M9b decision 16's one build site; the frame's list run after its external waits). Invariants:
// - Three meshes used in one tick, one of them with streams above the backend's GetMaxReadBytes() (IoStagingMB = 1 here), are
//   written as one batch, one group per mesh, the large streams split into writes of at most that size at increasing offsets
//   that cover [0, size) exactly; all three publish in that tick, and each stream reads back (CGpuGeometryPool::ReadBack, an
//   nvrhi readback buffer and copyBuffer over the stream's logical bytes) equal to the mesh's CPU bytes.
// - The pool's GpuGeometry charge (each buffer's size rounded up to GpuBufferPlacementAlignment, decision 23) equals the bytes
//   the device's allocator placed for those buffers (decision 28: deterministic, no device query).
// - A BLAS built over each mesh's published buffers (one geometry per section, a section's opacity its flag), compacted at
//   its build's frame + MaxFramesInFlight + 1 and not before (decision 30); the compacted structures take fewer bytes.
// - A mesh whose model's BLAS and last use went (the 600-frame rule) is kept (M9b decision 4), and the pool's LRU (Trim of its
//   bytes, as budget pressure would: LruReleases 1, KeptBytes 0) releases its buffers through the device's Destroy; once the
//   release fence passed, the next mesh of its size is placed in the same ranges (each buffer at the same
//   GPU virtual address), written through DirectStorage over the stale bytes and reads back equal (port R15: placed memory
//   is not zeroed, so a gap in the writes would show).
// - The D3D12 debug layer and GPU-based validation raise no CORRUPTION, ERROR or WARNING message for any of it (placement,
//   DirectStorage's buffer writes, the external waits, the Common -> final transitions, the BLAS builds and compactions, the
//   readbacks, the release and the reuse).
// - M9b decision 17 (sub-piece K2), a case and a child of its own: a TLAS of two instances built with the flags
//   CGpuScene::BuildTlas passes (CGpuScene::TlasBuildCallFlags: AllowEmptyInstances ORed in at the call), on a device under
//   nvrhi's validation layer as the engine's Debug runs wrap theirs, the first with no BLAS (an inactive instance, as a model
//   whose BLAS waits in the queue or failed) in front of the second, raises no debug-layer, GPU-based-validation or nvrhi
//   message, and a 1x1 compute dispatch with inline RayQuery finds the second at instance index 1 - the inactive one keeps
//   index 0, so the TLAS instance index stays the instance buffer's - and never hits the first, also where it alone lies.
//
// A *GpuTest*: the hardware adapter, only with FRT_GPU_TESTS=1 (verify's "Core-Test GPU tests" step), under the GPU lock the
// caller holds (GpuRun.py). The case runs in a child process that turns the debug layer and GPU-based validation on before it
// makes its device (the layer is process-wide: turning it on late removes every device the process made), whatever
// FRT_D3D_DEBUG and FRT_GBV say. Dev, non-Headless builds only (GpuTestSupport and the pool's ReadBack are dev tools; the pool
// is not compiled in *-Headless). Every wait is bounded: the child 180 s, the pool's report wait decision 26's 30 s.
//
// GpuGeometryPoolWarpTest, beside it (WARP, the software adapter: the normal suite, no GPU lock, in process): the nvrhi device
// side's failure path, which the fake device cannot reach. Invariant: a mesh whose buffers the device cannot create (a placed
// creation made to throw after its bind, through Device.cpp's dev seam) fails alone in exactly one error line, the pool's
// LOAD001 line, which names the mesh and the model that uses it and carries the device's reason (the conventions: a mesh
// failure logs once with its referrer chain); its placed range comes back at once, and the mesh used after it in the same tick
// is created, written through DirectStorage, published and read back equal, its charge the allocator's placed bytes. And
// (cross-piece finding G3-1) a pool destroyed with a batch its I/O backend never reported releases none of its buffers: they
// are abandoned (CDevice::Abandon), so their placed ranges stay placed past every later frame fence, the device counts them,
// and its Shutdown says so in one line; the batch's source blocks stay until its late report and go then, so the heap they
// came from goes empty (finding 1 of xf3's review). An abandoned buffer itself is held by the process past the device's
// Shutdown, one reference besides a probe's, its native resource intact (finding 4).
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include <nvrhi/nvrhi.h>
#include <nvrhi/validation.h>

#include "TestProcess.h"
#include "Graphics/FakeGeometryDevice.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MeshType.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/Device.h"
#include "Graphics/Render/RHI/GpuBackend.h"
#include "Graphics/Render/RHI/GpuHeapAllocator.h"
#include "Graphics/Render/RHI/GpuTestSupport.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Graphics/Render/RHI/ShaderCompiler.h"
#include "Graphics/Render/Scene/GpuGeometryPool.h"
#include "Graphics/GpuSceneTestAccess.h"
#include "Jobs/WorkerPool.h"
#include "Platform/IoBackend.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;
using frt::graphics::CGpuGeometryPool;
using frt::graphics::EGeometryStream;
using frt::graphics::SGeometryBuffers;
using frt::test::MakeSyntheticMesh;
using frt::test::SSyntheticMesh;


namespace frt::graphics::rhi::gputest
{
// GpuTestSupport.cpp's placement helpers (H9; not in the S0 header): a backend on WARP or the hardware adapter, with the
// D3D12 debug layer and GPU-based validation when asked (only in a process of its own), and its debug-layer messages.
FRT_CORE_API std::unique_ptr<IGpuBackend> CreatePlacementTestBackend (
	bool bHardware,
	bool bDebugLayer,
	bool bGpuBasedValidation,
	FString* OutError);
FRT_CORE_API std::vector<FString> TakePlacementTestBackendMessages (IGpuBackend& Backend);
}


namespace frt::graphics::rhi
{
// Device.cpp's dev test seam (Device.h is S0b's): the next Binds binds of placed resources fail as a bind nvrhi refused (the
// placement probe's too when bProbe), and the next AfterBind creations of a placed resource throw right after their bind.
FRT_CORE_API void SetPlacementFaultsForTest (uint32 Binds, bool bProbe, uint32 AfterBind);
}


namespace
{
constexpr FStringLiteral ChildMode = "gpu-geometry-pool";
// [Assets] IoStagingMB for the child's DirectStorage backend: GetMaxReadBytes() is 1 MiB, so the large mesh's vertex and RT
// streams are split while the test stays small.
constexpr uint32 StagingMB = 1u;
constexpr uint32 StreamCount = 3u;

bool AreGpuTestsOn ()
{
	const std::optional<FString> value = platform::GetEnvironmentValue("FRT_GPU_TESTS");
	return value && *value == "1";
}

void WriteOutput (const FString& Text)
{
	std::fwrite(Text.GetData(), 1u, Text.Len(), stdout);
	std::fflush(stdout);
}


// The dispatcher's chunk source: the pool's writes come from memory, so nothing resolves.
class CNoChunkSource final : public IChunkSource
{
public:
	virtual bool Resolve (const SIoChunkId& /*Id*/, SIoChunkLocation& /*Out*/) const override { return false; }
	virtual bool OpenFile (uint32 /*FileIndex*/, FString& /*OutPath*/) const override { return false; }
	virtual uint32 GetChunkCount (SAssetId64 /*Asset*/) const override { return 0u; }
};


// The host's DirectStorage backend as the dispatcher sees it, every buffer write the pool issues recorded (its resource,
// offset and size), every call forwarded.
class CRecordingIo final : public platform::IIoBackend
{
public:
	struct SWrite
	{
		void* Resource = nullptr;
		uint64 Offset = 0u;
		uint32 Size = 0u;
	};


	explicit CRecordingIo (platform::IIoBackend& InInner)
		: Inner(InInner)
	{}

	[[nodiscard]] virtual FStringView GetName () const noexcept override { return Inner.GetName(); }
	[[nodiscard]] virtual uint32 GetMaxReadBytes () const override { return Inner.GetMaxReadBytes(); }

	virtual platform::HIoFile OpenFile (FStringView Path, FString* OutError = nullptr) override
	{
		return Inner.OpenFile(Path, OutError);
	}

	virtual void CloseFile (platform::HIoFile File) override { Inner.CloseFile(File); }
	virtual void AttachGpuDevice (void* NativeDevice) override { Inner.AttachGpuDevice(NativeDevice); }
	virtual void Cancel (uint64 TagMask, uint64 TagValue) override { Inner.Cancel(TagMask, TagValue); }

	virtual bool GetGpuFence (platform::HIoBatch Batch, platform::SNativeFence& Out) const override
	{
		return Inner.GetGpuFence(Batch, Out);
	}

	[[nodiscard]] virtual platform::SIoBackendStats GetStats () const override { return Inner.GetStats(); }

	virtual platform::HIoBatch Issue (
		std::span<const platform::SIoRead> Reads,
		std::span<const uint32> GroupEnds,
		platform::EIoPriority Priority,
		platform::IIoCompletionSink& Sink) override
	{
		{
			const std::lock_guard lock(Mutex);
			++Batches;
			Groups.push_back(static_cast<uint32>(GroupEnds.size()));
			for (const platform::SIoRead& read : Reads)
			{
				Writes.push_back(SWrite { read.NativeResource, read.BufferOffset, read.Size });
			}
		}
		return Inner.Issue(Reads, GroupEnds, Priority, Sink);
	}

	// The writes into Resource, in issue order.
	[[nodiscard]] std::vector<SWrite> WritesInto (const void* Resource) const
	{
		const std::lock_guard lock(Mutex);
		std::vector<SWrite> writes;
		for (const SWrite& write : Writes)
		{
			if (write.Resource == Resource)
			{
				writes.push_back(write);
			}
		}
		return writes;
	}

	platform::IIoBackend& Inner;
	mutable std::mutex Mutex;
	uint32 Batches = 0u;
	std::vector<uint32> Groups;   // per batch, its group count
	std::vector<SWrite> Writes;
};


/**
 * A CDevice over the backend, driven as the renderer drives it: frames with a fence value each (BeginFrame, the frame's list
 * on a render context whose external waits the list waits on, execute, signal, wait), the deferred releases processed with
 * the completed value after each. Shut down before the backend goes.
 */
class CGeometryRig
{
public:
	explicit CGeometryRig (graphics::rhi::IGpuBackend& InBackend)
		: Backend(InBackend)
	{
		Device.Init(Backend.GetDevice(), Backend.GetCaps(), Backend.GetLiveObjects());
		Device.BeginFrame(NextValue);
	}

	~CGeometryRig () { Shutdown(); }

	CGeometryRig (const CGeometryRig&) = delete;
	CGeometryRig& operator= (const CGeometryRig&) = delete;

	void Shutdown ()
	{
		if (bShutDown)
		{
			return;
		}
		bShutDown = true;
		Backend.Signal(NextValue);
		Backend.WaitForValue(NextValue);
		Device.Shutdown();
		Backend.GetDevice()->runGarbageCollection();
	}

	// One frame: Record's commands on the frame's list (its context's frame number the next one), the barriers flushed, the
	// list run after the external waits Record's publications appended; the frame's fence waited for and the deferred
	// releases processed.
	template <typename TRecord>
	void Frame (TRecord&& Record)
	{
		nvrhi::IDevice& nvrhiDevice = *Backend.GetDevice();
		const uint64 value = NextValue;
		{
			nvrhi::CommandListHandle list = nvrhiDevice.createCommandList();
			list->open();
			list->setEnableAutomaticBarriers(false);
			graphics::CRenderContext render;
			render.Device = &Device;
			render.CommandList = list.Get();
			render.FrameNumber = ++FrameNumber;
			render.ExternalWaits = &Waits;
			Record(render);
			render.FlushBarriers();
			list->close();
			for (const platform::SNativeFence& wait : Waits)
			{
				Backend.QueueWaitExternal(wait);
			}
			ExternalWaits += static_cast<uint32>(Waits.size());
			Waits.clear();
			nvrhiDevice.executeCommandList(list);
		}
		Backend.Signal(value);
		Backend.WaitForValue(value);
		Device.ProcessDeferredReleases(Backend.GetCompletedValue());
		nvrhiDevice.runGarbageCollection();
		Device.BeginFrame(++NextValue);
	}

	graphics::rhi::IGpuBackend& Backend;
	graphics::rhi::CDevice Device;
	std::vector<platform::SNativeFence> Waits;
	uint64 FrameNumber = 0u;
	uint64 NextValue = 1u;
	uint32 ExternalWaits = 0u;
	bool bShutDown = false;
};


// One mesh of the case: its owner slot, its model's slot and its CPU bytes.
struct SCaseMesh
{
	HAsset Mesh;
	HAsset Model;
	SSyntheticMesh Data;
};


[[nodiscard]] std::vector<uint8> ExpectedBytes (const SSyntheticMesh& Mesh, EGeometryStream Stream)
{
	switch (Stream)
	{
		case EGeometryStream::Vertices: return Mesh.VertexBytes;
		case EGeometryStream::Indices: return Mesh.IndexBytes;
		case EGeometryStream::RtVertices: return Mesh.RtVertexBytes;
	}
	return {};
}

/**
 * The case on Backend (the hardware adapter, the debug layer on). Prints one "geometry ..." line of what it saw, one
 * "problem: ..." line per failed check, then the debug layer's messages, one "message: ..." line each. True when no check
 * failed (the messages are the parent's to judge).
 */
bool RunCase (graphics::rhi::IGpuBackend& Backend)
{
	std::vector<FString> problems;
	const auto check = [&problems] (bool bHolds, const FString& What)
	{
		if (!bHolds)
		{
			problems.push_back(What);
		}
		return bHolds;
	};
	FString adapter(Backend.GetAdapterName());
	for (char& c : adapter)
	{
		c = c == ' ' ? '_' : c;
	}
	FString line = FString::Format("geometry adapter={}", adapter);
	std::vector<FString> messages;
	{
		CGeometryRig rig(Backend);
		platform::SIoBackendDesc ioDesc;
		ioDesc.bDevHost = true;
		ioDesc.bDisableGpuDecompression = true;
		ioDesc.StagingMB = StagingMB;
		FString error;
		std::unique_ptr<platform::IIoBackend> host = platform::CreateHostIoBackend(ioDesc, &error);
		if (host == nullptr || host->GetName() != "DirectStorage")
		{
			WriteOutput(FString::Format("error=no DirectStorage backend: {}\n", error));
			return false;
		}
		CRecordingIo io(*host);
		io.AttachGpuDevice(Backend.GetNativeDeviceForIo());
		const uint32 maxRead = io.GetMaxReadBytes();
		{
			// Declared first, destroyed last: every block (the meshes', the pool's copies) goes back into it.
			CAssetHeap heap;
			jobs::CWorkerPool workers(jobs::SWorkerPoolDesc { .ThreadCount = 1u, .Name = "FRT GeometryPoolGpuTest" });
			CNoChunkSource source;
			CIoDispatcher dispatcher(io, source, workers, &heap);
			CSlotTable table(256u);
			table.StartUp();
			{
				CGpuGeometryPool pool;
				pool.Initialize(rig.Device, Backend);
				pool.Attach(dispatcher, SGpuResidencyDesc {});
				CScopedGeometryPool installed(pool);
				uint64 nextId = 0u;
				uint64 nextOrder = 0u;
				const auto newSlot = [&] (FStringView Name)
				{
					SSlotInit init;
					init.Id64 = SAssetId64 { ++nextId };
					init.DebugName = Name;
					init.bMapId = false;
					const HAsset slot = table.CreateSlot(init);
					(void)table.BumpContentVersion(slot);
					return slot;
				};
				const auto addMesh = [&] (FStringView Name, SSyntheticMesh&& Data)
				{
					SCaseMesh mesh;
					mesh.Data = std::move(Data);
					mesh.Mesh = newSlot(Name);
					mesh.Model = newSlot(FString::Format("{} model", Name).View());
					table.SetImports(mesh.Model, std::span<const HAsset>(&mesh.Mesh, 1u));
					SGeometryStreams streams = mesh.Data.Streams;
					streams.DebugName = Name;
					pool.Admit(mesh.Mesh, SIssueOrder { ++nextOrder, 0u }, streams);
					return mesh;
				};
				// The model's BLAS record over Mesh's published version, a section's opacity alternating (opaque, not, ...), found or
				// queued (M9b decision 16: EnsureBlas never builds); ServeBlasQueue builds the queue, as the GPU scene's Update does
				// right after its EnsureModel loop.
				const auto ensureBlas = [&pool] (const SCaseMesh& Mesh, graphics::CRenderContext& Render)
				{
					const SGeometryBuffers* const buffers = pool.GetBuffers(Mesh.Mesh);
					std::vector<uint8> opaque(buffers != nullptr ? buffers->Sections.size() : 0u);
					for (size_t s = 0u; s < opaque.size(); ++s)
					{
						opaque[s] = s % 2u == 0u ? 1u : 0u;
					}
					graphics::SBlasInputs inputs;
					inputs.Mesh = Mesh.Mesh;
					inputs.OpaqueSections = opaque;
					inputs.OpacitySignature = 1u;
					inputs.DebugName = "GpuTest Blas";
					return pool.EnsureBlas(Mesh.Model, inputs, Render);
				};
				const auto tick = [&pool, &rig] (graphics::CRenderContext& Render)
				{
					pool.TickGpu(SResidencyContext { rig.FrameNumber, true, 120u }, Render);
				};
				const auto readsBackEqual = [&pool, &check] (const SCaseMesh& Mesh, FStringView Name)
				{
					bool bEqual = true;
					for (uint32 stream = 0u; stream < StreamCount; ++stream)
					{
						std::vector<uint8> bytes;
						const bool bRead = pool.ReadBack(Mesh.Mesh, static_cast<EGeometryStream>(stream), bytes);
						const std::vector<uint8> expected =
							ExpectedBytes(Mesh.Data, static_cast<EGeometryStream>(stream));
						bEqual = check(
							bRead && bytes == expected,
							FString::Format(
								"{} stream {}: read back {} ({} of {} bytes) differs from its CPU bytes", Name,
								stream, bRead ? "done" : "failed", bytes.size(), expected.size()))
							&& bEqual;
					}
					return bEqual;
				};
				const auto addressesOf = [&pool] (HAsset Mesh)
				{
					std::vector<uint64> addresses(StreamCount, 0u);
					if (const SGeometryBuffers* const buffers = pool.GetBuffers(Mesh))
					{
						for (uint32 stream = 0u; stream < StreamCount; ++stream)
						{
							addresses[stream] = buffers->Gpu.Buffers[stream] != nullptr
								? buffers->Gpu.Buffers[stream]->getGpuVirtualAddress()
								: 0u;
						}
					}
					return addresses;
				};

				// Three meshes, the second above GetMaxReadBytes() in its vertex and RT streams; C is the one released later.
				std::vector<SCaseMesh> meshes;
				meshes.reserve(4u);   // the references below stay valid when D joins
				meshes.push_back(addMesh("/GpuTest/A.mesh", MakeSyntheticMesh(600u, 1800u, 2u, 11u, true, &heap)));
				meshes.push_back(addMesh("/GpuTest/B.mesh", MakeSyntheticMesh(40000u, 120000u, 3u, 12u, true, &heap)));
				meshes.push_back(addMesh("/GpuTest/C.mesh", MakeSyntheticMesh(2000u, 6000u, 1u, 13u, true, &heap)));
				const SCaseMesh& large = meshes[1];
				check(
					large.Data.VertexBytes.size() > maxRead && large.Data.RtVertexBytes.size() > maxRead,
					FString::Format(
						"the large mesh's streams ({} and {} bytes) are not above GetMaxReadBytes() ({})",
						large.Data.VertexBytes.size(), large.Data.RtVertexBytes.size(), maxRead));

				// Frame 1: the uses, one batch, publication in the tick, the BLASes built after it.
				for (const SCaseMesh& mesh : meshes)
				{
					pool.AddGpuUse(mesh.Mesh);
				}
				uint32 builtInFrameOne = 0u;
				rig.Frame([&] (graphics::CRenderContext& Render)
				{
					tick(Render);
					for (const SCaseMesh& mesh : meshes)
					{
						(void)ensureBlas(mesh, Render);
					}
					pool.ServeBlasQueue(Render);
					for (const SCaseMesh& mesh : meshes)
					{
						builtInFrameOne += pool.FindBlas(mesh.Model) != nullptr ? 1u : 0u;
					}
				});
				SGeometryPoolStats stats = pool.GetStats();
				check(
					io.Batches == 1u && io.Groups == std::vector<uint32> { 3u },
					FString::Format("{} batch(es) issued; one batch of three groups expected", io.Batches));
				check(
					stats.Published == 3u && stats.BuffersCreated == 9u && stats.Failed == 0u
						&& stats.ReportTimeouts == 0u,
					FString::Format(
						"published {}, buffers {}, failed {}, timeouts {}", stats.Published, stats.BuffersCreated,
						stats.Failed, stats.ReportTimeouts));
				check(
					builtInFrameOne == 3u && stats.BlasBuilt == 3u,
					FString::Format("{} BLAS(es) built in frame 1", stats.BlasBuilt));
				check(
					rig.ExternalWaits == 3u,
					FString::Format(
						"{} external waits in frame 1; one per published mesh expected", rig.ExternalWaits));

				// The split: each stream's writes at increasing offsets, none above the max, covering [0, size) exactly.
				uint32 splitWrites = 0u;
				for (const SCaseMesh& mesh : meshes)
				{
					const SGeometryBuffers* const buffers = pool.GetBuffers(mesh.Mesh);
					if (!check(buffers != nullptr, FString::Format("mesh {} is not published", mesh.Mesh.Index)))
					{
						continue;
					}
					for (uint32 stream = 0u; stream < StreamCount; ++stream)
					{
						const uint64 bytes = ExpectedBytes(mesh.Data, static_cast<EGeometryStream>(stream)).size();
						const std::vector<CRecordingIo::SWrite> writes =
							io.WritesInto(buffers->Gpu.NativeForIo[stream]);
						uint64 covered = 0u;
						bool bContiguous = true;
						for (const CRecordingIo::SWrite& write : writes)
						{
							bContiguous =
								bContiguous && write.Offset == covered && write.Size != 0u && write.Size <= maxRead;
							covered += write.Size;
						}
						check(
							bContiguous && covered == bytes && writes.size() == (bytes + maxRead - 1u) / maxRead,
							FString::Format(
								"mesh {} stream {}: {} write(s) covering {} of {} bytes", mesh.Mesh.Index, stream,
								writes.size(), covered, bytes));
						splitWrites += writes.size() > 1u ? static_cast<uint32>(writes.size()) : 0u;
					}
				}
				line += FString::Format(" max_read={} split_writes={}", maxRead, splitWrites);

				// Decision 23: the charge is the placed bytes.
				check(
					pool.GetResidentBytes() == stats.PlacedBytes && stats.Heaps == 1u,
					FString::Format(
						"charge {} bytes, the allocator placed {} bytes in {} heap(s)", pool.GetResidentBytes(),
						stats.PlacedBytes, stats.Heaps));
				line += FString::Format(
					" charge={} placed={} heaps={}", pool.GetResidentBytes(), stats.PlacedBytes, stats.Heaps);

				// The published bytes, read back after the frame ran.
				bool bEqual = true;
				for (const SCaseMesh& mesh : meshes)
				{
					bEqual = readsBackEqual(mesh, FString::Format("mesh {}", mesh.Mesh.Index)) && bEqual;
				}
				line += FString::Format(" readback={}", bEqual ? "equal" : "differ");
				check(pool.IsIdle(), FString("the pool is not idle after frame 1"));

				// Frames 2 to 4: nothing to build again; compaction at the build's frame (1) + MaxFramesInFlight + 1, not before.
				const uint64 builtBytes = stats.BlasBytes;
				uint32 compactedAtFrame = 0u;
				for (uint32 frame = 2u; frame <= 1u + graphics::rhi::MaxFramesInFlight + 1u; ++frame)
				{
					rig.Frame([&] (graphics::CRenderContext& Render)
					{
						tick(Render);
						pool.UpdateCompaction(Render);
						for (const SCaseMesh& mesh : meshes)
						{
							(void)ensureBlas(mesh, Render);
						}
						pool.ServeBlasQueue(Render);
					});
					const SGeometryPoolStats now = pool.GetStats();
					if (compactedAtFrame == 0u && now.Compacted != 0u)
					{
						compactedAtFrame = frame;
						check(
							now.Compacted == 3u,
							FString::Format("{} of 3 BLASes compacted at frame {}", now.Compacted, frame));
					}
					check(
						now.BlasBuilt == 3u,
						FString::Format(
							"{} BLAS builds by frame {}; nothing changed after frame 1", now.BlasBuilt, frame));
					check(
						pool.IsIdle(),
						FString::Format("the pool is not idle at frame {} (a pending compaction is no work)", frame));
				}
				stats = pool.GetStats();
				check(
					compactedAtFrame == 1u + graphics::rhi::MaxFramesInFlight + 1u,
					FString::Format("compacted at frame {}", compactedAtFrame));
				check(
					stats.BlasBytes < builtBytes,
					FString::Format(
						"the compacted BLASes take {} bytes, the built ones {}", stats.BlasBytes, builtBytes));
				line += FString::Format(
					" blas_built={} compacted={} compacted_at_frame={} blas_bytes={}->{}", stats.BlasBuilt,
					stats.Compacted, compactedAtFrame, builtBytes, stats.BlasBytes);

				// Frame 5: C's model's BLAS goes, then its last use (the 600-frame rule): its buffers are kept (M9b decision 4), and the
				// pool's LRU releases them (Trim of C's bytes, as budget pressure would): Destroy, behind frame 5's fence.
				const SCaseMesh& released = meshes[2];
				const std::vector<uint64> releasedAddresses = addressesOf(released.Mesh);
				pool.ReleaseBlas(released.Model);
				pool.RemoveGpuUse(released.Mesh);
				const uint64 releasedBytes = pool.GetSlotState(released.Mesh).Bytes;
				check(
					pool.GetSlotState(released.Mesh).bKept && pool.GetStats().KeptBytes == releasedBytes,
					FString::Format("C kept: {} of {} bytes", pool.GetStats().KeptBytes, releasedBytes));
				const uint64 trimmed = pool.Trim(releasedBytes, ETrimReason::Budget);
				rig.Frame([&] (graphics::CRenderContext& Render) { tick(Render); });
				stats = pool.GetStats();
				check(
					pool.GetBuffers(released.Mesh) == nullptr && stats.Released == 1u && stats.LruReleases == 1u
						&& stats.KeptBytes == 0u && trimmed == releasedBytes,
					FString::Format(
						"{} set(s) released, {} by the LRU, {} bytes kept, {} of {} bytes trimmed", stats.Released,
						stats.LruReleases, stats.KeptBytes, trimmed, releasedBytes));

				// Frame 6: D, of C's size, used once C's ranges returned: placed at C's addresses, written over C's bytes.
				meshes.push_back(addMesh("/GpuTest/D.mesh", MakeSyntheticMesh(2000u, 6000u, 1u, 14u, true, &heap)));
				const SCaseMesh& reused = meshes[3];
				pool.AddGpuUse(reused.Mesh);
				rig.Frame([&] (graphics::CRenderContext& Render)
				{
					tick(Render);
					(void)ensureBlas(reused, Render);
					pool.ServeBlasQueue(Render);
					check(pool.FindBlas(reused.Model) != nullptr, FString("no BLAS over the reused ranges"));
				});
				const std::vector<uint64> reusedAddresses = addressesOf(reused.Mesh);
				const bool bSame = reusedAddresses == releasedAddresses && releasedAddresses[0] != 0u;
				check(bSame, FString("the next mesh of the released one's size was not placed at its addresses"));
				const bool bReusedEqual = readsBackEqual(reused, "the reused mesh");
				line += FString::Format(
					" reuse={} readback_reused={}", bSame ? "same" : "other", bReusedEqual ? "equal" : "differ");
				stats = pool.GetStats();
				check(
					stats.Published == 4u && stats.Failed == 0u && stats.ReportTimeouts == 0u,
					FString::Format("published {}", stats.Published));

				// The renderer's detach: the drain, every buffer and BLAS released, their releases retired.
				check(pool.DrainForDetach(10.0), FString("the drain left a batch in flight"));
				pool.ReleaseAll();
				rig.Frame([] (graphics::CRenderContext&) {});
				pool.Shutdown();
				check(
					rig.Device.GetHeapAllocatorStats().Ranges == 0u,
					FString("placed ranges are left after the detach"));
			}
			(void)table.ShutDown();
			dispatcher.DrainForBarrier();
			(void)dispatcher.DrainCompletions([] (SIoGroupResult&) {});
		}
		io.AttachGpuDevice(nullptr);
		host.reset();
		rig.Frame([] (graphics::CRenderContext&) {});
		messages = graphics::rhi::gputest::TakePlacementTestBackendMessages(Backend);
		rig.Shutdown();
	}
	for (FString& message : graphics::rhi::gputest::TakePlacementTestBackendMessages(Backend))
	{
		messages.push_back(std::move(message));
	}
	line += FString::Format(" problems={} messages={}\n", problems.size(), messages.size());
	for (const FString& problem : problems)
	{
		line += FString::Format("problem: {}\n", problem);
	}
	for (const FString& message : messages)
	{
		line += FString::Format("message: {}\n", message);
	}
	WriteOutput(line);
	return problems.empty();
}

// The child: the hardware adapter, the debug layer and GPU-based validation on before any device is made.
int RunChild (std::span<const FString> /*Arguments*/)
{
	FString error;
	std::unique_ptr<graphics::rhi::IGpuBackend> backend =
		graphics::rhi::gputest::CreatePlacementTestBackend(true, true, true, &error);
	if (backend == nullptr)
	{
		WriteOutput(FString::Format("error={}\n", error));
		return 1;
	}
	const bool bOk = RunCase(*backend);
	backend.reset();
	return bOk ? 0 : 1;
}

const bool bChildRegistered = test::RegisterChildMode(ChildMode, &RunChild);
}


TEST(
	GpuGeometryPoolGpuTest,
	OnTheHardwareAdapterThreeMeshesOneSplitReadBackEqualTheirBlasesCompactAndAReusedRangeReadsBackEqualWithNoDebugLayerMessage)
{
	if (!AreGpuTestsOn())
	{
		GTEST_SKIP() << "the hardware adapter's tests run with FRT_GPU_TESTS=1, under the GPU lock (M8 decision 40)";
	}
	const FString arguments[] = { FString(test::ChildModeSwitch) + ChildMode };
	const test::SProcessResult child =
		test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(180));
	FString line;
	for (const FStringView text : child.Output.View().Lines())
	{
		if (text.TrimEnd().StartsWith("geometry "))
		{
			line = FString(text.TrimEnd());
		}
	}
	std::printf("[          ] %s\n", line.CStr());
	ASSERT_FALSE(line.IsEmpty()) << "exit code " << child.ExitCode << " (-1 is the timeout)\n"
		<< child.Output.CStr() << child.Errors.CStr();
	EXPECT_EQ(child.ExitCode, 0) << child.Output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(line.Contains(" readback=equal ")) << line.CStr();
	// Built in frame 1, compacted at frame 1 + MaxFramesInFlight + 1 (decision 30).
	EXPECT_TRUE(
		line.Contains(FString::Format(" compacted=3 compacted_at_frame={} ", 2u + graphics::rhi::MaxFramesInFlight)))
		<< line.CStr();
	EXPECT_TRUE(line.Contains(" reuse=same readback_reused=equal ")) << line.CStr();
	EXPECT_FALSE(line.Contains(" split_writes=0 ")) << "the large mesh was not split: " << line.CStr();
	EXPECT_TRUE(line.Contains(" problems=0 ")) << child.Output.CStr();
	EXPECT_TRUE(line.EndsWith(" messages=0")) << "the debug layer reported:\n" << child.Output.CStr();
}


// ---------------- M9b decision 17 on the hardware adapter: a TLAS with an inactive instance (sub-piece K2) ----------------


namespace
{
constexpr FStringLiteral TlasChildMode = "gpu-tlas-inactive-instance";

// The query's compute program: two rays along +z, from z = -1, each through the TLAS at t0 with inline RayQuery (no shader
// table), each writing four words to u0 - committed status (1: a triangle hit), instance index, instance ID, ray T's bits.
// Ray 0 (x 0.25, y 0.25) crosses both instances' regions: the inactive one's at z = 2, then the real one's at z = 5. Ray 1
// (x 15, y 0.25) crosses the inactive one's region alone.
constexpr FStringLiteral TlasQuerySource =
	"RaytracingAccelerationStructure Scene : register(t0);\n"
	"RWStructuredBuffer<uint> Output : register(u0);\n"
	"void Trace (uint Slot, float3 Origin)\n"
	"{\n"
	"\tRayDesc ray;\n"
	"\tray.Origin = Origin;\n"
	"\tray.Direction = float3(0.0, 0.0, 1.0);\n"
	"\tray.TMin = 0.0;\n"
	"\tray.TMax = 100.0;\n"
	"\tRayQuery<RAY_FLAG_NONE> query;\n"
	"\tquery.TraceRayInline(Scene, RAY_FLAG_NONE, 0xFF, ray);\n"
	"\twhile (query.Proceed())\n"
	"\t{\n"
	"\t}\n"
	"\tconst bool hit = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;\n"
	"\tOutput[Slot * 4u + 0u] = hit ? 1u : 0u;\n"
	"\tOutput[Slot * 4u + 1u] = hit ? query.CommittedInstanceIndex() : 0xFFFFFFFFu;\n"
	"\tOutput[Slot * 4u + 2u] = hit ? query.CommittedInstanceID() : 0xFFFFFFFFu;\n"
	"\tOutput[Slot * 4u + 3u] = hit ? asuint(query.CommittedRayT()) : 0u;\n"
	"}\n"
	"[numthreads(1, 1, 1)]\n"
	"void main ()\n"
	"{\n"
	"\tTrace(0u, float3(0.25, 0.25, -1.0));\n"
	"\tTrace(1u, float3(15.0, 0.25, -1.0));\n"
	"}\n";

// nvrhi's error and warning lines Capture holds (its validation layer's among them: CNvrhiMessageCallback writes them to the log).
std::vector<FString> NvrhiMessagesOf (const test::CLogCapture& Capture)
{
	std::vector<FString> messages;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		if (entry.Category == "nvrhi" && entry.Level != log::ELevel::Verbose)
		{
			messages.push_back(entry.Line.TrimEnd());
		}
	}
	return messages;
}

/**
 * The case on Device, nvrhi's validation layer over Backend's device (the hardware adapter, the D3D12 debug layer and GPU-based
 * validation on): one opaque triangle's BLAS, a TLAS of two instances built as BuildTlas builds it (a PreferFastTrace
 * description, the call's flags CGpuScene::TlasBuildCallFlags of it), instance 0 with no BLAS (inactive), scaled 10x and at
 * z = 2, instance 1 the real BLAS at z = 5, behind it; then a 1x1 compute dispatch whose two rays read what each hit, read
 * back - not when nvrhi refused the build (a TLAS never built is never traced). Prints one "tlas ..." line of what it saw, one
 * "problem: ..." line per failed check, then the debug layer's and nvrhi's messages, one "message: ..." line each. True when no
 * check failed.
 */
bool RunTlasCase (graphics::rhi::IGpuBackend& Backend, nvrhi::IDevice& Device)
{
	std::vector<FString> problems;
	const auto check = [&problems] (bool bHolds, const FString& What)
	{
		if (!bHolds)
		{
			problems.push_back(What);
		}
		return bHolds;
	};
	FString line("tlas");
	std::vector<FString> messages;
	const test::CLogCapture capture;   // nvrhi's own messages (CNvrhiMessageCallback writes them to the log)
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT TlasGpuTest {}", platform::GetCurrentProcessId()).ToPath();
	{
		std::error_code ec;
		std::filesystem::remove_all(dir, ec);
		std::filesystem::create_directories(dir, ec);
		graphics::rhi::CShaderCompiler compiler;
		graphics::rhi::SShaderBinary program;
		if (check(
			compiler.Init(dir) && platform::WriteFileText(dir / "TlasQuery.hlsl", TlasQuerySource),
			FString("the query program's source could not be written")))
		{
			graphics::rhi::SShaderCompileDesc desc;
			desc.SourcePath = dir / "TlasQuery.hlsl";
			desc.EntryPoint = "main";
			desc.Profile = "cs_6_6";
			program = compiler.Compile(desc);
			check(
				program.bSuccess && program.Blob,
				FString::Format("the query program does not compile: {}", program.Log));
		}

		nvrhi::IDevice& device = Device;
		uint32 words[8] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
		if (problems.empty())
		{
			// One opaque triangle in the z = 0 plane over x, y in [-1, 3], x + y <= 2.
			const float vertices[9] = { -1.0f, -1.0f, 0.0f, 3.0f, -1.0f, 0.0f, -1.0f, 3.0f, 0.0f };
			const uint32 indices[3] = { 0u, 1u, 2u };
			const auto input = [&device] (uint64 Bytes, const char* Name)
			{
				return device.createBuffer(nvrhi::BufferDesc()
					.setByteSize(Bytes)
					.setIsAccelStructBuildInput(true)
					.setDebugName(Name)
					.setInitialState(nvrhi::ResourceStates::Common)
					.setKeepInitialState(true));
			};
			nvrhi::BufferHandle vertexBuffer = input(sizeof(vertices), "TlasGpuTest vertices");
			nvrhi::BufferHandle indexBuffer = input(sizeof(indices), "TlasGpuTest indices");
			nvrhi::rt::GeometryDesc geometry;
			geometry
				.setTriangles(nvrhi::rt::GeometryTriangles()
					.setVertexBuffer(vertexBuffer)
					.setVertexFormat(nvrhi::Format::RGB32_FLOAT)
					.setVertexStride(3u * sizeof(float))
					.setVertexCount(3u)
					.setIndexBuffer(indexBuffer)
					.setIndexFormat(nvrhi::Format::R32_UINT)
					.setIndexCount(3u))
				.setFlags(nvrhi::rt::GeometryFlags::Opaque);
			nvrhi::rt::AccelStructHandle blas = device.createAccelStruct(nvrhi::rt::AccelStructDesc()
				.addBottomLevelGeometry(geometry)
				.setBuildFlags(nvrhi::rt::AccelStructBuildFlags::PreferFastTrace)
				.setDebugName("TlasGpuTest BLAS"));
			// BuildTlas's: the description without AllowEmptyInstances (its prebuild), the call with it (TlasBuildCallFlags).
			nvrhi::rt::AccelStructHandle tlas = device.createAccelStruct(nvrhi::rt::AccelStructDesc()
				.setTopLevelMaxInstances(2u)
				.setBuildFlags(nvrhi::rt::AccelStructBuildFlags::PreferFastTrace)
				.setDebugName("TlasGpuTest TLAS"));
			nvrhi::BufferHandle output = device.createBuffer(nvrhi::BufferDesc()
				.setByteSize(sizeof(words))
				.setStructStride(sizeof(uint32))
				.setCanHaveUAVs(true)
				.setInitialState(nvrhi::ResourceStates::UnorderedAccess)
				.setKeepInitialState(true)
				.setDebugName("TlasGpuTest output"));
			nvrhi::BufferHandle readback = device.createBuffer(nvrhi::BufferDesc()
				.setByteSize(sizeof(words))
				.setCpuAccess(nvrhi::CpuAccessMode::Read)
				.setInitialState(nvrhi::ResourceStates::CopyDest)
				.setKeepInitialState(true)
				.setDebugName("TlasGpuTest readback"));
			nvrhi::ShaderHandle shader = device.createShader(
				nvrhi::ShaderDesc().setShaderType(nvrhi::ShaderType::Compute).setEntryName("main"),
				program.Blob->GetBufferPointer(), program.Blob->GetBufferSize());
			nvrhi::BindingLayoutHandle layout = device.createBindingLayout(nvrhi::BindingLayoutDesc()
				.setVisibility(nvrhi::ShaderType::Compute)
				.addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(0u))
				.addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(0u)));
			nvrhi::BindingSetHandle set = device.createBindingSet(
				nvrhi::BindingSetDesc()
					.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(0u, tlas))
					.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(0u, output)),
				layout);
			nvrhi::ComputePipelineHandle pipeline = device.createComputePipeline(
				nvrhi::ComputePipelineDesc().setComputeShader(shader).addBindingLayout(layout));
			if (check(
				vertexBuffer && indexBuffer && blas && tlas && output && readback && shader && layout && set
					&& pipeline,
				FString("an object of the case could not be made")))
			{
				nvrhi::rt::InstanceDesc instances[2];
				const nvrhi::rt::AffineTransform inactive = {
					10.0f, 0.0f, 0.0f, 0.0f, 0.0f, 10.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 2.0f
				};
				const nvrhi::rt::AffineTransform behind = {
					1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 5.0f
				};
				instances[0]
					.setTransform(inactive)
					.setInstanceID(7u)
					.setInstanceMask(0xFFu)
					.setFlags(nvrhi::rt::InstanceFlags::TriangleCullDisable)
					.setBLAS(nullptr);
				instances[1]
					.setTransform(behind)
					.setInstanceID(9u)
					.setInstanceMask(0xFFu)
					.setFlags(nvrhi::rt::InstanceFlags::TriangleCullDisable)
					.setBLAS(blas);
				nvrhi::CommandListHandle list = device.createCommandList();
				list->open();
				list->writeBuffer(vertexBuffer, vertices, sizeof(vertices));
				list->writeBuffer(indexBuffer, indices, sizeof(indices));
				list->buildBottomLevelAccelStruct(
					blas, &geometry, 1u, nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
				// nvrhi's validation layer refuses the build in the call, before the device sees it (a null BLAS without
				// AllowEmptyInstances: validation-commandlist.cpp:1901-1918), and the TLAS then holds no build: nothing traces it.
				const size_t messagesBefore = NvrhiMessagesOf(capture).size();
				list->buildTopLevelAccelStruct(
					tlas, instances, 2u, test::CGpuSceneTestAccess::TlasBuildCallFlags(tlas->getDesc().buildFlags));
				const bool bBuilt = check(
					NvrhiMessagesOf(capture).size() == messagesBefore,
					FString("nvrhi refused the TLAS build (its message below)"));
				if (bBuilt)
				{
					list->setComputeState(nvrhi::ComputeState().setPipeline(pipeline).addBindingSet(set));
					list->dispatch(1u, 1u, 1u);
					list->copyBuffer(readback, 0u, output, 0u, sizeof(words));
				}
				list->close();
				device.executeCommandList(list);
				check(device.waitForIdle(), FString("the device did not go idle"));
				if (bBuilt)
				{
					if (const void* const mapped = device.mapBuffer(readback, nvrhi::CpuAccessMode::Read);
						check(mapped != nullptr, FString("no readback")))
					{
						std::memcpy(words, mapped, sizeof(words));
						device.unmapBuffer(readback);
					}
				}
			}
			device.waitForIdle();
		}
		device.runGarbageCollection();
		std::filesystem::remove_all(dir, ec);
		float t0 = 0.0f;
		std::memcpy(&t0, &words[3], sizeof(t0));
		// Ray 0: the real instance, index 1 (the inactive one keeps index 0), its ID, at t 6 (z -1 to 5); never the inactive one
		// in front (index 0, ID 7, t 3). Ray 1: nothing (the inactive one's region alone).
		line += FString::Format(
			" ray0_hit={} ray0_index={} ray0_id={} ray0_t={:.3f} ray1_hit={} ray1_index={}", words[0],
			static_cast<int32>(words[1]), static_cast<int32>(words[2]), t0, words[4], static_cast<int32>(words[5]));
		check(
			words[0] == 1u && words[1] == 1u && words[2] == 9u && t0 > 5.99f && t0 < 6.01f,
			FString::Format(
				"ray 0 hit {} instance {} (ID {}) at t {}: not the real instance 1 (ID 9) at t 6", words[0], words[1],
				words[2], t0));
		check(
			words[4] == 0u,
			FString::Format("ray 1 hit instance {} (ID {}): the inactive instance was hit", words[5], words[6]));
	}
	for (FString& message : graphics::rhi::gputest::TakePlacementTestBackendMessages(Backend))
	{
		messages.push_back(std::move(message));
	}
	for (FString& message : NvrhiMessagesOf(capture))
	{
		messages.push_back(std::move(message));
	}
	line += FString::Format(" problems={} messages={}\n", problems.size(), messages.size());
	for (const FString& problem : problems)
	{
		line += FString::Format("problem: {}\n", problem);
	}
	for (const FString& message : messages)
	{
		line += FString::Format("message: {}\n", message);
	}
	WriteOutput(line);
	return problems.empty();
}

int RunTlasChild (std::span<const FString> /*Arguments*/)
{
	FString error;
	std::unique_ptr<graphics::rhi::IGpuBackend> backend =
		graphics::rhi::gputest::CreatePlacementTestBackend(true, true, true, &error);
	if (backend == nullptr)
	{
		WriteOutput(FString::Format("error={}\n", error));
		return 1;
	}
	// nvrhi's validation layer over the backend's device, as the engine's Debug runs wrap theirs (D3D12Backend.cpp): what refuses
	// a TLAS instance with no BLAS unless the build call has AllowEmptyInstances. Its messages go to the device's message callback,
	// the log's "nvrhi" lines. Core-Test calls nvrhi here itself: useCore links nvrhi's import library where nvrhi is a DLL.
	nvrhi::DeviceHandle validated = nvrhi::validation::createValidationLayer(backend->GetDevice());
	const bool bOk = validated != nullptr && RunTlasCase(*backend, *validated);
	validated = nullptr;
	backend.reset();
	return bOk ? 0 : 1;
}

const bool bTlasChildRegistered = test::RegisterChildMode(TlasChildMode, &RunTlasChild);
}


// M9b decision 17 on the hardware adapter, under nvrhi's validation layer, the D3D12 debug layer and GPU-based validation: a TLAS
// of two instances built with the flags BuildTlas passes (CGpuScene::TlasBuildCallFlags), the first naming no BLAS (inactive)
// and covering a ray in front of the second, a real BLAS, raises no message; a ray-query compute dispatch then finds the real
// instance at index 1 (the inactive one keeps index 0, so the TLAS instance index stays the instance buffer's) and never the
// inactive one, also where it alone lies. Seen failing with the inactive instance given the real BLAS (ray 0 hit instance 0 at
// t 3, ray 1 hit it too), and with TlasBuildCallFlags returning the description's flags alone (nvrhi's validation layer: "TLAS
// TlasGpuTest TLAS build instance 0 has a NULL bottomLevelAS", the build refused, nothing traced).
TEST(
	GpuGeometryPoolGpuTest,
	OnTheHardwareAdapterATlasInstanceWithNoBlasIsInactiveKeepsItsIndexAndRaisesNoDebugLayerMessage)
{
	if (!AreGpuTestsOn())
	{
		GTEST_SKIP() << "the hardware adapter's tests run with FRT_GPU_TESTS=1, under the GPU lock (M8 decision 40)";
	}
	const FString arguments[] = { FString(test::ChildModeSwitch) + TlasChildMode };
	const test::SProcessResult child =
		test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(120));
	FString line;
	for (const FStringView text : child.Output.View().Lines())
	{
		if (text.TrimEnd().StartsWith("tlas "))
		{
			line = FString(text.TrimEnd());
		}
	}
	std::printf("[          ] %s\n", line.CStr());
	ASSERT_FALSE(line.IsEmpty()) << "exit code " << child.ExitCode << " (-1 is the timeout)\n"
		<< child.Output.CStr() << child.Errors.CStr();
	EXPECT_EQ(child.ExitCode, 0) << child.Output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(line.Contains(" ray0_hit=1 ray0_index=1 ray0_id=9 ray0_t=6.000 ")) << line.CStr();
	EXPECT_TRUE(line.Contains(" ray1_hit=0 ")) << line.CStr();
	EXPECT_TRUE(line.Contains(" problems=0 ")) << child.Output.CStr();
	EXPECT_TRUE(line.EndsWith(" messages=0")) << "the debug layer or nvrhi reported:\n" << child.Output.CStr();
}

TEST(GpuGeometryPoolWarpTest, BuffersTheDeviceCannotCreateFailTheirMeshInOneLineThatSaysWhyAndTheNextMeshPublishes)
{
	FString error;
	std::unique_ptr<graphics::rhi::IGpuBackend> backend = graphics::rhi::gputest::CreateWarpBackend(&error);
	ASSERT_TRUE(backend) << error.CStr();
	{
		CGeometryRig rig(*backend);
		platform::SIoBackendDesc ioDesc;
		ioDesc.bDevHost = true;
		ioDesc.bDisableGpuDecompression = true;
		std::unique_ptr<platform::IIoBackend> host = platform::CreateHostIoBackend(ioDesc, &error);
		ASSERT_TRUE(host != nullptr && host->GetName() == "DirectStorage")
			<< "no DirectStorage backend: " << error.CStr();
		CRecordingIo io(*host);
		io.AttachGpuDevice(backend->GetNativeDeviceForIo());
		{
			// Declared first, destroyed last: every block (the meshes', the pool's copies) goes back into it.
			CAssetHeap heap;
			jobs::CWorkerPool workers(jobs::SWorkerPoolDesc { .ThreadCount = 1u, .Name = "FRT GeometryPoolWarpTest" });
			CNoChunkSource source;
			CIoDispatcher dispatcher(io, source, workers, &heap);
			CSlotTable table(64u);
			table.StartUp();
			{
				CGpuGeometryPool pool;
				pool.Initialize(rig.Device, *backend);
				pool.Attach(dispatcher, SGpuResidencyDesc {});
				CScopedGeometryPool installed(pool);
				uint64 nextId = 0u;
				uint64 nextOrder = 0u;
				const auto newSlot = [&] (FStringView Name)
				{
					SSlotInit init;
					init.Id64 = SAssetId64 { ++nextId };
					init.DebugName = Name;
					init.bMapId = false;
					const HAsset slot = table.CreateSlot(init);
					(void)table.BumpContentVersion(slot);
					return slot;
				};
				const auto addMesh = [&] (FStringView Name, SSyntheticMesh&& Data)
				{
					SCaseMesh mesh;
					mesh.Data = std::move(Data);
					mesh.Mesh = newSlot(Name);
					mesh.Model = newSlot(FString::Format("{} model", Name).View());
					table.SetImports(mesh.Model, std::span<const HAsset>(&mesh.Mesh, 1u));
					SGeometryStreams streams = mesh.Data.Streams;
					streams.DebugName = Name;
					pool.Admit(mesh.Mesh, SIssueOrder { ++nextOrder, 0u }, streams);
					return mesh;
				};
				const SCaseMesh failing =
					addMesh("/WarpTest/A.mesh", MakeSyntheticMesh(300u, 900u, 1u, 21u, true, &heap));
				const SCaseMesh next =
					addMesh("/WarpTest/B.mesh", MakeSyntheticMesh(500u, 1500u, 2u, 22u, true, &heap));

				// One tick: A's first placed creation throws after its bind, B (used after it) is created and written.
				test::CLogCapture capture;
				pool.AddGpuUse(failing.Mesh);
				pool.AddGpuUse(next.Mesh);
				graphics::rhi::SetPlacementFaultsForTest(0u, false, 1u);
				rig.Frame([&] (graphics::CRenderContext& Render)
				{
					pool.TickGpu(SResidencyContext { rig.FrameNumber, true, 120u }, Render);
				});
				graphics::rhi::SetPlacementFaultsForTest(0u, false, 0u);

				std::vector<FString> errors;
				for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
				{
					if (entry.Level == log::ELevel::Error)
					{
						errors.push_back(entry.Line);
					}
				}
				FString all;
				for (const FString& line : errors)
				{
					all += line.View();
				}
				EXPECT_EQ(errors.size(), 1u) << "one failed mesh, one line:\n" << all.CStr();
				const FString line = !errors.empty() ? errors.back() : FString();
				const FString expected = FString::Format(
					"[assets] {} /WarpTest/A.mesh (the mesh of /WarpTest/A.mesh model): ",
					FormatDiagnosticCode(Load001));
				EXPECT_TRUE(line.View().StartsWith(expected.View()))
					<< "the mesh and its referrer chain: " << line.CStr();
				EXPECT_TRUE(
					line.Contains("its GPU buffers could not be created: a creation made to fail after its bind"))
					<< "the device's reason: " << line.CStr();

				const SGeometryPoolStats stats = pool.GetStats();
				EXPECT_TRUE(pool.GetSlotState(failing.Mesh).bFailed);
				EXPECT_EQ(pool.GetBuffers(failing.Mesh), nullptr);
				EXPECT_TRUE(pool.GetSlotState(next.Mesh).bPublished);
				EXPECT_EQ(stats.Failed, 1u);
				EXPECT_EQ(stats.Published, 1u);
				EXPECT_EQ(stats.BuffersCreated, 3u) << "only B's buffers count";
				EXPECT_EQ(io.Batches, 1u);
				EXPECT_EQ(io.Groups, std::vector<uint32> { 1u }) << "B's group alone";
				// A's range came back as its creation threw: the allocator holds B's ranges alone, which are B's charge.
				EXPECT_EQ(stats.PlacedBytes, pool.GetResidentBytes());
				EXPECT_EQ(rig.Device.GetHeapAllocatorStats().Ranges, 3u);

				// B's bytes, read back after the frame ran.
				for (uint32 stream = 0u; stream < StreamCount; ++stream)
				{
					std::vector<uint8> bytes;
					EXPECT_TRUE(pool.ReadBack(next.Mesh, static_cast<EGeometryStream>(stream), bytes))
						<< "stream " << stream;
					EXPECT_TRUE(bytes == ExpectedBytes(next.Data, static_cast<EGeometryStream>(stream)))
						<< "stream " << stream << " reads back " << bytes.size() << " byte(s)";
				}

				// The renderer's detach: the drain, every buffer released, their releases retired.
				EXPECT_TRUE(pool.DrainForDetach(10.0));
				pool.ReleaseAll();
				rig.Frame([] (graphics::CRenderContext&) {});
				pool.Shutdown();
				EXPECT_EQ(rig.Device.GetHeapAllocatorStats().Ranges, 0u) << "placed ranges are left after the detach";
			}
			(void)table.ShutDown();
			dispatcher.DrainForBarrier();
			(void)dispatcher.DrainCompletions([] (SIoGroupResult&) {});
		}
		io.AttachGpuDevice(nullptr);
		host.reset();
		rig.Frame([] (graphics::CRenderContext&) {});
		rig.Shutdown();
	}
}


namespace
{
/**
 * An I/O backend that takes every batch and reports none until ReportAll (an I/O thread that never reported, made certain):
 * it never touches a write's destination or source. ReportAll reports each batch's groups written, to the sink it was issued
 * with, once.
 */
class CSilentIo final : public platform::IIoBackend
{
public:
	[[nodiscard]] virtual FStringView GetName () const noexcept override { return "Silent"; }

	virtual platform::HIoFile OpenFile (FStringView /*Path*/, FString* OutError = nullptr) override
	{
		if (OutError != nullptr)
		{
			*OutError = FString("the silent backend opens no file");
		}
		return {};
	}

	virtual void CloseFile (platform::HIoFile /*File*/) override {}
	virtual void AttachGpuDevice (void* /*NativeDevice*/) override {}
	virtual void Cancel (uint64 /*TagMask*/, uint64 /*TagValue*/) override {}

	virtual bool GetGpuFence (platform::HIoBatch /*Batch*/, platform::SNativeFence& /*Out*/) const override
	{
		return false;
	}

	[[nodiscard]] virtual platform::SIoBackendStats GetStats () const override { return {}; }

	virtual platform::HIoBatch Issue (
		std::span<const platform::SIoRead> /*Reads*/,
		std::span<const uint32> GroupEnds,
		platform::EIoPriority /*Priority*/,
		platform::IIoCompletionSink& Sink) override
	{
		SHeld& held = Held.emplace_back();
		held.Handle = platform::HIoBatch { ++NextBatch };
		held.Sink = &Sink;
		held.Groups = static_cast<uint32>(GroupEnds.size());
		return held.Handle;
	}

	// Every batch held so far reports its groups written; returns how many batches reported.
	uint32 ReportAll ()
	{
		std::vector<SHeld> held;
		held.swap(Held);
		for (const SHeld& batch : held)
		{
			for (uint32 group = 0u; group < batch.Groups; ++group)
			{
				const platform::SIoGroupStatus status { group, false, 0u };
				batch.Sink->OnGroupsComplete(batch.Handle, std::span<const platform::SIoGroupStatus>(&status, 1u));
			}
		}
		return static_cast<uint32>(held.size());
	}

	[[nodiscard]] uint32 GetHeldCount () const { return static_cast<uint32>(Held.size()); }

private:
	struct SHeld
	{
		platform::HIoBatch Handle;
		platform::IIoCompletionSink* Sink = nullptr;
		uint32 Groups = 0u;
	};


	std::vector<SHeld> Held;
	uint64 NextBatch = 0u;
};
}


TEST(GpuGeometryPoolWarpTest, APoolThatGoesWithABatchNeverReportedAbandonsItsBuffersForTheProcessInOneLine)
{
	// Cross-piece finding G3-1: a pool destroyed with a batch whose I/O thread never reported (a detach whose drain gave up)
	// keeps the batch (LeakInFlight), and the buffers that batch writes into must stay too: the frame fence a Destroy retires
	// them with orders nothing against a DirectStorage write, and the device's Shutdown would free them and their placement
	// heap under it. So nothing of the leaked batch's buffers is released: its three placed ranges stay placed past every
	// later frame fence, the device counts three abandoned resources of those ranges' bytes, and its Shutdown says so in one
	// line. Its source blocks stay while the backend may still read them and go at its late report (finding 1 of xf3's
	// review), so the asset heap they came from goes empty, as the process's own heap must by the end (it asserts so).
	FString error;
	std::unique_ptr<graphics::rhi::IGpuBackend> backend = graphics::rhi::gputest::CreateWarpBackend(&error);
	ASSERT_TRUE(backend) << error.CStr();
	{
		test::CLogCapture capture;
		CGeometryRig rig(*backend);
		CSilentIo io;
		// The heap of the batch's source blocks: kept for the process (released, never destroyed) only if a block outlives the
		// late report, so that failure is an expectation's, not the heap's assertion.
		auto heap = std::make_unique<CAssetHeap>();
		{
			jobs::CWorkerPool workers(jobs::SWorkerPoolDesc { .ThreadCount = 1u, .Name = "FRT GeometryPoolWarpTest" });
			CNoChunkSource source;
			CIoDispatcher dispatcher(io, source, workers, heap.get());
			CSlotTable table(64u);
			table.StartUp();
			uint64 placedBytes = 0u;
			{
				CGpuGeometryPool pool;
				pool.Initialize(rig.Device, *backend);
				pool.Attach(dispatcher, SGpuResidencyDesc {});
				CScopedGeometryPool installed(pool);
				pool.SetReportTimeoutForTest(0.05);
				SSlotInit init;
				init.Id64 = SAssetId64 { 1u };
				init.DebugName = "/WarpTest/Leaked.mesh";
				init.bMapId = false;
				const HAsset mesh = table.CreateSlot(init);
				(void)table.BumpContentVersion(mesh);
				const SSyntheticMesh data = MakeSyntheticMesh(300u, 900u, 1u, 23u, true, heap.get());
				SGeometryStreams streams = data.Streams;
				streams.DebugName = "/WarpTest/Leaked.mesh";
				pool.Admit(mesh, SIssueOrder { 1u, 0u }, streams);
				pool.AddGpuUse(mesh);
				rig.Frame([&] (graphics::CRenderContext& Render)
				{
					pool.TickGpu(SResidencyContext { rig.FrameNumber, true, 120u }, Render);
				});
				EXPECT_EQ(io.GetHeldCount(), 1u) << "one batch issued, never reported";
				EXPECT_EQ(pool.GetStats().ReportTimeouts, 1u);
				EXPECT_EQ(rig.Device.GetHeapAllocatorStats().Ranges, 3u) << "the mesh's three placed buffers";
				placedBytes = rig.Device.GetHeapAllocatorStats().UsedBytes;

				// The renderer's detach gives up on the batch; ReleaseAll leaves its version to it; then the pool goes.
				EXPECT_FALSE(pool.DrainForDetach(0.05));
				pool.ReleaseAll();
			}
			rig.Frame([] (graphics::CRenderContext&) {});
			rig.Frame([] (graphics::CRenderContext&) {});
			EXPECT_EQ(rig.Device.GetHeapAllocatorStats().Ranges, 3u)
				<< "a buffer the leaked batch writes was released: its range came back";
			EXPECT_EQ(rig.Device.GetHeapAllocatorStats().UsedBytes, placedBytes);
			EXPECT_EQ(rig.Device.GetAbandonedStats().Resources, 3u);
			EXPECT_EQ(rig.Device.GetAbandonedStats().PlacedBytes, placedBytes);
			EXPECT_NE(heap->GetTotal().Blocks, 0u)
				<< "the unreported batch's source blocks stay while the backend may read them";

			// The I/O thread reports at last: into the batch the pool kept for it, which lets its source blocks go.
			EXPECT_EQ(io.ReportAll(), 1u);
			EXPECT_EQ(heap->GetTotal().Blocks, 0u) << "a source block outlived the leaked batch's last report";
			(void)table.ShutDown();
			dispatcher.DrainForBarrier();
			(void)dispatcher.DrainCompletions([] (SIoGroupResult&) {});
		}
		if (heap->GetTotal().Blocks != 0u)
		{
			(void)heap.release();   // failed above: kept, as it may not go with a block
		}
		heap.reset();
		rig.Shutdown();
		uint32 lines = 0u;
		FString line;
		for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
		{
			if (entry.Line.Contains("[rhi]") && entry.Line.Contains("abandoned"))
			{
				++lines;
				line = entry.Line;
			}
		}
		EXPECT_EQ(lines, 1u) << "the abandoned resources, counted in one line";
		EXPECT_TRUE(line.Contains("3 resource(s) a GPU write could still reach")) << line.CStr();
	}
	backend.reset();
}

TEST(GpuGeometryPoolWarpTest, AnAbandonedBufferIsHeldForTheProcessPastTheDevicesShutdown)
{
	// Finding 4 of xf3's review: what CDevice::Abandon keeps for the process (the pool's LeakInFlight gives it a leaked batch's
	// buffers) is the destination itself, not only its range's bookkeeping, its count and its line, which the case above
	// checks (its I/O backend never touches a destination, so a buffer freed under it would pass). A placed buffer made as the
	// nvrhi geometry ops make one is abandoned while the test holds a probe reference of its own, so nothing is freed under the
	// test whatever Abandon does: past the device's Shutdown and nvrhi's garbage collection exactly one reference besides the
	// probe's still holds it, the process's, and its native resource still describes it. Once the probe lets go, the buffer
	// stays alive for the process, as every abandoned resource does.
	FString error;
	std::unique_ptr<graphics::rhi::IGpuBackend> backend = graphics::rhi::gputest::CreateWarpBackend(&error);
	ASSERT_TRUE(backend) << error.CStr();
	constexpr uint64 Bytes = 4096u;
	nvrhi::BufferHandle probe;
	void* native = nullptr;
	{
		test::CLogCapture capture;   // takes the Shutdown's abandoned line, which the case above checks
		CGeometryRig rig(*backend);
		graphics::rhi::CGpuHeapAllocator& allocator = rig.Device.CreateHeapAllocator("AbandonProbe");
		graphics::rhi::SGpuBuffer buffer = rig.Device.CreateBuffer(
			nvrhi::BufferDesc()
				.setByteSize(Bytes)
				.setCanHaveRawViews(true)
				.setIsAccelStructBuildInput(true)
				.setDebugName("/WarpTest/Abandoned.mesh RtVertices"),
			graphics::rhi::SBufferViews { .Srv = graphics::rhi::EBufferViewKind::Raw },
			graphics::rhi::SGpuPlacement { &allocator });
		ASSERT_TRUE(buffer.IsValid());
		ASSERT_TRUE(buffer.Placed.IsValid());
		probe = buffer.Buffer;
		native = backend->GetNativeBufferForIo(*buffer.Buffer);
		rig.Device.Abandon(buffer);
		EXPECT_FALSE(buffer.IsValid());
		EXPECT_EQ(rig.Device.GetAbandonedStats().Resources, 1u);
		rig.Frame([] (graphics::CRenderContext&) {});
		rig.Frame([] (graphics::CRenderContext&) {});
		rig.Shutdown();
	}
	ASSERT_TRUE(probe);
	EXPECT_EQ(probe->GetRefCount(), 2u)
		<< "the probe's reference and the process's: the abandoned buffer would have gone without the probe";
	uint64 nativeBytes = 0u;
	EXPECT_TRUE(graphics::rhi::gputest::DescribeNativeBuffer(native, nativeBytes));
	EXPECT_EQ(nativeBytes, Bytes);
	probe = nullptr;   // before nvrhi's device; the process's reference stays
	backend.reset();
}

#endif
