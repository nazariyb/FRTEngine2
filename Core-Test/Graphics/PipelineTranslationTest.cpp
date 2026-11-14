// The graphics pipeline translation, checked without a device (brief 4.9, Q8, R2-R7): TranslateGraphicsPipeline
// (RHI/GraphicsPipelineState.h) sets every state field of nvrhi's description and the framebuffer information for
// synthetic programs, whatever the description held before; HasOneVertexStride, CPipelineLibrary's assertion on a
// program's vertex attributes (R5); the 72-byte vertex the raster programs read. Where the passes and the renderer are
// compiled: the final pass's program description, its translation and its name, and a texture view's output texture;
// the shadow maps' two programs with their translations, the maps' textures and the views' viewports with the scissors
// nvrhi makes of them; the raster preview's five programs with their translations, its targets' textures and its two
// framebuffers over fake textures. W0c's check 1 proved the translation bit for bit on the GPU against the native PSOs,
// and the spike's check 1 runs on this very header; this pins what a program asks of it.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <array>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <vector>

#include <nvrhi/nvrhi.h>

#include "Graphics/Render/GraphicsCoreTypes.h"
#include "Graphics/Render/RHI/GraphicsPipelineState.h"
#include "Graphics/Render/RHI/Pipelines.h"

#if !defined(FRT_HEADLESS)
#include "Graphics/Render/Passes/PostProcess.h"
#include "Graphics/Render/Passes/RasterPreview.h"
#include "Graphics/Render/Passes/RasterShadows.h"
#include "Graphics/Render/Renderer.h"
#endif

using namespace frt;
using namespace frt::graphics;

// The vertex every raster program reads: packed, 72 bytes, the stride of their layouts (R5).
static_assert(sizeof(SVertex) == 72u);


