/**
 * The meta verbs (design §13.2, §13.4, §14.8; M4, M5): validate, fix, new-meta, migrate and resave. Each opens its registry
 * through OpenRegistry (RegistryCommandlets.cpp) with a lifecycle of its own (SLifecycleDesc, SRegistryOpenOptions::bLifecycle)
 * over the run's own mount set, /Project and its plugins or /Engine with --engine, never both, and runs F4's
 * CAssetRepairs::RunNow: commands a person runs, with no delays. The work is Core's (Assets/Meta/Validation.h,
 * MetaVerbs.h, Migrations.h, DocumentWriters.h, IdLedger.h), so Core-Test runs it in-process; this file parses, prints
 * and picks the exit code.
 *
 * M5 adds to validate what reflection brings: the documents' and tables' problems (TYPE, DATA, ROW, REF, NAME001) are
 * the registry's, META010 and the row-prefix check are RunValidation's, and the project's schema lock (TYPE002) is
 * checked here against the game module's live types. A project run whose game module is not loaded reports one TYPE001
 * info instead of the documents it could not check, and skips the lock check (--ci fails only on errors). `fix` also
 * applies each REF002's row pin (PinRow, through ApplyRepairs, as the problems panel's Repair does) and appends the id
 * ledger of each root whose mounts have Safety.IdLedger on. `resave` writes `.frt` documents too: --type=<T> or
 * --redirected, with --drop-unknown=Type.Field (decision 15), each as its own commit.
 *
 * M7 (decisions 17-19): `migrate` dispatches through the step table (Core's PlanMigrations and RunMigrations, MetaVerbs.h),
 * each step a function, a part-split step recorded by its parts' names; `--material-uses` names the recordings the
 * material steps compare over; `resave --references` is gone (`migrate material-refs` converts legacy references).
 *
 * Who runs (SCommandlet::bWritesProject and bGuestRuns, Commandlets.cpp). All five take the mount's writer lock unless the
 * run is read-only, so beside another owner they exit with 4. `validate` alone runs there as a read-only guest when
 * Safety.GuestProcesses says so (§5.9): it reports, naming the owner in its META001. `validate --fix`, `fix`, `new-meta`,
 * `migrate` and `resave` exist to write, so a guest run of them would only report: they exit with 4 instead, and with
 * --ci or -Assets:ReadOnly=1 they are a usage error. `migrate --dry-run` is the exception: read-only by request, it takes
 * no lock, runs beside an owner and writes nothing.
 *
 * Exit codes: 0 done (validate: clean), 1 problems (validate: an error, or with --ci a warning; the writing verbs: a file
 * left without what was asked), 2 usage, 3 the registry did not finish, 4 another process owns the mount.
 */
#include <algorithm>
#include <filesystem>
#include <iterator>
#include <memory>
#include <optional>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/Lifecycle.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MetaVerbs.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Meta/OpSummary.h"
#include "Assets/Meta/OpUndo.h"
#include "Assets/Meta/Safety.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Containers/StringMap.h"
#include "Engine/GameModule.h"
#include "Reflect/TypeRegistry.h"

#include "Commandlet.h"
#include "RegistryRun.h"
#include "TypeCommandlets.h"


