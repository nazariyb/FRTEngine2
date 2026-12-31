#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Enum.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/LifecycleTypes.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/AssetId.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/ReflectedAccess.h"


/**
 * Two things. SAssetCommand, below, is the one record of what a person or a tool asks of the assets (design §12.6): an edit,
 * a rename, an import. The runner plans and runs it (AssetCommandRunner.h), and there is no second way to write a file.
 *
 * Before it stand three commands that need only the operation journal and the asset writer (design §4.6): create a meta,
 * move or rename assets (case-only included), delete assets. The lifecycle's repairs and the planners of the record's kinds
 * (AssetCommandPlanners.h) build on them; the repairs that need more (restore, re-GUID, relink, keep A alias B) are
 * PlanRepairOp's (AssetRepairs.h). All of it lives in Core, not in AssetTool, so that the verbs and the panels are thin
 * callers of one implementation, and Core-Test can run each against the recording provider and in a child process it kills.
 *
 * Each command is a plan and a run. Plan* reads what it must (which files exist, the meta whose FormerPaths a move
 * extends) and returns the op, refusing with reasons rather than half-planning: a live host registers the op's expected
 * writes on the owner thread (ForEachExpectedWrite) and runs it on a worker. The one-call forms plan and run at once, for
 * tool hosts and tests. Commands a person runs ignore the Safety switches (§4.7): they always write their metas.
 *
 * Every path is a mount path in a mount of the writer's owner root, as the folder spells it on disk. Problems follow the
 * diagnostics conventions: Subject the mount path, File relative to the owner root, absolute paths only in Message.
 */
namespace frt::assets
{
class CRegistryView;


struct SAssetCommandResult
{
	SVcsResult Vcs;                      // None: done (also when there was nothing to do)
	std::vector<SDiagnostic> Problems;   // why it was refused (errors; VCS002 when the VCS refused), and warnings
	SAssetOp Op;                         // what was planned; empty when it was refused before planning finished
	SAssetWriteReport Report;

	[[nodiscard]] FRT_CORE_API bool IsOk () const noexcept;
};


/**
 * A meta for a file that has none. Meta is what it holds: a template's settings and labels, or just the defaults; an
 * invalid Guid becomes SGuid::NewRandom, which the plan pre-allocates. The lifecycle passes the GUID it derived
 * (MakeCreateMetaGuid) when DerivedAutoGuids is on. An existing meta, in any spelling, refuses: it is never reminted.
 */
struct SCreateMetaRequest
{
	FString Source;
	SAssetMeta Meta;
};


/**
 * One asset to move or rename. Its meta goes along in the same provider call, and the old path is appended to the meta's
 * FormerPaths (path lookups and path references resolve through it, §4.6); a case-only rename records nothing there, since
 * every lookup folds case. Companions are files the importer declares beside the source (a glTF's .bin), moved in the same
 * call; which they are, and their new names, is the caller's to say, because it knows the record. Referrers are not
 * rewritten.
 */
struct SAssetMove
{
	FString From;
	FString To;
	std::vector<SVcsMove> Companions;   // mount paths
};


// One asset to delete: its source, its meta and the companions given, in one provider Delete (the Recycle Bin under None
// and Git). An orphan meta alone may be deleted by naming the meta; naming the meta of a file that exists, in any
// spelling, is refused, since that would strip a live asset of its identity.
struct SAssetDelete
{
	FString Source;
	std::vector<FString> Companions;
};


[[nodiscard]] FRT_CORE_API bool PlanCreateMeta (
	const CAssetWriter& Writer,
	const SCreateMetaRequest& Request,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems);
// Every move in one op: a folder's worth moves as one operation.
[[nodiscard]] FRT_CORE_API bool PlanMoveAssets (
	const CAssetWriter& Writer,
	std::span<const SAssetMove> Moves,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems);
[[nodiscard]] FRT_CORE_API bool PlanDeleteAssets (
	const CAssetWriter& Writer,
	std::span<const SAssetDelete> Deletes,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems);

// Runs a planned op. A refusal by the VCS is VCS002 on the op's first asset; nothing was written then, unless Report says
// otherwise. A refused Add, after the files were written, is no refusal: the op is done, and the files not added are a
// VCS003 warning. An op the writer found stale
// (Report.bStale: a file it would write is no longer what the plan read, or an earlier op it finished first changed the
// disk) is a code-0 warning on the changed file, not a refusal: its caller plans again.
// bKeepsUndo: somebody else sees to the op's undo folder (OpUndo.h). If not, it goes with the op's end.
[[nodiscard]] FRT_CORE_API SAssetCommandResult RunAssetOp (CAssetWriter& Writer, SAssetOp Op, bool bKeepsUndo = false);

// VCS003 for what the VCS did not take of an op that is done (Report.NotAdded, not empty): the first file by name, and how many
// others there are, since a person has to add them all. File is that first one, as it lies on disk.
[[nodiscard]] FRT_CORE_API SDiagnostic MakeNotAddedProblem (
	const CMountTable& Mounts,
	FStringView Verb,
	const SAssetWriteReport& Report);

// The one-call forms plan once more when the writer first finished an earlier op that changed the disk.
[[nodiscard]] FRT_CORE_API SAssetCommandResult CreateMeta (CAssetWriter& Writer, const SCreateMetaRequest& Request);
[[nodiscard]] FRT_CORE_API SAssetCommandResult MoveAssets (CAssetWriter& Writer, std::span<const SAssetMove> Moves);
[[nodiscard]] FRT_CORE_API SAssetCommandResult DeleteAssets (
	CAssetWriter& Writer,
	std::span<const SAssetDelete> Deletes);


// What a command does. A rename is a Move within its folder.
enum class AssetCommandKind_E : uint8
{
	// Open documents, through CDocumentSet; SetMeta is an edit whose document is the asset's `.meta`.
	Edit,
	SetMeta,
	AddRow,
	RenameRow,
	DuplicateRows,
	DeleteRows,
	ImportCsv,

