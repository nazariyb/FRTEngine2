#include "Graphics/Render/RHI/GpuTestSupport.h"

#if FRT_WITH_DEV_TOOLS

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "Graphics/Render/RHI/D3D12/D3D12Backend.h"


/**
 * GPU test support's I/O half (RHI/GpuTestSupport.h; AssetManager-Design §15 I25; M8 decisions 24 and 40; piece D8; M9a
 * decision 27, piece D9): the device the DirectStorage GPU-destination tests attach to their backend, COMMON textures and
 * (D9) COMMON buffers on it, and the readback of a mip or of a whole buffer, both through one readback queue per device.
 *
 * D9's buffers: a committed buffer on the default heap in COMMON (DirectStorage's destination rule, as nvrhi creates and
 * places default-heap buffers), zero-filled, so a write that did not land reads back as zeros; read back whole with
 * CopyBufferRegion into a READBACK buffer (the copy promotes it to COPY_SOURCE; it decays when the list completes).
 * DirectStorage 1.3.0 takes a DESTINATION_BUFFER request on its WARP memory-source queues as it takes a texture's (D9's
 * DirectStorageIoBackendTest buffer cases run on WARP in the normal suite), so the buffer half needs no hardware device.
 *
 * D8's probe (2026-11-30, DirectStorage 1.3.0, its scratch program, not in the tree): IDStorageFactory::CreateQueue with
 * SourceType DSTORAGE_REQUEST_SOURCE_MEMORY and Device = the WARP device answered S_OK (hr=0x00000000), and a
 * MULTIPLE_SUBRESOURCES_RANGE write of mip 0 and a TEXTURE_REGION band of mip 1 of a 256x256 RGBA8 texture in COMMON landed
 * (both statuses S_OK, the fence reached, the readback equal byte for byte). So the I/O test device is WARP
 * (GetWarpDevice's, kept for the process), and the GPU-destination tests run in the normal suite without the GPU lock.
 *
 * Not in the header, declared by DirectStorageIoBackendTest alone (as it declares the backend's factory): the hardware
 * adapter's device, for the brief's *GpuTest* cases that run on the hardware adapter whatever the probe found (D8's
 * section: 200 batches and the bad request, FRT_GPU_TESTS=1, under the GPU lock), a texture and a buffer (D9) and their
 * readbacks on a given device, a native fence's completed value, the readback's timeout and a device's removal (for a child
 * process). Never the D3D12 debug layer.
 */
namespace frt::graphics::rhi::gputest
{
namespace
{
// The process's hardware device for the *GpuTest* cases, made at the first call and kept until the process ends.
struct SHardwareDevice
{
	ID3D12Device* Device = nullptr;
	FString Error;
};


const SHardwareDevice& GetHardware ()
{
	static const SHardwareDevice hardware = []
	{
		SHardwareDevice made;
		ComPtr<IDXGIFactory6> factory;
		HRESULT hr = CreateDXGIFactory2(0u, IID_PPV_ARGS(&factory));
		if (FAILED(hr))
		{
			made.Error = FString::Format("CreateDXGIFactory2 failed (0x{:08x})", static_cast<uint32>(hr));
			return made;
		}
		for (uint32 index = 0u;; ++index)
		{
			ComPtr<IDXGIAdapter1> adapter;
			if (FAILED(factory->EnumAdapterByGpuPreference(
				index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))))
			{
				made.Error = "no hardware adapter makes a D3D12 device";
				return made;
			}
			DXGI_ADAPTER_DESC1 desc = {};
			adapter->GetDesc1(&desc);
			if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u)
			{
				continue;
			}
			if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&made.Device))))
			{
				return made;
			}
			made.Device = nullptr;
		}
	}();
	return hardware;
}


