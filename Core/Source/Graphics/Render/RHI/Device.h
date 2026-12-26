#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

#include "Containers/String.h"
#include "Graphics/Render/RHI/BindlessTable.h"
#include "Graphics/Render/RHI/GlobalBindings.h"
#include "Graphics/Render/RHI/GpuBackend.h"
#include "Graphics/Render/RHI/GpuHeapAllocator.h"
#include "Graphics/Render/RHI/GpuResources.h"


namespace frt::graphics::rhi
{
/**
 * The guard that no nvrhi object outlives nvrhi's device (brief 4.3 and 6.1, R30). Every nvrhi object CDevice, the
 * renderer and the backend create whose destructor uses the device's state is added here and held here as well, until
 * a sweep finds that nothing else holds it and releases it: textures, buffers and staging textures, the bindless table,
 * the global binding layout, sets, volatile constant buffers and samplers, the compute, ray-tracing and graphics
 * pipelines, the shader tables, acceleration structures, framebuffers, the profiler's timer queries, the back buffers'
 * wraps and the frame lists, and ImGui's textures, buffers and pipeline; not the bindless layout, the compute shaders
 * or the shader libraries (brief rule 4.0.9).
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
	// Lets go of Object's entries without a report: an object kept for the process (CDevice::Abandon), whose caller holds a
	// reference it never releases, so the object is never destroyed and never uses the device's state.
	void Forget (nvrhi::IResource* Object);

private:
	struct SEntry
	{
		nvrhi::RefCountPtr<nvrhi::IResource> Object;
		FString Description;
	};


	std::mutex Mutex;
	std::vector<SEntry> Entries;
};


/**
 * Every resource state change the engine makes goes through a batch (brief 2.6). Transition records a request
 * {resource, State, After} and sets the engine state at once, unless the state is already the target: the
 * exact-equality skip of before. Uav records a UAV barrier, {UnorderedAccess, UnorderedAccess}. An acceleration
 * structure is an nvrhi object, not an engine buffer, and has no engine state: its Transition records one end of the
 * bracket around its build or compaction, in nvrhi's own states. Flush replays the requests, in the order recorded,
 * into nvrhi's tracker of the command list and commits them there, so nvrhi emits the barriers.
 */
class FRT_CORE_API CBarrierBatch
{
public:
	// Both assert, in Debug and Development, what the engine never asks: a state that is no engine state, the one nvrhi
	// value of a D3D12 state (brief 2.6), which is not Unknown, holds no bit that nvrhi converts into a D3D12 bit
	// another of its bits also gives (ConstantBuffer, Present, AccelStructWrite and the like) and holds Common only
	// alone. Two different engine states are then two D3D12 states, so the exact-equality skip decides as on D3D12
	// states and nvrhi's commit emits every transition recorded (it emits none between two nvrhi states of one D3D12
	// state). The buffer's also asserts what the replay could not pass on: a transition of a CPU-visible buffer
	// (nvrhi's tracker ignores its state) or to or from a state nvrhi converts into RAYTRACING_ACCELERATION_STRUCTURE
	// (its commit emits no transition there; a structure is an nvrhi object, with a Transition of its own).
	void Transition (SGpuTexture& Texture, nvrhi::ResourceStates After);
	void Transition (SGpuBuffer& Buffer, nvrhi::ResourceStates After);
	// Asserts that the texture is in UnorderedAccess: a UAV barrier orders two unordered accesses. One on a texture
	// that does not exist logs "[rhi] error: ..." in every configuration first: the replay has nothing to pass on, as
	// nvrhi's tracker cannot express D3D12's UAV barrier over every UAV access.
	void Uav (const SGpuTexture& Texture);
	// Asserts that the buffer is in UnorderedAccess; a buffer that does not exist is reported as a texture is.
	void Uav (const SGpuBuffer& Buffer);
	// One end of an nvrhi acceleration structure's bracket around its build or compaction (brief 2.6, 4.6): After is
	// AccelStructWrite, or the structure's home, AccelStructBuildBlas for a BLAS and AccelStructRead for a TLAS, where
	// nvrhi creates its data buffer and where its tracker starts every command list (keepInitialState,
	// d3d12-raytracing.cpp:907-908). The engine keeps no state for a structure, so the request carries After alone:
	// nvrhi's tracker holds the structure's state, the home before the Write, AccelStructWrite before the return. Every
	// request is a real one (no exact-equality skip, no Uav for a structure), and a bracket opens and closes in one
	// batch: Debug and Development assert a structure, an After of those two, a Write on a structure this batch has not
	// moved to AccelStructWrite and a return home of one it has. nvrhi's legacy commit emits each as a UAV barrier when
	// it is the structure's only pending barrier (d3d12-state-tracking.cpp:282-283), so a bracket needs a flush after
	// its Write, before the build, and one after its return home, before anything reads the structure.
	void Transition (nvrhi::rt::IAccelStruct* AccelStruct, nvrhi::ResourceStates After);
	// Asserts, in Debug and Development, that every bracket the batch opened was closed in it. A structure left in
	// AccelStructWrite would go home only at the list's close(), which returns every keepInitialState buffer to its
	// initial state (d3d12-commandlist.cpp:341-344), after whatever read it in between.
	~CBarrierBatch ();
	// The replay (brief 2.6): each request in the order recorded, a texture's as beginTrackingTextureState(Before) and
	// setTextureState(After) over every subresource, a buffer's as beginTrackingBufferState(Before) and
	// setBufferState(After), with a commit first when the request would change a buffer that already has a barrier
	// pending (nvrhi would OR the two into one), a structure's as setAccelStructState(After), with a commit first when it
	// already has a barrier pending, then a last commit. nvrhi writes each commit into the D3D12 list at once, in one
	// ResourceBarrier call.
	void Flush (nvrhi::ICommandList* CommandList);

private:
	struct SRequest
	{
		nvrhi::ITexture* Texture = nullptr;   // the resource: a texture, a buffer or an acceleration structure
		nvrhi::IBuffer* Buffer = nullptr;
		nvrhi::rt::IAccelStruct* AccelStruct = nullptr;
		nvrhi::ResourceStates Before = nvrhi::ResourceStates::Unknown;
		nvrhi::ResourceStates After = nvrhi::ResourceStates::Unknown;
	};


