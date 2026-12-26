// The typed walker of the cooked format (Reflect/CookedWriter.h, design §6.3.3), the one E5's tree-to-cooked walker
// shares the encoders of: a string map and a meta::Keyed array are written in key byte order whatever order the
// instance holds (the key field is SFieldDesc data, so every build writes the same bytes), a plain array in the
// instance's order, references through the sink with the flags of their edge (Hard for a hard reference whatever its
// fields, Row, Bundle on a soft reference only, EditorOnly from EditorOnly and NoCook fields), import indices as the sink
// numbers them, a null reference as NullImportIndex without the sink, and EditorOnly fields only in the dev variant.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "Reflect/CookedWriter.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::reflect;


namespace cookedtest
{
struct STarget
{
	int32 Value = 0;
};


struct SRow
{
	int32 Value = 0;
};


struct SMode
{
	FString Name;
	int32 Rate = 0;
};


struct SHolder
{
	assets::TSoftAssetRef<STarget> Soft;
	assets::TAssetRef<STarget> Hard;
};


struct SRefs
{
	assets::TAssetRef<STarget> Hard;
	assets::TSoftAssetRef<STarget> Soft;
	assets::TRowRef<SRow> Row;
	assets::TSoftAssetRef<STarget> Bundled;
	assets::TSoftAssetRef<STarget> NoCook;
	assets::TAssetRef<STarget> HardNoCook;
	assets::TSoftAssetRef<STarget> EditorOnly;
	assets::TAssetRef<STarget> Null;
	SHolder Holder;
};


struct SOrder
{
	TArray<SMode> Modes;
	TStringMap<int32> Counts;
	TArray<SMode> Plain;
};


// A keyed array whose key field sits in the element's base (meta::Base: the base's fields at offset 0 of the element).
struct SBaseMode
{
	FString Name;
};


struct SDerivedMode : SBaseMode
{
	int32 Rate = 0;
};


struct SBaseOrder
{
	TArray<SDerivedMode> Modes;
};
}


FRT_DECLARE_TYPE(cookedtest::STarget, "CookedTest.Target");
FRT_DECLARE_TYPE(cookedtest::SRow, "CookedTest.Row");
FRT_DECLARE_TYPE(cookedtest::SMode, "CookedTest.Mode");
FRT_DECLARE_TYPE(cookedtest::SHolder, "CookedTest.Holder");
FRT_DECLARE_TYPE(cookedtest::SRefs, "CookedTest.Refs");
FRT_DECLARE_TYPE(cookedtest::SOrder, "CookedTest.Order");
FRT_DECLARE_TYPE(cookedtest::SBaseMode, "CookedTest.BaseMode");
FRT_DECLARE_TYPE(cookedtest::SDerivedMode, "CookedTest.DerivedMode");
FRT_DECLARE_TYPE(cookedtest::SBaseOrder, "CookedTest.BaseOrder");

FRT_REFLECT_STRUCT(cookedtest::STarget, meta::DataAsset)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookedtest::SRow, meta::TableRow)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookedtest::SMode)
	FRT_FIELD(Name)
	FRT_FIELD(Rate)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookedtest::SHolder)
	FRT_FIELD(Soft)
	FRT_FIELD(Hard)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookedtest::SRefs)
	FRT_FIELD(Hard)
	FRT_FIELD(Soft)
	FRT_FIELD(Row)
	FRT_FIELD(Bundled, meta::Bundle("UI"))
	FRT_FIELD(NoCook, meta::NoCook)
	FRT_FIELD(HardNoCook, meta::NoCook)
	FRT_FIELD(EditorOnly, meta::EditorOnly)
	FRT_FIELD(Null)
	FRT_FIELD(Holder, meta::Bundle("Game"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookedtest::SOrder)
	FRT_FIELD(Modes, meta::Keyed("Name"))
	FRT_FIELD(Counts)
	FRT_FIELD(Plain)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookedtest::SBaseMode)
	FRT_FIELD(Name)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookedtest::SDerivedMode, meta::Base<cookedtest::SBaseMode>())
	FRT_FIELD(Rate)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookedtest::SBaseOrder)
	FRT_FIELD(Modes, meta::Keyed("Name"))
