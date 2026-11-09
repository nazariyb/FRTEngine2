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
 * applies each REF002's row pin (PinRow, through CAssetRepairs::ApplyFix as the problems panel does) and appends the id
 * ledger of each root whose mounts have Safety.IdLedger on. `resave` writes `.frt` documents too: --type=<T> or
 * --redirected, with --drop-unknown=Type.Field (decision 15), each as its own commit.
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
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/Lifecycle.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MetaVerbs.h"
#include "Assets/Meta/Migrations.h"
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
	return Context.Fail(ExitUsage, FString::Format("{} writes metas: a read-only run (--ci, -Assets:ReadOnly=1) cannot run it", Verb));
}

// Positional arguments as mount paths of the run's own mounts. ExitSuccess, or the usage error reported.
int32 ResolveOwnFiles (const CCommandletContext& Context, FStringView Verb, const SRegistryRun& Run, std::vector<FString>& Out)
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
			return Context.Fail(ExitUsage, FString::Format("{}: {} is not in this run's mounts ({}{})", Verb, ToDisplayText(*path),
				Context.bEngineOwner ? "/Engine" : "/Project and its plugins", Context.bEngineOwner ? "" : "; /Engine's need --engine"));
		}
		Out.push_back(*path);
	}
	return ExitSuccess;
}

/**
 * validate --staged: what a commit stages outside every mount's content, which the mounts' providers (rooted at the content
 * directories) never list - each own mount's rule file (Config/Assets.yml, the engine's Core/Config/Assets.yml) and its
 * repository root's Schemas/Migrations.yml. Each repository root is asked once, through a provider rooted there from the
 * same factory and setting as the mounts' (so the hook's GIT_INDEX_FILE holds for it too); a root whose mounts' providers
 * stage nothing (None) is validated whole already. Out: root mount paths, as SValidateOptions names them.
 */
int32 FindStagedOutsideContent (const CCommandletContext& Context, FStringView Verb, const SRegistryRun& Run,
	std::vector<FString>& OutRuleMounts, std::vector<FString>& OutMigrationRoots, std::vector<FString>& OutStaged)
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
void CheckProjectLock (const CCommandletContext& Context, bool bLimited, bool bStaged, std::span<const FString> StagedFiles,
	std::vector<SDiagnostic>& Out)
{
	if (Context.bEngineOwner || Context.ProjectRoot.empty() || Context.GameModule == nullptr || !Context.GameModule->IsLoaded())
	{
		return;
	}
	const FString& module = Context.GameModule->GetName();
	if (!type_verbs::IsProjectLockChecked(bLimited, bStaged, StagedFiles, Context.ProjectRoot / reflect::GetSchemaLockPath(module).ToPath()))
	{
		return;
	}
	type_verbs::SCommittedLockCheck check = type_verbs::CheckCommittedLock(reflect::CTypeRegistry::Get(), module, Context.ProjectRoot, "/Project", false);
	Out.insert(Out.end(), std::make_move_iterator(check.Problems.begin()), std::make_move_iterator(check.Problems.end()));
}

/**
 * fix's id ledgers (decision 16): each owner root of the run whose mounts have Safety.IdLedger on gets the live redirects
 * its Schemas/Ids.lock.yml lacks (UpdateIdLedger, through the root mount's provider). The ledger is a root's, so a run
 * limited to paths appends what the whole root lacks; a limited run that names nothing appends nothing (Validate). Never
 * in a read-only or guest run (fix refuses those before it opens anything).
 */
void AppendIdLedgers (const CCommandletContext& Context, const SRegistryRun& Run)
{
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
			if (mount != nullptr && mount->OwnerRoot == root && Run.Registry->GetRules().GetSafety(mount->Name).bIdLedger)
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
			Context.PrintError(FString::Format("fix: the id ledger {} was not written: {}", ToDisplayText(file), update.Error));
		}
		else if (update.bWritten)
		{
			Context.Print(FString::Format("  {:<12} {} ({} entr{} appended)", "IdLedger", ToDisplayText(file), update.Added, update.Added == 1u ? "y" : "ies"));
		}
		Context.PrintJson(CJsonObject().AddString("kind", "ledger").AddString("file", file).AddUInt("added", update.Added)
			.AddBool("written", update.bWritten).AddString("error", update.Error));
	}
}

