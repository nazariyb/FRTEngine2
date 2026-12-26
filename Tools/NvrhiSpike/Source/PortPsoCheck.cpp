// Port check 1, PSO equivalence (Port-Brief.md 4.1 W0c, R2-R5 and R7). The six graphics pipeline shapes the engine
// creates are drawn twice, each time into targets of their own: with the PSO built exactly as Pipelines.cpp:427-465
// builds it and recorded natively as the passes record today, and with nvrhi's pipeline from TranslateGraphicsPipeline,
// recorded as the engine records it since wave W8. Every target is copied out after every shape and compared bit for
// bit. Today's viewports and scissors are compared with what addViewportAndScissorRect gives nvrhi, and one more draw
// sets a scissor smaller than the viewport, which nvrhi must keep (ImGui's clip rectangles). Three negative controls,
// built from nvrhi's defaults, show the comparison catches R2, R4 and R7.
// Both recordings take their barriers as the end state does (Port-Brief.md 2.6): automatic barriers off and the
// engine's states replayed into nvrhi's tracker. Under the shading passes the depth is in DepthRead | ShaderResource
// behind a writable DSV, as RasterPreview.cpp:226 and 267 leave it (N6), with legacy barriers; under enhanced barriers,
// where nvrhi asserts on that combination (Q1), it stays in DepthWrite.
// The nvrhi side translates with the engine's own TranslateGraphicsPipeline (RHI/GraphicsPipelineState.h, through
// PortChecks.h) since W8. What this file calls today's, and its line citations of the engine's code, are f179a55's
// (the port's base).
#include "PortChecks.h"

#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <utility>

using Microsoft::WRL::ComPtr;


