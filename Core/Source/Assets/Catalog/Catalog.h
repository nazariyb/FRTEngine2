#pragma once

#include <optional>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Reflect/TypeDesc.h"


namespace frt::assets
{
enum class EPumpScope : uint8;   // Assets/Runtime/StreamableManager.h
struct SCatalogView;             // Assets/Catalog/CatalogView.h
struct SPrimaryAssetId;          // Assets/PrimaryAssetId.h
}


/**
 * The loader's read interface to the asset database (AssetManager-Design §5.1, §8.1, §8.5 step 1; M6 decisions 4, 22,
 * 50, 52): ids, types, hard edges, paths, primary names, bundles and the cooked tags, with no I/O. Two implementations:
 * CRegistryCatalog over the dev registry's views (Assets/Catalog/RegistryCatalog.h, G6) and CCookedRegistry over a mounted
 * cook (Assets/Catalog/CookedRegistry.h, I6). CStreamableManager and CAssetManager read only this: text resolves only
 * through ResolvePath, ResolvePrimary and ResolveRow, so it resolves the same in dev and in a package.
 *
 * Shipped. ForEachBundleMember, ForEachPrimary and GetView answer for what a package holds, in dev too: a record the cook
 * leaves out (an EditorOnly or excluded asset) is in none of them, though its id, its path and its name resolve in dev.
 * ForEachOmittedBundleMember names the members left out that way, so that a request can say what it does not load.
 *
 * Ids. Every id a catalog returns is canonical: aliases (consolidated GUIDs, renamed sub-asset labels, row pins, §4.6,
 * §7.3) resolve through ResolveAlias, and ForEachHardDependency yields canonical targets, so a payload's references and
 * the slot table's id map agree (decision 22).
 *
 * The initial scan (decision 52). While a dev registry's initial scan is incomplete, an id or path it does not hold yet is
 * "not known yet", not unknown: IsInitialScanComplete() is false, and the manager keeps such a request Queued (no slot
 * Failed, no LOAD001) until the scan commits it. A cooked catalog is always complete.
 *
 * Unknown labels. A file whose labels wait for its tool's export, or whose importer is unavailable, may have sub-assets
 * that no record here names. A reference to one is "not known yet" as well, or fails with what keeps the labels away:
 * FindUnlabelledAsset names the file's asset, whose build says which (IBuildProvider::Ensure, GetFailure).
 *
 * Commits (decisions 52, 53). A dev registry commits its deltas on the main thread, and the manager is the only thing
 * that drives it once a stage owns a manager: Tick(EPumpScope::Frame) is §8.4's full Pump, step 2 (the registry's frame
 * pump), and every PumpUntil iteration calls Tick(EPumpScope::Wait), which commits pending deltas whole and unbudgeted,
 * so a LoadNow waits for exactly the record it needs. GetNextDeadline is the registry's next retry deadline (a re-scan
 * or settle window), one of the times PumpUntil's wait wakes at. A cooked catalog commits nothing: the defaults.
 *
 * Module ABI v9 (decision 2, Engine/GameModule.h): game code reaches the const queries through CAssetManager::GetCatalog
 * and CStreamableManager::GetCatalog, so ICatalog, which Core implements and the game calls, grows only by appending
 * virtuals (as IBuildContext does; declaration order is vtable order; since version 9 it gained FindAssetId and the
 * eight after it), and SCatalogEntry and the queries' signatures are pinned by Core-Test/Engine/GameModuleAbiTest.cpp. The
 * non-const members are the manager's alone.
 *
 * Threads: the main thread (the manager's owner). A cooked catalog's reads are lock-free and safe anywhere; callers do
 * not rely on that.
 */
namespace frt::assets
{
// What the loader needs of one asset to create its slot (§8.2) and its placeholder (decision 23).
struct SCatalogEntry
{
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;   // how it loads (CAssetTypeRegistry)
	reflect::TypeId Type = reflect::InvalidTypeId;          // what its data is: the slot's Type column
	uint32 Index = ~0u;                                     // the catalog's record index (cooked: the slot index)
	reflect::TypeId RowType = reflect::InvalidTypeId;       // a table's row type (its empty-table placeholder); else invalid
};


// An asset whose file's labels the catalog does not know. Its Id is invalid where there is none.
struct UnlabelledAsset_D
{
	SAssetId64 Id;
	bool bPending = false;   // its tool's export is awaited (ERecordFlags::LabelsPending); else its importer is unavailable
};


class ICatalog
{
public:
	virtual ~ICatalog () = default;

