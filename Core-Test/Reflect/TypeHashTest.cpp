// The schema record's hashes (design §6.3.1, Reflect/TypeHashes.cpp): SchemaHash covers names, kinds, versions and enum
// entries but not offsets, so reordering C++ members leaves it and changes LayoutHash; the cook variant leaves EditorOnly
// fields out; DefaultsHash follows a default value and nothing else, through the canonical cooked image (-0.0 is 0.0).
// The golden values freeze each hash's encoding: a change there is a format change of every snapshot type table, DDC key
// and cooked chunk header, so the context strings' versions are bumped with it.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <memory>
#include <optional>
#include <vector>

#include "Reflect/CookedWriter.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::reflect;


namespace hashtest
{
enum class EKindA : uint8
{
	Light,
	Heavy
};

enum class EKindB : uint8
{
	Light,
	Massive
};


struct SGolden
{
	int32 Count = 3;
	float Scale = 1.5f;
	double Ratio = -0.0;
	bool bOn = true;
	EKindA Kind = EKindA::Heavy;
	FString Label = "golden";
	TArray<int32> List;
	std::optional<int32> Maybe;
};


struct SPod
{
	int32 Count = 3;
	float Scale = 1.5f;
	double Ratio = 0.25;
	bool bOn = true;
	EKindA Kind = EKindA::Heavy;
};


// The same descriptor order as SPod, other C++ member order.
struct SPodReordered
{
	double Ratio = 0.25;
	EKindA Kind = EKindA::Heavy;
	bool bOn = true;
	float Scale = 1.5f;
	int32 Count = 3;
};


// SPod with another default.
struct SPodOtherDefault
{
	int32 Count = 4;
	float Scale = 1.5f;
	double Ratio = 0.25;
	bool bOn = true;
	EKindA Kind = EKindA::Heavy;
};


// SPod with a positive zero where SZeroNegative has a negative one.
struct SZeroPositive
{
	double Value = 0.0;
};


struct SZeroNegative
{
	double Value = -0.0;
};


struct SWithNotes
{
	int32 Count = 3;
	FString Notes;
};


struct SWithoutNotes
{
	int32 Count = 3;
};


struct SEnumUser
{
	EKindB Kind = EKindB::Light;
};


struct SKeyedMode
{
	FString Name;
	int32 Rate = 0;
};


// A keyed array whose default elements are out of key order: its cook hashes must not depend on editor data.
struct SKeyedGolden
{
	TArray<SKeyedMode> Modes { SKeyedMode { FString("burst"), 3 }, SKeyedMode { FString("auto"), 9 } };
};
}


FRT_DECLARE_ENUM_REFLECTION(
	hashtest::EKindA,
	FRT_ENUM_ENTRY(hashtest::EKindA, Light),
	FRT_ENUM_ENTRY(hashtest::EKindA, Heavy));
FRT_DECLARE_TYPE(hashtest::EKindA, "HashTest.Kind");
FRT_DECLARE_ENUM_REFLECTION(
	hashtest::EKindB,
	FRT_ENUM_ENTRY(hashtest::EKindB, Light),
	FRT_ENUM_ENTRY(hashtest::EKindB, Massive));
FRT_DECLARE_TYPE(hashtest::EKindB, "HashTest.Kind");

FRT_DECLARE_TYPE(hashtest::SGolden, "HashTest.Golden");
FRT_DECLARE_TYPE(hashtest::SPod, "HashTest.Pod");
FRT_DECLARE_TYPE(hashtest::SPodReordered, "HashTest.Pod");
FRT_DECLARE_TYPE(hashtest::SPodOtherDefault, "HashTest.Pod");
FRT_DECLARE_TYPE(hashtest::SZeroPositive, "HashTest.Zero");
FRT_DECLARE_TYPE(hashtest::SZeroNegative, "HashTest.Zero");
FRT_DECLARE_TYPE(hashtest::SWithNotes, "HashTest.Notes");
FRT_DECLARE_TYPE(hashtest::SWithoutNotes, "HashTest.Notes");
FRT_DECLARE_TYPE(hashtest::SEnumUser, "HashTest.EnumUser");
FRT_DECLARE_TYPE(hashtest::SKeyedMode, "HashTest.KeyedMode");
FRT_DECLARE_TYPE(hashtest::SKeyedGolden, "HashTest.KeyedGolden");