namespace frt::assettool
{
namespace
{
using assets::ToDisplayText;

// A writing verb's refusal of a read-only run: --ci and -Assets:ReadOnly=1 ask for nothing to be written.
int32 RefuseReadOnly (const CCommandletContext& Context, FStringView Verb)
{
	return Context.Fail(
		ExitUsage, FString::Format("{} writes metas: a read-only run (--ci, -Assets:ReadOnly=1) cannot run it", Verb));
}

// Positional arguments as mount paths of the run's own mounts. ExitSuccess, or the usage error reported.
int32 ResolveOwnFiles (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	std::vector<FString>& Out)
{
	for (const FString& argument : Context.Arguments)
	{
		int32 exitCode = ExitSuccess;
		const std::optional<FString> path = ResolveFileArgument(Context, Verb, *Run.Mounts, argument, exitCode);
		if (!path)
		{
			return exitCode;
		}
		const assets::SMount* mount = Run.Mounts->Find(assets::GetMountNameOf(*path));
		if (mount == nullptr || std::find(Run.OwnMounts.begin(), Run.OwnMounts.end(), mount->Id) == Run.OwnMounts.end())
		{
			return Context.Fail(
				ExitUsage,
				FString::Format(
					"{}: {} is not in this run's mounts ({}{})", Verb, ToDisplayText(*path),
					Context.bEngineOwner ? "/Engine" : "/Project and its plugins",
					Context.bEngineOwner ? "" : "; /Engine's need --engine"));
		}
		Out.push_back(*path);
	}
	return ExitSuccess;
}

// Whether Path names something: a file or a folder that is on the disk or that the registry knows, a file that is gone and
// whose meta is there still, a part of an asset. An asset that was at Path once and is somewhere else is not there.
bool IsAnythingAt (const SRegistryRun& Run, const FString& Path)
{
	const assets::CRegistryView& view = Run.View();
	const auto isFile = [&] (const FString& MountPath)
	{
		const std::optional<std::filesystem::path> path = Run.Mounts->FromMountPath(MountPath);
		return view.FindFile(MountPath).has_value() || (path.has_value() && platform::Stat(*path).has_value());
	};
	if (isFile(Path) || view.FindFolder(Path).has_value() || isFile(assets::GetMetaPath(Path)))
	{
		return true;
	}
	const std::optional<assets::SRecordId> record = view.FindByPath(Path);
	assets::SAssetData data;
	return record.has_value() && view.GetRecord(*record, data) && data.MountPath.FoldCase() == Path.FoldCase();
}

/**
 * validate --staged: what a commit stages outside every mount's content, which the mounts' providers (rooted at the content
 * directories) never list - each own mount's rule file (Config/Assets.yml, the engine's Core/Config/Assets.yml) and its
 * repository root's Schemas/Migrations.yml. Each repository root is asked once, through a provider rooted there from the
 * same factory and setting as the mounts' (so the hook's GIT_INDEX_FILE holds for it too); a root whose mounts' providers
 * stage nothing (None) is validated whole already. Out: root mount paths, as SValidateOptions names them.
 */
int32 FindStagedOutsideContent (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	std::vector<FString>& OutRuleMounts,
	std::vector<FString>& OutMigrationRoots,
	std::vector<FString>& OutStaged)
{
	const auto fold = [] (const std::filesystem::path& Path)
	{
		return FString::FromPath(Path.lexically_normal().make_preferred()).FoldCase();
	};
	const FString setting = assets::SAssetEditorSettings::FromConfig(Context.GetConfig()).VcsProvider;
	std::vector<std::filesystem::path> asked;
	for (const assets::MountId id : Run.OwnMounts)
	{
		const assets::SMount* mount = Run.Mounts->Find(id);
		assets::IVcsProvider* provider = Run.FindProvider(id);
		if (mount == nullptr || provider == nullptr || provider->GetName() == "None"
			|| std::find(asked.begin(), asked.end(), mount->OwnerRoot) != asked.end())
		{
			continue;
		}
		asked.push_back(mount->OwnerRoot);
		const std::unique_ptr<assets::IVcsProvider> rootProvider =
			assets::MakeVcsProvider(setting, FString::FromPath(mount->OwnerRoot));
		if (rootProvider == nullptr || rootProvider->GetName() == "None")
		{
			continue;
		}
		std::vector<FString> staged;
		if (const assets::SVcsResult result = rootProvider->GetStaged(staged); result.Error != assets::EVcsError::None)
		{
			return Context.Fail(ExitInternalError, FString::Format("{} --staged: {}", Verb, result.Message));
		}
		FStringSet folded;
		for (const FString& file : staged)
		{
			folded.insert(fold(file.ToPath()));
			OutStaged.push_back(file);
		}
		for (const assets::MountId other : Run.OwnMounts)
		{
			const assets::SMount* sibling = Run.Mounts->Find(other);
			if (sibling != nullptr && sibling->OwnerRoot == mount->OwnerRoot && !sibling->RulesFile.empty()
				&& folded.contains(fold(sibling->RulesFile)))
			{
				OutRuleMounts.push_back(sibling->GetRootMountPath());
			}
		}
		if (folded.contains(fold(assets::GetMigrationsPath(mount->OwnerRoot))))
		{
			OutMigrationRoots.push_back(mount->GetRootMountPath());
		}
	}
	return ExitSuccess;
}

/**
 * The project's schema lock (TYPE002, §6.6 "Checks": `assets validate` for a project), checked against the game module's
 * live types as `schema-lock` checks it. Only in a run over the whole project, or a --staged one that stages the lock
 * itself: a commit of code alone is never refused for a lock its built module may not match yet (the pre-commit hook
 * runs whatever DLL is built). Nothing without the module (the TYPE001 info says so), with --engine (Core's lock is a
 * Core-Test and `schema-lock --engine`'s), or for a module with no named types and no lock.
 */
void CheckProjectLock (
	const CCommandletContext& Context,
	bool bLimited,
	bool bStaged,
	std::span<const FString> StagedFiles,
	std::vector<SDiagnostic>& Out)
{
	if (Context.bEngineOwner || Context.ProjectRoot.empty() || Context.GameModule == nullptr
		|| !Context.GameModule->IsLoaded())
	{
		return;
	}
	const FString& module = Context.GameModule->GetName();
	if (!type_verbs::IsProjectLockChecked(
		bLimited, bStaged, StagedFiles, Context.ProjectRoot / reflect::GetSchemaLockPath(module).ToPath()))
	{
		return;
	}
	type_verbs::SCommittedLockCheck check =
		type_verbs::CheckCommittedLock(reflect::CTypeRegistry::Get(), module, Context.ProjectRoot, "/Project", false);
	Out.insert(
		Out.end(), std::make_move_iterator(check.Problems.begin()), std::make_move_iterator(check.Problems.end()));
}

/**
 * fix's id ledgers (decision 16): each owner root of the run whose mounts have Safety.IdLedger on gets the live redirects
 * its Schemas/Ids.lock.yml lacks (UpdateIdLedger, through the root mount's provider). The ledger is a root's, so a run
 * limited to paths appends what the whole root lacks; a limited run that names nothing appends nothing (Validate). Never
 * in a read-only or guest run (fix refuses those before it opens anything). False: one of them could not be written, and
 * that is said.
 */
bool AppendIdLedgers (const CCommandletContext& Context, const SRegistryRun& Run)
{
	bool bWritten = true;
	std::vector<std::filesystem::path> roots;
	for (const assets::MountId id : Run.OwnMounts)
	{
		const assets::SMount* mount = Run.Mounts->Find(id);
		if (mount != nullptr && std::find(roots.begin(), roots.end(), mount->OwnerRoot) == roots.end())
		{
			roots.push_back(mount->OwnerRoot);
		}
	}
	for (const std::filesystem::path& root : roots)
	{
		std::vector<assets::MountId> mounts;
		assets::IVcsProvider* provider = nullptr;
		for (const assets::MountId id : Run.OwnMounts)
		{
			const assets::SMount* mount = Run.Mounts->Find(id);
			if (mount != nullptr && mount->OwnerRoot == root
				&& Run.Registry->GetRules().GetSafety(mount->Name).bIdLedger)
			{
				provider = mounts.empty() ? Run.FindProvider(id) : provider;
				mounts.push_back(id);
			}
		}
		if (mounts.empty())
		{
			continue;
		}
		const assets::SIdLedgerUpdate update = assets::UpdateIdLedger(root, Run.View(), mounts, provider);
		const FString file = FString::FromPath(assets::GetIdLedgerPath(root));
		if (!update.Error.IsEmpty())
		{
			bWritten = false;
			Context.PrintError(
				FString::Format("fix: the id ledger {} was not written: {}", ToDisplayText(file), update.Error));
		}
		else if (update.bWritten)
		{
			Context.Print(FString::Format(
				"  {:<12} {} ({} entr{} appended)", "IdLedger", ToDisplayText(file), update.Added,
				update.Added == 1u ? "y" : "ies"));
		}
		Context.PrintJson(CJsonObject()
			.AddString("kind", "ledger")
			.AddString("file", file)
			.AddUInt("added", update.Added)
			.AddBool("written", update.bWritten)
			.AddString("error", update.Error));
	}
	return bWritten;
}

/**
 * fix's row pins: every REF002 in scope (Paths; nullopt: the whole run) whose fix-it is a pin (CollectRowPinFixIts:
 * FindRowPinFix against the live view, the row that took the lost id's place), applied together through ApplyRepairs as the
 * problems panel's Repair applies one: the pins of one table in one op, and one look of the lifecycle after them all. Each
 * pin is printed as a repair, applied, refused or not run - with the reason the planner or the writer gave. Returns how many
 * were applied.
 */
uint32 ApplyRowPins (
	CCommandletContext& Context,
	SRegistryRun& Run,
	std::optional<std::span<const FString>> Paths,
	assets::SRepairReport& Report)
{
	assets::CAssetRepairs& repairs = *Run.Registry->GetRepairs();
	const std::vector<assets::SLifecycleAction> pins = assets::CollectRowPinFixIts(Run.View(), repairs, Paths);
	if (pins.empty())
	{
		return 0u;
	}
	const assets::SRepairReport report = assets::ApplyRepairs(*Run.Registry, pins);
	uint32 applied = 0u;
	for (const assets::SLifecycleAction& pin : pins)
	{
		const assets::ERepairOutcome outcome = assets::GetRepairOutcome(report, pin);
		const bool bApplied = outcome == assets::ERepairOutcome::Applied;
		const FStringView outcomeName = bApplied ? FStringView("applied")
			: outcome == assets::ERepairOutcome::Refused ? FStringView("refused")
			: FStringView("not-run");
		applied += bApplied ? 1u : 0u;
		Report.Refused += outcome == assets::ERepairOutcome::Refused ? 1u : 0u;
		// Why it was not applied: the first problem about its table (the plan's come first: TYPE005, no such row, the
		// writer's refusal), whatever its code.
		FString why;
		if (!bApplied)
		{
			const auto found = std::find_if(
				report.Problems.begin(), report.Problems.end(),
				[&] (const SDiagnostic& Problem) { return Problem.Subject == pin.Path; });
			why = found != report.Problems.end()
				? (found->Code != 0u
					? FString::Format("{}: {}", FormatDiagnosticCode(found->Code), found->Message)
					: found->Message)
				: FString();
		}
		Context.Print(FString::Format(
			"  {:<12} {}#{} $id: ${:016x}{}", "PinRow", ToDisplayText(pin.Path), pin.Row, pin.Pin,
			bApplied ? FString() : FString::Format("  ({}{}{})", outcomeName, why.IsEmpty() ? "" : ": ", why)));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "repair")
			.AddString("action", "PinRow")
			.AddString("path", pin.Path)
			.AddString("row", pin.Row)
			.AddString("pin", FString::Format("${:016x}", pin.Pin))
			.AddString("outcome", outcomeName)
			.AddString("reason", why));
	}
	Report.Applied += applied;
	for (const SDiagnostic& problem : report.Problems)
	{
		const bool bAboutAPin = std::any_of(
			pins.begin(), pins.end(),
			[&] (const assets::SLifecycleAction& Pin) { return Pin.Path == problem.Subject; });
		if ((problem.Code == 0u || problem.Code == assets::Vcs002) && bAboutAPin
			&& std::find(Report.Problems.begin(), Report.Problems.end(), problem) == Report.Problems.end())
		{
			Report.Problems.push_back(problem);
		}
	}
	return applied;
}

