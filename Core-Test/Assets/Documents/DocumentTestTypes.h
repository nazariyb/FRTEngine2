#pragma once

#include <atomic>
#include <optional>
#include <thread>

#include "Assets/AssetRef.h"
#include "Containers/Array.h"
#include "Containers/StringMap.h"
#include "Enum.h"
#include "Containers/String.h"
#include "CoreTypes.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeDesc.h"


/**
 * The reflected types of the Document tests (M5 piece H5), registered per test through test::CScopedTestTypes in every
 * configuration (Core-TestGame exists in Debug and Development only; its types are used by the module tests). Their
 * descriptors are defined once, in DocumentTestTypes.cpp.
 *	- DocTest.Weapon: a primary data asset ("Weapon") a worker can construct: scalars, an enum, a TagAsName string, a
 *	  Required string, a ranged float, a nested struct, an optional, a NotSearchable field, a reference of each kind, a
 *	  computed tag (DPS) and a validator that looks its ammo row up (SValidateContext::Lookup).
 *	- DocTest.AmmoRow: a row type a worker can construct, with a Unique field and a validator (Damage <= 1000).
 *	- DocTest.Loadout: a data asset no worker may construct (TArray): a keyed array, a computed tag (SlotCount), a
 *	  validator (Weight >= 0).
 *	- DocTest.GearRow: a row type no worker may construct, with a computed tag (PartCount, which can spin to make the
 *	  main-thread step take time) and a validator (Level <= 99).
 *	- DocTest.Component (role Component) and DocTest.Stats (Plain): types that are never a document's $type.
 *	- DocTest.Entity < DocTest.Item < DocTest.Blade (a data asset a worker can construct) and DocTest.Scabbard (one no
 *	  worker may construct, TArray): an inheritance chain whose grand-base has a field validator (Health >= 0, editor
 *	  data) and whose base has a type validator (Weight >= 0).
 *	- DocTest.Kit: a data asset no worker may construct whose C++ defaults fill a keyed array (Modes: Single at 300), an
 *	  array, a string map, a flag set and a Required array, beside a string map of structs, a struct and an optional
 *	  struct whose C++ default is engaged (Spare: Grade 5, Marks 8 and 9; DocTest.KitSpare's own default: Grade 1, Marks
 *	  4): what gathering takes from the C++ defaults layer (GatherTest).
 */
