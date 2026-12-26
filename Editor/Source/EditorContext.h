#pragma once


namespace frt
{
class CEngine;
}


namespace frt::assets
{
class CDocumentSet;
}


namespace frt::editor
{
/**
 * What the editor hands every panel's Draw: the parts of the editor that a panel works with, instead of the editor. Made by
 * CEditor::Run for the frame it is drawn in, on the main thread; a panel keeps none of it.
 */
struct EditorContext_H
{
	CEngine& Engine;
	assets::CDocumentSet& Documents;   // the open data documents, which the inspector edits
};
}
