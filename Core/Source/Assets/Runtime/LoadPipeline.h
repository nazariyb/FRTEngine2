#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <source_location>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRefConst.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/BuildProvider.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Functional/UniqueFunction.h"
#include "Hash/StableHash.h"


/**
 * The streamable manager's insides (piece G6), shared by its translation units and never by game code:
 * Assets/Runtime/StreamableManager.cpp (slots, the load pipeline, Pump and PumpUntil), StreamableHandle.cpp (the request
 * table behind CStreamableHandle, phases, waits over requests), LoadPipeline.cpp (the worker half of a load: decompress,
 * verify, Decode) and Assets/Manager/LoadSet.cpp (CLoadSet over requests).
 *
 * A load, as the slot table (Assets/Runtime/SlotTable.h) sees it, goes through §8.5's states: Queued (a slot whose load
 * was started and not yet issued), Building (the provider ensures its values, dev), Reading (one I/O group: the slot's
 * chunks, Header first), Decoding (a worker task), WaitingDeps (decoded, or failed and waiting for its turn), Finalizing
 * (main thread; Continue keeps it there), then Ready or Failed. Every message about a load - an I/O group, a decode
 * output - carries (slot, generation, LoadEpoch) and the decode task the worker pool's epoch: a result whose tags no longer
 * match its slot is discarded with its blocks (V18). Failures go through the same issue-ordered finalize pass as
 * successes, so deterministic mode publishes them in issue order too.
 *
 * Order (§8.10): every load carries an order key, (request sequence << 24) | post-order index of the closure walk that
 * reached it, lowered to the smallest key of any walk that reaches it while it loads, so a dependency always orders before
 * its owner. Interactive finalize goes by (priority, key); deterministic mode finalizes strictly by key among the loads
 * its frame or its wait may publish, so a capture never depends on completion order.
 *
 * The soft cache (§8.7): a Cached owner holds no refs, so a dependency of it may go meanwhile (its asset changed; G6b: an
 * eviction). Every revival is a closure walk over the owner's dependency ids, which makes such a dependency again; the
 * owner then waits in WaitingDeps with its published payload until the dependency settled (no Finalize, no new
 * ContentVersion), so a Ready owner's hard dependencies are always Ready or Failed.
 *
 * Counts (§8.7): a request holds one public ref per entry it resolved and one load pin per slot of its hard closure,
 * taken when the closure is walked (admission control, G6b, moves that to admission) and dropped when the request
 * completes or goes; an owner holds one private ref per direct hard dependency from the start of its load (so a ref taken
 * on a loading owner keeps its dependencies loading after the request goes) while it loads and while it is Ready, drops
 * them when it fails and releases them while it is Cached. Zero-count slots are handled in the full Pump's step 1: Ready
 * goes Cached, a load nobody wants any more is aborted and its slot freed, Failed stays (silent until its asset changes).
 */
namespace frt::assets
{
class CAssetTypeRegistry;

namespace pipeline
{
// One chunk as the dispatcher handed it over: its stored bytes and how they decode.
struct SReadChunk
{
	SAssetHeapBlock Block;
	uint32 StoredSize = 0u;
	uint32 RawSize = 0u;
	EChunkCodec Codec = EChunkCodec::None;
	hash::SContentHash RawHash;
	bool bFromMemory = false;
};

/**
 * A decode task's input and output (a message between the main thread and a worker: blocks and plain values). Filled on
 * the main thread, run on a worker by RunDecode, read back on the main thread by the task's completion.
 */
struct SDecodeJob
{
	// In.
	const IAssetType* Type = nullptr;
	HAsset Slot;
	uint32 LoadEpoch = 0u;
	SAssetId64 Id;
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
	reflect::TypeId ReflectedType = reflect::InvalidTypeId;
	reflect::TypeId RowType = reflect::InvalidTypeId;
	std::vector<SReadChunk> Chunks;
	CAssetHeap* Heap = nullptr;
	SAssetHeapTag Tag;
	bool bVerifyRawHashes = false;   // Debug and Development (decision 36)
	uint64 TypeEpoch = 0u;           // the worker pool's epoch it was submitted in (§6.7)

	// Main thread: its completion was dropped unrun (its task cancelled, an old epoch) and handed the job back anyway.
	bool bDiscarded = false;

