#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"


/**
 * Content migrations, per repository (design §14.8): each step its own commit, recorded in that repository's
 * `Schemas/Migrations.yml` (the project's beside its .frtproject, the engine's at the checkout root), so that a project
 * outside the engine knows which of the engine's steps it has had. The file is tool-written and committed:
 *
 *     FormatVersion: 1
 *     Applied:
 *       - metas
 *
 * through the canonical emitter (§3.7), with the step names sorted and nothing else: no dates, users, machines or engine
 * versions, so two people who migrate the same commit write the same bytes and two branches that each add a step merge as
 * text. A step this engine does not know (the file of a newer engine) is kept as it is when the file is written again.
 *
 * Here: the step table, the file's reading and writing, which required steps a root lacks, and the gate's switch.
 * `migrate` runs the steps through the table (SMigrationStep::Run, or each part's SMigrationPart::Run, over an
 * SMigrateContext; M7 decision 19: MetaVerbs.h's MigrateMetas, Meta/MigrateMaterials.h's MigrateMaterialRefs and, as the
 * parts documents.material and documents.input, MigrateDocumentsMaterial and Meta/MigrateInput.h's
 * MigrateDocumentsInput); `validate` reports a root that lacks one as MIG001 (Validation.h). The gate itself is the
 * hosts' (FindMigrationGap, IsMigrationGateOn): CEngine opens a project behind read-only and logs MIG001, the editor
 * alone asks in a dialog (never in a scripted run), the project manager offers the migration, and AssetTool refuses a
 * writing run of every verb but `migrate` with exit code 1.
 */
namespace frt::config
{
class CConfig;
}

namespace frt::json
{
class CJsonObject;
}

