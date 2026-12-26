// The placement heaps' bookkeeping (Graphics/Render/RHI/GpuHeapAllocator.h: CGpuRangeAllocator; AssetManager-Design §8.6,
// §16.5; M9a decision 28; piece H9), proven without a GPU: it has no nvrhi type, its heaps are indices. Invariants:
// - A range is its bytes rounded up to its alignment, at an offset of that alignment; a request of 0 bytes, of an alignment
//   that is no power of two or larger than a block, gets no range.
// - Best fit: the smallest free range the request fits in at its alignment, then the lower heap, then the lower offset; a
//   new block heap only when none fits, at the lowest index no live heap holds.
// - A freed range merges with the free ranges on either side, so freeing everything leaves one free range per heap.
// - A request larger than a block gets a dedicated heap of exactly its rounded size, which nothing else ever shares.
// - Free says when a heap holds no range any more (the caller releases it), and only then; a released heap's index is
//   taken again by the next new heap.
// - The stats count the live heaps, their reserved bytes, the live ranges' used bytes, the peak and the ranges.
// - A seeded sequence of 10k operations gives the same ranges every time, and every choice equals the brute-force best fit
//   over the gaps the live ranges leave (so merging is complete: a fragment left unmerged would change a choice), no two
//   live ranges overlap and every range lies inside its heap.
// No GPU, no device: every configuration, Headless and Release included.
#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <optional>
#include <random>
#include <tuple>
#include <vector>

#include "Graphics/Render/RHI/GpuHeapAllocator.h"

using namespace frt;
using frt::graphics::rhi::CGpuRangeAllocator;
using frt::graphics::rhi::GpuBufferPlacementAlignment;
using frt::graphics::rhi::GpuHeapBlockBytes;
using frt::graphics::rhi::SGpuHeapAllocatorStats;
using frt::graphics::rhi::SGpuHeapRange;


namespace
{
constexpr uint64 KiB = 1024u;
constexpr uint64 Unit = GpuBufferPlacementAlignment;   // 64 KiB

[[nodiscard]] constexpr uint64 AlignUp (uint64 Value, uint64 Alignment)
{
	return (Value + Alignment - 1u) & ~(Alignment - 1u);
}

// Allocates and expects a range in an existing heap (no new heap).
SGpuHeapRange Take (CGpuRangeAllocator& Allocator, uint64 Bytes, uint64 Alignment = Unit)
{
	const CGpuRangeAllocator::SAllocation allocation = Allocator.Allocate(Bytes, Alignment);
	EXPECT_TRUE(allocation.Range.IsValid());
	return allocation.Range;
}
}


TEST(GpuRangeAllocatorTest, ARangeIsItsBytesRoundedUpToItsAlignmentAtAnOffsetOfThatAlignment)
{
	CGpuRangeAllocator allocator;
	EXPECT_EQ(allocator.GetBlockBytes(), GpuHeapBlockBytes);

	const CGpuRangeAllocator::SAllocation first = allocator.Allocate(1u, Unit);
	ASSERT_TRUE(first.Range.IsValid());
	EXPECT_TRUE(first.bNewHeap);
	EXPECT_EQ(first.NewHeapBytes, GpuHeapBlockBytes);
	EXPECT_EQ(first.Range, (SGpuHeapRange { 0u, 0u, Unit }));

	const CGpuRangeAllocator::SAllocation second = allocator.Allocate(100000u, Unit);
	EXPECT_FALSE(second.bNewHeap);
	EXPECT_EQ(second.Range, (SGpuHeapRange { 0u, Unit, 2u * Unit }));

	// A small alignment packs; a large one skips to its own boundary.
	const SGpuHeapRange packed = Take(allocator, 10u, 256u);
	EXPECT_EQ(packed, (SGpuHeapRange { 0u, 3u * Unit, 256u }));
	const SGpuHeapRange aligned = Take(allocator, 4u * KiB, 4u * 1024u * KiB);
	EXPECT_EQ(aligned.Offset % (4u * 1024u * KiB), 0u);
	EXPECT_EQ(aligned.Offset, 4u * 1024u * KiB) << "the first 4 MiB boundary after the live ranges";
	EXPECT_EQ(aligned.Bytes, 4u * 1024u * KiB);

	EXPECT_FALSE(allocator.Allocate(0u, Unit).Range.IsValid()) << "0 bytes";
	EXPECT_FALSE(allocator.Allocate(64u, 3u * KiB).Range.IsValid()) << "an alignment that is no power of two";
	EXPECT_FALSE(allocator.Allocate(64u, 0u).Range.IsValid()) << "no alignment";
	EXPECT_FALSE(allocator.Allocate(64u, 2u * GpuHeapBlockBytes).Range.IsValid()) << "an alignment larger than a block";
	EXPECT_EQ(allocator.GetStats().Ranges, 4u) << "a refused request takes nothing";
}

