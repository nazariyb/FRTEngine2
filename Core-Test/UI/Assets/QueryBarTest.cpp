// The field for a query (UI/Assets/QueryBar.h), without a device. Invariants:
// - the parts of a text that parses are found where they stand, and one that does not has none;
// - what is taken out or added leaves a text that parses, and a term that is added narrows every alternative;
// - no word is looked for inside a letter;
// - what applies to the whole query (rows, order:, limit:) belongs to no alternative, and none takes it along;
// - Esc clears the text first and leaves the field second; in a picker it is not the field's, and Up and Down go to the lines
//   while the text keeps the keyboard;
// - a text that is set from outside replaces the one that is being typed.
#include "UI/Assets/WidgetTestWorld.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include "TestCommon.h"

#include "Assets/Registry/AssetQuery.h"
#include "UI/Assets/QueryBar.h"

using namespace frt;
using namespace frt::assets;


namespace
{
using Names_T = std::vector<FString>;

[[nodiscard]] Names_T PartsOf (FStringView Text)
{
	Names_T parts;
	for (const ui::QueryChip_D& chip : ui::FindQueryChips(Text))
	{
		parts.emplace_back(Text.Mid(chip.Begin, chip.End - chip.Begin));
	}
	return parts;
}


struct BarWorld_T : test::WidgetTestWorld_T
{
	BarWorld_T ()
	{
		Host.View = &View();
		DrawContent = [this]
		{
			Input = Bar.DrawField(Host, 500.0f);
			Changes += Input.bChanged ? 1u : 0u;
			Lines += Input.Lines;
			Pages += Input.Pages;
			Enters += Input.bEnter ? 1u : 0u;
			Downs += Input.bDown ? 1u : 0u;
			Changes += Bar.DrawChips(Host) ? 1u : 0u;
		};
		Bar.Focus();
		Run(3u);
	}

	ui::QueryBar_T Bar;
	ui::QueryBarHost_H Host;
	ui::QueryBarInput_D Input;
	uint32 Changes = 0u;
	uint32 Enters = 0u;
	uint32 Downs = 0u;
	int32 Lines = 0;
	int32 Pages = 0;
};
}


TEST(QueryBarTest, TheTextIsCutIntoTheTermsThatTheQueryHas)
{
	EXPECT_EQ(PartsOf("type:Texture камінь -label:old"), (Names_T { "type:Texture", "камінь", "-label:old" }));
	EXPECT_EQ(PartsOf("  (a or b)  Width>=1024 "), (Names_T { "(a or b)", "Width>=1024" }));
	EXPECT_EQ(PartsOf("type:Texture a or type:Material"), (Names_T { "type:Texture a", "type:Material" }));
	EXPECT_EQ(PartsOf("dir:\"/Project/Два слова\" x"), (Names_T { "dir:\"/Project/Два слова\"", "x" }));
	EXPECT_EQ(
		PartsOf("Mode in (Fast, \"a) b\") order:Width desc limit:5"),
		(Names_T { "Mode in (Fast, \"a) b\")", "order:Width desc", "limit:5" }));
	EXPECT_EQ(PartsOf(""), Names_T {});
	EXPECT_EQ(PartsOf("(a"), Names_T {}) << "it does not parse";
}

TEST(QueryBarTest, WhatIsTakenOutOrAddedLeavesAQuery)
{
	for (const char* const text : {
		"type:Texture камінь -label:old", "(a or b) Width>=1024", "a or b or c", "a b or c", "x order:Width desc"
	})
	{
		for (const ui::QueryChip_D& chip : ui::FindQueryChips(text))
		{
			const FString rest = ui::RemoveQueryChip(text, chip);
			EXPECT_TRUE(SAssetQuery::Parse(rest)) << text << " -> " << rest.CStr();
		}
	}
	EXPECT_EQ(ui::RemoveQueryChip("a or b or c", ui::FindQueryChips("a or b or c")[1]), "a or c");
	EXPECT_EQ(ui::RemoveQueryChip("a or b", ui::FindQueryChips("a or b")[1]), "a");
	EXPECT_EQ(ui::RemoveQueryChip("a b or c", ui::FindQueryChips("a b or c")[0]), "c");
	EXPECT_EQ(ui::RemoveQueryChip("x Width>=5  y", ui::FindQueryChips("x Width>=5  y")[1]), "x y");
	EXPECT_EQ(ui::RemoveQueryChip("x", ui::FindQueryChips("x")[0]), "");
	EXPECT_EQ(ui::AddQueryTerm("", "type:Model"), "type:Model");
	EXPECT_EQ(ui::AddQueryTerm(" камінь ", "type:Model"), "камінь type:Model");
	EXPECT_EQ(ui::AddQueryTerm("a or b", "type:Model"), "(a or b) type:Model") << "it narrows both";
	EXPECT_EQ(ui::AddQueryTerm("(a or b) c", "type:Model"), "(a or b) c type:Model");
	EXPECT_EQ(ui::AddQueryTerm("order:Width", "type:Model"), "order:Width type:Model") << "no \"or\" in it";
}

