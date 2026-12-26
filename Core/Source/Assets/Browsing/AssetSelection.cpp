#include "Assets/Browsing/AssetSelection.h"

#include <algorithm>
#include <utility>


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
const SelectionEntry_D* AssetSelection_T::GetFocused () const noexcept
{
	return Focused < Entries.size() ? &Entries[Focused] : nullptr;
}

bool AssetSelection_T::IsSelected (const SelectionEntry_D& Entry) const noexcept
{
	return std::ranges::find(Entries, Entry) != Entries.end();
}

void AssetSelection_T::Select (std::vector<SelectionEntry_D> NewEntries, uint32 NewFocused)
{
	bPending = true;
	PendingEntries.clear();
	PendingFocused = 0u;
	if (NewEntries.empty())
	{
		return;
	}
	const size_t focused = std::min<size_t>(NewFocused, NewEntries.size() - 1u);
	for (size_t i = 0u; i < NewEntries.size(); ++i)
	{
		const auto kept = std::ranges::find(PendingEntries, NewEntries[i]);
		const uint32 place = static_cast<uint32>(kept - PendingEntries.begin());
		if (i == focused)
		{
			PendingFocused = place;
		}
		if (kept == PendingEntries.end())
		{
			PendingEntries.push_back(std::move(NewEntries[i]));
		}
	}
}

bool AssetSelection_T::ApplyPending ()
{
	if (!std::exchange(bPending, false) || (PendingEntries == Entries && PendingFocused == Focused))
	{
		return false;
	}
	Entries = std::move(PendingEntries);
	PendingEntries.clear();
	Focused = PendingFocused;
	++Revision;
	return true;
}
}
#endif
