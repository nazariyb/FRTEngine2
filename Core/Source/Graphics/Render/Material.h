#pragma once

#include <cstddef>

#include "Core.h"
#include "CoreTypes.h"
#include "Enum.h"
#include "Assets/AssetRef.h"
#include "Containers/String.h"
#include "Graphics/SColor.h"
// TTypeTraits<SMaterial>: the name a handle of the payload checks its slot against (frt.Material).
#include "Reflect/Builtins.h"


namespace frt::graphics
{
struct STexture;

enum class EMaterialFlags : uint32
{
	None = 0,
	UseBaseColorTexture = 1u << 0u
};
FRT_DECLARE_FLAG_ENUM(EMaterialFlags)

enum class EAlphaMode : uint8
{
	Opaque = 0,
	Mask,      // alpha test against AlphaCutoff
	Blend,     // stochastic transparency in the path tracer, alpha blending in raster preview
};

/**
 * glTF 2.0 metallic-roughness material: the frt.Material payload (AssetManager-Design §14.1, §6.2; M9a decision 4; module ABI
 * from v10).
 *
 * Pure asset data, read-only: the material asset type finalizes it from the material's document (its `base:` chain
 * included), the fields the asset leaves undecided holding these defaults, and a reload swaps in a new payload (the slot's
 * ContentVersion moves). The GPU side (texture claims, the material table entry) is the renderer's GPU scene, which claims
 * each texture by the id its field holds (a soft reference, loaded at first use; null: no texture). Name is a debug name -
 * a document's file stem, a model material's "<model stem>:<label>" - and no compare reads it. Flags' UseBaseColorTexture
 * is derived by the material asset type: set when the base colour texture's id has a record.
 */
struct SMaterial
{
	FString Name;

	// Base colour (linear factor; the texture is sRGB-encoded).
	SColor DiffuseAlbedo = SColor::White;
	assets::TSoftAssetRef<STexture> BaseColorTexture;

	// Metallic-roughness (texture: G = roughness, B = metallic, multiplied by the factors).
	float Metallic = 0.0f;
	float Roughness = 1.0f;
	assets::TSoftAssetRef<STexture> MetallicRoughnessTexture;

	// Tangent-space normal map.
	assets::TSoftAssetRef<STexture> NormalTexture;
	float NormalScale = 1.0f;

	// Ambient occlusion (used by the raster preview only; the path tracer computes visibility).
	assets::TSoftAssetRef<STexture> OcclusionTexture;
	float OcclusionStrength = 1.0f;

	// Emission: radiance = Emissive.rgb * EmissiveIntensity * texture (sRGB).
	SColor Emissive = SColor::Black;
	float EmissiveIntensity = 0.0f;
	assets::TSoftAssetRef<STexture> EmissiveTexture;

	// Transparency.
	EAlphaMode AlphaMode = EAlphaMode::Opaque;
	float AlphaCutoff = 0.5f;
	bool bDoubleSided = false;

	// KHR_materials_specular / ior / transmission (transmission reserved for the next BSDF).
	float SpecularFactor = 1.0f;
	float Ior = 1.5f;
	float Transmission = 0.0f;

	SFlags<EMaterialFlags> Flags;

	[[nodiscard]] bool IsEmissive () const noexcept
	{
		return EmissiveIntensity > 0.0f && (Emissive.R > 0.0f || Emissive.G > 0.0f || Emissive.B > 0.0f);
	}
};
}


// Names as material files store them (the `mode` of the `alpha` group).
FRT_DECLARE_ENUM_REFLECTION(
	frt::graphics::EAlphaMode,
	FRT_ENUM_ENTRY_NAME(frt::graphics::EAlphaMode, Opaque, "opaque"),
	FRT_ENUM_ENTRY_NAME(frt::graphics::EAlphaMode, Mask, "mask"),
	FRT_ENUM_ENTRY_NAME(frt::graphics::EAlphaMode, Blend, "blend"));