FRT_REFLECT_END()


namespace
{
// A local registry with Core's builtins and the test types, finalized.
struct SCookedRegistry
{
	std::unique_ptr<CTypeRegistry> Registry = std::make_unique<CTypeRegistry>();
	uint8 Bytes[16] = {};
	SRegisterContext Context;

	SCookedRegistry ()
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
		Context.ModuleName = "CookedTest";
		for (const STypeDesc* type : {
			TTypeDescOf<cookedtest::STarget>::Value, TTypeDescOf<cookedtest::SRow>::Value,
			TTypeDescOf<cookedtest::SRefs>::Value, TTypeDescOf<cookedtest::SOrder>::Value,
			TTypeDescOf<cookedtest::SBaseMode>::Value, TTypeDescOf<cookedtest::SBaseOrder>::Value
		})
		{
			EXPECT_NE(Registry->Register(*type, Context), InvalidTypeId)
				<< FString(Registry->GetLastErrorText()).CStr();
		}
		Registry->Finalize();
		EXPECT_EQ(Registry->GetErrorCount(), 0u) << FString(Registry->GetLastErrorText()).CStr();
	}

	[[nodiscard]] TypeId Find (FStringView Name) const { return Registry->Find(Name).Type; }
};


// Records what the walker hands the sink and numbers the targets 10, 11, ... in first-seen order.
struct SRecordingSink
{
	struct SCall
	{
		uint64 Target;
		assets::EDepFlags Flags;
	};


	std::vector<SCall> Calls;
	std::vector<uint64> Seen;

	static uint32 ImportIndex (void* User, assets::SAssetId64 Target, assets::EDepFlags Flags)
	{
		SRecordingSink& sink = *static_cast<SRecordingSink*>(User);
		sink.Calls.push_back({ Target.Value, Flags });
		for (uint32 i = 0u; i < sink.Seen.size(); ++i)
		{
			if (sink.Seen[i] == Target.Value)
			{
				return 10u + i;
			}
		}
		sink.Seen.push_back(Target.Value);
		return 10u + static_cast<uint32>(sink.Seen.size() - 1u);
	}

	[[nodiscard]] cooked::SReferenceSink Get ()
	{
		return cooked::SReferenceSink { this, &SRecordingSink::ImportIndex };
	}
};


uint32 ReadU32 (const std::vector<uint8>& Bytes, size_t Offset)
{
	return static_cast<uint32>(Bytes[Offset]) | (static_cast<uint32>(Bytes[Offset + 1u]) << 8u)
		| (static_cast<uint32>(Bytes[Offset + 2u]) << 16u) | (static_cast<uint32>(Bytes[Offset + 3u]) << 24u);
}
}