// The GUID a source's meta gives its record now ("" for none).
FString GuidOf (const assets::CRegistryView& View, FStringView Source)
{
	const std::optional<assets::SStoredFile> stored = assets::FindStoredFile(View, Source);
	return stored.has_value() && stored->MetaState == assets::EMetaState::Paired ? stored->Guid.ToString() : FString();
}

// The writer of the run's own root, for the operation that its journal holds. bHoldsLock: the run may end it.
[[nodiscard]] assets::CAssetWriter MakeOwnWriter (
	const CCommandletContext& Context,
	const assets::CMountTable& Mounts,
	std::span<const std::pair<assets::MountId, assets::IVcsProvider*>> Providers,
	bool bHoldsLock)
{
	assets::SAssetWriterDesc desc;
	desc.Mounts = &Mounts;
	desc.OwnerRoot = Context.GetMountRoot();
	desc.Providers.assign(Providers.begin(), Providers.end());
	desc.bHoldsLock = bHoldsLock;
	return assets::CAssetWriter(std::move(desc));
}

// A row for each undo folder that has the only copy of a file, for as long as it is there.
void AddKeptFolders (
	const CCommandletContext& Context,
	const assets::CMountTable& Mounts,
	std::vector<SDiagnostic>& Out)
{
	FString error;
	const std::optional<assets::SOpJournalEntry> unfinished =
		MakeOwnWriter(Context, Mounts, {}, false).GetUnfinished(&error);
	if (!error.IsEmpty())
	{
		return;   // whose files the operation there needs, nobody knows
	}
	for (const assets::KeptFolder_D& folder : assets::FindKeptFolders(Context.GetMountRoot(), unfinished))
	{
		Out.push_back(assets::MakeKeptFolderProblem(folder, Context.GetMountRoot(), Mounts));
	}
}

/**
 * fix --retry and fix --abandon: what the two buttons of the problems panel do with an operation that waits for a person
 * (CAssetWriter::FinishByItself). It opens no registry and repairs nothing else, so what it says is about that operation alone.
 */
int32 EndUnfinishedOperation (CCommandletContext& Context, bool bRetry)
{
	const FStringView option = bRetry ? "fix --retry" : "fix --abandon";
	if (Context.bReadOnly)
	{
		return Context.Fail(
			ExitUsage, FString::Format("{} is no read-only run (--ci, -Assets:ReadOnly=1): it changes files", option));
	}
	if (!Context.Arguments.empty())
	{
		return Context.Fail(
			ExitUsage,
			FString::Format("{}: takes no paths, since it is about the one operation that is unfinished", option));
	}
	const assets::CMountTable mounts = ResolveRunMounts(Context);
	std::vector<assets::MountId> own;
	for (const assets::SMount& mount : mounts.GetMounts())
	{
		if ((mount.Kind == assets::EMountKind::Engine) == Context.bEngineOwner)
		{
			own.push_back(mount.Id);
		}
	}
	assets::CVcsProviderSet providers;
	providers.DetectNow(mounts, own, assets::SAssetEditorSettings::FromConfig(Context.GetConfig()).VcsProvider);
	const std::vector<std::pair<assets::MountId, assets::IVcsProvider*>> list = providers.GetProviders();
	assets::CAssetWriter writer = MakeOwnWriter(Context, mounts, list, true);

	FString error;
	const std::optional<assets::SOpJournalEntry> unfinished = writer.GetUnfinished(&error);
	if (!unfinished.has_value() && (error.IsEmpty() || bRetry))
	{
		if (!error.IsEmpty())
		{
			return Context.Fail(ExitProblems, FString::Format("{}: {}", option, error));
		}
		Context.Print(FString::Format("Nothing is unfinished in {}", Context.GetMountName()));
		Context.PrintJson(CJsonObject().AddString("kind", "operation").AddString("outcome", "none"));
		return ExitSuccess;
	}
	const FString what = unfinished.has_value() ? assets::DescribeOp(unfinished->Op) : FString("the damaged operation");
	assets::SAssetWriteReport report;
	assets::SOpJournalEntry left;
	if (bRetry)
	{
		Context.Print(FString::Format("Finishing {} that an earlier run left unfinished", what));
	}
	if (bRetry ? !writer.RollForward(report, &error) : !writer.Abandon(left, report, &error))
	{
		return Context.Fail(
			ExitProblems,
			report.bAsksPerson
				? FString::Format("{}: {}", option, assets::DescribeWaitingOp(unfinished->Op, error))
				: FString::Format("{}: {} could not be ended: {}", option, what, error));
	}
	if (unfinished.has_value())
	{
		// Nobody undoes it.
		if (FString stays; !assets::RemoveUndoFolder(
			Context.GetMountRoot(), assets::GetUndoFolder(Context.GetMountRoot(), unfinished->Op.Id), &stays))
		{
			Context.Print("  " + stays);
		}
	}
	const std::vector<assets::LeftFile_D> stays = assets::ListLeft(report);
	for (const assets::LeftFile_D& file : stays)
	{
		Context.Print("  " + file.Why);
	}
	if (!bRetry)
	{
		const std::pair<const std::vector<FString>&, FStringView> lists[] = {
			{ report.PutBack, "was gone, and was put back" }, { report.PutAway, "is in the stash" },
			{ report.Gone, "is gone" }
		};
		for (const auto& [files, state] : lists)
		{
			for (const FString& file : files)
			{
				const bool bJoined = &files == &report.PutBack && std::ranges::contains(report.Joined, file);
				Context.Print(FString::Format(
					"  '{}' {}", unicode::ToDisplayText(file),
					bJoined ? FStringView("was apart from its file, and was put beside it") : state));
			}
		}
	}
	if (report.Apart != 0u)
	{
		Context.Print(FString::Format("  {}", assets::DescribeApart(report.Apart)));
	}
	if (!report.Binned.empty())
	{
		Context.Print(FString::Format("  {}", assets::DescribeBinned(report.Binned.size())));
	}
	const FStringView outcome = bRetry ? "finished" : "abandoned";
	Context.Print(
		bRetry
			? FString::Format("Finished {}{}{}", what, stays.empty() ? "" : ": ", assets::DescribeLeft(report))
			: FString::Format(
				"Abandoned {}: {}", what,
				report.PutBack.empty()
					? FString("every file stays as it is")
					: assets::DescribePutBack(report.PutBack.size(), report.Joined.size())));
	Context.PrintJson(CJsonObject()
		.AddString("kind", "operation")
		.AddString("outcome", outcome)
		.AddString("operation", what)
		.AddUInt("left", stays.size()));
	return stays.empty() ? ExitSuccess : ExitProblems;
}

