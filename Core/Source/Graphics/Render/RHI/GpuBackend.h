#pragma once

#include <memory>

#include <nvrhi/nvrhi.h>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/StringView.h"
#include "Graphics/Render/RenderCommonTypes.h"


namespace frt
{
class CWindow;
}


namespace frt::platform
{
struct SNativeFence;
}


namespace frt::graphics::rhi
{
class CLiveNvrhiObjects;
struct SGpuTexture;


// Queried once by the backend; passes read these to pick permutations. The integer encodings are
// D3D12's (0x69 = SM 6.9, 11 = DXR tier 1.1), so the [renderer] line prints byte for byte as it did
// when the caps were D3D12 enums (R37).
struct SDeviceCaps
{
	uint32 HighestShaderModel = 0x60u;
	uint32 RaytracingTier = 0u;
	uint32 ResourceBindingTier = 1u;
	uint32 WaveLaneCountMin = 32u;
	uint32 WaveLaneCountMax = 32u;
	bool bNative16BitOps = false;
	bool bInt64Atomics = false;
	bool bInt64AtomicsOnHeapResources = false;   // 64-bit atomics on descriptor heap resources (OPTIONS11)
	bool bEnhancedBarriers = false;
	bool bShaderExecutionReordering = false;   // SM 6.9's HitObject: SM 6.9 and ray tracing tier 1.2
	bool bSerActuallyReorders = false;         // the driver reorders, rather than accepting and ignoring it
	bool bOpacityMicromaps = false;
	bool bTypedUavLoadAdditionalFormats = false;

	bool SupportsShaderModel (uint32 Model) const { return HighestShaderModel >= Model; }
	// What the path tracer needs: DXR tier 1.1, inline ray queries.
	bool CanTrace () const { return RaytracingTier >= 11u; }
};


// A shader model by name, for the [renderer] line and the renderer's settings UI: D3D12's encoding,
// with "<6.6" for anything older.
inline const char* ShaderModelName (uint32 Model)
{
	switch (Model)
	{
		case 0x69u: return "6.9";
		case 0x68u: return "6.8";
		case 0x67u: return "6.7";
		case 0x66u: return "6.6";
		default: return "<6.6";
	}
}


// A display refresh rate in hertz, Numerator / Denominator; 0 / 1 lets the display choose.
struct SRefreshRate
{
	uint32 Numerator = 0u;
	uint32 Denominator = 1u;
};


// How many buffers the swap chain has: the backend keeps an engine texture and a framebuffer per buffer.
inline constexpr uint32 SwapChainBufferCount = 3u;


struct SBackendDesc
{
	CWindow* Window = nullptr;   // what the swap chain presents into; outlives the backend
};


/**
 * What nvrhi leaves to the application: creating the device, presenting, the frame clock and the
 * adapter's facts. D3D12 now (RHI/D3D12/D3D12Backend.cpp); Vulkan would be a sibling class.
 *
 * CRenderer creates the one backend first and releases it last, after every object that holds a GPU
 * resource and after its own command list (the shutdown order of brief section 6.1). No nvrhi object
 * may outlive the backend's nvrhi device: textures, buffers, framebuffers, timer queries and command
 * lists keep plain references to state the device owns and use them when they are destroyed. The
 * live-object guard (GetLiveObjects) checks it for every object CDevice and the backend create.
 */
class FRT_CORE_API IGpuBackend
{
public:
	static std::unique_ptr<IGpuBackend> CreateD3D12 (const SBackendDesc& Desc);
	virtual ~IGpuBackend () = default;

