#pragma once

#include "Core.h"
#include "Containers/String.h"


/**
 * The Texture builder (AssetManager-Design §7.11, §7.13, §11.3; M8 decisions 22, 23, 26, 47; pieces S0b and K8): an image
 * and its resolved settings in, the cooked texture out - the Header (Assets/Types/TextureTypes.h's payload through
 * CookedLayout.h's container), then its chunks in chunk order (`Mip<k>`, `Mip<k>Band<b>`, `Tail`), each bulk value a GPU
 * texture destination in the D3D12 copy layout. Name and bucket "Texture", facet Rhi (nothing is built for a target
 * without an RHI), deterministic, thread-safe, cache Store; the main asset builds in its resolved ColorSpace, a
 * `variant:<Space>` sub-asset in that space. Registered in dev hosts and AssetTool (Pipeline/BuilderRegistry.cpp) once
 * its BuilderVersions.inl row exists.
 *
 * S0b declares it; K8 implements it (TextureBuilder.cpp).
 */
namespace frt::assets
{
class IAssetBuilder;

inline constexpr FStringLiteral TextureBuilderName = "Texture";

// The Texture builder, a stateless singleton (any thread).
[[nodiscard]] FRT_CORE_API const IAssetBuilder& GetTextureBuilder () noexcept;
}
