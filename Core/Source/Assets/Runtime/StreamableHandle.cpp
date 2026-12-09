#include "Assets/Runtime/LoadPipeline.h"

#include <algorithm>
#include <utility>

#include "Asserts.h"
#include "BuildConfig.h"
#include "Log/Log.h"


// The request table behind CStreamableHandle (LoadPipeline.h, AssetManager-Design §8.4, §8.7, §8.11; M6 decisions 19, 20,
// 52, 53; piece G6): requests, their entries, admission, pins and callbacks, loading phases and the waits over requests.
// A handle is (index, generation) into the current manager's table; generations come from one process-wide counter, so a
// handle of an earlier manager never names a request of a later one.
namespace frt::assets
{
namespace
{
std::atomic<uint32> GRequestGenerations { 0u };

uint32 NextRequestGeneration () noexcept
{
	uint32 generation = 0u;
	do
	{
		generation = GRequestGenerations.fetch_add(1u, std::memory_order_relaxed) + 1u;
	} while (generation == 0u);
	return generation;
}

// "MyGame.cpp:142" (the file's name only); empty in Release (§8.4: debug names are stripped there).
FString MakeDebugName (FStringView File, uint32 Line)
{
#if FRT_BUILD_RELEASE
	(void)File;
	(void)Line;
	return {};
#else
	uint32 begin = 0u;
	for (uint32 i = 0u; i < File.Len(); ++i)
	{
		if (File[i] == '/' || File[i] == '\\')
		{
			begin = i + 1u;
		}
	}
	return FString::Format("{}:{}", File.RightChop(begin), Line);
#endif
}

[[nodiscard]] bool IsSettled (EAssetState State) noexcept
{
	return State == EAssetState::Ready || State == EAssetState::Cached || State == EAssetState::Failed;
}
}


// ---------------- The table ----------------

SRequest* CStreamableManager::SImpl::GetRequest (uint32 Index) const noexcept
{
	const uint32 chunk = Index / RequestChunkSize;
	if (chunk >= RequestChunkCount || !RequestChunks[chunk])
	{
		return nullptr;
	}
	return &RequestChunks[chunk][Index % RequestChunkSize];
}

SRequest* CStreamableManager::SImpl::FindRequest (uint32 Index, uint32 Generation) const noexcept
{
	if (Generation == 0u)
	{
		return nullptr;
	}
	SRequest* request = GetRequest(Index);
	return request != nullptr && request->Generation.load(std::memory_order_acquire) == Generation ? request : nullptr;
}

SRequest* CStreamableManager::SImpl::FindRequest (const CStreamableHandle& Handle) const noexcept
{
	return FindRequest(Handle.Index, Handle.Generation);
}

std::pair<uint32, uint32> CStreamableManager::SImpl::KeyOf (const CStreamableHandle& Handle) noexcept
{
	return { Handle.Index, Handle.Generation };
}

CStreamableHandle CStreamableManager::SImpl::MakeRequest (std::span<const SRequestEntry> Entries, ELoadPriority Priority,
	FStringView File, uint32 Line, uint32 SetTag)
{
	frt_assert(IsMainThread());
	uint32 index = 0u;
	if (!FreeRequests.empty())
	{
		index = FreeRequests.back();
		FreeRequests.pop_back();
	}
	else
	{
		index = RequestHighWater;
		const uint32 chunk = index / RequestChunkSize;
		if (chunk >= RequestChunkCount)
		{
			log::Error(log::Assets, "the streamable manager holds {} open requests, as many as it can: a request from {}:{} is refused",
				OpenRequests, File, Line);
			return {};
		}
		if (!RequestChunks[chunk])
		{
			RequestChunks[chunk] = std::make_unique<SRequest[]>(RequestChunkSize);
		}
		++RequestHighWater;
	}
	SRequest& request = *GetRequest(index);
	request.Flags.store(0u, std::memory_order_relaxed);
	request.ProgressPermille.store(0u, std::memory_order_relaxed);
	request.Priority = Priority;
	request.Sequence = NextRequestSequence++;
	request.IssueFrame = CurrentFrame;
	request.Entries.assign(Entries.begin(), Entries.end());
	request.Pins.clear();
	request.bPinsHeld = false;
	request.Unresolved = 0u;
	request.Callbacks.clear();
	request.DebugName = MakeDebugName(File, Line);
	request.RequesterFile = File;
	request.RequesterLine = Line;
	request.RequesterAddress = reinterpret_cast<uintptr_t>(File.GetData());
	request.SetTag = SetTag;
	request.bAdmitted = false;
	request.bAdmissionHeld = false;
	request.bOverrunLogged = false;
	const uint32 generation = NextRequestGeneration();
	request.Generation.store(generation, std::memory_order_release);
	++OpenRequests;
	for (SLoadingPhase& phase : Phases)
	{
		phase.Requests.emplace_back(index, generation);
	}

	ResolveEntries(request);
	UpdateRequests();

	CStreamableHandle handle;
	handle.Index = index;
	handle.Generation = generation;
	return handle;
}

void CStreamableManager::SImpl::ResolveEntries (SRequest& Request)
{
	const auto countUnresolved = [&]
	{
		return static_cast<uint32>(std::count_if(Request.Entries.begin(), Request.Entries.end(), [] (const SRequestEntry& Entry) { return !Entry.bResolved; }));
	};
	if (bGated)
	{
		Request.Unresolved = countUnresolved();   // a module barrier's gate: queued until its resume (§6.7 step 1)
		return;
	}
	if (!AdmitRequest(Request))
	{
		ReserveEntries(Request);
		Request.Unresolved = countUnresolved();   // held by admission control (decision 20): no closure, no pin
		return;
	}
	const bool bScanComplete = Catalog.IsInitialScanComplete();
	std::vector<HAsset> started;
	uint32 unresolved = 0u;
	for (uint32 i = 0u; i < Request.Entries.size(); ++i)
	{
		SRequestEntry& entry = Request.Entries[i];
		if (entry.bResolved)
		{
			continue;
		}
		SAssetId64 canonical;
		if (!entry.Path.IsEmpty())
		{
			if (const std::optional<SAssetId64> byPath = Catalog.ResolvePath(entry.Path))
			{
				canonical = Catalog.ResolveAlias(*byPath);
			}
			if (canonical.IsValid())
			{
				ForgetUnknownPath(entry.Path);   // a Failed slot of the path from before it existed
			}
		}
		else
		{
			canonical = Catalog.ResolveAlias(entry.Id);
		}
		HAsset slot;
		if (canonical.IsValid())
		{
			entry.Id = canonical;
			slot = WalkClosure(Request, i, canonical, started);
		}
		else if (!bScanComplete)
		{
			++unresolved;   // "not known yet" (decision 52): stays Queued, no slot, no LOAD001
			continue;
		}
		else
		{
			// Unknown once the scan is complete: one Failed slot per id, so asking again stays silent (§8.9).
			slot = CreateUnknownSlot(entry.Id, entry.Path, Request, started);
		}
		if (entry.bRefHeld && entry.Slot != slot)
		{
			// The reserved slot held before admission is not the one the walk found (its id now resolves elsewhere).
			if (Table.IsLive(entry.Slot))
			{
				Table.ReleaseRef(entry.Slot, ESlotCount::Public);
			}
			entry.bRefHeld = false;
		}
		entry.Slot = slot;
		entry.bResolved = true;
		if (Table.IsLive(slot))
		{
			if (!entry.bRefHeld)
			{
				Table.AddRef(slot, ESlotCount::Public);
				entry.bRefHeld = true;
			}
			if (Request.SetTag != 0u)
			{
				(void)Table.AddSet(slot, Request.SetTag);
			}
			ReviveIfCached(slot);
		}
	}
	Request.Unresolved = unresolved;
	if (!started.empty())
	{
		AdvanceLoads(started);   // one I/O batch per priority for what this request started
	}
}

bool CStreamableManager::SImpl::AdmitRequest (SRequest& Request)
{
	// Decision 20 (§8.7; M8 decision 49): Background and Normal wait while the pool of any of their entries is over budget;
	// High and Critical go at once, the overrun said once per request. An empty request needs nothing.
	if (Request.bAdmitted || Request.Entries.empty())
	{
		Request.bAdmitted = true;
		return true;
	}
	const IResidencyPool* const overBudget = FindOverBudgetPool(Request);
	const bool bOverBudget = overBudget != nullptr;
	if (bOverBudget && Request.Priority < ELoadPriority::High)
	{
		if (StartsNoLoad(Request))
		{
			// What it asks for is resident or loading already: holding it would add nothing to the budget and only keep it
			// from completing (a resident asset's request completes at once, decision 20 throttles loads).
			Request.bAdmitted = true;
			Request.bAdmissionHeld = false;
			return true;
		}
		if (!Request.bAdmissionHeld)
		{
			Request.bAdmissionHeld = true;
			++Totals.AdmissionWaitsTotal;
		}
		return false;
	}
	if (bOverBudget && !Request.bOverrunLogged)
	{
		Request.bOverrunLogged = true;
		log::Warning(log::Assets, "{} is over its budget ({} of {} bytes): a {} request from {} is admitted anyway", overBudget->GetName(),
			overBudget->GetResidentBytes(), overBudget->GetBudgetBytes(), Request.Priority == ELoadPriority::Critical ? "Critical" : "High",
			Request.DebugName.IsEmpty() ? FString::Format("{}:{}", Request.RequesterFile, Request.RequesterLine) : Request.DebugName);
	}
	Request.bAdmitted = true;
	Request.bAdmissionHeld = false;
	return true;
}

bool CStreamableManager::SImpl::StartsNoLoad (const SRequest& Request) const
{
	for (const SRequestEntry& entry : Request.Entries)
	{
		const SAssetId64 canonical = entry.bResolved ? entry.Id : ResolveEntryId(entry);
		const HAsset slot = canonical.IsValid() ? Table.Find(canonical) : HAsset {};
		const SSlotLoad* load = LoadOf(slot);
		if (load == nullptr)
		{
			return false;
		}
		const EAssetState state = Table.GetState(slot);
		const bool bLoading = load->bActive && !load->bReserved && state != EAssetState::Ready && state != EAssetState::Cached
			&& state != EAssetState::Failed && state != EAssetState::Unbound;
		if (state != EAssetState::Ready && !bLoading)
		{
			return false;
		}
	}
	return true;
}

SAssetId64 CStreamableManager::SImpl::ResolveEntryId (const SRequestEntry& Entry) const
{
	if (Entry.Path.IsEmpty())
	{
		return Catalog.ResolveAlias(Entry.Id);
	}
	const std::optional<SAssetId64> byPath = Catalog.ResolvePath(Entry.Path);
	return byPath.has_value() ? Catalog.ResolveAlias(*byPath) : SAssetId64 {};
}

void CStreamableManager::SImpl::ReserveEntries (SRequest& Request)
{
	// A held request takes no pin and walks nothing, so it never keeps the eviction that would admit it from running. An id
	// that has no slot yet gets a reserved one - Queued, its Loading placeholder, the request's public ref, no load - so a
	// second request of the same asset, held or not, finds the same HAsset; an id that has a slot is left alone until
	// admission (a ref on a Cached slot would revive it, and its owner's closure with it).
	for (uint32 i = 0u; i < Request.Entries.size(); ++i)
	{
		SRequestEntry& entry = Request.Entries[i];
		if (entry.bResolved || entry.bRefHeld)
		{
			continue;
		}
		const SAssetId64 canonical = ResolveEntryId(entry);
		if (!canonical.IsValid())
		{
			continue;   // not known yet or unknown: decided at admission
		}
		HAsset slot = Table.Find(canonical);
		if (Table.IsLive(slot))
		{
			const SSlotLoad* load = LoadOf(slot);
			if (load == nullptr || !load->bReserved)
			{
				continue;
			}
		}
		else
		{
			const std::optional<SCatalogEntry> record = Catalog.Find(canonical);
			if (!record.has_value())
			{
				continue;
			}
			slot = CreateSlot(canonical, *record);
			if (!slot.IsValid())
			{
				continue;
			}
			Table.SetFirstRequester(slot, Request.RequesterFile, Request.RequesterLine);
			SSlotLoad& load = Loads[slot.Index];
			load.bReserved = true;
			load.Priority = Request.Priority;
			load.OrderKey = SIssueOrder { Request.Sequence, static_cast<uint64>(i) << 32u };
			load.IssueFrame = Request.IssueFrame;
			Table.SetState(slot, EAssetState::Queued);
		}
		Table.AddRef(slot, ESlotCount::Public);
		entry.Slot = slot;
		entry.bRefHeld = true;
		if (Request.SetTag != 0u)
		{
			(void)Table.AddSet(slot, Request.SetTag);
		}
	}
}

uint32 CStreamableManager::SImpl::ResolvePendingRequests ()
{
	// In issue order, so that admission and the scan's new ids start loads in the order they were asked for (§8.10).
	std::vector<std::pair<uint64, uint32>> pending;
	for (uint32 index = 0u; index < RequestHighWater; ++index)
	{
		const SRequest* request = GetRequest(index);
		if (request != nullptr && request->Generation.load(std::memory_order_relaxed) != 0u && request->Unresolved != 0u)
		{
			pending.emplace_back(request->Sequence, index);
		}
	}
	std::sort(pending.begin(), pending.end());
	uint32 resolved = 0u;
	for (const auto& [sequence, index] : pending)
	{
		SRequest* request = GetRequest(index);
		if (request == nullptr || request->Generation.load(std::memory_order_relaxed) == 0u || request->Unresolved == 0u)
		{
			continue;
		}
		const uint32 before = request->Unresolved;
		ResolveEntries(*request);
		resolved += before > request->Unresolved ? before - request->Unresolved : 0u;
	}
	return resolved;
}

uint32 CStreamableManager::SImpl::CountHeldRequests () const
{
	uint32 held = 0u;
	for (uint32 index = 0u; index < RequestHighWater; ++index)
	{
		const SRequest* request = GetRequest(index);
		held += request != nullptr && request->Generation.load(std::memory_order_relaxed) != 0u && request->bAdmissionHeld ? 1u : 0u;
	}
	return held;
}

void CStreamableManager::SImpl::DropPins (SRequest& Request)
{
	if (Request.bPinsHeld)
	{
		for (const HAsset pin : Request.Pins)
		{
			Table.ReleaseRef(pin, ESlotCount::InFlight);
		}
	}
	Request.Pins.clear();
	Request.bPinsHeld = false;
}

uint32 CStreamableManager::SImpl::UpdateRequests ()
{
	uint32 completed = 0u;
	for (uint32 index = 0u; index < RequestHighWater; ++index)
	{
		SRequest* request = GetRequest(index);
		if (request == nullptr || request->Generation.load(std::memory_order_relaxed) == 0u || request->IsComplete())
		{
			continue;
		}
		bool bDone = request->Unresolved == 0u;
		bool bFailures = false;
		for (const SRequestEntry& entry : request->Entries)
		{
			if (!entry.bResolved)
			{
				continue;
			}
			if (!Table.IsLive(entry.Slot))
			{
				bFailures = true;   // no slot could be made (a full table)
				continue;
			}
			const EAssetState state = Table.GetState(entry.Slot);
			if (state == EAssetState::Failed)
			{
				bFailures = true;
			}
			else if (state == EAssetState::Unbound && !bResumePending)
			{
				bFailures = true;   // its type is gone after a module reload (decision 24): an answer, like Failed
			}
			else if (!IsSettled(state))
			{
				bDone = false;
				break;
			}
		}
		if (bDone)
		{
			// Complete: the pins on the closure go (§8.5 step 4 made the owners' private refs of what must stay).
			DropPins(*request);
			request->ProgressPermille.store(1000u, std::memory_order_relaxed);
			request->Flags.store(SRequest::FlagComplete | (bFailures ? SRequest::FlagFailures : 0u), std::memory_order_release);
			++completed;
			continue;
		}
		uint64 done = 0u;
		uint64 total = 0u;
		GetRequestBytes(*request, done, total);
		const uint32 permille = total != 0u ? static_cast<uint32>(std::min<uint64>(999u, done * 1000u / total)) : 0u;
		request->ProgressPermille.store(permille, std::memory_order_relaxed);
	}
	return completed;
}

void CStreamableManager::SImpl::GetRequestBytes (const SRequest& Request, uint64& OutDone, uint64& OutTotal) const
{
	OutDone = 0u;
	OutTotal = 0u;
	if (Request.IsComplete())
	{
		OutDone = OutTotal = 1u;
		return;
	}
	const auto add = [&] (HAsset Slot)
	{
		const SSlotLoad* load = LoadOf(Slot);
		// A slot's weight is its chunks' stored bytes once they are known (a build may still be running), else one byte.
		const uint64 bytes = load != nullptr && load->bBytesKnown ? std::max<uint64>(load->TotalBytes, 1u) : 1u;
		OutTotal += bytes;
		const EAssetState state = Table.GetState(Slot);
		if (state == EAssetState::Decoding || state == EAssetState::WaitingDeps || state == EAssetState::Finalizing || IsSettled(state))
		{
			OutDone += bytes;   // read
		}
	};
	if (Request.bPinsHeld)
	{
		for (const HAsset pin : Request.Pins)
		{
			add(pin);
		}
	}
	else
	{
		for (const SRequestEntry& entry : Request.Entries)
		{
			if (entry.bResolved && Table.IsLive(entry.Slot))
			{
				add(entry.Slot);
			}
		}
	}
	OutTotal += Request.Unresolved;   // an id not known yet weighs a byte
}

void CStreamableManager::SImpl::ReleaseRequest (SRequest& Request, uint32 Index, bool bCancel)
{
	frt_assert(IsMainThread());
	Request.Callbacks.clear();   // Release and Cancel drop pending callbacks (§8.4)
	std::vector<HAsset> touched;
	if (bCancel)
	{
		touched = Request.Pins;
	}
	for (const SRequestEntry& entry : Request.Entries)
	{
		if (entry.bRefHeld && Table.IsLive(entry.Slot))
		{
			Table.ReleaseRef(entry.Slot, ESlotCount::Public);
			if (bCancel)
			{
				touched.push_back(entry.Slot);
			}
		}
	}
	DropPins(Request);
	Request.Entries.clear();
	Request.Flags.store(0u, std::memory_order_relaxed);
	Request.Generation.store(0u, std::memory_order_release);
	FreeRequests.push_back(Index);
	--OpenRequests;

	if (bCancel)
	{
		// Cancel acts at once (§8.4): a load nobody pins or holds any more stops now - its reads cancelled (CancelSlot reaches
		// only its own group), its decode dropped - and its slot is freed. Never Failed (§8.5 step 5). A freed owner drops
		// its private refs, so its dependencies may be free to go too: again until nothing more goes.
		for (bool bFreed = true; bFreed;)
		{
			bFreed = false;
			for (const HAsset slot : touched)
			{
				if (!Table.IsLive(slot) || Table.GetCount(slot, ESlotCount::Public) != 0u || Table.GetCount(slot, ESlotCount::Private) != 0u
					|| Table.GetCount(slot, ESlotCount::InFlight) != 0u)
				{
					continue;
				}
				const EAssetState state = Table.GetState(slot);
				if (state != EAssetState::Queued && state != EAssetState::Building && state != EAssetState::Reading && state != EAssetState::Decoding
					&& state != EAssetState::WaitingDeps && state != EAssetState::Finalizing)
				{
					continue;
				}
				if (SSlotLoad* load = LoadOf(slot))
				{
					AbortLoad(slot, *load);
				}
				FreeSlotNow(slot);
				bFreed = true;
			}
		}
	}
}

void CStreamableManager::SImpl::SetRequestPriority (SRequest& Request, ELoadPriority Priority)
{
	Request.Priority = Priority;
	for (const HAsset pin : Request.Pins)
	{
		RaiseSlotPriority(pin, Priority);
	}
	for (const SRequestEntry& entry : Request.Entries)
	{
		if (entry.bResolved)
		{
			RaiseSlotPriority(entry.Slot, Priority);
		}
	}
	if (Request.bAdmissionHeld && Priority >= ELoadPriority::High)
	{
		ResolveEntries(Request);   // decision 20: an escalated request is admitted at once
	}
}

bool CStreamableManager::SImpl::WaitForRequests (std::span<const std::pair<uint32, uint32>> Requests, double TimeoutSeconds)
{
	frt_assert(IsMainThread());
	uint64 newest = 0u;
	std::vector<std::pair<uint32, uint32>> targets;
	for (const auto& [index, generation] : Requests)
	{
		if (SRequest* request = FindRequest(index, generation))
		{
			// Decision 20: every wait escalates what it waits for to High.
			if (request->Priority < ELoadPriority::High)
			{
				SetRequestPriority(*request, ELoadPriority::High);
			}
			newest = std::max(newest, request->Sequence);
			targets.emplace_back(index, generation);
		}
	}
	const auto done = [&] ()
	{
		for (const auto& [index, generation] : targets)
		{
			const SRequest* request = FindRequest(index, generation);
			if (request != nullptr && !request->IsComplete())
			{
				return false;
			}
		}
		return true;
	};
	if (done())
	{
		return true;
	}
	// The wait's finalize scope (§8.4 "Issue order in waits"): interactively its own closure; deterministically every
	// load keyed up to the newest request it waits for, in issue order.
	std::vector<std::pair<uint32, uint32>> savedTargets = std::move(WaitTargets);
	const SIssueOrder savedMaxKey = WaitMaxKey;
	WaitTargets = targets;
	WaitMaxKey = SIssueOrder { newest, ~0ull };
	const bool bDone = PumpUntil(done, TimeoutSeconds, EPumpScope::Wait);
	WaitTargets = std::move(savedTargets);
	WaitMaxKey = savedMaxKey;
	return bDone;
}

uint32 CStreamableManager::SImpl::RunCallbacks ()
{
	// Step 9 (§8.4): the ready callbacks move into a local list first, so a request made, released or completed by a
	// callback (a nested wait included) takes effect for the next Pump's list, never this one's.
	struct SReady
	{
		uint32 Index = 0u;
		uint32 Generation = 0u;
		std::vector<TUniqueFunction<void (CStreamableHandle&)>> Callbacks;
	};
	std::vector<SReady> ready;
	for (uint32 index = 0u; index < RequestHighWater; ++index)
	{
		SRequest* request = GetRequest(index);
		if (request == nullptr || request->Generation.load(std::memory_order_relaxed) == 0u || !request->IsComplete() || request->Callbacks.empty())
		{
			continue;
		}
		ready.push_back(SReady { index, request->Generation.load(std::memory_order_relaxed), std::move(request->Callbacks) });
		request->Callbacks.clear();
	}
	const bool bWasInCallbacks = bInCallbacks;
	bInCallbacks = true;
	uint32 ran = 0u;
	for (SReady& entry : ready)
	{
		for (TUniqueFunction<void (CStreamableHandle&)>& callback : entry.Callbacks)
		{
			if (FindRequest(entry.Index, entry.Generation) == nullptr)
			{
				break;   // released or cancelled by an earlier callback: its pending callbacks are dropped
			}
			++ran;
			// The request's handle, borrowed: what the callback does to it acts on the request; afterwards the borrowed
			// handle lets go without releasing, unless the callback moved another request into it.
			CStreamableHandle borrowed;
			borrowed.Index = entry.Index;
			borrowed.Generation = entry.Generation;
			callback(borrowed);
			if (borrowed.Index == entry.Index && borrowed.Generation == entry.Generation)
			{
				borrowed.Index = 0u;
				borrowed.Generation = 0u;
			}
		}
	}
	bInCallbacks = bWasInCallbacks;
	return ran;
}

bool CStreamableManager::SImpl::EndPhase (uint32 Phase, double TimeoutSeconds)
{
	const auto it = std::find_if(Phases.begin(), Phases.end(), [&] (const SLoadingPhase& Entry) { return Entry.Id == Phase; });
	if (it == Phases.end())
	{
		return true;
	}
	const std::vector<std::pair<uint32, uint32>> requests = it->Requests;
	const bool bDone = WaitForRequests(requests, TimeoutSeconds);
	const auto again = std::find_if(Phases.begin(), Phases.end(), [&] (const SLoadingPhase& Entry) { return Entry.Id == Phase; });
	if (again != Phases.end())
	{
		Phases.erase(again);
	}
	return bDone;
}


// ---------------- CStreamableHandle ----------------

CStreamableHandle::CStreamableHandle (CStreamableHandle&& Other) noexcept
	: Index(std::exchange(Other.Index, 0u))
	, Generation(std::exchange(Other.Generation, 0u))
{}

CStreamableHandle& CStreamableHandle::operator= (CStreamableHandle&& Other) noexcept
{
	if (this != &Other)
	{
		Release();
		Index = std::exchange(Other.Index, 0u);
		Generation = std::exchange(Other.Generation, 0u);
	}
	return *this;
}

CStreamableHandle::~CStreamableHandle ()
{
	Release();
}

bool CStreamableHandle::IsValid () const noexcept
{
	return Generation != 0u;
}

bool CStreamableHandle::IsComplete () const
{
	const CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	const SRequest* request = impl != nullptr ? impl->FindRequest(*this) : nullptr;
	return request == nullptr || request->IsComplete();
}

bool CStreamableHandle::HasFailures () const
{
	const CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	const SRequest* request = impl != nullptr ? impl->FindRequest(*this) : nullptr;
	return request != nullptr && (request->Flags.load(std::memory_order_acquire) & SRequest::FlagFailures) != 0u;
}

float CStreamableHandle::GetProgress () const
{
	const CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	const SRequest* request = impl != nullptr ? impl->FindRequest(*this) : nullptr;
	if (request == nullptr || request->IsComplete())
	{
		return 1.0f;
	}
	return static_cast<float>(request->ProgressPermille.load(std::memory_order_relaxed)) / 1000.0f;
}

void CStreamableHandle::SetPriority (ELoadPriority Priority)
{
	CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	if (SRequest* request = impl != nullptr ? impl->FindRequest(*this) : nullptr)
	{
		impl->SetRequestPriority(*request, Priority);
	}
}

void CStreamableHandle::Release ()
{
	if (Generation == 0u)
	{
		return;
	}
	CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	if (SRequest* request = impl != nullptr ? impl->FindRequest(*this) : nullptr)
	{
		impl->ReleaseRequest(*request, Index, false);
	}
	Index = 0u;
	Generation = 0u;
}

void CStreamableHandle::Cancel ()
{
	if (Generation == 0u)
	{
		return;
	}
	CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	if (SRequest* request = impl != nullptr ? impl->FindRequest(*this) : nullptr)
	{
		impl->ReleaseRequest(*request, Index, true);
	}
	Index = 0u;
	Generation = 0u;
}

bool CStreamableHandle::WaitUntilComplete (double TimeoutSeconds)
{
	CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	if (impl == nullptr || impl->FindRequest(*this) == nullptr)
	{
		return true;
	}
	const std::pair<uint32, uint32> self { Index, Generation };
	return impl->WaitForRequests(std::span<const std::pair<uint32, uint32>>(&self, 1u), TimeoutSeconds);
}

uint32 CStreamableHandle::GetNum () const
{
	const CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	const SRequest* request = impl != nullptr ? impl->FindRequest(*this) : nullptr;
	return request != nullptr ? static_cast<uint32>(request->Entries.size()) : 0u;
}

SAssetId64 CStreamableHandle::GetId (uint32 InIndex) const
{
	const CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	const SRequest* request = impl != nullptr ? impl->FindRequest(*this) : nullptr;
	return request != nullptr && InIndex < request->Entries.size() ? request->Entries[InIndex].Id : SAssetId64 {};
}

HAsset CStreamableHandle::GetSlot (uint32 InIndex) const
{
	const CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	const SRequest* request = impl != nullptr ? impl->FindRequest(*this) : nullptr;
	if (request == nullptr || InIndex >= request->Entries.size())
	{
		return {};
	}
	frt_assert(impl->IsMainThread());
	const HAsset slot = request->Entries[InIndex].Slot;
	return impl->Table.IsLive(slot) ? slot : HAsset {};
}

void CStreamableHandle::OnComplete (TUniqueFunction<void (CStreamableHandle&)> Callback)
{
	CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	if (SRequest* request = impl != nullptr ? impl->FindRequest(*this) : nullptr; request != nullptr && Callback)
	{
		frt_assert(impl->IsMainThread());
		request->Callbacks.push_back(std::move(Callback));
	}
}

FStringView CStreamableHandle::GetDebugName () const
{
	const CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	const SRequest* request = impl != nullptr ? impl->FindRequest(*this) : nullptr;
	return request != nullptr ? request->DebugName.View() : FStringView();
}

CStreamableHandle CStreamableHandle::Combine (std::span<CStreamableHandle> Handles)
{
	CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	if (impl == nullptr)
	{
		return {};
	}
	// One request over every entry of Handles, at the highest of their priorities: it pins and holds the same slots
	// (they keep their own requests), so it completes when they all have.
	std::vector<SRequestEntry> entries;
	ELoadPriority priority = ELoadPriority::Background;
	FString file;
	uint32 line = 0u;
	for (const CStreamableHandle& handle : Handles)
	{
		const SRequest* request = impl->FindRequest(handle);
		if (request == nullptr)
		{
			continue;
		}
		priority = std::max(priority, request->Priority);
		if (file.IsEmpty())
		{
			file = request->RequesterFile;
			line = request->RequesterLine;
		}
		for (const SRequestEntry& entry : request->Entries)
		{
			SRequestEntry copy;
			copy.Id = entry.Id;
			copy.Path = entry.Id.IsValid() ? FString() : entry.Path;   // a path that resolved to no id stays a path
			entries.push_back(std::move(copy));
		}
	}
	return impl->MakeRequest(entries, priority, file, line);
}


// ---------------- SLoadingPhaseScope ----------------

SLoadingPhaseScope::SLoadingPhaseScope (SLoadingPhaseScope&& Other) noexcept
	: Manager(std::exchange(Other.Manager, nullptr))
	, Phase(std::exchange(Other.Phase, 0u))
{}

SLoadingPhaseScope& SLoadingPhaseScope::operator= (SLoadingPhaseScope&& Other) noexcept
{
	if (this != &Other)
	{
		End();
		Manager = std::exchange(Other.Manager, nullptr);
		Phase = std::exchange(Other.Phase, 0u);
	}
	return *this;
}

SLoadingPhaseScope::~SLoadingPhaseScope ()
{
	End();
}

bool SLoadingPhaseScope::End (double TimeoutSeconds)
{
	CStreamableManager* const manager = std::exchange(Manager, nullptr);
	const uint32 phase = std::exchange(Phase, 0u);
	if (manager == nullptr || manager != detail::GetCurrentStreamableManager())
	{
		return true;   // ended already, or its manager is gone
	}
	return manager->Impl->EndPhase(phase, TimeoutSeconds);
}

bool SLoadingPhaseScope::IsActive () const noexcept
{
	return Manager != nullptr;
}
}
