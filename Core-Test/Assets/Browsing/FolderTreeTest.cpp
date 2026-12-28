// The folders of a registry as a tree (Assets/Browsing/FolderTree.h). Invariants:
// - every folder has the number of assets in it and below it, whatever was committed: files that are no asset do not count;
// - folders stand in the order of their names as people read them, each before those below it, the engine's mount last;
// - every folder with an asset in it or below it names one that the registry finds there, and says since when it is there;
// - a worker makes the tree of the newest revision, and the last one that is ready stays until then.
#include <gtest/gtest.h>

#include <memory>
#include <random>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "Assets/Browsing/BrowsingTestWorld.h"

#include "Assets/Browsing/FolderTree.h"
#include "Containers/StringMap.h"
#include "Jobs/WorkerPool.h"


#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;


namespace
{
// "/Project:8:0" is a mount with 8 assets below and none in it.
FString Describe (const FolderTree_T& Tree)
{
	FString text;
	for (const FolderNode_D& node : Tree.GetNodes())
	{
		text += FString::Format(
			"{}{}{}:{}:{}{}", text.IsEmpty() ? "" : " ", FString(">>>>>>>>").View().Left(node.Depth), node.Name,
			node.AssetCount, node.OwnAssetCount, node.bRules ? "!" : "");
	}
	return text;
}

// Every folder's numbers, counted again file by file without the tree.
void ExpectCounted (const CRegistryView& View, const FolderTree_T& Tree)
{
	TStringMap<uint32> own;
	TStringMap<uint32> below;
	View.ForEachFolder([&] (uint32 Row)
	{
		SFolderData folder;
		ASSERT_TRUE(View.GetFolder(Row, folder));
		own[FString(folder.MountPath)] = 0u;
		below[FString(folder.MountPath)] = 0u;
	});
	View.ForEachFile([&] (uint32 Row)
	{
		SFileData file;
		ASSERT_TRUE(View.GetFile(Row, file));
		if (!View.IsValid(file.Record))
		{
			return;
		}
		FStringView folder = GetMountPathParent(file.MountPath);
		++own[FString(folder)];
		for (; !folder.IsEmpty(); folder = GetMountPathParent(folder))
		{
			++below[FString(folder)];
		}
	});
	ASSERT_EQ(Tree.GetNodes().size(), own.size());
	for (uint32 i = 0u; i < Tree.GetNodes().size(); ++i)
	{
		const FolderNode_D& node = Tree.GetNodes()[i];
		const FString& path = node.Path;
		ASSERT_TRUE(own.contains(path)) << path.CStr();
		EXPECT_EQ(node.OwnAssetCount, own[path]) << path.CStr();
		EXPECT_EQ(node.AssetCount, below[path]) << path.CStr();
		EXPECT_EQ(Tree.Find(node.Path), i);
		if (node.Parent != kNoFolder)
		{
			EXPECT_EQ(Tree.GetNodes()[node.Parent].Path.View(), GetMountPathParent(node.Path)) << path.CStr();
			EXPECT_LT(node.Parent, i);
			EXPECT_LE(node.End, Tree.GetNodes()[node.Parent].End);
		}
	}
}
}


TEST(FolderTreeTest, FoldersStandInTheOrderOfTheirNamesWithWhatIsBelow)
{
	FRT_TEST_MEMORY_POOL();
	test::browsing::BrowsingWorld_T world;
	SRegistryDelta delta;
	for (const char* const path :
		{ "/Project/Models/Rock10/A.png", "/Project/Models/Rock2/B.png", "/Engine/White.png" })
	{
		registry_test::AddTexture(delta, path);
	}
	delta.FileUpserts.push_back(registry_test::MakeFile("/Project/Models/Crate.bin", 10u, EFileClass::Companion));
	delta.RuleFileUpserts.push_back({ .MountName = "Project", .FolderMountPath = "/Project/Models" });
	world.Store.Commit(std::move(delta));
	const FolderTree_T tree(world.View());
	// The numbers in the names count as numbers, the files without an asset do not, and the engine stands last.
	EXPECT_EQ(
		Describe(tree),
		"/Project:12:0 >Data:4:4 >Images:4:4 >Models:4:1! >>Old:1:1 >>Rock2:1:1 >>Rock10:1:1 /Engine:1:1");
	EXPECT_EQ(tree.GetRevision(), world.View().GetRevision());
	EXPECT_EQ(tree.Find("/Project/Nothing"), kNoFolder);
	FString children;
	tree.ForEachChild(tree.Find("/Project"), [&] (uint32 Child) { children.Append(tree.GetNodes()[Child].Name); });
	EXPECT_EQ(children, "DataImagesModels");
	children.Clear();
	tree.ForEachChild(kNoFolder, [&] (uint32 Child) { children.Append(tree.GetNodes()[Child].Name); });
	EXPECT_EQ(children, "/Project/Engine");
}

