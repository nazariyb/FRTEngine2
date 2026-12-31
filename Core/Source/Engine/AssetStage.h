#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <source_location>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Targets.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Tools/ExternalTools.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "Functional/UniqueFunction.h"


namespace frt
{
class CGameModule;
}


namespace frt::config
{
class CConfig;
}


namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::memory
{
class CMemoryPool;
}


namespace frt::platform
{
class IIoBackend;
}


namespace frt::assets
{
class CAssetManager;
class CAssetRegistry;
class CBuildService;
class CCookedRegistry;
class CDerivedDataCache;
class CDocumentSet;
class CFileWatcherService;
class CIoDispatcher;
class CLoadSet;
class CMountTable;
class CStreamableManager;
class ICatalog;
struct SAssetOp;
#if FRT_WITH_DEV_TOOLS
class AssetCommands_T;
class CodeUses_T;
class VcsStatusTable_T;
struct AssetCommandsDesc_D;
#endif
}


namespace frt
{
// Where the stage's data comes from: the dev pipeline (the registry, the build service and the DDC's values) or a loose
// cook (the cooked registry and its chunks). Release builds have only Cooked; a Development Core-Test runs both.
enum class EAssetStageMode : uint8
{
	Dev,
	Cooked,
};

inline constexpr EAssetStageMode DefaultAssetStageMode =
	FRT_WITH_DEV_TOOLS ? EAssetStageMode::Dev : EAssetStageMode::Cooked;


/**
 * What CAssetStage::StartUp builds the stage over (CEngine fills it from its own services and the paths; Core-Test from a
 * scratch tree). Config, Pool and - in dev - Mounts are required and outlive the stage, as do Watcher, Ddc, MemoryPool and
 * Backend when given.
 */
struct SAssetStageDesc
{
	EAssetStageMode Mode = DefaultAssetStageMode;
	// The [Assets] keys (decision 38) are read from it once; the MIG001 gate sets [Assets] ReadOnly=1 on it as an override.
	config::CConfig* Config = nullptr;
	jobs::CWorkerPool* Pool = nullptr;
	// The engine's primary pool, whose high-water mark trims the CpuData pool's soft cache (§8.7); null: no watch (tests).
	memory::CMemoryPool* MemoryPool = nullptr;
	// The owner of the manager and the slot table; 0: the calling thread.
	uint64 MainThreadId = 0u;
	// The backend to read through, owned by the caller (tests: CFakeIoBackend); null: the stage makes its own,
	// CreateHostIoBackend in game and editor hosts (bHostBackend) or CreateBlockingIoBackend.
	platform::IIoBackend* Backend = nullptr;
	bool bHostBackend = true;
	// The target the stage loads (a cook's must equal it).
	assets::ETarget Target = assets::GetCurrentTarget();

	// The process's mounts. Dev: required (the registry scans them). Cooked: the package's (CMountTable::ForPackage, M7
	// decision 7); null: the installed one (paths::GetMountTable).
	std::shared_ptr<const assets::CMountTable> Mounts;

	// ---- Dev ----
	assets::CFileWatcherService* Watcher = nullptr;
	// Open, or null (the build service needs one: without it nothing builds and every load fails, said once).
	assets::CDerivedDataCache* Ddc = nullptr;
	// The opened project's directory and asset salt; empty: no project (the project manager), so no project registry.
	std::filesystem::path ProjectDir;
	FString ProjectSalt;
	// SEngineDesc::bAssetWriter: this host asks to be the project's writer (only the editor).
	bool bAssetWriter = false;
	// SEngineDesc::OnFinishingAssetOp.
	std::function<void(const assets::SAssetOp* Op)> OnFinishingAssetOp;
	// False: the registry starts cold, as if no snapshot existed (tests).
	bool bLoadSnapshots = true;

