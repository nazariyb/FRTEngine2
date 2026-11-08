#include "Graphics/Render/RHI/BindlessTable.h"

#include <stdexcept>

#include <nvrhi/d3d12.h>

#include "Log/Log.h"


namespace frt::graphics::rhi
{
void CBindlessTable::Init (nvrhi::IDevice* InDevice, uint32 InCapacity, nvrhi::d3d12::IDescriptorHeap* InNativeHeap)
{
	frt_assert(InDevice && InNativeHeap && InCapacity > 0u);
	Device = InDevice;
	NativeHeap = InNativeHeap;
	Capacity = InCapacity;

	// Every pipeline lists this layout (brief 2.7): all stages, from slot 0, mutable SRV, UAV and CBV descriptors.
	nvrhi::BindlessLayoutDesc layoutDesc;
	layoutDesc.setVisibility(nvrhi::ShaderType::All).setFirstSlot(0u).setMaxCapacity(Capacity)
		.setLayoutType(nvrhi::BindlessLayoutDesc::LayoutType::MutableSrvUavCbv);
	Layout = Device->createBindlessLayout(layoutDesc);
	Table = Layout ? Device->createDescriptorTable(Layout) : nullptr;
	if (!Table)
	{
		// nvrhi has logged why, as "[nvrhi] error: ...".
		throw std::runtime_error("nvrhi: the bindless descriptor table could not be created");
	}
	// The table's descriptors are allocated here, not by createDescriptorTable. Nothing is copied: no slot is written yet.
	Device->resizeDescriptorTable(Table, Capacity, false);
	FirstDescriptor = Table->getFirstDescriptorIndexInHeap();
	if (FirstDescriptor != 0u || Table->getCapacity() != Capacity)
	{
		// Every shader indexes ResourceDescriptorHeap with the slot itself: a table anywhere else would make each one
		// read another descriptor, without a message from anything.
		log::Error("rhi", "error: the bindless table holds {} slots from heap index {}, where {} from 0 were asked for: something "
			"allocated from nvrhi's shader-visible heap before it", Table->getCapacity(), FirstDescriptor, Capacity);
		throw std::runtime_error("nvrhi: the bindless table does not start at heap index 0");
	}

	FreeList.clear();
	FreeList.reserve(1024);
	NextFresh = 0u;
	InUse = 0u;
}

void CBindlessTable::Shutdown ()
{
	Table = nullptr;
	Layout = nullptr;
	FreeList.clear();
	NextFresh = 0u;
	InUse = 0u;
	NativeHeap = nullptr;
	Device = nullptr;
}

uint32 CBindlessTable::Allocate ()
{
	std::lock_guard lock(Mutex);
	uint32 slot = InvalidDescriptorIndex;
	if (!FreeList.empty())
	{
		slot = FreeList.back();
		FreeList.pop_back();
	}
	else
	{
		// Running out here means the capacity is too small for the scene; it is a hard configuration error rather
		// than something to limp along with.
		frt_assert(NextFresh < Capacity);
		if (NextFresh >= Capacity)
		{
			throw std::runtime_error("Bindless table: every slot is in use");
		}
		slot = NextFresh++;
	}
	++InUse;
	return slot;
}

void CBindlessTable::Free (uint32 Slot)
{
	if (Slot == InvalidDescriptorIndex)
	{
		return;
	}
	std::lock_guard lock(Mutex);
	frt_assert(Slot < Capacity);
	frt_assert(InUse > 0u);
	FreeList.push_back(Slot);
	--InUse;
}

void CBindlessTable::Write (uint32 Slot, nvrhi::BindingSetItem Item)
{
	Item.slot = Slot;
	const bool bWritten = Device->writeDescriptorTable(Table, Item);
	if (!bWritten)
	{
		log::Error("rhi", "error: slot {} of the bindless table ({} slots) was not written (binding type {})", Slot, Capacity,
			static_cast<uint32>(Item.type));
		frt_assert(false);
	}
}

D3D12_CPU_DESCRIPTOR_HANDLE CBindlessTable::GetNativeCpuHandle (uint32 Slot) const
{
	return NativeHeap->getCpuHandleShaderVisible(FirstDescriptor + Slot);
}

D3D12_GPU_DESCRIPTOR_HANDLE CBindlessTable::GetNativeGpuHandle (uint32 Slot) const
{
	return NativeHeap->getGpuHandle(FirstDescriptor + Slot);
}
}
