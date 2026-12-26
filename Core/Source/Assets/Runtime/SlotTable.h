#pragma once

#include <atomic>
#include <memory>
#include <source_location>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/SlotApi.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Reflect/TypeDesc.h"


/**
 * The slot table (AssetManager-Design §8.2, §8.7; M6 decisions 2, 21, 50, 51; piece B6): one record per asset the
 * runtime knows, as a structure of arrays in one virtual range reserved for every slot it can ever hold and committed in
 * 64 KiB steps per column as slots are first used, so slots never move and a reader between two Pumps needs no lock.
 * CStreamableManager (G6) is the loader that fills it; game code reaches it only through the exported functions of
 * Assets/Runtime/SlotApi.h (the out-of-line rule, decision 2), which read the current table (GetCurrent). This header is
 * engine-internal: no game-visible header includes it, so the column layout is never module ABI.
 *
 * Columns. Hot (any thread may read those marked so through a handle it holds): Generation (atomic), LoadEpoch, State
 * (atomic), AssetType, Type, the three counts (atomic), ContentVersion (atomic), Payload (atomic: release on store,
 * acquire on load), Id64 (atomic). Cold (main thread): SAssetId, the table view's row type, CodeTypeClosure (a copy),
 * debug name (dev builds), resolved import handles, load-set membership, last-used frame, resident bytes per pool, error
 * text, and the first requester, copied as (file, line) into a CRT string pool so that it never points into the image of
 * the module that asked. Strings and lists live in CRT pools beside the range; views of them stay valid until the same
 * slot's string or list is set again or the slot is freed.
 *
 * Generations. A slot's generation starts at 1 and is bumped (skipping 0) whenever it is freed, so an HAsset of a freed
 * or reused slot no longer resolves; generations and LoadEpochs are never reset, not even by ShutDown, so a handle or an
 * I/O cancel tag ((LoadEpoch << 32) | Slot) of an earlier occupant or session never matches a later one.
 *
 * The three counts (§8.7): Public (TAssetPtr, CStreamableHandle, CLoadSet), Private (hard references of resident owners)
 * and InFlight (load pins). Raising a count from zero happens only on the main thread (asserted); an increment from one
 * or more and every decrement are legal on any thread holding that count. A decrement to zero never frees anything: when
 * the decremented count and the other two are all zero the slot is pushed to the MPSC zero queue, and the main thread's
 * DrainZeroQueue reports it. Each decrement and the loads of the other two counts are seq_cst, and the push is guarded by
 * the slot's atomic zero state (the brief's Queued flag, with two more values):
 *	Settled  - nothing to report: no count was raised from zero since the slot was created, freed or reported;
 *	Armed    - a count was raised from zero (main thread), so the next drop of all three to zero pushes;
 *	Queued   - in the queue once, for a drop to zero not yet reported;
 *	Stale    - in the queue for an earlier occupant (freed while queued), nothing to report for this one.
 * A releaser that sees all three at zero pushes only if it moves Armed to Queued (compare-exchange); the drain moves
 * Queued to Settled when it reports, and when it finds the counts raised again it arms the slot before it re-checks
 * them. So two releasers on a weakly ordered CPU cannot both miss the zero, and a releaser that saw the zero but reaches
 * its exchange only after the drain reported it finds Settled and pushes nothing: each drop to zero is pushed once and
 * reported once (if it still holds when the drain looks), and a slot is never reported for a zero it did not drop to.
 *
 * Cooked mode (§8.2): MountCooked creates every record's slot at once with slot index = record index; transient slots
 * come from above that range. Freeing a cooked slot recycles it in place (new generation, Registered, its id still
 * mapped) instead of returning it to the free list.
 *
 * Sessions (decision 50): StartUp makes a table the current one and binds its main thread; ShutDown (CAssetStage::
 * ShutDown, after every slot was unloaded) frees every slot still allocated - those leaked public refs hold - and from
 * then on every exported slot function is a no-op returning null, false, 0 or an invalid handle, so a TAssetPtr a static
 * destroys late does nothing. The process table (Get) and its range live until process exit, as does the Unbound
 * sentinel; StartUp may run again after ShutDown (Core-Test starts many stages in one process).
 *
 * Threads: everything is main-thread only unless its comment says otherwise. The main-thread checks are frt_assert (Debug
 * and Development).
 */