/**
 * fix's row pins: every REF002 in scope (Paths; nullopt: the whole run) whose fix-it is a pin (CollectRowPinFixIts:
 * FindRowPinFix against the live view, the row that took the lost id's place), applied together through ApplyFixes as the
 * problems panel's Apply applies one: one planning cycle (the pins of one table in one op) and one cycle after. Each pin is
 * printed as a repair, applied, refused or not run - with the reason the planner or the writer gave. Returns how many were
 * applied.
 */
uint32 ApplyRowPins (CCommandletContext& Context, SRegistryRun& Run, std::optional<std::span<const FString>> Paths, assets::SRepairReport& Report)
{
	assets::CAssetRepairs& repairs = *Run.Registry->GetRepairs();
	const std::vector<assets::SLifecycleAction> pins = assets::CollectRowPinFixIts(Run.View(), repairs, Paths);
	if (pins.empty())
	{
		return 0u;
	}
	const assets::SRepairReport report = repairs.ApplyFixes(pins);
	uint32 applied = 0u;
	for (const assets::SLifecycleAction& pin : pins)
	{
		const assets::ERepairOutcome outcome = assets::GetRepairOutcome(report, pin);
		const bool bApplied = outcome == assets::ERepairOutcome::Applied;
		const FStringView outcomeName = bApplied ? FStringView("applied") : outcome == assets::ERepairOutcome::Refused ? FStringView("refused")
			: FStringView("not-run");
		applied += bApplied ? 1u : 0u;
		Report.Refused += outcome == assets::ERepairOutcome::Refused ? 1u : 0u;
		// Why it was not applied: the first problem about its table (the plan's come first: TYPE005, no such row, the
		// writer's refusal), whatever its code.
		FString why;
		if (!bApplied)
		{
			const auto found = std::find_if(report.Problems.begin(), report.Problems.end(), [&] (const SDiagnostic& Problem)
			{
				return Problem.Subject == pin.Path;
			});
			why = found != report.Problems.end() ? (found->Code != 0u ? FString::Format("{}: {}", FormatDiagnosticCode(found->Code),
				found->Message) : found->Message) : FString();
		}
		Context.Print(FString::Format("  {:<12} {}#{} $id: ${:016x}{}", "PinRow", ToDisplayText(pin.Path), pin.Row, pin.Pin,
			bApplied ? FString() : FString::Format("  ({}{}{})", outcomeName, why.IsEmpty() ? "" : ": ", why)));
		Context.PrintJson(CJsonObject().AddString("kind", "repair").AddString("action", "PinRow").AddString("path", pin.Path)
			.AddString("row", pin.Row).AddString("pin", FString::Format("${:016x}", pin.Pin)).AddString("outcome", outcomeName)
			.AddString("reason", why));
	}
	Report.Applied += applied;
	for (const SDiagnostic& problem : report.Problems)
	{
		const bool bAboutAPin = std::any_of(pins.begin(), pins.end(), [&] (const assets::SLifecycleAction& Pin) { return Pin.Path == problem.Subject; });
		if (problem.Code == 0u && bAboutAPin && std::find(Report.Problems.begin(), Report.Problems.end(), problem) == Report.Problems.end())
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
		return Context.Fail(ExitOwned, FString::Format("{} owns {}: {} writes metas, so it does not run as a read-only guest; close it, or run "
			"validate", Context.Owner, Context.GetMountName(), Verb), CJsonObject().AddString("owner", Context.Owner).AddString("mount", Context.GetMountName()));
	}
	if (bFix && Context.bReadOnly)
	{
		return RefuseReadOnly(Context, Verb);
	}
	if (bFix && bQuick)
	{
		return Context.Fail(ExitUsage, FString::Format("{}: --quick hashes no content for the lifecycle, and a meta's GUID is derived from its "
			"content: drop --quick", Verb));
	}
	if (bStaged && !Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, FString::Format("{}: --staged or paths, not both", Verb));
	}

	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, Verb, { .bWriter = bFix, .bLifecycle = true, .bRepairs = bFix }, run); result != ExitSuccess)
	{
		return result;
	}
	std::vector<FString> paths;
	if (const int32 result = ResolveOwnFiles(Context, Verb, run, paths); result != ExitSuccess)
	{
		return result;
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
		if (const int32 result = FindStagedOutsideContent(Context, Verb, run, stagedRuleMounts, stagedMigrationRoots, stagedOutside);
			result != ExitSuccess)
		{
			return result;
		}
	}

	assets::CAssetRepairs& repairs = *run.Registry->GetRepairs();
	assets::SRepairReport report;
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
			// Each as what it was: a refused one wrote nothing (its VCS002 is among what remains), and one no op ran neither.
			const assets::ERepairOutcome outcome = assets::GetRepairOutcome(report, action);
			const bool bApplied = outcome == assets::ERepairOutcome::Applied;
			const bool bRefused = outcome == assets::ERepairOutcome::Refused;
			const FStringView outcomeName = bApplied ? FStringView("applied") : bRefused ? FStringView("refused") : FStringView("not-run");
			const FString note = bApplied ? FString() : FString::Format("  ({}{})", outcomeName, bRefused ? ": VCS002" : "");
			Context.Print(FString::Format("  {:<12} {}{}", enum_::ToString(action.Kind), ToDisplayText(action.Path), note));
			const FString guid = bApplied && action.Kind == assets::ELifecycleAction::CreateMeta ? GuidOf(view, action.Path) : FString();
			Context.PrintJson(CJsonObject().AddString("kind", "repair").AddString("action", enum_::ToString(action.Kind))
				.AddString("path", action.Path).AddString("to", action.ToPath).AddString("outcome", outcomeName).AddString("guid", guid));
		}
		// The REF002 row pins (the problems panel's Apply), then the id ledgers, which list the pins just written. A
		// limited run that names nothing (`--staged` with nothing staged) has nothing to pin and no ledger to append.
		if (!bLimited || !paths.empty())
		{
			(void)ApplyRowPins(Context, run, bLimited ? std::optional<std::span<const FString>>(paths) : std::nullopt, report);
			AppendIdLedgers(Context, run);
		}
		Context.Print(FString::Format("Repaired {}, refused {} (the VCS or the writer refused: VCS002)", report.Applied, report.Refused));
	}

	assets::SValidateOptions options;
	options.Mounts = run.Mounts.get();
	options.Rules = &run.Registry->GetRules();
	options.Scope = run.OwnMounts;
	if (bLimited)
	{
		options.Paths = paths;
	}
	options.StagedRuleMounts = std::move(stagedRuleMounts);
	options.StagedMigrationRoots = std::move(stagedMigrationRoots);
	options.bQuick = bQuick;
	options.Providers = run.Providers->GetProviders();
	// A project run without its game module's types: one TYPE001 info for what it could not check, and no lock check.
	if (!Context.bEngineOwner && !Context.ProjectRoot.empty() && (Context.GameModule == nullptr || !Context.GameModule->IsLoaded()))
	{
		options.MissingGameModule = type_verbs::DescribeMissingGameModule(Context);
	}
	std::vector<SDiagnostic> problems;
	assets::RunValidation(run.View(), options, problems);
	CheckProjectLock(Context, bLimited, bStaged, stagedOutside, problems);
	// A refusal of this run's plan (a file it does not write) is no registry problem: shown once, with the rest.
	for (const SDiagnostic& plan : report.Problems)
	{
		if (plan.Code == 0u && std::none_of(problems.begin(), problems.end(), [&] (const SDiagnostic& Problem) { return Problem == plan; }))
		{
			problems.push_back(plan);
		}
	}

	Context.Print(problems.empty() ? FString(bFix ? "What remains: nothing" : "Problems: none") : FString(bFix ? "What remains:" : "Problems:"));
	for (const SDiagnostic& problem : problems)
	{
		PrintProblem(Context, problem);
	}
	const assets::SValidationCounts counts = assets::CountValidation(problems);
	const bool bClean = assets::IsValidationClean(counts, Context.bCi);
	Context.Print(FString::Format("{}: {} error(s), {} warning(s), {} info{}", DescribeMounts(*run.Mounts), counts.Errors, counts.Warnings, counts.Infos,
		bClean ? "" : (Context.bCi && counts.Errors == 0u ? ": not clean (--ci allows no warning)" : "")));
	Context.PrintJson(CJsonObject().AddString("kind", "summary").AddString("verb", Verb).AddUInt("errors", counts.Errors).AddUInt("warnings", counts.Warnings)
		.AddUInt("infos", counts.Infos).AddBool("clean", bClean).AddBool("staged", bStaged).AddBool("quick", bQuick)
		.AddUInt("repaired", report.Applied).AddUInt("refused", report.Refused));
	return bClean ? ExitSuccess : ExitProblems;
}
}


