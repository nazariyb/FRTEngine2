#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "imgui.h"

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Browsing/FolderTree.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Containers/StringView.h"
#include "UI/Assets/FolderDrops.h"
#include "UI/Assets/NameField.h"


/**
 * The folders of all mounts as a tree. Dev builds only; in Headless builds, which have no ImGui, nothing here is defined.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
struct FolderStep_D;
}


namespace frt::ui
{
// What the tree shows. The functions are called while Draw runs and not after it.
struct FolderPaneHost_H
{
	std::shared_ptr<const assets::FolderTree_T> Tree;   // not null
	const assets::CRegistryView& View;                  // which may be newer than the tree
	FStringView Folder;                                 // the one that is shown beside the tree; empty: all mounts
	std::vector<FString>& Expanded;                     // the mount paths of the open ones, which the caller keeps
	// Why nothing can be changed in it; empty: something can.
	std::function<FString(FStringView Folder)> DescribeReadOnly;
	std::function<bool(FStringView Folder)> IsTouched;   // a command is at work on it: it is dimmed
	std::function<void(FStringView Folder)> DrawMenu;    // inside the popup of the folder's menu
	FolderDrops_H Drops;
	NameField_T& NameField;   // it stands in the row of its folder where that is the tree's (NameEdit_D::bInTree)
};


struct FolderPaneInput_D
{
	std::optional<FString> Chosen;     // the folder that shall be shown
	bool bStep = false;                // with Chosen: an arrow key went there, on the way to somewhere maybe
	std::optional<NameEdit_D> Named;   // what the field accepted
};


/**
 * One row for each folder whose parents are open; the rows cost only where they are drawn. A click (its release) shows the
 * folder, a click on the arrow, Left and Right open and close it, and with the keyboard Up and Down go from one to the next.
 * It fills the current window, which is its own. Main thread.
 */
class FRT_CORE_API FolderPane_T
{
public:
	FolderPaneInput_D Draw (const FolderPaneHost_H& Host);
	// Instead of Draw in a frame that has no room for the tree: it has no keyboard then, and takes no drop.
	void Skip () noexcept;
	// The next Draw opens what is above Folder and scrolls to it.
	void Reveal (FStringView Folder) { ToReveal = FString(Folder); }
	// The next Draw opens Folder and everything below it.
	void ExpandAll (FStringView Folder) { ToExpand = FString(Folder); }
	// What is open and not in View is forgotten, in Expanded too: once, when View has everything that is there.
	void DropGone (const assets::CRegistryView& View, std::vector<FString>& Expanded);
	// What was open in the folder of Step is open where it is now, in Expanded too, which is the host's.
	void Follow (const assets::FolderStep_D& Step, std::vector<FString>& Expanded);
	// Of the last frame: whether the tree had the keyboard.
	[[nodiscard]] bool IsPaneFocused () const noexcept { return bPaneFocused; }
	// Whose row was drawn at that point of the screen in the last frame; null: none.
	[[nodiscard]] const FString* FindFolderAt (ImVec2 Point) const noexcept;
	// Where the row of Folder was seen: its upper left and its lower right corner. nullopt: it was not.
	[[nodiscard]] std::optional<ImVec4> FindRow (FStringView Folder) const noexcept;

private:
	struct Row_D
	{
		FString Folder;
		ImVec4 Rect;
	};


	[[nodiscard]] bool IsOpen (const FString& Folder) const
	{
		return Open.contains(Folder) || OpenBefore.contains(Folder);
	}

	void ReadExpanded (const std::vector<FString>& Expanded);
	void SetExpanded (const FolderPaneHost_H& Host, FStringView Folder, bool bExpand);
	void WriteExpanded (std::vector<FString>& Expanded);
	void ApplyRequests (const FolderPaneHost_H& Host);
	void ListRows (const FolderPaneHost_H& Host);
	void DrawRow (const FolderPaneHost_H& Host, uint32 Place, FolderPaneInput_D& Input);
	void TakeArrows (const FolderPaneHost_H& Host, uint32 Place, FolderPaneInput_D& Input);

	FStringSet Open;
	FStringSet OpenBefore;                                    // under their old paths, until the tree has the new ones
	std::vector<uint32> Visible;                              // into the tree's nodes
	std::shared_ptr<const assets::FolderTree_T> ListedTree;   // that Visible is of
	bool bRead = false;                                       // Open was read from the host
	bool bListed = false;
	std::optional<FString> ToReveal;
	std::optional<FString> ToExpand;
	std::optional<FString> ToScroll;
	std::optional<FString> NamedFolder;   // whose name is typed here, or was in the last frame: as the tree calls it
	std::vector<Row_D> Rows;              // of the last frame
	FolderDropTargets_T Targets;
	bool bPaneFocused = false;
};
}
#endif
