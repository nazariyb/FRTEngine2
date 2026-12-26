#include "Assets/Runtime/SlotTable.h"

#include <algorithm>
#include <cstddef>
#include <deque>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Log/Log.h"
#include "Platform/Thread.h"
#include "Platform/VirtualMemory.h"


// The slot table (AssetManager-Design §8.2, §8.7; M6 piece B6). See SlotTable.h for the rules; this file keeps the
// layout. One reservation holds every column, each at the start of its own run of whole commit steps, sized for the
// table's capacity; EnsureCommitted commits each column in CommitStepBytes steps as the high-water mark rises and
// constructs the elements the new step covers (committed pages read as zero, and every column's zero is its "unused"
// value). The free list, the id map and the cold pools (strings, lists) are CRT memory beside the range, main-thread
// only. The zero queue is an intrusive Treiber stack through the QueueNext column: producers on any thread push with a
// CAS on ZeroHead, and the main thread takes the whole stack at once with an exchange, so pushes never allocate and the
// ABA case of a stack is harmless (a pusher writes only its own node's link, and the consumer never pops one node).
//
// The zero state column (SlotTable.h names the four values) keeps one rule: an index is in the stack exactly while its
// state is Queued or Stale. Releasers on any thread only ever move Armed to Queued; every other move is the main
// thread's (ArmZero, SettleZero, the drain), so a main-thread transition out of Queued or Stale never races a releaser,
// and one out of Armed is a compare-exchange that a racing releaser's push makes fail and retry.
namespace frt::assets
{
namespace
{
constexpr uint32 ZeroQueueEmpty = 0xFFFFFFFFu;

// The zero state column. 0 is Settled, so a slot of a freshly committed step (pages read as zero) has nothing to report.
constexpr uint8 ZeroSettled = 0u;
constexpr uint8 ZeroArmed = 1u;
constexpr uint8 ZeroQueued = 2u;
constexpr uint8 ZeroStale = 3u;

// The State column holds an EAssetState below its dependency-gone bit (M9b decision 13).
static_assert(AssetStateCapacity <= 0x80u, "EAssetState must leave the State column's top bit free");

// Flags column.
constexpr uint8 FlagAllocated = 1u << 0u;
constexpr uint8 FlagCooked = 1u << 1u;
constexpr uint8 FlagWrongTypeReported = 1u << 2u;

std::atomic<CSlotTable*> GCurrent { nullptr };

// The Unbound sentinel (§6.7, §8.9): a payload address no type owns. Zeroed static storage, larger than a cache line, so a
// stray read through it in Development or Release reads zeros rather than faulting; typed access asserts in Debug and is
// null otherwise (SlotApi.cpp).
alignas(64) const uint8 GUnboundSentinel[256] = {};

constexpr uint64 RoundUp (uint64 Value, uint64 Align) noexcept
{
	return (Value + Align - 1u) / Align * Align;
}

constexpr uint32 NextGeneration (uint32 Generation) noexcept
{
	return Generation + 1u != 0u ? Generation + 1u : 1u;
}


// The cold record of a slot: strings and lists by handle into the table's CRT pools (0: none).
struct SSlotCold
{
	SAssetId Id;
	uint64 LastUsedFrame = 0u;
	uint64 ResidentBytes[SlotPoolCount] = {};
	uint32 DebugName = 0u;
	uint32 ErrorText = 0u;
	uint32 RequesterFile = 0u;   // interned
	uint32 RequesterLine = 0u;
	uint32 Imports = 0u;
	uint32 Sets = 0u;
	uint32 Closure = 0u;
	reflect::TypeId RowType = reflect::InvalidTypeId;
};


template <typename T>
void ConstructElements (void* Base, size_t From, size_t To) noexcept
{
	T* const elements = static_cast<T*>(Base);
	for (size_t i = From; i < To; ++i)
	{
		new (elements + i) T();
	}
}


// One column of the range.
struct SColumn
{
	uint8* Base = nullptr;
	uint32 ElementSize = 0u;
	uint64 ReservedBytes = 0u;
	uint64 CommittedBytes = 0u;
	void (*Construct)(void* Base, size_t From, size_t To) noexcept = nullptr;
};


// Owned strings (debug names, error texts), each released with its slot, and interned ones (requester files), kept for
// the session. std::deque: an element never moves when others are added, so views stay valid.
class CStringPool
{
public:
	uint32 Add (FStringView Text)
	{
		if (Text.IsEmpty())
		{
			return 0u;
		}
		if (!FreeOwned.empty())
		{
			const uint32 index = FreeOwned.back();
			FreeOwned.pop_back();
			Owned[index] = FString(Text);
			return index + 1u;
		}
		Owned.emplace_back(Text);
		return static_cast<uint32>(Owned.size());
	}

	void Release (uint32 Handle)
	{
		if (Handle != 0u)
		{
			Owned[Handle - 1u] = FString();
			FreeOwned.push_back(Handle - 1u);
		}
	}

	[[nodiscard]] FStringView GetOwned (uint32 Handle) const noexcept
	{
		return Handle != 0u ? Owned[Handle - 1u].View() : FStringView();
	}

	uint32 Intern (FStringView Text)
	{
		if (Text.IsEmpty())
		{
			return 0u;
		}
		const auto found = InternIndex.find(Text);
		if (found != InternIndex.end())
		{
			return found->second;
		}
		Interned.emplace_back(Text);
		const uint32 handle = static_cast<uint32>(Interned.size());
		InternIndex.emplace(Interned.back().View(), handle);
		return handle;
	}

	[[nodiscard]] FStringView GetInterned (uint32 Handle) const noexcept
	{
		return Handle != 0u ? Interned[Handle - 1u].View() : FStringView();
	}

