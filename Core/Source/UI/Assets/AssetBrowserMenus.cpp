#include "UI/Assets/AssetBrowser.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <algorithm>
#include <initializer_list>
#include <utility>

#include "imgui.h"

#include "Assets/AssetTypes.h"
#include "Assets/Browsing/EditorAssetState.h"
#include "Assets/Registry/DataView.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "UI/Assets/AssetStyle.h"
#include "UI/ImGuiString.h"
#include "Unicode/DisplayText.h"


namespace frt::ui
{
namespace
{
constexpr const char* kCreateMenu = "##create";
constexpr const char* kSavedMenu = "##saved";
constexpr double kNoticeSeconds = 8.0;   // as long as the line about a command that went well
constexpr uint32 kTypeLines = 12u;
constexpr const char* kSelectShown = "Select shown only";


// The label of a small button for a window that is narrow, with the word for it in its tooltip.
struct ButtonLabel_D
{
	const char* Wide;
	const char* Narrow;
	const char* Tooltip;
};


constexpr ButtonLabel_D kCreateButton { "+ Create", "+", "Create a file or a folder here" };
constexpr ButtonLabel_D kImportButton { "Import...", "\xE2\xAC\x87", "Import files into this folder" };   // U+2B07 down arrow
constexpr ButtonLabel_D kSavedButton { "Saved", "\xE2\x98\x85", "Saved searches" };                       // U+2605 star

[[nodiscard]] float GetButtonWidth (const char* Label)
{
	return ImGui::CalcTextSize(Label).x + 2.0f * ImGui::GetStyle().FramePadding.x;
}

// The next button stands behind the last item, or on a line of its own where the window is too narrow.
void SameLineFor (const char* Label)
{
	const float end = ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + GetButtonWidth(Label);
	if (end <= ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x)
	{
		ImGui::SameLine();
	}
}

// What Refusal keeps from being pressed says so in its tooltip.
void DrawRefusal (FStringView Refusal)
{
	if (!Refusal.IsEmpty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
	{
		ImGui::SetTooltip("%s", FString(Refusal).CStr());
	}
}

bool DrawButton (const ButtonLabel_D& Label, bool bIcon, FStringView Refusal)
{
	ImGui::BeginDisabled(!Refusal.IsEmpty());
	const bool bPressed = ImGui::Button(bIcon ? Label.Narrow : Label.Wide);
	ImGui::EndDisabled();
	if (Refusal.IsEmpty())
	{
		ImGui::SetItemTooltip("%s", Label.Tooltip);
	}
	DrawRefusal(Refusal);
	return bPressed;
}

// Its tooltip is "Back (Alt+Left)", or "Back" where no key is bound.
bool DrawArrow (const AssetBrowserHost_H& Host, const char* Id, ImGuiDir Direction, bool bEnabled, const char* Tooltip)
{
	ImGui::BeginDisabled(!bEnabled);
	const bool bPressed = ImGui::ArrowButton(Id, Direction);
	ImGui::EndDisabled();
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
	{
		const FString keys = Host.DescribeArrowKeys ? Host.DescribeArrowKeys(Direction) : FString();
		ImGui::SetTooltip("%s", (keys.IsEmpty() ? FString(Tooltip) : FString::Format("{} ({})", Tooltip, keys)).CStr());
	}
	return bPressed;
}

[[nodiscard]] FString DescribeNumber (uint64 Number)
{
	FString digits = FString::Format("{}", Number);
	FString text;
	for (uint32 i = 0u; i < digits.Len(); ++i)
	{
		text.Append(i != 0u && (digits.Len() - i) % 3u == 0u ? "," : "").Append(digits.View().Mid(i, 1u));
	}
	return text;
}

[[nodiscard]] FString CountOf (uint32 Number, const char* One, const char* Many)
{
	return FString::Format("{} {}", DescribeNumber(Number), Number == 1u ? One : Many);
}

[[nodiscard]] FString DescribeScan (const AssetBrowserHost_H& Host)
{
	return Host.FileCount != 0u
		? FString::Format("Scanning: {} of {} files", DescribeNumber(Host.ScannedCount), DescribeNumber(Host.FileCount))
		: FString::Format("Scanning: {} files", DescribeNumber(Host.ScannedCount));
}
}


FStringLiteral AssetBrowser_T::GetActionLabel (assets::BrowserAction_E Action) noexcept
{
	using enum assets::BrowserAction_E;
	switch (Action)
	{
		case Open: return "Open";
		case Create: return "Create";
		case Import: return "Import...";
		case NewFolder: return "New folder";
		case Rename: return "Rename";
		case Duplicate: return "Duplicate";
		case Delete: return "Delete...";
		case EditSource: return "Edit source";
		case OpenFolderRules: return "Open folder rules";
		case ShowInExplorer: return "Show in Explorer";
		case ExpandAll: return "Expand all below";
		case CopyReference: return "Copy reference";
		case CopyCppReference: return "Copy C++ reference (with GUID)";
		case CopyCppPath: return "Copy C++ reference (path only)";
		case FindReferences: return "Find references";
		case ShowInReferenceViewer: return "Show in reference viewer";
		case ReplaceReferences: return "Replace references...";
		case RefreshReferences: return "Refresh references";
		case Rebuild: return "Rebuild";
		case RetryBuild: return "Retry build";
		case RebuildEveryTime: return "Rebuild every time";
		case ExplainSettings: return "Explain settings";
		case ExtractMaterials: return "Extract materials...";
		case EditInSpreadsheet: return "Edit in spreadsheet";
		case ConfirmRename: return "Confirm rename...";
		case Count: break;
	}
	return "";
}


// ---------------- The menus ----------------

bool AssetBrowser_T::DrawAction (
	assets::BrowserAction_E Action,
	const assets::BrowserTargets_D& For,
	const AssetBrowserHost_H& Host)
{
	const assets::BrowserVerdict_D verdict = assets::JudgeBrowserAction(Host.Facts, For, Action);
	if (!verdict.bShown)
	{
		return false;
	}
	const bool bFolderCopy =
		Action == assets::BrowserAction_E::Duplicate && For.FileCount == 0u && For.FolderCount == 1u;
	const FString keys = Host.DescribeKeys ? Host.DescribeKeys(Action) : FString();
	const bool bChosen = ImGui::MenuItem(
		bFolderCopy ? "Duplicate folder" : GetActionLabel(Action).GetData(), keys.IsEmpty() ? nullptr : keys.CStr(),
		false, verdict.Refusal.IsEmpty());
	DrawRefusal(verdict.Refusal);
	if (bChosen)
	{
		DoFor(Action, For, Host);
	}
	return bChosen;
}

void AssetBrowser_T::DrawAssetMenu (const AssetBrowserHost_H& Host)
{
	using enum assets::BrowserAction_E;
	// A command that ends, an undo or another panel may select something else while it is open.
	if (ImGui::IsWindowAppearing())
	{
		const assets::SelectionEntry_D* const focused = Host.Selection.GetFocused();
		MenuEntries = Pane.GetShownSelection(Host.Selection);
		MenuFocused = focused != nullptr ? *focused : assets::SelectionEntry_D {};
	}
	const assets::BrowserTargets_D targets = GetTargetsOf(MenuEntries, &MenuFocused, Host);
	if (targets.Entries.empty())
	{
		ImGui::CloseCurrentPopup();
		return;
	}
	if (targets.FolderCount == 1u && targets.Entries.size() == 1u)
	{
		DrawFolderMenu(targets.FocusedPath, Host);
		return;
	}
	if (targets.Entries.size() > 1u)
	{
		ImGui::TextDisabled("%s", CountOf(static_cast<uint32>(targets.Entries.size()), "asset", "selected").CStr());
		ImGui::Separator();
	}
	bool bFirst = true;
	const auto drawGroup = [&] (std::initializer_list<assets::BrowserAction_E> Actions)
	{
		if (std::ranges::none_of(Actions, [&] (assets::BrowserAction_E Action)
			{
				return assets::JudgeBrowserAction(Host.Facts, targets, Action).bShown;
			}))
		{
			return;
		}
		if (!std::exchange(bFirst, false))
		{
			ImGui::Separator();
		}
		for (const assets::BrowserAction_E action : Actions)
		{
			(void)DrawAction(action, targets, Host);
		}
	};
	drawGroup({ Open });
	drawGroup({ Rename, Duplicate, Delete });
	drawGroup({ EditSource, ShowInExplorer });
	drawGroup({ CopyReference, CopyCppReference, CopyCppPath });
	drawGroup({ FindReferences, ShowInReferenceViewer });
	drawGroup({ ReplaceReferences, RefreshReferences });
	drawGroup({ Rebuild, RetryBuild, RebuildEveryTime });
	drawGroup({ ExplainSettings });
	drawGroup({ ExtractMaterials, EditInSpreadsheet, ConfirmRename });
}

void AssetBrowser_T::DrawTypeMenu (const assets::CreateKind_D& Kind, FStringView Folder, const AssetBrowserHost_H& Host)
{
	if (!ImGui::BeginMenu(Kind.Label.GetData()))
	{
		return;
	}
	const std::vector<FString> types = assets::FindCreatableTypes(Kind.bPicksRow);
	if (types.empty())
	{
		ImGui::TextDisabled(
			"%s",
			Kind.bPicksRow
				? "The game declares no type for the rows of a table"
				: "The game declares no type of data asset");
	}
	else
	{
		if (ImGui::IsWindowAppearing())
		{
			TypeFilter.Clear();
			ImGui::SetKeyboardFocusHere();
		}
		ImGui::SetNextItemWidth(18.0f * ImGui::GetFontSize());
		const bool bEnter = InputTextWithHint(
			"##filter", Kind.bPicksRow ? "the type of its rows" : "its type", TypeFilter,
			ImGuiInputTextFlags_EnterReturnsTrue);
		const FString filter = FString(TypeFilter.View().TrimStartAndEnd()).FoldCase();
		std::vector<const FString*> matches;
		for (const FString& type : types)
		{
			if (filter.IsEmpty() || type.FoldCase().View().Contains(filter))
			{
				matches.push_back(&type);
			}
		}
		// Enter takes the first one, as in every field above a list, but not of a list that nobody has narrowed.
		const bool bTakesFirst = bEnter && !matches.empty() && (!filter.IsEmpty() || matches.size() == 1u);
		if (bEnter && !bTakesFirst)
		{
			ImGui::SetKeyboardFocusHere(-1);
		}
		const float height = static_cast<float>(std::min(static_cast<uint32>(types.size()), kTypeLines))
			* ImGui::GetTextLineHeightWithSpacing();
		if (ImGui::BeginChild("##types", ImVec2(18.0f * ImGui::GetFontSize(), height)))
		{
			for (const FString* const match : matches)
			{
				const FString& type = *match;
				if (ImGui::Selectable(type.CStr()) || (bTakesFirst && match == matches.front()))
				{
					if (Search.Folder != Folder || Search.bSeveralFolders)
					{
						GoTo(Folder, {}, Host);
					}
					OpenNew(&Kind, type, Host);
					ImGui::CloseCurrentPopup();
				}
			}
		}
		ImGui::EndChild();
	}
	ImGui::EndMenu();
}

void AssetBrowser_T::DrawCreateMenu (FStringView Folder, const AssetBrowserHost_H& Host)
{
	for (const assets::CreateKind_D& kind : assets::GetCreateKinds())
	{
		if (kind.bPicksDataAsset || kind.bPicksRow)
		{
			DrawTypeMenu(kind, Folder, Host);
		}
		else if (ImGui::MenuItem(kind.Label.GetData()))
		{
			if (Search.Folder != Folder || Search.bSeveralFolders)
			{
				GoTo(Folder, {}, Host);
			}
			OpenNew(&kind, {}, Host);
		}
	}
}

void AssetBrowser_T::DrawCreatePopup (const AssetBrowserHost_H& Host)
{
	if (!ImGui::BeginPopup(kCreateMenu))
	{
		return;
	}
	if (KeepMenuFolder(Host))
	{
		const FString folder = MenuFolder;
		DrawCreateMenu(folder, Host);
		ImGui::Separator();
		if (ImGui::MenuItem(GetActionLabel(assets::BrowserAction_E::NewFolder).GetData()))
		{
			DoFor(assets::BrowserAction_E::NewFolder, MakeFolderTargets(folder, Host), Host);
		}
	}
	ImGui::EndPopup();
}

bool AssetBrowser_T::KeepMenuFolder (const AssetBrowserHost_H& Host)
{
	if (ImGui::IsWindowAppearing())
	{
		MenuFolder = FString(GetHere());
	}
	if (MenuFolder.IsEmpty() || Host.View->FindFolder(MenuFolder))
	{
		return true;
	}
	ImGui::CloseCurrentPopup();
	return false;
}

void AssetBrowser_T::DrawPlaceMenu (const AssetBrowserHost_H& Host)
{
	if (KeepMenuFolder(Host))
	{
		DrawFolderMenu(FString(MenuFolder), Host);
	}
}

void AssetBrowser_T::DrawFolderMenu (FStringView Folder, const AssetBrowserHost_H& Host)
{
	using enum assets::BrowserAction_E;
	const FString folder(Folder);   // what is chosen may change what the view was of
	if (folder.IsEmpty())
	{
		ImGui::TextDisabled("%s", assets::RefuseBrowserFolder(Host.Facts, folder).CStr());
		return;
	}
	const FStringView leaf =
		assets::GetMountPathParent(folder).IsEmpty() ? folder.View() : assets::GetMountPathLeaf(folder);
	ImGui::TextDisabled("%s", unicode::ToDisplayText(leaf).CStr());
	ImGui::Separator();
	const assets::BrowserTargets_D targets = MakeFolderTargets(folder, Host);
	const assets::BrowserVerdict_D create = assets::JudgeBrowserAction(Host.Facts, targets, Create);
	if (ImGui::BeginMenu("Create", create.Refusal.IsEmpty()))
	{
		DrawCreateMenu(folder, Host);
		ImGui::EndMenu();
	}
	DrawRefusal(create.Refusal);
	(void)DrawAction(Import, targets, Host);
	(void)DrawAction(NewFolder, targets, Host);
	ImGui::Separator();
	(void)DrawAction(Rename, targets, Host);
	(void)DrawAction(Duplicate, targets, Host);
	(void)DrawAction(Delete, targets, Host);
	ImGui::Separator();
	(void)DrawAction(OpenFolderRules, targets, Host);
	(void)DrawAction(ShowInExplorer, targets, Host);
	ImGui::Separator();
	(void)DrawAction(ExpandAll, targets, Host);
}

void AssetBrowser_T::ApplySaved (const assets::SDataViewSettings& Saved, const AssetBrowserHost_H& Host)
{
	// The Data Browser's own filters, one for a column, are terms here.
	FString text = Saved.Query;
	for (const assets::SDataColumnFilter& filter : Saved.Filters)
	{
		if (const std::optional<FString> term = assets::CDataView::MakeFilterPredicate(filter.Column, filter.Text))
		{
			text = AddQueryTerm(text, *term);
		}
	}
	// Its order is a part of the search and not of the list, whose own comes back with the next one. A folder alone is listed
	// as every other folder, and an order that nothing here has would leave nothing to see.
	if (!Saved.SortColumn.IsEmpty() && !assets::MakeBrowserSearch(*Host.View, {}, text).IsPlain())
	{
		const FString ordered = AddQueryTerm(
			RemoveOrder(text),
			FString::Format(
				"order:{}{}", assets::CDataView::QuoteQueryValue(Saved.SortColumn), Saved.bDescending ? " desc" : ""));
		const std::optional<assets::SAssetQuery> query = assets::SAssetQuery::Parse(ordered);
		assets::SCompiledQuery compiled;
		if (query && Host.View->Compile(*query, compiled))
		{
			text = ordered;
		}
	}
	GoTo({}, text, Host);
}

void AssetBrowser_T::DrawSavedMenu (const AssetBrowserHost_H& Host)
{
	const FString query = GetQuery();
	for (const assets::SDataViewSettings& saved : Host.Saved)
	{
		ImGui::PushID(saved.Name.CStr());
		if (ImGui::MenuItem(saved.Name.CStr()))
		{
			ApplySaved(saved, Host);
		}
		ImGui::SetItemTooltip("%s", saved.Query.CStr());
		ImGui::PopID();
	}
	if (Host.Saved.empty())
	{
		ImGui::TextDisabled("Nothing is saved yet");
	}
	ImGui::Separator();
	if (ImGui::MenuItem("Copy query", nullptr, false, !query.IsEmpty()))
	{
		ImGui::SetClipboardText(query.CStr());
	}
	if (!Host.Save || !ImGui::BeginMenu("Save this search", !query.IsEmpty()))
	{
		return;
	}
	if (ImGui::IsWindowAppearing())
	{
		SaveName.Clear();
		SaveRefusal.Clear();
		ImGui::SetKeyboardFocusHere();
	}
	ImGui::SetNextItemWidth(14.0f * ImGui::GetFontSize());
	const bool bEnter = InputTextWithHint("##name", "a name for it", SaveName, ImGuiInputTextFlags_EnterReturnsTrue);
	ImGui::SameLine();
	const FString name(SaveName.View().TrimStartAndEnd());
	ImGui::BeginDisabled(name.IsEmpty());
	const bool bSave = ImGui::Button("Save") || (bEnter && !name.IsEmpty());
	ImGui::EndDisabled();
	const bool bReplaces = std::ranges::find(Host.Saved, name, &assets::SDataViewSettings::Name) != Host.Saved.end();
	if (bReplaces)
	{
		ImGui::TextDisabled("It replaces the one of that name");
	}
	if (!SaveRefusal.IsEmpty())
	{
		ImGui::TextColored(kErrorColor, "%s", SaveRefusal.CStr());
	}
	if (bSave)
	{
		assets::SDataViewSettings search;
		search.Name = name;
		search.Query = query;
		if (GetOwnOrder() == nullptr)
		{
			search.SortColumn = Host.State.SortColumn;
			search.bDescending = Host.State.bSortDescending;
		}
		SaveRefusal = Host.Save(search);
		if (SaveRefusal.IsEmpty())
		{
			ImGui::CloseCurrentPopup();
		}
	}
	ImGui::EndMenu();
}


// ---------------- The rows above and below ----------------

void AssetBrowser_T::DrawWay (const AssetBrowserHost_H& Host, float Width)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	const float em = ImGui::GetFontSize();
	Crumbs.clear();
	if (const NameEdit_D* const edit = NameField.GetEdit(); edit != nullptr && edit->bInWay)
	{
		if (const std::optional<NameEdit_D> named = NameField.Draw(*Host.View, Width))
		{
			TakeName(*named, Host);
		}
		return;
	}
	if (WayText)
	{
		if (std::exchange(bFocusWay, false))
		{
			ImGui::SetKeyboardFocusHere();
		}
		ImGui::SetNextItemWidth(Width);
		ImGui::PushStyleColor(
			ImGuiCol_Text, WayRefusal.IsEmpty() ? ImGui::GetStyleColorVec4(ImGuiCol_Text) : kErrorColor);
		const bool bEnter = InputTextWithHint(
			"##way", "a folder or a file", *WayText,
			ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
		ImGui::PopStyleColor();
		const bool bLeft = ImGui::IsItemDeactivated();
		if (ImGui::IsItemEdited())
		{
			WayRefusal.Clear();
		}
		if (!WayRefusal.IsEmpty() && !bLeft)
		{
			DrawReasonBelow(WayRefusal);
		}
		if (bEnter)
		{
			FString path(WayText->View().TrimStartAndEnd());
			while (path.Len() > 1u && path.EndsWith("/"))
			{
				path = FString(path.View().Left(path.Len() - 1u));
			}
			if (!path.IsEmpty() && path[0] != '/')
			{
				path = FString::Format("/{}", path);
			}
			assets::SFolderData folder;
			assets::SAssetData asset;
			const std::optional<uint32> row = Host.View->FindFolder(path);
			const std::optional<assets::SRecordId> record = Host.View->FindByPath(path);
			if (path.IsEmpty() || path == "/")
			{
				GoTo({}, {}, Host);
			}
			else if (row && Host.View->GetFolder(*row, folder))
			{
				GoTo(folder.MountPath, {}, Host);
			}
			else if (record && Host.View->GetRecord(*record, asset))
			{
				// By its id: the case of the letters may be another one.
				WayText.reset();
				Show({ asset.Id, {} }, Host);
			}
			else
			{
				WayRefusal = "Nothing in the project is called so";
				bFocusWay = true;
			}
		}
		else if (bLeft)
		{
			WayText.reset();
		}
		return;
	}

	// The parts, from the mounts down. Where they have no room the first ones are behind "...".
	struct Part_D
	{
		FString Folder;
		FString Label;
		float Width = 0.0f;
	};


	std::vector<Part_D> parts;
	if (Search.bSeveralFolders)
	{
		parts.push_back({ {}, "All" });
	}
	else
	{
		for (FStringView folder = Search.Folder; !folder.IsEmpty(); folder = assets::GetMountPathParent(folder))
		{
			const FStringView parent = assets::GetMountPathParent(folder);
			parts.push_back({
				FString(folder), unicode::ToDisplayText(parent.IsEmpty() ? folder : assets::GetMountPathLeaf(folder))
			});
		}
		parts.push_back({ {}, "All" });
		std::ranges::reverse(parts);
	}
	const float between = ImGui::CalcTextSize(">").x + 2.0f * em * 0.2f;
	const float cutWidth = GetButtonWidth("...") + between;
	float needed = 0.0f;
	for (Part_D& part : parts)
	{
		part.Width = GetButtonWidth(part.Label.CStr()) + between;
		needed += part.Width;
	}
	size_t first = 0u;
	float room = Width - 2.0f * em;   // for a click beside them
	while (needed > room && first + 1u < parts.size())
	{
		room = Width - 2.0f * em - cutWidth;
		needed -= parts[first].Width;
		++first;
	}
	const float right = ImGui::GetCursorScreenPos().x + Width;
	std::optional<FString> chosen;
	const auto drawPart = [&] (const Part_D& Part)
	{
		ImGui::PushID(Part.Folder.CStr());
		if (ImGui::Button(
			Part.Label.CStr(), ImVec2(std::min(Part.Width - between, right - ImGui::GetCursorScreenPos().x), 0.0f)))
		{
			chosen = Part.Folder;
		}
		const ImVec2 min = ImGui::GetItemRectMin();
		const ImVec2 max = ImGui::GetItemRectMax();
		Crumbs.push_back({ Part.Folder, ImVec4(min.x, min.y, max.x, max.y) });
		if (CrumbTargets.Accept(MakeDrops(Host), Part.Folder))
		{
			chosen = Part.Folder;
		}
		ImGui::PopID();
	};
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(em * 0.2f, style.ItemSpacing.y));
	ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
	if (first != 0u)
	{
		if (ImGui::Button("..."))
		{
			ImGui::OpenPopup("##cut");
		}
		if (ImGui::BeginPopup("##cut"))
		{
			for (size_t i = 0u; i < first; ++i)
			{
				if (ImGui::MenuItem(parts[i].Label.CStr()))
				{
					chosen = parts[i].Folder;
				}
			}
			ImGui::EndPopup();
		}
		ImGui::SameLine();
		ImGui::TextDisabled(">");
		ImGui::SameLine();
	}
	for (size_t i = first; i < parts.size(); ++i)
	{
		if (i != first)
		{
			ImGui::SameLine();
			ImGui::TextDisabled(">");
			ImGui::SameLine();
		}
		drawPart(parts[i]);
	}
	if (Search.bSeveralFolders)
	{
		ImGui::SameLine();
		ImGui::TextDisabled("> several folders");
		ImGui::SetItemTooltip("The search names its folders itself");
	}
	ImGui::PopStyleColor();
	ImGui::PopStyleVar();
	ImGui::SameLine(0.0f, 0.0f);
	const float rest = right - ImGui::GetCursorScreenPos().x;
	if (rest > 1.0f)
	{
		if (ImGui::InvisibleButton("##edit", ImVec2(rest, ImGui::GetFrameHeight())))
		{
			WayText = Search.Folder;
			WayRefusal.Clear();
			bFocusWay = true;
		}
		if (ImGui::IsItemHovered())
		{
			ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
		}
	}
	if (chosen)
	{
		GoTo(*chosen, {}, Host);
	}
}

void AssetBrowser_T::DrawButtons (const AssetBrowserHost_H& Host, bool bIcons)
{
	const FString refusal = assets::RefuseBrowserFolder(Host.Facts, GetHere());
	if (DrawButton(kCreateButton, bIcons, refusal))
	{
		ImGui::OpenPopup(kCreateMenu);
	}
	DrawCreatePopup(Host);
	ImGui::SameLine();
	if (DrawButton(kImportButton, bIcons, refusal))
	{
		PickFiles(GetHere(), Host);
	}
	ImGui::SameLine();
	if (DrawButton(kSavedButton, bIcons, {}))
	{
		if (Host.ReadSaved)
		{
			Host.ReadSaved();
		}
		ImGui::OpenPopup(kSavedMenu);
	}
	if (ImGui::BeginPopup(kSavedMenu))
	{
		DrawSavedMenu(Host);
		ImGui::EndPopup();
	}
}

void AssetBrowser_T::DrawTop (const AssetBrowserHost_H& Host, bool bNarrow)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	const auto exists = [&] (const assets::NavigationPlace_D& Place)
	{
		return Place.Folder.IsEmpty() || Host.View->FindFolder(Place.Folder).has_value();
	};
	if (DrawArrow(Host, "##back", ImGuiDir_Left, History.CanGoBack(exists), "Back"))
	{
		GoBack(Host);
	}
	ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
	if (DrawArrow(Host, "##forward", ImGuiDir_Right, History.CanGoForward(exists), "Forward"))
	{
		GoForward(Host);
	}
	ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
	if (DrawArrow(Host, "##up", ImGuiDir_Up, !Search.Folder.IsEmpty(), "To the folder above"))
	{
		GoToParent(Host);
	}
	ImGui::SameLine();

