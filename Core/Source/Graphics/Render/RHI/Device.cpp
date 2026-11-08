#include "Graphics/Render/RHI/Device.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

#include <nvrhi/d3d12.h>

#include "Log/Log.h"
#include "Graphics/Render/RHI/PortConversions.h"


namespace frt::graphics::rhi
{
namespace
{
const D3D12_HEAP_PROPERTIES& HeapProps (D3D12_HEAP_TYPE Type)
{
	static D3D12_HEAP_PROPERTIES props[4] = {};
	static bool bInit = false;
	if (!bInit)
	{
		for (uint32 i = 0; i < 4; ++i)
		{
			props[i].Type = static_cast<D3D12_HEAP_TYPE>(i + 1);
			props[i].CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
			props[i].MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
			props[i].CreationNodeMask = 1;
			props[i].VisibleNodeMask = 1;
		}
		bInit = true;
	}
	return props[static_cast<uint32>(Type) - 1];
}

// The bindless table's slots (brief 2.7, Q2): half of nvrhi's shader-visible heap of 131072 (the backend's
// shaderResourceViewHeapSize), so the heap never grows.
constexpr uint32 kBindlessCapacity = 65536u;

// The D3D12 list nvrhi opened under CommandList (the validation layer forwards getNativeObject):
// CBarrierBatch::Flush records D3D12 on it until W3 (brief 4.13). Unlike CRenderContext::Native it
// leaves the frame's native-dirty flag alone: barriers change none of the state nvrhi caches on the
// list (pipelines, root arguments, descriptor heaps).
ID3D12GraphicsCommandList* GetNativeList (nvrhi::ICommandList* CommandList)
{
	return CommandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList);
}

FStringView DebugName (const nvrhi::TextureDesc& Desc) { return FStringView(Desc.debugName.c_str(), Desc.debugName.size()); }
FStringView DebugName (const nvrhi::BufferDesc& Desc) { return FStringView(Desc.debugName.c_str(), Desc.debugName.size()); }
}


// ---------------------------------------------------------------------------------------------
// CLiveNvrhiObjects
// ---------------------------------------------------------------------------------------------

void CLiveNvrhiObjects::Add (nvrhi::IResource* Object, FStringView Kind, FStringView Name)
{
	if (!Object)
	{
		return;
	}
	SEntry entry;
	entry.Object = Object;
	entry.Description = FString::Format("{} '{}'", Kind, Name);
	std::lock_guard lock(Mutex);
	Entries.push_back(std::move(entry));
}

void CLiveNvrhiObjects::Sweep ()
{
	// Pass after pass, until one releases nothing: an object a pass releases may have held the only other reference to
	// another listed object (a framebuffer holds its textures), which this list alone holds after that.
	for (;;)
	{
		// Released after the lock, at the end of the pass: each is the object's last reference.
		std::vector<nvrhi::RefCountPtr<nvrhi::IResource>> released;
		{
			std::lock_guard lock(Mutex);
			size_t kept = 0u;
			for (size_t i = 0; i < Entries.size(); ++i)
			{
				// The count this probe's Release returns is 1 when only this list still holds the object. Nothing can
				// take a new reference to it then: that would need a holder.
				Entries[i].Object->AddRef();
				if (Entries[i].Object->Release() == 1u)
				{
					released.push_back(std::move(Entries[i].Object));
					continue;
				}
				if (kept != i)
				{
					Entries[kept] = std::move(Entries[i]);
				}
				++kept;
			}
			Entries.resize(kept);
		}
		if (released.empty())
		{
			return;
		}
	}
}

uint32 CLiveNvrhiObjects::ReportAndRelease ()
{
	Sweep();
	std::vector<SEntry> live;
	{
		std::lock_guard lock(Mutex);
		live.swap(Entries);
	}
	if (!live.empty())
	{
		FString names;
		for (const SEntry& entry : live)
		{
			names += names.IsEmpty() ? FStringView() : FStringView(", ");
			names += entry.Description;
		}
		log::Error("rhi", "error: {} nvrhi object(s) outlive nvrhi's device, which their destructors still use: {}", live.size(), names);
	}
	return static_cast<uint32>(live.size());
}


