#pragma once

#include <filesystem>
#include <memory>
#include <vector>

#include "GraphicsCoreTypes.h"
#include "MaterialLibrary.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RenderSettings.h"
#include "Graphics/Render/RenderView.h"
#include "Graphics/Render/RHI/Device.h"
#include "Graphics/Render/RHI/GpuBackend.h"
#include "Graphics/Render/RHI/Pipelines.h"
#include "Graphics/Render/RHI/ShaderCache.h"
#include "Graphics/Render/RHI/ShaderCompiler.h"
#include "Profiler/GpuProfiler.h"
#include "Profiler/RayCounters.h"

struct ImDrawData;

namespace frt
{
class CWindow;
}

namespace frt::ui
{
class CImGuiRenderer;
}

namespace frt::assets
{
class CAssetManager;
class CFileWatcherService;
}

namespace frt::graphics
{
class CGpuScene;
class IUpscaler;
class CFrameCapture;

/**
 * The device, the swap chain and the frame: everything shared by the views it renders.
 *
 * Shared, owned here: the GPU backend (the device and queue, nvrhi's device over them, the swap
 * chain and the fence: RHI/GpuBackend.h), the frame's command list, frame slots and fence values, the
 * frame's b0 shadows, the RHI (the bindless table, the global bindings, deferred releases), the shader
 * compiler and pipeline library, materials, the GPU scene (one per renderer: only the active world is
 * described), the path tracer's programs, the GPU profiler, ray counters, frame captures and the UI's
 * renderer (ui::CImGuiRenderer, from InitUi to ShutdownUi).
 * Per view (CRenderView): pass instances with their histories, targets, camera state.
 *
 * Frame, in this order:
 *   BeginFrame        wait for the frame slot, retire deferred releases. Before the UI, so
 *                     whatever the UI creates or destroys belongs to this frame.
 *   (UI: SetViewSize, view texture ids, bindless slots + 1, handed to ImGui)
 *   BeginRecording    open the command list
 *   PrepareScene      hot reload, GPU scene upload + acceleration structures (once per frame)
 *   RenderView        once per visible view: trace / rasterise, denoise, upscale, post
 *   BeginUiPass       clear the back buffer when no view drew into it
 *   RenderUi          the UI's draw data into the back buffer (CImGuiLayer::Render, after ImGui::Render)
 *   EndFrame          submit, present, signal
 */
class FRT_CORE_API CRenderer
{
public:
	CRenderer () = delete;
	// ShaderCache: where programs come from (the engine's DDC in dev builds, else every one compiled);
	// its store outlives the renderer too. FileWatcher: what shader programs hot reload through (the
	// engine's, in dev builds), outliving the renderer; null reloads nothing. Materials reload through
	// the asset pipeline (asset-manager M7 decision 23), and textures stream through it (M8), not through the renderer.
	CRenderer (CWindow* Window, const rhi::SShaderCacheSettings& ShaderCache = {}, assets::CFileWatcherService* FileWatcher = nullptr);
	~CRenderer ();
	CRenderer (const CRenderer&) = delete;
	CRenderer& operator= (const CRenderer&) = delete;

	void Resize (bool bNewFullscreenState);

	// The display settings' choices, from the backend (IGpuBackend::GetDisplayOptions).
	SDisplayOptions GetDisplayOptions () const;

