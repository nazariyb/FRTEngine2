#include "Assets/Runtime/StreamableManager.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "BuildConfig.h"
#include "Diagnostics/Diagnostics.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Platform/Thread.h"
#include "Platform/Timestamp.h"
#include "Reflect/TypeRegistry.h"


// CStreamableManager (StreamableManager.h; the pipeline's design is in LoadPipeline.h): slots and their loads, Pump and
// PumpUntil, and the reload swap (decision 37). The CpuData pool's charges and evictions are in CpuDataPool.cpp, admission
// in StreamableHandle.cpp, the barrier and Unbound in Unbound.cpp.
namespace frt::assets
{
namespace
{
std::atomic<CStreamableManager*> GCurrentManager { nullptr };

#if FRT_WITH_DEV_TOOLS
// SNoTransientScope's state (M9b decisions 25, 34): the open scopes and the innermost one's Where. Main thread only, as
// the scopes and RegisterTransient are.
uint32 GNoTransientScopes = 0u;
FStringLiteral GNoTransientScopeWhere;
#endif

[[nodiscard]] double NowSeconds () noexcept
{
	return platform::TimestampToSeconds(platform::ReadTimestamp());
}

[[nodiscard]] bool IsLoadingState (EAssetState State) noexcept
{
	return State == EAssetState::Queued || State == EAssetState::Building || State == EAssetState::Reading || State == EAssetState::Decoding
		|| State == EAssetState::WaitingDeps || State == EAssetState::Finalizing;
}

[[nodiscard]] bool IsSettledState (EAssetState State) noexcept
{
	return State == EAssetState::Ready || State == EAssetState::Cached || State == EAssetState::Failed;
}

[[nodiscard]] FStringLiteral StateName (EAssetState State) noexcept
{
	switch (State)
	{
		case EAssetState::Registered: return "Registered";
		case EAssetState::Queued: return "Queued";
		case EAssetState::Building: return "Building";
		case EAssetState::Reading: return "Reading";
		case EAssetState::Decoding: return "Decoding";
		case EAssetState::WaitingDeps: return "WaitingDeps";
		case EAssetState::Finalizing: return "Finalizing";
		case EAssetState::Ready: return "Ready";
		case EAssetState::Cached: return "Cached";
		case EAssetState::Failed: return "Failed";
		case EAssetState::Unloading: return "Unloading";
		case EAssetState::Unbound: return "Unbound";
	}
	return "?";
}

// A decode task's count, dropped where its completion is destroyed (run or discarded: on the pool's owner thread).
struct SDecodeToken
{
	std::shared_ptr<SManagerLink> Link;

	explicit SDecodeToken (std::shared_ptr<SManagerLink> InLink) noexcept
		: Link(std::move(InLink))
	{
		Link->DecodesInFlight.fetch_add(1u, std::memory_order_relaxed);
	}
	SDecodeToken (SDecodeToken&& Other) noexcept = default;
	SDecodeToken& operator= (SDecodeToken&&) = delete;
	SDecodeToken (const SDecodeToken&) = delete;
	SDecodeToken& operator= (const SDecodeToken&) = delete;
	~SDecodeToken ()
	{
		if (Link)
		{
			Link->DecodesInFlight.fetch_sub(1u, std::memory_order_relaxed);
		}
	}
};

/**
 * A decode job's way back to the manager, held by its completion: it hands the job over when the completion runs, and when
 * the completion is dropped unrun (its task cancelled, an old epoch) it still hands it over, marked discarded, so a
 * worker-built payload is destroyed with its type's code in the manager's next round rather than lost with its blocks.
 * Completions die on the pool's owner thread, the manager's.
 */
struct SDecodeReturn
{
	std::shared_ptr<pipeline::SDecodeJob> Job;
	std::shared_ptr<SManagerLink> Link;

	SDecodeReturn (std::shared_ptr<pipeline::SDecodeJob> InJob, std::shared_ptr<SManagerLink> InLink) noexcept
		: Job(std::move(InJob)), Link(std::move(InLink))
	{}
	SDecodeReturn (SDecodeReturn&& Other) noexcept = default;
	SDecodeReturn& operator= (SDecodeReturn&&) = delete;
	SDecodeReturn (const SDecodeReturn&) = delete;
	SDecodeReturn& operator= (const SDecodeReturn&) = delete;
	~SDecodeReturn ()
	{
		HandOver(true);
	}

