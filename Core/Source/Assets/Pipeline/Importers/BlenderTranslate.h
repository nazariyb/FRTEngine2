#pragma once

#include <span>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Containers/String.h"


/**
 * The Model.Blender importer's Translate step (AssetManager-Design §7.12 "Steps and keys"; M9c decisions 25-27, 31, 32): one
 * step, Blender then the shared glTF translation.
 * - **Blender.** The resolved settings' four own fields (frt.BlenderSettings: Scene, Collection, ApplyModifiers,
 *   IncludeHidden, MakeBlenderToolSettings) go into SToolRequest::Settings by name, as their resolved text, and
 *   IBuildContext::RunTool runs the export (S: the stat checks, the mount mapping of every reported path, IMP012 for one in no
 *   mount, the Build:File inputs, the re-check); a failure is RunTool's to report.
 * - **The glTF translation** (TranslateGltf, GltfTranslate.h; decision 26) over the export in memory: the root is the
 *   written `export.gltf` (Assimp opens it as BlenderExportRootName), every other name Assimp opens a file the export wrote
 *   (its buffer), never a pass-through copy. A slot's external image is a pass-through image's source - its mapped mount path
 *   when a record answers it (ResolvePath: a recorded Build:Path input, as Model.Gltf's slot textures are), so its repaint
 *   rebuilds only that texture and exports nothing, and no image at all while no record answers it (as Model.Gltf's slot
 *   with an external image no record answers: the copy is never embedded, since neither the step's key nor the label table
 *   follows a pass-through source's content) - or else an image the export wrote (a packed, generated or composed one) that
 *   is a PNG or a JPEG, whose bytes the slot's model `image:` entry is built from (decision 46); one of another format (a
 *   KTX2) is no image, with one warning, as a glTF's own such image is. So the step writes the values a glTF's Translate
 *   writes: `Intermediate` (FRMI v2) and one `Image:<label>` per such image a built material uses. The early cutoff is at
 *   those values (decision 25): a viewport-only save exports and translates again, and rebuilds nothing downstream.
 * - **The label table**, the value `Labels` (decision 27; ToolLabelIndex.h's ToolLabelsValueName): JSON lines, one object
 *   per line through Text/JsonWriter.h. First `{"kind":"labels","format":1}`; then what DescribeGltfLabels (GltfLabels.h)
 *   declares over the exported JSON with the classification above (a pass-through image: an external image naming its
 *   source's mount path, an edge that resolves once a record answers it; every other PNG or JPEG the export wrote: embedded):
 *   the record's tags (`tag`: MeshCount, MaterialCount, ImageCount, VertexCount, TriangleCount), its sub-entries (`sub`),
 *   edges (`edge`), companions (`companion`) and diagnostics (`diagnostic`); then each reported input once, by mount path,
 *   in mount path order (`input`: whether it exists and whether it is a pass-through image's source, else a Build:File
 *   input). A mount path of the model itself is written relative to it (an edge's target "#<label>", a diagnostic's subject
 *   "" or "#<label>"); every other path - an input, an external image's source - is as the export resolved it, against the
 *   model's folder for Blender's "//" paths, so the label index keys the table by the model's mount path too (the cross-piece
 *   review's labels-1, case-folded) and a moved or renamed `.blend` exports again, but for a rename in letter case alone.
 *   No builder reads it: the build service copies it into the label index at the commit (decision 29), and Model.Blender's
 *   Analyze reads it from there (ReadBlenderLabels).
 *
 * The step's key is the build service's Translate key (its row Translate:Model.Blender, Assets/BuilderVersions.inl, which
 * lists this file, the glTF translation's sources and Text/JsonWriter.*; the source, its mount path, the resolved settings)
 * plus the Tool record (decision 23). Pure: Analyze and its file reads are BlenderImporter.cpp's, in no row. Any thread.
 */
namespace frt::assets
{
// The row and the TranslateBuilder of Model.Blender (Pipeline/ImporterTable.cpp), and the tool it runs (the code list's name).
inline constexpr FStringLiteral BlenderTranslateBuilderName = "Translate:Model.Blender";
inline constexpr FStringLiteral BlenderToolName = "Blender";
// The glTF Blender's export writes (Tools/Blender/frt_export.py: export_format GLTF_SEPARATE, always this name), among the
// result's files, and the name Assimp opens it by: the export's files are its folder's.
inline constexpr FStringLiteral BlenderExportFileName = "export.gltf";
inline constexpr FStringLiteral BlenderExportRootName = "BlenderExport/export.gltf";
// The label table's format (its first line's "format").
inline constexpr uint32 BlenderLabelsFormat = 1u;

/**
 * The request's settings (decision 31): frt.BlenderSettings' own four fields, Scene, Collection, ApplyModifiers and
 * IncludeHidden, in that order, each its resolved text (a field Settings lacks: its default), as frt_export.py takes them
 * (names ignore case, booleans "true"/"false"). The inherited glTF fields are the glTF translation's, never Blender's. A
 * table without them (no settings): none.
 */
[[nodiscard]] FRT_CORE_API std::vector<std::pair<FString, FString>> MakeBlenderToolSettings (
	const SResolvedSettings& Settings);


// One reported input of the label table: its mount path, whether it exists, and whether it is a pass-through image's source
// (a Build:Path input of the step: its content never changes the labels) rather than a Build:File input.
struct SBlenderLabelInput
{
	FString MountPath;
	bool bExists = false;
	bool bPassThrough = false;

	[[nodiscard]] bool operator== (const SBlenderLabelInput&) const = default;
};


/**
 * The label table's bytes (see above) for Described - DescribeGltfLabels' result for the model at ModelMountPath: its Tags,
 * SubEntries, Edges, Companions and Diagnostics; nothing else of it - and Inputs (sorted by mount path, each once). False, with
 * OutError, for a result the table cannot hold: a sub-entry whose type is no registered type, an edge by id or by name.
 */
[[nodiscard]] FRT_CORE_API bool WriteBlenderLabels (
	const SAnalyzeResult& Described,
	std::span<const SBlenderLabelInput> Inputs,
	FStringView ModelMountPath,
	std::vector<uint8>& Out,
	FString& OutError);

/**
 * The label table Bytes holds, for the model at ModelMountPath: its Tags, SubEntries, Edges, Companions and Diagnostics
 * appended to Out (the model's own mount paths made whole again with ModelMountPath; a diagnostic's File left empty, which
 * AnalyzeFile fills), its inputs to OutInputs. False, with OutError, for bytes that are no table of BlenderLabelsFormat: Out
 * and OutInputs are then as they were. Defined in BlenderImporter.cpp: the reader is Analyze's, in no builder row.
 */
[[nodiscard]] FRT_CORE_API bool ReadBlenderLabels (
	std::span<const uint8> Bytes,
	FStringView ModelMountPath,
	SAnalyzeResult& Out,
	std::vector<SBlenderLabelInput>& OutInputs,
	FString* OutError = nullptr);

/**
 * The Translate step's body (IAssetImporter::Translate of Model.Blender): Blender's export of the source, then the glTF
 * translation over it, into Out's `Intermediate`, `Image:<label>` values and `Labels` (see above). Failed when RunTool failed
 * (it reported why, or nothing for a discarded or aborted run, which the build service handles), and after one BUILD001 when
 * the export holds no export.gltf, the translation fails (TranslateGltf's own BUILD001) or the label table cannot be written;
 * Out then holds no value.
 */
[[nodiscard]] FRT_CORE_API EBuildResult TranslateBlender (
	IBuildContext& Context,
	const SResolvedSettings& Settings,
	SBuildOutputs& Out);
}
