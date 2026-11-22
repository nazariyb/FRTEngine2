#include "Assets/Runtime/StreamableManager.h"

#include <utility>


// Stage-0 stub (design M6 brief, S0 item 3): every handle is an empty request - complete, without failures or ids - and
// a callback never runs. Piece G6 replaces this file with the request table's handle.
namespace frt::assets
{
CStreamableHandle::CStreamableHandle (CStreamableHandle&& Other) noexcept
	: Index(std::exchange(Other.Index, 0u))
	, Generation(std::exchange(Other.Generation, 0u))
{}

CStreamableHandle& CStreamableHandle::operator= (CStreamableHandle&& Other) noexcept
{
	if (this != &Other)
	{
		Release();
		Index = std::exchange(Other.Index, 0u);
		Generation = std::exchange(Other.Generation, 0u);
	}
	return *this;
}

CStreamableHandle::~CStreamableHandle ()
{
	Release();
}

bool CStreamableHandle::IsValid () const noexcept
{
	return Generation != 0u;
}

bool CStreamableHandle::IsComplete () const
{
	return true;
}

bool CStreamableHandle::HasFailures () const
{
	return false;
}

float CStreamableHandle::GetProgress () const
{
	return 1.0f;
}

void CStreamableHandle::SetPriority (ELoadPriority /*Priority*/)
{
}

void CStreamableHandle::Release ()
{
	Index = 0u;
	Generation = 0u;
}

void CStreamableHandle::Cancel ()
{
	Release();
}

bool CStreamableHandle::WaitUntilComplete (double /*TimeoutSeconds*/)
{
	return true;
}

uint32 CStreamableHandle::GetNum () const
{
	return 0u;
}

SAssetId64 CStreamableHandle::GetId (uint32 /*Index*/) const
{
	return {};
}

HAsset CStreamableHandle::GetSlot (uint32 /*Index*/) const
{
	return {};
}

void CStreamableHandle::OnComplete (TUniqueFunction<void (CStreamableHandle&)> /*Callback*/)
{
}

FStringView CStreamableHandle::GetDebugName () const
{
	return {};
}

CStreamableHandle CStreamableHandle::Combine (std::span<CStreamableHandle> /*Handles*/)
{
	return {};
}
}
