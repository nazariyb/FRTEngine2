#include "Assets/Runtime/AssetHeap.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>

#include "Asserts.h"


// Stage-0 stand-in (design M6 brief, S0 item 3, as the Stage 0 review amended it): a small working CAssetHeap, so that
// A6's dispatcher, C6's transient builds and CFakeIoBackend's liveness checks run against real blocks before B6 lands.
// Every block comes from the CRT heap, its header and data in one aligned allocation, whatever its size (no virtual
// ranges, so VirtualRanges stays 0, and no Debug poison); each heap's counters sit behind one mutex; the live-block
// hooks read one process-wide map. Piece B6 replaces this file with the heap of §8.7.
namespace frt::assets
{
namespace
{
// One heap's counters, behind its mutex.
struct SHeapState
{
	std::mutex Mutex;
	SAssetHeapCounters Total;
	SAssetHeapCounters Classes[AssetHeapClassCount];
	std::unordered_map<uint16, SAssetHeapCounters> AssetTypes;
	std::unordered_map<uint32, SAssetHeapCounters> LoadSets;
};

void AddBlock (SAssetHeapCounters& Counters, uint64 Bytes) noexcept
{
	Counters.Bytes += Bytes;
	++Counters.Blocks;
	if (Counters.Bytes > Counters.PeakBytes)
	{
		Counters.PeakBytes = Counters.Bytes;
	}
}

void RemoveBlock (SAssetHeapCounters& Counters, uint64 Bytes) noexcept
{
	frt_assert(Counters.Bytes >= Bytes && Counters.Blocks > 0u);
	Counters.Bytes -= Bytes;
	--Counters.Blocks;
}

// The live blocks of every heap, by start address (the test hooks; tracked after EnableLiveTracking).
struct SLiveBlock
{
	uintptr_t End = 0u;
	uint64 Serial = 0u;
};

struct SLiveTable
{
	std::mutex Mutex;
	std::map<uintptr_t, SLiveBlock> Blocks;
};

SLiveTable& GetLiveTable ()
{
	static SLiveTable table;
	return table;
}

std::atomic<bool> GLiveTracking { false };
std::atomic<uint64> GNextSerial { 1u };

constexpr uint64 RoundUp (uint64 Value, uint64 Align) noexcept
{
	return (Value + Align - 1u) & ~(Align - 1u);
}
}

struct SAssetHeapBlock::SHeader
{
	std::atomic<uint32> RefCount { 1u };
	uint32 AllocAlign = 0u;        // the alignment the allocation was made with (operator delete needs it)
	SHeapState* State = nullptr;   // the allocating heap's counters
	void* Data = nullptr;
	uint64 Size = 0u;
	uint64 Serial = 0u;            // nonzero while the block is in the live table
	SAssetHeapTag Tag;
};

struct CAssetHeap::SImpl
{
	SHeapState State;
};

namespace
{
// The last reference went: uncount, untrack and free (any thread).
void FreeBlock (SAssetHeapBlock::SHeader* Header) noexcept
{
	if (Header->Serial != 0u)
	{
		SLiveTable& live = GetLiveTable();
		const std::lock_guard lock(live.Mutex);
		live.Blocks.erase(reinterpret_cast<uintptr_t>(Header->Data));
	}
	{
		SHeapState& state = *Header->State;
		const std::lock_guard lock(state.Mutex);
		RemoveBlock(state.Total, Header->Size);
		RemoveBlock(state.Classes[static_cast<uint32>(Header->Tag.Class)], Header->Size);
		RemoveBlock(state.AssetTypes[Header->Tag.AssetType], Header->Size);
		RemoveBlock(state.LoadSets[Header->Tag.LoadSet], Header->Size);
	}
	const std::align_val_t align { Header->AllocAlign };
	Header->~SHeader();
	::operator delete(static_cast<void*>(Header), align);
}

void ReleaseHeader (SAssetHeapBlock::SHeader* Header) noexcept
{
	if (Header != nullptr && Header->RefCount.fetch_sub(1u, std::memory_order_acq_rel) == 1u)
	{
		FreeBlock(Header);
	}
}
}


SAssetHeapBlock::SAssetHeapBlock (const SAssetHeapBlock& Other) noexcept
	: Header(Other.Header)
{
	if (Header != nullptr)
	{
		Header->RefCount.fetch_add(1u, std::memory_order_relaxed);
	}
}

SAssetHeapBlock::SAssetHeapBlock (SAssetHeapBlock&& Other) noexcept
	: Header(std::exchange(Other.Header, nullptr))
{}

SAssetHeapBlock& SAssetHeapBlock::operator= (const SAssetHeapBlock& Other) noexcept
{
	if (Other.Header != nullptr)
	{
		Other.Header->RefCount.fetch_add(1u, std::memory_order_relaxed);
	}
	ReleaseHeader(std::exchange(Header, Other.Header));
	return *this;
}

SAssetHeapBlock& SAssetHeapBlock::operator= (SAssetHeapBlock&& Other) noexcept
{
	if (this != &Other)
	{
		ReleaseHeader(std::exchange(Header, std::exchange(Other.Header, nullptr)));
	}
	return *this;
}

SAssetHeapBlock::~SAssetHeapBlock ()
{
	ReleaseHeader(Header);
}

void SAssetHeapBlock::Reset () noexcept
{
	ReleaseHeader(std::exchange(Header, nullptr));
}

void* SAssetHeapBlock::GetData () const noexcept
{
	return Header != nullptr ? Header->Data : nullptr;
}

uint64 SAssetHeapBlock::GetSize () const noexcept
{
	return Header != nullptr ? Header->Size : 0u;
}

SAssetHeapTag SAssetHeapBlock::GetTag () const noexcept
{
	return Header != nullptr ? Header->Tag : SAssetHeapTag {};
}

uint32 SAssetHeapBlock::GetRefCount () const noexcept
{
	return Header != nullptr ? Header->RefCount.load(std::memory_order_relaxed) : 0u;
}


CAssetHeap& CAssetHeap::Get ()
{
	static CAssetHeap heap;
	return heap;
}

CAssetHeap::CAssetHeap ()
	: Impl(std::make_unique<SImpl>())
{}

CAssetHeap::~CAssetHeap ()
{
	frt_assert(GetTotal().Blocks == 0u);   // a block's last release frees into its heap
}

SAssetHeapBlock CAssetHeap::Allocate (uint64 Bytes, uint32 Align, const SAssetHeapTag& Tag)
{
	const bool bValid = Bytes > 0u && Align > 0u && (Align & (Align - 1u)) == 0u && Align <= MaxAlignment
		&& static_cast<uint32>(Tag.Class) < AssetHeapClassCount;
	frt_assert(bValid);
	if (!bValid)
	{
		return {};
	}
	const uint64 allocAlign = Align > alignof(SAssetHeapBlock::SHeader) ? Align : alignof(SAssetHeapBlock::SHeader);
	const uint64 dataOffset = RoundUp(sizeof(SAssetHeapBlock::SHeader), allocAlign);
	if (Bytes > SIZE_MAX - dataOffset)
	{
		return {};
	}
	void* memory = ::operator new(static_cast<size_t>(dataOffset + Bytes), std::align_val_t { static_cast<size_t>(allocAlign) },
		std::nothrow);
	if (memory == nullptr)
	{
		return {};
	}
	SAssetHeapBlock::SHeader* header = new (memory) SAssetHeapBlock::SHeader();
	header->AllocAlign = static_cast<uint32>(allocAlign);
	header->State = &Impl->State;
	header->Data = static_cast<uint8*>(memory) + dataOffset;
	header->Size = Bytes;
	header->Tag = Tag;
	{
		SHeapState& state = Impl->State;
		const std::lock_guard lock(state.Mutex);
		AddBlock(state.Total, Bytes);
		AddBlock(state.Classes[static_cast<uint32>(Tag.Class)], Bytes);
		AddBlock(state.AssetTypes[Tag.AssetType], Bytes);
		AddBlock(state.LoadSets[Tag.LoadSet], Bytes);
	}
	if (GLiveTracking.load(std::memory_order_acquire))
	{
		header->Serial = GNextSerial.fetch_add(1u, std::memory_order_relaxed);
		const uintptr_t start = reinterpret_cast<uintptr_t>(header->Data);
		SLiveTable& live = GetLiveTable();
		const std::lock_guard lock(live.Mutex);
		live.Blocks.insert_or_assign(start, SLiveBlock { start + static_cast<uintptr_t>(Bytes), header->Serial });
	}
	SAssetHeapBlock block;
	block.Header = header;
	return block;
}

SAssetHeapCounters CAssetHeap::GetTotal () const noexcept
{
	const std::lock_guard lock(Impl->State.Mutex);
	return Impl->State.Total;
}

SAssetHeapCounters CAssetHeap::GetClassCounters (EAssetHeapClass Class) const noexcept
{
	if (static_cast<uint32>(Class) >= AssetHeapClassCount)
	{
		return {};
	}
	const std::lock_guard lock(Impl->State.Mutex);
	return Impl->State.Classes[static_cast<uint32>(Class)];
}

SAssetHeapCounters CAssetHeap::GetAssetTypeCounters (uint16 AssetType) const noexcept
{
	const std::lock_guard lock(Impl->State.Mutex);
	const auto it = Impl->State.AssetTypes.find(AssetType);
	return it != Impl->State.AssetTypes.end() ? it->second : SAssetHeapCounters {};
}

SAssetHeapCounters CAssetHeap::GetLoadSetCounters (uint32 LoadSet) const noexcept
{
	const std::lock_guard lock(Impl->State.Mutex);
	const auto it = Impl->State.LoadSets.find(LoadSet);
	return it != Impl->State.LoadSets.end() ? it->second : SAssetHeapCounters {};
}

uint64 CAssetHeap::GetLiveSerial (const void* Address, uint64 Bytes) noexcept
{
	if (Address == nullptr || !GLiveTracking.load(std::memory_order_acquire))
	{
		return 0u;
	}
	const uintptr_t start = reinterpret_cast<uintptr_t>(Address);
	const uint64 span = Bytes != 0u ? Bytes : 1u;   // an empty range is live where its first byte would be
	if (span > UINTPTR_MAX - start)
	{
		return 0u;
	}
	SLiveTable& live = GetLiveTable();
	const std::lock_guard lock(live.Mutex);
	auto it = live.Blocks.upper_bound(start);
	if (it == live.Blocks.begin())
	{
		return 0u;
	}
	--it;
	return start + static_cast<uintptr_t>(span) <= it->second.End ? it->second.Serial : 0u;
}

bool CAssetHeap::IsLiveRange (const void* Address, uint64 Bytes) noexcept
{
	return GetLiveSerial(Address, Bytes) != 0u;
}

void CAssetHeap::EnableLiveTracking () noexcept
{
	GLiveTracking.store(true, std::memory_order_release);
}
}
