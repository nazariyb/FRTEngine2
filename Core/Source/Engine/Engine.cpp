#include "Engine/Engine.h"

#include <cstdio>
#include <filesystem>
#include <optional>
#include <system_error>
#include <vector>

#include "BuildConfig.h"
#include "EnginePaths.h"
#include "Assets/AssetTypes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/MountPaths.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Types/DataTableType.h"
#include "Assets/Validation/DataValidator.h"
#include "ECS/ComponentRegistry.h"
#include "ECS/CoreComponents.h"
#include "Engine/AssetStage.h"
#include "Engine/Automation.h"
#include "Engine/GameModule.h"
#include "Graphics/GraphicsComponents.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Graphics/Render/MaterialLibraryAttach.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Memory/Memory.h"
#include "Platform/Module.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Platform/Thread.h"
#include "Profiler/CpuProfiler.h"
#include "Project/Project.h"
#include "Reflect/TypeRegistry.h"

#if !defined(FRT_HEADLESS)
#include "backends/imgui_impl_win32.h"
#include "Window.h"
#include "Graphics/Render/Renderer.h"
#include "Graphics/Render/RHI/ShaderCache.h"
#include "UI/ImGuiLayer.h"
#endif


namespace frt
{
using namespace memory::literals;

#if !defined(FRT_HEADLESS)
struct CEngine::SGraphics
{
	// Declaration order is creation order; destruction (ShutDown) is explicit and reversed.
	std::unique_ptr<CWindow> Window;
	std::unique_ptr<graphics::CRenderer> Renderer;
	std::unique_ptr<CImGuiLayer> Ui;
};
#else
struct CEngine::SGraphics {};
#endif

CCoreModuleReleaseListener::CCoreModuleReleaseListener ()
{
	const bool bAdded = platform::AddModuleReleaseListener(*this);
	frt_assert(bAdded);
	(void)bAdded;
}

CCoreModuleReleaseListener::~CCoreModuleReleaseListener ()
{
	platform::RemoveModuleReleaseListener(*this);
}

void CCoreModuleReleaseListener::OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& Image)
{
	switch (Phase)
	{
		case platform::EModuleReleasePhase::ReleaseModule:
			// Scopes the module's code recorded still name it by the address of their literals until they are collected;
			// collected names are copies (Profiler/CpuProfiler.h). First, while the image is still mapped.
			profiler::CCpuProfiler::CollectPending();
			// The types and component types the module registered refer to its image (their descriptors, names, functions):
			// released-type stubs from here on.
			reflect::CTypeRegistry::Get().ReleaseModule(Image);
			// §6.7 step 6 (M6 decision 23): the engine-owned empty tables of the row types the module took with it, now
			// released-type stubs. The streamable manager's ReleaseImage pointed every slot that showed one at the Unbound
			// sentinel first.
			(void)assets::ReleaseTablePlaceholders(true);
			// M9a decision 8: the game's asset types (ABI 10's registrar member, every configuration) are objects of its
			// image: each module-owned index is rebound to the Unbound sentinel type, so a slot of a released type is
			// Unbound until FrtRegisterGameTypes registers it again (the manager unloaded the module's payloads of them at
			// ReleaseImage, with the code still mapped).
			assets::CAssetTypeRegistry::Get().ReleaseModule(Image);
#if FRT_WITH_DEV_TOOLS
			// The game's builders, importers and cross-asset validators (ABI 9's registrar members, M6 decision 2): objects of
			// its image, which only dev builds register.
			assets::CBuilderRegistry::Get().ReleaseModule(Image);
			assets::ReleaseGameImporters(Image);
			assets::ReleaseDataValidators(Image);
#endif
			CComponentRegistry::Get().ReleaseModule(Image);
			break;
		case platform::EModuleReleasePhase::Verify:
			reflect::CTypeRegistry::Get().VerifyReleased(Image);
			break;
		case platform::EModuleReleasePhase::AfterUnload:
			// Unloading still ran the module's code (DLL_PROCESS_DETACH, its static destructors), which may have recorded
			// scopes after the collection above: collected again, without reading their names.
			profiler::CCpuProfiler::ReleaseModule(Image);
			break;
		case platform::EModuleReleasePhase::Gate:
		case platform::EModuleReleasePhase::Discard:
		case platform::EModuleReleasePhase::Callbacks:
		case platform::EModuleReleasePhase::ReleaseImage:
		case platform::EModuleReleasePhase::ReleaseTypes:
			break;
	}
}

