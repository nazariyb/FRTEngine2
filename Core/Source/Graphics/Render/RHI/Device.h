#pragma once

#include <deque>
#include <functional>
#include <mutex>
#include <vector>

#include "Containers/String.h"
#include "Graphics/Render/RHI/BindlessTable.h"
#include "Graphics/Render/RHI/DescriptorHeaps.h"
#include "Graphics/Render/RHI/GpuBackend.h"
#include "Graphics/Render/RHI/GpuResources.h"


namespace nvrhi::d3d12
{
class IDevice;
}


namespace frt::graphics::rhi
{
/**
 * The guard that no nvrhi object outlives nvrhi's device (brief 4.3 and 6.1, R30). Every nvrhi object CDevice, the
 * renderer and the backend create is added here (textures, buffers, the bindless table, the ray counters' wrap, the
 * back buffers' wraps and the frame lists now; every other kind as later waves create it) and held here as well,
 * until a sweep finds that nothing else holds it and releases it.
 * CDevice sweeps right after its deferred releases, so an object dropped through the fence-keyed queue is destroyed
 * when it was before. The backend owns the list and reports, right before it releases nvrhi's device, the objects
 * still alive: each would outlive the device, whose state its destructor uses (d3d12-texture.cpp:142-158). The
 * device's own reference count cannot show them: nvrhi's D3D12 objects hold no reference to their device (W1).
 */
class FRT_CORE_API CLiveNvrhiObjects
{
public:
	CLiveNvrhiObjects () = default;
	CLiveNvrhiObjects (const CLiveNvrhiObjects&) = delete;
	CLiveNvrhiObjects& operator= (const CLiveNvrhiObjects&) = delete;

	// Holds a reference to Object until a sweep finds no other holder. Kind and Name name it in a report.
	void Add (nvrhi::IResource* Object, FStringView Kind, FStringView Name);
	// Releases every object that nothing else holds, again and again until nothing more goes: an object released here
	// may have held the last other reference to another one.
	void Sweep ();
	// Sweeps, then logs one "[rhi] error: ..." line, in every configuration, naming the objects still alive, and
	// returns how many there are. The list lets go of them either way.
	uint32 ReportAndRelease ();

private:
	struct SEntry
	{
		nvrhi::RefCountPtr<nvrhi::IResource> Object;
		FString Description;
	};

	std::mutex Mutex;
	std::vector<SEntry> Entries;
};


// CPU-visible slice of an upload buffer. Valid until the frame recycles it.
struct SUploadAllocation
{
	uint8* Cpu = nullptr;
	D3D12_GPU_VIRTUAL_ADDRESS Gpu = 0u;
	ID3D12Resource* Resource = nullptr;
	uint64 Offset = 0u;
	uint64 Size = 0u;
};


/**
 * Linear allocator over one persistently mapped UPLOAD buffer per frame in flight. Until W6 (brief 4.13) it carries
 * the constants rewritten every frame: the frame constants (b1) and the pass constants (b2). Reset when its frame slot
 * is reused, after the fence wait made that safe.
 */
class FRT_CORE_API CUploadRing
{
public:
	void Init (ID3D12Device* Device, uint64 BytesPerFrame);
	void Shutdown ();
	void BeginFrame (uint32 FrameSlot);

	SUploadAllocation Allocate (uint64 Size, uint64 Alignment = 256u);

