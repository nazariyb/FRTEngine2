#include "Assets/Meta/OpSummary.h"

#include <algorithm>
#include <optional>
#include <utility>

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
	FString From;           // the one asset or folder, or the folder that several things are in
	FString To;             // of a move: what From becomes, or the folder that they go to
	size_t Things = 0u;     // 1: From and To are its own paths
	bool bFolder = false;   // and it is a folder
	size_t Files = 0u;
};


// What a journal keeps of why an op stopped: the words by which a row finds a shorter sentence for it.
constexpr FStringLiteral kChangedFiles = " changed files while they were being ";
constexpr FStringLiteral kStillChanging = " is changing files, and has not come to an end";
constexpr FStringLiteral kLookedAtLast = "When it was looked at last, ";
constexpr FStringLiteral kWaysOn =
	"\"Retry\" in the Asset problems panel, or \"assets fix --retry\", goes on with what is there "
	"now; \"Abandon\", or \"assets fix --abandon\", ends it where it stands and puts back files that got lost on the way";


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
		out.bFolder = true;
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

// Of an operation that only makes files, which a person counts without their metas: "Import 200 files into Bulk". Empty for
// any other.
[[nodiscard]] FString DescribeMaking (const SAssetOp& Op)
{
	const FStringView verb = Op.Verb == "import" ? "Import"
		: Op.Verb == "duplicate" ? "Duplicate"
		: Op.Verb == "create" ? "Create"
		: "";
	size_t count = 0u;
	FString folder;
	FStringView one;
	for (const SAssetOpStep& step : Op.Steps)
	{
		const FString& target = step.Kind == EAssetOpStep::CopyFile ? step.ToPath : step.Path;
		if ((step.Kind == EAssetOpStep::CopyFile || step.Kind == EAssetOpStep::WriteFile)
			&& !GetMetaSource(target).has_value())
		{
			++count;
			folder = GetCommonFolder(folder, target);
			one = target;
		}
	}
	if (verb.IsEmpty() || count == 0u)
	{
		return {};
	}
	const FString text =
		FString::Format("{} {}", verb, count == 1u ? unicode::ToDisplayText(GetMountPathLeaf(one)) : CountFiles(count));
	return Op.Verb == "import"
		? FString::Format("{} into {}", text, unicode::ToDisplayText(GetMountPathLeaf(folder)))
		: text;
}

[[nodiscard]] FString DescribeOpAtStart (const SAssetOp& Op)
{
	return FString::Format("T{}", DescribeOp(Op).View().RightChop(1u));
}

[[nodiscard]] FString DescribeLockFile (const FString& File)
{
	return File.IsEmpty()
		? FString()
		: FString::Format(". If no git is running, delete '{}'", unicode::ToDisplayText(File));
}

