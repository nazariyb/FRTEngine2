// The reflected type registry (design §6.1, §6.3.1, M5 brief A5): registration copies what a descriptor says and
// resolves names, closes over the same-image types a descriptor points at, is idempotent and refuses what it cannot
// keep (naming the field); Finalize derives the tag keys, references, closure, defaults and hashes only for types that
// changed; a module release leaves stubs that a later registration (or a FormerTypeName) rebinds under the same TypeId,
// and the old name of a released renamed type takes that TypeId back (un-renaming, which loses to the exact name when
// both register at once); a type and one renamed from it both live are reported;
// the Verify scan finds a pointer into a released image; Core's import-facts types derive exactly M4's tag keys. Any
// number of reloads fits the pools one registration takes; a type refused while deriving takes the types that embed it
// along; a type two modules share stays bound when its first registrant goes. The gameplay addendum's reserved kinds
// (EntityRef, GameplayTag, GameplayTagContainer) are refused naming the type and field; a Component is exhaustive and
// derives tag keys only from fields marked Searchable.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <vector>

#include "Log/LogCapture.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::reflect;


namespace regtest
{
enum class EElement : int8
{
	Kinetic = -1,
	Fire = 1,
	Shock = 2
};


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
	assets::TRowRef<SAmmoRow> Ammo;   // a hard row reference in a primary type: REF009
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


struct SUnregistered
{};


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


struct SCookedRow
{
	int32 Damage = 0;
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


// Components (the gameplay addendum's reserved role, [G1]): exhaustive, searchable only with meta::Searchable.
struct SHealth
{
	float Current = 100.f;
	float Max = 100.f;
	int32 Team = 0;
};


struct SQuietComponent
{
	float Speed = 1.f;
	int32 Lane = 0;
	FString Label;
};


struct SGappyComponent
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


// A type that uses every pool a registration and a finalize take from: reloaded many times.
enum class EReloadMode : uint8
{
	Single,
	Burst,
	Auto
};


struct SReloadItem
{
	FString Name;
	int32 Value = 0;
};


struct SReloadTarget
{
	int32 Value = 0;
};


struct SReloadable
{
	EReloadMode Mode = EReloadMode::Burst;
	FString Label = "reloaded";
	int32 Count = 4;
	TArray<SReloadItem> Items;
	assets::TSoftAssetRef<SReloadTarget> Icon;
};


int32 ComputeReloadCount (const SReloadable& Object)
{
	return Object.Count * 2;
}

bool UpgradeReloadable (SUpgradeContext& /*Context*/, SDataNodeRef /*Node*/)
{
	return true;
}


// A nested type that only deriving refuses (its computed tag shadows its field), inside a type that is fine itself.
struct SLateInner
{
	float Damage = 1.f;
};


float ComputeLateDamage (const SLateInner& Object)
{
	return Object.Damage;
}


struct SLateOuter
{
	SLateInner Inner;
};


// `base` through a base struct, and as a former name.
struct SBaseNamed
{
	int32 Value = 0;
};


struct SDerivedAsset : SBaseNamed
{
	int32 Extra = 0;
};


struct SFormerBase
{
	int32 Value = 0;
};


// meta::Bundle on an array of soft references and on a struct holding a soft and a hard reference.
struct SRefHolder
{
	assets::TSoftAssetRef<SFxData> Soft;
	assets::TAssetRef<SFxData> Hard;
};


struct SBundled
{
	TArray<assets::TSoftAssetRef<SFxData>> Icons;
	SRefHolder Holder;
};


// A key field the element does not have.
struct SBadKeyed
{
	TArray<SFireMode> Modes;
};


// A user-provided default constructor that leaves a member alone.
struct SUninit
{
	SUninit () {}
	int32 Loose;
	int32 Set = 2;
};


// Two modules' types that both use Array<int32>.
struct SSharedA
{
	TArray<int32> List;
};


struct SSharedB
{
	TArray<int32> Values;
};


struct SCap1
{};


struct SCap2
{};


struct SCap3
{};


struct SCap4
{};


struct SWide
{
	int32 A = 0;
	int32 B = 0;
	int32 C = 0;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	regtest::EElement,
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
FRT_DECLARE_TYPE(regtest::SCookedRow, "RegTest.CookedRow");
FRT_DECLARE_TYPE(regtest::SItemV2, "RegTest.Item");
FRT_DECLARE_TYPE(regtest::SCounted, "RegTest.Counted");
FRT_DECLARE_TYPE(regtest::SGappy, "RegTest.Gappy");
FRT_DECLARE_TYPE(regtest::SGappyPlain, "RegTest.GappyPlain");
FRT_DECLARE_TYPE(regtest::SHealth, "RegTest.Health");
FRT_DECLARE_TYPE(regtest::SQuietComponent, "RegTest.QuietComponent");
FRT_DECLARE_TYPE(regtest::SGappyComponent, "RegTest.GappyComponent");
FRT_DECLARE_TYPE(regtest::SCoreWithTag, "RegTest.CoreWithTag");
FRT_DECLARE_TYPE(regtest::SBaseField, "RegTest.BaseField");
FRT_DECLARE_TYPE(regtest::SBaseItem, "RegTest.BaseItem");
FRT_DECLARE_TYPE(regtest::SArmor, "RegTest.Armor");
FRT_DECLARE_TYPE(regtest::SBrokenList, "RegTest.BrokenList");
FRT_DECLARE_ENUM_REFLECTION(
	regtest::EReloadMode,
	FRT_ENUM_ENTRY(regtest::EReloadMode, Single),
	FRT_ENUM_ENTRY(regtest::EReloadMode, Burst),
	FRT_ENUM_ENTRY(regtest::EReloadMode, Auto));
FRT_DECLARE_TYPE(regtest::EReloadMode, "RegTest.ReloadMode");
FRT_DECLARE_TYPE(regtest::SReloadItem, "RegTest.ReloadItem");
FRT_DECLARE_TYPE(regtest::SReloadTarget, "RegTest.ReloadTarget");
FRT_DECLARE_TYPE(regtest::SReloadable, "RegTest.Reloadable");
FRT_DECLARE_TYPE(regtest::SLateInner, "RegTest.LateInner");
FRT_DECLARE_TYPE(regtest::SLateOuter, "RegTest.LateOuter");
FRT_DECLARE_TYPE(regtest::SBaseNamed, "RegTest.BaseNamed");
FRT_DECLARE_TYPE(regtest::SDerivedAsset, "RegTest.DerivedAsset");
FRT_DECLARE_TYPE(regtest::SFormerBase, "RegTest.FormerBase");
FRT_DECLARE_TYPE(regtest::SRefHolder, "RegTest.RefHolder");
FRT_DECLARE_TYPE(regtest::SBundled, "RegTest.Bundled");
FRT_DECLARE_TYPE(regtest::SBadKeyed, "RegTest.BadKeyed");
FRT_DECLARE_TYPE(regtest::SUninit, "RegTest.Uninit");
FRT_DECLARE_TYPE(regtest::SSharedA, "RegTest.SharedA");
FRT_DECLARE_TYPE(regtest::SSharedB, "RegTest.SharedB");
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

FRT_REFLECT_STRUCT(
	regtest::SWeapon,
	meta::Primary("Weapon"),
	meta::Version(2),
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

FRT_REFLECT_STRUCT(regtest::SCookedRow, meta::TableRow, meta::CookRowTags)
	FRT_FIELD(Damage, meta::CookTag)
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

FRT_REFLECT_STRUCT(regtest::SHealth, meta::Role(ETypeRole::Component))
	FRT_FIELD(Current, meta::Searchable)
	FRT_FIELD(Max)
	FRT_FIELD(Team, meta::Searchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SQuietComponent, meta::Role(ETypeRole::Component))
	FRT_FIELD(Speed)
	FRT_FIELD(Lane)
	FRT_FIELD(Label)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SGappyComponent, meta::Role(ETypeRole::Component))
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

FRT_REFLECT_STRUCT(regtest::SReloadItem)
	FRT_FIELD(Name)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SReloadTarget, meta::DataAsset)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	regtest::SReloadable,
	meta::DataAsset,
	meta::Version(2),
	meta::Upgrade(1, &regtest::UpgradeReloadable),
	meta::FormerTypeNames("RegTest.ReloadableOld", "RegTest.ReloadableOlder"),
	meta::ComputedTag<&regtest::ComputeReloadCount>("DoubleCount"))
	FRT_FIELD(Mode)
	FRT_FIELD(Label, meta::FormerNames("Title", "Caption"))
	FRT_FIELD(Count)
	FRT_FIELD(Items, meta::Keyed("Name"))
	FRT_FIELD(Icon, meta::Bundle("UI"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SLateInner, meta::DataAsset, meta::ComputedTag<&regtest::ComputeLateDamage>("Damage"))
	FRT_FIELD(Damage)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SLateOuter, meta::DataAsset)
	FRT_FIELD(Inner)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SBaseNamed)
	FRT_FIELD(Value, meta::Name("base"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SDerivedAsset, meta::DataAsset, meta::Base<regtest::SBaseNamed>())
	FRT_FIELD(Extra)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SFormerBase, meta::DataAsset)
	FRT_FIELD(Value, meta::FormerNames("base"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SRefHolder)
	FRT_FIELD(Soft)
	FRT_FIELD(Hard)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SBundled, meta::DataAsset)
	FRT_FIELD(Icons, meta::Bundle("UI"))
	FRT_FIELD(Holder, meta::Bundle("Game"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SBadKeyed, meta::DataAsset)
	FRT_FIELD(Modes, meta::Keyed("Nope"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SUninit)
	FRT_FIELD(Loose)
	FRT_FIELD(Set)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SSharedA)
	FRT_FIELD(List)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(regtest::SSharedB)
	FRT_FIELD(Values)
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
	const STypeDesc* const builtins[] = {
		&BoolTypeDesc, &Int8TypeDesc, &Int16TypeDesc, &Int32TypeDesc, &Int64TypeDesc, &UInt8TypeDesc, &UInt16TypeDesc,
		&UInt32TypeDesc, &UInt64TypeDesc, &FloatTypeDesc, &DoubleTypeDesc, &StringTypeDesc
	};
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


void ExpectKeys (
	FStringView Type,
	std::initializer_list<std::tuple<const char*, assets::ETagType, assets::ETagFlags>> Expected)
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
	ExpectKeys(
		"frt.Texture",
		{
			{ "Width", ETagType::Int64, ETagFlags::None },
			{ "Height", ETagType::Int64, ETagFlags::None },
			{ "Channels", ETagType::Int64, ETagFlags::None },
			{ "HasAlpha", ETagType::Bool, ETagFlags::None }
		});
	ExpectKeys(
		"frt.Model",
		{
			{ "MeshCount", ETagType::Int64, ETagFlags::None },
			{ "MaterialCount", ETagType::Int64, ETagFlags::None },
			{ "ImageCount", ETagType::Int64, ETagFlags::None },
			{ "VertexCount", ETagType::Int64, ETagFlags::None },
			{ "TriangleCount", ETagType::Int64, ETagFlags::None },
			{ "BlenderVersion", ETagType::Name, ETagFlags::None }   // M9c decision 35: appended
		});
	ExpectKeys(
		"frt.Mesh",
		{ { "VertexCount", ETagType::Int64, ETagFlags::None }, { "TriangleCount", ETagType::Int64, ETagFlags::None } });
	ExpectKeys("frt.Unknown", {});
	ExpectKeys("frt.Raw", {});
	ExpectKeys("frt.DataTable", {});
	// frt.Material and the two input types are no import-facts types: data assets whose keys are their fields
	// (Core-Test/Graphics/MaterialDataTest.cpp, Core-Test/Input/InputDocumentsTest.cpp), in the same slots and with no
	// functions.

	// Each is Core's, bound and finalized, with no functions and so no CodeStamp; core_types names them. The three document
	// types are data assets, the others Plain.
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const SCoreTypeIds& ids = core_types::Get();
	const TypeId expected[] = {
		ids.Unknown, ids.Raw, ids.Texture, ids.Model, ids.Mesh, ids.Material, ids.InputActionMap, ids.InputAction,
		ids.DataTable
	};
	const char* names[] = {
		"frt.Unknown", "frt.Raw", "frt.Texture", "frt.Model", "frt.Mesh", "frt.Material", "frt.InputActionMap",
		"frt.InputAction", "frt.DataTable"
	};
	for (size_t i = 0u; i < std::size(names); ++i)
	{
		ASSERT_NE(expected[i], InvalidTypeId) << names[i];
		const STypeInfo& info = *registry.Get(expected[i]);
		EXPECT_EQ(info.Name, names[i]);
		EXPECT_TRUE(info.bCore && info.bBound && info.bFinalized && !info.bRefused) << names[i];
		const bool bDocument =
			expected[i] == ids.Material || expected[i] == ids.InputActionMap || expected[i] == ids.InputAction;
		EXPECT_EQ(info.Role, bDocument ? ETypeRole::DataAsset : ETypeRole::Plain) << names[i];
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
	for (const char* name : {
		"bool", "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64", "float", "double",
		"string", "frt.Color", "frt.Vector2f", "frt.Vector3f", "frt.Transform", "frt.Guid"
	})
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
	// A local registry: the process-wide one keeps a released type's stub and rebinds it, so its count grows only the
	// first time a process registers these types (the test would fail under --gtest_repeat).
	FRT_TEST_MEMORY_POOL();
	const std::unique_ptr<CTypeRegistry> local = MakeLocalRegistry();
	CTypeRegistry& registry = *local;
	SFakeModule module("Core-Test.Types");
	const uint32 before = registry.GetCount();
	for (const STypeDesc* type : {
		test::TypeDescOf<regtest::SWeapon>(), test::TypeDescOf<regtest::SAmmoRow>(),
		test::TypeDescOf<regtest::SFxData>()
	})
	{
		ASSERT_NE(registry.Register(*type, module.Context), InvalidTypeId)
			<< FString(registry.GetLastErrorText()).CStr();
	}
	registry.Finalize();
	ASSERT_EQ(registry.GetErrorCount(), 0u) << FString(registry.GetLastErrorText()).CStr();

	// The listed types and everything they point at: nested structs, enums, containers, references.
	for (const char* name : {
		"RegTest.Weapon", "RegTest.Stats", "RegTest.FireMode", "RegTest.Element", "Array<RegTest.FireMode>",
		"Array<int32>", "StringMap<float>", "Optional<int32>", "SoftAssetRef<RegTest.FxData>",
		"AssetRef<RegTest.FxData>", "RowRef<RegTest.AmmoRow>", "RegTest.AmmoRow", "AssetRef<RegTest.AmmoRow>",
		"RegTest.FxData"
	})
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
	EXPECT_EQ(after - before, 14u) << "the listed types and their closure, each once";
	const TypeId weapon = registry.Find("RegTest.Weapon").Type;
	EXPECT_EQ(registry.Register(*test::TypeDescOf<regtest::SWeapon>(), module.Context), weapon);
	EXPECT_EQ(
		registry.Register(*test::TypeDescOf<regtest::SFireMode>(), module.Context),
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
	EXPECT_TRUE(registry->IsBound(registry->Find("RegTest.FireMode").Type))
		<< FString(registry->GetLastErrorText()).CStr();
	EXPECT_EQ(InfoOf(*registry, "SoftAssetRef<RegTest.FxData>").Target, registry->Find("RegTest.FxData").Type);
}

TEST(TypeRegistryTest, TheRegistryCopiesNamesFieldsAndAttributesAndResolvesTheirTypes)
{
	FRT_TEST_MEMORY_POOL();
	const platform::SCodeStamp stamp {
		{ 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u, 16u, 17u, 18u, 19u, 20u }
	};
	test::CScopedTestTypes types(
		{
			test::TypeDescOf<regtest::SWeapon>(), test::TypeDescOf<regtest::SAmmoRow>(),
			test::TypeDescOf<regtest::SFxData>()
		},
		"Core-Test.Types", stamp);
	ASSERT_TRUE(types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const STypeInfo& weapon = InfoOf(registry, "RegTest.Weapon");
	ASSERT_TRUE(weapon.bBound && weapon.bFinalized) << FString(registry.GetLastErrorText()).CStr();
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
	EXPECT_EQ(weapon.Fields[5].KeyField, "Name");
	// Names are the registry's copies, not the image's literals.
	EXPECT_NE(weapon.Name.GetData(), FStringView(test::TypeDescOf<regtest::SWeapon>()->Name).GetData());
	EXPECT_NE(
		weapon.Fields[1].Name.GetData(), FStringView(test::TypeDescOf<regtest::SWeapon>()->Fields[1].Name).GetData());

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
	const std::vector<FString> expectedClosure {
		FString("RegTest.Weapon"), FString("Optional<int32>"), FString("RegTest.Stats"),
		FString("Array<RegTest.FireMode>"), FString("RegTest.FireMode"), FString("Array<int32>"),
		FString("StringMap<float>"), FString("frt.Color")
	};
	EXPECT_EQ(closure, expectedClosure);
	EXPECT_FALSE(weapon.bWorkerConstructible);   // TArray
}

TEST(TypeRegistryTest, TheTagKeysAreTheSearchableFieldPathsThenTheComputedTags)
{
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types {
		test::TypeDescOf<regtest::SWeapon>(), test::TypeDescOf<regtest::SAmmoRow>(),
		test::TypeDescOf<regtest::SFxData>()
	};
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
	const std::vector<FString> expected {
		FString("DisplayName"), FString("Damage"), FString("Element"), FString("Override"), FString("Stats.Level"),
		FString("Stats.Fx"), FString("FireModes.Name"), FString("FireModes.RoundsPerMinute"),
		FString("FireModes.Tracer"), FString("Magazines"), FString("Icon"), FString("MuzzleFx"), FString("Ammo"),
		FString("DPS")
	};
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
	test::CScopedTestTypes types {
		test::TypeDescOf<regtest::SWeapon>(), test::TypeDescOf<regtest::SAmmoRow>(),
		test::TypeDescOf<regtest::SFxData>()
	};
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
	const FString error(registry->GetLastErrorText());
	EXPECT_TRUE(error.Contains("Icon")) << error.CStr();
	EXPECT_TRUE(error.Contains("RegTest.Missing")) << error.CStr();

	// A row reference to a type that is no TableRow.
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SFxData>(), module.Context), InvalidTypeId);
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SRowRefToAsset>(), module.Context), InvalidTypeId);
	registry->Finalize();
	EXPECT_TRUE(InfoOf(*registry, "RegTest.RowRefToAsset").bRefused);
	const FString rowError(registry->GetLastErrorText());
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
	const FString error(registry->GetLastErrorText());
	EXPECT_TRUE(error.Contains("'Icons'") && error.Contains("RegTest.Missing")) << error.CStr();
}