CEngine::CEngine () = default;

CEngine::~CEngine ()
{
	ShutDown();
}

bool CEngine::StartUp (const SEngineDesc& InDesc)
{
	frt_assert(!bStarted);
	Desc = InDesc;

	// 1. Component ids. Before any world exists: the first GetComponentId<T>() fixes a type's id
	//    for good, and constructing a CWorld touches the registry.
	RegisterCoreComponents();
	graphics::RegisterGraphicsComponents();
	// 1b. Core's reflected types (design §6.1): names only, no allocation, before any module registers its own. Their
	//     finalization waits for the game module's (4a).
	reflect::RegisterCoreTypes();

	// 2. Config, deliberately before the memory pool: it depends on nothing but the standard
	//    library, and everything below may read settings. Layers, weakest first: engine,
	//    project, user, then -Section:Key=Value launch arguments (never saved).
	Config.LoadDefaultLayers();
	if (const uint32 applied = Config.ApplyCommandLineArguments(platform::GetCommandLineArguments()); applied > 0u
		&& !Desc.bToolHost)
	{
		std::printf("[config] %u command-line override(s)\n", applied);
	}
	// Scripted runs (captures, smoke tests) reload nothing behind their back and write nothing:
	// forced before anything below is created from the config (Engine/Automation.h). No one is there
	// to answer a dialog either: from here on a crash ends the run with CAutomation::CrashExitCode.
	const bool bScriptedRun = !Desc.bToolHost && CAutomation::IsScriptedRun(Config);
	if (bScriptedRun)
	{
		platform::ExitOnCrash(CAutomation::CrashExitCode);
		CAutomation::ApplyScriptedRunRules(Config);
	}
	LoadUserSettings(Config, UserSettings);

	// 3. Memory: the primary pool every TArray, component pool and managed object allocates from.
	MemoryPool = memory::CMemoryPool(2_Gb);
	MemoryPool.MakeThisPrimaryInstance();

	// 4. Worker threads, owned by this (the main) thread: the renderer's texture streaming decodes on
	//    them, and BeginFrame pumps their completions.
	WorkerPool = std::make_unique<jobs::CWorkerPool>();

	// 4a. The game module and every reflected type (design §6.1 "Module start-up and release"): the module loaded, its
	//     ABI checked and its types registered (CGameModule::Load), then the registry finalized, before the asset stage,
	//     so the initial scan gathers game types with their schemas. A module that does not load leaves the asset stage
	//     schema-free, never the engine stopped (GetGameModuleError). The registries' release adapter comes first: the
	//     module's barrier releases them (§6.7). The asset registry (4d) is a listener of its own.
	CoreReleaseListener = std::make_unique<CCoreModuleReleaseListener>();
	GameModule = std::make_unique<CGameModule>(WorkerPool.get());
	// A tool host's standard output is its own (a --json stream): it reports a failure itself.
	GameModule->SetQuiet(Desc.bToolHost);
	if (const FString module = Desc.bConfiguredGameModule ? CGameModule::GetConfiguredName(Config) : Desc.GameModule; !module.IsEmpty())
	{
		GameModule->Load(module);
	}
	else if (Desc.bConfiguredGameModule)
	{
		GameModuleError = "the project names no game module ([Game] Module)";
	}
	// Core's types, and the game's when no module finalized them (incremental: what Load finalized stays).
	reflect::FinalizeRegistrations();
	if (Desc.bToolHost)
	{
		// A tool host has what it needs (SEngineDesc::bToolHost): types included, since AssetTool reads documents.
		bStarted = true;
		return true;
	}

	// 4b. The derived-data cache, for the renderer's shader cache, the asset registry's parsed documents and the asset
	//     stage's build service (4d), in dev builds, Development-Headless included (M6 decision 35: it builds and loads
	//     data like Development): Release builds nothing at run time (shaders still compile there until the cook ships
	//     DXIL, M12), so it neither resolves the store nor creates one. A store that cannot be opened costs the shader
	//     cache speed, never correctness; the stage then cannot build data, and says so.
#if FRT_WITH_DEV_TOOLS
	{
		DerivedData = std::make_unique<assets::CDerivedDataCache>();
		FString error;
		if (!DerivedData->OpenDefault(&Config, &error))
		{
			log::Warning("ddc", "no derived-data cache: {}", error);
			DerivedData.reset();
		}
	}
#endif

	// 4c. The file watcher, in dev builds, headless too: the systems that reload files subscribe to it
	//     (Assets/FileWatcherService.h) - the input actions here, the renderer's shader programs below,
	//     the asset registry (whose deltas reload assets, materials included, through the pipeline), the
	//     editor's input files. It watches nothing until they do - no thread, no handle - and nothing at
	//     all with [Assets] Watch=0 (scripted runs).
#if FRT_WITH_DEV_TOOLS
	FileWatcher = std::make_unique<assets::CFileWatcherService>(assets::SFileWatcherSettings::FromConfig(Config));
	// Its disk checks (stat, writer probe, self-write hash) run on the workers, off the frame; the pool
	// outlives it (ShutDown resets the watcher first).
	FileWatcher->SetWorkerPool(WorkerPool.get());
	// The mounts (design §5.4 step 1), resolved once: /Engine, /Project and every plugin, the table that
	// paths::ToMountPath and paths::FromMountPath answer from while the engine runs. Each mount's content and
	// rule-file directory is a root the watcher watches from (gap-watch-meta §5 "Roots"), added before anything
	// subscribes: one handle per mount, so that the folders below stay free to rename while the editor runs.
	{
		std::vector<SDiagnostic> diagnostics;
		MountTable = std::make_shared<const assets::CMountTable>(assets::CMountTable::Resolve(paths::GetEngineContentDir(),
			paths::GetEngineConfigPath().parent_path(), paths::HasProject() ? paths::GetProjectDir() : std::filesystem::path(), &diagnostics));
		for (const SDiagnostic& diagnostic : diagnostics)
		{
			log::Warning(log::Assets, "{}: {}", assets::ToDisplayText(diagnostic.Subject), diagnostic.Message);
		}
		for (const assets::SMount& mount : MountTable->GetMounts())
		{
			FileWatcher->AddMount(mount.ContentDir);
			FileWatcher->AddMount(mount.RulesFile.parent_path());
		}
		paths::SetMountTable(MountTable);
		// Safety.BuilderSourceGuard (§4.8) of the rule file that governs this process, the project's (the engine's with no
		// project), before anything keys a builder's step (assets::ApplySafetyOfRuleFile).
		const assets::SMount* governing = MountTable->Find(paths::HasProject() ? assets::ProjectMountId : assets::EngineMountId);
		if (governing != nullptr)
		{
			(void)assets::ApplySafetyOfRuleFile(governing->RulesFile);
		}
	}
	InputActions.SetFileWatcher(FileWatcher.get());
#else
	// 4c (Release). The package's mounts (M7 decision 7, design §8.1 step 6): /Engine at the package's Engine/Content and
	// /Project at its Content, no rule file read and no plugin looked for (CMountTable::ForPackage), installed for
	// paths::ToMountPath and FromMountPath as in dev, so the material façade resolves a game's absolute path, and the cooked
	// raw-file resolver a texture's raw record, through one mapping in every host. A Release host is a package's game: it
	// always has a project.
	MountTable = std::make_shared<const assets::CMountTable>(assets::CMountTable::ForPackage(paths::GetEngineContentDir(),
		paths::GetProjectContentDir()));
	paths::SetMountTable(MountTable);
#endif

	// 4d. The asset stage (Engine/AssetStage.h; design §8.1 steps 6-7, M6 decisions 35, 39, 50, 52): in dev builds the
	//     registry - the project's, which only a host that asked to write (the editor) owns, outside read-only runs and
	//     with the MIG001 gate, or a private read-only one over /Engine where no project registry runs - and in Release
	//     the cook's registry; then the I/O backend, the dispatcher, the build service (dev), the slot table and the
	//     streamable and asset managers. The registry's scan overlaps the window and the renderer coming up; hosts wait
	//     for it before their first BuildWorld. A second writer of the project does not start (§5.9).
	{
		SAssetStageDesc stage;
		stage.Config = &Config;
		stage.Pool = WorkerPool.get();
		stage.MemoryPool = &MemoryPool;
		stage.MainThreadId = platform::GetCurrentThreadId();
		stage.Mounts = MountTable;
		stage.Watcher = FileWatcher.get();
		stage.Ddc = DerivedData.get();
		if (paths::HasProject())
		{
			stage.ProjectDir = paths::GetProjectDir();
			stage.ProjectSalt = FString(paths::GetProject().GetAssetSalt());
		}
		stage.bAssetWriter = Desc.bAssetWriter;
		AssetStage = std::make_unique<CAssetStage>();
		const bool bStageStarted = AssetStage->StartUp(stage);
		MigrationNotice = AssetStage->GetMigrationNotice();
		bMigrationNoticeOfNewerEngine = AssetStage->IsMigrationNoticeOfNewerEngine();
		Desc.WindowTitle += AssetStage->GetWindowTitleSuffix();
		if (!bStageStarted)
		{
			StartUpError = AssetStage->GetStartUpError();
			// Everything made so far goes as ShutDown takes it down: no window or renderer exists yet.
			bStarted = true;
			ShutDown();
			return false;
		}
		// [Automation] DeterministicStreaming (Engine/Automation.h, §8.10): a scripted run's loads publish in issue order from
		// here on, the UI's fonts and the first BuildWorld's included.
		if (bScriptedRun && CAutomation::IsDeterministicStreaming(Config))
		{
			AssetStage->SetDeterministic(true, 0u);
		}
	}

	// 5. Real-time clock.
	Clock = std::make_unique<CTimer>();
	Clock->Reset();

#if !defined(FRT_HEADLESS)
	// 6. Window. DPI awareness must precede its creation: otherwise the process stays
	//    DPI-unaware and Windows bitmap-stretches the swap chain on scaled monitors.
	SDisplaySettings& display = UserSettings.DisplaySettings;
	if (!Desc.bAllowExclusiveFullscreen && display.FullscreenMode == EFullscreenMode::Fullscreen)
	{
		display.FullscreenMode = EFullscreenMode::Windowed;
	}
	{
		const graphics::SResolution& resolution = display.GetResolution();
		const auto& [width, height] = resolution.Get();
		SWindowParams params;
		params.StartX = 1000;
		params.StartY = 1000;
		params.Width = resolution.IsValid() ? width : 1260;
		params.Height = resolution.IsValid() ? height : 720;
		params.ClassName = "FrtWindowClass";
		params.Title = Desc.WindowTitle;
		params.hInst = static_cast<decltype(params.hInst)>(platform::GetExecutableModule());
		// A scripted run keeps out of the way of whoever works at this desktop: its window never takes the keyboard
		// focus or the front, and it is on no monitor unless [Automation] Visible=1 asks to watch it (Engine/Automation.h).
		if (bScriptedRun)
		{
			const bool bVisible = Config.Get("Automation", "Visible", false);
			params.Presence = bVisible ? EWindowPresence::NoActivate : EWindowPresence::OffScreen;
			log::Info("window", "scripted run: never activated, {}", bVisible ? "on the screen ([Automation] Visible=1)"
				: "on no monitor (-Automation:Visible=1 shows it)");
		}
		ImGui_ImplWin32_EnableDpiAwareness();
		Graphics = std::make_unique<SGraphics>();
		Graphics->Window = std::make_unique<CWindow>(params);
	}
	Graphics->Window->PostResizeEvent += [this] () { OnWindowResize(); };
	Graphics->Window->PostLoseFocusEvent += [this] () { OnLoseFocus(); };
	Graphics->Window->PostMinimizeEvent += [this] () { OnMinimize(); };
	Graphics->Window->PostRestoreFromMinimizeEvent += [this] () { OnRestoreFromMinimize(); };
	Input.SetDefaultWindow(static_cast<input::WindowId>(reinterpret_cast<uintptr_t>(Graphics->Window->GetHandle())));

	// 7. Renderer, and the display modes the adapter offers. Its programs come from the shader cache:
	//    -Ddc:Verify=<percent> compiles that share of the hits again and compares the bytes (BUILD002
	//    on a difference). Dev builds read the shaders from [Render] ShaderRoot when it is set, a copy
	//    a scripted run may edit (EnginePaths.h). Programs hot reload through the file watcher;
	//    materials through the asset pipeline (the registry's deltas, then the asset stage's reload).
	graphics::rhi::SShaderCacheSettings shaderCache;
	shaderCache.Cache = DerivedData.get();
	shaderCache.VerifyPercent = Config.Get("Ddc", "Verify", 0.0f);
#if FRT_WITH_DEV_TOOLS
	if (const FString shaderRoot = Config.Get("Render", "ShaderRoot", ""); !shaderRoot.IsEmpty())
	{
		const std::optional<std::filesystem::path> root = shaderRoot.TryToPath();
		std::error_code ec;
		if (root && std::filesystem::is_directory(*root, ec))
		{
			paths::SetShaderRootOverride(*root);
			log::Info("shader", "sources from {} ([Render] ShaderRoot)", FString::FromPath(paths::GetShaderRootDir()));
		}
		else
		{
			log::Warning("shader", "[Render] ShaderRoot \"{}\" is no directory; the engine's shaders are used", FString::FromUtf8Lossy(shaderRoot));
		}
	}
#endif
	Graphics->Renderer = std::make_unique<graphics::CRenderer>(Graphics->Window.get(), shaderCache, FileWatcher.get());
	// The renderer's one attach point (M6 decision 10, M8 decision 5): the I/O backend gets the device, the scene's GPU tick
	// the manager, the GpuTextures pool is registered and installed, and the scene claims material textures through it.
	Graphics->Renderer->AttachAssets(&AssetStage->GetAssets());
	Graphics->Renderer->Resize(display.FullscreenMode == EFullscreenMode::Fullscreen);
	DisplayOptions = Graphics->Renderer->GetDisplayOptions();
	// Clamp the config's monitor index before anything indexes per-monitor data with it.
	display.MonitorIndex = DisplayOptions.ClampMonitorIndex(display.MonitorIndex);
	display.ResolutionIndex = DisplayOptions.GetResolutionIndex(static_cast<uint8>(display.MonitorIndex), display.GetResolution());
	display.RefreshRateIndex = DisplayOptions.GetRefreshRateIndex(static_cast<uint8>(display.MonitorIndex), display.RefreshRateTxt);
	Graphics->Renderer->bVSyncEnabled = display.bVSync;
	if (Desc.bMaximizeWindow)
	{
		Graphics->Window->Maximize();
	}
#else
	HeadlessMaterials = std::make_unique<graphics::CMaterialLibrary>();
#endif

	// 7b. The material library's attach (M7 decision 48), once it and the stage exist: the asset manager, so materials and
	//     the model façade load as assets (M9a decision 5); and the material-use recording (decision 9: [Assets]
	//     RecordMaterialUses=<file>, dev builds; the file is written when ShutDownAssetStage detaches the library, or when it
	//     goes first). ShutDownAssetStage detaches it before the stage goes.
	{
		graphics::SMaterialLibraryAttach attach;
		attach.Assets = &AssetStage->GetAssets();
		const FString recordFile = Config.Get("Assets", "RecordMaterialUses", "");
#if FRT_WITH_DEV_TOOLS
		if (!recordFile.IsEmpty())
		{
			const std::optional<std::filesystem::path> file = recordFile.TryToPath();
			std::error_code ec;
			attach.RecordFile = file ? std::filesystem::absolute(*file, ec) : std::filesystem::path();
			if (attach.RecordFile.empty())
			{
				log::Warning(log::Assets, "[Assets] RecordMaterialUses \"{}\" is no path: no material use is recorded",
					FString::FromUtf8Lossy(recordFile));
			}
			else
			{
				log::Info(log::Assets, "material uses: recording into {} ([Assets] RecordMaterialUses)",
					FString::FromPath(attach.RecordFile, EPathStyle::Generic));
			}
		}
#else
		if (!recordFile.IsEmpty())
		{
			log::Info(log::Assets, "[Assets] RecordMaterialUses is ignored: Release builds record no material uses");
		}
#endif
		graphics::CMaterialLibrary::CEngineAccess(GetMaterials()).Attach(attach);
	}

	// 8. UI, its fonts the engine's font assets read through the asset manager (ReadRaw, in a loading phase: design §14.6,
	//    M6 decisions 39 and 52).
#if !defined(FRT_HEADLESS)
	Graphics->Ui = std::make_unique<CImGuiLayer>();
	Graphics->Ui->StartUp(*Graphics->Window, *Graphics->Renderer, AssetStage->GetAssets(), Desc.UiIniPath);
#endif

	bStarted = true;
	return true;
}

