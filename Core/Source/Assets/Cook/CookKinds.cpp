#include "Assets/Cook/CookKinds.h"

#include "Assets/AssetTypes.h"
#include "Assets/Registry/RegistryView.h"


namespace frt::assets
{
namespace
{
// The line formats of version 1, which only their own importer reads and no builder takes.
bool IsLegacyInputFile (FStringView MountPath) noexcept
{
	return MountPath.EndsWith<ESearchCase::IgnoreCaseAscii>(".frtinputmap") || MountPath.EndsWith<ESearchCase::IgnoreCaseAscii>(".frtinputaction");
}
}

ECookKind GetCookKind (const SAssetData& Data) noexcept
{
	switch (Data.AssetType)
	{
		case EAssetTypeIndex::Raw:
		case EAssetTypeIndex::DataAsset:
		case EAssetTypeIndex::DataTable:
		case EAssetTypeIndex::Material:   // M7
		case EAssetTypeIndex::Texture:    // M8
		case EAssetTypeIndex::Model:      // M9a
		case EAssetTypeIndex::Mesh:       // M9a
			return ECookKind::Cooked;
		case EAssetTypeIndex::InputActionMap:
		case EAssetTypeIndex::InputAction:
			return IsLegacyInputFile(Data.MountPath) ? ECookKind::Raw : ECookKind::Cooked;
		default:
			return ECookKind::None;
	}
}
}