// One device's readback queue: a direct queue, its allocator, list and fence, one readback at a time. Kept for the process,
// as the devices are. A readback that does not complete in time retires it: its list may still be pending (its queue may
// wait for a fence never reached), so the allocator is not reset and the buffer it writes and the texture it reads are
// kept alive here, and every later readback on the device fails at once, naming the first - until that list completes
// (the stuck fence was reached after all), when the queue serves again.
struct SCopyContext
{
	std::mutex Mutex;
	ComPtr<ID3D12CommandQueue> Queue;
	ComPtr<ID3D12CommandAllocator> Allocator;
	ComPtr<ID3D12GraphicsCommandList> List;
	ComPtr<ID3D12Fence> Fence;
	uint64 Value = 0u;
	HANDLE Event = nullptr;
	FString Retired;                               // why it is retired; empty while it serves
	std::vector<ComPtr<ID3D12Resource>> Pending;   // what the retiring readback's list uses, until its Value completes
};


// How long a readback waits for its list (SetIoTestReadBackTimeout).
std::atomic<uint32> ReadBackTimeoutMs { 10000u };

SCopyContext* GetCopyContext (ID3D12Device* Device, FString& OutError)
{
	static std::mutex mutex;
	static std::unordered_map<ID3D12Device*, std::unique_ptr<SCopyContext>> contexts;
	const std::lock_guard lock(mutex);
	if (const auto it = contexts.find(Device); it != contexts.end())
	{
		return it->second.get();
	}
	auto context = std::make_unique<SCopyContext>();
	D3D12_COMMAND_QUEUE_DESC desc = {};
	desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	HRESULT hr = Device->CreateCommandQueue(&desc, IID_PPV_ARGS(&context->Queue));
	if (SUCCEEDED(hr))
	{
		hr = Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&context->Allocator));
	}
	if (SUCCEEDED(hr))
	{
		hr = Device->CreateCommandList(
			0u, D3D12_COMMAND_LIST_TYPE_DIRECT, context->Allocator.Get(), nullptr, IID_PPV_ARGS(&context->List));
	}
	if (SUCCEEDED(hr))
	{
		hr = context->List->Close();
	}
	if (SUCCEEDED(hr))
	{
		hr = Device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&context->Fence));
	}
	context->Event = SUCCEEDED(hr) ? CreateEventW(nullptr, FALSE, FALSE, nullptr) : nullptr;
	if (FAILED(hr) || context->Event == nullptr)
	{
		OutError = FString::Format("the readback queue could not be made (0x{:08x})", static_cast<uint32>(hr));
		return nullptr;
	}
	SCopyContext* made = context.get();
	contexts.emplace(Device, std::move(context));
	return made;
}

void SetError (FString* OutError, FString Text)
{
	if (OutError != nullptr)
	{
		*OutError = std::move(Text);
	}
}

// Whether Context's fence reached Value within Milliseconds. The event may hold a late signal of a readback that timed
// out before, so the fence decides, not the wake.
bool WaitForValue (SCopyContext& Context, uint64 Value, uint32 Milliseconds)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(Milliseconds);
	if (FAILED(Context.Fence->SetEventOnCompletion(Value, Context.Event)))
	{
		return Context.Fence->GetCompletedValue() >= Value;
	}
	while (Context.Fence->GetCompletedValue() < Value)
	{
		const auto now = std::chrono::steady_clock::now();
		if (now >= deadline)
		{
			return false;
		}
		const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
		(void)WaitForSingleObject(Context.Event, static_cast<DWORD>(left));
	}
	return true;
}
}


// ID3D12Device5::RemoveDevice on NativeDevice (an ID3D12Device*): the device is removed for the whole process, so only a
// child process's test calls it (DirectStorageIoBackendTest's removed-device case). False when it has no ID3D12Device5.
FRT_CORE_API bool RemoveIoTestDevice (void* NativeDevice)
{
	ComPtr<ID3D12Device5> device;
	if (NativeDevice == nullptr
		|| FAILED(static_cast<ID3D12Device*>(NativeDevice)->QueryInterface(IID_PPV_ARGS(&device))))
	{
		return false;
	}
	device->RemoveDevice();
	return true;
}

