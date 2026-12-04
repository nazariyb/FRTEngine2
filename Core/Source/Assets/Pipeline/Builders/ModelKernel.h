#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Containers/String.h"
#include "Graphics/Render/GraphicsCoreTypes.h"


// Assimp's scene and material types; Assimp's headers stay inside the kernel's .cpp (and the importer's).
struct aiScene;
struct aiMaterial;


/**
 * The model kernel (AssetManager-Design §14.3 "Pure kernel first", §7.3, §7.7; M9a decisions 11, 18, 19; pieces S0b and
 * K9a): the pure conversion of an imported Assimp scene into the flattened engine streams and of an Assimp material into its
 * description - today's SRenderModel::LoadFromFile and ImportMaterial (Graphics/Model.cpp), lifted unchanged, so the
 * `Model.Gltf` importer's Translate step and decision 19's golden produce today's bytes. Assimp's import itself is not pure
 * (I/O, its logger, its globals) and stays outside: ImportGltfScene (Assets/Pipeline/Importers/GltfTranslate.h, K9b) owns the
 * flags and the one Assimp I/O system, and hands the scene to ConvertModel.
 *
 * Dev pipeline only (Translate and the golden test; the golden runs in every configuration, decision 19), never reached by a
 * Release runtime path: a builder source of the Translate:Model.Gltf row (decision 48), so pure - no TArray, TRefShared,
 * CMemoryPool, file access, std::filesystem, paths::, CConfig, global state, unordered iteration or CRT transcendental; spans
 * in, std::vector out. Any thread. S0b declares it; K9a implements it (ModelKernel.cpp).
 */
namespace frt::assets
{
// What ConvertModel takes from the source's settings (decision 11): Tangents is the import's (ImportGltfScene's flags).
struct SModelConvertOptions
{
	double ScaleFactor = 1.0;   // multiplies positions after PreTransformVertices (area, centroid and bounds follow; normals untouched)
};

// The flattened mesh ConvertModel makes: one vertex and one index stream, the sections in Assimp's aiMesh order.
struct SModelStreams
{
	std::vector<graphics::SVertex> Vertices;
	std::vector<uint32> Indices;            // section-local
	std::vector<SModelSection> Sections;
};

/**
 * Scene's meshes as today's LoadFromFile flattens them (Graphics/Model.cpp:221-310): a mesh without the triangle bit or
 * without normals is skipped; sections at cumulative offsets in aiMesh order, each naming its aiMesh's material index; per
 * vertex the position (times Options.ScaleFactor), the normal, the tangent and the negated bitangent (the default tangent
 * (1, 0, 0) and bitangent (0, 0, 1) when either is missing), the first uv set (0, 0 when missing) and the first colour set
 * (white when missing); a face of other than 3 indices becomes the degenerate 0, 0, 0. Out is replaced. False with Error
 * for a scene it cannot read (no mesh array where meshes are counted) or a face of 3 indices naming a vertex past its
 * mesh (Error names the aiMesh, the face and the index; Assimp's glTF importer drops such faces, so no glTF has one).
 */
[[nodiscard]] FRT_CORE_API bool ConvertModel (const aiScene& Scene, const SModelConvertOptions& Options, SModelStreams& Out, FString& Error);

/**
 * Material's description as today's ImportMaterial reads it (Graphics/Model.cpp:79-157): the factors (base colour,
 * metallic, roughness, emissive with the intensity rule, alpha mode and cutoff, two-sided, specular factor, ior,
 * transmission, the emissive-texture fixup) and per slot the texture URI as Assimp reports it and its URI-decoded form
 * (SlotUris, SlotDecodedUris), with no probe of any file: the caller chooses the mount paths (Translate's registry probe,
 * decision 15). Label and GltfIndex are the caller's. Out's other fields are replaced.
 */
FRT_CORE_API void ConvertMaterial (const aiMaterial& Material, SModelMaterial& Out);
}
