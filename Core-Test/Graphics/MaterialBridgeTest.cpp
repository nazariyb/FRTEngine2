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
// - decided textures become absolute files through the installed IRawFilePaths (empty when nothing resolves the id, or
//   for a null reference, which overrides the default's texture); undecided ones keep the default's string;
// - a handle to a material whose build fails holds the Failed placeholder, whose GPU table row equals the GPU scene's slot
//   0, with one LOAD001 line naming the referrer chain, while the façade's live object keeps the caller's default;
// - the GPU scene's regression check (CGpuScene::CheckMaterialEntries, decision 24; dev builds) compares the entries of
//   the bridge's live materials that the checked Update drew and counts the others as undrawn: a material no longer drawn
//   that reloads leaves it clean, and a drawn material with a wrong table row fails it (not in Headless, which has no GPU
//   scene).
// Each test installs its own bridge (a scoped one, or the stage's); none is left installed. The bridge's unit cases run in
// every configuration (it is compiled into Release); the stage's need the dev pipeline.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <filesystem>
#include <initializer_list>
#include <memory>
#include <unordered_map>

#include "Assets/Runtime/BoundedWaits.h"
#include "Graphics/MaterialStageWorld.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/Catalog/RawFilePaths.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Types/MaterialType.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialData.h"
#include "Reflect/TypeRegistry.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include "Graphics/Render/Scene/GpuScene.h"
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

// A resolver of a few ids, as the stage's registry resolver answers them.
class CFakeRawFilePaths final : public assets::IRawFilePaths
{
public:
	std::filesystem::path Resolve (assets::SAssetId64 InId) const override
	{
		const auto it = Files.find(InId.Value);
		return it != Files.end() ? it->second : std::filesystem::path();
	}

	std::unordered_map<uint64, std::filesystem::path> Files;
};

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

TEST(MaterialBridgeTest, DecidedTexturesBecomeFilesThroughTheInstalledResolverAndUndecidedOnesKeepTheDefaultsString)
{
	FRT_TEST_MEMORY_POOL();
	const assets::CScopedMaterialBridge bridge;
	CFakeRawFilePaths files;
	const std::filesystem::path brick = std::filesystem::path("C:/Проєкт/Content/Textures") / FStringView("Цегла.png").ToPath();
	files.Files.emplace(11u, brick);
	bridge->SetRawFilePaths(&files);
	(void)bridge->RegisterDefault(Id(1u), MakeDefault(0.9f, 0.1f), "C:/Проєкт/Content/Material.frt");

	SMaterialData data;
	data.Albedo.Texture.Id = Id(11u);
	data.Emissive.Texture.Id = Id(12u);   // resolves to nothing: empty, the factors alone render
	const uint64 mask = GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture) | GetMaterialLeafBit(EMaterialLeaf::EmissiveTexture)
		| GetMaterialLeafBit(EMaterialLeaf::MetallicRoughnessTexture);
	const memory::TRefShared<SMaterial> live = bridge->ApplyAsset(Id(1u), data, mask, {});
	EXPECT_EQ(live->BaseColorTexturePath, FString::FromPath(brick)) << "the absolute file of a decided texture";
	EXPECT_EQ(live->EmissiveTexturePath, "") << "an id nothing resolves";
	EXPECT_EQ(live->MetallicRoughnessTexturePath, "") << "a decided null";
	EXPECT_EQ(live->NormalTexturePath, "n.png") << "an undecided texture keeps the default's string";
	EXPECT_TRUE(live->Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	const std::vector<assets::SAssetId64> expected = { Id(11u), Id(12u), {}, {}, {} };
	EXPECT_EQ(bridge->GetEntry(Id(1u))->TextureIds, expected) << "the canonical ids, in MaterialTextureLeaves' order";

	// A decided null over the default's albedo texture overrides it (decision 12).
	SMaterialData none;
	(void)bridge->ApplyAsset(Id(1u), none, GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture), {});
	EXPECT_EQ(live->BaseColorTexturePath, "");
	EXPECT_FALSE(live->Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	bridge->SetRawFilePaths(nullptr);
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
// device, in Update's order - the next update number, slot 0 while the table is empty, EnsureMaterial for each drawn
// material in the table's two passes (the second only when the first dirtied the table), the table's upload clearing the
// dirty flag - then the check a requested Update runs as its last step. Drawn materials have no texture, so no texture
// request reaches the scene's (uninitialized) texture manager.
class CGpuSceneTestAccess
{
public:
	static graphics::CGpuScene::SMaterialEntriesCheck Update (graphics::CGpuScene& Scene, std::initializer_list<const SMaterial*> Drawn)
	{
		++Scene.FrameNumber;
		Scene.bMaterialVersionChanged = false;
		if (Scene.MaterialTable.empty())
		{
			Scene.MaterialTable.push_back({});
		}
		bool bChanged = false;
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
		Scene.bMaterialTableDirty = false;
		return Scene.CheckMaterialEntries();
	}

	// Material's row of the table, for a test to spoil as a regression would.
	static gpu::SMaterialData& TableRow (graphics::CGpuScene& Scene, const SMaterial& Material)
	{
		return Scene.MaterialTable[Scene.MaterialEntries.at(&Material).Index];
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
#endif
