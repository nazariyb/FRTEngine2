#pragma once

#include <optional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Containers/StringView.h"


/**
 * A folder has no id: whoever remembers one by its path follows each of its moves, or it is lost. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
struct SelectionEntry_D;   // Assets/Browsing/AssetSelection.h


// A folder that has another name or place now, with everything in it.
struct FolderStep_D
{
	FString From;
	FString To;

	[[nodiscard]] bool operator== (const FolderStep_D&) const = default;
};


// Where Path is after Step; nullopt: it is neither From nor below it.
[[nodiscard]] FRT_CORE_API std::optional<FString> FollowStep (FStringView Path, const FolderStep_D& Step);
// The folders among Entries. What has an id keeps it, wherever it is. Whether one of them has another path now.
FRT_CORE_API bool FollowStep (std::vector<SelectionEntry_D>& Entries, const FolderStep_D& Step);
}
#endif
