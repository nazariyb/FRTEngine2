#pragma once

#include <memory>


namespace frt
{
class CEngine;
struct DroppedFiles_D;
}


namespace frt::assets
{
class AssetCommands_T;
class AssetSelection_T;
class CDocumentSet;
class CodeUses_T;
class CRegistryView;
class VcsStatusTable_T;
struct EditorAssetState_D;
struct SAssetId;
}


namespace frt::editor
{
class CEditorInput;
class CommandLine_T;
class EditorDialogs_T;
class EditorPanels_T;


/**
 * What the editor hands every panel: the parts that a panel works with, instead of the editor itself. CEditor::MakeContext
 * makes one for the drawing of a frame, and one for each command that a panel runs, on the main thread. A panel keeps none
 * of it from one call to the next.
 *
 * What a pointer names is not there in every run: without a project's asset registry ([Assets] Registry=0) all of them are
 * null.
 */
struct EditorContext_H
{
	CEngine& Engine;
	const CEditorInput& Input;             // the keys of the commands, for menus and tooltips
	EditorPanels_T& Panels;                // OpenAsset and ShowInBrowser, the one way from a panel to another
	EditorDialogs_T& Dialogs;              // every command that may ask something goes through its Open
	assets::AssetSelection_T& Selection;   // what is selected, the same in all panels
	assets::CDocumentSet& Documents;       // the open documents
	/**
	 * The document that Save is for: that of the panel with the focus. The panels set it as they are drawn: the inspector
	 * always, for whatever panel has no document of its own, and one that has puts its own there after it while it has the
	 * focus. Invalid: there is none.
	 */
	assets::SAssetId& FocusedDocument;
	// What the panels remember of the user from one run to the next, which each reads and writes as it likes: the file follows
	// (EditorAssetStateFile_T). A scripted run starts with the defaults and leaves nothing behind.
	assets::EditorAssetState_D& State;
	// The line about the commands at work. The toolbar has it, and a panel may draw it in a place of its own as well.
	CommandLine_T& Line;
	// The registry as it was when the context was made: the same one for everything that is drawn in the frame.
	std::shared_ptr<const assets::CRegistryView> View;
	assets::AssetCommands_T* Commands = nullptr;
	const assets::VcsStatusTable_T* VcsStatus = nullptr;
	const assets::CodeUses_T* CodeUses = nullptr;
	// Files that were dropped on the window since the last frame, for the panel under their point; null: none. Windows gives
	// none while no panel takes files.
	const DroppedFiles_D* DroppedFiles = nullptr;
};
}
