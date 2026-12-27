// The editor's selection (Assets/Browsing/AssetSelection.h). Invariants:
// - a new selection takes effect at ApplyPending, never before, and of several the last one counts;
// - the entries keep their order, none twice, and the focused one is the one that was asked for;
// - the revision grows when the selection changes, and only then.
#include <gtest/gtest.h>

#include <chrono>
#include <cstring>

#include "TestCommon.h"

#include "Assets/Browsing/AssetSelection.h"

#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;


namespace
{
using Entries_T = std::vector<SelectionEntry_D>;

SelectionEntry_D MakeAsset (uint8 Number)
{
	SelectionEntry_D entry;
	entry.Asset.Guid.Bytes[0] = Number;
	return entry;
}

SelectionEntry_D MakeFolder (FStringView Path)
{
	return SelectionEntry_D { {}, FString(Path) };
}
}


TEST(AssetSelectionTest, ANewSelectionTakesEffectAtTheNextFrameAndTheLastOneCounts)
{
	AssetSelection_T selection;
	EXPECT_EQ(selection.GetFocused(), nullptr);
	EXPECT_FALSE(selection.ApplyPending()) << "nothing was selected";
	selection.Select({ MakeAsset(1u) });
	selection.Select({ MakeAsset(2u), MakeFolder("/Project/Моделі") }, 1u);
	EXPECT_TRUE(selection.GetEntries().empty()) << "not before the frame begins";
	EXPECT_FALSE(selection.IsSelected(MakeAsset(2u)));
	EXPECT_EQ(selection.GetRevision(), 0u);
	EXPECT_TRUE(selection.ApplyPending());
	EXPECT_EQ(selection.GetEntries(), (Entries_T { MakeAsset(2u), MakeFolder("/Project/Моделі") }));
	ASSERT_NE(selection.GetFocused(), nullptr);
	EXPECT_EQ(*selection.GetFocused(), MakeFolder("/Project/Моделі"));
	EXPECT_TRUE(selection.IsSelected(MakeAsset(2u)));
	EXPECT_FALSE(selection.IsSelected(MakeAsset(1u)));
	EXPECT_EQ(selection.GetRevision(), 1u);
	EXPECT_FALSE(selection.ApplyPending()) << "it was taken";
	EXPECT_EQ(selection.GetEntries().size(), 2u);
}

TEST(AssetSelectionTest, NoEntryStandsTwiceAndTheFocusedOneIsTheOneAskedFor)
{
	AssetSelection_T selection;
	selection.Select({ MakeAsset(3u), MakeAsset(1u), MakeAsset(3u), MakeAsset(2u) }, 2u);
	ASSERT_TRUE(selection.ApplyPending());
	EXPECT_EQ(selection.GetEntries(), (Entries_T { MakeAsset(3u), MakeAsset(1u), MakeAsset(2u) }));
	EXPECT_EQ(*selection.GetFocused(), MakeAsset(3u));
	selection.Select({ MakeAsset(3u), MakeAsset(3u), MakeAsset(2u) }, 2u);
	ASSERT_TRUE(selection.ApplyPending());
	EXPECT_EQ(*selection.GetFocused(), MakeAsset(2u));
	selection.Select({ MakeAsset(1u), MakeAsset(2u) }, 40u);
	ASSERT_TRUE(selection.ApplyPending());
	EXPECT_EQ(*selection.GetFocused(), MakeAsset(2u)) << "past the end: the last";
}

TEST(AssetSelectionTest, AHundredThousandAreSelectedAtOnce)
{
	// Looking for each among those before it takes five thousand million comparisons: many seconds.
	Entries_T all(100'000u);
	for (uint32 i = 0u; i < all.size(); ++i)
	{
		std::memcpy(all[i].Asset.Guid.Bytes, &i, sizeof(i));
		all[i].Asset.Guid.Bytes[15] = 1u;
	}
	Entries_T twice = all;
	twice.insert(twice.end(), all.begin(), all.end());
	AssetSelection_T selection;
	const auto begin = std::chrono::steady_clock::now();
	selection.Select(std::move(twice), 150'000u);
	EXPECT_LT(std::chrono::steady_clock::now() - begin, std::chrono::seconds(2));
	ASSERT_TRUE(selection.ApplyPending());
	EXPECT_EQ(selection.GetEntries(), all);
	EXPECT_EQ(*selection.GetFocused(), all[50'000u]);
}

TEST(AssetSelectionTest, TheRevisionGrowsWithEachChangeAndOnlyThen)
{
	AssetSelection_T selection;
	selection.Select({ MakeAsset(1u), MakeAsset(2u) });
	ASSERT_TRUE(selection.ApplyPending());
	selection.Select({ MakeAsset(1u), MakeAsset(2u) });
	EXPECT_FALSE(selection.ApplyPending());
	EXPECT_EQ(selection.GetRevision(), 1u);
	selection.Select({ MakeAsset(1u), MakeAsset(2u) }, 1u);
	EXPECT_TRUE(selection.ApplyPending()) << "the focused one is another";
	EXPECT_EQ(selection.GetRevision(), 2u);
	selection.Select({});
	EXPECT_TRUE(selection.ApplyPending());
	EXPECT_EQ(selection.GetFocused(), nullptr);
	EXPECT_EQ(selection.GetRevision(), 3u);
}
#endif
