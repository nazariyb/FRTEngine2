#pragma once

#include <functional>
#include <optional>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Containers/String.h"
#include "UI/Assets/AssetTileWidget.h"


/**
 * A list with columns, for assets and rows of tables. Dev builds only; in Headless builds, which have no ImGui, nothing here
 * is defined.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::ui
{
struct AssetGridColumn_D
{
	FString Key;   // what it is known by: the sort, and ImGui's memory of its width
	FString Header;
	float Width = 10.0f;   // at first, in units of the font's size
	bool bSortable = true;
	bool bHidden = false;   // at first; the menu of the header shows it
};


/**
 * What a grid shows. The functions are called while Draw runs and not after it. A row that is not there yet (IsReady) is
 * drawn as "...".
 */
struct AssetGridHost_H
{
	std::span<const AssetGridColumn_D> Columns;   // at least one: the first is the name, which stays when the others scroll
	uint32 RowCount = 0u;
	std::function<assets::SelectionEntry_D(uint32 Row)> GetEntry;
	std::function<void(uint32 Row, uint32 Column)> DrawCell;   // at the cell's start; it is clipped to the cell
	std::function<void(uint32 End)> RequireRows;               // null: all are there. The rows up to End are on the screen
	std::function<bool(uint32 Row)> IsReady;                   // null: always
	std::function<void(uint32 Row)> AfterRow;                  // null: nothing. After the item of the row: its drag, its menu
	std::function<void(uint32 Column)> DrawFilter;             // null: no line of filters below the headers
	// ---- the order that the rows are in: the caller sorts ----
	FStringView SortColumn;   // a Key; empty: none
	bool bDescending = false;
	bool bUnsortable = false;   // a third click on a header takes the order away
	// Cells are selected one by one, and a row by its first cell. Otherwise a row is one item.
	bool bCells = false;
};


// The cells that are selected, a rectangle of rows and columns as they are shown, both ends included.
struct AssetGridCells_D
{
	uint32 FirstRow = 0u;
	uint32 LastRow = 0u;
	uint32 FirstColumn = 0u;
	uint32 LastColumn = 0u;

	[[nodiscard]] bool operator== (const AssetGridCells_D&) const = default;
};


struct AssetGridInput_D
{
	std::optional<uint32> OpenedRow;   // by a double click; Enter is a command of the editor's (EEditorCommand::Open)
	bool bSorted = false;              // a header was clicked: these two are wanted now
	FString SortColumn;
	bool bDescending = false;
};


/**
 * The grid: an ImGui table whose rows cost only where they are drawn, so a list may have any length. The first column stays
 * in place, columns can be resized and hidden, a click on a header sorts, and rows are selected as everywhere
 * (AssetSelectionScope_T). It fills the rest of the window. Main thread.
 */
class FRT_CORE_API AssetGrid_T
{
public:
	AssetGridInput_D Draw (const char* Id, const AssetGridHost_H& Host, assets::AssetSelection_T& Selection);
	// The next Draw scrolls to that row and gives it the keyboard.
	void FocusRow (uint32 Row) noexcept { RowToFocus = Row; }
	// Of the last Draw (bCells); nullopt: none. Where other rows stand now, the cell with the keyboard alone, at its new place.
	[[nodiscard]] const std::optional<AssetGridCells_D>& GetCells () const noexcept { return Cells; }
	// How many rows the last Draw submitted.
	[[nodiscard]] uint32 GetDrawnRows () const noexcept { return DrawnRows; }
	[[nodiscard]] bool IsPaneFocused () const noexcept { return Rows.IsPaneFocused(); }

private:
	struct CellPlace_D
	{
		uint32 Row = 0u;
		uint32 Column = 0u;
		assets::SelectionEntry_D Entry;   // of the row, which tells whether it still stands there
	};


	void SyncSort (const AssetGridHost_H& Host, AssetGridInput_D& Input, uint32 Signature);
	void DrawRow (const AssetGridHost_H& Host, uint32 Row, AssetGridInput_D& Input);
	// The item of a cell below its content.
	void DrawCellItem (const AssetGridHost_H& Host, uint32 Row, uint32 Column);
	void CheckCells (const AssetGridHost_H& Host);

	AssetSelectionScope_T Rows;
	std::optional<uint32> RowToFocus;
	uint32 DrawnRows = 0u;
	// ---- the sort that the table was given last ----
	uint32 DrawnSignature = 0u;
	FString SyncedColumn;
	bool bSyncedDescending = false;
	// ---- the selected cells: from the anchor to the current one ----
	std::optional<CellPlace_D> Anchor;
	std::optional<CellPlace_D> Current;
	std::optional<AssetGridCells_D> Cells;
};
}
#endif