/**
 * validate [paths] [--staged] [--quick] [--fix] [--ci], and fix [paths] (bFix): one implementation (edit [8]). The lifecycle
 * runs over the scope first - reporting only, or with the safe repairs for a fix - then RunValidation lists what the
 * registry and the V-only rules find there.
 */
int32 Validate (CCommandletContext& Context, FStringView Verb, bool bFix)
{
	const bool bStaged = Context.HasOption("staged");
	const bool bQuick = Context.HasOption("quick");
	if (bFix && Context.bGuest)
	{
		return Context.Fail(
			ExitOwned,
			FString::Format(
				"{} owns {}: {} writes metas, so it does not run as a read-only guest; close it, or run "
				"validate",
				Context.Owner, Context.GetMountName(), Verb),
			CJsonObject().AddString("owner", Context.Owner).AddString("mount", Context.GetMountName()));
	}
	if (bFix && Context.bReadOnly)
	{
		return RefuseReadOnly(Context, Verb);
	}
	if (bFix && bQuick)
	{
		return Context.Fail(
			ExitUsage,
			FString::Format(
				"{}: --quick hashes no content for the lifecycle, and a meta's GUID is derived from its "
				"content: drop --quick",
				Verb));
	}
	if (bStaged && !Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, FString::Format("{}: --staged or paths, not both", Verb));
	}

	SRegistryRun run;
	if (const int32 result = OpenRegistry(
			Context, Verb, { .bWriter = bFix, .bLifecycle = true, .bRepairs = bFix, .bDdcIfOpens = true }, run);
		result != ExitSuccess)
	{
		return result;
	}
	std::vector<FString> paths;
	if (const int32 result = ResolveOwnFiles(Context, Verb, run, paths); result != ExitSuccess)
	{
		return result;
	}
	// A run that is limited to nothing finds nothing, and a mistyped path would pass every check for ever.
	for (const FString& path : paths)
	{
		if (!IsAnythingAt(run, path))
		{
			return Context.Fail(ExitUsage, FString::Format("{}: there is no {}", Verb, ToDisplayText(path)));
		}
	}
	std::vector<FString> stagedRuleMounts;
	std::vector<FString> stagedMigrationRoots;
	std::vector<FString> stagedOutside;   // --staged: what is staged outside the mounts' content (the schema lock, for one)
	const bool bLimited = bStaged || !paths.empty();
	if (bStaged)
	{
		// The files the VCS has staged (Git: `git diff --cached`), as the hook commits them; a mount whose provider stages
		// nothing (None) is validated whole (edit [8]).
		for (const assets::MountId mount : run.OwnMounts)
		{
			assets::IVcsProvider* provider = run.FindProvider(mount);
			if (provider == nullptr || provider->GetName() == "None")
			{
				paths.push_back(run.Mounts->Find(mount)->GetRootMountPath());
				continue;
			}
			std::vector<FString> staged;
			const assets::SVcsResult result = provider->GetStaged(staged);
			if (result.Error != assets::EVcsError::None)
			{
				return Context.Fail(ExitInternalError, FString::Format("{} --staged: {}", Verb, result.Message));
			}
			for (const FString& file : staged)
			{
				if (const std::optional<FString> path = run.Mounts->ToMountPath(file.ToPath()); path.has_value())
				{
					paths.push_back(*path);
				}
			}
		}
		if (const int32 result =
			FindStagedOutsideContent(Context, Verb, run, stagedRuleMounts, stagedMigrationRoots, stagedOutside);
			result != ExitSuccess)
		{
			return result;
		}
	}

	assets::CAssetRepairs& repairs = *run.Registry->GetRepairs();
	assets::SRepairReport report;
	bool bLedgersWritten = true;
	if (!bLimited || !paths.empty())
	{
		assets::SRepairOptions options;
		options.Paths = bLimited ? paths : run.GetOwnRoots();
		if (bFix)
		{
			options.Kinds.assign(std::begin(assets::SafeFixKinds), std::end(assets::SafeFixKinds));
		}
		options.bNoHashing = bQuick;
		report = repairs.RunNow(options);
	}
	if (bFix)
	{
		const assets::CRegistryView& view = run.View();
		for (const assets::SLifecycleAction& action : report.Planned)
		{
			// Each as what it was: a refused one's op was refused (VCS002) or failed, perhaps with a part written, and what
			// stopped it is among what remains.
			const assets::ERepairOutcome outcome = assets::GetRepairOutcome(report, action);
			const bool bApplied = outcome == assets::ERepairOutcome::Applied;
			const bool bRefused = outcome == assets::ERepairOutcome::Refused;
			const FStringView outcomeName = bApplied ? FStringView("applied")
				: bRefused ? FStringView("refused")
				: FStringView("not-run");
			const FStringView reason = bRefused ? assets::DescribeRefusal(report, action) : FStringView();
			const FString note =
				bApplied ? FString() : FString::Format("  ({}{}{})", outcomeName, bRefused ? ": " : "", reason);
			Context.Print(
				FString::Format("  {:<12} {}{}", enum_::ToString(action.Kind), ToDisplayText(action.Path), note));
			const FString guid =
				bApplied && action.Kind == assets::ELifecycleAction::CreateMeta ? GuidOf(view, action.Path) : FString();
			Context.PrintJson(CJsonObject()
				.AddString("kind", "repair")
				.AddString("action", enum_::ToString(action.Kind))
				.AddString("path", action.Path)
				.AddString("to", action.ToPath)
				.AddString("outcome", outcomeName)
				.AddString("guid", guid)
				.AddString("reason", reason));
		}
		// The REF002 row pins (the problems panel's Apply), then the id ledgers, which list the pins just written. A
		// limited run that names nothing (`--staged` with nothing staged) has nothing to pin and no ledger to append.
		if (!bLimited || !paths.empty())
		{
			(void)ApplyRowPins(
				Context, run, bLimited ? std::optional<std::span<const FString>>(paths) : std::nullopt, report);
			bLedgersWritten = AppendIdLedgers(Context, run);
		}
		Context.Print(FString::Format("Repaired {}, refused {}", report.Applied, report.Refused));
	}

	assets::SValidateOptions options;
	options.Mounts = run.Mounts.get();
	options.Rules = &run.Registry->GetRules();
	options.Scope = run.OwnMounts;
	if (bLimited)
	{
		options.Paths = paths;
	}
	assets::CodeScan_D code = ScanRunCode(run);
	options.CodeUses =
		std::make_shared<const std::vector<assets::CodeUse_D>>(assets::ResolveCodeUses(code, run.View()));
	// A staged source file is limited to like an asset, by its absolute path (ValidateCode.cpp).
	std::vector<std::filesystem::path> stagedCode;
	for (const FString& file : stagedOutside)
	{
		const std::filesystem::path path = platform::NormalizePath(file.ToPath());
		if (assets::IsCodeFileName(FString::FromPath(path.filename())))
		{
			options.Paths->push_back(FString::FromPath(path, EPathStyle::Generic));
			stagedCode.push_back(path);
		}
	}
	// One that cannot be read, or a folder, is the matter of the whole mount and of a commit that has something of it.
	if (bLimited && std::find(paths.begin(), paths.end(), Context.GetMountName()) == paths.end())
	{
		std::erase_if(code.Unread, [&stagedCode] (const FString& Unread)
		{
			return std::none_of(
				stagedCode.begin(), stagedCode.end(),
				[&Unread] (const std::filesystem::path& Path) { return platform::IsAtOrBelow(Path, Unread.ToPath()); });
		});
	}
	options.UnreadCode = std::move(code.Unread);
	options.StagedRuleMounts = std::move(stagedRuleMounts);
	options.StagedMigrationRoots = std::move(stagedMigrationRoots);
	options.bQuick = bQuick;
	options.Providers = run.Providers->GetProviders();
	// A project run without its game module's types: one TYPE001 info for what it could not check, and no lock check.
	if (!Context.bEngineOwner && !Context.ProjectRoot.empty()
		&& (Context.GameModule == nullptr || !Context.GameModule->IsLoaded()))
	{
		options.MissingGameModule = type_verbs::DescribeMissingGameModule(Context);
	}
	std::vector<SDiagnostic> problems;
	assets::RunValidation(run.View(), options, problems);
	CheckProjectLock(Context, bLimited, bStaged, stagedOutside, problems);
	// Whatever the run is limited to: until a person has decided, half of an operation's files are not where they belong.
	if (FString waiting = DescribeWaitingOperation(Context); !waiting.IsEmpty())
	{
		SDiagnostic& problem = problems.emplace_back();
		problem.Severity = ESeverity::Error;
		problem.Subject = Context.GetMountName();
		problem.Message = std::move(waiting);
	}
	// Neither a commit nor a part of the content has anything to do with them.
	if (!bLimited)
	{
		AddKeptFolders(Context, *run.Mounts, problems);
	}
	// A refusal of this run's plan (a file it does not write) is no registry problem, and neither is one of a row pin: shown
	// once, with the rest.
	for (const SDiagnostic& plan : report.Problems)
	{
		if ((plan.Code == 0u || plan.Code == assets::Vcs002)
			&& std::none_of(problems.begin(), problems.end(), [&] (const SDiagnostic& Problem)
			{
				return Problem == plan || (plan.Code != 0u && Problem.Code == plan.Code && Problem.Subject == plan.Subject);
			}))
		{
			problems.push_back(plan);
		}
	}

	Context.Print(
		problems.empty()
			? FString(bFix ? "What remains: nothing" : "Problems: none")
			: FString(bFix ? "What remains:" : "Problems:"));
	for (const SDiagnostic& problem : problems)
	{
		PrintProblem(Context, problem);
	}
	const assets::SValidationCounts counts = assets::CountValidation(problems);
	const bool bAllowed = assets::IsValidationClean(counts, Context.bCi);
	const bool bClean = bAllowed && bLedgersWritten;
	Context.Print(FString::Format(
		"{}: {} error(s), {} warning(s), {} info{}{}", DescribeMounts(*run.Mounts), counts.Errors, counts.Warnings,
		counts.Infos,
		bAllowed ? "" : (Context.bCi && counts.Errors == 0u ? ": not clean (--ci allows no warning)" : ""),
		bLedgersWritten ? "" : ": the id ledger was not written"));
	// M9c decision 41: "translated" (validate builds nothing) and the "tools" counters, last.
	CJsonObject summary;
	summary.AddString("kind", "summary")
		.AddString("verb", Verb)
		.AddUInt("errors", counts.Errors)
		.AddUInt("warnings", counts.Warnings)
		.AddUInt("infos", counts.Infos)
		.AddBool("clean", bClean)
		.AddBool("staged", bStaged)
		.AddBool("quick", bQuick)
		.AddUInt("repaired", report.Applied)
		.AddUInt("refused", report.Refused)
		.AddUInt("translated", 0u);
	Context.PrintJson(AddToolCounters(summary));
	return bClean ? ExitSuccess : ExitProblems;
}
}


