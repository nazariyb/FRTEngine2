#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Graphics/SColor.h"
#include "Graphics/Render/Material.h"


/**
 * The migrations' material record (AssetManager-Design §14.1, §14.8; M9a decision 61): a material's fields as the
 * material-use recordings, the legacy material read, the migrations' apply and their compare hold them. Every migration,
 * the recorder's format and DiffMaterialFields work on SMaterialFields, never on the payload SMaterial, so their code
 * outlives SMaterial's v9 layout: the v10 bump (R9b) changes ToMaterialFields, the one conversion from a payload, and no
 * migration file.
 *
 * Core-internal, not module ABI: no game-facing header includes this file. Compiled into every configuration (the material
 * asset type finalizes its payload through the record's apply, MaterialApply.h, in Release too).
 */
namespace frt::assets
{
class ICatalog;
}

namespace frt::graphics
{
// The raster state as the legacy reader keeps it: enums of its own, which outlived SMaterial's ECullMode and ECompareFunc
// (removed with the v10 bump), with their enumerators and values.
enum class ELegacyCullMode : uint8
{
	None = 0,
	Front,
	Back,
};

enum class ELegacyCompareFunc : uint8
{
	Never = 0,
	Less,
	Equal,
	LessEqual,
	Greater,
	NotEqual,   // only a legacy (v1) file can say it
	GreaterEqual,
	Always,
};

/**
 * Decision 61's record: the 18 authored fields DiffMaterialFields compares (M7 decision 36), the derived Flags, the name,
 * and the legacy shader and raster fields LegacyMaterialReader parses (M7 decision 15 drops them from documents; nothing
 * renders them). The members carry SMaterial's v9 names, which DiffMaterialFields' messages, the material-use recordings
 * and the field golden (Core-Test/Graphics/Golden/MaterialFields.txt) name, and SMaterial{}'s defaults, so SMaterial{}'s
 * record is SMaterialFields{} (proven by MaterialFieldsTest).
 *
 * A texture field is a string: what a caller's default passed (relative to the material's folder, as an import and the
 * texture override made it), what a legacy file says, empty for a texture the material asset decides (its texture is the
 * id, M8 decision 11), or, once a migration has resolved it for its compare, the mount path of the file it opens
 * (CMaterialMigrationCompare::CompareTextures). From v10 ToMaterialFields gives a payload's texture ids as their records'
 * mount paths: already resolved, so such a record never goes through CompareTextures, which takes only strings the legacy
 * runtime was given.
 */
struct FRT_CORE_API SMaterialFields
{
	// The name: excluded from every compare and from the recorded default (the legacy read and the bridge name a material).
	FString Name;

	// Base colour (linear factor; the texture is sRGB-encoded).
	SColor DiffuseAlbedo = SColor::White;
	FString BaseColorTexturePath;

	// Metallic-roughness (texture: G = roughness, B = metallic).
	float Metallic = 0.0f;
	float Roughness = 1.0f;
	FString MetallicRoughnessTexturePath;

	// Tangent-space normal map.
	FString NormalTexturePath;
	float NormalScale = 1.0f;

	// Ambient occlusion.
	FString OcclusionTexturePath;
	float OcclusionStrength = 1.0f;

	// Emission: radiance = Emissive.rgb * EmissiveIntensity * texture (sRGB).
	SColor Emissive = SColor::Black;
	float EmissiveIntensity = 0.0f;
	FString EmissiveTexturePath;

	// Transparency.
	EAlphaMode AlphaMode = EAlphaMode::Opaque;
	float AlphaCutoff = 0.5f;
	bool bDoubleSided = false;

	// KHR_materials_specular / ior / transmission.
	float SpecularFactor = 1.0f;
	float Ior = 1.5f;
	float Transmission = 0.0f;

	// The derived state: UseBaseColorTexture (the apply and the legacy read derive it).
	SFlags<EMaterialFlags> Flags;

	// The legacy shader and raster fields, never compared and never recorded; bAlphaBlend is derived as the legacy library
	// derived it (|| AlphaMode == Blend).
	FString VertexShaderName;
	FString PixelShaderName;
	ELegacyCullMode CullMode = ELegacyCullMode::None;
	ELegacyCompareFunc DepthFunc = ELegacyCompareFunc::Less;
	bool bDepthEnable = true;
	bool bDepthWrite = true;
	bool bAlphaBlend = false;

};

/**
 * The one conversion from a payload (decision 61): Material's fields above, every other member left out (the legacy shader
 * and raster fields keep the record's defaults: v10's SMaterial has none). Each texture field is the mount path of the
 * record its id names, through Catalog's GetDebugName (a sub-asset as "<path>#<label>"; a cooked catalog without names
 * answers the id in hex); a null id is an empty string, and so is every id without a catalog. What this keeps and what it
 * cannot (S0's decision 42): a default with no texture (SMaterial{}'s, and every standalone default the frozen MaterialUses
 * goldens hold) formats to v9's text and hash (MaterialUseRecorderTest and MaterialFieldsTest pin SMaterial{}'s); a texture
 * id's mount path is not the string a v9 caller passed (relative to the material's folder, as a model's texture override
 * was: `DuckCM.png`), so a default with a texture records another text and hash than v9 did. No template records one
 * (models no longer call the façade, decision 40), and a v9 recording of one stays the migration input it was. Such a
 * record holds resolved mount paths: it never goes through CMaterialMigrationCompare::CompareTextures (S0's request 9).
 */
[[nodiscard]] FRT_CORE_API SMaterialFields ToMaterialFields (const SMaterial& Material, const assets::ICatalog* Catalog);
}
