#include "Assets/Browsing/AssetSelection.h"

#include <algorithm>
#include <functional>
#include <unordered_map>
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
	// Ctrl+A in a large project selects a hundred thousand assets: no entry is looked for among all the others.
	const auto hash = [] (const SelectionEntry_D& Entry)
	{
		return static_cast<size_t>(MakeAssetId64(Entry.Asset).Value) ^ std::hash<FString>()(Entry.Path);
	};
	std::unordered_map<SelectionEntry_D, uint32, decltype(hash)> places;
	places.reserve(NewEntries.size());
	PendingEntries.reserve(NewEntries.size());
	for (size_t i = 0u; i < NewEntries.size(); ++i)
	{
		const auto [place, bNew] = places.try_emplace(NewEntries[i], static_cast<uint32>(PendingEntries.size()));
		if (i == focused)
		{
			PendingFocused = place->second;
		}
		if (bNew)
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
