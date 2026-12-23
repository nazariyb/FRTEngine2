#include "Assets/Runtime/Transients.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_set>
#include <utility>

#include "Asserts.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/DataAssetType.h"
#include "BuildConfig.h"
#include "Log/Log.h"
#include "Reflect/TypeRegistry.h"


// The manager's transients (CStreamableManager::CEngineAccess::RegisterTransient, StreamableManager.h; AssetManager-Design
// §8.14): the registration, its identity index, the restart of one a module barrier unbound, and the scope that forbids a
// registration. A Now transient's decode and finalize (SImpl::PublishTransientNow) are StreamableManager.cpp's, with the
// pipeline they run.
namespace frt::assets
{
#if FRT_WITH_DEV_TOOLS
namespace
{
// SNoTransientScope's state (M9b decisions 25, 34): the open scopes and the innermost one's Where. Main thread only, as
// the scopes and RegisterTransient are.
uint32 GNoTransientScopes = 0u;
FStringLiteral GNoTransientScopeWhere;
}
#endif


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


bool IsHeldTransient (const CStreamableManager::SImpl& Impl, HAsset Slot)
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

namespace
{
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


// ---------------- After a module barrier ----------------

const char* WhyTransientCannotRestart (const CStreamableManager::SImpl& Impl, HAsset Slot, const SSlotLoad& Load)
{
	const reflect::STypeInfo* const info = reflect::CTypeRegistry::Get().Get(Impl.Table.GetType(Slot));
	SCookedDataView view;
	if (info != nullptr && !Load.TransientChunks.empty() && ReadCookedDataChunk(Load.TransientChunks[0].Block.GetBytes(), view)
		&& detail::IsCookedTypeIdOf(*info, view.Header.TypeId) && view.Header.SchemaHash != GetCookedHashPrefix(info->Schema.SchemaHashCook))
	{
		return "its type has another schema after the module load";
	}
	for (size_t i = 0u; i < Load.Deps.size(); ++i)
	{
		const HAsset byId = Impl.Table.Find(Load.DepIds[i]);
		const HAsset dep = Impl.Table.IsLive(Load.Deps[i]) ? Load.Deps[i] : byId;
		const SSlotLoad* const import = Impl.LoadOf(dep);
		// An import with a file whose slot is Unbound itself comes back only when the catalog still has it; one no id lookup
		// finds is another transient, which has its own registration.
		const bool bUnboundFile = import != nullptr && dep == byId && Impl.Table.GetState(dep) == EAssetState::Unbound;
		if (bUnboundFile ? !Impl.MatchesCatalog(dep, *import) : !Impl.Table.IsLive(dep) && !Impl.Catalog.Find(Load.DepIds[i]).has_value())
		{
			return "an asset it refers to is gone after the module load";
		}
	}
	return nullptr;
}

void RestartTransient (CStreamableManager::SImpl& Impl, HAsset Slot, ELoadPriority Priority, bool bWalk, std::vector<HAsset>& Started)
{
	CSlotTable& table = Impl.Table;
	SSlotLoad& load = Impl.Loads[Slot.Index];   // a record never moves, so it stays valid while the walks make slots
	frt_assert(load.bTransient && table.GetState(Slot) == EAssetState::Unbound && !Impl.bGated);
	SIssueOrder key = load.OrderKey;
	key.Local = (key.Local & ~0xFFFFFFFFull) + (1ull << 32u);   // the entry after the last one its request, or a restart, used
	SRequest walk;
	if (bWalk)
	{
		walk.Priority = Priority;
		walk.Sequence = key.Request;
		walk.IssueFrame = Impl.CurrentFrame;
		const SSlotRequester requester = table.GetFirstRequester(Slot);
		walk.RequesterFile = requester.File;
		walk.RequesterLine = requester.Line;
		for (size_t i = 0u; i < load.Deps.size(); ++i)
		{
			const bool bLive = table.IsLive(load.Deps[i]);
			if (bLive && table.Find(load.DepIds[i]) != load.Deps[i])
			{
				continue;   // another transient
			}
			const HAsset dep = Impl.WalkClosure(walk, static_cast<uint32>(key.Local >> 32u), load.DepIds[i], Started);
			key.Local += 1ull << 32u;
			if (!bLive)
			{
				// Freed while nothing held it (this transient's refs went when it could not load again): the slot its id has now.
				load.Deps[i] = dep;
				load.TransientImports[i].Slot = dep;
				if (load.bPrivateRefsHeld && table.IsLive(dep))
				{
					table.AddRef(dep, ESlotCount::Private);
				}
			}
		}
	}
	Impl.TakeDepRefs(load);
	Impl.DropPins(walk);   // the private refs keep the imports
	Impl.RefreshCodeTypeClosure(Slot, load);
	load.bRebind = table.GetContentVersion(Slot) != 0u;
	load.OrderKey = key;
	load.IssueFrame = Impl.CurrentFrame;
	Impl.StartLoad(Slot, Priority);
}

FString DescribeTransient (const CStreamableManager::SImpl& Impl, HAsset Slot)
{
	const FStringView generator = Impl.Table.GetDebugName(Slot);   // empty without dev tools
	const SSlotRequester requester = Impl.Table.GetFirstRequester(Slot);
	return FString::Format("the transient {}{}{:016x} (registered at {}:{})", generator, generator.IsEmpty() ? "" : " ",
		Impl.Table.GetId64(Slot).Value, requester.File, requester.Line);
}


// ---------------- The registration ----------------

CStreamableHandle CStreamableManager::CEngineAccess::RegisterTransient (const SDerivedIdentity& Identity, EAssetTypeIndex AssetType,
	reflect::TypeId Type, std::span<const SAssetHeapBlock> Chunks, std::span<const STransientImport> Imports, ETransientPublish Publish,
	ELoadPriority Priority)
{
	return RegisterTransient(Identity, AssetType, Type, Chunks, Imports, Publish, Priority, std::source_location::current());
}

CStreamableHandle CStreamableManager::CEngineAccess::RegisterTransient (const SDerivedIdentity& Identity, EAssetTypeIndex AssetType,
	reflect::TypeId Type, std::span<const SAssetHeapBlock> Chunks, std::span<const STransientImport> Imports, ETransientPublish Publish,
	ELoadPriority Priority, std::source_location Where)
{
	return RegisterTransientSlot(*Manager.Impl, Identity, AssetType, Type, Chunks, Imports, Publish, Priority, Where);
}

CStreamableHandle RegisterTransientSlot (CStreamableManager::SImpl& Impl, const SDerivedIdentity& Identity, EAssetTypeIndex AssetType,
	reflect::TypeId Type, std::span<const SAssetHeapBlock> Chunks, std::span<const STransientImport> Imports, ETransientPublish Publish,
	ELoadPriority Priority, const std::source_location& Where)
{
	CStreamableManager::SImpl& impl = Impl;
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
	//
	// A held slot a module barrier left Unbound serves nobody until it loads again. An identical registration loads it now,
	// when its type is bound again, and shares it; so does a Now one while the resume's load of it is under way. Any other
	// registration under the identity of an Unbound slot gets a slot of its own and the identity with it, without a collision
	// line: the Unbound slot shows no content that could be mistaken for the new one's, and what the module registers from now
	// on is compared with the slot that works.
	bool bIndexed = true;
	if (const auto found = impl.TransientByIdentity.find(id.Value); found != impl.TransientByIdentity.end())
	{
		const HAsset candidate = found->second;
		SSlotLoad* const kept = impl.LoadOf(candidate);
		if (kept != nullptr && kept->bTransient && IsHeldTransient(impl, candidate))
		{
			EAssetState state = impl.Table.GetState(candidate);
			const ERegistrationMatch match = impl.Table.GetAssetType(candidate) == AssetType && impl.Table.GetType(candidate) == Type
				? CompareRegistration(impl, *kept, Chunks, Imports) : ERegistrationMatch::Different;
			const bool bWasUnbound = state == EAssetState::Unbound;
			if (bWasUnbound && match == ERegistrationMatch::Identical)
			{
				// A module's own asset type may be registered again by now, and the record names the released one's stand-in until the
				// resume takes every record's anew.
				kept->Type = type;
			}
			if (bWasUnbound && match == ERegistrationMatch::Identical && impl.CanRebind(candidate, *kept))
			{
				std::erase(impl.UnboundSlots, candidate);
				std::vector<HAsset> started;
				RestartTransient(impl, candidate, Priority, Publish == ETransientPublish::Pump, started);
				if (Publish == ETransientPublish::Now)
				{
					impl.PublishTransientNow(candidate);
				}
				else
				{
					started.push_back(candidate);
					(void)impl.AdvanceLoads(started);
				}
				state = impl.Table.GetState(candidate);
			}
			else if (Publish == ETransientPublish::Now && match == ERegistrationMatch::Identical && IsLoadingState(state) && kept->bRebind && !impl.bGated)
			{
				// The resume has started it and no frame finished it: its load ends here, from the same chunks. A slot of its own
				// would serve this content twice for as long as both are held.
				impl.StopInFlight(candidate, *kept);
				impl.StartLoad(candidate, Priority);
				impl.PublishTransientNow(candidate);
				state = impl.Table.GetState(candidate);
			}
			const bool bSettled = state == EAssetState::Ready || state == EAssetState::Failed;
			if (match == ERegistrationMatch::Identical && (bSettled || (Publish == ETransientPublish::Pump && IsLoadingState(state))))
			{
				CStreamableHandle shared = impl.MakeRequest({}, Priority, Where.file_name(), Where.line());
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
			bIndexed = bWasUnbound;
#if FRT_WITH_DEV_TOOLS
			if (!bWasUnbound && match == ERegistrationMatch::Different && !kept->bTransientCollisionLogged)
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
	const std::vector<reflect::TypeId> closure = CStreamableManager::SImpl::ComputeCodeTypeClosure(Type, reflect::InvalidTypeId);
	init.CodeTypeClosure = closure;
	const HAsset slot = impl.Table.CreateSlot(init);
	if (!slot.IsValid())
	{
		return {};
	}
	(void)impl.Table.SetFirstRequester(slot, Where);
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
	CStreamableHandle handle = impl.MakeRequest({}, Priority, Where.file_name(), Where.line());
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
}
