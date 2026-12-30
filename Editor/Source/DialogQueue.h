#pragma once

#include <deque>
#include <functional>
#include <optional>
#include <vector>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Containers/String.h"
#include "UI/Assets/AssetPicker.h"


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


// What a line of the list says and asks beside its subject. One of Options is chosen, in a menu (bMenu) or by a round button.
struct DialogLineChoice_D
{
	FString Text;
	std::vector<FString> Options;   // empty: there is nothing to choose
	uint32 Chosen = ~0u;            // a place in Options; past its end: nothing yet
	bool bMenu = false;
	bool bGrey = false;   // it cannot be ticked, and the line's Refusal says why in its tooltip
	FString Label;        // stands in place of the subject and of what is proposed; empty: both stand there

	[[nodiscard]] bool operator== (const DialogLineChoice_D&) const = default;
};


struct DialogListLine_D
{
	FString Subject;
	FString Where;   // empty: Subject has the whole line

	[[nodiscard]] bool operator== (const DialogListLine_D&) const = default;
};


// A list that only tells something, below its text.
struct DialogList_D
{
	FString Text;
	std::vector<DialogListLine_D> Lines;

	[[nodiscard]] bool operator== (const DialogList_D&) const = default;
};


// "Duplicate /Project/Props as [ Props_1 ]"
struct DialogName_D
{
	FString Before;
	FString Value;
	FString Refusal;   // why Value cannot be it, below the field; empty: it can

	[[nodiscard]] bool operator== (const DialogName_D&) const = default;
};


// "[ ] Replace with: [ pick an asset ]"
struct DialogPick_D
{
	FString Before;
	bool bTick = true;   // only with its tick set does it count
	bool bTicked = false;
	bool bAbove = false;   // it stands above the text, as its beginning
	assets::PickerRequest_D Request;
	assets::SAssetId Picked;
	FString PickedText;   // its name
	FString Refusal;      // why Picked cannot be it any more; empty: it can

	[[nodiscard]] bool operator== (const DialogPick_D&) const = default;
};


// "Delimiter [ ; v ]"
struct DialogMenu_D
{
	FString Label;
	std::vector<FString> Options;
	uint32 Chosen = 0u;

	[[nodiscard]] bool operator== (const DialogMenu_D&) const = default;
};


struct DialogCheck_D
{
	FString Label;
	bool bSet = false;

	[[nodiscard]] bool operator== (const DialogCheck_D&) const = default;
};


enum class DialogRowState_E : uint8
{
	New,
	Changed,
	Missing
};


// Old and new values, side by side: a row has as many cells as there are columns.
struct DialogTable_D
{
	struct Cell_D
	{
		FString Value;
		std::optional<FString> Old;   // what it replaces

		[[nodiscard]] bool operator== (const Cell_D&) const = default;
	};


	struct Row_D
	{
		FString Name;
		DialogRowState_E State = DialogRowState_E::Changed;
		std::vector<Cell_D> Cells;

		[[nodiscard]] bool operator== (const Row_D&) const = default;
	};


	std::vector<FString> Columns;
	std::vector<Row_D> Rows;

	[[nodiscard]] bool operator== (const DialogTable_D&) const = default;
};


/**
 * What a dialog shows, from top to bottom, and what the user made of it: Name, Pick with bAbove, Text, Menus, Lines, Lists,
 * Table, Pick, Check, Notes, Refusals, Buttons. What is empty takes no place.
 */
struct EditorDialog_D
{
	FString Title;                             // the command, or a question
	FString Text;                              // above the list; empty: none
	std::vector<assets::PlanChoice_D> Lines;   // the list, which scrolls when it is long
	bool bTicks = false;                       // each line has a tick, PlanChoice_D::bSelected
	std::vector<FString> Notes;                // below the list
	std::vector<DialogButton_D> Buttons;       // from left to right; the last one is Cancel or Close, which Esc presses too
	std::vector<DialogLineChoice_D> Choices;   // one for each of Lines, or none
	std::vector<DialogList_D> Lists;
	std::optional<DialogName_D> Name;
	std::optional<DialogPick_D> Pick;
	std::vector<DialogMenu_D> Menus;
	std::optional<DialogTable_D> Table;
	std::optional<DialogCheck_D> Check;
	std::vector<FString> Refusals;   // why what the dialog is about cannot be done as it is, in red
	// What it says is being found out: only the last button can be pressed, and a scripted answer waits. In a dialog that begins
	// so nothing has the keyboard before this ends, since a key was meant for the question and is no answer yet. Esc is the last
	// button's all the same.
	bool bBusy = false;
	// It has nothing to ask yet, and nothing has the keyboard either.
	bool bWaits = false;

