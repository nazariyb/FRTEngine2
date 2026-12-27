#pragma once

#include <array>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRef.h"
#include "Containers/String.h"
#include "Graphics/SColor.h"
#include "Graphics/Render/Material.h"
#include "Reflect/DataTree.h"
#include "Reflect/ReflectMacros.h"


/**
 * A material's authored data (AssetManager-Design §14.1, §6.2; M7 decisions 2, 12, 49): the reflected type frt.Material,
 * role DataAsset, `meta::Version(4)`, no upgraders. Its documents are `.frt` files (`$type: frt.Material`, `$version: 4`,
 * no `name:`), read by the Document importer and built by the Material builder; the legacy `.frtmat.yml` versions 1-3 are
 * the legacy reader's business (Pipeline/Importers/LegacyMaterialTree.h), never an upgrader's.
 *
 * Layout, serialized names and order are the legacy writer's (Serializers/MaterialSerialize.cpp, deleted in M7 with the
 * other legacy serializers) minus what decision 15 drops (`shaders`, `depth`, `cull`, `blend`), and every C++ default
 * equals SMaterial's member for member, bit for bit:
 *
 *     albedo { color: White, texture }          metallic: 0          roughness: 1
 *     emissive { color: Black, intensity: 0, texture }               metallicRoughnessTexture
 *     normal { texture, scale: 1 }              occlusion { texture, strength: 1 }
 *     alpha { mode: opaque, cutoff: 0.5 }       doubleSided: false   specular { factor: 1, ior: 1.5, transmission: 0 }
 *
 * Every group field is meta::Instanceable, so a document overrides per leaf (`albedo: { texture }` keeps the default
 * colour) and §6.5's granularity holds. Colours are the reflected SColor (`[r, g, b, a]`), textures soft references to
 * frt.Texture, alpha modes frt.AlphaMode with today's lowercase names. The fields are searchable (role DataAsset).
 *
 * Worker-constructible (no TArray, TRefShared or FString): the material asset type (Assets/Types/MaterialType.h) decodes
 * one on a worker, and on the main thread applies it to the live SMaterial (Graphics/Render/MaterialApply.h). The name
 * frt.Material is shared with TTypeTraits<graphics::SMaterial> (Reflect/Builtins.h: references and handles name the runtime
 * payload); SMaterialData is the descriptor and never a handle target (M7 decision 3). Compiled into every configuration;
 * MaterialData.cpp is among the Material builder's sources (Assets/BuilderVersions.inl), so it stays a pure file
 * (Tools/Lint/CheckPipeline.py).
 */
