// Core-TestGame (Core-Test/TestGame/TestGame.h): a game module whose game builds nothing, its v9 registrations (an
// importer, a builder, a data-asset type, a validator), and the hooks the module tests call by name so that the code they
// release and unload is this module's.
#include "TestGame/TestGame.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "GameInstance.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetTypes.h"
#include "Assets/BuildScheduler.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Validation/DataValidator.h"
#include "Containers/Array.h"
#include "Engine/GameModule.h"
#include "Platform/Thread.h"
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
 *	           and schema record, only what gathering reads besides them (TagSchemaHash v6) changes;
 *	- gone     TestGame.Weapon is not registered, nor TestGame.Gadget (whose soft reference names it): only TestGame.AmmoRow
 *	           (M6 decision 24: a type gone after a reload, M6 piece K6);
 *	- bundles  TestGame.Kit after the types below: a primary data asset with references in the bundles UI and World, other kits
 *	           among them, and a computed tag a package has (PartCount).
 * Every variant registers Test.Named (ABI 9, M6 brief S0 item 9) last, after its own types, so no TypeId of the M5 types
 * moves in a fresh process: a data asset with one field, DisplayName, whose destructor counts into the module's payload
 * counter (FrtTestGame_GetPayloadCounters).
 */
namespace frt::test_game::types
{
enum class EDamage : uint8
{
	Kinetic,
	Fire,
	Shock
};


// Stand-ins naming Core's import-facts types and frt.DataTable as reference targets (FRT_DECLARE_TYPE alone: targets
// are named, never described by the module).
struct SUnknownTarget
{};


struct SRawTarget
{};


struct SInputActionMapTarget
{};


struct SInputActionTarget
{};


struct SDataTableTarget
{};


// Every construction of a row runs it (FrtTestGame_ArmRowGate, M6 piece K6's V19): a table's decode builds its rows on a
// worker, so this is the module's code running inside a decode.
void OnAmmoRowConstructed () noexcept;


struct SAmmoRow
{
	int32 Damage = 10;
	float Speed = 300.f;
	FString Caliber;

	SAmmoRow () noexcept { OnAmmoRowConstructed(); }
	SAmmoRow (const SAmmoRow&) = default;
	SAmmoRow (SAmmoRow&&) noexcept = default;
	SAmmoRow& operator= (const SAmmoRow&) = default;
	SAmmoRow& operator= (SAmmoRow&&) noexcept = default;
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


struct SWeapon
{
	FRT_TEST_WEAPON_MEMBERS(10)
};


struct SWeaponDefault
{
	FRT_TEST_WEAPON_MEMBERS(11)
};


struct SBlaster
{
	FRT_TEST_WEAPON_MEMBERS(10)
};


struct SWeaponField
{
	FRT_TEST_WEAPON_MEMBERS(10) int32 Weight = 5;
};


struct SWeaponRules
{
	FRT_TEST_WEAPON_MEMBERS(10)
};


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


struct SKit
{
	assets::TSoftAssetRef<SGadget> Emblem;
	TArray<assets::TSoftAssetRef<SKit>> Parts;
	assets::TSoftAssetRef<SWeapon> Weapon;
};


struct SInserted
{
	int32 Value = 1;
};


// What Test.Named's destructor counts into: every destruction of an instance (a payload, a default instance, a copy).
inline SDestroyCounter NamedDestroyed;


// TestGame.TallyData (module ABI 10): the document type of the game asset type TestGame.Tally - a .frt document of it is
// an asset of that type, built by the game builder Test.Tally and loaded by the module's own IAssetType.
struct STallyData
{
	int32 Count = 0;
};


struct SNamed
{
	FString DisplayName;

