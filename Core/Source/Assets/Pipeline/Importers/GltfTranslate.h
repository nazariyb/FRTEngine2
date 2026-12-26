#pragma once

#include <memory>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Containers/String.h"


// Assimp's and cgltf's types; their headers stay inside Core's .cpp files (GltfTranslate.cpp includes them).
namespace Assimp
{
class IOSystem;
}


struct aiScene;
struct cgltf_data;


/**
 * The one Assimp import of a glTF (AssetManager-Design §14.3, §7.3, §7.8; M9a decisions 10, 11, 18; piece K9b): every Assimp
 * ReadFile of the engine goes through ImportGltfScene - the `Model.Gltf` importer's Translate step (GltfImporter.cpp; the
 * runtime's SRenderModel::LoadFromFile imported through it until R9b's switch, and no runtime path does now) - so the flags,
 * the primitive types removed and the count of imports are decided here once. Its I/O is the caller's CAssimpRecordingIo
 * (AssimpRecordingIo.h), the one Assimp I/O system; its output goes to the model kernel (Builders/ModelKernel.h:
 * ConvertModel, ConvertMaterial).
 *
 * The flags are the runtime's before M9a (Graphics/Model.cpp at 636a397): Triangulate, SortByPType, OptimizeMeshes, FlipUVs,
 * PreTransformVertices, GenSmoothNormals and, unless `Tangents: Import` (decision 11), CalcTangentSpace (Assimp keeps a
 * file's tangents either way: CalcTangentSpace fills only a mesh without them; `Import` leaves such a mesh none, and the
 * kernel gives it its default tangent frame); AI_CONFIG_PP_SBP_REMOVE drops points and lines. `Hierarchy: Preserve` is
 * refused (decision 11: it arrives with node hierarchies). `ScaleFactor` is the kernel's (ConvertModel's options).
 *
 * Threads: each call makes its own Assimp::Importer and leaves Assimp's logger the null one (no Assimp::DefaultLogger is ever
 * created), so Translate steps import on several build workers at once (§7.8). Assimp's own code is exempt from the
 * pipeline lint by name (Tools/Lint/CheckPipeline.py, EXEMPT_TREES); this file is a builder source of the
 * Translate:Model.Gltf row (Assets/BuilderVersions.inl, decision 48), scanned by name.
 *
 * M9c (decisions 26, 46, 47; piece G): the whole glTF translation is here too, TranslateGltf, shared by the two model
 * importers' Translate steps - `Model.Gltf`'s over the record's source and `Model.Blender`'s over the glTF Blender exported -
 * which differ only in where the glTF's files come from (an IGltfFileSource) and what a slot's external image is (an
 * IGltfSlotResolver).
 */
namespace frt::assets
{
class CGltfScene;
class IGltfFileSource;
struct SResolvedSettings;


/**
 * What a slot resolver answers for a texture slot whose image is external - a URI that is no `data:` URI (TranslateGltf):
 * MountPath, the file a texture record answers at MountPath, which the slot names (its main asset); Embedded, an image whose
 * bytes the resolver holds (a file a Blender export wrote, decision 26: "every other written image becomes an embedded
 * image"), which the slot names as its model's `image:` entry and the step writes as that entry's value; None, no texture.
 */
struct SGltfSlotImage
{
	enum class EKind : uint8
	{
		None,
		MountPath,
		Embedded,
	};

