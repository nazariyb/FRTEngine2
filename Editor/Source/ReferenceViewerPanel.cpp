#include "ReferenceViewerPanel.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <optional>
#include <utility>

#include "imgui.h"

#include "EditorCommands.h"
#include "EditorContext.h"
#include "EditorLayout.h"
#include "EditorPanels.h"
#include "ThumbnailCache.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Registry/RegistryView.h"
#include "Engine/Engine.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "UI/Assets/AssetStyle.h"
#include "UI/ImGuiString.h"
#include "Unicode/DisplayText.h"
#endif


namespace frt::editor
{
#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr float kMiddlePictureSize = 8.0f;   // in units of the font's size

[[nodiscard]] bool IsThere (const EditorContext_H& Context, const assets::NavigationPlace_D& Place)
{
	return Context.View != nullptr && Context.View->Find(Place.Focused.Asset).has_value();
}

void DrawInfo (FStringView Text)
{
	ImGui::PushStyleColor(ImGuiCol_Text, ui::kInfoColor);
	ui::TextUnformatted(Text);
	ImGui::PopStyleColor();
}

// What stands behind the name: the word of the edge, and the field that it is in or how many a group has.
[[nodiscard]] FString DescribeEdge (const assets::ReferenceRow_D& Row)
{
	FString text(assets::GetReferenceEdgeText(Row.Edge));
	if (!Row.FieldPath.IsEmpty())
	{
		text += "  " + unicode::ToDisplayText(Row.FieldPath);
	}
	if (Row.bMore)
	{
		text += " and others";
	}
	return text;
}
}


void ReferenceViewerPanel_T::Execute (EEditorCommand Command, const EditorContext_H& Context)
{
	const auto exists = [&] (const assets::NavigationPlace_D& Place) { return IsThere(Context, Place); };
	switch (Command)
	{
		case EEditorCommand::HistoryBack: GoTo(History.GoBack(exists)); break;
		case EEditorCommand::HistoryForward: GoTo(History.GoForward(exists)); break;
		case EEditorCommand::Find: bFocusFilter = true; break;
		case EEditorCommand::Open:
			// Of a button Enter is a press, and no line has the keyboard then.
			if (FocusedRow != nullptr && FocusedRow->Entry.Asset.IsValid())
			{
				Context.Panels.OpenAsset(FocusedRow->Entry);
			}
			else if (FocusedRow != nullptr && !FocusedRow->CodeFile.IsEmpty() && FocusedRow->Children.empty())
			{
				OpenCode(*FocusedRow);
			}
			break;
		case EEditorCommand::Copy:
		{
			FString text;
			for (const assets::SelectionEntry_D& entry : Context.Selection.GetEntries())
			{
				const std::optional<assets::SRecordId> record =
					Context.View != nullptr ? Context.View->Find(entry.Asset) : std::nullopt;
				if (record.has_value())
				{
					text += (text.IsEmpty() ? "" : "\n") + assets::MakeReferenceText(*Context.View, *record);
				}
			}
			if (!text.IsEmpty())
			{
				ImGui::SetClipboardText(text.CStr());
			}
			break;
		}
		default: break;
	}
}

void ReferenceViewerPanel_T::ShutDown () {}

void ReferenceViewerPanel_T::Follow (const EditorContext_H& Context, bool bFromColumns)
{
	const uint64 revision = Context.Selection.GetRevision();
	if (std::exchange(bShown, false))
	{
		SelectionRevision = revision;
	}
	if (revision == SelectionRevision && Middle.IsValid())
	{
		return;
	}
	const bool bChanged = revision != SelectionRevision;
	SelectionRevision = revision;
	// What is selected in the columns is a look at it, and the asset in the middle stays. The focus may have left them since
	// they were drawn.
	const assets::SelectionEntry_D* const focused = Context.Selection.GetFocused();
	if (focused != nullptr && focused->Asset.IsValid()
		&& (!Middle.IsValid() || (bChanged && !bPinned && !(bFocused && bFromColumns))))
	{
		SetMiddle(focused->Asset);
	}
}

void ReferenceViewerPanel_T::Show (const assets::SAssetId& Asset)
{
	bOpen = true;
	bFront = true;
	if (Asset.IsValid())
	{
		SetMiddle(Asset);
		bShown = true;
	}
}