	template <typename T>
	SUploadAllocation Push (const T& Value, uint64 Alignment = 256u)
	{
		SUploadAllocation alloc = Allocate(sizeof(T), Alignment);
		memcpy(alloc.Cpu, &Value, sizeof(T));
		return alloc;
	}

private:
	ComPtr<ID3D12Resource> Buffers[MaxFramesInFlight];
	uint8* Mapped[MaxFramesInFlight] = {};
	uint64 BytesPerFrame = 0u;
	uint64 Cursor = 0u;
	uint32 FrameSlot = 0u;
	std::mutex Mutex;
};


/**
 * Every resource state change the engine makes goes through a batch (brief 2.6). Transition records a request
 * {resource, State, After} and sets the engine state at once, unless the state is already the target: the
 * exact-equality skip of before. Uav records a UAV barrier, {UnorderedAccess, UnorderedAccess}. An acceleration
 * structure is an nvrhi object, not an engine buffer, and has no engine state: its Transition records one end of the
 * bracket around its build or compaction, in nvrhi's own states. Flush replays the requests, in the order recorded,
 * into nvrhi's tracker of the command list and commits them there, so nvrhi emits the barriers. With
 * FRT_PORT_LOG_BARRIERS on its frame, every request and emitted barrier goes to the barrier log (RHI/PortSwitches.h).
 */
class FRT_CORE_API CBarrierBatch
{
public:
	// Both assert, in Debug and Development, what the engine never asks and the replay could not pass on: a transition
	// between two states of one D3D12 state (nvrhi's commit emits none), and a transition of a CPU-visible buffer
	// (nvrhi's tracker ignores its state) or of a buffer to or from an acceleration structure's state (nvrhi's commit
	// emits no transition there; a structure is an nvrhi object, with a Transition of its own). D3D12 allows none of
	// those barriers, so the native path would emit one the debug layer rejects, while the replay's nothing loses no
	// barrier the GPU needs.
	void Transition (SGpuTexture& Texture, nvrhi::ResourceStates After);
	void Transition (SGpuBuffer& Buffer, nvrhi::ResourceStates After);
	// Interim until W11 (brief 4.13): the call sites still name D3D12 states, converted here bit for bit
	// (port::ToNvrhiStates), so a state skips or records exactly as it did as a D3D12 state.
	void Transition (SGpuTexture& Texture, D3D12_RESOURCE_STATES After);
	void Transition (SGpuBuffer& Buffer, D3D12_RESOURCE_STATES After);
	// Asserts that the texture is in UnorderedAccess: a UAV barrier orders two unordered accesses. One on a texture that
	// does not exist logs "[rhi] error: ..." in every configuration first: the replay has nothing to pass on, where the
	// native path emits D3D12's UAV barrier over every UAV access.
	void Uav (const SGpuTexture& Texture);
	// Asserts that the buffer is in UnorderedAccess; a buffer that does not exist is reported as a texture is.
	void Uav (const SGpuBuffer& Buffer);
	// One end of an nvrhi acceleration structure's bracket around its build or compaction (brief 2.6, 4.6): After is
	// AccelStructWrite, or the structure's home, AccelStructBuildBlas for a BLAS and AccelStructRead for a TLAS, where
	// nvrhi creates its data buffer and where its tracker starts every command list (keepInitialState,
	// d3d12-raytracing.cpp:907-908). The engine keeps no state for a structure, so the request's Before is the
	// bracket's: the home before the Write, AccelStructWrite before the return. Every request is a real one (no
	// exact-equality skip, no Uav for a structure), and a bracket opens and closes in one batch: Debug and Development
	// assert a structure, an After of those two, a Write on a structure this batch has not moved to AccelStructWrite and
	// a return home of one it has. nvrhi's legacy commit emits each as a UAV barrier when it is the structure's only
	// pending barrier (d3d12-state-tracking.cpp:282-283), so a bracket needs a flush after its Write, before the build,
	// and one after its return home, before anything reads the structure.
	void Transition (nvrhi::rt::IAccelStruct* AccelStruct, nvrhi::ResourceStates After);
	// Asserts, in Debug and Development, that every bracket the batch opened was closed in it. A structure left in
	// AccelStructWrite would go home only at the list's close(), which returns every keepInitialState buffer to its
	// initial state (d3d12-commandlist.cpp:341-344), after whatever read it in between; the native path would emit no
	// barrier for it at all.
	~CBarrierBatch ();
	// The replay (brief 2.6): each request in the order recorded, a texture's as beginTrackingTextureState(Before) and
	// setTextureState(After) over every subresource, a buffer's as beginTrackingBufferState(Before) and
	// setBufferState(After), with a commit first when the request would change a buffer that already has a barrier
	// pending (nvrhi would OR the two into one), a structure's as setAccelStructState(After), with a commit first when it
	// already has a barrier pending, then a last commit. nvrhi writes each commit into the D3D12 list at once, in one
	// ResourceBarrier call.
	// Interim until W11: FRT_PORT_NATIVE_BARRIERS=1 keeps the native path, one ResourceBarrier call on the D3D12 list
	// under CommandList with a barrier per request (a transition of every subresource, as D3D12 states, or a UAV
	// barrier, on a structure's data buffer for each of its requests), the barriers the batch emitted before the states
	// became nvrhi's, exactly.
	void Flush (nvrhi::ICommandList* CommandList);

private:
	struct SRequest
	{
		nvrhi::ITexture* Texture = nullptr;          // the resource: a texture, a buffer or an acceleration structure
		nvrhi::IBuffer* Buffer = nullptr;
		nvrhi::rt::IAccelStruct* AccelStruct = nullptr;
		nvrhi::ResourceStates Before = nvrhi::ResourceStates::Unknown;
		nvrhi::ResourceStates After = nvrhi::ResourceStates::Unknown;
		// Interim until W11: the native path's barrier type. The replay needs only the states, and of a structure's
		// request only After: its Before, derived from the bracket, is read by the barrier log alone (interim until W11
		// too, brief 4.13).
		bool bNativeUav = false;
	};

