// Dear ImGui's renderer on nvrhi (brief 4.11, Q14), checked without a device: ui::CImGuiRenderer's statics give the
// program ImGui's DX12 backend drew with (its shaders, ImGui's 20-byte vertex, one blended target without depth) and
// its translation; the projection in the backend's float expressions bit for bit; each command's scissor as its
// (LONG) casts truncated the clip rectangle; its draw arguments in their parameter order; texture ids as bindless
// slots + 1; the atlas's texture and the two geometry buffers as described; the buffers' growth; and, with an ImGui
// context of the test's own, the three draw callbacks and the sampler selector they write. The pixels are the editor
// smoke's exact check (brief 4.11, Output); this pins what the renderer asks of nvrhi and ImGui.
#include <gtest/gtest.h>

#include "TestCommon.h"

#if !defined(FRT_HEADLESS)

#include <bit>
#include <cstdint>
#include <filesystem>
#include <optional>

#include <nvrhi/nvrhi.h>

#include "imgui.h"

#include "Graphics/Render/RHI/GraphicsPipelineState.h"
#include "Graphics/Render/RHI/Pipelines.h"
#include "UI/ImGuiRenderer.h"

using namespace frt;
using namespace frt::graphics;

// The buffers' first capacities, above what the launcher draws; the selector's two values, which UI/ImGui.hlsl reads
// as 0 for s_LinearClamp and 1 for s_PointClamp.
static_assert(ui::CImGuiRenderer::InitialVertexCapacity == 65536u);
static_assert(ui::CImGuiRenderer::InitialIndexCapacity == 196608u);
static_assert(ui::SImGuiRenderState::SamplerLinear == 0u && ui::SImGuiRenderState::SamplerPoint == 1u);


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


// An ImGui context of the test's own, current while it lives; the one before it is current again afterwards.
// CreateContext keeps a context that was current before as the current one, so this one is made current here.
class CImGuiContextScope
{
public:
	CImGuiContextScope ()
		: Previous(ImGui::GetCurrentContext())
		, Context(ImGui::CreateContext())
	{
		ImGui::SetCurrentContext(Context);
	}

	~CImGuiContextScope ()
	{
		ImGui::DestroyContext(Context);
		ImGui::SetCurrentContext(Previous);
	}

	CImGuiContextScope (const CImGuiContextScope&) = delete;
	CImGuiContextScope& operator= (const CImGuiContextScope&) = delete;

private:
	ImGuiContext* Previous = nullptr;
	ImGuiContext* Context = nullptr;
};
}


