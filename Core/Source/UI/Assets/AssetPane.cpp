#include "UI/Assets/AssetPane.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <algorithm>
#include <utility>

#include "imgui.h"
#include "imgui_internal.h"   // the window's inner rectangle

#include "Assets/AssetTypes.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Reflect/TypeRegistry.h"
#include "UI/Assets/AssetStyle.h"
#include "UI/ImGuiString.h"
#include "Unicode/DisplayText.h"


namespace frt::ui
{
namespace
{
constexpr const char* kMenu = "##menu";
constexpr const char* kFolderMenu = "##folderMenu";
constexpr float kBusyAlpha = 0.45f;       // of a row that waits for a command, as of a tile
constexpr float kHoverStrength = 0.45f;   // of the colour behind a tile under the mouse

// How many tiles are made again in a frame for no other reason than their age.
constexpr uint32 kTilesPerFrame = 8u;
constexpr uint32 kMaxTiles = 4096u;

// How many frames an entry that shall be shown may take to come: its commit may not be drawn yet.
constexpr uint32 kScrollFrames = 120u;

constexpr FStringLiteral kNameColumn = "$Name";
constexpr FStringLiteral kVcsColumn = "$Vcs";
constexpr FStringLiteral kProblemsColumn = "$Problems";
constexpr FStringLiteral kSizeColumn = "$Size";

[[nodiscard]] std::span<const AssetGridColumn_D> GetListColumns ()
{
	static const AssetGridColumn_D kColumns[] = {
		{ kNameColumn, "Name", 16.0f },
		{ "$Type", "Type", 9.0f },
		{ "$Folder", "Folder", 13.0f },
		{ kSizeColumn, "Size on disk", 7.0f },
		{ kVcsColumn, "VCS", 3.5f, false },
		{ kProblemsColumn, "Problems", 5.5f },
	};
	return kColumns;
}

[[nodiscard]] FString DescribeSize (uint64 Bytes)
{
	constexpr const char* units[] = { "KB", "MB", "GB", "TB" };
	double value = static_cast<double>(Bytes) / 1024.0;
	uint32 unit = 0u;
	while (value >= 1024.0 && unit + 1u < std::size(units))
	{
		value /= 1024.0;
		++unit;
	}
	return Bytes < 1024u ? FString::Format("{} B", Bytes) : FString::Format("{:.1f} {}", value, units[unit]);
}

[[nodiscard]] bool Contains (const ImVec4& Rect, ImVec2 Point) noexcept
{
	return Point.x >= Rect.x && Point.x < Rect.z && Point.y >= Rect.y && Point.y < Rect.w;
}

[[nodiscard]] bool IsEmptyEntry (const assets::SelectionEntry_D& Entry) noexcept
{
	return !Entry.Asset.IsValid() && Entry.Path.IsEmpty();
}
}


AssetPane_T::AssetPane_T (assets::CDerivedDataCache* Ddc, jobs::CWorkerPool* Pool)
	: Data(Ddc, Pool)
{
	Data.SetFixedColumns({ kNameColumn });
}

size_t AssetPane_T::IdHasher_T::operator() (const assets::SAssetId& Id) const noexcept
{
	return assets::MakeAssetId64(Id).Value;
}


// ---------------- What is shown ----------------

void AssetPane_T::ListFolders (const AssetPaneHost_H& Host)
{
	const bool bPlain = Shown.IsPlain();
	if (bPlain ? ListedFolder == Shown.Folder && ListedTree == Host.Tree : !ListedFolder)
	{
		return;
	}
	Folders.clear();
	ListedTree = Host.Tree;
	ListedFolder = bPlain ? std::optional(Shown.Folder) : std::nullopt;
	++Serial;
	const uint32 folder = bPlain ? Host.Tree->Find(Shown.Folder) : assets::kNoFolder;
	if (!bPlain || (folder == assets::kNoFolder && !Shown.Folder.IsEmpty()))
	{
		return;
	}
	Host.Tree->ForEachChild(folder, [&] (uint32 Child)
	{
		const assets::FolderNode_D& node = Host.Tree->GetNodes()[Child];
		assets::AssetTile_D& tile = Folders.emplace_back();
		tile.Entry.Path = node.Path;
		tile.Path = node.Path;
		tile.Name = node.Name;
		tile.Folder = unicode::ToDisplayText(assets::GetMountPathParent(node.Path));
		tile.bFolder = true;
		tile.bRules = node.bRules;
		tile.AssetCount = node.AssetCount;
	});
}

void AssetPane_T::ListParts ()
{
	if (!bListParts && ListedRows == Data.GetFetchedCount())
	{
		return;
	}
	bListParts = false;
	ListedRows = Data.GetFetchedCount();
	Parts.clear();
	if (OpenAssets.empty())
	{
		return;
	}
	const assets::CRegistryView& view = Data.GetView();
	for (uint32 row = 0u; row < ListedRows; ++row)
	{
		assets::SAssetData asset;
		const assets::SRecordId record = Data.GetRecord(row);
		if (record.IsSubEntry() || !view.GetRecord(record, asset) || !OpenAssets.contains(asset.Id))
		{
			continue;
		}
		Parts_D& parts = Parts.emplace_back();
		parts.Row = row;
		view.ForEachSubEntry(record, [&parts] (assets::SRecordId Part) { parts.Records.push_back(Part); });
	}
}

void AssetPane_T::TakeSearch (const AssetPaneHost_H& Host)
{
	// One that names a type which the first scan has not found yet may be right with the next commit, and one with a type of a
	// game module once that is loaded: without an asset of it no commit tells.
	const uint32 types = reflect::CTypeRegistry::Get().GetGeneration();
	if (Asked == Host.Search && (!bUnread || (ReadRevision == Host.View.GetRevision() && ReadTypes == types)))
	{
		return;
	}
	const bool bElsewhere = !Asked || Shown.Folder != Host.Search.Folder;
	Asked = Host.Search;
	ReadRevision = Host.View.GetRevision();
	ReadTypes = types;
	SDiagnostic error;
	const std::optional<assets::SAssetQuery> query = assets::SAssetQuery::Parse(Host.Search.Text, &error);
	assets::SCompiledQuery compiled;
	bUnread = !query || !Host.View.Compile(*query, compiled, &error);
	ReadError = !bUnread ? FString()
		: error.Column > 0u ? FString::Format("column {}: {}", error.Column, error.Message)
		: error.Message;
	if (!bUnread || bElsewhere)
	{
		bNewList |= Shown != Host.Search;
		Shown = Host.Search;
		Data.SetScope(assets::MakeBrowserScope(Shown));
	}
	if (bUnread && bElsewhere)
	{
		Data.DropRows();   // what was listed is of another folder
		Tiles.clear();
		++Serial;
	}
	Data.SetQuery(Host.Search.Text);
}

void AssetPane_T::Update (const AssetPaneHost_H& Host)
{
	const NameEdit_D* const edit = Host.NameField.GetEdit();
	const bool bHere = edit != nullptr && edit->IsInList();
	const bool bWasNew = std::exchange(bNewName, bHere && edit->IsNew());
	Serial += bWasNew != bNewName ? 1u : 0u;
	if (bHere)
	{
		// A folder that gets another path meanwhile takes its tile along.
		if (NamedEntry && std::ranges::find(Folders, edit->Entry, &assets::AssetTile_D::Entry) == Folders.end())
		{
			const auto tile = std::ranges::find(Folders, *NamedEntry, &assets::AssetTile_D::Entry);
			if (tile != Folders.end() && edit->bFolder && !edit->IsNew())
			{
				tile->Entry = edit->Entry;
				tile->Path = edit->Path;
				++Serial;
			}
		}
		NamedEntry = edit->Entry;
		// Nothing moves away from under the name that is typed, once the folder where that is done is listed. One that moved
		// meanwhile is listed when the tree has it at its new place.
		const bool bUnknown = Host.Search.IsPlain() && !Host.Search.Folder.IsEmpty()
			&& Host.Tree->GetRevision() < Host.View.GetRevision()
			&& Host.Tree->Find(Host.Search.Folder) == assets::kNoFolder;
		if (Asked == Host.Search || bUnknown)
		{
			return;
		}
	}
	else if (const std::optional<assets::SelectionEntry_D> named = std::exchange(NamedEntry, std::nullopt);
		named && !IsEmptyEntry(*named) && !ToScroll && bPaneFocused && !ImGui::IsAnyMouseDown())
	{
		ScrollTo(*named, true);   // the keyboard was in the field, which is gone
	}
	TakeSearch(Host);
	ListFolders(Host);
	Data.SetSort(Host.SortColumn.IsEmpty() ? kNameColumn.View() : Host.SortColumn, Host.bSortDescending);
	Data.SetVcsStatus(Host.Sources.VcsStatus != nullptr ? Host.Sources.VcsStatus->GetSnapshot() : nullptr);
	bNoAssets = Shown.IsPlain() && Shown.Folder.IsEmpty();
	const bool bUrgent = UrgentFrames != 0u;
	UrgentFrames -= bUrgent ? 1u : 0u;
	if (bNoAssets)
	{
		Data.DropRows();
	}
	else if (bUrgent ? Data.Update(Host.View, Host.Mounts) : Data.Update(Host.View, Host.Mounts, Host.Seconds))
	{
		++Serial;
		Tiles.clear();
		bListParts = true;
	}
	ListParts();
	const uint32 assets = bNoAssets ? 0u : Data.GetRowCount();
	std::vector<assets::BrowserItems_T::Opened_D> opened;
	for (const Parts_D& parts : Parts)
	{
		if (parts.Row < assets)
		{
			opened.push_back({ parts.Row, static_cast<uint32>(parts.Records.size()) });
		}
	}
	const uint32 before = Items.GetCount();
	Items.Set(static_cast<uint32>(Folders.size()), assets, std::move(opened));
	AssetCount = assets;
	Serial += Items.GetCount() != before ? 1u : 0u;
}

assets::SRecordId AssetPane_T::GetRecord (const assets::BrowserItem_D& Item) const
{
	if (Item.Kind == assets::BrowserItem_D::Kind_E::Asset)
	{
		return Data.GetRecord(Item.Index);
	}
	const auto parts = std::ranges::lower_bound(Parts, Item.Index, {}, &Parts_D::Row);
	return parts != Parts.end() && parts->Row == Item.Index && Item.Part < parts->Records.size()
		? parts->Records[Item.Part]
		: assets::SRecordId {};
}

assets::SelectionEntry_D AssetPane_T::GetEntry (uint32 Place) const
{
	if (Place < GetExtra() || Place >= GetCount())
	{
		return {};
	}
	const assets::BrowserItem_D item = Items.Get(Place - GetExtra());
	if (item.Kind == assets::BrowserItem_D::Kind_E::Folder)
	{
		return Folders[item.Index].Entry;
	}
	assets::SAssetData asset;
	return Data.GetView().GetRecord(GetRecord(item), asset)
		? assets::SelectionEntry_D { asset.Id, {} }
		: assets::SelectionEntry_D {};
}

std::optional<uint32> AssetPane_T::FindPlace (const assets::SelectionEntry_D& Entry)
{
	using enum assets::BrowserItem_D::Kind_E;
	if (!Entry.Asset.IsValid())
	{
		const auto found = std::ranges::find(Folders, Entry, &assets::AssetTile_D::Entry);
		return found != Folders.end()
			? std::optional(GetExtra() + Items.GetPlace({ Folder, static_cast<uint32>(found - Folders.begin()) }))
			: std::nullopt;
	}
	const assets::CRegistryView& view = Data.GetView();
	const std::optional<assets::SRecordId> record = view.Find(Entry.Asset);
	if (!record || AssetCount == 0u)
	{
		return std::nullopt;
	}
	for (const Parts_D& parts : Parts)
	{
		if (const auto part = std::ranges::find(parts.Records, *record); part != parts.Records.end())
		{
			return GetExtra() + Items.GetPlace({ Part, parts.Row, static_cast<uint32>(part - parts.Records.begin()) });
		}
	}
	const auto findRow = [&] () -> std::optional<uint32>
	{
		for (uint32 row = 0u; row < Data.GetFetchedCount(); ++row)
		{
			if (Data.GetRecord(row) == *record)
			{
				return row;
			}
		}
		return std::nullopt;
	};
	std::optional<uint32> row = findRow();
	if (!row && !Data.FindShown({ &Entry.Asset, 1u }).empty())
	{
		Data.FetchAll();
		row = findRow();
	}
	return row && *row < AssetCount ? std::optional(GetExtra() + Items.GetPlace({ Asset, *row })) : std::nullopt;
}

const std::vector<assets::SelectionEntry_D>& AssetPane_T::GetShownSelection (const assets::AssetSelection_T& Selection)
{
	if (ShownRevision == Selection.GetRevision() && ShownSerial == Serial)
	{
		return ShownSelection;
	}
	ShownRevision = Selection.GetRevision();
	ShownSerial = Serial;
	ShownSelection.clear();
	std::vector<assets::SAssetId> ids;
	for (const assets::SelectionEntry_D& entry : Selection.GetEntries())
	{
		if (entry.Asset.IsValid())
		{
			ids.push_back(entry.Asset);
		}
	}
	std::unordered_set<assets::SAssetId, IdHasher_T> shown;
	if (!ids.empty() && AssetCount != 0u)
	{
		const std::vector<assets::SAssetId> found = Data.FindShown(ids);
		shown.insert(found.begin(), found.end());
		for (const Parts_D& parts : Parts)
		{
			for (const assets::SRecordId part : parts.Records)
			{
				assets::SAssetData asset;
				if (Data.GetView().GetRecord(part, asset))
				{
					shown.insert(asset.Id);
				}
			}
		}
	}
	for (const assets::SelectionEntry_D& entry : Selection.GetEntries())
	{
		if (entry.Asset.IsValid()
			? shown.contains(entry.Asset)
			: std::ranges::find(Folders, entry, &assets::AssetTile_D::Entry) != Folders.end())
		{
			ShownSelection.push_back(entry);
		}
	}
	return ShownSelection;
}

bool AssetPane_T::IsShown (const assets::SelectionEntry_D& Entry)
{
	return FindPlace(Entry).has_value();
}

assets::SelectionEntry_D AssetPane_T::FindNeighbour (std::span<const assets::SelectionEntry_D> Gone)
{
	// Thousands may go at once: each place is looked at once, and none of Gone is looked for in the list.
	std::unordered_set<assets::SAssetId, IdHasher_T> assets;
	std::unordered_set<FString> folders;
	for (const assets::SelectionEntry_D& entry : Gone)
	{
		entry.Asset.IsValid() ? (void)assets.insert(entry.Asset) : (void)folders.insert(entry.Path);
	}
	const auto isGone = [&] (uint32 Place)
	{
		const assets::SelectionEntry_D entry = GetEntry(Place);
		if (!entry.Asset.IsValid())
		{
			return folders.contains(entry.Path);
		}
		const assets::BrowserItem_D item = Items.Get(Place - GetExtra());
		if (assets.contains(entry.Asset) || item.Kind != assets::BrowserItem_D::Kind_E::Part)
		{
			return assets.contains(entry.Asset);
		}
		// A part goes with its asset.
		assets::SAssetData owner;
		return Data.GetView().GetRecord(Data.GetRecord(item.Index), owner) && assets.contains(owner.Id);
	};
	Data.FetchAll();
	std::optional<uint32> stays;    // the last one so far
	std::optional<uint32> before;   // the last of those that go
	std::optional<uint32> behind;
	bool bAny = false;
	for (uint32 place = GetExtra(); place < GetCount(); ++place)
	{
		if (isGone(place))
		{
			before = stays;
			behind.reset();
			bAny = true;
		}
		else
		{
			stays = place;
			behind = bAny && !behind ? stays : behind;
		}
	}
	const std::optional<uint32> next = behind ? behind : before;
	return next ? GetEntry(*next) : assets::SelectionEntry_D {};
}

void AssetPane_T::ScrollTo (const assets::SelectionEntry_D& Entry, bool bFocus)
{
	ToScroll = Entry;
	ScrollFrames = 0u;
	bScrollFocus = bFocus;
	bOpenToScroll = false;
}

void AssetPane_T::Show (const assets::SelectionEntry_D& Entry)
{
	ScrollTo(Entry, true);
	bOpenToScroll = true;
}

void AssetPane_T::OpenOwnerOf (const assets::SAssetId& Asset)
{
	const assets::CRegistryView& view = Data.GetView();
	const std::optional<assets::SRecordId> record = view.Find(Asset);
	assets::SAssetData owner;
	if (!record || !record->IsSubEntry() || !view.GetRecord(view.GetOwner(*record), owner))
	{
		return;
	}
	// The rows down to the owner's are fetched, or its parts would not be listed.
	if (FindPlace({ owner.Id, {} }) && OpenAssets.insert(owner.Id).second)
	{
		bListParts = true;
	}
}

void AssetPane_T::TakeRequests (const AssetPaneHost_H& Host)
{
	PlaceToFocus.reset();
	PlaceToScroll.reset();
	if (std::exchange(bFocusFirst, false) && Items.GetCount() != 0u)
	{
		if (bSelectFirst)
		{
			Host.Selection.Select({ GetEntry(GetExtra()) });
		}
		ToScroll.reset();
		PlaceToFocus = GetExtra();
		PlaceToScroll = GetExtra();
	}
	if (bNewName)
	{
		PlaceToScroll = 0u;
	}
	else if (ToScroll)
	{
		if (const std::optional<uint32> place = FindPlace(*ToScroll))
		{
			PlaceToScroll = place;
			const bool bGone = bOpenToScroll && !ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
			PlaceToFocus = bScrollFocus && !bGone ? place : std::nullopt;
			ToScroll.reset();
		}
		else if (++ScrollFrames > kScrollFrames)
		{
			ToScroll.reset();
		}
		else if (bOpenToScroll)
		{
			OpenOwnerOf(ToScroll->Asset);
		}
	}
	else if (const NameEdit_D* const edit = Host.NameField.GetEdit();
		edit != nullptr && edit->IsInList() && !Host.NameField.IsDrawn())
	{
		PlaceToScroll = FindPlace(edit->Entry);
	}
	if (bNewList && !PlaceToScroll && !ToScroll && GetCount() != 0u)
	{
		const assets::SelectionEntry_D* const focused = Host.Selection.GetFocused();
		PlaceToScroll = focused != nullptr ? FindPlace(*focused) : std::nullopt;
		bToTop = !PlaceToScroll;
	}
	bNewList = false;
	const ImGuiIO& io = ImGui::GetIO();
	if (bPaneFocused && (io.KeyShift || (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_A, false))))
	{
		Data.FetchAll();   // a range goes through rows that nobody has seen
	}
}