FString DescribeWaitingOperation (const CCommandletContext& Context)
{
	const assets::CMountTable mounts = ResolveRunMounts(Context);
	assets::SAssetOp op;
	const FString why = MakeOwnWriter(Context, mounts, {}, false).GetWhyItWaits(&op);
	return why.IsEmpty() ? FString() : assets::DescribeWaitingOp(op, why);
}

// validate [paths] [--staged] [--quick] [--fix] [--ci]
int32 RunValidate (CCommandletContext& Context)
{
	return Validate(Context, "validate", Context.HasOption("fix"));
}

// fix [paths]: validate --fix under another name (§13.2). fix --retry | --abandon: EndUnfinishedOperation.
int32 RunFix (CCommandletContext& Context)
{
	const bool bRetry = Context.HasOption("retry");
	const bool bAbandon = Context.HasOption("abandon");
	if (bRetry && bAbandon)
	{
		return Context.Fail(ExitUsage, "fix: --retry or --abandon, not both");
	}
	return bRetry || bAbandon ? EndUnfinishedOperation(Context, bRetry) : Validate(Context, "fix", true);
}

// new-meta <file...>: a meta now for each file named; a file that has one is an error, and then nothing is written.
int32 RunNewMeta (CCommandletContext& Context)
{
	if (Context.Arguments.empty())
	{
		return Context.Fail(
			ExitUsage, "new-meta: takes one or more files (new-meta <file...>): mount paths or paths on disk");
	}
	if (Context.bReadOnly)
	{
		return RefuseReadOnly(Context, "new-meta");
	}
	SRegistryRun run;
	if (const int32 result = OpenRegistry(
			Context, "new-meta", { .bWriter = true, .bLifecycle = true, .bRepairs = true, .bDdcIfOpens = true }, run);
		result != ExitSuccess)
	{
		return result;
	}
	std::vector<FString> paths;
	if (const int32 result = ResolveOwnFiles(Context, "new-meta", run, paths); result != ExitSuccess)
	{
		return result;
	}
	const assets::SNewMetasResult result = assets::NewMetas(*run.Registry, paths);
	const assets::CRegistryView& view = run.View();
	for (const FString& source : result.Created)
	{
		const FString guid = GuidOf(view, source);
		Context.Print(FString::Format("  created  {}  {{{}}}", ToDisplayText(assets::GetMetaPath(source)), guid));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "meta")
			.AddString("path", source)
			.AddString("meta", assets::GetMetaPath(source))
			.AddString("guid", guid));
	}
	for (const SDiagnostic& problem : result.Problems)
	{
		PrintProblem(Context, problem);
	}
	Context.Print(
		result.bRefused
			? FString("new-meta: nothing written")
			: FString::Format("{} meta(s) created", result.Created.size()));
	Context.PrintJson(CJsonObject()
		.AddString("kind", "summary")
		.AddString("verb", "new-meta")
		.AddUInt("created", result.Created.size())
		.AddBool("refused", result.bRefused));
	const bool bFailed = std::any_of(
		result.Problems.begin(), result.Problems.end(),
		[] (const SDiagnostic& Problem) { return Problem.Severity == ESeverity::Error; });
	return bFailed ? ExitProblems : ExitSuccess;
}


