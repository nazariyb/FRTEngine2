// The registry's shared declarations (M3 wave 0): the mount-path helpers every piece splits and joins paths
// with, the static asset-type table (TypeIds and tag keys the importers emit), the importer table's
// extension claims (longest match, the portable fold, unavailable importers), and the frozen derivations
// that end up in snapshots and records - MakeAnalyzeStamp and the provisional id - each pinned to a known
// answer and recomputed from the formula its header documents.
#include <gtest/gtest.h>

#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <type_traits>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetTypes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/Discovery/ScanTypes.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/RuleTypes.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace sharedtypestest
{
// A Component ([G1]): never a document $type.
struct SArmor
{
	int32 Rating = 1;
};


// A data asset, for contrast.
struct SCrate
{
	int32 Slots = 4;
};
}


FRT_DECLARE_TYPE(sharedtypestest::SArmor, "SharedTypesTest.Armor");
FRT_DECLARE_TYPE(sharedtypestest::SCrate, "SharedTypesTest.Crate");
FRT_REFLECT_STRUCT(sharedtypestest::SArmor, meta::Role(reflect::ETypeRole::Component))
	FRT_FIELD(Rating)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(sharedtypestest::SCrate, meta::DataAsset)
	FRT_FIELD(Slots)
FRT_REFLECT_END()


namespace
{
struct SSplitResult
{
	bool bOk = false;
	FString MountName;
	FString Relative;
};


SSplitResult Split (FStringView Path)
{
	SSplitResult result;
	FStringView mountName = "untouched";
	FStringView relative = "untouched";
	result.bOk = SplitMountPath(Path, mountName, relative);
	result.MountName = FString(mountName);
	result.Relative = FString(relative);
	return result;
}

FStringView ImporterNameForFile (FStringView FileName)
{
	const SImporterDesc* importer = FindImporterForFile(FileName);
	return importer ? FStringView(importer->Name) : FStringView("<none>");
}
}


// ---------------- Mount paths ----------------

TEST(SharedTypesTest, SplitMountPathSeparatesTheMountNameFromTheRelativePart)
{
	SSplitResult split = Split("/Project/A/b.png");
	EXPECT_TRUE(split.bOk);
	EXPECT_EQ(split.MountName, "Project");
	EXPECT_EQ(split.Relative, "A/b.png");

	split = Split("/Plugin.Foliage/Trees/Oak.gltf");
	EXPECT_TRUE(split.bOk);
	EXPECT_EQ(split.MountName, "Plugin.Foliage");
	EXPECT_EQ(split.Relative, "Trees/Oak.gltf");

	// A mount root has an empty relative part.
	split = Split("/Engine");
	EXPECT_TRUE(split.bOk);
	EXPECT_EQ(split.MountName, "Engine");
	EXPECT_EQ(split.Relative, "");

	split = Split("/Project/Текстури/Камінь 漢字.png");
	EXPECT_TRUE(split.bOk);
	EXPECT_EQ(split.MountName, "Project");
	EXPECT_EQ(split.Relative, "Текстури/Камінь 漢字.png");
}

TEST(SharedTypesTest, SplitMountPathRejectsPathsThatNameNoMount)
{
	for (const FStringView path : { "", "/", "//A", "Project/A", "A" })
	{
		const SSplitResult split = Split(path);
		EXPECT_FALSE(split.bOk) << path;
		EXPECT_EQ(split.MountName, "untouched") << path;
		EXPECT_EQ(split.Relative, "untouched") << path;
	}
}

TEST(SharedTypesTest, JoinMountPathIsTheInverseOfSplit)
{
	EXPECT_EQ(JoinMountPath("Project", "A/b.png"), "/Project/A/b.png");
	EXPECT_EQ(JoinMountPath("Engine", ""), "/Engine");
	EXPECT_EQ(JoinMountPath("Project", "Текстури/Камінь.png"), "/Project/Текстури/Камінь.png");

	for (const FStringView path : { "/Project/A/b.png", "/Engine", "/Plugin.X/a", "/Project/Ü/ß.png" })
	{
		const SSplitResult split = Split(path);
		ASSERT_TRUE(split.bOk) << path;
		EXPECT_EQ(JoinMountPath(split.MountName, split.Relative), path);
	}

	EXPECT_EQ(MakeChildMountPath("/Project", "A"), "/Project/A");
	EXPECT_EQ(MakeChildMountPath("/Project/A", "b.png"), "/Project/A/b.png");
	EXPECT_EQ(MakeChildMountPath("/Project/A", "B/c.png"), "/Project/A/B/c.png");
}

TEST(SharedTypesTest, WellFormedMountPathsHaveNoEmptyOrDotSegments)
{
	for (const FStringView path : {
		"/Project", "/Project/A", "/Project/A/b.png", "/Plugin.X/a.b/c..d/.e", "/Project/漢字/ї.png", "/Project/...",
		"/Project/a.", "/Project/ space "
	})
	{
		EXPECT_TRUE(IsWellFormedMountPath(path)) << path;
	}
	for (const FStringView path : {
		"", "/", "//", "Project", "Project/A", "/Project/", "/Project//A", "//Project", "/Project/A/",
		"/Project/./A", "/Project/../A", "/Project/A/.", "/Project/A/..", "/.", "/..", "/./A"
	})
	{
		EXPECT_FALSE(IsWellFormedMountPath(path)) << path;
	}
}

TEST(SharedTypesTest, ParentAndLeafWalkTheSegments)
{
	EXPECT_EQ(GetMountPathParent("/Project/A/b.png"), "/Project/A");
	EXPECT_EQ(GetMountPathParent("/Project/A"), "/Project");
	EXPECT_EQ(GetMountPathParent("/Project"), "");
	EXPECT_EQ(GetMountPathParent("/"), "");
	EXPECT_EQ(GetMountPathParent(""), "");
	EXPECT_EQ(GetMountPathParent("/Project/Текстури/Камінь.png"), "/Project/Текстури");

	EXPECT_EQ(GetMountPathLeaf("/Project/A/b.png"), "b.png");
	EXPECT_EQ(GetMountPathLeaf("/Project/A"), "A");
	EXPECT_EQ(GetMountPathLeaf("/Project"), "Project");
	EXPECT_EQ(GetMountPathLeaf("/Project/Текстури/Камінь 漢字.png"), "Камінь 漢字.png");
	// Parent + "/" + Leaf rebuilds every path below a mount root.
	for (const FStringView path : { "/Project/A/b.png", "/Project/A", "/Engine/Fonts/Roboto.ttf" })
	{
		EXPECT_EQ(MakeChildMountPath(GetMountPathParent(path), GetMountPathLeaf(path)), path);
	}
}

TEST(SharedTypesTest, MountPathHelpersTakeNoLabel)
{
	// A label may hold '/' (glTF names do) and '#', so the helpers would split inside it: unsupported input.
	const FStringView labelled = "/Project/Models/Box.gltf#mesh:Armature/Body";
	EXPECT_EQ(GetMountPathLeaf(labelled), "Body");
	EXPECT_EQ(GetMountPathParent(labelled), "/Project/Models/Box.gltf#mesh:Armature");

	// Callers split the label off at the end of the file's mount path, which they know from the record ('#'
	// is legal in file names, so searching for it would cut "a#b.png" short).
	const FStringView file = "/Project/Models/Box.gltf";
	ASSERT_TRUE(labelled.StartsWith(file));
	EXPECT_EQ(labelled.RightChop(file.Len() + 1u), "mesh:Armature/Body");
	EXPECT_EQ(GetMountPathLeaf(labelled.Left(file.Len())), "Box.gltf");
	EXPECT_EQ(GetMountPathParent(labelled.Left(file.Len())), "/Project/Models");
	EXPECT_EQ(GetMountPathLeaf("/Project/a#b.png"), "a#b.png");
}

