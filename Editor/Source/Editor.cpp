#include "Editor.h"

#include <chrono>
#include <cstdio>
#include <span>
#include <thread>
#include <utility>

#include "imgui.h"
#include "imgui_internal.h"   // ending a field's editing

#include "EnginePaths.h"
#include "GameInstance.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Window.h"
#include "WorldScene.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Engine/AssetStage.h"
#include "Engine/Automation.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Engine/LaunchConfig.h"
#include "Graphics/Render/Renderer.h"
#include "Graphics/Render/RenderView.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Input/InputSystem.h"
#include "Log/Log.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"
#include "Project/Project.h"
#include "UI/ImGuiLayer.h"
#include "Unicode/DisplayText.h"

#include "EditorContext.h"
#include "EditorSmokeTest.h"
#include "MainToolbar.h"
#include "ToolProcess.h"


namespace frt::editor
{
namespace
{
constexpr int32 SceneIndex = static_cast<int32>(EViewportTarget::Scene);
constexpr int32 GameIndex = static_cast<int32>(EViewportTarget::Game);

// Frame pacing while another application has the foreground (Unreal's "use less CPU when in
// background"): the editor keeps running, at a fraction of the cost.
constexpr std::chrono::milliseconds BackgroundFrameSleep(33);

// Play mode tints the editor's chrome (Unity's play mode tint): it is never mistaken for edit
// mode, where changes are kept.
// Strong on purpose: the dark theme leaves little to multiply.
constexpr float PlayTint[3] = { 0.72f, 0.85f, 1.60f };
// How long a notice stays in the toolbar.
constexpr double NoticeSeconds = 8.0;
// How often the game module's build is looked at: a few times a second is immediate to a
// person, and a file's time costs a worker next to nothing.
constexpr double GamePollSeconds = 0.25;

bool HasAnyModifier (SFlags<input::EInputModifier> Modifiers)
{
	return Modifiers.Flags != 0u;
}
}


CEditor::CEditor (CEngine& InEngine)
	: Engine(InEngine)
	, Module(InEngine.GetGameModule())
	, EditWorldAssets(std::make_unique<assets::CLoadSet>("World"))
	, Play(InEngine)
	, Viewports { { EViewportKind::Scene, "Scene" }, { EViewportKind::Game, "Game" } }
	, DocumentHost(InEngine)
	, Documents(&DocumentHost)
	, Panels(InEngine)
	, Closing(
		Documents, [this] (EditorDialog_D Dialog, DialogQueue_T::Answer_T OnAnswer, DialogQueue_T::Change_T OnChanged)
	{
		Dialogs.Ask(std::move(Dialog), std::move(OnAnswer), std::move(OnChanged));
		// It may be closed by its taskbar button while it is minimized or behind another program.
		Engine.GetWindow()->BringForward();
	})
	, CommandLine([this] (EditorDialog_D Dialog, DialogQueue_T::Answer_T OnAnswer)
	{
		Dialogs.Ask(std::move(Dialog), std::move(OnAnswer));
	}, [this] { Closing.CloseNow(); })
	, AssetStateFile(&InEngine.GetWorkerPool())
{}

CEditor::~CEditor ()
{
	ShutDown();
}

bool CEditor::StartUp ()
{
	frt_assert(!bStarted && Engine.HasGraphics());
	config::CConfig& config = Engine.GetConfig();
	graphics::CRenderer& renderer = *Engine.GetRenderer();

	// Game code never sees "unknown" (design §5.4): the first world is built once the registry's initial scan is
	// complete - the asset manager's PumpUntil, with the registry's progress lines (M6 decision 52). A module reload waits
	// for the records of the types that changed inside CEngine::ReloadGameModule.
	CAssetStage& stage = *Engine.GetAssetStage();
	(void)stage.WaitBeforeBuildWorld();
	const bool bBuilt = BuildEditWorld();
	// The first BuildWorld ran: the stage says once what it loaded when it is first idle ("[assets] idle at frame").
	stage.NoteWorldBuilt();
	if (!bBuilt)
	{
		return false;
	}
	// Decision 25: after a module reload, every document with unsaved edits builds them again over the new types (the
	// barrier released the types their builds were made of).
	stage.SetDirtyDocumentsHook([this] { Engine.GetAssetStage()->UpdateTransientBuilds(Documents, true); });
	StartAssetCommands();
	ApplyRenderLaunchConfig(config, renderer);

	// The Scene view starts where the game's camera is, then goes its own way.
	SceneCamera = EditWorld->Camera;
	Tools.SetCameraHome(EditWorld->Camera.Transform);
	// The game's display settings panel would drive the editor's own window.
	Tools.bShowDisplaySettings = false;

	for (CViewportPanel& viewport : Viewports)
	{
		viewport.Create(renderer);
		viewport.GetView().SetRenderMode(Engine.GetUserSettings().DisplaySettings.RenderMode);
		ApplyViewLaunchConfig(config, viewport.GetView());
	}

	if (config.Get("Editor", "SmokeTest", false))
	{
		SmokeTest = std::make_unique<CEditorSmokeTest>(config);
		// Scripted runs start from the default layout and leave the user's alone. The layout is
		// read on the first frame, which has not happened yet.
		Engine.GetUi()->DisableIniFile();
		// In percent; without it the monitor's scale and the zoom count, as for a person.
		Engine.GetUi()->SetScaleOverride(config.Get("Editor", "SmokeTestScale", 0.0f) / 100.0f);
	}
	if (paths::HasProject() && !CAutomation::IsScriptedRun(config))
	{
		AssetState = AssetStateFile.Load(paths::GetLocalDir() / "Editor" / "AssetEditor.yml");
		Panels.Restore(AssetState);
	}
	CWindow& window = *Engine.GetWindow();
	CloseRequested = window.CloseRequestEvent.Add([this] { ExecuteOnceTyped(EEditorCommand::Exit); });
	if constexpr (ContentBrowserPanel_T::kbShown)
	{
		window.AcceptDroppedFiles();
		FilesDropped =
			window.PostDropFilesEvent.Add([this] (const DroppedFiles_D& Dropped) { DroppedFiles = Dropped; });
	}

	// Shipped bindings, then the user's overrides - a scripted run's own, so that it neither
	// depends on nor touches the user's.
	Input.Load(
		paths::GetEngineDir() / "Editor" / "Config" / "EditorInput.ini",
		SmokeTest ? SmokeTest->GetOutputDir() / "EditorInput.ini" : paths::GetEditorUserDir() / "EditorInput.ini",
		Engine.GetFileWatcher());
	ApplyInputConfig(true);
	bStarted = true;
	return true;
}

void CEditor::ShutDown ()
{
	if (!bStarted)
	{
		return;
	}
	// The hook reads the documents, which go below.
	if (CAssetStage* stage = Engine.GetAssetStage())
	{
		stage->SetDirtyDocumentsHook({});
	}
	CWindow& window = *Engine.GetWindow();
	window.CloseRequestEvent.Remove(CloseRequested);
	window.PostDropFilesEvent.Remove(FilesDropped);
	AssetStateFile.Flush(AssetState);
	// First, while everything the panels' jobs read still stands.
	Dialogs.ShutDown();
	Panels.ShutDown();
	// The commands write what the documents and the selection hold.
	window.PostGainFocusEvent.Remove(FocusGained);
	if (CAssetStage* stage = Engine.GetAssetStage())
	{
		stage->StopAssetCommands();
	}
	// A first check-out on the pool uses a VCS provider: waited for before the registry and the providers go.
	Documents.ShutDown();
	if (const size_t dirty = Documents.GetDirtyDocuments().size(); dirty != 0u)
	{
		std::printf("[editor] %u document(s) had unsaved edits; they were not saved\n", static_cast<unsigned>(dirty));
	}
	graphics::CRenderer& renderer = *Engine.GetRenderer();
	Capture.Release(window);
	renderer.FlushCommandQueue();
	Play.End();
	for (CViewportPanel& viewport : Viewports)
	{
		viewport.Destroy(renderer);
	}
	// Before the game module unloads: the world's component pools were instantiated in its code.
	EditWorld.reset();
	EditWorldAssets->Clear();
	SmokeTest.reset();
	bStarted = false;
}

void CEditor::StartAssetCommands ()
{
	assets::AssetCommandsDesc_D desc;
	desc.Documents = &Documents;
	desc.Selection = &Selection;
	if (CAutomation::IsScriptedRun(Engine.GetConfig()))
	{
		desc.OpenFile = [] (const std::filesystem::path& File)
		{
			log::Info("editor", "a scripted run opens no file: {}", FString::FromPath(File));
			return true;
		};
	}
	CAssetStage& stage = *Engine.GetAssetStage();
	if (stage.StartAssetCommands(desc))
	{
		// Whoever comes back to the editor may have committed, pulled or locked something meanwhile.
		FocusGained = Engine.GetWindow()->PostGainFocusEvent.Add([&stage]
		{
			if (assets::VcsStatusTable_T* table = stage.GetVcsStatusTable())
			{
				table->Request();
			}
		});
	}
}

EditorContext_H CEditor::MakeContext ()
{
	EditorContext_H context {
		Engine, Input, Panels, Dialogs, Selection, Documents, FocusedDocument, AssetState, CommandLine
	};
	if (const assets::CAssetRegistry* registry = Engine.GetAssetRegistry())
	{
		context.View = registry->Acquire();
	}
	const CAssetStage& stage = *Engine.GetAssetStage();
	context.Commands = stage.GetAssetCommands();
	context.VcsStatus = stage.GetVcsStatusTable();
	context.CodeUses = stage.GetCodeUses();
	context.DroppedFiles = DroppedFiles.Files.empty() ? nullptr : &DroppedFiles;
	return context;
}

int CEditor::Run ()
{
	CWindow& window = *Engine.GetWindow();
	while (Engine.PumpMessages())
	{
		const float realDeltaSeconds = Engine.BeginFrame();

		if (Input.ReloadIfChanged())
		{
			ApplyInputConfig(false);
		}
#if FRT_WITH_GAME_HOT_RELOAD
		// Before the commands: they act on the worlds a reload replaces.
		PollGameModule();
#endif

		// ---- commands: queued by last frame's UI, shortcuts and scripts ----
		ApplyCommands();
		ForgetClosedViewports();
		if (SmokeTest)
		{
			// After the commands: what it queues applies next frame, like a click would.
			SmokeTest->Update(*this, Engine);
		}
		CWorldScene& world = GetActiveWorld();
		// The first frames measure start-up, not frame time.
		const float frameSample = realDeltaSeconds * 1000.0f;
		FrameMilliseconds =
			Engine.GetFrameIndex() <= 2u ? frameSample : FrameMilliseconds + (frameSample - FrameMilliseconds) * 0.1f;

		// ---- UI ----
		// Focus moves before the dock space updates: its tab bars follow the focused window, so
		// a viewport restored from maximized shows its own tab on the very first frame.
		if (FocusRequest >= 0)
		{
			ImGui::SetWindowFocus(Viewports[FocusRequest].GetName().CStr());
		}
		// The bars first: they take their space from the work area the dock space then fills.
		// Submitted under a fullscreen viewport too - ImGui applies a bar's inset a frame late,
		// so a bar that comes back would cover the dock space's top row for a frame.
		DrawMainMenu();
		DrawToolbar();
		if (Layout.Draw())
		{
			FocusRequest = SceneIndex;   // a fresh layout opens on the Scene view
		}
		DrawViewports();

		// The tools inspect the viewport last used, and edit the camera it looks through.
		CViewportPanel& inspected = Viewports[ActiveViewport];
		graphics::CCamera& camera = ActiveViewport == SceneIndex ? SceneCamera : world.Camera;
		const CDebugTools::SContext tools { Engine, world, inspected.GetView(), camera, Extract };
		Tools.Update(tools, realDeltaSeconds);
		// Also under a fullscreen viewport: a docked window left out for a frame gives up its
		// dock node, and the layout would come back rearranged.
		Tools.Draw(tools);
		const EditorContext_H context = MakeContext();
		Panels.Draw(context);
		Layout.SettleFocus();
		Dialogs.Draw(context);
		DroppedFiles.Files.clear();
		Panels.Remember(AssetState);
		AssetStateFile.Update(AssetState, ImGui::GetTime());

		// ---- input: routed from what the panels reported ----
		HandleShortcuts();
		UpdateCameraInput(realDeltaSeconds);

		// ---- world ----
		if (Play.IsPlaying())
		{
			if (!Play.Tick(realDeltaSeconds, RouteGameInput()))
			{
				PostNotice("The game failed; play stopped (see the log)", true);
				Execute(EEditorCommand::Stop);
			}
		}
		else
		{
			// Edit mode simulates nothing; Finalize still propagates transforms, so edits show.
			world.Update(0.0f);
		}

		// ---- render ----
		RenderFrame();
		ApplyWindowMode();

		if (!window.IsForeground() && !SmokeTest)
		{
			std::this_thread::sleep_for(BackgroundFrameSleep);
		}
	}
	return Engine.GetExitCode();
}

void CEditor::Execute (EEditorCommand Command, EViewportTarget Viewport)
{
	Commands.push_back({ Command, static_cast<EViewportTarget>(ResolveViewport(Viewport)) });
}

void CEditor::ExecuteOnceTyped (EEditorCommand Command)
{
	if (!ImGui::GetIO().WantTextInput)
	{
		Execute(Command);
		return;
	}
	// The field ends its editing when it is drawn next, as if the focus had gone elsewhere, and its panel makes the edit then.
	ImGui::ClearActiveID();
	Held.push_back(Command);
}

void CEditor::FocusViewport (EViewportTarget Viewport)
{
	FocusRequest = ResolveViewport(Viewport);
}

void CEditor::PostNotice (FString Text, bool bError)
{
	Notice = std::move(Text);
	NoticeTime = ImGui::GetTime();
	bNoticeIsError = bError;
}

void CEditor::ApplyInputConfig (bool bInitial)
{
	const SViewportCameraSettings& settings = Input.GetCameraSettings();
	SceneCameraController.Settings = settings;
	// The configured speed is where a session starts; the wheel and the toolbar change it from
	// there. A new value in the file applies at once.
	if (bInitial || settings.Speed != ConfiguredCameraSpeed)
	{
		SceneCameraController.Speed = settings.Speed;
		ConfiguredCameraSpeed = settings.Speed;
	}

	// "F11 or Escape  exit fullscreen", from whatever is bound. Built here, not each frame: with
	// the shipped bindings it is too long for an FString to hold without allocating.
	FullscreenExitHint.Clear();
	for (const EEditorCommand command : { EEditorCommand::ToggleFullscreen, EEditorCommand::ExitFullscreen })
	{
		const FString& text = Input.GetShortcutText(command);
		if (!text.IsEmpty())
		{
			FullscreenExitHint.Append(FullscreenExitHint.IsEmpty() ? "" : " or ").Append(text);
		}
	}
	if (!FullscreenExitHint.IsEmpty())
	{
		FullscreenExitHint += "  exit fullscreen";
	}

	const std::vector<FString>& problems = Input.GetProblems();
	if (!problems.empty())
	{
		PostNotice(
			problems.size() == 1u
				? "Input config: " + problems.front()
				: FString::Format("Input config: {} problems, first: {}", problems.size(), problems.front()),
			true);
	}
	else if (!bInitial)
	{
		PostNotice("Input config reloaded", false);
	}
}

CWorldScene& CEditor::GetActiveWorld ()
{
	return Play.IsPlaying() ? *Play.GetWorld() : *EditWorld;
}

CViewportPanel& CEditor::GetViewport (EViewportTarget Target)
{
	return Viewports[ResolveViewport(Target)];
}

const CViewportPanel* CEditor::GetMaximizedViewport () const
{
	const int32 shown = FullscreenViewport >= 0 ? FullscreenViewport : MaximizedViewport;
	return shown >= 0 ? &Viewports[shown] : nullptr;
}

int32 CEditor::ResolveViewport (EViewportTarget Target) const
{
	if (Target != EViewportTarget::Active)
	{
		return static_cast<int32>(Target);
	}
	for (int32 i = 0; i < ViewportCount; ++i)
	{
		if (Viewports[i].GetFrame().bHovered)
		{
			return i;
		}
	}
	return ActiveViewport;
}

void CEditor::ApplyCommands ()
{
	// What the last frame selected, before the commands that it gave for it.
	(void)Selection.ApplyPending();
	// Editor commands are a loading phase (design §8.11): what one loads (Play's BeginPlay) is batched, and waited for at the
	// phase's end, which costs nothing when nothing was requested.
	assets::SLoadingPhaseScope phase = Engine.GetAssets().GetStreamableManager().BeginLoadingPhase("EditorCommands");
	// Swapped out first: a command may queue another, which then waits for the next frame.
	std::vector<SEditorCommand> commands;
	commands.swap(Commands);
	for (const SEditorCommand& command : commands)
	{
		ApplyCommand(command);
	}
	// The inspector's edits and its Save, Revert, Undo and Redo (SAssetCommand, M6 decision 44): at frame start too, so no
	// tree changes while a panel draws from it. Then what they changed loads (decision 25): a document's edits as a transient
	// build of its working copy, swapped into the loaded asset in a later Pump.
	NoteEditsWhilePlaying();
	(void)Documents.ApplyPending();
	UpdateClosing();
	if (!ImGui::IsAnyItemActive())
	{
		Documents.EndLostInteraction();
	}
	Engine.GetAssetStage()->UpdateTransientBuilds(Documents);
}

void CEditor::ApplyCommand (const SEditorCommand& Command)
{
	const int32 viewport = static_cast<int32>(Command.Viewport);
	switch (Command.Id)
	{
		case EEditorCommand::Play:
		{
			StartPlay();
			break;
		}
		case EEditorCommand::Stop:
		{
			StopPlay();
			break;
		}
		case EEditorCommand::TogglePlay:
		{
			Play.IsPlaying() ? StopPlay() : StartPlay();
			break;
		}
		case EEditorCommand::TogglePause:
		{
			if (Play.IsPlaying())
			{
				Play.SetPaused(!Play.IsPaused());
			}
			else
			{
				bStartPaused = !bStartPaused;
			}
			break;
		}
		case EEditorCommand::Step:
		{
			Play.Step();
			break;
		}
		case EEditorCommand::ToggleMaximize:
		{
			// From fullscreen, one step back: to whatever the editor showed before.
			if (FullscreenViewport >= 0)
			{
				FocusRequest = FullscreenViewport;
				FullscreenViewport = -1;
			}
			else if (Viewports[viewport].bOpen)
			{
				MaximizedViewport = MaximizedViewport == viewport ? -1 : viewport;
				FocusRequest = viewport;
			}
			break;
		}
		case EEditorCommand::ToggleFullscreen:
		{
			if (FullscreenViewport >= 0)
			{
				FocusRequest = FullscreenViewport;
				FullscreenViewport = -1;
			}
			else if (Viewports[viewport].bOpen)
			{
				FullscreenViewport = viewport;
				FocusRequest = viewport;
			}
			break;
		}
		case EEditorCommand::ExitFullscreen:
		{
			if (FullscreenViewport >= 0)
			{
				FocusRequest = FullscreenViewport;
				FullscreenViewport = -1;
			}
			break;
		}
		case EEditorCommand::ToggleRenderMode:
		{
			graphics::CRenderView& view = Viewports[viewport].GetView();
			view.SetRenderMode(
				view.GetRenderMode() == graphics::ERenderMode::Raster
					? graphics::ERenderMode::Raytracing
					: graphics::ERenderMode::Raster);
			break;
		}
		case EEditorCommand::ResetLayout:
		{
			Layout.RequestReset();
			MaximizedViewport = -1;
			FullscreenViewport = -1;
			for (CViewportPanel& panel : Viewports)
			{
				panel.bOpen = true;
			}
			break;
		}
		case EEditorCommand::Exit:
		{
			RequestClosing(ClosingKind_E::Exit);
			break;
		}
		case EEditorCommand::SwitchProject:
		{
			RequestClosing(ClosingKind_E::SwitchProject);
			break;
		}
		case EEditorCommand::Undo:
		case EEditorCommand::Redo:
		{
			if (assets::AssetCommands_T* commands = Engine.GetAssetStage()->GetAssetCommands())
			{
				Command.Id == EEditorCommand::Undo ? commands->Undo() : commands->Redo();
			}
			break;
		}
		case EEditorCommand::Save:
		{
			Save();
			break;
		}
		case EEditorCommand::SaveAll:
		{
			SaveAll();
			break;
		}
		case EEditorCommand::OpenAsset:
		{
			Dialogs.PickAssetToOpen();
			break;
		}
		default: Panels.Execute(Command.Id, MakeContext()); break;
	}
}

void CEditor::Save ()
{
	const assets::CDataDocument* const document = Documents.Find(FocusedDocument);
	assets::AssetCommands_T* const commands = Engine.GetAssetStage()->GetAssetCommands();
	// Behind an edit that waits, whether there is something to save is known only when the save's turn comes.
	if (commands == nullptr || document == nullptr
		|| (!document->IsDirty() && !Documents.HasPending(document->GetId())))
	{
		return;
	}
	assets::SAssetCommand save;
	save.Kind = assets::AssetCommandKind_E::Save;
	save.Items.push_back({ .Asset = document->GetId() });
	commands->Submit(std::move(save));
}

void CEditor::SaveAll ()
{
	assets::AssetCommands_T* const commands = Engine.GetAssetStage()->GetAssetCommands();
	if (commands != nullptr && (Documents.HasPending() || !Documents.GetDirtyDocuments().empty()))
	{
		assets::SAssetCommand save;
		save.Kind = assets::AssetCommandKind_E::Save;
		commands->Submit(std::move(save));
	}
}

void CEditor::RequestClosing (ClosingKind_E Kind)
{
	Closing.Request(Kind, !CAutomation::IsScriptedRun(Engine.GetConfig()) || Dialogs.HasAnswer());
}

void CEditor::UpdateClosing ()
{
	const ClosingKind_E now = Closing.Update(Engine.GetAssetStage()->GetAssetCommands());
	if (now == ClosingKind_E::None)
	{
		return;
	}
	if (now == ClosingKind_E::SwitchProject)
	{
		if (CAutomation::IsScriptedRun(Engine.GetConfig()))
		{
			log::Info("editor", "a scripted run starts no project manager");
		}
		else if (!StartDetached(platform::GetExecutablePath(), "-ProjectManager", paths::GetEngineDir()))
		{
			PostNotice("Cannot start the project manager", true);
			return;
		}
	}
	Engine.RequestQuit(0);
}

void CEditor::EditEngineContent ()
{
	if (CAssetStage::RequestEngineOwnerMode(Engine.GetConfig()))
	{
		PostNotice("Editing the engine's content applies after a restart", false);
	}
	else
	{
		PostNotice(FString::Format("Cannot write {}", FString::FromPath(Engine.GetConfig().GetUserLayerPath())), true);
	}
}

void CEditor::NoteEditsWhilePlaying ()
{
	const assets::AssetCommands_T* const commands = Engine.GetAssetStage()->GetAssetCommands();
	if (!Play.IsPlaying() || bPlayNoteShown || commands == nullptr
		|| (!Documents.HasPending() && commands->GetStatus().Ticket <= PlayTicket))
	{
		return;
	}
	bPlayNoteShown = true;
	PostNotice("Asset edits are kept when you stop. World changes are not.", false);
}

void CEditor::ForgetClosedViewports ()
{
	// A viewport closed from its tab or the View menu gives up every role it had: otherwise
	// the other one stays covered by an overlay that is no longer drawn, and commands and the
	// tools keep targeting a view that is not rendered.
	if (MaximizedViewport >= 0 && !Viewports[MaximizedViewport].bOpen)
	{
		MaximizedViewport = -1;
	}
	if (FullscreenViewport >= 0 && !Viewports[FullscreenViewport].bOpen)
	{
		FullscreenViewport = -1;
	}
	if (!Viewports[ActiveViewport].bOpen)
	{
		for (int32 i = 0; i < ViewportCount; ++i)
		{
			if (Viewports[i].bOpen)
			{
				ActiveViewport = i;
				break;
			}
		}
	}
}

bool CEditor::BuildEditWorld ()
{
	// The game authors the world's content. Its instance exists only for that: edit mode runs
	// no game code.
	EditWorld = std::make_unique<CWorldScene>();
	EditWorld->Initialize();
	const std::unique_ptr<GameInstance> builder = Module.IsLoaded() ? Module.CreateGame() : nullptr;
	if (!builder)
	{
		std::printf("[editor] no game to build the world\n");
		return false;
	}
	if (!bBuiltWorld)
	{
		bBuiltWorld = true;
		const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
		bScanCompleteAtFirstBuildWorld = registry == nullptr || registry->IsInitialScanComplete();
	}
	const SGameContext context {
		*EditWorld, Engine.GetAssets(), *EditWorldAssets, Engine.GetModuleAssets(), Engine.GetConfig()
	};
	// The game's own time, its loads included (FRT.bat verify reports it beside the registry's wait before it). BuildWorld is a
	// loading phase (design §8.11): what it requests loads as one batch, and the phase's end waits for it.
	const uint64 start = platform::ReadTimestamp();
	bool bBuilt = false;
	{
		assets::SLoadingPhaseScope phase = Engine.GetAssets().GetStreamableManager().BeginLoadingPhase("BuildWorld");
		bBuilt = CallGame("BuildWorld", [&] { builder->BuildWorld(context); });
		if (bBuilt)
		{
			// The portals' visualisation quads, inside the phase, so extraction makes nothing (M9b decision 23).
			graphics::BuildPortalMeshes(*EditWorld);
		}
	}
	log::Info("world", "BuildWorld: {:.1f} ms", platform::TimestampToMilliseconds(platform::ReadTimestamp() - start));
	if (!bBuilt)
	{
		return false;
	}
	ApplySceneLaunchConfig(Engine.GetConfig(), *EditWorld);
	return true;
}

void CEditor::PollGameModule ()
{
	const double now = ImGui::GetTime();
	if (bPollGameNow || now >= NextGamePoll)
	{
		NextGamePoll = now + GamePollSeconds;
		Module.LookForNewerBuild(std::exchange(bPollGameNow, false));
	}
	// A reload waits for what the asset repairs have in flight, a person's move too, and that may wait for git. So it comes in
	// a later frame, rather than with a frame that stands still.
	assets::CAssetRegistry* const registry = Engine.GetAssetRegistry();
	const assets::CAssetRepairs* const repairs = registry != nullptr ? registry->GetRepairs() : nullptr;
	if ((repairs == nullptr || !repairs->IsWorking()) && Module.TakeNewerBuild())
	{
		ReloadGame();
	}
}

void CEditor::ReloadGame ()
{
	const FString name = Module.GetName();
	std::printf("[editor] new build of game module '%s', reloading\n", name.CStr());
	const bool bWasPlaying = Play.IsPlaying();
	CAssetStage& stage = *Engine.GetAssetStage();
	const SAssetStageFigures figures = stage.GetFigures();
	const uint64 start = platform::ReadTimestamp();

	// Everything holding the module's code goes before it does (CGameModule): the session's
	// game instance and world, then the edit world, whose component pools the game made. Their
	// GPU data may still be in flight. Then the engine reloads it, through its release barrier
	// (CEngine::ReloadGameModule), whose resume runs the dirty documents' builds again (the hook
	// StartUp set, M6 decision 25). The reload is a loading phase (design §8.11, §9.4): the new
	// world's loads and the resume's are waited for at its end.
	StopPlay();
	Engine.GetRenderer()->FlushCommandQueue();
	EditWorld.reset();
	EditWorldAssets->Clear();

	GameProblem.Clear();
	{
		assets::SLoadingPhaseScope phase = Engine.GetAssets().GetStreamableManager().BeginLoadingPhase("ModuleReload");
		if (!Engine.ReloadGameModule())
		{
			GameProblem = FString::Format("No game: module '{}' did not load (see the log)", name);
		}
		else if (!BuildEditWorld())
		{
			GameProblem = "The game could not build its world (see the log)";
		}
	}

	// Unload, load and the new world's BuildWorld (FRT.bat verify reports it); then what the reload loaded, built, read,
	// uploaded and revived (M6 decision 27's line, M9a decision 44's counters), which the stage prints at the end of the
	// rebuilt world's fourth rendered frame: its first scene Update is frame 1, and a BLAS compaction requested there runs at
	// frame 4.
	log::Info("module", "reload: {:.1f} ms", platform::TimestampToMilliseconds(platform::ReadTimestamp() - start));
	graphics::CRenderer* const renderer = Engine.GetRenderer();
	stage.ArmModuleReloadLine(figures, [renderer] { return renderer->GetScene().GetUpdateCount(); });
	if (GameProblem.IsEmpty())
	{
		++GameReloads;
		std::printf("[editor] game module '%s' reloaded%s\n", name.CStr(), bWasPlaying ? ", play stopped" : "");
		PostNotice(bWasPlaying ? "Game reloaded, play stopped" : "Game reloaded", false);
	}
	else
	{
		// An empty world of the editor's own: half of a world is no use to edit or play.
		EditWorld = std::make_unique<CWorldScene>();
		EditWorld->Initialize();
		std::printf("[editor] %s; waiting for another build\n", GameProblem.CStr());
		PostNotice(GameProblem, true);
	}
	// Seen as it happens by whoever watches the log of a build.
	std::fflush(stdout);
	Tools.SetCameraHome(EditWorld->Camera.Transform);
	Engine.GetRenderer()->ResetAccumulation();
}

void CEditor::StartPlay ()
{
	if (Play.IsPlaying())
	{
		return;
	}
	if (!Module.IsLoaded())
	{
		PostNotice(GameProblem.IsEmpty() ? "No game is loaded" : GameProblem, true);
		return;
	}
	if (!Play.Begin(*EditWorld, bStartPaused))
	{
		PostNotice("The game failed to start (see the log)", true);
		return;
	}
	bStartPaused = false;
	const assets::AssetCommands_T* const commands = Engine.GetAssetStage()->GetAssetCommands();
	PlayTicket = commands != nullptr ? commands->GetStatus().Ticket : 0u;
	bPlayNoteShown = false;
	// Another world: no history carries over.
	Engine.GetRenderer()->ResetAccumulation();
	Engine.GetUi()->SetTint(PlayTint[0], PlayTint[1], PlayTint[2]);
	// Unity's "focus on play": the game's view comes forward, with input - reopened if it was
	// closed, and in the place of another viewport that fills the editor or the screen.
	Viewports[GameIndex].bOpen = true;
	if (MaximizedViewport >= 0)
	{
		MaximizedViewport = GameIndex;
	}
	if (FullscreenViewport >= 0)
	{
		FullscreenViewport = GameIndex;
	}
	FocusRequest = GameIndex;
}

void CEditor::StopPlay ()
{
	if (!Play.IsPlaying())
	{
		return;
	}
	Capture.Release(*Engine.GetWindow());
	// The session's world may own GPU-visible data; nothing in flight may still use it.
	Engine.GetRenderer()->FlushCommandQueue();
	Play.End();
	Engine.GetRenderer()->ResetAccumulation();
	Engine.GetUi()->SetTint(1.0f, 1.0f, 1.0f);
}

void CEditor::DrawFileMenu ()
{
	const auto shortcut = [this] (EEditorCommand Command) { return Input.GetShortcutText(Command).CStr(); };
	// FRT.bat open: the project's solution, in whatever opens .sln files - generated first if
	// there is none yet.
	if (ImGui::MenuItem("Open Solution", nullptr, false, paths::HasProject()))
	{
		if (!StartEngineTool("open --project=" + QuoteArgument(paths::GetProject().File)))
		{
			PostNotice("Cannot run the engine's FRT.bat", true);
		}
	}
	// The project manager, in a new editor; this one closes.
	if (ImGui::MenuItem("Switch Project...", shortcut(EEditorCommand::SwitchProject)))
	{
		ExecuteOnceTyped(EEditorCommand::SwitchProject);
	}
	if (Engine.GetAssetRegistry() != nullptr && !Engine.GetAssetStage()->IsEngineOwnerMode())
	{
		// Asked for in this run or before it, by a file that something else kept from working.
		const bool bAsked = Engine.GetConfig().Get("Assets", "EngineWritable", false);
		if (ImGui::MenuItem("Edit engine content", bAsked ? "after a restart" : nullptr, bAsked, !bAsked))
		{
			EditEngineContent();
		}
		ImGui::SetItemTooltip("The engine's own assets are read-only for a project; this lets it change them.");
	}
	ImGui::Separator();
	// Alt+F4 is the window's own, whatever is bound.
	if (ImGui::MenuItem("Exit", *shortcut(EEditorCommand::Exit) ? shortcut(EEditorCommand::Exit) : "Alt+F4"))
	{
		ExecuteOnceTyped(EEditorCommand::Exit);
	}
}

void CEditor::DrawEditMenu ()
{
	const assets::AssetCommands_T* const commands = Engine.GetAssetStage()->GetAssetCommands();
	// "Undo Set Damage in Weapons.frt"; the entry's id does not follow its text.
	const auto drawEntry = [this] (const char* Verb, const FString& What, bool bEnabled, EEditorCommand Command)
	{
		const FString label =
			What.IsEmpty() ? FString::Format("{0}###{0}", Verb) : FString::Format("{0} {1}###{0}", Verb, What);
		if (ImGui::MenuItem(label.CStr(), Input.GetShortcutText(Command).CStr(), false, bEnabled))
		{
			ExecuteOnceTyped(Command);
		}
	};
	const FString undo = commands != nullptr ? commands->DescribeUndo() : FString();
	const FString redo = commands != nullptr ? commands->DescribeRedo() : FString();
	drawEntry("Undo", undo, !undo.IsEmpty(), EEditorCommand::Undo);
	drawEntry("Redo", redo, !redo.IsEmpty(), EEditorCommand::Redo);
	ImGui::Separator();
	const assets::CDataDocument* const document = Documents.Find(FocusedDocument);
	drawEntry(
		"Save",
		document != nullptr ? unicode::ToDisplayText(assets::GetMountPathLeaf(document->GetMountPath())) : FString(),
		document != nullptr && document->IsDirty() && !document->IsReadOnly(), EEditorCommand::Save);
	drawEntry("Save all", {}, !Documents.GetDirtyDocuments().empty(), EEditorCommand::SaveAll);
}

void CEditor::DrawToolbar ()
{
	SToolbarState toolbar;
	toolbar.bPlaying = Play.IsPlaying();
	toolbar.bPaused = Play.IsPlaying() ? Play.IsPaused() : bStartPaused;
	if (const CWorldScene* playWorld = Play.GetWorld())
	{
		toolbar.PlaySeconds = playWorld->Clock.TotalSeconds;
		toolbar.PlayFrames = playWorld->Clock.SimulatedFrames;
	}
	toolbar.bCanPlay = Module.IsLoaded();
	if (!Notice.IsEmpty() && ImGui::GetTime() - NoticeTime < NoticeSeconds)
	{
		toolbar.Message = Notice;
		toolbar.bMessageIsError = bNoticeIsError;
	}
	else if (!GameProblem.IsEmpty())
	{
		toolbar.Message = GameProblem;
		toolbar.bMessageIsError = true;
	}
	toolbar.PlayShortcut = Input.GetShortcutText(EEditorCommand::TogglePlay);
	toolbar.PauseShortcut = Input.GetShortcutText(EEditorCommand::TogglePause);
	toolbar.StepShortcut = Input.GetShortcutText(EEditorCommand::Step);
	assets::AssetCommands_T* const commands = Engine.GetAssetStage()->GetAssetCommands();
	CommandLine.Update(commands, Closing.IsFinishing(), ImGui::GetTime(), Closing.IsClosingNow());
	const auto drawLine = [this, commands] (float Width) { CommandLine.Draw(commands, Width); };
	if (const std::optional<EEditorCommand> command = DrawMainToolbar(toolbar, drawLine))
	{
		Execute(*command);
	}
}

void CEditor::DrawMainMenu ()
{
	if (!ImGui::BeginMainMenuBar())
	{
		return;
	}
	const auto shortcut = [this] (EEditorCommand Command) { return Input.GetShortcutText(Command).CStr(); };
	if (ImGui::BeginMenu("File"))
	{
		DrawFileMenu();
		ImGui::EndMenu();
	}
	if (ImGui::BeginMenu("Edit"))
	{
		DrawEditMenu();
		ImGui::EndMenu();
	}
	if (ImGui::BeginMenu("View"))
	{
		for (int32 i = 0; i < ViewportCount; ++i)
		{
			if (ImGui::MenuItem(Viewports[i].GetName().CStr(), nullptr, &Viewports[i].bOpen) && Viewports[i].bOpen)
			{
				FocusRequest = i;
			}
		}
		Panels.DrawViewMenu();
		ImGui::Separator();
		if (ImGui::MenuItem("Maximize Viewport", shortcut(EEditorCommand::ToggleMaximize), MaximizedViewport >= 0))
		{
			Execute(EEditorCommand::ToggleMaximize);
		}
		if (ImGui::MenuItem("Fullscreen Viewport", shortcut(EEditorCommand::ToggleFullscreen), FullscreenViewport >= 0))
		{
			Execute(EEditorCommand::ToggleFullscreen);
		}
		if (ImGui::MenuItem("Toggle Path Tracing", shortcut(EEditorCommand::ToggleRenderMode)))
		{
			Execute(EEditorCommand::ToggleRenderMode);
		}
		ImGui::Separator();
		if (ImGui::MenuItem("Reset Layout", shortcut(EEditorCommand::ResetLayout)))
		{
			Execute(EEditorCommand::ResetLayout);
		}
		ImGui::EndMenu();
	}
	if (ImGui::BeginMenu("Play"))
	{
		const bool bPlaying = Play.IsPlaying();
		if (ImGui::MenuItem(
			bPlaying ? "Stop" : "Play", shortcut(EEditorCommand::TogglePlay), false, bPlaying || Module.IsLoaded()))
		{
			Execute(EEditorCommand::TogglePlay);
		}
		if (ImGui::MenuItem(
			bPlaying ? "Pause" : "Start Paused", shortcut(EEditorCommand::TogglePause),
			bPlaying ? Play.IsPaused() : bStartPaused))
		{
			Execute(EEditorCommand::TogglePause);
		}
		if (ImGui::MenuItem("Step", shortcut(EEditorCommand::Step), false, bPlaying))
		{
			Execute(EEditorCommand::Step);
		}
		ImGui::EndMenu();
	}
	ImGui::EndMainMenuBar();
}

void CEditor::DrawViewports ()
{
	const int32 shown = FullscreenViewport >= 0 ? FullscreenViewport : MaximizedViewport;
	for (int32 i = 0; i < ViewportCount; ++i)
	{
		SViewportDrawArgs args;
		if (shown >= 0)
		{
			args.Presentation = i != shown ? EViewportPresentation::Covered
				: FullscreenViewport >= 0 ? EViewportPresentation::Fullscreen
				: EViewportPresentation::Maximized;
		}
		args.bTakeFocus = FocusRequest == i;
		args.bPlaying = Play.IsPlaying();
		args.bPaused = Play.IsPaused();
		args.FrameMilliseconds = FrameMilliseconds;
		args.MaximizeShortcut = Input.GetShortcutText(EEditorCommand::ToggleMaximize).CStr();
		args.RenderModeShortcut = Input.GetShortcutText(EEditorCommand::ToggleRenderMode).CStr();
		args.FullscreenExitHint = FullscreenExitHint.CStr();
		if (i == SceneIndex)
		{
			args.CameraSpeed = &SceneCameraController.Speed;
			args.DefaultCameraSpeed = ConfiguredCameraSpeed;
		}

		const SViewportFrame& frame = Viewports[i].Draw(*Engine.GetRenderer(), args);
		if (frame.bToggleMaximize)
		{
			Execute(EEditorCommand::ToggleMaximize, static_cast<EViewportTarget>(i));
		}
		if (frame.bFocused)
		{
			ActiveViewport = i;
		}
	}
	FocusRequest = -1;
}

input::KeyFocus_D CEditor::FindKeyFocus ()
{
	using enum input::CommandScopeFlags_E;
	// A viewport is a panel like the others; the menu bar, the toolbar and a dialog leave the keys where they were.
	if (Viewports[SceneIndex].GetFrame().bFocused || Viewports[GameIndex].GetFrame().bFocused)
	{
		KeyScope = Viewport;
	}
	else if (Panels.IsOtherPanelFocused())
	{
		KeyScope = None;
	}
	else if (const input::CommandScopeFlags_E scope = Panels.GetFocusedScope(); scope != None)
	{
		KeyScope = scope;
	}
	input::KeyFocus_D focus;
	focus.Scope = KeyScope;
	// While the Scene camera navigates, the keys move it (Unreal swallows them while its camera flies). A button held in
	// the Game view is the game's input, not a navigation: Stop and Pause must still work then.
	const bool bHeld = IsItemHeld() && !Viewports[GameIndex].GetFrame().bNavigating;
	const bool bTaken = Dialogs.IsOpen() || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)
		|| ImGui::GetDragDropPayload() != nullptr || bHeld || Viewports[SceneIndex].GetFrame().bNavigating
		|| Capture.IsActive();
	// The key that closed a menu or a dialog has done its work, though nothing is open any more.
	const bool bWasTaken = std::exchange(bKeysTaken, bTaken);
	focus.bTaken = bTaken || bWasTaken;
	focus.bTextField = ImGui::GetIO().WantTextInput;
	return focus;
}

