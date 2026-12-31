#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Meta/LifecycleTypes.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Functional/FunctionRef.h"


/**
 * `validate` (design §13.2, §13.4), in Core so that AssetTool's verb and the editor's Asset problems panel are one
 * implementation over one view (edits [33], [66]): the panel calls RunValidation on a worker, the verb prints it.
 *
 * What it returns, for the mounts and paths asked for:
 *	- every problem the registry holds, whatever its source: Scan (PATH001-003), Rules (RULE001), Unclaimed (RULE002),
 *	  Analyze (REF007, an importer's failure; from M5 the documents' and CSV tables' TYPE001/003/004/005, DATA001-004,
 *	  DATA006-009 and ROW001), Registry (REF001, REF005, REF006; from M5 REF002, REF003, REF004, REF009, DATA005 and NAME001,
 *	  derived again after a snapshot load, never stored in one) and Lifecycle (META001-004, 006, 008, 009, META010 of a
 *	  live owner's ledger, VCS001-004 as the lifecycle's run committed them: a caller wanting those runs
 *	  CAssetRepairs::RunNow first); META002 of a meta whose asset lies somewhere else now says where, and whether the two
 *	  metas have the same settings (FindMovedOrphan);
 *	- the rules only `validate` runs (§13.4 "V"), which read files the registry does not keep:
 *	  META005  a meta that parses but is not canonical (`resave --metas` rewrites it), plus a meta's unknown keys and a
 *	           FormatVersion newer than this engine's, as warnings with no code (§13.4 has none: they fail `--ci`);
 *	  META007  a meta beside a file the rules exclude (a rule file included) or beside one of a class that takes no meta
 *	           (a companion, an unclaimed file);
 *	  a meta's settings that the effective importer has no field for, that are no value of their field, and an
 *	  `Importer:` pin this build does not know (ResolveFile ignores them, so the rules' value stands): warnings, no code;
 *	  RULE003  a primary asset outside every directory that PrimaryAssetTypes gives its type (only with
 *	           SValidateOptions::Rules), a warning;
 *	  NAME002  a file whose name matches no `Validation.Naming` pattern of its asset's type: the deepest rule file that names
 *	           the type decides, then the mount's own, then the engine's (only with SValidateOptions::Rules), a warning;
 *	  NAME003  as information: a former name of a meta that resolves and that no reference in the data uses, so the meta may
 *	           drop it once no code and no save uses it either (one that resolves to nothing is the registry's warning). Not
 *	           with bQuick;
 *	  VCS001   CRLF in a hashed FRT text file the lifecycle does not read: a rule file, a `.yml`, `.frt`, `.csv`, `.ini`,
 *	           `.frtinputmap` or `.frtinputaction` source (metas are the lifecycle's). Not with bQuick, except for Paths;
 *	  VCS003   a pair the VCS tracks differently, one StatusOf per provider over every pair in scope ("commit it"), its
 *	           File the half the VCS does not track (what the problems panel's add command names); in a host that keeps a
 *	           status table (SValidateOptions::PairProblems), what the table found and that alone, and nothing is
 *	           asked;
 *	  MIG001   a repository root of the scope whose Schemas/Migrations.yml lacks a step this engine requires, or an available
 *	           part of one (GetMissingMigrations: documents.material from M7) (with Paths, a root that one of them lies in,
 *	           or whose Schemas/Migrations.yml is staged: StagedMigrationRoots).
 *	  MIG002   a `.frtmat.yml` asset in a repository root whose Schemas/Migrations.yml records documents.material (M7
 *	           decision 20): a legacy material left after `migrate documents` (one merged from an old branch, say), a
 *	           warning whose fix-it is its message's "run FRT.bat assets migrate material-refs, then FRT.bat assets
 *	           migrate documents" ("run FRT.bat assets migrate documents" alone for a file at the legacy header's
 *	           version 4, the only one documents takes; with --engine on /Engine); per file in scope. An unreadable
 *	           Schemas/Migrations.yml records nothing (its MIG001 says why).
 *	  MIG002   since M8 (decision 28), the colour-space pattern: in a repository root whose Schemas/Migrations.yml records
 *	           texture-colorspaces, a material document's texture field (a slot of the GPU scene's, MaterialTextureSlots in
 *	           Meta/MigrateTextures.h: albedo and emissive Srgb, metallic-roughness Linear, normal Normal; occlusion has
 *	           none) whose reference names a texture built in another space than the slot's - the main asset's effective
 *	           ColorSpace (rules plus meta, ResolveTextureSpaces; so only with SValidateOptions::Rules), or the variant's
 *	           space for `sub: "variant:<Space>"` - a warning on the document, FieldPath the field, whose fix-it is its
 *	           message's "run FRT.bat assets migrate texture-colorspaces" (with --engine on /Engine); for a texture of
 *	           another repository root, whose space that root's step decides from its own uses alone, the message names
 *	           that root and says to list the slot's space in the texture's Settings.Variants and claim it with
 *	           `sub: "variant:<Space>"`, or to use a texture of this root. It reads the
 *	           document, so not with bQuick but for Paths. A default-string use is no document's: the GPU scene logs the
 *	           same code once per texture and slot space at run time when a claim's texture is published in another space.
 *	  MIG002   since M9a (decision 42), the `_mat<N>` pattern: in a repository root whose Schemas/Migrations.yml records
 *	           model-materials, a `<stem>_mat<N>.frt` material document gets a warning when a current Model.Gltf sibling
 *	           (`.gltf` or `.glb`) has a SubAssets.Remap map and a label for N (including Assimp's appended default), and
 *	           neither sibling's Remap names the document nor does its base name a sub-asset of either sibling. A root without
 *	           the step gets no warning (MIG001 covers a root behind). The message says to run FRT.bat assets migrate model-materials
 *	           --material-uses=<file> (with --engine on /Engine) to make it an override, or rename it if it is
 *	           standalone. It reads the files, so it is skipped with bQuick except for Paths.
 *	  MIG002   a `.frtinputmap` or `.frtinputaction` asset in a repository root whose Schemas/Migrations.yml records
 *	           documents.input: a version 1 input file left after `migrate documents`, a warning whose fix-it is its
 *	           message's "run FRT.bat assets migrate documents" (with --engine on /Engine), or, when the input document it
 *	           became is beside it, "delete it with its .meta"; per file in scope.
 *	  REF001   a file that a glTF needs beside its own and that is not there (FindMissingCompanions), a warning on the model.
 *	           What references name is the registry's REF001. Not before the first scan is complete.
 *	  META010  a repository root of the scope with mounts whose Safety.IdLedger is on, whose Schemas/Ids.lock.yml lacks
 *	           a live redirect of those mounts (FindIdLedgerGap; `fix` appends), or cannot be read (limited like MIG001);
 *	  a table's meta whose SubAssets.Renamed names a row without its `row:` prefix ("Gold": "GoldPile"): the row would
 *	  keep the id of the label, not of the row (`"row:Gold": "row:GoldPile"`), a warning with no code.
 *	DATA010  what the cross-asset validators report (RunDataValidators, Assets/Validation/DataValidator.h; §6.8 layer 3,
 *	           M6 decision 30), each result with the severity its validator gave and a message that starts with the
 *	           validator's name. A result is about a set of records, reported on one: a whole run takes it when that
 *	           record's mount is in scope, a run limited to paths when one of them lies in that record's repository root
 *	           (MIG001's rule), none with an empty list. A result on a record outside the run's mounts is not listed
 *	           though the cook fails on it, so a validator whose records lie in more than one root reports on the first
 *	           outside /Engine (DataValidator.h). A row's result names its table's file as File. A result about an
 *	           id the view does not hold (no record, so no root of its own) is shown on the root of the scope's /Project,
 *	           else on the scope's root, under the same rule. Validators read the registry only, so bQuick runs them
 *	           too; without the game module none of its validators is registered, so only Core's run.
 *	  DATA010  Input.ActionKinds (Assets/Validation/InputActionKinds.h), a warning per KindOverride of an input map
 *	           document, saying whether it differs from its action's kind or repeats it. Under a validator's rule for a run
 *	           limited to paths; it reads the documents, so not with bQuick but for Paths, and the cook does not run it.
 *
 * Without the game module's types (SValidateOptions::MissingGameModule, a project run whose module is not built or did
 * not load), a document or CSV table whose type is not registered waits for that module (Schemaless | StaleTags): its
 * TYPE001 is not reported, and the scope gets one TYPE001 info instead ("game module not loaded: N documents not
 * checked"), which also says that the project's schema lock (TYPE002, checked by the verb) was not checked. So a fresh
 * clone or an unbuilt module passes `validate --ci` and the pre-commit hook (edit [46]).
 *
 * Each V-only problem carries Subject (the mount path as spelled), File (relative to its owner root) and the rule files'
 * `Validation:` severity for its folder when Rules is given. The list is deduplicated by code and subject, and sorted by
 * subject (portable fold, then bytes), then code. Reads files and asks the providers: run it on a worker.
 */
