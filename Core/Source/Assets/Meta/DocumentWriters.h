#pragma once

#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Pipeline/Importers/DocumentImporter.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeDesc.h"


/**
 * The writers of `.frt` documents (design §4.3, §4.6, §6.6; M5 decision 15; M7 decisions 16-18; M8 decision 27; M9a decision 39).
 * There are exactly eight, and each makes the document's tree (a CDataTreeEdit of what it read, or a legacy file's
 * conversion) and writes it through EmitDocument (Reflect/DocumentIO.h) as a step of an op of the mount's CAssetWriter
 * (CheckOut, WriteFileAtomic, the op journal), with the bytes it read as the step's precondition:
 *
 *   resave --type=<T>|--redirected   ResaveDocuments: the type's upgraders and FormerNames applied (RunUpgraders), the
 *     [--drop-unknown=T.Field]       unknown keys asked for removed, the document emitted canonically; written only when
 *                                    those bytes differ from the file's, so a second run writes nothing
 *   the dedupe `$asset` rewrite      PlanDocumentGuidRemap: a duplicate loser that is a `.frt` document gets M4's remap
 *                                    map (the one its meta's SubAssets.Remap takes) applied to the `$asset` of every
 *                                    reference it holds, at any depth, in the same op as its meta (RepairPlanning.cpp)
 *   the REF002 pin fix-it            PlanRowPin: `$id: $<16 hex>` written into the row FindRowPinFix names, so the id the
 *                                    dangling references hold names that row again (ELifecycleAction::PinRow)
 *   migrate material-refs            MigrateMaterialRefs (Meta/MigrateMaterials.h): a legacy `.frtmat.yml` rewritten in place
 *                                    as decision 16's state, the legacy header (`version: 4`, `name:`) over EmitDocument's
 *                                    output of its converted v4 tree, once the two reads agree
 *   migrate documents (materials)    MigrateDocumentsMaterial: each such file's tree emitted as the `.frt` its Move makes,
 *                                    in the op of the Moves, and the `path` hints of the `$asset` references to a renamed
 *                                    material refreshed in the root's `.frt` documents (decision 18's own pass)
 *   migrate documents (input)        MigrateDocumentsInput (Meta/MigrateInput.h): each version 1 input file as the
 *                                    frt.InputAction or frt.InputActionMap document its Move makes, one for each action a map
 *                                    names that has no file, and the hints of the references to them, all in one op
 *   migrate texture-colorspaces      MigrateTextureColorSpaces (Meta/MigrateTextures.h; M8 decision 27): a material
 *                                    document's texture field whose reference does not claim the asset built in its slot's
 *                                    space gets `sub: "variant:<Space>"` (or loses its `sub` for the main asset), in the
 *                                    root's op of the texture metas whose Settings.Variants make that variant
 *   migrate model-materials          MigrateModelMaterials (Meta/MigrateModels.h; M9a decision 39): a model's `_mat<N>`
 *                                    document gets `base: { $asset, sub: "material:<label>", path }` naming the model's
 *                                    material (and `albedo.texture` naming a recorded override's texture when neither it
 *                                    nor its base has one), every authored key kept, in the root's op of the model metas
 *                                    whose SubAssets.Remap names it, once each recorded call site compares equal
 *
 * None of them runs an upgrader except resave (a dedupe, a pin or a material, input, texture or model migration is no
 * format upgrade), none rewrites a document written by a newer build (TYPE005: a `$version` or `$rowVersion` above the
 * registered type's; each skips it with that code, and texture-colorspaces aborts its root, whose metas and fields go
 * together), and each leaves every reference map's bytes as read, except the `$asset` GUID the dedupe remaps, the hint of
 * a reference to an asset `migrate documents` renames (other hints, `row` and `id` are `fix-hints`', M11), the `sub` of a
 * texture field texture-colorspaces settles, the `base:` and `albedo.texture` model-materials adds, and the emitter's own
 * key order inside a reference map. A CSV table is never written here: its cells hold paths and names, never `$asset`
 * GUIDs (a dedupe of one is a meta-only change), and its rows have no `$id` (a renamed CSV row keeps its id through the
 * meta's SubAssets.Renamed, which a person writes; no pin fix-it is offered).
 *
 * A rewrite whose journal frame would pass the op journal's limit (FitsOpJournalFrame, 16 MiB a step) is never planned: the
 * writer would refuse its whole op, so resave reports it alone, the dedupe leaves that document as it is (its meta still
 * takes the new GUID), the pin refuses with that reason, both material migrations and model-materials refuse that
 * material, `migrate documents` leaves such a referrer's hints as they are (a warning; the GUIDs still resolve), and the
 * input migration and `migrate texture-colorspaces` abort the root before any write.
 *
 * Threads. The planners (PlanDocumentGuidRemap, PlanRowPin(s), PlanResaveDocuments, ReadDocumentForWrite) read files and
 * the type registry only: run them on a worker or in a tool, with a view acquired for them when they take one, between
 * module loads (RunUpgraders and EmitDocument read descriptors; the pool drain of a release covers them).
 * ResaveDocuments and CollectRowPinFixIts read the registry's live view and ResaveDocuments rescans what it wrote, so they
 * run on the registry's owner thread only (a tool's main thread), never on a worker.
 */
