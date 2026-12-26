#include "Assets/Meta/CommandHistory.h"


#if FRT_WITH_DEV_TOOLS
// No command makes an entry yet, so there is never one to undo.
namespace frt::assets
{
void CommandHistory_T::Add (HistoryEntry_D Entry)
{
	(void)Entry;
}

void CommandHistory_T::Complete (HistoryEntry_D Entry)
{
	(void)Entry;
}

void CommandHistory_T::Remove (uint64 Ticket)
{
	(void)Ticket;
}

void CommandHistory_T::DropDocument (const SAssetId& Document)
{
	(void)Document;
}

void CommandHistory_T::Clear ()
{
	Done.clear();
	Undone.clear();
}

const HistoryEntry_D* CommandHistory_T::FindUndo () const
{
	return nullptr;
}

const HistoryEntry_D* CommandHistory_T::FindRedo () const
{
	return nullptr;
}

const HistoryEntry_D* CommandHistory_T::Find (uint64 Ticket) const
{
	(void)Ticket;
	return nullptr;
}

void CommandHistory_T::MarkUndone (std::vector<SAssetOp> RedoOps)
{
	(void)RedoOps;
}

void CommandHistory_T::MarkRedone (std::vector<SAssetOp> UndoOps)
{
	(void)UndoOps;
}
}
#endif