TEST(GpuRangeAllocatorTest, TheBestFitIsTheSmallestFreeRangeThenTheLowerHeapThenTheLowerOffset)
{
	// Blocks of 8 units. Heap 0 full, then holes: [1] (1 unit), [3, 5) (2 units), [7] (1 unit). Heap 1: units 0-5 live, a
	// hole [6, 8) of 2 units at its end.
	CGpuRangeAllocator allocator(8u * Unit);
	std::vector<SGpuHeapRange> heap0;
	for (uint32 i = 0u; i < 8u; ++i)
	{
		heap0.push_back(Take(allocator, Unit));
	}
	std::vector<SGpuHeapRange> heap1;
	for (uint32 i = 0u; i < 6u; ++i)
	{
		heap1.push_back(Take(allocator, Unit));
	}
	ASSERT_EQ(heap1.front().Heap, 1u);
	EXPECT_FALSE(allocator.Free(heap0[1]));
	EXPECT_FALSE(allocator.Free(heap0[3]));
	EXPECT_FALSE(allocator.Free(heap0[4]));
	EXPECT_FALSE(allocator.Free(heap0[7]));

	// Two 1-unit holes in heap 0: the lower offset first, then the other; neither touches a 2-unit hole.
	EXPECT_EQ(Take(allocator, Unit), (SGpuHeapRange { 0u, 1u * Unit, Unit }));
	EXPECT_EQ(Take(allocator, Unit), (SGpuHeapRange { 0u, 7u * Unit, Unit }));
	// Two 2-unit holes, heap 0's and heap 1's: the lower heap.
	EXPECT_EQ(Take(allocator, 2u * Unit), (SGpuHeapRange { 0u, 3u * Unit, 2u * Unit }));
	// One unit now: only heap 1's 2-unit hole is left, at its lower end.
	EXPECT_EQ(Take(allocator, Unit), (SGpuHeapRange { 1u, 6u * Unit, Unit }));
	// Three units fit nowhere: a new block, at the next index.
	const CGpuRangeAllocator::SAllocation fresh = allocator.Allocate(3u * Unit, Unit);
	EXPECT_TRUE(fresh.bNewHeap);
	EXPECT_EQ(fresh.Range, (SGpuHeapRange { 2u, 0u, 3u * Unit }));
	// The smaller hole wins over a larger one in a lower heap: heap 0 gets a 2-unit hole [5, 7), heap 1 1-unit holes at [2]
	// and [7], heap 2 has 5 free units at [3, 8).
	EXPECT_FALSE(allocator.Free(heap0[5]));
	EXPECT_FALSE(allocator.Free(heap0[6]));
	EXPECT_FALSE(allocator.Free(heap1[2]));
	EXPECT_EQ(Take(allocator, Unit), (SGpuHeapRange { 1u, 2u * Unit, Unit }))
		<< "heap 1's 1-unit hole before heap 0's 2-unit one";
	EXPECT_EQ(Take(allocator, Unit), (SGpuHeapRange { 1u, 7u * Unit, Unit }));
	EXPECT_EQ(Take(allocator, Unit), (SGpuHeapRange { 0u, 5u * Unit, Unit })) << "heap 0's 2 units before heap 2's 5";
	EXPECT_EQ(Take(allocator, Unit), (SGpuHeapRange { 0u, 6u * Unit, Unit }));
	EXPECT_EQ(Take(allocator, Unit), (SGpuHeapRange { 2u, 3u * Unit, Unit })) << "only heap 2's range is left";
}

