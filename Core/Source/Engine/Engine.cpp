#include "Engine/Engine.h"

#include <cstdio>
#include <filesystem>
#include <optional>
#include <system_error>
#include <vector>

#include "BuildConfig.h"
#include "EnginePaths.h"
#include "Assets/AssetRegistry.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/MountPaths.h"
#include "Assets/OwnerLock.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Validation/DataValidator.h"
#include "Assets/Vcs/VcsProviderSet.h"
#include "ECS/ComponentRegistry.h"
#include "ECS/CoreComponents.h"
#include "Engine/Automation.h"
#include "Engine/GameModule.h"
#include "Graphics/GraphicsComponents.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Memory/Memory.h"
#include "Platform/FileLock.h"
#include "Platform/Module.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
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

	// 4b. The derived-data cache, for the renderer's shader cache and the asset registry's parsed documents (4d), in
	//     dev builds with a renderer: Release builds nothing at run time (shaders still compile there until the
	//     cook ships DXIL, M12), and headless builds have no shaders, so they neither resolve the
	//     store nor create one. A store that cannot be opened costs speed, never correctness:
	//     everything is built as without one.
#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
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
	//     (Assets/FileWatcherService.h) - the input actions here, the renderer's materials and shader
	//     programs below, the editor's input files. It watches nothing until they do - no thread, no
	//     handle - and nothing at all with [Assets] Watch=0 (scripted runs).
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

	// 4d. The asset registry, for a project (design §5.4): its snapshots load and its scans run on the workers
	//     while the window and the renderer come up; hosts wait for the initial scan only before their first
	//     BuildWorld. Only a host that asked to write (the editor) takes the project's writer lock, and only
	//     outside read-only runs; without the lock the registry writes nothing. A second writer does not start
	//     (§5.9) unless the project lets it be a read-only guest; in engine-owner mode the engine's lock is taken
	//     best-effort too (assets::ClaimAssetOwnership says why). Every host's registry runs the meta lifecycle
	//     (design §4.7, assets::SLifecycleDesc), live from its Pump: the writer's repairs (it creates, restores and
	//     re-GUIDs metas through each mount's VCS provider), a reader's or a guest's reports alone (META001 and the
	//     rest), with no provider and so no git spawned (edit [55]).
	if (paths::HasProject() && Config.Get("Assets", "Registry", true))
	{
		assets::SAssetRegistryDesc registry;
		registry.Mounts = MountTable;
		registry.Pool = WorkerPool.get();
		registry.Watcher = FileWatcher.get();
		// Parsed documents cached in the DDC's Intermediate bucket (Assets/Pipeline/TreeCache.h, §5.5): a re-gather after a
		// type change parses nothing. Null where 4b made no DDC (headless, Release): the registry then parses every time.
		registry.Ddc = DerivedData.get();
		registry.Owner = assets::EAssetRegistryOwner::Project;
		const assets::SMount* project = MountTable->Find(assets::ProjectMountId);
		const assets::SMount* engine = MountTable->Find(assets::EngineMountId);
		assets::SAssetOwnershipRequest request;
		request.Root = paths::GetProjectDir();
		request.RulesFile = project != nullptr ? project->RulesFile : std::filesystem::path();
		request.bReadOnly = !Desc.bAssetWriter || Config.Get("Assets", "ReadOnly", false);
		AssetLifecycle = std::make_unique<assets::SLifecycleDesc>();
		AssetLifecycle->Settings = assets::SAssetEditorSettings::FromConfig(Config);
		AssetLifecycle->ProjectSalt = FString(paths::GetProject().GetAssetSalt());
		AssetLifecycle->bLive = true;
		AssetLifecycle->bRepairs = !request.bReadOnly;   // what this host asks for; the claim below settles it
		registry.Lifecycle = AssetLifecycle.get();
		if (engine != nullptr && assets::ClaimsEngineOwnership(assets::IsEngineOwnerMode(engine->OwnerRoot, request.Root,
			Config.Get("Assets", "EngineWritable", false)), registry.Lifecycle))
		{
			request.EngineRoot = engine->OwnerRoot;
		}
		// The MIG001 gate (design §14.8; assets::IsMigrationGateOn, on unless [Assets] MigrationGate=0): a project behind the engine's content
		// migrations opens read-only, as with [Assets] ReadOnly=1 - no meta or registry file is written - until
		// `FRT.bat assets migrate --all` brings it up to date. Content/ is not covered yet: the material library still
		// writes a model's missing _mat<N>.frtmat.yml and upgrades an old material until its asset-manager façade
		// (M7 or later). Every host logs it, and an asset writer's window title says it; the editor alone asks, in a
		// dialog that offers the project manager's migration (GetMigrationNotice, EditorMain.cpp), and never in a
		// scripted run. An engine behind keeps engine-owner mode from writing /Engine (`migrate --all --engine` is its
		// migration). A project a newer engine migrated is read-only the same way, and offered no migration.
		if (assets::IsMigrationGateOn(Config))
		{
			bool bNewerEngine = false;
			if (const std::optional<SDiagnostic> gap = assets::FindMigrationGap(request.Root, "/Project", false, &bNewerEngine))
			{
				MigrationNotice = gap->Message;
				bMigrationNoticeOfNewerEngine = bNewerEngine;
				log::Error(log::Assets, "MIG001 {}: this {} opens it read-only", gap->Message, Desc.bAssetWriter ? "editor" : "host");
				Config.SetOverride("Assets", "ReadOnly", "1");
				request.bReadOnly = true;
				if (Desc.bAssetWriter)
				{
					Desc.WindowTitle += bNewerEngine ? " (read-only: content of a newer engine, MIG001)"
						: " (read-only: content behind the engine, MIG001)";
				}
			}
			else if (!request.EngineRoot.empty())
			{
				if (const std::optional<SDiagnostic> engineGap = assets::FindMigrationGap(request.EngineRoot, "/Engine", true))
				{
					log::Warning(log::Assets, "MIG001 {}: /Engine stays read-only for this editor", engineGap->Message);
					request.EngineRoot.clear();
				}
			}
		}
		// The lock, then the roll-forward of an operation a previous run left unfinished (assets::TakeOwnership), before
		// anything is scanned. It goes through the mounts' providers: detected here, on this thread, only once this
		// process holds a root's lock and its journal holds such an operation (a crash mid-command: git is spawned once
		// per mount); a refused second writer or a guest spawns none. Otherwise a writer detects them on a worker once its
		// registry runs, and nothing waits for git at start-up.
		std::vector<std::pair<assets::MountId, assets::IVcsProvider*>> rollProviders;
		if (!request.bReadOnly)
		{
			request.Mounts = MountTable.get();
			request.DetectProviders = [this, &rollProviders] () -> std::span<const std::pair<assets::MountId, assets::IVcsProvider*>>
			{
				if (VcsProviders == nullptr)
				{
					VcsProviders = std::make_unique<assets::CVcsProviderSet>();
					VcsProviders->DetectNow(*MountTable, {}, AssetLifecycle->Settings.VcsProvider);
					rollProviders = VcsProviders->GetProviders();
				}
				return rollProviders;
			};
		}
		assets::SAssetOwnership ownership = assets::ClaimAssetOwnership(request);
		const std::vector<FString> unfinished = assets::DescribeUnfinishedOperations(request, ownership, ownership.IsWriter()
			&& registry.Lifecycle != nullptr && registry.Lifecycle->bRepairs);
		switch (ownership.Role)
		{
		case assets::EOwnerRole::Writer:
			AssetOwnerLock = std::make_unique<platform::CExclusiveFileLock>(std::move(*ownership.Root.Lock));
			registry.bWriter = true;
			break;
		case assets::EOwnerRole::Guest:
			log::Info(log::Assets, "{} owns /Project: this editor runs as a read-only guest (Safety.GuestProcesses) and writes no registry "
				"files or metas", ownership.Root.Owner);
			Desc.WindowTitle += " (read-only guest)";
			AssetLifecycle->Owner = ownership.Root.Owner;   // its META001 names the process that creates the meta (§5.9)
			break;
		case assets::EOwnerRole::Refused:
			StartUpError = FString::Format("{} owns /Project.\n\nClose it, or set Safety.GuestProcesses: true in the project's "
				"Config/Assets.yml to open it read-only beside it.", ownership.Root.Owner);
			log::Error(log::Assets, "{} owns /Project: this editor does not start", ownership.Root.Owner);
			// Everything made so far goes as ShutDown takes it down: no window or renderer exists yet.
			bStarted = true;
			ShutDown();
			return false;
		case assets::EOwnerRole::Failed:
			log::Warning(log::Assets, "cannot take the writer lock of /Project ({}): this editor writes no registry files", ownership.Root.Error);
			break;
		case assets::EOwnerRole::ReadOnly:
			break;
		}
		for (const FString& line : unfinished)
		{
			log::Warning(log::Assets, "{}", line);
		}
		if (ownership.OwnsEngine())
		{
			EngineOwnerLock = std::make_unique<platform::CExclusiveFileLock>(std::move(*ownership.Engine.Lock));
			registry.bEngineMetasWritable = true;
		}
		else if (!request.EngineRoot.empty() && registry.bWriter)
		{
			log::Info(log::Assets, "{}: /Engine stays read-only for this editor", ownership.Engine.Owner.IsEmpty()
				? FString::Format("cannot take the writer lock of /Engine ({})", ownership.Engine.Error)
				: FString::Format("{} owns /Engine", ownership.Engine.Owner));
		}
		// The writer's providers, one per mount (/Engine's too, which engine-owner mode repairs): already detected for the
		// roll-forward, or detected on a worker now and handed to the repairs as each arrives (CAssetRepairs::SetProvider;
		// every run holds until the last one). A reader asks no VCS.
		AssetLifecycle->bRepairs = registry.bWriter;
		const bool bDetectProviders = registry.bWriter && VcsProviders == nullptr;
		if (registry.bWriter && VcsProviders != nullptr)
		{
			AssetLifecycle->Providers = VcsProviders->GetProviders();
		}
		AssetLifecycle->bProvidersPending = bDetectProviders;
		AssetRegistry = std::make_unique<assets::CAssetRegistry>(std::move(registry));
		AssetRegistry->Start();
		frt_assert(AssetRegistry->GetDerivedDataCache() == DerivedData.get());   // its tree cache is the engine's DDC
		if (bDetectProviders)
		{
			VcsProviders = std::make_unique<assets::CVcsProviderSet>();
			VcsProviders->DetectAsync(*WorkerPool, *MountTable, {}, AssetLifecycle->Settings.VcsProvider,
				[this] (assets::MountId Mount, assets::IVcsProvider* Provider)
				{
					// The registry may have gone first (ShutDown); the providers outlive it either way.
					if (AssetRegistry != nullptr && AssetRegistry->GetRepairs() != nullptr)
					{
						AssetRegistry->GetRepairs()->SetProvider(Mount, Provider);
					}
				});
		}
	}
