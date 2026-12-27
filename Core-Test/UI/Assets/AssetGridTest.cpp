// The list with columns (UI/Assets/AssetGrid.h), without a device. Invariants:
// - it submits the rows on the screen and no others, however many there are;
// - a click on a header asks for an order, once, and the caller's own order is never taken for a click;
// - a row is selected as a tile is, stays so when the rows are sorted, and is opened by a double click;
// - what stands in a cell is an item of its own, a reference cell too;
// - cells are selected as a rectangle, of which the cell with the keyboard is left when the rows are sorted.
#include "UI/Assets/WidgetTestWorld.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <algorithm>
#include <numeric>

#include "TestCommon.h"

#include "UI/Assets/AssetGrid.h"
#include "UI/Assets/ReferenceCell.h"
#include "UI/ImGuiString.h"

using namespace frt;
using namespace frt::assets;


namespace
{
constexpr float kNameWidth = 12.0f;
constexpr float kNumberWidth = 8.0f;

[[nodiscard]] SelectionEntry_D MakeEntry (uint32 Number)
{
	SelectionEntry_D entry;
	entry.Asset.Guid.Bytes[0] = 1u;
	entry.Asset.SubId = Number;
	return entry;
}


// Numbered rows of three columns, in the order of Order.
struct GridWorld_T : test::WidgetTestWorld_T
{
	explicit GridWorld_T (uint32 Count)
	{
		Order.resize(Count);
		std::iota(Order.begin(), Order.end(), 0u);
		Host.Columns = Columns;
		Host.RowCount = Count;
		Host.GetEntry = [this] (uint32 Row) { return MakeEntry(Order[Row]); };
		Host.DrawCell = [this] (uint32 Row, uint32 Column)
		{
			ui::TextUnformatted(FString::Format("{}/{}", Order[Row], Column));
			Note(FString::Format("{}/{}", Order[Row], Column));
		};
		DrawContent = [this]
		{
			Corner = ImGui::GetCursorScreenPos();
			const ui::AssetGridInput_D input = Grid.Draw("рядки", Host, Selection);
			Sorts += input.bSorted ? 1u : 0u;
			if (input.bSorted)
			{
				Sorted = input;
			}
			Opened = input.OpenedRow ? input.OpenedRow : Opened;
		};
		Run(3u);
	}

	void ClickHeader (uint32 Column)
	{
		const float em = ImGui::GetFontSize();
		Click(ImVec2(
			Corner.x + em * (Column == 0u ? 2.0f : kNameWidth + 2.0f + kNumberWidth * static_cast<float>(Column - 1u)),
			Corner.y + em * 0.7f));
		Wait();
	}

	[[nodiscard]] std::vector<uint64> SelectedRows () const
	{
		std::vector<uint64> rows;
		for (const SelectionEntry_D& entry : Selection.GetEntries())
		{
			rows.push_back(entry.Asset.SubId);
		}
		return rows;
	}

	const std::vector<ui::AssetGridColumn_D> Columns = {
		{ "$Name", "Name", kNameWidth }, { "Damage", "Damage", kNumberWidth }, { "Rate", "Rate", kNumberWidth }
	};
	std::vector<uint32> Order;
	ui::AssetGridHost_H Host;
	ui::AssetGrid_T Grid;
	ImVec2 Corner;
	uint32 Sorts = 0u;
	ui::AssetGridInput_D Sorted;
	std::optional<uint32> Opened;
};


using Rows_T = std::vector<uint64>;
}


