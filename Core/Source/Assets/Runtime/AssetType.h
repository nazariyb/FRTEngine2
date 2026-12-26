#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetTypes.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Containers/String.h"
#include "Engine/GameTypes.h"
#include "Reflect/TypeDesc.h"


namespace frt::graphics
{
class CRenderContext;
}


namespace frt::reflect
{
struct SRegisterContext;
}


/**
 * How an asset type loads (AssetManager-Design §8.5, §8.7, §8.9; M6 decisions 2, 14, 22, 23): IAssetType decodes on a
 * worker, finalizes and unloads on the main thread and names its placeholders and its residency pool; IResidencyPool owns
 * a memory class's budget and evictions. Core's types implement them (Assets/Types/: data assets, tables and raw files in
 * M6; textures M8, meshes and models M9a), registered as SAssetTypeInfo::Runtime.
 *
 * Module ABI from v10 (M9a decision 7; Engine/GameModule.h): IAssetType's vtable as built in M9a (~IAssetType, GetInfo,
 * Decode, Finalize, Unload, GetPlaceholder, GetPool, GetReloadCost) and the layouts it passes - EPlaceholder, EDecodeResult,
 * EFinalizeResult, ETrimReason, SIssueOrder, SDecodeInput, SDecodeOutput, SFinalizeContext (with its function pointers),
 * SUnloadContext, SResidencyContext, SAssetTypeInfo with EAssetRole and EReloadPolicy, and Assets/Runtime/AssetHeap.h's
 * SAssetHeapBlock, SAssetHeapTag, EAssetHeapClass and CAssetHeap::Allocate - are pinned by
 * Core-Test/Engine/GameModuleAbiTest.cpp. The rule: IAssetType is frozen at v10 (a new virtual Core calls needs a bump);
 * the contexts grow only by appending members a game type may ignore. IResidencyPool, ITexturePool and IGeometryPool are
 * implemented and called by Core only and are not module ABI: a game asset type's GetPool() answers null, so its slots
 * are CpuData (the registrar refuses one that answers non-null), and a game reaches GPU data only by importing Core's
 * frt.Texture and frt.Mesh assets.
 *
 * The pipeline around these calls (G6's CStreamableManager): the dispatcher reads a slot's chunks into CAssetHeap blocks;
 * a worker task decompresses zstd chunks and, in Debug and Development, checks each chunk's raw hash (decision 14: the
 * decoder is the one decompression site), then calls Decode with the raw bytes; the main thread calls Finalize once the
 * hard dependencies are Ready or Failed, again after each Continue, and Unload when the slot goes.
 *
 * Threads (§8.8): Decode is pure - no TLSF, TArray, TRefShared, slot column, I/O, request or wait; std containers,
 * FString and CAssetHeap only. Finalize, Unload, GetPlaceholder and the pool ticks run on the main thread and never wait
 * (a LoadNow from inside one asserts).
 */
namespace frt::assets
{
class IResidencyPool;

enum class EPlaceholder : uint8
{
	Loading,
	Failed,
};

enum class EDecodeResult : uint8
{
	Ok,
	Failed,   // SDecodeOutput::ErrorCode and ErrorText say why (LOAD001; LOAD004 for an import outside the table)
};

enum class EFinalizeResult : uint8
{
	Done,       // published: the payload is InOutPayload
	Continue,   // more steps: called again in a later Pump, under the same budget (large tables)
	Failed,     // SFinalizeContext::ErrorCode and ErrorText say why
};

// Why a pool trims (IResidencyPool::Trim).
enum class ETrimReason : uint8
{
	Budget,          // a request would exceed the budget: pressure overrides SoftCacheMinFrames
	HighWater,       // TLSF passed its high-water mark (90% of 2 GB): trims before an allocation can fail
	Opportunistic,   // idle trimming: only entries unused for SoftCacheMinFrames
	Shutdown,        // the stage's ShutDown: everything Cached
};


/**
 * A load's place in issue order (§8.10; M8 decision 7): the sequence of the request whose closure walk reached it first
 * or lowest, then (entry index << 32) | the walk's post-order index, compared lexicographically, so dependencies order
 * before owners. Every claim is its own request, so a pool that keeps what it is given in this order keeps first-claim
 * order (the GpuTextures pool's upload queue). Not module ABI.
 */
struct SIssueOrder
{
	uint64 Request = ~0ull;
	uint64 Local = ~0ull;

