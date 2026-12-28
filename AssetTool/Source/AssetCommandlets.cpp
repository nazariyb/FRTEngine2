#include "Commandlet.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Registry/RegistryView.h"
#include "Enum.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Unicode/DisplayText.h"

#include "RegistryRun.h"


/**
 * The verbs about whole files (design §12.6, §13.2): move, duplicate and delete. Each reads its arguments into the command that
 * the editor's menus make and hands it to the runner (AssetCommandRunner.h). What a dialog would show before it, who uses a
 * file by its path above all, is printed; whoever wants to see it first asks with --dry-run, which writes nothing. It takes
 * the writer lock all the same, since a plan is one of the mount's owner.
 *
 * Exit codes: 0 done; 1 refused or not applied, with the reasons; 2 usage; 4 another process owns the mount.
 */
namespace frt::assettool
{
namespace
{
using unicode::ToDisplayText;


// Where a move or a copy goes.
struct Target_D
{
	FString Path;
	bool bFolder = false;   // what comes keeps its name in it; else Path is the new one
};


[[nodiscard]] FStringView TrimSlashes (FStringView Path)
{
	while (Path.Len() > 1u && (Path.EndsWith('/') || Path.EndsWith('\\')))
	{
		Path = Path.LeftChop(1u);
	}
	return Path;
}

// MountPath lies in what this run writes. False, with the usage error reported.
[[nodiscard]] bool IsOwn (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	FStringView MountPath,
	int32& OutExit)
{
	const assets::SMount* const mount = Run.Mounts->Find(assets::GetMountNameOf(MountPath));
	if (mount != nullptr && std::ranges::find(Run.OwnMounts, mount->Id) != Run.OwnMounts.end())
	{
		return true;
	}
	OutExit = Context.Fail(
		ExitUsage,
		FString::Format(
			"{}: {} is not in this run's mounts ({}{})", Verb, ToDisplayText(MountPath),
			Context.bEngineOwner ? "/Engine" : "/Project and its plugins",
			Context.bEngineOwner ? "" : "; /Engine's need --engine"));
	return false;
}

/**
 * An argument that names a file or a folder: the GUID of an asset, a mount path or a path on disk. From is its mount path in
 * either case. nullopt, with the error reported.
 */
[[nodiscard]] std::optional<assets::AssetCommandItem_D> ReadItem (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	FStringView Argument,
	int32& OutExit)
{
	assets::AssetCommandItem_D item;
	if (const std::optional<assets::SGuid> guid = assets::SGuid::Parse(Argument))
	{
		assets::SAssetData data;
		const std::optional<assets::SRecordId> record = Run.View().Find(assets::SAssetId { *guid, 0u });
		if (!record.has_value() || !Run.View().GetRecord(*record, data))
		{
			OutExit = Context.Fail(ExitUsage, FString::Format("{}: no asset has the GUID {}", Verb, Argument));
			return std::nullopt;
		}
		item.Asset = data.Id;   // of today, where Argument is a former one
		item.From = std::move(data.MountPath);
		return item;
	}
	std::optional<FString> path = ResolveFileArgument(Context, Verb, *Run.Mounts, TrimSlashes(Argument), OutExit);
	if (!path.has_value())
	{
		return std::nullopt;
	}
	item.From = std::move(*path);
	return item;
}

/**
 * Argument as the place for Items: a folder when it is written as one ("Textures/"), is one, or is a mount's root, and else the
 * new path of the one item. A folder in another case is a new name for it.
 */
[[nodiscard]] std::optional<Target_D> ReadTarget (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	const std::vector<assets::AssetCommandItem_D>& Items,
	const FString& Argument,
	int32& OutExit)
{
	const FStringView text = TrimSlashes(Argument);
	Target_D target;
	if (assets::IsWellFormedMountPath(text) && assets::GetMountPathParent(text).IsEmpty())
	{
		target = { FString(text), true };   // the root of a mount
	}
	else
	{
		std::optional<FString> path = ResolveFileArgument(Context, Verb, *Run.Mounts, text, OutExit);
		if (!path.has_value())
		{
			return std::nullopt;
		}
		target.Path = std::move(*path);
		const bool bSameFolder = Items.size() == 1u && Items[0].From.FoldCase() == target.Path.FoldCase();
		const std::optional<std::filesystem::path> onDisk = Run.Mounts->FromMountPath(target.Path);
		const std::optional<platform::SFileStat> stat = onDisk.has_value() ? platform::Stat(*onDisk) : std::nullopt;
		target.bFolder = text.Len() != Argument.Len() || (!bSameFolder && stat.has_value() && stat->bDirectory);
	}
	if (!IsOwn(Context, Verb, Run, target.Path, OutExit))
	{
		return std::nullopt;
	}
	if (!target.bFolder && Items.size() > 1u)
	{
		OutExit = Context.Fail(
			ExitUsage,
			FString::Format(
				"{}: {} is no folder, and {} things cannot have one name: end it with '/' for a new folder", Verb,
				ToDisplayText(Argument), Items.size()));
		return std::nullopt;
	}
	return target;
}

void SetTarget (std::vector<assets::AssetCommandItem_D>& Items, const Target_D& Target)
{
	for (assets::AssetCommandItem_D& item : Items)
	{
		item.To =
			Target.bFolder ? FString::Format("{}/{}", Target.Path, assets::GetMountPathLeaf(item.From)) : Target.Path;
	}
}

[[nodiscard]] FStringView GetUseName (assets::AssetUseKind_E Kind)
{
	switch (Kind)
	{
		case assets::AssetUseKind_E::Reference: return "reference";
		case assets::AssetUseKind_E::Path: return "path";
		case assets::AssetUseKind_E::Row: return "row";
		case assets::AssetUseKind_E::Code: return "code";
	}
	return "reference";
}

// What the command does (bSteps) and what somebody should know of it.
void PrintPlan (const CCommandletContext& Context, const assets::AssetCommandPlan_D& Plan, bool bSteps)
{
	for (const assets::SAssetOpStep& step : bSteps ? Plan.Op.Steps : std::vector<assets::SAssetOpStep>())
	{
		const FStringView kind = enum_::ToString(step.Kind);
		Context.Print(FString::Format(
			"  {:<18} {}{}", kind, ToDisplayText(step.Path),
			step.ToPath.IsEmpty() ? FString() : FString::Format("  ->  {}", ToDisplayText(step.ToPath))));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "step")
			.AddString("step", kind)
			.AddString("path", step.Path)
			.AddString("to", step.ToPath));
	}
	for (const assets::AssetUse_D& use : Plan.Uses)
	{
		const FStringView kind = GetUseName(use.Kind);
		// A source file is named as scan-code names it: from the run's root, where it is in it.
		const std::optional<FString> relative = use.Kind == assets::AssetUseKind_E::Code
			? platform::GetRelativePath(use.UserPath.ToPath(), Context.GetMountRoot())
			: std::nullopt;
		const FString& user = relative.has_value() ? *relative : use.UserPath;
		Context.Print(FString::Format(
			"  {:<18} {}{}", "used by", ToDisplayText(user),
			use.Where.IsEmpty() ? FString::Format("  ({})", kind) : FString::Format("  ({}, {})", kind, use.Where)));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "use")
			.AddString("use", kind)
			.AddString("path", user)
			.AddString("where", use.Where));
	}
	for (const FString& path : Plan.LeftBehind)
	{
		Context.Print(FString::Format("  {:<18} {}", "left behind", ToDisplayText(path)));
		Context.PrintJson(CJsonObject().AddString("kind", "left").AddString("path", path));
	}
	for (const assets::PlanChoice_D& choice : Plan.Choices)
	{
		Context.Print(FString::Format(
			"  {:<18} {}  ->  {}", "renamed", ToDisplayText(choice.Subject), ToDisplayText(choice.Proposed)));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "renamed")
			.AddString("name", choice.Subject)
			.AddString("to", choice.Proposed));
	}
	for (const FString& note : Plan.Notes)
	{
		Context.Print(FString::Format("  {}", note));
		Context.PrintJson(CJsonObject().AddString("kind", "note").AddString("text", note));
	}
}