	[[nodiscard]] bool operator== (const EditorDialog_D&) const = default;
};


// How a scripted run answers a dialog, as data: what is changed in it first, then the button.
struct DialogAnswer_D
{
	FString Button;   // the label of the one that is pressed
	// By Subject, the lines that are changed first: their tick and their Proposed. Where a line has Options, Proposed names
	// the one that is chosen.
	std::vector<assets::PlanChoice_D> Lines;
	std::optional<FString> Name;              // DialogName_D::Value
	std::optional<assets::SAssetId> Picked;   // DialogPick_D::Picked, with its tick
	std::vector<DialogMenu_D> Menus;          // by Label, their Chosen
	std::optional<bool> Check;

	[[nodiscard]] bool operator== (const DialogAnswer_D&) const = default;
};


/**
 * The dialogs that were asked for, of which the first is shown: a title, a text, a list with ticks, notes, buttons, and what
 * else EditorDialog_D has. It knows nothing of the commands (CommandDialogs_T) nor of the editor.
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

	// EditorDialogs_T::Ask and Answer. The dialog's number, for Find and Drop.
	uint64 Ask (EditorDialog_D Dialog, Answer_T OnAnswer, Change_T OnChanged = {});
	void Answer (DialogAnswer_D NextAnswer);
	// Whether an answer waits for a dialog.
	[[nodiscard]] bool HasAnswer () const noexcept { return !Answers.empty(); }
	// The next answer, for a question that is not asked here; nullopt: there is none.
	std::optional<DialogAnswer_D> TakeAnswer ();
	[[nodiscard]] bool IsOpen () const noexcept { return !Questions.empty(); }
	// The dialog of that number, shown or waiting, to be rewritten; null: it was answered.
	[[nodiscard]] EditorDialog_D* Find (uint64 Number) noexcept;
	// Takes it away unanswered.
	void Drop (uint64 Number);
	// Every frame. bUnattended: nobody can press a button, so the first dialog is drawn and takes the answer that was given for
	// it, or its last button. PickerHost: what a Pick is picked from.
	void Draw (bool bUnattended, const ui::AssetPickerHost_H& PickerHost = {});
	// Answers none.
	void Clear ();

private:
	struct Question_D
	{
		uint64 Number = 0u;
		EditorDialog_D Dialog;
		Answer_T OnAnswer;
		Change_T OnChanged;
		uint32 DrawnFrames = 0u;
		bool bAwaitsReady = true;              // nothing has the keyboard yet: EditorDialog_D::bBusy
		bool bCovered = false;                 // of the last frame: a menu or the picker was open over it, and Esc is that one's
		float FixedHeight = 0.0f;              // of the last frame: of the window without what scrolls in it
		std::optional<DialogAnswer_D> Taken;   // the scripted answer, whose changes were made
	};


	// The place of the button that was pressed, or Buttons.size().
	uint32 DrawDialog (Question_D& Question, const ui::AssetPickerHost_H& PickerHost);
	bool DrawPick (DialogPick_D& Pick, const ui::AssetPickerHost_H& PickerHost);
	static void MakeChanges (
		Question_D& Question,
		const DialogAnswer_D& Answer,
		const ui::AssetPickerHost_H& PickerHost);
	uint32 AnswerUnattended (Question_D& Question, const ui::AssetPickerHost_H& PickerHost);

	std::deque<Question_D> Questions;   // the first is shown
	std::deque<DialogAnswer_D> Answers;
	ui::AssetPicker_T Picker;   // of the one that is shown
	uint64 LastNumber = 0u;
};
}
