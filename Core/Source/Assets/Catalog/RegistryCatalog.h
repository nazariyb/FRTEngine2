#pragma once

#include <memory>
#include <optional>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Catalog/Catalog.h"


/**
 * The dev catalog (AssetManager-Design §5.1, §5.4, §8.5 step 1; M6 decisions 4, 22, 37, 52, 53; piece G6): ICatalog over
 * the asset registry's live view, so the streamable manager of a dev host resolves, walks closures and follows edits
 * through the same interface a package's cooked registry answers.
 *
 * - Ids: canonical through the view's id64 index; otherwise through the alias index - an alias's id64 (a consolidated
 *   GUID, a renamed sub-asset's former label, a row pin) and every sub-entry of a consolidated asset addressed by its
 *   former GUID map to the canonical id64. The alias map is rebuilt from the view only when a lookup misses and the
 *   registry's revision moved since the last build (aliases are few).
 * - Records: an asset record or a sub-entry; a table's RowType is its first row's type (what the build service keys by).
 * - Hard edges: the record's (an asset record: its whole file's) resolved edges with EDepFlags::Hard and neither
 *   EditorOnly nor Build; a Row edge names its table, the row's owner. Unresolved targets are not visited.
 * - The initial scan (decision 52): complete once the registry's is, or once the registry is quiesced, whose scan state
 *   never moves again (requests waiting on it then resolve, or fail as unknown, instead of waiting for good).
 * - Commits: Tick(Frame) is the registry's Pump, Tick(Wait) its PumpUnbounded (whole deltas, no budget), and
 *   GetNextDeadline the registry's next settle-window retry or a runnable main-thread slice.
 * - DrainChanged: every asset record (and its sub-entries) an OnAssetsChanged set added, modified, moved or removed
 *   since the last drain, each once; after a set the registry could not list (bRefreshAll) every record of the view.
 *
 * Main thread (the registry's owner thread). The registry outlives the catalog.
 */
namespace frt::assets
{
class CAssetRegistry;

class FRT_CORE_API CRegistryCatalog final : public ICatalog
{
public:
	explicit CRegistryCatalog (CAssetRegistry& Registry);
	~CRegistryCatalog () override;

	CRegistryCatalog (const CRegistryCatalog&) = delete;
	CRegistryCatalog& operator= (const CRegistryCatalog&) = delete;

	// ---- ICatalog ----
	[[nodiscard]] SAssetId64 ResolveAlias (SAssetId64 Id) const override;
	[[nodiscard]] std::optional<SCatalogEntry> Find (SAssetId64 Id) const override;
	void ForEachHardDependency (SAssetId64 Id, TFunctionRef<void (SAssetId64 Target, bool bRow)> Visit) const override;
	[[nodiscard]] std::optional<SAssetId64> ResolvePath (FStringView MountPath) const override;
	[[nodiscard]] std::optional<SAssetId64> ResolvePrimary (FStringView Alias, FStringView Name) const override;
	[[nodiscard]] std::optional<SAssetId64> ResolveRow (SAssetId64 Table, FStringView RowKey) const override;
	void GetDebugName (SAssetId64 Id, FString& Out) const override;
	[[nodiscard]] bool IsInitialScanComplete () const override;
	void Tick (EPumpScope Scope) override;
	[[nodiscard]] double GetNextDeadline () const override;
	void DrainChanged (TFunctionRef<void (SAssetId64 Id)> Visit) override;

	[[nodiscard]] CAssetRegistry& GetRegistry () const noexcept;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
