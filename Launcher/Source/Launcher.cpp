/**
 * The launcher: the runtime host. Loads the game module named by the config, gives it one
 * world and one view straight into the swap chain, and runs the frame. The debug tools are an
 * overlay (I toggles them). With FRT_HEADLESS: no window, renderer or UI, the same simulation.
 * With FRT_WITH_GAME_HOT_RELOAD a newer build of the game module replaces the running game: the
 * world is built again by the new code, and play begins again ([Automation]
 * ReloadGameModuleAtFrame takes that path at a frame of a scripted run).
 *
 * The asset stage (Engine/AssetStage.h) serves the game: the first BuildWorld waits for the asset
 * registry's initial scan; each world has a load set of its own (SGameContext::WorldAssets) and
 * the module the engine's (ModuleAssets); BuildWorld, BeginPlay and a module reload are loading
 * phases (design §8.11).
 */
#include "Engine/HostEntry.h"

#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>

#include "EnginePaths.h"
#include "Exception.h"
#include "GameInstance.h"
#include "WorldScene.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Engine/AssetStage.h"
#include "Engine/Automation.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Engine/LaunchConfig.h"
#include "Input/InputSystem.h"
#include "Log/Log.h"
#include "Platform/Timestamp.h"
#include "Project/Project.h"

#if !defined(FRT_HEADLESS)
#include "imgui.h"
#include "Window.h"
#include "Graphics/Render/Renderer.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Graphics/Render/Scene/WorldExtraction.h"
#include "UI/DebugTools.h"
#endif