const FString& CEngine::GetGameModuleError () const
{
	if (GameModule && !GameModule->GetLoadError().IsEmpty())
	{
		return GameModule->GetLoadError();
	}
	return GameModuleError;
}

bool CEngine::ReloadGameModule ()
{
	frt_assert(bStarted && GameModule);
	if (!GameModule)
	{
		return false;
	}
	GameModuleError.Clear();
	// A copy: Load releases the module, name included, before it loads the new build.
	const FString name = GameModule->GetName();
	if (name.IsEmpty())
	{
		GameModuleError = "no game module to reload";
		return false;
	}
	const bool bLoaded = GameModule->Load(name);
	// The stage's resume (decision 24) and the dirty documents' transient builds (decision 25) when it loaded; the stage
	// does nothing after a Load that failed.
	if (AssetStage)
	{
		AssetStage->OnModuleLoaded(*GameModule);
	}
	return bLoaded;
}

assets::CAssetRegistry* CEngine::GetAssetRegistry ()
{
	return AssetStage ? AssetStage->GetAssetRegistry() : nullptr;
}

void CEngine::UnloadGameModuleForExit ()
{
#if !defined(FRT_HEADLESS)
	// M8 decision 16: the GPU scene's texture claims go before any leak report (both exit paths come here: ShutDown and the
	// editor's project-manager fallback, before ShutDownAssetStage detaches the renderer), so the renderer's claims are no
	// leak; the pool keeps its resources until the detach.
	if (Graphics && Graphics->Renderer)
	{
		Graphics->Renderer->ReleaseAssetClaims();
	}
#endif
	// M9a decision 5: the façades' own requests and transients go before any leak report too (what the world still holds
	// is the host's to drop).
#if !defined(FRT_HEADLESS)
	if (Graphics && Graphics->Renderer)
	{
		graphics::CMaterialLibrary::CEngineAccess(Graphics->Renderer->GetMaterialLibrary()).ReleaseRequests();
	}
#else
	if (HeadlessMaterials)
	{
		graphics::CMaterialLibrary::CEngineAccess(*HeadlessMaterials).ReleaseRequests();
	}
#endif
	// Decision 6: the build service and the registry quiesce (the exit snapshot keeps the game's type tables, their types
	// still bound), then the game module unloads through its barrier, which destroys every game payload with the old code.
	// No stage component goes; the stage keeps pumping engine-only work. The host has destroyed what holds the module's code.
	if (GameModule)
	{
		if (AssetStage)
		{
			AssetStage->UnloadGameModuleForExit(*GameModule);
		}
		else
		{
			GameModule->Unload();
		}
	}
}

