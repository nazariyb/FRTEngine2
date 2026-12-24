#pragma once

#include <memory>
#include <source_location>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRef.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/Priorities.h"
#include "Assets/Runtime/SlotApi.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Functional/UniqueFunction.h"
#include "Reflect/TypeDesc.h"


namespace frt
{
class CAssetStage;   // Engine/AssetStage.h (K6)
}

namespace frt::graphics
{
class CRenderContext;
class CRenderer;
}

namespace frt::jobs
{
class CWorkerPool;
}

namespace frt::test
{
class CStreamableTestAccess;   // Core-Test's fixture for engine-only operations
}


/**
 * The streamable manager (AssetManager-Design §8.2-§8.5, §8.7-§8.11, §8.14, §9.1; M6 decisions 2, 19-25, 36, 37, 50-53;
 * piece G6): the slot table's loader. Requests resolve ids through the catalog, pin their hard closure, build what the
 * provider must build (dev), read through the dispatcher, decode on workers and finalize on the main thread,
 * dependencies first; Pump publishes. The editor and a package run the same manager over different catalogs and chunk
 * sources (Llopis's rule).
 *
 * Game-facing surface (decision 2): code holding SGameContext::Assets reaches this class by reference and may request,
 * wait, read stats and query changes. Nothing here inline touches data: CStreamableManager and CStreamableHandle hold
 * their state behind out-of-line members, and typed results come through TAssetPtr<T>::FromSlot (decision 51's check).
 * Engine-only operations - Pump, TickGpu, RegisterPool, AttachGpuDevice, SetDeterministic and the barrier and shutdown
 * hooks - live on CEngineAccess, whose constructor is private to CAssetStage, the renderer and Core-Test's fixture
 * (invariant 14).
 *
 * Waits (decision 53). Every wait is PumpUntil: LoadNow, WaitUntilComplete, CLoadSet::WaitUntilComplete, a loading
 * phase's end, the hosts' initial-scan wait, deterministic Pump step 4. PumpUntil first escalates the requests it waits
 * for to High (decision 20), drives registry commits, the provider's Tick, the dispatcher's completions, decode
 * completions and Finalize, then blocks on the worker pool's completion event (CWorkerPool::NotifyExternal wakes it when
 * an I/O group arrives). A nested wait (EPumpScope::Wait) does no zero-ref drain, eviction, reload swap, callback, GPU
 * work or publication, so raw pointers taken before it stay valid (§8.3). PumpUntil asserts on workers, on the I/O
 * thread and inside Finalize, Unload, a pool tick or a registry callback; it is allowed inside an OnComplete callback.
 *
 * Threads: the main thread for everything here, except CStreamableHandle's reads of its own completion state.
 */
