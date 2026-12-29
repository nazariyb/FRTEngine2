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
	/**
	 * Every frame, after the panels and before the dialogs. A window that appears takes the focus, and the tab bars follow the
	 * focus: in the first frame every panel appears, and the last one drawn would hide the tab that was in front. So a saved
	 * layout starts without a focus, and one that is built, at the start or anew, with the Scene view's.
	 */
	void SettleFocus ();

	void RequestReset () { bResetRequested = true; }

private:
	static void BuildDefault (ImGuiID DockSpace);
	// Docks each of the asset panels that the saved layout does not know.
	static void AddNewPanels ();

	bool bResetRequested = false;
	bool bPanelsAdded = false;   // once a run: a layout is read once
	bool bBuilt = false;         // in this frame
	bool bAppearing = true;      // the panels do so in this frame
};


/**
 * Before a command brings the panel of that name to the front. ImGui gives a window the keyboard back on the item that was
 * used last in it, also after hours behind another tab: one Enter too many would press that, and it may be [Undo]. After this
 * the keyboard is on nothing there, until an arrow or Tab moves it or the panel chooses an item.
 */
void ForgetLastUsedItem (const char* Panel);
}
