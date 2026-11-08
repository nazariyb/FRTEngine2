// The reflected type registry (design §6.1, §6.3.1, M5 brief A5): registration copies what a descriptor says and
// resolves names, closes over the same-image types a descriptor points at, is idempotent and refuses what it cannot
// keep (naming the field); Finalize derives the tag keys, references, closure, defaults and hashes only for types that
// changed; a module release leaves stubs that a later registration (or a FormerTypeName) rebinds under the same TypeId;
// the Verify scan finds a pointer into a released image; Core's import-facts types derive exactly M4's tag keys.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <memory>
#include <optional>
#include <vector>

#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::reflect;


namespace regtest
{
enum class EElement : int8 { Kinetic = -1, Fire = 1, Shock = 2 };

struct SAmmoRow
{
	int32 Damage = 10;
	FString Caliber;
	assets::TAssetRef<SAmmoRow> Self;   // a hard reference inside a row: REF009
};

struct SFxData
{
	float Duration = 1.f;
};

struct SStats
{
	int32 Level = 3;
	assets::TSoftAssetRef<SFxData> Fx;   // inherits its enclosing field's bundle
};

struct SFireMode
{
	FString Name;
	float RoundsPerMinute = 600.f;
	assets::TSoftAssetRef<SFxData> Tracer;
};

struct SWeapon
{
	FString DisplayName = "Rifle";
	float Damage = 10.f;
	EElement Element = EElement::Fire;
	std::optional<int32> Override;
	SStats Stats;
	TArray<SFireMode> FireModes;
	TArray<int32> Magazines;
	TStringMap<float> Multipliers;
	assets::TSoftAssetRef<SFxData> Icon;
	assets::TAssetRef<SFxData> MuzzleFx;
	assets::TRowRef<SAmmoRow> Ammo;    // a hard row reference in a primary type: REF009
	FString Notes;
	SColor Tint;
};

float ComputeDps (const SWeapon& Weapon)
{
	return Weapon.Damage * 2.f;
}

// Plain data, no functions: worker-constructible (FString and TStringMap use the CRT heap).
struct SPlainRow
{
	FString Name;
	TStringMap<int32> Counts;
	int64 Value = 0;
};

// A transient member that owns something: not worker-constructible.
struct SOwner
{
	int32 Value = 0;
	FString Cache;
};

struct SUnregistered {};

struct SBrokenRef
{
	assets::TSoftAssetRef<SUnregistered> Icon;
};

struct SRowRefToAsset
{
	assets::TSoftRowRef<SFxData> Fx;   // SFxData is no TableRow
};

struct SNode
{
	FString Name;
	TArray<SNode> Children;   // reaches itself
};

struct SItemV1
{
	int32 Count = 1;
};

struct SItemV2
{
	int32 Count = 1;
	float Weight = 2.f;
};

int gDestroyed = 0;

struct SCounted
{
	int32 Value = 7;
	~SCounted () { ++gDestroyed; }
};

struct SGappy
{
	int32 A = 0;
	int32 Forgotten = 0;
	int32 C = 0;
};

struct SGappyPlain
{
	int32 A = 0;
	int32 Forgotten = 0;
	int32 C = 0;
};

struct SCoreWithTag
{
	int32 Value = 0;
};

int32 ComputeValue (const SCoreWithTag& Object)
{
	return Object.Value;
}

struct SBaseField
{
	int32 Value = 0;
};

struct SBaseItem
{
	FString DisplayName = "Item";
	int32 Price = 100;
};

struct SArmor : SBaseItem
{
	float Defense = 5.f;
};

struct SBrokenList
{
	TArray<assets::TSoftAssetRef<SUnregistered>> Icons;
};

struct SCap1 {};
struct SCap2 {};
struct SCap3 {};
struct SCap4 {};
struct SWide { int32 A = 0; int32 B = 0; int32 C = 0; };
}

FRT_DECLARE_ENUM_REFLECTION(regtest::EElement,
	FRT_ENUM_ENTRY(regtest::EElement, Kinetic),
	FRT_ENUM_ENTRY(regtest::EElement, Fire),
	FRT_ENUM_ENTRY(regtest::EElement, Shock));
FRT_DECLARE_TYPE(regtest::EElement, "RegTest.Element");
FRT_DECLARE_TYPE(regtest::SAmmoRow, "RegTest.AmmoRow");
FRT_DECLARE_TYPE(regtest::SFxData, "RegTest.FxData");
FRT_DECLARE_TYPE(regtest::SStats, "RegTest.Stats");
FRT_DECLARE_TYPE(regtest::SFireMode, "RegTest.FireMode");
FRT_DECLARE_TYPE(regtest::SWeapon, "RegTest.Weapon");
FRT_DECLARE_TYPE(regtest::SPlainRow, "RegTest.PlainRow");
FRT_DECLARE_TYPE(regtest::SOwner, "RegTest.Owner");
FRT_DECLARE_TYPE(regtest::SUnregistered, "RegTest.Missing");
FRT_DECLARE_TYPE(regtest::SBrokenRef, "RegTest.BrokenRef");
FRT_DECLARE_TYPE(regtest::SRowRefToAsset, "RegTest.RowRefToAsset");
FRT_DECLARE_TYPE(regtest::SNode, "RegTest.Node");
FRT_DECLARE_TYPE(regtest::SItemV1, "RegTest.Item");
FRT_DECLARE_TYPE(regtest::SItemV2, "RegTest.Item");
FRT_DECLARE_TYPE(regtest::SCounted, "RegTest.Counted");
FRT_DECLARE_TYPE(regtest::SGappy, "RegTest.Gappy");
FRT_DECLARE_TYPE(regtest::SGappyPlain, "RegTest.GappyPlain");
FRT_DECLARE_TYPE(regtest::SCoreWithTag, "RegTest.CoreWithTag");
FRT_DECLARE_TYPE(regtest::SBaseField, "RegTest.BaseField");
FRT_DECLARE_TYPE(regtest::SBaseItem, "RegTest.BaseItem");
FRT_DECLARE_TYPE(regtest::SArmor, "RegTest.Armor");
FRT_DECLARE_TYPE(regtest::SBrokenList, "RegTest.BrokenList");
FRT_DECLARE_TYPE(regtest::SCap1, "RegTest.Cap1");
FRT_DECLARE_TYPE(regtest::SCap2, "RegTest.Cap2");
FRT_DECLARE_TYPE(regtest::SCap3, "RegTest.Cap3");
FRT_DECLARE_TYPE(regtest::SCap4, "RegTest.Cap4");
FRT_DECLARE_TYPE(regtest::SWide, "RegTest.Wide");

