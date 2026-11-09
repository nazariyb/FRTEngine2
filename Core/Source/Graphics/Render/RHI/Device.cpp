#include "Graphics/Render/RHI/Device.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

#include <nvrhi/d3d12.h>

#include "Log/Log.h"
#include "Graphics/Render/RHI/PortConversions.h"
#include "Graphics/Render/RHI/PortSwitches.h"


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
// CBarrierBatch::Flush's native path, FRT_PORT_NATIVE_BARRIERS=1's, records D3D12 on it until W11
// (brief 4.13). Unlike CRenderContext::Native it leaves the frame's native-dirty flag alone: barriers
// change none of the state nvrhi caches on the list (pipelines, root arguments, descriptor heaps).
ID3D12GraphicsCommandList* GetNativeList (nvrhi::ICommandList* CommandList)
{
	return CommandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList);
}

FStringView DebugName (const nvrhi::TextureDesc& Desc) { return FStringView(Desc.debugName.c_str(), Desc.debugName.size()); }
FStringView DebugName (const nvrhi::BufferDesc& Desc) { return FStringView(Desc.debugName.c_str(), Desc.debugName.size()); }

// The D3D12 resource under a barrier request's nvrhi texture, buffer or acceleration structure, as nvrhi holds it (its
// validation layer wraps no texture or buffer, and its structure wrapper forwards getNativeObject), for CBarrierBatch's
// native path and the barrier log's names, interim until W11. A structure's is its data buffer's resource
// (d3d12-raytracing.cpp:469-475; validation-backend.h:138), named after the structure's debugName (:910). It comes from
// nvrhi, not from SGpu*::Resource, the mirror W8 deletes. Null for a request on no resource.
ID3D12Resource* GetNativeResource (nvrhi::ITexture* Texture, nvrhi::IBuffer* Buffer, nvrhi::rt::IAccelStruct* AccelStruct)
{
	nvrhi::IResource* const resource = Texture ? static_cast<nvrhi::IResource*>(Texture)
		: Buffer ? static_cast<nvrhi::IResource*>(Buffer) : static_cast<nvrhi::IResource*>(AccelStruct);
	return resource ? static_cast<ID3D12Resource*>(resource->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource)) : nullptr;
}

// A UAV barrier asked for a texture or buffer that does not exist. The replay has no resource to pass to nvrhi, whose
// tracker cannot express D3D12's UAV barrier over every UAV access, while the native path emits that barrier. No call
// site asks for one; Uav's state assertion fails it in Debug and Development, and this line in every configuration
// (frt_assert compiles out of Release), so a gate fails on it there too.
void ReportUavWithoutResource (FStringView Kind)
{
	log::Error("rhi", "error: a UAV barrier was recorded for a {} that does not exist, which the replay into nvrhi's "
		"tracker cannot pass on", Kind);
}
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

void CBarrierBatch::Transition (SGpuTexture& Texture, nvrhi::ResourceStates After)
{
	// nvrhi's handle and the interim D3D12 mirror are set and cleared together (CDevice::CreateTexture and Destroy, the
	// backend's back buffers), so testing the handle skips exactly what testing the mirror skipped. This assertion and
	// the buffer's are the batch's only use of the mirror: W8 deletes them with it.
	frt_assert((Texture.Texture != nullptr) == (Texture.Resource != nullptr));
	if (!Texture.Texture || Texture.State == After)
	{
		return;
	}
	// Two engine states are two D3D12 states (port::ToNvrhiStates), so a transition is one in D3D12 too: nvrhi's commit
	// emits none between two nvrhi states of one D3D12 state (d3d12-state-tracking.cpp:233-235), the native path an
	// empty one.
	frt_assert(port::ToD3D12States(Texture.State) != port::ToD3D12States(After));
	SRequest request;
	request.Texture = Texture.Texture.Get();
	request.Before = Texture.State;
	request.After = After;
	Record(request);
	Texture.State = After;
}