	/**
	 * The renderer's one attach point to the asset system (asset-manager M6 decisions 6, 10 and 40; M8 decisions 5, 10, 16),
	 * main thread, between frames. Called once the renderer exists (start-up) and again before it is reset (exit).
	 * An asset manager: its streamable manager's I/O backend gets the backend's native device (IGpuBackend::
	 * GetNativeDeviceForIo, through CStreamableManager::CEngineAccess::AttachGpuDevice; "[assets] gpu device: attached" when
	 * it is not null); the GPU scene's GpuTextures pool is registered (CEngineAccess::RegisterPool), attached to the
	 * manager's dispatcher and GPU settings (CGpuTexturePool::Attach with SStreamableDesc::Gpu) and installed for the
	 * texture asset type (assets::SetTexturePool); the scene claims material textures through the manager (CGpuScene::
	 * SetAssets) and its Update ticks the manager's GPU pools (CEngineAccess::TickGpu).
	 * Null (decision 16): the scene drops every claim, the pool drains (queued writes dropped, issued batches waited for at
	 * most 10 s, Admit refused from then on), then the manager's PumpUntil(IsIdle) for up to 10 s - a timeout logs
	 * "[assets] exit: not idle after 10 s" and what DumpLoaded lists, a wait that cannot progress (PumpUntil logs that
	 * itself) "[assets] exit: not idle, the wait cannot progress", and either goes on - then the pool unregisters, is
	 * uninstalled and releases every resource (ReleaseAll), the queue is flushed (FlushCommandQueue, always: a frame still
	 * recording, which the contract rules out and dev builds assert, is abandoned first) so no executed list still waits on a
	 * DirectStorage fence, the scene's tick stops and only then the I/O backend gets a null device, which destroys its GPU
	 * queues.
	 * Attaching another manager detaches the first; the attached one again, or null with none attached, does nothing.
	 * The manager outlives its attachment: the destructor detaches one still attached. Headless builds have no renderer.
	 * A detach is final for the manager's textures in M8: ReleaseAll leaves its Ready and Cached texture slots without a
	 * resource, which only a new load gives back, so a manager attached again (to this renderer or another) shows them as
	 * factors; the scene names that in one error line (CGpuScene::SetAssets, S1 row 38). Every host attaches once.
	 */
	void AttachAssets (assets::CAssetManager* Manager);
	// The GPU scene drops its texture claims (decision 16): CEngine::UnloadGameModuleForExit calls it before the exit's leak
	// report, so the renderer's claims are no leak; the pool keeps its resources until the detach.
	void ReleaseAssetClaims ();

	void FlushCommandQueue ();
	// Drops a frame whose recording an exception cut short: the open command list is closed
	// without being executed. No-op between frames. For shutdown paths, before the flush.
	void AbandonFrame ();

	// ---- frame (see the class comment) ----
	void BeginFrame ();
	void BeginRecording ();
	void PrepareScene ();
	void RenderView (CRenderView& View, const SCameraView& Camera);
	void BeginUiPass ();
	void EndFrame ();

	// ---- the UI's renderer (brief N15), for CImGuiLayer: Engine.cpp calls BeginUiPass before CImGuiLayer::Render, and
	// the draw data exists only after ImGui::Render() inside it, so the UI draws through RenderUi ----
	// CImGuiLayer::StartUp, after ImGui::CreateContext, the fonts and the Win32 backend, before the first NewFrame:
	// creates the UI renderer, which tells ImGui what it renders, and its program and buffers, for the back buffers'
	// RGBA8_UNORM.
	void InitUi ();
	// CImGuiLayer::Render, after ImGui::Render(), while the frame records (asserted): draws DrawData into the current
	// back buffer's framebuffer, fetched every frame, as a resize recreates it, on a context of its own (the frame's
	// list, b0 shadows and the scene's TLAS). Nothing without InitUi.
	void RenderUi (ImDrawData& DrawData);
	// CImGuiLayer::ShutDown, after the engine's flush and before ImGui::DestroyContext: the UI renderer leaves ImGui's
	// textures destroyed and its renderer fields cleared, and its releases are keyed to the next fence, which this
	// renderer's destructor signals and retires. When the layer did not call it, the destructor releases the UI
	// renderer itself, without ImGui.
	void ShutdownUi ();

