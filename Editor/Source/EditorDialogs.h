#pragma once

#include "CoreTypes.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "UI/Assets/AssetPicker.h"

#include "CommandDialogs.h"
#include "DialogQueue.h"


namespace frt::editor
{
struct EditorContext_H;


/**
 * The editor's dialogs. A dialog is a command's plan with buttons (Assets/Meta/AssetCommandRunner.h): it shows what a person
 * has to know or to decide before the command runs, and a button submits it. At most one is shown; what comes while it is
 * waits for its end. It is modal to the editor, which draws on behind it: a game that plays goes on, and gets no input.
 *
 * A scripted run has nobody to answer: a dialog is drawn for two frames, of which the first only measures it, takes the
 * answer that a step gave beforehand (Answer) and ends. One without an answer is cancelled, and the log says so.
 *
 * Main thread only.
 */
class EditorDialogs_T
{
public:
	/**
	 * The one way to a dialog, and the way of every command that may ask something: Command is planned, its dialog drawn, the
	 * ticks, names and choices written back into the command's items and options, and the command submitted. A plan that asks
	 * nothing is submitted at once.
	 */
	void Open (assets::SAssetCommand Command);
	/**
	 * "Open an asset": the picker over all assets. The one that is picked goes to EditorPanels_T::OpenAsset or ShowInBrowser. A
	 * scripted run answers it with Picked and the button "Open" or "Show in browser".
	 */
	void PickAssetToOpen ();
	/**
	 * A dialog that no command's plan makes, such as the one before the editor closes with unsaved work. OnAnswer gets it as
	 * the user left it, with the place of the pressed button among its Buttons. OnChanged, when there is one, is called before
	 * the dialog is first drawn and after each change of a tick, and may rewrite its texts and buttons.
	 */
	void Ask (EditorDialog_D Dialog, DialogQueue_T::Answer_T OnAnswer, DialogQueue_T::Change_T OnChanged = {});
	// The answer of the next dialog that has none, in the order of the calls. For scripted runs.
	void Answer (DialogAnswer_D NextAnswer);
	// Whether an answer waits for a dialog. What a scripted run asks only when it is answered looks here first.
	[[nodiscard]] bool HasAnswer () const noexcept { return Questions.HasAnswer(); }
	// In a scripted run: whether the dialogs wait for keys and the mouse, as anybody's do, and take no answers.
	void SetAttended (bool bInAttended) noexcept { bAttended = bInAttended; }
	// For the steps of a scripted run: the window that Ctrl+T opens.
	[[nodiscard]] const ui::AssetPicker_T& GetAssetToOpen () const noexcept { return AssetToOpen; }
	// One is shown or waits: it has all keys.
	[[nodiscard]] bool IsOpen () const noexcept { return Questions.IsOpen() || AssetToOpen.IsOpen(); }
	// Whether a command that came through Open is not submitted or given up yet, asked about or still being planned.
	[[nodiscard]] bool IsWorking () const noexcept { return Commands.IsWorking(); }

	// Every frame, after the panels.
	void Draw (const EditorContext_H& Context);
	// Drops the dialog that is shown and what waits, answering none. Before the registry and the commands go.
	void ShutDown ();

private:
	void DrawAssetToOpen (const EditorContext_H& Context, const ui::AssetPickerHost_H& PickerHost, bool bUnattended);

	DialogQueue_T Questions;
	CommandDialogs_T Commands;
	ui::AssetPicker_T AssetToOpen;
	bool bAttended = false;
};
}
