#pragma once

#include <vector>

#include "Graphics/Render/RHI/Device.h"
#include "Graphics/Render/RHI/Pipelines.h"
#include "Platform/IoBackend.h"
#include "Shared/FrameData.h"


namespace frt::graphics
{
// The frame list's b0 shadows, one per pipeline kind (brief 2.7). CRenderer owns them and zeroes them after every
// open(); every context of the frame points at them, so b0 persists across passes and views as root constants did.
// Dispatch pushes the whole 64 bytes of Compute after every state set, and ray tracing reads Compute; SetGraphicsState
// pushes Graphics after every graphics state set, which every draw follows.
struct SRootConstantShadows
{
	uint32 Compute[rhi::RootConstantCount] = {};
	uint32 Graphics[rhi::RootConstantCount] = {};
};


/**
 * Everything a render pass needs to record GPU work for the current frame.
 *
 * Passes are plain classes that own their pipelines and textures and implement
 * Initialize / Resize / Execute. They record into the frame's command list through this context, on the global
 * binding contract (RHI/GlobalBindings.h):
 *   - SetFrameConstants writes b1 and PushPassConstants(T) b2, both nvrhi volatile constant buffers: a write is the
 *     version every later dispatch of the list binds, until the next write;
 *   - SetRootConstants writes b0, the frame's compute shadow, which Dispatch pushes whole;
 *   - Barriers collects transitions; Dispatch flushes it, then sets nvrhi's compute state (the pipeline, the global set
 *     of the scene's TLAS, the bindless table) and dispatches;
 *   - SetRayTracingState flushes it too and sets a ray-tracing program's state on the same compute set and table, for
 *     the pass's own dispatchRays;
 *   - PushGraphicsPassConstants(T) writes graphics b2 and SetGraphicsRootConstants the graphics b0 shadow;
 *     SetGraphicsState flushes the barriers and sets the caller's graphics state on the global graphics set and the
 *     table, for the pass's own draws.
 * Resource states are tracked on the SGpuTexture / SGpuBuffer objects themselves.
 *
 * CommandList is nvrhi's frame list, which the RHI's functions take: the passes record on it alone, through these
 * helpers and nvrhi's own copies, clears, draws and dispatchRays (brief 2.1).
 */
class FRT_CORE_API CRenderContext
{
public:
	rhi::CDevice* Device = nullptr;
	rhi::CPipelineLibrary* Pipelines = nullptr;
	nvrhi::ICommandList* CommandList = nullptr;      // the frame list; automatic barriers off
	SRootConstantShadows* RootConstants = nullptr;   // the frame's, CRenderer's
	const gpu::SFrameConstants* Frame = nullptr;
	// What t0 binds: the scene's TLAS (CGpuScene::GetTlas), never null, as both TLAS objects exist from
	// CGpuScene::Initialize to its Shutdown.
	nvrhi::rt::IAccelStruct* SceneTlas = nullptr;
	uint64 FrameNumber = 0u;
	rhi::CBarrierBatch Barriers;
	// The frame's external waits (asset-manager M8 decision 6): the fences of I/O batches that wrote GPU resources this
	// frame's list reads, which the GpuTextures pool appends when it publishes a texture. The renderer's own list, the same
	// for every context of the frame: it queues IGpuBackend::QueueWaitExternal for each right before it executes the
	// frame's list, then clears it (an abandoned frame clears it too). Null in a context made outside the renderer's frame.
	std::vector<platform::SNativeFence>* ExternalWaits = nullptr;

	// b1: writes the frame constants into the frame's volatile buffer, then points Frame at them.
	void SetFrameConstants (const gpu::SFrameConstants& Constants);

	// Compute b2 (ray tracing's too): writes sizeof(T) bytes into the compute pass buffer, 256-byte aligned in the frame
	// list's upload pool. No command is recorded: the next dispatch binds the new version.
	template <typename T>
	void PushPassConstants (const T& Constants)
	{
		static_assert(sizeof(T) <= rhi::CGlobalBindings::PassConstantBytes, "pass constants exceed b2's buffer");
		CommandList->writeBuffer(
			Device->GetBindings().GetPassConstants(rhi::EPipelineKind::Compute), &Constants, sizeof(T));
	}

	// Graphics b2: writes sizeof(T) bytes into the graphics pass buffer, as PushPassConstants does into the compute one.
	// No command is recorded: the next graphics state set binds the new version, and a draw after a later write
	// re-points it (d3d12-graphics.cpp:527-546).
	template <typename T>
	void PushGraphicsPassConstants (const T& Constants)
	{
		static_assert(sizeof(T) <= rhi::CGlobalBindings::PassConstantBytes, "pass constants exceed b2's buffer");
		CommandList->writeBuffer(
			Device->GetBindings().GetPassConstants(rhi::EPipelineKind::Graphics), &Constants, sizeof(T));
	}

	// b0: writes Count DWORDs of the compute shadow from Offset and leaves the others as they are, as
	// SetComputeRoot32BitConstants did.
	void SetRootConstants (const uint32* Values, uint32 Count, uint32 Offset = 0u);
	// Graphics b0: the same into the graphics shadow, which SetGraphicsState pushes whole, as
	// SetGraphicsRoot32BitConstants set its DWORDs.
	void SetGraphicsRootConstants (const uint32* Values, uint32 Count, uint32 Offset = 0u);