namespace spike
{
namespace
{
constexpr uint32 kWidth = 256u;
constexpr uint32 kHeight = 192u;
constexpr uint32 kVertexStride = 72u;
constexpr uint32 kMeshVertices = 127u;   // 7 vertices nobody draws, then 120
constexpr uint32 kMaterialSize = 64u;    // the shading pass's material texture, with its whole mip chain
constexpr uint32 kMaterialMips = 7u;

// The shadow atlas: the first view covers it, the second is a cube face inside it (RasterShadows.cpp:118-123).
constexpr uint32 kFaceX = 128u;
constexpr uint32 kFaceY = 64u;
constexpr uint32 kFaceSize = 96u;

// The scissor of the ImGui-like draw: smaller than the viewport on every side.
constexpr LONG kScissorLeft = 37;
constexpr LONG kScissorTop = 23;
constexpr LONG kScissorRight = 138;
constexpr LONG kScissorBottom = 100;

constexpr float kClearColor[4] = { 0.25f, 0.5f, 0.75f, 0.5f };
constexpr float kClearMotion[4] = { 0.125f, -0.375f, 0.0f, 0.0f };
constexpr float kClearViewZ[4] = { 3.5f, 0.0f, 0.0f, 0.0f };
constexpr float kClearOutput[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
constexpr float kClearUi[4] = { 0.2f, 0.4f, 0.6f, 1.0f };
constexpr float kClearDepth = 0.0f;   // reversed Z: far


// SVertex (GraphicsCoreTypes.h): position, uv, normal, tangent, bitangent, colour; 72 bytes.
struct SPortVertex
{
	float Position[3];
	float Uv[2];
	float Normal[3];
	float Tangent[3];
	float Bitangent[3];
	float Color[4];
};


static_assert(sizeof(SPortVertex) == kVertexStride, "SVertex is 72 bytes");


// Two draws as the passes issue them: their own b0 value, index offset and base vertex (DrawIndexedInstanced).
struct SMeshDraw
{
	uint32 IndexCount;
	uint32 IndexOffset;
	uint32 VertexOffset;
	float Tag;
};


using SMeshDraws = SMeshDraw[2];
constexpr SMeshDraws kDraws = { { 60u, 5u, 7u, 0.03125f }, { 60u, 65u, 67u, -0.046875f } };
// The blend pass draws the same triangles with other values, so what it blends differs from what the opaque pass left;
// the blend step at the engine's output widths (c') draws them once more, with values of its own.
constexpr SMeshDraws kBlendDraws = { { 60u, 5u, 7u, 0.40625f }, { 60u, 65u, 67u, -0.28125f } };
constexpr SMeshDraws kEngineBlendDraws = { { 60u, 5u, 7u, 0.15625f }, { 60u, 65u, 67u, -0.21875f } };

// Big random triangles of both windings that overlap, leave the viewport, and leave the depth range [0, 1] on both
// sides, so culling, the face, depth clip, the depth test and blending all decide pixels.
void BuildMesh (std::vector<SPortVertex>& Vertices, std::vector<uint32>& Indices)
{
	uint32 state = 0x2468ACEu;
	auto range = [&] (float Low, float High)
	{
		return Low + (High - Low) * (float(PortRandom(state) >> 8u) * (1.0f / 16777216.0f));
	};
	Vertices.resize(kMeshVertices);
	for (SPortVertex& v : Vertices)
	{
		v.Position[0] = range(-1.2f, 1.2f);
		v.Position[1] = range(-1.2f, 1.2f);
		v.Position[2] = range(-0.3f, 1.3f);
		v.Uv[0] = range(-2.0f, 2.0f);
		v.Uv[1] = range(-2.0f, 2.0f);
		for (uint32 i = 0u; i < 3u; ++i)
		{
			v.Normal[i] = range(-1.0f, 1.0f);
			v.Tangent[i] = range(-1.0f, 1.0f);
			v.Bitangent[i] = range(-1.0f, 1.0f);
			v.Color[i] = range(0.0f, 2.0f);
		}
		v.Color[3] = range(0.0f, 1.0f);
	}
	Indices.assign(5u, 0u);
	for (uint32 draw = 0u; draw < 2u; ++draw)
	{
		for (uint32 i = 0u; i < 60u; ++i)
		{
			Indices.push_back(i);
		}
	}
}

// ---- Today's descriptions and the end state's ------------------------------------------------------

// RasterPreview.cpp:14-25: SVertex's six attributes; the stride comes from the draw's vertex buffer view.
std::vector<D3D12_INPUT_ELEMENT_DESC> MakeTodayVertexLayout ()
{
	return {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "BITANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
	};
}

// RasterShadows.cpp:18-25: SVertex read as position and uv.
std::vector<D3D12_INPUT_ELEMENT_DESC> MakeTodayShadowLayout ()
{
	return {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
	};
}

// The end state's layouts: nvrhi takes the vertex buffer stride from the layout (d3d12-graphics.cpp:405), so every
// attribute of both carries SVertex's 72 bytes (R5).
nvrhi::VertexAttributeDesc MakeAttribute (const char* Name, nvrhi::Format Format, uint32 Offset)
{
	return nvrhi::VertexAttributeDesc()
		.setName(Name)
		.setFormat(Format)
		.setArraySize(1u)
		.setBufferIndex(0u)
		.setOffset(Offset)
		.setElementStride(kVertexStride)
		.setIsInstanced(false);
}

std::vector<nvrhi::VertexAttributeDesc> MakePortVertexAttributes ()
{
	return {
		MakeAttribute("POSITION", nvrhi::Format::RGB32_FLOAT, 0u),
		MakeAttribute("TEXCOORD", nvrhi::Format::RG32_FLOAT, 12u),
		MakeAttribute("NORMAL", nvrhi::Format::RGB32_FLOAT, 20u),
		MakeAttribute("TANGENT", nvrhi::Format::RGB32_FLOAT, 32u),
		MakeAttribute("BITANGENT", nvrhi::Format::RGB32_FLOAT, 44u),
		MakeAttribute("COLOR", nvrhi::Format::RGBA32_FLOAT, 56u),
	};
}

std::vector<nvrhi::VertexAttributeDesc> MakePortShadowAttributes ()
{
	return {
		MakeAttribute("POSITION", nvrhi::Format::RGB32_FLOAT, 0u),
		MakeAttribute("TEXCOORD", nvrhi::Format::RG32_FLOAT, 12u),
	};
}

// One shape: today's description as the pass builds it, and the end state's as the engine builds it since W8.
enum EShape : uint32
{
	Shape_Depth,         // (a)
	Shape_Opaque,        // (b)
	Shape_Blend,         // (c)
	Shape_Sky,           // (d)
	Shape_Final,         // (e)
	Shape_Shadow,        // (f)
	Shape_BlendEngine,   // (c'): (c) with the engine's output widths
	Shape_Count
};


struct SShape
{
	const char* Name = "";
	const wchar_t* VertexEntry = L"";
	const wchar_t* PixelEntry = L"";
	STodayGraphicsDesc Today;
	SGraphicsPipelineState Port;
};


std::vector<SShape> MakeShapes ()
{
	std::vector<SShape> shapes(Shape_Count);

	// (a) RasterPreview_Depth (RasterPreview.cpp:36-47).
	SShape& depth = shapes[Shape_Depth];
	depth.Name = "(a) depth prepass";
	depth.VertexEntry = L"VsMain";
	depth.PixelEntry = L"PsDepth";
	depth.Today.InputLayout = MakeTodayVertexLayout();
	depth.Today.RenderTargetCount = 0u;
	depth.Today.DepthFormat = DXGI_FORMAT_D32_FLOAT;
	depth.Today.bDepthTest = true;
	depth.Today.bDepthWrite = true;
	depth.Today.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
	depth.Today.CullMode = D3D12_CULL_MODE_NONE;
	depth.Port.VertexAttributes = MakePortVertexAttributes();
	depth.Port.RenderTargetCount = 0u;
	depth.Port.DepthFormat = nvrhi::Format::D32;
	depth.Port.bDepthTest = true;
	depth.Port.bDepthWrite = true;
	depth.Port.DepthFunc = nvrhi::ComparisonFunc::GreaterOrEqual;
	depth.Port.CullMode = nvrhi::RasterCullMode::None;

	// (b) RasterPreview_Opaque (RasterPreview.cpp:52-65).
	SShape& opaque = shapes[Shape_Opaque];
	opaque.Name = "(b) opaque, 3 targets over depth tested, not written";
	opaque.VertexEntry = L"VsMain";
	opaque.PixelEntry = L"PsMain";
	opaque.Today.InputLayout = MakeTodayVertexLayout();
	opaque.Today.RenderTargetCount = 3u;
	opaque.Today.RenderTargetFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
	opaque.Today.RenderTargetFormats[1] = DXGI_FORMAT_R16G16_FLOAT;
	opaque.Today.RenderTargetFormats[2] = DXGI_FORMAT_R32_FLOAT;
	opaque.Today.DepthFormat = DXGI_FORMAT_D32_FLOAT;
	opaque.Today.bDepthTest = true;
	opaque.Today.bDepthWrite = false;
	opaque.Today.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
	opaque.Today.CullMode = D3D12_CULL_MODE_NONE;
	opaque.Port.VertexAttributes = MakePortVertexAttributes();
	opaque.Port.RenderTargetCount = 3u;
	opaque.Port.RenderTargetFormats[0] = nvrhi::Format::RGBA16_FLOAT;
	opaque.Port.RenderTargetFormats[1] = nvrhi::Format::RG16_FLOAT;
	opaque.Port.RenderTargetFormats[2] = nvrhi::Format::R32_FLOAT;
	opaque.Port.DepthFormat = nvrhi::Format::D32;
	opaque.Port.bDepthTest = true;
	opaque.Port.bDepthWrite = false;
	opaque.Port.DepthFunc = nvrhi::ComparisonFunc::GreaterOrEqual;
	opaque.Port.CullMode = nvrhi::RasterCullMode::None;

	// (c) RasterPreview_Blend (RasterPreview.cpp:67-69): the opaque description with alpha blending.
	SShape& blend = shapes[Shape_Blend];
	blend = opaque;
	blend.Name = "(c) alpha blend, 3 targets over depth tested, not written";
	blend.Today.bAlphaBlend = true;
	blend.Today.bDepthWrite = false;
	blend.Port.bAlphaBlend = true;
	blend.Port.bDepthWrite = false;

	// (c') RasterPreview_Blend once more, over the engine's output widths (PsMainEngine: float2 Motion, float ViewZ).
	// Motion and ViewZ then blend with a source alpha the shader never writes, which is undefined (map R4): those two
	// targets are reported, not judged.
	SShape& blendEngine = shapes[Shape_BlendEngine];
	blendEngine = blend;
	blendEngine.Name = "(c') alpha blend at the engine's output widths (float4, float2, float)";
	blendEngine.PixelEntry = L"PsMainEngine";

	// (d) RasterPreview_Sky (RasterPreview.cpp:71-78): the opaque description without vertices.
	SShape& sky = shapes[Shape_Sky];
	sky = opaque;
	sky.Name = "(d) sky, no vertices, 3 targets, depth tested, not written";
	sky.VertexEntry = L"VsSky";
	sky.PixelEntry = L"PsSky";
	sky.Today.InputLayout.clear();
	sky.Today.bAlphaBlend = false;
	sky.Today.bDepthWrite = false;
	sky.Today.bDepthTest = true;
	sky.Port.VertexAttributes.clear();
	sky.Port.bAlphaBlend = false;
	sky.Port.bDepthWrite = false;
	sky.Port.bDepthTest = true;

	// (e) PostProcess_Final (PostProcess.cpp:508-517): one RGBA8 target, no depth, no vertices.
	SShape& finalPass = shapes[Shape_Final];
	finalPass.Name = "(e) final pass, RGBA8, no depth, full-screen triangle";
	finalPass.VertexEntry = L"VsFinal";
	finalPass.PixelEntry = L"PsFinal";
	finalPass.Today.RenderTargetFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	finalPass.Today.RenderTargetCount = 1u;
	finalPass.Today.CullMode = D3D12_CULL_MODE_NONE;
	finalPass.Port.RenderTargetFormats[0] = nvrhi::Format::RGBA8_UNORM;
	finalPass.Port.RenderTargetCount = 1u;
	finalPass.Port.CullMode = nvrhi::RasterCullMode::None;

	// (f) RasterShadow_Opaque (RasterShadows.cpp:63-73): two attributes at stride 72, depth only.
	SShape& shadow = shapes[Shape_Shadow];
	shadow.Name = "(f) shadow, 2 attributes at stride 72, depth only, two views";
	shadow.VertexEntry = L"VsShadow";
	shadow.PixelEntry = L"PsShadow";
	shadow.Today.InputLayout = MakeTodayShadowLayout();
	shadow.Today.RenderTargetCount = 0u;
	shadow.Today.DepthFormat = DXGI_FORMAT_D32_FLOAT;
	shadow.Today.bDepthTest = true;
	shadow.Today.bDepthWrite = true;
	shadow.Today.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
	shadow.Today.CullMode = D3D12_CULL_MODE_NONE;
	shadow.Port.VertexAttributes = MakePortShadowAttributes();
	shadow.Port.RenderTargetCount = 0u;
	shadow.Port.DepthFormat = nvrhi::Format::D32;
	shadow.Port.bDepthTest = true;
	shadow.Port.bDepthWrite = true;
	shadow.Port.DepthFunc = nvrhi::ComparisonFunc::GreaterOrEqual;
	shadow.Port.CullMode = nvrhi::RasterCullMode::None;
	return shapes;
}

// The draws of one shading step: the opaque pass's, the blend pass's, or (c')'s.
const SMeshDraws& ShadingDraws (EShape Shape)
{
	return Shape == Shape_Blend ? kBlendDraws : Shape == Shape_BlendEngine ? kEngineBlendDraws : kDraws;
}

// What CPipelineLibrary does with a graphics program since W8: the translation, the program's shaders, an input layout
// for every program (an empty one included) and the pipeline layouts, then createGraphicsPipeline. Adjust is the
// negative controls' hook into the translated description.
template <typename TAdjust>
nvrhi::GraphicsPipelineHandle CreatePortPipeline (
	nvrhi::IDevice* Device,
	const SGraphicsPipelineState& In,
	nvrhi::IShader* Vs,
	nvrhi::IShader* Ps,
	const nvrhi::BindingLayoutVector& Layouts,
	TAdjust&& Adjust)
{
	nvrhi::GraphicsPipelineDesc desc;
	nvrhi::FramebufferInfo framebuffer;
	TranslateGraphicsPipeline(In, desc, framebuffer);
	desc.VS = Vs;
	desc.PS = Ps;
	desc.inputLayout = Device->createInputLayout(In.VertexAttributes.data(), uint32(In.VertexAttributes.size()), Vs);
	desc.bindingLayouts = Layouts;
	Adjust(desc);
	return Device->createGraphicsPipeline(desc, framebuffer);
}

// ---- Barriers, targets and captures ----------------------------------------------------------------


// The end state's barrier source (Port-Brief.md 2.6, CBarrierBatch): one engine state per texture, updated when a
// transition is recorded; Flush replays the requests into nvrhi's tracker (beginTrackingTextureState, then
// setTextureState) and commits once. Automatic barriers are off on both recordings, so these are their only barriers,
// and the targets have no keepInitialState home, so close() adds none either.
class CPortBarriers
{
public:
	void Transition (nvrhi::ITexture* Texture, nvrhi::ResourceStates After)
	{
		SEntry* entry = nullptr;
		for (SEntry& candidate : States)
		{
			entry = candidate.Texture == Texture ? &candidate : entry;
		}
		if (!entry)
		{
			States.push_back({ Texture, Texture->getDesc().initialState });   // created in that state
			entry = &States.back();
		}
		if (entry->State != After)
		{
			Requests.push_back({ Texture, entry->State, After });
			entry->State = After;
		}
	}

	void Flush (nvrhi::ICommandList* CommandList)
	{
		for (const SRequest& request : Requests)
		{
			CommandList->beginTrackingTextureState(request.Texture, nvrhi::AllSubresources, request.Before);
			CommandList->setTextureState(request.Texture, nvrhi::AllSubresources, request.After);
		}
		CommandList->commitBarriers();
		Requests.clear();
	}

	// The states a step's textures need, moved there and committed.
	void Prepare (
		nvrhi::ICommandList* CommandList,
		std::initializer_list<std::pair<nvrhi::ITexture*, nvrhi::ResourceStates>> Wanted)
	{
		for (const std::pair<nvrhi::ITexture*, nvrhi::ResourceStates>& wanted : Wanted)
		{
			Transition(wanted.first, wanted.second);
		}
		Flush(CommandList);
	}

private:
	struct SEntry
	{
		nvrhi::ITexture* Texture;
		nvrhi::ResourceStates State;
	};


	struct SRequest
	{
		nvrhi::ITexture* Texture;
		nvrhi::ResourceStates Before;
		nvrhi::ResourceStates After;
	};


	std::vector<SEntry> States;
	std::vector<SRequest> Requests;
};


struct STargets
{
	nvrhi::TextureHandle Depth;    // D32 over R32_TYPELESS, as the engine's depth
	nvrhi::TextureHandle Color;    // RGBA16F
	nvrhi::TextureHandle Motion;   // RG16F
	nvrhi::TextureHandle ViewZ;    // R32F
	nvrhi::TextureHandle Output;   // RGBA8 UNORM: the final pass
	nvrhi::TextureHandle Atlas;    // D32: the shadow map
	nvrhi::TextureHandle Ui;       // RGBA8 UNORM: the scissored draw
};


nvrhi::TextureHandle CreateTarget (nvrhi::IDevice* Device, nvrhi::Format Format, const float* Clear, const char* Name)
{
	const bool bDepth = Format == nvrhi::Format::D32;
	nvrhi::TextureDesc desc;
	desc.setWidth(kWidth)
		.setHeight(kHeight)
		.setFormat(Format)
		.setIsRenderTarget(true)
		.setIsTypeless(bDepth)
		.setInitialState(bDepth ? nvrhi::ResourceStates::DepthWrite : nvrhi::ResourceStates::RenderTarget)
		.setDebugName(Name);
	// The clear value the targets are cleared with, as the engine creates its targets, so D3D12 sees fast clears.
	desc.setClearValue(
		bDepth ? nvrhi::Color(Clear[0], 0.0f, 0.0f, 0.0f) : nvrhi::Color(Clear[0], Clear[1], Clear[2], Clear[3]));
	return Device->createTexture(desc);
}

STargets CreateTargets (nvrhi::IDevice* Device, const char* Prefix)
{
	auto name = [&] (const char* What) { return std::string(Prefix) + What; };
	STargets t;
	t.Depth = CreateTarget(Device, nvrhi::Format::D32, &kClearDepth, name("Depth").c_str());
	t.Color = CreateTarget(Device, nvrhi::Format::RGBA16_FLOAT, kClearColor, name("Color").c_str());
	t.Motion = CreateTarget(Device, nvrhi::Format::RG16_FLOAT, kClearMotion, name("Motion").c_str());
	t.ViewZ = CreateTarget(Device, nvrhi::Format::R32_FLOAT, kClearViewZ, name("ViewZ").c_str());
	t.Output = CreateTarget(Device, nvrhi::Format::RGBA8_UNORM, kClearOutput, name("Output").c_str());
	t.Atlas = CreateTarget(Device, nvrhi::Format::D32, &kClearDepth, name("Atlas").c_str());
	t.Ui = CreateTarget(Device, nvrhi::Format::RGBA8_UNORM, kClearUi, name("Ui").c_str());
	return t;
}


// A target's bytes after a step: copied to a staging texture where the step ends, read back after execution.
struct SCapture
{
	std::string Label;
	nvrhi::StagingTextureHandle Staging;
	uint32 BytesPerPixel = 0u;
	std::vector<uint8_t> Bytes;   // tight rows
};


class CCaptures
{
public:
	// One step's targets, moved to CopySource through the barriers and copied out, as FrameCapture copies a source (the
	// next step moves them on).
	void Record (
		nvrhi::IDevice* Device,
		nvrhi::ICommandList* CommandList,
		CPortBarriers& Barriers,
		const char* Step,
		std::initializer_list<std::pair<const char*, nvrhi::ITexture*>> Targets)
	{
		for (const std::pair<const char*, nvrhi::ITexture*>& target : Targets)
		{
			Barriers.Transition(target.second, nvrhi::ResourceStates::CopySource);
		}
		Barriers.Flush(CommandList);
		for (const std::pair<const char*, nvrhi::ITexture*>& target : Targets)
		{
			SCapture capture;
			capture.Label = std::string(Step) + "/" + target.first;
			capture.BytesPerPixel = nvrhi::getFormatInfo(target.second->getDesc().format).bytesPerBlock;
			capture.Staging = Device->createStagingTexture(target.second->getDesc(), nvrhi::CpuAccessMode::Read);
			CommandList->copyTexture(capture.Staging, nvrhi::TextureSlice(), target.second, nvrhi::TextureSlice());
			Captures.push_back(std::move(capture));
		}
	}

	bool Read (nvrhi::IDevice* Device)
	{
		for (SCapture& capture : Captures)
		{
			size_t rowPitch = 0u;
			const uint8_t* mapped = static_cast<const uint8_t*>(Device->mapStagingTexture(
				capture.Staging, nvrhi::TextureSlice(), nvrhi::CpuAccessMode::Read, &rowPitch));
			if (!mapped)
			{
				return false;
			}
			const size_t rowBytes = size_t(kWidth) * capture.BytesPerPixel;
			capture.Bytes.resize(rowBytes * kHeight);
			for (uint32 y = 0u; y < kHeight; ++y)
			{
				std::memcpy(capture.Bytes.data() + y * rowBytes, mapped + y * rowPitch, rowBytes);
			}
			Device->unmapStagingTexture(capture.Staging);
			capture.Staging = nullptr;
		}
		return true;
	}

	const SCapture* Find (const std::string& Label) const
	{
		for (const SCapture& capture : Captures)
		{
			if (capture.Label == Label)
			{
				return &capture;
			}
		}
		return nullptr;
	}

	std::vector<SCapture> Captures;
};


void CaptureShading (
	nvrhi::IDevice* Device,
	nvrhi::ICommandList* CommandList,
	CPortBarriers& Barriers,
	CCaptures& Captures,
	const char* Step,
	const STargets& t)
{
	Captures.Record(
		Device, CommandList, Barriers, Step,
		{
			{ "Color", t.Color.Get() },
			{ "Motion", t.Motion.Get() },
			{ "ViewZ", t.ViewZ.Get() },
			{ "Depth", t.Depth.Get() }
		});
}

void CaptureAll (
	nvrhi::IDevice* Device,
	nvrhi::ICommandList* CommandList,
	CPortBarriers& Barriers,
	CCaptures& Captures,
	const char* Step,
	const STargets& t)
{
	Captures.Record(
		Device, CommandList, Barriers, Step,
		{
			{ "Color", t.Color.Get() },
			{ "Motion", t.Motion.Get() },
			{ "ViewZ", t.ViewZ.Get() },
			{ "Depth", t.Depth.Get() },
			{ "Output", t.Output.Get() },
			{ "Atlas", t.Atlas.Get() },
			{ "Ui", t.Ui.Get() }
		});
}

// Every target where the clears need it.
void PrepareClears (nvrhi::ICommandList* CommandList, CPortBarriers& Barriers, const STargets& t)
{
	constexpr nvrhi::ResourceStates rt = nvrhi::ResourceStates::RenderTarget;
	constexpr nvrhi::ResourceStates depth = nvrhi::ResourceStates::DepthWrite;
	Barriers.Prepare(
		CommandList,
		{
			{ t.Color.Get(), rt },
			{ t.Motion.Get(), rt },
			{ t.ViewZ.Get(), rt },
			{ t.Output.Get(), rt },
			{ t.Ui.Get(), rt },
			{ t.Depth.Get(), depth },
			{ t.Atlas.Get(), depth }
		});
}

// The shading passes' targets: the three colour targets, and the depth in the state the passes leave it in.
void PrepareShading (
	nvrhi::ICommandList* CommandList,
	CPortBarriers& Barriers,
	const STargets& t,
	nvrhi::ResourceStates DepthState)
{
	constexpr nvrhi::ResourceStates rt = nvrhi::ResourceStates::RenderTarget;
	Barriers.Prepare(
		CommandList,
		{ { t.Color.Get(), rt }, { t.Motion.Get(), rt }, { t.ViewZ.Get(), rt }, { t.Depth.Get(), DepthState } });
}

// Pixels that differ between two captures of one size, optionally only inside or outside a rectangle.
enum class ERegion
{
	All,
	Inside,
	Outside,
};

uint32 CountDifferentPixels (const SCapture& A, const SCapture& B, ERegion Region = ERegion::All)
{
	if (A.Bytes.size() != B.Bytes.size() || A.BytesPerPixel != B.BytesPerPixel)
	{
		return kWidth * kHeight;
	}
	uint32 differ = 0u;
	for (uint32 y = 0u; y < kHeight; ++y)
	{
		for (uint32 x = 0u; x < kWidth; ++x)
		{
			const bool bInside = LONG(x) >= kScissorLeft && LONG(x) < kScissorRight && LONG(y) >= kScissorTop
				&& LONG(y) < kScissorBottom;
			if ((Region == ERegion::Inside && !bInside) || (Region == ERegion::Outside && bInside))
			{
				continue;
			}
			const size_t offset = (size_t(y) * kWidth + x) * A.BytesPerPixel;
			differ += std::memcmp(A.Bytes.data() + offset, B.Bytes.data() + offset, A.BytesPerPixel) != 0 ? 1u : 0u;
		}
	}
	return differ;
}

// ---- Recording -------------------------------------------------------------------------------------


struct SMesh
{
	nvrhi::BufferHandle Vertices;
	nvrhi::BufferHandle Indices;
};


// The constants both paths read: b1 and b2 are written once into the list's volatile buffers, before the first pass.
// b1's second tag is the material texture's absolute heap index.
void WriteConstants (nvrhi::ICommandList* CommandList, const SPortBindings& Bindings, uint32 MaterialIndex)
{
	const SPortFrameConstants frame = { { 1.25f, 0.75f, 1.5f, 0.875f }, { 11u, MaterialIndex, 13u, 14u } };
	const SPortPassConstants pass = { { 0.0625f, -0.125f, 0.25f, 0.1875f }, { 21u, 22u, 23u, 24u } };
	CommandList->writeBuffer(Bindings.FrameConstants, &frame, sizeof(frame));
	CommandList->writeBuffer(Bindings.GraphicsPassConstants, &pass, sizeof(pass));
}

uint32 FloatBits (float Value)
{
	uint32 bits;
	std::memcpy(&bits, &Value, sizeof(bits));
	return bits;
}


// Today's recording, natively inside an nvrhi command list as the W6 native graphics adapter recorded it until W8: the
// barriers put the targets in their states, a native island records exactly what the passes record today, then
// clearState.
struct SNativePath
{
	ID3D12GraphicsCommandList* List = nullptr;
	ID3D12DescriptorHeap* SrvHeap = nullptr;
	ID3D12RootSignature* RootSignature = nullptr;
	D3D12_GPU_VIRTUAL_ADDRESS FrameConstants = 0u;
	D3D12_GPU_VIRTUAL_ADDRESS PassConstants = 0u;
	D3D12_GPU_VIRTUAL_ADDRESS SceneTlas = 0u;
	D3D12_VERTEX_BUFFER_VIEW VertexBuffer = {};
	D3D12_INDEX_BUFFER_VIEW IndexBuffer = {};
	ComPtr<ID3D12DescriptorHeap> RtvHeap;   // CCpuDescriptorHeap's RTVs and DSVs on the native resources
	ComPtr<ID3D12DescriptorHeap> DsvHeap;
	UINT RtvStride = 0u;
	UINT DsvStride = 0u;

	D3D12_CPU_DESCRIPTOR_HANDLE Rtv (uint32 Index) const
	{
		D3D12_CPU_DESCRIPTOR_HANDLE handle = RtvHeap->GetCPUDescriptorHandleForHeapStart();
		handle.ptr += SIZE_T(Index) * RtvStride;
		return handle;
	}

	D3D12_CPU_DESCRIPTOR_HANDLE Dsv (uint32 Index) const
	{
		D3D12_CPU_DESCRIPTOR_HANDLE handle = DsvHeap->GetCPUDescriptorHandleForHeapStart();
		handle.ptr += SIZE_T(Index) * DsvStride;
		return handle;
	}

	// BindGraphicsRoot (Pipelines.cpp:531-547) followed by PushGraphicsPassConstants: the bindless heap, the graphics
	// root signature, b1, b2 and t0.
	void BindGraphicsRoot () const
	{
		ID3D12DescriptorHeap* heaps[] = { SrvHeap };
		List->SetDescriptorHeaps(1, heaps);
		List->SetGraphicsRootSignature(RootSignature);
		List->SetGraphicsRootConstantBufferView(1, FrameConstants);
		List->SetGraphicsRootConstantBufferView(2, PassConstants);
		List->SetGraphicsRootShaderResourceView(3, SceneTlas);
		const uint32 zero[16] = {};
		List->SetGraphicsRoot32BitConstants(0, 16, zero, 0);
	}

	// RasterPreview.cpp:187-194, 222-223 and RasterShadows.cpp:140-144: per draw four root constants, the buffers, the draw.
	void DrawMesh (const SMeshDraws& Draws, uint32 ViewIndex) const
	{
		for (const SMeshDraw& draw : Draws)
		{
			const uint32 constants[4] = { FloatBits(draw.Tag), 0u, ViewIndex, 0u };
			List->SetGraphicsRoot32BitConstants(0, 4, constants, 0);
			List->IASetVertexBuffers(0, 1, &VertexBuffer);
			List->IASetIndexBuffer(&IndexBuffer);
			List->DrawIndexedInstanced(draw.IndexCount, 1, draw.IndexOffset, INT(draw.VertexOffset), 0);
		}
	}

	void SetViewport (const D3D12_VIEWPORT& Viewport, const D3D12_RECT& Scissor) const
	{
		List->RSSetViewports(1, &Viewport);
		List->RSSetScissorRects(1, &Scissor);
	}
};


constexpr D3D12_VIEWPORT kTodayFullViewport = { 0.0f, 0.0f, float(kWidth), float(kHeight), 0.0f, 1.0f };
constexpr D3D12_RECT kTodayFullScissor = { 0, 0, LONG(kWidth), LONG(kHeight) };
constexpr D3D12_VIEWPORT kTodayFaceViewport = {
	float(kFaceX), float(kFaceY), float(kFaceSize), float(kFaceSize), 0.0f, 1.0f
};
constexpr D3D12_RECT kTodaySmallScissor = { kScissorLeft, kScissorTop, kScissorRight, kScissorBottom };

// RasterShadows.cpp:119-121: the face's scissor from its viewport.
D3D12_RECT MakeTodayScissor (const D3D12_VIEWPORT& Viewport)
{
	return {
		static_cast<LONG>(Viewport.TopLeftX), static_cast<LONG>(Viewport.TopLeftY),
		static_cast<LONG>(Viewport.TopLeftX + Viewport.Width), static_cast<LONG>(Viewport.TopLeftY + Viewport.Height)
	};
}

// What nvrhi records for a viewport given with addViewportAndScissorRect and scissorEnable set: the viewport in
// min/max form converted back, and Rect(viewport) as the scissor (d3d12-graphics.cpp:615-655, nvrhi.h:137-143).
bool SameViewport (const D3D12_VIEWPORT& Today, const D3D12_RECT& TodayScissor, const nvrhi::Viewport& Port)
{
	const nvrhi::Rect scissor(Port);
	return Port.minX == Today.TopLeftX && Port.minY == Today.TopLeftY && Port.maxX - Port.minX == Today.Width
		&& Port.maxY - Port.minY == Today.Height && Port.minZ == Today.MinDepth && Port.maxZ == Today.MaxDepth
		&& LONG(scissor.minX) == TodayScissor.left && LONG(scissor.minY) == TodayScissor.top
		&& LONG(scissor.maxX) == TodayScissor.right && LONG(scissor.maxY) == TodayScissor.bottom;
}

const nvrhi::Viewport kPortFullViewport { float(kWidth), float(kHeight) };
const nvrhi::Viewport kPortFaceViewport {
	float(kFaceX), float(kFaceX + kFaceSize), float(kFaceY), float(kFaceY + kFaceSize), 0.0f, 1.0f
};
const nvrhi::Rect kPortSmallScissor { int(kScissorLeft), int(kScissorRight), int(kScissorTop), int(kScissorBottom) };


// The nvrhi recording the engine does since W8: one GraphicsState per pass, per draw the b0 shadow, the buffers with
// every field set (R6), setGraphicsState and the whole 64-byte push (Context.SetGraphicsState, Port-Brief.md 2.8),
// then the draw.
struct SPortPath
{
	nvrhi::ICommandList* CommandList = nullptr;
	const SPortBindings* Bindings = nullptr;
	SMesh Mesh;

	nvrhi::GraphicsState MakeState (
		nvrhi::IGraphicsPipeline* Pipeline,
		nvrhi::IFramebuffer* Framebuffer,
		const nvrhi::ViewportState& Viewport) const
	{
		nvrhi::GraphicsState state;
		state.setPipeline(Pipeline).setFramebuffer(Framebuffer).setViewport(Viewport);
		state.bindings = { Bindings->GraphicsSet, Bindings->Table };
		return state;
	}

	void DrawMesh (nvrhi::GraphicsState& State, const SMeshDraws& Draws, uint32 ViewIndex) const
	{
		State.vertexBuffers = { nvrhi::VertexBufferBinding().setBuffer(Mesh.Vertices).setSlot(0u).setOffset(0u) };
		State.setIndexBuffer(
			nvrhi::IndexBufferBinding().setBuffer(Mesh.Indices).setFormat(nvrhi::Format::R32_UINT).setOffset(0u));
		for (const SMeshDraw& draw : Draws)
		{
			uint32 shadow[16] = {};
			shadow[0] = FloatBits(draw.Tag);
			shadow[2] = ViewIndex;
			CommandList->setGraphicsState(State);
			CommandList->setPushConstants(shadow, sizeof(shadow));
			CommandList->drawIndexed(nvrhi::DrawArguments()
				.setVertexCount(draw.IndexCount)
				.setStartIndexLocation(draw.IndexOffset)
				.setStartVertexLocation(draw.VertexOffset));
		}
	}

	void DrawTriangle (nvrhi::GraphicsState& State) const
	{
		const uint32 shadow[16] = {};
		CommandList->setGraphicsState(State);
		CommandList->setPushConstants(shadow, sizeof(shadow));
		CommandList->draw(nvrhi::DrawArguments().setVertexCount(3u));
	}
};


struct SPortFramebuffers
{
	nvrhi::FramebufferHandle Depth;
	nvrhi::FramebufferHandle Shade;
	nvrhi::FramebufferHandle Output;
	nvrhi::FramebufferHandle Atlas;
	nvrhi::FramebufferHandle Ui;
};


SPortFramebuffers CreateFramebuffers (nvrhi::IDevice* Device, const STargets& t)
{
	SPortFramebuffers fb;
	fb.Depth = Device->createFramebuffer(nvrhi::FramebufferDesc().setDepthAttachment(t.Depth));
	fb.Shade = Device->createFramebuffer(nvrhi::FramebufferDesc()
		.addColorAttachment(t.Color)
		.addColorAttachment(t.Motion)
		.addColorAttachment(t.ViewZ)
		.setDepthAttachment(t.Depth));
	fb.Output = Device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(t.Output));
	fb.Atlas = Device->createFramebuffer(nvrhi::FramebufferDesc().setDepthAttachment(t.Atlas));
	fb.Ui = Device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(t.Ui));
	return fb;
}

void ClearTargetsPort (nvrhi::ICommandList* CommandList, const STargets& t)
{
	auto color = [] (const float* Value) { return nvrhi::Color(Value[0], Value[1], Value[2], Value[3]); };
	CommandList->clearDepthStencilTexture(t.Depth, nvrhi::AllSubresources, true, kClearDepth, false, 0u);
	CommandList->clearTextureFloat(t.Color, nvrhi::AllSubresources, color(kClearColor));
	CommandList->clearTextureFloat(t.Motion, nvrhi::AllSubresources, color(kClearMotion));
	CommandList->clearTextureFloat(t.ViewZ, nvrhi::AllSubresources, color(kClearViewZ));
	CommandList->clearTextureFloat(t.Output, nvrhi::AllSubresources, color(kClearOutput));
	CommandList->clearDepthStencilTexture(t.Atlas, nvrhi::AllSubresources, true, kClearDepth, false, 0u);
	CommandList->clearTextureFloat(t.Ui, nvrhi::AllSubresources, color(kClearUi));
}
}