FRT_REFLECT_STRUCT(regtest::SAmmoRow, meta::TableRow)
	FRT_FIELD(Damage)
	FRT_FIELD(Caliber, meta::TagAsName)
	FRT_FIELD(Self)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SFxData, meta::DataAsset)
	FRT_FIELD(Duration)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SStats)
	FRT_FIELD(Level, meta::Unit("lvl"))
	FRT_FIELD(Fx)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SFireMode, meta::Flow)
	FRT_FIELD(Name)
	FRT_FIELD(RoundsPerMinute)
	FRT_FIELD(Tracer)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SWeapon, meta::Primary("Weapon"), meta::Version(2),
	meta::ComputedTag<&regtest::ComputeDps>("DPS", meta::CookTag, meta::Unit("1/s")))
	FRT_FIELD(DisplayName)
	FRT_FIELD(Damage, meta::CookTag)
	FRT_FIELD(Element)
	FRT_FIELD(Override)
	FRT_FIELD(Stats, meta::EditorOnly)
	FRT_FIELD(FireModes, meta::Keyed("Name"))
	FRT_FIELD(Magazines)
	FRT_FIELD(Multipliers)
	FRT_FIELD(Icon, meta::Bundle("UI"))
	FRT_FIELD(MuzzleFx)
	FRT_FIELD(Ammo)
	FRT_FIELD(Notes, meta::NotSearchable)
	FRT_FIELD(Tint)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SPlainRow, meta::TableRow)
	FRT_FIELD(Name)
	FRT_FIELD(Counts)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SOwner)
	FRT_FIELD(Value)
	FRT_TRANSIENT(Cache)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SBrokenRef)
	FRT_FIELD(Icon)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SRowRefToAsset)
	FRT_FIELD(Fx)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SNode, meta::DataAsset)
	FRT_FIELD(Name)
	FRT_FIELD(Children)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SItemV1, meta::DataAsset)
	FRT_FIELD(Count)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SItemV2, meta::DataAsset, meta::FormerTypeNames("RegTest.ItemOld"))
	FRT_FIELD(Count)
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SCounted)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SGappy, meta::TableRow)
	FRT_FIELD(A)
	FRT_FIELD(C)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SGappyPlain)
	FRT_FIELD(A)
	FRT_FIELD(C)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SCoreWithTag, meta::ComputedTag<&regtest::ComputeValue>("Value2"))
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SBaseField, meta::DataAsset)
	FRT_FIELD(Value, meta::Name("base"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SBaseItem)
	FRT_FIELD(DisplayName)
	FRT_FIELD(Price)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SArmor, meta::DataAsset, meta::Base<regtest::SBaseItem>())
	FRT_FIELD(Defense)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SBrokenList)
	FRT_FIELD(Icons)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SCap1)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(regtest::SCap2)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(regtest::SCap3)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(regtest::SCap4)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SWide)
	FRT_FIELD(A)
	FRT_FIELD(B)
	FRT_FIELD(C)
FRT_REFLECT_END()


namespace
{
const STypeInfo& InfoOf (const CTypeRegistry& Registry, FStringView Name)
{
	const TypeId id = Registry.Find(Name).Type;
	static const STypeInfo none {};
	if (id == InvalidTypeId)
	{
		ADD_FAILURE() << "no type " << FString(Name).CStr();
		return none;
	}
	return *Registry.Get(id);
}

const STagKeyInfo* FindKey (const STypeInfo& Info, FStringView Name)
{
	for (const STagKeyInfo& key : Info.TagKeys)
	{
		if (key.Name == Name)
		{
			return &key;
		}
	}
	return nullptr;
}

const SReferenceInfo* FindReference (const STypeInfo& Info, FStringView Path)
{
	for (const SReferenceInfo& reference : Info.References)
	{
		if (reference.Path == Path)
		{
			return &reference;
		}
	}
	return nullptr;
}

// A local registry with Core's builtins and custom value types, for refusal and capacity tests.
std::unique_ptr<CTypeRegistry> MakeLocalRegistry (const CTypeRegistry::SLimits& Limits = {})
{
	auto registry = std::make_unique<CTypeRegistry>(Limits);
	const STypeDesc* const builtins[] = { &BoolTypeDesc, &Int8TypeDesc, &Int16TypeDesc, &Int32TypeDesc, &Int64TypeDesc,
		&UInt8TypeDesc, &UInt16TypeDesc, &UInt32TypeDesc, &UInt64TypeDesc, &FloatTypeDesc, &DoubleTypeDesc, &StringTypeDesc };
	for (const STypeDesc* type : builtins)
	{
		EXPECT_NE(registry->RegisterCore(*type), InvalidTypeId);
	}
	for (const STypeDesc* type : CustomValueTypeDescs)
	{
		EXPECT_NE(registry->RegisterCore(*type), InvalidTypeId);
	}
	return registry;
}

// A fake module image for a local registry.
struct SFakeModule
{
	uint8 Bytes[16] = {};
	SRegisterContext Context;

	explicit SFakeModule (FStringView Name = "RegTest.Module")
	{
		Context.Image = platform::SModuleImage { Bytes, Bytes + sizeof(Bytes) };
		Context.ModuleName = Name;
	}
};

void ExpectKeys (FStringView Type, std::initializer_list<std::tuple<const char*, assets::ETagType, assets::ETagFlags>> Expected)
{
	const STypeInfo& info = InfoOf(CTypeRegistry::Get(), Type);
	ASSERT_EQ(info.TagKeys.size(), Expected.size()) << FString(Type).CStr();
	size_t i = 0u;
	for (const auto& [name, type, flags] : Expected)
	{
		EXPECT_EQ(info.TagKeys[i].Name, name) << FString(Type).CStr();
		EXPECT_EQ(info.TagKeys[i].Type, type) << name;
		EXPECT_EQ(info.TagKeys[i].Flags, flags) << name;
		EXPECT_FALSE(info.TagKeys[i].bHasDefault) << name;   // an importer that records nothing leaves the tag absent
		++i;
	}
}
}


