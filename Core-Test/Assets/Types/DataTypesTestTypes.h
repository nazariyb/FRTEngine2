#pragma once

// The reflected types and helpers of the data builder and data type tests (M6 piece H6): Core-Test/Assets/Builders/
// {DataAssetBuilderTest,DataTableBuilderTest,MaterialBuilderTest}.cpp and Core-Test/Assets/Types/*. Registered per test through
// test::CScopedTestTypes in every configuration; the descriptors are defined once, in DataTypesTestTypes.cpp.
//
//	- H6Test.Target: a data asset other assets reference.
//	- H6Test.PodRow: a POD row type (numbers, bool, enums, a nested POD struct; padding between bRare and Damage) whose
//	  tables load in place; four meta::RuntimeIndex fields (a signed int, a float, an unsigned enum, a signed enum).
//	- H6Test.GearRow: a row type no worker may construct (TArray), with every reference kind, an optional, an EditorOnly
//	  field and two RuntimeIndex fields (a string and an int), whose rows Finalize constructs across Continue steps.
//	- H6Test.LabelRow: a row type a worker can construct (strings and ints, no reference) that is no POD; H6Test.CountedRow,
//	  the same shape with instances that count themselves (GetLiveCountedRows).
//	- H6Test.Weapon: a data asset no worker may construct, at Version 3 with two upgraders (v1 Dmg -> v2 DamageBase -> v3
//	  Damage = 2 x DamageBase): a nested struct, a keyed array, a string map, an optional, every reference kind, an
//	  EditorOnly field.
//	- H6Test.Simple: a data asset a worker can construct (no TArray, no reference), whose golden bytes are pinned; and
//	  SSimpleNine, the same name with another C++ default of Value.
//	- H6Test.Probe and H6Test.HeavyProbe: data assets a worker can and cannot construct whose constructors record their
//	  thread (GetProbeThread).

#include <atomic>
#include <cstdio>
#include <functional>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "Assets/AssetId.h"
#include "Assets/AssetRef.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Containers/Array.h"
#include "Containers/StringMap.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"
#include "Reflect/ScopedTestTypes.h"


namespace frt::test::datatypes
{
enum class EGrade : uint8
{
	Common,
	Rare,
	Epic
};

enum class EBias : int16
{
	Low = -1,
	Mid = 0,
	High = 1
};


struct STarget
{
	int32 Value = 0;
};


struct SVec2
{
	float X = 0.f;
	float Y = 0.f;
};


struct SPodRow
{
	bool bRare = false;
	int32 Damage = 10;
	float Weight = 1.5f;
	EGrade Grade = EGrade::Common;
	uint16 Tier = 1u;
	SVec2 Offset;
	EBias Bias = EBias::Mid;
};


struct SGearRow
{
	FString Name;
	int32 Count = 1;
	TArray<int32> Parts;
	assets::TAssetRef<STarget> Target;
	assets::TSoftAssetRef<STarget> Soft;
	assets::TRowRef<SPodRow> Link;
	assets::TSoftRowRef<SPodRow> SoftLink;
	std::optional<int32> Charge;
	FString Notes;
};


struct SLabelRow
{
	FString Label;
	int32 Order = 0;
};


// The H6Test.CountedRow instances alive: constructed (or copied) and not yet destroyed.
[[nodiscard]] std::atomic<int64>& GetLiveCountedRows () noexcept;


// SLabelRow's shape (a worker can construct it: a string and an int, no reference) with instances that count themselves.
struct SCountedRow
{
	FString Label;
	int32 Order = 0;
	SCountedRow () noexcept { GetLiveCountedRows().fetch_add(1); }

	SCountedRow (const SCountedRow& Other)
		: Label(Other.Label)
		, Order(Other.Order)
	{
		GetLiveCountedRows().fetch_add(1);
	}