	// ---- Cooked ----
	// The cook's Content/ directory (AssetRegistry.bin and Chunks/); empty: <executable's directory>/Content.
	std::filesystem::path CookedContentDir;
};


// What the stage's loads and builds come to, for the hosts' "[module] reload: ..." line (M6 decision 27; M9a decision 44's
// counters: the process's Assimp imports and the installed GpuGeometry pool's, zero where none is installed).
struct SAssetStageFigures
{
	uint32 Resident = 0u;                        // slots Ready or Cached
	uint64 Builds = 0u;                          // builder runs since the stage started (dev)
	uint64 Reads = 0u;                           // I/O groups issued since the stage started
	uint64 Imports = 0u;                         // Assimp imports in the process (assets::GetModelImportsCount)
	uint32 CookedMeshUploads = 0u;               // the pool's writes of cooked meshes' buffers
	uint32 CookedBlasBuilds = 0u;                // the pool's BLAS builds over cooked meshes
	uint32 TransientMeshes = 0u;                 // the transient meshes the pool gave a GPU use
	std::vector<assets::HAsset> ResidentSlots;   // the Ready or Cached slots ("slots revived" counts those resident again)
};


/**
 * The asset stage (AssetManager-Design §8.1 steps 6-7; M6 decisions 6, 35, 38, 39, 50, 52; piece K6): the one owner of the
 * asset runtime. CEngine holds one; its DDC, file watcher and mount table stay CEngine's (the shader cache and
 * the shader programs use them too) and are lent to the stage.
 *
 * StartUp, in decision 39's order, after the game module and FinalizeRegistrations:
 *   dev (Development-Headless included, decision 35):
 *     the asset registry - the project's (the writer lock, the MIG001 gate, the meta lifecycle and the VCS providers, as
 *     CEngine had them), or, where no project registry runs (no project, [Assets] Registry=0), a read-only Engine-owner
 *     registry over /Engine alone, private to the stage (no lock, no file written; GetAssetRegistry stays null), so the
 *     engine's fonts resolve one way in every dev host (decision 52);
 *   cooked (Release): CCookedRegistry::Mount of the cook's Content/; a missing or refused registry fails StartUp with a
 *     message naming `FRT.bat package` or the LOAD005;
 *   then the I/O backend, the dispatcher over CDdcChunkSource (dev) or CLooseChunkSource (cooked), the build service (dev,
 *   CreateBuildService), the slot table (and, cooked, every record's slot at its record index, §8.2), the streamable
 *   manager over CRegistryCatalog or the cooked registry with the stage's Global and Module sets, CAssetManager over both,
 *   the CpuData pool handed to the data types (SetDataTypesPool) and watching the memory pool's high-water mark, and the
 *   [Assets] keys: CpuDataBudgetMB (512), FinalizeBudgetMs (2), SoftCacheMinFrames (120), SyncLoadPolicy (Count |
 *   Fail), GpuDecompression (Off | Auto; Off until M12), IoStagingMB (128), M8 decision 35's UploadBudgetMB (96),
 *   DeterministicGpuBudgetMB (2048) and GpuTextureShare (0.7), and M9b decision 16's BlasBuildsPerFrame (16; 0 unlimited),
 *   which SStreamableDesc::Gpu carries to the renderer's GpuTextures and GpuGeometry pools; a host with a GPU pool (not
 *   Headless) warns once when IoStagingMB is below 16. It logs `[assets]
 *   stage: backend=<name> target=<T> source=ddc|loose`.
 *
 * Pump(Frame), once per frame from CEngine::BeginFrame after input and the worker completions: the manager's full Pump,
 * whose step 2 ticks the catalog (the registry's commits) and the build service - nothing else pumps the registry - and,
 * once a host's first BuildWorld ran (NoteWorldBuilt), the `[assets] idle at frame` line the first time all is idle.
 *
 * Commands (dev; the editor's, StartAssetCommands). The runner of the asset commands (Assets/Meta/AssetCommandRunner.h) and
 * the two tables beside the registry, version control's status (Assets/Vcs/VcsStatusTable.h) and what the source code names
 * (Assets/Meta/CodeUses.h). They are pumped after the catalog's commits and the build service, the runner last. The file
 * watcher's settled batches reach them through the registry (CAssetRegistry::SetBatchHooks): those of a mount's content ask
 * for the status again, those of the source folders go to the code's uses. All three end before the build service, the
 * registry, the VCS providers and the pool do: at StopAssetCommands, or first thing at the exit.
 *
 * External tools (dev; M9c decisions 17, 30, 38, 40). StartUp configures the process's CExternalTools (Assets/Tools/
 * ExternalTools.h) before the registry starts, from the [Tools] keys (BlenderExe - Local/UserSettings.ini or
 * -Tools:BlenderExe= -, ToolIdleExitSec, ToolTimeoutSec) and the stage's DDC root, with BlenderProcesses 1 whatever the key
 * says (only AssetTool reads it); a host that meets no file of a tool importer never locates or starts the tool. Beside the
 * project's build service it runs one CPendingLabels (Assets/Pipeline/PendingLabels.h; none for the private /Engine
 * registry, which holds no DCC file): Pump ticks it after the catalog's commits. Pump also compares the tools' generation
 * (CExternalTools::GetGeneration, one integer) with the one it saw last; when it moved, the resolver asks each tool its
 * records named again, and when a tool's availability differs from what the resolver last saw (there, or at a record's
 * commit), the records of every importer that runs that tool are analyzed again (CAssetRegistry::RequestAnalyzeImporter); a
 * record that commits with the other availability's status is analyzed again by the resolver itself. The first time
 * a commit brings a record of a tool importer it logs `[assets] tools: <tool> <exe> <version>` (or `[assets] tools: <tool>
 * unavailable (IMP010): <why>`) once. The module barriers (CGameModule's drains) and ShutDown's drain end the exports in
 * flight first (CExternalTools::AbortRunning), so none holds a reload or the exit; ShutDown stops the tools after the build
 * service is gone (CExternalTools::Shutdown) and logs `[assets] tools: located <n> started <n> exports <n> retries <n> kills
 * <n>` from CExternalTools::GetCounters, which verify reads in every host (0 and 0 where no mount holds a tool's file).
 *
 * Exit (decision 6). UnloadGameModuleForExit first (in dev, while the renderer still has the GpuTextures pool installed,
 * M8 decision 31's `[assets] textures: claimed <c> (distinct), published <p> (distinct), replaced <r>, failed <f>,
 * issue-order breaks <o>, claim-order breaks <k>, uploaded <u> MiB, peak staging <s> MiB` from ITexturePool::GetStats;
 * then in every configuration M9a decision 44's `[assets] geometry: used <c> (cooked <k>, transient <t>), published <p>,
 * replaced <r>, released <l> (lru <lr>), kept <kb> MiB, uploaded <u> MiB, wait <w> ms total, <wm> ms max, blas built <b>
 * (cooked <bk>, deferred <bd>), compacted <cp>, blas <bb> MiB, imports <im>, heaps <h> (<hb> MiB placed)` (M9b decision 34
 * added lru, kept and deferred) from IGeometryPool::GetStats, zeros without a pool;
 * CEngine has had the GPU scene drop its claims already): the build service and the registry quiesce (the registry writes its
 * exit snapshot while the game's types are still bound), the leak report of the refs still held then (the Module set
 * cleared first, as the barrier would, and the Global set, as ShutDown does: M7 decision 6), then the module unloads
 * through the full barrier, whose ReleaseImage destroys
 * every game payload with the old code; `[assets] exit: released <n> game payloads, <m> leaked, cpu data charged <c> MiB`
 * (M9a decision 23: every slot's CPU bytes, CCpuDataPool::GetResidentBytes since M9b decision 9). Nothing is destroyed and
 * Pump keeps running engine-only work. ShutDown last, after the renderer detached (decision 50), once: the build
 * service and the registry quiesced when no UnloadGameModuleForExit did (the drain would bury their work in flight),
 * the sets cleared, the leak report, the dispatcher's DrainForBarrier, the pool's CancelAllAndDrain, every remaining
 * slot unloaded through its type (in Release the only release of game payloads, which prints the exit line), in every
 * configuration `[assets] sync loads: gameplay <k>, phases <n> in <ms> ms (<names>)` (the whole run's synchronous loads
 * outside a loading phase, where the idle line's `sync loads` ends at the first idle frame; then the loading phases that
 * held a request, their time and their names, from CEngineAccess::GetLoadingPhaseTotals), the data
 * types' pool and table placeholders released, then the asset manager, the
 * streamable manager, the build service (after M7 decision 31's exit lines in dev: `[assets] ddc verify: <n> checked, <m>
 * differed (BUILD002)` when [Ddc] Verify is above 0, and always `[assets] builds: <b> run, <d> ddc hits, <s> state hits
 * (<m> main thread), <a> state appends, <i> images decoded, <t> translated, <im> imports`, from its counters - the state
 * hits on the main thread and on workers together, then the main thread's fast path alone - the texture kernel's
 * process-wide decode count, M8 decision 31, and M9a decision 44's Translate runs and Assimp imports), the
 * dispatcher, the chunk source, the backend, the slot table (every exported slot function a no-op from then on), the
 * catalog and the registry (CAssetRegistry::ShutDown, no second snapshot), the VCS providers and the owner locks. The
 * build service goes before the dispatcher and the chunk source it publishes into and closes files through
 * (BuildService.h).
 *
 * Main thread throughout.
 */
class FRT_CORE_API CAssetStage
{
public:
	CAssetStage ();
	// ShutDown.
	~CAssetStage ();
	CAssetStage (const CAssetStage&) = delete;
	CAssetStage& operator= (const CAssetStage&) = delete;

