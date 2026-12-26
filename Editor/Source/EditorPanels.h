#pragma once

#include "AssetProblemsPanel.h"
#include "AssetsPanel.h"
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
struct SelectionEntry_D;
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
	// A command that the editor does not run itself, at the start of a frame: it is given to the panel that has the focus.
	void Execute (EEditorCommand Command, const EditorContext_H& Context);
	/**
	 * What Enter and a double click do, in every panel: a folder is shown in the browser, a table in the table editor,
	 * anything else in the inspector. The panel comes to the front. An entry that names nothing any more does nothing.
	 */
	void OpenAsset (const assets::SelectionEntry_D& Entry);
	// The browser goes to the entry, or to the folder where it was when it is gone, and comes to the front.
	void ShowInBrowser (const assets::SelectionEntry_D& Entry);
	// Before the registry, the providers and the documents go (CEditor::ShutDown).
	void ShutDown ();

	CAssetsPanel AssetsPanel;
	ContentBrowserPanel_T ContentBrowser;
	CAssetProblemsPanel ProblemsPanel;
	CDataBrowserPanel DataBrowser;
	ReferenceViewerPanel_T ReferenceViewer;
	CInspectorPanel Inspector;
	TableEditorPanel_T TableEditor;
	ThumbnailCache_T Thumbnails;

private:
	CEngine& Engine;
};
}
