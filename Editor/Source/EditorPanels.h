#pragma once

#include "Input/KeyScopes.h"

#include "AssetProblemsPanel.h"
#include "ContentBrowserPanel.h"
#include "DataBrowserPanel.h"
#include "InspectorPanel.h"
#include "ReferenceViewerPanel.h"
#include "TableEditorPanel.h"
#include "ThumbnailCache.h"


namespace frt
{
class CEngine;
}


namespace frt::assets
{
class CRegistryView;
struct EditorAssetState_D;
struct SelectionEntry_D;
struct SRecordId;
}


namespace frt::editor
{
enum class EEditorCommand : uint8;
struct EditorContext_H;


/**
 * The editor's panels about assets, in one place: the order they are drawn in, their entries in the View menu, the order
 * they shut down in, who gets a command, and the way from one to another. The viewports and the scene tools are the editor's
 * own (Editor.h). The members are for the editor and its scripted runs (CEditor::GetInspector and its neighbours).
 */
class EditorPanels_T
{
public:
	explicit EditorPanels_T (CEngine& InEngine);

	// Each of them, every frame, shown or not: a hidden one still takes requests.
	void Draw (const EditorContext_H& Context);
	// An entry for each that is shown (kbShown), inside the open View menu.
	void DrawViewMenu ();
	// A command that the editor does not run itself, at the start of a frame: it is given to the panel with the focus.
	void Execute (EEditorCommand Command, const EditorContext_H& Context);
	/**
	 * Where the keys of the panel with the focus are looked up, as the panels were last drawn; None: it is not one of these.
	 * A panel keeps its commands while a menu, the toolbar or a dialog has the focus, which act for it.
	 */
	[[nodiscard]] input::CommandScopeFlags_E GetFocusedScope () const noexcept;
	// Whether a panel that is not one of these has the focus now, a viewport or a tool of the scene, or nothing has it.
	[[nodiscard]] bool IsOtherPanelFocused () const noexcept { return bOtherFocused; }
	// Opens and closes each as the state says; one that it does not name is left as it is.
	void Restore (const assets::EditorAssetState_D& State);
	// Writes down which are open. What the state says of a panel that is not shown here stays.
	void Remember (assets::EditorAssetState_D& State);
	/**
	 * What Enter and a double click do, in every panel: a table is shown in the table editor, what the inspector takes in the
	 * inspector, and a folder and everything else (a texture, a model, a part of one) in the browser, selected. The panel comes
	 * to the front. An entry that names nothing any more does nothing.
	 */
	void OpenAsset (const assets::SelectionEntry_D& Entry);
	// Whether OpenAsset has another panel for it than the browser.
	[[nodiscard]] static bool HasPanel (const assets::CRegistryView& View, assets::SRecordId Record);
	// The browser goes to the entry, or to the folder where it was when it is gone, and comes to the front.
	void ShowInBrowser (const assets::SelectionEntry_D& Entry);
	// Before the registry, the providers and the documents go (CEditor::ShutDown).
	void ShutDown ();

	ContentBrowserPanel_T ContentBrowser;
	CAssetProblemsPanel ProblemsPanel;
	CDataBrowserPanel DataBrowser;
	ReferenceViewerPanel_T ReferenceViewer;
	CInspectorPanel Inspector;
	TableEditorPanel_T TableEditor;
	ThumbnailCache_T Thumbnails;

private:
	enum class PanelFocus_E : uint8
	{
		None,   // none had it yet
		Other,
		ContentBrowser,
		Problems,
		DataBrowser,
		ReferenceViewer,
		Inspector,
		TableEditor,
	};

	void UpdateFocus ();
	// Each that is shown, in the order of the View menu: Visit(const char* Name, bool& bOpen).
	template <typename TVisitor>
	void ForEachShown (TVisitor&& Visit);

	CEngine& Engine;
	PanelFocus_E Focused = PanelFocus_E::None;
	bool bOtherFocused = false;
};
}
