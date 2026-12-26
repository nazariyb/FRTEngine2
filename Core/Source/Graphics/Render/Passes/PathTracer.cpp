#include "Graphics/Render/Passes/PathTracer.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include "imgui.h"

#include "Log/Log.h"
#include "Profiler/Profiler.h"


namespace frt::graphics
{
namespace
{
// A path-tracer target (brief 4.7): written through its UAV slot, read through its SRV slot, and created in
// UnorderedAccess, where its first request starts. The name is the one the debug layer, PIX and the guard show.
nvrhi::TextureDesc MakeTarget (uint32 Width, uint32 Height, nvrhi::Format Format, FStringLiteral Name)
{
	nvrhi::TextureDesc desc;
	desc.setWidth(Width)
		.setHeight(Height)
		.setFormat(Format)
		.setIsUAV(true)
		.setInitialState(nvrhi::ResourceStates::UnorderedAccess)
		.setKeepInitialState(false)
		.setDebugName(Name.CStr());
	desc.isShaderResource = true;
	return desc;
}
}


rhi::SRayTracingPipelineDesc CPathTracer::MakeRayTracingDesc (bool bSer)
{
	rhi::SRayTracingPipelineDesc desc;
	if (!bSer)
	{
		desc.Library = MakeIeeeStrictShaderDesc("PathTracing/PathTracer.hlsl", "", "lib_6_8", { { "FRT_SER", "0" } });
	}
	else
	{
		desc.Library = MakeIeeeStrictShaderDesc("PathTracing/PathTracer.hlsl", "", "lib_6_9", { { "FRT_SER", "1" } });
		// With payload access qualifiers the lib_6_9 state object never makes closest-hit writes
		// visible to the caller (plain TraceRay returns the caller's initial payload; observed on
		// RTX 40 / Agility 1.619). The payload is tiny, so qualifiers buy nothing here anyway.
		desc.Library.ExtraArguments.push_back("-disable-payload-qualifiers");
		desc.Library.ExtraArguments.push_back("-Wno-payload-access-qualifier");   // the [raypayload] annotations are intentionally ignored here
	}
	// SHitPayload (PathTracer.hlsl) is 28 bytes: the instance, geometry and primitive indices, the barycentrics and the
	// hit distance out, the any-hit salt in. The attributes are a triangle's barycentrics. Every bounce is traced from
	// ray generation: recursion depth 1; shadow rays are inline.
	desc.MaxPayloadBytes = 32u;
	desc.MaxAttributeBytes = 8u;
	desc.MaxRecursionDepth = 1u;
	return desc;
}

rhi::SShaderCompileDesc CPathTracer::MakeRemodulateDesc ()
{
	return MakeIeeeStrictShaderDesc("PathTracing/Remodulate.hlsl", "main", "cs_6_6");
}

SPathTracerPrograms CPathTracer::RegisterPrograms (rhi::CPipelineLibrary& Pipelines, const rhi::SDeviceCaps& Caps)
{
	SPathTracerPrograms programs;
	programs.Base = Pipelines.CreateRayTracing("PathTracer", MakeRayTracingDesc(false));
	// SER needs SM 6.9 and ray tracing tier 1.2 (the backend's cap): HitObject and MaybeReorderThread.
	if (Caps.bShaderExecutionReordering)
	{
		programs.Ser = Pipelines.CreateRayTracing("PathTracer(SER)", MakeRayTracingDesc(true));
	}
	programs.Remodulate = Pipelines.CreateCompute("PathTracer_Remodulate", MakeRemodulateDesc());
	return programs;
}

void CPathTracer::Initialize (rhi::CDevice& InDevice, rhi::CPipelineLibrary& InPipelines)
{
	Device = &InDevice;
	Pipelines = &InPipelines;
	// The renderer registered the programs at its start-up: CPipelineLibrary's dedupe by name hands back its handles,
	// and nothing is compiled again.
	Programs = RegisterPrograms(InPipelines, InDevice.GetCaps());
	RadianceCache.Initialize(InDevice, InPipelines);
}

void CPathTracer::DestroyTargets ()
{
	for (rhi::SGpuTexture* t : {
		&Targets.Diffuse, &Targets.Specular, &Targets.NormalRoughness, &Targets.ViewZ, &Targets.MotionVectors,
		&Targets.DiffuseAlbedo, &Targets.SpecularAlbedo, &Targets.Emission, &Targets.Composite, &Targets.Accumulation,
		&Targets.Debug
	})
	{
		if (t->IsValid())
		{
			Device->Destroy(*t);
		}
	}
}

void CPathTracer::Shutdown ()
{
	if (!Device)
	{
		return;
	}
	DestroyTargets();
	RadianceCache.Shutdown();
	Device = nullptr;
}

void CPathTracer::Resize (uint32 InWidth, uint32 InHeight)
{
	if (InWidth == Width && InHeight == Height && Targets.Diffuse.IsValid())
	{
		return;
	}
	DestroyTargets();
	Width = (std::max)(InWidth, 1u);
	Height = (std::max)(InHeight, 1u);
	Targets.Diffuse = Device->CreateTexture(MakeTarget(Width, Height, nvrhi::Format::RGBA16_FLOAT, "PT_Diffuse"));
	Targets.Specular = Device->CreateTexture(MakeTarget(Width, Height, nvrhi::Format::RGBA16_FLOAT, "PT_Specular"));
	Targets.NormalRoughness =
		Device->CreateTexture(MakeTarget(Width, Height, nvrhi::Format::RGBA16_FLOAT, "PT_NormalRoughness"));
	Targets.ViewZ = Device->CreateTexture(MakeTarget(Width, Height, nvrhi::Format::R32_FLOAT, "PT_ViewZ"));
	Targets.MotionVectors =
		Device->CreateTexture(MakeTarget(Width, Height, nvrhi::Format::RG16_FLOAT, "PT_MotionVectors"));
	Targets.DiffuseAlbedo =
		Device->CreateTexture(MakeTarget(Width, Height, nvrhi::Format::RGBA8_UNORM, "PT_DiffuseAlbedo"));
	Targets.SpecularAlbedo =
		Device->CreateTexture(MakeTarget(Width, Height, nvrhi::Format::RGBA16_FLOAT, "PT_SpecularAlbedo"));
	Targets.Emission = Device->CreateTexture(MakeTarget(Width, Height, nvrhi::Format::RGBA16_FLOAT, "PT_Emission"));
	Targets.Composite = Device->CreateTexture(MakeTarget(Width, Height, nvrhi::Format::RGBA16_FLOAT, "PT_Composite"));
	Targets.Accumulation =
		Device->CreateTexture(MakeTarget(Width, Height, nvrhi::Format::RGBA32_FLOAT, "PT_Accumulation"));
	Targets.Debug = Device->CreateTexture(MakeTarget(Width, Height, nvrhi::Format::RGBA16_FLOAT, "PT_Debug"));
}

bool CPathTracer::IsSerAvailable () const
{
	return Pipelines && Pipelines->IsReady(Programs.Ser);
}

bool CPathTracer::IsSerActive () const
{
	return Settings.bShaderExecutionReordering && IsSerAvailable();
}

rhi::HPipeline CPathTracer::SelectPipeline (bool bWantSer) const
{
	if (!Pipelines)
	{
		return rhi::InvalidPipelineHandle;
	}
	if (bWantSer && Pipelines->IsReady(Programs.Ser))
	{
		return Programs.Ser;
	}
	return Pipelines->IsReady(Programs.Base) ? Programs.Base : rhi::InvalidPipelineHandle;
}

void CPathTracer::Dispatch (CRenderContext& Context, bool bReference, bool bAccumulate)
{
	// Chosen before the constants are filled: SER when wanted and built, else Base, so a failed SER build falls back to
	// Base (its build logged an error); with neither built nothing is recorded, the radiance cache's work included.
	const rhi::HPipeline pipeline = SelectPipeline(Settings.bShaderExecutionReordering);
	if (pipeline == rhi::InvalidPipelineHandle || !Targets.Diffuse.IsValid())
	{
		return;
	}

	gpu::SPathTracerConstants c = {};
	c.SamplesPerPixel = (std::max)(Settings.SamplesPerPixel, 1u);
	c.MaxBounces = Settings.MaxBounces;
	c.RussianRouletteDepth = Settings.RussianRouletteDepth;
	c.RisCandidates = (std::clamp)(Settings.RisCandidates, 1u, 32u);
	c.RisCandidatesSecondary = (std::clamp)(Settings.RisCandidatesSecondary, 1u, 32u);
	c.IndirectClamp = bReference ? 0.0f : Settings.IndirectClamp;
	c.MinRoughness = Settings.MinRoughness;
	c.DebugMode = Settings.DebugMode;
	c.Flags = 0u;
	// From the pipeline bound: only the SER build's DXIL reorders, and Base's with the flag would send the bounces down
	// plain TraceRay.
	if (pipeline == Programs.Ser)
	{
		c.Flags |= gpu::PathFlag_Reorder;
	}
	if (!bReference)
	{
		c.Flags |= gpu::PathFlag_SplitLobes;
	}
	if (Settings.bPortalPreFilter)
	{
		c.Flags |= gpu::PathFlag_PortalPreFilter;
	}
	if (Settings.bPathRegularization && !bReference)
	{
		c.Flags |= gpu::PathFlag_Regularize;
	}
	if (Settings.bDisableNee)
	{
		c.Flags |= gpu::PathFlag_DisableNee;
	}
	if (Settings.bDisableBsdfMis)
	{
		c.Flags |= gpu::PathFlag_DisableBsdfMis;
	}
	if (bAccumulate)
	{
		c.Flags |= gpu::PathFlag_Accumulate;
	}
	if (Settings.bNormalMaps)
	{
		c.Flags |= gpu::PathFlag_NormalMaps;
	}
	if (Settings.bWhiteFurnace)
	{
		c.Flags |= gpu::PathFlag_WhiteFurnace;
	}
	if (Settings.bPortalGuiding)
	{
		c.Flags |= gpu::PathFlag_PortalGuiding;
	}
	if (Settings.bInlineRayQueries)
	{
		c.Flags |= gpu::PathFlag_InlineBounces;
	}
	// Validation modes measure the plain estimator: no queries, and no updates either, since the
	// update paths would fill the cells with that mode's radiance (white furnace: 3x the real
	// lighting on average in the demo view) and serve it for many frames afterwards.
	const bool bValidation = Settings.bWhiteFurnace || Settings.bDisableNee || Settings.bDisableBsdfMis;
	if (Settings.bPrimarySurfaceReplacement && !bReference && !bValidation)
	{
		c.Flags |= gpu::PathFlag_PrimarySurfaceReplacement;
	}
	c.OutDiffuse = Targets.Diffuse.Uav;
	c.OutSpecular = Targets.Specular.Uav;
	c.OutNormalRoughness = Targets.NormalRoughness.Uav;
	c.OutViewZ = Targets.ViewZ.Uav;
	c.OutMotionVectors = Targets.MotionVectors.Uav;
	c.OutDiffuseAlbedo = Targets.DiffuseAlbedo.Uav;
	c.OutSpecularAlbedo = Targets.SpecularAlbedo.Uav;
	c.OutEmission = Targets.Emission.Uav;
	c.OutAccumulation = Targets.Accumulation.Uav;
	c.OutDebug = Settings.DebugMode != gpu::PathDebug_None ? Targets.Debug.Uav : FRT_INVALID_INDEX;
	c.OutComposite = Targets.Composite.Uav;
	c.Cache.KeyBuffer = c.Cache.AccumulationBuffer = c.Cache.ResolvedBuffer = FRT_INVALID_INDEX;

	for (rhi::SGpuTexture* t : {
		&Targets.Diffuse, &Targets.Specular, &Targets.NormalRoughness, &Targets.ViewZ, &Targets.MotionVectors,
		&Targets.DiffuseAlbedo, &Targets.SpecularAlbedo, &Targets.Emission, &Targets.Composite, &Targets.Accumulation,
		&Targets.Debug
	})
	{
		Context.Barriers.Transition(*t, nvrhi::ResourceStates::UnorderedAccess);
	}
	Context.FlushBarriers();

	// (Validation modes, see above.) Idle also clears the cache when real-time rendering resumes.
	if (!bReference && !bValidation)
	{
		RadianceCache.Prepare(Context, c.Cache);
		RadianceCache.Update(Context, c, Width, Height);
	}
	else
	{
		RadianceCache.MarkIdle();
	}
	Context.PushPassConstants(c);
	// The ray-tracing state binds the compute set, so b2 at its latest version, which dispatchRays re-points at any later
	// write (d3d12-raytracing.cpp:2175): the push may come before the state set or after it.
	if (Context.SetRayTracingState(pipeline))
	{
		// The bound line, when the pipeline or the bounce mode differs from this view's last one. The bounces trace
		// through TraceRay (HitObject's under SER) unless they are inline and not reordered (PathTracer.hlsl's
		// TraceScene). Camera rays follow the inline flag but are never reordered, so under SER with inline bounces on
		// they stay inline.
		const bool bTraceRayBounces =
			(c.Flags & gpu::PathFlag_InlineBounces) == 0u || (c.Flags & gpu::PathFlag_Reorder) != 0u;
		if (pipeline != LoggedPipeline || bTraceRayBounces != bLoggedTraceRayBounces)
		{
			LoggedPipeline = pipeline;
			bLoggedTraceRayBounces = bTraceRayBounces;
			log::Info(
				"rhi", "path tracer: {} pipeline bound, {} bounces", pipeline == Programs.Ser ? "SER" : "Base",
				bTraceRayBounces ? "TraceRay" : "inline");
		}
		{
			// Scope name kept for the profiling pipeline (MetricsAggregator reads "RT_Dispatch"). It brackets the
			// dispatch alone: the root signature, the pipeline and the bindings were set above.
			FRT_GPU_SCOPE(Context.CommandList, "RT_Dispatch");
			Context.CommandList->dispatchRays(nvrhi::rt::DispatchRaysArguments().setWidth(Width).setHeight(Height));
		}
	}

	for (rhi::SGpuTexture* t : {
		&Targets.Diffuse, &Targets.Specular, &Targets.NormalRoughness, &Targets.ViewZ, &Targets.MotionVectors,
		&Targets.DiffuseAlbedo, &Targets.SpecularAlbedo, &Targets.Emission, &Targets.Composite, &Targets.Accumulation,
		&Targets.Debug
	})
	{
		Context.Barriers.Transition(*t, nvrhi::ResourceStates::ShaderResource);
	}
	Context.FlushBarriers();
}

void CPathTracer::Remodulate (
	CRenderContext& Context,
	rhi::SGpuTexture& DiffuseIn,
	rhi::SGpuTexture& SpecularIn,
	rhi::SGpuTexture& Output)
{
	FRT_GPU_SCOPE(Context.CommandList, "PT_Remodulate");
	constexpr nvrhi::ResourceStates read = nvrhi::ResourceStates::ShaderResource;
	Context.Barriers.Transition(DiffuseIn, read);
	Context.Barriers.Transition(SpecularIn, read);
	Context.Barriers.Transition(Targets.DiffuseAlbedo, read);
	Context.Barriers.Transition(Targets.SpecularAlbedo, read);
	Context.Barriers.Transition(Targets.Emission, read);
	Context.Barriers.Transition(Output, nvrhi::ResourceStates::UnorderedAccess);
	const uint32 constants[8] = {
		DiffuseIn.Srv, SpecularIn.Srv, Targets.DiffuseAlbedo.Srv, Targets.SpecularAlbedo.Srv,
		Targets.Emission.Srv, Output.Uav, Width, Height
	};
	Context.SetRootConstants(constants, 8u);
	// Dispatch flushes the transitions above, at the point the explicit flush did: no request comes between.
	Context.Dispatch2D(Programs.Remodulate, Width, Height);
	Context.Barriers.Transition(Output, read);
	Context.FlushBarriers();
}

void CPathTracer::DrawSettingsUi (SPathTracerSettings& Edit, SRadianceCacheSettings& EditCache)
{
	int spp = static_cast<int>(Edit.SamplesPerPixel);
	if (ImGui::SliderInt("Samples / pixel", &spp, 1, 64))
	{
		Edit.SamplesPerPixel = static_cast<uint32>(spp);
	}
	int bounces = static_cast<int>(Edit.MaxBounces);
	if (ImGui::SliderInt("Max bounces", &bounces, 0, 32))
	{
		Edit.MaxBounces = static_cast<uint32>(bounces);
	}
	int rr = static_cast<int>(Edit.RussianRouletteDepth);
	if (ImGui::SliderInt("Russian roulette from", &rr, 1, 32))
	{
		Edit.RussianRouletteDepth = static_cast<uint32>(rr);
	}
	int ris = static_cast<int>(Edit.RisCandidates);
	if (ImGui::SliderInt("RIS light candidates", &ris, 1, 32))
	{
		Edit.RisCandidates = static_cast<uint32>(ris);
	}
	int ris2 = static_cast<int>(Edit.RisCandidatesSecondary);
	if (ImGui::SliderInt("RIS candidates (bounces)", &ris2, 1, 32))
	{
		Edit.RisCandidatesSecondary = static_cast<uint32>(ris2);
	}
	ImGui::SliderFloat("Indirect clamp (0 = off)", &Edit.IndirectClamp, 0.0f, 100.0f, "%.1f");
	ImGui::SliderFloat("Min roughness", &Edit.MinRoughness, 0.0f, 0.5f, "%.3f");
	ImGui::Checkbox("Normal maps", &Edit.bNormalMaps);
	ImGui::Checkbox("Path regularisation (real time)", &Edit.bPathRegularization);
	ImGui::Checkbox("Portal-guided sky sampling", &Edit.bPortalGuiding);
	ImGui::Checkbox("Legacy portal pre-filter", &Edit.bPortalPreFilter);
	ImGui::Checkbox("Primary surface replacement (mirrors)", &Edit.bPrimarySurfaceReplacement);
	const bool bSerAvailable = IsSerAvailable();
	ImGui::BeginDisabled(!bSerAvailable);
	ImGui::Checkbox("Shader execution reordering", &Edit.bShaderExecutionReordering);
	ImGui::EndDisabled();
	if (!bSerAvailable)
	{
		ImGui::SameLine();
		ImGui::TextDisabled("(unavailable)");
	}
	if (ImGui::TreeNode("Validation"))
	{
		ImGui::Checkbox("BSDF sampling only (no NEE)", &Edit.bDisableNee);
		ImGui::Checkbox("NEE only for emitters", &Edit.bDisableBsdfMis);
		ImGui::Checkbox("White furnace", &Edit.bWhiteFurnace);
		ImGui::TreePop();
	}
	if (ImGui::TreeNode("Radiance cache (real time)"))
	{
		RadianceCache.DrawSettingsUi(EditCache);
		ImGui::TreePop();
	}
	static const char* kDebugModes[] = {
		"None", "Base colour", "Shading normal", "Geometric normal", "Roughness", "Metallic", "Emission",
		"Motion vectors", "View Z", "Path length", "Direct only", "Indirect only", "UV", "Instance / section",
		"First bounce hit", "Radiance cache", "Radiance cache cells"
	};
	int mode = static_cast<int>(Edit.DebugMode);
	if (ImGui::Combo("Debug view", &mode, kDebugModes, static_cast<int>(std::size(kDebugModes))))
	{
		Edit.DebugMode = static_cast<uint32>(mode);
	}
}
}