uint32 GetFormatBytesPerPixel (DXGI_FORMAT Format)
{
	switch (Format)
	{
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_UINT:
		case DXGI_FORMAT_R32G32B32A32_TYPELESS:
			return 16u;
		case DXGI_FORMAT_R32G32B32_FLOAT:
			return 12u;
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_UNORM:
		case DXGI_FORMAT_R16G16B16A16_TYPELESS:
		case DXGI_FORMAT_R32G32_FLOAT:
		case DXGI_FORMAT_R32G32_UINT:
			return 8u;
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R11G11B10_FLOAT:
		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R16G16_UNORM:
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R32_UINT:
		case DXGI_FORMAT_D32_FLOAT:
			return 4u;
		case DXGI_FORMAT_R8G8_UNORM:
		case DXGI_FORMAT_R16_FLOAT:
		case DXGI_FORMAT_R16_UNORM:
			return 2u;
		case DXGI_FORMAT_R8_UNORM:
			return 1u;
		default:
			return 0u;
	}
}

uint32 ComputeMipCount (uint32 Width, uint32 Height)
{
	uint32 levels = 1u;
	uint32 size = (std::max)(Width, Height);
	while (size > 1u)
	{
		size >>= 1u;
		++levels;
	}
	return levels;
}


// ---------------------------------------------------------------------------------------------
// CUploadRing
// ---------------------------------------------------------------------------------------------

void CUploadRing::Init (ID3D12Device* Device, uint64 InBytesPerFrame)
{
	BytesPerFrame = InBytesPerFrame;
	for (uint32 i = 0; i < MaxFramesInFlight; ++i)
	{
		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = BytesPerFrame;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		THROW_IF_FAILED(Device->CreateCommittedResource(
			&HeapProps(D3D12_HEAP_TYPE_UPLOAD), D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&Buffers[i])));
		SetDebugName(Buffers[i].Get(), "UploadRing");
		const D3D12_RANGE noRead = { 0, 0 };
		THROW_IF_FAILED(Buffers[i]->Map(0, &noRead, reinterpret_cast<void**>(&Mapped[i])));
	}
	Cursor = 0u;
	FrameSlot = 0u;
}

void CUploadRing::Shutdown ()
{
	for (uint32 i = 0; i < MaxFramesInFlight; ++i)
	{
		if (Buffers[i])
		{
			Buffers[i]->Unmap(0, nullptr);
		}
		Buffers[i].Reset();
		Mapped[i] = nullptr;
	}
}

void CUploadRing::BeginFrame (uint32 InFrameSlot)
{
	FrameSlot = InFrameSlot;
	Cursor = 0u;
}

SUploadAllocation CUploadRing::Allocate (uint64 Size, uint64 Alignment)
{
	std::lock_guard lock(Mutex);
	const uint64 offset = AlignUp(Cursor, Alignment);
	if (offset + Size > BytesPerFrame)
	{
		frt_assert(false);
		throw std::runtime_error("Upload ring exhausted for this frame");
	}
	Cursor = offset + Size;

	SUploadAllocation result;
	result.Cpu = Mapped[FrameSlot] + offset;
	result.Gpu = Buffers[FrameSlot]->GetGPUVirtualAddress() + offset;
	result.Resource = Buffers[FrameSlot].Get();
	result.Offset = offset;
	result.Size = Size;
	return result;
}


// ---------------------------------------------------------------------------------------------
// CBarrierBatch
// ---------------------------------------------------------------------------------------------

void CBarrierBatch::Transition (SGpuTexture& Texture, D3D12_RESOURCE_STATES After)
{
	if (!Texture.Resource || Texture.State == After)
	{
		return;
	}
	Transition(Texture.Resource.Get(), Texture.State, After);
	Texture.State = After;
}

void CBarrierBatch::Transition (SGpuBuffer& Buffer, D3D12_RESOURCE_STATES After)
{
	if (!Buffer.Resource || Buffer.State == After)
	{
		return;
	}
	Transition(Buffer.Resource.Get(), Buffer.State, After);
	Buffer.State = After;
}

