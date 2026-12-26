#include "Graphics/Render/RHI/Device.h"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include "Log/Log.h"


namespace frt::graphics::rhi
{
namespace
{
// The bindless table's slots (brief 2.7, Q2): half of nvrhi's shader-visible heap of 131072 (the backend's
// shaderResourceViewHeapSize), so the heap never grows.
constexpr uint32 kBindlessCapacity = 65536u;

constexpr uint32 Bits (nvrhi::ResourceStates States)
{
	return static_cast<uint32>(States);
}

// nvrhi's resource states as its legacy barriers convert them into D3D12's (convertResourceStates,
// d3d12-constants.cpp:243-276), which nvrhi keeps to itself: these masks copy it by hand, so compare them with that
// function whenever nvrhi is updated (brief 7.3). Plain integers, as nvrhi's flag operators are not constexpr
// (nvrhi.h:37-43).
// The alias bits, each converted into a D3D12 bit that another nvrhi bit also gives: ConstantBuffer into
// VERTEX_AND_CONSTANT_BUFFER, as VertexBuffer; Present into PRESENT, which is COMMON (0), as Common;
// AccelStructBuildInput, OpacityMicromapBuildInput and ConvertCoopVecMatrixInput into NON_PIXEL_SHADER_RESOURCE, as
// NonPixelShaderResource; ConvertCoopVecMatrixOutput into UNORDERED_ACCESS, as UnorderedAccess; AccelStructWrite,
// AccelStructBuildBlas and OpacityMicromapWrite into RAYTRACING_ACCELERATION_STRUCTURE, as AccelStructRead.
constexpr uint32 kAliasStateBits = Bits(nvrhi::ResourceStates::ConstantBuffer) | Bits(nvrhi::ResourceStates::Present)
	| Bits(nvrhi::ResourceStates::AccelStructWrite) | Bits(nvrhi::ResourceStates::AccelStructBuildInput)
	| Bits(nvrhi::ResourceStates::AccelStructBuildBlas) | Bits(nvrhi::ResourceStates::OpacityMicromapWrite)
	| Bits(nvrhi::ResourceStates::OpacityMicromapBuildInput) | Bits(nvrhi::ResourceStates::ConvertCoopVecMatrixInput)
	| Bits(nvrhi::ResourceStates::ConvertCoopVecMatrixOutput);
// The structure bits, the four converted into RAYTRACING_ACCELERATION_STRUCTURE, an acceleration structure's state.
constexpr uint32 kStructureStateBits = Bits(nvrhi::ResourceStates::AccelStructRead)
	| Bits(nvrhi::ResourceStates::AccelStructWrite) | Bits(nvrhi::ResourceStates::AccelStructBuildBlas)
	| Bits(nvrhi::ResourceStates::OpacityMicromapWrite);

// An engine state, the one nvrhi value of a D3D12 state (brief 2.6): not Unknown, no alias bit, and Common only
// alone. Each other bit nvrhi converts into a D3D12 bit no other nvrhi bit gives, so two different engine states
// are two D3D12 states.
constexpr bool IsEngineState (nvrhi::ResourceStates States)
{
	const uint32 bits = Bits(States);
	const uint32 common = Bits(nvrhi::ResourceStates::Common);
	return bits != 0u && (bits & kAliasStateBits) == 0u && (bits == common || (bits & common) == 0u);
}

// D3D12's GENERIC_READ, the upload heap's creation state (d3d12-buffer.cpp:133), as the engine's nvrhi state: the
// nvrhi bit of each of its D3D12 bits.
constexpr nvrhi::ResourceStates kGenericReadStates = static_cast<nvrhi::ResourceStates>(
	Bits(nvrhi::ResourceStates::VertexBuffer) | Bits(nvrhi::ResourceStates::IndexBuffer)
	| Bits(nvrhi::ResourceStates::IndirectArgument) | Bits(nvrhi::ResourceStates::PixelShaderResource)
	| Bits(nvrhi::ResourceStates::NonPixelShaderResource) | Bits(nvrhi::ResourceStates::CopySource));
static_assert(Bits(kGenericReadStates) == 0x207Cu);

FStringView DebugName (const nvrhi::TextureDesc& Desc)
{
	return FStringView(Desc.debugName.c_str(), Desc.debugName.size());
}

FStringView DebugName (const nvrhi::BufferDesc& Desc)
{
	return FStringView(Desc.debugName.c_str(), Desc.debugName.size());
}

// A UAV barrier asked for a texture or buffer that does not exist. The replay has no resource to pass to nvrhi, whose
// tracker cannot express D3D12's UAV barrier over every UAV access. No call site asks for one; Uav's state assertion
// fails it in Debug and Development, and this line in every configuration (frt_assert compiles out of Release), so a
// gate fails on it there too.
void ReportUavWithoutResource (FStringView Kind)
{
	log::Error(
		"rhi",
		"error: a UAV barrier was recorded for a {} that does not exist, which the replay into nvrhi's "
		"tracker cannot pass on",
		Kind);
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
		log::Error(
			"rhi", "error: {} nvrhi object(s) outlive nvrhi's device, which their destructors still use: {}",
			live.size(), names);
	}
	return static_cast<uint32>(live.size());
}

void CLiveNvrhiObjects::Forget (nvrhi::IResource* Object)
{
	if (!Object)
	{
		return;
	}
	// The caller holds a reference of its own, so dropping the list's under the lock destroys nothing.
	std::lock_guard lock(Mutex);
	std::erase_if(Entries, [Object] (const SEntry& Entry) { return Entry.Object.Get() == Object; });
}


uint32 GetFormatBytesPerPixel (nvrhi::Format Format)
{
	// The table the engine kept over DXGI's formats, row for row (brief 4.12): its typeless rows fold into their nvrhi
	// formats, as a typeless texture keeps its format in its description, and R8_UINT is 0, as it was.
	switch (Format)
	{
		case nvrhi::Format::RGBA32_FLOAT:
		case nvrhi::Format::RGBA32_UINT: return 16u;
		case nvrhi::Format::RGB32_FLOAT: return 12u;
		case nvrhi::Format::RGBA16_FLOAT:
		case nvrhi::Format::RGBA16_UNORM:
		case nvrhi::Format::RG32_FLOAT:
		case nvrhi::Format::RG32_UINT: return 8u;
		case nvrhi::Format::RGBA8_UNORM:
		case nvrhi::Format::SRGBA8_UNORM:
		case nvrhi::Format::BGRA8_UNORM:
		case nvrhi::Format::SBGRA8_UNORM:
		case nvrhi::Format::R10G10B10A2_UNORM:
		case nvrhi::Format::R11G11B10_FLOAT:
		case nvrhi::Format::RG16_FLOAT:
		case nvrhi::Format::RG16_UNORM:
		case nvrhi::Format::R32_FLOAT:
		case nvrhi::Format::R32_UINT:
		case nvrhi::Format::D32: return 4u;
		case nvrhi::Format::RG8_UNORM:
		case nvrhi::Format::R16_FLOAT:
		case nvrhi::Format::R16_UNORM: return 2u;
		case nvrhi::Format::R8_UNORM: return 1u;
		default: return 0u;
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
// CBarrierBatch
// ---------------------------------------------------------------------------------------------

void CBarrierBatch::Transition (SGpuTexture& Texture, nvrhi::ResourceStates After)
{
	if (!Texture.Texture || Texture.State == After)
	{
		return;
	}
	// Both are engine states, so two different ones are two D3D12 states and the transition is one in D3D12 too:
	// nvrhi's commit emits none between two nvrhi states of one D3D12 state (d3d12-state-tracking.cpp:233-235).
	frt_assert(IsEngineState(Texture.State) && IsEngineState(After));
	SRequest request;
	request.Texture = Texture.Texture.Get();
	request.Before = Texture.State;
	request.After = After;
	Record(request);
	Texture.State = After;
}

void CBarrierBatch::Transition (SGpuBuffer& Buffer, nvrhi::ResourceStates After)
{
	if (!Buffer.Buffer || Buffer.State == After)
	{
		return;
	}
	// As for a texture; and what the replay could not pass on, which the engine never asks: a CPU-visible buffer's state
	// change, which nvrhi's tracker ignores (state-tracking.cpp:284-288), and a transition to or from a state with a
	// structure bit, an acceleration structure's RAYTRACING_ACCELERATION_STRUCTURE, which nvrhi's commit never emits
	// (d3d12-state-tracking.cpp:271-273). A structure is no engine buffer: it is an nvrhi object, whose bracket has its
	// own Transition.
	frt_assert(IsEngineState(Buffer.State) && IsEngineState(After));
	frt_assert(Buffer.Buffer->getDesc().cpuAccess == nvrhi::CpuAccessMode::None);
	frt_assert(((Bits(Buffer.State) | Bits(After)) & kStructureStateBits) == 0u);
	SRequest request;
	request.Buffer = Buffer.Buffer.Get();
	request.Before = Buffer.State;
	request.After = After;
	Record(request);
	Buffer.State = After;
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
	Record(request);
}

void CBarrierBatch::Transition (nvrhi::rt::IAccelStruct* AccelStruct, nvrhi::ResourceStates After)
{
	frt_assert(AccelStruct);
	if (!AccelStruct)
	{
		return;
	}
	// After is AccelStructWrite or nvrhi's home, the state its keepInitialState data buffer is created in and starts
	// every command list in (d3d12-raytracing.cpp:907-908; state-tracking.cpp:449-452), and which every bracket returns
	// it to: AccelStructRead for a TLAS, AccelStructBuildBlas for a BLAS. Only the assertion reads the home, so
	// Release, which compiles assertions out, computes none.
	const bool bWrite = After == nvrhi::ResourceStates::AccelStructWrite;
	frt_assert(
		bWrite
		|| After == (AccelStruct->getDesc().isTopLevel
			? nvrhi::ResourceStates::AccelStructRead
			: nvrhi::ResourceStates::AccelStructBuildBlas));
	// A bracket opens and closes in this batch: a Write names a structure that is not in AccelStructWrite here, a
	// return home one that is.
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
	request.After = After;
	Record(request);
}

CBarrierBatch::~CBarrierBatch ()
{
	// Every bracket this batch opened was closed in it (brief 4.6), as each of GpuScene's is.
	frt_assert(AccelStructsInWrite.empty());
}

void CBarrierBatch::Record (const SRequest& Request)
{
	Requests.push_back(Request);
}

void CBarrierBatch::Flush (nvrhi::ICommandList* CommandList)
{
	if (Requests.empty())
	{
		return;
	}

	// The replay (brief 2.6). beginTracking*State overwrites what nvrhi's tracker holds for the resource with the
	// request's before state (state-tracking.cpp:67-101), so every barrier starts from the engine's state, whatever the
	// list tracked before; set*State then requires the after state, which queues the request's barrier: a transition
	// when the two differ (as D3D12 states, d3d12-state-tracking.cpp:233-244 and 269-281), or a UAV barrier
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
			if (request.Before != request.After
				&& std::find(
					PendingBuffers.begin(), PendingBuffers.end(), static_cast<nvrhi::IResource*>(request.Buffer))
					!= PendingBuffers.end())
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
			if (std::find(
					PendingBuffers.begin(), PendingBuffers.end(), static_cast<nvrhi::IResource*>(request.AccelStruct))
				!= PendingBuffers.end())
			{
				CommandList->commitBarriers();
				PendingBuffers.clear();
			}
			// No beginTracking: nvrhi knows the structure's state, its home at the start of every list
			// (keepInitialState) and what the requests since moved it to, so the request carries After alone.
			CommandList->setAccelStructState(request.AccelStruct, request.After);
			PendingBuffers.push_back(request.AccelStruct);
		}
		// A request on no resource, a Uav on a resource that does not exist (which Uav reports), has no replay: nvrhi's
		// tracker cannot express D3D12's UAV barrier over every UAV access.
	}
	// The flush's last commit, after which nothing of it is pending. nvrhi writes each commit, this one and any split
	// above, into the D3D12 list at once, in one ResourceBarrier call per commit.
	CommandList->commitBarriers();
	Requests.clear();
}


// ---------------------------------------------------------------------------------------------
// CDevice
// ---------------------------------------------------------------------------------------------

void CDevice::Init (nvrhi::IDevice* InNvrhiDevice, const SDeviceCaps& InCaps, CLiveNvrhiObjects& InLiveObjects)
{
	NvrhiDevice = InNvrhiDevice;
	LiveObjects = &InLiveObjects;
	Caps = InCaps;

	// The bindless table before anything else takes a descriptor of nvrhi's shader-visible heap: device creation and
	// the frame list take none, so the table starts at heap index 0 (R29), which Init checks.
	Bindless.Init(NvrhiDevice, kBindlessCapacity);
	LiveObjects->Add(Bindless.GetTable(), "descriptor table", "Bindless");
	// Right after the table: its layout is the second of every pipeline's, and its sets, created on first use, take
	// nvrhi's descriptors after the table's.
	Bindings.Init(NvrhiDevice, Bindless, *LiveObjects);
}

void CDevice::Shutdown ()
{
	// The global bindings' sets, buffers, samplers and layout into the queue (brief 6.1 step 4, after the pipeline
	// library). Then everything deferred, nvrhi's objects and slots included: the GPU is idle (step 5). Then the table,
	// then what else this holds.
	Bindings.Shutdown(*this);
	ProcessDeferredReleases(~0ull);
	// The abandoned resources (cross-piece finding G3-1) stay alive for the process, each placed one holding its heap; their
	// allocators go now, and with them every placement that could have reused those ranges, so the ranges go back to the
	// bookkeeping first (an allocator reports and asserts a range still placed as it goes; it lets go of a heap that empties,
	// which the abandoned object still holds). One line says what was kept.
	{
		std::vector<SAbandonedRange> abandoned;
		{
			std::lock_guard lock(ReleaseMutex);
			abandoned.swap(AbandonedRanges);
		}
		for (const SAbandonedRange& kept : abandoned)
		{
			kept.Allocator->Free(kept.Range);
		}
	}
	if (Abandoned.Resources != 0u)
	{
		log::Warning(
			"rhi",
			"warning: {} resource(s) a GPU write could still reach ({} byte(s) in placement heaps) were abandoned: kept for "
			"the process, never released",
			Abandoned.Resources, Abandoned.PlacedBytes);
	}
	Abandoned = {};
	// The placement allocators after the last deferred releases (asset-manager M9a decision 28): every range Destroy retired
	// has returned to its allocator by now; one that has not belongs to a resource never destroyed, which its allocator
	// reports as it goes.
	HeapAllocators.clear();
	{
		std::lock_guard lock(ReleaseMutex);
		PlacedResources.clear();
	}
	bPlacementWorks = false;
	bPlacementRefused = false;
	Bindless.Shutdown();
	LiveObjects = nullptr;
	NvrhiDevice = nullptr;
}

void CDevice::BeginFrame (uint64 SubmissionFenceValue)
{
	SubmissionFence = SubmissionFenceValue;
}

void CDevice::ProcessDeferredReleases (uint64 CompletedFenceValue)
{
	// The ranges of the placed resources retired here, returned to their allocators once the objects are gone.
	std::vector<std::pair<CGpuHeapAllocator*, SGpuHeapRange>> ranges;
	{
		std::lock_guard lock(ReleaseMutex);
		while (!PendingReleases.empty() && PendingReleases.front().FenceValue <= CompletedFenceValue)
		{
			if (PendingReleases.front().Allocator != nullptr)
			{
				ranges.emplace_back(PendingReleases.front().Allocator, PendingReleases.front().Range);
			}
			PendingReleases.pop_front();
		}
		while (!PendingDescriptors.empty() && PendingDescriptors.front().FenceValue <= CompletedFenceValue)
		{
			Bindless.Free(PendingDescriptors.front().Index);
			PendingDescriptors.pop_front();
		}
	}
	// The nvrhi objects just retired are held by the live-object guard alone now: it lets go of them here, so they are
	// destroyed at this point, as before the guard.
	if (LiveObjects)
	{
		LiveObjects->Sweep();
	}
	// Decision 28: a placed resource's range returns only now, after the release fence of its resource (every write into
	// it reported and every frame that read it done), so whatever is placed there next is written into memory nothing else
	// touches any more. An emptied heap is released by its allocator.
	for (const auto& [allocator, range] : ranges)
	{
		allocator->Free(range);
	}
}

void CDevice::DeferRelease (nvrhi::IResource* Object)
{
	(void)Retire(Object, false);
}

SGpuHeapRange CDevice::Retire (nvrhi::IResource* Object, bool bThroughDestroy)
{
	if (!Object)
	{
		return {};
	}
	SGpuHeapRange placed;
	{
		std::lock_guard lock(ReleaseMutex);
		SPendingRelease& entry = PendingReleases.emplace_back();
		entry.FenceValue = SubmissionFence;
		entry.NvrhiObject = Object;
		// A placed resource's range retires with it, whichever way it goes, so it can never be lost: the record goes while the
		// pending entry still holds the object, so no other object can take its address before the range returns.
		const auto it = PlacedResources.find(Object);
		if (it != PlacedResources.end())
		{
			entry.Range = it->second.Range;
			entry.Allocator = it->second.Allocator;
			placed = it->second.Range;
			PlacedResources.erase(it);
		}
	}
	if (placed.IsValid() && !bThroughDestroy)
	{
		// Its range returns with its fence, but a placed resource is an SGpuBuffer or SGpuTexture of CreateBuffer or
		// CreateTexture, whose views only Destroy frees.
		log::Error(
			"rhi",
			"error: a placed resource (heap {}, offset {}, {} byte(s)) was released through DeferRelease: its range "
			"returns with its fence, but a placed resource leaves through CDevice::Destroy, which frees its views too",
			placed.Heap, placed.Offset, placed.Bytes);
	}
	return placed;
}

void CDevice::DeferFreeDescriptor (uint32 BindlessIndex)
{
	if (BindlessIndex == InvalidDescriptorIndex)
	{
		return;
	}
	std::lock_guard lock(ReleaseMutex);
	PendingDescriptors.push_back({ SubmissionFence, BindlessIndex });
}

void CDevice::Destroy (SGpuBuffer& Buffer)
{
	if (Buffer.Mapped && Buffer.Buffer)
	{
		NvrhiDevice->unmapBuffer(Buffer.Buffer.Get());
	}
	DeferFreeDescriptor(Buffer.Srv);
	DeferFreeDescriptor(Buffer.Uav);
	// nvrhi's object holds the D3D12 resource, which goes with it; a placed one's range returns with the same fence.
	[[maybe_unused]] const SGpuHeapRange retired = Retire(Buffer.Buffer.Get(), true);
	frt_assert(retired == Buffer.Placed);   // a placed buffer is destroyed once, on a device that still records it
	Buffer = {};
}

void CDevice::Destroy (SGpuTexture& Texture)
{
	DeferFreeDescriptor(Texture.Srv);
	for (uint32 mip = 0; mip < MaxTextureMips; ++mip)
	{
		DeferFreeDescriptor(Texture.MipUavs[mip]);
	}
	[[maybe_unused]] const SGpuHeapRange retired = Retire(Texture.Texture.Get(), true);
	frt_assert(retired == Texture.Placed);   // a placed texture is destroyed once, on a device that still records it
	Texture = {};
}

SGpuHeapRange CDevice::Keep (nvrhi::IResource* Object)
{
	if (!Object)
	{
		return {};
	}
	// The process's reference, never released: the object (its D3D12 resource, and a placed one's heap, which it holds) is
	// never destroyed, so a write that lands late lands in memory nothing else uses, and the object never uses the device's
	// state after the device went.
	Object->AddRef();
	if (LiveObjects)
	{
		LiveObjects->Forget(Object);
	}
	SGpuHeapRange placed;
	{
		std::lock_guard lock(ReleaseMutex);
		const auto it = PlacedResources.find(Object);
		if (it != PlacedResources.end())
		{
			placed = it->second.Range;
			AbandonedRanges.push_back(SAbandonedRange { it->second.Allocator, placed });
			PlacedResources.erase(it);   // the record's reference goes; the process's stays
		}
	}
	++Abandoned.Resources;
	Abandoned.PlacedBytes += placed.Bytes;
	return placed;
}

void CDevice::Abandon (SGpuBuffer& Buffer)
{
	if (!Buffer.Buffer)
	{
		Buffer = {};
		return;
	}
	// Nothing reads its views again: they go as Destroy's do. Its mapping (a CPU-visible buffer's) stays with the object.
	DeferFreeDescriptor(Buffer.Srv);
	DeferFreeDescriptor(Buffer.Uav);
	[[maybe_unused]] const SGpuHeapRange kept = Keep(Buffer.Buffer.Get());
	frt_assert(kept == Buffer.Placed);   // a placed buffer leaves once, on a device that still records it
	Buffer = {};
}

void CDevice::Abandon (SGpuTexture& Texture)
{
	if (!Texture.Texture)
	{
		Texture = {};
		return;
	}
	DeferFreeDescriptor(Texture.Srv);
	for (uint32 mip = 0; mip < MaxTextureMips; ++mip)
	{
		DeferFreeDescriptor(Texture.MipUavs[mip]);
	}
	[[maybe_unused]] const SGpuHeapRange kept = Keep(Texture.Texture.Get());
	frt_assert(kept == Texture.Placed);   // a placed texture leaves once, on a device that still records it
	Texture = {};
}

CGpuHeapAllocator& CDevice::CreateHeapAllocator (FStringView Name)
{
	frt_assert(NvrhiDevice != nullptr);
	return *HeapAllocators.emplace_back(std::make_unique<CGpuHeapAllocator>(*NvrhiDevice, Name));
}

SGpuHeapAllocatorStats CDevice::GetHeapAllocatorStats () const
{
	SGpuHeapAllocatorStats sum;
	for (const std::unique_ptr<CGpuHeapAllocator>& allocator : HeapAllocators)
	{
		const SGpuHeapAllocatorStats stats = allocator->GetStats();
		sum.Heaps += stats.Heaps;
		sum.ReservedBytes += stats.ReservedBytes;
		sum.UsedBytes += stats.UsedBytes;
		sum.PeakUsedBytes += stats.PeakUsedBytes;
		sum.Ranges += stats.Ranges;
	}
	return sum;
}

#if FRT_WITH_DEV_TOOLS
namespace
{
// SetPlacementFaultsForTest's faults, consumed as they fire (main thread, as placement is).
struct SPlacementFaults
{
	uint32 Binds = 0u;       // binds of placed resources that fail as a bind nvrhi refused
	bool bProbe = false;     // the placement probe's bind fails too
	uint32 AfterBind = 0u;   // creations of a placed resource that throw right after their bind
};


SPlacementFaults GPlacementFaults;
}


// Dev test seam, declared by its test (GpuPlacementWarpTest; Device.h is S0b's): on every device, the next Binds binds of
// placed resources fail as a bind nvrhi refused (the placement probe's bind too when bProbe, until set again), and the next
// AfterBind creations of a placed resource throw right after their bind, so the refusal rule and the creation's rollback run
// on a device that places (WARP, the RTX 4080). All zero: no fault.
FRT_CORE_API void SetPlacementFaultsForTest (uint32 Binds, bool bProbe, uint32 AfterBind)
{
	GPlacementFaults = SPlacementFaults { Binds, bProbe, AfterBind };
}
#endif


namespace
{
// A placed resource's range until its creation completes: a creation that throws after the bind returns the range to its
// allocator at once (nothing has used the resource, so no fence is needed), and its object is never recorded.
class CPlacementRollback
{
public:
	CPlacementRollback () = default;
	CPlacementRollback (const CPlacementRollback&) = delete;
	CPlacementRollback& operator= (const CPlacementRollback&) = delete;

