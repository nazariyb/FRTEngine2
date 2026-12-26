#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Meta/OpJournal.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Diagnostics/Diagnostics.h"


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
	std::shared_ptr<const DocumentSnapshot_D> Document;       // a row command's table, as it is open now; null: not open
};


/**
 * Each fills Out (AssetCommandPlan_D says what stands in it, by kind) for a command of its kind, on a worker: it lists and
 * stats files, never hashes, copies or writes. False: the command cannot run as it is, and Out has no step. Out.Refusals say
 * why; without one, a line of Out.Choices waits for somebody's decision (a taken name with OnTaken_E::Ask, a label whose new
 * one nobody has named), and a dialog may ask for it.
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

// ---- PlanReferences.cpp ----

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
