#pragma once

#include <memory>

#include "Containers/String.h"
#include "Graphics/Render/RHI/GpuBackend.h"
#include "Graphics/Render/RHI/NvrhiMessages.h"
#include "Graphics/Render/RHI/RHICommon.h"


namespace frt::graphics::rhi
{
/**
 * The D3D12 backend: the DXGI factory and adapter, the device and its direct queue, nvrhi's device
 * over them, the swap chain and its back buffers, the fence, the device's caps, DRED and the debug
 * layer's messages routed to the log (N3). Only IGpuBackend::CreateD3D12 creates it, and Headless
 * builds leave it out.
 *
 * CRenderer still records native D3D12. It reaches the device and the queue through nvrhi's
 * getNativeObject, the back buffers through GetNativeBackBuffer until W2 wraps them (brief 4.13), and
 * the adapter through GetAdapter until follow-up F1 (the engine's display options).
 */
class CD3D12Backend final : public IGpuBackend
{
public:
	explicit CD3D12Backend (const SBackendDesc& Desc);
	~CD3D12Backend () override;
	CD3D12Backend (const CD3D12Backend&) = delete;
	CD3D12Backend& operator= (const CD3D12Backend&) = delete;

	nvrhi::IDevice* GetDevice () const override { return NvrhiDevice.Get(); }
	const SDeviceCaps& GetCaps () const override { return Caps; }
	FStringView GetAdapterName () const override { return AdapterName; }

	void Signal (uint64 Value) override;
	void WaitForValue (uint64 Value) override;
	uint64 GetCompletedValue () const override;

	bool ResizeSwapChain (bool bNewFullscreenState, SRefreshRate RefreshRate) override;
	bool HasBackBuffers () const override { return bFrameBuffersReady && SwapChain; }
	uint32 GetCurrentBackBufferIndex () const override;
	uint32 GetBackBufferWidth () const override { return BackBufferWidth; }
	uint32 GetBackBufferHeight () const override { return BackBufferHeight; }
	bool Present (bool bVSync) override;
	void OnCommandListOpened (nvrhi::ICommandList& CommandList) override;

	IDXGIAdapter1* GetAdapter () const { return Adapter.Get(); }
	ID3D12Resource* GetNativeBackBuffer (uint32 Index) const { return BackBuffers[Index].Get(); }

private:
	// One of nvrhi's shader-visible descriptor heaps as device creation left it: a reference to the
	// heap, its first GPU handle and its size. Present compares all three every frame from W2 on: a
	// Grow would move every GPU handle, and it releases the old heap before it creates the new one, so
	// the new heap can take the old one's address (W0c check 7).
	struct SShaderVisibleHeap
	{
		ComPtr<ID3D12DescriptorHeap> Heap;
		D3D12_GPU_DESCRIPTOR_HANDLE GpuStart = {};
		uint32 NumDescriptors = 0u;
	};

	void CreateDevice ();
	void CreateNvrhiDevice ();
	void CreateSwapChain (bool bFullscreen);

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

	ComPtr<ID3D12Resource> BackBuffers[SwapChainBufferCount];
	bool bFrameBuffersReady = false;
	uint32 BackBufferWidth = 0u;
	uint32 BackBufferHeight = 0u;

	ComPtr<ID3D12Fence> Fence;
	HANDLE FenceEvent = nullptr;

	SDeviceCaps Caps;
	FString AdapterName;
};
}