void AssetPane_T::ToggleParts (const assets::SAssetId& Asset)
{
	if (OpenAssets.erase(Asset) == 0u)
	{
		OpenAssets.insert(Asset);
	}
	bListParts = true;
}


// ---------------- Drawing ----------------

const assets::AssetTile_D& AssetPane_T::GetTile (const AssetPaneHost_H& Host, uint32 Place)
{
	const assets::BrowserItem_D item = Items.Get(Place - GetExtra());
	if (item.Kind == assets::BrowserItem_D::Kind_E::Folder)
	{
		return Folders[item.Index];
	}
	const assets::SRecordId record = GetRecord(item);
	if (Tiles.size() > kMaxTiles && !Tiles.contains(record.Value))
	{
		Tiles.clear();
	}
	const auto [cached, bNew] = Tiles.try_emplace(record.Value);
	const bool bOld = !bNew && Host.Seconds - cached->second.Seconds > kTileSeconds && RemadeTiles < kTilesPerFrame;
	if (bNew || bOld)
	{
		RemadeTiles += bOld ? 1u : 0u;
		cached->second = { assets::MakeAssetTile(Data.GetView(), record, Host.Sources), Host.Seconds };
		assets::AssetTile_D& tile = cached->second.Tile;
		if (!bWasList)
		{
			tile.Folder = assets::DescribeFolderBelow(Shown, tile.Path);
		}
	}
	return cached->second.Tile;
}