	SNamed () = default;
	SNamed (const SNamed&) = default;
	SNamed& operator= (const SNamed&) = default;
	~SNamed () { NamedDestroyed.Destroyed.fetch_add(1, std::memory_order_acq_rel); }
};


template <typename TWeapon>
float ComputeDps (const TWeapon& Weapon)
{
	return static_cast<float>(Weapon.Damage) * Weapon.RoundsPerMinute / 60.f;
}

// The first few of a process take longer than the slice a frame gives such steps, so that of several kits all but the first
// still wait when a scan is done; the others take no time, for the tests with thousands of kits.
int32 CountParts (const SKit& Kit)
{
	static std::atomic<uint32> counted { 0u };
	if (counted.fetch_add(1u, std::memory_order_relaxed) < 8u)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return static_cast<int32>(Kit.Parts.Count());
}

bool UpgradeWeaponV1 (reflect::SUpgradeContext& /*Context*/, reflect::SDataNodeRef /*Weapon*/)
{
	return true;
}
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::test_game::types::EDamage,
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
FRT_DECLARE_TYPE(frt::test_game::types::SKit, "TestGame.Kit");
FRT_DECLARE_TYPE(frt::test_game::types::SInserted, "TestGame.Inserted");
FRT_DECLARE_TYPE(frt::test_game::types::SNamed, "Test.Named");
FRT_DECLARE_TYPE(frt::test_game::types::STallyData, "TestGame.TallyData");

FRT_REFLECT_STRUCT(frt::test_game::types::SAmmoRow, meta::TableRow, meta::CookRowTags)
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

FRT_REFLECT_STRUCT(
	frt::test_game::types::SWeapon,
	meta::Primary("Weapon"),
	meta::Version(2),
	meta::Upgrade(1, &frt::test_game::types::UpgradeWeaponV1),
	meta::ComputedTag<&frt::test_game::types::ComputeDps<frt::test_game::types::SWeapon>>("DPS"))
	FRT_TEST_WEAPON_FIELDS
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test_game::types::SWeaponDefault,
	meta::Primary("Weapon"),
	meta::Version(2),
	meta::Upgrade(1, &frt::test_game::types::UpgradeWeaponV1),
	meta::ComputedTag<&frt::test_game::types::ComputeDps<frt::test_game::types::SWeaponDefault>>("DPS"))
	FRT_TEST_WEAPON_FIELDS
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test_game::types::SWeaponLayout,
	meta::Primary("Weapon"),
	meta::Version(2),
	meta::Upgrade(1, &frt::test_game::types::UpgradeWeaponV1),
	meta::ComputedTag<&frt::test_game::types::ComputeDps<frt::test_game::types::SWeaponLayout>>("DPS"))
	FRT_TRANSIENT(RuntimeCache0)
	FRT_TRANSIENT(RuntimeCache1)
	FRT_TEST_WEAPON_FIELDS
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test_game::types::SWeaponField,
	meta::Primary("Weapon"),
	meta::Version(2),
	meta::Upgrade(1, &frt::test_game::types::UpgradeWeaponV1),
	meta::ComputedTag<&frt::test_game::types::ComputeDps<frt::test_game::types::SWeaponField>>("DPS"))
	FRT_TEST_WEAPON_FIELDS
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test_game::types::SWeaponRules,
	meta::Primary("Weapon"),
	meta::Version(2),
	meta::Upgrade(1, &frt::test_game::types::UpgradeWeaponV1),
	meta::ComputedTag<&frt::test_game::types::ComputeDps<frt::test_game::types::SWeaponRules>>("DPS"))
	FRT_FIELD(Damage, meta::FormerNames("Dmg"), meta::Range(0.0, 11.0))
	FRT_TEST_WEAPON_FIELDS_AFTER_DAMAGE
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	frt::test_game::types::SBlaster,
	meta::Primary("Weapon"),
	meta::Version(2),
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

FRT_REFLECT_STRUCT(
	frt::test_game::types::SKit,
	meta::Primary("Kit"),
	meta::ComputedTag<&frt::test_game::types::CountParts>("PartCount", meta::CookTag))
	FRT_FIELD(Emblem, meta::Bundle("UI"))
	FRT_FIELD(Parts, meta::Bundle("UI"))
	FRT_FIELD(Weapon, meta::Bundle("World"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test_game::types::SInserted, meta::DataAsset)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test_game::types::SNamed, meta::DataAsset)
	FRT_FIELD(DisplayName)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test_game::types::STallyData, meta::DataAsset)
	FRT_FIELD(Count)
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
	else if (Variant == "gone")
	{
		(void)FRT_REGISTER_TYPES(Registrar, SAmmoRow);
	}
	else if (Variant == "bundles")
	{
		(void)FRT_REGISTER_TYPES(Registrar, SWeapon, SAmmoRow, SGadget, SKit);
	}
	else
	{
		(void)FRT_REGISTER_TYPES(Registrar, SWeapon, SAmmoRow, SGadget);
	}
	// Last in every variant: no TypeId of the types above moves because of it.
	(void)FRT_REGISTER_TYPES(Registrar, SNamed);
	// Since module ABI 10, after it: the game asset type's document type (TestGame.Tally, below).
	(void)FRT_REGISTER_TYPES(Registrar, STallyData);
}
}


