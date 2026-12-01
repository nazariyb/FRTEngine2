// The material bridge and the material asset type (Assets/Types/MaterialType.h; AssetManager-Design §14.1, §8.9; M7
// decisions 3, 4, 10, 24; piece R7a). Invariants:
// - one live SMaterial per material GUID: the façade's registration and the asset type's Finalize share it, so a façade
//   load and a TAssetPtr<graphics::SMaterial> load of one material give the same object at the same address, whichever
//   comes first;
// - the first registered caller default wins; a default registered after the first Finalize (a handle loaded it first)
//   re-applies at once (Version + 1, the same address);
// - FindByLive (M8 decision 10) answers the entry of each live object, however it was made, and null for any other
//   pointer - null, a stranger, another bridge's object of the same id, an object whose entry was dropped;
// - every apply recomputes from scratch over the entry's default: a leaf the asset no longer decides falls back to the
//   default, Version is the live object's own + 1 (never a default's), SourcePath and LastWriteTime are the live object's;
// - a decided texture is the entry's canonical id and its string is empty (M8 decision 11; a null reference decides none
//   and overrides the default's texture); undecided ones keep the default's string; the base colour flag is set for a
//   decided id (a Finalize with no record for it clears it, AssetStageTest's cooked case sets it through a real catalog);
// - a handle to a material whose build fails holds the Failed placeholder, whose GPU table row equals the GPU scene's slot
//   0, with one LOAD001 line naming the referrer chain, while the façade's live object keeps the caller's default;
// - the GPU scene's regression check (CGpuScene::CheckMaterialEntries, decision 24; dev builds) compares the entries of
//   the bridge's live materials that the checked Update drew and counts the others as undrawn: a material no longer drawn
//   that reloads leaves it clean, and a drawn material with a wrong table row fails it (not in Headless, which has no GPU
//   scene);
// - the GPU scene's texture claims (M8 decisions 10, 12, 13; dev builds, not Headless; over the streamable manager's test
//   world, the real frt.Texture loader and the GpuTextures pool on the fake device): a material entry re-claimed across 10
//   alternating Version changes holds exactly one request per claimed slot, each claimed texture slot's public ref count
//   equals the entries claiming it, and each superseded slot goes Cached; once published, the row's index is the pool's
//   SRV, CheckTextureClaims finds every drawn entry current and a spoiled row stale, and a claim whose request names another
//   texture or that holds none stale; a slot with no claim (a decided null,
//   an empty default) answers no SRV and white; an entry undrawn for 600 Updates releases its claims (Cached), and drawn
//   again takes the same id silently, its row unchanged; drawn again while the pool is over budget, its claim is held (no
//   slot, no SRV, not stale) and once admitted takes its request's slot, and its row the published texture's SRV (decision
//   8); a caller default string is claimed by its mount path, its
//   `variant:<slot space>` first (decision 26), and one that resolved to nothing (one Info line) is claimed in the first
//   Update after its image's record appears (decision 10's retry: over the fake catalog, and over the real registry
//   once the file watcher brings the image in, where it builds, loads and publishes into the row); a
//   texture published in another space than its slot's logs MIG002 once per (texture, slot space) (decision 28); a claimed
//   texture whose load fails before the pool sees it (its Decode refuses it) shows the generated checker in its row from the
//   frame it fails, with one line per claiming material and slot (decision 18); a manager
//   set again after the renderer's detach, holding textures the released pool backed, is named in one error line (S1
//   row 38: only a new load makes them resident again), and the first attach names nothing.
// Each test installs its own bridge (a scoped one, or the stage's); none is left installed. The bridge's unit cases run in
// every configuration (it is compiled into Release); the stage's need the dev pipeline.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <unordered_map>

#include "Assets/Runtime/BoundedWaits.h"
#include "Graphics/MaterialStageWorld.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Types/MaterialType.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialData.h"
#include "Reflect/TypeRegistry.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <chrono>
#include <optional>
#include <thread>

#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/FakeIoBackend.h"
#include "Graphics/FakeTextureDevice.h"

#include "EnginePaths.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/TextureType.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Platform/IoBackend.h"
#endif

using namespace frt;
using namespace frt::graphics;


namespace
{
constexpr FStringLiteral GuidA = "a07c8f7e4a5b4c1d9e2f3a4b5c6d7e01";
constexpr FStringLiteral GuidB = "a07c8f7e4a5b4c1d9e2f3a4b5c6d7e02";
constexpr FStringLiteral GuidTexture = "a07c8f7e4a5b4c1d9e2f3a4b5c6d7e03";
constexpr FStringLiteral GuidNowhere = "a07c8f7e4a5b4c1d9e2f3a4b5c6d7eff";

assets::SAssetId64 Id (uint64 Value)
{
	return assets::SAssetId64 { Value };
}

// The GPU table row's values a material gives (CGpuScene::WriteMaterialData, texture indices aside), and the GPU scene's
// slot 0 (CGpuScene::Update: the neutral grey dielectric), as the brief's check of the Failed placeholder compares them.
struct SMaterialRow
{
	float BaseColor[4] = {};
	float Emissive[3] = {};
	float AlphaCutoff = 0.0f;
	float Metallic = 0.0f;
	float Roughness = 0.0f;
	float NormalScale = 0.0f;
	float SpecularFactor = 0.0f;
	uint32 Flags = 0u;
	float Ior = 0.0f;
	float Transmission = 0.0f;

	bool operator== (const SMaterialRow&) const = default;
};

SMaterialRow RowOf (const SMaterial& Material)
{
	SMaterialRow row;
	row.BaseColor[0] = Material.DiffuseAlbedo.R;
	row.BaseColor[1] = Material.DiffuseAlbedo.G;
	row.BaseColor[2] = Material.DiffuseAlbedo.B;
	row.BaseColor[3] = Material.DiffuseAlbedo.A;
	const float e = Material.IsEmissive() ? Material.EmissiveIntensity : 0.0f;
	row.Emissive[0] = Material.Emissive.R * e;
	row.Emissive[1] = Material.Emissive.G * e;
	row.Emissive[2] = Material.Emissive.B * e;
	row.AlphaCutoff = Material.AlphaCutoff;
	row.Metallic = Material.Metallic;
	row.Roughness = Material.Roughness;
	row.NormalScale = Material.NormalScale;
	row.SpecularFactor = Material.SpecularFactor;
	row.Flags = (Material.AlphaMode == EAlphaMode::Mask ? 1u : 0u) | (Material.AlphaMode == EAlphaMode::Blend ? 2u : 0u)
		| (Material.bDoubleSided ? 4u : 0u);
	row.Ior = Material.Ior;
	row.Transmission = Material.Transmission;
	return row;
}

SMaterialRow SlotZeroRow ()
{
	SMaterialRow row;
	row.BaseColor[0] = row.BaseColor[1] = row.BaseColor[2] = 0.8f;
	row.BaseColor[3] = 1.0f;
	row.Roughness = 0.6f;
	row.NormalScale = 1.0f;
	row.SpecularFactor = 1.0f;
	row.AlphaCutoff = 0.5f;
	row.Ior = 1.5f;
	return row;
}

SMaterial MakeDefault (float Roughness, float Metallic)
{
	SMaterial material;
	material.Roughness = Roughness;
	material.Metallic = Metallic;
	material.NormalTexturePath = "n.png";
	material.BaseColorTexturePath = "default-albedo.png";
	material.Version = 7u;
	return material;
}
}


TEST(MaterialBridgeTest, OneLiveObjectPerIdAndTheFirstRegisteredDefaultWins)
{
	FRT_TEST_MEMORY_POOL();
	const assets::CScopedMaterialBridge bridge;
	const std::filesystem::path file = std::filesystem::path("C:/Проєкт/Content") / FStringView("Цегла.frt").ToPath();
	const memory::TRefShared<SMaterial> first = bridge->RegisterDefault(Id(1u), MakeDefault(0.9f, 0.1f), file);
	const memory::TRefShared<SMaterial> again = bridge->RegisterDefault(Id(1u), MakeDefault(0.2f, 0.8f), {});
	const memory::TRefShared<SMaterial> other = bridge->RegisterDefault(Id(2u), MakeDefault(0.2f, 0.8f), {});
	ASSERT_TRUE(first && again && other);
	EXPECT_EQ(first.GetRawIgnoringLifetime(), again.GetRawIgnoringLifetime()) << "one live object per id";
	EXPECT_NE(first.GetRawIgnoringLifetime(), other.GetRawIgnoringLifetime());
	EXPECT_EQ(first->Roughness, 0.9f) << "the first default wins";
	EXPECT_EQ(first->Metallic, 0.1f);
	EXPECT_EQ(first->SourcePath, file) << "kept from the first registration";
	EXPECT_EQ(first->Name, "Цегла") << "no name in the default: the file's stem";
	EXPECT_TRUE(first->Flags.HasFlag(EMaterialFlags::UseBaseColorTexture)) << "the derived state of the default";
	EXPECT_EQ(first->Version, 2u) << "the live object's own Version + 1, never the default's 7";
	EXPECT_EQ(bridge->FindLive(Id(1u)).GetRawIgnoringLifetime(), first.GetRawIgnoringLifetime());
	const assets::SMaterialBridgeEntry* entry = bridge->GetEntry(Id(1u));
	ASSERT_NE(entry, nullptr);
	EXPECT_TRUE(entry->bHasDefault);
	EXPECT_EQ(entry->Default.Roughness, 0.9f);
	EXPECT_TRUE(entry->TextureIds.empty()) << "no Finalize yet";
	EXPECT_FALSE(bridge->FindLive(Id(3u)));
	EXPECT_EQ(bridge->GetEntry(Id(3u)), nullptr);
	uint32 visited = 0u;
	bridge->ForEachLive([&] (assets::SAssetId64, const assets::SMaterialBridgeEntry&) { ++visited; });
	EXPECT_EQ(visited, 2u);
	EXPECT_FALSE(bridge->IsEmpty());
}

