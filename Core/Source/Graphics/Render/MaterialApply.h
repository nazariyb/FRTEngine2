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


/**
 * How a material asset becomes the live SMaterial the façade hands out (AssetManager-Design §14.1; M7 decisions 4, 10, 12,
 * 36; M8 decision 11): the one apply rule and the one field compare. The bridge's Finalize, the V1 checker and both
 * migrations use them; no piece writes a second one (the conventions of the M7 brief).
 */
namespace frt::graphics
{
/**
 * Decision 4's recompute from scratch, into Live (main thread: SMaterial holds FStrings):
 * 1. Live's own Version, SourcePath and LastWriteTime are taken aside;
 * 2. Live = Default: every authored field and every runtime-only field the default names - the shader names, the
 *    deprecated raster fields, RuntimeIndex, Flags, bAlphaBlend - and Name, the default's, else the stem of Live's
 *    SourcePath (FString::FromPath(SourcePath.stem()), as the legacy library names a material);
 * 3. every leaf Mask decides (bit i = EMaterialLeaf i, MaterialData.h) is overlaid from Data; a decided texture leaf
 *    becomes an empty string (M8 decision 11): its texture is its id, which the GPU scene claims (the bridge entry keeps
 *    it), and a null reference decides no texture (a null overrides the default's texture: decision 12). The id is
 *    TextureIds[k] for the k-th texture leaf (MaterialTextureLeaves' order) when TextureIds holds MaterialTextureCount ids
 *    - the canonical ids Finalize resolved from the cooked import table - and the id Data's reference holds when
 *    TextureIds is empty (asserted: one or the other). A texture leaf the asset does not decide keeps the default's
 *    string, which the GPU scene resolves by its mount path (decision 10; the material library's façade first makes the
 *    default's relative strings absolute against the requested path's folder, so for the materials it loads SourcePath
 *    decides none);
 * 4. the derived state: Flags' UseBaseColorTexture set exactly when the base colour field names a texture that resolves -
 *    a decided id for which TextureExists says a record exists, or an undecided non-empty default string - which is
 *    today's result (the decided file was non-empty exactly when its record existed), and bAlphaBlend =
 *    Default.bAlphaBlend || AlphaMode == Blend (today's formula; nothing reads it, decision 36);
 * 5. SourcePath and LastWriteTime are given back, and Version becomes Live's previous Version + 1, never a default's.
 * So a key deleted from a file falls back to the caller's default, and two applies give Version n + 1, then n + 2.
 * Live and Default are distinct objects (asserted).
 */
FRT_CORE_API void ApplyMaterialData (const SMaterialData& Data, uint64 Mask, const SMaterial& Default,
	TFunctionRef<bool (assets::SAssetId64)> TextureExists, std::span<const assets::SAssetId64> TextureIds, SMaterial& Live);

/**
 * The pre-M8 form, whose callback named a decided texture's file (non-empty: it resolves), kept only for a caller that
 * decides no texture and whose file R8b may not edit (Graphics/Render/MaterialLibrary.cpp's default-only apply, Mask 0,
 * S0a's file): the same rule, TextureExists being a non-empty answer. Requested gone with that caller's next edit.
 */
inline void ApplyMaterialData (const SMaterialData& Data, uint64 Mask, const SMaterial& Default,
	TFunctionRef<FString (assets::SAssetId64)> TextureFile, std::span<const assets::SAssetId64> TextureIds, SMaterial& Live)
{
	ApplyMaterialData(Data, Mask, Default, [&TextureFile] (assets::SAssetId64 Id) { return !TextureFile(Id).IsEmpty(); }, TextureIds, Live);
}

#if FRT_WITH_DEV_TOOLS
/**
 * Decision 36's compare (dev only): the 18 authored fields - DiffuseAlbedo, BaseColorTexturePath, Metallic, Roughness,
 * Emissive, EmissiveIntensity, EmissiveTexturePath, MetallicRoughnessTexturePath, NormalTexturePath, NormalScale,
 * OcclusionTexturePath, OcclusionStrength, AlphaMode, AlphaCutoff, bDoubleSided, SpecularFactor, Ior, Transmission - and
 * the derived Flags, in that order; floats (colour channels included) by bit pattern, texture fields as given (the caller
 * passes the textures' mount paths where that matters: since M8 a decided field is empty and its texture is the bridge
 * entry's id, which the caller turns into its record's mount path). Not compared: Name, bAlphaBlend, the shader names,
 * the raster fields, SourcePath, LastWriteTime, RuntimeIndex, Version. nullopt when A and B agree; else the first
 * differing field, named as SMaterial's member, with both values ("Roughness: A 0.5 (3f000000), B 1 (3f800000)"). G7's
 * golden, D7's migrations and R7a's V1 checker use it.
 */
[[nodiscard]] FRT_CORE_API std::optional<FString> DiffMaterialFields (const SMaterial& A, const SMaterial& B);
#endif
}