	// Out.
	bool bReadFailure = false;       // a chunk did not decompress or its raw hash did not match: a DDC miss (decision 36)
	FString ReadError;
	EDecodeResult Result = EDecodeResult::Failed;
	SDecodeOutput Output;
};

/**
 * Worker, pure (§8.5 step 3, decision 14): each zstd chunk decompressed into a CAssetHeap block of its raw size (the one
 * decompression site), each chunk's raw hash checked when bVerifyRawHashes (a memory chunk has none), then the type's
 * Decode over the raw blocks, Header first. Touches no slot column, TLSF, TArray or catalog.
 */
FRT_CORE_API void RunDecode (SDecodeJob& Job);
}

// A load's place in issue order (§8.10): the sequence of the request whose closure walk reached it first or lowest, then
// (entry index << 32) | the walk's post-order index, compared lexicographically, so dependencies order before owners.
struct SOrderKey
{
	uint64 Request = ~0ull;
	uint64 Local = ~0ull;

	constexpr auto operator<=> (const SOrderKey&) const noexcept = default;
};

// Why a slot failed: what a later request re-checks before it retries (V10).
enum class EFailCause : uint8
{
	None,
	Unknown,     // the catalog did not hold the id (re-resolved at the next request)
	Build,       // the provider failed it (Ensure asked again at the next request: Retry or a source change)
	Load,        // a read, decode or finalize failed: retried only after its asset changed
};

// A request entry: an id, or a path-only FRT_ASSET constant until the catalog resolves it (decision 52).
struct SRequestEntry
{
	SAssetId64 Id;            // as requested; for a path entry, once resolved
	FString Path;             // a path-only constant's mount path; empty for an id entry
	HAsset Slot;              // invalid while unresolved
	bool bResolved = false;
};

// One request (CStreamableHandle names it by index and generation). Generation and Flags are read on any thread (a
// handle's reads of its own completion state); everything else is the main thread's.
struct SRequest
{
	static constexpr uint8 FlagComplete = 1u;
	static constexpr uint8 FlagFailures = 2u;

	std::atomic<uint32> Generation { 0u };   // 0: free
	std::atomic<uint8> Flags { 0u };
	std::atomic<uint32> ProgressPermille { 0u };

	ELoadPriority Priority = ELoadPriority::Normal;
	uint64 Sequence = 0u;
	uint64 IssueFrame = 0u;
	std::vector<SRequestEntry> Entries;
	std::vector<HAsset> Pins;                // the hard closure, one InFlight count each while bPinsHeld
	bool bPinsHeld = false;
	uint32 Unresolved = 0u;
	std::vector<TUniqueFunction<void (CStreamableHandle&)>> Callbacks;
	FString DebugName;                       // "MyGame.cpp:142" (empty in Release)
	FString RequesterFile;                   // the requester's file, copied (never a pointer into its module)
	uint32 RequesterLine = 0u;

	[[nodiscard]] bool IsComplete () const noexcept { return (Flags.load(std::memory_order_acquire) & FlagComplete) != 0u; }
};

// The manager's record of a slot's load, indexed by slot index; valid while Generation equals the slot's.
struct SSlotLoad
{
	uint32 Generation = 0u;
	const IAssetType* Type = nullptr;
	reflect::TypeId RowType = reflect::InvalidTypeId;
	bool bActive = false;                    // listed in SImpl::ActiveLoads
	uint32 ActivePos = ~0u;                  // its place in SImpl::ActiveLoads
	uint32 CachedPos = ~0u;                  // its place in SImpl::CachedSlots
	ELoadPriority Priority = ELoadPriority::Background;
	SOrderKey OrderKey;
	uint64 IssueFrame = 0u;
	uint64 TypeEpoch = 0u;                   // the worker pool's epoch when the load started
	std::vector<HAsset> Deps;                // direct hard dependencies (the closure walk's)
	std::vector<SAssetId64> DepIds;          // their ids, entry for entry: a later walk finds or makes each again by id
	bool bDepsKnown = false;
	bool bPrivateRefsHeld = false;           // one private ref on each live entry of Deps (loading, Ready)
	bool bRevive = false;                    // a Cached owner revived while a dependency it lost loads again: WaitingDeps,
	                                         // its published payload kept, Ready once its dependencies settled (§8.7)
	bool bTransient = false;                 // RegisterTransient's: never read, never in the id map
	std::vector<pipeline::SReadChunk> TransientChunks;   // its source chunks until it publishes or fails: a load that
	                                         // starts again (the pool's epoch moved, a refused submit) decodes them again
	HAsset Instigator;                       // the owner whose walk first reached it (invalid for a requested root)

