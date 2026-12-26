#pragma once

#include <cstddef>
#include <span>
#include <type_traits>
#include <utility>

#include "Asserts.h"
#include "CoreTypes.h"
#include "Assets/Runtime/AssetHeap.h"


/**
 * TAssetSpan (AssetManager-Design §8.5, §8.7, I21; M9a decision 3; piece S0b, complete): a read-only array of T that lies
 * in one CAssetHeap block and keeps that block alive. A payload adopts the blocks its load decoded without copying them
 * (a mesh's vertex, index and RT streams, its section table, a model's material handles): each array is a TAssetSpan over
 * its block, and the block is freed when the last span over it goes, on whatever thread that is (SAssetHeapBlock's rule).
 *
 * { SAssetHeapBlock Block; const T* Data; uint64 Count; }, 24 bytes, module ABI from v10 (pinned by GameModuleAbiTest with
 * R9b's bump). Copying a span adds one reference to its block (one atomic increment); copies share the block and the
 * elements, which nobody writes through a span. Moving one takes its reference and leaves it the empty span (as a moved-from
 * SAssetHeapBlock is empty). Data points into Block's memory (or is null for the empty span), and
 * [Data, Data + Count) lies inside it: MakeAssetSpan is the one way to make a non-empty span, and it asserts both. T is
 * trivially copyable and trivially destructible: the elements are bytes in a heap block, never constructed or destroyed
 * one by one.
 *
 * Any thread for a span the caller holds (the block's count is atomic); the payload that holds a span is main-thread
 * (§8.8). Inline only: nothing to link, so game code may hold spans of the payloads it reads.
 */
namespace frt::assets
{
template <typename T>
struct TAssetSpan
{
	static_assert(
		std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>,
		"a TAssetSpan's elements are bytes of a heap block: never constructed or destroyed one by one");

	using element_type = const T;
	using value_type = T;
	using size_type = size_t;
	using const_iterator = const T*;

	SAssetHeapBlock Block;     // the block Data lies in; empty for the empty span
	const T* Data = nullptr;   // the first element; null for the empty span
	uint64 Count = 0u;         // elements

	TAssetSpan () noexcept = default;
	TAssetSpan (const TAssetSpan&) noexcept = default;
	TAssetSpan& operator= (const TAssetSpan&) noexcept = default;

	// A move takes the reference and leaves the source the empty span: a span that held no block but still viewed its
	// elements would read them after their last holder freed them (and so would every copy made of it).
	TAssetSpan (TAssetSpan&& Other) noexcept
		: Block(std::move(Other.Block))
		, Data(std::exchange(Other.Data, nullptr))
		, Count(std::exchange(Other.Count, uint64 { 0u }))
	{}

	TAssetSpan& operator= (TAssetSpan&& Other) noexcept
	{
		if (this != &Other)
		{
			Block = std::move(Other.Block);
			Data = std::exchange(Other.Data, nullptr);
			Count = std::exchange(Other.Count, uint64 { 0u });
		}
		return *this;
	}

	~TAssetSpan () = default;

	[[nodiscard]] size_t size () const noexcept { return static_cast<size_t>(Count); }
	[[nodiscard]] bool empty () const noexcept { return Count == 0u; }

	// Index < size(), asserted.
	[[nodiscard]] const T& operator[] (size_t Index) const noexcept
	{
		frt_assert(Index < Count);
		return Data[Index];
	}

	[[nodiscard]] const T* begin () const noexcept { return Data; }
	[[nodiscard]] const T* end () const noexcept { return Data + Count; }

	// A view of the elements, valid while this span (or another over the same block) lives.
	[[nodiscard]] std::span<const T> AsSpan () const noexcept
	{
		return std::span<const T>(Data, static_cast<size_t>(Count));
	}
};


static_assert(sizeof(TAssetSpan<uint8>) == 24u && alignof(TAssetSpan<uint8>) == 8u);
static_assert(
	offsetof(TAssetSpan<uint8>, Block) == 0u && offsetof(TAssetSpan<uint8>, Data) == 8u
	&& offsetof(TAssetSpan<uint8>, Count) == 16u);

/**
 * Count elements of T at OffsetBytes into Block, as a span that holds a reference to Block. Asserted: the block is valid,
 * the first element is aligned for T, and the elements end inside the block. Count 0 gives the empty span, which holds no
 * block. Any thread.
 */
template <typename T>
[[nodiscard]] TAssetSpan<T> MakeAssetSpan (const SAssetHeapBlock& Block, uint64 OffsetBytes, uint64 Count) noexcept
{
	TAssetSpan<T> span;
	if (Count == 0u)
	{
		return span;
	}
	frt_assert(Block.IsValid());
	frt_assert(OffsetBytes <= Block.GetSize() && Count <= (Block.GetSize() - OffsetBytes) / sizeof(T));
	const uint8* const first = static_cast<const uint8*>(Block.GetData()) + OffsetBytes;
	frt_assert(reinterpret_cast<uintptr_t>(first) % alignof(T) == 0u);
	span.Block = Block;
	span.Data = reinterpret_cast<const T*>(first);
	span.Count = Count;
	return span;
}
}