	// False when the stage cannot run: a refused second writer of the project, no cooked registry, no I/O backend;
	// GetStartUpError says why. Whatever was made goes at ShutDown.
	bool StartUp (const SAssetStageDesc& Desc);
	// The full Pump of the frame (see the class comment); nothing after ShutDown.
	void Pump (uint64 Frame);
	// Decision 6's first exit step (see the class comment); idempotent.
	void UnloadGameModuleForExit (CGameModule& Module);
	// Decision 50 (see the class comment); idempotent, and safe after a StartUp that failed.
	void ShutDown ();

	[[nodiscard]] bool IsStarted () const noexcept;
	[[nodiscard]] bool IsShutDown () const noexcept;

	// ---- StartUp's results ----
	// Why StartUp returned false, as a host shows it to a person.
	[[nodiscard]] const FString& GetStartUpError () const noexcept;
	// The MIG001 of the project when the gate made it read-only (CEngine::GetMigrationNotice), and whether a newer engine
	// wrote it; empty otherwise.
	[[nodiscard]] const FString& GetMigrationNotice () const noexcept;
	[[nodiscard]] bool IsMigrationNoticeOfNewerEngine () const noexcept;
	// What the writer's window title gains: " (read-only guest)", the MIG001 notes; empty otherwise.
	[[nodiscard]] const FString& GetWindowTitleSuffix () const noexcept;