TEST(FolderTreeTest, TheCountsAreRightAtEveryCommitOfARandomRun)
{
	FRT_TEST_MEMORY_POOL();
	CRegistryStore store;
	store.Commit(registry_test::MakeMountsDelta());
	std::mt19937 random(20261227u);
	const auto pick = [&random] (uint32 Count) { return static_cast<uint32>(random() % Count); };
	std::vector<FString> files;
	uint32 checked = 0u;
	for (uint32 commit = 0u; commit < 200u; ++commit)
	{
		SRegistryDelta delta;
		for (uint32 edit = 0u; edit < 1u + pick(6u); ++edit)
		{
			if (!files.empty() && pick(3u) == 0u)
			{
				const auto file = files.begin() + pick(static_cast<uint32>(files.size()));
				delta.FileRemoves.push_back(*file);
				files.erase(file);
				continue;
			}
			FString path = pick(5u) == 0u ? "/Engine" : "/Project";
			for (uint32 depth = pick(5u); depth > 0u; --depth)
			{
				path.Append(FString::Format("/F{}", pick(3u)));
			}
			path.Append(FString::Format("/T{}_{}.png", commit, edit));
			if (pick(4u) == 0u)
			{
				delta.FileUpserts.push_back(registry_test::MakeFile(path, 10u, EFileClass::Unclaimed));
			}
			else
			{
				registry_test::AddTexture(delta, path);
			}
			files.push_back(std::move(path));
		}
		store.Commit(std::move(delta));
		const FolderTree_T tree(store.Live());
		ExpectCounted(store.Live(), tree);
		checked += static_cast<uint32>(tree.GetNodes().size());
		if (testing::Test::HasFailure())
		{
			FAIL() << "commit " << commit;
		}
	}
	EXPECT_GT(checked, 1000u);
}

TEST(FolderTreeTest, AFolderNamesAnAssetOfItsOwnAndSaysSinceWhenItIsThere)
{
	FRT_TEST_MEMORY_POOL();
	test::browsing::BrowsingWorld_T world;
	FolderTreeFeed_T feed;
	const auto nodeOf = [&feed] (const char* Path) { return feed.GetTree()->GetNodes()[feed.GetTree()->Find(Path)]; };
	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Project/New/Deep/A.png");
	delta.FolderUpserts.push_back({ .MountPath = "/Project/Empty" });
	world.Store.Commit(std::move(delta));
	ASSERT_TRUE(feed.Update(world.Store.Acquire(), 100.0));
	for (const FolderNode_D& node : feed.GetTree()->GetNodes())
	{
		EXPECT_LT(node.Since, -1.0e9) << node.Path.CStr();   // nobody knows
		EXPECT_EQ(node.Asset.IsValid(), node.AssetCount != 0u) << node.Path.CStr();
		if (node.OwnAssetCount != 0u)
		{
			EXPECT_EQ(GetMountPathParent(node.AssetPath), node.Path);
		}
		if (node.Asset.IsValid())
		{
			EXPECT_TRUE(node.AssetPath.View().StartsWith(node.Path + "/"));
			EXPECT_EQ(world.IdOf(node.AssetPath), node.Asset);
		}
	}
	EXPECT_EQ(nodeOf("/Project/New").AssetPath, "/Project/New/Deep/A.png");
	SRegistryDelta more;
	registry_test::AddTexture(more, "/Project/New/Later/B.png");
	// The file of another asset's id: the registry finds one of the two.
	registry_test::AddTexture(more, "/Project/Copy/A.png");
	more.RecordUpserts.back().Guid = world.IdOf("/Project/New/Deep/A.png").Guid;
	world.Store.Commit(std::move(more));
	ASSERT_TRUE(feed.Update(world.Store.Acquire(), 200.0));
	SRegistryDelta last;
	registry_test::AddTexture(last, "/Project/New/Last/C.png");
	world.Store.Commit(std::move(last));
	ASSERT_TRUE(feed.Update(world.Store.Acquire(), 300.0));
	EXPECT_LT(nodeOf("/Project/New").Since, -1.0e9);
	EXPECT_EQ(nodeOf("/Project/New/Later").Since, 200.0) << "it stays";
	EXPECT_EQ(nodeOf("/Project/New/Last").Since, 300.0);
	EXPECT_NE(nodeOf("/Project/New/Deep").Asset.IsValid(), nodeOf("/Project/Copy").Asset.IsValid());
}

TEST(FolderTreeTest, AWorkerMakesTheTreeOfTheNewestRevision)
{
	FRT_TEST_MEMORY_POOL();
	test::browsing::BrowsingWorld_T world;
	jobs::CWorkerPool pool({ .ThreadCount = 2u });
	FolderTreeFeed_T feed(&pool);
	EXPECT_TRUE(feed.GetTree()->GetNodes().empty());
	const auto update = [&] { return feed.Update(world.Store.Acquire(), 0.0); };
	EXPECT_FALSE(update());
	const auto wait = [&] { return pool.PumpUntil([&] { return update(); }); };
	ASSERT_TRUE(wait());
	EXPECT_EQ(feed.GetTree()->GetRevision(), world.View().GetRevision());
	EXPECT_FALSE(update());
	const std::shared_ptr<const FolderTree_T> before = feed.GetTree();
	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Project/New/A.png");
	world.Store.Commit(std::move(delta));
	EXPECT_FALSE(update());
	EXPECT_EQ(feed.GetTree(), before);   // the old one stays until the new one is there
	ASSERT_TRUE(wait());
	EXPECT_NE(feed.GetTree()->Find("/Project/New"), kNoFolder);
	// One that is dropped before it ran is asked for again.
	SRegistryDelta more;
	registry_test::AddTexture(more, "/Project/New/B.png");
	world.Store.Commit(std::move(more));
	EXPECT_FALSE(update());
	feed.ShutDown();
	EXPECT_FALSE(update());
	ASSERT_TRUE(wait());
	EXPECT_EQ(feed.GetTree()->GetNodes()[feed.GetTree()->Find("/Project/New")].AssetCount, 2u);
	(void)update();
	feed.ShutDown();
}
#endif
