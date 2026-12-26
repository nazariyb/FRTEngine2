// Every reflection macro attribute lands in the descriptor it describes (design §6.3.2, M5 brief A5): FRT_DECLARE_TYPE,
// FRT_REFLECT_STRUCT with each type attribute, FRT_FIELD with each field attribute, FRT_TRANSIENT, the builtin, enum,
// container, reference and custom descriptors TTypeDescOf picks, and FRT_REGISTER_TYPES through a registrar. The tables
// are checked at compile time where they are constants and at run time through the functions they hold.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <bit>
#include <cmath>
#include <limits>
#include <optional>
#include <vector>

#include "Reflect/DataTreeYaml.h"
#include "Reflect/ReflectMacros.h"

using namespace frt;
using namespace frt::reflect;


namespace macrotest
{
enum class EDamage : uint8
{
	Kinetic,
	Fire,
	Shock
};

enum class EHitFlags : uint16
{
	None = 0,
	Head = 1u << 0u,
	Back = 1u << 1u
};
FRT_DECLARE_FLAG_ENUM(EHitFlags)


struct STexture
{};


struct SAmmoRow
{
	int32 Damage = 10;
	FString Caliber;
};


struct SFxData
{
	float Duration = 1.f;
};


struct SFireMode
{
	FString Name;
	float RoundsPerMinute = 600.f;
	int32 BurstCount = 0;
};


struct SBaseItem
{
	FString DisplayName;
	int32 Price = 100;
};


struct SWeapon : SBaseItem
{
	float Damage = 10.f;
	float RoundsPerMinute = 600.f;
	int32 MagazineSize = 30;
	EDamage DamageType = EDamage::Kinetic;
	EHitFlags HitFlags = EHitFlags::None;
	assets::TSoftAssetRef<STexture> Icon;
	assets::TAssetRef<SFxData> MuzzleFx;
	assets::TSoftRowRef<SAmmoRow> Ammo;
	assets::TRowRef<SAmmoRow> HardAmmo;
	TArray<SFireMode> FireModes;
	TArray<int32> Magazines;
	std::optional<float> Override;
	TStringMap<float> Multipliers;
	SColor Tint;
	FString DesignerNotes;
	void* Cache = nullptr;
};


float ComputeDps (const SWeapon& Weapon)
{
	return Weapon.Damage * Weapon.RoundsPerMinute / 60.f;
}

std::optional<int32> ComputeBurst (const SWeapon& Weapon)
{
	if (Weapon.FireModes.IsEmpty())
	{
		return std::nullopt;
	}
	return Weapon.FireModes[0].BurstCount;
}

bool UpgradeWeaponV1 (SUpgradeContext& /*Ctx*/, SDataNodeRef /*Weapon*/)
{
	return true;
}

bool UpgradeWeaponV2 (SUpgradeContext& /*Ctx*/, SDataNodeRef /*Weapon*/)
{
	return true;
}

bool ValidateDamage (const float& Damage, SValidateContext& Ctx)
{
	if (Damage < 0.f)
	{
		Ctx.Message = "negative";
		return false;
	}
	return true;
}

bool ValidateWeapon (const SWeapon& Weapon, SValidateContext& Ctx)
{
	if (Weapon.MagazineSize <= 0)
	{
		Ctx.Message = "empty magazine";
		return false;
	}
	return true;
}
}


FRT_DECLARE_ENUM_REFLECTION(
	macrotest::EDamage,
	FRT_ENUM_ENTRY(macrotest::EDamage, Kinetic),
	FRT_ENUM_ENTRY(macrotest::EDamage, Fire),
	FRT_ENUM_ENTRY(macrotest::EDamage, Shock));
FRT_DECLARE_TYPE(macrotest::EDamage, "MacroTest.Damage");

FRT_DECLARE_ENUM_REFLECTION(
	macrotest::EHitFlags,
	FRT_ENUM_ENTRY(macrotest::EHitFlags, Head),
	FRT_ENUM_ENTRY(macrotest::EHitFlags, Back));
FRT_DECLARE_TYPE(macrotest::EHitFlags, "MacroTest.HitFlags");