TEST(TypeRegistryTest, ABaseIsResolvedByNameAndItsFieldsComeFirstInTheTagKeys)
{
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types { test::TypeDescOf<regtest::SBaseItem>(), test::TypeDescOf<regtest::SArmor>() };
	ASSERT_TRUE(types.IsRegistered());
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const STypeInfo& armor = InfoOf(registry, "RegTest.Armor");
	ASSERT_TRUE(armor.bBound && armor.bFinalized) << FString(registry.GetLastErrorText()).CStr();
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
	EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("'base'"));

	// A name outside the grammar.
	static constexpr STypeDesc badName { .Name = "1Bad", .Kind = EKind::Struct, .Size = 4u, .Alignment = 4u };
	EXPECT_EQ(registry->Register(badName, module.Context), InvalidTypeId);
	EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("not a type name"));

	// Two fields under one serialized name.
	static constexpr SFieldDesc twins[] = { { "Value", &Int32TypeDesc, 0u }, { "Value", &Int32TypeDesc, 4u } };
	static constexpr STypeDesc twin {
		.Name = "RegTest.Twin",
		.Kind = EKind::Struct,
		.Size = 8u,
		.Alignment = 4u,
		.Fields = twins
	};
	EXPECT_EQ(registry->Register(twin, module.Context), InvalidTypeId);
	EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("clashes"));

	// A kind this version has no forms for.
	static constexpr STypeDesc future {
		.Name = "RegTest.Future",
		.Kind = static_cast<EKind>(200),
		.Size = 4u,
		.Alignment = 4u
	};
	EXPECT_EQ(registry->Register(future, module.Context), InvalidTypeId);
	EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("not supported"));

	// A container without ops.
	static constexpr STypeDesc array { .Kind = EKind::Array, .Size = 16u, .Alignment = 8u, .Element = &Int32TypeDesc };
	EXPECT_EQ(registry->Register(array, module.Context), InvalidTypeId);
	EXPECT_GT(registry->GetErrorCount(), 4u);
}