/**
 * The v9 registrar members' game side (M6 brief, S0 item 9), registered in every variant; C6, V6, H6b, I6b and K6 test
 * against them. Until their owners land, the importer, builder and validator members refuse (counted by CGameModule,
 * never fatal), and in Release the members are null.
 *	- The importer Test.Blob claims ".testblob": its records are frt.Raw (MainType), Analyze records nothing (as Core's Raw
 *	  importer), and GetBuilds asks for the builder Test.Blob for the main asset.
 *	- The builder Test.Blob (facet None) writes Raw's outputs, Header and Data, through WriteRawOutputs with the source's
 *	  bytes reversed, so its records load through Core's CRawType and a test can tell the game builder ran.
 *	- The validator Test.UniqueDisplayName (DATA010 through V6) reports every DisplayName two or more Test.Named records
 *	  share, once, on the first of them in the query's order, naming them all; an empty DisplayName is no name and is
 *	  never reported.
 */
namespace frt::test_game::assets_v9
{
constexpr FStringLiteral BlobExtensions[] = { ".testblob" };


class CBlobImporter final : public assets::IAssetImporter
{
public:
	virtual const assets::SImporterDesc& GetInfo () const noexcept override
	{
		static const assets::SImporterDesc desc {
			BlobImporterName, BlobExtensions,
			assets::SGuid::Parse("526dd503af6a44008c8bdffc782882a2").value_or(assets::SGuid {}),
			assets::EAssetTypeIndex::Raw, {}, true
		};
		return desc;
	}

	virtual bool Analyze (
		const assets::SAnalyzeInput& /*In*/,
		const assets::SResolvedSettings& /*Settings*/,
		assets::SAnalyzeResult& /*Out*/) const override
	{
		return true;
	}

	virtual void GetBuilds (
		const assets::SAnalyzeResult& /*Analysis*/,
		std::vector<assets::SBuildRequest>& Out) const override
	{
		Out.push_back(assets::SBuildRequest { BlobBuilderName, 0u });
	}
};


class CBlobBuilder final : public assets::IAssetBuilder
{
public:
	CBlobBuilder ()
	{
		Info.Name = BlobBuilderName;
		Info.Bucket = BlobBuilderName;
		Info.Version = assets::SGuid::Parse("2573a2c0708b427896be86d4d7f9c57c").value_or(assets::SGuid {});
		Info.Facet = assets::ETargetFacet::None;
	}

	virtual const assets::SAssetBuilderInfo& GetInfo () const override { return Info; }

	virtual void WriteKeySettings (
		const assets::SResolvedSettings& /*Settings*/,
		const assets::STargetView& /*Target*/,
		assets::CKeyWriter& /*Writer*/) const override
	{}

	virtual assets::EBuildResult Build (
		assets::IBuildContext& Context,
		const assets::SResolvedSettings& /*Settings*/,
		assets::SBuildOutputs& Out) const override
	{
		if (Context.IsCancelled())
		{
			return assets::EBuildResult::Cancelled;
		}
		const std::span<const uint8> source = Context.ReadSource();
		const std::vector<uint8> reversed(source.rbegin(), source.rend());
		assets::WriteRawOutputs(reversed, Out);
		return assets::EBuildResult::Ok;
	}

private:
	assets::SAssetBuilderInfo Info;
};


class CUniqueDisplayNameValidator final : public assets::IDataValidator
{
public:
	virtual assets::SDataValidatorInfo GetInfo () const noexcept override
	{
		return assets::SDataValidatorInfo { UniqueDisplayNameValidatorName, NamedTypeName };
	}

	virtual void Validate (
		const assets::SDataValidatorLookup& Lookup,
		assets::SDataValidateContext& Context) const override
	{
		std::vector<assets::SAssetId64> ids;
		if (!Lookup.QueryIds(FString::Format("type:{}", NamedTypeName).View(), ids))
		{
			return;
		}
		// (name, position in the query's order): sorted by name, then position, so each run starts with its first record.
		std::vector<std::pair<FString, uint32>> names;
		for (uint32 i = 0u; i < static_cast<uint32>(ids.size()); ++i)
		{
			reflect::SComputedValue value;
			if (Lookup.GetTagValue(ids[i], "DisplayName", value) && !value.Text.IsEmpty())
			{
				names.emplace_back(std::move(value.Text), i);
			}
		}
		std::sort(names.begin(), names.end(), [] (const auto& A, const auto& B)
		{
			return A.first != B.first ? A.first.View() < B.first.View() : A.second < B.second;
		});
		for (size_t begin = 0u; begin < names.size();)
		{
			size_t end = begin + 1u;
			while (end < names.size() && names[end].first == names[begin].first)
			{
				++end;
			}
			if (end - begin > 1u)
			{
				FString records;
				for (size_t i = begin; i < end; ++i)
				{
					FString path;
					if (!Lookup.GetPath(ids[names[i].second], path))
					{
						path = FString::Format("{:016x}", ids[names[i].second].Value);
					}
					if (i != begin)
					{
						records += ", ";
					}
					records += path;
				}
				Context.Report(
					ESeverity::Error, ids[names[begin].second], "DisplayName",
					FString::Format(
						"DisplayName '{}' is shared by {} {} records: {}", names[begin].first, end - begin,
						NamedTypeName, records).View());
			}
			begin = end;
		}
	}
};


const CBlobImporter BlobImporter;
const CBlobBuilder BlobBuilder;
const CUniqueDisplayNameValidator UniqueDisplayNameValidator;
}