namespace frt::graphics
{
struct STexture;


struct SMaterialAlbedo
{
	SColor Color = SColor::White;
	assets::TSoftAssetRef<STexture> Texture;
};


struct SMaterialEmissive
{
	SColor Color = SColor::Black;
	float Intensity = 0.0f;
	assets::TSoftAssetRef<STexture> Texture;
};


struct SMaterialNormal
{
	assets::TSoftAssetRef<STexture> Texture;
	float Scale = 1.0f;
};


struct SMaterialOcclusion
{
	assets::TSoftAssetRef<STexture> Texture;
	float Strength = 1.0f;
};


struct SMaterialAlpha
{
	EAlphaMode Mode = EAlphaMode::Opaque;
	float Cutoff = 0.5f;
};


struct SMaterialSpecular
{
	float Factor = 1.0f;
	float Ior = 1.5f;
	float Transmission = 0.0f;
};


struct SMaterialData
{
	SMaterialAlbedo Albedo;
	float Metallic = 0.0f;
	float Roughness = 1.0f;
	SMaterialEmissive Emissive;
	assets::TSoftAssetRef<STexture> MetallicRoughnessTexture;
	SMaterialNormal Normal;
	SMaterialOcclusion Occlusion;
	SMaterialAlpha Alpha;
	bool bDoubleSided = false;
	SMaterialSpecular Specular;
};


/**
 * The 18 authored leaves in decision 2's order: a present mask's bit i is leaf i (decision 12). The order is part of the
 * cooked material format (MaterialTypeVersion): never reordered, only appended to with a new TypeVersion.
 */
enum class EMaterialLeaf : uint8
{
	AlbedoColor,
	AlbedoTexture,
	Metallic,
	Roughness,
	EmissiveColor,
	EmissiveIntensity,
	EmissiveTexture,
	MetallicRoughnessTexture,
	NormalTexture,
	NormalScale,
	OcclusionTexture,
	OcclusionStrength,
	AlphaMode,
	AlphaCutoff,
	DoubleSided,
	SpecularFactor,
	SpecularIor,
	SpecularTransmission,
};

inline constexpr uint32 MaterialLeafCount = 18u;
static_assert(MaterialLeafCount <= 64u, "a present mask is one u64: a leaf per bit");
static_assert(static_cast<uint32>(EMaterialLeaf::SpecularTransmission) + 1u == MaterialLeafCount);

// Each leaf's key path in a material document, by EMaterialLeaf ("albedo.color" is the `color` key of the `albedo` map).
inline constexpr FStringLiteral MaterialLeafPaths[MaterialLeafCount] = {
	"albedo.color",
	"albedo.texture",
	"metallic",
	"roughness",
	"emissive.color",
	"emissive.intensity",
	"emissive.texture",
	"metallicRoughnessTexture",
	"normal.texture",
	"normal.scale",
	"occlusion.texture",
	"occlusion.strength",
	"alpha.mode",
	"alpha.cutoff",
	"doubleSided",
	"specular.factor",
	"specular.ior",
	"specular.transmission",
};

[[nodiscard]] constexpr uint64 GetMaterialLeafBit (EMaterialLeaf Leaf) noexcept
{
	return uint64 { 1u } << static_cast<uint32>(Leaf);
}

// Every leaf decided: the mask of a model's `material:` sub-asset, built from its intermediate (M9a decision 17), and so of
// every material whose `base:` chain reaches one.
inline constexpr uint64 MaterialAllLeavesMask = (uint64 { 1u } << MaterialLeafCount) - 1u;

// The texture leaves, in leaf order: the order of GetMaterialTextureIds, and so of the canonical texture ids that the
// material asset type (Assets/Types/MaterialType.h) gives ApplyMaterialData (Graphics/Render/MaterialApply.h).
inline constexpr uint32 MaterialTextureCount = 5u;
inline constexpr EMaterialLeaf MaterialTextureLeaves[MaterialTextureCount] = {
	EMaterialLeaf::AlbedoTexture,
	EMaterialLeaf::EmissiveTexture,
	EMaterialLeaf::MetallicRoughnessTexture,
	EMaterialLeaf::NormalTexture,
	EMaterialLeaf::OcclusionTexture,
};

// The ids Data's texture references hold, in MaterialTextureLeaves' order (a null reference: an invalid id).
[[nodiscard]] inline std::array<assets::SAssetId64, MaterialTextureCount> GetMaterialTextureIds (
	const SMaterialData& Data) noexcept
{
	return {
		Data.Albedo.Texture.Id, Data.Emissive.Texture.Id, Data.MetallicRoughnessTexture.Id, Data.Normal.Texture.Id,
		Data.Occlusion.Texture.Id
	};
}

/**
 * The cooked material's payload layout version, SCookedHeader::TypeVersion of a frt.Material Header (decision 12). It
 * lives here, beside the layout it versions, and not in Assets/Types/CookedContainer.h, which the DataAsset and DataTable
 * builders' rows glob (decision 49). The Material builder writes, and the material asset type reads:
 *
 *   Header chunk (Assets/Types/CookedContainer.h, WriteCookedDataChunk): 'FRTC', ContainerVersion 1, TypeVersion =
 *   MaterialTypeVersion, TypeId = XXH3_64("frt.Material"), SchemaHash = the first 8 bytes of frt.Material's cook
 *   SchemaHash, LayoutHash 0, no bulk entry, the import table (the texture references as authored, in first-use order;
 *   soft imports), then the payload inline:
 *
 *     offset 0  u64 PresentMask, little endian: bit i set when leaf i (EMaterialLeaf) is decided by the asset - its own
 *               key or its `base:` chain - a present key whose value is null or a `~` tombstone included
 *            8  SMaterialData's cooked stream in descriptor order (Reflect/CookedWriter.h, the Cook variant, written by
 *               reflect::WriteCookedFromTree over [defaults, base, document]): a texture is its import index, a null
 *               texture NullImportIndex
 *
 * A change of either part takes a new MaterialTypeVersion (and the Material builder a new VersionGuid).
 */
inline constexpr uint16 MaterialTypeVersion = 1u;

/**
 * The present mask of a material document's tree (decision 12): bit i (EMaterialLeaf) is set when leaf i's key is present
 * in Document, the root map of a `.frt` material - "albedo.color" is the `color` key of a map at `albedo`; "metallic" the
 * root's `metallic` key - whatever its value, a null or a `~` tombstone included (Sponza's `metallicRoughnessTexture: ""`
 * becomes a present null that must override an imported texture). A group whose value is null or a `~` tombstone is a
 * present key too (§6.5), so it decides all of its leaves, which take the C++ defaults with or without a `base:`
 * (`albedo: ~` resets the whole group); a group that is absent, an empty map or another non-map value decides none of
 * its leaves (it holds no leaf key). `$`-keys, `base` and unknown keys decide nothing. Without `base:` this is
 * the asset's whole mask, today's partial-file overlay. Pure: reads only the tree; any thread.
 */
[[nodiscard]] FRT_CORE_API uint64 ComputeMaterialPresentMask (reflect::HDataNode Document) noexcept;
}


FRT_DECLARE_TYPE(frt::graphics::EAlphaMode, "frt.AlphaMode");
FRT_DECLARE_TYPE(frt::graphics::SMaterialAlbedo, "frt.MaterialAlbedo");
FRT_DECLARE_TYPE(frt::graphics::SMaterialEmissive, "frt.MaterialEmissive");
FRT_DECLARE_TYPE(frt::graphics::SMaterialNormal, "frt.MaterialNormal");
FRT_DECLARE_TYPE(frt::graphics::SMaterialOcclusion, "frt.MaterialOcclusion");
FRT_DECLARE_TYPE(frt::graphics::SMaterialAlpha, "frt.MaterialAlpha");
FRT_DECLARE_TYPE(frt::graphics::SMaterialSpecular, "frt.MaterialSpecular");
FRT_DECLARE_TYPE(frt::graphics::SMaterialData, "frt.Material");
