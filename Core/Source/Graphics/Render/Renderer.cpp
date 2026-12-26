#include "Renderer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <stdexcept>

#include "imgui.h"

#include "BuildConfig.h"
#include "EnginePaths.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/TextureType.h"
#include "Containers/String.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/Passes/Denoiser.h"
#include "Graphics/Render/Passes/FrameCapture.h"
#include "Graphics/Render/Passes/PathTracer.h"
#include "Graphics/Render/Passes/PostProcess.h"
#include "Graphics/Render/Passes/RasterPreview.h"
#include "Graphics/Render/Passes/Upscaler.h"
#include "Graphics/Render/RenderView.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Log/Log.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"
#include "Profiler/Profiler.h"
#include "UI/ImGuiRenderer.h"


namespace frt::graphics
{
namespace
{
// The frame's command list. nvrhi creates a D3D12 list and allocator at open() when none of its pool is free, and
// resets a pooled pair once its own fence shows the GPU is done with it. Not immediate: AbandonFrame closes it without
// executing it (N13). Uploads suballocate 32 MiB chunks of its upload pool, acceleration-structure builds 16 MiB
// chunks of its scratch pool. The backend's live-object guard sees it too, in every configuration: the device's own
// count sees a command list only under the validation layer.
nvrhi::CommandListHandle CreateFrameList (rhi::IGpuBackend& Backend)
{
	nvrhi::CommandListHandle list = Backend.GetDevice()->createCommandList(nvrhi::CommandListParameters()
		.setEnableImmediateExecution(false)
		.setUploadChunkSize(32ull * 1024ull * 1024ull)
		.setScratchChunkSize(16ull * 1024ull * 1024ull));
	if (!list)
	{
		throw std::runtime_error("nvrhi: the frame's command list could not be created");
	}
	Backend.GetLiveObjects().Add(list.Get(), "command list", "FRT Frame");
	return list;
}

// The upload trim (Q13). nvrhi reuses the chunks of a list's upload pool once the GPU is done with them but frees none
// while the list lives (d3d12-upload.cpp suballocateBuffer), so after a burst of streaming the pool stays at its peak.
// Once texture streaming has been idle for this many frames and the pool holds more than this, the frame list is
// replaced. No pool measured holds more (brief 4.12, probe (1b), in 32 MiB chunks), so no gate or smoke run trims (since
// M8 texture bytes reach the GPU through DirectStorage, not this pool, so it holds less still: decision 15): the
// launcher's holds 32 MiB after frame 1, 160 after frame 2 (128 in the resize gate's Raster run) and 256 from frame 3
// to the last, in Raster and PathTraced alike, over 402 frames and over the resize gate's 1439; the editor smoke's
// 224 MiB from frame 5 to its last, 1096, in Debug and Development; Blank's accumulation 64 MiB from frame 2. A fresh
// list needs one chunk a frame: a trim at every idle frame (probe (1c)) replaced the list 337 times a run, 32 MiB each
// after the first. Raster's capture stayed identical, but PathTraced's went past its tolerance in all five attempts
// (rel-RMSE 1.3e-4 to 4.0e-4), for a cause not yet found, so a lower threshold waits until it is found.
constexpr uint32 kUploadTrimIdleFrames = 60u;
constexpr uint64 kUploadTrimBytes = 256ull * 1024ull * 1024ull;

// A texture view's output between frames, where the UI samples it: the state MakeViewOutputDesc creates it in and
// RecordPost returns it to. PixelShaderResource is what D3D12's PIXEL_SHADER_RESOURCE is in nvrhi's terms, its one
// nvrhi value (brief 2.6), never ShaderResource, which would add NON_PIXEL_SHADER_RESOURCE.
constexpr nvrhi::ResourceStates kViewOutputIdleState = nvrhi::ResourceStates::PixelShaderResource;

// How long AttachAssets(nullptr) waits for the streamable manager to be idle before it detaches anyway (asset-manager
// M6 decision 6: the exit's wait, which logs and goes on), and for the GpuTextures pool's issued batches (M8 decision 16).
constexpr double kAssetsDetachTimeoutSeconds = 10.0;
// A wait that ends false within this of the timeout counts as the timeout: a timed wait may round its timeout down to
// whole milliseconds or to the system timer's tick (15.6 ms) and return that much early.
constexpr double kAssetsDetachTimeoutSlackSeconds = 0.016;

// Reversed-Z infinite perspective (row-vector convention): NDC z = Near / viewZ.
DirectX::XMMATRIX MakeReversedInfinitePerspective (float FovY, float Aspect, float Near)
{
	const float f = 1.0f / std::tan(0.5f * FovY);
	// clang-format off
	return DirectX::XMMATRIX(
		f / Aspect, 0.0f, 0.0f, 0.0f,
		0.0f, f, 0.0f, 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f,
		0.0f, 0.0f, Near, 0.0f);
	// clang-format on
}

uint64 HashBytes (uint64 Hash, const void* Data, size_t Size)
{
	const uint8* bytes = static_cast<const uint8*>(Data);
	for (size_t i = 0; i < Size; ++i)
	{
		Hash ^= bytes[i];
		Hash *= 1099511628211ull;
	}
	return Hash;
}

// Pass dumps (N4): FRT_DUMP_FRAME=N records raw copies of every pass output on the N-th frame the
// renderer records - the automation's frame N, as a scripted run records every frame - into
// FRT_DUMP_DIR (by default <captures>/Dumps), listed in recording order in its dumps.txt
// (CFrameCapture). Each variable honoured logs "[rhi] warning: switch <NAME>=<value> active": PortGate
// requires that line of a switch it set, and fails a run that shows one it did not set.
void ConfigureDumps (CFrameCapture& Capture)
{
	const std::optional<FString> frame = platform::GetEnvironmentValue("FRT_DUMP_FRAME");
	if (!frame || frame->IsEmpty())
	{
		return;
	}
	const std::optional<uint64> number = frame->TrimStartAndEnd().TryParse<uint64>();
	if (!number || *number == 0u)
	{
		log::Warning("rhi", "warning: FRT_DUMP_FRAME={} is not a frame number from 1: no pass dumps", *frame);
		return;
	}
	std::filesystem::path directory = paths::GetCaptureDir() / "Dumps";
	const std::optional<FString> directoryValue = platform::GetEnvironmentValue("FRT_DUMP_DIR");
	const bool bDirectory = directoryValue && !directoryValue->IsEmpty();
	if (bDirectory)
	{
		const std::optional<std::filesystem::path> path = directoryValue->TryToPath();
		if (!path)
		{
			log::Warning(
				"rhi", "warning: FRT_DUMP_DIR={} is not a path: no pass dumps",
				FString::FromUtf8Lossy(*directoryValue));
			return;
		}
		directory = *path;
	}
	Capture.SetDumpFrame(*number, directory);
	log::Warning("rhi", "warning: switch FRT_DUMP_FRAME={} active", *frame);
	if (bDirectory)
	{
		log::Warning("rhi", "warning: switch FRT_DUMP_DIR={} active", *directoryValue);
	}
}


// One output a pass dump copies: the texture, in the state the frame left it in at that point. Not const: the dump's
// round trip to CopySource and back goes through the texture's state.
struct SDumpTarget
{
	FStringLiteral Name;
	rhi::SGpuTexture* Texture = nullptr;

