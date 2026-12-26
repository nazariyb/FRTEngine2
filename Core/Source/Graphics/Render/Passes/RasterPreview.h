#pragma once

#include <array>

#include "Graphics/Render/Passes/RasterShadows.h"
#include "Graphics/Render/RenderContext.h"


namespace frt::graphics
{
class CGpuScene;


struct SRasterPreviewSettings
{
	uint32 DebugMode = 0u;                 // gpu::RasterDebug_*
	bool bShadows = true;                  // sun, emitter and portal shadow maps
	bool bEmitters = true;                 // emissive instances light the scene as sphere lights
	bool bAmbientOcclusion = true;         // GTAO from the depth prepass
	float AmbientOcclusionRadius = 1.0f;   // world units
};


/**
 * Forward raster preview into HDR + motion vectors + linear view depth, so the same temporal
 * upscaler and post chain run on it. Reversed-Z depth (cleared to 0, GREATER_EQUAL). It is also
 * the renderer of GPUs without ray tracing, so all of its lighting is raster-only: shadow maps
 * (CRasterShadows), prefiltered sky lighting and, for enclosed scenes, the sky through the
 * portals plus the scene's energy-balance ambient (see Raster/RasterPreview.hlsl).
 * Frame: shadow views -> depth prepass -> GTAO (Raster/AmbientOcclusion.hlsl) -> forward
 * shading against the prepass depth (no depth writes) -> sky -> blended surfaces.
 * The passes are drawn through nvrhi (brief 2.8): the prepass into a framebuffer of the depth alone, the shading, the
 * sky and the blended surfaces into one of the three targets over the same depth, and every draw sets its state
 * through CRenderContext::SetGraphicsState.
 */
class FRT_CORE_API CRasterPreview
{
public:
	// LiveObjects: the backend's live-object guard (CDevice keeps its own private), which the two framebuffers Resize
	// makes join, as the shadow maps' do (CRasterShadows::Initialize); it outlives Shutdown.
	void Initialize (rhi::CDevice& Device, rhi::CLiveNvrhiObjects& LiveObjects, rhi::CPipelineLibrary& Pipelines);
	void Shutdown ();
	void Resize (uint32 Width, uint32 Height);
	void Execute (CRenderContext& Context, const CGpuScene& Scene, float MipBias);
	void DrawSettingsUi ();

	rhi::SGpuTexture& GetColor () { return Color; }
	rhi::SGpuTexture& GetMotionVectors () { return Motion; }
	rhi::SGpuTexture& GetViewZ () { return ViewZ; }
	// The filtered GTAO the shading pass reads (R8_UNORM): the renderer's pass dumps copy it.
	rhi::SGpuTexture& GetAmbientOcclusion () { return Ao; }

	// What Initialize and Resize create and Execute draws with, as Core-Test reads them (brief 4.9). The five programs in
	// the order Initialize creates them: RasterPreview_Depth and RasterPreview_DepthMasked, the prepass, depth only;
	// RasterPreview_Opaque and RasterPreview_Blend, the shading into the three targets, tested against the prepass depth
	// without writing it; RasterPreview_Sky, a full-screen triangle into the same targets where no geometry wrote depth.
	static std::array<rhi::SNamedGraphicsPipelineDesc, 5> MakePipelineDescs ();
	// A shading target: a render target the shading writes and a shader resource the upscaler and the dumps read,
	// created in RenderTarget, with the optimized clear value (0,0,0,0) that every clear of it uses.
	static nvrhi::TextureDesc MakeColorTargetDesc (
		uint32 Width,
		uint32 Height,
		nvrhi::Format Format,
		FStringLiteral Name);
	// The prepass depth, Raster_Depth, described as the shadow maps are: D32 over a typeless resource, a depth target
	// and a shader resource (CDevice::GetSrvFormat reads it as R32_FLOAT, as GTAO does), created in DepthWrite, with the
	// optimized clear depth 0.
	static nvrhi::TextureDesc MakeDepthTargetDesc (uint32 Width, uint32 Height);
	// The prepass's framebuffer: Depth alone, written. The shading's: Color, Motion and ViewZ in that order (the pixel
	// shader's SV_Target0-2), each in its texture's own format over mip 0, and Depth through a writable DSV, as before,
	// though the shading tests it in DepthRead | ShaderResource with depth writes off (N6).
	static nvrhi::FramebufferDesc MakeDepthFramebufferDesc (nvrhi::ITexture* Depth);
	static nvrhi::FramebufferDesc MakeShadeFramebufferDesc (
		nvrhi::ITexture* Color,
		nvrhi::ITexture* Motion,
		nvrhi::ITexture* ViewZ,
		nvrhi::ITexture* Depth);

	SRasterPreviewSettings Settings;

private:
	rhi::CDevice* Device = nullptr;
	rhi::CLiveNvrhiObjects* LiveObjects = nullptr;
	rhi::CPipelineLibrary* Pipelines = nullptr;
	rhi::HPipeline DepthPipeline = rhi::InvalidPipelineHandle;
	rhi::HPipeline DepthMaskedPipeline = rhi::InvalidPipelineHandle;
	rhi::HPipeline AoPipeline = rhi::InvalidPipelineHandle;
	rhi::HPipeline AoFilterPipeline = rhi::InvalidPipelineHandle;
	rhi::HPipeline OpaquePipeline = rhi::InvalidPipelineHandle;
	rhi::HPipeline BlendPipeline = rhi::InvalidPipelineHandle;
	rhi::HPipeline SkyPipeline = rhi::InvalidPipelineHandle;
	CRasterShadows Shadows;
	rhi::SGpuTexture Color;
	rhi::SGpuTexture Motion;
	rhi::SGpuTexture ViewZ;
	rhi::SGpuTexture Depth;
	rhi::SGpuTexture AoRaw;
	rhi::SGpuTexture Ao;
	// The targets as framebuffers (MakeDepthFramebufferDesc, MakeShadeFramebufferDesc), made again with them in Resize:
	// each holds its textures and the RTVs and the DSV nvrhi makes for it, a DSV of its own over Depth in each.
	nvrhi::FramebufferHandle DepthFramebuffer;
	nvrhi::FramebufferHandle ShadeFramebuffer;
	uint32 Width = 0u;
	uint32 Height = 0u;
};
}