	uint32 Misses = 0u;                      // DDC misses of this LoadEpoch (decision 36: the second one fails)
	uint64 DecodeGroup = 0u;                 // the decode task's cancel group while it is in flight
	bool bDecodeInFlight = false;
	std::optional<SDecodeOutput> Output;     // decoded, waiting for its dependencies or its next Finalize step
	void* Payload = nullptr;                 // Finalize's InOutPayload across Continue
	uint32 FinalizeSteps = 0u;

	bool bPendingFailure = false;            // fails at its turn in the finalize pass (issue order)
	uint32 FailCode = 0u;
	FString FailText;
	EFailCause FailCause = EFailCause::None;
	EFailCause Failed = EFailCause::None;    // a Failed slot's cause
	bool bChanged = false;                   // its asset changed since it failed or was cached (DrainChanged)

	uint64 TotalBytes = 0u;                  // its chunks' stored bytes, once known (progress)
	bool bBytesKnown = false;

	FString UnknownPath;                     // the Failed slot of a path-only constant the catalog did not hold
};

// A decode task's completion, queued on the main thread for the manager's next pump round.
struct SDecodeDone
{
	std::shared_ptr<pipeline::SDecodeJob> Job;
};

// What a decode task's completion reaches the manager through: the manager clears Impl when it goes, so a completion the
// pool runs or destroys later touches nothing.
struct SManagerLink
{
	CStreamableManager::SImpl* Impl = nullptr;
	std::atomic<uint32> DecodesInFlight { 0u };
};

// A change a wait's registry commit or build reported (decision 52), for a slot that existed then: applied at the next full
// Pump while the slot is still on the load the change found (LoadEpoch).
struct SDeferredChange
{
	SAssetId64 Id;
	HAsset Slot;
	uint32 LoadEpoch = 0u;
};

// A loading phase (§8.11).
struct SLoadingPhase
{
	uint32 Id = 0u;
	FString Name;
	std::vector<std::pair<uint32, uint32>> Requests;   // (index, generation) of the requests issued inside it
};

struct CStreamableManager::SImpl
{
	explicit SImpl (const SStreamableDesc& InDesc);
	~SImpl ();

	SStreamableDesc Desc;
	ICatalog& Catalog;
	CIoDispatcher& Dispatcher;
	IBuildProvider* Provider = nullptr;
	const CAssetTypeRegistry& Types;
	jobs::CWorkerPool& Pool;
	CAssetHeap& Heap;
	CSlotTable& Table;
	uint64 MainThread = 0u;
	std::shared_ptr<SManagerLink> Link;

	bool bDeterministic = false;
	uint32 LatencyFrames = 0u;
	ESyncLoadPolicy SyncPolicy = ESyncLoadPolicy::Count;
	uint64 CurrentFrame = 0u;
	uint64 NextRequestSequence = 1u;

	// ---- Requests (StreamableHandle.cpp) ----
	static constexpr uint32 RequestChunkSize = 1024u;
	static constexpr uint32 RequestChunkCount = 1024u;
	std::array<std::unique_ptr<SRequest[]>, RequestChunkCount> RequestChunks;
	uint32 RequestHighWater = 0u;
	std::vector<uint32> FreeRequests;
	uint32 OpenRequests = 0u;
	std::vector<SLoadingPhase> Phases;
	uint32 NextPhaseId = 1u;
	bool bInCallbacks = false;