	SDumpTarget (FStringLiteral InName, rhi::SGpuTexture* InTexture)
		: Name(InName)
		, Texture(InTexture)
	{}
};


// On the dump frame, raw copies of Targets as the frame's recording has left them at this point.
void DumpTargets (
	CFrameCapture& Capture,
	CRenderContext& Context,
	const CRenderView& View,
	std::initializer_list<SDumpTarget> Targets)
{
	if (!Capture.IsDumpFrame(Context.FrameNumber + 1u))
	{
		return;
	}
	// A copy starts from the state a texture records, which a transition still queued has already
	// moved on: the queue goes first.
	Context.FlushBarriers();
	for (const SDumpTarget& target : Targets)
	{
		if (target.Texture && target.Texture->IsValid())
		{
			Capture.RecordDump(Context.CommandList, Context.Barriers, View.GetName(), target.Name, *target.Texture);
		}
	}
}
}


CRenderer::CRenderer (
	CWindow* InWindow,
	const rhi::SShaderCacheSettings& ShaderCacheSettings,
	assets::CFileWatcherService* FileWatcher)
{
	// The device, its queue and fence, and the window's swap chain (brief 6.1: created first,
	// released last).
	rhi::SBackendDesc backendDesc;
	backendDesc.Window = InWindow;
	Backend = rhi::IGpuBackend::CreateD3D12(backendDesc);

	FrameList = CreateFrameList(*Backend);

	// Textures and buffers through nvrhi's device; the backend's guard sees each one (brief 4.3). The bindless table
	// first: nothing has taken a descriptor of nvrhi's shader-visible heap yet, so it starts at heap index 0.
	Rhi.Init(Backend->GetDevice(), Backend->GetCaps(), Backend->GetLiveObjects());
	const rhi::SDeviceCaps& caps = Rhi.GetCaps();
	{
		std::fprintf(
			stdout, "[renderer] %s | SM %s | DXR tier %d.%d | SER %s%s | bindless tier %d\n",
			FString(Backend->GetAdapterName()).CStr(), rhi::ShaderModelName(caps.HighestShaderModel),
			caps.RaytracingTier / 10, caps.RaytracingTier % 10, caps.bShaderExecutionReordering ? "yes" : "no",
			caps.bShaderExecutionReordering ? (caps.bSerActuallyReorders ? " (reorders)" : " (no-op)") : "",
			static_cast<int>(caps.ResourceBindingTier));
		std::fflush(stdout);
	}
	if (!caps.CanTrace())
	{
		std::fprintf(stderr, "[renderer] DXR tier 1.1 is required for the path tracer; raster preview only.\n");
	}

	ShaderCompiler.Init(paths::GetShaderRootDir());
	ShaderCache.Init(ShaderCompiler, ShaderCacheSettings);
	// Hot reload of programs, through the engine's file watcher (dev builds; Release has none and reloads
	// nothing); materials reload through the asset pipeline (asset-manager M7 decision 23). Its compute
	// pipelines join the backend's guard, as every nvrhi object does.
	Pipelines.Init(Rhi, Backend->GetLiveObjects(), ShaderCache, FileWatcher);
#if !FRT_WITH_DEV_TOOLS
	Pipelines.SetHotReloadEnabled(false);
#endif

	// Per view ~19 scopes (a real-time path-traced view), plus a few scene ones. One nvrhi timer query per scope and
	// frame slot, 512 in all, nvrhi's maxTimerQueries (the backend's device description); they join the backend's
	// guard, as every nvrhi object does.
	GpuProfiler.Init(Backend->GetDevice(), Backend->GetLiveObjects(), 256u, rhi::MaxFramesInFlight);
	// The counters' buffers through CDevice, which the backend's guard sees, before anything else takes a bindless
	// slot: the counter buffer's raw UAV is the table's first slot, 0, as it always was, which b1 names while they
	// count.
	RayCounters.Init(Rhi, rhi::MaxFramesInFlight);

	Scene = std::make_unique<CGpuScene>();
	// Its acceleration structures join the backend's guard, as every nvrhi object does; its GpuTextures pool creates its
	// textures through Rhi and hands DirectStorage their native resources through the backend (M8 decisions 5, 6).
	Scene->Initialize(Rhi, *Backend, Backend->GetLiveObjects(), Pipelines);
	// The path tracer's programs, compiled here in their order; every view's CPathTracer gets the same handles back from
	// the library's dedupe. PrepareScene builds the two ray-tracing pipelines in the first frame a view traces.
	const SPathTracerPrograms pathTracerPrograms = CPathTracer::RegisterPrograms(Pipelines, caps);
	PathTracerBase = pathTracerPrograms.Base;
	PathTracerSer = pathTracerPrograms.Ser;
	ReferenceResampler = CreateUpscaler(EUpscalerKind::None);
	ReferenceResampler->Initialize(Rhi, Pipelines);
	Capture = std::make_unique<CFrameCapture>();
	// Its staging textures join the backend's guard, as every nvrhi object does.
	Capture->Initialize(Rhi, Backend->GetLiveObjects());
	ConfigureDumps(*Capture);
}

// The shutdown order of brief 6.1, steps 1 to 6; the backend is step 7.
CRenderer::~CRenderer ()
{
	// Hosts detach before they reset the renderer (asset-manager M6 decision 6); this covers a path that did not, so no
	// I/O backend keeps the device past the backend.
	AttachAssets(nullptr);
	FlushCommandQueue();
	for (std::unique_ptr<CRenderView>& view : Views)
	{
		ShutdownView(*view);
	}
	Views.clear();
	if (Capture)
	{
		Capture->Shutdown();
	}
	if (ReferenceResampler)
	{
		ReferenceResampler->Shutdown(Rhi);
	}
	if (Scene)
	{
		Scene->Shutdown();
	}
	// The UI renderer, when CImGuiLayer::ShutDown did not release it (ShutdownUi): its textures and buffers through the
	// fence-keyed queue, without one ImGui call, as ImGui's context may be gone by now (brief 6.1 step 2).
	if (UiRenderer)
	{
		UiRenderer->Release();
		UiRenderer.reset();
	}
	FlushCommandQueue();
	// The profiler's timer queries go through the fence-keyed queue (N8), which CDevice::Shutdown retires.
	GpuProfiler.Shutdown(Rhi);
	// The counters' slot and buffers go through the fence-keyed queue (N8), which CDevice::Shutdown retires.
	RayCounters.Shutdown(Rhi);
	Pipelines.Shutdown();
	Rhi.Shutdown();
	// No nvrhi object may outlive nvrhi's device: the frame list goes once nvrhi has retired what its
	// submissions held. The live-object guard holds it to the backend's first sweep, before nvrhi's device.
	Backend->GetDevice()->runGarbageCollection();
	FrameList = nullptr;
	// The members go next, the backend last (it is declared first): after every object holding a GPU
	// resource and after the frame list, it releases the back buffers and nvrhi's device, ends the debug
	// layer's routing and releases the swap chain, the queue and the device.
}

void CRenderer::Resize (bool bNewFullscreenState)
{
	if (bResizing)
	{
		return;
	}
	bResizing = true;
	FlushCommandQueue();

	// Releases the back buffers and their framebuffers, then resizes, recreates or (no client area) drops the swap
	// chain, and wraps the buffers of a swap chain again, in Common (D3D12's PRESENT), each with a framebuffer.
	const bool bSizeChanged = Backend->ResizeSwapChain(bNewFullscreenState, DisplayRefreshRate);
	if (Backend->HasBackBuffers())
	{
		// Only views drawing into the swap chain changed size, and only if it really changed;
		// texture views keep their history. The window also resizes to the same size when it is
		// shown - on the first frame or a few frames later, depending on timing - and that must not
		// restart temporal histories on a frame that differs from run to run.
		if (bSizeChanged)
		{
			for (std::unique_ptr<CRenderView>& view : Views)
			{
				if (view->GetTarget() == EViewTarget::BackBuffer)
				{
					view->bForceReset = true;
				}
			}
		}
	}
	bResizing = false;
}

SDisplayOptions CRenderer::GetDisplayOptions () const
{
	return Backend->GetDisplayOptions();
}

void CRenderer::AttachAssets (assets::CAssetManager* Manager)
{
	using CEngineAccess = assets::CStreamableManager::CEngineAccess;
	if (Manager == Assets)
	{
		return;
	}
	if (assets::CAssetManager* const attachedAssets = Assets)
	{
		// Between frames (the contract): the flush below may not run while the frame list is open.
		frt_assert(!bCommandListRecording);
		assets::CStreamableManager* const attached = &attachedAssets->GetStreamableManager();
		CGpuTexturePool& textures = Scene->GetTextures();
		CGpuGeometryPool& geometry = Scene->GetGeometry();
		// M8 decision 16: the scene's claims go first (the pool keeps its resources), then the pools drain in their
		// registration order - textures, then geometry (M9a decision 24) - each dropping its queued writes with their
		// blocks, waiting for its issued batches (at most 10 s) and refusing Admit from here until it unregisters, since a
		// texture or mesh held elsewhere (a game's TAssetPtr) can still finalize during the pump below while no frame
		// records and no GPU tick runs.
		Scene->ReleaseAssetClaims();
		(void)textures.DrainForDetach(kAssetsDetachTimeoutSeconds);
		(void)geometry.DrainForDetach(kAssetsDetachTimeoutSeconds);
		// Nothing may still be reading into or ticking what the renderer is about to release. The outermost wait, outside
		// any frame, so a full pump each round: a Wait-scope pump publishes nothing (design §8.11), and a slot it finalized
		// would keep the manager from ever reporting idle.
		const uint64 waitStart = platform::ReadTimestamp();
		const bool bIdle = attached->PumpUntil(
			[attached] { return attached->IsIdle(); }, kAssetsDetachTimeoutSeconds, assets::EPumpScope::Frame);
		if (!bIdle)
		{
			// PumpUntil ends false for two reasons (decision 53): the timeout, which is decision 6's line, or a predicate
			// nothing can change any more, which it returns at once and has already logged as "wait cannot progress" with
			// DumpLoaded. Only a wait that lasted the timeout may say it did.
			const double waitedSeconds = platform::TimestampToSeconds(platform::ReadTimestamp() - waitStart);
			if (waitedSeconds + kAssetsDetachTimeoutSlackSeconds >= kAssetsDetachTimeoutSeconds)
			{
				log::Warning(log::Assets, "exit: not idle after {} s", kAssetsDetachTimeoutSeconds);
				FString loaded;
				attached->DumpLoaded(loaded);
				loaded.TrimEndInline();
				if (!loaded.IsEmpty())
				{
					log::Warning(log::Assets, "{}", loaded);
				}
			}
			else
			{
				log::Warning(log::Assets, "exit: not idle, the wait cannot progress ({:.3f} s)", waitedSeconds);
			}
		}
		// Decision 16, in order: the pool unregisters and is uninstalled (a texture loaded after this fails "no GPU pool",
		// and a texture's Unload does nothing), releases every resource through Destroy, the queue is flushed so no executed
		// list still waits on a DirectStorage fence, and only then the I/O backend lets go of the device, destroying its GPU
		// queues after their last batch reported.
		CEngineAccess access { *attached };
		access.UnregisterPool(textures);
		if (assets::GetInstalledTexturePool() == &textures)
		{
			assets::SetTexturePool(nullptr);
		}
		textures.ReleaseAll();
		// The GpuGeometry pool the same way, after the textures (M9a decision 24): a mesh loaded after this is CPU-only, and
		// every buffer and BLAS goes through Destroy or DeferRelease.
		access.UnregisterPool(geometry);
		if (assets::GetInstalledGeometryPool() == &geometry)
		{
			assets::SetGeometryPool(nullptr);
		}
		geometry.ReleaseAll();
		// The flush is unconditional (decision 16): a frame still recording here, which the contract rules out (asserted
		// above), is abandoned first - nothing of it executes - so that the flush can run and no executed list is left waiting
		// on a fence of the GPU queues AttachGpuDevice(nullptr) destroys.
		AbandonFrame();
		FlushCommandQueue();
		Scene->SetResidencyTick(nullptr);
		Scene->SetAssets(nullptr);
		access.AttachGpuDevice(nullptr);
		Assets = nullptr;
	}
	if (Manager)
	{
		Assets = Manager;
		assets::CStreamableManager* const streamable = &Manager->GetStreamableManager();
		void* const device = Backend->GetNativeDeviceForIo();
		CEngineAccess access { *streamable };
		access.AttachGpuDevice(device);
		if (device)
		{
			log::Info(log::Assets, "gpu device: attached");
		}
		// The GpuTextures pool (decision 5): registered with the manager, handed its dispatcher and GPU settings (decision
		// 35), and installed for the texture asset type; the scene claims through the manager from now on.
		CGpuTexturePool& textures = Scene->GetTextures();
		access.RegisterPool(textures);
		textures.Attach(access.GetIoDispatcher(), streamable->GetDesc().Gpu);
		assets::SetTexturePool(&textures);
		// The GpuGeometry pool (M9a decision 24), after the textures: registered (its TickGpu runs after theirs), handed the
		// dispatcher and the GPU settings (its budget ComputeGpuPoolBudgets' Geometry share), and installed for the mesh asset
		// type, whose Finalize admits each mesh's CPU streams from now on.
		CGpuGeometryPool& geometry = Scene->GetGeometry();
		access.RegisterPool(geometry);
		geometry.Attach(access.GetIoDispatcher(), streamable->GetDesc().Gpu);
		assets::SetGeometryPool(&geometry);
		Scene->SetAssets(Manager);
		// Through the same pointer the device went through (decision 40). The lambda is the renderer's, so it may make the
		// manager's engine access, which the scene may not.
		Scene->SetResidencyTick([streamable] (CRenderContext& Context)
		{
			CEngineAccess { *streamable }.TickGpu(Context);
		});
	}
}

void CRenderer::ReleaseAssetClaims ()
{
	if (Scene)
	{
		Scene->ReleaseAssetClaims();
	}
}

void CRenderer::AbandonFrame ()
{
	if (bCommandListRecording)
	{
		FrameList->close();
		bCommandListRecording = false;
	}
	// Nothing of the abandoned frame executes, so nothing waits for its I/O fences (asset-manager M8 decision 6).
	ExternalWaits.clear();
}

void CRenderer::FlushCommandQueue ()
{
	if (!Backend)
	{
		return;
	}
	// A flush while the frame's command list is open would retire - and free - resources that
	// list still references: the list is not part of the signal below.
	frt_assert(!bCommandListRecording);
	++FenceValue;
	Backend->Signal(FenceValue);
	Backend->WaitForValue(FenceValue);
	Rhi.ProcessDeferredReleases(Backend->GetCompletedValue());
	// What nvrhi's submitted lists held, retired once its own fence shows them done (Q11).
	Backend->GetDevice()->runGarbageCollection();
	// Releases deferred later this frame are retired by the frame's own signal (++FenceValue in
	// EndFrame), not by the value BeginFrame chose, which the signal above just consumed.
	Rhi.SetSubmissionFenceValue(FenceValue + 1u);
}

bool CRenderer::CanTrace () const
{
	return Rhi.GetCaps().CanTrace();
}

// Base or SER has a shader table: PrepareScene built one in a frame a view traced, and a failed rebuild keeps it.
bool CRenderer::IsRaytracingReady () const
{
	return CanTrace() && (Pipelines.IsReady(PathTracerBase) || Pipelines.IsReady(PathTracerSer));
}

bool CRenderer::IsTracing (const CRenderView& View) const
{
	return View.GetRenderMode() == ERenderMode::Raytracing && IsRaytracingReady();
}

bool CRenderer::IsReadyToRender () const
{
	return Backend->HasBackBuffers() && GetBackBufferWidth() > 0u && GetBackBufferHeight() > 0u;
}

void CRenderer::SetUpscalerKind (EUpscalerKind Kind)
{
	const std::unique_ptr<IUpscaler> probe = CreateUpscaler(Kind);
	if (probe && probe->IsAvailable())
	{
		Profile.Upscaler = Kind;
	}
}

void CRenderer::BeginFrame ()
{
	FrameSlot = (FrameSlot + 1u) % rhi::MaxFramesInFlight;
	Backend->WaitForValue(Frames[FrameSlot].FenceValue);
	const uint64 completed = Backend->GetCompletedValue();
	Rhi.ProcessDeferredReleases(completed);
	Backend->GetDevice()->runGarbageCollection();
	Capture->Poll(completed);
	// Everything recorded this frame is retired by the signal EndFrame() will issue.
	Rhi.BeginFrame(FenceValue + 1u);
}

void CRenderer::BeginRecording ()
{
	// The upload trim (Q13), while the list is closed. The old list and its upload pool go through the fence-keyed
	// queue, so the chunks its last frames copied from live until the GPU is done with those frames. The new list
	// uploads from fresh chunks, and a trim at every idle frame moved PathTraced's capture (kUploadTrimBytes, above).
	StreamingIdleFrames = Scene->IsStreamingIdle() ? (std::min)(StreamingIdleFrames + 1u, kUploadTrimIdleFrames) : 0u;
	if (StreamingIdleFrames >= kUploadTrimIdleFrames)
	{
		const uint64 uploadBytes = FrameList->getInternalMemoryUsage().uploadBytes;
		if (uploadBytes > kUploadTrimBytes)
		{
			Rhi.DeferRelease(FrameList.Get());
			FrameList = CreateFrameList(*Backend);
			log::Info("rhi", "upload pool replaced: {} MiB", uploadBytes / (1024ull * 1024ull));
		}
	}

	// nvrhi resets a pooled D3D12 list and allocator, which its fence (signalled before the frame fence
	// BeginFrame waited for) shows the GPU is done with, or creates a new pair; it records nothing. The
	// renderer records every barrier itself, so nvrhi adds none.
	FrameList->open();
	FrameList->setEnableAutomaticBarriers(false);
	Backend->OnCommandListOpened(*FrameList);
	bCommandListRecording = true;
	bBackBufferDrawn = false;

	// b0 starts every frame at zero (it was undefined at a list's start: every reader reads only what its pass sets),
	// and every volatile constant buffer is written before any state set can bind it: close() forgets the versions,
	// and a state set that finds none logs nvrhi's error and skips the binding (brief 2.7, R10). The writes record no
	// GPU command, so the counter clear below stays the frame's first GPU work.
	RootConstants = {};
	Rhi.GetBindings().WriteNeutralConstants(FrameList.Get());

	GpuProfiler.BeginFrame();
	RayCounters.BeginFrame();
	RayCounters.ClearForFrame(FrameList.Get());

	CurrentBackBuffer = Backend->GetCurrentBackBufferIndex();
	rhi::CBarrierBatch barriers;
	barriers.Transition(Backend->GetBackBuffer(CurrentBackBuffer), nvrhi::ResourceStates::RenderTarget);
	barriers.Flush(FrameList.Get());
}

CRenderView::CRenderView (const SRenderViewDesc& InDesc)
	: Desc(InDesc)
{}

CRenderView::~CRenderView () = default;

void CRenderView::RequestCapture (const std::filesystem::path& Path, bool bHdr)
{
	CaptureRequests.push_back({ Path, bHdr });
}

CRenderView* CRenderer::CreateView (const SRenderViewDesc& Desc)
{
	// Pass instances are cheap to create: CPipelineLibrary hands every instance after the first
	// the already compiled programs, and the path tracer's ray-tracing pipelines are shared.
	std::unique_ptr<CRenderView> view(new CRenderView(Desc));
	view->PathTracer = std::make_unique<CPathTracer>();
	view->PathTracer->Initialize(Rhi, Pipelines);
	view->Denoiser = std::make_unique<CDenoiser>();
	view->Denoiser->Initialize(Rhi, Pipelines);
	view->Upscaler = CreateUpscaler(Profile.Upscaler);
	if (!view->Upscaler)
	{
		view->Upscaler = CreateUpscaler(EUpscalerKind::Temporal);
	}
	view->Upscaler->Initialize(Rhi, Pipelines);
	view->PostProcess = std::make_unique<CPostProcess>();
	view->PostProcess->Initialize(Rhi, Pipelines);
	view->RasterPreview = std::make_unique<CRasterPreview>();
	view->RasterPreview->Initialize(Rhi, Backend->GetLiveObjects(), Pipelines);
	view->SeenHistoryEpoch = HistoryEpoch;
	Views.push_back(std::move(view));
	return Views.back().get();
}

void CRenderer::ShutdownView (CRenderView& View)
{
	// Every pass releases through the RHI's deferred queue: nothing in flight is freed early.
	View.RasterPreview->Shutdown();
	View.PostProcess->Shutdown(Rhi);
	View.Upscaler->Shutdown(Rhi);
	View.Denoiser->Shutdown(Rhi);
	View.PathTracer->Shutdown();
	if (View.DisplayColor.IsValid())
	{
		Rhi.Destroy(View.DisplayColor);
	}
	Rhi.DeferRelease(View.OutputFramebuffer.Get());
	View.OutputFramebuffer = nullptr;
	if (View.Output.IsValid())
	{
		Rhi.Destroy(View.Output);
	}
	View.TextureId = 0u;
}

void CRenderer::DestroyView (CRenderView* View)
{
	if (!View)
	{
		return;
	}
	frt_assert(!bCommandListRecording);
	const auto it = std::find_if(
		Views.begin(), Views.end(), [View] (const std::unique_ptr<CRenderView>& v) { return v.get() == View; });
	frt_assert(it != Views.end());
	if (it != Views.end())
	{
		ShutdownView(**it);
		Views.erase(it);
		if (CountersView == View)
		{
			CountersView = nullptr;
		}
	}
}

void CRenderer::SetViewSize (CRenderView& View, uint32 Width, uint32 Height)
{
	frt_assert(View.GetTarget() == EViewTarget::Texture);
	Width = (std::max)(Width, 1u);
	Height = (std::max)(Height, 1u);
	if (View.Output.IsValid() && View.Output.Width == Width && View.Output.Height == Height)
	{
		return;
	}
	// The old texture may still be sampled by frames in flight - and by this frame's UI, if the
	// id was handed out before the resize. Destroy is deferred to this frame's fence (BeginFrame
	// ran before the UI), so neither the resource nor its descriptor slot is reused too early; so is
	// the framebuffer over it, which a frame in flight may have drawn through.
	Rhi.DeferRelease(View.OutputFramebuffer.Get());
	View.OutputFramebuffer = nullptr;
	if (View.Output.IsValid())
	{
		Rhi.Destroy(View.Output);
	}
	View.Output = Rhi.CreateTexture(MakeViewOutputDesc(Width, Height));
	// The final pass draws into it through a framebuffer of its own: nvrhi makes the RTV (d3d12-graphics.cpp:218-269).
	View.OutputFramebuffer =
		Backend->GetDevice()->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(View.Output.Texture));
	if (!View.OutputFramebuffer)
	{
		throw std::runtime_error("nvrhi: a view's output framebuffer could not be created");
	}
	Backend->GetLiveObjects().Add(View.OutputFramebuffer.Get(), "framebuffer", "ViewOutput");
	// The UI draws a texture by its ImGui id, its bindless slot + 1 (ui::CImGuiRenderer::ToTextureId), so that ImGui's
	// invalid id 0 names no view.
	View.TextureId = ui::CImGuiRenderer::ToTextureId(View.Output.Srv);
}