	void HandOver (bool bDiscarded)
	{
		if (Job && Link && Link->Impl != nullptr)
		{
			Job->bDiscarded = bDiscarded;
			Link->Impl->DecodeDone.push_back(SDecodeDone { std::move(Job) });
		}
		Job.reset();
	}
};

// What Finalize's ResolveId answers for a load of Self (the finalizing slot; for a shadow, a hidden slot with the id and
// asset id of the slot it swaps into), and what the reload cutoff asks again for a shadow (M9a amendment G4).
SAssetId64 ResolveAuthoredId (const CStreamableManager::SImpl& impl, HAsset Self, const SAssetId& Authored)
{
	if (!Authored.Guid.IsValid())
	{
		/**
		 * A zero GUID names "this asset" (§4.5, H6's import table): {the owner's GUID, SubId} - SubId 0 the asset itself, any
		 * other one of its own sub-entries - through the alias index as any id (a renamed label too). The GUID is the
		 * finalizing slot's own, which a sub-entry shares with its asset (ICatalog::FindAssetId when the slot was made; a
		 * cooked slot's from its record; a shadow's copied from the slot it swaps into), so from a sub-entry SubId 0 is its
		 * asset. Never another asset's: an alias that carries {owner, SubId} to a record of another asset (an id ledger entry
		 * that moved a sub-id to another file, M5) resolves to nothing, as a label the owner lacks does. The owner is the
		 * record its own id resolves to now: a wait's commit (decision 52) can move its GUID - a consolidated GUID, the former
		 * one an alias of the new, which names each sub-entry too - while this slot's load is in flight, and the slot takes
		 * that change only at the next full Pump, so a Finalize in that wait has the former GUID and follows the alias to the
		 * new GUID's records. A slot without a GUID answers SubId 0 with itself and any other with nothing.
		 */
		const SAssetId self = impl.Table.GetAssetId(Self);   // no GUID: SubId 0
		if (Authored.SubId == self.SubId)
		{
			return impl.Table.GetId64(Self);   // itself: an asset's SubId 0, a sub-entry its own
		}
		if (!self.Guid.IsValid())
		{
			return {};
		}
		const SAssetId64 canonical = impl.Catalog.ResolveAlias(MakeAssetId64(SAssetId { self.Guid, Authored.SubId }));
		const std::optional<SAssetId> record = canonical.IsValid() ? impl.Catalog.FindAssetId(canonical) : std::nullopt;
		if (record.has_value() && record->Guid != self.Guid
			&& MakeAssetId64(SAssetId { record->Guid, 0u }) != impl.Catalog.ResolveAlias(MakeAssetId64(SAssetId { self.Guid, 0u })))
		{
			return {};   // another asset's: neither the owner's GUID nor the asset the owner's own id resolves to now
		}
		return canonical;
	}
	// A transient's import (M9a decision 34): its id as authored, which no catalog knows when it names another transient.
	if (const SSlotLoad* load = impl.LoadOf(Self))
	{
		for (const STransientImport& import : load->TransientImports)
		{
			if (import.Authored == Authored)
			{
				return MakeAssetId64(Authored);
			}
		}
	}
	return impl.Catalog.ResolveAlias(MakeAssetId64(Authored));   // decision 22: canonical ids into payloads
}

SAssetId64 ResolveFinalizeId (void* Manager, const SAssetId& Authored)
{
	CStreamableManager::SImpl& impl = *static_cast<CStreamableManager::SImpl*>(Manager);
	const SAssetId64 canonical = ResolveAuthoredId(impl, impl.Finalizing, Authored);
	if (SSlotLoad* const load = impl.LoadOf(impl.Finalizing); load != nullptr && impl.Provider != nullptr)
	{
		// What the payload depends on besides its bytes (M9a amendment G4): the reload cutoff asks each again. Sorted and made
		// unique when the load publishes.
		load->From.Resolved.push_back(SLoadedFrom::SResolved { Authored, canonical });
	}
	return canonical;
}

HAsset FindFinalizeSlot (void* Manager, SAssetId64 Canonical)
{
	CStreamableManager::SImpl& impl = *static_cast<CStreamableManager::SImpl*>(Manager);
	SSlotLoad* const load = impl.LoadOf(impl.Finalizing);
	HAsset slot;
	if (load != nullptr)
	{
		// A transient's import answers with the slot its caller named, whatever its state (the type judges it): a slot no id
		// lookup finds (another transient) included.
		for (const STransientImport& import : load->TransientImports)
		{
			if (MakeAssetId64(import.Authored) == Canonical && impl.Table.IsLive(import.Slot))
			{
				slot = import.Slot;
				break;
			}
		}
	}
	if (!slot.IsValid() && load != nullptr)
	{
		// Any other import: the hard dependency the load pinned (the closure walk's slot of Canonical, on which the load holds a
		// private ref, §8.7 and M9a decision 2), Ready or Failed. A slot of that id the load did not pin - resident because
		// something else loaded it - is never answered (AssetType.h's contract): the payload would name a slot it holds no
		// ref on, and whether it found one would depend on what else had loaded first.
		for (const HAsset dep : load->Deps)
		{
			if (impl.Table.IsLive(dep) && impl.Table.GetId64(dep) == Canonical && IsSettledState(impl.Table.GetState(dep)))
			{
				slot = dep;
				break;
			}
		}
	}
	if (slot.IsValid() && load != nullptr && std::find(load->NamedSlots.begin(), load->NamedSlots.end(), slot) == load->NamedSlots.end())
	{
		load->NamedSlots.push_back(slot);   // the payload may name it: M9a decision 2's revive rule asks
	}
	return slot;
}
}


// ---------------- SNoTransientScope (M9b decisions 25, 34) ----------------

#if FRT_WITH_DEV_TOOLS
SNoTransientScope::SNoTransientScope (FStringLiteral Where)
	: Outer(GNoTransientScopeWhere)
{
	++GNoTransientScopes;
	GNoTransientScopeWhere = Where;
}

SNoTransientScope::~SNoTransientScope ()
{
	frt_assert(GNoTransientScopes > 0u);
	--GNoTransientScopes;
	GNoTransientScopeWhere = Outer;
}
#else
SNoTransientScope::SNoTransientScope (FStringLiteral /*Where*/) {}

SNoTransientScope::~SNoTransientScope () {}
#endif


// ---------------- Construction ----------------

CStreamableManager::SImpl::SImpl (const SStreamableDesc& InDesc)
	: Desc(InDesc)
	, Catalog(*InDesc.Catalog)
	, Dispatcher(*InDesc.Dispatcher)
	, Provider(InDesc.BuildProvider)
	, Types(InDesc.AssetTypes != nullptr ? *InDesc.AssetTypes : CAssetTypeRegistry::Get())
	, Pool(*InDesc.WorkerPool)
	, Heap(InDesc.Heap != nullptr ? *InDesc.Heap : CAssetHeap::Get())
	, Table(*CSlotTable::GetCurrent())
	, MainThread(InDesc.MainThreadId != 0u ? InDesc.MainThreadId : platform::GetCurrentThreadId())
	, Link(std::make_shared<SManagerLink>())
	, SyncPolicy(InDesc.SyncLoadPolicy)
{
	Link->Impl = this;
	// The CpuData pool, the first registered pool (CpuDataPool.h), and the module barrier's listener (Unbound.cpp).
	CpuPool = std::make_unique<CCpuDataPool>(*this, InDesc.CpuDataBudgetBytes, InDesc.SoftCacheMinFrames);
	Pools.push_back(CpuPool.get());
	ReleaseListener = std::make_unique<CStreamableReleaseListener>(*this);
	bListening = platform::AddModuleReleaseListener(*ReleaseListener);
	if (!bListening)
	{
		log::Error(log::Assets, "the streamable manager cannot listen for module releases (the list is full): a game-module reload would leave "
			"payloads of its types behind");
	}
}

CStreamableManager::SImpl::~SImpl ()
{
	if (bListening)
	{
		(void)platform::RemoveModuleReleaseListener(*ReleaseListener);
		bListening = false;
	}
	Link->Impl = nullptr;   // a decode completion the pool runs or destroys later touches nothing
}

CStreamableManager::SImpl* CStreamableManager::SImpl::GetCurrent () noexcept
{
	CStreamableManager* const manager = GCurrentManager.load(std::memory_order_acquire);
	return manager != nullptr ? manager->Impl.get() : nullptr;
}

CStreamableManager* detail::GetCurrentStreamableManager () noexcept
{
	return GCurrentManager.load(std::memory_order_acquire);
}

CStreamableManager::CStreamableManager (const SStreamableDesc& Desc)
{
	frt_assert(Desc.Catalog != nullptr && Desc.Dispatcher != nullptr && Desc.WorkerPool != nullptr);
	frt_assert(CSlotTable::GetCurrent() != nullptr && CSlotTable::GetCurrent()->IsStarted());
	Impl = std::make_unique<SImpl>(Desc);
	[[maybe_unused]] CStreamableManager* const previous = GCurrentManager.exchange(this, std::memory_order_acq_rel);
	frt_assert(previous == nullptr);   // one manager per process at a time: handles and load sets reach the current one
}

CStreamableManager::~CStreamableManager ()
{
	SImpl& impl = *Impl;
	frt_assert(impl.IsMainThread());
	if (impl.OpenRequests != 0u)
	{
		log::Error(log::Assets, "the streamable manager goes with {} request(s) still open: released now", impl.OpenRequests);
		for (uint32 index = 0u; index < impl.RequestHighWater; ++index)
		{
			if (SRequest* request = impl.GetRequest(index); request != nullptr && request->Generation.load(std::memory_order_relaxed) != 0u)
			{
				impl.ReleaseRequest(*request, index, true);
			}
		}
	}
	// Whatever still loads stops (UnloadAll normally ran first): reloads in flight go, then every load's reads are
	// cancelled and its decode tasks dropped.
	for (uint32 index = 0u; index < impl.Loads.size(); ++index)
	{
		const HAsset slot = impl.Table.GetHandle(index);
		if (const SSlotLoad* load = impl.LoadOf(slot); load != nullptr && load->ShadowOf.IsValid())
		{
			impl.FreeShadow(slot);
		}
	}
	for (const uint32 index : std::vector<uint32>(impl.ActiveLoads))
	{
		const HAsset slot = impl.Table.GetHandle(index);
		if (SSlotLoad* load = impl.LoadOf(slot))
		{
			impl.AbortLoad(slot, *load);
		}
	}
	impl.DiscardDecodeDone();
	CStreamableManager* expected = this;
	GCurrentManager.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}


// ---------------- Slots ----------------

bool CStreamableManager::SImpl::IsMainThread () const noexcept
{
	return platform::GetCurrentThreadId() == MainThread;
}

SSlotLoad* CStreamableManager::SImpl::LoadOf (HAsset Slot) noexcept
{
	if (!Slot.IsValid() || Slot.Index >= Loads.size() || !Table.IsLive(Slot))
	{
		return nullptr;
	}
	SSlotLoad& load = Loads[Slot.Index];
	return load.Generation == Slot.Generation ? &load : nullptr;
}

const SSlotLoad* CStreamableManager::SImpl::LoadOf (HAsset Slot) const noexcept
{
	return const_cast<SImpl*>(this)->LoadOf(Slot);
}

SSlotLoad& CStreamableManager::SImpl::NewLoadRecord (HAsset Slot, const IAssetType* Type, reflect::TypeId RowType)
{
	Loads.MakeIndex(Slot.Index);   // no record moves (CLoadRecords): a caller's reference to another one stays valid
	SSlotLoad& load = Loads[Slot.Index];
	frt_assert(!load.bActive && load.CachedPos == ~0u);
	load = SSlotLoad {};
	load.Generation = Slot.Generation;
	load.Type = Type;
	load.RowType = RowType;
	return load;
}

const IAssetType* CStreamableManager::SImpl::GetRuntime (EAssetTypeIndex AssetType) const noexcept
{
	return AssetType != EAssetTypeIndex::Invalid && Types.IsValid(AssetType) ? Types.Get(AssetType).Runtime : nullptr;
}

FString CStreamableManager::SImpl::DebugNameOf (SAssetId64 Id) const
{
	FString name;
	Catalog.GetDebugName(Id, name);
	return name;
}

FString CStreamableManager::SImpl::InstigatorChain (HAsset Slot) const
{
	// "Blank.SceneData:BlankScene → DataTable:BlankShapes": the requested root first.
	std::vector<HAsset> chain;
	for (HAsset at = Slot; Table.IsLive(at) && chain.size() < 32u;)
	{
		chain.push_back(at);
		const SSlotLoad* load = LoadOf(at);
		at = load != nullptr ? load->Instigator : HAsset {};
	}
	FString text;
	for (size_t i = chain.size(); i > 0u; --i)
	{
		if (!text.IsEmpty())
		{
			text += " \xE2\x86\x92 ";
		}
		text += DebugNameOf(Table.GetId64(chain[i - 1u]));
	}
	return text;
}

HAsset CStreamableManager::SImpl::CreateSlot (SAssetId64 Id, const SCatalogEntry& Entry)
{
	const IAssetType* type = GetRuntime(Entry.AssetType);
	SSlotInit init;
	init.Id64 = Id;
	// §4.5: the record's persistent id, whose GUID a zero-GUID import of the asset takes at Finalize (ResolveFinalizeId; a
	// type's own lookup through CSlotTable::GetAssetId). Taken only when it makes Id, so a zero GUID never names another
	// asset's sub-entries.
	if (const std::optional<SAssetId> assetId = Catalog.FindAssetId(Id); assetId.has_value() && MakeAssetId64(*assetId) == Id)
	{
		init.Id = *assetId;
	}
	init.AssetType = Entry.AssetType;
	init.Type = Entry.Type;
	init.RowType = Entry.RowType;
	// Decision 23: the Loading placeholder, taken on the main thread when the slot is made, so Payload is valid before
	// anyone can Get().
	init.Payload = type != nullptr ? type->GetPlaceholder(EPlaceholder::Loading, Entry.Type, Entry.RowType) : nullptr;
#if FRT_WITH_DEV_TOOLS
	const FString name = DebugNameOf(Id);
	init.DebugName = name;
#endif
	// §6.3.1: the types whose code its payload or placeholder runs, which the barrier's ReleaseImage tests against a
	// released image (§6.7 step 5).
	const std::vector<reflect::TypeId> closure = ComputeCodeTypeClosure(Entry.Type, Entry.RowType);
	init.CodeTypeClosure = closure;
	const HAsset slot = Table.CreateSlot(init);
	if (!slot.IsValid())
	{
		log::Error(log::Assets, "the slot table refused a slot for {}: it is full ({} slots)", DebugNameOf(Id), Table.GetCapacity());
		return {};
	}
	NewLoadRecord(slot, type, Entry.RowType);
	return slot;
}

std::vector<reflect::TypeId> CStreamableManager::SImpl::ComputeCodeTypeClosure (reflect::TypeId Type, reflect::TypeId RowType)
{
	// Its type's and its row type's code-type closures, as the type registry has them now.
	std::vector<reflect::TypeId> closure;
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	for (const reflect::TypeId reflected : { Type, RowType })
	{
		if (reflected == reflect::InvalidTypeId)
		{
			continue;
		}
		closure.push_back(reflected);
		if (const reflect::STypeInfo* info = registry.Get(reflected))
		{
			closure.insert(closure.end(), info->CodeTypeClosure.begin(), info->CodeTypeClosure.end());
		}
	}
	std::sort(closure.begin(), closure.end());
	closure.erase(std::unique(closure.begin(), closure.end()), closure.end());
	return closure;
}

void CStreamableManager::SImpl::RefreshCodeTypeClosure (HAsset Slot, const SSlotLoad& Load)
{
	const std::vector<reflect::TypeId> closure = ComputeCodeTypeClosure(Table.GetType(Slot), Load.RowType);
	Table.SetCodeTypeClosure(Slot, closure);
}

HAsset CStreamableManager::SImpl::CreateUnknownSlot (SAssetId64 Id, FStringView Path, SRequest& Request, std::vector<HAsset>& Started)
{
	HAsset slot = Id.IsValid() ? Table.Find(Id) : HAsset {};
	const bool bByPath = !Id.IsValid() && !Path.IsEmpty();
	if (bByPath)
	{
		if (const auto it = UnknownPaths.find(FString(Path)); it != UnknownPaths.end() && Table.IsLive(it->second))
		{
			slot = it->second;
		}
	}
	// LOAD001 in dev (a provider), LOAD003 over a cooked catalog (decision 52, §13.4).
	const auto why = [&]
	{
		return !Path.IsEmpty() ? FString::Format("the path {} names no asset the catalog holds", Path)
			: FString::Format("the id {:016x} names no asset the catalog holds", Id.Value);
	};
	if (Table.IsLive(slot))
	{
		// The Failed slot an earlier request made: asking again stays silent until the asset changes.
		Table.AddRef(slot, ESlotCount::InFlight);
		Request.Pins.push_back(slot);
		Request.bPinsHeld = true;
		if (SSlotLoad* load = LoadOf(slot); load != nullptr && load->bReserved)
		{
			// A held request's reserved slot whose asset went while the request was held (decision 20): it never loaded,
			// so it fails now as unknown - in issue order, like any failure - and the requests holding it complete.
			StartLoad(slot, Request.Priority);
			PendFailure(slot, *load, Provider != nullptr ? Load001 : Load003, why(), EFailCause::Unknown);
			Started.push_back(slot);
		}
		return slot;
	}
	SSlotInit init;
	init.Id64 = Id;
	init.bMapId = Id.IsValid();
#if FRT_WITH_DEV_TOOLS
	const FString name = !Path.IsEmpty() ? FString(Path) : FString::Format("{:016x}", Id.Value);
	init.DebugName = name;
#endif
	slot = Table.CreateSlot(init);
	if (!slot.IsValid())
	{
		return {};
	}
	SSlotLoad& load = NewLoadRecord(slot, nullptr, reflect::InvalidTypeId);
	if (bByPath)
	{
		load.UnknownPath = Path;
		UnknownPaths[load.UnknownPath] = slot;
	}
	Table.SetFirstRequester(slot, Request.RequesterFile, Request.RequesterLine);
	Table.AddRef(slot, ESlotCount::InFlight);
	Request.Pins.push_back(slot);
	Request.bPinsHeld = true;
	load.OrderKey = SIssueOrder { Request.Sequence, 0u };
	load.IssueFrame = Request.IssueFrame;
	load.Priority = Request.Priority;
	StartLoad(slot, Request.Priority);
	PendFailure(slot, load, Provider != nullptr ? Load001 : Load003, why(), EFailCause::Unknown);
	Started.push_back(slot);
	return slot;
}

void CStreamableManager::SImpl::ForgetUnknownPath (const FString& Path)
{
	const auto it = UnknownPaths.find(Path);
	if (it == UnknownPaths.end())
	{
		return;
	}
	const HAsset slot = it->second;
	UnknownPaths.erase(it);
	if (Table.IsLive(slot) && Table.GetCount(slot, ESlotCount::Public) == 0u && Table.GetCount(slot, ESlotCount::Private) == 0u
		&& Table.GetCount(slot, ESlotCount::InFlight) == 0u)
	{
		FreeSlotNow(slot);
	}
}

namespace
{
/**
 * Keys Entry's active loads again (Entry: a request's sequence and entry index, the Local's high half; the low half is the
 * entry walk's post-order) after a walk inside it, RestartInItsIssueOrder's, started its post-order at 0 again, or after
 * loads joined it (KeepBeforeWaitingOwners): in post-order along their Deps, started from each in Before's order (the
 * entry's active loads before that walk, by key) and then from those the walk keyed into the entry (its new dependencies,
 * and active ones keyed later and lowered), by key and slot. That is the entry's walk from its root as it would run now,
 * with no pin, start or catalog read, and without the request (it may be gone, or be an internal walk's): each load the walk
 * added sits right before the first one that depends on it, the others keep their order, and every key is unique and
 * inside the entry. The numbers start at the first of Before's keys still in the entry (the review of the cross-piece fix
 * XF1, Codex 2): deterministic streaming finalizes an entry strictly in key order, so its finalized loads hold the keys
 * before that one, and a new key never repeats one of theirs (a GPU pool queues by issue order) nor depends on how many of
 * them had finalized when the walk came - the loads before the first new one keep their very keys.
 */
void RekeyEntry (CStreamableManager::SImpl& Impl, SIssueOrder Entry, const std::vector<std::pair<SIssueOrder, uint32>>& Before)
{
	const uint64 entryBits = Entry.Local & ~0xFFFFFFFFull;
	const auto inEntry = [&] (uint32 Index)
	{
		const SSlotLoad& load = Impl.Loads[Index];
		return load.bActive && load.OrderKey.Request == Entry.Request && (load.OrderKey.Local & ~0xFFFFFFFFull) == entryBits;
	};
	std::unordered_map<uint32, uint8> state;   // 0 to key, 1 on the stack, 2 keyed
	std::vector<uint32> starts;
	for (const std::pair<SIssueOrder, uint32>& before : Before)
	{
		if (inEntry(before.second) && state.emplace(before.second, uint8(0)).second)
		{
			starts.push_back(before.second);
		}
	}
	std::vector<std::pair<SIssueOrder, uint32>> joined;
	for (const uint32 index : Impl.ActiveLoads)
	{
		if (inEntry(index) && !state.contains(index))
		{
			joined.emplace_back(Impl.Loads[index].OrderKey, index);
		}
	}
	std::sort(joined.begin(), joined.end());
	for (const std::pair<SIssueOrder, uint32>& join : joined)
	{
		state.emplace(join.second, uint8(0));
		starts.push_back(join.second);
	}
	struct SFrame
	{
		uint32 Index = 0u;
		size_t Next = 0u;
	};
	std::vector<SFrame> stack;
	uint64 post = 0u;
	for (const std::pair<SIssueOrder, uint32>& before : Before)
	{
		if (inEntry(before.second))
		{
			post = before.first.Local & 0xFFFFFFFFull;   // Before is by key: its first one still here
			break;
		}
	}
	for (const uint32 start : starts)
	{
		if (state[start] != 0u)
		{
			continue;
		}
		state[start] = 1u;
		stack.push_back(SFrame { start, 0u });
		while (!stack.empty())
		{
			const uint32 index = stack.back().Index;
			const std::vector<HAsset>& deps = Impl.Loads[index].Deps;
			if (stack.back().Next < deps.size())
			{
				const HAsset dep = deps[stack.back().Next++];
				const auto it = Impl.Table.IsLive(dep) ? state.find(dep.Index) : state.end();
				if (it != state.end() && it->second == 0u)   // outside the entry, an edge back or keyed already: not followed
				{
					it->second = 1u;
					stack.push_back(SFrame { dep.Index, 0u });
				}
				continue;
			}
			Impl.Loads[index].OrderKey = SIssueOrder { Entry.Request, entryBits | post++ };
			state[index] = 2u;
			stack.pop_back();
		}
	}
}

/**
 * Keeps each of Restarted - the loads a walk keyed in Walk's entry (its request's sequence and entry index) that had loaded
 * before and start again: a Failed one that may retry, one whose asset changed while it loaded, an Unbound or reserved
 * one - before the active loads already waiting for it (their Deps name it). Deterministic streaming finalizes strictly in
 * key order and breaks at the first load not ready, so an owner keyed before such a load waited for it at the head of every
 * pass, for good (the review of the cross-piece fix XF1: ordering 2, a Failed load retried under a new sequence by
 * StartQueuedReloads, a new request or the barrier's resume while its owner still loads; Codex 1, a restart walk in a
 * later entry restarting a Failed dependency of an owner in an earlier one). An owner in the walk's own entry is left
 * alone: the walk's post-order keyed it after the load, or RestartInItsIssueOrder keys that entry again. So the load joins
 * the entry of its earliest such owner, with each active load it depends on that is keyed past that entry (the others'
 * own dependencies come before them already), due no later than that owner, and that entry is keyed again (RekeyEntry):
 * each one joins right before the first load there that depends on it. Nothing moves when no owner is keyed before it, so
 * every load of a run whose loads end without this keeps its key.
 */
void KeepBeforeWaitingOwners (CStreamableManager::SImpl& Impl, const std::vector<HAsset>& Restarted, SIssueOrder Walk)
{
	const uint64 walkEntryBits = Walk.Local & ~0xFFFFFFFFull;
	for (const HAsset slot : Restarted)
	{
		if (!Impl.Table.IsLive(slot) || !Impl.Loads[slot.Index].bActive)
		{
			continue;
		}
		// Its earliest active owner keyed before it, outside the walk's entry.
		uint32 owner = ~0u;
		SIssueOrder ownerKey = Impl.Loads[slot.Index].OrderKey;
		for (const uint32 index : Impl.ActiveLoads)
		{
			const SSlotLoad& load = Impl.Loads[index];
			if (index == slot.Index || !(load.OrderKey < ownerKey)
				|| (load.OrderKey.Request == Walk.Request && (load.OrderKey.Local & ~0xFFFFFFFFull) == walkEntryBits))
			{
				continue;
			}
			if (std::find(load.Deps.begin(), load.Deps.end(), slot) != load.Deps.end())
			{
				owner = index;
				ownerKey = load.OrderKey;
			}
		}
		if (owner == ~0u)
		{
			continue;
		}
		const uint64 entryBits = ownerKey.Local & ~0xFFFFFFFFull;
		const SIssueOrder entryLast { ownerKey.Request, entryBits | 0xFFFFFFFFull };
		std::vector<std::pair<SIssueOrder, uint32>> before;   // the owner's entry's active loads, by key
		for (const uint32 index : Impl.ActiveLoads)
		{
			const SIssueOrder key = Impl.Loads[index].OrderKey;
			if (key.Request == ownerKey.Request && (key.Local & ~0xFFFFFFFFull) == entryBits)
			{
				before.emplace_back(key, index);
			}
		}
		std::sort(before.begin(), before.end());
		// The load, and the active loads it depends on keyed past the owner's entry.
		std::vector<std::pair<SIssueOrder, uint32>> joining;
		std::unordered_set<uint32> seen { slot.Index };
		std::vector<uint32> stack { slot.Index };
		while (!stack.empty())
		{
			const uint32 index = stack.back();
			stack.pop_back();
			joining.emplace_back(Impl.Loads[index].OrderKey, index);
			for (const HAsset dep : Impl.Loads[index].Deps)
			{
				if (Impl.Table.IsLive(dep) && Impl.Loads[dep.Index].bActive && entryLast < Impl.Loads[dep.Index].OrderKey
					&& seen.insert(dep.Index).second)
				{
					stack.push_back(dep.Index);
				}
			}
		}
		std::sort(joining.begin(), joining.end());
		const uint64 ownerFrame = Impl.Loads[owner].IssueFrame;
		for (size_t i = 0u; i < joining.size(); ++i)
		{
			// Past the entry's own keys, in their order (RekeyEntry's joined loads), due with the owner at the latest.
			SSlotLoad& load = Impl.Loads[joining[i].second];
			load.OrderKey = SIssueOrder { ownerKey.Request, entryBits | (0xFFFFFFFFull - joining.size() + i) };
			load.IssueFrame = (std::min)(load.IssueFrame, ownerFrame);
		}
		RekeyEntry(Impl, ownerKey, before);
	}
}
}

HAsset CStreamableManager::SImpl::WalkClosure (SRequest& Request, uint32 EntryIndex, SAssetId64 RootId, std::vector<HAsset>& Started)
{
	// §8.5 step 1, with no I/O: every slot of the hard closure pinned once for this request, the missing slots made, and
	// the loads that must run started in post-order (dependencies first). Iterative, so a long chain cannot overflow.
	struct SNode
	{
		HAsset Slot;
		bool bStart = false;
		bool bRestart = false;   // bStart for a slot that loaded before (not one this walk made): KeepBeforeWaitingOwners
		std::vector<SAssetId64> Deps;
		size_t Next = 0u;
		std::vector<HAsset> Children;
	};
	std::unordered_map<uint64, HAsset> visited;
	std::unordered_set<uint32> onStack;
	std::vector<SNode> stack;
	uint64 post = 0u;
	HAsset root;
	std::vector<HAsset> restarted;   // the bRestart nodes, in post-order

	const auto enter = [&] (SAssetId64 Id, HAsset Instigator) -> HAsset
	{
		if (const auto it = visited.find(Id.Value); it != visited.end())
		{
			return it->second;
		}
		HAsset slot = Table.Find(Id);
		bool bNew = false;
		if (Table.IsLive(slot) && Table.GetState(slot) == EAssetState::Failed && Table.GetCount(slot, ESlotCount::Public) == 0u
			&& Table.GetCount(slot, ESlotCount::Private) == 0u && Table.GetCount(slot, ESlotCount::InFlight) == 0u)
		{
			// A Failed slot nobody holds whose asset the catalog now describes differently (an id that was unknown, a type
			// that changed) is made again from the catalog.
			const SSlotLoad* load = LoadOf(slot);
			const std::optional<SCatalogEntry> entry = Catalog.Find(Id);
			if (load != nullptr && (load->Failed == EFailCause::Unknown || load->bChanged) && entry.has_value()
				&& (entry->AssetType != Table.GetAssetType(slot) || entry->Type != Table.GetType(slot) || entry->RowType != load->RowType))
			{
				FreeSlotNow(slot);
				slot = {};
			}
		}
		if (!Table.IsLive(slot))
		{
			const std::optional<SCatalogEntry> entry = Catalog.Find(Id);
			if (!entry.has_value())
			{
				// A hard dependency the catalog yields but cannot describe: fails as unknown, the owner finalizes past it.
				slot = CreateUnknownSlot(Id, {}, Request, Started);
				visited.emplace(Id.Value, slot);
				if (SSlotLoad* load = LoadOf(slot))
				{
					if (Instigator.IsValid() && !load->Instigator.IsValid())
					{
						load->Instigator = Instigator;
					}
					// A leaf, keyed where post-order leaves it in this walk's entry: CreateUnknownSlot's own key, the request's first
					// one, tied with entry 0's first load whatever this walk's entry (the review of the cross-piece fix XF1,
					// ordering 3).
					load->OrderKey = SIssueOrder { Request.Sequence, (static_cast<uint64>(EntryIndex) << 32u) | post++ };
				}
				return slot;
			}
			slot = CreateSlot(Id, *entry);
			if (!slot.IsValid())
			{
				visited.emplace(Id.Value, slot);
				return slot;
			}
			Table.SetFirstRequester(slot, Request.RequesterFile, Request.RequesterLine);
			bNew = true;
		}
		visited.emplace(Id.Value, slot);
		Table.AddRef(slot, ESlotCount::InFlight);
		Request.Pins.push_back(slot);
		Request.bPinsHeld = true;

		SSlotLoad* load = LoadOf(slot);
		if (load == nullptr)
		{
			// A slot this manager did not make (a cooked mount's): its record starts here.
			load = &NewLoadRecord(slot, GetRuntime(Table.GetAssetType(slot)), Table.GetRowType(slot));
		}
		if (bNew && Instigator.IsValid())
		{
			load->Instigator = Instigator;
		}
		const EAssetState state = Table.GetState(slot);
		SNode node;
		node.Slot = slot;
		// A load starts for a new or Registered slot, a Failed one that may retry (V10), a reserved one (its held request
		// was admitted, decision 20), one whose asset changed while it loaded (bRestart), a Cached one whose payload names a
		// dependency's slot that went (M9a decision 2: it loads again in its own slot, with the dependencies the catalog
		// lists now - its asset may have changed while it was Cached - instead of reviving in place) - and an Unbound one only
		// when its types are bound again and its record is unchanged (decision 24), whatever else it is: a reserved slot the
		// barrier unbound and the resume left Unbound (its type gone) stays so when its request is admitted, and is no longer
		// reserved, so the resume that finds its type back loads it.
		if (state == EAssetState::Unbound)
		{
			node.bStart = CanRebind(slot, *load);
			load->bReserved = false;
			if (node.bStart)
			{
				load->bRebind = Table.GetContentVersion(slot) != 0u;   // a slot that had published reloads (as at the resume)
				RefreshCodeTypeClosure(slot, *load);                    // its types' closures as the module loaded now has them
			}
		}
		else
		{
			node.bStart = bNew || state == EAssetState::Registered || (state == EAssetState::Failed && NeedsRetry(slot, *load)) || load->bReserved
				|| (load->bRestart && load->Type != nullptr) || (state == EAssetState::Cached && NamesAGoneSlot(*load));
		}
		node.bRestart = node.bStart && !bNew;
		if (node.bStart)
		{
			Catalog.ForEachHardDependency(Id, [&] (SAssetId64 Target, bool /*bRow*/) { node.Deps.push_back(Target); });
		}
		else if (load->bDepsKnown && state != EAssetState::Failed && state != EAssetState::Unbound)
		{
			// Loading, Ready or Cached: its own deps, by id, pinned with it. A dependency that went while the owner was Cached
			// (its asset changed, or the CpuData pool evicted it) is made again here and loads; leave hands the owner the new
			// slot.
			node.Deps = load->DepIds;
		}
		onStack.insert(slot.Index);
		stack.push_back(std::move(node));
		return slot;
	};

	const auto leave = [&] (SNode& Node)
	{
		onStack.erase(Node.Slot.Index);
		SSlotLoad* load = LoadOf(Node.Slot);
		if (load == nullptr)
		{
			return;
		}
		const SIssueOrder key { Request.Sequence, (static_cast<uint64>(EntryIndex) << 32u) | post++ };
		if (Node.bStart)
		{
			if (Table.GetState(Node.Slot) == EAssetState::Cached)
			{
				// M9a decision 2: its published payload names a slot that went. It leaves the slot (the slot stays: its handles,
				// refs and ContentVersion are kept), unloaded in the next full Pump's step 7, for this walk may run mid-frame or
				// in a nested wait (§8.3); the slot loads again in place: Reloaded, ContentVersion + 1, not Ready until then.
				RetirePayload(Node.Slot, *load);
				load->bRebind = true;
			}
			// The owner holds its direct hard dependencies from now on (§8.7), not only through this request's pins: a ref
			// taken on it mid-load (a TAssetPtr, CLoadSet::AddSlot) keeps them loading once the request goes.
			DropDepRefs(*load);   // a Failed owner restarting holds none (FailSlot dropped them), nor does a Cached one
			load->Deps = std::move(Node.Children);
			load->DepIds.clear();
			for (const HAsset dep : load->Deps)
			{
				load->DepIds.push_back(Table.GetId64(dep));
			}
			load->bDepsKnown = true;
			TakeDepRefs(*load);
			load->OrderKey = key;
			load->IssueFrame = Request.IssueFrame;
			StartLoad(Node.Slot, Request.Priority);
			Started.push_back(Node.Slot);
			if (Node.bRestart)
			{
				restarted.push_back(Node.Slot);
			}
			return;
		}
		// A dependency that went while this owner was Cached was made again by the walk (by its id): the owner takes the
		// new slot, then revives - waiting in WaitingDeps while that dependency loads. (Its payload names none of them: one
		// that did started its load again in enter, M9a decision 2.)
		for (size_t i = 0u; i < load->Deps.size() && i < load->DepIds.size(); ++i)
		{
			if (Table.IsLive(load->Deps[i]))
			{
				continue;
			}
			if (const auto it = visited.find(load->DepIds[i].Value); it != visited.end() && Table.IsLive(it->second))
			{
				load->Deps[i] = it->second;
				if (load->bPrivateRefsHeld)
				{
					Table.AddRef(it->second, ESlotCount::Private);
				}
			}
		}
		ReviveIfCached(Node.Slot);
		if (load->bActive)
		{
			if (key < load->OrderKey)
			{
				load->OrderKey = key;   // a dependency always orders before its owner
				load->IssueFrame = Request.IssueFrame;
			}
			RaiseSlotPriority(Node.Slot, Request.Priority);
		}
	};

	root = enter(RootId, HAsset {});
	while (!stack.empty())
	{
		SNode& top = stack.back();
		if (top.Next < top.Deps.size())
		{
			const SAssetId64 depId = top.Deps[top.Next++];
			const HAsset parent = top.Slot;
			const auto seen = visited.find(depId.Value);
			if (seen != visited.end())
			{
				if (seen->second.IsValid() && onStack.contains(seen->second.Index))
				{
					// A hard cycle is an import error (§5.2): the edge back is not waited for.
					log::Warning(log::Assets, "{} and {} need each other as hard dependencies: the edge back is ignored", DebugNameOf(Table.GetId64(parent)),
						DebugNameOf(depId));
				}
				else if (seen->second.IsValid())
				{
					top.Children.push_back(seen->second);
				}
				continue;
			}
			const size_t depth = stack.size();
			const HAsset child = enter(depId, parent);
			// enter may have pushed (and so moved the stack): find the parent again by depth.
			if (child.IsValid())
			{
				stack[depth - 1u].Children.push_back(child);
			}
			continue;
		}
		SNode node = std::move(stack.back());
		stack.pop_back();
		leave(node);
	}
	if (bDeterministic && !restarted.empty())
	{
		// Only deterministic streaming finalizes strictly in key order; interactively a key only breaks ties, and the scan
		// of every active load's Deps per restarted load is not worth it there (a module barrier's resume restarts many).
		KeepBeforeWaitingOwners(*this, restarted, SIssueOrder { Request.Sequence, static_cast<uint64>(EntryIndex) << 32u });
	}
	return root;
}

bool CStreamableManager::SImpl::NeedsRetry (HAsset Slot, SSlotLoad& Load)
{
	// V10: a Failed slot loads again after its asset changed, or - for a failed build - once the provider would build it
	// again (Retry, a source change). It loads again in place only as what it was made as: a slot with no runtime type (an
	// id that was unknown, a type with no loader) or whose catalog entry now names another type stays Failed while it is
	// held, and the first request after nobody holds it makes it again from the catalog (WalkClosure).
	if (Load.Type == nullptr)
	{
		return false;
	}
	if (Load.bChanged)
	{
		return MatchesCatalog(Slot, Load);
	}
	return Load.Failed == EFailCause::Build && Provider != nullptr && Provider->Ensure(Table.GetId64(Slot), Load.Priority) != EEnsureResult::Failed;
}

bool CStreamableManager::SImpl::MatchesCatalog (HAsset Slot, const SSlotLoad& Load) const
{
	const std::optional<SCatalogEntry> entry = Catalog.Find(Table.GetId64(Slot));
	return entry.has_value() && entry->AssetType == Table.GetAssetType(Slot) && entry->Type == Table.GetType(Slot) && entry->RowType == Load.RowType;
}

void CStreamableManager::SImpl::StartLoad (HAsset Slot, ELoadPriority Priority)
{
	SSlotLoad& load = Loads[Slot.Index];
	Table.BumpLoadEpoch(Slot);
	Table.SetState(Slot, EAssetState::Queued);
	load.Priority = Priority;
	load.TypeEpoch = Pool.GetEpoch();
	load.bReserved = false;
	load.bRestart = false;
	load.TlsfDelta = 0;
	load.HeapBytes = 0u;
	load.Misses = 0u;
	load.DecodeGroup = 0u;
	load.bDecodeInFlight = false;
	DiscardLoadOutput(Slot, load);
	load.Payload = nullptr;
	load.FinalizeSteps = 0u;
	load.NamedSlots.clear();   // its next Finalize names them again
	load.From = SLoadedFrom {};   // what this load reads and resolves (M9a amendment G4); the slot shows its placeholder now
	load.bPendingFailure = false;
	load.FailCode = 0u;
	load.FailText.Clear();
	load.FailCause = EFailCause::None;
	load.Failed = EFailCause::None;
	load.bChanged = false;
	load.TotalBytes = 0u;
	load.bBytesKnown = false;
	if (load.CachedPos != ~0u)
	{
		const uint32 last = CachedSlots.back();
		CachedSlots[load.CachedPos] = last;
		Loads[last].CachedPos = load.CachedPos;
		CachedSlots.pop_back();
		load.CachedPos = ~0u;
	}
	if (!load.bActive)
	{
		load.bActive = true;
		load.ActivePos = static_cast<uint32>(ActiveLoads.size());
		ActiveLoads.push_back(Slot.Index);
	}
	if (load.Type != nullptr)
	{
		Table.SetPayload(Slot, load.Type->GetPlaceholder(EPlaceholder::Loading, Table.GetType(Slot), load.RowType));
	}
	else
	{
		// Nothing could decode it, so it never reads (an unknown id's slot pends its own reason right after this).
		const EAssetTypeIndex assetType = Table.GetAssetType(Slot);
		PendFailure(Slot, load, Load001, assetType != EAssetTypeIndex::Invalid ? FString::Format("asset type {} has no runtime loader", Types.Get(assetType).Name)
			: FString("it has no asset type"), EFailCause::Load);
	}
}

void CStreamableManager::SImpl::PendFailure (HAsset Slot, SSlotLoad& Load, uint32 Code, FString Text, EFailCause Cause)
{
	// Published in the finalize pass, in issue order like a success (§8.10).
	Load.bPendingFailure = true;
	Load.FailCode = Code;
	Load.FailText = std::move(Text);
	Load.FailCause = Cause;
	DiscardLoadOutput(Slot, Load);
	Table.SetState(Slot, EAssetState::WaitingDeps);
}

void CStreamableManager::SImpl::RaiseSlotPriority (HAsset Slot, ELoadPriority Priority)
{
	SSlotLoad* load = LoadOf(Slot);
	if (load == nullptr || !load->bActive || Priority <= load->Priority)
	{
		return;
	}
	load->Priority = Priority;
	// Decision 19: only work not yet issued moves - a build in the scheduler, the Finalize order; an issued read keeps its
	// queue (DirectStorage's priority is per queue).
	if (Provider != nullptr && Table.GetState(Slot) == EAssetState::Building)
	{
		Provider->Escalate(Table.GetId64(Slot), Priority);
	}
}

void CStreamableManager::SImpl::ReviveIfCached (HAsset Slot)
{
	if (!Table.IsLive(Slot) || Table.GetState(Slot) != EAssetState::Cached)
	{
		return;
	}
	SSlotLoad* load = LoadOf(Slot);
	if (load == nullptr)
	{
		Table.SetState(Slot, EAssetState::Ready);
		return;
	}
	if (load->CachedPos != ~0u)
	{
		const uint32 last = CachedSlots.back();
		CachedSlots[load->CachedPos] = last;
		Loads[last].CachedPos = load->CachedPos;
		CachedSlots.pop_back();
		load->CachedPos = ~0u;
	}
	if (!load->bPrivateRefsHeld)
	{
		// §8.7: a revived owner takes its private refs again; its Cached dependencies revive with them.
		TakeDepRefs(*load);
		for (const HAsset dep : load->Deps)
		{
			ReviveIfCached(dep);
		}
	}
	Table.SetLastUsedFrame(Slot, CurrentFrame);
	if (AreDepsSettled(*load))
	{
		Table.SetState(Slot, EAssetState::Ready);
		if (load->bChanged)
		{
			QueueReload(Slot);   // a ref taken since its asset changed: reloaded like any held Ready slot (decision 37)
		}
		return;
	}
	// §8.7: a dependency it lost while Cached loads again - the owner waits in WaitingDeps with its payload, and the
	// finalize pass makes it Ready once its dependencies settled (CompleteRevive: no Finalize, no new ContentVersion). The
	// walk that revives it gives it its order key (after the dependency's) and priority.
	load->bRevive = true;
	load->OrderKey = SIssueOrder {};
	load->IssueFrame = CurrentFrame;
	load->Priority = ELoadPriority::Background;
	Table.SetState(Slot, EAssetState::WaitingDeps);
	if (!load->bActive)
	{
		load->bActive = true;
		load->ActivePos = static_cast<uint32>(ActiveLoads.size());
		ActiveLoads.push_back(Slot.Index);
	}
}

void CStreamableManager::SImpl::CompleteRevive (HAsset Slot, SSlotLoad& Load)
{
	Load.bRevive = false;
	Table.SetState(Slot, EAssetState::Ready);
	RemoveActive(Slot.Index);
	if (Load.bChanged)
	{
		QueueReload(Slot);
	}
}

void CStreamableManager::SImpl::ReviveHeldCached (HAsset Slot)
{
	// A walk of its own, as a request's (its pins go at once: the revived owner's private refs keep what loads), so a
	// dependency that went while it was Cached is made again and loads.
	const SAssetId64 id = Table.GetId64(Slot);
	if (Table.Find(id) != Slot)
	{
		ReviveIfCached(Slot);   // a slot no id lookup finds
		return;
	}
	SRequest walk;
	walk.Priority = ELoadPriority::Normal;
	walk.Sequence = NextRequestSequence++;
	walk.IssueFrame = CurrentFrame;
	const SSlotRequester requester = Table.GetFirstRequester(Slot);
	walk.RequesterFile = requester.File;
	walk.RequesterLine = requester.Line;
	std::vector<HAsset> started;
	(void)WalkClosure(walk, 0u, id, started);
	if (!started.empty())
	{
		AdvanceLoads(started);
	}
	DropPins(walk);
}

bool CStreamableManager::SImpl::NamesAGoneSlot (const SSlotLoad& Load) const noexcept
{
	return Load.Type != nullptr
		&& std::any_of(Load.NamedSlots.begin(), Load.NamedSlots.end(), [this] (HAsset Named) { return !Table.IsLive(Named); });
}

void CStreamableManager::SImpl::RetirePayload (HAsset Slot, SSlotLoad& Load)
{
	void* const payload = const_cast<void*>(Table.GetPayload(Slot));
	if (payload != nullptr && Load.Type != nullptr)
	{
		RetiredPayloads.push_back(SRetiredPayload { Slot, Load.Type, payload, Table.GetId64(Slot), Table.GetAssetType(Slot), Table.GetType(Slot) });
	}
	ChargeSlot(Slot, Load, 0u);
	Load.bRetiredUnreplaced = true;   // its reload's Reloaded or Failed reports the change; a free before either, Unloaded
}

void CStreamableManager::SImpl::UnloadRetiredPayloads ()
{
	std::vector<SRetiredPayload> retired;
	retired.swap(RetiredPayloads);   // an Unload that retires another (none should) leaves it for the next call
	for (const SRetiredPayload& entry : retired)
	{
		bool bSwapped = entry.bNewerUnloaded;
		if (!entry.bSlotFreed)
		{
			const EAssetState state = Table.GetState(entry.Slot);
			bSwapped = state == EAssetState::Ready || state == EAssetState::Cached;   // it published again since it retired
		}
		SUnloadContext context { entry.Slot, entry.Id, entry.AssetType, entry.ReflectedType, false, false, entry.Slot, bSwapped };
		++NoWaitDepth;
		entry.Type->Unload(entry.Payload, context);
		--NoWaitDepth;
	}
}

void CStreamableManager::SImpl::TakeDepRefs (SSlotLoad& Load)
{
	if (Load.bPrivateRefsHeld)
	{
		return;
	}
	Load.bPrivateRefsHeld = true;
	for (const HAsset dep : Load.Deps)
	{
		if (Table.IsLive(dep))
		{
			Table.AddRef(dep, ESlotCount::Private);
		}
	}
}

void CStreamableManager::SImpl::DropDepRefs (SSlotLoad& Load)
{
	if (!Load.bPrivateRefsHeld)
	{
		return;
	}
	Load.bPrivateRefsHeld = false;
	for (const HAsset dep : Load.Deps)
	{
		if (Table.IsLive(dep))
		{
			Table.ReleaseRef(dep, ESlotCount::Private);   // the last count: to the zero queue, handled in a Pump's step 1
		}
	}
}

void CStreamableManager::SImpl::RemoveActive (uint32 Index)
{
	SSlotLoad& load = Loads[Index];
	if (!load.bActive)
	{
		return;
	}
	const uint32 last = ActiveLoads.back();
	ActiveLoads[load.ActivePos] = last;
	Loads[last].ActivePos = load.ActivePos;
	ActiveLoads.pop_back();
	load.bActive = false;
	load.ActivePos = ~0u;
}

void CStreamableManager::SImpl::AbortLoad (HAsset Slot, SSlotLoad& Load)
{
	if (Load.bRevive)
	{
		// A revival nobody waits for any more: the slot holds its published payload, Cached again for the caller to free.
		Load.bRevive = false;
		Table.SetState(Slot, EAssetState::Cached);
		RemoveActive(Slot.Index);
		return;
	}
	const EAssetState state = Table.GetState(Slot);
	if (state == EAssetState::Reading)
	{
		Dispatcher.CancelSlot(Slot, Table.GetLoadEpoch(Slot));   // only this slot's group (decision 16)
	}
	if (Load.bDecodeInFlight)
	{
		Pool.Cancel(Load.DecodeGroup);   // its completion, run or not, finds the slot gone
		Load.bDecodeInFlight = false;
	}
	if (Load.Output.has_value() && Load.Output->WorkerPayload == Load.Payload)
	{
		Load.Output->WorkerPayload = nullptr;   // adopted by a Finalize that returned Continue: the Payload below is it
	}
	if (Load.Payload != nullptr && Load.Type != nullptr)
	{
		// A Finalize that returned Continue left a partial payload.
		SUnloadContext context { Slot, Table.GetId64(Slot), Table.GetAssetType(Slot), Table.GetType(Slot), false, false, OwnerOf(Slot), false };
		++NoWaitDepth;
		Load.Type->Unload(Load.Payload, context);
		--NoWaitDepth;
	}
	Load.Payload = nullptr;
	DiscardLoadOutput(Slot, Load);
	// A transient's kept registration stays (M9b decision 19): FreeSlotNow drops it with the slot.
	Load.bPendingFailure = false;
	RemoveActive(Slot.Index);
}

void CStreamableManager::SImpl::FreeSlotNow (HAsset Slot)
{
	SSlotLoad* load = LoadOf(Slot);
	if (load != nullptr && load->Shadow.IsValid())
	{
		FreeShadow(load->Shadow);   // its reload goes with it
		load = LoadOf(Slot);
	}
	if (load != nullptr)
	{
		if (load->bActive)
		{
			AbortLoad(Slot, *load);
		}
		const EAssetState state = Table.GetState(Slot);   // after the abort: a revival is Cached again
		DropDepRefs(*load);
		if (!load->UnknownPath.IsEmpty())
		{
			if (const auto it = UnknownPaths.find(load->UnknownPath); it != UnknownPaths.end() && it->second == Slot)
			{
				UnknownPaths.erase(it);
			}
		}
		if (load->bTransient)
		{
			// The transient index (M9b decision 19) forgets the slot it named; a newer registration that took its identity over
			// keeps its own entry.
			if (const auto it = TransientByIdentity.find(Table.GetId64(Slot).Value); it != TransientByIdentity.end() && it->second == Slot)
			{
				TransientByIdentity.erase(it);
			}
			// Decision 19's kept registration goes with the slot. Each transient it imports (still live here: the private refs
			// dropped above are handled in a Pump's step 1) forgets it lazily - its handle goes stale with this free - and
			// compacts its holder list once half of it is freed holders, so a world of N models over one shared import (every
			// material-less FromMesh's default) frees in O(N), not O(N^2).
			for (const STransientImport& import : load->TransientImports)
			{
				SSlotLoad* const imported = LoadOf(import.Slot);
				if (imported != nullptr && imported->bTransient && ++imported->TransientHoldersFreed * 2u > imported->TransientHolders.size())
				{
					std::erase_if(imported->TransientHolders, [&] (HAsset Holder) { return Holder == Slot || LoadOf(Holder) == nullptr; });
					imported->TransientHoldersFreed = 0u;
				}
			}
			std::vector<pipeline::SReadChunk>().swap(load->TransientChunks);
			std::vector<STransientImport>().swap(load->TransientImports);
			std::vector<HAsset>().swap(load->TransientHolders);
			load->TransientHoldersFreed = 0u;
		}
		// M9b decision 13 (G4-2): each Cached owner whose payload names this slot (NamedSlots: what its Finalize took through
		// FindSlot, NamesAGoneSlot's test, M9a decision 2) answers not Ready, and not resident, from now until revived: the slot
		// table's dependency-gone bit, which the slot functions read with the state from one load and the revival's state
		// change clears. A Ready owner holds private refs on what it names, so only Cached ones can be here.
		for (const uint32 index : CachedSlots)
		{
			const SSlotLoad& owner = Loads[index];
			if (index != Slot.Index && owner.Type != nullptr && std::find(owner.NamedSlots.begin(), owner.NamedSlots.end(), Slot) != owner.NamedSlots.end())
			{
				Table.SetDependencyGone(Table.GetHandle(index), true);
			}
		}
		const bool bUnloads = (state == EAssetState::Ready || state == EAssetState::Cached) && load->Type != nullptr;
		if (bUnloads)
		{
			SUnloadContext context { Slot, Table.GetId64(Slot), Table.GetAssetType(Slot), Table.GetType(Slot), false, false, OwnerOf(Slot), false };
			++NoWaitDepth;
			load->Type->Unload(const_cast<void*>(Table.GetPayload(Slot)), context);
			--NoWaitDepth;
			Pending.push_back(SStreamableChange { Slot, Table.GetId64(Slot), EAssetChange::Unloaded, Table.GetContentVersion(Slot) });
		}
		else if (load->bRetiredUnreplaced && state != EAssetState::Unbound)
		{
			// The revive rule took its published payload and its reload goes unfinished: what it published is gone all the same
			// (an Unbound slot listed Unbound when the barrier took it).
			Pending.push_back(SStreamableChange { Slot, Table.GetId64(Slot), EAssetChange::Unloaded, Table.GetContentVersion(Slot) });
		}
		for (SRetiredPayload& retired : RetiredPayloads)
		{
			if (retired.Slot == Slot)
			{
				// Still unloaded in step 7 (a raw pointer into it lives until then): as a swap's old payload when the one this
				// unloaded was published since it retired.
				retired.bSlotFreed = true;
				retired.bNewerUnloaded = bUnloads;
			}
		}
		if (load->CachedPos != ~0u)
		{
			const uint32 last = CachedSlots.back();
			CachedSlots[load->CachedPos] = last;
			Loads[last].CachedPos = load->CachedPos;
			CachedSlots.pop_back();
			load->CachedPos = ~0u;
		}
		ChargeSlot(Slot, *load, 0u);
		// A cooked slot keeps its payload column across FreeSlot: the Loading placeholder goes there first (the Unbound
		// sentinel while its type is unbound, decision 23).
		const bool bUnbound = state == EAssetState::Unbound && !AreTypesBound(Slot);
		Table.SetPayload(Slot, bUnbound ? CSlotTable::GetUnboundSentinel()
			: load->Type != nullptr ? load->Type->GetPlaceholder(EPlaceholder::Loading, Table.GetType(Slot), load->RowType) : nullptr);
		load->Generation = 0u;
	}
	Table.FreeSlot(Slot);
}


// ---------------- The pipeline ----------------

uint32 CStreamableManager::SImpl::AdvanceLoads (std::span<const HAsset> Only)
{
	if (bGated)
	{
		return 0u;   // a module barrier's gate: nothing new is issued until its resume (§6.7)
	}
	std::optional<CIoBatch> batches[LoadPriorityCount];
	uint32 progressed = 0u;
	const auto advance = [&] (HAsset Slot)
	{
		SSlotLoad* load = LoadOf(Slot);
		if (load == nullptr || !load->bActive || load->bPendingFailure)
		{
			return;
		}
		const EAssetState state = Table.GetState(Slot);
		if (state == EAssetState::Decoding && load->bDecodeInFlight && load->TypeEpoch != Pool.GetEpoch())
		{
			// The pool's epoch moved (a module barrier): the decode's completion will be discarded, so the load reads again.
			Pool.Cancel(load->DecodeGroup);
			const ELoadPriority priority = load->Priority;
			StartLoad(Slot, priority);
			++progressed;
			return;
		}
		if (state != EAssetState::Queued && state != EAssetState::Building)
		{
			return;
		}
		if (load->bTransient)
		{
			// A transient started again (the pool's epoch moved, a refused submit): its chunks are in memory, not in the
			// catalog or the chunk source - decoded again from them.
			SubmitDecode(Slot, *load, load->TransientChunks);
			++progressed;
			return;
		}
		if (state == EAssetState::Queued && !MatchesCatalog(Slot, *load))
		{
			// Before anything is built or read for this load: the slot's type columns are fixed, so an asset that went or now
			// has another type (a reserved slot admitted after its asset changed, a load restarted by a change, a commit a
			// wait made) is never decoded by the type the slot was made as. It fails, stays marked changed, and the first
			// request once nothing holds it makes the slot again from the catalog.
			PendFailure(Slot, *load, Load001, FString("its asset changed into one this slot cannot hold (removed, or now another type)"),
				EFailCause::Changed);
			++progressed;
			return;
		}
		const SAssetId64 id = Table.GetId64(Slot);
		if (Provider != nullptr)
		{
			// §8.5 step 2: a current BuildState entry or DDC hit publishes its locations at once; a miss builds.
			switch (Provider->Ensure(id, load->Priority))
			{
				case EEnsureResult::Building:
					if (state != EAssetState::Building)
					{
						Table.SetState(Slot, EAssetState::Building);
						++progressed;
					}
					return;
				case EEnsureResult::Failed:
				{
					FString why;
					(void)Provider->GetFailure(id, why);
					PendFailure(Slot, *load, Load001, why.IsEmpty() ? FString("its build failed") : FString::Format("its build failed: {}", why),
						EFailCause::Build);
					++progressed;
					return;
				}
				case EEnsureResult::Ready:
				{
					// Decision 54: a step that fails now keeps its last good output in service - Ensure answers Ready and
					// GetFailure says why. A first load takes that output; a reload has nothing new to swap in, so it is a
					// failed reload (decision 37): the old payload and its ContentVersion stay, no Reloaded change, LOAD001
					// once (FailShadow), not the old values decoded again and listed as Reloaded.
					FString why;
					if (load->ShadowOf.IsValid() && Provider->GetFailure(id, why))
					{
						PendFailure(Slot, *load, Load001, why.IsEmpty() ? FString("its build failed") : FString::Format("its build failed: {}", why),
							EFailCause::Build);
						++progressed;
						return;
					}
					if (load->ShadowOf.IsValid() && IsUnchangedReload(Slot, *load))
					{
						// M9a amendment G4: the rebuild made the values the slot's payload was decoded from, and nothing else its
						// payload depends on moved - the same payload. The shadow goes before it reads anything (no decode,
						// Finalize or swap: no ContentVersion + 1, no Reloaded change, nothing admitted to a pool), and the slot
						// is current again: released, it is Cached, not freed as stale.
						Loads[load->ShadowOf.Index].bChanged = false;
						FreeShadow(Slot);
						++progressed;
						return;
					}
					break;
				}
			}
		}
		const uint32 count = Dispatcher.GetChunkCount(id);
		if (count == 0u)
		{
			if (Provider != nullptr)
			{
				SubmitDecode(Slot, *load, {});   // a build that wrote no value
			}
			else
			{
				PendFailure(Slot, *load, Load003, FString("the package holds no chunk of it"), EFailCause::Load);
			}
			++progressed;
			return;
		}
		const uint32 priority = static_cast<uint32>(load->Priority);
		if (!batches[priority].has_value())
		{
			batches[priority].emplace(Dispatcher.NewBatch(load->Priority));
		}
		const uint32 epoch = Table.GetLoadEpoch(Slot);
		uint64 bytes = 0u;
		for (uint32 i = 0u; i < count; ++i)
		{
			const SIoChunkId chunk = SIoChunkId::Make(id, static_cast<uint16>(i), i == 0u ? EIoChunkKind::Header : EIoChunkKind::Bulk);
			bytes += Dispatcher.GetChunkSize(chunk);
			batches[priority]->Add(chunk, SAssetHeapBlock {}, Slot, epoch);   // one group: the slot's chunks, Header first
		}
		load->TotalBytes = bytes;
		load->bBytesKnown = true;
		Table.SetState(Slot, EAssetState::Reading);
		++progressed;
	};
	if (!Only.empty())
	{
		for (const HAsset slot : Only)
		{
			advance(slot);
		}
	}
	else
	{
		const std::vector<uint32> active = ActiveLoads;   // advance may restart or fail loads
		for (const uint32 index : active)
		{
			advance(Table.GetHandle(index));
		}
	}
	for (std::optional<CIoBatch>& batch : batches)
	{
		if (batch.has_value() && !batch->IsEmpty())
		{
			batch->Issue();
		}
	}
	return progressed;
}

uint32 CStreamableManager::SImpl::DrainIo ()
{
	return Dispatcher.DrainCompletions([this] (SIoGroupResult& Result) { OnGroup(Result); });
}

void CStreamableManager::SImpl::OnGroup (SIoGroupResult& Result)
{
	SSlotLoad* load = LoadOf(Result.Slot);
	if (load == nullptr || Table.GetLoadEpoch(Result.Slot) != Result.LoadEpoch || Table.GetState(Result.Slot) != EAssetState::Reading)
	{
		return;   // stale (another occupant, another load, a cancel): its blocks die with the result
	}
	if (Result.bFailed)
	{
		if (Result.bCancelled)
		{
			// A cancel this load did not make (a barrier's CancelAll): it reads again. A cancel never fails a slot.
			Table.SetState(Result.Slot, EAssetState::Queued);
			return;
		}
		if (Result.bRefused)
		{
			// M8 decision 17: the backend will never accept this read, so a rebuild would only be refused again - the load
			// fails at once, LOAD001 in dev and LOAD003 over a cooked catalog, and no DDC miss is counted.
			PendFailure(Result.Slot, *load, Provider != nullptr ? Load001 : Load003, FString::Format("its read was refused: {}", Result.Error),
				EFailCause::Load);
			return;
		}
		OnReadFailure(Result.Slot, *load, Result.Error);
		return;
	}
	// What the payload will be made from (M9a amendment G4): the values as read, known when each is a file value with a raw
	// hash (a transient build's blocks have none). Over a provider only: a cooked catalog never lists a change.
	SLoadedFrom& from = load->From;
	from.Values.clear();
	from.bKnown = Provider != nullptr && !Result.Chunks.empty();
	std::vector<pipeline::SReadChunk> chunks;
	chunks.reserve(Result.Chunks.size());
	for (SIoChunkResult& chunk : Result.Chunks)
	{
		from.bKnown = from.bKnown && !chunk.bFromMemory && chunk.RawHash.IsValid();
		if (from.bKnown)
		{
			from.Values.push_back(SLoadedFrom::SValue { chunk.RawHash, chunk.RawSize });
		}
		chunks.push_back(pipeline::SReadChunk { std::move(chunk.Block), chunk.StoredSize, chunk.RawSize, chunk.Codec, chunk.RawHash, chunk.bFromMemory });
	}
	if (!from.bKnown)
	{
		from.Values.clear();
	}
	SubmitDecode(Result.Slot, *load, std::move(chunks));
}

void CStreamableManager::SImpl::OnReadFailure (HAsset Slot, SSlotLoad& Load, FStringView Error)
{
	++Totals.ReadFailuresTotal;
	if (Provider == nullptr)
	{
		PendFailure(Slot, Load, Load003, FString::Format("a chunk failed to read: {}", Error), EFailCause::Load);
		return;
	}
	if (Load.Misses != 0u)
	{
		PendFailure(Slot, Load, Load001, FString::Format("its DDC values failed to read again after a rebuild: {}", Error), EFailCause::Load);
		return;
	}
	// Decision 36: a DDC read failure is a miss, never a failure - the provider deletes the record and rebuilds, once per
	// load (LoadEpoch); the second miss of the same load fails above.
	Load.Misses = 1u;
	switch (Provider->ReportReadFailure(Table.GetId64(Slot)))
	{
		case EEnsureResult::Building:
			Table.SetState(Slot, EAssetState::Building);
			break;
		case EEnsureResult::Ready:
			Table.SetState(Slot, EAssetState::Queued);   // reads the new locations in the next round
			break;
		case EEnsureResult::Failed:
		{
			FString why;
			(void)Provider->GetFailure(Table.GetId64(Slot), why);
			PendFailure(Slot, Load, Load001, FString::Format("its rebuild after a failed DDC read failed: {}", why.IsEmpty() ? FString(Error) : why),
				EFailCause::Build);
			break;
		}
	}
}

void CStreamableManager::SImpl::SubmitDecode (HAsset Slot, SSlotLoad& Load, std::vector<pipeline::SReadChunk> Chunks)
{
	if (Load.Type == nullptr)
	{
		// Never a decode without a decoder (StartLoad already fails such a load before it reads).
		PendFailure(Slot, Load, Load001, FString("it has no runtime loader to decode it"), EFailCause::Load);
		return;
	}
	if (bGated)
	{
		// A group that arrived during a module barrier: no decode may run the image's code now. Its load reads again at the
		// resume (a transient decodes its own chunks again).
		Table.SetState(Slot, EAssetState::Queued);
		return;
	}
	auto job = std::make_shared<pipeline::SDecodeJob>();
	job->Type = Load.Type;
	job->Slot = Slot;
	job->LoadEpoch = Table.GetLoadEpoch(Slot);
	job->Id = Table.GetId64(Slot);
	job->AssetType = Table.GetAssetType(Slot);
	job->ReflectedType = Table.GetType(Slot);
	job->RowType = Load.RowType;
	job->Chunks = std::move(Chunks);
	job->Heap = &Heap;
	job->Tag = SAssetHeapTag { EAssetHeapClass::Decode, static_cast<uint16>(job->AssetType), 0u };
	job->bVerifyRawHashes = !FRT_BUILD_RELEASE;
	Load.DecodeGroup = Pool.CreateCancelGroup();
	Load.bDecodeInFlight = true;
	Load.TypeEpoch = Pool.GetEpoch();
	job->TypeEpoch = Load.TypeEpoch;
	Table.SetState(Slot, EAssetState::Decoding);
	std::shared_ptr<SManagerLink> link = Link;
	const uint64 sequence = Pool.Submit(ToWorkPriority(Load.Priority), Load.DecodeGroup, [job] () { pipeline::RunDecode(*job); },
		[back = SDecodeReturn(job, link), token = SDecodeToken(link)] () mutable
		{
			// The owner thread, inside whoever pumps the pool: only queued here, handled in the manager's next round.
			back.HandOver(false);
		});
	if (sequence == 0u)
	{
		// The pool is draining (a barrier): the load reads again once it is over.
		Load.bDecodeInFlight = false;
		Table.SetState(Slot, EAssetState::Queued);
	}
}

void CStreamableManager::SImpl::PublishTransientNow (HAsset Slot)
{
	// M9a decision 34: the same Decode and Finalize as a read load's, on this (main) thread and at once: no worker, no
	// Pump, no wait - a transient made outside a Pump (a portal quad at BuildWorld, M9b decision 23) is drawable at once.
	SSlotLoad& load = Loads[Slot.Index];
	if (!load.bPendingFailure && load.Type != nullptr)
	{
		pipeline::SDecodeJob job;
		job.Type = load.Type;
		job.Slot = Slot;
		job.LoadEpoch = Table.GetLoadEpoch(Slot);
		job.Id = Table.GetId64(Slot);
		job.AssetType = Table.GetAssetType(Slot);
		job.ReflectedType = Table.GetType(Slot);
		job.RowType = load.RowType;
		job.Chunks = load.TransientChunks;
		job.Heap = &Heap;
		job.Tag = SAssetHeapTag { EAssetHeapClass::Decode, static_cast<uint16>(job.AssetType), 0u };
		job.bVerifyRawHashes = !FRT_BUILD_RELEASE;
		job.TypeEpoch = Pool.GetEpoch();
		load.TypeEpoch = job.TypeEpoch;
		Table.SetState(Slot, EAssetState::Decoding);
		pipeline::RunDecode(job);
		if (job.bReadFailure)
		{
			DiscardDecodeJob(job);
			PendFailure(Slot, load, Load001, FString::Format("its chunks failed to decode: {}", job.ReadError), EFailCause::Load);
		}
		else if (job.Result != EDecodeResult::Ok)
		{
			const uint32 code = job.Output.ErrorCode != 0u ? job.Output.ErrorCode : Load001;
			FString text = job.Output.ErrorText.IsEmpty() ? FString("decode failed") : FString::Format("decode failed: {}", job.Output.ErrorText);
			DiscardDecodeJob(job);
			PendFailure(Slot, load, code, std::move(text), EFailCause::Load);
		}
		else
		{
			load.HeapBytes = job.Output.ResidentBytes;   // the CPU charge's CAssetHeap part (§8.7)
			load.Output = std::move(job.Output);
			Table.SetState(Slot, EAssetState::WaitingDeps);
		}
	}
	if (load.bPendingFailure)
	{
		FailSlot(Slot, load);   // the Failed placeholder and one LOAD001 line, as a read load fails
	}
	else
	{
		// Every step at once (no deadline; a Continue type is called again until Done or Failed). Its imports are not waited
		// for: FindSlot answers each with its slot, whatever its state. FinalizeOne looks the record up itself: the call may
		// end the load, so load is not used past this.
		while (FinalizeOne(Slot, 0.0))
		{
		}
	}
	(void)UpdateRequests();   // its request completes now: IsComplete on return
}

uint32 CStreamableManager::SImpl::ProcessDecodeResults ()
{
	if (DecodeDone.empty())
	{
		return 0u;
	}
	std::vector<SDecodeDone> done;
	done.swap(DecodeDone);
	uint32 handled = 0u;
	for (SDecodeDone& entry : done)
	{
		pipeline::SDecodeJob& job = *entry.Job;
		SSlotLoad* load = LoadOf(job.Slot);
		if (load == nullptr || Table.GetLoadEpoch(job.Slot) != job.LoadEpoch || Table.GetState(job.Slot) != EAssetState::Decoding)
		{
			DiscardDecodeJob(job);   // stale (V18): its blocks freed, its worker-built payload destroyed
			continue;
		}
		load->bDecodeInFlight = false;
		load->DecodeGroup = 0u;
		++handled;
		if (job.bDiscarded)
		{
			// Its completion was dropped by a cancel this load did not make (a barrier): it loads again, never Failed.
			DiscardDecodeJob(job);
			StartLoad(job.Slot, load->Priority);
		}
		else if (job.bReadFailure)
		{
			OnReadFailure(job.Slot, *load, job.ReadError);
		}
		else if (job.Result != EDecodeResult::Ok)
		{
			const uint32 code = job.Output.ErrorCode != 0u ? job.Output.ErrorCode : Load001;
			FString text = job.Output.ErrorText.IsEmpty() ? FString("decode failed") : FString::Format("decode failed: {}", job.Output.ErrorText);
			DiscardDecodeJob(job);   // a Decode that failed after it built a payload
			PendFailure(job.Slot, *load, code, std::move(text), EFailCause::Load);
		}
		else
		{
			load->HeapBytes = job.Output.ResidentBytes;   // the CpuData charge's CAssetHeap part (§8.7)
			load->Output = std::move(job.Output);
			Table.SetState(job.Slot, EAssetState::WaitingDeps);
		}
	}
	return handled;
}

void CStreamableManager::SImpl::DiscardOutput (HAsset Slot, const IAssetType* Type, SDecodeOutput& Output, uint64 TypeEpoch, SAssetId64 Id,
	EAssetTypeIndex AssetType, reflect::TypeId ReflectedType)
{
	// An output of the old epoch is discarded inside the barrier (Discard, ReleaseImage): the image is still mapped and its
	// types bound until ReleaseModule, so its type's Unload - the old code - still destroys what the worker built (a
	// table's rows, and the blocks the payload holds, which freeing Blocks alone would leak). Outside a barrier an output
	// stamped since the last one ended has its types bound too, even when the epoch moved since: the stage's ShutDown
	// drains the pool (a new epoch) before UnloadAll, with every type still registered (decision 50).
	if (Output.WorkerPayload != nullptr && Type != nullptr && (bBarrierRunning || TypeEpoch >= FirstBoundEpoch))
	{
		SUnloadContext context { Slot, Id, AssetType, ReflectedType, false, false, OwnerOf(Slot), false };
		++NoWaitDepth;
		Type->Unload(Output.WorkerPayload, context);
		--NoWaitDepth;
	}
	Output.WorkerPayload = nullptr;
	Output.Blocks.clear();
}

void CStreamableManager::SImpl::DiscardLoadOutput (HAsset Slot, SSlotLoad& Load)
{
	if (!Load.Output.has_value())
	{
		return;
	}
	if (Load.Output->WorkerPayload == Load.Payload)
	{
		Load.Output->WorkerPayload = nullptr;   // a Finalize adopted it: it is the load's Payload, unloaded as that
	}
	DiscardOutput(Slot, Load.Type, *Load.Output, Load.TypeEpoch, Table.GetId64(Slot), Table.GetAssetType(Slot), Table.GetType(Slot));
	Load.Output.reset();
}

void CStreamableManager::SImpl::DiscardDecodeJob (pipeline::SDecodeJob& Job)
{
	DiscardOutput(Job.Slot, Job.Type, Job.Output, Job.TypeEpoch, Job.Id, Job.AssetType, Job.ReflectedType);
}

void CStreamableManager::SImpl::DiscardDecodeDone ()
{
	// A job a dropped completion hands back while these are discarded queues behind them and is discarded too.
	while (!DecodeDone.empty())
	{
		std::vector<SDecodeDone> done;
		done.swap(DecodeDone);
		for (SDecodeDone& entry : done)
		{
			DiscardDecodeJob(*entry.Job);
		}
	}
	// Like them, the payloads M9a decision 2's revive rule retired go before a barrier releases their code, or for good.
	UnloadRetiredPayloads();
}

bool CStreamableManager::SImpl::AreDepsSettled (const SSlotLoad& Load) const noexcept
{
	for (const HAsset dep : Load.Deps)
	{
		if (!Table.IsLive(dep))
		{
			continue;
		}
		const EAssetState state = Table.GetState(dep);
		// An Unbound dependency the resume left so (its type gone) is an answer, like Failed: the owner finalizes past it.
		if (!IsSettledState(state) && !(state == EAssetState::Unbound && !bResumePending))
		{
			return false;
		}
	}
	return true;
}

uint32 CStreamableManager::SImpl::FinalizePass (EPumpScope Scope, double BudgetMs)
{
	uint32 finalized = 0u;
	if (bGated)
	{
		return finalized;   // a module barrier: no Finalize runs between its gate and its resume
	}
	if (bDeterministic)
	{
		// §8.10: strictly in issue order among the loads this frame (or this wait) may publish; the first one not decoded
		// yet holds back every later one, so completion order never reaches GetChanges. No time budget.
		const auto eligible = [&] (const SSlotLoad& Load)
		{
			if (Scope == EPumpScope::Frame)
			{
				return bFrameWait || Load.IssueFrame + LatencyFrames <= CurrentFrame;   // a Frame-scope wait: all of them
			}
			return Load.OrderKey <= WaitMaxKey;
		};
		std::vector<uint32> order;
		for (const uint32 index : ActiveLoads)
		{
			if (eligible(Loads[index]))
			{
				order.push_back(index);
			}
		}
		std::sort(order.begin(), order.end(), [&] (uint32 A, uint32 B) { return Loads[A].OrderKey < Loads[B].OrderKey; });
		for (const uint32 index : order)
		{
			const HAsset slot = Table.GetHandle(index);
			SSlotLoad* load = LoadOf(slot);
			if (load == nullptr || !load->bActive)
			{
				continue;   // finalized or freed by an earlier one (a tombstone)
			}
			const EAssetState state = Table.GetState(slot);
			if (state != EAssetState::WaitingDeps && state != EAssetState::Finalizing)
			{
				break;
			}
			if (load->bPendingFailure)
			{
				FailSlot(slot, *load);
				++finalized;
				continue;
			}
			if (!AreDepsSettled(*load))
			{
				break;
			}
			if (load->bRevive)
			{
				CompleteRevive(slot, *load);
				++finalized;
				continue;
			}
			while (FinalizeOne(slot, 0.0))   // it may end the load: load is not used past this
			{
			}
			++finalized;
		}
		return finalized;
	}

	// Interactive: by priority, then issue order, dependencies first, under FinalizeBudgetMs in the frame; a wait over
	// requests finalizes only their closures and ignores the budget.
	std::unordered_set<uint32> needed;
	const bool bTargets = Scope == EPumpScope::Wait && !WaitTargets.empty();
	if (bTargets)
	{
		for (const auto& [index, generation] : WaitTargets)
		{
			if (const SRequest* request = FindRequest(index, generation))
			{
				for (const HAsset pin : request->Pins)
				{
					needed.insert(pin.Index);
				}
				for (const SRequestEntry& entry : request->Entries)
				{
					if (entry.Slot.IsValid())
					{
						needed.insert(entry.Slot.Index);
					}
				}
			}
		}
		// M9c (piece M; R's R-6): and what those loads depend on now. A request's pins are the closure it walked when it was
		// made; a load the wait needs that started again inside it with another closure (DeferWaitChanges: a .blend model whose
		// mesh and materials arrived with the re-analysis its own build escalated) depends on slots no pin holds, and its
		// Finalize waits for theirs.
		std::vector<uint32> frontier(needed.begin(), needed.end());
		while (!frontier.empty())
		{
			const uint32 index = frontier.back();
			frontier.pop_back();
			for (const HAsset dep : Loads[index].Deps)
			{
				if (Table.IsLive(dep) && needed.insert(dep.Index).second)
				{
					frontier.push_back(dep.Index);
				}
			}
		}
	}
	std::vector<uint32> order;
	for (const uint32 index : ActiveLoads)
	{
		const EAssetState state = Table.GetState(Table.GetHandle(index));
		if ((state == EAssetState::WaitingDeps || state == EAssetState::Finalizing) && (!bTargets || needed.contains(index)))
		{
			order.push_back(index);
		}
	}
	std::sort(order.begin(), order.end(), [&] (uint32 A, uint32 B)
	{
		const SSlotLoad& a = Loads[A];
		const SSlotLoad& b = Loads[B];
		return a.Priority != b.Priority ? a.Priority > b.Priority : a.OrderKey < b.OrderKey;
	});
	const double start = NowSeconds();
	const double deadline = Scope == EPumpScope::Frame && BudgetMs > 0.0 ? start + BudgetMs / 1000.0 : 0.0;
	std::unordered_set<uint32> stepped;   // one Finalize call per slot and pass: Continue resumes in the next one
	for (bool bAgain = true; bAgain;)
	{
		bAgain = false;
		for (const uint32 index : order)
		{
			if (deadline != 0.0 && NowSeconds() >= deadline)
			{
				return finalized;
			}
			const HAsset slot = Table.GetHandle(index);
			SSlotLoad* load = LoadOf(slot);
			if (load == nullptr || !load->bActive || stepped.contains(index))
			{
				continue;
			}
			const EAssetState state = Table.GetState(slot);
			if (state != EAssetState::WaitingDeps && state != EAssetState::Finalizing)
			{
				continue;
			}
			if (load->bPendingFailure)
			{
				FailSlot(slot, *load);
				++finalized;
				bAgain = true;   // an owner waiting for it may finalize now
				continue;
			}
			if (!AreDepsSettled(*load))
			{
				continue;
			}
			stepped.insert(index);
			++finalized;
			if (load->bRevive)
			{
				CompleteRevive(slot, *load);
				bAgain = true;   // an owner waiting for it may complete now
				continue;
			}
			if (!FinalizeOne(slot, deadline))   // it may end the load: load is not used past this
			{
				bAgain = true;
			}
		}
	}
	return finalized;
}

bool CStreamableManager::SImpl::FinalizeOne (HAsset Slot, double DeadlineSeconds)
{
	// Returns true when the slot stays Finalizing (Continue); false once it published or failed, or when it has no active load.
	// A Request, a non-waiting CLoadSet::Preload or a Pump-form RegisterTransient made inside the type's Finalize, or inside
	// the Unload of a failed load's payload, may make slots (cross-piece review G4-1): the record stays where it is
	// (CLoadRecords). Finalize is handed its decoded input and its payload as locals, moved back into the record afterwards
	// (AssetType.h: a Continue step is called again with the same In); the record holds no moved-from output meanwhile.
	SSlotLoad* const active = LoadOf(Slot);
	if (active == nullptr || !active->bActive)
	{
		return false;
	}
	Table.SetState(Slot, EAssetState::Finalizing);
	SFinalizeContext context;
	context.Slot = Slot;
	context.Owner = OwnerOf(Slot);          // decision 19: a shadow finalizes for the slot it swaps into
	context.IssueOrder = active->OrderKey;  // decision 7: the load's place in issue order
	context.Id = Table.GetId64(Slot);
	context.AssetType = Table.GetAssetType(Slot);
	context.Type = Table.GetType(Slot);
	context.RowType = active->RowType;
	context.Step = active->FinalizeSteps;
	context.bDeterministic = bDeterministic;
	context.DeadlineSeconds = DeadlineSeconds;
	context.Manager = this;
	context.ResolveIdFn = &ResolveFinalizeId;
	context.FindSlotFn = &FindFinalizeSlot;
	const IAssetType* const type = active->Type;
	SDecodeOutput input = active->Output.has_value() ? std::move(*active->Output) : SDecodeOutput {};
	active->Output.reset();
	void* payload = active->Payload;
	// Pinned while its type runs (xf4's review, finding 2): a Finalize may cancel the last request that holds its own
	// load, and Cancel stops a load nobody holds at once (§8.4) - inside the call, where it would unload the partial
	// payload the call holds and free the slot, whose index and record a slot the same Finalize makes next would take.
	// One InFlight count of the manager's makes the cancel pass it by; once the count goes (below, before the result is
	// applied) the next Pump's zero-ref drain (step 1) stops the load, or makes it Cached if it published meanwhile, as
	// for a Release inside the call. Every slot but a reload's shadow is pinned, a held one or not (xf4's refix review,
	// finding 1): a load reaches its Finalize with nothing holding it in a Continue step after an earlier step
	// cancelled its last holder (the deterministic pass runs every step at once, and a wait's rounds run no zero-ref
	// drain) or in a wait after a Release earlier in the frame, and a request made inside that Finalize pins and names
	// the slot, so its cancel reaches it. The pin queues no zero of its own: every loading slot started with a count (a
	// request's walk pins what it starts), and its counts' last drop queued its zero, which the drain has not handled
	// yet - it would have stopped the load - so AddRef finds that zero Queued and leaves it so (ArmZero), and the
	// release finds no Armed zero to push; the drain checks the counts again before it acts. A reload's shadow is never
	// pinned: no request names it (its id finds the slot it swaps into), and it holds no count, so a count raised and
	// dropped would queue a zero it never had, and the drain would stop the shadow as a load nobody wants.
	const bool bPinned = !active->ShadowOf.IsValid();
	if (bPinned)
	{
		Table.AddRef(Slot, ESlotCount::InFlight);
	}
	const HAsset previous = std::exchange(Finalizing, Slot);
	const uint64 tlsfBefore = ReadTlsfBytes();
	++NoWaitDepth;
	const EFinalizeResult result = type->Finalize(context, std::move(input), payload);
	--NoWaitDepth;
	const int64 tlsfDelta = static_cast<int64>(ReadTlsfBytes()) - static_cast<int64>(tlsfBefore);
	Finalizing = previous;
	// The same record (records never move), still this load's: the pin kept its slot.
	SSlotLoad& load = *active;
	frt_assert(LoadOf(Slot) == &load && load.bActive);
	load.Output = std::move(input);
	load.Payload = payload;
	// The CpuData charge's TLSF part (§8.7): what this Finalize call allocated, over every Continue step.
	load.TlsfDelta += tlsfDelta;
	if (result == EFinalizeResult::Failed)
	{
		if (load.Output->WorkerPayload == load.Payload)
		{
			load.Output->WorkerPayload = nullptr;   // adopted before it failed: unloaded below as the Payload
		}
		if (load.Payload != nullptr)
		{
			// Still pinned: a cancel inside this Unload passes the slot by as well.
			SUnloadContext unload { Slot, context.Id, context.AssetType, context.Type, false, false, context.Owner, false };
			++NoWaitDepth;
			load.Type->Unload(load.Payload, unload);
			--NoWaitDepth;
			load.Payload = nullptr;
		}
		load.bPendingFailure = true;
		load.FailCode = context.ErrorCode != 0u ? context.ErrorCode : Load001;
		load.FailText = context.ErrorText.IsEmpty() ? FString("finalize failed") : FString::Format("finalize failed: {}", context.ErrorText);
		load.FailCause = EFailCause::Load;
	}
	if (bPinned)
	{
		Table.ReleaseRef(Slot, ESlotCount::InFlight);   // a zero it leaves is queued for the drain, never handled here
	}
	switch (result)
	{
		case EFinalizeResult::Done:
			Publish(Slot, load);
			return false;
		case EFinalizeResult::Continue:
			++load.FinalizeSteps;
			return true;
		case EFinalizeResult::Failed:
			break;
	}
	FailSlot(Slot, load);
	return false;
}

void CStreamableManager::SImpl::Publish (HAsset Slot, SSlotLoad& Load)
{
	// What the finalized payload is made from (M9a amendment G4): the epoch its decode ran in, each resolution once.
	Load.From.TypeEpoch = Load.TypeEpoch;
	std::sort(Load.From.Resolved.begin(), Load.From.Resolved.end());
	Load.From.Resolved.erase(std::unique(Load.From.Resolved.begin(), Load.From.Resolved.end()), Load.From.Resolved.end());
	if (Load.ShadowOf.IsValid())
	{
		FinishShadow(Slot, Load);   // a reload: its payload waits for the swap in step 7 (decision 37)
		return;
	}
	// §8.5 step 4: the payload published, ContentVersion + 1; the owner keeps the private refs on its hard dependencies it
	// took when its load started (the request's pins go when the requests complete). The CpuData pool charges it (§8.7).
	Table.SetPayload(Slot, Load.Payload);
	Load.Payload = nullptr;
	Table.SetState(Slot, EAssetState::Ready);
	const uint32 version = Table.BumpContentVersion(Slot);
	TakeDepRefs(Load);
	Load.Output.reset();   // consumed: Finalize built the payload from it, or adopted its worker-built one
	// A transient keeps its registration (TransientChunks, TransientImports) until its slot is freed (M9b decision 19).
	Load.Failed = EFailCause::None;
	Load.PublishFrame = CurrentFrame;
	Table.SetLastUsedFrame(Slot, CurrentFrame);
	ChargeSlot(Slot, Load, GetLoadBytes(Load));
	RemoveActive(Slot.Index);
	// An Unbound slot that loaded again after a module load is a reload of the same slot (decision 24).
	const EAssetChange change = Load.bRebind ? EAssetChange::Reloaded : EAssetChange::Published;
	Load.bRebind = false;
	Load.bRetiredUnreplaced = false;
	Pending.push_back(SStreamableChange { Slot, Table.GetId64(Slot), change, version });
	++Totals.PublishedTotal;
	if (Load.bChanged)
	{
		QueueReload(Slot);   // its asset changed again while it loaded (a wait's commit): the next Pump reloads it
	}
}

void CStreamableManager::SImpl::FailSlot (HAsset Slot, SSlotLoad& Load)
{
	if (Load.ShadowOf.IsValid())
	{
		FailShadow(Slot, Load);   // a failed reload keeps the old payload (decision 37)
		return;
	}
	Load.bRebind = false;
	Load.bRetiredUnreplaced = false;   // Failed is listed below
	Load.From = SLoadedFrom {};        // no payload: its placeholder (M9a amendment G4)
	ChargeSlot(Slot, Load, 0u);
	Table.SetPayload(Slot, Load.Type != nullptr ? Load.Type->GetPlaceholder(EPlaceholder::Failed, Table.GetType(Slot), Load.RowType) : nullptr);
	Table.SetErrorText(Slot, Load.FailText);
	Table.SetState(Slot, EAssetState::Failed);
	const uint32 version = Table.BumpContentVersion(Slot);
	DropDepRefs(Load);   // a Failed owner needs none of its dependencies
	// A Failed transient keeps its registration too (M9b decision 19): an identical one shares the Failed slot while it is held.
	Load.Failed = Load.FailCause != EFailCause::None ? Load.FailCause : EFailCause::Load;
	Load.bPendingFailure = false;
	Load.bChanged = Load.Failed == EFailCause::Changed;   // freed at zero refs, made again by the next request (WalkClosure)
	DiscardLoadOutput(Slot, Load);
	RemoveActive(Slot.Index);
	Pending.push_back(SStreamableChange { Slot, Table.GetId64(Slot), EAssetChange::Failed, version });
	++Totals.FailedTotal;
	// Once per failed load, with its instigator chain (§8.9); silent after that until the asset changes.
	log::Error(log::Assets, "{} {}: {}", FormatDiagnosticCode(Load.FailCode), InstigatorChain(Slot), Load.FailText);
}


// ---------------- Counts and changes ----------------

void CStreamableManager::SImpl::OnZero (HAsset Slot)
{
	// Step 1 (§8.7): every count of Slot dropped to zero.
	SSlotLoad* load = LoadOf(Slot);
	if (load == nullptr)
	{
		return;   // a cooked slot never loaded
	}
	const EAssetState state = Table.GetState(Slot);
	if (state == EAssetState::Ready && (load->bTransient || load->bChanged))
	{
		// Not for the soft cache: nothing could revive a transient (no id lookup finds it), and a payload whose asset changed
		// while it was held is stale - its reload, if one runs, goes with it. It goes; a request loads the new data.
		FreeSlotNow(Slot);
	}
	else if (state == EAssetState::Ready)
	{
		// The soft cache: still Ready for TryGet, its private refs released so its dependencies can go Cached in their own
		// pools; the CpuData pool evicts it under pressure, the longest unused first (§8.7).
		Table.SetState(Slot, EAssetState::Cached);
		Table.SetLastUsedFrame(Slot, CurrentFrame);
		DropDepRefs(*load);   // a dependency left at zero is pushed to the zero queue, drained in this same call
		if (load->CachedPos == ~0u)
		{
			load->CachedPos = static_cast<uint32>(CachedSlots.size());
			CachedSlots.push_back(Slot.Index);
		}
	}
	else if (IsLoadingState(state))
	{
		// Nobody wants the load any more (Release): it stops and the slot goes, never Failed (§8.5 step 5).
		AbortLoad(Slot, *load);
		FreeSlotNow(Slot);
	}
	else if (state == EAssetState::Failed && (load->bChanged || load->bTransient))
	{
		// Made again by the next request (its asset changed); or a transient, which nothing could find or load again (§8.14:
		// freed at the next Pump once released, as a Ready one is).
		FreeSlotNow(Slot);
	}
	else if (state == EAssetState::Unbound && !bResumePending)
	{
		FreeSlotNow(Slot);   // decision 24: an Unbound slot nothing holds goes (the resume left it Unbound: its type is gone)
	}
	else if (state == EAssetState::Failed && !load->UnknownPath.IsEmpty())
	{
		// An unknown path's slot its path no longer names (the path resolved while a handle held it): nothing finds it.
		if (const auto it = UnknownPaths.find(load->UnknownPath); it == UnknownPaths.end() || it->second != Slot)
		{
			FreeSlotNow(Slot);
		}
	}
}

void CStreamableManager::SImpl::ReviveCachedWithRefs ()
{
	// A Cached slot somebody took a ref to outside a request (TryGet, a copied TAssetPtr) is Ready again, or waits for a
	// dependency it lost while Cached.
	const std::vector<uint32> cached = CachedSlots;
	for (const uint32 index : cached)
	{
		const HAsset slot = Table.GetHandle(index);
		if (Table.IsLive(slot) && Table.GetState(slot) == EAssetState::Cached && (Table.GetCount(slot, ESlotCount::Public) != 0u
			|| Table.GetCount(slot, ESlotCount::Private) != 0u || Table.GetCount(slot, ESlotCount::InFlight) != 0u))
		{
			ReviveHeldCached(slot);
		}
	}
}

void CStreamableManager::SImpl::DrainChangedFeeds ()
{
	Catalog.DrainChanged([this] (SAssetId64 Id) { OnAssetChanged(Id); });
	if (Provider != nullptr)
	{
		Provider->DrainChanged([this] (SAssetId64 Id) { OnAssetChanged(Id); });
	}
}

namespace
{
/**
 * Restarts a load whose asset changed while it loaded, as RestartInPlace does - its closure walked again from the catalog,
 * the walk's pins dropped at once - but keyed in the load's own issue order rather than under a new request's sequence (M9c;
 * R's R-6, decision 30, and the cross-piece review's codex-1). A deterministic wait finalizes only the loads keyed up to the
 * newest request it waits for (WaitMaxKey, §8.10), so a walk under a new sequence put the restarted load and every
 * dependency it now has past that bound for good; and deterministic FinalizePass goes strictly in key order and breaks at
 * the first load not ready, so an owner keyed before the restarted load - a parent that hard-references a first-import
 * .blend model, waiting for it - broke it in every round and the load was never reached. Walked as the request that issued
 * it, inside its entry, and that entry keyed again (RekeyEntry), the new dependencies order before the load, the load before
 * whatever waits for it, all inside the wait's bound. A load with no issue order of its own (a revive's) restarts in place.
 */
void RestartInItsIssueOrder (CStreamableManager::SImpl& Impl, HAsset Slot)
{
	SSlotLoad* const load = Impl.LoadOf(Slot);
	const SAssetId64 id = Impl.Table.GetId64(Slot);
	if (load == nullptr || load->Type == nullptr || Impl.Table.Find(id) != Slot)
	{
		return;   // no loader, or a slot no id lookup finds (a transient loads only what it was given)
	}
	const SIssueOrder order = load->OrderKey;
	if (order.Request == SIssueOrder {}.Request)
	{
		Impl.RestartInPlace(Slot, load->Priority);
		return;
	}
	if (load->bActive)
	{
		Impl.StopInFlight(Slot, *load);
	}
	load->bRestart = true;
	SRequest walk;
	walk.Priority = load->Priority;
	walk.Sequence = order.Request;
	walk.IssueFrame = load->IssueFrame;
	const SSlotRequester requester = Impl.Table.GetFirstRequester(Slot);
	walk.RequesterFile = requester.File;
	walk.RequesterLine = requester.Line;
	std::vector<std::pair<SIssueOrder, uint32>> before;   // the entry's active loads before the walk, by key
	for (const uint32 index : Impl.ActiveLoads)
	{
		const SIssueOrder key = Impl.Loads[index].OrderKey;
		if (key.Request == order.Request && (key.Local >> 32u) == (order.Local >> 32u))
		{
			before.emplace_back(key, index);
		}
	}
	std::sort(before.begin(), before.end());
	std::vector<HAsset> started;
	(void)Impl.WalkClosure(walk, static_cast<uint32>(order.Local >> 32u), id, started);
	if (SSlotLoad* const after = Impl.LoadOf(Slot))
	{
		after->bRestart = false;
	}
	RekeyEntry(Impl, order, before);
	if (!started.empty())
	{
		Impl.AdvanceLoads(started);
	}
	Impl.DropPins(walk);
}
}

void CStreamableManager::SImpl::DeferWaitChanges ()
{
	// Decision 52: a wait commits registry deltas (and the provider builds) so a LoadNow finds its own record. A slot made
	// after such a commit - the very slot that wait then loads - reads the new record, so the change is not its; and a load
	// still Queued has not asked for its data yet. Only a slot further on keeps the change, for the next full Pump: a wait
	// frees nothing (§8.11).
	// M9c (piece M; R's R-6, decision 30): a load still Building - waiting for its own build, nothing read or decoded, no
	// payload - whose record a commit of this wait changed starts again at once, as the next full Pump would start it
	// (StartQueuedReloads), and so walks its closure again from the catalog: a .blend model imported for the first time is
	// LabelsPending, with no sub-entry and so no hard dependency, until the export its own build escalated re-analyzes it
	// inside this very wait - its mesh and materials join the closure only then, and its Finalize finds their slots.
	// It frees nothing in that state (StopInFlight has no read, decode or payload to drop). It restarts keyed in its own issue
	// order (RestartInItsIssueOrder), so a deterministic wait keeps it, and its new dependencies, inside its bound and before
	// whatever waits for it; an interactive wait finalizes them through FinalizePass's walk of the needed loads' Deps.
	std::vector<HAsset> restart;
	const auto defer = [this] (SAssetId64 Id)
	{
		const HAsset slot = Table.Find(Id);
		if (Table.IsLive(slot) && Table.GetState(slot) != EAssetState::Queued)
		{
			WaitChanges.push_back(SDeferredChange { Id, slot, Table.GetLoadEpoch(slot) });
		}
	};
	Catalog.DrainChanged([this, &restart, &defer] (SAssetId64 Id)
	{
		const HAsset slot = Table.Find(Id);
		const SSlotLoad* const load = LoadOf(slot);
		if (Table.IsLive(slot) && Table.GetState(slot) == EAssetState::Building && load != nullptr && load->Type != nullptr && !load->bRevive
			&& !load->bReserved && !load->bTransient)
		{
			if (std::find(restart.begin(), restart.end(), slot) == restart.end())
			{
				restart.push_back(slot);
			}
			return;
		}
		defer(Id);
	});
	if (Provider != nullptr)
	{
		Provider->DrainChanged(defer);
	}
	for (const HAsset slot : restart)
	{
		if (Table.IsLive(slot) && Table.GetState(slot) == EAssetState::Building)
		{
			RestartInItsIssueOrder(*this, slot);
		}
	}
}

void CStreamableManager::SImpl::ApplyWaitChanges ()
{
	std::vector<SDeferredChange> changes;
	changes.swap(WaitChanges);
	for (const SDeferredChange& change : changes)
	{
		// Still the slot the change found, on the same load: a load started since read the new data.
		if (Table.IsLive(change.Slot) && Table.GetLoadEpoch(change.Slot) == change.LoadEpoch && Table.Find(change.Id) == change.Slot)
		{
			OnAssetChanged(change.Id);
		}
	}
}

void CStreamableManager::SImpl::OnAssetChanged (SAssetId64 Id)
{
	const HAsset slot = Table.Find(Id);
	SSlotLoad* load = LoadOf(slot);
	if (load == nullptr)
	{
		return;
	}
	if (load->bReserved)
	{
		return;   // nothing read yet: its load, once admitted, reads the new data (or fails before it reads, if the asset went or
		          // now has another type: AdvanceLoads)
	}
	const bool bHeld = Table.GetCount(slot, ESlotCount::Public) != 0u || Table.GetCount(slot, ESlotCount::Private) != 0u
		|| Table.GetCount(slot, ESlotCount::InFlight) != 0u;
	switch (Table.GetState(slot))
	{
		case EAssetState::Failed:
			// V10: retried after a change - when nobody holds it, the next request loads anew; a held one loads again in
			// place in this Pump (StartQueuedReloads), when it can (NeedsRetry).
			if (bHeld)
			{
				load->bChanged = true;
				QueueReload(slot);
			}
			else
			{
				FreeSlotNow(slot);
			}
			break;
		case EAssetState::Cached:
			if (bHeld)
			{
				load->bChanged = true;   // a ref taken since the drain (TryGet): reloaded once revived (ReviveIfCached)
			}
			else
			{
				FreeSlotNow(slot);   // the next request loads the new data
			}
			break;
		case EAssetState::Registered:
		case EAssetState::Unbound:
			load->bChanged = true;   // nothing loaded to reload: its next load (a resume's included) reads the new data
			break;
		default:
			// Decision 37: a Ready slot reloads through a shadow load and the swap in step 7; a loading one loads again.
			load->bChanged = true;
			QueueReload(slot);
			break;
	}
}


// ---------------- Reload (decision 37, §9.1) ----------------

void CStreamableManager::SImpl::QueueReload (HAsset Slot)
{
	SSlotLoad* load = LoadOf(Slot);
	if (load == nullptr || load->bReloadQueued)
	{
		return;
	}
	load->bReloadQueued = true;
	ReloadQueue.push_back(Slot);
}

void CStreamableManager::SImpl::StartQueuedReloads ()
{
	std::vector<HAsset> queue;
	queue.swap(ReloadQueue);
	for (const HAsset slot : queue)
	{
		SSlotLoad* load = LoadOf(slot);
		if (load == nullptr)
		{
			continue;
		}
		load->bReloadQueued = false;
		if (!load->bChanged || load->bTransient)
		{
			continue;
		}
		const bool bHeld = Table.GetCount(slot, ESlotCount::Public) != 0u || Table.GetCount(slot, ESlotCount::Private) != 0u
			|| Table.GetCount(slot, ESlotCount::InFlight) != 0u;
		switch (Table.GetState(slot))
		{
			case EAssetState::Ready:
				if (bHeld)
				{
					StartShadow(slot);   // unheld, its zero-ref drain frees it as stale
				}
				break;
			case EAssetState::Failed:
				if (bHeld && NeedsRetry(slot, *load))
				{
					RestartInPlace(slot, ELoadPriority::High);
				}
				break;
			case EAssetState::Queued:
			case EAssetState::Building:
			case EAssetState::Reading:
			case EAssetState::Decoding:
			case EAssetState::WaitingDeps:
			case EAssetState::Finalizing:
				// What it read may be the old data: it loads again (a revival waits for its dependencies and is reloaded
				// once Ready; a reserved slot has read nothing). An asset that went or now has another type fails the
				// restarted load before it reads (AdvanceLoads), never decoded by the slot's old type.
				// It restarts keyed in its own issue order (RestartInItsIssueOrder): a restart under a new sequence ordered the
				// load, and the dependencies it may have now, after an owner that waits for it, which deterministic streaming's
				// FinalizePass then stopped at for good (the cross-piece review's codex-1: a first-import .blend model whose
				// re-analysis lands in a full Pump).
				if (!load->bRevive && !load->bReserved && load->Type != nullptr)
				{
					RestartInItsIssueOrder(*this, slot);
				}
				break;
			default:
				break;   // Cached (reloaded once revived), Registered, Unbound: their next load reads the new data
		}
	}
}

void CStreamableManager::SImpl::StartShadow (HAsset Slot)
{
	SSlotLoad* owner = LoadOf(Slot);
	if (owner == nullptr || owner->Type == nullptr || owner->bTransient)
	{
		return;
	}
	if (owner->Shadow.IsValid())
	{
		FreeShadow(owner->Shadow);   // the latest change wins
		owner = LoadOf(Slot);
	}
	const SAssetId64 id = Table.GetId64(Slot);
	if (!MatchesCatalog(Slot, *owner))
	{
		// The slot's type columns are fixed: an asset that went or now has another type cannot swap into it. The old payload
		// serves until it is released (it is stale, so it is freed then, not Cached) and a request loads the new one.
		log::Error(log::Assets, "{} {}: its asset changed into one this slot cannot hold (removed, or now another type); the old payload stays "
			"until it is released", FormatDiagnosticCode(Load001), InstigatorChain(Slot));
		return;
	}

	// The shadow: a hidden slot of the same id and types (no id lookup finds it), loading the new data at High while the
	// old payload serves.
	const std::span<const reflect::TypeId> closureView = Table.GetCodeTypeClosure(Slot);
	const std::vector<reflect::TypeId> closure(closureView.begin(), closureView.end());
	const FString name(Table.GetDebugName(Slot));
	SSlotInit init;
	init.Id64 = id;
	init.Id = Table.GetAssetId(Slot);
	init.AssetType = Table.GetAssetType(Slot);
	init.Type = Table.GetType(Slot);
	init.RowType = owner->RowType;
	init.Payload = owner->Type->GetPlaceholder(EPlaceholder::Loading, init.Type, init.RowType);
	init.DebugName = name;
	init.CodeTypeClosure = closure;
	init.bMapId = false;
	const IAssetType* const type = owner->Type;
	const reflect::TypeId rowType = owner->RowType;
	const HAsset shadow = Table.CreateSlot(init);
	if (!shadow.IsValid())
	{
		log::Error(log::Assets, "the slot table refused a slot for the reload of {}: it is full ({} slots)", DebugNameOf(id), Table.GetCapacity());
		return;
	}
	NewLoadRecord(shadow, type, rowType).ShadowOf = Slot;
	LoadOf(Slot)->Shadow = shadow;
	const SSlotRequester requester = Table.GetFirstRequester(Slot);
	Table.SetFirstRequester(shadow, requester.File, requester.Line);

	// Its closure, pinned like a request's (§9.1): each hard dependency the catalog now lists walked as a root of an
	// internal walk at High; the pins stay until the swap or the failure. The shadow keys after them all.
	SRequest walk;
	walk.Priority = ELoadPriority::High;
	walk.Sequence = NextRequestSequence++;
	walk.IssueFrame = CurrentFrame;
	walk.RequesterFile = requester.File;
	walk.RequesterLine = requester.Line;
	std::vector<SAssetId64> depIds;
	Catalog.ForEachHardDependency(id, [&] (SAssetId64 Target, bool /*bRow*/) { depIds.push_back(Target); });
	std::vector<HAsset> started;
	std::vector<HAsset> deps;
	std::vector<SAssetId64> keptIds;
	for (uint32 i = 0u; i < depIds.size(); ++i)
	{
		const HAsset dep = WalkClosure(walk, i, depIds[i], started);
		if (dep.IsValid())
		{
			deps.push_back(dep);
			keptIds.push_back(depIds[i]);
		}
	}
	SSlotLoad& load = Loads[shadow.Index];
	load.Deps = std::move(deps);
	load.DepIds = std::move(keptIds);
	load.bDepsKnown = true;
	TakeDepRefs(load);
	load.ShadowPins = std::move(walk.Pins);
	walk.Pins.clear();
	walk.bPinsHeld = false;
	load.OrderKey = SIssueOrder { walk.Sequence, static_cast<uint64>(depIds.size()) << 32u };
	load.IssueFrame = CurrentFrame;
	StartLoad(shadow, ELoadPriority::High);
	started.push_back(shadow);
	AdvanceLoads(started);
}

void CStreamableManager::SImpl::FinishShadow (HAsset Shadow, SSlotLoad& Load)
{
	// Finalized: the new payload waits in the shadow's record for the swap in step 7, so it never replaces the old one
	// inside a wait or mid-frame.
	Load.ShadowBytes = GetLoadBytes(Load);
	Load.bSwapReady = true;
	Load.Output.reset();   // a shadow is never a transient's (a transient never reloads): it has no registration to keep
	Table.SetState(Shadow, EAssetState::Ready);
	RemoveActive(Shadow.Index);
	PendingSwaps.push_back(Shadow);
}

void CStreamableManager::SImpl::FailShadow (HAsset Shadow, SSlotLoad& Load)
{
	// Decision 37: a failed reload keeps the old payload and logs once; the slot stays marked changed, so once released it
	// is freed rather than Cached and its next load tries the new data again.
	const HAsset slot = Load.ShadowOf;
	log::Error(log::Assets, "{} {}: its reload failed and the old payload stays: {}", FormatDiagnosticCode(Load.FailCode != 0u ? Load.FailCode : Load001),
		InstigatorChain(slot), Load.FailText);
	++Totals.FailedTotal;
	FreeShadow(Shadow);
}

void CStreamableManager::SImpl::FreeShadow (HAsset Shadow)
{
	SSlotLoad* load = LoadOf(Shadow);
	if (load == nullptr)
	{
		return;
	}
	if (load->bActive)
	{
		AbortLoad(Shadow, *load);   // its reads and decode cancelled, a partial payload unloaded, its output discarded
	}
	if (load->Payload != nullptr && load->Type != nullptr)
	{
		// A finalized shadow's payload, never swapped in.
		// Decision 19: Owner is the slot it would have swapped into, so a type keyed by it (the GpuTextures pool) drops the
		// queued replacement and leaves the published payload alone.
		SUnloadContext context { Shadow, Table.GetId64(Shadow), Table.GetAssetType(Shadow), Table.GetType(Shadow), false, false, OwnerOf(Shadow),
			false };
		++NoWaitDepth;
		load->Type->Unload(load->Payload, context);
		--NoWaitDepth;
	}
	load->Payload = nullptr;
	load->bSwapReady = false;
	PendingSwaps.erase(std::remove(PendingSwaps.begin(), PendingSwaps.end(), Shadow), PendingSwaps.end());
	DropDepRefs(*load);
	for (const HAsset pin : load->ShadowPins)
	{
		Table.ReleaseRef(pin, ESlotCount::InFlight);
	}
	load->ShadowPins.clear();
	if (SSlotLoad* owner = LoadOf(load->ShadowOf); owner != nullptr && owner->Shadow == Shadow)
	{
		owner->Shadow = HAsset {};
	}
	load->ShadowOf = HAsset {};
	load->Generation = 0u;
	Table.FreeSlot(Shadow);
}

bool CStreamableManager::SImpl::IsUnchangedReload (HAsset Shadow, const SSlotLoad& Load) const
{
	// M9a amendment G4. Each test names a reason equal values could still make another payload; any doubt reloads.
	const HAsset slot = Load.ShadowOf;
	const SSlotLoad* const owner = LoadOf(slot);
	if (Provider == nullptr || owner == nullptr || owner->Shadow != Shadow || owner->bReloadQueued || owner->bTransient
		|| Table.GetState(slot) != EAssetState::Ready || owner->Type == nullptr || owner->Type != Load.Type)
	{
		return false;   // no published payload to keep, a newer change waiting, or another loader
	}
	const SLoadedFrom& from = owner->From;
	if (!from.bKnown || from.TypeEpoch != Pool.GetEpoch())
	{
		return false;   // values with no raw hash (a transient build's), or a module barrier since its decode: other code
	}
	const EAssetTypeIndex assetType = Table.GetAssetType(slot);
	if (!Types.IsValid(assetType) || Types.Get(assetType).Reload != EReloadPolicy::SwapPayload)
	{
		return false;   // a type that copies data out of its dependencies at Finalize (§9.2) finalizes again
	}
	if (const IResidencyPool* const pool = owner->Type->GetPool(); pool != nullptr && !pool->IsCopyCurrent(slot))
	{
		return false;   // its pool's copy failed or was dropped (the GPU shows another payload): the reload retries its upload
	}
	if (Load.Deps != owner->Deps || Load.DepIds != owner->DepIds || NamesAGoneSlot(*owner))
	{
		return false;   // its hard closure changed (another dependency, another slot of one): FindSlot answers differently
	}
	for (const SLoadedFrom::SResolved& resolved : from.Resolved)
	{
		if (ResolveAuthoredId(*this, Shadow, resolved.Authored) != resolved.Canonical)
		{
			return false;   // an id it names resolves elsewhere now (an alias, a rename, a moved GUID)
		}
	}
	const SAssetId64 id = Table.GetId64(Shadow);
	if (Dispatcher.GetChunkCount(id) != from.Values.size())
	{
		return false;
	}
	for (uint32 i = 0u; i < from.Values.size(); ++i)
	{
		SIoChunkLocation location;
		const SIoChunkId chunk = SIoChunkId::Make(id, static_cast<uint16>(i), i == 0u ? EIoChunkKind::Header : EIoChunkKind::Bulk);
		if (!Dispatcher.ResolveChunk(chunk, location) || location.IsMemory() || location.RawHash != from.Values[i].RawHash
			|| location.RawSize != from.Values[i].RawSize)
		{
			return false;   // other bytes (or a transient build's blocks): a real reload
		}
	}
	return true;
}

void CStreamableManager::SImpl::ApplySwaps ()
{
	// Step 7: each finalized shadow's payload swapped into its slot, in issue order (deterministic mode publishes the same
	// sequence every run); ContentVersion + 1, Reloaded listed, the old payload unloaded with its type's code. Raw pointers
	// into the old payload were valid until this full Pump (§8.3); handles and TAssetPtrs stay valid (§9.1).
	std::vector<HAsset> swaps;
	swaps.swap(PendingSwaps);
	std::sort(swaps.begin(), swaps.end(), [&] (HAsset A, HAsset B) { return Loads[A.Index].OrderKey < Loads[B.Index].OrderKey; });
	for (const HAsset shadow : swaps)
	{
		SSlotLoad* load = LoadOf(shadow);
		if (load == nullptr || !load->bSwapReady)
		{
			continue;
		}
		const HAsset slot = load->ShadowOf;
		SSlotLoad* owner = LoadOf(slot);
		if (owner == nullptr || owner->Shadow != shadow || Table.GetState(slot) != EAssetState::Ready)
		{
			FreeShadow(shadow);
			continue;
		}
		void* const old = const_cast<void*>(Table.GetPayload(slot));
		Table.SetPayload(slot, load->Payload);
		load->Payload = nullptr;
		load->bSwapReady = false;
		const uint32 version = Table.BumpContentVersion(slot);
		// The new payload's hard dependencies replace the old one's (the shadow took its private refs when it started).
		DropDepRefs(*owner);
		owner->Deps = std::move(load->Deps);
		owner->DepIds = std::move(load->DepIds);
		owner->NamedSlots = std::move(load->NamedSlots);   // what the new payload names (M9a decision 2)
		owner->From = std::move(load->From);               // what it is made from: the next reload's cutoff baseline (G4)
		load->From = SLoadedFrom {};
		owner->bDepsKnown = true;
		owner->bPrivateRefsHeld = load->bPrivateRefsHeld;
		load->Deps.clear();
		load->DepIds.clear();
		load->NamedSlots.clear();
		load->bPrivateRefsHeld = false;
		owner->bChanged = false;
		owner->Shadow = HAsset {};
		owner->PublishFrame = CurrentFrame;
		Table.SetLastUsedFrame(slot, CurrentFrame);
		ChargeSlot(slot, *owner, load->ShadowBytes);
		if (old != nullptr && owner->Type != nullptr)
		{
			// Decision 19: the old payload of a swap (bSwapped), with its own slot as Owner.
			SUnloadContext context { slot, Table.GetId64(slot), Table.GetAssetType(slot), Table.GetType(slot), false, false, slot, true };
			++NoWaitDepth;
			owner->Type->Unload(old, context);
			--NoWaitDepth;
		}
		for (const HAsset pin : load->ShadowPins)
		{
			Table.ReleaseRef(pin, ESlotCount::InFlight);
		}
		load->ShadowPins.clear();
		load->ShadowOf = HAsset {};
		load->Generation = 0u;
		Table.FreeSlot(shadow);
		Pending.push_back(SStreamableChange { slot, Table.GetId64(slot), EAssetChange::Reloaded, version });
	}
}

void CStreamableManager::SImpl::RestartInPlace (HAsset Slot, ELoadPriority Priority)
{
	SSlotLoad* load = LoadOf(Slot);
	const SAssetId64 id = Table.GetId64(Slot);
	if (load == nullptr || load->Type == nullptr || Table.Find(id) != Slot)
	{
		return;   // no loader, or a slot no id lookup finds (a transient loads only what it was given)
	}
	if (load->bActive)
	{
		StopInFlight(Slot, *load);
	}
	load->bRestart = true;
	// A walk of its own, as a request's: the slot starts again with its dependencies from the catalog (its asset's change
	// may have changed them); the walk's pins go at once, the owner's private refs keep what loads.
	SRequest walk;
	walk.Priority = Priority;
	walk.Sequence = NextRequestSequence++;
	walk.IssueFrame = CurrentFrame;
	const SSlotRequester requester = Table.GetFirstRequester(Slot);
	walk.RequesterFile = requester.File;
	walk.RequesterLine = requester.Line;
	std::vector<HAsset> started;
	(void)WalkClosure(walk, 0u, id, started);
	if (SSlotLoad* after = LoadOf(Slot))
	{
		after->bRestart = false;
	}
	if (!started.empty())
	{
		AdvanceLoads(started);
	}
	DropPins(walk);
}

void CStreamableManager::SImpl::StopInFlight (HAsset Slot, SSlotLoad& Load)
{
	if (Table.GetState(Slot) == EAssetState::Reading)
	{
		Dispatcher.CancelSlot(Slot, Table.GetLoadEpoch(Slot));   // only this slot's group (decision 16)
	}
	if (Load.bDecodeInFlight)
	{
		Pool.Cancel(Load.DecodeGroup);   // its completion, run or not, finds a new LoadEpoch and is discarded
		Load.bDecodeInFlight = false;
	}
	if (Load.Output.has_value() && Load.Output->WorkerPayload == Load.Payload)
	{
		Load.Output->WorkerPayload = nullptr;   // adopted by a Finalize that returned Continue: the Payload below is it
	}
	if (Load.Payload != nullptr && Load.Type != nullptr)
	{
		SUnloadContext context { Slot, Table.GetId64(Slot), Table.GetAssetType(Slot), Table.GetType(Slot), false, false, OwnerOf(Slot), false };
		++NoWaitDepth;
		Load.Type->Unload(Load.Payload, context);
		--NoWaitDepth;
	}
	Load.Payload = nullptr;
	Load.FinalizeSteps = 0u;
	DiscardLoadOutput(Slot, Load);
	Load.bPendingFailure = false;
}


// ---------------- Pump and the wait ----------------

uint32 CStreamableManager::SImpl::WaitRound (EPumpScope Scope)
{
	if (bResumePending && !bBarrierRunning)
	{
		ResumeAfterBarrier(false);   // a barrier with no module load after it (an exit): resumed by the first pump
	}
	uint32 progressed = Pool.PumpCompletions();
	++NoWaitDepth;   // a registry callback or the provider's commit may not wait (§8.11)
	Catalog.Tick(Scope);
	if (Provider != nullptr)
	{
		Provider->Tick(Scope);
	}
	--NoWaitDepth;
	DeferWaitChanges();
	progressed += ResolvePendingRequests();
	progressed += AdvanceLoads();
	progressed += DrainIo();
	progressed += ProcessDecodeResults();
	progressed += FinalizePass(Scope, 0.0);
	progressed += UpdateRequests();
	return progressed;
}

bool CStreamableManager::SImpl::CanProgress (EPumpScope Scope) const
{
	// Decision 53: something queued, building, reading, decoding, open-pending or about to finalize, or a catalog,
	// provider or pool that can still change what the wait waits for - and, for a Frame-scope wait whose rounds are full
	// Pumps, changes to publish, reloads to start, shadows to swap and retired payloads to unload.
	if (Scope == EPumpScope::Frame && (!Pending.empty() || !ReloadQueue.empty() || !PendingSwaps.empty() || !RetiredPayloads.empty()))
	{
		return true;
	}
	for (const uint32 index : ActiveLoads)
	{
		const HAsset slot = Table.GetHandle(index);
		const SSlotLoad& load = Loads[index];
		switch (Table.GetState(slot))
		{
			case EAssetState::Queued:
			case EAssetState::Building:
			case EAssetState::Reading:
			case EAssetState::Decoding:
				return true;
			case EAssetState::WaitingDeps:
			case EAssetState::Finalizing:
				if (load.bPendingFailure || AreDepsSettled(load))
				{
					return true;
				}
				break;
			default:
				break;
		}
	}
	if (!DecodeDone.empty() || Link->DecodesInFlight.load(std::memory_order_relaxed) != 0u || !Dispatcher.IsIdle() || !Pool.IsIdle())
	{
		return true;
	}
	if (Provider != nullptr && (!Provider->IsIdle() || Provider->GetNextDeadline() >= 0.0))
	{
		return true;
	}
	if (Catalog.GetNextDeadline() >= 0.0)
	{
		return true;
	}
	const bool bScanRunning = !Catalog.IsInitialScanComplete();
	for (uint32 index = 0u; index < RequestHighWater; ++index)
	{
		const SRequest* request = GetRequest(index);
		if (request == nullptr || request->Generation.load(std::memory_order_relaxed) == 0u || request->Unresolved == 0u)
		{
			continue;
		}
		// Waiting for the scan to commit an id (decision 52), or held by admission while its pools have room to admit it in a
		// wait round (a wait never evicts, §8.11, so a request held by an over-budget pool cannot progress here; M8 decision
		// 49: the pools of its entries).
		if (request->bAdmissionHeld ? FindOverBudgetPool(*request) == nullptr : bScanRunning)
		{
			return true;
		}
	}
	return false;
}

bool CStreamableManager::SImpl::PumpUntil (TFunctionRef<bool ()> Done, double TimeoutSeconds, EPumpScope Scope)
{
	frt_assert(IsMainThread());
	frt_assert(!jobs::CWorkerPool::IsWorkerThread());
	// Never inside Finalize, Unload, a pool tick or a registry callback (§8.11); inside an OnComplete callback it is a
	// nested wait like any other.
	[[maybe_unused]] const bool bWaitAllowedHere = NoWaitDepth == 0u;
	frt_assert(bWaitAllowedHere);
	if (Scope == EPumpScope::Frame)
	{
		// The outermost wait, whose rounds are full Pumps: a full Pump's work - the zero-ref drain, evictions, swaps,
		// callbacks, publication - is legal only outside every Pump. Inside one (an OnComplete callback) it asserts, and
		// waits as the nested, Wait-scope wait it has to be.
		[[maybe_unused]] const bool bOutsideEveryPump = FullPumpDepth == 0u && !bFrameWait;
		frt_assert(bOutsideEveryPump);
		if (bOutsideEveryPump)
		{
			return PumpUntilInFrames(Done, TimeoutSeconds);
		}
		Scope = EPumpScope::Wait;
	}
	const double deadline = TimeoutSeconds >= 0.0 ? NowSeconds() + TimeoutSeconds : -1.0;
	for (;;)
	{
		const uint32 progressed = WaitRound(Scope);
		if (Done())
		{
			return true;
		}
		const double now = NowSeconds();
		if (deadline >= 0.0 && now >= deadline)
		{
			return false;
		}
		if (progressed != 0u)
		{
			continue;
		}
		if (!CanProgress(Scope))
		{
			LogCannotProgress(Scope);
			return false;
		}
		BlockForEvents(deadline, now);
	}
}

bool CStreamableManager::SImpl::PumpUntilInFrames (TFunctionRef<bool ()> Done, double TimeoutSeconds)
{
	// See LoadPipeline.h; PumpUntil checked that no Pump runs.
	const double deadline = TimeoutSeconds >= 0.0 ? NowSeconds() + TimeoutSeconds : -1.0;
	std::vector<SStreamableChange> published;
	bFrameWait = true;
	FrameWaitDeadline = deadline;
	bool bDone = false;
	for (;;)
	{
		const uint32 progressed = PumpRound(SPumpParams { CurrentFrame, 0.0 });   // no finalize budget: a wait ignores it
		published.insert(published.end(), Published.begin(), Published.end());
		if (Done())
		{
			bDone = true;
			break;
		}
		const double now = NowSeconds();
		if (deadline >= 0.0 && now >= deadline)
		{
			break;
		}
		if (progressed != 0u)
		{
			continue;
		}
		if (!CanProgress(EPumpScope::Frame))
		{
			LogCannotProgress(EPumpScope::Frame);
			break;
		}
		BlockForEvents(deadline, now);
	}
	bFrameWait = false;
	FrameWaitDeadline = -1.0;
	Published = std::move(published);   // what every round published, in order, until the next full Pump
	return bDone;
}

void CStreamableManager::SImpl::BlockForEvents (double Deadline, double Now)
{
	// One event for everything (decision 53): a worker task's end, a completion, NotifyExternal from the I/O sink; at the
	// latest at the caller's, the registry's or the scheduler's deadline.
	double wait = Deadline >= 0.0 ? Deadline - Now : -1.0;
	const auto nearest = [&] (double Next)
	{
		if (Next >= 0.0)
		{
			const double seconds = std::max(0.0, Next - Now);
			wait = wait < 0.0 ? seconds : std::min(wait, seconds);
		}
	};
	nearest(Catalog.GetNextDeadline());
	if (Provider != nullptr)
	{
		nearest(Provider->GetNextDeadline());
	}
	++WaitBlocks;
	(void)Pool.WaitForCompletions(wait);
}

void CStreamableManager::SImpl::LogCannotProgress (EPumpScope Scope) const
{
	FString dump;
	if (CStreamableManager* const manager = GCurrentManager.load(std::memory_order_acquire))
	{
		manager->DumpLoaded(dump);
	}
	// What only a full Pump drains, so a Wait-scope wait over a predicate like IsIdle can never see it go (§8.11).
	FString fullPumpWork;
	if (Scope == EPumpScope::Wait && (!Pending.empty() || !ReloadQueue.empty() || !PendingSwaps.empty()))
	{
		fullPumpWork = FString::Format("; {} undelivered change(s), {} queued reload(s) and {} finalized reload(s) wait for a full Pump "
			"(a Frame-scope PumpUntil runs full Pumps)", Pending.size(), ReloadQueue.size(), PendingSwaps.size());
	}
	log::Warning(log::Assets, "wait cannot progress: nothing is queued, building, reading or decoding that could end it{}\n{}", fullPumpWork, dump);
}

void CStreamableManager::SImpl::DeterministicWait ()
{
	// §8.10 step 4: every load issued up to Frame - LatencyFrames decoded (or failed) and every such request resolved,
	// escalated first (decision 20). Finalizing waits for step 6, in issue order. Inside a Frame-scope wait every load is
	// due, and this wait ends at that wait's deadline.
	const auto due = [&] (uint64 IssueFrame) { return bFrameWait || IssueFrame + LatencyFrames <= CurrentFrame; };
	std::vector<std::pair<uint32, uint32>> requests;
	for (uint32 index = 0u; index < RequestHighWater; ++index)
	{
		SRequest* request = GetRequest(index);
		if (request != nullptr && request->Generation.load(std::memory_order_relaxed) != 0u && !request->IsComplete() && due(request->IssueFrame))
		{
			if (request->Priority < ELoadPriority::High)
			{
				SetRequestPriority(*request, ELoadPriority::High);
			}
			requests.emplace_back(index, request->Generation.load(std::memory_order_relaxed));
		}
	}
	const auto ready = [&] ()
	{
		for (const auto& [index, generation] : requests)
		{
			const SRequest* request = FindRequest(index, generation);
			if (request != nullptr && request->Unresolved != 0u)
			{
				return false;
			}
		}
		for (const uint32 index : ActiveLoads)
		{
			const SSlotLoad& load = Loads[index];
			if (!due(load.IssueFrame))
			{
				continue;
			}
			const EAssetState state = Table.GetState(Table.GetHandle(index));
			if (state != EAssetState::WaitingDeps && state != EAssetState::Finalizing)
			{
				return false;
			}
		}
		return true;
	};
	if (ready())
	{
		return;
	}
	const uint64 blocksBefore = WaitBlocks;
	std::vector<std::pair<uint32, uint32>> savedTargets = std::move(WaitTargets);
	const SIssueOrder savedMaxKey = WaitMaxKey;
	WaitTargets.clear();
	WaitMaxKey = SIssueOrder { 0u, 0u };   // finalize nothing inside: step 6 does, in issue order
	const double timeout = FrameWaitDeadline >= 0.0 ? std::max(0.0, FrameWaitDeadline - NowSeconds()) : -1.0;
	(void)PumpUntil(ready, timeout, EPumpScope::Wait);
	WaitTargets = std::move(savedTargets);
	WaitMaxKey = savedMaxKey;
	if (WaitBlocks != blocksBefore)
	{
		++Totals.DeterministicWaitsTotal;
	}
}

void CStreamableManager::SImpl::Pump (const SPumpParams& Params)
{
	(void)PumpRound(Params);
}

uint32 CStreamableManager::SImpl::PumpRound (const SPumpParams& Params)
{
	frt_assert(IsMainThread());
	[[maybe_unused]] const bool bNotInsideAPump = FullPumpDepth == 0u && NoWaitDepth == 0u;
	frt_assert(bNotInsideAPump);
	++FullPumpDepth;
	CurrentFrame = Params.Frame;
	if (bResumePending && !bBarrierRunning)
	{
		ResumeAfterBarrier(false);   // a barrier with no module load after it (an exit)
	}

	// 1. Zero refs: Ready goes Cached, a load nobody wants stops; a ref taken in between wins (the drain re-checks).
	uint32 progressed = Table.DrainZeroQueue([this] (HAsset Slot) { OnZero(Slot); });
	ReviveCachedWithRefs();

	// 2. Registry commits and the provider's tick (whole deltas, decision 52), then the change feeds (the changes earlier
	// waits kept first), the requests not resolved yet (the scan's new ids, admission) and the reloads the changes asked
	// for (decision 37).
	progressed += Pool.PumpCompletions();
	++NoWaitDepth;
	Catalog.Tick(EPumpScope::Frame);
	if (Provider != nullptr)
	{
		Provider->Tick(EPumpScope::Frame);
	}
	--NoWaitDepth;
	ApplyWaitChanges();
	DrainChangedFeeds();
	progressed += ResolvePendingRequests();
	progressed += static_cast<uint32>(ReloadQueue.size());
	StartQueuedReloads();

	// 3. New work: builds ensured again, reads issued (one batch per priority).
	progressed += AdvanceLoads();

	// 4. Deterministic mode: wait for everything issued up to Frame - LatencyFrames.
	if (bDeterministic)
	{
		DeterministicWait();
	}

	// 5. I/O and decode completions (stale ones discarded).
	progressed += Pool.PumpCompletions();
	progressed += DrainIo();
	progressed += ProcessDecodeResults();
	progressed += AdvanceLoads();   // a miss sent back to Building, a cancelled read: on again at once

	// 6. Finalize in issue order while the budget allows, dependencies first.
	progressed += FinalizePass(EPumpScope::Frame, Params.FinalizeBudgetMs);
	progressed += UpdateRequests();

	// 7. Hot-reload swaps of CPU payloads (decision 37), then the payloads M9a decision 2's revive rule retired since the last
	// full Pump unloaded (§8.3: raw pointers into them were valid until this Pump).
	progressed += static_cast<uint32>(PendingSwaps.size() + RetiredPayloads.size());
	ApplySwaps();
	UnloadRetiredPayloads();

	// 8. CPU pool ticks (§8.7; M8 decision 49): each registered pool's TickCpu (the CpuData pool's high-water trim), then the
	// manager evicts that pool's Cached slots while it is over budget; then admission, whenever CpuData is under its budget,
	// as before M8: AdmitRequest asks each held request's own pools, so another pool still over budget holds only the
	// requests of its assets, and CpuData's are admitted in this Pump, not the next.
	const uint32 held = bFrameWait ? CountHeldRequests() : 0u;   // the requests admitted here are progress (a scan: waits only)
	const SResidencyContext context { Params.Frame, bDeterministic, Desc.SoftCacheMinFrames };
	++NoWaitDepth;
	for (IResidencyPool* pool : Pools)
	{
		pool->TickCpu(context);
		EvictOverBudget(*pool);
	}
	if (!IsOverBudget(*CpuPool))
	{
		(void)ResolvePendingRequests();   // the requests admission held (decision 20)
	}
	--NoWaitDepth;
	if (bFrameWait)
	{
		progressed += held - std::min(held, CountHeldRequests());
	}

	// 9. Callbacks, from a local list.
	progressed += RunCallbacks();
	progressed += UpdateRequests();

	// 10. Publish.
	progressed += static_cast<uint32>(Pending.size());
	Published = std::move(Pending);
	Pending.clear();
	--FullPumpDepth;
	return progressed;
}

bool CStreamableManager::SImpl::IsIdle () const
{
	if (!ActiveLoads.empty() || !DecodeDone.empty() || !Pending.empty() || !PendingSwaps.empty() || !RetiredPayloads.empty() || !ReloadQueue.empty()
		|| Link->DecodesInFlight.load(std::memory_order_relaxed) != 0u)
	{
		return false;
	}
	for (uint32 index = 0u; index < RequestHighWater; ++index)
	{
		const SRequest* request = GetRequest(index);
		if (request != nullptr && request->Generation.load(std::memory_order_relaxed) != 0u && request->Unresolved != 0u)
		{
			return false;
		}
	}
	return std::all_of(Pools.begin(), Pools.end(), [] (const IResidencyPool* Pool) { return Pool->IsIdle(); });
}

void CStreamableManager::SImpl::AccountSyncLoad (const std::source_location& Where)
{
	if (!Phases.empty())
	{
		return;   // a loading phase's synchronous loads are not gameplay's
	}
	++Totals.SyncLoadsInGameplay;
	const FString location = FString::Format("{}:{}", Where.file_name(), Where.line());
	if (!SyncLoadLocations.insert(location).second)
	{
		return;   // logged once per location (§8.11)
	}
	if (SyncPolicy == ESyncLoadPolicy::Fail)
	{
		log::Error(log::Assets, "{} a synchronous load outside a loading phase at {} ([Assets] SyncLoadPolicy=Fail)", FormatDiagnosticCode(Load002), location);
	}
	else
	{
		log::Warning(log::Assets, "{} a synchronous load outside a loading phase at {}", FormatDiagnosticCode(Load002), location);
	}
}


// ---------------- The GPU pools' budgets (M9a decision 24) ----------------

SGpuPoolBudgets ComputeGpuPoolBudgets (const SGpuResidencyDesc& Desc) noexcept
{
	// The total gives up the DirectStorage staging first; the textures' share is rounded to whole KiB as M8's pool rounded it
	// (GpuTexturePool.cpp's GetBudgetBytes: 0.7f of 1920 MB is 1344 MB exactly); geometry takes the rest, so nothing is
	// counted twice or lost to rounding.
	const uint64 totalMB = Desc.DeterministicGpuBudgetMB > Desc.IoStagingMB ? Desc.DeterministicGpuBudgetMB - Desc.IoStagingMB : 0u;
	const uint64 totalBytes = totalMB * 1024u * 1024u;
	const double kib = static_cast<double>(totalMB) * 1024.0 * static_cast<double>(Desc.GpuTextureShare);
	const uint64 textures = static_cast<uint64>(std::llround(std::max(kib, 0.0))) * 1024u;
	SGpuPoolBudgets budgets;
	budgets.Textures = std::min(textures, totalBytes);
	budgets.Geometry = totalBytes - budgets.Textures;
	return budgets;
}


// ---------------- CStreamableManager ----------------

CStreamableHandle CStreamableManager::Request (std::span<const SAssetId64> Ids, ELoadPriority Priority, std::source_location Where)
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
	return Impl->MakeRequest(entries, Priority, Where.file_name(), Where.line());
}

