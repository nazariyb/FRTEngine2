#pragma once

#include <filesystem>
#include <span>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Meta/OpJournal.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Functional/FunctionRef.h"


/**
 * The writing meta verbs of AssetTool (design §13.2, §14.8; edits [8], [33], [66]), in Core so that Core-Test runs each
 * against a real registry, the recording provider and a killed child, and AssetTool only parses and prints. Each takes the
 * registry of a tool host, opened with its own SLifecycleDesc (a writer that repairs: bRepairs) over the run's own mount
 * set, /Project and its plugins or /Engine, never both, and acts through F4's CAssetRepairs::RunNow, so a meta a verb
 * writes is derived and journalled exactly as an automatic repair's would be. They are commands a person runs: no delays,
 * no VCS hold, AutoRepairMetas and OrphanPairing ignored; DerivedAutoGuids still picks the GUID kind (edit [33]).
 *
 *   fix / validate --fix   RunNow with SafeFixKinds (Validation.h), then ApplyRepairs with the row pins
 *   new-meta <file...>     NewMetas: a meta now for each file a person names, an existing meta being an error
 *   migrate <step>|--all   PlanMigrations / RunMigrations (beside the step table, Migrations.cpp): the steps of the table
 *                          (Migrations.h), each a function; `metas` is MigrateMetas through RunMigrateMetasStep
 *   migrate metas          MigrateMetas: a meta for every included file of the mounts that has none, then the record
 *   resave --metas         PlanResaveMetas / ResaveMetas: every non-canonical meta rewritten canonically
 *
 * `scan` writes no meta (edit [66]): it opens no lifecycle. `resave --references` does not exist (M7 decision 17): legacy
 * material references are converted by `migrate material-refs` alone.
 */
