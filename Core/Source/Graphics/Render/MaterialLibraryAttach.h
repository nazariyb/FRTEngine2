#pragma once

#include <filesystem>

#include "Core.h"


namespace frt::assets
{
class CAssetManager;
class CBuildService;
class CLoadSet;
class CMaterialBridge;
}


namespace frt::graphics
{
/**
 * What CEngine hands the material façade (CMaterialLibrary, Graphics/Render/MaterialLibrary.h) through
 * CMaterialLibrary::CEngineAccess::Attach (AssetManager-Design §14.1; M7 decision 48). Engine-only: no game-facing header
 * includes it, and no field of it is module ABI.
 *
 * CEngine attaches GetMaterials() - the renderer's library, or HeadlessMaterials - once both the library and the asset
 * stage exist, and detaches it (Attach({})) in CEngine::ShutDownAssetStage before the stage shuts down, so no pointer to a
 * dead stage is left (the editor's project-manager fallback shuts the stage down under a live renderer). A library never
 * attached, or attached with {}, is detached: tools and tests without a stage.
 *
 *   Assets         the stage's asset manager: path resolution (paths::ToMountPath, CAssetManager::Resolve) and requests
 *   GlobalSet      the stage's engine-owned Global set, which holds every material the façade handed out (decision 6)
 *   Bridge         the stage's installed material bridge (Assets/Types/MaterialType.h, decision 4)
 *   RecordFile     the material-use recording's file (decision 9; dev, empty for none), written at detach
 *   bBypassLoader  -Assets:Loader=0 (decision 25; dev hosts only, until M8)
 *   Builds         the stage's build service (dev; null in Release and in cooked mode), which only the bypass uses: it
 *                  calls CBuildService::EnsureNow and GetLocations, since CAssetManager exposes no build service. The
 *                  bypass reads the published value through a blocking I/O backend of its own
 *                  (platform::CreateBlockingIoBackend): the stage of a game or editor host reads through DirectStorage.
 *
 * G7 attaches with Assets and RecordFile only (the legacy library's recording); R7a with everything.
 */
struct SMaterialLibraryAttach
{
	assets::CAssetManager* Assets = nullptr;
	assets::CLoadSet* GlobalSet = nullptr;
	assets::CMaterialBridge* Bridge = nullptr;
	std::filesystem::path RecordFile;
	bool bBypassLoader = false;
	assets::CBuildService* Builds = nullptr;
};
}
