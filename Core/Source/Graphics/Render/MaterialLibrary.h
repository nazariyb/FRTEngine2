#pragma once

#include <filesystem>
#include <memory>

#include "Core.h"
#include "Memory/Ref.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
// Complete type: game code receives TRefShared<SMaterial> by value and reads the material.
#include "Graphics/Render/Material.h"


namespace frt
{
class CEngine;
}

namespace frt::test
{
class CMaterialTestAccess;   // Core-Test's fixture for the engine-only operations
}


namespace frt::graphics
{
struct SMaterialLibraryAttach;   // Graphics/Render/MaterialLibraryAttach.h


/**
 * The materials game code asks for by file, one shared SMaterial per material (AssetManager-Design §14.1, §10.7; M7
 * decisions 1, 5-8, 48). From M7 a façade over frt.Material assets, until module ABI 11.
 *
 * Game-facing (SGameContext::Materials), by reference only: every member is out of line and the state is behind one
 * pointer, so the class's size and members are never module ABI. The public surface is LoadOrCreateMaterial, whose
 * signature Core-Test/Engine/GameModuleAbiTest.cpp pins, and ForEachMaterial (tools). Engine plumbing goes through
 * CEngineAccess, which only CEngine and Core-Test's fixture construct.
 *
 * Attached (CEngineAccess::Attach, decision 48), a material is a frt.Material asset: the path resolves through the catalog
 * (former .frtmat.yml spellings through FormerPaths), the material loads through the asset stage into the one live
 * SMaterial its GUID has for the stage's life (the bridge, Assets/Types/MaterialType.h), and the stage's Global set holds
 * it. Nothing at run time writes a material file; a missing material is a diagnostic plus a transient built from the
 * caller's default (decision 8). Detached (never attached, or after Attach({})), it hands out decision 8's transient: the
 * caller's default with its derived state, cached by path; it reads no file, writes none and reports nothing.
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
	 * The material at MaterialPath (absolute), shared by every caller, however the path is spelled; DefaultMaterial is
	 * what the material holds where its asset decides nothing (decision 4: the first default registered for a material
	 * wins). Attached, inside a loading phase (CStreamableManager::IsInLoadingPhase) it returns at once and the phase's end
	 * completes the material: between the call and the phase's end the returned material holds the caller's default, so
	 * nothing may read its fields in that window (only the GPU scene reads them, at frame time). Outside a phase it waits
	 * for that one load, counted as a synchronous load (LOAD002 under SyncLoadPolicy=Fail). Never null.
	 */
	memory::TRefShared<SMaterial> LoadOrCreateMaterial (
		const std::filesystem::path& MaterialPath,
		const SMaterial& DefaultMaterial);

	// Every material handed out, in no particular order: for tools and tests (the editor's smoke test edits one on a
	// scratch copy).
	void ForEachMaterial (TFunctionRef<void (const memory::TRefShared<SMaterial>&)> Visit) const;

	/**
	 * The engine's operations (decision 1), as CStreamableManager::CEngineAccess: only CEngine and Core-Test's fixture
	 * construct one, so no engine-only member is public on this game-facing class.
	 *   CMaterialLibrary::CEngineAccess(Library).Attach(SMaterialLibraryAttach { ... });
	 */
	class FRT_CORE_API CEngineAccess
	{
	public:
		// Decision 48: attaches the library to the asset stage In names, or detaches it (Attach({})). With the asset
		// manager, the stage's Global set and its installed bridge, materials load as assets; with a RecordFile the
		// material-use recording runs (decision 9); bBypassLoader and Builds are the dev bypass (decision 25). Every
		// attach starts the façade over: it drops the path cache, writes nothing to the stage and leaves every handed-out
		// TRefShared valid; the detach, or an attach naming another file, writes the recording.
		void Attach (const SMaterialLibraryAttach& In);

	private:
		friend class frt::CEngine;
		friend class frt::test::CMaterialTestAccess;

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
