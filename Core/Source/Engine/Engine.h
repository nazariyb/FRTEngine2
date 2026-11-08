#pragma once

#include <filesystem>
#include <memory>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Timer.h"
#include "Config/Config.h"
#include "Containers/String.h"
#include "Graphics/Render/RenderCommonTypes.h"
#include "Graphics/Render/RenderView.h"
#include "Input/InputActionLibrary.h"
#include "Input/InputSystem.h"
#include "Memory/MemoryPool.h"
#include "Platform/ModuleRelease.h"
#include "User/UserSettings.h"


namespace frt
{
class CGameModule;
class CImGuiLayer;
class CWindow;
}

namespace frt::assets
{
class CAssetRegistry;
class CDerivedDataCache;
class CFileWatcherService;
class CMountTable;
class CVcsProviderSet;
struct SLifecycleDesc;
}

namespace frt::graphics
{
class CMaterialLibrary;
class CRenderer;
}

namespace frt::jobs
{
class CWorkerPool;
}

namespace frt::platform
{
class CExclusiveFileLock;
}


namespace frt
{
struct SEngineDesc
{
	FString WindowTitle = "FRTEngine";
	// ImGui layout file. Empty: imgui.ini in the working directory (the project directory).
	std::filesystem::path UiIniPath;
	// Start with the window maximized instead of at the configured resolution.
	bool bMaximizeWindow = false;
	// The user's display settings may ask for DXGI exclusive fullscreen; false opens windowed
	// instead (tools: exclusive mode minimises on every focus change).
	bool bAllowExclusiveFullscreen = true;
	// A tool host (AssetTool), which runs no frame: StartUp brings up components, config (+ command
	// line, user settings), memory and the worker pool - the first steps, in the one order every host
	// shares - and nothing after them: no derived-data cache (a tool opens the store it is pointed at,
	// and must not create one to look), clock, window, renderer, materials or UI. It prints nothing on
	// standard output, which is the tool's (a --json stream). The frame calls and the services those
	// steps would have made are not for it.
	bool bToolHost = false;
	// This host is the project's writer (design §4.7, §5.9; assets::ClaimAssetOwnership): StartUp takes
	// <project>/Local/Assets/Owner.lock and, holding it, lets the registry write its snapshot, journal, Rules.cache
	// and ProjectId. Only the editor sets it, when it opens a project; [Assets] ReadOnly=1 (every scripted run but the
	// smoke test's file edits on a scratch copy, CAutomation::IsScratchEditRun) skips the attempt. While another process
	// holds the lock StartUp fails, naming it (GetStartUpError), unless the project's Safety.GuestProcesses makes this
	// host a read-only guest, which writes nothing and says so in its title.
	// The writer's registry repairs metas (its lifecycle, assets::SLifecycleDesc, through each mount's VCS provider); every
	// other host's only reports. Engine-owner mode (a project inside the engine checkout, or [Assets] EngineWritable=1):
	// the writer takes the engine's lock best-effort as well (assets::ClaimsEngineOwnership), and with it the registry
	// repairs /Engine's metas (SAssetRegistryDesc::bEngineMetasWritable); without it /Engine stays read-only and one line
	// says who holds it. An operation a previous run left unfinished is rolled forward before the first scan; a root whose
	// journal still holds one is logged.
	bool bAssetWriter = false;
	// The game module StartUp loads (design §6.1 "Module start-up and release"; CGameModule::Load): after the worker
	// pool and before the asset stage, so its reflected types are registered before anything is scanned, and a tool host
	// has them too. Empty: none (the project manager; AssetTool with --engine), unless bConfiguredGameModule asks for the
	// one the config names. A module that does not load does not fail StartUp (GetGameModuleError says why): the asset
	// stage then starts schema-free.
	FString GameModule;
	// Load the module the config names instead of GameModule (CGameModule::GetConfiguredName: [Game] Module, else the
	// project's), read once the config is loaded.
	bool bConfiguredGameModule = false;
};

/**
 * The module-release barrier's adapter for Core's process-wide registries (design §6.1, §6.7; Platform/ModuleRelease.h),
 * which know nothing of Engine/: in ReleaseModule the CPU profiler collects its pending scopes first
 * (CCpuProfiler::CollectPending: names still readable), then the type registry and the component registry release the
 * image's entries (CTypeRegistry::ReleaseModule, CComponentRegistry::ReleaseModule); in Verify (Debug) the type
 * registry asserts it keeps no pointer into the image; in AfterUnload the profiler collects what the unload itself
 * recorded (CCpuProfiler::ReleaseModule: scopes of DLL_PROCESS_DETACH, named without reading their names).
 *
 * CEngine::StartUp adds one before it loads the game module and ShutDown removes it after the unload; a test that loads
 * a module without an engine makes its own. It adds itself when constructed (Add fails only when the listener list is
 * full, which asserts) and removes itself when destroyed. Main thread.
 */
class FRT_CORE_API CCoreModuleReleaseListener final : public platform::IModuleReleaseListener
{
public:
	CCoreModuleReleaseListener ();
	~CCoreModuleReleaseListener () override;

