#include "Profiler/RayCounters.h"

#include <cstring>

#include "Asserts.h"
#include "Graphics/Render/RHI/Device.h"


namespace frt::profiler
{
static constexpr uint64 kCounterBytes = CRayCounters::GetBufferBytes();

nvrhi::BufferDesc CRayCounters::MakeCounterBufferDesc ()
{
	// The shaders' RWByteAddressBuffer through ResourceDescriptorHeap: a raw view of a buffer that allows unordered
	// access. nvrhi creates it on the default heap in COMMON, where its engine state starts
	// (CDevice::GetCreationState).
	nvrhi::BufferDesc desc;
	desc.byteSize = kCounterBytes;
	desc.canHaveUAVs = true;
	desc.canHaveRawViews = true;
	desc.cpuAccess = nvrhi::CpuAccessMode::None;
	desc.keepInitialState = false;
	desc.debugName = "RayCounters";
	return desc;
}

nvrhi::BufferDesc CRayCounters::MakeZeroBufferDesc ()
{
	// The upload heap, which nvrhi creates in GENERIC_READ, where it stays: the batch never moves a CPU-visible buffer,
	// and nvrhi's tracker ignores its state.
	nvrhi::BufferDesc desc;
	desc.byteSize = kCounterBytes;
	desc.cpuAccess = nvrhi::CpuAccessMode::Write;
	desc.keepInitialState = false;
	desc.debugName = "RayCountersZero";
	return desc;
}

nvrhi::BufferDesc CRayCounters::MakeReadbackBufferDesc ()
{
	// The readback heap, which nvrhi creates in COPY_DEST, where it stays, as the exposure readback's slots do.
	nvrhi::BufferDesc desc;
	desc.byteSize = kCounterBytes;
	desc.cpuAccess = nvrhi::CpuAccessMode::Read;
	desc.initialState = nvrhi::ResourceStates::CopyDest;
	desc.keepInitialState = false;
	desc.debugName = "RayCountersReadback";
	return desc;
}

void CRayCounters::Init (graphics::rhi::CDevice& Device, uint32 InFrameCount)
{
	frt_assert(InFrameCount > 0u);
	FrameCount = InFrameCount;
	CurrentFrame = FrameCount - 1u;   // first BeginFrame wraps to 0
	bWarmedUp = false;

	// The counter buffer first. CreateBuffer allocates its UAV slot and writes the raw view over the bytes asked for
	// (26 elements from 0) through the bindless table: the table's first allocation, so slot 0, as it always was. The
	// slot reaches the shaders through b1 alone, so nothing but this would show it moved.
	graphics::rhi::SBufferViews counterViews;
	counterViews.Uav = graphics::rhi::EBufferViewKind::Raw;
	Counter = Device.CreateBuffer(MakeCounterBufferDesc(), counterViews);
	frt_assert(Counter.Uav == 0u);

	// Mapped once by CreateBuffer, with an empty read range, and zeroed here once over the bytes the clear copies.
	Zero = Device.CreateBuffer(MakeZeroBufferDesc());
	std::memset(Zero.Mapped, 0, static_cast<size_t>(kCounterBytes));

	// Mapped once by CreateBuffer and read in BeginFrame, FrameCount frames after the resolve that wrote it.
	Readbacks.Clear();
	FrameRecorded.Clear();
	for (uint32 i = 0; i < FrameCount; ++i)
	{
		Readbacks.Add(Device.CreateBuffer(MakeReadbackBufferDesc()));
		FrameRecorded.Add(false);
	}
}

void CRayCounters::Shutdown (graphics::rhi::CDevice& Device)
{
	// The slot and every buffer retire with the frame's fence, the CPU-visible ones unmapped first (CDevice::Destroy);
	// CDevice::Shutdown retires the queue.
	Device.Destroy(Counter);
	Device.Destroy(Zero);
	for (graphics::rhi::SGpuBuffer& readback : Readbacks)
	{
		Device.Destroy(readback);
	}
	Readbacks.Clear();
	FrameRecorded.Clear();
	FrameCount = 0u;
}

void CRayCounters::BeginFrame ()
{
	if (FrameCount == 0u)
	{
		return;
	}

	CurrentFrame = (CurrentFrame + 1u) % FrameCount;

	if (bWarmedUp)
	{
		ReadbackFrame(CurrentFrame);
	}
	bWarmedUp = bWarmedUp || (CurrentFrame + 1u == FrameCount);

	FrameRecorded[CurrentFrame] = false;
}

void CRayCounters::ClearForFrame (nvrhi::ICommandList* CommandList)
{
	if (!CommandList || !Counter.IsValid())
	{
		return;
	}
	// From Common at the first clear, the buffer's creation state, and from UnorderedAccess after it, where the last
	// resolve left it. Each transition is flushed alone, so each is a ResourceBarrier call of its own, as before, and
	// the first is flushed before the copy: a batch transition only records, and the copy commits nothing of the batch.
	// With automatic barriers off the copy requires no state either: it is the CopyBufferRegion of before.
	graphics::rhi::CBarrierBatch barriers;
	barriers.Transition(Counter, nvrhi::ResourceStates::CopyDest);
	barriers.Flush(CommandList);
	CommandList->copyBuffer(Counter.Buffer, 0u, Zero.Buffer, 0u, kCounterBytes);
	barriers.Transition(Counter, nvrhi::ResourceStates::UnorderedAccess);
	barriers.Flush(CommandList);
}

void CRayCounters::ResolveFrame (nvrhi::ICommandList* CommandList)
{
	if (!CommandList || !Counter.IsValid() || FrameCount == 0u)
	{
		return;
	}
	// As the clear: each transition flushed alone, the first before the copy into the frame slot's readback buffer.
	graphics::rhi::CBarrierBatch barriers;
	barriers.Transition(Counter, nvrhi::ResourceStates::CopySource);
	barriers.Flush(CommandList);
	CommandList->copyBuffer(Readbacks[CurrentFrame].Buffer, 0u, Counter.Buffer, 0u, kCounterBytes);
	barriers.Transition(Counter, nvrhi::ResourceStates::UnorderedAccess);
	barriers.Flush(CommandList);
	FrameRecorded[CurrentFrame] = true;
}

void CRayCounters::ReadbackFrame (uint32 FrameSlot)
{
	if (!FrameRecorded[FrameSlot])
	{
		return;
	}
	// The renderer's BeginFrame has waited for the fence of the frame that wrote the slot; CDevice mapped it once.
	LastTotals = ReadTotals(Readbacks[FrameSlot].Mapped);
}

SRayCounters CRayCounters::ReadTotals (const uint8* Data)
{
	// The shaders add to the low word at slot x 8 and carry into the high word after it: a little-endian uint64.
	SRayCounters totals;
	for (uint32 i = 0; i < RC_Count; ++i)
	{
		std::memcpy(&totals.Values[i], Data + i * sizeof(uint64), sizeof(uint64));
	}
	return totals;
}
}
