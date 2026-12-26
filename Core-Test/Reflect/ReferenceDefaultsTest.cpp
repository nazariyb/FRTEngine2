// No references in C++ defaults (design §6.4, §6.5; M6 decision 7, M5 leftover N1; piece F6): finalize refuses a type
// whose default value holds a non-null TAssetRef, TSoftAssetRef, TRowRef or TSoftRowRef at any depth - a field, a nested
// struct's field (also one a constructor sets), a string-map entry, a keyed or plain array element, an engaged optional -
// with a message naming the type and the field path in the walkers' spelling; a struct holding a refused type is refused
// with it; and null references in every container register, with no reference in the default image. The cases are
// M5's test types that held such defaults (Core-Test/Reflect/WalkerTestTypes.h's SGear and SKit, TreeWalkersTest's
// element default, GatherTest's holder), whose references now come from documents and tables' Defaults:.
#include <gtest/gtest.h>

#include <algorithm>
#include <optional>

#include "TestCommon.h"
#include "WalkerTestTypes.h"

#include "Reflect/CustomOps.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::reflect;


namespace refdefault
{
using walktest::STarget;


// WalkerTestTypes.h's SGear as M5 had it: both references non-null in C++.
struct SGear
{
	assets::TAssetRef<STarget> Hard { walktest::TargetId() };
	assets::TSoftAssetRef<STarget> Soft { walktest::IconId() };
};


// A nested struct whose own default is null, set by the holder's member initializer (M5's SKit::Gear).
struct SKitGear
{
	walktest::SGear Gear { assets::TAssetRef<STarget> { walktest::TargetId() }, {} };
};


// A string-map entry (M5's SKit::Icons).
struct SKitIcons
{
	TStringMap<assets::TSoftAssetRef<STarget>> Icons {
		{ FString("Fire"), assets::TSoftAssetRef<STarget> { walktest::IconId() } }
	};
};


// A keyed array's element default (M5's walkdefault::SEntry): named by its key.
struct SShot
{
	FString Name;
	assets::TSoftAssetRef<STarget> Icon;
};


struct SShots
{
	TArray<SShot> Shots { SShot { "Single", { walktest::TargetId() } }, SShot { "Auto", { walktest::IconId() } } };
};


// A plain array's element, after a null one: named by its index.
struct SList
{
	TArray<assets::TSoftAssetRef<STarget>> List {
		assets::TSoftAssetRef<STarget> {},
		assets::TSoftAssetRef<STarget> { walktest::IconId() }
	};
};


// An engaged optional.
struct SMaybe
{
	std::optional<assets::TSoftAssetRef<STarget>> Maybe = assets::TSoftAssetRef<STarget> { walktest::IconId() };
};


// A row reference, set by a constructor.
struct SAmmo
{
	assets::TSoftRowRef<walktest::SRow> Ammo;

	SAmmo ()
	{
		const assets::SRowKey key = walktest::RowKeyOf("Rifle556");
		Ammo.Table = key.Table;
		Ammo.RowId = key.RowId;
	}
};


// A nested struct's reference a constructor sets (M5's GatherTest.VisualHolder).
struct SVisual
{
	assets::TSoftAssetRef<STarget> Mesh;
	TArray<int32> Lods = { 0, 1 };
};


struct SVisualHolder
{
	SVisual Visual;

	SVisualHolder () { Visual.Mesh.Id = walktest::IconId(); }
};


// A struct holding the refused SGear: refused with it.
struct SGearHolder
{
	SGear Gear;
};


// Null references in every container a document can say them in, nested and keyed: registers. (A null reference as an
// engaged optional's value or a string-map entry has no text form - it is written `~`, which reads as absent - so
// decision 15 refuses those: WorkerCookTest.cpp.)
struct SNulls
{
	assets::TAssetRef<STarget> Hard;
	walktest::SGear Gear;
	TArray<assets::TSoftAssetRef<STarget>> List { assets::TSoftAssetRef<STarget> {} };
	TArray<SShot> Shots { SShot { "Single", {} } };
	std::optional<assets::TSoftAssetRef<STarget>> Maybe;
	TStringMap<assets::TSoftAssetRef<STarget>> Icons;
	assets::TSoftRowRef<walktest::SRow> Ammo;
};
}