TEST(CookedWriterTest, ReferencesReachTheSinkWithTheirEdgeFlagsAndImportIndices)
{
	using assets::EDepFlags;
	const SCookedRegistry registry;
	const TypeId refs = registry.Find("CookedTest.Refs");
	ASSERT_TRUE(registry.Registry->IsBound(refs));

	cookedtest::SRefs value;
	value.Hard.Id.Value = 1u;
	value.Soft.Id.Value = 2u;
	value.Row.Table.Value = 3u;
	value.Row.RowId = 0x1122334455667788ull;
	value.Bundled.Id.Value = 4u;
	value.NoCook.Id.Value = 5u;
	value.HardNoCook.Id.Value = 6u;
	value.EditorOnly.Id.Value = 7u;
	value.Holder.Soft.Id.Value = 8u;
	value.Holder.Hard.Id.Value = 1u;   // seen before: the same import index

	SRecordingSink sink;
	std::vector<uint8> bytes;
	ASSERT_TRUE(cooked::WriteValue(*registry.Registry, refs, &value, cooked::EVariant::Cook, sink.Get(), bytes));
	// The cook variant leaves the EditorOnly field out; the null reference never reaches the sink.
	ASSERT_EQ(sink.Calls.size(), 8u);
	const std::vector<std::pair<uint64, EDepFlags>> expected {
		{ 1u, EDepFlags::Hard },
		{ 2u, EDepFlags {} },
		{ 3u, EDepFlags::Hard | EDepFlags::Row },
		{ 4u, EDepFlags::Bundle },
		{ 5u, EDepFlags::EditorOnly },
		{ 6u, EDepFlags::Hard | EDepFlags::EditorOnly },   // a hard reference in a NoCook field: EditorOnly says the cook skips it
		{ 8u, EDepFlags::Bundle },       // inherited from the struct field
		{ 1u, EDepFlags::Hard }          // a hard reference under a bundled field: in no bundle
	};
	for (size_t i = 0u; i < expected.size(); ++i)
	{
		EXPECT_EQ(sink.Calls[i].Target, expected[i].first) << i;
		EXPECT_EQ(sink.Calls[i].Flags, expected[i].second) << i;
	}

	// The bytes: import indices as the sink numbered them, the row id after the table's, NullImportIndex for null.
	const std::vector<uint32> indices { ReadU32(bytes, 0u), ReadU32(bytes, 4u), ReadU32(bytes, 8u) };
	EXPECT_EQ(indices, (std::vector<uint32> { 10u, 11u, 12u }));
	uint64 rowId = 0u;
	std::memcpy(&rowId, bytes.data() + 12u, sizeof(rowId));
	EXPECT_EQ(rowId, value.Row.RowId);
	EXPECT_EQ(ReadU32(bytes, 20u), 13u);   // Bundled
	EXPECT_EQ(ReadU32(bytes, 24u), 14u);   // NoCook
	EXPECT_EQ(ReadU32(bytes, 28u), 15u);   // HardNoCook
	EXPECT_EQ(ReadU32(bytes, 32u), cooked::NullImportIndex);
	EXPECT_EQ(ReadU32(bytes, 36u), 16u);   // Holder.Soft
	EXPECT_EQ(ReadU32(bytes, 40u), 10u);   // Holder.Hard, seen first as Hard
	EXPECT_EQ(bytes.size(), 44u);

	// The dev variant writes the EditorOnly field, its edge EditorOnly.
	SRecordingSink devSink;
	std::vector<uint8> devBytes;
	ASSERT_TRUE(cooked::WriteValue(*registry.Registry, refs, &value, cooked::EVariant::Dev, devSink.Get(), devBytes));
	ASSERT_EQ(devSink.Calls.size(), 9u);
	EXPECT_EQ(devSink.Calls[6].Target, 7u);
	EXPECT_EQ(devSink.Calls[6].Flags, EDepFlags::EditorOnly);   // a soft reference
	EXPECT_EQ(devBytes.size(), 48u);
}

