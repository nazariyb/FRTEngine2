#include "UI/Assets/AssetGrid.h"

#include <algorithm>

#if !defined(FRT_HEADLESS)
#include "imgui_internal.h"
#endif


#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
namespace frt::ui
{
namespace
{
// ImGui keeps the widths and the sort of a table by its id and a column's place, so other columns are another table.
[[nodiscard]] uint32 MakeSignature (std::span<const AssetGridColumn_D> Columns)
{
	uint32 signature = 2166136261u;
	for (const AssetGridColumn_D& column : Columns)
	{
		signature = (signature ^ static_cast<uint32>(column.Key.GetHash())) * 16777619u;
	}
	return signature;
}

// The column that the rows are sorted by; -1: none of these.
[[nodiscard]] int FindSortColumn (const AssetGridHost_H& Host)
{
	const auto found = std::ranges::find(Host.Columns, Host.SortColumn, &AssetGridColumn_D::Key);
	return found != Host.Columns.end() && found->bSortable ? static_cast<int>(found - Host.Columns.begin()) : -1;
}
}


void AssetGrid_T::SyncSort (const AssetGridHost_H& Host, AssetGridInput_D& Input, uint32 Signature)
{
	ImGuiTableSortSpecs* const specs = ImGui::TableGetSortSpecs();
	if (specs == nullptr)
	{
		return;
	}
	// The caller has the order: a table that is new, or whose caller chose another one, is told; only a click on a header of a
	// table that was told goes the other way.
	if (Signature != DrawnSignature || SyncedColumn != Host.SortColumn || bSyncedDescending != Host.bDescending)
	{
		if (const int column = FindSortColumn(Host); column >= 0)
		{
			ImGui::TableSetColumnSortDirection(
				column, Host.bDescending ? ImGuiSortDirection_Descending : ImGuiSortDirection_Ascending, false);
		}
		else if (specs->SpecsCount > 0)
		{
			ImGui::TableSetColumnSortDirection(specs->Specs[0].ColumnIndex, ImGuiSortDirection_None, false);
		}
		DrawnSignature = Signature;
		SyncedColumn = FString(Host.SortColumn);
		bSyncedDescending = Host.bDescending;
	}
	else if (specs->SpecsDirty)
	{
		const bool bAny = specs->SpecsCount > 0;
		const FString column = bAny ? Host.Columns[static_cast<size_t>(specs->Specs[0].ColumnIndex)].Key : FString();
		const bool bDescending = bAny && specs->Specs[0].SortDirection == ImGuiSortDirection_Descending;
		if (column != SyncedColumn || bDescending != bSyncedDescending)
		{
			Input.bSorted = true;
			Input.SortColumn = column;
			Input.bDescending = bDescending;
			SyncedColumn = column;
			bSyncedDescending = bDescending;
		}
	}
	if (ImGuiTableSortSpecs* const told = ImGui::TableGetSortSpecs())
	{
		told->SpecsDirty = false;
	}
}

void AssetGrid_T::CheckCells (const AssetGridHost_H& Host)
{
	const auto isThere = [&Host] (const std::optional<CellPlace_D>& Place)
	{
		return Place && Place->Row < Host.RowCount && Place->Column < Host.Columns.size()
			&& (!Host.IsReady || Host.IsReady(Place->Row)) && Host.GetEntry(Place->Row) == Place->Entry;
	};
	if (!Host.bCells || !isThere(Current))
	{
		Current.reset();
	}
	// A range of rows that were sorted since is another range: only the cell with the focus stays.
	if (!Current || !isThere(Anchor))
	{
		Anchor = Current;
	}
	Cells.reset();
	if (Current)
	{
		Cells = AssetGridCells_D {
			std::min(Anchor->Row, Current->Row),
			std::max(Anchor->Row, Current->Row),
			std::min(Anchor->Column, Current->Column),
			std::max(Anchor->Column, Current->Column),
		};
	}
}

void AssetGrid_T::DrawCellItem (const AssetGridHost_H& Host, uint32 Row, uint32 Column)
{
	const bool bSelected = Cells && Row >= Cells->FirstRow && Row <= Cells->LastRow && Column >= Cells->FirstColumn
		&& Column <= Cells->LastColumn;
	const ImVec2 start = ImGui::GetCursorPos();
	const bool bWasFocused = Current && Current->Row == Row && Current->Column == Column;
	// Not "##cell": the content stands in the same id stack, and a reference cell calls its line so.
	const bool bPressed = ImGui::Selectable(
		"##select", bSelected, ImGuiSelectableFlags_AllowOverlap, ImVec2(0.0f, ImGui::GetTextLineHeight()));
	if (bPressed || (ImGui::IsItemFocused() && !bWasFocused))
	{
		Current = CellPlace_D { Row, Column, Host.GetEntry(Row) };
		if (!ImGui::GetIO().KeyShift || !Anchor)
		{
			Anchor = Current;
		}
	}
	ImGui::SetCursorPos(start);
}

void AssetGrid_T::DrawRow (const AssetGridHost_H& Host, uint32 Row, AssetGridInput_D& Input)
{
	ImGui::TableNextRow();
	++DrawnRows;
	ImGui::TableNextColumn();
	if (Host.IsReady && !Host.IsReady(Row))
	{
		ImGui::TextDisabled("...");
		return;
	}
	const bool bSelected = Rows.BeginItem(Row);
	const ImVec2 start = ImGui::GetCursorPos();
	ImGui::Selectable(
		"##row", bSelected,
		ImGuiSelectableFlags_AllowOverlap
			| (Host.bCells ? ImGuiSelectableFlags_None : ImGuiSelectableFlags_SpanAllColumns),
		ImVec2(0.0f, ImGui::GetTextLineHeight()));
	if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
	{
		Input.OpenedRow = Row;
	}
	if (RowToFocus == Row)
	{
		RowToFocus.reset();
		ImGui::FocusItem();
		ImGui::SetScrollHereY(0.5f);
	}
	if (Host.AfterRow)
	{
		Host.AfterRow(Row);
	}
	ImGui::SetCursorPos(start);
	for (uint32 column = 0u; column < Host.Columns.size(); ++column)
	{
		if (column != 0u && !ImGui::TableNextColumn())
		{
			continue;
		}
		ImGui::PushID(static_cast<int>(column));
		if (Host.bCells && column != 0u)
		{
			DrawCellItem(Host, Row, column);
		}
		Host.DrawCell(Row, column);
		ImGui::PopID();
	}
	Rows.EndItem();
}

AssetGridInput_D AssetGrid_T::Draw (const char* Id, const AssetGridHost_H& Host, assets::AssetSelection_T& Selection)
{
	frt_assert(!Host.Columns.empty() && Host.GetEntry && Host.DrawCell);
	AssetGridInput_D input;
	DrawnRows = 0u;
	const uint32 signature = MakeSignature(Host.Columns);
	ImGui::PushID(Id);
	ImGui::PushID(static_cast<int>(signature));
	// Without the third state a table has an order always, and shows one that the rows are not in.
	const bool bCanHaveNone = Host.bUnsortable || FindSortColumn(Host) < 0;
	const ImGuiTableFlags flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_Hideable | ImGuiTableFlags_Reorderable
		| ImGuiTableFlags_Sortable | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollX
		| ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit
		| (bCanHaveNone ? ImGuiTableFlags_SortTristate : ImGuiTableFlags_None);
	if (ImGui::BeginTable("##grid", static_cast<int>(Host.Columns.size()), flags))
	{
		ImGui::TableSetupScrollFreeze(1, Host.DrawFilter ? 2 : 1);
		for (const AssetGridColumn_D& column : Host.Columns)
		{
			const bool bName = &column == Host.Columns.data();
			ImGui::TableSetupColumn(
				column.Header.CStr(),
				ImGuiTableColumnFlags_WidthFixed
					| (bName
						? ImGuiTableColumnFlags_NoHide | ImGuiTableColumnFlags_NoReorder
						: ImGuiTableColumnFlags_None)
					| (column.bSortable ? ImGuiTableColumnFlags_None : ImGuiTableColumnFlags_NoSort)
					| (column.bHidden ? ImGuiTableColumnFlags_DefaultHide : ImGuiTableColumnFlags_None),
				column.Width * ImGui::GetFontSize());
		}
		ImGui::TableHeadersRow();
		SyncSort(Host, input, signature);
		if (Host.DrawFilter)
		{
			ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
			for (uint32 column = 0u; column < Host.Columns.size(); ++column)
			{
				if (ImGui::TableSetColumnIndex(static_cast<int>(column)))
				{
					ImGui::PushID(static_cast<int>(column));
					ImGui::SetNextItemWidth(-1.0f);
					Host.DrawFilter(column);
					ImGui::PopID();
				}
			}
		}
		CheckCells(Host);
		Rows.Begin(Selection, Host.RowCount, Host.GetEntry, false);
		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(Host.RowCount));
		if (Rows.GetNeededItem() >= 0)
		{
			clipper.IncludeItemByIndex(Rows.GetNeededItem());
		}
		if (RowToFocus && *RowToFocus < Host.RowCount)
		{
			clipper.IncludeItemByIndex(static_cast<int>(*RowToFocus));
		}
		while (clipper.Step())
		{
			if (Host.RequireRows)
			{
				Host.RequireRows(static_cast<uint32>(clipper.DisplayEnd));
			}
			for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
			{
				DrawRow(Host, static_cast<uint32>(row), input);
			}
		}
		Rows.End();
		CheckCells(Host);
		ImGui::EndTable();
	}
	ImGui::PopID();
	ImGui::PopID();
	return input;
}
}
#endif