TEST(TypeRegistryTest, AVersionOrUpgraderOnATypeThatIsNoDocumentTypeIsRefused)
{
	// Only a document type's upgraders run (over the whole tree), so a version on a Plain struct, an enum, importer
	// settings (reserved until settings upgraders run on a .meta's SettingsVersion) or a component (reserved until the
	// gameplay milestone) would excuse a schema-lock change nothing converts.
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	static constexpr SUpgradeStep steps[] = { { 1u, &regtest::UpgradeReloadable } };
	for (const ETypeRole role : { ETypeRole::Plain, ETypeRole::ImporterSettings, ETypeRole::Component })
	{
		STypeDesc versioned = *test::TypeDescOf<regtest::SItemV1>();
		versioned.Name = "RegTest.Versioned";
		versioned.Role = role;
		versioned.Version = 2u;
		EXPECT_EQ(registry->Register(versioned, module.Context), InvalidTypeId) << enum_::ToString(role);
		EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("only a DataAsset's or TableRow's upgraders run"))
			<< FString(registry->GetLastErrorText()).CStr();
		// Reserved, not closed: the message says what waits for which milestone.
		const FStringView reason = role == ETypeRole::ImporterSettings ? FStringView("SettingsVersion")
			: role == ETypeRole::Component ? FStringView("gameplay milestone")
			: FStringView("document types that hold it");
		EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains(reason))
			<< FString(registry->GetLastErrorText()).CStr();
		versioned.Name = "RegTest.Upgraded";
		versioned.Upgrades = steps;
		EXPECT_EQ(registry->Register(versioned, module.Context), InvalidTypeId) << enum_::ToString(role);
		EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("meta::Upgrade"))
			<< FString(registry->GetLastErrorText()).CStr();
	}
	for (const ETypeRole role : { ETypeRole::DataAsset, ETypeRole::TableRow })
	{
		STypeDesc versioned = *test::TypeDescOf<regtest::SItemV1>();
		if (role == ETypeRole::DataAsset)
		{
			versioned.Name = "RegTest.VersionedAsset";
		}
		else
		{
			versioned.Name = "RegTest.VersionedRow";
		}
		versioned.Role = role;
		versioned.Version = 2u;
		versioned.Upgrades = steps;
		EXPECT_NE(registry->Register(versioned, module.Context), InvalidTypeId)
			<< FString(registry->GetLastErrorText()).CStr();
	}
}

TEST(TypeRegistryTest, CookRowTagsIsATableRowTypesAttributeAndRefusedOnAnyOther)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	STypeDesc row = *test::TypeDescOf<regtest::SCookedRow>();
	EXPECT_EQ(row.Flags, EFieldFlags::CookRowTags);
	const TypeId id = registry->Register(row, module.Context);
	ASSERT_NE(id, InvalidTypeId) << FString(registry->GetLastErrorText()).CStr();
	EXPECT_EQ(registry->Get(id)->Flags, EFieldFlags::CookRowTags) << "what the cook and the runtime query read";
	for (const ETypeRole role :
		{ ETypeRole::Plain, ETypeRole::DataAsset, ETypeRole::ImporterSettings, ETypeRole::Component })
	{
		STypeDesc other = *test::TypeDescOf<regtest::SCookedRow>();
		other.Name = "RegTest.CookedOther";
		other.Role = role;
		EXPECT_EQ(registry->Register(other, module.Context), InvalidTypeId) << enum_::ToString(role);
		EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("meta::CookRowTags on a"))
			<< FString(registry->GetLastErrorText()).CStr();
	}
}

