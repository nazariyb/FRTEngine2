// Core-TestGame (Core-Test/TestGame/TestGame.h): a game module whose game builds nothing, and the hooks the module tests
// call by name so that the code they release and unload is this module's.
#include "TestGame/TestGame.h"

#include <chrono>
#include <optional>
#include <thread>
#include <vector>

#include "GameInstance.h"
#include "Assets/AssetRef.h"
#include "Assets/BuildScheduler.h"
#include "Engine/GameModule.h"
#include "Profiler/CpuProfiler.h"
#include "Reflect/ReflectMacros.h"


using namespace frt;
using namespace frt::test_game;


/**
 * The reflected types (M5 piece F5): a data asset with a field of each reference kind targeting every Core asset type that
 * has a reflected type, a nested Core value type of each kind a game embeds (frt.Transform, frt.Color: Core's entries,
 * never the module's), an enum, a computed tag and an upgrader; a row type; a second data asset with no functions. The
 * variants (FRT_TEST_GAME_VARIANT) register other definitions under the same stable names:
 *	- base     the types below;
 *	- default  TestGame.Weapon's Damage default is 11 instead of 10 (DefaultsHash and TagSchemaHash change);
 *	- insert   TestGame.Inserted is registered before the others, so in a fresh process every game TypeId moves by one;
 *	- renamed  TestGame.Weapon is registered as TestGame.Blaster with FormerTypeNames("TestGame.Weapon");
 *	- layout   TestGame.Weapon's fields behind two FRT_TRANSIENT members (LayoutHash only: the same schema, defaults and tags);
 *	- field    TestGame.Weapon gains a searchable field, Weight (its TagSchemaHash changes, no other type's does);
 *	- rules    TestGame.Weapon's Damage gains meta::FormerNames("Dmg") and meta::Range(0, 11): the same tag keys, defaults
 *	           and schema record, only what gathering reads besides them (TagSchemaHash v6) changes.
 */
namespace frt::test_game::types
{
enum class EDamage : uint8 { Kinetic, Fire, Shock };

// Stand-ins naming Core's import-facts types and frt.DataTable as reference targets (FRT_DECLARE_TYPE alone: targets
// are named, never described by the module).
struct SUnknownTarget {};
struct SRawTarget {};
struct SInputActionMapTarget {};
struct SInputActionTarget {};
struct SDataTableTarget {};

struct SAmmoRow
{
	int32 Damage = 10;
	float Speed = 300.f;
	FString Caliber;
};

// The fields every Weapon variant shares, in the base order.
#define FRT_TEST_WEAPON_MEMBERS(DamageDefault) \
	int32 Damage = DamageDefault; \
	float RoundsPerMinute = 600.f; \
	EDamage DamageType = EDamage::Kinetic; \
	math::STransform Muzzle; \
	SColor Tint; \
	assets::TAssetRef<graphics::STexture> Icon; \
	assets::TSoftAssetRef<graphics::SRenderModel> Model; \
	assets::TAssetRef<graphics::SMesh> Mesh; \
	assets::TSoftAssetRef<graphics::SMaterial> Material; \
	assets::TAssetRef<SRawTarget> Raw; \
	assets::TSoftAssetRef<SUnknownTarget> Unknown; \
	assets::TSoftAssetRef<SInputActionMapTarget> InputMap; \
	assets::TSoftAssetRef<SInputActionTarget> InputAction; \
	assets::TSoftAssetRef<SDataTableTarget> Table; \
	assets::TSoftRowRef<SAmmoRow> Ammo; \
	assets::TRowRef<SAmmoRow> SpareAmmo;

struct SWeapon { FRT_TEST_WEAPON_MEMBERS(10) };
struct SWeaponDefault { FRT_TEST_WEAPON_MEMBERS(11) };
struct SBlaster { FRT_TEST_WEAPON_MEMBERS(10) };
struct SWeaponField { FRT_TEST_WEAPON_MEMBERS(10) int32 Weight = 5; };
struct SWeaponRules { FRT_TEST_WEAPON_MEMBERS(10) };
// The same fields behind 16 bytes of runtime-only state (FRT_TRANSIENT): every offset moves, the schema does not.
struct SWeaponLayout
{
	uint64 RuntimeCache0 = 0u;
	uint64 RuntimeCache1 = 0u;
	FRT_TEST_WEAPON_MEMBERS(10)
};
#undef FRT_TEST_WEAPON_MEMBERS

struct SGadget
{
	int32 Charges = 3;
	assets::TSoftAssetRef<SWeapon> Weapon;
};

struct SInserted
{
	int32 Value = 1;
};

template <typename TWeapon>
float ComputeDps (const TWeapon& Weapon)
{
	return static_cast<float>(Weapon.Damage) * Weapon.RoundsPerMinute / 60.f;
}

bool UpgradeWeaponV1 (reflect::SUpgradeContext& /*Context*/, reflect::SDataNodeRef /*Weapon*/)
{
	return true;
}
}