	void Record (const SRequest& Request);

	std::vector<SRequest> Requests;
	// The replay's buffers and acceleration structures with a barrier pending, per flush: a structure's barrier is one on
	// its data buffer, which nvrhi keeps to itself, so the structure stands for it.
	std::vector<nvrhi::IResource*> PendingBuffers;
	std::vector<nvrhi::rt::IAccelStruct*> AccelStructsInWrite;   // the structures this batch moved to AccelStructWrite
};


/**
 * Where CDevice::CreateBuffer and CreateTexture put a resource (asset-manager M9a decision 28). With Allocator, placed in one
 * of its heaps: the description made virtual, its get*MemoryRequirements asked, the allocator's range bound
 * (bind*Memory) and recorded in the resource's Placed, which CDevice::Destroy retires with the object, so the range returns
 * to the allocator only once the release fence passed. Without, committed, as every resource was before M9a. Only the asset
 * pools place, with allocators of the device's own (CreateHeapAllocator); engine targets and acceleration structures stay
 * committed. M13 appends its memory tag here as a member, not as another parameter.
 */
struct SGpuPlacement
{
	CGpuHeapAllocator* Allocator = nullptr;
};


/**
 * Owner of GPU object lifetimes, of the bindless table and of the global bindings (CGlobalBindings: the layout, the
 * volatile constant buffers, the samplers and the sets every program binds). Textures and buffers are nvrhi's objects,
 * and their bindless views are written into nvrhi's shader-visible heap through the table.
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
	// index 0 (R29), then the global bindings, which take no descriptor until their first set. LiveObjects: the
	// backend's guard, to which every nvrhi object created here is added; it outlives this.
	void Init (nvrhi::IDevice* NvrhiDevice, const SDeviceCaps& Caps, CLiveNvrhiObjects& LiveObjects);
	// The caller has flushed: the global bindings into the deferred releases, the deferred releases, then the table,
	// then the rest (brief 6.1 steps 4 and 5).
	void Shutdown ();

	nvrhi::IDevice* GetNvrhi () const { return NvrhiDevice; }
	const SDeviceCaps& GetCaps () const { return Caps; }

	CBindlessTable& GetBindless () { return Bindless; }
	CGlobalBindings& GetBindings () { return Bindings; }
	const CGlobalBindings& GetBindings () const { return Bindings; }

	// Frame bookkeeping: the fence value the frame being recorded will signal, which keys its releases.
	void BeginFrame (uint64 SubmissionFenceValue);
	void ProcessDeferredReleases (uint64 CompletedFenceValue);
	uint64 GetSubmissionFenceValue () const { return SubmissionFence; }
	// After a full queue flush between BeginFrame and the frame's signal: the value BeginFrame
	// set has just been signalled by the flush, so releases deferred from here on must wait for
	// the next one instead (see CRenderer::FlushCommandQueue).
	void SetSubmissionFenceValue (uint64 Value) { SubmissionFence = Value; }

	// Lifetime. Destroy retires the object and its slots with this frame's fence (R30). A placed resource (an SGpuBuffer or
	// SGpuTexture CreateBuffer or CreateTexture placed) leaves only through Destroy, which frees its views too: one released
	// through DeferRelease still returns its range with its fence, but says so in an [rhi] error line, as its views leak.
	void DeferRelease (nvrhi::IResource* Object);
	void DeferFreeDescriptor (uint32 BindlessIndex);
	void Destroy (SGpuBuffer& Buffer);
	void Destroy (SGpuTexture& Texture);

	// The release of a resource that a GPU write the engine can no longer wait for may still reach: the destination of a
	// DirectStorage batch whose I/O thread never reported, which an asset pool destroyed with that batch in flight keeps
	// (LeakInFlight; asset-manager M9a cross-piece finding G3-1). Destroy would retire it with the frame fence, which no
	// DirectStorage write is ordered against, and Shutdown would then free it and its placement heap under a late write. So it
	// is kept for the process: its nvrhi object keeps a reference that is never let go (the D3D12 resource, and a placed one's
	// heap, which the object holds, outlive every write), the live-object guard forgets it (never destroyed, it never uses the
	// device's state), and a placed one's range never returns to its allocator while the device lives (Shutdown gives it back
	// to the allocator's bookkeeping as the allocator goes; the heap stays with the object). Its bindless slots go as Destroy's
	// do: nothing reads them any more. Counted (GetAbandonedStats); Shutdown logs one [rhi] line when any was. Main thread.
	void Abandon (SGpuBuffer& Buffer);
	void Abandon (SGpuTexture& Texture);


	struct SAbandonedStats
	{
		uint32 Resources = 0u;     // abandoned since Init
		uint64 PlacedBytes = 0u;   // the ranges they keep in the device's placement heaps
	};


	[[nodiscard]] SAbandonedStats GetAbandonedStats () const { return Abandoned; }

	// Creation through nvrhi, the one way in the end state (brief 2.4). Desc.keepInitialState must be false
	// (asserted): the engine owns the states, and the texture starts in Desc.initialState. A texture that is a shader
	// resource gets an SRV slot over every mip (in GetSrvFormat), isUAV one UAV slot per mip, and a render target no view
	// here: its framebuffers make their own, and nvrhi's clears theirs (brief 2.4). A buffer's Desc.byteSize is the
	// requested size: the allocation is AlignUp(byteSize, 16) and its views cover byteSize (BufferRange(0, byteSize),
	// R12); a CPU-visible buffer is mapped once here. The slots' views are written through the bindless table
	// (writeDescriptorTable).
	// Placement (SGpuPlacement, asset-manager M9a decision 28): a placed resource is made at exactly the description's size,
	// as a committed one is (placed memory is not zeroed: its writer covers every byte), in the state a committed one starts
	// in (GetCreationState; only default-heap buffers are placed, asserted, so a placed buffer starts in Common), and its
	// views are the same. Its range (Placed) returns to its allocator through Destroy, once the release fence is reached; a
	// creation that throws after the bind returns it at once (nothing used the resource). A device that cannot place (a
	// resource heap tier 1 device, on which nvrhi's heaps take render targets and depth textures only) refuses placement in
	// one [rhi] line, and every resource asked to be placed on it from then on is committed (Placed invalid).
	SGpuTexture CreateTexture (
		const nvrhi::TextureDesc& Desc,
		const STextureViews& Views = {},
		SGpuPlacement Placement = {});
	SGpuBuffer CreateBuffer (
		const nvrhi::BufferDesc& Desc,
		const SBufferViews& Views = {},
		SGpuPlacement Placement = {});
	// A placement allocator of the device's own, named Name ("GpuTextures", "GpuGeometry": one per asset pool, decision 28).
	// Main thread, after Init. It lives until Shutdown, which destroys it after its last ProcessDeferredReleases, so neither a
	// range Destroy retired nor an empty heap outlives it.
	CGpuHeapAllocator& CreateHeapAllocator (FStringView Name);
	// The device's allocators' figures, summed (M13 reads this one figure).
	[[nodiscard]] SGpuHeapAllocatorStats GetHeapAllocatorStats () const;
	// The format of a texture's SRV, always explicit (brief 4.3): Views.SrvFormat, else the texture's own, and a depth
	// texture's read as R32_FLOAT.
	static nvrhi::Format GetSrvFormat (const nvrhi::TextureDesc& Desc, const STextureViews& Views);
	// The engine state of a resource nvrhi has just created from Desc, the one nvrhi value of the D3D12 state nvrhi
	// creates it in (brief 2.6, 4.12). A texture: its initial state (d3d12-texture.cpp:344), but Common for Present and
	// for Unknown, which nvrhi creates in D3D12's COMMON; Debug and Development assert that it is an engine state
	// (CBarrierBatch::Transition). A buffer, by its CPU access, as d3d12-buffer.cpp:117-134 creates it: on the default
	// heap Common, whatever its initial state says (asserted to hold no acceleration structure's state), on the
	// readback heap CopyDest (asserted not to ask for nvrhi's ResolveDest heap), on the upload heap the nvrhi bits of
	// D3D12's GENERIC_READ, which no request reads, as no CPU-visible buffer is ever transitioned. CreateTexture,
	// CreateBuffer and the back buffers' wrap start a resource's engine state here.
	static nvrhi::ResourceStates GetCreationState (const nvrhi::TextureDesc& Desc);
	static nvrhi::ResourceStates GetCreationState (const nvrhi::BufferDesc& Desc);

	// Uploads, recorded where they are called (R22): a batch transition to CopyDest, nvrhi's upload copy, a batch
	// transition to FinalState, which the object records. nvrhi copies the data into the command list's upload pool
	// at once, and reuses a chunk of that pool once the GPU has executed the frames that used it (the renderer
	// replaces the list when the pool has grown large, Q13). Null Data uploads zeros (R23).
	void UploadBuffer (
		nvrhi::ICommandList* CommandList,
		SGpuBuffer& Destination,
		const void* Data,
		uint64 Size,
		uint64 DestinationOffset,
		nvrhi::ResourceStates FinalState);
	// MipData holds MipCount mips from mip 0, each in tight rows of 4-byte texels: its row pitch is the mip's width x 4.
	void UploadTexture (
		nvrhi::ICommandList* CommandList,
		SGpuTexture& Destination,
		const void* const* MipData,
		uint32 MipCount,
		nvrhi::ResourceStates FinalState);

private:
	// An object to release once its fence is reached, and for a placed one its range and the allocator the range returns to
	// then (decision 28: never before the release fence of its resource, so no write lands in a reused range).
	struct SPendingRelease
	{
		uint64 FenceValue = 0u;
		nvrhi::RefCountPtr<nvrhi::IResource> NvrhiObject;
		SGpuHeapRange Range;
		CGpuHeapAllocator* Allocator = nullptr;
	};


	// A live placed resource: its object, held, so its address names no other object while it is recorded; the allocator
	// its range returns to (an SGpuHeapRange names a heap of its allocator, not the allocator) and the range.
	struct SPlacedRecord
	{
		nvrhi::RefCountPtr<nvrhi::IResource> Object;
		CGpuHeapAllocator* Allocator = nullptr;
		SGpuHeapRange Range;
	};


	// The placement path of CreateBuffer and CreateTexture: Buffer or Texture (one of them), created virtual from a
	// description named Name, is given a range of Allocator's (its get*MemoryRequirements) and bound there (bind*Memory).
	// Returns the range; throws as a failed creation does when no range can be had, or when the bind fails on a device that
	// places (that resource fails alone). A bind that fails before any placement bound on the device is told apart by
	// ProbePlacement: when the probe cannot bind either, the device cannot place (resource heap tier 1, on which nvrhi's heaps
	// take render targets and depth textures only, d3d12-device.cpp:1313-1316): one line says so, placement is refused from
	// then on, and nullopt tells the caller to create the resource committed.
	std::optional<SGpuHeapRange> Place (
		nvrhi::IBuffer* Buffer,
		nvrhi::ITexture* Texture,
		CGpuHeapAllocator& Allocator,
		FStringView Name);
	// Whether this device places at all: a small buffer created virtual and bound at offset 0 of a small heap of its own,
	// both released at once, never used.
	bool ProbePlacement ();
	// A placed resource's record, once its creation can no longer throw (main thread, as creation is).
	void RecordPlaced (nvrhi::IResource* Object, CGpuHeapAllocator& Allocator, const SGpuHeapRange& Range);
	// The release of Object with this frame's fence, and of its range when it is placed (its record goes): Destroy's, or
	// (bThroughDestroy false) DeferRelease's, which says that a placed resource should have gone through Destroy.
	// Returns the range retired with it (invalid for an object that is not placed).
	SGpuHeapRange Retire (nvrhi::IResource* Object, bool bThroughDestroy);
	// Abandon's object: the process's reference taken, the guard's entry forgotten, a placed one's record moved to
	// AbandonedRanges. Returns its range (invalid for an object that is not placed).
	SGpuHeapRange Keep (nvrhi::IResource* Object);


	// A bindless slot to free once its fence is reached.
	struct SPendingDescriptor
	{
		uint64 FenceValue = 0u;
		uint32 Index = InvalidDescriptorIndex;
	};


	nvrhi::IDevice* NvrhiDevice = nullptr;
	CLiveNvrhiObjects* LiveObjects = nullptr;
	SDeviceCaps Caps;

	CBindlessTable Bindless;
	CGlobalBindings Bindings;

	std::mutex ReleaseMutex;
	std::deque<SPendingRelease> PendingReleases;
	std::deque<SPendingDescriptor> PendingDescriptors;

	// CreateHeapAllocator's, in creation order; destroyed in Shutdown after its last deferred releases.
	std::vector<std::unique_ptr<CGpuHeapAllocator>> HeapAllocators;
	// Each live placed resource's record, by its nvrhi object, under ReleaseMutex (DeferRelease looks every object up):
	// written once its creation completed, taken by Destroy or DeferRelease, which retire the range with the object.
	std::unordered_map<const nvrhi::IResource*, SPlacedRecord> PlacedResources;


	// The ranges of the placed resources Abandon kept, under ReleaseMutex: never returned while the device lives.
	struct SAbandonedRange
	{
		CGpuHeapAllocator* Allocator = nullptr;
		SGpuHeapRange Range;
	};


	std::vector<SAbandonedRange> AbandonedRanges;
	SAbandonedStats Abandoned;        // main thread
	bool bPlacementWorks = false;     // a placement (or the probe) has bound on this device
	bool bPlacementRefused = false;   // neither its first placement nor the probe could bind: it cannot place

	uint64 SubmissionFence = 1u;
};
}