HAsset CStreamableManager::LoadNowSlot (SAssetId64 Id, std::source_location Where)
{
	SImpl& impl = *Impl;
	frt_assert(impl.IsMainThread());
	if (!Id.IsValid())
	{
		return {};
	}
	++impl.Totals.LoadNowTotal;
	impl.AccountSyncLoad(Where);
	CStreamableHandle handle = Request(std::span<const SAssetId64>(&Id, 1u), ELoadPriority::High, Where);
	(void)handle.WaitUntilComplete();
	// The handle goes: the slot stays loaded until the next full Pump's step 1 (then Cached), unless the caller takes a ref.
	return handle.GetSlot(0u);
}

bool CStreamableManager::PumpUntil (TFunctionRef<bool ()> Done, double TimeoutSeconds, EPumpScope Scope)
{
	return Impl->PumpUntil(Done, TimeoutSeconds, Scope);
}

bool CStreamableManager::IsIdle () const
{
	return Impl->IsIdle();
}

std::span<const SStreamableChange> CStreamableManager::GetChanges () const
{
	return Impl->Published;
}

SLoadingPhaseScope CStreamableManager::BeginLoadingPhase (FStringView Name, std::source_location /*Where*/)
{
	SImpl& impl = *Impl;
	frt_assert(impl.IsMainThread());
	SLoadingPhase phase;
	phase.Id = impl.NextPhaseId++;
	phase.Name = Name;
	impl.Phases.push_back(std::move(phase));
	SLoadingPhaseScope scope;
	scope.Manager = this;
	scope.Phase = impl.Phases.back().Id;
	return scope;
}