namespace frt
{
namespace
{
// How often a newer build of the game module is looked for.
constexpr std::chrono::milliseconds GamePollInterval(250);

int RunGameLoop (CEngine& Engine)
{
	// The engine's: loaded in StartUp, reloaded through it (CEngine::ReloadGameModule).
	const CGameModule& Module = Engine.GetGameModule();
	config::CConfig& config = Engine.GetConfig();
	const input::CInputSystem& device = Engine.GetInput();
	std::cout << "Working path: " << FString::FromPath(std::filesystem::current_path()) << std::endl;

	CAssetStage& stage = *Engine.GetAssetStage();
	assets::CStreamableManager& streaming = Engine.GetAssets().GetStreamableManager();

	// Replaced together on a hot reload: the world's component pools are the game module's
	// code as much as the game is. Each built world has its load set (SGameContext::WorldAssets,
	// design §10.5), made with it and emptied and dropped once the world is gone: declared first,
	// so it outlives both.
	std::unique_ptr<assets::CLoadSet> worldAssets;
	std::unique_ptr<CWorldScene> world;
	std::unique_ptr<GameInstance> game;
	const auto makeContext = [&]
	{
		return SGameContext { *world, Engine.GetAssets(), *worldAssets, Engine.GetModuleAssets(), Engine.GetMaterials(),
			Engine.GetInputActions(), config };
	};
	CAutomation automation;

	// A new world, built by a new game; an empty one if there is no game. BuildWorld is a loading phase (§8.11): what it
	// requests loads as one batch, and the phase's end waits for it.
	const auto buildGame = [&]
	{
		worldAssets = std::make_unique<assets::CLoadSet>("World");
		world = std::make_unique<CWorldScene>();
		world->Initialize();
		game = Module.IsLoaded() ? Module.CreateGame() : nullptr;
		if (!game)
		{
			return false;
		}
		// The game's own time, its loads included (FRT.bat verify reports it beside the registry's wait before the first one).
		const uint64 start = platform::ReadTimestamp();
		{
			assets::SLoadingPhaseScope phase = streaming.BeginLoadingPhase("BuildWorld");
			game->BuildWorld(makeContext());
#if !defined(FRT_HEADLESS)
			// The portals' visualisation quads, inside the phase, so extraction makes nothing (M9b decision 23). A headless
			// host extracts nothing and builds none.
			graphics::BuildPortalMeshes(*world);
#endif
		}
		log::Info("world", "BuildWorld: {:.1f} ms", platform::TimestampToMilliseconds(platform::ReadTimestamp() - start));
		ApplySceneLaunchConfig(config, *world);
		world->Clock.bPaused = config.Get("Scene", "PauseWorld", false);
		return true;
	};
	const auto beginPlay = [&]
	{
		if (automation.IsActive())
		{
			// Scripted runs are frame-indexed: every simulated frame advances the same game time.
			world->Clock.FixedDeltaSeconds = 1.0f / 60.0f;
		}
		assets::SLoadingPhaseScope phase = streaming.BeginLoadingPhase("BeginPlay");
		game->BeginPlay(makeContext());
	};
	// The world goes with its game (EndPlay first): everything holding the game module's code, then what it loaded.
	const auto dropGame = [&]
	{
		if (game)
		{
			game->EndPlay(makeContext());
		}
		game.reset();
#if !defined(FRT_HEADLESS)
		// The world's GPU data may still be in flight.
		Engine.GetRenderer()->FlushCommandQueue();
#endif
		world.reset();
		worldAssets.reset();
	};

	// The first world waits for the registry's initial scan (design §5.4: game code never sees "unknown"; M6 decision 52:
	// the manager's PumpUntil, with the registry's progress lines). A hot reload waits inside CEngine::ReloadGameModule, for
	// the records of the types that changed.
	(void)stage.WaitBeforeBuildWorld();
	const bool bFirstBuilt = buildGame();
	// The first BuildWorld ran: the stage says once what it loaded when it is first idle ("[assets] idle at frame").
	stage.NoteWorldBuilt();
	if (!bFirstBuilt)
	{
		std::cout << "The game module could not create its game" << std::endl;
		dropGame();
		return 1;
	}
	automation.Configure(Engine, *world);

#if !defined(FRT_HEADLESS)
	graphics::CRenderer& renderer = *Engine.GetRenderer();
	ApplyRenderLaunchConfig(config, renderer);
	// The standalone game draws one view, straight into the swap chain.
	graphics::CRenderView* view = renderer.CreateView({ "Main", graphics::EViewTarget::BackBuffer });
	view->SetRenderMode(Engine.GetUserSettings().DisplaySettings.RenderMode);
	ApplyViewLaunchConfig(config, *view);

	CDebugTools tools;
	tools.SetCameraHome(world->Camera.Transform);
	graphics::SRenderExtractOptions extract;
	bool bShowUi = config.Get("Display", "ShowUi", true);
	bool bUiOwnsDrag = false;
#endif

	beginPlay();
	std::chrono::steady_clock::time_point nextGamePoll = std::chrono::steady_clock::now() + GamePollInterval;

	while (Engine.PumpMessages())
	{
		const float deltaSeconds = Engine.BeginFrame();

#if FRT_WITH_GAME_HOT_RELOAD
		// Between frames, everything holding the old build's code goes before the engine reloads
		// the module (CGameModule, through its release barrier; design §9.4). A build that does not
		// load leaves an empty world, and the next build is tried again. [Automation]
		// ReloadGameModuleAtFrame takes the same path at its frame (M6 decision 27).
		bool bNewerBuild = false;
		if (std::chrono::steady_clock::now() >= nextGamePoll)
		{
			nextGamePoll = std::chrono::steady_clock::now() + GamePollInterval;
			bNewerBuild = Module.HasNewerBuild();
		}
		const bool bScriptedReload = automation.IsReloadFrame(Engine.GetFrameIndex());
		if (bNewerBuild || bScriptedReload)
		{
			const FString name = Module.GetName();
			if (bScriptedReload)
			{
				std::cout << "[launcher] reloading game module '" << name << "' at frame " << Engine.GetFrameIndex()
					<< " ([Automation] ReloadGameModuleAtFrame)" << std::endl;
			}
			else
			{
				std::cout << "[launcher] new build of game module '" << name << "', reloading" << std::endl;
			}
			const SAssetStageFigures figures = stage.GetFigures();
			const uint64 reloadStart = platform::ReadTimestamp();
			dropGame();
			bool bBuilt = false;
			double reloadMs = 0.0;
			{
				// The module reload is a loading phase (§8.11): the resume's loads and the new world's are waited for at its end.
				assets::SLoadingPhaseScope phase = streaming.BeginLoadingPhase("ModuleReload");
				Engine.ReloadGameModule();
				bBuilt = buildGame();
				reloadMs = platform::TimestampToMilliseconds(platform::ReadTimestamp() - reloadStart);
				if (bBuilt)
				{
					beginPlay();
				}
			}
			// Unload, load and the new world's BuildWorld, as the editor logs it; what the reload loaded, built, read, uploaded
			// and revived comes once the rebuilt world has rendered its frames (below).
			log::Info("module", "reload: {:.1f} ms", reloadMs);
			// M9a decision 44: the stage prints it at the end of the rebuilt world's fourth rendered frame (its first scene
			// Update is frame 1; a BLAS compaction requested there runs at frame 4), without a renderer after the first frame.
#if !defined(FRT_HEADLESS)
			stage.ArmModuleReloadLine(figures, [&renderer] { return renderer.GetScene().GetUpdateCount(); });
#else
			stage.ArmModuleReloadLine(figures, {});
#endif
			if (bBuilt)
			{
				std::cout << "[launcher] game module '" << name << "' reloaded" << std::endl;
			}
			else
			{
				std::cout << "[launcher] no game until another build of '" << name << "' loads" << std::endl;
			}
#if !defined(FRT_HEADLESS)
			tools.SetCameraHome(world->Camera.Transform);
			renderer.ResetAccumulation();
#endif
		}
#endif

		SGameFrame frame;
		frame.RealDeltaSeconds = deltaSeconds;
		frame.GameDeltaSeconds = world->Clock.Advance(deltaSeconds);

		// Ctrl is the UI's modifier (Ctrl+Wheel zoom): it outranks every other binding. Keys typed
		// into a text field, and a right-drag that started over a debug panel, belong to the UI.
		const bool bCtrlDown = device.IsKeyDown(input::KeyCode::LeftCtrl) || device.IsKeyDown(input::KeyCode::RightCtrl);
#if !defined(FRT_HEADLESS)
		const ImGuiIO& io = ImGui::GetIO();
		const bool bTyping = io.WantTextInput;
		if (device.WasMouseButtonPressed(input::EMouseButton::Right))
		{
			bUiOwnsDrag = bShowUi && io.WantCaptureMouse;
		}
		else if (!device.IsMouseButtonDown(input::EMouseButton::Right))
		{
			bUiOwnsDrag = false;
		}
#else
		const bool bTyping = false;
		const bool bUiOwnsDrag = false;
#endif
		if (!bCtrlDown && !bTyping)
		{
			if (!bUiOwnsDrag)
			{
				frame.Input.Device = &device;
				frame.Input.LookDelta = device.GetMouseDelta();
			}
#if !defined(FRT_HEADLESS)
			const Vector2f windowSize = Engine.GetWindow()->GetWindowSize();
			frame.Input.ViewAspect = math::Max(windowSize.x, 1.0f) / math::Max(windowSize.y, 1.0f);

			if (device.WasKeyPressed(input::KeyCode::F2))
			{
				// Raster preview <-> path tracing (Hybrid is an alias of path tracing).
				const graphics::ERenderMode mode = view->GetRenderMode() == graphics::ERenderMode::Raster ? graphics::ERenderMode::Raytracing : graphics::ERenderMode::Raster;
				Engine.GetUserSettings().DisplaySettings.RenderMode = mode;
				view->SetRenderMode(mode);
			}
			if (device.WasKeyPressed(input::KeyCode::I))
			{
				bShowUi = !bShowUi;
			}
#endif
			if (device.WasKeyPressed(input::KeyCode::Space) && !device.IsMouseButtonDown(input::EMouseButton::Right))
			{
				world->Clock.bPaused = !world->Clock.bPaused;
			}
		}

#if !defined(FRT_HEADLESS)
		ImGui::DockSpaceOverViewport(0, ImGui::GetMainViewport(), ImGuiDockNodeFlags_PassthruCentralNode);
		const CDebugTools::SContext toolsContext { Engine, *world, *view, world->Camera, extract };
		tools.Update(toolsContext, deltaSeconds);
		if (bShowUi)
		{
			tools.Draw(toolsContext);
		}
#endif

		if (game)
		{
			game->Tick(makeContext(), frame);
		}
		world->Update(frame.GameDeltaSeconds);

#if !defined(FRT_HEADLESS)
		// Described after the world's update, so the renderer sees this frame's transforms. The
		// camera is taken now: automation moves it next, landing a frame later by design.
		ExtractRenderScene(*world, extract, renderer.GetScene());
		if (world->bAccumulationDirty)
		{
			renderer.ResetAccumulation();
			world->bAccumulationDirty = false;
		}
		const SViewToRender views[] = { { view, graphics::MakeCameraView(world->Camera) } };
		if (renderer.IsReadyToRender())
		{
			automation.Update(Engine, *world, view, deltaSeconds);
		}
		Engine.RenderFrame(views);
#else
		automation.Update(Engine, *world, nullptr, deltaSeconds);
#endif
	}

	dropGame();
#if !defined(FRT_HEADLESS)
	renderer.DestroyView(view);
#endif
	return Engine.GetExitCode();
}
}

int RunLauncher ()
{
	// The game to run: its project names the module and holds the content and config.
	FString error;
	const std::filesystem::path projectFile = project::FindProjectToRun(true, &error);
	project::SProjectDescriptor gameProject;
	if (projectFile.empty() || !project::SProjectDescriptor::Load(projectFile, gameProject, &error))
	{
		ReportStartupError(error.IsEmpty()
			? "No project to run. Start the launcher with -Project=<project file>, or from a project's directory."
			: error);
		return 1;
	}
	paths::SetProject(gameProject);

	SEngineDesc desc;
	desc.WindowTitle = gameProject.Name;
	desc.UiIniPath = paths::GetLocalDir() / "Launcher" / "imgui.ini";
	// The game, loaded by the engine before the asset stage (design §6.1).
	desc.bConfiguredGameModule = true;
	CEngine engine;
	if (!engine.StartUp(desc))
	{
		// Why, when StartUp knows (the asset stage's: no cooked registry - make a package with FRT.bat package - a refused
		// one, no I/O backend); a failure already reported where it happened leaves it empty.
		if (!engine.GetStartUpError().IsEmpty())
		{
			ReportStartupError(engine.GetStartUpError());
		}
		return 1;
	}

	int exitCode = 1;
	{
		if (engine.GetGameModule().IsLoaded())
		{
			try
			{
				exitCode = RunGameLoop(engine);
			}
			catch (const Exception& e)
			{
				std::cout << e.What() << " " << e.GetErrorCode() << " : " << e.GetErrorDescription() << std::endl;
			}
			catch (const std::exception& e)
			{
				std::cout << FString::FromUtf8Lossy(e.what()) << std::endl;
			}
			catch (...)
			{
				std::cout << "Unknown exception" << std::endl;
			}
		}
	}

	engine.ShutDown();
	return exitCode;
}
}


FRT_D3D12_AGILITY_EXPORTS

#if !defined(FRT_HEADLESS)
int APIENTRY wWinMain (_In_ HINSTANCE, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int)
#else
int main ()
#endif
{
	frt::platform::InitConsoleUtf8();
	FRT_VERIFY_REAL_PRECISION_ABI();
	return frt::RunLauncher();
}