void CBarrierBatch::Transition (
	ID3D12Resource* Resource,
	D3D12_RESOURCE_STATES Before,
	D3D12_RESOURCE_STATES After,
	uint32 Subresource)
{
	if (!Resource || Before == After)
	{
		return;
	}
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = Resource;
	barrier.Transition.Subresource = Subresource;
	barrier.Transition.StateBefore = Before;
	barrier.Transition.StateAfter = After;
	Barriers.push_back(barrier);
}

void CBarrierBatch::Uav (const SGpuTexture& Texture)
{
	Uav(Texture.Resource.Get());
}

void CBarrierBatch::Uav (const SGpuBuffer& Buffer)
{
	Uav(Buffer.Resource.Get());
}

void CBarrierBatch::Uav (ID3D12Resource* Resource)
{
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barrier.UAV.pResource = Resource;
	Barriers.push_back(barrier);
}

void CBarrierBatch::Flush (nvrhi::ICommandList* CommandList)
{
	if (!Barriers.empty())
	{
		GetNativeList(CommandList)->ResourceBarrier(static_cast<UINT>(Barriers.size()), Barriers.data());
		Barriers.clear();
	}
}


// ---------------------------------------------------------------------------------------------
// CDevice
// ---------------------------------------------------------------------------------------------

void CDevice::Init (nvrhi::IDevice* InNvrhiDevice, const SDeviceCaps& InCaps, CLiveNvrhiObjects& InLiveObjects)
{
	NvrhiDevice = InNvrhiDevice;
	LiveObjects = &InLiveObjects;
	// The D3D12 device under nvrhi's (the validation layer forwards getNativeObject), for the RTVs and DSVs, the upload
	// ring and the interim native users. The backend holds it, so no reference is kept here.
	ID3D12Device* device = NvrhiDevice->getNativeObject(nvrhi::ObjectTypes::D3D12_Device);
	ComPtr<ID3D12Device5> device5;
	THROW_IF_FAILED(device->QueryInterface(IID_PPV_ARGS(&device5)));
	Device = device5.Get();
	// nvrhi's D3D12 device, through the native-object route the validation layer forwards (N14).
	NativeNvrhiDevice = NvrhiDevice->getNativeObject(nvrhi::ObjectTypes::Nvrhi_D3D12_Device);
	frt_assert(NativeNvrhiDevice);
	Caps = InCaps;

	// The bindless table before anything else takes a descriptor of nvrhi's shader-visible heap: device creation and
	// the frame list take none, so the table starts at heap index 0 (R29), which Init checks.
	Bindless.Init(NvrhiDevice, kBindlessCapacity,
		NativeNvrhiDevice->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::ShaderResourceView));
	LiveObjects->Add(Bindless.GetTable(), "descriptor table", "Bindless");
	RtvHeap.Init(Device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 256u);
	DsvHeap.Init(Device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 64u);
	UploadRing.Init(Device, 64ull * 1024ull * 1024ull);
}

void CDevice::Shutdown ()
{
	// Everything deferred, nvrhi's objects and slots included: the GPU is idle (brief 6.1 step 5). Then the table,
	// then what else this holds.
	ProcessDeferredReleases(~0ull);
	Bindless.Shutdown();
	UploadRing.Shutdown();
	DsvHeap.Shutdown();
	RtvHeap.Shutdown();
	LiveObjects = nullptr;
	NativeNvrhiDevice = nullptr;
	NvrhiDevice = nullptr;
}

void CDevice::GetNativeShaderVisibleHeaps (ID3D12DescriptorHeap* (&OutHeaps)[2]) const
{
	OutHeaps[0] = NativeNvrhiDevice->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::ShaderResourceView)->getShaderVisibleHeap();
	OutHeaps[1] = NativeNvrhiDevice->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::Sampler)->getShaderVisibleHeap();
}

void CDevice::BeginFrame (uint32 FrameSlot, uint64 SubmissionFenceValue)
{
	SubmissionFence = SubmissionFenceValue;
	UploadRing.BeginFrame(FrameSlot);
}

