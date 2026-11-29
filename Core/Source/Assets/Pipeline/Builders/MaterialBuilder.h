#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * The Material builder (AssetManager-Design §7.3, §7.11, §11.3, §14.1; M7 decisions 12, 13, 49; piece B7): a frt.Material
 * built into one value, its Header chunk with the payload inline - the present mask, then SMaterialData's cooked stream
 * (Graphics/Render/MaterialData.h has the layout and MaterialTypeVersion). Facet None, so one output serves every target.
 * Bucket "Material". Registered by CBuilderRegistry::RegisterCore (Pipeline/BuilderRegistry.cpp) beside DataAsset and
 * DataTable, with its own Assets/BuilderVersions.inl row.
 *
 * Inputs (decision 13): a `.frt` material document's tree (the type has no upgraders); from M9a an imported material
 * intermediate. A Material.Legacy `.frtmat.yml` is no input: that importer names no build (decision 15; the builder
 * converted one through ConvertLegacyMaterialTree, with a Build:Path input per legacy texture path, until piece C7d
 * deleted that input). `base:` (a Build|Declared edge without Path, decision 14) through IBuildContext::GetUpstream:
 * the base's output read back with reflect::ReadCookedTree, pruned to the keys its mask decides and layered as
 * [defaults, base, own document]; output mask = base mask | own present bits (ComputeMaterialPresentMask). Pure: a
 * builder source (Tools/Lint/CheckPipeline.py).
 */
namespace frt::assets
{
class IAssetBuilder;

inline constexpr FStringLiteral MaterialBuilderName = "Material";
inline constexpr FStringLiteral MaterialBucket = "Material";

// The Material builder, a stateless singleton (any thread).
[[nodiscard]] FRT_CORE_API const IAssetBuilder& GetMaterialBuilder () noexcept;
}
