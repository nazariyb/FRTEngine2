#include "Commandlet.h"

#include <algorithm>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Registry/RegistryView.h"
#include "Platform/FileSystem.h"
#include "Unicode/DisplayText.h"

#include "CommandRun.h"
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


// What a verb does with the asset that an argument names, which decides what may find it.
enum class ArgumentRole_E : uint8
{
	Changed,    // its files: by what it has today, in the run's own mounts
	Replaced,   // nothing, but whoever refers to it: also a GUID that nothing has any more
	Taker,      // it takes a place: also by a GUID or a path that it had
};


// Whether Text is the asset's path of today, in any spelling that the engine takes for it, alone or with a "#label".
[[nodiscard]] bool IsPathOf (FStringView Text, FStringView MountPath)
{
	const FString text = FString(Text).FoldCase();
	const FString path = FString(MountPath).FoldCase();
	return text.StartsWith(path) && (text.Len() == path.Len() || text[path.Len()] == '#');
}

/**
 * A GUID, a mount path (with "#label" for a sub-asset or a row) or a path on disk. A GUID or a path that the asset has no more
 * finds only a Taker: else what is meant may be the asset that this one took the place of. nullopt, with the usage error
 * reported.
 */
[[nodiscard]] std::optional<assets::SAssetId> FindAssetArgument (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	FStringView Text,
	ArgumentRole_E Role,
	int32& OutExit)
{
	const assets::CRegistryView& view = Run.View();
	if (const std::optional<assets::SGuid> guid = assets::SGuid::Parse(Text))
	{
		const assets::SAssetId id { *guid, 0u };
		const bool bFound = view.Find(id).has_value();
		if (bFound ? Role == ArgumentRole_E::Taker : Role == ArgumentRole_E::Replaced)
		{
			return id;
		}
		const std::optional<assets::SAssetData> asset = FindByGuid(Context, Verb, Run, *guid, OutExit);
		const bool bUsable = asset.has_value()
			&& (Role != ArgumentRole_E::Changed || IsOwn(Context, Verb, Run, asset->MountPath, OutExit));
		return bUsable ? std::optional(id) : std::nullopt;
	}
	FString said(Text);
	std::optional<assets::SRecordId> record = view.FindByPath(said);
	if (!record.has_value())
	{
		std::optional<FString> path = ResolveFileArgument(Context, Verb, *Run.Mounts, Text, OutExit);
		if (!path.has_value())
		{
			return std::nullopt;
		}
		said = std::move(*path);
		record = view.FindByPath(said);
	}
	assets::SAssetData data;
	if (!record.has_value() || !view.GetRecord(*record, data))
	{
		OutExit = Context.Fail(ExitUsage, FString::Format("{}: no asset is at {}", Verb, ToDisplayText(Text)));
		return std::nullopt;
	}
	if (assets::SAssetData owner;
		Role != ArgumentRole_E::Taker && view.GetRecord(view.GetOwner(*record), owner)
		&& !IsPathOf(said, owner.MountPath))
	{
		OutExit = Context.Fail(
			ExitUsage,
			FString::Format(
				"{}: no asset is at {} any more: what was there is {} now", Verb, ToDisplayText(Text),
				ToDisplayText(owner.MountPath)));
		return std::nullopt;
	}
	if (Role == ArgumentRole_E::Changed && !IsOwn(Context, Verb, Run, data.MountPath, OutExit))
	{
		return std::nullopt;
	}
	return data.Id;
}

