#include "Assets/Meta/OpSummary.h"

#include <optional>

#include "Assets/Meta/MetaPaths.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/StringMap.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
enum class OpSummaryKind_E : uint8
{
	Other,
	Move,
	Delete
};


struct OpSummary_D
{
	OpSummaryKind_E Kind = OpSummaryKind_E::Other;
	FString From;         // the one asset or folder, or the folder that several things are in
	FString To;           // of a move: what From becomes, or the folder that they go to
	size_t Things = 0u;   // 1: From and To are its own paths
	size_t Files = 0u;
};


// The last folder that both are in; Path itself where Folder is empty.
[[nodiscard]] FString GetCommonFolder (const FString& Folder, FStringView Path)
{
	FStringView parent = GetMountPathParent(Path);
	if (Folder.IsEmpty())
	{
		return FString(parent);
	}
	FStringView common = Folder;
	while (common != parent)
	{
		FStringView& longer = common.Len() > parent.Len() ? common : parent;
		const FStringView above = GetMountPathParent(longer);
		if (above.Len() >= longer.Len())
		{
			return {};
		}
		longer = above;
	}
	return FString(common);
}

// Files counts the metas; Things does not, since a meta goes with its asset.
[[nodiscard]] OpSummary_D Summarize (const SAssetOp& Op)
{
	OpSummary_D out;
	size_t moves = 0u;
	size_t trashes = 0u;
	size_t others = 0u;
	FStringSetIgnoreCase written;
	FStringSetIgnoreCase emptied;
	for (const SAssetOpStep& step : Op.Steps)
	{
		switch (step.Kind)
		{
			case EAssetOpStep::Move: ++moves; break;
			case EAssetOpStep::Trash: ++trashes; break;
			case EAssetOpStep::RemoveEmptyFolder: emptied.insert(step.Path); break;
			case EAssetOpStep::MakeFolder: break;
			case EAssetOpStep::WriteFile:
			case EAssetOpStep::CopyFile:
				written.insert(step.Kind == EAssetOpStep::CopyFile ? step.ToPath : step.Path);
				++others;
				break;
		}
	}
	const bool bMove = moves > 0u && trashes == 0u && !Op.bInverse;
	const bool bDelete = trashes > 0u && moves == 0u && others == 0u && !Op.bInverse;
	if (!bMove && !bDelete)
	{
		out.Files = moves + trashes + others;
		return out;
	}
	out.Kind = bMove ? OpSummaryKind_E::Move : OpSummaryKind_E::Delete;
	out.Files = bMove ? moves : trashes;
	FString from;
	FString to;
	bool bSameNames = true;
	FStringSetIgnoreCase things;
	for (const SAssetOpStep& step : Op.Steps)
	{
		if (step.Kind != EAssetOpStep::Move && step.Kind != EAssetOpStep::Trash)
		{
			continue;
		}
		const FStringView path = GetMetaSource(step.Path).value_or(step.Path);
		if (!things.emplace(path).second)
		{
			continue;
		}
		const FStringView target = bMove ? GetMetaSource(step.ToPath).value_or(step.ToPath) : FStringView();
		bSameNames = bSameNames && (!bMove || GetMountPathLeaf(path) == GetMountPathLeaf(target));
		out.From = FString(path);
		out.To = FString(target);
		from = GetCommonFolder(from, path);
		to = bMove ? GetCommonFolder(to, target) : FString();
	}
	out.Things = things.size();
	if (emptied.contains(from) && (!bMove || bSameNames))
	{
		out.Things = 1u;   // the folder, which goes as a whole
		while (emptied.contains(GetMountPathParent(from)) && (!bMove || GetMountPathLeaf(from) == GetMountPathLeaf(to)))
		{
			from = FString(GetMountPathParent(from));
			to = FString(GetMountPathParent(to));
		}
	}
	else if (out.Things == 1u)
	{
		return out;
	}
	out.From = std::move(from);
	out.To = std::move(to);
	return out;
}

[[nodiscard]] FString CountFiles (size_t Files)
{
	return Files == 1u ? FString("1 file") : FString::Format("{} files", Files);
}
}


FString DescribeOp (const SAssetOp& Op)
{
	const OpSummary_D summary = Summarize(Op);
	const FString files = CountFiles(summary.Files);
	const FString from = unicode::ToDisplayText(summary.From);
	const FString to = unicode::ToDisplayText(summary.To);
	const FString what = summary.Things == 1u ? from : FString::Format("{} assets in {}", summary.Things, from);
	switch (summary.Kind)
	{
		case OpSummaryKind_E::Move: return FString::Format("the move of {} to {} ({})", what, to, files);
		case OpSummaryKind_E::Delete: return FString::Format("the deletion of {} ({})", what, files);
		case OpSummaryKind_E::Other: break;
	}
	return FString::Format("the operation \"{}\" ({})", unicode::ToDisplayText(Op.Verb), files);
}

FString DescribeOpAsCommand (const SAssetOp& Op)
{
	const OpSummary_D summary = Summarize(Op);
	const FString files = CountFiles(summary.Files);
	if (summary.Kind == OpSummaryKind_E::Other)
	{
		return FString::Format("{} ({})", unicode::ToDisplayText(Op.Verb), files);
	}
	const FString thing = summary.Things == 1u
		? unicode::ToDisplayText(GetMountPathLeaf(summary.From))
		: FString::Format("{} assets", summary.Things);
	if (summary.Kind == OpSummaryKind_E::Delete)
	{
		return FString::Format("Delete {} ({})", thing, files);
	}
	const bool bRename = summary.Things == 1u && GetMountPathParent(summary.From) == GetMountPathParent(summary.To);
	const FStringView target = bRename || summary.Things > 1u ? summary.To.View() : GetMountPathParent(summary.To);
	return FString::Format(
		"{} {} to {} ({})", bRename ? "Rename" : "Move", thing, unicode::ToDisplayText(GetMountPathLeaf(target)),
		files);
}

FString DescribeWaitingOp (const SAssetOp& Op, FStringView Why)
{
	FString what = DescribeOp(Op);
	what = FString::Format("T{}", what.View().RightChop(1u));
	return FString::Format(
		"{} is not finished: {}. \"Retry\" in the Asset problems panel, or \"assets fix --retry\", goes on with what is there "
		"now; \"Abandon\", or \"assets fix --abandon\", leaves everything as it is",
		what, Why);
}
}
