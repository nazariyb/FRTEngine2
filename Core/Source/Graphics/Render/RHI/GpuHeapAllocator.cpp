#include "Graphics/Render/RHI/GpuHeapAllocator.h"

#include <algorithm>
#include <bit>
#include <map>
#include <set>
#include <tuple>
#include <vector>

#include "Asserts.h"
#include "Log/Log.h"


/**
 * Placement heaps (GpuHeapAllocator.h; AssetManager-Design §8.6, §16.5; M9a decision 28; piece H9).
 *
 * CGpuRangeAllocator's state: one record per heap index (its bytes, whether it is live, whether it is a dedicated heap and
 * its live ranges), the free ranges twice - per heap by offset, so a freed range finds its neighbours, and all of them in
 * one ordered set by (size, heap, offset), so a request takes the best fit - and the live ranges per heap by offset, so Free
 * checks what it is given. Everything is an ordered container walked in key order: the same sequence of calls gives the
 * same ranges, whatever the addresses or the hash seeds (decision 28's determinism).
 *
 * A request of Bytes at Alignment takes AlignUp(Bytes, Alignment) bytes (a placed buffer's 64 KiB: D3D12's size of a placed
 * buffer is its width rounded up to the placement alignment, so the range's bytes are its used bytes, decision 23). One
 * larger than a block gets a heap of its own of exactly those bytes; any other the smallest free range it fits in at its
 * alignment, the lower heap and then the lower offset among equal sizes, else a new block. A new heap takes the lowest index
 * no live heap holds. A free merges the range with the free ranges on either side; a heap left with no live range is
 * empty, which Free says so the caller releases it (ReleaseHeap forgets its free range and its index).
 */
namespace frt::graphics::rhi
{
namespace
{
[[nodiscard]] constexpr uint64 AlignUpTo (uint64 Value, uint64 Alignment) noexcept
{
	return (Value + Alignment - 1u) & ~(Alignment - 1u);
}
}


struct CGpuRangeAllocator::SImpl
{
	struct SHeap
	{
		uint64 Bytes = 0u;
		bool bLive = false;
		bool bDedicated = false;
		std::map<uint64, uint64> Free;   // offset -> bytes
		std::map<uint64, uint64> Used;   // offset -> bytes
	};


	uint64 BlockBytes = GpuHeapBlockBytes;
	std::vector<SHeap> Heaps;
	// Every free range of every live heap, by (bytes, heap, offset): the best fit is the first that fits.
	std::set<std::tuple<uint64, uint32, uint64>> FreeBySize;
	uint64 UsedBytes = 0u;
	uint64 PeakUsedBytes = 0u;
	uint32 Ranges = 0u;

	void AddFree (uint32 Heap, uint64 Offset, uint64 Bytes)
	{
		if (Bytes == 0u)
		{
			return;
		}
		Heaps[Heap].Free.emplace(Offset, Bytes);
		FreeBySize.emplace(Bytes, Heap, Offset);
	}

	void RemoveFree (uint32 Heap, uint64 Offset, uint64 Bytes)
	{
		Heaps[Heap].Free.erase(Offset);
		FreeBySize.erase({ Bytes, Heap, Offset });
	}

	// The lowest index no live heap holds.
	[[nodiscard]] uint32 TakeHeapIndex ()
	{
		for (uint32 heap = 0u; heap < Heaps.size(); ++heap)
		{
			if (!Heaps[heap].bLive)
			{
				return heap;
			}
		}
		Heaps.emplace_back();
		return static_cast<uint32>(Heaps.size() - 1u);
	}

