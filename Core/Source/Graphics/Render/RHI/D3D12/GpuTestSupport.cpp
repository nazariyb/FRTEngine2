#include "Graphics/Render/RHI/GpuTestSupport.h"

#if FRT_WITH_DEV_TOOLS

#include <exception>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

#include <nvrhi/d3d12.h>

#include "Graphics/Render/RHI/D3D12/D3D12Backend.h"
#include "Graphics/Render/RHI/Device.h"


// GPU test support's WARP half (RHI/GpuTestSupport.h; AssetManager-Design §7.13; M8 decision 24; piece S0b): the D3D12
// behind the neutral declarations. Dev only; RHI/D3D12/ is not compiled in *-Headless.
namespace frt::graphics::rhi::gputest
{
namespace
{
// The process's WARP device, made once and never released: it lives until the process ends, and no release runs while
// a DLL is being unloaded.
struct SWarpDevice
{
	ID3D12Device* Device = nullptr;
	FString Error;
};


const SWarpDevice& GetWarp ()
{
	static const SWarpDevice warp = []
	{
		SWarpDevice made;
		ComPtr<IDXGIFactory4> factory;
		HRESULT hr = CreateDXGIFactory2(0u, IID_PPV_ARGS(&factory));
		if (FAILED(hr))
		{
			made.Error = FString::Format("CreateDXGIFactory2 failed (0x{:08x})", static_cast<uint32>(hr));
			return made;
		}
		ComPtr<IDXGIAdapter> adapter;
		hr = factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
		if (FAILED(hr))
		{
			made.Error = FString::Format("the WARP adapter is not available (0x{:08x})", static_cast<uint32>(hr));
			return made;
		}
		hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&made.Device));
		if (FAILED(hr))
		{
			made.Device = nullptr;
			made.Error = FString::Format("D3D12CreateDevice on WARP failed (0x{:08x})", static_cast<uint32>(hr));
		}
		return made;
	}();
	return warp;
}
}


void* GetWarpDevice (FString* OutError)
{
	const SWarpDevice& warp = GetWarp();
	if (warp.Device == nullptr && OutError != nullptr)
	{
		*OutError = warp.Error;
	}
	return warp.Device;
}

std::optional<uint64> QueryCopyableFootprints (
	uint32 Width,
	uint32 Height,
	uint32 MipCount,
	uint32 FirstMip,
	uint32 Count,
	std::span<assets::STextureFootprint> Out)
{
	ID3D12Device* const device = GetWarp().Device;
	if (device == nullptr || Width == 0u || Height == 0u || MipCount == 0u || MipCount > 0xFFFFu || Count == 0u
		|| FirstMip >= MipCount || Count > MipCount - FirstMip || Out.size() < Count)
	{
		return std::nullopt;
	}
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = Width;
	desc.Height = Height;
	desc.DepthOrArraySize = 1u;
	desc.MipLevels = static_cast<UINT16>(MipCount);
	desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
	desc.SampleDesc.Count = 1u;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(Count);
	std::vector<UINT> rows(Count);
	std::vector<UINT64> rowBytes(Count);
	UINT64 total = 0u;
	device->GetCopyableFootprints(&desc, FirstMip, Count, 0u, layouts.data(), rows.data(), rowBytes.data(), &total);
	if (total == UINT64_MAX)
	{
		return std::nullopt;   // D3D12 rejected the description
	}
	for (uint32 i = 0u; i < Count; ++i)
	{
		assets::STextureFootprint& footprint = Out[i];
		footprint.Offset = layouts[i].Offset;
		footprint.Width = layouts[i].Footprint.Width;
		footprint.Height = layouts[i].Footprint.Height;
		footprint.RowPitch = layouts[i].Footprint.RowPitch;
		footprint.RowCount = rows[i];
		footprint.RowBytes = static_cast<uint32>(rowBytes[i]);
	}
	return total;
}

std::unique_ptr<IGpuBackend> CreateWarpBackend (FString* OutError)
{
	try
	{
		return std::make_unique<CD3D12Backend>(CD3D12Backend::SWarpForTests {});
	}
	catch (const std::exception& Error)
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format("the WARP backend could not be made: {}", Error.what());
		}
		return nullptr;
	}
}

