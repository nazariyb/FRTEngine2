#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Diagnostics/Diagnostics.h"


namespace frt::reflect
{
class CDataTree;
}


/**
 * The planners of the asset commands, one per kind (AssetCommandKind_E), and what they share. The runner calls them
 * (AssetCommandRunner.h), and a test may; whoever wants a plan asks the runner. PlanFiles.cpp has those of whole files and of
 * the lifecycle's actions, PlanReferences.cpp those that change what refers to what, PlanRows.cpp those of a table's rows;
 * AssetCommands.cpp defines the functions they share.
 */
namespace frt::assets
{
class CAssetWriter;
class CMountTable;
class CRegistryView;
class CRulesEngine;
class DocumentSnapshot_D;
struct AssetCommandPlan_D;
struct CodeUse_D;
struct SAssetCommand;
struct SMount;


struct SResolved
{
	const SMount* Mount = nullptr;
	std::filesystem::path Absolute;
	FString Relative;
};


// MountPath in a mount of the writer's owner root.
[[nodiscard]] std::optional<SResolved> ResolveIn (const CAssetWriter& Writer, FStringView MountPath);

// File per the diagnostics convention: Subject's, when it lies in a mount of the writer's owner root.
[[nodiscard]] SDiagnostic MakeProblem (
	const CAssetWriter& Writer,
	ESeverity Severity,
	uint32 Code,
	FStringView Subject,
	FString Message);

// An op of that verb without a step, its id new.
[[nodiscard]] SAssetOp MakeOp (FStringView Verb);

[[nodiscard]] SAssetOpStep MakeStep (EAssetOpStep Kind, FStringView Path, FStringView ToPath = FStringView());

// Whether Text, a meta's or a document's, has a `#` comment. A `#` in a block of text (`$note: |`) is none, and a byte order
// mark hides none.
[[nodiscard]] bool HasTextComments (FStringView Text);


#if FRT_WITH_DEV_TOOLS
// What a planner reads: filled on the main thread, unchanged while a worker reads it, and kept alive by the runner until the
// plan is made.
struct PlanContext_H
{
	const CRegistryView* View = nullptr;
	const CMountTable* Mounts = nullptr;
	const CRulesEngine* Rules = nullptr;
	const CAssetWriter* Writer = nullptr;                     // of the command's owner root; null: read-only here
	std::shared_ptr<const std::vector<CodeUse_D>> CodeUses;   // null: the source code is not known (yet)
	std::vector<FString> DirtyDocuments;                      // mount paths
	std::vector<FString> DirtySpeakers;                       // of those, the ones that may say what goes (MaySayWhatGoes)
	std::shared_ptr<const DocumentSnapshot_D> Document;       // a row command's table, as it is open now; null: not open
};


/**
 * Each fills Out (AssetCommandPlan_D says what stands in it, by kind) for a command of its kind, on a worker: it lists and
 * stats files and writes nothing. It reads and hashes the metas and documents that the command would write, so that their
 * steps say what was planned over (SAssetOpStep::PriorHash), but it neither hashes nor copies what would be moved, copied or
 * deleted: that is hashed when the operation runs (HashStepFiles).
 *
 * False: the command cannot run as it is, and Out has no step. Out.Refusals say why; without one, a line of Out.Choices
 * waits for somebody's decision (a taken name with OnTaken_E::Ask, a label whose new one nobody has named), and a dialog may
 * ask for it.
 *
 * The other kinds have no planner: an edit is planned by nobody, and PinCodeUse, Rebuild, RetryBuild, EditSource, CheckOut,
 * RetryOperation and AbandonOperation have nothing to show before they run.
 */

// ---- PlanFiles.cpp ----

FRT_CORE_API bool PlanSetMeta (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanSave (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanCreate (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanImport (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanNewFolder (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanMove (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanDuplicate (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanDelete (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanRepair (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);

/**
 * Why a file or folder at To would be too long, with Code and Message alone: as a path in its mount, for every platform, or in
 * full with its meta's, for the trash, which would not take it back otherwise. nullopt: it is short enough. From: what gets
 * the name; one that was too long already may be as long elsewhere.
 */
[[nodiscard]] std::optional<SDiagnostic> FindLengthProblem (
	const CMountTable& Mounts,
	FStringView To,
	bool bFolder,
	FStringView From = FStringView());

// ---- PlanReferences.cpp ----

/**
 * Whether Document, which is open and not saved, may say what Command takes out of the project. A plan reads the files, so that
 * nobody would say of its edits that the id is still needed, or that the asset taking over lacks a part. An alias may be in any
 * document, and so may a part or a row of an asset that goes; an asset with neither is only in those that refer to it. Always
 * false of a command that takes nothing out.
 */
[[nodiscard]] bool MaySayWhatGoes (
	const CRegistryView& View,
	const SAssetCommand& Command,
	const reflect::CDataTree& Document);

FRT_CORE_API bool PlanConsolidate (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanReplaceReferences (
	const PlanContext_H& Context,
	const SAssetCommand& Command,
	AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanRefreshReferences (
	const PlanContext_H& Context,
	const SAssetCommand& Command,
	AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanPruneAliases (
	const PlanContext_H& Context,
	const SAssetCommand& Command,
	AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanExtractMaterials (
	const PlanContext_H& Context,
	const SAssetCommand& Command,
	AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanConfirmRename (
	const PlanContext_H& Context,
	const SAssetCommand& Command,
	AssetCommandPlan_D& Out);

// The files that Op writes over and that lose a `#` comment by it: what the engine writes holds none (design §3.7). For an
// operation whose text is all the engine's own, before it runs.
[[nodiscard]] std::vector<FString> FindLostComments (const CMountTable& Mounts, const SAssetOp& Op);

// The note about such files, each a mount path as it is now, for whichever command writes them. One that a command makes, or
// that goes elsewhere with its bytes as they are, loses nothing.
[[nodiscard]] FString DescribeLostComments (std::span<const FString> Files);

/**
 * The id ledger of each owner root that Command takes a redirect away in, with every redirect of today in it, so that an id
 * which leaves a meta still leads to its asset (design §4.6). Only where `Safety.IdLedger` is on. False, with the reason: a
 * ledger was not written, and the command must not run. Not part of a plan, since it writes: the making of the operation of a
 * PruneAliases, of a Consolidate, or of a RenameRow with bUpdateReferences, calls it first, on a worker, with Context.View and
 * Context.Writer.
 */
FRT_CORE_API bool KeepRetiredIds (
	const PlanContext_H& Context,
	const SAssetCommand& Command,
	std::vector<SDiagnostic>& OutProblems);


/**
 * Where the id ledgers lead an id that nobody has any more, for a planner of a command that takes ids away: whoever still
 * says one is not left with nothing then, but finds what a line leads to. A line stays when what it tells of was undone, so
 * it may be about an asset that has its GUID today. Follows them as the registry does (RegistryStore.cpp, FollowId): of the
 * lines of one id the last counts that leads to something, what is gone itself leads on by its own, and a part goes with its
 * asset, to the part with its SubId.
 */
class IdLedgerLines_T
{
public:
	// Reads every ledger that the registry reads. One that cannot be read has no line here, and is a problem of its own.
	explicit IdLedgerLines_T (const PlanContext_H& InContext);

	// What Id finds once nobody has the GUIDs in Gone, an asset or a part of one; nullopt: nothing. Added: where a line of Id
	// leads that the ledger does not have yet.
	[[nodiscard]] std::optional<SRecordId> Find (
		const SAssetId& Id,
		const std::set<SGuid>& Gone,
		const SAssetId& Added = SAssetId {}) const;

	// The same of a reference by name, "Alias:Name" or "Alias:Name#Row". What a meta says that its asset was called wins over
	// the ledger (bOutFormer), as in ResolvePrimaryName. A name that several assets had finds none.
	[[nodiscard]] std::optional<SRecordId> FindName (
		FStringView Text,
		const std::set<SGuid>& Gone,
		bool& bOutFormer) const;

	// The same of a reference by path, with "#label" or without: an asset whose meta says that it was there. The ledger has none.
	[[nodiscard]] std::optional<SRecordId> FindPath (FStringView Text, const std::set<SGuid>& Gone) const;

private:
	using Known_T = std::map<SAssetId, std::optional<SRecordId>>;   // of one walk: a circle leads to nothing


	[[nodiscard]] std::optional<SRecordId> Follow (
		const SAssetId& Id,
		const std::set<SGuid>& Gone,
		const SAssetId& Added,
		Known_T& Known) const;

	[[nodiscard]] std::optional<SRecordId> FindStaying (const SAssetId& Id, const std::set<SGuid>& Gone) const;

	using FormerTexts_T = std::map<FString, std::vector<SRecordId>>;   // by the text in one case: whose metas say it

	// Of those whose metas say Text, the ones that stay.
	[[nodiscard]] std::vector<SRecordId> FindFormer (
		const FormerTexts_T& Texts,
		FStringView Text,
		const std::set<SGuid>& Gone) const;


	const CRegistryView* View;
	FormerTexts_T FormerNames;   // "Alias:Name"
	FormerTexts_T FormerPaths;
	std::map<SAssetId, std::set<SAssetId>> Lines;   // by the retired id, in the order of the file
	std::map<FString, std::set<SAssetId>> Names;    // by the retired name, in one case
};


// ---- PlanRows.cpp ----

FRT_CORE_API bool PlanAddRow (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanRenameRow (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanDuplicateRows (
	const PlanContext_H& Context,
	const SAssetCommand& Command,
	AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanDeleteRows (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanImportCsv (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out);
FRT_CORE_API bool PlanConvertTable (
	const PlanContext_H& Context,
	const SAssetCommand& Command,
	AssetCommandPlan_D& Out);
#endif
}
