#include "Assets/Runtime/AssetHeap.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>

#include "Asserts.h"
#include "Platform/VirtualMemory.h"


// CAssetHeap (AssetManager-Design §8.7, §8.15; M6 brief, piece B6). Two kinds of block behind one 8-byte handle:
//	- small (under LargeBlockBytes): header and data in one aligned CRT allocation, the data right after the header at
//	  the asked alignment. The CRT heap is thread-safe, so any thread allocates and frees.
//	- large (LargeBlockBytes or more): the data is a range of its own, reserved and committed through
//	  platform::ReserveVirtual/CommitVirtual (so it starts on the allocation granularity, 64 KiB, which covers every
//	  alignment up to MaxAlignment), and the header a small CRT allocation beside it. The range goes back to the OS when
//	  the block dies, so large decode buffers never fragment a heap.
// Each heap's counters sit behind its own mutex (class, asset type, load set and total, each with its peak): an
// allocation or a free takes it once, for a few additions. The live-block hooks read one process-wide map, kept only
// after EnableLiveTracking (Core-Test's CFakeIoBackend), so engine runs pay nothing for them.
//
// Debug makes late readers visible: a freed small block is filled with 0xDD before the CRT gets it back, and a freed
// large range is decommitted at once and kept reserved in a bounded quarantine (oldest released first), so a read
// through a stale pointer faults instead of reading a later block that happens to reuse the addresses.
namespace frt::assets
{
namespace
{
// Debug's quarantine of decommitted large ranges, per heap: at most this many stay reserved, oldest released first.
constexpr size_t LargeQuarantineRanges = 64u;
constexpr uint8 FreedPoison = 0xDDu;

constexpr uint64 RoundUp (uint64 Value, uint64 Align) noexcept
{
	return (Value + Align - 1u) & ~(Align - 1u);
}

void AddBlock (SAssetHeapCounters& Counters, uint64 Bytes, bool bLarge) noexcept
{
	Counters.Bytes += Bytes;
	++Counters.Blocks;
	Counters.VirtualRanges += bLarge ? 1u : 0u;
	if (Counters.Bytes > Counters.PeakBytes)
	{
		Counters.PeakBytes = Counters.Bytes;
	}
}

void RemoveBlock (SAssetHeapCounters& Counters, uint64 Bytes, bool bLarge) noexcept
{
	frt_assert(Counters.Bytes >= Bytes && Counters.Blocks > 0u && (!bLarge || Counters.VirtualRanges > 0u));
	Counters.Bytes -= Bytes;
	--Counters.Blocks;
	Counters.VirtualRanges -= bLarge ? 1u : 0u;
}

// A decommitted large range Debug keeps reserved for a while (see the file comment).
struct SQuarantinedRange
{
	void* Base = nullptr;
	uint64 ReservedBytes = 0u;
};

// One heap's counters, behind its mutex, and Debug's quarantine.
struct SHeapState
{
	std::mutex Mutex;
	SAssetHeapCounters Total;
	SAssetHeapCounters Classes[AssetHeapClassCount];
	std::unordered_map<uint16, SAssetHeapCounters> AssetTypes;
	std::unordered_map<uint32, SAssetHeapCounters> LoadSets;
	std::deque<SQuarantinedRange> Quarantine;
};

// The live blocks of every heap, by data address (the test hooks; tracked after EnableLiveTracking).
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
}

struct SAssetHeapBlock::SHeader
{
	std::atomic<uint32> RefCount { 1u };
	uint32 AllocAlign = 0u;        // small: the alignment of the CRT allocation (operator delete needs it); large: 0
	SHeapState* State = nullptr;   // the allocating heap's counters
	void* Data = nullptr;
	uint64 Size = 0u;
	uint64 Serial = 0u;            // nonzero while the block is in the live table
	SAssetHeapTag Tag;
	bool bLarge = false;           // Data is a range of its own, reserved with Size bytes
};

struct CAssetHeap::SImpl
{
	SHeapState State;