namespace frt::test::documents
{
enum class ERarity : uint8
{
	Common,
	Rare,
	Epic,
	Legendary
};


struct SStats
{
	int32 Health = 100;
	float Armor = 0.5f;
};


struct SFireMode
{
	FString Name;
	int32 RoundsPerMinute = 600;
};


struct SWeaponData;


struct SAmmoRow
{
	int32 Damage = 5;
	float Penetration = 0.25f;
	FString Caliber;
	ERarity Rarity = ERarity::Common;
	assets::TSoftAssetRef<SWeaponData> Tracer;
};


struct SWeaponData
{
	int32 Damage = 24;
	float Spread = 1.5f;
	ERarity Rarity = ERarity::Rare;
	FString DisplayName;
	FString Tagline;
	SStats Stats;
	std::optional<int32> Charge = 3;
	bool Automatic = false;
	int32 Secret = 7;
	assets::TAssetRef<graphics::STexture> Icon;
	assets::TSoftAssetRef<SWeaponData> Upgrade;
	assets::TSoftRowRef<SAmmoRow> Ammo;
};


struct SLoadout
{
	TArray<SFireMode> FireModes;
	TArray<int32> Slots;
	int32 Weight = 4;
};


struct SGearRow
{
	TArray<int32> Parts;
	int32 Level = 1;
};


struct SEntityBase
{
	int32 Health = 10;
};


struct SItemBase : SEntityBase
{
	int32 Weight = 1;
};


struct SBlade : SItemBase
{
	int32 Sharpness = 3;
};


struct SScabbard : SItemBase
{
	TArray<int32> Notches;
};


enum class EKitTraits : uint8
{
	None = 0,
	Shiny = 1u << 0u,
	Heavy = 1u << 1u,
	Cursed = 1u << 2u
};
FRT_DECLARE_FLAG_ENUM(EKitTraits)


struct SKitPart
{
	int32 Wear = 7;
	FString Label;
};


struct SKitSpare
{
	int32 Grade = 1;
	TArray<int32> Marks = { 4 };
};


struct SKit
{
	TArray<SFireMode> Modes = { SFireMode { FString("Single"), 300 } };
	TArray<int32> Slots = { 1, 2 };
	TStringMap<int32> Counts = { { FString("Ammo"), 30 } };
	EKitTraits Traits = static_cast<EKitTraits>(3u);   // Shiny and Heavy (flag enums have no operator|)
	TArray<FString> Labels = { FString("starter") };
	TStringMap<SKitPart> Parts;
	SKitPart Main;
	std::optional<SKitSpare> Spare = SKitSpare { 5, TArray<int32> { 8, 9 } };
};


struct SComponentThing
{
	int32 Plain = 1;
	int32 Found = 2;
};


// What the computed tags and validators saw (the tests read them).
struct SProbe
{
	std::atomic<uint32> GearComputes = 0u;             // DocTest.GearRow's PartCount calls
	std::atomic<uint32> LoadoutComputes = 0u;          // DocTest.Loadout's SlotCount calls
	std::atomic<uint32> WeaponComputes = 0u;           // DocTest.Weapon's DPS calls
	std::atomic<uint32> SpinMicroseconds = 0u;         // how long PartCount busy-waits
	std::atomic<uint64> LastDeferredThread = 0u;       // std::hash of the thread PartCount or SlotCount last ran on
	std::atomic<uint32> PumpIndex = 0u;                // set by a test before each Pump
	std::atomic<uint32> GearComputesInPump[64] = {};   // PartCount calls per PumpIndex (< 64)
};


[[nodiscard]] SProbe& GetProbe () noexcept;

[[nodiscard]] inline uint64 HashThisThread () noexcept
{
	return static_cast<uint64>(std::hash<std::thread::id> {}(std::this_thread::get_id()));
}
}


FRT_DECLARE_TYPE(frt::test::documents::ERarity, "DocTest.Rarity");
FRT_DECLARE_TYPE(frt::test::documents::SStats, "DocTest.Stats");
FRT_DECLARE_TYPE(frt::test::documents::SFireMode, "DocTest.FireMode");
FRT_DECLARE_TYPE(frt::test::documents::SAmmoRow, "DocTest.AmmoRow");
FRT_DECLARE_TYPE(frt::test::documents::SWeaponData, "DocTest.Weapon");
FRT_DECLARE_TYPE(frt::test::documents::SLoadout, "DocTest.Loadout");
FRT_DECLARE_TYPE(frt::test::documents::SGearRow, "DocTest.GearRow");
FRT_DECLARE_TYPE(frt::test::documents::SComponentThing, "DocTest.Component");
FRT_DECLARE_ENUM_REFLECTION(
	frt::test::documents::EKitTraits,
	FRT_ENUM_ENTRY(frt::test::documents::EKitTraits, Shiny),
	FRT_ENUM_ENTRY(frt::test::documents::EKitTraits, Heavy),
	FRT_ENUM_ENTRY(frt::test::documents::EKitTraits, Cursed));
FRT_DECLARE_TYPE(frt::test::documents::EKitTraits, "DocTest.KitTraits");
FRT_DECLARE_TYPE(frt::test::documents::SKitPart, "DocTest.KitPart");
FRT_DECLARE_TYPE(frt::test::documents::SKitSpare, "DocTest.KitSpare");
FRT_DECLARE_TYPE(frt::test::documents::SKit, "DocTest.Kit");
FRT_DECLARE_TYPE(frt::test::documents::SEntityBase, "DocTest.Entity");
FRT_DECLARE_TYPE(frt::test::documents::SItemBase, "DocTest.Item");
FRT_DECLARE_TYPE(frt::test::documents::SBlade, "DocTest.Blade");
FRT_DECLARE_TYPE(frt::test::documents::SScabbard, "DocTest.Scabbard");
