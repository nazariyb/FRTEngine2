#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

#include <nvrhi/nvrhi.h>

#include "imgui.h"

#include "Core.h"
#include "CoreTypes.h"
#include "Graphics/Render/RHI/GlobalBindings.h"
#include "Graphics/Render/RHI/GpuResources.h"
#include "Graphics/Render/RHI/Pipelines.h"


namespace frt::graphics
{
class CRenderContext;
}


namespace frt::graphics::rhi
{
class CDevice;
}


namespace frt::ui
{
// UI/ImGui.hlsl's b0 (g_Draw), the first 6 of the graphics b0 shadow's 16 DWORDs: the projection of ImGui's display
// rectangle into clip space as a scale and a translation per axis, the four entries of the projection matrix of ImGui's
// DX12 backend that a vertex at z 0 reaches, then the bindless slot of the command's texture and the sampler selector.
// The backend's 16-DWORD matrix cannot share b0's 16 with the slot and the selector (brief 4.11, Q14). The remaining
// 10 DWORDs keep what the frame's last graphics pass left: the shader reads none of them.
struct SImGuiDrawConstants
{
	float Scale[2] = {};
	float Translate[2] = {};
	uint32 Texture = 0u;   // the texture's bindless slot: its ImGui id less one (CImGuiRenderer::ToSlot)
	uint32 Sampler = 0u;   // SImGuiRenderState::SamplerLinear or SamplerPoint
};


static_assert(sizeof(SImGuiDrawConstants) == 24u, "UI/ImGui.hlsl's g_Draw is 6 DWORDs");
static_assert(
	offsetof(SImGuiDrawConstants, Scale) == 0u && offsetof(SImGuiDrawConstants, Translate) == 8u,
	"UI/ImGui.hlsl's g_Draw: Scale at 0, Translate at 8");
static_assert(
	offsetof(SImGuiDrawConstants, Texture) == 16u && offsetof(SImGuiDrawConstants, Sampler) == 20u,
	"UI/ImGui.hlsl's g_Draw: Texture at 16, Sampler at 20");
static_assert(
	sizeof(SImGuiDrawConstants) <= graphics::rhi::CGlobalBindings::PushConstantBytes,
	"UI/ImGui.hlsl's g_Draw must fit in b0's push constants");


// What CImGuiRenderer::Render publishes in ImGuiPlatformIO::Renderer_RenderState while it walks the draw lists, as
// ImGui's DX12 backend published its own: the sampler selector the next draws push, which the draw lists' sampler
// callbacks (ImGuiPlatformIO::DrawCallback_SetSamplerLinear and DrawCallback_SetSamplerNearest) write. Null outside the
// walk.
struct SImGuiRenderState
{
	static constexpr uint32 SamplerLinear = 0u;   // s1, s_LinearClamp: the DX12 backend's linear static sampler
	static constexpr uint32 SamplerPoint = 1u;    // s2, s_PointClamp: its point one

	uint32 Sampler = SamplerLinear;
};


/**
 * Dear ImGui's renderer on nvrhi (brief 4.11, Q14, N15), in place of ImGui's DX12 backend: one graphics program of
 * CPipelineLibrary on the global binding contract ("ImGui", UI/ImGui.hlsl), drawn through CRenderContext's
 * SetGraphicsState and drawIndexed into the framebuffer CRenderer gives it, the current back buffer's; the textures
 * ImGui asks for, its font atlas among them, as CDevice textures with bindless slots, and the frame's vertices and
 * indices in two CDevice buffers in GPU memory, both uploaded through CDevice's uploads on the frame list. CRenderer
 * owns it (InitUi, RenderUi, ShutdownUi); every object it creates comes from CDevice or CPipelineLibrary, so each joins
 * the live-object guard there and goes through CDevice's fence-keyed queue.
 *
 * An ImGui texture id is a bindless slot + 1 (ToTextureId), so ImGui's invalid id 0 stays free and no id reaches
 * slot 0, the ray counters' raw UAV; the views' textures (CRenderer::SetViewSize) take their ids the same way. The
 * renderer keeps its own list of what it created, so that Release can free it without ImGui, whose context may be gone;
 * it leaves ImGui's io.BackendRendererUserData null, which ImGui's shutdown asserts.
 *
 * The comments of this renderer, of UI/ImGui.hlsl and of its test compare it with ImGui's DX12 backend, which stays in
 * ThirdParty/Imgui/backends, out of the ImGui project, and cite that backend's lines at ImGui b48d1af.
 */
class FRT_CORE_API CImGuiRenderer
{
public:
	// The vertex and index buffers' first capacities, in vertices and indices: above what the launcher draws, so no
	// frame grows them there (Render grows a buffer a frame exceeds).
	static constexpr uint32 InitialVertexCapacity = 65536u;
	static constexpr uint32 InitialIndexCapacity = 196608u;

