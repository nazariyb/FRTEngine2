#pragma once

#include <filesystem>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Targets.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"


/**
 * Cook v0 (AssetManager-Design §11.1-§11.3, §11.5; M6 decisions 31-34, 47, 48, M7 decisions 11, 35; pieces I6, I7): one
 * target's loose cook of a project, `<root>/Local/Cooked/<Target>/`:
 *
 *   Content/Chunks/<aa>/<AssetId64>.chunk   one file per cooked asset (Assets/Cook/ChunkWriter.h)
 *   Content/AssetRegistry.bin               the cooked registry (Assets/Catalog/CookedRegistry.h)
 *   Metadata/CookReport.json                the report (Assets/Cook/CookReport.h)
 *   Metadata/CookedSources.txt              the mount paths of every source the cook converted, one per line, sorted by
 *                                           bytes: what the packager (O6a) does not copy raw
 *
 * Everything is written into `<Target>.tmp` and moved into place at the end, so a failed cook leaves the last good one:
 * `<Target>` goes to `<Target>.old`, `<Target>.tmp` to `<Target>`, and `<Target>.old` is deleted; when the second move
 * fails, `<Target>.old` goes back. A cook that ended between the moves (a crash, a restore that failed) leaves the last
 * good cook only in `<Target>.old`: the next cook moves it back before anything else, whether that cook succeeds or not.
 *
 * The cook set (decision 32, §11.1 v1 AllIncluded): every asset record of a kind the cook converts (frt.DataAsset,
 * frt.DataTable and frt.Raw from M6, frt.Material from M7) in the registry's mounts, minus those whose effective cook rule
 * for the target (the rule files and the meta, the target's Targets: blocks applied) is Never or EditorOnly, or
 * DevelopmentOnly without bDevelopmentContent, minus EditorOnly and type-excluded records, minus those whose importer
 * (one this build has) names no build for them: nothing is ever built for them, so nothing is cooked - a `.frtmat.yml`,
 * as Material.Legacy names none since M7's piece C7d, which a migrated root reports as MIG002, a warning that fails no
 * cook (M7 decisions 20 and 35); the report's excluded list says why, and the file ships raw, read by nothing. That is
 * only part of CBuildService::HasBuild false: a record whose importer this build does not have (an unknown name, or a
 * row without an implementation) is not excluded, and its build fails the cook with BUILD001. Minus the target-excluded
 * ones (an importer whose builder needs an RHI, for a target without one). Each is a root whose first instigator is
 * "AllIncluded" ("Always (<rule>)" for a Cook: Always one). The closure (§11.2): every Hard, Soft and Row edge of a cooked
 * asset that is neither EditorOnly nor Build (references under meta::NoCook and EditorOnly fields gather EditorOnly; a
 * material's `base:` is Build) must reach an asset that is cooked, target-excluded or of a kind the packager still copies
 * raw (Texture until M8, Model and Mesh until M9a, InputActionMap and InputAction until theirs: listed `raw` in the
 * report); anything else - an edge that resolves to nothing, a Never/EditorOnly/DevelopmentOnly asset, a kind with no
 * cooked form - is COOK001 with the instigator chain. COOK002: two records of the cook (raw ones included) with one
 * SAssetId64, an alias that is another record's id or names two, two different paths or primary names with one hash and
 * different records, two type names with one hash.
 *
 * Raw records (M7 decision 11): every asset of a raw-copied kind that a cooked asset's Header imports (§11.3's
 * SCookedImport table, read back from its chunk file - so a material built from a legacy file, whose texture edges are
 * Build edges the closure does not follow, is covered too; one rule, no type check), once, by its canonical id, goes into
 * the cooked registry with no chunk, its asset and reflected types, its mount path in NAMES and its own PATHS entry (by
 * the PATHS rule below for its file's path): how a package turns a material's texture id back into the file it ships.
 * They are not cooked: the packager copies their files as before, and CookedSources.txt never lists them. Aliases follow
 * them as they follow cooked assets.
 *
 * PATHS (decision 4: a path resolves in a package as dev's FindByPath resolves it): each cooked record's mount path, unless
 * another live record's path equals it under the portable fold (PATH001 in dev: neither resolves), and each of its
 * FormerPaths that dev resolves to it - no live record is at that path now (a file at an old path takes it over) and, of
 * the records listing it, its file comes first in CompareFileOrder. Moving a file and creating another at its old path is
 * therefore no collision.
 * Failing problems: every error-severity diagnostic of a cooked asset's record (layers 1-2, as `validate --ci` reports
 * them) and every error of RunDataValidators (layer 3, DATA010) whichever record carries it, each with its code and
 * subject. A validator reports a result about several records once, on one of them (DataValidator.h), which may be a
 * record the cook leaves out while the others are cooked, and a result about an id the registry does not hold on none
 * (an empty subject): the cook cannot tell which records a result concerns, so it rules none out. A result's severity is
 * the one `validate` gives it: a `Validation:` list of the rule files of its subject's folder (the project's root for an
 * empty subject) applies, as the registry applies them to layers 1-2.
 *
 * Builds go through Service (the run's CBuildService for the target, EBuildPriority::Cook); a value's stored bytes are
 * copied from the DDC as the service located them. A value that cannot be read or fails its raw hash is a DDC miss: the
 * service rebuilds it (ReportReadFailure) and the copy is tried once more. A build that ran in memory only (a VCS001
 * source, a Transient builder) has nothing in the DDC to cook and fails the cook. A failed build step is BUILD001 (§13.4,
 * an error) with the step's failure text: a builder's (a material whose `base:` names nothing) and one the scheduler fails
 * without running a builder (a cycle of material bases, a `base:` naming a texture, which has no build step until M8), and
 * so is a rebuild after a DDC miss that fails.
 * So is a build that fails now while the service keeps its last good output in service (decision 54: Ensure answers
 * Ready, GetFailure says why): that output no longer matches its source, and a package never ships it. A material's
 * REF007 (info) and MIG002 (warning) fail nothing: only error-severity problems do.
 *
 * Without bKeepGoing the cook stops at the first failure; with it, it lists every failure it can find (problems, closure,
 * builds) and still fails. Either way a failed cook moves nothing into place.
 *
 * Threads: the caller's, which must be the build service's (the pool's owner) thread; the registry's initial scan must be
 * complete. Compiled in every configuration; only dev hosts call it (AssetTool's cook verb, Core-Test).
 */
