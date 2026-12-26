#pragma once

// Types and helpers the walker, merge, upgrade and document tests share (Core-Test/Reflect/TreeWalkersTest.cpp,
// UpgradeTest.cpp, DocumentIOTest.cpp): a struct with a field of every kind M5 reads and writes, a table row, a data
// asset target, a component, and fakes of what M6 provides (the reference text of typed references, the cook sink).
// The descriptors are defined once, in TreeWalkersTest.cpp.

#include <optional>
#include <utility>
#include <vector>

#include "Assets/AssetRef.h"
#include "Containers/Array.h"
#include "Containers/StringMap.h"
#include "Graphics/SColor.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"
#include "ScopedTestTypes.h"


namespace walktest
{
using namespace frt;

enum class EDamage : uint8
{
	Kinetic,
	Fire,
	Shock
};

enum class EModes : uint16
{
	None = 0,
	Single = 1u << 0u,
	Burst = 1u << 1u,
	Auto = 1u << 2u
};
FRT_DECLARE_FLAG_ENUM(EModes)
inline constexpr EModes BurstAndAuto = static_cast<EModes>(6u);   // flag enums have no operator| (Enum.h: SFlags)


struct STarget
{
	int32 Value = 0;
};


struct SRow
{
	int32 Damage = 10;
	float Penetration = 0.f;
	FString Caliber;
};


struct SRecoil
{
	float Pitch = 1.f;
	float Yaw = 2.f;
};


struct SFireMode
{
	FString Name;
	float Rate = 600.f;
	int32 Burst = 0;
};


struct SHealth
{
	float Current = 100.f;
	float Max = 100.f;
};


struct SLoadout
{
	FString DisplayName;
	float Damage = 10.f;
	double Precise = 0.5;
	int8 Small = -3;
	uint64 Big = 0u;
	bool bAuto = false;
	EDamage DamageType = EDamage::Kinetic;
	EModes Modes = EModes::Single;
	SRecoil Recoil;
	SRecoil Sway;
	TArray<int32> Ammo;
	TArray<SFireMode> FireModes;
	TStringMap<int32> Counts;
	std::optional<int32> Charge;
	assets::TAssetRef<STarget> Muzzle;
	assets::TSoftAssetRef<STarget> Icon;
	assets::TSoftRowRef<SRow> AmmoRow;
	SColor Tint;
	int32 MagazineSize = 30;
	FString Notes;
	SHealth Health;
	TStringMap<SHealth> Parts;
};


inline constexpr const char* TargetGuid = "2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50";
inline constexpr const char* TableGuid = "1b2c3d4e5f604182a3b4c5d6e7f80912";
inline constexpr const char* IconGuid = "5a6b7c8d9e0f41a2b3c4d5e6f7a8b9c0";
}


FRT_DECLARE_ENUM_REFLECTION(
	walktest::EDamage,
	FRT_ENUM_ENTRY(walktest::EDamage, Kinetic),
	FRT_ENUM_ENTRY(walktest::EDamage, Fire),
	FRT_ENUM_ENTRY(walktest::EDamage, Shock));
FRT_DECLARE_TYPE(walktest::EDamage, "WalkTest.Damage");

FRT_DECLARE_ENUM_REFLECTION(
	walktest::EModes,
	FRT_ENUM_ENTRY(walktest::EModes, Single),
	FRT_ENUM_ENTRY(walktest::EModes, Burst),
	FRT_ENUM_ENTRY(walktest::EModes, Auto));
FRT_DECLARE_TYPE(walktest::EModes, "WalkTest.Modes");

FRT_DECLARE_TYPE(walktest::STarget, "WalkTest.Target");
FRT_DECLARE_TYPE(walktest::SRow, "WalkTest.Row");
FRT_DECLARE_TYPE(walktest::SRecoil, "WalkTest.Recoil");
FRT_DECLARE_TYPE(walktest::SFireMode, "WalkTest.FireMode");
FRT_DECLARE_TYPE(walktest::SHealth, "WalkTest.Health");
FRT_DECLARE_TYPE(walktest::SLoadout, "WalkTest.Loadout");


