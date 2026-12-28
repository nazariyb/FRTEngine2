// What the Content Browser lists (Assets/Browsing/BrowserList.h). Invariants:
// - with an empty field the folder alone is asked for, with anything in it the folder and all below;
// - a `dir:` term that stands by itself leaves the field for the breadcrumb, and what is left says what it said; one inside
//   "or" or in brackets stays, and so does one whose folder is not there;
// - every place of the list has one item and every item one place.
#include <gtest/gtest.h>

#include <algorithm>

#include "TestCommon.h"

#include "Assets/Browsing/BrowsingTestWorld.h"

#include "Assets/Browsing/BrowserList.h"
#include "Assets/Registry/DataView.h"

#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;
using test::browsing::BrowsingWorld_T;


namespace
{
// The assets that the browser lists there, in the order of their names.
[[nodiscard]] FString List (const CRegistryView& View, const BrowserSearch_D& Search)
{
	CDataView data;
	data.SetFixedColumns({ "$Name" });
	data.SetSort("$Name", false);
	data.SetScope(MakeBrowserScope(Search));
	data.SetQuery(Search.Text);
	(void)data.Update(View);
	EXPECT_TRUE(data.GetError().IsEmpty()) << data.GetError().CStr();
	FString names;
	for (uint32 row = 0u; row < data.GetFetchedCount(); ++row)
	{
		SAssetData asset;
		EXPECT_TRUE(View.GetRecord(data.GetRecord(row), asset));
		names.Append(names.IsEmpty() ? "" : " ").Append(asset.Name);
	}
	return names;
}

// "<folder>|<text>", and "|several" behind it.
[[nodiscard]] FString Show (const BrowserSearch_D& Search)
{
	return FString::Format("{}|{}{}", Search.Folder, Search.Text, Search.bSeveralFolders ? "|several" : "");
}
}


TEST(BrowserListTest, AnEmptyFieldListsTheFolderAloneAndALetterWhatIsBelow)
{
	FRT_TEST_MEMORY_POOL();
	BrowsingWorld_T world;
	const CRegistryView& view = world.View();
	EXPECT_EQ(MakeBrowserScope(MakeBrowserSearch(view, "/Project/Models", "")).Describe(), "dir=/Project/Models");
	EXPECT_EQ(MakeBrowserScope(MakeBrowserSearch(view, "/Project/Models", "  ")).Describe(), "dir=/Project/Models");
	EXPECT_EQ(MakeBrowserScope(MakeBrowserSearch(view, "/Project/Models", "r")).Describe(), "dir:/Project/Models");
	EXPECT_EQ(List(view, MakeBrowserSearch(view, "/Project/Models", "")), "Crate");
	EXPECT_EQ(List(view, MakeBrowserSearch(view, "/Project/Models", "r")), "Crate M_Rust");
	EXPECT_EQ(List(view, MakeBrowserSearch(view, "/Project", "")), "");
	EXPECT_EQ(List(view, MakeBrowserSearch(view, "/Project", "rock")), "Rock2 Rock10");
	// Above the mounts a search goes through all of them.
	EXPECT_EQ(MakeBrowserScope(MakeBrowserSearch(view, "", "rock")).Describe(), SAssetQuery().Describe());
	EXPECT_EQ(List(view, MakeBrowserSearch(view, "", "rust")), "M_Rust");
}

TEST(BrowserListTest, AFolderThatIsTypedMovesIntoTheBreadcrumb)
{
	FRT_TEST_MEMORY_POOL();
	BrowsingWorld_T world;
	const auto show = [&] (FStringView Text, bool bTyping = false)
	{
		return Show(MakeBrowserSearch(world.View(), "/Project", Text, bTyping));
	};
	EXPECT_EQ(show("dir:/Project/Models"), "/Project/Models|");
	EXPECT_EQ(show("dir:/Project/models rust"), "/Project/Models|rust");
	EXPECT_EQ(show("rust  dir:/Project/Models  type:Material"), "/Project/Models|rust type:Material");
	EXPECT_EQ(show("rust dir:\"/Project/Models\""), "/Project/Models|rust");
	EXPECT_EQ(show("dir=/Project/Models"), "/Project/Models|");
	// A bracket in a phrase is no bracket.
	EXPECT_EQ(show("\"a (b\" dir:/Project/Models"), "/Project/Models|\"a (b\"");
	// While it is typed, only once it is whole: "/Project/Models" begins with "/Project".
	EXPECT_EQ(show("dir:/Project/Models", true), "/Project|dir:/Project/Models|several");
	EXPECT_EQ(show("dir:/Project/Models ", true), "/Project|dir:/Project/Models |several");
	EXPECT_EQ(show("dir:/Project/Models O", true), "/Project|dir:/Project/Models O|several");
	EXPECT_EQ(show("dir:/Project/Models or", true), "/Project|dir:/Project/Models or");
	EXPECT_EQ(show("dir:/Project/Models ore", true), "/Project/Models|ore");
	EXPECT_EQ(show("dir:/Project/Models o"), "/Project/Models|o");
	EXPECT_EQ(show("dir:/Project/Models rust", true), "/Project/Models|rust");
	// What is left says what it said, also where a word would become a part of the term that it stands behind now.
	EXPECT_EQ(show("order:$Name dir:/Project/Models desc"), "/Project/Models|order:$Name \"desc\"");
	EXPECT_EQ(
		show("dir:/Project/Models Name in (\"a) dir:/Engine\", b)"), "/Project/Models|Name in (\"a) dir:/Engine\", b)");
}