	SCountedRow& operator= (const SCountedRow&) = default;
	~SCountedRow () { GetLiveCountedRows().fetch_sub(1); }
};


struct SMode
{
	FString Name;
	int32 Rate = 600;
};


struct SStats
{
	int32 Health = 100;
	float Armor = 0.5f;
};


struct SWeapon
{
	FString DisplayName;
	float Damage = 10.f;
	SVec2 Recoil;
	SStats Stats;
	TArray<SMode> Modes;
	TStringMap<int32> Counts;
	std::optional<int32> Charge;
	assets::TAssetRef<STarget> Muzzle;
	assets::TSoftAssetRef<STarget> Icon;
	assets::TRowRef<SPodRow> Ammo;
	assets::TSoftRowRef<SPodRow> SoftAmmo;
	FString Notes;
};


struct SSimple
{
	int32 Value = 7;
	FString Text;
	float Scale = 1.f;
};


// H6Test.Simple again with another C++ default of Value (registered in a scope of its own, after SSimple's was released).
struct SSimpleNine
{
	int32 Value = 9;
	FString Text;
	float Scale = 1.f;
};


// The thread the last H6Test.Probe or H6Test.HeavyProbe was constructed on (std::hash of its id).
[[nodiscard]] std::atomic<uint64>& GetProbeThread () noexcept;

[[nodiscard]] inline uint64 HashThisThread () noexcept
{
	return static_cast<uint64>(std::hash<std::thread::id> {}(std::this_thread::get_id()));
}


// A data asset a worker can construct, and one it cannot (TArray), whose constructors record their thread.
struct SProbe
{
	int32 Value = 0;
	SProbe () noexcept { GetProbeThread().store(HashThisThread()); }
};


struct SHeavyProbe
{
	TArray<int32> Values;
	SHeavyProbe () noexcept { GetProbeThread().store(HashThisThread()); }
};
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::test::datatypes::EGrade,
	FRT_ENUM_ENTRY(frt::test::datatypes::EGrade, Common),
	FRT_ENUM_ENTRY(frt::test::datatypes::EGrade, Rare),
	FRT_ENUM_ENTRY(frt::test::datatypes::EGrade, Epic));
FRT_DECLARE_TYPE(frt::test::datatypes::EGrade, "H6Test.Grade");
FRT_DECLARE_ENUM_REFLECTION(
	frt::test::datatypes::EBias,
	FRT_ENUM_ENTRY(frt::test::datatypes::EBias, Low),
	FRT_ENUM_ENTRY(frt::test::datatypes::EBias, Mid),
	FRT_ENUM_ENTRY(frt::test::datatypes::EBias, High));
FRT_DECLARE_TYPE(frt::test::datatypes::EBias, "H6Test.Bias");
FRT_DECLARE_TYPE(frt::test::datatypes::STarget, "H6Test.Target");
FRT_DECLARE_TYPE(frt::test::datatypes::SVec2, "H6Test.Vec2");
FRT_DECLARE_TYPE(frt::test::datatypes::SPodRow, "H6Test.PodRow");
FRT_DECLARE_TYPE(frt::test::datatypes::SGearRow, "H6Test.GearRow");
FRT_DECLARE_TYPE(frt::test::datatypes::SLabelRow, "H6Test.LabelRow");
FRT_DECLARE_TYPE(frt::test::datatypes::SCountedRow, "H6Test.CountedRow");
FRT_DECLARE_TYPE(frt::test::datatypes::SMode, "H6Test.Mode");
FRT_DECLARE_TYPE(frt::test::datatypes::SStats, "H6Test.Stats");
FRT_DECLARE_TYPE(frt::test::datatypes::SWeapon, "H6Test.Weapon");
FRT_DECLARE_TYPE(frt::test::datatypes::SSimple, "H6Test.Simple");
FRT_DECLARE_TYPE(frt::test::datatypes::SSimpleNine, "H6Test.Simple");
FRT_DECLARE_TYPE(frt::test::datatypes::SProbe, "H6Test.Probe");
FRT_DECLARE_TYPE(frt::test::datatypes::SHeavyProbe, "H6Test.HeavyProbe");


namespace frt::test::datatypes
{
inline constexpr const char* TargetGuid = "6a1c0e5b2d7f4e3a9b8c7d6e5f4a3b21";
inline constexpr const char* TableGuid = "7b2d1f6c3e804f4bac9d8e7f6a5b4c32";
inline constexpr const char* SelfGuid = "8c3e2a7d4f914a5cbdae9f8a7b6c5d43";

[[nodiscard]] inline assets::SGuid MakeGuid (const char* Text)
{
	return assets::SGuid::Parse(Text).value_or(assets::SGuid {});
}


// The data types in the process-wide registry for a scope (after FRT_TEST_MEMORY_POOL: TArray fields).
struct STypes
{
	test::CScopedTestTypes Scope {
		test::TypeDescOf<STarget>(), test::TypeDescOf<SPodRow>(), test::TypeDescOf<SGearRow>(),
		test::TypeDescOf<SLabelRow>(), test::TypeDescOf<SCountedRow>(), test::TypeDescOf<SWeapon>(),
		test::TypeDescOf<SSimple>(), test::TypeDescOf<SProbe>(), test::TypeDescOf<SHeavyProbe>()
	};
	reflect::TypeId Target = test::CScopedTestTypes::Find<STarget>();
	reflect::TypeId PodRow = test::CScopedTestTypes::Find<SPodRow>();
	reflect::TypeId GearRow = test::CScopedTestTypes::Find<SGearRow>();
	reflect::TypeId LabelRow = test::CScopedTestTypes::Find<SLabelRow>();
	reflect::TypeId CountedRow = test::CScopedTestTypes::Find<SCountedRow>();
	reflect::TypeId Weapon = test::CScopedTestTypes::Find<SWeapon>();
	reflect::TypeId Simple = test::CScopedTestTypes::Find<SSimple>();
	reflect::TypeId Probe = test::CScopedTestTypes::Find<SProbe>();
	reflect::TypeId HeavyProbe = test::CScopedTestTypes::Find<SHeavyProbe>();
};


/**
 * A build step's context for a builder driven directly: the source, the asset, the types GetType records, the text-form
 * references ResolvePath knows, the files ReadInputFile reads, the upstream outputs GetUpstream serves (a material's
 * `base:`, M7 piece B7), and what the builder reported, referenced and asked for.
 */
class CFakeBuildContext final : public assets::IBuildContext
{
public:
	CFakeBuildContext (
		FStringView InSource,
		FStringView MountPath,
		const assets::SGuid& Guid,
		reflect::TypeId Type,
		reflect::TypeId RowType = reflect::InvalidTypeId)
		: Source(
			reinterpret_cast<const uint8*>(InSource.GetData()),
			reinterpret_cast<const uint8*>(InSource.GetData()) + InSource.Len())
		, Path(MountPath)
	{
		Asset.Id = assets::SAssetId { Guid, 0u };
		Asset.Id64 = assets::MakeAssetId64(Asset.Id);
		Asset.MountPath = Path.View();
		Asset.Type = Type;
		Asset.RowType = RowType;
	}