namespace
{
// What a migrate step reports (SMigrateContext::Output), on the run's streams.
class CCommandletMigrateOutput final : public assets::IMigrateOutput
{
public:
	explicit CCommandletMigrateOutput (const CCommandletContext& InContext)
		: Context(InContext)
	{}

	virtual void Print (FStringView Line) override { Context.Print(Line); }
	virtual void PrintJson (const CJsonObject& Object) override { Context.PrintJson(Object); }
	virtual void PrintError (FStringView Line) override { Context.PrintError(Line); }

private:
	const CCommandletContext& Context;
};


// What became of one part of a step that migrates per kind: its line, and its object for the summary's `parts`.
CJsonObject PrintMigratePart (const CCommandletContext& Context, const assets::SMigratePartResult& Part, bool bDryRun)
{
	if (Part.bSkipped)
	{
		Context.Print(FString::Format("  {}: already recorded", Part.Recorded));
	}
	else
	{
		const FString record = Part.bWasRecorded ? FString("recorded before")
			: Part.bRecorded ? FString("recorded")
			: bDryRun ? FString("a dry run: nothing written")
			: FString("not recorded");
		Context.Print(FString::Format(
			"  {}: {} file(s) {}, {} refused, {}", Part.Recorded, Part.Changed, bDryRun ? "to write" : "written",
			Part.Refused, record));
	}
	return CJsonObject()
		.AddString("part", Part.Recorded)
		.AddUInt("changed", Part.Changed)
		.AddUInt("refused", Part.Refused)
		.AddBool("complete", Part.bComplete)
		.AddBool("recorded", Part.bRecorded)
		.AddBool("skipped", Part.bSkipped);
}

/**
 * One step's end, after its own lines: the files it left for a person, its problems, its error, a line per part of a step
 * that migrates per kind, then its summary (with --json the parts are in it). A step a dry run did not preview (WaitsFor:
 * the earlier step that would write first, RunMigrations) is its summary alone.
 */
void PrintMigrateStep (
	const CCommandletContext& Context,
	FStringView Root,
	const assets::SMigrationStep& Step,
	const assets::SMigrateResult& Result,
	const assets::SMigrationStep* WaitsFor,
	bool bDryRun)
{
	if (WaitsFor != nullptr)
	{
		Context.Print(FString::Format(
			"migrate {} ({}): not previewed: it runs over what migrate {} writes (run that, then preview this step)",
			Step.Name, Root, WaitsFor->Name));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "summary")
			.AddString("step", Step.Name)
			.AddString("root", Root)
			.AddUInt("changed", 0u)
			.AddUInt("refused", 0u)
			.AddBool("complete", false)
			.AddBool("recorded", Result.bRecorded)
			.AddBool("skipped", true)
			.AddString("waitsFor", WaitsFor->Name)
			.AddBool("dryRun", bDryRun)
			.AddObjectArray("parts", {}));
		return;
	}
	for (const FString& refused : Result.Refused)
	{
		Context.Print(FString::Format("  refused  {} (left as it is: it needs a person)", ToDisplayText(refused)));
		Context.PrintJson(
			CJsonObject().AddString("kind", "refused").AddString("step", Step.Name).AddString("path", refused));
	}
	for (const SDiagnostic& problem : Result.Problems)
	{
		PrintProblem(Context, problem);
	}
	if (!Result.Error.IsEmpty())
	{
		Context.PrintError(FString::Format("migrate {}: {}", Step.Name, Result.Error));
	}
	std::vector<CJsonObject> parts;
	for (const assets::SMigratePartResult& part : Result.Parts)
	{
		parts.push_back(PrintMigratePart(Context, part, bDryRun));
	}
	const FString record = Result.bRecorded
			? (Result.bWasRecorded
				? FString::Format("{} already lists it", assets::MigrationsFile)
				: FString::Format("recorded in {}", assets::MigrationsFile))
		: bDryRun ? FString("a dry run: nothing written")
		: !Result.Error.IsEmpty() ? FString("not recorded")
		: FString::Format("not recorded: {} file(s) left as they are", Result.Refused.size());
	Context.Print(FString::Format(
		"migrate {} ({}): {} file(s) {}, {}", Step.Name, Root, Result.Changed, bDryRun ? "to write" : "written",
		record));
	Context.PrintJson(CJsonObject()
		.AddString("kind", "summary")
		.AddString("step", Step.Name)
		.AddString("root", Root)
		.AddUInt("changed", Result.Changed)
		.AddUInt("refused", Result.Refused.size())
		.AddBool("complete", Result.bComplete)
		.AddBool("recorded", Result.bRecorded)
		.AddBool("skipped", false)
		.AddString("waitsFor", "")
		.AddBool("dryRun", bDryRun)
		.AddObjectArray("parts", parts));
}
}


