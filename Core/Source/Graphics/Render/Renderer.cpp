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
#include "Exception.h"
#include "Containers/String.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/Passes/Denoiser.h"
#include "Graphics/Render/Passes/FrameCapture.h"
#include "Graphics/Render/Passes/PathTracer.h"
#include "Graphics/Render/Passes/PostProcess.h"
#include "Graphics/Render/Passes/RasterPreview.h"
#include "Graphics/Render/Passes/Upscaler.h"
#include "Graphics/Render/RenderView.h"
#include "Graphics/Render/RHI/D3D12/D3D12Backend.h"
#include "Graphics/Render/RHI/PortConversions.h"
#include "Graphics/Render/RHI/PortSwitches.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Log/Log.h"
#include "Platform/Platform.h"
#include "Profiler/Profiler.h"


namespace frt::graphics
{
namespace
{
// The D3D12 side of the backend, for the adapter the engine's display options take, until follow-up F1
// (brief 4.13).
rhi::CD3D12Backend& NativeBackend (rhi::IGpuBackend& Backend)
{
	return static_cast<rhi::CD3D12Backend&>(Backend);
}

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
// replaced.
constexpr uint32 kUploadTrimIdleFrames = 60u;
constexpr uint64 kUploadTrimBytes = 256ull * 1024ull * 1024ull;

// A texture view's output between frames, where the UI samples it: the state MakeViewOutputDesc creates it in and
// RecordPost returns it to. PixelShaderResource is what D3D12's PIXEL_SHADER_RESOURCE is in nvrhi's terms
// (port::ToNvrhiStates), never ShaderResource, which would add NON_PIXEL_SHADER_RESOURCE.
constexpr nvrhi::ResourceStates kViewOutputIdleState = nvrhi::ResourceStates::PixelShaderResource;

// Reversed-Z infinite perspective (row-vector convention): NDC z = Near / viewZ.
DirectX::XMMATRIX MakeReversedInfinitePerspective (float FovY, float Aspect, float Near)
{
	const float f = 1.0f / std::tan(0.5f * FovY);
	return DirectX::XMMATRIX(
		f / Aspect, 0.0f, 0.0f, 0.0f,
		0.0f, f, 0.0f, 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f,
		0.0f, 0.0f, Near, 0.0f);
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
			log::Warning("rhi", "warning: FRT_DUMP_DIR={} is not a path: no pass dumps", FString::FromUtf8Lossy(*directoryValue));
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
void DumpTargets (CFrameCapture& Capture, CRenderContext& Context, const CRenderView& View, std::initializer_list<SDumpTarget> Targets)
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

CRenderer::CRenderer (CWindow* InWindow, jobs::CWorkerPool& WorkerPool,
	const rhi::SShaderCacheSettings& ShaderCacheSettings, assets::CFileWatcherService* FileWatcher)
{
	// The device, its queue and fence, and the window's swap chain (brief 6.1: created first,
	// released last).
	rhi::SBackendDesc backendDesc;
	backendDesc.Window = InWindow;
	Backend = rhi::IGpuBackend::CreateD3D12(backendDesc);

	FrameList = CreateFrameList(*Backend);

	ID3D12Device5* device = GetDevice();
	// Textures and buffers through nvrhi's device; the backend's guard sees each one (brief 4.3). The bindless table
	// first: nothing has taken a descriptor of nvrhi's shader-visible heap yet, so it starts at heap index 0.
	Rhi.Init(Backend->GetDevice(), Backend->GetCaps(), Backend->GetLiveObjects());
	const rhi::SDeviceCaps& caps = Rhi.GetCaps();
	{
		std::fprintf(stdout, "[renderer] %s | SM %s | DXR tier %d.%d | SER %s%s | bindless tier %d\n",
			FString(Backend->GetAdapterName()).CStr(), rhi::ShaderModelName(caps.HighestShaderModel),
			caps.RaytracingTier / 10, caps.RaytracingTier % 10,
			caps.bShaderExecutionReordering ? "yes" : "no",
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
	// Hot reload of programs and materials, through the engine's file watcher (dev builds; Release
	// has none and reloads nothing). Its compute pipelines join the backend's guard, as every nvrhi object does.
	Pipelines.Init(Rhi, Backend->GetLiveObjects(), ShaderCache, FileWatcher);
	MaterialLibrary.SetFileWatcher(FileWatcher);
#if !FRT_WITH_DEV_TOOLS
	Pipelines.SetHotReloadEnabled(false);
#endif

	// Per view ~19 scopes (a real-time path-traced view), plus a few scene ones.
	GpuProfiler.Init(device, GetCommandQueue(), 256u, rhi::MaxFramesInFlight);
	RayCounters.Init(device, rhi::MaxFramesInFlight);
	{
		// The counters' native buffer as an nvrhi buffer, so that the bindless table writes its view (interim until W9,
		// brief 4.13). nvrhi keeps the description as given and reads nothing back from the resource
		// (d3d12-buffer.cpp:408-425): the view's range resolves against byteSize, which left at 0 would give the UAV no
		// element, and a raw UAV needs both flags (validation-device.cpp). The first slot of the table, as it always was.
		nvrhi::BufferDesc counterDesc;
		counterDesc.byteSize = profiler::CRayCounters::GetBufferBytes();
		counterDesc.canHaveUAVs = true;
		counterDesc.canHaveRawViews = true;
		counterDesc.debugName = "RayCounters";
		NativeRayCounterWrap = Backend->GetDevice()->createHandleForNativeBuffer(nvrhi::ObjectTypes::D3D12_Resource,
			RayCounters.GetResource(), counterDesc);
		if (!NativeRayCounterWrap)
		{
			throw std::runtime_error("nvrhi: the ray counters' buffer could not be wrapped");
		}
		Backend->GetLiveObjects().Add(NativeRayCounterWrap.Get(), "buffer", "RayCounters");
#if FRT_BUILD_DEBUG
		// The wrap describes the resource (brief 4.3): it is at least byteSize long.
		rhi::port::CheckNativeWrap(RayCounters.GetResource(), counterDesc);
#endif
		RayCounterUav = Rhi.GetBindless().Allocate();
		Rhi.GetBindless().Write(RayCounterUav, nvrhi::BindingSetItem::RawBuffer_UAV(RayCounterUav, NativeRayCounterWrap,
			nvrhi::BufferRange(0u, counterDesc.byteSize)));
	}

	Scene = std::make_unique<CGpuScene>();
	// Its acceleration structures join the backend's guard, as every nvrhi object does.
	Scene->Initialize(Rhi, Backend->GetLiveObjects(), Pipelines, WorkerPool);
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
	FlushCommandQueue();
	for (std::unique_ptr<CRenderView>& view : Views)
	{
		ShutdownView(*view);
	}
	Views.clear();
	if (Capture) { Capture->Shutdown(); }
	if (ReferenceResampler) { ReferenceResampler->Shutdown(Rhi); }
	if (Scene) { Scene->Shutdown(); }
	FlushCommandQueue();
	GpuProfiler.Shutdown();
	// The counters' slot and the wrap of their buffer go through the fence-keyed queue (N8), which CDevice::Shutdown
	// retires; the wrap holds the buffer until then.
	Rhi.DeferFreeDescriptor(RayCounterUav);
	RayCounterUav = rhi::InvalidDescriptorIndex;
	Rhi.DeferRelease(NativeRayCounterWrap.Get());
	NativeRayCounterWrap = nullptr;
	RayCounters.Shutdown();
	Pipelines.Shutdown();
	Rhi.Shutdown();
	// No nvrhi object may outlive nvrhi's device: the frame list goes once nvrhi has retired what its
	// submissions held. The live-object guard holds it to the backend's first sweep, before nvrhi's device.
	Backend->GetDevice()->runGarbageCollection();
	NativeCommandList.Reset();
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

IDXGIAdapter1* CRenderer::GetAdapter () { return NativeBackend(*Backend).GetAdapter(); }

// The backend's D3D12 device and queue, from under nvrhi's device (the validation layer forwards
// getNativeObject): ImGui's DX12 backend, the profiler and the ray counters take them until W9 and W10
// (brief 4.13).
ID3D12Device5* CRenderer::GetDevice ()
{
	ID3D12Device* device = Backend->GetDevice()->getNativeObject(nvrhi::ObjectTypes::D3D12_Device);
	ComPtr<ID3D12Device5> device5;
	THROW_IF_FAILED(device->QueryInterface(IID_PPV_ARGS(&device5)));
	// The backend holds the device, so the pointer stays valid without this reference.
	return device5.Get();
}

ID3D12CommandQueue* CRenderer::GetCommandQueue ()
{
	return Backend->GetDevice()->getNativeQueue(nvrhi::ObjectTypes::D3D12_CommandQueue, nvrhi::CommandQueue::Graphics);
}

ID3D12GraphicsCommandList4* CRenderer::GetCommandList () { return GetNativeCommandList(); }

ID3D12GraphicsCommandList4* CRenderer::GetNativeCommandList ()
{
	// The frame list is open from BeginRecording to EndFrame only.
	frt_assert(bCommandListRecording);
	return NativeCommandList.Get();
}

CMaterialLibrary& CRenderer::GetMaterialLibrary () { return MaterialLibrary; }

void CRenderer::AbandonFrame ()
{
	if (bCommandListRecording)
	{
		FrameList->close();
		NativeCommandList.Reset();
		bCommandListRecording = false;
	}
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
	// FRT_PORT_LOG_BARRIERS (interim until W11): on its frame, counted as FRT_DUMP_FRAME counts, the barrier log
	// gathers every request and emitted barrier from here to EndFrame's close().
	rhi::port::BeginBarrierLogFrame(FrameNumber + 1u);

	// The upload trim (Q13), while the list is closed. The old list and its upload pool go through the fence-keyed
	// queue, so the chunks its last frames copied from live until the GPU is done with those frames; nothing the GPU
	// sees changes.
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
	ID3D12GraphicsCommandList* native = FrameList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList);
	THROW_IF_FAILED(native->QueryInterface(IID_PPV_ARGS(&NativeCommandList)));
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
	RayCounters.ClearForFrame(GetNativeCommandList());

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
	if (View.DisplayColor.IsValid()) { Rhi.Destroy(View.DisplayColor); }
	Rhi.DeferRelease(View.OutputFramebuffer.Get());
	View.OutputFramebuffer = nullptr;
	if (View.Output.IsValid()) { Rhi.Destroy(View.Output); }
	View.TextureId = 0u;
}

void CRenderer::DestroyView (CRenderView* View)
{
	if (!View)
	{
		return;
	}
	frt_assert(!bCommandListRecording);
	const auto it = std::find_if(Views.begin(), Views.end(), [View](const std::unique_ptr<CRenderView>& v) { return v.get() == View; });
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
	View.OutputFramebuffer = Backend->GetDevice()->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(View.Output.Texture));
	if (!View.OutputFramebuffer)
	{
		throw std::runtime_error("nvrhi: a view's output framebuffer could not be created");
	}
	Backend->GetLiveObjects().Add(View.OutputFramebuffer.Get(), "framebuffer", "ViewOutput");
	// ImGui's DX12 backend draws a texture by its GPU handle in nvrhi's shader-visible heap (interim until W10).
	View.TextureId = Rhi.GetBindless().GetNativeGpuHandle(View.Output.Srv).ptr;
}

nvrhi::TextureDesc CRenderer::MakeViewOutputDesc (uint32 Width, uint32 Height)
{
	// What the STextureDesc it replaces converted to (port::ToNvrhiTextureDesc): a 2D texture of one mip, typed, so its
	// SRV and the final pass's RTV are RGBA8_UNORM; the UI samples it as it is.
	nvrhi::TextureDesc desc;
	desc.setWidth(Width).setHeight(Height).setFormat(nvrhi::Format::RGBA8_UNORM).setIsRenderTarget(true)
		.setInitialState(kViewOutputIdleState).setKeepInitialState(false).setDebugName("ViewOutput");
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
	const bool bReference = Profile.Frame.Mode == EPathTracingMode::Reference && View.GetRenderMode() == ERenderMode::Raytracing;
	const float scale = bReference ? 1.0f : std::clamp(Profile.Frame.RenderScale, 0.25f, 1.0f);
	const uint32 renderW = (std::max)(1u, static_cast<uint32>(std::lround(displayW * scale)));
	const uint32 renderH = (std::max)(1u, static_cast<uint32>(std::lround(displayH * scale)));
	if (renderW == View.RenderWidth && renderH == View.RenderHeight && View.DisplayColor.IsValid() &&
		View.DisplayColor.Width == displayW && View.DisplayColor.Height == displayH)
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
	// UnorderedAccess, where its first request starts (the barrier log names it), as the STextureDesc it replaces
	// converted (port::ToNvrhiTextureDesc).
	nvrhi::TextureDesc desc;
	desc.setWidth(View.DisplayWidth).setHeight(View.DisplayHeight).setFormat(nvrhi::Format::RGBA16_FLOAT).setIsUAV(true)
		.setInitialState(nvrhi::ResourceStates::UnorderedAccess).setKeepInitialState(false).setDebugName("DisplayColor");
	desc.isShaderResource = true;
	View.DisplayColor = Rhi.CreateTexture(desc);
	View.bForceReset = true;
}

void CRenderer::BuildFrameConstants (CRenderView& View, const SCameraView& CameraView, gpu::SFrameConstants& Out, bool bSceneValid) const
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
	const bool bReference = View.GetRenderMode() == ERenderMode::Raytracing && Profile.Frame.Mode == EPathTracingMode::Reference;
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
	proj.r[2] = XMVectorAdd(proj.r[2], XMVectorSet(-2.0f * jitterX / RenderWidth, 2.0f * jitterY / RenderHeight, 0.0f, 0.0f));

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
	if (bReference) { Out.Flags |= gpu::FrameFlag_ReferenceMode; }
	if (View.bHasPrevFrame) { Out.Flags |= gpu::FrameFlag_HistoryValid; }
	if (Profile.Frame.bCollectRayCounters && (!CountersView || CountersView == &View))
	{
		Out.Flags |= gpu::FrameFlag_CountersEnabled;
		Out.RayCounterBuffer = RayCounterUav;
	}
	else
	{
		Out.RayCounterBuffer = FRT_INVALID_INDEX;
	}
	Out.BlueNoiseTexture = FRT_INVALID_INDEX;
	Out.InstanceBuffer = Out.GeometryBuffer = Out.MaterialBuffer = Out.LightBuffer = FRT_INVALID_INDEX;
	Out.EmissiveTriangleBuffer = Out.LightAliasTable = Out.SkyEnvironmentMap = Out.SkyLuminancePyramid = FRT_INVALID_INDEX;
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
			View.RenderWidth = 0u; // force a resize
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
	// What the file watcher reported changed (dev builds), read and built again before the scene
	// and the views use it.
#if FRT_WITH_DEV_TOOLS
	if (MaterialLibrary.ReloadModifiedMaterials())
	{
		ResetAccumulation();
	}
#endif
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
	}

	// Before any view traces: the path tracer's ray-tracing pipelines and their shader tables, Base, then SER where the
	// device has it, built in the first frame a view traces and again after a hot reload of their library
	// (CPipelineLibrary::GetShaderTable). Building records nothing on the frame list.
	const bool bAnyTracing = std::any_of(Views.begin(), Views.end(),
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
		return; // no size yet (SetViewSize)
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
		View.AccumulatedSamples = (View.AccumulationFrames + 1u) * (std::max)(View.PathTracer->Settings.SamplesPerPixel, 1u);
	}
	context.SetFrameConstants(View.FrameConstants);
	// t0: the TLAS this frame's PrepareScene built and returned home, bound by the view's compute sets, which ray tracing
	// binds too, and by its graphics sets, each as a table descriptor at its data buffer's address
	// (d3d12-raytracing.cpp:477-484).
	context.SceneTlas = Scene->GetTlas();

	const bool bResetHistory = View.bForceReset || !View.bHasPrevFrame || View.PrevMode != Profile.Frame.Mode || View.PrevRenderMode != View.GetRenderMode();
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

	const bool bTargetReached = bReference && Profile.Frame.ReferenceSampleTarget > 0u &&
		View.AccumulationFrames > 0u && View.AccumulatedSamples > Profile.Frame.ReferenceSampleTarget;
	if (!bTargetReached)
	{
		View.PathTracer->Dispatch(Context, bReference, bReference);
	}
	else if (View.AccumulationFrames > 0u)
	{
		--View.AccumulationFrames; // hold the counter at the target
	}
	DumpTargets(*Capture, Context, View, {
		{ "PathTracer.Diffuse", &targets.Diffuse }, { "PathTracer.Specular", &targets.Specular },
		{ "PathTracer.NormalRoughness", &targets.NormalRoughness }, { "PathTracer.ViewZ", &targets.ViewZ },
		{ "PathTracer.MotionVectors", &targets.MotionVectors }, { "PathTracer.DiffuseAlbedo", &targets.DiffuseAlbedo },
		{ "PathTracer.SpecularAlbedo", &targets.SpecularAlbedo }, { "PathTracer.Emission", &targets.Emission },
		{ "PathTracer.Composite", &targets.Composite }, { "PathTracer.Accumulation", &targets.Accumulation },
		{ "PathTracer.Debug", &targets.Debug } });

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
			inputs.bResetHistory = bResetHistory;
			View.Denoiser->Execute(Context, inputs);
			DumpTargets(*Capture, Context, View, { { "Denoiser.DiffOutput", &View.Denoiser->GetDiffuseOutput() },
				{ "Denoiser.SpecOutput", &View.Denoiser->GetSpecularOutput() },
				{ "Denoiser.HistoryLength", View.Denoiser->GetHistoryLengthTexture() } });
			View.PathTracer->Remodulate(Context, View.Denoiser->GetDiffuseOutput(), View.Denoiser->GetSpecularOutput(), targets.Composite);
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
	up.bResetHistory = bResetHistory;
	up.Exposure = View.PostProcess->GetLastExposure();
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
		View.LastHdrForCapture = debug; // HDR captures of a debug view hold the raw linear values
	}
	RecordPost(View, Context, debug, bResetHistory);
}

void CRenderer::RecordRaster (CRenderView& View, CRenderContext& Context, bool bResetHistory)
{
	const float mipBias = View.Upscaler ? View.Upscaler->GetMipBias(View.RenderWidth, View.DisplayWidth) : 0.0f;
	View.RasterPreview->Execute(Context, *Scene, mipBias);
	DumpTargets(*Capture, Context, View, { { "Raster.Color", &View.RasterPreview->GetColor() },
		{ "Raster.Motion", &View.RasterPreview->GetMotionVectors() }, { "Raster.ViewZ", &View.RasterPreview->GetViewZ() },
		{ "Raster.AO", &View.RasterPreview->GetAmbientOcclusion() } });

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
	nvrhi::IFramebuffer* framebuffer = bBackBuffer ? Backend->GetBackBufferFramebuffer(CurrentBackBuffer)
		: View.OutputFramebuffer.Get();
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
	// ImGui's DX12 backend draws natively until W10 (brief 4.13): the back buffer's RTV, which nvrhi creates once and
	// keeps in the wrap until the wrap goes (d3d12-texture.cpp:95-114, 142-158), fetched every frame, so never one of a
	// wrap a resize released. It is asked for under the key of the RTV clearTextureFloat makes, the format UNKNOWN and
	// the buffer's one mip and slice as the clear resolves them (d3d12-texture.cpp:1092, 1107), so that the editor's
	// clear above and ImGui share one. Then the full viewport and scissor and nvrhi's two heaps. These and ImGui set
	// state nvrhi caches behind its back, so no nvrhi state set may follow them in the frame: re-sending only what
	// differs from its cache, nvrhi would draw on ImGui's state (W0c's check 6). close() resets the cache for the next
	// frame (d3d12-commandlist.cpp:359).
	ID3D12GraphicsCommandList4* commandList = GetNativeCommandList();
	const nvrhi::TextureSubresourceSet rtvSubresources(0u, 1u, 0u, 1u);
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv = { static_cast<SIZE_T>(backBuffer.Texture->getNativeView(
		nvrhi::ObjectTypes::D3D12_RenderTargetViewDescriptor, nvrhi::Format::UNKNOWN, rtvSubresources).integer) };
	commandList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
	const D3D12_VIEWPORT viewport = { 0.0f, 0.0f, static_cast<float>(GetBackBufferWidth()), static_cast<float>(GetBackBufferHeight()), 0.0f, 1.0f };
	const D3D12_RECT scissor = { 0, 0, static_cast<LONG>(GetBackBufferWidth()), static_cast<LONG>(GetBackBufferHeight()) };
	commandList->RSSetViewports(1, &viewport);
	commandList->RSSetScissorRects(1, &scissor);
	// nvrhi's two shader-visible heaps (interim until W10).
	ID3D12DescriptorHeap* heaps[2] = {};
	Rhi.GetNativeShaderVisibleHeaps(heaps);
	commandList->SetDescriptorHeaps(2, heaps);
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

	GpuProfiler.ResolveFrame(GetNativeCommandList());
	RayCounters.ResolveFrame(GetNativeCommandList());

	// close() records no barrier before the D3D12 Close: every flush committed what it replayed into
	// nvrhi's tracker, and no resource the list tracked keeps an initial state for close() to restore
	// (keepInitialState is false on every one). executeCommandList submits the list, then signals nvrhi's
	// own fence on the queue, which tells it when the pooled list and allocator are free again.
	FrameList->close();
	NativeCommandList.Reset();
	bCommandListRecording = false;
	// The frame's last barrier is recorded: the barrier log of FRT_PORT_LOG_BARRIERS's frame is written now.
	rhi::port::EndBarrierLogFrame();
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
			line << FString::Format(", {} verified, {} differed (BUILD002)", counters.VerifyCompiles,
				counters.VerifyMismatches);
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

void CRenderer::AllocateImGuiDescriptor (D3D12_CPU_DESCRIPTOR_HANDLE* OutCpu, D3D12_GPU_DESCRIPTOR_HANDLE* OutGpu)
{
	// A slot of the bindless table, whose view ImGui writes straight into the shader-visible heap: nvrhi copies only the
	// slots it is asked to write, so the view stays as written (W0c check 7).
	const uint32 slot = Rhi.GetBindless().Allocate();
	if (OutCpu) { *OutCpu = Rhi.GetBindless().GetNativeCpuHandle(slot); }
	if (OutGpu) { *OutGpu = Rhi.GetBindless().GetNativeGpuHandle(slot); }
}

void CRenderer::FreeImGuiDescriptor (D3D12_CPU_DESCRIPTOR_HANDLE Cpu, D3D12_GPU_DESCRIPTOR_HANDLE Gpu)
{
	(void)Cpu;
	const D3D12_GPU_DESCRIPTOR_HANDLE start = Rhi.GetBindless().GetNativeGpuHandle(0u);
	const UINT increment = GetDevice()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	const uint32 index = static_cast<uint32>((Gpu.ptr - start.ptr) / increment);
	Rhi.DeferFreeDescriptor(index);
}

ID3D12DescriptorHeap* CRenderer::GetNativeBindlessHeap ()
{
	ID3D12DescriptorHeap* heaps[2] = {};
	Rhi.GetNativeShaderVisibleHeaps(heaps);
	return heaps[0];
}

ID3D12DescriptorHeap* CRenderer::GetNativeSamplerHeap ()
{
	ID3D12DescriptorHeap* heaps[2] = {};
	Rhi.GetNativeShaderVisibleHeaps(heaps);
	return heaps[1];
}

void CRenderer::DrawRendererUi (CRenderView& Inspected)
{
	const rhi::SDeviceCaps& caps = Rhi.GetCaps();
	ImGui::Text("SM %s  DXR %d.%d  SER %s", rhi::ShaderModelName(caps.HighestShaderModel),
		caps.RaytracingTier / 10, caps.RaytracingTier % 10,
		Inspected.PathTracer->IsSerActive() ? (caps.bSerActuallyReorders ? "active" : "active (no-op on this GPU)") : "off");
	ImGui::Text("%s: render %ux%u -> display %ux%u", Inspected.GetName().CStr(), Inspected.RenderWidth, Inspected.RenderHeight, Inspected.DisplayWidth, Inspected.DisplayHeight);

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
		ImGui::Text("Instances %u  models %u  triangles %llu", s.Instances, s.Models, static_cast<unsigned long long>(s.Triangles));
		ImGui::Text("Materials %u  lights %u  emissive triangles %u", s.Materials, s.AnalyticLights, s.EmissiveTriangles);
		ImGui::Text("BLAS %.1f MB (%u compacted)", s.BlasBytes / (1024.0 * 1024.0), s.BlasCompacted);
		ImGui::Text("Textures %u resident (%.1f MB), %u streaming", s.TexturesResident, s.TextureBytes / (1024.0 * 1024.0), s.TexturesPending);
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