namespace frt::assets
{
// The three counts of a slot (§8.7).
enum class ESlotCount : uint8
{
	Public,
	Private,
	InFlight,
};

inline constexpr uint32 SlotCountKinds = 3u;
// The residency pools a slot's resident bytes are recorded for (CpuData, GpuTextures, GpuGeometry, one more for Audio).
inline constexpr uint32 SlotPoolCount = 4u;


// What a new slot starts with (CreateSlot, MountCooked). Payload is the type's Loading placeholder (decision 23), so it
// is valid before anyone can Get(); null only for a type without one. Id64 is mapped unless bMapId is false (a slot no id
// lookup must find) or it is invalid.
struct SSlotInit
{
	SAssetId64 Id64;
	SAssetId Id;
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
	reflect::TypeId Type = reflect::InvalidTypeId;
	reflect::TypeId RowType = reflect::InvalidTypeId;   // a table's row type (decision 23's placeholder, decision 51)
	const void* Payload = nullptr;
	FStringView DebugName;                              // kept in dev builds only (§8.2)
	std::span<const reflect::TypeId> CodeTypeClosure;   // copied (§6.3.1)
	bool bMapId = true;
};


// A slot's first requester: a copy of the caller's file name in the table's string pool, and the line.
struct SSlotRequester
{
	FStringView File;
	uint32 Line = 0u;

	[[nodiscard]] bool IsSet () const noexcept { return !File.IsEmpty(); }
};


/**
 * The SAssetId64 -> slot index map (§8.2): open addressing with linear probing and tombstones, rehashed (doubled when
 * more than half full, or at the same size to drop tombstones) once live entries and tombstones pass three quarters of
 * the capacity. Not thread-safe: the slot table uses it on the main thread only.
 */
class FRT_CORE_API CSlotIdMap
{
public:
	static constexpr uint32 NotFound = 0xFFFFFFFFu;

	CSlotIdMap () noexcept;
	~CSlotIdMap ();
	CSlotIdMap (const CSlotIdMap&) = delete;
	CSlotIdMap& operator= (const CSlotIdMap&) = delete;

	// Id must be valid and Value not NotFound. False, changing nothing, when Id is already present.
	bool Insert (SAssetId64 Id, uint32 Value);
	// False when Id is not present.
	bool Erase (SAssetId64 Id) noexcept;
	// The value of Id, or NotFound.
	[[nodiscard]] uint32 Find (SAssetId64 Id) const noexcept;
	void Clear () noexcept;

	[[nodiscard]] uint32 GetCount () const noexcept { return Count; }
	[[nodiscard]] uint32 GetCapacity () const noexcept { return Capacity; }
	[[nodiscard]] uint32 GetTombstoneCount () const noexcept { return Tombstones; }
	// Every entry, in table order.
	void ForEach (TFunctionRef<void(SAssetId64, uint32)> Visit) const;

private:
	struct SEntry;
	void Rehash (uint32 NewCapacity);

	SEntry* Entries = nullptr;
	uint32 Capacity = 0u;
	uint32 Count = 0u;
	uint32 Tombstones = 0u;
};


class FRT_CORE_API CSlotTable
{
public:
	// §8.2: room for 4M slots.
	static constexpr uint32 DefaultCapacity = 4u * 1024u * 1024u;
	// Each column commits in steps of this many bytes.
	static constexpr uint64 CommitStepBytes = 64u * 1024u;

