// Headless builds compile no ImGui (Premake/common.lua links it only outside them), so this file is empty there, as
// ImGuiLayer.cpp's body is.
#if !defined(FRT_HEADLESS)

#include "UI/ImGuiRenderer.h"

#include <algorithm>
#include <cstring>

#include "Asserts.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/Device.h"


// What the program's input layout, the uploads and the index format read (imgui.h:3327, 3367-3372, which
// UI/ImGuiConfig.h leaves as they are), and the invalid id ToSlot and ToTextureId keep free (imgui.h:351-352).
static_assert(sizeof(ImDrawVert) == 20u, "ImDrawVert is the program's 20-byte vertex");
static_assert(
	offsetof(ImDrawVert, pos) == 0u && offsetof(ImDrawVert, uv) == 8u && offsetof(ImDrawVert, col) == 16u,
	"ImDrawVert's position, uv and colour are the program's POSITION, TEXCOORD and COLOR at 0, 8 and 16");
static_assert(sizeof(ImDrawIdx) == 2u, "ImDrawIdx is 16-bit: the index buffer is R16_UINT");
static_assert(ImTextureID_Invalid == 0u, "ImGui's invalid texture id is 0: an id is a bindless slot + 1");


namespace frt::ui
{
namespace
{
// The draw callbacks RegisterCallbacks gives ImGui's platform IO. The reset callback is never called: Render compares a
// command's callback with it and sets the render state up again, as ImGui's DX12 backend compared with its own (ImGui's
// obsolete ImDrawCallback_ResetRenderState becomes it when a draw list records it, imgui_draw.cpp:540-543). The two
// sampler callbacks are called as any user callback is and write the selector of the render state Render publishes:
// each body differs from the other two, so identical-code folding never merges them and the editor's nearest callback
// cannot run as another.
void DrawCallbackResetRenderState (const ImDrawList*, const ImDrawCmd*) {}

void DrawCallbackSetSamplerLinear (const ImDrawList*, const ImDrawCmd*)
{
	if (SImGuiRenderState* state = static_cast<SImGuiRenderState*>(ImGui::GetPlatformIO().Renderer_RenderState))
	{
		state->Sampler = SImGuiRenderState::SamplerLinear;
	}
}

void DrawCallbackSetSamplerNearest (const ImDrawList*, const ImDrawCmd*)
{
	if (SImGuiRenderState* state = static_cast<SImGuiRenderState*>(ImGui::GetPlatformIO().Renderer_RenderState))
	{
		state->Sampler = SImGuiRenderState::SamplerPoint;
	}
}
}


CImGuiRenderer::~CImGuiRenderer ()
{
	// Shutdown or Release ran: the textures and buffers went through CDevice's fence-keyed queue, never released here
	// while a frame in flight may still read them.
	frt_assert(!Device);
}

void CImGuiRenderer::Init (
	graphics::rhi::CDevice& InDevice,
	graphics::rhi::CPipelineLibrary& InPipelines,
	nvrhi::Format TargetFormat)
{
	frt_assert(!Device);
	ImGuiIO& io = ImGui::GetIO();
	// No other renderer backend: ImGui would hand both its draw data and texture requests.
	frt_assert(io.BackendRendererName == nullptr && io.BackendRendererUserData == nullptr);
	Device = &InDevice;
	Pipelines = &InPipelines;

	// Compiled at once (CPipelineLibrary::CreateGraphics); a compile or creation failure leaves the program without a
	// pipeline, so Render serves the texture requests and draws nothing, and a hot reload may build it later.
	Program = InPipelines.CreateGraphics("ImGui", MakePipelineDesc(TargetFormat));
	// One buffer of each serves every frame in flight: each frame's upload is a batch transition to CopyDest, which
	// orders its copy after the frames before on the one queue, and the copy reads a chunk of the frame list's upload
	// pool that nvrhi reuses only once that frame's submission retired.
	VertexBuffer = InDevice.CreateBuffer(MakeVertexBufferDesc(InitialVertexCapacity));
	VertexCapacity = InitialVertexCapacity;
	IndexBuffer = InDevice.CreateBuffer(MakeIndexBufferDesc(InitialIndexCapacity));
	IndexCapacity = InitialIndexCapacity;

	// The renderer keeps its state itself: io.BackendRendererUserData stays null, as ImGui's shutdown asserts it, so
	// that CRenderer's fallback after ImGui::DestroyContext meets no ImGui assertion.
	io.BackendRendererName = "CImGuiRenderer";
	io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures;
	RegisterCallbacks(ImGui::GetPlatformIO());
}

void CImGuiRenderer::Render (graphics::CRenderContext& Context, nvrhi::IFramebuffer* Target, ImDrawData& DrawData)
{
	frt_assert(Device && Target);
	// Minimised (a windowed engine renders on with a 0 x 0 client, which the Win32 backend makes ImGui's display): no
	// projection, viewport or request, as ImGui's DX12 backend returns (its lines 305-307); the requests wait for a
	// frame that draws.
	if (DrawData.DisplaySize.x <= 0.0f || DrawData.DisplaySize.y <= 0.0f)
	{
		return;
	}

	// Every texture request first, in the list's order, before the geometry, as ImGui's DX12 backend serves them
	// (its lines 311-314).
	if (DrawData.Textures)
	{
		for (ImTextureData* texture : *DrawData.Textures)
		{
			if (texture->Status != ImTextureStatus_OK)
			{
				UpdateTexture(Context, *texture);
			}
		}
	}

	nvrhi::IGraphicsPipeline* pipeline = Pipelines->GetGraphics(Program);
	if (!pipeline || DrawData.TotalVtxCount <= 0)
	{
		return;
	}
	// The framebuffer's formats are the pipeline's: nvrhi's validation drops a mismatched state set in Debug only
	// (validation-commandlist.cpp:638-649), and Development would bind the pair.
	[[maybe_unused]] const nvrhi::FramebufferInfo& targetInfo = Target->getFramebufferInfo();
	frt_assert(targetInfo == pipeline->getFramebufferInfo());
	UploadGeometry(Context, DrawData);

	nvrhi::GraphicsState state {};
	SImGuiRenderState renderState;
	SetupRenderState(Context, pipeline, Target, DrawData, state, renderState);
	// The viewport of ImGui's DX12 backend, in its floats (its lines 259-265), and one scissor per command beside it.
	const nvrhi::Viewport viewport(
		DrawData.DisplaySize.x * DrawData.FramebufferScale.x, DrawData.DisplaySize.y * DrawData.FramebufferScale.y);
	const uint32 slotCapacity = Device->GetBindless().GetCapacity();

	ImGuiPlatformIO& platformIo = ImGui::GetPlatformIO();
	platformIo.Renderer_RenderState = &renderState;
	// The draw lists share the two buffers, so each list's commands are offset by the lists before it.
	uint32 globalIdx = 0u;
	uint32 globalVtx = 0u;
	for (const ImDrawList* list : DrawData.CmdLists)
	{
		for (const ImDrawCmd& command : list->CmdBuffer)
		{
			if (command.UserCallback)
			{
				if (command.UserCallback == DrawCallbackResetRenderState)
				{
					SetupRenderState(Context, pipeline, Target, DrawData, state, renderState);
				}
				else
				{
					command.UserCallback(list, &command);
				}
				continue;
			}

			const std::optional<nvrhi::Rect> scissor =
				MakeScissor(command.ClipRect, DrawData.DisplayPos, DrawData.FramebufferScale);
			if (!scissor)
			{
				continue;
			}
			// An id is a slot + 1. ImGui's invalid id, 0, names no texture (one not created yet: ImGui asserts that a
			// draw of its own textures never has it); it is never drawn, as no slot it could name holds a Texture2D.
			const uint32 slot = ToSlot(command.GetTexID());
			if (slot >= slotCapacity)
			{
				frt_assert(slot < slotCapacity);
				continue;
			}
			// The command's own scissor beside the one viewport (R7): never the viewport as the scissor.
			state.viewport = nvrhi::ViewportState().addViewport(viewport).addScissorRect(*scissor);
			const uint32 textureAndSampler[2] = { slot, renderState.Sampler };
			Context.SetGraphicsRootConstants(textureAndSampler, 2u, 4u);
			// Its flush finds nothing pending, nvrhi records only what changed since its last state set (the scissor,
			// or nothing), and b0 is pushed whole.
			Context.SetGraphicsState(state);
			Context.CommandList->drawIndexed(
				MakeDrawArguments(command.ElemCount, command.IdxOffset, command.VtxOffset, globalIdx, globalVtx));
		}
		globalIdx += static_cast<uint32>(list->IdxBuffer.Size);
		globalVtx += static_cast<uint32>(list->VtxBuffer.Size);
	}
	platformIo.Renderer_RenderState = nullptr;
}

void CImGuiRenderer::Shutdown ()
{
	frt_assert(Device);
	ImGuiPlatformIO& platformIo = ImGui::GetPlatformIO();
	// Destroyed, as the shutdown of ImGui's DX12 backend left them: ImGui makes a texture that still holds its pixels
	// WantCreate again (imgui.h:3736), harmless before DestroyContext.
	for (ImTextureData* texture : platformIo.Textures)
	{
		if (IsOwnRecord(texture->BackendUserData))
		{
			texture->SetTexID(ImTextureID_Invalid);
			texture->BackendUserData = nullptr;
			texture->SetStatus(ImTextureStatus_Destroyed);
		}
	}
	ImGuiIO& io = ImGui::GetIO();
	io.BackendRendererName = nullptr;
	io.BackendFlags &= ~(ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures);
	UnregisterCallbacks(platformIo);
	Release();
}

void CImGuiRenderer::Release ()
{
	if (!Device)
	{
		return;
	}
	// Each texture's slot and object, and both buffers, retire with the fence of the frame being recorded.
	for (std::unique_ptr<STextureRecord>& record : Textures)
	{
		Device->Destroy(record->Texture);
	}
	Textures.clear();
	if (VertexBuffer.IsValid())
	{
		Device->Destroy(VertexBuffer);
	}
	if (IndexBuffer.IsValid())
	{
		Device->Destroy(IndexBuffer);
	}
	VertexCapacity = 0u;
	IndexCapacity = 0u;
	Vertices = {};
	Indices = {};
	Program = graphics::rhi::InvalidPipelineHandle;
	Pipelines = nullptr;
	Device = nullptr;
}

graphics::rhi::SGraphicsPipelineDesc CImGuiRenderer::MakePipelineDesc (nvrhi::Format TargetFormat)
{
	// One vertex buffer of ImDrawVerts: nvrhi gives buffer 0 the first attribute's stride (d3d12-shader.cpp:278-283),
	// which the vertex buffer view takes (d3d12-graphics.cpp:405).
	constexpr uint32 stride = static_cast<uint32>(sizeof(ImDrawVert));
	const auto attribute = [] (const char* Name, nvrhi::Format Format, size_t Offset)
	{
		return nvrhi::VertexAttributeDesc()
			.setName(Name)
			.setFormat(Format)
			.setArraySize(1u)
			.setBufferIndex(0u)
			.setOffset(static_cast<uint32>(Offset))
			.setElementStride(stride)
			.setIsInstanced(false);
	};
	// UI/ImGui.hlsl's pair, as the final pass names its own (PostProcess.cpp). Against the PSO of ImGui's DX12 backend:
	// the same three elements, the blend (SrcAlpha, InvSrcAlpha, Add; One, InvSrcAlpha, Add) on all eight targets,
	// which nvrhi's forced IndependentBlendEnable makes its one description over one target; solid, nothing culled,
	// FrontCCW false, depth clip, the scissor test on (the translation's, which passes each clip rectangle through); no
	// depth.
	graphics::rhi::SGraphicsPipelineDesc desc;
	desc.VertexShader = graphics::MakeShaderDesc("UI/ImGui.hlsl", "VSMain", "vs_6_6");
	desc.PixelShader = graphics::MakeShaderDesc("UI/ImGui.hlsl", "PSMain", "ps_6_6");
	desc.VertexAttributes = {
		attribute("POSITION", nvrhi::Format::RG32_FLOAT, offsetof(ImDrawVert, pos)),
		attribute("TEXCOORD", nvrhi::Format::RG32_FLOAT, offsetof(ImDrawVert, uv)),
		attribute("COLOR", nvrhi::Format::RGBA8_UNORM, offsetof(ImDrawVert, col)),
	};
	desc.RenderTargetFormats[0] = TargetFormat;
	desc.RenderTargetCount = 1u;
	desc.DepthFormat = nvrhi::Format::UNKNOWN;
	desc.bDepthTest = false;
	desc.bDepthWrite = false;
	desc.CullMode = nvrhi::RasterCullMode::None;
	desc.bAlphaBlend = true;
	return desc;
}

SImGuiDrawConstants CImGuiRenderer::MakeDrawConstants (const ImVec2& DisplayPos, const ImVec2& DisplaySize)
{
	// The float expressions of ImGui's DX12 backend (its lines 244-256), in its order: the scale is m00 and m11 of its
	// matrix, the translation m30 and m31.
	const float left = DisplayPos.x;
	const float right = DisplayPos.x + DisplaySize.x;
	const float top = DisplayPos.y;
	const float bottom = DisplayPos.y + DisplaySize.y;
	SImGuiDrawConstants constants;
	constants.Scale[0] = 2.0f / (right - left);
	constants.Scale[1] = 2.0f / (top - bottom);
	constants.Translate[0] = (right + left) / (left - right);
	constants.Translate[1] = (top + bottom) / (bottom - top);
	return constants;
}

std::optional<nvrhi::Rect> CImGuiRenderer::MakeScissor (
	const ImVec4& ClipRect,
	const ImVec2& DisplayPos,
	const ImVec2& FramebufferScale)
{
	// As ImGui's DX12 backend clips (its lines 425-432): the clip rectangle in framebuffer pixels, skipped when empty,
	// each coordinate truncated as its (LONG) casts truncate. nvrhi's Rect takes minX, maxX, minY, maxY (nvrhi.h:136),
	// and passes it on as it is under the scissor test (d3d12-graphics.cpp:633-639).
	const ImVec2 clipMin(
		(ClipRect.x - DisplayPos.x) * FramebufferScale.x, (ClipRect.y - DisplayPos.y) * FramebufferScale.y);
	const ImVec2 clipMax(
		(ClipRect.z - DisplayPos.x) * FramebufferScale.x, (ClipRect.w - DisplayPos.y) * FramebufferScale.y);
	if (clipMax.x <= clipMin.x || clipMax.y <= clipMin.y)
	{
		return std::nullopt;
	}
	return nvrhi::Rect(
		static_cast<int>(clipMin.x), static_cast<int>(clipMax.x), static_cast<int>(clipMin.y),
		static_cast<int>(clipMax.y));
}

nvrhi::DrawArguments CImGuiRenderer::MakeDrawArguments (
	uint32 ElemCount,
	uint32 IdxOffset,
	uint32 VtxOffset,
	uint32 GlobalIdx,
	uint32 GlobalVtx)
{
	// nvrhi records DrawIndexedInstanced(vertexCount, instanceCount, startIndexLocation, startVertexLocation,
	// startInstanceLocation) (d3d12-graphics.cpp:569-574): the call of ImGui's DX12 backend (its line 438).
	return nvrhi::DrawArguments()
		.setVertexCount(ElemCount)
		.setInstanceCount(1u)
		.setStartIndexLocation(IdxOffset + GlobalIdx)
		.setStartVertexLocation(VtxOffset + GlobalVtx)
		.setStartInstanceLocation(0u);
}

ImTextureID CImGuiRenderer::ToTextureId (uint32 Slot)
{
	return static_cast<ImTextureID>(Slot) + 1u;
}

uint32 CImGuiRenderer::ToSlot (ImTextureID Id)
{
	if (Id == ImTextureID_Invalid || Id > static_cast<ImTextureID>(graphics::rhi::InvalidDescriptorIndex))
	{
		return graphics::rhi::InvalidDescriptorIndex;
	}
	return static_cast<uint32>(Id - 1u);
}

uint32 CImGuiRenderer::GrowCapacity (uint32 Capacity, uint32 Needed)
{
	if (Needed <= Capacity)
	{
		return Capacity;
	}
	const uint64 doubled = static_cast<uint64>(Capacity) * 2u;
	return static_cast<uint32>((std::min<uint64>)((std::max<uint64>)(Needed, doubled), 0xFFFFFFFFull));
}

nvrhi::TextureDesc CImGuiRenderer::MakeTextureDesc (uint32 Width, uint32 Height)
{
	// The texture of ImGui's DX12 backend (its lines 480-501): in GPU memory, created where the first upload writes it,
	// in COPY_DEST. CDevice::CreateTexture writes its SRV into a bindless slot, the backend's R8G8B8A8_UNORM Texture2D
	// view of every mip.
	nvrhi::TextureDesc desc;
	desc.setWidth(Width)
		.setHeight(Height)
		.setFormat(nvrhi::Format::RGBA8_UNORM)
		.setDimension(nvrhi::TextureDimension::Texture2D)
		.setMipLevels(1u)
		.setArraySize(1u)
		.setSampleCount(1u)
		.setIsRenderTarget(false)
		.setIsUAV(false)
		.setInitialState(nvrhi::ResourceStates::CopyDest)
		.setKeepInitialState(false)
		.setDebugName("ImGuiTexture");
	desc.isShaderResource = true;
	return desc;
}

nvrhi::BufferDesc CImGuiRenderer::MakeVertexBufferDesc (uint32 VertexCount)
{
	// In GPU memory, as the scene's vertex buffers are (GpuScene.cpp), where ImGui's DX12 backend drew from an upload
	// heap.
	nvrhi::BufferDesc desc;
	desc.setByteSize(static_cast<uint64>(VertexCount) * sizeof(ImDrawVert))
		.setIsVertexBuffer(true)
		.setCpuAccess(nvrhi::CpuAccessMode::None)
		.setKeepInitialState(false)
		.setDebugName("ImGuiVertices");
	return desc;
}

nvrhi::BufferDesc CImGuiRenderer::MakeIndexBufferDesc (uint32 IndexCount)
{
	nvrhi::BufferDesc desc;
	desc.setByteSize(static_cast<uint64>(IndexCount) * sizeof(ImDrawIdx))
		.setIsIndexBuffer(true)
		.setCpuAccess(nvrhi::CpuAccessMode::None)
		.setKeepInitialState(false)
		.setDebugName("ImGuiIndices");
	return desc;
}

void CImGuiRenderer::RegisterCallbacks (ImGuiPlatformIO& PlatformIo)
{
	PlatformIo.DrawCallback_ResetRenderState = DrawCallbackResetRenderState;
	PlatformIo.DrawCallback_SetSamplerLinear = DrawCallbackSetSamplerLinear;
	PlatformIo.DrawCallback_SetSamplerNearest = DrawCallbackSetSamplerNearest;
}

void CImGuiRenderer::UnregisterCallbacks (ImGuiPlatformIO& PlatformIo)
{
	PlatformIo.DrawCallback_ResetRenderState = nullptr;
	PlatformIo.DrawCallback_SetSamplerLinear = nullptr;
	PlatformIo.DrawCallback_SetSamplerNearest = nullptr;
}

void CImGuiRenderer::UpdateTexture (graphics::CRenderContext& Context, ImTextureData& Texture)
{
	if (Texture.Status == ImTextureStatus_WantCreate)
	{
		frt_assert(Texture.TexID == ImTextureID_Invalid && Texture.BackendUserData == nullptr);
		frt_assert(Texture.Format == ImTextureFormat_RGBA32);
		// Its bindless slot is taken here, where ImGui's DX12 backend took it, in the frame's first draw of the UI:
		// after the views' textures, so every slot keeps the number it had. One heap object per record, as
		// BackendUserData points at it and must not move when the list grows.
		std::unique_ptr<STextureRecord> record = std::make_unique<STextureRecord>();
		record->Texture = Device->CreateTexture(
			MakeTextureDesc(static_cast<uint32>(Texture.Width), static_cast<uint32>(Texture.Height)));
		Texture.SetTexID(ToTextureId(record->Texture.Srv));
		Texture.BackendUserData = record.get();
		Textures.push_back(std::move(record));
		// On to the upload, as for an update.
	}

	if (Texture.Status == ImTextureStatus_WantCreate || Texture.Status == ImTextureStatus_WantUpdates)
	{
		STextureRecord* record = static_cast<STextureRecord*>(Texture.BackendUserData);
		if (!record || !IsOwnRecord(record))
		{
			frt_assert(record && IsOwnRecord(record));
			return;
		}
		// The whole texture, which ImGui keeps in Pixels, as nvrhi's writeTexture writes whole subresources: ImGui
		// writes only regions never used before (imgui.h:3678), so every texel is the one ImGui's DX12 backend
		// uploaded. Its rows are tight, Width x 4 bytes (GetPitch). A new texture is in CopyDest already, so the
		// upload's first transition records nothing, as the backend left out its first barrier; every upload ends in
		// PixelShaderResource, where the UI samples it.
		const void* pixels = Texture.GetPixels();
		Device->UploadTexture(
			Context.CommandList, record->Texture, &pixels, 1u, nvrhi::ResourceStates::PixelShaderResource);
		Texture.SetStatus(ImTextureStatus_OK);
	}

	// Destroyed once unused for as many frames as can be in flight, as ImGui's DX12 backend destroys them (its lines
	// 646-647).
	if (Texture.Status == ImTextureStatus_WantDestroy
		&& Texture.UnusedFrames >= static_cast<int>(graphics::rhi::MaxFramesInFlight))
	{
		DestroyTexture(Texture);
	}
}

void CImGuiRenderer::DestroyTexture (ImTextureData& Texture)
{
	const auto record = std::find_if(
		Textures.begin(), Textures.end(),
		[&Texture] (const std::unique_ptr<STextureRecord>& Record) { return Record.get() == Texture.BackendUserData; });
	if (record != Textures.end())
	{
		// The slot and the texture retire with the fence of the frame being recorded.
		Device->Destroy((*record)->Texture);
		Textures.erase(record);
	}
	// ImGui asserts that both are cleared when a texture is Destroyed (imgui_draw.cpp:2878).
	Texture.SetTexID(ImTextureID_Invalid);
	Texture.BackendUserData = nullptr;
	Texture.SetStatus(ImTextureStatus_Destroyed);
}

bool CImGuiRenderer::IsOwnRecord (const void* BackendUserData) const
{
	return BackendUserData
		&& std::any_of(
			Textures.begin(), Textures.end(), [BackendUserData] (const std::unique_ptr<STextureRecord>& Record)
	{
		return Record.get() == BackendUserData;
	});
}

void CImGuiRenderer::UploadGeometry (graphics::CRenderContext& Context, const ImDrawData& DrawData)
{
	// Render returns before it for a frame without vertices, which uploads and draws nothing.
	frt_assert(DrawData.TotalVtxCount > 0);
	const uint32 vertexCount = static_cast<uint32>(DrawData.TotalVtxCount);
	const uint32 indexCount = static_cast<uint32>(DrawData.TotalIdxCount);
	// A buffer the frame exceeds grows first. Its Destroy is fence-keyed, which also keeps the new buffer from taking
	// an address nvrhi's state cache compares within the frame list (d3d12-graphics.cpp:319-320).
	if (vertexCount > VertexCapacity)
	{
		Device->Destroy(VertexBuffer);
		VertexCapacity = GrowCapacity(VertexCapacity, vertexCount);
		VertexBuffer = Device->CreateBuffer(MakeVertexBufferDesc(VertexCapacity));
	}
	if (indexCount > IndexCapacity)
	{
		Device->Destroy(IndexBuffer);
		IndexCapacity = GrowCapacity(IndexCapacity, indexCount);
		IndexBuffer = Device->CreateBuffer(MakeIndexBufferDesc(IndexCapacity));
	}

	// The draw lists in list order, as ImGui's DX12 backend filled its upload heaps (its lines 376-382).
	Vertices.resize(vertexCount);
	Indices.resize(indexCount);
	size_t vertexAt = 0u;
	size_t indexAt = 0u;
	for (const ImDrawList* list : DrawData.CmdLists)
	{
		const size_t listVertices = static_cast<size_t>(list->VtxBuffer.Size);
		const size_t listIndices = static_cast<size_t>(list->IdxBuffer.Size);
		if (listVertices > 0u)
		{
			std::memcpy(Vertices.data() + vertexAt, list->VtxBuffer.Data, listVertices * sizeof(ImDrawVert));
			vertexAt += listVertices;
		}
		if (listIndices > 0u)
		{
			std::memcpy(Indices.data() + indexAt, list->IdxBuffer.Data, listIndices * sizeof(ImDrawIdx));
			indexAt += listIndices;
		}
	}
	frt_assert(vertexAt == vertexCount && indexAt == indexCount);

	// Each buffer through CDevice::UploadBuffer on its own, the vertices first: a batch transition to CopyDest, nvrhi's
	// copy from the frame list's upload pool, a batch transition to the state the draws read it in, each flushed alone.
	Device->UploadBuffer(
		Context.CommandList, VertexBuffer, Vertices.data(), static_cast<uint64>(vertexCount) * sizeof(ImDrawVert), 0u,
		nvrhi::ResourceStates::VertexBuffer);
	Device->UploadBuffer(
		Context.CommandList, IndexBuffer, Indices.data(), static_cast<uint64>(indexCount) * sizeof(ImDrawIdx), 0u,
		nvrhi::ResourceStates::IndexBuffer);
}

void CImGuiRenderer::SetupRenderState (
	graphics::CRenderContext& Context,
	nvrhi::IGraphicsPipeline* Pipeline,
	nvrhi::IFramebuffer* Target,
	const ImDrawData& DrawData,
	nvrhi::GraphicsState& State,
	SImGuiRenderState& RenderState) const
{
	// The projection in b0's first four DWORDs and the sampler linear, as the setup of ImGui's DX12 backend set its 16
	// constants and its linear pipeline (its lines 238-287); each command sets DWORDs 4 and 5 before its state set.
	const SImGuiDrawConstants constants = MakeDrawConstants(DrawData.DisplayPos, DrawData.DisplaySize);
	uint32 projection[4] = {};
	std::memcpy(projection, &constants, sizeof(projection));
	Context.SetGraphicsRootConstants(projection, 4u, 0u);
	RenderState.Sampler = SImGuiRenderState::SamplerLinear;

	// Value-initialized, as the index buffer binding's format and offset have no initializer and nvrhi compares them
	// (R6); the 16-bit indices are R16_UINT, never the scene's R32_UINT.
	State = nvrhi::GraphicsState {};
	State.setPipeline(Pipeline).setFramebuffer(Target);
	State.vertexBuffers = { nvrhi::VertexBufferBinding().setBuffer(VertexBuffer.Buffer).setSlot(0u).setOffset(0u) };
	State.setIndexBuffer(
		nvrhi::IndexBufferBinding().setBuffer(IndexBuffer.Buffer).setFormat(nvrhi::Format::R16_UINT).setOffset(0u));
}
}

#endif   // !FRT_HEADLESS
