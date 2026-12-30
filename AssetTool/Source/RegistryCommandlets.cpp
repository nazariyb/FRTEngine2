/**
 * The asset registry's verbs (design §13.2; M3, registry v0, read-only): scan, status, query, refs, referencers,
 * explain, list-rules and dump registry. Each builds its own CAssetRegistry (Assets/AssetRegistry.h) over the
 * mounts of the run - the project's /Engine, /Project and plugins, or /Engine alone with --engine - loads the
 * snapshots, runs the incremental scan, answers from the registry and shuts it down before it returns, so nothing
 * of it outlives the verb (the host drains the pool right after).
 *
 * Writes. Of these verbs only `scan` writes, and only while the host holds the mount's writer lock
 * (SCommandlet::bWritesProject, not a read-only run): its registry is then the writer and writes the snapshot of the
 * mounts it owns (/Project and its plugins: Local/Assets/AssetRegistry.snapshot; with --engine:
 * <engine>/Local/Registry/Engine.snapshot), its journal, Rules.cache and ProjectId - and never a meta: it opens no
 * lifecycle (edit [66]). Every other verb here builds a reader that writes nothing at all, beside an open editor too.
 * `list-rules` therefore prints Rules.cache's lines without writing the file (an M3 deviation from §13.2: the lock
 * holder writes it). The meta verbs (MetaCommandlets.cpp) open their registry here with a lifecycle of their own.
 * `status` names each mount's VCS provider, so it alone of these detects them (git runs once per mount); the others
 * spawn nothing.
 *
 * Every verb needs a mount: a project, or --engine (the host requires one only for verbs that write). Deltas commit
 * strictly in sequence order (jobs::ECommitOrder::Sequence, §5.9: tools that promise reproducible output), and
 * the dumps are the same however the registry got there - fresh, warm or incremental.
 *
 * Exit codes (§13.1): 0 success; 1 when an error-severity problem exists (scan, status); 2 for a usage error,
 * including a query that does not parse or compile and an <asset> that names no record or several (PATH001), with
 * the positioned message; 3 when the registry could not finish.
 */
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "EnginePaths.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/BundleNames.h"
#include "Assets/Catalog/CatalogQuery.h"
#include "Assets/Catalog/CatalogViewBuilder.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Cook/CookMembers.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/Lifecycle.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/RecordBuildPlan.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Targets.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Types/CookedLayout.h"
#include "Assets/Types/MeshTypes.h"
#include "Assets/Types/TextureTypes.h"
#include "Graphics/Render/MaterialData.h"
#include "Hash/Compression.h"
#include "Jobs/WorkerPool.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Project/Project.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

#include "Commandlet.h"
#include "RegistryRun.h"


namespace frt::assettool
{
namespace
{
using assets::ToDisplayText;

// A diagnostic's position in a query text, as the search box shows it: the message, then the text with a caret.
void PrintQueryError (const CCommandletContext& Context, FStringView Verb, FStringView Text, const SDiagnostic& Error)
{
	Context.PrintError(FString::Format(
		"{}: {}{}", Verb, Error.Column > 0u ? FString::Format("column {}: ", Error.Column) : FString(), Error.Message));
	if (Error.Column > 0u && !Text.IsEmpty())
	{
		Context.PrintError(FString::Format("  {}", Text));
		FString caret("  ");
		for (uint32 i = 1u; i < Error.Column && i <= Text.Len(); ++i)
		{
			// One caret column per code point of the text before it.
			if ((static_cast<unsigned char>(Text[i - 1u]) & 0xC0u) != 0x80u)
			{
				caret += ' ';
			}
		}
		caret += '^';
		Context.PrintError(caret);
	}
}

int32 FailQuery (const CCommandletContext& Context, FStringView Verb, FStringView Text, const SDiagnostic& Error)
{
	PrintQueryError(Context, Verb, Text, Error);
	if (Context.bJson)
	{
		Context.PrintJson(CJsonObject()
			.AddString("error", Error.Message)
			.AddInt("exitCode", ExitUsage)
			.AddUInt("column", Error.Column));
	}
	return ExitUsage;
}

std::vector<FString> MountNames (const assets::CMountTable& Mounts)
{
	std::vector<FString> names;
	for (const assets::SMount& mount : Mounts.GetMounts())
	{
		names.push_back(mount.GetRootMountPath());
	}
	return names;
}


struct SProblemCounts
{
	uint32 Errors = 0u;
	uint32 Warnings = 0u;
	uint32 Infos = 0u;
};


SProblemCounts CountProblems (const assets::CRegistryView& View)
{
	SProblemCounts counts;
	View.ForEachProblem([&] (FStringView, assets::EProblemSource, const SDiagnostic& Diagnostic)
	{
		switch (Diagnostic.Severity)
		{
			case ESeverity::Error: ++counts.Errors; break;
			case ESeverity::Warning: ++counts.Warnings; break;
			case ESeverity::Info: ++counts.Infos; break;
		}
	});
	return counts;
}

// The run's root behind the engine's migrations (CCommandletContext::MigrationGap: the gate is on, and the host let this
// run go on because it writes nothing): one error-severity problem beside the registry's, so the exit code says it.
// Each verb reports it inside its own output (scan in its one object, status as one of its problems by code), never
// as a line of its own.
FStringView MigrationGapMessage (const CCommandletContext& Context)
{
	return Context.MigrationGap.has_value() ? Context.MigrationGap->Message.View() : FStringView();
}

// A record's mount path ("#label" for a sub-entry), "" for an invalid one.
FString PathOf (const assets::CRegistryView& View, assets::SRecordId Record)
{
	assets::SAssetData data;
	return View.GetRecord(Record, data) ? data.MountPath : FString();
}

FStringView TypeNameOf (const assets::CRegistryView& View, assets::SRecordId Record)
{
	assets::SAssetData data;
	return View.GetRecord(Record, data) && data.Type != reflect::InvalidTypeId
		? assets::GetTypeName(data.Type)
		: FStringView();
}

// ---- scan ----
}


// ---- The registry of one run ----

std::vector<FString> SRegistryRun::GetOwnRoots () const
{
	std::vector<FString> roots;
	for (const assets::MountId mount : OwnMounts)
	{
		if (const assets::SMount* found = Mounts->Find(mount); found != nullptr)
		{
			roots.push_back(found->GetRootMountPath());
		}
	}
	return roots;
}

assets::CMountTable ResolveRunMounts (const CCommandletContext& Context, std::vector<SDiagnostic>* Diagnostics)
{
	assets::SMountRoots roots;
	roots.EngineDir = Context.EngineRoot;
	roots.EngineContentDir = paths::GetEngineContentDir();
	roots.EngineConfigDir = paths::GetEngineConfigPath().parent_path();
	if (!Context.bEngineOwner)
	{
		roots.ProjectDir = Context.ProjectRoot;
	}
	return assets::CMountTable::Resolve(roots, Diagnostics);
}

int32 OpenRegistry (
	CCommandletContext& Context,
	FStringView Verb,
	const SRegistryOpenOptions& Options,
	SRegistryRun& Out)
{
	if (Context.ProjectRoot.empty() && !Context.bEngineOwner)
	{
		return Context.Fail(
			ExitUsage,
			FString::Format(
				"{}: no project to act on. Run it in a project's directory, with --project=<file>, "
				"or with --engine for the engine's own content",
				Verb));
	}
	jobs::CWorkerPool& pool = Context.GetWorkerPool();
	// Reproducible output (§5.9): deltas commit strictly in sequence order, inside the waits below.
	pool.SetCommitOrder(jobs::ECommitOrder::Sequence);
	// M9c: the external tools before the first Analyze, whose stamp of a tool importer's file asks the tool's status.
	Context.ConfigureTools();
	assets::CDerivedDataCache* ddc = nullptr;
	if (Options.bDdc || Options.bDdcIfOpens)
	{
		FString error;
		ddc = Context.GetDdc(&error);
		if (ddc == nullptr && Options.bDdc)
		{
			return Context.Fail(ExitInternalError, FString::Format("{}: {}", Verb, error));
		}
		if (ddc == nullptr)
		{
			Context.Print(FString::Format("{}: no label index of a tool importer is read ({})", Verb, error));
		}
	}

	std::vector<SDiagnostic> diagnostics;
	Out.Mounts = std::make_shared<const assets::CMountTable>(ResolveRunMounts(Context, &diagnostics));
	for (const SDiagnostic& diagnostic : diagnostics)
	{
		Context.PrintError(FString::Format("warning: {}: {}", ToDisplayText(diagnostic.Subject), diagnostic.Message));
	}
	for (const assets::SMount& mount : Out.Mounts->GetMounts())
	{
		if ((mount.Kind == assets::EMountKind::Engine) == Context.bEngineOwner)
		{
			Out.OwnMounts.push_back(mount.Id);
		}
	}

	const assets::SAssetEditorSettings settings = assets::SAssetEditorSettings::FromConfig(Context.GetConfig());
	if (Options.bProviders || Options.bLifecycle)
	{
		// Git is spawned here, once per mount asked for: a lifecycle needs its own mounts' only (§12.9 Detection).
		Out.Providers = std::make_unique<assets::CVcsProviderSet>();
		Out.Providers->DetectNow(
			*Out.Mounts,
			Options.bLifecycle ? std::span<const assets::MountId>(Out.OwnMounts) : std::span<const assets::MountId>(),
			settings.VcsProvider);
	}

	assets::SAssetRegistryDesc desc;
	desc.Mounts = Out.Mounts;
	desc.Pool = &pool;
	desc.Owner = Context.bEngineOwner ? assets::EAssetRegistryOwner::Engine : assets::EAssetRegistryOwner::Project;
	desc.bWriter = Options.bWriter;
	desc.Ddc = ddc;
	// A tool host's lifecycle: providers settled before the registry opens (a mount without one is None, and spawns
	// nothing), no live ticks (RunNow alone acts), a reader's or a guest's only reporting. A guest's META001 names the
	// process that owns the mount.
	Out.Lifecycle = std::make_unique<assets::SLifecycleDesc>();
	if (Out.Providers)
	{
		Out.Lifecycle->Providers = Out.Providers->GetProviders();
	}
	Out.Lifecycle->Settings = settings;
	if (!Context.ProjectRoot.empty())
	{
		Out.Lifecycle->ProjectSalt = FString(paths::GetProject().GetAssetSalt());
	}
	Out.Lifecycle->Owner = Context.bGuest ? Context.Owner : FString();
	Out.Lifecycle->bRepairs = Options.bLifecycle && Options.bRepairs && Options.bWriter;
	desc.Lifecycle = Out.Lifecycle.get();
	Out.Registry = std::make_unique<assets::CAssetRegistry>(std::move(desc));
	Out.Registry->Start();
	if (!Out.Registry->WaitForInitialScan())
	{
		return Context.Fail(
			ExitInternalError, FString::Format("{}: the registry's initial scan did not complete", Verb));
	}
	if (!Options.bLifecycle)
	{
		// What gathering reports about metas (§13.4, edit [9]), over every mount the run sees, as a command does (a tool's
		// tree is static: no delays). Nothing is repaired here; a writer's snapshot keeps the problems.
		assets::SRepairOptions report;
		for (const assets::SMount& mount : Out.Mounts->GetMounts())
		{
			report.Paths.push_back(mount.GetRootMountPath());
		}
		(void)Out.Registry->GetRepairs()->RunNow(report);
	}
	return ExitSuccess;
}

FString DescribeMounts (const assets::CMountTable& Mounts)
{
	FString text;
	for (const assets::SMount& mount : Mounts.GetMounts())
	{
		text += text.IsEmpty() ? "" : ", ";
		text += mount.GetRootMountPath();
	}
	return text;
}

FString SpellAsOnDisk (const assets::CMountTable& Mounts, FStringView MountPath)
{
	FStringView mountName;
	FStringView relative;
	const std::optional<std::filesystem::path> absolute = Mounts.FromMountPath(MountPath);
	const assets::SMount* const mount =
		assets::SplitMountPath(MountPath, mountName, relative) ? Mounts.Find(mountName) : nullptr;
	if (!absolute.has_value() || mount == nullptr)
	{
		return FString(MountPath);
	}
	// The last names of the path are those of MountPath. The mount's own folder may be called anything.
	std::filesystem::path listed = platform::GetListedSpelling(*absolute);
	FString spelled;
	while (!relative.IsEmpty())
	{
		spelled = FString::Format("/{}{}", FString::FromPath(listed.filename()), spelled);
		listed = listed.parent_path();
		const uint32 slash = relative.FindLast('/');
		relative = slash != FStringView::NotFound ? relative.Left(slash) : FStringView();
	}
	return mount->GetRootMountPath() + spelled;
}

std::optional<FString> ResolveFileArgument (
	const CCommandletContext& Context,
	FStringView Verb,
	const assets::CMountTable& Mounts,
	FStringView Argument,
	int32& OutExit)
{
	FString mountPath;
	if (Argument.StartsWith('/'))
	{
		FStringView mountName;
		FStringView relative;
		if (!assets::IsWellFormedMountPath(Argument) || !assets::SplitMountPath(Argument, mountName, relative)
			|| Mounts.Find(mountName) == nullptr)
		{
			OutExit = Context.Fail(
				ExitUsage,
				FString::Format("{}: {} is no file of the mounts ({})", Verb, Argument, DescribeMounts(Mounts)));
			return std::nullopt;
		}
		mountPath = FString(Argument);
	}
	else
	{
		const std::optional<std::filesystem::path> path = Argument.TryToPath();
		std::error_code ec;
		const std::filesystem::path absolute = path ? std::filesystem::absolute(*path, ec) : std::filesystem::path();
		const std::optional<FString> converted = absolute.empty() ? std::nullopt : Mounts.ToMountPath(absolute);
		if (!converted)
		{
			OutExit = Context.Fail(
				ExitUsage,
				FString::Format("{}: {} is in none of the mounts ({})", Verb, Argument, DescribeMounts(Mounts)));
			return std::nullopt;
		}
		mountPath = *converted;
	}
	if (assets::GetMountPathParent(mountPath).IsEmpty())
	{
		OutExit = Context.Fail(ExitUsage, FString::Format("{}: {} is a mount root, not a file", Verb, mountPath));
		return std::nullopt;
	}
	return SpellAsOnDisk(Mounts, mountPath);
}


// scan: the mounts scanned into the registry; a writer writes its snapshot. Exit 1 on an error-severity problem.
int32 RunScan (CCommandletContext& Context)
{
	if (!Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "scan: takes no arguments (scan [--engine] [--ci])");
	}
	// The host took the mount's writer lock exactly when the run is not read-only (bWritesProject).
	const bool bWriter = !Context.bReadOnly;
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "scan", { .bWriter = bWriter, .bDdcIfOpens = true }, run);
		result != ExitSuccess)
	{
		return result;
	}
	assets::CAssetRegistry& registry = *run.Registry;
	bool bWritten = false;
	if (bWriter)
	{
		bWritten = registry.WriteSnapshotNow();
		if (!bWritten)
		{
			return Context.Fail(
				ExitInternalError,
				FString::Format("scan: could not write {}", FString::FromPath(registry.GetSnapshotPath())));
		}
	}

	const assets::CRegistryView& view = run.View();
	const assets::SInitialScanReport& report = registry.GetInitialScanReport();
	const assets::SAssetRegistryCounters& counters = registry.GetCounters();
	SProblemCounts problems = CountProblems(view);
	problems.Errors += Context.MigrationGap.has_value() ? 1u : 0u;
	const FString snapshot = FString::FromPath(registry.GetSnapshotPath());

	Context.Print(FString::Format(
		"Scanned {}: {} file(s), {} record(s), {} sub-entr{}, {} folder(s) in {:.1f} ms", DescribeMounts(*run.Mounts),
		view.GetFileCount(), view.GetRecordCount(), view.GetSubEntryCount(),
		view.GetSubEntryCount() == 1u ? "y" : "ies", view.GetFolderCount(), report.TotalMs));
	Context.Print(FString::Format(
		"  analyzed {}, hashed {}, re-evaluated {}, {} file(s) listed, {} delta(s) committed", counters.Analyzed,
		counters.Hashed, counters.ReEvaluated, counters.Scanned, counters.Committed));
	Context.Print(FString::Format(
		"  snapshot load {:.1f} ms, scan {:.1f} ms, commits {:.1f} ms", report.LoadMs, report.ScanMs, report.CommitMs));
	for (const assets::SSnapshotFileReport& file : registry.GetSnapshotReports())
	{
		Context.Print(FString::Format(
			"  {}: {}, {} record(s){}{}", FString::FromPath(file.Path.filename()), enum_::ToString(file.State),
			file.Records,
			file.bJournalUsed ? FString::Format(", journal {} commit(s)", file.JournalCommits) : FString(),
			file.Message.IsEmpty() ? FString() : FString(" (") + file.Message + ")"));
	}
	Context.Print(FString::Format(
		"  problems: {} error(s), {} warning(s), {} info", problems.Errors, problems.Warnings, problems.Infos));
	if (Context.MigrationGap.has_value())
	{
		Context.Print(FString::Format("  MIG001 {}", Context.MigrationGap->Message));
	}
	Context.Print(bWriter ? FString::Format("  wrote {}", snapshot) : FString("  read-only: wrote nothing"));

	const std::vector<FString> mounts = MountNames(*run.Mounts);
	CJsonObject summary;
	summary.AddString("verb", "scan")
		.AddStringArray("mounts", mounts)
		.AddString("owner", enum_::ToString(registry.GetOwner()))
		.AddBool("writer", bWriter)
		.AddUInt("files", view.GetFileCount())
		.AddUInt("records", view.GetRecordCount())
		.AddUInt("subEntries", view.GetSubEntryCount())
		.AddUInt("folders", view.GetFolderCount())
		.AddUInt("analyzed", counters.Analyzed)
		.AddUInt("hashed", counters.Hashed)
		.AddUInt("reEvaluated", counters.ReEvaluated)
		.AddUInt("scanned", counters.Scanned)
		.AddUInt("committed", counters.Committed)
		.AddUInt("loadMs", static_cast<uint64>(report.LoadMs + 0.5))
		.AddUInt("totalMs", static_cast<uint64>(report.TotalMs + 0.5))
		.AddUInt("errors", problems.Errors)
		.AddUInt("warnings", problems.Warnings)
		.AddUInt("infos", problems.Infos)
		.AddString("snapshot", bWritten ? snapshot.View() : FStringView())
		.AddString("migration", MigrationGapMessage(Context));
	summary.AddUInt("translated", 0u);
	Context.PrintJson(AddToolCounters(summary));
	return problems.Errors > 0u ? ExitProblems : ExitSuccess;
}