	// The process's table, reserved on first use and never destroyed (its range stays until process exit).
	[[nodiscard]] static CSlotTable& Get ();
	// Any thread: the table the exported slot functions read - the last one StartUp ran on, until it is destroyed - or
	// null. A shut-down table stays current (its functions are no-ops) until another one starts.
	[[nodiscard]] static CSlotTable* GetCurrent () noexcept;
	// Any thread: the engine-owned Unbound sentinel (§6.7, §8.9): the payload of a slot whose type's module was released.
	// Static storage, never freed.
	[[nodiscard]] static const void* GetUnboundSentinel () noexcept;

	// Reserves the range for Capacity slots (committing nothing yet). Tests make small tables of their own.
	explicit CSlotTable (uint32 Capacity = DefaultCapacity);
	// Releases the range; stops being current.
	~CSlotTable ();
	CSlotTable (const CSlotTable&) = delete;
	CSlotTable& operator= (const CSlotTable&) = delete;

	// ---- Session ----

	// Makes this table current and binds its main thread (MainThreadId 0: the calling thread). Asserts that no slot is
	// allocated (a fresh table, or one that ShutDown emptied) and that no other current table is started.
	void StartUp (uint64 MainThreadId = 0u);
	/**
	 * Main thread, once per StartUp (a second call does nothing): frees every slot still allocated (bumping its
	 * generation; slots leaked public refs hold included), empties the id map, the free list, the zero queue and the
	 * cold pools, and turns every exported slot function into a no-op. Payloads are not touched: CAssetStage unloads
	 * every slot first. Returns how many slots still held a count (Public, Private or InFlight): the references that
	 * leaked. A slot merely still allocated with every count 0 - every cooked slot, which unloading recycles in place,
	 * or a cached one - is freed but not counted.
	 */
	uint32 ShutDown ();
	// Any thread: between StartUp and ShutDown.
	[[nodiscard]] bool IsStarted () const noexcept { return Phase.load(std::memory_order_acquire) == EPhase::Started; }

	[[nodiscard]] bool IsShutDown () const noexcept
	{
		return Phase.load(std::memory_order_acquire) == EPhase::ShutDown;
	}

	// Any thread: whether the caller is the bound main thread (true when none is bound).
	[[nodiscard]] bool IsMainThread () const noexcept;
	[[nodiscard]] uint64 GetMainThreadId () const noexcept { return MainThread.load(std::memory_order_relaxed); }

	// ---- Slots ----

	// A new slot in state Registered with every count 0: the most recently freed index, else the next unused one.
	// Invalid when the table is full, not started, a column cannot commit, or Init's id is already mapped (asserted).
	HAsset CreateSlot (const SSlotInit& Init);
	/**
	 * Cooked mode (§8.2): right after StartUp, creates Count slots whose index is their record index, Describe filling
	 * each one's SSlotInit (every id mapped and distinct). Later CreateSlot calls take indices from Count on. False,
	 * creating nothing, when a slot already exists, Count exceeds the capacity or a column cannot commit.
	 */
	bool MountCooked (uint32 Count, TFunctionRef<void(uint32 Index, SSlotInit& Out)> Describe);
	/**
	 * Every count must be 0 (asserted). Bumps the generation and resets State (Registered), ContentVersion (0), the error
	 * text, first requester, imports, sets, last-used frame and resident bytes. A slot from CreateSlot also loses its id
	 * mapping, payload and cold data and goes back to the free list; a cooked slot keeps its index, id mapping, types,
	 * debug name, closure and payload (set the placeholder first) and stays allocated under its new generation.
	 */
	void FreeSlot (HAsset Slot);

	// Any thread: Slot names an allocated slot with its current generation.
	[[nodiscard]] bool IsLive (HAsset Slot) const noexcept
	{
		return Slot.Generation != 0u && Slot.Index < HighWater.load(std::memory_order_acquire)
			&& Generations[Slot.Index].load(std::memory_order_acquire) == Slot.Generation;
	}