#endif

	// 4e. The asset stage's front door and the module's set (SGameContext::Assets, ::ModuleAssets), in every host that runs
	//     a frame: stand-ins until the asset stage takes this place (M6 decisions 39, 50; piece K6).
	Assets = std::make_unique<assets::CAssetManager>(assets::SAssetManagerDesc {});
	ModuleAssets = std::make_unique<assets::CLoadSet>("Module");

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
	//    a scripted run may edit (EnginePaths.h). Materials and programs hot reload through the file
	//    watcher.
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
	Graphics->Renderer = std::make_unique<graphics::CRenderer>(Graphics->Window.get(), *WorkerPool, shaderCache, FileWatcher.get());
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

	// 8. UI.
#if !defined(FRT_HEADLESS)
	Graphics->Ui = std::make_unique<CImGuiLayer>();
	Graphics->Ui->StartUp(*Graphics->Window, *Graphics->Renderer, Desc.UiIniPath);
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
	return GameModule->Load(name);
}

void CEngine::EndAssetRegistry ()
{
	if (AssetRegistry)
	{
		AssetRegistry->ShutDown();
		AssetRegistry.reset();
	}
	// The registry kept pointers into both.
	VcsProviders.reset();
	AssetLifecycle.reset();
	// The locks go once nothing writes any more.
	EngineOwnerLock.reset();
	AssetOwnerLock.reset();
}