// The assets that a command made or moved, where they are now.
void PrintAssets (const CCommandletContext& Context, SRegistryRun& Run, const assets::AssetCommandOutcome_D& Outcome)
{
	(void)Run.Registry->WaitUntilSettled();
	for (const assets::SAssetId& id : Outcome.Assets)
	{
		assets::SAssetData data;
		const std::optional<assets::SRecordId> record = Run.View().Find(id);
		if (record.has_value() && Run.View().GetRecord(*record, data))
		{
			Context.Print(FString::Format("  {}  {{{}}}", ToDisplayText(data.MountPath), id.Guid.ToString()));
			Context.PrintJson(CJsonObject()
				.AddString("kind", "asset")
				.AddString("path", data.MountPath)
				.AddString("guid", id.Guid.ToString()));
		}
	}
}

// Whether the one file of Command would get a name that a folder has: "Textures" for "rock.png".
[[nodiscard]] bool MayMeanFolder (const assets::SAssetCommand& Command)
{
	return Command.Items.size() == 1u && !Command.Items.front().To.IsEmpty()
		&& assets::GetMountPathLeaf(Command.Items.front().From).Contains('.')
		&& !assets::GetMountPathLeaf(Command.Items.front().To).Contains('.');
}

// Plans Command and says what somebody should know of it; unless this is a dry run, runs it.
int32 RunFileCommand (
	CCommandletContext& Context,
	FStringView Verb,
	SRegistryRun& Run,
	const assets::SAssetCommand& Command)
{
	const bool bDryRun = Context.HasOption("dry-run");
	jobs::CWorkerPool& pool = Context.GetWorkerPool();
	assets::CodeUses_T codeUses(*Run.Registry, pool);
	codeUses.Pump();   // first: a pool that has nothing to do ends the wait before it asks anybody
	const bool bCodeRead = pool.PumpUntil([&codeUses]
	{
		codeUses.Pump();
		return codeUses.GetSnapshot() != nullptr;
	});
	if (!bCodeRead)
	{
		return Context.Fail(ExitInternalError, FString::Format("{}: the source code could not be read", Verb));
	}
	assets::AssetCommandsDesc_D desc;
	desc.Registry = Run.Registry.get();
	desc.WorkerPool = &pool;
	desc.Repairs = Run.Registry->GetRepairs();
	desc.CodeUses = &codeUses;
	assets::AssetCommands_T commands(desc);

	const uint64 planned = commands.RequestPlan(Command);
	assets::AssetCommandOutcome_D outcome = commands.WaitFor(planned);
	size_t steps = 0u;
	std::vector<FString> told;   // by the plan: the outcome says it again
	if (const assets::AssetCommandPlan_D* const plan = commands.GetPlan(planned))
	{
		PrintPlan(Context, *plan, bDryRun);
		steps = plan->Op.Steps.size();
		told = plan->Notes;
		told.insert(told.end(), plan->LeftBehind.begin(), plan->LeftBehind.end());
	}
	const bool bPlanned = outcome.State == assets::AssetCommandState_E::Applied;
	bool bDone = bPlanned;
	if (bPlanned && !bDryRun)
	{
		outcome = commands.WaitFor(commands.Submit(Command));
		bDone = outcome.State == assets::AssetCommandState_E::Applied;
		PrintAssets(Context, Run, outcome);
	}
	for (const SDiagnostic& problem : outcome.Problems)
	{
		const bool bTold = problem.Severity == ESeverity::Warning
			&& std::ranges::any_of(told, [&] (const FString& Told) { return problem.Message.Contains(Told); });
		if (!bTold)
		{
			PrintProblem(Context, problem);
		}
	}
	if (!bPlanned && MayMeanFolder(Command))
	{
		Context.Print(FString::Format(
			"  {} is the new name of the file here: end it with '/' for a new folder",
			ToDisplayText(Command.Items.front().To)));
	}
	const FString text = !bPlanned ? FString::Format("{}: refused, and nothing written", Verb)
		: bDryRun ? FString::Format("{}: {} step(s), and nothing written (a dry run)", Verb, steps)
		: outcome.Text;
	Context.Print(text);
	Context.PrintJson(CJsonObject()
		.AddString("kind", "summary")
		.AddString("verb", Verb)
		.AddUInt("files", steps)
		.AddBool("dryRun", bDryRun)
		.AddBool("done", bDone)
		.AddString("text", text));
	return bDone ? ExitSuccess : ExitProblems;
}

