#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Graphics/Render/Material.h"


/**
 * frt.Material at run time (AssetManager-Design §14.1, §8.5, §8.9, §9.1; M7 decisions 3, 10, 22, 24; M9a decisions 4, 33, 35;
 * piece R7, then R9b): the asset type that loads a cooked material into its payload, the graphics::SMaterial itself.
 *
 * The material asset type (GetMaterialAssetType; frt.Material's SAssetTypeInfo::Runtime, registered with the core asset
 * types in every host, Assets/CoreAssetTypes.cpp): Decode (worker) checks the Header (MaterialData.h's layout: TypeVersion
 * MaterialTypeVersion, TypeId, the cook SchemaHash prefix), reads the mask and reads the stream into an SMaterialData in a
 * CAssetHeap block; Finalize (main thread) resolves the cooked texture imports to canonical ids (decision 22), makes the
 * payload through ApplyMaterialData's payload form (Graphics/Render/MaterialApply.h: what the asset decides over
 * SMaterial{}'s values, each decided texture its id, Flags' UseBaseColorTexture set when the base colour id has a record,
 * M8 decision 11), names it (dev: a document's file stem, a model material's "<model stem>:<label>") and frees the decoded
 * block; Unload frees the payload - a reload is a payload swap (decision 33): the shadow finalizes a new SMaterial, the swap
 * publishes it with ContentVersion + 1 and the old one unloads with bSwapped. The Loading and Failed placeholder is one
 * engine-owned SMaterial whose GPU table values equal the GPU scene's slot 0 (M7 decision 24). Pool: CpuData.
 *
 * M7's material bridge (one live SMaterial per GUID for the façade) is gone with the v10 bump (decision 35): the payload is
 * the material, handles name it, and the GPU scene keys its entries by the slot's HAsset (decision 31).
 */
namespace frt::assets
{
class IAssetType;
class ICatalog;

// The material asset type: frt.Material's loader, a stateless singleton.
[[nodiscard]] FRT_CORE_API const IAssetType& GetMaterialAssetType () noexcept;

/**
 * A transient material's Header chunk (decision 34; Core-internal): a cooked frt.Material, every leaf decided, holding
 * Material's 18 authored fields - what SRenderModel::FromMesh registers for a model without a material (SMaterial{}), and
 * the material façade for a path that resolves to no material (the caller's default, decision 5: a missing material renders
 * the default, its textures included) - so a transient material goes through the same Decode and Finalize as a cooked one.
 * Each texture id Catalog names by a persistent id (ICatalog::FindAssetId) is kept as a cooked document keeps it: an import
 * {GUID, sub-id} of the chunk's table, which Finalize resolves to the canonical id (and UseBaseColorTexture follows the base
 * colour's record); a texture no catalog names - none given, or an id no record holds - has no import to give and stays
 * null. Name is not written (a transient's payload takes its generator's name). An empty block when the frt.Material type
 * is not registered or no memory can be had. Any thread that may read Catalog.
 */
[[nodiscard]] FRT_CORE_API SAssetHeapBlock MakeTransientMaterialChunk (const graphics::SMaterial& Material, const ICatalog* Catalog = nullptr);
}
