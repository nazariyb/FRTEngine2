#include "Engine/AssetStage.h"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "EnginePaths.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSnapshot.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Io/LooseChunkSource.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Meta/Safety.h"
#include "Assets/OwnerLock.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/PendingLabels.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolBridge.h"
#include "Assets/Types/DataAssetType.h"
#include "Assets/Types/DataTableType.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "Assets/Types/TextureType.h"
#include "Assets/Vcs/VcsProviderSet.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Config/Config.h"
#include "Engine/Automation.h"
#include "Engine/GameModule.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Platform/FileLock.h"
#include "Platform/IoBackend.h"
#include "Platform/Platform.h"
#include "Platform/Thread.h"
#include "Platform/Timestamp.h"
#include "Reflect/TypeRegistry.h"


namespace frt
{
using assets::CStreamableManager;


struct CAssetStage::SImpl
{
	SAssetStageDesc Desc;
	bool bStartUpRan = false;   // StartUp was called (whatever its result): ShutDown has something to undo
	bool bRunning = false;      // StartUp succeeded and ShutDown has not run
	bool bShutDown = false;
	bool bExitUnloaded = false;   // UnloadGameModuleForExit ran
	bool bExitLinePrinted = false;
	FString StartUpError;
	FString MigrationNotice;
	bool bMigrationNoticeOfNewerEngine = false;
	FString TitleSuffix;
	double FinalizeBudgetMs = 2.0;

	// ---- Dev ----
	std::unique_ptr<platform::CExclusiveFileLock> AssetOwnerLock;
	std::unique_ptr<platform::CExclusiveFileLock> EngineOwnerLock;
	bool bEngineOwnerMode = false;   // assets::IsEngineOwnerMode of the project's registry
	// The registry's lifecycle and the writer's VCS providers, which it points into: both outlive it.
	std::unique_ptr<assets::SLifecycleDesc> Lifecycle;
	std::unique_ptr<assets::CVcsProviderSet> VcsProviders;
	std::unique_ptr<assets::CAssetRegistry> Registry;
	bool bPrivateRegistry = false;   // the read-only /Engine registry of decision 52 (no project registry runs)
	std::unique_ptr<assets::CRegistryCatalog> RegistryCatalog;
	assets::CDdcChunkSource* DdcSource = nullptr;
	std::unique_ptr<assets::CBuildService> BuildService;
	// M9c: what the process's external tools were configured with, the project service's pending-label resolver
	// (decision 30), and the tools' generation the availability watch saw last (decision 38; each tool's availability as
	// last seen is the resolver's, CPendingLabels::ObserveTools).
	assets::SToolSettings ToolSettings;
	std::unique_ptr<assets::CPendingLabels> PendingLabels;
	uint64 ToolGeneration = 0u;
#if FRT_WITH_DEV_TOOLS
	// StartAssetCommands made them, all or none. The runner works with both tables, so it goes first.
	std::unique_ptr<assets::VcsStatusTable_T> StatusTable;
	std::unique_ptr<assets::CodeUses_T> CodeUses;
	std::unique_ptr<assets::AssetCommands_T> Commands;
#endif

	// ---- Cooked ----
	std::unique_ptr<assets::CCookedRegistry> Cooked;

	// ---- Both ----
	std::unique_ptr<assets::IChunkSource> ChunkSource;
	std::unique_ptr<platform::IIoBackend> OwnBackend;
	platform::IIoBackend* Backend = nullptr;
	std::unique_ptr<assets::CIoDispatcher> Dispatcher;
	bool bSlotTableStarted = false;
	std::unique_ptr<assets::CLoadSet> GlobalSet;
	std::unique_ptr<assets::CLoadSet> ModuleSet;
	std::unique_ptr<CStreamableManager> Manager;
	std::unique_ptr<assets::CAssetManager> Assets;
	// M8 decision 31: the GpuTextures pool's exit line, printed once (dev).
	bool bTexturesLinePrinted = false;
	// M9a decision 44: the geometry exit line, printed once (every configuration).
	bool bGeometryLinePrinted = false;
	// [Ddc] Verify (the build service's share of DDC hits it rebuilds): above 0, the exit's "ddc verify" line (decision 31).
	float DdcVerifyPercent = 0.0f;
	uint64 StartBuilds = 0u;
	uint64 StartReads = 0u;
	// The leak report's lines already logged (the exit barrier's, in dev): ShutDown's report repeats none of them.
	std::unordered_set<FString> ReportedLeaks;
	// M9a decision 44: an armed module-reload line (ArmModuleReloadLine), printed by the Pump that finds its frames rendered.
	std::optional<SAssetStageFigures> PendingReload;
	TUniqueFunction<uint64()> PendingReloadUpdates;
	uint64 PendingReloadBase = 0u;

	// The idle line (NoteWorldBuilt): the distinct ids published since StartUp, with their kinds, kept until it is logged;
	// the full Pumps since it was armed (the first is never the line's: M8's textures are claimed by the renderer's first
	// frame after BuildWorld, which comes after that Pump).
	bool bIdleLineArmed = false;
	bool bIdleLineLogged = false;
	uint32 PumpsSinceArmed = 0u;
	std::unordered_map<uint64, assets::EAssetTypeIndex> Published;


	// Decision 25's transient builds (UpdateTransientBuilds), by the document's main id.
	struct STransientDocument
	{
		uint64 Revision = 0u;          // the document's revision last looked at
		bool bBuilt = false;           // a transient build of it was asked for
		hash::SContentHash FileHash;   // the registry's hash of its file at the last build
	};


	std::unordered_map<uint64, STransientDocument> TransientDocuments;
	uint64 TransientRevision = 0u;   // the stage's own revisions, one per RunTransient: always newer
	uint64 TransientRegistryRevision = ~0ull;

	// Waits for what follows a complete scan and a module's load: the records' computed tags, which this thread gives them,
	// and the records of types that changed. A query over the catalog and a primary asset's bundles read them.
	void SettleRecords (assets::CAssetRegistry& ProjectRegistry) const;

	// Every Published change of the manager's last publication, once each, with its kind (the catalog's).
	void NotePublished ()
	{
		for (const assets::SStreamableChange& change : Manager->GetChanges())
		{
			if (change.Change != assets::EAssetChange::Published || Published.contains(change.Id.Value))
			{
				continue;
			}
			const std::optional<assets::SCatalogEntry> entry = GetCatalog()->Find(change.Id);
			Published.emplace(change.Id.Value, entry.has_value() ? entry->AssetType : assets::EAssetTypeIndex::Invalid);
		}
	}

