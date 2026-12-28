#pragma once

#include "Core.h"
#include "Assets/Meta/Migrations.h"
#include "Containers/String.h"


namespace frt::reflect
{
class CDataTreeEdit;
}


/**
 * `migrate model-materials` (AssetManager-Design §14.3 steps 1-6, §14.8; M9a decision 39; piece T9): a model's
 * `<stem>_mat<N>.frt` documents, which the pre-M9a runtime asked the material library for by name for each Assimp material
 * index N of the model beside them, become what M9a's models understand - each document the override of the model's
 * imported material N: its `base:` names that material (`{ $asset: <model>, sub: "material:<label>", path: <model> }`, the
 * label by GltfLabels' functions over the glTF's JSON, M9a decision 10), and the model's meta lists it in
 * `SubAssets.Remap` (`"<label>": { $asset: <document>, path: <document> }`), which the Model builder alone applies (decision
 * 16). One step of the migrate table (Migrations.h: the `model-materials` step's Run), run per repository root, dev only.
 * The step is available since C9's availability commit, which followed its content commit (M7 decision 19).
 *
 * Per root, nothing is written while:
 * - the root's Schemas/Migrations.yml does not record `material-refs` and `documents.material` (the legacy materials go
 *   first; in a dry run of `migrate --all`, an earlier step that would record them counts, SMigrateContext::DryRunRecorded);
 * - the root holds a Model.Gltf record with a `<stem>_mat<N>.frt` document beside it that is not migrated yet, no
 *   `--material-uses` names a recording, and the root does not record `model-materials` yet: after M9a no runtime asks for a
 *   `_mat<N>` name, so only the uses recorded with the engine the project ran on before M9a say which of those documents a
 *   model used (the refusal names the remedy: record with that engine's `-Assets:RecordMaterialUses=<file>`, or pass this
 *   engine's Core-Test/Assets/Golden/MaterialUses-Demo.txt for a project made from the Demo template);
 * - any call site's comparison differs (below): the whole root aborts (SMigrateResult::Error), printing each difference.
 *
 * Ownership comes from the recordings alone (ReadMaterialUses, format v1), by GUID: a use whose requested path resolved to
 * nothing (GUID `-`) counts for the document now at that path, or at its `.frt` spelling (`X_mat1.frtmat.yml` ->
 * `X_mat1.frt`), when one exists. A document migrates when every recorded use of it is a model call of one model and one
 * Assimp index; a document used by several models, indices, or by a model and standalone code is refused for a person;
 * one used only standalone (Demo's cube_mat0) is left as it is. Refused per file, the root's other files going on: a
 * document or model meta with comments (the canonical writers drop them; the planned bytes are printed for a merge by
 * hand), a model without a meta (its Remap has nowhere to go), a model whose glTF does not parse, a material index with no
 * label (an undeclared, colliding label, or one past Assimp's appended default: S0 request 9), a document with a `base:`
 * of its own or one the model's Remap gives to another document for that label, and a recorded model call site whose
 * requested `_mat<N>` resolves to nothing while its recorded default differs from the model's imported material N (the
 * runtime gave that call a default with a texture override no document held, which v10 would drop): its message says to
 * create the empty document, after which the next run owns it.
 *
 * The comparison, per recorded call site of each document to write: old(N), the recorded default (MakeRecordedDefault,
 * the texture override applied as recorded) overlaid with the document's own keys through the migrations' apply
 * (CMaterialMigrationCompare::ReadDocument), against new(N), the planned document - the document's bytes plus its `base:`,
 * and `albedo.texture` naming the recorded override's texture when the base has no base-colour texture and the document
 * sets none - built through the real pipeline (a transient Material build of the planned bytes, whose `base:` runs the
 * model's Translate step and the Material builder from the intermediate) and read back as the migrations read a built
 * material (ReadMaterialData: its data and present mask, texture ids as their records' mount paths), so this code names no
 * SMaterial member. DiffMaterialFields compares them (M9a decision 61's record); each differing field is printed as
 * `migrate model-materials: <document> (<model> <label>, call site model:<model>#<N>, default <hash>): <key path> was <old>
 * and would be <new>`, the old value in the document form, so writing `<key path>: <old>` into the document makes the next
 * run migrate it (a key the document decides compares equal by construction). The builds run in a build service of the
 * step's own over the run's registry and the machine's DDC; it never appends to the root's BuildState (Local/ is left as
 * it is by every run, a dry run's, a writing run's and an aborted one's alike).
 *
 * The writes, as one journalled op of the root's writer (RunAssetOp: one CheckOut of every file): each document through
 * EmitDocument (its authored keys and `$asset` textures kept, `base:` and the override added), each model meta through
 * EmitMeta with its new Remap entries in Assimp index order; same GUIDs, LF. Then the files are scanned again and the
 * dispatcher records `model-materials`. A document whose `base:` already names its model's label and a Remap entry that
 * already names its document are skipped (no comparison), so a second run writes nothing; a dry run writes nothing,
 * appends nothing to BuildState, and prints the plan and the comparison.
 */
namespace frt::assets
{
struct SArchiveRef;
struct SAssetMeta;

#if FRT_WITH_DEV_TOOLS
[[nodiscard]] FRT_CORE_API SMigrateResult MigrateModelMaterials (const SMigrateContext& Context);

// What a meta has under `SubAssets`, to be changed; an empty map where it has nothing there.
[[nodiscard]] reflect::CDataTreeEdit EditSubAssets (const SAssetMeta& Meta);

/**
 * Gives a material of a model a file of its own: Document gets `base: { $asset: <model>, sub: "material:<label>" }`, so that it
 * looks like the model's material but for what it says itself, and SubAssets, what the model's meta has under that key
 * (EditSubAssets), gets the line of `Remap` for Label, the material's, by which the model uses the file. Either may be null: that half stands already,
 * or its turn comes later. The migration does it with the documents that a project has, and the command "Extract materials"
 * (PlanExtractMaterials) with new ones. False, with the reason: one of the two references cannot be written.
 */
[[nodiscard]] bool ExtractMaterial (
	const SArchiveRef& Material,
	FStringView Label,
	const SArchiveRef& File,
	reflect::CDataTreeEdit* Document,
	reflect::CDataTreeEdit* SubAssets,
	FString& OutError);

/**
 * Core-Test only (decision 39's forced mismatch): from this call every recorded default of the document at
 * MaterialMountPath reads with its Metallic replaced by Metallic, so a call site whose document leaves metallic to the
 * default compares different and aborts the root; an empty path puts the defaults back. Main thread, while no migration
 * runs; never called by engine code.
 */
FRT_CORE_API void SetModelMaterialsRecordedMetallicForTest (FStringView MaterialMountPath, float Metallic);
#endif
}