// Opens the run's registry and reads the first Count arguments, bOwn: each in a mount of the run. Anything but ExitSuccess is
// reported.
int32 Open (
	CCommandletContext& Context,
	FStringView Verb,
	size_t Count,
	bool bOwn,
	SRegistryRun& OutRun,
	std::vector<assets::AssetCommandItem_D>& OutItems)
{
	if (Context.bReadOnly)
	{
		return Context.Fail(
			ExitUsage,
			FString::Format(
				"{} writes files that the mount's owner writes: a read-only run (--ci, -Assets:ReadOnly=1) cannot run it",
				Verb));
	}
	int32 result = OpenRegistry(
		Context, Verb,
		{ .bWriter = true, .bProviders = true, .bLifecycle = true, .bRepairs = true, .bDdcIfOpens = true }, OutRun);
	for (size_t index = 0u; result == ExitSuccess && index < Count; ++index)
	{
		std::optional<assets::AssetCommandItem_D> item =
			ReadItem(Context, Verb, OutRun, Context.Arguments[index], result);
		if (item.has_value() && (!bOwn || IsOwn(Context, Verb, OutRun, item->From, result)))
		{
			OutItems.push_back(std::move(*item));
		}
	}
	return result;
}
}


/**
 * move <asset|folder>... <to> [--together] [--dry-run]: into <to> where that is a folder or ends in '/', else to it as the new
 * path, which is how something is renamed. --together takes along whatever names one of the files by its path, and whatever
 * one of them so names (AssetCommandOptions_D::bMoveTogether).
 */
