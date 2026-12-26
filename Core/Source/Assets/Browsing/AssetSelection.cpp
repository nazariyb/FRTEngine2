#include "Assets/Browsing/AssetSelection.h"


#if FRT_WITH_DEV_TOOLS
// Nothing can be selected yet: what Select is given is dropped.
namespace frt::assets
{
const SelectionEntry_D* AssetSelection_T::GetFocused () const noexcept
{
	return Focused < Entries.size() ? &Entries[Focused] : nullptr;
}

bool AssetSelection_T::IsSelected (const SelectionEntry_D& Entry) const noexcept
{
	(void)Entry;
	return false;
}

void AssetSelection_T::Select (std::vector<SelectionEntry_D> NewEntries, uint32 NewFocused)
{
	(void)NewEntries;
	(void)NewFocused;
}

bool AssetSelection_T::ApplyPending ()
{
	return false;
}
}
#endif