	void Record (const SRequest& Request);
	void FlushNative (nvrhi::ICommandList* CommandList);

	std::vector<SRequest> Requests;
	// The replay's buffers and acceleration structures with a barrier pending, per flush: a structure's barrier is one on
	// its data buffer, which nvrhi keeps to itself, so the structure stands for it.
	std::vector<nvrhi::IResource*> PendingBuffers;
	std::vector<D3D12_RESOURCE_BARRIER> NativeBarriers;   // the native path's, reused from flush to flush
	std::vector<nvrhi::rt::IAccelStruct*> AccelStructsInWrite;   // the structures this batch moved to AccelStructWrite
};


/**
 * Owner of GPU object lifetimes and of the bindless table. Textures and buffers are nvrhi's objects, and their
 * bindless views are written into nvrhi's shader-visible heap through the table.
 *
 * Nothing a submitted command list may still touch is released immediately: DeferRelease
 * parks the reference until the fence value of the frame currently being recorded has been
 * reached. CRenderer drives it - BeginFrame(fence value this frame will signal) and
 * ProcessDeferredReleases(completed fence value) after every fence wait.
 */
class FRT_CORE_API CDevice
{
public:
	// The bindless table first, before anything allocates from nvrhi's shader-visible heap, so it starts at heap
	// index 0 (R29). LiveObjects: the backend's guard, to which every nvrhi object created here is added; it outlives
	// this.
	void Init (nvrhi::IDevice* NvrhiDevice, const SDeviceCaps& Caps, CLiveNvrhiObjects& LiveObjects);
	// The caller has flushed: the deferred releases, then the table, then the rest (brief 6.1 step 5).
	void Shutdown ();

	nvrhi::IDevice* GetNvrhi () const { return NvrhiDevice; }
	// Interim until W8 (brief 4.13): pipelines, the path tracer's state objects and the radiance cache's caps still
	// call D3D12.
	ID3D12Device5* GetNativeDevice () const { return Device; }
	// Interim until W10 (brief 4.13, N14): nvrhi's D3D12 device under NvrhiDevice, cached once at Init from
	// getNativeObject(Nvrhi_D3D12_Device), never a cast of the validation layer's wrapper: its descriptor heaps, for
	// what still binds them natively and for ImGui's handles.
	nvrhi::d3d12::IDevice* GetNativeNvrhiDevice () const { return NativeNvrhiDevice; }
	// Interim until W10: nvrhi's two shader-visible heaps, CBV/SRV/UAV (the bindless table's) then sampler, as
	// SetDescriptorHeaps takes them. The native root binders, the UI pass and ImGui bind both.
	void GetNativeShaderVisibleHeaps (ID3D12DescriptorHeap* (&OutHeaps)[2]) const;
	const SDeviceCaps& GetCaps () const { return Caps; }

	CBindlessTable& GetBindless () { return Bindless; }
	CCpuDescriptorHeap& GetRtvHeap () { return RtvHeap; }
	CCpuDescriptorHeap& GetDsvHeap () { return DsvHeap; }
	CUploadRing& GetUploadRing () { return UploadRing; }

	// Frame bookkeeping.
	void BeginFrame (uint32 FrameSlot, uint64 SubmissionFenceValue);
	void ProcessDeferredReleases (uint64 CompletedFenceValue);
	uint64 GetSubmissionFenceValue () const { return SubmissionFence; }
	// After a full queue flush between BeginFrame and the frame's signal: the value BeginFrame
	// set has just been signalled by the flush, so releases deferred from here on must wait for
	// the next one instead (see CRenderer::FlushCommandQueue).
	void SetSubmissionFenceValue (uint64 Value) { SubmissionFence = Value; }

	// Lifetime. Destroy retires the object and its slots with this frame's fence (R30).
	void DeferRelease (ComPtr<IUnknown> Object);
	void DeferRelease (ComPtr<ID3D12Resource> Resource);
	void DeferRelease (nvrhi::IResource* Object);
	void DeferFreeDescriptor (uint32 BindlessIndex);
	void DeferFreeRtv (uint32 Index);
	void DeferFreeDsv (uint32 Index);
	void Destroy (SGpuBuffer& Buffer);
	void Destroy (SGpuTexture& Texture);