namespace
{
nvrhi::VertexAttributeDesc MakeAttribute (const char* Name, nvrhi::Format Format, uint32 Offset, uint32 Stride)
{
	nvrhi::VertexAttributeDesc attribute;
	attribute.name = Name;
	attribute.format = Format;
	attribute.arraySize = 1u;
	attribute.bufferIndex = 0u;
	attribute.offset = Offset;
	attribute.elementStride = Stride;
	attribute.isInstanced = false;
	return attribute;
}

// SVertex's six attributes as the raster preview's programs read them, at stride 72.
std::vector<nvrhi::VertexAttributeDesc> MakeSixAttributesAt72 ()
{
	return {
		MakeAttribute("POSITION", nvrhi::Format::RGB32_FLOAT, 0u, 72u),
		MakeAttribute("TEXCOORD", nvrhi::Format::RG32_FLOAT, 12u, 72u),
		MakeAttribute("NORMAL", nvrhi::Format::RGB32_FLOAT, 20u, 72u),
		MakeAttribute("TANGENT", nvrhi::Format::RGB32_FLOAT, 32u, 72u),
		MakeAttribute("BITANGENT", nvrhi::Format::RGB32_FLOAT, 44u, 72u),
		MakeAttribute("COLOR", nvrhi::Format::RGBA32_FLOAT, 56u, 72u),
	};
}

// A description that holds none of the translation's values, so a field the translation left alone shows.
void FillWithOtherValues (nvrhi::GraphicsPipelineDesc& Desc, nvrhi::FramebufferInfo& Framebuffer)
{
	Desc.primType = nvrhi::PrimitiveType::PatchList;
	Desc.patchControlPoints = 3u;
	Desc.shadingRateState.setEnabled(true).setShadingRate(nvrhi::VariableShadingRate::e2x2);
	Desc.renderState.singlePassStereo.setEnabled(true).setRenderTargetIndexOffset(1u);
	nvrhi::BlendState& blend = Desc.renderState.blendState;
	blend.alphaToCoverageEnable = true;
	for (uint32 i = 0; i < nvrhi::c_MaxRenderTargets; ++i)
	{
		blend.targets[i].setBlendEnable(true).setSrcBlend(nvrhi::BlendFactor::Zero).setDestBlend(nvrhi::BlendFactor::One)
			.setBlendOp(nvrhi::BlendOp::Max).setSrcBlendAlpha(nvrhi::BlendFactor::Zero).setDestBlendAlpha(nvrhi::BlendFactor::One)
			.setBlendOpAlpha(nvrhi::BlendOp::Min).setColorWriteMask(nvrhi::ColorMask::Red);
	}
	nvrhi::RasterState& raster = Desc.renderState.rasterState;
	raster.fillMode = nvrhi::RasterFillMode::Wireframe;
	raster.cullMode = nvrhi::RasterCullMode::Front;
	raster.frontCounterClockwise = true;
	raster.depthClipEnable = false;
	raster.scissorEnable = false;
	raster.multisampleEnable = true;
	raster.antialiasedLineEnable = true;
	raster.depthBias = 5;
	raster.depthBiasClamp = 1.0f;
	raster.slopeScaledDepthBias = 2.0f;
	raster.forcedSampleCount = 4u;
	raster.programmableSamplePositionsEnable = true;
	raster.conservativeRasterEnable = true;
	raster.quadFillEnable = true;
	nvrhi::DepthStencilState& depth = Desc.renderState.depthStencilState;
	depth.depthTestEnable = true;
	depth.depthWriteEnable = true;
	depth.depthFunc = nvrhi::ComparisonFunc::Never;
	depth.stencilEnable = true;
	depth.stencilReadMask = 0x0Fu;
	depth.stencilWriteMask = 0x0Fu;
	depth.stencilRefValue = 7u;
	depth.dynamicStencilRef = true;
	depth.frontFaceStencil.setFailOp(nvrhi::StencilOp::Zero).setStencilFunc(nvrhi::ComparisonFunc::Never);
	depth.backFaceStencil.setPassOp(nvrhi::StencilOp::Invert).setStencilFunc(nvrhi::ComparisonFunc::Equal);
	Framebuffer.addColorFormat(nvrhi::Format::BGRA8_UNORM).addColorFormat(nvrhi::Format::R8_UNORM).addColorFormat(nvrhi::Format::RG8_UNORM)
		.addColorFormat(nvrhi::Format::R16_FLOAT);
	Framebuffer.setDepthFormat(nvrhi::Format::D24S8).setSampleCount(4u).setSampleQuality(2u);
}

// Every state field of a translation of State: the primitive type, the eight equal blend targets, the raster state with
// the scissor test on, the depth and stencil state, and the framebuffer information of State's formats and one sample.
void ExpectTranslation (const rhi::SGraphicsPipelineState& State, const nvrhi::GraphicsPipelineDesc& Desc,
	const nvrhi::FramebufferInfo& Framebuffer)
{
	EXPECT_EQ(Desc.primType, nvrhi::PrimitiveType::TriangleList);
	EXPECT_EQ(Desc.patchControlPoints, 0u);
	EXPECT_TRUE(Desc.shadingRateState == nvrhi::VariableRateShadingState());
	EXPECT_TRUE(Desc.renderState.singlePassStereo == nvrhi::SinglePassStereoState());

	// nvrhi always sets IndependentBlendEnable (d3d12-graphics.cpp:663): only eight equal targets mean one blend.
	const nvrhi::BlendState& blend = Desc.renderState.blendState;
	EXPECT_FALSE(blend.alphaToCoverageEnable);
	for (uint32 i = 0; i < nvrhi::c_MaxRenderTargets; ++i)
	{
		const nvrhi::BlendState::RenderTarget& target = blend.targets[i];
		EXPECT_EQ(target.blendEnable, State.bAlphaBlend) << "target " << i;
		EXPECT_EQ(target.srcBlend, nvrhi::BlendFactor::SrcAlpha) << "target " << i;
		EXPECT_EQ(target.destBlend, nvrhi::BlendFactor::InvSrcAlpha) << "target " << i;
		EXPECT_EQ(target.blendOp, nvrhi::BlendOp::Add) << "target " << i;
		EXPECT_EQ(target.srcBlendAlpha, nvrhi::BlendFactor::One) << "target " << i;
		EXPECT_EQ(target.destBlendAlpha, nvrhi::BlendFactor::InvSrcAlpha) << "target " << i;
		EXPECT_EQ(target.blendOpAlpha, nvrhi::BlendOp::Add) << "target " << i;
		EXPECT_EQ(target.colorWriteMask, nvrhi::ColorMask::All) << "target " << i;
		EXPECT_TRUE(target == blend.targets[0]) << "target " << i;
	}

	const nvrhi::RasterState& raster = Desc.renderState.rasterState;
	EXPECT_EQ(raster.fillMode, nvrhi::RasterFillMode::Solid);
	EXPECT_EQ(raster.cullMode, State.CullMode);
	EXPECT_FALSE(raster.frontCounterClockwise);
	EXPECT_TRUE(raster.depthClipEnable);
	EXPECT_TRUE(raster.scissorEnable);   // R7: nvrhi would replace the scissors by the viewport without it
	EXPECT_FALSE(raster.multisampleEnable);
	EXPECT_FALSE(raster.antialiasedLineEnable);
	EXPECT_EQ(raster.depthBias, 0);
	EXPECT_EQ(raster.depthBiasClamp, 0.0f);
	EXPECT_EQ(raster.slopeScaledDepthBias, 0.0f);
	EXPECT_EQ(static_cast<uint32>(raster.forcedSampleCount), 0u);
	EXPECT_FALSE(raster.programmableSamplePositionsEnable);
	EXPECT_FALSE(raster.conservativeRasterEnable);
	EXPECT_FALSE(raster.quadFillEnable);

	const nvrhi::DepthStencilState& depth = Desc.renderState.depthStencilState;
	EXPECT_EQ(depth.depthTestEnable, State.bDepthTest);
	EXPECT_EQ(depth.depthWriteEnable, State.bDepthWrite);
	EXPECT_EQ(depth.depthFunc, State.DepthFunc);
	EXPECT_FALSE(depth.stencilEnable);
	EXPECT_EQ(static_cast<uint32>(depth.stencilReadMask), 0xFFu);
	EXPECT_EQ(static_cast<uint32>(depth.stencilWriteMask), 0xFFu);
	EXPECT_EQ(static_cast<uint32>(depth.stencilRefValue), 0u);
	EXPECT_FALSE(depth.dynamicStencilRef);
	for (const nvrhi::DepthStencilState::StencilOpDesc* face : { &depth.frontFaceStencil, &depth.backFaceStencil })
	{
		EXPECT_EQ(face->failOp, nvrhi::StencilOp::Keep);
		EXPECT_EQ(face->depthFailOp, nvrhi::StencilOp::Keep);
		EXPECT_EQ(face->passOp, nvrhi::StencilOp::Keep);
		EXPECT_EQ(face->stencilFunc, nvrhi::ComparisonFunc::Always);
	}

	// The program's objects stay the caller's.
	EXPECT_TRUE(Desc.VS == nullptr && Desc.PS == nullptr && Desc.HS == nullptr && Desc.DS == nullptr && Desc.GS == nullptr);
	EXPECT_TRUE(Desc.inputLayout == nullptr);
	EXPECT_TRUE(Desc.bindingLayouts.empty());

	ASSERT_EQ(static_cast<uint32>(Framebuffer.colorFormats.size()), State.RenderTargetCount);
	for (uint32 i = 0; i < State.RenderTargetCount; ++i)
	{
		EXPECT_EQ(Framebuffer.colorFormats[i], State.RenderTargetFormats[i]) << "target " << i;
	}
	EXPECT_EQ(Framebuffer.depthFormat, State.DepthFormat);
	EXPECT_EQ(Framebuffer.sampleCount, 1u);
	EXPECT_EQ(Framebuffer.sampleQuality, 0u);
}
}


// Blend on and off, every cull mode, 0, 1 and 3 targets, with and without depth: every field set, whatever the
// description held before, each from the program or as the native PSOs had it.
TEST(PipelineTranslation, EveryStateFieldIsSetFromTheProgram)
{
	constexpr nvrhi::Format kTargets[3] = { nvrhi::Format::RGBA16_FLOAT, nvrhi::Format::RG16_FLOAT, nvrhi::Format::R32_FLOAT };
	uint32 shapes = 0u;
	for (const bool bAlphaBlend : { false, true })
	{
		for (const nvrhi::RasterCullMode cull : { nvrhi::RasterCullMode::None, nvrhi::RasterCullMode::Back, nvrhi::RasterCullMode::Front })
		{
			for (const uint32 targets : { 0u, 1u, 3u })
			{
				for (const bool bDepth : { false, true })
				{
					rhi::SGraphicsPipelineState state;
					state.VertexAttributes = MakeSixAttributesAt72();
					state.RenderTargetCount = targets;
					for (uint32 i = 0; i < targets; ++i)
					{
						state.RenderTargetFormats[i] = kTargets[i];
					}
					state.DepthFormat = bDepth ? nvrhi::Format::D32 : nvrhi::Format::UNKNOWN;
					state.bDepthTest = bDepth;
					state.bDepthWrite = bDepth && targets == 0u;   // the depth-only programs write it
					state.CullMode = cull;
					state.bAlphaBlend = bAlphaBlend;

					nvrhi::GraphicsPipelineDesc desc;
					nvrhi::FramebufferInfo framebuffer;
					FillWithOtherValues(desc, framebuffer);
					rhi::TranslateGraphicsPipeline(state, desc, framebuffer);
					SCOPED_TRACE(::testing::Message() << "blend " << bAlphaBlend << ", cull " << static_cast<uint32>(cull)
						<< ", " << targets << " target(s), depth " << bDepth);
					ExpectTranslation(state, desc, framebuffer);
					++shapes;
				}
			}
		}
	}
	EXPECT_EQ(shapes, 36u);
}