bool AssetPane_T::HasNameField (const AssetPaneHost_H& Host, const assets::SelectionEntry_D& Entry) const
{
	return Host.NameField.IsFor(Entry) && Host.NameField.GetEdit()->IsInList();
}

void AssetPane_T::FinishItem (const AssetPaneHost_H& Host, uint32 Place, AssetPaneInput_D& Input)
{
	bItemFocused |= ImGui::IsItemFocused();
	const assets::AssetTile_D& tile = GetTile(Host, Place);
	const ImVec2 min = ImGui::GetItemRectMin();
	const ImVec2 max = ImGui::GetItemRectMax();
	// What the pane cuts off is not there for the mouse either; in the list that is also what is behind its headers.
	const ImGuiTable* const table = ImGui::GetCurrentTable();
	ImRect seen(min, max);
	seen.ClipWithFull(table != nullptr ? table->BgClipRect : ImGui::GetCurrentWindow()->InnerRect);
	if (seen.GetWidth() > 0.0f && seen.GetHeight() > 0.0f)
	{
		Drawn.push_back({ tile.Entry, seen.ToVec4() });
	}
	if (ImGui::IsItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
	{
		bOpenMenu = true;
	}
	AssetDrag_D drag;
	drag.Tile = &tile;
	drag.Picture = Host.FindPicture ? Host.FindPicture(tile.Entry.Asset) : ImTextureID_Invalid;
	drag.KeepShown = [this, &Host] (std::vector<assets::SelectionEntry_D>& Entries)
	{
		Entries = GetShownSelection(Host.Selection);
	};
	DragAsset(tile.Entry, tile.Name, &Host.Selection, drag);
	if (tile.bFolder && Targets.Accept(Host.Drops, tile.Path))
	{
		Input.Entered = tile.Path;
	}
}

void AssetPane_T::DrawTiles (const AssetPaneHost_H& Host, AssetPaneInput_D& Input)
{
	const float em = ImGui::GetFontSize();
	const bool bFolderLine = !Shown.IsPlain();
	const ImVec2 size = GetAssetTileSize(Host.TileSize, bFolderLine);
	const float gap = em * 0.4f;
	const uint32 columns = std::max(static_cast<uint32>((ImGui::GetContentRegionAvail().x + gap) / (size.x + gap)), 1u);
	const uint32 count = GetCount();
	const uint32 lines = (count + columns - 1u) / columns;
	if (std::exchange(bToTop, false))
	{
		ImGui::SetScrollY(0.0f);
	}
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
	for (const ImGuiCol color : { ImGuiCol_HeaderHovered, ImGuiCol_HeaderActive })
	{
		// Behind so large a tile the full colour leaves nothing of the grey lines.
		ImVec4 pale = ImGui::GetStyleColorVec4(color);
		pale.w *= kHoverStrength;
		ImGui::PushStyleColor(color, pale);
	}

	std::optional<ImVec2> fieldAt;
	Scope.Begin(Host.Selection, count, [this] (uint32 Place) { return GetEntry(Place); }, true);
	ImGuiListClipper clipper;
	clipper.Begin(static_cast<int>(lines), size.y + gap);
	const auto include = [&] (uint32 Place)
	{
		if (Place < count)
		{
			clipper.IncludeItemByIndex(static_cast<int>(Place / columns));
		}
	};
	if (Scope.GetNeededItem() >= 0)
	{
		include(static_cast<uint32>(Scope.GetNeededItem()));
	}
	if (PlaceToScroll)
	{
		include(*PlaceToScroll);
	}
	while (clipper.Step())
	{
		const uint32 end = std::min(static_cast<uint32>(clipper.DisplayEnd) * columns, count);
		Data.RequireRows(Items.GetRowsBefore(end - std::min(end, GetExtra())));
		for (uint32 place = static_cast<uint32>(clipper.DisplayStart) * columns; place < end; ++place)
		{
			if (place % columns != 0u)
			{
				ImGui::SameLine();
			}
			const ImVec2 at = ImGui::GetCursorScreenPos();
			const assets::SelectionEntry_D entry = GetEntry(place);
			if (place < GetExtra())
			{
				// What it will be: a folder, or a file of its type.
				assets::AssetTile_D tile;
				if (const NameEdit_D* const edit = Host.NameField.GetEdit(); edit != nullptr)
				{
					tile.bFolder = edit->bFolder;
					tile.Type = FString(assets::GetShortTypeName(edit->DocumentType));
				}
				ImGui::Dummy(size);
				ImGui::SetCursorScreenPos(at);
				DrawOverItem([&] { DrawAssetPicture(tile, ImTextureID_Invalid, Host.TileSize * em); });
				fieldAt = ImVec2(at.x, at.y + Host.TileSize * em);
			}
			else if (IsEmptyEntry(entry))
			{
				ImGui::Dummy(size);   // a row that is not fetched yet
			}
			else
			{
				const assets::AssetTile_D& tile = GetTile(Host, place);
				AssetTileLook_D look;
				look.Size = Host.TileSize;
				look.Picture = Host.FindPicture ? Host.FindPicture(tile.Entry.Asset) : ImTextureID_Invalid;
				look.bFolderLine = bFolderLine;
				look.bPaneFocused = bPaneFocused;
				look.bDimmed = Host.IsTouched && Host.IsTouched(tile.Entry.Asset, tile.Path);
				look.bExpanded = OpenAssets.contains(entry.Asset);
				look.VersionControl = Host.VersionControl;
				look.bSelected = Scope.BeginItem(place);
				const AssetTileClick_D click = DrawAssetTile(tile, look);
				if (place == PlaceToFocus)
				{
					ImGui::FocusItem();
				}
				FinishItem(Host, place, Input);
				Scope.EndItem();
				if (click.bExpand)
				{
					ToggleParts(entry.Asset);
				}
				else if (click.bOpen)
				{
					Input.Opened = entry;
				}
				if (HasNameField(Host, entry))
				{
					fieldAt = ImVec2(at.x, at.y + Host.TileSize * em);
				}
			}
			if (place == PlaceToScroll && !ImGui::IsRectVisible(at, ImVec2(at.x + size.x, at.y + size.y)))
			{
				ImGui::SetScrollFromPosY(at.y + size.y * 0.5f - ImGui::GetWindowPos().y, 0.5f);
			}
		}
	}
	Scope.End();
	ImGui::PopStyleColor(2);
	ImGui::PopStyleVar();
	if (fieldAt)
	{
		// Over the tiles beside it, which it may be wider than.
		const ImVec2 after = ImGui::GetCursorScreenPos();
		const float right = ImGui::GetCurrentWindow()->InnerRect.Max.x;
		const float width = std::min(std::max(size.x, 12.0f * em), right - fieldAt->x);
		ImGui::SetCursorScreenPos(*fieldAt);
		ImGui::BeginGroup();
		const float height = Host.TileSize < kSmallTileSize ? 0.0f : 2.0f * ImGui::GetTextLineHeight();
		ImVec4 back = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
		back.w = 1.0f;   // no name of another tile shines through
		ImGui::GetWindowDrawList()->AddRectFilled(
			*fieldAt, ImVec2(fieldAt->x + width, fieldAt->y + std::max(height, ImGui::GetFrameHeight())),
			ImGui::GetColorU32(back));
		Input.Named = Host.NameField.Draw(Host.View, width);
		ImGui::EndGroup();
		ImGui::SetCursorScreenPos(after);
		ImGui::Dummy(ImVec2(0.0f, 0.0f));
	}
}

void AssetPane_T::DrawListCell (const AssetPaneHost_H& Host, uint32 Place, FStringView Column, AssetPaneInput_D& Input)
{
	const float em = ImGui::GetFontSize();
	const float line = ImGui::GetTextLineHeight();
	const bool bName = Column == kNameColumn;
	if (Place < GetExtra())
	{
		if (bName)
		{
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(em * 0.2f, 0.0f));
			Input.Named = Host.NameField.Draw(Host.View, ImGui::GetContentRegionAvail().x);
			ImGui::PopStyleVar();
		}
		return;
	}
	const assets::AssetTile_D& tile = GetTile(Host, Place);
	const assets::BrowserItem_D item = Items.Get(Place - GetExtra());
	const bool bPart = item.Kind == assets::BrowserItem_D::Kind_E::Part;
	const bool bDimmed = Host.IsTouched && Host.IsTouched(tile.Entry.Asset, tile.Path);
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (bDimmed ? kBusyAlpha : 1.0f));
	if (bName)
	{
		const ImVec2 at = ImGui::GetCursorScreenPos();
		const float indent = bPart ? em * 1.2f : 0.0f;
		if (tile.bExpandable && !tile.bFolder)
		{
			const bool bOpen = OpenAssets.contains(tile.Entry.Asset);
			if (ImGui::InvisibleButton("##expand", ImVec2(em, line), ImGuiButtonFlags_NoNavFocus))
			{
				ToggleParts(tile.Entry.Asset);
			}
			ImGui::RenderArrow(
				ImGui::GetWindowDrawList(), ImVec2(at.x + em * 0.1f, at.y + line * 0.1f),
				ImGui::GetColorU32(ImGuiCol_Text), bOpen ? ImGuiDir_Down : ImGuiDir_Right, 0.75f);
		}
		ImGui::SetCursorScreenPos(ImVec2(at.x + em * 1.1f + indent, at.y));
		DrawAssetPicture(tile, Host.FindPicture ? Host.FindPicture(tile.Entry.Asset) : ImTextureID_Invalid, line);
		ImGui::SameLine(0.0f, em * 0.3f);
		const float width = ImGui::GetContentRegionAvail().x;
		if (HasNameField(Host, tile.Entry))
		{
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(em * 0.2f, 0.0f));
			Input.Named = Host.NameField.Draw(Host.View, width);
			ImGui::PopStyleVar();
		}
		else
		{
			DrawTextCut(tile.Name, std::max(width, em));
		}
	}
	else if (Column == "$Type")
	{
		DrawTextCut(tile.bFolder ? FString("Folder") : tile.Type, std::max(ImGui::GetContentRegionAvail().x, em));
	}
	else if (Column == "$Folder")
	{
		DrawTextCut(tile.Folder, std::max(ImGui::GetContentRegionAvail().x, em));
	}
	else if (Column == kSizeColumn)
	{
		assets::SFileData file;
		const assets::CRegistryView& view = Data.GetView();
		if (tile.bFolder)
		{
			TextUnformatted(FString::Format("{} {}", tile.AssetCount, tile.AssetCount == 1u ? "asset" : "assets"));
		}
		else if (const std::optional<uint32> row = bPart ? std::nullopt : view.FindFileExact(tile.Path);
			row && view.GetFile(*row, file))
		{
			TextUnformatted(DescribeSize(file.Size));
		}
	}
	else if (Column == kVcsColumn)
	{
		(void)DrawVcsLetter(tile);
	}
	else if (Column == kProblemsColumn)
	{
		(void)DrawAssetBadges(tile, 4u);
	}
	ImGui::PopStyleVar();
}

