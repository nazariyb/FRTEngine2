#pragma once

#include "Graphics/Render/RHI/Device.h"
#include "Graphics/Render/RHI/Pipelines.h"
#include "Shared/FrameData.h"


namespace nvrhi::d3d12
{
class ICommandList;
}


namespace frt::graphics
{
// The frame list's b0 shadows, one per pipeline kind (brief 2.7). CRenderer owns them and zeroes them after every
// open(); every context of the frame points at them, so b0 persists across passes and views as root constants did.
// Dispatch pushes the whole 64 bytes of Compute after every state set, and ray tracing reads Compute; Graphics comes
// into use with W8's SetGraphicsState (until then graphics b0 is set natively, per draw).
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
 *     the pass's own dispatchRays.
 * Resource states are tracked on the SGpuTexture / SGpuBuffer objects themselves.
 *
 * CommandList is nvrhi's frame list, which the RHI's functions take. Code that still records D3D12 reaches the D3D12
 * list under it through Native() until the waves that port it (brief N10), and the graphics islands bind the engine
 * graphics root signature through the native graphics adapter below (interim until W8).
 */
class FRT_CORE_API CRenderContext
{
public:
	rhi::CDevice* Device = nullptr;
	rhi::CPipelineLibrary* Pipelines = nullptr;
	nvrhi::ICommandList* CommandList = nullptr;   // the frame list; automatic barriers off
	// Interim until W8 (brief 4.13): the D3D12 list nvrhi opened for the frame list, and the frame's
	// native-dirty flag, which CRenderer owns, so it holds across the frame's contexts.
	ID3D12GraphicsCommandList4* NativeCommandList = nullptr;
	bool* bNativeDirty = nullptr;
	// Interim until W10 (brief 4.13, N14): the frame list's nvrhi::d3d12::ICommandList, fetched by CRenderer after every
	// open(), for the volatile buffers' current addresses (getBufferGpuVA) that the native graphics adapter binds.
	nvrhi::d3d12::ICommandList* NativeNvrhiCommandList = nullptr;
	SRootConstantShadows* RootConstants = nullptr;   // the frame's, CRenderer's
	const gpu::SFrameConstants* Frame = nullptr;
	// What t0 binds: the scene's TLAS (CGpuScene::GetTlas), never null, as both TLAS objects exist from
	// CGpuScene::Initialize to its Shutdown.
	nvrhi::rt::IAccelStruct* SceneTlas = nullptr;
	uint64 FrameNumber = 0u;
	rhi::CBarrierBatch Barriers;

	// The frame list's D3D12 list, for recording D3D12 (interim until W8, brief N10). It marks the frame
	// native-dirty: nvrhi's cached state no longer describes the list, so the next nvrhi state set clears
	// the list's state first (Dispatch, SetRayTracingState). A native island after an nvrhi state set calls
	// this, or an adapter, before its first native call, as the flag is set here and not where its pointer
	// is used.
	ID3D12GraphicsCommandList4* Native ()
	{
		if (bNativeDirty)
		{
			*bNativeDirty = true;
		}
		return NativeCommandList;
	}

	// b1: writes the frame constants into the frame's volatile buffer, then points Frame at them.
	void SetFrameConstants (const gpu::SFrameConstants& Constants);

	// Compute b2 (ray tracing's too): writes sizeof(T) bytes into the compute pass buffer, 256-byte aligned in the frame
	// list's upload pool. No command is recorded: the next dispatch binds the new version.
	template <typename T>
	void PushPassConstants (const T& Constants)
	{
		static_assert(sizeof(T) <= rhi::CGlobalBindings::PassConstantBytes, "pass constants exceed b2's buffer");
		CommandList->writeBuffer(Device->GetBindings().GetPassConstants(rhi::EPipelineKind::Compute), &Constants, sizeof(T));
	}

	// b0: writes Count DWORDs of the compute shadow from Offset and leaves the others as they are, as
	// SetComputeRoot32BitConstants did.
	void SetRootConstants (const uint32* Values, uint32 Count, uint32 Offset = 0u);

	void FlushBarriers ()
	{
		Barriers.Flush(CommandList);
	}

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

	// The native graphics adapter (interim until W8, brief 4.13), for the graphics islands, which keep the engine
	// graphics root signature and native PSOs. BindGraphicsNative: Native(), nvrhi's two heaps, the engine graphics root
	// signature, b1 and b2 at the volatile buffers' current versions (getBufferGpuVA) and root SRV t0 at the scene TLAS.
	void BindGraphicsNative ();
	// Graphics b2: writes the constants into the graphics pass buffer, then binds that version as the root CBV. A native
	// root CBV never follows a later write, so the push comes after its island's BindGraphicsNative.
	template <typename T>
	void PushGraphicsPassConstantsNative (const T& Constants)
	{
		static_assert(sizeof(T) <= rhi::CGlobalBindings::PassConstantBytes, "pass constants exceed b2's buffer");
		PushGraphicsPassConstantsNative(&Constants, static_cast<uint32>(sizeof(T)));
	}
	void PushGraphicsPassConstantsNative (const void* Data, uint32 Size);
};

// Shader source path helper: "PathTracing/PathTracer.hlsl" -> <repo>/Core/Content/Shaders/...
FRT_CORE_API rhi::SShaderCompileDesc MakeShaderDesc (
	FStringView RelativePath,
	FStringView EntryPoint,
	FStringView Profile,
	std::initializer_list<rhi::SShaderDefine> Defines = {});
}
