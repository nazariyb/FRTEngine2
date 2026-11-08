#pragma once

#include <mutex>
#include <vector>

#include <nvrhi/nvrhi.h>

#include "Graphics/Render/RHI/RHICommon.h"


namespace nvrhi::d3d12
{
class IDescriptorHeap;
}


namespace frt::graphics::rhi
{
/**
 * The engine's bindless slots in nvrhi's shader-visible heap: one MutableSrvUavCbv descriptor table, the first
 * allocation in that heap, so a slot is the absolute index ResourceDescriptorHeap[] takes and the HLSL needs no base
 * (brief 2.4, 2.7, Q2). Every SRV and UAV a shader reads lives here.
 *
 * Slots come from a free list (the most recently freed first), else the next slot never used, as the engine's heap
 * handed them out before nvrhi held it, so every resource gets the slot number it always had. A slot goes back only
 * through CDevice::DeferFreeDescriptor, once no submitted command list can still read it.
 */
class FRT_CORE_API CBindlessTable
{
public:
	// createBindlessLayout, createDescriptorTable, then resizeDescriptorTable(table, Capacity, false), and the table
	// must start at heap index 0 (R29): createDescriptorTable allocates nothing (d3d12-resource-bindings.cpp:381-389),
	// the resize does (:909-950). So it is called before anything else allocates from nvrhi's SRV heap. A table
	// anywhere else logs "[rhi] error: ..." and throws, in every configuration.
	// NativeHeap (interim until W10, brief 4.13): that heap's nvrhi::d3d12 interface, from CDevice's native nvrhi
	// device (N14), for the handle accessors below.
	void Init (nvrhi::IDevice* Device, uint32 Capacity, nvrhi::d3d12::IDescriptorHeap* NativeHeap);
	void Shutdown ();

	// The most recently freed slot, else the next one never used; throws when every slot is in use.
	uint32 Allocate ();
	// Only through CDevice's fence-keyed queue (DeferFreeDescriptor).
	void Free (uint32 Slot);
	// writeDescriptorTable with Item.slot = Slot. It returns false without a message for a slot beyond the capacity
	// (d3d12-resource-bindings.cpp:832-833), so a failure logs "[rhi] error: ..." in every configuration and asserts.
	void Write (uint32 Slot, nvrhi::BindingSetItem Item);

	nvrhi::IBindingLayout* GetLayout () const { return Layout.Get(); }
	nvrhi::IDescriptorTable* GetTable () const { return Table.Get(); }
	uint32 GetInUse () const { return InUse; }
	uint32 GetCapacity () const { return Capacity; }

	// Interim until W10 (brief 4.13): ImGui's DX12 backend writes its views straight into the shader-visible heap and
	// draws with GPU handles. A slot's CPU handle in the shader-visible heap (getCpuHandleShaderVisible) and its GPU
	// handle (getGpuHandle). nvrhi never copies a slot it was not asked to write, so such a view stays as written
	// while the heap never grows, which the backend checks every frame (W0c check 7).
	D3D12_CPU_DESCRIPTOR_HANDLE GetNativeCpuHandle (uint32 Slot) const;
	D3D12_GPU_DESCRIPTOR_HANDLE GetNativeGpuHandle (uint32 Slot) const;

private:
	nvrhi::IDevice* Device = nullptr;
	nvrhi::d3d12::IDescriptorHeap* NativeHeap = nullptr;
	nvrhi::BindingLayoutHandle Layout;
	nvrhi::DescriptorTableHandle Table;
	uint32 FirstDescriptor = 0u;   // the table's heap index: 0

	uint32 Capacity = 0u;
	uint32 InUse = 0u;
	std::vector<uint32> FreeList;
	uint32 NextFresh = 0u;

	std::mutex Mutex;
};
}