	[[nodiscard]] SRequest* GetRequest (uint32 Index) const noexcept;
	[[nodiscard]] SRequest* FindRequest (uint32 Index, uint32 Generation) const noexcept;
	[[nodiscard]] SRequest* FindRequest (const CStreamableHandle& Handle) const noexcept;
	// A handle's (index, generation).
	[[nodiscard]] static std::pair<uint32, uint32> KeyOf (const CStreamableHandle& Handle) noexcept;
	CStreamableHandle MakeRequest (std::span<const SRequestEntry> Entries, ELoadPriority Priority, FStringView File, uint32 Line);
	void ReleaseRequest (SRequest& Request, uint32 Index, bool bCancel);
	void ResolveEntries (SRequest& Request);
	uint32 ResolvePendingRequests ();
	uint32 UpdateRequests ();
	void DropPins (SRequest& Request);
	void SetRequestPriority (SRequest& Request, ELoadPriority Priority);
	// Escalates the requests to High (decision 20), then one PumpUntil until each is complete.
	bool WaitForRequests (std::span<const std::pair<uint32, uint32>> Requests, double TimeoutSeconds);
	void GetRequestBytes (const SRequest& Request, uint64& OutDone, uint64& OutTotal) const;
	void RunCallbacks ();
	bool EndPhase (uint32 Phase, double TimeoutSeconds);

	// ---- Slots and the pipeline (StreamableManager.cpp) ----
	std::vector<SSlotLoad> Loads;
	std::vector<uint32> ActiveLoads;
	std::vector<uint32> CachedSlots;
	std::vector<SDecodeDone> DecodeDone;
	std::vector<SStreamableChange> Pending;
	std::vector<SStreamableChange> Published;
	std::vector<SDeferredChange> WaitChanges;
	std::vector<IResidencyPool*> Pools;
	TUniqueFunction<void ()> DirtyDocumentsHook;
	std::unordered_set<FString> SyncLoadLocations;   // "file:line" logged once
	// The Failed slot of each path-only constant unknown after the scan (it has no id to map it by): asked again, the same
	// slot, silent; forgotten (and freed once unheld) when the path resolves.
	std::unordered_map<FString, HAsset> UnknownPaths;
	uint32 NoWaitDepth = 0u;                          // inside Finalize, Unload, a pool tick or a registry tick
	uint32 FullPumpDepth = 0u;
	uint64 WaitBlocks = 0u;                           // PumpUntil rounds that slept on the pool's event
	HAsset Finalizing;                                // the slot whose Finalize runs (ResolveId, FindSlot)

	// The current wait's scope for the finalize pass: interactive, only the closures of WaitTargets when it is not empty;
	// deterministic, only loads keyed up to WaitMaxKey (none in step 4's wait, every one in a wait over a bare predicate).
	std::vector<std::pair<uint32, uint32>> WaitTargets;
	SOrderKey WaitMaxKey;

	SStreamingStats Totals;   // the *Total counters, and the rest computed in GetStats

	[[nodiscard]] bool IsMainThread () const noexcept;
	[[nodiscard]] SSlotLoad* LoadOf (HAsset Slot) noexcept;
	[[nodiscard]] const SSlotLoad* LoadOf (HAsset Slot) const noexcept;
	SSlotLoad& NewLoadRecord (HAsset Slot, const IAssetType* Type, reflect::TypeId RowType);
	[[nodiscard]] const IAssetType* GetRuntime (EAssetTypeIndex AssetType) const noexcept;
	[[nodiscard]] FString DebugNameOf (SAssetId64 Id) const;
	[[nodiscard]] FString InstigatorChain (HAsset Slot) const;

	// The closure walk of one resolved entry: pins every slot of Id's hard closure for Request, creates the slots it lacks
	// and starts the loads that must run (appended to Started); returns the root's slot.
	HAsset WalkClosure (SRequest& Request, uint32 EntryIndex, SAssetId64 Id, std::vector<HAsset>& Started);
	HAsset CreateSlot (SAssetId64 Id, const SCatalogEntry& Entry);
	// The Failed slot of an id the catalog does not hold once its scan is complete (the one already made, or a new one
	// whose failure is published in issue order), pinned for Request.
	HAsset CreateUnknownSlot (SAssetId64 Id, FStringView Path, SRequest& Request, std::vector<HAsset>& Started);
	// The path resolves now: its unknown slot is forgotten, and freed when nothing holds it (else at its zero refs).
	void ForgetUnknownPath (const FString& Path);
	void StartLoad (HAsset Slot, ELoadPriority Priority);
	void PendFailure (HAsset Slot, SSlotLoad& Load, uint32 Code, FString Text, EFailCause Cause);
	// A Cached slot Ready again (§8.7): its private refs taken again, Ready at once when its dependencies are settled, else
	// WaitingDeps (bRevive) until they are. A closure walk calls it after it made again any dependency that went.
	void ReviveIfCached (HAsset Slot);
	void CompleteRevive (HAsset Slot, SSlotLoad& Load);
	// A Cached slot a ref outside a request holds (TryGet, a copied TAssetPtr): revived through a closure walk of its own.
	void ReviveHeldCached (HAsset Slot);
	bool NeedsRetry (HAsset Slot, SSlotLoad& Load);
	void RaiseSlotPriority (HAsset Slot, ELoadPriority Priority);

