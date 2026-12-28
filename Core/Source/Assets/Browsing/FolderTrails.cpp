#include "Assets/Browsing/FolderTrails.h"

#include <algorithm>
#include <optional>
#include <utility>

#include "Assets/Browsing/FolderTree.h"
#include "Assets/Registry/RegistryView.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
namespace
{
// Whoever takes everything out of a folder, and the empty folder away later, has not renamed it.
constexpr double kColdSeconds = 10.0;
// The new name of a big folder is there for a while before the last file has come from the old one.
constexpr double kNewSeconds = 60.0;

// The mount path of the asset, and nothing for one that is gone.
[[nodiscard]] FString FindPath (const CRegistryView& View, const SAssetId& Asset)
{
	const std::optional<SRecordId> record = View.Find(Asset);
	SAssetData data;
	return record && View.GetRecord(*record, data) ? data.MountPath : FString();
}
}


void FolderTrails_T::Look (const CRegistryView& View, FStringView Folder, double Seconds, Trail_D& Trail)
{
	const FString path = FindPath(View, Trail.Asset);
	if (!path.IsEmpty() && path == FString(Folder) + Trail.Below)
	{
		Trail.Left.reset();
	}
	else if (!Trail.Left)
	{
		Trail.Left = Seconds;   // the folder may be on its way: the asset says where to
	}
}

void FolderTrails_T::Remember (
	const CRegistryView& View,
	const FolderTree_T& Tree,
	std::span<const FString> Folders,
	double Seconds)
{
	TStringMap<Trail_D> kept;
	for (const FString& folder : Folders)
	{
		if (kept.contains(folder) || !View.FindFolder(folder))
		{
			continue;
		}
		const auto before = Trails.find(folder);
		Trail_D trail = before != Trails.end() ? std::move(before->second) : Trail_D {};
		if (const uint32 place = Tree.Find(folder); place != kNoFolder)
		{
			// An older tree may name one that has left since: the one before is no worse then.
			const FolderNode_D& node = Tree.GetNodes()[place];
			if (node.Asset.IsValid() && (!trail.Asset.IsValid() || FindPath(View, node.Asset) == node.AssetPath))
			{
				trail.Asset = node.Asset;
				trail.Below = FString(node.AssetPath.View().RightChop(folder.Len()));
			}
		}
		Look(View, folder, Seconds, trail);
		kept.emplace(folder, std::move(trail));
	}
	Trails = std::move(kept);
}

std::vector<FolderStep_D> FolderTrails_T::Follow (const CRegistryView& View, const FolderTree_T& Tree, double Seconds)
{
	std::vector<FolderStep_D> steps;
	std::erase_if(Trails, [&] (auto& Entry)
	{
		auto& [folder, trail] = Entry;
		if (View.FindFolder(folder))
		{
			Look(View, folder, Seconds, trail);
			return false;
		}
		const FString path = FindPath(View, trail.Asset);
		if ((trail.Left && Seconds - *trail.Left > kColdSeconds) || path.IsEmpty()
			|| !path.View().EndsWith(trail.Below))
		{
			return true;
		}
		FString to(path.View().Left(path.Len() - trail.Below.Len()));
		const uint32 place = Tree.Find(to);
		const bool bOld = place != kNoFolder && Seconds - Tree.GetNodes()[place].Since > kNewSeconds;
		if (!bOld && View.FindFolder(to))
		{
			steps.push_back({ folder, std::move(to) });
		}
		return true;
	});
	std::ranges::sort(steps, [] (const FolderStep_D& A, const FolderStep_D& B)
	{
		return A.From.Len() != B.From.Len() ? A.From.Len() > B.From.Len() : A.From < B.From;
	});
	return steps;
}
}
#endif