	virtual std::span<const uint8> ReadSource () override
	{
		++SourceReads;
		return Source;
	}

	virtual assets::EInputResult ReadInputFile (FStringView MountPath, std::vector<uint8>& Out) override
	{
		FilesAsked.emplace_back(MountPath);
		for (const auto& [path, text] : Files)
		{
			if (path.View() == MountPath)
			{
				Out.assign(
					reinterpret_cast<const uint8*>(text.GetData()),
					reinterpret_cast<const uint8*>(text.GetData()) + text.Len());
				return assets::EInputResult::Ok;
			}
		}
		return assets::EInputResult::Missing;
	}

	// Serves Upstreams (the base outputs a Material builder test hands over), each with the answer it gives; Missing for
	// anything else, as the build service answers for an asset no record has.
	virtual assets::EInputResult GetUpstream (
		const assets::SAssetId& Id,
		FStringView Value,
		assets::SBlobView& Out) override
	{
		UpstreamsAsked.emplace_back(Id, FString(Value));
		for (const SUpstream& upstream : Upstreams)
		{
			if (upstream.Id == Id && upstream.Value.View() == Value)
			{
				if (upstream.Result == assets::EInputResult::Ok)
				{
					Out.Bytes = upstream.Bytes;
					Out.Hash = hash::HashContent(upstream.Bytes);
				}
				return upstream.Result;
			}
		}
		return assets::EInputResult::Missing;
	}

	virtual assets::EInputResult GetConfig (FStringView, FStringView, FString&) override
	{
		return assets::EInputResult::Missing;
	}

	virtual reflect::TypeId GetType (FStringView Name) override
	{
		TypesAsked.emplace_back(Name);
		return reflect::CTypeRegistry::Get().Find(Name).Type;
	}

	virtual assets::SAssetId ResolvePath (FStringView MountPath, FStringView Label) override
	{
		PathsAsked.emplace_back(MountPath);
		for (const auto& [text, id] : Paths)
		{
			if (text.View() == MountPath && Label.IsEmpty())
			{
				return id;
			}
		}
		return assets::SAssetId {};
	}

	virtual uint32 AddReference (const assets::SAssetId& Id, assets::EDepFlags Kind, FStringView) override
	{
		References.emplace_back(Id, Kind);
		return static_cast<uint32>(References.size() - 1u);
	}

	virtual bool PeekForValidation (FStringView, std::vector<uint8>&) override { return false; }
	virtual void* AllocScratch (size_t, size_t) override { return nullptr; }
	virtual const assets::STargetView& GetTarget () const override { return Target; }
	virtual void Report (const SDiagnostic& Diagnostic) override { Diagnostics.push_back(Diagnostic); }
	virtual bool IsCancelled () const override { return false; }
	virtual const assets::SBuildAssetInfo& GetAsset () const override { return Asset; }

	// The record's Translate step, when Intermediates gives it one: its values by name.
	virtual assets::EInputResult GetIntermediate (FStringView Value, assets::SBlobView& Out) override
	{
		Out = assets::SBlobView {};
		for (const auto& [name, bytes] : Intermediates.value_or(std::vector<std::pair<FString, std::vector<uint8>>>()))
		{
			if (name.View() == Value)
			{
				IntermediateRead = bytes;   // the view stays valid as long as the context
				Out.Bytes = IntermediateRead;
				Out.Hash = hash::HashContent(IntermediateRead);
				return assets::EInputResult::Ok;
			}
		}
		return assets::EInputResult::Missing;
	}