TEST(SharedTypesTest, ResolveMountPathCollapsesRelativeReferences)
{
	const auto resolve = [] (FStringView Folder, FStringView Reference) -> FString
	{
		const std::optional<FString> path = ResolveMountPath(Folder, Reference);
		return path ? *path : FString("<none>");
	};

	EXPECT_EQ(resolve("/Project/Models", "Box.bin"), "/Project/Models/Box.bin");
	EXPECT_EQ(resolve("/Project/Models", "./Box.bin"), "/Project/Models/Box.bin");
	EXPECT_EQ(resolve("/Project/Models", "Textures/Rock.png"), "/Project/Models/Textures/Rock.png");
	EXPECT_EQ(resolve("/Project/Models", "../Textures/Rock.png"), "/Project/Textures/Rock.png");
	EXPECT_EQ(resolve("/Project/Models/Box", "../../Rock.png"), "/Project/Rock.png");
	EXPECT_EQ(resolve("/Project/Models", "A/../B/./c.png"), "/Project/Models/B/c.png");
	EXPECT_EQ(resolve("/Project/Models", "A//B/c.png"), "/Project/Models/A/B/c.png");
	EXPECT_EQ(resolve("/Project/Models", "Textures\\Rock.png"), "/Project/Models/Textures/Rock.png");
	EXPECT_EQ(resolve("/Project/Models", "..\\Rock.png"), "/Project/Rock.png");
	EXPECT_EQ(resolve("/Project/Models", "Текстури/Камінь 漢字.png"), "/Project/Models/Текстури/Камінь 漢字.png");
	EXPECT_EQ(resolve("/Project", "Rock.png"), "/Project/Rock.png");
	EXPECT_EQ(resolve("/Project/Models", "Textures/"), "/Project/Models/Textures");
	EXPECT_EQ(resolve("/Project/Models", "."), "/Project/Models");
	EXPECT_EQ(resolve("/Project/Models", ".."), "/Project");
	EXPECT_EQ(resolve("/Project/Models", "...png"), "/Project/Models/...png");

	// A leading separator makes the reference absolute: its first segment is the mount name.
	EXPECT_EQ(resolve("/Project/Models", "/Engine/Textures/White.png"), "/Engine/Textures/White.png");
	EXPECT_EQ(resolve("/Project/Models", "\\Engine\\Textures\\White.png"), "/Engine/Textures/White.png");
	EXPECT_EQ(resolve("/Project/Models", "/Project/A/../B.png"), "/Project/B.png");
	EXPECT_EQ(resolve("/Project/Models", "/Project"), "/Project");
	EXPECT_EQ(resolve("/Project/Models", "/Project/"), "/Project");

	// Never above the mount root, never a malformed result.
	for (const auto& [folder, reference] : std::initializer_list<std::pair<FStringView, FStringView>> {
		{ "/Project", ".." }, { "/Project", "../Engine/x.png" }, { "/Project/Models", "../../x.png" },
		{ "/Project/Models", "A/../../../x.png" }, { "/Project/Models", "/Project/../Engine/x.png" },
		{ "/Project/Models", "" }, { "/Project/Models", "/" }, { "/Project/Models", "//Engine/x" },
		{ "/Project/Models", "/../x" }, { "/Project/Models", "/./x" }, { "Project/Models", "x.png" },
		{ "/Project/", "x.png" }, { "", "x.png" }
	})
	{
		EXPECT_EQ(resolve(folder, reference), "<none>") << folder << " + " << reference;
	}

	for (const FStringView reference : { "a", "a/b", "../a", "./a/./b/..", "/Engine/a/b", "\\x\\y" })
	{
		const std::optional<FString> path = ResolveMountPath("/Project/Models", reference);
		ASSERT_TRUE(path.has_value()) << reference;
		EXPECT_TRUE(IsWellFormedMountPath(*path)) << *path;
	}
}


// ---------------- Provisional ids ----------------

TEST(SharedTypesTest, ProvisionalGuidIsTheDerivedPathGuid)
{
	const FStringView path = "/Project/Textures/Rock.png";
	EXPECT_EQ(MakeProvisionalGuid(path), MakeDerivedGuid(SGuid(), "path", path));
	EXPECT_EQ(MakeProvisionalGuid(path).ToString(), "85828d1c8b9786f5894c92299e9e25c5");
	EXPECT_EQ(MakeProvisionalGuid(path).GetVersion(), 8u);

	// The spelling on disk is the input: a PATH001 pair gets two ids.
	EXPECT_NE(MakeProvisionalGuid("/Project/Textures/rock.png"), MakeProvisionalGuid(path));
	EXPECT_NE(MakeProvisionalGuid("/Engine/Textures/Rock.png"), MakeProvisionalGuid(path));
}


// ---------------- Asset types ----------------

TEST(SharedTypesTest, AssetTypeIndicesAreFrozen)
{
	// Decision 9: Core registers its asset types in EAssetTypeIndex order, M3's eight first; short names are derived.
	const CAssetTypeRegistry& registry = CAssetTypeRegistry::Get();
	ASSERT_GE(registry.GetCount(), 10u);
	const FStringView names[] = {
		"frt.Unknown", "frt.Raw", "frt.Texture", "frt.Model", "frt.Mesh", "frt.Material", "frt.InputActionMap",
		"frt.InputAction", "frt.DataAsset", "frt.DataTable"
	};
	const FStringView shortNames[] = {
		"Unknown", "Raw", "Texture", "Model", "Mesh", "Material", "InputActionMap", "InputAction", "DataAsset",
		"DataTable"
	};
	for (uint32 i = 0u; i < std::size(names); ++i)
	{
		const SAssetTypeEntry& entry = registry.Get(static_cast<EAssetTypeIndex>(i));
		EXPECT_EQ(entry.Name, names[i]);
		EXPECT_EQ(entry.ShortName, shortNames[i]);
		EXPECT_EQ(entry.Index, static_cast<EAssetTypeIndex>(i));
	}
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::Texture), 2u);
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::InputAction), 7u);
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::DataTable), 9u);

	// The primaries and the one document type.
	EXPECT_EQ(registry.Get(EAssetTypeIndex::InputActionMap).Role, EAssetRole::Primary);
	EXPECT_EQ(registry.Get(EAssetTypeIndex::InputActionMap).PrimaryAlias, "InputMap");
	EXPECT_EQ(registry.Get(EAssetTypeIndex::DataTable).Role, EAssetRole::Primary);
	EXPECT_EQ(registry.Get(EAssetTypeIndex::DataTable).PrimaryAlias, "DataTable");
	EXPECT_EQ(registry.Get(EAssetTypeIndex::DataTable).DocumentType, "frt.DataTable");
	EXPECT_EQ(registry.Get(EAssetTypeIndex::Texture).Role, EAssetRole::Secondary);
	EXPECT_TRUE(registry.Get(EAssetTypeIndex::DataAsset).DocumentType.IsEmpty());

	// An index outside the table is frt.Unknown.
	EXPECT_EQ(registry.Get(EAssetTypeIndex::Invalid).Name, "frt.Unknown");
	EXPECT_FALSE(registry.IsValid(EAssetTypeIndex::Invalid));
}

TEST(SharedTypesTest, CoreAssetTypesHaveSameNamedReflectedTypesExceptDataAsset)
{
	// The reflected TypeIds are resolved by name (core_types), never assumed equal to the asset-type indices.
	const reflect::SCoreTypeIds& core = reflect::core_types::Get();
	const std::pair<EAssetTypeIndex, reflect::TypeId> pairs[] = {
		{ EAssetTypeIndex::Unknown, core.Unknown },
		{ EAssetTypeIndex::Raw, core.Raw },
		{ EAssetTypeIndex::Texture, core.Texture },
		{ EAssetTypeIndex::Model, core.Model },
		{ EAssetTypeIndex::Mesh, core.Mesh },
		{ EAssetTypeIndex::Material, core.Material },
		{ EAssetTypeIndex::InputActionMap, core.InputActionMap },
		{ EAssetTypeIndex::InputAction, core.InputAction },
		{ EAssetTypeIndex::DataTable, core.DataTable }
	};
	for (const auto& [assetType, type] : pairs)
	{
		ASSERT_NE(type, reflect::InvalidTypeId);
		EXPECT_EQ(GetReflectedTypeOf(assetType), type) << CAssetTypeRegistry::Get().Get(assetType).Name;
		EXPECT_EQ(GetTypeName(type), CAssetTypeRegistry::Get().Get(assetType).Name);
		EXPECT_EQ(GetDefaultAssetType(type), assetType);
	}
	EXPECT_EQ(GetReflectedTypeOf(EAssetTypeIndex::DataAsset), reflect::InvalidTypeId);
	EXPECT_EQ(CAssetTypeRegistry::Get().FindByDocumentType(core.DataTable), EAssetTypeIndex::DataTable);
	EXPECT_FALSE(CAssetTypeRegistry::Get().FindByDocumentType(core.Texture).has_value());
	EXPECT_FALSE(IsRecordType(reflect::CTypeRegistry::Get().Find("int32").Type));   // builtins are no record types
	EXPECT_EQ(GetDefaultAssetType(reflect::InvalidTypeId), EAssetTypeIndex::Unknown);
}