	// ---- The stage's parts (valid from StartUp to ShutDown) ----
	// The project's registry (null: Release, no project, [Assets] Registry=0, or after ShutDown); never the private /Engine one.
	[[nodiscard]] assets::CAssetRegistry* GetAssetRegistry () const noexcept;
	// The registry the catalog reads in dev - the project's or the private /Engine one; null in cooked mode.
	[[nodiscard]] assets::CAssetRegistry* GetCatalogRegistry () const noexcept;
	[[nodiscard]] assets::CCookedRegistry* GetCookedRegistry () const noexcept;
	[[nodiscard]] assets::CBuildService* GetBuildService () const noexcept;
	[[nodiscard]] assets::CIoDispatcher* GetDispatcher () const noexcept;
	[[nodiscard]] assets::CStreamableManager* GetStreamableManager () const noexcept;
	// SGameContext::Assets and ::ModuleAssets (asserted: between a successful StartUp and ShutDown).
	[[nodiscard]] assets::CAssetManager& GetAssets () const;
	[[nodiscard]] assets::CLoadSet& GetModuleAssets () const;
	// The engine-owned Global set (§10.5; not game-visible): what the engine holds for its life - the fonts and the
	// defaults. ShutDown and the exit barrier
	// clear it before their leak reports. Asserted: between a successful StartUp and ShutDown.
	[[nodiscard]] assets::CLoadSet& GetGlobalAssets () const;
	[[nodiscard]] EAssetStageMode GetMode () const noexcept;
#if FRT_WITH_DEV_TOOLS
	// What StartUp configured the process's external tools with (see the class comment); defaults before it, and in cooked mode.
	[[nodiscard]] const assets::SToolSettings& GetToolSettings () const noexcept;