	constexpr auto operator<=> (const SIssueOrder&) const noexcept = default;
};


// Decode's input: a slot's chunks as raw bytes (decompressed and checked by the pipeline), Header first.
struct SDecodeInput
{
	HAsset Slot;
	SAssetId64 Id;
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
	reflect::TypeId Type = reflect::InvalidTypeId;
	reflect::TypeId RowType = reflect::InvalidTypeId;   // a table's (SCatalogEntry::RowType)
	std::span<const SAssetHeapBlock> Chunks;            // raw bytes in chunk-index order; each block exactly its chunk
	CAssetHeap* Heap = nullptr;                         // where Decode allocates; never null
	SAssetHeapTag Tag;                                  // the tag Decode's blocks carry (its slot's asset type and set)
};


/**
 * Decode's output, a message from a worker to the main thread: CAssetHeap blocks and plain numbers. Blocks are what
 * Finalize builds from or adopts - the decoded bytes, a worker-built payload (bWorkerConstructible types build it here,
 * bulk arrays as spans over a block), a table's row block. Values carries type-specific small numbers (a row count, an
 * import-table offset). ResidentBytes: what the payload will hold in these blocks (the CpuData pool's charge besides the
 * TLSF delta it measures around Finalize).
 */
struct SDecodeOutput
{
	std::vector<SAssetHeapBlock> Blocks;
	void* WorkerPayload = nullptr;   // a payload Decode built inside Blocks[0] (bWorkerConstructible), else null
	uint64 Values[4] = {};
	uint64 ResidentBytes = 0u;
	uint32 ErrorCode = 0u;
	FString ErrorText;
};


/**
 * What Finalize may use and report (main thread). Step counts the calls before this one for this load (Continue); with
 * bDeterministic the type takes fixed steps and ignores time (§8.10), otherwise it returns Continue once the platform
 * clock passes DeadlineSeconds (0: no deadline). ResolveId maps an import as authored (a GUID and sub-id from the cooked
 * import table) to its canonical SAssetId64 through the catalog's alias index (decision 22); FindSlot gives the slot of a
 * canonical id the load pinned (a hard dependency, Ready or Failed), or an invalid handle; for a transient
 * (CStreamableManager::CEngineAccess::RegisterTransient, M9a decision 34) it gives each import's slot by its authored id
 * whatever that slot's state, so the type decides what a Failed or still-loading import means. ErrorCode and ErrorText
 * report a Failed result.
 *
 * A payload that keeps a handle FindSlot gave (a model's mesh and materials) names that slot: the manager records the
 * slots each Finalize took, and a Cached owner whose recorded slot went is not revived in place but loads again in its
 * own slot, Finalize running again and ContentVersion + 1 (M9a decision 2); an owner whose payload names only ids
 * revives with no Finalize.
 *
 * Owner (M8 decision 19): the live slot the payload is for - a reload's shadow, a hidden slot of its own, finalizes for the
 * slot it swaps into, so a type that keys state outside the payload (the GpuTextures pool, by HAsset) keys it by Owner;
 * equal to Slot for every other load. IssueOrder (decision 7): the load's place in issue order, which a pool that keeps
 * what it is given in order (the GpuTextures pool's upload queue) keeps.
 */
struct SFinalizeContext
{
	HAsset Slot;
	HAsset Owner;
	SIssueOrder IssueOrder;
	SAssetId64 Id;
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
	reflect::TypeId Type = reflect::InvalidTypeId;
	reflect::TypeId RowType = reflect::InvalidTypeId;
	uint32 Step = 0u;
	bool bDeterministic = false;
	double DeadlineSeconds = 0.0;

	void* Manager = nullptr;
	SAssetId64 (*ResolveIdFn)(void* Manager, const SAssetId& Authored) = nullptr;
	HAsset (*FindSlotFn)(void* Manager, SAssetId64 Canonical) = nullptr;

	uint32 ErrorCode = 0u;
	FString ErrorText;

	// Invalid when the catalog does not know the import: the decoder keeps MakeAssetId64 of the authored id (a reference
	// that resolves to nothing); LOAD004 is an import index outside the cooked import table.
	[[nodiscard]] SAssetId64 ResolveId (const SAssetId& Authored) const
	{
		return ResolveIdFn != nullptr ? ResolveIdFn(Manager, Authored) : SAssetId64 {};
	}

