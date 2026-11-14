#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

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

namespace frt
{
class CWindow;
}

namespace frt::jobs
{
class CWorkerPool;
}

namespace frt::assets
{
class CFileWatcherService;
}

namespace frt::graphics
{
class CGpuScene;
class IUpscaler;
class CFrameCapture;

using Microsoft::WRL::ComPtr;

/**
 * The device, the swap chain and the frame: everything shared by the views it renders.
 *
 * Shared, owned here: the GPU backend (the device and queue, nvrhi's device over them, the swap
 * chain and the fence: RHI/GpuBackend.h), the frame's command list, frame slots and fence values, the
 * frame's b0 shadows, the RHI (the bindless table, the global bindings, deferred releases), the shader
 * compiler and pipeline library, materials, the GPU scene (one per renderer: only the active world is
 * described), the path tracer's programs, the GPU profiler, ray counters and frame captures.
 * Per view (CRenderView): pass instances with their histories, targets, camera state.
 *
 * Frame, in this order:
 *   BeginFrame        wait for the frame slot, retire deferred releases. Before the UI, so
 *                     whatever the UI creates or destroys belongs to this frame.
 *   (UI: SetViewSize, view texture ids handed to ImGui)
 *   BeginRecording    open the command list
 *   PrepareScene      hot reload, GPU scene upload + acceleration structures (once per frame)
 *   RenderView        once per visible view: trace / rasterise, denoise, upscale, post
 *   BeginUiPass       back buffer bound for the UI (cleared when no view drew into it)
 *   EndFrame          submit, present, signal
 */
class FRT_CORE_API CRenderer
{
public:
	CRenderer () = delete;
	// WorkerPool: the engine's, which texture streaming decodes on; it outlives the renderer.
	// ShaderCache: where programs come from (the engine's DDC in dev builds, else every one compiled);
	// its store outlives the renderer too. FileWatcher: what materials and shader programs hot
	// reload through (the engine's, in dev builds), outliving the renderer; null reloads nothing.
	CRenderer (CWindow* Window, jobs::CWorkerPool& WorkerPool, const rhi::SShaderCacheSettings& ShaderCache = {},
		assets::CFileWatcherService* FileWatcher = nullptr);
	~CRenderer ();
	CRenderer (const CRenderer&) = delete;
	CRenderer& operator= (const CRenderer&) = delete;

	void Resize (bool bNewFullscreenState);

	IDXGIAdapter1* GetAdapter ();
	// The D3D12 device and queue under nvrhi's device, and the frame list's D3D12 list, which ImGui's DX12
	// backend records on until W10 (brief 4.13). GetCommandList is for the frame's recording only, from
	// BeginRecording to EndFrame (asserted): between frames the list is closed and it returns null. Since W8
	// nothing resets nvrhi's state cache after native recording (brief 4.9), so a caller may set state that nvrhi
	// caches (root signatures and arguments, pipelines, render targets, viewports, scissors, topology, buffers,
	// heaps) through it only after BeginUiPass, as ImGui does, and until W10 no nvrhi state set may follow that.
	ID3D12Device5* GetDevice ();
	ID3D12CommandQueue* GetCommandQueue ();
	ID3D12GraphicsCommandList4* GetCommandList ();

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
	// Every view starts its histories and accumulation over (scene edits, hot reload, Play/Stop).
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

	// ImGui's DX12 backend until W10 (brief 4.13): it takes its font atlas's and user textures' slots from the bindless
	// table, writes their views straight into nvrhi's shader-visible heap (GetNativeBindlessHeap) and draws with GPU
	// handles, with both of nvrhi's shader-visible heaps bound (GetNativeBindlessHeap, GetNativeSamplerHeap).
	void AllocateImGuiDescriptor (D3D12_CPU_DESCRIPTOR_HANDLE* OutCpu, D3D12_GPU_DESCRIPTOR_HANDLE* OutGpu);
	void FreeImGuiDescriptor (D3D12_CPU_DESCRIPTOR_HANDLE Cpu, D3D12_GPU_DESCRIPTOR_HANDLE Gpu);
	ID3D12DescriptorHeap* GetNativeBindlessHeap ();
	ID3D12DescriptorHeap* GetNativeSamplerHeap ();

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
	// The frame list's D3D12 list while it records (null between frames), for what CRenderer still
	// records in D3D12: the profiler's resolve and the ray counters until W9, the UI pass and ImGui
	// (GetCommandList) until W10 (brief 4.13). None of it changes the state nvrhi caches between two of nvrhi's state
	// sets (brief 4.9): the counter clear records before the frame's first, the resolves set none of that state, and the
	// UI pass and ImGui record after the frame's last, so until W10 no nvrhi state set may follow BeginUiPass.
	ID3D12GraphicsCommandList4* GetNativeCommandList ();

	// The device, its queue, nvrhi's device, the swap chain and the fence. Declared first, so the
	// members below, every object holding a GPU resource and the frame's command list among them, are
	// destroyed before it (brief 6.1), on the destructor's path and when a constructor throws alike.
	std::unique_ptr<rhi::IGpuBackend> Backend;

	// The frame's command list, nvrhi's, with automatic barriers off: nvrhi pools the D3D12 lists and
	// allocators under it, and its upload pool holds what the uploads copy from. While it records, the
	// D3D12 list nvrhi opened, fetched after every open().
	nvrhi::CommandListHandle FrameList;
	ComPtr<ID3D12GraphicsCommandList4> NativeCommandList;
	// The frame list's b0 shadows (brief 2.7): zeroed after every open(), shared by the frame's contexts.
	SRootConstantShadows RootConstants;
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
	// The counters' native buffer as an nvrhi buffer, for the bindless table's view of it (interim until W9, brief
	// 4.13), and that view's slot.
	nvrhi::BufferHandle NativeRayCounterWrap;
	uint32 RayCounterUav = rhi::InvalidDescriptorIndex;

	std::unique_ptr<CGpuScene> Scene;
	// The path tracer's two ray-tracing programs (CPathTracer::RegisterPrograms; Ser is InvalidPipelineHandle without
	// SER). A view traces once either has a shader table (IsRaytracingReady); PrepareScene builds them.
	rhi::HPipeline PathTracerBase = rhi::InvalidPipelineHandle;
	rhi::HPipeline PathTracerSer = rhi::InvalidPipelineHandle;
	std::unique_ptr<IUpscaler> ReferenceResampler;             // reference mode: plain resample (stateless)
	std::unique_ptr<CFrameCapture> Capture;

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