void CheckPsoEquivalence (SPortContext& Context, CReport& Report)
{
	nvrhi::IDevice* device = Context.Device;
	const SPortBindings& bindings = Context.Bindings;
	constexpr nvrhi::ResourceStates kRenderTarget = nvrhi::ResourceStates::RenderTarget;
	constexpr nvrhi::ResourceStates kDepthWrite = nvrhi::ResourceStates::DepthWrite;
	// The depth under the shading passes: RasterPreview.cpp:226's state with legacy barriers, the port's (Q1, N6).
	const nvrhi::ResourceStates shadingDepth = Context.bEnhancedBarriers
		? nvrhi::ResourceStates::DepthWrite
		: nvrhi::ResourceStates::DepthRead | nvrhi::ResourceStates::ShaderResource;
	Report.Info(
		"PSO check: automatic barriers off, the engine's states replayed; depth under the shading passes in %s",
		Context.bEnhancedBarriers
			? "DepthWrite (enhanced barriers)"
			: "DepthRead | ShaderResource with a writable DSV (legacy barriers)");

	// Today's viewports and scissors against what addViewportAndScissorRect gives nvrhi (R7): the passes' full-target
	// viewport and a shadow face in min/max form.
	const bool bViewportsSame = SameViewport(kTodayFullViewport, kTodayFullScissor, kPortFullViewport)
		&& SameViewport(kTodayFaceViewport, MakeTodayScissor(kTodayFaceViewport), kPortFaceViewport);
	Report.Check(
		bViewportsSame,
		"PSO check: today's viewport and scissor equal what addViewportAndScissorRect gives nvrhi, "
		"for the full target (%ux%u) and a shadow face at (%u, %u) of %u",
		kWidth, kHeight, kFaceX, kFaceY, kFaceSize);

	// The programs, both PSO kinds of every shape, and the negative controls' pipelines.
	ComPtr<ID3D12RootSignature> rootSignature = CreateEngineRootSignature(Context.NativeDevice, true);
	if (!rootSignature)
	{
		Report.Check(false, "PSO check: the engine's graphics root signature created");
		return;
	}
	std::vector<SShape> shapes = MakeShapes();
	std::vector<ComPtr<ID3D12PipelineState>> todayPipelines(Shape_Count);
	std::vector<nvrhi::GraphicsPipelineHandle> portPipelines(Shape_Count);
	nvrhi::GraphicsPipelineHandle defaultRasterPipeline, targetZeroBlendPipeline, noScissorPipeline;
	auto noAdjust = [] (nvrhi::GraphicsPipelineDesc&) {};
	for (uint32 s = 0u; s < Shape_Count; ++s)
	{
		SShape& shape = shapes[s];
		std::vector<uint8_t> vs, ps;
		if (!CompilePortShader(Context, L"PortRaster.hlsl", shape.VertexEntry, L"vs_6_6", vs, Report)
			|| !CompilePortShader(Context, L"PortRaster.hlsl", shape.PixelEntry, L"ps_6_6", ps, Report))
		{
			return;
		}
		todayPipelines[s] = CreateTodayGraphicsPipeline(Context.NativeDevice, rootSignature.Get(), shape.Today, vs, ps);
		nvrhi::ShaderHandle vsHandle =
			device->createShader(nvrhi::ShaderDesc().setShaderType(nvrhi::ShaderType::Vertex), vs.data(), vs.size());
		nvrhi::ShaderHandle psHandle =
			device->createShader(nvrhi::ShaderDesc().setShaderType(nvrhi::ShaderType::Pixel), ps.data(), ps.size());
		portPipelines[s] =
			CreatePortPipeline(device, shape.Port, vsHandle, psHandle, bindings.PipelineLayouts, noAdjust);
		if (!todayPipelines[s] || !portPipelines[s])
		{
			Report.Check(false, "PSO check: %s: today's PSO and the translated nvrhi pipeline created", shape.Name);
			return;
		}
		if (s == Shape_Depth)
		{
			// R2: nvrhi's default raster state, back-face culling without depth clip.
			defaultRasterPipeline = CreatePortPipeline(
				device, shape.Port, vsHandle, psHandle, bindings.PipelineLayouts, [] (nvrhi::GraphicsPipelineDesc& Desc)
			{
				Desc.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Back;
				Desc.renderState.rasterState.depthClipEnable = false;
			});
		}
		else if (s == Shape_Blend)
		{
			// R4: the blend described for target 0 only; nvrhi's IndependentBlendEnable leaves 1-7 at its defaults.
			targetZeroBlendPipeline = CreatePortPipeline(
				device, shape.Port, vsHandle, psHandle, bindings.PipelineLayouts, [] (nvrhi::GraphicsPipelineDesc& Desc)
			{
				for (uint32 i = 1u; i < nvrhi::c_MaxRenderTargets; ++i)
				{
					Desc.renderState.blendState.targets[i] = nvrhi::BlendState::RenderTarget();
				}
			});
		}
		else if (s == Shape_Final)
		{
			// R7: nvrhi's default scissorEnable = false.
			noScissorPipeline = CreatePortPipeline(
				device, shape.Port, vsHandle, psHandle, bindings.PipelineLayouts,
				[] (nvrhi::GraphicsPipelineDesc& Desc) { Desc.renderState.rasterState.scissorEnable = false; });
		}
	}
	if (!defaultRasterPipeline || !targetZeroBlendPipeline || !noScissorPipeline)
	{
		Report.Check(false, "PSO check: the negative controls' pipelines created");
		return;
	}

	// The mesh, uploaded once: vertex and index buffers flagged for their use (R6). And the material texture the shading
	// pass samples: typeless RGBA8 with its mip chain and an sRGB view, as TextureManager.cpp creates base colours.
	std::vector<SPortVertex> vertices;
	std::vector<uint32> indices;
	BuildMesh(vertices, indices);
	SMesh mesh;
	nvrhi::TextureHandle material;
	{
		nvrhi::BufferDesc desc;
		desc.byteSize = vertices.size() * sizeof(SPortVertex);
		desc.isVertexBuffer = true;
		desc.debugName = "PortVertices";
		desc.initialState = nvrhi::ResourceStates::VertexBuffer;
		desc.keepInitialState = true;
		mesh.Vertices = device->createBuffer(desc);
		desc.byteSize = indices.size() * sizeof(uint32);
		desc.isVertexBuffer = false;
		desc.isIndexBuffer = true;
		desc.debugName = "PortIndices";
		desc.initialState = nvrhi::ResourceStates::IndexBuffer;
		mesh.Indices = device->createBuffer(desc);
		nvrhi::TextureDesc materialDesc;
		materialDesc.setWidth(kMaterialSize)
			.setHeight(kMaterialSize)
			.setMipLevels(kMaterialMips)
			.setFormat(nvrhi::Format::RGBA8_UNORM)
			.setIsTypeless(true)
			.setInitialState(nvrhi::ResourceStates::ShaderResource)
			.setKeepInitialState(true)
			.setDebugName("PsoMaterial");
		material = device->createTexture(materialDesc);
		if (!mesh.Vertices || !mesh.Indices || !material)
		{
			Report.Check(false, "PSO check: the mesh and the material texture created");
			return;
		}
		nvrhi::CommandListHandle upload = device->createCommandList();
		upload->open();
		upload->writeBuffer(mesh.Vertices, vertices.data(), vertices.size() * sizeof(SPortVertex));
		upload->writeBuffer(mesh.Indices, indices.data(), indices.size() * sizeof(uint32));
		for (uint32 mip = 0u; mip < kMaterialMips; ++mip)
		{
			const uint32 size = kMaterialSize >> mip;
			std::vector<uint8_t> texels(size_t(size) * size * 4u);
			FillRandom(texels, 0x5EED1u + mip);
			upload->writeTexture(material, 0u, mip, texels.data(), size_t(size) * 4u, 0u);
		}
		upload->close();
		device->executeCommandList(upload);
		device->waitForIdle();
	}
	device->writeDescriptorTable(
		bindings.Table, nvrhi::BindingSetItem::Texture_SRV(PortSlot_PsoTexture, material, nvrhi::Format::SRGBA8_UNORM));
	const uint32 materialIndex = bindings.TableBase + PortSlot_PsoTexture;

	// The shading steps in recording order (RasterPreview.cpp:254-301), then (c') at the engine's output widths.
	const EShape shadingOrder[4] = { Shape_Opaque, Shape_Sky, Shape_Blend, Shape_BlendEngine };
	const char* shadingSteps[4] = { "b", "d", "c", "c2" };

	// ---- Today's path ----
	const STargets today = CreateTargets(device, "PsoToday");
	CCaptures todayCaptures;
	{
		SNativePath native;
		native.SrvHeap = Context.D3D12Device->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::ShaderResourceView)
			->getShaderVisibleHeap();
		native.RootSignature = rootSignature.Get();
		native.SceneTlas = Context.SceneTlas->getDeviceAddress();
		native.VertexBuffer.BufferLocation = mesh.Vertices->getGpuVirtualAddress();
		native.VertexBuffer.SizeInBytes = UINT(vertices.size() * sizeof(SPortVertex));
		native.VertexBuffer.StrideInBytes = kVertexStride;
		native.IndexBuffer.BufferLocation = mesh.Indices->getGpuVirtualAddress();
		native.IndexBuffer.SizeInBytes = UINT(indices.size() * sizeof(uint32));
		native.IndexBuffer.Format = DXGI_FORMAT_R32_UINT;

		// RTVs: Color 0, Motion 1, ViewZ 2, Output 3, Ui 4. DSVs: Depth 0, Atlas 1. As Device.cpp creates them.
		D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		heapDesc.NumDescriptors = 5u;
		Context.NativeDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&native.RtvHeap));
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
		heapDesc.NumDescriptors = 2u;
		Context.NativeDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&native.DsvHeap));
		native.RtvStride = Context.NativeDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
		native.DsvStride = Context.NativeDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
		const std::pair<nvrhi::ITexture*, DXGI_FORMAT> rtvs[5] = {
			{ today.Color, DXGI_FORMAT_R16G16B16A16_FLOAT },
			{ today.Motion, DXGI_FORMAT_R16G16_FLOAT },
			{ today.ViewZ, DXGI_FORMAT_R32_FLOAT },
			{ today.Output, DXGI_FORMAT_R8G8B8A8_UNORM },
			{ today.Ui, DXGI_FORMAT_R8G8B8A8_UNORM }
		};
		for (uint32 i = 0u; i < 5u; ++i)
		{
			D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
			rtv.Format = rtvs[i].second;
			rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
			Context.NativeDevice->CreateRenderTargetView(
				rtvs[i].first->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource), &rtv, native.Rtv(i));
		}
		nvrhi::ITexture* dsvs[2] = { today.Depth, today.Atlas };
		for (uint32 i = 0u; i < 2u; ++i)
		{
			D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
			dsv.Format = DXGI_FORMAT_D32_FLOAT;
			dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
			Context.NativeDevice->CreateDepthStencilView(
				dsvs[i]->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource), &dsv, native.Dsv(i));
		}

		nvrhi::CommandListHandle commandList = device->createCommandList();
		commandList->open();
		commandList->setEnableAutomaticBarriers(false);
		WriteConstants(commandList, bindings, materialIndex);
		nvrhi::d3d12::ICommandList* d3d12List =
			commandList->getNativeObject(nvrhi::ObjectTypes::Nvrhi_D3D12_CommandList);
		native.List = commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList);
		if (!d3d12List || !native.List)
		{
			commandList->close();
			Report.Check(false, "PSO check: the frame list's native objects");
			return;
		}
		// b1 and b2 as the W6 native graphics adapter bound them until W8: the volatile versions nvrhi wrote (N14).
		native.FrameConstants = d3d12List->getBufferGpuVA(bindings.FrameConstants);
		native.PassConstants = d3d12List->getBufferGpuVA(bindings.GraphicsPassConstants);
		CPortBarriers barriers;
		const D3D12_CPU_DESCRIPTOR_HANDLE shadeRtvs[3] = { native.Rtv(0), native.Rtv(1), native.Rtv(2) };
		const D3D12_CPU_DESCRIPTOR_HANDLE depthDsv = native.Dsv(0);
		const D3D12_CPU_DESCRIPTOR_HANDLE atlasDsv = native.Dsv(1);
		const D3D12_CPU_DESCRIPTOR_HANDLE outputRtv = native.Rtv(3);
		const D3D12_CPU_DESCRIPTOR_HANDLE uiRtv = native.Rtv(4);
		ID3D12GraphicsCommandList* cmd = native.List;

		PrepareClears(commandList, barriers, today);
		cmd->ClearDepthStencilView(depthDsv, D3D12_CLEAR_FLAG_DEPTH, kClearDepth, 0, 0, nullptr);
		cmd->ClearRenderTargetView(native.Rtv(0), kClearColor, 0, nullptr);
		cmd->ClearRenderTargetView(native.Rtv(1), kClearMotion, 0, nullptr);
		cmd->ClearRenderTargetView(native.Rtv(2), kClearViewZ, 0, nullptr);
		cmd->ClearRenderTargetView(outputRtv, kClearOutput, 0, nullptr);
		cmd->ClearDepthStencilView(atlasDsv, D3D12_CLEAR_FLAG_DEPTH, kClearDepth, 0, 0, nullptr);
		cmd->ClearRenderTargetView(uiRtv, kClearUi, 0, nullptr);
		commandList->clearState();
		CaptureAll(device, commandList, barriers, todayCaptures, "cleared", today);

		// (a) The depth prepass (RasterPreview.cpp:196-227).
		barriers.Prepare(commandList, { { today.Depth.Get(), kDepthWrite } });
		cmd->OMSetRenderTargets(0, nullptr, FALSE, &depthDsv);
		native.SetViewport(kTodayFullViewport, kTodayFullScissor);
		cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		native.BindGraphicsRoot();
		cmd->SetPipelineState(todayPipelines[Shape_Depth].Get());
		native.DrawMesh(kDraws, 0u);
		commandList->clearState();
		todayCaptures.Record(device, commandList, barriers, "a", { { "Depth", today.Depth.Get() } });

		// (b) The opaque pass against the prepass depth, then (d) the sky and (c) the blend pass (RasterPreview.cpp:254-301),
		// then (c'); each followed by its captures.
		for (uint32 i = 0u; i < 4u; ++i)
		{
			PrepareShading(commandList, barriers, today, shadingDepth);
			cmd->OMSetRenderTargets(3, shadeRtvs, FALSE, &depthDsv);
			native.SetViewport(kTodayFullViewport, kTodayFullScissor);
			cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			native.BindGraphicsRoot();
			cmd->SetPipelineState(todayPipelines[shadingOrder[i]].Get());
			if (shadingOrder[i] == Shape_Sky)
			{
				cmd->DrawInstanced(3, 1, 0, 0);
			}
			else
			{
				native.DrawMesh(ShadingDraws(shadingOrder[i]), 0u);
			}
			commandList->clearState();
			CaptureShading(device, commandList, barriers, todayCaptures, shadingSteps[i], today);
		}

		// (e) The final pass into its output (PostProcess.cpp:879-961).
		barriers.Prepare(commandList, { { today.Output.Get(), kRenderTarget } });
		native.BindGraphicsRoot();
		cmd->OMSetRenderTargets(1, &outputRtv, FALSE, nullptr);
		native.SetViewport(kTodayFullViewport, kTodayFullScissor);
		cmd->SetPipelineState(todayPipelines[Shape_Final].Get());
		cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		cmd->DrawInstanced(3, 1, 0, 0);
		commandList->clearState();
		todayCaptures.Record(device, commandList, barriers, "e", { { "Output", today.Output.Get() } });

		// (f) Two shadow views into the atlas (RasterShadows.cpp:295-330): the whole map, then a face with its scissor.
		barriers.Prepare(commandList, { { today.Atlas.Get(), kDepthWrite } });
		native.BindGraphicsRoot();
		cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		cmd->OMSetRenderTargets(0, nullptr, FALSE, &atlasDsv);
		native.SetViewport(kTodayFullViewport, kTodayFullScissor);
		cmd->SetPipelineState(todayPipelines[Shape_Shadow].Get());
		native.DrawMesh(kDraws, 0u);
		native.SetViewport(kTodayFaceViewport, MakeTodayScissor(kTodayFaceViewport));
		cmd->SetPipelineState(todayPipelines[Shape_Shadow].Get());
		native.DrawMesh(kDraws, 1u);
		commandList->clearState();
		todayCaptures.Record(device, commandList, barriers, "f", { { "Atlas", today.Atlas.Get() } });

		// The ImGui case: a scissor smaller than the viewport.
		barriers.Prepare(commandList, { { today.Ui.Get(), kRenderTarget } });
		native.BindGraphicsRoot();
		cmd->OMSetRenderTargets(1, &uiRtv, FALSE, nullptr);
		native.SetViewport(kTodayFullViewport, kTodaySmallScissor);
		cmd->SetPipelineState(todayPipelines[Shape_Final].Get());
		cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		cmd->DrawInstanced(3, 1, 0, 0);
		commandList->clearState();
		todayCaptures.Record(device, commandList, barriers, "scissor", { { "Ui", today.Ui.Get() } });

		commandList->close();
		device->executeCommandList(commandList);
		device->waitForIdle();
	}

	// ---- The port's path, and the negative controls' ----
	const STargets port = CreateTargets(device, "PsoPort");
	const STargets negative = CreateTargets(device, "PsoNegative");
	const SPortFramebuffers portFb = CreateFramebuffers(device, port);
	const SPortFramebuffers negativeFb = CreateFramebuffers(device, negative);
	CCaptures portCaptures;
	{
		nvrhi::CommandListHandle commandList = device->createCommandList();
		commandList->open();
		commandList->setEnableAutomaticBarriers(false);
		WriteConstants(commandList, bindings, materialIndex);
		CPortBarriers barriers;
		SPortPath path;
		path.CommandList = commandList;
		path.Bindings = &bindings;
		path.Mesh = mesh;
		const nvrhi::ViewportState fullViewport = nvrhi::ViewportState().addViewportAndScissorRect(kPortFullViewport);
		const nvrhi::ViewportState faceViewport = nvrhi::ViewportState().addViewportAndScissorRect(kPortFaceViewport);
		const nvrhi::ViewportState smallScissor =
			nvrhi::ViewportState().addViewport(kPortFullViewport).addScissorRect(kPortSmallScissor);

		PrepareClears(commandList, barriers, port);
		ClearTargetsPort(commandList, port);
		CaptureAll(device, commandList, barriers, portCaptures, "cleared", port);

		barriers.Prepare(commandList, { { port.Depth.Get(), kDepthWrite } });
		nvrhi::GraphicsState depthState = path.MakeState(portPipelines[Shape_Depth], portFb.Depth, fullViewport);
		path.DrawMesh(depthState, kDraws, 0u);
		portCaptures.Record(device, commandList, barriers, "a", { { "Depth", port.Depth.Get() } });

		for (uint32 i = 0u; i < 4u; ++i)
		{
			PrepareShading(commandList, barriers, port, shadingDepth);
			nvrhi::GraphicsState state = path.MakeState(portPipelines[shadingOrder[i]], portFb.Shade, fullViewport);
			if (shadingOrder[i] == Shape_Sky)
			{
				path.DrawTriangle(state);
			}
			else
			{
				path.DrawMesh(state, ShadingDraws(shadingOrder[i]), 0u);
			}
			CaptureShading(device, commandList, barriers, portCaptures, shadingSteps[i], port);
		}

		barriers.Prepare(commandList, { { port.Output.Get(), kRenderTarget } });
		nvrhi::GraphicsState finalState = path.MakeState(portPipelines[Shape_Final], portFb.Output, fullViewport);
		path.DrawTriangle(finalState);
		portCaptures.Record(device, commandList, barriers, "e", { { "Output", port.Output.Get() } });

		barriers.Prepare(commandList, { { port.Atlas.Get(), kDepthWrite } });
		nvrhi::GraphicsState sunState = path.MakeState(portPipelines[Shape_Shadow], portFb.Atlas, fullViewport);
		path.DrawMesh(sunState, kDraws, 0u);
		nvrhi::GraphicsState faceState = path.MakeState(portPipelines[Shape_Shadow], portFb.Atlas, faceViewport);
		path.DrawMesh(faceState, kDraws, 1u);
		portCaptures.Record(device, commandList, barriers, "f", { { "Atlas", port.Atlas.Get() } });

		barriers.Prepare(commandList, { { port.Ui.Get(), kRenderTarget } });
		nvrhi::GraphicsState uiState = path.MakeState(portPipelines[Shape_Final], portFb.Ui, smallScissor);
		path.DrawTriangle(uiState);
		portCaptures.Record(device, commandList, barriers, "scissor", { { "Ui", port.Ui.Get() } });

		// Negative controls, each into the negative targets: R2 on the depth prepass; R4 on the blend pass, after the
		// opaque pass and the sky as above; R7 on the scissored draw.
		PrepareClears(commandList, barriers, negative);
		ClearTargetsPort(commandList, negative);
		nvrhi::GraphicsState r2State = path.MakeState(defaultRasterPipeline, negativeFb.Depth, fullViewport);
		path.DrawMesh(r2State, kDraws, 0u);
		portCaptures.Record(device, commandList, barriers, "R2", { { "Depth", negative.Depth.Get() } });
		barriers.Prepare(commandList, { { negative.Depth.Get(), kDepthWrite } });
		commandList->clearDepthStencilTexture(negative.Depth, nvrhi::AllSubresources, true, kClearDepth, false, 0u);
		nvrhi::GraphicsState chainState = path.MakeState(portPipelines[Shape_Depth], negativeFb.Depth, fullViewport);
		path.DrawMesh(chainState, kDraws, 0u);
		PrepareShading(commandList, barriers, negative, shadingDepth);
		nvrhi::IGraphicsPipeline* chain[3] = {
			portPipelines[Shape_Opaque], portPipelines[Shape_Sky], targetZeroBlendPipeline
		};
		for (uint32 i = 0u; i < 3u; ++i)
		{
			nvrhi::GraphicsState state = path.MakeState(chain[i], negativeFb.Shade, fullViewport);
			if (i == 1u)
			{
				path.DrawTriangle(state);
			}
			else
			{
				path.DrawMesh(state, i == 2u ? kBlendDraws : kDraws, 0u);
			}
		}
		CaptureShading(device, commandList, barriers, portCaptures, "R4", negative);
		barriers.Prepare(commandList, { { negative.Ui.Get(), kRenderTarget } });
		nvrhi::GraphicsState r7State = path.MakeState(noScissorPipeline, negativeFb.Ui, smallScissor);
		path.DrawTriangle(r7State);
		portCaptures.Record(device, commandList, barriers, "R7", { { "Ui", negative.Ui.Get() } });

		commandList->close();
		device->executeCommandList(commandList);
		device->waitForIdle();
	}

	if (!todayCaptures.Read(device) || !portCaptures.Read(device))
	{
		Report.Check(false, "PSO check: captures read back");
		return;
	}

	// Every capture of both paths exists, or the comparisons below would compare nothing.
	for (const SCapture& capture : todayCaptures.Captures)
	{
		if (capture.Label.rfind("cleared/", 0) != 0 && !portCaptures.Find(capture.Label))
		{
			Report.Check(false, "PSO check: the port's path captured %s", capture.Label.c_str());
			return;
		}
	}
	for (const char* label : { "R2/Depth", "R4/Color", "R4/Motion", "R4/ViewZ", "R7/Ui" })
	{
		if (!portCaptures.Find(label))
		{
			Report.Check(false, "PSO check: the negative controls captured %s", label);
			return;
		}
	}

	// Each step: every target bit for bit, and how many of today's pixels the step changed, against the same target
	// after the step before it (or as cleared), so the comparison is not over untouched pixels. A shading step must
	// change its colour targets and leave the depth alone. The cleared step compares ClearRenderTargetView and
	// ClearDepthStencilView with clearTextureFloat and clearDepthStencilTexture.
	auto compareStep =
		[&] (const char* Step, const char* Previous, const char* Title, std::initializer_list<const char*> Targets)
	{
		std::string text = std::string("PSO ") + Title + ":";
		bool bSame = true;
		for (const char* target : Targets)
		{
			const SCapture* a = todayCaptures.Find(std::string(Step) + "/" + target);
			const SCapture* b = portCaptures.Find(std::string(Step) + "/" + target);
			const SCapture* before = Previous ? todayCaptures.Find(std::string(Previous) + "/" + target) : nullptr;
			if (Previous && !before)
			{
				before = todayCaptures.Find(std::string("cleared/") + target);
			}
			if (!a || !b || (Previous && !before))
			{
				bSame = false;
				continue;
			}
			const uint32 differ = CountDifferentPixels(*a, *b);
			char part[96];
			if (Previous)
			{
				const bool bDepthUnderShading = std::strcmp(target, "Depth") == 0 && std::strcmp(Step, "a") != 0;
				const uint32 changed = CountDifferentPixels(*a, *before);
				bSame = bSame && differ == 0u && (bDepthUnderShading ? changed == 0u : changed > 0u);
				std::snprintf(part, sizeof(part), " %s %u differ (%u changed)", target, differ, changed);
			}
			else
			{
				bSame = bSame && differ == 0u;
				std::snprintf(part, sizeof(part), " %s %u differ", target, differ);
			}
			text += part;
		}
		Report.Check(bSame, "%s, of %u pixels", text.c_str(), kWidth * kHeight);
	};
	compareStep(
		"cleared", nullptr, "cleared targets", { "Color", "Motion", "ViewZ", "Output", "Atlas", "Ui", "Depth" });
	compareStep("a", "cleared", shapes[Shape_Depth].Name, { "Depth" });
	compareStep("b", "a", shapes[Shape_Opaque].Name, { "Color", "Motion", "ViewZ", "Depth" });
	compareStep("d", "b", shapes[Shape_Sky].Name, { "Color", "Motion", "ViewZ", "Depth" });
	compareStep("c", "d", shapes[Shape_Blend].Name, { "Color", "Motion", "ViewZ", "Depth" });
	compareStep("e", "cleared", shapes[Shape_Final].Name, { "Output" });
	compareStep("f", "cleared", shapes[Shape_Shadow].Name, { "Atlas" });

	// (c'): Color, whose alpha the shader writes, is judged like the other steps. Motion and ViewZ blend with a source
	// alpha the engine's output widths leave undefined, so they are only reported: how many pixels the two PSOs disagree
	// on, and how many each changed (none would mean the undefined alpha came out as 0, every covered pixel as 1).
	{
		const SCapture* todayColor = todayCaptures.Find("c2/Color");
		const uint32 colorDiffer = CountDifferentPixels(*todayColor, *portCaptures.Find("c2/Color"));
		const uint32 colorChanged = CountDifferentPixels(*todayColor, *todayCaptures.Find("c/Color"));
		Report.Check(
			colorDiffer == 0u && colorChanged > 0u, "PSO %s: Color %u differ (%u changed), of %u pixels",
			shapes[Shape_BlendEngine].Name, colorDiffer, colorChanged, kWidth * kHeight);
		for (const char* target : { "Motion", "ViewZ" })
		{
			const SCapture* todayTarget = todayCaptures.Find(std::string("c2/") + target);
			const SCapture* portTarget = portCaptures.Find(std::string("c2/") + target);
			const SCapture* before = todayCaptures.Find(std::string("c/") + target);
			const SCapture* portBefore = portCaptures.Find(std::string("c/") + target);
			Report.Info(
				"PSO (c') %s, blended with an undefined source alpha (not judged): %u of %u pixels differ between today's PSO "
				"and nvrhi's; today's changed %u, nvrhi's %u",
				target, CountDifferentPixels(*todayTarget, *portTarget), kWidth * kHeight,
				CountDifferentPixels(*todayTarget, *before), CountDifferentPixels(*portTarget, *portBefore));
		}
	}

	// Depth must stay what the prepass left through every shading step: (b), (d), (c) and (c') test without writing.
	const SCapture* prepass = todayCaptures.Find("a/Depth");
	uint32 depthWrites = 0u;
	for (const char* step : { "b", "d", "c", "c2" })
	{
		depthWrites += CountDifferentPixels(*prepass, *todayCaptures.Find(std::string(step) + "/Depth"));
		depthWrites += CountDifferentPixels(*prepass, *portCaptures.Find(std::string(step) + "/Depth"));
	}
	Report.Check(
		depthWrites == 0u,
		"PSO depth tested, not written: (b), (d), (c) and (c') leave the prepass depth unchanged on both paths (%u pixels changed)",
		depthWrites);

	// The scissor smaller than the viewport: identical, every pixel inside drawn, none outside.
	const SCapture* todayUi = todayCaptures.Find("scissor/Ui");
	const SCapture* portUi = portCaptures.Find("scissor/Ui");
	const SCapture* clearedUi = todayCaptures.Find("cleared/Ui");
	const uint32 scissorPixels = uint32((kScissorRight - kScissorLeft) * (kScissorBottom - kScissorTop));
	const uint32 uiDiffer = CountDifferentPixels(*todayUi, *portUi);
	const uint32 portInside = CountDifferentPixels(*portUi, *clearedUi, ERegion::Inside);
	const uint32 portOutside = CountDifferentPixels(*portUi, *clearedUi, ERegion::Outside);
	const uint32 todayOutside = CountDifferentPixels(*todayUi, *clearedUi, ERegion::Outside);
	Report.Check(
		uiDiffer == 0u && portInside == scissorPixels && portOutside == 0u && todayOutside == 0u,
		"PSO scissor smaller than the viewport, kept by nvrhi with scissorEnable: %u pixels differ; %u of %u inside drawn, %u outside "
		"(today: %u outside)",
		uiDiffer, portInside, scissorPixels, portOutside, todayOutside);

	// The negative controls: each must differ from today's result.
	const uint32 r2 = CountDifferentPixels(*prepass, *portCaptures.Find("R2/Depth"));
	Report.Check(
		r2 > 0u,
		"PSO negative control R2: nvrhi's default raster state (back faces culled, no depth clip) on (a) changes %u depth pixels",
		r2);
	const uint32 r4Color = CountDifferentPixels(*todayCaptures.Find("c/Color"), *portCaptures.Find("R4/Color"));
	const uint32 r4Motion = CountDifferentPixels(*todayCaptures.Find("c/Motion"), *portCaptures.Find("R4/Motion"));
	const uint32 r4ViewZ = CountDifferentPixels(*todayCaptures.Find("c/ViewZ"), *portCaptures.Find("R4/ViewZ"));
	Report.Check(
		r4Color == 0u && r4Motion > 0u && r4ViewZ > 0u,
		"PSO negative control R4: the blend described for target 0 only, on (c): Color %u, Motion %u, ViewZ %u pixels differ",
		r4Color, r4Motion, r4ViewZ);
	const uint32 r7Outside = CountDifferentPixels(*portCaptures.Find("R7/Ui"), *clearedUi, ERegion::Outside);
	const uint32 r7Differ = CountDifferentPixels(*todayUi, *portCaptures.Find("R7/Ui"));
	Report.Check(
		r7Outside > 0u && r7Differ == r7Outside,
		"PSO negative control R7: scissorEnable false draws %u pixels outside the scissor (%u differ from today)",
		r7Outside, r7Differ);
	device->runGarbageCollection();
}
}