bool CStreamableManager::IsInLoadingPhase () const
{
	return !Impl->Phases.empty();
}

bool CStreamableManager::IsDeterministic () const
{
	return Impl->bDeterministic;
}

SStreamingStats CStreamableManager::GetStats () const
{
	const SImpl& impl = *Impl;
	SStreamingStats stats = impl.Totals;
	impl.Table.ForEachLive([&] (HAsset Slot)
	{
		const uint32 state = static_cast<uint32>(impl.Table.GetState(Slot));
		if (state < AssetStateCapacity)
		{
			++stats.SlotsPerState[state];
		}
	});
	stats.Requests = impl.OpenRequests;
	const SIoDispatcherStats io = impl.Dispatcher.GetStats();
	stats.ReadsInFlight = io.GroupsInFlight;
	stats.BytesInFlight = io.BytesInFlight;
	stats.DecodesQueued = impl.Link->DecodesInFlight.load(std::memory_order_relaxed);
	for (const uint32 index : impl.ActiveLoads)
	{
		const EAssetState state = impl.Table.GetState(impl.Table.GetHandle(index));
		stats.FinalizePending += state == EAssetState::WaitingDeps || state == EAssetState::Finalizing ? 1u : 0u;
	}
	stats.SoftCacheCount = static_cast<uint32>(impl.CachedSlots.size());
	stats.CpuDataResidentBytes = impl.CpuPool->GetResidentBytes();
	stats.CpuDataBudgetBytes = impl.CpuPool->GetBudgetBytes();
	stats.SoftCacheBytes = impl.CpuPool->GetSoftCacheBytes();
	stats.AdmissionWaiting = impl.CountHeldRequests();
	stats.EvictionsTotal = impl.CpuPool->GetEvictionsTotal();
	return stats;
}

