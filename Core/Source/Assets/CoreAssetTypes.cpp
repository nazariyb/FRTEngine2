#include "Assets/AssetTypes.h"

#include <iterator>

#include "Asserts.h"
#include "Assets/Types/DataAssetType.h"
#include "Assets/Types/DataTableType.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/ModelType.h"
#include "Assets/Types/RawType.h"
#include "Assets/Types/TextureType.h"


/**
 * Core's asset types (design §6.2, M5 decision 9), registered in this order so that their indices are EAssetTypeIndex's
 * fixed values: M3's eight (0-7), then frt.DataAsset and frt.DataTable. Each but frt.DataAsset has a reflected type of the
 * same name (Reflect/RegisterCoreTypes.cpp), which a record of it carries as its Type; frt.DataAsset takes every reflected
 * type of role DataAsset that no asset type names as its DocumentType. frt.DataTable, frt.Material, frt.InputActionMap and
 * frt.InputAction are the Core asset types that are document types; the two input types are data assets in all but the name
 * (IsDataAssetKind): frt.DataAsset's builder and loader, with an asset type of their own to be found and cooked by.
 *
 * The types loaded at run time register with their loader (SAssetTypeInfo::Runtime): frt.Raw, frt.DataAsset, the input
 * types and frt.DataTable (M6 piece H6), frt.Material (M7 decision 22), frt.Texture (M8 decision 4) and frt.Model and
 * frt.Mesh (M9a decisions 2, 3: their payloads graphics::SRenderModel and graphics::SMesh from the v10 bump) take their
 * whole SAssetTypeInfo from their IAssetType (Assets/Types/), so the registered entry and the loader's GetInfo are one
 * description. frt.Mesh hands its streams to the GpuGeometry pool the renderer installs and is CPU-only in a host that
 * installs none (the headless ones, M9a decision 37). frt.Material's names DocumentType frt.Material (the Document
 * importer routes `$type: frt.Material` to it), DocumentBuilder Material and its loader, for every host: the headless
 * ones load materials through the same type. frt.Texture's loader, beside it, is every host's too: it hands a texture to
 * the GPU pool the renderer installs (Assets/Types/TextureType.h), and fails it in a host that installs none (the
 * headless ones).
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
		{ EAssetTypeIndex::Texture, GetTextureAssetType().GetInfo() },
		{ EAssetTypeIndex::Model, GetModelAssetType().GetInfo() },
		{ EAssetTypeIndex::Mesh, GetMeshAssetType().GetInfo() },
		{ EAssetTypeIndex::Material, GetMaterialAssetType().GetInfo() },
		{ EAssetTypeIndex::InputActionMap, GetInputActionMapType().GetInfo() },
		{ EAssetTypeIndex::InputAction, GetInputActionType().GetInfo() },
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
