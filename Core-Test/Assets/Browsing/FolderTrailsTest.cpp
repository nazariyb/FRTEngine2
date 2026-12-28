// Where a folder went that somebody renamed outside the editor (Assets/Browsing/FolderTrails.h). Invariants:
// - a folder that is gone is where its last asset is, however many commits brought its files there and whichever folder above it
//   has another name now;
// - a file that was moved out of a folder leads nowhere while the folder is there, and nor does a folder that was emptied long
//   before it went;
// - a folder that was there long before is not where another one went;
// - the folder tree may be behind the registry.
#include <gtest/gtest.h>

#include <vector>

#include "TestCommon.h"
#include "Assets/Browsing/BrowsingTestWorld.h"

#include "Assets/Browsing/FolderTrails.h"
#include "Assets/Browsing/FolderTree.h"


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
		Steps_T steps = Trails.Follow(View(), *Trees.GetTree(), Seconds);
		if (!bTreeLate)
		{
			(void)Trees.Update(Store.Acquire(), Seconds);
		}
		Trails.Remember(View(), *Trees.GetTree(), Folders, Seconds);
		return steps;
	}

	void Remove (FStringView Folder)
	{
		SRegistryDelta delta;
		delta.FolderRemoves.emplace_back(Folder);
		Store.Commit(std::move(delta));
	}

	FolderTrails_T Trails;
	FolderTreeFeed_T Trees;
	bool bTreeLate = false;   // its worker has not come to it yet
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

TEST(FolderTrailsTest, ATreeThatComesLateLosesNoFolder)
{
	FRT_TEST_MEMORY_POOL();
	TrailsWorld_T world;
	EXPECT_EQ(world.Follow({ kOld, kImages }), Steps_T {});
	world.bTreeLate = true;
	world.Seconds += 3600.0;
	for (const char* const image : { "Цегла", "Дерево", "Rock2", "Rock10" })
	{
		world.Rename(FString::Format("/Project/Images/{}.png", image), FString::Format("/Project/Art/{}.png", image));
		EXPECT_EQ(world.Follow({ kOld, kImages }), Steps_T {});
	}
	world.Remove(kImages);
	EXPECT_EQ(world.Follow({ kOld, "/Project/Art" }), (Steps_T { { kImages, "/Project/Art" } }));
	// The tree does not have the new one yet, and it goes on already.
	EXPECT_EQ(world.Follow({ kOld, "/Project/Art" }), Steps_T {});
	world.bTreeLate = false;
	EXPECT_EQ(world.Follow({ kOld, "/Project/Art" }), Steps_T {});
	world.Rename("/Project/Models/Old/M_Rust.frt", "/Project/Models/Kept/M_Rust.frt");
	world.Remove(kOld);
	EXPECT_EQ(world.Follow({}), (Steps_T { { kOld, "/Project/Models/Kept" } }));
}

TEST(FolderTrailsTest, AFolderThatWasThereBeforeIsNoNewName)
{
	FRT_TEST_MEMORY_POOL();
	TrailsWorld_T world;
	EXPECT_EQ(world.Follow({ kOld }), Steps_T {});
	world.Seconds += 3600.0;
	// All that was in it goes to another folder, and it goes at once.
	world.Rename("/Project/Models/Old/M_Rust.frt", "/Project/Data/M_Rust.frt");
	EXPECT_EQ(world.Follow({ kOld }), Steps_T {});
	world.Remove(kOld);
	EXPECT_EQ(world.Follow({ kOld }), Steps_T {}) << "/Project/Data has its own name";
}

TEST(FolderTrailsTest, TheOtherFileOfAnIdLeadsNowhere)
{
	FRT_TEST_MEMORY_POOL();
	TrailsWorld_T world;
	// A folder that somebody copied with its metas.
	SRegistryDelta copy;
	registry_test::AddMaterial(copy, "/Project/Copy/M_Rust.frt", {});
	copy.RecordUpserts.back().Guid = world.IdOf("/Project/Models/Old/M_Rust.frt").Guid;
	world.Store.Commit(std::move(copy));
	for (const char* const folder : { "/Project/Copy", kOld })
	{
		EXPECT_EQ(world.Follow({ "/Project/Copy", kOld }), Steps_T {});
		world.Seconds += 3600.0;
		SRegistryDelta gone;
		gone.FileRemoves.push_back(FString(folder) + "/M_Rust.frt");
		gone.FolderRemoves.push_back(folder);
		world.Store.Commit(std::move(gone));
		EXPECT_EQ(world.Follow({}), Steps_T {}) << folder;
		if (world.View().FindFolder(kOld))
		{
			SRegistryDelta again;
			registry_test::AddMaterial(again, "/Project/Copy/M_Rust.frt", {});
			again.RecordUpserts.back().Guid = world.IdOf("/Project/Models/Old/M_Rust.frt").Guid;
			world.Store.Commit(std::move(again));
		}
	}
}
#endif