namespace frt::assets
{
class CAssetRegistry;

inline constexpr FStringLiteral CookedDirectory = "Local/Cooked";
inline constexpr FStringLiteral CookReportFileName = "CookReport.json";
inline constexpr FStringLiteral CookedSourcesFileName = "CookedSources.txt";

// Root/Local/Cooked/<Target>: where a root's cook for Target lives.
[[nodiscard]] FRT_CORE_API std::filesystem::path GetCookedDir (const std::filesystem::path& Root, ETarget Target);

struct SCookOptions
{
	bool bDevelopmentContent = false;   // --development-content: DevelopmentOnly assets are cooked
	bool bKeepGoing = false;            // --keep-going: list every failure, not the first
	bool bDebugNames = true;            // the records' debug names in NAMES (every M6 cook: no shipping cook yet)
	// PATHS' hash function (null: cooked_registry::HashCookedText): a test seam that makes two paths collide (COOK002).
	uint64 (*PathHashForTest) (FStringView MountPath) = nullptr;
	// The cook's directory moves (null: platform::MoveFileNoReplace): a test seam that makes one fail.
	bool (*MoveForTest) (const std::filesystem::path& From, const std::filesystem::path& To, FString* OutError) = nullptr;
};

struct SCookDesc
{
	const CAssetRegistry* Registry = nullptr;   // required; its initial scan complete
	CBuildService* Service = nullptr;           // required; it builds for the cook's target (GetTarget)
	std::filesystem::path OutputDir;            // required: <root>/Local/Cooked/<Target> (GetCookedDir)
	SCookOptions Options;
};

struct SCookResult
{
	bool bSucceeded = false;
	// What failed the cook: COOK001, COOK002, the cooked records' errors, DATA010 errors, failed builds and rebuilds
	// (BUILD001), failed copies and unreadable imports (code 0), an output that could not be written. Every one with
	// bKeepGoing, the first otherwise.
	std::vector<SDiagnostic> Problems;
	SCookReport Report;                  // also on a failure: what was planned (sizes once copied)
	std::vector<FString> CookedSources;  // sorted by bytes
	hash::SContentHash CookId;
	uint64 RegistryBytes = 0u;
	uint64 ChunkFileBytes = 0u;          // every chunk file together
	uint32 RawRecords = 0u;              // the registry's raw records (M7 decision 11)
	uint32 Retried = 0u;                 // copies that met a DDC miss and were rebuilt
	SBuildServiceCounters Builds;        // what the service did during the cook (the difference of its counters)
};

[[nodiscard]] FRT_CORE_API SCookResult RunCook (const SCookDesc& Desc);
}
