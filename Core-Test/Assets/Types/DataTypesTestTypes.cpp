// The descriptors of the data builder and data type tests' types (DataTypesTestTypes.h).
#include "Assets/Types/DataTypesTestTypes.h"

#include "Reflect/Upgrade.h"


namespace frt::test::datatypes
{
std::atomic<uint64>& GetProbeThread () noexcept
{
	static std::atomic<uint64> thread { 0u };
	return thread;
}

std::atomic<int64>& GetLiveCountedRows () noexcept
{
	static std::atomic<int64> live { 0 };
	return live;
}


namespace
{
// v1 stored Dmg; v2 calls it DamageBase.
bool UpgradeWeaponV1 (reflect::SUpgradeContext& /*Context*/, reflect::SDataNodeRef Weapon)
{
	return !Weapon.Has("Dmg") || Weapon.Rename("Dmg", "DamageBase");
}

// v2 stored DamageBase; v3 stores Damage, twice that.
bool UpgradeWeaponV2 (reflect::SUpgradeContext& /*Context*/, reflect::SDataNodeRef Weapon)
{
	if (!Weapon.Has("DamageBase"))
	{
		return true;
	}
	const double base = Weapon.GetDouble("DamageBase", 0.0);
	Weapon.Remove("DamageBase");
	return Weapon.SetDouble("Damage", base * 2.0);
}
}
}


FRT_REFLECT_STRUCT(frt::test::datatypes::STarget, meta::DataAsset)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::datatypes::SVec2)
	FRT_FIELD(X)
	FRT_FIELD(Y)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::datatypes::SPodRow, meta::TableRow)
	FRT_FIELD(bRare)
	FRT_FIELD(Damage, meta::RuntimeIndex)
	FRT_FIELD(Weight, meta::RuntimeIndex)
	FRT_FIELD(Grade, meta::RuntimeIndex)
	FRT_FIELD(Tier)
	FRT_FIELD(Offset)
	FRT_FIELD(Bias, meta::RuntimeIndex)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::datatypes::SGearRow, meta::TableRow)
	FRT_FIELD(Name, meta::RuntimeIndex)
	FRT_FIELD(Count, meta::RuntimeIndex)
	FRT_FIELD(Parts)
	FRT_FIELD(Target)
	FRT_FIELD(Soft)
	FRT_FIELD(Link)
	FRT_FIELD(SoftLink)
	FRT_FIELD(Charge)
	FRT_FIELD(Notes, meta::EditorOnly)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::datatypes::SLabelRow, meta::TableRow)
	FRT_FIELD(Label)
	FRT_FIELD(Order)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::datatypes::SCountedRow, meta::TableRow)
	FRT_FIELD(Label)
	FRT_FIELD(Order)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::datatypes::SMode)
	FRT_FIELD(Name)
	FRT_FIELD(Rate)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::datatypes::SStats)
	FRT_FIELD(Health)
	FRT_FIELD(Armor)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test::datatypes::SWeapon,
	meta::DataAsset,
	meta::Version(3),
	meta::Upgrade(1, &frt::test::datatypes::UpgradeWeaponV1),
	meta::Upgrade(2, &frt::test::datatypes::UpgradeWeaponV2))
	FRT_FIELD(DisplayName)
	FRT_FIELD(Damage)
	FRT_FIELD(Recoil)
	FRT_FIELD(Stats)
	FRT_FIELD(Modes, meta::Keyed("Name"))
	FRT_FIELD(Counts)
	FRT_FIELD(Charge)
	FRT_FIELD(Muzzle)
	FRT_FIELD(Icon)
	FRT_FIELD(Ammo)
	FRT_FIELD(SoftAmmo)
	FRT_FIELD(Notes, meta::EditorOnly)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::datatypes::SSimple, meta::DataAsset)
	FRT_FIELD(Value)
	FRT_FIELD(Text)
	FRT_FIELD(Scale)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::datatypes::SSimpleNine, meta::DataAsset)
	FRT_FIELD(Value)
	FRT_FIELD(Text)
	FRT_FIELD(Scale)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::datatypes::SProbe, meta::DataAsset)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::datatypes::SHeavyProbe, meta::DataAsset)
	FRT_FIELD(Values)
FRT_REFLECT_END()