void CEngine::ShutDownAssetStage ()
{
	if (!AssetStage)
	{
		return;
	}
#if !defined(FRT_HEADLESS)
	// A renderer that still exists (the project-manager fallback) lets go of the stage's manager first, and so does its
	// material library (M7 decision 48: the detach writes the material-use recording; ShutDown has destroyed both by the
	// time it gets here, the library writing its recording as it went).
	if (Graphics && Graphics->Renderer)
	{
		Graphics->Renderer->AttachAssets(nullptr);
		graphics::CMaterialLibrary::CEngineAccess(Graphics->Renderer->GetMaterialLibrary()).Attach({});
	}
#else
	if (HeadlessMaterials)
	{
		graphics::CMaterialLibrary::CEngineAccess(*HeadlessMaterials).Attach({});
	}
#endif
	AssetStage->ShutDown();
}

void CEngine::ShutDown ()
{
	if (!bStarted)
	{
		return;
	}
	bStarted = false;

	// Decision 6: the asset stage's exit first - the build service and the registry quiesce, then the game module unloads
	// through its barrier (design §6.1, §6.7: exit is a module unload too) while everything else a listener releases - the
	// type and component registries, the worker pool it drains, the stage's manager - still stands, so no game payload
	// outlives its code and the next start analyzes nothing.
	UnloadGameModuleForExit();
	GameModule.reset();
	CoreReleaseListener.reset();

	// The exact reverse of StartUp, with the GPU idle first: the UI backend and the renderer
	// release resources the last frames may still be using.
#if !defined(FRT_HEADLESS)
	if (Graphics)
	{
		if (Graphics->Renderer)
		{
			// A host leaving through an exception may have left the frame mid-recording.
			Graphics->Renderer->AbandonFrame();
			Graphics->Renderer->FlushCommandQueue();
		}
		if (Graphics->Ui)
		{
			Graphics->Ui->ShutDown();
			Graphics->Ui.reset();
		}
		if (Graphics->Renderer)
		{
			// The manager's wait until idle (at most 10 s), then the device away from the I/O backend (decision 10).
			Graphics->Renderer->AttachAssets(nullptr);
			Graphics->Renderer.reset();
		}
		Graphics->Window.reset();
		Graphics.reset();
	}
#endif
	HeadlessMaterials.reset();
	// The asset stage last of the asset system (decision 50): the leak report, the drains, every slot unloaded, its parts in
	// reverse, the registry and the owner locks.
	ShutDownAssetStage();
	AssetStage.reset();
	// After the renderer, whose libraries subscribe to it, and the stage, whose registry does; the input actions (a member,
	// destroyed later) end theirs first. Ends every subscription left.
	InputActions.SetFileWatcher(nullptr);
	FileWatcher.reset();
#if FRT_WITH_DEV_TOOLS
	paths::SetShaderRootOverride({});
#endif
	// The mounts in every configuration (dev's resolved table, Release's package table: M7 decision 7), after the stage and
	// the renderer, the last to convert a path.
	if (MountTable)
	{
		paths::SetMountTable(nullptr);
		MountTable.reset();
	}
	Clock.reset();
	// After the renderer and the asset stage, whose work it may still be running: drains (drops what is queued, waits
	// for what runs, destroys every completion left) and joins the threads.
	WorkerPool.reset();
	// After the pool's drain: nothing can be reading or filling it any more (DerivedDataCache.h).
	DerivedData.reset();
}