// How long ReadBackIoTestTextureMip waits for its list, 10000 ms unless a test sets less (the retiring readback's own
// test, which must not spend 10 s). Declared by DirectStorageIoBackendTest alone.
FRT_CORE_API void SetIoTestReadBackTimeout (uint32 Milliseconds)
{
	ReadBackTimeoutMs.store(Milliseconds, std::memory_order_relaxed);
}


void* GetIoTestDevice (FString* OutError)
{
	return GetWarpDevice(OutError);   // D8's probe: DirectStorage 1.3.0 takes WARP for its memory-source GPU queues
}

bool IsIoTestDeviceHardware ()
{
	return false;
}

// The hardware adapter's device (an ID3D12Device*), for the *GpuTest* cases; null with the reason when there is none.
FRT_CORE_API void* GetHardwareIoTestDevice (FString* OutError)
{
	const SHardwareDevice& hardware = GetHardware();
	if (hardware.Device == nullptr)
	{
		SetError(OutError, hardware.Error);
	}
	return hardware.Device;
}

// A Width x Height RGBA8 (typeless) texture of MipCount mips on NativeDevice in COMMON, as CIoTestTexture makes it: an
// ID3D12Resource* the caller releases with ReleaseIoTestTexture; null with the reason.
FRT_CORE_API void* CreateIoTestTextureOn (
	void* NativeDevice,
	uint32 Width,
	uint32 Height,
	uint32 MipCount,
	FString* OutError)
{
	if (NativeDevice == nullptr || Width == 0u || Height == 0u || MipCount == 0u || MipCount > assets::MaxTextureMips)
	{
		SetError(
			OutError,
			FString::Format(
				"no texture of {}x{} with {} mips on {}", Width, Height, MipCount,
				NativeDevice != nullptr ? "the device" : "no device"));
		return nullptr;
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
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	ID3D12Resource* resource = nullptr;
	// A committed resource starts zero-filled, so a write that did not land reads back as zeros.
	const HRESULT hr = static_cast<ID3D12Device*>(NativeDevice)->CreateCommittedResource(
		&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resource));
	if (FAILED(hr))
	{
		SetError(
			OutError,
			FString::Format(
				"CreateCommittedResource of a {}x{} texture failed (0x{:08x})", Width, Height,
				static_cast<uint32>(hr)));
		return nullptr;
	}
	return resource;
}

FRT_CORE_API void ReleaseIoTestTexture (void* Texture)
{
	if (Texture != nullptr)
	{
		static_cast<ID3D12Resource*>(Texture)->Release();
	}
}


namespace
{
// A Bytes-byte buffer on Device's heap of HeapType in State: what a readback copies into (READBACK, COPY_DEST) and the
// buffer destination CIoTestBuffer makes (DEFAULT, COMMON). Null with the reason.
ComPtr<ID3D12Resource> CreateBuffer (
	ID3D12Device& Device,
	uint64 Bytes,
	D3D12_HEAP_TYPE HeapType,
	D3D12_RESOURCE_STATES State,
	FString& OutError)
{
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = HeapType;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = Bytes;
	desc.Height = 1u;
	desc.DepthOrArraySize = 1u;
	desc.MipLevels = 1u;
	desc.SampleDesc.Count = 1u;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ComPtr<ID3D12Resource> buffer;
	// A committed resource starts zero-filled, so a write that did not land reads back as zeros.
	const HRESULT hr =
		Device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, State, nullptr, IID_PPV_ARGS(&buffer));
	if (FAILED(hr))
	{
		OutError = FString::Format("a buffer of {} bytes could not be made (0x{:08x})", Bytes, static_cast<uint32>(hr));
		return nullptr;
	}
	return buffer;
}

