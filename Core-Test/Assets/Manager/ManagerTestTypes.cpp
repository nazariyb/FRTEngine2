// The descriptors of the asset manager's test types (ManagerTestTypes.h).
#include "Assets/Manager/ManagerTestTypes.h"


namespace frt::test::manager
{
namespace
{
double ComputeDps (const SWeapon& Weapon)
{
	return static_cast<double>(Weapon.Damage) * (Weapon.FireMode == EFireMode::Auto ? 10.0 : 2.0);
}

int32 ComputeRating (const SWeapon& Weapon)
{
	return Weapon.Damage / 10;
}
}


CManagerTestTypes::CManagerTestTypes ()
	: Types(
		{
			TypeDescOf<SPart>(), TypeDescOf<SAmmoRow>(), TypeDescOf<SLootRow>(), TypeDescOf<SWeapon>(),
			TypeDescOf<SCharacter>()
		},
		"Core-Test.ManagerTypes")
{
	Weapon = CScopedTestTypes::Find<SWeapon>();
	Character = CScopedTestTypes::Find<SCharacter>();
	Part = CScopedTestTypes::Find<SPart>();
	AmmoRow = CScopedTestTypes::Find<SAmmoRow>();
	LootRow = CScopedTestTypes::Find<SLootRow>();
}
}


FRT_REFLECT_STRUCT(frt::test::manager::SPart, meta::DataAsset)
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::manager::SAmmoRow, meta::TableRow, meta::CookRowTags)
	FRT_FIELD(Damage, meta::CookTag)
	FRT_FIELD(Caliber, meta::CookTag, meta::TagAsName)
	FRT_FIELD(Cost)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::manager::SLootRow, meta::TableRow)
	FRT_FIELD(Chance, meta::CookTag)
	FRT_FIELD(Label)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::manager::SSkin)
	FRT_FIELD(Decal)
	FRT_FIELD(Reticle, meta::Bundle("UI"))
	FRT_FIELD(Stickers)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test::manager::SWeapon,
	meta::Primary("TestWeapon"),
	meta::ComputedTag<&frt::test::manager::ComputeDps>("DPS", meta::CookTag),
	meta::ComputedTag<&frt::test::manager::ComputeRating>("Rating"))
	FRT_FIELD(bSilenced, meta::CookTag)
	FRT_FIELD(Damage, meta::CookTag)
	FRT_FIELD(Spread, meta::CookTag)
	FRT_FIELD(FireMode, meta::CookTag)
	FRT_FIELD(Range, meta::CookTag)
	FRT_FIELD(DisplayName, meta::CookTag)
	FRT_FIELD(Maker, meta::CookTag, meta::TagAsName)
	FRT_FIELD(Traits, meta::CookTag, meta::TagAsName)
	FRT_FIELD(Slots, meta::CookTag)
	FRT_FIELD(Price)
	FRT_FIELD(Frame, meta::CookTag)
	FRT_FIELD(Icon, meta::Bundle("UI"))
	FRT_FIELD(Mesh, meta::Bundle("World"))
	FRT_FIELD(Skin, meta::Bundle("World"))
	FRT_FIELD(Owner, meta::Bundle("World"))
	FRT_FIELD(Ammo, meta::Bundle("World"))
	FRT_FIELD(Manual)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::manager::SCharacter, meta::Primary("TestCharacter"))
	FRT_FIELD(Level, meta::CookTag)
	FRT_FIELD(Portrait, meta::Bundle("UI"))
	FRT_FIELD(Sidearm, meta::Bundle("World"))
	FRT_FIELD(Lines, meta::Bundle("Voice"))
FRT_REFLECT_END()