TEST(SharedTypesTest, AssetTypesHaveTheirM3TagKeys)
{
	// The import-facts types' keys equal M3's static table key by key: name, ETagType, flags, order.
	const auto keys = [] (reflect::TypeId Type)
	{
		std::vector<std::tuple<FString, ETagType, ETagFlags>> out;
		for (const reflect::STagKeyInfo& key : GetTagKeys(Type))
		{
			out.emplace_back(FString(key.Name), key.Type, key.Flags);
		}
		return out;
	};
	using FKeys = std::vector<std::tuple<FString, ETagType, ETagFlags>>;
	const reflect::SCoreTypeIds& core = reflect::core_types::Get();
	EXPECT_EQ(
		keys(core.Texture),
		(FKeys {
			{ "Width", ETagType::Int64, ETagFlags::None },
			{ "Height", ETagType::Int64, ETagFlags::None },
			{ "Channels", ETagType::Int64, ETagFlags::None },
			{ "HasAlpha", ETagType::Bool, ETagFlags::None }
		}));
	EXPECT_EQ(
		keys(core.Model),
		(FKeys {
			{ "MeshCount", ETagType::Int64, ETagFlags::None },
			{ "MaterialCount", ETagType::Int64, ETagFlags::None },
			{ "ImageCount", ETagType::Int64, ETagFlags::None },
			{ "VertexCount", ETagType::Int64, ETagFlags::None },
			{ "TriangleCount", ETagType::Int64, ETagFlags::None },
			{ "BlenderVersion", ETagType::Name, ETagFlags::None }   // M9c decision 35: appended, so no key's index moved
		}));
	EXPECT_EQ(
		keys(core.Mesh),
		(FKeys {
			{ "VertexCount", ETagType::Int64, ETagFlags::None },
			{ "TriangleCount", ETagType::Int64, ETagFlags::None }
		}));
	// The input types are data assets: their searchable fields are their keys (Input/InputActionData.h).
	EXPECT_EQ(
		keys(core.InputActionMap),
		(FKeys {
			{ "Actions.Name", ETagType::Name, ETagFlags::MultiValue },
			{ "Actions.Action", ETagType::AssetRef, ETagFlags::MultiValue }
		}));
	EXPECT_EQ(keys(core.InputAction), (FKeys { { "Kind", ETagType::Enum, ETagFlags::None } }));
	EXPECT_TRUE(keys(core.Unknown).empty());
	EXPECT_TRUE(keys(core.Raw).empty());
	EXPECT_TRUE(keys(core.DataTable).empty());
	// frt.Material is no import-facts type since M7 (decision 2): a data asset whose fields are its keys
	// (Core-Test/Graphics/MaterialDataTest.cpp checks them), so a texture's key such as Width is none of them (below).

	EXPECT_EQ(FindTagKey(core.Texture, "height"), 1u);
	EXPECT_EQ(FindTagKey(core.Model, "TriangleCount"), 4u);
	EXPECT_EQ(FindTagKey(core.Model, "BlenderVersion"), 5u);
	EXPECT_FALSE(FindTagKey(core.Texture, "MeanColor").has_value());
	EXPECT_FALSE(FindTagKey(core.Material, "Width").has_value());
}

TEST(SharedTypesTest, AssetTypeLookupTakesDottedFormerThenShortNamesUnderTheFold)
{
	const CAssetTypeRegistry& registry = CAssetTypeRegistry::Get();
	EXPECT_EQ(registry.Find("frt.Texture"), EAssetTypeIndex::Texture);
	EXPECT_EQ(registry.Find("FRT.TEXTURE"), EAssetTypeIndex::Texture);
	EXPECT_EQ(registry.Find("Texture"), EAssetTypeIndex::Texture);
	EXPECT_EQ(registry.Find("texture"), EAssetTypeIndex::Texture);
	EXPECT_EQ(registry.Find("inputactionmap"), EAssetTypeIndex::InputActionMap);
	EXPECT_EQ(registry.Find("frt.InputAction"), EAssetTypeIndex::InputAction);
	EXPECT_EQ(registry.Find("frt.unknown"), EAssetTypeIndex::Unknown);
	EXPECT_EQ(registry.Find("DataAsset"), EAssetTypeIndex::DataAsset);

	EXPECT_FALSE(registry.Find("").has_value());
	EXPECT_FALSE(registry.Find("frt.").has_value());
	EXPECT_FALSE(registry.Find("Textures").has_value());
	EXPECT_FALSE(registry.Find("game.Texture").has_value());
	EXPECT_FALSE(registry.Find("frt.Texture.Psd").has_value());
}

TEST(SharedTypesTest, ExactTypeLookupTakesTheStoredDottedNameOnly)
{
	// What a snapshot, journal or image stored: the dotted name byte for byte, never a short name or another case.
	const CAssetTypeRegistry& registry = CAssetTypeRegistry::Get();
	EXPECT_EQ(registry.FindExact("frt.Texture"), EAssetTypeIndex::Texture);
	EXPECT_EQ(registry.FindExact("frt.Unknown"), EAssetTypeIndex::Unknown);
	EXPECT_FALSE(registry.FindExact("Texture").has_value());
	EXPECT_FALSE(registry.FindExact("frt.texture").has_value());
	EXPECT_FALSE(registry.FindExact("game.Hero").has_value());
}

TEST(SharedTypesTest, ALocalAssetTypeRegistryRefusesMalformedAndTakenNamesAndIsIdempotent)
{
	CAssetTypeRegistry registry;
	RegisterCoreAssetTypes(registry);
	RegisterCoreAssetTypes(registry);   // idempotent: the same indices, nothing added
	EXPECT_EQ(registry.GetCount(), 10u);

	const FStringView formers[] = { "Game.OldWeapon" };
	const EAssetTypeIndex weapon = registry.Register(SAssetTypeInfo { .Name = "Game.Weapon", .FormerNames = formers });
	EXPECT_EQ(weapon, static_cast<EAssetTypeIndex>(10u));
	EXPECT_EQ(registry.Register(SAssetTypeInfo { .Name = "Game.Weapon" }), weapon);
	EXPECT_EQ(registry.FindExact("Game.OldWeapon"), weapon);
	EXPECT_EQ(registry.Find("game.oldweapon"), weapon);
	EXPECT_EQ(registry.Find("Weapon"), weapon);

	EXPECT_EQ(registry.Register(SAssetTypeInfo { .Name = "Game.OldWeapon" }), EAssetTypeIndex::Invalid);
	EXPECT_TRUE(registry.GetLastErrorText().Contains("former name"));
	// Find matches under the portable fold: a name or former name another entry has in another case is refused.
	EXPECT_EQ(registry.Register(SAssetTypeInfo { .Name = "game.weapon" }), EAssetTypeIndex::Invalid);
	EXPECT_TRUE(registry.GetLastErrorText().Contains("another case")) << FString(registry.GetLastErrorText()).CStr();
	EXPECT_EQ(registry.Register(SAssetTypeInfo { .Name = "GAME.OLDWEAPON" }), EAssetTypeIndex::Invalid);
	const FStringView foldedFormer[] = { "frt.texture" };
	EXPECT_EQ(
		registry.Register(SAssetTypeInfo { .Name = "Game.Other", .FormerNames = foldedFormer }),
		EAssetTypeIndex::Invalid);
	const FStringView repeatedFormers[] = { "Game.Old", "game.old" };
	EXPECT_EQ(
		registry.Register(SAssetTypeInfo { .Name = "Game.Other", .FormerNames = repeatedFormers }),
		EAssetTypeIndex::Invalid);
	EXPECT_EQ(registry.Find("Game.Weapon"), weapon);
	EXPECT_EQ(registry.Register(SAssetTypeInfo { .Name = "not a name" }), EAssetTypeIndex::Invalid);
	EXPECT_EQ(registry.Register(SAssetTypeInfo { .Name = "" }), EAssetTypeIndex::Invalid);
	const FStringView taken[] = { "frt.Texture" };
	EXPECT_EQ(
		registry.Register(SAssetTypeInfo { .Name = "Game.Other", .FormerNames = taken }), EAssetTypeIndex::Invalid);
	EXPECT_EQ(registry.GetCount(), 11u);

	// Fixed storage: a full table refuses with a message that says so.
	for (uint32 i = registry.GetCount(); i < CAssetTypeRegistry::MaxAssetTypes; ++i)
	{
		ASSERT_NE(
			registry.Register(SAssetTypeInfo { .Name = FString::Format("Game.T{}", i).View() }),
			EAssetTypeIndex::Invalid);
	}
	EXPECT_EQ(registry.Register(SAssetTypeInfo { .Name = "Game.OneTooMany" }), EAssetTypeIndex::Invalid);
	EXPECT_TRUE(registry.GetLastErrorText().Contains("full"));
}