// validate [paths] [--staged] [--quick] [--fix] [--ci]
int32 RunValidate (CCommandletContext& Context)
{
	return Validate(Context, "validate", Context.HasOption("fix"));
}

// fix [paths]: validate --fix under another name (§13.2).
int32 RunFix (CCommandletContext& Context)
{
	return Validate(Context, "fix", true);
}

// new-meta <file...>: a meta now for each file named; a file that has one is an error, and then nothing is written.
int32 RunNewMeta (CCommandletContext& Context)
{
	if (Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "new-meta: takes one or more files (new-meta <file...>): mount paths or paths on disk");
	}
	if (Context.bReadOnly)
	{
		return RefuseReadOnly(Context, "new-meta");
	}
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "new-meta", { .bWriter = true, .bLifecycle = true, .bRepairs = true }, run); result != ExitSuccess)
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
		Context.PrintJson(CJsonObject().AddString("kind", "meta").AddString("path", source).AddString("meta", assets::GetMetaPath(source)).AddString("guid", guid));
	}
	for (const SDiagnostic& problem : result.Problems)
	{
		PrintProblem(Context, problem);
	}
	Context.Print(result.bRefused ? FString("new-meta: nothing written") : FString::Format("{} meta(s) created", result.Created.size()));
	Context.PrintJson(CJsonObject().AddString("kind", "summary").AddString("verb", "new-meta").AddUInt("created", result.Created.size())
		.AddBool("refused", result.bRefused));
	return result.Problems.empty() ? ExitSuccess : ExitProblems;
}

