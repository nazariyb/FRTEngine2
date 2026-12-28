#pragma once

#include <functional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "UI/Assets/AssetTileWidget.h"


/**
 * Folders that take what is dragged onto them, the same in the folder tree, on a tile and on a part of the breadcrumb. Dev
 * builds only; in Headless builds, which have no ImGui, nothing here is defined.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::ui
{
// What a drop into a folder does. Folder: its mount path; empty: above all mounts.
struct FolderDrops_H
{
	std::function<AssetDropOffer_D(const std::vector<assets::SelectionEntry_D>& Dragged, FStringView Folder)> Judge;
	std::function<void(FStringView Folder)> Drop;   // GetDraggedAssets has what
};


/**
 * The folders of a pane while something is dragged. One over which the drag rests for kSeconds opens, also one that takes
 * nothing itself: what is meant may be below it.
 */
class FRT_CORE_API FolderDropTargets_T
{
public:
	static constexpr double kSeconds = 0.7;

	// After an item that stands for Folder: takes the drop. Whether the folder shall open now.
	bool Accept (const FolderDrops_H& Drops, FStringView Folder);
	// Whether the drag was over one of them in this frame.
	[[nodiscard]] bool IsOver () const noexcept;

private:
	FString Folder;   // over which the drag is
	double Since = 0.0;
	int Frame = -1;   // in which it was there last
	bool bOpened = false;
};


// While something is dragged near the upper or the lower edge of the current window, it scrolls.
FRT_CORE_API void ScrollWhileDragging ();
}
#endif