// ---- status ----


namespace
{
/**
 * status's tools section (M9c decision 41): each tool of the code list as this machine has it - its executable and the
 * version its identity holds, or why it is unavailable (IMP010's text, DescribeToolUnavailable) - then the records that are
 * ImporterUnavailable, with their importer and their plan's IMP010 text (GetRecordBuildPlan: also when the tool is available
 * again and the record waits). The status locates a tool (a few stats and small reads), never starts one: a
 * version not known yet (no export has run since the identity cache went cold) says so. --json: {"kind":"tools","tools":
 * [{name, exe, version, available, reason}]} and one {"kind":"importerUnavailable","asset","importer","reason"} per record.
 */
void PrintToolsSection (const CCommandletContext& Context, const assets::CRegistryView& View)
{
	Context.Print("Tools:");
	std::vector<CJsonObject> tools;
	for (const assets::SExternalToolInfo& info : assets::CExternalTools::GetToolInfos())
	{
		const assets::SToolStatus status = assets::CExternalTools::Get().GetStatus(info.Name);
		const FString version = status.Identity.has_value() ? status.Identity->Version : FString();
		const FString reason = assets::DescribeToolUnavailable(status);
		if (status.bAvailable)
		{
			Context.Print(FString::Format(
				"  {}: {} {}", info.Name, ToDisplayText(status.Exe),
				version.IsEmpty() ? FString("(its version is learnt at its first export)") : version));
		}
		else
		{
			Context.Print(
				FString::Format("  {}: unavailable ({}): {}", info.Name, FormatDiagnosticCode(assets::Imp010), reason));
		}
		tools.push_back(CJsonObject()
			.AddString("name", info.Name)
			.AddString("exe", status.Exe)
			.AddString("version", version)
			.AddBool("available", status.bAvailable)
			.AddString("reason", reason));
	}
	Context.PrintJson(CJsonObject().AddString("kind", "tools").AddObjectArray("tools", tools));

	// The records registered without their importer (decision 36's two meanings): a tool missing on this machine (IMP010),
	// or an importer with no implementation in this build.
	struct SUnavailable
	{
		FString Path;
		FString Importer;
		FString Reason;
	};
	std::vector<SUnavailable> unavailable;
	View.ForEachRecord([&] (assets::SRecordId Record)
	{
		assets::SAssetData data;
		if (!View.GetRecord(Record, data))
		{
			return;
		}
		const std::optional<assets::SStoredFile> stored = assets::FindStoredFile(View, data.MountPath);
		if (!stored || stored->ImportStatus != assets::EImportStatus::ImporterUnavailable)
		{
			return;
		}
		const assets::SImporterDesc* const importer = assets::FindImporter(stored->Importer);
		const FStringView tool = importer != nullptr ? assets::GetExternalTool(*importer) : FStringView();
		FString reason("not available in this build");
		if (!tool.IsEmpty())
		{
			// The plan's IMP010 text (GetRecordBuildPlan, the one plan of a record: decision 37), as the build service and the
			// cook give it, without its "IMP010: " prefix: the tool's reason while it is missing, and once it is available again
			// why the record still waits - its re-analysis, or a broken meta that blocks it - never an empty reason (the
			// cross-piece review's unavailable-4).
			assets::SRecordBuildPlan plan;
			(void)assets::GetRecordBuildPlan(View, Record, data, plan);
			const FString prefix = FString::Format("{}: ", FormatDiagnosticCode(assets::Imp010));
			reason = FString::Format(
				"{} {}", FormatDiagnosticCode(assets::Imp010),
				plan.Failure.StartsWith(prefix.View())
					? plan.Failure.View().RightChop(prefix.Len())
					: plan.Failure.View());
		}
		unavailable.push_back(SUnavailable { std::move(data.MountPath), FString(stored->Importer), std::move(reason) });
	});
	Context.Print(unavailable.empty() ? FString("Importer unavailable: none") : FString("Importer unavailable:"));
	for (const SUnavailable& record : unavailable)
	{
		Context.Print(FString::Format("  {}  {}: {}", ToDisplayText(record.Path), record.Importer, record.Reason));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "importerUnavailable")
			.AddString("asset", record.Path)
			.AddString("importer", record.Importer)
			.AddString("reason", record.Reason));
	}
}
}


// status: problems by code and source, unclaimed files by folder and extension, the scan state, the DDC. Exit 1 on an
// error-severity problem.
int32 RunStatus (CCommandletContext& Context)
{
	if (!Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "status: takes no arguments");
	}
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "status", { .bProviders = true, .bDdcIfOpens = true }, run);
		result != ExitSuccess)
	{
		return result;
	}
	const assets::CAssetRegistry& registry = *run.Registry;
	const assets::CRegistryView& view = run.View();
	const assets::SInitialScanReport& report = registry.GetInitialScanReport();

	Context.Print(FString::Format(
		"{}: scan {}; {} file(s), {} record(s), {} sub-entr{}; initial scan {:.1f} ms (analyzed {}, hashed {})",
		DescribeMounts(*run.Mounts), enum_::ToString(registry.GetScanState()), view.GetFileCount(),
		view.GetRecordCount(), view.GetSubEntryCount(), view.GetSubEntryCount() == 1u ? "y" : "ies", report.TotalMs,
		report.Analyzed, report.Hashed));
	const std::vector<FString> mounts = MountNames(*run.Mounts);
	Context.PrintJson(CJsonObject()
		.AddString("kind", "scan")
		.AddStringArray("mounts", mounts)
		.AddString("state", enum_::ToString(registry.GetScanState()))
		.AddUInt("files", view.GetFileCount())
		.AddUInt("records", view.GetRecordCount())
		.AddUInt("subEntries", view.GetSubEntryCount())
		.AddUInt("folders", view.GetFolderCount())
		.AddUInt("totalMs", static_cast<uint64>(report.TotalMs + 0.5))
		.AddUInt("analyzed", report.Analyzed)
		.AddUInt("hashed", report.Hashed));

	// Per mount: its VCS provider (§12.9, edit [15]) and the files that wait for a meta (PendingMeta: no meta yet).
	std::vector<uint32> pending(run.Mounts->GetMounts().size(), 0u);
	view.ForEachFile([&] (uint32 Row)
	{
		assets::SFileData file;
		if (view.GetFile(Row, file) && assets::GetsMeta(file.Class) && file.MetaState == assets::EMetaState::PendingMeta
			&& file.Mount < pending.size())
		{
			++pending[file.Mount];
		}
	});
	Context.Print("Mounts (provider, files waiting for a meta):");
	for (const assets::SMount& mount : run.Mounts->GetMounts())
	{
		const assets::IVcsProvider* provider = run.FindProvider(mount.Id);
		const FStringView name = provider != nullptr ? provider->GetName() : FStringView("None");
		Context.Print(
			FString::Format("  {:<16} {:<6} {} pending meta(s)", mount.GetRootMountPath(), name, pending[mount.Id]));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "mount")
			.AddString("mount", mount.GetRootMountPath())
			.AddString("provider", name)
			.AddUInt("pendingMetas", pending[mount.Id]));
	}

	// Problems by (code, severity, source); a code-0 problem (an Analyze failure, an unlistable folder) as "-".
	using SProblemKey = std::tuple<FString, uint8, uint8>;
	std::map<SProblemKey, uint32> byCode;
	SProblemCounts counts;
	const auto addProblem = [&] (FStringView, assets::EProblemSource Source, const SDiagnostic& Diagnostic)
	{
		++byCode[SProblemKey(
			Diagnostic.Code != 0u ? FormatDiagnosticCode(Diagnostic.Code) : FString("-"),
			static_cast<uint8>(Diagnostic.Severity), static_cast<uint8>(Source))];
		switch (Diagnostic.Severity)
		{
			case ESeverity::Error: ++counts.Errors; break;
			case ESeverity::Warning: ++counts.Warnings; break;
			case ESeverity::Info: ++counts.Infos; break;
		}
	};
	view.ForEachProblem(addProblem);
	// A file that an asset needs and no reference names is asked about here: the registry's REF001 is of references alone.
	std::vector<SDiagnostic> missing;
	assets::FindMissingCompanions(view, *run.Mounts, missing);
	for (const SDiagnostic& problem : missing)
	{
		addProblem(problem.Subject, assets::EProblemSource::Registry, problem);
	}
	// MIG001 (the gate on, the root behind) is the lifecycle's: one more problem by code, so it is counted, listed and
	// sent as every other is.
	if (Context.MigrationGap.has_value())
	{
		++byCode[SProblemKey(
			FString("MIG001"), static_cast<uint8>(ESeverity::Error),
			static_cast<uint8>(assets::EProblemSource::Lifecycle))];
		++counts.Errors;
	}
	// So is an operation that waits for a person, which validate lists as an error.
	const FString waiting = DescribeWaitingOperation(Context);
	if (!waiting.IsEmpty())
	{
		++byCode[SProblemKey(
			FString("-"), static_cast<uint8>(ESeverity::Error), static_cast<uint8>(assets::EProblemSource::Lifecycle))];
		++counts.Errors;
	}
	Context.Print(byCode.empty() ? FString("Problems: none") : FString("Problems by code, severity and source:"));
	for (const auto& [key, count] : byCode)
	{
		const FStringView severity = GetSeverityName(static_cast<ESeverity>(std::get<1>(key)));
		const FStringView source = enum_::ToString(static_cast<assets::EProblemSource>(std::get<2>(key)));
		Context.Print(FString::Format("  {:<8} {:<8} {:<10} {}", std::get<0>(key), severity, source, count));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "problems")
			.AddString("code", std::get<0>(key) == "-" ? FStringView() : std::get<0>(key).View())
			.AddString("severity", severity)
			.AddString("source", source)
			.AddUInt("count", count));
	}
	if (Context.MigrationGap.has_value())
	{
		Context.Print(FString::Format("  MIG001: {}", Context.MigrationGap->Message));
	}
	if (!waiting.IsEmpty())
	{
		Context.Print(FString::Format("  {}", waiting));
		Context.PrintJson(
			CJsonObject().AddString("kind", "operation").AddString("outcome", "waits").AddString("message", waiting));
	}

	// Unclaimed files (no importer claimed them, and no record names them as a companion), by folder and extension.
	std::map<std::pair<FString, FString>, uint32, std::less<>> unclaimed;
	view.ForEachFile([&] (uint32 Row)
	{
		assets::SFileData file;
		if (view.GetFile(Row, file) && file.Class == assets::EFileClass::Unclaimed)
		{
			const FStringView leaf = assets::GetMountPathLeaf(file.MountPath);
			const uint32 dot = leaf.FindLast('.');
			const FString extension =
				dot == FStringView::NotFound || dot == 0u ? FString() : FString(leaf.RightChop(dot)).FoldCase();
			++unclaimed[{ FString(assets::GetMountPathParent(file.MountPath)), extension }];
		}
	});
	Context.Print(
		unclaimed.empty() ? FString("Unclaimed files: none") : FString("Unclaimed files by folder and extension:"));
	for (const auto& [key, count] : unclaimed)
	{
		Context.Print(FString::Format(
			"  {}  {}  {}", ToDisplayText(key.first), key.second.IsEmpty() ? FStringView("(none)") : key.second.View(),
			count));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "unclaimed")
			.AddString("folder", key.first)
			.AddString("extension", key.second)
			.AddUInt("count", count));
	}

	const SDdcSummary ddc = SummarizeDdc(Context);
	if (!ddc.bExists)
	{
		Context.Print(FString::Format("Derived-data cache: none at {}", ddc.Root));
	}
	else if (!ddc.Error.IsEmpty())
	{
		Context.Print(FString::Format("Derived-data cache: {} cannot be opened: {}", ddc.Root, ddc.Error));
	}
	else
	{
		Context.Print(FString::Format(
			"Derived-data cache: {}: content {} (manifests, records, values), {} in all, {} file(s)", ddc.Root,
			FormatBytes(ddc.ContentBytes), FormatBytes(ddc.TotalBytes), ddc.Files));
	}
	Context.PrintJson(CJsonObject()
		.AddString("kind", "ddc")
		.AddString("ddc", ddc.Root)
		.AddBool("exists", ddc.bExists)
		.AddString("error", ddc.Error)
		.AddUInt("contentBytes", ddc.ContentBytes)
		.AddUInt("totalBytes", ddc.TotalBytes)
		.AddUInt("files", ddc.Files));

	// Builds (M6 decision 54): the failed and crashed steps of the mount's BuildState.log and BuildJournal.log, read without
	// writing either. Each is an error: its asset loads its last good output or a placeholder.
	const std::vector<assets::SBuildStepProblem> builds = Context.GetMountRoot().empty()
		? std::vector<assets::SBuildStepProblem>()
		: assets::ReadBuildStepProblems(Context.GetMountRoot());
	Context.Print(
		builds.empty() ? FString("Builds: no failed or crashed step") : FString("Builds: failed and crashed steps:"));
	for (const assets::SBuildStepProblem& build : builds)
	{
		++counts.Errors;
		const FString step = build.Step.ToString();
		const FStringView status = assets::GetBuildStatusName(build.Status);
		Context.Print(FString::Format("  {:<8} {}", status, step));
		for (const FString& line : build.Diagnostics)
		{
			Context.Print(FString::Format("           {}", line));
		}
		Context.PrintJson(CJsonObject()
			.AddString("kind", "build")
			.AddString("status", status)
			.AddString("step", step)
			.AddString("asset", build.Step.Asset)
			.AddString("builder", build.Step.Builder)
			.AddString("label", build.Step.Label)
			.AddString("target", build.Step.Target)
			.AddStringArray("diagnostics", build.Diagnostics));
	}

	PrintToolsSection(Context, view);

	Context.Print(FString::Format("{} error(s), {} warning(s), {} info", counts.Errors, counts.Warnings, counts.Infos));
	CJsonObject summary;
	summary.AddString("kind", "summary")
		.AddUInt("errors", counts.Errors)
		.AddUInt("warnings", counts.Warnings)
		.AddUInt("infos", counts.Infos)
		.AddUInt("translated", 0u);
	Context.PrintJson(AddToolCounters(summary));
	return counts.Errors > 0u ? ExitProblems : ExitSuccess;
}

// ---- query ----


