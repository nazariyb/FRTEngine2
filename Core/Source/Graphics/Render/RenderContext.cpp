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
	// again; it keeps the barrier tracker and the volatile versions. Without it, the first state set after the
	// DispatchRays island would leave the engine root signature the adapter bound under nvrhi's PSO: only Debug sees
	// that, as the debug layer's #953 at every later dispatch, while the pixels stayed identical on this GPU and driver
	// (brief 4.7, probe (a)). After a graphics island no check sees a missing clear, as each state set that follows one
	// binds another pipeline than nvrhi's last.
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

void CRenderContext::BindComputeRootNative ()
{
	frt_assert(RootConstants && NativeNvrhiCommandList);
	ID3D12GraphicsCommandList4* commandList = Native();
	// nvrhi binds its heaps only at a state set or a clearState: with the radiance cache off, none comes before
	// DispatchRays in the frame.
	ID3D12DescriptorHeap* heaps[2] = {};
	Device->GetNativeShaderVisibleHeaps(heaps);
	commandList->SetDescriptorHeaps(2, heaps);
	commandList->SetComputeRootSignature(Pipelines->GetComputeRootSignature());
	// The path tracer's libraries read no b0: the 16 constants keep the root arguments complete.
	commandList->SetComputeRoot32BitConstants(rhi::RootParam_Constants, rhi::RootConstantCount, RootConstants->Compute, 0u);
	const rhi::CGlobalBindings& bindings = Device->GetBindings();
	commandList->SetComputeRootConstantBufferView(rhi::RootParam_FrameConstants,
		NativeNvrhiCommandList->getBufferGpuVA(bindings.GetFrameConstants()));
	commandList->SetComputeRootConstantBufferView(rhi::RootParam_PassConstants,
		NativeNvrhiCommandList->getBufferGpuVA(bindings.GetPassConstants(rhi::EPipelineKind::Compute)));
	const uint64 tlas = SceneTlas ? SceneTlas->getDeviceAddress() : 0u;
	if (tlas)
	{
		commandList->SetComputeRootShaderResourceView(rhi::RootParam_SceneTlas, tlas);
	}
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
