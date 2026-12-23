#include "Assets/Cook/CookKinds.h"

#include "Assets/AssetTypes.h"
#include "Assets/Registry/RegistryView.h"


namespace frt::assets
{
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
		case EAssetTypeIndex::InputActionMap:   // M10
		case EAssetTypeIndex::InputAction:      // M10
			return ECookKind::Raw;
		default:
			return ECookKind::None;
	}
}
}