TEST(CookedWriterTest, AStringMapAndAKeyedArrayAreWrittenInKeyOrderAndAPlainArrayInTheInstancesOrder)
{
	FRT_TEST_MEMORY_POOL();
	const SCookedRegistry registry;
	const TypeId order = registry.Find("CookedTest.Order");
	ASSERT_TRUE(registry.Registry->IsBound(order));

	cookedtest::SOrder value;
	value.Modes.Add(cookedtest::SMode { FString("b"), 2 });
	value.Modes.Add(cookedtest::SMode { FString("a"), 1 });
	value.Modes.Add(cookedtest::SMode { FString("ab"), 3 });
	value.Plain.Add(cookedtest::SMode { FString("y"), 5 });
	value.Plain.Add(cookedtest::SMode { FString("x"), 6 });
	for (const char* key : { "zeta", "alpha", "mu", "beta" })
	{
		value.Counts[FString(key)] = static_cast<int32>(FStringView(key).Len());
	}

	SRecordingSink sink;
	std::vector<uint8> bytes;
	ASSERT_TRUE(cooked::WriteValue(*registry.Registry, order, &value, cooked::EVariant::Cook, sink.Get(), bytes));
	std::vector<uint8> expected;
	// Modes: keyed by Name, so in key byte order ("a", "ab", "b"), whatever order the instance holds, in every build.
	cooked::WriteCount(expected, 3u);
	cooked::WriteString(expected, "a");
	cooked::WriteInteger(expected, 1u, 4u);
	cooked::WriteString(expected, "ab");
	cooked::WriteInteger(expected, 3u, 4u);
	cooked::WriteString(expected, "b");
	cooked::WriteInteger(expected, 2u, 4u);
	// Counts: in key byte order.
	cooked::WriteCount(expected, 4u);
	for (const char* key : { "alpha", "beta", "mu", "zeta" })
	{
		cooked::WriteString(expected, key);
		cooked::WriteInteger(expected, FStringView(key).Len(), 4u);
	}
	// Plain: as filled ("y" first).
	cooked::WriteCount(expected, 2u);
	cooked::WriteString(expected, "y");
	cooked::WriteInteger(expected, 5u, 4u);
	cooked::WriteString(expected, "x");
	cooked::WriteInteger(expected, 6u, 4u);
	EXPECT_EQ(bytes, expected);
	EXPECT_TRUE(sink.Calls.empty());
}

TEST(CookedWriterTest, AKeyedArrayWhoseKeyFieldSitsInTheElementsBaseIsWrittenInKeyOrder)
{
	// The key is found up the element's base chain, at the base field's offset in the element (a single non-virtual base
	// sits at offset 0); the element is written base first, then its own fields.
	FRT_TEST_MEMORY_POOL();
	const SCookedRegistry registry;
	const TypeId order = registry.Find("CookedTest.BaseOrder");
	ASSERT_TRUE(registry.Registry->IsBound(order)) << FString(registry.Registry->GetLastErrorText()).CStr();

	cookedtest::SBaseOrder value;
	for (const auto& [name, rate] : { std::pair { "mid", 2 }, std::pair { "zz", 3 }, std::pair { "a", 1 } })
	{
		cookedtest::SDerivedMode mode;
		mode.Name = FString(name);
		mode.Rate = rate;
		value.Modes.Add(mode);
	}

	SRecordingSink sink;
	std::vector<uint8> bytes;
	ASSERT_TRUE(cooked::WriteValue(*registry.Registry, order, &value, cooked::EVariant::Cook, sink.Get(), bytes));
	std::vector<uint8> expected;
	cooked::WriteCount(expected, 3u);
	for (const auto& [name, rate] : { std::pair { "a", 1u }, std::pair { "mid", 2u }, std::pair { "zz", 3u } })
	{
		cooked::WriteString(expected, name);
		cooked::WriteInteger(expected, rate, 4u);
	}
	EXPECT_EQ(bytes, expected);

	// The order every cooked walker visits the elements in is the same one.
	const STypeInfo* modes = registry.Registry->Get(registry.Registry->Get(order)->Fields[0].Type);
	ASSERT_NE(modes, nullptr);
	std::vector<const void*> elements;
	ASSERT_TRUE(cooked::GetElementsInCookedOrder(*registry.Registry, *modes, &value.Modes, "Name", elements));
	ASSERT_EQ(elements.size(), 3u);
	EXPECT_EQ(static_cast<const cookedtest::SDerivedMode*>(elements[0])->Name, "a");
	EXPECT_EQ(static_cast<const cookedtest::SDerivedMode*>(elements[1])->Name, "mid");
	EXPECT_EQ(static_cast<const cookedtest::SDerivedMode*>(elements[2])->Name, "zz");
	EXPECT_FALSE(cooked::GetElementsInCookedOrder(*registry.Registry, *modes, &value.Modes, "Rate", elements))
		<< "Rate is no string field";
	ASSERT_TRUE(cooked::GetElementsInCookedOrder(*registry.Registry, *modes, &value.Modes, {}, elements));
	EXPECT_EQ(static_cast<const cookedtest::SDerivedMode*>(elements[0])->Name, "mid")
		<< "a plain array: the instance's order";
}