	// nvrhi's device over the backend's device and queue: the validation layer's wrapper while that
	// is on, so it is never cast to nvrhi::d3d12::IDevice. D3D12-only nvrhi interfaces come from
	// getNativeObject(nvrhi::ObjectTypes::Nvrhi_D3D12_Device), which the wrapper forwards (N14).
	virtual nvrhi::IDevice* GetDevice () const = 0;
	virtual const SDeviceCaps& GetCaps () const = 0;
	virtual FStringView GetAdapterName () const = 0;   // UTF-8; the [renderer] line's first field
	// The display settings' choices: every output of the adapter the device runs on, each with its resolutions and
	// their refresh rates, in the order the display API lists them. When that adapter drives no display (a hybrid
	// laptop's discrete GPU, whose panel hangs off the integrated one), the outputs of the first adapter that drives
	// one. Walked on every call; the engine keeps what it got at start-up (CEngine::GetDisplayOptions).
	virtual SDisplayOptions GetDisplayOptions () const = 0;
	// The nvrhi objects CDevice and the backend created (RHI/Device.h): right before it releases nvrhi's device,
	// the backend logs "[rhi] error: ..." for every one still alive, in every configuration, and asserts.
	virtual CLiveNvrhiObjects& GetLiveObjects () = 0;
	// The native device the asset system's I/O backend may read into (asset-manager M6 decision 10): CRenderer::AttachAssets
	// hands it to the streamable manager, which forwards it to its I/O backend (DirectStorage's, which creates its
	// memory-source GPU-destination queues on it at the first GPU batch, M8 decisions 3, 9). A void*, so the renderer
	// passes it on without naming a native type; null from a backend whose device no I/O backend can use. The D3D12
	// backend returns the ID3D12Device it created and gave nvrhi, which is what nvrhi reports as its native device. Valid
	// until the backend goes; the renderer detaches it first.
	virtual void* GetNativeDeviceForIo () const = 0;
	/**
	 * The native resource of Texture that an I/O backend's GPU-destination request writes (asset-manager M8 decision 6):
	 * the D3D12 backend returns its ID3D12Resource, nvrhi's getNativeObject(D3D12_Resource), as a void*, so the GpuTextures
	 * pool hands it to the I/O dispatcher without naming a native type. Texture was created on this backend's device in
	 * COMMON (DirectStorage's destination rule) and stays alive while a write into it is in flight.
	 */
	virtual void* GetNativeTextureForIo (nvrhi::ITexture& Texture) const = 0;
	/**
	 * The native resource of Buffer that an I/O backend's buffer-destination request writes (asset-manager M9a decision 27):
	 * the D3D12 backend returns its ID3D12Resource, nvrhi's getNativeObject(D3D12_Resource), as a void*, so the GpuGeometry
	 * pool hands it to the I/O dispatcher without naming a native type. Buffer was created on this backend's device in
	 * COMMON on the default heap (nvrhi creates every such buffer there, placed or committed) and stays alive while a write
	 * into it is in flight.
	 */
	virtual void* GetNativeBufferForIo (nvrhi::IBuffer& Buffer) const = 0;
	/**
	 * Makes the direct queue wait, on the GPU, until Fence (an I/O backend's GPU batch fence, ID3D12Fence* on D3D12) has
	 * reached its value (asset-manager M8 decision 6): the D3D12 backend's ID3D12CommandQueue::Wait. The renderer calls it
	 * for each of the frame's external waits (CRenderContext::ExternalWaits) right before it executes the frame's list, so
	 * that list reads no GPU destination before the copy that wrote it. Fence outlives the wait (its I/O queue is destroyed
	 * only after the renderer flushed).
	 */
	virtual void QueueWaitExternal (const platform::SNativeFence& Fence) = 0;

	// One fence on the graphics queue. CRenderer chooses the values: +1 per frame, +1 per flush (R24).
	virtual void Signal (uint64 Value) = 0;
	// Returns at once for 0 or a value already reached.
	virtual void WaitForValue (uint64 Value) = 0;
	virtual uint64 GetCompletedValue () const = 0;

	// The swap chain: 3 x RGBA8_UNORM, flip-discard. The caller has flushed the queue once, and this
	// never flushes again (R24). First, in every branch, the back buffers' framebuffers and textures are
	// released at once, not through the fence-keyed queue (N8's exception), and nvrhi's garbage collection
	// runs, so DXGI sees no reference to a buffer at ResizeBuffers or when the swap chain is dropped. Then
	// the swap chain is resized, recreated (no swap chain yet, or the fullscreen state changes) or, for a
	// window whose client area is empty, dropped until it has one again. The buffers of a swap chain are
	// wrapped again, with descriptions of their real size, and get a framebuffer each. Returns whether the
	// size really changed: histories reset only then.
	virtual bool ResizeSwapChain (bool bFullscreen, SRefreshRate RefreshRate) = 0;
	// The swap chain exists and its buffers are wrapped: false from ResizeSwapChain's release until its
	// wrap, and while the window's client area is empty. A windowed minimise keeps them: the engine
	// resizes on a minimise only in exclusive fullscreen.
	virtual bool HasBackBuffers () const = 0;
	virtual uint32 GetCurrentBackBufferIndex () const = 0;
	// Back buffer Index, while HasBackBuffers(), as an engine texture: nvrhi's wrap of the swap chain's
	// buffer and the engine's state, which every transition goes through CBarrierBatch for (Common after
	// each wrap: D3D12's PRESENT, which the engine names Common). It has no bindless slot.
	virtual SGpuTexture& GetBackBuffer (uint32 Index) = 0;
	// Back buffer Index's framebuffer, while HasBackBuffers() (Debug and Development assert both): its one
	// colour attachment is GetBackBuffer(Index)'s texture, at the buffer's size. Made at each wrap and
	// released with it; a draw into another buffer than the current one could reach a buffer DXGI presents.
	virtual nvrhi::IFramebuffer* GetBackBufferFramebuffer (uint32 Index) const = 0;
	virtual uint32 GetBackBufferWidth () const = 0;
	virtual uint32 GetBackBufferHeight () const = 0;
	// Presents the current back buffer. A removed or reset device logs DRED's report and throws, as the
	// renderer always has, so the result is true whenever it returns. First, the per-frame heap check:
	// nvrhi's shader-visible heaps are still those of device creation, since a heap that grew would move
	// every GPU handle; a change logs "[rhi] error: ..." and asserts.
	virtual bool Present (bool bVSync) = 0;

	// After every open() of the frame list: names the native list nvrhi took from its pool "FRT Frame",
	// the name DRED's breadcrumbs report.
	virtual void OnCommandListOpened (nvrhi::ICommandList& CommandList) = 0;
};
}