TEST(GpuRangeAllocatorTest, AFreedRangeMergesWithTheFreeRangesOnEitherSide)
{
	CGpuRangeAllocator allocator(8u * Unit);
	const SGpuHeapRange a = Take(allocator, Unit);
	const SGpuHeapRange b = Take(allocator, 2u * Unit);
	const SGpuHeapRange c = Take(allocator, Unit);
	const SGpuHeapRange d = Take(allocator, Unit);   // keeps the heap live
	EXPECT_FALSE(allocator.Free(a));
	EXPECT_FALSE(allocator.Free(c));
	// a and c are two holes of one unit around b; freeing b must leave one hole of four units at offset 0, which a request of
	// four units takes before the three-unit tail [5, 8) could not.
	EXPECT_FALSE(allocator.Free(b));
	const CGpuRangeAllocator::SAllocation four = allocator.Allocate(4u * Unit, Unit);
	EXPECT_FALSE(four.bNewHeap) << "the merged hole holds four units";
	EXPECT_EQ(four.Range, (SGpuHeapRange { 0u, 0u, 4u * Unit }));
	// The tail too: freeing d merges [4, 5) with [5, 8) into the three units after the four.
	EXPECT_FALSE(allocator.Free(d));
	EXPECT_EQ(Take(allocator, 4u * Unit, Unit), (SGpuHeapRange { 0u, 4u * Unit, 4u * Unit }));
	EXPECT_EQ(allocator.GetStats().Heaps, 1u);
}

TEST(GpuRangeAllocatorTest, ARequestLargerThanABlockGetsADedicatedHeapOfItsRoundedSize)
{
	CGpuRangeAllocator allocator(8u * Unit);
	const SGpuHeapRange first = Take(allocator, Unit);
	const CGpuRangeAllocator::SAllocation large = allocator.Allocate(8u * Unit + 1u, Unit);
	ASSERT_TRUE(large.Range.IsValid());
	EXPECT_TRUE(large.bNewHeap);
	EXPECT_EQ(large.NewHeapBytes, 9u * Unit);
	EXPECT_EQ(large.Range, (SGpuHeapRange { 1u, 0u, 9u * Unit }));
	EXPECT_EQ(allocator.GetStats().ReservedBytes, 8u * Unit + 9u * Unit);
	// Nothing else goes into a dedicated heap, even what would fit in none of the others.
	for (uint32 i = 0u; i < 7u; ++i)
	{
		EXPECT_EQ(Take(allocator, Unit).Heap, 0u);
	}
	const CGpuRangeAllocator::SAllocation next = allocator.Allocate(Unit, Unit);
	EXPECT_TRUE(next.bNewHeap);
	EXPECT_EQ(next.Range.Heap, 2u);
	EXPECT_TRUE(allocator.Free(large.Range)) << "a dedicated heap is empty with its one range";
	allocator.ReleaseHeap(large.Range.Heap);
	EXPECT_EQ(allocator.GetStats().Heaps, 2u);
	(void)first;
}

TEST(GpuRangeAllocatorTest, FreeSaysAHeapIsEmptyOnlyWithItsLastRangeAndANewHeapTakesTheLowestFreeIndex)
{
	CGpuRangeAllocator allocator(4u * Unit);
	std::vector<SGpuHeapRange> ranges;
	for (uint32 i = 0u; i < 12u; ++i)   // three full heaps
	{
		ranges.push_back(Take(allocator, Unit));
	}
	EXPECT_EQ(allocator.GetStats().Heaps, 3u);
	// Heap 1, its ranges freed out of order: only the last says so.
	EXPECT_FALSE(allocator.Free(ranges[6]));
	EXPECT_FALSE(allocator.Free(ranges[4]));
	EXPECT_FALSE(allocator.Free(ranges[7]));
	EXPECT_TRUE(allocator.Free(ranges[5]));
	allocator.ReleaseHeap(1u);
	EXPECT_EQ(allocator.GetStats().Heaps, 2u);
	EXPECT_EQ(allocator.GetStats().ReservedBytes, 8u * Unit);
	// Heaps 0 and 2 are full: the next range needs a new heap, which takes index 1 again.
	const CGpuRangeAllocator::SAllocation fresh = allocator.Allocate(Unit, Unit);
	EXPECT_TRUE(fresh.bNewHeap);
	EXPECT_EQ(fresh.Range.Heap, 1u);
	EXPECT_EQ(allocator.GetStats().Heaps, 3u);
}

