// TAssetSpan (Assets/Runtime/AssetSpan.h; AssetManager-Design §8.5, I21; M9a decision 3; piece S0b). Invariants: a span
// made by MakeAssetSpan views exactly Count elements at its offset in its block, which it keeps alive with one reference;
// copies share the block and the elements; a move takes the reference and leaves the source the empty span; the block is
// freed when the last span over it (and the last other holder) goes; the empty span - default, of Count 0, or moved
// from - holds no block and views nothing; and, where asserts are compiled in,
// a span past its block's end, a misaligned one and an index past the span assert. 24 bytes (static_assert in the
// header, R9b pins it for v10).
#include <gtest/gtest.h>

#include <cstring>
#include <numeric>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetSpan.h"

using namespace frt;
using namespace frt::assets;


namespace
{
constexpr SAssetHeapTag TestTag { EAssetHeapClass::Test, 0u, 0u };

// A 64-byte block of Heap holding the uint32s 0, 1, ... 15.
SAssetHeapBlock MakeCountingBlock (CAssetHeap& Heap)
{
	SAssetHeapBlock block = Heap.Allocate(64u, 16u, TestTag);
	if (block.IsValid())
	{
		uint32 values[16];
		std::iota(std::begin(values), std::end(values), 0u);
		std::memcpy(block.GetData(), values, sizeof(values));
	}
	return block;
}
}


TEST(AssetSpanTest, ASpanViewsItsElementsAtItsOffsetAndItsCopiesShareTheBlock)
{
	CAssetHeap heap;
	SAssetHeapBlock block = MakeCountingBlock(heap);
	ASSERT_TRUE(block.IsValid());
	{
		const TAssetSpan<uint32> span = MakeAssetSpan<uint32>(block, 8u, 10u);
		EXPECT_EQ(span.size(), 10u);
		EXPECT_FALSE(span.empty());
		EXPECT_EQ(span.Block, block);
		EXPECT_EQ(static_cast<const void*>(span.Data), static_cast<const uint8*>(block.GetData()) + 8u);
		EXPECT_EQ(span[0], 2u);
		EXPECT_EQ(span[9], 11u);
		EXPECT_EQ(block.GetRefCount(), 2u) << "the span holds one reference";
		std::vector<uint32> seen(span.begin(), span.end());
		EXPECT_EQ(seen, (std::vector<uint32> { 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u }));
		EXPECT_EQ(span.AsSpan().data(), span.Data);
		EXPECT_EQ(span.AsSpan().size(), 10u);

		TAssetSpan<uint32> copy = span;
		EXPECT_EQ(block.GetRefCount(), 3u) << "a copy adds one reference";
		EXPECT_EQ(copy.Block, span.Block);
		EXPECT_EQ(copy.Data, span.Data) << "copies share the elements";
		EXPECT_EQ(copy.Count, span.Count);
		TAssetSpan<uint32> moved = std::move(copy);
		EXPECT_EQ(block.GetRefCount(), 3u) << "a move moves the reference";
		EXPECT_EQ(moved[1], 3u);
		// The moved-from span is the empty span: it views nothing once it holds no reference, so neither it nor a copy of it
		// reads the block after the last holder freed it.
		EXPECT_TRUE(copy.empty()) << "a moved-from span is the empty span";
		EXPECT_EQ(copy.Data, nullptr);
		EXPECT_EQ(copy.Count, 0u);
		EXPECT_FALSE(copy.Block.IsValid());
		TAssetSpan<uint32> assigned = MakeAssetSpan<uint32>(block, 4u, 1u);
		EXPECT_EQ(block.GetRefCount(), 4u);
		assigned = std::move(moved);
		EXPECT_EQ(block.GetRefCount(), 3u) << "a move-assignment drops the target's reference and takes the source's";
		EXPECT_EQ(assigned.size(), 10u);
		EXPECT_EQ(assigned[1], 3u);
		EXPECT_TRUE(moved.empty()) << "a span moved from by assignment is the empty span";
		EXPECT_EQ(moved.Data, nullptr);
		EXPECT_FALSE(moved.Block.IsValid());
		const TAssetSpan<uint32> copyOfMovedFrom = moved;
		EXPECT_TRUE(copyOfMovedFrom.empty());
		EXPECT_FALSE(copyOfMovedFrom.Block.IsValid());
		EXPECT_EQ(block.GetRefCount(), 3u);
	}
	EXPECT_EQ(block.GetRefCount(), 1u) << "every span let go of the block";
}

