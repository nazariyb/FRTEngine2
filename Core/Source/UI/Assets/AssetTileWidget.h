#pragma once

#include <functional>
#include <unordered_set>
#include <vector>

#include "imgui.h"

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/AssetTile.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Functional/FunctionRef.h"
#include "UI/Assets/AssetStyle.h"


/**
 * How the editor draws an asset (Browsing/AssetTile.h), selects it and drags it, the same in every panel. Main thread, inside
 * an ImGui window; Headless builds have no ImGui, so nothing here is defined there. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::ui
{
// ---------------- One asset ----------------

[[nodiscard]] FRT_CORE_API const AssetGlyph_D& GetBadgeGlyph (const assets::AssetTileBadge_D& Badge) noexcept;
// The first MaxShown badges after each other on the line, the rest behind "+n", each with its tooltip. Whether any was drawn.
FRT_CORE_API bool DrawAssetBadges (const assets::AssetTile_D& Tile, uint32 MaxShown = 2u);
// The letter of version control, with its tooltip. Whether there is one.
FRT_CORE_API bool DrawVcsLetter (const assets::AssetTile_D& Tile);
// A square of Size pixels at the cursor: the picture, or the icon of the type while there is none.
FRT_CORE_API void DrawAssetPicture (const assets::AssetTile_D& Tile, ImTextureID Picture, float Size);
/**
 * What DrawContent draws, wherever it puts the cursor, stands on the item that was drawn last: that one is still the last item
 * afterwards, and the next one goes where it would have gone.
 */
FRT_CORE_API void DrawOverItem (TFunctionRef<void()> DrawContent);
// Text on one line of at most Width pixels: its middle gives way to "..." and the whole stands in the tooltip.
FRT_CORE_API void DrawTextCut (FStringView Text, float Width);
// Text as at most MaxLines lines of at most Width pixels each, its middle cut out where it is too long.
[[nodiscard]] FRT_CORE_API std::vector<FString> CutText (FStringView Text, float Width, uint32 MaxLines);


// ---------------- A tile in a grid ----------------


struct AssetTileLook_D
{
	float Size = 7.0f;                           // the picture's width, in units of the font's size (AssetStyle.h)
	ImTextureID Picture = ImTextureID_Invalid;   // ThumbnailCache_T::Find
	bool bFolderLine = false;                    // of a search: where each match is, in grey below its type
	bool bSelected = false;
	bool bPaneFocused = true;     // the keys go to its pane; the selection of another pane is dimmed
	bool bDimmed = false;         // a command that waits will change it: it takes none meanwhile
	bool bExpanded = false;       // its sub-assets or rows are shown
	FStringView VersionControl;   // the name that its letter is explained with: "Git"
};


struct AssetTileClick_D
{
	bool bOpen = false;     // a double click; Enter is a command of the editor's (EEditorCommand::Open)
	bool bExpand = false;   // its ">" was pressed
};


// The size in pixels of every tile of a grid, whatever each has to say: bFolderLine where a search shows the folders.
[[nodiscard]] FRT_CORE_API ImVec2 GetAssetTileSize (float TileSize, bool bFolderLine);
/**
 * A tile at the cursor, one item under an id of the caller's own (AssetSelectionScope_T::BeginItem gives one). A caller that
 * needs more of it, such as a drop target or a menu, asks ImGui about the last item.
 */
FRT_CORE_API AssetTileClick_D DrawAssetTile (const assets::AssetTile_D& Tile, const AssetTileLook_D& Look);


// ---------------- What is selected ----------------


/**
 * The items of a pane that can be selected: click, Ctrl, Shift, the arrows, Ctrl+A, Esc and a rectangle, by ImGui's
 * multi-select, over the editor's one selection. It keeps what is selected by its ids (SelectionEntry_D), so the items may
 * change their order, go and come back between two frames. A press selects nothing, its release does, and what is chosen is the
 * selection from the next frame on (AssetSelection_T::Select).
 *
 * In a frame: Begin; each drawn item between BeginItem and EndItem, and the one that GetNeededItem names, drawn or not; End.
 * The pane is an ImGui window (or child window) of its own: a click anywhere in it that hits no item selects nothing. One
 * object for a pane, which outlives the frame.
 */
class FRT_CORE_API AssetSelectionScope_T
{
public:
	// The entry of the item at that place of the pane's list. An empty one, of a row that is not fetched yet, is never selected,
	// neither by Ctrl+A nor inside a range: a list that fetches its rows as it scrolls has to have them all before
	// (CDataView::FetchAll).
	using Entry_T = std::function<assets::SelectionEntry_D(uint32 Index)>;

