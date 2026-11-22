#pragma once

#include <optional>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Reflect/TypeDesc.h"


/**
 * The loader's read interface to the asset database (AssetManager-Design §5.1, §8.1, §8.5 step 1; M6 decisions 4, 22,
 * 50, 52): ids, types, hard edges, paths and primary names, with no I/O. Two implementations: CRegistryCatalog over the
 * dev registry's views (Assets/Catalog/RegistryCatalog.h, G6) and CCookedRegistry over a mounted cook
 * (Assets/Catalog/CookedRegistry.h, I6). CStreamableManager and CAssetManager read only this: text resolves only through
 * ResolvePath, ResolvePrimary and ResolveRow, so it resolves the same in dev and in a package.
 *
 * Ids. Every id a catalog returns is canonical: aliases (consolidated GUIDs, renamed sub-asset labels, row pins, §4.6,
 * §7.3) resolve through ResolveAlias, and ForEachHardDependency yields canonical targets, so a payload's references and
 * the slot table's id map agree (decision 22).
 *
 * The initial scan (decision 52). While a dev registry's initial scan is incomplete, an id or path it does not hold yet is
 * "not known yet", not unknown: IsInitialScanComplete() is false, and the manager keeps such a request Queued (no slot
 * Failed, no LOAD001) until the scan commits it. A cooked catalog is always complete.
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
	uint32 Index = ~0u;                                      // the catalog's record index (cooked: the slot index)
	reflect::TypeId RowType = reflect::InvalidTypeId;       // a table's row type (its empty-table placeholder); else invalid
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
	virtual void ForEachHardDependency (SAssetId64 Id, TFunctionRef<void (SAssetId64 Target, bool bRow)> Visit) const = 0;

	// A mount path, with an optional "#label" for a sub-entry, under the portable fold, FormerPaths followed (the cook
	// writes them into PATHS, decision 4); never a file-system search.
	[[nodiscard]] virtual std::optional<SAssetId64> ResolvePath (FStringView MountPath) const = 0;
	// Alias:Name, the alias case-insensitive (§10.2; FormerNames from M10).
	[[nodiscard]] virtual std::optional<SAssetId64> ResolvePrimary (FStringView Alias, FStringView Name) const = 0;
	// The row RowKey of the table Table (its key, or a pinned alias): what `DataTable:Name#Row` resolves to.
	[[nodiscard]] virtual std::optional<SAssetId64> ResolveRow (SAssetId64 Table, FStringView RowKey) const = 0;

	// "Blank.SceneData:BlankScene", a mount path, or what the catalog has (cooked Release without NAMES: the id in hex);
	// appended to Out. For log lines and instigator chains.
	virtual void GetDebugName (SAssetId64 Id, FString& Out) const = 0;

	// Decision 52: false while a dev registry's initial scan has not committed every mount; a cooked catalog: true.
	[[nodiscard]] virtual bool IsInitialScanComplete () const = 0;
};

// The query engine's column view (§10.6), for CAssetManager::Query and QueryRows in M10. Declared so M10 adds members
// without moving anything; empty in M6.
class ICatalogView
{
public:
	virtual ~ICatalogView () = default;
};
}
