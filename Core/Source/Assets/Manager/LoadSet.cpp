#include "Assets/Manager/LoadSet.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "Assets/Runtime/SlotTable.h"
#include "Log/Log.h"


// CLoadSet (LoadSet.h; AssetManager-Design §10.5; M6 decisions 28, 50; piece G6): requests and public refs held under one
// name, over the process's current streamable manager (the stage's). Each live set has a tag, which the slot table lists
// on every slot the set holds (CSlotTable::AddSet), so ExplainResidency and the leak report can name the sets that hold a
// slot.
namespace frt::assets
{
namespace
{
// The live sets (main thread, like the sets): what the manager's internal lookups reach a set's insides through.
std::unordered_map<const CLoadSet*, const CLoadSet::SImpl*>& GetLiveSets ()
{
	static std::unordered_map<const CLoadSet*, const CLoadSet::SImpl*> sets;
	return sets;
}

uint32 NextSetTag ()
{
	static uint32 next = 0u;
	if (++next == 0u)
	{
		++next;
	}
	return next;
}

CSlotTable* GetStartedTable ()
{
	CSlotTable* table = CSlotTable::GetCurrent();
	return table != nullptr && table->IsStarted() ? table : nullptr;
}

// Seeds and everything they need through the loads' hard dependencies, each once, an owner always before what it needs: the
// reverse of a depth-first walk's post-order (slots never need each other in a circle: a closure walk leaves out the edge back).
std::vector<HAsset> ListOwnersFirst (const CStreamableManager::SImpl& Manager, std::span<const HAsset> Seeds)
{
	struct SNode
	{
		HAsset Slot;
		size_t Next = 0u;
	};
	std::vector<HAsset> order;
	std::vector<SNode> stack;
	std::unordered_set<uint32> seen;
	const auto enter = [&] (HAsset Slot)
	{
		if (Manager.Table.IsLive(Slot) && seen.insert(Slot.Index).second)
		{
			stack.push_back(SNode { Slot });
		}
	};
	for (const HAsset seed : Seeds)
	{
		enter(seed);
		while (!stack.empty())
		{
			SNode& top = stack.back();
			const SSlotLoad* const load = Manager.LoadOf(top.Slot);
			if (load != nullptr && top.Next < load->Deps.size())
			{
				enter(load->Deps[top.Next++]);   // top is not used past this
				continue;
			}
			order.push_back(top.Slot);
			stack.pop_back();
		}
	}
	std::reverse(order.begin(), order.end());
	return order;
}
}


struct CLoadSet::SImpl
{
	FString Name;
	uint32 Tag = 0u;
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
		CStreamableHandle handle = manager->MakeRequest(Entries, Priority, Where.file_name(), Where.line(), Tag);
		if (handle.IsValid())
		{
			Requests.push_back(std::move(handle));
		}
	}

	// The set holds Slot: by a ref of its own, or by an entry of one of its requests (one a changed request is about to let go
	// included).
	[[nodiscard]] bool Holds (const CStreamableManager::SImpl& Manager, HAsset Slot) const
	{
		const auto isIt = [&] (const SRequestEntry& Entry) { return Entry.bRefHeld && Entry.Slot == Slot; };
		return std::find(Slots.begin(), Slots.end(), Slot) != Slots.end()
			|| std::any_of(Requests.begin(), Requests.end(), [&] (const CStreamableHandle& Handle)
		{
			const SRequest* const request = Manager.FindRequest(Handle);
			return request != nullptr
				&& (std::any_of(request->Entries.begin(), request->Entries.end(), isIt)
					|| (request->Expansion != nullptr
						&& std::any_of(request->Expansion->Leaving.begin(), request->Expansion->Leaving.end(), isIt)));
		});
	}

	// Visits the slot of every ref the set's requests hold.
	static void ForEachHeldSlot (const SRequest& Request, TFunctionRef<void(HAsset)> Visit)
	{
		for (const SRequestEntry& entry : Request.Entries)
		{
			if (entry.bRefHeld)
			{
				Visit(entry.Slot);
			}
		}
		if (Request.Expansion != nullptr)
		{
			for (const SRequestEntry& entry : Request.Expansion->Leaving)
			{
				Visit(entry.Slot);
			}
		}
	}
};


FString detail::GetLoadSetName (uint32 Tag)
{
	for (const auto& [set, impl] : GetLiveSets())
	{
		if (impl->Tag == Tag)
		{
			return impl->Name;
		}
	}
	return {};
}

void detail::ForEachLoadSetRequest (const CLoadSet& Set, TFunctionRef<void(const CStreamableHandle&)> Visit)
{
	const auto it = GetLiveSets().find(&Set);
	if (it == GetLiveSets().end())
	{
		return;
	}
	for (const CStreamableHandle& handle : it->second->Requests)
	{
		Visit(handle);
	}
}

bool detail::DoesLoadSetHold (uint32 Tag, HAsset Slot)
{
	const CStreamableManager::SImpl* const manager = CStreamableManager::SImpl::GetCurrent();
	return manager != nullptr
		&& std::any_of(
			GetLiveSets().begin(), GetLiveSets().end(),
			[&] (const auto& Entry) { return Entry.second->Tag == Tag && Entry.second->Holds(*manager, Slot); });
}

