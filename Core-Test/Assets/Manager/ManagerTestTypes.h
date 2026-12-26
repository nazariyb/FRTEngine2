#pragma once

#include "Enum.h"
#include "Assets/AssetRef.h"
#include "Containers/Array.h"
#include "Containers/String.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"


/**
 * The reflected types of the asset manager's tests (primary assets, bundles, runtime queries, tag reads):
 *
 * - ManagerTest.Weapon, primary ("TestWeapon"): one cooked key (meta::CookTag) of each kind a runtime query and
 *   CAssetManager::GetTag read - a bool, an int, a float, a double, an enum, two texts (a String and a Name) and an asset
 *   reference - and two multi-value ones, which only a query reads: Traits, an array of names, and Slots, a set of flags;
 *   Price, which is searchable but not cooked; two computed keys, "DPS" cooked and "Rating" not. Its soft references are in the bundles "UI" (Icon, and the skin's Reticle) and "World" (Mesh, Skin, Owner,
 *   Ammo), or in none (Manual); Frame is a hard reference.
 * - Its Skin, a nested struct in "World": Decal and Stickers (an array) inherit that name, Reticle names "UI" itself.
 * - ManagerTest.Character, primary ("TestCharacter"): Sidearm, in "World", refers back to a weapon as Weapon::Owner refers to
 *   a character, so a bundle's expansion may meet a cycle; Portrait is in "UI", and "Voice" is a bundle weapons do not have.
 * - ManagerTest.Part: a data asset that is not primary, what the references name.
 * - ManagerTest.AmmoRow: a row type with meta::CookRowTags (Damage and Caliber cooked, Cost not); ManagerTest.LootRow: one
 *   without it, though its field Chance has meta::CookTag.
 *
 * The descriptors are defined once, in ManagerTestTypes.cpp.
 */
namespace frt::test::manager
{
enum class EFireMode : uint8
{
	Single,
	Burst,
	Auto
};

enum class EWeaponSlot : uint8
{
	Scope = 1u << 0u,
	Grip = 1u << 1u,
	Barrel = 1u << 2u
};
FRT_DECLARE_FLAG_ENUM(EWeaponSlot)


struct SPart
{
	int32 Weight = 1;
};


struct SAmmoRow
{
	int32 Damage = 5;
	FString Caliber;
	int32 Cost = 2;
};


struct SLootRow
{
	float Chance = 0.5f;
	FString Label;
};


struct SCharacter;


struct SSkin
{
	assets::TSoftAssetRef<SPart> Decal;
	assets::TSoftAssetRef<SPart> Reticle;
	TArray<assets::TSoftAssetRef<SPart>> Stickers;
};


struct SWeapon
{
	bool bSilenced = false;
	int32 Damage = 10;
	float Spread = 1.5f;
	EFireMode FireMode = EFireMode::Single;
	double Range = 100.0;
	FString DisplayName;
	FString Maker;
	TArray<FString> Traits;
	EWeaponSlot Slots {};
	int32 Price = 100;
	assets::TAssetRef<SPart> Frame;
	assets::TSoftAssetRef<SPart> Icon;
	assets::TSoftAssetRef<SPart> Mesh;
	SSkin Skin;
	assets::TSoftAssetRef<SCharacter> Owner;
	assets::TSoftRowRef<SAmmoRow> Ammo;
	assets::TSoftAssetRef<SPart> Manual;
};


struct SCharacter
{
	int32 Level = 1;
	assets::TSoftAssetRef<SPart> Portrait;
	assets::TSoftAssetRef<SWeapon> Sidearm;
	assets::TSoftAssetRef<SPart> Lines;
};


/**
 * Every type above in the process-wide type registry for the length of a scope (CScopedTestTypes: declare it after
 * FRT_TEST_MEMORY_POOL), under a module name of its own.
 */
class CManagerTestTypes final
{
public:
	CManagerTestTypes ();

	[[nodiscard]] bool IsRegistered () const noexcept { return Types.IsRegistered(); }
	[[nodiscard]] const CScopedTestTypes& GetScope () const noexcept { return Types; }

	reflect::TypeId Weapon;
	reflect::TypeId Character;
	reflect::TypeId Part;
	reflect::TypeId AmmoRow;
	reflect::TypeId LootRow;

private:
	CScopedTestTypes Types;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::test::manager::EFireMode,
	FRT_ENUM_ENTRY(frt::test::manager::EFireMode, Single),
	FRT_ENUM_ENTRY(frt::test::manager::EFireMode, Burst),
	FRT_ENUM_ENTRY(frt::test::manager::EFireMode, Auto));
FRT_DECLARE_ENUM_REFLECTION(
	frt::test::manager::EWeaponSlot,
	FRT_ENUM_ENTRY(frt::test::manager::EWeaponSlot, Scope),
	FRT_ENUM_ENTRY(frt::test::manager::EWeaponSlot, Grip),
	FRT_ENUM_ENTRY(frt::test::manager::EWeaponSlot, Barrel));

FRT_DECLARE_TYPE(frt::test::manager::EFireMode, "ManagerTest.FireMode");
FRT_DECLARE_TYPE(frt::test::manager::EWeaponSlot, "ManagerTest.WeaponSlot");
FRT_DECLARE_TYPE(frt::test::manager::SPart, "ManagerTest.Part");
FRT_DECLARE_TYPE(frt::test::manager::SAmmoRow, "ManagerTest.AmmoRow");
FRT_DECLARE_TYPE(frt::test::manager::SLootRow, "ManagerTest.LootRow");
FRT_DECLARE_TYPE(frt::test::manager::SSkin, "ManagerTest.Skin");
FRT_DECLARE_TYPE(frt::test::manager::SWeapon, "ManagerTest.Weapon");
FRT_DECLARE_TYPE(frt::test::manager::SCharacter, "ManagerTest.Character");