	~CPlacementRollback ()
	{
		if (Allocator != nullptr)
		{
			Allocator->Free(Range);
		}
	}

	void Hold (CGpuHeapAllocator& InAllocator, const SGpuHeapRange& InRange)
	{
		Allocator = &InAllocator;
		Range = InRange;
	}

	void Commit () { Allocator = nullptr; }

	// The dev seam's fault right after a bind.
	void FailForTest () const
	{
#if FRT_WITH_DEV_TOOLS
		if (Allocator != nullptr && GPlacementFaults.AfterBind != 0u)
		{
			--GPlacementFaults.AfterBind;
			throw std::runtime_error("a creation made to fail after its bind (SetPlacementFaultsForTest)");
		}
#endif
	}

private:
	CGpuHeapAllocator* Allocator = nullptr;
	SGpuHeapRange Range;
};


bool BindPlaced (
	nvrhi::IDevice& Device,
	nvrhi::IBuffer* Buffer,
	nvrhi::ITexture* Texture,
	nvrhi::IHeap* Heap,
	uint64 Offset,
	bool bProbe)
{
#if FRT_WITH_DEV_TOOLS
	if (bProbe ? GPlacementFaults.bProbe : GPlacementFaults.Binds != 0u)
	{
		if (!bProbe)
		{
			--GPlacementFaults.Binds;
		}
		return false;
	}
#else
	(void)bProbe;
#endif
	return Buffer != nullptr
		? Device.bindBufferMemory(Buffer, Heap, Offset)
		: Device.bindTextureMemory(Texture, Heap, Offset);
}
}


std::optional<SGpuHeapRange> CDevice::Place (
	nvrhi::IBuffer* Buffer,
	nvrhi::ITexture* Texture,
	CGpuHeapAllocator& Allocator,
	FStringView Name)
{
	frt_assert((Buffer != nullptr) != (Texture != nullptr));
	frt_assert(!bPlacementRefused);
	const FStringView kind = Buffer != nullptr ? FStringView("buffer") : FStringView("texture");
	const nvrhi::MemoryRequirements requirements = Buffer != nullptr
		? NvrhiDevice->getBufferMemoryRequirements(Buffer)
		: NvrhiDevice->getTextureMemoryRequirements(Texture);
	const CGpuHeapAllocator::SPlacement placement = Allocator.Allocate(requirements);
	if (placement.Heap == nullptr)
	{
		// The allocator or nvrhi has logged why.
		throw std::runtime_error(
			FString::Format("the placement allocator '{}' has no room for the {} '{}'", Allocator.GetName(), kind, Name)
				.CStr());
	}
	if (BindPlaced(*NvrhiDevice, Buffer, Texture, placement.Heap, placement.Offset, false))
	{
		bPlacementWorks = true;
		return placement.Range;
	}
	// nvrhi has logged why, as "[nvrhi] error: ...". Nothing was placed: the range goes back at once.
	Allocator.Free(placement.Range);
	if (!bPlacementWorks)
	{
		// Nothing has bound on this device yet: this resource, or the device? A device that cannot bind the probe either
		// cannot place (a resource heap tier 1 device: nvrhi's createHeap makes heaps for render targets and depth textures
		// only there, d3d12-device.cpp:1313-1316). Decided once, by a well-formed request, so neither an odd first resource
		// nor one failure on a device that places refuses the device.
		if (!ProbePlacement())
		{
			bPlacementRefused = true;
			log::Error(
				"rhi",
				"error: placement needs resource heap tier 2 (ALLOW_ALL_BUFFERS_AND_TEXTURES): neither the {} '{}' nor a "
				"probe buffer could be bound in a heap of this device, so placement is refused on it, and every resource asked to be "
				"placed is committed from now on",
				kind, Name);
			return std::nullopt;
		}
		bPlacementWorks = true;
	}
	// A device that places: this resource fails alone.
	throw std::runtime_error(FString::Format("nvrhi: the {} '{}' could not be placed", kind, Name).CStr());
}

bool CDevice::ProbePlacement ()
{
	nvrhi::HeapDesc heapDesc;
	heapDesc.capacity = GpuBufferPlacementAlignment;
	heapDesc.type = nvrhi::HeapType::DeviceLocal;
	heapDesc.debugName = "FRT placement probe";
	const nvrhi::HeapHandle heap = NvrhiDevice->createHeap(heapDesc);
	nvrhi::BufferDesc desc;
	desc.setByteSize(256u)
		.setIsVirtual(true)
		.setInitialState(nvrhi::ResourceStates::Common)
		.setKeepInitialState(false)
		.setDebugName("FRT placement probe");
	const nvrhi::BufferHandle buffer = heap ? NvrhiDevice->createBuffer(desc) : nullptr;
	// Never used by any command list, so both go at once.
	return buffer && BindPlaced(*NvrhiDevice, buffer.Get(), nullptr, heap.Get(), 0u, true);
}

void CDevice::RecordPlaced (nvrhi::IResource* Object, CGpuHeapAllocator& Allocator, const SGpuHeapRange& Range)
{
	std::lock_guard lock(ReleaseMutex);
	// A live object's address is never another's while it is recorded (the record holds it).
	[[maybe_unused]] const bool bNew =
		PlacedResources.try_emplace(Object, SPlacedRecord { Object, &Allocator, Range }).second;
	frt_assert(bNew);
}

SGpuBuffer CDevice::CreateBuffer (const nvrhi::BufferDesc& Desc, const SBufferViews& Views, SGpuPlacement Placement)
{
	frt_assert(Desc.byteSize > 0u);
	// The engine owns resource states (section 2.6): nvrhi never moves an engine resource on its own.
	frt_assert(!Desc.keepInitialState);
	// An acceleration structure is no engine buffer: it comes from createAccelStruct, which gives it a data buffer of
	// nvrhi's own, in nvrhi's states (brief 4.6).
	frt_assert(!Desc.isAccelStructStorage);
	frt_assert(Views.Uav == EBufferViewKind::None || Desc.canHaveUAVs);
	frt_assert((Views.Srv != EBufferViewKind::Raw && Views.Uav != EBufferViewKind::Raw) || Desc.canHaveRawViews);

	// Only the default heap places (decision 28: asset buffers): a CPU-visible buffer has a heap of its own kind.
	frt_assert(Placement.Allocator == nullptr || Desc.cpuAccess == nvrhi::CpuAccessMode::None);
	frt_assert(!Desc.isVirtual && !Desc.isVolatile);

	// The allocation is 16-byte aligned, placed or committed; the views and copies cover the requested size (R12).
	nvrhi::BufferDesc allocation = Desc;
	allocation.byteSize = AlignUp(Desc.byteSize, 16u);
	// A device that cannot place (Place) makes what is asked to be placed committed.
	allocation.isVirtual = Placement.Allocator != nullptr && !bPlacementRefused;
	SGpuBuffer buffer;
	buffer.Buffer = NvrhiDevice->createBuffer(allocation);
	if (!buffer.Buffer)
	{
		// nvrhi has logged why, as "[nvrhi] error: ...".
		throw std::runtime_error("nvrhi: a buffer could not be created");
	}
	CPlacementRollback rollback;
	if (allocation.isVirtual)
	{
		// Created virtual: its memory is a range of the allocator's, bound at the range's offset, in COMMON (nvrhi creates a
		// placed default-heap buffer there, d3d12-buffer.cpp:379-381).
		if (const std::optional<SGpuHeapRange> range =
			Place(buffer.Buffer.Get(), nullptr, *Placement.Allocator, DebugName(Desc)))
		{
			buffer.Placed = *range;
			rollback.Hold(*Placement.Allocator, *range);
			rollback.FailForTest();
		}
		else
		{
			// The device has just refused placement: this one is committed, as every later one.
			allocation.isVirtual = false;
			buffer.Buffer = NvrhiDevice->createBuffer(allocation);
			if (!buffer.Buffer)
			{
				throw std::runtime_error("nvrhi: a buffer could not be created");
			}
		}
	}
	LiveObjects->Add(buffer.Buffer.Get(), "buffer", DebugName(Desc));
	buffer.Size = Desc.byteSize;
	buffer.Stride = Desc.structStride;
	// What nvrhi created it in: COMMON on the default heap (no engine buffer is an acceleration structure, asserted
	// above), COPY_DEST on the readback heap, GENERIC_READ on the upload heap (d3d12-buffer.cpp:117-134), as the engine's
	// nvrhi state.
	buffer.State = GetCreationState(Desc);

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
		Bindless.Write(
			buffer.Srv,
			Views.Srv == EBufferViewKind::Raw
				? nvrhi::BindingSetItem::RawBuffer_SRV(buffer.Srv, buffer.Buffer, range)
				: nvrhi::BindingSetItem::StructuredBuffer_SRV(
					buffer.Srv, buffer.Buffer, nvrhi::Format::UNKNOWN, range));
	}
	if (Views.Uav != EBufferViewKind::None)
	{
		buffer.Uav = Bindless.Allocate();
		Bindless.Write(
			buffer.Uav,
			Views.Uav == EBufferViewKind::Raw
				? nvrhi::BindingSetItem::RawBuffer_UAV(buffer.Uav, buffer.Buffer, range)
				: nvrhi::BindingSetItem::StructuredBuffer_UAV(
					buffer.Uav, buffer.Buffer, nvrhi::Format::UNKNOWN, range));
	}
	if (buffer.Placed.IsValid())
	{
		RecordPlaced(buffer.Buffer.Get(), *Placement.Allocator, buffer.Placed);
		rollback.Commit();
	}
	return buffer;
}