FRT_DECLARE_ENUM_REFLECTION(frt::test_game::types::EDamage,
	FRT_ENUM_ENTRY(frt::test_game::types::EDamage, Kinetic),
	FRT_ENUM_ENTRY(frt::test_game::types::EDamage, Fire),
	FRT_ENUM_ENTRY(frt::test_game::types::EDamage, Shock));
FRT_DECLARE_TYPE(frt::test_game::types::EDamage, "TestGame.Damage");

FRT_DECLARE_TYPE(frt::test_game::types::SUnknownTarget, "frt.Unknown");
FRT_DECLARE_TYPE(frt::test_game::types::SRawTarget, "frt.Raw");
FRT_DECLARE_TYPE(frt::test_game::types::SInputActionMapTarget, "frt.InputActionMap");
FRT_DECLARE_TYPE(frt::test_game::types::SInputActionTarget, "frt.InputAction");
FRT_DECLARE_TYPE(frt::test_game::types::SDataTableTarget, "frt.DataTable");

FRT_DECLARE_TYPE(frt::test_game::types::SAmmoRow, "TestGame.AmmoRow");
FRT_DECLARE_TYPE(frt::test_game::types::SWeapon, "TestGame.Weapon");
FRT_DECLARE_TYPE(frt::test_game::types::SWeaponDefault, "TestGame.Weapon");
FRT_DECLARE_TYPE(frt::test_game::types::SWeaponLayout, "TestGame.Weapon");
FRT_DECLARE_TYPE(frt::test_game::types::SWeaponField, "TestGame.Weapon");
FRT_DECLARE_TYPE(frt::test_game::types::SWeaponRules, "TestGame.Weapon");
FRT_DECLARE_TYPE(frt::test_game::types::SBlaster, "TestGame.Blaster");
FRT_DECLARE_TYPE(frt::test_game::types::SGadget, "TestGame.Gadget");
FRT_DECLARE_TYPE(frt::test_game::types::SInserted, "TestGame.Inserted");

FRT_REFLECT_STRUCT(frt::test_game::types::SAmmoRow, meta::TableRow)
	FRT_FIELD(Damage)
	FRT_FIELD(Speed)
	FRT_FIELD(Caliber, meta::TagAsName)
FRT_REFLECT_END()

#define FRT_TEST_WEAPON_FIELDS \
	FRT_FIELD(Damage) \
	FRT_TEST_WEAPON_FIELDS_AFTER_DAMAGE
#define FRT_TEST_WEAPON_FIELDS_AFTER_DAMAGE \
	FRT_FIELD(RoundsPerMinute) \
	FRT_FIELD(DamageType) \
	FRT_FIELD(Muzzle) \
	FRT_FIELD(Tint) \
	FRT_FIELD(Icon) \
	FRT_FIELD(Model) \
	FRT_FIELD(Mesh) \
	FRT_FIELD(Material) \
	FRT_FIELD(Raw) \
	FRT_FIELD(Unknown) \
	FRT_FIELD(InputMap) \
	FRT_FIELD(InputAction) \
	FRT_FIELD(Table) \
	FRT_FIELD(Ammo) \
	FRT_FIELD(SpareAmmo)

