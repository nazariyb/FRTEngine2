#pragma once

#include "imgui.h"


namespace frt::editor
{
/**
 * The editor's dock space: one dock tree over the window's work area (below the main menu and
 * the toolbar), which ImGui saves with the layout. The default arrangement is Unity's: Scene and
 * Game tabbed in the centre, tools and the inspector on the right, stats and the panels about assets
 * along the bottom. It is built when no saved layout exists and on Reset Layout. A layout that was
 * saved before one of these panels existed gets it as a tab beside the Asset problems panel.
 */
class CEditorLayout
{
public:
	// Every frame, after the main menu bar and the toolbar (which shrink the work area) and
	// before any panel. True on a frame the default layout was (re)built.
	bool Draw ();

	void RequestReset () { bResetRequested = true; }

private:
	static void BuildDefault (ImGuiID DockSpace);
	// Docks each of the asset panels that the saved layout does not know.
	static void AddNewPanels ();

	bool bResetRequested = false;
	bool bPanelsAdded = false;   // once a run: a layout is read once
};
}
