#include "Assets/Runtime/LoadPipeline.h"

#include <algorithm>
#include <utility>

#include "Asserts.h"
#include "Assets/BundleNames.h"
#include "BuildConfig.h"
#include "Log/Log.h"
#include "Platform/Timestamp.h"


// The request table behind CStreamableHandle (LoadPipeline.h, AssetManager-Design §8.4, §8.7, §8.11; M6 decisions 19, 20,
// 52, 53; piece G6): requests, their entries, admission, pins and callbacks, bundle requests (their expansion and its
// changes, §10.3, §10.4), loading phases and the waits over requests. A handle is (index, generation) into the current
// manager's table; generations come from one process-wide counter, so a handle of an earlier manager never names a request of
// a later one.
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
	}
	while (generation == 0u);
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

[[nodiscard]] uint32 CountUnresolved (const SRequest& Request) noexcept
{
	return static_cast<uint32>(std::count_if(
		Request.Entries.begin(), Request.Entries.end(), [] (const SRequestEntry& Entry) { return !Entry.bResolved; }));
}

// The place of Name in Names, compared under the portable fold; SEntryOrigin::None when it is not there.
[[nodiscard]] uint32 FindBundleName (std::span<const FString> Names, FStringView Name) noexcept
{
	for (uint32 i = 0u; i < Names.size(); ++i)
	{
		if (SStringEqualIgnoreCase {}(Names[i], Name))
		{
			return i;
		}
	}
	return SEntryOrigin::None;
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

CStreamableHandle CStreamableManager::SImpl::MakeRequest (
	std::span<const SRequestEntry> Entries,
	ELoadPriority Priority,
	FStringView File,
	uint32 Line,
	uint32 SetTag,
	std::unique_ptr<SRequestExpansion> Expansion)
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
			log::Error(
				log::Assets,
				"the streamable manager holds {} open requests, as many as it can: a request from {}:{} is refused",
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
	request.bAwaitsLabels = false;   // the record's last request may have ended while it waited
	request.Callbacks.clear();
	request.DebugName = MakeDebugName(File, Line);
	request.RequesterFile = File;
	request.RequesterLine = Line;
	request.RequesterAddress = reinterpret_cast<uintptr_t>(File.GetData());
	request.SetTag = SetTag;
	request.bAdmitted = false;
	request.bAdmissionHeld = false;
	request.bOverrunLogged = false;
	request.Expansion = std::move(Expansion);
	OpenExpansions += request.Expansion != nullptr ? 1u : 0u;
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
	if (Request.Expansion != nullptr && !PrepareExpansion(Request))
	{
		return;   // a bundle request that cannot know its entries yet
	}
	if (bGated)
	{
		Request.Unresolved = CountUnresolved(Request);   // a module barrier's gate: queued until its resume (§6.7 step 1)
		return;
	}
	if (!AdmitRequest(Request))
	{
		if (Request.Expansion != nullptr)
		{
			ReleaseLeaving(Request);   // it may be what keeps the pool over its budget: the request would wait for itself
		}
		ReserveEntries(Request);
		Request.Unresolved = CountUnresolved(Request);   // held by admission control (decision 20): no closure, no pin
		return;
	}
	const bool bScanComplete = Catalog.IsInitialScanComplete();
	std::vector<HAsset> started;
	uint32 unresolved = 0u;
	Request.bAwaitsLabels = false;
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
			FString noLabels;
			if (const UnlabelledAsset_D asset = Catalog.FindUnlabelledAsset(entry.Id, entry.Path); asset.Id.IsValid())
			{
				if (AwaitsLabels(asset, Request.Priority, noLabels))
				{
					++unresolved;   // its file's labels are pending: not known yet either
					Request.bAwaitsLabels = true;
					continue;
				}
			}
			// Unknown once the scan is complete: one Failed slot per id, so asking again stays silent (§8.9). One made now is
			// keyed as its entry's only load, so its LOAD001 is published after the loads asked for before it.
			slot = CreateUnknownSlot(
				entry.Id, entry.Path, Request, SIssueOrder { Request.Sequence, static_cast<uint64>(i) << 32u }, started,
				noLabels);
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
	// High and Critical go at once, the overrun said once per request. A request with nothing to resolve needs nothing: an
	// empty one, a combined one of slots its sources hold, a changed one that only lets go.
	if (Request.bAdmitted
		|| std::all_of(
			Request.Entries.begin(), Request.Entries.end(),
			[] (const SRequestEntry& Entry) { return Entry.bResolved; }))
	{
		Request.bAdmitted = true;
		Request.bAdmissionHeld = false;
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
		log::Warning(
			log::Assets, "{} is over its budget ({} of {} bytes): a {} request from {} is admitted anyway",
			overBudget->GetName(), overBudget->GetResidentBytes(), overBudget->GetBudgetBytes(),
			Request.Priority == ELoadPriority::Critical ? "Critical" : "High", DescribeRequester(Request));
	}
	Request.bAdmitted = true;
	Request.bAdmissionHeld = false;
	return true;
}

bool CStreamableManager::SImpl::StartsNoLoad (const SRequest& Request) const
{
	for (const SRequestEntry& entry : Request.Entries)
	{
		if (entry.bResolved)
		{
			continue;   // it loads or has loaded already
		}
		const SAssetId64 canonical = ResolveEntryId(entry);
		const HAsset slot = canonical.IsValid() ? Table.Find(canonical) : HAsset {};
		const SSlotLoad* load = LoadOf(slot);
		if (load == nullptr)
		{
			return false;
		}
		const EAssetState state = Table.GetState(slot);
		const bool bLoading = load->bActive && !load->bReserved && state != EAssetState::Ready
			&& state != EAssetState::Cached && state != EAssetState::Failed && state != EAssetState::Unbound;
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
		if (request != nullptr && request->Generation.load(std::memory_order_relaxed) != 0u
			&& request->Unresolved != 0u)
		{
			pending.emplace_back(request->Sequence, index);
		}
	}
	std::sort(pending.begin(), pending.end());
	uint32 resolved = 0u;
	for (const auto& [sequence, index] : pending)
	{
		SRequest* request = GetRequest(index);
		if (request == nullptr || request->Generation.load(std::memory_order_relaxed) == 0u
			|| request->Unresolved == 0u)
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
		held +=
			request != nullptr && request->Generation.load(std::memory_order_relaxed) != 0u && request->bAdmissionHeld
				? 1u
				: 0u;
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
		if (request == nullptr || request->Generation.load(std::memory_order_relaxed) == 0u)
		{
			continue;
		}
		if (const uint8 flags = request->Flags.load(std::memory_order_acquire); (flags & SRequest::FlagComplete) != 0u)
		{
			if ((flags & SRequest::FlagFailures) != 0u && HoldsOnlyLoaded(*request))
			{
				request->Flags.store(SRequest::FlagComplete, std::memory_order_release);   // what failed loaded in its slot after all
			}
			continue;
		}
		bool bDone = request->Unresolved == 0u;
		bool bFailures = false;
		if (request->Expansion != nullptr)
		{
			bFailures = request->Expansion->bQueryFailed;
			if (!request->Expansion->Leaving.empty() && AreAdditionsSettled(*request))
			{
				ReleaseLeaving(*request);
			}
		}
		for (const SRequestEntry& entry : request->Entries)
		{
			if (!entry.bResolved)
			{
				continue;
			}
			if (!Table.IsLive(entry.Slot))
			{
				bFailures = true;   // no slot: a place that failed, or none could be made (a full table)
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
			request->Flags.store(
				SRequest::FlagComplete | (bFailures ? SRequest::FlagFailures : 0u), std::memory_order_release);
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

bool CStreamableManager::SImpl::HoldsOnlyLoaded (const SRequest& Request) const
{
	return (Request.Expansion == nullptr || !Request.Expansion->bQueryFailed)
		&& std::all_of(Request.Entries.begin(), Request.Entries.end(), [&] (const SRequestEntry& Entry)
	{
		if (!Table.IsLive(Entry.Slot))
		{
			return false;
		}
		const EAssetState state = Table.GetState(Entry.Slot);
		return state == EAssetState::Ready || state == EAssetState::Cached;
	});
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
		if (state == EAssetState::Decoding || state == EAssetState::WaitingDeps || state == EAssetState::Finalizing
			|| IsSettled(state))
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

void CStreamableManager::SImpl::EndRequest (uint32 Index, uint32 Generation, bool bCancel)
{
	SImpl* const impl = Generation != 0u ? GetCurrent() : nullptr;
	if (SRequest* const request = impl != nullptr ? impl->FindRequest(Index, Generation) : nullptr)
	{
		impl->ReleaseRequest(*request, Index, bCancel);
	}
}

void CStreamableManager::SImpl::ReleaseRequest (SRequest& Request, uint32 Index, bool bCancel)
{
	frt_assert(IsMainThread());
	// Release and Cancel drop pending callbacks (§8.4). They die at the very end, when the record is whole again and free and
	// nothing here is used any more: what a callback owns goes with it, which may be this request's own handle, or an object that
	// ends or makes other requests.
	const std::vector<TUniqueFunction<void(CStreamableHandle&)>> dropped = std::exchange(Request.Callbacks, {});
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
	if (Request.Expansion != nullptr)
	{
		// What an unfinished change was about to let go: settled, so it only drops to the soft cache.
		for (const SRequestEntry& entry : Request.Expansion->Leaving)
		{
			if (entry.bRefHeld && Table.IsLive(entry.Slot))
			{
				Table.ReleaseRef(entry.Slot, ESlotCount::Public);
			}
		}
		Request.Expansion.reset();
		--OpenExpansions;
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
				if (!Table.IsLive(slot) || Table.GetCount(slot, ESlotCount::Public) != 0u
					|| Table.GetCount(slot, ESlotCount::Private) != 0u
					|| Table.GetCount(slot, ESlotCount::InFlight) != 0u)
				{
					continue;
				}
				const EAssetState state = Table.GetState(slot);
				if (state != EAssetState::Queued && state != EAssetState::Building && state != EAssetState::Reading
					&& state != EAssetState::Decoding && state != EAssetState::WaitingDeps
					&& state != EAssetState::Finalizing)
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

bool CStreamableManager::SImpl::WaitForRequests (
	std::span<const std::pair<uint32, uint32>> Requests,
	double TimeoutSeconds)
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
		std::vector<TUniqueFunction<void(CStreamableHandle&)>> Callbacks;
	};
	std::vector<SReady> ready;
	for (uint32 index = 0u; index < RequestHighWater; ++index)
	{
		SRequest* request = GetRequest(index);
		if (request == nullptr || request->Generation.load(std::memory_order_relaxed) == 0u || !request->IsComplete()
			|| request->Callbacks.empty())
		{
			continue;
		}
		ready.push_back(
			SReady { index, request->Generation.load(std::memory_order_relaxed), std::move(request->Callbacks) });
		request->Callbacks.clear();
	}
	const bool bWasInCallbacks = bInCallbacks;
	bInCallbacks = true;
	uint32 ran = 0u;
	for (SReady& entry : ready)
	{
		for (auto callback = entry.Callbacks.begin(); callback != entry.Callbacks.end(); ++callback)
		{
			SRequest* const request = FindRequest(entry.Index, entry.Generation);
			if (request == nullptr)
			{
				break;   // released or cancelled by an earlier callback: its pending callbacks are dropped
			}
			if (!request->IsComplete())
			{
				// An earlier callback changed its bundles and the new part still loads: the rest wait for that, ahead of any
				// registered since.
				request->Callbacks.insert(
					request->Callbacks.begin(), std::make_move_iterator(callback),
					std::make_move_iterator(entry.Callbacks.end()));
				break;
			}
			++ran;
			// The request's handle, borrowed: what the callback does to it acts on the request; afterwards the borrowed
			// handle lets go without releasing, unless the callback moved another request into it.
			CStreamableHandle borrowed;
			borrowed.Index = entry.Index;
			borrowed.Generation = entry.Generation;
			(*callback)(borrowed);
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
	const auto it =
		std::find_if(Phases.begin(), Phases.end(), [&] (const SLoadingPhase& Entry) { return Entry.Id == Phase; });
	if (it == Phases.end())
	{
		return true;
	}
	const std::vector<std::pair<uint32, uint32>> requests = it->Requests;
	const bool bDone = WaitForRequests(requests, TimeoutSeconds);
	const auto again =
		std::find_if(Phases.begin(), Phases.end(), [&] (const SLoadingPhase& Entry) { return Entry.Id == Phase; });
	if (again != Phases.end())
	{
		if (!again->Requests.empty())
		{
			++PhaseTotals.Count;
			PhaseTotals.Seconds += platform::TimestampToSeconds(platform::ReadTimestamp()) - again->Begin;
			if (std::find(PhaseTotals.Names.begin(), PhaseTotals.Names.end(), again->Name) == PhaseTotals.Names.end())
			{
				PhaseTotals.Names.push_back(again->Name);
			}
		}
		Phases.erase(again);
	}
	return bDone;
}


// ---------------- Bundle requests ----------------

CStreamableHandle CStreamableManager::SImpl::MakeBundleRequest (
	SRequestPart Part,
	bool bFixed,
	ELoadPriority Priority,
	FStringView File,
	uint32 Line,
	uint32 SetTag)
{
	auto expansion = std::make_unique<SRequestExpansion>();
	expansion->bFixed = bFixed;
	std::vector<SRequestEntry> entries(Part.Roots.size());
	for (uint32 i = 0u; i < Part.Roots.size(); ++i)
	{
		entries[i].Id = Part.Roots[i].Id;
		expansion->Origins.push_back(SEntryOrigin { 0u, i, SEntryOrigin::None, true });
	}
	expansion->Parts.push_back(std::move(Part));
	return MakeRequest(entries, Priority, File, Line, SetTag, std::move(expansion));
}

std::vector<FString> CStreamableManager::SImpl::CopyBundleNames (std::span<const FStringView> Names)
{
	std::vector<FString> names;
	for (const FStringView name : Names)
	{
		if (!name.IsEmpty() && FindBundleName(names, name) == SEntryOrigin::None)
		{
			names.emplace_back(name);
		}
	}
	return names;
}

void CStreamableManager::SImpl::ExpandPart (
	SRequestPart& Part,
	uint32 PartIndex,
	SRequest* Request,
	SRequestTarget& Out)
{
	const auto sayOnce = [&] (FString Key, auto&& Say)
	{
		if (Request != nullptr && Request->Expansion->Said.insert(std::move(Key)).second)
		{
			Say(DescribeRequester(*Request));
		}
	};
	std::unordered_set<uint64> seen;   // the assets this part lists already

	if (Part.Query != nullptr)
	{
		std::vector<SAssetId64> ids;
		if (!(*Part.Query)(ids))
		{
			Out.bQueryFailed = true;
			return;
		}
		for (const SAssetId64 id : ids)
		{
			if (seen.insert(id.Value).second)
			{
				SRequestTarget::SEntry& entry = Out.Entries.emplace_back();
				entry.Id = id;
				entry.Origin = SEntryOrigin { PartIndex, SEntryOrigin::None, SEntryOrigin::None };
			}
		}
		return;
	}

	// The primary assets, each at its place. One that was decided before (a request that is expanded again) stays what it was:
	// a failed one is not tried again, and one whose record went keeps what it loaded.
	std::vector<uint32> current(Part.Roots.size(), SEntryOrigin::None);
	if (Request != nullptr)
	{
		const std::vector<SEntryOrigin>& origins = Request->Expansion->Origins;
		for (uint32 i = 0u; i < origins.size(); ++i)
		{
			if (origins[i].Part == PartIndex && origins[i].Bundle == SEntryOrigin::None
				&& origins[i].Root != SEntryOrigin::None && Request->Entries[i].bResolved)
			{
				current[origins[i].Root] = i;
			}
		}
	}
	struct SStep
	{
		SAssetId64 Asset;
		uint32 Root = 0u;
		uint32 Bundle = 0u;
	};
	// A primary asset that this request cannot get brings no members: they would be loaded and held for nothing. (Without a
	// request nobody asks for the slot yet, and who holds it now may have let go by then.)
	const auto isRefused = [&] (HAsset Slot)
	{
		if (Request == nullptr || !IsHeldAsAnotherAsset(Slot))
		{
			return false;
		}
		Out.Refused.push_back(Slot);
		return true;
	};
	std::vector<std::pair<SAssetId64, uint32>> roots;   // those whose bundles are read, with their places
	SPrimaryAssetId primary;
	for (uint32 i = 0u; i < Part.Roots.size(); ++i)
	{
		SRequestRoot& root = Part.Roots[i];
		SRequestTarget::SEntry& entry = Out.Entries.emplace_back();
		entry.Origin = SEntryOrigin { PartIndex, i, SEntryOrigin::None };
		SAssetId64 asset;
		if (root.Id.IsValid())
		{
			asset = Catalog.ResolveAlias(root.Id);
		}
		else if (root.Name.IsValid() && current[i] == SEntryOrigin::None)
		{
			asset =
				Catalog.ResolvePrimary(GetPrimaryAliasName(root.Name.AliasId), root.Name.Name).value_or(SAssetId64 {});
			if (asset.IsValid() && Request != nullptr)
			{
				root.Id = asset;   // from now on it is this asset, whatever it is called later
				ForgetUnknownPath(DescribeRoot(SRequestRoot { SAssetId64 {}, root.Name }));
			}
		}
		const bool bPrimary = asset.IsValid() && Catalog.GetPrimaryId(asset, primary);
		if (current[i] != SEntryOrigin::None)
		{
			entry.Keep = current[i];
			entry.Id = Request->Entries[current[i]].Id;
		}
		else if (bPrimary)
		{
			entry.Id = asset;
		}
		else if (asset.IsValid())
		{
			entry.Id = root.Id.IsValid() ? root.Id : asset;
			entry.bFailed = true;
			sayOnce(FString::Format("root {}", i), [&] (const FString& Where)
			{
				log::Error(
					log::Assets,
					"the request for primary assets from {}: {} is not one, so it is not loaded (CStreamableManager::Request or a "
					"load set loads a plain asset)",
					Where, DebugNameOf(asset));
			});
		}
		else if (root.Id.IsValid())
		{
			entry.Id = root.Id;   // no asset the catalog holds: its Failed slot says so
		}
		else if (root.Name.IsValid())
		{
			entry.Path = DescribeRoot(root);   // the same, by its name
		}
		else
		{
			entry.bFailed = true;
			sayOnce(FString::Format("root {}", i), [&] (const FString& Where)
			{
				log::Error(log::Assets, "the request for primary assets from {}: number {} of them is null", Where, i);
			});
		}
		if (const SAssetId64 watched = asset.IsValid() ? asset : root.Id; watched.IsValid())
		{
			Out.Visited.push_back(watched.Value);
		}
		const HAsset slot = entry.Keep != SEntryOrigin::None ? Request->Entries[entry.Keep].Slot : Table.Find(asset);
		if (bPrimary && !entry.bFailed && (entry.Keep == SEntryOrigin::None || Table.IsLive(slot)))
		{
			// A refused slot may be that of an id which became another name of the asset. The asset itself has another slot then, so
			// it is not in the list yet: a bundle that names it adds it.
			const bool bRefused = isRefused(slot);
			if (!bRefused || slot == Table.Find(asset))
			{
				seen.insert(asset.Value);
				seen.insert(entry.Id.Value);
			}
			if (!bRefused)
			{
				roots.emplace_back(asset, i);
			}
		}
	}

	// Breadth first: a bundle's members by id, then those of the members that are primary themselves, under the same name.
	const auto hashStep = [] (const std::pair<uint64, uint32>& Key)
	{
		return static_cast<size_t>(Key.first ^ (uint64(Key.second) * 0x9E3779B97F4A7C15ull));
	};
	std::unordered_set<std::pair<uint64, uint32>, decltype(hashStep)> read(0u, hashStep);   // (asset, bundle)
	std::vector<bool> known(Part.Bundles.size(), false);
	std::vector<SStep> steps;
	for (const auto& [asset, root] : roots)
	{
		const std::optional<SCatalogEntry> record = Catalog.Find(asset);
		const std::span<const FString> declared =
			GetDeclaredBundles(record.has_value() ? record->Type : reflect::InvalidTypeId);
		for (uint32 bundle = 0u; bundle < Part.Bundles.size(); ++bundle)
		{
			known[bundle] = known[bundle] || FindBundleName(declared, Part.Bundles[bundle]) != SEntryOrigin::None;
			if (read.emplace(asset.Value, bundle).second)
			{
				steps.push_back(SStep { asset, root, bundle });
			}
		}
	}
	const size_t rootSteps = steps.size();
	std::vector<SAssetId64> members;
	for (size_t i = 0u; i < steps.size(); ++i)
	{
		const SStep step = steps[i];
		const FString& bundle = Part.Bundles[step.Bundle];
		members.clear();
		const bool bHas =
			Catalog.ForEachBundleMember(step.Asset, bundle, [&] (SAssetId64 Member) { members.push_back(Member); });
		known[step.Bundle] = known[step.Bundle] || (bHas && i < rootSteps);
		const auto sayLeftOut = [&] (SAssetId64 Member)
		{
			if (Request == nullptr)
			{
				return;
			}
			// Not shipped is the author's choice, and a sub-asset whose file's labels are pending joins the request once they are
			// there. That they cannot be had is a fault, which has its reason, and an id that no file explains is a mistake.
			FString which = "names no asset";
			bool bExpected = false;
			if (Catalog.Find(Member).has_value())
			{
				which = "the cook does not ship";
				bExpected = true;
			}
			else if (const UnlabelledAsset_D asset = Catalog.FindUnlabelledAsset(Member, FStringView());
				asset.Id.IsValid())
			{
				FString why;
				bExpected = AwaitsLabels(asset, Request->Priority, why);
				which = bExpected
					? FString("waits for its file's labels")
					: FString::Format("is a sub-asset of a file whose labels are not known: {}", why);
			}
			sayOnce(FString::Format("member {:016x} {}", Member.Value, which), [&] (const FString& Where)
			{
				const FString line = FString::Format(
					"the request for primary assets from {}: bundle {} of {} leaves out {}, which {}", Where, bundle,
					DebugNameOf(step.Asset), DebugNameOf(Member), which);
				if (bExpected)
				{
					log::Info(log::Assets, "{}", line);
				}
				else
				{
					log::Warning(log::Assets, "{}", line);
				}
			});
		};
		for (const SAssetId64 listed : members)
		{
			const SAssetId64 member = Catalog.ResolveAlias(listed);
			if (!member.IsValid())
			{
				sayLeftOut(listed);
				continue;
			}
			if (seen.insert(member.Value).second)
			{
				SRequestTarget::SEntry& entry = Out.Entries.emplace_back();
				entry.Id = member;
				entry.Origin = SEntryOrigin { PartIndex, step.Root, step.Bundle };
			}
			if (Catalog.GetPrimaryId(member, primary) && read.emplace(member.Value, step.Bundle).second)
			{
				Out.Visited.push_back(member.Value);
				if (!isRefused(Table.Find(member)))
				{
					steps.push_back(SStep { member, step.Root, step.Bundle });
				}
			}
		}
		if (Request != nullptr)
		{
			Catalog.ForEachOmittedBundleMember(step.Asset, bundle, sayLeftOut);
		}
	}
	for (uint32 bundle = 0u; bundle < Part.Bundles.size() && !roots.empty(); ++bundle)
	{
		if (!known[bundle])
		{
			sayOnce(FString::Format("bundle {}", Part.Bundles[bundle].FoldCase()), [&] (const FString& Where)
			{
				log::Warning(
					log::Assets, "the request for primary assets from {}: no type of them declares the bundle {}",
					Where, Part.Bundles[bundle]);
			});
		}
	}
}

void CStreamableManager::SImpl::ExpandRequest (SRequest& Request, SRequestTarget& Out)
{
	// A combined request's own entries keep their places between the parts.
	SRequestExpansion& expansion = *Request.Expansion;
	std::vector<uint32> own;
	for (uint32 i = 0u; i < expansion.Origins.size(); ++i)
	{
		if (expansion.Origins[i].Part == SEntryOrigin::None)
		{
			own.push_back(i);
		}
	}
	size_t next = 0u;
	const auto takeOwn = [&] (size_t End)
	{
		for (; next < std::min(End, own.size()); ++next)
		{
			SRequestTarget::SEntry& entry = Out.Entries.emplace_back();
			entry.Id = Request.Entries[own[next]].Id;
			entry.Keep = own[next];
		}
	};
	for (uint32 part = 0u; part < expansion.Parts.size(); ++part)
	{
		takeOwn(expansion.Parts[part].Position);
		ExpandPart(expansion.Parts[part], part, &Request, Out);
	}
	takeOwn(own.size());
	std::sort(Out.Visited.begin(), Out.Visited.end());
	Out.Visited.erase(std::unique(Out.Visited.begin(), Out.Visited.end()), Out.Visited.end());
}

bool CStreamableManager::SImpl::CanExpandRequests () const
{
	return !bGated && ExpandableEpoch == FirstBoundEpoch && Catalog.IsInitialScanComplete();
}

bool CStreamableManager::SImpl::AllowExpansion ()
{
	if (std::exchange(ExpandableEpoch, FirstBoundEpoch) == FirstBoundEpoch)
	{
		return false;
	}
	// Counted here, before anything is admitted: the barrier unloaded the module's payloads, so a pool may have room now for
	// what it held back, and the change feed names the module's records only in the next pump or wait round, if at all.
	++CatalogChanges;
	return true;
}

void CStreamableManager::SImpl::ExpandWaitingRequests ()
{
	if (AllowExpansion())
	{
		(void)ResolvePendingRequests();
		(void)AdvanceLoads();
	}
}

bool CStreamableManager::SImpl::PrepareExpansion (SRequest& Request)
{
	SRequestExpansion& expansion = *Request.Expansion;
	if (!CanExpandRequests())
	{
		// The expansion itself counts, for the entries it will make are not there to count: the request is not complete.
		Request.Unresolved = CountUnresolved(Request) + (expansion.bPending ? 1u : 0u);
		return false;
	}
	const auto isLetGo = [this] (HAsset Slot) { return !IsHeldAsAnotherAsset(Slot); };   // no change of the catalog says so
	if (expansion.bPending
		|| (!Request.bAdmitted
			&& (expansion.ExpandedAt != CatalogChanges
				|| std::any_of(expansion.Refused.begin(), expansion.Refused.end(), isLetGo))))
	{
		(void)RetargetRequest(Request, SEntryOrigin::None);   // the first time, or what admission held may be something else now
	}
	return true;
}

void CStreamableManager::SImpl::TakeNewPlace (SRequest& Request, uint32 Index)
{
	Request.Sequence = NextRequestSequence++;
	Request.IssueFrame = CurrentFrame;
	const std::pair<uint32, uint32> key { Index, Request.Generation.load(std::memory_order_relaxed) };
	for (SLoadingPhase& phase : Phases)
	{
		if (std::find(phase.Requests.begin(), phase.Requests.end(), key) == phase.Requests.end())
		{
			phase.Requests.push_back(key);
		}
	}
	if (std::find(WaitTargets.begin(), WaitTargets.end(), key) != WaitTargets.end())
	{
		// Changed while a wait for it runs, by a type's Finalize or a registry callback: the wait goes up to the new place, or a
		// deterministic one would never finalize what the change added.
		WaitMaxKey = std::max(WaitMaxKey, SIssueOrder { Request.Sequence, ~0ull });
	}
}

bool CStreamableManager::SImpl::RetargetRequest (SRequest& Request, uint32 NewPlace)
{
	SRequestExpansion& expansion = *Request.Expansion;
	SRequestTarget target;
	ExpandRequest(Request, target);
	expansion.bPending = false;
	expansion.ExpandedAt = CatalogChanges;
	expansion.bWithoutModule = bModuleGone;
	expansion.Visited = std::move(target.Visited);
	expansion.Refused = std::move(target.Refused);
	const bool bQueryFailed = expansion.bSourceFailed || target.bQueryFailed;
	bool bChanged = std::exchange(expansion.bQueryFailed, bQueryFailed) != bQueryFailed;

	// What the request holds now, by id: its entries but those that stay where they are, then what an earlier change was about
	// to let go, which moves back when it is wanted again.
	std::vector<SRequestEntry> held = std::move(Request.Entries);
	std::vector<SEntryOrigin> heldOrigins = std::move(expansion.Origins);
	const size_t entryCount = held.size();
	held.insert(
		held.end(), std::make_move_iterator(expansion.Leaving.begin()),
		std::make_move_iterator(expansion.Leaving.end()));
	expansion.Leaving.clear();
	std::vector<bool> bTaken(held.size(), false);
	for (const SRequestTarget::SEntry& want : target.Entries)
	{
		if (want.Keep != SEntryOrigin::None)
		{
			bTaken[want.Keep] = true;
		}
	}
	std::unordered_multimap<uint64, size_t> byId;
	for (size_t i = 0u; i < held.size(); ++i)
	{
		// One that still waits to be resolved may hold no ref: a request that admission holds takes none on a slot others load.
		if (!bTaken[i] && (held[i].bRefHeld || !held[i].bResolved))
		{
			byId.emplace(held[i].Id.Value, i);
		}
	}
	const auto findHeld = [&] (const SRequestTarget::SEntry& Want)
	{
		if (Want.bFailed)
		{
			return byId.end();
		}
		const auto [first, last] = byId.equal_range(Want.Id.Value);
		const auto it = std::find_if(
			first, last, [&] (const auto& Held) { return Want.Id.IsValid() || held[Held.second].Path == Want.Path; });
		return it != last ? it : byId.end();
	};

	Request.Entries.clear();
	expansion.Origins.clear();
	for (SRequestTarget::SEntry& want : target.Entries)
	{
		size_t from = held.size();
		if (want.Keep != SEntryOrigin::None)
		{
			from = want.Keep;
		}
		else if (const auto it = findHeld(want); it != byId.end())
		{
			from = it->second;
			byId.erase(it);
			bTaken[from] = true;
		}
		if (from != held.size())
		{
			// What an earlier change added and still loads is waited for like what this one adds.
			want.Origin.bAdded = from < entryCount && heldOrigins[from].bAdded && !HasSettled(held[from]);
			bChanged = bChanged || from >= entryCount;
			Request.Entries.push_back(std::move(held[from]));
		}
		else
		{
			SRequestEntry& entry = Request.Entries.emplace_back();
			entry.Id = want.Id;
			entry.Path = std::move(want.Path);
			entry.bResolved = want.bFailed;
			want.Origin.bAdded = true;
			bChanged = true;
		}
		expansion.Origins.push_back(want.Origin);
	}
	std::vector<SRequestEntry> dropped;
	for (size_t i = 0u; i < held.size(); ++i)
	{
		if (bTaken[i])
		{
			continue;
		}
		if (i >= entryCount)
		{
			expansion.Leaving.push_back(std::move(held[i]));   // still about to go
			continue;
		}
		bChanged = true;
		if (held[i].bRefHeld)
		{
			// Unsettled: let go at once, its load stops when nothing else wants it. Settled: held until the new part has settled.
			std::vector<SRequestEntry>& to = HasSettled(held[i]) ? expansion.Leaving : dropped;
			to.push_back(std::move(held[i]));
		}
	}
	if (!bChanged)
	{
		return false;
	}

	if (NewPlace != SEntryOrigin::None)
	{
		TakeNewPlace(Request, NewPlace);
	}
	Request.Flags.store(0u, std::memory_order_release);
	Request.ProgressPermille.store(0u, std::memory_order_relaxed);
	if (!expansion.bFixed)
	{
		// The pins are of the closures that still load: those of the entries that stay are taken again first, so nothing both
		// targets need is without one. (A fixed request keeps its pins until it is complete: a combined one's are of what its
		// sources loaded, which no walk from its own entries finds.)
		const std::vector<HAsset> pins = std::exchange(Request.Pins, {});
		const bool bPins = std::exchange(Request.bPinsHeld, false);
		std::vector<HAsset> started;
		for (uint32 i = 0u; i < Request.Entries.size(); ++i)
		{
			const HAsset slot = Request.Entries[i].Slot;
			if (!Request.Entries[i].bResolved || !Table.IsLive(slot) || HasSettled(slot))
			{
				continue;
			}
			if (const SAssetId64 id = Table.GetId64(slot); id.IsValid() && Table.Find(id) == slot)
			{
				(void)WalkClosure(Request, i, id, started);
			}
			else
			{
				Table.AddRef(slot, ESlotCount::InFlight);   // an unknown name's slot, about to fail: no id finds it, and it needs nothing
				Request.Pins.push_back(slot);
				Request.bPinsHeld = true;
			}
		}
		if (bPins)
		{
			for (const HAsset pin : pins)
			{
				Table.ReleaseRef(pin, ESlotCount::InFlight);
			}
		}
		if (!started.empty())
		{
			(void)AdvanceLoads(started);
		}
	}
	for (const SRequestEntry& entry : dropped)
	{
		ReleaseEntryRef(Request, entry);
	}
	if (CountUnresolved(Request) != 0u)
	{
		Request.bAdmitted = false;   // admission judges the new part alone (AdmitRequest looks at unresolved entries only)
		Request.bAdmissionHeld = Request.bAdmissionHeld && NewPlace == SEntryOrigin::None;
		Request.bOverrunLogged = false;
	}
	return true;
}

const char* CStreamableManager::SImpl::ChangeRequestBundles (
	const CStreamableHandle& Handle,
	std::span<const FStringView> Add,
	std::span<const FStringView> Remove)
{
	frt_assert(IsMainThread());
	SRequest* const request = FindRequest(Handle);
	if (request == nullptr)
	{
		return "the handle is empty, released or cancelled";
	}
	if (request->Expansion == nullptr)
	{
		return "it is a request for plain assets, which have no bundles";
	}
	SRequestExpansion& expansion = *request->Expansion;
	if (expansion.bFixed)
	{
		return expansion.Parts.size() == 1u && expansion.Parts.front().Query != nullptr
			? "it is a query's request"
			: "it is a combined request";
	}
	std::vector<FString>& bundles = expansion.Parts.front().Bundles;
	std::vector<FStringView> wanted(bundles.begin(), bundles.end());
	wanted.insert(wanted.end(), Add.begin(), Add.end());
	std::erase_if(wanted, [&] (FStringView Name)
	{
		return std::any_of(
			Remove.begin(), Remove.end(),
			[&] (FStringView Removed) { return SStringEqualIgnoreCase {}(Name, Removed); });
	});
	std::vector<FString> names = CopyBundleNames(wanted);
	if (names.size() == bundles.size() && std::equal(names.begin(), names.end(), bundles.begin()))
	{
		return nullptr;
	}
	for (SEntryOrigin& origin : expansion.Origins)
	{
		if (origin.Bundle < bundles.size())   // an origin names its bundle by the place in the list, which is another one now
		{
			const uint32 place = FindBundleName(names, bundles[origin.Bundle]);
			origin.Bundle = place != SEntryOrigin::None ? place : SEntryOrigin::Dropped;
		}
	}
	bundles = std::move(names);
	if (expansion.bPending)
	{
		return nullptr;   // not expanded yet: it expands with these
	}
	if (!CanExpandRequests())
	{
		// Only the names change now: what they ask for is read when the module is back. The place it takes is this call's.
		expansion.bPending = true;
		TakeNewPlace(*request, Handle.Index);
		request->Flags.store(0u, std::memory_order_release);
		ResolveEntries(*request);
		return nullptr;
	}
	if (RetargetRequest(*request, Handle.Index))
	{
		ResolveEntries(*request);
		(void)UpdateRequests();   // complete again at once when all it loads is there
	}
	return nullptr;
}

void CStreamableManager::SImpl::NoteCatalogChange (SAssetId64 Id)
{
	++CatalogChanges;
	if (OpenExpansions != 0u)
	{
		ChangedRecords.push_back(Id.Value);
	}
}

uint32 CStreamableManager::SImpl::FollowCatalogChanges ()
{
	if (OpenExpansions == 0u)
	{
		ChangedRecords.clear();
		FollowedEpoch = FirstBoundEpoch;
		return 0u;
	}
	const bool bEveryOne = FollowedEpoch != FirstBoundEpoch;   // a module was replaced: its types may declare other bundles
	const auto isFinal = [&] (const SRequestExpansion& Expansion)
	{
		// What a query's or a combined request found while the module was gone was never its answer, only the best there was.
		return Expansion.bFixed && !(bEveryOne && Expansion.bWithoutModule && !bModuleGone);
	};
	if ((ChangedRecords.empty() && !bEveryOne) || !CanExpandRequests())
	{
		return 0u;
	}
	FollowedEpoch = FirstBoundEpoch;
	std::vector<uint64> changed = std::exchange(ChangedRecords, {});
	std::sort(changed.begin(), changed.end());
	std::vector<std::pair<uint64, uint32>> follow;   // in issue order, so that what they load is the same in every run
	for (uint32 index = 0u; index < RequestHighWater; ++index)
	{
		const SRequest* const request = GetRequest(index);
		if (request == nullptr || request->Generation.load(std::memory_order_relaxed) == 0u
			|| request->Expansion == nullptr || isFinal(*request->Expansion) || request->Expansion->bPending
			|| !request->bAdmitted)
		{
			continue;   // one that is pending or held expands before it loads anything
		}
		const std::vector<uint64>& visited = request->Expansion->Visited;
		if (bEveryOne
			|| std::any_of(
				visited.begin(), visited.end(),
				[&] (uint64 Id) { return std::binary_search(changed.begin(), changed.end(), Id); }))
		{
			follow.emplace_back(request->Sequence, index);
		}
	}
	std::sort(follow.begin(), follow.end());
	uint32 moved = 0u;
	for (const auto& [sequence, index] : follow)
	{
		SRequest& request = *GetRequest(index);
		if (RetargetRequest(request, index))
		{
			ResolveEntries(request);
			++moved;
		}
	}
	if (moved != 0u)
	{
		(void)UpdateRequests();
	}
	return moved;
}

bool CStreamableManager::SImpl::AreAdditionsSettled (const SRequest& Request) const
{
	const SRequestExpansion& expansion = *Request.Expansion;
	if (expansion.bPending)
	{
		return false;   // names changed in a barrier: what they add is not known yet
	}
	for (size_t i = 0u; i < Request.Entries.size(); ++i)
	{
		if (expansion.Origins[i].bAdded && !HasSettled(Request.Entries[i]))
		{
			return false;
		}
	}
	return true;
}

void CStreamableManager::SImpl::ReleaseLeaving (SRequest& Request)
{
	const std::vector<SRequestEntry> leaving = std::exchange(Request.Expansion->Leaving, {});
	for (const SRequestEntry& entry : leaving)
	{
		ReleaseEntryRef(Request, entry);
	}
}

void CStreamableManager::SImpl::ReleaseEntryRef (SRequest& Request, const SRequestEntry& Entry)
{
	if (!Entry.bRefHeld || !Table.IsLive(Entry.Slot))
	{
		return;
	}
	if (Request.SetTag != 0u && !detail::DoesLoadSetHold(Request.SetTag, Entry.Slot))
	{
		(void)Table.RemoveSet(Entry.Slot, Request.SetTag);
	}
	Table.ReleaseRef(Entry.Slot, ESlotCount::Public);
}

bool CStreamableManager::SImpl::HasSettled (HAsset Slot) const
{
	const EAssetState state = Table.GetState(Slot);
	return IsSettled(state) || (state == EAssetState::Unbound && !bResumePending);
}

bool CStreamableManager::SImpl::HasSettled (const SRequestEntry& Entry) const
{
	return Entry.bResolved && (!Table.IsLive(Entry.Slot) || HasSettled(Entry.Slot));
}

FString CStreamableManager::SImpl::DescribeRequester (const SRequest& Request)
{
	return Request.DebugName.IsEmpty()
		? FString::Format("{}:{}", Request.RequesterFile, Request.RequesterLine)
		: Request.DebugName;
}

FString CStreamableManager::SImpl::DescribeRoot (const SRequestRoot& Root) const
{
	SPrimaryAssetId name = Root.Name;
	if (Root.Id.IsValid() && !Catalog.GetPrimaryId(Catalog.ResolveAlias(Root.Id), name) && !name.IsValid())
	{
		return DebugNameOf(Root.Id);
	}
	FString text;
	name.AppendText(text);
	return text.IsEmpty() ? FString("a null id") : text;
}

FString CStreamableManager::SImpl::DescribeOrigin (const SRequest& Request, size_t Entry) const
{
	if (Request.Expansion == nullptr || Entry >= Request.Expansion->Origins.size())
	{
		return {};
	}
	const SEntryOrigin& origin = Request.Expansion->Origins[Entry];
	if (origin.Part == SEntryOrigin::None)
	{
		return {};
	}
	const SRequestPart& part = Request.Expansion->Parts[origin.Part];
	if (part.Query != nullptr)
	{
		return FString("the query's answer");
	}
	const FString root = DescribeRoot(part.Roots[origin.Root]);
	return origin.Bundle == SEntryOrigin::None ? FString::Format("the primary asset {}", root)
		: origin.Bundle == SEntryOrigin::Dropped ? FString::Format("a bundle of {} it no longer asks for", root)
		: FString::Format("bundle {} of {}", part.Bundles[origin.Bundle], root);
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
		const CStreamableHandle old(std::move(*this));   // ends its request last: a callback that goes with it may own this handle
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
	CStreamableManager::SImpl::EndRequest(std::exchange(Index, 0u), std::exchange(Generation, 0u), false);
}

void CStreamableHandle::Cancel ()
{
	CStreamableManager::SImpl::EndRequest(std::exchange(Index, 0u), std::exchange(Generation, 0u), true);
}

bool CStreamableHandle::WaitUntilComplete (double TimeoutSeconds)
{
	CStreamableManager::SImpl* impl = CStreamableManager::SImpl::GetCurrent();
	const SRequest* const request = impl != nullptr ? impl->FindRequest(*this) : nullptr;
	if (request == nullptr)
	{
		return true;
	}
	if (!request->IsComplete())
	{
		impl->AccountSyncLoad(FString::Format("{}:{}", request->RequesterFile, request->RequesterLine));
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

void CStreamableHandle::OnComplete (TUniqueFunction<void(CStreamableHandle&)> Callback)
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
	frt_assert(impl->IsMainThread());
	// One request over every entry of Handles, at the highest of their priorities: it pins and holds the same slots
	// (they keep their own requests), so it completes when they all have. The slots are taken as they are, not looked up again
	// by id: a transient has no id a lookup finds, and an asset that moved to another slot since is not what the handle holds.
	std::vector<SRequestEntry> entries;
	auto expansion = std::make_unique<SRequestExpansion>();
	expansion->bFixed = true;
	expansion->bPending = false;
	std::vector<HAsset> pins;
	std::unordered_set<uint32> pinned;
	uint32 own = 0u;   // the entries so far that are the combined request's own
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
		// What is not expanded yet is copied as what it asks for, and expanded for the combined request. So is what a query
		// found while the module was gone, for it is asked again when one is back, and what admission holds without the members
		// of a primary asset, which may still come.
		const SRequestExpansion* const source = request->Expansion.get();
		const bool bPending = source != nullptr
			&& (source->bPending || (source->bFixed && source->bWithoutModule)
				|| (!request->bAdmitted && !source->Refused.empty()));
		const uint32 firstPart = static_cast<uint32>(expansion->Parts.size());
		if (bPending)
		{
			expansion->bPending = true;
			for (const SRequestPart& part : source->Parts)
			{
				expansion->Parts.push_back(part);
				expansion->Parts.back().Position += own;
			}
		}
		expansion->bSourceFailed = expansion->bSourceFailed
			|| (source != nullptr && (bPending ? source->bSourceFailed : source->bQueryFailed));
		expansion->bQueryFailed = expansion->bSourceFailed;
		for (size_t i = 0u; i < request->Entries.size(); ++i)
		{
			const SRequestEntry& entry = request->Entries[i];
			SRequestEntry& copy = entries.emplace_back();
			copy.Id = entry.Id;
			copy.bResolved = entry.bResolved;
			if (!entry.bResolved)
			{
				copy.Path = entry.Id.IsValid() ? FString() : entry.Path;   // a path that resolved to no id stays a path
			}
			else if (impl->Table.IsLive(entry.Slot))
			{
				impl->Table.AddRef(entry.Slot, ESlotCount::Public);
				copy.Slot = entry.Slot;
				copy.bRefHeld = true;
			}
			SEntryOrigin origin;
			if (bPending && source->Origins[i].Part != SEntryOrigin::None)
			{
				origin = source->Origins[i];
				origin.Part += firstPart;
			}
			else
			{
				++own;
			}
			expansion->Origins.push_back(origin);
		}
		if (request->bPinsHeld)
		{
			for (const HAsset pin : request->Pins)
			{
				if (pinned.insert(pin.Index).second)
				{
					pins.push_back(pin);
				}
			}
		}
	}
	if (!expansion->bPending && !expansion->bQueryFailed)
	{
		expansion.reset();   // nothing to expand: a plain request
	}
	CStreamableHandle combined = impl->MakeRequest(entries, priority, file, line, 0u, std::move(expansion));
	SRequest* const made = impl->FindRequest(combined);
	if (made == nullptr)
	{
		for (const SRequestEntry& entry : entries)
		{
			if (entry.bRefHeld)
			{
				impl->Table.ReleaseRef(entry.Slot, ESlotCount::Public);   // no room for one more request
			}
		}
		return combined;
	}
	if (!made->IsComplete() && !pins.empty())
	{
		// The closures that still load, pinned as they stand, so that the combined handle alone keeps them loading.
		for (const HAsset pin : pins)
		{
			impl->Table.AddRef(pin, ESlotCount::InFlight);
			made->Pins.push_back(pin);
			impl->RaiseSlotPriority(pin, priority);
		}
		made->bPinsHeld = true;
	}
	return combined;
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
