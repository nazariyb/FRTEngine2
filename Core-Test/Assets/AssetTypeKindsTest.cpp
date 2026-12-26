// The predicates over asset types that several places ask (Assets/AssetTypes.h): IsDataAssetKind, by the registered entry, and
// IsSubAssetOnlyType, which must answer what the importer table says without reading it (a package has no importers).
#include <algorithm>
#include <vector>

#include <gtest/gtest.h>

#include "Assets/AssetTypes.h"
#include "Assets/Manager/ManagerTestTypes.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Reflect/TypeRegistry.h"
#include "TestCommon.h"


namespace frt::assets
{
namespace
{
// Among Core's: frt.DataAsset, and the input types, whose documents the DataAsset builder cooks under asset types of their own.
TEST(AssetTypeKindsTest, FrtDataAssetAndTheInputTypesAreTheDataAssetKindsAmongCoresTypes)
{
	const CAssetTypeRegistry& registry = CAssetTypeRegistry::Get();
	for (uint32 i = 0u; i <= static_cast<uint32>(EAssetTypeIndex::DataTable); ++i)
	{
		const EAssetTypeIndex type = static_cast<EAssetTypeIndex>(i);
		const bool bExpected = type == EAssetTypeIndex::DataAsset || type == EAssetTypeIndex::InputActionMap
			|| type == EAssetTypeIndex::InputAction;
		EXPECT_EQ(IsDataAssetKind(type), bExpected) << registry.Get(type).Name;
	}
	EXPECT_FALSE(IsDataAssetKind(EAssetTypeIndex::Invalid));
}

// A type is a data asset kind by its registered entry: a DocumentType, and the DataAsset builder, named or by default.
TEST(AssetTypeKindsTest, ADocumentTypeOfTheDataAssetBuilderIsADataAssetKind)
{
	CAssetTypeRegistry& registry = CAssetTypeRegistry::Get();
	const auto add = [&registry] (FStringView Name, FStringView DocumentType, FStringView DocumentBuilder)
	{
		SAssetTypeInfo info;
		info.Name = Name;
		info.DocumentType = DocumentType;
		info.DocumentBuilder = DocumentBuilder;
		return registry.Register(info);
	};
	const EAssetTypeIndex byDefault = add("AssetTypeKindsTest.Default", "AssetTypeKindsTest.DefaultDocument", {});
	const EAssetTypeIndex named = add("AssetTypeKindsTest.Named", "AssetTypeKindsTest.NamedDocument", "DataAsset");
	const EAssetTypeIndex own =
		add("AssetTypeKindsTest.Own", "AssetTypeKindsTest.OwnDocument", "AssetTypeKindsTest.Builder");
	const EAssetTypeIndex none = add("AssetTypeKindsTest.None", {}, {});
	for (const EAssetTypeIndex type : { byDefault, named, own, none })
	{
		ASSERT_NE(type, EAssetTypeIndex::Invalid) << registry.GetLastErrorText();
	}
	EXPECT_TRUE(IsDataAssetKind(byDefault));
	EXPECT_TRUE(IsDataAssetKind(named));
	EXPECT_FALSE(IsDataAssetKind(own));
	EXPECT_FALSE(IsDataAssetKind(none)) << "no document, so nothing the DataAsset builder reads";
}

// The importer table's main types, of every importer and every extension that decides one, are what is not sub-asset-only.
TEST(AssetTypeKindsTest, SubAssetOnlyTypesAreTheOnesNoImporterMakesAFileOf)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());

	std::vector<reflect::TypeId> mainTypes;
	const auto markMain = [&mainTypes] (EAssetTypeIndex AssetType)
	{
		if (const reflect::TypeId type = GetReflectedTypeOf(AssetType); type != reflect::InvalidTypeId)
		{
			mainTypes.push_back(type);
		}
	};
	for (const SImporterDesc& importer : GetImporters())
	{
		markMain(importer.MainType);
		for (const FStringLiteral extension : importer.Extensions)
		{
			FString name("a");   // GetMainType needs a stem before the extension
			name += extension;
			markMain(importer.GetMainType(name.View()));
		}
	}

	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	uint32 mains = 0u;
	for (uint32 i = 0u; i < registry.GetCount(); ++i)
	{
		const reflect::TypeId type = static_cast<reflect::TypeId>(i);
		const bool bMain = std::find(mainTypes.begin(), mainTypes.end(), type) != mainTypes.end();
		mains += bMain ? 1u : 0u;
		EXPECT_EQ(IsSubAssetOnlyType(type), !bMain) << registry.Get(type)->Name;
	}
	EXPECT_GE(mains, 4u) << "textures, models, materials and tables at least";
	EXPECT_TRUE(IsSubAssetOnlyType(GetReflectedTypeOf(EAssetTypeIndex::Mesh)));
	EXPECT_FALSE(IsSubAssetOnlyType(GetReflectedTypeOf(EAssetTypeIndex::Texture)));
	EXPECT_TRUE(IsSubAssetOnlyType(types.Weapon)) << "a module's type";
	EXPECT_TRUE(IsSubAssetOnlyType(reflect::InvalidTypeId));
}
}
}
