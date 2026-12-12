#pragma once

// The fixture CGpuScene befriends (Graphics/Render/Scene/GpuScene.h; M8 decisions 10-13, M9a decisions 25, 26, 30-33): an
// Update's work on the scene's material and model entries without a device, in Update's order, for the tests that prove the
// entries (MaterialTypeTest, GpuSceneKeyTest, SceneExtractionTest). Not in Headless, whose Core compiles no GPU scene
// (Premake/Projects/core.lua).
//
// Materials. UpdateMaterials is an Update's material work: the next update number, a table dirtied by the texture pool's
// publications (M8 decision 13), slot 0 while the table is empty, EnsureMaterial for each drawn material slot in the
// table's two passes (the second only when the first dirtied the table), the undrawn entries' claims released (decision
// 12 (b)), the table's upload clearing the dirty flag. Update (dev builds) adds the check a requested Update runs as its
// last step. With no asset manager set, no texture claim is taken; a test that wants claims gives the scene's texture pool
// a device side (InitTextures) and sets one (CGpuScene::SetAssets). Changed is whether the Update changed what the scene
// shows (Update's return). Entries are keyed by the material's slot (M9a decision 31).
//
// Models. UpdateModels is an Update's model work, in its order (decision 26): the next update number, which the render
// context's frame follows (the BLAS queue's builds and UpdateCompaction read it: compaction at build frame + 3), the frame's
// instances, the geometry-use pass, then Tick (the test's residency tick: the streamable manager's TickGpu, which ticks the
// scene's GpuGeometry pool; a no-op Tick is an Update without one), the pool's publications, the due compactions, EnsureModel
// for each instance (its BLAS record found or queued), the scene's ServeBlases (M9b decision 16: the pool's one build site,
// then each entry's BLAS read again; it also sets the scene's HasDeferredBlasLanded, M9b decision 43 item 6, which the result
// reports), the scene's DropUndrawableInstances (the instances without published buffers dropped: no draw, no TLAS
// instance, decision 25; one with published buffers and no BLAS stays, drawn in raster and an inactive TLAS instance, M9b
// decision 17), and the 600-frame rule over the model entries. Its result counts the TLAS instances left, and lists
// them in the TLAS's order (each one's key and model, and whether it names a BLAS: over the fake device, which hands out no
// nvrhi structure, a BLAS the pool built shows as its bytes). EmissiveTriangles then builds the geometry table's rows over
// those instances with the scene's own code (BuildGeometryRows, which Update runs next): what each registers in the light
// tables. The scene's GpuGeometry pool runs over the test's device side
// (InitGeometry: Core-Test's FakeGeometryDevice) instead of the renderer's nvrhi ops; the test registers, attaches and
// installs it as CRenderer::AttachAssets does, and DropModelEntries before it releases the pool (CGpuScene::Shutdown's
// order, which a scene with no device skips).
//
// The key seam (dev builds): KeyBySlotIndex makes the scene's maps key a slot by its index alone, as a scene keyed by slot
// index would - for GpuSceneKeyTest to show that its ABA scenario fails under such keys. A scoped guard restores it.

#if !defined(FRT_HEADLESS)
#include <algorithm>
#include <initializer_list>
#include <span>
#include <utility>
#include <vector>

#include "Assets/Runtime/SlotTable.h"
#include "Functional/FunctionRef.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Graphics/Render/Scene/GpuGeometryPool.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Graphics/Render/Scene/GpuTexturePool.h"


namespace frt::test
{
class CGpuSceneTestAccess
{
public:
	// ---------------- materials ----------------

	static void UpdateMaterials (graphics::CGpuScene& Scene, std::initializer_list<assets::HAsset> Drawn, bool* Changed = nullptr)
	{
		++Scene.FrameNumber;
		Scene.bMaterialVersionChanged = false;
		bool bChanged = false;
		if (Scene.Textures.TakePublishedCount() > 0u)
		{
			Scene.bMaterialTableDirty = true;
			bChanged = true;
		}
		if (Scene.MaterialTable.empty())
		{
			Scene.MaterialTable.push_back({});
		}
		for (uint32 pass = 0u; pass < 2u; ++pass)
		{
			for (const assets::HAsset material : Drawn)
			{
				(void)Scene.EnsureMaterial(material, bChanged);
			}
			if (!Scene.bMaterialTableDirty)
			{
				break;
			}
		}
		Scene.ReleaseUndrawnClaims();
		bChanged = bChanged || Scene.bMaterialTableDirty;
		Scene.bMaterialTableDirty = false;
		if (Changed != nullptr)
		{
			*Changed = bChanged;
		}
	}

#if FRT_WITH_DEV_TOOLS
	static graphics::CGpuScene::SMaterialEntriesCheck Update (graphics::CGpuScene& Scene, std::initializer_list<assets::HAsset> Drawn,
		bool* Changed = nullptr)
	{
		UpdateMaterials(Scene, Drawn, Changed);
		return Scene.CheckMaterialEntries();
	}
#endif

