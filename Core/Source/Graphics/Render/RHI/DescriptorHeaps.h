#pragma once

#include <vector>

#include "Graphics/Render/RHI/RHICommon.h"


namespace frt::graphics::rhi
{
/**
 * CPU-only heap for RTV/DSV descriptors with a free list. Not shader visible, so slots can be
 * rewritten or freed as soon as the CPU stops recording commands that reference them. The
 * shader-visible slots are nvrhi's (CBindlessTable).
 */
class FRT_CORE_API CCpuDescriptorHeap
{
public:
	void Init (ID3D12Device* Device, D3D12_DESCRIPTOR_HEAP_TYPE Type, uint32 Capacity);
	void Shutdown ();

	uint32 Allocate ();
	void Free (uint32 Index);
	D3D12_CPU_DESCRIPTOR_HANDLE GetCpuHandle (uint32 Index) const;

private:
	ComPtr<ID3D12DescriptorHeap> Heap;
	D3D12_CPU_DESCRIPTOR_HANDLE CpuStart = {};
	uint32 Increment = 0u;
	uint32 Capacity = 0u;
	uint32 NextFresh = 0u;
	std::vector<uint32> FreeList;
};
}
