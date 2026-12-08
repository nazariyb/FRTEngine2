#pragma once

#include <memory>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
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
 */
namespace frt::assets
{
class CGltfScene;

// The message and field of decision 11's refusal of `Hierarchy: Preserve`.
inline constexpr FStringLiteral PreserveRefusal = "Hierarchy: Preserve arrives with node hierarchies";
inline constexpr FStringLiteral HierarchyFieldPath = "Settings.Hierarchy";

/**
 * Imports the glTF named RootName through Io with the flags above (Settings' Tangents and Hierarchy; its ScaleFactor is the
 * kernel's), counting one import (NoteModelImport, Assets/Types/MeshTypes.h) whenever Assimp reads. True with Out's scene;
 * false with Error saying why - Assimp's error string, or PreserveRefusal (OutFieldPath, when given, set to
 * HierarchyFieldPath; else left empty). Io is lent: Assimp never owns or deletes it. Any thread.
 */
FRT_CORE_API bool ImportGltfScene (Assimp::IOSystem& Io, FStringView RootName, const SModelSettingsEcho& Settings, CGltfScene& Out,
	FString& Error, FString* OutFieldPath = nullptr);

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
[[nodiscard]] FRT_CORE_API bool CheckGltfMaterialOrder (const aiScene& Scene, const cgltf_data& Data, std::span<const uint32> Order, FString& Error);
}