// The depth function and the depth test and write come from the program, never from nvrhi's written LESS default
// (nvrhi.h:1250-1252).
TEST(PipelineTranslation, TheDepthStateIsTheProgramsOwn)
{
	rhi::SGraphicsPipelineState state;
	state.RenderTargetCount = 0u;
	state.DepthFormat = nvrhi::Format::D32;
	state.bDepthTest = true;
	state.bDepthWrite = false;
	state.DepthFunc = nvrhi::ComparisonFunc::Less;

	nvrhi::GraphicsPipelineDesc desc;
	nvrhi::FramebufferInfo framebuffer;
	rhi::TranslateGraphicsPipeline(state, desc, framebuffer);

	ExpectTranslation(state, desc, framebuffer);
	EXPECT_TRUE(desc.renderState.depthStencilState.depthTestEnable);
	EXPECT_FALSE(desc.renderState.depthStencilState.depthWriteEnable);
	EXPECT_EQ(desc.renderState.depthStencilState.depthFunc, nvrhi::ComparisonFunc::Less);

	// A program's defaults: reversed Z, no depth, cull None, no blend, one target.
	const rhi::SGraphicsPipelineState defaults;
	EXPECT_TRUE(defaults.VertexAttributes.empty());
	EXPECT_EQ(defaults.RenderTargetCount, 1u);
	for (const nvrhi::Format format : defaults.RenderTargetFormats)
	{
		EXPECT_EQ(format, nvrhi::Format::UNKNOWN);
	}
	EXPECT_EQ(defaults.DepthFormat, nvrhi::Format::UNKNOWN);
	EXPECT_FALSE(defaults.bDepthTest);
	EXPECT_FALSE(defaults.bDepthWrite);
	EXPECT_EQ(defaults.DepthFunc, nvrhi::ComparisonFunc::GreaterOrEqual);
	EXPECT_EQ(defaults.CullMode, nvrhi::RasterCullMode::None);
	EXPECT_FALSE(defaults.bAlphaBlend);
}

// One vertex buffer of one stride, or none: what nvrhi's input layout keeps (each buffer's first attribute's stride,
// d3d12-shader.cpp:278-283) and its vertex buffer binding looks up by slot (d3d12-graphics.cpp:405).
TEST(PipelineTranslation, HasOneVertexStrideTakesOnlyOneBufferOfOneStride)
{
	EXPECT_TRUE(rhi::HasOneVertexStride({}));
	EXPECT_TRUE(rhi::HasOneVertexStride(MakeSixAttributesAt72()));
	// ImGui's vertex (W10): a position and a uv of two floats and a packed colour, 20 bytes.
	EXPECT_TRUE(rhi::HasOneVertexStride({ MakeAttribute("POSITION", nvrhi::Format::RG32_FLOAT, 0u, 20u),
		MakeAttribute("TEXCOORD", nvrhi::Format::RG32_FLOAT, 8u, 20u) }));

	std::vector<nvrhi::VertexAttributeDesc> mixed = MakeSixAttributesAt72();
	mixed[0].elementStride = 64u;
	EXPECT_FALSE(rhi::HasOneVertexStride(mixed));
	mixed = MakeSixAttributesAt72();
	mixed[5].elementStride = 64u;
	EXPECT_FALSE(rhi::HasOneVertexStride(mixed));

	std::vector<nvrhi::VertexAttributeDesc> secondBuffer = MakeSixAttributesAt72();
	secondBuffer[1].bufferIndex = 1u;
	EXPECT_FALSE(rhi::HasOneVertexStride(secondBuffer));

	std::vector<nvrhi::VertexAttributeDesc> array = MakeSixAttributesAt72();
	array[2].arraySize = 2u;
	EXPECT_FALSE(rhi::HasOneVertexStride(array));

	std::vector<nvrhi::VertexAttributeDesc> instanced = MakeSixAttributesAt72();
	instanced[3].isInstanced = true;
	EXPECT_FALSE(rhi::HasOneVertexStride(instanced));

	// A stride of 0 would bind the buffer with stride 0.
	EXPECT_FALSE(rhi::HasOneVertexStride({ MakeAttribute("POSITION", nvrhi::Format::RGB32_FLOAT, 0u, 0u) }));
}

// The attributes' offsets are SVertex's members', read from a vertex (GraphicsCoreTypes.h: packed).
TEST(PipelineTranslation, SVertexHasTheRasterProgramsLayout)
{
	const SVertex vertex = {};
	const auto offset = [&vertex] (const void* Member)
	{
		return static_cast<uint32>(static_cast<const uint8*>(Member) - reinterpret_cast<const uint8*>(&vertex));
	};
	EXPECT_EQ(offset(&vertex.Position), 0u);
	EXPECT_EQ(offset(&vertex.Uv), 12u);
	EXPECT_EQ(offset(&vertex.Normal), 20u);
	EXPECT_EQ(offset(&vertex.Tangent), 32u);
	EXPECT_EQ(offset(&vertex.Bitangent), 44u);
	EXPECT_EQ(offset(&vertex.Color), 56u);
	EXPECT_EQ(sizeof(vertex), 72u);
}


#if !defined(FRT_HEADLESS)

namespace
{
// Whether Path ends in the shader root's relative path Relative (MakeShaderDesc puts the absolute shader root first).
bool EndsWith (const std::filesystem::path& Path, const std::filesystem::path& Relative)
{
	auto path = Path.end();
	for (auto relative = Relative.end(); relative != Relative.begin();)
	{
		--relative;
		if (path == Path.begin())
		{
			return false;
		}
		--path;
		if (*path != *relative)
		{
			return false;
		}
	}
	return true;
}

// A texture that only its description tells apart, all a framebuffer description and nvrhi's FramebufferInfo read of
// it (misc.cpp:143-164), as RayTracingPipelineTest's fakes stand in for nvrhi's objects.
class CFakeTexture final : public nvrhi::RefCounter<nvrhi::ITexture>
{
public:
	explicit CFakeTexture (const nvrhi::TextureDesc& InDesc)
		: Desc(InDesc)
	{}