TEST(TypeRegistryTest, ADescriptorOfAnotherLayoutIsRefusedInEveryConfiguration)
{
	// A module built against descriptor layout 1 (before SFieldDesc gained KeyField, still ABI 8) passes the ABI check:
	// the registry refuses its descriptors before reading a field, in Development and Release as in Debug.
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	const uint32 count = registry->GetCount();
	STypeDesc stale = *test::TypeDescOf<regtest::SItemV1>();
	stale.Name = "RegTest.Stale";
	stale.LayoutVersion = ReflectLayoutVersion - 1u;
	stale.Fields = {};   // a stale image's fields could not be read at this stride; nothing may touch them
	EXPECT_EQ(registry->Register(stale, module.Context), InvalidTypeId);
	EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("built against descriptor layout 1"))
		<< FString(registry->GetLastErrorText()).CStr();
	EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("rebuild the module"));
	EXPECT_EQ(registry->GetCount(), count) << "no entry for a refused layout";
	EXPECT_EQ(registry->Find("RegTest.Stale").Type, InvalidTypeId);
}

TEST(TypeRegistryTest, ACoreTypeWithFunctionsIsRefused)
{
	auto registry = MakeLocalRegistry();
#if FRT_ASSERTIONS_ENABLED
	EXPECT_DEATH((void)registry->RegisterCore(*test::TypeDescOf<regtest::SCoreWithTag>()), "ASSERT FAILED");
#else
	EXPECT_EQ(registry->RegisterCore(*test::TypeDescOf<regtest::SCoreWithTag>()), InvalidTypeId);
	EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("decision 17"));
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

// ---- The gameplay addendum's reservations ([G1]-[G3]): declared in v8, refused or unused in M5 ----

TEST(TypeRegistryTest, TheKindsAndTheRoleTheGameplayAddendumReservesKeepTheirValuesAndNames)
{
	// Appended after Custom and ImporterSettings, so no earlier value moved (GameModuleAbiTest pins the same at compile
	// time).
	EXPECT_EQ(static_cast<uint32>(EKind::Custom), 22u);
	EXPECT_EQ(static_cast<uint32>(EKind::EntityRef), 23u);
	EXPECT_EQ(static_cast<uint32>(EKind::GameplayTag), 24u);
	EXPECT_EQ(static_cast<uint32>(EKind::GameplayTagContainer), 25u);
	EXPECT_EQ(KindCount, 26u);
	EXPECT_EQ(static_cast<uint32>(ETypeRole::ImporterSettings), 3u);
	EXPECT_EQ(static_cast<uint32>(ETypeRole::Component), 4u);

	// The names the schema lock and the JSON Schema writer print, both ways.
	EXPECT_EQ(enum_::ToString(EKind::EntityRef), "EntityRef");
	EXPECT_EQ(enum_::ToString(EKind::GameplayTag), "GameplayTag");
	EXPECT_EQ(enum_::ToString(EKind::GameplayTagContainer), "GameplayTagContainer");
	EXPECT_EQ(enum_::ToString(ETypeRole::Component), "Component");
	EXPECT_EQ(enum_::TEnumTraits<EKind>::Entries.size(), KindCount);
	EXPECT_EQ(enum_::TEnumTraits<ETypeRole>::Entries.size(), 5u);
	EKind kind = EKind::Bool;
	ASSERT_TRUE(enum_::TryParse("GameplayTagContainer", &kind, false));
	EXPECT_EQ(kind, EKind::GameplayTagContainer);
	ETypeRole role = ETypeRole::Plain;
	ASSERT_TRUE(enum_::TryParse("Component", &role, false));
	EXPECT_EQ(role, ETypeRole::Component);
}

TEST(TypeRegistryTest, AFieldOfAKindTheGameplayAddendumReservesIsRefusedNamingTheTypeAndTheField)
{
	// A local registry: refusal tests never touch the process-wide one (M5 conventions), so these names stay free.
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	static constexpr STypeDesc entityRef {
		.Name = "RegTest.EntityRef",
		.Kind = EKind::EntityRef,
		.Size = 8u,
		.Alignment = 8u
	};
	static constexpr STypeDesc tag {
		.Name = "RegTest.GameplayTag",
		.Kind = EKind::GameplayTag,
		.Size = 4u,
		.Alignment = 4u
	};
	static constexpr STypeDesc tags {
		.Name = "RegTest.GameplayTagContainer",
		.Kind = EKind::GameplayTagContainer,
		.Size = 16u,
		.Alignment = 8u
	};
	static constexpr SFieldDesc targetFields[] = { { "Hp", &Int32TypeDesc, 0u }, { "Target", &entityRef, 8u } };
	static constexpr STypeDesc targetHolder {
		.Name = "RegTest.TargetHolder",
		.Kind = EKind::Struct,
		.Role = ETypeRole::DataAsset,
		.Size = 16u,
		.Alignment = 8u,
		.Fields = targetFields
	};
	static constexpr SFieldDesc tagFields[] = { { "Tag", &tag, 0u } };
	static constexpr STypeDesc tagHolder {
		.Name = "RegTest.TagHolder",
		.Kind = EKind::Struct,
		.Role = ETypeRole::TableRow,
		.Size = 4u,
		.Alignment = 4u,
		.Fields = tagFields
	};
	static constexpr SFieldDesc tagsFields[] = { { "Tags", &tags, 0u } };
	static constexpr STypeDesc tagsHolder {
		.Name = "RegTest.TagsHolder",
		.Kind = EKind::Struct,
		.Role = ETypeRole::Component,
		.Size = 16u,
		.Alignment = 8u,
		.Fields = tagsFields
	};

	struct SCase
	{
		const STypeDesc* Type;
		const char* TypeName;
		const char* FieldName;
		const char* KindName;
	};
	const SCase cases[] = {
		{ &targetHolder, "'RegTest.TargetHolder'", "field 'Target'", "kind EntityRef" },
		{ &tagHolder, "'RegTest.TagHolder'", "field 'Tag'", "kind GameplayTag" },
		{ &tagsHolder, "'RegTest.TagsHolder'", "field 'Tags'", "kind GameplayTagContainer" },
	};
	for (const SCase& entry : cases)
	{
		const uint32 errors = registry->GetErrorCount();
		EXPECT_EQ(registry->Register(*entry.Type, module.Context), InvalidTypeId) << entry.TypeName;
		EXPECT_GT(registry->GetErrorCount(), errors) << entry.TypeName;
		const FString message(registry->GetLastErrorText());
		EXPECT_TRUE(message.Contains(entry.TypeName)) << message.CStr();
		EXPECT_TRUE(message.Contains(entry.FieldName)) << message.CStr();
		EXPECT_TRUE(message.Contains(entry.KindName)) << message.CStr();
		EXPECT_TRUE(message.Contains("reserved")) << message.CStr();
		const TypeId refused = registry->Find(entry.Type->Name).Type;
		EXPECT_TRUE(refused == InvalidTypeId || !registry->IsBound(refused)) << entry.TypeName;
	}

	// Held as a container's element: refused at the field that holds the container.
	static constexpr STypeDesc entityArray {
		.Kind = EKind::Array,
		.Size = sizeof(TArray<int32>),
		.Alignment = alignof(TArray<int32>),
		.Element = &entityRef,
		.Container = TTypeDescOf<TArray<int32>>::Value->Container
	};
	static constexpr SFieldDesc squadFields[] = { { "Members", &entityArray, 0u } };
	static constexpr STypeDesc squad {
		.Name = "RegTest.Squad",
		.Kind = EKind::Struct,
		.Role = ETypeRole::DataAsset,
		.Size = sizeof(TArray<int32>),
		.Alignment = alignof(TArray<int32>),
		.Fields = squadFields
	};
	EXPECT_EQ(registry->Register(squad, module.Context), InvalidTypeId);
	const FString squadMessage(registry->GetLastErrorText());
	EXPECT_TRUE(
		squadMessage.Contains("'RegTest.Squad'") && squadMessage.Contains("field 'Members'")
		&& squadMessage.Contains("kind EntityRef"))
		<< squadMessage.CStr();

	// Registered on its own rather than as a field: refused naming the kind.
	EXPECT_EQ(registry->Register(entityRef, module.Context), InvalidTypeId);
	const FString ownMessage(registry->GetLastErrorText());
	EXPECT_TRUE(ownMessage.Contains("'RegTest.EntityRef'") && ownMessage.Contains("kind EntityRef is reserved"))
		<< ownMessage.CStr();
}

