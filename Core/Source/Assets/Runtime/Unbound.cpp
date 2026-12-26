#include "Assets/Runtime/LoadPipeline.h"

#include <algorithm>
#include <iterator>
#include <vector>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Runtime/Transients.h"
#include "BuildConfig.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Reflect/TypeRegistry.h"


// The module-release barrier's runtime side (AssetManager-Design §6.7 as amended; M6 decisions 6, 23, 24; piece G6): the
// streamable manager's listener and the Unbound state. The sentinel itself is the slot table's
// (CSlotTable::GetUnboundSentinel, B6): SlotApi.cpp's GetPayload and IsBound recognise that one address, so nothing here
// defines a second one.
//
// Phases (Platform/ModuleRelease.h runs them across every listener, in order):
//   Gate          new requests queue, nothing is issued, no decode is submitted, nothing finalizes
//   (drain)       the engine's: the worker pool's CancelAllAndDrain (a new epoch)
//   Discard       the dispatcher drained (DrainForBarrier) and its results taken; decode results of the old epoch freed
//                 through their types, the image still mapped; reloads in flight dropped (their slots reload again
//                 after the resume); every load with work in flight remembered: back to Queued under a new LoadEpoch
//   Callbacks     pending OnComplete callbacks whose code lies in the image destroyed; the stage's ModuleAssets set
//                 cleared; Debug: the Global set holds no request made from the image
//   ReleaseImage  every slot whose code-type closure holds a type of the image, or whose asset type is one of the image's
//                 module asset types (M9a decision 8, CAssetTypeRegistry::IsOfImage): its payload unloaded with the old
//                 code (SUnloadContext::bReleasingImage), Payload the Unbound sentinel (a loading or Failed slot's
//                 placeholder too), state Unbound, its counts, handles and ContentVersion kept, Unbound listed; a slot no
//                 load record describes (a cooked one that never loaded, or was freed) only gets the sentinel as its Payload
//   (ReleaseModule) the core release listener's: CAssetTypeRegistry::ReleaseModule rebinds the image's asset-type indices
//                 to the Unbound sentinel type
//   Verify        Debug: no slot of the image's types is bound any more, and every slot of a released asset type shows
//                 the Unbound sentinel
//   AfterUnload   the barrier is over (every load record's Type taken again from the registry: RebindReleasedTypes); the
//                 gate holds until the resume
// The resume (decision 24) runs when the module release listener hears a module load, at CEngineAccess::OnModuleLoaded, or
// - after a barrier no load follows (an exit) - at the next full Pump or wait round. It takes every load record's Type again
// first, so a released asset type that a module registered again loads through the new module's object, and one no module
// registered again keeps its slots Unbound (its type is not bound: AreTypesBound). Then the slots that are held load again:
// an asset with a file from the catalog, a transient from the registration it keeps (Transients.h), its imports first.
namespace frt::assets
{
void CStreamableReleaseListener::OnModuleRelease (
	platform::EModuleReleasePhase Phase,
	const platform::SModuleImage& Image)
{
	switch (Phase)
	{
		case platform::EModuleReleasePhase::Gate: Impl.OnBarrierGate(); break;
		case platform::EModuleReleasePhase::Discard: Impl.OnBarrierDiscard(); break;
		case platform::EModuleReleasePhase::Callbacks: Impl.OnBarrierCallbacks(Image); break;
		case platform::EModuleReleasePhase::ReleaseImage: Impl.OnBarrierReleaseImage(Image); break;
		case platform::EModuleReleasePhase::Verify: Impl.OnBarrierVerify(Image); break;
		case platform::EModuleReleasePhase::AfterUnload: Impl.OnBarrierEnd(); break;
		default: break;
	}
}

void CStreamableReleaseListener::OnModuleLoaded (const platform::SModuleLoadInfo& Info)
{
	Impl.ResumeAfterBarrier(Info.Image.Begin != nullptr || Info.Image.End != nullptr);
}


// ---------------- The phases ----------------

void CStreamableManager::SImpl::OnBarrierGate ()
{
	frt_assert(IsMainThread());
	bGated = true;
	bBarrierRunning = true;
	bResumePending = true;
	RememberedLoads = 0u;
	BarrierTypes.clear();
}

void CStreamableManager::SImpl::OnBarrierDiscard ()
{
	// The engine's drain ran before this phase: no worker runs the image's code. Every read in flight reports now (its
	// group comes back cancelled or done; either way its load reads again), and decode results made before the drain are
	// freed - through their types' Unload, the old code, still mapped until ReleaseModule (DiscardOutput, §6.7 step 3).
	Dispatcher.DrainForBarrier();
	(void)DrainIo();
	DiscardDecodeDone();

	// Reloads in flight go (a shadow's work may have run the image's code); their slots reload again after the resume.
	for (uint32 index = 0u; index < Loads.size(); ++index)
	{
		const HAsset slot = Table.GetHandle(index);
		const SSlotLoad* load = LoadOf(slot);
		if (load == nullptr || !load->ShadowOf.IsValid())
		{
			continue;
		}
		if (SSlotLoad* owner = LoadOf(load->ShadowOf))
		{
			owner->bReloadAfterBarrier = true;
		}
		FreeShadow(slot);
	}

	// The loads remembered: whatever has work in flight or a decoded output goes back to Queued under a new LoadEpoch (a
	// late result is stale), a partial payload unloaded with the old code - still mapped - and its output discarded. A
	// Queued or Building load is remembered as it is; the resume issues them all again.
	for (const uint32 index : std::vector<uint32>(ActiveLoads))
	{
		const HAsset slot = Table.GetHandle(index);
		SSlotLoad* load = LoadOf(slot);
		if (load == nullptr || load->bRevive || load->bPendingFailure)
		{
			continue;
		}
		switch (Table.GetState(slot))
		{
			case EAssetState::Reading:
			case EAssetState::Decoding:
			case EAssetState::WaitingDeps:
			case EAssetState::Finalizing:
			{
				const ELoadPriority priority = load->Priority;
				StopInFlight(slot, *load);
				StartLoad(slot, priority);
				++RememberedLoads;
				break;
			}
			case EAssetState::Queued:
			case EAssetState::Building: ++RememberedLoads; break;
			default: break;
		}
	}
}

void CStreamableManager::SImpl::OnBarrierCallbacks (const platform::SModuleImage& Image)
{
	// §6.7 step 4: a callback whose invoker, manager or target lies in the image cannot even be destroyed once it is
	// unloaded (TUniqueFunction). They leave their requests first and die after the walk, since what one owns goes with it: a
	// handle, whose request ends then with all its callbacks, or an object that registers another callback of the image, for which
	// the walk is made again.
	for (bool bFound = true; bFound;)
	{
		std::vector<TUniqueFunction<void(CStreamableHandle&)>> dying;
		for (uint32 index = 0u; index < RequestHighWater; ++index)
		{
			SRequest* request = GetRequest(index);
			if (request == nullptr || request->Generation.load(std::memory_order_relaxed) == 0u)
			{
				continue;
			}
			auto& callbacks = request->Callbacks;
			const auto first = std::stable_partition(
				callbacks.begin(), callbacks.end(), [&] (const TUniqueFunction<void(CStreamableHandle&)>& Callback)
			{
				return !Callback.RefersToImage(Image);
			});
			dying.insert(dying.end(), std::make_move_iterator(first), std::make_move_iterator(callbacks.end()));
			callbacks.erase(first, callbacks.end());
		}
		bFound = !dying.empty();
	}
	if (Desc.ModuleSet != nullptr)
	{
		Desc.ModuleSet->Clear();   // decision 50: the one ModuleAssets set dies with its module's payloads
	}
#if FRT_BUILD_DEBUG
	if (Desc.GlobalSet != nullptr)
	{
		// The engine's Global set is not game-visible: nothing the image requested may be in it (§10.5).
		detail::ForEachLoadSetRequest(*Desc.GlobalSet, [&] (const CStreamableHandle& Handle)
		{
			const SRequest* request = FindRequest(Handle);
			[[maybe_unused]] const bool bFromImage =
				request != nullptr && Image.Contains(reinterpret_cast<const void*>(request->RequesterAddress));
			frt_assert(!bFromImage);
		});
	}
#endif
}

void CStreamableManager::SImpl::OnBarrierReleaseImage (const platform::SModuleImage& Image)
{
	// §6.7 step 5 (decision 23): every slot whose payload or placeholder is code of the image goes Unbound, payloads
	// destroyed with the old code. Refs, handles and ContentVersion stay; its dependencies are no longer held by it.
	std::vector<HAsset> slots;
	Table.ForEachLive([&] (HAsset Slot)
	{
		if (const SSlotLoad* load = LoadOf(Slot); load != nullptr && !load->ShadowOf.IsValid())
		{
			slots.push_back(Slot);
		}
	});
	uint32 unbound = 0u;
	for (const HAsset slot : slots)
	{
		SSlotLoad* load = LoadOf(slot);
		if (load == nullptr || Table.GetState(slot) == EAssetState::Unbound || !UsesImage(slot, Image))
		{
			continue;
		}
		if (load->bActive)
		{
			AbortLoad(slot, *load);   // a remembered load (restarted at the resume if held), or a revival: Cached again
		}
		const EAssetState state = Table.GetState(slot);
		if ((state == EAssetState::Ready || state == EAssetState::Cached) && load->Type != nullptr)
		{
			SUnloadContext context {
				slot, Table.GetId64(slot), Table.GetAssetType(slot), Table.GetType(slot), true, false, OwnerOf(slot),
				false
			};
			++NoWaitDepth;
			load->Type->Unload(const_cast<void*>(Table.GetPayload(slot)), context);
			--NoWaitDepth;
		}
		if (load->CachedPos != ~0u)
		{
			const uint32 last = CachedSlots.back();
			CachedSlots[load->CachedPos] = last;
			Loads[last].CachedPos = load->CachedPos;
			CachedSlots.pop_back();
			load->CachedPos = ~0u;
		}
		DropDepRefs(*load);
		ChargeSlot(slot, *load, 0u);
		load->bPendingFailure = false;
		load->bUnboundReported = false;
		Table.SetPayload(slot, CSlotTable::GetUnboundSentinel());
		Table.SetState(slot, EAssetState::Unbound);
		UnboundSlots.push_back(slot);
		Pending.push_back(
			SStreamableChange { slot, Table.GetId64(slot), EAssetChange::Unbound, Table.GetContentVersion(slot) });
		++unbound;
	}

	// The slots no load record describes - a cooked mount's that never loaded, a cooked slot freed since (§8.2: its payload
	// column is kept) - still show their type's Loading placeholder, which this release destroys (a default instance, an
	// empty table of the image's rows): the sentinel instead, their state and counts unchanged (nothing holds them). A load
	// that starts after the resume gives them the new image's placeholder (StartLoad).
	std::vector<HAsset> unrecorded;
	Table.ForEachLive([&] (HAsset Slot)
	{
		if (LoadOf(Slot) == nullptr && Table.GetPayload(Slot) != CSlotTable::GetUnboundSentinel())
		{
			unrecorded.push_back(Slot);
		}
	});
	for (const HAsset slot : unrecorded)
	{
		if (UsesImage(slot, Image))
		{
			Table.SetPayload(slot, CSlotTable::GetUnboundSentinel());
		}
	}
	log::Info(log::Assets, "module barrier: {} slot(s) unbound, {} load(s) to issue again", unbound, RememberedLoads);
}

void CStreamableManager::SImpl::OnBarrierVerify (const platform::SModuleImage& /*Image*/) const
{
	// Debug: the types ReleaseImage found are released now (ReleaseModule ran), so it checks what it recorded: no slot of
	// those types is bound, and no pending callback names the image's types' slots. And a module's asset types released
	// (M9a decision 8): every slot of one shows the Unbound sentinel - no payload or placeholder of the module's code left
	// (a slot made since an earlier barrier shows the Unbound sentinel type's, the sentinel too).
	Table.ForEachLive([&] (HAsset Slot)
	{
		const EAssetTypeIndex assetType = Table.GetAssetType(Slot);
		[[maybe_unused]] const bool bReleasedType =
			assetType != EAssetTypeIndex::Invalid && Types.IsValid(assetType) && !Types.IsBound(assetType);
		frt_assert(!bReleasedType || Table.GetPayload(Slot) == CSlotTable::GetUnboundSentinel());
	});
	if (BarrierTypes.empty())
	{
		return;
	}
	Table.ForEachLive([&] (HAsset Slot)
	{
		// A slot no load record describes (a cooked one that never loaded or was freed) only shows the sentinel; the rest
		// are Unbound too.
		const bool bRecorded = LoadOf(Slot) != nullptr;
		for (const reflect::TypeId type : Table.GetCodeTypeClosure(Slot))
		{
			if (std::find(BarrierTypes.begin(), BarrierTypes.end(), type) != BarrierTypes.end())
			{
				[[maybe_unused]] const bool bUnbound = (!bRecorded || Table.GetState(Slot) == EAssetState::Unbound)
					&& Table.GetPayload(Slot) == CSlotTable::GetUnboundSentinel();
				frt_assert(bUnbound);
				return;
			}
		}
	});
}

void CStreamableManager::SImpl::OnBarrierEnd ()
{
	bBarrierRunning = false;   // the gate holds until the resume
	// The drain moved the epoch, and nothing was submitted since (the gate): an output stamped from now on is built after
	// this release, by the code loaded then (DiscardOutput).
	FirstBoundEpoch = Pool.GetEpoch();
	// Every listener's ReleaseModule ran: a released asset type's records name the Unbound sentinel type, not the image.
	RebindReleasedTypes();
}


// ---------------- The resume (decision 24) ----------------

void CStreamableManager::SImpl::ResumeAfterBarrier (bool bModuleLoaded)
{
	frt_assert(IsMainThread());
	if (bBarrierRunning)
	{
		return;
	}
	const bool bWasGated = std::exchange(bResumePending, false);
	bGated = false;
	if (!bWasGated && !bModuleLoaded)
	{
		return;
	}
	bModuleGone = !bModuleLoaded;
	// The module loaded now registered its asset types (M9a decision 8): a released index it registered again loads
	// through its new object; one it did not stays the Unbound sentinel type's, and its slots stay Unbound below.
	RebindReleasedTypes();

	std::vector<HAsset> unbound;
	unbound.swap(UnboundSlots);
	const auto isHeld = [this] (HAsset Slot)
	{
		return Table.GetCount(Slot, ESlotCount::Public) != 0u || Table.GetCount(Slot, ESlotCount::Private) != 0u
			|| Table.GetCount(Slot, ESlotCount::InFlight) != 0u;
	};

	// The held transients that can come back hold their dependencies again, before anything is freed below: ReleaseImage
	// dropped those refs, and an asset only such a transient held would go although the transient still needs it. Holders
	// first - a transient registers after its imports, so in reverse issue order - for a transient held only by another
	// one is held once that one is. Before a module was loaded nobody can say which types come back, so each held one
	// keeps its dependencies until then; one that cannot come back after a load lets them go.
	std::vector<HAsset> transients;
	for (const HAsset slot : unbound)
	{
		if (const SSlotLoad* load = LoadOf(slot);
			load != nullptr && load->bTransient && Table.GetState(slot) == EAssetState::Unbound)
		{
			transients.push_back(slot);
		}
	}
	std::sort(
		transients.begin(), transients.end(),
		[this] (HAsset A, HAsset B) { return Loads[A.Index].OrderKey < Loads[B.Index].OrderKey; });
	for (size_t i = transients.size(); i > 0u; --i)
	{
		const HAsset slot = transients[i - 1u];
		SSlotLoad& load = Loads[slot.Index];
		if (isHeld(slot) && (!bModuleLoaded || CanRebind(slot, load)))
		{
			TakeDepRefs(load);
		}
		else
		{
			DropDepRefs(load);
		}
	}

	// Unbound slots: nothing holds it - freed; its types are bound again and its record unchanged - it loads again in place
	// (a DDC hit when its schema record is unchanged, a rebuild when it changed: the build key holds the type's hashes),
	// publishing Reloaded; otherwise it stays Unbound, with one LOAD001 once a module was loaded without its type. The
	// transients that come back wait until this loop is through (transients keeps those only): what they import loads first.
	transients.clear();
	for (const HAsset slot : unbound)
	{
		SSlotLoad* load = LoadOf(slot);
		if (load == nullptr || Table.GetState(slot) != EAssetState::Unbound)
		{
			continue;
		}
		if (!isHeld(slot))
		{
			FreeSlotNow(slot);
			continue;
		}
		if (!CanRebind(slot, *load))
		{
			// Why it stays Unbound, said once, and only once a module was loaded: its type is gone, it has no loader, or its
			// asset is gone or now another type; a transient's registration no longer fits its type, or an import of it is gone.
			if (bModuleLoaded && !load->bUnboundReported)
			{
				load->bUnboundReported = true;
				const char* const why = !AreTypesBound(slot) ? "its type is gone after the module load"
					: load->Type == nullptr ? "it has no runtime loader"
					: load->bTransient ? WhyTransientCannotRestart(*this, slot, *load)
					: "its asset is gone or now another type after the module load";
				log::Error(
					log::Assets, "{} {}: {}, so it stays Unbound", FormatDiagnosticCode(Load001),
					load->bTransient ? DescribeTransient(*this, slot) : InstigatorChain(slot), why);
			}
			UnboundSlots.push_back(slot);
			continue;
		}
		if (load->bTransient)
		{
			transients.push_back(slot);
			continue;
		}
		if (load->bReserved)
		{
			// A held request's reserved slot: its placeholder back, its load still waits for admission.
			RefreshCodeTypeClosure(slot, *load);
			Table.SetPayload(
				slot, load->Type->GetPlaceholder(EPlaceholder::Loading, Table.GetType(slot), load->RowType));
			Table.SetState(slot, EAssetState::Queued);
			continue;
		}
		load->bRebind = Table.GetContentVersion(slot) != 0u;   // a slot that had published reloads; one still loading publishes
		RestartInPlace(slot, ELoadPriority::Normal);
		if (Table.IsLive(slot) && Table.GetState(slot) == EAssetState::Unbound)
		{
			if (SSlotLoad* again = LoadOf(slot))
			{
				again->bRebind = false;
			}
			UnboundSlots.push_back(slot);
		}
	}

	// The transients that come back, in issue order: a transient's imports that are transients were registered before it.
	std::sort(
		transients.begin(), transients.end(),
		[this] (HAsset A, HAsset B) { return Loads[A.Index].OrderKey < Loads[B.Index].OrderKey; });
	std::vector<HAsset> started;
	for (const HAsset slot : transients)
	{
		RestartTransient(*this, slot, Loads[slot.Index].Priority, true, started);
		started.push_back(slot);
	}
	if (!started.empty())
	{
		(void)AdvanceLoads(started);
	}

	// The reloads the barrier dropped, and the loads and requests it held back.
	for (uint32 index = 0u; index < Loads.size(); ++index)
	{
		const HAsset slot = Table.GetHandle(index);
		SSlotLoad* load = LoadOf(slot);
		if (load != nullptr && load->bReloadAfterBarrier)
		{
			load->bReloadAfterBarrier = false;
			if (load->bChanged)
			{
				QueueReload(slot);
			}
		}
	}
	if (bWasGated)
	{
		(void)ResolvePendingRequests();
		(void)AdvanceLoads();
	}
}


// ---------------- Types of an image ----------------

bool CStreamableManager::SImpl::UsesImage (HAsset Slot, const platform::SModuleImage& Image)
{
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const auto test = [&] (reflect::TypeId Type)
	{
		if (Type == reflect::InvalidTypeId || !registry.IsOfImage(Type, Image))
		{
			return false;
		}
		if (std::find(BarrierTypes.begin(), BarrierTypes.end(), Type) == BarrierTypes.end())
		{
			BarrierTypes.push_back(Type);
		}
		return true;
	};
	for (const reflect::TypeId type : Table.GetCodeTypeClosure(Slot))
	{
		if (test(type))
		{
			return true;
		}
	}
	if (test(Table.GetType(Slot)) || test(Table.GetRowType(Slot)))
	{
		return true;
	}
	// A game module's own asset type (M9a decision 8): its loader - its payloads and placeholders - is the module's code
	// whatever the slot's reflected types are (a Core type, or none).
	const EAssetTypeIndex assetType = Table.GetAssetType(Slot);
	return assetType != EAssetTypeIndex::Invalid && Types.IsOfImage(assetType, Image);
}

bool CStreamableManager::SImpl::AreTypesBound (HAsset Slot) const
{
	// Not the stored closure: a reload's layout may drop a nested type (base -> layout, decision 26) that stays a released
	// stub, while the slot's own type is back under its TypeId and loads again (its closure refreshed then). Its asset
	// type too: a released module asset type that no module registered again loads nothing (M9a decision 8).
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const auto bound = [&] (reflect::TypeId Type) { return Type == reflect::InvalidTypeId || registry.IsBound(Type); };
	const EAssetTypeIndex assetType = Table.GetAssetType(Slot);
	const bool bAssetTypeBound =
		assetType == EAssetTypeIndex::Invalid || !Types.IsValid(assetType) || Types.IsBound(assetType);
	return bAssetTypeBound && bound(Table.GetType(Slot)) && bound(Table.GetRowType(Slot));
}

bool CStreamableManager::SImpl::CanRebind (HAsset Slot, const SSlotLoad& Load) const
{
	// An asset with a file reads what the catalog has for it now; a transient only what it was registered with.
	return Load.Type != nullptr && !bGated && AreTypesBound(Slot)
		&& (Load.bTransient ? WhyTransientCannotRestart(*this, Slot, Load) == nullptr : MatchesCatalog(Slot, Load));
}


// ---------------- Module asset types (M9a decision 8) ----------------

void CStreamableManager::SImpl::RebindReleasedTypes ()
{
	frt_assert(IsMainThread());
	// Each record's loader as the registry has it now. Core's types never move, so only a module type's records change: to
	// the Unbound sentinel type once CAssetTypeRegistry::ReleaseModule released it (no record keeps a pointer into the
	// released image), and to the new module's object once its registration rebound the index (the resume then loads its
	// Unbound slots again through it: re-finalized from the same bytes, or rebuilt, decision 24's path).
	for (uint32 index = 0u; index < Loads.size(); ++index)
	{
		const HAsset slot = Table.GetHandle(index);
		if (SSlotLoad* load = LoadOf(slot))
		{
			load->Type = GetRuntime(Table.GetAssetType(slot));
		}
	}
}
}