TEST(QueryBarTest, AWordInAnyLettersIsATerm)
{
	// "or", "in" and "order:" are looked for where the second byte of a letter may stand.
	for (const char* const text :
		{ "aдерево", "x aд", "Mode aд", "ціна5", "зріз aдерево -label:іржа", "a oд", "a iн (б)" })
	{
		EXPECT_FALSE(ui::FindQueryChips(text).empty()) << text;
		EXPECT_EQ(ui::AddQueryTerm(text, "type:Model"), FString::Format("{} type:Model", text));
	}
	EXPECT_EQ(PartsOf("x aд"), (Names_T { "x", "aд" }));
	EXPECT_EQ(PartsOf("aдерево OR Їжак"), (Names_T { "aдерево", "Їжак" }));
	EXPECT_EQ(ui::RemoveQueryChip("x aд", ui::FindQueryChips("x aд")[0]), "aд");
}

TEST(QueryBarTest, WhatAppliesToTheWholeQueryBelongsToNoAlternative)
{
	EXPECT_EQ(PartsOf("rock or stone limit:5"), (Names_T { "rock", "stone", "limit:5" }));
	EXPECT_EQ(
		PartsOf("rows rock or stone order:Width desc"), (Names_T { "rows", "rock", "stone", "order:Width desc" }));
	for (const char* const text : {
		"rock or stone limit:5", "rock limit:5 or stone", "rock or limit:5 stone Width>=5",
		"rows rock or stone limit:5",
		"rock or stone order:Width desc limit:5", "limit:5 rock order:Width or stone"
	})
	{
		const std::optional<SAssetQuery> before = SAssetQuery::Parse(text);
		ASSERT_TRUE(before) << text;
		const auto check = [&] (const FString& After)
		{
			const std::optional<SAssetQuery> after = SAssetQuery::Parse(After);
			ASSERT_TRUE(after) << text << " -> " << After.CStr();
			EXPECT_EQ(after->LimitCount, before->LimitCount) << After.CStr();
			EXPECT_EQ(after->Order.has_value(), before->Order.has_value()) << After.CStr();
			EXPECT_EQ(after->Records, before->Records) << After.CStr();
		};
		const FString narrowed = ui::AddQueryTerm(text, "type:Model");
		check(narrowed);
		const std::optional<SAssetQuery> query = SAssetQuery::Parse(narrowed);
		EXPECT_TRUE(query && query->Types.size() == 1u) << "it narrows both: " << narrowed.CStr();
		for (const ui::QueryChip_D& chip : ui::FindQueryChips(text))
		{
			const FStringView part = FStringView(text).Mid(chip.Begin, chip.End - chip.Begin);
			if (part.StartsWith("rock") || part.StartsWith("stone"))
			{
				check(ui::RemoveQueryChip(text, chip));
			}
		}
	}
	EXPECT_EQ(ui::RemoveQueryChip("a limit:5 or b", ui::FindQueryChips("a limit:5 or b")[0]), "b limit:5");
}

TEST(QueryBarTest, EscClearsTheTextAndThenLeavesTheField)
{
	FRT_TEST_MEMORY_POOL();
	BarWorld_T world;
	ASSERT_TRUE(world.Bar.IsFieldActive());
	world.Type("type:");
	EXPECT_FALSE(world.Bar.GetParseError().IsEmpty()) << "it is not a query yet";
	world.Type("Texture");
	EXPECT_EQ(world.Bar.GetText(), "type:Texture");
	EXPECT_TRUE(world.Bar.GetParseError().IsEmpty()) << world.Bar.GetParseError().CStr();
	EXPECT_EQ(world.Changes, 2u);
	world.Press(ImGuiKey_DownArrow);
	EXPECT_EQ(world.Downs, 1u);
	world.Bar.Focus();
	world.Run(3u);
	world.Press(ImGuiKey_Escape);
	EXPECT_EQ(world.Bar.GetText(), "");
	EXPECT_TRUE(world.Bar.IsFieldActive());
	world.Press(ImGuiKey_Escape);
	EXPECT_FALSE(world.Bar.IsFieldActive());
}

TEST(QueryBarTest, InAPickerTheFieldKeepsTheKeyboardAndGivesTheMovesAway)
{
	FRT_TEST_MEMORY_POOL();
	BarWorld_T world;
	world.Host.bEscapeClears = false;
	world.Host.bTakesMoves = true;
	world.Type("камінь");
	world.Press(ImGuiKey_DownArrow);
	world.Press(ImGuiKey_DownArrow);
	world.Press(ImGuiKey_UpArrow);
	world.Press(ImGuiKey_PageDown);
	EXPECT_EQ(world.Lines, 1);
	EXPECT_EQ(world.Pages, 1);
	EXPECT_EQ(world.Bar.GetText(), "камінь");
	EXPECT_TRUE(world.Bar.IsFieldActive());
	world.Type("!");
	EXPECT_EQ(world.Bar.GetText(), "камінь!");
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Enters, 1u);
	EXPECT_EQ(world.Downs, 0u);
}

TEST(QueryBarTest, ATextFromOutsideReplacesTheTypedOne)
{
	FRT_TEST_MEMORY_POOL();
	BarWorld_T world;
	world.Type("камінь");
	world.Bar.SetText("dir:/Project/Images");
	world.Run(2u);
	EXPECT_EQ(world.Bar.GetText(), "dir:/Project/Images");
	EXPECT_TRUE(world.Bar.IsFieldActive());
	world.Type(" a");
	EXPECT_EQ(world.Bar.GetText(), "dir:/Project/Images a") << "and is what is typed on";
	const FString text = world.Read();
	EXPECT_TRUE(text.View().Contains("dir:/Project/Images")) << text.CStr();
	world.Host.Error = "column 3: no such folder";
	EXPECT_TRUE(world.Read().View().Contains("column 3: no such folder"));
}
#endif