void AssetPane_T::DrawList (const AssetPaneHost_H& Host, AssetPaneInput_D& Input)
{
	const std::span<const AssetGridColumn_D> columns = GetListColumns();
	AssetGridHost_H grid;
	grid.Columns = columns;
	grid.RowCount = GetCount();
	grid.GetEntry = [this] (uint32 Place) { return GetEntry(Place); };
	grid.IsReady = [this] (uint32 Place) { return Place < GetExtra() || !IsEmptyEntry(GetEntry(Place)); };
	grid.RequireRows = [this] (uint32 End) { Data.RequireRows(Items.GetRowsBefore(End - std::min(End, GetExtra()))); };
	grid.DrawCell = [&] (uint32 Place, uint32 Column) { DrawListCell(Host, Place, columns[Column].Key, Input); };
	grid.AfterRow = [&] (uint32 Place)
	{
		if (std::exchange(bToTop, false))
		{
			ImGui::SetScrollY(0.0f);
		}
		if (PlaceToScroll && !PlaceToFocus)
		{
			// The current window is the table's own; every row is one line high.
			const float row = ImGui::GetTextLineHeight() + 2.0f * ImGui::GetStyle().CellPadding.y;
			const float height = ImGui::GetCurrentWindow()->InnerRect.GetHeight();
			const float top = row * static_cast<float>(*PlaceToScroll);
			if (top < ImGui::GetScrollY() || top + 2.0f * row > ImGui::GetScrollY() + height)
			{
				ImGui::SetScrollY(std::max(top - height * 0.5f, 0.0f));
			}
			PlaceToScroll.reset();
		}
		if (Place >= GetExtra())
		{
			FinishItem(Host, Place, Input);
		}
	};
	grid.SortColumn = Host.SortColumn.IsEmpty() ? kNameColumn.View() : Host.SortColumn;
	grid.bDescending = Host.bSortDescending;
	if (PlaceToFocus)
	{
		Grid.FocusRow(*PlaceToFocus);
	}
	AssetGridInput_D input = Grid.Draw("##list", grid, Host.Selection);
	if (input.OpenedRow && *input.OpenedRow >= GetExtra())
	{
		Input.Opened = GetEntry(*input.OpenedRow);
	}
	if (input.bSorted)
	{
		Input.bSorted = true;
		Input.SortColumn = std::move(input.SortColumn);
		Input.bSortDescending = input.bDescending;
	}
}