	const nvrhi::TextureDesc& getDesc () const override { return Desc; }
	nvrhi::Object getNativeView (nvrhi::ObjectType, nvrhi::Format, nvrhi::TextureSubresourceSet, nvrhi::TextureDimension,
		bool, std::optional<nvrhi::ComponentMapping>) override
	{
		return nullptr;
	}

private:
	nvrhi::TextureDesc Desc;
};
}

// The final pass: FinalPass.hlsl's VSMain and PSMain, a full-screen triangle without vertices, one target of the output
// format, no depth, nothing culled, no blend; and its translation, an empty input layout's program of one RGBA8 target.
TEST(PipelineTranslation, TheFinalPassProgramDrawsOneTargetWithoutDepthOrVertices)
{
	const rhi::SGraphicsPipelineDesc desc = CPostProcess::MakeFinalPipelineDesc(nvrhi::Format::RGBA8_UNORM);

	EXPECT_TRUE(EndsWith(desc.VertexShader.SourcePath, FStringView("PostProcess/FinalPass.hlsl").ToPath()));
	EXPECT_EQ(desc.VertexShader.EntryPoint, "VSMain");
	EXPECT_EQ(desc.VertexShader.Profile, "vs_6_6");
	EXPECT_TRUE(desc.VertexShader.Defines.empty());
	EXPECT_TRUE(desc.VertexShader.ExtraArguments.empty());
	EXPECT_TRUE(EndsWith(desc.PixelShader.SourcePath, FStringView("PostProcess/FinalPass.hlsl").ToPath()));
	EXPECT_EQ(desc.PixelShader.EntryPoint, "PSMain");
	EXPECT_EQ(desc.PixelShader.Profile, "ps_6_6");
	EXPECT_TRUE(desc.PixelShader.Defines.empty());
	EXPECT_TRUE(desc.PixelShader.ExtraArguments.empty());

	EXPECT_TRUE(desc.VertexAttributes.empty());
	EXPECT_TRUE(rhi::HasOneVertexStride(desc.VertexAttributes));
	EXPECT_EQ(desc.RenderTargetCount, 1u);
	EXPECT_EQ(desc.RenderTargetFormats[0], nvrhi::Format::RGBA8_UNORM);
	for (uint32 i = 1; i < 8u; ++i)
	{
		EXPECT_EQ(desc.RenderTargetFormats[i], nvrhi::Format::UNKNOWN) << "target " << i;
	}
	EXPECT_EQ(desc.DepthFormat, nvrhi::Format::UNKNOWN);
	EXPECT_FALSE(desc.bDepthTest);
	EXPECT_FALSE(desc.bDepthWrite);
	EXPECT_EQ(desc.DepthFunc, nvrhi::ComparisonFunc::GreaterOrEqual);
	EXPECT_EQ(desc.CullMode, nvrhi::RasterCullMode::None);
	EXPECT_FALSE(desc.bAlphaBlend);

	nvrhi::GraphicsPipelineDesc pipeline;
	nvrhi::FramebufferInfo framebuffer;
	rhi::TranslateGraphicsPipeline(desc, pipeline, framebuffer);
	ExpectTranslation(desc, pipeline, framebuffer);
	ASSERT_EQ(framebuffer.colorFormats.size(), 1u);
	EXPECT_EQ(framebuffer.colorFormats[0], nvrhi::Format::RGBA8_UNORM);
	EXPECT_EQ(framebuffer.depthFormat, nvrhi::Format::UNKNOWN);
	// No depth test without a depth format: nvrhi's validation refuses that pipeline (validation-device.cpp:1211-1221).
	EXPECT_FALSE(pipeline.renderState.depthStencilState.depthTestEnable);
	EXPECT_EQ(pipeline.renderState.rasterState.cullMode, nvrhi::RasterCullMode::None);
}

// Named after its format through nvrhi's name of it (N11): the shader cache keys on the compile description.
TEST(PipelineTranslation, TheFinalPassProgramIsNamedAfterItsFormat)
{
	EXPECT_EQ(CPostProcess::MakeFinalPipelineName(nvrhi::Format::RGBA8_UNORM), "PostProcess_Final_RGBA8_UNORM");
	EXPECT_EQ(CPostProcess::MakeFinalPipelineName(nvrhi::Format::SRGBA8_UNORM), "PostProcess_Final_SRGBA8_UNORM");
	EXPECT_EQ(CPostProcess::MakeFinalPipelineName(nvrhi::Format::RGBA16_FLOAT), "PostProcess_Final_RGBA16_FLOAT");
}

// A texture view's output texture, field by field as the STextureDesc it replaced converted: typed RGBA8, a render
// target for the final pass's framebuffer and a shader resource for the UI, created in PixelShaderResource (0x20, D3D12's
// PIXEL_SHADER_RESOURCE, never ShaderResource), where RecordPost returns it; no clear value, so no clear differs from
// an optimized one.
TEST(PipelineTranslation, AViewsOutputTextureIsAnRgba8RenderTargetTheUiSamples)
{
	const nvrhi::TextureDesc desc = CRenderer::MakeViewOutputDesc(1280u, 720u);

	EXPECT_EQ(desc.width, 1280u);
	EXPECT_EQ(desc.height, 720u);
	EXPECT_EQ(desc.depth, 1u);
	EXPECT_EQ(desc.arraySize, 1u);
	EXPECT_EQ(desc.mipLevels, 1u);
	EXPECT_EQ(desc.sampleCount, 1u);
	EXPECT_EQ(desc.sampleQuality, 0u);
	EXPECT_EQ(desc.format, nvrhi::Format::RGBA8_UNORM);
	EXPECT_EQ(desc.dimension, nvrhi::TextureDimension::Texture2D);
	EXPECT_EQ(desc.debugName, "ViewOutput");
	EXPECT_TRUE(desc.isShaderResource);
	EXPECT_TRUE(desc.isRenderTarget);
	EXPECT_FALSE(desc.isUAV);
	EXPECT_FALSE(desc.isTypeless);
	EXPECT_FALSE(desc.isShadingRateSurface);
	EXPECT_EQ(desc.sharedResourceFlags, nvrhi::SharedResourceFlags::None);
	EXPECT_FALSE(desc.isVirtual);
	EXPECT_FALSE(desc.isTiled);
	EXPECT_FALSE(desc.useClearValue);
	EXPECT_EQ(desc.initialState, nvrhi::ResourceStates::PixelShaderResource);
	EXPECT_EQ(static_cast<uint32>(desc.initialState), 0x20u);
	EXPECT_FALSE(desc.keepInitialState);

	const nvrhi::TextureDesc onePixel = CRenderer::MakeViewOutputDesc(1u, 1u);
	EXPECT_EQ(onePixel.width, 1u);
	EXPECT_EQ(onePixel.height, 1u);
}