nvrhi::TextureDesc CRenderer::MakeViewOutputDesc (uint32 Width, uint32 Height)
{
	// A 2D texture of one mip, typed, so its SRV and the final pass's RTV are RGBA8_UNORM; the UI samples it as it is.
	nvrhi::TextureDesc desc;
	desc.setWidth(Width)
		.setHeight(Height)
		.setFormat(nvrhi::Format::RGBA8_UNORM)
		.setIsRenderTarget(true)
		.setInitialState(kViewOutputIdleState)
		.setKeepInitialState(false)
		.setDebugName("ViewOutput");
	desc.isShaderResource = true;
	return desc;
}

void CRenderer::UpdateResolution (CRenderView& View)
{
	uint32 displayW = GetBackBufferWidth();
	uint32 displayH = GetBackBufferHeight();
	if (View.GetTarget() == EViewTarget::Texture)
	{
		displayW = View.Output.Width;
		displayH = View.Output.Height;
	}
	const bool bReference =
		Profile.Frame.Mode == EPathTracingMode::Reference && View.GetRenderMode() == ERenderMode::Raytracing;
	const float scale = bReference ? 1.0f : std::clamp(Profile.Frame.RenderScale, 0.25f, 1.0f);
	const uint32 renderW = (std::max)(1u, static_cast<uint32>(std::lround(displayW * scale)));
	const uint32 renderH = (std::max)(1u, static_cast<uint32>(std::lround(displayH * scale)));
	if (renderW == View.RenderWidth && renderH == View.RenderHeight && View.DisplayColor.IsValid()
		&& View.DisplayColor.Width == displayW && View.DisplayColor.Height == displayH)
	{
		return;
	}
	View.RenderWidth = renderW;
	View.RenderHeight = renderH;
	View.DisplayWidth = displayW;
	View.DisplayHeight = displayH;

	View.PathTracer->Resize(View.RenderWidth, View.RenderHeight);
	View.RasterPreview->Resize(View.RenderWidth, View.RenderHeight);
	View.Denoiser->Resize(Rhi, View.RenderWidth, View.RenderHeight);
	View.Upscaler->Resize(Rhi, View.RenderWidth, View.RenderHeight, View.DisplayWidth, View.DisplayHeight);
	ReferenceResampler->Resize(Rhi, View.RenderWidth, View.RenderHeight, View.DisplayWidth, View.DisplayHeight);
	View.PostProcess->Resize(Rhi, View.DisplayWidth, View.DisplayHeight);

	if (View.DisplayColor.IsValid())
	{
		Rhi.Destroy(View.DisplayColor);
	}
	// The upscaler's output and the final pass's input: RGBA16_FLOAT with a UAV and an SRV slot, created in
	// UnorderedAccess, where its first request starts.
	nvrhi::TextureDesc desc;
	desc.setWidth(View.DisplayWidth)
		.setHeight(View.DisplayHeight)
		.setFormat(nvrhi::Format::RGBA16_FLOAT)
		.setIsUAV(true)
		.setInitialState(nvrhi::ResourceStates::UnorderedAccess)
		.setKeepInitialState(false)
		.setDebugName("DisplayColor");
	desc.isShaderResource = true;
	View.DisplayColor = Rhi.CreateTexture(desc);
	View.bForceReset = true;
}

