#include "Assets/Browsing/FolderTrails.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <utility>

#include "Assets/Discovery/Mounts.h"
#include "Assets/Registry/RegistryView.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
namespace
{
// Whoever takes everything out of a folder, and the empty folder away later, has not renamed it.
constexpr double kColdSeconds = 10.0;

// The mount path of the asset, and nothing for one that is gone.
[[nodiscard]] FString FindPath (const CRegistryView& View, const SAssetId& Asset)
{
	const std::optional<SRecordId> record = View.Find(Asset);
	SAssetData data;
	return record && View.GetRecord(*record, data) ? data.MountPath : FString();
}

// An asset in Folder, whose row is Row, or below it, and its path from there on.
[[nodiscard]] std::pair<SAssetId, FString> FindOneIn (const CRegistryView& View, uint32 Row, FStringView Folder)
{
	std::pair<SAssetId, FString> found;
	View.ForEachFileUnder(Row, [&] (uint32 File)
	{
		SFileData file;
		SAssetData asset;
		if (!found.first.IsValid() && View.GetFile(File, file) && View.GetRecord(file.Record, asset))
		{
			found = { asset.Id, FString(file.MountPath.RightChop(Folder.Len())) };
		}
	});
	return found;
}
}


void FolderTrails_T::Remember (const CRegistryView& View, std::span<const FString> Folders)
{
	std::erase_if(
		Trails, [&] (const Trail_D& Trail) { return std::ranges::find(Folders, Trail.Folder) == Folders.end(); });
	for (const FString& folder : Folders)
	{
		const std::optional<uint32> row = View.FindFolder(folder);
		if (row && std::ranges::find(Trails, folder, &Trail_D::Folder) == Trails.end())
		{
			const auto [asset, below] = FindOneIn(View, *row, folder);
			Trails.push_back({ folder, asset, below, std::nullopt });
		}
	}
}

std::vector<FolderStep_D> FolderTrails_T::Follow (const CRegistryView& View, double Seconds)
{
	std::vector<FolderStep_D> steps;
	std::erase_if(Trails, [&] (Trail_D& Trail)
	{
		const FString path = FindPath(View, Trail.Asset);
		if (const std::optional<uint32> row = View.FindFolder(Trail.Folder))
		{
			if (!path.IsEmpty() && path == Trail.Folder + Trail.Below)
			{
				Trail.Left.reset();
			}
			else if (auto [asset, below] = FindOneIn(View, *row, Trail.Folder); asset.IsValid())
			{
				Trail = { Trail.Folder, asset, std::move(below), std::nullopt };
			}
			else if (!Trail.Left)
			{
				Trail.Left = Seconds;   // its files may be on their way: the last one says where to
			}
			return false;
		}
		const bool bCold = Trail.Left && Seconds - *Trail.Left > kColdSeconds;
		if (!bCold && !path.IsEmpty() && path.View().EndsWith(Trail.Below))
		{
			FString to(path.View().Left(path.Len() - Trail.Below.Len()));
			if (View.FindFolder(to))
			{
				steps.push_back({ Trail.Folder, std::move(to) });
			}
		}
		return true;
	});
	std::ranges::stable_sort(steps, std::ranges::greater {}, [] (const FolderStep_D& Step) { return Step.From.Len(); });
	return steps;
}
}
#endif