	void OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& Image) override;
};

/**
 * Holds a module release at Gate until the asset registry has no work in flight that the barrier's pool drain would lose
 * (design §6.7). The registry's snapshot load, its mount scans and its repairs' runs are pool work no cancel group reaches,
 * whose completions alone bring its in-flight state back down: a drain that dropped them (CWorkerPool::CancelAllAndDrain
 * destroys completions unrun) would leave that state up for good, and the registry's next wait - ShutDown, Flush - would
 * never return. So at Gate this pumps the registry as a frame does (pool completions, CAssetRegistry::Pump) until it is
 * idle and its repairs run nothing; the drain then finds none of its work. That is the registry's own release until it
 * is a module-release listener whose pool work survives a drain (M5 F5).
 *
 * CEngine::StartUp adds one beside its CCoreModuleReleaseListener and points it at the registry it starts;
 * EndAssetRegistry points it at none. A game-module reload (CEngine::ReloadGameModule) waits here; ShutDown and the
 * editor's project-manager path end the registry before they unload the module (its ShutDown cancels what it can and
 * waits only for the rest), so the gate finds no registry there. It adds itself when constructed and removes itself
 * when destroyed. Main thread, the registry's owner.
 */
class FRT_CORE_API CAssetRegistryReleaseGate final : public platform::IModuleReleaseListener
{
public:
	explicit CAssetRegistryReleaseGate (jobs::CWorkerPool& InPool);
	~CAssetRegistryReleaseGate () override;

	// The registry to wait for at Gate; null: none.
	void SetRegistry (assets::CAssetRegistry* InRegistry) noexcept { Registry = InRegistry; }

	void OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& Image) override;

private:
	jobs::CWorkerPool& Pool;
	assets::CAssetRegistry* Registry = nullptr;
};

// One view to render this frame and the camera to render it from.
struct SViewToRender
{
	graphics::CRenderView* View = nullptr;
	graphics::SCameraView Camera;
};

/**
 * The engine's services and the frame they share, for the hosts that drive them (the runtime
 * launcher and the editor; AssetTool starts its first steps only, SEngineDesc::bToolHost).
 *
 * Owns every subsystem and brings them up and down explicitly, in dependency order (Gregory,
 * GEA "Subsystem Start-Up and Shut-Down") - never through static construction order:
 *   StartUp:  components, Core's reflected types, config (+ command line, user settings), memory,
 *             worker pool, the game module (loaded, its types registered) and the types finalized,
 *             derived-data cache, file watcher, mounts and asset registry (dev builds), clock, window,
 *             renderer, input actions, UI; a tool host stops once the types are finalized
 *             (SEngineDesc::bToolHost).
 *   ShutDown: the asset registry, then the game module (its release barrier, design §6.7), then
 *             the exact reverse, after the GPU is idle.
 * It owns the game module (design §6.1): hosts take it from GetGameModule and reload it through
 * ReloadGameModule, but games, worlds and the loop stay theirs.
 * Headless builds skip the window, renderer and UI, and resolve materials through a library
 * of their own; the class layout is the same either way.
 *
 * It knows nothing about worlds, game instances or play sessions: those belong to the hosts, which own
 * their loop (Muratori: the platform layer calls the game as a service). What has to happen in
 * a precise order lives in the frame calls instead, once:
 *
 *   while (Engine.PumpMessages())
 *   {
 *       const float Dt = Engine.BeginFrame();   // clock, input, GPU frame slot, UI frame
 *       ... UI, simulation, extraction (host) ...
 *       Engine.RenderFrame(Views);              // record, submit, present
 *   }
 */
class FRT_CORE_API CEngine
{
public:
	CEngine ();
	~CEngine ();
	CEngine (const CEngine&) = delete;
	CEngine& operator= (const CEngine&) = delete;

	bool StartUp (const SEngineDesc& Desc);
	void ShutDown ();
	// Why StartUp returned false, as a host shows it to a person (a second writer of the project: who owns it, and the
	// ways on); empty for a failure already reported where it happened.
	const FString& GetStartUpError () const { return StartUpError; }
	// The MIG001 of the opened project when StartUp found it behind the engine's content migrations (design §14.8,
	// assets::FindMigrationGap) while the gate is on (assets::IsMigrationGateOn; on by default): the project runs
	// read-only, as with [Assets] ReadOnly=1 (no metas or registry files), and the log and an asset writer's window
	// title say so. The interactive editor shows it in a dialog that offers the project manager's migration; scripted
	// runs, headless hosts and the launcher only log it. Empty otherwise.
	const FString& GetMigrationNotice () const { return MigrationNotice; }
	// That MIG001 is a Schemas/Migrations.yml a newer engine wrote: the project is ahead of this engine, not behind it,
	// so the editor offers no migration (none could read the file) and says to open it with that engine.
	bool IsMigrationNoticeOfNewerEngine () const { return bMigrationNoticeOfNewerEngine; }