void CDevice::ProcessDeferredReleases (uint64 CompletedFenceValue)
{
	{
		std::lock_guard lock(ReleaseMutex);
		while (!PendingReleases.empty() && PendingReleases.front().FenceValue <= CompletedFenceValue)
		{
			PendingReleases.pop_front();
		}
		while (!PendingDescriptors.empty() && PendingDescriptors.front().FenceValue <= CompletedFenceValue)
		{
			const SPendingDescriptor& entry = PendingDescriptors.front();
			switch (entry.Heap)
			{
				case 0: Bindless.Free(entry.Index); break;
				case 1: RtvHeap.Free(entry.Index); break;
				case 2: DsvHeap.Free(entry.Index); break;
				default: break;
			}
			PendingDescriptors.pop_front();
		}
	}
	// The nvrhi objects just retired are held by the live-object guard alone now: it lets go of them here, so they are
	// destroyed at this point, as before the guard.
	if (LiveObjects)
	{
		LiveObjects->Sweep();
	}
}

void CDevice::DeferRelease (ComPtr<IUnknown> Object)
{
	if (!Object)
	{
		return;
	}
	std::lock_guard lock(ReleaseMutex);
	PendingReleases.push_back({ SubmissionFence, std::move(Object) });
}

void CDevice::DeferRelease (ComPtr<ID3D12Resource> Resource)
{
	ComPtr<IUnknown> unknown;
	if (Resource)
	{
		Resource.As(&unknown);
	}
	DeferRelease(std::move(unknown));
}

void CDevice::DeferRelease (nvrhi::IResource* Object)
{
	if (!Object)
	{
		return;
	}
	std::lock_guard lock(ReleaseMutex);
	SPendingRelease& entry = PendingReleases.emplace_back();
	entry.FenceValue = SubmissionFence;
	entry.NvrhiObject = Object;
}

void CDevice::DeferFreeDescriptor (uint32 BindlessIndex)
{
	if (BindlessIndex == InvalidDescriptorIndex)
	{
		return;
	}
	std::lock_guard lock(ReleaseMutex);
	PendingDescriptors.push_back({ SubmissionFence, BindlessIndex, 0u });
}

void CDevice::DeferFreeRtv (uint32 Index)
{
	if (Index == InvalidDescriptorIndex)
	{
		return;
	}
	std::lock_guard lock(ReleaseMutex);
	PendingDescriptors.push_back({ SubmissionFence, Index, 1u });
}

void CDevice::DeferFreeDsv (uint32 Index)
{
	if (Index == InvalidDescriptorIndex)
	{
		return;
	}
	std::lock_guard lock(ReleaseMutex);
	PendingDescriptors.push_back({ SubmissionFence, Index, 2u });
}

void CDevice::Destroy (SGpuBuffer& Buffer)
{
	if (Buffer.Mapped && Buffer.Buffer)
	{
		NvrhiDevice->unmapBuffer(Buffer.Buffer.Get());
	}
	DeferFreeDescriptor(Buffer.Srv);
	DeferFreeDescriptor(Buffer.Uav);
	// nvrhi's object holds the D3D12 resource, so the interim mirror goes now and the resource with the object.
	DeferRelease(Buffer.Buffer.Get());
	Buffer = {};
}

void CDevice::Destroy (SGpuTexture& Texture)
{
	DeferFreeDescriptor(Texture.Srv);
	for (uint32 mip = 0; mip < MaxTextureMips; ++mip)
	{
		DeferFreeDescriptor(Texture.MipUavs[mip]);
	}
	DeferFreeRtv(Texture.Rtv);
	DeferFreeDsv(Texture.Dsv);
	DeferRelease(Texture.Texture.Get());
	Texture = {};
}