/**
 * migrate <step>|--all [--dry-run] [--material-uses=<file>[,<file>...]]: the content migrations §14.8 lists, through the
 * step table (Migrations.h; M7 decisions 17-19), each recording itself (or each available part) in the root's
 * Schemas/Migrations.yml once complete. A named step runs whatever the root records; --all runs every pending step and
 * part in order and names the ones recorded already; a step this engine cannot run yet names its milestone. --dry-run
 * previews no step after one that would write (each waits for it). --material-uses gives the material steps the
 * recordings they compare over, texture-colorspaces the default-string uses it takes from them (M8 decision 27), and
 * model-materials the ownership of each `_mat<N>` document and the call sites it compares (M9a decision 39). Core plans
 * and runs (PlanMigrations, RunMigrations); this prints.
 */
int32 RunMigrate (CCommandletContext& Context)
{
	const bool bAll = Context.HasOption("all");
	const bool bDryRun = Context.HasOption("dry-run");
	if (bAll == !Context.Arguments.empty() || Context.Arguments.size() > 1u)
	{
		FString steps;
		for (const assets::SMigrationStep& step : assets::GetMigrationSteps())
		{
			steps += steps.IsEmpty() ? "" : ", ";
			steps += step.Name;
		}
		return Context.Fail(
			ExitUsage,
			FString::Format(
				"migrate: takes one step or --all (migrate <step>|--all [--dry-run] "
				"[--material-uses=<file>[,<file>...]]; the steps: {})",
				steps));
	}
	std::vector<std::filesystem::path> materialUses;
	if (Context.HasOption("material-uses") || Context.FindOption("material-uses").has_value())
	{
		const std::optional<FString> value = Context.FindOption("material-uses");
		std::error_code ec;
		const std::filesystem::path base = std::filesystem::current_path(ec);
		FString error;
		if (!value.has_value() || !assets::ParseMaterialUseFiles(*value, base, materialUses, error))
		{
			return Context.Fail(
				ExitUsage,
				FString::Format(
					"migrate --material-uses: {}",
					value.has_value()
						? error.View()
						: FStringView(
							"names no file (--material-uses=<file>[,<file>...], each a material-use recording)")));
		}
	}
	const assets::SMigratePlan plan =
		assets::PlanMigrations(bAll ? FStringView() : Context.Arguments[0].View(), Context.GetMountRoot());
	if (!plan.UsageError.IsEmpty())
	{
		return Context.Fail(ExitUsage, plan.UsageError);
	}
	if (Context.bReadOnly && !bDryRun)
	{
		return RefuseReadOnly(Context, "migrate");
	}
	if (!plan.InternalError.IsEmpty())
	{
		return Context.Fail(ExitInternalError, plan.InternalError);
	}
	if (!plan.Error.IsEmpty())
	{
		return Context.Fail(ExitProblems, FString::Format("migrate: {}", plan.Error));
	}

	const FStringView root = Context.GetMountName();
	for (const assets::SMigrationStep* step : plan.Recorded)
	{
		std::vector<CJsonObject> parts;
		for (const assets::SMigrationPart& part : step->Parts)
		{
			if (part.bAvailable)
			{
				parts.push_back(PrintMigratePart(
					Context,
					{
						.Name = part.Name,
						.Recorded = part.Recorded,
						.bSkipped = true,
						.bComplete = true,
						.bRecorded = true,
						.bWasRecorded = true
					},
					bDryRun));
			}
		}
		Context.Print(FString::Format(
			"migrate {} ({}): {} lists it already: not run (migrate {} runs it again)", step->Name, root,
			assets::MigrationsFile, step->Name));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "summary")
			.AddString("step", step->Name)
			.AddString("root", root)
			.AddUInt("changed", 0u)
			.AddUInt("refused", 0u)
			.AddBool("complete", true)
			.AddBool("recorded", true)
			.AddBool("skipped", true)
			.AddString("waitsFor", "")
			.AddBool("dryRun", bDryRun)
			.AddObjectArray("parts", parts));
	}
	if (plan.Steps.empty())
	{
		return ExitSuccess;
	}

	// A dry run is read-only by request (SCommandlet::ReadOnlyOption): the host took no lock, and its reader writes nothing,
	// neither content nor the registry's own Local/Assets files, and rolls no unfinished operation forward.
	SRegistryRun run;
	const bool bWriter = !Context.bReadOnly && !bDryRun;
	if (const int32 result = OpenRegistry(
			Context, "migrate", { .bWriter = bWriter, .bLifecycle = true, .bRepairs = bWriter, .bDdcIfOpens = true },
			run);
		result != ExitSuccess)
	{
		return result;
	}
	const assets::MountId rootMount = Context.bEngineOwner ? assets::EngineMountId : assets::ProjectMountId;
	CCommandletMigrateOutput output(Context);
	assets::SMigrateContext migrate;
	migrate.Root = Context.GetMountRoot();
	migrate.RootMountPath = root;
	migrate.bEngine = Context.bEngineOwner;
	migrate.Mounts = run.Mounts.get();
	migrate.OwnMounts = run.OwnMounts;
	migrate.Registry = run.Registry.get();
	migrate.Provider = run.FindProvider(rootMount);
	migrate.Writer =
		run.Registry->GetRepairs() != nullptr ? run.Registry->GetRepairs()->GetWriterOf(rootMount) : nullptr;
	migrate.bDryRun = bDryRun;
	migrate.MaterialUseFiles = materialUses;
	migrate.Output = &output;
	migrate.ProjectSalt = run.Lifecycle != nullptr ? run.Lifecycle->ProjectSalt.View() : FStringView();
	migrate.SkipParts = plan.RecordedParts;
	const bool bComplete = assets::RunMigrations(plan.Steps, migrate, [&] (
		const assets::SMigrationStep& Step,
		const assets::SMigrateResult& Result,
		const assets::SMigrationStep* WaitsFor)
	{
		PrintMigrateStep(Context, root, Step, Result, WaitsFor, bDryRun);
	});
	return bComplete ? ExitSuccess : ExitProblems;
}