/**
 * Module ABI 10's game asset type (M9a decisions 7, 8), registered in every variant through SGameTypeRegistrar::AssetTypes
 * with its builder: a module-owned registration, released at the module's barrier and bound again by name when the module
 * loads again.
 *	- The asset type TestGame.Tally (CpuData: GetPool() null) names TestGame.TallyData as its document type and Test.Tally as
 *	  its document builder, so a `.frt` document of TestGame.TallyData is a TestGame.Tally asset. Its Decode reads the
 *	  document's `Count:` line from the Header chunk; its Finalize makes the payload, a test_game::STally holding that count
 *	  and the address of the type object that finalized it (an object of this module's image: which load of the module
 *	  loaded it), allocated and freed by this module's code; its placeholders are static objects of the module (Count -1
 *	  while Loading, -2 when Failed).
 *	- The builder Test.Tally (facet None) writes the document's bytes as the Header.
 */
namespace frt::test_game::assets_v10
{
STally LoadingTally { -1, nullptr };
STally FailedTally { -2, nullptr };


class CTallyType final : public assets::IAssetType
{
public:
	CTallyType ()
	{
		Info.Name = TallyAssetTypeName;
		Info.Runtime = this;
		Info.DocumentType = TallyDataTypeName;
		Info.DocumentBuilder = TallyBuilderName;
	}

	virtual const assets::SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual assets::EDecodeResult Decode (const assets::SDecodeInput& In, assets::SDecodeOutput& Out) const override
	{
		if (In.Chunks.empty() || !In.Chunks[0].IsValid())
		{
			Out.ErrorCode = assets::Load001;
			Out.ErrorText = "a TestGame.Tally has no Header chunk";
			return assets::EDecodeResult::Failed;
		}
		const FStringView text(
			static_cast<const char*>(In.Chunks[0].GetData()), static_cast<uint32>(In.Chunks[0].GetSize()));
		for (const FStringView line : text.Lines())
		{
			FStringView rest = line.TrimStartAndEnd();
			if (rest.RemoveFromStart("Count:"))
			{
				if (const std::optional<int32> count = rest.TrimStartAndEnd().TryParse<int32>())
				{
					Out.Values[0] = static_cast<uint32>(*count);
					return assets::EDecodeResult::Ok;
				}
			}
		}
		Out.ErrorCode = assets::Load001;
		Out.ErrorText = "the TestGame.Tally document has no Count";
		return assets::EDecodeResult::Failed;
	}

	virtual assets::EFinalizeResult Finalize (
		assets::SFinalizeContext& /*Ctx*/,
		assets::SDecodeOutput&& In,
		void*& InOutPayload) const override
	{
		InOutPayload = new STally { static_cast<int32>(static_cast<uint32>(In.Values[0])), this };
		return assets::EFinalizeResult::Done;
	}

	virtual void Unload (void* Payload, assets::SUnloadContext& /*Ctx*/) const override
	{
		if (Payload != nullptr && Payload != &LoadingTally && Payload != &FailedTally)
		{
			delete static_cast<STally*>(Payload);
		}
	}

	virtual const void* GetPlaceholder (
		assets::EPlaceholder Kind,
		reflect::TypeId /*Type*/,
		reflect::TypeId /*RowType*/) const override
	{
		return Kind == assets::EPlaceholder::Loading ? &LoadingTally : &FailedTally;
	}