	// ---- views ----
	CRenderView* CreateView (const SRenderViewDesc& Desc);
	// GPU resources are released once the frames that used them are done.
	void DestroyView (CRenderView* View);
	// Texture views, during the UI (after BeginFrame): a new output texture of this size, with a
	// framebuffer over it, whose id GetTextureId() returns right away; the frame's RenderView fills it.
	// No-op if unchanged.
	void SetViewSize (CRenderView& View, uint32 Width, uint32 Height);
	// A texture view's output texture (SetViewSize): RGBA8_UNORM, display-encoded, a render target for the
	// final pass and a shader resource for the UI, between frames in PixelShaderResource, D3D12's
	// PIXEL_SHADER_RESOURCE, where the UI samples it; no clear value; named "ViewOutput".
	static nvrhi::TextureDesc MakeViewOutputDesc (uint32 Width, uint32 Height);
	// Every view starts its histories and accumulation over (scene edits, hot reload, Play/Stop; PrepareScene calls it when
	// a rebuilt program or a reloaded material changed what the scene draws, asset-manager M7 decision 23).
	void ResetAccumulation () { ++HistoryEpoch; }

	// The device supports the path tracer (DXR 1.1 inline ray queries).
	bool CanTrace () const;
	bool IsRaytracingReady () const;
	// What a view actually renders this frame: its mode, unless the path tracer is unavailable.
	bool IsTracing (const CRenderView& View) const;
	bool IsReadyToRender () const;

	uint32 GetBackBufferWidth () const { return Backend->GetBackBufferWidth(); }
	uint32 GetBackBufferHeight () const { return Backend->GetBackBufferHeight(); }

	// Captures requested on any view and not yet written to disk.
	bool HasPendingCaptures () const;
	// <Path>.png of the whole window this frame - views and UI - as presented.
	void RequestBackBufferCapture (const std::filesystem::path& Path) { BackBufferCaptures.push_back(Path); }

	// Ray counters are one buffer per frame: only this view writes them (null: every view).
	void SetCountersView (const CRenderView* View) { CountersView = View; }

	CMaterialLibrary& GetMaterialLibrary ();
	CGpuScene& GetScene () { return *Scene; }
	EUpscalerKind GetUpscalerKind () const { return Profile.Upscaler; }
	// Writes Profile.Upscaler if that kind is available; views switch on their next render.
	void SetUpscalerKind (EUpscalerKind Kind);
	rhi::CPipelineLibrary& GetPipelines () { return Pipelines; }
	// Hits, compiles and their time since start-up: the Stats panel's, and the start-up line's.
	const rhi::CShaderCache& GetShaderCache () const { return ShaderCache; }

	profiler::CGpuProfiler& GetGpuProfiler () { return GpuProfiler; }
	const profiler::CGpuProfiler& GetGpuProfiler () const { return GpuProfiler; }
	profiler::CRayCounters& GetRayCounters () { return RayCounters; }
	const profiler::CRayCounters& GetRayCounters () const { return RayCounters; }

	// Edits Profile; per-view readouts (accumulation, histograms, history) come from Inspected.
	void DrawRendererUi (CRenderView& Inspected);

	// Every setting the renderer applies, shared by all views (see RenderSettings.h). Written by
	// the settings UI, launch configuration and profiling sessions.
	SRenderProfile Profile;
	bool bVSyncEnabled = true;
	rhi::SRefreshRate DisplayRefreshRate;

private:
	void ApplyProfile (CRenderView& View);
	void UpdateResolution (CRenderView& View);
	void BuildFrameConstants (CRenderView& View, const SCameraView& Camera, gpu::SFrameConstants& Out, bool bSceneValid) const;
	uint64 ComputeAccumulationHash (const CRenderView& View) const;
	void RecordRaytracing (CRenderView& View, CRenderContext& Context, bool bResetHistory);
	void RecordRaster (CRenderView& View, CRenderContext& Context, bool bResetHistory);
	void RecordPost (CRenderView& View, CRenderContext& Context, rhi::SGpuTexture* Debug, bool bResetExposure);
	void ShutdownView (CRenderView& View);

