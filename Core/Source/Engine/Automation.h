#pragma once

#include <filesystem>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Math/Math.h"


namespace frt
{
class CEngine;
class CWorldScene;
}

namespace frt::graphics
{
class CRenderView;
}

namespace frt::config
{
class CConfig;
}


namespace frt
{
/**
 * Scripted runs for capture-based testing and benchmarking, driven by [Automation] keys
 * (usually -Automation:Key=Value on the command line):
 *   CaptureFrame / CapturePath / CaptureHdr  PNG (+ linear PFM) of the view at a frame; the log
 *                                            line prints the camera pose for reference renders
 *   CaptureTimeoutFrames                     how long past CaptureFrame a capture may wait for
 *                                            the asset manager to be idle, texture streaming
 *                                            included (default 600; then the run fails)
 *   ExitFrame                                quit once that frame is reached and captures are written
 *   ProfileFrames                            average GPU scope times over the frames before exit
 *   CameraMove / CameraTurn / Motion*Frame   deterministic camera motion (ghosting tests)
 *   TimeOfDayFrame / TimeOfDayValue          a lighting change mid-run (lag tests)
 *   ReloadGameModuleAtFrame                  at that frame the Launcher reloads the game module along
 *                                            the path a newer build takes (EndPlay, the game and the
 *                                            world reset, ReloadGameModule, BuildWorld, BeginPlay;
 *                                            M6 decision 27); no file is touched. Builds with game
 *                                            hot reload only (FRT_WITH_GAME_HOT_RELOAD)
 *   DeterministicStreaming                   default true; false streams textures and loads assets as
 *                                            interactive runs do (captures are then not repeatable);
 *                                            with it, a GPU texture batch not reported within 30 s
 *                                            fails the run (exit code 1, M8 decision 9)
 *   Visible                                  the window of any scripted run, smoke tests included, on
 *                                            the screen to watch it; still never activated (below)
 * Update runs once per frame after the frame's camera was taken, so motion lands a frame later -
 * captures depend on that timing.
 *
 * Scripted runs repeat: the world steps by a fixed time per frame (the host sets that up), and
 * textures become resident on frames that depend only on when they were requested (the asset
 * manager's deterministic mode, which the GpuTextures pool follows since M8: decision 9), not on
 * load or I/O timing. That matters long after
 * loading: temporal histories (TAA, denoiser) keep a trace of every earlier frame, so a texture
 * arriving one frame later changes a capture taken hundreds of frames after. Raster captures of
 * identical binaries are bit-identical; path-traced ones still vary very slightly, as the
 * radiance cache inserts with GPU atomics. A capture waits for streaming to finish: it is taken
 * on the first frame from CaptureFrame on with the asset manager idle - every registered pool, the
 * GpuTextures pool included (CGpuScene::IsStreamingIdle; M6 decision 41, M8 decision 15) - so an
 * asynchronous load never races a capture. The asset
 * manager streams deterministically too (CStreamableManager's deterministic mode, §8.10), from the
 * asset stage's start, before the fonts and the first BuildWorld load (IsDeterministicStreaming).
 *
 * Scripted runs see only what they were started with (design §5.4, §13.5): CEngine::StartUp applies
 * ApplyScriptedRunRules to every run IsScriptedRun recognises - one with an [Automation] key that
 * makes it scripted, or the editor's smoke test ([Editor] SmokeTest) - before anything is created
 * from the config. [Assets] Watch=0: no file is reloaded behind the run's back (the file watcher
 * starts disabled; a smoke step that edits files turns it on for itself). [Assets] EngineWritable=0: no
 * scripted run writes the engine checkout's /Engine. [Assets] ReadOnly=1: the asset system writes nothing - no
 * meta, snapshot, journal or Rules.cache - and takes no writer lock. The one exception is the smoke test's file
 * edits on a scratch copy (IsScratchEditRun, the same decision the smoke test's BeginFileEdits makes; FRT.bat
 * verify makes the copy with FRT.bat new): that run is the copy's writer, so its lifecycle creates the meta of
 * the file it adds through the copy's VCS provider (edit [4]).
 *
 * Scripted runs also keep out of the way of whoever works at the desktop while they run: CEngine::StartUp opens their
 * window on no monitor and never activates it (EWindowPresence::OffScreen, Window.h), or with [Automation] Visible=1
 * on the screen, still never activated or raised (NoActivate). No such window takes the keyboard focus, comes to the
 * front or maximizes: a maximize (the editor's, as it opens a project) and the editor's fullscreen give it the sizes
 * they would give on screen without the states that only activation brings, so every capture is the size it would
 * be on screen. Posted input (the smoke test's keys) needs no focus.
 *
 * Nor does a scripted run ever stop at a dialog: CEngine::StartUp calls platform::ExitOnCrash first, so a crash (an
 * access violation, a failed frt_assert or C assert(), an abort) ends it at once with CrashExitCode after one line on
 * stderr, and a message that would be a message box prints instead (platform::ShowErrorMessage). A debugger attached
 * before the crash still sees it first.
 */
class FRT_CORE_API CAutomation
{
public:
	// The exit code of a scripted run that crashed (platform::ExitOnCrash; FRT.bat verify reports it as a crash). The
	// others: 0 passed, 1 failed (it could not start, a capture failed, or an exception reached the host), 2 the smoke
	// test's checks failed (Editor/Source/EditorSmokeTest.h).
	static constexpr int32 CrashExitCode = 3;

