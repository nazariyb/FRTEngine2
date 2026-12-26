#include "Graphics/Render/RenderContext.h"

#include <cstring>

#include "EnginePaths.h"


namespace frt::graphics
{
// Headless compiles this file (brief 6.1, Q23): what it calls is RHI, nvrhi and paths:: code only.

void CRenderContext::SetFrameConstants (const gpu::SFrameConstants& Constants)
{
	CommandList->writeBuffer(Device->GetBindings().GetFrameConstants(), &Constants, sizeof(Constants));
	Frame = &Constants;
}

void CRenderContext::SetRootConstants (const uint32* Values, uint32 Count, uint32 Offset)
{
	frt_assert(RootConstants && Offset + Count <= rhi::RootConstantCount);
	std::memcpy(RootConstants->Compute + Offset, Values, Count * sizeof(uint32));
}

void CRenderContext::SetGraphicsRootConstants (const uint32* Values, uint32 Count, uint32 Offset)
{
	frt_assert(RootConstants && Offset + Count <= rhi::RootConstantCount);
	std::memcpy(RootConstants->Graphics + Offset, Values, Count * sizeof(uint32));
}

void CRenderContext::Dispatch (rhi::HPipeline Pipeline, uint32 GroupsX, uint32 GroupsY, uint32 GroupsZ)
{
	frt_assert(RootConstants);   // CRenderer gives every context of the frame its shadows
	nvrhi::IComputePipeline* pipeline = Pipelines->GetCompute(Pipeline);
	if (!pipeline || GroupsX == 0u || GroupsY == 0u || GroupsZ == 0u)
	{
		return;   // a failed build or an empty grid records nothing, as before (R40)
	}
	// Where the native SetPipelineState flushed them (R19). Nothing is pending after it, so the state set below commits
	// nothing (d3d12-compute.cpp:142), and the push, the dispatch and the volatile writes record no barrier.
	FlushBarriers();
	nvrhi::ComputeState state;
	state.setPipeline(pipeline)
		.addBindingSet(Device->GetBindings().GetGlobalSet(rhi::EPipelineKind::Compute, SceneTlas))
		.addBindingSet(Device->GetBindless().GetTable());
	CommandList->setComputeState(state);
	// The whole 64 bytes after every state set (R8): nvrhi's validation drops a dispatch without them.
	CommandList->setPushConstants(RootConstants->Compute, sizeof(RootConstants->Compute));
	// Re-points b1 and b2 written since the state set (d3d12-compute.cpp:145-171).
	CommandList->dispatch(GroupsX, GroupsY, GroupsZ);
}

bool CRenderContext::SetRayTracingState (rhi::HPipeline Pipeline)
{
	frt_assert(RootConstants);   // CRenderer gives every context of the frame its shadows
	// PrepareScene built the table in this frame, so it is current here. Without one nothing is recorded: nvrhi's
	// validation and its backend would dereference a null table (validation-commandlist.cpp:1201,
	// d3d12-raytracing.cpp:2064-2065).
	nvrhi::rt::IShaderTable* table = Pipelines->GetShaderTable(Pipeline);
	if (!table)
	{
		return false;
	}
	// Where Dispatch flushes (R19). For the path tracer nothing is pending here: its requests were flushed before the
	// radiance cache's work, which ends with a flush of its own. setRayTracingState commits at its end and so finds
	// nothing (d3d12-raytracing.cpp:2170), and an uncached table's bake writes the list's upload pool without a command
	// (d3d12-upload.cpp:106): the barrier stream is the one before.
	FlushBarriers();
	nvrhi::rt::State state;
	state.setShaderTable(table)
		.addBindingSet(Device->GetBindings().GetGlobalSet(rhi::EPipelineKind::Compute, SceneTlas))
		.addBindingSet(Device->GetBindless().GetTable());
	// The pipeline's own global root signature, equal in content to the compute pipelines' but another object
	// (d3d12-raytracing.cpp:1800), so the push below follows every ray-tracing state set.
	CommandList->setRayTracingState(state);
	// The whole 64 bytes (R8): nvrhi's validation drops a dispatchRays without them (validation-commandlist.cpp:1228).
	// The libraries read no b0; the constants complete the root arguments.
	CommandList->setPushConstants(RootConstants->Compute, sizeof(RootConstants->Compute));
	return true;
}

void CRenderContext::SetGraphicsState (nvrhi::GraphicsState& State)
{
	frt_assert(RootConstants);   // CRenderer gives every context of the frame its shadows
	// Where the native islands flushed before their draws (R19). The passes flush their own requests before their clears
	// and state sets, so nothing is pending here: setGraphicsState commits mid-function (d3d12-graphics.cpp:471) and finds
	// nothing, as with automatic barriers off it requires no state of the framebuffer, the buffers or the sets
	// (d3d12-graphics.cpp:356, 384, 425; d3d12-resource-bindings.cpp:1172-1175), and the push, the draws and the volatile
	// writes record no barrier.
	FlushBarriers();
	State.bindings = nvrhi::BindingSetVector {
		Device->GetBindings().GetGlobalSet(rhi::EPipelineKind::Graphics, SceneTlas),
		Device->GetBindless().GetTable()
	};
	CommandList->setGraphicsState(State);
	// The whole 64 bytes after every state set (R8), the sky's and the final pass's too, though they read no b0: nvrhi's
	// validation drops a draw that no push followed (validation-commandlist.cpp:678, 705, 2196-2210).
	CommandList->setPushConstants(RootConstants->Graphics, sizeof(RootConstants->Graphics));
}

rhi::SShaderCompileDesc MakeShaderDesc (
	FStringView RelativePath,
	FStringView EntryPoint,
	FStringView Profile,
	std::initializer_list<rhi::SShaderDefine> Defines)
{
	rhi::SShaderCompileDesc desc;
	desc.SourcePath = paths::GetShaderRootDir() / RelativePath.ToPath();
	desc.EntryPoint = EntryPoint;
	desc.Profile = Profile;
	desc.Defines.assign(Defines.begin(), Defines.end());
	return desc;
}

rhi::SShaderCompileDesc MakeIeeeStrictShaderDesc (
	FStringView RelativePath,
	FStringView EntryPoint,
	FStringView Profile,
	std::initializer_list<rhi::SShaderDefine> Defines)
{
	rhi::SShaderCompileDesc desc = MakeShaderDesc(RelativePath, EntryPoint, Profile, Defines);
	desc.ExtraArguments.push_back(FString(IeeeStrictArgument));
	return desc;
}
}