	// The device, its queue, nvrhi's device, the swap chain and the fence. Declared first, so the
	// members below, every object holding a GPU resource and the frame's command list among them, are
	// destroyed before it (brief 6.1), on the destructor's path and when a constructor throws alike.
	std::unique_ptr<rhi::IGpuBackend> Backend;

	// The frame's command list, nvrhi's, with automatic barriers off: nvrhi pools the D3D12 lists and
	// allocators under it, and its upload pool holds what the uploads copy from.
	nvrhi::CommandListHandle FrameList;
	// The frame list's b0 shadows (brief 2.7): zeroed after every open(), shared by the frame's contexts.
	SRootConstantShadows RootConstants;
	// The frame's external waits (asset-manager M8 decision 6), shared by the frame's contexts (CRenderContext::
	// ExternalWaits): the fences of the I/O batches whose textures the GpuTextures pool published this frame, drained
	// through IGpuBackend::QueueWaitExternal right before EndFrame executes the frame list, then cleared; AbandonFrame
	// clears it.
	std::vector<platform::SNativeFence> ExternalWaits;
	// Recorded frames since texture streaming was last busy, up to the upload trim's 60 (Q13): BeginRecording
	// replaces the frame list then, if its upload pool has grown beyond 256 MiB.
	uint32 StreamingIdleFrames = 0u;

	// The back buffer the frame draws into. Its texture, state and framebuffer are the backend's
	// (IGpuBackend::GetBackBuffer, GetBackBufferFramebuffer).
	uint32 CurrentBackBuffer = 0u;
	bool bResizing = false;
	bool bCommandListRecording = false;

	struct SFrameSlot
	{
		uint64 FenceValue = 0u;
	};
	SFrameSlot Frames[rhi::MaxFramesInFlight];
	uint32 FrameSlot = 0u;
	uint64 FrameNumber = 0u;

	uint64 FenceValue = 0u;

	rhi::CDevice Rhi;
	rhi::CShaderCompiler ShaderCompiler;
	rhi::CShaderCache ShaderCache;
	rhi::CPipelineLibrary Pipelines;
	CMaterialLibrary MaterialLibrary;
	profiler::CGpuProfiler GpuProfiler;
	profiler::CRayCounters RayCounters;

	std::unique_ptr<CGpuScene> Scene;
	// The asset manager AttachAssets attached, whose streamable manager's GPU tick the scene calls; null while none is.
	assets::CAssetManager* Assets = nullptr;
	// The path tracer's two ray-tracing programs (CPathTracer::RegisterPrograms; Ser is InvalidPipelineHandle without
	// SER). A view traces once either has a shader table (IsRaytracingReady); PrepareScene builds them.
	rhi::HPipeline PathTracerBase = rhi::InvalidPipelineHandle;
	rhi::HPipeline PathTracerSer = rhi::InvalidPipelineHandle;
	std::unique_ptr<IUpscaler> ReferenceResampler;             // reference mode: plain resample (stateless)
	std::unique_ptr<CFrameCapture> Capture;
	// Dear ImGui's renderer (UI/ImGuiRenderer.h), from InitUi to ShutdownUi, or to the destructor's fallback.
	std::unique_ptr<ui::CImGuiRenderer> UiRenderer;

	std::vector<std::unique_ptr<CRenderView>> Views;
	uint64 HistoryEpoch = 1u;              // views reset when theirs differs (ResetAccumulation)
	uint64 SceneEpoch = 1u;                // bumped when PrepareScene finds the content changed:
	                                       // a view's accumulation restarts when it last saw another
	bool bBackBufferDrawn = false;         // a back-buffer view drew this frame: the UI composes over it
	bool bShaderCacheReported = false;     // the shader cache's start-up line is printed (after the first frame)
	const CRenderView* CountersView = nullptr;
	std::vector<std::filesystem::path> BackBufferCaptures;
};
}