const ICatalog& CStreamableManager::GetCatalog () const
{
	return Impl->Catalog;
}

const SStreamableDesc& CStreamableManager::GetDesc () const
{
	return Impl->Desc;
}

bool CStreamableManager::IsInitialScanComplete () const
{
	return Impl->Catalog.IsInitialScanComplete();
}

void CStreamableManager::ExplainResidency (SAssetId64 Id, FString& Out) const
{
	// Which handles, sets and owners hold the slot, and since which frame (§8.11, decision 29).
	const SImpl& impl = *Impl;
	const HAsset slot = impl.Table.Find(Id);
	if (!impl.Table.IsLive(slot))
	{
		Out += FString::Format("{}: no slot\n", impl.DebugNameOf(Id));
		return;
	}
	const SSlotRequester requester = impl.Table.GetFirstRequester(slot);
	const SSlotLoad* load = impl.LoadOf(slot);
	Out += FString::Format("{}: {}, public {}, private {}, pins {}, ContentVersion {}, {} CpuData byte(s), first requested at {}:{}\n",
		impl.DebugNameOf(Id), StateName(impl.Table.GetState(slot)), impl.Table.GetCount(slot, ESlotCount::Public),
		impl.Table.GetCount(slot, ESlotCount::Private), impl.Table.GetCount(slot, ESlotCount::InFlight), impl.Table.GetContentVersion(slot),
		impl.CpuPool->GetCharge(slot), requester.File, requester.Line);
	if (load != nullptr && (impl.Table.GetState(slot) == EAssetState::Ready || impl.Table.GetState(slot) == EAssetState::Cached))
	{
		Out += FString::Format("  resident since frame {}, last used in frame {}\n", load->PublishFrame, impl.Table.GetLastUsedFrame(slot));
	}
	if (load != nullptr && load->Shadow.IsValid())
	{
		Out += FString::Format("  reloading (its asset changed): {}\n", StateName(impl.Table.GetState(load->Shadow)));
	}
	for (const uint32 set : impl.Table.GetSets(slot))
	{
		Out += FString::Format("  set {}: holds it\n", detail::GetLoadSetName(set));
	}
	for (uint32 index = 0u; index < impl.RequestHighWater; ++index)
	{
		const SRequest* request = impl.GetRequest(index);
		if (request == nullptr || request->Generation.load(std::memory_order_relaxed) == 0u)
		{
			continue;
		}
		const bool bHolds = std::any_of(request->Entries.begin(), request->Entries.end(), [&] (const SRequestEntry& Entry) { return Entry.bRefHeld && Entry.Slot == slot; });
		const bool bPins = request->bPinsHeld && std::find(request->Pins.begin(), request->Pins.end(), slot) != request->Pins.end();
		if (bHolds || bPins)
		{
			const FString set = request->SetTag != 0u ? detail::GetLoadSetName(request->SetTag) : FString();
			Out += FString::Format("  request {} ({}{}), issued in frame {}{}{}{}\n", request->Sequence, request->DebugName,
				set.IsEmpty() ? FString() : FString::Format(", set {}", set), request->IssueFrame, bHolds ? ": holds it" : "", bPins ? ": pins it" : "",
				request->bAdmissionHeld ? " (held by admission control)" : "");
		}
	}
	for (uint32 index = 0u; index < impl.Loads.size(); ++index)
	{
		const SSlotLoad& owner = impl.Loads[index];
		const HAsset ownerSlot = impl.Table.GetHandle(index);
		if (owner.Generation != 0u && owner.Generation == ownerSlot.Generation && owner.bPrivateRefsHeld
			&& std::find(owner.Deps.begin(), owner.Deps.end(), slot) != owner.Deps.end())
		{
			Out += FString::Format("  owner {} ({}{}): a hard reference\n", impl.DebugNameOf(impl.Table.GetId64(ownerSlot)),
				owner.ShadowOf.IsValid() ? FString("its reload") : FString(StateName(impl.Table.GetState(ownerSlot))),
				owner.PublishFrame != 0u ? FString::Format(" since frame {}", owner.PublishFrame) : FString());
		}
	}
}