nvrhi::Format CDevice::GetSrvFormat (const nvrhi::TextureDesc& Desc, const STextureViews& Views)
{
	const nvrhi::Format format = Views.SrvFormat != nvrhi::Format::UNKNOWN ? Views.SrvFormat : Desc.format;
	// A depth texture is read through its typed colour format, as its R32_TYPELESS resource allows.
	return format == nvrhi::Format::D32 ? nvrhi::Format::R32_FLOAT : format;
}

nvrhi::ResourceStates CDevice::GetCreationState (const nvrhi::TextureDesc& Desc)
{
	// nvrhi creates a texture in its initial state (d3d12-texture.cpp:344), Present and Unknown in D3D12's COMMON,
	// which the engine names Common, as it names every COMMON.
	const nvrhi::ResourceStates state =
		(Desc.initialState == nvrhi::ResourceStates::Present || Desc.initialState == nvrhi::ResourceStates::Unknown)
			? nvrhi::ResourceStates::Common
			: Desc.initialState;
	frt_assert(IsEngineState(state));
	return state;
}

nvrhi::ResourceStates CDevice::GetCreationState (const nvrhi::BufferDesc& Desc)
{
	// The state of the buffer's heap, whatever its initial state says (d3d12-buffer.cpp:117-134).
	switch (Desc.cpuAccess)
	{
		case nvrhi::CpuAccessMode::Read:
			// The readback heap, in COPY_DEST. A ResolveDest initial state would select nvrhi's custom heap instead,
			// created in COMMON (d3d12-buffer.cpp:137-144), which no engine buffer asks for.
			frt_assert(Desc.initialState != nvrhi::ResourceStates::ResolveDest);
			return nvrhi::ResourceStates::CopyDest;
		case nvrhi::CpuAccessMode::Write:
			// The upload heap, in GENERIC_READ, which no request reads: no CPU-visible buffer is ever transitioned.
			return kGenericReadStates;
		case nvrhi::CpuAccessMode::None:
		default:
			// The default heap, in COMMON, but for an acceleration structure's storage, which nvrhi creates in its
			// RAYTRACING_ACCELERATION_STRUCTURE and no engine buffer is (CreateBuffer asserts it).
			frt_assert((Bits(Desc.initialState) & kStructureStateBits) == 0u);
			return nvrhi::ResourceStates::Common;
	}
}