TEST(TypeRegistryTest, TheImportFactsTypesDeriveExactlyTheStaticTagKeys)
{
	using assets::ETagFlags;
	using assets::ETagType;
	ExpectKeys("frt.Texture", { { "Width", ETagType::Int64, ETagFlags::None }, { "Height", ETagType::Int64, ETagFlags::None },
		{ "Channels", ETagType::Int64, ETagFlags::None }, { "HasAlpha", ETagType::Bool, ETagFlags::None } });
	ExpectKeys("frt.Model", { { "MeshCount", ETagType::Int64, ETagFlags::None },
		{ "MaterialCount", ETagType::Int64, ETagFlags::None }, { "ImageCount", ETagType::Int64, ETagFlags::None },
		{ "VertexCount", ETagType::Int64, ETagFlags::None }, { "TriangleCount", ETagType::Int64, ETagFlags::None } });
	ExpectKeys("frt.Mesh", { { "VertexCount", ETagType::Int64, ETagFlags::None },
		{ "TriangleCount", ETagType::Int64, ETagFlags::None } });
	ExpectKeys("frt.InputActionMap", { { "Actions", ETagType::Name, ETagFlags::MultiValue } });
	ExpectKeys("frt.InputAction", { { "ValueType", ETagType::Name, ETagFlags::None } });
	ExpectKeys("frt.Unknown", {});
	ExpectKeys("frt.Raw", {});
	ExpectKeys("frt.Material", {});
	ExpectKeys("frt.DataTable", {});

	// Each is Core's, Plain, bound and finalized, with no functions and so no CodeStamp; core_types names them.
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const SCoreTypeIds& ids = core_types::Get();
	const TypeId expected[] = { ids.Unknown, ids.Raw, ids.Texture, ids.Model, ids.Mesh, ids.Material, ids.InputActionMap,
		ids.InputAction, ids.DataTable };
	const char* names[] = { "frt.Unknown", "frt.Raw", "frt.Texture", "frt.Model", "frt.Mesh", "frt.Material",
		"frt.InputActionMap", "frt.InputAction", "frt.DataTable" };
	for (size_t i = 0u; i < std::size(names); ++i)
	{
		ASSERT_NE(expected[i], InvalidTypeId) << names[i];
		const STypeInfo& info = *registry.Get(expected[i]);
		EXPECT_EQ(info.Name, names[i]);
		EXPECT_TRUE(info.bCore && info.bBound && info.bFinalized && !info.bRefused) << names[i];
		EXPECT_EQ(info.Role, ETypeRole::Plain) << names[i];
		EXPECT_EQ(info.Module, "Core");
		EXPECT_FALSE(info.Schema.CodeStamp.IsValid()) << names[i];
		EXPECT_TRUE(info.Schema.SchemaHashDev.IsValid() && info.Schema.DefaultsHash.IsValid()) << names[i];
	}
	EXPECT_EQ(registry.Get(ids.DataTable)->Fields.size(), 0u);
	EXPECT_EQ(InfoOf(registry, "Array<string>").Kind, EKind::Array);
	EXPECT_FALSE(registry.Get(ids.InputActionMap)->bWorkerConstructible);   // its TArray is TLSF's
	EXPECT_TRUE(registry.Get(ids.Texture)->bWorkerConstructible);
}

TEST(TypeRegistryTest, CoreRegistersTheBuiltinsAndCustomValueTypesByName)
{
	const CTypeRegistry& registry = CTypeRegistry::Get();
	for (const char* name : { "bool", "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64", "float", "double",
		"string", "frt.Color", "frt.Vector2f", "frt.Vector3f", "frt.Transform", "frt.Guid" })
	{
		const STypeLookup found = registry.Find(name);
		ASSERT_NE(found.Type, InvalidTypeId) << name;
		EXPECT_FALSE(found.bThroughRedirect);
		EXPECT_TRUE(registry.Get(found.Type)->bCore) << name;
		EXPECT_TRUE(registry.IsBound(found.Type)) << name;
	}
	EXPECT_EQ(InfoOf(registry, "frt.Color").Kind, EKind::Custom);
	EXPECT_EQ(InfoOf(registry, "frt.Transform").Size, sizeof(math::STransform));
	EXPECT_EQ(registry.Find("frt.Nothing").Type, InvalidTypeId);
	EXPECT_EQ(registry.Get(InvalidTypeId), nullptr);
}

TEST(TypeRegistryTest, RegisteringATypeRegistersTheClosureOfItsDescriptorsAndIsIdempotent)
{
	FRT_TEST_MEMORY_POOL();
	CTypeRegistry& registry = CTypeRegistry::Get();
	const uint32 before = registry.GetCount();
	test::CScopedTestTypes types { test::TypeDescOf<regtest::SWeapon>(), test::TypeDescOf<regtest::SAmmoRow>(),
		test::TypeDescOf<regtest::SFxData>() };
	ASSERT_TRUE(types.IsRegistered()) << FString(registry.GetLastError()).CStr();

	// The listed types and everything they point at: nested structs, enums, containers, references.
	for (const char* name : { "RegTest.Weapon", "RegTest.Stats", "RegTest.FireMode", "RegTest.Element", "Array<RegTest.FireMode>",
		"Array<int32>", "StringMap<float>", "Optional<int32>", "SoftAssetRef<RegTest.FxData>", "AssetRef<RegTest.FxData>",
		"RowRef<RegTest.AmmoRow>", "RegTest.AmmoRow", "AssetRef<RegTest.AmmoRow>", "RegTest.FxData" })
	{
		const TypeId id = registry.Find(name).Type;
		ASSERT_NE(id, InvalidTypeId) << name;
		EXPECT_TRUE(registry.IsBound(id)) << name;
		EXPECT_EQ(registry.Get(id)->Module, "Core-Test.Types") << name;
	}
	// The builtins and custom types the descriptors carry copies of resolve to Core's entries.
	EXPECT_TRUE(InfoOf(registry, "frt.Color").bCore);
	EXPECT_TRUE(InfoOf(registry, "float").bCore);

	// Idempotent: registering again changes nothing.
	const uint32 after = registry.GetCount();
	EXPECT_GT(after, before);
	const TypeId weapon = test::CScopedTestTypes::Find<regtest::SWeapon>();
	EXPECT_EQ(registry.Register(*test::TypeDescOf<regtest::SWeapon>(), types.GetContext()), weapon);
	EXPECT_EQ(registry.Register(*test::TypeDescOf<regtest::SFireMode>(), types.GetContext()),
		registry.Find("RegTest.FireMode").Type);
	EXPECT_EQ(registry.GetCount(), after);
}