void CStreamableManager::DumpLoaded (FString& Out) const
{
	const SImpl& impl = *Impl;
	Out += FString::Format("[assets] {} slot(s), {} open request(s), {} load(s) in flight, CpuData {} of {} byte(s), soft cache {} slot(s) of {} "
		"byte(s), {} request(s) held by admission\n", impl.Table.GetLiveCount(), impl.OpenRequests, impl.ActiveLoads.size(),
		impl.CpuPool->GetResidentBytes(), impl.CpuPool->GetBudgetBytes(), impl.CachedSlots.size(), impl.CpuPool->GetSoftCacheBytes(),
		impl.CountHeldRequests());
	impl.Table.ForEachLive([&] (HAsset Slot)
	{
		const SSlotRequester requester = impl.Table.GetFirstRequester(Slot);
		const EAssetTypeIndex assetType = impl.Table.GetAssetType(Slot);
		const SSlotLoad* load = impl.LoadOf(Slot);
		FString sets;
		for (const uint32 set : impl.Table.GetSets(Slot))
		{
			sets += sets.IsEmpty() ? FString(" sets ") : FString(",");
			sets += detail::GetLoadSetName(set);
		}
		Out += FString::Format("  {} [{}] {}{} public {} private {} pins {} cv {} bytes {} used {}{}{}{}\n", impl.DebugNameOf(impl.Table.GetId64(Slot)),
			impl.Types.IsValid(assetType) ? FString(impl.Types.Get(assetType).Name) : FString("?"), StateName(impl.Table.GetState(Slot)),
			load != nullptr && load->ShadowOf.IsValid() ? FString(" (a reload)") : FString(), impl.Table.GetCount(Slot, ESlotCount::Public),
			impl.Table.GetCount(Slot, ESlotCount::Private), impl.Table.GetCount(Slot, ESlotCount::InFlight), impl.Table.GetContentVersion(Slot),
			impl.CpuPool->GetCharge(Slot), impl.Table.GetLastUsedFrame(Slot), sets,
			requester.IsSet() ? FString::Format(" from {}:{}", requester.File, requester.Line) : FString(),
			impl.Table.GetErrorText(Slot).IsEmpty() ? FString() : FString::Format(" ({})", impl.Table.GetErrorText(Slot)));
	});
}


