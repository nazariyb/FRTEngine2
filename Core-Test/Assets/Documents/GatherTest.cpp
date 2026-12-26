// GatherFromTree (design §5.5, §6.5, §6.8 layer 1; M5 piece H5): a document's tree gathers into the tags, edges, rows
// and problems its reflected type says - the type's default tag values for what the document leaves out, the effective
// value of every searchable path (nested structs, optionals, `Defaults:` under a row, nulls by the one null rule), an
// edge per reference with its field path, flags and expected type, one sub-entry per table row with its RowId, TYPE003
// for unknown keys at any depth, TYPE004 for `$type` not first, ROW001, DATA001-004 and, on a type a worker may
// construct, computed tags and DATA007; a type no worker may construct leaves its computed tags to the registry's
// main-thread step (TagsPending). A Required reference is DATA001 in every spelling of the empty reference; a value its
// field cannot hold is DATA009, a keyed array that is no map (its cook takes nothing else) among them; the typed gather and the
// schema-free scan register the same rows; every level of an
// inheritance chain is validated on both paths. The C++ defaults are the bottom layer of every tag (an optional the document
// engages takes its payload type's default; a default's reference is null, M6 decision 7: no tag), and the TagSchemaHash
// moves with an element type's default. A nested `$version` is no unknown key and no tag, and the writer keeps it ([G7]).
// A frt.Material document's root `base:` is one Build | Declared edge without Path, no tag and no unknown key; one that is no
// reference map to an asset is DATA009 (M7 decision 14).
#include <gtest/gtest.h>

#include "Assets/Documents/DocumentTestTypes.h"
#include "Reflect/ScopedTestTypes.h"
#include "TestCommon.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetTypes.h"
#include "Assets/Pipeline/DataValidation.h"
#include "Assets/Pipeline/Gather.h"
#include "Assets/Pipeline/Importers/DocumentImporter.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::documents;


namespace gathertest
{
// A data asset whose one field is a Required reference (DATA001 for every spelling of the empty reference).
struct SHolder
{
	assets::TSoftAssetRef<graphics::STexture> Mesh;
};


// A struct whose C++ default holds a multi-value array beside a reference, so its default is walked; the reference is
// null there, as in every C++ default (M6 decision 7: the M5 holder whose constructor set it is
// Core-Test/Reflect/ReferenceDefaultsTest.cpp's refusal case now).
struct SVisual
{
	assets::TSoftAssetRef<graphics::STexture> Mesh;
	TArray<int32> Lods = { 0, 1 };
};


struct SVisualHolder
{
	SVisual Visual;
};


// One element type in two builds whose defaults differ in one field, and the record holding an array of it.
struct SStepA
{
	int32 Rate = 600;
};


struct SStepB
{
	int32 Rate = 700;
};


struct SScheduleA
{
	TArray<SStepA> Steps;
};


struct SScheduleB
{
	TArray<SStepB> Steps;
};


// A row that holds a keyed array.
struct SRackRow
{
	TArray<SFireMode> Modes;
	int32 Level = 2;
};
}


FRT_DECLARE_TYPE(gathertest::SHolder, "GatherTest.Holder");
FRT_DECLARE_TYPE(gathertest::SVisual, "GatherTest.Visual");
FRT_DECLARE_TYPE(gathertest::SVisualHolder, "GatherTest.VisualHolder");
FRT_DECLARE_TYPE(gathertest::SStepA, "GatherTest.Step");
FRT_DECLARE_TYPE(gathertest::SStepB, "GatherTest.Step");
FRT_DECLARE_TYPE(gathertest::SScheduleA, "GatherTest.Schedule");
FRT_DECLARE_TYPE(gathertest::SScheduleB, "GatherTest.Schedule");
FRT_DECLARE_TYPE(gathertest::SRackRow, "GatherTest.RackRow");

FRT_REFLECT_STRUCT(gathertest::SHolder, meta::DataAsset)
	FRT_FIELD(Mesh, meta::Required)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(gathertest::SVisual)
	FRT_FIELD(Mesh)
	FRT_FIELD(Lods)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(gathertest::SVisualHolder, meta::DataAsset)
	FRT_FIELD(Visual)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(gathertest::SStepA)
	FRT_FIELD(Rate)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(gathertest::SStepB)
	FRT_FIELD(Rate)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(gathertest::SScheduleA, meta::DataAsset)
	FRT_FIELD(Steps)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(gathertest::SScheduleB, meta::DataAsset)
	FRT_FIELD(Steps)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(gathertest::SRackRow, meta::TableRow)
	FRT_FIELD(Modes, meta::Keyed("Name"))
	FRT_FIELD(Level)
FRT_REFLECT_END()


namespace
{
SAnalyzeInput MakeInput (FStringView MountPath = "/Project/Data/Карабін.frt")
{
	SAnalyzeInput input;
	input.FileMountPath = FString(MountPath);
	input.SourceFile = FString("Content/Data/Карабін.frt");
	return input;
}

SAnalyzeResult Gather (reflect::TypeId Type, reflect::TypeId RowType, FStringView Yaml)
{
	SAnalyzeResult result;
	reflect::CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(reflect::ParseYaml(Yaml, tree, &error)) << error.Message.CStr();
	GatherFromTree(Type, RowType, tree, MakeInput(), result);
	return result;
}

const STagDecl* FindTag (const std::vector<STagDecl>& Tags, FStringView Key)
{
	for (const STagDecl& tag : Tags)
	{
		if (tag.Key == Key)
		{
			return &tag;
		}
	}
	return nullptr;
}

std::vector<STagValue> FindTags (const std::vector<STagDecl>& Tags, FStringView Key)
{
	std::vector<STagValue> values;
	for (const STagDecl& tag : Tags)
	{
		if (tag.Key == Key)
		{
			values.push_back(tag.Value);
		}
	}
	return values;
}

std::optional<int64> IntTag (const std::vector<STagDecl>& Tags, FStringView Key)
{
	const STagDecl* tag = FindTag(Tags, Key);
	return tag != nullptr ? std::optional<int64>(tag->Value.AsInt64()) : std::nullopt;
}

std::optional<double> DoubleTag (const std::vector<STagDecl>& Tags, FStringView Key)
{
	const STagDecl* tag = FindTag(Tags, Key);
	return tag != nullptr && tag->Value.Type == ETagType::Double
		? std::optional<double>(tag->Value.AsDouble())
		: std::nullopt;
}

std::vector<const SDiagnostic*> WithCode (const SAnalyzeResult& Result, uint32 Code)
{
	std::vector<const SDiagnostic*> found;
	for (const SDiagnostic& diagnostic : Result.Diagnostics)
	{
		if (diagnostic.Code == Code)
		{
			found.push_back(&diagnostic);
		}
	}
	return found;
}

FString DescribeDiagnostics (const SAnalyzeResult& Result)
{
	FString text;
	for (const SDiagnostic& diagnostic : Result.Diagnostics)
	{
		text.AppendFormat(
			"[{:08x} {} {}:{}] {}\n", diagnostic.Code, diagnostic.FieldPath, diagnostic.Line, diagnostic.Column,
			diagnostic.Message);
	}
	return text;
}

const SEdgeDecl* FindEdge (const SAnalyzeResult& Result, FStringView FieldPath)
{
	for (const SEdgeDecl& edge : Result.Edges)
	{
		if (edge.FieldPath == FieldPath)
		{
			return &edge;
		}
	}
	return nullptr;
}

const SSubEntryDecl* FindRow (const SAnalyzeResult& Result, FStringView Key)
{
	for (const SSubEntryDecl& sub : Result.SubEntries)
	{
		if (sub.Label == Key)
		{
			return &sub;
		}
	}
	return nullptr;
}

constexpr FStringLiteral IconGuid = "0a1b2c3d4e5f40718293a4b5c6d7e8f9";
constexpr FStringLiteral UpgradeGuid = "1b2c3d4e5f60718293a4b5c6d7e8f90a";
constexpr FStringLiteral AmmoGuid = "2c3d4e5f60718293a4b5c6d7e8f90a1b";


class CWeaponTypes
{
public:
	test::CScopedTestTypes Types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	reflect::TypeId Weapon = test::CScopedTestTypes::Find<SWeaponData>();
	reflect::TypeId Ammo = test::CScopedTestTypes::Find<SAmmoRow>();
};
}