	// The canonical id of Id through the alias index; Id itself when it is canonical; invalid when unknown (or not known
	// yet, decision 52).
	[[nodiscard]] virtual SAssetId64 ResolveAlias (SAssetId64 Id) const = 0;

	// The record of a canonical id; nullopt when unknown.
	[[nodiscard]] virtual std::optional<SCatalogEntry> Find (SAssetId64 Id) const = 0;

	/**
	 * Visits the canonical targets of Id's hard edges (EDepFlags::Hard, Hard | Row included; the registry's CSR or the
	 * cooked HARDDEPS), each once, in a stable order: what the closure walk pins (§8.5 step 1). bRow: the edge names a row
	 * of the target table (the table is the dependency). Edges flagged EditorOnly or Build are not visited.
	 */
	virtual void ForEachHardDependency (
		SAssetId64 Id,
		TFunctionRef<void(SAssetId64 Target, bool bRow)> Visit) const = 0;

	// A mount path, with an optional "#label" for a sub-entry, under the portable fold, FormerPaths followed (the cook
	// writes them into PATHS, decision 4); never a file-system search.
	[[nodiscard]] virtual std::optional<SAssetId64> ResolvePath (FStringView MountPath) const = 0;
	// Alias:Name, both under the portable fold (§10.2): the asset with that name, else the one that had it (its meta's
	// FormerNames) when no other asset did.
	[[nodiscard]] virtual std::optional<SAssetId64> ResolvePrimary (FStringView Alias, FStringView Name) const = 0;
	// The row RowKey of the table Table: what `DataTable:Name#Row` resolves to. The row with that key, else the one whose id
	// the key gives (a renamed row that keeps its old key's id); nothing for a key no row has or had, in a package as in dev.
	[[nodiscard]] virtual std::optional<SAssetId64> ResolveRow (SAssetId64 Table, FStringView RowKey) const = 0;

	// "Blank.SceneData:BlankScene", a mount path, or what the catalog has (cooked Release without NAMES: the id in hex);
	// appended to Out. For log lines and instigator chains.
	virtual void GetDebugName (SAssetId64 Id, FString& Out) const = 0;

	// Decision 52: false while a dev registry's initial scan has not committed every mount; a cooked catalog: true.
	[[nodiscard]] virtual bool IsInitialScanComplete () const = 0;

	// Commits what the registry has finished (see "Commits" above): Frame from the manager's full Pump, Wait from each
	// PumpUntil iteration. Main thread; never blocks. Default: nothing to commit.
	virtual void Tick (EPumpScope Scope) { (void)Scope; }
	// The platform-clock time (seconds) by which Tick must run again (the registry's next retry deadline), for
	// PumpUntil's wait timeout (decision 53); negative: none. Default: none.
	[[nodiscard]] virtual double GetNextDeadline () const { return -1.0; }

	/**
	 * Asset reload's feed (decision 37, §9.1): visits, once each, the canonical id of every record a committed delta
	 * added, changed (source, settings, type, edges: anything that can change its build key or its closure) or removed
	 * since the last call, and forgets them. The manager drains it in its full Pump after Tick and re-requests each
	 * resident slot as a shadow load, so the old payload serves until the swap (step 7). Main thread. Default: nothing
	 * changes (a cooked catalog).
	 */
	virtual void DrainChanged (TFunctionRef<void(SAssetId64 Id)> Visit) { (void)Visit; }