// ---------------- CEngineAccess ----------------

void CStreamableManager::CEngineAccess::Pump (const SPumpParams& Params)
{
	Manager.Impl->Pump(Params);
}

void CStreamableManager::CEngineAccess::SetDeterministic (bool bEnabled, uint32 LatencyFrames)
{
	Manager.Impl->bDeterministic = bEnabled;
	Manager.Impl->LatencyFrames = bEnabled ? LatencyFrames : 0u;
}

void CStreamableManager::CEngineAccess::SetSyncLoadPolicy (ESyncLoadPolicy Policy)
{
	Manager.Impl->SyncPolicy = Policy;
}

void CStreamableManager::CEngineAccess::TickGpu (graphics::CRenderContext& Context)
{
	SImpl& impl = *Manager.Impl;
	const SResidencyContext residency { impl.CurrentFrame, impl.bDeterministic, impl.Desc.SoftCacheMinFrames };
	for (IResidencyPool* pool : impl.Pools)
	{
		++impl.NoWaitDepth;
		pool->TickGpu(residency, Context);
		--impl.NoWaitDepth;
	}
}

void CStreamableManager::CEngineAccess::RegisterPool (IResidencyPool& Pool)
{
	std::vector<IResidencyPool*>& pools = Manager.Impl->Pools;
	if (std::find(pools.begin(), pools.end(), &Pool) == pools.end())
	{
		pools.push_back(&Pool);
	}
}

void CStreamableManager::CEngineAccess::UnregisterPool (IResidencyPool& Pool)
{
	std::vector<IResidencyPool*>& pools = Manager.Impl->Pools;
	pools.erase(std::remove(pools.begin(), pools.end(), &Pool), pools.end());
}

#if FRT_WITH_DEV_TOOLS
uint64 CStreamableManager::CEngineAccess::TrimPool (IResidencyPool& Pool, uint64 Bytes, ETrimReason Reason)
{
	SImpl& impl = *Manager.Impl;
	frt_assert(impl.IsMainThread());
	frt_assert(impl.NoWaitDepth == 0u);
	// M9b decision 5's one pressure sequence: the pool's own copies first (a GPU pool's Trim; CpuData's Trim is the walk
	// below already, which then finds nothing more), then the manager's walk over its Cached slots for the rest.
	const uint64 own = Pool.Trim(Bytes, Reason);
	const uint64 rest = Bytes > own ? Bytes - own : 0u;
	return own + impl.EvictCachedOf(Pool, [rest] (uint64 Freed) { return Freed < rest; }, Reason);
}
#endif

void CStreamableManager::CEngineAccess::AttachGpuDevice (void* NativeDevice)
{
	Manager.Impl->Dispatcher.GetBackend().AttachGpuDevice(NativeDevice);
}

CIoDispatcher& CStreamableManager::CEngineAccess::GetIoDispatcher () const
{
	return Manager.Impl->Dispatcher;
}

void CStreamableManager::CEngineAccess::OnModuleLoaded ()
{
	// §6.7's resume (decision 24; done already when the module release listener heard the load), then the dirty
	// documents' transient builds (decision 25).
	Manager.Impl->ResumeAfterBarrier(true);
	if (Manager.Impl->DirtyDocumentsHook)
	{
		Manager.Impl->DirtyDocumentsHook();
	}
}

void CStreamableManager::CEngineAccess::SetDirtyDocumentsHook (TUniqueFunction<void ()> Hook)
{
	Manager.Impl->DirtyDocumentsHook = std::move(Hook);
}