TEST(SharedTypesTest, AComponentTypeNamedAsADocumentTypeResolvesToNoAssetType)
{
	// Addendum [G1]: a type of role Component is never a document $type (TYPE001 "wrong role"), so no asset type routes it,
	// whatever an asset type names as its DocumentType; a data asset named the same way does route.
	const test::CScopedTestTypes types {
		test::TypeDescOf<sharedtypestest::SArmor>(), test::TypeDescOf<sharedtypestest::SCrate>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId armor = test::CScopedTestTypes::Find<sharedtypestest::SArmor>();
	const reflect::TypeId crate = test::CScopedTestTypes::Find<sharedtypestest::SCrate>();
	ASSERT_EQ(reflect::CTypeRegistry::Get().Get(armor)->Role, reflect::ETypeRole::Component);
	CAssetTypeRegistry registry;
	RegisterCoreAssetTypes(registry);
	const EAssetTypeIndex armorAsset = registry.Register(
		SAssetTypeInfo { .Name = "SharedTypesTest.ArmorAsset", .DocumentType = "SharedTypesTest.Armor" });
	const EAssetTypeIndex crateAsset = registry.Register(
		SAssetTypeInfo { .Name = "SharedTypesTest.CrateAsset", .DocumentType = "SharedTypesTest.Crate" });
	ASSERT_NE(armorAsset, EAssetTypeIndex::Invalid);
	ASSERT_NE(crateAsset, EAssetTypeIndex::Invalid);
	EXPECT_EQ(registry.FindByDocumentType(armor), std::nullopt);
	EXPECT_EQ(registry.FindByDocumentType(crate), crateAsset);
	// The process-wide resolution too: a component is no asset.
	EXPECT_EQ(GetDefaultAssetType(armor), EAssetTypeIndex::Unknown);
	EXPECT_EQ(GetDefaultAssetType(crate), EAssetTypeIndex::DataAsset);
}

TEST(SharedTypesTest, TheAssetStemIsTheNameUpToItsFirstDot)
{
	// §10.2, M5 decision 21: the stem ends at the first dot, whatever the extensions.
	EXPECT_EQ(GetAssetStem("Wood.frtmat.yml"), "Wood");
	EXPECT_EQ(GetAssetStem("IAM_Editor.frtinputmap"), "IAM_Editor");
	EXPECT_EQ(GetAssetStem("Rock.Albedo.PNG"), "Rock");
	EXPECT_EQ(GetAssetStem("Ammo.table.csv"), "Ammo");
	EXPECT_EQ(GetAssetStem("Level.frt"), "Level");
	EXPECT_EQ(GetAssetStem("notes.v2.txt"), "notes");
	EXPECT_EQ(GetAssetStem("Makefile"), "Makefile");
	EXPECT_EQ(GetAssetStem("trailing."), "trailing");
	EXPECT_EQ(GetAssetStem(".gitkeep"), ".gitkeep");   // leading dots belong to the name
	EXPECT_EQ(GetAssetStem(".png"), ".png");
	EXPECT_EQ(GetAssetStem(".hidden.png"), ".hidden");
	EXPECT_EQ(GetAssetStem(""), "");
	EXPECT_EQ(GetMountNameOf("/Project/A/b.png"), "Project");
	EXPECT_EQ(GetMountNameOf("/Project#x"), "Project");
	EXPECT_EQ(GetMountNameOf("Project/A"), "");
}


// ---------------- Importers ----------------

TEST(SharedTypesTest, ImportersClaimTheirExtensionsUnderTheFold)
{
	EXPECT_EQ(ImporterNameForFile("Rock.png"), "Texture");
	EXPECT_EQ(ImporterNameForFile("Rock.PNG"), "Texture");
	EXPECT_EQ(ImporterNameForFile("Камінь.JpEg"), "Texture");
	EXPECT_EQ(ImporterNameForFile("a.jpg"), "Texture");
	EXPECT_EQ(ImporterNameForFile("a.tga"), "Texture");
	EXPECT_EQ(ImporterNameForFile("a.bmp"), "Texture");
	EXPECT_EQ(ImporterNameForFile("Sponza.gltf"), "Model.Gltf");
	EXPECT_EQ(ImporterNameForFile("Sponza.GLB"), "Model.Gltf");
	EXPECT_EQ(ImporterNameForFile("Brick.frtmat.yml"), "Material.Legacy");
	EXPECT_EQ(ImporterNameForFile("Brick.FrtMat.YML"), "Material.Legacy");
	EXPECT_EQ(ImporterNameForFile("Player.frtinputmap"), "Input.Legacy");
	EXPECT_EQ(ImporterNameForFile("Jump.frtinputaction"), "Input.Legacy");
	// A path works as well as a name: only its end is read.
	EXPECT_EQ(ImporterNameForFile("/Project/Textures/Rock.png"), "Texture");

	// Nothing claims these.
	for (const FStringView name :
		{ "readme.md", "a.yml", "Assets.yml", "a.png.txt", "png", "a.frtmat", "a.frtmat.yaml", "a.gltf.bak", "" })
	{
		EXPECT_EQ(ImporterNameForFile(name), "<none>") << name;
	}
}

TEST(SharedTypesTest, ImporterClaimsMatchTheWholeLongestExtension)
{
	// The longest claimed extension the name ends with decides, and only the end counts.
	EXPECT_EQ(ImporterNameForFile("a.png.frtmat.yml"), "Material.Legacy");
	EXPECT_EQ(ImporterNameForFile("a.frtmat.yml.png"), "Texture");
	EXPECT_EQ(ImporterNameForFile("a.frtinputmap.gltf"), "Model.Gltf");

	// Something must precede the extension: a dot-name claims nothing (and is a built-in exclude anyway).
	EXPECT_EQ(ImporterNameForFile(".png"), "<none>");
	EXPECT_EQ(ImporterNameForFile(".frtmat.yml"), "<none>");   // the whole name is the extension
	EXPECT_EQ(ImporterNameForFile("x.frtmat.yml"), "Material.Legacy");
	EXPECT_EQ(ImporterNameForFile("/Project/.png"), "<none>");

	// The main type follows the extension where the importer has more than one.
	const SImporterDesc* input = FindImporter("Input.Legacy");
	ASSERT_NE(input, nullptr);
	EXPECT_EQ(input->GetMainType("Player.frtinputmap"), EAssetTypeIndex::InputActionMap);
	EXPECT_EQ(input->GetMainType("Jump.FRTINPUTACTION"), EAssetTypeIndex::InputAction);
	const SImporterDesc* texture = FindImporter("Texture");
	ASSERT_NE(texture, nullptr);
	EXPECT_EQ(texture->GetMainType("Rock.png"), EAssetTypeIndex::Texture);
	EXPECT_EQ(FindImporter("Model.Gltf")->GetMainType("Box.glb"), EAssetTypeIndex::Model);
	EXPECT_EQ(FindImporter("Material.Legacy")->GetMainType("Brick.frtmat.yml"), EAssetTypeIndex::Material);
	EXPECT_EQ(FindImporter("Raw")->GetMainType("Roboto.ttf"), EAssetTypeIndex::Raw);
}

TEST(SharedTypesTest, TheDccImportersAreAvailableAndClaimTheirFiles)
{
	// One line per importer (M9c: the pieces that implemented them flipped them one at a time; since M9c's piece M no Core
	// importer is unavailable, and a .blend is Model.Blender's whether or not Blender is found: decision 36).
	ASSERT_NE(FindImporter("Texture.Psd"), nullptr);
	ASSERT_NE(FindImporter("Texture.Krita"), nullptr);
	ASSERT_NE(FindImporter("Model.Blender"), nullptr);
	EXPECT_TRUE(FindImporter("Texture.Psd")->bAvailable);     // M9c piece X
	EXPECT_TRUE(FindImporter("Texture.Krita")->bAvailable);   // M9c piece X
	EXPECT_TRUE(FindImporter("Model.Blender")->bAvailable);   // M9c piece M
	EXPECT_TRUE(FindImporter("Document")->bAvailable);        // M5: .frt documents
	EXPECT_TRUE(FindImporter("DataTable.Csv")->bAvailable);   // M5: CSV tables, claimed through a rule or a meta only
	EXPECT_EQ(ImporterNameForFile("Level.frt"), "Document");
	EXPECT_EQ(ImporterNameForFile("Rock.psd"), "Texture.Psd");
	EXPECT_EQ(ImporterNameForFile("Rock.kra"), "Texture.Krita");
	EXPECT_EQ(ImporterNameForFile("Rock.ora"), "Texture.Krita");
	EXPECT_EQ(ImporterNameForFile("Ship.blend"), "Model.Blender");
	EXPECT_EQ(ImporterNameForFile("Ammo.csv"), "<none>");

	// The later importers share the settings of the ones they extend (§3.5.2).
	EXPECT_EQ(FindImporter("Texture.Psd")->GetSettings(), FindImporter("Texture")->GetSettings());
	EXPECT_EQ(FindImporter("Texture.Krita")->GetSettings(), FindImporter("Texture")->GetSettings());
	ASSERT_NE(FindImporter("Model.Blender")->GetSettings(), nullptr);
	EXPECT_EQ(FindImporter("Model.Blender")->GetSettings()->TypeName, FStringView("frt.BlenderSettings"));   // M9c decision 31: derived from Model.Gltf's
	EXPECT_TRUE(FindImporter("DataTable.Csv")->Extensions.empty());
	EXPECT_TRUE(FindImporter("Raw")->Extensions.empty());
	EXPECT_TRUE(FindImporter("Raw")->bAvailable);
}

TEST(SharedTypesTest, ImporterNamesAreFoldedAndTheTableIsConsistent)
{
	EXPECT_EQ(FindImporter("texture"), FindImporter("Texture"));
	EXPECT_EQ(FindImporter("MODEL.GLTF"), FindImporter("Model.Gltf"));
	EXPECT_EQ(FindImporter("texture.psd"), FindImporter("Texture.Psd"));
	EXPECT_EQ(FindImporter("Gltf"), nullptr);
	EXPECT_EQ(FindImporter(""), nullptr);
	EXPECT_EQ(FindImporter("Material"), nullptr);   // the M7 builder, not an importer

	const std::span<const SImporterDesc> importers = GetImporters();
	EXPECT_EQ(importers.size(), 10u);
	std::set<SGuid> versions;
	std::set<FString, SStringLessIgnoreCase> names;
	bool bSeenUnavailable = false;
	for (const SImporterDesc& importer : importers)
	{
		EXPECT_TRUE(importer.AnalyzeVersion.IsValid()) << importer.Name;
		EXPECT_EQ(importer.AnalyzeVersion.GetVersion(), 4u) << importer.Name;
		EXPECT_TRUE(versions.insert(importer.AnalyzeVersion).second) << importer.Name;
		EXPECT_TRUE(names.insert(FString(importer.Name)).second) << importer.Name;
		for (const FStringLiteral extension : importer.Extensions)
		{
			EXPECT_TRUE(extension.StartsWith('.') && extension.Len() > 1u) << extension;
			EXPECT_EQ(extension, FString(extension).FoldCase()) << extension;
		}
		// Available importers come first.
		EXPECT_FALSE(bSeenUnavailable && importer.bAvailable) << importer.Name;
		bSeenUnavailable = bSeenUnavailable || !importer.bAvailable;
	}
}

TEST(SharedTypesTest, SettingsTypesHaveTheirM3FieldsAndDefaults)
{
	const SSettingsSchema* texture = FindImporter("Texture")->GetSettings();
	ASSERT_NE(texture, nullptr);
	EXPECT_EQ(texture->Name, "Texture");
	ASSERT_EQ(texture->Fields.size(), 5u);
	EXPECT_EQ(texture->Fields[0].Name, "ColorSpace");
	EXPECT_EQ(texture->Fields[0].Default, "Srgb");
	EXPECT_EQ(texture->Fields[0].EnumValues.size(), 3u);
	EXPECT_EQ(texture->Fields[1].Name, "Mips");
	EXPECT_EQ(texture->Fields[2].Name, "Compression");
	EXPECT_EQ(texture->Fields[3].Name, "MaxSize");
	EXPECT_EQ(texture->Fields[3].Kind, ETagType::Int64);
	EXPECT_EQ(texture->Fields[3].Default, "0");
	EXPECT_EQ(texture->Fields[4].Name, "Variants") << "M8 decision 26, appended";
	EXPECT_EQ(texture->Fields[4].Kind, ETagType::String);
	EXPECT_EQ(texture->Fields[4].Default, "");
	EXPECT_EQ(FindSettingsField(*texture, "colorspace"), 0);
	EXPECT_EQ(FindSettingsField(*texture, "MaxSize"), 3);
	EXPECT_EQ(FindSettingsField(*texture, "Hierarchy"), -1);

	const SSettingsSchema* gltf = FindImporter("Model.Gltf")->GetSettings();
	ASSERT_NE(gltf, nullptr);
	EXPECT_EQ(gltf->Name, "Model.Gltf");
	ASSERT_EQ(gltf->Fields.size(), 3u);
	EXPECT_EQ(gltf->Fields[0].Name, "Hierarchy");
	EXPECT_EQ(gltf->Fields[0].Default, "Flatten");
	EXPECT_EQ(gltf->Fields[1].Name, "Tangents");
	EXPECT_EQ(gltf->Fields[1].Default, "Generate");
	EXPECT_EQ(gltf->Fields[2].Name, "ScaleFactor");
	EXPECT_EQ(gltf->Fields[2].Kind, ETagType::Double);
	EXPECT_EQ(gltf->Fields[2].Default, "1");

	// Every Texture field changes Analyze since M8 (decision 25), every Model.Gltf field since M9a (decision 11), and an Enum
	// field's default is one of its values.
	EXPECT_TRUE(texture->bAllAnalyzeRelevant);
	EXPECT_TRUE(gltf->bAllAnalyzeRelevant);
	for (const SSettingsSchema* table : { texture, gltf })
	{
		for (const SSettingsField& field : table->Fields)
		{
			EXPECT_TRUE(field.bAnalyzeRelevant) << field.Name;
			if (field.Kind == ETagType::Enum)
			{
				bool bDefaultListed = false;
				for (const FStringView value : field.EnumValues)
				{
					bDefaultListed = bDefaultListed || value == field.Default;
				}
				EXPECT_TRUE(bDefaultListed) << field.Name;
			}
			else
			{
				EXPECT_TRUE(field.EnumValues.empty()) << field.Name;
			}
		}
	}
	EXPECT_EQ(FindImporter("Material.Legacy")->GetSettings(), nullptr);
}


// ---------------- Analyze stamps ----------------

TEST(SharedTypesTest, AnalyzeStampIsXxh3OfTheVersionAndTheLittleEndianHash)
{
	const std::optional<SGuid> version = SGuid::Parse("8615e3393e8f45ea9aa1ba548b0997ef");
	ASSERT_TRUE(version.has_value());
	const uint64 analyzeHash = 0x0123456789ABCDEFull;

	uint8 bytes[24] = {};
	for (uint32 i = 0u; i < 16u; ++i)
	{
		bytes[i] = version->Bytes[i];
	}
	const uint8 hashBytes[8] = { 0xEF, 0xCD, 0xAB, 0x89, 0x67, 0x45, 0x23, 0x01 };
	for (uint32 i = 0u; i < 8u; ++i)
	{
		bytes[16u + i] = hashBytes[i];
	}
	EXPECT_EQ(MakeAnalyzeStamp(*version, analyzeHash), hash::Xxh3_64(bytes));

	// Frozen: a change re-analyzes every file of every project.
	EXPECT_EQ(MakeAnalyzeStamp(*version, analyzeHash), 0x68A9C73F34B6EC88ull);
	EXPECT_EQ(MakeAnalyzeStamp(*version, 0u), 0x3B1FE50FDC88252Dull);
	EXPECT_EQ(MakeAnalyzeStamp(SGuid(), 0u), 0x743DF94EE4C78A2Aull);

	EXPECT_NE(MakeAnalyzeStamp(*version, 1u), MakeAnalyzeStamp(*version, 0u));
	// That GUID was the Texture importer's from M3 to M7; M8's Analyze declares variants (decision 25): a new one.
	EXPECT_EQ(
		FindImporter("Texture")->AnalyzeVersion, SGuid::Parse("99f8af0eb39542119d481c8a22ad29f5").value_or(SGuid {}));
}

// M9c decision 38: the stamp's tool term. ToolTerm 0 is the stamp of before M9c exactly - a fixed GUID and hash written here,
// not an importer's (whose AnalyzeVersion a piece may move) - and so is the record stamp of an importer without an external
// tool; a nonzero term (a tool's availability: 1 available, 2 not) hashes its eight bytes after the 24, and each differs.
// Seen failing with the term hashed whatever its value (the 0 case moved).
TEST(SharedTypesTest, AnAnalyzeStampWithoutAToolTermIsTheStampOfBeforeTheToolTerm)
{
	const std::optional<SGuid> version = SGuid::Parse("8615e3393e8f45ea9aa1ba548b0997ef");
	ASSERT_TRUE(version.has_value());
	const uint64 analyzeHash = 0x0123456789ABCDEFull;
	EXPECT_EQ(MakeAnalyzeStamp(*version, analyzeHash, 0u), MakeAnalyzeStamp(*version, analyzeHash));
	EXPECT_EQ(MakeAnalyzeStamp(*version, analyzeHash, 0u), 0x68A9C73F34B6EC88ull);   // computed once, before the tool term

	uint8 bytes[32] = {};
	for (uint32 i = 0u; i < 16u; ++i)
	{
		bytes[i] = version->Bytes[i];
	}
	for (uint32 i = 0u; i < 8u; ++i)
	{
		bytes[16u + i] = static_cast<uint8>(analyzeHash >> (8u * i));
	}
	bytes[24] = 1u;
	EXPECT_EQ(MakeAnalyzeStamp(*version, analyzeHash, 1u), hash::Xxh3_64(bytes));
	bytes[24] = 2u;
	EXPECT_EQ(MakeAnalyzeStamp(*version, analyzeHash, 2u), hash::Xxh3_64(bytes));
	EXPECT_NE(MakeAnalyzeStamp(*version, analyzeHash, 1u), MakeAnalyzeStamp(*version, analyzeHash, 0u));
	EXPECT_NE(MakeAnalyzeStamp(*version, analyzeHash, 2u), MakeAnalyzeStamp(*version, analyzeHash, 1u));

	// The record stamp of every Core importer without an external tool (every one but Model.Blender, whose row names Blender
	// since M9c's piece M) is the stamp without a term.
	for (const SImporterDesc& importer : GetImporters())
	{
		if (GetExternalTool(importer).IsEmpty())
		{
			EXPECT_EQ(
				MakeRecordAnalyzeStamp(importer, analyzeHash), MakeAnalyzeStamp(importer.AnalyzeVersion, analyzeHash))
				<< importer.Name.GetData();
		}
	}
}

// M9c decision 31: frt.BlenderSettings derives from frt.GltfSettings, and its schema lists the three inherited fields at the
// indices they have in Model.Gltf's schema (so a rule's or preset's field index means the same field in both), then its four
// own, every one Analyze-relevant. Seen failing with BuildSchema reading the type's own fields only (the four alone).
TEST(SharedTypesTest, BlenderSettingsListTheGltfFieldsFirstAtTheirIndicesThenTheirOwn)
{
	const SSettingsSchema* const gltf = FindImporter("Model.Gltf")->GetSettings();
	const SSettingsSchema* const blender = FindImporter("Model.Blender")->GetSettings();
	ASSERT_NE(gltf, nullptr);
	ASSERT_NE(blender, nullptr);
	EXPECT_EQ(blender->TypeName, FStringView("frt.BlenderSettings"));
	EXPECT_EQ(blender->Name, FStringView("Model.Blender"));
	ASSERT_EQ(gltf->Fields.size(), 3u);
	ASSERT_EQ(blender->Fields.size(), 7u);
	for (uint32 i = 0u; i < gltf->Fields.size(); ++i)
	{
		EXPECT_EQ(blender->Fields[i].Name, gltf->Fields[i].Name) << i;
		EXPECT_EQ(blender->Fields[i].Kind, gltf->Fields[i].Kind) << i;
		EXPECT_EQ(blender->Fields[i].Default, gltf->Fields[i].Default) << i;
		EXPECT_EQ(FindSettingsField(*blender, gltf->Fields[i].Name), static_cast<int32>(i));
	}
	const std::tuple<FStringView, ETagType, FStringView> own[] = {
		{ "Scene", ETagType::String, "" },
		{ "Collection", ETagType::String, "" },
		{ "ApplyModifiers", ETagType::Bool, "true" },
		{ "IncludeHidden", ETagType::Bool, "false" },
	};
	for (uint32 i = 0u; i < std::size(own); ++i)
	{
		const SSettingsField& field = blender->Fields[3u + i];
		EXPECT_EQ(field.Name, std::get<0>(own[i])) << i;
		EXPECT_EQ(field.Kind, std::get<1>(own[i])) << i;
		EXPECT_EQ(field.Default.View(), std::get<2>(own[i])) << i;
	}
	for (const SSettingsField& field : blender->Fields)
	{
		EXPECT_TRUE(field.bAnalyzeRelevant) << FString(field.Name).CStr();
	}
	EXPECT_TRUE(blender->bAllAnalyzeRelevant);
	EXPECT_NE(blender, gltf) << "a schema of its own";
	EXPECT_EQ(reflect::CTypeRegistry::Get().Get(blender->Type)->Base, gltf->Type)
		<< "frt.GltfSettings is its reflected base";
}


// ---------------- The rest of the vocabulary ----------------

TEST(SharedTypesTest, DiagnosticCodesSpellTheSpecsCodes)
{
	EXPECT_EQ(FormatDiagnosticCode(Path001), "PATH001");
	EXPECT_EQ(FormatDiagnosticCode(Path002), "PATH002");
	EXPECT_EQ(FormatDiagnosticCode(Path003), "PATH003");
	EXPECT_EQ(FormatDiagnosticCode(Rule001), "RULE001");
	EXPECT_EQ(FormatDiagnosticCode(Rule002), "RULE002");
	EXPECT_EQ(FormatDiagnosticCode(Ref006), "REF006");
	EXPECT_EQ(FormatDiagnosticCode(Ref007), "REF007");
	// M5's, every one: a misspelt constant would compile, and the docs coverage step checks only the documented name.
	EXPECT_EQ(FormatDiagnosticCode(Type001), "TYPE001");
	EXPECT_EQ(FormatDiagnosticCode(Type002), "TYPE002");
	EXPECT_EQ(FormatDiagnosticCode(Type003), "TYPE003");
	EXPECT_EQ(FormatDiagnosticCode(Type004), "TYPE004");
	EXPECT_EQ(FormatDiagnosticCode(Type005), "TYPE005");
	EXPECT_EQ(FormatDiagnosticCode(Data001), "DATA001");
	EXPECT_EQ(FormatDiagnosticCode(Data002), "DATA002");
	EXPECT_EQ(FormatDiagnosticCode(Data003), "DATA003");
	EXPECT_EQ(FormatDiagnosticCode(Data004), "DATA004");
	EXPECT_EQ(FormatDiagnosticCode(Data005), "DATA005");
	EXPECT_EQ(FormatDiagnosticCode(Data006), "DATA006");
	EXPECT_EQ(FormatDiagnosticCode(Data007), "DATA007");
	EXPECT_EQ(FormatDiagnosticCode(Data008), "DATA008");
	EXPECT_EQ(FormatDiagnosticCode(Row001), "ROW001");
	EXPECT_EQ(FormatDiagnosticCode(Ref002), "REF002");
	EXPECT_EQ(FormatDiagnosticCode(Ref003), "REF003");
	EXPECT_EQ(FormatDiagnosticCode(Ref004), "REF004");
	EXPECT_EQ(FormatDiagnosticCode(Ref009), "REF009");
	EXPECT_EQ(FormatDiagnosticCode(Name001), "NAME001");
	EXPECT_EQ(FormatDiagnosticCode(Name003), "NAME003");
	EXPECT_EQ(FormatDiagnosticCode(Rule003), "RULE003");
	EXPECT_EQ(FormatDiagnosticCode(Cook004), "COOK004");
	EXPECT_EQ(FormatDiagnosticCode(Meta010), "META010");
}

TEST(SharedTypesTest, FlagEnumsCombineAndTest)
{
	const EDepFlags flags = EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared;
	EXPECT_TRUE(HasAnyFlags(flags, EDepFlags::Path));
	EXPECT_TRUE(HasAllFlags(flags, EDepFlags::Build | EDepFlags::Declared));
	EXPECT_FALSE(HasAllFlags(flags, EDepFlags::Build | EDepFlags::Hard));
	EXPECT_FALSE(HasAnyFlags(flags, EDepFlags::Hard | EDepFlags::Unresolved));
	EXPECT_FALSE(HasAnyFlags(flags, EDepFlags {}));
	EXPECT_EQ(
		static_cast<uint16>(flags & ~EDepFlags::Path), static_cast<uint16>(EDepFlags::Build | EDepFlags::Declared));

	ERecordFlags record {};
	record |= ERecordFlags::Primary;
	record |= ERecordFlags::LegacyReferences;
	EXPECT_EQ(static_cast<uint16>(record), 0x0101u);
	record &= ~ERecordFlags::Primary;
	EXPECT_EQ(record, ERecordFlags::LegacyReferences);

	// The spec's values (§5.2), which snapshots will store. M5 renamed CookToRuntime to CookTag (one name for the
	// ship-this-tag flag, as reflection's EFieldFlags::CookTag) and added TagsPending, which is never persisted.
	EXPECT_EQ(static_cast<uint16>(ETagFlags::CookTag), 2u);
	EXPECT_EQ(static_cast<uint16>(ERecordFlags::TypeExcluded), 1u << 10u);
	EXPECT_EQ(static_cast<uint16>(ERecordFlags::TagsPending), 1u << 11u);
	EXPECT_EQ(static_cast<uint16>(EDepFlags::Code), 1u << 9u);
}

// The asset-type indices Core registers in this order (M5 decision 9): frt.Unknown ... frt.InputAction keep M3's numbers.
TEST(SharedTypesTest, CoreAssetTypeIndicesAreFrozen)
{
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::Unknown), 0u);
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::Raw), 1u);
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::Texture), 2u);
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::Model), 3u);
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::Mesh), 4u);
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::Material), 5u);
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::InputActionMap), 6u);
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::InputAction), 7u);
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::DataAsset), 8u);
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::DataTable), 9u);
	EXPECT_EQ(static_cast<uint16>(EAssetTypeIndex::Invalid), 0xFFFFu);
	static_assert(!std::is_convertible_v<EAssetTypeIndex, reflect::TypeId>, "the two id spaces must not mix");
}