FRT_REFLECT_STRUCT(hashtest::SGolden, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Scale)
	FRT_FIELD(Ratio)
	FRT_FIELD(bOn)
	FRT_FIELD(Kind)
	FRT_FIELD(Label)
	FRT_FIELD(List)
	FRT_FIELD(Maybe)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(hashtest::SPod)
	FRT_FIELD(Count)
	FRT_FIELD(Scale)
	FRT_FIELD(Ratio)
	FRT_FIELD(bOn)
	FRT_FIELD(Kind)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(hashtest::SPodReordered)
	FRT_FIELD(Count)
	FRT_FIELD(Scale)
	FRT_FIELD(Ratio)
	FRT_FIELD(bOn)
	FRT_FIELD(Kind)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(hashtest::SPodOtherDefault)
	FRT_FIELD(Count)
	FRT_FIELD(Scale)
	FRT_FIELD(Ratio)
	FRT_FIELD(bOn)
	FRT_FIELD(Kind)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(hashtest::SZeroPositive)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(hashtest::SZeroNegative)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(hashtest::SWithNotes)
	FRT_FIELD(Count)
	FRT_FIELD(Notes, meta::EditorOnly)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(hashtest::SWithoutNotes)
	FRT_FIELD(Count)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(hashtest::SEnumUser)
	FRT_FIELD(Kind)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(hashtest::SKeyedMode)
	FRT_FIELD(Name)
	FRT_FIELD(Rate)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(hashtest::SKeyedGolden, meta::DataAsset)
	FRT_FIELD(Modes, meta::Keyed("Name"))
FRT_REFLECT_END()


namespace
{
// A fresh registry with Core's builtins, the given type registered under a fake module, finalized.
struct SHashRegistry
{
	std::unique_ptr<CTypeRegistry> Registry = std::make_unique<CTypeRegistry>();
	uint8 Bytes[16] = {};
	SRegisterContext Context;
	TypeId Type = InvalidTypeId;

	explicit SHashRegistry (const STypeDesc* Desc)
	{
		const STypeDesc* const builtins[] = {
			&BoolTypeDesc, &Int8TypeDesc, &Int16TypeDesc, &Int32TypeDesc, &Int64TypeDesc, &UInt8TypeDesc,
			&UInt16TypeDesc, &UInt32TypeDesc, &UInt64TypeDesc, &FloatTypeDesc, &DoubleTypeDesc, &StringTypeDesc
		};
		for (const STypeDesc* builtin : builtins)
		{
			(void)Registry->RegisterCore(*builtin);
		}
		Context.Image = platform::SModuleImage { Bytes, Bytes + sizeof(Bytes) };
		Context.ModuleName = "HashTest";
		Type = Registry->Register(*Desc, Context);
		Registry->Finalize();
	}

	[[nodiscard]] const SSchemaRecord& Schema () const { return Registry->Get(Type)->Schema; }
};


FString Hex (const hash::SContentHash& Hash)
{
	return Hash.ToString();
}
}


TEST(TypeHashTest, TheSchemaHashIgnoresMemberOrderAndTheLayoutHashDoesNot)
{
	const SHashRegistry pod(TTypeDescOf<hashtest::SPod>::Value);
	const SHashRegistry reordered(TTypeDescOf<hashtest::SPodReordered>::Value);
	ASSERT_TRUE(pod.Registry->IsBound(pod.Type) && reordered.Registry->IsBound(reordered.Type));
	EXPECT_EQ(pod.Schema().SchemaHashDev, reordered.Schema().SchemaHashDev);
	EXPECT_EQ(pod.Schema().SchemaHashCook, reordered.Schema().SchemaHashCook);
	EXPECT_NE(pod.Schema().LayoutHash, reordered.Schema().LayoutHash);
	EXPECT_EQ(pod.Schema().DefaultsHash, reordered.Schema().DefaultsHash);   // the image is in descriptor order
}

TEST(TypeHashTest, TheDefaultsHashFollowsADefaultAndNothingElse)
{
	const SHashRegistry pod(TTypeDescOf<hashtest::SPod>::Value);
	const SHashRegistry other(TTypeDescOf<hashtest::SPodOtherDefault>::Value);
	EXPECT_NE(pod.Schema().DefaultsHash, other.Schema().DefaultsHash);
	EXPECT_EQ(pod.Schema().SchemaHashDev, other.Schema().SchemaHashDev);
	EXPECT_EQ(pod.Schema().LayoutHash, other.Schema().LayoutHash);

	// The default image is canonical: a negative zero is a zero.
	const SHashRegistry positive(TTypeDescOf<hashtest::SZeroPositive>::Value);
	const SHashRegistry negative(TTypeDescOf<hashtest::SZeroNegative>::Value);
	EXPECT_EQ(positive.Schema().DefaultsHash, negative.Schema().DefaultsHash);
}

TEST(TypeHashTest, TheCookVariantLeavesEditorOnlyFieldsOut)
{
	const SHashRegistry with(TTypeDescOf<hashtest::SWithNotes>::Value);
	const SHashRegistry without(TTypeDescOf<hashtest::SWithoutNotes>::Value);
	EXPECT_NE(with.Schema().SchemaHashDev, without.Schema().SchemaHashDev);
	EXPECT_EQ(with.Schema().SchemaHashCook, without.Schema().SchemaHashCook);
	EXPECT_NE(with.Schema().SchemaHashDev, with.Schema().SchemaHashCook);
	// The cook-variant default image has no EditorOnly field either.
	EXPECT_EQ(
		with.Registry->Get(with.Type)->DefaultImage.size(), without.Registry->Get(without.Type)->DefaultImage.size());
}

