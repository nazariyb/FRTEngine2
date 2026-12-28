// What follows a folder that has another path now (Assets/Browsing/FolderSteps.h). Invariants:
// - the folder, those below it and nothing else have the new path, and what was selected stays so in its order;
// - an asset is where its id is, whatever moved.
#include <gtest/gtest.h>

#include <vector>

#include "TestCommon.h"

#include "Assets/AssetId.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/FolderSteps.h"


#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;


namespace
{
using Entries_T = std::vector<SelectionEntry_D>;
}


TEST(FolderStepsTest, APathGoesAlongWhenItIsInTheFolder)
{
	FRT_TEST_MEMORY_POOL();
	const FolderStep_D step { "/Project/Models", "/Project/Data/Things" };
	EXPECT_EQ(FollowStep("/Project/Models", step), "/Project/Data/Things");
	EXPECT_EQ(FollowStep("/Project/Models/Old/Rust", step), "/Project/Data/Things/Old/Rust");
	// Another folder with a longer name, one above it, one beside it, and none.
	for (const char* const path : { "/Project/Models2", "/Project", "/Project/Data", "" })
	{
		EXPECT_FALSE(FollowStep(path, step)) << path;
	}
}

TEST(FolderStepsTest, ASelectionOfFoldersAndAssetsGoesThroughAMove)
{
	FRT_TEST_MEMORY_POOL();
	const SAssetId asset { SGuid::NewRandom() };
	const auto folder = [] (const char* Path) { return SelectionEntry_D { {}, Path }; };
	const SelectionEntry_D field { asset, "/Project/Models" };   // of an asset, however it is called
	const Entries_T before = {
		folder("/Project/Models/Old"), { asset, {} }, folder("/Project/Images"), field, folder("/Project/Models"),
	};
	Entries_T entries = before;
	EXPECT_TRUE(FollowStep(entries, { "/Project/Models", "/Project/Things" }));
	EXPECT_EQ(
		entries,
		(Entries_T {
			folder("/Project/Things/Old"), { asset, {} }, folder("/Project/Images"), field, folder("/Project/Things")
		}));
	// Back again, and a move of something else.
	EXPECT_TRUE(FollowStep(entries, { "/Project/Things", "/Project/Models" }));
	EXPECT_EQ(entries, before);
	EXPECT_FALSE(FollowStep(entries, { "/Project/Data", "/Project/Models" }));
	EXPECT_EQ(entries, before);
}
#endif
