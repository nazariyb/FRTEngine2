#pragma once

#include <initializer_list>
#include <memory>
#include <source_location>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRefConst.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/Priorities.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Containers/String.h"


/**
 * A load set (AssetManager-Design §10.5; M6 decisions 2, 12, 28, 50; piece G6): GEA Table 7.2 as an object - a named
 * holder of public refs and requests. Preload is one Request (one closure walk, one I/O batch); WaitUntilComplete one
 * PumpUntil over the whole set; Clear drops every ref, and what drops to zero goes to its pool's soft cache, so a level
 * transition that reuses assets never reloads them (decision 28's test: Y.Preload, then X.Clear).
 *
 * Who owns which set: the engine owns Global (not game-visible) and the stage owns the one ModuleAssets set, which the
 * barrier clears (decision 50); the host owns one World set per world (SGameContext::WorldAssets) and CPlaySession its
 * SessionAssets("Play").
 *
 * A set reaches the process's streamable manager (the stage's) through its out-of-line members and holds its state behind
 * one pointer: game code holds sets by reference only. Main thread.
 */
namespace frt::assets
{
class FRT_CORE_API CLoadSet final
{
public:
	// "Global", "World:Sponza", "Play", "Module". The name is copied.
	explicit CLoadSet (FStringView Name);
	// Clear().
	~CLoadSet ();

	CLoadSet (const CLoadSet&) = delete;
	CLoadSet& operator= (const CLoadSet&) = delete;

	// Takes over a request.
	void Add (CStreamableHandle&& Handle);
	// One more public ref on Asset's slot, held by the set.
	template <typename T>
	void Add (const TAssetPtr<T>& Asset) { AddSlot(Asset.GetSlot()); }
	// AddSlot: one more public ref on a slot the caller holds a ref to (from one or more). Invalid: nothing.
	void AddSlot (HAsset Slot);

	// One Request for Ids at Priority, held by the set.
	void Preload (
		std::span<const SAssetId64> Ids,
		ELoadPriority Priority = ELoadPriority::High,
		std::source_location Where = std::source_location::current());
	// The same for FRT_ASSET constants: GUID constants by GetIdOf, path-only ones through the catalog's path index.
	void Preload (
		std::initializer_list<SAssetRefConst> Refs,
		ELoadPriority Priority = ELoadPriority::High,
		std::source_location Where = std::source_location::current());

	// One PumpUntil (escalated) over every request of the set. False at the timeout (negative: none) or when the wait
	// cannot progress. While a request of the set is not complete, outside a loading phase, it is one synchronous load in
	// gameplay: counted, and LOAD002 once per place, which is where that request was made.
	bool WaitUntilComplete (double TimeoutSeconds = -1.0);
	[[nodiscard]] bool IsComplete () const;
	// Bytes-weighted over the set's requests, 0 to 1.
	[[nodiscard]] float GetProgress () const;
	// The CPU bytes the set's slots are charged (the Loaded assets window's memory tag): each slot's charge in the CpuData column,
	// which since M9a (decision 23) every slot carries whatever its pool - a texture's or a mesh's CPU copy too, not only the
	// slots the CpuData pool's budget acts on.
	[[nodiscard]] uint64 GetResidentBytes () const;
	// Drops every ref and request; zeros go to the soft caches. What a callback dropped with a request loads into the set as it
	// goes is not cleared: the set holds it.
	void Clear ();

	/**
	 * Goes from Old's assets to NewIds, which New holds afterwards, without the peak of holding both (GEA Table 7.2): what
	 * the closures of the two share is kept and never read again, the rest of Old is cleared and leaves its pools at once -
	 * not at the next Pump, and whatever the soft cache's minimum age says - and then New preloads NewIds at High. With
	 * Bundles, every id must be a primary asset, and New holds one request for them and those bundles of theirs. It waits for
	 * nothing but an unfinished initial scan: New.WaitUntilComplete waits for the load.
	 *
	 * Dead on return: every raw pointer into an asset that only Old held, a payload's own spans and references included. A
	 * TAssetPtr or a handle someone else holds keeps its asset, as always.
	 *
	 * New may hold assets already; they stay. Old and New may be the same set. Empty NewIds clears Old and evicts. A failed
	 * load in New does not bring Old back. In bytes charged to a pool for the two sets, New empty before: what is referenced
	 * never exceeds the larger of the two, and what is resident never exceeds the largest of the pool's budget and the two.
	 *
	 * Main thread; never inside Finalize, Unload, a pool tick, a registry callback or another wait, nor while a module is
	 * being replaced (asserted). Where: the requester New's request names.
	 */
	static void Transition (
		CLoadSet& Old,
		CLoadSet& New,
		std::span<const SAssetId64> NewIds,
		std::initializer_list<FStringView> Bundles = {},
		std::source_location Where = std::source_location::current());

	[[nodiscard]] FStringView GetName () const noexcept;
	[[nodiscard]] bool IsEmpty () const noexcept;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