// UI/ImGui.hlsl's VSMain and PSMain; ImDrawVert's position, uv and colour at 0, 8 and 16 of one 20-byte vertex in
// buffer 0, the names nvrhi makes the semantics of (SemanticIndex 0); one RGBA8_UNORM target, no depth, nothing
// culled, blended.
TEST(ImGuiRenderer, TheProgramDrawsImGuisVertexIntoOneBlendedTargetWithoutDepth)
{
	const rhi::SGraphicsPipelineDesc desc = ui::CImGuiRenderer::MakePipelineDesc(nvrhi::Format::RGBA8_UNORM);

	EXPECT_TRUE(EndsWith(desc.VertexShader.SourcePath, FStringView("UI/ImGui.hlsl").ToPath()));
	EXPECT_EQ(desc.VertexShader.EntryPoint, "VSMain");
	EXPECT_EQ(desc.VertexShader.Profile, "vs_6_6");
	EXPECT_TRUE(desc.VertexShader.Defines.empty());
	EXPECT_TRUE(desc.VertexShader.ExtraArguments.empty());
	EXPECT_TRUE(EndsWith(desc.PixelShader.SourcePath, FStringView("UI/ImGui.hlsl").ToPath()));
	EXPECT_EQ(desc.PixelShader.EntryPoint, "PSMain");
	EXPECT_EQ(desc.PixelShader.Profile, "ps_6_6");
	EXPECT_TRUE(desc.PixelShader.Defines.empty());
	EXPECT_TRUE(desc.PixelShader.ExtraArguments.empty());

	struct SAttribute
	{
		const char* Name;
		nvrhi::Format Format;
		uint32 Offset;
	};
	constexpr SAttribute kExpected[3] = {
		{ "POSITION", nvrhi::Format::RG32_FLOAT, 0u },
		{ "TEXCOORD", nvrhi::Format::RG32_FLOAT, 8u },
		{ "COLOR", nvrhi::Format::RGBA8_UNORM, 16u },
	};
	ASSERT_EQ(desc.VertexAttributes.size(), 3u);
	for (uint32 i = 0; i < 3u; ++i)
	{
		const nvrhi::VertexAttributeDesc& attribute = desc.VertexAttributes[i];
		EXPECT_EQ(attribute.name, kExpected[i].Name) << "attribute " << i;
		EXPECT_EQ(attribute.format, kExpected[i].Format) << "attribute " << i;
		EXPECT_EQ(attribute.offset, kExpected[i].Offset) << "attribute " << i;
		EXPECT_EQ(attribute.elementStride, 20u) << "attribute " << i;
		EXPECT_EQ(attribute.bufferIndex, 0u) << "attribute " << i;
		EXPECT_EQ(attribute.arraySize, 1u) << "attribute " << i;
		EXPECT_FALSE(attribute.isInstanced) << "attribute " << i;
	}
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
	EXPECT_EQ(desc.CullMode, nvrhi::RasterCullMode::None);
	EXPECT_TRUE(desc.bAlphaBlend);
}

// Its translation: the blend of ImGui's DX12 backend (SrcAlpha, InvSrcAlpha, Add; One, InvSrcAlpha, Add) on all eight
// targets, which nvrhi's forced IndependentBlendEnable makes one description; solid, nothing culled, FrontCCW false,
// depth clip, and the scissor test on, without which nvrhi would replace each clip rectangle by the viewport; the
// framebuffer information of one RGBA8_UNORM target without depth, a back buffer's framebuffer's.
TEST(ImGuiRenderer, TheTranslationBlendsAndClipsAsImGuisBackendDid)
{
	const rhi::SGraphicsPipelineDesc desc = ui::CImGuiRenderer::MakePipelineDesc(nvrhi::Format::RGBA8_UNORM);
	nvrhi::GraphicsPipelineDesc pipeline;
	nvrhi::FramebufferInfo framebuffer;
	rhi::TranslateGraphicsPipeline(desc, pipeline, framebuffer);

	EXPECT_EQ(pipeline.primType, nvrhi::PrimitiveType::TriangleList);
	const nvrhi::BlendState& blend = pipeline.renderState.blendState;
	EXPECT_FALSE(blend.alphaToCoverageEnable);
	for (uint32 i = 0; i < nvrhi::c_MaxRenderTargets; ++i)
	{
		const nvrhi::BlendState::RenderTarget& target = blend.targets[i];
		EXPECT_TRUE(target.blendEnable) << "target " << i;
		EXPECT_EQ(target.srcBlend, nvrhi::BlendFactor::SrcAlpha) << "target " << i;
		EXPECT_EQ(target.destBlend, nvrhi::BlendFactor::InvSrcAlpha) << "target " << i;
		EXPECT_EQ(target.blendOp, nvrhi::BlendOp::Add) << "target " << i;
		EXPECT_EQ(target.srcBlendAlpha, nvrhi::BlendFactor::One) << "target " << i;
		EXPECT_EQ(target.destBlendAlpha, nvrhi::BlendFactor::InvSrcAlpha) << "target " << i;
		EXPECT_EQ(target.blendOpAlpha, nvrhi::BlendOp::Add) << "target " << i;
		EXPECT_EQ(target.colorWriteMask, nvrhi::ColorMask::All) << "target " << i;
		EXPECT_TRUE(target == blend.targets[0]) << "target " << i;
	}

	const nvrhi::RasterState& raster = pipeline.renderState.rasterState;
	EXPECT_EQ(raster.fillMode, nvrhi::RasterFillMode::Solid);
	EXPECT_EQ(raster.cullMode, nvrhi::RasterCullMode::None);
	EXPECT_FALSE(raster.frontCounterClockwise);
	EXPECT_TRUE(raster.depthClipEnable);
	EXPECT_TRUE(raster.scissorEnable);   // R7: each command's clip rectangle reaches the GPU as it is
	EXPECT_FALSE(raster.multisampleEnable);
	EXPECT_EQ(raster.depthBias, 0);

	const nvrhi::DepthStencilState& depth = pipeline.renderState.depthStencilState;
	EXPECT_FALSE(depth.depthTestEnable);
	EXPECT_FALSE(depth.depthWriteEnable);
	EXPECT_FALSE(depth.stencilEnable);

	ASSERT_EQ(framebuffer.colorFormats.size(), 1u);
	EXPECT_EQ(framebuffer.colorFormats[0], nvrhi::Format::RGBA8_UNORM);
	EXPECT_EQ(framebuffer.depthFormat, nvrhi::Format::UNKNOWN);
	EXPECT_EQ(framebuffer.sampleCount, 1u);
	EXPECT_EQ(framebuffer.sampleQuality, 0u);
	EXPECT_TRUE(framebuffer == nvrhi::FramebufferInfo().addColorFormat(nvrhi::Format::RGBA8_UNORM));
}

