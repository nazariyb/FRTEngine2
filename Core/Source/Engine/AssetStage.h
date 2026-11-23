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
class CFileWatcherService;
class CIoDispatcher;
class CLoadSet;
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

	// ---- Dev ----
	std::shared_ptr<const assets::CMountTable> Mounts;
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
 *   the CpuData pool handed to the data types (SetDataTypesPool) and watching the memory pool's high-water mark, and the
 *   [Assets] keys: CpuDataBudgetMB (512), FinalizeBudgetMs (2), SoftCacheMinFrames (120), SyncLoadPolicy (Count | Fail),
 *   GpuDecompression (Auto | Off), IoStagingMB (128). It logs `[assets] stage: backend=<name> target=<T> source=ddc|loose`.
 *
 * Pump(Frame), once per frame from CEngine::BeginFrame after input and the worker completions: the manager's full Pump,
 * whose step 2 ticks the catalog (the registry's commits) and the build service - nothing else pumps the registry.
 *
 * Exit (decision 6). UnloadGameModuleForExit first: the build service and the registry quiesce (the registry writes its
 * exit snapshot while the game's types are still bound), the leak report of the refs still held then (the Module set
 * cleared first, as the barrier would), then the module unloads through the full barrier, whose ReleaseImage destroys
 * every game payload with the old code; `[assets] exit: released <n> game payloads, <m> leaked`. Nothing is destroyed and
 * Pump keeps running engine-only work. ShutDown last, after the renderer detached (decision 50), once: the build
 * service and the registry quiesced when no UnloadGameModuleForExit did (the drain would bury their work in flight),
 * the sets cleared, the leak report, the dispatcher's DrainForBarrier, the pool's CancelAllAndDrain, every remaining
 * slot unloaded through its type (in Release the only release of game payloads, which prints the exit line), the data
 * types' pool and table placeholders released, then the asset manager, the streamable manager, the build service, the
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
	[[nodiscard]] EAssetStageMode GetMode () const noexcept;

	// ---- Engine operations (CStreamableManager::CEngineAccess, which only the stage, the renderer and tests reach) ----
	// After every CGameModule::Load of Module: when it loaded, the manager's resume and the dirty-documents hook (decision
	// 25); when it did not, nothing - the release listener already resumed with no module loaded, so the slots of the
	// released types stay Unbound without a LOAD001 blaming their types, and no transient build runs over released types.
	void OnModuleLoaded (const CGameModule& Module);
	// [Automation] DeterministicStreaming (§8.10).
	void SetDeterministic (bool bEnabled, uint32 LatencyFrames = 0u);
	// Decision 25: re-runs the transient build of every dirty document after a module load.
	void SetDirtyDocumentsHook (TUniqueFunction<void ()> Hook);
	[[nodiscard]] SAssetStageFigures GetFigures () const;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
