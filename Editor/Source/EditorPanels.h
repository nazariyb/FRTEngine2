#pragma once

#include "AssetProblemsPanel.h"
#include "AssetsPanel.h"
#include "DataBrowserPanel.h"
#include "InspectorPanel.h"


namespace frt
{
class CEngine;
}


namespace frt::editor
{
struct EditorContext_H;


/**
 * The editor's panels about assets, in one place: the order they are drawn in, their entries in the View menu, the order
 * they shut down in. The viewports and the scene tools are the editor's own (Editor.h). The members are for the editor and
 * its scripted runs (CEditor::GetInspector and its neighbours).
 */
class EditorPanels_T
{
public:
	explicit EditorPanels_T (CEngine& Engine);

	// Each of them, every frame, shown or not: a hidden one still takes requests.
	void Draw (const EditorContext_H& Context);
	// An entry for each, inside the open View menu.
	void DrawViewMenu ();
	// Before the registry, the providers and the documents go (CEditor::ShutDown).
	void ShutDown ();

	CAssetsPanel AssetsPanel;
	CAssetProblemsPanel ProblemsPanel;
	CDataBrowserPanel DataBrowser;
	CInspectorPanel Inspector;
};
}
