#include "Commandlet.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/CodeUseScan.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Unicode/DisplayText.h"

#include "RegistryRun.h"


/**
 * The verbs that change what refers to what (design §13.2): replace, consolidate, fix-hints, fix-references and
 * prune-aliases. Each makes the asset command that the editor's menus make and hands it to the runner (AssetCommandRunner.h);
 * with --dry-run it prints the command's plan and writes nothing. Both take the writer lock, since a plan is one of the
 * mount's owner: what a process that writes nothing could do is nothing.
 *
 * Exit codes: 0 done, or nothing to do; 1 refused or not applied, with the reasons; 2 usage; 4 another process owns the mount.
 */
namespace frt::assettool
{
namespace
{
using unicode::ToDisplayText;

// A GUID, a mount path (with "#label" for a sub-asset or a row) or a path on disk. A GUID may be one that nothing has.
[[nodiscard]] std::optional<assets::SAssetId> FindAssetArgument (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	FStringView Text,
	int32& OutExit)
{
	const assets::CRegistryView& view = Run.View();
	if (const std::optional<assets::SGuid> guid = assets::SGuid::Parse(Text))
	{
		return assets::SAssetId { *guid, 0u };
	}
	std::optional<assets::SRecordId> record = view.FindByPath(Text);
	if (!record.has_value())
	{
		const std::optional<FString> path = ResolveFileArgument(Context, Verb, *Run.Mounts, Text, OutExit);
		if (!path.has_value())
		{
			return std::nullopt;
		}
		record = view.FindByPath(*path);
	}
	assets::SAssetData data;
	if (!record.has_value() || !view.GetRecord(*record, data))
	{
		OutExit = Context.Fail(ExitUsage, FString::Format("{}: no asset is at {}", Verb, ToDisplayText(Text)));
		return std::nullopt;
	}
	return data.Id;
}

// The arguments as the files and folders of a command, one item each; without any, the run's own mounts.
[[nodiscard]] std::optional<std::vector<assets::AssetCommandItem_D>> ReadScope (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	int32& OutExit)
{
	std::vector<assets::AssetCommandItem_D> items;
	const std::vector<FString> roots = Context.Arguments.empty() ? Run.GetOwnRoots() : std::vector<FString>();
	for (const FString& root : roots)
	{
		items.emplace_back().From = root;
	}
	for (const FString& argument : Context.Arguments)
	{
		std::optional<FString> path = Run.View().FindFolder(argument).has_value()
			? std::optional(argument)
			: ResolveFileArgument(Context, Verb, *Run.Mounts, argument, OutExit);
		if (!path.has_value())
		{
			return std::nullopt;
		}
		if (!Run.View().FindFolder(*path).has_value() && !Run.View().FindFile(*path).has_value())
		{
			OutExit =
				Context.Fail(ExitUsage, FString::Format("{}: no file or folder is at {}", Verb, ToDisplayText(*path)));
			return std::nullopt;
		}
		items.emplace_back().From = std::move(*path);
	}
	return items;
}

void PrintPlan (const CCommandletContext& Context, const assets::AssetCommandPlan_D& Plan)
{
	for (const assets::SAssetOpStep& step : Plan.Op.Steps)
	{
		const FStringView kind = enum_::ToString(step.Kind);
		Context.Print(FString::Format("  {:<12} {}", kind, ToDisplayText(step.Path)));
		Context.PrintJson(CJsonObject().AddString("kind", "step").AddString("step", kind).AddString("path", step.Path));
	}
	for (const assets::PlanChoice_D& choice : Plan.Choices)
	{
		Context.Print(FString::Format(
			"  {:<12} {}{}", choice.Refusal.IsEmpty() ? "referrer" : "stays", ToDisplayText(choice.Subject),
			choice.Refusal.IsEmpty() ? FString() : FString::Format(": {}", choice.Refusal)));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "referrer")
			.AddString("path", choice.Subject)
			.AddUInt("uses", choice.Uses)
			.AddString("refusal", choice.Refusal));
	}
	for (const FString& path : Plan.LeftBehind)
	{
		Context.Print(FString::Format("  {:<12} {}", "left behind", ToDisplayText(path)));
		Context.PrintJson(CJsonObject().AddString("kind", "left").AddString("path", path));
	}
	for (const FString& note : Plan.Notes)
	{
		Context.Print(FString::Format("  {}", note));
		Context.PrintJson(CJsonObject().AddString("kind", "note").AddString("text", note));
	}
}

void PrintSummary (const CCommandletContext& Context, FStringView Verb, size_t Files, bool bDone, FStringView Text)
{
	Context.PrintJson(CJsonObject()
		.AddString("kind", "summary")
		.AddString("verb", Verb)
		.AddUInt("files", Files)
		.AddBool("dryRun", Context.HasOption("dry-run"))
		.AddBool("done", bDone)
		.AddString("text", Text));
}