TEST(TypeRegistryTest, AComponentsFieldsAreSearchableOnlyWhenMarkedSearchable)
{
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types { test::TypeDescOf<regtest::SHealth>(), test::TypeDescOf<regtest::SQuietComponent>() };
	ASSERT_TRUE(types.IsRegistered());
	const CTypeRegistry& registry = CTypeRegistry::Get();

	const STypeInfo& health = InfoOf(registry, "RegTest.Health");
	EXPECT_EQ(health.Role, ETypeRole::Component);
	EXPECT_TRUE(health.bBound && health.bFinalized);
	ASSERT_EQ(health.TagKeys.size(), 2u);
	EXPECT_EQ(health.TagKeys[0].Name, "Current");
	EXPECT_EQ(health.TagKeys[1].Name, "Team");

	// No field marked: no tag key at all (a DataAsset or TableRow type with these fields would derive three).
	const STypeInfo& quiet = InfoOf(registry, "RegTest.QuietComponent");
	EXPECT_EQ(quiet.Role, ETypeRole::Component);
	EXPECT_TRUE(quiet.bBound && quiet.bFinalized);
	EXPECT_TRUE(quiet.TagKeys.empty());
}

#if FRT_BUILD_DEBUG
TEST(TypeRegistryTest, AForgottenFieldOfAComponentFailsTheExhaustivenessCheckInDebug)
{
	// The gap a Plain type may have (AForgottenFieldOfARowTypeFailsTheExhaustivenessCheckInDebug) fails a Component.
	EXPECT_DEATH({ test::CScopedTestTypes types { test::TypeDescOf<regtest::SGappyComponent>() }; }, "ASSERT FAILED");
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
	EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("capacity"))
		<< FString(registry->GetLastErrorText()).CStr();
	EXPECT_EQ(registry->GetCount(), 20u);

	CTypeRegistry::SLimits fieldLimits;
	fieldLimits.MaxFields = 2u;
	auto narrow = MakeLocalRegistry(fieldLimits);
	EXPECT_EQ(narrow->Register(*test::TypeDescOf<regtest::SWide>(), module.Context), InvalidTypeId);
	EXPECT_TRUE(FString(narrow->GetLastErrorText()).Contains("field table is full"));
}

TEST(TypeRegistryTest, AReleasedTypeIsReboundUnderItsTypeIdByNameAndByFormerTypeName)
{
	// A local registry, so the names start unregistered however often the test runs (--gtest_repeat).
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SItemV1>(), module.Context), InvalidTypeId);
	registry->Finalize();
	const TypeId item = registry->Find("RegTest.Item").Type;
	ASSERT_NE(item, InvalidTypeId);
	EXPECT_EQ(registry->Get(item)->Fields.size(), 1u);
	registry->ReleaseModule(module.Context.Image);

	// A stub: its name, fields and side arrays stay, nothing of the image is reachable.
	ASSERT_FALSE(registry->IsBound(item));
	EXPECT_EQ(registry->Get(item)->Desc, nullptr);
	EXPECT_EQ(registry->Find("RegTest.Item").Type, item);
	EXPECT_EQ(registry->Get(item)->TagKeys.size(), 1u);
	const SSchemaRecord v1 = registry->Get(item)->Schema;

	// The same name again, with a new layout: the same TypeId.
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SItemV2>(), module.Context), InvalidTypeId);
	registry->Finalize();
	EXPECT_EQ(registry->Find("RegTest.Item").Type, item);
	EXPECT_TRUE(registry->IsBound(item));
	EXPECT_EQ(registry->Get(item)->Fields.size(), 2u);
	EXPECT_NE(registry->Get(item)->Schema.SchemaHashDev, v1.SchemaHashDev);
	// What a reload compares to find the types that changed.
	EXPECT_EQ(registry->Get(item)->PreviousSchema, v1);
	registry->ReleaseModule(module.Context.Image);

	// Renamed: a type whose FormerTypeNames lists the released name takes its TypeId.
	static constexpr FStringLiteral formerNames[] = { "RegTest.Item" };
	STypeDesc renamed = *test::TypeDescOf<regtest::SItemV1>();
	renamed.Name = "RegTest.ItemRenamed";
	renamed.FormerTypeNames = formerNames;
	ASSERT_NE(registry->Register(renamed, module.Context), InvalidTypeId);
	registry->Finalize();
	EXPECT_EQ(registry->Find("RegTest.ItemRenamed").Type, item);
	const STypeLookup throughOldName = registry->Find("RegTest.Item");
	EXPECT_EQ(throughOldName.Type, item);
	EXPECT_TRUE(throughOldName.bThroughRedirect);
	EXPECT_EQ(registry->Get(item)->Name, "RegTest.ItemRenamed");
	EXPECT_TRUE(registry->Get(item)->Schema.SchemaHashDev.IsValid());
	registry->ReleaseModule(module.Context.Image);
	EXPECT_FALSE(registry->IsBound(item));
	EXPECT_EQ(registry->GetErrorCount(), 0u) << FString(registry->GetLastErrorText()).CStr();
}

TEST(TypeRegistryTest, UnRenamingATypeTakesItsTypeIdBackFromTheReleasedRenamedType)
{
	// Old registered, released; New (FormerTypeNames {Old}) takes Old's id, released; Old again: the released New lists
	// Old as a former name, so Old takes the same id back (records and tables keep their numbers); New again, the same.
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	static constexpr FStringLiteral formerNames[] = { "RegTest.Old" };
	STypeDesc oldDesc = *test::TypeDescOf<regtest::SItemV1>();
	oldDesc.Name = "RegTest.Old";
	STypeDesc newDesc = *test::TypeDescOf<regtest::SItemV1>();
	newDesc.Name = "RegTest.New";
	newDesc.FormerTypeNames = formerNames;
	const auto cycle = [&] (const STypeDesc& Desc) -> TypeId
	{
		const TypeId id = registry->Register(Desc, module.Context);
		registry->Finalize();
		registry->ReleaseModule(module.Context.Image);
		return id;
	};
	const uint32 count = registry->GetCount();
	const TypeId first = cycle(oldDesc);
	ASSERT_NE(first, InvalidTypeId);
	EXPECT_EQ(cycle(newDesc), first);
	EXPECT_EQ(cycle(oldDesc), first);
	EXPECT_EQ(registry->Get(first)->Name, "RegTest.Old");
	EXPECT_EQ(registry->Find("RegTest.New").Type, InvalidTypeId)
		<< "the stub's former names are the un-renamed type's (none)";
	EXPECT_EQ(registry->GetCount(), count + 1u) << "one entry for the name and its renames";

	ASSERT_EQ(registry->Register(newDesc, module.Context), first);
	registry->Finalize();
	const STypeLookup found = registry->Find("RegTest.Old");
	EXPECT_EQ(found.Type, first);
	EXPECT_TRUE(found.bThroughRedirect);
	EXPECT_TRUE(registry->IsBound(found.Type));
	registry->ReleaseModule(module.Context.Image);
	EXPECT_EQ(registry->GetErrorCount(), 0u) << FString(registry->GetLastErrorText()).CStr();
}

