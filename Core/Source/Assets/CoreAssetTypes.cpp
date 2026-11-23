#include "Assets/AssetTypes.h"

#include <iterator>

#include "Asserts.h"
#include "Assets/Types/DataAssetType.h"
#include "Assets/Types/DataTableType.h"
#include "Assets/Types/RawType.h"


/**
 * Core's asset types (design §6.2, M5 decision 9), registered in this order so that their indices are EAssetTypeIndex's
 * fixed values: M3's eight (0-7), then frt.DataAsset and frt.DataTable. Each but frt.DataAsset has a reflected type of the
 * same name (Reflect/RegisterCoreTypes.cpp), which a record of it carries as its Type; frt.DataAsset takes every reflected
 * type of role DataAsset that no asset type names as its DocumentType. Until M7 (frt.Material) and M10 (the input types)
 * no Core asset type but frt.DataTable is a document type.
 *
 * The three types M6 loads at run time register with their loader (SAssetTypeInfo::Runtime, M6 piece H6): frt.Raw,
 * frt.DataAsset and frt.DataTable take their whole SAssetTypeInfo from their IAssetType (Assets/Types/), so the
 * registered entry and the loader's GetInfo are one description.
 */
namespace frt::assets
{
void RegisterCoreAssetTypes (CAssetTypeRegistry& Registry)
{
	struct SCoreAssetType
	{
		EAssetTypeIndex Index;
		SAssetTypeInfo Info;
	};
	const SCoreAssetType types[] = {
		{ EAssetTypeIndex::Unknown, { .Name = "frt.Unknown" } },
		{ EAssetTypeIndex::Raw, GetRawType().GetInfo() },
		{ EAssetTypeIndex::Texture, { .Name = "frt.Texture" } },
		{ EAssetTypeIndex::Model, { .Name = "frt.Model" } },
		{ EAssetTypeIndex::Mesh, { .Name = "frt.Mesh" } },
		{ EAssetTypeIndex::Material, { .Name = "frt.Material" } },
		{ EAssetTypeIndex::InputActionMap, { .Name = "frt.InputActionMap", .Role = EAssetRole::Primary, .PrimaryAlias = "InputMap" } },
		{ EAssetTypeIndex::InputAction, { .Name = "frt.InputAction" } },
		{ EAssetTypeIndex::DataAsset, GetDataAssetType().GetInfo() },
		{ EAssetTypeIndex::DataTable, GetDataTableType().GetInfo() },
	};
	for (const SCoreAssetType& type : types)
	{
		const EAssetTypeIndex index = Registry.Register(type.Info);
		frt_assert(index == type.Index);
		(void)index;
	}
}
}