	float buttons = 0.0f;
	for (const ButtonLabel_D& label : { kCreateButton, kImportButton, kSavedButton })
	{
		buttons += GetButtonWidth(bNarrow ? label.Narrow : label.Wide) + style.ItemSpacing.x;
	}
	const float line = ImGui::GetContentRegionAvail().x;
	// Beside each other where there is room, else the search below.
	const float way = bNarrow ? line : (line - buttons) * 0.55f;
	DrawWay(Host, way);
	QueryBarHost_H bar;
	bar.View = Host.View.get();
	bar.Hint = "search or query";
	bar.Error = Pane.GetError();
	// Its menu writes terms of the query, which has to know them.
	static const bool kbCanAsk = assets::SAssetQuery::Parse("vcs:modified").has_value();
	bar.bVersionControl = kbCanAsk && !Host.VersionControl.IsEmpty();
	if (!bNarrow)
	{
		ImGui::SameLine();
	}
	const QueryBarInput_D input = Bar.DrawField(bar, ImGui::GetContentRegionAvail().x - buttons);
	ImGui::SameLine();
	DrawButtons(Host, bNarrow);
	const bool bChips = Bar.DrawChips(bar);

	const bool bWasTyping = std::exchange(bTyping, Bar.IsFieldActive());
	if (input.bChanged || bChips)
	{
		TakeText(Host, bTyping && !input.bEnter);
	}
	else if (input.bEnter || input.bDown || (bWasTyping && !bTyping))
	{
		TakeText(Host, false);   // a folder that was typed is whole now
	}
	if (input.bEnter || input.bDown)
	{
		Pane.FocusFirst(true);
	}
}