void CRenderer::BuildFrameConstants (
	CRenderView& View,
	const SCameraView& CameraView,
	gpu::SFrameConstants& Out,
	bool bSceneValid) const
{
	using namespace DirectX;
	Out = {};

	const XMVECTOR position = XMLoadFloat3(&CameraView.Position);
	XMVECTOR forward = XMVector3Normalize(XMLoadFloat3(&CameraView.Forward));
	const XMVECTOR up = XMLoadFloat3(&CameraView.Up);
	const XMMATRIX view = XMMatrixLookToLH(position, forward, up);

	const uint32 DisplayWidth = View.DisplayWidth;
	const uint32 DisplayHeight = View.DisplayHeight;
	const uint32 RenderWidth = View.RenderWidth;
	const uint32 RenderHeight = View.RenderHeight;
	const float aspect = static_cast<float>(DisplayWidth) / static_cast<float>((std::max)(DisplayHeight, 1u));
	const float fov = std::clamp(CameraView.FieldOfViewY, 0.1f, 3.0f);
	const float nearZ = (std::max)(CameraView.NearZ, 1e-4f);
	const XMMATRIX projNoJitter = MakeReversedInfinitePerspective(fov, aspect, nearZ);

	float jitterX = 0.0f;
	float jitterY = 0.0f;
	const bool bReference =
		View.GetRenderMode() == ERenderMode::Raytracing && Profile.Frame.Mode == EPathTracingMode::Reference;
	if (!bReference && View.Upscaler && View.Upscaler->GetKind() != EUpscalerKind::None)
	{
		View.Upscaler->GetJitter(FrameNumber, RenderWidth, DisplayWidth, jitterX, jitterY);
	}
	XMMATRIX proj = projNoJitter;
	// Pixel k must sample the unjittered image at k + 0.5 + Jitter (the convention of the path
	// tracer's primary rays, the denoiser and the TAA). Offsetting NDC by +2J/size moves the
	// projected image by +J pixels, so pixel k would see k + 0.5 - J: hence the minus (x) / plus
	// (y, NDC up) here. With the opposite sign every raster frame was misregistered by 2 J render
	// pixels in the TAA (up to 2 display px per frame at RenderScale 0.5: combed, stair-stepped
	// edges) and depth edges failed its reprojection test.
	proj.r[2] =
		XMVectorAdd(proj.r[2], XMVectorSet(-2.0f * jitterX / RenderWidth, 2.0f * jitterY / RenderHeight, 0.0f, 0.0f));

	const XMMATRIX viewProj = XMMatrixMultiply(view, proj);
	const XMMATRIX viewProjNoJitter = XMMatrixMultiply(view, projNoJitter);

	XMStoreFloat4x4(&Out.View, view);
	XMStoreFloat4x4(&Out.InvView, XMMatrixInverse(nullptr, view));
	XMStoreFloat4x4(&Out.Proj, proj);
	XMStoreFloat4x4(&Out.InvViewProjNoJitter, XMMatrixInverse(nullptr, viewProjNoJitter));
	XMStoreFloat4x4(&Out.ViewProj, viewProj);
	XMStoreFloat4x4(&Out.InvViewProj, XMMatrixInverse(nullptr, viewProj));
	XMStoreFloat4x4(&Out.ViewProjNoJitter, viewProjNoJitter);
	if (View.bHasPrevFrame)
	{
		Out.PrevViewProjNoJitter = View.PrevViewProjNoJitter;
		Out.PrevCameraPosition = View.PrevCameraPosition;
		Out.PrevJitter = { View.PrevJitter[0], View.PrevJitter[1] };
	}
	else
	{
		Out.PrevViewProjNoJitter = Out.ViewProjNoJitter;
		Out.PrevCameraPosition = CameraView.Position;
		Out.PrevJitter = { jitterX, jitterY };
	}

	Out.CameraPosition = CameraView.Position;
	XMStoreFloat3(&Out.CameraForward, forward);
	Out.NearZ = nearZ;
	Out.FarZ = 1e6f;
	Out.TanHalfFovY = std::tan(0.5f * fov);
	Out.RenderSize = { static_cast<float>(RenderWidth), static_cast<float>(RenderHeight) };
	Out.InvRenderSize = { 1.0f / RenderWidth, 1.0f / RenderHeight };
	Out.DisplaySize = { static_cast<float>(DisplayWidth), static_cast<float>(DisplayHeight) };
	Out.InvDisplaySize = { 1.0f / DisplayWidth, 1.0f / DisplayHeight };
	Out.Jitter = { jitterX, jitterY };
	Out.AspectRatio = aspect;
	Out.PixelSpreadAngle = std::atan(2.0f * Out.TanHalfFovY / static_cast<float>(RenderHeight));
	Out.FrameIndex = static_cast<uint32>(FrameNumber);
	Out.AccumulationIndex = View.AccumulationFrames;
	Out.PreExposure = 1.0f;
	Out.Flags = 0u;
	if (bReference)
	{
		Out.Flags |= gpu::FrameFlag_ReferenceMode;
	}
	if (View.bHasPrevFrame)
	{
		Out.Flags |= gpu::FrameFlag_HistoryValid;
	}
	if (Profile.Frame.bCollectRayCounters && (!CountersView || CountersView == &View))
	{
		Out.Flags |= gpu::FrameFlag_CountersEnabled;
		Out.RayCounterBuffer = RayCounters.GetUav();
	}
	else
	{
		Out.RayCounterBuffer = FRT_INVALID_INDEX;
	}
	Out.BlueNoiseTexture = FRT_INVALID_INDEX;
	Out.InstanceBuffer = Out.GeometryBuffer = Out.MaterialBuffer = Out.LightBuffer = FRT_INVALID_INDEX;
	Out.EmissiveTriangleBuffer = Out.LightAliasTable = Out.SkyEnvironmentMap = Out.SkyLuminancePyramid =
		FRT_INVALID_INDEX;
	Out.PortalBuffer = Out.EnergyCompensationLut = FRT_INVALID_INDEX;
	Out.SunLightIndex = Out.SkyLightIndex = FRT_INVALID_INDEX;
	if (bSceneValid)
	{
		Scene->FillFrameConstants(Out);
	}
}