// The shadow maps' two programs, in the order CRasterShadows::Initialize creates them and by the names it gives them:
// Shadow.hlsl's VsShadow with PsShadowOpaque or PsShadowMasked; SVertex's position and uv from buffer 0 at its stride
// 72 (R5); no colour target; D32, tested and written in reversed Z; nothing culled, as thin and open meshes shadow from
// both sides; no blend. Their translations: a depth-only framebuffer of D32, whatever the description held before.
TEST(PipelineTranslation, TheShadowProgramsDrawDepthOnlyFromPositionsAndUvs)
{
	const std::array<rhi::SNamedGraphicsPipelineDesc, 2> programs = CRasterShadows::MakePipelineDescs();
	EXPECT_STREQ(programs[0].Name.CStr(), "RasterShadow_Opaque");
	EXPECT_STREQ(programs[1].Name.CStr(), "RasterShadow_Masked");
	const char* const pixelEntryPoints[2] = { "PsShadowOpaque", "PsShadowMasked" };
	for (uint32 i = 0; i < 2u; ++i)
	{
		SCOPED_TRACE(programs[i].Name.CStr());
		const rhi::SGraphicsPipelineDesc& desc = programs[i].Desc;
		EXPECT_TRUE(EndsWith(desc.VertexShader.SourcePath, FStringView("Raster/Shadow.hlsl").ToPath()));
		EXPECT_EQ(desc.VertexShader.EntryPoint, "VsShadow");
		EXPECT_EQ(desc.VertexShader.Profile, "vs_6_6");
		EXPECT_TRUE(desc.VertexShader.Defines.empty());
		EXPECT_TRUE(desc.VertexShader.ExtraArguments.empty());
		EXPECT_TRUE(EndsWith(desc.PixelShader.SourcePath, FStringView("Raster/Shadow.hlsl").ToPath()));
		EXPECT_EQ(desc.PixelShader.EntryPoint, pixelEntryPoints[i]);
		EXPECT_EQ(desc.PixelShader.Profile, "ps_6_6");
		EXPECT_TRUE(desc.PixelShader.Defines.empty());
		EXPECT_TRUE(desc.PixelShader.ExtraArguments.empty());

		ASSERT_EQ(desc.VertexAttributes.size(), 2u);
		const nvrhi::VertexAttributeDesc& position = desc.VertexAttributes[0];
		EXPECT_EQ(position.name, "POSITION");
		EXPECT_EQ(position.format, nvrhi::Format::RGB32_FLOAT);
		EXPECT_EQ(position.arraySize, 1u);
		EXPECT_EQ(position.bufferIndex, 0u);
		EXPECT_EQ(position.offset, 0u);
		EXPECT_EQ(position.elementStride, 72u);
		EXPECT_FALSE(position.isInstanced);
		const nvrhi::VertexAttributeDesc& uv = desc.VertexAttributes[1];
		EXPECT_EQ(uv.name, "TEXCOORD");
		EXPECT_EQ(uv.format, nvrhi::Format::RG32_FLOAT);
		EXPECT_EQ(uv.arraySize, 1u);
		EXPECT_EQ(uv.bufferIndex, 0u);
		EXPECT_EQ(uv.offset, 12u);
		EXPECT_EQ(uv.elementStride, 72u);
		EXPECT_FALSE(uv.isInstanced);
		EXPECT_TRUE(rhi::HasOneVertexStride(desc.VertexAttributes));

		EXPECT_EQ(desc.RenderTargetCount, 0u);
		for (const nvrhi::Format format : desc.RenderTargetFormats)
		{
			EXPECT_EQ(format, nvrhi::Format::UNKNOWN);
		}
		EXPECT_EQ(desc.DepthFormat, nvrhi::Format::D32);
		EXPECT_TRUE(desc.bDepthTest);
		EXPECT_TRUE(desc.bDepthWrite);
		EXPECT_EQ(desc.DepthFunc, nvrhi::ComparisonFunc::GreaterOrEqual);
		EXPECT_EQ(desc.CullMode, nvrhi::RasterCullMode::None);
		EXPECT_FALSE(desc.bAlphaBlend);

		nvrhi::GraphicsPipelineDesc pipeline;
		nvrhi::FramebufferInfo framebuffer;
		FillWithOtherValues(pipeline, framebuffer);
		rhi::TranslateGraphicsPipeline(desc, pipeline, framebuffer);
		ExpectTranslation(desc, pipeline, framebuffer);
		EXPECT_TRUE(framebuffer.colorFormats.empty());
		EXPECT_EQ(framebuffer.depthFormat, nvrhi::Format::D32);
		EXPECT_TRUE(pipeline.renderState.depthStencilState.depthTestEnable);
		EXPECT_TRUE(pipeline.renderState.depthStencilState.depthWriteEnable);
		EXPECT_EQ(pipeline.renderState.depthStencilState.depthFunc, nvrhi::ComparisonFunc::GreaterOrEqual);
		EXPECT_EQ(pipeline.renderState.rasterState.cullMode, nvrhi::RasterCullMode::None);
		EXPECT_FALSE(pipeline.renderState.blendState.targets[0].blendEnable);
	}
}

