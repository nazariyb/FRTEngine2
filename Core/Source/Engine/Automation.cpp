#include "Engine/Automation.h"

#include <DirectXMath.h>

#include <algorithm>
#include <cstdio>
#include <optional>

#include "EnginePaths.h"
#include "WorldScene.h"
#include "BuildConfig.h"
#include "Assets/Manager/AssetManager.h"
#include "Config/Config.h"
#include "Engine/AssetStage.h"
#include "Engine/Engine.h"
#include "Engine/LaunchConfig.h"
#include "Platform/FileSystem.h"

#if !defined(FRT_HEADLESS)
#include "Assets/Types/MeshType.h"
#include "Assets/Types/TextureType.h"
#include "Graphics/Render/Renderer.h"
#include "Graphics/Render/Scene/GpuScene.h"
#endif


namespace frt
{
namespace
{
// The keys that make a run scripted (IsActive), as Configure reads them.
bool HasAutomationKeys (const config::CConfig& Config)
{
	Vector3f vector = Vector3f::ZeroVector;
	return Config.Get("Automation", "CaptureFrame", -1) >= 0
		|| Config.Get("Automation", "ExitFrame", -1) >= 0
		|| ParseVector3(Config.Get("Automation", "CameraMove", ""), vector)
		|| ParseVector3(Config.Get("Automation", "CameraTurn", ""), vector)
		|| Config.Get("Automation", "TimeOfDayFrame", -1) >= 0
		|| Config.Get("Automation", "ReloadGameModuleAtFrame", -1) >= 0;
}
}


bool CAutomation::IsScriptedRun (const config::CConfig& Config)
{
	return HasAutomationKeys(Config) || Config.Get("Editor", "SmokeTest", false);
}

bool CAutomation::IsDeterministicStreaming (const config::CConfig& Config)
{
	return HasAutomationKeys(Config) && Config.Get("Automation", "DeterministicStreaming", true);
}

bool CAutomation::IsScratchEditRun (
	const config::CConfig& Config,
	const std::filesystem::path& ProjectDir,
	const std::filesystem::path& EngineDir)
{
#if FRT_WITH_DEV_TOOLS
	if (!Config.Get("Editor", "SmokeTest", false) || !Config.Get("Editor", "SmokeTestEdits", false)
		|| ProjectDir.empty() || EngineDir.empty())
	{
		return false;
	}
	const std::optional<std::filesystem::path> shaderRoot = Config.Get("Render", "ShaderRoot", "").TryToPath();
	std::error_code ec;
	if (!shaderRoot.has_value() || shaderRoot->empty() || !std::filesystem::is_directory(*shaderRoot, ec))
	{
		return false;   // the engine's own shaders (CEngine::StartUp ignores a ShaderRoot that is no directory)
	}
	return !platform::IsAtOrBelowResolved(ProjectDir, EngineDir)
		&& !platform::IsAtOrBelowResolved(*shaderRoot, EngineDir);
#else
	// No [Render] ShaderRoot: the shaders are the engine's, which the smoke test never edits.
	(void)Config;
	(void)ProjectDir;
	(void)EngineDir;
	return false;
#endif
}

void CAutomation::ApplyScriptedRunRules (config::CConfig& Config)
{
	ApplyScriptedRunRules(
		Config, paths::HasProject() ? paths::GetProjectDir() : std::filesystem::path(), paths::GetEngineDir());
}

void CAutomation::ApplyScriptedRunRules (
	config::CConfig& Config,
	const std::filesystem::path& ProjectDir,
	const std::filesystem::path& EngineDir)
{
	Config.SetOverride("Assets", "Watch", "0");
	// Never /Engine, wherever the project is.
	Config.SetOverride("Assets", "EngineWritable", "0");
	// The smoke test's file edits write a scratch copy, never the engine checkout (EditorSmokeTest.h): there the run is
	// the copy's writer. Anywhere else it stays read-only.
	if (!IsScratchEditRun(Config, ProjectDir, EngineDir))
	{
		Config.SetOverride("Assets", "ReadOnly", "1");
	}
}

void CAutomation::Configure (CEngine& Engine, const CWorldScene& World)
{
	const config::CConfig& Config = Engine.GetConfig();
	CaptureFrame = Config.Get("Automation", "CaptureFrame", -1);
	CaptureTimeoutFrames = Config.Get("Automation", "CaptureTimeoutFrames", 600);
	ExitFrame = Config.Get("Automation", "ExitFrame", -1);
	ProfileFrames = Config.Get("Automation", "ProfileFrames", 0);
	bMotion = ParseVector3(Config.Get("Automation", "CameraMove", ""), CameraMove);
	bMotion = ParseVector3(Config.Get("Automation", "CameraTurn", ""), CameraTurn) || bMotion;
	MotionStartFrame = Config.Get("Automation", "MotionStartFrame", 0);
	MotionEndFrame = Config.Get("Automation", "MotionEndFrame", -1);
	TimeOfDayFrame = Config.Get("Automation", "TimeOfDayFrame", -1);
	TimeOfDayValue = Config.Get("Automation", "TimeOfDayValue", World.Environment.TimeOfDay);
	ReloadGameModuleAtFrame = Config.Get("Automation", "ReloadGameModuleAtFrame", -1);
#if !FRT_WITH_GAME_HOT_RELOAD
	if (ReloadGameModuleAtFrame >= 0)
	{
		std::fprintf(stderr, "[automation] ReloadGameModuleAtFrame needs a build with game hot reload; ignored\n");
		ReloadGameModuleAtFrame = -1;
	}
#endif
	bCaptureHdr = Config.Get("Automation", "CaptureHdr", true);
	const FString capturePath = Config.Get("Automation", "CapturePath", "");
	CapturePath = capturePath.IsEmpty() ? (paths::GetCaptureDir() / "automation") : capturePath.ToPath();
	bActive = CaptureFrame >= 0 || ExitFrame >= 0 || bMotion || TimeOfDayFrame >= 0
		|| Config.Get("Automation", "ReloadGameModuleAtFrame", -1) >= 0;
	// The engine applied the scripted-run rules at start-up from the same keys.
	frt_assert(!bActive || HasAutomationKeys(Config));

	// The asset manager streams deterministically (§8.10), and the GpuTextures pool with it (M8 decision 9: it reads the
	// manager's mode); CEngine::StartUp switched the manager already, before the fonts and the first BuildWorld loaded.
	bDeterministic = bActive && Config.Get("Automation", "DeterministicStreaming", true);
	if (CAssetStage* stage = Engine.GetAssetStage(); stage != nullptr && bDeterministic)
	{
		stage->SetDeterministic(true, 0u);
	}
}

void CAutomation::Update (CEngine& Engine, CWorldScene& World, graphics::CRenderView* View, float RealDeltaSeconds)
{
	const int64 frame = static_cast<int64>(Engine.GetFrameIndex());
	if (frame == TimeOfDayFrame)
	{
		// Picked up by the sky panel (ComputeSkyFromTimeOfDay) on the next UI frame.
		World.Environment.TimeOfDay = TimeOfDayValue;
	}
	if (bMotion && frame >= MotionStartFrame && (MotionEndFrame < 0 || frame < MotionEndFrame))
	{
		using namespace DirectX;
		const Vector3f rot = World.Camera.Transform.GetRotation();
		const XMMATRIX rotM = XMMatrixRotationRollPitchYaw(rot.x, rot.y, rot.z);
		const XMVECTOR local = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(&CameraMove));
		Vector3f worldMove {};
		XMStoreFloat3(reinterpret_cast<XMFLOAT3*>(&worldMove), XMVector3TransformNormal(local, rotM));
		World.Camera.Transform.MoveBy(worldMove);
		World.Camera.Transform.SetRotation(rot + CameraTurn);
	}

#if !defined(FRT_HEADLESS)
	graphics::CRenderer* renderer = Engine.GetRenderer();
	if (renderer && bDeterministic)
	{
		// M8 decision 9: a deterministic GPU texture batch not reported within its bound was logged once by the pool
		// ("[assets] error: GPU texture writes not reported after 30 s ..."); the scripted run then fails with exit code 1,
		// so verify sees a failure, not a process timeout. The count rises with each such batch (it starts again at an
		// attach, which only start-up makes in a scripted run). M9a decision 26: one rule for both GPU pools, so the count
		// is the GpuTextures pool's plus the installed GpuGeometry pool's ("GPU geometry writes not reported after 30 s").
		const assets::IGeometryPool* const geometry = assets::GetInstalledGeometryPool();
		const uint32 timeouts = renderer->GetScene().GetTextures().GetStats().ReportTimeouts
			+ (geometry != nullptr ? geometry->GetStats().ReportTimeouts : 0u);
		if (timeouts > SeenReportTimeouts)
		{
			std::fprintf(
				stderr,
				"[automation] error: GPU writes not reported in time at frame %llu (%u batch(es)); the run fails\n",
				static_cast<unsigned long long>(frame), timeouts);
			std::fflush(stderr);
			ExitFrame = -1;
			Engine.RequestQuit(1);
		}
		SeenReportTimeouts = timeouts;
	}
	if (View && renderer && CaptureFrame >= 0 && !bCaptureRequested && frame >= CaptureFrame)
	{
		// Textures still streaming would be missing from the image, and an asset still loading could change it: since M8 one
		// check covers both (decision 15), the asset manager idle with every registered pool, the GpuTextures pool included.
		if (renderer->GetScene().IsStreamingIdle())
		{
			View->RequestCapture(CapturePath, bCaptureHdr);
			bCaptureRequested = true;
			const Vector3f camPos = World.Camera.Transform.GetTranslation();
			const Vector3f camRot = World.Camera.Transform.GetRotation();
			std::printf(
				"[automation] capture requested at frame %llu (%u spp accumulated) camera %.6f,%.6f,%.6f rotation %.6f,%.6f,%.6f\n",
				static_cast<unsigned long long>(frame), View->GetAccumulatedSamples(), camPos.x, camPos.y, camPos.z,
				camRot.x, camRot.y, camRot.z);
			std::fflush(stdout);
		}
		else if (frame >= CaptureFrame + CaptureTimeoutFrames)
		{
			std::fprintf(
				stderr,
				"[automation] error: textures still streaming or assets still loading (the asset manager is not idle) at "
				"frame %llu, %lld frames past CaptureFrame; no capture written\n",
				static_cast<unsigned long long>(frame), static_cast<long long>(CaptureTimeoutFrames));
			std::fflush(stderr);
			bCaptureRequested = true;
			ExitFrame = -1;
			Engine.RequestQuit(1);
		}
	}
	if (View && renderer && ProfileFrames > 0 && ExitFrame >= 0 && frame >= ExitFrame - ProfileFrames
		&& frame < ExitFrame)
	{
		for (const profiler::SGpuScopeResult& r : renderer->GetGpuProfiler().GetLastResults())
		{
			// This view's passes and the frame-wide scopes only.
			if (r.Name.IsEmpty() || (!r.View.IsEmpty() && r.View != View->GetName()))
			{
				continue;
			}
			auto it = std::find_if(Profile.begin(), Profile.end(), [&] (const auto& e) { return e.first == r.Name; });
			if (it == Profile.end())
			{
				Profile.push_back({ FString(r.Name), { 0.0, 0u } });
				it = Profile.end() - 1;
			}
			it->second.first += r.DurationMs;
			++it->second.second;
		}
		CpuFrameMs += static_cast<double>(RealDeltaSeconds) * 1000.0;
		++CpuFrames;
	}
	const bool bCaptureWaiting = View && CaptureFrame >= 0 && !bCaptureRequested && frame >= CaptureFrame;
	const bool bCapturesPending = bCaptureWaiting || (renderer && renderer->HasPendingCaptures());
	// The exit's ray counters (PortGate --counters compares two builds' lines), as read back by the exit
	// frame itself: the exit may then wait a frame or two for the capture files, as long as the GPU takes,
	// and the counters read back by then would be another frame's from one run to the next.
	if (ExitFrame >= 0 && frame == ExitFrame && renderer && renderer->Profile.Frame.bCollectRayCounters)
	{
		static_assert(profiler::RC_Count == 13u, "the counters line names every ray counter: add the new one to it");
		const profiler::SRayCounters& counters = renderer->GetRayCounters().GetLastTotals();
		const auto value = [&counters] (profiler::ERayCounter Counter)
		{
			return static_cast<unsigned long long>(counters.Values[Counter]);
		};
		std::printf(
			"[profile] counters primary=%llu bounce=%llu sun_shadow=%llu sky_attempted=%llu portal_pass=%llu portal_rej=%llu "
			"reached_sky=%llu blocked=%llu portal_tests=%llu other_shadow=%llu escaped=%llu rr_terminated=%llu invalid_samples=%llu\n",
			value(profiler::RC_Primary), value(profiler::RC_Bounce), value(profiler::RC_SunShadow),
			value(profiler::RC_SkyShadowAttempted), value(profiler::RC_SkyShadowPortalPass),
			value(profiler::RC_SkyShadowPortalRej), value(profiler::RC_SkyShadowReachedSky),
			value(profiler::RC_SkyShadowBlocked), value(profiler::RC_PortalTests), value(profiler::RC_OtherShadow),
			value(profiler::RC_Escaped), value(profiler::RC_RussianRoulette), value(profiler::RC_InvalidSample));
		std::fflush(stdout);
	}
#else
	(void)View;
	(void)RealDeltaSeconds;
	const bool bCapturesPending = false;
#endif

	if (ExitFrame >= 0 && frame >= ExitFrame && !bCapturesPending)
	{
		for (const auto& e : Profile)
		{
			std::printf(
				"[profile] %-28s %8.3f ms\n", e.first.CStr(), e.second.second ? e.second.first / e.second.second : 0.0);
		}
		if (CpuFrames > 0u)
		{
			std::printf("[profile] %-28s %8.3f ms\n", "CPU frame", CpuFrameMs / CpuFrames);
		}
		std::printf("[automation] exit at frame %llu\n", static_cast<unsigned long long>(frame));
		std::fflush(stdout);
		ExitFrame = -1;
		Engine.RequestQuit(0);
	}
}
}
