#pragma once

#include <functional>
#include <vector>

#include "CoreTypes.h"
#include "Assets/AssetId.h"

#include "DialogQueue.h"


namespace frt::assets
{
class AssetCommands_T;
class CDataDocument;
class CDocumentSet;
}


namespace frt::editor
{
// Why the editor ends.
enum class ClosingKind_E : uint8
{
	None,
	Exit,
	SwitchProject,   // the project manager starts in its place
};


/**
 * What stands between the wish to close the editor and its end: one question about the unsaved documents, their save, and the
 * commands that are still at work. The window, the menu and the keys all come here (CEditor), and nothing else ends the editor.
 *
 * It ends when all that was to be saved is saved. A save that is refused brings the question back, with the reason beside the
 * file, and so does an edit after the answer, also in a file whose changes were given up: nothing is lost without a word.
 *
 * Main thread only.
 */
class EditorClosing_T
{
public:
	using Ask_T =
		std::function<void(EditorDialog_D Dialog, DialogQueue_T::Answer_T OnAnswer, DialogQueue_T::Change_T OnChanged)>;

	EditorClosing_T (const assets::CDocumentSet& InDocuments, Ask_T InAsk);

	/**
	 * Somebody wants to close. What waits for an answer or for the disk already goes on, whatever is wanted now.
	 * bAsk: there is somebody to ask. Without, the log names the documents that are lost.
	 */
	void Request (ClosingKind_E Wanted, bool bAsk);
	// Every frame, once the documents took what waited for them. What the editor has to do now, said once; None: nothing yet,
	// or nobody wants to close it.
	[[nodiscard]] ClosingKind_E Update (assets::AssetCommands_T* Commands);
	// The commands at work are all that it waits for.
	[[nodiscard]] bool IsFinishing () const noexcept { return Step == Step_E::Finishing; }
	// Not for them either, but for the operation that is writing: what has not begun is dropped, and no journal has it.
	void CloseNow () noexcept;
	// Nobody has to be asked for that any more.
	[[nodiscard]] bool IsClosingNow () const noexcept { return IsFinishing() && bCloseNow; }

private:
	enum class Step_E : uint8
	{
		None,
		Requested,
		Asking,
		Answered,   // Ticked is to be saved, Discarded is not
		Saving,
		Finishing,
	};


	// A document whose changes the user gave up, as they were then: he said nothing about one that he makes later.
	struct GivenUp_D
	{
		assets::SAssetId Id;
		uint64 LastEdit = 0u;   // CDocumentSet::GetLastEdit
		uint64 Revision = 0u;   // CDataDocument::GetRevision; 0: it still changes, by an edit that waits and was given up too
	};


	void GiveUp (const assets::SAssetId& Id);
	[[nodiscard]] bool IsGivenUp (const assets::CDataDocument& Document) const;
	// The documents with unsaved edits, and those that an edit waits for.
	[[nodiscard]] std::vector<const assets::CDataDocument*> FindUnsaved () const;
	// Asks, when there is somebody to ask and one of them has changes that he did not give up. LastSave: whose reasons are shown.
	[[nodiscard]] bool AskAboutUnsaved (const assets::AssetCommandOutcome_D& LastSave);
	void Ask (std::vector<const assets::CDataDocument*> Unsaved, const assets::AssetCommandOutcome_D& LastSave);
	void TakeAnswer (const EditorDialog_D& Dialog, uint32 Button);

	const assets::CDocumentSet& Documents;
	Ask_T AskUser;
	ClosingKind_E Kind = ClosingKind_E::None;
	Step_E Step = Step_E::None;
	bool bAskUser = false;
	bool bCloseNow = false;
	std::vector<assets::SAssetId> Listed;   // the dialog's lines
	std::vector<assets::SAssetId> Ticked;
	std::vector<GivenUp_D> Discarded;
	uint64 SaveTicket = 0u;
};
}
