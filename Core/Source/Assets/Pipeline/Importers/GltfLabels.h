#pragma once

#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/Builders/TranslatedImage.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Functional/FunctionRef.h"
#include "Reflect/TypeDesc.h"


// cgltf's document types; cgltf.h itself stays inside Core's .cpp files (GltfLabels.cpp includes it).
struct cgltf_data;
struct cgltf_image;
struct cgltf_material;


/**
 * The labels of a glTF's sub-assets and Assimp's material order (AssetManager-Design §3.2, §4.3, §14.3 step 2; M9a decisions
 * 9, 10; piece S0b, complete): the one place the `Model.Gltf` importer's Analyze, its Translate step, the `model-materials`
 * migration and MIG002's static check get a label from - no other label or material-order function exists (§16.1 item 6).
 *
 * Labels (§3.2): "kind:<name>" for a named object (its JSON name, escapes decoded), "kind:#<index>" for an unnamed one, and
 * "#2", "#3" appended to the second and third use of one label in document order; SubIds are MakeSubId of the label. Two
 * more labels are reserved and declared first, for every glTF (decisions 9, 10): FlatMeshLabel, the one flattened mesh
 * under `Hierarchy: Flatten`, and DefaultMaterialLabel, the default material Assimp's glTF importer appends after the
 * imported ones. A glTF object whose label equals one of them gets CLabelMaker's collision error (its `#`-word cannot
 * collide with the `#<index>` label of an unnamed object).
 *
 * A label is declared - Analyze gives it a sub-entry - only when no earlier label of the file has its SubId; a later
 * object with that SubId gets the collision error and no sub-entry. Its label text is then another object's: a glTF
 * material named "#default" has the reserved entry's, and of materials named "a", "a", "a#2" the third has the second's
 * ("material:a#2"). Such a material has no sub-asset, so the single-label functions below give it no label (empty): a
 * caller that matched by text would take another entry's sub-asset for it. Translate refuses (BUILD001) an import of a
 * material with no label; the migration and MIG002 skip one.
 *
 * Assimp's material index is not the glTF document's (decision 10): Assimp's glTF2 importer numbers materials in the order
 * it first retrieves them (LazyDict::Retrieve, glTF2Asset.inl), and Asset::Load retrieves the default scene (`scene`, else
 * scene 0) and its nodes depth first, each node once, a node's children before its own mesh, each mesh once with its
 * primitives' materials in order; then every skin's joints and every animation channel's target node, in document order
 * (node retrievals, which retrieve their meshes the same way). A glTF material none of those reaches is not imported.
 * GltfAssimpMaterialOrder replays it on the JSON.
 *
 * M9c (decisions 26, 45, 46; piece G): the glTF's labels, its record's declarations and its builds are shared by the two
 * model importers - `Model.Gltf` and `Model.Blender`, whose Translate exports a glTF - so this file also holds
 * DescribeGltfLabels (what Analyze declares, over a resolver of the URIs' files: Model.Gltf's file probes, the Blender
 * export's mount paths), GetGltfBuilds (the builds of such a record), and the replays of what Assimp does with images:
 * which image each of a material's texture slots reads (GltfMaterialSlotImages), which images a built material uses and
 * the colour space of each one's first use (GltfUsedImages), and the order of Assimp's embedded textures `*<n>`
 * (GltfAssimpEmbeddedImageOrder). An `image:` entry whose image is embedded (IsGltfImageEmbedded and a PNG or a JPEG,
 * IsGltfImageDecodable, or the resolver's answer for a file the export wrote) and which a built material uses is flagged
 * ERecordFlags::Embedded: the Translate step
 * writes its bytes as the value `Image:<label>` (TranslateGltf, GltfTranslate.h) and GetGltfBuilds names a Texture build
 * for it.
 *
 * Dev pipeline only (never in a runtime path): a builder source of the Translate:Model.Gltf row (decision 48), so pure:
 * no file access, no global state, no iteration of a hash table (DescribeGltfLabels' file questions are its resolver's).
 * Any thread.
 */