namespace
{
// A result column: a system column ("$Size") or a tag key ("Width"), with the field name --json gives it.
struct SQueryColumn
{
	FString Key;
	FString JsonName;       // "$ImportStatus" -> "importStatus"; a tag key as it is
	bool bList = false;     // every value, as a JSON array ($Labels, MultiValue tag keys)
	bool bNumber = false;   // a count or a size: a JSON number
};


constexpr FStringLiteral DefaultQueryColumns[] = { "$Name", "$Type", "$Path", "$Size", "$Problems" };
// --rows without --columns: these, then the tag keys of the rows' types (CollectColumnKeys: what the Data Browser shows).
constexpr FStringLiteral DefaultRowColumns[] = { "$Name", "$Path" };

// The column named Name, or nullopt when no system column or tag key of any type has that name.
std::optional<SQueryColumn> FindQueryColumn (FStringView Name)
{
	SQueryColumn column;
	if (Name.StartsWith('$'))
	{
		const std::optional<assets::ESystemColumn> system = assets::FindSystemColumn(Name);
		if (!system)
		{
			return std::nullopt;
		}
		column.Key = FString(assets::GetSystemColumnName(*system));
		const FStringView bare = column.Key.View().RightChop(1u);
		column.JsonName = FString(bare.Left(1u)).ToLower() + bare.RightChop(1u);
		column.bList = *system == assets::ESystemColumn::Labels;
		column.bNumber = *system == assets::ESystemColumn::Size || *system == assets::ESystemColumn::Problems
			|| *system == assets::ESystemColumn::Referencers || *system == assets::ESystemColumn::Dependencies
			|| *system == assets::ESystemColumn::Chunk;
		return column;
	}
	bool bFound = false;
	const FString folded = FString(Name).FoldCase();
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	for (uint32 type = 0u; type < types.GetCount(); ++type)
	{
		for (const reflect::STagKeyInfo& key : assets::GetTagKeys(static_cast<reflect::TypeId>(type)))
		{
			if (FString(key.Name).FoldCase() == folded)
			{
				bFound = true;
				column.Key = FString(key.Name);
				column.bList = column.bList
					|| (static_cast<uint32>(key.Flags) & static_cast<uint32>(assets::ETagFlags::MultiValue)) != 0u;
			}
		}
	}
	if (!bFound)
	{
		return std::nullopt;
	}
	column.JsonName = column.Key;
	return column;
}

// Lines of as many cells each, the header first, every column as wide as its widest value.
void PrintTable (const CCommandletContext& Context, std::span<const std::vector<FString>> Lines)
{
	std::vector<uint32> widths(Lines.front().size(), 0u);
	for (const std::vector<FString>& cells : Lines)
	{
		for (size_t i = 0u; i < cells.size(); ++i)
		{
			widths[i] = std::max(widths[i], cells[i].View().CountCodePoints());
		}
	}
	for (const std::vector<FString>& cells : Lines)
	{
		FString line;
		for (size_t i = 0u; i < cells.size(); ++i)
		{
			line += cells[i];
			for (uint32 pad = cells[i].View().CountCodePoints(); i + 1u < cells.size() && pad < widths[i] + 2u; ++pad)
			{
				line += ' ';
			}
		}
		Context.Print(line);
	}
}

void AddColumn (
	CJsonObject& Object,
	const assets::CRegistryView& View,
	assets::SRecordId Record,
	const SQueryColumn& Column)
{
	std::vector<assets::STagValue> values;
	assets::ForEachColumnValue(
		View, Record, Column.Key, [&] (const assets::STagValue& Value) { values.push_back(Value); });
	if (Column.bList)
	{
		std::vector<FString> texts;
		for (const assets::STagValue& value : values)
		{
			texts.push_back(assets::FormatColumnValue(value));
		}
		Object.AddStringArray(Column.JsonName, texts);
		return;
	}
	if (values.empty())
	{
		return;   // a tag the record's type does not have, or has no value for
	}
	const assets::STagValue& value = values.front();
	switch (value.Type)
	{
		case assets::ETagType::Enum:
			// By its entry's name, as the text table shows it (a value no entry has stays a number).
			Object.AddString(
				Column.JsonName,
				assets::FormatColumnValue(
					value,
					assets::SColumnFormat { {}, assets::GetColumnFormat(View, Record, Column.Key).EnumEntries }));
			return;
		case assets::ETagType::Int64: Object.AddInt(Column.JsonName, value.AsInt64()); return;
		case assets::ETagType::Bool: Object.AddBool(Column.JsonName, value.AsBool()); return;
		default: Object.AddString(Column.JsonName, assets::FormatColumnValue(value)); return;
	}
}
}


namespace
{
/**
 * What a package of Target would answer runtime queries from (design §10.6), made from the run's registry as the cook makes
 * it: `query --cooked` and `dump types --cooked` read it. The catalog resolves the references a query names.
 */
struct SCookedQueries
{
	std::unique_ptr<assets::CRegistryCatalog> Catalog;
	assets::SCatalogViewData Data;
};


// Computed tags follow the scan (CAssetRegistry::WaitUntilSettled): a verb that answers by them sees every record's, or says
// whose it misses. OpenRegistry's report about metas waits for them too, but only on its way, and it does not say what is missing.
int32 WaitForComputedTags (const CCommandletContext& Context, FStringView Verb, assets::CAssetRegistry& Registry)
{
	std::vector<FString> pending;
	if (!Registry.WaitUntilSettled(-1.0, &pending) && !pending.empty())
	{
		return Context.Fail(
			ExitInternalError,
			FString::Format(
				"{}: {} still waits for its computed tags ({} record(s) in all)", Verb, ToDisplayText(pending.front()),
				pending.size()));
	}
	return ExitSuccess;
}

[[nodiscard]] bool AsksForCooked (const CCommandletContext& Context)
{
	return Context.HasOption("cooked") || Context.FindOption("cooked").has_value();
}

// --cooked: this executable's own target; --cooked=<target>: that one. nullopt with the usage error reported.
std::optional<assets::ETarget> FindCookedTarget (const CCommandletContext& Context, FStringView Verb)
{
	const std::optional<FString> option = Context.FindOption("cooked");
	if (!option || option->IsEmpty())
	{
		return assets::GetCurrentTarget();
	}
	const std::optional<assets::ETarget> target = assets::FindTarget(option->View());
	if (!target)
	{
		(void)Context.Fail(ExitUsage, FString::Format("{}: --cooked={} names no target", Verb, *option));
	}
	return target;
}

// Every record that is not in the view as it should be is an error of its own; ExitProblems then, once the verb printed. Any
// other failure: Out.Catalog null, nothing to print.
int32 MakeCookedQueries (
	const CCommandletContext& Context,
	FStringView Verb,
	assets::CAssetRegistry& Registry,
	assets::ETarget Target,
	SCookedQueries& Out)
{
	if (const int32 result = WaitForComputedTags(Context, Verb, Registry); result != ExitSuccess)
	{
		return result;
	}
	const assets::CRulesEngine& rules = Registry.GetRules();
	assets::CStoredCookRules cookRules(rules, Target);
	assets::CCookMembers members(Registry.Live(), cookRules, false);
	assets::BuildCatalogView(Registry.Live(), members, assets::MakeCookedKeys(rules.GetCookedTags()), Out.Data);
	Out.Catalog = std::make_unique<assets::CRegistryCatalog>(Registry);
	for (const assets::SCatalogViewData::SError& error : Out.Data.Errors)
	{
		Context.PrintError(FString::Format("error: {}", error.Diagnostic.Message));
	}
	return Out.Data.Errors.empty() ? ExitSuccess : ExitProblems;
}


// One record of a runtime query's answer, and where its values are.
struct SCookedResult
{
	FString Id;     // 16 hex digits
	FString Path;   // the asset's name in the catalog; a row's "<table>#<key>"
	const assets::SCatalogTable* Table = nullptr;
	uint32 Row = 0u;
};


// A column's values in a result: everything a package holds of it. The type and the path are no columns of the view.
std::vector<FString> ReadCookedColumn (
	const assets::SCatalogView& View,
	const SCookedResult& Result,
	FStringView Key,
	assets::ETagType* OutType)
{
	if (Key == "$Type" || Key == "$Path")
	{
		return { Key == "$Type" ? FString(assets::GetTypeName(Result.Table->Type)) : Result.Path };
	}
	std::vector<FString> texts;
	const assets::SCatalogColumn* column = assets::FindCatalogColumn(*Result.Table, Key);
	if (column == nullptr)
	{
		return texts;
	}
	if (OutType != nullptr)
	{
		*OutType = column->Type;
	}
	assets::SColumnFormat format;
	if (const std::optional<uint32> key = assets::FindTagKey(Result.Table->Type, Key))
	{
		const reflect::STagKeyInfo& info = assets::GetTagKeys(Result.Table->Type)[*key];
		if (const reflect::STypeInfo* type = reflect::CTypeRegistry::Get().Get(info.ValueType))
		{
			format.EnumEntries = type->EnumEntries;
		}
	}
	assets::ForEachCatalogValue(
		View, *column, Result.Row,
		[&] (const assets::STagValue& Value) { texts.push_back(assets::FormatColumnValue(Value, format)); });
	return texts;
}

/**
 * The query as CAssetManager::Query (or QueryRows) runs it in a package, in the package's order, over the catalog's view. The
 * columns are what the package holds: $Name, $Type, $Path and each cooked key of the results' types, or the ones --columns
 * names. ExitCode once it is printed.
 */
int32 AnswerCookedQuery (
	CCommandletContext& Context,
	FStringView Text,
	const assets::SAssetQuery& Query,
	const assets::SCatalogView& view,
	const assets::ICatalog& Catalog,
	int32 ExitCode)
{
	SDiagnostic error;
	std::vector<SCookedResult> results;
	const auto fail = [&]
	{
		if (error.Code != 0u)
		{
			error.Message = FString::Format("{} {}", FormatDiagnosticCode(error.Code), error.Message);
		}
		return FailQuery(Context, "query", Text, error);
	};
	if (Query.Records == assets::ERecordScope::Rows)
	{
		std::vector<assets::SRowKey> rows;
		if (!assets::RunCatalogQuery(view, Catalog, Query, rows, error))
		{
			return fail();
		}
		for (const assets::SRowKey& row : rows)
		{
			SCookedResult& result = results.emplace_back();
			result.Table = assets::FindCatalogRowTable(view, row.Table);
			result.Row = *assets::FindCatalogRow(*result.Table, row.RowId);
			result.Id = FString::Format("{:016x}", row.RowId);
			Catalog.GetDebugName(row.Table, result.Path);
			result.Path += '#';
			for (const FString& name : ReadCookedColumn(view, result, "$Name", nullptr))
			{
				result.Path += name;
			}
		}
	}
	else
	{
		std::vector<assets::SAssetId64> ids;
		if (!assets::RunCatalogQuery(view, Catalog, Query, ids, error))
		{
			return fail();
		}
		for (const assets::SAssetId64 id : ids)
		{
			// The type is the view's to say, not the catalog's: a dev catalog's Find is the loader's, and walks what an asset loads from.
			SCookedResult& result = results.emplace_back();
			for (const assets::SCatalogTable& table : view.Types)
			{
				if (const std::optional<uint32> row = assets::FindCatalogRow(table, id.Value))
				{
					result.Table = &table;
					result.Row = *row;
					break;
				}
			}
			result.Id = FString::Format("{:016x}", id.Value);
			Catalog.GetDebugName(id, result.Path);
		}
	}

	std::vector<FString> columns;
	if (const std::optional<FString> option = Context.FindOption("columns"))
	{
		for (const FStringView name : option->View().Split(','))
		{
			const FStringView trimmed = name.TrimStartAndEnd();
			if (trimmed.IsEmpty())
			{
				continue;
			}
			const std::optional<SQueryColumn> column = FindQueryColumn(trimmed);
			const auto has = [&] (const assets::SCatalogTable& Table)
			{
				return assets::FindCatalogColumn(Table, column->Key) != nullptr;
			};
			if (!column
				|| (column->Key != "$Type" && column->Key != "$Path"
					&& std::none_of(view.Types.begin(), view.Types.end(), has)
					&& std::none_of(view.Rows.begin(), view.Rows.end(), has)))
			{
				return Context.Fail(ExitUsage, FString::Format("query --cooked: no cooked column '{}'", trimmed));
			}
			columns.push_back(column->Key);
		}
	}
	if (columns.empty())
	{
		columns = { "$Name", "$Type", "$Path" };
		for (const SCookedResult& result : results)
		{
			for (const assets::SCatalogColumn& column : result.Table->Columns)
			{
				if (std::find(columns.begin(), columns.end(), column.Name) == columns.end())
				{
					columns.emplace_back(column.Name);
				}
			}
		}
	}

	std::vector<std::vector<FString>> lines { columns };
	for (const SCookedResult& result : results)
	{
		CJsonObject object;
		object.AddString("id", result.Id);
		std::vector<FString>& line = lines.emplace_back();
		for (const FString& key : columns)
		{
			assets::ETagType type = assets::ETagType::None;
			const std::vector<FString> texts = ReadCookedColumn(view, result, key, &type);
			FString cell;
			for (const FString& text : texts)
			{
				cell += cell.IsEmpty() ? "" : ", ";
				cell += text;
			}
			line.push_back(ToDisplayText(cell));
			const SQueryColumn column = *FindQueryColumn(key);
			if (column.bList)
			{
				object.AddStringArray(column.JsonName, texts);
			}
			else if (!texts.empty())
			{
				object.AddString(column.JsonName, texts.front());
			}
		}
		Context.PrintJson(object);
	}
	if (!Context.bJson)
	{
		PrintTable(Context, lines);
	}
	Context.Print(FString::Format("{} record(s)", results.size()));
	Context.PrintJson(CJsonObject().AddUInt("shown", results.size()));
	return ExitCode;
}

// query --cooked: over what a package of Target would hold, made from the registry as the cook makes it.
int32 RunCookedQuery (
	CCommandletContext& Context,
	FStringView Text,
	const assets::SAssetQuery& Query,
	assets::ETarget Target)
{
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "query", {}, run); result != ExitSuccess)
	{
		return result;
	}
	SCookedQueries cooked;
	const int32 exitCode = MakeCookedQueries(Context, "query", *run.Registry, Target, cooked);
	return cooked.Catalog != nullptr
		? AnswerCookedQuery(Context, Text, Query, cooked.Data.View, *cooked.Catalog, exitCode)
		: exitCode;
}

// query --cooked-registry=<file>: over a cook's or a package's own AssetRegistry.bin, whatever target it is for, mounted as
// its executable mounts it. No registry is scanned.
int32 RunCookedRegistryQuery (
	CCommandletContext& Context,
	FStringView Text,
	const assets::SAssetQuery& Query,
	FStringView Argument)
{
	const std::filesystem::path file = std::filesystem::absolute(Argument.ToPath());
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(file);
	if (!bytes)
	{
		return Context.Fail(
			ExitUsage,
			FString::Format("query: --cooked-registry={} cannot be read", ToDisplayText(FString::FromPath(file))));
	}
	assets::CCookedRegistry registry;
	SDiagnostic error;
	if (!registry.MountBytes(std::move(*bytes), {}, FString::FromPath(file), &error))
	{
		return Context.Fail(
			ExitProblems, FString::Format("query: {} {}", FormatDiagnosticCode(error.Code), error.Message));
	}
	return AnswerCookedQuery(Context, Text, Query, *registry.GetView(), registry, ExitSuccess);
}
}


/**
 * query "<text>" [--columns=a,b] [--limit=n] [--rows]: the records matching a query in the §5.8 syntax, in the query
 * engine's deterministic order, one line (or JSON object) each with the columns asked for (default $Name, $Type,
 * $Path, $Size, $Problems), then {"matched","shown"}. Several arguments are one query text joined by spaces. A
 * query that does not parse or compile is a usage error with its position. --rows matches the rows of data tables
 * (as the text's `rows` does: `rows type:AmmoRow`, `table:Ammo`); without --columns its columns are $Name (the row's
 * key), $Path ("<table>#<key>") and every tag key of the rows' types that is not Hidden, in column order
 * (CollectColumnKeys), enums by name and numbers with their units, as the Data Browser shows them.
 * --cooked[=<target>] runs the query as a package of that target (without one: this executable's) would: over what ships
 * alone, COOK004 for what a package has not (RunCookedQuery). --cooked-registry=<file> runs it over that cook's own
 * AssetRegistry.bin (RunCookedRegistryQuery).
 */