	// ---- The editor's commands and tables (see the class comment) ----
	/**
	 * Makes the runner and the two tables, for a host that has open documents and a selection; one without them asks no
	 * version control and reads no source file. Of Host the caller fills Documents, Selection and OpenFile, which must stand
	 * until StopAssetCommands; the rest is the stage's own, whatever Host says. False, with nothing made, where no project's
	 * registry runs (GetAssetRegistry) and when they are there already.
	 */
	bool StartAssetCommands (const assets::AssetCommandsDesc_D& Host);
	// Waits for what they have running and drops the rest (their Quiesce). Before the host's documents and selection go;
	// idempotent. The exit does it for a host that did not.
	void StopAssetCommands ();
	// Null unless StartAssetCommands made them.
	[[nodiscard]] assets::AssetCommands_T* GetAssetCommands () const noexcept;
	[[nodiscard]] assets::VcsStatusTable_T* GetVcsStatusTable () const noexcept;
	[[nodiscard]] assets::CodeUses_T* GetCodeUses () const noexcept;
	// Whether this run edits the engine's content too (assets::IsEngineOwnerMode); false without a project's registry.
	[[nodiscard]] bool IsEngineOwnerMode () const noexcept;
	// Has the next run of this project edit the engine's content as well: [Assets] EngineWritable=1 in Config's user layer,
	// which is saved. This run goes on as it is. False: the file could not be written.
	static bool RequestEngineOwnerMode (config::CConfig& Config);
#endif

	// ---- Engine operations (CStreamableManager::CEngineAccess, which only the stage, the renderer and tests reach) ----
	// After every CGameModule::Load of Module: when it loaded, the wait for the records of the types that changed, which the
	// registry gathers again (the game's next BuildWorld may ask for them, as the first one may for those of the initial
	// scan), then the manager's resume and the dirty-documents hook (decision 25); when it did not, nothing - the release
	// listener already resumed with no module loaded, so the slots of the released types stay Unbound without a LOAD001
	// blaming their types, and no transient build runs over released types.
	void OnModuleLoaded (const CGameModule& Module);
	// [Automation] DeterministicStreaming (§8.10).
	void SetDeterministic (bool bEnabled, uint32 LatencyFrames = 0u);
	// Decision 25: re-runs the transient build of every dirty document after a module load (the editor's:
	// UpdateTransientBuilds with bAll).
	void SetDirtyDocumentsHook (TUniqueFunction<void()> Hook);
	[[nodiscard]] SAssetStageFigures GetFigures () const;

	/**
	 * The engine's door to CStreamableManager::CEngineAccess::RegisterTransient (M9a decision 34) for engine code outside the
	 * stage and the renderer - SRenderModel::FromMesh's transient meshes, models and default materials: a slot of the asset
	 * type named AssetType in Manager's type registry (its index there; its reflected type the one of the same name) over
	 * Chunks (the Header first, handed over: never written after the call) with Imports, published Now (Ready or Failed on
	 * return) - the slot of an identical registration still held when there is one (M9b decision 19). The same registration,
	 * not a second one. Where names the handle's request. An empty handle when the registry has no such type. Main thread;
	 * never inside Finalize, Unload, a pool tick or a registry callback.
	 */
	static assets::CStreamableHandle RegisterTransient (
		assets::CStreamableManager& Manager,
		const assets::SDerivedIdentity& Identity,
		FStringView AssetType,
		std::span<const assets::SAssetHeapBlock> Chunks,
		std::span<const assets::STransientImport> Imports = {},
		std::source_location Where = std::source_location::current());

