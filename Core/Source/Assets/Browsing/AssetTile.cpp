#include "Assets/Browsing/AssetTile.h"

#include <algorithm>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/TypeRegistry.h"
#include "Unicode/DisplayText.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
namespace
{
// A tooltip is read at a glance: past these, "and 12 more".
constexpr uint32 kMaxProblemsInTooltip = 5u;

void AddBadge (AssetTile_D& Tile, AssetBadge_E Badge, FStringView Text)
{
	FString tooltip = GetBadgeText(Badge);
	if (!Text.IsEmpty())
	{
		tooltip.Append(": ").Append(Text);
	}
	Tile.Badges.push_back({ Badge, ESeverity::Error, std::move(tooltip) });
}

// The file's state, for its record and what is in it.
void AddFileBadges (AssetTile_D& Tile, const CRegistryView& View, const SFileData& File)
{
	switch (File.MetaState)
	{
		case EMetaState::MissingMeta: AddBadge(Tile, AssetBadge_E::MetaMissing, {}); break;
		case EMetaState::Broken:
		{
			FString tooltip = "Its .meta cannot be read";
			View.ForEachDiagnosticAt(GetMetaPath(File.MountPath), [&] (EProblemSource, const SDiagnostic& Problem)
			{
				if (Problem.Code == Meta004)
				{
					tooltip.Append(": ").Append(Problem.Message);
				}
			});
			Tile.Badges.push_back({ AssetBadge_E::MetaMissing, ESeverity::Error, std::move(tooltip) });
			break;
		}
		case EMetaState::PendingMeta:
			if (GetsMeta(File.Class))
			{
				AddBadge(Tile, AssetBadge_E::MetaPending, {});
			}
			break;
		case EMetaState::Paired:
		case EMetaState::Orphan: break;
	}
}

void AddProblems (AssetTile_D& Tile, const CRegistryView& View, SRecordId Record, const AssetTileSources_H& Sources)
{
	uint32 count = 0u;
	ESeverity severity = ESeverity::Info;
	FString text;
	FString first;
	View.ForEachDiagnostic(Record, [&] (const SDiagnostic& Problem)
	{
		const FString said = Problem.Code != 0u
			? FString::Format("{} {}", FormatDiagnosticCode(Problem.Code), Problem.Message)
			: Problem.Message;
		if (count == 0u || Problem.Severity > severity)
		{
			severity = Problem.Severity;
			first = said;
		}
		if (count++ >= kMaxProblemsInTooltip)
		{
			return;
		}
		text.Append("\n").Append(said);
		const FString fixes = Sources.DescribeFixes ? Sources.DescribeFixes(Problem) : FString();
		if (!fixes.IsEmpty())
		{
			text.Append("\n    ").Append(fixes);
		}
	});
	if (count == 0u)
	{
		return;
	}
	if (count > kMaxProblemsInTooltip)
	{
		text.AppendFormat("\nand {} more", count - kMaxProblemsInTooltip);
	}
	Tile.Badges.push_back({
		AssetBadge_E::Problems, severity, FString::Format("{} problem{}{}", count, count == 1u ? "" : "s", text),
		std::move(first)
	});
}

void AddBuild (AssetTile_D& Tile, const AssetBuild_D& Build)
{
	switch (Build.Status)
	{
		case EBuildStatus::Failed: AddBadge(Tile, AssetBadge_E::Failed, Build.Message); break;
		case EBuildStatus::Crashed: AddBadge(Tile, AssetBadge_E::Crashed, Build.Message); break;
		case EBuildStatus::Ok: break;
	}
	if (Build.bRunning)
	{
		AddBadge(Tile, AssetBadge_E::Building, {});
	}
}
}


FStringLiteral GetBadgeText (AssetBadge_E Badge) noexcept
{
	switch (Badge)
	{
		case AssetBadge_E::Failed: return "Failed";
		case AssetBadge_E::Crashed: return "The build crashed";
		case AssetBadge_E::ImporterUnavailable: return "What reads this file is not installed";
		case AssetBadge_E::MetaMissing: return "No .meta";
		case AssetBadge_E::Problems: return "Problems";
		case AssetBadge_E::Building: return "Building";
		case AssetBadge_E::MetaPending: return "Its .meta is about to be written";
		case AssetBadge_E::Redirected: return "Read through a former name";
		case AssetBadge_E::Unsaved: return "Unsaved changes";
	}
	return "";
}

char GetVcsLetter (EVcsState State) noexcept
{
	switch (State)
	{
		case EVcsState::Untracked: return '?';
		case EVcsState::Clean: return '\0';
		case EVcsState::Modified: return 'M';
		case EVcsState::Added: return 'A';
		case EVcsState::Deleted: return 'D';
		case EVcsState::Conflicted: return '!';
		case EVcsState::OpenedByOther: return 'E';
		case EVcsState::LockedByOther: return 'L';
		case EVcsState::OutOfDate: return 'B';
	}
	return '\0';
}

FString DescribeVcs (EVcsState State, FStringView Owner)
{
	const FString by = Owner.IsEmpty() ? FString("somebody else") : unicode::ToDisplayText(Owner);
	switch (State)
	{
		case EVcsState::Untracked: return "Not in version control";
		case EVcsState::Clean: return {};
		case EVcsState::Modified: return "Modified";
		case EVcsState::Added: return "Added";
		case EVcsState::Deleted: return "Deleted";
		case EVcsState::Conflicted: return "In conflict";
		case EVcsState::OpenedByOther: return FString::Format("Open by {}", by);
		case EVcsState::LockedByOther: return FString::Format("Locked by {}", by);
		case EVcsState::OutOfDate: return "Behind the server";
	}
	return {};
}

