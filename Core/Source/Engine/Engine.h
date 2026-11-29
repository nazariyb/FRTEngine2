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
class CAssetStage;
class CGameModule;
class CImGuiLayer;
class CWindow;
}

namespace frt::assets
{
class CAssetManager;
class CAssetRegistry;
class CDerivedDataCache;
class CLoadSet;
class CFileWatcherService;
class CMountTable;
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
 * (CCpuProfiler::CollectPending: names still readable), then the type registry, in dev builds the registries of game
 * builders, importers and validators (CBuilderRegistry::ReleaseModule, ReleaseGameImporters, ReleaseDataValidators: ABI 9's
 * registrar members, M6 decision 2), and the component registry release the image's entries
 * (CTypeRegistry::ReleaseModule, CComponentRegistry::ReleaseModule); in Verify (Debug) the type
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
 *             derived-data cache and file watcher (dev builds), the mounts (resolved in dev builds, the package's in
 *             Release: M7 decision 7), the asset stage (Engine/AssetStage.h:
 *             the registry or the cooked registry, the I/O backend, the build service, the streamable and
 *             asset managers; a scripted run's in deterministic mode), clock, window, renderer (attached to
 *             the asset stage), input actions, UI (its fonts read through the asset manager); a tool host
 *             stops once the types are finalized (SEngineDesc::bToolHost).
 *   ShutDown: the asset stage's exit (UnloadGameModuleForExit: the build service and the registry
 *             quiesce, then the game module's release barrier, design §6.7), then, after the GPU is idle,
 *             the UI, the renderer (detached from the stage first) and the window, then the asset stage
 *             (ShutDownAssetStage), then the rest in reverse (M6 decisions 6, 39 and 50).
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
	// Path=, else the per-user data directory), which the renderer's shader cache and the asset stage's
	// build service read and fill (Development-Headless too, M6 decision 35). Null in Release, which
	// builds nothing at run time, in tool hosts, and when the store could not be opened (said once at
	// start-up; shaders are then built as if it were empty, data cannot build). Valid from StartUp to
	// ShutDown.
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
	// file watcher; its lifecycle writes metas for the writer. The asset stage owns it (Engine/AssetStage.h): started in
	// StartUp (its scan overlaps the window and renderer coming up) and committed by the stage's Pump in BeginFrame. In Debug
	// and Development with a project, headless too; null in Release, in tool hosts (AssetTool builds its own), without a
	// project (the project manager, whose stage reads a private /Engine registry instead) and with [Assets] Registry=0.
	// Never reachable from game code. Valid from StartUp until ShutDownAssetStage.
	assets::CAssetRegistry* GetAssetRegistry ();
	// The asset stage (Engine/AssetStage.h), null in a tool host and after ShutDown.
	CAssetStage* GetAssetStage () { return AssetStage.get(); }
	/**
	 * Decision 6's two exit steps, for a host that keeps running without the project - the editor falling back to the
	 * project manager, which uses no asset after its fonts are read and whose "Build and Open" starts another editor of
	 * the same project that must take the owner lock: UnloadGameModuleForExit quiesces the build service and the registry
	 * (the exit snapshot, while the game's types are bound) and unloads the game module through its barrier;
	 * ShutDownAssetStage detaches the renderer from the stage and shuts the stage down (its owner locks go). Both are
	 * idempotent, so ShutDown's own calls then do nothing; GetAssetRegistry is null afterwards, and GetAssets and
	 * GetModuleAssets must not be called.
	 */
	void UnloadGameModuleForExit ();
	void ShutDownAssetStage ();
	// The renderer's library, or a standalone one when headless.
	graphics::CMaterialLibrary& GetMaterials ();
	// The asset manager (Assets/Manager/AssetManager.h), SGameContext::Assets: the front door over the asset stage's catalog
	// and streamable manager. And the stage's one ModuleAssets set (Assets/Manager/LoadSet.h), SGameContext::ModuleAssets,
	// which the module's release barrier clears. Valid from StartUp to ShutDownAssetStage in every host but a tool host,
	// Release and Headless included.
	assets::CAssetManager& GetAssets ();
	assets::CLoadSet& GetModuleAssets ();

	// The game module (SEngineDesc::GameModule): loaded or not, from StartUp to ShutDown; it never changes owner (design
	// §6.1). Hosts create game instances from it (CGameModule::CreateGame) and poll it for a newer build.
	CGameModule& GetGameModule () { return *GameModule; }
	const CGameModule& GetGameModule () const { return *GameModule; }
	// Why the game module StartUp (or the last ReloadGameModule) asked for did not load, in one line; empty when it
	// loaded or none was asked for.
	const FString& GetGameModuleError () const;
	// Loads the game module again (CGameModule::Load of its name): the release barrier, then the new build, its types
	// registered and finalized, every module-release listener told which types changed, and the asset stage's resume
	// (CAssetStage::OnModuleLoaded: Unbound slots load again, the dirty documents build again; nothing when the new build
	// did not load, whose slots stay Unbound until one does). Precondition: the host has destroyed everything holding the
	// module's code - game instances, the worlds they populated, play sessions. Returns
	// whether the module loaded; false also when none was ever asked for. Every owner of work that may reach the
	// module's code is a listener of the barrier itself (the asset registry, a build scheduler): nothing waits here first.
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
	// The registries' release adapter and the game module (design §6.1): created after the worker pool, whose drain the
	// module's barrier runs; the module is unloaded first in ShutDown, by the asset stage's UnloadGameModuleForExit, the
	// adapter removed right after it.
	std::unique_ptr<CCoreModuleReleaseListener> CoreReleaseListener;
	std::unique_ptr<CGameModule> GameModule;
	// Opened after the worker pool, closed after it: work in flight may still read or fill it until
	// the pool's drain. Dev builds, Development-Headless included (its build service needs it, M6
	// decision 35). A member in every build, so the layout does not depend on FRT_WITH_DEV_TOOLS or
	// FRT_HEADLESS.
	std::unique_ptr<assets::CDerivedDataCache> DerivedData;
	// Dev builds only, created after the derived-data cache; destroyed in ShutDown after the renderer
	// (whose libraries subscribe) and the asset stage, before the worker pool. A member in every build, like DerivedData.
	std::unique_ptr<assets::CFileWatcherService> FileWatcher;
	// The process's mounts, installed for paths::ToMountPath while the engine runs: in dev builds the table resolved from the
	// layout, in Release the package's (CMountTable::ForPackage, M7 decision 7). ShutDown uninstalls it in every build.
	std::shared_ptr<const assets::CMountTable> MountTable;
	// The asset stage (M6 decisions 6, 39, 50): the registry and the writer's locks, the I/O backend, the build service and
	// the managers. Started after the mounts and before the clock; its exit is the first step of ShutDown, its ShutDown
	// comes after the renderer (ShutDownAssetStage).
	std::unique_ptr<CAssetStage> AssetStage;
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
