// The schema lock (design §6.6, M5 brief G5): a module's lock lists its named types (name, kind, role, version, base,
// former names, an enum's entries) and their serialized fields (name, kind chain, type name, former names), sorted, and
// round-trips through its canonical text (FormatVersion 3; FormatVersion 1 and 2 locks still read; the enum entries'
// former names of version 3 are EnumFormerNamesTest.cpp's); the check reports
// TYPE002 exactly for a serialized name gone without a FormerName or upgrader (a field, an enum entry, a document type,
// a Plain struct or enum no locked field leads to, or a field's or entry's name below a field that leads to a struct or
// enum of the module), a document type's role change, a kind change outside the built-in conversions without a version
// bump, and a former name reused (as a name or a former name), and for nothing else (an added field, entry or type, a
// renamed field or type that keeps its old name, a built-in conversion). Only the owning document type's version and
// upgraders excuse a change, a nested struct's, an enum's or a base's own never do; a message names the update command
// of its lock (--engine for Core's). The live lock comes from the registry, filtered by the registering module, so a
// module whose types are released has none.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <memory>
#include <optional>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/SchemaLock.h"
#include "Reflect/ScopedTestTypes.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::reflect;


namespace locktest
{
enum class EGrade : uint8
{
	Common,
	Rare,
	Epic
};


struct SFireMode
{
	FString Name;
	float RoundsPerMinute = 600.f;
};


struct SItemBase
{
	FString DisplayName;
	int32 Price = 10;
};


struct SWeapon : SItemBase
{
	float Damage = 10.f;
	EGrade Grade = EGrade::Common;
	TArray<SFireMode> FireModes;
	std::optional<int32> Override;
	TStringMap<float> Multipliers;
	assets::TSoftAssetRef<SWeapon> Upgrade;
	int32 Cache = 0;
};


struct SAmmoRow
{
	int32 Damage = 1;
};


bool UpgradeWeapon (SUpgradeContext& /*Context*/, SDataNodeRef /*Object*/)
{
	return true;
}


// Two builds of one data asset type, "LockTest.Item", for the end-to-end check on local registries.
struct SItemV1
{
	int32 Count = 1;
	float Weight = 1.f;
};


struct SItemDropped
{
	int32 Count = 1;
};


struct SItemRenamed
{
	int32 Amount = 1;
	float Weight = 1.f;
};


struct SItemRekinded
{
	SFireMode Count;
	float Weight = 1.f;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	locktest::EGrade,
	FRT_ENUM_ENTRY(locktest::EGrade, Common),
	FRT_ENUM_ENTRY(locktest::EGrade, Rare),
	FRT_ENUM_ENTRY(locktest::EGrade, Epic));
FRT_DECLARE_TYPE(locktest::EGrade, "LockTest.Grade");
FRT_DECLARE_TYPE(locktest::SFireMode, "LockTest.FireMode");
FRT_DECLARE_TYPE(locktest::SItemBase, "LockTest.ItemBase");
FRT_DECLARE_TYPE(locktest::SWeapon, "LockTest.Weapon");
FRT_DECLARE_TYPE(locktest::SAmmoRow, "LockTest.AmmoRow");
FRT_DECLARE_TYPE(locktest::SItemV1, "LockTest.Item");
FRT_DECLARE_TYPE(locktest::SItemDropped, "LockTest.Item");
FRT_DECLARE_TYPE(locktest::SItemRenamed, "LockTest.Item");
FRT_DECLARE_TYPE(locktest::SItemRekinded, "LockTest.Item");

FRT_REFLECT_STRUCT(locktest::SFireMode)
	FRT_FIELD(Name)
	FRT_FIELD(RoundsPerMinute)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(locktest::SItemBase)
	FRT_FIELD(DisplayName)
	FRT_FIELD(Price)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	locktest::SWeapon,
	meta::DataAsset,
	meta::Base<locktest::SItemBase>(),
	meta::Version(3),
	meta::FormerTypeNames("LockTest.Gun"),
	meta::Upgrade(1, &locktest::UpgradeWeapon),
	meta::Upgrade(2, &locktest::UpgradeWeapon))
	FRT_FIELD(Damage, meta::FormerNames("BaseDamage", "Dmg"))
	FRT_FIELD(Grade)
	FRT_FIELD(FireModes, meta::Keyed("Name"))
	FRT_FIELD(Override)
	FRT_FIELD(Multipliers)
	FRT_FIELD(Upgrade)
	FRT_TRANSIENT(Cache)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(locktest::SAmmoRow, meta::TableRow)
	FRT_FIELD(Damage)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(locktest::SItemV1, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(locktest::SItemDropped, meta::DataAsset)
	FRT_FIELD(Count)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(locktest::SItemRenamed, meta::DataAsset)
	FRT_FIELD(Amount, meta::FormerNames("Count"))
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(locktest::SItemRekinded, meta::DataAsset, meta::Version(2))
	FRT_FIELD(Count)
	FRT_FIELD(Weight)
FRT_REFLECT_END()


namespace
{
constexpr FStringLiteral Subject = "/Project/Schemas/Game.types.lock.yml";

SSchemaLockField Field (
	FStringView Name,
	std::initializer_list<EKind> Kinds,
	FStringView Type = {},
	std::initializer_list<FStringView> FormerNames = {})
{
	SSchemaLockField field;
	field.Name = FString(Name);
	field.Kinds.assign(Kinds.begin(), Kinds.end());
	field.Type = FString(Type);
	for (const FStringView former : FormerNames)
	{
		field.FormerNames.emplace_back(former);
	}
	return field;
}

// Field, as a meta::Keyed array keyed by Key.
SSchemaLockField KeyedField (SSchemaLockField Field, FStringView Key)
{
	Field.Keyed = FString(Key);
	return Field;
}

SSchemaLockType Type (
	FStringView Name,
	ETypeRole Role,
	uint32 Version,
	std::vector<SSchemaLockField> Fields,
	std::initializer_list<FStringView> FormerNames = {},
	std::vector<uint32> Upgrades = {})
{
	SSchemaLockType type;
	type.Name = FString(Name);
	type.Role = Role;
	type.Version = Version;
	type.Fields = std::move(Fields);
	for (const FStringView former : FormerNames)
	{
		type.FormerNames.emplace_back(former);
	}
	type.UpgradeVersions = std::move(Upgrades);
	return type;
}

SSchemaLock Lock (std::vector<SSchemaLockType> Types)
{
	SSchemaLock lock;
	lock.Module = FString("Game");
	lock.Types = std::move(Types);
	return lock;
}

// The weapon type every rule case starts from.
SSchemaLockType Weapon (
	uint32 Version = 1u,
	std::vector<SSchemaLockField> Fields = {
		Field("Damage", { EKind::Int32 }, "int32"), Field("Name", { EKind::String }, "string")
	})
{
	return Type("Game.Weapon", ETypeRole::DataAsset, Version, std::move(Fields));
}

// The field paths of the TYPE002 diagnostics Check reports, each checked for its code, severity and subject.
std::vector<FString> Check (const SSchemaLock& Locked, const SSchemaLock& Live)
{
	std::vector<SDiagnostic> diagnostics;
	CheckSchemaLock(Locked, Live, Subject, diagnostics);
	std::vector<FString> paths;
	for (const SDiagnostic& diagnostic : diagnostics)
	{
		EXPECT_EQ(diagnostic.Code, assets::Type002) << diagnostic.Message.CStr();
		EXPECT_EQ(diagnostic.Severity, ESeverity::Error);
		EXPECT_EQ(diagnostic.Subject, Subject);
		EXPECT_FALSE(diagnostic.Message.IsEmpty());
		paths.push_back(diagnostic.FieldPath);
	}
	return paths;
}

std::vector<FString> Paths (std::initializer_list<FStringView> Paths)
{
	std::vector<FString> paths;
	for (const FStringView path : Paths)
	{
		paths.emplace_back(path);
	}
	return paths;
}

const SSchemaLockType* FindType (const SSchemaLock& Lock, FStringView Name)
{
	for (const SSchemaLockType& type : Lock.Types)
	{
		if (type.Name == Name)
		{
			return &type;
		}
	}
	return nullptr;
}

const SSchemaLockField* FindField (const SSchemaLockType& Type, FStringView Name)
{
	for (const SSchemaLockField& field : Type.Fields)
	{
		if (field.Name == Name)
		{
			return &field;
		}
	}
	return nullptr;
}

SSchemaLock WithoutUpgrades (SSchemaLock Lock)
{
	for (SSchemaLockType& type : Lock.Types)
	{
		type.UpgradeVersions.clear();
	}
	return Lock;
}

// A local registry with Core's builtins, and a fake module image for it.
std::unique_ptr<CTypeRegistry> MakeLocalRegistry ()
{
	auto registry = std::make_unique<CTypeRegistry>();
	const STypeDesc* const builtins[] = {
		&BoolTypeDesc, &Int8TypeDesc, &Int16TypeDesc, &Int32TypeDesc, &Int64TypeDesc, &UInt8TypeDesc, &UInt16TypeDesc,
		&UInt32TypeDesc, &UInt64TypeDesc, &FloatTypeDesc, &DoubleTypeDesc, &StringTypeDesc
	};
	for (const STypeDesc* type : builtins)
	{
		EXPECT_NE(registry->RegisterCore(*type), InvalidTypeId);
	}
	return registry;
}


struct SFakeModule
{
	uint8 Bytes[16] = {};
	SRegisterContext Context;

	SFakeModule ()
	{
		Context.Image = platform::SModuleImage { Bytes, Bytes + sizeof(Bytes) };
		Context.ModuleName = "LockTest.Module";
	}
};


// The lock of one build of LockTest.Item, registered alone in a local registry.
SSchemaLock BuildItemLock (const STypeDesc& Item)
{
	std::unique_ptr<CTypeRegistry> registry = MakeLocalRegistry();
	SFakeModule module;
	EXPECT_NE(registry->Register(Item, module.Context), InvalidTypeId) << FString(registry->GetLastErrorText()).CStr();
	registry->Finalize();
	return BuildSchemaLock(*registry, "LockTest.Module");
}
}


TEST(SchemaLockTest, AnUnchangedOrGrownModuleHoldsItsLock)
{
	EXPECT_TRUE(Check(Lock({ Weapon() }), Lock({ Weapon() })).empty());

	// A field and a type added: no file holds them yet.
	SSchemaLockType grown = Weapon(
		1u,
		{
			Field("Damage", { EKind::Int32 }, "int32"), Field("Name", { EKind::String }, "string"),
			Field("Weight", { EKind::Float }, "float")
		});
	EXPECT_TRUE(Check(Lock({ Weapon() }), Lock({ grown, Type("Game.Shield", ETypeRole::DataAsset, 1u, {}) })).empty());

	// The order of the types and fields does not matter.
	SSchemaLockType reordered =
		Weapon(1u, { Field("Name", { EKind::String }, "string"), Field("Damage", { EKind::Int32 }, "int32") });
	EXPECT_TRUE(Check(Lock({ Weapon() }), Lock({ reordered })).empty());
}

TEST(SchemaLockTest, AFieldGoneWithoutAFormerNameOrUpgraderIsReported)
{
	const SSchemaLock locked = Lock({ Weapon() });
	const SSchemaLockField name = Field("Name", { EKind::String }, "string");

	// Gone.
	EXPECT_EQ(Check(locked, Lock({ Weapon(1u, { name }) })), Paths({ "Game.Weapon.Damage" }));
	// Renamed, with the old name kept as a former name: read through the alias.
	EXPECT_TRUE(
		Check(locked, Lock({ Weapon(1u, { Field("BaseDamage", { EKind::Int32 }, "int32", { "Damage" }), name }) }))
			.empty());
	// A version bump alone is not enough...
	EXPECT_EQ(Check(locked, Lock({ Weapon(2u, { name }) })), Paths({ "Game.Weapon.Damage" }));
	// ...nor an upgrader from a version before the locked one (it never runs on files of the locked version)...
	SSchemaLock old = Lock({ Weapon(2u, { name }) });
	old.Types[0].UpgradeVersions = { 0u };
	SSchemaLock lockedV1 = Lock({ Weapon(1u) });
	EXPECT_EQ(Check(lockedV1, old), Paths({ "Game.Weapon.Damage" }));
	// ...but a bump with an upgrader from the locked version or later is.
	SSchemaLock upgraded = Lock({ Weapon(3u, { name }) });
	upgraded.Types[0].UpgradeVersions = { 2u };
	EXPECT_TRUE(Check(Lock({ Weapon(2u) }), upgraded).empty());
	EXPECT_TRUE(Check(Lock({ Weapon(1u) }), upgraded).empty())
		<< "a v1 file reaches the upgrader from 2 (no step for 1)";
}

TEST(SchemaLockTest, AKindChangeOutsideTheBuiltinConversionsNeedsAVersionBump)
{
	const SSchemaLock locked = Lock({ Weapon() });
	const SSchemaLockField name = Field("Name", { EKind::String }, "string");
	const auto with = [&] (SSchemaLockField Damage, uint32 Version = 1u)
	{
		return Lock({ Weapon(Version, { std::move(Damage), name }) });
	};

	// Built-in conversions: integer widths, integer to float, an optional of the same kind.
	EXPECT_TRUE(Check(locked, with(Field("Damage", { EKind::Int64 }, "int64"))).empty());
	EXPECT_TRUE(Check(locked, with(Field("Damage", { EKind::Float }, "float"))).empty());
	EXPECT_TRUE(Check(locked, with(Field("Damage", { EKind::Optional, EKind::Int32 }, "Optional<int32>"))).empty());
	// Not built in: an integer that became a struct, or text.
	EXPECT_EQ(Check(locked, with(Field("Damage", { EKind::Struct }, "Game.Damage"))), Paths({ "Game.Weapon.Damage" }));
	EXPECT_EQ(Check(locked, with(Field("Damage", { EKind::String }, "string"))), Paths({ "Game.Weapon.Damage" }));
	EXPECT_EQ(
		Check(locked, with(Field("Damage", { EKind::Array, EKind::Int32 }, "Array<int32>"))),
		Paths({ "Game.Weapon.Damage" }));
	// The same changes with a version bump (an upgrader converts the files).
	EXPECT_TRUE(Check(locked, with(Field("Damage", { EKind::Struct }, "Game.Damage"), 2u)).empty());
	// The renamed field's kind is checked too.
	EXPECT_EQ(
		Check(locked, with(Field("Hits", { EKind::Struct }, "Game.Damage", { "Damage" }))),
		Paths({ "Game.Weapon.Damage" }));

	// Element kinds below a container convert pairwise.
	const SSchemaLock list =
		Lock({ Weapon(1u, { Field("Damage", { EKind::Array, EKind::Int32 }, "Array<int32>"), name }) });
	EXPECT_TRUE(Check(list, with(Field("Damage", { EKind::Array, EKind::Double }, "Array<double>"))).empty());
	EXPECT_TRUE(
		Check(list, with(Field("Damage", { EKind::Array, EKind::Optional, EKind::Int16 }, "Array<Optional<int16>>")))
			.empty());
	EXPECT_EQ(
		Check(list, with(Field("Damage", { EKind::Array, EKind::Struct }, "Array<Game.Hit>"))),
		Paths({ "Game.Weapon.Damage" }));
	EXPECT_EQ(
		Check(list, with(Field("Damage", { EKind::StringMap, EKind::Int32 }, "StringMap<int32>"))),
		Paths({ "Game.Weapon.Damage" }));
}

TEST(SchemaLockTest, AnArrayTurnedKeyedOrPlainOrGivenAnotherKeyIsAKindChange)
{
	// A keyed array is a map keyed by its key field in text, a plain one a sequence: files of one cannot be read as the other.
	const SSchemaLockField name = Field("Name", { EKind::String }, "string");
	const SSchemaLockField plain = Field("Modes", { EKind::Array, EKind::Struct }, "Array<Game.FireMode>");
	const SSchemaLockField keyed = KeyedField(plain, "Name");
	const auto with = [&] (SSchemaLockField Modes, uint32 Version = 1u)
	{
		return Lock({ Weapon(Version, { std::move(Modes), name }) });
	};

	EXPECT_TRUE(Check(with(keyed), with(keyed)).empty());
	EXPECT_EQ(Check(with(plain), with(keyed)), Paths({ "Game.Weapon.Modes" }));
	EXPECT_EQ(Check(with(keyed), with(plain)), Paths({ "Game.Weapon.Modes" }));
	EXPECT_EQ(Check(with(keyed), with(KeyedField(plain, "Id"))), Paths({ "Game.Weapon.Modes" }));
	// The message names both forms.
	std::vector<SDiagnostic> diagnostics;
	CheckSchemaLock(with(keyed), with(plain), Subject, diagnostics);
	ASSERT_EQ(diagnostics.size(), 1u);
	EXPECT_TRUE(diagnostics[0].Message.View().Contains("Array<Struct> keyed by Name to Array<Struct>,"))
		<< diagnostics[0].Message.CStr();
	// With a version bump (an upgrader converts the files), as for any kind change.
	EXPECT_TRUE(Check(with(plain), with(keyed, 2u)).empty());

	// The key field renamed with meta::FormerNames (FireMode's Name now Id, keyed by Id): files hold the keys as map keys,
	// which fill Id alike, so the new key is no kind change. A new key the element's key field does not list as a former
	// name still is, as is a key change whose element type is not in the lock.
	const SSchemaLockType fireMode =
		Type("Game.FireMode", ETypeRole::Plain, 1u, { name, Field("Rate", { EKind::Float }, "float") });
	const SSchemaLockType renamedMode = Type(
		"Game.FireMode", ETypeRole::Plain, 1u,
		{ Field("Id", { EKind::String }, "string", { "Name" }), Field("Rate", { EKind::Float }, "float") });
	const SSchemaLockType otherMode = Type(
		"Game.FireMode", ETypeRole::Plain, 1u,
		{ name, Field("Id", { EKind::String }, "string"), Field("Rate", { EKind::Float }, "float") });
	const auto withMode = [&] (SSchemaLockField Modes, const SSchemaLockType& Mode)
	{
		return Lock({ Weapon(1u, { std::move(Modes), name }), Mode });
	};
	const SSchemaLock lockedModes = withMode(keyed, fireMode);
	EXPECT_TRUE(Check(lockedModes, withMode(KeyedField(plain, "Id"), renamedMode)).empty());
	EXPECT_EQ(Check(lockedModes, withMode(KeyedField(plain, "Id"), otherMode)), Paths({ "Game.Weapon.Modes" }));
	EXPECT_EQ(Check(lockedModes, withMode(plain, renamedMode)), Paths({ "Game.Weapon.Modes" }))
		<< "keyed to plain stays a kind change";
}

TEST(SchemaLockTest, AFieldsNestedTypeThatChangedIsCheckedUnderTheField)
{
	const SSchemaLockField name = Field("Name", { EKind::String }, "string");
	const SSchemaLockField rate = Field("RoundsPerMinute", { EKind::Float }, "float");
	const SSchemaLockField burst = Field("Burst", { EKind::Int32 }, "int32");
	const auto weapon = [] (FStringView Leaf, uint32 Version = 1u, std::vector<uint32> Upgrades = {})
	{
		SSchemaLockType type = Weapon(
			Version,
			{ Field("FireModes", { EKind::Array, EKind::Struct }, FString::Format("Array<{}>", Leaf).View()) });
		type.UpgradeVersions = std::move(Upgrades);
		return type;
	};
	const SSchemaLockType fireMode = Type("Game.FireMode", ETypeRole::Plain, 1u, { burst, name, rate });
	const SSchemaLockType shotMode = Type("Game.ShotMode", ETypeRole::Plain, 1u, { name, rate });
	const SSchemaLock locked = Lock({ weapon("Game.FireMode"), fireMode });

	// The nested struct renamed without FormerTypeNames (legal: its name is in no file) and Burst dropped: files hold
	// FireModes.*.Burst.
	EXPECT_EQ(Check(locked, Lock({ weapon("Game.ShotMode"), shotMode })), Paths({ "Game.Weapon.FireModes.Burst" }));
	// The field pointed at another struct, the old one still there.
	EXPECT_EQ(
		Check(locked, Lock({ weapon("Game.ShotMode"), fireMode, shotMode })), Paths({ "Game.Weapon.FireModes.Burst" }));
	// Renamed with every field kept, or the dropped field's name kept as a former name: nothing gone.
	SSchemaLockType kept = fireMode;
	kept.Name = FString("Game.ShotMode");
	EXPECT_TRUE(Check(locked, Lock({ weapon("Game.ShotMode"), kept })).empty());
	SSchemaLockType aliased = Type(
		"Game.ShotMode", ETypeRole::Plain, 1u, { name, rate, Field("Shots", { EKind::Int32 }, "int32", { "Burst" }) });
	EXPECT_TRUE(Check(locked, Lock({ weapon("Game.ShotMode"), aliased })).empty());
	// Renamed through FormerTypeNames: the two are compared as one type, still under the field that holds it.
	SSchemaLockType renamed = shotMode;
	renamed.FormerNames = { FString("Game.FireMode") };
	EXPECT_EQ(Check(locked, Lock({ weapon("Game.ShotMode"), renamed })), Paths({ "Game.Weapon.FireModes.Burst" }));
	// The same type, Burst dropped: reported under the field too, not under the nested type by itself.
	EXPECT_EQ(
		Check(locked, Lock({ weapon("Game.FireMode"), Type("Game.FireMode", ETypeRole::Plain, 1u, { name, rate }) })),
		Paths({ "Game.Weapon.FireModes.Burst" }));
	// The owner's version bump with an upgrader from the locked version converts the files.
	EXPECT_TRUE(Check(locked, Lock({ weapon("Game.ShotMode", 2u, { 1u }), shotMode })).empty());
	// A kind change one level down needs the owner's version bump.
	const SSchemaLockType rekinded =
		Type("Game.ShotMode", ETypeRole::Plain, 1u, { Field("Burst", { EKind::String }, "string"), name, rate });
	EXPECT_EQ(Check(locked, Lock({ weapon("Game.ShotMode"), rekinded })), Paths({ "Game.Weapon.FireModes.Burst" }));
	EXPECT_TRUE(Check(locked, Lock({ weapon("Game.ShotMode", 2u), rekinded })).empty());

	// A recursive type is compared once per pair of types: the walk ends.
	const SSchemaLock tree = Lock({
		Type("Game.Doc", ETypeRole::DataAsset, 1u, { Field("Root", { EKind::Struct }, "Game.Node") }),
		Type(
			"Game.Node", ETypeRole::Plain, 1u,
			{
				Field("Children", { EKind::Array, EKind::Struct }, "Array<Game.Node>"),
				Field("Value", { EKind::Int32 }, "int32")
			})
	});
	const SSchemaLock retyped = Lock({
		Type("Game.Doc", ETypeRole::DataAsset, 1u, { Field("Root", { EKind::Struct }, "Game.Tree") }),
		Type(
			"Game.Tree", ETypeRole::Plain, 1u,
			{ Field("Children", { EKind::Array, EKind::Struct }, "Array<Game.Tree>") })
	});
	EXPECT_EQ(Check(tree, retyped), Paths({ "Game.Doc.Root.Value" }));
}

TEST(SchemaLockTest, AnEnumEntryGoneIsReported)
{
	SSchemaLockType grade = Type("Game.Grade", ETypeRole::Plain, 1u, {});
	grade.Kind = EKind::Enum;
	grade.Entries = Paths({ "Common", "Epic", "Rare" });
	const SSchemaLock locked = Lock({ grade });

	// Renamed or removed: files that say Epic no longer read.
	SSchemaLockType renamed = grade;
	renamed.Entries = Paths({ "Common", "Legendary", "Rare" });
	EXPECT_EQ(Check(locked, Lock({ renamed })), Paths({ "Game.Grade.Epic" }));
	// Added or reordered: nothing.
	SSchemaLockType grown = grade;
	grown.Entries = Paths({ "Common", "Epic", "Legendary", "Rare" });
	EXPECT_TRUE(Check(locked, Lock({ grown })).empty());

	// A field whose enum became another enum without the entry: reported under the field.
	SSchemaLockType rank = Type("Game.Rank", ETypeRole::Plain, 1u, {});
	rank.Kind = EKind::Enum;
	rank.Entries = Paths({ "Common", "Rare" });
	const SSchemaLock withField = Lock({ Weapon(1u, { Field("Grade", { EKind::Enum }, "Game.Grade") }), grade });
	EXPECT_EQ(
		Check(withField, Lock({ Weapon(1u, { Field("Grade", { EKind::Enum }, "Game.Rank") }), rank })),
		Paths({ "Game.Weapon.Grade" }));
	rank.Entries = Paths({ "Common", "Epic", "Rare" });
	EXPECT_TRUE(Check(withField, Lock({ Weapon(1u, { Field("Grade", { EKind::Enum }, "Game.Rank") }), rank })).empty());
}

TEST(SchemaLockTest, ANestedOrBaseTypesChangeIsExcusedOnlyByTheVersionOfTheDocumentTypeThatHoldsIt)
{
	// Only a document type's upgraders run (over the whole tree), so a Plain struct's or enum's own version and upgraders
	// excuse nothing, and the owning document type's do.
	const SSchemaLockField rate = Field("Rate", { EKind::Float }, "float");
	const SSchemaLockField burst = Field("Burst", { EKind::Int32 }, "int32");
	const SSchemaLockField price = Field("Price", { EKind::Int32 }, "int32");
	const SSchemaLockField mode = Field("Mode", { EKind::Struct }, "Game.FireMode");
	const SSchemaLockField grade = Field("Grade", { EKind::Enum }, "Game.Grade");
	const auto weapon = [&] (uint32 Version, std::vector<SSchemaLockField> Fields, std::vector<uint32> Upgrades = {})
	{
		SSchemaLockType type = Weapon(Version, std::move(Fields));
		type.Base = FString("Game.ItemBase");
		type.UpgradeVersions = std::move(Upgrades);
		return type;
	};
	const auto plain = [] (
		FStringView Name,
		std::vector<SSchemaLockField> Fields,
		uint32 Version = 1u,
		std::vector<uint32> Upgrades = {})
	{
		return Type(Name, ETypeRole::Plain, Version, std::move(Fields), {}, std::move(Upgrades));
	};
	const auto grades =
		[] (std::initializer_list<FStringView> Entries, uint32 Version = 1u, std::vector<uint32> Upgrades = {})
	{
		SSchemaLockType type = Type("Game.Grade", ETypeRole::Plain, Version, {}, {}, std::move(Upgrades));
		type.Kind = EKind::Enum;
		type.Entries = Paths(Entries);
		return type;
	};
	const SSchemaLock locked = Lock({
		weapon(1u, { grade, mode, price }), plain("Game.ItemBase", { price }), plain("Game.FireMode", { burst, rate }),
		grades({ "Common", "Epic" })
	});

	// A nested struct drops a field and bumps its own version with an upgrader: still reported, under the field, naming
	// the document type whose upgrader would have to convert it.
	std::vector<SDiagnostic> diagnostics;
	const SSchemaLock ownBump = Lock({
		weapon(1u, { grade, mode, price }), plain("Game.ItemBase", { price }),
		plain("Game.FireMode", { rate }, 2u, { 1u }), grades({ "Common", "Epic" })
	});
	CheckSchemaLock(locked, ownBump, Subject, diagnostics);
	ASSERT_EQ(diagnostics.size(), 1u);
	EXPECT_EQ(diagnostics[0].FieldPath, "Game.Weapon.Mode.Burst");
	EXPECT_TRUE(diagnostics[0].Message.View().Contains("meta::Version of Game.Weapon"))
		<< diagnostics[0].Message.CStr();
	// The same for an enum entry.
	EXPECT_EQ(
		Check(
			locked,
			Lock({
				weapon(1u, { grade, mode, price }), plain("Game.ItemBase", { price }),
				plain("Game.FireMode", { burst, rate }), grades({ "Common" }, 2u, { 1u })
			})),
		Paths({ "Game.Weapon.Grade" }));
	// The owning data asset bumps with an upgrader from the locked version: nothing, for the nested struct, the enum and
	// the base alike.
	EXPECT_TRUE(Check(
		locked,
		Lock({
			weapon(2u, { grade, mode }, { 1u }), plain("Game.ItemBase", {}),
			plain("Game.FireMode", { rate }), grades({ "Common" })
		})).empty());
	// A base's field gone without it: reported once, under the document type that holds it, not under the base too.
	EXPECT_EQ(
		Check(
			locked,
			Lock({
				weapon(1u, { grade, mode }), plain("Game.ItemBase", {}), plain("Game.FireMode", { burst, rate }),
				grades({ "Common", "Epic" })
			})),
		Paths({ "Game.Weapon.Price" }));

	// A FormatVersion 1 lock wrote no Base: the live type says which base its flattened fields came from, so the base is
	// judged through the document type all the same, until --update rewrites the lock.
	SSchemaLock lockedV1 = locked;
	lockedV1.FormatVersion = 1u;
	for (SSchemaLockType& type : lockedV1.Types)
	{
		type.Base = FString();
	}
	EXPECT_TRUE(Check(
		lockedV1,
		Lock({
			weapon(2u, { grade, mode }, { 1u }), plain("Game.ItemBase", {}),
			plain("Game.FireMode", { burst, rate }), grades({ "Common", "Epic" })
		})).empty());
	EXPECT_EQ(
		Check(
			lockedV1,
			Lock({
				weapon(1u, { grade, mode }), plain("Game.ItemBase", {}), plain("Game.FireMode", { burst, rate }),
				grades({ "Common", "Epic" })
			})),
		Paths({ "Game.Weapon.Price" }));

	// Two document types hold the nested struct: only the one that does not convert its files is reported.
	const SSchemaLockType shield = Type("Game.Shield", ETypeRole::DataAsset, 1u, { mode });
	SSchemaLockType shieldBumped = Type("Game.Shield", ETypeRole::DataAsset, 2u, { mode }, {}, { 1u });
	EXPECT_EQ(
		Check(
			Lock({ weapon(1u, { mode }), shield, plain("Game.FireMode", { burst, rate }) }),
			Lock({ weapon(1u, { mode }), shieldBumped, plain("Game.FireMode", { rate }) })),
		Paths({ "Game.Weapon.Mode.Burst" }));
}

TEST(SchemaLockTest, TheMessagesNameTheUpdateCommandOfTheirLock)
{
	const auto message = [] (FStringView Module)
	{
		SSchemaLock locked = Lock({ Weapon() });
		SSchemaLock live = Lock({ Weapon(1u, { Field("Name", { EKind::String }, "string") }) });
		locked.Module = FString(Module);
		live.Module = FString(Module);
		std::vector<SDiagnostic> diagnostics;
		CheckSchemaLock(locked, live, Subject, diagnostics);
		return diagnostics.size() == 1u ? diagnostics[0].Message : FString();
	};
	EXPECT_TRUE(message("Core").View().Contains("FRT.bat assets schema-lock --update --engine"))
		<< message("Core").CStr();
	EXPECT_TRUE(message("Game").View().Contains("FRT.bat assets schema-lock --update")) << message("Game").CStr();
	EXPECT_FALSE(message("Game").View().Contains("--engine")) << message("Game").CStr();
}

TEST(SchemaLockTest, ADocumentTypesRoleChangeIsReported)
{
	// Documents name a data asset in $type and a row type in $rowType; another role stops them routing (TYPE001).
	for (const ETypeRole role : { ETypeRole::Plain, ETypeRole::TableRow })
	{
		SSchemaLockType changed = Weapon();
		changed.Role = role;
		EXPECT_EQ(Check(Lock({ Weapon() }), Lock({ changed })), Paths({ "Game.Weapon" }));
	}
	// A Plain type that became a data asset is new to documents: nothing.
	SSchemaLockType plain = Weapon();
	plain.Role = ETypeRole::Plain;
	EXPECT_TRUE(Check(Lock({ plain }), Lock({ Weapon() })).empty());
}

TEST(SchemaLockTest, ADocumentTypeGoneWithoutAFormerTypeNameIsReported)
{
	const SSchemaLockType row =
		Type("Game.AmmoRow", ETypeRole::TableRow, 1u, { Field("Damage", { EKind::Int32 }, "int32") });
	const SSchemaLockType nested =
		Type("Game.FireMode", ETypeRole::Plain, 1u, { Field("Rate", { EKind::Float }, "float") });
	SSchemaLockType grade = Type("Game.Grade", ETypeRole::Plain, 1u, {});
	grade.Kind = EKind::Enum;
	const SSchemaLockType weapon = Weapon(
		1u,
		{
			Field("Damage", { EKind::Int32 }, "int32"), Field("Name", { EKind::String }, "string"),
			Field("Mode", { EKind::Struct }, "Game.FireMode"), Field("Grade", { EKind::Enum }, "Game.Grade")
		});
	const SSchemaLock locked = Lock({ weapon, row, nested, grade });

	// A data asset and a row type are named in documents ($type, $rowType); a nested struct's or an enum's name is not,
	// and the locked fields that lead to them answer for them (with their owner, here gone itself).
	EXPECT_EQ(Check(locked, Lock({})), Paths({ "Game.Weapon", "Game.AmmoRow" }));

	// Renamed with FormerTypeNames: the fields are checked against the renamed type.
	SSchemaLockType renamed = weapon;
	renamed.Name = FString("Game.WeaponData");
	renamed.FormerNames = { FString("Game.Weapon") };
	SSchemaLockType renamedRow = row;
	renamedRow.Name = FString("Game.AmmoData");
	renamedRow.FormerNames = { FString("Game.AmmoRow") };
	EXPECT_TRUE(Check(locked, Lock({ renamed, renamedRow, nested, grade })).empty());
	renamed.Fields.erase(renamed.Fields.begin() + 1);
	EXPECT_EQ(Check(locked, Lock({ renamed, renamedRow, nested, grade })), Paths({ "Game.WeaponData.Name" }));

	// A Plain struct or enum no locked field of the module leads to is reported when it goes: other modules' documents
	// may hold its names (a Core struct in a game's data). Renamed through FormerTypeNames, it is no loss.
	EXPECT_EQ(Check(Lock({ Weapon(), nested, grade }), Lock({ Weapon() })), Paths({ "Game.FireMode", "Game.Grade" }));
	SSchemaLockType renamedNested = nested;
	renamedNested.Name = FString("Game.ShotMode");
	renamedNested.FormerNames = { FString("Game.FireMode") };
	EXPECT_TRUE(Check(Lock({ Weapon(), nested, grade }), Lock({ Weapon(), renamedNested, grade })).empty());
}

TEST(SchemaLockTest, AFormerNameUsedForTwoThingsIsReported)
{
	// A live type's former name that is another live type's name, or another type's former name too.
	SSchemaLockType gun = Weapon();
	gun.Name = FString("Game.Gun");
	SSchemaLockType renamed = Weapon();
	renamed.FormerNames = { FString("Game.Gun") };
	EXPECT_EQ(Check(Lock({}), Lock({ gun, renamed })), Paths({ "Game.Weapon" }));
	SSchemaLockType other = Type("Game.Rifle", ETypeRole::DataAsset, 1u, {}, { "Game.Gun" });
	EXPECT_EQ(Check(Lock({}), Lock({ other, renamed })), Paths({ "Game.Weapon" }));

	// A live field's former name that is another field's name, or another field's former name too.
	EXPECT_EQ(
		Check(
			Lock({}),
			Lock({
				Weapon(
					1u,
					{
						Field("Damage", { EKind::Int32 }, "int32"),
						Field("Hits", { EKind::Int32 }, "int32", { "Damage" })
					})
			})),
		Paths({ "Game.Weapon.Hits" }));
	EXPECT_EQ(
		Check(
			Lock({}),
			Lock({
				Weapon(
					1u,
					{
						Field("Hits", { EKind::Int32 }, "int32", { "Old" }),
						Field("Power", { EKind::Int32 }, "int32", { "Old" })
					})
			})),
		Paths({ "Game.Weapon.Power" }));

	// A former name the lock holds, reused by the module for a new field (the alias was dropped, the name came back).
	const SSchemaLock locked = Lock({ Weapon(1u, { Field("BaseDamage", { EKind::Int32 }, "int32", { "Damage" }) }) });
	EXPECT_EQ(
		Check(
			locked,
			Lock({
				Weapon(
					1u, { Field("BaseDamage", { EKind::Int32 }, "int32"), Field("Damage", { EKind::Float }, "float") })
			})),
		Paths({ "Game.Weapon.Damage" }));
	// Renaming the field back to its former name is no reuse: the live field lists the locked name.
	EXPECT_TRUE(
		Check(locked, Lock({ Weapon(1u, { Field("Damage", { EKind::Int32 }, "int32", { "BaseDamage" }) }) })).empty());

	// A former name the lock holds, now a former name of another field (no longer of the one it belonged to).
	const SSchemaLock lockedDamage =
		Lock({ Weapon(1u, { Field("Damage", { EKind::Int32 }, "int32", { "BaseDamage" }) }) });
	EXPECT_EQ(
		Check(
			lockedDamage,
			Lock({
				Weapon(
					1u,
					{
						Field("Damage", { EKind::Int32 }, "int32"),
						Field("Hits", { EKind::Int32 }, "int32", { "BaseDamage" })
					})
			})),
		Paths({ "Game.Weapon.BaseDamage" }));

	// The same for a type's former name: reused as another type's name, or as another type's former name.
	SSchemaLockType lockedRenamed = Weapon();
	lockedRenamed.FormerNames = { FString("Game.Gun") };
	EXPECT_EQ(Check(Lock({ lockedRenamed }), Lock({ Weapon(), gun })), Paths({ "Game.Gun" }));
	const SSchemaLockType pistol = Type("Game.Pistol", ETypeRole::DataAsset, 1u, {}, { "Game.Gun" });
	EXPECT_EQ(Check(Lock({ lockedRenamed }), Lock({ Weapon(), pistol })), Paths({ "Game.Gun" }));
}

TEST(SchemaLockTest, TheLockTextIsCanonicalAndReadsBackAsTheSameLock)
{
	SSchemaLockType weapon = Weapon(
		3u,
		{
			Field("Name", { EKind::String }, "string"),
			KeyedField(Field("FireModes", { EKind::Array, EKind::Struct }, "Array<Game.FireMode>"), "Name"),
			Field("Damage", { EKind::Float }, "float", { "BaseDamage", "Dmg" })
		});
	weapon.FormerNames = { FString("Game.Gun") };
	weapon.Base = FString("Game.Item");
	SSchemaLockType grade = Type("Game.Grade", ETypeRole::Plain, 1u, {});
	grade.Kind = EKind::Enum;
	grade.Entries = Paths({ "Rare", "Common", "Epic" });
	const SSchemaLock lock = Lock({ weapon, grade });

	FString text;
	ASSERT_TRUE(EmitSchemaLock(lock, text));
	EXPECT_EQ(
		text,
		"FormatVersion: 3\n"
		"Module: Game\n"
		"Types:\n"
		"  Game.Grade:\n"
		"    Kind: Enum\n"
		"    Role: Plain\n"
		"    Version: 1\n"
		"    Entries: [ Common, Epic, Rare ]\n"
		"  Game.Weapon:\n"
		"    Kind: Struct\n"
		"    Role: DataAsset\n"
		"    Version: 3\n"
		"    Base: Game.Item\n"
		"    FormerNames: [ Game.Gun ]\n"
		"    Fields:\n"
		"      Damage: { Kind: Float, Type: float, FormerNames: [ BaseDamage, Dmg ] }\n"
		"      FireModes: { Kind: Array, Elements: [ Struct ], Keyed: Name, Type: Array<Game.FireMode> }\n"
		"      Name: { Kind: String, Type: string }\n");

	SSchemaLock read;
	SDiagnostic error;
	ASSERT_TRUE(ParseSchemaLock(text.View(), read, &error)) << error.Message.CStr();
	SSchemaLock sorted = lock;
	std::swap(sorted.Types[0], sorted.Types[1]);
	sorted.Types[0].Entries = Paths({ "Common", "Epic", "Rare" });
	std::sort(
		sorted.Types[1].Fields.begin(), sorted.Types[1].Fields.end(),
		[] (const SSchemaLockField& A, const SSchemaLockField& B) { return A.Name.View() < B.Name.View(); });
	EXPECT_EQ(read, sorted);

	// Written again, the same bytes.
	FString again;
	ASSERT_TRUE(EmitSchemaLock(read, again));
	EXPECT_EQ(again, text);
}

TEST(SchemaLockTest, ALockThisBuildCannotReadIsRefusedWithTheReason)
{
	const auto refuse = [] (FStringView Text, FStringView Expected)
	{
		SSchemaLock lock;
		SDiagnostic error;
		EXPECT_FALSE(ParseSchemaLock(Text, lock, &error)) << FString(Text).CStr();
		EXPECT_EQ(error.Code, assets::Type002);
		EXPECT_EQ(error.Severity, ESeverity::Error);
		EXPECT_TRUE(error.Message.View().Contains(Expected)) << error.Message.CStr();
		EXPECT_TRUE(lock.Types.empty());
	};
	refuse("Types: {}\n", "no FormatVersion");
	refuse("FormatVersion: 4\nModule: Game\n", "newer");
	refuse("FormatVersion: 2\nTypes:\n  Game.A:\n    Base: [ x ]\n", "Base of type Game.A");
	refuse("FormatVersion: 1\nTypes:\n  Game.A:\n    Kind: Strukt\n", "Kind of type Game.A");
	refuse("FormatVersion: 1\nTypes:\n  Game.A:\n    Version: 0\n", "Version of type Game.A");
	refuse(
		"FormatVersion: 1\nTypes:\n  Game.A:\n    Fields:\n      X: { Type: int32 }\n", "field Game.A.X has no Kind");
	refuse(
		"FormatVersion: 1\nTypes:\n  Game.A:\n    Fields:\n      X: { Kind: Array, Elements: [ Lst ] }\n",
		"element kind");
	refuse("FormatVersion: 1\nTypes: [ a ]\n", "Types is not a map");
	refuse("FormatVersion: 1\nTypes:\n  Game.A:\n    Kind: Enum\n    Entries: 5\n", "Entries of type Game.A");
	refuse("FormatVersion: 1\nTypes: { a: 1, a: 2 }\n", "cannot be read");

	// An empty lock (a module whose types are all gone) reads as no types.
	SSchemaLock lock;
	EXPECT_TRUE(ParseSchemaLock("FormatVersion: 1\nModule: Game\nTypes: {}\n", lock));
	EXPECT_TRUE(lock.Types.empty());
	EXPECT_EQ(lock.Module, "Game");

	// FormatVersion 1, before a type's Base was written, still reads (its types have no Base).
	ASSERT_TRUE(
		ParseSchemaLock("FormatVersion: 1\nModule: Game\nTypes:\n  Game.A:\n    Kind: Struct\n    Version: 2\n", lock));
	ASSERT_EQ(lock.Types.size(), 1u);
	EXPECT_EQ(lock.FormatVersion, 1u);
	EXPECT_TRUE(lock.Types[0].Base.IsEmpty());
}

TEST(SchemaLockTest, TheLiveLockListsTheModulesNamedTypesWithTheirSerializedFields)
{
	FRT_TEST_MEMORY_POOL();
	SSchemaLock live;
	{
		test::CScopedTestTypes types(
			{
				test::TypeDescOf<locktest::SWeapon>(), test::TypeDescOf<locktest::SItemBase>(),
				test::TypeDescOf<locktest::SAmmoRow>()
			},
			"Core-Test.SchemaLock");
		ASSERT_TRUE(types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
		live = BuildSchemaLock(CTypeRegistry::Get(), "Core-Test.SchemaLock");

		// The weapon, its base, the nested struct and the enum (the closure), the row type; no container, reference,
		// scalar or Core type.
		std::vector<FString> names;
		for (const SSchemaLockType& type : live.Types)
		{
			names.push_back(type.Name);
		}
		EXPECT_EQ(
			names,
			Paths(
				{ "LockTest.AmmoRow", "LockTest.FireMode", "LockTest.Grade", "LockTest.ItemBase", "LockTest.Weapon" }));

		const SSchemaLockType* weapon = FindType(live, "LockTest.Weapon");
		ASSERT_NE(weapon, nullptr);
		EXPECT_EQ(weapon->Kind, EKind::Struct);
		EXPECT_EQ(weapon->Role, ETypeRole::DataAsset);
		EXPECT_EQ(weapon->Version, 3u);
		EXPECT_EQ(weapon->FormerNames, Paths({ "LockTest.Gun" }));
		EXPECT_EQ(weapon->Base, "LockTest.ItemBase");
		EXPECT_EQ(weapon->UpgradeVersions, (std::vector<uint32> { 1u, 2u }));
		// The base's fields too, sorted; the transient member has no entry.
		std::vector<FString> fields;
		for (const SSchemaLockField& field : weapon->Fields)
		{
			fields.push_back(field.Name);
		}
		EXPECT_EQ(
			fields,
			Paths({ "Damage", "DisplayName", "FireModes", "Grade", "Multipliers", "Override", "Price", "Upgrade" }));
		EXPECT_EQ(*FindField(*weapon, "Damage"), Field("Damage", { EKind::Float }, "float", { "BaseDamage", "Dmg" }));
		EXPECT_EQ(*FindField(*weapon, "Price"), Field("Price", { EKind::Int32 }, "int32"));
		EXPECT_EQ(*FindField(*weapon, "Grade"), Field("Grade", { EKind::Enum }, "LockTest.Grade"));
		// meta::Keyed is recorded in every build (the key field is SFieldDesc data, not editor data).
		EXPECT_EQ(
			*FindField(*weapon, "FireModes"),
			KeyedField(Field("FireModes", { EKind::Array, EKind::Struct }, "Array<LockTest.FireMode>"), "Name"));
		EXPECT_EQ(
			*FindField(*weapon, "Override"), Field("Override", { EKind::Optional, EKind::Int32 }, "Optional<int32>"));
		EXPECT_EQ(
			*FindField(*weapon, "Multipliers"),
			Field("Multipliers", { EKind::StringMap, EKind::Float }, "StringMap<float>"));
		EXPECT_EQ(
			*FindField(*weapon, "Upgrade"), Field("Upgrade", { EKind::SoftAssetRef }, "SoftAssetRef<LockTest.Weapon>"));
		EXPECT_EQ(FindType(live, "LockTest.Grade")->Kind, EKind::Enum);
		EXPECT_EQ(FindType(live, "LockTest.Grade")->Entries, Paths({ "Common", "Epic", "Rare" }));
		EXPECT_TRUE(weapon->Entries.empty());
		EXPECT_EQ(FindType(live, "LockTest.AmmoRow")->Role, ETypeRole::TableRow);

		// It reads back from its text as itself (the upgrader versions are never written).
		FString text;
		ASSERT_TRUE(EmitSchemaLock(live, text));
		SSchemaLock read;
		ASSERT_TRUE(ParseSchemaLock(text.View(), read));
		EXPECT_EQ(read, WithoutUpgrades(live));
		EXPECT_TRUE(Check(read, live).empty());
	}

	// Released, the module registers nothing: no lock file, and the committed lock's document types are reported.
	const SSchemaLock released = BuildSchemaLock(CTypeRegistry::Get(), "Core-Test.SchemaLock");
	EXPECT_TRUE(released.Types.empty());
	EXPECT_EQ(Check(live, released), Paths({ "LockTest.AmmoRow", "LockTest.Weapon" }));
}

TEST(SchemaLockTest, CoresLockHoldsItsNamedTypesAndHoldsAgainstItself)
{
	const SSchemaLock core = BuildSchemaLock(CTypeRegistry::Get(), "Core");
	EXPECT_EQ(core.Module, "Core");
	const SSchemaLockType* table = FindType(core, core_types::DataTableName);
	ASSERT_NE(table, nullptr);
	EXPECT_TRUE(table->Fields.empty());
	const SSchemaLockType* texture = FindType(core, "frt.Texture");
	ASSERT_NE(texture, nullptr);
	EXPECT_EQ(*FindField(*texture, "Width"), Field("Width", { EKind::Optional, EKind::Int64 }, "Optional<int64>"));
	ASSERT_NE(FindType(core, "frt.Color"), nullptr);
	EXPECT_EQ(FindType(core, "frt.Color")->Kind, EKind::Custom);
	EXPECT_EQ(FindType(core, "int32"), nullptr) << "a scalar has no entry";
	for (const SSchemaLockType& type : core.Types)
	{
		EXPECT_FALSE(type.Name.View().Contains('<')) << type.Name.CStr();
	}

	FString text;
	ASSERT_TRUE(EmitSchemaLock(core, text));
	SSchemaLock read;
	ASSERT_TRUE(ParseSchemaLock(text.View(), read));
	EXPECT_EQ(read, WithoutUpgrades(core));
	EXPECT_TRUE(Check(read, core).empty());
}

TEST(SchemaLockTest, ARealTypesNextBuildIsCheckedAgainstTheLockOfItsLastOne)
{
	FRT_TEST_MEMORY_POOL();
	const SSchemaLock locked = BuildItemLock(*test::TypeDescOf<locktest::SItemV1>());
	ASSERT_EQ(locked.Types.size(), 1u);
	EXPECT_EQ(locked.Types[0].Name, "LockTest.Item");

	EXPECT_TRUE(Check(locked, BuildItemLock(*test::TypeDescOf<locktest::SItemV1>())).empty());
	// Weight dropped without a former name or upgrader.
	EXPECT_EQ(
		Check(locked, BuildItemLock(*test::TypeDescOf<locktest::SItemDropped>())), Paths({ "LockTest.Item.Weight" }));
	// Count renamed to Amount, which keeps "Count" as a former name.
	EXPECT_TRUE(Check(locked, BuildItemLock(*test::TypeDescOf<locktest::SItemRenamed>())).empty());
	// Count became a struct, with a version bump.
	EXPECT_TRUE(Check(locked, BuildItemLock(*test::TypeDescOf<locktest::SItemRekinded>())).empty());
	// Going back does not hold: files the renamed build wrote say Amount, which version 1 does not read, and version 1's
	// Count takes the former name the renamed build's lock holds for Amount.
	const SSchemaLock renamed = BuildItemLock(*test::TypeDescOf<locktest::SItemRenamed>());
	EXPECT_EQ(Check(renamed, locked), Paths({ "LockTest.Item.Amount", "LockTest.Item.Count" }));
}

TEST(SchemaLockTest, TheLockFileOfAModuleIsUnderSchemas)
{
	EXPECT_EQ(GetSchemaLockPath("Core"), "Schemas/Core.types.lock.yml");
	EXPECT_EQ(GetSchemaLockPath("DemoGame"), "Schemas/DemoGame.types.lock.yml");
}