void AssetPane_T::DrawBackground (const AssetPaneHost_H& Host)
{
	// The whole pane takes what is dropped beside the folders; one of them that refuses it takes it to nowhere else, nor does
	// the one that is dragged and is over itself, which ImGui does not even ask.
	if (GetDraggedAssets() != nullptr && !Targets.IsOver() && FindFolderAt(ImGui::GetMousePos()) == nullptr)
	{
		// Only an item, of no size: a pane that is full to its edges would get a scroll bar.
		(void)ImGui::ItemAdd(ImGui::GetCurrentWindow()->InnerRect, 0u);
		FolderDropTargets_T here;
		(void)here.Accept(Host.Drops, Host.Search.bSeveralFolders ? FStringView() : Host.Search.Folder.View());
	}
	if (std::exchange(bOpenMenu, false))
	{
		ImGui::OpenPopup(kMenu);
	}
	else if (ImGui::IsMouseReleased(ImGuiMouseButton_Right) && !ImGui::IsAnyItemHovered()
		&& ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows))
	{
		ImGui::OpenPopup(kFolderMenu);
	}
	if (Host.DrawMenu && ImGui::BeginPopup(kMenu))
	{
		Host.DrawMenu();
		ImGui::EndPopup();
	}
	if (Host.DrawFolderMenu && ImGui::BeginPopup(kFolderMenu))
	{
		Host.DrawFolderMenu();
		ImGui::EndPopup();
	}
}

