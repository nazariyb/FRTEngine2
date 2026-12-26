#pragma once

#include <source_location>
#include <span>

#include "Assets/Runtime/LoadPipeline.h"


// What the manager's transients (Transients.cpp) share with its module barrier (Unbound.cpp) and with the asset manager's
// typed registration (Assets/Manager/TransientEncoder.cpp). Internal to Core.
namespace frt::assets
{
/**
 * CEngineAccess::RegisterTransient's body (its contract is there, StreamableManager.h): the one way a transient gets its slot.
 * Where is recorded as the slot's first requester, so the leak report, DumpLoaded and a LOAD001 of the slot name the code
 * that registered it.
 */
CStreamableHandle RegisterTransientSlot (
	CStreamableManager::SImpl& Impl,
	const SDerivedIdentity& Identity,
	EAssetTypeIndex AssetType,
	reflect::TypeId Type,
	std::span<const SAssetHeapBlock> Chunks,
	std::span<const STransientImport> Imports,
	ETransientPublish Publish,
	ELoadPriority Priority,
	const std::source_location& Where);

/**
 * M9b decision 19's held test: a transient is held while it has a public or an in-flight ref, or a private ref from a held
 * transient that imports it (TransientHolders, whose private refs are its Deps' while bPrivateRefsHeld: a payload's handles
 * are weak, so these are the only refs one transient holds on another). One whose every count is zero, or whose holders are
 * all doomed, is doomed itself: the next Pump's step 1 frees it, so nothing may share it. The walk goes up through the
 * holders without recursion and expands each transient once (one two paths reach), so it ends for a chain of any length:
 * imports register before their holders. A holder freed since is a stale handle LoadOf answers null for. FromMesh needs one
 * level (a mesh or a default material, held by its model), which allocates nothing.
 */
[[nodiscard]] bool IsHeldTransient (const CStreamableManager::SImpl& Impl, HAsset Slot);

/**
 * Why an Unbound transient whose types are bound again still cannot load from the registration it keeps; null when it can:
 * its chunk, a cooked container of its reflected type, was written for another schema than the type has now (nothing can
 * migrate it: it has no document), or an import is gone and the catalog cannot give it again (another transient, an asset
 * that was removed, its slot freed or Unbound like this one). An import that is there but cannot load for another reason -
 * its own type is not back - does not keep the transient from loading, as it keeps no asset with a file from it. A chunk that
 * is no such container is left to its decoder.
 */
[[nodiscard]] const char* WhyTransientCannotRestart (
	const CStreamableManager::SImpl& Impl,
	HAsset Slot,
	const SSlotLoad& Load);

/**
 * An Unbound transient loads again in its own slot, from the chunks and imports it was registered with: what RestartInPlace is
 * for an asset with a file, which it reads and walks from the catalog. Its load is Queued when this returns; the caller
 * publishes it at once (PublishTransientNow) or lets AdvanceLoads decode it. Publishes Reloaded, or Published when it
 * never had.
 *
 * It keeps its registration's place in issue order (its request's sequence, after every key that request used): whatever
 * imports it was registered later, so in deterministic mode it still finalizes before each of them. With bWalk its imports
 * that an id lookup finds are walked there first, as its registration walked them: one that loads again is keyed before it,
 * and one that was freed is made again from the catalog. Loads the walk started are appended to Started. The imports
 * that are transients are restarted by the resume on their own, first.
 */
void RestartTransient (
	CStreamableManager::SImpl& Impl,
	HAsset Slot,
	ELoadPriority Priority,
	bool bWalk,
	std::vector<HAsset>& Started);

// A transient as a log line names it: what made it, its id and the place that registered it.
[[nodiscard]] FString DescribeTransient (const CStreamableManager::SImpl& Impl, HAsset Slot);
}
