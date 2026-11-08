// The graphics pipeline translation of the nvrhi port (Port-Brief.md 2.4, Q8, R2-R7). It is written here first and
// checked on the GPU against today's PSOs by PortPsoCheck.cpp; wave W8 moves SGraphicsPipelineDesc and
// TranslateGraphicsPipeline into Core/Source/Graphics/Render/RHI/Pipelines.{h,cpp} verbatim, with the spike's
// SShaderSource replaced by the engine's SShaderCompileDesc and FRT_CORE_API added. From then on the engine's copy is
// the one that counts: W8 makes check 1 run on it or deletes this copy, so the conformance check never tests a copy
// that has drifted from the engine's.
#pragma once

#include "Spike.h"

#include <cstdint>
#include <vector>

namespace spike
{
using uint32 = std::uint32_t;

// A graphics program as a pass describes it in the port's end state: today's SGraphicsPipelineDesc (Pipelines.h:50-64)
// with nvrhi's types, and without the topology, which is always a triangle list.
struct SGraphicsPipelineDesc
{
	SShaderSource VertexShader = {};
	SShaderSource PixelShader = {};
	// elementStride 72 on every attribute (R5); empty: no vertices. nvrhi takes buffer 0's stride from its first
	// attribute (d3d12-graphics.cpp:405) and checks the others only with a debug assert (d3d12-shader.cpp:278-283), so
	// CPipelineLibrary asserts the stride where it creates the input layout (W8).
	std::vector<nvrhi::VertexAttributeDesc> VertexAttributes;
	nvrhi::Format RenderTargetFormats[8] = {};
	uint32 RenderTargetCount = 1u;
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
// (d3d12-graphics.cpp:633-654), which would drop ImGui's clip rectangles. D3D12 PSOs have no scissor bit, and every
// engine viewport is integral, so Rect(viewport) (nvrhi.h:137-143) equals today's scissors.
// Out receives the primitive type and the render state; the program's objects are the caller's: the shaders, the
// binding layouts and the input layout, which CPipelineLibrary creates from VertexAttributes for every program, an
// empty one included, so every graphics pipeline shares the root signature with the input-assembler flag
// (d3d12-graphics.cpp:185, map D49). OutFramebuffer receives the formats and today's single sample.
void TranslateGraphicsPipeline (const SGraphicsPipelineDesc& In, nvrhi::GraphicsPipelineDesc& Out,
	nvrhi::FramebufferInfo& OutFramebuffer);
}