	void Use (uint32 Heap, uint64 Offset, uint64 Bytes)
	{
		Heaps[Heap].Used.emplace(Offset, Bytes);
		UsedBytes += Bytes;
		PeakUsedBytes = std::max(PeakUsedBytes, UsedBytes);
		++Ranges;
	}
};


CGpuRangeAllocator::CGpuRangeAllocator (uint64 BlockBytes)
	: Impl(std::make_unique<SImpl>())
{
	// A block a power of two, so every alignment up to it divides it and a new block's offset 0 fits any of them.
	frt_assert(BlockBytes > 0u && std::has_single_bit(BlockBytes));
	Impl->BlockBytes = BlockBytes;
}

CGpuRangeAllocator::~CGpuRangeAllocator () = default;

CGpuRangeAllocator::SAllocation CGpuRangeAllocator::Allocate (uint64 Bytes, uint64 Alignment)
{
	SImpl& impl = *Impl;
	SAllocation allocation;
	if (Bytes == 0u || Alignment == 0u || !std::has_single_bit(Alignment) || Alignment > impl.BlockBytes
		|| Bytes > ~0ull - Alignment)
	{
		return allocation;
	}
	const uint64 bytes = AlignUpTo(Bytes, Alignment);

	if (bytes > impl.BlockBytes)
	{
		// A heap of its own, exactly its bytes; nothing else is ever placed in it.
		const uint32 heap = impl.TakeHeapIndex();
		SImpl::SHeap& record = impl.Heaps[heap];
		record = SImpl::SHeap {};
		record.Bytes = bytes;
		record.bLive = true;
		record.bDedicated = true;
		impl.Use(heap, 0u, bytes);
		allocation.Range = SGpuHeapRange { heap, 0u, bytes };
		allocation.bNewHeap = true;
		allocation.NewHeapBytes = bytes;
		return allocation;
	}

	// The best fit: the smallest free range it fits in at its alignment, then the lower heap, then the lower offset.
	for (auto it = impl.FreeBySize.lower_bound({ bytes, 0u, 0u }); it != impl.FreeBySize.end(); ++it)
	{
		const auto [freeBytes, heap, offset] = *it;
		const uint64 start = AlignUpTo(offset, Alignment);
		if (start + bytes > offset + freeBytes)
		{
			continue;
		}
		impl.RemoveFree(heap, offset, freeBytes);
		impl.AddFree(heap, offset, start - offset);
		impl.AddFree(heap, start + bytes, offset + freeBytes - (start + bytes));
		impl.Use(heap, start, bytes);
		allocation.Range = SGpuHeapRange { heap, start, bytes };
		return allocation;
	}

	// A new block, the range at its start and the rest free.
	const uint32 heap = impl.TakeHeapIndex();
	SImpl::SHeap& record = impl.Heaps[heap];
	record = SImpl::SHeap {};
	record.Bytes = impl.BlockBytes;
	record.bLive = true;
	impl.Use(heap, 0u, bytes);
	impl.AddFree(heap, bytes, impl.BlockBytes - bytes);
	allocation.Range = SGpuHeapRange { heap, 0u, bytes };
	allocation.bNewHeap = true;
	allocation.NewHeapBytes = impl.BlockBytes;
	return allocation;
}

bool CGpuRangeAllocator::Free (const SGpuHeapRange& Range)
{
	SImpl& impl = *Impl;
	// Only a live range is freed, once: anything else is a caller's bug, refused.
	const bool bLiveHeap = Range.IsValid() && Range.Heap < impl.Heaps.size() && impl.Heaps[Range.Heap].bLive;
	frt_assert(bLiveHeap);
	if (!bLiveHeap)
	{
		return false;
	}
	SImpl::SHeap& heap = impl.Heaps[Range.Heap];
	const auto used = heap.Used.find(Range.Offset);
	const bool bLiveRange = used != heap.Used.end() && used->second == Range.Bytes;
	frt_assert(bLiveRange);
	if (!bLiveRange)
	{
		return false;
	}
	heap.Used.erase(used);
	impl.UsedBytes -= Range.Bytes;
	--impl.Ranges;
	if (heap.bDedicated)
	{
		return heap.Used.empty();
	}

	// Merged with the free range that ends where it starts and the one that starts where it ends.
	uint64 offset = Range.Offset;
	uint64 bytes = Range.Bytes;
	const auto next = heap.Free.find(offset + bytes);
	if (next != heap.Free.end())
	{
		const uint64 nextBytes = next->second;
		impl.RemoveFree(Range.Heap, offset + bytes, nextBytes);
		bytes += nextBytes;
	}
	const auto after = heap.Free.lower_bound(offset);
	if (after != heap.Free.begin())
	{
		const auto previous = std::prev(after);
		if (previous->first + previous->second == offset)
		{
			const uint64 previousOffset = previous->first;
			const uint64 previousBytes = previous->second;
			impl.RemoveFree(Range.Heap, previousOffset, previousBytes);
			offset = previousOffset;
			bytes += previousBytes;
		}
	}
	impl.AddFree(Range.Heap, offset, bytes);
	return heap.Used.empty();
}

void CGpuRangeAllocator::ReleaseHeap (uint32 Heap)
{
	SImpl& impl = *Impl;
	// Only a live empty heap is released.
	const bool bLiveEmpty = Heap < impl.Heaps.size() && impl.Heaps[Heap].bLive && impl.Heaps[Heap].Used.empty();
	frt_assert(bLiveEmpty);
	if (!bLiveEmpty)
	{
		return;
	}
	SImpl::SHeap& heap = impl.Heaps[Heap];
	for (const auto& [offset, bytes] : heap.Free)
	{
		impl.FreeBySize.erase({ bytes, Heap, offset });
	}
	heap = SImpl::SHeap {};
}

SGpuHeapAllocatorStats CGpuRangeAllocator::GetStats () const
{
	const SImpl& impl = *Impl;
	SGpuHeapAllocatorStats stats;
	for (const SImpl::SHeap& heap : impl.Heaps)
	{
		if (heap.bLive)
		{
			++stats.Heaps;
			stats.ReservedBytes += heap.Bytes;
		}
	}
	stats.UsedBytes = impl.UsedBytes;
	stats.PeakUsedBytes = impl.PeakUsedBytes;
	stats.Ranges = impl.Ranges;
	return stats;
}

uint64 CGpuRangeAllocator::GetBlockBytes () const noexcept
{
	return Impl->BlockBytes;
}


struct CGpuHeapAllocator::SImpl
{
	nvrhi::IDevice* Device = nullptr;
	FString Name;
	CGpuRangeAllocator Ranges;
	std::vector<nvrhi::HeapHandle> Heaps;   // by the range allocator's heap index; null where no heap is live