CLoadSet::CLoadSet (FStringView Name)
	: Impl(std::make_unique<SImpl>())
{
	Impl->Name = Name;
	Impl->Tag = NextSetTag();
	GetLiveSets()[this] = Impl.get();
}

CLoadSet::~CLoadSet ()
{
	while (!IsEmpty())
	{
		Clear();   // again for what a callback that went with a request loaded into the set
	}
	GetLiveSets().erase(this);
}

void CLoadSet::Add (CStreamableHandle&& Handle)
{
	if (!Handle.IsValid())
	{
		return;
	}
	// The request's slots count as the set's: listed now for what it resolved, by the manager for what it resolves later.
	if (CStreamableManager::SImpl* manager = CStreamableManager::SImpl::GetCurrent())
	{
		if (SRequest* request = manager->FindRequest(Handle))
		{
			request->SetTag = Impl->Tag;
			SImpl::ForEachHeldSlot(*request, [&] (HAsset Slot)
			{
				if (manager->Table.IsLive(Slot))
				{
					(void)manager->Table.AddSet(Slot, Impl->Tag);
				}
			});
		}
	}
	Impl->Requests.push_back(std::move(Handle));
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
	(void)table->AddSet(Slot, Impl->Tag);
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
	// One PumpUntil over the whole set (escalated, decision 20), one synchronous load when anything of it is unfinished.
	std::vector<std::pair<uint32, uint32>> requests;
	const SRequest* unfinished = nullptr;
	for (const CStreamableHandle& handle : Impl->Requests)
	{
		if (const SRequest* const request = manager->FindRequest(handle))
		{
			requests.push_back(CStreamableManager::SImpl::KeyOf(handle));
			unfinished = unfinished == nullptr && !request->IsComplete() ? request : unfinished;
		}
	}
	if (unfinished != nullptr)
	{
		manager->AccountSyncLoad(
			FString::Format("{}:{} (load set {})", unfinished->RequesterFile, unfinished->RequesterLine, Impl->Name));
	}
	return manager->WaitForRequests(requests, TimeoutSeconds);
}

bool CLoadSet::IsComplete () const
{
	return std::all_of(
		Impl->Requests.begin(), Impl->Requests.end(),
		[] (const CStreamableHandle& Handle) { return Handle.IsComplete(); });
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
			bytes += table->GetResidentBytes(Slot, CpuDataPoolColumn);   // the CpuData pool's charge
		}
	};
	for (const HAsset slot : Impl->Slots)
	{
		add(slot);
	}
	if (const CStreamableManager::SImpl* const manager = CStreamableManager::SImpl::GetCurrent())
	{
		for (const CStreamableHandle& handle : Impl->Requests)
		{
			if (const SRequest* const request = manager->FindRequest(handle))
			{
				SImpl::ForEachHeldSlot(*request, add);
			}
		}
	}
	return bytes;
}

void CLoadSet::Clear ()
{
	// Drops every ref and request; what drops to zero goes Cached in the next Pump (decision 28: Y.Preload, then X.Clear,
	// reloads nothing the two share). The set's slots stop listing it first.
	if (CSlotTable* table = GetStartedTable())
	{
		const auto unlist = [&] (HAsset Slot)
		{
			if (table->IsLive(Slot))
			{
				(void)table->RemoveSet(Slot, Impl->Tag);
			}
		};
		for (const HAsset slot : Impl->Slots)
		{
			unlist(slot);
		}
		if (const CStreamableManager::SImpl* manager = CStreamableManager::SImpl::GetCurrent())
		{
			for (const CStreamableHandle& handle : Impl->Requests)
			{
				if (const SRequest* request = manager->FindRequest(handle))
				{
					SImpl::ForEachHeldSlot(*request, unlist);
				}
			}
		}
	}
	// The set is empty before its requests end, and not used afterwards: what dies with a request's callback may load into the
	// set, which is the set's then, or own the set.
	const std::vector<CStreamableHandle> requests = std::exchange(Impl->Requests, {});
	for (const HAsset slot : std::exchange(Impl->Slots, {}))
	{
		detail::ReleasePublicRef(slot);
	}
}