TEST(BrowserListTest, FoldersThatCannotStandInTheBreadcrumbStayInTheField)
{
	FRT_TEST_MEMORY_POOL();
	BrowsingWorld_T world;
	for (const char* const text : {
		"dir:/Project/Models or dir:/Project/Data",
		"rust or dir:/Project/Models",
		"rust (dir:/Project/Models)",
		"(dir:/Project/Models rust)",
		"rust (dir:/Project/Models or type:Texture)",
		"dir:/Project/Models dir:/Project/Data",
		"dir=/Project/Models rust",
		"dir:/Project/Nothing",
	})
	{
		const BrowserSearch_D search = MakeBrowserSearch(world.View(), "/Project/Images", text);
		EXPECT_EQ(Show(search), FString::Format("/Project/Images|{}|several", text)) << text;
		// The folders of the text count, and that of the breadcrumb does not.
		EXPECT_EQ(MakeBrowserScope(search).Describe(), SAssetQuery().Describe()) << text;
	}
	EXPECT_EQ(
		List(
			world.View(),
			MakeBrowserSearch(world.View(), "/Project/Images", "dir=/Project/Models or dir:/Project/Data")),
		"Ammo Crate Weapons \xD0\xA0\xD1\x96\xD1\x87 \xD0\xA8\xD0\xB0\xD0\xB1\xD0\xBB\xD1\x8F");
	// Text that does not parse stays as it is, in the folder where it is typed.
	EXPECT_EQ(Show(MakeBrowserSearch(world.View(), "/Project", "(rust")), "/Project|(rust");
}

TEST(BrowserListTest, AFoundAssetSaysWhereItLiesBelowTheFolder)
{
	const BrowserSearch_D search { "/Project/Models", "rust" };
	EXPECT_EQ(DescribeFolderBelow(search, "/Project/Models/Sponza/Old/Rust.png"), "Sponza/Old");
	EXPECT_EQ(DescribeFolderBelow(search, "/Project/Models/Sponza/Rust.gltf#Materials/Wall"), "Sponza");
	EXPECT_EQ(DescribeFolderBelow(search, "/Project/Models/Rust.png"), "");
	EXPECT_EQ(DescribeFolderBelow({ "", "rust" }, "/Project/Models/Rust.png"), "/Project/Models");
	EXPECT_EQ(
		DescribeFolderBelow({ "/Project/Models", "rust or dir:/Engine", true }, "/Project/Models/Rust.png"),
		"/Project/Models")
		<< "it was not found because of that folder";
}

TEST(BrowserListTest, EveryPlaceHasItsItem)
{
	FRT_TEST_MEMORY_POOL();
	using enum BrowserItem_D::Kind_E;
	BrowserItems_T items;
	EXPECT_EQ(items.GetCount(), 0u);
	EXPECT_EQ(items.GetRowsBefore(10u), 0u);
	// Two folders, five assets; the second has three parts and the last one two. A closed one and one that is not there count
	// for nothing.
	items.Set(2u, 5u, { { 4u, 2u }, { 1u, 3u }, { 2u, 0u }, { 9u, 7u } });
	const std::vector<BrowserItem_D> wanted = {
		{ Folder, 0u }, { Folder, 1u }, { Asset, 0u }, { Asset, 1u }, { Part, 1u, 0u }, { Part, 1u, 1u },
		{ Part, 1u, 2u },
		{ Asset, 2u }, { Asset, 3u }, { Asset, 4u }, { Part, 4u, 0u }, { Part, 4u, 1u },
	};
	ASSERT_EQ(items.GetCount(), wanted.size());
	for (uint32 place = 0u; place < wanted.size(); ++place)
	{
		EXPECT_EQ(items.Get(place), wanted[place]) << place;
		EXPECT_EQ(items.GetPlace(wanted[place]), place) << place;
	}
	EXPECT_EQ(items.GetRowsBefore(2u), 0u);
	EXPECT_EQ(items.GetRowsBefore(3u), 1u);
	EXPECT_EQ(items.GetRowsBefore(7u), 2u);
	EXPECT_EQ(items.GetRowsBefore(100u), 5u);
}
#endif