SGpuBuffer CDevice::CreateBuffer (const nvrhi::BufferDesc& Desc, const SBufferViews& Views)
{
	frt_assert(Desc.byteSize > 0u);
	// The engine owns resource states (section 2.6): nvrhi never moves an engine resource on its own.
	frt_assert(!Desc.keepInitialState);
	// An acceleration structure is bound as the root SRV t0, never through the bindless heap.
	frt_assert(!Desc.isAccelStructStorage || (Views.Srv == EBufferViewKind::None && Views.Uav == EBufferViewKind::None));
	frt_assert(Views.Uav == EBufferViewKind::None || Desc.canHaveUAVs);
	frt_assert((Views.Srv != EBufferViewKind::Raw && Views.Uav != EBufferViewKind::Raw) || Desc.canHaveRawViews);

	// The allocation is 16-byte aligned; the views and copies cover the requested size (R12).
	nvrhi::BufferDesc allocation = Desc;
	allocation.byteSize = AlignUp(Desc.byteSize, 16u);
	SGpuBuffer buffer;
	buffer.Buffer = NvrhiDevice->createBuffer(allocation);
	if (!buffer.Buffer)
	{
		// nvrhi has logged why, as "[nvrhi] error: ...".
		throw std::runtime_error("nvrhi: a buffer could not be created");
	}
	LiveObjects->Add(buffer.Buffer.Get(), "buffer", DebugName(Desc));
	buffer.Resource = static_cast<ID3D12Resource*>(buffer.Buffer->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource));
	buffer.Size = Desc.byteSize;
	buffer.Stride = Desc.structStride;
	// What nvrhi created it in: COMMON or RAYTRACING_ACCELERATION_STRUCTURE on the default heap, COPY_DEST on the
	// readback heap, GENERIC_READ on the upload heap (d3d12-buffer.cpp:117-134).
	buffer.State = port::GetCreationState(Desc);

	if (Desc.cpuAccess != nvrhi::CpuAccessMode::None)
	{
		// Once, here, before any copy: mapBuffer waits for the buffer's last use once an nvrhi copy has set it
		// (d3d12-buffer.cpp:271-279), and a readback buffer is read every frame.
		buffer.Mapped = static_cast<uint8*>(NvrhiDevice->mapBuffer(buffer.Buffer.Get(), Desc.cpuAccess));
		if (!buffer.Mapped)
		{
			throw std::runtime_error("nvrhi: a CPU-visible buffer could not be mapped");
		}
	}

	// The views cover the requested size, not the aligned allocation nvrhi's description holds (R12): nvrhi resolves
	// the range against that allocation, which is at least as large, so a raw view has byteSize / 4 elements and a
	// structured one byteSize / structStride, from element 0 (d3d12-buffer.cpp createSRV and createUAV).
	const nvrhi::BufferRange range(0u, Desc.byteSize);
	if (Views.Srv != EBufferViewKind::None)
	{
		buffer.Srv = Bindless.Allocate();
		Bindless.Write(buffer.Srv, Views.Srv == EBufferViewKind::Raw
			? nvrhi::BindingSetItem::RawBuffer_SRV(buffer.Srv, buffer.Buffer, range)
			: nvrhi::BindingSetItem::StructuredBuffer_SRV(buffer.Srv, buffer.Buffer, nvrhi::Format::UNKNOWN, range));
	}
	if (Views.Uav != EBufferViewKind::None)
	{
		buffer.Uav = Bindless.Allocate();
		Bindless.Write(buffer.Uav, Views.Uav == EBufferViewKind::Raw
			? nvrhi::BindingSetItem::RawBuffer_UAV(buffer.Uav, buffer.Buffer, range)
			: nvrhi::BindingSetItem::StructuredBuffer_UAV(buffer.Uav, buffer.Buffer, nvrhi::Format::UNKNOWN, range));
	}
	return buffer;
}

SGpuBuffer CDevice::CreateBuffer (const SBufferDesc& Desc)
{
	frt_assert(Desc.Size > 0u);
	// Per-frame data comes from the upload ring and uploads go through the frame list's upload pool, so a
	// buffer lives in GPU memory or is a readback target.
	frt_assert(Desc.HeapType == D3D12_HEAP_TYPE_DEFAULT || Desc.HeapType == D3D12_HEAP_TYPE_READBACK);
	SBufferViews views;
	const nvrhi::BufferDesc desc = port::ToNvrhiBufferDesc(Desc, views);
	SGpuBuffer buffer = CreateBuffer(desc, views);
#if FRT_BUILD_DEBUG
	port::CheckCreatedResource(buffer.Resource.Get(), Desc, desc);
	// Today's code recorded the state the runtime creates a buffer in: COPY_DEST on the readback heap,
	// RAYTRACING_ACCELERATION_STRUCTURE for a structure, COMMON otherwise.
	frt_assert(buffer.State == (Desc.HeapType == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST
		: (Desc.bAccelerationStructure ? D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE : D3D12_RESOURCE_STATE_COMMON)));
#endif
	return buffer;
}

