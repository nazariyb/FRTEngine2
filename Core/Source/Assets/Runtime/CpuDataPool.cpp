#include "Assets/Runtime/CpuDataPool.h"

#include <algorithm>
#include <vector>

#include "Asserts.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "Log/Log.h"
#include "Memory/MemoryPool.h"


// The CpuData pool (CpuDataPool.h; AssetManager-Design §8.7; M6 decisions 20, 38; piece G6) and the manager's side of it:
// charges, evictions and the high-water watch. Admission itself is the request table's (StreamableHandle.cpp), which asks
// IsOverBudget.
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
	CSlotTable& table = Manager.Table;
	if (!table.IsLive(Slot))
	{
		return;
	}
	const uint64 old = table.GetResidentBytes(Slot, CpuDataPoolColumn);
	frt_assert(ResidentBytes >= old);
	ResidentBytes = ResidentBytes - old + Bytes;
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
		bytes += GetCharge(Manager.Table.GetHandle(index));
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
	// §8.7: the high-water mark first, then the budget (pressure overrides SoftCacheMinFrames), then admission.
	if (bHighWater)
	{
		bHighWater = false;
		const uint64 freed = TrimWhile([this] (uint64) { return Watched != nullptr && Watched->GetAllocatedBytes() >= HighWaterBytes; },
			ETrimReason::HighWater);
		log::Warning(log::Assets, "the TLSF pool passed its high-water mark ({} bytes): {} soft-cached byte(s) evicted", HighWaterBytes, freed);
	}
	if (ResidentBytes > BudgetBytes)
	{
		(void)Trim(ResidentBytes - BudgetBytes, ETrimReason::Budget);
	}
	if (!IsOverBudget())
	{
		(void)Manager.ResolvePendingRequests();   // the requests admission held back (decision 20)
	}
}

uint64 CCpuDataPool::Trim (uint64 BytesToFree, ETrimReason Reason)
{
	if (Reason == ETrimReason::Shutdown)
	{
		return TrimWhile([] (uint64) { return true; }, Reason);
	}
	return TrimWhile([BytesToFree] (uint64 Freed) { return Freed < BytesToFree; }, Reason);
}

uint64 CCpuDataPool::TrimWhile (TFunctionRef<bool (uint64 Freed)> More, ETrimReason Reason)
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
	const uint64 frame = Manager.CurrentFrame;
	std::vector<SVictim> victims;
	victims.reserve(Manager.CachedSlots.size());
	for (const uint32 index : Manager.CachedSlots)
	{
		const HAsset slot = Manager.Table.GetHandle(index);
		if (!Manager.IsEvictable(slot))
		{
			continue;
		}
		const uint64 lastUsed = Manager.Table.GetLastUsedFrame(slot);
		if (Reason == ETrimReason::Opportunistic && frame < lastUsed + SoftCacheMinFrames)
		{
			continue;   // used too recently for a trim nothing presses for
		}
		const SSlotLoad& load = Manager.Loads[index];
		const uint64 cost = load.Type != nullptr ? load.Type->GetReloadCost(Manager.Table.GetPayload(slot)) : 0u;
		victims.push_back(SVictim { slot, load.Priority, lastUsed, cost, Manager.Table.GetId64(slot).Value });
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
	for (const SVictim& victim : victims)
	{
		if (!More(freed))
		{
			break;
		}
		if (Manager.IsEvictable(victim.Slot))
		{
			freed += Manager.EvictCached(victim.Slot);
			++Evictions;
		}
	}
	return freed;
}


// ---------------- The manager's side ----------------

IResidencyPool* CStreamableManager::SImpl::PoolOf (const SSlotLoad& Load) const noexcept
{
	IResidencyPool* const pool = Load.Type != nullptr ? Load.Type->GetPool() : nullptr;
	return pool != nullptr ? pool : CpuPool.get();
}

void CStreamableManager::SImpl::ChargeSlot (HAsset Slot, const SSlotLoad& Load, uint64 Bytes)
{
	if (CpuPool != nullptr && PoolOf(Load) == CpuPool.get())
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
		&& Table.GetCount(Slot, ESlotCount::Private) == 0u && Table.GetCount(Slot, ESlotCount::InFlight) == 0u && PoolOf(*load) == CpuPool.get();
}

uint64 CStreamableManager::SImpl::EvictCached (HAsset Slot)
{
	// A Cached slot holds no private refs (§8.7), so nothing else goes with it: unloaded, its charge dropped, Unloaded
	// listed, freed. A later request loads it anew.
	const uint64 bytes = CpuPool != nullptr ? CpuPool->GetCharge(Slot) : 0u;
	FreeSlotNow(Slot);
	return bytes;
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