FRT_DECLARE_TYPE(refdefault::SGear, "RefDefault.Gear");
FRT_DECLARE_TYPE(refdefault::SKitGear, "RefDefault.KitGear");
FRT_DECLARE_TYPE(refdefault::SKitIcons, "RefDefault.KitIcons");
FRT_DECLARE_TYPE(refdefault::SShot, "RefDefault.Shot");
FRT_DECLARE_TYPE(refdefault::SShots, "RefDefault.Shots");
FRT_DECLARE_TYPE(refdefault::SList, "RefDefault.List");
FRT_DECLARE_TYPE(refdefault::SMaybe, "RefDefault.Maybe");
FRT_DECLARE_TYPE(refdefault::SAmmo, "RefDefault.Ammo");
FRT_DECLARE_TYPE(refdefault::SVisual, "RefDefault.Visual");
FRT_DECLARE_TYPE(refdefault::SVisualHolder, "RefDefault.VisualHolder");
FRT_DECLARE_TYPE(refdefault::SGearHolder, "RefDefault.GearHolder");
FRT_DECLARE_TYPE(refdefault::SNulls, "RefDefault.Nulls");

FRT_REFLECT_STRUCT(refdefault::SGear)
	FRT_FIELD(Hard)
	FRT_FIELD(Soft)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(refdefault::SKitGear, meta::DataAsset)
	FRT_FIELD(Gear)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(refdefault::SKitIcons, meta::DataAsset)
	FRT_FIELD(Icons)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(refdefault::SShot)
	FRT_FIELD(Name)
	FRT_FIELD(Icon)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(refdefault::SShots, meta::DataAsset)
	FRT_FIELD(Shots, meta::Keyed("Name"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(refdefault::SList, meta::DataAsset)
	FRT_FIELD(List)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(refdefault::SMaybe, meta::DataAsset)
	FRT_FIELD(Maybe)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(refdefault::SAmmo, meta::DataAsset)
	FRT_FIELD(Ammo)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(refdefault::SVisual)
	FRT_FIELD(Mesh)
	FRT_FIELD(Lods)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(refdefault::SVisualHolder, meta::DataAsset)
	FRT_FIELD(Visual)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(refdefault::SGearHolder, meta::DataAsset)
	FRT_FIELD(Gear)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(refdefault::SNulls, meta::DataAsset)
	FRT_FIELD(Hard)
	FRT_FIELD(Gear)
	FRT_FIELD(List)
	FRT_FIELD(Shots, meta::Keyed("Name"))
	FRT_FIELD(Maybe)
	FRT_FIELD(Icons)
	FRT_FIELD(Ammo)
FRT_REFLECT_END()


namespace
{
struct SLocal
{
	uint8 Bytes[16] = {};
	SRegisterContext Context;
	std::unique_ptr<CTypeRegistry> Registry = std::make_unique<CTypeRegistry>();

	SLocal ()
	{
		Context.Image = platform::SModuleImage { Bytes, Bytes + sizeof(Bytes) };
		Context.ModuleName = "RefDefault.Module";
		for (const STypeDesc* type : {
			&BoolTypeDesc, &Int8TypeDesc, &Int16TypeDesc, &Int32TypeDesc, &Int64TypeDesc, &UInt8TypeDesc,
			&UInt16TypeDesc, &UInt32TypeDesc, &UInt64TypeDesc, &FloatTypeDesc, &DoubleTypeDesc, &StringTypeDesc
		})
		{
			EXPECT_NE(Registry->RegisterCore(*type), InvalidTypeId);
		}
		for (const STypeDesc* type : CustomValueTypeDescs)
		{
			EXPECT_NE(Registry->RegisterCore(*type), InvalidTypeId);
		}
		// The references' targets.
		EXPECT_NE(Registry->Register(*test::TypeDescOf<walktest::STarget>(), Context), InvalidTypeId);
		EXPECT_NE(Registry->Register(*test::TypeDescOf<walktest::SRow>(), Context), InvalidTypeId);
		Registry->Finalize();
		EXPECT_EQ(Registry->GetErrorCount(), 0u) << FString(Registry->GetLastErrorText()).CStr();
	}

	// Registers Desc, finalizes, and gives the type's entry (refused or not) with the last message.
	const STypeInfo* Finalize (const STypeDesc& Desc, FString& OutError)
	{
		const uint32 errors = Registry->GetErrorCount();
		const TypeId type = Registry->Register(Desc, Context);
		EXPECT_NE(type, InvalidTypeId) << "refused at registration: " << FString(Registry->GetLastErrorText()).CStr();
		Registry->Finalize();
		OutError = Registry->GetErrorCount() != errors ? FString(Registry->GetLastErrorText()) : FString();
		return Registry->Get(type);
	}
};
}


TEST(ReferenceDefaultsTest, ACppDefaultThatHoldsAReferenceAtAnyDepthIsRefusedNamingTheTypeAndTheFieldPath)
{
	FRT_TEST_MEMORY_POOL();   // TArray defaults
	SLocal local;
	struct SCase
	{
		const STypeDesc* Desc;
		const char* Type;
		const char* Path;
	};
	const SCase cases[] = {
		{ test::TypeDescOf<refdefault::SGear>(), "RefDefault.Gear", "Hard" },
		{ test::TypeDescOf<refdefault::SKitGear>(), "RefDefault.KitGear", "Gear.Hard" },
		{ test::TypeDescOf<refdefault::SKitIcons>(), "RefDefault.KitIcons", "Icons.Fire" },
		{ test::TypeDescOf<refdefault::SShots>(), "RefDefault.Shots", "Shots.Single.Icon" },
		{ test::TypeDescOf<refdefault::SList>(), "RefDefault.List", "List.1" },
		{ test::TypeDescOf<refdefault::SMaybe>(), "RefDefault.Maybe", "Maybe" },
		{ test::TypeDescOf<refdefault::SAmmo>(), "RefDefault.Ammo", "Ammo" },
		{ test::TypeDescOf<refdefault::SVisualHolder>(), "RefDefault.VisualHolder", "Visual.Mesh" },
	};
	for (const SCase& each : cases)
	{
		SCOPED_TRACE(each.Type);
		FString error;
		const STypeInfo* info = local.Finalize(*each.Desc, error);
		ASSERT_NE(info, nullptr);
		EXPECT_TRUE(info->bRefused);
		EXPECT_FALSE(local.Registry->IsBound(info->Id));
		EXPECT_FALSE(info->bFinalized);
		EXPECT_TRUE(error.Contains(FString::Format("type '{}'", each.Type))) << error.CStr();
		EXPECT_TRUE(error.Contains(FString::Format("field '{}'", each.Path))) << error.CStr();
		EXPECT_TRUE(error.Contains("decision 7")) << error.CStr();
	}
	// What the refused types held is untouched: their nested null-default struct registered and stays bound.
	EXPECT_TRUE(local.Registry->IsBound(local.Registry->Find("WalkTest.Gear").Type));
	EXPECT_TRUE(local.Registry->IsBound(local.Registry->Find("RefDefault.Shot").Type));
}

TEST(ReferenceDefaultsTest, AStructThatHoldsARefusedTypeIsRefusedWithIt)
{
	SLocal local;
	FString error;
	const STypeInfo* holder = local.Finalize(*test::TypeDescOf<refdefault::SGearHolder>(), error);
	ASSERT_NE(holder, nullptr);
	EXPECT_TRUE(holder->bRefused);
	EXPECT_FALSE(local.Registry->IsBound(holder->Id));
	const STypeInfo* gear = local.Registry->Get(local.Registry->Find("RefDefault.Gear").Type);
	ASSERT_NE(gear, nullptr);
	EXPECT_TRUE(gear->bRefused);
	EXPECT_GE(local.Registry->GetErrorCount(), 2u) << "each type's refusal is said";
}

TEST(ReferenceDefaultsTest, NullReferencesInEveryContainerRegisterAndTheDefaultImageHoldsNone)
{
	FRT_TEST_MEMORY_POOL();
	SLocal local;
	FString error;
	const STypeInfo* nulls = local.Finalize(*test::TypeDescOf<refdefault::SNulls>(), error);
	ASSERT_NE(nulls, nullptr);
	EXPECT_TRUE(error.IsEmpty()) << error.CStr();
	EXPECT_TRUE(nulls->bFinalized && local.Registry->IsBound(nulls->Id));
	// The image ends with its reference table: a u32 count of none.
	ASSERT_GE(nulls->DefaultImage.size(), 4u);
	EXPECT_TRUE(
		std::all_of(nulls->DefaultImage.end() - 4, nulls->DefaultImage.end(), [] (uint8 Byte) { return Byte == 0u; }));
}