nvrhi::Format CDevice::GetSrvFormat (const nvrhi::TextureDesc& Desc, const STextureViews& Views)
{
	const nvrhi::Format format = Views.SrvFormat != nvrhi::Format::UNKNOWN ? Views.SrvFormat : Desc.format;
	// A depth texture is read through its typed colour format, as its R32_TYPELESS resource allows.
	return format == nvrhi::Format::D32 ? nvrhi::Format::R32_FLOAT : format;
}

SGpuTexture CDevice::CreateTexture (const nvrhi::TextureDesc& Desc, const STextureViews& Views)
{
	// The engine owns resource states (section 2.6): nvrhi never moves an engine resource on its own.
	frt_assert(!Desc.keepInitialState);
	const bool b3D = Desc.dimension == nvrhi::TextureDimension::Texture3D;
	// The dimensions the engine creates, and the only ones the RTV and DSV below and DepthOrArraySize describe.
	frt_assert(b3D || Desc.dimension == nvrhi::TextureDimension::Texture2DArray || Desc.dimension == nvrhi::TextureDimension::Texture2D);
	const bool bDepth = nvrhi::getFormatInfo(Desc.format).hasDepth;

	SGpuTexture texture;
	texture.Texture = NvrhiDevice->createTexture(Desc);
	if (!texture.Texture)
	{
		// nvrhi has logged why, as "[nvrhi] error: ...".
		throw std::runtime_error("nvrhi: a texture could not be created");
	}
	LiveObjects->Add(texture.Texture.Get(), "texture", DebugName(Desc));
	texture.Resource = static_cast<ID3D12Resource*>(texture.Texture->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource));
	ID3D12Resource* const resource = texture.Resource.Get();
	// The resource's own format: typeless for a typeless texture (d3d12-texture.cpp:243).
	texture.Format = resource->GetDesc().Format;
	texture.Width = Desc.width;
	texture.Height = Desc.height;
	texture.DepthOrArraySize = static_cast<uint16>(b3D ? Desc.depth : Desc.arraySize);
	texture.MipLevels = static_cast<uint16>(Desc.mipLevels);
	// What nvrhi created it in (d3d12-texture.cpp:344, 386-392).
	texture.State = port::GetCreationState(Desc);

	// The views nvrhi writes from the texture's own description, at the dimension it was created with: an SRV over
	// every mip and array slice, from mip 0, and per mip a UAV over every array slice, or for a 3D texture over its
	// whole depth (d3d12-texture.cpp createSRV and createUAV), each in its format's typed view format (convertFormat).
	if (Desc.isShaderResource)
	{
		texture.Srv = Bindless.Allocate();
		Bindless.Write(texture.Srv, nvrhi::BindingSetItem::Texture_SRV(texture.Srv, texture.Texture, GetSrvFormat(Desc, Views),
			nvrhi::AllSubresources));
	}

	if (Desc.isUAV)
	{
		const uint32 mipCount = (std::min<uint32>)(Desc.mipLevels, MaxTextureMips);
		for (uint32 mip = 0; mip < mipCount; ++mip)
		{
			const uint32 slot = Bindless.Allocate();
			Bindless.Write(slot, nvrhi::BindingSetItem::Texture_UAV(slot, texture.Texture, Desc.format,
				nvrhi::TextureSubresourceSet(mip, 1u, 0u, nvrhi::TextureSubresourceSet::AllArraySlices)));
			texture.MipUavs[mip] = slot;
		}
		texture.Uav = texture.MipUavs[0];
	}

	if (Desc.isRenderTarget && !bDepth)
	{
		texture.Rtv = RtvHeap.Allocate();
		D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
		rtv.Format = port::ToDxgiViewFormat(Desc.format);
		rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
		Device->CreateRenderTargetView(resource, &rtv, RtvHeap.GetCpuHandle(texture.Rtv));
	}

	if (Desc.isRenderTarget && bDepth)
	{
		texture.Dsv = DsvHeap.Allocate();
		D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
		dsv.Format = port::ToDxgiDepthFormat(Desc.format);
		dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		Device->CreateDepthStencilView(resource, &dsv, DsvHeap.GetCpuHandle(texture.Dsv));
	}

	return texture;
}