namespace walktest
{
inline assets::SGuid MakeGuid (const char* Text)
{
	return assets::SGuid::Parse(Text).value_or(assets::SGuid {});
}

inline assets::SArchiveRef TargetRef ()
{
	return assets::SArchiveRef::MakeAsset(MakeGuid(TargetGuid), "/Project/Data/Target.frt");
}

inline assets::SArchiveRef RowRef (FStringView Key)
{
	return assets::SArchiveRef::MakeRow(MakeGuid(TableGuid), Key, "/Project/Data/Ammo.frt");
}

inline assets::SAssetId64 TargetId ()
{
	return assets::MakeAssetId64(TargetRef().Id);
}

inline assets::SRowKey RowKeyOf (FStringView Key)
{
	const assets::SArchiveRef ref = RowRef(Key);
	return assets::SRowKey { assets::MakeAssetId64(assets::SAssetId { ref.Id.Guid, 0u }), ref.Id.SubId };
}

inline assets::SArchiveRef IconRef ()
{
	return assets::SArchiveRef::MakeAsset(MakeGuid(IconGuid), "/Project/UI/Icon.frt");
}

inline assets::SAssetId64 IconId ()
{
	return assets::MakeAssetId64(IconRef().Id);
}


// A hard and a soft reference, null in C++ (M6 decision 7: no C++ default holds a reference; KitDefaults sets them).
struct SGear
{
	assets::TAssetRef<STarget> Hard;
	assets::TSoftAssetRef<STarget> Soft;
};


// A table row whose containers and optional have C++ defaults that are not empty: the C++ defaults layer of the merge
// (keyed arrays and string maps merge with their default entries per key) and the null rule. Its references are null in
// C++ (M6 decision 7); the table's `Defaults:` layer (KitDefaults) gives them, so the null rule over a referenced lower
// layer is tested there. Core-Test/Reflect/ReferenceDefaultsTest.cpp keeps the old non-null C++ defaults as the refusal's
// cases.
struct SKit
{
	TStringMap<int32> Resist { { FString("Fire"), 10 } };
	TArray<SFireMode> Modes { SFireMode { "Single", 300.f, 0 }, SFireMode { "Auto", 900.f, 0 } };
	std::optional<int32> Charge = 5;
	assets::TSoftAssetRef<STarget> Icon;
	TStringMap<assets::TSoftAssetRef<STarget>> Icons;
	SGear Gear;
};


// A struct that reaches itself (EmitDocument at any depth).
struct STreeNode
{
	FString Name;
	float Weight = 1.f;
	SColor Tint;
	TArray<STreeNode> Children;
};
}


FRT_DECLARE_TYPE(walktest::SGear, "WalkTest.Gear");
FRT_DECLARE_TYPE(walktest::SKit, "WalkTest.Kit");
FRT_DECLARE_TYPE(walktest::STreeNode, "WalkTest.TreeNode");


namespace walktest
{
// The table's `Defaults:` of WalkTest.Kit rows: the references the old C++ defaults held (Icon, Icons.Fire, Gear's two),
// now where references live. ReadEffective(Kit, { KitDefaults, row }) is what the C++ defaults alone used to give.
inline FString KitDefaults ()
{
	return FString::Format(
		"Icon: {{ $asset: {0}, path: /Project/Data/Target.frt }}\n"
		"Icons: {{ Fire: {{ $asset: {1}, path: /Project/UI/Icon.frt }} }}\n"
		"Gear: {{ Hard: {{ $asset: {0}, path: /Project/Data/Target.frt }}, Soft: {{ $asset: {1}, path: /Project/UI/Icon.frt }} }}\n",
		TargetGuid, IconGuid);
}
}


namespace walktest
{
// The walker test types in the process-wide registry for a scope (after FRT_TEST_MEMORY_POOL: TArray fields).
struct SWalkTypes
{
	test::CScopedTestTypes Types {
		test::TypeDescOf<SLoadout>(), test::TypeDescOf<SRow>(), test::TypeDescOf<STarget>(), test::TypeDescOf<SKit>(),
		test::TypeDescOf<STreeNode>()
	};
	reflect::TypeId Loadout = test::CScopedTestTypes::Find<SLoadout>();
	reflect::TypeId Row = test::CScopedTestTypes::Find<SRow>();
	reflect::TypeId Target = test::CScopedTestTypes::Find<STarget>();
	reflect::TypeId Health = test::CScopedTestTypes::Find<SHealth>();
	reflect::TypeId Recoil = test::CScopedTestTypes::Find<SRecoil>();
	reflect::TypeId Kit = test::CScopedTestTypes::Find<SKit>();
	reflect::TypeId TreeNode = test::CScopedTestTypes::Find<STreeNode>();
};


// The text of typed references, as M6's registry-backed one will give it.
class CFakeReferences final : public reflect::IReferenceText
{
public:
	void AddAsset (const assets::SArchiveRef& Ref) { Assets.emplace_back(assets::MakeAssetId64(Ref.Id), Ref); }

