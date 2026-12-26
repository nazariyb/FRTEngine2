#pragma once

#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RenderSettings.h"
#include "Graphics/Render/Passes/RadianceCache.h"
#include "Shared/PathTracerData.h"


namespace frt::graphics
{

// Render-resolution targets written by the path tracer each frame.
struct SPathTracerTargets
{
	rhi::SGpuTexture Diffuse;           // RGBA16F demodulated diffuse + hit distance
	rhi::SGpuTexture Specular;          // RGBA16F demodulated specular + hit distance
	rhi::SGpuTexture NormalRoughness;   // RGBA16F
	rhi::SGpuTexture ViewZ;             // R32F
	rhi::SGpuTexture MotionVectors;     // RG16F
	rhi::SGpuTexture DiffuseAlbedo;     // RGBA8 (UNORM) demodulation factors
	rhi::SGpuTexture SpecularAlbedo;    // RGBA16F
	rhi::SGpuTexture Emission;          // RGBA16F primary emission / sky
	rhi::SGpuTexture Composite;         // RGBA16F radiance (before denoising), also remodulation target
	rhi::SGpuTexture Accumulation;      // RGBA32F reference accumulation (rgb mean, a = samples)
	rhi::SGpuTexture Debug;             // RGBA16F debug view
};


// The path tracer's programs in CPipelineLibrary, which every CPathTracer (one per render view) shares: the ray-tracing
// program of PathTracing/PathTracer.hlsl, its Shader Execution Reordering variant (InvalidPipelineHandle on a device
// without SER) and the remodulation pipeline.
struct SPathTracerPrograms
{
	rhi::HPipeline Base = rhi::InvalidPipelineHandle;
	rhi::HPipeline Ser = rhi::InvalidPipelineHandle;
	rhi::HPipeline Remodulate = rhi::InvalidPipelineHandle;
};


/**
 * Host side of PathTracing/PathTracer.hlsl for one render view: the render-resolution targets,
 * the view's radiance cache and the remodulation pass that turns (denoised) demodulated signals
 * back into radiance. The programs are CPipelineLibrary's (SPathTracerPrograms), shared by every
 * view: the ray-tracing ones are nvrhi pipelines with shader tables, which Dispatch traces through
 * CRenderContext::SetRayTracingState and dispatchRays.
 */
class FRT_CORE_API CPathTracer
{
public:
	CPathTracer () = default;
	CPathTracer (const CPathTracer&) = delete;
	CPathTracer& operator= (const CPathTracer&) = delete;

	// The programs' descriptions, which key the shader cache and so the DXIL (brief 4.8, R27): the library
	// PathTracing/PathTracer.hlsl, lib_6_8 with FRT_SER=0, or for SER lib_6_9 with FRT_SER=1 and its payload access
	// qualifiers off; a payload of 32 bytes, attributes of 8 and a recursion depth of 1. Core-Test pins all three.
	static rhi::SRayTracingPipelineDesc MakeRayTracingDesc (bool bSer);
	static rhi::SShaderCompileDesc MakeRemodulateDesc ();
	// Creates "PathTracer", then "PathTracer(SER)" when the device has SER, then "PathTracer_Remodulate": the order the
	// programs compile and hot-reload in. Another call gets the same handles back, as CPipelineLibrary dedupes by name.
	static SPathTracerPrograms RegisterPrograms (rhi::CPipelineLibrary& Pipelines, const rhi::SDeviceCaps& Caps);

	// Takes the programs from RegisterPrograms, whose dedupe returns the handles the renderer registered at start-up.
	void Initialize (rhi::CDevice& Device, rhi::CPipelineLibrary& Pipelines);
	void Shutdown ();
	void Resize (uint32 Width, uint32 Height);

	// Traces the frame. bReference selects progressive accumulation (and full-mixture BSDF
	// weights); otherwise the demodulated lobe split for the denoiser is produced, after the
	// radiance cache update + resolve that the real-time paths then query.
	void Dispatch (CRenderContext& Context, bool bReference, bool bAccumulate);

	// Composite = DiffuseIn * DiffuseAlbedo + SpecularIn * SpecularAlbedo + Emission.
	void Remodulate (
		CRenderContext& Context,
		rhi::SGpuTexture& DiffuseIn,
		rhi::SGpuTexture& SpecularIn,
		rhi::SGpuTexture& Output);

	SPathTracerTargets& GetTargets () { return Targets; }
	// The SER pipeline has a shader table: the device has SER and a view traced since start-up (the tables are built in
	// the first traced frame), so the editor's Raster views show it unavailable until then.
	bool IsSerAvailable () const;
	// The setting asks for SER and it is available: what Dispatch then binds.
	bool IsSerActive () const;
	uint32 GetWidth () const { return Width; }
	uint32 GetHeight () const { return Height; }

	// Edits the given settings (the renderer's profile); readouts come from this instance.
	void DrawSettingsUi (SPathTracerSettings& Edit, SRadianceCacheSettings& EditCache);

	SPathTracerSettings Settings;
	CRadianceCache RadianceCache;   // real-time mode only; updated and resolved inside Dispatch

private:
	void DestroyTargets ();
	// The pipeline to trace with: SER when wanted and its shader table exists, else Base when its table exists, else
	// InvalidPipelineHandle (nothing has been built: Dispatch records nothing).
	rhi::HPipeline SelectPipeline (bool bWantSer) const;

	rhi::CDevice* Device = nullptr;
	const rhi::CPipelineLibrary* Pipelines = nullptr;
	SPathTracerPrograms Programs;
	// What this view's last "[rhi] path tracer: ..." line said (brief 4.8): the pipeline bound and whether the bounces
	// were traced through TraceRay. It is logged again only when either changes, per view, as two views in different
	// modes would otherwise alternate it every frame.
	rhi::HPipeline LoggedPipeline = rhi::InvalidPipelineHandle;
	bool bLoggedTraceRayBounces = false;
	SPathTracerTargets Targets;
	uint32 Width = 0u;
	uint32 Height = 0u;
};
}