TEST(TypeRegistryTest, AReferenceTargetIsResolvedByNameAndNotRegisteredWithTheClosure)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SFireMode>(), module.Context), InvalidTypeId);
	EXPECT_EQ(registry->Find("RegTest.FxData").Type, InvalidTypeId);
	EXPECT_NE(registry->Find("SoftAssetRef<RegTest.FxData>").Type, InvalidTypeId);

	// Registered later, before the finalize: the reference resolves.
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SFxData>(), module.Context), InvalidTypeId);
	registry->Finalize();
	EXPECT_TRUE(registry->IsBound(registry->Find("RegTest.FireMode").Type)) << FString(registry->GetLastError()).CStr();
	EXPECT_EQ(InfoOf(*registry, "SoftAssetRef<RegTest.FxData>").Target, registry->Find("RegTest.FxData").Type);
}

TEST(TypeRegistryTest, TheRegistryCopiesNamesFieldsAndAttributesAndResolvesTheirTypes)
{
	FRT_TEST_MEMORY_POOL();
	const platform::SCodeStamp stamp { { 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u, 16u, 17u, 18u, 19u, 20u } };
	test::CScopedTestTypes types({ test::TypeDescOf<regtest::SWeapon>(), test::TypeDescOf<regtest::SAmmoRow>(),
		test::TypeDescOf<regtest::SFxData>() }, "Core-Test.Types", stamp);
	ASSERT_TRUE(types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastError()).CStr();
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const STypeInfo& weapon = InfoOf(registry, "RegTest.Weapon");
	ASSERT_TRUE(weapon.bBound && weapon.bFinalized) << FString(registry.GetLastError()).CStr();
	EXPECT_EQ(weapon.Role, ETypeRole::DataAsset);
	EXPECT_EQ(weapon.PrimaryAlias, "Weapon");
	EXPECT_EQ(weapon.Version, 2u);
	EXPECT_EQ(weapon.Desc, test::TypeDescOf<regtest::SWeapon>());
	ASSERT_EQ(weapon.Fields.size(), 13u);
	EXPECT_EQ(weapon.Fields[1].Name, "Damage");
	EXPECT_EQ(weapon.Fields[1].Type, registry.Find("float").Type);
	EXPECT_EQ(weapon.Fields[1].Offset, offsetof(regtest::SWeapon, Damage));
	EXPECT_EQ(weapon.Fields[5].Type, registry.Find("Array<RegTest.FireMode>").Type);
	EXPECT_EQ(weapon.Fields[8].Bundle, "UI");
#if FRT_WITH_EDITOR_DATA
	EXPECT_EQ(weapon.Fields[5].KeyField, "Name");
#endif
	// Names are the registry's copies, not the image's literals.
	EXPECT_NE(weapon.Name.GetData(), FStringView(test::TypeDescOf<regtest::SWeapon>()->Name).GetData());
	EXPECT_NE(weapon.Fields[1].Name.GetData(), FStringView(test::TypeDescOf<regtest::SWeapon>()->Fields[1].Name).GetData());

	// Enum entries copied, signed values kept.
	const STypeInfo& element = InfoOf(registry, "RegTest.Element");
	ASSERT_EQ(element.EnumEntries.size(), 3u);
	EXPECT_EQ(element.EnumEntries[0].Name, "Kinetic");
	EXPECT_EQ(element.EnumEntries[0].Value, -1);
	EXPECT_TRUE(element.bEnumSigned);
	EXPECT_EQ(element.EnumUnderlyingSize, 1u);

	// Containers and references resolved.
	EXPECT_EQ(InfoOf(registry, "Array<RegTest.FireMode>").Element, registry.Find("RegTest.FireMode").Type);
	EXPECT_EQ(InfoOf(registry, "SoftAssetRef<RegTest.FxData>").Target, registry.Find("RegTest.FxData").Type);
	EXPECT_EQ(InfoOf(registry, "RowRef<RegTest.AmmoRow>").Target, registry.Find("RegTest.AmmoRow").Type);

	// The computed tag, and the CodeStamp of a type with functions only.
	ASSERT_EQ(weapon.ComputedTags.size(), 1u);
	EXPECT_EQ(weapon.ComputedTags[0].Key, "DPS");
	EXPECT_EQ(weapon.ComputedTags[0].Result, registry.Find("float").Type);
	EXPECT_EQ(weapon.ComputedTags[0].Unit, "1/s");
	EXPECT_TRUE(weapon.bHasFunctions);
	EXPECT_EQ(std::memcmp(weapon.Schema.CodeStamp.Bytes, stamp.Bytes, sizeof(stamp.Bytes)), 0);
	const STypeInfo& ammo = InfoOf(registry, "RegTest.AmmoRow");
	EXPECT_FALSE(ammo.bHasFunctions);
	EXPECT_FALSE(ammo.Schema.CodeStamp.IsValid());

	// Closure: the code a weapon payload runs.
	std::vector<FString> closure;
	for (const TypeId member : weapon.CodeTypeClosure)
	{
		closure.push_back(FString(registry.Get(member)->Name));
	}
	const std::vector<FString> expectedClosure { FString("RegTest.Weapon"), FString("Optional<int32>"), FString("RegTest.Stats"),
		FString("Array<RegTest.FireMode>"), FString("RegTest.FireMode"), FString("Array<int32>"), FString("StringMap<float>"),
		FString("frt.Color") };
	EXPECT_EQ(closure, expectedClosure);
	EXPECT_FALSE(weapon.bWorkerConstructible);   // TArray
}