// M8 decision 10: the GPU scene asks which material asset a drawn SMaterial is (CMaterialBridge::FindByLive).
TEST(MaterialBridgeTest, FindByLiveAnswersEachLiveObjectsEntryAndNothingForAnyOtherPointer)
{
	FRT_TEST_MEMORY_POOL();
	const assets::CScopedMaterialBridge bridge;
	const memory::TRefShared<SMaterial> registered = bridge->RegisterDefault(Id(1u), MakeDefault(0.9f, 0.1f), "C:/A.frt");
	const SMaterialData data;
	const memory::TRefShared<SMaterial> applied = bridge->ApplyAsset(Id(2u), data, 0u, {});
	ASSERT_TRUE(registered && applied);
	EXPECT_EQ(bridge->FindByLive(registered.GetRawIgnoringLifetime()), bridge->GetEntry(Id(1u))) << "made by a registration";
	EXPECT_EQ(bridge->FindByLive(applied.GetRawIgnoringLifetime()), bridge->GetEntry(Id(2u))) << "made by a Finalize";
	(void)bridge->ApplyAsset(Id(1u), data, 0u, {});
	EXPECT_EQ(bridge->FindByLive(registered.GetRawIgnoringLifetime()), bridge->GetEntry(Id(1u))) << "an apply keeps the live object";

	const SMaterial stranger;
	EXPECT_EQ(bridge->FindByLive(&stranger), nullptr) << "no live object of this bridge";
	EXPECT_EQ(bridge->FindByLive(nullptr), nullptr);
	{
		assets::CMaterialBridge other;
		const memory::TRefShared<SMaterial> foreign = other.RegisterDefault(Id(1u), MakeDefault(0.5f, 0.5f), "C:/B.frt");
		EXPECT_EQ(bridge->FindByLive(foreign.GetRawIgnoringLifetime()), nullptr) << "another bridge's live object, of the same id";
		EXPECT_EQ(other.FindByLive(foreign.GetRawIgnoringLifetime()), other.GetEntry(Id(1u)));
	}

	// The ABA test's seam drops an entry with its live object's mapping; the object itself stays alive (held here).
	bridge->SetUnloadDropsLiveForTest(true);
	assets::SUnloadContext context;
	context.Id = Id(1u);
	assets::GetMaterialAssetType().Unload(const_cast<SMaterial*>(registered.GetRawIgnoringLifetime()), context);
	EXPECT_EQ(bridge->GetEntry(Id(1u)), nullptr);
	EXPECT_EQ(bridge->FindByLive(registered.GetRawIgnoringLifetime()), nullptr) << "a dropped entry is not found";
	EXPECT_EQ(bridge->FindByLive(applied.GetRawIgnoringLifetime()), bridge->GetEntry(Id(2u)));
	const memory::TRefShared<SMaterial> again = bridge->RegisterDefault(Id(1u), MakeDefault(0.9f, 0.1f), "C:/A.frt");
	EXPECT_NE(again.GetRawIgnoringLifetime(), registered.GetRawIgnoringLifetime()) << "a new live object for the id";
	EXPECT_EQ(bridge->FindByLive(again.GetRawIgnoringLifetime()), bridge->GetEntry(Id(1u)));
}

TEST(MaterialBridgeTest, ALateDefaultReAppliesOverTheAssetsValuesAtOnceAtTheSameAddress)
{
	FRT_TEST_MEMORY_POOL();
	const assets::CScopedMaterialBridge bridge;
	SMaterialData data;
	data.Roughness = 0.25f;
	const uint64 mask = GetMaterialLeafBit(EMaterialLeaf::Roughness);
	// A handle loaded it first: no default, so SMaterial{} under the asset's values.
	const memory::TRefShared<SMaterial> live = bridge->ApplyAsset(Id(1u), data, mask, {});
	ASSERT_TRUE(live);
	const SMaterial* const address = live.GetRawIgnoringLifetime();
	EXPECT_EQ(live->Roughness, 0.25f);
	EXPECT_EQ(live->Metallic, 0.0f);
	const uint32 version = live->Version;

	const memory::TRefShared<SMaterial> registered = bridge->RegisterDefault(Id(1u), MakeDefault(0.9f, 0.5f), "C:/Material.frt");
	EXPECT_EQ(registered.GetRawIgnoringLifetime(), address) << "the same live object";
	EXPECT_EQ(live->Roughness, 0.25f) << "the asset decides it";
	EXPECT_EQ(live->Metallic, 0.5f) << "the late default fills what the asset does not decide";
	EXPECT_EQ(live->NormalTexturePath, "n.png");
	EXPECT_EQ(live->Version, version + 1u) << "re-applied at once";
	EXPECT_EQ(live->SourcePath, std::filesystem::path("C:/Material.frt"));

	(void)bridge->RegisterDefault(Id(1u), MakeDefault(0.1f, 0.9f), "C:/Other.frt");
	EXPECT_EQ(live->Metallic, 0.5f) << "a second default is ignored";
	EXPECT_EQ(live->Version, version + 1u);
}

TEST(MaterialBridgeTest, EachApplyRecomputesFromScratchWithTheLiveObjectsOwnVersion)
{
	FRT_TEST_MEMORY_POOL();
	const assets::CScopedMaterialBridge bridge;
	const memory::TRefShared<SMaterial> live = bridge->RegisterDefault(Id(1u), MakeDefault(0.9f, 0.1f), "C:/Material.frt");
	const SMaterial* const address = live.GetRawIgnoringLifetime();
	const uint32 version = live->Version;

	SMaterialData data;
	data.Roughness = 0.25f;
	data.Specular.Ior = 1.33f;
	(void)bridge->ApplyAsset(Id(1u), data, GetMaterialLeafBit(EMaterialLeaf::Roughness) | GetMaterialLeafBit(EMaterialLeaf::SpecularIor), {});
	EXPECT_EQ(live->Roughness, 0.25f);
	EXPECT_EQ(live->Ior, 1.33f);
	EXPECT_EQ(live->Version, version + 1u);

	// The roughness key deleted from the file: the reload decides only the IOR, and the roughness falls back to the default.
	(void)bridge->ApplyAsset(Id(1u), data, GetMaterialLeafBit(EMaterialLeaf::SpecularIor), {});
	EXPECT_EQ(live.GetRawIgnoringLifetime(), address);
	EXPECT_EQ(live->Roughness, 0.9f) << "a deleted key falls back to the caller's default";
	EXPECT_EQ(live->Ior, 1.33f);
	EXPECT_EQ(live->Version, version + 2u) << "n + 1, then n + 2, from the live object's own";
	EXPECT_EQ(live->SourcePath, std::filesystem::path("C:/Material.frt")) << "the live object's own";
	const assets::SMaterialBridgeEntry* entry = bridge->GetEntry(Id(1u));
	ASSERT_NE(entry, nullptr);
	EXPECT_EQ(entry->PresentMask, GetMaterialLeafBit(EMaterialLeaf::SpecularIor));
	EXPECT_EQ(entry->Data.Specular.Ior, 1.33f) << "a copy of the decoded data";
	EXPECT_EQ(entry->TextureIds.size(), MaterialTextureCount);
}

