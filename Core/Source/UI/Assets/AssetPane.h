#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "imgui.h"

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/AssetTile.h"
#include "Assets/Browsing/BrowserList.h"
#include "Assets/Browsing/FolderTree.h"
#include "Assets/Registry/DataView.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "UI/Assets/AssetGrid.h"
#include "UI/Assets/AssetTileWidget.h"
#include "UI/Assets/FolderDrops.h"
#include "UI/Assets/NameField.h"


/**
 * What is in a folder, or was found by a search, as tiles or as a list. Dev builds only; in Headless builds, which have no
 * ImGui, nothing here is defined.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CMountTable;
}


namespace frt::ui
{
// What the pane shows. The functions are called while Draw runs and not after it.
struct AssetPaneHost_H
{
	const assets::CRegistryView& View;   // the newest one
	const assets::CMountTable* Mounts = nullptr;
	assets::AssetSelection_T& Selection;
	const assets::BrowserSearch_D& Search;
	std::shared_ptr<const assets::FolderTree_T> Tree;   // not null
	float TileSize = kSmallTileSize;                    // under kMinTileSize: the list
	FStringView SortColumn;                             // a key of CDataView's columns; empty: by name
	bool bSortDescending = false;
	const assets::AssetTileSources_H& Sources;
	FStringView VersionControl;                                                            // as AssetTileLook_D has it
	std::function<bool(const assets::SAssetId& Asset, FStringView MountPath)> IsTouched;   // it is dimmed
	std::function<ImTextureID(const assets::SAssetId& Asset)> FindPicture;
	std::function<void()> DrawMenu;         // of what is selected, inside its popup
	std::function<void()> DrawFolderMenu;   // of the folder that is shown: a right click beside the assets
	std::function<void()> DrawEmpty;        // where there is nothing to show
	FolderDrops_H Drops;
	NameField_T& NameField;   // it stands where the name is that it is for, a new file's in front of everything
	double Seconds = 0.0;     // ImGui::GetTime
};


struct AssetPaneInput_D
{
	std::optional<assets::SelectionEntry_D> Opened;   // by a double click
	std::optional<FString> Entered;                   // a folder over which a drag has rested
	std::optional<NameEdit_D> Named;                  // what the field accepted
	bool bSorted = false;                             // a header was clicked: these two are wanted now
	FString SortColumn;
	bool bSortDescending = false;
};


/**
 * The folders of the folder that is shown, then its assets, each with what is in it below it once its ">" was pressed; with a
 * search the assets that match, wherever they are below. Only what is on the screen costs, so there may be any number.
 *
 * It fills the current window, which is its own, and keeps its rows while a name is typed in it, whatever the project does.
 * Main thread.
 */
class FRT_CORE_API AssetPane_T
{
public:
	// The signs of a tile (its build, unsaved changes) change without a commit: how old they may be, here and wherever else a
	// tile is kept.
	static constexpr double kTileSeconds = 0.25;

	// Ddc and Pool: as CDataView's.
	AssetPane_T (assets::CDerivedDataCache* Ddc, jobs::CWorkerPool* Pool);

	AssetPaneInput_D Draw (const AssetPaneHost_H& Host);

	// ---- what the next Draw does ----
	// Scrolls to Entry, once it is among what is shown; bFocus: it gets the keyboard too.
	void ScrollTo (const assets::SelectionEntry_D& Entry, bool bFocus);
	// For another panel: what Entry is a part of is opened, or there would be no place to scroll to, and Entry gets the
	// keyboard, or that would be on whatever button had it last. Not when the keyboard has gone to another window meanwhile.
	void Show (const assets::SelectionEntry_D& Entry);

	// A command has ended, and somebody goes on with what it made: for a moment every change is listed at once.
	void ShowNewest () noexcept { UrgentFrames = 30u; }

	// The first item gets the keyboard, and with bSelect it is what is selected.
	void FocusFirst (bool bSelect) noexcept
	{
		bFocusFirst = true;
		bSelectFirst = bSelect;
	}

	// ---- of the last Draw ----
	[[nodiscard]] uint32 GetFolderCount () const noexcept { return Items.GetFolderCount(); }
	[[nodiscard]] uint32 GetAssetCount () const noexcept { return AssetCount; }
	// Grows whenever something else is shown.
	[[nodiscard]] uint64 GetSerial () const noexcept { return Serial; }
	[[nodiscard]] const assets::CDataView& GetData () const noexcept { return Data; }
	// What is listed. Not the host's search while that cannot be read, as half a query is while it is typed.
	[[nodiscard]] const assets::BrowserSearch_D& GetShownSearch () const noexcept { return Shown; }

	// Why the search cannot be read; empty: it can. The mounts are listed without a query, whose last error says nothing there.
	[[nodiscard]] FStringView GetError () const noexcept
	{
		return bUnread || bNoAssets ? ReadError.View() : Data.GetError().View();
	}