	// M9a's appended member (AssetBuilder.h): this fake has no SubAssets.Remap.
	virtual bool GetSubAssetRemap (
		FStringView /*Label*/,
		assets::SAssetId& Out,
		assets::EAssetTypeIndex& OutAssetType) override
	{
		Out = assets::SAssetId {};
		OutAssetType = assets::EAssetTypeIndex::Invalid;
		return false;
	}

	// M9c (decision 50): no tool runs here.
	virtual assets::EInputResult RunTool (
		const assets::SToolRequest& /*Request*/,
		assets::SToolResult& /*Out*/) override
	{
		return assets::EInputResult::Missing;
	}

	virtual bool HasTranslate () const override { return Intermediates.has_value(); }

	// The meta's SubAssets.Renamed: Renames, by label.
	virtual void GetSubAssetRenames (std::vector<std::pair<FString, FString>>& Out) override
	{
		++RenamesAsked;
		Out = Renames;
	}

	[[nodiscard]] bool HasCode (uint32 Code) const
	{
		for (const SDiagnostic& diagnostic : Diagnostics)
		{
			if (diagnostic.Code == Code)
			{
				return true;
			}
		}
		return false;
	}

	[[nodiscard]] FString Describe () const
	{
		FString text;
		for (const SDiagnostic& diagnostic : Diagnostics)
		{
			text.AppendFormat("[{} {}] {}\n", diagnostic.FieldPath, diagnostic.Code, diagnostic.Message);
		}
		return text;
	}

	std::vector<uint8> Source;
	FString Path;
	assets::SBuildAssetInfo Asset;
	assets::STargetView Target;
	std::vector<std::pair<FString, assets::SAssetId>> Paths;
	std::vector<std::pair<FString, FString>> Files;                                     // what ReadInputFile reads, by mount path (a file beside the source)
	std::optional<std::vector<std::pair<FString, std::vector<uint8>>>> Intermediates;   // set: the record has a Translate step
	std::vector<uint8> IntermediateRead;
	std::vector<std::pair<FString, FString>> Renames;   // label -> the older label whose id it keeps
	uint32 RenamesAsked = 0u;


	// An upstream's output value, by asset and value name, and what GetUpstream answers for it (NotReady: the build service's
	// answer before the upstream's step built; Ok: Bytes, with their content hash).
	struct SUpstream
	{
		assets::SAssetId Id;
		FString Value;
		std::vector<uint8> Bytes;
		assets::EInputResult Result = assets::EInputResult::Ok;
	};


	std::vector<SUpstream> Upstreams;
	std::vector<std::pair<assets::SAssetId, FString>> UpstreamsAsked;
	std::vector<FString> FilesAsked;
	std::vector<FString> TypesAsked;
	std::vector<FString> PathsAsked;
	std::vector<std::pair<assets::SAssetId, assets::EDepFlags>> References;
	std::vector<SDiagnostic> Diagnostics;
	uint32 SourceReads = 0u;
};


// Runs Builder over Context; the Header value, or nothing (with the result) when it did not build.
[[nodiscard]] inline std::optional<std::vector<uint8>> BuildHeader (
	const assets::IAssetBuilder& Builder,
	CFakeBuildContext& Context,
	const assets::SResolvedSettings& Settings = {},
	assets::EBuildResult* OutResult = nullptr)
{
	assets::SBuildOutputs outputs;
	const assets::EBuildResult result = Builder.Build(Context, Settings, outputs);
	if (OutResult != nullptr)
	{
		*OutResult = result;
	}
	if (result != assets::EBuildResult::Ok || outputs.Values.size() != 1u
		|| outputs.Values[0].Name != FStringView("Header"))
	{
		return std::nullopt;
	}
	return std::move(outputs.Values[0].Bytes);
}

[[nodiscard]] inline reflect::CDataTree ParseText (FStringView Text)
{
	reflect::CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(reflect::ParseYaml(Text, tree, &error)) << error.Message.CStr();
	return tree;
}

// The 64-bit form of a row reference's table, and an asset reference's target, as the test documents write them.
[[nodiscard]] inline assets::SAssetId64 TableId ()
{
	return assets::MakeAssetId64(assets::SAssetId { MakeGuid(TableGuid), 0u });
}

[[nodiscard]] inline assets::SAssetId64 TargetId ()
{
	return assets::MakeAssetId64(assets::SAssetId { MakeGuid(TargetGuid), 0u });
}

[[nodiscard]] inline uint64 RowIdOf (FStringView Key)
{
	FString label("row:");
	label += Key;
	return assets::MakeSubId(label.View());
}
}