TEST(AssetSpanTest, TheBlockIsFreedWithTheLastSpanOverIt)
{
	CAssetHeap heap;
	TAssetSpan<uint32> first;
	{
		SAssetHeapBlock block = MakeCountingBlock(heap);
		ASSERT_TRUE(block.IsValid());
		first = MakeAssetSpan<uint32>(block, 0u, 16u);
	}
	EXPECT_EQ(heap.GetTotal().Blocks, 1u) << "the span keeps the block once its maker let go";
	TAssetSpan<uint32> second = first;
	first = TAssetSpan<uint32> {};
	EXPECT_EQ(heap.GetTotal().Blocks, 1u) << "a copy keeps it";
	EXPECT_EQ(second[15], 15u);
	second = TAssetSpan<uint32> {};
	EXPECT_EQ(heap.GetTotal().Blocks, 0u) << "freed with the last span";
	EXPECT_EQ(heap.GetTotal().Bytes, 0u);
}

TEST(AssetSpanTest, AnEmptySpanHoldsNoBlockAndViewsNothing)
{
	const TAssetSpan<float> none;
	EXPECT_TRUE(none.empty());
	EXPECT_EQ(none.size(), 0u);
	EXPECT_EQ(none.begin(), none.end());
	EXPECT_TRUE(none.AsSpan().empty());
	EXPECT_FALSE(none.Block.IsValid());

	CAssetHeap heap;
	SAssetHeapBlock block = MakeCountingBlock(heap);
	ASSERT_TRUE(block.IsValid());
	const TAssetSpan<uint32> zero = MakeAssetSpan<uint32>(block, 4u, 0u);
	EXPECT_TRUE(zero.empty());
	EXPECT_FALSE(zero.Block.IsValid()) << "a span of no element holds no block";
	EXPECT_EQ(zero.Data, nullptr);
	EXPECT_EQ(block.GetRefCount(), 1u);
	const TAssetSpan<uint32> whole = MakeAssetSpan<uint32>(block, 0u, 16u);
	EXPECT_EQ(whole.size(), 16u) << "a span up to its block's last byte";
}

#if FRT_ASSERTIONS_ENABLED
// Asserts compiled in (Debug, Development): MakeAssetSpan refuses a span past its block or misaligned for its type, and an
// index past the span asserts.
TEST(AssetSpanDeathTest, ASpanPastItsBlockAMisalignedOneAndAnIndexPastTheSpanAssert)
{
	CAssetHeap heap;
	SAssetHeapBlock block = MakeCountingBlock(heap);
	ASSERT_TRUE(block.IsValid());
	EXPECT_DEATH((void)MakeAssetSpan<uint32>(block, 0u, 17u), "ASSERT FAILED");
	EXPECT_DEATH((void)MakeAssetSpan<uint32>(block, 64u, 1u), "ASSERT FAILED");
	EXPECT_DEATH((void)MakeAssetSpan<uint32>(block, 2u, 1u), "ASSERT FAILED");
	EXPECT_DEATH((void)MakeAssetSpan<uint32>(SAssetHeapBlock {}, 0u, 1u), "ASSERT FAILED");
	const TAssetSpan<uint32> span = MakeAssetSpan<uint32>(block, 0u, 4u);
	EXPECT_DEATH((void)span[4], "ASSERT FAILED");
}
#endif