namespace frt::assets
{
class CAssetRegistry;
class CAssetWriter;
class CRegistryView;


/**
 * migrate <step>|--all (design §13.2, §14.8; M7 decisions 17-19): which steps of the table (GetMigrationSteps, so a table a
 * test sets too) a run takes, before anything is opened. A step is runnable while it is available and, when it migrates per
 * kind, at least one of its parts is: a part counts only while its step is available too, so a step's one bAvailable line
 * turns all its available parts on. A step records its names (GetMigrationRecordedNames): its Name, or the Recorded name of
 * each available part.
 * - Named (Step not empty, ASCII case ignored): that step, whatever Root records already (`migrate metas` makes the metas
 *   that new files lack; `migrate material-refs`, then `migrate documents`, migrate a stray its part's MIG002 names - the
 *   latter alone one at the legacy header's version 4, the only one it takes). No such step, or one this engine
 *   cannot run yet, is UsageError, the latter naming the milestone that brings it and the steps this engine has.
 * - --all (Step empty): every runnable step Root's Schemas/Migrations.yml does not record in full (pending), in the table's
 *   order (metas, material-refs, documents, ...); one it records in full is in Recorded and is not run. Of a step with
 *   parts it records some of, those are in RecordedParts, which the caller hands on (SMigrateContext::SkipParts), and only
 *   the others run.
 * Error: Root's Schemas/Migrations.yml cannot be read (malformed, or a newer engine's): no step runs, a dry run's neither,
 * since none could record itself there. InternalError: a runnable step, or an available part of one, has no function (an
 * engine bug).
 */
struct SMigratePlan
{
	std::vector<const SMigrationStep*> Steps;      // to run, in the table's order
	std::vector<const SMigrationStep*> Recorded;   // --all: runnable steps Root records in full already
	FString UsageError;
	FString Error;
	FString InternalError;
	std::vector<FStringLiteral> RecordedParts;   // --all: parts of Steps Root records already, by their Recorded names
};


[[nodiscard]] FRT_CORE_API SMigratePlan PlanMigrations (FStringView Step, const std::filesystem::path& Root);

// The names Step records in Schemas/Migrations.yml (its Name, or each available part's Recorded name), as
// GetMissingMigrations asks for them; empty for a step that is not available.
[[nodiscard]] FRT_CORE_API std::vector<FStringLiteral> GetMigrationRecordedNames (const SMigrationStep& Step);

/**
 * Runs Steps in order over Context (one repository root): each step's Run, then, unless Context.bDryRun, its name's
 * record in Context.Root's Schemas/Migrations.yml once it is complete, through RecordMigration and Context.Provider; a
 * step's own record (MigrateMetas records itself) finds it listed. Complete (Migrations.h, SMigrateResult): bComplete,
 * no file in Refused and no Error, whatever Problems hold (the metas step reports the lifecycle's problems over its
 * whole mounts), so a step lists every file it did not migrate in Refused; each result OnStep sees has bComplete set to
 * that judgement. A step that migrates per kind runs each available part's Run in the table's order instead, and
 * records each part that is complete under its Recorded name on its own, so a part left for a person keeps no other
 * part's record back; its result merges its parts' and is complete while every part is, and lists each of them (Parts). A
 * part Context.SkipParts names is listed and not run. A step that is not complete is
 * not recorded and the next one still runs (each is its own commit, and a later step refuses what it needs from an
 * earlier one), except while Context.Writer's journal holds an unfinished operation: then none runs or is recorded, each
 * with an Error that names it, since its files are half way and the host could not finish it at its start. Each result's
 * bWasRecorded and bRecorded are the file's (every name of the step,
 * GetMigrationRecordedNames) before and after the step; OnStep sees the result before the next step runs (AssetTool
 * prints it), with WaitsFor null.
 *
 * A dry run previews a step only over the tree as it is: once a step would write files (Changed above 0), the steps
 * after it are not run, since each would preview what that step has not written and refuse what only its run brings
 * about (material-refs a texture whose meta metas only plans; documents a material material-refs only plans to bring to
 * v4). OnStep then sees each of them with WaitsFor that step and a Result that holds only bWasRecorded and bRecorded,
 * and it counts neither as complete nor as incomplete. A step that is complete in a dry run is not recorded, but each
 * step after it sees its names in SMigrateContext::DryRunRecorded, as a run's step sees them in the file:
 * texture-colorspaces, which refuses a root that does not record material-refs, previews after a material-refs that
 * would convert nothing. True: every step that ran is complete.
 */
[[nodiscard]] FRT_CORE_API bool RunMigrations (
	std::span<const SMigrationStep* const> Steps,
	const SMigrateContext& Context,
	TFunctionRef<void(const SMigrationStep& Step, const SMigrateResult& Result, const SMigrationStep* WaitsFor)>
		OnStep);

/**
 * migrate --material-uses=<file>[,<file>...] (M7 decision 17): the material-use recordings (Graphics/Render/
 * MaterialUseReader.h, format v1) the material steps compare over, for SMigrateContext::MaterialUseFiles. Each name is
 * a path relative to Base (AssetTool's working directory) unless absolute, and must be a file that exists; a name given
 * twice is taken once. False with Error (AssetTool's usage error) for an empty list or name, or a file that is not there.
 * Nothing is read here: the material steps read the recordings (ReadMaterialUses).
 */
[[nodiscard]] FRT_CORE_API bool ParseMaterialUseFiles (
	FStringView Value,
	const std::filesystem::path& Base,
	std::vector<std::filesystem::path>& Out,
	FString& Error);


/**
 * Applies fix-its (CAssetRepairs::GetFixIts, CollectRowPinFixIts) as the problems panel's Repair command does, each group of
 * GroupRepairs as one op of the registry's queue, and waits for them: for a tool host. The report's Planned are Actions with
 * those that belong to the same sets. One that is neither applied nor refused could not be planned, or a file changed under it.
 * Problems: why, and after that what the lifecycle finds once the files are as they are now.
 */
[[nodiscard]] FRT_CORE_API SRepairReport ApplyRepairs (
	CAssetRegistry& Registry,
	std::span<const SLifecycleAction> Actions);


/**
 * new-meta: every path must name a file of a class that gets a meta (an asset or a raw file) with no meta in any spelling,
 * in a mount this registry writes; otherwise nothing is written and Problems say why (errors). Then a meta for each, through
 * RunNow limited to those files with CreateMeta alone, so it gets the derived GUID automatic creation would give it. A file
 * that the lifecycle would rather pair with an orphan meta, or that has a known identity, gets the meta its "create" fix-it
 * offers (the record's GUID for a lost meta, a new identity otherwise): the person asked for a meta.
 */
struct SNewMetasResult
{
	std::vector<FString> Created;        // mount paths of the sources, in the order given
	std::vector<SDiagnostic> Problems;   // refusals (nothing written), and what RunNow reported: warnings of what is Created
	bool bRefused = false;               // a path was refused: nothing was written
};


[[nodiscard]] FRT_CORE_API SNewMetasResult NewMetas (CAssetRegistry& Registry, std::span<const FString> MountPaths);


/**
 * migrate metas (§14.8 step 1): CreateMeta for every file of Mounts that gets a meta and has none, with reproducible GUIDs
 * (MakeCreateMetaGuid over the mount's salt, its folded mount path and its content), so two people who migrate one commit
 * write the same bytes. A file with a meta, broken or not, is skipped and never reminted. When no file of the mounts is
 * left without a meta, the step records itself in Root's Schemas/Migrations.yml (RecordMigration, through Provider's
 * CheckOut). A dry run writes nothing and lists what it would create. Remaining: the files still without a meta (a
 * read-only file, a Git LFS pointer, a file an orphan meta matches, a lost meta: `fix` or `new-meta` settles each), which
 * keep the step unrecorded. A Root whose Schemas/Migrations.yml cannot be read (malformed, or a newer engine's) is refused
 * before anything is planned, a dry run's too: the step could never record itself there (Error says why).
 */
struct SMigrateMetasResult
{
	SRepairReport Report;             // RunNow's: Planned is what was (or, in a dry run, would be) created
	std::vector<FString> Remaining;   // sources still without a meta, in the registry's order
	bool bRecorded = false;           // the step is in Migrations.yml now (also when it already was)
	bool bWasRecorded = false;        // it was before this run
	FString Error;                    // Root's Migrations.yml cannot be read (nothing done), or the record not written
};


[[nodiscard]] FRT_CORE_API SMigrateMetasResult MigrateMetas (
	CAssetRegistry& Registry,
	std::span<const MountId> Mounts,
	const std::filesystem::path& Root,
	IVcsProvider* Provider,
	bool bDryRun);

/**
 * The `metas` step's table entry (SMigrationStep::Run, M7 decision 19): MigrateMetas over Context's registry, own mounts,
 * root and provider, each meta created (or, dry, to create) printed through Context.Output as a line ("  created  <meta>
 * {<guid>}", "  would create ...") and {"kind":"meta"} (path, meta, guid: "random" for a dry run's random GUID, dryRun).
 * Changed: those metas; Refused: the files still without a meta (Remaining); Problems: the lifecycle's, but a dry run's
 * META001s for what it lists; bComplete: none remaining and no Error. Error without a registry.
 */
[[nodiscard]] FRT_CORE_API SMigrateResult RunMigrateMetasStep (const SMigrateContext& Context);

/**
 * resave --metas: each meta of Mounts that parses and is not canonical, as EmitMeta writes it (unknown keys kept), in ops
 * of at most MaxResaveSteps rewrites through the writer of its mount ("resave-metas"). A broken meta is never rewritten
 * (META004: "keep A, alias B" or a hand fix), and a canonical one is not touched, so nothing is checked out for it.
 */
inline constexpr uint32 MaxResaveSteps = 256u;


struct SResaveMetasResult
{
	std::vector<FString> Rewritten;      // the metas' mount paths
	std::vector<FString> Broken;         // left as they are
	std::vector<FString> Newer;          // written by a newer engine (FormatVersion past this build's): left as they are
	uint32 Canonical = 0u;               // already canonical
	std::vector<SDiagnostic> Problems;   // refusals of the writer or the VCS (VCS002)
};


// The ops, without running them: Out's lists say what each meta is. Reads every meta of Mounts that Writer writes.
[[nodiscard]] FRT_CORE_API std::vector<SAssetOp> PlanResaveMetas (
	const CAssetWriter& Writer,
	const CRegistryView& View,
	std::span<const MountId> Mounts,
	SResaveMetasResult& Out);

// Plans, then runs each op through the writer of its mount and rescans what changed (bDryRun: plans only), through the
// resaves' shared run below: writers in the order Mounts names them, the lists sorted by path, and once an op is left
// unfinished in a writer's journal, that writer's other ops are not run (each named in Problems).
[[nodiscard]] FRT_CORE_API SResaveMetasResult ResaveMetas (
	CAssetRegistry& Registry,
	std::span<const MountId> Mounts,
	bool bDryRun);


/**
 * The run both resaves share (resave --metas here, resave --type|--redirected in DocumentWriters.h), so that they keep one
 * writer order and one rule for an unfinished op.
 * - GroupMountsByWriter: each writer of Mounts once, with the mounts it writes (/Project and its plugins share the owner
 *   root's), in the order Mounts first names it, so that the ops run in the same order every time.
 * - RunResaveOps: Writer runs Ops in order. An op that fails leaves nothing written, or what the journal finishes on the
 *   writer's next run; once one is left unfinished in the journal, the rest are not run (the next run rolls that one
 *   forward first, and the rest would be stale behind it or refused for the same cause), each named in Problems as "not
 *   run: N <Noun>s from <path> on". An op's steps are released once it ran.
 */
struct SResaveRun
{
	std::vector<FString> Rewritten;      // the steps of every op that ran
	std::vector<FString> Touched;        // what the registry reads again: Rewritten, and a failed op's steps that changed the disk
	std::vector<SDiagnostic> Problems;   // the writer's and the VCS's refusals, and the ops not run
	bool bAllRan = true;                 // every op ran
};


[[nodiscard]] FRT_CORE_API std::vector<std::pair<CAssetWriter*, std::vector<MountId>>> GroupMountsByWriter (
	CAssetRepairs& Repairs,
	std::span<const MountId> Mounts);
FRT_CORE_API void RunResaveOps (CAssetWriter& Writer, std::span<SAssetOp> Ops, FStringView Noun, SResaveRun& Run);
}