void CLoadSet::Transition (
	CLoadSet& Old,
	CLoadSet& New,
	std::span<const SAssetId64> NewIds,
	std::initializer_list<FStringView> Bundles,
	std::source_location Where)
{
	// Copies: the caller may have read them from an asset of Old's (a level names the next one), which does not outlive step 4.
	const std::vector<SAssetId64> ids(NewIds.begin(), NewIds.end());
	SRequestPart part;
	part.Bundles =
		CStreamableManager::SImpl::CopyBundleNames(std::span<const FStringView>(Bundles.begin(), Bundles.size()));
	CStreamableManager::SImpl* const manager = CStreamableManager::SImpl::GetCurrent();
	if (manager == nullptr)
	{
		Old.Clear();
		if (!ids.empty())
		{
			New.Preload(ids, ELoadPriority::High, Where);   // which says that nothing runs to load it
		}
		return;
	}
	CSlotTable& table = manager->Table;
	frt_assert(manager->IsMainThread());
	// It unloads assets, so nothing may be in the middle of one (Finalize, Unload, a pool or a registry tick), hold raw pointers
	// across a wait, or be replacing the code of their types.
	[[maybe_unused]] const bool bAllowedHere =
		manager->NoWaitDepth == 0u && manager->WaitDepth == 0u && !manager->bGated;
	frt_assert(bAllowedHere);

	// 1. What New will need, from the catalog: the ids, the members of their bundles, and everything those reference. In dev the
	// catalog knows it once its scan is complete; this wait is the engine's own, no synchronous load of the caller's.
	if (!manager->Catalog.IsInitialScanComplete())
	{
		(void)manager->PumpUntil(
			[manager] { return manager->Catalog.IsInitialScanComplete(); }, -1.0, EPumpScope::Wait);
	}
	std::vector<SAssetId64> toVisit;
	if (part.Bundles.empty())
	{
		toVisit = ids;
	}
	else
	{
		for (const SAssetId64 id : ids)
		{
			part.Roots.push_back(SRequestRoot { id, {} });
		}
		SRequestTarget target;
		manager->ExpandPart(part, 0u, nullptr, target);
		for (const SRequestTarget::SEntry& entry : target.Entries)
		{
			if (!entry.bFailed)
			{
				toVisit.push_back(entry.Id);
			}
		}
	}

	// 2. What of it is here already stays, whoever holds it: a load pin on every slot that loads, is Ready or Cached. Of a slot
	// that is here, its own dependencies count too: a reload may not have caught up with the catalog yet.
	std::vector<HAsset> pins;
	std::unordered_set<uint64> visited;
	while (!toVisit.empty())
	{
		const SAssetId64 id = manager->Catalog.ResolveAlias(toVisit.back());
		toVisit.pop_back();
		if (!id.IsValid() || !visited.insert(id.Value).second)
		{
			continue;
		}
		manager->Catalog.ForEachHardDependency(
			id, [&] (SAssetId64 Target, bool /*bRow*/) { toVisit.push_back(Target); });
		const HAsset slot = table.Find(id);
		if (!table.IsLive(slot))
		{
			continue;
		}
		const EAssetState state = table.GetState(slot);
		if (state == EAssetState::Ready || state == EAssetState::Cached || IsLoadingState(state))
		{
			table.AddRef(slot, ESlotCount::InFlight);
			pins.push_back(slot);
			if (const SSlotLoad* const load = manager->LoadOf(slot))
			{
				toVisit.insert(toVisit.end(), load->DepIds.begin(), load->DepIds.end());
			}
		}
	}

	// 3. Everything Old keeps loaded, owners before their dependencies; then Old lets go of it.
	std::vector<HAsset> seeds = Old.Impl->Slots;
	for (const CStreamableHandle& handle : Old.Impl->Requests)
	{
		if (const SRequest* const request = manager->FindRequest(handle))
		{
			SImpl::ForEachHeldSlot(*request, [&] (HAsset Slot) { seeds.push_back(Slot); });
			seeds.insert(seeds.end(), request->Pins.begin(), request->Pins.end());
		}
	}
	const std::vector<HAsset> closure = ListOwnersFirst(*manager, seeds);
	Old.Clear();

	// 4. What nothing holds now leaves its pools here, not at the next Pump, and whatever the soft cache's minimum age says: New's
	// assets would load beside it otherwise. Only these slots: the zero queue and the pools' own victims are every user's.
	for (const HAsset slot : closure)
	{
		if (!table.IsLive(slot) || table.GetCount(slot, ESlotCount::Public) != 0u
			|| table.GetCount(slot, ESlotCount::Private) != 0u || table.GetCount(slot, ESlotCount::InFlight) != 0u)
		{
			continue;
		}
		manager->OnZero(slot);   // Ready goes to the soft cache, a load that runs stops; its dependencies, which come after it here, are let go
		if (table.IsLive(slot) && manager->IsEvictable(slot))
		{
			const IResidencyPool* const pool = manager->PoolOf(*manager->LoadOf(slot));
			(void)manager->EvictCached(slot, *pool);
			if (pool == manager->CpuPool.get())
			{
				manager->CpuPool->CountEvictions(1u);
			}
		}
	}

	// 5. New's request, which finds what stayed; then the pins go. No ids: nothing to ask for, and New stays as empty as it was.
	if (ids.empty())
	{
		return;
	}
	if (part.Bundles.empty())
	{
		New.Preload(ids, ELoadPriority::High, Where);
	}
	else
	{
		CStreamableHandle handle = manager->MakeBundleRequest(
			std::move(part), false, ELoadPriority::High, Where.file_name(), Where.line(), New.Impl->Tag);
		if (handle.IsValid())
		{
			New.Impl->Requests.push_back(std::move(handle));
		}
	}
	for (const HAsset pin : pins)
	{
		table.ReleaseRef(pin, ESlotCount::InFlight);
	}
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