FRT_REFLECT_STRUCT(frt::test_game::types::SWeapon, meta::Primary("Weapon"), meta::Version(2),
	meta::Upgrade(1, &frt::test_game::types::UpgradeWeaponV1),
	meta::ComputedTag<&frt::test_game::types::ComputeDps<frt::test_game::types::SWeapon>>("DPS"))
	FRT_TEST_WEAPON_FIELDS
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test_game::types::SWeaponDefault, meta::Primary("Weapon"), meta::Version(2),
	meta::Upgrade(1, &frt::test_game::types::UpgradeWeaponV1),
	meta::ComputedTag<&frt::test_game::types::ComputeDps<frt::test_game::types::SWeaponDefault>>("DPS"))
	FRT_TEST_WEAPON_FIELDS
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test_game::types::SWeaponLayout, meta::Primary("Weapon"), meta::Version(2),
	meta::Upgrade(1, &frt::test_game::types::UpgradeWeaponV1),
	meta::ComputedTag<&frt::test_game::types::ComputeDps<frt::test_game::types::SWeaponLayout>>("DPS"))
	FRT_TRANSIENT(RuntimeCache0)
	FRT_TRANSIENT(RuntimeCache1)
	FRT_TEST_WEAPON_FIELDS
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test_game::types::SWeaponField, meta::Primary("Weapon"), meta::Version(2),
	meta::Upgrade(1, &frt::test_game::types::UpgradeWeaponV1),
	meta::ComputedTag<&frt::test_game::types::ComputeDps<frt::test_game::types::SWeaponField>>("DPS"))
	FRT_TEST_WEAPON_FIELDS
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test_game::types::SWeaponRules, meta::Primary("Weapon"), meta::Version(2),
	meta::Upgrade(1, &frt::test_game::types::UpgradeWeaponV1),
	meta::ComputedTag<&frt::test_game::types::ComputeDps<frt::test_game::types::SWeaponRules>>("DPS"))
	FRT_FIELD(Damage, meta::FormerNames("Dmg"), meta::Range(0.0, 11.0))
	FRT_TEST_WEAPON_FIELDS_AFTER_DAMAGE
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test_game::types::SBlaster, meta::Primary("Weapon"), meta::Version(2),
	meta::FormerTypeNames("TestGame.Weapon"),
	meta::Upgrade(1, &frt::test_game::types::UpgradeWeaponV1),
	meta::ComputedTag<&frt::test_game::types::ComputeDps<frt::test_game::types::SBlaster>>("DPS"))
	FRT_TEST_WEAPON_FIELDS
FRT_REFLECT_END()
#undef FRT_TEST_WEAPON_FIELDS
#undef FRT_TEST_WEAPON_FIELDS_AFTER_DAMAGE

FRT_REFLECT_STRUCT(frt::test_game::types::SGadget, meta::DataAsset)
	FRT_FIELD(Charges)
	FRT_FIELD(Weapon)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test_game::types::SInserted, meta::DataAsset)
	FRT_FIELD(Value)
FRT_REFLECT_END()

namespace
{
// The variant's types, in registration order (the Weapon first: its closure brings the enum and the row type).
void RegisterVariantTypes (const reflect::STypeRegistrar& Registrar, FStringView Variant)
{
	using namespace frt::test_game::types;
	if (Variant == "insert")
	{
		(void)FRT_REGISTER_TYPES(Registrar, SInserted);
	}
	if (Variant == "default")
	{
		(void)FRT_REGISTER_TYPES(Registrar, SWeaponDefault, SAmmoRow, SGadget);
	}
	else if (Variant == "renamed")
	{
		(void)FRT_REGISTER_TYPES(Registrar, SBlaster, SAmmoRow, SGadget);
	}
	else if (Variant == "layout")
	{
		(void)FRT_REGISTER_TYPES(Registrar, SWeaponLayout, SAmmoRow, SGadget);
	}
	else if (Variant == "field")
	{
		(void)FRT_REGISTER_TYPES(Registrar, SWeaponField, SAmmoRow, SGadget);
	}
	else if (Variant == "rules")
	{
		(void)FRT_REGISTER_TYPES(Registrar, SWeaponRules, SAmmoRow, SGadget);
	}
	else
	{
		(void)FRT_REGISTER_TYPES(Registrar, SWeapon, SAmmoRow, SGadget);
	}
}
}