// The projection: the matrix entries m00, m11, m30 and m31 of ImGui's DX12 backend (its lines 244-256), computed here
// with its very float expressions, bit for bit, for a 1080p and the editor's 4K display from the origin and for a
// display that does not start there.
TEST(ImGuiRenderer, TheProjectionIsImGuisBackendsMatrixBitForBit)
{
	struct SDisplay
	{
		float X, Y, Width, Height;
	};
	for (const SDisplay display : {
		SDisplay { 0.0f, 0.0f, 1920.0f, 1080.0f },
		SDisplay { 0.0f, 0.0f, 3840.0f, 2131.0f },
		SDisplay { 100.0f, 50.0f, 800.0f, 600.0f }
	})
	{
		const ImVec2 position(display.X, display.Y);
		const ImVec2 size(display.Width, display.Height);
		const ui::SImGuiDrawConstants constants = ui::CImGuiRenderer::MakeDrawConstants(position, size);

		const float left = position.x;
		const float right = position.x + size.x;
		const float top = position.y;
		const float bottom = position.y + size.y;
		const float m00 = 2.0f / (right - left);
		const float m11 = 2.0f / (top - bottom);
		const float m30 = (right + left) / (left - right);
		const float m31 = (top + bottom) / (bottom - top);
		SCOPED_TRACE(
			::testing::Message() << display.X << ", " << display.Y << ", " << display.Width << " x " << display.Height);
		EXPECT_EQ(std::bit_cast<uint32>(constants.Scale[0]), std::bit_cast<uint32>(m00));
		EXPECT_EQ(std::bit_cast<uint32>(constants.Scale[1]), std::bit_cast<uint32>(m11));
		EXPECT_EQ(std::bit_cast<uint32>(constants.Translate[0]), std::bit_cast<uint32>(m30));
		EXPECT_EQ(std::bit_cast<uint32>(constants.Translate[1]), std::bit_cast<uint32>(m31));
		EXPECT_EQ(constants.Texture, 0u);
		EXPECT_EQ(constants.Sampler, 0u);
	}

	// From the origin the translation is (-1, 1): the display's top left corner is clip space's.
	const ui::SImGuiDrawConstants origin =
		ui::CImGuiRenderer::MakeDrawConstants(ImVec2(0.0f, 0.0f), ImVec2(1920.0f, 1080.0f));
	EXPECT_EQ(origin.Translate[0], -1.0f);
	EXPECT_EQ(origin.Translate[1], 1.0f);
	EXPECT_EQ(origin.Scale[0], 2.0f / 1920.0f);
	EXPECT_EQ(origin.Scale[1], -2.0f / 1080.0f);
}

