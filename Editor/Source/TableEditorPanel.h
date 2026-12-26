#pragma once

#include "CoreTypes.h"


namespace frt::assets
{
struct SelectionEntry_D;
}


namespace frt::editor
{
enum class EEditorCommand : uint8;
struct EditorContext_H;


/**
 * The table editor: the rows and fields of one data table as a grid in which cells are edited. One window, for the table
 * that was opened last; it does not follow the selection.
 */
class TableEditorPanel_T
{
public:
	static constexpr const char* kName = "Table editor";
	// Behind the file's name in the window's title: ImGui, and a saved layout, know the window by it.
	static constexpr const char* kWindowId = "###TableEditor";
	// Whether the editor offers the panel: its entry in the View menu, and what leads to it from elsewhere.
	static constexpr bool kbShown = false;

	// Every frame, open or not.
	void Draw (const EditorContext_H& Context);
	// A command given while the panel has the focus (EditorPanels_T::Execute); one that is not the panel's does nothing.
	void Execute (EEditorCommand Command, const EditorContext_H& Context);
	// Whether it had the keyboard's focus when it was last drawn.
	[[nodiscard]] bool HasFocus () const noexcept { return bFocused; }
	// Shows the table that Entry names, by its own id or by that of one of its rows, and comes to the front.
	void Open (const assets::SelectionEntry_D& Entry);
	// Before the registry, the build service and the pool go (CEditor::ShutDown): nothing of the panel runs on the pool after it.
	void ShutDown ();

	bool bOpen = false;

private:
	bool bFocused = false;
};
}
