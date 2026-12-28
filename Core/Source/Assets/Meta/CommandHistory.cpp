#include "Assets/Meta/CommandHistory.h"

#include <algorithm>
#include <iterator>
#include <utility>


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
void CommandHistory_T::Add (HistoryEntry_D Entry)
{
	Done.push_back(std::move(Entry));
	if (Done.size() > kMaxHistoryEntries)
	{
		Done.pop_front();
	}
}

void CommandHistory_T::Complete (HistoryEntry_D Entry)
{
	const auto found = std::ranges::find(Done, Entry.Ticket, &HistoryEntry_D::Ticket);
	if (found == Done.end())
	{
		return;
	}
	*found = std::move(Entry);
	found->bPending = false;
	found->bUnfinished = false;
	// What was undone after it was submitted can be done again.
	std::erase_if(Undone, [found] (const HistoryEntry_D& Other) { return Other.Ticket < found->Ticket; });
}

void CommandHistory_T::Remove (uint64 Ticket)
{
	const auto isIt = [Ticket] (const HistoryEntry_D& Entry) { return Entry.Ticket == Ticket; };
	std::erase_if(Done, isIt);
	std::erase_if(Undone, isIt);
}

void CommandHistory_T::DropDocument (const SAssetId& Document)
{
	const auto drop = [&Document] (HistoryEntry_D& Entry)
	{
		const size_t steps =
			std::erase_if(Entry.Documents, [&Document] (const SAssetId& Id) { return Id.Guid == Document.Guid; });
		// A pending entry says what it did when it ends.
		return steps != 0u && Entry.Documents.empty() && Entry.Ops.empty() && !Entry.bPending;
	};
	std::erase_if(Done, drop);
	std::erase_if(Undone, drop);
}

void CommandHistory_T::Clear ()
{
	Done.clear();
	Undone.clear();
}

const HistoryEntry_D* CommandHistory_T::FindUndo () const
{
	return Done.empty() ? nullptr : &Done.back();
}

const HistoryEntry_D* CommandHistory_T::FindRedo () const
{
	return Undone.empty() ? nullptr : &Undone.back();
}

const HistoryEntry_D* CommandHistory_T::Find (uint64 Ticket) const
{
	return const_cast<CommandHistory_T*>(this)->FindEntry(Ticket);
}

HistoryEntry_D* CommandHistory_T::FindEntry (uint64 Ticket)
{
	if (const auto done = std::ranges::find(Done, Ticket, &HistoryEntry_D::Ticket); done != Done.end())
	{
		return &*done;
	}
	const auto undone = std::ranges::find(Undone, Ticket, &HistoryEntry_D::Ticket);
	return undone != Undone.end() ? &*undone : nullptr;
}

bool CommandHistory_T::IsDone (uint64 Ticket) const
{
	return std::ranges::find(Done, Ticket, &HistoryEntry_D::Ticket) != Done.end();
}

std::vector<uint64> CommandHistory_T::GetDone () const
{
	std::vector<uint64> tickets;
	std::ranges::transform(Done, std::back_inserter(tickets), &HistoryEntry_D::Ticket);
	return tickets;
}

std::vector<uint64> CommandHistory_T::GetUndone () const
{
	std::vector<uint64> tickets;
	std::ranges::transform(Undone, std::back_inserter(tickets), &HistoryEntry_D::Ticket);
	return tickets;
}

void CommandHistory_T::SetUnfinished (uint64 Ticket, bool bUnfinished)
{
	if (HistoryEntry_D* const entry = FindEntry(Ticket))
	{
		entry->bUnfinished = bUnfinished;
	}
}

void CommandHistory_T::MarkUndone (uint64 Ticket, std::vector<SAssetOp> RedoOps)
{
	const auto found = std::ranges::find(Done, Ticket, &HistoryEntry_D::Ticket);
	if (found == Done.end())
	{
		return;
	}
	HistoryEntry_D entry = std::move(*found);
	Done.erase(found);
	entry.Ops = std::move(RedoOps);
	entry.bUnfinished = false;
	Undone.push_back(std::move(entry));
}

void CommandHistory_T::MarkRedone (uint64 Ticket, std::vector<SAssetOp> UndoOps)
{
	const auto found = std::ranges::find(Undone, Ticket, &HistoryEntry_D::Ticket);
	if (found == Undone.end())
	{
		return;
	}
	HistoryEntry_D entry = std::move(*found);
	Undone.erase(found);
	entry.Ops = std::move(UndoOps);
	entry.bUnfinished = false;
	const auto place = std::ranges::upper_bound(Done, Ticket, {}, &HistoryEntry_D::Ticket);
	Done.insert(place, std::move(entry));
}
}
#endif