// A command's scissor: the clip rectangle less the display's position, times the framebuffer scale, each coordinate
// truncated toward zero as the (LONG) casts of ImGui's DX12 backend are, in nvrhi's order (minX, maxX, minY, maxY);
// none when it is empty or inverted, judged before the truncation, as the backend judged it.
TEST(ImGuiRenderer, TheScissorIsTheClipRectangleTruncated)
{
	const ImVec2 origin(0.0f, 0.0f);
	const ImVec2 unit(1.0f, 1.0f);

	std::optional<nvrhi::Rect> rect = ui::CImGuiRenderer::MakeScissor(ImVec4(10.7f, 20.2f, 30.9f, 40.5f), origin, unit);
	ASSERT_TRUE(rect.has_value());
	EXPECT_TRUE(*rect == nvrhi::Rect(10, 30, 20, 40));

	// Toward zero, not down: -3.5 is -3, where Rect(Viewport) would floor it to -4.
	rect = ui::CImGuiRenderer::MakeScissor(ImVec4(-3.5f, -3.5f, 10.0f, 12.0f), origin, unit);
	ASSERT_TRUE(rect.has_value());
	EXPECT_TRUE(*rect == nvrhi::Rect(-3, 10, -3, 12));

	// The display's position subtracted, then the framebuffer scale applied: (110 - 100) x 2 = 20,
	// (130.5 - 100) x 2 = 61, (60 - 50) x 1.5 = 15, (80.25 - 50) x 1.5 = 45.375.
	rect = ui::CImGuiRenderer::MakeScissor(
		ImVec4(110.0f, 60.0f, 130.5f, 80.25f), ImVec2(100.0f, 50.0f), ImVec2(2.0f, 1.5f));
	ASSERT_TRUE(rect.has_value());
	EXPECT_TRUE(*rect == nvrhi::Rect(20, 61, 15, 45));

	// Empty or inverted on either axis: none, and the command is skipped.
	EXPECT_FALSE(ui::CImGuiRenderer::MakeScissor(ImVec4(10.0f, 10.0f, 10.0f, 20.0f), origin, unit).has_value());
	EXPECT_FALSE(ui::CImGuiRenderer::MakeScissor(ImVec4(10.0f, 10.0f, 20.0f, 10.0f), origin, unit).has_value());
	EXPECT_FALSE(ui::CImGuiRenderer::MakeScissor(ImVec4(20.0f, 10.0f, 10.0f, 20.0f), origin, unit).has_value());
	EXPECT_FALSE(ui::CImGuiRenderer::MakeScissor(ImVec4(10.0f, 20.0f, 20.0f, 10.0f), origin, unit).has_value());
	// Not empty as floats, so drawn with what the truncation leaves, as the backend did.
	rect = ui::CImGuiRenderer::MakeScissor(ImVec4(10.2f, 0.0f, 10.7f, 5.0f), origin, unit);
	ASSERT_TRUE(rect.has_value());
	EXPECT_TRUE(*rect == nvrhi::Rect(10, 10, 0, 5));
}