	// Count: of all items, drawn or not. bGrid: several of them stand beside each other.
	void Begin (assets::AssetSelection_T& InSelection, uint32 Count, Entry_T InGetEntry, bool bGrid);
	// The item that has to be submitted even where a list clipper would leave it out (ImGuiListClipper::IncludeItemByIndex);
	// -1: none.
	[[nodiscard]] int GetNeededItem () const noexcept { return Needed; }
	// Before the item's widget, an ImGui::Selectable or DrawAssetTile. Whether it is selected. EndItem takes its id away.
	bool BeginItem (uint32 Index);
	void EndItem ();
	void End ();
	// Of the last frame: whether the pane, or a child of it, had the keyboard.
	[[nodiscard]] bool IsPaneFocused () const noexcept { return bPaneFocused; }

private:
	void Apply (const ImGuiMultiSelectIO& Requests);
	// ImGui remembers for Shift a place in the list: it is told where RangeStart stands now.
	void FollowRangeStart (ImGuiMultiSelectIO& Io);
	void SetSelected (const assets::SelectionEntry_D& Entry, bool bSelected);
	void ReadSelection ();


	struct EntryHasher_T
	{
		[[nodiscard]] size_t operator() (const assets::SelectionEntry_D& Entry) const noexcept;
	};


	using EntrySet_T = std::unordered_set<assets::SelectionEntry_D, EntryHasher_T>;

	assets::AssetSelection_T* Selection = nullptr;   // from Begin to End
	Entry_T GetEntry;
	uint32 ItemCount = 0u;
	int Needed = -1;
	ImGuiID Landing = 0u;                  // the item on which ImGui itself put the keyboard, as the pane opened
	assets::SelectionEntry_D RangeStart;   // from which Shift extends, as of the last frame; empty: none
	uint64 ReadRevision = ~0ull;           // of the selection that Selected was made of
	EntrySet_T Selected;
	std::vector<assets::SelectionEntry_D> Chosen;   // of a frame in which something was chosen, in order
	EntrySet_T ChosenSet;
	assets::SelectionEntry_D ChosenFocus;
	int ChosenFrame = -1;   // the frame of the last End: what End held back is chosen by the one of the next frame
	bool bChosen = false;
	bool bPaneFocused = false;
};


// ---------------- Dragging ----------------

// ImGui's name for the payload. Its data is nothing to read: GetDraggedAssets has the entries.
inline constexpr const char* kAssetPayload = "FRT_ASSETS";


// What a drag has beside its asset; nothing of it is needed.
struct AssetDrag_D
{
	const assets::AssetTile_D* Tile = nullptr;   // whose picture, or the icon of its type, stands beside the name
	ImTextureID Picture = ImTextureID_Invalid;   // ThumbnailCache_T::Find, in this frame
	// Takes out of the selected entries those that the pane does not show now, behind a search (CDataView::FindShown), once at
	// the start of a drag: no command touches what the user does not see. Null: the pane shows them all.
	std::function<void(std::vector<assets::SelectionEntry_D>& Entries)> KeepShown;
};


/**
 * After an item that stands for Entry: once it is dragged, all selected entries that are shown go with it when it is one of
 * them, and it alone when it is not, which changes no selection. Name: what the drag shows.
 */
FRT_CORE_API void DragAsset (
	const assets::SelectionEntry_D& Entry,
	FStringView Name,
	const assets::AssetSelection_T* Selection,
	const AssetDrag_D& Drag = {});
// What is dragged now, or was dropped in this frame; null: no assets.
[[nodiscard]] FRT_CORE_API const std::vector<assets::SelectionEntry_D>* GetDraggedAssets () noexcept;


// What a place says to the assets over it.
struct AssetDropOffer_D
{
	FString Text;      // what a release would do: "Move 3 assets to /Project/Props"
	FString Refusal;   // or why it does nothing: "/Engine is read-only"
};


/**
 * After an item that takes assets: Judge is asked what a release would do while some are held over it, and the drag shows it.
 * Whether they were let go on it now; never where it refused.
 */
[[nodiscard]] FRT_CORE_API bool AcceptAssets (
	const std::function<AssetDropOffer_D(const std::vector<assets::SelectionEntry_D>& Dragged)>& Judge);
}
#endif