	// ---- The hosts' services (decisions 25, 27, 52; the stable log lines of piece K6) ----
	/**
	 * What a host calls before its first BuildWorld (decision 52; §5.4: game code never sees "unknown"): the manager's
	 * PumpUntil(IsInitialScanComplete), the one wait, which drives the registry's commits, with the progress lines
	 * CAssetRegistry::WaitBeforeBuildWorld printed while it lasts (`[assets] waiting for the initial scan of <n> mount(s)`,
	 * then about once a second `[assets] initial scan: <listed> files listed, <analyzed> analyzed so far`), then for every
	 * record's computed tags (CAssetRegistry::WaitUntilSettled: queries of the game read them), then
	 * `[assets] initial scan: <files> files, <records> records, <ms> ms; BuildWorld waited <ms> ms (analyzed <a>, hashed
	 * <h>)`. A quiesced registry's scan never completes: no wait then. Without a project registry (cooked mode, no project,
	 * [Assets] Registry=0) it logs nothing and returns 0. Returns the milliseconds of both waits.
	 */
	double WaitBeforeBuildWorld ();
	/**
	 * The host's first BuildWorld ran: the first Pump after it, from the second on (the renderer's first frame after
	 * BuildWorld, which claims the world's textures, comes after the first), in which the asset manager is idle
	 * (CAssetManager::IsIdle, every registered pool included) logs, once, `[assets] idle at frame <f>: loaded <n> (data <d>,
	 * raw <r>, material <a>, texture <t>, model <o>, mesh <s>), failed <m>, sync loads <k>` - n the distinct assets published
	 * since StartUp (fonts that dropped to the soft cache count) plus the transient models and meshes resident then, d of
	 * them data assets and tables, r raw files, a materials (the catalog's; a transient default material is not counted), t
	 * textures (M8: the GPU scene's claims), o models and s meshes (M9a decision 44: cooked and transient alike); m the
	 * loads failed (FailedTotal), k the synchronous loads outside a loading phase (SyncLoadsInGameplay).
	 */
	void NoteWorldBuilt ();
	/**
	 * Decision 27's line around a host's module reload, M9a decision 44's form: `[module] reload: resident <a> -> <b>, builds
	 * <n>, reads <m>, imports <i>, cooked mesh uploads <u>, cooked blas builds <bb>, transient meshes <t>, slots revived <v>,
	 * frames <f>` - a from Before (GetFigures before the world was dropped), the rest from now, each a delta from Before
	 * (slots revived: Before's resident slots resident again), Frames the rebuilt world's rendered frames so far. The hosts
	 * print it at the end of the rebuilt world's fourth rendered frame (its first CGpuScene::Update is frame 1; a compaction
	 * requested there runs at frame 4), a host without a renderer at the end of the reload's first frame.
	 */
	void LogModuleReload (const SAssetStageFigures& Before, uint32 Frames) const;
	/**
	 * Decision 44's timing for both hosts: arms that line with Before, and the first Pump that finds RenderedUpdates() at
	 * least 4 above what it answers now (the rebuilt world's fourth rendered frame done: the renderer's CGpuScene Update
	 * count) prints it with those frames; without RenderedUpdates (a host without a renderer) the next Pump prints it with
	 * frames 1. A new arm replaces one still waiting. UnloadGameModuleForExit prints one still armed with the frames rendered
	 * so far (a run that ends right after the fourth frame, before the next Pump, keeps its line; one that ends earlier shows
	 * fewer frames), while the renderer is still there; ShutDown drops one only when no exit ran.
	 */
	void ArmModuleReloadLine (const SAssetStageFigures& Before, TUniqueFunction<uint64()> RenderedUpdates);
	/**
	 * Decision 25, the editor's half: Documents' unsaved edits load as transient builds (CBuildService::RunTransient: the
	 * document's builder over a copy of its working tree, never written to the DDC or BuildState; a result publishes only
	 * if newer, and swaps into the slot in a full Pump). The editor calls it once its frame applied the documents' commands:
	 * every open document whose revision moved since the last call builds its working copy when it is dirty, or when it was
	 * built before (an undo or revert back to the file's bytes publishes the file's tree, so no edit stays on screen), and
	 * a dirty document builds again when the registry hashes its file differently from when it last built (the service
	 * dropped its unsaved build for the changed file's). bAll (the dirty-documents hook after a module load, whose barrier
	 * released the old builds' types): every dirty or once-built document builds again. Each build takes a newer revision
	 * of the stage's own, so the service never refuses one as old. Nothing without a build service (Release).
	 */
	void UpdateTransientBuilds (const assets::CDocumentSet& Documents, bool bAll = false);

	struct SImpl;

private:
	// The armed module-reload line when it is due (ArmModuleReloadLine's rule), or with whatever was rendered, bAtExit.
	void FlushModuleReloadLine (bool bAtExit);

	std::unique_ptr<SImpl> Impl;
};
}
