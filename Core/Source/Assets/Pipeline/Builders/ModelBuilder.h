#pragma once

#include "Core.h"
#include "Containers/String.h"


/**
 * The Model builder (AssetManager-Design §7.11, §11.3; M9a decisions 10, 16, 21, 48; pieces S0b and K9b): a `Model.Gltf`
 * record's main asset from its intermediate (IBuildContext::GetIntermediate) to the cooked model, a Header only
 * (Assets/Types/MeshTypes.h's model payload through CookedLayout.h's container): its import table - the mesh `{zero GUID,
 * the id of "mesh:#flat"}`, then one per Assimp material, `{zero GUID, the id of its label}` (IBuildContext::GetSubAssetId:
 * a renamed one's is an older label's), or the `SubAssets.Remap` target the record names for that label
 * (IBuildContext::GetSubAssetRemap: the one place Remap is applied, decision 16) - and the
 * payload indexing it. Name and bucket "Model", facet None, deterministic, thread-safe, cache Store; it keys no setting.
 * Registered in dev hosts and AssetTool (Pipeline/BuilderRegistry.cpp) once its BuilderVersions.inl row exists.
 *
 * S0b declares it; K9b implements it (ModelBuilder.cpp).
 */
namespace frt::assets
{
class IAssetBuilder;

inline constexpr FStringLiteral ModelBuilderName = "Model";

// The Model builder, a stateless singleton (any thread).
[[nodiscard]] FRT_CORE_API const IAssetBuilder& GetModelBuilder () noexcept;
}