	void FlushBarriers () { Barriers.Flush(CommandList); }

	// Flushes the barriers, sets the compute state and dispatches. GroupsX/Y/Z are thread-group counts. A program
	// whose build failed, or an empty grid, records nothing.
	void Dispatch (rhi::HPipeline Pipeline, uint32 GroupsX, uint32 GroupsY, uint32 GroupsZ = 1u);

	// Dispatch covering Width x Height pixels with 8x8 groups (the convention for image passes).
	void Dispatch2D (rhi::HPipeline Pipeline, uint32 Width, uint32 Height, uint32 GroupSize = 8u)
	{
		Dispatch(Pipeline, rhi::DivideRoundUp(Width, GroupSize), rhi::DivideRoundUp(Height, GroupSize), 1u);
	}

	// Flushes the barriers and sets the ray-tracing program's state for the caller's dispatchRays (brief 2.8): its shader
	// table, which holds its pipeline, with the global compute set of the scene's TLAS (ray tracing binds as compute: b1,
	// b2, the samplers and t0) and the bindless table; then the compute b0 shadow. False, recording nothing, when the
	// program has no shader table: an invalid handle, or no build of it succeeded yet (CPipelineLibrary::GetShaderTable).
	// b1 and b2 written after it still reach the dispatch, which binds their latest versions.
	bool SetRayTracingState (rhi::HPipeline Pipeline);

	// Flushes the barriers and sets State for the caller's draws (brief 2.8): its pipeline, framebuffer, viewports and
	// buffers, with State.bindings set here to the global graphics set of the scene's TLAS (b1, graphics b2, the
	// samplers and t0) and the bindless table; then the graphics b0 shadow, whole, as nvrhi's validation drops a draw
	// that no push followed (validation-commandlist.cpp:678, 705). nvrhi re-sends only what changed since its last
	// graphics state set. Callers value-initialize State (nvrhi::GraphicsState State{}) and build their buffer bindings
	// from nvrhi::VertexBufferBinding() and nvrhi::IndexBufferBinding(): their slot, format and offset fields have no
	// initializer (nvrhi.h:2767-2768, 2786-2787), and nvrhi compares and caches the index buffer binding even of a draw
	// without one (d3d12-graphics.cpp:319, 510). b1 and b2 written after it still reach the next draw.
	void SetGraphicsState (nvrhi::GraphicsState& State);
};


// Shader source path helper: "PathTracing/PathTracer.hlsl" -> <repo>/Core/Content/Shaders/...
FRT_CORE_API rhi::SShaderCompileDesc MakeShaderDesc (
	FStringView RelativePath,
	FStringView EntryPoint,
	FStringView Profile,
	std::initializer_list<rhi::SShaderDefine> Defines = {});

// The extra argument that compiles a program with IEEE strictness (DXC -Gis): every operation precise, so the code
// generator may neither contract a multiply and an add into an FMA nor reassociate.
inline constexpr FStringLiteral IeeeStrictArgument = "-Gis";

// MakeShaderDesc for the programs that make the path-traced image: the path tracer's libraries and its compute passes,
// the radiance cache's, the denoiser's, and the twins of the upscaler's programs that it runs for that image
// (SUpscalerInputs::bIeeeStrict). They are compiled with IeeeStrictArgument, which as an extra argument is part of the
// shader-cache key and of CPipelineLibrary's same-program check.
//
// Why: the driver may compile a program again while the game runs. NVIDIA's (RTX 40, 2026) does it for the path
// tracer's ray-tracing pipeline and for the compute passes of a path-traced frame once their dispatches have been slow
// for some 15-20 frames - a cold start after a long shader compile, another GPU client, a heavy profile - and swaps in
// code about twice as fast that rounds differently: primary hits move by tens of ulps on most pixels, and from the
// frame of the swap on the image is another one, which the denoiser's and the TAA's histories carry on. Precise code
// rounds the same in every compilation, so a swap changes the speed and no longer the image.
//
// The raster image keeps its plain programs, so a swap can still move it: beside another program that loads the GPU,
// Demo's raster capture was another image in 16 of 21 runs (2026-12-25, rel-RMSE up to 1.2e-4), and one image in 9 of 9
// with IEEE strictness on every program. So raster captures are recorded and compared on a quiet GPU only.
//
// Plain too, though the path-traced image reads what they make: the sky bake with its luminance pyramid and the energy
// table (CGpuScene), made once, the sky again when it changes, and the exposure (CPostProcess), which weighs the
// upscaler's history while auto exposure is on; captures pin it (-Render:AutoExposure=false). The rest of the
// post-process comes after the HDR image a path-traced capture holds.
FRT_CORE_API rhi::SShaderCompileDesc MakeIeeeStrictShaderDesc (
	FStringView RelativePath,
	FStringView EntryPoint,
	FStringView Profile,
	std::initializer_list<rhi::SShaderDefine> Defines = {});
}