	// The run Config describes is scripted: an [Automation] key that makes a run scripted (IsActive),
	// or [Editor] SmokeTest.
	[[nodiscard]] static bool IsScriptedRun (const config::CConfig& Config);
	// The editor smoke test's file edits on a scratch copy (Editor/Source/EditorSmokeTest.h): [Editor] SmokeTest and
	// SmokeTestEdits on, a project (ProjectDir; empty: none) and a [Render] ShaderRoot directory (a dev build's, which
	// alone reads it) both outside EngineDir as the disk resolves them (platform::IsAtOrBelowResolved). The one run
	// ApplyScriptedRunRules leaves writable, and the one whose files the smoke test edits.
	[[nodiscard]] static bool IsScratchEditRun (const config::CConfig& Config, const std::filesystem::path& ProjectDir,
		const std::filesystem::path& EngineDir);
	// Forces what every scripted run runs with, as overrides (never saved): [Assets] Watch=0, [Assets] EngineWritable=0
	// and, unless IsScratchEditRun, [Assets] ReadOnly=1. Before anything reads them (CEngine::StartUp, right after the
	// command line), for the opened project and this engine (the paths overload; the other passes them explicitly).
	static void ApplyScriptedRunRules (config::CConfig& Config);
	static void ApplyScriptedRunRules (config::CConfig& Config, const std::filesystem::path& ProjectDir, const std::filesystem::path& EngineDir);
	// The run streams deterministically: an [Automation] key that makes it scripted, and DeterministicStreaming (default
	// true). CEngine::StartUp switches the asset stage's manager to deterministic mode with it, before anything loads.
	[[nodiscard]] static bool IsDeterministicStreaming (const config::CConfig& Config);

	// Reads the [Automation] keys; a scripted run also switches the asset manager to deterministic mode
	// (CAssetStage::SetDeterministic), which the GpuTextures pool follows.
	void Configure (CEngine& Engine, const CWorldScene& World);

	// True when any [Automation] key is set: the run is scripted.
	bool IsActive () const { return bActive; }
	// [Automation] ReloadGameModuleAtFrame names Frame (M6 decision 27): the host reloads the game module now.
	[[nodiscard]] bool IsReloadFrame (uint64 Frame) const { return ReloadGameModuleAtFrame >= 0 && static_cast<uint64>(ReloadGameModuleAtFrame) == Frame; }

	// View may be null (headless): captures and GPU profiling are then skipped.
	void Update (CEngine& Engine, CWorldScene& World, graphics::CRenderView* View, float RealDeltaSeconds);

private:
	bool bActive = false;
	int64 CaptureFrame = -1;
	int64 CaptureTimeoutFrames = 600;
	int64 ExitFrame = -1;
	bool bCaptureHdr = true;
	bool bCaptureRequested = false;
	std::filesystem::path CapturePath;
	int64 ProfileFrames = 0;
	Vector3f CameraMove = Vector3f::ZeroVector;     // camera-local metres per frame
	Vector3f CameraTurn = Vector3f::ZeroVector;     // pitch, yaw, roll radians per frame
	int64 MotionStartFrame = 0;
	int64 MotionEndFrame = -1;                       // -1: until exit
	bool bMotion = false;
	int64 TimeOfDayFrame = -1;
	float TimeOfDayValue = 0.5f;
	int64 ReloadGameModuleAtFrame = -1;
	bool bDeterministic = false;           // DeterministicStreaming in a scripted run (Configure)
	uint32 SeenReportTimeouts = 0u;        // the GpuTextures pool's ReportTimeouts at the last Update (decision 9)
	std::vector<std::pair<FString, std::pair<double, uint32>>> Profile;
	double CpuFrameMs = 0.0;
	uint32 CpuFrames = 0u;
};
}