AssetPaneInput_D AssetPane_T::Draw (const AssetPaneHost_H& Host)
{
	AssetPaneInput_D input;
	bItemFocused = false;
	RemadeTiles = 0u;
	Update(Host);
	Drawn.clear();
	const bool bList = Host.TileSize < kMinTileSize;
	if (std::exchange(bWasList, bList) != bList)
	{
		Tiles.clear();   // the list has room for whole folders
		if (const assets::SelectionEntry_D* const focused = Host.Selection.GetFocused();
			focused != nullptr && !ToScroll)
		{
			ScrollTo(*focused, false);
		}
	}
	TakeRequests(Host);
	if (GetCount() == 0u)
	{
		// Still a scope, so that a click here selects nothing, and a drag goes on.
		Scope.Begin(Host.Selection, 0u, [] (uint32) { return assets::SelectionEntry_D {}; }, true);
		if (Host.DrawEmpty)
		{
			Host.DrawEmpty();
		}
		Scope.End();
	}
	else if (bList)
	{
		DrawList(Host, input);
	}
	else
	{
		DrawTiles(Host, input);
		ScrollWhileDragging();
	}
	DrawBackground(Host);
	bPaneFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
	return input;
}

const FString* AssetPane_T::FindFolderAt (ImVec2 Point) const noexcept
{
	const auto found = std::ranges::find_if(
		Drawn, [&] (const DrawnItem_D& Item) { return !Item.Entry.Asset.IsValid() && Contains(Item.Rect, Point); });
	return found != Drawn.end() ? &found->Entry.Path : nullptr;
}

std::optional<ImVec4> AssetPane_T::FindItem (const assets::SelectionEntry_D& Entry) const noexcept
{
	const auto found = std::ranges::find(Drawn, Entry, &DrawnItem_D::Entry);
	return found != Drawn.end() ? std::optional(found->Rect) : std::nullopt;
}
}

#endif
