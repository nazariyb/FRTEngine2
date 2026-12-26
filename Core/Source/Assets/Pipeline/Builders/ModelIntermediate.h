#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Graphics/Render/GraphicsCoreTypes.h"


/**
 * A model's intermediate (AssetManager-Design §7.1, §7.11; M9a decisions 10, 13, 15; piece S0b, complete): what the
 * `Model.Gltf` importer's cached Translate step (decision 12) makes of a source once per source change, and what the Mesh,
 * Model and Material builders read through IBuildContext::GetIntermediate - the model kernel's output (Builders/
 * ModelKernel.h), not Assimp's raw scene: the flattened vertex and index streams, the sections in Assimp's mesh order, and
 * per Assimp material its label, its glTF index, its factors and its texture slots' textures, each a mount path and a label
 * (M9c decision 47, FRMI v2: the label of the sub-asset the slot names, empty for the file's main asset; an embedded image's
 * slot names the model's own mount path and its `image:<label>` entry). Embedded image bytes are not in it: the Translate
 * step writes each as a value of its own, `Image:<label>` (TranslatedImage.h, decision 46).
 *
 * One DDC value, `Intermediate`, little endian, fixed width, every padding byte zero, every float as its raw bits; no
 * runtime struct is copied as bytes:
 *
 *   offset  0  'F' 'R' 'M' 'I'                   4  u32 Version (ModelIntermediateVersion, 2)
 *           8  u32 VertexCount   12 u32 IndexCount   16 u32 SectionCount   20 u32 MaterialCount
 *          24  u8 Hierarchy   25 u8 Tangents   26 u16 0   28 u32 0       the source's settings echo (EModelHierarchy,
 *          32  f64 ScaleFactor                                            EModelTangents, frt.GltfSettings' ScaleFactor)
 *          40  VertexCount x 72: graphics::SVertex records (position, uv, normal, tangent, bitangent, colour: 18 floats each,
 *              today's bit patterns - the cooked mesh's Vertices chunk, byte for byte)
 *          ..  IndexCount x u32: section-local indices
 *          ..  SectionCount x 20: u32 IndexOffset, IndexCount, VertexOffset, VertexCount, MaterialIndex (Assimp's mesh order)
 *          ..  MaterialCount materials, in Assimp index order (the appended default last), each:
 *                u32 LabelBytes, the label (UTF-8), zeros to a multiple of 4
 *                u32 GltfIndex (Order[N], NoGltfMaterial for the appended default)
 *                f32 BaseColor[4]   f32 Metallic   f32 Roughness   f32 Emissive[3]   f32 EmissiveIntensity
 *                u8 AlphaMode   u8 DoubleSided (0 or 1)   u16 0   f32 AlphaCutoff   f32 SpecularFactor   f32 Ior   f32 Transmission
 *                per slot (EModelMaterialSlot order): u32 Bytes, the texture's mount path (UTF-8; empty: none), zeros to 4,
 *                  then u32 LabelBytes, the label of the sub-asset of that file the slot names (UTF-8; empty: its main
 *                  asset), zeros to 4
 *
 * The reader refuses every malformed field once: the magic, the version (v1, M9a's, which has no labels, too: its DDC
 * entries are keyed by an older Translate:Model.Gltf GUID and never read), the echo's enums, a size that is not exactly
 * the counts', a section outside the streams or naming no material, a label that is empty or no `material:` label, an
 * alpha mode or flag out of range, a mount path that is not one, a slot label that is no `image:` label or has no mount
 * path, a non-zero padding byte.
 *
 * Dev pipeline only (never in a runtime path): a builder source of the Translate:Model.Gltf, Mesh, Model and Material rows
 * (decision 48). Pure functions of their arguments, any thread.
 */
namespace frt::assets
{
inline constexpr uint32 ModelIntermediateVersion = 2u;
// The Translate step's value name (IBuildContext::GetIntermediate's Value).
inline constexpr FStringLiteral ModelIntermediateValue = "Intermediate";
// SModelMaterial::GltfIndex of Assimp's appended default material (decision 10).
inline constexpr uint32 NoGltfMaterial = ~0u;
inline constexpr uint32 ModelIntermediateHeaderBytes = 40u;
inline constexpr uint32 ModelIntermediateSectionBytes = 20u;

// The settings echo: frt.GltfSettings' Hierarchy and Tangents as they were when Translate ran (their reflected entries'
// order, ImporterTable.cpp).
enum class EModelHierarchy : uint8
{
	Flatten = 0,
	Preserve = 1,
};

enum class EModelTangents : uint8
{
	Generate = 0,
	Import = 1,
};

// A material's alpha mode: graphics::EAlphaMode's values (Graphics/Render/Material.h), which the Material builder maps.
enum class EModelAlphaMode : uint8
{
	Opaque = 0,
	Mask = 1,
	Blend = 2,
};

// A material's texture slots, in the order the intermediate stores them (decision 13).
enum class EModelMaterialSlot : uint8
{
	BaseColor = 0,
	Normal = 1,
	MetallicRoughness = 2,
	Emissive = 3,
	Occlusion = 4,
};

inline constexpr uint32 ModelMaterialSlotCount = 5u;


// One section of the flattened mesh: a range of its indices drawn with one material (MaterialIndex: Assimp's index).
struct SModelSection
{
	uint32 IndexOffset = 0u;
	uint32 IndexCount = 0u;
	uint32 VertexOffset = 0u;
	uint32 VertexCount = 0u;
	uint32 MaterialIndex = 0u;