SGpuTexture CDevice::CreateTexture (const STextureDesc& Desc)
{
	STextureViews views;
	const nvrhi::TextureDesc desc = port::ToNvrhiTextureDesc(Desc, views);
	SGpuTexture texture = CreateTexture(desc, views);
#if FRT_BUILD_DEBUG
	port::CheckCreatedResource(texture.Resource.Get(), Desc, desc, views);
	frt_assert(texture.State == Desc.InitialState && texture.Format == Desc.Format);
#endif
	return texture;
}

void CDevice::UploadBuffer (
	nvrhi::ICommandList* CommandList,
	SGpuBuffer& Destination,
	const void* Data,
	uint64 Size,
	uint64 DestinationOffset,
	D3D12_RESOURCE_STATES FinalState)
{
	frt_assert(Destination.Buffer);
	if (Size == 0u)
	{
		return;
	}
	// writeBuffer copies the data into the list's upload pool before it returns, so a temporary of zeros lives long
	// enough (R23).
	std::vector<uint8> zeros;
	if (!Data)
	{
		zeros.assign(static_cast<size_t>(Size), 0u);
		Data = zeros.data();
	}

	CBarrierBatch barriers;
	barriers.Transition(Destination, D3D12_RESOURCE_STATE_COPY_DEST);
	barriers.Flush(CommandList);
	// With automatic barriers off nvrhi adds no barrier of its own: the copy is the one CopyBufferRegion into the
	// destination at DestinationOffset, from a suballocation of its upload pool (d3d12-buffer.cpp writeBuffer).
	CommandList->writeBuffer(Destination.Buffer, Data, static_cast<size_t>(Size), DestinationOffset);
	barriers.Transition(Destination, FinalState);
	barriers.Flush(CommandList);
}

void CDevice::UploadTexture (
	nvrhi::ICommandList* CommandList,
	SGpuTexture& Destination,
	const void* const* MipData,
	uint32 MipCount,
	D3D12_RESOURCE_STATES FinalState)
{
	frt_assert(Destination.Texture);
	// The rows are tight 4-byte texels (Q13): the textures streaming uploads are RGBA8.
	frt_assert(nvrhi::getFormatInfo(Destination.Texture->getDesc().format).bytesPerBlock == 4u &&
		nvrhi::getFormatInfo(Destination.Texture->getDesc().format).blockSize == 1u);
	MipCount = (std::min<uint32>)(MipCount, MaxTextureMips);

	CBarrierBatch barriers;
	barriers.Transition(Destination, D3D12_RESOURCE_STATE_COPY_DEST);
	barriers.Flush(CommandList);
	// One CopyTextureRegion per mip, into subresource mip of array slice 0, from a footprint nvrhi takes from the
	// resource (GetCopyableFootprints: the row pitch aligned to 256, as before). Each row copied is min(row pitch,
	// the footprint's row size) bytes, which with a tight pitch is the whole row (d3d12-texture.cpp writeTexture; W0c
	// check 3 found this upload byte-identical to the footprint upload it replaces).
	for (uint32 mip = 0; mip < MipCount; ++mip)
	{
		const size_t rowPitch = static_cast<size_t>((std::max)(Destination.Width >> mip, 1u)) * 4u;
		CommandList->writeTexture(Destination.Texture, 0u, mip, MipData[mip], rowPitch, 0u);
	}
	barriers.Transition(Destination, FinalState);
	barriers.Flush(CommandList);
}
}