/**
 * migrate metas|--all [--dry-run]: the content migrations §14.8 lists, each recording itself in the root's
 * Schemas/Migrations.yml. M4 has `metas`; the later steps name their milestone.
 */
int32 RunMigrate (CCommandletContext& Context)
{
	const bool bAll = Context.HasOption("all");
	const bool bDryRun = Context.HasOption("dry-run");
	if (bAll == !Context.Arguments.empty() || Context.Arguments.size() > 1u)
	{
		return Context.Fail(ExitUsage, "migrate: takes one step or --all (migrate <step>|--all [--dry-run]; the steps: metas, material-refs, documents, "
			"texture-colorspaces, model-materials)");
	}
	std::vector<const assets::SMigrationStep*> steps;
	if (bAll)
	{
		for (const assets::SMigrationStep& step : assets::GetMigrationSteps())
		{
			if (step.bAvailable)
			{
				steps.push_back(&step);
			}
		}
	}
	else
	{
		const assets::SMigrationStep* step = assets::FindMigrationStep(Context.Arguments[0]);
		if (step == nullptr)
		{
			return Context.Fail(ExitUsage, FString::Format("migrate: no step '{}' (metas, material-refs, documents, texture-colorspaces, "
				"model-materials)", Context.Arguments[0]));
		}
		if (!step->bAvailable)
		{
			return Context.Fail(ExitUsage, FString::Format("migrate {}: arrives with {}; this engine has metas", step->Name, step->Milestone));
		}
		steps.push_back(step);
	}
	if (Context.bReadOnly && !bDryRun)
	{
		return RefuseReadOnly(Context, "migrate");
	}

	// A dry run is read-only by request (SCommandlet::ReadOnlyOption): the host took no lock, and its reader writes nothing,
	// neither metas nor the registry's own Local/Assets files, and rolls no unfinished operation forward.
	SRegistryRun run;
	const bool bWriter = !Context.bReadOnly && !bDryRun;
	if (const int32 result = OpenRegistry(Context, "migrate", { .bWriter = bWriter, .bLifecycle = true, .bRepairs = bWriter }, run); result != ExitSuccess)
	{
		return result;
	}
	const assets::MountId rootMount = Context.bEngineOwner ? assets::EngineMountId : assets::ProjectMountId;
	bool bComplete = true;
	for (const assets::SMigrationStep* step : steps)
	{
		// Only `metas` can be available in M4.
		const assets::SMigrateMetasResult result = assets::MigrateMetas(*run.Registry, run.OwnMounts, Context.GetMountRoot(), run.FindProvider(rootMount), bDryRun);
		const assets::CRegistryView& view = run.View();
		uint32 created = 0u;
		for (const assets::SLifecycleAction& action : result.Report.Planned)
		{
			if (action.Kind != assets::ELifecycleAction::CreateMeta)
			{
				continue;
			}
			const FString guid = bDryRun ? (action.Guid.IsValid() ? action.Guid.ToString() : FString("random")) : GuidOf(view, action.Path);
			if (!bDryRun && guid.IsEmpty())
			{
				continue;   // not written after all: among the problems
			}
			++created;
			Context.Print(FString::Format("  {}  {}  {{{}}}", bDryRun ? "would create" : "created", ToDisplayText(assets::GetMetaPath(action.Path)), guid));
			Context.PrintJson(CJsonObject().AddString("kind", "meta").AddString("path", action.Path).AddString("meta", assets::GetMetaPath(action.Path))
				.AddString("guid", guid).AddBool("dryRun", bDryRun));
		}
		for (const FString& remaining : result.Remaining)
		{
			Context.PrintJson(CJsonObject().AddString("kind", "remaining").AddString("path", remaining));
		}
		for (const SDiagnostic& problem : result.Report.Problems)
		{
			// A dry run's META001 is what it would create, listed above.
			const bool bPlanned = problem.Code == assets::Meta001 && std::any_of(result.Report.Planned.begin(), result.Report.Planned.end(),
				[&] (const assets::SLifecycleAction& Action) { return Action.Path == problem.Subject; });
			if (!bPlanned)
			{
				PrintProblem(Context, problem);
			}
		}
		if (!result.Error.IsEmpty())
		{
			Context.PrintError(FString::Format("migrate {}: {}", step->Name, result.Error));
		}
		const FString record = result.bRecorded ? (result.bWasRecorded ? FString::Format("{} already lists it", assets::MigrationsFile)
				: FString::Format("recorded in {}", assets::MigrationsFile))
			: bDryRun ? FString("a dry run: nothing written") : FString::Format("not recorded: {} file(s) still have no meta", result.Remaining.size());
		Context.Print(FString::Format("migrate {}: {} meta(s) {}, {}", step->Name, created, bDryRun ? "to create" : "created", record));
		Context.PrintJson(CJsonObject().AddString("kind", "summary").AddString("step", step->Name).AddUInt("created", created)
			.AddUInt("remaining", result.Remaining.size()).AddBool("recorded", result.bRecorded).AddBool("dryRun", bDryRun));
		bComplete = bComplete && result.Remaining.empty() && result.Error.IsEmpty() && (bDryRun || result.bRecorded);
	}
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
int32 ResaveDocumentsVerb (CCommandletContext& Context, const assets::SResaveDocumentsOptions& Options, FStringView Mode)
{
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "resave", { .bWriter = true, .bLifecycle = true, .bRepairs = true }, run); result != ExitSuccess)
	{
		return result;
	}
	if (!Context.bEngineOwner && !Context.ProjectRoot.empty() && (Context.GameModule == nullptr || !Context.GameModule->IsLoaded()))
	{
		Context.PrintError(FString::Format("warning: {}: documents of its types are left as they are (TYPE001)",
			type_verbs::DescribeMissingGameModule(Context)));
	}
	const assets::SResaveDocumentsResult result = assets::ResaveDocuments(*run.Registry, run.OwnMounts, Options);
	for (const FString& document : result.Rewritten)
	{
		Context.Print(FString::Format("  rewritten  {}", ToDisplayText(document)));
		Context.PrintJson(CJsonObject().AddString("kind", "document").AddString("path", document).AddBool("rewritten", true));
	}
	for (const FString& document : result.Newer)
	{
		Context.Print(FString::Format("  newer      {} (left as it is: TYPE005, written by a newer build)", ToDisplayText(document)));
		Context.PrintJson(CJsonObject().AddString("kind", "document").AddString("path", document).AddBool("rewritten", false).AddBool("newer", true));
	}
	for (const SDiagnostic& skipped : result.Skipped)
	{
		PrintProblem(Context, skipped);
	}
	for (const SDiagnostic& problem : result.Problems)
	{
		PrintProblem(Context, problem);
	}
	const FString dropped = Options.DropUnknown.empty() ? FString() : FString::Format(", {} unknown key(s) dropped", result.Dropped);
	Context.Print(FString::Format("resave {}: {} rewritten, {} already canonical, {} newer (TYPE005), {} left as they are{}", Mode, result.Rewritten.size(),
		result.Canonical, result.Newer.size(), result.Skipped.size(), dropped));
	Context.PrintJson(CJsonObject().AddString("kind", "summary").AddString("verb", "resave").AddString("mode", Mode)
		.AddUInt("rewritten", result.Rewritten.size()).AddUInt("canonical", result.Canonical).AddUInt("newer", result.Newer.size())
		.AddUInt("skipped", result.Skipped.size()).AddUInt("dropped", result.Dropped));
	return result.Problems.empty() ? ExitSuccess : ExitProblems;
}
}