	/**
	 * The persistent id (§4.5) of a canonical id's record: its GUID and SubId (a sub-entry's GUID is its asset's), whose
	 * MakeAssetId64 is Id; nullopt when Id is no record here (an alias is not followed: ResolveAlias first). The manager
	 * gives every slot it makes from the catalog this id (CSlotTable::GetAssetId), so that a cooked import's zero GUID,
	 * "this asset", takes the finalizing owner's GUID whatever its SubId: a model's {zero GUID, SubId("mesh:#flat")} names
	 * its own mesh (M9a decision 21; S0 amendment, orchestrator decision O20). Appended in M9a within module ABI v9: a
	 * module built before it never calls it.
	 */
	[[nodiscard]] virtual std::optional<SAssetId> FindAssetId (SAssetId64 Id) const = 0;

	/**
	 * Visits the direct members of Id's bundle, by id; a row member is its table. Bundle names compare under the portable
	 * fold. False, nothing visited: Id is not a primary asset, or has no such bundle. A member that is itself primary is
	 * visited like any other: following its own bundle is the caller's part (§10.3).
	 */
	virtual bool ForEachBundleMember (
		SAssetId64 Id,
		FStringView Bundle,
		TFunctionRef<void(SAssetId64 Member)> Visit) const = 0;
	// Visits the shipped primary assets of an alias, by folded name, then id. An unknown alias has none.
	virtual void ForEachPrimary (
		FStringView Alias,
		TFunctionRef<void(FStringView Name, SAssetId64 Id)> Visit) const = 0;
	// Id's alias and current name (never a former one). False, Out untouched: Id is not a primary asset.
	[[nodiscard]] virtual bool GetPrimaryId (SAssetId64 Id, SPrimaryAssetId& Out) const = 0;
	// What runtime queries read (§10.6); valid until the next Tick or, behind a dev catalog, an earlier commit of the registry or
	// registration of a type: read it at once and ask again, never keep it. Never null.
	[[nodiscard]] virtual const SCatalogView* GetView () const = 0;

	/**
	 * Visits the direct members of Id's bundle that ForEachBundleMember leaves out, by id: those the cook does not ship, and
	 * those that name no record here (Find answers nullopt). A request's expansion logs one line for each (§10.3), and needs
	 * them named: after ForEachBundleMember alone, a bundle without members, which is no news, looks like one whose members
	 * were all left out. Default: none (a cooked catalog: its cook said so).
	 */
	virtual void ForEachOmittedBundleMember (
		SAssetId64 Id,
		FStringView Bundle,
		TFunctionRef<void(SAssetId64 Member)> Visit) const
	{
		(void)Id;
		(void)Bundle;
		(void)Visit;
	}

	/**
	 * Whether the package keeps its mount paths (Cook.PathLookup), so that ResolvePath can answer there: a runtime query that
	 * names an asset by its path is an error where it cannot, in dev too (§10.6). Default: it does.
	 */
	[[nodiscard]] virtual bool HasPathLookup () const { return true; }

	/**
	 * The asset whose unknown labels may explain why nothing here answers to a reference: to Id, or, when MountPath is not
	 * empty, to that path ("<file>#<label>"). Id is a hash that names no file, so it is found among the references that the
	 * records declare: an id that none of them declares gives none. Default: none (a cooked catalog knows every label).
	 */
	[[nodiscard]] virtual UnlabelledAsset_D FindUnlabelledAsset (SAssetId64 Id, FStringView MountPath) const
	{
		(void)Id;
		(void)MountPath;
		return {};
	}

	/**
	 * Visits, each once, the assets whose labels are pending among those that Id's hard references lead into: until the labels
	 * are there, ForEachHardDependency cannot name the sub-assets Id needs. Id's own file is not one. Default: none.
	 */
	virtual void ForEachPendingHardDependency (SAssetId64 Id, TFunctionRef<void(SAssetId64 Asset)> Visit) const
	{
		(void)Id;
		(void)Visit;
	}

	/**
	 * Whether Id may have changed in a way that DrainChanged does not visit yet, since only a part of what belongs together is
	 * committed; also for an Id that has no record now. As long as it is so, a load of Id that has read nothing waits; then it
	 * starts again with the references that Id has at the end, visited or not. Default: never.
	 */
	[[nodiscard]] virtual bool HoldsChangeOf (SAssetId64 Id) const
	{
		(void)Id;
		return false;
	}
};
}