// Whether a file of Step is one of those that OpSummary_D::Files counts.
[[nodiscard]] bool IsCounted (OpSummaryKind_E Kind, EAssetOpStep Step)
{
	switch (Kind)
	{
		case OpSummaryKind_E::Move: return Step == EAssetOpStep::Move;
		case OpSummaryKind_E::Delete: return Step == EAssetOpStep::Trash;
		case OpSummaryKind_E::Other: break;
	}
	return Step != EAssetOpStep::MakeFolder && Step != EAssetOpStep::RemoveEmptyFolder;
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
		// "replace-references"
		const FString verb = unicode::ToDisplayText(Op.Verb).Replace("-", " ");
		const FString making = DescribeMaking(Op);
		return !making.IsEmpty()
			? making
			: FString::Format("{}{} ({})", FString(verb.View().Left(1u)).ToUpper(), verb.View().RightChop(1u), files);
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

FString DescribeFinishing (const SAssetOp& Op, const SOpJournalContents& Journal)
{
	const OpSummary_D summary = Summarize(Op);
	size_t done = summary.Files;
	if (Journal.Unfinished.has_value() && Journal.Unfinished->Op.Id == Op.Id)
	{
		done = 0u;
		for (size_t step = 0u; step < std::min(Op.Steps.size(), Journal.Done.size()); ++step)
		{
			done += Journal.Done[step] && IsCounted(summary.Kind, Op.Steps[step].Kind) ? 1u : 0u;
		}
	}
	return FString::Format(
		"Finishing what was interrupted: {}, {} of {}", DescribeOpAsCommand(Op), done, summary.Files);
}

FString DescribeWaitingOp (const SAssetOp& Op, FStringView Why)
{
	return FString::Format("{} is not finished: {}. {}{}", DescribeOpAtStart(Op), Why, GetStashAdvice(Why), kWaysOn);
}

FString DescribeWaitingOpInPanel (const SAssetOp& Op, FStringView Why)
{
	const OpSummaryKind_E kind = Summarize(Op).Kind;
	const FStringView what = kind == OpSummaryKind_E::Move ? "a move"
		: kind == OpSummaryKind_E::Delete ? "a deletion"
		: "an operation";
	// Those behind the first two are CAssetWriter::DescribeUndone's.
	const FString row = Why.Contains(kChangedFiles)
			? FString::Format("{} changed files of {}", Why.SplitFirst(kChangedFiles).Left, what)
		: Why.Contains(kStillChanging)
			? FString::Format("{} got in the way of {}", Why.SplitFirst(kStillChanging).Left, what)
		: Why.StartsWith("files that it had ") ? FString::Format("Files of {} are gone", what)
		: Why.StartsWith("the files that it had ") || Why.StartsWith("there are files again ")
			? FString::Format("Files of {} are back", what)
		: FString::Format("A{} could not go on", what.RightChop(1u));
	return FString::Format(
		"{}. {} is not finished: {}. {}\"Retry\" {}goes on with what is there now, \"Abandon\" ends it where it stands and puts "
		"back files that got lost on the way",
		row, DescribeOpAtStart(Op), Why, GetStashAdvice(Why), Why.Contains(kLookedAtLast) ? "looks again and " : "");
}


namespace
{
// Why an op stopped, before what became of its files.
[[nodiscard]] FString DescribeStop (OpSummaryKind_E Kind, const VcsStop_D& Stop)
{
	const FStringView verb = Kind == OpSummaryKind_E::Move ? "moved"
		: Kind == OpSummaryKind_E::Delete ? "deleted"
		: "written";
	return !Stop.Reason.IsEmpty() ? Stop.Reason
		: Stop.bChanged ? FString::Format("{}{}{}", Stop.Vcs, kChangedFiles, verb)
		: Stop.Vcs + kStillChanging;
}
}


FString DescribeStoppedOp (const SAssetOp& Op, const VcsStop_D& Stop)
{
	const OpSummary_D summary = Summarize(Op);
	size_t done = 0u;
	for (size_t step = 0u; step < Op.Steps.size() && step < Stop.Done.size(); ++step)
	{
		done += Stop.Done[step] && IsCounted(summary.Kind, Op.Steps[step].Kind) ? 1u : 0u;
	}
	const FStringView verb = summary.Kind == OpSummaryKind_E::Move ? "moved"
		: summary.Kind == OpSummaryKind_E::Delete ? "deleted"
		: "written";
	const auto are = [] (size_t Count, FStringView One, FStringView Several) { return Count == 1u ? One : Several; };
	FString text = DescribeStop(summary.Kind, Stop);
	const FString lock = DescribeLockFile(Stop.LockFile);
	if (summary.Kind == OpSummaryKind_E::Delete && Stop.bChanged && Stop.Reason.IsEmpty() && done == 0u)
	{
		// Most often it never began.
		text += ": nothing was deleted";
		if (Stop.PutAway != 0u)
		{
			text.AppendFormat(
				"; {} {} in {}'s stash", CountFiles(Stop.PutAway), are(Stop.PutAway, "is", "are"), Stop.Vcs);
		}
		if (Stop.Gone != 0u)
		{
			text.AppendFormat("; {} {} gone", CountFiles(Stop.Gone), are(Stop.Gone, "is", "are"));
		}
		return text + lock;
	}
	if (done + Stop.PutBack + Stop.PutAway + Stop.Gone == 0u)
	{
		return text + lock;   // nothing has happened to a file
	}
	text.AppendFormat(
		". {} of {} {} {}", done, CountFiles(summary.Files), are(done, "is", "are"),
		summary.Kind == OpSummaryKind_E::Move && (summary.bFolder || summary.Things > 1u)
			? FString::Format("in {}", unicode::ToDisplayText(GetMountPathLeaf(summary.To)))
			: FString(verb));
	if (Stop.PutBack != 0u)
	{
		text.AppendFormat(
			", {} that {} had removed {} put back", Stop.PutBack, Stop.Vcs, are(Stop.PutBack, "was", "were"));
	}
	if (Stop.PutAway != 0u)
	{
		text.AppendFormat(", {} {} in {}'s stash", Stop.PutAway, are(Stop.PutAway, "is", "are"), Stop.Vcs);
	}
	if (Stop.Gone != 0u)
	{
		text.AppendFormat(", {} {} gone", Stop.Gone, are(Stop.Gone, "is", "are"));
	}
	return text + lock;
}

FString DescribeHeldOp (const SAssetOp& Op, const VcsStop_D& Stop)
{
	FString text = DescribeStop(Summarize(Op).Kind, Stop);
	if (Stop.PutAway != 0u)
	{
		text.AppendFormat(
			". {}files of it were in {}'s stash{}", kLookedAtLast, Stop.Vcs,
			Stop.Gone != 0u ? ", and others were gone" : "");
	}
	else if (Stop.Gone != 0u)
	{
		text.AppendFormat(". {}files of it were gone", kLookedAtLast);
	}
	return text + DescribeLockFile(Stop.LockFile);
}

FString DescribeStillChanging (FStringView Vcs, const FString& LockFile)
{
	return FString::Format("{}{}{}", Vcs, kStillChanging, DescribeLockFile(LockFile));
}

FString DescribeStashedOp (const SAssetOp& Op, FStringView Vcs, const std::vector<size_t>& Steps)
{
	const OpSummary_D summary = Summarize(Op);
	FStringSetIgnoreCase moved;   // one that was written afterwards is the same file
	for (const SAssetOpStep& step : Op.Steps)
	{
		if (step.Kind == EAssetOpStep::Move)
		{
			moved.insert(step.ToPath);
		}
	}
	const auto counted = static_cast<size_t>(std::ranges::count_if(Steps, [&] (size_t Step)
	{
		const SAssetOpStep& step = Op.Steps[Step];
		return IsCounted(summary.Kind, step.Kind)
			|| moved.contains(step.Kind == EAssetOpStep::CopyFile ? step.ToPath : step.Path);
	}));
	// Of a move only what it has written may be there: files that its number does not count.
	const FString files =
		counted != 0u ? FString::Format("{} of {}", counted, CountFiles(summary.Files)) : CountFiles(Steps.size());
	const bool bOne = (counted != 0u ? counted : Steps.size()) == 1u;
	return FString::Format(
		"{} {} in {}'s stash: take {} out first (git stash pop), then retry", files, bOne ? "is" : "are", Vcs,
		bOne ? "it" : "them");
}

FStringView GetStashAdvice (FStringView Why)
{
	return Why.Contains("'s stash") && !Why.Contains("git stash pop")
		? FStringView("Take the files out of the stash first (git stash pop). ")
		: FStringView();
}

FString DescribeLeftFiles (size_t Files)
{
	return Files == 1u ? FString("1 file was left as it is") : FString::Format("{} files were left as they are", Files);
}

FString DescribeLeft (const SAssetWriteReport& Report)
{
	FString text = Report.Whys.empty() ? FString() : DescribeLeftFiles(Report.Whys.size());
	if (!Report.Kept.empty())
	{
		// Of a meta that was written over there may be two, and to a person that is one file. What was to be copied over a file
		// is another one.
		FStringSetIgnoreCase names;
		const FString folder(GetMountPathParent(Report.Kept.front().File));
		bool bMore = false;
		bool bBefore = true;
		bool bNewer = true;
		bool bCopied = true;
		for (const KeptFile_D& file : Report.Kept)
		{
			names.insert(FString::Format("{}{}", file.bCopied ? "+" : "", file.Path.IsEmpty() ? file.File : file.Path));
			bMore = bMore || GetMountPathParent(file.File) != folder;
			bBefore = bBefore && !file.bNewer && !file.bCopied && !file.Path.IsEmpty();
			bNewer = bNewer && file.bNewer;
			bCopied = bCopied && file.bCopied;
		}
		const size_t files = names.size();
		text.AppendFormat(
			"{}{} nowhere but in '{}'{}", text.IsEmpty() ? "" : ", ",
			files == 1u
				? FString::Format(
					"1 file{} is",
					bBefore ? " as it was before"
						: bNewer ? " as it was saved last"
						: bCopied ? " that was to be copied"
						: "")
				: FString::Format(
					"{} files{} are", files,
					bBefore ? " as they were before"
						: bNewer ? " as they were saved last"
						: bCopied ? " that were to be copied"
						: ""),
			unicode::ToDisplayText(folder), bMore ? " and in a folder beside it" : "");
	}
	if (const size_t metas = Report.LoneMetas.size(); metas != 0u)
	{
		text.AppendFormat(
			"{}{}", text.IsEmpty() ? "" : ", ",
			metas == 1u
				? FString("1 .meta is in the Recycle Bin, because its file is gone")
				: FString::Format("{} .meta files are in the Recycle Bin, because their files are gone", metas));
	}
	return text;
}

std::vector<LeftFile_D> ListLeft (const SAssetWriteReport& Report)
{
	std::vector<LeftFile_D> files;
	for (size_t index = 0u; index < Report.Changed.size() && index < Report.Whys.size(); ++index)
	{
		files.push_back({ Report.Changed[index], Report.Whys[index] });
	}
	for (const KeptFile_D& file : Report.Kept)
	{
		const FString kept = unicode::ToDisplayText(file.File);
		files.push_back({
			file.Path,
			file.Path.IsEmpty() ? FString::Format("'{}' is nowhere else", kept)
				: file.bCopied
					? FString::Format(
						"The file that was to be copied to '{}' is nowhere but in '{}'",
						unicode::ToDisplayText(file.Path), kept)
				: FString::Format(
					"'{}' as it was {} is nowhere but in '{}'", unicode::ToDisplayText(file.Path),
					file.bNewer ? "saved last" : "before", kept)
		});
	}
	for (const FString& meta : Report.LoneMetas)
	{
		files.push_back({
			meta, FString::Format("'{}' is in the Recycle Bin, because its file is gone", unicode::ToDisplayText(meta))
		});
	}
	return files;
}

FString DescribeRest (const AssetOpRest_D& Rest)
{
	const struct
	{
		size_t Files;
		FStringView One;
		FStringView Several;
	} parts[] = {
		{ Rest.Missing, "is missing", "are missing" },
		{ Rest.InStash, "is in the stash", "are in the stash" },
		{
			Rest.AtBoth, "is both at its old place and at its new one",
			"are both at their old place and at their new one"
		},
		{ Rest.NotMoved, "was not moved", "were not moved" },
		{ Rest.NotDeleted, "was not deleted", "were not deleted" },
		{ Rest.NotWritten, "was not written", "were not written" },
	};
	FString text;
	for (const auto& part : parts)
	{
		if (part.Files != 0u)
		{
			text.AppendFormat(
				"{}{} {}", text.IsEmpty() ? "" : ", ",
				text.IsEmpty() ? CountFiles(part.Files) : FString::Format("{}", part.Files),
				part.Files == 1u ? part.One : part.Several);
		}
	}
	return text;
}

FString DescribePutBack (size_t Files, size_t Joined)
{
	const FStringView gone = Joined != 0u ? FStringView() : Files == 1u ? "that was gone " : "that were gone ";
	return Files == 1u
		? FString::Format("1 file {}was put back", gone)
		: FString::Format("{} files {}were put back", Files, gone);
}

FString DescribeBinned (size_t Files)
{
	return Files == 1u
		? FString("1 file that had changed is in the Recycle Bin as it was before")
		: FString::Format("{} files that had changed are in the Recycle Bin as they were before", Files);
}

FString DescribeApart (size_t Assets)
{
	return FString::Format(
		"After \"git stash pop\", {} will stand apart from {} .meta: taking the files out first and then abandoning "
		"would have joined them",
		Assets == 1u ? FString("1 asset") : FString::Format("{} assets", Assets), Assets == 1u ? "its" : "their");
}

size_t CountAssets (std::span<const FString> Files)
{
	FStringSetIgnoreCase assets;
	for (const FString& file : Files)
	{
		assets.emplace(GetMetaSource(file).value_or(file));
	}
	return assets.size();
}

std::vector<SDiagnostic> ListStoppedOp (const SAssetWriteReport& Report)
{
	std::vector<SDiagnostic> problems;
	const auto add = [&problems] (ESeverity Severity, FString Message, const FString& Subject = {})
	{
		SDiagnostic& problem = problems.emplace_back();
		problem.Severity = Severity;
		problem.Subject = Subject;
		problem.Message = std::move(Message);
	};
	add(ESeverity::Error, Report.WhyUnfinished);
	add(ESeverity::Info, FString::Format("{}{}", GetStashAdvice(Report.WhyUnfinished), kWaysOn));
	const std::pair<const std::vector<FString>&, FStringView> lists[] = {
		{ Report.PutBack, "it had been removed, and was put back" },
		{ Report.PutAway, "it is in the stash" },
		{ Report.Gone, "it is gone" }
	};
	for (const auto& [files, what] : lists)
	{
		for (const FString& file : files)
		{
			add(ESeverity::Warning, FString(what), file);
		}
	}
	return problems;
}
}