namespace frt::assets
{
class CMountTable;
class CRegistryView;
class CRulesEngine;
class IVcsProvider;
struct CodeUse_D;   // Assets/Meta/CodeUses.h


struct SValidateOptions
{
	const CMountTable* Mounts = nullptr;   // required: what mount paths are on disk
	const CRulesEngine* Rules = nullptr;   // the Validation: overrides of the V-only rules; null: none
	std::vector<MountId> Scope;            // the mounts validated; empty: every mount
	// Only these mount paths (--staged, or the paths a person named): a problem is in when its subject is at or below one,
	// or is the meta or the source of one. MIG001 is the root's: reported for a root when one of the paths lies in its mounts
	// (an empty list, a commit of code alone, has none). A source file stands here by its absolute path with '/', which is
	// CodeUse_D::File: its uses of FRT_ASSET are in then (and also those of an asset at or below a path). nullopt: everything.
	std::optional<std::vector<FString>> Paths;
	// With Paths (--staged), what a commit stages outside every mount's content: the root mount paths whose own rule file
	// (RulesFile: Config/Assets.yml, the engine's Core/Config/Assets.yml) is staged, which brings in that file's problems
	// (VCS001 for CRLF, the Rules source's RULE001, both named by the mount root); and the root mount path of a mount of
	// each repository root whose Schemas/Migrations.yml is staged, which brings in that root's MIG001.
	std::vector<FString> StagedRuleMounts;
	std::vector<FString> StagedMigrationRoots;
	bool bQuick = false;                                        // no reads of text sources but those in Paths (the lifecycle hashes
																// nothing; the scan still hashes new and changed files)
	std::vector<std::pair<MountId, IVcsProvider*>> Providers;   // VCS003; absent, null or None: no status asked
	// VCS003 as a status table found it (VcsStatusTable_T::GetPairProblems): taken as it is for what is in scope, and no
	// provider is asked. Null: Providers are.
	std::shared_ptr<const std::vector<SDiagnostic>> PairProblems;
	// What the source code names (CodeUses_T::GetSnapshot, or ResolveCodeUses over a scan; dev builds only): REF008, REF010
	// and REF006, whose Subject is the root of the mount of that repository and whose FieldPath is "<file>:<line>:<column>".
	// Null: code is not checked.
	std::shared_ptr<const std::vector<CodeUse_D>> CodeUses;
	// Beside CodeUses, the files and folders that could not be read (CodeUses_T::GetStillUnread, or CodeScan_D::Unread): a
	// warning for each (DescribeUnreadCode). Of a run limited to Paths the caller leaves out what is not its matter.
	std::vector<FString> UnreadCode;
	// The registry has seen every file. Before that nobody can say that a companion is missing (REF001).
	bool bScanComplete = true;
	// The repositories whose journal holds an operation that waits for a person (CAssetRepairs::GetUnfinishedOps), for
	// ListAssetProblems: the lone metas that it left are of one cause. RunValidation does not look at them.
	std::vector<std::filesystem::path> WaitingRoots;
	// A project run without its game module's types: why, as the info line says it ("the game module Demo is not built").
	// Empty: the module's types are registered, or the run has none to miss (--engine).
	FString MissingGameModule;
};


// The TYPE001 info a run without its game module reports once (Subject RootMountPath): N documents not checked, nor the
// project's schema lock.
[[nodiscard]] FRT_CORE_API SDiagnostic MakeMissingGameModuleInfo (
	FStringView RootMountPath,
	FStringView Why,
	uint32 Documents);

FRT_CORE_API void RunValidation (
	const CRegistryView& View,
	const SValidateOptions& Options,
	std::vector<SDiagnostic>& Out);


// The asset of an orphan meta that lies where the asset was before (DescribeMovedOrphan).
struct MovedOrphan_D
{
	SAssetId Asset;
	FString Path;                        // the asset's
	std::optional<bool> bSameSettings;   // HasSameSettings of its meta and the orphan; nullopt: one of them cannot be read
};


// nullopt: no asset of View has the GUID that the meta at MetaPath holds, or its file is beside it. Reads both metas.
[[nodiscard]] FRT_CORE_API std::optional<MovedOrphan_D> FindMovedOrphan (
	const CRegistryView& View,
	const CMountTable& Mounts,
	FStringView MetaPath);


/**
 * REF001 for what no reference names and a glTF needs all the same: a file that its importer reads beside its own and that is
 * not there (ForEachCompanion: its buffers, and images that nothing claims), and an image that is an asset of its own. A warning
 * on the model per file. One that is on the disk and not in View yet is there. A name that an exporter escaped stands for two
 * files, of which one is enough. The companions of other assets are not looked at: a .blend is exported without what it lacks.
 * Costs an asset without companions nothing; asks the disk for what is missing.
 */
FRT_CORE_API void FindMissingCompanions (
	const CRegistryView& View,
	const CMountTable& Mounts,
	std::vector<SDiagnostic>& Out);

// The mount path of the file that Problem, one of FindMissingCompanions, says is not there; empty: Problem is another. Views
// Problem's message.
[[nodiscard]] FRT_CORE_API FStringView GetMissingCompanion (const SDiagnostic& Problem);


/**
 * What nobody can say about who uses the files at Targets: "1 document cannot be read, so what it uses is not known:
 * Chimney.frt" (of many the first three by name). Empty: every document that could refer to one of them has been read. An
 * empty target may lie anywhere. IsLeftOut: the path of a document that does not matter, one that goes too.
 */
[[nodiscard]] FRT_CORE_API FString DescribeUnreadDocuments (
	const CRegistryView& View,
	std::span<const FString> Targets,
	TFunctionRef<bool(FStringView Path)> IsLeftOut);

// Whether Sentence is one of DescribeUnreadDocuments.
[[nodiscard]] FRT_CORE_API bool IsAboutUnreadDocuments (FStringView Sentence);


struct SValidationCounts
{
	uint32 Errors = 0u;
	uint32 Warnings = 0u;
	uint32 Infos = 0u;
};


[[nodiscard]] FRT_CORE_API SValidationCounts CountValidation (std::span<const SDiagnostic> Problems) noexcept;

// `validate`'s verdict: no error; with --ci also no warning (infos are allowed: REF007 stays until M7).
[[nodiscard]] constexpr bool IsValidationClean (const SValidationCounts& Counts, bool bCi) noexcept
{
	return Counts.Errors == 0u && (!bCi || Counts.Warnings == 0u);
}

/**
 * The repairs `fix` and `validate --fix` apply, one list for both (edit [8]): create a meta, restore a verified copy, fix a
 * meta's case, and the deterministic dedupe (which RunLifecycle proposes only while Safety.AutoResolveDuplicates is on).
 * Never a relink of a suggestion (MoveMeta), "keep A, alias B" or a hand re-GUID: those are a person's fix-its, and a
 * non-canonical meta is `resave --metas`'s.
 */
inline constexpr ELifecycleAction SafeFixKinds[] = {
	ELifecycleAction::CreateMeta, ELifecycleAction::RestoreMeta, ELifecycleAction::FixMetaCase,
	ELifecycleAction::ReGuid,
};
}