TEST(GpuRangeAllocatorTest, TheStatsCountHeapsReservedUsedPeakAndRanges)
{
	CGpuRangeAllocator allocator(8u * Unit);
	EXPECT_EQ(allocator.GetStats().Heaps, 0u);
	const SGpuHeapRange a = Take(allocator, 3u * Unit);
	const SGpuHeapRange b = Take(allocator, 1u);
	const CGpuRangeAllocator::SAllocation large = allocator.Allocate(10u * Unit, Unit);
	SGpuHeapAllocatorStats stats = allocator.GetStats();
	EXPECT_EQ(stats.Heaps, 2u);
	EXPECT_EQ(stats.ReservedBytes, 18u * Unit);
	EXPECT_EQ(stats.UsedBytes, 14u * Unit);
	EXPECT_EQ(stats.PeakUsedBytes, 14u * Unit);
	EXPECT_EQ(stats.Ranges, 3u);
	EXPECT_TRUE(allocator.Free(large.Range));
	allocator.ReleaseHeap(large.Range.Heap);
	EXPECT_FALSE(allocator.Free(a));
	stats = allocator.GetStats();
	EXPECT_EQ(stats.Heaps, 1u);
	EXPECT_EQ(stats.ReservedBytes, 8u * Unit);
	EXPECT_EQ(stats.UsedBytes, Unit);
	EXPECT_EQ(stats.PeakUsedBytes, 14u * Unit) << "the peak stays";
	EXPECT_EQ(stats.Ranges, 1u);
	// A later, smaller use does not lower it either.
	const SGpuHeapRange c = Take(allocator, 2u * Unit);
	EXPECT_EQ(allocator.GetStats().UsedBytes, 3u * Unit);
	EXPECT_EQ(allocator.GetStats().PeakUsedBytes, 14u * Unit) << "a smaller use after the frees lowered the peak";
	EXPECT_FALSE(allocator.Free(c));
	EXPECT_TRUE(allocator.Free(b));
	allocator.ReleaseHeap(b.Heap);
	stats = allocator.GetStats();
	EXPECT_EQ(stats.Heaps, 0u);
	EXPECT_EQ(stats.ReservedBytes, 0u);
	EXPECT_EQ(stats.UsedBytes, 0u);
	EXPECT_EQ(stats.Ranges, 0u);
}


namespace
{
// The brute-force model of the allocator: the live ranges per heap, and from them the gaps; the best fit computed over every
// gap from scratch, as the design states it.
struct SModel
{
	struct SHeap
	{
		uint64 Bytes = 0u;
		bool bDedicated = false;
		std::map<uint64, uint64> Live;   // offset -> bytes
	};


	uint64 BlockBytes = 0u;
	std::map<uint32, SHeap> Heaps;   // live heaps only