namespace frt::assets
{
class CAssetHeap;
class CIoDispatcher;
class CLoadSet;
class CStreamableManager;
class IBuildProvider;
class ICatalog;
class IResidencyPool;
class CAssetTypeRegistry;
enum class ETrimReason : uint8;   // Assets/Runtime/AssetType.h

// A full frame pump or a nested wait (§8.11).
enum class EPumpScope : uint8
{
	Frame,
	Wait,
};

// [Assets] SyncLoadPolicy (decision 38): a synchronous load outside a loading phase is counted and logged once (Count)
// or is LOAD002 (Fail; M6 implements it, the capture gate is M10's, decision 49).
enum class ESyncLoadPolicy : uint8
{
	Count,
	Fail,
};

struct SPumpParams
{
	uint64 Frame = 0u;
	double FinalizeBudgetMs = 2.0;   // [Assets] FinalizeBudgetMs; ignored in deterministic mode
};

// What the last full Pump published (GetChanges), in order. §9.1's OnAssetsReloaded is this list (decision 37).
//
// Module ABI v9: code holding SGameContext::Assets reads EAssetChange, SStreamableChange (GetChanges' span),
// SStreamingStats (GetStats returns it by value) and SLoadingPhaseScope (BeginLoadingPhase returns it by value), and
// passes EPumpScope to PumpUntil, so their layouts and values are pinned by Core-Test/Engine/GameModuleAbiTest.cpp: a new
// enumerator or field is an S0 amendment until v9 is released, and a bump after.
enum class EAssetChange : uint8
{
	Published,   // first Ready of a load
	Reloaded,    // a reload's payload swapped into the same slot (ContentVersion + 1)
	Failed,
	Unloaded,
	Unbound,     // its type's module was released (§6.7)
};

struct SStreamableChange
{
	HAsset Slot;
	SAssetId64 Id;
	EAssetChange Change = EAssetChange::Published;
	uint32 ContentVersion = 0u;
};

// The manager's numbers (the Loaded assets window, decision 29; N6's benchmarks). Counts are at the moment of the call
// unless named total.
struct SStreamingStats
{
	uint32 SlotsPerState[AssetStateCapacity] = {};   // by EAssetState; the entries from AssetStateCount on stay 0
	uint32 Requests = 0u;               // open requests (handles not released)
	uint32 ReadsInFlight = 0u;          // I/O groups
	uint64 BytesInFlight = 0u;
	uint32 DecodesQueued = 0u;          // decode tasks queued or running
	uint32 FinalizePending = 0u;
	uint64 CpuDataResidentBytes = 0u;
	uint64 CpuDataBudgetBytes = 0u;
	uint32 SoftCacheCount = 0u;         // Cached slots
	uint64 SoftCacheBytes = 0u;
	uint32 AdmissionWaiting = 0u;       // requests held back by admission control
	uint64 PublishedTotal = 0u;         // distinct loads published since construction
	uint64 FailedTotal = 0u;
	uint64 EvictionsTotal = 0u;
	uint64 AdmissionWaitsTotal = 0u;
	uint64 LoadNowTotal = 0u;           // serial LoadNow calls
	uint64 SyncLoadsInGameplay = 0u;    // synchronous loads outside a loading phase
	uint64 DeterministicWaitsTotal = 0u;// deterministic Pump step 4 actually blocked
	uint64 ReadFailuresTotal = 0u;      // DDC misses sent back to Building (decision 36)
};

// A transient asset's derived identity (§8.14): the GUID is MakeDerivedGuid of (Generator, ParamsHash), a UUIDv8.
struct SDerivedIdentity
{
	FStringView Generator;
	uint64 ParamsHash = 0u;
};

/**
 * One import of a transient (§8.14; M9a decision 34): a hard dependency named by the slot the caller holds, which the
 * transient pins with a private ref for as long as it lives, as a read asset's owner holds its hard dependencies. Its
 * Finalize finds it by Authored, the id its chunks name it by: Ctx.ResolveId(Authored) answers MakeAssetId64(Authored) and
 * Ctx.FindSlot of that answers Slot - whatever Slot's state, so the type decides what a Failed or still-loading import
 * means - even for a slot no id lookup finds (another transient). Engine-only, not module ABI.
 */
struct STransientImport
{
	SAssetId Authored;
	HAsset Slot;
};

// When a transient publishes (M9a decision 34). Pump: its Decode on a worker and its Finalize in a later Pump or wait
// round, once its imports settled, like a read load (M6's form). Now: Decode and Finalize on the calling (main) thread
// before RegisterTransient returns, so the handle is complete - Ready, or Failed with its Failed placeholder and one LOAD001
// line, as a read load fails - with no Pump between; never inside Finalize, Unload, a pool tick or a registry callback
// (asserted, §8.11's nested rule).
enum class ETransientPublish : uint8
{
	Pump,
	Now,
};

/**
 * A stretch of main-thread code that must register no transient (M9b decisions 25, 34), RAII: render extraction opens one
 * around its body, so a FromMesh there (a portal quad made while extracting) is caught. Dev builds keep a main-thread count
 * of the open scopes and the innermost one's Where, and CEngineAccess::RegisterTransient asserts that none is open, naming
 * it; Release compiles it to an empty object. Scopes nest. Engine-only, not module ABI.
 */
struct FRT_CORE_API SNoTransientScope
{
	explicit SNoTransientScope (FStringLiteral Where);
	~SNoTransientScope ();