	[[nodiscard]] assets::ICatalog* GetCatalog () const noexcept
	{
		if (Cooked)
		{
			return Cooked.get();
		}
		return RegistryCatalog.get();
	}
};


namespace
{
// IsIdle's dev half (§8.10, decision 52): the registry's initial scan is done - a quiesced registry counts as done, its
// scan state never moves again (S1 hand-off) - nothing it was told is uncommitted, and the watcher has told everything.
bool IsPipelineIdle (void* User)
{
	const CAssetStage::SImpl& stage = *static_cast<const CAssetStage::SImpl*>(User);
	if (stage.Registry != nullptr && !stage.Registry->IsQuiesced())
	{
		if (!stage.Registry->IsInitialScanComplete() || !stage.Registry->IsIdle())
		{
			return false;
		}
		if (stage.Desc.Watcher != nullptr && !stage.Desc.Watcher->IsIdle())
		{
			return false;
		}
	}
	return true;
}


// The [Assets] keys of decision 38 (and M8 decision 35's GPU keys), read once at StartUp.
struct SAssetKeys
{
	uint64 CpuDataBudgetBytes = 512ull * 1024u * 1024u;
	double FinalizeBudgetMs = 2.0;
	uint32 SoftCacheMinFrames = 120u;
	assets::ESyncLoadPolicy SyncLoadPolicy = assets::ESyncLoadPolicy::Count;
	bool bDisableGpuDecompression = true;   // GpuDecompression=Off until M12 (M8 orchestrator's decision 7)
	assets::SGpuResidencyDesc Gpu;
};


SAssetKeys ReadAssetKeys (const config::CConfig& Config)
{
	SAssetKeys keys;
	keys.CpuDataBudgetBytes = static_cast<uint64>(Config.Get("Assets", "CpuDataBudgetMB", 512u)) * 1024u * 1024u;
	keys.FinalizeBudgetMs = static_cast<double>(std::max(Config.Get("Assets", "FinalizeBudgetMs", 2.0f), 0.0f));
	keys.SoftCacheMinFrames = Config.Get("Assets", "SoftCacheMinFrames", 120u);
	// M8 decision 35: the GPU pools' keys, with the code defaults SGpuResidencyDesc holds (Core/Config/Engine.ini has no
	// [Assets] section); the renderer hands them to the GpuTextures pool at its attach.
	const assets::SGpuResidencyDesc defaults;
	keys.Gpu.UploadBudgetMB = Config.Get("Assets", "UploadBudgetMB", defaults.UploadBudgetMB);
	keys.Gpu.DeterministicGpuBudgetMB =
		Config.Get("Assets", "DeterministicGpuBudgetMB", defaults.DeterministicGpuBudgetMB);
	keys.Gpu.GpuTextureShare =
		std::clamp(Config.Get("Assets", "GpuTextureShare", defaults.GpuTextureShare), 0.0f, 1.0f);
	keys.Gpu.IoStagingMB = Config.Get("Assets", "IoStagingMB", defaults.IoStagingMB);
	// M9b decision 16: the GpuGeometry pool's BLAS builds per Update (0: unlimited), which reaches the pool at its attach.
	keys.Gpu.BlasBuildsPerFrame = Config.Get("Assets", "BlasBuildsPerFrame", defaults.BlasBuildsPerFrame);
	const FString policy = Config.Get("Assets", "SyncLoadPolicy", FStringView("Count"));
	if (policy.View().Equals<ESearchCase::IgnoreCaseAscii>("Fail"))
	{
		keys.SyncLoadPolicy = assets::ESyncLoadPolicy::Fail;
	}
	else if (!policy.View().Equals<ESearchCase::IgnoreCaseAscii>("Count"))
	{
		log::Warning(log::Assets, "[Assets] SyncLoadPolicy={} is neither Count nor Fail: Count", policy);
	}
	// Off by default until M12 (M8 orchestrator's decision 7): nothing FRT reads is GDeflate before paks, and with GPU
	// decompression allowed DirectStorage sets it up when a device's first GPU queue is made, about 50 ms of Demo's first
	// texture batch on an RTX 4080, which the frame then waits out. M12's GDeflate GPU bulk makes Auto the default again.
	const FString gpu = Config.Get("Assets", "GpuDecompression", FStringView("Off"));
	if (gpu.View().Equals<ESearchCase::IgnoreCaseAscii>("Auto"))
	{
		keys.bDisableGpuDecompression = false;
	}
	else if (!gpu.View().Equals<ESearchCase::IgnoreCaseAscii>("Off"))
	{
		log::Warning(log::Assets, "[Assets] GpuDecompression={} is neither Auto nor Off: Off", gpu);
	}
	return keys;
}

#if FRT_WITH_DEV_TOOLS
/**
 * The process's external tools as a dev host configures them (M9c decisions 14, 15 and 17): [Tools] BlenderExe= (used as
 * given: Local/UserSettings.ini, or -Tools:BlenderExe=), ToolIdleExitSec and ToolTimeoutSec, the DDC root for the tools'
 * process and export directories and their identity cache, and one Blender process: the editor and every game dev host run
 * one, whatever [Tools] BlenderProcesses says (AssetTool alone reads it).
 */
assets::SToolSettings ReadToolSettings (const config::CConfig& Config, const assets::CDerivedDataCache* Ddc)
{
	assets::SToolSettings tools;
	tools.BlenderExe = Config.Get("Tools", "BlenderExe", FStringView());
	tools.BlenderProcesses = 1u;
	tools.IdleExitSec = Config.Get("Tools", "ToolIdleExitSec", tools.IdleExitSec);
	tools.TimeoutSec = Config.Get("Tools", "ToolTimeoutSec", tools.TimeoutSec);
	assets::ValidateToolTimeSettings(tools);
	if (Ddc != nullptr)
	{
		tools.DdcRoot = Ddc->GetRoot();
	}
	return tools;
}

/**
 * Decision 40's line, once per tool, when a commit first brings a record of an importer that runs it (the record's stamp
 * located the tool, so its status answers without a locate): the executable and the identity's version, or why it is
 * unavailable (IMP010's text).
 */
void LogToolLine (FStringView Tool)
{
	const assets::SToolStatus status = assets::CExternalTools::Get().GetStatus(Tool);
	if (status.bAvailable)
	{
		log::Info(
			log::Assets, "tools: {} {} {}", Tool, status.Exe,
			status.Identity.has_value()
				? status.Identity->Version
				: FString("(its version is learnt at its first export)"));
	}
	else
	{
		log::Info(
			log::Assets, "tools: {} unavailable ({}): {}", Tool, FormatDiagnosticCode(assets::Imp010),
			assets::DescribeToolUnavailable(status));
	}
}

/**
 * Decision 38's availability watch, in the asset tick: one integer compare (CExternalTools::GetGeneration) while nothing
 * changed. When the generation moved, the pending-label resolver asks each tool its commits met for its status (located
 * already: never a locate); every tool whose availability, or reason for being unavailable (the cross-piece review's
 * unavailable-2: IMP010's text), differs from the one the resolver last saw - here, or at a record's commit, so the baseline
 * is what the records were compared with, never the status when the tool's line was logged - has the records of every
 * importer that runs it analyzed again, now with the tool's new answer: a .blend becomes ImporterUnavailable, is analyzed
 * again with its tool, or gets the new reason's IMP010. A record that commits later with the other availability's status
 * is analyzed again by the resolver itself. A tool no record named yet is left alone: its records, when they come, are
 * analyzed with its answer then. A Reconfigure and a tool that could not start (decision 18) are what move it while a host
 * runs.
 */
void WatchToolAvailability (CAssetStage::SImpl& Stage)
{
	if (Stage.PendingLabels == nullptr || Stage.Registry == nullptr)
	{
		return;
	}
	const uint64 generation = assets::CExternalTools::Get().GetGeneration();   // before the statuses: a later move is seen next time
	if (generation != Stage.ToolGeneration)
	{
		Stage.ToolGeneration = generation;
		Stage.PendingLabels->ObserveTools();
	}
	Stage.PendingLabels->DrainToolsChanged([&Stage] (FStringView Tool, bool bAvailable)
	{
		for (const FString& importer : Stage.PendingLabels->GetImportersOf(Tool))
		{
			const uint32 files = Stage.Registry->RequestAnalyzeImporter(importer.View());
			log::Info(
				log::Assets, "tools: {} is {} now: {} file(s) of {} analyzed again", Tool,
				bAvailable ? "available" : "unavailable", files, importer);
		}
	});
}

// M8 decision 31's exit line of the installed GpuTextures pool (ITexturePool::GetStats, so the stage needs no pool header),
// once per stage; nothing without a pool (headless hosts, a renderer already detached).
void LogTexturesLine (CAssetStage::SImpl& Stage)
{
	const assets::ITexturePool* const pool = assets::GetInstalledTexturePool();
	if (pool == nullptr || Stage.bTexturesLinePrinted)
	{
		return;
	}
	Stage.bTexturesLinePrinted = true;
	const assets::STexturePoolStats stats = pool->GetStats();
	constexpr double MiB = 1024.0 * 1024.0;
	log::Info(
		log::Assets,
		"textures: claimed {} (distinct), published {} (distinct), replaced {}, failed {}, issue-order breaks {}, claim-order "
		"breaks {}, uploaded {:.1f} MiB, peak staging {:.1f} MiB",
		stats.Claimed, stats.Published, stats.Replaced, stats.Failed, stats.IssueOrderBreaks, stats.ClaimOrderBreaks,
		static_cast<double>(stats.UploadedBytes) / MiB, static_cast<double>(stats.PeakStagingBytes) / MiB);
}
#endif

// M9a decision 44's exit line, once per stage, in every configuration (so a packaged run proves `imports 0`): the installed
// GpuGeometry pool's figures (IGeometryPool::GetStats, so the stage needs no pool header), zeros where none is installed
// (headless hosts), and the process's Assimp imports (decision 18). Printed where the textures line is, while the renderer
// still has its pool installed. M9b decision 34 adds the LRU's releases, the kept MiB and the deferred BLAS builds.
void LogGeometryLine (CAssetStage::SImpl& Stage)
{
	if (Stage.bGeometryLinePrinted)
	{
		return;
	}
	Stage.bGeometryLinePrinted = true;
	const assets::IGeometryPool* const pool = assets::GetInstalledGeometryPool();
	const assets::SGeometryPoolStats stats = pool != nullptr ? pool->GetStats() : assets::SGeometryPoolStats {};
	constexpr double MiB = 1024.0 * 1024.0;
	log::Info(
		log::Assets,
		"geometry: used {} (cooked {}, transient {}), published {}, replaced {}, released {} (lru {}), kept {:.1f} MiB, uploaded "
		"{:.1f} MiB, wait {:.1f} ms total, {:.1f} ms max, blas built {} (cooked {}, deferred {}), compacted {}, blas {:.1f} MiB, imports {}, heaps "
		"{} ({:.1f} MiB placed)",
		stats.Used, stats.UsedCooked, stats.UsedTransient, stats.Published, stats.Replaced, stats.Released,
		stats.LruReleases, static_cast<double>(stats.KeptBytes) / MiB, static_cast<double>(stats.UploadedBytes) / MiB,
		stats.WaitMsTotal, stats.WaitMsMax, stats.BlasBuilt, stats.BlasBuiltCooked, stats.BlasDeferred, stats.Compacted,
		static_cast<double>(stats.BlasBytes) / MiB, assets::GetModelImportsCount(), stats.Heaps,
		static_cast<double>(stats.PlacedBytes) / MiB);
}

// The synchronous loads of the whole run, once per stage while its manager is still there, in every configuration (so a packaged
// run is checked by it too): those made outside a loading phase (each an error, LOAD002, under [Assets] SyncLoadPolicy=Fail),
// then the loading phases that held a request, their times added up, each from its begin to the end of its wait, with their names
// in the order they first ended. The requests of a phase inside another are the outer one's too, so its time is in the sum
// twice, as that of a module reload's BuildWorld is: the milliseconds compare two runs of a kind, they are not the time a run
// spent loading. FRT.bat verify reads the line after every run: the idle line's `sync loads` stops at the first idle frame,
// this one counts what Tick, a module reload and the exit did too.
void LogSyncLoadsLine (const CStreamableManager& Manager, const CStreamableManager::CEngineAccess& Engine)
{
	const assets::SLoadingPhaseTotals phases = Engine.GetLoadingPhaseTotals();
	FString names;
	for (const FString& name : phases.Names)
	{
		names.AppendFormat("{}{}", names.IsEmpty() ? "" : ", ", name);
	}
	log::Info(
		log::Assets, "sync loads: gameplay {}, phases {} in {:.1f} ms ({})", Manager.GetStats().SyncLoadsInGameplay,
		phases.Count, phases.Seconds * 1000.0, names);
}

// M9a decision 23's honest CPU total for the exit line: every slot's CPU charge, whatever its pool, which from M9b is the
// CpuData pool's one sum, its budget's input too (decision 9).
double ChargedMiB (CStreamableManager& Manager)
{
	return static_cast<double>(assets::GetCpuDataPool(Manager).GetResidentBytes()) / (1024.0 * 1024.0);
}

// The leak report's lines ("[assets] leaked ..."), each logged once as a warning of its own; a line Reported holds already
// (the same slot leaked by as many refs at the exit barrier) is not logged again.
void LogLeakReport (FStringView Report, std::unordered_set<FString>& Reported)
{
	constexpr FStringView prefix = "[assets] ";
	FStringView rest = Report;
	while (!rest.IsEmpty())
	{
		const uint32 end = rest.Find("\n");
		FStringView line = end == FStringView::NotFound ? rest : rest.Left(end);
		rest = end == FStringView::NotFound ? FStringView() : rest.Mid(end + 1u);
		if (line.StartsWith(prefix))
		{
			line = line.Mid(prefix.Len());
		}
		if (!line.IsEmpty() && Reported.insert(FString(line)).second)
		{
			log::Warning(log::Assets, "{}", line);
		}
	}
}

// A slot whose payload is the game's data: its type or its row type is not one of Core's.
bool IsGameSlot (const assets::CSlotTable& Table, assets::HAsset Slot)
{
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	for (const reflect::TypeId type : { Table.GetType(Slot), Table.GetRowType(Slot) })
	{
		if (type == reflect::InvalidTypeId)
		{
			continue;
		}
		const reflect::STypeInfo* info = registry.Get(type);
		if (info != nullptr && !info->bCore)
		{
			return true;
		}
	}
	return false;
}

#if FRT_WITH_DEV_TOOLS
/**
 * The project's registry, as CEngine started it before M6 (design §5.4, §5.9, §4.7): only a host that asked to write takes
 * the project's writer lock, and only outside read-only runs; a second writer does not start unless the project lets it
 * be a read-only guest; engine-owner mode takes the engine's lock best-effort; the MIG001 gate opens a project behind
 * the engine read-only; the writer's VCS providers are detected (once, for a roll-forward that is due, or on a worker).
 */
bool StartProjectRegistry (CAssetStage::SImpl& Stage)
{
	config::CConfig& config = *Stage.Desc.Config;
	const assets::CMountTable& mounts = *Stage.Desc.Mounts;
	assets::SAssetRegistryDesc registry;
	registry.Mounts = Stage.Desc.Mounts;
	registry.Pool = Stage.Desc.Pool;
	registry.Watcher = Stage.Desc.Watcher;
	// Parsed documents cached in the DDC's Intermediate bucket (Assets/Pipeline/TreeCache.h, §5.5): a re-gather after a type
	// change parses nothing. Null: the registry parses every time.
	registry.Ddc = Stage.Desc.Ddc;
	registry.Owner = assets::EAssetRegistryOwner::Project;
	registry.bLoadSnapshots = Stage.Desc.bLoadSnapshots;
	const assets::SMount* project = mounts.Find(assets::ProjectMountId);
	const assets::SMount* engine = mounts.Find(assets::EngineMountId);
	assets::SAssetOwnershipRequest request;
	request.Root = Stage.Desc.ProjectDir;
	request.RulesFile = project != nullptr ? project->RulesFile : std::filesystem::path();
	request.bReadOnly = !Stage.Desc.bAssetWriter || config.Get("Assets", "ReadOnly", false);
	Stage.Lifecycle = std::make_unique<assets::SLifecycleDesc>();
	Stage.Lifecycle->Settings = assets::SAssetEditorSettings::FromConfig(config);
	Stage.Lifecycle->ProjectSalt = Stage.Desc.ProjectSalt;
	Stage.Lifecycle->bLive = true;
	Stage.Lifecycle->bRepairs = !request.bReadOnly;   // what this host asks for; the claim below settles it
	if (request.bReadOnly)
	{
		Stage.Lifecycle->WhyReadOnly = CAutomation::IsScriptedRun(config) ? "a scripted run changes nothing"
			: Stage.Desc.bAssetWriter ? "this editor was started to read only"
			: "this program only reads";
	}
	registry.Lifecycle = Stage.Lifecycle.get();
	Stage.bEngineOwnerMode = engine != nullptr
		&& assets::IsEngineOwnerMode(engine->OwnerRoot, request.Root, config.Get("Assets", "EngineWritable", false));
	if (!Stage.bEngineOwnerMode)
	{
		Stage.Lifecycle->WhyEngineReadOnly = "it belongs to the engine, not to this project";
	}
	if (assets::ClaimsEngineOwnership(Stage.bEngineOwnerMode, registry.Lifecycle))
	{
		request.EngineRoot = engine->OwnerRoot;
	}
	// The MIG001 gate (design §14.8; assets::IsMigrationGateOn, on unless [Assets] MigrationGate=0): a project behind the
	// engine's content migrations opens read-only, as with [Assets] ReadOnly=1, until `FRT.bat assets migrate --all` brings
	// it up to date. Every host logs it, and an asset writer's window title says it; the editor alone asks, in a dialog
	// that offers the project manager's migration (CEngine::GetMigrationNotice), and never in a scripted run. An engine
	// behind keeps engine-owner mode from writing /Engine. A project a newer engine migrated is read-only the same way.
	if (assets::IsMigrationGateOn(config))
	{
		bool bNewerEngine = false;
		if (const std::optional<SDiagnostic> gap =
			assets::FindMigrationGap(request.Root, "/Project", false, &bNewerEngine))
		{
			Stage.MigrationNotice = gap->Message;
			Stage.bMigrationNoticeOfNewerEngine = bNewerEngine;
			log::Error(
				log::Assets, "MIG001 {}: this {} opens it read-only", gap->Message,
				Stage.Desc.bAssetWriter ? "editor" : "host");
			config.SetOverride("Assets", "ReadOnly", "1");
			request.bReadOnly = true;
			Stage.Lifecycle->WhyReadOnly = bNewerEngine
				? "a newer engine wrote the project. Open it with that one"
				: "the project is from an older engine. Migrate it in the project manager, then open it again";
			if (Stage.Desc.bAssetWriter)
			{
				Stage.TitleSuffix += bNewerEngine
					? " (read-only: content of a newer engine, MIG001)"
					: " (read-only: content behind the engine, MIG001)";
			}
		}
		else if (!request.EngineRoot.empty())
		{
			if (const std::optional<SDiagnostic> engineGap =
				assets::FindMigrationGap(request.EngineRoot, "/Engine", true))
			{
				log::Warning(log::Assets, "MIG001 {}: /Engine stays read-only for this editor", engineGap->Message);
				Stage.Lifecycle->WhyEngineReadOnly = "its files wait for FRT.bat assets migrate --all --engine";
				request.EngineRoot.clear();
			}
		}
	}
	// The lock, then the roll-forward of an operation a previous run left unfinished (assets::TakeOwnership), before
	// anything is scanned. It goes through the mounts' providers: detected here, on this thread, only once this process
	// holds a root's lock and its journal holds such an operation (a crash mid-command: git is spawned once per mount); a
	// refused second writer or a guest spawns none. Otherwise a writer detects them on a worker once its registry runs.
	std::vector<std::pair<assets::MountId, assets::IVcsProvider*>> rollProviders;
	request.Mounts = &mounts;   // a reader asks them whether an unfinished operation waits for a person
	if (!request.bReadOnly)
	{
		request.DetectProviders =
			[&Stage, &rollProviders, &mounts] () -> std::span<const std::pair<assets::MountId, assets::IVcsProvider*>>
		{
			if (Stage.VcsProviders == nullptr)
			{
				Stage.VcsProviders = std::make_unique<assets::CVcsProviderSet>();
				Stage.VcsProviders->DetectNow(mounts, {}, Stage.Lifecycle->Settings.VcsProvider);
				rollProviders = Stage.VcsProviders->GetProviders();
			}
			return rollProviders;
		};
	}
	bool bFinishing = false;
	if (Stage.Desc.OnFinishingAssetOp)
	{
		request.OnFinishing = [&Stage, &bFinishing] (const assets::SAssetOp& Op)
		{
			bFinishing = true;
			Stage.Desc.OnFinishingAssetOp(&Op);
		};
	}
	assets::SAssetOwnership ownership = assets::ClaimAssetOwnership(request);
	if (bFinishing)
	{
		Stage.Desc.OnFinishingAssetOp(nullptr);
	}
	const std::vector<FString> unfinished = assets::DescribeUnfinishedOperations(
		request, ownership, ownership.IsWriter() && registry.Lifecycle != nullptr && registry.Lifecycle->bRepairs);
	switch (ownership.Role)
	{
		case assets::EOwnerRole::Writer:
			Stage.AssetOwnerLock = std::make_unique<platform::CExclusiveFileLock>(std::move(*ownership.Root.Lock));
			registry.bWriter = true;
			break;
		case assets::EOwnerRole::Guest:
			log::Info(
				log::Assets,
				"{} owns /Project: this editor runs as a read-only guest (Safety.GuestProcesses) and writes no registry "
				"files or metas",
				ownership.Root.Owner);
			Stage.TitleSuffix += " (read-only guest)";
			Stage.Lifecycle->Owner = ownership.Root.Owner;   // its META001 names the process that creates the meta (§5.9)
			Stage.Lifecycle->WhyReadOnly = FString::Format(
				"{}. Restart this one when it is closed",
				assets::DescribeOpenElsewhere(ownership.Root.Owner, "the project"));
			break;
		case assets::EOwnerRole::Refused:
			Stage.StartUpError = FString::Format(
				"{} owns /Project.\n\nClose it, or set Safety.GuestProcesses: true in the project's "
				"Config/Assets.yml to open it read-only beside it.",
				ownership.Root.Owner);
			log::Error(log::Assets, "{} owns /Project: this editor does not start", ownership.Root.Owner);
			return false;
		case assets::EOwnerRole::Failed:
			log::Warning(
				log::Assets, "cannot take the writer lock of /Project ({}): this editor writes no registry files",
				ownership.Root.Error);
			Stage.Lifecycle->WhyReadOnly =
				FString::Format("the project could not be locked for this editor ({})", ownership.Root.Error);
			break;
		case assets::EOwnerRole::ReadOnly: break;
	}
	for (const FString& line : unfinished)
	{
		log::Warning(log::Assets, "{}", line);
	}
	if (ownership.OwnsEngine())
	{
		Stage.EngineOwnerLock = std::make_unique<platform::CExclusiveFileLock>(std::move(*ownership.Engine.Lock));
		registry.bEngineMetasWritable = true;
	}
	else if (!request.EngineRoot.empty() && registry.bWriter)
	{
		log::Info(
			log::Assets, "{}: /Engine stays read-only for this editor",
			ownership.Engine.Owner.IsEmpty()
				? FString::Format("cannot take the writer lock of /Engine ({})", ownership.Engine.Error)
				: FString::Format("{} owns /Engine", ownership.Engine.Owner));
		Stage.Lifecycle->WhyEngineReadOnly = ownership.Engine.Owner.IsEmpty()
			? FString::Format("it could not be locked for this editor ({})", ownership.Engine.Error)
			: FString::Format(
				"{}. Restart this one when it is closed",
				assets::DescribeOpenElsewhere(ownership.Engine.Owner, "it"));
	}
	// The writer's providers, one per mount (/Engine's too, which engine-owner mode repairs): already detected for the
	// roll-forward, or detected on a worker now and handed to the repairs as each arrives (CAssetRepairs::SetProvider; every
	// run holds until the last one). A reader asks no VCS.
	Stage.Lifecycle->bRepairs = registry.bWriter;
	const bool bDetectProviders = registry.bWriter && Stage.VcsProviders == nullptr;
	if (registry.bWriter && Stage.VcsProviders != nullptr)
	{
		Stage.Lifecycle->Providers = Stage.VcsProviders->GetProviders();
	}
	Stage.Lifecycle->bProvidersPending = bDetectProviders;
	Stage.Registry = std::make_unique<assets::CAssetRegistry>(std::move(registry));
	Stage.Registry->Start();
	frt_assert(Stage.Registry->GetDerivedDataCache() == Stage.Desc.Ddc);   // its tree cache is the engine's DDC
	if (bDetectProviders)
	{
		Stage.VcsProviders = std::make_unique<assets::CVcsProviderSet>();
		Stage.VcsProviders->DetectAsync(
			*Stage.Desc.Pool, mounts, {}, Stage.Lifecycle->Settings.VcsProvider,
			[&Stage] (assets::MountId Mount, assets::IVcsProvider* Provider)
		{
			// The registry may have gone first (ShutDown); the providers outlive it either way.
			if (Stage.Registry != nullptr && Stage.Registry->GetRepairs() != nullptr)
			{
				Stage.Registry->GetRepairs()->SetProvider(Mount, Provider);
			}
		});
	}
	return true;
}

/**
 * Decision 52: a dev host without a project registry (the project manager, [Assets] Registry=0) runs a read-only
 * Engine-owner registry over /Engine alone as the stage's private catalog - no lock, no lifecycle, no file written - so the
 * engine's fonts resolve through ReadRaw there too.
 */
void StartEngineRegistry (CAssetStage::SImpl& Stage)
{
	const assets::CMountTable& given = *Stage.Desc.Mounts;
	const assets::SMount* engine = given.Find(assets::EngineMountId);
	std::shared_ptr<const assets::CMountTable> mounts = Stage.Desc.Mounts;
	if (engine != nullptr && given.GetMounts().size() > 1u)
	{
		// The engine's mount alone: an Engine-owner registry scans every mount it is given.
		assets::SMountRoots roots;
		roots.EngineDir = engine->OwnerRoot;
		roots.EngineContentDir = engine->ContentDir;
		roots.EngineConfigDir = engine->RulesFile.parent_path();
		std::vector<SDiagnostic> diagnostics;
		mounts = std::make_shared<const assets::CMountTable>(assets::CMountTable::Resolve(roots, &diagnostics));
	}
	assets::SAssetRegistryDesc registry;
	registry.Mounts = std::move(mounts);
	registry.Pool = Stage.Desc.Pool;
	registry.Watcher = Stage.Desc.Watcher;
	registry.Ddc = Stage.Desc.Ddc;
	registry.Owner = assets::EAssetRegistryOwner::Engine;
	registry.bWriter = false;
	registry.bLoadSnapshots = Stage.Desc.bLoadSnapshots;
	Stage.Registry = std::make_unique<assets::CAssetRegistry>(std::move(registry));
	Stage.Registry->Start();
	Stage.bPrivateRegistry = true;
}
#endif

// Release, and a cooked-mode stage of a Development Core-Test: the cook's registry mounted (§8.1 step 6), its chunks read
// through a loose chunk source.
bool MountCook (CAssetStage::SImpl& Stage)
{
	const std::filesystem::path content = !Stage.Desc.CookedContentDir.empty()
		? Stage.Desc.CookedContentDir
		: platform::GetExecutablePath().parent_path() / "Content";
	Stage.Cooked = std::make_unique<assets::CCookedRegistry>();
	SDiagnostic error;
	if (!Stage.Cooked->Mount(content, Stage.Desc.Target, &error))
	{
		std::error_code ec;
		const std::filesystem::path file = content / assets::CookedRegistryFileName.ToPath();
		Stage.StartUpError = !std::filesystem::exists(file, ec)
			? FString::Format(
				"No cooked registry at {}: this build reads cooked data only. Make a package with FRT.bat package.",
				FString::FromPath(file))
			: FString::Format("{} {}: {}", FormatDiagnosticCode(error.Code), error.Subject, error.Message);
		log::Error(log::Assets, "{}", Stage.StartUpError);
		return false;
	}
	Stage.ChunkSource = std::make_unique<assets::CLooseChunkSource>(*Stage.Cooked, content);
	return true;
}

// §8.2: in a cooked stage every record's slot is made at once, its index the record's, each with its Loading placeholder
// (decision 23) and the code-type closure the barrier tests (§6.3.1); the manager starts a slot's load record when it first
// loads it.
bool MountCookedSlots (CAssetStage::SImpl& Stage)
{
	const assets::CCookedRegistry& cooked = *Stage.Cooked;
	const assets::CAssetTypeRegistry& types = assets::CAssetTypeRegistry::Get();
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const std::span<const uint64> ids = cooked.GetIds();
	std::vector<reflect::TypeId> closure;
	return assets::CSlotTable::Get().MountCooked(cooked.GetRecordCount(), [&] (uint32 Index, assets::SSlotInit& Out)
	{
		const assets::SCookedType* assetType = cooked.GetAssetType(Index);
		const assets::SCookedType* type = cooked.GetType(Index);
		const assets::SCookedType* rowType = cooked.GetRowType(Index);
		Out.Id64 = assets::SAssetId64 { ids[Index] };
		Out.Id = cooked.GetAssetId(Index);
		Out.AssetType = assetType != nullptr ? assetType->AssetType : assets::EAssetTypeIndex::Invalid;
		Out.Type = type != nullptr ? type->Type : reflect::InvalidTypeId;
		Out.RowType = rowType != nullptr ? rowType->Type : reflect::InvalidTypeId;
		const assets::IAssetType* runtime =
			Out.AssetType != assets::EAssetTypeIndex::Invalid && types.IsValid(Out.AssetType)
				? types.Get(Out.AssetType).Runtime
				: nullptr;
		Out.Payload = runtime != nullptr
			? runtime->GetPlaceholder(assets::EPlaceholder::Loading, Out.Type, Out.RowType)
			: nullptr;
		Out.DebugName = cooked.GetDebugNameOf(Index);
		closure.clear();
		for (const reflect::TypeId reflected : { Out.Type, Out.RowType })
		{
			if (reflected == reflect::InvalidTypeId)
			{
				continue;
			}
			closure.push_back(reflected);
			if (const reflect::STypeInfo* info = registry.Get(reflected))
			{
				closure.insert(closure.end(), info->CodeTypeClosure.begin(), info->CodeTypeClosure.end());
			}
		}
		std::sort(closure.begin(), closure.end());
		closure.erase(std::unique(closure.begin(), closure.end()), closure.end());
		Out.CodeTypeClosure = closure;
	});
}
}


CAssetStage::CAssetStage ()
	: Impl(std::make_unique<SImpl>())
{}

CAssetStage::~CAssetStage ()
{
	ShutDown();
}

bool CAssetStage::StartUp (const SAssetStageDesc& Desc)
{
	SImpl& s = *Impl;
	frt_assert(!s.bStartUpRan);
	frt_assert(Desc.Config != nullptr && Desc.Pool != nullptr);
	s.bStartUpRan = true;
	s.Desc = Desc;
	config::CConfig& config = *s.Desc.Config;
	const uint64 mainThread = s.Desc.MainThreadId != 0u ? s.Desc.MainThreadId : platform::GetCurrentThreadId();
	const SAssetKeys keys = ReadAssetKeys(config);
	s.FinalizeBudgetMs = keys.FinalizeBudgetMs;

	// §8.1 step 6: the catalog - the registry in dev (Development-Headless included, decision 35), the cook's registry
	// mounted in cooked mode.
	if (s.Desc.Mode == EAssetStageMode::Dev)
	{
#if FRT_WITH_DEV_TOOLS
		frt_assert(s.Desc.Mounts != nullptr);
		// M9c: the external tools before the registry's first Analyze, whose stamp of a tool importer's file asks a tool's
		// status (MakeRecordAnalyzeStamp), and before the build service.
		s.ToolSettings = ReadToolSettings(config, s.Desc.Ddc);
		assets::CExternalTools::Get().Configure(s.ToolSettings);
		s.ToolGeneration = assets::CExternalTools::Get().GetGeneration();
		if (!s.Desc.ProjectDir.empty() && config.Get("Assets", "Registry", true))
		{
			if (!StartProjectRegistry(s))
			{
				return false;
			}
		}
		else
		{
			StartEngineRegistry(s);
		}
		s.RegistryCatalog = std::make_unique<assets::CRegistryCatalog>(*s.Registry);
#else
		s.StartUpError = "this build has no dev pipeline: it reads cooked data only";
		log::Error(log::Assets, "{}", s.StartUpError);
		return false;
#endif
	}
	else if (!MountCook(s))
	{
		return false;
	}

	// §8.1 step 7: the asset runtime. The I/O backend: the host's (DirectStorage, CPU destinations only in M6) in game and
	// editor hosts, the blocking one where no host runs (tests).
	if (s.Desc.Backend != nullptr)
	{
		s.Backend = s.Desc.Backend;
	}
	else if (s.Desc.bHostBackend)
	{
		platform::SIoBackendDesc backend;
		backend.bDevHost = FRT_WITH_DEV_TOOLS != 0;
		backend.bDisableGpuDecompression = keys.bDisableGpuDecompression;
		backend.StagingMB = keys.Gpu.IoStagingMB;
		FString error;
		s.OwnBackend = platform::CreateHostIoBackend(backend, &error);
		if (s.OwnBackend == nullptr)
		{
			s.StartUpError = error.IsEmpty() ? FString("the I/O backend could not be created") : std::move(error);
			return false;
		}
		s.Backend = s.OwnBackend.get();
	}
	else
	{
		s.OwnBackend = platform::CreateBlockingIoBackend();
		s.Backend = s.OwnBackend.get();
	}

	// The chunk source and the dispatcher over it; in dev the build service, which publishes into the source.
#if FRT_WITH_DEV_TOOLS
	if (s.Desc.Mode == EAssetStageMode::Dev)
	{
		if (s.Desc.Ddc == nullptr)
		{
			log::Warning(
				log::Assets,
				"no derived-data cache: data assets, tables and raw files cannot build, and every load of them fails");
		}
		auto source = std::make_unique<assets::CDdcChunkSource>(
			s.Desc.Ddc != nullptr ? s.Desc.Ddc->GetRoot() : std::filesystem::path());
		s.DdcSource = source.get();
		s.ChunkSource = std::move(source);
	}
#endif
	s.Dispatcher = std::make_unique<assets::CIoDispatcher>(*s.Backend, *s.ChunkSource, *s.Desc.Pool);
#if FRT_WITH_DEV_TOOLS
	if (s.Desc.Mode == EAssetStageMode::Dev && s.Desc.Ddc != nullptr)
	{
		assets::SBuildServiceDesc service;
		service.Ddc = s.Desc.Ddc;
		service.Registry = s.Registry.get();
		service.Pool = s.Desc.Pool;
		service.ChunkSource = s.DdcSource;
		service.Dispatcher = s.Dispatcher.get();
		// The project's BuildState.log and BuildJournal.log, appended only by the holder of its Owner.lock; the private
		// /Engine registry keeps its steps in memory (it writes nothing).
		service.StateRoot = s.bPrivateRegistry ? std::filesystem::path() : s.Desc.ProjectDir;
		service.bWriter = !s.bPrivateRegistry && s.Registry->IsWriter();
		service.Target = s.Desc.Target;
		service.VerifyPercent = config.Get("Ddc", "Verify", 0.0f);
		s.DdcVerifyPercent = service.VerifyPercent;
		FString error;
		s.BuildService = assets::CreateBuildService(service, &error);
		if (s.BuildService == nullptr)
		{
			log::Warning(log::Assets, "no build service ({}): data assets, tables and raw files cannot build", error);
		}
		else if (!s.bPrivateRegistry)
		{
			// M9c decision 30: the project service's pending-label resolver (the private /Engine registry holds no DCC file).
			s.PendingLabels = std::make_unique<assets::CPendingLabels>(*s.Registry, *s.BuildService);
		}
	}
#endif

	// The slot table (cooked: every record's slot now, §8.2), the stage's two sets, the managers.
	assets::CSlotTable::Get().StartUp(mainThread);
	s.bSlotTableStarted = true;
	if (s.Cooked != nullptr && !MountCookedSlots(s))
	{
		s.StartUpError =
			FString::Format("the slot table cannot hold the {} records of the cook", s.Cooked->GetRecordCount());
		log::Error(log::Assets, "{}", s.StartUpError);
		return false;
	}
	s.GlobalSet = std::make_unique<assets::CLoadSet>("Global");
	s.ModuleSet = std::make_unique<assets::CLoadSet>("Module");
	assets::SStreamableDesc streamable;
	streamable.Catalog = s.GetCatalog();
	streamable.Dispatcher = s.Dispatcher.get();
	streamable.BuildProvider = s.BuildService.get();
	streamable.WorkerPool = s.Desc.Pool;
	streamable.MainThreadId = mainThread;
	streamable.ModuleSet = s.ModuleSet.get();
	streamable.GlobalSet = s.GlobalSet.get();
	streamable.CpuDataBudgetBytes = keys.CpuDataBudgetBytes;
	streamable.FinalizeBudgetMs = keys.FinalizeBudgetMs;
	streamable.SoftCacheMinFrames = keys.SoftCacheMinFrames;
	streamable.SyncLoadPolicy = keys.SyncLoadPolicy;
	streamable.Gpu = keys.Gpu;
	s.Manager = std::make_unique<CStreamableManager>(streamable);
#if !defined(FRT_HEADLESS)
	// M8 decision 35: a texture subresource write is never split and a chunk may be 16 MiB (decision 23), so below 16 the
	// backend refuses the larger writes and their textures fail (decision 17). A host with a GPU pool says so once.
	if (keys.Gpu.IoStagingMB < 16u)
	{
		log::Warning(
			log::Assets,
			"[Assets] IoStagingMB={} is below 16: a texture write larger than {} MiB (a chunk may be 16 MiB) is refused and "
			"its texture fails",
			keys.Gpu.IoStagingMB, keys.Gpu.IoStagingMB);
	}
#endif
	assets::SAssetManagerDesc front;
	front.Catalog = s.GetCatalog();
	front.Streamable = s.Manager.get();
	front.PipelineUser = &s;
	front.IsPipelineIdle = &IsPipelineIdle;
	s.Assets = std::make_unique<assets::CAssetManager>(front);
	// The data, table and raw types charge the manager's CpuData pool, which trims its soft cache when the engine's arena
	// passes its high-water mark (§8.7).
	assets::CCpuDataPool& pool = assets::GetCpuDataPool(*s.Manager);
	assets::SetDataTypesPool(&pool);
	if (s.Desc.MemoryPool != nullptr)
	{
		pool.WatchHighWater(s.Desc.MemoryPool, assets::CpuDataHighWaterBytes);
	}
#if FRT_WITH_DEV_TOOLS
	s.StartBuilds = s.BuildService != nullptr ? s.BuildService->GetCounters().Builds : 0u;
#endif
	s.StartReads = s.Dispatcher->GetStats().GroupsIssued;

	log::Info(
		log::Assets, "stage: backend={} target={} source={}", s.Backend->GetName(),
		assets::GetTargetDesc(s.Desc.Target).Name, s.Desc.Mode == EAssetStageMode::Dev ? "ddc" : "loose");
	s.bRunning = true;
	return true;
}

void CAssetStage::Pump (uint64 Frame)
{
	SImpl& s = *Impl;
	if (!s.bRunning)
	{
		return;
	}
	// What a frame wait outside the frame published (a Frame-scope PumpUntil leaves it in GetChanges until this Pump).
	if (!s.bIdleLineLogged)
	{
		s.NotePublished();
	}
	// M9a decision 44: an armed module-reload line, once the rebuilt world rendered its fourth frame (the frame before this
	// Pump), or after the reload's first frame without a renderer.
	FlushModuleReloadLine(false);
	// The registry's commits and the build service's tick are the full Pump's step 2 (the catalog's Tick): nothing else
	// pumps the registry.
	CStreamableManager::CEngineAccess(*s.Manager).Pump(assets::SPumpParams { Frame, s.FinalizeBudgetMs });
#if FRT_WITH_DEV_TOOLS
	// M9c: what the commits brought - decision 40's tools line, the pending labels' asks (decision 30) - then decision 38's
	// availability watch. Nothing of it runs where no mount holds a tool importer's file.
	if (s.PendingLabels != nullptr)
	{
		s.PendingLabels->DrainToolsMet([] (FStringView Tool) { LogToolLine(Tool); });
		s.PendingLabels->Tick();
	}
	WatchToolAvailability(s);
	// The runner last: it plans with what the tables know.
	if (s.Commands != nullptr)
	{
		s.StatusTable->Pump(assets::GetLifecycleNowMs());
		s.CodeUses->Pump();
		s.Commands->Pump();
	}
#endif
	if (s.bIdleLineLogged)
	{
		return;
	}
	s.NotePublished();
	if (s.bIdleLineArmed && ++s.PumpsSinceArmed > 1u && s.Assets->IsIdle())
	{
		uint32 data = 0u;
		uint32 raw = 0u;
		uint32 material = 0u;
		uint32 texture = 0u;
		uint32 model = 0u;
		uint32 mesh = 0u;
		uint32 unknown = 0u;
		for (const auto& [id, kind] : s.Published)
		{
			data += assets::IsDataAssetKind(kind) || kind == assets::EAssetTypeIndex::DataTable ? 1u : 0u;
			raw += kind == assets::EAssetTypeIndex::Raw ? 1u : 0u;
			material += kind == assets::EAssetTypeIndex::Material ? 1u : 0u;
			texture += kind == assets::EAssetTypeIndex::Texture ? 1u : 0u;
			model += kind == assets::EAssetTypeIndex::Model ? 1u : 0u;
			mesh += kind == assets::EAssetTypeIndex::Mesh ? 1u : 0u;
			unknown += kind == assets::EAssetTypeIndex::Invalid ? 1u : 0u;
		}
		// M9a decision 44: transient models and meshes count too (FromMesh's, the portal quad's), resident now; a transient's
		// published change names a derived id no catalog holds (counted above as unknown, left out of the total instead).
		const assets::CSlotTable& table = *assets::CSlotTable::GetCurrent();
		uint32 transients = 0u;
		table.ForEachLive([&] (assets::HAsset Slot)
		{
			const assets::EAssetState state = table.GetState(Slot);
			const assets::EAssetTypeIndex type = table.GetAssetType(Slot);
			if ((state != assets::EAssetState::Ready && state != assets::EAssetState::Cached)
				|| table.Find(table.GetId64(Slot)) == Slot
				|| (type != assets::EAssetTypeIndex::Model && type != assets::EAssetTypeIndex::Mesh))
			{
				return;
			}
			model += type == assets::EAssetTypeIndex::Model ? 1u : 0u;
			mesh += type == assets::EAssetTypeIndex::Mesh ? 1u : 0u;
			++transients;
		});
		const assets::SStreamingStats stats = s.Manager->GetStats();
		log::Info(
			log::Assets,
			"idle at frame {}: loaded {} (data {}, raw {}, material {}, texture {}, model {}, mesh {}), failed {}, sync loads {}",
			Frame, s.Published.size() - unknown + transients, data, raw, material, texture, model, mesh,
			stats.FailedTotal, stats.SyncLoadsInGameplay);
		s.bIdleLineLogged = true;
		s.Published = {};
	}
}

void CAssetStage::UnloadGameModuleForExit (CGameModule& Module)
{
	SImpl& s = *Impl;
	if (s.bExitUnloaded)
	{
		return;
	}
	s.bExitUnloaded = true;
	// Decision 44's line still armed at the exit (the run ended before the Pump after the rebuilt world's fourth frame, or
	// earlier): printed now, while the renderer the line counts frames by is still there, its frames telling which.
	FlushModuleReloadLine(true);
#if FRT_WITH_DEV_TOOLS
	// M8 decision 31: the GpuTextures pool's figures, while the renderer still has it installed (its detach comes after).
	LogTexturesLine(s);
#endif
	LogGeometryLine(s);
	// Decision 6: the build service first (its running steps may run game builder code; it commits the requested ones, drops
	// what only a cancelled request needed, and closes its logs), then the registry (the deferred computed tags, the commits, the
	// exit snapshot while the game's types are bound), then the barrier. After both, neither writes a file. Before either, the
	// commands and the tables that work with them.
#if FRT_WITH_DEV_TOOLS
	StopAssetCommands();
	if (s.BuildService != nullptr)
	{
		s.BuildService->Quiesce();
	}
	if (s.Registry != nullptr)
	{
		s.Registry->Quiesce();
	}
#endif
	if (!s.bRunning || !Module.IsLoaded())
	{
		Module.Unload();
		return;
	}
#if FRT_MONOLITHIC
	// Release runs no barrier (the game is the executable): ShutDown releases its payloads and prints the exit line.
	Module.Unload();
#else
	assets::CSlotTable& table = *assets::CSlotTable::GetCurrent();
	// The stage's sets go first, as in ShutDown: what they hold is no leak, so the leak report names only what something
	// else still holds - a host's leak, or a static of the module, which its unload releases. The Module set dies with its
	// module (the barrier's Callbacks phase clears it too); the Global set holds what the engine keeps for its life (the
	// fonts, the defaults).
	s.ModuleSet->Clear();
	s.GlobalSet->Clear();
	FString report;
	const uint32 leaked = CStreamableManager::CEngineAccess(*s.Manager).ReportLeaks(report);
	LogLeakReport(report.View(), s.ReportedLeaks);
	// The payloads the barrier releases (its ReleaseImage destroys them with the old code): what is loaded now and Unbound
	// after it.
	std::vector<assets::HAsset> loaded;
	table.ForEachLive([&] (assets::HAsset Slot)
	{
		const assets::EAssetState state = table.GetState(Slot);
		if (state == assets::EAssetState::Ready || state == assets::EAssetState::Cached)
		{
			loaded.push_back(Slot);
		}
	});
	Module.Unload();
	const auto released = std::count_if(
		loaded.begin(), loaded.end(),
		[&] (assets::HAsset Slot) { return table.GetState(Slot) == assets::EAssetState::Unbound; });
	log::Info(
		log::Assets, "exit: released {} game payloads, {} leaked, cpu data charged {:.1f} MiB", released, leaked,
		ChargedMiB(*s.Manager));
	s.bExitLinePrinted = true;
#endif
}

void CAssetStage::ShutDown ()
{
	SImpl& s = *Impl;
	if (s.bShutDown || !s.bStartUpRan)
	{
		return;
	}
	s.bShutDown = true;
	s.bRunning = false;
	s.PendingReload.reset();
	s.PendingReloadUpdates.Reset();

#if FRT_WITH_DEV_TOOLS
	// M8 decision 31's textures line when no exit printed it and a pool is still installed (a host that skipped the exit).
	LogTexturesLine(s);
#endif
	LogGeometryLine(s);
#if FRT_WITH_DEV_TOOLS
	// Decision 6's quiesce when no UnloadGameModuleForExit ran it (both are idempotent): the pool's drain below destroys
	// the completions of what the build service and the registry still have in flight, and a registry that still counts
	// a scan in flight would wait for it for good in its ShutDown.
	StopAssetCommands();
	if (s.BuildService != nullptr)
	{
		s.BuildService->Quiesce();
	}
	if (s.Registry != nullptr)
	{
		s.Registry->Quiesce();
	}
#endif

	if (s.Manager != nullptr)
	{
		CStreamableManager::CEngineAccess engine(*s.Manager);
		assets::CSlotTable& table = *assets::CSlotTable::GetCurrent();
		// The stage's sets go first: what they hold is no leak.
		s.ModuleSet->Clear();
		s.GlobalSet->Clear();
		FString report;
		const uint32 leaked = engine.ReportLeaks(report);
		LogLeakReport(report.View(), s.ReportedLeaks);
		// No group, open task or decode may outlive the backend: the reads report, the pool drops what is queued and waits
		// for what runs (its completions destroyed), then every slot unloads through its type - dependents before their hard
		// dependencies, before any type registry or default instance goes; in Release the only release of game payloads.
		s.Dispatcher->DrainForBarrier();
#if FRT_WITH_DEV_TOOLS
		// M9c decision 18: an export still running would hold the drain for up to ToolTimeoutSec; it ends now, unretried.
		assets::CExternalTools::Get().AbortRunning();
#endif
		s.Desc.Pool->CancelAllAndDrain();
		uint32 gamePayloads = 0u;
		const double chargedMiB = ChargedMiB(*s.Manager);
		if (!s.bExitLinePrinted)
		{
			table.ForEachLive([&] (assets::HAsset Slot)
			{
				const assets::EAssetState state = table.GetState(Slot);
				if ((state == assets::EAssetState::Ready || state == assets::EAssetState::Cached)
					&& IsGameSlot(table, Slot))
				{
					++gamePayloads;
				}
			});
		}
		(void)engine.UnloadAll();
		(void)s.Dispatcher->DrainCompletions([] (assets::SIoGroupResult&) {});
		if (!s.bExitLinePrinted)
		{
			log::Info(
				log::Assets, "exit: released {} game payloads, {} leaked, cpu data charged {:.1f} MiB", gamePayloads,
				leaked, chargedMiB);
			s.bExitLinePrinted = true;
		}
		LogSyncLoadsLine(*s.Manager, engine);
		// The data types' pool is the manager's; their placeholders go once no slot can show them.
		assets::SetDataTypesPool(nullptr);
		s.Assets.reset();
		s.Manager.reset();
	}
	if (s.bSlotTableStarted)
	{
		const uint32 held = assets::CSlotTable::Get().ShutDown();
		if (held != 0u)
		{
			log::Warning(log::Assets, "{} slot(s) still held a reference at the asset stage's shutdown", held);
		}
		s.bSlotTableStarted = false;
		(void)assets::ReleaseTablePlaceholders(false);
	}
	s.GlobalSet.reset();
	s.ModuleSet.reset();
	// The build service before the dispatcher and the chunk source it publishes into, the dispatcher before the backend.
#if FRT_WITH_DEV_TOOLS
	if (s.BuildService != nullptr)
	{
		// M7 decision 31's host lines, once the service quiesced (above) and builds no more: what -Ddc:Verify rebuilt and
		// found different (BUILD002), when it was asked for, and what the stage's builds came to - verify's evidence that a
		// warm run built nothing and a read-only run appended no BuildState record.
		const assets::SBuildServiceCounters counters = s.BuildService->GetCounters();
		if (s.DdcVerifyPercent > 0.0f)
		{
			log::Info(
				log::Assets, "ddc verify: {} checked, {} differed (BUILD002)", counters.VerifyChecks,
				counters.VerifyMismatches);
		}
		// M8 decision 31: the state hits of the main thread's fast path told from the worker path's, and the images the
		// texture kernel decoded in this process (the builder's decodes: a warm run decodes none). M9a decision 44: the
		// Translate runs (P9's counter: a warm run translates nothing) and the process's Assimp imports (decision 18).
		log::Info(
			log::Assets,
			"builds: {} run, {} ddc hits, {} state hits ({} main thread), {} state appends, {} images decoded, {} translated, {} "
			"imports",
			counters.Builds, counters.DdcHits, counters.StateHits + counters.WorkerStateHits, counters.StateHits,
			counters.StateAppends, assets::GetImagesDecodedCount(), counters.Translated,
			assets::GetModelImportsCount());
	}
	s.PendingLabels.reset();   // its hook is the service's
	s.BuildService.reset();
	// M9c decisions 14 and 18: the tools stop once no build service can ask them (a stage with none - cooked mode, no DDC -
	// started none), then the line verify reads in every host: a host whose mounts hold no tool's file located none.
	assets::CExternalTools& tools = assets::CExternalTools::Get();
	tools.Shutdown();
	const assets::SExternalToolCounters toolCounters = tools.GetCounters();
	log::Info(
		log::Assets, "tools: located {} started {} exports {} retries {} kills {}", toolCounters.Locates,
		toolCounters.Starts, toolCounters.Exports, toolCounters.Retries, toolCounters.Kills);
#endif
	s.Dispatcher.reset();
	s.DdcSource = nullptr;
	s.ChunkSource.reset();
	s.OwnBackend.reset();
	s.Backend = nullptr;
	s.Cooked.reset();
#if FRT_WITH_DEV_TOOLS
	s.RegistryCatalog.reset();
	if (s.Registry != nullptr)
	{
		// After a Quiesce it writes nothing: no second snapshot.
		s.Registry->ShutDown();
		s.Registry.reset();
	}
	// The registry kept pointers into both.
	s.VcsProviders.reset();
	s.Lifecycle.reset();
	// The locks go once nothing writes any more.
	s.EngineOwnerLock.reset();
	s.AssetOwnerLock.reset();
#endif
}

bool CAssetStage::IsStarted () const noexcept
{
	return Impl->bRunning;
}

bool CAssetStage::IsShutDown () const noexcept
{
	return Impl->bShutDown;
}

const FString& CAssetStage::GetStartUpError () const noexcept
{
	return Impl->StartUpError;
}

const FString& CAssetStage::GetMigrationNotice () const noexcept
{
	return Impl->MigrationNotice;
}

bool CAssetStage::IsMigrationNoticeOfNewerEngine () const noexcept
{
	return Impl->bMigrationNoticeOfNewerEngine;
}

const FString& CAssetStage::GetWindowTitleSuffix () const noexcept
{
	return Impl->TitleSuffix;
}

assets::CAssetRegistry* CAssetStage::GetAssetRegistry () const noexcept
{
	return Impl->bPrivateRegistry ? nullptr : Impl->Registry.get();
}

assets::CAssetRegistry* CAssetStage::GetCatalogRegistry () const noexcept
{
	return Impl->Registry.get();
}

assets::CCookedRegistry* CAssetStage::GetCookedRegistry () const noexcept
{
	return Impl->Cooked.get();
}

assets::CBuildService* CAssetStage::GetBuildService () const noexcept
{
	return Impl->BuildService.get();
}

assets::CIoDispatcher* CAssetStage::GetDispatcher () const noexcept
{
	return Impl->Dispatcher.get();
}

assets::CStreamableManager* CAssetStage::GetStreamableManager () const noexcept
{
	return Impl->Manager.get();
}

assets::CAssetManager& CAssetStage::GetAssets () const
{
	frt_assert(Impl->Assets != nullptr);
	return *Impl->Assets;
}

assets::CLoadSet& CAssetStage::GetModuleAssets () const
{
	frt_assert(Impl->ModuleSet != nullptr);
	return *Impl->ModuleSet;
}


assets::CLoadSet& CAssetStage::GetGlobalAssets () const
{
	frt_assert(Impl->GlobalSet != nullptr);
	return *Impl->GlobalSet;
}

#if FRT_WITH_DEV_TOOLS
const assets::SToolSettings& CAssetStage::GetToolSettings () const noexcept
{
	return Impl->ToolSettings;
}

bool CAssetStage::StartAssetCommands (const assets::AssetCommandsDesc_D& Host)
{
	SImpl& s = *Impl;
	assets::CAssetRegistry* const registry = GetAssetRegistry();
	if (!s.bRunning || registry == nullptr || registry->IsQuiesced() || s.Commands != nullptr)
	{
		return false;
	}
	jobs::CWorkerPool& pool = *s.Desc.Pool;
	s.StatusTable = std::make_unique<assets::VcsStatusTable_T>(*registry, pool, s.Lifecycle->Settings.VcsSettleMs);
	s.CodeUses = std::make_unique<assets::CodeUses_T>(*registry, pool);
	assets::AssetCommandsDesc_D desc = Host;
	desc.Registry = registry;
	desc.WorkerPool = &pool;
	desc.Repairs = registry->GetRepairs();
	desc.CodeUses = s.CodeUses.get();
	desc.StatusTable = s.StatusTable.get();
	desc.BuildService = s.BuildService.get();
	s.Commands = std::make_unique<assets::AssetCommands_T>(desc);
	registry->SetBatchHooks(
		[&s] (std::span<const assets::SFileChange> Changes) { s.CodeUses->OnSourcesChanged(Changes); },
		[&s] { s.StatusTable->Request(); });
	return true;
}

void CAssetStage::StopAssetCommands ()
{
	SImpl& s = *Impl;
	if (s.Commands == nullptr)
	{
		return;
	}
	s.Registry->SetBatchHooks({}, {});
	s.Commands->Quiesce();
	s.StatusTable->Quiesce();
	s.CodeUses->Quiesce();
	s.Commands.reset();
	s.StatusTable.reset();
	s.CodeUses.reset();
}

assets::AssetCommands_T* CAssetStage::GetAssetCommands () const noexcept
{
	return Impl->Commands.get();
}

assets::VcsStatusTable_T* CAssetStage::GetVcsStatusTable () const noexcept
{
	return Impl->StatusTable.get();
}

assets::CodeUses_T* CAssetStage::GetCodeUses () const noexcept
{
	return Impl->CodeUses.get();
}

bool CAssetStage::IsEngineOwnerMode () const noexcept
{
	return Impl->bEngineOwnerMode;
}

bool CAssetStage::RequestEngineOwnerMode (config::CConfig& Config)
{
	const config::CConfig before = Config;
	Config.Set("Assets", "EngineWritable", true);
	if (Config.Save())
	{
		return true;
	}
	// The next save of any other setting must not bring it about, long after the user was told that it failed.
	Config = before;
	return false;
}
#endif

EAssetStageMode CAssetStage::GetMode () const noexcept
{
	return Impl->Desc.Mode;
}

void CAssetStage::OnModuleLoaded (const CGameModule& Module)
{
	// A Load that failed told the release listener already (CGameModule::Fail), with no image: that resume left the
	// released types' slots Unbound and silent. A second, "loaded" resume would blame each one's type with a LOAD001.
	if (Impl->bRunning && Module.IsLoaded())
	{
		// The records of the types that changed are gathered again on the workers. The requests the resume expands and the
		// game's next BuildWorld read them.
		if (assets::CAssetRegistry* const registry = GetAssetRegistry())
		{
			Impl->SettleRecords(*registry);
		}
		CStreamableManager::CEngineAccess(*Impl->Manager).OnModuleLoaded();
	}
}

void CAssetStage::SetDeterministic (bool bEnabled, uint32 LatencyFrames)
{
	if (Impl->bRunning)
	{
		CStreamableManager::CEngineAccess(*Impl->Manager).SetDeterministic(bEnabled, LatencyFrames);
	}
}

void CAssetStage::SetDirtyDocumentsHook (TUniqueFunction<void()> Hook)
{
	if (Impl->bRunning)
	{
		CStreamableManager::CEngineAccess(*Impl->Manager).SetDirtyDocumentsHook(std::move(Hook));
	}
}

SAssetStageFigures CAssetStage::GetFigures () const
{
	const SImpl& s = *Impl;
	SAssetStageFigures figures;
	if (!s.bRunning)
	{
		return figures;
	}
	const assets::CSlotTable& table = *assets::CSlotTable::GetCurrent();
	table.ForEachLive([&] (assets::HAsset Slot)
	{
		const assets::EAssetState state = table.GetState(Slot);
		if (state == assets::EAssetState::Ready || state == assets::EAssetState::Cached)
		{
			++figures.Resident;
			figures.ResidentSlots.push_back(Slot);
		}
	});
#if FRT_WITH_DEV_TOOLS
	figures.Builds = s.BuildService != nullptr ? s.BuildService->GetCounters().Builds - s.StartBuilds : 0u;
#endif
	figures.Reads = s.Dispatcher->GetStats().GroupsIssued - s.StartReads;
	figures.Imports = assets::GetModelImportsCount();
	if (const assets::IGeometryPool* const pool = assets::GetInstalledGeometryPool())
	{
		const assets::SGeometryPoolStats stats = pool->GetStats();
		figures.CookedMeshUploads = stats.UploadsCooked;
		figures.CookedBlasBuilds = stats.BlasBuiltCooked;
		figures.TransientMeshes = stats.UsedTransient;
	}
	return figures;
}

void CAssetStage::SImpl::SettleRecords (assets::CAssetRegistry& ProjectRegistry) const
{
	std::vector<FString> pending;
	if (Manager->IsInitialScanComplete() && !ProjectRegistry.IsQuiesced()
		&& !ProjectRegistry.WaitUntilSettled(-1.0, &pending) && !pending.empty())
	{
		log::Error(
			log::Assets,
			"{} record(s) still wait for their computed tags, the first {}: queries of the game do not see those tags",
			pending.size(), pending.front());
	}
}

double CAssetStage::WaitBeforeBuildWorld ()
{
	SImpl& s = *Impl;
	assets::CAssetRegistry* registry = GetAssetRegistry();
	if (!s.bRunning || registry == nullptr)
	{
		return 0.0;
	}
	const uint64 start = platform::ReadTimestamp();
	CStreamableManager& manager = *s.Manager;
	// A quiesced registry's scan state never moves again: nothing to wait for (its scan will not complete).
	const auto done = [&] { return manager.IsInitialScanComplete() || registry->IsQuiesced(); };
	if (!done())
	{
		// The M3 form of §5.4's progress bar: a line now and then while the wait lasts. Each PumpUntil ends at the next
		// line's time at the latest; one that ends sooner without the scan cannot progress (it said so).
		log::Info(log::Assets, "waiting for the initial scan of {} mount(s)", registry->GetMounts().GetMounts().size());
		constexpr double LineSeconds = 1.0;
		for (;;)
		{
			const uint64 roundStart = platform::ReadTimestamp();
			if (manager.PumpUntil(done, LineSeconds) || done())
			{
				break;
			}
			if (platform::TimestampToSeconds(platform::ReadTimestamp() - roundStart) < LineSeconds * 0.5)
			{
				log::Warning(log::Assets, "the initial scan cannot complete: BuildWorld runs without it");
				break;
			}
			const assets::SAssetRegistryCounters& counters = registry->GetCounters();
			log::Info(
				log::Assets, "initial scan: {} files listed, {} analyzed so far", counters.Scanned, counters.Analyzed);
		}
	}
	s.SettleRecords(*registry);
	const double waited = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
	const assets::SInitialScanReport& report = registry->GetInitialScanReport();
	log::Info(
		log::Assets,
		"initial scan: {} files, {} records, {:.1f} ms; BuildWorld waited {:.1f} ms (analyzed {}, hashed {})",
		report.Files, report.Records, report.TotalMs, waited, report.Analyzed, report.Hashed);
	return waited;
}

void CAssetStage::NoteWorldBuilt ()
{
	Impl->bIdleLineArmed = true;
}

void CAssetStage::LogModuleReload (const SAssetStageFigures& Before, uint32 Frames) const
{
	const SAssetStageFigures after = GetFigures();
	const auto delta = [] (auto After, auto Earlier) { return After - std::min(After, Earlier); };
	uint32 revived = 0u;
	for (const assets::HAsset slot : Before.ResidentSlots)
	{
		revived += std::find(after.ResidentSlots.begin(), after.ResidentSlots.end(), slot) != after.ResidentSlots.end()
			? 1u
			: 0u;
	}
	log::Info(
		"module",
		"reload: resident {} -> {}, builds {}, reads {}, imports {}, cooked mesh uploads {}, cooked blas builds {}, transient "
		"meshes {}, slots revived {}, frames {}",
		Before.Resident, after.Resident, delta(after.Builds, Before.Builds), delta(after.Reads, Before.Reads),
		delta(after.Imports, Before.Imports), delta(after.CookedMeshUploads, Before.CookedMeshUploads),
		delta(after.CookedBlasBuilds, Before.CookedBlasBuilds), delta(after.TransientMeshes, Before.TransientMeshes),
		revived, Frames);
}

void CAssetStage::FlushModuleReloadLine (bool bAtExit)
{
	SImpl& s = *Impl;
	if (!s.PendingReload)
	{
		return;
	}
	const uint64 rendered = s.PendingReloadUpdates ? s.PendingReloadUpdates() - s.PendingReloadBase : 1u;
	if (bAtExit || rendered >= (s.PendingReloadUpdates ? 4u : 1u))
	{
		LogModuleReload(*s.PendingReload, static_cast<uint32>(rendered));
		s.PendingReload.reset();
		s.PendingReloadUpdates.Reset();
	}
}

void CAssetStage::ArmModuleReloadLine (const SAssetStageFigures& Before, TUniqueFunction<uint64()> RenderedUpdates)
{
	SImpl& s = *Impl;
	s.PendingReload = Before;
	s.PendingReloadBase = RenderedUpdates ? RenderedUpdates() : 0u;
	s.PendingReloadUpdates = std::move(RenderedUpdates);
}

assets::CStreamableHandle CAssetStage::RegisterTransient (
	assets::CStreamableManager& Manager,
	const assets::SDerivedIdentity& Identity,
	FStringView AssetType,
	std::span<const assets::SAssetHeapBlock> Chunks,
	std::span<const assets::STransientImport> Imports,
	std::source_location Where)
{
	// The asset type by name in the manager's own registry (the process's in a stage; a test world's may hold the Core types at
	// other indices), and the slot's reflected type the one of that name (frt.Mesh, frt.Model, frt.Material): what a typed
	// handle of the payload checks it against (TAssetPtr::FromSlot).
	const assets::CAssetTypeRegistry* const types = Manager.GetDesc().AssetTypes;
	const assets::CAssetTypeRegistry& registry = types != nullptr ? *types : assets::CAssetTypeRegistry::Get();
	const std::optional<assets::EAssetTypeIndex> index = registry.FindExact(AssetType);
	if (!index.has_value())
	{
		return {};
	}
	const reflect::TypeId type = assets::detail::FindRefTypeId(AssetType);
	return CStreamableManager::CEngineAccess(Manager).RegisterTransient(
		Identity, *index, type, Chunks, Imports, assets::ETransientPublish::Now, assets::ELoadPriority::High, Where);
}

void CAssetStage::UpdateTransientBuilds (const assets::CDocumentSet& Documents, bool bAll)
{
#if FRT_WITH_DEV_TOOLS
	SImpl& s = *Impl;
	if (!s.bRunning || s.BuildService == nullptr)
	{
		return;
	}
	// A dirty document's file changed since it built (a pull, another tool): the service dropped its unsaved build for the
	// file's, so it builds again - looked at only when the registry committed something since the last call.
	const assets::CAssetRegistry* registry = s.Registry.get();
	const uint64 registryRevision = registry != nullptr ? registry->GetRevision() : 0u;
	const bool bRegistryMoved = registryRevision != s.TransientRegistryRevision;
	s.TransientRegistryRevision = registryRevision;
	const auto fileHashOf = [&] (FStringView MountPath)
	{
		hash::SContentHash contentHash;
		if (registry != nullptr)
		{
			const assets::CRegistryView& view = registry->Live();
			assets::SFileData file;
			if (const std::optional<uint32> row = view.FindFile(MountPath); row.has_value() && view.GetFile(*row, file))
			{
				contentHash = file.ContentHash;
			}
		}
		return contentHash;
	};
	std::unordered_set<uint64> open;
	for (const assets::CDataDocument* document : Documents.GetDocuments())
	{
		const assets::SAssetId64 id = assets::MakeAssetId64(assets::SAssetId { document->GetId().Guid, 0u });
		open.insert(id.Value);
		SImpl::STransientDocument& state = s.TransientDocuments[id.Value];
		const bool bMoved = document->GetRevision() != state.Revision;
		state.Revision = document->GetRevision();
		bool bBuild = bAll ? document->IsDirty() || state.bBuilt : bMoved && (document->IsDirty() || state.bBuilt);
		hash::SContentHash fileHash;
		if (bBuild || (document->IsDirty() && state.bBuilt && bRegistryMoved))
		{
			fileHash = fileHashOf(document->GetMountPath());
			bBuild = bBuild || fileHash != state.FileHash;
		}
		if (!bBuild)
		{
			continue;
		}
		state.bBuilt = true;
		state.FileHash = fileHash;
		s.BuildService->RunTransient(id, document->TakeSnapshot(), ++s.TransientRevision);
	}
	// Closed documents are forgotten: the editor closes only clean ones, whose last build (if any) was their file's tree.
	std::erase_if(s.TransientDocuments, [&] (const auto& Entry) { return !open.contains(Entry.first); });
#else
	(void)Documents;
	(void)bAll;
#endif
}
}