// M8 decision 11: a texture the asset decides is the entry's canonical id, and its string is empty (the GPU scene claims the
// id); an undecided one keeps the caller default's string; the base colour flag is set for a decided id (no Finalize found it
// without a record) exactly as the file the bridge wrote before M8 was non-empty, and a decided null clears it.
TEST(MaterialBridgeTest, DecidedTexturesAreTheEntrysIdsWithEmptyStringsAndUndecidedOnesKeepTheDefaultsString)
{
	FRT_TEST_MEMORY_POOL();
	const assets::CScopedMaterialBridge bridge;
	(void)bridge->RegisterDefault(Id(1u), MakeDefault(0.9f, 0.1f), "C:/Проєкт/Content/Material.frt");

	SMaterialData data;
	data.Albedo.Texture.Id = Id(11u);
	data.Emissive.Texture.Id = Id(12u);
	const uint64 mask = GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture) | GetMaterialLeafBit(EMaterialLeaf::EmissiveTexture)
		| GetMaterialLeafBit(EMaterialLeaf::MetallicRoughnessTexture);
	const memory::TRefShared<SMaterial> live = bridge->ApplyAsset(Id(1u), data, mask, {});
	EXPECT_EQ(live->BaseColorTexturePath, "") << "a decided texture is its id: no string";
	EXPECT_EQ(live->EmissiveTexturePath, "");
	EXPECT_EQ(live->MetallicRoughnessTexturePath, "") << "a decided null";
	EXPECT_EQ(live->NormalTexturePath, "n.png") << "an undecided texture keeps the default's string";
	EXPECT_TRUE(live->Flags.HasFlag(EMaterialFlags::UseBaseColorTexture)) << "a decided base colour texture";
	const std::vector<assets::SAssetId64> expected = { Id(11u), Id(12u), {}, {}, {} };
	EXPECT_EQ(bridge->GetEntry(Id(1u))->TextureIds, expected) << "the canonical ids, in MaterialTextureLeaves' order";

	// A decided null over the default's albedo texture overrides it (decision 12).
	SMaterialData none;
	(void)bridge->ApplyAsset(Id(1u), none, GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture), {});
	EXPECT_EQ(live->BaseColorTexturePath, "");
	EXPECT_FALSE(live->Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
}

TEST(MaterialBridgeTest, ThePlaceholderOfAMaterialSlotHasTheGpuScenesSlotZeroRow)
{
	FRT_TEST_MEMORY_POOL();
	const assets::IAssetType& type = assets::GetMaterialAssetType();
	const auto* loading = static_cast<const SMaterial*>(type.GetPlaceholder(assets::EPlaceholder::Loading, reflect::core_types::Get().Material,
		reflect::InvalidTypeId));
	const auto* failed = static_cast<const SMaterial*>(type.GetPlaceholder(assets::EPlaceholder::Failed, reflect::core_types::Get().Material,
		reflect::InvalidTypeId));
	ASSERT_NE(loading, nullptr);
	EXPECT_EQ(loading, failed) << "one engine-owned placeholder serves Loading and Failed";
	EXPECT_EQ(RowOf(*failed), SlotZeroRow());
	EXPECT_TRUE(failed->BaseColorTexturePath.IsEmpty() && failed->NormalTexturePath.IsEmpty() && failed->MetallicRoughnessTexturePath.IsEmpty()
		&& failed->EmissiveTexturePath.IsEmpty()) << "no texture, as slot 0 has none";
	EXPECT_NE(RowOf(SMaterial {}), SlotZeroRow()) << "the check can fail: SMaterial{}'s row is not slot 0's";
}


// The GPU scene is not compiled into Headless Core (Premake/Projects/core.lua).
#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
namespace frt::test
{
// The fixture CGpuScene befriends (Graphics/Render/Scene/GpuScene.h): an Update's work on the material entries without a
// device, in Update's order - the next update number, a table dirtied by the pool's publications (M8 decision 13), slot 0
// while the table is empty, EnsureMaterial for each drawn material in the table's two passes (the second only when the
// first dirtied the table), the undrawn entries' claims released (decision 12 (b)), the table's upload clearing the dirty
// flag - then the check a requested Update runs as its last step. With no asset manager set, no texture claim is taken; a
// test that wants claims gives the scene's pool a device side (InitTextures) and sets one (CGpuScene::SetAssets). Changed
// is whether the Update changed what the scene shows (Update's return).
class CGpuSceneTestAccess
{
public:
	static graphics::CGpuScene::SMaterialEntriesCheck Update (graphics::CGpuScene& Scene, std::initializer_list<const SMaterial*> Drawn,
		bool* Changed = nullptr)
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
			for (const SMaterial* material : Drawn)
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
		return Scene.CheckMaterialEntries();
	}

	// Material's row of the table, for a test to spoil as a regression would.
	static gpu::SMaterialData& TableRow (graphics::CGpuScene& Scene, const SMaterial& Material)
	{
		return Scene.MaterialTable[Scene.MaterialEntries.at(&Material).Index];
	}

	// The scene's GpuTextures pool over DeviceOps (Core-Test's fake) instead of the renderer's nvrhi device side.
	static void InitTextures (graphics::CGpuScene& Scene, graphics::ITextureDeviceOps& DeviceOps)
	{
		Scene.Textures.Initialize(DeviceOps);
	}

	// Material's entry's claim of texture slot Slot (0 base colour, 1 normal, 2 metallic-roughness, 3 emissive).
	static assets::HAsset ClaimSlot (const graphics::CGpuScene& Scene, const SMaterial& Material, uint32 Slot)
	{
		return Scene.MaterialEntries.at(&Material).Claims[Slot].Slot;
	}

	static DirectX::XMFLOAT4 Average (const graphics::CGpuScene& Scene, const SMaterial& Material, uint32 Slot)
	{
		return Scene.GetTextureAverage(&Material, Slot);
	}

	// Material's claim of texture slot Slot takes Other's request and slot for that texture slot, and its row Other's index
	// there, and the other way round; the ids stay. What a TakeClaims that updated a claim's id over a kept request would leave.
	static void SwapClaimRequests (graphics::CGpuScene& Scene, const SMaterial& Material, const SMaterial& Other, uint32 Slot)
	{
		auto& mine = Scene.MaterialEntries.at(&Material);
		auto& theirs = Scene.MaterialEntries.at(&Other);
		std::swap(mine.Claims[Slot].Handle, theirs.Claims[Slot].Handle);
		std::swap(mine.Claims[Slot].Slot, theirs.Claims[Slot].Slot);
		std::swap(TextureIndex(Scene.MaterialTable[mine.Index], Slot), TextureIndex(Scene.MaterialTable[theirs.Index], Slot));
	}

	// Material's claim of texture slot Slot loses its request and slot, and its row's index there is no SRV; the id stays. What a
	// claim taken while no manager was attached, and never released, would leave.
	static void DropClaimRequest (graphics::CGpuScene& Scene, const SMaterial& Material, uint32 Slot)
	{
		auto& entry = Scene.MaterialEntries.at(&Material);
		entry.Claims[Slot].Handle.Release();
		entry.Claims[Slot].Slot = {};
		TextureIndex(Scene.MaterialTable[entry.Index], Slot) = graphics::rhi::InvalidDescriptorIndex;
	}

private:
	static uint32& TextureIndex (gpu::SMaterialData& Row, uint32 Slot)
	{
		uint32* const indices[] = { &Row.BaseColorTexture, &Row.NormalTexture, &Row.MetallicRoughnessTexture, &Row.EmissiveTexture };
		return *indices[Slot];
	}
};
}


// Decision 24's check after the M7 review (F6): the GPU scene never erases a material entry and brings one up to date only
// in an Update that draws its material, so the check compares only the entries the checked Update drew, and counts the
// others as undrawn. A material drawn once, then no longer drawn, then reloaded (Version + 1) leaves the check clean; a
// drawn material whose table row is wrong still fails it; drawn again, the reloaded material's entry catches up and is
// compared.
TEST(MaterialBridgeTest, TheGpuScenesEntriesCheckLeavesAnUndrawnReloadedMaterialOutAndStillFailsADrawnWrongRow)
{
	FRT_TEST_MEMORY_POOL();
	using test::CGpuSceneTestAccess;
	const assets::CScopedMaterialBridge bridge;
	SMaterial factorsOnly;
	factorsOnly.Roughness = 0.9f;
	factorsOnly.Metallic = 0.1f;
	const memory::TRefShared<SMaterial> drawn = bridge->RegisterDefault(Id(1u), factorsOnly, "C:/Drawn.frt");
	const memory::TRefShared<SMaterial> dropped = bridge->RegisterDefault(Id(2u), factorsOnly, "C:/Dropped.frt");
	graphics::CGpuScene scene;

	graphics::CGpuScene::SMaterialEntriesCheck check = CGpuSceneTestAccess::Update(scene, { drawn.GetRawIgnoringLifetime(), dropped.GetRawIgnoringLifetime() });
	EXPECT_EQ(check.Checked, 2u);
	EXPECT_EQ(check.Undrawn, 0u);
	EXPECT_EQ(check.Mismatched, 0u) << check.FirstMismatch.CStr();

	// Its last instance goes away, then it reloads: nothing draws its entry, which keeps the Version it was drawn with.
	(void)CGpuSceneTestAccess::Update(scene, { drawn.GetRawIgnoringLifetime() });
	SMaterialData data;
	data.Roughness = 0.25f;
	const uint32 version = dropped->Version;
	(void)bridge->ApplyAsset(Id(2u), data, GetMaterialLeafBit(EMaterialLeaf::Roughness), {});
	ASSERT_EQ(dropped->Version, version + 1u);
	check = CGpuSceneTestAccess::Update(scene, { drawn.GetRawIgnoringLifetime() });
	EXPECT_EQ(check.Mismatched, 0u) << "an undrawn material's stale entry is no failure: " << check.FirstMismatch.CStr();
	EXPECT_EQ(check.Checked, 1u) << "only the drawn material compared";
	EXPECT_EQ(check.Undrawn, 1u) << "the undrawn one counted apart";

	// A drawn material's row spoiled, as a missed table write would leave it: the check still fails it.
	CGpuSceneTestAccess::TableRow(scene, *drawn).Roughness = 0.5f;
	check = CGpuSceneTestAccess::Update(scene, { drawn.GetRawIgnoringLifetime() });
	EXPECT_EQ(check.Mismatched, 1u);
	EXPECT_EQ(check.Checked, 1u);
	EXPECT_TRUE(check.FirstMismatch.Contains("table row")) << check.FirstMismatch.CStr();

	// Drawn again, the reloaded material's entry catches up (its Version moved, so the table is written again) and is
	// compared with the other.
	check = CGpuSceneTestAccess::Update(scene, { drawn.GetRawIgnoringLifetime(), dropped.GetRawIgnoringLifetime() });
	EXPECT_EQ(check.Checked, 2u);
	EXPECT_EQ(check.Undrawn, 0u);
	EXPECT_EQ(check.Mismatched, 0u) << check.FirstMismatch.CStr();
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(scene, *dropped).Roughness, 0.25f);
}