	// What Allocate must answer.
	[[nodiscard]] CGpuRangeAllocator::SAllocation Expect (uint64 Bytes, uint64 Alignment) const
	{
		CGpuRangeAllocator::SAllocation expected;
		const uint64 bytes = AlignUp(Bytes, Alignment);
		const auto lowestFreeIndex = [&]
		{
			uint32 index = 0u;
			while (Heaps.contains(index))
			{
				++index;
			}
			return index;
		};
		if (bytes > BlockBytes)
		{
			expected.Range = SGpuHeapRange { lowestFreeIndex(), 0u, bytes };
			expected.bNewHeap = true;
			expected.NewHeapBytes = bytes;
			return expected;
		}
		std::optional<std::tuple<uint64, uint32, uint64>> best;   // gap bytes, heap, gap offset
		uint64 bestStart = 0u;
		for (const auto& [index, heap] : Heaps)
		{
			if (heap.bDedicated)
			{
				continue;
			}
			uint64 cursor = 0u;
			const auto consider = [&] (uint64 GapStart, uint64 GapEnd)
			{
				if (GapEnd <= GapStart)
				{
					return;
				}
				const uint64 start = AlignUp(GapStart, Alignment);
				if (start + bytes > GapEnd)
				{
					return;
				}
				const std::tuple<uint64, uint32, uint64> key { GapEnd - GapStart, index, GapStart };
				if (!best || key < *best)
				{
					best = key;
					bestStart = start;
				}
			};
			for (const auto& [offset, liveBytes] : heap.Live)
			{
				consider(cursor, offset);
				cursor = offset + liveBytes;
			}
			consider(cursor, heap.Bytes);
		}
		if (best)
		{
			expected.Range = SGpuHeapRange { std::get<1>(*best), bestStart, bytes };
			return expected;
		}
		expected.Range = SGpuHeapRange { lowestFreeIndex(), 0u, bytes };
		expected.bNewHeap = true;
		expected.NewHeapBytes = BlockBytes;
		return expected;
	}

	void Apply (const CGpuRangeAllocator::SAllocation& Allocation)
	{
		if (Allocation.bNewHeap)
		{
			SHeap& heap = Heaps[Allocation.Range.Heap];
			heap.Bytes = Allocation.NewHeapBytes;
			heap.bDedicated = Allocation.NewHeapBytes > BlockBytes;
		}
		Heaps[Allocation.Range.Heap].Live.emplace(Allocation.Range.Offset, Allocation.Range.Bytes);
	}

	// Whether the heap is empty after Range goes.
	bool Remove (const SGpuHeapRange& Range)
	{
		SHeap& heap = Heaps[Range.Heap];
		heap.Live.erase(Range.Offset);
		return heap.Live.empty();
	}
};


struct SStep
{
	CGpuRangeAllocator::SAllocation Allocation;
	bool bFreedEmpty = false;

