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
 * The Content Browser: the mounts' folders as a tree, and the folders and assets of the one that is shown as tiles or as a
 * list. A search field finds assets in that folder and below. Files are created, imported, moved, renamed and deleted here.
 */
class ContentBrowserPanel_T
{
public:
	static constexpr const char* kName = "Content Browser";
	// Whether the editor offers the panel: its entry in the View menu, and what leads to it from elsewhere.
	static constexpr bool kbShown = false;

	// Every frame, open or not.
	void Draw (const EditorContext_H& Context);
	// A command given while the panel has the focus (EditorPanels_T::Execute); one that is not the panel's does nothing.
	void Execute (EEditorCommand Command, const EditorContext_H& Context);
	// Whether it had the keyboard's focus when it was last drawn.
	[[nodiscard]] bool HasFocus () const noexcept { return bFocused; }
	// Goes to the folder of Entry, or into it when it is a folder, selects it, and comes to the front.
	void Show (const assets::SelectionEntry_D& Entry);
	// Before the registry, the build service and the pool go (CEditor::ShutDown): nothing of the panel runs on the pool after it.
	void ShutDown ();

	bool bOpen = false;

private:
	bool bFocused = false;
};
}
