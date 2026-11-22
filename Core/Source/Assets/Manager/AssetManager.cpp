#include "Assets/Manager/AssetManager.h"

#include "Assets/Catalog/Catalog.h"


// Stage-0 stub (design M6 brief, S0 item 6): a front door that resolves nothing, loads nothing and is always idle;
// CEngine's stub instance (S0 item 8) is one of these. Piece K6 replaces this file with CAssetManager over the stage's
// catalog and streamable manager.
namespace frt::assets
{
struct CAssetManager::SImpl
{
	SAssetManagerDesc Desc;
};


CAssetManager::CAssetManager (const SAssetManagerDesc& Desc)
	: Impl(std::make_unique<SImpl>())
{
	Impl->Desc = Desc;
}

CAssetManager::~CAssetManager () = default;

std::optional<SAssetId64> CAssetManager::Resolve (SAssetRefConst /*Ref*/) const
{
	return std::nullopt;
}

std::optional<SAssetId64> CAssetManager::Resolve (FStringView /*Text*/) const
{
	return std::nullopt;
}

bool CAssetManager::ReadRaw (SAssetRefConst /*Ref*/, std::vector<uint8>& Out, std::source_location /*Where*/)
{
	Out.clear();
	return false;
}

HAsset CAssetManager::LoadNowSlot (SAssetRefConst /*Ref*/, std::source_location /*Where*/)
{
	return {};
}

HAsset CAssetManager::LoadNowSlot (FStringView /*Text*/, std::source_location /*Where*/)
{
	return {};
}

HAsset CAssetManager::TryGetSlot (SAssetRefConst /*Ref*/) const
{
	return {};
}

CStreamableManager& CAssetManager::GetStreamableManager ()
{
	return *Impl->Desc.Streamable;
}

const ICatalog& CAssetManager::GetCatalog () const
{
	return *Impl->Desc.Catalog;
}

bool CAssetManager::IsIdle () const
{
	return true;
}

void CAssetManager::DumpLoaded (FString& /*Out*/) const
{
}

void CAssetManager::ExplainResidency (SAssetId64 /*Id*/, FString& /*Out*/) const
{
}
}
