#pragma once

#include "CoreTypes.h"


namespace frt::editor
{
enum class EEditorCommand : uint8;
struct EditorContext_H;


/**
 * The reference viewer: who uses the selected asset, on the left, and what it uses, on the right. It follows the selection
 * unless it is pinned.
 */
class ReferenceViewerPanel_T
{
public:
	static constexpr const char* kName = "References";
	// Whether the editor offers the panel: its entry in the View menu, and what leads to it from elsewhere.
	static constexpr bool kbShown = false;

	// Every frame, open or not.
	void Draw (const EditorContext_H& Context);
	// A command given while the panel has the focus (EditorPanels_T::Execute); one that is not the panel's does nothing.
	void Execute (EEditorCommand Command, const EditorContext_H& Context);
	// Whether it had the keyboard's focus when it was last drawn.
	[[nodiscard]] bool HasFocus () const noexcept { return bFocused; }
	// Before the registry, the build service and the pool go (CEditor::ShutDown): nothing of the panel runs on the pool after it.
	void ShutDown ();

	bool bOpen = false;

private:
	bool bFocused = false;
};
}