CTestFence::CTestFence (void* NativeDevice, uint64 InitialValue)
{
	ID3D12Fence* fence = nullptr;
	if (NativeDevice != nullptr
		&& SUCCEEDED(static_cast<ID3D12Device*>(NativeDevice)
			->CreateFence(InitialValue, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
	{
		Fence = fence;
	}
}

CTestFence::~CTestFence ()
{
	if (Fence != nullptr)
	{
		static_cast<ID3D12Fence*>(Fence)->Release();
	}
}

void CTestFence::Signal (uint64 Value)
{
	if (Fence != nullptr)
	{
		static_cast<ID3D12Fence*>(Fence)->Signal(Value);
	}
}

uint64 CTestFence::GetCompletedValue () const
{
	return Fence != nullptr ? static_cast<ID3D12Fence*>(Fence)->GetCompletedValue() : 0u;
}

bool DescribeNativeTexture (void* NativeResource, uint32& OutWidth, uint32& OutHeight, uint32& OutMipCount)
{
	OutWidth = 0u;
	OutHeight = 0u;
	OutMipCount = 0u;
	if (NativeResource == nullptr)
	{
		return false;
	}
	const D3D12_RESOURCE_DESC desc = static_cast<ID3D12Resource*>(NativeResource)->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
	{
		return false;
	}
	OutWidth = static_cast<uint32>(desc.Width);
	OutHeight = desc.Height;
	OutMipCount = desc.MipLevels;
	return true;
}

bool DescribeNativeBuffer (void* NativeResource, uint64& OutBytes)
{
	OutBytes = 0u;
	if (NativeResource == nullptr)
	{
		return false;
	}
	const D3D12_RESOURCE_DESC desc = static_cast<ID3D12Resource*>(NativeResource)->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
	{
		return false;
	}
	OutBytes = desc.Width;
	return true;
}


// ---- Placement (M9a decision 28, piece H9): a test backend on either adapter, with the debug layer when asked ----


namespace
{
/**
 * GpuPlacementWarpTest's and GpuPlacementGpuTest's backend: what CD3D12Backend's WARP constructor makes (a device, its direct
 * queue and fence, nvrhi's device over them with the engine's shader-visible heap, no window, no swap chain), on the WARP
 * adapter or on the first hardware adapter that makes a device (the GPU tests' adapter, under the GPU lock), and with the
 * D3D12 debug layer - and GPU-based validation - when asked, every CORRUPTION, ERROR and WARNING message of its info queue
 * kept for the test (TakePlacementTestBackendMessages). The debug layer is turned on for the whole process before the device
 * is made: a late EnableDebugLayer removes every device the process already made, so only a process of its own (a Core-Test
 * child mode) asks for it. Its caps are the defaults (CDevice only keeps them); nvrhi's own validation layer is not on.
 */
class CTestGpuBackend final : public IGpuBackend
{
public:
	CTestGpuBackend (bool bHardware, bool bDebugLayer, bool bGpuBasedValidation)
	{
		if (bDebugLayer)
		{
			ComPtr<ID3D12Debug1> debug;
			if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
			{
				throw std::runtime_error("the D3D12 debug layer is not available");
			}
			debug->EnableDebugLayer();
			debug->SetEnableGPUBasedValidation(bGpuBasedValidation ? TRUE : FALSE);
		}
		THROW_IF_FAILED(CreateDXGIFactory2(bDebugLayer ? DXGI_CREATE_FACTORY_DEBUG : 0u, IID_PPV_ARGS(&Factory)));
		if (!bHardware)
		{
			THROW_IF_FAILED(Factory->EnumWarpAdapter(IID_PPV_ARGS(&Adapter)));
			CreateDeviceOn(Adapter.Get());
		}
		else
		{
			for (UINT index = 0u; !Device; ++index)
			{
				ComPtr<IDXGIAdapter1> adapter;
				if (Factory->EnumAdapterByGpuPreference(
					index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) == DXGI_ERROR_NOT_FOUND)
				{
					throw std::runtime_error("no hardware adapter makes a D3D12 device");
				}
				DXGI_ADAPTER_DESC1 desc = {};
				adapter->GetDesc1(&desc);
				if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u)
				{
					continue;
				}
				Adapter = adapter;
				CreateDeviceOn(Adapter.Get());
			}
		}
		if (bDebugLayer)
		{
			// Before any other call on the device, as the backend's routing does; then what device creation stored.
			ComPtr<ID3D12InfoQueue1> queue;
			if (FAILED(Device->QueryInterface(IID_PPV_ARGS(&queue)))
				|| FAILED(
					queue->RegisterMessageCallback(&OnMessage, D3D12_MESSAGE_CALLBACK_IGNORE_FILTERS, this, &Cookie)))
			{
				throw std::runtime_error("the D3D12 debug layer's messages cannot be read");
			}
			bCallback = true;
			RouteStored(queue.Get());
		}
		D3D12_COMMAND_QUEUE_DESC queueDesc = {};
		queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		THROW_IF_FAILED(Device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&Queue)));
		THROW_IF_FAILED(Device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence)));
		FenceEvent = CreateEventEx(nullptr, nullptr, 0u, EVENT_ALL_ACCESS);

		nvrhi::d3d12::DeviceDesc desc;
		desc.errorCB = &NvrhiMessages;
		desc.pDevice = Device.Get();
		desc.pGraphicsCommandQueue = Queue.Get();
		desc.shaderResourceViewHeapSize = 131072u;   // the engine's (CD3D12Backend::CreateNvrhiDevice), so CDevice's table fits
		desc.enableHeapDirectlyIndexed = true;
		desc.enableEnhancedBarriers = false;   // legacy barriers, as the engine records them
		NvrhiDevice = nvrhi::d3d12::createDevice(desc);
		if (!NvrhiDevice)
		{
			throw std::runtime_error("nvrhi: the device could not be created");
		}
		DXGI_ADAPTER_DESC1 adapterDesc = {};
		Adapter->GetDesc1(&adapterDesc);
		AdapterName = FString::FromWide(adapterDesc.Description);
	}

	virtual ~CTestGpuBackend () override
	{
		if (NvrhiDevice)
		{
			[[maybe_unused]] const uint32 liveObjects = LiveObjects.ReportAndRelease();
			frt_assert(liveObjects == 0u);
			NvrhiDevice = nullptr;   // waits until the GPU is idle
		}
		if (FenceEvent)
		{
			CloseHandle(FenceEvent);
		}
		if (bCallback)
		{
			ComPtr<ID3D12InfoQueue1> queue;
			if (SUCCEEDED(Device->QueryInterface(IID_PPV_ARGS(&queue))))
			{
				(void)queue->UnregisterMessageCallback(Cookie);
			}
		}
	}

	CTestGpuBackend (const CTestGpuBackend&) = delete;
	CTestGpuBackend& operator= (const CTestGpuBackend&) = delete;

	[[nodiscard]] std::vector<FString> TakeMessages ()
	{
		const std::scoped_lock lock(Mutex);
		return std::exchange(Messages, {});
	}

	virtual nvrhi::IDevice* GetDevice () const override { return NvrhiDevice.Get(); }
	virtual const SDeviceCaps& GetCaps () const override { return Caps; }
	virtual FStringView GetAdapterName () const override { return AdapterName; }
	virtual SDisplayOptions GetDisplayOptions () const override { return {}; }
	virtual CLiveNvrhiObjects& GetLiveObjects () override { return LiveObjects; }

	virtual void* GetNativeDeviceForIo () const override
	{
		ID3D12Device* const device = Device.Get();
		return device;
	}

	virtual void* GetNativeTextureForIo (nvrhi::ITexture& Texture) const override
	{
		return Texture.getNativeObject(nvrhi::ObjectTypes::D3D12_Resource).pointer;
	}

	virtual void* GetNativeBufferForIo (nvrhi::IBuffer& Buffer) const override
	{
		return Buffer.getNativeObject(nvrhi::ObjectTypes::D3D12_Resource).pointer;
	}

	virtual void QueueWaitExternal (const platform::SNativeFence& External) override
	{
		frt_assert(External.Fence != nullptr);
		THROW_IF_FAILED(Queue->Wait(static_cast<ID3D12Fence*>(External.Fence), External.Value));
	}

	virtual void Signal (uint64 Value) override { Queue->Signal(Fence.Get(), Value); }

	virtual void WaitForValue (uint64 Value) override
	{
		if (Value == 0u || Fence->GetCompletedValue() >= Value)
		{
			return;
		}
		THROW_IF_FAILED(Fence->SetEventOnCompletion(Value, FenceEvent));
		(void)WaitForSingleObject(FenceEvent, 30000u);
	}

	virtual uint64 GetCompletedValue () const override { return Fence->GetCompletedValue(); }
	virtual bool ResizeSwapChain (bool, SRefreshRate) override { return false; }
	virtual bool HasBackBuffers () const override { return false; }
	virtual uint32 GetCurrentBackBufferIndex () const override { return 0u; }

	virtual SGpuTexture& GetBackBuffer (uint32) override
	{
		frt_assert(HasBackBuffers());
		return NoBackBuffer;
	}

	virtual nvrhi::IFramebuffer* GetBackBufferFramebuffer (uint32) const override { return nullptr; }
	virtual uint32 GetBackBufferWidth () const override { return 0u; }
	virtual uint32 GetBackBufferHeight () const override { return 0u; }
	virtual bool Present (bool) override { return false; }
	virtual void OnCommandListOpened (nvrhi::ICommandList&) override {}

