#include "Graphics/Render/RenderContext.h"

#include <cstring>

#include <nvrhi/d3d12.h>

#include "EnginePaths.h"


namespace frt::graphics
{
// Headless compiles this file (brief 6.1, Q23): what it calls is RHI, nvrhi, D3D12 and paths:: code only.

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

void CRenderContext::Dispatch (rhi::HPipeline Pipeline, uint32 GroupsX, uint32 GroupsY, uint32 GroupsZ)
{
	frt_assert(RootConstants);   // CRenderer gives every context of the frame its shadows
	nvrhi::IComputePipeline* pipeline = Pipelines->GetCompute(Pipeline);
	if (!pipeline || GroupsX == 0u || GroupsY == 0u || GroupsZ == 0u)
	{
		return;   // a failed build or an empty grid records nothing, as before (R40)
	}
	// Interim until W8 (brief 4.13): D3D12 recorded behind nvrhi's back leaves its cached state wrong (pipeline, root
	// signature, sets, heaps, bound volatile addresses). clearState records ClearState and binds nvrhi's two heaps
	// again; it keeps the barrier tracker and the volatile versions. From W7 no log or image shows the line missing
	// (brief 4.8). No native island left sets the compute root signature or its arguments, or other heaps than nvrhi's
	// two: the graphics islands set those heaps and the graphics root signature and arguments, the counter clear and the
	// captures copy, the profiler writes timestamps. And the compute state set after a graphics island binds another
	// pipeline than nvrhi's last, which replaces the graphics PSO the island left. W6's probe (a) saw the line missing
	// only after the DispatchRays island, which bound the engine compute root signature, as the debug layer's #953 in
	// Debug (brief 4.7); W7 removed that island. SetRayTracingState carries the same line, and W8 deletes both.
	if (bNativeDirty && *bNativeDirty)
	{
		CommandList->clearState();
		*bNativeDirty = false;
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
	// Interim until W8 (brief 4.13), Dispatch's line, inert here in W7 (brief 4.8). nvrhi's ray-tracing state is never
	// valid at this point: a list starts without one, and a compute dispatch follows every ray dispatch (the denoiser's
	// Temporal, Remodulate or the reference resampler), whose setComputeState invalidates it. So setRayTracingState sets
	// the root signature, the pipeline and every binding each time, and the heaps, which it sets only when they differ
	// from its cache, no native island changes. The line fires where the ray dispatch is the frame's first nvrhi state set
	// after the counter clear: from frame 2 with the radiance cache off, and in reference mode.
	if (bNativeDirty && *bNativeDirty)
	{
		CommandList->clearState();
		*bNativeDirty = false;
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

void CRenderContext::BindGraphicsNative ()
{
	frt_assert(NativeNvrhiCommandList);
	ID3D12GraphicsCommandList4* commandList = Native();
	// nvrhi's two shader-visible heaps, before the root signature, which indexes the first directly.
	ID3D12DescriptorHeap* heaps[2] = {};
	Device->GetNativeShaderVisibleHeaps(heaps);
	commandList->SetDescriptorHeaps(2, heaps);
	commandList->SetGraphicsRootSignature(Pipelines->GetGraphicsRootSignature());
	// The volatile buffers' latest versions in this list (d3d12-commandlist.cpp:173-186): written after open() at
	// least, by WriteNeutralConstants.
	const rhi::CGlobalBindings& bindings = Device->GetBindings();
	commandList->SetGraphicsRootConstantBufferView(rhi::RootParam_FrameConstants,
		NativeNvrhiCommandList->getBufferGpuVA(bindings.GetFrameConstants()));
	commandList->SetGraphicsRootConstantBufferView(rhi::RootParam_PassConstants,
		NativeNvrhiCommandList->getBufferGpuVA(bindings.GetPassConstants(rhi::EPipelineKind::Graphics)));
	// The address the global set's t0 descriptor takes, the TLAS's data buffer (d3d12-raytracing.cpp:477-484), which
	// nvrhi's validation layer forwards.
	const uint64 tlas = SceneTlas ? SceneTlas->getDeviceAddress() : 0u;
	if (tlas)
	{
		commandList->SetGraphicsRootShaderResourceView(rhi::RootParam_SceneTlas, tlas);
	}
}

void CRenderContext::PushGraphicsPassConstantsNative (const void* Data, uint32 Size)
{
	frt_assert(NativeNvrhiCommandList);
	nvrhi::IBuffer* passConstants = Device->GetBindings().GetPassConstants(rhi::EPipelineKind::Graphics);
	CommandList->writeBuffer(passConstants, Data, Size);
	Native()->SetGraphicsRootConstantBufferView(rhi::RootParam_PassConstants, NativeNvrhiCommandList->getBufferGpuVA(passConstants));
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
}
