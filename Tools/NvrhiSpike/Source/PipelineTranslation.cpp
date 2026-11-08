#include "PipelineTranslation.h"

namespace spike
{
void TranslateGraphicsPipeline (const SGraphicsPipelineDesc& In, nvrhi::GraphicsPipelineDesc& Out,
	nvrhi::FramebufferInfo& OutFramebuffer)
{
	Out.primType = nvrhi::PrimitiveType::TriangleList;
	Out.patchControlPoints = 0u;
	Out.shadingRateState = nvrhi::VariableRateShadingState();
	Out.renderState.singlePassStereo = nvrhi::SinglePassStereoState();

	// Today every target gets the same blend description with IndependentBlendEnable FALSE (Pipelines.cpp:431-444).
	// nvrhi always sets it TRUE (d3d12-graphics.cpp:663), which means the same as long as the eight targets are
	// identical, so each of them gets today's description (R4).
	nvrhi::BlendState& blend = Out.renderState.blendState;
	blend = nvrhi::BlendState();
	blend.alphaToCoverageEnable = false;
	for (uint32 i = 0; i < nvrhi::c_MaxRenderTargets; ++i)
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

	// nvrhi defaults to culling back faces without depth clip (nvrhi.h:1152-1154); today's PSOs cull as described,
	// clip depth, never bias and fill solid (Pipelines.cpp:446-449), so every field is set (R2). The scissor test is on
	// for every program (R7): see the declaration. The sample-position arrays matter only with programmable sample
	// positions, which stay off.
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
	// (R3). Stencil stays off, as today. Its masks and operations are nvrhi's defaults where today's are zero, which
	// D3D12 ignores while stencil is off (map D51).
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

	OutFramebuffer = nvrhi::FramebufferInfo();
	for (uint32 i = 0; i < In.RenderTargetCount; ++i)
	{
		OutFramebuffer.addColorFormat(In.RenderTargetFormats[i]);
	}
	OutFramebuffer.setDepthFormat(In.DepthFormat);
	OutFramebuffer.setSampleCount(1u);
	OutFramebuffer.setSampleQuality(0u);
}
}
