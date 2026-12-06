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
 * SessionAssets("Play"). M6 has no CLoadSet::Transition (M10) and no module-lifetime flag.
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
	void Add (const TAssetPtr<T>& Asset)
	{
		AddSlot(Asset.GetSlot());
	}
	// AddSlot: one more public ref on a slot the caller holds a ref to (from one or more). Invalid: nothing.
	void AddSlot (HAsset Slot);

	// One Request for Ids at Priority, held by the set.
	void Preload (std::span<const SAssetId64> Ids, ELoadPriority Priority = ELoadPriority::High,
		std::source_location Where = std::source_location::current());
	// The same for FRT_ASSET constants: GUID constants by GetIdOf, path-only ones through the catalog's path index.
	void Preload (std::initializer_list<SAssetRefConst> Refs, ELoadPriority Priority = ELoadPriority::High,
		std::source_location Where = std::source_location::current());

	// One PumpUntil (escalated) over every request of the set. False at the timeout (negative: none) or when the wait
	// cannot progress.
	bool WaitUntilComplete (double TimeoutSeconds = -1.0);
	[[nodiscard]] bool IsComplete () const;
	// Bytes-weighted over the set's requests, 0 to 1.
	[[nodiscard]] float GetProgress () const;
	// The CPU bytes the set's slots are charged (the Loaded assets window's memory tag): each slot's charge in the CpuData column,
	// which since M9a (decision 23) every slot carries whatever its pool - a texture's or a mesh's CPU copy too, not only the
	// slots the CpuData pool's budget acts on.
	[[nodiscard]] uint64 GetResidentBytes () const;
	// Drops every ref and request; zeros go to the soft caches.
	void Clear ();

	[[nodiscard]] FStringView GetName () const noexcept;
	[[nodiscard]] bool IsEmpty () const noexcept;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