	// Queued and Building loads one step on (Ensure, then one I/O group each, batched per priority): Only's slots, or every
	// active load when Only is empty.
	uint32 AdvanceLoads (std::span<const HAsset> Only = {});
	uint32 DrainIo ();
	void OnGroup (SIoGroupResult& Result);
	void OnReadFailure (HAsset Slot, SSlotLoad& Load, FStringView Error);
	void SubmitDecode (HAsset Slot, SSlotLoad& Load, std::vector<pipeline::SReadChunk> Chunks);
	uint32 ProcessDecodeResults ();
	/**
	 * A decode output nobody will finalize: its blocks freed and its worker-built payload (SDecodeOutput::WorkerPayload,
	 * bWorkerConstructible) destroyed first with its type's Unload, as H6's types expect - unless it is of an older epoch
	 * than the pool's, which only engine code may free (§6.7 step 3: its blocks, no type code). DiscardLoadOutput does it
	 * for a load's held output (one a Finalize adopted is the load's Payload, not discarded twice); DiscardDecodeDone for
	 * the jobs queued and not yet handled.
	 */
	void DiscardOutput (HAsset Slot, const IAssetType* Type, SDecodeOutput& Output, uint64 TypeEpoch, SAssetId64 Id, EAssetTypeIndex AssetType,
		reflect::TypeId ReflectedType);
	void DiscardLoadOutput (HAsset Slot, SSlotLoad& Load);
	void DiscardDecodeJob (pipeline::SDecodeJob& Job);
	void DiscardDecodeDone ();
	uint32 FinalizePass (EPumpScope Scope, double BudgetMs);
	bool FinalizeOne (HAsset Slot, SSlotLoad& Load, double DeadlineSeconds);
	void Publish (HAsset Slot, SSlotLoad& Load);
	void FailSlot (HAsset Slot, SSlotLoad& Load);
	[[nodiscard]] bool AreDepsSettled (const SSlotLoad& Load) const noexcept;
	// The owner's private refs on its live direct hard dependencies (bPrivateRefsHeld), taken or dropped once.
	void TakeDepRefs (SSlotLoad& Load);
	void DropDepRefs (SSlotLoad& Load);
	void RemoveActive (uint32 Index);
	void AbortLoad (HAsset Slot, SSlotLoad& Load);
	void FreeSlotNow (HAsset Slot);
	void OnZero (HAsset Slot);
	void ReviveCachedWithRefs ();
	void DrainChangedFeeds ();
	void OnAssetChanged (SAssetId64 Id);
	// A wait's commits: the change feeds drained right after the wait's ticks, before that round resolves or loads anything,
	// kept only for slots that existed (DeferWaitChanges), applied by the next full Pump (ApplyWaitChanges, step 2).
	void DeferWaitChanges ();
	void ApplyWaitChanges ();

	uint32 WaitRound (EPumpScope Scope);
	[[nodiscard]] bool CanProgress () const;
	bool PumpUntil (TFunctionRef<bool ()> Done, double TimeoutSeconds, EPumpScope Scope);
	void Pump (const SPumpParams& Params);
	void DeterministicWait ();
	[[nodiscard]] bool IsIdle () const;
	void AccountSyncLoad (const std::source_location& Where);

	[[nodiscard]] static SImpl* GetCurrent () noexcept;
};

namespace detail
{
// The process's current streamable manager (the last one constructed and not yet destroyed), or null: what
// CStreamableHandle, SLoadingPhaseScope and CLoadSet reach through their out-of-line members.
[[nodiscard]] CStreamableManager* GetCurrentStreamableManager () noexcept;
}
}