namespace frt::assets
{
inline constexpr FStringLiteral FlatMeshLabel = "mesh:#flat";
inline constexpr FStringLiteral DefaultMaterialLabel = "material:#default";

/**
 * A glTF JSON string (a name or a URI as cgltf keeps it: as written) with its escapes decoded: "é", "\/" and the rest.
 * Not cgltf_decode_string, which turns every \uXXXX into UTF-8 on its own: an escaped surrogate pair (how Python's
 * json.dumps writes U+1F600) would become CESU-8 - invalid UTF-8 whose label and SubId differ from the same name written
 * unescaped, and a URI that no longer names the file Assimp's JSON reader opens. Here a high surrogate followed by an
 * escaped low one is one 4-byte sequence; a lone surrogate (or a malformed escape) becomes U+FFFD and sets bOutReplaced.
 * Raw null: empty.
 */
[[nodiscard]] FRT_CORE_API FString DecodeGltfJsonString (const char* Raw, bool& bOutReplaced);


// A glTF material's label (the label rule above) and whether Analyze declares it (see above: false when an earlier label of
// the file has its SubId, so Label is another entry's and the material has no sub-asset).
struct SGltfMaterialLabel
{
	FString Label;
	bool bDeclared = false;
};


/**
 * Every glTF material's label in document order (index = glTF material index), as Analyze gives them, and whether Analyze
 * declares each: its declarations replayed in its order (the reserved labels, every mesh's, then every material's) through
 * the same CLabelSet rules.
 */
[[nodiscard]] FRT_CORE_API std::vector<SGltfMaterialLabel> GltfMaterialLabels (const cgltf_data& Data);
// The label of glTF material GltfIndex when Analyze declares it; empty when it does not (its label is another entry's) and
// past the document's materials.
[[nodiscard]] FRT_CORE_API FString GltfMaterialLabel (const cgltf_data& Data, uint32 GltfIndex);

/**
 * For each Assimp material index below the imported count, the glTF material it is (see the replay above): Order[N] is the
 * glTF index of Assimp's material N. Order.size() is the number Assimp imports; Assimp's default material is index
 * Order.size().
 */
[[nodiscard]] FRT_CORE_API std::vector<uint32> GltfAssimpMaterialOrder (const cgltf_data& Data);

/**
 * The label of Assimp's material AssimpIndex: GltfMaterialLabel(Data, Order[AssimpIndex]) below Order.size() (empty for a
 * glTF material Analyze declares no sub-entry for), DefaultMaterialLabel at Order.size(), empty past it. Order is
 * GltfAssimpMaterialOrder(Data).
 */
[[nodiscard]] FRT_CORE_API FString GltfMaterialLabelOfAssimpIndex (
	const cgltf_data& Data,
	std::span<const uint32> Order,
	uint32 AssimpIndex);

// An image's label and whether Analyze declares it: the same pair as a material's.
using SGltfImageLabel = SGltfMaterialLabel;

/**
 * Every glTF image's label in document order (index = glTF image index), as Analyze gives them, and whether Analyze declares
 * each: GltfMaterialLabels' replay of its declarations continued over the images, which it declares last.
 */
[[nodiscard]] FRT_CORE_API std::vector<SGltfImageLabel> GltfImageLabels (const cgltf_data& Data);

/**
 * Whether Assimp's glTF importer holds the bytes of Image itself, so that its scene has it as an embedded texture `*<n>`
 * and a slot naming it holds no file (M9c decisions 45, 46): an image with a `uri` that is a `data:` URI whose parameters
 * name `base64` and whose payload has at least 4 characters (glTF2Asset.inl's Image::Read over ParseDataURI and
 * Base64::Decode, which decodes fewer to nothing), or one with no `uri` and a buffer view. Any other `data:` URI gives Assimp
 * no bytes and no file: its slot has no texture.
 */
[[nodiscard]] FRT_CORE_API bool IsGltfImageEmbedded (const cgltf_image& Image);

/**
 * Whether an embedded Image is one the Texture builder decodes, a PNG or a JPEG (decision 46: "the image's bytes as stored
 * (a PNG or JPEG)"), by its media type: a `data:` URI's (`data:image/png;base64,...`) or a buffer view image's `mimeType`,
 * `image/png` or `image/jpeg` under the ASCII case fold. Another one (`image/ktx2` through KHR_texture_basisu, `image/webp`)
 * is no Embedded entry and gets no value, so its slot has no texture, as before M9c, rather than a Texture build that fails.
 */
[[nodiscard]] FRT_CORE_API bool IsGltfImageDecodable (const cgltf_image& Image);

/**
 * The image each texture slot of the glTF material Material reads, in EModelMaterialSlot order (null: none), as Assimp's
 * glTF importer fills the slots ConvertMaterial reads (glTF2Importer.cpp's ImportMaterial; ModelKernel.cpp's candidates):
 * base colour `pbrMetallicRoughness.baseColorTexture`, else - KHR_materials_pbrSpecularGlossiness used by the file and on
 * the material, KHR_materials_specular not - its `diffuseTexture`; normal, metallic-roughness, emissive and occlusion their
 * own. A texture's image is its KHR_texture_basisu source when the file uses that extension and the texture names one,
 * else its `source`.
 */
FRT_CORE_API void GltfMaterialSlotImages (
	const cgltf_data& Data,
	const cgltf_material& Material,
	const cgltf_image* (&Out)[ModelMaterialSlotCount]);


/**
 * One image a built material uses (decisions 45, 46): an image a texture slot of a material Assimp imports reads
 * (GltfMaterialSlotImages over Assimp's order), whose label - and whose material's - Analyze declares. Space is the
 * colour space of its first use, in Assimp's material order and then the slot order (base colour and emissive Srgb,
 * normal Normal, metallic-roughness and occlusion Linear); bOtherSpace is set when a later use is in another space.
 */
struct SGltfUsedImage
{
	uint32 Image = 0u;   // its glTF index
	FString Label;       // its sub-asset label, "image:<name>"
	ETranslatedImageSpace Space = ETranslatedImageSpace::Srgb;
	bool bOtherSpace = false;
};


// The images the built materials use (see SGltfUsedImage), each once, in glTF image index order. Order is
// GltfAssimpMaterialOrder(Data).
[[nodiscard]] FRT_CORE_API std::vector<SGltfUsedImage> GltfUsedImages (
	const cgltf_data& Data,
	std::span<const uint32> Order);

// The colour space a texture slot (EModelMaterialSlot) builds its image in: the GPU scene's claims (M8 decision 10), and
// Linear for occlusion.
[[nodiscard]] FRT_CORE_API ETranslatedImageSpace GetGltfSlotSpace (EModelMaterialSlot Slot) noexcept;

/**
 * Assimp's embedded textures in its scene's order: Result[N] is the glTF index of the image Assimp names `*N`. Assimp's
 * glTF importer numbers the images it holds bytes of (IsGltfImageEmbedded) in the order it first retrieves them, and it
 * retrieves an image only through a material's texture as it reads the material (glTF2Asset.inl's Material::Read, in
 * Assimp's material order, Order = GltfAssimpMaterialOrder(Data)): `pbrMetallicRoughness`' baseColorTexture and
 * metallicRoughnessTexture, normalTexture, occlusionTexture, emissiveTexture, then the textures of the extensions the file
 * uses, in this order: KHR_materials_pbrSpecularGlossiness (diffuse, specularGlossiness), KHR_materials_specular (specular,
 * specularColor), KHR_materials_sheen (sheenColor, sheenRoughness), KHR_materials_clearcoat (clearcoat,
 * clearcoatRoughness, clearcoatNormal), KHR_materials_transmission, KHR_materials_volume (thickness) and
 * KHR_materials_anisotropy; a texture once, its `source` and then, the file using KHR_texture_basisu, that source.
 */
[[nodiscard]] FRT_CORE_API std::vector<uint32> GltfAssimpEmbeddedImageOrder (
	const cgltf_data& Data,
	std::span<const uint32> Order);


/**
 * What a buffer's or an image's URI names, as a label resolver answers it (DescribeGltfLabels): the mount path a model's
 * importer reads it from (Picked), the other spelling of it a later read may take (Other: a glTF URI whose escapes decode
 * to another path), or - an image only - bEmbedded: the resolver holds the image's bytes itself (a file a Blender export
 * wrote), so it is embedded in the model like a `data:` URI. Nothing: the URI names no file (a warning the resolver
 * gave).
 */
struct SGltfUriPaths
{
	std::optional<FString> Picked;
	std::optional<FString> Other;
	bool bEmbedded = false;
};


/**
 * What DescribeGltfLabels asks about the files a glTF names, the one thing that differs between its callers (decision 26):
 * Model.Gltf's Analyze answers with its file probes beside the analyzed file, the Blender Translate with the export's
 * written files and the mount paths of its pass-through images.
 */
struct SGltfLabelResolver
{
	// The model: its diagnostics' Subject and File, and the path of the record's edges to its own sub-assets.
	const SAnalyzeInput& Input;
	// The files URI names (its JSON escapes decoded; never a `data:` URI), FieldPath where the glTF writes it; bImage for an
	// image's URI (else a buffer's). A URI that names no file is a warning the resolver adds to Out at FieldPath.
	TFunctionRef<SGltfUriPaths(FStringView Uri, FStringView FieldPath, bool bImage, SAnalyzeResult& Out)> ResolveUri;
	// Whether an available importer claims the file at MountPath, so that it is an asset of its own (a texture's record):
	// an edge's target, never a companion.
	TFunctionRef<bool(FStringView MountPath)> IsClaimed;
};


/**
 * What a glTF's record declares (Model.Gltf's Analyze, §7.11; M9a decisions 9, 10, 21; M9c decisions 26, 45), from its
 * parsed JSON Data alone: first the sub-entries of what the Translate step builds - mesh:#flat (frt.Mesh) and
 * material:#default (frt.Material) - then the glTF-native ones: mesh: (frt.Mesh, with VertexCount and TriangleCount),
 * material: (frt.Material; NoBuild when Assimp's retrieval order does not reach it) and image: (frt.Texture; Embedded when
 * it is embedded and a built material uses it, decision 45). An external image whose file an importer claims is a
 * Build | Path | Declared edge from its sub-entry to that file; a file with no record of its own (a buffer, an image no
 * importer claims) is a companion; both spellings of an escaped URI as SGltfUriPaths says (GltfImporter.cpp's ResolveUri).
 * Then the record's Hard | Declared edges to its own mesh:#flat, to each material Assimp imports in Assimp's order and to
 * material:#default (AddOwnSubAssetEdge), and its tags MeshCount, MaterialCount, ImageCount, VertexCount (summed over
 * distinct POSITION accessors) and TriangleCount. Every question about a file is Resolver's; nothing here reads one.
 */
FRT_CORE_API void DescribeGltfLabels (const cgltf_data& Data, const SGltfLabelResolver& Resolver, SAnalyzeResult& Out);

/**
 * The builds of a glTF record (M9a decisions 9, 10, 17; M9c decision 45), for Model.Gltf and Model.Blender alike: Model for
 * the record, Mesh for its `mesh:#flat`, Material for `material:#default` and every `material:` entry Assimp imports (not
 * NoBuild), Texture for every `image:` entry flagged Embedded; none for any other `image:` entry (an external one names its
 * file, which has a texture record of its own; an embedded one no built material uses has no value to build from), for
 * glTF-native `mesh:` ones (`Hierarchy: Preserve`) and for a NoBuild material. Analysis is the record as the registry holds
 * it (labels, ids, types, flags): the flags are how the record says which.
 */
FRT_CORE_API void GetGltfBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out);
}