	// ---- frame ----
	// Dispatches every pending OS message. False once the application should quit.
	bool PumpMessages ();
	// Ticks the real-time clock, updates input, pumps the file watcher (dev builds), runs the worker
	// completions that have arrived, waits
	// for this frame's GPU slot and opens the UI frame. Returns the real time elapsed since the
	// previous frame, in seconds.
	float BeginFrame ();
	// Records the views, then the UI over them, submits and presents. With no back buffer to
	// present to (minimised), only closes the UI frame.
	void RenderFrame (std::span<const SViewToRender> Views);
	void RequestQuit (int ExitCode = 0);
	int GetExitCode () const { return ExitCode; }
	uint64 GetFrameIndex () const { return FrameIndex; }

	// ---- services ----
	config::CConfig& GetConfig () { return Config; }
	SUserSettings& GetUserSettings () { return UserSettings; }
	const graphics::SDisplayOptions& GetDisplayOptions () const { return DisplayOptions; }
	CTimer& GetClock () { return *Clock; }
	input::CInputSystem& GetInput () { return Input; }
	input::CInputActionLibrary& GetInputActions () { return InputActions; }
	// The engine's worker threads (Jobs/WorkerPool.h), owned by the main thread: BeginFrame pumps
	// their completions. Headless too. Valid from StartUp to ShutDown.
	jobs::CWorkerPool& GetWorkerPool () { return *WorkerPool; }
	// The machine's derived-data cache (Assets/DerivedDataCache.h; FRT_DDC_DIR, else [DerivedDataCache]
	// Path=, else the per-user data directory), which the renderer's shader cache reads and fills. Null
	// in Release, which builds nothing at run time, in headless builds, which have no shaders, and when
	// the store could not be opened (said once at start-up; everything is then built as if it were
	// empty). Valid from StartUp to ShutDown.
	assets::CDerivedDataCache* GetDerivedDataCache () { return DerivedData.get(); }
	// The one file watcher (Assets/FileWatcherService.h): what reloads materials, input actions, shaders
	// and the editor's INI files subscribes to, instead of polling. BeginFrame pumps it, so callbacks run
	// on the main thread during BeginFrame (before the input actions are evaluated). In Debug and
	// Development, headless too, and never null there - [Assets] Watch=0 keeps it from watching
	// anything (CFileWatcherService::SetEnabled). Null in Release, which reloads nothing, and in tool
	// hosts. Valid from StartUp until ShutDown destroys it, right after the renderer: subscribers
	// destroyed later (CEngine's own members, the hosts' objects) unsubscribe before ShutDown or just
	// drop their handles.
	assets::CFileWatcherService* GetFileWatcher () { return FileWatcher.get(); }
	// The asset registry (Assets/AssetRegistry.h): the project's mounts scanned, analyzed and kept current through the
	// file watcher; its lifecycle writes metas for the writer. Started in StartUp (its scan overlaps the window and
	// renderer coming up) and pumped in BeginFrame right after the worker completions; hosts wait for its initial scan
	// before their first BuildWorld (CAssetRegistry::WaitBeforeBuildWorld). In Debug and Development with a project, headless too; null
	// in Release, in tool hosts (AssetTool builds its own), without a project (the project manager) and with
	// [Assets] Registry=0. Never reachable from game code. Valid from StartUp until ShutDown, which ends it before
	// the file watcher and the worker pool.
	assets::CAssetRegistry* GetAssetRegistry () { return AssetRegistry.get(); }
	// Ends the asset registry now, as ShutDown would (its exit snapshot written), and lets the project's writer lock go:
	// for a host that keeps running without the project, such as the editor falling back to the project manager, whose
	// "Build and Open" starts another editor of the same project that must take the lock. GetAssetRegistry is null
	// afterwards. Called before the game module's unload (ShutDown does), the registry's pool work in flight is waited
	// for or cancelled by the registry itself, never lost in the barrier's drain.
	void EndAssetRegistry ();
	// The renderer's library, or a standalone one when headless.
	graphics::CMaterialLibrary& GetMaterials ();