int32 RunQuery (CCommandletContext& Context)
{
	if (Context.Arguments.empty())
	{
		return Context.Fail(
			ExitUsage, "query: takes a query text (query \"<text>\" [--columns=a,b] [--limit=n] [--rows])");
	}
	FString text;
	for (const FString& argument : Context.Arguments)
	{
		text += text.IsEmpty() ? "" : " ";
		text += argument;
	}

	const std::optional<FString> cookedRegistry = Context.FindOption("cooked-registry");
	std::optional<assets::ETarget> cookedTarget;
	if (Context.HasOption("cooked-registry")
		|| (cookedRegistry && (cookedRegistry->IsEmpty() || AsksForCooked(Context))))
	{
		return Context.Fail(
			ExitUsage, "query: --cooked-registry=<file> takes a cook's AssetRegistry.bin, and no --cooked beside it");
	}
	if (AsksForCooked(Context))
	{
		cookedTarget = FindCookedTarget(Context, "query");
		if (!cookedTarget)
		{
			return ExitUsage;
		}
	}

	std::vector<SQueryColumn> columns;
	const bool bRows = Context.HasOption("rows");
	const bool bRowColumns = bRows && !Context.FindOption("columns").has_value();
	if (const std::optional<FString> option = Context.FindOption("columns"))
	{
		for (const FStringView name : option->View().Split(','))
		{
			const FStringView trimmed = name.TrimStartAndEnd();
			if (trimmed.IsEmpty())
			{
				continue;
			}
			const std::optional<SQueryColumn> column = FindQueryColumn(trimmed);
			if (!column)
			{
				return Context.Fail(
					ExitUsage,
					FString::Format(
						"query: no column '{}' (a system column such as $Path, $Type, $Size, $Labels, or a "
						"tag key such as Width)",
						trimmed));
			}
			columns.push_back(*column);
		}
		if (columns.empty())
		{
			return Context.Fail(ExitUsage, "query: --columns names no column");
		}
	}
	else
	{
		for (const FStringLiteral name : bRows
			? std::span<const FStringLiteral>(DefaultRowColumns)
			: std::span<const FStringLiteral>(DefaultQueryColumns))
		{
			columns.push_back(*FindQueryColumn(name));
		}
	}

	std::optional<uint32> limit;
	if (const std::optional<FString> option = Context.FindOption("limit"))
	{
		limit = option->View().TrimStartAndEnd().ToUInt32();
		if (!limit || *limit == 0u)
		{
			return Context.Fail(ExitUsage, FString::Format("query: --limit={} is not a number from 1 up", *option));
		}
	}

	SDiagnostic error;
	std::optional<assets::SAssetQuery> query = assets::SAssetQuery::Parse(text, &error);
	if (!query)
	{
		return FailQuery(Context, "query", text, error);
	}
	if (bRows)
	{
		query->Scope(assets::ERecordScope::Rows);
	}
	if (limit)
	{
		query->LimitCount = *limit;
	}
	if (cookedTarget)
	{
		return RunCookedQuery(Context, text, *query, *cookedTarget);
	}
	if (cookedRegistry)
	{
		return RunCookedRegistryQuery(Context, text, *query, *cookedRegistry);
	}

	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "query", {}, run); result != ExitSuccess)
	{
		return result;
	}
	if (const int32 result = WaitForComputedTags(Context, "query", *run.Registry); result != ExitSuccess)
	{
		return result;
	}
	const assets::CRegistryView& view = run.View();
	assets::SCompiledQuery compiled;
	if (!view.Compile(*query, compiled, &error))
	{
		return FailQuery(Context, "query", text, error);
	}
	for (const SDiagnostic& note : compiled.Notes)
	{
		Context.PrintError(FString::Format("note: {}", note.Message));
	}
	if (!assets::UsesVcsStatus(compiled) && std::any_of(columns.begin(), columns.end(), [] (const SQueryColumn& Column)
		{
			return Column.Key == assets::GetSystemColumnName(assets::ESystemColumn::Vcs);
		}))
	{
		Context.PrintError("note: $Vcs is empty: only the editor asks for the status in version control");
	}
	std::vector<assets::SRecordId> records;
	const uint32 matched = view.Run(compiled, records);
	if (bRowColumns)
	{
		std::vector<FString> keys;
		assets::CollectColumnKeys(view, records, keys);
		for (const FString& key : keys)
		{
			if (std::optional<SQueryColumn> column = FindQueryColumn(key); column.has_value())
			{
				columns.push_back(std::move(*column));
			}
		}
	}

	if (!Context.bJson)
	{
		std::vector<std::vector<FString>> lines(1u);
		for (const SQueryColumn& column : columns)
		{
			lines.front().push_back(column.Key);
		}
		for (const assets::SRecordId record : records)
		{
			std::vector<FString>& line = lines.emplace_back();
			for (const SQueryColumn& column : columns)
			{
				line.push_back(ToDisplayText(assets::FormatColumnValues(view, record, column.Key)));
			}
		}
		PrintTable(Context, lines);
	}
	for (const assets::SRecordId record : records)
	{
		if (Context.bJson)
		{
			CJsonObject object;
			for (const SQueryColumn& column : columns)
			{
				AddColumn(object, view, record, column);
			}
			Context.PrintJson(object);
		}
	}
	Context.Print(FString::Format("{} of {} record(s)", records.size(), matched));
	Context.PrintJson(CJsonObject().AddUInt("matched", matched).AddUInt("shown", records.size()));
	return ExitSuccess;
}

// ---- refs, referencers ----


namespace
{
struct SEdgeLine
{
	FString From;       // the record that declares the edge (a sub-entry's "file#label")
	FString Target;     // as declared: the path written, or {guid} [hint]
	FString Resolved;   // the record it reaches, "" when it reaches none
	assets::EDepFlags Flags {};
	FString Field;
	FStringLiteral State;
};


// How an edge ended up (MSVC 14.38 needs the literals bound to constants to choose between them).
constexpr FStringLiteral StateResolved = "Resolved";
constexpr FStringLiteral StateUnresolved = "Unresolved";
constexpr FStringLiteral StateAmbiguous = "Ambiguous";
constexpr FStringLiteral StateCompanion = "Companion";

SEdgeLine MakeEdgeLine (const assets::CRegistryView& View, const assets::SDependencyView& Edge)
{
	SEdgeLine line;
	line.From = PathOf(View, Edge.From);
	line.Target = Edge.bGuidTarget
		? FString("{") + Edge.TargetId.Guid.ToString() + "}"
			+ (Edge.TargetPath.IsEmpty() ? FString() : " " + FString(Edge.TargetPath))
		: FString(Edge.TargetPath);
	line.Resolved = PathOf(View, Edge.To);
	line.Flags = Edge.Flags;
	line.Field = FString(Edge.FieldPath);
	line.State = Edge.bAmbiguous ? StateAmbiguous
		: Edge.bCompanion ? StateCompanion
		: (static_cast<uint32>(Edge.Flags) & static_cast<uint32>(assets::EDepFlags::Unresolved)) != 0u ? StateUnresolved
		: StateResolved;
	return line;
}

void PrintEdges (const CCommandletContext& Context, std::vector<SEdgeLine>& Edges, bool bByTarget)
{
	std::sort(Edges.begin(), Edges.end(), [bByTarget] (const SEdgeLine& A, const SEdgeLine& B)
	{
		const FString& a = bByTarget ? A.Target : A.From;
		const FString& b = bByTarget ? B.Target : B.From;
		if (a != b)
		{
			return assets::LessPortableThenBytes(a, b);
		}
		return std::tie(A.From, A.Target, A.Field, A.Flags) < std::tie(B.From, B.Target, B.Field, B.Flags);
	});
	for (const SEdgeLine& edge : Edges)
	{
		FString text = FString::Format("  {} -> {}", ToDisplayText(edge.From), ToDisplayText(edge.Target));
		if (!edge.Resolved.IsEmpty() && edge.Resolved != edge.Target)
		{
			text += FString::Format(" (= {})", ToDisplayText(edge.Resolved));
		}
		text += FString::Format("  flags={}", enum_::FormatFlags(edge.Flags));
		if (!edge.Field.IsEmpty())
		{
			text += FString::Format(" field={}", edge.Field);
		}
		text += FString::Format("  {}", edge.State);
		Context.Print(text);
		const std::vector<FString> flags = enum_::GetFlagNames(edge.Flags);
		Context.PrintJson(CJsonObject()
			.AddString("from", edge.From)
			.AddString("target", edge.Target)
			.AddString("resolved", edge.Resolved)
			.AddStringArray("flags", flags)
			.AddString("field", edge.Field)
			.AddString("state", edge.State));
	}
	Context.Print(FString::Format("{} edge(s)", Edges.size()));
}

/**
 * The record Asset names, resolved by the query engine as the search box resolves ref:/dep: targets (a mount path
 * with an optional "#label", else a unique name). False with the failure reported (a usage error).
 */
bool ResolveAsset (
	const CCommandletContext& Context,
	FStringView Verb,
	const assets::CRegistryView& View,
	const assets::SAssetQuery& Query,
	FStringView Asset,
	assets::SCompiledQuery& OutCompiled,
	assets::SRecordId& OutRecord,
	int32& OutExit)
{
	SDiagnostic error;
	if (!View.Compile(Query, OutCompiled, &error))
	{
		error.Column = 0u;
		OutExit = FailQuery(Context, Verb, Asset, error);
		return false;
	}
	const std::vector<assets::SRecordId> targets = assets::GetGraphTargets(OutCompiled);
	if (targets.empty() || !View.IsValid(targets.front()))
	{
		OutExit = Context.Fail(ExitInternalError, FString::Format("{}: {} resolved to no record", Verb, Asset));
		return false;
	}
	OutRecord = targets.front();
	return true;
}

void PrintNote (const CCommandletContext& Context, FStringView Text)
{
	Context.Print(FString::Format("  {}", Text));
	Context.PrintJson(CJsonObject().AddString("kind", "note").AddString("text", Text));
}

// That a document which may refer to Record cannot be read: what is listed may not be all.
void PrintUnreadDocuments (
	const CCommandletContext& Context,
	const assets::CRegistryView& View,
	assets::SRecordId Record)
{
	assets::SAssetData asset;
	if (!View.GetRecord(View.GetOwner(Record), asset))
	{
		return;
	}
	const FString targets[] = { FString(asset.MountPath) };
	const FString unread =
		assets::DescribeUnreadDocuments(View, targets, [&asset] (FStringView Path) { return Path == asset.MountPath; });
	if (!unread.IsEmpty())
	{
		PrintNote(Context, unread);
	}
}
}


// refs <asset>: the asset's edges (every edge of its file for an asset record, the sub-entry's own for "file#label"),
// with flags, field path and whether each resolved.
int32 RunRefs (CCommandletContext& Context)
{
	if (Context.Arguments.size() != 1u)
	{
		return Context.Fail(
			ExitUsage, "refs: takes one asset: a mount path (with #label for a sub-asset) or a unique name");
	}
	const FString& asset = Context.Arguments[0];
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "refs", {}, run); result != ExitSuccess)
	{
		return result;
	}
	const assets::CRegistryView& view = run.View();
	assets::SCompiledQuery compiled;
	assets::SRecordId record;
	int32 exitCode = ExitSuccess;
	if (!ResolveAsset(
		Context, "refs", view, assets::SAssetQuery().ReferencedBy(asset), asset, compiled, record, exitCode))
	{
		return exitCode;
	}
	std::vector<SEdgeLine> edges;
	view.ForEachDependency(
		record, assets::EDepFlags {}, assets::EDepFlags {},
		[&] (const assets::SDependencyView& Edge) { edges.push_back(MakeEdgeLine(view, Edge)); });
	Context.Print(FString::Format("{} references:", ToDisplayText(PathOf(view, record))));
	PrintEdges(Context, edges, true);
	assets::SAssetData owner;
	if (view.GetRecord(view.GetOwner(record), owner)
		&& assets::FormatColumnValues(view, owner.Record, "$ImportStatus")
			== enum_::ToString(assets::EImportStatus::AnalyzeFailed))
	{
		const FString leaf = ToDisplayText(assets::GetMountPathLeaf(owner.MountPath));
		PrintNote(Context, FString::Format("{} cannot be read, so what it uses is not known", leaf));
	}
	return ExitSuccess;
}

// referencers <asset> [--transitive]: the edges that resolve to the asset; with --transitive every record that reaches
// it over resolved edges (ref:~X), in the query engine's order.
int32 RunReferencers (CCommandletContext& Context)
{
	if (Context.Arguments.size() != 1u)
	{
		return Context.Fail(
			ExitUsage, "referencers: takes one asset: a mount path (with #label for a sub-asset) or a unique name");
	}
	const FString& asset = Context.Arguments[0];
	const bool bTransitive = Context.HasOption("transitive");
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "referencers", {}, run); result != ExitSuccess)
	{
		return result;
	}
	const assets::CRegistryView& view = run.View();
	assets::SCompiledQuery compiled;
	assets::SRecordId record;
	int32 exitCode = ExitSuccess;
	if (!ResolveAsset(
		Context, "referencers", view, assets::SAssetQuery().References(asset, bTransitive), asset, compiled, record,
		exitCode))
	{
		return exitCode;
	}
	if (bTransitive)
	{
		std::vector<assets::SRecordId> records;
		view.Run(compiled, records);
		Context.Print(FString::Format("{} is reached by:", ToDisplayText(PathOf(view, record))));
		for (const assets::SRecordId found : records)
		{
			const FString path = PathOf(view, found);
			const FStringView type = TypeNameOf(view, found);
			Context.Print(FString::Format("  {}  {}", ToDisplayText(path), type));
			Context.PrintJson(CJsonObject().AddString("path", path).AddString("type", type));
		}
		Context.Print(FString::Format("{} record(s)", records.size()));
		PrintUnreadDocuments(Context, view, record);
		return ExitSuccess;
	}
	std::vector<SEdgeLine> edges;
	view.ForEachReferencer(
		record, assets::EDepFlags {}, assets::EDepFlags {},
		[&] (const assets::SDependencyView& Edge) { edges.push_back(MakeEdgeLine(view, Edge)); });
	Context.Print(FString::Format("{} is referenced by:", ToDisplayText(PathOf(view, record))));
	PrintEdges(Context, edges, false);
	PrintUnreadDocuments(Context, view, record);
	return ExitSuccess;
}

// ---- explain ----


namespace
{
// "Content/Art/Assets.yml:4 (rule 2)", "Config/Assets.yml:24", or the default's name.
FString FormatProvenance (const assets::SProvenance& Source, FStringView Default)
{
	if (Source.File.IsEmpty())
	{
		return FString(Default);
	}
	FString text = Source.File;
	if (Source.Line > 0u)
	{
		text.AppendFormat(":{}", Source.Line);
	}
	if (Source.RuleIndex >= 0)
	{
		text.AppendFormat(" (rule {})", Source.RuleIndex + 1);
	}
	return text;
}


// The meta beside a file, as explain shows it: its spelling on disk (empty: none), the registry's state of the pair, and
// the parse of its bytes.
struct SExplainMeta
{
	FString File;   // its mount path
	assets::EMetaState State = assets::EMetaState::PendingMeta;
	assets::SMetaParseResult Parsed;
};


SExplainMeta ReadExplainMeta (
	const assets::CRegistryView& View,
	const assets::CMountTable& Mounts,
	FStringView MountPath)
{
	SExplainMeta out;
	if (const std::optional<uint32> row = View.FindFile(MountPath); row.has_value())
	{
		assets::SFileData file;
		if (View.GetFile(*row, file))
		{
			out.State = file.MetaState;
		}
	}
	const std::optional<uint32> metaRow = View.FindFile(assets::GetMetaPath(MountPath));
	assets::SFileData meta;
	if (!metaRow.has_value() || !View.GetFile(*metaRow, meta) || meta.Class != assets::EFileClass::Meta)
	{
		return out;
	}
	out.File = FString(meta.MountPath);
	const std::optional<std::filesystem::path> path = Mounts.FromMountPath(meta.MountPath);
	FString bytes;
	if (path.has_value() && platform::ReadFileChunksStable(*path, [&bytes] (std::span<const uint8> Chunk)
		{
			bytes += FStringView(reinterpret_cast<const char*>(Chunk.data()), static_cast<uint32>(Chunk.size()));
		}) == platform::EStableRead::Stable)
	{
		assets::ParseMeta(bytes, out.Parsed);
	}
	else
	{
		out.Parsed.State = assets::EMetaParseState::Broken;
	}
	return out;
}

const assets::SProvenance* FindProvenance (const assets::SEffectiveFileSettings& Settings, FStringView Field)
{
	for (const auto& [name, source] : Settings.Provenance)
	{
		if (name == Field)
		{
			return &source;
		}
	}
	return nullptr;
}

CJsonObject ProvenanceObject (const assets::SProvenance* Source)
{
	CJsonObject object;
	object.AddString("file", Source != nullptr ? Source->File.View() : FStringView())
		.AddUInt("line", Source != nullptr ? Source->Line : 0u)
		.AddInt("rule", Source != nullptr && Source->RuleIndex >= 0 ? Source->RuleIndex + 1 : 0);
	return object;
}
}


/**
 * explain <file>: the effective importer, class, settings, cook rule, chunk and labels of one file, each with the rule
 * file and line that set it (§13.2; no step list until M6), the rule files consulted, the notes, and what the registry
 * holds for it. <file> is a mount path ("/Project/Textures/Rock.png") or a disk path, absolute or relative to the
 * working directory. Where no file is, it says so first and what the rules would make of one, and ends as an argument does
 * that names nothing.
 */
