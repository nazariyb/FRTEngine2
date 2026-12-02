#pragma once

#include <memory>

#include <nvrhi/nvrhi.h>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * Placement of asset GPU memory (AssetManager-Design §8.6, §16.5; port brief §7.2 M9a and Q20; M9a decisions 23, 28, 29;
 * pieces S0b and H9): heaps of GpuHeapBlockBytes from nvrhi::IDevice::createHeap(DeviceLocal), sub-allocated out of band (the
 * CPU TLSF writes in-band headers and cannot manage GPU memory) and handed to CDevice::CreateBuffer and CreateTexture through
 * SGpuPlacement (RHI/Device.h), which create the resource virtual, ask its memory requirements and bind it at the range's
 * offset. The allocators belong to CDevice (CDevice::CreateHeapAllocator, one per asset pool: GpuTextures, GpuGeometry),
 * which destroys them in its Shutdown after its last ProcessDeferredReleases, and a range returns to its allocator only once
 * the frame fence of its resource's release has passed (CDevice::Destroy retires it with the object): no DirectStorage
 * write lands in a reused range, so no fence-gated request is needed. Only asset pools place: engine targets, the TLAS and
 * every acceleration structure stay committed (port R15: placed memory is not zeroed; port Q10: BLAS memory is M13's).
 *
 * CGpuRangeAllocator is the bookkeeping, with no nvrhi type (heaps are indices), so Core-Test proves it without a GPU:
 * best fit over the free ranges by (size, heap, offset), neighbours merged when freed, a resource larger than a block in a
 * dedicated heap of its rounded size, deterministic for a given sequence of calls. CGpuHeapAllocator owns the nvrhi heaps
 * over it. Both main thread. S0b declares them; H9 implements them (GpuHeapAllocator.cpp).
 */
namespace frt::graphics::rhi
{
// The size of one placement heap; a resource larger than this gets a dedicated heap of its rounded size.
inline constexpr uint64 GpuHeapBlockBytes = 64ull << 20u;
// The placement alignment of a buffer (D3D12's 64 KiB for a placed buffer): a mesh's GPU charge rounds each of its buffers
// up to it (decision 23), with no device query, and equals the allocator's used bytes for placed buffers.
inline constexpr uint64 GpuBufferPlacementAlignment = 65536u;

// A placed resource's range: its heap (the allocator's index), its offset in it and the bytes it takes (its size rounded up
// to its alignment). Invalid (no heap) for a committed resource.
struct SGpuHeapRange
{
	uint32 Heap = ~0u;
	uint64 Offset = 0u;
	uint64 Bytes = 0u;

	[[nodiscard]] constexpr bool IsValid () const noexcept { return Heap != ~0u; }
	constexpr bool operator== (const SGpuHeapRange&) const noexcept = default;
};

// An allocator's figures (CDevice::GetHeapAllocatorStats sums them over the device's allocators, M13's one figure).
struct SGpuHeapAllocatorStats
{
	uint32 Heaps = 0u;           // now
	uint64 ReservedBytes = 0u;   // now: the heaps' bytes
	uint64 UsedBytes = 0u;       // now: the live ranges' bytes
	uint64 PeakUsedBytes = 0u;
	uint32 Ranges = 0u;          // now: live ranges
};

/**
 * The out-of-band bookkeeping of placement heaps (see above): no nvrhi type, no device. Allocate decides a range, and says
 * when it needs a new heap first (the caller makes it, then the range is valid in it); Free returns a range and says when
 * its heap became empty (the caller releases the heap, then ReleaseHeap forgets it). Main thread.
 */
class FRT_CORE_API CGpuRangeAllocator
{
public:
	// What Allocate decided: Range, and whether its heap is a new one of NewHeapBytes bytes the caller makes first (a block,
	// or a dedicated heap of the request's size rounded up to the alignment for one larger than a block).
	struct SAllocation
	{
		SGpuHeapRange Range;
		bool bNewHeap = false;
		uint64 NewHeapBytes = 0u;
	};

	explicit CGpuRangeAllocator (uint64 BlockBytes = GpuHeapBlockBytes);
	~CGpuRangeAllocator ();
	CGpuRangeAllocator (const CGpuRangeAllocator&) = delete;
	CGpuRangeAllocator& operator= (const CGpuRangeAllocator&) = delete;

	// Bytes > 0 at Alignment (a power of two up to the block size): the best fit by (size, heap, offset) among the free
	// ranges, else a new heap. An invalid range when the request cannot be placed.
	[[nodiscard]] SAllocation Allocate (uint64 Bytes, uint64 Alignment);
	// Returns Range, merged with its free neighbours. True when its heap holds no range any more: the caller releases it.
	bool Free (const SGpuHeapRange& Range);
	// Forgets the empty heap Heap (after Free said so and the caller released it); a later new heap may take its index.
	void ReleaseHeap (uint32 Heap);

	[[nodiscard]] SGpuHeapAllocatorStats GetStats () const;
	[[nodiscard]] uint64 GetBlockBytes () const noexcept;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};

/**
 * One asset pool's placement heaps on an nvrhi device (see above): CGpuRangeAllocator's ranges over heaps from
 * createHeap(DeviceLocal), an empty heap released when its last range is freed (which is after its resource's release fence
 * passed). Made and owned by CDevice (CreateHeapAllocator); every range must have been freed before it goes (asserted). Main
 * thread.
 */
class FRT_CORE_API CGpuHeapAllocator
{
public:
	// Where a resource goes: a heap and the offset in it, and the range to give back to Free. A null Heap when no heap could
	// be made (the creation then fails, as a committed one that cannot be made does).
	struct SPlacement
	{
		nvrhi::IHeap* Heap = nullptr;
		uint64 Offset = 0u;
		SGpuHeapRange Range;
	};

	CGpuHeapAllocator (nvrhi::IDevice& Device, FStringView Name, uint64 BlockBytes = GpuHeapBlockBytes);
	~CGpuHeapAllocator ();
	CGpuHeapAllocator (const CGpuHeapAllocator&) = delete;
	CGpuHeapAllocator& operator= (const CGpuHeapAllocator&) = delete;

	// The place of a resource of Requirements (get*MemoryRequirements' size and alignment).
	[[nodiscard]] SPlacement Allocate (const nvrhi::MemoryRequirements& Requirements);
	// Range returns (CDevice, once its resource's release fence passed); an empty heap is released.
	void Free (const SGpuHeapRange& Range);

	[[nodiscard]] FStringView GetName () const noexcept;
	[[nodiscard]] SGpuHeapAllocatorStats GetStats () const;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