TEST(SharedTypesTest, RecordIdsAndTagValuesHaveUsefulDefaults)
{
	const SRecordId none;
	EXPECT_FALSE(none.IsValid());
	const SRecordId sub { 0x80000005u, 3u };
	EXPECT_TRUE(sub.IsValid());
	EXPECT_TRUE(sub.IsSubEntry());
	EXPECT_FALSE((SRecordId { 5u, 3u }).IsSubEntry());
	EXPECT_NE(sub, (SRecordId { 0x80000005u, 4u }));

	EXPECT_EQ(STagValue::FromInt64(-3).AsInt64(), -3);
	EXPECT_EQ(STagValue::FromDouble(0.25).AsDouble(), 0.25);
	EXPECT_TRUE(STagValue::FromBool(true).AsBool());
	EXPECT_EQ(STagValue::FromName("Button").Type, ETagType::Name);
	EXPECT_EQ(STagValue::FromName("Button").Text, "Button");
	EXPECT_EQ(STagValue::FromString("Камінь").Type, ETagType::String);
	EXPECT_EQ(STagValue::FromInt64(7), STagValue::FromInt64(7));
	EXPECT_NE(STagValue::FromInt64(7), STagValue::FromDouble(7.0));

	// An untyped query literal: Compile types it per key; a quoted one stays text.
	const STagValue literal = STagValue::FromLiteral("4096", false);
	EXPECT_EQ(literal.Type, ETagType::None);
	EXPECT_TRUE(literal.IsLiteral());
	EXPECT_FALSE(literal.IsQuotedLiteral());
	EXPECT_TRUE(STagValue::FromLiteral("1", true).IsQuotedLiteral());
	EXPECT_TRUE(STagValue::FromLiteral("", true).IsLiteral());
	EXPECT_FALSE(STagValue().IsLiteral());
	EXPECT_FALSE(STagValue::FromName("Button").IsLiteral());
	EXPECT_NE(STagValue::FromLiteral("1", true), STagValue::FromLiteral("1", false));

	SRegistryDelta delta;
	EXPECT_TRUE(delta.IsEmpty());
	delta.ProblemClears.push_back(SProblemsClear { "/Project/A", EProblemSource::Scan });
	EXPECT_FALSE(delta.IsEmpty());
	delta.ProblemClears.clear();
	delta.FileUpserts.push_back(SFileUpsert { "/Project/Rock.png" });
	EXPECT_FALSE(delta.IsEmpty());
	EXPECT_EQ(SMountUpsert().Id, InvalidMountId);
	EXPECT_FALSE(delta.FileUpserts[0].Meta.has_value())
		<< "keeps the stored meta columns; a new row starts PendingMeta";
	EXPECT_EQ(SFileMetaState().State, EMetaState::PendingMeta);
	EXPECT_EQ(delta.FileUpserts[0].Class, EFileClass::Unclaimed);
	EXPECT_FALSE(delta.FileUpserts[0].ContentHash.has_value());

	const SEffectiveFileSettings effective;
	EXPECT_EQ(effective.Importer, nullptr);
	EXPECT_EQ(effective.CookRule, ECookRule::Auto);
	const SScanBatch batch;
	EXPECT_TRUE(batch.Folders.empty());
	EXPECT_EQ(SScanFolder().Parent, ~0u);
	EXPECT_EQ(SScanFolder().Scope, nullptr);
}


