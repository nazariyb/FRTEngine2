#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Functional/FunctionRef.h"


namespace frt::memory
{
class CMemoryPool;
}


/**
 * The CpuData residency pool (AssetManager-Design §8.7, §8.10, §8.11; M6 decisions 20, 23, 38; piece G6): the budget of
 * data assets, tables and raw files - every slot whose type names it (IAssetType::GetPool) or names no pool at all. The
 * streamable manager owns one, made from SStreamableDesc's CpuDataBudgetBytes and SoftCacheMinFrames and registered as its
 * first pool (CAssetStage owns the manager, so it owns the pool too, decision 50); GetCpuDataPool hands it to the stage
 * (SetDataTypesPool) and to tests. Engine-internal: no game-visible header includes this one.
 *
 * Charges (M9a decision 23). Every slot, whatever its pool, is charged, when it publishes, with its CPU bytes: the TLSF
 * bytes its Finalize calls allocated (the primary CMemoryPool's allocated-bytes counter around them) plus the CAssetHeap
 * bytes its decode output said the payload keeps (SDecodeOutput::ResidentBytes); a reload's swap replaces the charge, an
 * unload, an eviction and the barrier's ReleaseImage drop it. The charge lives in the slot table's ResidentBytes column
 * CpuDataPoolColumn. The pool keeps two sums: GetChargedBytes, every slot's (the honest CPU total the hosts print), and
 * GetResidentBytes, only the slots whose pool is this one (IAssetType::GetPool null) - the input of the budget, eviction
 * and admission below, so bytes CpuData cannot evict (a GPU pool's slots' CPU copies) never hold a CpuData request or
 * flush its soft cache. Whether a charge counts as resident is decided when it is made and kept with it
 * (SSlotLoad::bResidentCharge), so dropping it takes off exactly what was added.
 *
 * The soft cache and eviction. A Cached slot (Ready, no counts, §8.7) stays until the pool needs its bytes: a trim evicts
 * Cached slots in the order (load priority, last-used frame, reload cost, id) - the least wanted, the longest unused, the
 * cheapest to load again first (Boer GPG1 1.7; McAnlis GPG7) - so the order is a function of frames and data only, the
 * same in every deterministic run. Opportunistic trims evict only slots unused for SoftCacheMinFrames; budget pressure and
 * the high-water mark override it. The walk is the manager's, one for every pool (M8 decision 49:
 * CStreamableManager::SImpl::EvictCachedOf); Trim runs it over this pool's slots.
 *
 * TickCpu (the full Pump's step 8): the high-water trim, when the watched TLSF pool passed its mark since the last tick (its
 * callback only notes it, so nothing is evicted inside an allocation and raw payload pointers stay valid until the full
 * Pump, §8.3). Then the manager, as for every pool, evicts this pool's Cached slots while it is over budget, and admits the
 * requests admission control held back once no pool is over budget (decision 49).
 *
 * Admission (decision 20; M8 decision 49): a Background or Normal request waits while the pool of any of its entries is
 * over budget (its resident bytes above the budget) - this one, for the slots it charges - taking no pins, so it never
 * blocks the eviction that would admit it; High and Critical are admitted at once, the overrun logged once per request;
 * every wait escalates what it waits for to High.
 *
 * Main thread, like the manager.
 */
namespace frt::assets
{
// The slot table's ResidentBytes column the CpuData pool charges (SlotTable.h: CpuData, GpuTextures, GpuGeometry, Audio).
inline constexpr uint32 CpuDataPoolColumn = 0u;

// §8.7's TLSF high-water mark: 90% of the engine's 2 GB arena (CEngine's primary CMemoryPool).
inline constexpr uint64 CpuDataHighWaterBytes = 2ull * 1024u * 1024u * 1024u / 10u * 9u;

class FRT_CORE_API CCpuDataPool final : public IResidencyPool
{
public:
	CCpuDataPool (CStreamableManager::SImpl& InManager, uint64 InBudgetBytes, uint32 InSoftCacheMinFrames) noexcept;
	// Stops watching its TLSF pool.
	~CCpuDataPool () override;

