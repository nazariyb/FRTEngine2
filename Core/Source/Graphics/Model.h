#pragma once

#include <cstddef>
#include <filesystem>

#include "Core.h"
#include "Mesh.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/AssetSpan.h"
#include "Containers/Array.h"
#include "ECS/ComponentRegistry.h"
#include "Memory/Ref.h"
#include "Render/Material.h"


namespace frt::graphics
{
class CMaterialLibrary;
}


namespace frt::graphics
{
/**
 * A model (AssetManager-Design §6.2, §8.5, §14.3; M9a decisions 2, 5, 34; module ABI from v10): the frt.Model payload. Weak
 * handles to its mesh and to its materials in the model's material order (a glTF's in Assimp index order, the appended
 * default last), resolved when the model loaded: the model's slot holds private refs to them, so a handle stays valid while
 * the payload lives, and Resolve() gives a TAssetPtr on the main thread. A null handle is an import that resolved to no
 * asset (the GPU scene draws the default material for it). Read-only: a payload is shared by every holder of its slot.
 * 32 bytes.
 */
struct SRenderModel
{
	assets::TAssetHandle<SMesh> Mesh;
	assets::TAssetSpan<assets::TAssetHandle<SMaterial>> Materials;

	/**
	 * The model at File (a path under the project's or the engine's Content/ mount), loaded through the asset manager
	 * Library is attached to - a façade until module ABI 11 (M10; decision 5): the path resolves to the model's id (in a
	 * package through the cooked paths, so the source need not exist), and the model loads with the current loading phase
	 * (inside BuildWorld: with the world), else as one synchronous load (LOAD002 under SyncLoadPolicy=Fail). A path that
	 * resolves to no frt.Model (missing, another type, outside every mount) logs LOAD001 once per path and gives a null
	 * handle; a detached library gives a null handle and reads nothing. The version-10 way: an FRT_ASSET constant,
	 * Context.WorldAssets.Preload, WaitUntilComplete, Context.Assets.TryGet<SRenderModel>.
	 */
	FRT_CORE_API static assets::TAssetPtr<SRenderModel> LoadFromFile (const std::filesystem::path& File, CMaterialLibrary& Library);
	/**
	 * A model of Mesh with one material (decision 34): the mesh completed through ComputeMeshDerived (its RT stream, bounds
	 * and section data) and registered as a transient frt.Mesh, then a transient frt.Model naming it and Material - with no
	 * material, a transient default SMaterial{} - Ready on return (Failed with LOAD001 when it cannot load). Each of the three
	 * shares the slot of an identical registration still held (asset-manager M9b decision 19: the same identity, bytes and
	 * imports), so calls with equal streams and sections share one mesh slot and its GPU buffers, every default material is
	 * one slot, and calls with the same mesh and material share one model; a shared payload never changes once loaded. A slot
	 * is freed once nothing holds it, so a world built again after its drop registers its transients anew. Main thread, while
	 * an asset stage runs; a null handle when none does.
	 */
	FRT_CORE_API static assets::TAssetPtr<SRenderModel> FromMesh (SMesh&& Mesh, assets::TAssetPtr<SMaterial> Material = {});
};

static_assert(sizeof(SRenderModel) == 32u && alignof(SRenderModel) == 8u);
static_assert(offsetof(SRenderModel, Mesh) == 0u && offsetof(SRenderModel, Materials) == 8u);

/**
 * An entity's model (decision 2): the strong handle, so a copy is one atomic AddRef (a world clone shares handles, decision
 * 45) and the model, its mesh and materials stay loaded while a component names it. Extraction draws a model only once it
 * is Ready.
 */
struct Comp_RenderModel
{
	assets::TAssetPtr<SRenderModel> Model;

	// When false the model is skipped by both raster draw and AS build. A legacy entity with a portal (CEntity::Portal)
	// ignores it: extraction shows its quad when the portal is enabled and the debug option bShowPortalMeshes is set
	// (graphics::IsLegacyInstance, M9b decision 24); an ECS entity's is read as any other's (ExtractMeshInstances).
	bool bVisible = true;

	// TODO: material overrides, bone pose, per-instance params.
};

static_assert(sizeof(Comp_RenderModel) == 12u && alignof(Comp_RenderModel) == 4u && offsetof(Comp_RenderModel, bVisible) == 8u);
}

FRT_DECLARE_COMPONENT_NAMED(frt::graphics::Comp_RenderModel, "Comp_RenderModel");