int32 RunExplain (CCommandletContext& Context)
{
	if (Context.Arguments.size() != 1u)
	{
		return Context.Fail(ExitUsage, "explain: takes one file: a mount path (/Project/...) or a path on disk");
	}
	const FString& argument = Context.Arguments[0];
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "explain", {}, run); result != ExitSuccess)
	{
		return result;
	}
	int32 exitCode = ExitSuccess;
	const std::optional<FString> resolved = ResolveFileArgument(Context, "explain", *run.Mounts, argument, exitCode);
	if (!resolved)
	{
		return exitCode;
	}
	FString mountPath = *resolved;

	const assets::CRegistryView& view = run.View();
	const assets::CRulesEngine& rules = run.Registry->GetRules();
	// The registry's spelling of the file when it holds it (the one its records use), and its type for Type rules.
	assets::SFileFacts facts;
	assets::SAssetData record;
	bool bRecord = false;
	if (const std::optional<assets::SRecordId> found = view.FindByPath(mountPath))
	{
		bRecord = view.GetRecord(*found, record);
		if (bRecord)
		{
			mountPath = record.MountPath;
			facts.Type = record.Type;
		}
	}
	const std::optional<std::filesystem::path> onDisk = run.Mounts->FromMountPath(mountPath);
	const std::optional<platform::SFileStat> stat = onDisk.has_value() ? platform::Stat(*onDisk) : std::nullopt;
	const bool bExists = stat.has_value() && !stat->bDirectory;
	// The file's meta applies last (importer default < rules < meta), so its fields name it as their provenance.
	const SExplainMeta meta = ReadExplainMeta(view, *run.Mounts, mountPath);
	if (meta.Parsed.State == assets::EMetaParseState::Ok && !meta.File.IsEmpty())
	{
		facts.Meta = &meta.Parsed.Meta;
	}
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const assets::SScanScope> scope =
		rules.OpenFolderScope(assets::GetMountPathParent(mountPath), diagnostics);
	const assets::SRuleExplanation explanation = rules.Explain(*scope, mountPath, facts);
	const assets::SEffectiveFileSettings& settings = explanation.Settings;

	if (!bExists)
	{
		Context.Print(
			FString::Format("no file is at {}: this is what the rules would make of one", ToDisplayText(mountPath)));
	}
	Context.Print(ToDisplayText(mountPath));
	CJsonObject json;
	json.AddString("path", mountPath).AddBool("exists", bExists);
	if (!explanation.Verdict)
	{
		Context.Print(FString::Format("  excluded: {}", explanation.ExcludedBy));
		json.AddBool("excluded", true).AddString("excludedBy", explanation.ExcludedBy);
	}
	else
	{
		json.AddBool("excluded", false);
		const FStringView importer =
			settings.Importer != nullptr ? FStringView(settings.Importer->Name) : FStringView();
		const assets::SProvenance* importerSource = FindProvenance(settings, "Importer");
		Context.Print(FString::Format(
			"  importer  {:<16} {}", importer.IsEmpty() ? FStringView("-") : importer,
			FormatProvenance(
				importerSource != nullptr ? *importerSource : assets::SProvenance {},
				importer.IsEmpty() ? FStringView("no importer claims it") : FStringView("by extension"))));
		Context.Print(FString::Format(
			"  class     {}{}", enum_::ToString(settings.Class), settings.bQuiet ? " (quiet: Scan.Quiet)" : ""));
		const assets::SProvenance* cookSource = FindProvenance(settings, "Cook");
		const assets::SProvenance* chunkSource = FindProvenance(settings, "Chunk");
		Context.Print(FString::Format(
			"  cook      {:<16} {}", enum_::ToString(settings.CookRule),
			FormatProvenance(cookSource != nullptr ? *cookSource : assets::SProvenance {}, "default")));
		Context.Print(FString::Format(
			"  chunk     {:<16} {}", settings.Chunk,
			FormatProvenance(chunkSource != nullptr ? *chunkSource : assets::SProvenance {}, "default")));
		std::vector<CJsonObject> labels;
		for (const FString& label : settings.RuleLabels)
		{
			const assets::SProvenance* source = FindProvenance(settings, FString("Labels.") + label);
			Context.Print(FString::Format(
				"  label     {:<16} {}", label,
				FormatProvenance(source != nullptr ? *source : assets::SProvenance {}, "-")));
			labels.push_back(CJsonObject()
				.AddString("label", label)
				.AddObject("source", ProvenanceObject(source))
				.AddBool("authored", false));
		}
		// The meta's own labels (§5.2 LABELS, "authored"): what Label selectors match.
		for (const FString& label : settings.AuthoredLabels)
		{
			const assets::SProvenance* source = FindProvenance(settings, FString("Labels.") + label);
			Context.Print(FString::Format(
				"  label     {:<16} {} (authored)", label,
				FormatProvenance(source != nullptr ? *source : assets::SProvenance {}, "-")));
			labels.push_back(CJsonObject()
				.AddString("label", label)
				.AddObject("source", ProvenanceObject(source))
				.AddBool("authored", true));
		}
		std::vector<CJsonObject> fields;
		if (settings.Settings.Table != nullptr)
		{
			Context.Print(FString::Format("  settings ({}):", settings.Settings.Table->Name));
			for (const assets::SSettingValue& value : settings.Settings.Values)
			{
				const FStringView field = settings.Settings.Table->Fields[value.Field].Name;
				Context.Print(FString::Format(
					"    {:<14} {:<12} {}", field, value.Text, FormatProvenance(value.Source, "default")));
				fields.push_back(CJsonObject()
					.AddString("field", field)
					.AddString("value", value.Text)
					.AddObject("source", ProvenanceObject(&value.Source)));
			}
		}
		json.AddString("importer", importer)
			.AddObject("importerSource", ProvenanceObject(importerSource))
			.AddString("class", enum_::ToString(settings.Class))
			.AddBool("quiet", settings.bQuiet)
			.AddString("cook", enum_::ToString(settings.CookRule))
			.AddObject("cookSource", ProvenanceObject(cookSource))
			.AddUInt("chunk", settings.Chunk)
			.AddObject("chunkSource", ProvenanceObject(chunkSource))
			.AddObjectArray("labels", labels)
			.AddString(
				"settingsTable",
				settings.Settings.Table != nullptr ? FStringView(settings.Settings.Table->Name) : FStringView())
			.AddObjectArray("settings", fields)
			.AddBool("typeIncluded", explanation.bTypeIncluded);
	}
	std::vector<CJsonObject> chain;
	Context.Print("  rule files consulted, deepest first:");
	for (const assets::SRuleChainEntry& entry : explanation.Chain)
	{
		Context.Print(FString::Format(
			"    {} ({}){}", entry.Origin.File, entry.Origin.MountName, entry.RulesHash == 0u ? " - no rules" : ""));
		chain.push_back(CJsonObject()
			.AddString("file", entry.Origin.File)
			.AddString("mount", entry.Origin.MountName)
			.AddString("hash", FString::Format("{:016x}", entry.RulesHash)));
	}
	for (const FString& note : explanation.Notes)
	{
		Context.Print(FString::Format("  note: {}", note));
	}
	// The meta: where it is, what the registry made of the pair, the GUID it gives the record; then the ids and paths that
	// resolve to the record besides its own (a meta's Aliases, a renamed sub-asset's old label; FormerPaths).
	CJsonObject metaJson;
	if (meta.File.IsEmpty())
	{
		Context.Print(FString::Format("  meta      none ({})", enum_::ToString(meta.State)));
	}
	else
	{
		const bool bOk = meta.Parsed.State == assets::EMetaParseState::Ok;
		const FString guid = bOk ? meta.Parsed.Meta.Guid.ToString() : FString();
		const FString file = rules.GetMetaProvenance(*scope, mountPath);
		Context.Print(FString::Format(
			"  meta      {}  {}{}", file, enum_::ToString(meta.State),
			bOk ? FString::Format("  {{{}}}", guid) : FString("  (does not parse)")));
		metaJson.AddString("file", file).AddString("path", meta.File).AddString("guid", guid).AddBool("parses", bOk);
	}
	metaJson.AddString("state", enum_::ToString(meta.State));
	std::vector<FString> aliases;
	std::vector<FString> formerPaths;
	std::vector<FString> formerNames;
	if (bRecord)
	{
		view.ForEachAlias(record.Record, [&] (const assets::SAssetId& Alias)
		{
			aliases.push_back(
				Alias.SubId == 0u
					? Alias.Guid.ToString()
					: FString::Format("{}#{:016x}", Alias.Guid.ToString(), Alias.SubId));
		});
		view.ForEachFormerPath(record.Record, [&] (FStringView Path) { formerPaths.emplace_back(Path); });
		for (const FString& alias : aliases)
		{
			Context.Print(FString::Format("  alias     {{{}}}", alias));
		}
		for (const FString& path : formerPaths)
		{
			Context.Print(FString::Format("  formerly  {}", ToDisplayText(path)));
		}
		view.ForEachFormerName(record.Record, [&] (FStringView Name, assets::EFormerNameSource Source, bool bResolves)
		{
			formerNames.emplace_back(Name);
			Context.Print(FString::Format(
				"  formerly  {} ({}{})", Name, assets::DescribeFormerNameSource(Source),
				bResolves ? "" : "; finds nothing or another asset, NAME003"));
		});
		Context.Print(FString::Format(
			"  registry: {}, importer {}, id {{{}}}{}", TypeNameOf(view, record.Record),
			view.GetImporterName(record.Record), record.Id.Guid.ToString(),
			meta.State == assets::EMetaState::PendingMeta ? " (provisional: no meta yet)" : ""));
	}
	else
	{
		Context.Print("  registry: no record");
	}
	json.AddObjectArray("chain", chain)
		.AddStringArray("notes", explanation.Notes)
		.AddBool("record", bRecord)
		.AddString("recordType", bRecord ? TypeNameOf(view, record.Record) : FStringView())
		.AddObject("meta", metaJson)
		.AddStringArray("aliases", aliases)
		.AddStringArray("formerPaths", formerPaths)
		.AddStringArray("formerNames", formerNames);
	Context.PrintJson(json);
	return bExists ? ExitSuccess : ExitUsage;
}

// ---- list-rules ----

// list-rules: every rule file the mounts have (each mount's Config/Assets.yml, every folder Assets.yml the scan entered)
// with its normalised entries; --json prints exactly Rules.cache's lines. Writes no Rules.cache (it holds no lock).
int32 RunListRules (CCommandletContext& Context)
{
	if (!Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "list-rules: takes no arguments");
	}
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "list-rules", {}, run); result != ExitSuccess)
	{
		return result;
	}
	const assets::SRulesListing listing = run.Registry->GetRules().GetListing();
	if (Context.bJson)
	{
		const FString cache = assets::FormatRulesCache(listing);
		for (const FStringView line : cache.View().Split('\n'))
		{
			if (!line.TrimStartAndEnd().IsEmpty())
			{
				Context.PrintJsonLine(line.TrimEnd());
			}
		}
		return ExitSuccess;
	}
	uint32 malformed = 0u;
	for (const assets::SRuleFileListing& file : listing.Files)
	{
		Context.Print(FString::Format(
			"{} ({}, {}) {:016x}{}", ToDisplayText(file.Origin.File), ToDisplayText(file.Origin.FolderMountPath),
			enum_::ToString(file.Origin.Level), file.RulesHash,
			file.bMalformed ? " MALFORMED (its last good rules apply)" : ""));
		for (const assets::SRuleListEntry& entry : file.Entries)
		{
			Context.Print(FString::Format(
				"  {:>4}  {:<18} {}{}", entry.Line, entry.Kind, entry.Text,
				entry.RuleIndex >= 0 ? FString::Format("  (rule {})", entry.RuleIndex + 1) : FString()));
		}
		for (const SDiagnostic& diagnostic : file.Diagnostics)
		{
			Context.Print(FString::Format(
				"  {} {}:{}:{}: {}", FormatDiagnosticCode(diagnostic.Code), diagnostic.File, diagnostic.Line,
				diagnostic.Column, diagnostic.Message));
		}
		malformed += file.bMalformed ? 1u : 0u;
	}
	Context.Print(FString::Format(
		"{} rule file(s){}", listing.Files.size(),
		malformed > 0u ? FString::Format(", {} malformed", malformed) : FString()));
	return ExitSuccess;
}

// ---- dump ----


namespace
{
// The build service goes before the run's registry, whatever way the verb returns.
struct SReleaseDumpBuildService
{
	CCommandletContext& Context;
	~SReleaseDumpBuildService () { Context.ReleaseBuildService(); }
};


[[nodiscard]] uint16 LoadU16 (std::span<const uint8> Bytes, size_t At)
{
	return static_cast<uint16>(Bytes[At] | (Bytes[At + 1u] << 8u));
}

[[nodiscard]] uint32 LoadU32 (std::span<const uint8> Bytes, size_t At)
{
	return static_cast<uint32>(LoadU16(Bytes, At)) | (static_cast<uint32>(LoadU16(Bytes, At + 2u)) << 16u);
}

[[nodiscard]] uint64 LoadU64 (std::span<const uint8> Bytes, size_t At)
{
	return static_cast<uint64>(LoadU32(Bytes, At)) | (static_cast<uint64>(LoadU32(Bytes, At + 4u)) << 32u);
}


// §11.3's cooked container at the front of a Header chunk, as its one generic reader reads it (ReadCookedContainer,
// Assets/Types/CookedLayout.h; M8 decision 23): the fixed header, the import table (SCookedImport { SGuid; u64 SubId }), the
// bulk table and the payload's place.
struct SCookedHeaderView
{
	assets::SCookedContainerView Container;
	std::vector<assets::SAssetId> Imports;
	std::vector<assets::SCookedBulkEntry> Bulks;
};


// nullopt with Error empty: no cooked container (no 'FRTC' magic); with Error: one this build does not read, and why.
std::optional<SCookedHeaderView> ParseCookedHeader (std::span<const uint8> Bytes, FString& Error)
{
	Error.Clear();
	if (Bytes.size() < 4u || Bytes[0] != 'F' || Bytes[1] != 'R' || Bytes[2] != 'T' || Bytes[3] != 'C')
	{
		return std::nullopt;
	}
	SCookedHeaderView out;
	if (!assets::ReadCookedContainer(Bytes, out.Container, Error))
	{
		return std::nullopt;
	}
	for (uint32 i = 0u; i < out.Container.ImportCount; ++i)
	{
		const assets::SCookedImport import = out.Container.GetImport(i);
		out.Imports.push_back(assets::SAssetId { import.Guid, import.SubId });
	}
	for (uint32 i = 0u; i < out.Container.BulkCount; ++i)
	{
		out.Bulks.push_back(out.Container.GetBulk(i));
	}
	return out;
}

[[nodiscard]] FStringView GetTextureFormatName (assets::ETextureFormat Format) noexcept
{
	return Format == assets::ETextureFormat::Rgba8Unorm ? FStringView("Rgba8Unorm") : FStringView("?");
}

/**
 * A cooked texture's Header payload (M8 decision 23; Assets/Types/TextureTypes.h), read through ReadCookedTexturePayload, the
 * one reader the texture type's Decode uses too: its format, size, colour space, mip count, mean colour (the floats and
 * their bits, decision 14), tight and footprint bytes, then each mip with its pitch, rows and where it lies - its chunk (or
 * its bands' chunks, with the rows a band holds) by chunk index and value name, and its offset in that chunk (a Tail mip's
 * footprint offset).
 */
void PrintTexturePayload (const CCommandletContext& Context, const assets::SCookedContainerView& Container)
{
	assets::SCookedTexture texture;
	FString error;
	if (!assets::ReadCookedTexturePayload(Container, texture, error))
	{
		Context.Print(FString::Format("    texture: no cooked texture this build reads: {}", error));
		return;
	}
	assets::STexturePlan plan;
	(void)assets::PlanTextureChunks(texture.Width, texture.Height, texture.GetMipCount(), plan);   // the reader checked it plans
	const std::array<float, 4> mean = texture.GetMeanColor();
	Context.Print(FString::Format(
		"    texture: {} {}x{}, {}, {} mip(s), mean colour {} {} {} {} (bits {:08x} {:08x} {:08x} {:08x}), tight {} bytes, "
		"footprint {} bytes, {} chunk(s)",
		GetTextureFormatName(texture.Format), texture.Width, texture.Height,
		assets::GetTextureColorSpaceName(texture.ColorSpace), texture.GetMipCount(), mean[0], mean[1], mean[2], mean[3],
		texture.MeanColorBits[0], texture.MeanColorBits[1], texture.MeanColorBits[2], texture.MeanColorBits[3],
		texture.TightBytes, texture.FootprintBytes, plan.Chunks.size()));
	Context.PrintJson(CJsonObject()
		.AddString("kind", "texture")
		.AddString("format", GetTextureFormatName(texture.Format))
		.AddUInt("width", texture.Width)
		.AddUInt("height", texture.Height)
		.AddString("colorSpace", assets::GetTextureColorSpaceName(texture.ColorSpace))
		.AddUInt("mips", texture.GetMipCount())
		.AddString("meanColor", FString::Format("{} {} {} {}", mean[0], mean[1], mean[2], mean[3]))
		.AddString(
			"meanColorBits",
			FString::Format(
				"{:08x} {:08x} {:08x} {:08x}", texture.MeanColorBits[0], texture.MeanColorBits[1],
				texture.MeanColorBits[2], texture.MeanColorBits[3]))
		.AddUInt("tightBytes", texture.TightBytes)
		.AddUInt("footprintBytes", texture.FootprintBytes)
		.AddUInt("chunks", plan.Chunks.size()));
	for (uint32 m = 0u; m < texture.GetMipCount(); ++m)
	{
		const assets::SCookedTextureMip& mip = texture.Mips[m];
		const uint32 firstChunk = mip.FirstBulk + 1u;
		std::vector<FString> names;
		for (uint32 b = 0u; b < mip.BulkCount && mip.FirstBulk + b < plan.Chunks.size(); ++b)
		{
			names.push_back(assets::GetTextureChunkName(plan.Chunks[mip.FirstBulk + b]));
		}
		const FString where = mip.BulkCount > 1u
			? FString::Format(
				"chunks {}-{} ({}..{}), {} bands of {} rows", firstChunk, firstChunk + mip.BulkCount - 1u,
				names.empty() ? FString() : names.front(), names.empty() ? FString() : names.back(), mip.BulkCount,
				mip.RowsPerBand)
			: FString::Format("chunk {} ({})", firstChunk, names.empty() ? FString() : names.front());
		Context.Print(FString::Format(
			"    mip {}: {}x{}, row pitch {}, {} rows, {} at {}", m, mip.Width, mip.Height, mip.RowPitch, mip.RowCount,
			where, mip.OffsetInBulk));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "mip")
			.AddUInt("mip", m)
			.AddUInt("width", mip.Width)
			.AddUInt("height", mip.Height)
			.AddUInt("rowPitch", mip.RowPitch)
			.AddUInt("rowCount", mip.RowCount)
			.AddUInt("firstChunk", firstChunk)
			.AddUInt("chunks", mip.BulkCount)
			.AddUInt("rowsPerBand", mip.RowsPerBand)
			.AddUInt("offset", mip.OffsetInBulk)
			.AddStringArray("chunkNames", names));
	}
}

