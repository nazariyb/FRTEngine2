#pragma once

#include <filesystem>
#include <memory>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Functional/FunctionRef.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialData.h"
#include "Memory/Ref.h"


/**
 * frt.Material at run time (AssetManager-Design §14.1, §8.5, §8.9; M7 decisions 3, 4, 10, 22, 24; piece R7): the asset type
 * that loads a cooked material, and the bridge that keeps one live graphics::SMaterial per material GUID for the façade
 * (CMaterialLibrary) and for handles, until M9a re-keys the GPU scene and deletes the bridge.
 *
 * The material asset type (GetMaterialAssetType; frt.Material's SAssetTypeInfo::Runtime, registered with the core asset
 * types in every host, Assets/CoreAssetTypes.cpp): Decode (worker) checks the Header (MaterialData.h's layout: TypeVersion
 * MaterialTypeVersion, TypeId, the cook SchemaHash prefix), reads the mask and reads the stream into an SMaterialData in a
 * CAssetHeap block; Finalize (main thread) resolves the canonical texture ids, copies the decoded data, the mask and the ids
 * into the bridge entry and recomputes the live object through ApplyMaterialData (Graphics/Render/MaterialApply.h) with the
 * installed IRawFilePaths; the slot's payload pointer is the live object; Unload releases only the CpuData charge. The
 * Loading and Failed placeholder is one engine-owned SMaterial whose GPU table values equal slot 0's (decision 24). Pool:
 * CpuData. Finalize refuses without an installed bridge.
 *
 * The bridge (decisions 3, 4): one live SMaterial per GUID per stage, created at its first Finalize or its first façade
 * registration and kept until the bridge is destroyed, so no material address is ever reused within a stage, however it
 * was loaded and whether or not its slot unloaded meanwhile (the GPU scene keys MaterialEntries by `const SMaterial*`).
 * The asset stage owns it (created at start-up, destroyed in ShutDown after every slot unloaded) and installs it with
 * SetMaterialBridge, putting back at ShutDown whatever it found installed; a test installs its own (CScopedMaterialBridge), and Core-Test's main fails a test that leaves one
 * installed. Destroying the bridge drops only its references: a live object a model still holds stays valid. Main thread
 * only (§8.8, §17 R2): every member, and the installed pointer.
 */
namespace frt::assets
{
class IAssetType;
class IRawFilePaths;

// The material asset type: frt.Material's loader, a stateless singleton.
[[nodiscard]] FRT_CORE_API const IAssetType& GetMaterialAssetType () noexcept;

/**
 * What the bridge keeps per material GUID (decision 3; §14.1's sketch `SMaterialAsset`, whose name stays free for M9a's real
 * payload): copies, never pointers into a payload block. Shared: the live object (the slot's payload pointer is
 * Shared.Get()). PresentMask, Data and TextureIds: the last Finalize's decoded values (TextureIds: MaterialTextureCount
 * canonical ids in MaterialTextureLeaves' order, so M8 claims decided textures without reading anything again; empty
 * before the first Finalize). Default: the first registered caller default (bHasDefault), which every recompute starts
 * from; SMaterial{} without one.
 */
struct SMaterialBridgeEntry
{
	memory::TRefShared<graphics::SMaterial> Shared;
	uint64 PresentMask = 0u;
	graphics::SMaterialData Data;
	std::vector<SAssetId64> TextureIds;
	graphics::SMaterial Default;
	bool bHasDefault = false;
};

/**
 * The bridge between material assets and the live SMaterials the façade hands out (see the header comment). Its state is
 * behind one pointer, defined by the material asset type's file (Assets/Types/MaterialType.cpp). Main thread.
 */
class FRT_CORE_API CMaterialBridge
{
public:
	CMaterialBridge ();
	// Drops its references; every live object somebody still holds stays valid.
	~CMaterialBridge ();
	CMaterialBridge (const CMaterialBridge&) = delete;
	CMaterialBridge& operator= (const CMaterialBridge&) = delete;

	/**
	 * The façade's registration (decision 5): Id's live object, created on the first call (filled with Default, SourcePath
	 * set) or returned. The first default registered for Id wins; a later one is ignored. One registered after Id's first
	 * Finalize (a handle loaded it first, with no default) re-applies at once over it (Version + 1). SourcePath: the
	 * material's current file in dev, the requested path in Release (decision 10); kept from the first call.
	 */
	memory::TRefShared<graphics::SMaterial> RegisterDefault (SAssetId64 Id, const graphics::SMaterial& Default,
		const std::filesystem::path& SourcePath);