namespace
{
constexpr double ClaimWaitSeconds = 10.0;

uint32 CountLines (const test::CLogCapture& Capture, FStringView Text)
{
	return static_cast<uint32>(std::count_if(Capture.GetEntries().begin(), Capture.GetEntries().end(),
		[&] (const test::CLogCapture::SEntry& Entry) { return Entry.Line.Contains(Text); }));
}

FString DescribeLines (const test::CLogCapture& Capture)
{
	FString text;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		text += entry.Line;
	}
	return text;
}

/**
 * The GPU scene as the renderer attaches it (M8 decisions 5, 10), over the streamable manager's test world: frt.Texture
 * registered, the scene's GpuTextures pool on the fake device registered with the manager, attached to its dispatcher and
 * installed; a scoped material bridge; an asset manager over the world's catalog set on the scene (Attach). Frame() is one
 * engine frame: the full Pump, the GPU tick, then the scene's material work for the drawn materials (CGpuSceneTestAccess::
 * Update). Detach() is the renderer's detach: the claims dropped, the drain, the pump until idle, unregistered, released; the
 * destructor detaches when attached.
 */
class CClaimWorld
{
public:
	CClaimWorld ()
		: World(MakeDesc())
	{
		TextureIndex = World.Types.Registry.Register(assets::GetTextureAssetType().GetInfo());
		test::CGpuSceneTestAccess::InitTextures(Scene, Device);
		Render.ExternalWaits = &Waits;
		assets::SAssetManagerDesc front;
		front.Catalog = &World.Catalog;
		front.Streamable = &World.Get();
		Assets = std::make_unique<assets::CAssetManager>(front);
		Attach();
	}

	~CClaimWorld ()
	{
		Detach();
		Assets.reset();
	}

	// As CRenderer::AttachAssets attaches a manager: the pool registered, the device and the dispatcher given, the pool
	// installed, the manager set on the scene.
	void Attach ()
	{
		Engine().RegisterPool(Scene.GetTextures());
		Engine().AttachGpuDevice(&DeviceToken);
		Scene.GetTextures().Attach(Engine().GetIoDispatcher(), assets::SGpuResidencyDesc {});
		Installed.emplace(Scene.GetTextures());
		Scene.SetAssets(Assets.get());
		bAttached = true;
	}

	// As CRenderer::AttachAssets(nullptr) detaches (M8 decision 16); nothing when not attached.
	void Detach ()
	{
		if (!bAttached)
		{
			return;
		}
		bAttached = false;
		Scene.ReleaseAssetClaims();
		Scene.SetAssets(nullptr);
		(void)Scene.GetTextures().DrainForDetach(ClaimWaitSeconds);
		(void)World.Get().PumpUntil([&] { return World.Get().IsIdle(); }, ClaimWaitSeconds, assets::EPumpScope::Frame);
		Engine().UnregisterPool(Scene.GetTextures());
		Installed.reset();
		Scene.GetTextures().ReleaseAll();
		Engine().AttachGpuDevice(nullptr);
	}

	CClaimWorld (const CClaimWorld&) = delete;
	CClaimWorld& operator= (const CClaimWorld&) = delete;

	[[nodiscard]] assets::CStreamableManager::CEngineAccess Engine () { return test::CStreamableTestAccess::Engine(World.Get()); }

	// Texture N: a 64x64 synthetic cooked texture in Space.
	assets::SAssetId64 AddTexture (uint32 N, assets::ETextureColorSpace Space = assets::ETextureColorSpace::Srgb)
	{
		const assets::SAssetId64 id = test::TestId(N);
		World.AddAsset(id, TextureIndex, test::MakeSyntheticTexture(64u, 64u, 0u, Space, N).GetChunkTexts());
		return id;
	}

	// Texture N with its cooked header's magic damaged: its Decode refuses it, so its slot fails before the pool sees it.
	assets::SAssetId64 AddBrokenTexture (uint32 N)
	{
		const assets::SAssetId64 id = test::TestId(N);
		test::SSyntheticTexture texture = test::MakeSyntheticTexture(64u, 64u, 0u, assets::ETextureColorSpace::Srgb, N);
		texture.Chunks[0][0] ^= 0x20u;
		World.AddAsset(id, TextureIndex, texture.GetChunkTexts());
		return id;
	}

	// Material Id deciding its albedo texture (null: decides none), through the bridge as a Finalize applies it (Version + 1).
	const SMaterial* SetAlbedo (assets::SAssetId64 Id, assets::SAssetId64 Albedo)
	{
		SMaterialData data;
		data.Albedo.Texture.Id = Albedo;
		return Bridge->ApplyAsset(Id, data, GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture), {}).GetRawIgnoringLifetime();
	}

	graphics::CGpuScene::SMaterialEntriesCheck Frame (std::initializer_list<const SMaterial*> Drawn, bool* Changed = nullptr)
	{
		World.Pump();
		Engine().TickGpu(Render);
		Waits.clear();
		return test::CGpuSceneTestAccess::Update(Scene, Drawn, Changed);
	}

	// Frames drawing Drawn until Done holds; false after ClaimWaitSeconds.
	bool FramesUntil (std::initializer_list<const SMaterial*> Drawn, TFunctionRef<bool ()> Done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(ClaimWaitSeconds);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			(void)Frame(Drawn);
			std::this_thread::yield();
		}
		return true;
	}

	[[nodiscard]] uint32 PublicCount (assets::HAsset Slot) const { return World.CountOf(Slot, assets::ESlotCount::Public); }
	[[nodiscard]] assets::EAssetState StateOf (assets::HAsset Slot) const { return World.StateOf(Slot); }
	[[nodiscard]] uint32 OpenRequests () { return World.Get().GetStats().Requests; }
	[[nodiscard]] bool Published (assets::HAsset Slot) const { return Scene.GetTextures().GetSlotState(Slot).bPublished; }

	static test::SStreamableWorldDesc MakeDesc ()
	{
		test::SStreamableWorldDesc desc;
		desc.Name = "Claims";
		return desc;
	}

	test::CStreamableTestWorld World;
	test::CFakeTextureDevice Device;
	assets::CScopedMaterialBridge Bridge;
	std::unique_ptr<assets::CAssetManager> Assets;
	graphics::CGpuScene Scene;
	std::optional<assets::CScopedTexturePool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	assets::EAssetTypeIndex TextureIndex = assets::EAssetTypeIndex::Invalid;
	int DeviceToken = 0;
	bool bAttached = false;
};
}