namespace
{
/**
 * M9b decision 19's held test: a transient is held while it has a public or an in-flight ref, or a private ref from a held
 * transient that imports it (TransientHolders, whose private refs are its Deps' while bPrivateRefsHeld: a payload's handles
 * are weak, so these are the only refs one transient holds on another). One whose every count is zero, or whose holders are
 * all doomed, is doomed itself: the next Pump's step 1 frees it, so nothing may share it. The walk goes up through the
 * holders without recursion and expands each transient once (one two paths reach), so it ends for a chain of any length:
 * imports register before their holders. A holder freed since is a stale handle LoadOf answers null for. FromMesh needs one
 * level (a mesh or a default material, held by its model), which allocates nothing.
 */
[[nodiscard]] bool IsHeldTransient (const CStreamableManager::SImpl& Impl, HAsset Slot)
{
	const CSlotTable& table = Impl.Table;
	const auto refHeld = [&table] (HAsset Of)
	{
		return table.GetCount(Of, ESlotCount::Public) != 0u || table.GetCount(Of, ESlotCount::InFlight) != 0u;
	};
	// The holders of From whose private refs are held, each either held by a ref of its own (true) or, when it has private
	// refs of its own, appended to Pending for the next level.
	const auto holdersOf = [&Impl, &table, &refHeld] (const SSlotLoad& From, std::vector<HAsset>& Pending)
	{
		for (const HAsset holder : From.TransientHolders)
		{
			const SSlotLoad* const holding = Impl.LoadOf(holder);
			if (holding == nullptr || !holding->bPrivateRefsHeld)
			{
				continue;
			}
			if (refHeld(holder))
			{
				return true;
			}
			if (table.GetCount(holder, ESlotCount::Private) != 0u)
			{
				Pending.push_back(holder);
			}
		}
		return false;
	};
	if (!table.IsLive(Slot))
	{
		return false;
	}
	if (refHeld(Slot))
	{
		return true;
	}
	const SSlotLoad* const load = Impl.LoadOf(Slot);
	if (load == nullptr || table.GetCount(Slot, ESlotCount::Private) == 0u)
	{
		return false;
	}
	std::vector<HAsset> pending;
	if (holdersOf(*load, pending))
	{
		return true;
	}
	if (pending.empty())
	{
		return false;
	}
	std::unordered_set<uint32> expanded;
	while (!pending.empty())
	{
		const HAsset holder = pending.back();
		pending.pop_back();
		if (!expanded.insert(holder.Index).second)
		{
			continue;
		}
		if (const SSlotLoad* const holding = Impl.LoadOf(holder); holding != nullptr && holdersOf(*holding, pending))
		{
			return true;
		}
	}
	return false;
}

// How a transient's kept registration compares with a new one (M9b decision 19).
enum class ERegistrationMatch : uint8
{
	Identical,        // the same chunk bytes and the same imports, by authored id and slot, in order: the slot may be shared
	OtherImportSlots, // the same bytes and import ids, but an import is another slot of the same identity (itself registered
	                  // apart): no collision, but not the same registration either
	Different,        // other bytes, another chunk or import count, or another import id: an identity collision
};

/**
 * How Kept, a transient's kept registration, compares with a new registration of Chunks and Imports (M9b decision 19): the
 * chunk count and each chunk's bytes (a memcmp of bytes already resident), then the imports - the live ones, the ones a
 * registration keeps - by authored id and slot, in order.
 */
[[nodiscard]] ERegistrationMatch CompareRegistration (const CStreamableManager::SImpl& Impl, const SSlotLoad& Kept,
	std::span<const SAssetHeapBlock> Chunks, std::span<const STransientImport> Imports)
{
	if (Kept.TransientChunks.size() != Chunks.size())
	{
		return ERegistrationMatch::Different;
	}
	for (size_t i = 0u; i < Chunks.size(); ++i)
	{
		const SAssetHeapBlock& kept = Kept.TransientChunks[i].Block;
		const uint64 size = Chunks[i].GetSize();
		if (kept.GetSize() != size)
		{
			return ERegistrationMatch::Different;
		}
		if (size != 0u && kept.GetData() != Chunks[i].GetData() && std::memcmp(kept.GetData(), Chunks[i].GetData(), static_cast<size_t>(size)) != 0)
		{
			return ERegistrationMatch::Different;
		}
	}
	ERegistrationMatch match = ERegistrationMatch::Identical;
	size_t matched = 0u;
	for (const STransientImport& import : Imports)
	{
		if (!Impl.Table.IsLive(import.Slot))
		{
			continue;
		}
		if (matched == Kept.TransientImports.size() || !(Kept.TransientImports[matched].Authored == import.Authored))
		{
			return ERegistrationMatch::Different;
		}
		if (Kept.TransientImports[matched].Slot != import.Slot)
		{
			match = ERegistrationMatch::OtherImportSlots;
		}
		++matched;
	}
	return matched == Kept.TransientImports.size() ? match : ERegistrationMatch::Different;
}
}

CStreamableHandle CStreamableManager::CEngineAccess::RegisterTransient (const SDerivedIdentity& Identity, EAssetTypeIndex AssetType,
	reflect::TypeId Type, std::span<const SAssetHeapBlock> Chunks, std::span<const STransientImport> Imports, ETransientPublish Publish,
	ELoadPriority Priority)
{
	SImpl& impl = *Manager.Impl;
	frt_assert(impl.IsMainThread());
	// §8.11's nested rule (M9a decision 34): a Now registration runs Decode and Finalize, which inside Finalize, Unload, a pool
	// tick or a registry callback would nest one Finalize in another.
	[[maybe_unused]] const bool bNowAllowedHere = Publish != ETransientPublish::Now || impl.NoWaitDepth == 0u;
	frt_assert(bNowAllowedHere);
#if FRT_WITH_DEV_TOOLS
	// M9b decision 25: no registration inside an SNoTransientScope (render extraction's): the innermost scope is named on
	// stderr before the assert fires.
	if (GNoTransientScopes != 0u)
	{
		const FString message = FString::Format("RegisterTransient of {} inside SNoTransientScope \"{}\": no transient may be registered there "
			"(M9b decision 25)\n", Identity.Generator, GNoTransientScopeWhere);
		std::fputs(message.CStr(), stderr);
		std::fflush(stderr);
	}
	[[maybe_unused]] const bool bOutsideEveryNoTransientScope = GNoTransientScopes == 0u;
	frt_assert(bOutsideEveryNoTransientScope);
#endif
	// §8.14: a derived UUIDv8 identity, an ordinary slot no id lookup finds (transients stay out of the slot table's id map; only
	// the transient index below finds one), decoded and finalized like a read load, without I/O; the handle holds it.
	const SGuid guid = MakeDerivedGuid(SGuid {}, Identity.Generator, FString::Format("{:016x}", Identity.ParamsHash));
	const SAssetId64 id = MakeAssetId64(SAssetId { guid, 0u });
	const IAssetType* type = impl.GetRuntime(AssetType);
	// A request pins its hard closure, as a request's walk pins a read asset's (§8.7), so a wait on it finalizes what it waits
	// for too (a wait round finalizes only its requests' pins, §8.4). With bWalk (a Pump transient's registration), an import
	// that an id lookup finds is walked as a root of that request, keyed before the transient: the closure it has now is
	// pinned however it got there - a reserved (admission-held) import starts, a Cached one revives, each with its
	// dependencies - so no later walk of its own request adds what this one lacks. An import no id lookup finds (another
	// transient: its imports are fixed) is pinned with its imports the same way. Without (a Now transient's request, which
	// completes before this returns; a Pump registration that shares a slot still loading, M9b decision 19) the closure is
	// pinned as it stands: nothing starts or restarts and no issue order moves, each import's state left for its type to judge.
	// Returns the walks made (the transient's key follows them).
	const auto pinClosure = [&impl] (SRequest& Request, const std::vector<HAsset>& Deps, bool bWalk) -> uint32
	{
		std::vector<HAsset> toPin(Deps.rbegin(), Deps.rend());
		std::vector<HAsset> pinned;
		std::vector<HAsset> started;
		uint32 walked = 0u;
		while (!toPin.empty())
		{
			const HAsset dep = toPin.back();
			toPin.pop_back();
			if (!impl.Table.IsLive(dep) || std::find(pinned.begin(), pinned.end(), dep) != pinned.end())
			{
				continue;
			}
			pinned.push_back(dep);
			const SAssetId64 depId = impl.Table.GetId64(dep);
			if (bWalk && !impl.bGated && impl.Table.Find(depId) == dep)
			{
				(void)impl.WalkClosure(Request, walked++, depId, started);
				continue;
			}
			impl.Table.AddRef(dep, ESlotCount::InFlight);
			Request.Pins.push_back(dep);
			if (const SSlotLoad* depLoad = impl.LoadOf(dep))
			{
				toPin.insert(toPin.end(), depLoad->Deps.rbegin(), depLoad->Deps.rend());
			}
		}
		if (!started.empty())
		{
			(void)impl.AdvanceLoads(started);
		}
		return walked;
	};

	// M9b decision 19: an identical registration that is still held shares its slot - every registration, of every type, in
	// either form. Its identity is looked up in the one transient index; the slot it names must be a live transient of the same
	// asset type and reflected type, held (IsHeldTransient), and registered from the same chunk bytes and imports
	// (CompareRegistration). A Now registration shares only a settled slot (Ready or Failed), since its caller expects the
	// handle complete on return; a Pump one also shares a slot that still loads, and both handles turn Ready together. Sharing
	// registers, decodes, finalizes and starts nothing (a slot still loading is pinned with its closure as it stands): the
	// caller's chunks go back to the heap with its blocks. Anything else gets a
	// slot of its own: when the indexed slot is gone or no longer held (doomed: the next Pump frees it), the new slot takes the
	// identity over in the index, so a world dropped and built again registers every transient anew, Pump or no Pump between;
	// when it differs from a held one (a 64-bit collision, equal streams with other sections: one collision line; an import
	// that is another slot of its identity: none) or still loads under a Now registration (none), the new slot registers
	// apart, outside the index, as every registration did in M9a.
	bool bIndexed = true;
	if (const auto found = impl.TransientByIdentity.find(id.Value); found != impl.TransientByIdentity.end())
	{
		const HAsset candidate = found->second;
		SSlotLoad* const kept = impl.LoadOf(candidate);
		if (kept != nullptr && kept->bTransient && IsHeldTransient(impl, candidate))
		{
			const EAssetState state = impl.Table.GetState(candidate);
			const ERegistrationMatch match = impl.Table.GetAssetType(candidate) == AssetType && impl.Table.GetType(candidate) == Type
				? CompareRegistration(impl, *kept, Chunks, Imports) : ERegistrationMatch::Different;
			const bool bSettled = state == EAssetState::Ready || state == EAssetState::Failed;
			if (match == ERegistrationMatch::Identical && (bSettled || (Publish == ETransientPublish::Pump && IsLoadingState(state))))
			{
				CStreamableHandle shared = impl.MakeRequest({}, Priority, "RegisterTransient", 0u);
				SRequest* const request = impl.FindRequest(shared);
				if (request == nullptr)
				{
					return {};
				}
				SRequestEntry entry;
				entry.Id = id;
				entry.Slot = candidate;
				entry.bResolved = true;
				entry.bRefHeld = true;   // the public ref below
				request->Entries.push_back(std::move(entry));
				request->Flags.store(0u, std::memory_order_release);
				impl.Table.AddRef(candidate, ESlotCount::Public);
				if (!bSettled)
				{
					// Still loading (Pump): this request pins the slot and its closure, so a wait on either handle finalizes it. Pinned
					// as they stand, never walked: the slot's own registration walked its imports, and a walk now could restart one (a
					// Failed import whose build may run again) under this later request's key, after the slot's own, which deterministic
					// finalization would wait for behind the slot for ever. Only the priorities rise.
					const std::vector<HAsset> deps = kept->Deps;
					(void)pinClosure(*request, deps, false);
					impl.Table.AddRef(candidate, ESlotCount::InFlight);
					request->Pins.push_back(candidate);
					request->bPinsHeld = true;
					for (const HAsset pin : request->Pins)
					{
						impl.RaiseSlotPriority(pin, Priority);
					}
				}
				(void)impl.UpdateRequests();   // a settled slot's handle is complete on return
				return shared;
			}
			bIndexed = false;
#if FRT_WITH_DEV_TOOLS
			if (match == ERegistrationMatch::Different && !kept->bTransientCollisionLogged)
			{
				// A log line, not a code (decision 35): once per indexed slot. A registration that differs only by an import's slot
				// (its import itself registered apart: a model over such a mesh) is no collision of its own.
				kept->bTransientCollisionLogged = true;
				log::Info(log::Assets, "transient identity collision: {} {:016x}: registered apart", Identity.Generator, id.Value);
			}
#endif
		}
	}

	SSlotInit init;
	init.Id64 = id;
	init.Id = SAssetId { guid, 0u };
	init.AssetType = AssetType;
	init.Type = Type;
	init.Payload = type != nullptr ? type->GetPlaceholder(EPlaceholder::Loading, Type, reflect::InvalidTypeId) : nullptr;
	init.DebugName = Identity.Generator;
	init.bMapId = false;
	const std::vector<reflect::TypeId> closure = SImpl::ComputeCodeTypeClosure(Type, reflect::InvalidTypeId);
	init.CodeTypeClosure = closure;
	const HAsset slot = impl.Table.CreateSlot(init);
	if (!slot.IsValid())
	{
		return {};
	}
	SSlotLoad& load = impl.NewLoadRecord(slot, type, reflect::InvalidTypeId);
	load.bDepsKnown = true;
	load.bTransient = true;
	// Its imports are its hard dependencies by slot (M9a decision 34): held with private refs from now until it unloads (or
	// fails), so they outlive the caller's own handles; a slot that is not live names nothing. An imported transient lists it
	// among its holders until it is freed (decision 19's held test).
	for (const STransientImport& import : Imports)
	{
		if (impl.Table.IsLive(import.Slot))
		{
			load.Deps.push_back(import.Slot);
			load.DepIds.push_back(impl.Table.GetId64(import.Slot));
			load.TransientImports.push_back(import);
			if (SSlotLoad* const imported = impl.LoadOf(import.Slot); imported != nullptr && imported->bTransient)
			{
				imported->TransientHolders.push_back(slot);
			}
		}
	}
	impl.TakeDepRefs(load);
	CStreamableHandle handle = impl.MakeRequest({}, Priority, "RegisterTransient", 0u);
	SRequest* request = impl.FindRequest(handle);
	if (request == nullptr)
	{
		impl.FreeSlotNow(slot);
		return {};
	}
	if (bIndexed)
	{
		impl.TransientByIdentity.insert_or_assign(impl.Table.GetId64(slot).Value, slot);   // a new identity, or a take-over
	}
	SRequestEntry entry;
	entry.Id = id;
	entry.Slot = slot;
	entry.bResolved = true;
	entry.bRefHeld = true;   // the public ref below
	request->Entries.push_back(std::move(entry));
	request->Flags.store(0u, std::memory_order_release);
	impl.Table.AddRef(slot, ESlotCount::Public);
	const uint32 walked = pinClosure(*request, load.Deps, Publish == ETransientPublish::Pump);
	impl.Table.AddRef(slot, ESlotCount::InFlight);
	request->Pins.push_back(slot);
	request->bPinsHeld = true;
	SSlotLoad& self = impl.Loads[slot.Index];
	self.OrderKey = SIssueOrder { request->Sequence, static_cast<uint64>(walked) << 32u };   // after the walks' keys
	self.IssueFrame = request->IssueFrame;
	impl.StartLoad(slot, Priority);   // no runtime type: a pending LOAD001, failed at the next finalize pass (Now: below)
	std::vector<pipeline::SReadChunk> chunks;
	for (const SAssetHeapBlock& block : Chunks)
	{
		const uint32 size = static_cast<uint32>(block.GetSize());
		chunks.push_back(pipeline::SReadChunk { block, size, size, EChunkCodec::None, hash::SContentHash {}, true });
	}
	// Decision 19's kept registration (refcounted blocks), for the slot's life: what an identical registration is compared
	// with, and what a restart decodes again.
	self.TransientChunks = chunks;
	if (type != nullptr && (Publish == ETransientPublish::Pump || impl.bGated))
	{
		// A Now registration during a module barrier (none is expected: nothing may decode then) publishes once it is over.
		frt_assert(Publish == ETransientPublish::Pump);
		impl.SubmitDecode(slot, self, std::move(chunks));
		return handle;
	}
	if (Publish == ETransientPublish::Now && !impl.bGated)
	{
		impl.PublishTransientNow(slot);
	}
	return handle;
}

uint32 CStreamableManager::CEngineAccess::ReportLeaks (FString& Out) const
{
	const SImpl& impl = *Manager.Impl;
	uint32 leaked = 0u;
	impl.Table.ForEachLive([&] (HAsset Slot)
	{
		const uint32 refs = impl.Table.GetCount(Slot, ESlotCount::Public);
		if (refs == 0u)
		{
			return;
		}
		leaked += refs;
		const SSlotRequester requester = impl.Table.GetFirstRequester(Slot);
		FString sets;
		for (const uint32 set : impl.Table.GetSets(Slot))
		{
			sets += sets.IsEmpty() ? FString(", held by set ") : FString(", ");
			sets += detail::GetLoadSetName(set);
		}
		Out += FString::Format("[assets] leaked {} public ref(s) of {} (first requested at {}:{}{})\n", refs, impl.DebugNameOf(impl.Table.GetId64(Slot)),
			requester.File, requester.Line, sets);
	});
	return leaked;
}

uint32 CStreamableManager::CEngineAccess::UnloadAll ()
{
	SImpl& impl = *Manager.Impl;
	frt_assert(impl.IsMainThread());
	// Reloads in flight go first (their new payloads unloaded), then every load stops (reads cancelled, decode tasks
	// dropped), then every slot unloads, dependents before their hard dependencies: a slot goes once no other remaining
	// slot lists it as a dependency.
	for (uint32 index = 0u; index < impl.Loads.size(); ++index)
	{
		const HAsset slot = impl.Table.GetHandle(index);
		if (const SSlotLoad* load = impl.LoadOf(slot); load != nullptr && load->ShadowOf.IsValid())
		{
			impl.FreeShadow(slot);
		}
	}
	impl.PendingSwaps.clear();
	impl.ReloadQueue.clear();
	for (const uint32 index : std::vector<uint32>(impl.ActiveLoads))
	{
		const HAsset slot = impl.Table.GetHandle(index);
		if (SSlotLoad* load = impl.LoadOf(slot))
		{
			impl.AbortLoad(slot, *load);
			if (impl.Table.GetState(slot) != EAssetState::Ready && impl.Table.GetState(slot) != EAssetState::Cached)
			{
				impl.Table.SetState(slot, EAssetState::Registered);
			}
		}
	}
	impl.DiscardDecodeDone();
	std::vector<HAsset> slots;
	impl.Table.ForEachLive([&] (HAsset Slot)
	{
		if (impl.LoadOf(Slot) != nullptr)
		{
			slots.push_back(Slot);
		}
	});
	std::unordered_map<uint32, uint32> dependents;
	for (const HAsset slot : slots)
	{
		for (const HAsset dep : impl.LoadOf(slot)->Deps)
		{
			if (impl.Table.IsLive(dep))
			{
				++dependents[dep.Index];   // a dependency gone while its owner was Cached counts for nobody
			}
		}
	}
	uint32 unloaded = 0u;
	std::vector<bool> done(slots.size(), false);
	for (bool bAgain = true; bAgain;)
	{
		bAgain = false;
		for (size_t i = 0u; i < slots.size(); ++i)
		{
			if (done[i] || dependents[slots[i].Index] != 0u)
			{
				continue;
			}
			done[i] = true;
			bAgain = true;
			const HAsset slot = slots[i];
			SSlotLoad* load = impl.LoadOf(slot);
			for (const HAsset dep : load->Deps)
			{
				if (impl.Table.IsLive(dep))
				{
					--dependents[dep.Index];
				}
			}
			const EAssetState state = impl.Table.GetState(slot);
			impl.DropDepRefs(*load);
			impl.ChargeSlot(slot, *load, 0u);
			if ((state == EAssetState::Ready || state == EAssetState::Cached) && load->Type != nullptr)
			{
				SUnloadContext context { slot, impl.Table.GetId64(slot), impl.Table.GetAssetType(slot), impl.Table.GetType(slot), false, true,
					impl.OwnerOf(slot), false };
				++impl.NoWaitDepth;
				load->Type->Unload(const_cast<void*>(impl.Table.GetPayload(slot)), context);
				--impl.NoWaitDepth;
				impl.Table.SetPayload(slot, load->Type->GetPlaceholder(EPlaceholder::Loading, impl.Table.GetType(slot), load->RowType));
				impl.Table.SetState(slot, EAssetState::Registered);
				++unloaded;
			}
			if (load->CachedPos != ~0u)
			{
				const uint32 last = impl.CachedSlots.back();
				impl.CachedSlots[load->CachedPos] = last;
				impl.Loads[last].CachedPos = load->CachedPos;
				impl.CachedSlots.pop_back();
				load->CachedPos = ~0u;
			}
		}
		if (!bAgain)
		{
			// A cycle left: unload what remains anyway.
			for (size_t i = 0u; i < slots.size(); ++i)
			{
				if (!done[i])
				{
					dependents[slots[i].Index] = 0u;
					bAgain = true;
				}
			}
		}
	}
	impl.UnknownPaths.clear();
	impl.UnboundSlots.clear();
	// The transient index too (M9b decision 19): the frees below bypass FreeSlotNow's erase, and a transient that a leaked
	// ref keeps holds a placeholder from here on, never a registration to share.
	impl.TransientByIdentity.clear();
	// So does every transient's kept registration (decision 19: FreeSlotNow drops it with the slot, and the frees below bypass
	// FreeSlotNow): the chunk blocks, the imports and the holders, of the slots freed below and of the placeholders a leaked ref
	// keeps alike, which no registration can share any more and nothing loads again.
	for (const HAsset slot : slots)
	{
		if (SSlotLoad* load = impl.LoadOf(slot); load != nullptr && load->bTransient)
		{
			std::vector<pipeline::SReadChunk>().swap(load->TransientChunks);
			std::vector<STransientImport>().swap(load->TransientImports);
			std::vector<HAsset>().swap(load->TransientHolders);
			load->TransientHoldersFreed = 0u;
		}
	}
	// Slots nobody holds go; those a leaked ref still holds keep a placeholder until CSlotTable::ShutDown.
	for (const HAsset slot : slots)
	{
		if (impl.Table.IsLive(slot) && impl.Table.GetCount(slot, ESlotCount::Public) == 0u && impl.Table.GetCount(slot, ESlotCount::Private) == 0u
			&& impl.Table.GetCount(slot, ESlotCount::InFlight) == 0u)
		{
			if (SSlotLoad* load = impl.LoadOf(slot))
			{
				load->Generation = 0u;
			}
			impl.Table.FreeSlot(slot);
		}
	}
	return unloaded;
}
}