	// Material's row of the table, for a test to spoil as a regression would.
	static gpu::SMaterialData& TableRow (graphics::CGpuScene& Scene, assets::HAsset Material)
	{
		return Scene.MaterialTable[Scene.MaterialEntries.at(Material).Index];
	}

	static uint32 RowIndex (const graphics::CGpuScene& Scene, assets::HAsset Material) { return Scene.MaterialEntries.at(Material).Index; }
	static size_t EntryCount (const graphics::CGpuScene& Scene) { return Scene.MaterialEntries.size(); }
	static bool HasMaterialEntry (const graphics::CGpuScene& Scene, assets::HAsset Material) { return Scene.MaterialEntries.contains(Material); }
	// The Update whose EnsureMaterial last saw Material's entry (0: none did).
	static uint64 EnsuredUpdate (const graphics::CGpuScene& Scene, assets::HAsset Material) { return Scene.MaterialEntries.at(Material).EnsuredUpdate; }
	// Whether Material's entry holds claims (taken by its last write and not released by the 600-update rule since).
	static bool HoldsClaims (const graphics::CGpuScene& Scene, assets::HAsset Material)
	{
		const auto& entry = Scene.MaterialEntries.at(Material);
		return entry.bClaimed && !entry.bReleased;
	}

	// The scene's GpuTextures pool over DeviceOps (Core-Test's fake) instead of the renderer's nvrhi device side.
	static void InitTextures (graphics::CGpuScene& Scene, graphics::ITextureDeviceOps& DeviceOps)
	{
		Scene.Textures.Initialize(DeviceOps);
	}

	// Material's entry's claim of texture slot Slot (0 base colour, 1 normal, 2 metallic-roughness, 3 emissive).
	static assets::HAsset ClaimSlot (const graphics::CGpuScene& Scene, assets::HAsset Material, uint32 Slot)
	{
		return Scene.MaterialEntries.at(Material).Claims[Slot].Slot;
	}

	static DirectX::XMFLOAT4 Average (const graphics::CGpuScene& Scene, assets::HAsset Material, uint32 Slot)
	{
		return Scene.GetTextureAverage(Material, Slot);
	}

	// Material's claim of texture slot Slot takes Other's request and slot for that texture slot, and its row Other's index
	// there, and the other way round; the ids stay. What a TakeClaims that updated a claim's id over a kept request would leave.
	static void SwapClaimRequests (graphics::CGpuScene& Scene, assets::HAsset Material, assets::HAsset Other, uint32 Slot)
	{
		auto& mine = Scene.MaterialEntries.at(Material);
		auto& theirs = Scene.MaterialEntries.at(Other);
		std::swap(mine.Claims[Slot].Handle, theirs.Claims[Slot].Handle);
		std::swap(mine.Claims[Slot].Slot, theirs.Claims[Slot].Slot);
		std::swap(TextureIndex(Scene.MaterialTable[mine.Index], Slot), TextureIndex(Scene.MaterialTable[theirs.Index], Slot));
	}

	// Material's claim of texture slot Slot loses its request and slot, and its row's index there is no SRV; the id stays. What a
	// claim taken while no manager was attached, and never released, would leave.
	static void DropClaimRequest (graphics::CGpuScene& Scene, assets::HAsset Material, uint32 Slot)
	{
		auto& entry = Scene.MaterialEntries.at(Material);
		entry.Claims[Slot].Handle.Release();
		entry.Claims[Slot].Slot = {};
		TextureIndex(Scene.MaterialTable[entry.Index], Slot) = graphics::rhi::InvalidDescriptorIndex;
	}

	// ---------------- models ----------------

	// The instances the scene was given since its last BeginFrame (ExtractRenderScene's), in order: for tests that check
	// extraction's instance list in every configuration.
	static const std::vector<graphics::SSceneInstance>& FrameInstances (const graphics::CGpuScene& Scene) { return Scene.FrameInstances; }

	// The scene's GpuGeometry pool over DeviceOps (Core-Test's FakeGeometryDevice) instead of the renderer's nvrhi ops.
	static void InitGeometry (graphics::CGpuScene& Scene, graphics::IGeometryDeviceOps& DeviceOps)
	{
		Scene.Geometry.Initialize(DeviceOps);
	}