namespace
{
// Every name round-trips through TryParse and is the C++ identifier; values are unique. Plain enums list
// every value from 0 in order; flag enums one single bit per entry.
template <typename E>
void ExpectNamesRoundTrip (bool bFlags, size_t ExpectedCount)
{
	const auto& entries = enum_::TEnumTraits<E>::Entries;
	EXPECT_EQ(entries.size(), ExpectedCount);
	std::set<FString> names;
	std::set<uint64> values;
	for (size_t i = 0u; i < entries.size(); ++i)
	{
		const auto& [value, name] = entries[i];
		const uint64 bits = static_cast<uint64>(value);
		EXPECT_FALSE(name.IsEmpty());
		EXPECT_TRUE(names.insert(FString(name)).second) << name;
		EXPECT_TRUE(values.insert(bits).second) << name;
		EXPECT_EQ(enum_::ToString(value), name);
		E parsed {};
		EXPECT_TRUE(enum_::TryParse(name, &parsed)) << name;
		EXPECT_EQ(parsed, value) << name;
		if (bFlags)
		{
			EXPECT_TRUE(bits != 0u && (bits & (bits - 1u)) == 0u) << name;
		}
		else
		{
			EXPECT_EQ(bits, i) << name;
		}
	}
}
}


TEST(SharedTypesTest, RegistryEnumsHaveTextNames)
{
	ExpectNamesRoundTrip<EFileClass>(false, 6u);
	ExpectNamesRoundTrip<EMetaState>(false, 5u);
	ExpectNamesRoundTrip<ETagType>(false, 9u);
	ExpectNamesRoundTrip<ECookRule>(false, 5u);
	ExpectNamesRoundTrip<EImportStatus>(false, 4u);
	ExpectNamesRoundTrip<ECompare>(false, 12u);
	ExpectNamesRoundTrip<EExists>(false, 3u);
	ExpectNamesRoundTrip<ERecordScope>(false, 4u);
	ExpectNamesRoundTrip<EProblemSource>(false, 7u);
	ExpectNamesRoundTrip<EScanFileState>(false, 4u);
	ExpectNamesRoundTrip<ERecordFlags>(true, 15u);   // M9a decision 10: NoBuild; M9c decisions 30, 45: LabelsPending, Embedded
	ExpectNamesRoundTrip<ETagFlags>(true, 5u);
	ExpectNamesRoundTrip<EDepFlags>(true, 10u);

	// The spellings every piece prints and parses.
	EXPECT_EQ(enum_::ToString(ECookRule::Auto), "Auto");   // the rule files' spelling, everywhere
	EXPECT_EQ(enum_::ToString(EImportStatus::AnalyzeFailed), "AnalyzeFailed");
	EXPECT_EQ(enum_::ToString(EFileClass::Unclaimed), "Unclaimed");
	EXPECT_EQ(enum_::ToString(ERecordFlags::LegacyReferences), "LegacyReferences");
	EXPECT_EQ(enum_::ToString(ERecordFlags::TagsPending), "TagsPending");
	EXPECT_EQ(enum_::ToString(ERecordFlags::NoBuild), "NoBuild");
	EXPECT_EQ(enum_::ToString(ERecordFlags::LabelsPending), "LabelsPending");
	EXPECT_EQ(enum_::ToString(ERecordFlags::Embedded), "Embedded");
	EXPECT_EQ(static_cast<uint16>(ERecordFlags::LabelsPending), 1u << 13u);   // persisted: pinned
	EXPECT_EQ(static_cast<uint16>(ERecordFlags::Embedded), 1u << 14u);
	EXPECT_EQ(enum_::ToString(ETagFlags::CookTag), "CookTag");
	EXPECT_EQ(enum_::ToString(EDepFlags::Unresolved), "Unresolved");
	EXPECT_EQ(enum_::ToString(ECompare::Match), "Match");
	ECookRule rule = ECookRule::Always;
	EXPECT_FALSE(enum_::TryParse("Default", &rule));   // no alias: one name per value
	EXPECT_EQ(rule, ECookRule::Always);
	EXPECT_TRUE(enum_::TryParse("editoronly", &rule));
	EXPECT_EQ(rule, ECookRule::EditorOnly);
	// A combination has no single name: flags print bit by bit.
	EXPECT_TRUE(enum_::ToString(EDepFlags::Build | EDepFlags::Path).IsEmpty());
}