	EKind Kind = EKind::None;
	FString MountPath;          // MountPath: a mount path a texture record answers (its probe a recorded Build:Path input)
	std::vector<uint8> Bytes;   // Embedded: the image's bytes as stored (a PNG or a JPEG)
};


/**
 * How TranslateGltf learns what a slot's external image is (decision 26): `Model.Gltf` answers a URI with the mount path
 * of the file beside the model that a texture record answers, as written and then decoded (ResolvePath, a recorded
 * Build:Path input each; M9a decision 15); `Model.Blender` answers a pass-through image's URI with its mapped mount path
 * through ResolvePath, and a written image with its bytes. Called once per slot that names an external image, in
 * Assimp's material order and the slot order; one step, one thread.
 */
class IGltfSlotResolver
{
public:
	/**
	 * Uri is the slot's URI as Assimp reports it (the glTF's `uri`, its JSON escapes decoded); DecodedUri its URI escapes
	 * decoded, empty when they change nothing (SModelMaterial's SlotUris and SlotDecodedUris).
	 */
	virtual SGltfSlotImage ResolveImage (FStringView Uri, FStringView DecodedUri) = 0;

protected:
	~IGltfSlotResolver () = default;
};


// What one glTF translation reads (TranslateGltf).
struct SGltfTranslateInput
{
	// The record's settings: frt.GltfSettings' fields, by name (frt.BlenderSettings derives from it, decision 31).
	const SResolvedSettings& Settings;
	// The glTF's files: the root (a .gltf or a .glb) and every buffer Assimp opens, by RootName's folder and a URI.
	IGltfFileSource& Files;
	// What each slot's external image is.
	IGltfSlotResolver& Slots;
	// The name Assimp opens the root by (CAssimpRecordingIo): the model's mount path for Model.Gltf.
	FStringView RootName;
	// The record's mount path: a slot naming an embedded image names this file's `image:<label>` entry (decision 47).
	FStringView ModelMountPath;
};


/**
 * One glTF's Translate step (M9a decisions 10-15, 18; M9c decisions 26, 45-47), for the record whose build context Context is:
 * the settings (Hierarchy and Tangents by their entry names, ScaleFactor a positive finite number; `Hierarchy: Preserve`
 * refused at Settings.Hierarchy, decision 11), the glTF's JSON through cgltf (the root, or a binary glTF's JSON chunk: the
 * label and order functions' input), Assimp through ImportGltfScene over a CAssimpRecordingIo of In.Files, decision 10's
 * count, label and name checks, the model kernel's ConvertModel (ScaleFactor) and ConvertMaterial, each slot's texture,
 * then WriteModelIntermediate into the value `Intermediate` (FRMI v2) and one value `Image:<label>` per embedded image a
 * built material uses (GltfUsedImages: the image `image:<label>`'s Analyze flags Embedded), in glTF image index order:
 * TranslatedImage.h's header in the colour space of its first use, then its bytes as stored (decision 46).
 *
 * A slot's texture (FRMI v2: a mount path and a label): none for an empty slot; an embedded image Assimp holds (`*<n>`,
 * GltfAssimpEmbeddedImageOrder: a `data:` URI or a buffer view) - and an external one In.Slots answers Embedded - is
 * In.ModelMountPath with the image's `image:<label>`, probing nothing; an external one In.Slots answers with a mount path is
 * that path with no label. An external image In.Slots answers Embedded is matched by image, not by `uri` alone: the one the
 * glTF gives that slot of that material (GltfMaterialSlotImages), so two images of one `uri` keep their own labels and
 * values; and a used external image no slot reaches still gets its value when In.Slots answers its `uri` Embedded, so the
 * values are exactly the images Analyze flags. An image a slot names that no built material's slots name in the glTF's JSON
 * (GltfUsedImages) gives the slot no texture and one warning per image. A later use of an embedded image in another colour space is one
 * warning. Every failure is one BUILD001 naming what failed, Out then holds no value; among them Assimp's embedded images
 * not matching the glTF's (their count, or an image's name), checked whenever an embedded image is used. Pure but for
 * Assimp's own code (exempt by name, decision 18), any thread.
 */
[[nodiscard]] FRT_CORE_API EBuildResult TranslateGltf (
	IBuildContext& Context,
	const SGltfTranslateInput& In,
	SBuildOutputs& Out);

// The message and field of decision 11's refusal of `Hierarchy: Preserve`.
inline constexpr FStringLiteral PreserveRefusal = "Hierarchy: Preserve arrives with node hierarchies";
inline constexpr FStringLiteral HierarchyFieldPath = "Settings.Hierarchy";

/**
 * Imports the glTF named RootName through Io with the flags above (Settings' Tangents and Hierarchy; its ScaleFactor is the
 * kernel's), counting one import (NoteModelImport, Assets/Types/MeshTypes.h) whenever Assimp reads. True with Out's scene;
 * false with Error saying why - Assimp's error string, or PreserveRefusal (OutFieldPath, when given, set to
 * HierarchyFieldPath; else left empty). Io is lent: Assimp never owns or deletes it. Any thread.
 */
FRT_CORE_API bool ImportGltfScene (
	Assimp::IOSystem& Io,
	FStringView RootName,
	const SModelSettingsEcho& Settings,
	CGltfScene& Out,
	FString& Error,
	FString* OutFieldPath = nullptr);


/**
 * The scene one import read, and the Assimp::Importer that owns it (the scene lives as long as this object). Empty (Get()
 * null) until ImportGltfScene fills it. Movable, not copyable.
 */
class FRT_CORE_API CGltfScene
{
public:
	CGltfScene () noexcept;
	~CGltfScene ();
	CGltfScene (CGltfScene&& Other) noexcept;
	CGltfScene& operator= (CGltfScene&& Other) noexcept;
	CGltfScene (const CGltfScene&) = delete;
	CGltfScene& operator= (const CGltfScene&) = delete;

	[[nodiscard]] const aiScene* Get () const noexcept;

private:
	friend struct SGltfSceneAccess;   // ImportGltfScene's door (GltfTranslate.cpp)

	struct SImpl;
	std::unique_ptr<SImpl> Impl;
};


/**
 * Decision 10's checks of an import against its glTF's JSON (Data) and Assimp's retrieval order replayed on it (Order:
 * GltfAssimpMaterialOrder(Data)): Scene holds exactly Order.size() + 1 materials (the appended default last); each
 * imported one has a label (GltfMaterialLabelOfAssimpIndex not empty: a material whose label collides has no sub-asset, S0
 * request 7); and each one whose glTF material is named has that name in Assimp (an unnamed glTF material gives Assimp no
 * name). True when all hold; else false with Error naming the counts, or the Assimp index and the glTF index.
 */
[[nodiscard]] FRT_CORE_API bool CheckGltfMaterialOrder (
	const aiScene& Scene,
	const cgltf_data& Data,
	std::span<const uint32> Order,
	FString& Error);
}
