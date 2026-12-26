#pragma once

#include <deque>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Meta/OpJournal.h"
#include "Containers/String.h"


/**
 * The undo history of the asset commands (design §12.6), one for the project and the session, last in, first out. The runner
 * holds it (AssetCommandRunner.h); it does no work of its own and touches no file and no document. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
// The oldest entry goes when one more is made. Its documents keep their steps, and its kept files are no longer needed.
inline constexpr uint32 kMaxHistoryEntries = 1000u;


// What one command did, as undo and redo need it.
struct HistoryEntry_D
{
	uint64 Ticket = 0u;   // the command's (AssetCommands_T::Submit), which names the entry
	FString Text;         // "Move 3 assets": what stands after "Undo" and "Redo"
	// The command has not ended. Its entry has its place from Submit on, so that an undo never takes the one before it.
	bool bPending = false;
	// The open documents it edited, by their main asset, each with one step on its own stack (CDataDocument), where the
	// edits themselves are kept.
	std::vector<SAssetId> Documents;
	// The file operations that take the entry back, in the order to run them (the command's own last one first). In an
	// undone entry, those that make it again.
	std::vector<SAssetOp> Ops;
	std::vector<SelectionEntry_D> SelectionBefore;
	std::vector<SelectionEntry_D> SelectionAfter;
};


class FRT_CORE_API CommandHistory_T
{
public:
	// A new entry, the last. What was undone stays to be done again until the command has ended well (Complete).
	void Add (HistoryEntry_D Entry);
	// The command behind Entry.Ticket has ended well: its entry gets Entry's contents in its old place, not pending any more,
	// and what was undone goes. Nothing when the entry is not there.
	void Complete (HistoryEntry_D Entry);
	// A command that wrote nothing, an entry that went stale, an operation that was abandoned.
	void Remove (uint64 Ticket);
	// A document was reverted or closed: its part of every entry goes, and an entry with nothing left goes with it.
	void DropDocument (const SAssetId& Document);
	void Clear ();

	// What Undo takes next, pending or not; null: nothing. The pointer holds until the history changes.
	[[nodiscard]] const HistoryEntry_D* FindUndo () const;
	[[nodiscard]] const HistoryEntry_D* FindRedo () const;
	// The entry of Ticket, done or undone; null: gone.
	[[nodiscard]] const HistoryEntry_D* Find (uint64 Ticket) const;
	// The last entry was undone (or the last undone one done again): it goes over to the other side with the operations that
	// turn it round once more.
	void MarkUndone (std::vector<SAssetOp> RedoOps);
	void MarkRedone (std::vector<SAssetOp> UndoOps);

private:
	std::deque<HistoryEntry_D> Done;      // the newest last
	std::vector<HistoryEntry_D> Undone;   // the next to do again last
};
}
#endif