// M9a decision 12 (piece S0b): every Core importer has a row of the columns beyond SImporterDesc, in table order, and its
// Translate builder is that row's; the dev-only seam gives one more importer (a test's) a Translate step with a version of
// its own, for its scope only, and names that one importer alone.
TEST(SharedTypesTest, EveryCoreImporterHasATableRowAndTheSeamAddsATranslateStepForItsScope)
{
	for (const SImporterDesc& importer : GetImporters())
	{
		const SImporterTableRow* row = FindImporterTableRow(importer.Name);
		ASSERT_NE(row, nullptr) << importer.Name.GetData();
		EXPECT_EQ(FStringView(row->Importer), FStringView(importer.Name));
		EXPECT_EQ(GetTranslateBuilder(importer), FStringView(row->TranslateBuilder)) << importer.Name.GetData();
	}
	EXPECT_EQ(FindImporterTableRow("model.gltf"), FindImporterTableRow("Model.Gltf")) << "the portable fold";
	EXPECT_EQ(FindImporterTableRow("Test.Translated"), nullptr) << "a game importer has no Core row";
	EXPECT_EQ(GetTranslateBuilder(*FindImporter("Model.Gltf")), "Translate:Model.Gltf");
	EXPECT_EQ(FStringView(FindImporterTableRow("Model.Gltf")->TranslateBuilder), "Translate:Model.Gltf");
	EXPECT_EQ(GetTranslateBuilder(*FindImporter("DataTable.Csv")), "Translate:DataTable.Csv");

#if FRT_WITH_DEV_TOOLS
	static constexpr SImporterDesc game { "Test.Translated", {}, SGuid {}, EAssetTypeIndex::Raw, {}, true };
	SBuilderKeyVersion version;
	version.Version.Bytes[0] = 0x9Au;
	version.Version.Bytes[15] = 0x01u;
	SBuilderKeyVersion found;
	EXPECT_TRUE(GetTranslateBuilder(game).IsEmpty());
	EXPECT_FALSE(FindTranslateRowForTest("Translate:Test", found));
	{
		const CScopedTranslateRowForTest seam("test.translated", "Translate:Test", version);
		EXPECT_EQ(GetTranslateBuilder(game), "Translate:Test") << "the importer's name under the fold";
		ASSERT_TRUE(FindTranslateRowForTest("Translate:Test", found));
		EXPECT_EQ(found, version);
		EXPECT_FALSE(FindTranslateRowForTest("translate:test", found)) << "a builder name is key content: exact";
		EXPECT_TRUE(GetTranslateBuilder(*FindImporter("Raw")).IsEmpty()) << "the seam names one importer";
	}
	EXPECT_TRUE(GetTranslateBuilder(game).IsEmpty()) << "withdrawn with its scope";
	EXPECT_FALSE(FindTranslateRowForTest("Translate:Test", found));
#endif
}

