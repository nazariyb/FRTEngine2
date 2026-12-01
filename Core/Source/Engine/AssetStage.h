#pragma once

#include <filesystem>
#include <memory>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Targets.h"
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
class CMaterialBridge;
class CMountTable;
class CStreamableManager;
class ICatalog;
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

inline constexpr EAssetStageMode DefaultAssetStageMode = FRT_WITH_DEV_TOOLS ? EAssetStageMode::Dev : EAssetStageMode::Cooked;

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
	// False: the registry starts cold, as if no snapshot existed (tests).
	bool bLoadSnapshots = true;

	// ---- Cooked ----
	// The cook's Content/ directory (AssetRegistry.bin and Chunks/); empty: <executable's directory>/Content.
	std::filesystem::path CookedContentDir;
};

// What the stage's loads and builds come to, for the hosts' "[module] reload: ..." line (decision 27).
struct SAssetStageFigures
{
	uint32 Resident = 0u;   // slots Ready or Cached
	uint64 Builds = 0u;     // builder runs since the stage started (dev)
	uint64 Reads = 0u;      // I/O groups issued since the stage started
};

/**
 * The asset stage (AssetManager-Design §8.1 steps 6-7; M6 decisions 6, 35, 38, 39, 50, 52; piece K6): the one owner of the
 * asset runtime. CEngine holds one; its DDC, file watcher and mount table stay CEngine's (the shader cache and input actions
 * use them too) and are lent to the stage.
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
 *   the CpuData pool handed to the data types (SetDataTypesPool) and watching the memory pool's high-water mark, the
 *   material bridge (Assets/Types/MaterialType.h; M7 decision 4), installed with SetMaterialBridge after remembering the
 *   bridge installed before it (a texture the asset decides is its id, which the GPU scene claims: M8 decision 11), and
 *   the [Assets] keys: CpuDataBudgetMB (512), FinalizeBudgetMs (2), SoftCacheMinFrames (120), SyncLoadPolicy (Count |
 *   Fail), GpuDecompression (Off | Auto; Off until M12), IoStagingMB (128), and M8 decision 35's UploadBudgetMB (96),
 *   DeterministicGpuBudgetMB (2048) and GpuTextureShare (0.7), which SStreamableDesc::Gpu carries to the renderer's
 *   GpuTextures pool; a host with a GPU pool (not Headless) warns once when IoStagingMB is below 16. It logs `[assets]
 *   stage: backend=<name> target=<T> source=ddc|loose`.
 *
 * Pump(Frame), once per frame from CEngine::BeginFrame after input and the worker completions: the manager's full Pump,
 * whose step 2 ticks the catalog (the registry's commits) and the build service - nothing else pumps the registry - and,
 * once a host's first BuildWorld ran (NoteWorldBuilt), the `[assets] idle at frame` line the first time all is idle.
 *
 * Exit (decision 6). UnloadGameModuleForExit first (in dev, while the renderer still has the GpuTextures pool installed,
 * M8 decision 31's `[assets] textures: claimed <c> (distinct), published <p> (distinct), replaced <r>, failed <f>,
 * issue-order breaks <o>, claim-order breaks <k>, uploaded <u> MiB, peak staging <s> MiB` from ITexturePool::GetStats;
 * CEngine has had the GPU scene drop its claims already): the build service and the registry quiesce (the registry writes its
 * exit snapshot while the game's types are still bound), the leak report of the refs still held then (the Module set
 * cleared first, as the barrier would, and the Global set, as ShutDown does: M7 decision 6), then the module unloads
 * through the full barrier, whose ReleaseImage destroys
 * every game payload with the old code; `[assets] exit: released <n> game payloads, <m> leaked`. Nothing is destroyed and
 * Pump keeps running engine-only work. ShutDown last, after the renderer detached (decision 50), once: the build
 * service and the registry quiesced when no UnloadGameModuleForExit did (the drain would bury their work in flight),
 * the sets cleared, the leak report, the dispatcher's DrainForBarrier, the pool's CancelAllAndDrain, every remaining
 * slot unloaded through its type (in Release the only release of game payloads, which prints the exit line), the material
 * bridge put back to the one installed before StartUp (null outside tests) and destroyed (its live materials stay valid
 * for whoever still holds them), the data types' pool and table placeholders released, then the asset manager, the
 * streamable manager, the build service (after M7 decision 31's exit lines in dev: `[assets] ddc verify: <n> checked, <m>
 * differed (BUILD002)` when [Ddc] Verify is above 0, and always `[assets] builds: <b> run, <d> ddc hits, <s> state hits
 * (<m> main thread), <a> state appends, <i> images decoded`, from its counters - the state hits on the main thread and on
 * workers together, then the main thread's fast path alone - and the texture kernel's process-wide decode count, M8
 * decision 31), the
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
	// The engine-owned Global set (§10.5; not game-visible): what the engine holds for its life - from M7 the material
	// façade's materials (M7 decisions 6, 48). ShutDown and the exit barrier clear it before their leak reports. Asserted:
	// between a successful StartUp and ShutDown.
	[[nodiscard]] assets::CLoadSet& GetGlobalAssets () const;
	// The stage's material bridge (M7 decision 4), installed from StartUp to ShutDown: what CEngine attaches the material
	// façade with (decision 48). Null before StartUp made it and after ShutDown.
	[[nodiscard]] assets::CMaterialBridge* GetMaterialBridge () const noexcept;
	[[nodiscard]] EAssetStageMode GetMode () const noexcept;

	// ---- Engine operations (CStreamableManager::CEngineAccess, which only the stage, the renderer and tests reach) ----
	// After every CGameModule::Load of Module: when it loaded, the manager's resume and the dirty-documents hook (decision
	// 25); when it did not, nothing - the release listener already resumed with no module loaded, so the slots of the
	// released types stay Unbound without a LOAD001 blaming their types, and no transient build runs over released types.
	void OnModuleLoaded (const CGameModule& Module);
	// [Automation] DeterministicStreaming (§8.10).
	void SetDeterministic (bool bEnabled, uint32 LatencyFrames = 0u);
	// Decision 25: re-runs the transient build of every dirty document after a module load (the editor's:
	// UpdateTransientBuilds with bAll).
	void SetDirtyDocumentsHook (TUniqueFunction<void ()> Hook);
	[[nodiscard]] SAssetStageFigures GetFigures () const;

	// ---- The hosts' services (decisions 25, 27, 52; the stable log lines of piece K6) ----
	/**
	 * What a host calls before its first BuildWorld (decision 52; §5.4: game code never sees "unknown"): the manager's
	 * PumpUntil(IsInitialScanComplete), the one wait, which drives the registry's commits, with the progress lines
	 * CAssetRegistry::WaitBeforeBuildWorld printed while it lasts (`[assets] waiting for the initial scan of <n> mount(s)`,
	 * then about once a second `[assets] initial scan: <listed> files listed, <analyzed> analyzed so far`), then
	 * `[assets] initial scan: <files> files, <records> records, <ms> ms; BuildWorld waited <ms> ms (analyzed <a>, hashed
	 * <h>)`. A quiesced registry's scan never completes: no wait then. Without a project registry (cooked mode, no project,
	 * [Assets] Registry=0) it logs nothing and returns 0. Returns the milliseconds waited.
	 */
	double WaitBeforeBuildWorld ();
	/**
	 * The host's first BuildWorld ran: the first Pump after it, from the second on (the renderer's first frame after
	 * BuildWorld, which claims the world's textures, comes after the first), in which the asset manager is idle
	 * (CAssetManager::IsIdle, every registered pool included) logs, once, `[assets] idle at frame <f>: loaded <n> (data <d>,
	 * raw <r>, material <a>, texture <t>), failed <m>, sync loads <k>` - n the distinct assets published since StartUp
	 * (fonts that dropped to the soft cache count), d of them data
	 * assets and tables, r raw files, a materials (M7: the material façade's, loaded through the manager), t textures (M8:
	 * the GPU scene's claims); m the loads failed (FailedTotal), k the synchronous loads outside a loading phase
	 * (SyncLoadsInGameplay).
	 */
	void NoteWorldBuilt ();
	// Decision 27's line around a host's module reload: `[module] reload: resident <a> -> <b>, builds <n>, reads <m>`, a
	// from Before (GetFigures before the reload path began), the rest from now.
	void LogModuleReload (const SAssetStageFigures& Before) const;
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
	std::unique_ptr<SImpl> Impl;
};
}