	SNoTransientScope (const SNoTransientScope&) = delete;
	SNoTransientScope& operator= (const SNoTransientScope&) = delete;

#if FRT_WITH_DEV_TOOLS
private:
	FStringLiteral Outer;   // the enclosing scope's Where (empty: none), the innermost again when this one closes
#endif
};

/**
 * A request's handle (§8.4): { uint32 Index; uint32 Generation; } into the manager's request table, 8 bytes, module ABI
 * v9, every member out of line. Move-only; destruction releases. An empty request is a completed handle, never null.
 * Release drops the request's pins and refs and its pending callbacks; Cancel does the same at once and cancels the I/O
 * and builds nobody else pins (a cancel never fails a slot, §8.5). Callbacks run only inside the full Pump, step 9, in the
 * frame the request completes, and accumulate.
 *
 * A request for primary assets and their bundles (CAssetManager::LoadPrimary, LoadPrimaries) can be complete and then load
 * again: when CAssetManager::ChangeBundles changes it, or when the primary assets' bundles change in the catalog. IsComplete
 * is false until the new part has loaded, and the ids after those of the primary assets are others then.
 */
class FRT_CORE_API CStreamableHandle
{
public:
	CStreamableHandle () noexcept = default;
	CStreamableHandle (CStreamableHandle&& Other) noexcept;
	CStreamableHandle& operator= (CStreamableHandle&& Other) noexcept;
	~CStreamableHandle ();

	CStreamableHandle (const CStreamableHandle&) = delete;
	CStreamableHandle& operator= (const CStreamableHandle&) = delete;

	// Names a live request (not default-constructed, moved from or released).
	[[nodiscard]] bool IsValid () const noexcept;
	// True at once when everything was resident; true for an empty request.
	[[nodiscard]] bool IsComplete () const;
	// Something the request holds (its entries, not their dependencies) could not be loaded when it completed: it failed, nothing
	// has its id or name, or its type's module was not there. False before that, and false again, with no second callback, once
	// all of it is loaded after all: an asset that was mended, a module that came back. What was loaded and fails later, on a
	// reload, keeps its old payload and is no failure here.
	[[nodiscard]] bool HasFailures () const;
	// Bytes-weighted, 0 to 1.
	[[nodiscard]] float GetProgress () const;
	// Affects only work not yet issued (decision 19).
	void SetPriority (ELoadPriority Priority);
	void Release ();
	void Cancel ();
	// Escalates, then PumpUntil(this complete) (§8.11): true when complete, false at the timeout (negative: none) or when
	// nothing can complete it. On a request that is not complete, outside a loading phase, it is a synchronous load in
	// gameplay: counted, and LOAD002 once per place, which is where the request was made.
	bool WaitUntilComplete (double TimeoutSeconds = -1.0);
	// The ids requested, in request order: a request for primary assets has theirs first, then their bundles' members, which it
	// knows once the catalog's initial scan is complete.
	[[nodiscard]] uint32 GetNum () const;
	[[nodiscard]] SAssetId64 GetId (uint32 Index = 0u) const;
	// Main thread: the slot of the Index-th id (invalid when out of range or released).
	[[nodiscard]] HAsset GetSlot (uint32 Index = 0u) const;
	// Main thread: a strong typed handle (decision 51's check).
	template <typename T>
	[[nodiscard]] TAssetPtr<T> Get (uint32 Index = 0u) const { return TAssetPtr<T>::FromSlot(GetSlot(Index)); }
	// Runs once, inside the full Pump in the frame the request completes (at once in the next Pump when complete now). One that
	// has not run when its request ends is dropped, as the last thing the request does: it may own this handle.
	void OnComplete (TUniqueFunction<void (CStreamableHandle&)> Callback);
	// "MyGame.cpp:142": the requester's location (empty in Release).
	[[nodiscard]] FStringView GetDebugName () const;
	// One request over everything Handles hold now, in their order: the same slots (a transient's too), with the closures that
	// still load, and what of a handle was not resolved yet. The handles keep their own requests, and a later change of one of
	// them does not change this one.
	[[nodiscard]] static CStreamableHandle Combine (std::span<CStreamableHandle> Handles);

private:
	friend class CStreamableManager;
	uint32 Index = 0u;
	uint32 Generation = 0u;
};

static_assert(sizeof(CStreamableHandle) == 8u);

/**
 * A loading phase (§8.11), RAII: requests issued inside it are batched, and its end waits (one PumpUntil, escalated) for
 * every one of them. Synchronous loads inside a phase are not gameplay sync loads. Move-only.
 */
class FRT_CORE_API SLoadingPhaseScope
{
public:
	SLoadingPhaseScope () noexcept = default;
	SLoadingPhaseScope (SLoadingPhaseScope&& Other) noexcept;
	SLoadingPhaseScope& operator= (SLoadingPhaseScope&& Other) noexcept;
	// End().
	~SLoadingPhaseScope ();

