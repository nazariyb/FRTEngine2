#pragma once

#include <functional>
#include <vector>

#include "CoreTypes.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Containers/String.h"


namespace frt::editor
{
struct EditorContext_H;


// A button of a dialog: it ends the dialog.
struct DialogButton_D
{
	FString Label;
	FString Refusal;          // why it cannot be pressed now, its tooltip; empty: it can
	bool bDiscards = false;   // it deletes something or throws it away: the focus starts on the last button then

	[[nodiscard]] bool operator== (const DialogButton_D&) const = default;
};


// What a dialog shows, from top to bottom, and what the user made of its list.
struct EditorDialog_D
{
	FString Title;                             // the command, or a question
	FString Text;                              // above the list; empty: none
	std::vector<assets::PlanChoice_D> Lines;   // the list, which scrolls when it is long
	bool bTicks = false;                       // each line has a tick, PlanChoice_D::bSelected
	std::vector<FString> Notes;                // below the list
	std::vector<DialogButton_D> Buttons;       // from left to right; the last one is Cancel or Close, which Esc presses too

	[[nodiscard]] bool operator== (const EditorDialog_D&) const = default;
};


// How a scripted run answers a dialog, as data.
struct DialogAnswer_D
{
	FString Button;                            // the label of the one that is pressed
	std::vector<assets::PlanChoice_D> Lines;   // by Subject, the lines that are changed first: their tick and their Proposed

	[[nodiscard]] bool operator== (const DialogAnswer_D&) const = default;
};


/**
 * The editor's dialogs. A dialog is a command's plan with buttons (Assets/Meta/AssetCommandRunner.h): it shows what a person
 * has to know or to decide before the command runs, and a button submits it. At most one is shown; what comes while it is
 * waits for its end. It is modal to the editor, which draws on behind it: a game that plays goes on, and gets no input.
 *
 * A scripted run has nobody to answer: a dialog takes the answer that a step gave beforehand (Answer), is drawn once and
 * ends. One without an answer is cancelled, and the log says so.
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
	// "Open an asset": the picker over all assets. The one that is picked goes to EditorPanels_T::OpenAsset or ShowInBrowser.
	void PickAssetToOpen ();
	/**
	 * A dialog that no command's plan makes, such as the one before the editor closes with unsaved work. OnAnswer gets it as
	 * the user left it, with the place of the pressed button among its Buttons. OnChanged, when there is one, is called before
	 * the dialog is first drawn and after each change of a tick, and may rewrite its texts and buttons.
	 */
	void Ask (
		EditorDialog_D Dialog,
		std::function<void(const EditorDialog_D& Dialog, uint32 Button)> OnAnswer,
		std::function<void(EditorDialog_D& Dialog)> OnChanged = {});
	// The answer of the next dialog that has none, in the order of the calls. For scripted runs.
	void Answer (DialogAnswer_D NextAnswer);
	// One is shown or waits: it has all keys.
	[[nodiscard]] bool IsOpen () const noexcept;

	// Every frame, after the panels.
	void Draw (const EditorContext_H& Context);
	// Drops the dialog that is shown and what waits, answering none. Before the registry and the commands go.
	void ShutDown ();
};
}