TEST(TypeHashTest, TheSchemaHashClosesOverAnEnumsEntries)
{
	const SHashRegistry a(TTypeDescOf<hashtest::SPod>::Value);
	const SHashRegistry light(TTypeDescOf<hashtest::EKindA>::Value);
	const SHashRegistry massive(TTypeDescOf<hashtest::EKindB>::Value);
	EXPECT_NE(light.Schema().SchemaHashDev, massive.Schema().SchemaHashDev);

	// A struct whose enum renamed an entry: its own SchemaHash changes too.
	const SHashRegistry user(TTypeDescOf<hashtest::SEnumUser>::Value);
	const TypeId kind = user.Registry->Find("HashTest.Kind").Type;
	ASSERT_NE(kind, InvalidTypeId);
	EXPECT_EQ(user.Registry->Get(kind)->Schema.SchemaHashDev, massive.Schema().SchemaHashDev);
	(void)a;
}

TEST(TypeHashTest, TheHashEncodingsAreFrozen)
{
	const SHashRegistry golden(TTypeDescOf<hashtest::SGolden>::Value);
	ASSERT_TRUE(golden.Registry->IsBound(golden.Type)) << FString(golden.Registry->GetLastErrorText()).CStr();
	const SSchemaRecord& schema = golden.Schema();
	EXPECT_EQ(Hex(schema.SchemaHashDev), "16cfedf6f2e6b7c1f2fc70c7801bd03dde2950ca");
	EXPECT_EQ(Hex(schema.SchemaHashCook), "65796d40013db6960516fc1bed541886d1d380c4");
	EXPECT_EQ(Hex(schema.DefaultsHash), "703e5941829a88ea96ce64b67b7f91915d15b715");
	EXPECT_FALSE(schema.CodeStamp.IsValid());

	// The default image itself: Count 3, Scale 1.5f, Ratio -0.0 as +0.0, bOn, Kind Heavy, "golden", no List items, no
	// Maybe, then no references.
	const std::vector<uint8> expectedImage {
		3u, 0u, 0u, 0u, 0x00u, 0x00u, 0xC0u, 0x3Fu, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u, 1u, 6u, 0u, 0u, 0u, 'g', 'o',
		'l', 'd', 'e', 'n', 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
	};
	const std::span<const uint8> image = golden.Registry->Get(golden.Type)->DefaultImage;
	EXPECT_EQ(std::vector<uint8>(image.begin(), image.end()), expectedImage);

	// LayoutHash over a type whose layout depends on no container's size.
	const SHashRegistry pod(TTypeDescOf<hashtest::SPod>::Value);
	EXPECT_EQ(Hex(pod.Schema().LayoutHash), "668e842f2dae0499e59ab9fe7e4072c17292a512");
}

TEST(TypeHashTest, AKeyedArrayHashesItsKeyAndSortsItsDefaultsTheSameInEveryBuild)
{
	// The key field is SFieldDesc data in every configuration (meta::Keyed), so every hash includes it and the default
	// image is sorted by it. These values hold in Debug, Development and Release alike (Release has no editor data), so
	// a cooked chunk's hashes match the runtime's.
	FRT_TEST_MEMORY_POOL();
	const SHashRegistry keyed(TTypeDescOf<hashtest::SKeyedGolden>::Value);
	ASSERT_TRUE(keyed.Registry->IsBound(keyed.Type)) << FString(keyed.Registry->GetLastErrorText()).CStr();
	const SSchemaRecord& schema = keyed.Schema();
	EXPECT_EQ(keyed.Registry->Get(keyed.Type)->Fields[0].KeyField, "Name");
	EXPECT_EQ(Hex(schema.SchemaHashDev), "4e8d8e31a70b6c46bab5d77334c9aafe47595ae0");
	EXPECT_EQ(Hex(schema.SchemaHashCook), "0c0b988381d9ab094fa6dba2245fff4ba227fab5");
	EXPECT_EQ(Hex(schema.LayoutHash), "abceb7507382f81efa0bf9ece3e9294970044f16");
	EXPECT_EQ(Hex(schema.DefaultsHash), "9e686b8fb9f139cd310785bdb8b2fe87b9f6347b");
	// The default image holds the elements in key order ("auto" first), though the constructor filled "burst" first.
	std::vector<uint8> expected;
	cooked::WriteCount(expected, 2u);
	cooked::WriteString(expected, "auto");
	cooked::WriteInteger(expected, 9u, 4u);
	cooked::WriteString(expected, "burst");
	cooked::WriteInteger(expected, 3u, 4u);
	cooked::WriteCount(expected, 0u);   // no references
	const std::span<const uint8> image = keyed.Registry->Get(keyed.Type)->DefaultImage;
	EXPECT_EQ(std::vector<uint8>(image.begin(), image.end()), expected);
}
