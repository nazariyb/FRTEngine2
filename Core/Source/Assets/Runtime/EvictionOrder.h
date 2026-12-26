#pragma once

#include "CoreTypes.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/Priorities.h"


/**
 * The one eviction order and the one over-budget test (AssetManager-Design §8.7; M9b decisions 5 and 7). Engine-only, not
 * module ABI: no game-visible header includes it.
 *
 * Every release under budget pressure ranks its candidates by SEvictionRank and takes them lowest first, by EvictsBefore:
 * the least wanted (load priority), the longest unused (last used), the cheapest to load again (cost), then the id, then the
 * slot's index and generation, so the order is a function of frames and data only and never of where a candidate sits.
 * The manager's walk over a pool's Cached slots (CStreamableManager::SImpl::EvictCachedOf, CpuDataPool.cpp) sorts through
 * it, and so does each GPU pool's release of its own copies of loaded (Ready or Cached) slots, which leaves each slot as
 * it was: the GpuGeometry pool's LRU over kept buffers (M9b), the GpuTextures pool's high mips (M13). Nothing else orders
 * evictions. The slot keys decide only between two candidates of one Id64, which only two transients registered apart can
 * share (M9b decision 19); Cached slots' ids are unique.
 *
 * IsOverBudget is the one test of "over budget", used by the manager's eviction and admission, the pools' own releases and
 * the GPU scene's pressure override (M9b decision 7).
 */
namespace frt::assets
{
// One candidate's place in the order: its slot's (or, for a GPU pool's own copy, its owner slot's) keys.
struct SEvictionRank
{
	ELoadPriority Priority = ELoadPriority::Background;   // the load priority (a GPU use carries none: Background)
	uint64 LastUsed = 0u;                                 // the slot's last-used frame, or a kept copy's kept tick: the smaller goes first
	uint64 Cost = 0u;                                     // what loading or writing it again costs, in bytes (IAssetType::GetReloadCost; a kept copy's charge)
	uint64 Id = 0u;                                       // the slot's SAssetId64 value
	uint32 SlotIndex = 0u;                                // the slot's HAsset, last: only two transients registered apart share an Id64
	uint32 SlotGeneration = 0u;
};


// Whether A is evicted before B: priority, then last used (oldest first), then cost (smallest first), then id, then slot
// index and generation, each ascending. A strict weak order (equal ranks: neither before the other).
[[nodiscard]] inline bool EvictsBefore (const SEvictionRank& A, const SEvictionRank& B) noexcept
{
	if (A.Priority != B.Priority)
	{
		return A.Priority < B.Priority;
	}
	if (A.LastUsed != B.LastUsed)
	{
		return A.LastUsed < B.LastUsed;
	}
	if (A.Cost != B.Cost)
	{
		return A.Cost < B.Cost;
	}
	if (A.Id != B.Id)
	{
		return A.Id < B.Id;
	}
	if (A.SlotIndex != B.SlotIndex)
	{
		return A.SlotIndex < B.SlotIndex;
	}
	return A.SlotGeneration < B.SlotGeneration;
}

// Pool's resident bytes are above its budget.
[[nodiscard]] inline bool IsOverBudget (const IResidencyPool& Pool) noexcept
{
	return Pool.GetResidentBytes() > Pool.GetBudgetBytes();
}
}
