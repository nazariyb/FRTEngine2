#pragma once

#include <filesystem>
#include <memory>

#include "Core.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Containers/String.h"
// Complete type: game code passes an SMaterial default and receives TAssetPtr<SMaterial>.
#include "Graphics/Render/Material.h"


namespace frt
{
class CEngine;
}

namespace frt::test
{
class CMaterialTestAccess;   // Core-Test's fixture for the engine-only operations
}

namespace frt::assets
{
enum class EAssetTypeIndex : uint16;   // Assets/Registry/RegistryTypes.h
}


namespace frt::graphics
{
struct SMaterialLibraryAttach;   // Graphics/Render/MaterialLibraryAttach.h
struct SRenderModel;


/**
 * The materials game code asks for by file (AssetManager-Design §14.1, §8.11; M7 decisions 1, 5, 7, 9, 48; M9a decision 5): a
 * façade over frt.Material assets until module ABI 11 (M10), whose public surface is exactly LoadOrCreateMaterial.
 *
 * Game-facing (SGameContext::Materials), by reference only: every member is out of line and the state is behind one
 * pointer, so the class's size and members are never module ABI. LoadOrCreateMaterial's signature is pinned by
 * Core-Test/Engine/GameModuleAbiTest.cpp. Engine plumbing goes through CEngineAccess, which only CEngine, Core-Test's fixture
 * and SRenderModel::LoadFromFile (the model façade, which resolves through the same attached manager) construct.
 *
 * Attached (CEngineAccess::Attach), a path resolves through the catalog (former .frtmat.yml spellings through FormerPaths)
 * to the material asset, which loads with the current loading phase, or as one synchronous load outside one; the caller
 * holds it through the returned TAssetPtr. Nothing at run time writes a material file. Detached (never attached, or after
 * Attach({})), it reads no file, writes none, reports nothing and hands out null handles.
 *
 * Main thread only.
 */
class FRT_CORE_API CMaterialLibrary
{
public:
	CMaterialLibrary ();
	~CMaterialLibrary ();
	// One per host: what it handed out is shared through it.
	CMaterialLibrary (const CMaterialLibrary&) = delete;
	CMaterialLibrary& operator= (const CMaterialLibrary&) = delete;

	/**
	 * The material at MaterialPath (absolute), shared by every caller however the path is spelled. Inside a loading phase
	 * (CStreamableManager::IsInLoadingPhase) it returns at once and the phase's end completes the material; outside one it
	 * waits for that one load, counted as a synchronous load (LOAD002 under SyncLoadPolicy=Fail). DefaultMaterial is no
	 * longer applied (decision 5): the fields a document leaves undecided hold SMaterial{}'s values, and a default that
	 * differs from SMaterial{} is MIG002 once per (path, default), naming the fields to write into the document. A path that
	 * resolves to no material gives LOAD001 once and a transient material built from DefaultMaterial (its factors). Detached:
	 * a null handle.
	 */
	assets::TAssetPtr<SMaterial> LoadOrCreateMaterial (
		const std::filesystem::path& MaterialPath,
		const SMaterial& DefaultMaterial);

	/**
	 * The engine's operations (decision 1), as CStreamableManager::CEngineAccess: only CEngine, Core-Test's fixture and the
	 * model façade construct one, so no engine-only member is public on this game-facing class.
	 *   CMaterialLibrary::CEngineAccess(Library).Attach(SMaterialLibraryAttach { ... });
	 */
	class FRT_CORE_API CEngineAccess
	{
	public:
		// M7 decision 48: attaches the library to the asset manager In names, or detaches it (Attach({})); with a RecordFile
		// the material-use recording runs (decision 9). Every attach starts the façade over: it drops the requests it held
		// and the lines it logged and writes nothing to the stage; the detach, or an attach naming another file, writes the
		// recording.
		void Attach (const SMaterialLibraryAttach& In);
		// The requests the façades still hold (each until its load completes) and the transients they handed out, released:
		// CEngine::UnloadGameModuleForExit, before the exit's leak report, so the façade's own refs are no leak.
		void ReleaseRequests ();
		/**
		 * The façades' one rule (decision 5): the asset at Path (absolute) when it is of type Type - resolved through the
		 * attached manager (a mount path, FormerPaths followed), requested with the current loading phase (the façade holds
		 * the request until it completes, so the phase's end waits for it) or loaded now outside one (a synchronous load) -
		 * else LOAD001 once per path (missing, another type, outside every mount) and an invalid slot. Detached: invalid,
		 * nothing read. The caller takes its own ref (TAssetPtr::FromSlot) before anything else runs.
		 */
		[[nodiscard]] assets::HAsset LoadAsset (const std::filesystem::path& Path, assets::EAssetTypeIndex Type);

	private:
		friend class frt::CEngine;
		friend class frt::test::CMaterialTestAccess;
		friend struct frt::graphics::SRenderModel;

		explicit CEngineAccess (CMaterialLibrary& InLibrary) noexcept
			: Library(InLibrary)
		{}

		CMaterialLibrary& Library;
	};

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
