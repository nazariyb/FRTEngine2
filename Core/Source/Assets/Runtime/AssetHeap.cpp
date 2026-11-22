#include "Assets/Runtime/AssetHeap.h"

#include <utility>

#include "Asserts.h"


// Stage-0 stub (design M6 brief, S0 item 3): CAssetHeap allocates nothing - Allocate returns an empty block - so no block
// ever exists and every block operation is the empty block's; the counters stay zero and IsLiveRange is always false.
// Piece B6 replaces this file with the heap.
namespace frt::assets
{
struct SAssetHeapBlock::SHeader
{
};

struct CAssetHeap::SImpl
{
};


SAssetHeapBlock::SAssetHeapBlock (const SAssetHeapBlock& Other) noexcept
	: Header(Other.Header)
{
	frt_assert(Header == nullptr);   // not implemented until B6: no block exists
}

SAssetHeapBlock::SAssetHeapBlock (SAssetHeapBlock&& Other) noexcept
	: Header(std::exchange(Other.Header, nullptr))
{}

SAssetHeapBlock& SAssetHeapBlock::operator= (const SAssetHeapBlock& Other) noexcept
{
	Header = Other.Header;
	frt_assert(Header == nullptr);   // not implemented until B6
	return *this;
}

SAssetHeapBlock& SAssetHeapBlock::operator= (SAssetHeapBlock&& Other) noexcept
{
	Header = std::exchange(Other.Header, nullptr);
	return *this;
}

SAssetHeapBlock::~SAssetHeapBlock ()
{
	frt_assert(Header == nullptr);   // not implemented until B6
}

void SAssetHeapBlock::Reset () noexcept
{
	Header = nullptr;
}

void* SAssetHeapBlock::GetData () const noexcept
{
	return nullptr;
}

uint64 SAssetHeapBlock::GetSize () const noexcept
{
	return 0u;
}

SAssetHeapTag SAssetHeapBlock::GetTag () const noexcept
{
	return {};
}

uint32 SAssetHeapBlock::GetRefCount () const noexcept
{
	return 0u;
}


CAssetHeap& CAssetHeap::Get ()
{
	static CAssetHeap heap;
	return heap;
}

CAssetHeap::CAssetHeap ()
	: Impl(std::make_unique<SImpl>())
{}

CAssetHeap::~CAssetHeap () = default;

SAssetHeapBlock CAssetHeap::Allocate (uint64 /*Bytes*/, uint32 /*Align*/, const SAssetHeapTag& /*Tag*/)
{
	return {};
}

SAssetHeapCounters CAssetHeap::GetTotal () const noexcept
{
	return {};
}

SAssetHeapCounters CAssetHeap::GetClassCounters (EAssetHeapClass /*Class*/) const noexcept
{
	return {};
}

SAssetHeapCounters CAssetHeap::GetAssetTypeCounters (uint16 /*AssetType*/) const noexcept
{
	return {};
}

SAssetHeapCounters CAssetHeap::GetLoadSetCounters (uint32 /*LoadSet*/) const noexcept
{
	return {};
}

bool CAssetHeap::IsLiveRange (const void* /*Address*/, uint64 /*Bytes*/) noexcept
{
	return false;
}

void CAssetHeap::EnableLiveTracking () noexcept
{
}
}