uint64 CRenderer::ComputeAccumulationHash (const CRenderView& View) const
{
	uint64 hash = 1469598103934665603ull;
	hash = HashBytes(hash, &View.FrameConstants.View, sizeof(View.FrameConstants.View));
	hash = HashBytes(hash, &View.FrameConstants.ViewProjNoJitter, sizeof(View.FrameConstants.ViewProjNoJitter));
	hash = HashBytes(hash, &View.RenderWidth, sizeof(View.RenderWidth));
	hash = HashBytes(hash, &View.RenderHeight, sizeof(View.RenderHeight));
	hash = HashBytes(hash, &View.PathTracer->Settings, sizeof(SPathTracerSettings));
	hash = HashBytes(hash, &Profile.Frame.Mode, sizeof(Profile.Frame.Mode));
	return hash;
}

void CRenderer::ApplyProfile (CRenderView& View)
{
	if (View.Upscaler->GetKind() != Profile.Upscaler)
	{
		std::unique_ptr<IUpscaler> next = CreateUpscaler(Profile.Upscaler);
		if (next && next->IsAvailable())
		{
			// Shutdown only defers releases, so this needs no GPU flush.
			View.Upscaler->Shutdown(Rhi);
			View.Upscaler = std::move(next);
			View.Upscaler->Initialize(Rhi, Pipelines);
			View.RenderWidth = 0u;   // force a resize
			View.bForceReset = true;
		}
	}
	View.PathTracer->Settings = Profile.PathTracer;
	View.PathTracer->RadianceCache.Settings = Profile.RadianceCache;
	View.Denoiser->Settings = Profile.Denoiser;
	View.Upscaler->ApplyProfile(Profile);
	View.PostProcess->Settings = Profile.Post;
}

void CRenderer::PrepareScene ()
{
	frt_assert(bCommandListRecording);
	// The programs the file watcher reported changed (dev builds), built again before the scene and
	// the views use them. A material's reload is the asset pipeline's (asset-manager M7 decision 23):
	// a reload swaps in a new payload, which the GPU scene sees by its slot's ContentVersion (below; M9a decision 33).
	if (Pipelines.RebuildChangedPrograms())
	{
		ResetAccumulation();
	}

	// Scene passes read no camera data: neutral frame constants only give b1 a valid buffer (the struct
	// CGlobalBindings::WriteNeutralConstants writes after open() too).
	const gpu::SFrameConstants sceneConstants = rhi::CGlobalBindings::MakeNeutralFrameConstants();
	CRenderContext context;
	context.Device = &Rhi;
	context.Pipelines = &Pipelines;
	context.CommandList = FrameList.Get();
	context.RootConstants = &RootConstants;
	context.ExternalWaits = &ExternalWaits;
	context.FrameNumber = FrameNumber;
	context.SetFrameConstants(sceneConstants);
	// The TLAS the last Update built, or Tlas[0], created and never built, before the first (brief Q5): t0 of the scene
	// dispatches' sets, which none of them reads. Update's TLAS build advances to the other one first, so a doubling
	// there never replaces this one.
	context.SceneTlas = Scene->GetTlas();
	{
		FRT_GPU_SCOPE(FrameList.Get(), "Scene_Update");
		if (Scene->Update(context))
		{
			++SceneEpoch;
		}
		// A material the scene already drew was reloaded (its ContentVersion moved, M7 decision 23): every view's histories restart,
		// as for a rebuilt program, before any view renders this frame.
		if (Scene->HasMaterialVersionChanged())
		{
			ResetAccumulation();
		}
	}

	// Before any view traces: the path tracer's ray-tracing pipelines and their shader tables, Base, then SER where the
	// device has it, built in the first frame a view traces and again after a hot reload of their library
	// (CPipelineLibrary::GetShaderTable). Building records nothing on the frame list.
	const bool bAnyTracing = std::any_of(
		Views.begin(), Views.end(),
		[] (const std::unique_ptr<CRenderView>& v) { return v->GetRenderMode() == ERenderMode::Raytracing; });
	if (CanTrace() && bAnyTracing)
	{
		Pipelines.GetShaderTable(PathTracerBase);
		if (PathTracerSer != rhi::InvalidPipelineHandle)
		{
			Pipelines.GetShaderTable(PathTracerSer);
		}
	}
}

