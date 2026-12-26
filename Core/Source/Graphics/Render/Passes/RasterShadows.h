#pragma once

#include <array>

#include "Graphics/Render/RenderContext.h"
#include "Shared/RasterData.h"


namespace frt::graphics
{
class CGpuScene;

// True when the box is entirely outside one clip plane of ViewProj (row-vector convention,
// reversed Z: 0 <= z <= w): the draw cannot touch the view.
FRT_CORE_API bool IsBoxOutsideView (
	const DirectX::XMMATRIX& ViewProj,
	const DirectX::XMFLOAT3& Min,
	const DirectX::XMFLOAT3& Max);


/**
 * Shadow maps of the raster preview, the renderer that has to work without ray tracing:
 *   - the sun: one orthographic view fitted to the scene bounds. Its projection depends on the
 *     sun direction and the scene only, never on the camera, so shadows do not swim or shimmer
 *     when the view moves (no cascade snapping needed at this scene scale);
 *   - cube maps, six tiles of one depth atlas each: the emitter sphere lights
 *     (CGpuScene::GetRasterEmitters), then the portals of an enclosed scene, whose sky light is
 *     shadowed like an area light's.
 * All views are reversed Z (cleared to 0, GREATER_EQUAL). Receivers filter them with PCF and
 * bias themselves (normal offset), see Raster/RasterPreview.hlsl.
 * The views are drawn through nvrhi (brief 2.8): each map is the depth attachment of a framebuffer of its own, and
 * every draw sets its state through CRenderContext::SetGraphicsState.
 */
class FRT_CORE_API CRasterShadows
{
public:
	// LiveObjects: the backend's live-object guard (CDevice keeps its own private), which the two framebuffers join, as
	// CGpuScene's and CFrameCapture's objects do.
	void Initialize (rhi::CDevice& Device, rhi::CLiveNvrhiObjects& LiveObjects, rhi::CPipelineLibrary& Pipelines);
	void Shutdown ();
	// Writes the emitters (up to MaxEmitters), the views and the shadow-map indices into
	// Constants and renders the views (all of them unshadowed when !bShadows). Reads the portals
	// the caller put into Constants.
	void Execute (
		CRenderContext& Context,
		const CGpuScene& Scene,
		bool bShadows,
		uint32 MaxEmitters,
		gpu::SRasterConstants& Constants);

	static constexpr uint32 SunShadowSize = 2048u;
	static constexpr uint32 CubeTileSize = 512u;

	// What Initialize creates and Execute draws with, as Core-Test reads them (brief 4.9). The two programs in the order
	// Initialize creates them, RasterShadow_Opaque, then RasterShadow_Masked: depth only, from SVertex's position and uv.
	static std::array<rhi::SNamedGraphicsPipelineDesc, 2> MakePipelineDescs ();
	// A shadow map: D32 over a typeless resource, a depth target and a shader resource (CDevice::GetSrvFormat reads it as
	// R32_FLOAT), created in DepthWrite, with the optimized clear depth 0 that every clear of it uses.
	static nvrhi::TextureDesc MakeShadowMapDesc (uint32 Width, uint32 Height, FStringLiteral Name);
	// The sun map's viewport, the whole map, and cube Cube's face Face's, the atlas tile in column Face and row Cube, in
	// nvrhi's min/max form. Both are integral, so the scissor nvrhi makes of a viewport (Rect(viewport), R7) is the
	// integer scissor the native recording set.
	static nvrhi::Viewport MakeSunViewport ();
	static nvrhi::Viewport MakeFaceViewport (uint32 Cube, uint32 Face);

private:
	void RenderView (
		CRenderContext& Context,
		const CGpuScene& Scene,
		uint32 ViewIndex,
		nvrhi::IFramebuffer* Framebuffer,
		const nvrhi::Viewport& Viewport,
		const DirectX::XMMATRIX& ViewProj,
		uint32 SkipInstance);

	rhi::CDevice* Device = nullptr;
	rhi::CPipelineLibrary* Pipelines = nullptr;
	rhi::HPipeline OpaquePipeline = rhi::InvalidPipelineHandle;
	rhi::HPipeline MaskedPipeline = rhi::InvalidPipelineHandle;
	rhi::SGpuTexture SunShadow;
	rhi::SGpuTexture LocalShadow;   // 6 x RasterMaxCubeShadows tiles of CubeTileSize
	// Each map as a framebuffer's depth attachment, written (not read-only): the DSV nvrhi makes and keeps in it.
	nvrhi::FramebufferHandle SunFramebuffer;
	nvrhi::FramebufferHandle AtlasFramebuffer;
};
}