/**
 * What names an asset in a source file that could not be read nobody knows. So a verb that takes a name or a GUID away does
 * not run before each has been read; the others only leave such a file as it is. False: reported.
 */
[[nodiscard]] bool CheckCodeIsRead (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	assets::AssetCommandKind_E Kind)
{
	if (Kind != assets::AssetCommandKind_E::Consolidate && Kind != assets::AssetCommandKind_E::PruneAliases)
	{
		return true;
	}
	const std::vector<FString> unread = assets::ScanCodeFiles(assets::GetCodeFolders(*Run.Registry)).Unread;
	for (const FString& file : unread)
	{
		(void)Context.Fail(
			ExitProblems,
			FString::Format("{}: '{}' cannot be read, and may name what would go", Verb, ToDisplayText(file)));
	}
	return unread.empty();
}

// Plans Command and prints the plan, then, unless this is a dry run, runs it.
int32 RunCommand (
	CCommandletContext& Context,
	FStringView Verb,
	SRegistryRun& Run,
	const assets::SAssetCommand& Command)
{
	const bool bDryRun = Context.HasOption("dry-run");
	if (!CheckCodeIsRead(Context, Verb, Run, Command.Kind))
	{
		PrintSummary(Context, Verb, 0u, false, {});
		return ExitProblems;
	}
	jobs::CWorkerPool& pool = Context.GetWorkerPool();
	assets::CodeUses_T codeUses(*Run.Registry, pool);
	codeUses.Pump();   // asks for them: a wait on a pool that has nothing to do ends before its condition could ask
	if (!pool.PumpUntil([&codeUses]
		{
			codeUses.Pump();
			return codeUses.GetSnapshot() != nullptr;
		}))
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
	size_t files = 0u;
	bool bReferred = true;
	if (const assets::AssetCommandPlan_D* const plan = commands.GetPlan(planned))
	{
		PrintPlan(Context, *plan);
		files = plan->Op.Steps.size();
		outcome.Problems = plan->Refusals;
		if (outcome.Problems.empty() && files == 0u && !plan->Choices.empty())
		{
			outcome.State = assets::AssetCommandState_E::Refused;
			outcome.Text = std::ranges::any_of(
				plan->Choices, [] (const assets::PlanChoice_D& Choice) { return Choice.Refusal.IsEmpty(); })
				? "Some of what refers to it cannot be changed: --skip-unwritable changes the rest."
				: "Nothing of what refers to it can be changed here: change it where it stands.";
		}
		bReferred = Command.Kind != assets::AssetCommandKind_E::ReplaceReferences || !plan->Choices.empty();
	}
	bool bDone = outcome.State == assets::AssetCommandState_E::Applied && outcome.Problems.empty();
	if (bDone && files > 0u && !bDryRun)
	{
		outcome = commands.WaitFor(commands.Submit(Command));
		bDone = outcome.State == assets::AssetCommandState_E::Applied;
	}
	for (const SDiagnostic& problem : outcome.Problems)
	{
		PrintProblem(Context, problem);
	}
	Context.Print(
		!bDone && !outcome.Text.IsEmpty() ? outcome.Text
			: !bDone ? FString::Format("{}: refused, nothing was written", Verb)
			: !bReferred ? FString::Format("{}: nothing refers to it", Verb)
			: files == 0u ? FString::Format("{}: nothing to change", Verb)
			: bDryRun ? FString::Format("{}: {} file(s) would change (a dry run: nothing written)", Verb, files)
			: FString::Format("{}: {} file(s) changed", Verb, files));
	PrintSummary(Context, Verb, files, bDone, outcome.Text);
	return bDone ? ExitSuccess : ExitProblems;
}

// The registry of a verb of this file; anything but ExitSuccess: reported.
int32 Open (CCommandletContext& Context, FStringView Verb, SRegistryRun& Out)
{
	if (Context.bReadOnly)
	{
		return Context.Fail(
			ExitUsage,
			FString::Format("{} writes assets: a read-only run (--ci, -Assets:ReadOnly=1) cannot run it", Verb));
	}
	return OpenRegistry(
		Context, Verb,
		{ .bWriter = true, .bProviders = true, .bLifecycle = true, .bRepairs = true, .bDdcIfOpens = true }, Out);
}