// resave --metas | --type=<T> | --redirected [--drop-unknown=Type.Field]: one format upgrade per run, each its own commit (§13.2).
int32 RunResave (CCommandletContext& Context)
{
	if (Context.HasOption("references") || Context.FindOption("references").has_value())
	{
		return Context.Fail(ExitUsage, FString::Format("resave --references: arrives with M7 (legacy path references, REF007); this engine has {}",
			ResaveUsage));
	}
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
		return Context.Fail(ExitUsage, "resave --drop-unknown: goes with --type or --redirected (unknown keys are a document's, not a meta's)");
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
			options.Type = name.has_value() && !name->IsEmpty() ? assets::ResolveDocumentTypeName(*name, error) : reflect::InvalidTypeId;
			if (options.Type == reflect::InvalidTypeId)
			{
				return Context.Fail(ExitUsage, FString::Format("resave --type: {}", name.has_value() && !name->IsEmpty() ? error.View()
					: FStringView("names no type (--type=Game.Weapon)")));
			}
			const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(options.Type);
			const bool bDocumentType = info != nullptr && (info->Role == reflect::ETypeRole::DataAsset || info->Role == reflect::ETypeRole::TableRow
				|| options.Type == reflect::core_types::Get().DataTable);
			const FStringView typeName = info != nullptr ? info->Name : name->View();
			if (!bDocumentType)
			{
				return Context.Fail(ExitUsage, FString::Format("resave --type: {} is no data asset or table row type: no document holds it", typeName));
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
				return Context.Fail(ExitUsage, FString::Format("resave --drop-unknown: {}", fields.has_value() ? error.View()
					: FStringView("names no Type.Field (--drop-unknown=Game.Weapon.OldField)")));
			}
		}
		return ResaveDocumentsVerb(Context, options, mode);
	}

	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "resave", { .bWriter = true, .bLifecycle = true, .bRepairs = true }, run); result != ExitSuccess)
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
		Context.PrintJson(CJsonObject().AddString("kind", "meta").AddString("path", meta).AddBool("rewritten", false).AddBool("broken", true));
	}
	for (const FString& meta : result.Newer)
	{
		Context.Print(FString::Format("  newer      {} (left as it is: written by a newer engine)", ToDisplayText(meta)));
		Context.PrintJson(CJsonObject().AddString("kind", "meta").AddString("path", meta).AddBool("rewritten", false).AddBool("newer", true));
	}
	for (const SDiagnostic& problem : result.Problems)
	{
		PrintProblem(Context, problem);
	}
	Context.Print(FString::Format("resave --metas: {} rewritten, {} already canonical, {} broken, {} newer", result.Rewritten.size(), result.Canonical,
		result.Broken.size(), result.Newer.size()));
	Context.PrintJson(CJsonObject().AddString("kind", "summary").AddString("verb", "resave").AddUInt("rewritten", result.Rewritten.size())
		.AddUInt("canonical", result.Canonical).AddUInt("broken", result.Broken.size()).AddUInt("newer", result.Newer.size()));
	return result.Problems.empty() ? ExitSuccess : ExitProblems;
}
}