void CRenderer::RenderView (CRenderView& View, const SCameraView& Camera)
{
	frt_assert(bCommandListRecording);
	if (View.GetTarget() == EViewTarget::Texture && !View.Output.IsValid())
	{
		return;   // no size yet (SetViewSize)
	}
	ApplyProfile(View);
	UpdateResolution(View);

	// A view skipped for a frame, or one created since the last reset, starts over: its
	// histories describe a camera and a scene that are no longer current.
	if (View.LastRenderedFrame != ~0ull && View.LastRenderedFrame + 1u != FrameNumber)
	{
		View.bHasPrevFrame = false;
	}
	if (View.SeenHistoryEpoch != HistoryEpoch)
	{
		View.bForceReset = true;
		View.SeenHistoryEpoch = HistoryEpoch;
	}
	// Compared per view, not taken from this frame alone: a view that was not rendered on the
	// frame the scene changed must still see the change when it comes back.
	const bool bSceneChanged = View.SeenSceneEpoch != SceneEpoch;
	View.SeenSceneEpoch = SceneEpoch;

	GpuProfiler.SetView(View.GetName());

	CRenderContext context;
	context.Device = &Rhi;
	context.Pipelines = &Pipelines;
	context.CommandList = FrameList.Get();
	context.RootConstants = &RootConstants;
	context.ExternalWaits = &ExternalWaits;
	context.FrameNumber = FrameNumber;

	// Progressive accumulation bookkeeping (reference mode).
	{
		BuildFrameConstants(View, Camera, View.FrameConstants, true);
		const uint64 hash = ComputeAccumulationHash(View);
		const bool bModeChanged = View.PrevMode != Profile.Frame.Mode || View.PrevRenderMode != View.GetRenderMode();
		if (hash != View.AccumulationHash || bSceneChanged || View.bForceReset || bModeChanged)
		{
			View.AccumulationHash = hash;
			View.AccumulationFrames = 0u;
		}
		else
		{
			++View.AccumulationFrames;
		}
		View.FrameConstants.AccumulationIndex = View.AccumulationFrames;
		View.AccumulatedSamples =
			(View.AccumulationFrames + 1u) * (std::max)(View.PathTracer->Settings.SamplesPerPixel, 1u);
	}
	context.SetFrameConstants(View.FrameConstants);
	// t0: the TLAS this frame's PrepareScene built and returned home, bound by the view's compute sets, which ray tracing
	// binds too, and by its graphics sets, each as a table descriptor at its data buffer's address
	// (d3d12-raytracing.cpp:477-484).
	context.SceneTlas = Scene->GetTlas();

	const bool bResetHistory = View.bForceReset || !View.bHasPrevFrame || View.PrevMode != Profile.Frame.Mode
		|| View.PrevRenderMode != View.GetRenderMode();
	if (IsTracing(View))
	{
		RecordRaytracing(View, context, bResetHistory);
	}
	else
	{
		RecordRaster(View, context, bResetHistory);
	}

	View.PrevViewProjNoJitter = View.FrameConstants.ViewProjNoJitter;
	View.PrevCameraPosition = View.FrameConstants.CameraPosition;
	View.PrevJitter[0] = View.FrameConstants.Jitter.x;
	View.PrevJitter[1] = View.FrameConstants.Jitter.y;
	View.bHasPrevFrame = true;
	View.bForceReset = false;
	View.PrevMode = Profile.Frame.Mode;
	View.PrevRenderMode = View.GetRenderMode();
	View.LastRenderedFrame = FrameNumber;

	GpuProfiler.SetView({});
}

void CRenderer::RecordRaytracing (CRenderView& View, CRenderContext& Context, bool bResetHistory)
{
	const bool bReference = Profile.Frame.Mode == EPathTracingMode::Reference;
	SPathTracerTargets& targets = View.PathTracer->GetTargets();

	// A model that was an inactive TLAS instance - drawn in raster with no BLAS while its record waited in the GpuGeometry
	// pool's queue (or failed) - has its BLAS in this frame's TLAS (asset-manager M9b decision 43 item 6; set by this frame's
	// PrepareScene, so a view not rendered this frame starts over anyway when it comes back): the model had no surface in the
	// path-traced scene meanwhile, so the real-time histories gathered light that went through it - the denoiser's, the
	// temporal upscaler's and the world-space radiance cache's, which no history reset clears. They restart here, in
	// path-traced frames only: raster reads no acceleration structure (decision 17), so RecordRaster and post, auto exposure
	// included, keep bResetHistory. Never at the default count, which defers no build on the templates.
	// The denoiser's and the upscaler's histories start over. The radiance cache keeps its cells and restarts their
	// running means instead: this frame's resolve blends with a one-frame window, so a cell sampled this frame keeps only
	// this frame's samples. Its weight drops to their count, so, like a new cell, it answers no query (RcReadEntry) until
	// its weight is back at MinSampleWeight. That gate keeps the cell silent until later frames' samples outweigh the
	// landing frame's, and the restart depends on it: with it at 4 instead of the default 8, K2G's runs brought a bright
	// wall back at the paused Demo view's frame 10 (one block at 19.7 times the reference, against 6.1 at 8). The restart
	// is partial: this frame's samples can carry stale light through update paths that end on a warm cell (feedback reads
	// the cache before the resolve), and a cell no update path reaches this frame keeps its light at full weight and goes
	// on answering; once a path reaches it, that light fades over the usual AccumulationFrames window. Clearing the cache
	// drops all of it, but in decision 43's early-motion run a cache cleared in any frame from the second on, with or
	// without a landing, left the darkest block of Demo's tapestry about 3% darker at frame 64, outside the run's noise
	// band (M9b K2G's result). Models that land in consecutive Updates (one an Update at BlasBuildsPerFrame=1) restart all
	// three in each of them, so the path-traced image stays noisier and darker until the last one has landed: after Demo's
	// eight, in frames 2-9, frame 10's mean is 0.88 of the parent's and frame 18's 0.94. That is a known limit of a small
	// count. The restarts are not coalesced into one: histories kept through the run would keep, until its end, the light
	// that went through the models landed so far.
	const bool bBlasLanded = Scene->HasDeferredBlasLanded();
	const bool bResetTracedHistory = bResetHistory || bBlasLanded;
	SRadianceCacheSettings& cacheSettings = View.PathTracer->RadianceCache.Settings;
	const uint32 cacheAccumulationFrames = cacheSettings.AccumulationFrames;
	if (bBlasLanded)
	{
		cacheSettings.AccumulationFrames = 1u;
	}

	const bool bTargetReached = bReference && Profile.Frame.ReferenceSampleTarget > 0u && View.AccumulationFrames > 0u
		&& View.AccumulatedSamples > Profile.Frame.ReferenceSampleTarget;
	if (!bTargetReached)
	{
		View.PathTracer->Dispatch(Context, bReference, bReference);
	}
	else if (View.AccumulationFrames > 0u)
	{
		--View.AccumulationFrames;   // hold the counter at the target
	}
	cacheSettings.AccumulationFrames = cacheAccumulationFrames;
	DumpTargets(
		*Capture, Context, View,
		{
			{ "PathTracer.Diffuse", &targets.Diffuse },
			{ "PathTracer.Specular", &targets.Specular },
			{ "PathTracer.NormalRoughness", &targets.NormalRoughness },
			{ "PathTracer.ViewZ", &targets.ViewZ },
			{ "PathTracer.MotionVectors", &targets.MotionVectors },
			{ "PathTracer.DiffuseAlbedo", &targets.DiffuseAlbedo },
			{ "PathTracer.SpecularAlbedo", &targets.SpecularAlbedo },
			{ "PathTracer.Emission", &targets.Emission },
			{ "PathTracer.Composite", &targets.Composite },
			{ "PathTracer.Accumulation", &targets.Accumulation },
			{ "PathTracer.Debug", &targets.Debug }
		});

	rhi::SGpuTexture* hdr = &targets.Composite;
	if (bReference)
	{
		hdr = &targets.Accumulation;
	}
	else
	{
		if (Profile.Frame.bDenoiser && View.Denoiser->Settings.bEnabled)
		{
			SDenoiserInputs inputs;
			inputs.Diffuse = &targets.Diffuse;
			inputs.Specular = &targets.Specular;
			inputs.NormalRoughness = &targets.NormalRoughness;
			inputs.ViewZ = &targets.ViewZ;
			inputs.MotionVectors = &targets.MotionVectors;
			inputs.bResetHistory = bResetTracedHistory;
			View.Denoiser->Execute(Context, inputs);
			DumpTargets(
				*Capture, Context, View,
				{
					{ "Denoiser.DiffOutput", &View.Denoiser->GetDiffuseOutput() },
					{ "Denoiser.SpecOutput", &View.Denoiser->GetSpecularOutput() },
					{ "Denoiser.HistoryLength", View.Denoiser->GetHistoryLengthTexture() }
				});
			View.PathTracer->Remodulate(
				Context, View.Denoiser->GetDiffuseOutput(), View.Denoiser->GetSpecularOutput(), targets.Composite);
		}
		else
		{
			View.PathTracer->Remodulate(Context, targets.Diffuse, targets.Specular, targets.Composite);
		}
		DumpTargets(*Capture, Context, View, { { "Remodulate.Composite", &targets.Composite } });
	}

	SUpscalerInputs up;
	up.Color = hdr;
	up.ViewZ = &targets.ViewZ;
	up.MotionVectors = &targets.MotionVectors;
	up.JitterX = View.FrameConstants.Jitter.x;
	up.JitterY = View.FrameConstants.Jitter.y;
	up.bResetHistory = bResetTracedHistory;
	up.Exposure = View.PostProcess->GetLastExposure();
	up.bIeeeStrict = true;
	if (bReference)
	{
		// The accumulation is already anti-aliased and converged: resample only.
		ReferenceResampler->Execute(Context, up, View.DisplayColor);
	}
	else
	{
		View.Upscaler->Execute(Context, up, View.DisplayColor);
	}
	DumpTargets(*Capture, Context, View, { { "Upscaler.DisplayColor", &View.DisplayColor } });
	View.LastHdrForCapture = bReference ? &targets.Accumulation : &View.DisplayColor;

	rhi::SGpuTexture* debug = View.PathTracer->Settings.DebugMode != gpu::PathDebug_None ? &targets.Debug : nullptr;
	if (debug)
	{
		View.LastHdrForCapture = debug;   // HDR captures of a debug view hold the raw linear values
	}
	RecordPost(View, Context, debug, bResetHistory);
}

