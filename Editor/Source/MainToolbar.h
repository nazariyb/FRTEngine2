#pragma once

#include <functional>
#include <optional>

#include "CoreTypes.h"
#include "Containers/StringView.h"

#include "EditorCommands.h"


namespace frt::editor
{
// What the toolbar shows this frame. The texts are views of the editor's own strings, which
// outlive the frame.
struct SToolbarState
{
	bool bPlaying = false;
	bool bCanPlay = true;       // a game is loaded
	bool bPaused = false;       // in edit mode: the next session starts paused
	double PlaySeconds = 0.0;   // the session's game time
	uint64 PlayFrames = 0u;     // ... and simulated frames
	FStringView Message;        // a notice to show, or empty
	bool bMessageIsError = false;
	// Shortcut texts for the tooltips (empty when unbound).
	FStringView PlayShortcut;
	FStringView PauseShortcut;
	FStringView StepShortcut;
};


/**
 * Unity's toolbar: Play, Pause and Step centred under the main menu, the play state on the
 * right, on the left the line about the asset commands (CommandLine_T): DrawLine gets the width
 * there is for it. Every frame, after the main menu bar and before the dock space, whose work
 * area it takes its row from. Returns the command a click asked for.
 */
std::optional<EEditorCommand> DrawMainToolbar (
	const SToolbarState& State,
	const std::function<void(float Width)>& DrawLine);
}