void CEngine::ShutDown ()
{
	if (!bStarted)
	{
		return;
	}
	bStarted = false;

	// The asset registry first, while the game's types are still bound - the order the spec states the other way round
	// (§6.1, §6.7 "Exit is a module unload too", §8.1). Its ShutDown finishes the deferred computed tags, which run the
	// module's code, and writes the exit snapshot, which keeps a type table only for a bound type: after the barrier the
	// game's tables are Unbound, the snapshot would drop them, and the next start would analyze every record of a game
	// type again. The registry holds no payload and no code of the module (it is a module-release listener whose work
	// survives a drain), so ending it first costs the module's release nothing. It also goes before the file watcher it
	// subscribes to and the worker pool.
	EndAssetRegistry();
	// Then the game module (design §6.1, §6.7: exit is a module unload too), through its barrier, while everything else
	// a listener releases - the type and component registries, the worker pool it drains - still stands. The host has
	// destroyed what holds its code.
	if (GameModule)
	{
		GameModule->Unload();
		GameModule.reset();
	}
	CoreReleaseListener.reset();

	// The exact reverse of StartUp, with the GPU idle first: the UI backend and the renderer
	// release resources the last frames may still be using.
#if !defined(FRT_HEADLESS)
	if (Graphics)
	{
		// A host leaving through an exception may have left the frame mid-recording.
		Graphics->Renderer->AbandonFrame();
		Graphics->Renderer->FlushCommandQueue();
		Graphics->Ui->ShutDown();
		Graphics->Ui.reset();
		Graphics->Renderer.reset();
		Graphics->Window.reset();
		Graphics.reset();
	}
#endif
	HeadlessMaterials.reset();
	// The asset stage's stand-ins, after the renderer, where the stage's ShutDown will be (M6 decision 6).
	ModuleAssets.reset();
	Assets.reset();
	// After the renderer, whose libraries subscribe to it; the input actions (a member, destroyed
	// later) end theirs first. Ends every subscription left.
	InputActions.SetFileWatcher(nullptr);
	FileWatcher.reset();
#if FRT_WITH_DEV_TOOLS
	paths::SetShaderRootOverride({});
	if (MountTable)
	{
		paths::SetMountTable(nullptr);
		MountTable.reset();
	}
#endif
	Clock.reset();
	// After the renderer, whose decodes it may still be running: drains (drops what is queued, waits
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
	// and maps right here, before this frame's input is evaluated; materials and shader programs are
	// marked and read again before the scene is drawn - before the host's simulation and extraction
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
#if FRT_WITH_DEV_TOOLS
	if (AssetRegistry)
	{
		// What those completions brought the registry (scan batches, Analyze results) is committed this frame,
		// at most its frame budget of it (Assets/AssetRegistry.h).
		FRT_CPU_SCOPE("Assets.Registry");
		AssetRegistry->Pump();
	}
#endif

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
	frt_assert(Assets);
	return *Assets;
}

assets::CLoadSet& CEngine::GetModuleAssets ()
{
	frt_assert(ModuleAssets);
	return *ModuleAssets;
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