TEST(AssetGridTest, AGridOfAHundredThousandRowsDrawsTheOnesOnTheScreen)
{
	FRT_TEST_MEMORY_POOL();
	GridWorld_T world(100'000u);
	uint32 required = 0u;
	world.Host.RequireRows = [&required] (uint32 End) { required = std::max(required, End); };
	world.Run();
	EXPECT_GT(world.Grid.GetDrawnRows(), 20u);
	EXPECT_LT(world.Grid.GetDrawnRows(), 200u);
	EXPECT_GE(required, world.Grid.GetDrawnRows() - 5u);
	EXPECT_LT(required, 200u);
	world.Click("3/0");
	EXPECT_EQ(world.SelectedRows(), (Rows_T { 3u }));

	world.Grid.FocusRow(60'000u);
	world.Run(4u);
	EXPECT_LT(world.Grid.GetDrawnRows(), 200u);
	EXPECT_TRUE(world.Places.contains("60000/0")) << "it scrolled there";
	EXPECT_GT(required, 60'000u);

	// Rows that are not there yet are neither asked for their entry nor drawn.
	world.Host.IsReady = [] (uint32 Row) { return Row < 60'000u; };
	world.Run();
	EXPECT_FALSE(world.Places.contains("60000/0"));
	EXPECT_TRUE(world.Places.contains("59999/0"));
}

TEST(AssetGridTest, AClickOnAHeaderAsksForAnOrderOnce)
{
	FRT_TEST_MEMORY_POOL();
	GridWorld_T world(50u);
	world.Host.SortColumn = "$Name";
	world.Run(3u);
	EXPECT_EQ(world.Sorts, 0u) << "the caller's own order is no click";
	world.ClickHeader(1u);
	ASSERT_EQ(world.Sorts, 1u);
	EXPECT_EQ(world.Sorted.SortColumn, "Damage");
	EXPECT_FALSE(world.Sorted.bDescending);
	world.Host.SortColumn = "Damage";
	world.Run(3u);
	world.ClickHeader(1u);
	ASSERT_EQ(world.Sorts, 2u);
	EXPECT_EQ(world.Sorted.SortColumn, "Damage");
	EXPECT_TRUE(world.Sorted.bDescending);
	world.Host.bDescending = true;
	world.Run(3u);
	world.Host.SortColumn = "Rate";   // the caller chose another one
	world.Host.bDescending = false;
	world.Run(3u);
	EXPECT_EQ(world.Sorts, 2u);
	world.ClickHeader(2u);
	ASSERT_EQ(world.Sorts, 3u);
	EXPECT_EQ(world.Sorted.SortColumn, "Rate");
	EXPECT_TRUE(world.Sorted.bDescending);
}

TEST(AssetGridTest, RowsWithoutAnOrderShowNone)
{
	FRT_TEST_MEMORY_POOL();
	GridWorld_T world(50u);
	const auto click = [&world]
	{
		world.ClickHeader(0u);
		world.Host.SortColumn = world.Sorted.SortColumn;
		world.Host.bDescending = world.Sorted.bDescending;
		world.Run(3u);
	};
	click();
	ASSERT_EQ(world.Sorts, 1u);
	EXPECT_EQ(world.Sorted.SortColumn, "$Name");
	EXPECT_FALSE(world.Sorted.bDescending) << "the first click, and no arrow stood there before it";
	click();
	click();
	ASSERT_EQ(world.Sorts, 3u);
	EXPECT_EQ(world.Sorted.SortColumn, "$Name") << "a caller who always has an order is not asked for none";
	world.Host.bUnsortable = true;
	world.Host.bDescending = true;
	world.Run(3u);
	click();
	ASSERT_EQ(world.Sorts, 4u);
	EXPECT_TRUE(world.Sorted.SortColumn.IsEmpty());
	world.Host.SortColumn = "Gone";   // of a column that is not there
	world.Run(3u);
	click();
	ASSERT_EQ(world.Sorts, 5u);
	EXPECT_EQ(world.Sorted.SortColumn, "$Name");
	EXPECT_FALSE(world.Sorted.bDescending);
}

TEST(AssetGridTest, ASelectedRowStaysSelectedWhereverItGoes)
{
	FRT_TEST_MEMORY_POOL();
	GridWorld_T world(10u);
	world.Click("2/0");
	world.Wait();
	std::ranges::reverse(world.Order);
	world.Run(2u);
	EXPECT_EQ(world.SelectedRows(), (Rows_T { 2u }));
	world.Press(ImGuiKey_DownArrow);
	EXPECT_EQ(world.SelectedRows(), (Rows_T { 1u })) << "the keyboard went with the row";
	world.Click("5/1");
	world.Hold(true);
	world.Hold(false);
	world.Run();
	ASSERT_TRUE(world.Opened);
	EXPECT_EQ(world.Order[*world.Opened], 5u);
}

TEST(AssetGridTest, AReferenceInACellOpensItsPicker)
{
	FRT_TEST_MEMORY_POOL();


	struct Resolver_T : ui::IReferenceTextResolver
	{
		virtual bool Resolve (FStringView, reflect::TypeId, bool, SArchiveRef&, FString&) const override
		{
			return false;
		}
		virtual bool DrawCell (const ui::ReferenceCell_D&, SArchiveRef&) const override { return false; }
	};


	GridWorld_T world(5u);
	world.Host.bCells = true;
	ui::ReferenceCell_D cell;
	cell.Target = world.GetCore().Texture;
	ui::ReferenceCellHost_H host;
	host.View = &world.View();
	ImGuiID itsOwn = 0u;
	ImGuiID ofTheGrid = 0u;
	const auto drawText = world.Host.DrawCell;
	world.Host.DrawCell = [&] (uint32 Row, uint32 Column)
	{
		if (Column != 1u)
		{
			drawText(Row, Column);
			return;
		}
		ofTheGrid = Row == 2u ? GImGui->LastItemData.ID : ofTheGrid;
		itsOwn = Row == 2u ? ImGui::GetID("##cell") : itsOwn;
		ImGui::SetNextItemWidth(100.0f);
		SArchiveRef out;
		(void)ui::DrawReferenceCell(Resolver_T(), host, cell, out);
		world.Note(FString::Format("reference {}", Row));
	};
	world.Run(2u);
	EXPECT_NE(itsOwn, ofTheGrid) << "two items of one id";
	world.Click("reference 2");
	world.Run(2u);
	EXPECT_TRUE(ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
}

TEST(AssetGridTest, CellsAreSelectedAsARectangle)
{
	FRT_TEST_MEMORY_POOL();
	GridWorld_T world(10u);
	world.Host.bCells = true;
	world.Run(2u);
	EXPECT_FALSE(world.Grid.GetCells());
	world.Click("2/2");
	ASSERT_TRUE(world.Grid.GetCells());
	EXPECT_EQ(*world.Grid.GetCells(), (ui::AssetGridCells_D { 2u, 2u, 2u, 2u }));
	world.Wait();
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, true);
	world.Click("4/1");
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
	ASSERT_TRUE(world.Grid.GetCells());
	EXPECT_EQ(*world.Grid.GetCells(), (ui::AssetGridCells_D { 2u, 4u, 1u, 2u }));
	std::ranges::reverse(world.Order);
	world.Run(2u);
	ASSERT_TRUE(world.Grid.GetCells());
	EXPECT_EQ(*world.Grid.GetCells(), (ui::AssetGridCells_D { 5u, 5u, 1u, 1u })) << "the row with the number 4";
}
#endif
