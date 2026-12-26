// GetDeclaredBundles: the names meta::Bundle gives a type's soft reference fields, inherited by nested structs and arrays,
// under the portable fold, and that a type registered again with other names answers with those.
#include <vector>

#include <gtest/gtest.h>

#include "Assets/BundleNames.h"
#include "Assets/Manager/ManagerTestTypes.h"
#include "TestCommon.h"


namespace frt::bundlenamestest
{
struct SInner
{
	assets::TSoftAssetRef<test::manager::SPart> Inherits;
	assets::TSoftAssetRef<test::manager::SPart> Own;
};


// Every way a name reaches a soft reference: by a base, through an optional, a map and a keyed array, and in another case.
struct SBase
{
	assets::TSoftAssetRef<test::manager::SPart> First;
};


struct SHolder : SBase
{
	SInner Struct;
	std::optional<SInner> Optional;
	TStringMap<assets::TSoftAssetRef<test::manager::SPart>> Map;
	assets::TSoftAssetRef<test::manager::SPart> Again;
	assets::TAssetRef<test::manager::SPart> Hard;
	SInner Unnamed;
};


// The same registered name with other bundles: what a module reload brings.
struct SHolderAfterReload
{
	assets::TSoftAssetRef<test::manager::SPart> Only;
};
}


FRT_DECLARE_TYPE(frt::bundlenamestest::SInner, "BundleNamesTest.Inner");
FRT_DECLARE_TYPE(frt::bundlenamestest::SBase, "BundleNamesTest.Base");
FRT_DECLARE_TYPE(frt::bundlenamestest::SHolder, "BundleNamesTest.Holder");
FRT_DECLARE_TYPE(frt::bundlenamestest::SHolderAfterReload, "BundleNamesTest.Holder");

FRT_REFLECT_STRUCT(frt::bundlenamestest::SInner)
	FRT_FIELD(Inherits)
	FRT_FIELD(Own, meta::Bundle("Own"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::bundlenamestest::SBase)
	FRT_FIELD(First, meta::Bundle("FromBase"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::bundlenamestest::SHolder, meta::DataAsset, meta::Base<frt::bundlenamestest::SBase>())
	FRT_FIELD(Struct, meta::Bundle("InStruct"))
	FRT_FIELD(Optional, meta::Bundle("InOptional"))
	FRT_FIELD(Map, meta::Bundle("InMap"))
	FRT_FIELD(Again, meta::Bundle("INMAP"))
	FRT_FIELD(Hard)
	FRT_FIELD(Unnamed)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::bundlenamestest::SHolderAfterReload, meta::DataAsset)
	FRT_FIELD(Only, meta::Bundle("New"))
FRT_REFLECT_END()


namespace frt::assets
{
namespace
{
std::vector<FString> NamesOf (reflect::TypeId Type)
{
	const std::span<const FString> names = GetDeclaredBundles(Type);
	return std::vector<FString>(names.begin(), names.end());
}

using TNames = std::vector<FString>;

TEST(BundleNamesTest, NestedStructsAndArraysInheritTheirFieldsNameUnlessTheyHaveOne)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	EXPECT_EQ(NamesOf(types.Weapon), (TNames { "UI", "World" }));
	EXPECT_EQ(NamesOf(types.Character), (TNames { "UI", "World", "Voice" }));
	EXPECT_EQ(NamesOf(test::CScopedTestTypes::Find<test::manager::SSkin>()), (TNames { "UI" }))
		<< "alone, it inherits nothing";
	EXPECT_EQ(NamesOf(types.Part), TNames {});
	EXPECT_EQ(NamesOf(types.AmmoRow), TNames {});
	EXPECT_EQ(NamesOf(reflect::InvalidTypeId), TNames {});
}

TEST(BundleNamesTest, NamesComeFromBasesAndContainersOnceUnderTheFold)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes parts { test::TypeDescOf<test::manager::SPart>() };
	const test::CScopedTestTypes types(
		{ test::TypeDescOf<bundlenamestest::SBase>(), test::TypeDescOf<bundlenamestest::SHolder>() },
		"Core-Test.BundleNames");
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId holder = test::CScopedTestTypes::Find<bundlenamestest::SHolder>();
	EXPECT_EQ(NamesOf(holder), (TNames { "FromBase", "InStruct", "Own", "InOptional", "InMap" }))
		<< "declaration order, 'INMAP' being InMap, and the unnamed struct adding only the name it holds itself";
	EXPECT_EQ(GetDeclaredBundles(holder).data(), GetDeclaredBundles(holder).data()) << "cached";
}

TEST(BundleNamesTest, ATypeRegisteredAgainAnswersWithItsNewNames)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes parts { test::TypeDescOf<test::manager::SPart>() };
	reflect::TypeId holder = reflect::InvalidTypeId;
	{
		const test::CScopedTestTypes types(
			{ test::TypeDescOf<bundlenamestest::SBase>(), test::TypeDescOf<bundlenamestest::SHolder>() },
			"Core-Test.BundleNames");
		holder = test::CScopedTestTypes::Find<bundlenamestest::SHolder>();
		ASSERT_EQ(NamesOf(holder).size(), 5u);
	}
	EXPECT_EQ(NamesOf(holder).size(), 5u) << "a released type keeps what it declared";
	const test::CScopedTestTypes reloaded(
		{ test::TypeDescOf<bundlenamestest::SHolderAfterReload>() }, "Core-Test.BundleNames");
	ASSERT_TRUE(reloaded.IsRegistered());
	ASSERT_EQ(test::CScopedTestTypes::Find<bundlenamestest::SHolderAfterReload>(), holder);
	EXPECT_EQ(NamesOf(holder), (TNames { "New" }));
}
}
}