// Both maps, field by field as the STextureDescs they replaced converted (port::ToNvrhiTextureDesc): the sun map of
// 2048 x 2048 and the cube atlas of six 512-texel tiles by RasterMaxCubeShadows rows, D32 over a typeless resource, a
// depth target for the framebuffers and the clears and a shader resource whose SRV CDevice reads as R32_FLOAT; created
// in DepthWrite, where each frame's first request starts; the optimized clear depth 0 (reversed Z), which every clear
// uses, so none differs from it.
TEST(PipelineTranslation, TheShadowMapsAreTypelessD32DepthTargetsTheShadingSamples)
{
	EXPECT_EQ(CRasterShadows::SunShadowSize, 2048u);
	EXPECT_EQ(6u * CRasterShadows::CubeTileSize, 3072u);
	EXPECT_EQ(gpu::RasterMaxCubeShadows * CRasterShadows::CubeTileSize, 2048u);
	const nvrhi::TextureDesc maps[2] = {
		CRasterShadows::MakeShadowMapDesc(CRasterShadows::SunShadowSize, CRasterShadows::SunShadowSize, "Raster_SunShadow"),
		CRasterShadows::MakeShadowMapDesc(6u * CRasterShadows::CubeTileSize,
			gpu::RasterMaxCubeShadows * CRasterShadows::CubeTileSize, "Raster_CubeShadows") };
	const uint32 widths[2] = { 2048u, 3072u };
	const char* const names[2] = { "Raster_SunShadow", "Raster_CubeShadows" };
	for (uint32 i = 0; i < 2u; ++i)
	{
		SCOPED_TRACE(names[i]);
		const nvrhi::TextureDesc& desc = maps[i];
		EXPECT_EQ(desc.width, widths[i]);
		EXPECT_EQ(desc.height, 2048u);
		EXPECT_EQ(desc.depth, 1u);
		EXPECT_EQ(desc.arraySize, 1u);
		EXPECT_EQ(desc.mipLevels, 1u);
		EXPECT_EQ(desc.sampleCount, 1u);
		EXPECT_EQ(desc.sampleQuality, 0u);
		EXPECT_EQ(desc.format, nvrhi::Format::D32);
		EXPECT_EQ(desc.dimension, nvrhi::TextureDimension::Texture2D);
		EXPECT_EQ(desc.debugName, names[i]);
		EXPECT_TRUE(desc.isShaderResource);
		EXPECT_TRUE(desc.isRenderTarget);
		EXPECT_FALSE(desc.isUAV);
		EXPECT_TRUE(desc.isTypeless);
		EXPECT_FALSE(desc.isShadingRateSurface);
		EXPECT_EQ(desc.sharedResourceFlags, nvrhi::SharedResourceFlags::None);
		EXPECT_FALSE(desc.isVirtual);
		EXPECT_FALSE(desc.isTiled);
		EXPECT_TRUE(desc.useClearValue);
		EXPECT_TRUE(desc.clearValue == nvrhi::Color(0.0f));   // nvrhi reads the depth from r (d3d12-texture.cpp:290-310)
		EXPECT_EQ(desc.initialState, nvrhi::ResourceStates::DepthWrite);
		EXPECT_EQ(static_cast<uint32>(desc.initialState), 0x200u);
		EXPECT_FALSE(desc.keepInitialState);
		EXPECT_EQ(rhi::CDevice::GetSrvFormat(desc, {}), nvrhi::Format::R32_FLOAT);
	}
}

// The sun map's viewport and every atlas tile's (column Face, row Cube) in nvrhi's min/max form: each the viewport the
// native recording set, and the scissor nvrhi makes of it, Rect(viewport) (nvrhi.h:137-143), the native recording's
// integer scissor {TopLeftX, TopLeftY, TopLeftX + Width, TopLeftY + Height}, which setGraphicsState records as it is
// with the scissor test on (R7).
TEST(PipelineTranslation, TheShadowViewportsAreTheMapAndTheAtlasTilesWithTheirIntegerScissors)
{
	const auto expectNativeViewport = [] (const nvrhi::Viewport& Viewport, float TopLeftX, float TopLeftY, float Width,
		float Height)
	{
		EXPECT_EQ(Viewport.minX, TopLeftX);
		EXPECT_EQ(Viewport.minY, TopLeftY);
		EXPECT_EQ(Viewport.maxX, TopLeftX + Width);
		EXPECT_EQ(Viewport.maxY, TopLeftY + Height);
		EXPECT_EQ(Viewport.width(), Width);
		EXPECT_EQ(Viewport.height(), Height);
		EXPECT_EQ(Viewport.minZ, 0.0f);
		EXPECT_EQ(Viewport.maxZ, 1.0f);
		const nvrhi::Rect scissor(Viewport);
		EXPECT_EQ(scissor.minX, static_cast<int>(TopLeftX));
		EXPECT_EQ(scissor.minY, static_cast<int>(TopLeftY));
		EXPECT_EQ(scissor.maxX, static_cast<int>(TopLeftX + Width));
		EXPECT_EQ(scissor.maxY, static_cast<int>(TopLeftY + Height));
	};

	{
		SCOPED_TRACE("sun");
		expectNativeViewport(CRasterShadows::MakeSunViewport(), 0.0f, 0.0f, 2048.0f, 2048.0f);
	}
	uint32 tiles = 0u;
	for (uint32 cube = 0; cube < gpu::RasterMaxCubeShadows; ++cube)
	{
		for (uint32 face = 0; face < 6u; ++face)
		{
			SCOPED_TRACE(::testing::Message() << "cube " << cube << ", face " << face);
			const nvrhi::Viewport viewport = CRasterShadows::MakeFaceViewport(cube, face);
			expectNativeViewport(viewport, static_cast<float>(face * 512u), static_cast<float>(cube * 512u), 512.0f, 512.0f);
			// Inside the atlas, 3072 x 2048.
			EXPECT_LE(viewport.maxX, 3072.0f);
			EXPECT_LE(viewport.maxY, 2048.0f);
			++tiles;
		}
	}
	EXPECT_EQ(tiles, 24u);
}

