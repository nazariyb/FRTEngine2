#include "Graphics/Render/RHI/DescriptorHeaps.h"


namespace frt::graphics::rhi
{
void CCpuDescriptorHeap::Init (ID3D12Device* Device, D3D12_DESCRIPTOR_HEAP_TYPE Type, uint32 InCapacity)
{
	Capacity = InCapacity;
	D3D12_DESCRIPTOR_HEAP_DESC desc = {};
	desc.Type = Type;
	desc.NumDescriptors = Capacity;
	desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
	THROW_IF_FAILED(Device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&Heap)));
	CpuStart = Heap->GetCPUDescriptorHandleForHeapStart();
	Increment = Device->GetDescriptorHandleIncrementSize(Type);
	NextFresh = 0u;
	FreeList.clear();
}

void CCpuDescriptorHeap::Shutdown ()
{
	Heap.Reset();
	FreeList.clear();
}

uint32 CCpuDescriptorHeap::Allocate ()
{
	if (!FreeList.empty())
	{
		const uint32 index = FreeList.back();
		FreeList.pop_back();
		return index;
	}
	frt_assert(NextFresh < Capacity);
	if (NextFresh >= Capacity)
	{
		throw std::runtime_error("CPU descriptor heap exhausted");
	}
	return NextFresh++;
}

void CCpuDescriptorHeap::Free (uint32 Index)
{
	if (Index != InvalidDescriptorIndex)
	{
		FreeList.push_back(Index);
	}
}

D3D12_CPU_DESCRIPTOR_HANDLE CCpuDescriptorHeap::GetCpuHandle (uint32 Index) const
{
	D3D12_CPU_DESCRIPTOR_HANDLE handle = CpuStart;
	handle.ptr += static_cast<SIZE_T>(Index) * Increment;
	return handle;
}
}