int32 RunMove (CCommandletContext& Context)
{
	constexpr FStringLiteral kVerb = "move";
	if (Context.Arguments.size() < 2u)
	{
		return Context.Fail(ExitUsage, "move: takes one or more assets or folders, and where they go");
	}
	assets::SAssetCommand command;
	command.Kind = assets::AssetCommandKind_E::Move;
	command.Options.bMoveTogether = Context.HasOption("together");
	SRegistryRun run;
	int32 result = Open(Context, kVerb, Context.Arguments.size() - 1u, true, run, command.Items);
	const std::optional<Target_D> target = result == ExitSuccess
		? ReadTarget(Context, kVerb, run, command.Items, Context.Arguments.back(), result)
		: std::nullopt;
	if (!target.has_value())
	{
		return result;
	}
	SetTarget(command.Items, *target);
	return RunFileCommand(Context, kVerb, run, command);
}

// duplicate <asset|folder>... [--to=<path>] [--dry-run]: beside each, under the next free name (Rifle_1), or to <path>, which is
// read as move's target. What is copied may lie in a mount that the run only reads.
int32 RunDuplicate (CCommandletContext& Context)
{
	constexpr FStringLiteral kVerb = "duplicate";
	if (Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "duplicate: takes one or more assets or folders");
	}
	const std::optional<FString> to = Context.FindOption("to");
	if (Context.HasOption("to") && (!to.has_value() || to->IsEmpty()))
	{
		return Context.Fail(ExitUsage, "duplicate: --to=<path> takes a folder or a new path");
	}
	assets::SAssetCommand command;
	command.Kind = assets::AssetCommandKind_E::Duplicate;
	SRegistryRun run;
	int32 result = Open(Context, kVerb, Context.Arguments.size(), false, run, command.Items);
	if (result != ExitSuccess)
	{
		return result;
	}
	if (to.has_value())
	{
		const std::optional<Target_D> target = ReadTarget(Context, kVerb, run, command.Items, *to, result);
		if (!target.has_value())
		{
			return result;
		}
		SetTarget(command.Items, *target);
	}
	return RunFileCommand(Context, kVerb, run, command);
}

// delete <asset|folder>... [--dry-run]: to the system's trash, through the version control system. Who refers to them is named,
// and keeps nothing from being deleted: it is a broken reference then.
int32 RunDelete (CCommandletContext& Context)
{
	constexpr FStringLiteral kVerb = "delete";
	if (Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "delete: takes one or more assets or folders");
	}
	assets::SAssetCommand command;
	command.Kind = assets::AssetCommandKind_E::Delete;
	SRegistryRun run;
	if (const int32 result = Open(Context, kVerb, Context.Arguments.size(), true, run, command.Items);
		result != ExitSuccess)
	{
		return result;
	}
	return RunFileCommand(Context, kVerb, run, command);
}
}