namespace frt::assets
{
class CAssetRegistry;
class CAssetWriter;
class CMountTable;
class IVcsProvider;

// "Schemas/Migrations.yml", relative to a repository root, as diagnostics name it (File).
inline constexpr FStringLiteral MigrationsFile = "Schemas/Migrations.yml";
inline constexpr uint32 MigrationsFormatVersion = 1u;

/**
 * Where a step writes what it reports (AssetTool's commandlet context, a test's collector): the same three streams as
 * CCommandletContext - a line for a person (nothing with --json), one JSON record (with --json only), a line on stderr.
 */
class IMigrateOutput
{
public:
	virtual ~IMigrateOutput () = default;
	virtual void Print (FStringView Line) = 0;
	virtual void PrintJson (const json::CJsonObject& Object) = 0;
	virtual void PrintError (FStringView Line) = 0;
};

/**
 * What a step runs over (M7 decision 19), for one repository root: the tool host's registry, opened over the run's own mount
 * set as `migrate` opens it (a writer that repairs; a reader for a dry run), and what it writes through. MaterialUseFiles:
 * `--material-uses=<file>[,<file>...]`, the recordings whose defaults the material steps compare over (decision 17; empty:
 * over SMaterial{} alone, which the output says).
 *
 * DryRunRecorded: in a dry run, the names (GetMigrationRecordedNames) that the steps and parts the dispatcher ran before
 * this one would have recorded, each complete; a dry run records nothing, while a run records each before the next step
 * runs. A step whose precondition is Schemas/Migrations.yml itself (texture-colorspaces refuses a root that does not record
 * material-refs) counts these as recorded, so that `migrate --all --dry-run` previews what the run does. Empty in a run that
 * writes, and for the first step.
 */
struct SMigrateContext
{
	std::filesystem::path Root;                          // the repository root whose Schemas/Migrations.yml records the step
	FStringView RootMountPath;                           // "/Project" or "/Engine"
	bool bEngine = false;                                // the engine's own root (`--engine`)
	const CMountTable* Mounts = nullptr;                 // the run's mount table
	std::span<const MountId> OwnMounts;                  // the run's own mount set: /Project and its plugins, or /Engine
	CAssetRegistry* Registry = nullptr;                  // the run's registry; its live view is Registry->Live()
	IVcsProvider* Provider = nullptr;                    // the root mount's provider (null: None)
	CAssetWriter* Writer = nullptr;                      // the root mount's writer (null: a dry run's reader writes nothing)
	bool bDryRun = false;                                // write nothing; print the plan (and the material steps' comparison)
	std::span<const std::filesystem::path> MaterialUseFiles;
	std::span<const FStringLiteral> DryRunRecorded;      // a dry run: what its earlier steps would have recorded (above)
	IMigrateOutput* Output = nullptr;                    // null: report nothing
	FStringView ProjectSalt;                             // SProjectDescriptor::GetAssetSalt(): what a GUID made for a file of the project is salted with
	std::span<const FStringLiteral> SkipParts;           // the parts RunMigrations does not run (SMigratePlan::RecordedParts)
};

/**
 * One part of a step that migrates per kind, as the dispatcher left it (RunMigrations; a part's own function fills none).
 * Of a part it skipped, since the root records it already, only the names, bSkipped, bComplete and bRecorded say anything.
 */
struct SMigratePartResult
{
	FStringLiteral Name;                 // "material"
	FStringLiteral Recorded;             // "documents.material"
	bool bSkipped = false;               // not run: SMigrateContext::SkipParts names it
	bool bComplete = false;
	bool bRecorded = false;              // it is in Migrations.yml now
	bool bWasRecorded = false;           // it was before this run
	uint32 Changed = 0u;
	uint32 Refused = 0u;
};

/**
 * What a step's run gives back: whether it is complete (recorded, or for a dry run nothing left that would keep it from
 * being recorded), what it wrote (or, dry, would write), and its problems. The dispatcher (MetaVerbs.h's RunMigrations)
 * records a step, or a part, only when it is complete: bComplete, no file in Refused and no Error. That alone decides the
 * record and AssetTool's exit code (0 every step complete, 1 one is not, 2 a usage error, 3 an internal error); Problems
 * are reported and decide neither (the metas step reports the lifecycle's problems over its whole mounts), so a step puts
 * every file it did not migrate in Refused, one whose write or Move the writer or the VCS refused (VCS002) included.
 */
struct SMigrateResult
{
	bool bComplete = false;              // done and recorded; a dry run: it would be
	bool bRecorded = false;              // the step (or each available part) is in Migrations.yml now
	bool bWasRecorded = false;           // it was before this run
	uint32 Changed = 0u;                 // files written (a dry run: to write)
	std::vector<FString> Refused;        // files left as they are, each needing a person (mount paths): not complete
	std::vector<SDiagnostic> Problems;   // why, and what the writer or the VCS refused (VCS002); never the record's judge
	FString Error;                       // nothing done: Migrations.yml unreadable, a comparison difference aborted the root
	std::vector<SMigratePartResult> Parts;   // a step that migrates per kind: each available part, in the table's order
};

/**
 * A part of a step that migrates per kind (M7 decision 19: `documents` has `material` and `input`): the
 * ledger records each available part by its Recorded name ("documents.material"), and GetMissingMigrations asks for each
 * available part's, so a root lacking one is MIG001. Run: the part's function (it may be there while the part is not
 * available yet; null for a dev-only migration in a build without FRT_WITH_DEV_TOOLS); the dispatcher runs each available
 * part of a step in order and records each one that is complete on its own, so one kind left for a person keeps no other
 * kind's record back.
 */
struct SMigrationPart
{
	FStringLiteral Name;        // "material"
	FStringLiteral Recorded;    // "documents.material": the name Schemas/Migrations.yml lists
	FStringLiteral Milestone;   // "M7"
	bool bAvailable = false;
	SMigrateResult (*Run) (const SMigrateContext& Context) = nullptr;
};

/**
 * Every step §14.8 names, in the order `migrate --all` runs them. bAvailable: this engine can run it (and so requires it of
 * every root); the others are named so that `migrate <step>` can say which milestone brings it. Parts: a step that
 * migrates per kind (empty: the step is recorded under its Name). Run: the step's function (null while it is unavailable,
 * for a step with Parts, whose parts carry theirs, and for a dev-only migration in a build without FRT_WITH_DEV_TOOLS,
 * where the hosts' gate reads the table and no AssetTool runs it).
 */
struct SMigrationStep
{
	FStringLiteral Name;
	FStringLiteral Milestone;
	bool bAvailable = false;
	std::span<const SMigrationPart> Parts;
	SMigrateResult (*Run) (const SMigrateContext& Context) = nullptr;
};

[[nodiscard]] FRT_CORE_API std::span<const SMigrationStep> GetMigrationSteps () noexcept;
// The step named Name (ASCII case ignored), or nullptr.
[[nodiscard]] FRT_CORE_API const SMigrationStep* FindMigrationStep (FStringView Name) noexcept;
/**
 * Core-Test only (M7 piece M7a: a fake step table for the dispatch and ledger tests): from this call GetMigrationSteps,
 * FindMigrationStep and GetMissingMigrations answer from Table instead of the engine's table, until a call with an empty
 * span puts the engine's back. Table must outlive its use. Main thread, while nothing else reads the table; never called
 * by engine code, and a child process (AssetTool) always has the engine's table.
 */
FRT_CORE_API void SetMigrationStepsForTest (std::span<const SMigrationStep> Table) noexcept;

// <Root>/Schemas/Migrations.yml.
[[nodiscard]] FRT_CORE_API std::filesystem::path GetMigrationsPath (const std::filesystem::path& Root);

struct SMigrationsFile
{
	bool bExists = false;
	bool bNewerFormat = false;      // its FormatVersion is newer than MigrationsFormatVersion: a newer engine wrote it
	std::vector<FString> Applied;   // as the file lists them, known or not
};

/**
 * Reads Root's file. A missing file is no error: nothing is applied (bExists false). False, with OutError filled (Code
 * MIG001, File MigrationsFile, Line and Column where it has them), when the file cannot be read or is not the format above,
 * a newer engine's FormatVersion included (bNewerFormat: no migration of this engine's brings it up to date).
 */
[[nodiscard]] FRT_CORE_API bool ReadMigrations (const std::filesystem::path& Root, SMigrationsFile& Out, SDiagnostic* OutError = nullptr);

// The file's canonical bytes for Applied (sorted by bytes, duplicates once). False only when the emitter refuses a name.
[[nodiscard]] FRT_CORE_API bool EmitMigrations (std::span<const FString> Applied, FString& Out, SDiagnostic* OutError = nullptr);

// The available steps File lacks, in run order: what makes the root behind the engine (MIG001).
[[nodiscard]] FRT_CORE_API std::vector<FStringLiteral> GetMissingMigrations (const SMigrationsFile& File);

/**
 * Adds Step to Root's file (creating it and Schemas/ when missing) and writes it with platform::WriteFileAtomic, after
 * Provider's CheckOut of an existing file (Perforce keeps it read-only; null: None). Nothing is written when the file
 * already lists Step. The file lies outside every mount, so it is no step of an op (OpJournal.h): a crash before this
 * leaves the root behind, and the step, run again, skips what it did and then records itself. False with OutError.
 */
[[nodiscard]] FRT_CORE_API bool RecordMigration (const std::filesystem::path& Root, FStringView Step, IVcsProvider* Provider,
	FString* OutError = nullptr);

/**
 * Root behind this engine (§14.8): its file is missing, cannot be read, or lacks a step this engine requires. The MIG001
 * the hosts and `validate` report, an error with Subject RootMountPath ("/Project", "/Engine"), File MigrationsFile (Line
 * and Column where the file is malformed), and a message that names the steps and the command that brings it up to date
 * (`FRT.bat assets migrate --all`, with --engine for bEngine). nullopt: Root is up to date.
 *
 * A file a newer engine wrote (SMigrationsFile::bNewerFormat) is MIG001 too, since this engine must not write that root,
 * but the root is ahead, not behind: its message says to open it with a newer engine and names no migration, which
 * could not read the file either, and OutNewerEngine (when given) is set so that a host offers no migration.
 */
[[nodiscard]] FRT_CORE_API std::optional<SDiagnostic> FindMigrationGap (const std::filesystem::path& Root, FStringView RootMountPath,
	bool bEngine, bool* OutNewerEngine = nullptr);

/**
 * The MIG001 gate's switch, [Assets] MigrationGate, MigrationGateDefault when no layer sets it: on, since the engine
 * and both templates commit their Schemas/Migrations.yml (M4). -Assets:MigrationGate=0 turns it off for one run, =1 on.
 * Only the hosts read it: `validate` reports MIG001 either way.
 */
inline constexpr bool MigrationGateDefault = true;
[[nodiscard]] FRT_CORE_API bool IsMigrationGateOn (const config::CConfig& Config);
}
