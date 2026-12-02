#include "Assets/Runtime/CpuDataPool.h"

#include <algorithm>
#include <optional>
#include <vector>

#include "Asserts.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "Log/Log.h"
#include "Memory/MemoryPool.h"


// The CpuData pool (CpuDataPool.h; AssetManager-Design §8.7; M6 decisions 20, 38; piece G6) and the manager's side of every
// pool (M8 decision 49): charges, the one eviction walk, the step-8 evictions, admission's pool lookup and the high-water
// watch. Admission itself is the request table's (StreamableHandle.cpp), which asks FindOverBudgetPool.
namespace frt::assets
{
CCpuDataPool::CCpuDataPool (CStreamableManager::SImpl& InManager, uint64 InBudgetBytes, uint32 InSoftCacheMinFrames) noexcept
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
	return ResidentBytes > BudgetBytes;
}

void CCpuDataPool::Charge (HAsset Slot, uint64 Bytes)
{
	// M9a decision 23: every slot's CPU bytes in the column and in ChargedBytes; in ResidentBytes only while the slot's pool
	// is this one, as decided now and kept with the charge, so a pool installed or removed in between moves nothing.
	CSlotTable& table = Manager.Table;
	SSlotLoad* const load = Manager.LoadOf(Slot);
	if (load == nullptr)
	{
		return;
	}
	const uint64 old = table.GetResidentBytes(Slot, CpuDataPoolColumn);
	frt_assert(ChargedBytes >= old);
	ChargedBytes = ChargedBytes - old + Bytes;
	const uint64 oldResident = load->bResidentCharge ? old : 0u;
	const bool bResident = Bytes != 0u && Manager.PoolOf(*load) == this;
	frt_assert(ResidentBytes >= oldResident);
	ResidentBytes = ResidentBytes - oldResident + (bResident ? Bytes : 0u);
	load->bResidentCharge = bResident;
	table.SetResidentBytes(Slot, CpuDataPoolColumn, Bytes);
}

uint64 CCpuDataPool::GetCharge (HAsset Slot) const noexcept
{
	return Manager.Table.GetResidentBytes(Slot, CpuDataPoolColumn);
}

uint64 CCpuDataPool::GetSoftCacheBytes () const
{
	uint64 bytes = 0u;
	for (const uint32 index : Manager.CachedSlots)
	{
		if (Manager.Loads[index].bResidentCharge)
		{
			bytes += GetCharge(Manager.Table.GetHandle(index));
		}
	}
	return bytes;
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
		const uint64 freed = Manager.EvictCachedOf(*this,
			[this] (uint64) { return Watched != nullptr && Watched->GetAllocatedBytes() >= HighWaterBytes; }, ETrimReason::HighWater);
		log::Warning(log::Assets, "the TLSF pool passed its high-water mark ({} bytes): {} soft-cached byte(s) evicted", HighWaterBytes, freed);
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
	// M9a decision 23: every slot's CPU bytes, whatever its pool; the CpuData pool counts them as resident only for its own
	// slots (CCpuDataPool::Charge). A GPU pool's own charge is its type's (the texture type sets its column itself).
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
	return load != nullptr && Table.GetState(Slot) == EAssetState::Cached && Table.GetCount(Slot, ESlotCount::Public) == 0u
		&& Table.GetCount(Slot, ESlotCount::Private) == 0u && Table.GetCount(Slot, ESlotCount::InFlight) == 0u;
}

uint64 CStreamableManager::SImpl::EvictCached (HAsset Slot)
{
	// A Cached slot holds no private refs (§8.7), so nothing else goes with it: unloaded (its type's Unload drops its pool's
	// charge; FreeSlotNow drops the CpuData one), Unloaded listed, freed. A later request loads it anew: Decode and Finalize
	// run again, so no pool keeps a revived slot Ready without what its pool held for it (a GPU texture's resource).
	const SSlotLoad* load = LoadOf(Slot);
	IResidencyPool* const pool = load != nullptr ? PoolOf(*load) : nullptr;
	const uint64 before = pool != nullptr ? pool->GetResidentBytes() : 0u;
	FreeSlotNow(Slot);
	const uint64 after = pool != nullptr ? pool->GetResidentBytes() : 0u;
	return before > after ? before - after : 0u;
}

uint64 CStreamableManager::SImpl::EvictCachedOf (IResidencyPool& Target, TFunctionRef<bool (uint64 Freed)> More, ETrimReason Reason,
	uint32* OutEvicted)
{
	// §8.7's order: the least wanted (load priority), the longest unused (last-used frame), the cheapest to load again
	// (reload cost) first; the id last, so that ties never depend on where a slot happens to sit.
	struct SVictim
	{
		HAsset Slot;
		ELoadPriority Priority = ELoadPriority::Background;
		uint64 LastUsed = 0u;
		uint64 Cost = 0u;
		uint64 Id = 0u;
	};
	const uint64 frame = CurrentFrame;
	std::vector<SVictim> victims;
	victims.reserve(CachedSlots.size());
	for (const uint32 index : CachedSlots)
	{
		const HAsset slot = Table.GetHandle(index);
		if (!IsEvictable(slot) || PoolOf(Loads[index]) != &Target)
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
		victims.push_back(SVictim { slot, load.Priority, lastUsed, cost, Table.GetId64(slot).Value });
	}
	std::sort(victims.begin(), victims.end(), [] (const SVictim& A, const SVictim& B)
	{
		if (A.Priority != B.Priority)
		{
			return A.Priority < B.Priority;
		}
		if (A.LastUsed != B.LastUsed)
		{
			return A.LastUsed < B.LastUsed;
		}
		return A.Cost != B.Cost ? A.Cost < B.Cost : A.Id < B.Id;
	});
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
			freed += EvictCached(victim.Slot);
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
}

bool CStreamableManager::SImpl::IsOverBudget (const IResidencyPool& Target) noexcept
{
	return Target.GetResidentBytes() > Target.GetBudgetBytes();
}

bool CStreamableManager::SImpl::IsAnyPoolOverBudget () const noexcept
{
	return std::any_of(Pools.begin(), Pools.end(), [] (const IResidencyPool* Registered) { return IsOverBudget(*Registered); });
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
	for (const SRequestEntry& entry : Request.Entries)
	{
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