/**
 * A cooked mesh's Header payload (M9a decision 20; Assets/Types/MeshTypes.h), read through ReadCookedMeshPayload, the one
 * reader the mesh type's Decode uses too: its counts, vertex and RT layouts, flags, bounds (the floats and their bits), each
 * section of its table (index and vertex ranges, material index, area, centroid, bounds), then each stream with its chunk
 * index and raw size. The chunk lines PrintChunk prints for chunks 1-3 carry each stream's raw BLAKE3-160, the hashes the
 * mesh-contents line (Assets/Types/MeshContentsLine.h) calls vb, ib and rt.
 */
void PrintMeshPayload (const CCommandletContext& Context, const assets::SCookedContainerView& Container)
{
	assets::SCookedMeshView mesh;
	FString error;
	if (!assets::ReadCookedMeshPayload(Container, mesh, error))
	{
		Context.Print(FString::Format("    mesh: no cooked mesh this build reads: {}", error));
		return;
	}

	const FString vertexLayout = mesh.VertexLayout == assets::EVertexLayout::Vertex72
		? FString("Vertex72")
		: FString::Format("?{}", static_cast<uint16>(mesh.VertexLayout));
	const FString rtLayout = mesh.RtLayout == assets::ERtVertexLayout::Rt28 ? FString("Rt28")
		: mesh.RtLayout == assets::ERtVertexLayout::None ? FString("None")
		: FString::Format("?{}", static_cast<uint16>(mesh.RtLayout));
	const FString boundsMin = FString::Format("{} {} {}", mesh.BoundsMin[0], mesh.BoundsMin[1], mesh.BoundsMin[2]);
	const FString boundsMax = FString::Format("{} {} {}", mesh.BoundsMax[0], mesh.BoundsMax[1], mesh.BoundsMax[2]);
	Context.Print(FString::Format(
		"    mesh: {} vertices, {} indices, {} section(s), vertex layout {}, RT layout {}, flags {:08x}",
		mesh.VertexCount, mesh.IndexCount, mesh.SectionCount, vertexLayout, rtLayout, mesh.Flags));
	Context.Print(FString::Format(
		"    mesh bounds: min {}, max {} (bits {:08x} {:08x} {:08x} {:08x} {:08x} {:08x})", boundsMin, boundsMax,
		std::bit_cast<uint32>(mesh.BoundsMin[0]), std::bit_cast<uint32>(mesh.BoundsMin[1]),
		std::bit_cast<uint32>(mesh.BoundsMin[2]), std::bit_cast<uint32>(mesh.BoundsMax[0]),
		std::bit_cast<uint32>(mesh.BoundsMax[1]), std::bit_cast<uint32>(mesh.BoundsMax[2])));
	Context.PrintJson(CJsonObject()
		.AddString("kind", "mesh")
		.AddUInt("vertices", mesh.VertexCount)
		.AddUInt("indices", mesh.IndexCount)
		.AddUInt("sections", mesh.SectionCount)
		.AddString("vertexLayout", vertexLayout)
		.AddString("rtLayout", rtLayout)
		.AddUInt("flags", mesh.Flags)
		.AddString("boundsMin", boundsMin)
		.AddString("boundsMax", boundsMax));
	for (uint32 i = 0u; i < mesh.SectionCount; ++i)
	{
		const graphics::SMeshSection section = mesh.GetSection(i);
		const FString centroid =
			FString::Format("{} {} {}", section.Centroid.x, section.Centroid.y, section.Centroid.z);
		const FString sectionMin =
			FString::Format("{} {} {}", section.BoundsMin.x, section.BoundsMin.y, section.BoundsMin.z);
		const FString sectionMax =
			FString::Format("{} {} {}", section.BoundsMax.x, section.BoundsMax.y, section.BoundsMax.z);
		const FString area = FString::Format("{}", section.Area);
		Context.Print(FString::Format(
			"    mesh section {}: indices {} +{}, vertices {} +{}, material {}, area {}, centroid {}, bounds {} .. {}",
			i, section.IndexOffset, section.IndexCount, section.VertexOffset, section.VertexCount,
			section.MaterialIndex, area, centroid, sectionMin, sectionMax));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "meshSection")
			.AddUInt("section", i)
			.AddUInt("indexOffset", section.IndexOffset)
			.AddUInt("indexCount", section.IndexCount)
			.AddUInt("vertexOffset", section.VertexOffset)
			.AddUInt("vertexCount", section.VertexCount)
			.AddUInt("material", section.MaterialIndex)
			.AddString("area", area)
			.AddString("centroid", centroid)
			.AddString("boundsMin", sectionMin)
			.AddString("boundsMax", sectionMax));
	}

	const auto printStream = [&Context] (FStringView Name, uint32 Chunk, uint32 Count, uint32 RecordBytes)
	{
		const uint64 rawBytes = static_cast<uint64>(Count) * RecordBytes;
		Context.Print(FString::Format(
			"    mesh stream {}: chunk {}, {} raw bytes ({} x {})", Name, Chunk, rawBytes, Count, RecordBytes));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "meshStream")
			.AddString("name", Name)
			.AddUInt("chunk", Chunk)
			.AddUInt("rawBytes", rawBytes)
			.AddUInt("count", Count)
			.AddUInt("recordBytes", RecordBytes));
	};
	printStream(assets::MeshVerticesValue, 1u, mesh.VertexCount, assets::SVertexBytes);
	printStream(assets::MeshIndicesValue, 2u, mesh.IndexCount, 4u);
	if (mesh.HasRtStream())
	{
		printStream(assets::MeshRtVerticesValue, 3u, mesh.VertexCount, assets::SRtVertexBytes);
	}
	else
	{
		Context.Print(FString::Format(
			"    mesh stream {}: none (no RT stream: its target has no RHI)", assets::MeshRtVerticesValue));
	}
}

/**
 * A cooked model's Header (M9a decision 21; Assets/Types/MeshTypes.h), read whole through ReadCookedModel: its mesh import,
 * then its materials in Assimp's index order, each by the import it names - by the run's registry when it has one (a
 * zero-GUID import names this asset itself, Self: "file#label"; a remapped material its document's path), else by id
 * (dump chunk has no registry).
 */
void PrintModelPayload (
	const CCommandletContext& Context,
	std::span<const uint8> Header,
	const assets::CRegistryView* View,
	const assets::SAssetId& Self)
{
	assets::SCookedModel model;
	FString error;
	if (!assets::ReadCookedModel(Header, model, error))
	{
		Context.Print(FString::Format("    model: no cooked model this build reads: {}", error));
		return;
	}

	const auto importName = [View, &Self] (const assets::SCookedImport& Import) -> FString
	{
		const bool bSelf = !Import.Guid.IsValid();
		const assets::SAssetId id { bSelf ? Self.Guid : Import.Guid, Import.SubId };
		const std::optional<assets::SRecordId> record = View != nullptr ? View->Find(id) : std::nullopt;
		assets::SAssetData data;
		if (record && View->GetRecord(*record, data))
		{
			return std::move(data.MountPath);
		}
		return bSelf
			? FString::Format("self#{:016x}", Import.SubId)
			: FString::Format(
				"{{{}}}{}", Import.Guid.ToString(),
				Import.SubId != 0u ? FString::Format("#{:016x}", Import.SubId) : FString());
	};
	const auto printImportJson = [&Context] (FStringView Role, uint32 Index, uint32 Import, FStringView Name)
	{
		Context.PrintJson(CJsonObject()
			.AddString("kind", "modelImport")
			.AddString("role", Role)
			.AddUInt("index", Index)
			.AddUInt("import", Import)
			.AddString("name", Name));
	};

	Context.Print(FString::Format(
		"    model: mesh import {}, {} material(s), {} node(s)", model.MeshImport, model.MaterialImports.size(),
		model.NodeCount));
	Context.PrintJson(CJsonObject()
		.AddString("kind", "model")
		.AddUInt("meshImport", model.MeshImport)
		.AddUInt("materials", model.MaterialImports.size())
		.AddUInt("nodes", model.NodeCount));
	const FString meshName = importName(model.Imports[model.MeshImport]);
	Context.Print(FString::Format("    model mesh: import {} = {}", model.MeshImport, meshName));
	printImportJson("mesh", 0u, model.MeshImport, meshName);
	for (uint32 i = 0u; i < model.MaterialImports.size(); ++i)
	{
		const uint32 import = model.MaterialImports[i];
		const FString name = importName(model.Imports[import]);
		Context.Print(FString::Format("    model material {}: import {} = {}", i, import, name));
		printImportJson("material", i, import, name);
	}
}


// The stored bytes of one chunk as raw bytes (a zstd chunk decompressed), and whether they match their raw hash.
struct SChunkBytes
{
	std::optional<std::vector<uint8>> Raw;
	bool bHashMatches = false;
};


SChunkBytes DecodeChunk (
	std::span<const uint8> Stored,
	assets::EChunkCodec Codec,
	uint32 RawSize,
	const hash::SContentHash& RawHash)
{
	SChunkBytes out;
	if (Codec == assets::EChunkCodec::Zstd)
	{
		out.Raw = compression::DecompressZstd(Stored, RawSize);
	}
	else
	{
		out.Raw = std::vector<uint8>(Stored.begin(), Stored.end());
	}
	out.bHashMatches = out.Raw && hash::HashContent(*out.Raw) == RawHash;
	return out;
}


/**
 * A dumped payload's references as text (reflect::IReferenceText, for the tree the payload is shown as): every id the
 * cooked reader gives a reference is one of the header's imports, so its GUID and sub-asset id are the import's. With the
 * run's registry (dump asset) the target's file is the path hint and a row is named by its key; without one (dump chunk: a
 * cooked registry keeps neither paths nor row keys) a row is named by its id ("#<id>", as the Loaded assets window names a
 * row it cannot find), with the id beside it, so the text still says which row it is.
 */
class CDumpReferenceText final : public reflect::IReferenceText
{
public:
	CDumpReferenceText (std::span<const assets::SAssetId> InImports, const assets::CRegistryView* InView) noexcept
		: Imports(InImports)
		, View(InView)
	{}

	virtual bool AssetToText (assets::SAssetId64 Id, assets::SArchiveRef& Out) const override
	{
		const assets::SAssetId* const import = FindImport(Id);
		if (import == nullptr)
		{
			return false;
		}
		Out = assets::SArchiveRef {};
		Out.Id = *import;
		Out.Path = FindPath(Id);
		return true;
	}

	virtual bool RowToText (const assets::SRowKey& Row, assets::SArchiveRef& Out) const override
	{
		const assets::SAssetId* const table = FindImport(Row.Table);
		if (table == nullptr || Row.RowId == 0u)
		{
			return false;
		}
		FString key = FString::Format("#{:016x}", Row.RowId);
		assets::SAssetData row;
		const std::optional<assets::SRecordId> tableRecord = View != nullptr ? View->Find(Row.Table) : std::nullopt;
		const std::optional<assets::SRecordId> rowRecord =
			tableRecord ? View->FindRow(*tableRecord, Row.RowId) : std::nullopt;
		if (rowRecord && View->GetRecord(*rowRecord, row) && !row.Name.IsEmpty())
		{
			key = std::move(row.Name);
		}
		// The row's id as its pin: the writer adds it only where the key does not derive it (a renamed row, or no key known).
		Out = assets::SArchiveRef::MakeRow(table->Guid, key, FindPath(Row.Table), Row.RowId);
		return true;
	}

private:
	[[nodiscard]] const assets::SAssetId* FindImport (assets::SAssetId64 Id) const noexcept
	{
		for (const assets::SAssetId& import : Imports)
		{
			if (import.Guid.IsValid() && assets::MakeAssetId64(import) == Id)
			{
				return &import;
			}
		}
		return nullptr;
	}

	// The mount path of the target's file (a sub-entry's owner), when the run's registry has it.
	[[nodiscard]] FString FindPath (assets::SAssetId64 Id) const
	{
		const std::optional<assets::SRecordId> record = View != nullptr ? View->Find(Id) : std::nullopt;
		assets::SAssetData file;
		if (!record || !View->GetRecord(View->GetOwner(*record), file)
			|| !assets::IsWellFormedMountPath(file.MountPath))
		{
			return FString();
		}
		return std::move(file.MountPath);
	}

	std::span<const assets::SAssetId> Imports;
	const assets::CRegistryView* View = nullptr;
};


/**
 * A cooked material's payload (M7 decision 12; Graphics/Render/MaterialData.h's layout): its present mask - the leaves the
 * asset decides, by their document key paths - then SMaterialData's stream as a document, read back through
 * reflect::ReadCookedTree (the one cooked -> tree reader). A zero-GUID import is the material itself: Self's GUID stands
 * in for it, so the document's references read back as data (no path hints: the cooked stream keeps none).
 */