	SLoadingPhaseScope (const SLoadingPhaseScope&) = delete;
	SLoadingPhaseScope& operator= (const SLoadingPhaseScope&) = delete;

	// Waits for the phase's requests and closes it; idempotent. False when the wait timed out or could not progress.
	bool End (double TimeoutSeconds = -1.0);
	// Out of line like every member (the out-of-line rule): game code holds scopes, so no field offset is compiled in.
	[[nodiscard]] bool IsActive () const noexcept;

private:
	friend class CStreamableManager;
	CStreamableManager* Manager = nullptr;
	uint32 Phase = 0u;
};

// The loading phases that have ended and held a request (CEngineAccess::GetLoadingPhaseTotals). Not module ABI.
struct SLoadingPhaseTotals
{
	uint32 Count = 0u;
	double Seconds = 0.0;         // from each one's begin to the end of its wait
	std::vector<FString> Names;   // each once, in the order they first ended
};

/**
 * The GPU pools' settings (M8 decision 35), read once by the asset stage from [Assets] (code defaults; documented in
 * Docs/Assets.md) and handed by the renderer to the GpuTextures pool at attach (CGpuTexturePool::Attach): the per-frame
 * upload budget in tight RGBA8 bytes (at least one texture a frame), the fixed GPU total of every mode until M13 (decision
 * 8), the textures' share of it, and the DirectStorage staging size, which the total gives up first. The pool's budget is
 * (DeterministicGpuBudgetMB - IoStagingMB) * GpuTextureShare; ComputeGpuPoolBudgets below is the split of that total
 * between the GPU pools (M9a decision 24). Not module ABI.
 */
struct SGpuResidencyDesc
{
	uint32 UploadBudgetMB = 96u;              // [Assets] UploadBudgetMB
	uint32 DeterministicGpuBudgetMB = 2048u;  // [Assets] DeterministicGpuBudgetMB
	float GpuTextureShare = 0.7f;             // [Assets] GpuTextureShare
	uint32 IoStagingMB = 128u;                // [Assets] IoStagingMB
	uint32 BlasBuildsPerFrame = 16u;          // [Assets] BlasBuildsPerFrame: BLAS builds per Update through the GpuGeometry
	                                          // pool's FIFO; 0 = unlimited (M9b decision 16)
};

// The GPU pools' budgets in bytes (M9a decision 24): what ComputeGpuPoolBudgets gives the GpuTextures and GpuGeometry
// pools. Not module ABI.
struct SGpuPoolBudgets
{
	uint64 Textures = 0u;
	uint64 Geometry = 0u;
};

/**
 * The one split of the GPU total between the GPU pools (M9a decision 24; until M13 the total is DeterministicGpuBudgetMB
 * in every mode, M8 decision 8): the total is DeterministicGpuBudgetMB - IoStagingMB (0 when the staging takes it all);
 * Textures is GpuTextureShare of it rounded to whole KiB (M8's rule, so 0.7 of 1920 MB is 1344 MB exactly although 0.7f is
 * not), at most the total; Geometry is the rest, so the two sum to the total exactly (576 MB at the defaults). Pure. M13
 * changes this one function.
 */
[[nodiscard]] FRT_CORE_API SGpuPoolBudgets ComputeGpuPoolBudgets (const SGpuResidencyDesc& Desc) noexcept;

/**
 * What a manager is built over (decision 2: tests inject fakes). Catalog, Dispatcher and WorkerPool are required and
 * outlive the manager. BuildProvider: dev hosts' build service, null in Release and in cooked mode. AssetTypes: where
 * slot types find their IAssetType (SAssetTypeEntry::Runtime); null: CAssetTypeRegistry::Get(). WorkerPool runs the
 * decode tasks and its completion event is the wait (decision 53). MainThreadId: platform::GetCurrentThreadId() of the
 * owner; 0: the constructing thread. ModuleSet and GlobalSet: the stage's sets (the barrier clears ModuleSet; Debug
 * asserts GlobalSet holds nothing requested from a released image).
 */
struct SStreamableDesc
{
	ICatalog* Catalog = nullptr;
	CIoDispatcher* Dispatcher = nullptr;
	IBuildProvider* BuildProvider = nullptr;
	const CAssetTypeRegistry* AssetTypes = nullptr;
	jobs::CWorkerPool* WorkerPool = nullptr;
	CAssetHeap* Heap = nullptr;                          // null: CAssetHeap::Get()
	uint64 MainThreadId = 0u;
	CLoadSet* ModuleSet = nullptr;
	CLoadSet* GlobalSet = nullptr;
	uint64 CpuDataBudgetBytes = 512ull * 1024u * 1024u;  // [Assets] CpuDataBudgetMB
	double FinalizeBudgetMs = 2.0;                       // [Assets] FinalizeBudgetMs
	uint32 SoftCacheMinFrames = 120u;                    // [Assets] SoftCacheMinFrames
	ESyncLoadPolicy SyncLoadPolicy = ESyncLoadPolicy::Count;
	SGpuResidencyDesc Gpu;                               // the GPU pools' [Assets] settings (M8 decision 35)
};

class FRT_CORE_API CStreamableManager final
{
public:
	explicit CStreamableManager (const SStreamableDesc& Desc);
	// After CEngineAccess::UnloadAll (CAssetStage::ShutDown): asserts no request is open and no work in flight.
	~CStreamableManager ();