	constexpr bool operator== (const SModelSection&) const noexcept = default;
};


/**
 * One Assimp material (decisions 10, 13, 15). Label: decision 10's (`material:<glTF name>`, `material:#<glTF index>`,
 * `material:#default`); GltfIndex: the glTF material it is (Order[N]), NoGltfMaterial for the appended default. The factors
 * as today's ImportMaterial reads them (the defaults are what it gives when a key is absent). SlotUris and SlotDecodedUris
 * are what ConvertMaterial read (the URI as Assimp reports it, and its URI escapes decoded when that differs; empty: no
 * texture in the slot) and are not stored; SlotMountPaths are what Translate's registry probe chose (decision 15), stored,
 * and SlotLabels (M9c decision 47) the sub-asset of that file each slot names, stored: empty for its main asset, an
 * embedded image's `image:<label>` with the model's own mount path.
 */
struct SModelMaterial
{
	FString Label;
	uint32 GltfIndex = NoGltfMaterial;
	float BaseColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	float Metallic = 0.0f;
	float Roughness = 1.0f;
	float Emissive[3] = { 0.0f, 0.0f, 0.0f };   // its alpha is 1, as ImportMaterial always gives
	float EmissiveIntensity = 0.0f;
	EModelAlphaMode AlphaMode = EModelAlphaMode::Opaque;
	float AlphaCutoff = 0.5f;
	bool bDoubleSided = false;
	float SpecularFactor = 1.0f;
	float Ior = 1.5f;
	float Transmission = 0.0f;
	FString SlotUris[ModelMaterialSlotCount];
	FString SlotDecodedUris[ModelMaterialSlotCount];
	FString SlotMountPaths[ModelMaterialSlotCount];
	FString SlotLabels[ModelMaterialSlotCount];

	// Everything the intermediate stores (SlotUris and SlotDecodedUris are not).
	[[nodiscard]] FRT_CORE_API bool IsStoredEqual (const SModelMaterial& Other) const noexcept;
};


// The source's settings as Translate read them (the intermediate's echo).
struct SModelSettingsEcho
{
	EModelHierarchy Hierarchy = EModelHierarchy::Flatten;
	EModelTangents Tangents = EModelTangents::Generate;
	double ScaleFactor = 1.0;
};


/**
 * An intermediate as ReadModelIntermediate read it: the echo, views of the two streams in the value's bytes (valid while
 * they are; the vertex bytes are the cooked Vertices chunk's), the sections and the materials (their slots' mount paths and
 * labels; SlotUris and SlotDecodedUris empty).
 */
struct SModelIntermediate
{
	SModelSettingsEcho Settings;
	uint32 VertexCount = 0u;
	uint32 IndexCount = 0u;
	std::span<const uint8> VertexBytes;   // VertexCount x 72
	std::span<const uint8> IndexBytes;    // IndexCount x 4
	std::vector<SModelSection> Sections;
	std::vector<SModelMaterial> Materials;

	// The streams as engine values, read field by field from the views (Out replaced).
	FRT_CORE_API void ReadVertices (std::vector<graphics::SVertex>& Out) const;
	FRT_CORE_API void ReadIndices (std::vector<uint32>& Out) const;
};


/**
 * Appends one intermediate value to Out (see the layout above). False with OutError, appending nothing, for one no reader
 * would accept (a section outside the streams or naming no material, a label or mount path the reader refuses).
 */
[[nodiscard]] FRT_CORE_API bool WriteModelIntermediate (
	const SModelSettingsEcho& Settings,
	std::span<const graphics::SVertex> Vertices,
	std::span<const uint32> Indices,
	std::span<const SModelSection> Sections,
	std::span<const SModelMaterial> Materials,
	std::vector<uint8>& Out,
	FString* OutError = nullptr);

/**
 * Reads an intermediate value (see the layout and the refusals above). False with Error naming the first malformed field;
 * Out is then empty.
 */
[[nodiscard]] FRT_CORE_API bool ReadModelIntermediate (
	std::span<const uint8> Value,
	SModelIntermediate& Out,
	FString& Error);
}