void ReferenceViewerPanel_T::SetMiddle (const assets::SAssetId& Asset)
{
	assets::NavigationPlace_D place;
	place.Focused.Asset = Asset;
	History.Visit(std::move(place));
	GoTo(History.GetCurrent());
}

void ReferenceViewerPanel_T::GoTo (const assets::NavigationPlace_D* Place)
{
	if (Place != nullptr && Place->Focused.Asset != Middle)
	{
		Middle = Place->Focused.Asset;
		UsedBy.Toggled.clear();
		Uses.Toggled.clear();
		Problem.Clear();
		bViewDirty = true;
	}
}

void ReferenceViewerPanel_T::UpdateView (const EditorContext_H& Context)
{
	const uint64 codeRevision = Context.CodeUses != nullptr ? Context.CodeUses->GetRevision() : 0u;
	const bool bNewView = bViewDirty || ViewRevision != Context.View->GetRevision() || CodeRevision != codeRevision;
	if (const double now = ImGui::GetTime(); bNewView || now - TileSince > ui::AssetPane_T::kTileSeconds)
	{
		TileSince = now;
		const std::optional<assets::SRecordId> record = Context.View->Find(Middle);
		Tile = record.has_value()
			? assets::MakeAssetTile(*Context.View, *record, Context.Panels.ContentBrowser.MakeTileSources(Context))
			: assets::AssetTile_D {};
	}
	if (bNewView)
	{
		bViewDirty = false;
		ViewRevision = Context.View->GetRevision();
		CodeRevision = codeRevision;
		const std::vector<assets::CodeUse_D> uses =
			Context.CodeUses != nullptr ? Context.CodeUses->FindUsesOf(Middle) : std::vector<assets::CodeUse_D>();
		Shown = assets::MakeReferenceView(*Context.View, Middle, uses);
		bLinesDirty = true;
	}
	if (bLinesDirty)
	{
		bLinesDirty = false;
		const auto list = [&] (const std::vector<assets::ReferenceRow_D>& Rows, Column_T& Column)
		{
			Column.Lines = assets::ListReferenceLines(Rows, Filter, Column.Toggled);
			Column.Shown = static_cast<uint32>(std::count_if(
				Column.Lines.begin(), Column.Lines.end(),
				[] (const assets::ReferenceLine_H& Line) { return Line.Depth == 0u; }));
		};
		list(Shown.UsedBy, UsedBy);
		list(Shown.Uses, Uses);
	}
}

void ReferenceViewerPanel_T::Draw (const EditorContext_H& Context)
{
	bFocused = false;
	const bool bFromColumns = std::exchange(bColumnFocused, false);
	FocusedRow = nullptr;
	if (!bOpen)
	{
		return;
	}
	if (std::exchange(bFront, false))
	{
		ForgetLastUsedItem(kName);
		ImGui::SetNextWindowFocus();
	}
	const bool bVisible = ImGui::Begin(kName, &bOpen);
	bFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
	if (bVisible)
	{
		if (Context.View == nullptr)
		{
			ImGui::TextDisabled("No asset registry here.");
		}
		else
		{
			Follow(Context, bFromColumns);
			if (!Middle.IsValid())
			{
				ImGui::TextDisabled("Select an asset to see what uses it and what it uses.");
			}
			else
			{
				DrawFilter(Context);
				UpdateView(Context);
				if (ImGui::BeginTable("##columns", 3, ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV))
				{
					ImGui::TableSetupColumn("##used by", ImGuiTableColumnFlags_WidthStretch, 2.0f);
					ImGui::TableSetupColumn("##asset", ImGuiTableColumnFlags_WidthStretch, 1.0f);
					ImGui::TableSetupColumn("##uses", ImGuiTableColumnFlags_WidthStretch, 2.0f);
					// The heads in a row of their own, so that they stand at one height.
					ImGui::TableNextRow();
					ImGui::TableNextColumn();
					DrawTitle(Context, "used by", Shown.UsedBy, UsedBy);
					if (Filter.bCode && Context.CodeUses != nullptr && Context.CodeUses->GetSnapshot() == nullptr)
					{
						DrawInfo("source code: ...");
						ImGui::SetItemTooltip("The source code is still being read: it may use this too");
					}
					ImGui::TableNextColumn();
					ui::DrawTextCut(Tile.Name, ImGui::GetContentRegionAvail().x);
					ImGui::TableNextColumn();
					DrawTitle(Context, "uses", Shown.Uses, Uses);
					ImGui::TableNextRow();
					ImGui::TableNextColumn();
					DrawColumn(Context, "##used by", UsedBy);
					ImGui::TableNextColumn();
					DrawMiddle(Context);
					ImGui::TableNextColumn();
					DrawColumn(Context, "##uses", Uses);
					bColumnFocused = UsedBy.Scope.IsPaneFocused() || Uses.Scope.IsPaneFocused();
					ImGui::EndTable();
				}
			}
		}
	}
	ImGui::End();
}

