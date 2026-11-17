#pragma once

#include <mutex>
#include <vector>

#include <nvrhi/nvrhi.h>

#include "Graphics/Render/RHI/RHIConstants.h"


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
	void Init (nvrhi::IDevice* Device, uint32 Capacity);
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

private:
	nvrhi::IDevice* Device = nullptr;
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