	// One TLAS instance an UpdateModels left, in the TLAS's order (which is the instance buffer's: InstanceIndex()).
	struct STlasInstanceView
	{
		uint64 Key = 0u;            // its SSceneInstance::Key
		assets::HAsset Model;
		bool bBlas = false;         // it names a BLAS; without one it is inactive, drawn in raster only (M9b decision 17)
	};

	// What one UpdateModels did: the TLAS instances (and so the drawn instances) it left, whether it changed what the scene
	// shows, and those instances in order.
	struct SModelUpdate
	{
		uint32 TlasInstances = 0u;
		bool bChanged = false;
		bool bGeometryTableDirty = false;   // the Update would rebuild the geometry table (an entry's rows moved)
		// The scene's HasDeferredBlasLanded after it (ServeBlases' own): an instance's model that was an inactive instance the
		// last time it was one has its BLAS now, so the renderer restarts the path-traced histories (M9b decision 43 item 6, K2F)
		bool bDeferredBlasLanded = false;
		uint32 InactiveInstances = 0u;      // of TlasInstances, those with no BLAS (its record queued past this Update, or failed)
		std::vector<STlasInstanceView> Instances;
	};

	static SModelUpdate UpdateModels (graphics::CGpuScene& Scene, graphics::CRenderContext& Render, std::span<const graphics::SSceneInstance> Instances,
		TFunctionRef<void ()> Tick)
	{
		++Scene.FrameNumber;
		Render.FrameNumber = Scene.FrameNumber;
		SModelUpdate result;
		Scene.FrameInstances.assign(Instances.begin(), Instances.end());
		for (auto& [model, entry] : Scene.Models)
		{
			entry.Published = nullptr;
			entry.Blas = nullptr;
			entry.BlasBytes = 0u;   // HasBlas: EnsureModel sets it again from this Update's BLAS
		}
		Scene.AddGeometryUses();
		Tick();
		if (Scene.Geometry.TakePublishedCount() > 0u)
		{
			Scene.bGeometryTableDirty = true;
			result.bChanged = true;
		}
		Scene.Geometry.UpdateCompaction(Render);
		const uint32 blasBuiltBefore = Scene.Geometry.GetStats().BlasBuilt;
		for (const graphics::SSceneInstance& instance : Scene.FrameInstances)
		{
			(void)Scene.EnsureModel(Render, instance, result.bChanged);
		}
		Scene.ServeBlases(Render);
		result.bDeferredBlasLanded = Scene.HasDeferredBlasLanded();
		result.bChanged = result.bChanged || Scene.Geometry.GetStats().BlasBuilt != blasBuiltBefore;
		result.bGeometryTableDirty = Scene.bGeometryTableDirty;
		Scene.bGeometryTableDirty = false;   // the table's rebuild (Update's, which needs a device) consumed it
		Scene.DropUndrawableInstances();
		for (const graphics::SSceneInstance& instance : Scene.FrameInstances)
		{
			const bool bBlas = HasBlas(Scene.Models[instance.ModelHandle]);
			result.Instances.push_back(STlasInstanceView { instance.Key, instance.ModelHandle, bBlas });
			result.InactiveInstances += bBlas ? 0u : 1u;
		}
		Scene.ReleaseUndrawnModels();
		result.TlasInstances = static_cast<uint32>(Scene.FrameInstances.size());
		Scene.FrameInstances.clear();
		return result;
	}

	// What a model entry holds (its key Model): the mesh it holds a GPU use of, its published geometry facts this Update.
	struct SModelEntryView
	{
		assets::HAsset Mesh;
		bool bMeshUsed = false;
		uint32 ContentVersion = 0u;
		uint32 MeshContentVersion = 0u;
		uint32 SectionCount = 0u;
		uint64 TriangleCount = 0u;
		DirectX::XMFLOAT3 BoundsMin = {};
		DirectX::XMFLOAT3 BoundsMax = {};
		uint64 LastUsedFrame = 0u;
		bool bPublished = false;   // the last UpdateModels found published buffers
		bool bBlas = false;        // and a BLAS
		uint64 BlasBytes = 0u;     // that BLAS's bytes as the entry holds them (over the fake device, what names the structure)
	};

	static bool HasModelEntry (const graphics::CGpuScene& Scene, assets::HAsset Model) { return Scene.Models.contains(Model); }
	static size_t ModelEntryCount (const graphics::CGpuScene& Scene) { return Scene.Models.size(); }