	void AddRow (const assets::SArchiveRef& Ref)
	{
		Rows.emplace_back(
			assets::SRowKey { assets::MakeAssetId64(assets::SAssetId { Ref.Id.Guid, 0u }), Ref.Id.SubId }, Ref);
	}

	virtual bool AssetToText (assets::SAssetId64 Id, assets::SArchiveRef& Out) const override
	{
		for (const auto& [id, ref] : Assets)
		{
			if (id == Id)
			{
				Out = ref;
				return true;
			}
		}
		return false;
	}

	virtual bool RowToText (const assets::SRowKey& Row, assets::SArchiveRef& Out) const override
	{
		for (const auto& [key, ref] : Rows)
		{
			if (key == Row)
			{
				Out = ref;
				return true;
			}
		}
		return false;
	}

private:
	std::vector<std::pair<assets::SAssetId64, assets::SArchiveRef>> Assets;
	std::vector<std::pair<assets::SRowKey, assets::SArchiveRef>> Rows;
};


// M6's builder's side of tree -> cooked, recorded: every import with its flags, an import table in first-seen order,
// the bulk blocks.
struct SRecordingSink final : reflect::SCookSink
{
	std::vector<std::pair<assets::SAssetId64, assets::EDepFlags>> Calls;
	std::vector<assets::SAssetId64> Imports;
	uint32 BulkBegins = 0u;
	uint32 BulkEnds = 0u;
	uint32 LastBulkCount = 0u;

	virtual uint32 ImportIndex (assets::SAssetId64 Target, assets::EDepFlags Flags) override
	{
		Calls.emplace_back(Target, Flags);
		for (uint32 i = 0u; i < Imports.size(); ++i)
		{
			if (Imports[i] == Target)
			{
				return i;
			}
		}
		Imports.push_back(Target);
		return static_cast<uint32>(Imports.size() - 1u);
	}

	virtual void BeginBulk (uint32 Count) override
	{
		++BulkBegins;
		LastBulkCount = Count;
	}

	virtual void EndBulk () override { ++BulkEnds; }
};


inline reflect::CDataTree Parse (FStringView Text)
{
	reflect::CDataTree tree;
	SDiagnostic error;
	if (!reflect::ParseYaml(Text, tree, &error))
	{
		ADD_FAILURE() << "YAML: " << error.Message.CStr() << " at " << error.Line << ":" << error.Column;
	}
	return tree;
}

// A typed value's identity for comparisons: its dev-variant cooked bytes, references as their 64-bit ids (two values
// with the same bytes are equal field by field, containers included).
inline std::vector<uint8> Fingerprint (reflect::TypeId Type, const void* Value)
{
	struct SIdSink
	{
		static uint32 Import (void* /*User*/, assets::SAssetId64 Target, assets::EDepFlags /*Flags*/)
		{
			return static_cast<uint32>(Target.Value ^ (Target.Value >> 32u));
		}
	};
	std::vector<uint8> bytes;
	const reflect::cooked::SReferenceSink sink { nullptr, &SIdSink::Import };
	EXPECT_TRUE(reflect::cooked::WriteValue(
		reflect::CTypeRegistry::Get(), Type, Value, reflect::cooked::EVariant::Dev, sink, bytes));
	return bytes;
}

// What two trees say, nulls counting as absent (MakeOverrides' round trip: a tombstone leaves no key behind).
inline bool SameIgnoringNulls (frt::reflect::HDataNode A, frt::reflect::HDataNode B)
{
	using namespace frt::reflect;
	const bool bANull = !A.IsValid() || A.IsNull();
	const bool bBNull = !B.IsValid() || B.IsNull();
	if (bANull || bBNull)
	{
		return bANull && bBNull;
	}
	if (A.GetKind() != B.GetKind())
	{
		return false;
	}
	if (A.IsMap())
	{
		for (const auto& [a, b] : { std::pair { A, B }, std::pair { B, A } })
		{
			for (uint32 i = 0u; i < a.GetCount(); ++i)
			{
				if (!SameIgnoringNulls(a.GetValue(i), b.FindChild(a.GetKey(i))))
				{
					return false;
				}
			}
		}
		return true;
	}
	if (A.IsSequence())
	{
		if (A.GetCount() != B.GetCount())
		{
			return false;
		}
		for (uint32 i = 0u; i < A.GetCount(); ++i)
		{
			if (!SameIgnoringNulls(A.GetValue(i), B.GetValue(i)))
			{
				return false;
			}
		}
		return true;
	}
	return A.GetText() == B.GetText();
}
}