TEST(TypeRegistryTest, UnRenamingLosesToTheExactNameWhenBothRegisterInOneSession)
{
	// New (FormerTypeNames {Old}) registered alone, released. Then one module registers Old, a holder with a field of
	// Old, and New, in that order. Old found no stub of its own name and took New's id back; New, finding its stub taken,
	// took a new one. Finalize gives New its id back (its records, tables and schema record are under it), moves Old to
	// the new id, and the holder's field follows Old.
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	static constexpr FStringLiteral formerNames[] = { "RegTest.Old" };
	STypeDesc oldDesc = *test::TypeDescOf<regtest::SItemV1>();
	oldDesc.Name = "RegTest.Old";
	STypeDesc newDesc = *test::TypeDescOf<regtest::SItemV1>();
	newDesc.Name = "RegTest.New";
	newDesc.FormerTypeNames = formerNames;
	static constexpr FStringLiteral itemName = "Item";
	const SFieldDesc holderFields[] = { SFieldDesc { itemName, &oldDesc, 0u } };
	STypeDesc holderDesc = *test::TypeDescOf<regtest::SItemV1>();
	holderDesc.Name = "RegTest.Holder";
	holderDesc.Role = ETypeRole::Plain;
	holderDesc.Fields = holderFields;

	const TypeId newId = registry->Register(newDesc, module.Context);
	ASSERT_NE(newId, InvalidTypeId);
	registry->Finalize();
	const SSchemaRecord newSchema = registry->Get(newId)->Schema;
	registry->ReleaseModule(module.Context.Image);

	const TypeId oldTaken = registry->Register(oldDesc, module.Context);
	EXPECT_EQ(oldTaken, newId) << "before Finalize, Old has taken the released New's id back";
	const TypeId holderId = registry->Register(holderDesc, module.Context);
	ASSERT_NE(holderId, InvalidTypeId) << FString(registry->GetLastErrorText()).CStr();
	const TypeId newAgain = registry->Register(newDesc, module.Context);
	ASSERT_NE(newAgain, InvalidTypeId);
	registry->Finalize();

	const STypeLookup foundNew = registry->Find("RegTest.New");
	EXPECT_EQ(foundNew.Type, newId) << "the exact name keeps its TypeId";
	EXPECT_FALSE(foundNew.bThroughRedirect);
	const STypeLookup foundOld = registry->Find("RegTest.Old");
	EXPECT_NE(foundOld.Type, newId);
	EXPECT_FALSE(foundOld.bThroughRedirect);
	ASSERT_NE(foundOld.Type, InvalidTypeId);
	EXPECT_TRUE(registry->IsBound(foundNew.Type));
	EXPECT_TRUE(registry->IsBound(foundOld.Type));
	EXPECT_EQ(registry->Get(newId)->Name, "RegTest.New");
	EXPECT_EQ(registry->Get(newId)->Id, newId);
	EXPECT_EQ(registry->Get(foundOld.Type)->Id, foundOld.Type);
	EXPECT_EQ(
		std::memcmp(
			registry->Get(newId)->PreviousSchema.SchemaHashDev.Bytes, newSchema.SchemaHashDev.Bytes,
			sizeof(newSchema.SchemaHashDev.Bytes)),
		0)
		<< "the schema record stays with the TypeId";
	const SSchemaRecord none {};
	EXPECT_EQ(
		std::memcmp(
			registry->Get(foundOld.Type)->PreviousSchema.SchemaHashDev.Bytes, none.SchemaHashDev.Bytes,
			sizeof(none.SchemaHashDev.Bytes)),
		0)
		<< "Old is new under its id";
	ASSERT_EQ(registry->Get(holderId)->Fields.size(), 1u);
	EXPECT_EQ(registry->Get(holderId)->Fields[0].Type, foundOld.Type) << "the holder's field follows Old to its new id";
	registry->ReleaseModule(module.Context.Image);
	EXPECT_EQ(registry->GetErrorCount(), 0u) << FString(registry->GetLastErrorText()).CStr();
}

TEST(TypeRegistryTest, ATypeAndOneRenamedFromItBothLiveAreReportedAndTheOldNameFollowsTheLiveRedirectAfterwards)
{
	// Old and New (FormerTypeNames {Old}) registered by one module: both register, each its own id, with a warning naming
	// both; Old finds Old exactly. Released, then New alone: Old finds the live New through the redirect, not Old's stale
	// stub.
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	static constexpr FStringLiteral formerNames[] = { "RegTest.Old" };
	STypeDesc oldDesc = *test::TypeDescOf<regtest::SItemV1>();
	oldDesc.Name = "RegTest.Old";
	STypeDesc newDesc = *test::TypeDescOf<regtest::SItemV1>();
	newDesc.Name = "RegTest.New";
	newDesc.FormerTypeNames = formerNames;
	const auto warningsNaming = [] (const test::CLogCapture& Log)
	{
		uint32 count = 0u;
		for (const test::CLogCapture::SEntry& entry : Log.GetEntries())
		{
			count += entry.Level == log::ELevel::Warning && entry.Text.View().Contains("'RegTest.Old'")
					&& entry.Text.View().Contains("'RegTest.New'") && entry.Text.View().Contains("FormerTypeNames")
				? 1u
				: 0u;
		}
		return count;
	};

	TypeId oldId = InvalidTypeId;
	TypeId newId = InvalidTypeId;
	{
		test::CLogCapture log;
		oldId = registry->Register(oldDesc, module.Context);
		EXPECT_EQ(warningsNaming(log), 0u);
		newId = registry->Register(newDesc, module.Context);
		EXPECT_EQ(warningsNaming(log), 1u) << "registering a type renamed from a live one";
	}
	ASSERT_NE(oldId, InvalidTypeId);
	ASSERT_NE(newId, InvalidTypeId);
	EXPECT_NE(oldId, newId);
	registry->Finalize();
	EXPECT_EQ(registry->Find("RegTest.Old").Type, oldId);
	EXPECT_FALSE(registry->Find("RegTest.Old").bThroughRedirect);
	registry->ReleaseModule(module.Context.Image);

	// The other order warns too: the old name registering while the renamed type is live.
	{
		test::CLogCapture log;
		ASSERT_EQ(registry->Register(newDesc, module.Context), newId);
		EXPECT_EQ(warningsNaming(log), 0u) << "the old name's stub is not live";
		ASSERT_EQ(registry->Register(oldDesc, module.Context), oldId);
		EXPECT_EQ(warningsNaming(log), 1u) << "registering a name a live type was renamed from";
	}
	registry->Finalize();
	registry->ReleaseModule(module.Context.Image);

	ASSERT_EQ(registry->Register(newDesc, module.Context), newId);
	registry->Finalize();
	const STypeLookup found = registry->Find("RegTest.Old");
	EXPECT_EQ(found.Type, newId);
	EXPECT_TRUE(found.bThroughRedirect);
	// With the live type released too, the stub of the exact name comes first again.
	registry->ReleaseModule(module.Context.Image);
	EXPECT_EQ(registry->Find("RegTest.Old").Type, oldId);
	EXPECT_FALSE(registry->Find("RegTest.Old").bThroughRedirect);
	EXPECT_EQ(registry->GetErrorCount(), 0u) << FString(registry->GetLastErrorText()).CStr();
}