	// Files.
	Save,
	Create,
	Import,
	NewFolder,
	Move,
	Duplicate,
	Delete,

	// References, and what else is told apart by its name.
	Consolidate,
	ReplaceReferences,
	RefreshReferences,
	PruneAliases,
	ExtractMaterials,
	ConfirmRename,
	ConvertTable,

	// The lifecycle's actions, and an operation that cannot roll forward.
	Repair,
	RetryOperation,
	AbandonOperation,

	// No operation of the journal, and no undo.
	PinCodeUse,
	Rebuild,
	RetryBuild,
	EditSource,
	CheckOut   // the files as they are, the half of a pair that the VCS does not have added
};


// Import, and with KeepBoth Duplicate: what to do where the name is taken.
enum class OnTaken_E : uint8
{
	Ask,               // the plan says that it is, and Submit refuses the command until something is chosen
	ReplaceContents,   // the asset keeps its identity and gets the file's bytes
	KeepBoth,          // the next free name
	Skip
};


// One of the things a command is about; which members it uses is its command's kind's to say (see SAssetCommand).
struct AssetCommandItem_D
{
	SAssetId Asset;   // what it acts on, a row by its id; invalid for what does not exist yet and for what From names
	FString From;     // the mount path of a folder or of a file without a record, an imported file, an old key or label
	FString To;       // the new path, key or label
	SAssetId With;    // Consolidate, ReplaceReferences, DeleteRows: what takes its place; Delete, of a lone meta: only while this asset's says the same
	OnTaken_E OnTaken = OnTaken_E::Ask;

	[[nodiscard]] bool operator== (const AssetCommandItem_D&) const = default;
};


struct AssetCommandOptions_D
{
	FString DocumentType;            // Create: the `$type` of the document; empty: To is a folder's `Assets.yml`
	FString RowType;                 // Create, of a table: its `$rowType`
	uint64 Interaction = 0u;         // Edit: the drag it belongs to, all of whose edits are one undo step; 0: a single edit
	bool bEndsInteraction = false;   // Edit: the drag is over; without path and value it only ends it
	bool bSaveDirty = false;         // the unsaved documents that the command touches are saved first
	// Move: what uses the moved files by path, and what they use so, goes along. Duplicate: a copy of what they use so.
	// Nothing does where nothing would be lost without it.
	bool bMoveTogether = false;
	bool bSkipUnwritable = false;      // ReplaceReferences: the referrers that cannot be rewritten stay as they are
	bool bUpdateReferences = false;    // RenameRow: the referrers get the new key, instead of the row keeping its id
	bool bHintsOnly = false;           // RefreshReferences: the `path` hints alone
	bool bDeleteMissingRows = false;   // ImportCsv: a row that the file lacks goes
	char CsvDelimiter = ',';           // ImportCsv
	char CsvDecimalSign = '.';         // ImportCsv

