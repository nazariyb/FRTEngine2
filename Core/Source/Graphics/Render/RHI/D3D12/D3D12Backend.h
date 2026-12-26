#pragma once

#include <memory>

#include "BuildConfig.h"
#include "Containers/String.h"
#include "Graphics/Render/RHI/Device.h"
#include "Graphics/Render/RHI/GpuBackend.h"
#include "Graphics/Render/RHI/NvrhiMessages.h"
#include "Graphics/Render/RHI/RHICommon.h"


namespace frt::graphics::rhi
{
/**
 * The D3D12 backend: the DXGI factory and adapter, the device and its direct queue, nvrhi's device
 * over them, the swap chain and its back buffers, the fence, the device's caps, the display options
 * (DXGI's outputs and their modes), DRED and the debug layer's messages routed to the log (N3). Only
 * IGpuBackend::CreateD3D12 creates it, and Headless builds leave it out.
 *
 * CRenderer records nothing natively and reaches nothing native: it draws into a back buffer, the
 * views' final pass and the UI alike, through the framebuffer GetBackBufferFramebuffer returns.
 */
class CD3D12Backend final : public IGpuBackend
{
public:
	explicit CD3D12Backend (const SBackendDesc& Desc);
#if FRT_WITH_DEV_TOOLS
	// GpuTestSupport's WARP backend (RHI/GpuTestSupport.h, dev only; asset-manager M8 decision 24): the device on the WARP
	// adapter, its direct queue, its fence and nvrhi's device over them, with no window, no swap chain (HasBackBuffers
	// stays false) and never the debug layer, whose late EnableDebugLayer would remove every device the process already
	// made.
	struct SWarpForTests
	{};


	explicit CD3D12Backend (SWarpForTests);
#endif
	virtual ~CD3D12Backend () override;
	CD3D12Backend (const CD3D12Backend&) = delete;
	CD3D12Backend& operator= (const CD3D12Backend&) = delete;

	virtual nvrhi::IDevice* GetDevice () const override { return NvrhiDevice.Get(); }
	virtual const SDeviceCaps& GetCaps () const override { return Caps; }
	virtual FStringView GetAdapterName () const override { return AdapterName; }
	virtual SDisplayOptions GetDisplayOptions () const override;
	virtual CLiveNvrhiObjects& GetLiveObjects () override { return LiveObjects; }
	virtual void* GetNativeDeviceForIo () const override;
	virtual void* GetNativeTextureForIo (nvrhi::ITexture& Texture) const override;
	virtual void* GetNativeBufferForIo (nvrhi::IBuffer& Buffer) const override;
	virtual void QueueWaitExternal (const platform::SNativeFence& External) override;

	virtual void Signal (uint64 Value) override;
	virtual void WaitForValue (uint64 Value) override;
	virtual uint64 GetCompletedValue () const override;

	virtual bool ResizeSwapChain (bool bNewFullscreenState, SRefreshRate RefreshRate) override;
	virtual bool HasBackBuffers () const override { return bFrameBuffersReady && SwapChain; }
	virtual uint32 GetCurrentBackBufferIndex () const override;
	virtual SGpuTexture& GetBackBuffer (uint32 Index) override;
	virtual nvrhi::IFramebuffer* GetBackBufferFramebuffer (uint32 Index) const override;
	virtual uint32 GetBackBufferWidth () const override { return BackBufferWidth; }
	virtual uint32 GetBackBufferHeight () const override { return BackBufferHeight; }
	virtual bool Present (bool bVSync) override;
	virtual void OnCommandListOpened (nvrhi::ICommandList& CommandList) override;

private:
	// One of nvrhi's shader-visible descriptor heaps as device creation left it: a reference to the
	// heap, its first GPU handle and its size. Present compares all three every frame: a Grow would
	// move every GPU handle, and it releases the old heap before it creates the new one, so the new
	// heap could take the old one's address but for this reference (W0c check 7).
	struct SShaderVisibleHeap
	{
		ComPtr<ID3D12DescriptorHeap> Heap;
		D3D12_GPU_DESCRIPTOR_HANDLE GpuStart = {};
		uint32 NumDescriptors = 0u;
	};