/**
 * One readback of Resource on its device's readback queue: Readback (a READBACK buffer) is made for ReadbackBytes, the
 * queue waits for Fence (none: nothing to wait for), Record records the copy, and the list runs, at most
 * ReadBackTimeoutMs (10 s). The resource is in COMMON and goes back to it: the copy promotes it to COPY_SOURCE, and it
 * decays when the list completes. A readback past its timeout retires the device's readback queue (SCopyContext): it and
 * every later readback on the device fail until its list completes, so one stuck fence fails the tests that read back
 * instead of resetting an allocator in use or freeing a buffer the GPU still writes. What names it in that message.
 */
template <typename FRecord>
bool RunReadBack (
	ID3D12Resource& Resource,
	const platform::SNativeFence& Fence,
	uint64 ReadbackBytes,
	FStringView What,
	FRecord&& Record,
	ComPtr<ID3D12Resource>& OutReadback,
	FString* OutError)
{
	ComPtr<ID3D12Device> device;
	if (FAILED(Resource.GetDevice(IID_PPV_ARGS(&device))))
	{
		SetError(OutError, FString::Format("{} has no device", What));
		return false;
	}
	FString error;
	ComPtr<ID3D12Resource> readback =
		CreateBuffer(*device.Get(), ReadbackBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, error);
	if (readback == nullptr)
	{
		SetError(OutError, FString::Format("the readback buffer: {}", error));
		return false;
	}
	SCopyContext* context = GetCopyContext(device.Get(), error);
	if (context == nullptr)
	{
		SetError(OutError, std::move(error));
		return false;
	}
	const std::lock_guard lock(context->Mutex);
	if (!context->Retired.IsEmpty())
	{
		if (context->Fence->GetCompletedValue() < context->Value)
		{
			SetError(OutError, FString::Format("the device's readback queue is retired: {}", context->Retired));
			return false;
		}
		// The retiring readback's list completed after all (its fence was reached late): the queue serves again.
		context->Retired.Clear();
		context->Pending.clear();
	}
	HRESULT hr = S_OK;
	if (FAILED(hr = context->Allocator->Reset())
		|| FAILED(hr = context->List->Reset(context->Allocator.Get(), nullptr)))
	{
		SetError(OutError, FString::Format("the readback list could not be reset (0x{:08x})", static_cast<uint32>(hr)));
		return false;
	}
	if (Fence.Fence != nullptr)
	{
		context->Queue->Wait(static_cast<ID3D12Fence*>(Fence.Fence), Fence.Value);
	}
	Record(*context->List.Get(), *readback.Get());
	if (FAILED(hr = context->List->Close()))
	{
		SetError(
			OutError, FString::Format("the readback list could not be closed (0x{:08x})", static_cast<uint32>(hr)));
		return false;
	}
	ID3D12CommandList* lists[] = { context->List.Get() };
	context->Queue->ExecuteCommandLists(1u, lists);
	const uint64 value = ++context->Value;
	context->Queue->Signal(context->Fence.Get(), value);
	const uint32 timeoutMs = ReadBackTimeoutMs.load(std::memory_order_relaxed);
	if (!WaitForValue(*context, value, timeoutMs))
	{
		// The list may still run (its queue may wait for Fence for ever): what it uses stays alive, and the queue serves no
		// readback until it completed (see SCopyContext).
		context->Retired = FString::Format(
			"a readback of {} did not complete in {} ms (the fence it waited for: value {}, reached {}; "
			"device removed: 0x{:08x})",
			What, timeoutMs, Fence.Value,
			Fence.Fence != nullptr ? static_cast<ID3D12Fence*>(Fence.Fence)->GetCompletedValue() : 0u,
			static_cast<uint32>(device->GetDeviceRemovedReason()));
		context->Pending.push_back(readback);
		context->Pending.emplace_back(&Resource);
		SetError(OutError, FString(context->Retired));
		return false;
	}
	OutReadback = std::move(readback);
	return true;
}
}


/**
 * Mip of Texture (CreateIoTestTextureOn's) read back as tight rows through its device's readback queue, after that queue
 * waited for Fence (none: nothing to wait for), at most 10 s (RunReadBack, whose timeout retires the queue).
 */
