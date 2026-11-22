#include "Assets/Manager/LoadSet.h"

#include <utility>


// Stage-0 stub (design M6 brief, S0 item 6): a set that holds nothing - every Add and Preload is dropped, so the set is
// always empty and complete. Piece G6 replaces this file with CLoadSet.
namespace frt::assets
{
struct CLoadSet::SImpl
{
	FString Name;
};


CLoadSet::CLoadSet (FStringView Name)
	: Impl(std::make_unique<SImpl>())
{
	Impl->Name = Name;
}

CLoadSet::~CLoadSet () = default;

void CLoadSet::Add (CStreamableHandle&& Handle)
{
	CStreamableHandle dropped(std::move(Handle));
}

void CLoadSet::AddSlot (HAsset /*Slot*/)
{
}

void CLoadSet::Preload (std::span<const SAssetId64> /*Ids*/, ELoadPriority /*Priority*/, std::source_location /*Where*/)
{
}

void CLoadSet::Preload (std::initializer_list<SAssetRefConst> /*Refs*/, ELoadPriority /*Priority*/, std::source_location /*Where*/)
{
}

bool CLoadSet::WaitUntilComplete (double /*TimeoutSeconds*/)
{
	return true;
}

bool CLoadSet::IsComplete () const
{
	return true;
}

float CLoadSet::GetProgress () const
{
	return 1.0f;
}

uint64 CLoadSet::GetResidentBytes () const
{
	return 0u;
}

void CLoadSet::Clear ()
{
}

FStringView CLoadSet::GetName () const noexcept
{
	return Impl->Name;
}

bool CLoadSet::IsEmpty () const noexcept
{
	return true;
}
}