namespace frt::assets::importers
{
/**
 * The label rule and the declaration rule of one file's labels, with no output (see above): Next makes an object's label,
 * counting its uses; Claim declares a label unless an earlier label of the set has its SubId. CLabelMaker declares an
 * Analyze's labels through one, and GltfMaterialLabels replays the glTF Analyze's declarations through another, so both
 * decide alike. Internal to Core.
 */
class CLabelSet
{
public:
	// The label of the object Index of Kind named Name (decoded; empty: unnamed): "kind:<name>" or "kind:#<index>", then
	// "#<n>" for its n-th use in this set.
	[[nodiscard]] FString Next (FStringView Kind, FStringView Name, uint64 Index);
	// Declares Label, whose SubId (MakeSubId(Label)) is SubId: null when no earlier label of the set has that SubId (Label is
	// declared), else that earlier label (Label is not).
	[[nodiscard]] const FString* Claim (const FString& Label, uint64 SubId);

private:
	TStringMap<uint32> Uses;
	std::unordered_map<uint64, FString> Labels;
};


/**
 * The labels of one file's imported objects as an Analyze declares them, in the order it declares them (see the label rule
 * above): Add makes an object's label and its sub-entry; AddReserved declares FlatMeshLabel or DefaultMaterialLabel. Two
 * labels of one file with the same SubId are an import error (a diagnostic about the file), and the later object gets no
 * sub-entry. Internal to Core (the importers' Analyze).
 */
class CLabelMaker
{
public:
	CLabelMaker (const SAnalyzeInput& InInput, SAnalyzeResult& InResult)
		: In(InInput)
		, Out(InResult)
	{}

	// The new sub-entry of the object Index of Kind named Name (decoded; empty: unnamed), or nullptr when its SubId collides.
	SSubEntryDecl* Add (FStringView Kind, FStringView Name, uint64 Index, reflect::TypeId Type);
	// The sub-entry of a reserved label (FlatMeshLabel, DefaultMaterialLabel), declared before any object's; nullptr when its
	// SubId collides.
	SSubEntryDecl* AddReserved (FStringView Label, reflect::TypeId Type);

private:
	SSubEntryDecl* Declare (FString Label, FStringView Kind, uint64 Index, reflect::TypeId Type);

	const SAnalyzeInput& In;
	SAnalyzeResult& Out;
	CLabelSet Labels;
};
}