SGpuTexture CDevice::CreateTexture (const nvrhi::TextureDesc& Desc, const STextureViews& Views, SGpuPlacement Placement)
{
	// The engine owns resource states (section 2.6): nvrhi never moves an engine resource on its own.
	frt_assert(!Desc.keepInitialState);
	const bool b3D = Desc.dimension == nvrhi::TextureDimension::Texture3D;
	// The dimensions the engine creates, and the only ones DepthOrArraySize describes.
	frt_assert(
		b3D || Desc.dimension == nvrhi::TextureDimension::Texture2DArray
		|| Desc.dimension == nvrhi::TextureDimension::Texture2D);
	frt_assert(!Desc.isVirtual && !Desc.isTiled);

	nvrhi::TextureDesc creation = Desc;
	// A device that cannot place (Place) makes what is asked to be placed committed.
	creation.isVirtual = Placement.Allocator != nullptr && !bPlacementRefused;
	SGpuTexture texture;
	texture.Texture = NvrhiDevice->createTexture(creation);
	if (!texture.Texture)
	{
		// nvrhi has logged why, as "[nvrhi] error: ...".
		throw std::runtime_error("nvrhi: a texture could not be created");
	}
	CPlacementRollback rollback;
	if (creation.isVirtual)
	{
		// Created virtual: its memory is a range of the allocator's (64 KiB aligned, getTextureMemoryRequirements), bound at
		// the range's offset in its initial state (d3d12-texture.cpp:461-496), as a committed texture is created in it.
		if (const std::optional<SGpuHeapRange> range =
			Place(nullptr, texture.Texture.Get(), *Placement.Allocator, DebugName(Desc)))
		{
			texture.Placed = *range;
			rollback.Hold(*Placement.Allocator, *range);
			rollback.FailForTest();
		}
		else
		{
			// The device has just refused placement: this one is committed, as every later one.
			creation.isVirtual = false;
			texture.Texture = NvrhiDevice->createTexture(creation);
			if (!texture.Texture)
			{
				throw std::runtime_error("nvrhi: a texture could not be created");
			}
		}
	}
	LiveObjects->Add(texture.Texture.Get(), "texture", DebugName(Desc));
	// The description's format: a typeless texture says so in its description (isTypeless).
	texture.Format = Desc.format;
	texture.Width = Desc.width;
	texture.Height = Desc.height;
	texture.DepthOrArraySize = static_cast<uint16>(b3D ? Desc.depth : Desc.arraySize);
	texture.MipLevels = static_cast<uint16>(Desc.mipLevels);
	// What nvrhi created it in, its initial state (d3d12-texture.cpp:344, 386-392), as the engine's nvrhi state.
	texture.State = GetCreationState(Desc);

	// The views nvrhi writes from the texture's own description, at the dimension it was created with: an SRV over
	// every mip and array slice, from mip 0, and per mip a UAV over every array slice, or for a 3D texture over its
	// whole depth (d3d12-texture.cpp createSRV and createUAV), each in its format's typed view format (convertFormat).
	if (Desc.isShaderResource)
	{
		texture.Srv = Bindless.Allocate();
		Bindless.Write(
			texture.Srv,
			nvrhi::BindingSetItem::Texture_SRV(
				texture.Srv, texture.Texture, GetSrvFormat(Desc, Views), nvrhi::AllSubresources));
	}

	if (Desc.isUAV)
	{
		const uint32 mipCount = (std::min<uint32>)(Desc.mipLevels, MaxTextureMips);
		for (uint32 mip = 0; mip < mipCount; ++mip)
		{
			const uint32 slot = Bindless.Allocate();
			Bindless.Write(
				slot,
				nvrhi::BindingSetItem::Texture_UAV(
					slot, texture.Texture, Desc.format,
					nvrhi::TextureSubresourceSet(mip, 1u, 0u, nvrhi::TextureSubresourceSet::AllArraySlices)));
			texture.MipUavs[mip] = slot;
		}
		texture.Uav = texture.MipUavs[0];
	}

	if (texture.Placed.IsValid())
	{
		RecordPlaced(texture.Texture.Get(), *Placement.Allocator, texture.Placed);
		rollback.Commit();
	}
	return texture;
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
	frt_assert(
		nvrhi::getFormatInfo(Destination.Texture->getDesc().format).bytesPerBlock == 4u
		&& nvrhi::getFormatInfo(Destination.Texture->getDesc().format).blockSize == 1u);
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