// M9c decision 51: an importer's external tool is its Core row's ExternalTool column - empty in every row but Model.Blender's
// ("Blender", M9c piece M) - else the one the dev seam names for its test importer, for the seam's scope only; GetExternalTool is its
// one reader, and a view of the seam's stays valid after the seam changes. Seen failing with GetExternalTool ignoring the
// seam (the test importer answered empty), and in Debug with a replaced seam freed (the held view read the freed fill).
TEST(SharedTypesTest, AnImportersExternalToolIsItsRowsOrTheSeamsForItsScope)
{
	for (const SImporterDesc& importer : GetImporters())
	{
		const SImporterTableRow* row = FindImporterTableRow(importer.Name);
		ASSERT_NE(row, nullptr) << importer.Name.GetData();
		EXPECT_EQ(GetExternalTool(importer), FStringView(row->ExternalTool)) << importer.Name.GetData();
	}
	EXPECT_TRUE(GetExternalTool(*FindImporter("Model.Gltf")).IsEmpty());
	EXPECT_EQ(GetExternalTool(*FindImporter("Model.Blender")), FStringView("Blender"))
		<< "its row names Blender (M9c piece M)";
	EXPECT_EQ(GetTranslateBuilder(*FindImporter("Model.Blender")), "Translate:Model.Blender")
		<< "its one Translate step (decision 25)";

#if FRT_WITH_DEV_TOOLS
	static constexpr SImporterDesc game { "Test.ToolTranslated", {}, SGuid {}, EAssetTypeIndex::Raw, {}, true };
	EXPECT_TRUE(GetExternalTool(game).IsEmpty());
	{
		const CScopedTranslateRowForTest seam(
			"test.tooltranslated", "Translate:Test.Tool", SBuilderKeyVersion {}, "FakeTool");
		EXPECT_EQ(GetExternalTool(game), FStringView("FakeTool")) << "the importer's name under the fold";
		EXPECT_EQ(GetTranslateBuilder(game), "Translate:Test.Tool");
		EXPECT_TRUE(GetExternalTool(*FindImporter("Model.Gltf")).IsEmpty()) << "the seam names one importer";
	}
	{
		const CScopedTranslateRowForTest seam("Test.ToolTranslated", "Translate:Test.Tool", SBuilderKeyVersion {});
		EXPECT_TRUE(GetExternalTool(game).IsEmpty()) << "a seam that names no tool";
	}
	EXPECT_TRUE(GetExternalTool(game).IsEmpty()) << "withdrawn with its scope";

	// A view a reader holds (a registry worker's stamp) stays valid when the main thread changes the seam: the replaced seam
	// is retired, never freed.
	std::optional<CScopedTranslateRowForTest> held;
	held.emplace("Test.ToolTranslated", "Translate:Test.Tool", SBuilderKeyVersion {}, "FakeTool");
	const FStringView view = GetExternalTool(game);
	held.reset();
	held.emplace("Test.Other", "Translate:Test.Other", SBuilderKeyVersion {}, "OtherTool");
	EXPECT_EQ(view, FStringView("FakeTool")) << "the view of a replaced seam reads what it was";
	held.reset();
#endif
}