	// The current handle of the allocated slot at Index (a cooked slot's record index), else an invalid handle.
	[[nodiscard]] HAsset GetHandle (uint32 Index) const noexcept;
	// The slot Id64 maps to (any state), else an invalid handle. Main thread: the map is main-thread only (decision 21).
	[[nodiscard]] HAsset Find (SAssetId64 Id) const noexcept;
	// Every allocated slot, by index.
	void ForEachLive (TFunctionRef<void(HAsset)> Visit) const;

	[[nodiscard]] uint32 GetCapacity () const noexcept { return Capacity; }
	[[nodiscard]] uint32 GetLiveCount () const noexcept;
	[[nodiscard]] uint32 GetCookedCount () const noexcept;
	// Any thread: one past the highest index ever handed out this session.
	[[nodiscard]] uint32 GetHighWater () const noexcept { return HighWater.load(std::memory_order_acquire); }
	// The slots every column has committed, and the bytes committed over all columns (each a multiple of
	// CommitStepBytes).
	[[nodiscard]] uint32 GetCommittedSlots () const noexcept;
	[[nodiscard]] uint64 GetCommittedBytes () const noexcept;
	[[nodiscard]] uint64 GetReservedBytes () const noexcept;

	// ---- The three counts ----

	// One more of Count; returns the new value (0 for a stale handle, which changes nothing). From zero: main thread
	// (asserted); from one or more: any thread holding one.
	uint32 AddRef (HAsset Slot, ESlotCount Count) noexcept;
	// One less, on any thread holding one; returns the new value (0 for a stale handle). At zero, pushes the slot to the
	// zero queue when the other two counts are zero too and the slot is armed (see the header comment). Releasing a count
	// that is 0 asserts and changes nothing.
	uint32 ReleaseRef (HAsset Slot, ESlotCount Count) noexcept;
	// Any thread: the value now (it may change at once on another thread).
	[[nodiscard]] uint32 GetCount (HAsset Slot, ESlotCount Count) const noexcept;
	/**
	 * Pops every queued slot (in index order per batch, until the queue stays empty) and re-checks it: Visit runs once for
	 * each drop of a slot's three counts to zero that still holds when the drain looks (the slot allocated, all three
	 * counts 0) - never twice for one drop, and never for a slot whose counts were not raised from zero since it was
	 * created or last reported (an entry its index's earlier occupant left reports nothing). A slot raised again since its
	 * push is not reported; its next drop is. Visit may free, create and reference slots and release counts (whatever
	 * that pushes is drained in the same call); a slot Visit leaves allocated at zero is not reported again until a count
	 * is raised from zero and drops back. Returns how many Visit calls ran.
	 */
	uint32 DrainZeroQueue (TFunctionRef<void(HAsset)> Visit);
	// Any thread: pushes to the zero queue since construction (the exactly-once check of the tests).
	[[nodiscard]] uint64 GetZeroQueuePushCount () const noexcept { return ZeroPushes.load(std::memory_order_relaxed); }
	/**
	 * Core-Test only: ReleaseRef calls Hook(Context, Slot) on the releasing thread after it has seen all three counts at
	 * zero and before it tries to push the slot (null: none), so a test can hold a releaser in the window where the drain
	 * may report that zero first. Set it while no ReleaseRef of this table runs.
	 */
	using FZeroReleaseHook = void (*)(void* Context, HAsset Slot);
	void SetZeroReleaseHookForTest (FZeroReleaseHook Hook, void* Context) noexcept;

	// ---- Hot columns (getters: any thread through a live handle; defaults for a stale one) ----

	[[nodiscard]] EAssetState GetState (HAsset Slot) const noexcept
	{
		return IsLive(Slot)
			? static_cast<EAssetState>(States[Slot.Index].load(std::memory_order_acquire) & StateMask)
			: EAssetState::Registered;
	}