// The two assets of replace and consolidate.
int32 RunWithTwo (CCommandletContext& Context, FStringView Verb, assets::SAssetCommand Command)
{
	if (Context.Arguments.size() != 2u)
	{
		return Context.Fail(
			ExitUsage,
			FString::Format("{}: takes two assets, the one that goes and the one that takes its place", Verb));
	}
	SRegistryRun run;
	int32 result = Open(Context, Verb, run);
	if (result != ExitSuccess)
	{
		return result;
	}
	const std::optional<assets::SAssetId> asset = FindAssetArgument(Context, Verb, run, Context.Arguments[0u], result);
	const std::optional<assets::SAssetId> with =
		asset.has_value() ? FindAssetArgument(Context, Verb, run, Context.Arguments[1u], result) : std::nullopt;
	if (!with.has_value())
	{
		return result;
	}
	assets::AssetCommandItem_D& item = Command.Items.emplace_back();
	item.Asset = *asset;
	item.With = *with;
	return RunCommand(Context, Verb, run, Command);
}

int32 RunRefresh (CCommandletContext& Context, FStringView Verb, bool bHintsOnly)
{
	SRegistryRun run;
	int32 result = Open(Context, Verb, run);
	if (result != ExitSuccess)
	{
		return result;
	}
	std::optional<std::vector<assets::AssetCommandItem_D>> items = ReadScope(Context, Verb, run, result);
	if (!items.has_value())
	{
		return result;
	}
	assets::SAssetCommand command;
	command.Kind = assets::AssetCommandKind_E::RefreshReferences;
	command.Items = std::move(*items);
	command.Options.bHintsOnly = bHintsOnly;
	return RunCommand(Context, Verb, run, command);
}
}


/**
 * replace <asset> <with> [--skip-unwritable] [--dry-run]: every reference to the first becomes one to the second. The first
 * may be a GUID that nothing has any more. Refused where a referrer cannot be rewritten, unless --skip-unwritable leaves it.
 */
int32 RunReplace (CCommandletContext& Context)
{
	assets::SAssetCommand command;
	command.Kind = assets::AssetCommandKind_E::ReplaceReferences;
	command.Options.bSkipUnwritable = Context.HasOption("skip-unwritable");
	return RunWithTwo(Context, "replace", std::move(command));
}

// consolidate <asset> <into> [--dry-run]: the first goes to the trash, and the second takes over all by which it was found.
int32 RunConsolidate (CCommandletContext& Context)
{
	assets::SAssetCommand command;
	command.Kind = assets::AssetCommandKind_E::Consolidate;
	return RunWithTwo(Context, "consolidate", std::move(command));
}

// fix-hints [paths] [--dry-run]: the `path` beside each GUID is where its asset is today.
int32 RunFixHints (CCommandletContext& Context)
{
	return RunRefresh(Context, "fix-hints", true);
}

// fix-references [paths] [--dry-run]: fix-hints, and whoever says a former GUID or a row's former key says today's.
int32 RunFixReferences (CCommandletContext& Context)
{
	return RunRefresh(Context, "fix-references", false);
}

// prune-aliases [assets] [--dry-run]: the GUIDs that an asset took over and that nothing says any more go; without an asset
// those of every one in the run's own mounts.
int32 RunPruneAliases (CCommandletContext& Context)
{
	constexpr FStringLiteral kVerb = "prune-aliases";
	SRegistryRun run;
	int32 result = Open(Context, kVerb, run);
	if (result != ExitSuccess)
	{
		return result;
	}
	const assets::CRegistryView& view = run.View();
	assets::SAssetCommand command;
	command.Kind = assets::AssetCommandKind_E::PruneAliases;
	for (const FString& argument : Context.Arguments)
	{
		const std::optional<assets::SAssetId> asset = FindAssetArgument(Context, kVerb, run, argument, result);
		if (!asset.has_value())
		{
			return result;
		}
		command.Items.emplace_back().Asset = *asset;
	}
	if (Context.Arguments.empty())
	{
		const std::vector<FString> roots = run.GetOwnRoots();
		view.ForEachRecord([&] (assets::SRecordId Record)
		{
			assets::SAssetData data;
			bool bAliases = false;
			// The former id of a sub-asset is an alias of the registry as well, but none of the meta's `Aliases`.
			view.ForEachAlias(
				Record, [&bAliases] (const assets::SAssetId& Alias) { bAliases = bAliases || Alias.SubId == 0u; });
			if (bAliases && view.GetRecord(Record, data)
				&& std::ranges::any_of(
					roots,
					[&data] (const FString& Root) { return assets::IsMountPathAtOrBelow(data.MountPath, Root, true); }))
			{
				command.Items.emplace_back().Asset = data.Id;
			}
		});
		if (command.Items.empty())
		{
			Context.Print("prune-aliases: no asset has an alias");
			PrintSummary(Context, kVerb, 0u, true, {});
			return ExitSuccess;
		}
	}
	return RunCommand(Context, kVerb, run, command);
}
}