void AssetBrowser_T::DrawEmpty (const AssetBrowserHost_H& Host)
{
	if (Host.bScanning)
	{
		TextUnformatted(DescribeScan(Host));
		return;
	}
	ImGui::PushTextWrapPos(0.0f);
	const FString refusal = assets::RefuseBrowserFolder(Host.Facts, GetHere());
	if (!Search.IsPlain())
	{
		const FString where = Search.bSeveralFolders || Search.Folder.IsEmpty()
			? FString("the project")
			: unicode::ToDisplayText(Search.Folder);
		const bool bWrong = !Bar.GetParseError().IsEmpty() || !Pane.GetError().IsEmpty();
		TextUnformatted(
			bWrong ? FString("The search cannot be read.") : FString::Format("Nothing in {} matches.", where));
		if (!bWrong && !Search.bSeveralFolders && !Search.Folder.IsEmpty())
		{
			SameLineFor("Search all folders");
			if (ImGui::SmallButton("Search all folders"))
			{
				GoTo({}, FString(Search.Text), Host);
			}
		}
		SameLineFor("Clear the search");
		if (ImGui::SmallButton("Clear the search"))
		{
			GoTo(FString(Search.Folder), {}, Host);
		}
	}
	else if (!refusal.IsEmpty())
	{
		TextUnformatted("This folder is empty.");
	}
	else
	{
		TextUnformatted("This folder is empty. Drop files here, or");
		SameLineFor("Create");
		if (ImGui::SmallButton("Create"))
		{
			ImGui::OpenPopup(kCreateMenu);
		}
		DrawCreatePopup(Host);
		ImGui::SameLine();
		TextUnformatted("or");
		SameLineFor("Import...");
		if (ImGui::SmallButton("Import..."))
		{
			PickFiles(GetHere(), Host);
		}
		ImGui::SameLine(0.0f, 0.0f);
		TextUnformatted(".");
	}
	ImGui::PopTextWrapPos();
}

