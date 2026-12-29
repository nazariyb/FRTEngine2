#pragma once

#include <functional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/BuildState.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Diagnostics/Diagnostics.h"


/**
 * What a tile, a row of a list and the inspector's head say about an asset or a folder, without how it is drawn
 * (UI/Assets/AssetTileWidget.h). Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CRegistryView;
class VcsStatusTable_T;


// What can be wrong or under way with an asset, the most important first.
enum class AssetBadge_E : uint8
{
	Failed,                // its import or its build
	Crashed,               // its build took the process down; it is not tried again by itself
	ImporterUnavailable,   // what reads the file is not installed
	MetaMissing,           // or cannot be read
	Problems,              // of the problem list
	Building,
	MetaPending,   // its .meta is about to be written
	Redirected,    // it was read through a former name
	Unsaved        // it has changes that no file has
};


struct AssetTileBadge_D
{
	AssetBadge_E Badge = AssetBadge_E::Problems;
	ESeverity Severity = ESeverity::Error;   // Problems: the highest that one of them has
	FString Tooltip;                         // the word for it, then what was said, with what can be done about it
	FString Problem;                         // Problems: the first one of that severity

	[[nodiscard]] bool operator== (const AssetTileBadge_D&) const = default;
};


struct AssetTile_D
{
	SelectionEntry_D Entry;   // what is selected, dragged and opened
	FString Name;             // these two as they are shown
	FString Folder;
	FString Path;   // the mount path as it is stored, with the "#label" of a sub-asset or the "#key" of a row
	FString Type;   // "Material", "DataTable<AmmoRow>"; empty for a folder
	reflect::TypeId TypeId = reflect::InvalidTypeId;
	std::vector<AssetTileBadge_D> Badges;   // the most important first
	EVcsState Vcs = EVcsState::Clean;       // Clean also where nothing is known
	FString VcsOwner;                       // who has it open, or holds its lock
	bool bExpandable = false;               // it has sub-assets or rows
	// ---- a folder ----
	bool bFolder = false;
	bool bRules = false;      // it has an Assets.yml
	uint32 AssetCount = 0u;   // in it and below it

	[[nodiscard]] bool operator== (const AssetTile_D&) const = default;
};


// How the build of an asset stands, as the build service knows it.
struct AssetBuild_D
{
	EBuildStatus Status = EBuildStatus::Ok;   // of the last one that ended
	bool bRunning = false;                    // or waiting for its turn
	FString Message;                          // why it did not end well
};


// Where a tile's signs come from. What is not set is not asked: the tile says nothing of it.
struct AssetTileSources_H
{
	const VcsStatusTable_T* VcsStatus = nullptr;
	std::function<AssetBuild_D(const SAssetId& Asset)> FindBuild;
	std::function<bool(const SAssetId& Asset)> IsUnsaved;               // its document, or its table's
	std::function<FString(const SDiagnostic& Problem)> DescribeFixes;   // "Fix: create the .meta"; empty: none
};


/**
 * The tile of an asset, a sub-asset or a row of View. The problems and the version control status of a sub-asset or a row are
 * those of its file. A record that View does not have gives a tile without an Entry.
 */
[[nodiscard]] FRT_CORE_API AssetTile_D MakeAssetTile (
	const CRegistryView& View,
	SRecordId Record,
	const AssetTileSources_H& Sources = {});
// The tile of the folder at that mount path, a mount's own included. It counts the files below: one that is drawn in every
// frame is kept while the view's revision stays.
[[nodiscard]] FRT_CORE_API AssetTile_D MakeFolderTile (const CRegistryView& View, FStringView MountPath);

// "Texture", "DataTable<AmmoRow>", and for a file that no type has "Raw".
[[nodiscard]] FRT_CORE_API FString DescribeAssetType (const CRegistryView& View, SRecordId Record);
// "Build failed", "No .meta": the first line of a badge's tooltip.
[[nodiscard]] FRT_CORE_API FStringLiteral GetBadgeText (AssetBadge_E Badge) noexcept;
// 'M', '?'; '\0' for clean.
[[nodiscard]] FRT_CORE_API char GetVcsLetter (EVcsState State) noexcept;
// "Modified", "Locked by Olena"; empty for clean.
[[nodiscard]] FRT_CORE_API FString DescribeVcs (EVcsState State, FStringView Owner);
// The same behind the name of the version control, which may be empty: "Git: modified".
[[nodiscard]] FRT_CORE_API FString DescribeVcs (FStringView VersionControl, EVcsState State, FStringView Owner);
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::AssetBadge_E,
	FRT_ENUM_ENTRY(frt::assets::AssetBadge_E, Failed),
	FRT_ENUM_ENTRY(frt::assets::AssetBadge_E, Crashed),
	FRT_ENUM_ENTRY(frt::assets::AssetBadge_E, ImporterUnavailable),
	FRT_ENUM_ENTRY(frt::assets::AssetBadge_E, MetaMissing),
	FRT_ENUM_ENTRY(frt::assets::AssetBadge_E, Problems),
	FRT_ENUM_ENTRY(frt::assets::AssetBadge_E, Building),
	FRT_ENUM_ENTRY(frt::assets::AssetBadge_E, MetaPending),
	FRT_ENUM_ENTRY(frt::assets::AssetBadge_E, Redirected),
	FRT_ENUM_ENTRY(frt::assets::AssetBadge_E, Unsaved));
#endif