	[[nodiscard]] HAsset FindSlot (SAssetId64 Canonical) const
	{
		return FindSlotFn != nullptr ? FindSlotFn(Manager, Canonical) : HAsset {};
	}
};


/**
 * Unload's context (main thread). bReleasingImage: the barrier's ReleaseImage step (§6.7) unloads a payload of a module
 * being released, with that module's code still mapped; bShutdown: CAssetStage::ShutDown unloads every remaining slot.
 * Owner (M8 decision 19): the live slot the payload was for - a reload's shadow's slot it would have swapped into, Slot for
 * every other - so an unload with Slot != Owner is a shadow's payload that was never swapped in (a newer change
 * superseded it, or it failed). bSwapped: the old payload of a reload's swap, unloaded with its own slot (Slot == Owner)
 * once the new payload took its place.
 */
struct SUnloadContext
{
	HAsset Slot;
	SAssetId64 Id;
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
	reflect::TypeId Type = reflect::InvalidTypeId;
	bool bReleasingImage = false;
	bool bShutdown = false;
	HAsset Owner;
	bool bSwapped = false;
};


// A pool tick's context (inside the CPU Pump, or the GPU tick inside the renderer's recording).
struct SResidencyContext
{
	uint64 Frame = 0u;
	bool bDeterministic = false;
	uint32 SoftCacheMinFrames = 120u;
};


class IAssetType
{
public:
	virtual ~IAssetType () = default;

	// The type as registered (its SAssetTypeInfo::Runtime is this object).
	[[nodiscard]] virtual const SAssetTypeInfo& GetInfo () const = 0;
	// Worker, pure (see the comment above).
	virtual EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const = 0;
	// Main thread: builds the payload into InOutPayload (or adopts In's worker-built one), resolving imports through Ctx.
	// Called again after Continue with the same In (moved back by the pipeline) and the InOutPayload it left.
	// The reload cutoff rests on it (M9a amendment G4): Finalize builds its payload from In's bytes and what Ctx answers
	// alone (ResolveId, FindSlot, the fixed columns of a slot FindSlot gave). So in a host with a build provider (dev) the
	// manager may drop a reload of an EReloadPolicy::SwapPayload type before it reads anything: when the rebuilt values are
	// stored ones (not a transient build's blocks in memory) equal by raw hash and size to those the payload was decoded
	// from, and its hard closure, ResolveId answers, type and worker-pool epoch are unchanged - such an equal-bytes rebuild
	// of a sub-asset reaches no Finalize and no replacement - unless the type's pool answers that its copy of the payload
	// is not current (IResidencyPool::IsCopyCurrent: a failed GPU write is retried). Any other reload finalizes again, so
	// Finalize may still be handed the bytes it was handed before. Anything else that should shape a payload (a setting, a
	// cvar, game state) reaches it as a build input, so its bytes change; a type whose payload copies data out of its
	// dependencies declares EReloadPolicy::RefinalizeDependents, whose reloads are never cut off.
	virtual EFinalizeResult Finalize (SFinalizeContext& Ctx, SDecodeOutput&& In, void*& InOutPayload) const = 0;
	// Main thread: destroys a payload Finalize made (with the type's code: a module's payloads unload before its image
	// goes, §6.7). A type with GPU objects never touches a device here: it tells its pool (the texture type:
	// ITexturePool::Remove, M8 decisions 4, 19), whose charge drops at once and whose GPU tick releases the resource
	// through CDevice::DeferRelease.
	virtual void Unload (void* Payload, SUnloadContext& Ctx) const = 0;
	/**
	 * Main thread: the payload a slot serves while loading or after a failure (§8.9, decision 23) for its reflected Type
	 * (a data asset's type's default instance) and RowType (a table's empty table): never null for a bound type. Taken
	 * when the slot is created, so Payload is valid before anyone can Get().
	 */
	[[nodiscard]] virtual const void* GetPlaceholder (
		EPlaceholder Kind,
		reflect::TypeId Type,
		reflect::TypeId RowType) const = 0;
	[[nodiscard]] virtual IResidencyPool* GetPool () const = 0;