	// A state other than the slot's clears its dependency-gone bit (the same state keeps it).
	void SetState (HAsset Slot, EAssetState State) noexcept;
	/**
	 * G4-2's marker (M9b decision 13): one bit per slot, false for a new occupant, set when a slot the Cached owner's payload
	 * names (its load's NamedSlots) was freed, so the slot functions answer the owner not resident and not Ready until it is
	 * revived. Any state change and FreeSlot clear it. Set: main thread (asserted); a stale handle is a no-op. Has: any
	 * thread through a live handle (it shares the State column's atomic byte); false for a stale one. A reader that needs
	 * the state too reads both through GetState (Slot, bOutDependencyGone), from one load.
	 */
	void SetDependencyGone (HAsset Slot, bool bGone) noexcept;

	[[nodiscard]] bool HasDependencyGone (HAsset Slot) const noexcept
	{
		return IsLive(Slot) && (States[Slot.Index].load(std::memory_order_acquire) & StateDependencyGone) != 0u;
	}

	/**
	 * The state and the dependency-gone bit from one load of the State column's byte (Registered and false for a stale
	 * handle), for a reader off the main thread that answers by both (SlotApi's IsReady, M9b decision 13): GetState and
	 * HasDependencyGone are two loads, and a revival between them (a new state, which clears the bit) would pair the
	 * owner's loaded state with a clear bit, an answer that held at no moment.
	 */
	[[nodiscard]] EAssetState GetState (HAsset Slot, bool& bOutDependencyGone) const noexcept
	{
		const uint8 state = IsLive(Slot)
			? States[Slot.Index].load(std::memory_order_acquire)
			: static_cast<uint8>(EAssetState::Registered);
		bOutDependencyGone = (state & StateDependencyGone) != 0u;
		return static_cast<EAssetState>(state & StateMask);
	}

	[[nodiscard]] const void* GetPayload (HAsset Slot) const noexcept
	{
		return IsLive(Slot) ? Payloads[Slot.Index].load(std::memory_order_acquire) : nullptr;
	}

	// Release store: a thread that reads the new pointer through GetPayload sees what was written before it.
	void SetPayload (HAsset Slot, const void* Payload) noexcept;

	[[nodiscard]] uint32 GetContentVersion (HAsset Slot) const noexcept
	{
		return IsLive(Slot) ? ContentVersions[Slot.Index].load(std::memory_order_relaxed) : 0u;
	}

	// ++ on every publish and reload (§8.2); returns the new value.
	uint32 BumpContentVersion (HAsset Slot) noexcept;

	[[nodiscard]] SAssetId64 GetId64 (HAsset Slot) const noexcept
	{
		return IsLive(Slot) ? SAssetId64 { Ids[Slot.Index].load(std::memory_order_relaxed) } : SAssetId64 {};
	}

	// Main thread.
	[[nodiscard]] uint32 GetLoadEpoch (HAsset Slot) const noexcept;
	// Main thread: bumped at every new load of the slot (skipping 0; never reset); returns the new epoch.
	uint32 BumpLoadEpoch (HAsset Slot) noexcept;
	[[nodiscard]] EAssetTypeIndex GetAssetType (HAsset Slot) const noexcept;
	[[nodiscard]] reflect::TypeId GetType (HAsset Slot) const noexcept;

	// ---- Cold columns ----