	void Clear ()
	{
		InternIndex.clear();
		Interned.clear();
		Owned.clear();
		FreeOwned.clear();
	}

private:
	std::deque<FString> Owned;
	std::vector<uint32> FreeOwned;
	std::deque<FString> Interned;
	std::unordered_map<FStringView, uint32, SStringHash, SStringEqual> InternIndex;
};


// Small per-slot lists by handle (0: empty), each released with its slot.
template <typename T>
class TListPool
{
public:
	// Replaces the list Handle names (0: none) with Items; returns the handle to keep (0 when Items is empty).
	uint32 Set (uint32 Handle, std::span<const T> Items)
	{
		if (Items.empty())
		{
			Release(Handle);
			return 0u;
		}
		if (Handle == 0u)
		{
			Handle = Acquire();
		}
		Lists[Handle - 1u].assign(Items.begin(), Items.end());
		return Handle;
	}

	// Appends Item, creating the list when Handle is 0; returns the handle to keep.
	uint32 Append (uint32 Handle, const T& Item)
	{
		if (Handle == 0u)
		{
			Handle = Acquire();
		}
		Lists[Handle - 1u].push_back(Item);
		return Handle;
	}

	[[nodiscard]] std::span<const T> Get (uint32 Handle) const noexcept
	{
		return Handle != 0u ? std::span<const T>(Lists[Handle - 1u]) : std::span<const T>();
	}

	[[nodiscard]] std::vector<T>& GetMutable (uint32 Handle) noexcept { return Lists[Handle - 1u]; }

	void Release (uint32 Handle)
	{
		if (Handle != 0u)
		{
			Lists[Handle - 1u].clear();
			Free.push_back(Handle - 1u);
		}
	}

	void Clear ()
	{
		Lists.clear();
		Free.clear();
	}

private:
	uint32 Acquire ()
	{
		if (!Free.empty())
		{
			const uint32 index = Free.back();
			Free.pop_back();
			return index + 1u;
		}
		Lists.emplace_back();
		return static_cast<uint32>(Lists.size());
	}

	std::deque<std::vector<T>> Lists;
	std::vector<uint32> Free;
};


// The column indices, in reservation order.
enum EColumn : uint32
{
	ColumnGeneration,
	ColumnLoadEpoch,
	ColumnState,
	ColumnAssetType,
	ColumnType,
	ColumnPublic,
	ColumnPrivate,
	ColumnInFlight,
	ColumnContentVersion,
	ColumnPayload,
	ColumnId,
	ColumnZeroState,
	ColumnQueueNext,
	ColumnFlags,
	ColumnCold,
	ColumnCount,
};
}


// ---- CSlotIdMap ----


struct CSlotIdMap::SEntry
{
	uint64 Key = 0u;     // 0: empty or a tombstone (SAssetId64 0 means none, so no id is 0)
	uint32 Value = 0u;   // the slot index; for Key 0, 0 is empty and Tombstone a tombstone
	uint32 Padding = 0u;
};


namespace
{
constexpr uint32 Tombstone = 1u;
constexpr uint32 MinMapCapacity = 16u;

// Fibonacci hashing: SAssetId64 values are XXH3 outputs already, but a multiply keeps clustered test ids apart too.
uint32 HomeOf (uint64 Key, uint32 Capacity) noexcept
{
	return static_cast<uint32>((Key * 0x9E3779B97F4A7C15ull) >> 32u) & (Capacity - 1u);
}
}


CSlotIdMap::CSlotIdMap () noexcept = default;

CSlotIdMap::~CSlotIdMap ()
{
	delete[] Entries;
}

bool CSlotIdMap::Insert (SAssetId64 Id, uint32 Value)
{
	frt_assert(Id.IsValid() && Value != NotFound);
	if (!Id.IsValid() || Value == NotFound)
	{
		return false;
	}
	if (static_cast<uint64>(Count + Tombstones + 1u) * 4u > static_cast<uint64>(Capacity) * 3u)
	{
		// More than half full: double; otherwise the same size, which drops the tombstones.
		uint32 capacity = Capacity < MinMapCapacity ? MinMapCapacity : Capacity;
		while (static_cast<uint64>(Count + 1u) * 2u > capacity)
		{
			capacity *= 2u;
		}
		Rehash(capacity);
	}
	uint32 index = HomeOf(Id.Value, Capacity);
	uint32 firstTombstone = NotFound;
	for (;;)
	{
		SEntry& entry = Entries[index];
		if (entry.Key == Id.Value)
		{
			return false;
		}
		if (entry.Key == 0u)
		{
			if (entry.Value == Tombstone)
			{
				firstTombstone = firstTombstone == NotFound ? index : firstTombstone;
			}
			else
			{
				break;
			}
		}
		index = (index + 1u) & (Capacity - 1u);
	}
	if (firstTombstone != NotFound)
	{
		index = firstTombstone;
		--Tombstones;
	}
	Entries[index].Key = Id.Value;
	Entries[index].Value = Value;
	++Count;
	return true;
}

bool CSlotIdMap::Erase (SAssetId64 Id) noexcept
{
	if (Capacity == 0u || !Id.IsValid())
	{
		return false;
	}
	uint32 index = HomeOf(Id.Value, Capacity);
	for (;;)
	{
		SEntry& entry = Entries[index];
		if (entry.Key == Id.Value)
		{
			entry.Key = 0u;
			entry.Value = Tombstone;
			--Count;
			++Tombstones;
			return true;
		}
		if (entry.Key == 0u && entry.Value != Tombstone)
		{
			return false;
		}
		index = (index + 1u) & (Capacity - 1u);
	}
}

uint32 CSlotIdMap::Find (SAssetId64 Id) const noexcept
{
	if (Capacity == 0u || !Id.IsValid())
	{
		return NotFound;
	}
	uint32 index = HomeOf(Id.Value, Capacity);
	for (;;)
	{
		const SEntry& entry = Entries[index];
		if (entry.Key == Id.Value)
		{
			return entry.Value;
		}
		if (entry.Key == 0u && entry.Value != Tombstone)
		{
			return NotFound;
		}
		index = (index + 1u) & (Capacity - 1u);
	}
}

void CSlotIdMap::Clear () noexcept
{
	delete[] Entries;
	Entries = nullptr;
	Capacity = 0u;
	Count = 0u;
	Tombstones = 0u;
}

void CSlotIdMap::ForEach (TFunctionRef<void(SAssetId64, uint32)> Visit) const
{
	for (uint32 i = 0u; i < Capacity; ++i)
	{
		if (Entries[i].Key != 0u)
		{
			Visit(SAssetId64 { Entries[i].Key }, Entries[i].Value);
		}
	}
}

void CSlotIdMap::Rehash (uint32 NewCapacity)
{
	SEntry* const old = Entries;
	const uint32 oldCapacity = Capacity;
	Entries = new SEntry[NewCapacity]();
	Capacity = NewCapacity;
	Tombstones = 0u;
	for (uint32 i = 0u; i < oldCapacity; ++i)
	{
		if (old[i].Key != 0u)
		{
			uint32 index = HomeOf(old[i].Key, Capacity);
			while (Entries[index].Key != 0u)
			{
				index = (index + 1u) & (Capacity - 1u);
			}
			Entries[index] = old[i];
		}
	}
	delete[] old;
}


// ---- CSlotTable ----


struct CSlotTable::SImpl
{
	void* Range = nullptr;
	uint64 ReservedBytes = 0u;
	SColumn Columns[ColumnCount];
	SSlotCold* Cold = nullptr;