void AssetBrowser_T::DrawStatus (const AssetBrowserHost_H& Host, bool bOnlyList)
{
	const float em = ImGui::GetFontSize();
	const ImGuiStyle& style = ImGui::GetStyle();
	ImGui::AlignTextToFramePadding();

	// ---- what is shown ----
	const std::vector<assets::SelectionEntry_D>& shown = Pane.GetShownSelection(Host.Selection);
	const uint32 selected = static_cast<uint32>(Host.Selection.GetEntries().size());
	const uint32 hidden = selected - static_cast<uint32>(shown.size());
	FString counts;
	if (!Pane.GetShownSearch().IsPlain())
	{
		counts = CountOf(Pane.GetAssetCount(), "asset matches", "assets match");
	}
	else if (Host.bScanning && Pane.GetCount() != 0u)
	{
		counts = DescribeScan(Host);
	}
	else
	{
		counts = Pane.GetFolderCount() != 0u ? CountOf(Pane.GetFolderCount(), "folder", "folders") : FString();
		if (Pane.GetAssetCount() != 0u || counts.IsEmpty())
		{
			counts.Append(counts.IsEmpty() ? "" : ", ").Append(CountOf(Pane.GetAssetCount(), "asset", "assets"));
		}
	}
	if (selected != 0u)
	{
		counts.Append(FString::Format(", {} selected", DescribeNumber(selected)));
	}
	if (hidden != 0u)
	{
		counts.Append(FString::Format(" ({} elsewhere, not touched)", DescribeNumber(hidden)));
	}
	if (Host.bFilesChanging && !Host.bScanning)
	{
		counts.Append(", files are changing on the disk...");
	}
	const bool bSelectShown = hidden != 0u && !shown.empty();

	// ---- what the commands do ----
	const double now = ImGui::GetTime();
	// Found without its button. To look costs a query, so once for each list.
	const bool bShown = Notice.ToShow && std::exchange(Notice.LookedAt, Pane.GetSerial()) != Pane.GetSerial()
		&& Pane.IsShown(*Notice.ToShow);
	const bool bPassed =
		Notice.Waits && assets::MakeBrowserTargets(Host.Facts, { &*Notice.Waits, 1u }).Touched.IsEmpty();
	if (bShown || bPassed || (!Notice.Text.IsEmpty() && !Notice.bRefused && now - Notice.Since > kNoticeSeconds))
	{
		Notice = {};
	}
	const bool bCommands = !Notice.Text.IsEmpty() || (Host.HasCommandLine && Host.HasCommandLine());

	// ---- the counts, which give their place to it where both have none, and at the right end the size of the tiles ----
	const float sliderWidth = 8.0f * em;
	const float sizeWidth = bOnlyList
		? 0.0f
		: GetButtonWidth("List") + sliderWidth + GetButtonWidth("Tiles") + 2.0f * style.ItemInnerSpacing.x;
	const float gap = 1.5f * em;
	const float least = 4.0f * em;
	const float countsWidth = ImGui::CalcTextSize(counts.CStr()).x + gap
		+ (bSelectShown ? GetButtonWidth(kSelectShown) + style.ItemSpacing.x : 0.0f);
	const auto getWidth = [&] { return ImGui::GetContentRegionAvail().x - sizeWidth - style.ItemSpacing.x; };
	if (!bCommands || getWidth() - countsWidth > 2.0f * least)
	{
		TextUnformatted(counts);
		if (bSelectShown)
		{
			ImGui::SameLine();
			if (ImGui::SmallButton(kSelectShown))
			{
				Host.Selection.Select(shown, static_cast<uint32>(shown.size()) - 1u);
			}
		}
		ImGui::SameLine(0.0f, gap);
	}
	const float width = getWidth();
	const float end = ImGui::GetCursorPosX() + width + style.ItemSpacing.x;

	// ---- between them the commands, else what has the focus ----
	if (width > least)
	{
		if (!Notice.Text.IsEmpty())
		{
			const char* const button = Notice.bRefused ? kClearText : Notice.ToShow ? "Show" : nullptr;
			const float room = width - (button != nullptr ? GetButtonWidth(button) + style.ItemSpacing.x : 0.0f);
			ImGui::PushStyleColor(
				ImGuiCol_Text, Notice.bRefused ? kErrorColor : ImGui::GetStyleColorVec4(ImGuiCol_Text));
			DrawTextCut(Notice.Text, std::max(room, em));
			ImGui::PopStyleColor();
			if (button != nullptr)
			{
				ImGui::SameLine();
				if (ImGui::SmallButton(button))
				{
					const std::optional<assets::SelectionEntry_D> entry = Notice.ToShow;
					Notice = {};
					if (entry)
					{
						if (entry->Asset.IsValid())
						{
							Show(*entry, Host);
						}
						else
						{
							GoTo(assets::GetMountPathParent(entry->Path), {}, Host);
							Host.Selection.Select({ *entry });
							Pane.ScrollTo(*entry, false);
						}
					}
				}
			}
		}
		else if (Host.HasCommandLine && Host.HasCommandLine())
		{
			Host.DrawCommandLine(width);
		}
		else if (const assets::SelectionEntry_D* const focused = Host.Selection.GetFocused();
			focused != nullptr && focused->Asset.IsValid())
		{
			const std::optional<assets::SRecordId> record = Host.View->Find(focused->Asset);
			assets::SAssetData asset;
			assets::SAssetData file;   // whose state it is: a part has none of its own
			if (record && Host.View->GetRecord(*record, asset)
				&& Host.View->GetRecord(Host.View->GetOwner(*record), file))
			{
				FString text(assets::GetMountPathLeaf(asset.MountPath));
				const std::optional<assets::VcsStatus_D> state = Host.Sources.VcsStatus != nullptr
					? Host.Sources.VcsStatus->FindAsset(file.MountPath)
					: std::nullopt;
				if (const FString told =
					state ? assets::DescribeVcs(Host.VersionControl, state->State, state->Owner) : FString();
					!told.IsEmpty() && !Host.VersionControl.IsEmpty())
				{
					text.Append("   ").Append(told);
				}
				DrawTextCut(unicode::ToDisplayText(text), width);
			}
		}
	}
	if (bOnlyList)
	{
		ImGui::NewLine();
		return;
	}
	ImGui::SameLine(std::max(end, ImGui::GetCursorPosX()));
	float& size = Host.State.TileSize;
	if (ImGui::Button("List"))
	{
		size = kMinTileSize - 1.0f;
	}
	ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
	ImGui::SetNextItemWidth(sliderWidth);
	(void)ImGui::SliderFloat(
		"##size", &size, kMinTileSize - 1.0f, kMaxTileSize, size < kMinTileSize ? "list" : "%.0f",
		ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput);
	ImGui::SetItemTooltip("The size of the tiles; at the left end a list");
	ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);
	if (ImGui::Button("Tiles"))
	{
		size = size < kMinTileSize ? kSmallTileSize : std::min(size * 1.5f, kMaxTileSize);
	}
}
}

#endif
