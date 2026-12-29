#pragma once

#include "CoreTypes.h"
#include "Enum.h"
#include "Input/KeyScopes.h"


namespace frt::editor
{
/**
 * Everything the user can ask the editor to do, as data. Menus, the toolbar, shortcuts and
 * scripted runs all queue the same commands, which the editor applies at the start of the next
 * frame - one path per action, and never a world swapped out halfway through a frame.
 *
 * Every command can be bound to keys by its name in the [Commands] section of the editor's
 * input config (EditorInput.h); the defaults are in Editor/Config/EditorInput.ini. Where its keys
 * reach it is GetCommandScopes' to say, not the config's.
 */
enum class EEditorCommand : uint8
{
	Play,   // enter play mode
	Stop,   // leave play mode
	TogglePlay,
	TogglePause,        // in edit mode: start the next session paused
	Step,               // one game frame, then paused
	ToggleMaximize,     // the viewport fills the editor
	ToggleFullscreen,   // the viewport fills the screen
	ExitFullscreen,     // back from fullscreen; nothing otherwise
	ToggleRenderMode,   // path traced <-> raster preview
	ResetLayout,
	Exit,
	SwitchProject,   // the project manager, in a new editor; this one closes
	Undo,            // the last change, whatever panel has the focus
	Redo,
	Save,        // the document of the panel with the focus, else the inspector's
	SaveAll,     // every document with unsaved changes
	OpenAsset,   // the picker over all assets; what is picked opens
	// Of a panel that shows assets: for what is selected in the one with the focus.
	Open,   // a folder in the browser, a table in the table editor, what the inspector takes there, all else in the browser
	Rename,
	Delete,
	Duplicate,
	Copy,               // references to the selected assets; of cells, their text
	CopyCppReference,   // the assets as C++ code names them
	Paste,
	Find,          // the panel's search field
	HistoryBack,   // what the panel showed before
	HistoryForward,
	ParentFolder,
	AddRow,
	Count
};

/**
 * Where the command's keys reach it: two commands of different panels may have the same ones. Menus and buttons give a
 * command wherever they are.
 */
[[nodiscard]] constexpr input::CommandScopeFlags_E GetCommandScopes (EEditorCommand Command) noexcept
{
	using enum input::CommandScopeFlags_E;
	switch (Command)
	{
		case EEditorCommand::ToggleMaximize:
		case EEditorCommand::ToggleRenderMode: return Viewport;
		case EEditorCommand::Open: return Browser | Tables | Lists;
		case EEditorCommand::Rename:
		case EEditorCommand::Delete:
		case EEditorCommand::Duplicate: return Browser | Tables;
		case EEditorCommand::Copy: return Browser | Tables | Inspector | Lists;
		case EEditorCommand::CopyCppReference: return Browser;
		case EEditorCommand::Paste: return Tables | Inspector;
		case EEditorCommand::Find: return Browser | Tables | Inspector | Lists;
		case EEditorCommand::HistoryBack:
		case EEditorCommand::HistoryForward: return Browser | Inspector | Lists;
		case EEditorCommand::ParentFolder: return Browser;
		case EEditorCommand::AddRow: return Tables;
		default: return Everywhere;
	}
}

// Which viewport a viewport command acts on.
enum class EViewportTarget : int8
{
	Active = -1,   // the one under the cursor, else the last one used
	Scene = 0,
	Game = 1,
};


struct SEditorCommand
{
	EEditorCommand Id = EEditorCommand::Exit;
	EViewportTarget Viewport = EViewportTarget::Active;
};
}


// Command names as the input config spells them.
FRT_DECLARE_ENUM_REFLECTION(
	frt::editor::EEditorCommand,
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Play),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Stop),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, TogglePlay),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, TogglePause),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Step),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, ToggleMaximize),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, ToggleFullscreen),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, ExitFullscreen),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, ToggleRenderMode),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, ResetLayout),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Exit),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, SwitchProject),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Undo),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Redo),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Save),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, SaveAll),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, OpenAsset),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Open),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Rename),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Delete),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Duplicate),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Copy),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, CopyCppReference),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Paste),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, Find),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, HistoryBack),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, HistoryForward),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, ParentFolder),
	FRT_ENUM_ENTRY(frt::editor::EEditorCommand, AddRow));