	CCpuDataPool (const CCpuDataPool&) = delete;
	CCpuDataPool& operator= (const CCpuDataPool&) = delete;

	// ---- IResidencyPool ----
	[[nodiscard]] FStringLiteral GetName () const override;
	[[nodiscard]] uint64 GetBudgetBytes () const override;
	// The charges of the slots whose pool is this one (see Charges above): what the budget, eviction and admission act on.
	[[nodiscard]] uint64 GetResidentBytes () const override;
	void TickCpu (const SResidencyContext& Context) override;
	// Evicts Cached slots in eviction order until BytesToFree are freed or none is left; Opportunistic skips slots used in
	// the last SoftCacheMinFrames frames, Shutdown evicts every one. Returns the bytes freed.
	uint64 Trim (uint64 BytesToFree, ETrimReason Reason) override;
	// No asynchronous work of its own.
	[[nodiscard]] bool IsIdle () const override;

	// [Assets] CpuDataBudgetMB in bytes; a change takes effect at the next admission check and TickCpu.
	void SetBudgetBytes (uint64 Bytes) noexcept;
	[[nodiscard]] bool IsOverBudget () const noexcept;
	[[nodiscard]] uint32 GetSoftCacheMinFrames () const noexcept { return SoftCacheMinFrames; }

	// Slot's CPU charge becomes Bytes (0: none), counted in GetResidentBytes too when the slot's pool is this one. A slot the
	// manager keeps no load record of is not charged. Main thread.
	void Charge (HAsset Slot, uint64 Bytes);
	// Slot's CPU charge, whatever its pool.
	[[nodiscard]] uint64 GetCharge (HAsset Slot) const noexcept;
	// Every slot's CPU charge (M9a decision 23): GetResidentBytes plus the CPU bytes of other pools' slots.
	[[nodiscard]] uint64 GetChargedBytes () const noexcept { return ChargedBytes; }
	// The charges of the soft cache's slots that count in GetResidentBytes (what this pool's eviction can free).
	[[nodiscard]] uint64 GetSoftCacheBytes () const;
	[[nodiscard]] uint64 GetEvictionsTotal () const noexcept { return Evictions; }
	// The manager's eviction walk counts the slots it evicted from this pool (GetEvictionsTotal). Main thread.
	void CountEvictions (uint64 Count) noexcept { Evictions += Count; }

	/**
	 * Watches Pool's allocated bytes: when an allocation takes them to ThresholdBytes or more (CpuDataHighWaterBytes in the
	 * engine), the next TickCpu trims Cached slots, before the budget trim, until the count is below the mark again or the
	 * soft cache is empty. The callback only notes it. Null stops watching. Pool must outlive the watch (the destructor
	 * stops it); one CMemoryPool has one high-water callback, so nothing else may set one on it.
	 */
	void WatchHighWater (memory::CMemoryPool* Pool, uint64 ThresholdBytes);
	[[nodiscard]] bool IsHighWaterPending () const noexcept { return bHighWater; }

private:
	static void OnHighWater (memory::CMemoryPool& Pool, uint64 AllocatedBytes, void* Context);

	CStreamableManager::SImpl& Manager;
	uint64 BudgetBytes = 0u;
	uint64 ResidentBytes = 0u;   // the charges that count as resident
	uint64 ChargedBytes = 0u;    // every charge
	uint32 SoftCacheMinFrames = 0u;
	uint64 Evictions = 0u;
	memory::CMemoryPool* Watched = nullptr;
	uint64 HighWaterBytes = 0u;
	bool bHighWater = false;
};

// The manager's CpuData pool (main thread): what the asset stage gives SetDataTypesPool, and what tests trim and watch.
[[nodiscard]] FRT_CORE_API CCpuDataPool& GetCpuDataPool (CStreamableManager& Manager);
}
