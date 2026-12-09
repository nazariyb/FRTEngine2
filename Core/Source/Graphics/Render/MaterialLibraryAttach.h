#pragma once

#include <filesystem>

#include "Core.h"


namespace frt::assets
{
class CAssetManager;
}


namespace frt::graphics
{
/**
 * What CEngine hands the façade (CMaterialLibrary, Graphics/Render/MaterialLibrary.h) through
 * CMaterialLibrary::CEngineAccess::Attach (AssetManager-Design §14.1; M7 decision 48; M9a decisions 5, 35). Engine-only: no
 * game-facing header includes it, and no field of it is module ABI.
 *
 * CEngine attaches GetMaterials() - the renderer's library, or HeadlessMaterials - once both the library and the asset
 * stage exist, and detaches it (Attach({})) in CEngine::ShutDownAssetStage before the stage shuts down, so no pointer to a
 * dead stage is left (the editor's project-manager fallback shuts the stage down under a live renderer). A library never
 * attached, or attached with {}, is detached: tools and tests without a stage.
 *
 *   Assets         the stage's asset manager: path resolution (paths::ToMountPath, CAssetManager::Resolve), requests and
 *                  the transients a missing material gets
 *   RecordFile     the material-use recording's file (M7 decision 9; dev, empty for none), written at detach
 *
 * M7's GlobalSet and Bridge went with the v10 bump (decision 35): a handed-out material is held by the TAssetPtr its caller
 * keeps, and its payload is the material.
 */
struct SMaterialLibraryAttach
{
	assets::CAssetManager* Assets = nullptr;
	std::filesystem::path RecordFile;
};
}