	// Creation through nvrhi, the one way in the end state (brief 2.4). Desc.keepInitialState must be false
	// (asserted): the engine owns the states, and the texture starts in Desc.initialState. A texture that is a shader
	// resource gets an SRV slot over every mip (in GetSrvFormat), isUAV one UAV slot per mip, a render target an RTV or
	// DSV in the engine's CPU heaps (until W8). A buffer's Desc.byteSize is the requested size: the allocation is
	// AlignUp(byteSize, 16) and its views cover byteSize (BufferRange(0, byteSize), R12); a CPU-visible buffer is
	// mapped once here. The slots' views are written through the bindless table (writeDescriptorTable).
	SGpuTexture CreateTexture (const nvrhi::TextureDesc& Desc, const STextureViews& Views = {});
	SGpuBuffer CreateBuffer (const nvrhi::BufferDesc& Desc, const SBufferViews& Views = {});
	// Interim until W11 (brief 4.13): today's descriptions, converted (RHI/PortConversions.h). In Debug the resource
	// nvrhi created is compared with the one today's code created.
	SGpuBuffer CreateBuffer (const SBufferDesc& Desc);
	SGpuTexture CreateTexture (const STextureDesc& Desc);
	// The format of a texture's SRV, always explicit (brief 4.3): Views.SrvFormat, else the texture's own, and a depth
	// texture's read as R32_FLOAT.
	static nvrhi::Format GetSrvFormat (const nvrhi::TextureDesc& Desc, const STextureViews& Views);

	// Uploads, recorded where they are called (R22): a batch transition to CopyDest, nvrhi's upload copy, a batch
	// transition to FinalState, which the object records. nvrhi copies the data into the command list's upload pool
	// at once, and reuses a chunk of that pool once the GPU has executed the frames that used it (the renderer
	// replaces the list when the pool has grown large, Q13). Null Data uploads zeros (R23).
	void UploadBuffer (nvrhi::ICommandList* CommandList, SGpuBuffer& Destination, const void* Data,
		uint64 Size, uint64 DestinationOffset, nvrhi::ResourceStates FinalState);
	// MipData holds MipCount mips from mip 0, each in tight rows of 4-byte texels: its row pitch is the mip's width x 4.
	void UploadTexture (nvrhi::ICommandList* CommandList, SGpuTexture& Destination,
		const void* const* MipData, uint32 MipCount, nvrhi::ResourceStates FinalState);
	// Interim until W11, as CBarrierBatch's D3D12 Transition overloads: the call sites' D3D12 final states, converted
	// bit for bit (port::ToNvrhiStates).
	void UploadBuffer (nvrhi::ICommandList* CommandList, SGpuBuffer& Destination, const void* Data,
		uint64 Size, uint64 DestinationOffset, D3D12_RESOURCE_STATES FinalState);
	void UploadTexture (nvrhi::ICommandList* CommandList, SGpuTexture& Destination,
		const void* const* MipData, uint32 MipCount, D3D12_RESOURCE_STATES FinalState);

private:
	struct SPendingRelease
	{
		uint64 FenceValue = 0u;
		ComPtr<IUnknown> Object;
		nvrhi::RefCountPtr<nvrhi::IResource> NvrhiObject;
	};

	struct SPendingDescriptor
	{
		uint64 FenceValue = 0u;
		uint32 Index = InvalidDescriptorIndex;
		uint8 Heap = 0u; // 0 bindless, 1 rtv, 2 dsv
	};

	nvrhi::IDevice* NvrhiDevice = nullptr;
	CLiveNvrhiObjects* LiveObjects = nullptr;
	ID3D12Device5* Device = nullptr;   // the D3D12 device under NvrhiDevice
	nvrhi::d3d12::IDevice* NativeNvrhiDevice = nullptr;   // nvrhi's D3D12 device under NvrhiDevice (N14)
	SDeviceCaps Caps;

	CBindlessTable Bindless;
	CCpuDescriptorHeap RtvHeap;
	CCpuDescriptorHeap DsvHeap;
	CUploadRing UploadRing;

	std::mutex ReleaseMutex;
	std::deque<SPendingRelease> PendingReleases;
	std::deque<SPendingDescriptor> PendingDescriptors;

	uint64 SubmissionFence = 1u;
};
}
