#include "Graphics/Render/RHI/GpuHeapAllocator.h"


// Placement heaps (GpuHeapAllocator.h; M9a decision 28). S0b's stub of H9's file: nothing is placed ("arrives with H9"):
// every Allocate answers no range and no heap, so CDevice creates nothing placed before H9 (its placement path asserts no
// allocator is passed until then).
namespace frt::graphics::rhi
{
struct CGpuRangeAllocator::SImpl
{
	uint64 BlockBytes = GpuHeapBlockBytes;
};

CGpuRangeAllocator::CGpuRangeAllocator (uint64 BlockBytes)
	: Impl(std::make_unique<SImpl>())
{
	Impl->BlockBytes = BlockBytes;
}

CGpuRangeAllocator::~CGpuRangeAllocator () = default;

CGpuRangeAllocator::SAllocation CGpuRangeAllocator::Allocate (uint64 /*Bytes*/, uint64 /*Alignment*/)
{
	return SAllocation {};
}

bool CGpuRangeAllocator::Free (const SGpuHeapRange& /*Range*/)
{
	return false;
}

void CGpuRangeAllocator::ReleaseHeap (uint32 /*Heap*/) {}

SGpuHeapAllocatorStats CGpuRangeAllocator::GetStats () const
{
	return SGpuHeapAllocatorStats {};
}

uint64 CGpuRangeAllocator::GetBlockBytes () const noexcept
{
	return Impl->BlockBytes;
}


struct CGpuHeapAllocator::SImpl
{
	FString Name;
};

CGpuHeapAllocator::CGpuHeapAllocator (nvrhi::IDevice& /*Device*/, FStringView Name, uint64 /*BlockBytes*/)
	: Impl(std::make_unique<SImpl>())
{
	Impl->Name = FString(Name);
}

CGpuHeapAllocator::~CGpuHeapAllocator () = default;

CGpuHeapAllocator::SPlacement CGpuHeapAllocator::Allocate (const nvrhi::MemoryRequirements& /*Requirements*/)
{
	return SPlacement {};
}

void CGpuHeapAllocator::Free (const SGpuHeapRange& /*Range*/) {}

FStringView CGpuHeapAllocator::GetName () const noexcept
{
	return Impl->Name;
}

SGpuHeapAllocatorStats CGpuHeapAllocator::GetStats () const
{
	return SGpuHeapAllocatorStats {};
}
}