// M8 decisions 10 and 12 (a): a material entry re-claimed after each of 10 Version changes that alternate its albedo between
// two textures holds exactly one request (its one claimed slot), the claimed texture slot's public ref count is the number
// of entries claiming it (2 while a second material shares it), and the superseded slot goes Cached, still resident. Once
// published, the row's base colour index is the pool's SRV and CheckTextureClaims finds the drawn entries current; a row
// spoiled as a missed write would leave it is stale.
TEST(MaterialBridgeTest, AnEntryReClaimedAcrossVersionChangesHoldsOneRequestPerSlotAndItsSupersededTexturesGoCached)
{
	FRT_TEST_MEMORY_POOL();
	CClaimWorld world;
	const assets::SAssetId64 a = world.AddTexture(101u);
	const assets::SAssetId64 b = world.AddTexture(102u);
	const SMaterial* moss = world.SetAlbedo(Id(1u), a);
	const SMaterial* stone = world.SetAlbedo(Id(2u), a);   // shares A until the end
	ASSERT_TRUE(moss != nullptr && stone != nullptr);
	(void)world.Frame({ moss, stone });
	const assets::HAsset slotA = test::CGpuSceneTestAccess::ClaimSlot(world.Scene, *moss, 0u);
	ASSERT_TRUE(slotA.IsValid());
	EXPECT_EQ(test::CGpuSceneTestAccess::ClaimSlot(world.Scene, *stone, 0u), slotA) << "one texture, one slot";
	EXPECT_EQ(world.PublicCount(slotA), 2u) << "two entries claim it";
	EXPECT_EQ(world.OpenRequests(), 2u) << "one request per entry's claimed slot";
	ASSERT_TRUE(world.FramesUntil({ moss, stone }, [&] { return world.Published(slotA); }));

	assets::HAsset slotB;
	for (uint32 change = 0u; change < 10u; ++change)
	{
		const bool bToB = change % 2u == 0u;
		const uint32 version = moss->Version;
		ASSERT_EQ(world.SetAlbedo(Id(1u), bToB ? b : a), moss) << "the bridge keeps one live object";
		ASSERT_EQ(moss->Version, version + 1u);
		(void)world.Frame({ moss, stone });
		const assets::HAsset now = test::CGpuSceneTestAccess::ClaimSlot(world.Scene, *moss, 0u);
		if (bToB)
		{
			slotB = now;
		}
		EXPECT_EQ(now, bToB ? slotB : slotA) << "change " << change;
		EXPECT_EQ(world.OpenRequests(), 2u) << "change " << change << ": still one request per entry's claimed slot";
		EXPECT_EQ(world.PublicCount(slotA), bToB ? 1u : 2u) << "change " << change;
		ASSERT_TRUE(world.FramesUntil({ moss, stone }, [&] { return world.Published(now); })) << "change " << change;
		if (bToB)
		{
			EXPECT_EQ(world.StateOf(slotA), assets::EAssetState::Ready) << "the other entry still claims A";
		}
		else
		{
			// The superseded texture: released after the new claim was taken, Cached by the next Pump, still resident.
			(void)world.Frame({ moss, stone });
			EXPECT_EQ(world.PublicCount(slotB), 0u) << "change " << change;
			EXPECT_EQ(world.StateOf(slotB), assets::EAssetState::Cached) << "change " << change;
			EXPECT_TRUE(world.Published(slotB)) << "a claim released to Cached keeps its resource";
		}
	}
	const uint32 srv = world.Scene.GetTextures().GetSrv(slotA);
	ASSERT_NE(srv, graphics::rhi::InvalidDescriptorIndex);
	EXPECT_EQ(test::CGpuSceneTestAccess::TableRow(world.Scene, *moss).BaseColorTexture, srv) << "the row follows the residency";
	graphics::CGpuScene::STextureClaimsCheck check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Checked, 2u);
	EXPECT_EQ(check.Stale, 0u) << check.FirstStale.CStr();
	test::CGpuSceneTestAccess::TableRow(world.Scene, *moss).BaseColorTexture = graphics::rhi::InvalidDescriptorIndex;
	check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Stale, 1u) << "a spoiled row";
	EXPECT_TRUE(check.FirstStale.Contains("albedo.texture")) << check.FirstStale.CStr();
}

// M8 decisions 10 and 14: a slot with no claim - a decided null, and an empty default string - holds a null HAsset, which
// answers no SRV and white (the factors render, and emissive power and the raster energy multiply by 1).
TEST(MaterialBridgeTest, ASlotWithNoClaimAnswersNoSrvAndWhite)
{
	FRT_TEST_MEMORY_POOL();
	CClaimWorld world;
	const SMaterial* bare = world.SetAlbedo(Id(1u), {});
	(void)world.Frame({ bare });
	for (uint32 slot = 0u; slot < 4u; ++slot)
	{
		EXPECT_FALSE(test::CGpuSceneTestAccess::ClaimSlot(world.Scene, *bare, slot).IsValid()) << "slot " << slot;
		const DirectX::XMFLOAT4 average = test::CGpuSceneTestAccess::Average(world.Scene, *bare, slot);
		EXPECT_TRUE(average.x == 1.0f && average.y == 1.0f && average.z == 1.0f && average.w == 1.0f) << "slot " << slot;
	}
	const gpu::SMaterialData& row = test::CGpuSceneTestAccess::TableRow(world.Scene, *bare);
	EXPECT_EQ(row.BaseColorTexture, graphics::rhi::InvalidDescriptorIndex);
	EXPECT_EQ(row.NormalTexture, graphics::rhi::InvalidDescriptorIndex);
	EXPECT_EQ(row.MetallicRoughnessTexture, graphics::rhi::InvalidDescriptorIndex);
	EXPECT_EQ(row.EmissiveTexture, graphics::rhi::InvalidDescriptorIndex);
	EXPECT_EQ(world.OpenRequests(), 0u) << "nothing claimed";
}

// M8 decision 12 (b): an entry no Update drew for 600 Updates releases its claims (its texture Cached, still resident), and
// drawn again takes the same id again silently: the row is unchanged and the Update changes nothing.
TEST(MaterialBridgeTest, AnEntryUndrawnFor600UpdatesReleasesItsClaimsAndDrawnAgainTakesThemSilently)
{
	FRT_TEST_MEMORY_POOL();
	CClaimWorld world;
	const assets::SAssetId64 a = world.AddTexture(101u);
	const SMaterial* moss = world.SetAlbedo(Id(1u), a);
	(void)world.Frame({ moss });
	const assets::HAsset slot = test::CGpuSceneTestAccess::ClaimSlot(world.Scene, *moss, 0u);
	ASSERT_TRUE(world.FramesUntil({ moss }, [&] { return world.Published(slot); }));
	(void)world.Frame({ moss });
	const gpu::SMaterialData before = test::CGpuSceneTestAccess::TableRow(world.Scene, *moss);
	ASSERT_EQ(before.BaseColorTexture, world.Scene.GetTextures().GetSrv(slot));
	const uint64 epoch = world.Scene.GetTextures().GetResidencyEpoch();
	for (uint32 frame = 0u; frame < 600u; ++frame)
	{
		(void)world.Frame({});
	}
	EXPECT_EQ(world.OpenRequests(), 1u) << "600 undrawn Updates keep the claim";
	(void)world.Frame({});
	EXPECT_EQ(world.OpenRequests(), 0u) << "the 601st releases it";
	(void)world.Frame({});
	EXPECT_EQ(world.StateOf(slot), assets::EAssetState::Cached);
	EXPECT_TRUE(world.Published(slot)) << "Cached, still resident";
	EXPECT_EQ(world.Scene.GetTextures().GetResidencyEpoch(), epoch) << "a claim released to Cached moves no epoch (decision 13)";
	bool bChanged = true;
	(void)world.Frame({ moss }, &bChanged);
	EXPECT_FALSE(bChanged) << "the same id again, silently";
	EXPECT_EQ(test::CGpuSceneTestAccess::ClaimSlot(world.Scene, *moss, 0u), slot);
	EXPECT_EQ(world.OpenRequests(), 1u);
	EXPECT_EQ(std::memcmp(&before, &test::CGpuSceneTestAccess::TableRow(world.Scene, *moss), sizeof(before)), 0) << "its row unchanged";
}

// M8 decision 28 at run time: a claim whose texture is published built in another space than its slot's (a Linear texture
// in the base colour's Srgb slot, a use the recordings did not show) logs MIG002 once per (texture, slot space), naming the
// texture, the material and the slot; a texture in its slot's space logs nothing.
TEST(MaterialBridgeTest, ATexturePublishedInAnotherSpaceThanItsSlotsLogsMig002OncePerTextureAndSpace)
{
	FRT_TEST_MEMORY_POOL();
	CClaimWorld world;
	const assets::SAssetId64 linear = world.AddTexture(301u, assets::ETextureColorSpace::Linear);
	const assets::SAssetId64 srgb = world.AddTexture(302u, assets::ETextureColorSpace::Srgb);
	const SMaterial* wrong = world.SetAlbedo(Id(1u), linear);
	const SMaterial* right = world.SetAlbedo(Id(2u), srgb);
	test::CLogCapture capture;
	(void)world.Frame({ wrong, right });
	const assets::HAsset slot = test::CGpuSceneTestAccess::ClaimSlot(world.Scene, *wrong, 0u);
	const assets::HAsset other = test::CGpuSceneTestAccess::ClaimSlot(world.Scene, *right, 0u);
	ASSERT_TRUE(world.FramesUntil({ wrong, right }, [&] { return world.Published(slot) && world.Published(other); }));
	for (uint32 frame = 0u; frame < 5u; ++frame)
	{
		(void)world.Frame({ wrong, right });
	}
	EXPECT_EQ(CountLines(capture, "MIG002"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "for albedo.texture, a Srgb slot, and it is built as Linear"), 1u) << DescribeLines(capture).CStr();

	// Another material claims the same texture for the same slot space: the pair was named already.
	const SMaterial* again = world.SetAlbedo(Id(3u), linear);
	(void)world.Frame({ wrong, right, again });
	(void)world.Frame({ wrong, right, again });
	EXPECT_EQ(CountLines(capture, "MIG002"), 1u) << "once per (texture, slot space)";
}

