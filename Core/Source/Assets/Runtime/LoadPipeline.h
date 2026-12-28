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
#include "Assets/PrimaryAssetId.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/BuildProvider.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Functional/UniqueFunction.h"
#include "Hash/StableHash.h"
#include "Platform/ModuleRelease.h"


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
 * The soft cache (§8.7): a Cached owner holds no refs, so a dependency of it may go meanwhile (its asset changed, or an
 * eviction). Every revival is a closure walk over the owner's dependency ids, which makes such a dependency again; the
 * owner then waits in WaitingDeps with its published payload until the dependency settled (no Finalize, no new
 * ContentVersion), so a Ready owner's hard dependencies are always Ready or Failed. Unless its payload names the slot
 * that went (M9a decision 2: its Finalize took it through FindSlot, a handle in the payload): then it loads again in its
 * own slot (Decode, Finalize, Reloaded with ContentVersion + 1), so no payload names a dead generation, and its old payload
 * is unloaded in the next full Pump's step 7 (raw pointers into it stay valid until then, §8.3: RetiredPayloads).
 *
 * Transients (§8.14; M9a decision 34): a slot RegisterTransient makes over chunks in memory - never in the id map, never
 * read, never Cached (freed at zero refs) - whose imports are its hard dependencies by slot, private refs from the start.
 * Pump publishes it like a read load once its imports settled; Now decodes and finalizes it on the calling thread at once,
 * its Finalize answered every import's slot whatever its state.
 *
 * Counts (§8.7): a request holds one public ref per entry it resolved and one load pin per slot of its hard closure,
 * taken when the closure is walked - at admission (decision 20) - and dropped when the request completes or goes; an owner holds one private ref per direct hard dependency from the start of its load (so a ref taken
 * on a loading owner keeps its dependencies loading after the request goes) while it loads and while it is Ready, drops
 * them when it fails and releases them while it is Cached. Zero-count slots are handled in the full Pump's step 1: Ready
 * goes Cached, a load nobody wants any more is aborted and its slot freed, Failed stays (silent until its asset changes).
 *
 * Bundle requests (§10.3, §10.4): a request for primary assets and named bundles of theirs, or for what a query answers,
 * has an SRequestExpansion; a plain request has none and pays one null test for it. Its entries are not known when it is
 * made: they come from the catalog, where a plain request's ids are resolved (ResolveEntries), and only once the initial
 * scan is complete and no module barrier runs, for a bundle read half-way through a scan would be short without a word.
 * Until then the expansion counts as one unresolved entry, so the request is not complete and every wait on it goes on. The
 * order is: expand (the catalog only), ask admission for the whole of it, then walk the closures and load. The entries'
 * places give the loads their keys, so members load and publish in the expansion's order: the primary assets as they were
 * asked for, then breadth first, the members of a bundle by id.
 *
 * What a request asks for can change while it lives: CAssetManager::ChangeBundles changes its bundle names, and the
 * catalog's change feed names a primary asset whose bundles it read (the full Pump's step 2). Both go through
 * RetargetRequest: the expansion is made again and compared with what the request holds. What both have keeps its slot, its
 * ref and its payload; what is new loads under a new place in the issue order; what is not wanted any more leaves - at once
 * when it had not settled, else once everything new has (SRequestExpansion::Leaving), so a swap never shows neither. When
 * admission holds the new part, what leaves goes at once: it may be what keeps the pool over its budget.
 *
 * A primary asset, asked for or found in a bundle, whose slot was made for its id when no asset or one of another type had it
 * cannot load while anybody holds that slot (IsHeldAsAnotherAsset): the expansion lists it, and leaves its bundles out. An
 * admitted request holds the slot itself, so that stands until the asset changes; for one that waits for admission the slot
 * may be let go meanwhile, so it is expanded again then (SRequestExpansion::Refused).
 *
 * Admission (decision 20; M8 decision 49): a Background or Normal request made while the pool of any of its entries (the
 * catalog's asset type -> IAssetType::GetPool(), else CpuData) is over budget is held - its entries unresolved, no closure
 * walked, no pin taken - unless it starts no load (every entry Ready, or loading for a request admitted before); an id with
 * no slot yet gets a reserved one (Queued, its placeholder, the held request's public ref, no load), so two held requests
 * of one asset share its HAsset. Held requests are admitted, in issue order, once their pools are no longer over budget (a
 * Pump's step 2, its step 8 after the evictions, a wait round) or when they are escalated to High (every wait escalates).
 *
 * Eviction (§8.7; M8 decision 49): the manager's, for every registered pool. In Pump step 8, after each pool's TickCpu, it
 * evicts that pool's Cached slots while the pool is over budget, in §8.7's order (EvictCachedOf: load priority, last-used
 * frame, reload cost, id), each a real slot unload, so a slot evicted from a GPU pool loads, decodes and finalizes again
 * when it is asked for again.
 *
 * Reload (decision 37, §9.1): a held Ready slot whose asset changed gets a shadow: a hidden slot (no id mapping) of the
 * same id and types that loads the new data at High, pinning its closure through an internal walk, while the old payload
 * serves; once the shadow finalized, the full Pump's step 7 swaps its payload into the same slot (ContentVersion + 1,
 * Reloaded) and unloads the old one; a failed shadow keeps the old payload and logs once. A changed slot that is still
 * loading, or Failed and held, loads again in place. A slot's type columns are fixed: a Queued load whose catalog record
 * went or names another type fails before anything is built or read (EFailCause::Changed), so no asset is ever decoded by
 * a type it no longer has, and the slot is freed once released and made again by the next request.
 *
 * The reload cutoff (§7.4's early cutoff carried to the slot: §9.1's chaining "stops at every mesh and material whose
 * intermediate bytes did not change"; M9a amendment G4): every slot records what its published payload was made from
 * (SLoadedFrom). Once the provider has the shadow's values (Ensure Ready, no failure behind a last good output), a reload
 * that would make the same payload is dropped before it reads anything: the provider publishes, value for value, the raw
 * bytes the payload was decoded from (hash and size; a value's location may differ), its type swaps payloads
 * (EReloadPolicy::SwapPayload), no module barrier moved the worker pool's epoch since its decode (the type's code is the
 * code that decoded it), its hard closure is the same slots, every id its Finalize resolved resolves to the same id now,
 * and its type's pool says its copy of the slot's payload is current or on its way (IResidencyPool::IsCopyCurrent: after a
 * failed GPU write, or a pending copy superseded and then dropped unpublished, the GPU shows another payload, and the
 * reload is its upload's retry). The shadow goes (no read, decode, Finalize or swap; no ContentVersion + 1, no Reloaded change, nothing admitted to a
 * pool) and the slot is current again (bChanged cleared). A payload whose values are not all file values with a raw hash -
 * a transient build's blocks, a build that wrote no value - always reloads, as does everything over a cooked catalog (no
 * provider: nothing changes there). A type's Finalize therefore builds its payload from its decoded bytes and what its
 * context answers (ResolveId, FindSlot) alone.
 *
 * Waits (decision 53, §8.11): a Wait-scope PumpUntil runs rounds that publish, swap and evict nothing; a Frame-scope one
 * (outside every Pump only) runs full Pumps, so what only a full Pump drains - undelivered changes, queued reloads,
 * finalized shadows - drains there, and PumpUntil(IsIdle, T, Frame) can hold (decision 6's exit wait).
 *
 * The barrier (§6.7 as amended, decisions 23, 24; Unbound.cpp): Gate queues new requests and issues nothing; Discard
 * drains the dispatcher, discards old-epoch results and remembers every load in flight (back to Queued, a new LoadEpoch),
 * dropping reloads in flight; Callbacks destroys the image's pending callbacks and clears the stage's ModuleAssets set;
 * ReleaseImage unloads every payload of an image type with the old code and points every such slot (its payload or its
 * placeholder) at the Unbound sentinel; the resume after the module load re-loads the held Unbound slots whose types are
 * bound again (their closures taken from the module loaded now), frees the unheld ones, leaves the rest Unbound (LOAD001
 * once, with the reason) and re-issues what was remembered. A transient loads again from the registration it keeps, after
 * its imports (Transients.h), when its type's schema is still the one its chunk was written for. No walk starts an
 * Unbound slot unless its types are bound again and its record is unchanged.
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
	bool bReadFailure = false;   // a chunk did not decompress or its raw hash did not match: a DDC miss (decision 36)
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


// Why a slot failed: what a later request re-checks before it retries (V10).
enum class EFailCause : uint8
{
	None,
	Unknown,   // the catalog did not hold the id (re-resolved at the next request)
	Build,     // the provider failed it (Ensure asked again at the next request: Retry or a source change)
	Load,      // a read, decode or finalize failed: retried only after its asset changed
	Changed,   // its asset went or now has another type while it loaded (the slot's type columns are fixed): it stays marked
			   // changed, so it is freed once nothing holds it and the next request makes it again from the catalog
};


// A request entry: an id, or a path-only FRT_ASSET constant until the catalog resolves it (decision 52).
struct SRequestEntry
{
	SAssetId64 Id;            // as requested; for a path entry, once resolved
	FString Path;             // a path-only constant's mount path, or a primary name nothing answers to; empty for an id entry
	HAsset Slot;              // invalid while unresolved (a held request's reserved slot before admission)
	bool bResolved = false;   // with no slot: a place that failed (an id that is not primary, a full slot table)
	bool bRefHeld = false;    // the request holds one public ref on Slot
};


// A primary asset a bundle request asks for: by id, or by name until the catalog resolved it (a later rename of the asset
// does not move the request to another one). Neither: a null id, whose entry fails.
struct SRequestRoot
{
	SAssetId64 Id;
	SPrimaryAssetId Name;
};


// What LoadByQuery's request asks when it resolves: the ids in the query's order; false when the query does not compile (who
// answers says why).
using FRequestQuery = TUniqueFunction<bool(std::vector<SAssetId64>& Out)>;


// One thing a bundle request expands: primary assets and bundles of theirs, or a query.
struct SRequestPart
{
	std::vector<SRequestRoot> Roots;
	std::vector<FString> Bundles;           // as they were given, each once under the portable fold
	std::shared_ptr<FRequestQuery> Query;   // LoadByQuery's; no roots and no bundles then
	uint32 Position = 0u;                   // a combined request's: how many entries of its own come before this part's
};


// Through what an entry came into a bundle request.
struct SEntryOrigin
{
	static constexpr uint32 None = ~0u;
	static constexpr uint32 Dropped = ~1u;

	uint32 Part = None;     // None: a combined request's own entry, copied from a request that was resolved
	uint32 Root = None;     // the primary asset (its place in the part's Roots) it was first reached through; its own for one
	uint32 Bundle = None;   // the bundle (its place in the part's Bundles); None: a primary asset itself, a query's answer;
							// Dropped: one the request asks for no more, until it is expanded again (a change in a barrier)
	bool bAdded = false;    // new when the request came to ask for it, and not settled when it last changed: what the leaving
							// entries wait for
};


/**
 * What a bundle request has beside its entries (see the header comment). Parts is one, except in a combined request, which
 * takes the parts of its sources that were not expanded yet.
 */
struct SRequestExpansion
{
	std::vector<SRequestPart> Parts;
	std::vector<SEntryOrigin> Origins;    // one per entry of the request, in the same order
	std::vector<SRequestEntry> Leaving;   // settled entries of an earlier target, held until every added one settled
	std::vector<uint64> Visited;          // sorted: the assets whose bundles the expansion read, or would have
	std::vector<HAsset> Refused;          // the slots whose primary assets' bundles it did not read (SImpl::IsHeldAsAnotherAsset)
	std::unordered_set<FString> Said;     // what the request logged about its names and members, each once
	uint64 ExpandedAt = 0u;               // SImpl::CatalogChanges when it was expanded
	bool bPending = true;                 // not expanded since it was made, or since its names changed in a barrier
	bool bFixed = false;                  // a query's or a combined request: it neither changes its bundles nor follows the catalog
	bool bWithoutModule = false;          // expanded while the module was gone (SImpl::bModuleGone): a fixed one is expanded once
										  // more when a module is back
	bool bQueryFailed = false;            // a query of it does not compile: a failure of the request
	bool bSourceFailed = false;           // the same of a query that a combined request's source had asked already
};


// What a bundle request's expansion asks for, in order (SImpl::ExpandRequest).
struct SRequestTarget
{
	struct SEntry
	{
		SAssetId64 Id;
		FString Path;
		SEntryOrigin Origin;
		uint32 Keep = SEntryOrigin::None;   // the request's entry at this index stays as it is
		bool bFailed = false;               // a place that fails without a slot
	};


	std::vector<SEntry> Entries;
	std::vector<uint64> Visited;
	std::vector<HAsset> Refused;
	bool bQueryFailed = false;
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
	std::vector<HAsset> Pins;   // the hard closure, one InFlight count each while bPinsHeld
	bool bPinsHeld = false;
	uint32 Unresolved = 0u;
	bool bAwaitsLabels = false;   // an unresolved entry names a sub-asset of a file whose labels are pending
	std::vector<TUniqueFunction<void(CStreamableHandle&)>> Callbacks;
	FString DebugName;       // "MyGame.cpp:142" (empty in Release)
	FString RequesterFile;   // the requester's file, copied (never a pointer into its module)
	uint32 RequesterLine = 0u;
	uintptr_t RequesterAddress = 0u;                // where the requester's file name was (never read): the barrier's Debug check
													// that the Global set holds nothing requested from a released image
	uint32 SetTag = 0u;                             // the load set that holds it (its slots' set membership), 0: none
	bool bAdmitted = false;                         // admission control let it walk its closure (decision 20)
	bool bAdmissionHeld = false;                    // held back: a pool of its entries is over budget and it is Background or Normal
	bool bOverrunLogged = false;                    // admitted over budget at High or Critical, said once
	std::unique_ptr<SRequestExpansion> Expansion;   // a bundle request's; null for a plain one

	[[nodiscard]] bool IsComplete () const noexcept
	{
		return (Flags.load(std::memory_order_acquire) & FlagComplete) != 0u;
	}
};


/**
 * What a load's payload is made from (the reload cutoff, M9a amendment G4; see the header comment): each value it read, in
 * chunk-index order, by its raw bytes' hash and size (CDdcChunkSource's locations); each id its Finalize resolved and what
 * it resolved to (sorted, each once); the worker pool's epoch its decode was submitted in. Collected while the slot loads
 * (OnGroup, ResolveId, Publish), kept while its payload is published, moved to the slot with a shadow's payload at the swap
 * and cleared when a load starts or fails. Recorded only over a provider; bKnown only when the load read at least one value
 * and every value read was a file value with a raw hash.
 */
struct SLoadedFrom
{
	struct SValue
	{
		hash::SContentHash RawHash;
		uint32 RawSize = 0u;

		[[nodiscard]] bool operator== (const SValue&) const = default;
	};


	struct SResolved
	{
		SAssetId Authored;
		SAssetId64 Canonical;

		constexpr auto operator<=> (const SResolved&) const = default;
	};


	std::vector<SValue> Values;
	std::vector<SResolved> Resolved;
	uint64 TypeEpoch = 0u;
	bool bKnown = false;
};


// The manager's record of a slot's load, indexed by slot index; valid while Generation equals the slot's.
struct SSlotLoad
{
	uint32 Generation = 0u;
	const IAssetType* Type = nullptr;
	reflect::TypeId RowType = reflect::InvalidTypeId;
	bool bActive = false;     // listed in SImpl::ActiveLoads
	uint32 ActivePos = ~0u;   // its place in SImpl::ActiveLoads
	uint32 CachedPos = ~0u;   // its place in SImpl::CachedSlots
	ELoadPriority Priority = ELoadPriority::Background;
	SIssueOrder OrderKey;   // its place in issue order (AssetType.h: dependencies before owners)
	uint64 IssueFrame = 0u;
	uint64 TypeEpoch = 0u;            // the worker pool's epoch when the load started
	std::vector<HAsset> Deps;         // direct hard dependencies (the closure walk's)
	std::vector<SAssetId64> DepIds;   // their ids, entry for entry: a later walk finds or makes each again by id
	uint64 ListedDeps = 0u;           // HashDepIds of what the catalog listed then: Deps lacks the edge back of a cycle
	bool bDepsKnown = false;
	bool bPrivateRefsHeld = false;   // one private ref on each live entry of Deps (loading, Ready)
	bool bRevive = false;            // a Cached owner revived while a dependency it lost loads again: WaitingDeps,
									 // its published payload kept, Ready once its dependencies settled (§8.7)
	bool bTransient = false;         // RegisterTransient's: never read, never in the id map
	// A transient's kept registration (M9b decision 19), for the slot's life - dropped when the slot is freed, never at
	// publish or failure: what a later registration of its identity is compared with, byte for byte, before it shares
	// the slot. For a mesh the stream blocks are the payload's own (adopted), so it keeps only its Header block more.
	std::vector<pipeline::SReadChunk> TransientChunks;   // its source chunks, as registered: a load that starts again (the
														 // pool's epoch moved, a refused submit, a module reload) decodes them again
	std::vector<STransientImport> TransientImports;      // its imports as registered, the live ones (its Deps, by slot), in
														 // order: what its Finalize's ResolveId and FindSlot answer first (M9a decision 34)
	std::vector<HAsset> TransientHolders;                // the transients registered importing it, appended at each one's registration:
														 // decision 19's held test walks them (a payload's handles are weak, so their
														 // private refs are the only refs one transient holds on another). A holder freed
														 // stays as a stale handle LoadOf answers null for, until the list is compacted
	uint32 TransientHoldersFreed = 0u;                   // its holders freed since the last compaction, which runs once they are half of
														 // the list: a free costs O(1) amortized however many models share one import
	bool bTransientCollisionLogged = false;              // its identity's collision line was logged (dev builds: once per indexed slot)
	std::vector<HAsset> NamedSlots;                      // the slots its Finalize took through FindSlot (its payload names them: M9a
														 // decision 2's revive rule), cleared when a load starts
	SLoadedFrom From;                                    // what its payload is made from: the reload cutoff's baseline (M9a amendment G4)
	HAsset Instigator;                                   // the owner whose walk first reached it (invalid for a requested root)

	uint32 Misses = 0u;        // DDC misses of this LoadEpoch (decision 36: the second one fails)
	uint64 DecodeGroup = 0u;   // the decode task's cancel group while it is in flight
	bool bDecodeInFlight = false;
	std::optional<SDecodeOutput> Output;   // decoded, waiting for its dependencies or its next Finalize step
	void* Payload = nullptr;               // Finalize's InOutPayload across Continue
	uint32 FinalizeSteps = 0u;

	bool bPendingFailure = false;   // fails at its turn in the finalize pass (issue order)
	uint32 FailCode = 0u;
	FString FailText;
	EFailCause FailCause = EFailCause::None;
	EFailCause Failed = EFailCause::None;   // a Failed slot's cause
	bool bChanged = false;                  // its asset changed since it failed or was cached (DrainChanged)

	uint64 TotalBytes = 0u;   // its chunks' stored bytes, once known (progress)
	bool bBytesKnown = false;

	FString UnknownPath;   // the Failed slot of a path-only constant the catalog did not hold

	bool bReserved = false;            // Queued for a request admission holds back: no load yet (a walk starts it)
	bool bRestart = false;             // the next walk that reaches it starts its load again (its asset changed)
	bool bRebind = false;              // a slot that had published loading again in place - an Unbound slot after a
									   // module load (decision 24), a Cached owner whose named dependency went (M9a
									   // decision 2): publishes Reloaded
	bool bUnboundReported = false;     // its "type gone" LOAD001 was logged
	bool bRetiredUnreplaced = false;   // its published payload was retired (M9a decision 2) and its reload has neither
									   // published nor failed: a slot freed meanwhile lists Unloaded
	int64 TlsfDelta = 0;               // the TLSF bytes its Finalize calls allocated (the CPU charge)
	uint64 HeapBytes = 0u;             // the CAssetHeap bytes its decode output keeps (SDecodeOutput::ResidentBytes): a
									   // slot of another pool with some is a mesh, which CpuData's walk may evict (M9b
									   // decision 10)
	uint64 PublishFrame = 0u;          // the frame its payload was published or swapped in

	HAsset Shadow;                      // a Ready slot's reload in flight (decision 37)
	HAsset ShadowOf;                    // a shadow's slot: the hidden load swaps its payload into that one
	bool bSwapReady = false;            // a shadow finalized: its Payload waits for the swap in step 7
	uint64 ShadowBytes = 0u;            // the swapped-in payload's charge
	std::vector<HAsset> ShadowPins;     // a shadow's closure pins (InFlight), until its swap or failure
	bool bReloadQueued = false;         // listed in SImpl::ReloadQueue
	bool bHeldBack = false;             // waits in Building, as the catalog held a change of its asset back (ReleaseHeldLoads)
	bool bReloadAfterBarrier = false;   // a reload the barrier dropped: queued again at the resume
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


// The manager's module-release listener (Unbound.cpp): §6.7's phases, forwarded to the manager.
class CStreamableReleaseListener final : public platform::IModuleReleaseListener
{
public:
	explicit CStreamableReleaseListener (CStreamableManager::SImpl& InImpl) noexcept
		: Impl(InImpl)
	{}

	virtual void OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& Image) override;
	virtual void OnModuleLoaded (const platform::SModuleLoadInfo& Info) override;

private:
	CStreamableManager::SImpl& Impl;
};


// A loading phase (§8.11).
struct SLoadingPhase
{
	uint32 Id = 0u;
	FString Name;
	double Begin = 0.0;                                // platform-clock seconds
	std::vector<std::pair<uint32, uint32>> Requests;   // (index, generation) of the requests issued inside it
};


/**
 * SImpl::Loads: the load records by slot index, in chunks of ChunkSize that never move once made (as the request table's),
 * so a reference to a record stays valid while records are added. The manager holds one across a type's Finalize and
 * Unload, and either may make slots (a non-waiting Request, CLoadSet::Preload, a Pump-form RegisterTransient): one growing
 * array moved every record under the caller (cross-piece review G4-1 for Finalize; xf4's review, finding 1, for the
 * Unload of a failed load's payloads, and every other Unload call alike). Records past the last slot made are default
 * ones (Generation 0, which no live slot has); it never shrinks. size() and operator[] are spelled as a std container's,
 * so the walks over every record read as they did.
 */
class CLoadRecords
{
public:
	static constexpr size_t ChunkSize = 256u;

	[[nodiscard]] size_t size () const noexcept { return Chunks.size() * ChunkSize; }
	[[nodiscard]] SSlotLoad& operator[] (size_t Index) noexcept { return Chunks[Index / ChunkSize][Index % ChunkSize]; }

	[[nodiscard]] const SSlotLoad& operator[] (size_t Index) const noexcept
	{
		return Chunks[Index / ChunkSize][Index % ChunkSize];
	}

	// Makes the chunks up to Index's; no record that exists moves.
	void MakeIndex (size_t Index)
	{
		while (Index >= size())
		{
			Chunks.push_back(std::make_unique<SSlotLoad[]>(ChunkSize));
		}
	}

private:
	std::vector<std::unique_ptr<SSlotLoad[]>> Chunks;
};


// A slot in this state has a load on its way (Queued to Finalizing).
[[nodiscard]] inline bool IsLoadingState (EAssetState State) noexcept
{
	return State == EAssetState::Queued || State == EAssetState::Building || State == EAssetState::Reading
		|| State == EAssetState::Decoding || State == EAssetState::WaitingDeps || State == EAssetState::Finalizing;
}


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
	SLoadingPhaseTotals PhaseTotals;   // the phases that ended and held a request
	uint32 NextPhaseId = 1u;
	bool bInCallbacks = false;
	uint32 OpenExpansions = 0u;           // open requests with an SRequestExpansion
	uint64 CatalogChanges = 0u;           // the ids the catalog's change feed named and the modules replaced so far
	std::vector<uint64> ChangedRecords;   // those it named since bundle requests last followed them (kept only while there are any)
	uint64 FollowedEpoch = 0u;            // FirstBoundEpoch when they last did: another one is a barrier since
	// FirstBoundEpoch as of the last pump, wait round or CEngineAccess::OnModuleLoaded; while it is another one, no bundle
	// request is expanded. After a module's load the records of its types may still be what the build before made of them: the
	// catalog gathers those of a changed type again, and the asset stage waits for them before it calls OnModuleLoaded. The
	// resume that the load itself brings (Unbound.cpp) comes earlier, and a query's and a combined request read the catalog
	// once and would keep what they found.
	uint64 ExpandableEpoch = 0u;

	[[nodiscard]] SRequest* GetRequest (uint32 Index) const noexcept;
	[[nodiscard]] SRequest* FindRequest (uint32 Index, uint32 Generation) const noexcept;
	[[nodiscard]] SRequest* FindRequest (const CStreamableHandle& Handle) const noexcept;
	// A handle's (index, generation).
	[[nodiscard]] static std::pair<uint32, uint32> KeyOf (const CStreamableHandle& Handle) noexcept;
	CStreamableHandle MakeRequest (
		std::span<const SRequestEntry> Entries,
		ELoadPriority Priority,
		FStringView File,
		uint32 Line,
		uint32 SetTag = 0u,
		std::unique_ptr<SRequestExpansion> Expansion = nullptr);
	// The end of a handle's request, by what the handle held: the handle is empty by then, since it may go with a callback of the
	// request. Nothing for an empty or stale one, or without a manager.
	static void EndRequest (uint32 Index, uint32 Generation, bool bCancel);
	void ReleaseRequest (SRequest& Request, uint32 Index, bool bCancel);
	void ResolveEntries (SRequest& Request);

	// ---- Bundle requests ----
	// Whether the catalog can say now what a bundle request holds: not during its initial scan or a module's replacement.
	[[nodiscard]] bool CanExpandRequests () const;
	// The replaced module's records are in (ExpandableEpoch): requests may be expanded again, those admission holds anew, for
	// they were expanded from the records before. True when a barrier ran since the last call.
	bool AllowExpansion ();
	// The same, and the requests that waited for it are expanded at once.
	void ExpandWaitingRequests ();
	// A request for Part: its primary assets as entries to begin with, the rest once it is expanded. bFixed: a query's.
	CStreamableHandle MakeBundleRequest (
		SRequestPart Part,
		bool bFixed,
		ELoadPriority Priority,
		FStringView File,
		uint32 Line,
		uint32 SetTag = 0u);
	// Names without the empty ones and those equal to an earlier one under the portable fold.
	[[nodiscard]] static std::vector<FString> CopyBundleNames (std::span<const FStringView> Names);
	// What Part's primary assets and bundles, or its query, ask for now, appended to Out; the catalog only. With a Request, it
	// is that request's part PartIndex: an entry of it that was decided before stays, and what is wrong is logged once per
	// request. Without one, nothing is logged (CLoadSet::Transition's look ahead).
	void ExpandPart (SRequestPart& Part, uint32 PartIndex, SRequest* Request, SRequestTarget& Out);
	void ExpandRequest (SRequest& Request, SRequestTarget& Out);
	// Before Request's entries are resolved: false while its expansion has to wait (the scan, a barrier), with Unresolved set.
	[[nodiscard]] bool PrepareExpansion (SRequest& Request);
	/**
	 * Expands Request again and makes it hold that instead of what it holds (see the header comment). NewPlace: the request's
	 * index, when it takes a new place in the issue order (a change of a request that was resolved); None keeps the one it has
	 * (a request that still waits to be resolved). True when anything changed; then ResolveEntries loads what is new.
	 */
	bool RetargetRequest (SRequest& Request, uint32 NewPlace);
	// A new Sequence and IssueFrame for the request at Index, which every open loading phase waits for from now on. A wait for it
	// that runs now follows: a deterministic one finalizes only up to the newest place it knows.
	void TakeNewPlace (SRequest& Request, uint32 Index);
	// CAssetManager::ChangeBundles. Null, or why the request cannot change.
	[[nodiscard]] const char* ChangeRequestBundles (
		const CStreamableHandle& Handle,
		std::span<const FStringView> Add,
		std::span<const FStringView> Remove);
	// Step 2: the bundle requests whose primary assets' records changed, and every one after a module barrier, are retargeted;
	// returns how many changed. A fixed one only when it was expanded while the module was gone and one is back.
	uint32 FollowCatalogChanges ();
	// The catalog's change feed named Id, in a full Pump or in a wait.
	void NoteCatalogChange (SAssetId64 Id);
	// Every entry added last has loaded or failed.
	[[nodiscard]] bool AreAdditionsSettled (const SRequest& Request) const;
	void ReleaseLeaving (SRequest& Request);
	// Request's ref on Entry's slot, which Request lists no more: dropped, and its set's tag unless the set still holds the slot.
	void ReleaseEntryRef (SRequest& Request, const SRequestEntry& Entry);
	// "bundle UI of Weapon:Rifle", "the primary asset Weapon:Rifle", "the query's answer"; empty for an entry with no origin.
	[[nodiscard]] FString DescribeOrigin (const SRequest& Request, size_t Entry) const;
	// A primary asset as messages name it: "Weapon:Rifle", or the name or the id it was asked for by.
	[[nodiscard]] FString DescribeRoot (const SRequestRoot& Root) const;
	// "MyGame.cpp:142", or the whole path where debug names are stripped.
	[[nodiscard]] static FString DescribeRequester (const SRequest& Request);
	// Slot answers a request that waits for it: Ready, Cached, Failed, or Unbound with no resume to come.
	[[nodiscard]] bool HasSettled (HAsset Slot) const;
	// The same for an entry: its slot does, or it is a place that failed without one.
	[[nodiscard]] bool HasSettled (const SRequestEntry& Entry) const;

	// Decision 20: true when Request may walk its closure now (admitted, or admitted here); false while it is held.
	bool AdmitRequest (SRequest& Request);
	// Every entry of Request that waits for admission already names a slot that is Ready or loading for a request admitted
	// before, so admitting it starts no load and adds nothing to the CpuData pool (a Cached entry is not one: reviving it keeps
	// it from the eviction that would admit the request, and may load a dependency it lost).
	[[nodiscard]] bool StartsNoLoad (const SRequest& Request) const;
	// An unresolved entry's canonical id through the catalog (its path, or its id's alias); invalid when the catalog does not
	// hold it (yet).
	[[nodiscard]] SAssetId64 ResolveEntryId (const SRequestEntry& Entry) const;
	// A held request's entries: a reserved slot for each id that has none yet, held by the request (no pins, no load).
	void ReserveEntries (SRequest& Request);
	// The requests not resolved yet (not known yet, held by admission, queued by a barrier's gate), in issue order.
	uint32 ResolvePendingRequests ();
	[[nodiscard]] uint32 CountHeldRequests () const;
	// Completes the requests whose entries have all settled and returns how many. A complete one that has failures loses them once
	// everything it holds is loaded; nothing else about it changes.
	uint32 UpdateRequests ();
	// Nothing Request asked for is missing: each entry's slot is Ready or Cached, and its query, if it has one, answered.
	[[nodiscard]] bool HoldsOnlyLoaded (const SRequest& Request) const;
	void DropPins (SRequest& Request);
	void SetRequestPriority (SRequest& Request, ELoadPriority Priority);
	// Escalates the requests to High (decision 20), then one PumpUntil until each is complete. The engine's own wait: it is not
	// counted as a synchronous load (the public waits count theirs first, AccountSyncLoad).
	bool WaitForRequests (std::span<const std::pair<uint32, uint32>> Requests, double TimeoutSeconds);
	void GetRequestBytes (const SRequest& Request, uint64& OutDone, uint64& OutTotal) const;
	// Step 9; returns how many callbacks ran.
	uint32 RunCallbacks ();
	bool EndPhase (uint32 Phase, double TimeoutSeconds);

	// ---- Slots and the pipeline (StreamableManager.cpp) ----
	// By slot index; a record never moves (CLoadRecords), so a reference to one outlives the slots a type's Finalize or Unload
	// makes. It is valid while its slot keeps that generation: what frees the slot (an abort, an eviction) ends it.
	CLoadRecords Loads;
	std::vector<uint32> ActiveLoads;
	std::vector<uint32> CachedSlots;
	std::vector<SDecodeDone> DecodeDone;
	std::vector<SStreamableChange> Pending;
	std::vector<SStreamableChange> Published;
	std::vector<SDeferredChange> WaitChanges;
	std::vector<IResidencyPool*> Pools;
	TUniqueFunction<void()> DirtyDocumentsHook;
	std::unordered_set<FString> SyncLoadLocations;   // "file:line" (a load set's wait: with the set's name) logged once
	// The Failed slot of each path-only constant, and of each primary name, unknown after the scan (it has no id to map it by):
	// asked again, the same slot, silent; forgotten (and freed once unheld) when the path or the name resolves.
	std::unordered_map<FString, HAsset> UnknownPaths;
	// The one transient identity index (M9b decision 19): RegisterTransient's, by derived Id64, never iterated; transients
	// stay out of the slot table's id map. FreeSlotNow erases the entry that names the slot it frees; UnloadAll, whose frees
	// bypass it, clears the index.
	std::unordered_map<uint64 /*Id64*/, HAsset> TransientByIdentity;
	uint32 NoWaitDepth = 0u;   // inside Finalize, Unload, a pool tick or a registry tick
	uint32 WaitDepth = 0u;     // inside PumpUntil, whatever its scope
	uint32 FullPumpDepth = 0u;
	bool bFrameWait = false;           // inside PumpUntilInFrames: every load is due (deterministic mode)
	double FrameWaitDeadline = -1.0;   // its deadline, which the deterministic wait inside its rounds keeps
	uint64 WaitBlocks = 0u;            // PumpUntil rounds that slept on the pool's event
	HAsset Finalizing;                 // the slot whose Finalize runs (ResolveId, FindSlot)

	// The current wait's scope for the finalize pass: interactive, only the closures of WaitTargets when it is not empty;
	// deterministic, only loads keyed up to WaitMaxKey (none in step 4's wait, every one in a wait over a bare predicate).
	std::vector<std::pair<uint32, uint32>> WaitTargets;
	SIssueOrder WaitMaxKey;

	SStreamingStats Totals;   // the *Total counters, and the rest computed in GetStats

	// ---- The CpuData pool, reloads, the barrier ----
	std::unique_ptr<CCpuDataPool> CpuPool;
	std::vector<HAsset> ReloadQueue;    // changed slots, handled in the next full Pump's step 2
	std::vector<HAsset> PendingSwaps;   // finalized shadows, swapped in step 7


	/**
	 * A published payload M9a decision 2's revive rule took out of its slot - inside a request's walk, a LoadNow or a nested
	 * wait as much as in a full Pump - kept whole until the next full Pump's step 7 unloads it, after the swaps: raw pointers
	 * from Get() stay valid until the next full Pump, and a nested wait never ends that (§8.3, §8.11). A module barrier's
	 * Discard step, UnloadAll and the manager's end unload it sooner (DiscardDecodeDone), while its type's code is mapped.
	 */
	struct SRetiredPayload
	{
		HAsset Slot;
		const IAssetType* Type = nullptr;
		void* Payload = nullptr;
		SAssetId64 Id;
		EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
		reflect::TypeId ReflectedType = reflect::InvalidTypeId;
		bool bSlotFreed = false;       // FreeSlotNow freed its slot since
		bool bNewerUnloaded = false;   // ... and unloaded then a payload its slot had published since
	};


	std::vector<SRetiredPayload> RetiredPayloads;
	std::vector<HAsset> UnboundSlots;   // Unbound slots the next resume decides
	std::unique_ptr<CStreamableReleaseListener> ReleaseListener;
	bool bListening = false;
	bool bModuleGone = false;       // the last barrier was resumed without a module: the new build did not load, or
									// the engine exits. A query then knows none of the module's types
	bool bGated = false;            // from a barrier's Gate to its resume: nothing new is issued
	bool bBarrierRunning = false;   // from Gate to AfterUnload
	// The pool's epoch when the last barrier ended (0: none yet): a decode output stamped at or after it was built since the
	// last module release, so its types are bound for as long as no barrier runs (DiscardOutput).
	uint64 FirstBoundEpoch = 0u;
	bool bResumePending = false;                 // a barrier ran and the resume has not
	uint32 RememberedLoads = 0u;                 // the last barrier's loads to issue again
	std::vector<reflect::TypeId> BarrierTypes;   // the released image's types the barrier found (Debug's Verify)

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
	// §6.3.1: the types whose code a payload or placeholder of (Type, RowType) runs - both types and their code-type
	// closures as the type registry has them now - sorted, each once: what the barrier's ReleaseImage tests.
	[[nodiscard]] static std::vector<reflect::TypeId> ComputeCodeTypeClosure (
		reflect::TypeId Type,
		reflect::TypeId RowType);
	// A slot leaving Unbound: its closure as its types have it in the module loaded now (a reload may drop a nested type).
	void RefreshCodeTypeClosure (HAsset Slot, const SSlotLoad& Load);
	// The Failed slot of an id the catalog does not hold once its scan is complete (the one already made, or a new one
	// whose failure is published in issue order, at Key; one that still loads moves to Key when that is earlier), pinned for
	// Request. NoLabels: why the labels of the file it is of will not come (AwaitsLabels); empty when no such file is known.
	HAsset CreateUnknownSlot (
		SAssetId64 Id,
		FStringView Path,
		SRequest& Request,
		SIssueOrder Key,
		std::vector<HAsset>& Started,
		FStringView NoLabels = {});
	/**
	 * Whether the labels of Asset's file are still to come, for something that names a sub-asset the catalog does not know:
	 * asks the build provider for the asset at Priority, which escalates the export that gives them. Asset is the file's main
	 * one: every importer with an export names a build for it, also while the file keeps the labels of an earlier export.
	 * False: they will not come (the importer is unavailable, the export failed), and OutWhy, when given, takes the provider's
	 * text.
	 */
	[[nodiscard]] bool AwaitsLabels (SAssetId64 Asset, ELoadPriority Priority, FString* OutWhy = nullptr);
	// The same of an asset that the catalog found without labels (ICatalog::FindUnlabelledAsset). When false, OutWhy says why.
	[[nodiscard]] bool AwaitsLabels (const UnlabelledAsset_D& Asset, ELoadPriority Priority, FString& OutWhy);
	/**
	 * Whether Slot's load waits because its asset has a hard reference into a file whose labels are pending: the closure it
	 * walked lacks that sub-asset. Once the labels are there the catalog lists the asset as changed, and the load starts
	 * again with the closure that has it.
	 */
	[[nodiscard]] bool AwaitsDependencyLabels (HAsset Slot, const SSlotLoad& Load);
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
	/**
	 * M9a decision 2's revive rule: Load's payload names a slot (NamedSlots, what its Finalize took through FindSlot) that
	 * is no longer live - a dependency that went while it was Cached. Such a Cached owner is not revived in place (its
	 * payload would name a dead generation): a walk that reaches it starts its load again in its own slot, as for a new
	 * slot - its dependencies walked from the catalog as it lists them now, for its asset may have changed while it was
	 * Cached (bChanged) - its published payload retired (RetirePayload) and bRebind set: Reloaded, ContentVersion + 1, not
	 * Ready until then.
	 */
	[[nodiscard]] bool NamesAGoneSlot (const SSlotLoad& Load) const noexcept;
	// Slot's published payload out of the slot into RetiredPayloads (M9a decision 2; §8.3), its CPU charge dropped now: the
	// slot's next load charges its own. The caller gives the slot its Loading placeholder (StartLoad).
	void RetirePayload (HAsset Slot, SSlotLoad& Load);
	/**
	 * Every retired payload unloaded with its type's code, Owner = its slot: as a swap's old payload (bSwapped) when its slot
	 * published a newer payload since - a pool keyed by the slot keeps that payload's state, or lost it with FreeSlotNow's
	 * unload of it - else as an eviction's, for its slot has published nothing since that a pool could keep for it (a type
	 * admits to its pool when its Finalize is done). Step 7, after the swaps; DiscardDecodeDone.
	 */
	void UnloadRetiredPayloads ();
	bool NeedsRetry (HAsset Slot, SSlotLoad& Load);
	// The catalog still describes Slot's id as what the slot was made as - present, with the same asset type, type and row
	// type - so a load may read it into the slot (its type columns are fixed).
	[[nodiscard]] bool MatchesCatalog (HAsset Slot, const SSlotLoad& Load) const;
	// Slot has no payload and gets none while somebody holds it: it was made for its id when no asset, or one of another type, had
	// it, and is made again only once nobody does (WalkClosure). Not said of a slot that serves an older payload, or that waits for
	// its module.
	[[nodiscard]] bool IsHeldAsAnotherAsset (HAsset Slot) const;
	void RaiseSlotPriority (HAsset Slot, ELoadPriority Priority);

	// Queued and Building loads one step on (Ensure, then one I/O group each, batched per priority): Only's slots, or every
	// active load when Only is empty.
	uint32 AdvanceLoads (std::span<const HAsset> Only = {});
	uint32 DrainIo ();
	void OnGroup (SIoGroupResult& Result);
	void OnReadFailure (HAsset Slot, SSlotLoad& Load, FStringView Error);
	void SubmitDecode (HAsset Slot, SSlotLoad& Load, std::vector<pipeline::SReadChunk> Chunks);
	// ETransientPublish::Now (M9a decision 34): a transient's Decode on the calling (main) thread, then its Finalize steps
	// until it is Ready or Failed - past its imports' states, which its type judges - then its request's completion.
	void PublishTransientNow (HAsset Slot);
	uint32 ProcessDecodeResults ();
	/**
	 * A decode output nobody will finalize: its blocks freed and its worker-built payload (SDecodeOutput::WorkerPayload,
	 * bWorkerConstructible) destroyed first with its type's Unload, as H6's types expect, whenever that code is still
	 * mapped: inside a barrier (§6.7 steps 3 and 5: the image is mapped and its types bound until ReleaseModule, so the old
	 * code destroys it; its blocks alone would leak what the payload holds), and for an output stamped at or after
	 * FirstBoundEpoch, whatever moved the pool's epoch since (CAssetStage::ShutDown's drain, decision 50, releases no
	 * module). Only an output from before a barrier, met after it, loses just its blocks. DiscardLoadOutput does it
	 * for a load's held output (one a Finalize adopted is the load's Payload, not discarded twice); DiscardDecodeDone for
	 * the jobs queued and not yet handled.
	 */
	void DiscardOutput (
		HAsset Slot,
		const IAssetType* Type,
		SDecodeOutput& Output,
		uint64 TypeEpoch,
		SAssetId64 Id,
		EAssetTypeIndex AssetType,
		reflect::TypeId ReflectedType);
	void DiscardLoadOutput (HAsset Slot, SSlotLoad& Load);
	void DiscardDecodeJob (pipeline::SDecodeJob& Job);
	// The decode jobs queued and not yet handled, discarded (DiscardDecodeJob); then the retired payloads unloaded
	// (UnloadRetiredPayloads) - at a barrier's Discard step with the old code still mapped, in UnloadAll and at the end.
	void DiscardDecodeDone ();
	uint32 FinalizePass (EPumpScope Scope, double BudgetMs);
	// One Finalize call of Slot's active load (false: none, or it published or failed). Holds the load's record across the
	// call and across a failed payload's Unload: a Finalize or Unload that makes slots adds records but moves none
	// (CLoadRecords), and the slot is pinned meanwhile (every slot but a reload's shadow), so a cancel inside the call
	// cannot free it.
	bool FinalizeOne (HAsset Slot, double DeadlineSeconds);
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
	/**
	 * Lets each load go on that waited for a change the catalog held back (ICatalog::HoldsChangeOf) and does no longer, and
	 * returns how many. The catalog lists a change only if there still is one at the end; but the load may have taken its
	 * dependencies in between, when a part of them was missing. One whose dependencies are others now starts again; a
	 * reload's shadow is dropped then, and the next full Pump reloads its slot.
	 */
	uint32 ReleaseHeldLoads ();
	// Whether Slot can hold what the catalog says its asset is, the catalog lists the hard dependencies that Load was started
	// with, and none of them failed: a file that was away for a moment may be there now, and only a new walk asks for it again.
	[[nodiscard]] bool IsAsCataloged (HAsset Slot, const SSlotLoad& Load) const;

	uint32 WaitRound (EPumpScope Scope);
	// Decision 53: whether another round could change a wait's predicate. A Frame-scope wait's rounds are full Pumps, so for
	// it undelivered changes, queued reloads and finalized shadows count too; a Wait-scope round drains none of them.
	[[nodiscard]] bool CanProgress (EPumpScope Scope) const;
	bool PumpUntil (TFunctionRef<bool()> Done, double TimeoutSeconds, EPumpScope Scope);
	/**
	 * PumpUntil with EPumpScope::Frame (§8.11 restricts only Wait): the outermost wait, outside every Pump (asserted). Each
	 * round is a full Pump of the current frame - zero refs, reload starts and swaps, pool ticks, callbacks, publication -
	 * with no finalize budget and, in deterministic mode, every load due (a wait waits; LatencyFrames spaces frames, and
	 * publication stays in issue order), so what only a full Pump drains drains here too: decision 6's exit wait,
	 * PumpUntil(IsIdle, 10 s, Frame) in CRenderer::AttachAssets(nullptr), after the exit barrier listed its Unbound changes.
	 * GetChanges afterwards lists what all its rounds published, in order.
	 */
	bool PumpUntilInFrames (TFunctionRef<bool()> Done, double TimeoutSeconds);
	// One full Pump (§8.4's ten steps); returns how much moved, for PumpUntilInFrames.
	uint32 PumpRound (const SPumpParams& Params);
	void Pump (const SPumpParams& Params);
	// PumpUntil's sleep on the one engine event (decision 53), at the latest until the nearest of Deadline (negative: none),
	// the catalog's and the provider's deadlines.
	void BlockForEvents (double Deadline, double Now);
	// The one "[assets] wait cannot progress" line, with DumpLoaded (and, for a Wait-scope wait, what only a full Pump drains).
	void LogCannotProgress (EPumpScope Scope) const;
	void DeterministicWait ();
	[[nodiscard]] bool IsIdle () const;
	// A load somebody waits for: counted, and logged once per place, unless a loading phase is open (§8.11). Called once per
	// load, by the public call that waits: LoadNow with its caller's place, a request's or a load set's wait with the place of
	// the unfinished request.
	void AccountSyncLoad (const std::source_location& Where);
	void AccountSyncLoad (const FString& Place);

	// ---- Residency: the pools' charges, eviction and admission (CpuDataPool.cpp; M8 decision 49) ----
	// The pool a load's type is charged to: the one its type names, else the CpuData pool.
	[[nodiscard]] IResidencyPool* PoolOf (const SSlotLoad& Load) const noexcept;
	// Slot's CPU charge in the CpuData column, whatever its pool, all of it in the CpuData pool's resident bytes (M9a
	// decision 23, M9b decision 9: one sum); a GPU pool's own charge is its type's.
	void ChargeSlot (HAsset Slot, const SSlotLoad& Load, uint64 Bytes);
	[[nodiscard]] static uint64 GetLoadBytes (const SSlotLoad& Load) noexcept;
	// Cached and every count 0, whichever pool it is charged to.
	[[nodiscard]] bool IsEvictable (HAsset Slot) const noexcept;
	// Unloads and frees an evictable slot (a real slot unload: its type's Unload drops its pool's charge); returns the bytes
	// Target's resident figure fell by (M9b decision 10: the walk's target, which is not the slot's own pool when CpuData's
	// walk evicts a mesh).
	uint64 EvictCached (HAsset Slot, const IResidencyPool& Target);
	/**
	 * §8.7's victim walk for Target, in the one order (EvictsBefore, EvictionOrder.h: load priority, last-used frame, reload
	 * cost, id, then slot index and generation) - the least wanted, the longest unused, the cheapest to load again first, so
	 * the order is a function of frames and data only - evicting while More(Target's bytes freed so far) holds. Its
	 * candidates are Target's Cached slots (PoolOf == &Target) and, for the CpuData pool's walk but its high-water trim, every
	 * other pool's Cached slot whose CPU charge keeps heap bytes (HeapBytes > 0: a mesh; a texture keeps none), M9b decision
	 * 10. Opportunistic skips the slots used in the last SoftCacheMinFrames frames. Returns the bytes freed; OutEvicted (when
	 * given) the slots evicted.
	 */
	uint64 EvictCachedOf (
		IResidencyPool& Target,
		TFunctionRef<bool(uint64 Freed)> More,
		ETrimReason Reason,
		uint32* OutEvicted = nullptr);
	// Pump step 8, after Target's TickCpu: Target's walk while it is over budget; for CpuData, M9b decision 12's line when it
	// ends still over budget (CCpuDataPool::NoteBudgetWalkEnded).
	void EvictOverBudget (IResidencyPool& Target);
	// Its resident bytes above its budget (assets::IsOverBudget, the one predicate).
	[[nodiscard]] static bool IsOverBudget (const IResidencyPool& Target) noexcept;
	[[nodiscard]] bool IsAnyPoolOverBudget () const noexcept;
	// The pool an entry's asset loads into: the catalog's asset type's IAssetType::GetPool(), else the CpuData pool.
	[[nodiscard]] IResidencyPool* PoolOfEntry (const SRequestEntry& Entry) const;
	// The first pool over budget among Request's pools, or null: what admission holds a request for. A request's pools are the
	// pools of the types of its entries that wait for admission, and CpuData, which charges every slot (M9b decision 11): CpuData
	// over budget holds any request that has such an entry.
	[[nodiscard]] IResidencyPool* FindOverBudgetPool (const SRequest& Request) const;
	// The live slot a load's payload is for (SFinalizeContext and SUnloadContext::Owner, M8 decision 19): a shadow's
	// ShadowOf, else Slot itself.
	[[nodiscard]] HAsset OwnerOf (HAsset Slot) const noexcept;
	[[nodiscard]] static uint64 ReadTlsfBytes () noexcept;

	// ---- Reload (StreamableManager.cpp) ----
	void QueueReload (HAsset Slot);
	// How many of them it dealt with: one whose change the catalog holds back stays queued.
	uint32 StartQueuedReloads ();
	void StartShadow (HAsset Slot);
	// A shadow's Publish and FailSlot.
	void FinishShadow (HAsset Shadow, SSlotLoad& Load);
	void FailShadow (HAsset Shadow, SSlotLoad& Load);
	void FreeShadow (HAsset Shadow);
	/**
	 * The reload cutoff (M9a amendment G4; the header comment): Shadow (Load) would make exactly the payload its slot holds -
	 * the slot Ready and holding this shadow with no newer change queued, its payload's values known, the provider publishing
	 * the same raw values now, the same type object and worker-pool epoch, EReloadPolicy::SwapPayload, its type's pool's copy
	 * current (IResidencyPool::IsCopyCurrent), the same hard closure slot for slot, and every id its Finalize resolved
	 * resolving the same. Main thread, once Ensure answered Ready with no failure; reads only (the caller drops the shadow).
	 */
	[[nodiscard]] bool IsUnchangedReload (HAsset Shadow, const SSlotLoad& Load) const;
	void ApplySwaps ();
	// Loads Slot again in place through a walk of its own (its dependencies from the catalog again). In deterministic streaming
	// it takes a place no later than what waits for it: an owner that loads, or an incomplete request that holds it.
	void RestartInPlace (HAsset Slot, ELoadPriority Priority);
	// A load's reads and decode cancelled, its partial payload unloaded and its output discarded; it stays listed.
	void StopInFlight (HAsset Slot, SSlotLoad& Load);

	// ---- The barrier (Unbound.cpp) ----
	void OnBarrierGate ();
	void OnBarrierDiscard ();
	void OnBarrierCallbacks (const platform::SModuleImage& Image);
	void OnBarrierReleaseImage (const platform::SModuleImage& Image);
	void OnBarrierVerify (const platform::SModuleImage& Image) const;
	void OnBarrierEnd ();
	// Decision 24 (see the header comment); bModuleLoaded: a module was loaded (a type still gone is LOAD001 then).
	void ResumeAfterBarrier (bool bModuleLoaded);
	[[nodiscard]] bool UsesImage (HAsset Slot, const platform::SModuleImage& Image);
	// Its type and row type are bound. Their code-type closures then are too (the registry finalizes a type with every
	// type it names), so the slot's stored closure - the code it had - does not decide it.
	[[nodiscard]] bool AreTypesBound (HAsset Slot) const;
	// An Unbound slot loads again in place: its types bound again, its catalog entry unchanged, a loader.
	[[nodiscard]] bool CanRebind (HAsset Slot, const SSlotLoad& Load) const;
	/**
	 * The barrier's release step for module-owned asset types (M9a decision 8; G9 defines it in Unbound.cpp, nothing calls
	 * it before G9): once CAssetTypeRegistry::ReleaseModule rebound a released module's asset-type indices to the Unbound
	 * sentinel type - after the module's payloads of those types unloaded with its code still mapped
	 * (SUnloadContext::bReleasingImage) - and again once a re-registration bound them to the reloaded module's objects,
	 * every load record's Type is taken again from the type registry by its slot's asset type, so no record keeps a
	 * pointer into a released image and the resume re-finalizes or rebuilds what is bound again (decision 24's path).
	 * Main thread, inside the barrier or at the resume.
	 */
	void RebindReleasedTypes ();

	[[nodiscard]] static SImpl* GetCurrent () noexcept;
	[[nodiscard]] static SImpl& Of (CStreamableManager& Manager) noexcept { return *Manager.Impl; }
};


namespace detail
{
// The process's current streamable manager (the last one constructed and not yet destroyed), or null: what
// CStreamableHandle, SLoadingPhaseScope and CLoadSet reach through their out-of-line members.
[[nodiscard]] CStreamableManager* GetCurrentStreamableManager () noexcept;

// The name of the live load set whose tag is Tag (empty when none): ExplainResidency's and the leak report's lines. Main
// thread (LoadSet.cpp).
[[nodiscard]] FString GetLoadSetName (uint32 Tag);
// Every request a load set holds (LoadSet.cpp): the barrier's check of the Global set.
void ForEachLoadSetRequest (const CLoadSet& Set, TFunctionRef<void(const CStreamableHandle&)> Visit);
// The live load set whose tag is Tag holds Slot, by a ref of its own or through one of its requests (LoadSet.cpp).
[[nodiscard]] bool DoesLoadSetHold (uint32 Tag, HAsset Slot);
}
}