FString DescribeVcs (FStringView VersionControl, EVcsState State, FStringView Owner)
{
	const FString text = DescribeVcs(State, Owner);
	return text.IsEmpty() || VersionControl.IsEmpty()
		? text
		: FString::Format(
			"{}: {}{}", VersionControl, FString(text.View().Left(1u)).FoldCase(), text.View().RightChop(1u));
}

FString DescribeAssetType (const CRegistryView& View, SRecordId Record)
{
	SAssetData data;
	if (!View.GetRecord(Record, data))
	{
		return {};
	}
	const reflect::SCoreTypeIds& core = reflect::core_types::Get();
	const FStringView name = data.Type == core.Unknown || data.Type == reflect::InvalidTypeId
		? CAssetTypeRegistry::Get().Get(data.AssetType).ShortName
		: GetShortTypeName(GetTypeName(data.Type));
	const reflect::TypeId rows = Record.IsSubEntry() ? reflect::InvalidTypeId : View.GetRowType(Record);
	return rows != reflect::InvalidTypeId
		? FString::Format("{}<{}>", name, GetShortTypeName(GetTypeName(rows)))
		: FString(name);
}

AssetTile_D MakeAssetTile (const CRegistryView& View, SRecordId Record, const AssetTileSources_H& Sources)
{
	AssetTile_D tile;
	SAssetData data;
	if (!View.GetRecord(Record, data))
	{
		return tile;
	}
	const SRecordId owner = View.GetOwner(Record);
	SAssetData file;
	if (!Record.IsSubEntry() || !View.GetRecord(owner, file))
	{
		file = data;
	}
	tile.Entry.Asset = data.Id;
	tile.Name = unicode::ToDisplayText(data.Name);
	tile.Folder = unicode::ToDisplayText(GetMountPathParent(file.MountPath));
	tile.Path = data.MountPath;
	tile.Type = DescribeAssetType(View, Record);
	tile.TypeId = data.Type;
	if (!Record.IsSubEntry())
	{
		View.ForEachSubEntry(Record, [&tile] (SRecordId) { tile.bExpandable = true; });
	}

	const FString status = FormatColumnValues(View, owner, "$ImportStatus");
	if (status == enum_::ToString(EImportStatus::AnalyzeFailed))
	{
		AddBadge(tile, AssetBadge_E::Failed, "the file cannot be read");
	}
	else if (status == enum_::ToString(EImportStatus::ImporterUnavailable))
	{
		AddBadge(tile, AssetBadge_E::ImporterUnavailable, {});
	}
	if (Sources.FindBuild)
	{
		AddBuild(tile, Sources.FindBuild(data.Id));
	}
	SFileData row;
	if (const std::optional<uint32> found = View.FindFileExact(file.MountPath); found && View.GetFile(*found, row))
	{
		AddFileBadges(tile, View, row);
	}
	AddProblems(tile, View, Record, Sources);
	if (HasAnyFlags(data.Flags, ERecordFlags::LoadedThroughRedirect))
	{
		AddBadge(tile, AssetBadge_E::Redirected, {});
	}
	if (HasAnyFlags(data.Flags, ERecordFlags::Unsaved) || (Sources.IsUnsaved && Sources.IsUnsaved(data.Id)))
	{
		AddBadge(tile, AssetBadge_E::Unsaved, {});
	}
	std::ranges::stable_sort(tile.Badges, {}, &AssetTileBadge_D::Badge);
	// An import that failed and a build that failed are one sign.
	const auto same = std::ranges::unique(tile.Badges, {}, &AssetTileBadge_D::Badge);
	tile.Badges.erase(same.begin(), same.end());

	if (Sources.VcsStatus != nullptr)
	{
		if (const std::optional<VcsStatus_D> vcs = Sources.VcsStatus->FindAsset(file.MountPath))
		{
			tile.Vcs = vcs->State;
			tile.VcsOwner = vcs->Owner;
		}
	}
	return tile;
}

AssetTile_D MakeFolderTile (const CRegistryView& View, FStringView MountPath)
{
	AssetTile_D tile;
	tile.bFolder = true;
	SFolderData folder;
	const std::optional<uint32> row = View.FindFolder(MountPath);
	if (!row || !View.GetFolder(*row, folder))
	{
		return tile;
	}
	tile.Entry.Path = FString(folder.MountPath);
	tile.Path = tile.Entry.Path;
	const FStringView parent = GetMountPathParent(folder.MountPath);
	// A mount shows its slash, as in "/Project": it is no folder of that name.
	tile.Name = unicode::ToDisplayText(parent.IsEmpty() ? folder.MountPath : GetMountPathLeaf(folder.MountPath));
	tile.Folder = unicode::ToDisplayText(parent);
	tile.bRules = folder.RuleFile != InvalidRow;
	View.ForEachFileUnder(*row, [&] (uint32 FileRow)
	{
		SFileData file;
		if (View.GetFile(FileRow, file) && View.IsValid(file.Record))
		{
			++tile.AssetCount;
		}
	});
	return tile;
}
}
#endif