TEST(TypeRegistryTest, TheTagKeysAreTheSearchableFieldPathsThenTheComputedTags)
{
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types { test::TypeDescOf<regtest::SWeapon>(), test::TypeDescOf<regtest::SAmmoRow>(),
		test::TypeDescOf<regtest::SFxData>() };
	ASSERT_TRUE(types.IsRegistered());
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const STypeInfo& weapon = InfoOf(registry, "RegTest.Weapon");
	using assets::ETagFlags;
	using assets::ETagType;
	std::vector<FString> names;
	for (const STagKeyInfo& key : weapon.TagKeys)
	{
		names.push_back(FString(key.Name));
	}
	// Data fields by default, nested paths, keyed-array and array element paths as multi-value; string maps hidden,
	// NotSearchable out, the custom SColor without a tag; the computed tag last.
	const std::vector<FString> expected { FString("DisplayName"), FString("Damage"), FString("Element"), FString("Override"),
		FString("Stats.Level"), FString("Stats.Fx"), FString("FireModes.Name"), FString("FireModes.RoundsPerMinute"),
		FString("FireModes.Tracer"), FString("Magazines"), FString("Icon"), FString("MuzzleFx"), FString("Ammo"), FString("DPS") };
	EXPECT_EQ(names, expected);

	const STagKeyInfo& damage = *FindKey(weapon, "Damage");
	EXPECT_EQ(damage.Type, ETagType::Double);
	EXPECT_EQ(damage.Flags, ETagFlags::CookTag);
	ASSERT_EQ(damage.FieldPath.size(), 1u);
	EXPECT_EQ(damage.FieldPath[0], 1u);
	EXPECT_TRUE(damage.bHasDefault);
	EXPECT_EQ(std::bit_cast<double>(damage.DefaultBits), 10.0);

	const STagKeyInfo& name = *FindKey(weapon, "DisplayName");
	EXPECT_EQ(name.Type, ETagType::String);
	EXPECT_TRUE(name.bHasDefault);
	EXPECT_EQ(name.DefaultText, "Rifle");

	const STagKeyInfo& element = *FindKey(weapon, "Element");
	EXPECT_EQ(element.Type, ETagType::Enum);
	EXPECT_EQ(element.ValueType, registry.Find("RegTest.Element").Type);
	EXPECT_EQ(element.DefaultBits, 1u);

	EXPECT_FALSE(FindKey(weapon, "Override")->bHasDefault);   // an empty optional has no value
	const STagKeyInfo& level = *FindKey(weapon, "Stats.Level");
	EXPECT_EQ(level.Flags, ETagFlags::EditorOnly);
	EXPECT_EQ(level.DefaultBits, 3u);
	ASSERT_EQ(level.FieldPath.size(), 2u);
	EXPECT_EQ(level.FieldPath[0], 4u);
	EXPECT_EQ(level.FieldPath[1], 0u);
#if FRT_WITH_EDITOR_DATA
	EXPECT_EQ(level.Unit, "lvl");
#endif

	const STagKeyInfo& fireModeName = *FindKey(weapon, "FireModes.Name");
	EXPECT_EQ(fireModeName.Flags, ETagFlags::MultiValue);
	EXPECT_FALSE(fireModeName.bHasDefault);
	EXPECT_EQ(FindKey(weapon, "Magazines")->Type, ETagType::Int64);
	EXPECT_EQ(FindKey(weapon, "Magazines")->Flags, ETagFlags::MultiValue);
	EXPECT_EQ(FindKey(weapon, "Icon")->Type, ETagType::AssetRef);
	EXPECT_EQ(FindKey(weapon, "Ammo")->Type, ETagType::RowRef);
	EXPECT_FALSE(FindKey(weapon, "Icon")->bHasDefault);

	const STagKeyInfo& dps = *FindKey(weapon, "DPS");
	EXPECT_EQ(dps.ComputedTag, 0);
	EXPECT_EQ(dps.Type, ETagType::Double);
	EXPECT_EQ(dps.Flags, ETagFlags::CookTag);
	EXPECT_EQ(dps.Unit, "1/s");
	EXPECT_TRUE(dps.FieldPath.empty());

	// A row type's TagAsName string is a Name tag.
	const STypeInfo& ammo = InfoOf(registry, "RegTest.AmmoRow");
	EXPECT_EQ(FindKey(ammo, "Caliber")->Type, ETagType::Name);
	EXPECT_EQ(FindKey(ammo, "Damage")->DefaultBits, 10u);
}

TEST(TypeRegistryTest, TheReferenceFieldsCarryTheirBundlesAndTheRef009Facts)
{
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types { test::TypeDescOf<regtest::SWeapon>(), test::TypeDescOf<regtest::SAmmoRow>(),
		test::TypeDescOf<regtest::SFxData>() };
	ASSERT_TRUE(types.IsRegistered());
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const STypeInfo& weapon = InfoOf(registry, "RegTest.Weapon");
	EXPECT_TRUE(weapon.bHasRefs);
	EXPECT_TRUE(weapon.bHasBundles);
	ASSERT_EQ(weapon.References.size(), 5u);

	const SReferenceInfo& icon = *FindReference(weapon, "Icon");
	EXPECT_EQ(icon.Kind, EKind::SoftAssetRef);
	EXPECT_EQ(icon.Bundle, "UI");
	EXPECT_EQ(icon.Target, registry.Find("RegTest.FxData").Type);
	EXPECT_FALSE(icon.bMulti);
	const SReferenceInfo& fx = *FindReference(weapon, "Stats.Fx");
	EXPECT_TRUE(HasAnyFlags(fx.Flags, EFieldFlags::EditorOnly));   // from the enclosing field
	const SReferenceInfo& tracer = *FindReference(weapon, "FireModes.Tracer");
	EXPECT_TRUE(tracer.bMulti);
	ASSERT_EQ(tracer.FieldPath.size(), 2u);
	EXPECT_EQ(FindReference(weapon, "MuzzleFx")->Kind, EKind::AssetRef);
	EXPECT_EQ(FindReference(weapon, "Ammo")->Kind, EKind::RowRef);

	EXPECT_TRUE(weapon.bHardRowRefInPrimary);
	EXPECT_FALSE(weapon.bHardRefInRow);
	const STypeInfo& ammo = InfoOf(registry, "RegTest.AmmoRow");
	EXPECT_TRUE(ammo.bHardRefInRow);
	EXPECT_FALSE(ammo.bHardRowRefInPrimary);
	EXPECT_FALSE(InfoOf(registry, "RegTest.FxData").bHasRefs);
}