bool CEngine::PumpMessages ()
{
#if !defined(FRT_HEADLESS)
	MSG msg = {};
	while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
	{
		if (msg.message == WM_QUIT)
		{
			bQuitRequested = true;
			ExitCode = static_cast<int>(msg.wParam);
			break;
		}
		TranslateMessage(&msg);
		DispatchMessage(&msg);
	}
#endif
	return !bQuitRequested;
}

float CEngine::BeginFrame ()
{
	// The CPU profiler's frame boundary: the frame that ends here is the one the Stats panel shows.
	profiler::CCpuProfiler::BeginFrame();
	FRT_CPU_SCOPE("Engine.BeginFrame");

	++FrameIndex;
	Clock->Tick();
	const float deltaSeconds = Clock->GetDeltaSeconds();

	Input.Update(deltaSeconds);
#if FRT_WITH_DEV_TOOLS
	// Files that changed on disk and have settled: their subscribers reload them now - input actions
	// and maps right here, before this frame's input is evaluated; shader programs are marked and read
	// again before the scene is drawn, and the asset registry receives the changes from which assets,
	// materials included, reload through the pipeline - before the host's simulation and extraction
	// see the frame.
	if (FileWatcher)
	{
		FileWatcher->Pump();
	}
#endif
	InputActions.EvaluateActionMaps(Input);

	{
		// What the workers finished since the last frame, before the host's simulation and extraction
		// see the frame: the frame's one completion pump (waits pump as well, see Jobs/WorkerPool.h).
		FRT_CPU_SCOPE("Engine.WorkerCompletions");
		WorkerPool->PumpCompletions();
	}
	{
		// The asset stage's full Pump (M6 decision 40): what those completions brought is committed - the registry's scan
		// batches and Analyze results (its frame budget), the build service's steps - and loads move on, finalize within
		// [Assets] FinalizeBudgetMs and publish, before the host's simulation sees the frame.
		FRT_CPU_SCOPE("Assets.Pump");
		AssetStage->Pump(FrameIndex);
	}

#if !defined(FRT_HEADLESS)
	// Waits for this frame's GPU slot and retires what it used. Before the UI, so everything the
	// UI creates or destroys (a resized view texture) belongs to this frame's fence.
	Graphics->Renderer->BeginFrame();
	Graphics->Ui->BeginFrame(Input);
#endif
	return deltaSeconds;
}

