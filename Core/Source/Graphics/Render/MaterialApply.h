#pragma once

#include <optional>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/MaterialFields.h"


/**
 * How a material asset becomes its payload (AssetManager-Design §14.1; M7 decisions 4, 10, 12, 36; M8 decision 11; M9a
 * decisions 4, 61): the one apply rule and the one field compare. The material asset type's Finalize, the V1 checker and the
 * migrations use them; no piece writes a second one. The rule and the compare work on the migrations' record,
 * SMaterialFields (MaterialFields.h); the payload form below is the rule over SMaterial{}'s record, its texture fields the
 * ids, never a second rule.
 */
namespace frt::graphics
{
/**
 * The migrations' apply (decision 61), from scratch: Out = Default (every field, the name, the shader and raster fields and
 * Flags); every leaf Mask decides (bit i = EMaterialLeaf i, MaterialData.h) overlaid from Data - a decided texture field
 * becomes an empty string (M8 decision 11): its texture is its id, TextureIds[k] for the k-th texture leaf
 * (MaterialTextureLeaves' order) when TextureIds holds MaterialTextureCount ids (the canonical ids Finalize resolved from
 * the cooked import table), and the id Data's reference holds when TextureIds is empty (asserted: one or the other); a null
 * reference decides no texture (decision 12) - then the derived state: Flags' UseBaseColorTexture set exactly when the base
 * colour field names a texture that resolves - a decided id for which TextureExists says a record exists, or an undecided
 * non-empty default string - and bAlphaBlend = Default.bAlphaBlend || AlphaMode == Blend. So a key deleted from a file
 * falls back to the default. Out and Default are distinct objects (asserted).
 */
FRT_CORE_API void ApplyMaterialData (
	const SMaterialData& Data,
	uint64 Mask,
	const SMaterialFields& Default,
	TFunctionRef<bool(assets::SAssetId64)> TextureExists,
	std::span<const assets::SAssetId64> TextureIds,
	SMaterialFields& Out);

/**
 * The frt.Material payload of an asset (decisions 4, 35): the rule above over SMaterial{}'s record - nothing applies a
 * caller default any more - into Out (replaced): its 18 authored fields and Flags, its five texture fields the ids of the
 * leaves the asset decides (TextureIds or Data's, as above; null for an undecided leaf, which SMaterial{} leaves without a
 * texture), and Name. Main thread (SMaterial holds an FString).
 */
FRT_CORE_API void ApplyMaterialData (
	const SMaterialData& Data,
	uint64 Mask,
	TFunctionRef<bool(assets::SAssetId64)> TextureExists,
	std::span<const assets::SAssetId64> TextureIds,
	FStringView Name,
	SMaterial& Out);

#if FRT_WITH_DEV_TOOLS
/**
 * Decision 36's compare (dev only): the 18 authored fields - DiffuseAlbedo, BaseColorTexturePath, Metallic, Roughness,
 * Emissive, EmissiveIntensity, EmissiveTexturePath, MetallicRoughnessTexturePath, NormalTexturePath, NormalScale,
 * OcclusionTexturePath, OcclusionStrength, AlphaMode, AlphaCutoff, bDoubleSided, SpecularFactor, Ior, Transmission - and
 * the derived Flags, in that order; floats (colour channels included) by bit pattern, texture fields as given (the caller
 * passes the textures' mount paths where that matters: since M8 a decided field is empty and its texture is the
 * payload's id, which the caller turns into its record's mount path). Not compared: Name, bAlphaBlend, the shader names,
 * the raster fields. nullopt when A and B agree; else the first differing field, named as the record's member (SMaterial's
 * v9 name), with both values ("Roughness: A 0.5 (3f000000), B 1 (3f800000)"). G7's golden, the migrations (through
 * MaterialMigrationCompare.h since decision 61) and R7a's V1 checker use it.
 */
[[nodiscard]] FRT_CORE_API std::optional<FString> DiffMaterialFields (
	const SMaterialFields& A,
	const SMaterialFields& B);
#endif
}
