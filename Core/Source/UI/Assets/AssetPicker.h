#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "imgui.h"

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Registry/DataView.h"
#include "Containers/String.h"
#include "UI/Assets/QueryBar.h"


/**
 * The window in which a user picks an asset or a row, for a reference, for a command, or to open it. Dev builds only; in
 * Headless builds, which have no ImGui, nothing here is defined.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CRegistryView;
class VcsStatusTable_T;
struct EditorAssetState_D;
struct SAssetData;
struct VcsSnapshot_D;
}


namespace frt::ui
{
// What is picked and how that is said.
struct AssetPickerSetup_D
{
	assets::PickerRequest_D Request;
	std::vector<assets::SAssetId> Candidates;   // above everything else: what a broken reference may have meant
	FString Title;                              // empty: "Pick a Texture", after the request
	bool bOfferNone = true;                     // a button that picks nothing, grey where the request refuses that
	bool bOfferShow = true;                     // Ctrl+Enter: the asset is shown in the browser instead
	bool bCentered = false;                     // in the middle of the editor; otherwise where the mouse is
	bool bOpens = false;                        // what is picked is opened: its last line says so
};


struct AssetPickerHost_H
{
	const assets::CRegistryView* View = nullptr;                             // null: nothing can be picked, and it closes
	assets::EditorAssetState_D* State = nullptr;                             // whose recent assets are offered; null: none
	std::function<ImTextureID(const assets::SAssetId& Asset)> FindPicture;   // ImTextureID_Invalid: not there yet
	// The view does not know every asset yet: a list without a line is not called empty.
	bool bScanning = false;
	const assets::VcsStatusTable_T* VcsStatus = nullptr;   // what vcs: asks for; null: nothing is known
};


struct PickedAsset_D
{
	assets::SAssetId Asset;   // invalid: none
	bool bShow = false;       // it is to be shown in the browser, and nothing is picked

	[[nodiscard]] bool operator== (const PickedAsset_D&) const = default;
};


/**
 * The picker: a search field that keeps the keyboard, and below it what can be picked, one line for each: the candidates, the
 * recent ones, then all, or the rows of tables below their table. Up, Down, PageUp and PageDown move the marked line, Enter
 * picks it, Esc closes.
 *
 * It is a popup in the window and under the ids that Draw is called in, from one frame to the next. Main thread.
 */
class FRT_CORE_API AssetPicker_T
{
public:
	AssetPicker_T ();
	~AssetPicker_T ();
	AssetPicker_T (const AssetPicker_T&) = delete;
	AssetPicker_T& operator= (const AssetPicker_T&) = delete;

	// From the next Draw on; instead of what it was open for.
	void Open (AssetPickerSetup_D NewSetup);
	// Lets go of what it lists, too.
	void Close ();
	[[nodiscard]] bool IsOpen () const noexcept { return bOpen; }
	// In every frame while it is open. What the user chose, once, and it is closed then.
	[[nodiscard]] std::optional<PickedAsset_D> Draw (const AssetPickerHost_H& Host);

	// ---- for tests: what the window shows ----
	[[nodiscard]] const FString& GetTitle () const noexcept { return Title; }
	// The asset at the marked line; an invalid one: there is no line.
	[[nodiscard]] assets::SAssetId GetMarked () const;

private:
	// A line above the list of all assets, or in the list of rows, any line.
	struct Line_D
	{
		FString Header;             // a title; empty: Record's line
		assets::SRecordId Record;   // of a table's title the table; of any other title none
		uint32 Count = 0u;
	};


	void Refresh (const AssetPickerHost_H& Host);
	void MakeLines (const AssetPickerHost_H& Host);
	void MakeRowLines ();
	[[nodiscard]] uint32 GetLineCount () const noexcept;
	// The record of a line; an invalid one for a title and for a row that is not there yet.
	[[nodiscard]] assets::SRecordId GetRecord (uint32 Line) const noexcept;
	[[nodiscard]] bool IsTitle (uint32 Line) const noexcept;
	// The next line that can be marked, Steps from there; the last one on the way where there are fewer.
	void MoveMark (int32 Steps);
	void MarkAgain ();
	std::optional<PickedAsset_D> DrawContent (const AssetPickerHost_H& Host);
	void DrawFolders (const assets::CRegistryView& View);
	// The place of the line that was clicked, or GetLineCount().
	uint32 DrawLines (const AssetPickerHost_H& Host);
	void DrawAsset (const AssetPickerHost_H& Host, const assets::SAssetData& Data);
	// bApart: not below its table, which is said instead of the values then.
	void DrawRow (const assets::SAssetData& Data, bool bApart);
	std::optional<PickedAsset_D> DrawFooter ();
	// The search field takes the keyboard in the next frame.
	void TakeKeyboard () noexcept;
	void KeepKeyboard ();

	AssetPickerSetup_D Setup;
	FString Title;
	QueryBar_T Search;
	assets::CDataView Found;
	std::shared_ptr<const assets::VcsSnapshot_D> FoundStatus;   // that the lines are made of
	std::vector<Line_D> Lines;
	uint32 CandidateLines = 0u;   // how many of them are above everything else, with their title
	std::vector<FString> RowColumns;
	std::vector<assets::SAssetId> Folded;   // the tables whose rows are hidden
	std::vector<FString> Folders;           // of the menu, read when it opens
	uint32 Marked = 0u;                     // a line
	assets::SAssetId MarkedAsset;           // what stood there
	uint32 PageLines = 1u;                  // as many as fit into the window
	bool bOpen = false;
	bool bOpening = false;   // the popup is not there yet
	bool bLinesDirty = false;
	bool bScroll = false;   // the marked line was moved
	uint32 FramesWithoutKeyboard = 0u;
	bool bCovered = false;   // of the last frame: a menu was open over it, and Esc is that one's
};
}
#endif