	CStreamableManager (const CStreamableManager&) = delete;
	CStreamableManager& operator= (const CStreamableManager&) = delete;

	// Main thread. Resolves, pins the hard closure at admission (decision 20) and issues one I/O batch for the request's
	// new reads. Null ids are skipped; an empty request is a completed handle.
	CStreamableHandle Request (std::span<const SAssetId64> Ids, ELoadPriority Priority = ELoadPriority::Normal,
		std::source_location Where = std::source_location::current());

	template <typename T>
	CStreamableHandle Request (const TSoftAssetRef<T>& Ref, ELoadPriority Priority = ELoadPriority::Normal,
		std::source_location Where = std::source_location::current())
	{
		const SAssetId64 id = Ref.Id;
		return Request(std::span<const SAssetId64>(&id, 1u), Priority, Where);
	}

	// Explicit, accounted synchronous load (§8.11): Request at High, then one PumpUntil. The payload when Ready, the
	// Failed placeholder after a failure; empty for a null reference or another type.
	template <typename T>
	TAssetPtr<T> LoadNow (const TSoftAssetRef<T>& Ref, std::source_location Where = std::source_location::current())
	{
		return TAssetPtr<T>::FromSlot(LoadNowSlot(Ref.Id, Where));
	}
	// LoadNow's untyped half: the slot, kept loaded only until the next full Pump unless the caller takes a ref.
	HAsset LoadNowSlot (SAssetId64 Id, std::source_location Where = std::source_location::current());

	// Main thread, no I/O: a strong handle when resident or soft-cached.
	template <typename T>
	TAssetPtr<T> TryGet (const TSoftAssetRef<T>& Ref) const
	{
		return TAssetPtr<T>::FromSlot(detail::FindResident(Ref.Id));
	}