TEST(TypeRegistryTest, WorkerConstructibleMeansNothingInTheClosureUsesTheEnginePool)
{
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types { test::TypeDescOf<regtest::SPlainRow>(), test::TypeDescOf<regtest::SOwner>() };
	ASSERT_TRUE(types.IsRegistered());
	const CTypeRegistry& registry = CTypeRegistry::Get();
	EXPECT_TRUE(InfoOf(registry, "RegTest.PlainRow").bWorkerConstructible);
	EXPECT_FALSE(InfoOf(registry, "RegTest.Owner").bWorkerConstructible);   // an owning transient member
	EXPECT_EQ(InfoOf(registry, "RegTest.Owner").Fields[1].Type, InvalidTypeId);
	EXPECT_EQ(InfoOf(registry, "RegTest.Owner").Fields[1].Flags, EFieldFlags::Transient);
	EXPECT_EQ(InfoOf(registry, "RegTest.Owner").Fields[1].Size, sizeof(FString));
}

TEST(TypeRegistryTest, ATypeThatReachesItselfRegistersAndStopsItsPathsAtTheCycle)
{
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types { test::TypeDescOf<regtest::SNode>() };
	ASSERT_TRUE(types.IsRegistered());
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const STypeInfo& node = InfoOf(registry, "RegTest.Node");
	EXPECT_TRUE(node.bFinalized && node.bBound);
	EXPECT_EQ(InfoOf(registry, "Array<RegTest.Node>").Element, node.Id);
	ASSERT_EQ(node.TagKeys.size(), 1u);
	EXPECT_EQ(node.TagKeys[0].Name, "Name");
	EXPECT_TRUE(node.Schema.SchemaHashDev.IsValid());
}

TEST(TypeRegistryTest, AnUnknownReferenceTargetRefusesTheTypeNamingTheField)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SBrokenRef>(), module.Context), InvalidTypeId);
	registry->Finalize();
	const STypeInfo& broken = InfoOf(*registry, "RegTest.BrokenRef");
	EXPECT_TRUE(broken.bRefused);
	EXPECT_FALSE(registry->IsBound(broken.Id));
	const FString error(registry->GetLastError());
	EXPECT_TRUE(error.Contains("Icon")) << error.CStr();
	EXPECT_TRUE(error.Contains("RegTest.Missing")) << error.CStr();

	// A row reference to a type that is no TableRow.
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SFxData>(), module.Context), InvalidTypeId);
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SRowRefToAsset>(), module.Context), InvalidTypeId);
	registry->Finalize();
	EXPECT_TRUE(InfoOf(*registry, "RegTest.RowRefToAsset").bRefused);
	const FString rowError(registry->GetLastError());
	EXPECT_TRUE(rowError.Contains("'Fx'") && rowError.Contains("TableRow")) << rowError.CStr();
	EXPECT_TRUE(registry->IsBound(registry->Find("RegTest.FxData").Type));
}

TEST(TypeRegistryTest, AnUnknownTargetInsideAContainerIsNamedInTheMessage)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SBrokenList>(), module.Context), InvalidTypeId);
	registry->Finalize();
	EXPECT_TRUE(InfoOf(*registry, "RegTest.BrokenList").bRefused);
	EXPECT_TRUE(InfoOf(*registry, "Array<SoftAssetRef<RegTest.Missing>>").bRefused);
	const FString error(registry->GetLastError());
	EXPECT_TRUE(error.Contains("'Icons'") && error.Contains("RegTest.Missing")) << error.CStr();
}

TEST(TypeRegistryTest, ABaseIsResolvedByNameAndItsFieldsComeFirstInTheTagKeys)
{
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types { test::TypeDescOf<regtest::SBaseItem>(), test::TypeDescOf<regtest::SArmor>() };
	ASSERT_TRUE(types.IsRegistered());
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const STypeInfo& armor = InfoOf(registry, "RegTest.Armor");
	ASSERT_TRUE(armor.bBound && armor.bFinalized) << FString(registry.GetLastError()).CStr();
	EXPECT_EQ(armor.Base, registry.Find("RegTest.BaseItem").Type);
	ASSERT_EQ(armor.TagKeys.size(), 3u);
	EXPECT_EQ(armor.TagKeys[0].Name, "DisplayName");
	ASSERT_EQ(armor.TagKeys[0].FieldPath.size(), 2u);
	EXPECT_EQ(armor.TagKeys[0].FieldPath[0], FieldPathBaseStep);
	EXPECT_EQ(armor.TagKeys[0].FieldPath[1], 0u);
	EXPECT_EQ(armor.TagKeys[0].DefaultText, "Item");
	EXPECT_EQ(armor.TagKeys[1].DefaultBits, 100u);
	EXPECT_EQ(armor.TagKeys[2].Name, "Defense");
	ASSERT_EQ(armor.TagKeys[2].FieldPath.size(), 1u);
	// The cooked default image holds the base's fields first.
	EXPECT_GT(armor.DefaultImage.size(), InfoOf(registry, "RegTest.BaseItem").DefaultImage.size());
}