namespace
{
FString Variant = "base";
uint32 RegisterCalls = 0u;

void WaitAtGate (SModuleGate& Gate)
{
	Gate.Entered.store(true, std::memory_order_release);
	while (!Gate.Release.load(std::memory_order_acquire))
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

// A capture whose destructor is this module's code: destroying the callable after the unload would run freed code.
struct SCountedCapture
{
	SDestroyCounter* Counter = nullptr;

	explicit SCountedCapture (SDestroyCounter* InCounter) : Counter(InCounter) {}
	SCountedCapture (SCountedCapture&& Other) noexcept : Counter(Other.Counter) { Other.Counter = nullptr; }
	SCountedCapture& operator= (SCountedCapture&&) = delete;
	SCountedCapture (const SCountedCapture&) = delete;
	SCountedCapture& operator= (const SCountedCapture&) = delete;

	~SCountedCapture ()
	{
		if (Counter != nullptr)
		{
			Counter->Destroyed.fetch_add(1, std::memory_order_acq_rel);
		}
	}
};

// Records the last scope of the module's code while it unloads (its static destructors run at DLL_PROCESS_DETACH),
// named by this module's literal: the profiler must collect it without reading the name.
struct SDetachScope
{
	~SDetachScope ()
	{
		profiler::CCpuProfiler::RecordScope("TestGame.Detach", DetachScopeBeginTicks, DetachScopeEndTicks, 0u);
	}
};
SDetachScope DetachScope;

class CTestGame final : public GameInstance
{
public:
	static void RegisterTypes (SGameTypeRegistrar& Registrar)
	{
		++RegisterCalls;
		const std::optional<FString> variant = platform::GetEnvironmentValue("FRT_TEST_GAME_VARIANT");
		Variant = variant.has_value() && !variant->IsEmpty() ? *variant : FString("base");
		RegisterVariantTypes(Registrar.Types, Variant.View());
	}

	void BuildWorld (const SGameContext& /*Context*/) override {}
};
}


FRT_IMPLEMENT_GAME_MODULE(CTestGame)


extern "C" __declspec(dllexport) void FrtTestGame_BlockInModule (SModuleGate* Gate)
{
	WaitAtGate(*Gate);
	Gate->Returned.fetch_add(1, std::memory_order_acq_rel);
}

extern "C" __declspec(dllexport) void FrtTestGame_MakeCallback (TestCallback* Out, SDestroyCounter* Counter)
{
	*Out = TestCallback([capture = SCountedCapture(Counter)] (int& Total) { Total += 7; });
}

extern "C" __declspec(dllexport) void FrtTestGame_MakeBuildStep (void* OutStep, SModuleGate* Gate)
{
	*static_cast<assets::FBuildStepFunction*>(OutStep) = assets::FBuildStepFunction(
		[Gate] (assets::CBuildStepContext& /*Context*/)
		{
			WaitAtGate(*Gate);
			Gate->Returned.fetch_add(1, std::memory_order_acq_rel);
			return assets::SBuildStepResult::Success(std::vector<uint8> { 42u });
		});
}

extern "C" __declspec(dllexport) void FrtTestGame_Decode (SModuleGate* Gate, SDecodeSlot* Slot)
{
	WaitAtGate(*Gate);
	// A generated 16 x 8 RGBA image, "decoded": what a slot holds once the module's code has run to its end.
	constexpr uint32 width = 16u;
	constexpr uint32 height = 8u;
	uint32 checksum = 0u;
	for (uint32 y = 0u; y < height; ++y)
	{
		for (uint32 x = 0u; x < width; ++x)
		{
			checksum = checksum * 31u + (x * 7u + y * 13u) % 256u;
		}
	}
	Slot->Width = width;
	Slot->Height = height;
	Slot->Checksum = checksum;
	Slot->bFinished.store(true, std::memory_order_release);
	Gate->Returned.fetch_add(1, std::memory_order_acq_rel);
}

extern "C" __declspec(dllexport) void FrtTestGame_RecordScope ()
{
	FRT_CPU_SCOPE("TestGame.Scope");
}

extern "C" __declspec(dllexport) const char* FrtTestGame_GetVariant ()
{
	return Variant.CStr();
}

extern "C" __declspec(dllexport) uint32 FrtTestGame_GetRegisterCalls ()
{
	return RegisterCalls;
}
