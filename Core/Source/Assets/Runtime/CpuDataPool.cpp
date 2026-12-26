#include "Assets/Runtime/CpuDataPool.h"

#include <algorithm>
#include <optional>
#include <vector>

#include "Asserts.h"
#include "Assets/Runtime/EvictionOrder.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "Log/Log.h"
#include "Memory/MemoryPool.h"


// The CpuData pool (CpuDataPool.h; AssetManager-Design §8.7; M6 decisions 20, 38; piece G6) and the manager's side of every
// pool (M8 decision 49): charges, the one eviction walk, the step-8 evictions, admission's pool lookup and the high-water
// watch. Admission itself is the request table's (StreamableHandle.cpp), which asks FindOverBudgetPool.
namespace frt::assets
{
CCpuDataPool::CCpuDataPool (
	CStreamableManager::SImpl& InManager,
	uint64 InBudgetBytes,
	uint32 InSoftCacheMinFrames) noexcept
	: Manager(InManager)
	, BudgetBytes(InBudgetBytes)
	, SoftCacheMinFrames(InSoftCacheMinFrames)
{}

CCpuDataPool::~CCpuDataPool ()
{
	WatchHighWater(nullptr, 0u);
}

FStringLiteral CCpuDataPool::GetName () const
{
	return "CpuData";
}

uint64 CCpuDataPool::GetBudgetBytes () const
{
	return BudgetBytes;
}

uint64 CCpuDataPool::GetResidentBytes () const
{
	return ResidentBytes;
}

bool CCpuDataPool::IsIdle () const
{
	return true;
}

void CCpuDataPool::SetBudgetBytes (uint64 Bytes) noexcept
{
	BudgetBytes = Bytes;
}

bool CCpuDataPool::IsOverBudget () const noexcept
{
	return assets::IsOverBudget(*this);   // the one predicate (M9b decision 7)
}

void CCpuDataPool::Charge (HAsset Slot, uint64 Bytes)
{
	// M9a decision 23, M9b decision 9: every slot's CPU bytes, whatever its pool, in the column and in the one sum.
	CSlotTable& table = Manager.Table;
	if (Manager.LoadOf(Slot) == nullptr)
	{
		return;
	}
	const uint64 old = table.GetResidentBytes(Slot, CpuDataPoolColumn);
	frt_assert(ResidentBytes >= old);
	ResidentBytes = ResidentBytes - std::min(ResidentBytes, old) + Bytes;
	table.SetResidentBytes(Slot, CpuDataPoolColumn, Bytes);
}

uint64 CCpuDataPool::GetCharge (HAsset Slot) const noexcept
{
	return Manager.Table.GetResidentBytes(Slot, CpuDataPoolColumn);
}

uint64 CCpuDataPool::GetSoftCacheBytes () const
{
	// M9b decision 9: the charges of every Cached slot, whatever its pool.
	uint64 bytes = 0u;
	for (const uint32 index : Manager.CachedSlots)
	{
		bytes += GetCharge(Manager.Table.GetHandle(index));
	}
	return bytes;
}

void CCpuDataPool::NoteBudgetWalkEnded (TFunctionRef<uint64()> MeshBytes)
{
	if (!assets::IsOverBudget(*this))
	{
		bOverBudgetLogged = false;   // under budget: the next crossing logs again
		return;
	}
	if (bOverBudgetLogged)
	{
		return;
	}
	bOverBudgetLogged = true;
	constexpr double MiB = 1024.0 * 1024.0;
	log::Warning(
		log::Assets,
		"warning: CpuData is over its budget with nothing evictable ({:.1f} MiB held, of which meshes {:.1f} MiB): Background "
		"and Normal requests wait; raise [Assets] CpuDataBudgetMB",
		static_cast<double>(ResidentBytes) / MiB, static_cast<double>(MeshBytes()) / MiB);
}

void CCpuDataPool::WatchHighWater (memory::CMemoryPool* Pool, uint64 ThresholdBytes)
{
	if (Watched != nullptr)
	{
		Watched->SetHighWaterCallback(0u, nullptr);
	}
	Watched = Pool;
	HighWaterBytes = ThresholdBytes;
	bHighWater = false;
	if (Watched != nullptr)
	{
		Watched->SetHighWaterCallback(ThresholdBytes, &CCpuDataPool::OnHighWater, this);
	}
}

void CCpuDataPool::OnHighWater (memory::CMemoryPool& /*Pool*/, uint64 /*AllocatedBytes*/, void* Context)
{
	// Inside an allocation on the pool's owner thread: only noted. The next full Pump's CpuData tick trims, so no payload
	// goes while someone may hold a raw pointer into it (§8.3).
	static_cast<CCpuDataPool*>(Context)->bHighWater = true;
}

void CCpuDataPool::TickCpu (const SResidencyContext& /*Context*/)
{
	// §8.7: the high-water mark first. The budget's evictions and admission follow in the manager's step 8, as for every
	// pool (M8 decision 49).
	if (bHighWater)
	{
		bHighWater = false;
		const uint64 freed = Manager.EvictCachedOf(
			*this, [this] (uint64) { return Watched != nullptr && Watched->GetAllocatedBytes() >= HighWaterBytes; },
			ETrimReason::HighWater);
		log::Warning(
			log::Assets, "the TLSF pool passed its high-water mark ({} bytes): {} soft-cached byte(s) evicted",
			HighWaterBytes, freed);
	}
}

uint64 CCpuDataPool::Trim (uint64 BytesToFree, ETrimReason Reason)
{
	if (Reason == ETrimReason::Shutdown)
	{
		return Manager.EvictCachedOf(*this, [] (uint64) { return true; }, Reason);
	}
	return Manager.EvictCachedOf(*this, [BytesToFree] (uint64 Freed) { return Freed < BytesToFree; }, Reason);
}


// ---------------- The manager's side, every pool's ----------------

IResidencyPool* CStreamableManager::SImpl::PoolOf (const SSlotLoad& Load) const noexcept
{
	IResidencyPool* const pool = Load.Type != nullptr ? Load.Type->GetPool() : nullptr;
	return pool != nullptr ? pool : CpuPool.get();
}

void CStreamableManager::SImpl::ChargeSlot (HAsset Slot, const SSlotLoad& Load, uint64 Bytes)
{
	// M9a decision 23: every slot's CPU bytes, whatever its pool, all in the CpuData pool's resident bytes (M9b decision 9).
	// A GPU pool's own charge is its type's (the texture type sets its column itself).
	(void)Load;
	if (CpuPool != nullptr)
	{
		CpuPool->Charge(Slot, Bytes);
	}
}

uint64 CStreamableManager::SImpl::GetLoadBytes (const SSlotLoad& Load) noexcept
{
	// §8.7: the TLSF delta around Finalize plus the CAssetHeap blocks the payload keeps.
	return (Load.TlsfDelta > 0 ? static_cast<uint64>(Load.TlsfDelta) : 0u) + Load.HeapBytes;
}

bool CStreamableManager::SImpl::IsEvictable (HAsset Slot) const noexcept
{
	const SSlotLoad* load = LoadOf(Slot);
	return load != nullptr && Table.GetState(Slot) == EAssetState::Cached
		&& Table.GetCount(Slot, ESlotCount::Public) == 0u && Table.GetCount(Slot, ESlotCount::Private) == 0u
		&& Table.GetCount(Slot, ESlotCount::InFlight) == 0u;
}

uint64 CStreamableManager::SImpl::EvictCached (HAsset Slot, const IResidencyPool& Target)
{
	// A Cached slot holds no private refs (§8.7), so nothing else goes with it: unloaded (its type's Unload drops its pool's
	// charge; FreeSlotNow drops the CpuData one), Unloaded listed, freed. A later request loads it anew: Decode and Finalize
	// run again, so no pool keeps a revived slot Ready without what its pool held for it (a GPU texture's resource). The
	// bytes freed are the target's (M9b decision 10): a mesh evicted for CpuData's pressure frees its CPU charge there, and
	// its GPU bytes, which are not CpuData's, never end the walk early.
	const uint64 before = Target.GetResidentBytes();
	FreeSlotNow(Slot);
	const uint64 after = Target.GetResidentBytes();
	return before > after ? before - after : 0u;
}

uint64 CStreamableManager::SImpl::EvictCachedOf (
	IResidencyPool& Target,
	TFunctionRef<bool(uint64 Freed)> More,
	ETrimReason Reason,
	uint32* OutEvicted)
{
	// §8.7's order (EvictionOrder.h, M9b decision 5): the least wanted (load priority), the longest unused (last-used frame),
	// the cheapest to load again (reload cost) first; the id last, so that ties never depend on where a slot happens to sit
	// (Cached slots' ids are unique, so the slot keys after it never decide here).
	struct SVictim
	{
		HAsset Slot;
		SEvictionRank Rank;
	};
	// M9b decision 10: for CpuData's budget and its Trim the candidates are its own Cached slots and every other pool's whose
	// CPU charge keeps heap bytes (a mesh: its decode output keeps its streams), in the one order; a texture keeps none, so
	// it is never evicted for a few bytes. The high-water trim keeps to CpuData's own (its stop condition is the TLSF arena's
	// count, which a mesh's eviction is not shown to lower), and a GPU pool's walk to its own.
	const bool bCrossPool = CpuPool != nullptr && &Target == CpuPool.get() && Reason != ETrimReason::HighWater;
	const uint64 frame = CurrentFrame;
	std::vector<SVictim> victims;
	victims.reserve(CachedSlots.size());
	for (const uint32 index : CachedSlots)
	{
		const HAsset slot = Table.GetHandle(index);
		if (!IsEvictable(slot))
		{
			continue;
		}
		const IResidencyPool* const pool = PoolOf(Loads[index]);
		if (pool != &Target && !(bCrossPool && Loads[index].HeapBytes > 0u))
		{
			continue;
		}
		const uint64 lastUsed = Table.GetLastUsedFrame(slot);
		if (Reason == ETrimReason::Opportunistic && frame < lastUsed + Desc.SoftCacheMinFrames)
		{
			continue;   // used too recently for a trim nothing presses for
		}
		const SSlotLoad& load = Loads[index];
		const uint64 cost = load.Type != nullptr ? load.Type->GetReloadCost(Table.GetPayload(slot)) : 0u;
		victims.push_back(SVictim {
			slot,
			SEvictionRank { load.Priority, lastUsed, cost, Table.GetId64(slot).Value, slot.Index, slot.Generation }
		});
	}
	std::sort(
		victims.begin(), victims.end(),
		[] (const SVictim& A, const SVictim& B) { return EvictsBefore(A.Rank, B.Rank); });
	uint64 freed = 0u;
	uint32 evicted = 0u;
	for (const SVictim& victim : victims)
	{
		if (!More(freed))
		{
			break;
		}
		if (IsEvictable(victim.Slot))
		{
			freed += EvictCached(victim.Slot, Target);
			++evicted;
		}
	}
	if (CpuPool != nullptr && &Target == CpuPool.get())
	{
		CpuPool->CountEvictions(evicted);
	}
	if (OutEvicted != nullptr)
	{
		*OutEvicted = evicted;
	}
	return freed;
}

void CStreamableManager::SImpl::EvictOverBudget (IResidencyPool& Target)
{
	if (IsOverBudget(Target))
	{
		(void)EvictCachedOf(Target, [&Target] (uint64) { return IsOverBudget(Target); }, ETrimReason::Budget);
	}
	if (CpuPool != nullptr && &Target == CpuPool.get())
	{
		// M9b decision 12: CpuData still over budget once its walk evicted what it could - held CPU bytes, a mesh's included,
		// which no walk can evict - logs once per crossing; an under-budget Pump arms the line again. The meshes' share (other
		// pools' slots that keep heap bytes) is summed only for the line.
		CpuPool->NoteBudgetWalkEnded([this] ()
		{
			uint64 meshBytes = 0u;
			Table.ForEachLive([&] (HAsset Slot)
			{
				const SSlotLoad* const load = LoadOf(Slot);
				if (load != nullptr && load->HeapBytes > 0u && PoolOf(*load) != CpuPool.get())
				{
					meshBytes += CpuPool->GetCharge(Slot);
				}
			});
			return meshBytes;
		});
	}
}

bool CStreamableManager::SImpl::IsOverBudget (const IResidencyPool& Target) noexcept
{
	return assets::IsOverBudget(Target);   // the one predicate (M9b decision 7)
}

bool CStreamableManager::SImpl::IsAnyPoolOverBudget () const noexcept
{
	return std::any_of(
		Pools.begin(), Pools.end(), [] (const IResidencyPool* Registered) { return IsOverBudget(*Registered); });
}

IResidencyPool* CStreamableManager::SImpl::PoolOfEntry (const SRequestEntry& Entry) const
{
	const SAssetId64 id = Entry.bResolved ? Entry.Id : ResolveEntryId(Entry);
	if (id.IsValid())
	{
		if (const SSlotLoad* load = LoadOf(Table.Find(id)); load != nullptr && load->Type != nullptr)
		{
			return PoolOf(*load);
		}
		if (const std::optional<SCatalogEntry> entry = Catalog.Find(id); entry.has_value())
		{
			const IAssetType* const type = GetRuntime(entry->AssetType);
			if (IResidencyPool* const pool = type != nullptr ? type->GetPool() : nullptr)
			{
				return pool;
			}
		}
	}
	return CpuPool.get();
}

IResidencyPool* CStreamableManager::SImpl::FindOverBudgetPool (const SRequest& Request) const
{
	if (!IsAnyPoolOverBudget())
	{
		return nullptr;   // the common case: no catalog lookup
	}
	// M9b decision 11: every slot charges CpuData, so CpuData over budget holds a request of any pool's assets.
	const bool bCpuDataOver = CpuPool != nullptr && IsOverBudget(*CpuPool);
	for (const SRequestEntry& entry : Request.Entries)
	{
		if (entry.bResolved)
		{
			continue;   // it was admitted before: a changed request asks for its new part alone, a combined one for what it looks up
		}
		if (bCpuDataOver)
		{
			return CpuPool.get();
		}
		IResidencyPool* const pool = PoolOfEntry(entry);
		if (pool != nullptr && IsOverBudget(*pool))
		{
			return pool;
		}
	}
	return nullptr;
}

HAsset CStreamableManager::SImpl::OwnerOf (HAsset Slot) const noexcept
{
	const SSlotLoad* load = LoadOf(Slot);
	return load != nullptr && load->ShadowOf.IsValid() ? load->ShadowOf : Slot;
}

uint64 CStreamableManager::SImpl::ReadTlsfBytes () noexcept
{
	const memory::CMemoryPool* pool = memory::CMemoryPool::GetPrimaryInstance();
	return pool != nullptr ? pool->GetAllocatedBytes() : 0u;
}

CCpuDataPool& GetCpuDataPool (CStreamableManager& Manager)
{
	return *CStreamableManager::SImpl::Of(Manager).CpuPool;
}
}
