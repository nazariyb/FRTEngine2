// Where the buttons of a line of the Asset problems panel stand (Editor/Source/ButtonLines.h). Invariants:
// - every button is whole, and none is left out; one that is wider than a line learns how much of it there is;
// - they stand behind the text while a readable piece of it, or all of it, has room beside them, and it gives way to them;
// - else they have lines of their own, in their order, and the text has its whole line.
#include <gtest/gtest.h>

#include <vector>

#include "ButtonLines.h"

using namespace frt;
using namespace frt::editor;


namespace
{
using Lines_T = std::vector<uint32>;

constexpr float kLeast = 100.0f;


// Three buttons of 60, 80 and 50 pixels behind a text of 300.
[[nodiscard]] ButtonLines_D PlaceIn (float Room, float Text = 300.0f)
{
	const std::vector<float> buttons = { 60.0f, 80.0f, 50.0f };
	return PlaceButtons(buttons, Text, kLeast, Room, Room + 20.0f);
}
}


TEST(ButtonLinesTest, TheTextGivesWayWhileAPieceOfItCanBeRead)
{
	const ButtonLines_D wide = PlaceIn(600.0f);
	EXPECT_EQ(wide.Lines, (Lines_T { 0u, 0u, 0u }));
	EXPECT_EQ(wide.Count, 0u);
	EXPECT_FLOAT_EQ(wide.TextWidth, 410.0f);
	const ButtonLines_D narrow = PlaceIn(290.0f);
	EXPECT_EQ(narrow.Lines, (Lines_T { 0u, 0u, 0u }));
	EXPECT_FLOAT_EQ(narrow.TextWidth, kLeast);
}

// (Fails when the text keeps its piece and the buttons go over the edge.)
TEST(ButtonLinesTest, ButtonsWithoutRoomStandWholeOnLinesOfTheirOwn)
{
	const ButtonLines_D one = PlaceIn(280.0f);
	EXPECT_EQ(one.Lines, (Lines_T { 1u, 1u, 1u }));
	EXPECT_EQ(one.Count, 1u);
	EXPECT_FLOAT_EQ(one.TextWidth, 280.0f) << "nothing stands beside the text";
	const ButtonLines_D two = PlaceIn(130.0f);
	EXPECT_EQ(two.Lines, (Lines_T { 1u, 1u, 2u }));
	EXPECT_EQ(two.Count, 2u);
	const ButtonLines_D each = PlaceIn(50.0f);
	EXPECT_EQ(each.Lines, (Lines_T { 1u, 2u, 3u })) << "one that is wider than its line has it for itself";
	EXPECT_FLOAT_EQ(each.ButtonWidth, 70.0f) << "and its label is cut to it";
	EXPECT_EQ(each.Count, 3u);
}

TEST(ButtonLinesTest, AShortTextNeedsNoMoreThanItself)
{
	const ButtonLines_D placed = PlaceIn(240.0f, 50.0f);
	EXPECT_EQ(placed.Count, 0u);
	EXPECT_FLOAT_EQ(placed.TextWidth, 50.0f);
	EXPECT_EQ(PlaceIn(239.0f, 50.0f).Count, 1u);
}

TEST(ButtonLinesTest, WithoutButtonsTheTextHasItsLine)
{
	const ButtonLines_D placed = PlaceButtons({}, 300.0f, kLeast, 40.0f, 60.0f);
	EXPECT_TRUE(placed.Lines.empty());
	EXPECT_EQ(placed.Count, 0u);
	EXPECT_FLOAT_EQ(placed.TextWidth, 40.0f);
}