// The arguments as the files and folders of a command, one item each, all in the run's own mounts; without any, those.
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
			? std::optional(SpellAsOnDisk(*Run.Mounts, argument))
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
		if (!IsOwn(Context, Verb, Run, *path, OutExit))
		{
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

/**
 * What names an asset in a source file that could not be read nobody knows. So a verb that takes a name or a GUID away does
 * not run before each has been read; the others only leave such a file as it is. False: reported.
 */
[[nodiscard]] bool CheckCodeIsRead (
	const CCommandletContext& Context,
	FStringView Verb,
	const CommandRun_T& Commands,
	assets::AssetCommandKind_E Kind)
{
	if (Kind != assets::AssetCommandKind_E::Consolidate && Kind != assets::AssetCommandKind_E::PruneAliases)
	{
		return true;
	}
	const std::span<const FString> unread = Commands.CodeUses->GetUnread();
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
	CommandRun_T commands;
	if (const int32 result = OpenCommands(Context, Verb, Run, commands); result != ExitSuccess)
	{
		return result;
	}
	if (!CheckCodeIsRead(Context, Verb, commands, Command.Kind))
	{
		PrintSummary(Context, Verb, 0u, false, {});
		return ExitProblems;
	}
	assets::AssetCommandOutcome_D outcome;
	size_t files = 0u;
	bool bReferred = true;
	if (const assets::AssetCommandPlan_D* const plan = MakePlan(commands, Command, outcome))
	{
		PrintPlan(Context, *plan);
		files = plan->Op.Steps.size();
		outcome.Problems = plan->Refusals;
		if (!outcome.Problems.empty())
		{
			outcome.Text = FString::Format("{}: refused, nothing was written", Verb);   // why, its problems say
		}
		else if (files == 0u && !plan->Choices.empty())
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
		outcome = commands.Commands->WaitFor(commands.Commands->Submit(Command));
		bDone = outcome.State == assets::AssetCommandState_E::Applied;
	}
	if (const FString waiting = bDone && files > 0u && bDryRun ? DescribeWaitingOperation(Context) : FString();
		!waiting.IsEmpty())
	{
		bDone = false;
		Context.PrintError("error: " + waiting);
		outcome.Text = FString::Format(
			"{}: {} file(s) would change (a dry run: nothing written). It would be refused until that operation is "
			"finished or abandoned",
			Verb, files);
	}
	PrintProblems(Context, commands, outcome);
	Context.Print(
		!bDone && !outcome.Text.IsEmpty() ? outcome.Text
			: !bDone ? FString::Format("{}: refused, nothing was written", Verb)
			: !bReferred ? FString::Format("{}: nothing refers to it", Verb)
			: files == 0u ? FString::Format("{}: nothing to change", Verb)
			: bDryRun ? FString::Format("{}: {} file(s) would change (a dry run: nothing written)", Verb, files)
			: FString::Format("{}: {} file(s) changed", Verb, files));
	PrintSummary(Context, Verb, files, bDone, GetTextWithoutNote(outcome));
	return bDone ? ExitSuccess : ExitProblems;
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
	int32 result = OpenRegistryToWrite(Context, Verb, run);
	if (result != ExitSuccess)
	{
		return result;
	}
	const ArgumentRole_E role = Command.Kind == assets::AssetCommandKind_E::ReplaceReferences
		? ArgumentRole_E::Replaced
		: ArgumentRole_E::Changed;
	const std::optional<assets::SAssetId> asset =
		FindAssetArgument(Context, Verb, run, Context.Arguments[0u], role, result);
	const std::optional<assets::SAssetId> with = asset.has_value()
		? FindAssetArgument(Context, Verb, run, Context.Arguments[1u], ArgumentRole_E::Taker, result)
		: std::nullopt;
	if (!with.has_value())
	{
		return result;
	}
	// What takes over a GUID is written too.
	if (assets::SAssetData taker;
		Command.Kind == assets::AssetCommandKind_E::Consolidate && run.View().GetRecord(*run.View().Find(*with), taker)
		&& !IsOwn(Context, Verb, run, taker.MountPath, result))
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
	int32 result = OpenRegistryToWrite(Context, Verb, run);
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
	int32 result = OpenRegistryToWrite(Context, kVerb, run);
	if (result != ExitSuccess)
	{
		return result;
	}
	const assets::CRegistryView& view = run.View();
	assets::SAssetCommand command;
	command.Kind = assets::AssetCommandKind_E::PruneAliases;
	for (const FString& argument : Context.Arguments)
	{
		const std::optional<assets::SAssetId> asset =
			FindAssetArgument(Context, kVerb, run, argument, ArgumentRole_E::Changed, result);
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
