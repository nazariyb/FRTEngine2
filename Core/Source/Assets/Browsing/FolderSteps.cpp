#include "Assets/Browsing/FolderSteps.h"

#include <utility>

#include "Assets/Browsing/AssetSelection.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
std::optional<FString> FollowStep (FStringView Path, const FolderStep_D& Step)
{
	const FStringView from = Step.From;
	if (Path != from && !(Path.StartsWith(from) && Path[from.Len()] == '/'))
	{
		return std::nullopt;
	}
	return Step.To + Path.RightChop(from.Len());
}

bool FollowStep (std::vector<SelectionEntry_D>& Entries, const FolderStep_D& Step)
{
	bool bMoved = false;
	for (SelectionEntry_D& entry : Entries)
	{
		if (std::optional<FString> path = entry.Asset.IsValid() ? std::nullopt : FollowStep(entry.Path, Step))
		{
			entry.Path = std::move(*path);
			bMoved = true;
		}
	}
	return bMoved;
}
}
#endif