namespace frt::assets
{
class CAssetRegistry;
class CAssetRepairs;
class CAssetWriter;
class CMountTable;
class CRegistryView;
struct SLifecycleAction;

// A mount path names a `.frt` document (its extension, in any case).
[[nodiscard]] FRT_CORE_API bool IsDocumentPath (FStringView MountPath) noexcept;

/**
 * The bound, finalized reflected type a document's `$type` (or a table's `$rowType`) names: its name or one of its
 * FormerTypeNames (FindBoundType, Registry/TypeNames.h, the importers' lookup). InvalidTypeId for an unknown name, a
 * released stub or a refused type. Which documents a writer rewrites is the importer's routing (SDocumentRead::Route).
 */
[[nodiscard]] FRT_CORE_API reflect::TypeId FindBoundDocumentType (FStringView Name) noexcept;

/**
 * A type name as `resave --type` and `--drop-unknown` take it: decision 28's rule over the bound struct types
 * (ResolveTypeName, Registry/TypeNames.h, as a rule file's type): the dotted name or a FormerTypeName under the portable
 * fold, else the short name (the segment after the last dot) when exactly one has it. InvalidTypeId, with OutError saying
 * why (the candidates of an ambiguous short name), else.
 */
[[nodiscard]] FRT_CORE_API reflect::TypeId ResolveDocumentTypeName (FStringView Name, FString& OutError);

/**
 * Whether the document at Root of type Type (a data asset's type, or frt.DataTable with its `$rowType`) was written by a
 * newer build: its `$version` (`$rowVersion` for a table) is above the registered type's Version (TYPE005, decision 27).
 * False for an unknown type or a version that is no positive integer (TYPE001/the gatherer's problems).
 */
[[nodiscard]] FRT_CORE_API bool IsNewerDocument (reflect::TypeId Type, reflect::HDataNode Root) noexcept;


/**
 * A `.frt` document as a writer reads it: its bytes from one unchanged version of the file (what the step's Prior names),
 * parsed, and the bound type its root's `$type` names (InvalidTypeId when the type is not registered: a writer may still
 * remap GUIDs, but EmitDocument then has no descriptors to order it by).
 */
struct SDocumentRead
{
	FString Bytes;
	hash::SContentHash Hash;   // hash::HashContent of Bytes
	reflect::CDataTree Tree;
	// The Document importer's routing of the tree's `$type` and `$rowType` (RouteDocument), so that no writer rewrites a
	// document the importer reports as TYPE001 as if it were of a type it names (a row type as `$type`, frt.Material).
	SDocumentRoute Route;
	reflect::TypeId Type = reflect::InvalidTypeId;   // Route.Type when routed, else InvalidTypeId
};


// False, with OutProblem (Subject = MountPath, File set, Line and Column of a parse failure), when the file cannot be read
// stably, is not YAML, or its root is no map.
[[nodiscard]] FRT_CORE_API bool ReadDocumentForWrite (
	const CMountTable& Mounts,
	FStringView MountPath,
	SDocumentRead& Out,
	SDiagnostic* OutProblem = nullptr);

/**
 * The value of every `$asset` key (a reference map's, at any depth) that names an old GUID of Map, in any spelling SGuid
 * parses, replaced by its new GUID in canonical text, in place: nothing else of the reference map, or of the document,
 * changes. True when anything did.
 */
FRT_CORE_API bool RemapDocumentGuids (reflect::CDataTreeEdit& Tree, std::span<const std::pair<SGuid, SGuid>> Map);

/**
 * The `path` hint of every `$asset` reference map, at any depth, whose GUID is in NewPaths becomes the asset's new mount path
 * there; a reference without a hint keeps none (a hint is optional). True when anything changed.
 */
bool RefreshReferenceHints (reflect::CDataTreeEdit& Tree, const std::map<SGuid, FString>& NewPaths);

/**
 * The hint rewrites `migrate documents` makes in the op that renames assets (M7 decision 18): one step per `.frt` document of
 * OwnMounts that references one of Renamed (records of View) by GUID and whose hints RefreshReferenceHints changes, in path
 * order. A document that cannot be read or written again, is a newer build's (TYPE005) or would pass the journal's limit keeps
 * its hints, with a warning in OutProblems (the GUIDs still resolve). What names the assets in it: "renamed materials".
 */
[[nodiscard]] std::vector<SAssetOpStep> PlanHintRefreshes (
	const CMountTable& Mounts,
	const CRegistryView& View,
	std::span<const MountId> OwnMounts,
	std::span<const SRecordId> Renamed,
	const std::map<SGuid, FString>& NewPaths,
	FStringView What,
	std::vector<SDiagnostic>& OutProblems);

/**
 * The dedupe rewrite of the `.frt` document at MountPath (a duplicate loser's source, RepairPlanning.cpp): Map applied
 * (RemapDocumentGuids), emitted through EmitDocument with the document's type, as a WriteFile step whose precondition is
 * the bytes read. OutStep stays empty when nothing changes. False, with a problem in OutProblems, when the document is
 * not rewritten: unreadable, not YAML, or written by a newer build (TYPE005).
 */
[[nodiscard]] FRT_CORE_API bool PlanDocumentGuidRemap (
	const CMountTable& Mounts,
	FStringView MountPath,
	std::span<const std::pair<SGuid, SGuid>> Map,
	std::optional<SAssetOpStep>& OutStep,
	std::vector<SDiagnostic>& OutProblems);


/**
 * REF002's pin fix-it as one op ("pin-row"): `$id: $<Pin as 16 hex digits>` set in each row Pins names of the `.frt` table
 * Table (a row written as null becomes a map holding only the pin), emitted through EmitDocument as one rewrite, so that
 * every pin of one table goes in together. False, with the reason in OutProblems, when nothing is pinned: the table is not
 * a `.frt` document this writer writes, cannot be read, is a newer build's (TYPE005), or would be too large for one
 * journalled step - or no row of Pins can take its pin. A row that cannot (no such row, no map, a `$id` already) is
 * refused alone, with its reason, and the others are pinned. OutPinned (when given): for each of Pins, whether it is.
 */
struct SRowPin
{
	FString Row;       // the row key that takes `$id`
	uint64 Pin = 0u;   // the RowId it keeps
};


[[nodiscard]] FRT_CORE_API bool PlanRowPins (
	const CAssetWriter& Writer,
	FStringView Table,
	std::span<const SRowPin> Pins,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems,
	std::vector<bool>* OutPinned = nullptr);
// PlanRowPins of one row.
[[nodiscard]] FRT_CORE_API bool PlanRowPin (
	const CAssetWriter& Writer,
	FStringView Table,
	FStringView Row,
	uint64 Pin,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems);

/**
 * The row pins (ELifecycleAction::PinRow) Repairs offers for the REF002 problems of View (CAssetRepairs::GetFixIts), each
 * once, of the problems whose subject is at or below one of Paths; every one when Paths is nullopt. A limited run that
 * names nothing (an empty Paths) has none. Owner thread.
 */
[[nodiscard]] FRT_CORE_API std::vector<SLifecycleAction> CollectRowPinFixIts (
	const CRegistryView& View,
	const CAssetRepairs& Repairs,
	std::optional<std::span<const FString>> Paths);

// ---- resave --type=<T>|--redirected [--drop-unknown=T.Field] ----

enum class EResaveSelection : uint8
{
	Type,         // the documents of Type: a data asset of that type, or a table of that row type (frt.DataTable: every table)
	Redirected,   // the documents of the records `is:redirected` lists (LoadedThroughRedirect, alias-index hits)
};


// --drop-unknown=Type.Field: the key Field, where it is no field of Type, removed from every object of Type (or a type
// derived from it) the document holds, at any depth its descriptors reach.
struct SDropUnknownField
{
	reflect::TypeId Type = reflect::InvalidTypeId;
	FString Field;
};


struct SResaveDocumentsOptions
{
	EResaveSelection Selection = EResaveSelection::Type;
	reflect::TypeId Type = reflect::InvalidTypeId;   // Selection Type
	std::vector<SDropUnknownField> DropUnknown;
	bool bDryRun = false;
};


/**
 * Parses `--drop-unknown`'s value: one or more "Type.Field" separated by commas, the type resolved by
 * ResolveDocumentTypeName (its name holds dots: the field is what follows the last one). False, with OutError, for an
 * unknown type, an empty field, a field the type (or a base) has, that is no unknown key, or a `$`-key (`$id`, `$note`):
 * those are the document's own, never unknown fields, so a pin is never dropped this way.
 */
[[nodiscard]] FRT_CORE_API bool ParseDropUnknownFields (
	FStringView Text,
	std::vector<SDropUnknownField>& Out,
	FString& OutError);


struct SResaveDocumentsResult
{
	std::vector<FString> Rewritten;   // the documents' mount paths (a dry run: what would be rewritten)
	uint32 Canonical = 0u;            // selected and already canonical
	uint32 Dropped = 0u;              // unknown keys removed (--drop-unknown), over the rewritten documents
	std::vector<FString> Newer;       // TYPE005: a newer build's, left as they are
	// Selected and left as they are, each with why: a CSV table (renamed columns are a person's edit), a document whose
	// type (or a table whose row type) is not registered (TYPE001, info), one that does not parse, an upgrader that failed.
	std::vector<SDiagnostic> Skipped;
	// Refusals of the writer or the VCS (VCS002), a rewrite too large for one journalled step (planned alone, never with
	// the others), and the ops not run after one was left unfinished in the journal.
	std::vector<SDiagnostic> Problems;
};


// The ops, without running them (at most MaxResaveSteps rewrites each, "resave-documents"): Out's lists say what each
// selected document is. Reads the selected `.frt` assets (EFileClass::Asset: never an excluded or unclaimed file) of Mounts
// that Writer writes; with Selection Type, a file whose record names another bound data-asset type is not read.
[[nodiscard]] FRT_CORE_API std::vector<SAssetOp> PlanResaveDocuments (
	const CAssetWriter& Writer,
	const CRegistryView& View,
	std::span<const MountId> Mounts,
	const SResaveDocumentsOptions& Options,
	SResaveDocumentsResult& Out);

// Plans, then runs each op through the writer of its mount and rescans what changed (bDryRun: plans only). Writers in the
// order Mounts names them; the lists sorted by path. Once an op is left unfinished in a writer's journal, that writer's
// other ops are not run (each named in Problems): the next run rolls it forward first. Owner thread.
[[nodiscard]] FRT_CORE_API SResaveDocumentsResult ResaveDocuments (
	CAssetRegistry& Registry,
	std::span<const MountId> Mounts,
	const SResaveDocumentsOptions& Options);
}