void CEngine::RenderFrame (std::span<const SViewToRender> Views)
{
	FRT_CPU_SCOPE("Engine.RenderFrame");
#if !defined(FRT_HEADLESS)
	// Minimised (or mid display-mode change): no back buffers. Close the UI frame, skip the GPU.
	if (!Graphics->Renderer->IsReadyToRender())
	{
		Graphics->Ui->EndFrameWithoutRender();
		return;
	}
	Graphics->Renderer->BeginRecording();
	Graphics->Renderer->PrepareScene();
	for (const SViewToRender& view : Views)
	{
		Graphics->Renderer->RenderView(*view.View, view.Camera);
	}
	Graphics->Renderer->BeginUiPass();
	Graphics->Ui->Render(*Graphics->Renderer);
	Graphics->Renderer->EndFrame();
#else
	(void)Views;
#endif
}

void CEngine::RequestQuit (int InExitCode)
{
	bQuitRequested = true;
	ExitCode = InExitCode;
}

CWindow* CEngine::GetWindow ()
{
#if !defined(FRT_HEADLESS)
	return Graphics ? Graphics->Window.get() : nullptr;
#else
	return nullptr;
#endif
}

graphics::CRenderer* CEngine::GetRenderer ()
{
#if !defined(FRT_HEADLESS)
	return Graphics ? Graphics->Renderer.get() : nullptr;
#else
	return nullptr;
#endif
}