FRT_CORE_API bool ReadBackIoTestTextureMip (
	void* Texture,
	uint32 Mip,
	const platform::SNativeFence& Fence,
	std::vector<uint8>& Out,
	FString* OutError)
{
	Out.clear();
	auto* const resource = static_cast<ID3D12Resource*>(Texture);
	if (resource == nullptr)
	{
		SetError(OutError, FString("no texture"));
		return false;
	}
	const D3D12_RESOURCE_DESC desc = resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || Mip >= desc.MipLevels)
	{
		SetError(OutError, FString::Format("no mip {} in a texture of {}", Mip, desc.MipLevels));
		return false;
	}
	ComPtr<ID3D12Device> device;
	if (FAILED(resource->GetDevice(IID_PPV_ARGS(&device))))
	{
		SetError(OutError, FString("the texture has no device"));
		return false;
	}
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {};
	UINT rows = 0u;
	UINT64 rowBytes = 0u;
	UINT64 total = 0u;
	device->GetCopyableFootprints(&desc, Mip, 1u, 0u, &layout, &rows, &rowBytes, &total);

	ComPtr<ID3D12Resource> readback;
	const auto record = [&] (ID3D12GraphicsCommandList& List, ID3D12Resource& Readback)
	{
		D3D12_TEXTURE_COPY_LOCATION source = {};
		source.pResource = resource;
		source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		source.SubresourceIndex = Mip;
		D3D12_TEXTURE_COPY_LOCATION destination = {};
		destination.pResource = &Readback;
		destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		destination.PlacedFootprint = layout;
		List.CopyTextureRegion(&destination, 0u, 0u, 0u, &source, nullptr);
	};
	if (!RunReadBack(*resource, Fence, total, FString::Format("mip {}", Mip), record, readback, OutError))
	{
		return false;
	}

	uint8* mapped = nullptr;
	if (FAILED(readback->Map(0u, nullptr, reinterpret_cast<void**>(&mapped))))
	{
		SetError(OutError, FString("the readback buffer could not be mapped"));
		return false;
	}
	Out.resize(static_cast<size_t>(rowBytes) * rows);
	for (UINT row = 0u; row < rows; ++row)
	{
		std::memcpy(
			Out.data() + static_cast<size_t>(row) * rowBytes,
			mapped + layout.Offset + static_cast<size_t>(row) * layout.Footprint.RowPitch,
			static_cast<size_t>(rowBytes));
	}
	const D3D12_RANGE nothingWritten = { 0u, 0u };
	readback->Unmap(0u, &nothingWritten);
	return true;
}

// A Bytes-byte buffer on NativeDevice (an ID3D12Device*), on the default heap in COMMON, zero-filled (committed), as
// CIoTestBuffer makes it: an ID3D12Resource* the caller releases with ReleaseIoTestBuffer; null with the reason.
FRT_CORE_API void* CreateIoTestBufferOn (void* NativeDevice, uint64 Bytes, FString* OutError)
{
	if (NativeDevice == nullptr || Bytes == 0u)
	{
		SetError(
			OutError,
			FString::Format(
				"no buffer of {} bytes on {}", Bytes, NativeDevice != nullptr ? "the device" : "no device"));
		return nullptr;
	}
	FString error;
	ComPtr<ID3D12Resource> buffer = CreateBuffer(
		*static_cast<ID3D12Device*>(NativeDevice), Bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, error);
	if (buffer == nullptr)
	{
		SetError(OutError, std::move(error));
		return nullptr;
	}
	return buffer.Detach();
}

FRT_CORE_API void ReleaseIoTestBuffer (void* Buffer)
{
	if (Buffer != nullptr)
	{
		static_cast<ID3D12Resource*>(Buffer)->Release();
	}
}