	// The eviction tie-break (§8.7): what reloading the payload would cost, in bytes.
	[[nodiscard]] virtual uint64 GetReloadCost (const void* Payload) const
	{
		(void)Payload;
		return 0u;
	}
};


class IResidencyPool
{
public:
	virtual ~IResidencyPool () = default;

	[[nodiscard]] virtual FStringLiteral GetName () const = 0;   // "CpuData", "GpuTextures", "GpuGeometry"
	[[nodiscard]] virtual uint64 GetBudgetBytes () const = 0;
	// The bytes the pool charges: the input of its budget, eviction and admission. A GPU pool's are its slots' GPU bytes;
	// CpuData's are every slot's CPU bytes, a GPU pool's slots' included (M9a decision 23; one sum from M9b decision 9).
	[[nodiscard]] virtual uint64 GetResidentBytes () const = 0;

	/**
	 * Whether the pool's copy of Owner's payload (a GPU pool's resource, written from what its type's Finalize admitted)
	 * shows the payload Owner holds, or is on its way to: false from a failed write of that copy, or from a replacement that
	 * superseded it while it was still pending and was then dropped unpublished, until a newer copy is admitted. The
	 * manager's reload cutoff asks it (M9a amendment G4): a reload that would make the same payload is still the retry of
	 * an upload that failed. Main thread. A pool that keeps no copy of its own (CpuData) answers true.
	 */
	[[nodiscard]] virtual bool IsCopyCurrent (HAsset Owner) const
	{
		(void)Owner;
		return true;
	}

	// Inside the CPU Pump (step 8): the pool's own bookkeeping, and the first step of the one pressure sequence of every pool
	// (M9b decision 5): while it is over budget (assets::IsOverBudget, EvictionOrder.h) a GPU pool may release its own copies
	// of loaded (Ready or Cached) slots, lowest rank first by EvictsBefore - the GpuGeometry pool's kept buffers from M9b,
	// the GpuTextures pool's high mips in M13 - which leaves each slot as it was (a Cached one the manager's walk may then
	// evict). Eviction and admission are the manager's, for every pool (M8 decision 49): after this tick it evicts the
	// pool's Cached slots while GetResidentBytes() > GetBudgetBytes(), and it holds Background and Normal requests while the
	// pool of any of their entries is over budget. A pool's charge drops synchronously in its type's Unload, so an eviction
	// frees its bytes at once.
	virtual void TickCpu (const SResidencyContext& Context) = 0;

	// Inside the renderer's recording (decision 40), for every registered pool: a GPU pool's issue, writes and
	// publication (the GpuTextures pool, which the renderer registers, M8 decision 5); CpuData has none.
	virtual void TickGpu (const SResidencyContext& Context, graphics::CRenderContext& Render)
	{
		(void)Context;
		(void)Render;
	}

	// Frees up to BytesToFree under pressure, lowest rank first (EvictsBefore), and returns the bytes freed: a GPU pool
	// releases its own copies of loaded (Ready or Cached) slots as in TickCpu (0 where it keeps none to release), and
	// CpuData runs the manager's eviction walk over its Cached slots. The same pressure sequence as Pump step 8 (M9b
	// decision 5): CStreamableManager::CEngineAccess::TrimPool runs Trim first, then the manager's walk over the pool's
	// Cached slots for what Trim did not free.
	virtual uint64 Trim (uint64 BytesToFree, ETrimReason Reason) = 0;
	// No queued, in-flight or unpublished work (GPU reads, BLAS builds).
	[[nodiscard]] virtual bool IsIdle () const = 0;
};


/**
 * The registrar member SGameTypeRegistrar::AssetTypes (SAssetTypeRegistrar, Engine/GameTypes.h) for the module Context
 * names, in every configuration: from v10 MakeModuleAssetTypeRegistrar's (Assets/AssetTypes.h; M9a decision 8), which
 * registers a game asset type as its module's own. Context is kept by address until the module's registration returns.
 * Defined with the registrar's assembly (Engine/GameModule.cpp).
 */
[[nodiscard]] FRT_CORE_API SAssetTypeRegistrar MakeAssetTypeRegistrar (const reflect::SRegisterContext& Context);
SAssetTypeRegistrar MakeAssetTypeRegistrar (const reflect::SRegisterContext&& Context) = delete;
}
