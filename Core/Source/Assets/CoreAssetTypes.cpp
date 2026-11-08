#include "Assets/AssetTypes.h"

#include <iterator>

#include "Asserts.h"


/**
 * Core's asset types (design §6.2, M5 decision 9), registered in this order so that their indices are EAssetTypeIndex's
 * fixed values: M3's eight (0-7), then frt.DataAsset and frt.DataTable. Each but frt.DataAsset has a reflected type of the
 * same name (Reflect/RegisterCoreTypes.cpp), which a record of it carries as its Type; frt.DataAsset takes every reflected
 * type of role DataAsset that no asset type names as its DocumentType. Until M7 (frt.Material) and M10 (the input types)
 * no Core asset type but frt.DataTable is a document type.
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
		{ EAssetTypeIndex::Raw, { .Name = "frt.Raw" } },
		{ EAssetTypeIndex::Texture, { .Name = "frt.Texture" } },
		{ EAssetTypeIndex::Model, { .Name = "frt.Model" } },
		{ EAssetTypeIndex::Mesh, { .Name = "frt.Mesh" } },
		{ EAssetTypeIndex::Material, { .Name = "frt.Material" } },
		{ EAssetTypeIndex::InputActionMap, { .Name = "frt.InputActionMap", .Role = EAssetRole::Primary, .PrimaryAlias = "InputMap" } },
		{ EAssetTypeIndex::InputAction, { .Name = "frt.InputAction" } },
		{ EAssetTypeIndex::DataAsset, { .Name = "frt.DataAsset" } },
		{ EAssetTypeIndex::DataTable, { .Name = "frt.DataTable", .Role = EAssetRole::Primary, .PrimaryAlias = "DataTable",
			.DocumentType = "frt.DataTable", .DocumentBuilder = "DataTable" } },
	};
	for (const SCoreAssetType& type : types)
	{
		const EAssetTypeIndex index = Registry.Register(type.Info);
		frt_assert(index == type.Index);
		(void)index;
	}
}
}
