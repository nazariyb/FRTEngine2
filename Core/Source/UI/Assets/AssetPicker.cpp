#include "UI/Assets/AssetPicker.h"

#include <algorithm>
#include <utility>

#include "Assets/AssetTypes.h"
#include "Assets/Browsing/AssetTile.h"
#include "Assets/Browsing/EditorAssetState.h"
#include "Assets/Browsing/NameOrder.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "UI/Assets/AssetTileWidget.h"
#include "UI/ImGuiString.h"
#include "Unicode/DisplayText.h"

#if !defined(FRT_HEADLESS)
#include "imgui_internal.h"
#endif


#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
namespace frt::ui
{
namespace
{
constexpr const char* kPopup = "##picker";
// In units of the font's size.
constexpr float kPickerWidth = 34.0f;
constexpr float kPickerHeight = 26.0f;
constexpr float kFolderWidth = 11.0f;

[[nodiscard]] FString MakeTitle (const assets::PickerRequest_D& Request)
{
	const FString what = assets::DescribePicked(Request);
	const char first = what.IsEmpty() ? ' ' : what[0u];
	const bool bVowel = FStringView("aeioAEIO").Contains(first);
	return FString::Format("Pick {} {}", bVowel ? "an" : "a", what);
}

// The recent assets are kept by the type of the field; those of a picker for any asset too.
[[nodiscard]] FStringView GetRecentKey (const assets::PickerRequest_D& Request) noexcept
{
	return Request.Target != reflect::InvalidTypeId ? assets::GetTypeName(Request.Target) : FStringView("Asset");
}

[[nodiscard]] FString GroupDigits (uint32 Count)
{
	const FString digits = FString::Format("{}", Count);
	FString text;
	for (uint32 i = 0u; i < digits.Len(); ++i)
	{
		if (i != 0u && (digits.Len() - i) % 3u == 0u)
		{
			text += ',';
		}
		text += digits[i];
	}
	return text;
}

// The project's folders by what is below its mount, as people say them; those of other mounts with the mount.
[[nodiscard]] FString ShortenFolder (FStringView MountPath)
{
	constexpr FStringView project = "/Project";
	const FStringView folder = assets::GetMountPathParent(MountPath);
	return unicode::ToDisplayText(
		folder.StartsWith("/Project/") ? folder.RightChop(project.Len() + 1u)
			: folder == project ? FStringView()
			: folder);
}
}


AssetPicker_T::AssetPicker_T ()
{
	Found.SetFixedColumns({ "$Name" });
}

AssetPicker_T::~AssetPicker_T () = default;

void AssetPicker_T::Open (AssetPickerSetup_D NewSetup)
{
	Setup = std::move(NewSetup);
	Title = Setup.Title.IsEmpty() ? MakeTitle(Setup.Request) : Setup.Title;
	RowColumns = Setup.Request.bRow ? assets::FindRowColumns(Setup.Request.Target) : std::vector<FString> {};
	Search.SetText({});
	TakeKeyboard();
	Found.SetQuery({});
	Found.SetFilter(assets::MakePickerFilter(Setup.Request));
	// Rows stay below their table: in the order of the paths.
	Found.SetSort(Setup.Request.bRow ? "" : "$Name", false);
	Folded.clear();
	Lines.clear();
	Marked = 0u;
	MarkedAsset = {};
	bOpen = true;
	bOpening = true;
	bCovered = false;
	bLinesDirty = true;
}

void AssetPicker_T::Close ()
{
	bOpen = false;
	bOpening = false;
	Lines = {};
	Folders = {};
	Found.DropRows();
}

uint32 AssetPicker_T::GetLineCount () const noexcept
{
	return static_cast<uint32>(Lines.size()) + (Setup.Request.bRow ? 0u : Found.GetRowCount());
}

bool AssetPicker_T::IsTitle (uint32 Line) const noexcept
{
	return Line < Lines.size() && !Lines[Line].Header.IsEmpty();
}

assets::SRecordId AssetPicker_T::GetRecord (uint32 Line) const noexcept
{
	if (Line >= Lines.size())
	{
		return Setup.Request.bRow ? assets::SRecordId {} : Found.GetRecord(Line - static_cast<uint32>(Lines.size()));
	}
	return IsTitle(Line) ? assets::SRecordId {} : Lines[Line].Record;
}

assets::SAssetId AssetPicker_T::GetMarked () const
{
	assets::SAssetData data;
	return Found.GetView().GetRecord(GetRecord(Marked), data) ? data.Id : assets::SAssetId {};
}

void AssetPicker_T::MoveMark (int32 Steps)
{
	const int64 count = GetLineCount();
	const int32 direction = Steps < 0 ? -1 : 1;
	int64 at = Marked;
	for (int32 left = std::abs(Steps); left > 0;)
	{
		do
		{
			at += direction;
		}
		while (at >= 0 && at < count && IsTitle(static_cast<uint32>(at)));
		if (at < 0 || at >= count)
		{
			break;
		}
		Marked = static_cast<uint32>(at);
		--left;
	}
	MarkedAsset = GetMarked();
	bScroll = true;
}

// The lines are other ones: the mark stays on its asset, or goes to the first line.
void AssetPicker_T::MarkAgain ()
{
	if (MarkedAsset.IsValid())
	{
		if (Marked < GetLineCount() && GetMarked() == MarkedAsset)
		{
			return;
		}
		const uint32 there = std::min(GetLineCount(), static_cast<uint32>(Lines.size()) + Found.GetFetchedCount());
		const uint32 marked = Marked;
		for (uint32 line = 0u; line < there; ++line)
		{
			Marked = line;
			if (GetMarked() == MarkedAsset)
			{
				bScroll = true;
				return;
			}
		}
		Marked = marked;
	}
	Marked = 0u;
	while (Marked + 1u < GetLineCount() && IsTitle(Marked))
	{
		++Marked;
	}
	MarkedAsset = GetMarked();
	bScroll = true;
}

void AssetPicker_T::MakeRowLines ()
{
	const assets::CRegistryView& view = Found.GetView();
	Found.FetchAll();


	struct Table_D
	{
		assets::SRecordId Record;
		std::vector<std::pair<FString, assets::SRecordId>> Rows;
	};


	std::vector<Table_D> tables;   // the rows of one stand together already
	for (uint32 i = 0u; i < Found.GetFetchedCount(); ++i)
	{
		const assets::SRecordId row = Found.GetRecord(i);
		const assets::SRecordId table = view.GetOwner(row);
		assets::SAssetData data;
		if (!view.GetRecord(row, data))
		{
			continue;
		}
		if (tables.empty() || tables.back().Record != table)
		{
			tables.push_back({ table, {} });
		}
		tables.back().Rows.emplace_back(assets::MakeDisplayKey(data.Name), row);
	}
	for (Table_D& table : tables)
	{
		assets::SAssetData data;
		(void)view.GetRecord(table.Record, data);
		Lines.push_back(
			{ unicode::ToDisplayText(data.MountPath), table.Record, static_cast<uint32>(table.Rows.size()) });
		if (std::ranges::find(Folded, data.Id) != Folded.end())
		{
			continue;
		}
		std::ranges::stable_sort(table.Rows, {}, [] (const auto& Row) -> const FString& { return Row.first; });
		for (const auto& [key, row] : table.Rows)
		{
			Lines.push_back({ {}, row, 0u });
		}
	}
}

void AssetPicker_T::MakeLines (const AssetPickerHost_H& Host)
{
	Lines.clear();
	const assets::CRegistryView& view = Found.GetView();
	// Not the one in the field, which may be wrong: the list keeps the rows of the last one that was right.
	const std::optional<assets::SAssetQuery> typed = assets::SAssetQuery::Parse(Found.GetShownQuery());
	const auto addSection = [&] (const char* Header, std::span<const assets::SAssetId> Assets)
	{
		const std::vector<assets::SRecordId> records =
			assets::FindPickable(view, Setup.Request, Assets, typed.value_or(assets::SAssetQuery()), FoundStatus);
		if (records.empty())
		{
			return;
		}
		Lines.push_back({ Header, {}, 0u });
		for (const assets::SRecordId record : records)
		{
			Lines.push_back({ {}, record, 0u });
		}
	};
	addSection("May be meant", Setup.Candidates);
	CandidateLines = static_cast<uint32>(Lines.size());
	if (Setup.Request.bRow)
	{
		MakeRowLines();
		return;
	}
	if (Host.State != nullptr)
	{
		const std::vector<assets::SAssetId>* const recent =
			assets::FindRecentAssets(*Host.State, GetRecentKey(Setup.Request));
		if (recent != nullptr)
		{
			addSection("Recent", *recent);
		}
	}
	if (Found.GetRowCount() != 0u)
	{
		Lines.push_back({ FString::Format("All {}", GroupDigits(Found.GetRowCount())), {}, 0u });
	}
}

void AssetPicker_T::Refresh (const AssetPickerHost_H& Host)
{
	Found.SetScope(assets::MakePickerQuery(Setup.Request));
	Found.SetQuery(Search.GetText());
	const uint32 above = static_cast<uint32>(Lines.size());
	Found.RequireRows(Marked >= above ? Marked - above + PageLines : 0u);
	const uint64 shown = Found.GetShownRevision();
	const uint32 matched = Found.GetMatched();
	std::shared_ptr<const assets::VcsSnapshot_D> status =
		Host.VcsStatus != nullptr ? Host.VcsStatus->GetSnapshot() : nullptr;
	Found.SetVcsStatus(status);
	// A run that only fetched more rows changes no line above them.
	if (Found.Update(*Host.View, nullptr, ImGui::GetTime()))
	{
		bLinesDirty =
			bLinesDirty || shown != Found.GetShownRevision() || matched != Found.GetMatched() || FoundStatus != status;
		FoundStatus = std::move(status);
	}
	if (bLinesDirty)
	{
		bLinesDirty = false;
		MakeLines(Host);
		MarkAgain();
	}
}

void AssetPicker_T::DrawFolders (const assets::CRegistryView& View)
{
	const FString& folder = Setup.Request.Folder;
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted("in:");
	ImGui::SameLine();
	ImGui::SetNextItemWidth(-1.0f);
	const FString shown = folder.IsEmpty() ? FString("any folder") : unicode::ToDisplayText(folder);
	if (!ImGui::BeginCombo("##folder", shown.CStr()))
	{
		Folders.clear();
		return;
	}
	if (Folders.empty())
	{
		std::vector<std::pair<FString, FString>> keyed;
		View.ForEachFolder([&] (uint32 Row)
		{
			assets::SFolderData data;
			if (View.GetFolder(Row, data))
			{
				keyed.emplace_back(assets::MakeDisplayKey(data.MountPath), data.MountPath);
			}
		});
		std::ranges::sort(keyed);
		Folders.emplace_back();   // any
		for (std::pair<FString, FString>& found : keyed)
		{
			Folders.push_back(std::move(found.second));
		}
	}
	std::optional<FString> chosen;
	ImGuiListClipper clipper;
	clipper.Begin(static_cast<int>(Folders.size()));
	while (clipper.Step())
	{
		for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
		{
			const FString& path = Folders[static_cast<size_t>(i)];
			ImGui::PushID(i);
			if (ImGui::Selectable(path.IsEmpty() ? "any folder" : unicode::ToDisplayText(path).CStr(), path == folder))
			{
				chosen = path;
			}
			ImGui::PopID();
		}
	}
	ImGui::EndCombo();
	if (chosen)
	{
		Setup.Request.Folder = std::move(*chosen);
		MarkedAsset = {};
		bLinesDirty = true;
		TakeKeyboard();
	}
}

void AssetPicker_T::DrawAsset (const AssetPickerHost_H& Host, const assets::SAssetData& Data)
{
	const assets::CRegistryView& view = Found.GetView();
	const float em = ImGui::GetFontSize();
	const float start = ImGui::GetCursorPosX();
	const float width = ImGui::GetContentRegionAvail().x;
	assets::AssetTile_D tile;
	tile.Type = assets::DescribeAssetType(view, Data.Record);
	DrawAssetPicture(tile, Host.FindPicture ? Host.FindPicture(Data.Id) : ImTextureID_Invalid, em);
	ImGui::SameLine();
	const float folder = start + width * 0.55f;
	DrawTextCut(unicode::ToDisplayText(Data.Name), folder - ImGui::GetCursorPosX() - em * 0.5f);
	ImGui::SameLine(folder);
	FString where = ShortenFolder(
		view.GetOwner(Data.Record) == Data.Record
			? FStringView(Data.MountPath)
			: FStringView(Data.MountPath).Left(Data.MountPath.Len() - Data.Name.Len() - 1u));
	if (Data.Type != Setup.Request.Target)
	{
		where = where.IsEmpty() ? tile.Type : FString::Format("{}   {}", tile.Type, where);
	}
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
	DrawTextCut(where, start + width - folder);
	ImGui::PopStyleColor();
}

void AssetPicker_T::DrawRow (const assets::SAssetData& Data, bool bApart)
{
	const float start = ImGui::GetCursorPosX() + ImGui::GetFontSize();
	const float width = ImGui::GetContentRegionAvail().x - ImGui::GetFontSize();
	const float column = width / static_cast<float>(RowColumns.size() + 2u);   // the name takes two
	ImGui::SetCursorPosX(start);
	DrawTextCut(unicode::ToDisplayText(Data.Name), column * 1.9f);
	if (bApart)
	{
		assets::SAssetData table;
		(void)Found.GetView().GetRecord(Found.GetView().GetOwner(Data.Record), table);
		ImGui::SameLine(start + column * 2.0f);
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		DrawTextCut(unicode::ToDisplayText(table.MountPath), width - column * 2.0f);
		ImGui::PopStyleColor();
		return;
	}
	for (size_t i = 0u; i < RowColumns.size(); ++i)
	{
		ImGui::SameLine(start + column * static_cast<float>(i + 2u));
		DrawTextCut(assets::FormatColumnValues(Found.GetView(), Data.Record, RowColumns[i]), column * 0.9f);
	}
}

uint32 AssetPicker_T::DrawLines (const AssetPickerHost_H& Host)
{
	const uint32 count = GetLineCount();
	uint32 clicked = count;
	const float row = ImGui::GetTextLineHeightWithSpacing();
	const float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
	if (!ImGui::BeginChild("##found", ImVec2(0.0f, -footer), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoNav))
	{
		ImGui::EndChild();
		return clicked;
	}
	const float height = ImGui::GetWindowHeight() - 2.0f * ImGui::GetStyle().WindowPadding.y;
	PageLines = std::max(static_cast<uint32>(height / row), 2u) - 1u;
	if (count == 0u)
	{
		ImGui::TextDisabled(
			"%s",
			Host.bScanning ? "..."
				: Search.GetText().IsEmpty() && Setup.Request.Folder.IsEmpty()
					? FString::Format("No {} in this project.", assets::DescribePicked(Setup.Request)).CStr()
				: "Nothing matches.");
	}
	if (bScroll)
	{
		bScroll = false;
		const float top = row * static_cast<float>(Marked);
		// With the title above it.
		const float wanted = Marked != 0u && IsTitle(Marked - 1u) ? top - row : top;
		if (wanted < ImGui::GetScrollY())
		{
			ImGui::SetScrollY(wanted);
		}
		else if (top + row > ImGui::GetScrollY() + height)
		{
			ImGui::SetScrollY(top + row - height);
		}
	}
	const uint32 above = static_cast<uint32>(Lines.size());
	ImGuiListClipper clipper;
	clipper.Begin(static_cast<int>(count), row);
	while (clipper.Step())
	{
		if (!Setup.Request.bRow && static_cast<uint32>(clipper.DisplayEnd) > above)
		{
			Found.RequireRows(static_cast<uint32>(clipper.DisplayEnd) - above);
		}
		for (uint32 line = static_cast<uint32>(clipper.DisplayStart); line < static_cast<uint32>(clipper.DisplayEnd);
			++line)
		{
			ImGui::PushID(static_cast<int>(line));
			if (IsTitle(line) && !Lines[line].Record.IsValid())
			{
				ImGui::TextDisabled("%s", Lines[line].Header.CStr());
				ImGui::PopID();
				continue;
			}
			const ImVec2 start = ImGui::GetCursorPos();
			const bool bPressed = ImGui::Selectable(
				"##line", line == Marked && !IsTitle(line),
				ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_NoAutoClosePopups,
				ImVec2(0.0f, ImGui::GetTextLineHeight()));
			ImGui::SetCursorPos(start);
			assets::SAssetData data;
			if (IsTitle(line))
			{
				(void)Found.GetView().GetRecord(Lines[line].Record, data);
				const auto folded = std::ranges::find(Folded, data.Id);
				const bool bFolded = folded != Folded.end();
				ImGui::Text("%s %s", bFolded ? ">" : "v", Lines[line].Header.CStr());
				ImGui::SameLine();
				ImGui::TextDisabled("%u", Lines[line].Count);
				if (bPressed)
				{
					if (bFolded)
					{
						Folded.erase(folded);
					}
					else
					{
						Folded.push_back(data.Id);
					}
					bLinesDirty = true;
					TakeKeyboard();
				}
			}
			else if (!Found.GetView().GetRecord(GetRecord(line), data))
			{
				ImGui::TextDisabled("...");
			}
			else
			{
				clicked = bPressed ? line : clicked;
				Setup.Request.bRow ? DrawRow(data, line < CandidateLines) : DrawAsset(Host, data);
			}
			ImGui::PopID();
		}
	}
	ImGui::EndChild();
	return clicked;
}

std::optional<PickedAsset_D> AssetPicker_T::DrawFooter ()
{
	std::optional<PickedAsset_D> picked;
	if (Setup.bOfferNone)
	{
		ImGui::BeginDisabled(Setup.Request.bRequired);
		if (ImGui::Button("None"))
		{
			picked = PickedAsset_D {};
		}
		ImGui::EndDisabled();
		if (Setup.Request.bRequired && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		{
			ImGui::SetTooltip("This field needs a value");
		}
		ImGui::SameLine();
	}
	ImGui::AlignTextToFramePadding();
	ImGui::TextDisabled(
		"Enter %s, %sEsc closes", Setup.bOpens ? "opens" : "picks",
		Setup.bOfferShow && !Setup.Request.bRow ? "Ctrl+Enter shows in browser, " : "");
	return picked;
}

std::optional<PickedAsset_D> AssetPicker_T::DrawContent (const AssetPickerHost_H& Host)
{
	TextUnformatted(Title);
	QueryBarHost_H bar;
	bar.Hint = "search";
	bar.Error = Found.GetError();
	bar.bEscapeClears = false;
	bar.bTakesMoves = true;
	const float width = ImGui::GetContentRegionAvail().x;
	const QueryBarInput_D input =
		Search.DrawField(bar, Setup.Request.bRow ? width : width - kFolderWidth * ImGui::GetFontSize());
	if (!Setup.Request.bRow)
	{
		ImGui::SameLine();
		DrawFolders(*Host.View);
	}
	const bool bTakenOut = Search.DrawChips(bar);
	if (input.bChanged || bTakenOut)
	{
		MarkedAsset = {};   // the first line is marked again
		bLinesDirty = true;
	}
	Refresh(Host);
	const int32 steps = input.Lines + input.Pages * static_cast<int32>(PageLines);
	if (steps != 0)
	{
		MoveMark(steps);
	}
	const uint32 clicked = DrawLines(Host);
	std::optional<PickedAsset_D> picked = DrawFooter();
	const uint32 chosen = clicked < GetLineCount() ? clicked : input.bEnter ? Marked : GetLineCount();
	assets::SAssetData data;
	if (!picked && Found.GetView().GetRecord(GetRecord(chosen), data))
	{
		picked = PickedAsset_D { data.Id, Setup.bOfferShow && ImGui::GetIO().KeyCtrl };
	}
	else if (!picked && input.bEnter)
	{
		TakeKeyboard();   // Enter found nothing: the field is still what the user is in
	}
	return picked;
}

void AssetPicker_T::TakeKeyboard () noexcept
{
	Search.Focus();
	FramesWithoutKeyboard = 0u;
}

void AssetPicker_T::KeepKeyboard ()
{
	if (Search.IsFieldActive() || ImGui::IsAnyItemActive() || bCovered)
	{
		FramesWithoutKeyboard = 0u;
		return;
	}
	// A field that was told to take it has it one frame later. Told twice it would select its text again.
	if (++FramesWithoutKeyboard > 1u)
	{
		TakeKeyboard();
	}
}

std::optional<PickedAsset_D> AssetPicker_T::Draw (const AssetPickerHost_H& Host)
{
	if (!bOpen)
	{
		return std::nullopt;
	}
	if (Host.View == nullptr)
	{
		Close();
		return std::nullopt;
	}
	if (bOpening)
	{
		ImGui::OpenPopup(kPopup);
	}
	const float em = ImGui::GetFontSize();
	const ImVec2 room = ImGui::GetMainViewport()->WorkSize;
	if (Setup.bCentered)
	{
		ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetWorkCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	}
	ImGui::SetNextWindowSize(ImVec2(
		std::min(kPickerWidth * em, room.x * kMaxDialogShare), std::min(kPickerHeight * em, room.y * kMaxDialogShare)));
	// Solid: it may stand over the text of a dialog. So are the menu and the tips over it.
	ImVec4 ground = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
	ground.w = 1.0f;
	ImGui::PushStyleColor(ImGuiCol_PopupBg, ground);
	const bool bDrawn = ImGui::BeginPopup(kPopup, ImGuiWindowFlags_NoSavedSettings);
	if (!bDrawn)
	{
		ImGui::PopStyleColor();
		if (!bOpening)
		{
			Close();   // by a click beside it
		}
		bOpening = false;
		return std::nullopt;
	}
	bOpening = false;
	std::optional<PickedAsset_D> picked = DrawContent(Host);
	const bool bEscape = !bCovered && ImGui::IsKeyPressed(ImGuiKey_Escape, false);
	const ImGuiContext& context = *ImGui::GetCurrentContext();
	bCovered = context.OpenPopupStack.Size > context.BeginPopupStack.Size;
	KeepKeyboard();
	if (picked || bEscape)
	{
		Close();
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
	ImGui::PopStyleColor();
	if (picked && picked->Asset.IsValid() && Host.State != nullptr && !Setup.Request.bRow)
	{
		assets::NoteRecentAsset(*Host.State, GetRecentKey(Setup.Request), picked->Asset);
	}
	return picked;
}
}
#endif