void PrintMaterialPayload (
	const CCommandletContext& Context,
	const reflect::STypeInfo& TypeInfo,
	reflect::TypeId Type,
	std::span<const uint8> Payload,
	std::span<const assets::SAssetId> Imports,
	const assets::SAssetId& Self)
{
	if (Payload.size() < 8u)
	{
		Context.Print(FString::Format("    payload: {} bytes, shorter than a material's present mask", Payload.size()));
		return;
	}
	const uint64 mask = LoadU64(Payload, 0u);
	FString decided;
	std::vector<FString> names;
	for (uint32 leaf = 0u; leaf < graphics::MaterialLeafCount; ++leaf)
	{
		if ((mask & (uint64 { 1u } << leaf)) != 0u)
		{
			names.emplace_back(graphics::MaterialLeafPaths[leaf]);
			decided.AppendFormat("{}{}", decided.IsEmpty() ? "" : ", ", graphics::MaterialLeafPaths[leaf]);
		}
	}
	const uint64 unknown = mask & ~graphics::MaterialAllLeavesMask;
	Context.Print(FString::Format(
		"    present mask {:016x}: {}{}", mask, decided.IsEmpty() ? FString("no leaf decided") : decided,
		unknown != 0u ? FString::Format(" (and bits {:016x} no leaf has)", unknown) : FString()));
	std::vector<assets::SAssetId> imports(Imports.begin(), Imports.end());
	for (assets::SAssetId& import : imports)
	{
		if (!import.Guid.IsValid())
		{
			import.Guid = Self.Guid;
		}
	}
	reflect::CDataTree tree;
	FString document;
	SDiagnostic emitError;
	if (reflect::ReadCookedTree(Type, Payload.subspan(8u), imports, tree) == 0u)
	{
		Context.Print("    payload: the cooked tree reader refuses the stream after the mask");
	}
	else if (!reflect::EmitDocument(tree, Type, document, &emitError))
	{
		Context.Print(FString::Format("    payload: read, but it has no document form: {}", emitError.Message));
	}
	else
	{
		Context.Print("    payload as a document:");
		for (const FStringView line : document.View().Lines())
		{
			Context.Print(FString::Format("      {}", line));
		}
	}
	Context.PrintJson(CJsonObject()
		.AddString("kind", "payload")
		.AddString("type", TypeInfo.Name)
		.AddString("presentMask", FString::Format("{:016x}", mask))
		.AddStringArray("decided", names)
		.AddString("document", document));
}

// Prints a chunk and, for a Header chunk, its container; Type: the reflected type its record names (a data asset's payload
// is then shown as a document, read back through the reflected cooked reader, its references written through
// CDumpReferenceText over View: the run's registry, or null; a material's as its mask and document, PrintMaterialPayload,
// Self standing in for its zero-GUID imports).
void PrintChunk (
	const CCommandletContext& Context,
	uint32 Index,
	assets::EChunkCodec Codec,
	uint64 Offset,
	uint32 StoredSize,
	uint32 RawSize,
	const hash::SContentHash& RawHash,
	const SChunkBytes& Bytes,
	reflect::TypeId Type,
	const assets::CRegistryView* View,
	const assets::SAssetId& Self)
{
	Context.Print(FString::Format(
		"  chunk {}: {} at {}, {} stored, {} raw, hash {} {}", Index,
		Codec == assets::EChunkCodec::Zstd ? "zstd" : "stored", Offset, StoredSize, RawSize, RawHash.ToString(),
		!Bytes.Raw ? "(cannot be decoded)" : Bytes.bHashMatches ? "(matches)" : "(MISMATCH)"));
	Context.PrintJson(CJsonObject()
		.AddString("kind", "chunk")
		.AddUInt("index", Index)
		.AddString("codec", Codec == assets::EChunkCodec::Zstd ? "zstd" : "stored")
		.AddUInt("offset", Offset)
		.AddUInt("storedBytes", StoredSize)
		.AddUInt("rawBytes", RawSize)
		.AddString("rawHash", RawHash.ToString())
		.AddBool("decoded", Bytes.Raw.has_value())
		.AddBool("hashMatches", Bytes.bHashMatches));
	if (Index != 0u || !Bytes.Raw)
	{
		return;
	}
	FString containerError;
	const std::optional<SCookedHeaderView> header = ParseCookedHeader(*Bytes.Raw, containerError);
	if (!header)
	{
		Context.Print(
			containerError.IsEmpty()
				? FString("    no cooked container (no FRTC magic)")
				: FString::Format("    no cooked container this build reads: {}", containerError));
		return;
	}
	const assets::SCookedContainerView& container = header->Container;
	const reflect::STypeInfo* const typeInfo =
		Type != reflect::InvalidTypeId ? reflect::CTypeRegistry::Get().Get(Type) : nullptr;
	const bool bTypeMatches =
		typeInfo != nullptr && assets::cooked_registry::HashTypeName(typeInfo->Name) == container.TypeId;
	// The reader read container version 1, little endian (byte order 0), or refused it above.
	Context.Print(FString::Format(
		"    container {}, type version {}, byte order {}, type id {:016x}{}, schema {:016x}, layout {:016x}, {} import(s), "
		"{} bulk value(s), payload {} bytes at {}",
		assets::CookedLayoutContainerVersion, container.TypeVersion, 0u, container.TypeId,
		bTypeMatches ? FString::Format(" ({})", typeInfo->Name) : FString(), container.SchemaHash, container.LayoutHash,
		header->Imports.size(), header->Bulks.size(), container.Payload.size(), container.PayloadOffset));
	for (uint32 i = 0u; i < header->Imports.size(); ++i)
	{
		Context.Print(FString::Format(
			"    import {}: {{{}}}{}", i, header->Imports[i].Guid.ToString(),
			header->Imports[i].SubId != 0u ? FString::Format("#{:016x}", header->Imports[i].SubId) : FString()));
	}
	for (const assets::SCookedBulkEntry& bulk : header->Bulks)
	{
		Context.Print(FString::Format(
			"    bulk {}: kind {}, destination {}, flags {}, {} raw bytes", bulk.Index, bulk.Kind, bulk.Destination,
			bulk.Flags, bulk.RawSize));
	}
	// A texture's payload (M8): its header and mip table, by the texture's own reader.
	if (container.TypeId == assets::GetTextureTypeId())
	{
		PrintTexturePayload(Context, container);
		return;
	}
	if (container.TypeId == assets::GetMeshTypeId())
	{
		PrintMeshPayload(Context, container);
		return;
	}
	if (container.TypeId == assets::GetModelTypeId())
	{
		PrintModelPayload(Context, *Bytes.Raw, View, Self);
		return;
	}
	// A reflected struct's payload (a data asset; SchemaHash 0 marks a hand-written layout such as Raw's): read back into an
	// instance and written as its document.
	if (container.SchemaHash == 0u)
	{
		Context.Print(
			FString::Format("    payload: a hand-written layout (SchemaHash 0), {} bytes", container.Payload.size()));
		return;
	}
	if (!bTypeMatches || typeInfo->Kind != reflect::EKind::Struct || typeInfo->Desc == nullptr
		|| typeInfo->Desc->Construct == nullptr)
	{
		return;
	}
	if (Type == assets::GetReflectedTypeOf(assets::EAssetTypeIndex::Material))
	{
		PrintMaterialPayload(Context, *typeInfo, Type, container.Payload, header->Imports, Self);
		return;
	}
	std::vector<assets::SAssetId64> imports;
	for (const assets::SAssetId& import : header->Imports)
	{
		imports.push_back(import.Guid.IsValid() ? assets::MakeAssetId64(import) : assets::SAssetId64 {});
	}
	const std::align_val_t alignment { static_cast<size_t>(typeInfo->Alignment > 0u ? typeInfo->Alignment : 1u) };
	void* const object = ::operator new(typeInfo->Size > 0u ? typeInfo->Size : 1u, alignment);
	typeInfo->Desc->Construct(object);
	const std::span<const uint8> payload = container.Payload;
	const CDumpReferenceText references(header->Imports, View);
	reflect::SWalkOptions options;
	options.References = &references;
	reflect::SWalkReport report;
	reflect::CDataTree tree;
	FString document;
	SDiagnostic emitError;
	if (reflect::ReadCooked(Type, payload, object, imports) == 0u)
	{
		Context.Print("    payload: the reflected cooked reader refuses it");
	}
	else if (!reflect::WriteDefaultValueTree(Type, object, tree, options, &report))
	{
		const auto error = std::find_if(
			report.Diagnostics.begin(), report.Diagnostics.end(),
			[] (const SDiagnostic& Diagnostic) { return Diagnostic.Severity == ESeverity::Error; });
		Context.Print(
			error == report.Diagnostics.end()
				? FString("    payload: read, but it has no tree form")
				: FString::Format(
					"    payload: read, but it has no tree form: {}{}",
					error->FieldPath.IsEmpty() ? FString() : error->FieldPath + ": ", error->Message));
	}
	else if (!reflect::EmitDocument(tree, Type, document, &emitError))
	{
		Context.Print(FString::Format("    payload: read, but it has no document form: {}", emitError.Message));
	}
	else
	{
		Context.Print("    payload as a document:");
		for (const FStringView line : document.View().Lines())
		{
			Context.Print(FString::Format("      {}", line));
		}
		Context.PrintJson(CJsonObject()
			.AddString("kind", "payload")
			.AddString("type", typeInfo->Name)
			.AddString("document", document));
	}
	if (typeInfo->Desc->Destruct != nullptr)
	{
		typeInfo->Desc->Destruct(object);
	}
	::operator delete(object, alignment);
}

// dump asset <asset> [--target=<T>]: built through the run's build service, each chunk read back from the DDC.
int32 DumpAsset (CCommandletContext& Context, FStringView Asset)
{
	assets::ETarget target = assets::GetCurrentTarget();
	if (const std::optional<FString> option = Context.FindOption("target"))
	{
		const std::optional<assets::ETarget> found = assets::FindTarget(option->View());
		if (!found)
		{
			return Context.Fail(ExitUsage, FString::Format("dump asset: --target={} names no target", *option));
		}
		target = *found;
	}
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "dump", {}, run); result != ExitSuccess)
	{
		return result;
	}
	const assets::CRegistryView& view = run.View();
	assets::SCompiledQuery compiled;
	assets::SRecordId record;
	int32 exitCode = ExitSuccess;
	if (!ResolveAsset(
		Context, "dump asset", view, assets::SAssetQuery().ReferencedBy(Asset), Asset, compiled, record, exitCode))
	{
		return exitCode;
	}
	assets::SAssetData data;
	(void)view.GetRecord(record, data);
	const SReleaseDumpBuildService release { Context };
	FString error;
	assets::CBuildService* const service = Context.GetBuildService(*run.Registry, target, &error);
	if (service == nullptr)
	{
		return Context.Fail(ExitInternalError, FString::Format("dump asset: {}", error));
	}
	Context.Print(FString::Format(
		"{} ({:016x}, {} {}) for {}", ToDisplayText(data.MountPath), data.Id64.Value,
		assets::CAssetTypeRegistry::Get().Get(data.AssetType).Name, assets::GetTypeName(data.Type),
		assets::GetTargetDesc(target).Name));
	if (!service->HasBuild(data.Id64))
	{
		return Context.Fail(ExitProblems, FString::Format("dump asset: {} has no build", data.MountPath));
	}
	if (service->EnsureNow(data.Id64) != assets::EEnsureResult::Ready)
	{
		FString why;
		(void)service->GetFailure(data.Id64, why);
		return Context.Fail(ExitProblems, FString::Format("dump asset: {} did not build: {}", data.MountPath, why));
	}
	const std::optional<std::vector<assets::SDdcValueLocation>> locations = service->GetLocations(data.Id64);
	if (!locations)
	{
		return Context.Fail(
			ExitProblems,
			FString::Format("dump asset: {} built in memory only (VCS001 or a Transient builder)", data.MountPath));
	}
	bool bAllMatch = true;
	for (uint32 i = 0u; i < locations->size(); ++i)
	{
		const assets::SDdcValueLocation& location = (*locations)[i];
		std::vector<uint8> stored(location.StoredSize);
		platform::CBlockingFileReader reader;
		const bool bRead = reader.Open(service->GetDdc().GetRoot() / location.File.ToPath())
			&& reader.ReadExactAt(location.Offset, stored);
		const SChunkBytes bytes =
			bRead ? DecodeChunk(stored, location.Codec, location.RawSize, location.RawHash) : SChunkBytes {};
		bAllMatch = bAllMatch && bytes.bHashMatches;
		PrintChunk(
			Context, i, location.Codec, location.Offset, location.StoredSize, location.RawSize, location.RawHash, bytes,
			data.Type, &view, data.Id);
	}
	return bAllMatch ? ExitSuccess : ExitProblems;
}

// dump chunk <file>: a loose chunk file, read against the cooked registry of its Content/ directory when there is one.
int32 DumpChunk (CCommandletContext& Context, FStringView Argument)
{
	const std::filesystem::path file = std::filesystem::absolute(Argument.ToPath());
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(file);
	if (!bytes)
	{
		return Context.Fail(
			ExitUsage, FString::Format("dump chunk: {} cannot be read", ToDisplayText(FString::FromPath(file))));
	}
	const std::optional<uint64> id = FString::FromPath(file.stem()).View().TryParse<uint64>(16u);
	Context.Print(FString::Format(
		"{}: {} bytes{}", ToDisplayText(FString::FromPath(file)), bytes->size(),
		id ? FString::Format(", asset {:016x}", *id) : FString(", not named by an asset id")));
	// Content/Chunks/<aa>/<id>.chunk: the registry is three levels up.
	const std::filesystem::path registryFile =
		file.parent_path().parent_path().parent_path() / assets::CookedRegistryFileName.ToPath();
	assets::CCookedRegistry registry;
	std::optional<std::vector<uint8>> registryBytes = platform::ReadFileBytes(registryFile);
	assets::SCookedMountOptions options;
	options.bRemapTypes = false;
	SDiagnostic error;
	const bool bMounted = registryBytes
		&& registry.MountBytes(std::move(*registryBytes), options, FString::FromPath(registryFile), &error);
	const std::optional<uint32> record =
		bMounted && id ? registry.FindRecord(assets::SAssetId64 { *id }) : std::nullopt;
	if (!record)
	{
		Context.Print(
			bMounted
				? FString("  the cooked registry beside it has no such asset; the file read as one Header chunk:")
				: FString::Format(
					"  no cooked registry beside it{}; the file read as one Header chunk:",
					error.Message.IsEmpty() ? FString() : ": " + error.Message));
		const hash::SContentHash rawHash = hash::HashContent(*bytes);
		PrintChunk(
			Context, 0u, assets::EChunkCodec::None, 0u, static_cast<uint32>(bytes->size()),
			static_cast<uint32>(bytes->size()), rawHash, SChunkBytes { *bytes, true }, reflect::InvalidTypeId, nullptr,
			assets::SAssetId {});
		return ExitSuccess;
	}
	const assets::SCookedType* type = registry.GetType(*record);
	const reflect::TypeId runtimeType =
		type != nullptr ? reflect::CTypeRegistry::Get().Find(type->Name).Type : reflect::InvalidTypeId;
	Context.Print(
		FString::Format("  {} {}", registry.GetDebugNameOf(*record), type != nullptr ? type->Name : FStringView()));
	bool bAllMatch = true;
	const auto [first, count] = registry.GetChunkRange(*record);
	for (uint32 c = first; c < first + count; ++c)
	{
		const assets::SCookedChunk& chunk = registry.GetChunks()[c];
		const bool bInside = chunk.Offset + chunk.StoredSize <= bytes->size();
		const SChunkBytes decoded = bInside
			? DecodeChunk(
				std::span<const uint8>(bytes->data() + chunk.Offset, chunk.StoredSize), chunk.Codec, chunk.RawSize,
				chunk.RawHash)
			: SChunkBytes {};
		bAllMatch = bAllMatch && decoded.bHashMatches;
		PrintChunk(
			Context, chunk.Id.Index, chunk.Codec, chunk.Offset, chunk.StoredSize, chunk.RawSize, chunk.RawHash, decoded,
			runtimeType, nullptr, registry.GetAssetId(*record));
	}
	return bAllMatch ? ExitSuccess : ExitProblems;
}

/**
 * dump bundles <asset>: the bundles of a primary asset - each name its type declares, the direct members a package holds of
 * it and the ones it leaves out - and what a request for that bundle would load besides the asset itself: the members, and
 * for a member that is a primary asset its own members under the same name, breadth first (design §10.3).
 */