FRT_DECLARE_TYPE(macrotest::STexture, "MacroTest.Texture");
FRT_DECLARE_TYPE(macrotest::SAmmoRow, "MacroTest.AmmoRow");
FRT_DECLARE_TYPE(macrotest::SFxData, "MacroTest.FxData");
FRT_DECLARE_TYPE(macrotest::SFireMode, "MacroTest.FireMode");
FRT_DECLARE_TYPE(macrotest::SBaseItem, "MacroTest.BaseItem");
FRT_DECLARE_TYPE(macrotest::SWeapon, "MacroTest.Weapon");

FRT_REFLECT_STRUCT(macrotest::SFireMode, meta::Flow)
	FRT_FIELD(Name)
	FRT_FIELD(RoundsPerMinute, meta::Range(1.0, 2000.0))
	FRT_FIELD(BurstCount, meta::Range(0, 10))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(macrotest::SAmmoRow, meta::TableRow)
	FRT_FIELD(Damage)
	FRT_FIELD(Caliber, meta::TagAsName)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(macrotest::SBaseItem, meta::Tooltip("Something to own"), meta::Category("Items"))
	FRT_FIELD(DisplayName, meta::DisplayName("Display name"))
	FRT_FIELD(Price, meta::Unit("coins"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	macrotest::SWeapon,
	meta::Primary("Weapon"),
	meta::Version(3),
	meta::Base<macrotest::SBaseItem>(),
	meta::Upgrade(1, &macrotest::UpgradeWeaponV1),
	meta::Upgrade(2, &macrotest::UpgradeWeaponV2),
	meta::FormerTypeNames("MacroTest.WeaponDef", "MacroTest.Gun"),
	meta::ComputedTag<&macrotest::ComputeDps>("DPS", meta::CookTag, meta::Unit("1/s")),
	meta::ComputedTag<&macrotest::ComputeBurst>("Burst"),
	meta::Validate<&macrotest::ValidateWeapon>())
	FRT_FIELD(Damage, meta::CookTag, meta::Range(0.0, 1000.0), meta::Validate<&macrotest::ValidateDamage>())
	FRT_FIELD(RoundsPerMinute, meta::Ui(EUiHint::Slider, 1.0, 2000.0, 1.0))
	FRT_FIELD(MagazineSize, meta::FormerNames("ClipSize", "Clip"), meta::Required, meta::Unique)
	FRT_FIELD(DamageType, meta::Searchable)
	FRT_FIELD(HitFlags)
	FRT_FIELD(Icon, meta::Bundle("UI"), meta::AllowedTypes("MacroTest.Texture"), meta::Ui(EUiHint::AssetThumbnail))
	FRT_FIELD(MuzzleFx, meta::NoCook)
	FRT_FIELD(Ammo, meta::Bundle("Game"))
	FRT_FIELD(HardAmmo, meta::Deprecated)
	FRT_FIELD(FireModes, meta::Keyed("Name"), meta::Instanceable)
	FRT_FIELD(Magazines, meta::DisplayOrder, meta::RuntimeIndex)
	FRT_FIELD(Override, meta::AnalyzeRelevant)
	FRT_FIELD(Multipliers, meta::Name("DamageMultipliers"))
	FRT_FIELD(Tint, meta::Flow)
	FRT_FIELD(DesignerNotes, meta::EditorOnly, meta::NotSearchable, meta::Ui(EUiHint::Multiline))
	FRT_TRANSIENT(Cache)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(macrotest::STexture)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(macrotest::SFxData)
	FRT_FIELD(Duration)
FRT_REFLECT_END()


namespace
{
const STypeDesc& WeaponDesc = TTypeTraits<macrotest::SWeapon>::Desc;

const SFieldDesc& FindField (const STypeDesc& Type, FStringView Name)
{
	for (const SFieldDesc& field : Type.Fields)
	{
		if (FStringView(field.Name) == Name)
		{
			return field;
		}
	}
	static const SFieldDesc none {};
	ADD_FAILURE() << "no field " << FString(Name).CStr();
	return none;
}
}


// The builtins and the descriptors TTypeDescOf picks are compile-time constants.
static_assert(TTypeDescOf<int32>::Value == &Int32TypeDesc);
static_assert(TTypeDescOf<long>::Value == &Int32TypeDesc);
static_assert(TTypeDescOf<uint64>::Value == &UInt64TypeDesc);
static_assert(TTypeDescOf<bool>::Value == &BoolTypeDesc);
static_assert(TTypeDescOf<FString>::Value->Kind == EKind::String);
static_assert(TTypeDescOf<macrotest::EDamage>::Value->Kind == EKind::Enum);
static_assert(TTypeDescOf<macrotest::EHitFlags>::Value->Kind == EKind::Flags);
static_assert(TTypeDescOf<macrotest::EDamage>::Value->Enum->Entries.size() == 3u);
static_assert(TTypeDescOf<TArray<int32>>::Value->Element == &Int32TypeDesc);
static_assert(TTypeDescOf<TArray<macrotest::SFireMode>>::Value->Element == &TTypeTraits<macrotest::SFireMode>::Desc);
static_assert(TTypeDescOf<std::optional<float>>::Value->Kind == EKind::Optional);
static_assert(TTypeDescOf<TStringMap<float>>::Value->Kind == EKind::StringMap);
static_assert(TTypeDescOf<assets::TSoftRowRef<macrotest::SAmmoRow>>::Value->Kind == EKind::SoftRowRef);
static_assert(TTypeDescOf<SColor>::Value->Kind == EKind::Custom);
static_assert(TTypeDescOf<assets::TSoftAssetRef<graphics::STexture>>::Value->TargetTypeName.Len() == 11u);


TEST(ReflectMacrosTest, TheTypeAttributesLandInTheDescriptor)
{
	EXPECT_EQ(FStringView(WeaponDesc.Name), "MacroTest.Weapon");
	EXPECT_EQ(WeaponDesc.Kind, EKind::Struct);
	EXPECT_EQ(WeaponDesc.Role, ETypeRole::DataAsset);   // implied by Primary
	EXPECT_EQ(FStringView(WeaponDesc.PrimaryAlias), "Weapon");
	EXPECT_EQ(WeaponDesc.Version, 3u);
	EXPECT_EQ(FStringView(WeaponDesc.BaseName), "MacroTest.BaseItem");
	EXPECT_EQ(WeaponDesc.Size, sizeof(macrotest::SWeapon));
	EXPECT_EQ(WeaponDesc.Alignment, alignof(macrotest::SWeapon));
	EXPECT_EQ(WeaponDesc.LayoutVersion, ReflectLayoutVersion);
	ASSERT_EQ(WeaponDesc.Upgrades.size(), 2u);
	EXPECT_EQ(WeaponDesc.Upgrades[0].FromVersion, 1u);
	EXPECT_EQ(WeaponDesc.Upgrades[1].Upgrade, &macrotest::UpgradeWeaponV2);
	ASSERT_EQ(WeaponDesc.FormerTypeNames.size(), 2u);
	EXPECT_EQ(FStringView(WeaponDesc.FormerTypeNames[1]), "MacroTest.Gun");
	EXPECT_NE(WeaponDesc.Construct, nullptr);
	EXPECT_NE(WeaponDesc.Destruct, nullptr);
	EXPECT_NE(WeaponDesc.Copy, nullptr);
	EXPECT_NE(WeaponDesc.ValidateObject, nullptr);

	ASSERT_EQ(WeaponDesc.ComputedTags.size(), 2u);
	EXPECT_EQ(FStringView(WeaponDesc.ComputedTags[0].Key), "DPS");
	EXPECT_EQ(WeaponDesc.ComputedTags[0].Result, &FloatTypeDesc);
	EXPECT_EQ(WeaponDesc.ComputedTags[0].Flags, EFieldFlags::CookTag);
	EXPECT_EQ(FStringView(WeaponDesc.ComputedTags[0].Unit), "1/s");
	EXPECT_EQ(WeaponDesc.ComputedTags[1].Result, &Int32TypeDesc);

	const STypeDesc& fireMode = TTypeTraits<macrotest::SFireMode>::Desc;
	EXPECT_EQ(fireMode.Flags, EFieldFlags::Flow);
	EXPECT_EQ(fireMode.Role, ETypeRole::Plain);
	EXPECT_EQ(TTypeTraits<macrotest::SAmmoRow>::Desc.Role, ETypeRole::TableRow);
	EXPECT_EQ(TTypeTraits<macrotest::STexture>::Desc.Fields.size(), 0u);

	const STypeDesc& base = TTypeTraits<macrotest::SBaseItem>::Desc;
#if FRT_WITH_EDITOR_DATA
	ASSERT_NE(base.Meta, nullptr);
	EXPECT_EQ(FStringView(base.Meta->Tooltip), "Something to own");
	EXPECT_EQ(FStringView(base.Meta->Category), "Items");
#else
	EXPECT_EQ(base.Meta, nullptr);
#endif
	EXPECT_EQ(WeaponDesc.Meta, nullptr);
}

TEST(ReflectMacrosTest, TheFieldAttributesLandInTheFields)
{
	const char* expected[] = {
		"Damage", "RoundsPerMinute", "MagazineSize", "DamageType", "HitFlags", "Icon", "MuzzleFx", "Ammo", "HardAmmo",
		"FireModes", "Magazines", "Override", "DamageMultipliers", "Tint", "DesignerNotes", "Cache"
	};
	ASSERT_EQ(WeaponDesc.Fields.size(), std::size(expected));
	for (size_t i = 0u; i < std::size(expected); ++i)
	{
		EXPECT_EQ(FStringView(WeaponDesc.Fields[i].Name), expected[i]);
	}

	const SFieldDesc& damage = FindField(WeaponDesc, "Damage");
	EXPECT_EQ(damage.Type, &FloatTypeDesc);
	EXPECT_EQ(damage.Offset, offsetof(macrotest::SWeapon, Damage));
	EXPECT_EQ(damage.Flags, EFieldFlags::CookTag);

	const SFieldDesc& magazine = FindField(WeaponDesc, "MagazineSize");
	EXPECT_EQ(magazine.Flags, EFieldFlags::Required | EFieldFlags::Unique);
	ASSERT_EQ(magazine.FormerNames.size(), 2u);
	EXPECT_EQ(FStringView(magazine.FormerNames[0]), "ClipSize");
	EXPECT_EQ(FStringView(magazine.FormerNames[1]), "Clip");

	EXPECT_EQ(FindField(WeaponDesc, "DamageType").Flags, EFieldFlags::Searchable);
	EXPECT_EQ(FindField(WeaponDesc, "MuzzleFx").Flags, EFieldFlags::NoCook);
	EXPECT_EQ(FindField(WeaponDesc, "HardAmmo").Flags, EFieldFlags::Deprecated);
	EXPECT_EQ(FindField(WeaponDesc, "FireModes").Flags, EFieldFlags::Instanceable);
	EXPECT_EQ(FindField(WeaponDesc, "Magazines").Flags, EFieldFlags::DisplayOrder | EFieldFlags::RuntimeIndex);
	EXPECT_EQ(FindField(WeaponDesc, "Override").Flags, EFieldFlags::AnalyzeRelevant);
	EXPECT_EQ(FindField(WeaponDesc, "Tint").Flags, EFieldFlags::Flow);
	EXPECT_EQ(FindField(WeaponDesc, "DesignerNotes").Flags, EFieldFlags::EditorOnly | EFieldFlags::NotSearchable);
	EXPECT_EQ(FindField(TTypeTraits<macrotest::SAmmoRow>::Desc, "Caliber").Flags, EFieldFlags::TagAsName);

	EXPECT_EQ(FStringView(FindField(WeaponDesc, "Icon").Bundle), "UI");
	EXPECT_EQ(FStringView(FindField(WeaponDesc, "Ammo").Bundle), "Game");
	EXPECT_EQ(FindField(WeaponDesc, "DamageMultipliers").Offset, offsetof(macrotest::SWeapon, Multipliers));

	// Kinds and targets.
	EXPECT_EQ(FindField(WeaponDesc, "Icon").Type->Kind, EKind::SoftAssetRef);
	EXPECT_EQ(FStringView(FindField(WeaponDesc, "Icon").Type->TargetTypeName), "MacroTest.Texture");
	EXPECT_EQ(FindField(WeaponDesc, "MuzzleFx").Type->Kind, EKind::AssetRef);
	EXPECT_EQ(FindField(WeaponDesc, "Ammo").Type->Kind, EKind::SoftRowRef);
	EXPECT_EQ(FindField(WeaponDesc, "HardAmmo").Type->Kind, EKind::RowRef);
	EXPECT_EQ(FStringView(FindField(WeaponDesc, "HardAmmo").Type->TargetTypeName), "MacroTest.AmmoRow");
	EXPECT_EQ(FindField(WeaponDesc, "FireModes").Type->Element, &TTypeTraits<macrotest::SFireMode>::Desc);
	// meta::Keyed is format data, in SFieldDesc in every configuration; it alone puts no metadata on the field.
	EXPECT_EQ(FStringView(FindField(WeaponDesc, "FireModes").KeyField), "Name");
	EXPECT_EQ(FStringView(FindField(WeaponDesc, "Magazines").KeyField), "");
	EXPECT_EQ(FindField(WeaponDesc, "FireModes").Meta, nullptr);
	EXPECT_EQ(FindField(WeaponDesc, "Tint").Type, &reflect::detail::CustomTypeDesc<SColor>);

	// The transient member: counted, never serialized.
	const SFieldDesc& cache = FindField(WeaponDesc, "Cache");
	EXPECT_EQ(cache.Flags, EFieldFlags::Transient);
	ASSERT_NE(cache.Type, nullptr);
	EXPECT_EQ(cache.Type->Size, sizeof(void*));
	EXPECT_EQ(FStringView(cache.Type->Name), "$opaque.trivial");

#if FRT_WITH_EDITOR_DATA
	ASSERT_NE(damage.Meta, nullptr);
	EXPECT_EQ(damage.Meta->Min, 0.0);
	EXPECT_EQ(damage.Meta->Max, 1000.0);
	EXPECT_NE(damage.Meta->Validate, nullptr);
	const SFieldDesc& rpm = FindField(WeaponDesc, "RoundsPerMinute");
	ASSERT_NE(rpm.Meta, nullptr);
	EXPECT_EQ(rpm.Meta->Ui, EUiHint::Slider);
	EXPECT_EQ(rpm.Meta->UiMax, 2000.0);
	EXPECT_EQ(rpm.Meta->Step, 1.0);
	EXPECT_TRUE(rpm.Meta->Min != rpm.Meta->Min);   // NoLimit
	const SFieldDesc& icon = FindField(WeaponDesc, "Icon");
	ASSERT_NE(icon.Meta, nullptr);
	ASSERT_EQ(icon.Meta->AllowedTypes.size(), 1u);
	EXPECT_EQ(FStringView(icon.Meta->AllowedTypes[0]), "MacroTest.Texture");
	EXPECT_EQ(icon.Meta->Ui, EUiHint::AssetThumbnail);
	EXPECT_EQ(FindField(WeaponDesc, "DesignerNotes").Meta->Ui, EUiHint::Multiline);
	const STypeDesc& base = TTypeTraits<macrotest::SBaseItem>::Desc;
	EXPECT_EQ(FStringView(FindField(base, "DisplayName").Meta->DisplayName), "Display name");
	EXPECT_EQ(FStringView(FindField(base, "Price").Meta->Unit), "coins");
	EXPECT_EQ(FindField(WeaponDesc, "MagazineSize").Meta, nullptr);
#else
	for (const SFieldDesc& field : WeaponDesc.Fields)
	{
		EXPECT_EQ(field.Meta, nullptr);
	}
#endif
}

TEST(ReflectMacrosTest, TheFunctionsInTheDescriptorRunOnAnInstance)
{
	FRT_TEST_MEMORY_POOL();

	alignas(macrotest::SWeapon) unsigned char storage[sizeof(macrotest::SWeapon)];
	WeaponDesc.Construct(storage);
	auto& weapon = *reinterpret_cast<macrotest::SWeapon*>(storage);
	EXPECT_EQ(weapon.MagazineSize, 30);
	weapon.Damage = 20.f;

	SComputedValue dps;
	ASSERT_TRUE(WeaponDesc.ComputedTags[0].Compute(storage, dps));
	EXPECT_EQ(std::bit_cast<double>(dps.Bits), 200.0);

	// An optional result: no value without a fire mode.
	SComputedValue burst;
	EXPECT_FALSE(WeaponDesc.ComputedTags[1].Compute(storage, burst));
	weapon.FireModes.Add().BurstCount = -3;
	ASSERT_TRUE(WeaponDesc.ComputedTags[1].Compute(storage, burst));
	EXPECT_EQ(static_cast<int64>(burst.Bits), -3);

	SValidateContext context;
	EXPECT_TRUE(WeaponDesc.ValidateObject(storage, context));
	weapon.MagazineSize = 0;
	EXPECT_FALSE(WeaponDesc.ValidateObject(storage, context));
	EXPECT_EQ(context.Message, "empty magazine");

#if FRT_WITH_EDITOR_DATA
	const float negative = -1.f;
	SValidateContext fieldContext;
	EXPECT_FALSE(FindField(WeaponDesc, "Damage").Meta->Validate(&negative, fieldContext));
	EXPECT_EQ(fieldContext.Message, "negative");
#endif

	alignas(macrotest::SWeapon) unsigned char copyStorage[sizeof(macrotest::SWeapon)];
	WeaponDesc.Construct(copyStorage);
	WeaponDesc.Copy(copyStorage, storage);
	EXPECT_EQ(reinterpret_cast<macrotest::SWeapon*>(copyStorage)->Damage, 20.f);
	EXPECT_EQ(reinterpret_cast<macrotest::SWeapon*>(copyStorage)->FireModes.Count(), 1u);
	WeaponDesc.Destruct(copyStorage);
	WeaponDesc.Destruct(storage);
}

TEST(ReflectMacrosTest, FrtRegisterTypesCallsTheRegistrarOncePerListedType)
{
	struct SRecorder
	{
		std::vector<const STypeDesc*> Seen;
	};
	SRecorder recorder;
	const STypeRegistrar registrar {
		&recorder,
		[] (void* Context, const STypeDesc* Type)
		{
			static_cast<SRecorder*>(Context)->Seen.push_back(Type);
			return FStringView(Type->Name) != "MacroTest.FireMode";
		}
	};

	EXPECT_FALSE(FRT_REGISTER_TYPES(registrar, macrotest::SWeapon, macrotest::SFireMode, macrotest::EDamage));
	ASSERT_EQ(recorder.Seen.size(), 3u);
	EXPECT_EQ(recorder.Seen[0], &WeaponDesc);
	EXPECT_EQ(recorder.Seen[1], &TTypeTraits<macrotest::SFireMode>::Desc);
	EXPECT_EQ(recorder.Seen[2], TTypeDescOf<macrotest::EDamage>::Value);
	EXPECT_TRUE(FRT_REGISTER_TYPES(registrar, macrotest::SWeapon));
	EXPECT_FALSE(FRT_REGISTER_TYPES(STypeRegistrar {}, macrotest::SWeapon));
}

TEST(ReflectMacrosTest, TheCustomValueTypesReadAndWriteTheirTextAndCookedForms)
{
	const STypeDesc& color = *TTypeDescOf<SColor>::Value;
	EXPECT_EQ(FStringView(color.Name), "frt.Color");
	CDataTree tree;
	ASSERT_TRUE(ParseYaml("[0.5, 0.25, 1, 0.75]", tree));
	SColor value;
	ASSERT_TRUE(color.Custom->ReadTree(tree.GetRoot(), &value, nullptr));
	EXPECT_EQ(value.G, 0.25f);
	EXPECT_EQ(value.A, 0.75f);

	CDataTreeBuilder builder;
	ASSERT_TRUE(color.Custom->WriteTree(&value, builder));
	CDataTree written;
	ASSERT_TRUE(builder.Finish(written));
	ASSERT_EQ(written.GetRoot().GetCount(), 4u);
	EXPECT_EQ(written.GetRoot().GetValue(1).GetText(), "0.25");
	EXPECT_EQ(written.GetRoot().GetCollectionStyle(), ECollectionStyle::Flow);

	std::vector<uint8> cookedBytes;
	color.Custom->WriteCooked(&value, cookedBytes);
	ASSERT_EQ(cookedBytes.size(), 16u);
	SColor back(0.f);
	EXPECT_EQ(color.Custom->ReadCooked(cookedBytes, &back), 16u);
	EXPECT_TRUE(color.Custom->Equals(&value, &back));

	FString message;
	CDataTree bad;
	ASSERT_TRUE(ParseYaml("[1, 2]", bad));
	EXPECT_FALSE(color.Custom->ReadTree(bad.GetRoot(), &value, &message));
	EXPECT_FALSE(message.IsEmpty());

	// The transform's flow map keeps the default for an absent key.
	const STypeDesc& transform = *TTypeDescOf<math::STransform>::Value;
	CDataTree transformTree;
	ASSERT_TRUE(ParseYaml("{ Translation: [1, 2, 3] }", transformTree));
	math::STransform t;
	ASSERT_TRUE(transform.Custom->ReadTree(transformTree.GetRoot(), &t, nullptr));
	EXPECT_EQ(t.GetTranslation().y, 2.f);
	EXPECT_EQ(t.GetScale().x, 1.f);
	std::vector<uint8> transformBytes;
	transform.Custom->WriteCooked(&t, transformBytes);
	EXPECT_EQ(transformBytes.size(), 36u);

	// A GUID's tag is its text; one that reads as a number is quoted.
	const STypeDesc& guid = *TTypeDescOf<assets::SGuid>::Value;
	ASSERT_EQ(guid.Custom->TagResult, &StringTypeDesc);
	assets::SGuid numeric {};
	numeric.Bytes[15] = 0x12;
	SComputedValue tag;
	ASSERT_TRUE(guid.Custom->GetTag(&numeric, tag));
	EXPECT_EQ(tag.Text, numeric.ToString());
	CDataTreeBuilder guidBuilder;
	ASSERT_TRUE(guid.Custom->WriteTree(&numeric, guidBuilder));
	CDataTree guidTree;
	ASSERT_TRUE(guidBuilder.Finish(guidTree));
	EXPECT_EQ(guidTree.GetRoot().GetScalarStyle(), EScalarStyle::DoubleQuoted);
	assets::SGuid read {};
	ASSERT_TRUE(guid.Custom->ReadTree(guidTree.GetRoot(), &read, nullptr));
	EXPECT_TRUE(guid.Custom->Equals(&read, &numeric));
}

TEST(ReflectMacrosTest, AFloatSequenceReadsEachNumberAsAFloatFieldDoes)
{
	// The shortest text of 0x15ae43fd rounds to its upper neighbour through a double.
	EXPECT_EQ(std::bit_cast<uint32>(static_cast<float>(7.038531e-26)), 0x15ae43feu) << "the premise";
	const STypeDesc& color = *TTypeDescOf<SColor>::Value;
	CDataTree tree;
	ASSERT_TRUE(ParseYaml("[7.038531e-26, -7.038531e-26, +0.1, .inf]", tree));
	SColor value(0.f);
	ASSERT_TRUE(color.Custom->ReadTree(tree.GetRoot(), &value, nullptr));
	EXPECT_EQ(std::bit_cast<uint32>(value.R), 0x15ae43fdu);
	EXPECT_EQ(std::bit_cast<uint32>(value.G), 0x95ae43fdu);
	EXPECT_EQ(value.B, 0.1f);
	EXPECT_EQ(value.A, std::numeric_limits<float>::infinity());

	const STypeDesc& transform = *TTypeDescOf<math::STransform>::Value;
	CDataTree transformTree;
	ASSERT_TRUE(ParseYaml("{ Translation: [7.038531e-26, 16, 3], Scale: [1e60, 1e-60, .nan] }", transformTree));
	math::STransform t;
	ASSERT_TRUE(transform.Custom->ReadTree(transformTree.GetRoot(), &t, nullptr));
	EXPECT_EQ(std::bit_cast<uint32>(t.GetTranslation().x), 0x15ae43fdu);
	EXPECT_EQ(t.GetTranslation().y, 16.f);
	EXPECT_EQ(t.GetScale().x, std::numeric_limits<float>::infinity()) << "past a float's range";
	EXPECT_EQ(t.GetScale().y, 0.f);
	EXPECT_TRUE(std::isnan(t.GetScale().z));

	CDataTree text;
	ASSERT_TRUE(ParseYaml("[1, 2, three]", text));
	EXPECT_FALSE(color.Custom->ReadTree(text.GetRoot(), &value, nullptr));
}

TEST(ReflectMacrosTest, TheCookedEncodersCanonicalizeZerosAndNaNs)
{
	std::vector<uint8> positive;
	std::vector<uint8> negative;
	cooked::WriteFloat(positive, 0.f);
	cooked::WriteFloat(negative, -0.f);
	EXPECT_EQ(positive, negative);

	std::vector<uint8> nanA;
	std::vector<uint8> nanB;
	cooked::WriteDouble(nanA, std::bit_cast<double>(0x7FF8000000000001ull));
	cooked::WriteDouble(nanB, -std::bit_cast<double>(0x7FF8000000000000ull));
	EXPECT_EQ(nanA, nanB);

	std::vector<uint8> integer;
	cooked::WriteInteger(integer, 0x0102u, 2u);
	EXPECT_EQ(integer, (std::vector<uint8> { 0x02u, 0x01u }));
	std::vector<uint8> text;
	cooked::WriteString(text, "ab");
	EXPECT_EQ(text, (std::vector<uint8> { 2u, 0u, 0u, 0u, 'a', 'b' }));
}

TEST(ReflectMacrosTest, TooManyUpgradesOrComputedTagsAndABundleOnAHardReferenceDoNotCompile)
{
	// MakeTypeAttrs static_asserts these counts against the descriptor's room (32 each): an attribute beyond it is a
	// compile error, never a silently dropped upgrader or column. The counts themselves, pinned here.
	using meta::detail::SUpgradeAttr;
	using TTag = meta::detail::TComputedTagAttr<macrotest::SWeapon>;
	static_assert(frt::reflect::detail::UpgradeAttrCount<> == 0u);
	static_assert(frt::reflect::detail::UpgradeAttrCount<SUpgradeAttr, meta::detail::SVersionAttr, SUpgradeAttr> == 2u);
	static_assert(frt::reflect::detail::ComputedTagAttrCount<TTag, SUpgradeAttr, TTag, TTag> == 3u);
	static_assert(
		frt::reflect::detail::UpgradeAttrCount<
			SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr,
			SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr,
			SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr,
			SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr,
			SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr, SUpgradeAttr> > frt::reflect::detail::MaxUpgrades);

	// meta::Bundle (§10.3): a soft reference, a container of them, a struct field whose soft references inherit it; never
	// a hard reference or a plain value.
	static_assert(frt::reflect::detail::IsBundleField<assets::TSoftAssetRef<macrotest::SFxData>>);
	static_assert(frt::reflect::detail::IsBundleField<assets::TSoftRowRef<macrotest::SAmmoRow>>);
	static_assert(frt::reflect::detail::IsBundleField<TArray<assets::TSoftAssetRef<macrotest::SFxData>>>);
	static_assert(frt::reflect::detail::IsBundleField<TStringMap<assets::TSoftAssetRef<macrotest::SFxData>>>);
	static_assert(frt::reflect::detail::IsBundleField<std::optional<assets::TSoftRowRef<macrotest::SAmmoRow>>>);
	static_assert(frt::reflect::detail::IsBundleField<macrotest::SFireMode>);
	static_assert(!frt::reflect::detail::IsBundleField<assets::TAssetRef<macrotest::SFxData>>);
	static_assert(!frt::reflect::detail::IsBundleField<TArray<assets::TRowRef<macrotest::SAmmoRow>>>);
	static_assert(!frt::reflect::detail::IsBundleField<int32>);
	static_assert(!frt::reflect::detail::IsBundleField<FString>);
	SUCCEED();
}
