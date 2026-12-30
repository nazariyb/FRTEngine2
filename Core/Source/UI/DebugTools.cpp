#include "UI/DebugTools.h"

#if !defined(FRT_HEADLESS)

#include <filesystem>
#include <system_error>
#include <vector>

#include "imgui.h"

#include "EnginePaths.h"
#include "Entity.h"
#include "WorldScene.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Engine/Engine.h"
#include "Graphics/Camera.h"
#include "Graphics/Render/GraphicsCoreTypes.h"
#include "Graphics/Render/Renderer.h"
#include "Graphics/Render/RHI/ShaderCache.h"
#include "Graphics/Render/Scene/WorldExtraction.h"
#include "Profiler/CpuProfiler.h"
#include "Profiler/ProfilingExport.h"
#include "UI/ImGuiString.h"


namespace frt
{
using namespace graphics;

bool SessionFolder_T::IsThere (
	bool bPanelShown,
	const FString& Name,
	bool bButtonHovered,
	TFunctionRef<bool(const FString& Name)> Ask)
{
	const bool bCame = bButtonHovered && !bWasHovered;
	bWasHovered = bButtonHovered;
	if (bPanelShown && (bCame || Asked != Name))
	{
		bThere = Ask(Name);
		Asked = Name;
	}
	return bThere;
}

void CDebugTools::Update (const SContext& Context, float RealDeltaSeconds)
{
	graphics::CRenderer& renderer = *Context.Engine.GetRenderer();

	// Frame stats, once per second.
	++StatFrameAccum;
	if (Context.Engine.GetClock().GetTotalSeconds() - StatTimeElapsed >= 1.f)
	{
		StatFps = static_cast<float>(StatFrameAccum);
		StatMsPerFrame = 1000.f / StatFps;
		StatFrameAccum = 0;
		StatTimeElapsed += 1.f;
	}

	// GPU timings of the inspected view (plus frame-wide scopes): another view's passes would
	// otherwise be summed in under the same names.
	const TArray<profiler::SGpuScopeResult>& results = renderer.GetGpuProfiler().GetLastResults();
	TArray<profiler::SGpuScopeResult> viewResults;
	for (uint32 i = 0; i < results.Count(); ++i)
	{
		const profiler::SGpuScopeResult& r = results[i];
		if (r.View.IsEmpty() || r.View == Context.View.GetName())
		{
			viewResults.Add(r);
		}
	}
	Metrics.Sample(
		renderer.GetRayCounters().GetLastTotals(), viewResults, static_cast<double>(RealDeltaSeconds) * 1000.0,
		Context.View.GetDisplayWidth(), Context.View.GetDisplayHeight());

	if (ProfilingSession.IsActive())
	{
		ProfilingSession.Update(Metrics);

		if (ProfilingSession.HasCurrent())
		{
			const profiler::SProfileConfig& c = ProfilingSession.Current();
			graphics::SPathTracerSettings& pt = renderer.Profile.PathTracer;
			pt.SamplesPerPixel = c.SampleCount;
			pt.MaxBounces = c.MaxBounces;
			pt.RussianRouletteDepth = c.RussianRouletteDepth;
			pt.bPortalPreFilter = c.bPortalPreFilter;
			renderer.Profile.Frame.bCollectRayCounters = true;   // counters mandatory during a session
		}
		if (ProfilingSession.ConsumeProfileChanged())
		{
			Context.World.bAccumulationDirty = true;
		}
		// One file per configuration, written the moment it finishes - before the next starts.
		const int32 doneIdx = ProfilingSession.ConsumeCompletedProfile();
		if (doneIdx >= 0 && static_cast<size_t>(doneIdx) < ProfilingSession.History().size())
		{
			const profiler::SProfileResult& res = ProfilingSession.History()[static_cast<size_t>(doneIdx)];
			profiler::WriteConfigTxt(SessionDir, static_cast<uint32>(doneIdx), res.Config, SessionSceneDesc);
			profiler::WriteConfigFramesCsv(SessionDir, static_cast<uint32>(doneIdx), res);
		}
		if (ProfilingSession.ConsumeFinished())
		{
			EndProfilingOverride(Context);
			Context.World.bAccumulationDirty = true;
		}
	}
}

void CDebugTools::Draw (const SContext& Context)
{
	DrawStatsPanel(Context);
	DrawRendererPanel(Context);
	DrawSkyPanel(Context);
	DrawEditorPanel(Context);
	if (bShowDisplaySettings)
	{
		DrawDisplaySettingsPanel(Context);
	}
	if (bShowLoadedAssets)
	{
		LoadedAssets.Draw(ui::CLoadedAssetsPanel::GetCurrentManager(), &bShowLoadedAssets);
	}
}

void CDebugTools::BeginProfilingOverride (const SContext& Context)
{
	const graphics::CRenderer& renderer = *Context.Engine.GetRenderer();
	const graphics::SPathTracerSettings& pt = renderer.Profile.PathTracer;
	SavedProfilingSettings.SamplesPerPixel = pt.SamplesPerPixel;
	SavedProfilingSettings.MaxBounces = pt.MaxBounces;
	SavedProfilingSettings.RussianRouletteDepth = pt.RussianRouletteDepth;
	SavedProfilingSettings.bPortalPreFilter = pt.bPortalPreFilter;
	SavedProfilingSettings.bCollectRayCounters = renderer.Profile.Frame.bCollectRayCounters;
}

void CDebugTools::EndProfilingOverride (const SContext& Context)
{
	graphics::CRenderer& renderer = *Context.Engine.GetRenderer();
	graphics::SPathTracerSettings& pt = renderer.Profile.PathTracer;
	pt.SamplesPerPixel = SavedProfilingSettings.SamplesPerPixel;
	pt.MaxBounces = SavedProfilingSettings.MaxBounces;
	pt.RussianRouletteDepth = SavedProfilingSettings.RussianRouletteDepth;
	pt.bPortalPreFilter = SavedProfilingSettings.bPortalPreFilter;
	renderer.Profile.Frame.bCollectRayCounters = SavedProfilingSettings.bCollectRayCounters;
}

void CDebugTools::DrawStatsPanel (const SContext& Context)
{
	graphics::CRenderer& renderer = *Context.Engine.GetRenderer();
	const bool bShown = ImGui::Begin("Stats", nullptr);

	if (ProfilingSession.IsActive())
	{
		ImGui::TextColored(
			ImVec4(1, 0.8f, 0.2f, 1), "PROFILING %u/%u  [%s]", ProfilingSession.ProfileIndex() + 1u,
			ProfilingSession.ProfileCount(), ProfilingSession.PhaseName().CStr());
		if (ProfilingSession.WarmupRemaining() > 0u)
		{
			ImGui::Text("  warmup  %u frames left", ProfilingSession.WarmupRemaining());
		}
		else
		{
			ImGui::Text("  measure %u / %u frames", Metrics.SampleCount(), Metrics.GetWindow());
		}
		// Per-config files already flushed as each profile completes — Stop just aborts.
		if (ImGui::Button("Stop profiling"))
		{
			ProfilingSession.Stop();
			EndProfilingOverride(Context);
			Context.World.bAccumulationDirty = true;
		}
		ImGui::SameLine();
		ImGui::TextDisabled("-> %s", SessionName.CStr());
		ImGui::Separator();
	}
	else
	{
		ImGui::SetNextItemWidth(160.0f);
		ui::InputText("##sessionName", SessionName, ui::SMaxBytes(MaxSessionNameBytes));
		ImGui::SameLine();
		const bool bStart = ImGui::Button("Start profiling session");

		const std::filesystem::path dir = paths::GetProfilingDir() / SessionName.ToPath();
		std::error_code ec;
		if (SessionFolder.IsThere(
			bShown, SessionName, ImGui::IsItemHovered(),
			[&] (const FString&) { return std::filesystem::exists(dir, ec); }))
		{
			ImGui::TextColored(
				ImVec4(1, 0.5f, 0.2f, 1), "folder '%s' exists - Start will DELETE it", SessionName.CStr());
		}

		if (bStart && !SessionName.IsEmpty())
		{
			BeginProfilingOverride(Context);
			SessionSceneDesc = profiler::CaptureSceneDescriptor(
				Context.World, Context.Camera, Context.World.Environment.Sky, Context.View.GetDisplayWidth(),
				Context.View.GetDisplayHeight());

			SessionDir = dir;
			std::filesystem::remove_all(SessionDir, ec);
			std::filesystem::create_directories(SessionDir, ec);
			SessionFolder.Forget();

			ProfilingSession.Start();
			Context.World.bAccumulationDirty = true;
		}
		ImGui::Separator();
	}

	ImGui::Text("FPS: %.2f", StatFps);
	ImGui::Text("MS/frame: %.2f", StatMsPerFrame);

	// Where the programs came from since start-up: the DDC (hits) or DXC (compiled), hot reloads included.
	{
		const rhi::CShaderCache& shaderCache = renderer.GetShaderCache();
		const rhi::SShaderCacheCounters shaders = shaderCache.GetCounters();
		ImGui::Text(
			"Shaders: %s%s", rhi::CShaderCache::FormatCounters(shaders).CStr(),
			shaderCache.IsCaching() ? "" : ", no cache");
		if (shaders.Misses > 0u || shaders.Failed > 0u || shaders.NotStored > 0u || shaders.VerifyCompiles > 0u)
		{
			ImGui::Text(
				"  %llu misses, %llu failed, %llu not cached, %llu verified",
				static_cast<unsigned long long>(shaders.Misses), static_cast<unsigned long long>(shaders.Failed),
				static_cast<unsigned long long>(shaders.NotStored),
				static_cast<unsigned long long>(shaders.VerifyCompiles));
		}
		if (shaders.VerifyMismatches > 0u)
		{
			ImGui::TextColored(
				ImVec4(1, 0.4f, 0.3f, 1), "  BUILD002: %llu cached programs differ from a fresh compile",
				static_cast<unsigned long long>(shaders.VerifyMismatches));
		}
	}

	// The asset registry's meta lifecycle (design §4.7, edit [15]): each mount's VCS provider ("..." while it is detected;
	// a host that writes nothing asks none) and the repairs written and refused since start-up.
	if (assets::CAssetRegistry* registry = Context.Engine.GetAssetRegistry())
	{
		const assets::CAssetRepairs* repairs = registry->GetRepairs();
		FString providers;
		for (const assets::SMount& mount : registry->GetMounts().GetMounts())
		{
			const assets::IVcsProvider* provider = repairs != nullptr ? repairs->GetProvider(mount.Id) : nullptr;
			providers += FString::Format(
				"{}{} {}", providers.IsEmpty() ? "" : ", ", mount.GetRootMountPath(),
				provider != nullptr ? provider->GetName() : FStringView(registry->IsWriter() ? "..." : "None"));
		}
		const assets::SAssetRegistryCounters& counters = registry->GetCounters();
		ImGui::Text(
			"Assets: %s; repairs %llu applied, %llu refused%s", providers.CStr(),
			static_cast<unsigned long long>(counters.RepairsApplied),
			static_cast<unsigned long long>(counters.RepairsRefused), registry->IsWriter() ? "" : " (read-only)");
	}

	// The streamable manager in one line, and the Loaded assets window's toggle (M6 decision 29).
	if (assets::CStreamableManager* streamable = ui::CLoadedAssetsPanel::GetCurrentManager())
	{
		const assets::SStreamingStats stats = streamable->GetStats();
		uint32 slots = 0u;
		for (const uint32 count : stats.SlotsPerState)
		{
			slots += count;
		}
		ImGui::Text(
			"Streaming: %u slot(s), %u ready, %u failed; CpuData %.1f of %.0f MiB", slots,
			stats.SlotsPerState[static_cast<uint32>(assets::EAssetState::Ready)],
			stats.SlotsPerState[static_cast<uint32>(assets::EAssetState::Failed)],
			static_cast<double>(stats.CpuDataResidentBytes) / (1024.0 * 1024.0),
			static_cast<double>(stats.CpuDataBudgetBytes) / (1024.0 * 1024.0));
	}
	else
	{
		ImGui::TextDisabled("Streaming: no asset stage");
	}
	ImGui::SameLine();
	if (ImGui::SmallButton(bShowLoadedAssets ? "Hide loaded assets" : "Loaded assets"))
	{
		bShowLoadedAssets = !bShowLoadedAssets;
	}

	// FRT_CPU_SCOPE timings of the last frame, every thread, the costliest names first.
	ImGui::Separator();
	{
		const profiler::SCpuFrame& cpuFrame = profiler::CCpuProfiler::GetLastFrame();
		ImGui::Text("CPU scopes (frame %.3f ms):", cpuFrame.GetDurationMs());
		constexpr size_t MaxCpuScopesShown = 12u;
		const size_t shown = (std::min)(cpuFrame.Scopes.size(), MaxCpuScopesShown);
		for (size_t i = 0; i < shown; ++i)
		{
			const profiler::SCpuScopeStats& s = cpuFrame.Scopes[i];
			ImGui::Text(
				"  %-22.*s %7.3f ms  x%-4u max %.3f", static_cast<int>(s.Name.Len()), s.Name.GetData(), s.TotalMs,
				s.Count, s.MaxMs);
		}
		if (cpuFrame.Scopes.size() > shown)
		{
			ImGui::TextDisabled("  ... %u more", static_cast<uint32>(cpuFrame.Scopes.size() - shown));
		}
		if (cpuFrame.DroppedEvents > 0u)
		{
			ImGui::TextColored(
				ImVec4(1, 0.5f, 0.2f, 1), "  %llu scopes dropped: a thread's ring was full",
				static_cast<unsigned long long>(cpuFrame.DroppedEvents));
		}
	}

	ImGui::Separator();
	ImGui::Text("GPU passes:");
	const auto& gpuResults = renderer.GetGpuProfiler().GetLastResults();
	double gpuTotalMs = 0.0;
	for (uint32 i = 0; i < gpuResults.Count(); ++i)
	{
		const auto& r = gpuResults[i];
		const char* name = r.Name.IsEmpty() ? "?" : r.Name.CStr();
		if (!r.View.IsEmpty())
		{
			ImGui::Text("  %-22s %7.3f ms  [%s]", name, r.DurationMs, r.View.CStr());
		}
		else
		{
			ImGui::Text("  %-22s %7.3f ms", name, r.DurationMs);
		}
		gpuTotalMs += r.DurationMs;
	}
	if (!gpuResults.IsEmpty())
	{
		ImGui::Text("  %-22s %7.3f ms", "(sum)", gpuTotalMs);
	}

	ImGui::Separator();
	const profiler::SFrameMetrics& cur = Metrics.Latest();
	const profiler::SFrameMetrics& avg = Metrics.Average();
	ImGui::Text("Ray counters    %-14s %-14s", "instant", "avg(N)");
	auto row = [] (const char* label, uint64 a, uint64 b) { ImGui::Text("  %-13s %-14llu %-14llu", label, a, b); };
	row("Primary", cur.Counters.Values[profiler::RC_Primary], avg.Counters.Values[profiler::RC_Primary]);
	row("Bounce", cur.Counters.Values[profiler::RC_Bounce], avg.Counters.Values[profiler::RC_Bounce]);
	row("SunShadow", cur.Counters.Values[profiler::RC_SunShadow], avg.Counters.Values[profiler::RC_SunShadow]);
	row("SkyAtt", cur.Counters.Values[profiler::RC_SkyShadowAttempted],
		avg.Counters.Values[profiler::RC_SkyShadowAttempted]);
	row("PortalOK", cur.Counters.Values[profiler::RC_SkyShadowPortalPass],
		avg.Counters.Values[profiler::RC_SkyShadowPortalPass]);
	row("PortalRej", cur.Counters.Values[profiler::RC_SkyShadowPortalRej],
		avg.Counters.Values[profiler::RC_SkyShadowPortalRej]);
	row("ReachedSky", cur.Counters.Values[profiler::RC_SkyShadowReachedSky],
		avg.Counters.Values[profiler::RC_SkyShadowReachedSky]);
	row("Blocked", cur.Counters.Values[profiler::RC_SkyShadowBlocked],
		avg.Counters.Values[profiler::RC_SkyShadowBlocked]);
	row("PortalTests", cur.Counters.Values[profiler::RC_PortalTests], avg.Counters.Values[profiler::RC_PortalTests]);
	row("OtherShadow", cur.Counters.Values[profiler::RC_OtherShadow], avg.Counters.Values[profiler::RC_OtherShadow]);
	row("Escaped", cur.Counters.Values[profiler::RC_Escaped], avg.Counters.Values[profiler::RC_Escaped]);
	row("RR killed", cur.Counters.Values[profiler::RC_RussianRoulette],
		avg.Counters.Values[profiler::RC_RussianRoulette]);
	row("Invalid", cur.Counters.Values[profiler::RC_InvalidSample], avg.Counters.Values[profiler::RC_InvalidSample]);

	ImGui::Separator();
	ImGui::Text("%% filtered      %6.1f%%        %6.1f%%", cur.PctFiltered * 100.0, avg.PctFiltered * 100.0);
	ImGui::Text("sky efficiency  %6.1f%%        %6.1f%%", cur.SkyEfficiency * 100.0, avg.SkyEfficiency * 100.0);
	ImGui::Text("mean E[K]       %6.2f         %6.2f", cur.MeanPortalTests, avg.MeanPortalTests);
	ImGui::Text("rays / pixel    %6.2f         %6.2f", cur.RaysPerPixel, avg.RaysPerPixel);
	ImGui::Text("RT_Dispatch ms  %6.3f         %6.3f", cur.RtDispatchMs, avg.RtDispatchMs);
	ImGui::Text("avg window      %u / %u frames", Metrics.SampleCount(), Metrics.GetWindow());

	ImGui::Separator();
	{
		const profiler::SSceneDescriptor desc = profiler::CaptureSceneDescriptor(
			Context.World, Context.Camera, Context.World.Environment.Sky, Context.View.GetDisplayWidth(),
			Context.View.GetDisplayHeight());
		ImGui::Text("Portals: %u   total screen: %.2f%%", desc.PortalCount, desc.PortalCoverageTotal * 100.0);
		for (uint32 i = 0; i < desc.Portals.Count(); ++i)
		{
			const profiler::SPortalInfo& p = desc.Portals[i];
			ImGui::Text(
				"  #%u %-7s area %.2f m^2  screen %.3f%%", i, p.bEllipse ? "ellipse" : "rect", p.WorldArea,
				p.ScreenCoverage * 100.0);
			ImGui::Text(
				"     dbg w0=%.3f ndc0=(%.2f,%.2f) clipN=%d ndcN=%d", p.DbgClipW0, p.DbgNdc0X, p.DbgNdc0Y,
				p.DbgClipCount, p.DbgNdcCount);
		}
	}
	ImGui::End();
}

void CDebugTools::DrawRendererPanel (const SContext& Context)
{
	graphics::CRenderer& renderer = *Context.Engine.GetRenderer();
	ImGui::Begin("Renderer", nullptr);
	// Parameters are driven by the session while it runs: lock the UI so manual edits do not
	// fight the sweep.
	ImGui::BeginDisabled(ProfilingSession.IsActive());
	renderer.DrawRendererUi(Context.View);
	ImGui::Separator();
	if (ImGui::Checkbox("Show portal meshes", &Context.Extract.bShowPortalMeshes))
	{
		Context.World.bAccumulationDirty = true;
	}
	ImGui::EndDisabled();
	ImGui::End();
}

void CDebugTools::DrawSkyPanel (const SContext& Context)
{
	// TimeOfDay drives SkySettings via ComputeSkyFromTimeOfDay when the toggle is on;
	// otherwise the individual fields are tweakable directly.
	SWorldEnvironment& env = Context.World.Environment;
	graphics::SSkyConstants& sky = env.Sky;
	float& tod = env.TimeOfDay;
	bool& useTod = env.bUseTimeOfDay;

	ImGui::Begin("Sky / Sun");
	float sunDegrees = env.SunAngularRadius * 57.29578f;
	if (ImGui::SliderFloat("Sun angular radius", &sunDegrees, 0.01f, 5.0f, "%.3f deg"))
	{
		env.SunAngularRadius = sunDegrees / 57.29578f;
	}
	ImGui::Checkbox("Drive from Time of Day", &useTod);
	if (useTod)
	{
		ImGui::SliderFloat("Time of Day", &tod, 0.0f, 1.0f, "%.3f");
		graphics::ComputeSkyFromTimeOfDay(tod, sky);
	}
	else
	{
		ImGui::DragFloat3("Sun direction", &sky.SunDirection.x, 0.01f, -1.0f, 1.0f);
		ImGui::ColorEdit3("Sun color", &sky.SunColor.R);
		ImGui::SliderFloat("Sun intensity", &sky.SunIntensity, 0.0f, 50.0f);
		ImGui::ColorEdit3("Sky zenith", &sky.SkyZenithColor.R);
		ImGui::ColorEdit3("Sky horizon", &sky.SkyHorizonColor.R);
		ImGui::ColorEdit3("Ground", &sky.GroundColor.R);
		ImGui::SliderFloat("Sky intensity", &sky.SkyIntensity, 0.0f, 5.0f);
		ImGui::SliderFloat("Horizon softness", &sky.HorizonSoftness, 0.0f, 1.0f);
	}
	ImGui::End();
}

void CDebugTools::DrawEditorPanel (const SContext& Context)
{
	// Camera transform + entity transform editor. Modifying any transform marks scene
	// topology dirty so AS rebuilds and accumulation resets.
	ImGui::Begin("Editor");

	// ----- Camera -----
	{
		graphics::CCamera* Camera = &Context.Camera;
		ImGui::SeparatorText("Camera");
		Vector3f camPos = Camera->Transform.GetTranslation();
		Vector3f camRot = Camera->Transform.GetRotation();
		float camMovementSpeed = Camera->MovementSpeed;
		float camRotationSpeed = Camera->RotationSpeed;
		bool camChanged = false;
		camChanged |= ImGui::DragFloat3("position", &camPos.x, 0.05f);
		camChanged |= ImGui::DragFloat3("rotation", &camRot.x, 0.01f);
		ImGui::SliderFloat("move speed", &camMovementSpeed, 0.001f, 50.0f);
		ImGui::SliderFloat("rot  speed", &camRotationSpeed, 0.001f, 5.0f);
		float fovDeg = Camera->FieldOfViewY * 57.29578f;
		if (ImGui::SliderFloat("vertical FOV", &fovDeg, 20.0f, 120.0f, "%.1f deg"))
		{
			Camera->FieldOfViewY = fovDeg / 57.29578f;
		}

		Camera->MovementSpeed = camMovementSpeed;
		Camera->RotationSpeed = camRotationSpeed;
		if (camChanged)
		{
			Camera->Transform.SetTranslation(camPos);
			Camera->Transform.SetRotation(camRot);
			Context.World.bAccumulationDirty = true;
		}
		else if (ImGui::Button("Reset Camera"))
		{
			Camera->Transform = CameraHome;
			Context.World.bAccumulationDirty = true;
		}
	}

	// ----- Entity selection + transform -----
	ImGui::SeparatorText("Entity");
	auto& entities = Context.World.GetEntities();
	const int32 entityCount = static_cast<int32>(entities.Count());

	if (SelectedEntityIndex >= entityCount)
	{
		SelectedEntityIndex = -1;
	}

	const char* preview = "(none)";
	if (SelectedEntityIndex >= 0 && SelectedEntityIndex < entityCount)
	{
		CEntity* sel = entities[SelectedEntityIndex].GetRawIgnoringLifetime();
		preview = (sel && !sel->Name.IsEmpty()) ? sel->Name.CStr() : "(unnamed)";
	}
	if (ImGui::BeginCombo("Selected", preview))
	{
		if (ImGui::Selectable("(none)", SelectedEntityIndex == -1))
		{
			SelectedEntityIndex = -1;
		}
		for (int32 i = 0; i < entityCount; ++i)
		{
			CEntity* e = entities[i].GetRawIgnoringLifetime();
			const char* label = (e && !e->Name.IsEmpty()) ? e->Name.CStr() : "(unnamed)";
			const bool selected = (SelectedEntityIndex == i);
			ImGui::PushID(i);
			if (ImGui::Selectable(label, selected))
			{
				SelectedEntityIndex = i;
			}
			if (selected)
			{
				ImGui::SetItemDefaultFocus();
			}
			ImGui::PopID();
		}
		ImGui::EndCombo();
	}

	if (SelectedEntityIndex >= 0 && SelectedEntityIndex < entityCount)
	{
		CEntity* ent = entities[SelectedEntityIndex].GetRawIgnoringLifetime();
		if (ent)
		{
			EntityNameEdit = ent->Name;
			if (ui::InputText("Name", EntityNameEdit, ui::SMaxBytes(MaxEntityNameBytes)))
			{
				ent->Name = EntityNameEdit;
			}

			Vector3f pos = ent->Transform.GetTranslation();
			Vector3f rot = ent->Transform.GetRotation();
			Vector3f scl = ent->Transform.GetScale();
			bool changed = false;
			if (ImGui::DragFloat3("Position", &pos.x, 0.05f))
			{
				changed = true;
			}
			if (ImGui::DragFloat3("Rotation", &rot.x, 0.01f))
			{
				changed = true;
			}
			if (ImGui::DragFloat3("Scale", &scl.x, 0.01f, 0.001f, 1000.0f))
			{
				changed = true;
			}
			if (changed)
			{
				ent->Transform.SetTranslation(pos);
				ent->Transform.SetRotation(rot);
				ent->Transform.SetScale(scl);
				Context.World.bAccumulationDirty = true;
			}
		}
	}
	ImGui::End();
}

void CDebugTools::DrawDisplaySettingsPanel (const SContext& Context)
{
	// TODO: revisit to remove per-frame reallocations.
	ImGui::Begin("DisplaySettings");

	SDisplaySettings& displaySettings = Context.Engine.GetUserSettings().DisplaySettings;
	const graphics::SDisplayOptions& DisplayOptions = Context.Engine.GetDisplayOptions();

	{
		auto labelMonitor = "Monitor";
		ui::Combo(labelMonitor, &displaySettings.MonitorIndex, DisplayOptions.GetNames());
	}

	displaySettings.MonitorIndex = DisplayOptions.ClampMonitorIndex(displaySettings.MonitorIndex);
	std::span<const SResolution> resolutions =
		DisplayOptions.GetResolutions(static_cast<uint8>(displaySettings.MonitorIndex));
	displaySettings.ResolutionIndex = math::ClampIndex(displaySettings.ResolutionIndex, resolutions.size());

	{
		// TODO: strs should be pre-made or at least pre-allocated
		std::vector<FString> resolutionStrs;
		resolutionStrs.reserve(resolutions.size());
		for (const auto& res : resolutions)
		{
			resolutionStrs.emplace_back(res.ToString(':'));
		}

		auto labelResolution = "Resolution";
		ImGui::BeginDisabled(displaySettings.IsFullscreen());
		ui::Combo(labelResolution, &displaySettings.ResolutionIndex, resolutionStrs);
		ImGui::EndDisabled();
	}

	std::span<const uint64> refreshRates = DisplayOptions.GetRefreshRates(
		static_cast<uint8>(displaySettings.MonitorIndex), displaySettings.ResolutionIndex);
	{
		displaySettings.RefreshRateIndex = math::ClampIndex(displaySettings.RefreshRateIndex, refreshRates.size());

		std::vector<FString> rRStrs;
		rRStrs.reserve(refreshRates.size());
		for (const auto& rr : refreshRates)
		{
			uint32 numerator, denominator;
			math::DecodeTwoFromOne(rr, numerator, denominator);
			rRStrs.emplace_back(FString::Format("{:.2f}", (float)numerator / (float)denominator));
		}

		auto labelRR = "RefreshRate";
		ImGui::BeginDisabled(!displaySettings.IsFullscreen());
		ui::Combo(labelRR, &displaySettings.RefreshRateIndex, rRStrs);
		ImGui::EndDisabled();
	}

	{
		const auto modeNames = enum_::GetValueNames<EFullscreenMode>();
		auto labelFullscreen = "Fullscreen";
		ImGui::SliderInt(
			labelFullscreen, (int*)&displaySettings.FullscreenMode, 1, (int32)EFullscreenMode::Borderless,
			modeNames[(int32)displaySettings.FullscreenMode].CStr(), ImGuiSliderFlags_AlwaysClamp);
	}

	{
		const auto renderModeNames = enum_::GetValueNames<ERenderMode>();
		auto labelRenderMode = "RenderMode";
		ImGui::SliderInt(
			labelRenderMode, (int*)&displaySettings.RenderMode, 0, (int32)ERenderMode::Count - 1,
			renderModeNames[(int32)displaySettings.RenderMode].CStr(), ImGuiSliderFlags_AlwaysClamp);
	}

	{
		auto labelVSync = "Enable VSync";
		ImGui::Checkbox(labelVSync, &displaySettings.bVSync);
	}

	if (ImGui::Button("Apply"))
	{
		Context.View.SetRenderMode(displaySettings.RenderMode);
		Context.Engine.ApplyDisplaySettings();
	}

	ImGui::End();
}
}

#endif   // !FRT_HEADLESS