void CRenderer::RecordRaster (CRenderView& View, CRenderContext& Context, bool bResetHistory)
{
	const float mipBias = View.Upscaler ? View.Upscaler->GetMipBias(View.RenderWidth, View.DisplayWidth) : 0.0f;
	View.RasterPreview->Execute(Context, *Scene, mipBias);
	DumpTargets(
		*Capture, Context, View,
		{
			{ "Raster.Color", &View.RasterPreview->GetColor() },
			{ "Raster.Motion", &View.RasterPreview->GetMotionVectors() },
			{ "Raster.ViewZ", &View.RasterPreview->GetViewZ() },
			{ "Raster.AO", &View.RasterPreview->GetAmbientOcclusion() }
		});

	SUpscalerInputs up;
	up.Color = &View.RasterPreview->GetColor();
	up.ViewZ = &View.RasterPreview->GetViewZ();
	up.MotionVectors = &View.RasterPreview->GetMotionVectors();
	up.JitterX = View.FrameConstants.Jitter.x;
	up.JitterY = View.FrameConstants.Jitter.y;
	up.bResetHistory = bResetHistory;
	up.Exposure = View.PostProcess->GetLastExposure();
	View.Upscaler->Execute(Context, up, View.DisplayColor);
	DumpTargets(*Capture, Context, View, { { "Upscaler.DisplayColor", &View.DisplayColor } });
	View.LastHdrForCapture = &View.DisplayColor;
	RecordPost(View, Context, nullptr, bResetHistory);
}

void CRenderer::RecordPost (CRenderView& View, CRenderContext& Context, rhi::SGpuTexture* Debug, bool bResetExposure)
{
	const bool bBackBuffer = View.GetTarget() == EViewTarget::BackBuffer;
	rhi::SGpuTexture& target = bBackBuffer ? Backend->GetBackBuffer(CurrentBackBuffer) : View.Output;
	// The current back buffer's framebuffer, never another one's, which DXGI may be presenting; or the view's own.
	nvrhi::IFramebuffer* framebuffer =
		bBackBuffer ? Backend->GetBackBufferFramebuffer(CurrentBackBuffer) : View.OutputFramebuffer.Get();
	if (!bBackBuffer)
	{
		// The back buffer is already a render target (BeginRecording); the view's texture is
		// shader-readable between frames, for the UI.
		Context.Barriers.Transition(View.Output, nvrhi::ResourceStates::RenderTarget);
		Context.FlushBarriers();
	}

	SPostProcessInputs post;
	post.HdrColor = &View.DisplayColor;
	post.OutputFramebuffer = framebuffer;
	post.OutputTexture = target.Texture.Get();
	post.OutputFormat = nvrhi::Format::RGBA8_UNORM;
	post.OutputWidth = View.DisplayWidth;
	post.OutputHeight = View.DisplayHeight;
	post.bResetExposure = bResetExposure && View.AccumulationFrames == 0u && !View.bHasPrevFrame;
	post.DebugTexture = Debug;
	post.bDebugIsLinear = true;
	View.PostProcess->Execute(Context, post);
	// The view's output is the render target here, as the captures below copy it; each copy's round trip leaves it so.
	DumpTargets(*Capture, Context, View, { { "Post.ViewOutput", &target } });

	// Captures see exactly what the view shows, without the UI.
	if (!View.CaptureRequests.empty())
	{
		for (const CRenderView::SCaptureRequest& request : View.CaptureRequests)
		{
			std::filesystem::path png = request.Path;
			png.replace_extension(".png");
			Capture->Record(Context.CommandList, Context.Barriers, target, png);
			if (request.bHdr && View.LastHdrForCapture)
			{
				std::filesystem::path pfm = request.Path;
				pfm.replace_extension(".pfm");
				Capture->Record(Context.CommandList, Context.Barriers, *View.LastHdrForCapture, pfm);
			}
		}
		View.CaptureRequests.clear();
	}

	if (bBackBuffer)
	{
		bBackBufferDrawn = true;
	}
	else
	{
		Context.Barriers.Transition(View.Output, kViewOutputIdleState);
		Context.FlushBarriers();
	}
}

void CRenderer::BeginUiPass ()
{
	rhi::SGpuTexture& backBuffer = Backend->GetBackBuffer(CurrentBackBuffer);
	if (!bBackBufferDrawn)
	{
		// Nothing was rendered behind the UI (editor: every view is a texture). nvrhi clears a render target through
		// its RTV (d3d12-texture.cpp:1096-1113) and, with automatic barriers off, requests nothing: the back buffer is a
		// render target since BeginRecording. A swap chain's buffer has no optimized clear value to differ from.
		FrameList->clearTextureFloat(backBuffer.Texture, nvrhi::AllSubresources, nvrhi::Color(0.0f, 0.0f, 0.0f, 1.0f));
	}
	// The UI draws after this, through RenderUi, as its draw data exists only after ImGui::Render() inside
	// CImGuiLayer::Render (brief N15), with nvrhi's state sets into the back buffer's framebuffer: nothing is bound
	// here.
}

void CRenderer::InitUi ()
{
	frt_assert(!UiRenderer);
	UiRenderer = std::make_unique<ui::CImGuiRenderer>();
	// The back buffers' format (the backend's wraps), as RecordPost names the final pass's.
	UiRenderer->Init(Rhi, Pipelines, nvrhi::Format::RGBA8_UNORM);
}

void CRenderer::RenderUi (ImDrawData& DrawData)
{
	frt_assert(bCommandListRecording);
	if (!UiRenderer)
	{
		return;
	}
	// The renderer keeps no context for the frame, so the UI gets one as each view does (RenderView): the frame list,
	// its b0 shadows, and the scene's TLAS for t0 of the global graphics set, which GetGlobalSet requires; it is the
	// TLAS the views of this frame bound, so their set serves the UI too. PrepareScene has run (b1 and both b2 were
	// written after open()), so a frame without views (the project manager's) draws the same way.
	CRenderContext context;
	context.Device = &Rhi;
	context.Pipelines = &Pipelines;
	context.CommandList = FrameList.Get();
	context.RootConstants = &RootConstants;
	context.ExternalWaits = &ExternalWaits;
	context.FrameNumber = FrameNumber;
	context.SceneTlas = Scene->GetTlas();
	// The current back buffer's framebuffer, never one kept from an earlier frame: a resize releases them (N8).
	UiRenderer->Render(context, Backend->GetBackBufferFramebuffer(CurrentBackBuffer), DrawData);
}