TEST(TypeRegistryTest, MalformedOrForbiddenDescriptorsAreRefusedWithAMessage)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;

	// No data asset field is serialized as `base` (§6.4).
	EXPECT_EQ(registry->Register(*test::TypeDescOf<regtest::SBaseField>(), module.Context), InvalidTypeId);
	EXPECT_TRUE(FString(registry->GetLastError()).Contains("'base'"));

	// A name outside the grammar.
	static constexpr STypeDesc badName { .Name = "1Bad", .Kind = EKind::Struct, .Size = 4u, .Alignment = 4u };
	EXPECT_EQ(registry->Register(badName, module.Context), InvalidTypeId);
	EXPECT_TRUE(FString(registry->GetLastError()).Contains("not a type name"));

	// Two fields under one serialized name.
	static constexpr SFieldDesc twins[] = { { "Value", &Int32TypeDesc, 0u }, { "Value", &Int32TypeDesc, 4u } };
	static constexpr STypeDesc twin { .Name = "RegTest.Twin", .Kind = EKind::Struct, .Size = 8u, .Alignment = 4u, .Fields = twins };
	EXPECT_EQ(registry->Register(twin, module.Context), InvalidTypeId);
	EXPECT_TRUE(FString(registry->GetLastError()).Contains("clashes"));

	// A kind this version has no forms for.
	static constexpr STypeDesc future { .Name = "RegTest.Future", .Kind = static_cast<EKind>(200), .Size = 4u, .Alignment = 4u };
	EXPECT_EQ(registry->Register(future, module.Context), InvalidTypeId);
	EXPECT_TRUE(FString(registry->GetLastError()).Contains("not supported"));

	// A container without ops.
	static constexpr STypeDesc array { .Kind = EKind::Array, .Size = 16u, .Alignment = 8u, .Element = &Int32TypeDesc };
	EXPECT_EQ(registry->Register(array, module.Context), InvalidTypeId);
	EXPECT_GT(registry->GetErrorCount(), 4u);
}

TEST(TypeRegistryTest, ACoreTypeWithFunctionsIsRefused)
{
	auto registry = MakeLocalRegistry();
#if FRT_ASSERTIONS_ENABLED
	EXPECT_DEATH((void)registry->RegisterCore(*test::TypeDescOf<regtest::SCoreWithTag>()), "ASSERT FAILED");
#else
	EXPECT_EQ(registry->RegisterCore(*test::TypeDescOf<regtest::SCoreWithTag>()), InvalidTypeId);
	EXPECT_TRUE(FString(registry->GetLastError()).Contains("decision 17"));
#endif
	// The same type from a module is fine.
	SFakeModule module;
	EXPECT_NE(registry->Register(*test::TypeDescOf<regtest::SCoreWithTag>(), module.Context), InvalidTypeId);
}

#if FRT_BUILD_DEBUG
TEST(TypeRegistryTest, AForgottenFieldOfARowTypeFailsTheExhaustivenessCheckInDebug)
{
	// A Plain type is not checked; a TableRow type with the same gap is.
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SGappyPlain>(), module.Context), InvalidTypeId);
	registry->Finalize();
	EXPECT_TRUE(InfoOf(*registry, "RegTest.GappyPlain").bFinalized);
	EXPECT_DEATH(
		{
			auto local = MakeLocalRegistry();
			SFakeModule other;
			(void)local->Register(*test::TypeDescOf<regtest::SGappy>(), other.Context);
			local->Finalize();
		},
		"ASSERT FAILED");
}
#endif

TEST(TypeRegistryTest, ALocalRegistryRefusesTypesBeyondItsCapacity)
{
	CTypeRegistry::SLimits limits;
	limits.MaxTypes = 20u;   // 17 builtins and custom types, then three
	auto registry = MakeLocalRegistry(limits);
	SFakeModule module;
	EXPECT_NE(registry->Register(*test::TypeDescOf<regtest::SCap1>(), module.Context), InvalidTypeId);
	EXPECT_NE(registry->Register(*test::TypeDescOf<regtest::SCap2>(), module.Context), InvalidTypeId);
	EXPECT_NE(registry->Register(*test::TypeDescOf<regtest::SCap3>(), module.Context), InvalidTypeId);
	EXPECT_EQ(registry->Register(*test::TypeDescOf<regtest::SCap4>(), module.Context), InvalidTypeId);
	EXPECT_TRUE(FString(registry->GetLastError()).Contains("capacity")) << FString(registry->GetLastError()).CStr();
	EXPECT_EQ(registry->GetCount(), 20u);

	CTypeRegistry::SLimits fieldLimits;
	fieldLimits.MaxFields = 2u;
	auto narrow = MakeLocalRegistry(fieldLimits);
	EXPECT_EQ(narrow->Register(*test::TypeDescOf<regtest::SWide>(), module.Context), InvalidTypeId);
	EXPECT_TRUE(FString(narrow->GetLastError()).Contains("field table is full"));
}

TEST(TypeRegistryTest, AReleasedTypeIsReboundUnderItsTypeIdByNameAndByFormerTypeName)
{
	FRT_TEST_MEMORY_POOL();
	CTypeRegistry& registry = CTypeRegistry::Get();
	TypeId item = InvalidTypeId;
	{
		test::CScopedTestTypes types { test::TypeDescOf<regtest::SItemV1>() };
		ASSERT_TRUE(types.IsRegistered());
		item = registry.Find("RegTest.Item").Type;
		ASSERT_NE(item, InvalidTypeId);
		EXPECT_EQ(registry.Get(item)->Fields.size(), 1u);
	}
	// A stub: its name, fields and side arrays stay, nothing of the image is reachable.
	ASSERT_FALSE(registry.IsBound(item));
	EXPECT_EQ(registry.Get(item)->Desc, nullptr);
	EXPECT_EQ(registry.Find("RegTest.Item").Type, item);
	EXPECT_EQ(registry.Get(item)->TagKeys.size(), 1u);
	const SSchemaRecord v1 = registry.Get(item)->Schema;

	// The same name again, with a new layout: the same TypeId.
	{
		test::CScopedTestTypes types { test::TypeDescOf<regtest::SItemV2>() };
		ASSERT_TRUE(types.IsRegistered());
		EXPECT_EQ(registry.Find("RegTest.Item").Type, item);
		EXPECT_TRUE(registry.IsBound(item));
		EXPECT_EQ(registry.Get(item)->Fields.size(), 2u);
		EXPECT_NE(registry.Get(item)->Schema.SchemaHashDev, v1.SchemaHashDev);
		// What a reload compares to find the types that changed.
		EXPECT_EQ(registry.Get(item)->PreviousSchema, v1);
	}

	// Renamed: a type whose FormerTypeNames lists the released name takes its TypeId.
	static constexpr FStringLiteral formerNames[] = { "RegTest.Item" };
	STypeDesc renamed = *test::TypeDescOf<regtest::SItemV1>();
	renamed.Name = "RegTest.ItemRenamed";
	renamed.FormerTypeNames = formerNames;
	{
		test::CScopedTestTypes types { &renamed };
		ASSERT_TRUE(types.IsRegistered());
		EXPECT_EQ(registry.Find("RegTest.ItemRenamed").Type, item);
		const STypeLookup throughOldName = registry.Find("RegTest.Item");
		EXPECT_EQ(throughOldName.Type, item);
		EXPECT_TRUE(throughOldName.bThroughRedirect);
		EXPECT_EQ(registry.Get(item)->Name, "RegTest.ItemRenamed");
		EXPECT_EQ(registry.Get(item)->Schema.SchemaHashDev.IsValid(), true);
	}
	EXPECT_FALSE(registry.IsBound(item));
}