	~SImpl ()
	{
		for (const SQuarantinedRange& range : State.Quarantine)
		{
			platform::ReleaseVirtual(range.Base, range.ReservedBytes);
		}
	}
};

namespace
{
uint64 GetCommitBytes (uint64 Bytes) noexcept
{
	return RoundUp(Bytes, platform::GetPageSize());
}

// The last reference went: untrack, poison or decommit (Debug), uncount and free, on whatever thread that is.
void FreeBlock (SAssetHeapBlock::SHeader* Header) noexcept
{
	if (Header->Serial != 0u)
	{
		SLiveTable& live = GetLiveTable();
		const std::lock_guard lock(live.Mutex);
		live.Blocks.erase(reinterpret_cast<uintptr_t>(Header->Data));
	}
	SHeapState& state = *Header->State;
	SQuarantinedRange released;
#if FRT_BUILD_DEBUG
	if (Header->bLarge)
	{
		const bool bDecommitted = platform::DecommitVirtual(Header->Data, GetCommitBytes(Header->Size));
		frt_assert(bDecommitted);
	}
	else
	{
		std::memset(Header->Data, FreedPoison, static_cast<size_t>(Header->Size));
	}
#endif
	{
		const std::lock_guard lock(state.Mutex);
		RemoveBlock(state.Total, Header->Size, Header->bLarge);
		RemoveBlock(state.Classes[static_cast<uint32>(Header->Tag.Class)], Header->Size, Header->bLarge);
		RemoveBlock(state.AssetTypes[Header->Tag.AssetType], Header->Size, Header->bLarge);
		RemoveBlock(state.LoadSets[Header->Tag.LoadSet], Header->Size, Header->bLarge);
#if FRT_BUILD_DEBUG
		if (Header->bLarge)
		{
			state.Quarantine.push_back(SQuarantinedRange { Header->Data, Header->Size });
			if (state.Quarantine.size() > LargeQuarantineRanges)
			{
				released = state.Quarantine.front();
				state.Quarantine.pop_front();
			}
		}
#endif
	}
	if (Header->bLarge)
	{
#if !FRT_BUILD_DEBUG
		released = SQuarantinedRange { Header->Data, Header->Size };
#endif
		Header->~SHeader();
		::operator delete(static_cast<void*>(Header));
	}
	else
	{
		const std::align_val_t align { Header->AllocAlign };
		Header->~SHeader();
		::operator delete(static_cast<void*>(Header), align);
	}
	if (released.Base != nullptr)
	{
		[[maybe_unused]] const bool bReleased = platform::ReleaseVirtual(released.Base, released.ReservedBytes);
		frt_assert(bReleased);
	}
}

void ReleaseHeader (SAssetHeapBlock::SHeader* Header) noexcept
{
	if (Header != nullptr && Header->RefCount.fetch_sub(1u, std::memory_order_acq_rel) == 1u)
	{
		FreeBlock(Header);
	}
}

// A small block: header and data in one aligned CRT allocation. Null when the CRT has no memory.
SAssetHeapBlock::SHeader* AllocateSmall (uint64 Bytes, uint32 Align) noexcept
{
	const uint64 allocAlign = Align > alignof(SAssetHeapBlock::SHeader) ? Align : alignof(SAssetHeapBlock::SHeader);
	const uint64 dataOffset = RoundUp(sizeof(SAssetHeapBlock::SHeader), allocAlign);
	void* memory = ::operator new(static_cast<size_t>(dataOffset + Bytes), std::align_val_t { static_cast<size_t>(allocAlign) },
		std::nothrow);
	if (memory == nullptr)
	{
		return nullptr;
	}
	SAssetHeapBlock::SHeader* header = new (memory) SAssetHeapBlock::SHeader();
	header->AllocAlign = static_cast<uint32>(allocAlign);
	header->Data = static_cast<uint8*>(memory) + dataOffset;
	return header;
}

// A large block: a range of its own, committed whole, and its header on the CRT heap. Null when either fails.
SAssetHeapBlock::SHeader* AllocateLarge (uint64 Bytes) noexcept
{
	void* const range = platform::ReserveVirtual(Bytes);
	if (range == nullptr)
	{
		return nullptr;
	}
	if (!platform::CommitVirtual(range, GetCommitBytes(Bytes)))
	{
		platform::ReleaseVirtual(range, Bytes);
		return nullptr;
	}
	void* memory = ::operator new(sizeof(SAssetHeapBlock::SHeader), std::nothrow);
	if (memory == nullptr)
	{
		platform::ReleaseVirtual(range, Bytes);
		return nullptr;
	}
	SAssetHeapBlock::SHeader* header = new (memory) SAssetHeapBlock::SHeader();
	header->Data = range;
	header->bLarge = true;
	return header;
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
	if (!bValid || Bytes > SIZE_MAX - 2u * MaxAlignment)
	{
		return {};
	}
	const bool bLarge = Bytes >= LargeBlockBytes;
	SAssetHeapBlock::SHeader* const header = bLarge ? AllocateLarge(Bytes) : AllocateSmall(Bytes, Align);
	if (header == nullptr)
	{
		return {};
	}
	header->State = &Impl->State;
	header->Size = Bytes;
	header->Tag = Tag;
	{
		SHeapState& state = Impl->State;
		const std::lock_guard lock(state.Mutex);
		AddBlock(state.Total, Bytes, bLarge);
		AddBlock(state.Classes[static_cast<uint32>(Tag.Class)], Bytes, bLarge);
		AddBlock(state.AssetTypes[Tag.AssetType], Bytes, bLarge);
		AddBlock(state.LoadSets[Tag.LoadSet], Bytes, bLarge);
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