	CImGuiRenderer () = default;
	// Asserts that Shutdown or Release ran: the textures and buffers go only through CDevice's fence-keyed queue.
	~CImGuiRenderer ();
	CImGuiRenderer (const CImGuiRenderer&) = delete;
	CImGuiRenderer& operator= (const CImGuiRenderer&) = delete;

	// With ImGui's context, before its first NewFrame: creates the program, which compiles at once (a failure leaves it
	// without a pipeline and draws nothing, the error in CPipelineLibrary::GetErrors), and the two buffers, and tells
	// ImGui what it renders: its name, RendererHasVtxOffset and RendererHasTextures (no RendererHasViewports: the
	// engine never turns multi-viewports on), and the three draw callbacks (RegisterCallbacks). TargetFormat: the
	// format of the framebuffers Render draws into, the back buffers' RGBA8_UNORM.
	void Init (
		graphics::rhi::CDevice& InDevice,
		graphics::rhi::CPipelineLibrary& InPipelines,
		nvrhi::Format TargetFormat);

	// Records DrawData on Context's command list into Target, a framebuffer of TargetFormat (asserted in Debug and
	// Development, as nvrhi's validation drops a mismatched pair in Debug only). Nothing at all for an empty display
	// (minimised: ImGui's texture requests stay pending, as ImGui's DX12 backend left them). Otherwise, as that backend
	// recorded it: first every texture request, in order (create, upload the whole texture, destroy once unused for
	// MaxFramesInFlight frames), then, when there are vertices and the program has a pipeline, the vertices and the
	// indices uploaded in that order, each through its own CDevice::UploadBuffer, and per command its clip rectangle as
	// the scissor, its texture's slot and the sampler selector in b0, the state set and drawIndexed.
	void Render (graphics::CRenderContext& Context, nvrhi::IFramebuffer* Target, ImDrawData& DrawData);

	// With ImGui's context: marks every texture of ImGui's platform IO that this renderer created destroyed, clears the
	// IO's renderer name, its two flags and the three callbacks, then Release. The caller has flushed; the releases are
	// keyed to the fence of the frame being recorded.
	void Shutdown ();
	// Makes no ImGui call: destroys every texture this renderer created and both buffers through CDevice's fence-keyed
	// queue. For CRenderer's destructor when the layer did not shut the UI down, where ImGui's context may be gone. The
	// program stays with CPipelineLibrary, whose Shutdown releases it.
	void Release ();