// The draw: (ElemCount, IdxOffset, VtxOffset, the indices and vertices of the lists before) in that order, as
// DrawIndexedInstanced(ElemCount, 1, IdxOffset + indices before, VtxOffset + vertices before, 0). A texture id is its
// bindless slot + 1, so ImGui's invalid id 0 is no slot's.
TEST(ImGuiRenderer, DrawArgumentsAndTextureIdsAreTheBackendsCallAndSlotsPlusOne)
{
	const nvrhi::DrawArguments arguments = ui::CImGuiRenderer::MakeDrawArguments(6u, 12u, 65536u, 100u, 7u);
	EXPECT_EQ(arguments.vertexCount, 6u);
	EXPECT_EQ(arguments.instanceCount, 1u);
	EXPECT_EQ(arguments.startIndexLocation, 112u);
	EXPECT_EQ(arguments.startVertexLocation, 65543u);
	EXPECT_EQ(arguments.startInstanceLocation, 0u);

	EXPECT_EQ(ui::CImGuiRenderer::ToTextureId(0u), static_cast<ImTextureID>(1u));
	EXPECT_EQ(ui::CImGuiRenderer::ToTextureId(65535u), static_cast<ImTextureID>(65536u));
	EXPECT_EQ(ui::CImGuiRenderer::ToSlot(1u), 0u);
	EXPECT_EQ(ui::CImGuiRenderer::ToSlot(65536u), 65535u);
	EXPECT_EQ(ui::CImGuiRenderer::ToSlot(ImTextureID_Invalid), rhi::InvalidDescriptorIndex);
	for (const uint32 slot : { 0u, 1u, 7u, 4095u, 65535u })
	{
		EXPECT_EQ(ui::CImGuiRenderer::ToSlot(ui::CImGuiRenderer::ToTextureId(slot)), slot);
		EXPECT_NE(ui::CImGuiRenderer::ToTextureId(slot), ImTextureID_Invalid);
	}
	// An id no slot + 1 can be names no slot.
	EXPECT_EQ(
		ui::CImGuiRenderer::ToSlot(ui::CImGuiRenderer::ToTextureId(rhi::InvalidDescriptorIndex)),
		rhi::InvalidDescriptorIndex);
	EXPECT_EQ(ui::CImGuiRenderer::ToSlot(static_cast<ImTextureID>(1ull << 40)), rhi::InvalidDescriptorIndex);
}

// The atlas's texture as ImGui's DX12 backend created it, in CopyDest; the two geometry buffers in GPU memory, a vertex
// and an index buffer of the first capacities, without views; and how a buffer grows.
TEST(ImGuiRenderer, TheTextureAndBuffersAreDescribedAsTheProgramReadsThem)
{
	const nvrhi::TextureDesc texture = ui::CImGuiRenderer::MakeTextureDesc(512u, 128u);
	EXPECT_EQ(texture.width, 512u);
	EXPECT_EQ(texture.height, 128u);
	EXPECT_EQ(texture.format, nvrhi::Format::RGBA8_UNORM);
	EXPECT_EQ(texture.dimension, nvrhi::TextureDimension::Texture2D);
	EXPECT_EQ(texture.mipLevels, 1u);
	EXPECT_EQ(texture.arraySize, 1u);
	EXPECT_EQ(texture.sampleCount, 1u);
	EXPECT_TRUE(texture.isShaderResource);
	EXPECT_FALSE(texture.isRenderTarget);
	EXPECT_FALSE(texture.isUAV);
	EXPECT_FALSE(texture.isTypeless);
	EXPECT_EQ(texture.initialState, nvrhi::ResourceStates::CopyDest);
	EXPECT_FALSE(texture.keepInitialState);
	EXPECT_EQ(texture.debugName, "ImGuiTexture");

	const nvrhi::BufferDesc vertices = ui::CImGuiRenderer::MakeVertexBufferDesc(65536u);
	const nvrhi::BufferDesc indices = ui::CImGuiRenderer::MakeIndexBufferDesc(196608u);
	EXPECT_EQ(vertices.byteSize, 1310720u);
	EXPECT_EQ(indices.byteSize, 393216u);
	EXPECT_TRUE(vertices.isVertexBuffer);
	EXPECT_FALSE(vertices.isIndexBuffer);
	EXPECT_TRUE(indices.isIndexBuffer);
	EXPECT_FALSE(indices.isVertexBuffer);
	for (const nvrhi::BufferDesc* buffer : { &vertices, &indices })
	{
		EXPECT_EQ(buffer->cpuAccess, nvrhi::CpuAccessMode::None);
		EXPECT_FALSE(buffer->keepInitialState);
		EXPECT_EQ(buffer->initialState, nvrhi::ResourceStates::Common);
		EXPECT_EQ(buffer->structStride, 0u);
		EXPECT_FALSE(buffer->canHaveUAVs);
		EXPECT_FALSE(buffer->canHaveTypedViews);
		EXPECT_FALSE(buffer->canHaveRawViews);
		EXPECT_FALSE(buffer->isConstantBuffer);
		EXPECT_FALSE(buffer->isVolatile);
	}
	EXPECT_EQ(vertices.debugName, "ImGuiVertices");
	EXPECT_EQ(indices.debugName, "ImGuiIndices");

	// A capacity that suffices stays; one that does not becomes the larger of the need and twice itself.
	EXPECT_EQ(ui::CImGuiRenderer::GrowCapacity(65536u, 100u), 65536u);
	EXPECT_EQ(ui::CImGuiRenderer::GrowCapacity(65536u, 65536u), 65536u);
	EXPECT_EQ(ui::CImGuiRenderer::GrowCapacity(65536u, 65537u), 131072u);
	EXPECT_EQ(ui::CImGuiRenderer::GrowCapacity(65536u, 200000u), 200000u);
	EXPECT_EQ(ui::CImGuiRenderer::GrowCapacity(0u, 5u), 5u);
}