int32 DumpBundles (CCommandletContext& Context, FStringView Asset)
{
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "dump", {}, run); result != ExitSuccess)
	{
		return result;
	}
	assets::SCompiledQuery compiled;
	assets::SRecordId record;
	int32 exitCode = ExitSuccess;
	if (!ResolveAsset(
		Context, "dump bundles", run.View(), assets::SAssetQuery().ReferencedBy(Asset), Asset, compiled, record,
		exitCode))
	{
		return exitCode;
	}
	assets::SAssetData data;
	(void)run.View().GetRecord(record, data);
	const assets::CRegistryCatalog catalog(*run.Registry);
	assets::SPrimaryAssetId primary;
	if (!catalog.GetPrimaryId(data.Id64, primary))
	{
		return Context.Fail(
			ExitUsage, FString::Format("dump bundles: {} is no primary asset, so it has no bundles", data.MountPath));
	}
	FString primaryId;
	primary.AppendText(primaryId);
	const auto getName = [&catalog] (assets::SAssetId64 Id)
	{
		FString name;
		catalog.GetDebugName(Id, name);
		return name;
	};
	const std::span<const FString> bundles = assets::GetDeclaredBundles(data.Type);
	Context.Print(FString::Format(
		"{} ({}, {}): {} bundle(s)", ToDisplayText(data.MountPath), primaryId, assets::GetTypeName(data.Type),
		bundles.size()));
	for (const FString& bundle : bundles)
	{
		std::vector<FString> members;
		std::vector<FString> omitted;
		(void)catalog.ForEachBundleMember(
			data.Id64, bundle, [&] (assets::SAssetId64 Id) { members.push_back(getName(Id)); });
		catalog.ForEachOmittedBundleMember(
			data.Id64, bundle, [&] (assets::SAssetId64 Id) { omitted.push_back(getName(Id)); });
		std::vector<assets::SAssetId64> work { data.Id64 };
		std::set<uint64> seen { data.Id64.Value };
		std::vector<FString> expansion;
		size_t direct = 0u;   // the expansion begins with the asset's own members
		for (size_t i = 0u; i < work.size(); ++i)
		{
			(void)catalog.ForEachBundleMember(work[i], bundle, [&] (assets::SAssetId64 Id)
			{
				if (seen.insert(Id.Value).second)
				{
					expansion.push_back(getName(Id));
					work.push_back(Id);
				}
			});
			direct = i == 0u ? expansion.size() : direct;
		}
		Context.Print(
			FString::Format("  {}: {} member(s), {} asset(s) in all", bundle, members.size(), expansion.size()));
		for (size_t i = 0u; i < expansion.size(); ++i)
		{
			Context.Print(FString::Format(
				"    {}{}", ToDisplayText(expansion[i]), i < direct ? "" : "  (through a member's own bundle)"));
		}
		for (const FString& member : omitted)
		{
			Context.Print(FString::Format("    {}  (left out of the package)", ToDisplayText(member)));
		}
		Context.PrintJson(CJsonObject()
			.AddString("kind", "bundle")
			.AddString("asset", data.MountPath)
			.AddString("primaryId", primaryId)
			.AddString("bundle", bundle)
			.AddStringArray("members", members)
			.AddStringArray("omitted", omitted)
			.AddStringArray("expansion", expansion));
	}
	return ExitSuccess;
}

// A key as `dump types` prints it, and as JSON.
void AddTypeKey (
	FString& Line,
	std::vector<CJsonObject>& Json,
	FStringView Name,
	assets::ETagType Type,
	bool bMultiValue,
	bool bCooked)
{
	Line.AppendFormat(
		"{}{} {}{}{}", Line.IsEmpty() ? "" : ", ", Name, enum_::ToString(Type), bMultiValue ? "[]" : "",
		bCooked ? " cooked" : "");
	Json.push_back(CJsonObject()
		.AddString("name", Name)
		.AddString("type", enum_::ToString(Type))
		.AddBool("multiValue", bMultiValue)
		.AddBool("cooked", bCooked));
}

/**
 * dump types [--cooked[=<target>]]: the types a record can have, each with its tag keys (the cooked ones marked), its primary
 * alias and the bundles it declares. --cooked: what ships of them for that target instead - each type with a shipped record
 * or a cooked key, how many assets and sub-assets of it ship and the keys a runtime query can name; then the row types of
 * the shipped tables.
 */
int32 DumpTypes (CCommandletContext& Context)
{
	const bool bCooked = AsksForCooked(Context);
	const std::optional<assets::ETarget> target = FindCookedTarget(Context, "dump types");
	if (!target)
	{
		return ExitUsage;
	}
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "dump", {}, run); result != ExitSuccess)
	{
		return result;
	}
	if (!bCooked)
	{
		const assets::SCookedKeys cookedKeys = assets::MakeCookedKeys(run.Registry->GetRules().GetCookedTags());
		const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
		std::vector<reflect::TypeId> types;
		for (uint32 t = 0u; t < registry.GetCount(); ++t)
		{
			const reflect::TypeId type = static_cast<reflect::TypeId>(t);
			// A settings or a component type, or a struct inside another, is no record's.
			if (assets::IsBoundRecordType(type)
				&& (registry.Get(type)->Role == reflect::ETypeRole::TableRow
					|| type == reflect::core_types::Get().Unknown
					|| assets::GetDefaultAssetType(type) != assets::EAssetTypeIndex::Unknown))
			{
				types.push_back(type);
			}
		}
		std::sort(
			types.begin(), types.end(),
			[] (reflect::TypeId A, reflect::TypeId B) { return assets::GetTypeName(A) < assets::GetTypeName(B); });
		for (const reflect::TypeId type : types)
		{
			const std::vector<assets::SCookedKey>& cooked = cookedKeys.Types[type].Keys;
			FString line;
			std::vector<CJsonObject> keys;
			for (const reflect::STagKeyInfo& key : assets::GetTagKeys(type))
			{
				AddTypeKey(
					line, keys, key.Name, key.Type, HasAnyFlags(key.Flags, assets::ETagFlags::MultiValue),
					std::any_of(
						cooked.begin(), cooked.end(),
						[&key] (const assets::SCookedKey& Cooked) { return Cooked.Name == key.Name; }));
			}
			const bool bRow = registry.Get(type)->Role == reflect::ETypeRole::TableRow;
			const FStringView alias =
				bRow ? FStringView() : assets::GetPrimaryAlias(assets::GetDefaultAssetType(type), type);
			const std::span<const FString> bundles = assets::GetDeclaredBundles(type);
			FString bundleNames;
			for (const FString& bundle : bundles)
			{
				bundleNames += bundleNames.IsEmpty() ? "" : ", ";
				bundleNames += bundle;
			}
			Context.Print(FString::Format(
				"{}{}{}{}", assets::GetTypeName(type),
				bRow
					? FString(", a row type")
					: FString::Format(
						", {}", assets::CAssetTypeRegistry::Get().Get(assets::GetDefaultAssetType(type)).Name),
				alias.IsEmpty() ? FString() : FString::Format(", alias {}", alias),
				bundles.empty() ? FString() : FString::Format(", bundles {}", bundleNames)));
			Context.Print(FString::Format("  {}", line.IsEmpty() ? FString("no keys") : line));
			Context.PrintJson(CJsonObject()
				.AddString("kind", "type")
				.AddString("name", assets::GetTypeName(type))
				.AddBool("row", bRow)
				.AddString("alias", alias)
				.AddStringArray("bundles", std::vector<FString>(bundles.begin(), bundles.end()))
				.AddObjectArray("keys", keys));
		}
		Context.Print(FString::Format("{} type(s)", types.size()));
		return ExitSuccess;
	}

	SCookedQueries cooked;
	const int32 exitCode = MakeCookedQueries(Context, "dump types", *run.Registry, *target, cooked);
	if (cooked.Catalog == nullptr)
	{
		return exitCode;
	}
	const assets::SCatalogView& view = cooked.Data.View;
	const auto print = [&] (
		const assets::SCatalogTable& Table,
		FStringView Kind,
		FStringView Counted,
		size_t Assets,
		size_t Others,
		bool bKeys)
	{
		FString line;
		std::vector<CJsonObject> keys;
		for (const assets::SCatalogColumn& column : Table.Columns)
		{
			AddTypeKey(line, keys, column.Name, column.Type, column.bMultiValue, false);
		}
		const FStringView name =
			Table.Type != reflect::InvalidTypeId ? assets::GetTypeName(Table.Type) : FStringView("no row type");
		Context.Print(FString::Format("{}: {}", name, Counted));
		Context.Print(FString::Format(
			"  {}", bKeys ? line : FString("row keys not cooked: no runtime query reads them (meta::CookRowTags)")));
		Context.PrintJson(CJsonObject()
			.AddString("kind", Kind)
			.AddString("name", name)
			.AddUInt(Kind == "rowType" ? "tables" : "assets", Assets)
			.AddUInt(Kind == "rowType" ? "rows" : "subAssets", Others)
			.AddObjectArray("keys", keys));
	};
	Context.Print(FString::Format("What ships for {}:", assets::GetTargetDesc(*target).Name));
	for (const assets::SCatalogTable& table : view.Types)
	{
		const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(table.Type);
		if (info != nullptr && info->Role == reflect::ETypeRole::TableRow)
		{
			continue;   // its rows are its tables'
		}
		size_t subAssets = 0u;
		for (const uint64 word : table.SubAssets)
		{
			subAssets += static_cast<size_t>(std::popcount(word));
		}
		print(
			table, "type", FString::Format("{} asset(s), {} sub-asset(s)", table.Ids.size() - subAssets, subAssets),
			table.Ids.size() - subAssets, subAssets, true);
	}
	std::map<FString, std::vector<const assets::SCatalogTable*>> rowTypes;   // by name
	for (const assets::SCatalogTable& table : view.Rows)
	{
		rowTypes[table.Type != reflect::InvalidTypeId ? FString(assets::GetTypeName(table.Type)) : FString()].push_back(
			&table);
	}
	for (const auto& [name, tables] : rowTypes)
	{
		size_t rows = 0u;
		for (const assets::SCatalogTable* table : tables)
		{
			rows += table->Ids.size();
		}
		print(
			*tables.front(), "rowType", FString::Format("{} row(s) of {} table(s)", rows, tables.size()), tables.size(),
			rows, tables.front()->bRowColumns);
	}
	return exitCode;
}

// dump cooked-registry <file>: CCookedRegistry::DumpText, and whether this executable would mount it.
int32 DumpCookedRegistry (CCommandletContext& Context, FStringView Argument)
{
	const std::filesystem::path file = std::filesystem::absolute(Argument.ToPath());
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(file);
	if (!bytes)
	{
		return Context.Fail(
			ExitUsage,
			FString::Format("dump cooked-registry: {} cannot be read", ToDisplayText(FString::FromPath(file))));
	}
	assets::CCookedRegistry registry;
	assets::SCookedMountOptions options;
	options.bRemapTypes = false;
	SDiagnostic error;
	if (!registry.MountMemory(*bytes, options, FString::FromPath(file), &error))
	{
		return Context.Fail(
			ExitProblems,
			FString::Format("dump cooked-registry: {} {}", FormatDiagnosticCode(error.Code), error.Message));
	}
	assets::CCookedRegistry remapped;
	const assets::SCookedMountOptions remap;
	SDiagnostic remapError;
	const bool bRemaps = remapped.MountMemory(*bytes, remap, FString::FromPath(file), &remapError);
	if (Context.bJson)
	{
		Context.PrintJson(CJsonObject()
			.AddString("kind", "cooked-registry")
			.AddString("target", registry.GetTargetName())
			.AddString("cookId", registry.GetCookId().ToString())
			.AddUInt("records", registry.GetRecordCount())
			.AddUInt("types", registry.GetTypes().size())
			.AddUInt("chunks", registry.GetChunks().size())
			.AddUInt("bytes", registry.GetFileSize())
			.AddBool("mountsHere", bRemaps)
			.AddString("refusal", bRemaps ? FString() : remapError.Message));
		for (uint32 r = 0u; r < registry.GetRecordCount(); ++r)
		{
			const assets::SCookedType* assetType = registry.GetAssetType(r);
			const assets::SCookedType* type = registry.GetType(r);
			Context.PrintJson(CJsonObject()
				.AddString("kind", "record")
				.AddString("id", FString::Format("{:016x}", registry.GetIds()[r]))
				.AddString("guid", registry.GetAssetId(r).Guid.ToString())
				.AddString("assetType", assetType != nullptr ? assetType->Name : FStringView())
				.AddString("type", type != nullptr ? type->Name : FStringView())
				.AddString("name", registry.GetDebugNameOf(r))
				.AddUInt("chunks", registry.GetChunkRange(r).second));
		}
		return ExitSuccess;
	}
	FString text;
	registry.DumpText(text);
	text.AppendFormat(
		"this executable {}\n",
		bRemaps ? FString("mounts it (every type remaps)") : FString::Format("refuses it: {}", remapError.Message));
	Context.PrintText(text);
	return ExitSuccess;
}
}


/**
 * dump registry [--text|--json] [--mount=<name>[,<name>...]]: the registry's deterministic dump (§5.3; the golden
 * files), of every mount or of the ones named ("Project", "/Plugin.X"). --json prints CRegistryView::DumpJson's lines.
 * Equal content dumps identically, fresh or warm, on any machine.
 * dump asset <asset> [--target=<T>], dump chunk <file>, dump cooked-registry <file> (M6 decision 48; piece I6): an asset's
 * built chunks with its §11.3 container (read through ReadCookedContainer, the container's one reader: M8 decision 23) and
 * a data asset's payload as a document (the reflected cooked reader; references by GUID with the registry's path hint and
 * row key, a chunk file's by its import table's GUID and row id) - a material's as its present mask, by the leaves' key
 * paths, and its stream as a document through ReadCookedTree (M7, piece I7); a texture's header (format, size, colour space,
 * mips, mean colour, tight and footprint bytes) and mip table, each mip with its chunks, offset and bands, through
 * ReadCookedTexturePayload (M8, piece I8); from M9a (piece I9), a mesh's counts, layouts, bounds, section table and streams
 * through ReadCookedMeshPayload (each chunk's raw size and BLAKE3-160 on its chunk line), and a model's imports in order
 * (mesh, then materials in Assimp order, each named by the registry) through ReadCookedModel - a
 * loose cook's chunk file checked against the cooked registry beside it, and a cooked registry's deterministic dump
 * (CCookedRegistry::DumpText: the records, and what runtime queries, bundles and primary names read) with whether this
 * executable would mount it.
 * dump bundles <asset> (DumpBundles) and dump types [--cooked[=<target>]] (DumpTypes): a primary asset's bundles, and the
 * record types with their keys or what ships of them.
 * Exit 1 when a chunk does not match its hash, the file is no cooked registry, or a shipped record is not settled.
 */
int32 RunDump (CCommandletContext& Context)
{
	const FStringView kind = Context.Arguments.empty() ? FStringView() : Context.Arguments[0].View();
	if (Context.Arguments.size() == 2u && kind.Equals<ESearchCase::IgnoreCaseAscii>("asset"))
	{
		return DumpAsset(Context, Context.Arguments[1].View());
	}
	if (Context.Arguments.size() == 2u && kind.Equals<ESearchCase::IgnoreCaseAscii>("chunk"))
	{
		return DumpChunk(Context, Context.Arguments[1].View());
	}
	if (Context.Arguments.size() == 2u && kind.Equals<ESearchCase::IgnoreCaseAscii>("cooked-registry"))
	{
		return DumpCookedRegistry(Context, Context.Arguments[1].View());
	}
	if (Context.Arguments.size() == 2u && kind.Equals<ESearchCase::IgnoreCaseAscii>("bundles"))
	{
		return DumpBundles(Context, Context.Arguments[1].View());
	}
	if (Context.Arguments.size() == 1u && kind.Equals<ESearchCase::IgnoreCaseAscii>("types"))
	{
		return DumpTypes(Context);
	}
	if (Context.Arguments.size() != 1u || !kind.Equals<ESearchCase::IgnoreCaseAscii>("registry"))
	{
		return Context.Fail(
			ExitUsage,
			"dump: takes registry [--text|--json] [--mount=<name>,...], asset <asset> [--target=<T>], chunk <file>, "
			"cooked-registry <file>, bundles <asset> or types [--cooked[=<target>]]");
	}
	if (Context.HasOption("text") && Context.bJson)
	{
		return Context.Fail(ExitUsage, "dump registry: --text or --json, not both");
	}
	const std::optional<FString> mountOption = Context.FindOption("mount");
	if (Context.HasOption("mount") && !mountOption)
	{
		return Context.Fail(ExitUsage, "dump registry: --mount=<name>[,<name>...] names the mounts");
	}
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "dump", {}, run); result != ExitSuccess)
	{
		return result;
	}
	std::vector<assets::MountId> mounts;
	if (mountOption)
	{
		for (const FStringView name : mountOption->View().Split(','))
		{
			FStringView trimmed = name.TrimStartAndEnd();
			if (trimmed.StartsWith('/'))
			{
				trimmed = trimmed.RightChop(1u);
			}
			const assets::SMount* mount = trimmed.IsEmpty() ? nullptr : run.Mounts->Find(trimmed);
			if (mount == nullptr)
			{
				return Context.Fail(
					ExitUsage,
					FString::Format(
						"dump registry: no mount '{}' (the mounts: {})", name.TrimStartAndEnd(),
						DescribeMounts(*run.Mounts)));
			}
			if (std::find(mounts.begin(), mounts.end(), mount->Id) == mounts.end())
			{
				mounts.push_back(mount->Id);
			}
		}
	}
	const assets::CRegistryView& view = run.View();
	if (Context.bJson)
	{
		view.DumpJson([&] (FStringView Line) { Context.PrintJsonLine(Line); }, assets::EDumpFlags::None, mounts);
	}
	else
	{
		FString text;
		view.DumpText(text, assets::EDumpFlags::None, mounts);
		Context.PrintText(text);
	}
	return ExitSuccess;
}
}