	[[nodiscard]] bool IsPaneFocused () const noexcept { return bPaneFocused; }
	// Whether a tile or a row has the keyboard, and not an arrow beside it or the head of a column.
	[[nodiscard]] bool IsItemFocused () const noexcept { return bItemFocused; }
	[[nodiscard]] assets::SelectionEntry_D GetEntry (uint32 Place) const;
	[[nodiscard]] uint32 GetCount () const noexcept { return GetExtra() + Items.GetCount(); }
	// Those of the selected ones that are shown, drawn or not, in their order.
	[[nodiscard]] const std::vector<assets::SelectionEntry_D>& GetShownSelection (
		const assets::AssetSelection_T& Selection);
	[[nodiscard]] bool IsShown (const assets::SelectionEntry_D& Entry);
	// What stands behind Gone, or else before them: where the keyboard goes when they are deleted. An empty entry: nothing.
	[[nodiscard]] assets::SelectionEntry_D FindNeighbour (std::span<const assets::SelectionEntry_D> Gone);
	// The folder whose tile or row was drawn at that point of the screen; null: none.
	[[nodiscard]] const FString* FindFolderAt (ImVec2 Point) const noexcept;
	// Where Entry was seen: its upper left and its lower right corner. nullopt: it was not.
	[[nodiscard]] std::optional<ImVec4> FindItem (const assets::SelectionEntry_D& Entry) const noexcept;

	// The slow reads of its rows are dropped (CDataView::CancelReads).
	void ShutDown () { Data.CancelReads(); }

private:
	struct DrawnItem_D
	{
		assets::SelectionEntry_D Entry;
		ImVec4 Rect;
	};


	struct CachedTile_D
	{
		assets::AssetTile_D Tile;
		double Seconds = 0.0;   // when it was made
	};


	// What is in an asset that is open.
	struct Parts_D
	{
		uint32 Row = 0u;
		std::vector<assets::SRecordId> Records;
	};


	struct IdHasher_T
	{
		[[nodiscard]] size_t operator() (const assets::SAssetId& Id) const noexcept;
	};


	void Update (const AssetPaneHost_H& Host);
	void TakeSearch (const AssetPaneHost_H& Host);
	void ListFolders (const AssetPaneHost_H& Host);
	void ListParts ();
	// 1 while the field for a new file stands in front of everything.
	[[nodiscard]] uint32 GetExtra () const noexcept { return bNewName ? 1u : 0u; }
	[[nodiscard]] assets::SRecordId GetRecord (const assets::BrowserItem_D& Item) const;
	[[nodiscard]] std::optional<uint32> FindPlace (const assets::SelectionEntry_D& Entry);
	void TakeRequests (const AssetPaneHost_H& Host);
	const assets::AssetTile_D& GetTile (const AssetPaneHost_H& Host, uint32 Place);
	[[nodiscard]] bool HasNameField (const AssetPaneHost_H& Host, const assets::SelectionEntry_D& Entry) const;
	void DrawTiles (const AssetPaneHost_H& Host, AssetPaneInput_D& Input);
	void DrawList (const AssetPaneHost_H& Host, AssetPaneInput_D& Input);
	void DrawListCell (const AssetPaneHost_H& Host, uint32 Place, FStringView Column, AssetPaneInput_D& Input);
	// After the item of a tile or a row: its drag, its drops and its menu.
	void FinishItem (const AssetPaneHost_H& Host, uint32 Place, AssetPaneInput_D& Input);
	void DrawBackground (const AssetPaneHost_H& Host);
	void ToggleParts (const assets::SAssetId& Asset);
	void OpenOwnerOf (const assets::SAssetId& Asset);

	assets::CDataView Data;
	assets::BrowserItems_T Items;
	uint64 Serial = 0u;
	uint32 AssetCount = 0u;
	std::optional<assets::BrowserSearch_D> Asked;   // the host's
	assets::BrowserSearch_D Shown;                  // what is listed: the last one of this folder that could be read
	bool bUnread = false;                           // Asked cannot be read
	FString ReadError;                              // why
	bool bNoAssets = false;                         // the mounts are listed, which have none of their own between them
	uint64 ReadRevision = ~0ull;                    // of the view with which that was tried
	uint32 ReadTypes = 0u;                          // and the generation of the types
	bool bNewName = false;
	std::optional<assets::SelectionEntry_D> NamedEntry;   // whose name was typed here in the last frame

	// ---- the folders ----
	std::shared_ptr<const assets::FolderTree_T> ListedTree;
	std::optional<FString> ListedFolder;   // whose folders these are; nullopt: none are listed
	std::vector<assets::AssetTile_D> Folders;

	// ---- what is in the assets that are open ----
	std::unordered_set<assets::SAssetId, IdHasher_T> OpenAssets;
	std::vector<Parts_D> Parts;   // by row
	uint32 ListedRows = 0u;       // among which the open ones were looked for
	bool bListParts = false;

	// By the record in the view of Data (SRecordId::Value): two files may claim one id.
	std::unordered_map<uint32, CachedTile_D> Tiles;
	uint32 RemadeTiles = 0u;   // in this frame
	uint32 UrgentFrames = 0u;

	// ---- requests ----
	std::optional<assets::SelectionEntry_D> ToScroll;
	uint32 ScrollFrames = 0u;   // how long it has been waited for
	bool bScrollFocus = false;
	bool bOpenToScroll = false;   // Show
	bool bFocusFirst = false;
	bool bSelectFirst = false;
	bool bNewList = false;   // something else is listed: from its top, or from what is selected in it
	bool bToTop = false;
	std::optional<uint32> PlaceToFocus;   // in this frame
	std::optional<uint32> PlaceToScroll;

	AssetSelectionScope_T Scope;
	AssetGrid_T Grid;
	FolderDropTargets_T Targets;
	std::vector<DrawnItem_D> Drawn;   // of the last frame
	bool bOpenMenu = false;
	bool bPaneFocused = false;
	bool bItemFocused = false;
	bool bWasList = false;

	// ---- GetShownSelection ----
	std::vector<assets::SelectionEntry_D> ShownSelection;
	uint64 ShownRevision = ~0ull;
	uint64 ShownSerial = ~0ull;
};
}
#endif