private:
	void CreateDeviceOn (IDXGIAdapter1* On)
	{
		if (FAILED(D3D12CreateDevice(On, D3D_FEATURE_LEVEL_12_2, IID_PPV_ARGS(&Device))))
		{
			THROW_IF_FAILED(D3D12CreateDevice(On, D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&Device)));
		}
	}

	static void CALLBACK OnMessage (
		D3D12_MESSAGE_CATEGORY,
		D3D12_MESSAGE_SEVERITY Severity,
		D3D12_MESSAGE_ID Id,
		LPCSTR Description,
		void* Context) noexcept
	{
		const char* severity = nullptr;
		switch (Severity)
		{
			case D3D12_MESSAGE_SEVERITY_CORRUPTION: severity = "CORRUPTION"; break;
			case D3D12_MESSAGE_SEVERITY_ERROR: severity = "ERROR"; break;
			case D3D12_MESSAGE_SEVERITY_WARNING: severity = "WARNING"; break;
			default: return;   // INFO and MESSAGE are no finding
		}
		if (Context == nullptr)
		{
			return;
		}
		try
		{
			auto& backend = *static_cast<CTestGpuBackend*>(Context);
			FString line =
				FString::Format("D3D12 {} #{}: {}", severity, static_cast<int32>(Id), Description ? Description : "");
			const std::scoped_lock lock(backend.Mutex);
			backend.Messages.push_back(std::move(line));
		}
		catch (...)
		{
			// Nothing may unwind into the runtime.
		}
	}

	// The messages the info queue stored before the callback existed (device creation), through the callback's own path.
	void RouteStored (ID3D12InfoQueue1* InfoQueue)
	{
		if (FAILED(InfoQueue->PushEmptyRetrievalFilter()))
		{
			return;
		}
		const UINT64 count = InfoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
		std::vector<uint64> storage;   // 8-byte words: a D3D12_MESSAGE holds pointers
		for (UINT64 index = 0u; index < count; ++index)
		{
			SIZE_T bytes = 0u;
			if (FAILED(InfoQueue->GetMessage(index, nullptr, &bytes)) || bytes < sizeof(D3D12_MESSAGE))
			{
				continue;
			}
			storage.assign((bytes + sizeof(uint64) - 1u) / sizeof(uint64), 0u);
			D3D12_MESSAGE* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
			if (SUCCEEDED(InfoQueue->GetMessage(index, message, &bytes)))
			{
				OnMessage(message->Category, message->Severity, message->ID, message->pDescription, this);
			}
		}
		InfoQueue->PopRetrievalFilter();
	}

	std::mutex Mutex;
	std::vector<FString> Messages;
	DWORD Cookie = 0u;
	bool bCallback = false;
	CNvrhiMessageCallback NvrhiMessages;   // before nvrhi's device, which reports to it
	ComPtr<IDXGIFactory6> Factory;
	ComPtr<IDXGIAdapter1> Adapter;
	ComPtr<ID3D12Device5> Device;
	ComPtr<ID3D12CommandQueue> Queue;
	ComPtr<ID3D12Fence> Fence;
	HANDLE FenceEvent = nullptr;
	CLiveNvrhiObjects LiveObjects;
	nvrhi::DeviceHandle NvrhiDevice;
	SDeviceCaps Caps;
	FString AdapterName;
	SGpuTexture NoBackBuffer;
};
}


// A test backend (CTestGpuBackend above) on the WARP adapter or the hardware one, with the debug layer and GPU-based
// validation when asked (only in a process of its own); null with the reason. Declared by the placement tests alone.
FRT_CORE_API std::unique_ptr<IGpuBackend> CreatePlacementTestBackend (
	bool bHardware,
	bool bDebugLayer,
	bool bGpuBasedValidation,
	FString* OutError)
{
	try
	{
		return std::make_unique<CTestGpuBackend>(bHardware, bDebugLayer, bGpuBasedValidation);
	}
	catch (const std::exception& Error)
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format("the placement test backend could not be made: {}", Error.what());
		}
		return nullptr;
	}
}

// The debug layer's CORRUPTION, ERROR and WARNING messages Backend's info queue raised since the last call (each "D3D12
// <SEVERITY> #<id>: <text>"); none for a backend that is not CreatePlacementTestBackend's or has no debug layer.
FRT_CORE_API std::vector<FString> TakePlacementTestBackendMessages (IGpuBackend& Backend)
{
	auto* const backend = dynamic_cast<CTestGpuBackend*>(&Backend);
	return backend != nullptr ? backend->TakeMessages() : std::vector<FString> {};
}
}

#endif