void CBarrierBatch::Transition (SGpuBuffer& Buffer, nvrhi::ResourceStates After)
{
	frt_assert((Buffer.Buffer != nullptr) == (Buffer.Resource != nullptr));
	if (!Buffer.Buffer || Buffer.State == After)
	{
		return;
	}
	// As for a texture; and what the replay could not pass on, which the engine never asks: a CPU-visible buffer's state
	// change, which nvrhi's tracker ignores (state-tracking.cpp:284-288), and a transition to or from an acceleration
	// structure's state, which nvrhi's commit never emits (d3d12-state-tracking.cpp:271-273). A structure is no engine
	// buffer: it is an nvrhi object, whose bracket has its own Transition.
	frt_assert(port::ToD3D12States(Buffer.State) != port::ToD3D12States(After));
	frt_assert(Buffer.Buffer->getDesc().cpuAccess == nvrhi::CpuAccessMode::None);
	frt_assert(((port::ToD3D12States(Buffer.State) | port::ToD3D12States(After)) & D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) == 0);
	SRequest request;
	request.Buffer = Buffer.Buffer.Get();
	request.Before = Buffer.State;
	request.After = After;
	Record(request);
	Buffer.State = After;
}

void CBarrierBatch::Transition (SGpuTexture& Texture, D3D12_RESOURCE_STATES After)
{
	Transition(Texture, port::ToNvrhiStates(After));
}

void CBarrierBatch::Transition (SGpuBuffer& Buffer, D3D12_RESOURCE_STATES After)
{
	Transition(Buffer, port::ToNvrhiStates(After));
}

void CBarrierBatch::Uav (const SGpuTexture& Texture)
{
	if (!Texture.Texture)
	{
		ReportUavWithoutResource("texture");
	}
	// Brief 2.6: a UAV barrier orders two unordered accesses, so the texture is in UnorderedAccess and stays there.
	frt_assert(Texture.State == nvrhi::ResourceStates::UnorderedAccess);
	SRequest request;
	request.Texture = Texture.Texture.Get();
	request.Before = nvrhi::ResourceStates::UnorderedAccess;
	request.After = nvrhi::ResourceStates::UnorderedAccess;
	request.bNativeUav = true;
	Record(request);
}

void CBarrierBatch::Uav (const SGpuBuffer& Buffer)
{
	if (!Buffer.Buffer)
	{
		ReportUavWithoutResource("buffer");
	}
	// Brief 2.6: a UAV barrier orders two unordered accesses, so the buffer is in UnorderedAccess and stays there.
	frt_assert(Buffer.State == nvrhi::ResourceStates::UnorderedAccess);
	SRequest request;
	request.Buffer = Buffer.Buffer.Get();
	request.Before = nvrhi::ResourceStates::UnorderedAccess;
	request.After = nvrhi::ResourceStates::UnorderedAccess;
	request.bNativeUav = true;
	Record(request);
}

void CBarrierBatch::Transition (nvrhi::rt::IAccelStruct* AccelStruct, nvrhi::ResourceStates After)
{
	frt_assert(AccelStruct);
	if (!AccelStruct)
	{
		return;
	}
	// nvrhi's homes, the states its keepInitialState data buffer is created in and starts every command list in
	// (d3d12-raytracing.cpp:907-908; state-tracking.cpp:449-452), and which every bracket returns it to.
	const nvrhi::ResourceStates home = AccelStruct->getDesc().isTopLevel ? nvrhi::ResourceStates::AccelStructRead
		: nvrhi::ResourceStates::AccelStructBuildBlas;
	const bool bWrite = After == nvrhi::ResourceStates::AccelStructWrite;
	frt_assert(bWrite || After == home);
	// A bracket opens and closes in this batch: a Write names a structure that is not in AccelStructWrite here, a return
	// home one that is. A misuse would also log a Before nvrhi's tracker does not hold, and the barrier gate would see
	// it: the native path emits a UAV barrier where the replay emits none.
	const auto inWrite = std::find(AccelStructsInWrite.begin(), AccelStructsInWrite.end(), AccelStruct);
	frt_assert(bWrite == (inWrite == AccelStructsInWrite.end()));
	if (bWrite)
	{
		AccelStructsInWrite.push_back(AccelStruct);
	}
	else if (inWrite != AccelStructsInWrite.end())
	{
		AccelStructsInWrite.erase(inWrite);
	}
	SRequest request;
	request.AccelStruct = AccelStruct;
	// Interim until W11 (brief 4.13), with the native path: the Before, which only the barrier log reads. The replay
	// passes After alone (Flush), and the native path's UAV barrier has no states.
	request.Before = bWrite ? home : nvrhi::ResourceStates::AccelStructWrite;
	request.After = After;
	// Both are UAV barriers on the native path too: D3D12 has no transition from or to
	// RAYTRACING_ACCELERATION_STRUCTURE, and the replay's commit emits a UAV barrier for each (Flush).
	request.bNativeUav = true;
	Record(request);
}