	static SModelEntryView ModelEntry (const graphics::CGpuScene& Scene, assets::HAsset Model)
	{
		const auto& entry = Scene.Models.at(Model);
		SModelEntryView view;
		view.Mesh = entry.Mesh;
		view.bMeshUsed = entry.bMeshUsed;
		view.ContentVersion = entry.ContentVersion;
		view.MeshContentVersion = entry.MeshContentVersion;
		view.SectionCount = entry.SectionCount;
		view.TriangleCount = entry.TriangleCount;
		view.BoundsMin = entry.BoundsMin;
		view.BoundsMax = entry.BoundsMax;
		view.LastUsedFrame = entry.LastUsedFrame;
		view.bPublished = entry.Published != nullptr;
		view.bBlas = HasBlas(entry);
		view.BlasBytes = entry.BlasBytes;
		return view;
	}

	// The emitter triangles the light tables register for each of Instances (the TLAS instances the last UpdateModels left, in
	// its order, whose entries hold that Update's published buffers): the scene's own BuildGeometryRows over their models by
	// first use, as Update rebuilds the geometry table after its model work (row 0 of the material table first, as Update
	// makes it), then each instance's model entry's EmissiveTriangleCount, which is the instance's range of the emissive
	// triangles (Update's instance pass).
	static std::vector<uint32> EmissiveTriangles (graphics::CGpuScene& Scene, std::span<const graphics::SSceneInstance> Instances)
	{
		if (Scene.MaterialTable.empty())
		{
			Scene.MaterialTable.push_back({});
		}
		std::vector<const graphics::SSceneInstance*> order;
		for (const graphics::SSceneInstance& instance : Instances)
		{
			if (std::none_of(order.begin(), order.end(), [&instance] (const graphics::SSceneInstance* Seen) { return Seen->ModelHandle == instance.ModelHandle; }))
			{
				order.push_back(&instance);
			}
		}
		Scene.BuildGeometryRows(order);
		std::vector<uint32> counts;
		for (const graphics::SSceneInstance& instance : Instances)
		{
			counts.push_back(Scene.Models.at(instance.ModelHandle).EmissiveTriangleCount);
		}
		return counts;
	}

	// The flags the scene's BuildTlas passes to its TLAS build call for a description's DescriptionFlags (AllowEmptyInstances
	// ORed in, M9b decision 17): for the hardware test that builds a TLAS with an inactive instance as BuildTlas does.
	static nvrhi::rt::AccelStructBuildFlags TlasBuildCallFlags (nvrhi::rt::AccelStructBuildFlags DescriptionFlags)
	{
		return graphics::CGpuScene::TlasBuildCallFlags(DescriptionFlags);
	}

	// The update number (one per Update or UpdateModels/UpdateMaterials).
	static uint64 GetUpdateNumber (const graphics::CGpuScene& Scene) { return Scene.FrameNumber; }

	// Moves the update number on by Count without an Update, as Count Updates that drew nothing would: the next UpdateModels'
	// 600-update rule and the next UpdateMaterials' claim release see them.
	static void SkipUpdates (graphics::CGpuScene& Scene, uint64 Count) { Scene.FrameNumber += Count; }

	// Every model entry goes, its BLAS and GPU use released (CGpuScene::Shutdown's first step, which a scene with no device
	// skips): before the test releases the pool.
	static void DropModelEntries (graphics::CGpuScene& Scene)
	{
		for (auto& [model, entry] : Scene.Models)
		{
			Scene.Geometry.ReleaseBlas(model);
			if (entry.bMeshUsed)
			{
				Scene.Geometry.RemoveGpuUse(entry.Mesh);
			}
		}
		Scene.Models.clear();
	}

#if FRT_WITH_DEV_TOOLS
	// The key seam (see the header): every CGpuScene keys a slot by its index alone while it is set.
	static void SetKeyBySlotIndex (bool bBySlotIndex) { graphics::CGpuScene::bKeyBySlotIndexForTest = bBySlotIndex; }

	// SetKeyBySlotIndex(true) while it lives.
	class CKeyBySlotIndex
	{
	public:
		CKeyBySlotIndex () { SetKeyBySlotIndex(true); }
		~CKeyBySlotIndex () { SetKeyBySlotIndex(false); }
		CKeyBySlotIndex (const CKeyBySlotIndex&) = delete;
		CKeyBySlotIndex& operator= (const CKeyBySlotIndex&) = delete;
	};
#endif

private:
	// Whether the last UpdateModels gave the entry a BLAS: its structure, or over a fake device, which hands out no nvrhi
	// structure (SBlasGpu::AccelStruct null), the BLAS's bytes.
	template <typename TEntry>
	static bool HasBlas (const TEntry& Entry) { return Entry.Blas != nullptr || Entry.BlasBytes != 0u; }

	static uint32& TextureIndex (gpu::SMaterialData& Row, uint32 Slot)
	{
		uint32* const indices[] = { &Row.BaseColorTexture, &Row.NormalTexture, &Row.MetallicRoughnessTexture, &Row.EmissiveTexture };
		return *indices[Slot];
	}
};
}
#endif