void ReferenceViewerPanel_T::DrawFilter (const EditorContext_H& Context)
{
	const auto exists = [&] (const assets::NavigationPlace_D& Place) { return IsThere(Context, Place); };
	ImGui::BeginDisabled(!History.CanGoBack(exists));
	if (ImGui::ArrowButton("##back", ImGuiDir_Left))
	{
		GoTo(History.GoBack(exists));
	}
	ImGui::EndDisabled();
	ImGui::SameLine();
	ImGui::BeginDisabled(!History.CanGoForward(exists));
	if (ImGui::ArrowButton("##forward", ImGuiDir_Right))
	{
		GoTo(History.GoForward(exists));
	}
	ImGui::EndDisabled();
	ImGui::SameLine();
	ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
	if (bFocusFilter)
	{
		ImGui::SetKeyboardFocusHere();
		bFocusFilter = false;
	}
	bLinesDirty |= ui::InputTextWithHint("##search", "search", Filter.Text);
	ImGui::SetItemDefaultFocus();   // or the first button would have the keyboard as the panel appears, and it goes back
	ImGui::SameLine();
	bLinesDirty |= ImGui::Checkbox("assets", &Filter.bAssets);
	ImGui::SameLine();
	bLinesDirty |= ImGui::Checkbox("code", &Filter.bCode);
	ImGui::SameLine();
	bLinesDirty |= ImGui::Checkbox("editor only", &Filter.bEditorOnly);
	ImGui::SetItemTooltip("Also the references that no cook follows");
	ImGui::SameLine(0.0f, ImGui::GetFontSize());
	ImGui::Checkbox("pinned", &bPinned);
	ImGui::SetItemTooltip("Keeps this asset in the middle, whatever is selected");
	if (!Problem.IsEmpty())
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ui::kErrorColor);
		ui::DrawTextCut(Problem, ImGui::GetContentRegionAvail().x);
		ImGui::PopStyleColor();
	}
}

void ReferenceViewerPanel_T::DrawMiddle (const EditorContext_H& Context)
{
	const float width = ImGui::GetContentRegionAvail().x;
	if (Tile.Name.IsEmpty())
	{
		ImGui::PushTextWrapPos(0.0f);
		DrawInfo("What stood here is not in the project any more.");
		ImGui::PopTextWrapPos();
		return;
	}
	const float picture = std::min(ImGui::GetFontSize() * kMiddlePictureSize, std::max(width, 1.0f));
	ImGui::PushStyleColor(ImGuiCol_Text, ui::kInfoColor);
	ui::DrawTextCut(Tile.Type, width);
	ImGui::PopStyleColor();
	ui::DrawAssetPicture(Tile, Context.Panels.Thumbnails.Find(Tile.Entry.Asset), picture);
	ImGui::SetItemTooltip("%s", unicode::ToDisplayText(Tile.Path).CStr());
	(void)ui::DrawAssetBadges(Tile);
	if (ImGui::Button("Open"))
	{
		Context.Panels.OpenAsset(Tile.Entry);
	}
	ImGui::SameLine();
	if (ImGui::GetContentRegionAvail().x < ImGui::CalcTextSize("Show").x + ImGui::GetStyle().FramePadding.x * 2.0f)
	{
		ImGui::NewLine();
	}
	if (ImGui::Button("Show"))
	{
		Context.Panels.ShowInBrowser(Tile.Entry);
	}
	ImGui::SetItemTooltip("Shows it in the browser");
}

