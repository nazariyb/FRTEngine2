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
 * Cook v0 (AssetManager-Design §11.1-§11.3, §11.5; M6 decisions 31-34, 47, 48, M7 decisions 11, 35, M8 decisions 23, 29,
 * M9a decision 38; pieces I6, I7, I8, I9): one target's loose cook of a project, `<root>/Local/Cooked/<Target>/`:
 *
 *   Content/Chunks/<aa>/<AssetId64>.chunk   one file per cooked asset, a cooked sub-asset's its own (Assets/Cook/ChunkWriter.h)
 *   Content/AssetRegistry.bin               the cooked registry (Assets/Catalog/CookedRegistry.h)
 *   Metadata/CookReport.json                the report (Assets/Cook/CookReport.h)
 *   Metadata/CookedSources.txt              the mount paths of every file whose main asset the cook converted or the
 *                                           target excludes (below), of each such file's companions (the files its
 *                                           importer reads besides it, which its record names: a glTF's .bin buffers,
 *                                           an image no importer claims; M9a decision 38), and of every version 1
 *                                           input file the cook leaves out (below), one per line, sorted by bytes: what
 *                                           the packager (O6a) does not copy raw. A sub-asset lists no file of its own:
 *                                           any other file whose main asset is left out ships, whatever is cooked from
 *                                           it
 *
 * Everything is written into `<Target>.tmp` and moved into place at the end, so a failed cook leaves the last good one:
 * `<Target>` goes to `<Target>.old`, `<Target>.tmp` to `<Target>`, and `<Target>.old` is deleted; when the second move
 * fails, `<Target>.old` goes back. A cook that ended between the moves (a crash, a restore that failed) leaves the last
 * good cook only in `<Target>.old`: the next cook moves it back before anything else, whether that cook succeeds or not.
 *
 * The cook set (decision 32, §11.1 v1 AllIncluded): every asset record of a kind the cook converts (frt.DataAsset,
 * frt.DataTable and frt.Raw from M6, frt.Material from M7, frt.Texture from M8, frt.Model and frt.Mesh from M9a,
 * frt.InputActionMap and frt.InputAction from M10) in the registry's mounts, and every sub-asset of such a kind whose
 * importer names a build for it (M8 decision 29: a texture's `variant:<Space>` sub-assets; M9a decision 38: a model's
 * `mesh:#flat` and the `material:` entries Assimp imports, a remapped one included), each with its own build step, chunk file, record and PATHS entries - a sub-asset follows its
 * file's cook rule and flags; one nothing builds (a glTF's external `image:` entries and the embedded ones no built material
 * uses or that are no PNG or JPEG, its glTF-native `mesh:<name>` entries, and a glTF material Assimp does not import, which Analyze flags NoBuild) is no
 * member of the set - an embedded image a built material uses has a Texture build since M9c (decisions 45, 49) and is one,
 * with its own chunk file and a PATHS entry `file#image:<label>`. Minus those whose effective cook
 * rule for the target (the rule files and the meta, the target's Targets: blocks applied) is Never or EditorOnly, or DevelopmentOnly without bDevelopmentContent, minus EditorOnly and type-excluded
 * records, minus the main assets whose importer (one this build has) names no build for them: nothing is ever built for
 * them, so nothing is cooked - a `.frtmat.yml`, as Material.Legacy names none since M7's piece C7d, and a version 1 input
 * file (`.frtinputmap`, `.frtinputaction`), as Input.Legacy names none, which a migrated root reports as MIG002, a warning
 * that fails no cook (M7 decisions 20 and 35); the report's excluded list says why. A version 1 map beside the document it
 * became does fail it, through the document: both have one primary name, an error of each (NAME001) until the old file is
 * deleted. The `.frtmat.yml` ships raw, read by nothing; an input file ships in no form, whatever leaves it out:
 * CookedSources.txt lists it, since the document it became is what a package reads. A record whose importer this build does not have (an unknown name, or a row without an
 * implementation) is not excluded, and its build fails the cook with BUILD001. Minus the target-excluded ones (§11.1: an
 * importer whose builder needs an RHI, for a target without one - every texture and variant for Win64-Headless, M8
 * decision 29), whose files CookedSources.txt lists when the main asset is one of them, since the target needs them in no
 * form (a Win64-Headless package ships no image, M8 decision 34). Those two exclusions are CBuildService::HasBuild false
 * over the same record. Each
 * member is a root whose first instigator is "AllIncluded" ("Always (<rule>)" for a Cook: Always one). The closure
 * (§11.2): every Hard, Soft and Row edge of a cooked asset that is neither EditorOnly nor Build (references under
 * meta::NoCook and EditorOnly fields gather EditorOnly; a material's `base:` is Build) must reach an asset that is cooked or
 * target-excluded - an edge to a sub-asset of a cooked kind needs that sub-asset itself cooked or target-excluded, and a
 * row edge its table; anything else - an edge that resolves to nothing, a
 * Never/EditorOnly/DevelopmentOnly asset, a kind with no cooked form, a sub-asset nothing builds - is COOK001 with the
 * instigator chain and why: a glTF's external `image:` entry names the image file to reference (its texture record; M9a
 * decision 14, M9c decision 48), an embedded one that no built material uses or that is no PNG or JPEG says so, a
 * glTF-native `mesh:<name>` entry is built only under `Hierarchy: Preserve` (decision 9), a glTF material Assimp does not
 * import is used by no mesh Assimp imports (decision 10; from its own file too, a `SubAssets.Remap` naming it). An edge
 * inside its own file is not judged (a sibling is cooked with its file), but a Hard one whose target is cooked is a hard
 * dependency of the cooked registry all the same (the G1 amendment): a glTF record's Hard edges to its `mesh:#flat`, to
 * each material Assimp imports and to `material:#default`, and a Remap edge in an imported material's place, so a
 * package's closure (HARDDEPS) pins what the Model builder imports, as the dev catalog's does; a Remap of the mesh or of a
 * material Assimp does not import is Declared alone and pins nothing. An edge a cooked sub-asset declares (a model's
 * `material:` sub-asset's Remap edge) is judged once, on that sub-asset, though the file's main asset, whose dependencies
 * are every edge of its file, holds it among its hard dependencies. A cooked
 * asset's Header may import what no edge of its own reaches: a material imports the textures its `base:` gives it (the
 * Material builder merges the base's surviving imports into its output's), over a Build edge to the base alone. Each
 * such import of a cooked kind is judged as an edge is - cooked or target-excluded, else COOK001 on the importer naming
 * it and why it is not cooked - since a package would otherwise hold an import of an id its cooked registry lacks. An
 * import that some edge of the asset reaches stays the closure's (an EditorOnly one, a meta::NoCook field's reference, is
 * imported and on purpose never required cooked). An import inside the importer's own file (a zero GUID: a model's
 * imports of its mesh and materials), which the closure does not judge, is judged so whether an edge reaches it or not
 * (only a NoBuild material a Remap names stays the closure's): a sibling must be cooked itself, and one the registry does
 * not hold (Types.Exclude [frt.Mesh] drops a model's mesh, which its Model builder still imports) is COOK001 too.
 * COOK002: two records of the cook with one SAssetId64, a live alias (one a meta or a row's pin gives; never the id ledger's
 * history, which a live one overrides) that is another record's id or names two, two different paths or primary names with one
 * hash and different records, two type names or two bundle names with one hash. The id that a renamed sub-asset's label gives
 * is no such alias where another sub-asset of its file has it (renames that follow each other): it is that one's, as in dev.
 *
 * What a package answers of its assets comes from the same registry view as the cook set, by the functions the dev catalog
 * asks: the queries' tables are BuildCatalogView's, a primary asset's name GetPrimaryName's with the former names that lead to
 * it in dev, and a bundle's members its direct ones that are in the cook set (the log says each one that is not). A record
 * whose computed tags are still pending would be cooked with those keys absent, so it fails the cook, named: whoever cooks
 * waits first (CAssetRegistry::WaitUntilSettled). What was written is mounted before it is moved into place, as the package's
 * start will mount it, so LOAD005 is the cook's failure and not the package's.
 *
 * PATHS (none with Cook.PathLookup: false; decision 4: a path resolves in a package as dev's FindByPath resolves it): each
 * cooked record's mount path, unless another live record's path equals it under the portable fold (PATH001 in dev: neither
 * resolves), and each of its FormerPaths that dev resolves to it - no live record is at that path now (a file at an old
 * path takes it over) and, of the records listing it, its file comes first in CompareFileOrder. Moving a file and creating
 * another at its old path is therefore no collision. A cooked sub-asset's are its file's paths by the same rules, each with
 * "#<label>" (M8 decision 29: `file#variant:Linear`), as dev splits a sub-asset's path at its '#'. A package finds it by the
 * id its label gives first, so two labels of a file that differ only in case need no entry, get none, and are no COOK002. A
 * label gets none either when it equals, but for the case, the one that a sub-asset which does not ship had before a rename: the
 * package would answer that one with the wrong sub-asset. A sub-asset without its entry resolves in a package only by its label
 * as written, a renamed one only by the label it had before; the cook logs those labels, one line a file.
 * Failing problems: every error-severity diagnostic of a cooked asset's record (layers 1-2, as `validate --ci` reports
 * them) and every error of RunDataValidators (layer 3, DATA010) whichever record carries it, each with its code and
 * subject. A validator reports a result about several records once, on one of them (DataValidator.h), which may be a
 * record the cook leaves out while the others are cooked, and a result about an id the registry does not hold on none
 * (an empty subject): the cook cannot tell which records a result concerns, so it rules none out. A result's severity is
 * the one `validate` gives it: a `Validation:` list of the rule files of its subject's folder (the project's root for an
 * empty subject) applies, as the registry applies them to layers 1-2.
 *
 * What the source code of the registry's owner names, the project's or the engine's (GetCodeFolders, ScanCodeFiles,
 * CheckCodeUse), fails the cook where the package could not resolve it, whatever `Validation:` says: an FRT_ASSET that leads
 * to nothing (REF008), and with Cook.PathLookup: false one that has a path alone (REF010). So does a source file that cannot
 * be read.
 *
 * Builds go through Service (the run's CBuildService for the target, EBuildPriority::Cook); a value's stored bytes are
 * copied from the DDC as the service located them. A value that cannot be read or fails its raw hash is a DDC miss: the
 * service rebuilds it (ReportReadFailure) and the copy is tried once more. A build that ran in memory only (a VCS001
 * source, a Transient builder) has nothing in the DDC to cook and fails the cook. A failed build step is BUILD001 (§13.4,
 * an error) with the step's failure text: a builder's (a material whose `base:` names nothing, or names a texture, whose
 * bulk-bearing Header the Material builder refuses since M8: M8 decision 47; a texture whose image does not decode; a
 * model whose Translate fails, M9a, and with it every step of its file) and
 * one the scheduler fails without running a builder (a cycle of material bases), and so is a rebuild after a DDC miss
 * that fails.
 * So is a build that fails now while the service keeps its last good output in service (decision 54: Ensure answers
 * Ready, GetFailure says why): that output no longer matches its source, and a package never ships it. A material's
 * REF007 (info) and MIG002 (warning) fail nothing: only error-severity problems do.
 *
 * Without bKeepGoing the cook stops at the first failure; with it, it lists every failure it can find (problems, closure,
 * builds) and still fails. Either way a failed cook moves nothing into place.
 *
 * The result carries what the build service did during the cook (the difference of its counters: Translated, its importer
 * Translate runs, M9a decision 12) and the Assimp imports meanwhile (Imports): a cook from an empty DDC translates and
 * imports each cooked glTF record exactly once (decision 38).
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
	uint64 (*PathHashForTest)(FStringView MountPath) = nullptr;
	// The cook's directory moves (null: platform::MoveFolderNoReplace): a test seam that makes one fail.
	bool (*MoveForTest)(
		const std::filesystem::path& From,
		const std::filesystem::path& To,
		FString* OutError) = nullptr;
	// How long the cook waits for its builds (step 6) and for a rebuild after a DDC miss, each wait on its own; negative: as
	// long as they take (the tools). A test bounds its cooks (M9a decision 57): a step still building when the wait ends is
	// BUILD001 ("it did not finish"), a rebuild that did not finish fails as a failed one does.
	double BuildWaitSeconds = -1.0;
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
	SCookReport Report;                   // also on a failure: what was planned (sizes once copied)
	std::vector<FString> CookedSources;   // what CookedSources.txt lists, sorted by bytes
	hash::SContentHash CookId;
	uint64 RegistryBytes = 0u;
	uint64 ChunkFileBytes = 0u;     // every chunk file together
	uint32 Retried = 0u;            // copies that met a DDC miss and were rebuilt
	SBuildServiceCounters Builds;   // what the service did during the cook (the difference of its counters; Translated its Translate runs)
	// M9a decision 38: the Assimp imports during the cook (GetModelImportsCount's difference, Assets/Types/MeshTypes.h): the
	// process-wide count, so it holds what any thread imported meanwhile. A cook from an empty DDC imports each cooked glTF
	// record once, and a warm one none.
	uint64 Imports = 0u;
};


[[nodiscard]] FRT_CORE_API SCookResult RunCook (const SCookDesc& Desc);
}