	// The program (brief 4.11, The program): UI/ImGui.hlsl's VSMain and PSMain; ImDrawVert's position, uv and colour as
	// POSITION and TEXCOORD (RG32_FLOAT) and COLOR (RGBA8_UNORM) at 0, 8 and 16 of one 20-byte vertex in buffer 0; one
	// TargetFormat target, no depth, nothing culled, alpha blended as ImGui's DX12 backend blended.
	static graphics::rhi::SGraphicsPipelineDesc MakePipelineDesc (nvrhi::Format TargetFormat);
	// The projection of the display rectangle from DisplayPos, of DisplaySize, with the very float expressions of
	// ImGui's DX12 backend (its lines 244-256): Scale (2 / (R - L), 2 / (T - B)) and Translate ((R + L) / (L - R),
	// (T + B) / (B - T)), its matrix entries m00, m11, m30 and m31 bit for bit. Texture and Sampler stay 0.
	static SImGuiDrawConstants MakeDrawConstants (const ImVec2& DisplayPos, const ImVec2& DisplaySize);
	// A command's scissor as ImGui's DX12 backend set it: ClipRect less DisplayPos, times FramebufferScale, each
	// coordinate truncated toward zero as its (LONG) casts are; none, and the command is skipped, when the rectangle is
	// empty or inverted on either axis. Never Rect(Viewport), which floors and ceils.
	static std::optional<nvrhi::Rect> MakeScissor (
		const ImVec4& ClipRect,
		const ImVec2& DisplayPos,
		const ImVec2& FramebufferScale);
	// A command's draw: ElemCount indices of one instance from index IdxOffset + GlobalIdx, with base vertex
	// VtxOffset + GlobalVtx, as the DrawIndexedInstanced of ImGui's DX12 backend (nvrhi records it as that, its start
	// vertex being the base vertex). GlobalIdx and GlobalVtx: the indices and vertices of the draw lists before the
	// command's.
	static nvrhi::DrawArguments MakeDrawArguments (
		uint32 ElemCount,
		uint32 IdxOffset,
		uint32 VtxOffset,
		uint32 GlobalIdx,
		uint32 GlobalVtx);
	// An ImGui texture id is a bindless slot + 1, so ImGui's invalid id, 0, is no slot's.
	static ImTextureID ToTextureId (uint32 Slot);
	// The slot of an id: InvalidDescriptorIndex for 0, ImGui's invalid id, and for an id no slot + 1 can be.
	static uint32 ToSlot (ImTextureID Id);
	// A buffer's capacity for Needed elements: Capacity when it suffices, else max(Needed, 2 x Capacity).
	static uint32 GrowCapacity (uint32 Capacity, uint32 Needed);
	// A texture ImGui asks for (ImTextureFormat_RGBA32): RGBA8_UNORM, 2D, one mip, a shader resource only, created in
	// CopyDest as ImGui's DX12 backend created it, named "ImGuiTexture".
	static nvrhi::TextureDesc MakeTextureDesc (uint32 Width, uint32 Height);
	// The geometry buffers, in GPU memory and in Common at creation, without views: VertexCount ImDrawVerts, a vertex
	// buffer named "ImGuiVertices"; IndexCount ImDrawIdx (16-bit), an index buffer named "ImGuiIndices".
	static nvrhi::BufferDesc MakeVertexBufferDesc (uint32 VertexCount);
	static nvrhi::BufferDesc MakeIndexBufferDesc (uint32 IndexCount);
	// The three draw callbacks of ImGui's platform IO, each a function of this renderer: the reset, an empty function
	// Render compares a command's callback with, and the linear and nearest sampler callbacks, which write the selector
	// into the SImGuiRenderState published in Renderer_RenderState. Their bodies differ, so the linker's identical-code
	// folding cannot give two of them one address. Unregister nulls the three.
	static void RegisterCallbacks (ImGuiPlatformIO& PlatformIo);
	static void UnregisterCallbacks (ImGuiPlatformIO& PlatformIo);

private:
	// A texture this renderer created for ImGui: one heap object each, as the texture's BackendUserData points at it.
	struct STextureRecord
	{
		graphics::rhi::SGpuTexture Texture;
	};


	void UpdateTexture (graphics::CRenderContext& Context, ImTextureData& Texture);
	void DestroyTexture (ImTextureData& Texture);
	bool IsOwnRecord (const void* BackendUserData) const;
	// The vertices and indices of every draw list, concatenated in list order, then uploaded. Render calls it only for
	// a frame with vertices (asserted in Debug and Development).
	void UploadGeometry (graphics::CRenderContext& Context, const ImDrawData& DrawData);
	// The state at the setup and at every reset: the projection in b0's first four DWORDs and the sampler linear, and
	// State value-initialized with the program, Target and the two buffers (each command adds its viewport state).
	void SetupRenderState (
		graphics::CRenderContext& Context,
		nvrhi::IGraphicsPipeline* Pipeline,
		nvrhi::IFramebuffer* Target,
		const ImDrawData& DrawData,
		nvrhi::GraphicsState& State,
		SImGuiRenderState& RenderState) const;

	graphics::rhi::CDevice* Device = nullptr;
	graphics::rhi::CPipelineLibrary* Pipelines = nullptr;
	graphics::rhi::HPipeline Program = graphics::rhi::InvalidPipelineHandle;
	std::vector<std::unique_ptr<STextureRecord>> Textures;
	graphics::rhi::SGpuBuffer VertexBuffer;
	graphics::rhi::SGpuBuffer IndexBuffer;
	uint32 VertexCapacity = 0u;
	uint32 IndexCapacity = 0u;
	// The frame's draw lists concatenated, reused from frame to frame.
	std::vector<ImDrawVert> Vertices;
	std::vector<ImDrawIdx> Indices;
};
}