// M8 decision 18 for a claimed texture whose load fails before the pool ever sees it (Decode refuses its damaged header, so
// its slot is Failed and nothing was admitted): in the frame its load fails, the row's index becomes the pool's generated
// checker (made then: nothing had failed before), and one dev line names the claiming material and slot beside the load's
// LOAD001, once however many frames follow; the claims stay current for CheckTextureClaims. A second material claiming the
// failed texture gets the checker at once and a line of its own.
TEST(MaterialBridgeTest, AClaimedTextureWhoseLoadFailsShowsTheCheckerInItsRowAndOneLineNamesTheMaterialAndSlot)
{
	FRT_TEST_MEMORY_POOL();
	using test::CGpuSceneTestAccess;
	CClaimWorld world;
	const assets::SAssetId64 broken = world.AddBrokenTexture(401u);
	const SMaterial* moss = world.SetAlbedo(Id(1u), broken);
	test::CLogCapture capture;
	(void)world.Frame({ moss });
	const assets::HAsset slot = CGpuSceneTestAccess::ClaimSlot(world.Scene, *moss, 0u);
	ASSERT_TRUE(slot.IsValid());
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(world.Scene, *moss).BaseColorTexture, graphics::rhi::InvalidDescriptorIndex) << "loading: factors";
	ASSERT_TRUE(world.FramesUntil({ moss }, [&] { return world.StateOf(slot) == assets::EAssetState::Failed; }));
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << DescribeLines(capture).CStr();
	const uint32 index = CGpuSceneTestAccess::TableRow(world.Scene, *moss).BaseColorTexture;
	const test::CFakeTextureDevice::STexture* const checker = world.Device.FindBySrv(index);
	ASSERT_NE(checker, nullptr) << "the row names the checker in the frame its load failed";
	EXPECT_EQ(checker->Name, FString("FRT failed texture"));
	EXPECT_EQ(index, world.Scene.GetTextures().GetSrv(slot));
	EXPECT_EQ(CountLines(capture, "whose load failed, is claimed by material"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "for albedo.texture (a Srgb slot): it renders the checker"), 1u) << DescribeLines(capture).CStr();
	for (uint32 frame = 0u; frame < 5u; ++frame)
	{
		(void)world.Frame({ moss });
	}
	EXPECT_EQ(CountLines(capture, "is claimed by material"), 1u) << "once per (texture, material, slot)";
	graphics::CGpuScene::STextureClaimsCheck check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Checked, 1u);
	EXPECT_EQ(check.Stale, 0u) << check.FirstStale.CStr();

	const SMaterial* stone = world.SetAlbedo(Id(2u), broken);
	(void)world.Frame({ moss, stone });
	EXPECT_EQ(CGpuSceneTestAccess::ClaimSlot(world.Scene, *stone, 0u), slot) << "the same failed slot";
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(world.Scene, *stone).BaseColorTexture, index) << "the checker at once";
	EXPECT_EQ(CountLines(capture, "is claimed by material"), 2u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "the load failed once";
	EXPECT_EQ(world.Device.CountOps(test::CFakeTextureDevice::EOp::Create), 1u) << "one checker, no texture";
}

// M8 decisions 10 and 26 for a caller default (a material the bridge does not hold): its strings are claimed by their mount
// paths - the package mount table maps <root>/Content to /Project, the fake catalog names each record by its path - a Normal
// slot's `#variant:Normal` before the image itself, the base colour's image itself (it has no Srgb variant); a string that
// resolves to nothing claims nothing and logs one Info line, and is claimed in the first Update after its record appears.
TEST(MaterialBridgeTest, ADefaultStringIsClaimedByItsMountPathItsVariantFirstAndOneThatResolvedToNothingOnceItsImageAppears)
{
	FRT_TEST_MEMORY_POOL();
	CClaimWorld world;
	const std::filesystem::path root = std::filesystem::temp_directory_path() / FStringView("FRT Пакет 包").ToPath();
	const auto mounts = std::make_shared<const assets::CMountTable>(assets::CMountTable::ForPackage(root / "Engine" / "Content", root / "Content"));
	const std::shared_ptr<const assets::CMountTable> previous = paths::GetMountTable();
	paths::SetMountTable(mounts);
	struct SRestore
	{
		std::shared_ptr<const assets::CMountTable> Previous;
		~SRestore () { paths::SetMountTable(Previous); }
	} restore { previous };

	// Brick.png in its own space (Srgb) and as variant:Normal; Moss.png not yet.
	const assets::SAssetId64 brick = world.AddTexture(201u);
	const assets::SAssetId64 brickNormal = world.AddTexture(202u, assets::ETextureColorSpace::Normal);
	world.World.Catalog.Add(brick, world.TextureIndex, reflect::InvalidTypeId, "/Project/Textures/Brick.png");
	world.World.Catalog.Add(brickNormal, world.TextureIndex, reflect::InvalidTypeId, "/Project/Textures/Brick.png#variant:Normal");
	SMaterial caller;
	caller.BaseColorTexturePath = FString::FromPath(root / "Content" / "Textures" / "Brick.png");
	caller.NormalTexturePath = caller.BaseColorTexturePath;
	caller.EmissiveTexturePath = FString::FromPath(root / "Content" / "Textures" / "Moss.png");
	test::CLogCapture capture;
	(void)world.Frame({ &caller });
	const auto idOf = [&] (uint32 Slot) { return assets::CSlotTable::GetCurrent()->GetId64(test::CGpuSceneTestAccess::ClaimSlot(world.Scene, caller, Slot)); };
	EXPECT_EQ(idOf(0u), brick) << "the base colour: the image (no Srgb variant)";
	EXPECT_EQ(idOf(1u), brickNormal) << "the normal slot: its variant:Normal first";
	EXPECT_FALSE(test::CGpuSceneTestAccess::ClaimSlot(world.Scene, caller, 3u).IsValid()) << "Moss.png resolves to nothing";
	EXPECT_EQ(CountLines(capture, "/Project/Textures/Moss.png"), 1u) << DescribeLines(capture).CStr();
	(void)world.Frame({ &caller });
	EXPECT_EQ(CountLines(capture, "/Project/Textures/Moss.png"), 1u) << "once per path";

	// The image appears (a registry delta in a host): the next Update claims it.
	const assets::SAssetId64 moss = world.AddTexture(203u);
	world.World.Catalog.Add(moss, world.TextureIndex, reflect::InvalidTypeId, "/Project/Textures/Moss.png");
	bool bChanged = false;
	(void)world.Frame({ &caller }, &bChanged);
	EXPECT_EQ(idOf(3u), moss) << "claimed once its record appeared";
	EXPECT_TRUE(bChanged);
	EXPECT_EQ(world.OpenRequests(), 3u);
}