CBarrierBatch::~CBarrierBatch ()
{
	// Every bracket this batch opened was closed in it (brief 4.6), as each of GpuScene's is.
	frt_assert(AccelStructsInWrite.empty());
}

void CBarrierBatch::Record (const SRequest& Request)
{
	if (port::IsBarrierLogRecording())
	{
		port::LogBarrierRequest(GetNativeResource(Request.Texture, Request.Buffer, Request.AccelStruct), Request.Before,
			Request.After);
	}
	Requests.push_back(Request);
}

void CBarrierBatch::Flush (nvrhi::ICommandList* CommandList)
{
	if (Requests.empty())
	{
		return;
	}
	if (port::GetPortSwitches().bNativeBarriers)
	{
		FlushNative(CommandList);
		return;
	}

	// The replay (brief 2.6). beginTracking*State overwrites what nvrhi's tracker holds for the resource with the
	// request's before state (state-tracking.cpp:67-101), so every barrier starts from the engine's state, whatever the
	// list tracked before; set*State then requires the after state, which queues the barrier the native path emits: a
	// transition when the two differ (as D3D12 states, d3d12-state-tracking.cpp:233-244 and 269-281), or a UAV barrier
	// for an UnorderedAccess request on UnorderedAccess (:255-260, 282-290). Automatic barriers are off on the frame list
	// (W1), so nothing else in it queues a barrier, and the copies and builds between flushes commit nothing.
	// nvrhi's commit writes the texture barriers before the buffer barriers (d3d12-state-tracking.cpp:216, 263), and
	// orders each list as queued: each resource's barriers keep their order. A buffer's barriers need one more rule: a
	// transition on a buffer whose barrier is still pending is ORed into it (state-tracking.cpp:305-319), so such a
	// request first commits what is pending. A UAV request never merges itself, but a later transition merges into it,
	// so every buffer request joins the pending list. That splits the flush into calls, all of them here, after every
	// request of the flush and before the work it precedes. Textures' barriers never merge.
	// An acceleration structure's barrier is a buffer barrier on its data buffer (setAccelStructState is
	// requireBufferState on it, d3d12-state-tracking.cpp:358-369), and every structure request is a transition: its
	// second request while the first is pending would merge into a Write|home state the legacy commit emits as nothing
	// (d3d12-state-tracking.cpp:271-291), so a structure with a barrier pending commits first as well. A bracket with
	// both its flushes never does: this guards one recorded without its first.
	PendingBuffers.clear();
	for (const SRequest& request : Requests)
	{
		if (request.Texture)
		{
			CommandList->beginTrackingTextureState(request.Texture, nvrhi::AllSubresources, request.Before);
			CommandList->setTextureState(request.Texture, nvrhi::AllSubresources, request.After);
		}
		else if (request.Buffer)
		{
			if (request.Before != request.After && std::find(PendingBuffers.begin(), PendingBuffers.end(),
				static_cast<nvrhi::IResource*>(request.Buffer)) != PendingBuffers.end())
			{
				CommandList->commitBarriers();
				PendingBuffers.clear();
			}
			CommandList->beginTrackingBufferState(request.Buffer, request.Before);
			CommandList->setBufferState(request.Buffer, request.After);
			PendingBuffers.push_back(request.Buffer);
		}
		else if (request.AccelStruct)
		{
			if (std::find(PendingBuffers.begin(), PendingBuffers.end(), static_cast<nvrhi::IResource*>(request.AccelStruct))
				!= PendingBuffers.end())
			{
				CommandList->commitBarriers();
				PendingBuffers.clear();
			}
			// No beginTracking: nvrhi knows the structure's state, its home at the start of every list
			// (keepInitialState) and what the requests since moved it to, which is the request's Before.
			CommandList->setAccelStructState(request.AccelStruct, request.After);
			PendingBuffers.push_back(request.AccelStruct);
		}
		// A request on no resource, a Uav on a resource that does not exist (which Uav reports), has no replay: nvrhi's
		// tracker cannot express D3D12's UAV barrier over every UAV access.
	}
	// The flush's last commit, after which nothing of it is pending. nvrhi writes each commit, this one and any split
	// above, into the D3D12 list at once, in one ResourceBarrier call per commit (W0c's barrier observer sees the call
	// first, and with FRT_PORT_LOG_BARRIERS on its frame logs it: D3D12Backend.cpp).
	CommandList->commitBarriers();
	Requests.clear();
}

