// The descriptors of the Document tests' types (DocumentTestTypes.h).
#include "Assets/Documents/DocumentTestTypes.h"

#include <chrono>

#include "Platform/Timestamp.h"


namespace frt::test::documents
{
SProbe& GetProbe () noexcept
{
	static SProbe probe;
	return probe;
}


namespace
{
// A validator makes Core's field path (the object's) more precise.
void AppendFieldPath (reflect::SValidateContext& Context, FStringView Field)
{
	if (!Context.FieldPath.IsEmpty())
	{
		Context.FieldPath += '.';
	}
	Context.FieldPath += Field;
}

int64 ComputeDps (const SWeaponData& Weapon)
{
	GetProbe().WeaponComputes.fetch_add(1u);
	return static_cast<int64>(Weapon.Damage) * 2;
}

// The weapon's ammo row exists in its table (a read-only registry lookup, §6.8 layer 2).
bool ValidateWeapon (const SWeaponData& Weapon, reflect::SValidateContext& Context)
{
	if (Weapon.Ammo.IsNull() || Context.Lookup == nullptr || Context.Lookup->FindRow == nullptr)
	{
		return true;
	}
	uint64 row = 0u;
	if (Context.Lookup->FindRow(Context.Lookup->Context, Weapon.Ammo.Table, FStringView(), Weapon.Ammo.RowId, &row))
	{
		return true;
	}
	AppendFieldPath(Context, "Ammo");
	Context.Message = FString("the ammo row is not in its table");
	return false;
}

bool ValidateAmmo (const SAmmoRow& Ammo, reflect::SValidateContext& Context)
{
	if (Ammo.Damage <= 1000)
	{
		return true;
	}
	Context.Message = FString::Format("Damage {} is more than any ammo does (1000)", Ammo.Damage);
	return false;
}

int64 ComputeSlotCount (const SLoadout& Loadout)
{
	SProbe& probe = GetProbe();
	probe.LoadoutComputes.fetch_add(1u);
	probe.LastDeferredThread.store(HashThisThread());
	return static_cast<int64>(Loadout.Slots.Count() + Loadout.FireModes.Count());
}

bool ValidateLoadout (const SLoadout& Loadout, reflect::SValidateContext& Context)
{
	if (Loadout.Weight >= 0)
	{
		return true;
	}
	AppendFieldPath(Context, "Weight");
	Context.Message = FString("a loadout weighs something");
	return false;
}

int64 ComputePartCount (const SGearRow& Gear)
{
	SProbe& probe = GetProbe();
	probe.GearComputes.fetch_add(1u);
	probe.LastDeferredThread.store(HashThisThread());
	const uint32 pump = probe.PumpIndex.load();
	if (pump < 64u)
	{
		probe.GearComputesInPump[pump].fetch_add(1u);
	}
	if (const uint32 spin = probe.SpinMicroseconds.load(); spin != 0u)
	{
		const uint64 start = platform::ReadTimestamp();
		while (platform::TimestampToSeconds(platform::ReadTimestamp() - start) * 1e6 < spin)
		{}
	}
	return static_cast<int64>(Gear.Parts.Count());
}

// The grand-base's field validator and the base's type validator of the inheritance chain.
bool ValidateHealth (const int32& Health, reflect::SValidateContext& Context)
{
	if (Health >= 0)
	{
		return true;
	}
	Context.Message = FString::Format("health {} is below zero", Health);
	return false;
}

bool ValidateItem (const SItemBase& Item, reflect::SValidateContext& Context)
{
	if (Item.Weight >= 0)
	{
		return true;
	}
	AppendFieldPath(Context, "Weight");
	Context.Message = FString::Format("an item weighs {}, less than nothing", Item.Weight);
	return false;
}

bool ValidateGear (const SGearRow& Gear, reflect::SValidateContext& Context)
{
	if (Gear.Level <= 99)
	{
		return true;
	}
	AppendFieldPath(Context, "Level");
	Context.Message = FString::Format("level {} is past the cap (99)", Gear.Level);
	return false;
}
}
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::test::documents::ERarity,
	FRT_ENUM_ENTRY(frt::test::documents::ERarity, Common),
	FRT_ENUM_ENTRY(frt::test::documents::ERarity, Rare),
	FRT_ENUM_ENTRY(frt::test::documents::ERarity, Epic),
	FRT_ENUM_ENTRY(frt::test::documents::ERarity, Legendary));