	virtual assets::IResidencyPool* GetPool () const override { return nullptr; }

private:
	assets::SAssetTypeInfo Info;
};


class CTallyBuilder final : public assets::IAssetBuilder
{
public:
	CTallyBuilder ()
	{
		Info.Name = TallyBuilderName;
		Info.Bucket = TallyBuilderName;
		Info.Version = assets::SGuid::Parse("77235099cfe2402cbd19c8a5c06edf09").value_or(assets::SGuid {});
		Info.Facet = assets::ETargetFacet::None;
	}

	virtual const assets::SAssetBuilderInfo& GetInfo () const override { return Info; }

	virtual void WriteKeySettings (
		const assets::SResolvedSettings& /*Settings*/,
		const assets::STargetView& /*Target*/,
		assets::CKeyWriter& /*Writer*/) const override
	{}

	virtual assets::EBuildResult Build (
		assets::IBuildContext& Context,
		const assets::SResolvedSettings& /*Settings*/,
		assets::SBuildOutputs& Out) const override
	{
		if (Context.IsCancelled())
		{
			return assets::EBuildResult::Cancelled;
		}
		const std::span<const uint8> source = Context.ReadSource();
		std::vector<uint8>& header = Out.Add("Header");
		header.assign(source.begin(), source.end());
		return assets::EBuildResult::Ok;
	}

private:
	assets::SAssetBuilderInfo Info;
};


const CTallyType TallyType;
const CTallyBuilder TallyBuilder;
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

	explicit SCountedCapture (SDestroyCounter* InCounter)
		: Counter(InCounter)
	{}

	SCountedCapture (SCountedCapture&& Other) noexcept
		: Counter(Other.Counter)
	{
		Other.Counter = nullptr;
	}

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
		// ABI 9's members, in every variant. A refusal is no failure: until C6 and V6 land these members refuse (CGameModule
		// counts it), and in Release they are null.
		(void)Registrar.Importers.Add(test_game::assets_v9::BlobImporter);
		(void)Registrar.Builders.Add(test_game::assets_v9::BlobBuilder);
		(void)Registrar.Validators.Add(test_game::assets_v9::UniqueDisplayNameValidator);
		// ABI 10's game asset type and its builder, in every variant (a refusal is counted by CGameModule, never fatal).
		(void)Registrar.AssetTypes.Add(test_game::assets_v10::TallyType);
		(void)Registrar.Builders.Add(test_game::assets_v10::TallyBuilder);
	}

	virtual void BuildWorld (const SGameContext& /*Context*/) override {}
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
	*static_cast<assets::FBuildStepFunction*>(OutStep) =
		assets::FBuildStepFunction([Gate] (assets::CBuildStepContext& /*Context*/)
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

extern "C" __declspec(dllexport) SDestroyCounter* FrtTestGame_GetPayloadCounters ()
{
	return &test_game::types::NamedDestroyed;
}


// ---- M6 piece K6: the asset stage's tests (Core-Test/Engine/AssetStageTest.cpp) ----


namespace
{
std::atomic<uint32> RowConstructions = 0u;
std::atomic<SModuleGate*> RowGate = nullptr;
std::atomic<uint64> RowGateOwner = 0u;

// A Core-type asset (frt.Raw) a static of the module holds: released when the module unloads, by its static destructors
// (DLL_PROCESS_DETACH), so after the barrier's phases ran.
assets::TAssetPtr<test_game::types::SRawTarget> HeldRaw;
}


void test_game::types::OnAmmoRowConstructed () noexcept
{
	RowConstructions.fetch_add(1u, std::memory_order_acq_rel);
	if (platform::GetCurrentThreadId() == RowGateOwner.load(std::memory_order_acquire))
	{
		return;   // the arming thread (the main thread: default instances, Finalize) never waits
	}
	if (SModuleGate* gate = RowGate.exchange(nullptr, std::memory_order_acq_rel))
	{
		WaitAtGate(*gate);
		gate->Returned.fetch_add(1, std::memory_order_acq_rel);
	}
}

extern "C" __declspec(dllexport) void FrtTestGame_ArmRowGate (SModuleGate* Gate, uint64 OwnerThreadId)
{
	RowGateOwner.store(OwnerThreadId, std::memory_order_release);
	RowGate.store(Gate, std::memory_order_release);
}

extern "C" __declspec(dllexport) uint32 FrtTestGame_GetRowConstructions ()
{
	return RowConstructions.load(std::memory_order_acquire);
}

extern "C" __declspec(dllexport) bool FrtTestGame_HoldRaw (const assets::HAsset* Slot)
{
	HeldRaw = assets::TAssetPtr<test_game::types::SRawTarget>::FromSlot(*Slot);
	return HeldRaw.IsValid();
}
