#pragma once

#include "Core.h"


/**
 * frt.Model at run time (AssetManager-Design §6.2, §8.5, §8.9, §9.1; M9a decisions 2, 21, 33, 36; pieces S0b and R9b): the
 * asset type that loads a cooked model (Assets/Types/MeshTypes.h's model Header) into its graphics::SRenderModel payload -
 * weak handles to its mesh and to its materials in Assimp index order, resolved at Finalize through the load's imports
 * (decision 2: the slot's private refs pin them; a Cached model whose mesh was made again in another slot is reloaded in its
 * own). Its slots are CpuData (it holds no GPU data: its mesh does). Its placeholders are a model with no mesh and no
 * material, Loading and Failed alike (decision 36). Until R9b its Decode and Finalize refuse ("arrives with R9b") and
 * nothing registers it as frt.Model's SAssetTypeInfo::Runtime (Assets/CoreAssetTypes.cpp). Main thread but Decode (§8.8).
 */
namespace frt::assets
{
class IAssetType;

// The model asset type: frt.Model's loader, a stateless singleton (R9b's; until then its Decode and Finalize refuse).
[[nodiscard]] FRT_CORE_API const IAssetType& GetModelAssetType () noexcept;
}
