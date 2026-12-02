#pragma once

#include "Core.h"
#include "Containers/String.h"


/**
 * The Mesh builder (AssetManager-Design §7.11, §7.13, §11.3; M9a decisions 9, 18, 20, 48; pieces S0b and K9b): a model's
 * `mesh:#flat` sub-asset from its intermediate (IBuildContext::GetIntermediate, Builders/ModelIntermediate.h) - the
 * flattened streams, ComputeMeshDerived's RT records, bounds and section fields (Assets/Types/MeshDerived.h) - to the cooked
 * mesh: the Header (Assets/Types/MeshTypes.h through CookedLayout.h's container), then `Vertices` and `Indices` (CPU), then
 * `RtVertices` (a GPU buffer destination; none for a target without an RHI). Name and bucket "Mesh", facet Rhi but not
 * bNeedsRhi (§7.13: the CPU section only without an RHI), deterministic, thread-safe, cache Store; it keys no setting
 * (ScaleFactor and Tangents are Translate's). Registered in dev hosts and AssetTool (Pipeline/BuilderRegistry.cpp) once its
 * BuilderVersions.inl row exists.
 *
 * S0b declares it; K9b implements it (MeshBuilder.cpp).
 */
namespace frt::assets
{
class IAssetBuilder;

inline constexpr FStringLiteral MeshBuilderName = "Mesh";

// The Mesh builder, a stateless singleton (any thread).
[[nodiscard]] FRT_CORE_API const IAssetBuilder& GetMeshBuilder () noexcept;
}
