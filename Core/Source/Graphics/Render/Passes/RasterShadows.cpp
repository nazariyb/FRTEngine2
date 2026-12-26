#include "Graphics/Render/Passes/RasterShadows.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

#include "Graphics/Render/Scene/GpuScene.h"
#include "Profiler/Profiler.h"


namespace frt::graphics
{
using namespace DirectX;


namespace
{
constexpr float kPiF = 3.14159265358979323846f;

// SVertex (GraphicsCoreTypes.h) read as position and uv, from vertex buffer 0, per vertex. The stride is the layout's,
// SVertex's size on every attribute: nvrhi binds the buffer with it (d3d12-graphics.cpp:405), where the native
// recording bound each draw's own vertex buffer view.
std::vector<nvrhi::VertexAttributeDesc> MakeShadowVertexAttributes ()
{
	constexpr uint32 stride = static_cast<uint32>(sizeof(SVertex));
	return {
		nvrhi::VertexAttributeDesc()
			.setName("POSITION")
			.setFormat(nvrhi::Format::RGB32_FLOAT)
			.setArraySize(1u)
			.setBufferIndex(0u)
			.setOffset(0u)
			.setElementStride(stride)
			.setIsInstanced(false),
		nvrhi::VertexAttributeDesc()
			.setName("TEXCOORD")
			.setFormat(nvrhi::Format::RG32_FLOAT)
			.setArraySize(1u)
			.setBufferIndex(0u)
			.setOffset(12u)
			.setElementStride(stride)
			.setIsInstanced(false),
	};
}

void StoreView (
	gpu::SRasterShadowView& Out,
	const XMMATRIX& ViewProj,
	float OffsetU,
	float OffsetV,
	float ScaleU,
	float ScaleV)
{
	XMStoreFloat4x4(&Out.ViewProj, ViewProj);
	Out.AtlasRect = { OffsetU, OffsetV, ScaleU, ScaleV };
}
}


bool IsBoxOutsideView (const XMMATRIX& ViewProj, const XMFLOAT3& Min, const XMFLOAT3& Max)
{
	uint32 outsideAll = 0x3Fu;
	for (uint32 c = 0; c < 8u; ++c)
	{
		const XMVECTOR corner =
			XMVectorSet((c & 1u) ? Max.x : Min.x, (c & 2u) ? Max.y : Min.y, (c & 4u) ? Max.z : Min.z, 1.0f);
		XMFLOAT4 clip;
		XMStoreFloat4(&clip, XMVector4Transform(corner, ViewProj));
		uint32 outside = 0u;
		outside |= clip.x < -clip.w ? 0x01u : 0u;
		outside |= clip.x > clip.w ? 0x02u : 0u;
		outside |= clip.y < -clip.w ? 0x04u : 0u;
		outside |= clip.y > clip.w ? 0x08u : 0u;
		outside |= clip.z < 0.0f ? 0x10u : 0u;
		outside |= clip.z > clip.w ? 0x20u : 0u;
		outsideAll &= outside;
		if (outsideAll == 0u)
		{
			return false;
		}
	}
	return outsideAll != 0u;
}

std::array<rhi::SNamedGraphicsPipelineDesc, 2> CRasterShadows::MakePipelineDescs ()
{
	// Depth only into a map: no colour target, D32, tested and written in reversed Z, nothing blended.
	rhi::SGraphicsPipelineDesc opaque;
	opaque.VertexShader = MakeShaderDesc("Raster/Shadow.hlsl", "VsShadow", "vs_6_6");
	opaque.PixelShader = MakeShaderDesc("Raster/Shadow.hlsl", "PsShadowOpaque", "ps_6_6");
	opaque.VertexAttributes = MakeShadowVertexAttributes();
	opaque.RenderTargetCount = 0u;
	opaque.DepthFormat = nvrhi::Format::D32;
	opaque.bDepthTest = true;
	opaque.bDepthWrite = true;
	opaque.DepthFunc = nvrhi::ComparisonFunc::GreaterOrEqual;
	opaque.CullMode = nvrhi::RasterCullMode::None;   // thin and open meshes must shadow from both sides
	opaque.bAlphaBlend = false;
	// Alpha-tested casters run the main pass's alpha test, so cut-out leaves cast cut-out shadows (Shadow.hlsl).
	rhi::SGraphicsPipelineDesc masked = opaque;
	masked.PixelShader = MakeShaderDesc("Raster/Shadow.hlsl", "PsShadowMasked", "ps_6_6");
	// The names as constants first: MSVC 14.38 rejects (C7595) a literal that initializes an FStringLiteral member of an
	// aggregate built at run time (Containers/StringView.h).
	constexpr FStringLiteral opaqueName = "RasterShadow_Opaque";
	constexpr FStringLiteral maskedName = "RasterShadow_Masked";
	return {
		rhi::SNamedGraphicsPipelineDesc { opaqueName, std::move(opaque) },
		rhi::SNamedGraphicsPipelineDesc { maskedName, std::move(masked) }
	};
}

nvrhi::TextureDesc CRasterShadows::MakeShadowMapDesc (uint32 Width, uint32 Height, FStringLiteral Name)
{
	// A 2D texture of one mip, D32 over an R32_TYPELESS resource, so the framebuffer's DSV and the clears' are
	// D32_FLOAT and the receivers' SRV R32_FLOAT; created in DepthWrite, where each frame's first request starts; the
	// optimized clear value is depth 0 (reversed Z: far), which nvrhi reads from the colour's r
	// (d3d12-texture.cpp:290-310).
	nvrhi::TextureDesc desc;
	desc.setWidth(Width)
		.setHeight(Height)
		.setFormat(nvrhi::Format::D32)
		.setIsTypeless(true)
		.setIsRenderTarget(true)
		.setInitialState(nvrhi::ResourceStates::DepthWrite)
		.setKeepInitialState(false)
		.setClearValue(nvrhi::Color(0.0f))
		.setDebugName(Name.CStr());
	desc.isShaderResource = true;
	return desc;
}

nvrhi::Viewport CRasterShadows::MakeSunViewport ()
{
	return nvrhi::Viewport(static_cast<float>(SunShadowSize), static_cast<float>(SunShadowSize));
}

nvrhi::Viewport CRasterShadows::MakeFaceViewport (uint32 Cube, uint32 Face)
{
	const uint32 x = Face * CubeTileSize;
	const uint32 y = Cube * CubeTileSize;
	return nvrhi::Viewport(
		static_cast<float>(x), static_cast<float>(x + CubeTileSize), static_cast<float>(y),
		static_cast<float>(y + CubeTileSize), 0.0f, 1.0f);
}

void CRasterShadows::Initialize (
	rhi::CDevice& InDevice,
	rhi::CLiveNvrhiObjects& LiveObjects,
	rhi::CPipelineLibrary& InPipelines)
{
	Device = &InDevice;
	Pipelines = &InPipelines;

	const std::array<rhi::SNamedGraphicsPipelineDesc, 2> programs = MakePipelineDescs();
	OpaquePipeline = Pipelines->CreateGraphics(programs[0].Name, programs[0].Desc);
	MaskedPipeline = Pipelines->CreateGraphics(programs[1].Name, programs[1].Desc);

	SunShadow = Device->CreateTexture(MakeShadowMapDesc(SunShadowSize, SunShadowSize, "Raster_SunShadow"));
	LocalShadow = Device->CreateTexture(
		MakeShadowMapDesc(6u * CubeTileSize, gpu::RasterMaxCubeShadows * CubeTileSize, "Raster_CubeShadows"));

	// Each map is the depth attachment of a framebuffer of its own, through a writable DSV that nvrhi makes and keeps
	// in the framebuffer (d3d12-graphics.cpp:253-266): D32_FLOAT over mip 0, as the native recording's DSV was.
	auto makeFramebuffer = [&] (const rhi::SGpuTexture& Map, FStringView Name)
	{
		nvrhi::FramebufferHandle framebuffer =
			Device->GetNvrhi()->createFramebuffer(nvrhi::FramebufferDesc().setDepthAttachment(
				nvrhi::FramebufferAttachment().setTexture(Map.Texture).setReadOnly(false)));
		if (!framebuffer)
		{
			throw std::runtime_error("nvrhi: a shadow map's framebuffer could not be created");
		}
		LiveObjects.Add(framebuffer.Get(), "framebuffer", Name);
		return framebuffer;
	};
	SunFramebuffer = makeFramebuffer(SunShadow, "RasterShadows_Sun");
	AtlasFramebuffer = makeFramebuffer(LocalShadow, "RasterShadows_Atlas");
}

void CRasterShadows::Shutdown ()
{
	if (!Device)
	{
		return;
	}
	// A frame in flight may still draw through the framebuffers, which hold the maps: both retire with this frame's
	// fence, as the maps do (N8).
	Device->DeferRelease(SunFramebuffer.Get());
	Device->DeferRelease(AtlasFramebuffer.Get());
	SunFramebuffer = nullptr;
	AtlasFramebuffer = nullptr;
	Device->Destroy(SunShadow);
	Device->Destroy(LocalShadow);
	Device = nullptr;
}

void CRasterShadows::RenderView (
	CRenderContext& Context,
	const CGpuScene& Scene,
	uint32 ViewIndex,
	nvrhi::IFramebuffer* Framebuffer,
	const nvrhi::Viewport& Viewport,
	const XMMATRIX& ViewProj,
	uint32 SkipInstance)
{
	// The map's framebuffer and the view's viewport with its integer scissor (R7). Value-initialized: the index binding's
	// format and offset have no initializer (nvrhi.h:2786-2787), and setGraphicsState compares them
	// (d3d12-graphics.cpp:319).
	nvrhi::GraphicsState state {};
	state.setFramebuffer(Framebuffer).setViewport(nvrhi::ViewportState().addViewportAndScissorRect(Viewport));
	// Opaque casters first, then the alpha-tested ones: two pipeline switches per view.
	for (uint32 pass = 0; pass < 2u; ++pass)
	{
		nvrhi::IGraphicsPipeline* pipeline = Pipelines->GetGraphics(pass == 0u ? OpaquePipeline : MaskedPipeline);
		if (!pipeline)
		{
			continue;
		}
		state.setPipeline(pipeline);
		for (const SSceneDraw& draw : Scene.GetDraws())
		{
			const bool bMasked = draw.bAlphaTested || draw.bAlphaBlend;
			if (bMasked != (pass == 1u) || draw.bHelper || draw.InstanceIndex == SkipInstance
				|| IsBoxOutsideView(ViewProj, draw.BoundsMin, draw.BoundsMax))
			{
				continue;
			}
			// b0's first four DWORDs, which Shadow.hlsl reads; SetGraphicsState pushes the whole graphics shadow.
			const gpu::SRasterShadowDrawConstants constants = { draw.InstanceIndex, draw.GeometryIndex, ViewIndex, 0u };
			static_assert(sizeof(constants) == 4u * sizeof(uint32), "the shadow draw constants are four DWORDs");
			Context.SetGraphicsRootConstants(reinterpret_cast<const uint32*>(&constants), 4u);
			// The section's buffers with every binding field set (R6): slot 0 at offset 0, whose stride the program's input
			// layout gives (R5), and R32_UINT indices from offset 0.
			state.vertexBuffers = {
				nvrhi::VertexBufferBinding().setBuffer(draw.VertexBuffer).setSlot(0u).setOffset(0u)
			};
			state.setIndexBuffer(nvrhi::IndexBufferBinding()
				.setBuffer(draw.IndexBuffer)
				.setFormat(nvrhi::Format::R32_UINT)
				.setOffset(0u));
			// nvrhi re-sends only what changed since the previous state set: from one draw to the next, the buffers when the
			// draw's model differs.
			Context.SetGraphicsState(state);
			// The start vertex is the base vertex (d3d12-graphics.cpp:573); a section's vertex offset is never negative.
			Context.CommandList->drawIndexed(nvrhi::DrawArguments()
				.setVertexCount(draw.IndexCount)
				.setStartIndexLocation(draw.IndexOffset)
				.setStartVertexLocation(static_cast<uint32>(draw.VertexOffset)));
		}
	}
}

void CRasterShadows::Execute (
	CRenderContext& Context,
	const CGpuScene& Scene,
	bool bShadows,
	uint32 MaxEmitters,
	gpu::SRasterConstants& Constants)
{
	FRT_GPU_SCOPE(Context.CommandList, "RasterShadows");
	const gpu::SFrameConstants& frame = *Context.Frame;

	Constants.SunShadowMap = SunShadow.Srv;
	Constants.LocalShadowMap = LocalShadow.Srv;
	Constants.SunShadowTexel = { 1.0f / SunShadowSize, 1.0f / SunShadowSize };
	Constants.LocalShadowTexel = { 1.0f / LocalShadow.Width, 1.0f / LocalShadow.Height };
	Constants.LocalShadowTileTexels = static_cast<float>(CubeTileSize);

	// ---- sun: orthographic, fitted to the scene's world bounds as seen from the sun ----
	const bool bSun = bShadows && (frame.Flags & gpu::FrameFlag_SunEnabled) != 0u;
	XMMATRIX sunViewProj = XMMatrixIdentity();
	if (bSun)
	{
		const XMFLOAT3 lo = Scene.GetSceneBoundsMin();
		const XMFLOAT3 hi = Scene.GetSceneBoundsMax();
		const XMVECTOR toSun = XMVector3Normalize(XMLoadFloat3(&frame.SunDirection));
		const XMVECTOR up = std::abs(frame.SunDirection.y) > 0.99f
			? XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f)
			: XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
		const XMVECTOR center = XMVectorSet(0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y), 0.5f * (lo.z + hi.z), 1.0f);
		const XMMATRIX view = XMMatrixLookToLH(center, XMVectorNegate(toSun), up);
		XMFLOAT3 lmin = { 1e30f, 1e30f, 1e30f };
		XMFLOAT3 lmax = { -1e30f, -1e30f, -1e30f };
		for (uint32 c = 0; c < 8u; ++c)
		{
			XMFLOAT3 p;
			XMStoreFloat3(
				&p,
				XMVector3TransformCoord(
					XMVectorSet((c & 1u) ? hi.x : lo.x, (c & 2u) ? hi.y : lo.y, (c & 4u) ? hi.z : lo.z, 1.0f), view));
			lmin = { (std::min)(lmin.x, p.x), (std::min)(lmin.y, p.y), (std::min)(lmin.z, p.z) };
			lmax = { (std::max)(lmax.x, p.x), (std::max)(lmax.y, p.y), (std::max)(lmax.z, p.z) };
		}
		// Two texels of margin keep the PCF footprint of boundary receivers inside the map.
		const float marginX = 2.0f * (lmax.x - lmin.x) / SunShadowSize + 1e-3f;
		const float marginY = 2.0f * (lmax.y - lmin.y) / SunShadowSize + 1e-3f;
		const float l = lmin.x - marginX, r = lmax.x + marginX;
		const float b = lmin.y - marginY, t = lmax.y + marginY;
		const float zn = lmin.z - 0.1f, zf = lmax.z + 0.1f;
		// Reversed-Z orthographic projection: z' = (zf - z) / (zf - zn).
		// clang-format off
		const XMMATRIX proj(
			2.0f / (r - l), 0.0f, 0.0f, 0.0f,
			0.0f, 2.0f / (t - b), 0.0f, 0.0f,
			0.0f, 0.0f, -1.0f / (zf - zn), 0.0f,
			-(r + l) / (r - l), -(t + b) / (t - b), zf / (zf - zn), 1.0f);
		// clang-format on
		sunViewProj = XMMatrixMultiply(view, proj);
		StoreView(Constants.Views[gpu::RasterSunShadowView], sunViewProj, 0.0f, 0.0f, 1.0f, 1.0f);
		Constants.SunShadowTexelWorld = (std::max)(r - l, t - b) / SunShadowSize;
		Constants.Flags |= gpu::RasterFlag_SunShadow;
	}

	// ---- cube shadows, one atlas row each: the emitters, then the portals of an enclosure ----
	// Reversed infinite perspective faces. An emitter's views start at its surface and leave
	// its own instance out; a portal's views look in through the opening and skip the face that
	// looks out (receivers on that side are outside the enclosure).
	struct SCubeShadow
	{
		XMFLOAT3 Center = {};
		float LightRadius = 0.0f;
		float NearZ = 0.01f;
		uint32 SkipInstance = FRT_INVALID_INDEX;
		uint32 SkipFace = 6u;
	};
	SCubeShadow cubes[gpu::RasterMaxCubeShadows];
	uint32 cubeCount = 0u;

	const std::vector<SRasterEmitter>& emitters = Scene.GetRasterEmitters();
	const uint32 emitterCount =
		(std::min)({ static_cast<uint32>(emitters.size()), gpu::RasterMaxEmitters, MaxEmitters });
	Constants.EmitterCount = emitterCount;
	for (uint32 e = 0; e < emitterCount; ++e)
	{
		const SRasterEmitter& src = emitters[e];
		gpu::SRasterEmitterData& dst = Constants.Emitters[e];
		dst.Position = src.Position;
		dst.Radius = src.Radius;
		dst.Radiance = src.Radiance;
		dst.ShadowView = FRT_INVALID_INDEX;
		if (bShadows && cubeCount < gpu::RasterMaxCubeShadows)
		{
			dst.ShadowView = 1u + 6u * cubeCount;
			SCubeShadow& cube = cubes[cubeCount++];
			cube.Center = src.Position;
			cube.LightRadius = src.Radius;
			cube.NearZ = (std::max)(src.Radius * 1.05f, 0.01f);
			cube.SkipInstance = src.InstanceIndex;
		}
	}
	const XMVECTOR faceDirs[6] = {
		XMVectorSet(1, 0, 0, 0), XMVectorSet(-1, 0, 0, 0), XMVectorSet(0, 1, 0, 0),
		XMVectorSet(0, -1, 0, 0), XMVectorSet(0, 0, 1, 0), XMVectorSet(0, 0, -1, 0)
	};
	const XMVECTOR faceUps[6] = {
		XMVectorSet(0, 1, 0, 0), XMVectorSet(0, 1, 0, 0), XMVectorSet(0, 0, -1, 0),
		XMVectorSet(0, 0, 1, 0), XMVectorSet(0, 1, 0, 0), XMVectorSet(0, 1, 0, 0)
	};
	Constants.PortalShadowViews = { FRT_INVALID_INDEX, FRT_INVALID_INDEX, FRT_INVALID_INDEX, FRT_INVALID_INDEX };
	for (uint32 p = 0; p < (std::min)(Constants.PortalCount, gpu::RasterMaxPortals); ++p)
	{
		if (!bShadows || cubeCount >= gpu::RasterMaxCubeShadows)
		{
			break;
		}
		const gpu::SPortalData& portal = Constants.Portals[p];
		(&Constants.PortalShadowViews.x)[p] = 1u + 6u * cubeCount;
		SCubeShadow& cube = cubes[cubeCount++];
		// A few centimetres OUTSIDE the opening, looking in: the interior is then seen through the
		// opening itself, so no sky gets in where the authored portal is not actually open (a
		// portal placed over a solid roof shadows everything below it).
		cube.Center = {
			portal.Center.x - portal.Normal.x * 0.05f, portal.Center.y - portal.Normal.y * 0.05f,
			portal.Center.z - portal.Normal.z * 0.05f
		};
		cube.LightRadius = std::sqrt(portal.Area / kPiF);
		cube.NearZ = 0.02f;
		float best = 0.5f;
		for (uint32 f = 0; f < 6u; ++f)
		{
			XMFLOAT3 d;
			XMStoreFloat3(&d, faceDirs[f]);
			const float outward = -(d.x * portal.Normal.x + d.y * portal.Normal.y + d.z * portal.Normal.z);
			if (outward > best)
			{
				best = outward;
				cube.SkipFace = f;
			}
		}
	}

	// A guard band of a few texels around each face keeps the PCF footprint inside the tile.
	const float scale = 1.0f / (1.0f + 2.0f * 3.0f / CubeTileSize);
	XMMATRIX faceViewProj[gpu::RasterMaxCubeShadows][6];
	for (uint32 c = 0; c < cubeCount; ++c)
	{
		const SCubeShadow& cube = cubes[c];
		// clang-format off
		const XMMATRIX proj(
			scale, 0.0f, 0.0f, 0.0f,
			0.0f, scale, 0.0f, 0.0f,
			0.0f, 0.0f, 0.0f, 1.0f,
			0.0f, 0.0f, cube.NearZ, 0.0f);
		// clang-format on
		const XMVECTOR position = XMLoadFloat3(&cube.Center);
		for (uint32 f = 0; f < 6u; ++f)
		{
			faceViewProj[c][f] = XMMatrixMultiply(XMMatrixLookToLH(position, faceDirs[f], faceUps[f]), proj);
			gpu::SRasterShadowView& view = Constants.Views[1u + 6u * c + f];
			StoreView(
				view, faceViewProj[c][f], static_cast<float>(f * CubeTileSize) / LocalShadow.Width,
				static_cast<float>(c * CubeTileSize) / LocalShadow.Height,
				static_cast<float>(CubeTileSize) / LocalShadow.Width,
				static_cast<float>(CubeTileSize) / LocalShadow.Height);
			view.Origin = cube.Center;
			view.LightRadius = cube.LightRadius;
		}
	}

	// ---- render ----
	Context.Barriers.Transition(SunShadow, nvrhi::ResourceStates::DepthWrite);
	Context.Barriers.Transition(LocalShadow, nvrhi::ResourceStates::DepthWrite);
	Context.FlushBarriers();
	// Graphics b2, whose views the vertex shader projects with: the version every state set below binds.
	Context.PushGraphicsPassConstants(Constants);

	if (bSun)
	{
		// To the optimized clear value through the DSV nvrhi makes and keeps in the map (d3d12-texture.cpp:1140-1186):
		// ClearDepthStencilView of depth 0, as before. With automatic barriers off it requests nothing; the map is in
		// DepthWrite since the flush above.
		Context.CommandList->clearDepthStencilTexture(SunShadow.Texture, nvrhi::AllSubresources, true, 0.0f, false, 0u);
		RenderView(
			Context, Scene, gpu::RasterSunShadowView, SunFramebuffer, MakeSunViewport(), sunViewProj,
			FRT_INVALID_INDEX);
	}
	if (cubeCount > 0u)
	{
		Context.CommandList->clearDepthStencilTexture(
			LocalShadow.Texture, nvrhi::AllSubresources, true, 0.0f, false, 0u);
		for (uint32 c = 0; c < cubeCount; ++c)
		{
			for (uint32 f = 0; f < 6u; ++f)
			{
				if (f == cubes[c].SkipFace)
				{
					continue;
				}
				RenderView(
					Context, Scene, 1u + 6u * c + f, AtlasFramebuffer, MakeFaceViewport(c, f), faceViewProj[c][f],
					cubes[c].SkipInstance);
			}
		}
	}

	// NON_PIXEL_SHADER_RESOURCE | PIXEL_SHADER_RESOURCE, as before: nvrhi's ShaderResource (nvrhi.h:358-360).
	Context.Barriers.Transition(SunShadow, nvrhi::ResourceStates::ShaderResource);
	Context.Barriers.Transition(LocalShadow, nvrhi::ResourceStates::ShaderResource);
	Context.FlushBarriers();
}
}