void ReferenceViewerPanel_T::DrawTitle (
	const EditorContext_H& Context,
	const char* Title,
	const std::vector<assets::ReferenceRow_D>& Rows,
	const Column_T& Column)
{
	const assets::CAssetRegistry* const registry = Context.Engine.GetAssetRegistry();
	if (registry == nullptr || !registry->IsInitialScanComplete())
	{
		ui::TextUnformatted(FString::Format("{} (...)", Title));   // what the registry has by now is not all
		return;
	}
	ui::TextUnformatted(
		Column.Shown == Rows.size()
			? FString::Format("{} ({})", Title, Rows.size())
			: FString::Format("{} ({} of {})", Title, Column.Shown, Rows.size()));
}

void ReferenceViewerPanel_T::DrawColumn (const EditorContext_H& Context, const char* Id, Column_T& Column)
{
	// They stay as they are for the whole frame: what a press opens or closes is listed in the next one (bLinesDirty).
	const std::vector<assets::ReferenceLine_H>& lines = Column.Lines;
	if (ImGui::BeginChild(Id))
	{
		Column.Scope.Begin(
			Context.Selection, static_cast<uint32>(lines.size()),
			[&lines] (uint32 Index) { return lines[Index].Row->Entry; }, false);
		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(lines.size()), ImGui::GetTextLineHeightWithSpacing());
		if (const int needed = Column.Scope.GetNeededItem(); needed >= 0)
		{
			clipper.IncludeItemByIndex(needed);
		}
		while (clipper.Step())
		{
			for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
			{
				const bool bSelected = Column.Scope.BeginItem(static_cast<uint32>(i));
				DrawLine(Context, lines[static_cast<size_t>(i)], Column, bSelected);
				Column.Scope.EndItem();
			}
		}
		Column.Scope.End();
	}
	ImGui::EndChild();
}

void ReferenceViewerPanel_T::DrawLine (
	const EditorContext_H& Context,
	const assets::ReferenceLine_H& Line,
	Column_T& Column,
	bool bSelected)
{
	const assets::ReferenceRow_D& row = *Line.Row;
	const float em = ImGui::GetFontSize();
	const ImVec2 start = ImGui::GetCursorScreenPos();
	const float available = ImGui::GetContentRegionAvail().x;
	const bool bTouched = Context.Commands != nullptr && row.Entry.Asset.IsValid()
		&& Context.Commands->IsTouched(row.Entry.Asset, row.Path);
	// Many lines have nothing that can be selected, by which the scope would tell them apart: their own names do, the head of a
	// group and an entry of it included.
	ImGui::PushID(row.Path.CStr());
	ImGui::PushID(static_cast<int>(Line.Depth));
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (bTouched ? 0.5f : 1.0f));
	ImGui::Selectable("##line", bSelected, ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_AllowDoubleClick);
	FocusedRow = ImGui::IsItemFocused() ? &row : FocusedRow;
	if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
	{
		if (row.Entry.Asset.IsValid())
		{
			SetMiddle(row.Entry.Asset);
		}
		else if (!row.CodeFile.IsEmpty() && row.Children.empty())
		{
			OpenCode(row);
		}
	}
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
	{
		FString tooltip = unicode::ToDisplayText(row.Path);
		if (!row.Type.IsEmpty())
		{
			tooltip += "\n" + row.Type;
		}
		if (!row.FieldPath.IsEmpty())
		{
			tooltip += "\n" + unicode::ToDisplayText(row.FieldPath);
		}
		if (row.bMissing)
		{
			tooltip += "\nNothing is there.";
		}
		if (row.bRedirected)
		{
			tooltip += "\nIt is found by a former name: the reference is not written anew yet.";
		}
		ImGui::SetTooltip("%s", tooltip.CStr());
	}
	if (row.Entry.Asset.IsValid())
	{
		ui::DragAsset(row.Entry, row.Name, &Context.Selection);
	}
	if (ImGui::BeginPopupContextItem("##menu"))
	{
		DrawLineMenu(Context, row);
		ImGui::EndPopup();
	}
	ui::DrawOverItem([&]
	{
		const float indent = em * static_cast<float>(Line.Depth);
		ImGui::SetCursorScreenPos(ImVec2(start.x + indent, start.y));
		if (!row.Children.empty())
		{
			// Its place in the line is that of an arrow, whose button would be as high as a frame.
			const float height = ImGui::GetTextLineHeight();
			if (ImGui::InvisibleButton("##open", ImVec2(em, height), ImGuiButtonFlags_EnableNav))
			{
				if (Column.Toggled.erase(row.Path) == 0u)
				{
					Column.Toggled.insert(row.Path);
				}
				bLinesDirty = true;
			}
			ImGui::GetWindowDrawList()->AddText(
				ImGui::GetItemRectMin(),
				ImGui::GetColorU32(ImGui::IsItemHovered() ? ImGuiCol_ButtonHovered : ImGuiCol_Text),
				Line.bOpen ? "v" : ">");
			ImGui::SameLine(0.0f, 0.0f);
		}
		else
		{
			ImGui::SetCursorScreenPos(ImVec2(start.x + indent + em, start.y));
		}
		if (row.bMissing || row.bRedirected)
		{
			const ui::AssetGlyph_D& glyph = row.bMissing ? ui::kWarningGlyph : ui::kRedirectedGlyph;
			ImGui::PushStyleColor(ImGuiCol_Text, glyph.Color);
			ui::TextUnformatted(glyph.Text);
			ImGui::PopStyleColor();
			ImGui::SameLine();
		}
		// The name first; what is known of the reference gives way to it.
		const float left = std::max(available - (ImGui::GetCursorScreenPos().x - start.x), em);
		const FString name = ui::CutText(row.Name, left, 1u).front();
		ui::TextUnformatted(name);
		ImGui::SameLine(0.0f, em);
		const float rest = available - (ImGui::GetCursorScreenPos().x - start.x);
		if (rest >= em * 3.0f)
		{
			DrawInfo(ui::CutText(DescribeEdge(row), rest, 1u).front());
		}
		else
		{
			ImGui::NewLine();
		}
	});
	ImGui::PopStyleVar();
	ImGui::PopID();
	ImGui::PopID();
}