TEST(TypeRegistryTest, TheScopedTestTypesGiveTheRegistryBackToTheCoreSet)
{
	FRT_TEST_MEMORY_POOL();
	CTypeRegistry& registry = CTypeRegistry::Get();
	{
		test::CScopedTestTypes types {
			test::TypeDescOf<regtest::SWeapon>(), test::TypeDescOf<regtest::SAmmoRow>(),
			test::TypeDescOf<regtest::SFxData>()
		};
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
		test::CScopedTestTypes types {
			test::TypeDescOf<regtest::SWeapon>(), test::TypeDescOf<regtest::SAmmoRow>(),
			test::TypeDescOf<regtest::SFxData>()
		};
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
		// The temporary instance of the default image (and in Debug its twin over 0xFF bytes, the uninitialized-member check).
		const int finalizeInstances = regtest::gDestroyed;
		EXPECT_EQ(finalizeInstances, FRT_BUILD_DEBUG ? 2 : 1);
		const void* instance = registry.GetDefaultInstance(counted);
		ASSERT_NE(instance, nullptr);
		EXPECT_EQ(static_cast<const regtest::SCounted*>(instance)->Value, 7);
		EXPECT_EQ(registry.GetDefaultInstance(counted), instance);
		EXPECT_EQ(regtest::gDestroyed, finalizeInstances);
	}
	EXPECT_EQ(regtest::gDestroyed, (FRT_BUILD_DEBUG ? 2 : 1) + 1);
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


namespace
{
// What a registry's types hold in each fixed pool, summed: the limits under which exactly that much fits.
CTypeRegistry::SLimits MeasureUsage (const CTypeRegistry& Registry)
{
	CTypeRegistry::SLimits used;
	used.MaxTypes = Registry.GetCount();
	used.MaxFields = 0u;
	used.MaxEnumEntries = 0u;
	used.MaxTagKeys = 0u;
	used.MaxReferences = 0u;
	used.MaxPathEntries = 0u;
	used.MaxClosureEntries = 0u;
	used.MaxDefaultImageBytes = 0u;
	used.MaxNameListEntries = 0u;
	used.MaxModules = 2u;
	uint32 versions = 0u;
	uint32 computedTags = 0u;
	for (uint32 i = 0u; i < Registry.GetCount(); ++i)
	{
		const STypeInfo& info = *Registry.Get(static_cast<TypeId>(i));
		used.MaxFields += static_cast<uint32>(info.Fields.size());
		used.MaxEnumEntries += static_cast<uint32>(info.EnumEntries.size());
		used.MaxTagKeys += static_cast<uint32>(info.TagKeys.size());
		used.MaxReferences += static_cast<uint32>(info.References.size());
		used.MaxClosureEntries += static_cast<uint32>(info.CodeTypeClosure.size());
		used.MaxDefaultImageBytes += static_cast<uint32>(info.DefaultImage.size());
		used.MaxNameListEntries += static_cast<uint32>(info.FormerTypeNames.size());
		versions += static_cast<uint32>(info.UpgradeVersions.size());
		computedTags += static_cast<uint32>(info.ComputedTags.size());
		for (const SFieldInfo& field : info.Fields)
		{
			used.MaxNameListEntries += static_cast<uint32>(field.FormerNames.size());
		}
		for (const STagKeyInfo& key : info.TagKeys)
		{
			used.MaxPathEntries += static_cast<uint32>(key.FieldPath.size());
		}
		for (const SReferenceInfo& reference : info.References)
		{
			used.MaxPathEntries += static_cast<uint32>(reference.FieldPath.size());
		}
	}
	// Versions and computed tags have pools of their own, sized like the name lists.
	used.MaxNameListEntries = std::max({ used.MaxNameListEntries, versions, computedTags });
	return used;
}

constexpr SCustomOps NoCookedOps {};
constexpr STypeDesc NoCookedTypeDesc {
	.Name = "RegTest.NoCooked",
	.Kind = EKind::Custom,
	.Size = 4u,
	.Alignment = 4u,
	.Custom = &NoCookedOps
};
constexpr SFieldDesc NoCookedHolderFields[] = { { "Value", &NoCookedTypeDesc, 0u } };

void ConstructInt (void* Object)
{
	new (Object) int32(0);
}

void DestructNothing (void* /*Object*/) {}

constexpr STypeDesc NoCookedHolderTypeDesc {
	.Name = "RegTest.NoCookedHolder",
	.Kind = EKind::Struct,
	.Size = 4u,
	.Alignment = 4u,
	.Fields = NoCookedHolderFields,
	.Construct = &ConstructInt,
	.Destruct = &DestructNothing
};
}


TEST(TypeRegistryTest, AnyNumberOfReloadsOfATypeFitsThePoolsOneRegistrationOfItNeeds)
{
	// Measured on a probe registry: what one registration and finalize of the module takes from every pool.
	CTypeRegistry::SLimits limits;
	{
		auto probe = MakeLocalRegistry();
		SFakeModule module;
		ASSERT_NE(probe->Register(*test::TypeDescOf<regtest::SReloadTarget>(), module.Context), InvalidTypeId);
		ASSERT_NE(probe->Register(*test::TypeDescOf<regtest::SReloadable>(), module.Context), InvalidTypeId);
		probe->Finalize();
		ASSERT_EQ(probe->GetErrorCount(), 0u) << FString(probe->GetLastErrorText()).CStr();
		const STypeInfo& reloadable = InfoOf(*probe, "RegTest.Reloadable");
		ASSERT_TRUE(reloadable.bBound && reloadable.bFinalized);
		// It does take from every pool.
		EXPECT_EQ(InfoOf(*probe, "RegTest.ReloadMode").EnumEntries.size(), 3u);
		EXPECT_EQ(reloadable.FormerTypeNames.size(), 2u);
		EXPECT_EQ(reloadable.Fields[1].FormerNames.size(), 2u);
		EXPECT_EQ(reloadable.UpgradeVersions.size(), 1u);
		EXPECT_EQ(reloadable.ComputedTags.size(), 1u);
		EXPECT_FALSE(reloadable.TagKeys.empty());
		EXPECT_FALSE(reloadable.References.empty());
		EXPECT_FALSE(reloadable.CodeTypeClosure.empty());
		EXPECT_FALSE(reloadable.DefaultImage.empty());
		limits = MeasureUsage(*probe);
	}

	// A registry with exactly that much room: a hundred reloads fit, under the same TypeIds.
	auto registry = MakeLocalRegistry(limits);
	SFakeModule module;
	TypeId reloadable = InvalidTypeId;
	TypeId mode = InvalidTypeId;
	for (uint32 round = 0u; round < 100u; ++round)
	{
		ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SReloadTarget>(), module.Context), InvalidTypeId)
			<< "round " << round << ": " << FString(registry->GetLastErrorText()).CStr();
		const TypeId id = registry->Register(*test::TypeDescOf<regtest::SReloadable>(), module.Context);
		ASSERT_NE(id, InvalidTypeId) << "round " << round << ": " << FString(registry->GetLastErrorText()).CStr();
		registry->Finalize();
		ASSERT_EQ(registry->GetErrorCount(), 0u)
			<< "round " << round << ": " << FString(registry->GetLastErrorText()).CStr();
		ASSERT_TRUE(registry->IsBound(id) && registry->Get(id)->bFinalized) << "round " << round;
		if (round == 0u)
		{
			reloadable = id;
			mode = registry->Find("RegTest.ReloadMode").Type;
		}
		EXPECT_EQ(id, reloadable);
		EXPECT_EQ(registry->Find("RegTest.ReloadMode").Type, mode);
		registry->ReleaseModule(module.Context.Image);
		ASSERT_FALSE(registry->IsBound(id));
	}
	EXPECT_EQ(registry->GetCount(), limits.MaxTypes);
}

TEST(TypeRegistryTest, ATypeThatOnlyDerivingRefusesRefusesTheTypesThatEmbedIt)
{
	// The outer type is registered (and so derived) first; its nested type is refused afterwards, for a computed tag
	// that shadows its field. The outer type goes with it, naming the field.
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SLateOuter>(), module.Context), InvalidTypeId);
	registry->Finalize();
	const STypeInfo& inner = InfoOf(*registry, "RegTest.LateInner");
	const STypeInfo& outer = InfoOf(*registry, "RegTest.LateOuter");
	EXPECT_LT(outer.Id, inner.Id);
	EXPECT_TRUE(inner.bRefused);
	EXPECT_TRUE(outer.bRefused);
	EXPECT_FALSE(outer.bFinalized);
	EXPECT_FALSE(registry->IsBound(outer.Id));
	const FString error(registry->GetLastErrorText());
	EXPECT_TRUE(error.Contains("RegTest.LateOuter") && error.Contains("'Inner'")) << error.CStr();
}

TEST(TypeRegistryTest, NoFieldOfADataAssetOrOfItsBasesIsSerializedAsBaseNorWasOnce)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;

	// Through a base struct (a Plain type may have a field called base; a data asset deriving from it may not).
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SBaseNamed>(), module.Context), InvalidTypeId);
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SDerivedAsset>(), module.Context), InvalidTypeId);
	registry->Finalize();
	EXPECT_TRUE(registry->IsBound(registry->Find("RegTest.BaseNamed").Type));
	EXPECT_TRUE(InfoOf(*registry, "RegTest.DerivedAsset").bRefused);
	const FString error(registry->GetLastErrorText());
	EXPECT_TRUE(
		error.Contains("RegTest.DerivedAsset") && error.Contains("'base'") && error.Contains("RegTest.BaseNamed"))
		<< error.CStr();

	// As a former name.
	EXPECT_EQ(registry->Register(*test::TypeDescOf<regtest::SFormerBase>(), module.Context), InvalidTypeId);
	const FString formerError(registry->GetLastErrorText());
	EXPECT_TRUE(formerError.Contains("'Value'") && formerError.Contains("former name")) << formerError.CStr();
}