	// The one blocking primitive (see the comment above). True when Done() holds; false at the timeout (negative: none)
	// or when nothing can change Done() ("[assets] wait cannot progress", logged once with DumpLoaded).
	bool PumpUntil (TFunctionRef<bool ()> Done, double TimeoutSeconds = -1.0, EPumpScope Scope = EPumpScope::Wait);
	// Nothing queued, building, reading, decoding, unpublished or reloading, and every registered pool idle.
	[[nodiscard]] bool IsIdle () const;
	// What the last full Pump published, in order; valid until the next full Pump.
	[[nodiscard]] std::span<const SStreamableChange> GetChanges () const;
	[[nodiscard]] SLoadingPhaseScope BeginLoadingPhase (FStringView Name, std::source_location Where = std::source_location::current());
	[[nodiscard]] bool IsInLoadingPhase () const;
	[[nodiscard]] bool IsDeterministic () const;
	[[nodiscard]] SStreamingStats GetStats () const;
	[[nodiscard]] const ICatalog& GetCatalog () const;
	// What the manager was built over (its settings; CRenderer::AttachAssets hands Gpu to the GpuTextures pool).
	[[nodiscard]] const SStreamableDesc& GetDesc () const;
	// The catalog's initial-scan state (decision 52): what the hosts' PumpUntil before BuildWorld waits for.
	[[nodiscard]] bool IsInitialScanComplete () const;
	// Which handles, sets and owners hold Id's slot, since which frame, appended to Out.
	void ExplainResidency (SAssetId64 Id, FString& Out) const;
	// Every slot with its state, counts, bytes and first requester, appended to Out.
	void DumpLoaded (FString& Out) const;

	/**
	 * The engine's operations (decision 2). Only CAssetStage, the renderer and Core-Test's fixture construct one:
	 *   CStreamableManager::CEngineAccess(Manager).Pump(Params);
	 */
	class FRT_CORE_API CEngineAccess
	{
	public:
		// The full CPU Pump (§8.4's ten steps), once per frame from CEngine::BeginFrame after input.
		void Pump (const SPumpParams& Params);
		// [Automation] DeterministicStreaming (§8.10): issue-ordered publication LatencyFrames after the request frame.
		void SetDeterministic (bool bEnabled, uint32 LatencyFrames = 0u);
		void SetSyncLoadPolicy (ESyncLoadPolicy Policy);
		// The loading phases so far: with SStreamingStats::SyncLoadsInGameplay, what a run says about its synchronous loads.
		[[nodiscard]] SLoadingPhaseTotals GetLoadingPhaseTotals () const;
		// The GPU residency tick at Textures.Update's position in CGpuScene::Update (decision 40): every registered pool's
		// TickGpu (the GpuTextures pool's, M8 decision 5; CpuData's is empty).
		void TickGpu (graphics::CRenderContext& Context);
		void RegisterPool (IResidencyPool& Pool);
		void UnregisterPool (IResidencyPool& Pool);
#if FRT_WITH_DEV_TOOLS
		// Dev seam for tests and the smoke (M8 decision 49), the one pressure sequence of every pool (M9b decision 5):
		// Pool.Trim(Bytes, Reason) first - a GPU pool's release of its own copies of loaded (Ready or Cached) slots (none
		// before M9b's GpuGeometry LRU), CpuData's own walk - then the manager's eviction walk over Pool's Cached slots, in
		// §8.7's order (EvictionOrder.h), until Bytes are freed in all (~0ull with Budget: every Cached slot of the pool);
		// returns the bytes freed. Reason goes to Pool.Trim as given, so it is the pool's: with ETrimReason::Shutdown,
		// CpuData's Trim takes every Cached slot whatever Bytes says. Each eviction is a real slot unload. Main thread,
		// outside Finalize, Unload and the pool ticks.
		uint64 TrimPool (IResidencyPool& Pool, uint64 Bytes, ETrimReason Reason);
#endif
		// The renderer's device for the I/O backend (decision 10): forwarded to the dispatcher's backend; null detaches.
		void AttachGpuDevice (void* NativeDevice);
		// The manager's I/O dispatcher, the one door to the I/O backend: the GpuTextures pool issues its GPU writes through
		// it (CIoDispatcher::IssueGpuWrites; M8 decision 3).
		[[nodiscard]] CIoDispatcher& GetIoDispatcher () const;