	bool operator== (const SStep& Other) const
	{
		return Allocation.Range == Other.Allocation.Range && Allocation.bNewHeap == Other.Allocation.bNewHeap
			&& Allocation.NewHeapBytes == Other.Allocation.NewHeapBytes && bFreedEmpty == Other.bFreedEmpty;
	}
};


// The seeded sequence: Operations allocations and frees over BlockBytes blocks, checked against the model at every step.
// Returns every answer, in order, for the determinism comparison.
std::vector<SStep> RunSequence (uint64 Seed, uint32 Operations, uint64 BlockBytes)
{
	CGpuRangeAllocator allocator(BlockBytes);
	SModel model;
	model.BlockBytes = BlockBytes;
	std::mt19937_64 random(Seed);
	std::vector<SGpuHeapRange> live;
	std::vector<SStep> steps;
	const uint64 alignments[] = { 256u, 4u * KiB, Unit, Unit, Unit, 4u * 1024u * KiB };
	for (uint32 op = 0u; op < Operations && !::testing::Test::HasFailure(); ++op)
	{
		// More allocations than frees while few are live, more frees once many are.
		const bool bAllocate = live.empty() || random() % 100u < (live.size() < 200u ? 60u : 40u);
		SStep& step = steps.emplace_back();
		if (bAllocate)
		{
			const uint64 alignment = std::min(alignments[random() % std::size(alignments)], BlockBytes);
			const uint32 kind = static_cast<uint32>(random() % 100u);
			// Mostly small, some large, a few past a block (dedicated).
			const uint64 bytes = kind < 70u ? 1u + random() % (3u * Unit)
				: kind < 97u ? 1u + random() % (BlockBytes / 2u)
				: BlockBytes + 1u + random() % (2u * BlockBytes);
			const CGpuRangeAllocator::SAllocation expected = model.Expect(bytes, alignment);
			step.Allocation = allocator.Allocate(bytes, alignment);
			EXPECT_TRUE(
				step.Allocation.Range == expected.Range && step.Allocation.bNewHeap == expected.bNewHeap
				&& step.Allocation.NewHeapBytes == expected.NewHeapBytes)
				<< "operation " << op << ": " << bytes << " bytes at " << alignment << " went to heap "
				<< step.Allocation.Range.Heap << " offset " << step.Allocation.Range.Offset << ", the best fit is heap "
				<< expected.Range.Heap << " offset " << expected.Range.Offset;
			model.Apply(step.Allocation);
			live.push_back(step.Allocation.Range);
		}
		else
		{
			const size_t index = static_cast<size_t>(random() % live.size());
			const SGpuHeapRange range = live[index];
			live[index] = live.back();
			live.pop_back();
			const bool bExpectedEmpty = model.Remove(range);
			step.bFreedEmpty = allocator.Free(range);
			EXPECT_EQ(step.bFreedEmpty, bExpectedEmpty) << "operation " << op;
			if (step.bFreedEmpty)
			{
				allocator.ReleaseHeap(range.Heap);
				model.Heaps.erase(range.Heap);
			}
		}
		// No two live ranges overlap, each lies inside its heap at an offset of its alignment's granularity, and the stats
		// are the model's.
		uint64 used = 0u;
		uint64 reserved = 0u;
		uint32 ranges = 0u;
		for (const auto& [index, heap] : model.Heaps)
		{
			reserved += heap.Bytes;
			uint64 end = 0u;
			for (const auto& [offset, bytes] : heap.Live)
			{
				EXPECT_GE(offset, end) << "overlap in heap " << index << " at operation " << op;
				EXPECT_LE(offset + bytes, heap.Bytes) << "past heap " << index << " at operation " << op;
				end = offset + bytes;
				used += bytes;
				++ranges;
			}
		}
		const SGpuHeapAllocatorStats stats = allocator.GetStats();
		EXPECT_EQ(stats.Heaps, model.Heaps.size()) << "operation " << op;
		EXPECT_EQ(stats.ReservedBytes, reserved) << "operation " << op;
		EXPECT_EQ(stats.UsedBytes, used) << "operation " << op;
		EXPECT_EQ(stats.Ranges, ranges) << "operation " << op;
	}
	// Everything freed: every heap released, nothing reserved.
	for (const SGpuHeapRange& range : live)
	{
		if (allocator.Free(range))
		{
			allocator.ReleaseHeap(range.Heap);
		}
	}
	const SGpuHeapAllocatorStats stats = allocator.GetStats();
	EXPECT_EQ(stats.Heaps, 0u);
	EXPECT_EQ(stats.ReservedBytes, 0u);
	EXPECT_EQ(stats.Ranges, 0u);
	return steps;
}
}


TEST(GpuRangeAllocatorTest, ASeededSequenceOfTenThousandOperationsIsDeterministicAndEveryChoiceIsTheBestFit)
{
	// 16-unit blocks, so heaps fill, fragment, merge and empty often; and the real 64 MiB block once.
	const std::vector<SStep> first = RunSequence(0x9E3779B97F4A7C15ull, 10000u, 16u * Unit);
	ASSERT_FALSE(HasFailure());
	const std::vector<SStep> second = RunSequence(0x9E3779B97F4A7C15ull, 10000u, 16u * Unit);
	EXPECT_TRUE(first == second) << "the same sequence gave other ranges";
	uint32 newHeaps = 0u;
	uint32 emptied = 0u;
	for (const SStep& step : first)
	{
		newHeaps += step.Allocation.bNewHeap ? 1u : 0u;
		emptied += step.bFreedEmpty ? 1u : 0u;
	}
	EXPECT_GT(newHeaps, 10u) << "the sequence should make heaps";
	EXPECT_GT(emptied, 10u) << "the sequence should empty heaps";
	(void)RunSequence(7u, 2000u, GpuHeapBlockBytes);
}
