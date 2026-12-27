// Where a panel was (Assets/Browsing/NavigationHistory.h). Invariants:
// - back and forward go through the places in their order, and a new place forgets those that forward led to;
// - a place whose asset or folder is gone is stepped over, and is there again when the thing is;
// - to be somewhere twice in a row is one place, and what changes at a place adds none.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include "Assets/Browsing/NavigationHistory.h"

#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;


namespace
{
[[nodiscard]] NavigationPlace_D In (FStringView Folder, FStringView Query = {})
{
	return { FString(Folder), FString(Query), {} };
}

constexpr auto kAll = [] (const NavigationPlace_D&) { return true; };

[[nodiscard]] FString FolderOf (const NavigationPlace_D* Place)
{
	return Place != nullptr ? Place->Folder : FString("nowhere");
}
}


TEST(NavigationHistoryTest, BackAndForwardGoThroughThePlaces)
{
	NavigationHistory_T history;
	EXPECT_EQ(history.GetCurrent(), nullptr);
	EXPECT_EQ(history.GoBack(kAll), nullptr);
	history.Visit(In("/Project"));
	history.Visit(In("/Project/Моделі"));
	history.Visit(In("/Project/Моделі", "type:Texture"));
	EXPECT_FALSE(history.CanGoForward(kAll));
	EXPECT_EQ(history.GoBack(kAll)->Query, "") << "a search is a place of its own";
	EXPECT_EQ(FolderOf(history.GoBack(kAll)), "/Project");
	EXPECT_FALSE(history.CanGoBack(kAll));
	EXPECT_EQ(history.GoBack(kAll), nullptr);
	EXPECT_EQ(FolderOf(history.GetCurrent()), "/Project") << "where there is no way back it stays";
	EXPECT_EQ(FolderOf(history.GoForward(kAll)), "/Project/Моделі");
	history.Visit(In("/Project/Звуки"));
	EXPECT_FALSE(history.CanGoForward(kAll)) << "a new place forgets what forward led to";
	EXPECT_EQ(FolderOf(history.GoBack(kAll)), "/Project/Моделі");
}

TEST(NavigationHistoryTest, APlaceThatIsGoneIsSteppedOverUntilItIsBack)
{
	NavigationHistory_T history;
	history.Visit(In("/Project"));
	history.Visit(In("/Project/Старе"));
	history.Visit(In("/Project/Нове"));
	const auto withoutOld = [] (const NavigationPlace_D& Place)
	{
		return Place.Folder != FStringView("/Project/Старе");
	};
	EXPECT_EQ(FolderOf(history.GoBack(withoutOld)), "/Project");
	EXPECT_EQ(FolderOf(history.GoForward(withoutOld)), "/Project/Нове");
	const auto onlyNew = [] (const NavigationPlace_D& Place) { return Place.Folder == FStringView("/Project/Нове"); };
	EXPECT_FALSE(history.CanGoBack(onlyNew));
	EXPECT_EQ(FolderOf(history.GoBack(kAll)), "/Project/Старе") << "an undone deletion brings its place back";
}

TEST(NavigationHistoryTest, WhatChangesAtAPlaceIsNoNewOneAndTheOldestGoFirst)
{
	NavigationHistory_T history;
	history.Visit(In("/Project"));
	history.Visit(In("/Project"));
	EXPECT_FALSE(history.CanGoBack(kAll));
	history.Visit(In("/Project/А"));
	NavigationPlace_D focused = In("/Project/А");
	focused.Focused.Path = "/Project/А/Б";
	history.Amend(focused);
	EXPECT_EQ(FolderOf(history.GoBack(kAll)), "/Project");
	EXPECT_EQ(history.GoForward(kAll)->Focused.Path, "/Project/А/Б") << "back at the tile that had the focus";

	NavigationHistory_T full;
	for (uint32 i = 0u; i < kMaxNavigationPlaces + 10u; ++i)
	{
		full.Visit(In(FString::Format("/Project/{}", i)));
	}
	uint32 steps = 0u;
	while (full.GoBack(kAll) != nullptr)
	{
		++steps;
	}
	EXPECT_EQ(steps, kMaxNavigationPlaces - 1u);
	EXPECT_EQ(FolderOf(full.GetCurrent()), "/Project/10");
}
#endif