// Every byte of Buffer (CreateIoTestBufferOn's) read back through its device's readback queue, after that queue waited for
// Fence (none: nothing to wait for), at most 10 s (RunReadBack, whose timeout retires the queue).
FRT_CORE_API bool ReadBackIoTestBuffer (
	void* Buffer,
	const platform::SNativeFence& Fence,
	std::vector<uint8>& Out,
	FString* OutError)
{
	Out.clear();
	auto* const resource = static_cast<ID3D12Resource*>(Buffer);
	if (resource == nullptr)
	{
		SetError(OutError, FString("no buffer"));
		return false;
	}
	const D3D12_RESOURCE_DESC desc = resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
	{
		SetError(OutError, FString("a resource that is no buffer"));
		return false;
	}
	ComPtr<ID3D12Resource> readback;
	const auto record = [&] (ID3D12GraphicsCommandList& List, ID3D12Resource& Readback)
	{
		List.CopyBufferRegion(&Readback, 0u, resource, 0u, desc.Width);
	};
	if (!RunReadBack(
		*resource, Fence, desc.Width, FString::Format("a buffer of {} bytes", desc.Width), record, readback, OutError))
	{
		return false;
	}
	uint8* mapped = nullptr;
	if (FAILED(readback->Map(0u, nullptr, reinterpret_cast<void**>(&mapped))))
	{
		SetError(OutError, FString("the readback buffer could not be mapped"));
		return false;
	}
	Out.assign(mapped, mapped + desc.Width);
	const D3D12_RANGE nothingWritten = { 0u, 0u };
	readback->Unmap(0u, &nothingWritten);
	return true;
}

// The value a native fence (an ID3D12Fence*, as platform::SNativeFence holds it) has reached; 0 for none.
FRT_CORE_API uint64 GetNativeFenceCompletedValue (const platform::SNativeFence& Fence)
{
	return Fence.Fence != nullptr ? static_cast<ID3D12Fence*>(Fence.Fence)->GetCompletedValue() : 0u;
}


struct CIoTestTexture::SImpl
{
	void* Resource = nullptr;   // an ID3D12Resource* on GetIoTestDevice()
};


CIoTestTexture::CIoTestTexture (uint32 Width, uint32 Height, uint32 MipCount)
	: Impl(std::make_unique<SImpl>())
{
	Impl->Resource = CreateIoTestTextureOn(GetIoTestDevice(), Width, Height, MipCount, nullptr);
}

CIoTestTexture::~CIoTestTexture ()
{
	ReleaseIoTestTexture(Impl->Resource);
}

bool CIoTestTexture::IsValid () const noexcept
{
	return Impl->Resource != nullptr;
}

void* CIoTestTexture::GetNative () const noexcept
{
	return Impl->Resource;
}

bool CIoTestTexture::ReadBackMip (
	uint32 Mip,
	const platform::SNativeFence& Fence,
	std::vector<uint8>& Out,
	FString* OutError)
{
	return ReadBackIoTestTextureMip(Impl->Resource, Mip, Fence, Out, OutError);
}


// ---- The buffer half (M9a decision 27, piece D9) ----


struct CIoTestBuffer::SImpl
{
	uint64 Bytes = 0u;
	void* Resource = nullptr;   // an ID3D12Resource* buffer on GetIoTestDevice(), or null
};


CIoTestBuffer::CIoTestBuffer (uint64 Bytes)
	: Impl(std::make_unique<SImpl>())
{
	Impl->Bytes = Bytes;
	Impl->Resource = CreateIoTestBufferOn(GetIoTestDevice(), Bytes, nullptr);
}

CIoTestBuffer::~CIoTestBuffer ()
{
	ReleaseIoTestBuffer(Impl->Resource);
}

bool CIoTestBuffer::IsValid () const noexcept
{
	return Impl->Resource != nullptr;
}

void* CIoTestBuffer::GetNative () const noexcept
{
	return Impl->Resource;
}

uint64 CIoTestBuffer::GetSize () const noexcept
{
	return Impl->Bytes;
}

bool CIoTestBuffer::ReadBack (const platform::SNativeFence& Fence, std::vector<uint8>& Out, FString* OutError)
{
	return ReadBackIoTestBuffer(Impl->Resource, Fence, Out, OutError);
}
}

#endif