TEST(TypeRegistryTest, ABundleOnAnArrayOrAStructIsInheritedByItsSoftReferencesOnly)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SFxData>(), module.Context), InvalidTypeId);
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SBundled>(), module.Context), InvalidTypeId);
	registry->Finalize();
	const STypeInfo& bundled = InfoOf(*registry, "RegTest.Bundled");
	ASSERT_TRUE(bundled.bBound && bundled.bFinalized) << FString(registry->GetLastErrorText()).CStr();
	EXPECT_EQ(bundled.Fields[0].Bundle, "UI");

	const SReferenceInfo* icons = FindReference(bundled, "Icons");
	ASSERT_NE(icons, nullptr);
	EXPECT_EQ(icons->Bundle, "UI");
	EXPECT_TRUE(icons->bMulti);
	const SReferenceInfo* soft = FindReference(bundled, "Holder.Soft");
	ASSERT_NE(soft, nullptr);
	EXPECT_EQ(soft->Bundle, "Game");
	const SReferenceInfo* hard = FindReference(bundled, "Holder.Hard");
	ASSERT_NE(hard, nullptr);
	EXPECT_TRUE(hard->Bundle.IsEmpty());   // a hard reference loads with its owner, in no bundle
	EXPECT_TRUE(bundled.bHasBundles);
}

TEST(TypeRegistryTest, AKeyedArraysKeyMustNameAStringFieldOfItsElement)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SFxData>(), module.Context), InvalidTypeId);
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SBadKeyed>(), module.Context), InvalidTypeId);
	registry->Finalize();
	EXPECT_TRUE(InfoOf(*registry, "RegTest.BadKeyed").bRefused);
	const FString error(registry->GetLastErrorText());
	EXPECT_TRUE(error.Contains("'Modes'") && error.Contains("Nope")) << error.CStr();
}

TEST(TypeRegistryTest, ATypeWhoseDefaultCannotBeWrittenCookedIsRefused)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	ASSERT_NE(registry->Register(NoCookedHolderTypeDesc, module.Context), InvalidTypeId);
	registry->Finalize();
	EXPECT_TRUE(InfoOf(*registry, "RegTest.NoCookedHolder").bRefused);
	const FString error(registry->GetLastErrorText());
	EXPECT_TRUE(error.Contains("RegTest.NoCookedHolder") && error.Contains("cooked")) << error.CStr();
}

TEST(TypeRegistryTest, AMemberTheDefaultConstructorLeavesAloneIsZeroInTheDefaults)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	const uint32 errorsBefore = registry->GetErrorCount();
	const TypeId id = registry->Register(*test::TypeDescOf<regtest::SUninit>(), module.Context);
	ASSERT_NE(id, InvalidTypeId);
	registry->Finalize();
	const STypeInfo& info = *registry->Get(id);
	ASSERT_TRUE(info.bBound && info.bFinalized);
	// Loose (int32) is zero, Set is 2; then no references.
	const std::vector<uint8> expected { 0u, 0u, 0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
	EXPECT_EQ(std::vector<uint8>(info.DefaultImage.begin(), info.DefaultImage.end()), expected);
	const auto* instance = static_cast<const regtest::SUninit*>(registry->GetDefaultInstance(id));
	ASSERT_NE(instance, nullptr);
	EXPECT_EQ(instance->Loose, 0);
#if FRT_BUILD_DEBUG
	// Debug names the type: built over other bytes, its default differs.
	EXPECT_EQ(registry->GetErrorCount(), errorsBefore + 1u);
	EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("RegTest.Uninit"))
		<< FString(registry->GetLastErrorText()).CStr();
#else
	EXPECT_EQ(registry->GetErrorCount(), errorsBefore);
#endif
}

TEST(TypeRegistryTest, ADescriptorWhoseSizeIsNotItsKindsIsRefused)
{
	auto registry = MakeLocalRegistry();
	SFakeModule module;
	static constexpr STypeDesc bigInt { .Name = "RegTest.BigInt", .Kind = EKind::Int32, .Size = 16u, .Alignment = 4u };
	EXPECT_EQ(registry->Register(bigInt, module.Context), InvalidTypeId);
	EXPECT_TRUE(FString(registry->GetLastErrorText()).Contains("malformed"))
		<< FString(registry->GetLastErrorText()).CStr();

	static constexpr SEnumEntry wideEntries[] = { { "A", 0 } };
	static constexpr SEnumDesc wideEnum { .Entries = wideEntries, .UnderlyingSize = 16u };
	static constexpr STypeDesc wide {
		.Name = "RegTest.WideEnum",
		.Kind = EKind::Enum,
		.Size = 16u,
		.Alignment = 8u,
		.Enum = &wideEnum
	};
	EXPECT_EQ(registry->Register(wide, module.Context), InvalidTypeId);

	static constexpr STypeDesc shortRef {
		.Kind = EKind::AssetRef,
		.Size = 4u,
		.Alignment = 4u,
		.TargetTypeName = "RegTest.FxData"
	};
	EXPECT_EQ(registry->Register(shortRef, module.Context), InvalidTypeId);
	static constexpr STypeDesc shortRowRef {
		.Kind = EKind::RowRef,
		.Size = 8u,
		.Alignment = 8u,
		.TargetTypeName = "RegTest.AmmoRow"
	};
	EXPECT_EQ(registry->Register(shortRowRef, module.Context), InvalidTypeId);

	// A scalar of its kind's own shape passes.
	static constexpr STypeDesc otherInt {
		.Name = "RegTest.OtherInt",
		.Kind = EKind::Int32,
		.Size = 4u,
		.Alignment = 4u
	};
	EXPECT_NE(registry->Register(otherInt, module.Context), InvalidTypeId);
}

TEST(TypeRegistryTest, ATypeTwoModulesShareStaysBoundWhenItsFirstRegistrantIsReleased)
{
	auto registry = MakeLocalRegistry();
	SFakeModule first("RegTest.First");
	SFakeModule second("RegTest.Second");
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SSharedA>(), first.Context), InvalidTypeId);
	registry->Finalize();
	ASSERT_NE(registry->Register(*test::TypeDescOf<regtest::SSharedB>(), second.Context), InvalidTypeId);
	registry->Finalize();
	const TypeId array = registry->Find("Array<int32>").Type;
	ASSERT_NE(array, InvalidTypeId);
	EXPECT_EQ(registry->Get(array)->Module, "RegTest.First");

	// The first module goes (first in, first out): the second's type keeps a bound field type, now its own.
	registry->ReleaseModule(first.Context.Image);
	EXPECT_TRUE(registry->VerifyReleased(first.Context.Image));
	EXPECT_FALSE(registry->IsBound(registry->Find("RegTest.SharedA").Type));
	const TypeId shared = registry->Find("RegTest.SharedB").Type;
	ASSERT_TRUE(registry->IsBound(shared));
	EXPECT_EQ(registry->Find("Array<int32>").Type, array);
	ASSERT_TRUE(registry->IsBound(array));
	EXPECT_EQ(registry->Get(array)->Module, "RegTest.Second");
	EXPECT_NE(registry->Get(array)->Desc, nullptr);
	EXPECT_TRUE(registry->Get(array)->bFinalized);
	EXPECT_EQ(registry->Get(shared)->Fields[0].Type, array);

	// And it goes with the second module.
	registry->ReleaseModule(second.Context.Image);
	EXPECT_FALSE(registry->IsBound(array));
	EXPECT_EQ(registry->GetErrorCount(), 0u) << FString(registry->GetLastErrorText()).CStr();
}
