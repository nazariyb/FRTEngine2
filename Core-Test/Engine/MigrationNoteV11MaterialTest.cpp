// README.md's "ABI version 11" note for a game source that names materials and no model: edit 3, compiled and run as it is
// written, in a file of its own because Graphics/Model.h, which the note's other edits compile with (MigrationNoteV11Test.cpp),
// brings SMaterial in. Version 10's Graphics/Render/MaterialLibrary.h did too, and edit 4 drops it. Invariants:
// - the edit compiles with the includes the note names, above every other include of this file (the precompiled header holds
//   the standard library and the string types only). Seen failing without Graphics/Render/Material.h: SMaterial is undefined;
// - played as a host builds a world, the game holds the file's material and one made in code, both Ready, with no
//   synchronous load.

// What a version 10 game source that loads a material by path includes already.
#include "GameInstance.h"
// The note's.
#include "Assets/AssetRefConst.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Graphics/Render/Material.h"


namespace
{
using namespace frt;

constexpr assets::SAssetRefConst Paint = FRT_ASSET("5f0c1d2e3b4a49688796a5b4c3d2e1f0", "/Project/Paint.frt");


class CMaterialNoteGame final : public GameInstance
{
public:
	virtual void BuildWorld (const SGameContext& Context) override
	{
		// Was: Material = Context.Materials.LoadOrCreateMaterial(content / "Paint.frt", {});
		Context.WorldAssets.Preload({ Paint });
		Context.WorldAssets.WaitUntilComplete();
		Material = Context.Assets.LoadNow<graphics::SMaterial>(Paint);
		// Was: Glow = Context.Materials.LoadOrCreateMaterial("", glow);
		graphics::SMaterial glow;
		glow.EmissiveIntensity = GlowIntensity;
		Glow = Context.Assets.RegisterTransient<graphics::SMaterial>(
			std::move(glow), { "MaterialNoteGame.Glow", static_cast<uint64>(GlowIntensity) });
	}

	static constexpr float GlowIntensity = 6.0f;
	assets::TAssetPtr<graphics::SMaterial> Material;
	assets::TAssetPtr<graphics::SMaterial> Glow;
};
}


// ---------------- The host ----------------

#include <gtest/gtest.h>

#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS
#include "TestCommon.h"
#include "Graphics/MaterialStageWorld.h"

#include "WorldScene.h"


TEST(MigrationNoteV11Test, ASourceWithMaterialsAndNoModelCompilesWithTheNotesIncludesAndLoadsThem)
{
	FRT_TEST_MEMORY_POOL();
	test::material_stage::CMaterialStage stage("Нотатка 迁移 матеріал");
	ASSERT_TRUE(test::material_stage::WriteAsset(
		stage.Content("Paint.frt"), test::material_stage::MaterialDocument("roughness: 0.25\n"),
		"5f0c1d2e3b4a49688796a5b4c3d2e1f0"));
	ASSERT_TRUE(stage.Start().IsEmpty());
	const uint64 syncBefore = stage.Manager().GetStats().SyncLoadsInGameplay;
	{
		CWorldScene world;
		ASSERT_TRUE(world.Initialize());
		const SGameContext context {
			world, stage.Assets(), stage.WorldAssets, stage.Stage->GetModuleAssets(), stage.Config
		};
		CMaterialNoteGame game;
		{
			assets::SLoadingPhaseScope phase = stage.Manager().BeginLoadingPhase("BuildWorld");
			game.BuildWorld(context);
			ASSERT_TRUE(phase.End(120.0));
		}
		ASSERT_TRUE(game.Material.IsReady());
		EXPECT_FLOAT_EQ(game.Material->Roughness, 0.25f) << "the file's value, not a default";
		ASSERT_TRUE(game.Glow.IsReady());
		EXPECT_FLOAT_EQ(game.Glow->EmissiveIntensity, CMaterialNoteGame::GlowIntensity);
	}
	EXPECT_EQ(stage.Manager().GetStats().SyncLoadsInGameplay, syncBefore) << "the phase waited, not the game";
	stage.Stop();
}
#endif