	/**
	 * The material asset type's Finalize (a shadow's included): Data, PresentMask and TextureIds (empty, or
	 * MaterialTextureCount canonical ids in MaterialTextureLeaves' order) copied into Id's entry, then the live object -
	 * created now when Id has none - recomputed through ApplyMaterialData over the entry's default with the installed
	 * IRawFilePaths turning ids into files (Version + 1). Returns the live object.
	 */
	memory::TRefShared<graphics::SMaterial> ApplyAsset (SAssetId64 Id, const graphics::SMaterialData& Data, uint64 PresentMask,
		std::span<const SAssetId64> TextureIds);

	// Id's live object, or empty when the bridge has none.
	[[nodiscard]] memory::TRefShared<graphics::SMaterial> FindLive (SAssetId64 Id) const;
	// Id's entry, or null; valid until the next call that adds an entry.
	[[nodiscard]] const SMaterialBridgeEntry* GetEntry (SAssetId64 Id) const;
	/**
	 * The entry whose live object is Live, or null for any other pointer, null included (M8 decision 10: the GPU scene asks
	 * which material asset a drawn SMaterial is, to claim the textures it decides by the entry's ids). A reverse map kept
	 * where the bridge creates and drops live objects, so the answer is O(1) and never stale; a live object's address is
	 * never reused within a stage (decision 4). Valid like GetEntry's.
	 */
	[[nodiscard]] const SMaterialBridgeEntry* FindByLive (const graphics::SMaterial* Live) const;
	// Every entry with a live object, in no particular order.
	void ForEachLive (TFunctionRef<void (SAssetId64 Id, const SMaterialBridgeEntry& Entry)> Visit) const;
	// How ids become texture files for ApplyMaterialData (the asset stage's: the registry's in dev, the cooked registry's
	// raw records in Release; decision 10). Null: none, every decided texture is empty. Must outlive its use.
	void SetRawFilePaths (const IRawFilePaths* Paths);
	[[nodiscard]] bool IsEmpty () const;

	/**
	 * Core-Test only (MaterialAbaTest, the brief's V3): with bDrop, the material asset type's Unload of a slot also drops
	 * that material's entry from this bridge - its reference to the live object included - as a bridge that let a freed
	 * slot's address be taken again would, so the ABA test can show that it detects reuse. Off by default (Unload drops
	 * nothing the bridge owns, decision 4); never called by engine code. Main thread.
	 */
	void SetUnloadDropsLiveForTest (bool bDrop) noexcept;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};

// The bridge the material asset type and the façade use (decision 4): the asset stage installs its own at start-up and,
// at ShutDown, puts back the bridge it found installed at start-up (null outside tests), as CScopedMaterialBridge does,
// so a test that holds a scoped bridge and also starts and stops a stage ends with its own bridge installed again
// (orchestrator decision after S0). A test installs its own through CScopedMaterialBridge. Null: none (Finalize
// refuses). Main thread.
FRT_CORE_API void SetMaterialBridge (CMaterialBridge* Bridge) noexcept;
[[nodiscard]] FRT_CORE_API CMaterialBridge* GetInstalledMaterialBridge () noexcept;
// How many times SetMaterialBridge has run in this process (CScopedMaterialBridge's included). Whoever notes it beside
// the installed bridge can tell later that the bridge was uninstalled meanwhile, even when another bridge has been
// allocated at the same address since (the material façade's attach, decision 48). Main thread.
[[nodiscard]] FRT_CORE_API uint64 GetMaterialBridgeInstallCount () noexcept;

/**
 * A bridge of its own, installed for the scope's life (tests and tools without a stage, decision 40): the constructor
 * creates and installs it, the destructor puts back what was installed before and destroys it. Main thread.
 */
class CScopedMaterialBridge
{
public:
	CScopedMaterialBridge ()
		: Bridge(std::make_unique<CMaterialBridge>())
		, Previous(GetInstalledMaterialBridge())
	{
		SetMaterialBridge(Bridge.get());
	}

	~CScopedMaterialBridge ()
	{
		frt_assert(GetInstalledMaterialBridge() == Bridge.get());
		SetMaterialBridge(Previous);
	}

	CScopedMaterialBridge (const CScopedMaterialBridge&) = delete;
	CScopedMaterialBridge& operator= (const CScopedMaterialBridge&) = delete;

	[[nodiscard]] CMaterialBridge& Get () const noexcept { return *Bridge; }
	CMaterialBridge* operator-> () const noexcept { return Bridge.get(); }

private:
	std::unique_ptr<CMaterialBridge> Bridge;
	CMaterialBridge* Previous = nullptr;
};
}
