#pragma once

#include <memory>
#include <optional>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Catalog/Catalog.h"


/**
 * The dev catalog (AssetManager-Design §5.1, §5.4, §8.5 step 1, §9.2; M6 decisions 4, 22, 37, 52, 53; piece G6; M7
 * decision 13, piece B7): ICatalog over the asset registry's live view, so the streamable manager of a dev host
 * resolves, walks closures and follows edits through the same interface a package's cooked registry answers.
 *
 * - Ids: canonical through the view's id64 index; otherwise through the alias index - an alias's id64 (a consolidated
 *   GUID, a renamed sub-asset's former label, a row pin; the id ledger's entries too while Safety.IdLedger is on, as the
 *   cook takes them) and every sub-entry of a consolidated asset addressed by its former GUID map to the canonical id64.
 *   The alias map is rebuilt from the view only when a lookup misses and the
 *   registry's revision moved since the last build (aliases are few).
 * - Records: an asset record or a sub-entry; a table's RowType is the row type its file declares, with rows or without.
 *   FindAssetId answers the record's own SAssetId (a sub-entry's: its asset's GUID and its SubId) from the view.
 * - Hard edges: the record's (an asset record: its whole file's) resolved edges with EDepFlags::Hard and neither
 *   EditorOnly nor Build; a Row edge names its table, the row's owner. Unresolved targets are not visited.
 * - Primary assets: a name resolves to any primary asset, shipped or not, by its current name or by one it had before
 *   (CRegistryView::FindPrimary); a row by its key or by the key it had before a rename (FindRowRedirected). Lists hold
 *   what a package holds: ForEachPrimary and ForEachBundleMember leave out what the cook does not ship
 *   (CDevCatalogView::IsShipped), and ForEachOmittedBundleMember names those members. A member the source names by a path
 *   or a name that finds nothing has no id, so neither of the two can visit it: its owner is `is:broken-ref`.
 * - The initial scan (decision 52): complete once the registry's is, or once the registry is quiesced, whose scan state
 *   never moves again (requests waiting on it then resolve, or fail as unknown, instead of waiting for good).
 * - Commits: Tick(Frame) is the registry's Pump, Tick(Wait) its PumpUnbounded (whole deltas, no budget), and
 *   GetNextDeadline the registry's next settle-window retry or a runnable main-thread slice.
 * - DrainChanged (decision 37): nothing while a scan moves assets (CAssetRegistry::IsMovingAssets), as a model and what it
 *   reads change places one after the other: what waited (HoldsChangeOf) is listed at its end.
 *   Every asset record (and its sub-entries) an OnAssetsChanged set added, modified, moved or removed since the last drain,
 *   each once - but an id the loader asked about (Find) only when what it loads from
 *   changed: its types, a sub-entry's label, its edges as they resolve, a primary asset's bundles, its file's importer,
 *   AnalyzeStamp (the importer's settings) and import status, the file's stat and meta hash, and the presence, stat and
 *   content hash of each companion the file's record declares (§7.6: Analyze's Companions, a Build input of the record -
 *   a glTF's buffers, which its Translate step reads). A tag-only edit, a problem, a move, a compaction and a commit of
 *   other file rows alone list nothing. The registry's bRefreshAll covers both a window its ring cannot list and one in
 *   which no record changed; the catalog asks the ring for its own window to tell them apart, and after one it cannot
 *   list compares every id it follows and names every record of the view it does not. Code changes reach a slot through
 *   the module barrier (decision 24) instead. Settings enter through the AnalyzeStamp alone, which holds the
 *   AnalyzeRelevant ones: every key setting of the kinds loaded through the manager is - the data tables'
 *   (DataTableBuilder.h) and, since M8, every field of frt.TextureSettings (M8 decision 25), so a rule or meta edit of a
 *   texture's ColorSpace, Mips, Compression, MaxSize or Variants lists a loaded texture; a kind with key settings that
 *   are not must add them here before it loads through the manager.
 * - Companions (M9a, the G3 amendment): a companion's file row rewritten, there again or gone changes no record - its
 *   owner is not analyzed again - so the store lists the companion's path in a bounded history of its own, apart from the
 *   record ring (CAssetRegistry::ForEachCompanionChangeSince), in a commit of file rows alone or beside other records'
 *   changes; when that history dropped some of a window, every followed id is compared instead (no full check: no record
 *   changed for it). The
 *   catalog watches the companions (by the portable fold, as the store matches them) of every file an id it follows (Find
 *   of the record or of a sub-entry) loads from: the id's own file's record, and the file's record of each record its
 *   resolved upstream edges reach, transitively - a material document held alone whose base: is a glTF's imported
 *   material builds from that glTF's Translate (the review fix of the G3 amendment). An owner's list is read again when
 *   its record changes, and the closure walked again when a followed id's InputsOf moves (it appeared, its upstreams
 *   changed, or a window the ring could not list hid that). Each owner of a listed companion is noted like a changed
 *   record: every record and sub-entry of each owner that names it (two owners of one companion: both), then their
 *   upstream dependents, so the filter lists every loaded one. Cost: the window's companion entries and the owners found,
 *   each once; nothing when no watched owner names a companion; memory: one entry per watched owner and one per companion
 *   it names.
 * - Bundle owners: what a bundle lists also depends on which of its members the cook ships, and a member's meta, a rule file
 *   or a type's registration changes that with no change of the owner. So an owner whose bundle was asked for
 *   (ForEachBundleMember) is listed too once another set of its members ships than at the last listing.
 * - Upstream edges (M7 decision 13): a declared Build edge without Path (a material's `base:`; later a model
 *   material's imported base, an EntityChunk's prefab), what a build step reads through IBuildContext::GetUpstream.
 *   The reverse notes: DrainChanged also lists every record that reaches a changed record through such edges,
 *   transitively (a visited set, so a cycle ends), so an edit of a base names its loaded dependents. InputsOf folds in
 *   the InputsOf of the records a record's upstream edges reach, so decision 37's filter passes for such a dependent
 *   and the manager reloads it like a saved file. A record with no upstream edge allocates nothing for this and keeps
 *   its M6 InputsOf.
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
	virtual ~CRegistryCatalog () override;

	CRegistryCatalog (const CRegistryCatalog&) = delete;
	CRegistryCatalog& operator= (const CRegistryCatalog&) = delete;

	// ---- ICatalog ----
	[[nodiscard]] virtual SAssetId64 ResolveAlias (SAssetId64 Id) const override;
	[[nodiscard]] virtual std::optional<SCatalogEntry> Find (SAssetId64 Id) const override;
	virtual void ForEachHardDependency (
		SAssetId64 Id,
		TFunctionRef<void(SAssetId64 Target, bool bRow)> Visit) const override;
	[[nodiscard]] virtual std::optional<SAssetId64> ResolvePath (FStringView MountPath) const override;
	[[nodiscard]] virtual std::optional<SAssetId64> ResolvePrimary (FStringView Alias, FStringView Name) const override;
	[[nodiscard]] virtual std::optional<SAssetId64> ResolveRow (SAssetId64 Table, FStringView RowKey) const override;
	virtual void GetDebugName (SAssetId64 Id, FString& Out) const override;
	[[nodiscard]] virtual bool IsInitialScanComplete () const override;
	virtual void Tick (EPumpScope Scope) override;
	[[nodiscard]] virtual double GetNextDeadline () const override;
	virtual void DrainChanged (TFunctionRef<void(SAssetId64 Id)> Visit) override;
	[[nodiscard]] virtual std::optional<SAssetId> FindAssetId (SAssetId64 Id) const override;
	virtual bool ForEachBundleMember (
		SAssetId64 Id,
		FStringView Bundle,
		TFunctionRef<void(SAssetId64 Member)> Visit) const override;
	virtual void ForEachPrimary (
		FStringView Alias,
		TFunctionRef<void(FStringView Name, SAssetId64 Id)> Visit) const override;
	[[nodiscard]] virtual bool GetPrimaryId (SAssetId64 Id, SPrimaryAssetId& Out) const override;
	// CDevCatalogView's (DevCatalogView.h), which also says which records the cook ships.
	[[nodiscard]] virtual const SCatalogView* GetView () const override;
	// What the project's rule file says (Cook.PathLookup).
	[[nodiscard]] virtual bool HasPathLookup () const override;
	[[nodiscard]] virtual UnlabelledAsset_D FindUnlabelledAsset (SAssetId64 Id, FStringView MountPath) const override;
	virtual void ForEachPendingHardDependency (
		SAssetId64 Id,
		TFunctionRef<void(SAssetId64 Asset)> Visit) const override;
	[[nodiscard]] virtual bool HoldsChangeOf (SAssetId64 Id) const override;
	virtual void ForEachOmittedBundleMember (
		SAssetId64 Id,
		FStringView Bundle,
		TFunctionRef<void(SAssetId64 Member)> Visit) const override;

	[[nodiscard]] CAssetRegistry& GetRegistry () const noexcept;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