FRT_REFLECT_STRUCT(frt::test::documents::SStats)
	FRT_FIELD(Health)
	FRT_FIELD(Armor)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::documents::SFireMode)
	FRT_FIELD(Name)
	FRT_FIELD(RoundsPerMinute)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test::documents::SAmmoRow, meta::TableRow, meta::Validate<&frt::test::documents::ValidateAmmo>())
	FRT_FIELD(Damage)
	FRT_FIELD(Penetration)
	FRT_FIELD(Caliber, meta::Unique, meta::TagAsName)
	FRT_FIELD(Rarity)
	FRT_FIELD(Tracer)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test::documents::SWeaponData,
	meta::Primary("Weapon"),
	meta::ComputedTag<&frt::test::documents::ComputeDps>("DPS"),
	meta::Validate<&frt::test::documents::ValidateWeapon>())
	FRT_FIELD(Damage)
	FRT_FIELD(Spread, meta::Range(0.0, 10.0))
	FRT_FIELD(Rarity)
	FRT_FIELD(DisplayName, meta::Required)
	FRT_FIELD(Tagline, meta::TagAsName)
	FRT_FIELD(Stats)
	FRT_FIELD(Charge)
	FRT_FIELD(Automatic)
	FRT_FIELD(Secret, meta::NotSearchable)
	FRT_FIELD(Icon)
	FRT_FIELD(Upgrade, meta::Bundle("Visuals"))
	FRT_FIELD(Ammo)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test::documents::SLoadout,
	meta::DataAsset,
	meta::ComputedTag<&frt::test::documents::ComputeSlotCount>("SlotCount"),
	meta::Validate<&frt::test::documents::ValidateLoadout>())
	FRT_FIELD(FireModes, meta::Keyed("Name"))
	FRT_FIELD(Slots)
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test::documents::SGearRow,
	meta::TableRow,
	meta::ComputedTag<&frt::test::documents::ComputePartCount>("PartCount"),
	meta::Validate<&frt::test::documents::ValidateGear>())
	FRT_FIELD(Parts)
	FRT_FIELD(Level)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::documents::SComponentThing, meta::Role(frt::reflect::ETypeRole::Component))
	FRT_FIELD(Plain)
	FRT_FIELD(Found, meta::Searchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::documents::SEntityBase)
	FRT_FIELD(Health, meta::Validate<&frt::test::documents::ValidateHealth>())
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test::documents::SItemBase,
	meta::Base<frt::test::documents::SEntityBase>(),
	meta::Validate<&frt::test::documents::ValidateItem>())
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::documents::SBlade, meta::DataAsset, meta::Base<frt::test::documents::SItemBase>())
	FRT_FIELD(Sharpness)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::documents::SScabbard, meta::DataAsset, meta::Base<frt::test::documents::SItemBase>())
	FRT_FIELD(Notches)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::documents::SKitPart)
	FRT_FIELD(Wear)
	FRT_FIELD(Label)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::documents::SKitSpare)
	FRT_FIELD(Grade)
	FRT_FIELD(Marks)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::documents::SKit, meta::DataAsset)
	FRT_FIELD(Modes, meta::Keyed("Name"))
	FRT_FIELD(Slots)
	FRT_FIELD(Counts)
	FRT_FIELD(Traits)
	FRT_FIELD(Labels, meta::Required)
	FRT_FIELD(Parts)
	FRT_FIELD(Main)
	FRT_FIELD(Spare)
FRT_REFLECT_END()