// M8 decisions 8 and 12 (b) under budget pressure: an entry drawn again after its 600-Update release while the GpuTextures
// pool is over budget (another entry's texture resident and claimed, its own Cached) is a Normal claim the manager holds: no
// slot yet, no SRV in its row (its factors render), nothing stale. Once the budget allows, the request is admitted and gets
// a slot, the texture loads again and publishes, and the entry's claim and row follow: the claim's slot is the request's and
// the row's index the pool's SRV for it.
TEST(MaterialBridgeTest, AClaimTheBudgetHoldsTakesItsRequestsSlotWhenAdmittedAndItsRowFollowsThePublication)
{
	FRT_TEST_MEMORY_POOL();
	using test::CGpuSceneTestAccess;
	CClaimWorld world;
	const assets::SAssetId64 a = world.AddTexture(101u);
	const assets::SAssetId64 b = world.AddTexture(102u);
	const SMaterial* moss = world.SetAlbedo(Id(1u), a);
	const SMaterial* stone = world.SetAlbedo(Id(2u), b);
	(void)world.Frame({ moss, stone });
	const assets::HAsset slotA = CGpuSceneTestAccess::ClaimSlot(world.Scene, *moss, 0u);
	const assets::HAsset slotB = CGpuSceneTestAccess::ClaimSlot(world.Scene, *stone, 0u);
	ASSERT_TRUE(world.FramesUntil({ moss, stone }, [&] { return world.Published(slotA) && world.Published(slotB); }));
	for (uint32 frame = 0u; frame < 602u; ++frame)
	{
		(void)world.Frame({ stone });
	}
	ASSERT_EQ(world.StateOf(slotA), assets::EAssetState::Cached) << "moss's claim released after 600 undrawn Updates";

	// B, claimed by stone, keeps the pool over a 1-byte budget. Moss is drawn again in the next Update, before a Pump could
	// evict A: its request is held, since A is Cached and so not on its way.
	world.Scene.GetTextures().SetBudgetBytesForTest(1u);
	(void)CGpuSceneTestAccess::Update(world.Scene, { moss, stone });
	EXPECT_EQ(world.World.Get().GetStats().AdmissionWaiting, 1u) << "moss's claim is held";
	EXPECT_FALSE(CGpuSceneTestAccess::ClaimSlot(world.Scene, *moss, 0u).IsValid()) << "a held request has no slot yet";
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(world.Scene, *moss).BaseColorTexture, graphics::rhi::InvalidDescriptorIndex)
		<< "its factors render while it is held";
	graphics::CGpuScene::STextureClaimsCheck check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Stale, 0u) << "a held claim is no stale one: " << check.FirstStale.CStr();
	for (uint32 frame = 0u; frame < 5u; ++frame)
	{
		(void)world.Frame({ moss, stone });
	}
	EXPECT_EQ(world.World.Get().GetStats().AdmissionWaiting, 1u) << "still held while B keeps the pool over budget";

	// The budget allows it again: the request is admitted, A loads again, and the claim and row follow its publication.
	world.Scene.GetTextures().SetBudgetBytesForTest(0u);
	ASSERT_TRUE(world.FramesUntil({ moss, stone }, [&]
	{
		const assets::HAsset slot = CGpuSceneTestAccess::ClaimSlot(world.Scene, *moss, 0u);
		return slot.IsValid() && world.Published(slot);
	})) << "the admitted claim's slot, published";
	(void)world.Frame({ moss, stone });
	const assets::HAsset now = CGpuSceneTestAccess::ClaimSlot(world.Scene, *moss, 0u);
	EXPECT_EQ(assets::CSlotTable::GetCurrent()->GetId64(now), a);
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(world.Scene, *moss).BaseColorTexture, world.Scene.GetTextures().GetSrv(now)) << "the row follows";
	check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Checked, 2u);
	EXPECT_EQ(check.Stale, 0u) << check.FirstStale.CStr();
}

// M8 decision 10's claim is the request as well as the id: CheckTextureClaims finds a claim stale whose request names
// another texture (an id updated over a kept request), even when its slot and its row agree with that request, and one that
// holds no request although a manager is attached; put back, the claims are current again.
TEST(MaterialBridgeTest, CheckTextureClaimsFindsAClaimWhoseRequestIsAnotherTexturesOrMissing)
{
	FRT_TEST_MEMORY_POOL();
	using test::CGpuSceneTestAccess;
	CClaimWorld world;
	const assets::SAssetId64 a = world.AddTexture(101u);
	const assets::SAssetId64 b = world.AddTexture(102u);
	const SMaterial* moss = world.SetAlbedo(Id(1u), a);
	const SMaterial* stone = world.SetAlbedo(Id(2u), b);
	(void)world.Frame({ moss, stone });
	const assets::HAsset slotA = CGpuSceneTestAccess::ClaimSlot(world.Scene, *moss, 0u);
	const assets::HAsset slotB = CGpuSceneTestAccess::ClaimSlot(world.Scene, *stone, 0u);
	ASSERT_TRUE(world.FramesUntil({ moss, stone }, [&] { return world.Published(slotA) && world.Published(slotB); }));
	(void)world.Frame({ moss, stone });
	graphics::CGpuScene::STextureClaimsCheck check = world.Scene.CheckTextureClaims();
	ASSERT_EQ(check.Checked, 2u);
	ASSERT_EQ(check.Stale, 0u) << check.FirstStale.CStr();

	CGpuSceneTestAccess::SwapClaimRequests(world.Scene, *moss, *stone, 0u);
	check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Stale, 2u) << "each claim holds the other texture's request";
	EXPECT_TRUE(check.FirstStale.Contains("request")) << check.FirstStale.CStr();

	CGpuSceneTestAccess::SwapClaimRequests(world.Scene, *moss, *stone, 0u);
	check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Stale, 0u) << "put back: " << check.FirstStale.CStr();

	CGpuSceneTestAccess::DropClaimRequest(world.Scene, *moss, 0u);
	check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Stale, 1u) << "a claim with no request";
	EXPECT_TRUE(check.FirstStale.Contains("request")) << check.FirstStale.CStr();
}

// S1 row 38 (M8 decision 16): the detach's ReleaseAll leaves the manager's Ready and Cached textures without a GPU resource,
// and only a new load gives one back, so attaching that manager again would render those textures' factors for good while
// the pool reports idle. The GPU scene names it: one error line with the count when a manager is set holding textures no pool
// entry backs; the first attach names nothing.
TEST(MaterialBridgeTest, AManagerAttachedAgainAfterADetachNamesTheTexturesItsLastPoolReleased)
{
	FRT_TEST_MEMORY_POOL();
	test::CLogCapture capture;
	CClaimWorld world;
	EXPECT_EQ(CountLines(capture, "no GpuTextures pool backs"), 0u) << "the first attach: " << DescribeLines(capture).CStr();
	const assets::SAssetId64 a = world.AddTexture(101u);
	const SMaterial* moss = world.SetAlbedo(Id(1u), a);
	(void)world.Frame({ moss });
	const assets::HAsset slot = test::CGpuSceneTestAccess::ClaimSlot(world.Scene, *moss, 0u);
	ASSERT_TRUE(world.FramesUntil({ moss }, [&] { return world.Published(slot); }));

	world.Detach();
	ASSERT_EQ(world.StateOf(slot), assets::EAssetState::Cached) << "the detach released the claim; the slot stays Cached";
	world.Attach();
	EXPECT_EQ(CountLines(capture, "1 texture(s) no GpuTextures pool backs"), 1u) << DescribeLines(capture).CStr();
}
#endif


#if FRT_WITH_DEV_TOOLS
namespace
{
using test::material_stage::CMaterialStage;
using test::material_stage::IdOf;
using test::material_stage::MaterialDocument;
using test::material_stage::WriteAsset;
}


TEST(MaterialBridgeTest, AFacadeLoadAndAHandleLoadShareOneLiveObjectWhicheverComesFirst)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Міст 桥 спільний");
	ASSERT_TRUE(WriteAsset(world.Content("Матеріали/Цегла.frt"), MaterialDocument("roughness: 0.25\n").View(), GuidA));
	ASSERT_TRUE(WriteAsset(world.Content("Матеріали/Мох.frt"), MaterialDocument("metallic: 0.75\n").View(), GuidB));
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::CStreamableManager& manager = world.Manager();

	// The façade first (in a loading phase, as BuildWorld), then a handle.
	memory::TRefShared<SMaterial> brick;
	{
		assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("BuildWorld");
		brick = world.Library.LoadOrCreateMaterial(world.Content("Матеріали/Цегла.frt"), MakeDefault(0.9f, 0.1f));
		ASSERT_TRUE(phase.End(30.0));
	}
	EXPECT_EQ(brick->Roughness, 0.25f);
	const assets::TAssetPtr<SMaterial> brickHandle = test::LoadNowWithin(manager, assets::TSoftAssetRef<SMaterial> { IdOf(GuidA) }, 10.0);
	ASSERT_TRUE(brickHandle.IsReady());
	EXPECT_EQ(brickHandle.Get(), brick.GetRawIgnoringLifetime()) << "the slot's payload is the façade's live object";
	EXPECT_EQ(world.Bridge().FindLive(IdOf(GuidA)).GetRawIgnoringLifetime(), brick.GetRawIgnoringLifetime());

	// A handle first (no default), then the façade: the same object, the late default applied at once.
	const assets::TAssetPtr<SMaterial> mossHandle = test::LoadNowWithin(manager, assets::TSoftAssetRef<SMaterial> { IdOf(GuidB) }, 10.0);
	ASSERT_TRUE(mossHandle.IsReady());
	const SMaterial* const mossAddress = mossHandle.Get();
	EXPECT_EQ(mossAddress->Metallic, 0.75f);
	EXPECT_EQ(mossAddress->Roughness, 1.0f) << "SMaterial{}'s roughness: no default yet";
	const uint32 version = mossAddress->Version;
	const memory::TRefShared<SMaterial> moss = world.Library.LoadOrCreateMaterial(world.Content("Матеріали/Мох.frt"), MakeDefault(0.9f, 0.1f));
	EXPECT_EQ(moss.GetRawIgnoringLifetime(), mossAddress);
	EXPECT_EQ(moss->Roughness, 0.9f) << "the late default re-applied";
	EXPECT_EQ(moss->Metallic, 0.75f) << "under the asset's own value";
	EXPECT_EQ(moss->Version, version + 1u);
	EXPECT_EQ(mossHandle.Get(), mossAddress);
}