// The raster preview's five programs, in the order CRasterPreview::Initialize creates them and by the names it gives
// them: RasterPreview.hlsl's VsMain with PsDepth or PsDepthMasked, the prepass, depth only, tested and written; VsMain
// with PsMain, the shading, Opaque and Blend (blended), into three targets {RGBA16_FLOAT, RG16_FLOAT, R32_FLOAT} over
// D32, tested without writing; VsSky with PsSky, the sky, without vertices, into the same targets. SVertex's six
// attributes from buffer 0 at its stride 72 (R5) on all but the sky; reversed Z; nothing culled. Their translations,
// whatever the description held before: the sky's an empty input layout's program of three targets.
TEST(PipelineTranslation, TheRasterPreviewProgramsDrawTheDepthThenShadeThreeTargets)
{
	struct SExpected
	{
		const char* Name;
		const char* VertexEntryPoint;
		const char* PixelEntryPoint;
		bool bVertices;
		uint32 Targets;
		bool bDepthWrite;
		bool bAlphaBlend;
	};
	constexpr SExpected kExpected[5] = {
		{ "RasterPreview_Depth", "VsMain", "PsDepth", true, 0u, true, false },
		{ "RasterPreview_DepthMasked", "VsMain", "PsDepthMasked", true, 0u, true, false },
		{ "RasterPreview_Opaque", "VsMain", "PsMain", true, 3u, false, false },
		{ "RasterPreview_Blend", "VsMain", "PsMain", true, 3u, false, true },
		{ "RasterPreview_Sky", "VsSky", "PsSky", false, 3u, false, false },
	};
	constexpr nvrhi::Format kTargets[3] = { nvrhi::Format::RGBA16_FLOAT, nvrhi::Format::RG16_FLOAT, nvrhi::Format::R32_FLOAT };
	const std::vector<nvrhi::VertexAttributeDesc> vertex = MakeSixAttributesAt72();

	const std::array<rhi::SNamedGraphicsPipelineDesc, 5> programs = CRasterPreview::MakePipelineDescs();
	for (uint32 i = 0; i < 5u; ++i)
	{
		const SExpected& expected = kExpected[i];
		SCOPED_TRACE(expected.Name);
		EXPECT_STREQ(programs[i].Name.CStr(), expected.Name);
		const rhi::SGraphicsPipelineDesc& desc = programs[i].Desc;
		EXPECT_TRUE(EndsWith(desc.VertexShader.SourcePath, FStringView("Raster/RasterPreview.hlsl").ToPath()));
		EXPECT_EQ(desc.VertexShader.EntryPoint, expected.VertexEntryPoint);
		EXPECT_EQ(desc.VertexShader.Profile, "vs_6_6");
		EXPECT_TRUE(desc.VertexShader.Defines.empty());
		EXPECT_TRUE(desc.VertexShader.ExtraArguments.empty());
		EXPECT_TRUE(EndsWith(desc.PixelShader.SourcePath, FStringView("Raster/RasterPreview.hlsl").ToPath()));
		EXPECT_EQ(desc.PixelShader.EntryPoint, expected.PixelEntryPoint);
		EXPECT_EQ(desc.PixelShader.Profile, "ps_6_6");
		EXPECT_TRUE(desc.PixelShader.Defines.empty());
		EXPECT_TRUE(desc.PixelShader.ExtraArguments.empty());

		// Position, uv, normal, tangent, bitangent and colour at 0, 12, 20, 32, 44 and 56, each one element of buffer 0
		// per vertex at stride 72, or none for the sky's full-screen triangle.
		if (expected.bVertices)
		{
			ASSERT_EQ(desc.VertexAttributes.size(), vertex.size());
			for (size_t a = 0; a < vertex.size(); ++a)
			{
				SCOPED_TRACE(vertex[a].name.c_str());
				const nvrhi::VertexAttributeDesc& attribute = desc.VertexAttributes[a];
				EXPECT_EQ(attribute.name, vertex[a].name);
				EXPECT_EQ(attribute.format, vertex[a].format);
				EXPECT_EQ(attribute.arraySize, 1u);
				EXPECT_EQ(attribute.bufferIndex, 0u);
				EXPECT_EQ(attribute.offset, vertex[a].offset);
				EXPECT_EQ(attribute.elementStride, 72u);
				EXPECT_FALSE(attribute.isInstanced);
			}
		}
		else
		{
			EXPECT_TRUE(desc.VertexAttributes.empty());
		}
		EXPECT_TRUE(rhi::HasOneVertexStride(desc.VertexAttributes));

		ASSERT_EQ(desc.RenderTargetCount, expected.Targets);
		for (uint32 t = 0; t < 8u; ++t)
		{
			EXPECT_EQ(desc.RenderTargetFormats[t], t < expected.Targets ? kTargets[t] : nvrhi::Format::UNKNOWN) << "target " << t;
		}
		EXPECT_EQ(desc.DepthFormat, nvrhi::Format::D32);
		EXPECT_TRUE(desc.bDepthTest);
		EXPECT_EQ(desc.bDepthWrite, expected.bDepthWrite);
		EXPECT_EQ(desc.DepthFunc, nvrhi::ComparisonFunc::GreaterOrEqual);
		EXPECT_EQ(desc.CullMode, nvrhi::RasterCullMode::None);
		EXPECT_EQ(desc.bAlphaBlend, expected.bAlphaBlend);

		nvrhi::GraphicsPipelineDesc pipeline;
		nvrhi::FramebufferInfo framebuffer;
		FillWithOtherValues(pipeline, framebuffer);
		rhi::TranslateGraphicsPipeline(desc, pipeline, framebuffer);
		ExpectTranslation(desc, pipeline, framebuffer);
		ASSERT_EQ(static_cast<uint32>(framebuffer.colorFormats.size()), expected.Targets);
		EXPECT_EQ(framebuffer.depthFormat, nvrhi::Format::D32);
		EXPECT_TRUE(pipeline.renderState.depthStencilState.depthTestEnable);
		EXPECT_EQ(pipeline.renderState.depthStencilState.depthWriteEnable, expected.bDepthWrite);
		EXPECT_EQ(pipeline.renderState.depthStencilState.depthFunc, nvrhi::ComparisonFunc::GreaterOrEqual);
		EXPECT_EQ(pipeline.renderState.rasterState.cullMode, nvrhi::RasterCullMode::None);
		EXPECT_EQ(pipeline.renderState.blendState.targets[0].blendEnable, expected.bAlphaBlend);
	}
}

