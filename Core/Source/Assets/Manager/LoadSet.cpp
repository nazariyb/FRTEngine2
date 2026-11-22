#include "Assets/Manager/LoadSet.h"

#include <algorithm>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "Assets/Runtime/SlotTable.h"
#include "Log/Log.h"


// CLoadSet (LoadSet.h; AssetManager-Design §10.5; M6 decisions 28, 50; piece G6): requests and public refs held under one
// name, over the process's current streamable manager (the stage's).
namespace frt::assets
{
struct CLoadSet::SImpl
{
	FString Name;
	std::vector<CStreamableHandle> Requests;
	std::vector<HAsset> Slots;   // one public ref each

	void Request (std::span<const SRequestEntry> Entries, ELoadPriority Priority, const std::source_location& Where)
	{
		CStreamableManager::SImpl* manager = CStreamableManager::SImpl::GetCurrent();
		if (manager == nullptr)
		{
			log::Error(log::Assets, "load set {}: a Preload with no streamable manager running is dropped", Name);
			return;
		}
		CStreamableHandle handle = manager->MakeRequest(Entries, Priority, Where.file_name(), Where.line());
		if (handle.IsValid())
		{
			Requests.push_back(std::move(handle));
		}
	}
};


CLoadSet::CLoadSet (FStringView Name)
	: Impl(std::make_unique<SImpl>())
{
	Impl->Name = Name;
}

CLoadSet::~CLoadSet ()
{
	Clear();
}

void CLoadSet::Add (CStreamableHandle&& Handle)
{
	if (Handle.IsValid())
	{
		Impl->Requests.push_back(std::move(Handle));
	}
}

void CLoadSet::AddSlot (HAsset Slot)
{
	if (!Slot.IsValid())
	{
		return;
	}
	CSlotTable* table = CSlotTable::GetCurrent();
	if (table == nullptr || !table->IsStarted() || !table->IsLive(Slot))
	{
		return;
	}
	detail::AddPublicRef(Slot);   // from one or more: the caller holds one
	Impl->Slots.push_back(Slot);
}

void CLoadSet::Preload (std::span<const SAssetId64> Ids, ELoadPriority Priority, std::source_location Where)
{
	std::vector<SRequestEntry> entries;
	entries.reserve(Ids.size());
	for (const SAssetId64 id : Ids)
	{
		if (id.IsValid())
		{
			SRequestEntry entry;
			entry.Id = id;
			entries.push_back(std::move(entry));
		}
	}
	Impl->Request(entries, Priority, Where);
}

void CLoadSet::Preload (std::initializer_list<SAssetRefConst> Refs, ELoadPriority Priority, std::source_location Where)
{
	// A GUID constant is its id (decision 5: no lookup); a path-only one resolves through the catalog's path index, and
	// waits like any id the initial scan has not committed yet (decision 52).
	std::vector<SRequestEntry> entries;
	entries.reserve(Refs.size());
	for (const SAssetRefConst& ref : Refs)
	{
		if (ref.IsNull())
		{
			continue;
		}
		SRequestEntry entry;
		if (ref.HasGuid())
		{
			entry.Id = GetIdOf(ref);
		}
		else
		{
			entry.Path = ref.Path;
		}
		entries.push_back(std::move(entry));
	}
	Impl->Request(entries, Priority, Where);
}

bool CLoadSet::WaitUntilComplete (double TimeoutSeconds)
{
	CStreamableManager::SImpl* manager = CStreamableManager::SImpl::GetCurrent();
	if (manager == nullptr)
	{
		return IsComplete();
	}
	// One PumpUntil over the whole set (escalated, decision 20).
	std::vector<std::pair<uint32, uint32>> requests;
	for (const CStreamableHandle& handle : Impl->Requests)
	{
		if (manager->FindRequest(handle) != nullptr)
		{
			requests.push_back(CStreamableManager::SImpl::KeyOf(handle));
		}
	}
	return manager->WaitForRequests(requests, TimeoutSeconds);
}

bool CLoadSet::IsComplete () const
{
	return std::all_of(Impl->Requests.begin(), Impl->Requests.end(), [] (const CStreamableHandle& Handle) { return Handle.IsComplete(); });
}

float CLoadSet::GetProgress () const
{
	const CStreamableManager::SImpl* manager = CStreamableManager::SImpl::GetCurrent();
	if (manager == nullptr)
	{
		return 1.0f;
	}
	uint64 done = 0u;
	uint64 total = 0u;
	for (const CStreamableHandle& handle : Impl->Requests)
	{
		if (const SRequest* request = manager->FindRequest(handle))
		{
			uint64 requestDone = 0u;
			uint64 requestTotal = 0u;
			manager->GetRequestBytes(*request, requestDone, requestTotal);
			done += requestDone;
			total += requestTotal;
		}
	}
	return total != 0u ? static_cast<float>(static_cast<double>(done) / static_cast<double>(total)) : 1.0f;
}

uint64 CLoadSet::GetResidentBytes () const
{
	const CSlotTable* table = CSlotTable::GetCurrent();
	if (table == nullptr || !table->IsStarted())
	{
		return 0u;
	}
	std::unordered_set<uint32> seen;
	uint64 bytes = 0u;
	const auto add = [&] (HAsset Slot)
	{
		if (table->IsLive(Slot) && seen.insert(Slot.Index).second)
		{
			bytes += table->GetResidentBytes(Slot, 0u);   // the CpuData pool's charge (G6b fills it)
		}
	};
	for (const HAsset slot : Impl->Slots)
	{
		add(slot);
	}
	for (const CStreamableHandle& handle : Impl->Requests)
	{
		for (uint32 i = 0u, count = handle.GetNum(); i < count; ++i)
		{
			add(handle.GetSlot(i));
		}
	}
	return bytes;
}

void CLoadSet::Clear ()
{
	// Drops every ref and request; what drops to zero goes Cached in the next Pump (decision 28: Y.Preload, then X.Clear,
	// reloads nothing the two share).
	Impl->Requests.clear();
	for (const HAsset slot : Impl->Slots)
	{
		detail::ReleasePublicRef(slot);
	}
	Impl->Slots.clear();
}

FStringView CLoadSet::GetName () const noexcept
{
	return Impl->Name;
}

bool CLoadSet::IsEmpty () const noexcept
{
	return Impl->Requests.empty() && Impl->Slots.empty();
}
}