	// The game module (SEngineDesc::GameModule): loaded or not, from StartUp to ShutDown; it never changes owner (design
	// §6.1). Hosts create game instances from it (CGameModule::CreateGame) and poll it for a newer build.
	CGameModule& GetGameModule () { return *GameModule; }
	const CGameModule& GetGameModule () const { return *GameModule; }
	// Why the game module StartUp (or the last ReloadGameModule) asked for did not load, in one line; empty when it
	// loaded or none was asked for.
	const FString& GetGameModuleError () const;
	// Loads the game module again (CGameModule::Load of its name): the release barrier, then the new build, its types
	// registered and finalized, and every module-release listener told which types changed. Precondition: the host has
	// destroyed everything holding the module's code - game instances, the worlds they populated, play sessions. Returns
	// whether the module loaded; false also when none was ever asked for. The barrier's Gate waits for the asset
	// registry's work in flight first (CAssetRegistryReleaseGate).
	bool ReloadGameModule ();

	// Window, renderer and UI: null when headless.
	bool HasGraphics () const { return Graphics != nullptr; }
	CWindow* GetWindow ();
	graphics::CRenderer* GetRenderer ();
	CImGuiLayer* GetUi ();

	// Applies UserSettings.DisplaySettings to the window and swap chain (the DisplaySettings
	// panel's Apply), and saves them.
	void ApplyDisplaySettings ();

private:
	void OnWindowResize ();
	void OnLoseFocus ();
	void OnMinimize ();
	void OnRestoreFromMinimize ();
	bool IsExclusiveFullscreen () const;

	SEngineDesc Desc;
	FString StartUpError;
	FString GameModuleError;   // why no module was asked for when one was (GetGameModuleError reads the module's first)
	FString MigrationNotice;
	bool bMigrationNoticeOfNewerEngine = false;
	bool bStarted = false;
	bool bQuitRequested = false;
	int ExitCode = 0;
	uint64 FrameIndex = 0u;

	// Declaration order is destruction order in reverse: the pool outlives everything that
	// allocates from it. Config and user settings depend only on the standard library.
	config::CConfig Config;
	SUserSettings UserSettings;
	memory::CMemoryPool MemoryPool;
	// Started after the memory pool and before the renderer (whose texture streaming submits to it),
	// stopped after the renderer.
	std::unique_ptr<jobs::CWorkerPool> WorkerPool;
	// The registries' release adapter, the asset registry's gate and the game module (design §6.1): created after the
	// worker pool, whose drain the module's barrier runs; the module is unloaded in ShutDown right after the asset
	// registry ends, the listeners removed right after it.
	std::unique_ptr<CCoreModuleReleaseListener> CoreReleaseListener;
	std::unique_ptr<CAssetRegistryReleaseGate> AssetReleaseGate;
	std::unique_ptr<CGameModule> GameModule;
	// Opened after the worker pool, closed after it: work in flight may still read or fill it until
	// the pool's drain. A member in every build, so the layout does not depend on FRT_WITH_DEV_TOOLS
	// or FRT_HEADLESS.
	std::unique_ptr<assets::CDerivedDataCache> DerivedData;
	// Dev builds only, created after the derived-data cache; destroyed in ShutDown after the renderer
	// (whose libraries subscribe) and before the worker pool. A member in every build, like DerivedData.
	std::unique_ptr<assets::CFileWatcherService> FileWatcher;
	// Dev builds: the process's mounts (installed for paths::ToMountPath while the engine runs), the project's writer
	// lock when this host holds it (SEngineDesc::bAssetWriter) and the engine's in engine-owner mode, and the registry,
	// ended in ShutDown before the file watcher it subscribes to. Members in every build, like FileWatcher.
	std::shared_ptr<const assets::CMountTable> MountTable;
	std::unique_ptr<platform::CExclusiveFileLock> AssetOwnerLock;
	std::unique_ptr<platform::CExclusiveFileLock> EngineOwnerLock;
	// The registry's lifecycle (SAssetRegistryDesc::Lifecycle) and the writer's VCS providers, which it points into: both
	// outlive it (EndAssetRegistry).
	std::unique_ptr<assets::SLifecycleDesc> AssetLifecycle;
	std::unique_ptr<assets::CVcsProviderSet> VcsProviders;
	std::unique_ptr<assets::CAssetRegistry> AssetRegistry;
	std::unique_ptr<CTimer> Clock;
	// Window, renderer, UI. One opaque block defined in Engine.cpp: headless builds compile none
	// of them, yet the class layout must not depend on FRT_HEADLESS.
	struct SGraphics;
	std::unique_ptr<SGraphics> Graphics;
	std::unique_ptr<graphics::CMaterialLibrary> HeadlessMaterials;
	graphics::SDisplayOptions DisplayOptions;
	input::CInputSystem Input;
	input::CInputActionLibrary InputActions;
};
}