TEST(MaterialBridgeTest, AHandleToAMaterialWhoseBuildFailsHoldsTheFailedPlaceholderWhileTheFacadesObjectKeepsTheDefault)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Міст 桥 збій");
	// Analyzed (its record exists), but its build fails: its base names nothing.
	const FString body = FString::Format("base: {{ $asset: {} }}\nroughness: 0.25\n", FStringView(GuidNowhere));
	ASSERT_TRUE(WriteAsset(world.Content("Зламаний.frt"), MaterialDocument(body.View()).View(), GuidA));
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::CStreamableManager& manager = world.Manager();

	test::CLogCapture capture;
	memory::TRefShared<SMaterial> live;
	{
		assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("BuildWorld");
		live = world.Library.LoadOrCreateMaterial(world.Content("Зламаний.frt"), MakeDefault(0.9f, 0.1f));
		(void)phase.End(30.0);
	}
	EXPECT_EQ(live->Roughness, 0.9f) << "the façade never hands out a placeholder: its object keeps the caller's default";
	EXPECT_EQ(live->Metallic, 0.1f);

	const assets::TAssetPtr<SMaterial> handle = test::LoadNowWithin(manager, assets::TSoftAssetRef<SMaterial> { IdOf(GuidA) }, 10.0);
	ASSERT_TRUE(handle.IsValid());
	EXPECT_TRUE(handle.HasFailed());
	const void* const placeholder = assets::GetMaterialAssetType().GetPlaceholder(assets::EPlaceholder::Failed, reflect::core_types::Get().Material,
		reflect::InvalidTypeId);
	EXPECT_EQ(static_cast<const void*>(handle.Get()), placeholder) << "the handle holds the Failed placeholder";
	EXPECT_NE(static_cast<const void*>(handle.Get()), static_cast<const void*>(live.GetRawIgnoringLifetime()));
	EXPECT_EQ(RowOf(*handle), SlotZeroRow());
	uint32 failures = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		if (entry.Line.Contains("LOAD001") && entry.Line.Contains("/Project/Зламаний.frt"))
		{
			++failures;
		}
	}
	EXPECT_EQ(failures, 1u) << "one LOAD001 line naming the material's referrer chain";
	EXPECT_EQ(live->Roughness, 0.9f) << "the façade's object still keeps its values";
}


#if !defined(FRT_HEADLESS)
namespace
{
constexpr FStringLiteral GuidMoss = "a07c8f7e4a5b4c1d9e2f3a4b5c6d7e04";

// A 4x4 uncompressed 32-bit TGA (top-left origin).
std::vector<uint8> MakeTga ()
{
	std::vector<uint8> tga = { 0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 4u, 0u, 4u, 0u, 32u, 0x28u };
	for (uint32 i = 0u; i < 16u; ++i)
	{
		tga.insert(tga.end(), { static_cast<uint8>(40u + i * 7u), static_cast<uint8>(120u + i * 11u), static_cast<uint8>(215u - i), 255u });
	}
	return tga;
}

/**
 * The material stage with the file watcher over the real registry, read through a fake I/O backend wrapping the blocking
 * one (the pool's GPU writes land in the fake device), the GPU scene's GpuTextures pool registered, given the device and the
 * dispatcher and installed, and the stage's asset manager set on the scene, as CRenderer::AttachAssets attaches them.
 * Frame() is one engine frame: the stage's Pump, the GPU tick, the scene's material work for the drawn materials. The
 * destructor is the renderer's detach, then the stage's shutdown.
 */
struct SStageClaimWorld
{
	explicit SStageClaimWorld (FStringView Name)
		: World(Name)
		, Fake(test::CFakeIoBackend::SDesc {})
		, Inner(platform::CreateBlockingIoBackend())
	{
		Fake.SetInner(Inner.get());
		Render.ExternalWaits = &Waits;
	}

	~SStageClaimWorld ()
	{
		if (bAttached)
		{
			Scene.ReleaseAssetClaims();
			Scene.SetAssets(nullptr);
			(void)Scene.GetTextures().DrainForDetach(ClaimWaitSeconds);
			(void)World.Manager().PumpUntil([&] { return World.Manager().IsIdle(); }, ClaimWaitSeconds, assets::EPumpScope::Frame);
			Engine().UnregisterPool(Scene.GetTextures());
			Installed.reset();
			Scene.GetTextures().ReleaseAll();
			Engine().AttachGpuDevice(nullptr);
		}
		World.Stop();
	}

	[[nodiscard]] assets::CStreamableManager::CEngineAccess Engine () { return test::CStreamableTestAccess::Engine(World.Manager()); }

	::testing::AssertionResult Start ()
	{
		CMaterialStage::SOptions options;
		options.bWatcher = true;
		options.Backend = &Fake;
		if (const FString error = World.Start(options); !error.IsEmpty())
		{
			return ::testing::AssertionFailure() << error.CStr();
		}
		test::CGpuSceneTestAccess::InitTextures(Scene, Device);
		Engine().RegisterPool(Scene.GetTextures());
		Engine().AttachGpuDevice(&DeviceToken);
		Scene.GetTextures().Attach(Engine().GetIoDispatcher(), World.Manager().GetDesc().Gpu);
		Installed.emplace(Scene.GetTextures());
		Scene.SetAssets(&World.Assets());
		bAttached = true;
		return ::testing::AssertionSuccess();
	}

	void Frame (std::initializer_list<const SMaterial*> Drawn)
	{
		World.Frame();
		Engine().TickGpu(Render);
		Waits.clear();
		(void)test::CGpuSceneTestAccess::Update(Scene, Drawn);
	}

	bool FramesUntil (std::initializer_list<const SMaterial*> Drawn, TFunctionRef<bool ()> Done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(20.0);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			Frame(Drawn);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return true;
	}

	CMaterialStage World;
	test::CFakeIoBackend Fake;
	std::unique_ptr<platform::IIoBackend> Inner;
	test::CFakeTextureDevice Device;
	graphics::CGpuScene Scene;
	std::optional<assets::CScopedTexturePool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	int DeviceToken = 0;
	bool bAttached = false;
};
}

// M8 decision 10's retry through a real registry delta: a caller default string whose image does not exist yet claims
// nothing (one Info line, its factors render); the image written with its meta, the file watcher flushed and the registry
// committed, the next Updates claim it by its mount path, the texture builds, loads and publishes, and the row's index is
// the pool's SRV; the Info line stays the only one.
TEST(MaterialBridgeTest, ADefaultStringThatResolvedToNothingIsClaimedOnceTheWatcherBringsItsImageIntoTheRegistry)
{
	FRT_TEST_MEMORY_POOL();
	using test::CGpuSceneTestAccess;
	SStageClaimWorld world("Міст 桥 нове зображення");
	ASSERT_TRUE(world.Start());
	const std::filesystem::path file = world.World.Content("Текстури/Мох.tga");
	SMaterial caller;
	caller.EmissiveTexturePath = FString::FromPath(file);
	test::CLogCapture capture;
	world.Frame({ &caller });
	EXPECT_FALSE(CGpuSceneTestAccess::ClaimSlot(world.Scene, caller, 3u).IsValid()) << "no image yet";
	EXPECT_EQ(CountLines(capture, "resolves to no asset"), 1u) << DescribeLines(capture).CStr();

	// The image appears, as in a host: written with its meta, the watcher flushed for its directory, the registry committed.
	ASSERT_TRUE(WriteAsset(file, MakeTga(), GuidMoss));
	ASSERT_TRUE(world.World.Watcher->Flush(file.parent_path()) && world.World.Stage->GetCatalogRegistry()->Flush(30.0))
		<< "the watcher or the registry did not settle";
	ASSERT_TRUE(world.FramesUntil({ &caller }, [&] { return CGpuSceneTestAccess::ClaimSlot(world.Scene, caller, 3u).IsValid(); }))
		<< "claimed after the registry's delta";
	const assets::HAsset slot = CGpuSceneTestAccess::ClaimSlot(world.Scene, caller, 3u);
	EXPECT_EQ(assets::CSlotTable::GetCurrent()->GetId64(slot), IdOf(GuidMoss));
	ASSERT_TRUE(world.FramesUntil({ &caller }, [&] { return world.Scene.GetTextures().GetSlotState(slot).bPublished; }))
		<< "built, loaded and published";
	world.Frame({ &caller });
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(world.Scene, caller).EmissiveTexture, world.Scene.GetTextures().GetSrv(slot));
	EXPECT_EQ(CountLines(capture, "resolves to no asset"), 1u) << "once";
}
#endif
#endif