void ReferenceViewerPanel_T::DrawLineMenu (const EditorContext_H& Context, const assets::ReferenceRow_D& Row)
{
	if (!Row.CodeFile.IsEmpty())
	{
		if (Row.Children.empty() && ImGui::MenuItem("Open the file"))
		{
			OpenCode(Row);
		}
		if (Row.Children.empty() && ImGui::MenuItem("Copy the file and the line"))
		{
			// An IDE's go-to-location form: path(line,column).
			ImGui::SetClipboardText(FString::Format("{}({},{})", Row.CodeFile, Row.Line, Row.Column).CStr());
		}
		return;
	}
	const bool bThere = Row.Entry.Asset.IsValid();
	if (ImGui::MenuItem("Open", nullptr, false, bThere))
	{
		Context.Panels.OpenAsset(Row.Entry);
	}
	if (ImGui::MenuItem("Show in the browser", nullptr, false, bThere))
	{
		Context.Panels.ShowInBrowser(Row.Entry);
	}
	if (ImGui::MenuItem("Its references", nullptr, false, bThere))
	{
		SetMiddle(Row.Entry.Asset);
	}
	if (ImGui::MenuItem("Copy its path"))
	{
		ImGui::SetClipboardText(Row.Path.CStr());
	}
}

void ReferenceViewerPanel_T::OpenCode (const assets::ReferenceRow_D& Row)
{
	const std::filesystem::path file = Row.CodeFile.ToPath();
	if (platform::IsUnattended())
	{
		return;
	}
	const platform::EShellOpen result =
		platform::IsShellRunnable(file) ? platform::ShowInFileManager(file) : platform::OpenWithShell(file);
	Problem = result == platform::EShellOpen::Done
		? FString()
		: FString::Format("Cannot open {}", unicode::ToDisplayText(Row.CodeFile));
}

#else

void ReferenceViewerPanel_T::Draw (const EditorContext_H& Context)
{
	(void)Context;
}

void ReferenceViewerPanel_T::Execute (EEditorCommand Command, const EditorContext_H& Context)
{
	(void)Command;
	(void)Context;
}

void ReferenceViewerPanel_T::ShutDown () {}
#endif
}
