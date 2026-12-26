#pragma once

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
}