TEST(TypeRegistryTest, TheScopedTestTypesGiveTheRegistryBackToTheCoreSet)
{
	FRT_TEST_MEMORY_POOL();
	CTypeRegistry& registry = CTypeRegistry::Get();
	{
		test::CScopedTestTypes types { test::TypeDescOf<regtest::SWeapon>(), test::TypeDescOf<regtest::SAmmoRow>(),
			test::TypeDescOf<regtest::SFxData>() };
		ASSERT_TRUE(types.IsRegistered());
		EXPECT_TRUE(registry.IsBound(registry.Find("RegTest.Weapon").Type));
	}
	for (uint32 i = 0u; i < registry.GetCount(); ++i)
	{
		const STypeInfo& info = *registry.Get(static_cast<TypeId>(i));
		EXPECT_TRUE(!info.bBound || info.bCore) << FString(info.Name).CStr() << " is still bound";
	}
	EXPECT_FALSE(registry.IsBound(registry.Find("Array<RegTest.FireMode>").Type));
	EXPECT_TRUE(registry.IsBound(registry.Find("Array<string>").Type));
}

TEST(TypeRegistryTest, AnIncrementalFinalizeLeavesCoreSideArraysUntouched)
{
	FRT_TEST_MEMORY_POOL();
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const STypeInfo& texture = *registry.Get(core_types::Get().Texture);
	const STagKeyInfo* keys = texture.TagKeys.data();
	const uint8* image = texture.DefaultImage.data();
	const TypeId* closure = texture.CodeTypeClosure.data();
	const SSchemaRecord schema = texture.Schema;
	{
		test::CScopedTestTypes types { test::TypeDescOf<regtest::SWeapon>(), test::TypeDescOf<regtest::SAmmoRow>(),
			test::TypeDescOf<regtest::SFxData>() };
		ASSERT_TRUE(types.IsRegistered());
		EXPECT_EQ(texture.TagKeys.data(), keys);
		EXPECT_EQ(texture.DefaultImage.data(), image);
		EXPECT_EQ(texture.CodeTypeClosure.data(), closure);
		EXPECT_EQ(texture.Schema, schema);
	}
	EXPECT_EQ(texture.TagKeys.data(), keys);
	EXPECT_EQ(texture.Schema, schema);
}

TEST(TypeRegistryTest, ADefaultInstanceIsBuiltOnceAndDestroyedWithItsModule)
{
	FRT_TEST_MEMORY_POOL();
	CTypeRegistry& registry = CTypeRegistry::Get();
	regtest::gDestroyed = 0;
	TypeId counted = InvalidTypeId;
	{
		test::CScopedTestTypes types { test::TypeDescOf<regtest::SCounted>() };
		ASSERT_TRUE(types.IsRegistered());
		counted = registry.Find("RegTest.Counted").Type;
		const int finalizeInstances = regtest::gDestroyed;   // the temporary instance of the default image
		EXPECT_EQ(finalizeInstances, 1);
		const void* instance = registry.GetDefaultInstance(counted);
		ASSERT_NE(instance, nullptr);
		EXPECT_EQ(static_cast<const regtest::SCounted*>(instance)->Value, 7);
		EXPECT_EQ(registry.GetDefaultInstance(counted), instance);
		EXPECT_EQ(regtest::gDestroyed, finalizeInstances);
	}
	EXPECT_EQ(regtest::gDestroyed, 2);
	EXPECT_EQ(registry.GetDefaultInstance(counted), nullptr);
}

TEST(TypeRegistryTest, TheVerifyScanFindsNothingAfterARelease)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SPlainRow>(), module.Context), InvalidTypeId);
	registry->Finalize();
	registry->ReleaseModule(module.Context.Image);
	EXPECT_FALSE(registry->IsBound(registry->Find("RegTest.PlainRow").Type));
	EXPECT_TRUE(registry->VerifyReleased(module.Context.Image));

	// Released by its descriptor's address too, for a module registered under another image.
	SFakeModule other("RegTest.Other");
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SPlainRow>(), other.Context), InvalidTypeId);
	const uint8* descriptor = reinterpret_cast<const uint8*>(test::TypeDescOf<regtest::SPlainRow>());
	registry->ReleaseModule(platform::SModuleImage { descriptor, descriptor + sizeof(STypeDesc) });
	EXPECT_FALSE(registry->IsBound(registry->Find("RegTest.PlainRow").Type));
}

#if FRT_ASSERTIONS_ENABLED
TEST(TypeRegistryTest, TheVerifyScanAssertsOnAPointerIntoTheReleasedImage)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	const TypeId row = registry->Register(*test::TypeDescOf<regtest::SPlainRow>(), module.Context);
	ASSERT_NE(row, InvalidTypeId);
	registry->Finalize();
	registry->ReleaseModule(module.Context.Image);
	EXPECT_DEATH(
		{
			registry->PlantPointerForTest(row, module.Bytes + 4);
			(void)registry->VerifyReleased(module.Context.Image);
		},
		"ASSERT FAILED");
}
#endif