// With an ImGui context: the three callbacks are distinct functions, the sampler callbacks set the selector of the
// render state published in Renderer_RenderState (and do nothing without one), the reset touches nothing, and
// UnregisterCallbacks nulls the three.
TEST(ImGuiRenderer, TheCallbacksAreDistinctAndSetTheSamplerSelector)
{
	CImGuiContextScope scope;
	ImGuiPlatformIO& platformIo = ImGui::GetPlatformIO();
	ui::CImGuiRenderer::RegisterCallbacks(platformIo);
	ASSERT_NE(platformIo.DrawCallback_ResetRenderState, nullptr);
	ASSERT_NE(platformIo.DrawCallback_SetSamplerLinear, nullptr);
	ASSERT_NE(platformIo.DrawCallback_SetSamplerNearest, nullptr);
	EXPECT_NE(platformIo.DrawCallback_ResetRenderState, platformIo.DrawCallback_SetSamplerLinear);
	EXPECT_NE(platformIo.DrawCallback_ResetRenderState, platformIo.DrawCallback_SetSamplerNearest);
	EXPECT_NE(platformIo.DrawCallback_SetSamplerLinear, platformIo.DrawCallback_SetSamplerNearest);

	ui::SImGuiRenderState state;
	EXPECT_EQ(state.Sampler, 0u);
	state.Sampler = 7u;
	platformIo.Renderer_RenderState = &state;
	platformIo.DrawCallback_SetSamplerNearest(nullptr, nullptr);
	EXPECT_EQ(state.Sampler, 1u);
	platformIo.DrawCallback_SetSamplerLinear(nullptr, nullptr);
	EXPECT_EQ(state.Sampler, 0u);
	state.Sampler = 7u;
	platformIo.DrawCallback_ResetRenderState(nullptr, nullptr);
	EXPECT_EQ(state.Sampler, 7u);
	platformIo.Renderer_RenderState = nullptr;
	platformIo.DrawCallback_SetSamplerNearest(nullptr, nullptr);
	EXPECT_EQ(state.Sampler, 7u);

	ui::CImGuiRenderer::UnregisterCallbacks(platformIo);
	EXPECT_EQ(platformIo.DrawCallback_ResetRenderState, nullptr);
	EXPECT_EQ(platformIo.DrawCallback_SetSamplerLinear, nullptr);
	EXPECT_EQ(platformIo.DrawCallback_SetSamplerNearest, nullptr);
}

#endif   // !FRT_HEADLESS
