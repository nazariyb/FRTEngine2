#pragma once

#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Containers/StringView.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CRegistryView;


struct FolderStep_D
{
	FString From;
	FString To;

	[[nodiscard]] bool operator== (const FolderStep_D&) const = default;
};


/**
 * Where a folder went that somebody renamed or moved outside the editor. A folder has no id, but the assets in it have: it is
 * where one of them is now, as far below it as before. The registry learns of the files of such a folder a part at a time, and
 * of the end of the old one last, so the asset that is remembered is one of those that were seen in it last.
 *
 * A folder without an asset leaves no trail. Main thread.
 */
class FRT_CORE_API FolderTrails_T
{
public:
	// The folders that somebody looks at or has selected now, as long as they are there. The others are forgotten.
	void Remember (const CRegistryView& View, std::span<const FString> Folders);
	/**
	 * Whenever the registry changed: the remembered folders that are gone, those within others first, and where each of them
	 * is. It is told once. Seconds: now, on a clock of the caller's.
	 */
	[[nodiscard]] std::vector<FolderStep_D> Follow (const CRegistryView& View, double Seconds);

private:
	struct Trail_D
	{
		FString Folder;
		SAssetId Asset;               // one that was in it or below it; invalid: there was none
		FString Below;                // where: "/Old/M_Rust.frt"
		std::optional<double> Left;   // since when it is elsewhere, and the folder without an asset; nullopt: it is there
	};


	std::vector<Trail_D> Trails;
};
}
#endif