	[[nodiscard]] bool operator== (const AssetCommandOptions_D&) const = default;
};


/**
 * What a person or a tool asks of the assets (design §12's head, §12.3, §12.6): panels, menus, keys, dialogs, the smoke test
 * and AssetTool's verbs all make one and hand it to AssetCommands_T::Submit. Plain data: it is kept, compared and made again.
 *
 * An edit is Target and Edit. Target is the asset whose value it changes: a data asset (SubId 0), or a row of a `.frt` table
 * (its SubId: the `$id` pin, else MakeRowId(key)), whose document is the table's (Target with SubId 0). Edit is the one
 * edit-op vocabulary (reflect::SReflectedEdit: Set, Reset, AddKey, RemoveKey, MoveItem), its FieldPath from the target's
 * value (the data asset's root, the row). An edit whose target is the table itself (SubId 0) has its path from the document's
 * root, `Rows.<key>` or `Defaults.<field>`. CDataDocument::Apply takes one and returns its inverse as another (the edited
 * subtree as it was, at MakeOverrides' granularity), so undo is a command like any other. With Items it is the same edit on
 * each of them, Target unused: all apply or none.
 *
 * Every other kind names what it is about in Items, and in Options what it needs beside them. What one item holds, by kind:
 *
 *   Edit, SetMeta, Save, ConvertTable,       Asset. A Save without items: every unsaved document. SetMeta with From, a meta with
 *   Rebuild, RetryBuild, EditSource,         the asset's Guid and without its file: no Edit, but all that it says besides who
 *   CheckOut                                 the asset is and was, and it is deleted
 *   Create, NewFolder                        To, the new mount path
 *   Import                                   From, the file on disk; To, the new mount path; OnTaken
 *   Move, Duplicate                          Asset, or From for a folder and for a file without a record (no rule claims it);
 *                                            To, the new mount path (of a duplicate empty: the next free name; one with
 *                                            KeepBoth: that path, or the next free name after it)
 *   Delete, RefreshReferences                Asset, or From as above
 *   Consolidate                              Asset goes, With takes its place
 *   ReplaceReferences                        Asset is replaced by With; From, the mount path of one referrer to rewrite (one
 *                                            item with an empty From: every referrer)
 *   PruneAliases                             Asset; From, one alias as text (empty: all)
 *   ExtractMaterials                         Asset, the `material:` entry; To, its new file (empty: the name the plan gives)
 *   ConfirmRename                            Asset, the file; From, the old label; To, the new one
 *   AddRow                                   Asset, the table; To, the key
 *   ImportCsv                                Asset, the table; From, the file on disk
 *   RenameRow, DuplicateRows                 Asset, the row; To, the new key (of a duplicate empty: the next free one)
 *   DeleteRows                               Asset, the row; With, the row used instead (invalid: none)
 *   RetryOperation, AbandonOperation         From, the owner root's mount path, `/Project` or `/Engine`
 *   PinCodeUse                               From, `<file>:<line>:<column>`; Asset, what the macro shall name; To, the
 *                                            path that stands in it (empty: any)
 *
 * Repair has no items but Repairs, the lifecycle's own actions. Dev builds only use a command (FRT_WITH_DEV_TOOLS); the
 * record compiles everywhere.
 */
struct SAssetCommand
{
	SAssetId Target;
	reflect::SReflectedEdit Edit;
	AssetCommandKind_E Kind = AssetCommandKind_E::Edit;
	std::vector<AssetCommandItem_D> Items;
	AssetCommandOptions_D Options;
	std::vector<SLifecycleAction> Repairs;   // Repair

	[[nodiscard]] bool operator== (const SAssetCommand&) const = default;
};


// "Set Stats.Health", "Add FireModes.Burst", "Move Ammo.2 to 0": a command as a person reads it (the undo menu, the status
// line, the log).
[[nodiscard]] FRT_CORE_API FString DescribeAssetCommand (const SAssetCommand& Command);

/**
 * Why nothing is done to the asset of that GUID: none has it, or it was made into another one, which the GUID finds now. What
 * somebody means to do to an asset is not to be done to the one that took its place. Empty: it is there.
 */
[[nodiscard]] FRT_CORE_API FString ExplainGoneAsset (const CRegistryView& View, const SGuid& Guid);

/**
 * The value an edit gives a new value of Type that it names no value for (CDataDocument's AddKey with no value; the
 * inspector giving an empty optional a value): a struct an empty map (every field its C++ default, by the reading rules;
 * a keyed element's key is the entry's key, never repeated in it), a container an empty one, an optional or a reference
 * null, a scalar its zero, an enum the entry of value 0 (else the first), a custom value type (a vector, a colour) what
 * writing a default-constructed one gives. Main thread (it constructs a custom value).
 */
[[nodiscard]] FRT_CORE_API reflect::CDataTree MakeDefaultEditValue (reflect::TypeId Type);
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::AssetCommandKind_E,
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, Edit),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, SetMeta),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, AddRow),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, RenameRow),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, DuplicateRows),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, DeleteRows),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, ImportCsv),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, Save),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, Create),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, Import),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, NewFolder),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, Move),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, Duplicate),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, Delete),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, Consolidate),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, ReplaceReferences),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, RefreshReferences),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, PruneAliases),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, ExtractMaterials),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, ConfirmRename),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, ConvertTable),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, Repair),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, RetryOperation),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, AbandonOperation),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, PinCodeUse),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, Rebuild),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, RetryBuild),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, EditSource),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandKind_E, CheckOut));
