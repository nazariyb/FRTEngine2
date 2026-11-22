#pragma once

#include "Core.h"
#include "CoreTypes.h"


namespace frt::platform
{
struct SModuleImage;
}


/**
 * The builder registry (AssetManager-Design §7.2, the registry table of §6.1; M6 decisions 2, 15, 55; piece C6): every
 * IAssetBuilder by its stable name, Core's (Raw, DataAsset, DataTable) and a game module's, which register through
 * SGameTypeRegistrar::Builders (MakeBuilderRegistrar, Pipeline/Builders/AssetBuilder.h) and are forgotten at the module's
 * release barrier. Fixed storage; main thread.
 *
 * Stage-0 declaration (design M6 brief, S0 item 8): only what the core release listener calls (Engine/Engine.cpp). Piece
 * C6 owns this header and its .cpp and fills them in.
 */
namespace frt::assets
{
class FRT_CORE_API CBuilderRegistry
{
public:
	[[nodiscard]] static CBuilderRegistry& Get ();

	// Forgets every builder whose object lies in Image (the core release listener's ReleaseModule phase).
	void ReleaseModule (const platform::SModuleImage& Image);
};
}