// The shading targets and the prepass depth, field by field as the STextureDescs they replaced converted
// (port::ToNvrhiTextureDesc): Raster_Color RGBA16_FLOAT, Raster_Motion RG16_FLOAT and Raster_ViewZ R32_FLOAT, render
// targets and shader resources created in RenderTarget with the optimized clear value (0,0,0,0); Raster_Depth as the
// shadow maps are described, D32 over a typeless resource, a depth target and a shader resource read as R32_FLOAT,
// created in DepthWrite with the optimized clear depth 0. Every clear uses those values, so none differs from them.
TEST(PipelineTranslation, TheRasterPreviewTargetsAreRenderTargetsOfTheirFormatsAndATypelessD32Depth)
{
	const auto expectCommon = [] (const nvrhi::TextureDesc& Desc)
	{
		EXPECT_EQ(Desc.width, 1600u);
		EXPECT_EQ(Desc.height, 900u);
		EXPECT_EQ(Desc.depth, 1u);
		EXPECT_EQ(Desc.arraySize, 1u);
		EXPECT_EQ(Desc.mipLevels, 1u);
		EXPECT_EQ(Desc.sampleCount, 1u);
		EXPECT_EQ(Desc.sampleQuality, 0u);
		EXPECT_EQ(Desc.dimension, nvrhi::TextureDimension::Texture2D);
		EXPECT_TRUE(Desc.isShaderResource);
		EXPECT_TRUE(Desc.isRenderTarget);
		EXPECT_FALSE(Desc.isUAV);
		EXPECT_FALSE(Desc.isShadingRateSurface);
		EXPECT_EQ(Desc.sharedResourceFlags, nvrhi::SharedResourceFlags::None);
		EXPECT_FALSE(Desc.isVirtual);
		EXPECT_FALSE(Desc.isTiled);
		EXPECT_TRUE(Desc.useClearValue);
		EXPECT_TRUE(Desc.clearValue == nvrhi::Color(0.0f));
		EXPECT_FALSE(Desc.keepInitialState);
	};

	const nvrhi::TextureDesc colors[3] = {
		CRasterPreview::MakeColorTargetDesc(1600u, 900u, nvrhi::Format::RGBA16_FLOAT, "Raster_Color"),
		CRasterPreview::MakeColorTargetDesc(1600u, 900u, nvrhi::Format::RG16_FLOAT, "Raster_Motion"),
		CRasterPreview::MakeColorTargetDesc(1600u, 900u, nvrhi::Format::R32_FLOAT, "Raster_ViewZ") };
	constexpr nvrhi::Format kFormats[3] = { nvrhi::Format::RGBA16_FLOAT, nvrhi::Format::RG16_FLOAT, nvrhi::Format::R32_FLOAT };
	const char* const names[3] = { "Raster_Color", "Raster_Motion", "Raster_ViewZ" };
	for (uint32 i = 0; i < 3u; ++i)
	{
		SCOPED_TRACE(names[i]);
		const nvrhi::TextureDesc& desc = colors[i];
		expectCommon(desc);
		EXPECT_EQ(desc.format, kFormats[i]);
		EXPECT_FALSE(desc.isTypeless);
		EXPECT_EQ(desc.debugName, names[i]);
		EXPECT_EQ(desc.initialState, nvrhi::ResourceStates::RenderTarget);
		EXPECT_EQ(static_cast<uint32>(desc.initialState), 0x100u);
		EXPECT_EQ(rhi::CDevice::GetSrvFormat(desc, {}), kFormats[i]);
	}

	SCOPED_TRACE("Raster_Depth");
	const nvrhi::TextureDesc depth = CRasterPreview::MakeDepthTargetDesc(1600u, 900u);
	expectCommon(depth);
	EXPECT_EQ(depth.format, nvrhi::Format::D32);
	EXPECT_TRUE(depth.isTypeless);
	EXPECT_EQ(depth.debugName, "Raster_Depth");
	EXPECT_EQ(depth.initialState, nvrhi::ResourceStates::DepthWrite);
	EXPECT_EQ(static_cast<uint32>(depth.initialState), 0x200u);
	EXPECT_EQ(rhi::CDevice::GetSrvFormat(depth, {}), nvrhi::Format::R32_FLOAT);
	// Described as the shadow maps are.
	const nvrhi::TextureDesc map = CRasterShadows::MakeShadowMapDesc(1600u, 900u, "Raster_Depth");
	EXPECT_EQ(depth.format, map.format);
	EXPECT_EQ(depth.isTypeless, map.isTypeless);
	EXPECT_EQ(depth.initialState, map.initialState);
	EXPECT_TRUE(depth.clearValue == map.clearValue);
	EXPECT_EQ(depth.debugName, map.debugName);
}

// Both framebuffers over fake textures of the targets' descriptions: the prepass's, the depth alone; the shading's,
// Color, Motion and ViewZ in that order (SV_Target0-2), then the depth. Every attachment is mip 0 and slice 0 of its
// texture, in the texture's own format (UNKNOWN), and the depth's DSV is writable (isReadOnly false): the shading tests
// the depth in DepthRead | ShaderResource with depth writes off behind a writable DSV, as before (N6), which no image,
// barrier or message tells from a read-only one. nvrhi's framebuffer information of each (misc.cpp:143-164) is its
// pipelines' translation's, which Debug's validation checks at every state set (validation-commandlist.cpp:638-649) and
// Development does not.
TEST(PipelineTranslation, TheRasterPreviewFramebuffersAttachTheTargetsInOrderWithAWritableDepth)
{
	const nvrhi::TextureHandle color = nvrhi::TextureHandle::Create(new CFakeTexture(
		CRasterPreview::MakeColorTargetDesc(1600u, 900u, nvrhi::Format::RGBA16_FLOAT, "Raster_Color")));
	const nvrhi::TextureHandle motion = nvrhi::TextureHandle::Create(new CFakeTexture(
		CRasterPreview::MakeColorTargetDesc(1600u, 900u, nvrhi::Format::RG16_FLOAT, "Raster_Motion")));
	const nvrhi::TextureHandle viewZ = nvrhi::TextureHandle::Create(new CFakeTexture(
		CRasterPreview::MakeColorTargetDesc(1600u, 900u, nvrhi::Format::R32_FLOAT, "Raster_ViewZ")));
	const nvrhi::TextureHandle depth = nvrhi::TextureHandle::Create(new CFakeTexture(
		CRasterPreview::MakeDepthTargetDesc(1600u, 900u)));

	const auto expectAttachment = [] (const nvrhi::FramebufferAttachment& Attachment, nvrhi::ITexture* Texture)
	{
		EXPECT_EQ(Attachment.texture, Texture);
		EXPECT_TRUE(Attachment.subresources == nvrhi::TextureSubresourceSet(0u, 1u, 0u, 1u));
		EXPECT_EQ(Attachment.format, nvrhi::Format::UNKNOWN);
		EXPECT_FALSE(Attachment.isReadOnly);
	};

	const nvrhi::FramebufferDesc prepass = CRasterPreview::MakeDepthFramebufferDesc(depth.Get());
	{
		SCOPED_TRACE("prepass");
		EXPECT_TRUE(prepass.colorAttachments.empty());
		expectAttachment(prepass.depthAttachment, depth.Get());
		EXPECT_FALSE(prepass.shadingRateAttachment.valid());
	}

	const nvrhi::FramebufferDesc shade = CRasterPreview::MakeShadeFramebufferDesc(color.Get(), motion.Get(), viewZ.Get(),
		depth.Get());
	{
		SCOPED_TRACE("shading");
		ASSERT_EQ(shade.colorAttachments.size(), 3u);
		expectAttachment(shade.colorAttachments[0], color.Get());
		expectAttachment(shade.colorAttachments[1], motion.Get());
		expectAttachment(shade.colorAttachments[2], viewZ.Get());
		expectAttachment(shade.depthAttachment, depth.Get());
		EXPECT_FALSE(shade.shadingRateAttachment.valid());
	}

	// The prepass's two programs draw into the first, the other three into the second.
	const std::array<rhi::SNamedGraphicsPipelineDesc, 5> programs = CRasterPreview::MakePipelineDescs();
	for (uint32 i = 0; i < 5u; ++i)
	{
		SCOPED_TRACE(programs[i].Name.CStr());
		nvrhi::GraphicsPipelineDesc pipeline;
		nvrhi::FramebufferInfo expected;
		rhi::TranslateGraphicsPipeline(programs[i].Desc, pipeline, expected);
		const nvrhi::FramebufferInfo actual(i < 2u ? prepass : shade);
		EXPECT_TRUE(actual == expected);
		EXPECT_EQ(actual.colorFormats.size(), i < 2u ? 0u : 3u);
		EXPECT_EQ(actual.depthFormat, nvrhi::Format::D32);
		EXPECT_EQ(actual.sampleCount, 1u);
		EXPECT_EQ(actual.sampleQuality, 0u);
	}
}

#endif