TEST(GatherTest, ADocumentThatWritesNothingHasItsTypesDefaultTags)
{
	const CWeaponTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const uint32 computes = GetProbe().WeaponComputes.load();
	const SAnalyzeResult result =
		Gather(types.Weapon, reflect::InvalidTypeId, "$type: DocTest.Weapon\nDisplayName: Rifle\n");
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(IntTag(result.Tags, "Damage"), 24);
	EXPECT_EQ(DoubleTag(result.Tags, "Spread"), 1.5);
	ASSERT_NE(FindTag(result.Tags, "Rarity"), nullptr);
	EXPECT_EQ(FindTag(result.Tags, "Rarity")->Value.Type, ETagType::Enum);
	EXPECT_EQ(FindTag(result.Tags, "Rarity")->Value.Bits, static_cast<uint64>(ERarity::Rare));
	ASSERT_NE(FindTag(result.Tags, "DisplayName"), nullptr);
	EXPECT_EQ(FindTag(result.Tags, "DisplayName")->Value, STagValue::FromString("Rifle"));
	EXPECT_EQ(IntTag(result.Tags, "Stats.Health"), 100);
	EXPECT_EQ(DoubleTag(result.Tags, "Stats.Armor"), 0.5);
	EXPECT_EQ(IntTag(result.Tags, "Charge"), 3);
	ASSERT_NE(FindTag(result.Tags, "Automatic"), nullptr);
	EXPECT_FALSE(FindTag(result.Tags, "Automatic")->Value.AsBool());
	EXPECT_EQ(FindTag(result.Tags, "Secret"), nullptr) << "NotSearchable";
	EXPECT_EQ(FindTag(result.Tags, "Tagline"), nullptr) << "an empty default string is no value";
	// DocTest.Weapon is worker-constructible: its computed tag is gathered here, from the temporary instance.
	EXPECT_EQ(IntTag(result.Tags, "DPS"), 48);
	EXPECT_EQ(GetProbe().WeaponComputes.load(), computes + 1u);
	EXPECT_FALSE(result.bComputedTagsDeferred);
	EXPECT_TRUE(result.Edges.empty());
	EXPECT_TRUE(result.SubEntries.empty());
}

TEST(GatherTest, WrittenValuesNestedPathsAndNullsGatherAsTheEffectiveValue)
{
	const CWeaponTypes types;
	const SAnalyzeResult result = Gather(
		types.Weapon, reflect::InvalidTypeId,
		"$type: DocTest.Weapon\n"
		"Damage: 30\n"
		"Spread: 2\n"
		"Rarity: Epic\n"
		"DisplayName: \"Rifle 5.56\"\n"
		"Tagline: Sharp\n"
		"Stats: { Armor: 2.5 }\n"
		"Charge: ~\n"
		"Automatic: true\n"
		"Secret: 9\n");
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(IntTag(result.Tags, "Damage"), 30);
	EXPECT_EQ(DoubleTag(result.Tags, "Spread"), 2.0);
	EXPECT_EQ(FindTag(result.Tags, "Rarity")->Value.Bits, static_cast<uint64>(ERarity::Epic));
	ASSERT_NE(FindTag(result.Tags, "Tagline"), nullptr);
	EXPECT_EQ(FindTag(result.Tags, "Tagline")->Value, STagValue::FromName("Sharp")) << "TagAsName";
	EXPECT_EQ(DoubleTag(result.Tags, "Stats.Armor"), 2.5);
	EXPECT_EQ(IntTag(result.Tags, "Stats.Health"), 100)
		<< "a struct field the document leaves out keeps its C++ default";
	EXPECT_EQ(FindTag(result.Tags, "Charge"), nullptr) << "a null optional is empty, not its default";
	EXPECT_TRUE(FindTag(result.Tags, "Automatic")->Value.AsBool());
	EXPECT_EQ(FindTag(result.Tags, "Secret"), nullptr);
	EXPECT_EQ(IntTag(result.Tags, "DPS"), 60);
}

TEST(GatherTest, ReferencesBecomeEdgesWithTheirFieldPathFlagsAndExpectedType)
{
	const CWeaponTypes types;
	const SAnalyzeResult result = Gather(
		types.Weapon, reflect::InvalidTypeId,
		FString::Format(
			"$type: DocTest.Weapon\n"
			"DisplayName: Rifle\n"
			"Icon: {{ $asset: {}, path: /Project/Textures/Icon.png }}\n"
			"Upgrade: {{ $asset: {} }}\n"
			"Ammo: {{ $asset: {}, row: Rifle556 }}\n",
			IconGuid, UpgradeGuid, AmmoGuid).View());
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	ASSERT_EQ(result.Edges.size(), 3u);

	const SEdgeDecl* icon = FindEdge(result, "Icon");
	ASSERT_NE(icon, nullptr);
	EXPECT_EQ(icon->Target, (SAssetId { *SGuid::Parse(IconGuid), 0u }));
	EXPECT_EQ(icon->TargetPath, "/Project/Textures/Icon.png");
	EXPECT_EQ(icon->Flags, EDepFlags::Hard | EDepFlags::Declared);
	EXPECT_EQ(icon->ExpectedType, reflect::core_types::Get().Texture);
	EXPECT_EQ(icon->FromSub, 0u);
	ASSERT_NE(FindTag(result.Tags, "Icon"), nullptr);
	EXPECT_EQ(FindTag(result.Tags, "Icon")->Value.Type, ETagType::AssetRef);
	EXPECT_EQ(FindTag(result.Tags, "Icon")->Value.Bits, MakeAssetId64(icon->Target).Value);

	const SEdgeDecl* upgrade = FindEdge(result, "Upgrade");
	ASSERT_NE(upgrade, nullptr);
	EXPECT_EQ(upgrade->Flags, EDepFlags::Declared | EDepFlags::Bundle) << "soft, in the Visuals bundle (decision 19)";
	EXPECT_EQ(upgrade->ExpectedType, types.Weapon);

	const SEdgeDecl* ammo = FindEdge(result, "Ammo");
	ASSERT_NE(ammo, nullptr);
	EXPECT_EQ(ammo->Target, (SAssetId { *SGuid::Parse(AmmoGuid), MakeSubId("row:Rifle556") }));
	EXPECT_EQ(ammo->Flags, EDepFlags::Declared | EDepFlags::Row);
	EXPECT_EQ(ammo->ExpectedType, types.Ammo);
	ASSERT_NE(FindTag(result.Tags, "Ammo"), nullptr);
	EXPECT_EQ(FindTag(result.Tags, "Ammo")->Value.Type, ETagType::RowRef);

	// The text forms (decision 7): a mount path, a primary name, a row by name; a row reference must name a row.
	const SAnalyzeResult text = Gather(
		types.Weapon, reflect::InvalidTypeId,
		"$type: DocTest.Weapon\n"
		"DisplayName: Rifle\n"
		"Icon: /Project/Textures/Icon.png\n"
		"Upgrade: \"Weapon:Shotgun\"\n"
		"Ammo: \"DataTable:Ammo#Rifle556\"\n");
	EXPECT_TRUE(text.Diagnostics.empty()) << DescribeDiagnostics(text).CStr();
	ASSERT_NE(FindEdge(text, "Icon"), nullptr);
	EXPECT_EQ(FindEdge(text, "Icon")->TargetPath, "/Project/Textures/Icon.png");
	EXPECT_EQ(FindEdge(text, "Icon")->Flags, EDepFlags::Hard | EDepFlags::Declared | EDepFlags::Path);
	ASSERT_NE(FindEdge(text, "Upgrade"), nullptr);
	EXPECT_EQ(FindEdge(text, "Upgrade")->TargetName, "Weapon:Shotgun");
	ASSERT_NE(FindEdge(text, "Ammo"), nullptr);
	EXPECT_EQ(FindEdge(text, "Ammo")->TargetName, "DataTable:Ammo#Rifle556");
	EXPECT_EQ(FindTag(text.Tags, "Icon"), nullptr) << "no id is known for a reference by text";

	const SAnalyzeResult wrong = Gather(
		types.Weapon, reflect::InvalidTypeId,
		"$type: DocTest.Weapon\nDisplayName: Rifle\nAmmo: \"Weapon:Rifle\"\nIcon: { $asset: 12 }\n");
	EXPECT_EQ(wrong.Edges.size(), 0u);
	EXPECT_EQ(wrong.Diagnostics.size(), 2u) << DescribeDiagnostics(wrong).CStr();
}