void CRenderer::ShutdownUi ()
{
	if (!UiRenderer)
	{
		return;
	}
	// The engine has flushed (FlushCommandQueue set the releases' fence to FenceValue + 1): the destructor's flush
	// signals and retires it, CPipelineLibrary::Shutdown defers the program, and CDevice::Shutdown retires the rest.
	UiRenderer->Shutdown();
	UiRenderer.reset();
}

void CRenderer::EndFrame ()
{
	rhi::SGpuTexture& backBuffer = Backend->GetBackBuffer(CurrentBackBuffer);
	// Each after-UI capture's round trip flushes the batch on its own, so the transition to Present below is a flush of
	// its own as well: in one flush, the back buffer's two barriers would share a ResourceBarrier call, which the debug
	// layer warns about (WARNING #1008).
	rhi::CBarrierBatch barriers;
	for (const std::filesystem::path& path : BackBufferCaptures)
	{
		std::filesystem::path png = path;
		png.replace_extension(".png");
		Capture->Record(FrameList.Get(), barriers, backBuffer, png);
	}
	BackBufferCaptures.clear();

	// D3D12's PRESENT, which is COMMON, in nvrhi's terms: Common, never nvrhi's Present (another bit, which nvrhi
	// would emit as PRESENT all the same but which the engine state would hold in another value).
	barriers.Transition(backBuffer, nvrhi::ResourceStates::Common);
	barriers.Flush(FrameList.Get());

	// Records nothing: each scope's end resolved its pair of timestamps already. It checks that every scope was ended.
	GpuProfiler.EndFrame();
	RayCounters.ResolveFrame(FrameList.Get());

	// close() records no barrier before the D3D12 Close: every flush committed what it replayed into
	// nvrhi's tracker, and no resource the list tracked keeps an initial state for close() to restore
	// (keepInitialState is false on every one). executeCommandList submits the list, then signals nvrhi's
	// own fence on the queue, which tells it when the pooled list and allocator are free again.
	FrameList->close();
	bCommandListRecording = false;
	// The frame's external waits (asset-manager M8 decision 6): the direct queue waits for the I/O batches that wrote the
	// GPU resources this list reads, right before the list, so nothing earlier on the queue waits with it.
	for (const platform::SNativeFence& fence : ExternalWaits)
	{
		Backend->QueueWaitExternal(fence);
	}
	ExternalWaits.clear();
	Backend->GetDevice()->executeCommandList(FrameList.Get());

	// A removed device: DRED's report, then an exception (from the backend).
	Backend->Present(bVSyncEnabled);

	++FenceValue;
	Backend->Signal(FenceValue);
	Frames[FrameSlot].FenceValue = FenceValue;
	++FrameNumber;

	// Once, after the first frame: by then the views exist and their passes have created their
	// programs, so the line covers the whole start-up (verify reads it: a warm start compiles 0).
	if (!bShaderCacheReported)
	{
		bShaderCacheReported = true;
		const rhi::SShaderCacheCounters counters = ShaderCache.GetCounters();
		FString line = "cache: " + rhi::CShaderCache::FormatCounters(counters);
		if (!ShaderCache.IsCaching())
		{
			line << " (no cache: every program compiled)";
		}
		if (counters.VerifyCompiles > 0u)
		{
			line << FString::Format(
				", {} verified, {} differed (BUILD002)", counters.VerifyCompiles, counters.VerifyMismatches);
		}
		log::Info("shader", "{}", line);
	}
}


bool CRenderer::HasPendingCaptures () const
{
	for (const std::unique_ptr<CRenderView>& view : Views)
	{
		if (!view->CaptureRequests.empty())
		{
			return true;
		}
	}
	return !BackBufferCaptures.empty() || (Capture && Capture->HasPending());
}

void CRenderer::DrawRendererUi (CRenderView& Inspected)
{
	const rhi::SDeviceCaps& caps = Rhi.GetCaps();
	ImGui::Text(
		"SM %s  DXR %d.%d  SER %s", rhi::ShaderModelName(caps.HighestShaderModel), caps.RaytracingTier / 10,
		caps.RaytracingTier % 10,
		Inspected.PathTracer->IsSerActive()
			? (caps.bSerActuallyReorders ? "active" : "active (no-op on this GPU)")
			: "off");
	ImGui::Text(
		"%s: render %ux%u -> display %ux%u", Inspected.GetName().CStr(), Inspected.RenderWidth, Inspected.RenderHeight,
		Inspected.DisplayWidth, Inspected.DisplayHeight);

	int mode = static_cast<int>(Inspected.GetRenderMode() == ERenderMode::Raster ? 0 : 1);
	const char* renderModes[] = { "Raster preview", "Path tracing" };
	if (ImGui::Combo("Renderer", &mode, renderModes, 2))
	{
		Inspected.SetRenderMode(mode == 0 ? ERenderMode::Raster : ERenderMode::Raytracing);
	}

	int ptMode = static_cast<int>(Profile.Frame.Mode);
	const char* ptModes[] = { "Real time (denoised)", "Reference (progressive)" };
	if (ImGui::Combo("Path tracing mode", &ptMode, ptModes, 2))
	{
		Profile.Frame.Mode = static_cast<EPathTracingMode>(ptMode);
	}

	if (Profile.Frame.Mode == EPathTracingMode::Reference)
	{
		ImGui::Text("Accumulated: %u spp", Inspected.AccumulatedSamples);
		int target = static_cast<int>(Profile.Frame.ReferenceSampleTarget);
		if (ImGui::InputInt("Stop at spp (0 = never)", &target))
		{
			Profile.Frame.ReferenceSampleTarget = static_cast<uint32>((std::max)(target, 0));
		}
	}
	else
	{
		ImGui::SliderFloat("Render scale", &Profile.Frame.RenderScale, 0.33f, 1.0f, "%.2f");
		int kind = static_cast<int>(GetUpscalerKind());
		const char* kinds[] = { "Off", "TAAU (in-house)", "DLSS (n/a)", "FSR (n/a)", "XeSS (n/a)" };
		if (ImGui::Combo("Upscaler / AA", &kind, kinds, 5))
		{
			SetUpscalerKind(static_cast<EUpscalerKind>(kind));
		}
		ImGui::Checkbox("Denoiser", &Profile.Frame.bDenoiser);
	}
	ImGui::Checkbox("Collect ray counters", &Profile.Frame.bCollectRayCounters);
	if (ImGui::Button("Reset accumulation / history"))
	{
		ResetAccumulation();
	}
	ImGui::SameLine();
	if (ImGui::Button("Capture"))
	{
		Inspected.RequestCapture(paths::GetCaptureDir() / FString::Format("capture_{}", FrameNumber).ToPath(), true);
	}

	if (ImGui::CollapsingHeader("Path tracer", ImGuiTreeNodeFlags_DefaultOpen))
	{
		Inspected.PathTracer->DrawSettingsUi(Profile.PathTracer, Profile.RadianceCache);
	}
	if (ImGui::CollapsingHeader("Raster preview"))
	{
		Inspected.RasterPreview->DrawSettingsUi();
	}
	if (ImGui::CollapsingHeader("Denoiser"))
	{
		Inspected.Denoiser->DrawSettingsUi(Profile.Denoiser);
	}
	if (ImGui::CollapsingHeader("Upscaler / TAA"))
	{
		Inspected.Upscaler->DrawSettingsUi(Profile);
	}
	if (ImGui::CollapsingHeader("Post processing", ImGuiTreeNodeFlags_DefaultOpen))
	{
		Inspected.PostProcess->DrawSettingsUi(Profile.Post);
	}
	if (ImGui::CollapsingHeader("Scene"))
	{
		const SSceneStats& s = Scene->GetStats();
		ImGui::Text(
			"Instances %u  models %u  triangles %llu", s.Instances, s.Models,
			static_cast<unsigned long long>(s.Triangles));
		ImGui::Text(
			"Materials %u  lights %u  emissive triangles %u", s.Materials, s.AnalyticLights, s.EmissiveTriangles);
		ImGui::Text("BLAS %.1f MB (%u compacted)", s.BlasBytes / (1024.0 * 1024.0), s.BlasCompacted);
		ImGui::Text(
			"Textures %u resident (%.1f MB), %u streaming", s.TexturesResident, s.TextureBytes / (1024.0 * 1024.0),
			s.TexturesPending);
		ImGui::Text("Bindless descriptors %u / %u", Rhi.GetBindless().GetInUse(), Rhi.GetBindless().GetCapacity());
	}
	const std::vector<FString>& errors = Pipelines.GetErrors();
	if (!errors.empty() && ImGui::CollapsingHeader("Shader errors", ImGuiTreeNodeFlags_DefaultOpen))
	{
		for (const FString& e : errors)
		{
			ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "%s", e.CStr());
		}
	}
}
}
