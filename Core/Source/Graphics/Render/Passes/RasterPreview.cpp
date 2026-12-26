#include "Graphics/Render/Passes/RasterPreview.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>

#include "Graphics/Render/Scene/GpuScene.h"
#include "Profiler/Profiler.h"
#include "imgui.h"


namespace frt::graphics
{
namespace
{
// SVertex (GraphicsCoreTypes.h) read whole: position, uv, normal, tangent, bitangent and colour, from vertex buffer 0,
// per vertex. The stride is the layout's, SVertex's size on every attribute: nvrhi binds the buffer with it
// (d3d12-graphics.cpp:405), where the native recording bound each draw's own vertex buffer view.
std::vector<nvrhi::VertexAttributeDesc> MakeVertexAttributes ()
{
	constexpr uint32 stride = static_cast<uint32>(sizeof(SVertex));
	const auto attribute = [] (const char* Name, nvrhi::Format Format, uint32 Offset)
	{
		return nvrhi::VertexAttributeDesc()
			.setName(Name)
			.setFormat(Format)
			.setArraySize(1u)
			.setBufferIndex(0u)
			.setOffset(Offset)
			.setElementStride(stride)
			.setIsInstanced(false);
	};
	return {
		attribute("POSITION", nvrhi::Format::RGB32_FLOAT, 0u),
		attribute("TEXCOORD", nvrhi::Format::RG32_FLOAT, 12u),
		attribute("NORMAL", nvrhi::Format::RGB32_FLOAT, 20u),
		attribute("TANGENT", nvrhi::Format::RGB32_FLOAT, 32u),
		attribute("BITANGENT", nvrhi::Format::RGB32_FLOAT, 44u),
		attribute("COLOR", nvrhi::Format::RGBA32_FLOAT, 56u),
	};
}

// A framebuffer attachment of a whole target: its mip 0 and array slice 0, the only ones it has, in the texture's own
// format (UNKNOWN: nvrhi takes the texture's, misc.cpp:143-164), and for a depth target a writable DSV (isReadOnly
// false), as the native recording's DSV was.
nvrhi::FramebufferAttachment MakeAttachment (nvrhi::ITexture* Texture)
{
	return nvrhi::FramebufferAttachment()
		.setTexture(Texture)
		.setSubresources(nvrhi::TextureSubresourceSet(0u, 1u, 0u, 1u))
		.setFormat(nvrhi::Format::UNKNOWN)
		.setReadOnly(false);
}
}


std::array<rhi::SNamedGraphicsPipelineDesc, 5> CRasterPreview::MakePipelineDescs ()
{
	// Depth prepass: the same vertex shader as the shading pass (identical, precise positions),
	// so shading can test against this depth without writing it. Depth only, tested and written in reversed Z.
	rhi::SGraphicsPipelineDesc depth;
	depth.VertexShader = MakeShaderDesc("Raster/RasterPreview.hlsl", "VsMain", "vs_6_6");
	depth.PixelShader = MakeShaderDesc("Raster/RasterPreview.hlsl", "PsDepth", "ps_6_6");
	depth.VertexAttributes = MakeVertexAttributes();
	depth.RenderTargetCount = 0u;
	depth.DepthFormat = nvrhi::Format::D32;
	depth.bDepthTest = true;
	depth.bDepthWrite = true;
	depth.DepthFunc = nvrhi::ComparisonFunc::GreaterOrEqual;
	depth.CullMode = nvrhi::RasterCullMode::None;
	depth.bAlphaBlend = false;
	rhi::SGraphicsPipelineDesc depthMasked = depth;
	depthMasked.PixelShader = MakeShaderDesc("Raster/RasterPreview.hlsl", "PsDepthMasked", "ps_6_6");

	// Shading into Color, Motion and ViewZ, tested against the prepass depth, nothing blended.
	rhi::SGraphicsPipelineDesc opaque;
	opaque.VertexShader = MakeShaderDesc("Raster/RasterPreview.hlsl", "VsMain", "vs_6_6");
	opaque.PixelShader = MakeShaderDesc("Raster/RasterPreview.hlsl", "PsMain", "ps_6_6");
	opaque.VertexAttributes = MakeVertexAttributes();
	opaque.RenderTargetCount = 3u;
	opaque.RenderTargetFormats[0] = nvrhi::Format::RGBA16_FLOAT;
	opaque.RenderTargetFormats[1] = nvrhi::Format::RG16_FLOAT;
	opaque.RenderTargetFormats[2] = nvrhi::Format::R32_FLOAT;
	opaque.DepthFormat = nvrhi::Format::D32;
	opaque.bDepthTest = true;
	opaque.bDepthWrite = false;   // the prepass wrote it
	opaque.DepthFunc = nvrhi::ComparisonFunc::GreaterOrEqual;
	opaque.CullMode = nvrhi::RasterCullMode::None;
	opaque.bAlphaBlend = false;
	rhi::SGraphicsPipelineDesc blend = opaque;
	blend.bAlphaBlend = true;

	// The sky on the blended surfaces' description without vertices or blending: a full-screen triangle from
	// SV_VertexID, where no geometry wrote depth.
	rhi::SGraphicsPipelineDesc sky = blend;
	sky.VertexShader = MakeShaderDesc("Raster/RasterPreview.hlsl", "VsSky", "vs_6_6");
	sky.PixelShader = MakeShaderDesc("Raster/RasterPreview.hlsl", "PsSky", "ps_6_6");
	sky.VertexAttributes.clear();
	sky.bAlphaBlend = false;
	sky.bDepthWrite = false;
	sky.bDepthTest = true;

	// The names as constants first: MSVC 14.38 rejects (C7595) a literal that initializes an FStringLiteral member of an
	// aggregate built at run time (Containers/StringView.h).
	constexpr FStringLiteral depthName = "RasterPreview_Depth";
	constexpr FStringLiteral depthMaskedName = "RasterPreview_DepthMasked";
	constexpr FStringLiteral opaqueName = "RasterPreview_Opaque";
	constexpr FStringLiteral blendName = "RasterPreview_Blend";
	constexpr FStringLiteral skyName = "RasterPreview_Sky";
	return {
		rhi::SNamedGraphicsPipelineDesc { depthName, std::move(depth) },
		rhi::SNamedGraphicsPipelineDesc { depthMaskedName, std::move(depthMasked) },
		rhi::SNamedGraphicsPipelineDesc { opaqueName, std::move(opaque) },
		rhi::SNamedGraphicsPipelineDesc { blendName, std::move(blend) },
		rhi::SNamedGraphicsPipelineDesc { skyName, std::move(sky) }
	};
}

nvrhi::TextureDesc CRasterPreview::MakeColorTargetDesc (
	uint32 Width,
	uint32 Height,
	nvrhi::Format Format,
	FStringLiteral Name)
{
	// A 2D texture of one mip in Format, so the framebuffer's RTV and the clears' are Format and the SRV too; created
	// in RenderTarget, where each frame's first request starts; the optimized clear value is (0,0,0,0).
	nvrhi::TextureDesc desc;
	desc.setWidth(Width)
		.setHeight(Height)
		.setFormat(Format)
		.setIsRenderTarget(true)
		.setInitialState(nvrhi::ResourceStates::RenderTarget)
		.setKeepInitialState(false)
		.setClearValue(nvrhi::Color(0.0f))
		.setDebugName(Name.CStr());
	desc.isShaderResource = true;
	return desc;
}

nvrhi::TextureDesc CRasterPreview::MakeDepthTargetDesc (uint32 Width, uint32 Height)
{
	// As the shadow maps are described (CRasterShadows::MakeShadowMapDesc): D32 over an R32_TYPELESS resource, so the
	// framebuffers' DSVs and the clear's are D32_FLOAT and GTAO's SRV R32_FLOAT; created in DepthWrite, where each
	// frame's first request starts; the optimized clear value is depth 0 (reversed Z: far), which nvrhi reads from the
	// colour's r (d3d12-texture.cpp:290-310).
	nvrhi::TextureDesc desc;
	desc.setWidth(Width)
		.setHeight(Height)
		.setFormat(nvrhi::Format::D32)
		.setIsTypeless(true)
		.setIsRenderTarget(true)
		.setInitialState(nvrhi::ResourceStates::DepthWrite)
		.setKeepInitialState(false)
		.setClearValue(nvrhi::Color(0.0f))
		.setDebugName("Raster_Depth");
	desc.isShaderResource = true;
	return desc;
}

nvrhi::FramebufferDesc CRasterPreview::MakeDepthFramebufferDesc (nvrhi::ITexture* Depth)
{
	// The depth through a writable DSV of mip 0, D32_FLOAT (d3d12-graphics.cpp:253-266).
	return nvrhi::FramebufferDesc().setDepthAttachment(MakeAttachment(Depth));
}

nvrhi::FramebufferDesc CRasterPreview::MakeShadeFramebufferDesc (
	nvrhi::ITexture* Color,
	nvrhi::ITexture* Motion,
	nvrhi::ITexture* ViewZ,
	nvrhi::ITexture* Depth)
{
	// The targets in SV_Target order, each through an RTV of mip 0 (d3d12-graphics.cpp:236-251), and the depth through a
	// writable DSV, a second one over it beside the prepass framebuffer's (N6: no image, barrier or message would show a
	// read-only one, so Core-Test pins it).
	return nvrhi::FramebufferDesc()
		.addColorAttachment(MakeAttachment(Color))
		.addColorAttachment(MakeAttachment(Motion))
		.addColorAttachment(MakeAttachment(ViewZ))
		.setDepthAttachment(MakeAttachment(Depth));
}

void CRasterPreview::Initialize (
	rhi::CDevice& InDevice,
	rhi::CLiveNvrhiObjects& InLiveObjects,
	rhi::CPipelineLibrary& InPipelines)
{
	Device = &InDevice;
	LiveObjects = &InLiveObjects;
	Pipelines = &InPipelines;
	Shadows.Initialize(InDevice, InLiveObjects, InPipelines);

	// The programs in the order before: the prepass's two, GTAO's two compute programs, then the shading's three.
	const std::array<rhi::SNamedGraphicsPipelineDesc, 5> programs = MakePipelineDescs();
	DepthPipeline = Pipelines->CreateGraphics(programs[0].Name, programs[0].Desc);
	DepthMaskedPipeline = Pipelines->CreateGraphics(programs[1].Name, programs[1].Desc);
	AoPipeline = Pipelines->CreateCompute(
		"RasterPreview_Ao", MakeShaderDesc("Raster/AmbientOcclusion.hlsl", "ComputeAo", "cs_6_6"));
	AoFilterPipeline = Pipelines->CreateCompute(
		"RasterPreview_AoFilter", MakeShaderDesc("Raster/AmbientOcclusion.hlsl", "FilterAo", "cs_6_6"));
	OpaquePipeline = Pipelines->CreateGraphics(programs[2].Name, programs[2].Desc);
	BlendPipeline = Pipelines->CreateGraphics(programs[3].Name, programs[3].Desc);
	SkyPipeline = Pipelines->CreateGraphics(programs[4].Name, programs[4].Desc);
}

void CRasterPreview::Shutdown ()
{
	if (!Device)
	{
		return;
	}
	Shadows.Shutdown();
	// A frame in flight may still draw through the framebuffers, which hold the targets: both retire with this frame's
	// fence, as the targets do (N8).
	Device->DeferRelease(DepthFramebuffer.Get());
	Device->DeferRelease(ShadeFramebuffer.Get());
	DepthFramebuffer = nullptr;
	ShadeFramebuffer = nullptr;
	for (rhi::SGpuTexture* t : { &Color, &Motion, &ViewZ, &Depth, &AoRaw, &Ao })
	{
		Device->Destroy(*t);
	}
	Device = nullptr;
}

void CRasterPreview::Resize (uint32 InWidth, uint32 InHeight)
{
	if (InWidth == Width && InHeight == Height && Color.IsValid())
	{
		return;
	}
	// The old framebuffers with the old targets, through the fence-keyed queue: a frame in flight may still use them.
	Device->DeferRelease(DepthFramebuffer.Get());
	Device->DeferRelease(ShadeFramebuffer.Get());
	DepthFramebuffer = nullptr;
	ShadeFramebuffer = nullptr;
	for (rhi::SGpuTexture* t : { &Color, &Motion, &ViewZ, &Depth, &AoRaw, &Ao })
	{
		if (t->IsValid())
		{
			Device->Destroy(*t);
		}
	}
	Width = (std::max)(InWidth, 1u);
	Height = (std::max)(InHeight, 1u);

	// In the order before, which hands out the same bindless slots.
	Color = Device->CreateTexture(MakeColorTargetDesc(Width, Height, nvrhi::Format::RGBA16_FLOAT, "Raster_Color"));
	Motion = Device->CreateTexture(MakeColorTargetDesc(Width, Height, nvrhi::Format::RG16_FLOAT, "Raster_Motion"));
	ViewZ = Device->CreateTexture(MakeColorTargetDesc(Width, Height, nvrhi::Format::R32_FLOAT, "Raster_ViewZ"));
	Depth = Device->CreateTexture(MakeDepthTargetDesc(Width, Height));   // the prepass's, GTAO's input

	// GTAO's raw and filtered occlusion, written through their UAV slots and read through their SRV slots. Created in
	// ShaderResource, the state each frame's first request starts from (brief 4.7).
	nvrhi::TextureDesc ao;
	ao.setWidth(Width)
		.setHeight(Height)
		.setFormat(nvrhi::Format::R8_UNORM)
		.setIsUAV(true)
		.setInitialState(nvrhi::ResourceStates::ShaderResource)
		.setKeepInitialState(false)
		.setDebugName("Raster_AoRaw");
	ao.isShaderResource = true;
	AoRaw = Device->CreateTexture(ao);
	ao.setDebugName("Raster_Ao");
	Ao = Device->CreateTexture(ao);

	// The two framebuffers after their targets. nvrhi makes and keeps their views in them, each a DSV of its own over
	// Depth (d3d12-graphics.cpp:218-269), and they hold the textures, so they join the guard.
	auto makeFramebuffer = [&] (const nvrhi::FramebufferDesc& Desc, FStringView Name)
	{
		nvrhi::FramebufferHandle framebuffer = Device->GetNvrhi()->createFramebuffer(Desc);
		if (!framebuffer)
		{
			throw std::runtime_error("nvrhi: a raster preview framebuffer could not be created");
		}
		LiveObjects->Add(framebuffer.Get(), "framebuffer", Name);
		return framebuffer;
	};
	DepthFramebuffer = makeFramebuffer(MakeDepthFramebufferDesc(Depth.Texture), "RasterPreview_Depth");
	ShadeFramebuffer = makeFramebuffer(
		MakeShadeFramebufferDesc(Color.Texture, Motion.Texture, ViewZ.Texture, Depth.Texture), "RasterPreview_Shade");
}

void CRasterPreview::Execute (CRenderContext& Context, const CGpuScene& Scene, float MipBias)
{
	FRT_GPU_SCOPE(Context.CommandList, "RasterPreview");

	// Lighting inputs that need no ray tracing: sky maps, the enclosure's energy balance, the
	// emitter stand-ins and their shadow maps.
	gpu::SRasterConstants constants = {};
	constants.SkyPrefiltered = Scene.GetSkyPrefilteredSrv();
	constants.SkyIrradiance = Scene.GetSkyIrradianceSrv();
	constants.SkyPrefilterSlices = CGpuScene::SkyPrefilterSlices;
	constants.AmbientOcclusion = FRT_INVALID_INDEX;
	constants.DebugMode = Settings.DebugMode;
	const SRasterAmbient& ambient = Scene.GetRasterAmbient();
	if (ambient.bEnclosed)
	{
		constants.Flags |= gpu::RasterFlag_Enclosed;
		constants.AmbientRadiance = ambient.Radiance;
		constants.PortalCount = (std::min)(static_cast<uint32>(ambient.Portals.size()), gpu::RasterMaxPortals);
		for (uint32 i = 0; i < constants.PortalCount; ++i)
		{
			constants.Portals[i] = ambient.Portals[i];
		}
	}
	Shadows.Execute(Context, Scene, Settings.bShadows, Settings.bEmitters ? gpu::RasterMaxEmitters : 0u, constants);

	// The whole target, with its integer scissor (R7): Rect(viewport) is {0, 0, Width, Height}.
	const nvrhi::Viewport viewport(static_cast<float>(Width), static_cast<float>(Height));
	const DirectX::XMMATRIX viewProj = DirectX::XMLoadFloat4x4(&Context.Frame->ViewProj);
	// One section: b0's first four DWORDs, which RasterPreview.hlsl reads (the instance, the geometry and the mip bias's
	// bits); the section's buffers with every binding field set (R6): slot 0 at offset 0, whose stride the program's
	// input layout gives (R5), and R32_UINT indices from offset 0; the state set, which pushes the whole graphics b0
	// shadow, and in which nvrhi re-sends only what changed since the previous one, from one draw to the next the buffers
	// when the draw's model differs; then the draw, whose start vertex is the base vertex (d3d12-graphics.cpp:573), a
	// section's vertex offset never being negative.
	auto drawSection = [&] (nvrhi::GraphicsState& State, const SSceneDraw& Draw)
	{
		uint32 drawConstants[4] = { Draw.InstanceIndex, Draw.GeometryIndex, 0u, 0u };
		memcpy(&drawConstants[2], &MipBias, sizeof(float));
		Context.SetGraphicsRootConstants(drawConstants, 4u);
		State.vertexBuffers = { nvrhi::VertexBufferBinding().setBuffer(Draw.VertexBuffer).setSlot(0u).setOffset(0u) };
		State.setIndexBuffer(
			nvrhi::IndexBufferBinding().setBuffer(Draw.IndexBuffer).setFormat(nvrhi::Format::R32_UINT).setOffset(0u));
		Context.SetGraphicsState(State);
		Context.CommandList->drawIndexed(nvrhi::DrawArguments()
			.setVertexCount(Draw.IndexCount)
			.setStartIndexLocation(Draw.IndexOffset)
			.setStartVertexLocation(static_cast<uint32>(Draw.VertexOffset)));
	};

	// ---- depth prepass (opaque and alpha-tested surfaces) ----
	{
		FRT_GPU_SCOPE(Context.CommandList, "RasterPreview_Depth");
		Context.Barriers.Transition(Depth, nvrhi::ResourceStates::DepthWrite);
		Context.FlushBarriers();
		// To the optimized clear value through the DSV nvrhi makes and keeps in the texture (d3d12-texture.cpp:1140-1186):
		// ClearDepthStencilView of depth 0, as before. With automatic barriers off it requests nothing; the depth is in
		// DepthWrite since the flush above.
		Context.CommandList->clearDepthStencilTexture(Depth.Texture, nvrhi::AllSubresources, true, 0.0f, false, 0u);
		// Graphics b2: the version every state set below binds.
		Context.PushGraphicsPassConstants(constants);
		// Value-initialized: the index binding's format and offset have no initializer (nvrhi.h:2786-2787), and
		// setGraphicsState compares them (d3d12-graphics.cpp:319).
		nvrhi::GraphicsState state {};
		state.setFramebuffer(DepthFramebuffer).setViewport(nvrhi::ViewportState().addViewportAndScissorRect(viewport));
		for (uint32 pass = 0; pass < 2u; ++pass)
		{
			nvrhi::IGraphicsPipeline* pipeline =
				Pipelines->GetGraphics(pass == 0u ? DepthPipeline : DepthMaskedPipeline);
			if (!pipeline)
			{
				continue;
			}
			state.setPipeline(pipeline);
			for (const SSceneDraw& draw : Scene.GetDraws())
			{
				if (draw.bAlphaBlend || draw.bAlphaTested != (pass == 1u)
					|| IsBoxOutsideView(viewProj, draw.BoundsMin, draw.BoundsMax))
				{
					continue;
				}
				drawSection(state, draw);
			}
		}
		// DEPTH_READ | NON_PIXEL_SHADER_RESOURCE | PIXEL_SHADER_RESOURCE, as before: GTAO reads it, the shading tests it.
		Context.Barriers.Transition(Depth, nvrhi::ResourceStates::DepthRead | nvrhi::ResourceStates::ShaderResource);
		Context.FlushBarriers();
	}

	// ---- ambient occlusion from the prepass depth ----
	if (Settings.bAmbientOcclusion && Pipelines->IsReady(AoPipeline) && Pipelines->IsReady(AoFilterPipeline))
	{
		FRT_GPU_SCOPE(Context.CommandList, "RasterPreview_Ao");
		constexpr nvrhi::ResourceStates read = nvrhi::ResourceStates::ShaderResource;
		uint32 ao[8] = { Depth.Srv, FRT_INVALID_INDEX, AoRaw.Uav, 0u, Width, Height, 0u, 0u };
		const float radius = (std::max)(Settings.AmbientOcclusionRadius, 0.01f);
		memcpy(&ao[3], &radius, sizeof(float));
		Context.Barriers.Transition(AoRaw, nvrhi::ResourceStates::UnorderedAccess);
		Context.SetRootConstants(ao, 8u);
		Context.Dispatch2D(AoPipeline, Width, Height);
		ao[1] = AoRaw.Srv;
		ao[2] = Ao.Uav;
		Context.Barriers.Transition(AoRaw, read);
		Context.Barriers.Transition(Ao, nvrhi::ResourceStates::UnorderedAccess);
		Context.SetRootConstants(ao, 8u);
		Context.Dispatch2D(AoFilterPipeline, Width, Height);
		Context.Barriers.Transition(Ao, read);
		Context.FlushBarriers();
		constants.Flags |= gpu::RasterFlag_AmbientOcclusion;
		constants.AmbientOcclusion = Ao.Srv;
	}

	// ---- shading against the prepass depth, then sky, then blended surfaces ----
	Context.Barriers.Transition(Color, nvrhi::ResourceStates::RenderTarget);
	Context.Barriers.Transition(Motion, nvrhi::ResourceStates::RenderTarget);
	Context.Barriers.Transition(ViewZ, nvrhi::ResourceStates::RenderTarget);
	Context.FlushBarriers();

	// To the optimized clear value (0,0,0,0) through the RTV nvrhi makes and keeps in each target
	// (d3d12-texture.cpp:1096-1113): ClearRenderTargetView, as before. With automatic barriers off they request nothing;
	// the targets are render targets since the flush above.
	Context.CommandList->clearTextureFloat(Color.Texture, nvrhi::AllSubresources, nvrhi::Color(0.0f));
	Context.CommandList->clearTextureFloat(Motion.Texture, nvrhi::AllSubresources, nvrhi::Color(0.0f));
	Context.CommandList->clearTextureFloat(ViewZ.Texture, nvrhi::AllSubresources, nvrhi::Color(0.0f));
	// Graphics b2 again, now with GTAO's flag and index: the version every state set below binds.
	Context.PushGraphicsPassConstants(constants);

	nvrhi::GraphicsState state {};
	state.setFramebuffer(ShadeFramebuffer).setViewport(nvrhi::ViewportState().addViewportAndScissorRect(viewport));
	for (uint32 pass = 0; pass < 2; ++pass)
	{
		nvrhi::IGraphicsPipeline* pipeline = Pipelines->GetGraphics(pass == 0 ? OpaquePipeline : BlendPipeline);
		if (!pipeline)
		{
			continue;
		}
		state.setPipeline(pipeline);
		for (const SSceneDraw& draw : Scene.GetDraws())
		{
			if (draw.bAlphaBlend != (pass == 1) || IsBoxOutsideView(viewProj, draw.BoundsMin, draw.BoundsMax))
			{
				continue;
			}
			drawSection(state, draw);
		}
		if (pass == 0)
		{
			// Sky only where no geometry wrote depth (reversed Z: cleared to 0 = far). A state of its own, with no vertex or
			// index buffer, as its full-screen triangle comes from SV_VertexID: nvrhi binds empty buffer views in place of
			// the opaque draws' (d3d12-graphics.cpp:366-423). Its state set pushes b0 as every one does, which the sky
			// reads not.
			if (nvrhi::IGraphicsPipeline* skyPipeline = Pipelines->GetGraphics(SkyPipeline))
			{
				nvrhi::GraphicsState sky {};
				sky.setPipeline(skyPipeline)
					.setFramebuffer(ShadeFramebuffer)
					.setViewport(nvrhi::ViewportState().addViewportAndScissorRect(viewport));
				Context.SetGraphicsState(sky);
				Context.CommandList->draw(nvrhi::DrawArguments().setVertexCount(3u));
			}
		}
	}

	// NON_PIXEL_SHADER_RESOURCE | PIXEL_SHADER_RESOURCE, as before: nvrhi's ShaderResource (nvrhi.h:358-360).
	constexpr nvrhi::ResourceStates read = nvrhi::ResourceStates::ShaderResource;
	Context.Barriers.Transition(Color, read);
	Context.Barriers.Transition(Motion, read);
	Context.Barriers.Transition(ViewZ, read);
	Context.FlushBarriers();
}

void CRasterPreview::DrawSettingsUi ()
{
	ImGui::Checkbox("Shadow maps", &Settings.bShadows);
	ImGui::Checkbox("Emitters as sphere lights", &Settings.bEmitters);
	ImGui::Checkbox("Ambient occlusion (GTAO)", &Settings.bAmbientOcclusion);
	ImGui::SliderFloat("AO radius", &Settings.AmbientOcclusionRadius, 0.1f, 4.0f, "%.2f m");
	int debug = static_cast<int>(Settings.DebugMode);
	const char* modes[] = {
		"Off", "Sun", "Emitters", "Sky", "Ambient (energy balance)", "Specular", "Diffuse", "Sun shadow", "Occlusion",
		"Normals"
	};
	if (ImGui::Combo("Debug view", &debug, modes, IM_ARRAYSIZE(modes)))
	{
		Settings.DebugMode = static_cast<uint32>(debug);
	}
}
}