	// bWarp: the WARP adapter and no debug layer (SWarpForTests); else PickAdapter's, with the build's debug layer.
	void CreateDevice (bool bWarp = false);
	void CreateNvrhiDevice ();
	// The caps and the adapter's name, once both devices exist (either constructor).
	void QueryDeviceFacts ();
	void CreateSwapChain (bool bFullscreen);
	// N8's exception: the back buffers' framebuffers and wraps are released at once, then nvrhi's garbage
	// collection drops what its finished submissions held and the live-object guard lets go of the framebuffers and
	// then of the wraps they held, so nothing holds a buffer of the swap chain any more. HasBackBuffers() is false from
	// here until WrapBackBuffers.
	void ReleaseBackBuffers ();
	// After the swap chain got buffers of BackBufferWidth x BackBufferHeight: each one, from GetBuffer, wrapped by nvrhi
	// with a description of the real resource (brief 4.3 checkpoint 4), as an engine texture in Common (D3D12's
	// PRESENT), and given a framebuffer of that one colour attachment.
	void WrapBackBuffers ();
	// Present's per-frame heap check (brief 2.4, Q2, R29): nvrhi's shader-visible SRV and sampler heaps
	// are still the ones recorded at device creation. A change logs "[rhi] error: ..." once, in every
	// configuration, and asserts.
	void CheckShaderVisibleHeaps ();

	CWindow* Window = nullptr;

	// The D3D12 debug layer's messages routed to the log while the layer is on (N3): what the info
	// queue's callback has seen, and its cookie. The destructor unregisters it, which logs a summary
	// line per distinct message, before the device is released. Declared before the device, so a
	// constructor that throws destroys it only after the device and every object holding it.
	class CDebugLayerMessages;
	std::unique_ptr<CDebugLayerMessages> DebugLayerMessages;
	DWORD DebugLayerCookie = 0u;

	ComPtr<IDXGIFactory6> Factory;
	ComPtr<IDXGIAdapter1> Adapter;
	ComPtr<ID3D12Device5> Device;
	ComPtr<ID3D12CommandQueue> CommandQueue;
	ComPtr<IDXGISwapChain3> SwapChain;
	bool bTearingSupported = false;
	// The swap chain's refresh rate for exclusive fullscreen: the renderer's, as of the last resize.
	DXGI_RATIONAL DisplayRefreshRate = { 0u, 1u };
	// The D3D12 debug layer is on (CreateDevice): DRED, the routing above and nvrhi's validation layer.
	bool bGpuDebug = false;

	// nvrhi's device over Device and CommandQueue, and what reports its messages: declared before the
	// device, which it outlives. The device is declared before the back buffers, so even implicit
	// member destruction releases them first; the destructor releases them explicitly anyway, then the
	// device (brief 6.1).
	CNvrhiMessageCallback NvrhiMessages;
	nvrhi::DeviceHandle NvrhiDevice;
	SShaderVisibleHeap SrvHeap;
	SShaderVisibleHeap SamplerHeap;
	bool bHeapChangeReported = false;
	// The live-object guard (brief 4.3): every nvrhi object CDevice and the backend create, checked right before
	// NvrhiDevice is released. Declared after the device, so its references go first even on implicit destruction.
	CLiveNvrhiObjects LiveObjects;

	// The swap chain's buffers as engine textures: nvrhi's wraps, which the guard sees too and which hold their D3D12
	// resources. Then a framebuffer over each, which the guard sees too and which holds its wrap: declared after the
	// wraps, so even implicit member destruction releases them first, and all of these after the device and the guard,
	// so that they go before both.
	SGpuTexture BackBuffers[SwapChainBufferCount];
	nvrhi::FramebufferHandle BackBufferFramebuffers[SwapChainBufferCount];
	bool bFrameBuffersReady = false;
	uint32 BackBufferWidth = 0u;
	uint32 BackBufferHeight = 0u;

	ComPtr<ID3D12Fence> Fence;
	HANDLE FenceEvent = nullptr;

	SDeviceCaps Caps;
	FString AdapterName;
};
}