namespace
{
constexpr FStringLiteral ResaveUsage = "resave --metas|--type=<T>|--redirected [--drop-unknown=Type.Field]";

/**
 * resave --type=<T>|--redirected [--drop-unknown=Type.Field]: the `.frt` documents of a reflected type, or those
 * `is:redirected` lists, brought to their type's current version and names (upgraders, FormerNames) and written
 * canonically (ResaveDocuments, decision 15), only where those bytes differ, as their own commit.
 */
int32 ResaveDocumentsVerb (
	CCommandletContext& Context,
	const assets::SResaveDocumentsOptions& Options,
	FStringView Mode)
{
	SRegistryRun run;
	if (const int32 result = OpenRegistry(
			Context, "resave", { .bWriter = true, .bLifecycle = true, .bRepairs = true, .bDdcIfOpens = true }, run);
		result != ExitSuccess)
	{
		return result;
	}
	if (!Context.bEngineOwner && !Context.ProjectRoot.empty()
		&& (Context.GameModule == nullptr || !Context.GameModule->IsLoaded()))
	{
		Context.PrintError(FString::Format(
			"warning: {}: documents of its types are left as they are (TYPE001)",
			type_verbs::DescribeMissingGameModule(Context)));
	}
	const assets::SResaveDocumentsResult result = assets::ResaveDocuments(*run.Registry, run.OwnMounts, Options);
	for (const FString& document : result.Rewritten)
	{
		Context.Print(FString::Format("  rewritten  {}", ToDisplayText(document)));
		Context.PrintJson(
			CJsonObject().AddString("kind", "document").AddString("path", document).AddBool("rewritten", true));
	}
	for (const FString& document : result.Newer)
	{
		Context.Print(FString::Format(
			"  newer      {} (left as it is: TYPE005, written by a newer build)", ToDisplayText(document)));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "document")
			.AddString("path", document)
			.AddBool("rewritten", false)
			.AddBool("newer", true));
	}
	for (const SDiagnostic& skipped : result.Skipped)
	{
		PrintProblem(Context, skipped);
	}
	for (const SDiagnostic& problem : result.Problems)
	{
		PrintProblem(Context, problem);
	}
	const FString dropped =
		Options.DropUnknown.empty() ? FString() : FString::Format(", {} unknown key(s) dropped", result.Dropped);
	Context.Print(FString::Format(
		"resave {}: {} rewritten, {} already canonical, {} newer (TYPE005), {} left as they are{}", Mode,
		result.Rewritten.size(), result.Canonical, result.Newer.size(), result.Skipped.size(), dropped));
	Context.PrintJson(CJsonObject()
		.AddString("kind", "summary")
		.AddString("verb", "resave")
		.AddString("mode", Mode)
		.AddUInt("rewritten", result.Rewritten.size())
		.AddUInt("canonical", result.Canonical)
		.AddUInt("newer", result.Newer.size())
		.AddUInt("skipped", result.Skipped.size())
		.AddUInt("dropped", result.Dropped));
	return result.Problems.empty() ? ExitSuccess : ExitProblems;
}
}


// resave --metas | --type=<T> | --redirected [--drop-unknown=Type.Field]: one format upgrade per run, each its own commit (§13.2).
// There is no --references (M7 decision 17): `migrate material-refs` converts legacy material references, so the option is
// unknown like any other (exit 2).
int32 RunResave (CCommandletContext& Context)
{
	const bool bMetas = Context.HasOption("metas");
	const bool bType = Context.HasOption("type") || Context.FindOption("type").has_value();
	const bool bRedirected = Context.HasOption("redirected");
	const bool bDrop = Context.HasOption("drop-unknown") || Context.FindOption("drop-unknown").has_value();
	if (int32(bMetas) + int32(bType) + int32(bRedirected) != 1 || !Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, FString::Format("resave: takes one mode ({})", ResaveUsage));
	}
	if (bDrop && bMetas)
	{
		return Context.Fail(
			ExitUsage,
			"resave --drop-unknown: goes with --type or --redirected (unknown keys are a document's, not a meta's)");
	}
	if (Context.bReadOnly)
	{
		return Context.Fail(ExitUsage, "resave writes files: a read-only run (--ci, -Assets:ReadOnly=1) cannot run it");
	}
	if (!bMetas)
	{
		// Names resolve against the types this run registered (Core's, and the game module's when it loaded).
		assets::SResaveDocumentsOptions options;
		FString mode;
		if (bType)
		{
			const std::optional<FString> name = Context.FindOption("type");
			FString error;
			options.Selection = assets::EResaveSelection::Type;
			options.Type = name.has_value() && !name->IsEmpty()
				? assets::ResolveDocumentTypeName(*name, error)
				: reflect::InvalidTypeId;
			if (options.Type == reflect::InvalidTypeId)
			{
				return Context.Fail(
					ExitUsage,
					FString::Format(
						"resave --type: {}",
						name.has_value() && !name->IsEmpty()
							? error.View()
							: FStringView("names no type (--type=Game.Weapon)")));
			}
			const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(options.Type);
			const bool bDocumentType = info != nullptr
				&& (info->Role == reflect::ETypeRole::DataAsset || info->Role == reflect::ETypeRole::TableRow
					|| options.Type == reflect::core_types::Get().DataTable);
			const FStringView typeName = info != nullptr ? info->Name : name->View();
			if (!bDocumentType)
			{
				return Context.Fail(
					ExitUsage,
					FString::Format(
						"resave --type: {} is no data asset or table row type: no document holds it", typeName));
			}
			mode = FString::Format("--type={}", typeName);
		}
		else
		{
			options.Selection = assets::EResaveSelection::Redirected;
			mode = "--redirected";
		}
		if (bDrop)
		{
			const std::optional<FString> fields = Context.FindOption("drop-unknown");
			FString error;
			if (!fields.has_value() || !assets::ParseDropUnknownFields(*fields, options.DropUnknown, error))
			{
				return Context.Fail(
					ExitUsage,
					FString::Format(
						"resave --drop-unknown: {}",
						fields.has_value()
							? error.View()
							: FStringView("names no Type.Field (--drop-unknown=Game.Weapon.OldField)")));
			}
		}
		return ResaveDocumentsVerb(Context, options, mode);
	}

	SRegistryRun run;
	if (const int32 result = OpenRegistry(
			Context, "resave", { .bWriter = true, .bLifecycle = true, .bRepairs = true, .bDdcIfOpens = true }, run);
		result != ExitSuccess)
	{
		return result;
	}
	const assets::SResaveMetasResult result = assets::ResaveMetas(*run.Registry, run.OwnMounts, false);
	for (const FString& meta : result.Rewritten)
	{
		Context.Print(FString::Format("  rewritten  {}", ToDisplayText(meta)));
		Context.PrintJson(CJsonObject().AddString("kind", "meta").AddString("path", meta).AddBool("rewritten", true));
	}
	for (const FString& meta : result.Broken)
	{
		Context.Print(FString::Format("  broken     {} (left as it is: META004)", ToDisplayText(meta)));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "meta")
			.AddString("path", meta)
			.AddBool("rewritten", false)
			.AddBool("broken", true));
	}
	for (const FString& meta : result.Newer)
	{
		Context.Print(
			FString::Format("  newer      {} (left as it is: written by a newer engine)", ToDisplayText(meta)));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "meta")
			.AddString("path", meta)
			.AddBool("rewritten", false)
			.AddBool("newer", true));
	}
	for (const SDiagnostic& problem : result.Problems)
	{
		PrintProblem(Context, problem);
	}
	Context.Print(FString::Format(
		"resave --metas: {} rewritten, {} already canonical, {} broken, {} newer", result.Rewritten.size(),
		result.Canonical, result.Broken.size(), result.Newer.size()));
	Context.PrintJson(CJsonObject()
		.AddString("kind", "summary")
		.AddString("verb", "resave")
		.AddUInt("rewritten", result.Rewritten.size())
		.AddUInt("canonical", result.Canonical)
		.AddUInt("broken", result.Broken.size())
		.AddUInt("newer", result.Newer.size()));
	return result.Problems.empty() ? ExitSuccess : ExitProblems;
}
}
