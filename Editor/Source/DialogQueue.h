#pragma once

#include <deque>
#include <functional>
#include <vector>

#include "CoreTypes.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Containers/String.h"


namespace frt::editor
{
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
 * The dialogs that were asked for, of which the first is shown: a title, a text, a list with ticks, notes, and buttons. It
 * knows nothing of the commands (EditorDialogs_T) nor of the editor.
 *
 * Esc presses the last button, Enter the one with the focus: at first the first one that can be pressed, or the last where
 * the first one deletes something or throws it away.
 *
 * Main thread only.
 */
class DialogQueue_T
{
public:
	using Answer_T = std::function<void(const EditorDialog_D& Dialog, uint32 Button)>;
	using Change_T = std::function<void(EditorDialog_D& Dialog)>;

	// EditorDialogs_T::Ask and Answer.
	void Ask (EditorDialog_D Dialog, Answer_T OnAnswer, Change_T OnChanged = {});
	void Answer (DialogAnswer_D NextAnswer);
	// Whether an answer waits for a dialog.
	[[nodiscard]] bool HasAnswer () const noexcept { return !Answers.empty(); }
	[[nodiscard]] bool IsOpen () const noexcept { return !Questions.empty(); }
	// Every frame. bUnattended: nobody can press a button, so the first dialog is drawn and takes the answer that was given for
	// it, or its last button.
	void Draw (bool bUnattended);
	// Answers none.
	void Clear ();

private:
	struct Question_D
	{
		EditorDialog_D Dialog;
		Answer_T OnAnswer;
		Change_T OnChanged;
		uint32 DrawnFrames = 0u;
	};


	// The place of the button that was pressed, or Buttons.size().
	static uint32 DrawDialog (Question_D& Question);
	static uint32 TakeAnswer (Question_D& Question, const DialogAnswer_D& Answer);

	std::deque<Question_D> Questions;   // the first is shown
	std::deque<DialogAnswer_D> Answers;
};
}