void CEditor::HandleShortcuts ()
{
	// The panels were drawn since these were given: the fields have handed over what was typed.
	for (const EEditorCommand command : std::exchange(Held, {}))
	{
		Execute(command);
	}
	for (const EEditorCommand command : Input.FindPressedCommands(Engine.GetInput(), FindKeyFocus()))
	{
		const bool bNeedsTyped = command == EEditorCommand::Save || command == EEditorCommand::SaveAll
			|| command == EEditorCommand::Exit || command == EEditorCommand::SwitchProject;
		bNeedsTyped ? ExecuteOnceTyped(command) : Execute(command);
	}
}

void CEditor::UpdateCameraInput (float RealDeltaSeconds)
{
	const input::CInputSystem& device = Engine.GetInput();
	const SViewportFrame& scene = Viewports[SceneIndex].GetFrame();
	const SViewportFrame& game = Viewports[GameIndex].GetFrame();
	const SFlags<input::EInputModifier> modifiers = device.GetModifiers();
	const bool bTyping = ImGui::GetIO().WantTextInput;

	// The Scene camera, Unreal's way. Mouse input belongs to a drag that began on the view;
	// the wheel to the view under the cursor. Flight keys need that drag and no modifier;
	// keyboard keys need the view's focus and no modifier.
	SViewportNavigationInput navigation;
	navigation.bAlt = modifiers.HasFlag(input::EInputModifier::Alt);
	navigation.bCtrl = modifiers.HasFlag(input::EInputModifier::Ctrl);
	navigation.bShift = modifiers.HasFlag(input::EInputModifier::Shift);
	if (scene.bNavigating)
	{
		navigation.Buttons = scene.NavigationButtons;
		navigation.MouseDelta = device.GetRawMouseDelta();
	}
	if ((scene.bHovered || scene.bNavigating) && !bTyping)
	{
		navigation.Wheel = device.GetMouseWheelDelta();
	}
	const bool bFlightKeys = scene.bNavigating && !HasAnyModifier(modifiers);
	const bool bKeyboardKeys = scene.bVisible && scene.bFocused && !bTyping && !HasAnyModifier(modifiers);
	for (uint8 i = 0u; i < static_cast<uint8>(EViewportKey::Count); ++i)
	{
		const EViewportKey key = static_cast<EViewportKey>(i);
		navigation.Keys[i] = (bFlightKeys && Input.IsKeyDown(EViewportKeySet::Flight, key, device))
			|| (bKeyboardKeys && Input.IsKeyDown(EViewportKeySet::Keyboard, key, device));
	}
	SceneCameraController.Update(SceneCamera, navigation, RealDeltaSeconds);

	// A right-drag on the Game view while playing: the mouse is the game's until the button is
	// released (Unreal's "capture during mouse down"). A placeholder for a cursor mode the game
	// itself will request.
	bGameLook = !scene.bNavigating && game.bNavigating && (game.NavigationButtons & viewport_button::Right) != 0u
		&& Play.IsPlaying();

	// The cursor hides and stays put while a drag navigates (Unreal), and comes back where the
	// drag started.
	const SViewportFrame& captured = scene.bNavigating ? scene : game;
	Capture.Update(*Engine.GetWindow(), scene.bNavigating || bGameLook, captured.ImageMin, captured.ImageMax);
}