TEST(GatherTest, UnknownKeysAreType003AtEveryDepthAndALaterTypeIsType004)
{
	const CWeaponTypes types;
	const SAnalyzeResult result = Gather(
		types.Weapon, reflect::InvalidTypeId,
		"DisplayName: Rifle\n"
		"$type: DocTest.Weapon\n"
		"Bogus: 1\n"
		"Stats: { Health: 5, Mana: 3 }\n"
		"$note: kept\n");
	const std::vector<const SDiagnostic*> type003 = WithCode(result, Type003);
	ASSERT_EQ(type003.size(), 2u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(type003[0]->FieldPath, "Bogus");
	EXPECT_EQ(type003[0]->Line, 3u);
	EXPECT_EQ(type003[0]->Severity, ESeverity::Warning);
	EXPECT_EQ(type003[1]->FieldPath, "Stats.Mana");
	const std::vector<const SDiagnostic*> type004 = WithCode(result, Type004);
	ASSERT_EQ(type004.size(), 1u);
	EXPECT_EQ(type004[0]->Line, 2u);
	EXPECT_EQ(type004[0]->Subject, "/Project/Data/Карабін.frt");
	EXPECT_EQ(type004[0]->File, "Content/Data/Карабін.frt");
	EXPECT_EQ(IntTag(result.Tags, "Stats.Health"), 5) << "the rest is gathered";
	EXPECT_EQ(result.Diagnostics.size(), 3u) << DescribeDiagnostics(result).CStr();
}

// [G7]: GP2 gives each component map its own `$version`, so a nested `$version` is legal in a document at any depth. It
// gathers with no TYPE003 and no other problem, no tag comes from it, the readers skip it (the effective value, and the
// computed tag gathered from it, are as if it were absent), and EmitDocument keeps it as written while it drops
// `$version: 1` only at the document root.
TEST(GatherTest, ANestedVersionKeyIsNoUnknownKeyNoTagAndIsKeptByTheWriter)
{
	FRT_TEST_MEMORY_POOL();   // DocTest.Kit's default constructor fills TArrays
	const CWeaponTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const auto anyVersionTag = [] (const std::vector<STagDecl>& Tags)
	{
		return std::any_of(
			Tags.begin(), Tags.end(), [] (const STagDecl& Tag) { return Tag.Key.View().Contains("$version"); });
	};

	// A struct field one level down, beside a root `$version: 1`.
	const FStringView weaponText =
		"$type: DocTest.Weapon\n"
		"$version: 1\n"
		"DisplayName: Rifle\n"
		"Damage: 30\n"
		"Stats:\n"
		"  $version: 1\n"
		"  Health: 5\n";
	const SAnalyzeResult weapon = Gather(types.Weapon, reflect::InvalidTypeId, weaponText);
	EXPECT_TRUE(WithCode(weapon, Type003).empty()) << DescribeDiagnostics(weapon).CStr();
	EXPECT_TRUE(weapon.Diagnostics.empty()) << DescribeDiagnostics(weapon).CStr();
	EXPECT_EQ(IntTag(weapon.Tags, "Stats.Health"), 5);
	EXPECT_EQ(DoubleTag(weapon.Tags, "Stats.Armor"), 0.5) << "the struct's other field keeps its C++ default";
	EXPECT_EQ(IntTag(weapon.Tags, "DPS"), 60) << "the computed tag reads the effective value past the nested key";
	EXPECT_FALSE(anyVersionTag(weapon.Tags));

	reflect::CDataTree weaponTree;
	ASSERT_TRUE(reflect::ParseYaml(weaponText, weaponTree));
	{
		SWeaponData read;
		reflect::SWalkReport report;
		const reflect::HDataNode layers[] = { weaponTree.GetRoot() };
		EXPECT_TRUE(reflect::ReadEffective(types.Weapon, layers, &read, {}, &report));
		EXPECT_TRUE(report.Diagnostics.empty())
			<< (report.Diagnostics.empty() ? "" : report.Diagnostics[0].Message.CStr());
		EXPECT_EQ(read.Stats.Health, 5);
		EXPECT_EQ(read.Stats.Armor, 0.5f);
		EXPECT_EQ(read.Damage, 30);
	}

	FString emitted;
	SDiagnostic error;
	ASSERT_TRUE(reflect::EmitDocument(weaponTree, types.Weapon, emitted, &error)) << error.Message.CStr();
	reflect::CDataTree emittedTree;
	ASSERT_TRUE(reflect::ParseYaml(emitted.View(), emittedTree)) << emitted.CStr();
	EXPECT_FALSE(emittedTree.GetRoot().FindChild("$version").IsValid()) << "the root's `$version: 1` is dropped:\n"
		<< emitted.CStr();
	const reflect::HDataNode nested = emittedTree.GetRoot().FindChild("Stats").FindChild("$version");
	ASSERT_TRUE(nested.IsValid()) << "the nested `$version: 1` is kept:\n" << emitted.CStr();
	EXPECT_EQ(nested.GetText(), "1");
	EXPECT_EQ(emittedTree.GetRoot().FindChild("Stats").GetKey(0u), "$version") << "`$`-keys lead their map:\n"
		<< emitted.CStr();

	// Two levels down, in a struct that is a string map's value and in a struct, of a type no worker may construct
	// (gathered from the tree and the C++ defaults layer, not an instance). Not covered here: a `$version` written as a
	// TStringMap's own key, which every walker reads as an entry of that name (a string map's keys are its data).
	const test::CScopedTestTypes kitTypes { test::TypeDescOf<SKit>() };
	ASSERT_TRUE(kitTypes.IsRegistered());
	const reflect::TypeId kit = test::CScopedTestTypes::Find<SKit>();
	const FStringView kitText =
		"$type: DocTest.Kit\n"
		"Parts:\n"
		"  Grip:\n"
		"    $version: 2\n"
		"    Wear: 3\n"
		"Main: { $version: 1, Wear: 4 }\n";
	const SAnalyzeResult kitResult = Gather(kit, reflect::InvalidTypeId, kitText);
	EXPECT_TRUE(kitResult.Diagnostics.empty()) << DescribeDiagnostics(kitResult).CStr();
	EXPECT_EQ(IntTag(kitResult.Tags, "Main.Wear"), 4);
	EXPECT_FALSE(anyVersionTag(kitResult.Tags));

	reflect::CDataTree kitTree;
	ASSERT_TRUE(reflect::ParseYaml(kitText, kitTree));
	{
		validation::CTemporaryInstance instance(kit);
		ASSERT_TRUE(instance.IsValid());
		reflect::SWalkReport report;
		const reflect::HDataNode layers[] = { kitTree.GetRoot() };
		EXPECT_TRUE(reflect::ReadEffective(kit, layers, instance.Get(), {}, &report));
		EXPECT_TRUE(report.Diagnostics.empty())
			<< (report.Diagnostics.empty() ? "" : report.Diagnostics[0].Message.CStr());
		const SKit& read = *static_cast<const SKit*>(instance.Get());
		const auto grip = read.Parts.find(FStringView("Grip"));
		ASSERT_NE(grip, read.Parts.end());
		EXPECT_EQ(grip->second.Wear, 3) << "the part's struct reader skips its `$version`";
		EXPECT_EQ(read.Main.Wear, 4);
	}
	FString kitEmitted;
	ASSERT_TRUE(reflect::EmitDocument(kitTree, kit, kitEmitted, &error)) << error.Message.CStr();
	reflect::CDataTree kitEmittedTree;
	ASSERT_TRUE(reflect::ParseYaml(kitEmitted.View(), kitEmittedTree)) << kitEmitted.CStr();
	EXPECT_EQ(kitEmittedTree.GetRoot().FindChild("Parts").FindChild("Grip").FindChild("$version").GetText(), "2")
		<< kitEmitted.CStr();
	EXPECT_EQ(kitEmittedTree.GetRoot().FindChild("Main").FindChild("$version").GetText(), "1") << kitEmitted.CStr();
}

TEST(GatherTest, DeclarativeValidationReportsRequiredRangeAndEnumProblemsWithTheirFieldPaths)
{
	const CWeaponTypes types;
	const SAnalyzeResult absent = Gather(types.Weapon, reflect::InvalidTypeId, "$type: DocTest.Weapon\n");
	ASSERT_EQ(WithCode(absent, Data001).size(), 1u) << DescribeDiagnostics(absent).CStr();
	EXPECT_EQ(WithCode(absent, Data001)[0]->FieldPath, "DisplayName");
	EXPECT_EQ(WithCode(absent, Data001)[0]->Severity, ESeverity::Error);

	const SAnalyzeResult result = Gather(
		types.Weapon, reflect::InvalidTypeId,
		"$type: DocTest.Weapon\n"
		"DisplayName: \"\"\n"
		"Rarity: Mythic\n"
		"Spread: 11\n"
		"Damage: lots\n");
	ASSERT_EQ(WithCode(result, Data001).size(), 1u) << DescribeDiagnostics(result).CStr();
	ASSERT_EQ(WithCode(result, Data004).size(), 1u);
	EXPECT_EQ(WithCode(result, Data004)[0]->FieldPath, "Rarity");
	EXPECT_EQ(WithCode(result, Data004)[0]->Line, 3u);
#if FRT_WITH_EDITOR_DATA
	ASSERT_EQ(WithCode(result, Data002).size(), 1u);
	EXPECT_EQ(WithCode(result, Data002)[0]->FieldPath, "Spread");
#else
	EXPECT_TRUE(WithCode(result, Data002).empty()) << "meta::Range is editor data";
#endif
	// A value its field cannot hold is DATA009 naming the field, at the value; the tag falls back to the default.
	ASSERT_EQ(WithCode(result, Data009).size(), 1u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(WithCode(result, Data009)[0]->FieldPath, "Damage");
	EXPECT_EQ(WithCode(result, Data009)[0]->Line, 5u);
	EXPECT_EQ(WithCode(result, Data009)[0]->Severity, ESeverity::Error);
	EXPECT_TRUE(WithCode(result, 0u).empty()) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(IntTag(result.Tags, "Damage"), 24);
	EXPECT_EQ(FindTag(result.Tags, "Rarity")->Value.Bits, static_cast<uint64>(ERarity::Rare))
		<< "an unknown enumerator gathers the default";

	// The other values a field cannot hold: a struct that is no map, a malformed reference map, a reference text of the
	// wrong form, a number past the field's width; each DATA009 with its field path and position, none code 0.
	const SAnalyzeResult shapes = Gather(
		types.Weapon, reflect::InvalidTypeId,
		"$type: DocTest.Weapon\n"
		"DisplayName: Rifle\n"
		"Stats: 5\n"
		"Icon: { $asset: 12 }\n"
		"Ammo: \"Weapon:Rifle\"\n"
		"Secret: 99999999999\n");
	std::vector<FString> paths;
	for (const SDiagnostic* diagnostic : WithCode(shapes, Data009))
	{
		paths.push_back(diagnostic->FieldPath);
		EXPECT_NE(diagnostic->Line, 0u) << diagnostic->FieldPath.CStr();
	}
	EXPECT_EQ(paths, (std::vector<FString> { "Stats", "Secret", "Icon.$asset", "Ammo" }))
		<< DescribeDiagnostics(shapes).CStr();
	EXPECT_TRUE(WithCode(shapes, 0u).empty()) << DescribeDiagnostics(shapes).CStr();

	// A table's own shapes: Rows that is no map, and a row that is no map of the row type's fields.
	const SAnalyzeResult rows = Gather(
		reflect::core_types::Get().DataTable, types.Ammo,
		"$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nDefaults: 3\nRows:\n  A: 5\n  B: {}\n");
	ASSERT_EQ(WithCode(rows, Data009).size(), 2u) << DescribeDiagnostics(rows).CStr();
	EXPECT_EQ(WithCode(rows, Data009)[0]->FieldPath, "Defaults");
	EXPECT_EQ(WithCode(rows, Data009)[1]->FieldPath, "Rows.A");
	EXPECT_TRUE(WithCode(rows, 0u).empty()) << DescribeDiagnostics(rows).CStr();
}

// A Required reference is empty however the document spells the empty reference: `~`, the null reference map
// `{ $asset: null }` (which readers take as the same value) and no key at all are each DATA001; a set one is not.
TEST(GatherTest, ARequiredReferenceIsData001WhenItIsNullAbsentOrTheNullReferenceMap)
{
	const test::CScopedTestTypes types { test::TypeDescOf<gathertest::SHolder>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId holder = test::CScopedTestTypes::Find<gathertest::SHolder>();
	for (const FStringView text : {
		FStringView("$type: GatherTest.Holder\nMesh: ~\n"),
		FStringView("$type: GatherTest.Holder\nMesh: { $asset: null }\n"), FStringView("$type: GatherTest.Holder\n")
	})
	{
		const SAnalyzeResult result = Gather(holder, reflect::InvalidTypeId, text);
		ASSERT_EQ(WithCode(result, Data001).size(), 1u) << FString(text).CStr() << DescribeDiagnostics(result).CStr();
		EXPECT_EQ(WithCode(result, Data001)[0]->FieldPath, "Mesh") << FString(text).CStr();
		EXPECT_TRUE(result.Edges.empty()) << FString(text).CStr();
	}
	const SAnalyzeResult set = Gather(
		holder, reflect::InvalidTypeId,
		FString::Format("$type: GatherTest.Holder\nMesh: {{ $asset: {} }}\n", IconGuid).View());
	EXPECT_TRUE(set.Diagnostics.empty()) << DescribeDiagnostics(set).CStr();
}

// The typed gatherer and the schema-free scan register the same rows of one table (CTableRowIds' one rule), so a table
// keeps its rows, and the references to them, when its module loads or goes: a row that is neither a map nor null is
// DATA009 and registered by neither.
TEST(GatherTest, TheTypedGatherAndTheSchemaFreeScanRegisterTheSameRows)
{
	const CWeaponTypes types;
	const FStringView text =
		"$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nRows:\n  Five: 5\n  List: [ 1 ]\n  Empty: ~\n  Full: { Damage: 2 }\n";
	const SAnalyzeResult typed = Gather(reflect::core_types::Get().DataTable, types.Ammo, text);
	reflect::CDataTree tree;
	ASSERT_TRUE(reflect::ParseYaml(text, tree));
	SAnalyzeResult schemaFree;
	GatherSchemaFree(tree, MakeInput(), schemaFree);
	const auto labels = [] (const SAnalyzeResult& Result)
	{
		std::vector<FString> found;
		for (const SSubEntryDecl& sub : Result.SubEntries)
		{
			found.push_back(sub.Label);
		}
		return found;
	};
	EXPECT_EQ(labels(typed), (std::vector<FString> { "Empty", "Full" })) << DescribeDiagnostics(typed).CStr();
	EXPECT_EQ(labels(schemaFree), labels(typed)) << DescribeDiagnostics(schemaFree).CStr();
	for (const SAnalyzeResult* result : { &typed, static_cast<const SAnalyzeResult*>(&schemaFree) })
	{
		std::vector<FString> paths;
		for (const SDiagnostic* diagnostic : WithCode(*result, Data009))
		{
			paths.push_back(diagnostic->FieldPath);
		}
		EXPECT_EQ(paths, (std::vector<FString> { "Rows.Five", "Rows.List" })) << DescribeDiagnostics(*result).CStr();
	}
}

TEST(GatherTest, ATableGathersARowPerKeyWithItsRowIdAndDefaultsUnderIt)
{
	const CWeaponTypes types;
	const SAnalyzeResult result = Gather(
		reflect::core_types::Get().DataTable, types.Ammo,
		FString::Format(
			"$type: frt.DataTable\n"
			"$rowType: DocTest.AmmoRow\n"
			"$rowIdMode: Derived\n"
			"Defaults:\n"
			"  Penetration: 0.5\n"
			"  Rarity: Rare\n"
			"Rows:\n"
			"  Rifle556:\n"
			"    Damage: 10\n"
			"    Caliber: \"5.56\"\n"
			"  Pistol9:\n"
			"    $id: $00000000000000ab\n"
			"    $note: pinned\n"
			"    Caliber: 9mm\n"
			"    Rarity: ~\n"
			"  Shotgun:\n"
			"    Caliber: 12ga\n"
			"    Penetration: 1\n"
			"    Tracer: {{ $asset: {} }}\n",
			UpgradeGuid).View());
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	EXPECT_TRUE(result.Tags.empty()) << "a table record has no tags of its own";
	ASSERT_EQ(result.SubEntries.size(), 3u);

	const SSubEntryDecl* rifle = FindRow(result, "Rifle556");
	ASSERT_NE(rifle, nullptr);
	EXPECT_EQ(rifle->SubId, MakeSubId("row:Rifle556"));
	EXPECT_EQ(rifle->Type, types.Ammo);
	EXPECT_EQ(rifle->Flags, ERecordFlags::None);
	EXPECT_EQ(IntTag(rifle->Tags, "Damage"), 10);
	EXPECT_EQ(DoubleTag(rifle->Tags, "Penetration"), 0.5) << "from Defaults";
	EXPECT_EQ(FindTag(rifle->Tags, "Rarity")->Value.Bits, static_cast<uint64>(ERarity::Rare));
	EXPECT_EQ(FindTag(rifle->Tags, "Caliber")->Value, STagValue::FromName("5.56"));

	const SSubEntryDecl* pistol = FindRow(result, "Pistol9");
	ASSERT_NE(pistol, nullptr);
	EXPECT_EQ(pistol->SubId, 0xabu);
	EXPECT_EQ(pistol->Flags, ERecordFlags::PinnedId);
	EXPECT_EQ(IntTag(pistol->Tags, "Damage"), 5) << "the C++ default";
	EXPECT_EQ(FindTag(pistol->Tags, "Rarity")->Value.Bits, static_cast<uint64>(ERarity::Common))
		<< "~ removes what Defaults gave";

	const SSubEntryDecl* shotgun = FindRow(result, "Shotgun");
	ASSERT_NE(shotgun, nullptr);
	EXPECT_EQ(DoubleTag(shotgun->Tags, "Penetration"), 1.0);
	const SEdgeDecl* tracer = FindEdge(result, "Rows.Shotgun.Tracer");
	ASSERT_NE(tracer, nullptr);
	EXPECT_EQ(tracer->FromSub, shotgun->SubId);
	EXPECT_EQ(tracer->ExpectedType, types.Weapon);
}

TEST(GatherTest, RowKeysThatClashAreRow001UniqueValuesAreData003AndARowValidatorIsData007)
{
	const CWeaponTypes types;
	const SAnalyzeResult result = Gather(
		reflect::core_types::Get().DataTable, types.Ammo,
		FString::Format(
			"$type: frt.DataTable\n"
			"$rowType: DocTest.AmmoRow\n"
			"Rows:\n"
			"  9mm: {{ Caliber: a }}\n"
			"  Rifle: {{ Caliber: b }}\n"
			"  rifle: {{ Caliber: c }}\n"
			"  B: {{ Caliber: d }}\n"
			"  Pinned: {{ $id: ${:016x}, Caliber: e }}\n"
			"  Twin: {{ Caliber: b }}\n"
			"  Heavy: {{ Caliber: f, Damage: 2000 }}\n"
			"  Bad: {{ $id: 12, Caliber: g }}\n",
			MakeSubId("row:B")).View());
	const std::vector<const SDiagnostic*> row001 = WithCode(result, Row001);
	ASSERT_EQ(row001.size(), 4u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(row001[0]->FieldPath, "Rows.9mm");
	EXPECT_EQ(row001[1]->FieldPath, "Rows.rifle");
	EXPECT_EQ(row001[2]->FieldPath, "Rows.Pinned");
	EXPECT_EQ(row001[3]->FieldPath, "Rows.Bad.$id");
	const std::vector<const SDiagnostic*> data003 = WithCode(result, Data003);
	ASSERT_EQ(data003.size(), 1u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(data003[0]->FieldPath, "Rows.Twin.Caliber");
	const std::vector<const SDiagnostic*> data007 = WithCode(result, Data007);
	ASSERT_EQ(data007.size(), 1u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(data007[0]->FieldPath, "Rows.Heavy");
	EXPECT_TRUE(data007[0]->Message.View().Contains("2000"));
	EXPECT_EQ(result.SubEntries.size(), 4u) << "Rifle, B, Twin and Heavy";
}

TEST(GatherTest, AKeyedArrayGathersItsKeysAndItsElementsFields)
{
	// DocTest.Loadout holds TArrays, so no worker builds it: the fields gather, the computed tag waits.
	const test::CScopedTestTypes types { test::TypeDescOf<SLoadout>() };
	const reflect::TypeId loadout = test::CScopedTestTypes::Find<SLoadout>();
	const uint32 computes = GetProbe().LoadoutComputes.load();
	const SAnalyzeResult result = Gather(
		loadout, reflect::InvalidTypeId,
		"$type: DocTest.Loadout\n"
		"FireModes:\n"
		"  Single: { RoundsPerMinute: 300 }\n"
		"  Burst: {}\n"
		"  Gone: ~\n"
		"Slots: [ 1, 2, 3 ]\n");
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	const std::vector<STagValue> names = FindTags(result.Tags, "FireModes.Name");
	ASSERT_EQ(names.size(), 2u);
	EXPECT_EQ(names[0], STagValue::FromString("Single"));
	EXPECT_EQ(names[1], STagValue::FromString("Burst"));
	const std::vector<STagValue> rates = FindTags(result.Tags, "FireModes.RoundsPerMinute");
	ASSERT_EQ(rates.size(), 2u) << "an entry's field it leaves out has its element type's C++ default";
	EXPECT_EQ(rates[0].AsInt64(), 300);
	EXPECT_EQ(rates[1].AsInt64(), 600);
	EXPECT_EQ(FindTags(result.Tags, "Slots").size(), 3u);
	EXPECT_EQ(IntTag(result.Tags, "Weight"), 4);
	EXPECT_EQ(FindTag(result.Tags, "SlotCount"), nullptr);
	EXPECT_TRUE(result.bComputedTagsDeferred);
	EXPECT_TRUE(HasAnyFlags(result.Flags, ERecordFlags::TagsPending));
	EXPECT_EQ(GetProbe().LoadoutComputes.load(), computes) << "nothing typed ran on the gathering thread";
}

// The cook takes a keyed array by its keys alone (CookArray, TreeWalkers.cpp). One that is written as anything else is an error
// where it stands, or a document would validate clean and then not build.
TEST(GatherTest, AKeyedArrayThatIsNoMapIsData009AsNoBuildTakesIt)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SLoadout>(), test::TypeDescOf<gathertest::SRackRow>() };
	const reflect::TypeId loadout = test::CScopedTestTypes::Find<SLoadout>();
	const reflect::TypeId rack = test::CScopedTestTypes::Find<gathertest::SRackRow>();
	struct SCase
	{
		FStringLiteral Text;
		FStringLiteral Message;   // empty: no problem
	};
	constexpr SCase cases[] = {
		{ "[ { Name: Single, RoundsPerMinute: 300 } ]", "expected a map keyed by Name, found a sequence" },
		{ "[]", "expected a map keyed by Name, found a sequence" },
		{ "Single", "expected a map keyed by Name, found a scalar" },
		{ "{ Single: { RoundsPerMinute: 300 } }", "" },
		{ "{}", "" },
		{ "~", "" },
	};
	for (const SCase& c : cases)
	{
		SCOPED_TRACE(c.Text.CStr());
		const auto check = [&c] (const SAnalyzeResult& Result, FStringView FieldPath, uint32 Line)
		{
			const std::vector<const SDiagnostic*> found = WithCode(Result, Data009);
			EXPECT_EQ(Result.Diagnostics.size(), found.size()) << DescribeDiagnostics(Result).CStr();
			ASSERT_EQ(found.size(), c.Message.IsEmpty() ? 0u : 1u) << DescribeDiagnostics(Result).CStr();
			if (!found.empty())
			{
				EXPECT_EQ(found[0]->Severity, ESeverity::Error);
				EXPECT_EQ(found[0]->FieldPath, FieldPath);
				EXPECT_EQ(found[0]->Message, FStringView(c.Message));
				EXPECT_EQ(found[0]->Line, Line);
			}
		};
		const size_t modes = FStringView(c.Text).Contains("Single:") ? 1u : 0u;

		const SAnalyzeResult document = Gather(
			loadout, reflect::InvalidTypeId,
			FString::Format("$type: DocTest.Loadout\nWeight: 7\nFireModes: {}\n", c.Text));
		check(document, "FireModes", 3u);
		EXPECT_EQ(FindTags(document.Tags, "FireModes.Name").size(), modes) << "what no build takes gives no tags";
		EXPECT_EQ(IntTag(document.Tags, "Weight"), 7) << "the other fields gather as ever";

		const SAnalyzeResult table = Gather(
			reflect::core_types::Get().DataTable, rack,
			FString::Format(
				"$type: frt.DataTable\n$rowType: GatherTest.RackRow\nRows:\n  A: {{ Level: 5, Modes: {} }}\n  B: {{ Level: 6 }}\n",
				c.Text));
		check(table, "Rows.A.Modes", 4u);
		ASSERT_EQ(table.SubEntries.size(), 2u);
		EXPECT_EQ(FindTags(FindRow(table, "A")->Tags, "Modes.Name").size(), modes);
		EXPECT_EQ(IntTag(FindRow(table, "A")->Tags, "Level"), 5);
	}

	// Defaults: stand under every row; the list there is the error of the row that takes it.
	const SAnalyzeResult defaults = Gather(
		reflect::core_types::Get().DataTable, rack,
		"$type: frt.DataTable\n$rowType: GatherTest.RackRow\nDefaults:\n  Modes: [ { Name: Single } ]\nRows:\n  A: { Level: 5 }\n  B: { Modes: { Burst: {} } }\n");
	const std::vector<const SDiagnostic*> found = WithCode(defaults, Data009);
	ASSERT_EQ(found.size(), 1u) << DescribeDiagnostics(defaults).CStr();
	EXPECT_EQ(found[0]->FieldPath, "Rows.A.Modes") << "row B's own map replaces what is no map";
	EXPECT_EQ(found[0]->Line, 4u);
}

TEST(GatherTest, RowsOfATypeNoWorkerMayConstructWaitForTheMainThreadStep)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SGearRow>() };
	const reflect::TypeId gear = test::CScopedTestTypes::Find<SGearRow>();
	ASSERT_FALSE(reflect::CTypeRegistry::Get().Get(gear)->bWorkerConstructible);
	const uint32 computes = GetProbe().GearComputes.load();
	const SAnalyzeResult result = Gather(
		reflect::core_types::Get().DataTable, gear,
		"$type: frt.DataTable\n$rowType: DocTest.GearRow\nRows:\n  A: { Parts: [ 1, 2 ], Level: 3 }\n  B: { Level: 120 }\n");
	EXPECT_TRUE(result.Diagnostics.empty()) << "the validator has not run: " << DescribeDiagnostics(result).CStr();
	EXPECT_TRUE(result.bComputedTagsDeferred);
	EXPECT_TRUE(HasAnyFlags(result.Flags, ERecordFlags::TagsPending));
	ASSERT_EQ(result.SubEntries.size(), 2u);
	for (const SSubEntryDecl& row : result.SubEntries)
	{
		EXPECT_TRUE(HasAnyFlags(row.Flags, ERecordFlags::TagsPending)) << row.Label.CStr();
		EXPECT_EQ(FindTag(row.Tags, "PartCount"), nullptr) << "a computed column is absent, never stale";
	}
	EXPECT_EQ(IntTag(FindRow(result, "A")->Tags, "Level"), 3);
	EXPECT_EQ(GetProbe().GearComputes.load(), computes);
}

TEST(GatherTest, AComponentTypeIsSearchableOnlyWhereItSaysAndNeverADocumentsType)
{
	// [G1]: a Component is exhaustive (TypeRegistryTest), its fields are tags only with meta::Searchable, and a document
	// naming it is TYPE001 (wrong role) wherever documents are routed.
	const test::CScopedTestTypes types { test::TypeDescOf<SComponentThing>() };
	const reflect::STypeInfo* component =
		reflect::CTypeRegistry::Get().Get(test::CScopedTestTypes::Find<SComponentThing>());
	ASSERT_NE(component, nullptr);
	ASSERT_EQ(component->TagKeys.size(), 1u);
	EXPECT_EQ(component->TagKeys[0].Name, "Found");
	const SDocumentRoute route = RouteDocument("DocTest.Component", "");
	EXPECT_FALSE(route.IsRouted());
	EXPECT_FALSE(route.bUnknownName);
	EXPECT_TRUE(route.Problem.View().Contains("component")) << route.Problem.CStr();
	EXPECT_EQ(route.Type, reflect::InvalidTypeId);
}


// ---- Edge flags, former names beside current ones, a struct that holds arrays of itself ----


namespace gathertest
{
// References under EditorOnly and NoCook fields: their edges are EditorOnly, a plain one's is not (SReferenceInfo::Flags,
// an enclosing field's flags included).
struct SToolBits
{
	assets::TSoftAssetRef<graphics::STexture> Preview;
};


struct SEditorRefs
{
	assets::TAssetRef<graphics::STexture> Plain;
	assets::TAssetRef<graphics::STexture> Thumbnail;
	SToolBits Tools;
	int32 Damage = 1;
};


// A behaviour-tree node: three arrays of itself, so a plan that followed every path to MaxPlanDepth would hold 3^16
// structs.
struct SNode
{
	FString Title;
	TArray<SNode> Children;
	TArray<SNode> OnFail;
	TArray<SNode> OnDone;
	assets::TSoftAssetRef<graphics::STexture> Icon;
};
}


FRT_DECLARE_TYPE(gathertest::SToolBits, "GatherTest.ToolBits");
FRT_DECLARE_TYPE(gathertest::SEditorRefs, "GatherTest.EditorRefs");
FRT_DECLARE_TYPE(gathertest::SNode, "GatherTest.Node");
FRT_REFLECT_STRUCT(gathertest::SToolBits)
	FRT_FIELD(Preview)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(gathertest::SEditorRefs, meta::DataAsset)
	FRT_FIELD(Plain)
	FRT_FIELD(Thumbnail, meta::EditorOnly)
	FRT_FIELD(Tools, meta::NoCook)
	FRT_FIELD(Damage, meta::FormerNames("OldDamage"))
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(gathertest::SNode, meta::DataAsset)
	FRT_FIELD(Title)
	FRT_FIELD(Children)
	FRT_FIELD(OnFail)
	FRT_FIELD(OnDone)
	FRT_FIELD(Icon)
FRT_REFLECT_END()


TEST(GatherTest, AReferenceUnderAnEditorOnlyOrNoCookFieldIsAnEditorOnlyEdge)
{
	const test::CScopedTestTypes types { test::TypeDescOf<gathertest::SEditorRefs>() };
	ASSERT_TRUE(types.IsRegistered());
	const SAnalyzeResult result = Gather(
		test::CScopedTestTypes::Find<gathertest::SEditorRefs>(), reflect::InvalidTypeId,
		FString::Format(
			"$type: GatherTest.EditorRefs\nPlain: {{ $asset: {} }}\nThumbnail: {{ $asset: {} }}\nTools:\n  Preview: {{ $asset: {} }}\n",
			IconGuid, UpgradeGuid, AmmoGuid).View());
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	const SEdgeDecl* plain = FindEdge(result, "Plain");
	const SEdgeDecl* thumbnail = FindEdge(result, "Thumbnail");
	const SEdgeDecl* preview = FindEdge(result, "Tools.Preview");
	ASSERT_NE(plain, nullptr);
	ASSERT_NE(thumbnail, nullptr);
	ASSERT_NE(preview, nullptr) << "the reference inside the NoCook struct";
	EXPECT_FALSE(HasAnyFlags(plain->Flags, EDepFlags::EditorOnly));
	EXPECT_TRUE(HasAnyFlags(thumbnail->Flags, EDepFlags::EditorOnly)) << "its own field is EditorOnly";
	EXPECT_TRUE(HasAnyFlags(thumbnail->Flags, EDepFlags::Hard));
	EXPECT_TRUE(HasAnyFlags(preview->Flags, EDepFlags::EditorOnly)) << "an enclosing field is NoCook";
	EXPECT_FALSE(HasAnyFlags(preview->Flags, EDepFlags::Hard));
}

TEST(GatherTest, AFormerNameWrittenBesideTheCurrentNameIsType003AndTheCurrentNameIsRead)
{
	const test::CScopedTestTypes types { test::TypeDescOf<gathertest::SEditorRefs>() };
	const reflect::TypeId type = test::CScopedTestTypes::Find<gathertest::SEditorRefs>();
	// No upgrader renames a former key that stands beside the current one (Upgrade.cpp): the writer keeps it.
	const SAnalyzeResult both =
		Gather(type, reflect::InvalidTypeId, "$type: GatherTest.EditorRefs\nDamage: 5\nOldDamage: 9\n");
	EXPECT_EQ(IntTag(both.Tags, "Damage"), 5);
	ASSERT_EQ(WithCode(both, Type003).size(), 1u) << DescribeDiagnostics(both).CStr();
	EXPECT_EQ(WithCode(both, Type003)[0]->FieldPath, "OldDamage");
	EXPECT_EQ(WithCode(both, Type003)[0]->Line, 3u);

	// Alone, the former name is the field's.
	const SAnalyzeResult former = Gather(type, reflect::InvalidTypeId, "$type: GatherTest.EditorRefs\nOldDamage: 9\n");
	EXPECT_EQ(IntTag(former.Tags, "Damage"), 9);
	EXPECT_TRUE(WithCode(former, Type003).empty()) << DescribeDiagnostics(former).CStr();
}

TEST(GatherTest, AStructHoldingArraysOfItselfGathersWithAPlanLinearInItsFields)
{
	const test::CScopedTestTypes types { test::TypeDescOf<gathertest::SNode>() };
	ASSERT_TRUE(types.IsRegistered());
	// Without the re-entry rule this plan alone would be 3^16 structs (gigabytes) for every Analyze of the type.
	const SAnalyzeResult result = Gather(
		test::CScopedTestTypes::Find<gathertest::SNode>(), reflect::InvalidTypeId,
		FString::Format(
			"$type: GatherTest.Node\nTitle: Root\nIcon: {{ $asset: {} }}\n"
			"Children:\n  - Title: A\n    OnFail:\n      - Title: B\n        OnDone:\n          - Title: C\n            Nope: 1\n"
			"OnDone:\n  - Title: D\n",
			IconGuid).View());
	EXPECT_NE(FindTag(result.Tags, "Title"), nullptr);
	ASSERT_NE(FindEdge(result, "Icon"), nullptr);
	// The walk still checks the keys below the re-entry, at their full depth.
	ASSERT_EQ(WithCode(result, Type003).size(), 1u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(WithCode(result, Type003)[0]->Line, 10u);
}

// Layer 2 runs every level of an inheritance chain, root first, on both paths of decision 11 (one function,
// GatherTypedObject): the grand-base's field validator (editor data) and the base's type validator each give DATA007,
// on the worker for a type a worker may construct and in the main-thread step for one it may not.
TEST(GatherTest, EveryLevelOfAnInheritanceChainIsValidatedOnTheWorkerAndOnTheMainThreadStep)
{
	FRT_TEST_MEMORY_POOL();   // the main-thread step builds a TArray-holding instance
	const test::CScopedTestTypes types {
		test::TypeDescOf<SEntityBase>(), test::TypeDescOf<SItemBase>(), test::TypeDescOf<SBlade>(),
		test::TypeDescOf<SScabbard>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId blade = test::CScopedTestTypes::Find<SBlade>();
	const reflect::TypeId scabbard = test::CScopedTestTypes::Find<SScabbard>();
	ASSERT_TRUE(reflect::CTypeRegistry::Get().Get(blade)->bWorkerConstructible);
	ASSERT_FALSE(reflect::CTypeRegistry::Get().Get(scabbard)->bWorkerConstructible);
	const auto paths = [] (const std::vector<SDiagnostic>& Diagnostics)
	{
		std::vector<FString> found;
		for (const SDiagnostic& diagnostic : Diagnostics)
		{
			if (diagnostic.Code == Data007)
			{
				found.push_back(diagnostic.FieldPath);
			}
		}
		return found;
	};
#if FRT_WITH_EDITOR_DATA
	const std::vector<FString> expected { "Health", "Weight" };   // root first: the grand-base's field, then the base
#else
	const std::vector<FString> expected { "Weight" };   // a field's validator is editor data
#endif

	const SAnalyzeResult worker =
		Gather(blade, reflect::InvalidTypeId, "$type: DocTest.Blade\nHealth: -5\nWeight: -2\n");
	EXPECT_FALSE(worker.bComputedTagsDeferred);
	EXPECT_EQ(paths(worker.Diagnostics), expected) << DescribeDiagnostics(worker).CStr();

	const FStringView text = "$type: DocTest.Scabbard\nHealth: -5\nWeight: -2\nNotches: [ 1 ]\n";
	const SAnalyzeResult deferred = Gather(scabbard, reflect::InvalidTypeId, text);
	EXPECT_TRUE(deferred.bComputedTagsDeferred) << "a base's validator needs the typed instance";
	EXPECT_TRUE(paths(deferred.Diagnostics).empty()) << "nothing typed ran on the gathering thread";
	reflect::CDataTree tree;
	ASSERT_TRUE(reflect::ParseYaml(text, tree));
	const reflect::HDataNode layers[] = { tree.GetRoot() };
	std::vector<STagDecl> tags;
	std::vector<SDiagnostic> diagnostics;
	GatherTypedObject(scabbard, layers, MakeInput(), nullptr, FStringView(), tags, diagnostics);
	EXPECT_EQ(paths(diagnostics), expected);
}


// The C++ defaults are the gather's bottom layer, as for ReadEffective (MergeLayers over [C++ defaults, own]): a keyed
// array, an array, a string map, a flag set and an element's fields the document leaves out are tagged from them, a keyed
// array merges per key over the default's entries (a `~` entry removes one; a string map's values are no tags, §6.3.3,
// so its merge shows only in the property below), a Required array whose
// default has entries is not empty, and an entry's sub-field takes its element type's default. The property: for every
// document whose effective value keeps the default's entries, the tags equal those gathered from that effective value
// written whole (ReadEffective onto a default instance, then WriteTree), every key and value, but empty strings (a field
// the document never wrote has no tag; written whole it is "").
TEST(GatherTest, TheCppDefaultsAreTheBottomLayerOfEveryTagAsForTheEffectiveValue)
{
	FRT_TEST_MEMORY_POOL();   // DocTest.Kit's default constructor fills TArrays
	const test::CScopedTestTypes types { test::TypeDescOf<SKit>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId kit = test::CScopedTestTypes::Find<SKit>();
	ASSERT_FALSE(reflect::CTypeRegistry::Get().Get(kit)->bWorkerConstructible)
		<< "gathered from the registry's default tree, never an instance";
	const auto texts = [] (const std::vector<STagDecl>& Tags)
	{
		std::vector<FString> found;
		for (const STagDecl& tag : Tags)
		{
			if ((tag.Value.Type == ETagType::String || tag.Value.Type == ETagType::Name) && tag.Value.Text.IsEmpty())
			{
				continue;
			}
			found.push_back(FString::Format(
				"{} {} {} {}", tag.Key, static_cast<uint32>(tag.Value.Type), tag.Value.Bits, tag.Value.Text));
		}
		std::sort(
			found.begin(), found.end(),
			[] (const FString& A, const FString& B) { return A.View().Compare(B.View()) < 0; });
		return found;
	};
	const auto ints = [] (const std::vector<STagDecl>& Tags, FStringView Key)
	{
		std::vector<int64> found;
		for (const STagValue& value : FindTags(Tags, Key))
		{
			found.push_back(value.Type == ETagType::Enum ? static_cast<int64>(value.Bits) : value.AsInt64());
		}
		std::sort(found.begin(), found.end());
		return found;
	};
	const auto names = [] (const std::vector<STagDecl>& Tags, FStringView Key)
	{
		std::vector<FString> found;
		for (const STagValue& value : FindTags(Tags, Key))
		{
			found.push_back(value.Text);
		}
		std::sort(
			found.begin(), found.end(),
			[] (const FString& A, const FString& B) { return A.View().Compare(B.View()) < 0; });
		return found;
	};
	// The effective value written whole, gathered: what ReadEffective, the computed tags and the Data Browser see.
	const auto effectiveTags = [&] (FStringView Text)
	{
		reflect::CDataTree document;
		EXPECT_TRUE(reflect::ParseYaml(Text, document));
		validation::CTemporaryInstance instance(kit);
		EXPECT_TRUE(instance.IsValid());
		const reflect::HDataNode layers[] = { document.GetRoot() };
		EXPECT_TRUE(reflect::ReadEffective(kit, layers, instance.Get()));
		reflect::CDataTree whole;
		EXPECT_TRUE(reflect::WriteTree(kit, instance.Get(), nullptr, whole));
		SAnalyzeResult result;
		GatherFromTree(kit, reflect::InvalidTypeId, whole, MakeInput(), result);
		return result.Tags;
	};

	const FStringView empty = "$type: DocTest.Kit\n";
	const SAnalyzeResult nothing = Gather(kit, reflect::InvalidTypeId, empty);
	EXPECT_TRUE(nothing.Diagnostics.empty())
		<< "a Required array whose default has entries is not empty: " << DescribeDiagnostics(nothing).CStr();
	EXPECT_EQ(names(nothing.Tags, "Modes.Name"), std::vector<FString> { "Single" });
	EXPECT_EQ(ints(nothing.Tags, "Modes.RoundsPerMinute"), std::vector<int64> { 300 });
	EXPECT_EQ(ints(nothing.Tags, "Slots"), (std::vector<int64> { 1, 2 }));
	EXPECT_EQ(ints(nothing.Tags, "Traits"), (std::vector<int64> { 1, 2 })) << "Shiny and Heavy";
	EXPECT_EQ(names(nothing.Tags, "Labels"), std::vector<FString> { "starter" });
	EXPECT_EQ(IntTag(nothing.Tags, "Main.Wear"), 7);
	EXPECT_EQ(texts(nothing.Tags), texts(effectiveTags(empty)));

	const FStringView added =
		"$type: DocTest.Kit\nModes:\n  Burst: { RoundsPerMinute: 900 }\n  Auto: {}\nCounts: { Gold: 3 }\nSlots: [ 5 ]\n"
		"Parts:\n  Grip: { Label: g }\nMain: { Label: m }\n";
	const SAnalyzeResult merged = Gather(kit, reflect::InvalidTypeId, added);
	EXPECT_TRUE(merged.Diagnostics.empty()) << DescribeDiagnostics(merged).CStr();
	EXPECT_EQ(names(merged.Tags, "Modes.Name"), (std::vector<FString> { "Auto", "Burst", "Single" }))
		<< "per key over the default's entry";
	EXPECT_EQ(ints(merged.Tags, "Modes.RoundsPerMinute"), (std::vector<int64> { 300, 600, 900 }))
		<< "Auto's left out: its element's default";
	EXPECT_EQ(ints(merged.Tags, "Slots"), std::vector<int64> { 5 }) << "a plain array replaces its default whole";
	EXPECT_EQ(IntTag(merged.Tags, "Main.Wear"), 7);
	EXPECT_EQ(texts(merged.Tags), texts(effectiveTags(added)));

	// `~` removes a default's entry, as MergeLayers' tombstone does; an empty array a document writes is empty (DATA001).
	const SAnalyzeResult removed =
		Gather(kit, reflect::InvalidTypeId, "$type: DocTest.Kit\nModes: { Single: ~ }\nLabels: []\nTraits: []\n");
	EXPECT_TRUE(FindTags(removed.Tags, "Modes.Name").empty()) << DescribeDiagnostics(removed).CStr();
	EXPECT_TRUE(FindTags(removed.Tags, "Traits").empty());
	ASSERT_EQ(WithCode(removed, Data001).size(), 1u) << DescribeDiagnostics(removed).CStr();
	EXPECT_EQ(WithCode(removed, Data001)[0]->FieldPath, "Labels");

	// An optional the document leaves out keeps its engaged C++ default (Grade 5, Marks 8 and 9). One the document writes
	// is engaged afresh by a read (TOptionalOps::Add): what it leaves out is DocTest.KitSpare's own default (Grade 1, Marks
	// 4), for a container and a scalar key alike, never the optional's filled default; a null one has no tags.
	EXPECT_EQ(IntTag(nothing.Tags, "Spare.Grade"), 5);
	EXPECT_EQ(ints(nothing.Tags, "Spare.Marks"), (std::vector<int64> { 8, 9 }));
	const FStringView graded = "$type: DocTest.Kit\nSpare: { Grade: 2 }\n";
	const SAnalyzeResult spareGraded = Gather(kit, reflect::InvalidTypeId, graded);
	EXPECT_TRUE(spareGraded.Diagnostics.empty()) << DescribeDiagnostics(spareGraded).CStr();
	EXPECT_EQ(IntTag(spareGraded.Tags, "Spare.Grade"), 2);
	EXPECT_EQ(ints(spareGraded.Tags, "Spare.Marks"), std::vector<int64> { 4 })
		<< "the payload type's default, not the optional's";
	EXPECT_EQ(texts(spareGraded.Tags), texts(effectiveTags(graded)));
	const FStringView marked = "$type: DocTest.Kit\nSpare: { Marks: [ 6 ] }\n";
	const SAnalyzeResult spareMarked = Gather(kit, reflect::InvalidTypeId, marked);
	EXPECT_EQ(IntTag(spareMarked.Tags, "Spare.Grade"), 1)
		<< "a scalar key below a fresh optional: its type's default, not STagKeyInfo's 5";
	EXPECT_EQ(ints(spareMarked.Tags, "Spare.Marks"), std::vector<int64> { 6 });
	EXPECT_EQ(texts(spareMarked.Tags), texts(effectiveTags(marked)));
	const SAnalyzeResult spareNull = Gather(kit, reflect::InvalidTypeId, "$type: DocTest.Kit\nSpare: ~\n");
	EXPECT_EQ(FindTag(spareNull.Tags, "Spare.Grade"), nullptr);
	EXPECT_TRUE(FindTags(spareNull.Tags, "Spare.Marks").empty());
}

// A default walked for its multi-value tags (Visual.Lods) holds its typed reference as the null it is (no C++ default
// holds a reference, M6 decision 7): the reference's key has no default tag, and the default gives no edge.
TEST(GatherTest, AWalkedCppDefaultGivesItsMultiValueTagsAndItsNullReferenceNoTagAndNoEdge)
{
	FRT_TEST_MEMORY_POOL();   // SVisual's default constructor fills a TArray
	const test::CScopedTestTypes types { test::TypeDescOf<gathertest::SVisualHolder>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId holder = test::CScopedTestTypes::Find<gathertest::SVisualHolder>();
	const std::optional<uint32> key = FindTagKey(holder, "Visual.Mesh");
	ASSERT_TRUE(key.has_value());
	EXPECT_FALSE(GetTagKeys(holder)[*key].bHasDefault);
	for (const FStringView text : {
		FStringView("$type: GatherTest.VisualHolder\n"),
		FStringView("$type: GatherTest.VisualHolder\nVisual: { Lods: [ 3 ] }\n")
	})
	{
		const SAnalyzeResult result = Gather(holder, reflect::InvalidTypeId, text);
		EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
		EXPECT_EQ(FindTag(result.Tags, "Visual.Mesh"), nullptr) << FString(text).CStr();
		EXPECT_TRUE(result.Edges.empty()) << "a null reference: no edge";
	}
	const SAnalyzeResult lods = Gather(holder, reflect::InvalidTypeId, "$type: GatherTest.VisualHolder\n");
	EXPECT_EQ(FindTags(lods.Tags, "Visual.Lods").size(), 2u) << "the walked default's multi-value tags";
}

// The gatherer tags what an element leaves out from its type's default, which the record's own default image holds nothing
// of while its array is empty: the TagSchemaHash covers each struct's default of the code closure, so the type table
// (RefreshTypeTables, the snapshot and the journal checks) is dropped and gathered again when an element's default moves.
TEST(GatherTest, TheTagSchemaHashMovesWithAnElementTypesDefault)
{
	FRT_TEST_MEMORY_POOL();
	const FStringView text = "$type: GatherTest.Schedule\nSteps: [ {} ]\n";
	uint64 before = 0u;
	reflect::TypeId schedule = reflect::InvalidTypeId;
	{
		const test::CScopedTestTypes types { test::TypeDescOf<gathertest::SScheduleA>() };
		ASSERT_TRUE(types.IsRegistered());
		schedule = test::CScopedTestTypes::Find<gathertest::SScheduleA>();
		before = ComputeTagSchemaHash(schedule);
		EXPECT_EQ(IntTag(Gather(schedule, reflect::InvalidTypeId, text).Tags, "Steps.Rate"), 600);
	}
	const test::CScopedTestTypes types { test::TypeDescOf<gathertest::SScheduleB>() };
	ASSERT_TRUE(types.IsRegistered());
	ASSERT_EQ(test::CScopedTestTypes::Find<gathertest::SScheduleB>(), schedule);
	EXPECT_EQ(IntTag(Gather(schedule, reflect::InvalidTypeId, text).Tags, "Steps.Rate"), 700);
	EXPECT_NE(ComputeTagSchemaHash(schedule), before) << "the element's default moved: the stored tags are stale";
}

// M7 decision 14: `base` is a reserved document key. A frt.Material document's root `base:` (a reference map) gathers into one
// edge Build | Declared to the base - field path `base`, no Path flag, no tag, never Hard or Soft (the cook skips Build edges)
// - and is no unknown key; a null base or the null reference names none; only the root's is reserved (one in a group is
// TYPE003 as before), and on every other type the root's is TYPE003 too (DocumentImporterTest).
TEST(GatherTest, AMaterialsRootBaseIsOneBuildDeclaredEdgeWithoutPathAndNoTag)
{
	const reflect::TypeId material = reflect::core_types::Get().Material;
	const SAnalyzeResult result = Gather(
		material, reflect::InvalidTypeId,
		"$type: frt.Material\n"
		"$version: 4\n"
		"base: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9, path: /Project/Матеріали/Base.frt }\n"
		"roughness: 0.5\n"
		"albedo:\n"
		"  texture: { $asset: 1b2c3d4e5f60718293a4b5c6d7e8f90a }\n");
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	ASSERT_EQ(result.Edges.size(), 2u);
	const SEdgeDecl* texture = FindEdge(result, "albedo.texture");
	ASSERT_NE(texture, nullptr) << "the fields' paths are the record's, whatever the base";
	EXPECT_FALSE(HasAnyFlags(texture->Flags, EDepFlags::Build));
	ASSERT_NE(FindEdge(result, "base"), nullptr);
	const SEdgeDecl& edge = *FindEdge(result, "base");
	EXPECT_EQ(edge.Flags, EDepFlags::Build | EDepFlags::Declared);
	EXPECT_EQ(edge.FieldPath, "base");
	EXPECT_EQ(edge.Target.Guid, *SGuid::Parse(IconGuid));
	EXPECT_EQ(edge.Target.SubId, 0u);
	EXPECT_EQ(edge.TargetPath, "/Project/Матеріали/Base.frt") << "the hint, for people; the edge names the id";
	EXPECT_EQ(edge.FromSub, 0u);
	EXPECT_EQ(FindTag(result.Tags, "base"), nullptr);
	EXPECT_EQ(DoubleTag(result.Tags, "roughness"), 0.5);

	// A sub-asset base is the builder's to judge (a model's `material:` entry builds from M9a, any other kind is BUILD001):
	// gathering records whom it names.
	const SAnalyzeResult sub = Gather(
		material, reflect::InvalidTypeId,
		"$type: frt.Material\nbase: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9, sub: \"material:Wood\" }\n");
	ASSERT_EQ(sub.Edges.size(), 1u) << DescribeDiagnostics(sub).CStr();
	EXPECT_EQ(sub.Edges[0].Target.SubId, MakeSubId("material:Wood"));
	EXPECT_TRUE(sub.Edges[0].TargetPath.IsEmpty());

	for (const FStringView none : {
		FStringView("$type: frt.Material\nbase: ~\n"), FStringView("$type: frt.Material\nbase:\n"),
		FStringView("$type: frt.Material\nbase: { $asset: null }\n")
	})
	{
		const SAnalyzeResult empty = Gather(material, reflect::InvalidTypeId, none);
		EXPECT_TRUE(empty.Edges.empty()) << FString(none).CStr();
		EXPECT_TRUE(empty.Diagnostics.empty()) << FString(none).CStr() << DescribeDiagnostics(empty).CStr();
	}

	const SAnalyzeResult nested = Gather(
		material, reflect::InvalidTypeId,
		"$type: frt.Material\nalbedo:\n  base: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9 }\n");
	EXPECT_TRUE(nested.Edges.empty());
	const std::vector<const SDiagnostic*> type003 = WithCode(nested, Type003);
	ASSERT_EQ(type003.size(), 1u) << DescribeDiagnostics(nested).CStr();
	EXPECT_EQ(type003[0]->FieldPath, "albedo.base");
}

TEST(GatherTest, AMaterialBaseThatIsNoReferenceMapToAnAssetIsData009)
{
	const reflect::TypeId material = reflect::core_types::Get().Material;
	const struct
	{
		FStringView Text;
		FStringView Message;
	} cases[] = {
		{ "$type: frt.Material\nbase: /Project/M/Base.frt\n", "reference map" },
		{ "$type: frt.Material\nbase: [ a, b ]\n", "reference map" },
		{ "$type: frt.Material\nbase: { $asset: not-a-guid }\n", "malformed" },
		{ "$type: frt.Material\nbase: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9, row: Rifle }\n", "row" },
	};
	for (const auto& malformed : cases)
	{
		SCOPED_TRACE(FString(malformed.Text).CStr());
		const SAnalyzeResult result = Gather(material, reflect::InvalidTypeId, malformed.Text);
		EXPECT_TRUE(result.Edges.empty());
		const std::vector<const SDiagnostic*> data009 = WithCode(result, Data009);
		ASSERT_EQ(data009.size(), 1u) << DescribeDiagnostics(result).CStr();
		EXPECT_EQ(data009[0]->FieldPath, "base");
		EXPECT_EQ(data009[0]->Line, 2u);
		EXPECT_EQ(data009[0]->Severity, ESeverity::Error);
		EXPECT_TRUE(data009[0]->Message.View().Contains(malformed.Message)) << data009[0]->Message.CStr();
		EXPECT_TRUE(WithCode(result, Type003).empty()) << "a malformed base is still no unknown key";
	}

	// A field's own problem after a malformed base keeps the field's path.
	const SAnalyzeResult both =
		Gather(material, reflect::InvalidTypeId, "$type: frt.Material\nbase: 7\nroughness: rough\n");
	const std::vector<const SDiagnostic*> data009 = WithCode(both, Data009);
	ASSERT_EQ(data009.size(), 2u) << DescribeDiagnostics(both).CStr();
	EXPECT_EQ(data009[0]->FieldPath, "base");
	EXPECT_EQ(data009[1]->FieldPath, "roughness");
}