	[[nodiscard]] SAssetId GetAssetId (HAsset Slot) const noexcept;
	[[nodiscard]] reflect::TypeId GetRowType (HAsset Slot) const noexcept;
	[[nodiscard]] std::span<const reflect::TypeId> GetCodeTypeClosure (HAsset Slot) const noexcept;
	void SetCodeTypeClosure (HAsset Slot, std::span<const reflect::TypeId> Closure);
	// Empty in builds without dev tools.
	[[nodiscard]] FStringView GetDebugName (HAsset Slot) const noexcept;
	void SetDebugName (HAsset Slot, FStringView Name);
	[[nodiscard]] FStringView GetErrorText (HAsset Slot) const noexcept;
	void SetErrorText (HAsset Slot, FStringView Text);
	[[nodiscard]] SSlotRequester GetFirstRequester (HAsset Slot) const noexcept;
	// Records (File, Line) unless the slot already has a first requester; File is copied (interned). True when recorded.
	bool SetFirstRequester (HAsset Slot, FStringView File, uint32 Line);
	bool SetFirstRequester (HAsset Slot, const std::source_location& Where);
	[[nodiscard]] uint64 GetLastUsedFrame (HAsset Slot) const noexcept;
	void SetLastUsedFrame (HAsset Slot, uint64 Frame) noexcept;
	[[nodiscard]] uint64 GetResidentBytes (HAsset Slot, uint32 Pool) const noexcept;
	void SetResidentBytes (HAsset Slot, uint32 Pool, uint64 Bytes) noexcept;
	// The resolved import handles (§8.5 step 4), in import-table order.
	[[nodiscard]] std::span<const HAsset> GetImports (HAsset Slot) const noexcept;
	void SetImports (HAsset Slot, std::span<const HAsset> Imports);
	// The load sets that hold the slot (their tags), in insertion order, each once.
	[[nodiscard]] std::span<const uint32> GetSets (HAsset Slot) const noexcept;
	// False when Set was already listed (AddSet) or not listed (RemoveSet).
	bool AddSet (HAsset Slot, uint32 Set);
	bool RemoveSet (HAsset Slot, uint32 Set);
	// Decision 51's LOAD001 line is logged once per slot occupant: true the first time it is asked for this occupant.
	bool MarkWrongTypeReported (HAsset Slot) noexcept;

	struct SImpl;

private:
	enum class EPhase : uint8
	{
		NotStarted,
		Started,
		ShutDown,
	};

	// The State column's byte: the EAssetState in its low bits, G4-2's dependency-gone bit (M9b decision 13) in its top one,
	// so a store of a new state clears the bit.
	static constexpr uint8 StateMask = 0x7Fu;
	static constexpr uint8 StateDependencyGone = 0x80u;

	bool EnsureCommitted (uint32 SlotCount);
	void InitSlot (uint32 Index, uint32 Generation, const SSlotInit& Init, bool bCooked);
	void PushZero (uint32 Index) noexcept;
	// Main thread: a count of the slot at Index rose from zero (Settled -> Armed, Stale -> Queued).
	void ArmZero (uint32 Index) noexcept;
	// Main thread: the slot at Index gets a new occupant or none (Armed -> Settled, Queued -> Stale).
	void SettleZero (uint32 Index) noexcept;
	[[nodiscard]] bool AreCountsZero (uint32 Index) const noexcept;
	[[nodiscard]] std::atomic<uint32>& CountOf (uint32 Index, ESlotCount Count) const noexcept;

	uint32 Capacity = 0u;
	std::atomic<uint32> HighWater { 0u };
	std::atomic<EPhase> Phase { EPhase::NotStarted };
	std::atomic<uint64> MainThread { 0u };
	std::atomic<uint32> ZeroHead;
	std::atomic<uint64> ZeroPushes { 0u };

	// The hot columns (each at the start of its own run of commit steps inside the range).
	std::atomic<uint32>* Generations = nullptr;
	uint32* LoadEpochs = nullptr;
	std::atomic<uint8>* States = nullptr;
	EAssetTypeIndex* AssetTypes = nullptr;
	reflect::TypeId* Types = nullptr;
	std::atomic<uint32>* Counts[SlotCountKinds] = {};
	std::atomic<uint32>* ContentVersions = nullptr;
	std::atomic<const void*>* Payloads = nullptr;
	std::atomic<uint64>* Ids = nullptr;
	std::atomic<uint8>* ZeroStates = nullptr;
	std::atomic<uint32>* QueueNext = nullptr;
	uint8* Flags = nullptr;

	std::unique_ptr<SImpl> Impl;
};
}