CImGuiLayer* CEngine::GetUi ()
{
#if !defined(FRT_HEADLESS)
	return Graphics ? Graphics->Ui.get() : nullptr;
#else
	return nullptr;
#endif
}

graphics::CMaterialLibrary& CEngine::GetMaterials ()
{
#if !defined(FRT_HEADLESS)
	return Graphics->Renderer->GetMaterialLibrary();
#else
	return *HeadlessMaterials;
#endif
}

assets::CAssetManager& CEngine::GetAssets ()
{
	frt_assert(AssetStage);
	return AssetStage->GetAssets();
}

assets::CLoadSet& CEngine::GetModuleAssets ()
{
	frt_assert(AssetStage);
	return AssetStage->GetModuleAssets();
}

bool CEngine::IsExclusiveFullscreen () const
{
	return UserSettings.DisplaySettings.IsFullscreen();
}

void CEngine::ApplyDisplaySettings ()
{
#if !defined(FRT_HEADLESS)
	SDisplaySettings& display = UserSettings.DisplaySettings;
	display.MonitorIndex = DisplayOptions.ClampMonitorIndex(display.MonitorIndex);
	const uint8 monitorIndex = static_cast<uint8>(display.MonitorIndex);
	if (!Desc.bAllowExclusiveFullscreen && display.FullscreenMode == EFullscreenMode::Fullscreen)
	{
		display.FullscreenMode = EFullscreenMode::Borderless;
	}
	if (display.IsFullscreen())
	{
		const std::span<const graphics::SResolution> resolutions = DisplayOptions.GetResolutions(monitorIndex);
		const graphics::SResolution fullscreenResolution = DisplayOptions.GetFullscreenResolution(monitorIndex);
		int32 index = 0;
		for (; index < static_cast<int32>(resolutions.size()); ++index)
		{
			if (resolutions[index] == fullscreenResolution)
			{
				break;
			}
		}
		display.ResolutionIndex = math::ClampIndex(index, resolutions.size());
	}

	Graphics->Renderer->bVSyncEnabled = display.bVSync;
	const std::span<const uint64> refreshRates = DisplayOptions.GetRefreshRates(monitorIndex, display.ResolutionIndex);
	if (!refreshRates.empty())
	{
		uint32 numerator = 0u;
		uint32 denominator = 0u;
		math::DecodeTwoFromOne(refreshRates[math::ClampIndex(display.RefreshRateIndex, refreshRates.size())], numerator, denominator);
		Graphics->Renderer->DisplayRefreshRate = { numerator, denominator };
	}

	Graphics->Window->SetDisplaySettings(display, DisplayOptions);

	// Persisted on Apply rather than on every widget edit: the panel writes straight into the
	// settings, so saving per frame would rewrite the file while a slider is being dragged.
	SaveUserSettings(Config, UserSettings, DisplayOptions);
	Config.Save();
#endif
}

void CEngine::OnWindowResize ()
{
#if !defined(FRT_HEADLESS)
	Graphics->Renderer->Resize(IsExclusiveFullscreen());
#endif
}

void CEngine::OnLoseFocus ()
{
	Input.Clear();
}

void CEngine::OnMinimize ()
{
	Input.Clear();
#if !defined(FRT_HEADLESS)
	if (IsExclusiveFullscreen())
	{
		Graphics->Renderer->Resize(false);
		Clock->Pause();
	}
#endif
}

void CEngine::OnRestoreFromMinimize ()
{
#if !defined(FRT_HEADLESS)
	// Minimising left exclusive fullscreen (OnMinimize); windowed and borderless windows simply
	// come back as they were.
	if (IsExclusiveFullscreen())
	{
		Graphics->Renderer->Resize(true);
		Clock->Start();
	}
#endif
}
}