		// §6.7's resume after a module load (decision 24): Unbound slots re-finalize, rebuild or stay Unbound with
		// LOAD001; remembered loads are re-issued; then the dirty-documents hook runs. The requests for primary assets and
		// queries made since the module went read the catalog here, so a dev host calls it once the registry has gathered the
		// records of the types that changed (CAssetRegistry::WaitUntilSettled).
		void OnModuleLoaded ();
		// K6: re-runs the transient build of every dirty document after a module load (decision 25).
		void SetDirtyDocumentsHook (TUniqueFunction<void ()> Hook);

		/**
		 * §8.14 for engine use and tests (CAssetManager::RegisterTransient<T> is the public, typed form over this one; M9a
		 * decision 34): a slot of AssetType/Type whose chunks are already in memory (Chunks: raw bytes, Header first), decoded
		 * and finalized by its type like a read one, without I/O; identity derived from Identity (MakeDerivedGuid), never
		 * cooked, and never found by an id lookup (transients stay out of the slot table's id map). A registration identical to
		 * one still held - the same identity, asset and reflected type, chunk bytes and imports - gets a new handle to that slot
		 * (M9b decision 19: the manager's one transient index; a Now registration only once the slot is Ready or Failed, or
		 * while a module reload is loading it again, which it then finishes); any other gets a slot of its own. Chunks are
		 * handed over: the slot keeps them for its life (its payload may adopt them, and a later registration is compared with
		 * them), so the caller never writes them afterwards. Imports: its hard dependencies by slot (STransientImport), each
		 * pinned with a private ref until it unloads. Publish: Pump (M6's form: its request walks each import's closure as a
		 * request's walk does, so a wait on the handle finalizes them too; one that shares a slot still loading pins that slot's
		 * closure as it stands) or Now (Ready, or Failed, on return; main thread, never nested in Finalize, Unload, a pool tick
		 * or a registry callback). The handle holds it; once nothing does, the next Pump frees it, Ready or Failed (never
		 * Cached: nothing could find it again), and its imports' private refs go with it. After a module reload that brings its
		 * type back with the same schema it loads again in its slot, from these chunks; with another schema it stays Unbound,
		 * with one LOAD001. Where: the place the handle's request is named by (CStreamableHandle::GetDebugName, and
		 * ExplainResidency's line for an import the request still pins), and a new slot's first requester.
		 */
		CStreamableHandle RegisterTransient (const SDerivedIdentity& Identity, EAssetTypeIndex AssetType, reflect::TypeId Type,
			std::span<const SAssetHeapBlock> Chunks, std::span<const STransientImport> Imports = {},
			ETransientPublish Publish = ETransientPublish::Pump, ELoadPriority Priority = ELoadPriority::High,
			std::source_location Where = std::source_location::current());

		// CAssetStage::ShutDown (decision 50): the leak report - one line per slot a public ref still holds, with its
		// debug name and first requester - appended to Out; returns the number of leaked refs.
		uint32 ReportLeaks (FString& Out) const;
		// Unloads every remaining slot (Ready, Cached, Loading placeholders), dependents before their hard dependencies,
		// through each type's Unload; returns how many.
		uint32 UnloadAll ();

	private:
		friend class frt::CAssetStage;
		friend class frt::graphics::CRenderer;
		friend class frt::test::CStreamableTestAccess;

		explicit CEngineAccess (CStreamableManager& InManager) noexcept
			: Manager(InManager)
		{}

		CStreamableManager& Manager;
	};

	struct SImpl;

private:
	friend class CStreamableHandle;
	friend class SLoadingPhaseScope;
	std::unique_ptr<SImpl> Impl;
};
}
