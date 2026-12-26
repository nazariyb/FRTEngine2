#pragma once

// The graphics pipeline translation of the nvrhi port (brief 2.4, Q8, R2-R7), on its own so that it needs nothing from
// Core: it includes only the standard library and nvrhi, so the nvrhi spike's PSO check (Tools/NvrhiSpike, check 1, and
// the record programs of checks 5 and 6) includes this very file by its relative path and tests the engine's copy on
// the GPU, without linking the engine (brief 7.5 item 5). CPipelineLibrary (Pipelines.h) builds every graphics program
// through it. Moved here from the spike in W8, the body as W0c's check 1 proved it bit for bit against the native PSOs.

#include <cstdint>
#include <vector>

#include <nvrhi/nvrhi.h>


namespace frt::graphics::rhi
{
// A graphics program's fixed-function state as a pass describes it, without its shaders (Pipelines.h's
// SGraphicsPipelineDesc adds them): nvrhi's types, always a triangle list.
struct SGraphicsPipelineState
{
	// The vertex attributes of buffer 0, all with one elementStride (72, sizeof(SVertex), for the raster programs);
	// empty: no vertex buffer (a full-screen triangle). nvrhi takes a buffer's stride from its first attribute
	// (d3d12-shader.cpp:278-283, a later attribute's other stride only Debug-asserted) and looks it up by the vertex
	// buffer binding's slot (d3d12-graphics.cpp:405), so CPipelineLibrary asserts HasOneVertexStride where it creates
	// the input layout.
	std::vector<nvrhi::VertexAttributeDesc> VertexAttributes;
	nvrhi::Format RenderTargetFormats[8] = {};
	std::uint32_t RenderTargetCount = 1u;
	nvrhi::Format DepthFormat = nvrhi::Format::UNKNOWN;
	bool bDepthTest = false;
	bool bDepthWrite = false;
	nvrhi::ComparisonFunc DepthFunc = nvrhi::ComparisonFunc::GreaterOrEqual;   // reversed Z
	nvrhi::RasterCullMode CullMode = nvrhi::RasterCullMode::None;
	bool bAlphaBlend = false;
};


// The one translation into nvrhi's description, with every state field set explicitly (R2-R7), so nvrhi's defaults
// never decide anything. That includes rasterState.scissorEnable = true for every program: nvrhi defaults it to false
// (nvrhi.h:1155) and then replaces the state's scissor rectangles by the viewport clamped to the framebuffer
// (d3d12-graphics.cpp:633-654), which would drop ImGui's clip rectangles. A D3D12 PSO has no scissor bit, and every
// engine viewport is integral, so Rect(viewport) (nvrhi.h:137-143) is the integer scissor the native recording set.
// Out receives the primitive type and the render state; the program's objects are the caller's: the shaders, the
// binding layouts and the input layout, which CPipelineLibrary creates from VertexAttributes for every program, an
// empty one included, so every graphics pipeline shares the root signature with the input-assembler flag
// (d3d12-graphics.cpp:185, map D49). OutFramebuffer receives the formats and a single sample.
inline void TranslateGraphicsPipeline (
	const SGraphicsPipelineState& In,
	nvrhi::GraphicsPipelineDesc& Out,
	nvrhi::FramebufferInfo& OutFramebuffer)
{
	Out.primType = nvrhi::PrimitiveType::TriangleList;
	Out.patchControlPoints = 0u;
	Out.shadingRateState = nvrhi::VariableRateShadingState();
	Out.renderState.singlePassStereo = nvrhi::SinglePassStereoState();

	// nvrhi always sets IndependentBlendEnable TRUE (d3d12-graphics.cpp:663), which over eight identical targets means
	// what FALSE did with one description for all of them, so each of the eight gets the same description (R4).
	nvrhi::BlendState& blend = Out.renderState.blendState;
	blend = nvrhi::BlendState();
	blend.alphaToCoverageEnable = false;
	for (std::uint32_t i = 0; i < nvrhi::c_MaxRenderTargets; ++i)
	{
		nvrhi::BlendState::RenderTarget& target = blend.targets[i];
		target.blendEnable = In.bAlphaBlend;
		target.srcBlend = nvrhi::BlendFactor::SrcAlpha;
		target.destBlend = nvrhi::BlendFactor::InvSrcAlpha;
		target.blendOp = nvrhi::BlendOp::Add;
		target.srcBlendAlpha = nvrhi::BlendFactor::One;
		target.destBlendAlpha = nvrhi::BlendFactor::InvSrcAlpha;
		target.blendOpAlpha = nvrhi::BlendOp::Add;
		target.colorWriteMask = nvrhi::ColorMask::All;
	}

	// nvrhi defaults to culling back faces without depth clip (nvrhi.h:1152-1154); a program culls as described, clips
	// depth, never biases and fills solid, so every field nvrhi translates (d3d12-graphics.cpp:699-738) is set (R2). The
	// scissor test is on for every program (R7): see above. The sample-position arrays matter only with programmable
	// sample positions, which stay off.
	nvrhi::RasterState& raster = Out.renderState.rasterState;
	raster = nvrhi::RasterState();
	raster.fillMode = nvrhi::RasterFillMode::Solid;
	raster.cullMode = In.CullMode;
	raster.frontCounterClockwise = false;
	raster.depthClipEnable = true;
	raster.scissorEnable = true;
	raster.multisampleEnable = false;
	raster.antialiasedLineEnable = false;
	raster.depthBias = 0;
	raster.depthBiasClamp = 0.0f;
	raster.slopeScaledDepthBias = 0.0f;
	raster.forcedSampleCount = 0u;
	raster.programmableSamplePositionsEnable = false;
	raster.conservativeRasterEnable = false;
	raster.quadFillEnable = false;

	// nvrhi defaults to a written LESS test (nvrhi.h:1250-1252); test, write and function come from the description
	// (R3). Stencil stays off. Its masks and operations are nvrhi's defaults (0xFF, KEEP, ALWAYS) where the native PSOs
	// had zeros, which D3D12 ignores while stencil is off (map D51; d3d12-graphics.cpp:681-697).
	nvrhi::DepthStencilState& depth = Out.renderState.depthStencilState;
	depth = nvrhi::DepthStencilState();
	depth.depthTestEnable = In.bDepthTest;
	depth.depthWriteEnable = In.bDepthWrite;
	depth.depthFunc = In.DepthFunc;
	depth.stencilEnable = false;
	depth.stencilReadMask = 0xFFu;
	depth.stencilWriteMask = 0xFFu;
	depth.stencilRefValue = 0u;
	depth.dynamicStencilRef = false;
	depth.frontFaceStencil = nvrhi::DepthStencilState::StencilOpDesc();
	depth.backFaceStencil = nvrhi::DepthStencilState::StencilOpDesc();

	// The PSO's RTV and DSV formats and its sample description come from here (d3d12-graphics.cpp:111-119, 128), and a
	// framebuffer can be used with the pipeline only when its own information equals this.
	OutFramebuffer = nvrhi::FramebufferInfo();
	for (std::uint32_t i = 0; i < In.RenderTargetCount; ++i)
	{
		OutFramebuffer.addColorFormat(In.RenderTargetFormats[i]);
	}
	OutFramebuffer.setDepthFormat(In.DepthFormat);
	OutFramebuffer.setSampleCount(1u);
	OutFramebuffer.setSampleQuality(0u);
}

// Whether the attributes describe one vertex buffer of one stride: none at all, or every one in buffer 0, one element
// (arraySize 1), per vertex, with the first one's stride, which is not 0. nvrhi gives buffer 0 its first attribute's
// stride and a slot no attribute names stride 0 (d3d12-shader.cpp:278-283, d3d12-graphics.cpp:405), and only a Debug
// assert of its own sees another stride on a later attribute. It does not ask for 72: ImGui's layout (W10) is 20 bytes.
inline bool HasOneVertexStride (const std::vector<nvrhi::VertexAttributeDesc>& Attributes)
{
	if (Attributes.empty())
	{
		return true;
	}
	const std::uint32_t stride = Attributes.front().elementStride;
	if (stride == 0u)
	{
		return false;
	}
	for (const nvrhi::VertexAttributeDesc& attribute : Attributes)
	{
		if (attribute.bufferIndex != 0u || attribute.arraySize != 1u || attribute.isInstanced
			|| attribute.elementStride != stride)
		{
			return false;
		}
	}
	return true;
}
}