void CBarrierBatch::FlushNative (nvrhi::ICommandList* CommandList)
{
	// The native path (FRT_PORT_NATIVE_BARRIERS=1, interim until W11): each request as the barrier the batch recorded
	// for it before W3, in the order recorded, in one call, on the D3D12 resource under its nvrhi object. A transition's
	// states come back exactly (port::ToD3D12States of a state port::ToNvrhiStates gave), and they differ (Transition
	// asserts it). An acceleration structure's request, new in W5, is a UAV barrier on its data buffer's resource
	// (bNativeUav), the barrier the replay's commit emits for it.
	NativeBarriers.clear();
	for (const SRequest& request : Requests)
	{
		D3D12_RESOURCE_BARRIER barrier = {};
		if (request.bNativeUav)
		{
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			barrier.UAV.pResource = GetNativeResource(request.Texture, request.Buffer, request.AccelStruct);
		}
		else
		{
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition.pResource = GetNativeResource(request.Texture, request.Buffer, request.AccelStruct);
			barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			barrier.Transition.StateBefore = port::ToD3D12States(request.Before);
			barrier.Transition.StateAfter = port::ToD3D12States(request.After);
		}
		NativeBarriers.push_back(barrier);
	}
	Requests.clear();
	if (port::IsBarrierLogRecording())
	{
		port::LogEmittedBarriers(NativeBarriers.data(), static_cast<uint32>(NativeBarriers.size()));
	}
	GetNativeList(CommandList)->ResourceBarrier(static_cast<UINT>(NativeBarriers.size()), NativeBarriers.data());
}


// ---------------------------------------------------------------------------------------------
// CDevice
// ---------------------------------------------------------------------------------------------

void CDevice::Init (nvrhi::IDevice* InNvrhiDevice, const SDeviceCaps& InCaps, CLiveNvrhiObjects& InLiveObjects)
{
	// The port's switches, read once, here at the latest: each one honoured logs its line (N4) before the first frame.
	port::GetPortSwitches();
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
	// An acceleration structure is no engine buffer: it comes from createAccelStruct, which gives it a data buffer of
	// nvrhi's own, in nvrhi's states (brief 4.6).
	frt_assert(!Desc.isAccelStructStorage);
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
	// What nvrhi created it in: COMMON on the default heap (no engine buffer is an acceleration structure, asserted
	// above), COPY_DEST on the readback heap, GENERIC_READ on the upload heap (d3d12-buffer.cpp:117-134), as the engine's
	// nvrhi state.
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
	// Today's code recorded the state the runtime creates a buffer in: COPY_DEST on the readback heap, COMMON otherwise.
	frt_assert(buffer.State == port::ToNvrhiStates(Desc.HeapType == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST
		: D3D12_RESOURCE_STATE_COMMON));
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
	// What nvrhi created it in, its initial state (d3d12-texture.cpp:344, 386-392), as the engine's nvrhi state.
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
	frt_assert(texture.State == port::ToNvrhiStates(Desc.InitialState) && texture.Format == Desc.Format);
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
	UploadBuffer(CommandList, Destination, Data, Size, DestinationOffset, port::ToNvrhiStates(FinalState));
}

void CDevice::UploadTexture (
	nvrhi::ICommandList* CommandList,
	SGpuTexture& Destination,
	const void* const* MipData,
	uint32 MipCount,
	D3D12_RESOURCE_STATES FinalState)
{
	UploadTexture(CommandList, Destination, MipData, MipCount, port::ToNvrhiStates(FinalState));
}

void CDevice::UploadBuffer (
	nvrhi::ICommandList* CommandList,
	SGpuBuffer& Destination,
	const void* Data,
	uint64 Size,
	uint64 DestinationOffset,
	nvrhi::ResourceStates FinalState)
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
	barriers.Transition(Destination, nvrhi::ResourceStates::CopyDest);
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
	nvrhi::ResourceStates FinalState)
{
	frt_assert(Destination.Texture);
	// The rows are tight 4-byte texels (Q13): the textures streaming uploads are RGBA8.
	frt_assert(nvrhi::getFormatInfo(Destination.Texture->getDesc().format).bytesPerBlock == 4u &&
		nvrhi::getFormatInfo(Destination.Texture->getDesc().format).blockSize == 1u);
	MipCount = (std::min<uint32>)(MipCount, MaxTextureMips);

	CBarrierBatch barriers;
	barriers.Transition(Destination, nvrhi::ResourceStates::CopyDest);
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
