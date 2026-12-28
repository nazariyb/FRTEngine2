// Where a folder went that somebody renamed outside the editor (Assets/Browsing/FolderTrails.h). Invariants:
// - a folder that is gone is where its last asset is, however many commits brought its files there and whichever folder above it
//   has another name now;
// - a file that was moved out of a folder leads nowhere while the folder is there, and nor does a folder that was emptied long
//   before it went.
#include <gtest/gtest.h>

#include <vector>

#include "TestCommon.h"
#include "Assets/Browsing/BrowsingTestWorld.h"

#include "Assets/Browsing/FolderTrails.h"


#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;


namespace
{
using Steps_T = std::vector<FolderStep_D>;

constexpr const char* kImages = "/Project/Images";
constexpr const char* kModels = "/Project/Models";
constexpr const char* kOld = "/Project/Models/Old";


struct TrailsWorld_T : test::browsing::BrowsingWorld_T
{
	// After a change: where they went that were asked for the last time. Folders are asked for the next one.
	Steps_T Follow (std::vector<FString> Folders)
	{
		Steps_T steps = Trails.Follow(View(), Seconds);
		Trails.Remember(View(), Folders);
		return steps;
	}

	void Remove (FStringView Folder)
	{
		SRegistryDelta delta;
		delta.FolderRemoves.emplace_back(Folder);
		Store.Commit(std::move(delta));
	}

	FolderTrails_T Trails;
	double Seconds = 100.0;
};
}


TEST(FolderTrailsTest, AFolderIsWhereItsLastAssetIs)
{
	FRT_TEST_MEMORY_POOL();
	TrailsWorld_T world;
	EXPECT_EQ(world.Follow({ kImages, kOld }), Steps_T {});
	world.Seconds += 3600.0;
	// A file after the other comes to its new place, and the old folder goes last.
	for (const char* const image : { "Цегла", "Дерево", "Rock2", "Rock10" })
	{
		world.Rename(
			FString::Format("/Project/Images/{}.png", image), FString::Format("/Project/Картинки/Усі/{}.png", image));
		EXPECT_EQ(world.Follow({ kImages, kOld }), Steps_T {}) << image;
	}
	world.Remove(kImages);
	EXPECT_EQ(world.Follow({ kImages, kOld }), (Steps_T { { kImages, "/Project/Картинки/Усі" } }));
	EXPECT_EQ(world.Follow({ kImages }), Steps_T {}) << "told once";

	// The folder above it has another name.
	EXPECT_EQ(world.Follow({ kModels, kOld }), Steps_T {});
	world.Rename("/Project/Models/Crate.gltf", "/Project/Моделі/Crate.gltf");
	world.Rename("/Project/Models/Old/M_Rust.frt", "/Project/Моделі/Old/M_Rust.frt");
	world.Remove(kOld);
	world.Remove(kModels);
	EXPECT_EQ(
		world.Follow({ kModels, kOld }), (Steps_T { { kOld, "/Project/Моделі/Old" }, { kModels, "/Project/Моделі" } }));

	// Its first asset came after it was looked at.
	SRegistryDelta delta;
	delta.FolderUpserts.push_back({ .MountPath = "/Project/Empty" });
	world.Store.Commit(std::move(delta));
	EXPECT_EQ(world.Follow({ "/Project/Empty" }), Steps_T {});
	world.Rename("/Project/Data/Ammo.frt", "/Project/Empty/Ammo.frt");
	EXPECT_EQ(world.Follow({ "/Project/Empty" }), Steps_T {});
	world.Rename("/Project/Empty/Ammo.frt", "/Project/Full/Ammo.frt");
	world.Remove("/Project/Empty");
	EXPECT_EQ(world.Follow({}), (Steps_T { { "/Project/Empty", "/Project/Full" } }));
}

TEST(FolderTrailsTest, WhatWasTakenOutOfAFolderLeadsNowhere)
{
	FRT_TEST_MEMORY_POOL();
	TrailsWorld_T world;
	EXPECT_EQ(world.Follow({ kOld }), Steps_T {});
	// It is another name there, so nobody can say that the folder went along.
	world.Rename("/Project/Models/Old/M_Rust.frt", "/Project/Data/M_Bark.frt");
	world.Remove(kOld);
	EXPECT_EQ(world.Follow({ kOld }), Steps_T {});

	EXPECT_EQ(world.Follow({ kImages }), Steps_T {});
	for (const char* const image : { "Цегла", "Дерево", "Rock2", "Rock10" })
	{
		world.Rename(FString::Format("/Project/Images/{}.png", image), FString::Format("/Project/Data/{}.png", image));
	}
	EXPECT_EQ(world.Follow({ kImages }), Steps_T {}) << "it is empty, and there";
	world.Seconds += 60.0;
	world.Remove(kImages);
	EXPECT_EQ(world.Follow({ kImages }), Steps_T {}) << "it was emptied, and goes a minute later";
}
#endif