SGameInput CEditor::RouteGameInput () const
{
	// Unity's rule: the game has input while its view has focus. Never while the user types
	// into a panel, navigates the Scene view, or drags something that started outside the view.
	const SViewportFrame& game = Viewports[GameIndex].GetFrame();
	const ImGuiIO& io = ImGui::GetIO();
	const bool bMouseElsewhere = ImGui::IsAnyMouseDown() && !game.bNavigating;
	const bool bHasInput = game.bVisible && game.bFocused && !io.WantTextInput && !bMouseElsewhere
		&& !Viewports[SceneIndex].GetFrame().bNavigating;

	SGameInput input;
	input.ViewAspect = Viewports[GameIndex].GetAspect();
	if (bHasInput)
	{
		const input::CInputSystem& device = Engine.GetInput();
		input.Device = &device;
		input.LookDelta = bGameLook ? device.GetRawMouseDelta() : device.GetMouseDelta();
	}
	return input;
}

void CEditor::RenderFrame ()
{
	CWorldScene& world = GetActiveWorld();
	graphics::CRenderer& renderer = *Engine.GetRenderer();

	// Described after the world's update, so the renderer sees this frame's transforms.
	graphics::ExtractRenderScene(world, Extract, renderer.GetScene());
	if (world.bAccumulationDirty)
	{
		renderer.ResetAccumulation();
		world.bAccumulationDirty = false;
	}
	// One ray-counter buffer per frame: the inspected view fills it.
	renderer.SetCountersView(&Viewports[ActiveViewport].GetView());

	// Only what is on screen is rendered: a background tab or a covered viewport costs nothing.
	SViewToRender views[ViewportCount];
	size_t count = 0u;
	if (Viewports[SceneIndex].GetFrame().bVisible)
	{
		views[count++] = { &Viewports[SceneIndex].GetView(), graphics::MakeCameraView(SceneCamera) };
	}
	if (Viewports[GameIndex].GetFrame().bVisible)
	{
		views[count++] = { &Viewports[GameIndex].GetView(), graphics::MakeCameraView(world.Camera) };
	}
	Engine.RenderFrame(std::span<const SViewToRender>(views, count));
}

void CEditor::ApplyWindowMode ()
{
	// Between frames: the window's new size reaches the swap chain through WM_SIZE right away,
	// which must not happen while a frame is being recorded.
	CWindow& window = *Engine.GetWindow();
	const bool bImmersive = FullscreenViewport >= 0;
	if (window.IsImmersive() != bImmersive)
	{
		window.SetImmersive(bImmersive);
	}
}
}
