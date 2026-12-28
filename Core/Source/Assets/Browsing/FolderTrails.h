#pragma once

#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Browsing/FolderSteps.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Containers/StringView.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CRegistryView;
class FolderTree_T;


/**
 * Where a folder went that somebody renamed or moved outside the editor. A folder has no id, but the assets in it have: it is
 * where one of them is now, as far below it as before. The registry learns of the files of such a folder a part at a time, and
 * of the end of the old one last, so the asset that is remembered is one of those that were seen in it last. A folder that was
 * there long before is not where another one went: somebody put the assets together.
 *
 * A folder without an asset leaves no trail. The folder tree names an asset of each folder, so no files are searched here; it
 * may be older than the view. Main thread.
 */
class FRT_CORE_API FolderTrails_T
{
public:
	// The folders that somebody looks at or has selected now, as long as they are there. The others are forgotten. Again
	// whenever the tree is another one. Seconds: now, on the clock of the tree.
	void Remember (
		const CRegistryView& View,
		const FolderTree_T& Tree,
		std::span<const FString> Folders,
		double Seconds);
	/**
	 * Whenever the registry changed: the remembered folders that are gone, those within others first, and where each of them
	 * is. It is told once.
	 */
	[[nodiscard]] std::vector<FolderStep_D> Follow (
		const CRegistryView& View,
		const FolderTree_T& Tree,
		double Seconds);

private:
	struct Trail_D
	{
		SAssetId Asset;               // one that was in the folder or below it; invalid: there was none
		FString Below;                // where: "/Old/M_Rust.frt"
		std::optional<double> Left;   // since when it is not there; nullopt: it is
	};


	// Notes in Trail whether its asset is in Folder.
	static void Look (const CRegistryView& View, FStringView Folder, double Seconds, Trail_D& Trail);

	TStringMap<Trail_D> Trails;   // by the folder
};
}
#endif