	std::vector<uint32> FreeList;   // freed CreateSlot indices; the most recent is reused first
	CSlotIdMap IdMap;
	uint32 CookedCount = 0u;
	uint32 LiveCount = 0u;
	bool bShutDownDone = false;

	CStringPool Strings;
	TListPool<HAsset> Imports;
	TListPool<uint32> Sets;
	TListPool<reflect::TypeId> Closures;
	std::vector<uint32> DrainScratch;

	std::atomic<FZeroReleaseHook> ZeroReleaseHook { nullptr };   // SetZeroReleaseHookForTest
	std::atomic<void*> ZeroReleaseContext { nullptr };

	// Frees what a slot's cold record owns and resets the fields FreeSlot resets for every slot.
	void ResetColdLoad (SSlotCold& Record)
	{
		Strings.Release(Record.ErrorText);
		Imports.Release(Record.Imports);
		Sets.Release(Record.Sets);
		Record.ErrorText = 0u;
		Record.Imports = 0u;
		Record.Sets = 0u;
		Record.RequesterFile = 0u;
		Record.RequesterLine = 0u;
		Record.LastUsedFrame = 0u;
		std::fill(std::begin(Record.ResidentBytes), std::end(Record.ResidentBytes), 0u);
	}

	// And what only a slot leaving the table drops: its identity's strings and lists.
	void ResetColdIdentity (SSlotCold& Record)
	{
		Strings.Release(Record.DebugName);
		Closures.Release(Record.Closure);
		Record = SSlotCold {};
	}
};


CSlotTable& CSlotTable::Get ()
{
	// Constructed in place in static storage and never destroyed: the range, and the table a late TAssetPtr destructor
	// reads, stay until process exit.
	alignas(CSlotTable) static std::byte storage[sizeof(CSlotTable)];
	static CSlotTable* const table = new (storage) CSlotTable(DefaultCapacity);
	return *table;
}

CSlotTable* CSlotTable::GetCurrent () noexcept
{
	return GCurrent.load(std::memory_order_acquire);
}

const void* CSlotTable::GetUnboundSentinel () noexcept
{
	return GUnboundSentinel;
}

CSlotTable::CSlotTable (uint32 InCapacity)
	: Capacity(InCapacity)
	, ZeroHead(ZeroQueueEmpty)
	, Impl(std::make_unique<SImpl>())
{
	struct SLayout
	{
		uint32 ElementSize;
		void (*Construct)(void*, size_t, size_t) noexcept;
	};
	const SLayout layout[ColumnCount] = {
		{ sizeof(std::atomic<uint32>), &ConstructElements<std::atomic<uint32>> },        // Generation
		{ sizeof(uint32), &ConstructElements<uint32> },                                   // LoadEpoch
		{ sizeof(std::atomic<uint8>), &ConstructElements<std::atomic<uint8>> },          // State
		{ sizeof(EAssetTypeIndex), &ConstructElements<EAssetTypeIndex> },                // AssetType
		{ sizeof(reflect::TypeId), &ConstructElements<reflect::TypeId> },                // Type
		{ sizeof(std::atomic<uint32>), &ConstructElements<std::atomic<uint32>> },        // Public
		{ sizeof(std::atomic<uint32>), &ConstructElements<std::atomic<uint32>> },        // Private
		{ sizeof(std::atomic<uint32>), &ConstructElements<std::atomic<uint32>> },        // InFlight
		{ sizeof(std::atomic<uint32>), &ConstructElements<std::atomic<uint32>> },        // ContentVersion
		{ sizeof(std::atomic<const void*>), &ConstructElements<std::atomic<const void*>> },   // Payload
		{ sizeof(std::atomic<uint64>), &ConstructElements<std::atomic<uint64>> },        // Id
		{ sizeof(std::atomic<uint8>), &ConstructElements<std::atomic<uint8>> },          // ZeroState
		{ sizeof(std::atomic<uint32>), &ConstructElements<std::atomic<uint32>> },        // QueueNext
		{ sizeof(uint8), &ConstructElements<uint8> },                                     // Flags
		{ sizeof(SSlotCold), &ConstructElements<SSlotCold> },                             // Cold
	};
	static_assert(
		std::atomic<uint32>::is_always_lock_free && std::atomic<uint8>::is_always_lock_free
		&& std::atomic<uint64>::is_always_lock_free && std::atomic<const void*>::is_always_lock_free);

	uint64 total = 0u;
	for (uint32 c = 0u; c < ColumnCount; ++c)
	{
		Impl->Columns[c].ElementSize = layout[c].ElementSize;
		Impl->Columns[c].Construct = layout[c].Construct;
		Impl->Columns[c].ReservedBytes =
			RoundUp(static_cast<uint64>(Capacity) * layout[c].ElementSize, CommitStepBytes);
		total += Impl->Columns[c].ReservedBytes;
	}
	Impl->Range = Capacity > 0u ? platform::ReserveVirtual(total) : nullptr;
	if (Impl->Range == nullptr)
	{
		log::Error(
			log::Assets, "slot table: could not reserve {} bytes of address space for {} slots", total, Capacity);
		Capacity = 0u;
		return;
	}
	Impl->ReservedBytes = total;
	uint8* cursor = static_cast<uint8*>(Impl->Range);
	for (uint32 c = 0u; c < ColumnCount; ++c)
	{
		Impl->Columns[c].Base = cursor;
		cursor += Impl->Columns[c].ReservedBytes;
	}
	Generations = reinterpret_cast<std::atomic<uint32>*>(Impl->Columns[ColumnGeneration].Base);
	LoadEpochs = reinterpret_cast<uint32*>(Impl->Columns[ColumnLoadEpoch].Base);
	States = reinterpret_cast<std::atomic<uint8>*>(Impl->Columns[ColumnState].Base);
	AssetTypes = reinterpret_cast<EAssetTypeIndex*>(Impl->Columns[ColumnAssetType].Base);
	Types = reinterpret_cast<reflect::TypeId*>(Impl->Columns[ColumnType].Base);
	Counts[0] = reinterpret_cast<std::atomic<uint32>*>(Impl->Columns[ColumnPublic].Base);
	Counts[1] = reinterpret_cast<std::atomic<uint32>*>(Impl->Columns[ColumnPrivate].Base);
	Counts[2] = reinterpret_cast<std::atomic<uint32>*>(Impl->Columns[ColumnInFlight].Base);
	ContentVersions = reinterpret_cast<std::atomic<uint32>*>(Impl->Columns[ColumnContentVersion].Base);
	Payloads = reinterpret_cast<std::atomic<const void*>*>(Impl->Columns[ColumnPayload].Base);
	Ids = reinterpret_cast<std::atomic<uint64>*>(Impl->Columns[ColumnId].Base);
	ZeroStates = reinterpret_cast<std::atomic<uint8>*>(Impl->Columns[ColumnZeroState].Base);
	QueueNext = reinterpret_cast<std::atomic<uint32>*>(Impl->Columns[ColumnQueueNext].Base);
	Flags = reinterpret_cast<uint8*>(Impl->Columns[ColumnFlags].Base);
	Impl->Cold = reinterpret_cast<SSlotCold*>(Impl->Columns[ColumnCold].Base);
}

CSlotTable::~CSlotTable ()
{
	CSlotTable* self = this;
	GCurrent.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
	if (Impl->Range != nullptr)
	{
		platform::ReleaseVirtual(Impl->Range, Impl->ReservedBytes);
	}
}

void CSlotTable::StartUp (uint64 MainThreadId)
{
	frt_assert(Impl->LiveCount == 0u && HighWater.load() == 0u);
	[[maybe_unused]] CSlotTable* const current = GCurrent.load(std::memory_order_acquire);
	frt_assert(current == nullptr || current == this || !current->IsStarted());
	MainThread.store(MainThreadId != 0u ? MainThreadId : platform::GetCurrentThreadId(), std::memory_order_relaxed);
	Impl->bShutDownDone = false;
	Phase.store(EPhase::Started, std::memory_order_release);
	GCurrent.store(this, std::memory_order_release);
}

uint32 CSlotTable::ShutDown ()
{
	frt_assert(IsMainThread());
	if (Impl->bShutDownDone || Phase.load() != EPhase::Started)
	{
		return 0u;
	}
	Impl->bShutDownDone = true;
	// The exported functions stop first, so nothing reads a column while it is reset.
	Phase.store(EPhase::ShutDown, std::memory_order_release);
	uint32 leaked = 0u;
	const uint32 highWater = HighWater.load();
	for (uint32 i = 0u; i < highWater; ++i)
	{
		if ((Flags[i] & FlagAllocated) != 0u)
		{
			leaked += AreCountsZero(i) ? 0u : 1u;
			Generations[i].store(NextGeneration(Generations[i].load()), std::memory_order_release);
		}
		for (uint32 k = 0u; k < SlotCountKinds; ++k)
		{
			Counts[k][i].store(0u, std::memory_order_relaxed);
		}
		States[i].store(static_cast<uint8>(EAssetState::Registered), std::memory_order_relaxed);
		ContentVersions[i].store(0u, std::memory_order_relaxed);
		Payloads[i].store(nullptr, std::memory_order_relaxed);
		Ids[i].store(0u, std::memory_order_relaxed);
		ZeroStates[i].store(ZeroSettled, std::memory_order_relaxed);   // the stack is emptied below
		Flags[i] = 0u;
		Impl->Cold[i] = SSlotCold {};
	}
	ZeroHead.store(ZeroQueueEmpty, std::memory_order_release);
	Impl->FreeList.clear();
	Impl->IdMap.Clear();
	Impl->Strings.Clear();
	Impl->Imports.Clear();
	Impl->Sets.Clear();
	Impl->Closures.Clear();
	Impl->CookedCount = 0u;
	Impl->LiveCount = 0u;
	HighWater.store(0u, std::memory_order_release);
	return leaked;
}

bool CSlotTable::IsMainThread () const noexcept
{
	const uint64 mainThread = MainThread.load(std::memory_order_relaxed);
	return mainThread == 0u || mainThread == platform::GetCurrentThreadId();
}

bool CSlotTable::EnsureCommitted (uint32 SlotCount)
{
	for (SColumn& column : Impl->Columns)
	{
		const uint64 needed = std::min(
			RoundUp(static_cast<uint64>(SlotCount) * column.ElementSize, CommitStepBytes), column.ReservedBytes);
		if (needed <= column.CommittedBytes)
		{
			continue;
		}
		if (!platform::CommitVirtual(column.Base + column.CommittedBytes, needed - column.CommittedBytes))
		{
			log::Error(log::Assets, "slot table: out of memory committing {} slots", SlotCount);
			return false;
		}
		column.Construct(
			column.Base, static_cast<size_t>(column.CommittedBytes / column.ElementSize),
			static_cast<size_t>(needed / column.ElementSize));
		column.CommittedBytes = needed;
	}
	return true;
}

void CSlotTable::InitSlot (uint32 Index, uint32 Generation, const SSlotInit& Init, bool bCooked)
{
	frt_assert(Counts[0][Index].load() == 0u && Counts[1][Index].load() == 0u && Counts[2][Index].load() == 0u);
	Generations[Index].store(Generation, std::memory_order_release);
	States[Index].store(static_cast<uint8>(EAssetState::Registered), std::memory_order_relaxed);
	AssetTypes[Index] = Init.AssetType;
	Types[Index] = Init.Type;
	ContentVersions[Index].store(0u, std::memory_order_relaxed);
	Payloads[Index].store(Init.Payload, std::memory_order_release);
	Ids[Index].store(Init.Id64.Value, std::memory_order_relaxed);
	Flags[Index] = static_cast<uint8>(FlagAllocated | (bCooked ? FlagCooked : 0u));
	// A new occupant has nothing to report; an entry an earlier occupant left in the queue stays there as Stale, and the
	// drain retires it.
	SettleZero(Index);
	SSlotCold& cold = Impl->Cold[Index];
	cold = SSlotCold {};
	cold.Id = Init.Id;
	cold.RowType = Init.RowType;
#if FRT_WITH_DEV_TOOLS
	cold.DebugName = Impl->Strings.Add(Init.DebugName);
#endif
	cold.Closure = Impl->Closures.Set(0u, Init.CodeTypeClosure);
	if (Init.bMapId && Init.Id64.IsValid())
	{
		Impl->IdMap.Insert(Init.Id64, Index);
	}
}

HAsset CSlotTable::CreateSlot (const SSlotInit& Init)
{
	frt_assert(IsMainThread());
	if (!IsStarted())
	{
		frt_assert(IsStarted());
		return {};
	}
	if (Init.bMapId && Init.Id64.IsValid() && Impl->IdMap.Find(Init.Id64) != CSlotIdMap::NotFound)
	{
		[[maybe_unused]] const bool bIdIsNew = false;
		frt_assert(bIdIsNew);
		return {};
	}
	uint32 index = 0u;
	const uint32 highWater = HighWater.load();
	if (!Impl->FreeList.empty())
	{
		index = Impl->FreeList.back();
		Impl->FreeList.pop_back();
	}
	else if (highWater < Capacity && EnsureCommitted(highWater + 1u))
	{
		index = highWater;
	}
	else
	{
		return {};
	}
	const uint32 generation = Generations[index].load() != 0u ? Generations[index].load() : 1u;
	InitSlot(index, generation, Init, false);
	++Impl->LiveCount;
	if (index == highWater)
	{
		HighWater.store(highWater + 1u, std::memory_order_release);
	}
	return HAsset { index, generation };
}

bool CSlotTable::MountCooked (uint32 Count, TFunctionRef<void(uint32 Index, SSlotInit& Out)> Describe)
{
	frt_assert(IsMainThread());
	if (!IsStarted() || HighWater.load() != 0u || Count > Capacity || !EnsureCommitted(Count))
	{
		return false;
	}
	for (uint32 i = 0u; i < Count; ++i)
	{
		SSlotInit init;
		Describe(i, init);
		frt_assert(init.Id64.IsValid() && Impl->IdMap.Find(init.Id64) == CSlotIdMap::NotFound);
		init.bMapId = true;
		const uint32 generation = Generations[i].load() != 0u ? Generations[i].load() : 1u;
		InitSlot(i, generation, init, true);
	}
	Impl->CookedCount = Count;
	Impl->LiveCount = Count;
	HighWater.store(Count, std::memory_order_release);
	return true;
}

void CSlotTable::FreeSlot (HAsset Slot)
{
	frt_assert(IsMainThread());
	if (!IsStarted() || !IsLive(Slot))
	{
		frt_assert(IsLive(Slot) || !IsStarted());
		return;
	}
	const uint32 index = Slot.Index;
	frt_assert(Counts[0][index].load() == 0u && Counts[1][index].load() == 0u && Counts[2][index].load() == 0u);
	SSlotCold& cold = Impl->Cold[index];
	Impl->ResetColdLoad(cold);
	States[index].store(static_cast<uint8>(EAssetState::Registered), std::memory_order_relaxed);
	ContentVersions[index].store(0u, std::memory_order_relaxed);
	Flags[index] = static_cast<uint8>(Flags[index] & ~FlagWrongTypeReported);
	Generations[index].store(NextGeneration(Slot.Generation), std::memory_order_release);
	// Freed at zero, perhaps before the drain reported it: nothing is reported for it now, and a releaser that saw its
	// zero but has not pushed yet finds the slot settled.
	SettleZero(index);
	if ((Flags[index] & FlagCooked) != 0u)
	{
		return;   // recycled in place: same index, id still mapped, a new generation
	}
	const SAssetId64 id { Ids[index].load(std::memory_order_relaxed) };
	if (id.IsValid() && Impl->IdMap.Find(id) == index)
	{
		Impl->IdMap.Erase(id);
	}
	Impl->ResetColdIdentity(cold);
	Ids[index].store(0u, std::memory_order_relaxed);
	Payloads[index].store(nullptr, std::memory_order_release);
	AssetTypes[index] = EAssetTypeIndex::Invalid;
	Types[index] = reflect::InvalidTypeId;
	Flags[index] = 0u;
	Impl->FreeList.push_back(index);
	--Impl->LiveCount;
}

HAsset CSlotTable::GetHandle (uint32 Index) const noexcept
{
	if (Index >= HighWater.load(std::memory_order_acquire) || (Flags[Index] & FlagAllocated) == 0u)
	{
		return {};
	}
	return HAsset { Index, Generations[Index].load(std::memory_order_acquire) };
}

HAsset CSlotTable::Find (SAssetId64 Id) const noexcept
{
	frt_assert(IsMainThread());
	if (!IsStarted())
	{
		return {};
	}
	const uint32 index = Impl->IdMap.Find(Id);
	return index != CSlotIdMap::NotFound ? GetHandle(index) : HAsset {};
}

void CSlotTable::ForEachLive (TFunctionRef<void(HAsset)> Visit) const
{
	frt_assert(IsMainThread());
	const uint32 highWater = HighWater.load();
	for (uint32 i = 0u; i < highWater; ++i)
	{
		if ((Flags[i] & FlagAllocated) != 0u)
		{
			Visit(HAsset { i, Generations[i].load(std::memory_order_relaxed) });
		}
	}
}

uint32 CSlotTable::GetLiveCount () const noexcept
{
	return Impl->LiveCount;
}

uint32 CSlotTable::GetCookedCount () const noexcept
{
	return Impl->CookedCount;
}

uint32 CSlotTable::GetCommittedSlots () const noexcept
{
	uint64 slots = Capacity;
	for (const SColumn& column : Impl->Columns)
	{
		slots = std::min(slots, column.ElementSize != 0u ? column.CommittedBytes / column.ElementSize : 0u);
	}
	return static_cast<uint32>(slots);
}

uint64 CSlotTable::GetCommittedBytes () const noexcept
{
	uint64 bytes = 0u;
	for (const SColumn& column : Impl->Columns)
	{
		bytes += column.CommittedBytes;
	}
	return bytes;
}

uint64 CSlotTable::GetReservedBytes () const noexcept
{
	return Impl->ReservedBytes;
}


// ---- The three counts and the zero queue ----

std::atomic<uint32>& CSlotTable::CountOf (uint32 Index, ESlotCount Count) const noexcept
{
	return Counts[static_cast<uint32>(Count)][Index];
}

uint32 CSlotTable::AddRef (HAsset Slot, ESlotCount Count) noexcept
{
	if (!IsLive(Slot))
	{
		return 0u;
	}
	const uint32 previous = CountOf(Slot.Index, Count).fetch_add(1u, std::memory_order_seq_cst);
	// Raising a count from zero races with the drain and with eviction, which run on the main thread only (§8.3).
	frt_assert(previous != 0u || IsMainThread());
	frt_assert(previous != 0xFFFFFFFFu);
	if (previous == 0u)
	{
		// Before any other thread can hold this count (it gets one only after this returns), so the next drop of all three
		// to zero pushes.
		ArmZero(Slot.Index);
	}
	return previous + 1u;
}

uint32 CSlotTable::ReleaseRef (HAsset Slot, ESlotCount Count) noexcept
{
	if (!IsLive(Slot))
	{
		return 0u;
	}
	const uint32 index = Slot.Index;
	std::atomic<uint32>& count = CountOf(index, Count);
	const uint32 previous = count.fetch_sub(1u, std::memory_order_seq_cst);
	if (previous == 0u)
	{
		frt_assert(previous != 0u);   // released a count nobody held
		count.fetch_add(1u, std::memory_order_seq_cst);
		return 0u;
	}
	if (previous == 1u)
	{
		// The other two, seq_cst after the decrement: of two releasers that each drop a different count to zero, at least
		// one sees the other's zero (the store-buffering case), and the Armed -> Queued exchange lets only one of them
		// push - and none once the drain has reported this zero (Settled) or holds an entry for it (Queued).
		const uint32 kind = static_cast<uint32>(Count);
		if (Counts[(kind + 1u) % SlotCountKinds][index].load(std::memory_order_seq_cst) == 0u
			&& Counts[(kind + 2u) % SlotCountKinds][index].load(std::memory_order_seq_cst) == 0u)
		{
			if (const FZeroReleaseHook hook = Impl->ZeroReleaseHook.load(std::memory_order_acquire))
			{
				hook(Impl->ZeroReleaseContext.load(std::memory_order_relaxed), Slot);
			}
			uint8 armed = ZeroArmed;
			if (ZeroStates[index].compare_exchange_strong(armed, ZeroQueued, std::memory_order_seq_cst))
			{
				PushZero(index);
			}
		}
	}
	return previous - 1u;
}

uint32 CSlotTable::GetCount (HAsset Slot, ESlotCount Count) const noexcept
{
	return IsLive(Slot) ? CountOf(Slot.Index, Count).load(std::memory_order_acquire) : 0u;
}

void CSlotTable::PushZero (uint32 Index) noexcept
{
	uint32 head = ZeroHead.load(std::memory_order_relaxed);
	do
	{
		QueueNext[Index].store(head, std::memory_order_relaxed);
	}
	while (!ZeroHead.compare_exchange_weak(head, Index, std::memory_order_release, std::memory_order_relaxed));
	ZeroPushes.fetch_add(1u, std::memory_order_relaxed);
}

void CSlotTable::ArmZero (uint32 Index) noexcept
{
	// Settled and Stale only change on the main thread, so a failed exchange means the state was Armed or Queued, which
	// a raise leaves as it is.
	uint8 settled = ZeroSettled;
	if (!ZeroStates[Index].compare_exchange_strong(settled, ZeroArmed, std::memory_order_seq_cst)
		&& settled == ZeroStale)
	{
		ZeroStates[Index].store(ZeroQueued, std::memory_order_seq_cst);   // the entry in the queue is this occupant's now
	}
}

void CSlotTable::SettleZero (uint32 Index) noexcept
{
	uint8 state = ZeroStates[Index].load(std::memory_order_seq_cst);
	for (;;)
	{
		const uint8 settled = state == ZeroQueued || state == ZeroStale ? ZeroStale : ZeroSettled;
		// Fails only when a releaser moved Armed to Queued meanwhile (and pushed): then the entry becomes Stale.
		if (state == settled || ZeroStates[Index].compare_exchange_weak(state, settled, std::memory_order_seq_cst))
		{
			return;
		}
	}
}

bool CSlotTable::AreCountsZero (uint32 Index) const noexcept
{
	return Counts[0][Index].load(std::memory_order_seq_cst) == 0u
		&& Counts[1][Index].load(std::memory_order_seq_cst) == 0u
		&& Counts[2][Index].load(std::memory_order_seq_cst) == 0u;
}

void CSlotTable::SetZeroReleaseHookForTest (FZeroReleaseHook Hook, void* Context) noexcept
{
	Impl->ZeroReleaseContext.store(Context, std::memory_order_relaxed);
	Impl->ZeroReleaseHook.store(Hook, std::memory_order_release);
}

uint32 CSlotTable::DrainZeroQueue (TFunctionRef<void(HAsset)> Visit)
{
	frt_assert(IsMainThread());
	uint32 visited = 0u;
	// Taken out of the table while Visit runs, so a Visit that drains again gets a scratch vector of its own.
	std::vector<uint32> batch = std::move(Impl->DrainScratch);
	for (;;)
	{
		uint32 node = ZeroHead.exchange(ZeroQueueEmpty, std::memory_order_acquire);
		if (node == ZeroQueueEmpty)
		{
			break;
		}
		batch.clear();
		while (node != ZeroQueueEmpty)
		{
			batch.push_back(node);
			node = QueueNext[node].load(std::memory_order_relaxed);
		}
		// Index order, so what the main thread does with them does not depend on which thread released last.
		std::sort(batch.begin(), batch.end());
		for (const uint32 index : batch)
		{
			// Each index is in the batch once, Queued or Stale; only this thread moves it out of either.
			const uint8 state = ZeroStates[index].load(std::memory_order_seq_cst);
			if (state != ZeroQueued)
			{
				if (state == ZeroStale)
				{
					ZeroStates[index].store(ZeroSettled, std::memory_order_seq_cst);   // an earlier occupant's entry
				}
				continue;   // anything else: a push that raced a ShutDown, not this table's entry any more
			}
			const bool bAllocated = IsStarted() && index < HighWater.load() && (Flags[index] & FlagAllocated) != 0u;
			frt_assert(bAllocated);   // FreeSlot turns Queued into Stale
			if (bAllocated && AreCountsZero(index))
			{
				// The zero it was pushed for, still holding: reported once, and a releaser still on its way to push the
				// same zero finds Settled.
				ZeroStates[index].store(ZeroSettled, std::memory_order_seq_cst);
				++visited;
				Visit(HAsset { index, Generations[index].load(std::memory_order_relaxed) });
				continue;
			}
			// Raised again since the push. Armed before the re-check: a releaser that drops the last count after this
			// pushes again, and one that dropped it before (seeing Queued, so not pushing) is seen by the loads below.
			ZeroStates[index].store(bAllocated ? ZeroArmed : ZeroSettled, std::memory_order_seq_cst);
			if (bAllocated && AreCountsZero(index))
			{
				uint8 armed = ZeroArmed;
				if (ZeroStates[index].compare_exchange_strong(armed, ZeroSettled, std::memory_order_seq_cst))
				{
					++visited;
					Visit(HAsset { index, Generations[index].load(std::memory_order_relaxed) });
				}
				// Otherwise a releaser pushed it again; that entry is in the next batch.
			}
		}
	}
	batch.clear();
	Impl->DrainScratch = std::move(batch);
	return visited;
}


// ---- Hot columns ----

void CSlotTable::SetState (HAsset Slot, EAssetState State) noexcept
{
	frt_assert(IsMainThread() && IsLive(Slot));
	if (IsLive(Slot))
	{
		// Another state stores the state alone, which clears the dependency-gone bit (M9b decision 13); the same one keeps the
		// byte. The main thread is the column's only writer.
		const uint8 current = States[Slot.Index].load(std::memory_order_relaxed);
		const uint8 next = (current & StateMask) == static_cast<uint8>(State) ? current : static_cast<uint8>(State);
		States[Slot.Index].store(next, std::memory_order_release);
	}
}

void CSlotTable::SetDependencyGone (HAsset Slot, bool bGone) noexcept
{
	frt_assert(IsMainThread());
	if (!IsLive(Slot))
	{
		return;   // a stale handle: the slot's next occupant starts clear
	}
	const uint8 current = States[Slot.Index].load(std::memory_order_relaxed);
	States[Slot.Index].store(
		static_cast<uint8>(bGone ? current | StateDependencyGone : current & StateMask), std::memory_order_release);
}

void CSlotTable::SetPayload (HAsset Slot, const void* Payload) noexcept
{
	frt_assert(IsMainThread() && IsLive(Slot));
	if (IsLive(Slot))
	{
		Payloads[Slot.Index].store(Payload, std::memory_order_release);
	}
}

uint32 CSlotTable::BumpContentVersion (HAsset Slot) noexcept
{
	frt_assert(IsMainThread() && IsLive(Slot));
	return IsLive(Slot) ? ContentVersions[Slot.Index].fetch_add(1u, std::memory_order_relaxed) + 1u : 0u;
}

uint32 CSlotTable::GetLoadEpoch (HAsset Slot) const noexcept
{
	return IsLive(Slot) ? LoadEpochs[Slot.Index] : 0u;
}

uint32 CSlotTable::BumpLoadEpoch (HAsset Slot) noexcept
{
	frt_assert(IsMainThread() && IsLive(Slot));
	if (!IsLive(Slot))
	{
		return 0u;
	}
	LoadEpochs[Slot.Index] = NextGeneration(LoadEpochs[Slot.Index]);
	return LoadEpochs[Slot.Index];
}

EAssetTypeIndex CSlotTable::GetAssetType (HAsset Slot) const noexcept
{
	return IsLive(Slot) ? AssetTypes[Slot.Index] : EAssetTypeIndex::Invalid;
}

reflect::TypeId CSlotTable::GetType (HAsset Slot) const noexcept
{
	return IsLive(Slot) ? Types[Slot.Index] : reflect::InvalidTypeId;
}


// ---- Cold columns ----

SAssetId CSlotTable::GetAssetId (HAsset Slot) const noexcept
{
	return IsLive(Slot) ? Impl->Cold[Slot.Index].Id : SAssetId {};
}

reflect::TypeId CSlotTable::GetRowType (HAsset Slot) const noexcept
{
	return IsLive(Slot) ? Impl->Cold[Slot.Index].RowType : reflect::InvalidTypeId;
}

std::span<const reflect::TypeId> CSlotTable::GetCodeTypeClosure (HAsset Slot) const noexcept
{
	return IsLive(Slot) ? Impl->Closures.Get(Impl->Cold[Slot.Index].Closure) : std::span<const reflect::TypeId>();
}

void CSlotTable::SetCodeTypeClosure (HAsset Slot, std::span<const reflect::TypeId> Closure)
{
	frt_assert(IsMainThread() && IsLive(Slot));
	if (IsLive(Slot))
	{
		SSlotCold& cold = Impl->Cold[Slot.Index];
		cold.Closure = Impl->Closures.Set(cold.Closure, Closure);
	}
}

FStringView CSlotTable::GetDebugName (HAsset Slot) const noexcept
{
	return IsLive(Slot) ? Impl->Strings.GetOwned(Impl->Cold[Slot.Index].DebugName) : FStringView();
}

void CSlotTable::SetDebugName (HAsset Slot, FStringView Name)
{
	frt_assert(IsMainThread() && IsLive(Slot));
#if FRT_WITH_DEV_TOOLS
	if (IsLive(Slot))
	{
		SSlotCold& cold = Impl->Cold[Slot.Index];
		Impl->Strings.Release(cold.DebugName);
		cold.DebugName = Impl->Strings.Add(Name);
	}
#else
	(void)Slot;
	(void)Name;
#endif
}

FStringView CSlotTable::GetErrorText (HAsset Slot) const noexcept
{
	return IsLive(Slot) ? Impl->Strings.GetOwned(Impl->Cold[Slot.Index].ErrorText) : FStringView();
}

void CSlotTable::SetErrorText (HAsset Slot, FStringView Text)
{
	frt_assert(IsMainThread() && IsLive(Slot));
	if (IsLive(Slot))
	{
		SSlotCold& cold = Impl->Cold[Slot.Index];
		Impl->Strings.Release(cold.ErrorText);
		cold.ErrorText = Impl->Strings.Add(Text);
	}
}

SSlotRequester CSlotTable::GetFirstRequester (HAsset Slot) const noexcept
{
	if (!IsLive(Slot))
	{
		return {};
	}
	const SSlotCold& cold = Impl->Cold[Slot.Index];
	return SSlotRequester { Impl->Strings.GetInterned(cold.RequesterFile), cold.RequesterLine };
}

bool CSlotTable::SetFirstRequester (HAsset Slot, FStringView File, uint32 Line)
{
	frt_assert(IsMainThread() && IsLive(Slot));
	if (!IsLive(Slot) || File.IsEmpty() || Impl->Cold[Slot.Index].RequesterFile != 0u)
	{
		return false;
	}
	SSlotCold& cold = Impl->Cold[Slot.Index];
	cold.RequesterFile = Impl->Strings.Intern(File);
	cold.RequesterLine = Line;
	return true;
}

bool CSlotTable::SetFirstRequester (HAsset Slot, const std::source_location& Where)
{
	const char* const file = Where.file_name();
	return file != nullptr
		&& SetFirstRequester(Slot, FStringView(file, std::char_traits<char>::length(file)), Where.line());
}

uint64 CSlotTable::GetLastUsedFrame (HAsset Slot) const noexcept
{
	return IsLive(Slot) ? Impl->Cold[Slot.Index].LastUsedFrame : 0u;
}

void CSlotTable::SetLastUsedFrame (HAsset Slot, uint64 Frame) noexcept
{
	frt_assert(IsMainThread() && IsLive(Slot));
	if (IsLive(Slot))
	{
		Impl->Cold[Slot.Index].LastUsedFrame = Frame;
	}
}

uint64 CSlotTable::GetResidentBytes (HAsset Slot, uint32 Pool) const noexcept
{
	return IsLive(Slot) && Pool < SlotPoolCount ? Impl->Cold[Slot.Index].ResidentBytes[Pool] : 0u;
}

void CSlotTable::SetResidentBytes (HAsset Slot, uint32 Pool, uint64 Bytes) noexcept
{
	frt_assert(IsMainThread() && IsLive(Slot) && Pool < SlotPoolCount);
	if (IsLive(Slot) && Pool < SlotPoolCount)
	{
		Impl->Cold[Slot.Index].ResidentBytes[Pool] = Bytes;
	}
}

std::span<const HAsset> CSlotTable::GetImports (HAsset Slot) const noexcept
{
	return IsLive(Slot) ? Impl->Imports.Get(Impl->Cold[Slot.Index].Imports) : std::span<const HAsset>();
}

void CSlotTable::SetImports (HAsset Slot, std::span<const HAsset> Imports)
{
	frt_assert(IsMainThread() && IsLive(Slot));
	if (IsLive(Slot))
	{
		SSlotCold& cold = Impl->Cold[Slot.Index];
		cold.Imports = Impl->Imports.Set(cold.Imports, Imports);
	}
}

std::span<const uint32> CSlotTable::GetSets (HAsset Slot) const noexcept
{
	return IsLive(Slot) ? Impl->Sets.Get(Impl->Cold[Slot.Index].Sets) : std::span<const uint32>();
}

bool CSlotTable::AddSet (HAsset Slot, uint32 Set)
{
	frt_assert(IsMainThread() && IsLive(Slot));
	if (!IsLive(Slot))
	{
		return false;
	}
	SSlotCold& cold = Impl->Cold[Slot.Index];
	const std::span<const uint32> sets = Impl->Sets.Get(cold.Sets);
	if (std::find(sets.begin(), sets.end(), Set) != sets.end())
	{
		return false;
	}
	cold.Sets = Impl->Sets.Append(cold.Sets, Set);
	return true;
}

bool CSlotTable::RemoveSet (HAsset Slot, uint32 Set)
{
	frt_assert(IsMainThread() && IsLive(Slot));
	if (!IsLive(Slot) || Impl->Cold[Slot.Index].Sets == 0u)
	{
		return false;
	}
	SSlotCold& cold = Impl->Cold[Slot.Index];
	std::vector<uint32>& sets = Impl->Sets.GetMutable(cold.Sets);
	const auto found = std::find(sets.begin(), sets.end(), Set);
	if (found == sets.end())
	{
		return false;
	}
	sets.erase(found);
	if (sets.empty())
	{
		Impl->Sets.Release(cold.Sets);
		cold.Sets = 0u;
	}
	return true;
}

bool CSlotTable::MarkWrongTypeReported (HAsset Slot) noexcept
{
	frt_assert(IsMainThread());
	if (!IsLive(Slot) || (Flags[Slot.Index] & FlagWrongTypeReported) != 0u)
	{
		return false;
	}
	Flags[Slot.Index] = static_cast<uint8>(Flags[Slot.Index] | FlagWrongTypeReported);
	return true;
}
}