	explicit SImpl (uint64 BlockBytes)
		: Ranges(BlockBytes)
	{}
};


CGpuHeapAllocator::CGpuHeapAllocator (nvrhi::IDevice& Device, FStringView Name, uint64 BlockBytes)
	: Impl(std::make_unique<SImpl>(BlockBytes))
{
	Impl->Device = &Device;
	Impl->Name = FString(Name);
}

CGpuHeapAllocator::~CGpuHeapAllocator ()
{
	// Every placed resource has gone and returned its range (CDevice destroys its allocators after its last deferred
	// releases). One that has not is a leaked resource: its heap goes with this allocator's reference, and the resource keeps
	// nvrhi's own until it is released.
	const SGpuHeapAllocatorStats stats = Impl->Ranges.GetStats();
	if (stats.Ranges != 0u)
	{
		log::Error(
			"rhi", "error: the placement allocator '{}' goes with {} range(s) of {} byte(s) still placed", Impl->Name,
			stats.Ranges, stats.UsedBytes);
	}
	frt_assert(stats.Ranges == 0u);
}

CGpuHeapAllocator::SPlacement CGpuHeapAllocator::Allocate (const nvrhi::MemoryRequirements& Requirements)
{
	SImpl& impl = *Impl;
	const CGpuRangeAllocator::SAllocation allocation = impl.Ranges.Allocate(Requirements.size, Requirements.alignment);
	if (!allocation.Range.IsValid())
	{
		log::Error(
			"rhi", "error: the placement allocator '{}' cannot place {} byte(s) at an alignment of {}", impl.Name,
			Requirements.size, Requirements.alignment);
		return SPlacement {};
	}
	const uint32 heap = allocation.Range.Heap;
	if (heap >= impl.Heaps.size())
	{
		impl.Heaps.resize(static_cast<size_t>(heap) + 1u);
	}
	if (allocation.bNewHeap)
	{
		frt_assert(!impl.Heaps[heap]);
		nvrhi::HeapDesc desc;
		desc.capacity = allocation.NewHeapBytes;
		desc.type = nvrhi::HeapType::DeviceLocal;
		desc.debugName = FString::Format("FRT {} heap {}", impl.Name, heap).CStr();
		impl.Heaps[heap] = impl.Device->createHeap(desc);
		if (!impl.Heaps[heap])
		{
			// nvrhi has logged why, as "[nvrhi] error: ...". The range goes back with the heap that was never made.
			const bool bEmpty = impl.Ranges.Free(allocation.Range);
			frt_assert(bEmpty);
			if (bEmpty)
			{
				impl.Ranges.ReleaseHeap(heap);
			}
			return SPlacement {};
		}
	}
	frt_assert(impl.Heaps[heap]);
	SPlacement placement;
	placement.Heap = impl.Heaps[heap].Get();
	placement.Offset = allocation.Range.Offset;
	placement.Range = allocation.Range;
	return placement;
}

void CGpuHeapAllocator::Free (const SGpuHeapRange& Range)
{
	SImpl& impl = *Impl;
	if (impl.Ranges.Free(Range))
	{
		// Its last range: its resource's release fence has passed (CDevice frees a range only then), so the heap goes now.
		// A placed nvrhi object still waiting for the live-object guard's sweep holds the heap until it is destroyed.
		impl.Heaps[Range.Heap] = nullptr;
		impl.Ranges.ReleaseHeap(Range.Heap);
	}
}

FStringView CGpuHeapAllocator::GetName () const noexcept
{
	return Impl->Name;
}

SGpuHeapAllocatorStats CGpuHeapAllocator::GetStats () const
{
	return Impl->Ranges.GetStats();
}
}
