#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"


namespace frt::assets
{
/**
 * One thing that a person can select. What has an id is named by it alone, Path empty: an asset, a sub-asset, a row (the
 * table's GUID and the row's id), so a selected row survives a rename of its key. Path names what has no id of its own: a
 * folder by its mount path, with an invalid Asset; within an asset, a field by its path.
 */
struct SelectionEntry_D
{
	SAssetId Asset;
	FString Path;

	[[nodiscard]] bool operator== (const SelectionEntry_D&) const = default;
};


// For whoever shows or changes whole assets: the asset of a field, and every other entry as it is.
[[nodiscard]] inline SelectionEntry_D WithoutField (const SelectionEntry_D& Entry)
{
	return Entry.Asset.IsValid() ? SelectionEntry_D { Entry.Asset, {} } : Entry;
}


#if FRT_WITH_DEV_TOOLS
/**
 * What is selected in the editor, one for all panels: the entries, and the one of them that has the focus, which the
 * inspector shows.
 *
 * A new selection takes effect at the start of the next frame, whoever makes it: a field in which something is being typed
 * loses the focus first, and what was typed goes to the asset that it was typed for.
 *
 * Main thread only.
 */
class FRT_CORE_API AssetSelection_T
{
public:
	// In the order in which they were selected, none twice.
	[[nodiscard]] const std::vector<SelectionEntry_D>& GetEntries () const noexcept { return Entries; }
	// One of the entries; null: nothing is selected.
	[[nodiscard]] const SelectionEntry_D* GetFocused () const noexcept;
	[[nodiscard]] bool IsSelected (const SelectionEntry_D& Entry) const noexcept;
	// Grows whenever the entries or the focused one changed; 0 before the first time.
	[[nodiscard]] uint64 GetRevision () const noexcept { return Revision; }
	/**
	 * Instead of what is selected, from the next ApplyPending on: NewEntries, the one at NewFocused with the focus (past the
	 * end: the last). None: nothing is selected. Of several calls in a frame the last one counts.
	 */
	void Select (std::vector<SelectionEntry_D> NewEntries, uint32 NewFocused = 0u);

	// What is selected from the next ApplyPending on, as it is known so far: for whoever changes a part of it.
	[[nodiscard]] const std::vector<SelectionEntry_D>& GetNextEntries () const noexcept
	{
		return bPending ? PendingEntries : Entries;
	}

	// Into GetNextEntries; 0 when there are none.
	[[nodiscard]] uint32 GetNextFocused () const noexcept { return bPending ? PendingFocused : Focused; }
	// The start of a frame, before its commands: takes what Select was given. Whether the selection changed.
	bool ApplyPending ();

private:
	std::vector<SelectionEntry_D> Entries;
	uint32 Focused = 0u;   // into Entries
	uint64 Revision = 0u;
	// What Select was given since the last ApplyPending, brought into order.
	std::vector<SelectionEntry_D> PendingEntries;
	uint32 PendingFocused = 0u;
	bool bPending = false;
};
#endif
}
