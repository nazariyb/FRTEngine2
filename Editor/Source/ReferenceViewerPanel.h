#pragma once

#include <set>
#include <vector>

#include "CoreTypes.h"
#include "Containers/String.h"

#if FRT_WITH_DEV_TOOLS
#include "Assets/AssetId.h"
#include "Assets/Browsing/AssetTile.h"
#include "Assets/Browsing/NavigationHistory.h"
#include "Assets/Browsing/ReferenceView.h"
#include "UI/Assets/AssetTileWidget.h"
#endif


namespace frt::editor
{
enum class EEditorCommand : uint8;
struct EditorContext_H;


/**
 * The reference viewer: who uses the asset in the middle, on the left, and what it uses, on the right
 * (Assets/Browsing/ReferenceView.h). It follows the selection unless it is pinned; what is selected in the viewer itself
 * changes nothing in it, and a double click there makes that asset the middle.
 */
class ReferenceViewerPanel_T
{
public:
	static constexpr const char* kName = "References";
	// Whether the editor offers the panel: its entry in the View menu, and what leads to it from elsewhere.
	static constexpr bool kbShown = FRT_WITH_DEV_TOOLS != 0;

	// Every frame, open or not.
	void Draw (const EditorContext_H& Context);
	// A command given while the panel has the focus (EditorPanels_T::Execute); one that is not the panel's does nothing.
	void Execute (EEditorCommand Command, const EditorContext_H& Context);
	// Opens the panel, or brings it to the front, with Asset in the middle, whether it is pinned or not.
	void Show (const assets::SAssetId& Asset);
	// Whether it had the keyboard's focus when it was last drawn.
	[[nodiscard]] bool HasFocus () const noexcept { return bFocused; }
	// Before the registry, the build service and the pool go (CEditor::ShutDown): nothing of the panel runs on the pool after it.
	void ShutDown ();

	bool bOpen = false;

private:
#if FRT_WITH_DEV_TOOLS
	// A side of the asset in the middle.
	struct Column_T
	{
		std::vector<assets::ReferenceLine_H> Lines;   // into Shown
		std::set<FString> Toggled;                    // the groups that the user opened or closed
		ui::AssetSelectionScope_T Scope;
		uint32 Shown = 0u;   // entries that the filter leaves, a group being one
	};


	// bFromColumns: one of the columns had the keyboard in the last frame, so that the selection may be from there.
	void Follow (const EditorContext_H& Context, bool bFromColumns);
	// The asset becomes the middle, as a step of the history.
	void SetMiddle (const assets::SAssetId& Asset);
	void GoTo (const assets::NavigationPlace_D* Place);
	void UpdateView (const EditorContext_H& Context);
	void DrawFilter (const EditorContext_H& Context);
	void DrawMiddle (const EditorContext_H& Context);
	static void DrawTitle (
		const EditorContext_H& Context,
		const char* Title,
		const std::vector<assets::ReferenceRow_D>& Rows,
		const Column_T& Column);
	void DrawColumn (const EditorContext_H& Context, const char* Id, Column_T& Column);
	void DrawLine (
		const EditorContext_H& Context,
		const assets::ReferenceLine_H& Line,
		Column_T& Column,
		bool bSelected);
	void DrawLineMenu (const EditorContext_H& Context, const assets::ReferenceRow_D& Row);
	void OpenCode (const assets::ReferenceRow_D& Row);

	assets::ReferenceView_D Shown;
	const assets::ReferenceRow_D* FocusedRow = nullptr;   // into Shown: the line that had the keyboard when it was last drawn
	assets::ReferenceFilter_D Filter;
	Column_T UsedBy;
	Column_T Uses;
	assets::AssetTile_D Tile;   // of the middle; no Name: nothing has its id
	double TileSince = 0.0;     // when it was made
	assets::SAssetId Middle;    // not valid: nothing was selected yet
	assets::NavigationHistory_T History;
	uint64 SelectionRevision = 0u;
	bool bShown = false;        // the middle was asked for: what was selected before that does not take its place
	uint64 ViewRevision = 0u;   // what Shown was made at
	uint64 CodeRevision = 0u;
	FString Problem;   // why a file of code did not open
	bool bPinned = false;
	bool bViewDirty = true;   // the middle is another one
	bool bLinesDirty = true;
	bool bColumnFocused = false;   // one of the columns had the keyboard when it was last drawn
	bool bFocusFilter = false;
	bool bFront = false;   // at the next draw
#endif
	bool bFocused = false;
};
}
