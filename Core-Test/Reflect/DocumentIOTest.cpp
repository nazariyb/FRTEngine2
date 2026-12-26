// The one `.frt` writer (Reflect/DocumentIO.h, design §3.7, §3.8, M5 decisions 14 and 15): unknown keys, a number
// without a descriptor (`1.10`) and `$note` (at the root and inside a row) survive byte for byte; scalars with a
// descriptor are re-texted canonically at their field's width and nothing else is; fields come in descriptor order,
// then unknown keys in their order; rows, keyed arrays, string maps and mappings keyed by `$`-ids (at any depth, typed or
// not) are sorted; `$`-keys lead every map at any depth; meta::Flow structs and custom values are flow; `$version` is
// dropped at the root when 1, and a nested `$version` is kept as written and skipped by the readers ([G7]); frt.DataTable
// is recognised by its TypeId and its rows by `$rowType`. A root `base:` comes after the `$`-keys and before the fields of
// every document type (M7 decision 14).
#include <gtest/gtest.h>

#include "TestCommon.h"

#include "Reflect/DocumentIO.h"
#include "WalkerTestTypes.h"

using namespace frt;
using namespace frt::reflect;
using namespace walktest;


namespace
{
FString Emit (FStringView Text, TypeId Type)
{
	FString out;
	SDiagnostic error;
	EXPECT_TRUE(EmitDocument(Parse(Text), Type, out, &error)) << error.Message.CStr();
	return out;
}

// A WalkTest.TreeNode's fields at Level, and its one child down to Levels: in descriptor order, or children first and the
// rest backwards.
void BuildTreeNode (CDataTreeBuilder& Builder, uint32 Level, uint32 Levels, bool bReversed)
{
	const FString name = FString::Format("n{}", Level);
	const FString weight = FString::Format("{}.50", Level);
	const auto own = [&] (bool bForward)
	{
		const auto nameKey = [&]
		{
			Builder.Key("Name", 0u, 0u);
			Builder.Scalar(name.View(), EScalarStyle::Plain, 0u, 0u);
		};
		const auto weightKey = [&]
		{
			Builder.Key("Weight", 0u, 0u);
			Builder.Scalar(weight.View(), EScalarStyle::Plain, 0u, 0u);
		};
		const auto tintKey = [&]
		{
			Builder.Key("Tint", 0u, 0u);
			Builder.BeginSequence(0u, 0u, ECollectionStyle::Flow);
			Builder.Scalar("1", EScalarStyle::Plain, 0u, 0u);
			Builder.Scalar("0", EScalarStyle::Plain, 0u, 0u);
			Builder.Scalar("0.50", EScalarStyle::Plain, 0u, 0u);
			Builder.End();
		};
		if (bForward)
		{
			nameKey();
			weightKey();
			tintKey();
		}
		else
		{
			tintKey();
			weightKey();
			nameKey();
		}
	};
	if (!bReversed)
	{
		own(true);
	}
	if (Level + 1u < Levels)
	{
		Builder.Key("Children", 0u, 0u);
		Builder.BeginSequence(0u, 0u, ECollectionStyle::Block);
		Builder.BeginMap(0u, 0u, ECollectionStyle::Block);
		BuildTreeNode(Builder, Level + 1u, Levels, bReversed);
		Builder.End();
		Builder.End();
	}
	if (bReversed)
	{
		own(false);
	}
}
}


TEST(DocumentIOTest, UnknownKeysANumberWithoutADescriptorAndNotesSurviveByteForByte)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	constexpr FStringView asset =
		"$type: WalkTest.Loadout\n"
		"$note: Rifle tuned for the night map\n"
		"Damage: 2.5\n"
		"Legacy: 1.10\n"
		"Zeta:\n"
		"  b: 007\n"
		"  a: +5\n";
	EXPECT_EQ(Emit(asset, types.Loadout), asset);

	constexpr FStringView table =
		"$type: frt.DataTable\n"
		"$rowType: WalkTest.Row\n"
		"$note: Ammo for every gun\n"
		"Defaults:\n"
		"  Penetration: 0.25\n"
		"Rows:\n"
		"  Pistol9mm:\n"
		"    $note: Pellet damage, x8 pellets\n"
		"    Damage: 18\n"
		"    Legacy: 1.10\n"
		"  Rifle556:\n"
		"    $id: $4c1f9e27a05d3b68\n"
		"    Damage: 24\n"
		"    Penetration: 0.5\n"
		"    Tracer: { $asset: 3e4f5a6b7c8d4e0f9a2b3c4d5e6f7081, path: /Project/FX/Tracer.frt }\n";
	EXPECT_EQ(Emit(table, core_types::Get().DataTable), table);
}

TEST(DocumentIOTest, ScalarsWithADescriptorAreReTextedCanonicallyAndNothingElseIs)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const FString out = Emit(
		"$type: WalkTest.Loadout\n"
		"$version: 1\n"
		"Legacy: 10.50\n"
		"Tint: [1.0, 0, 0.50]\n"
		"bAuto: true\n"
		"Small: +007\n"
		"Precise: 1.0e0\n"
		"Damage: 10.50\n"
		"Big: lots\n"
		"Muzzle: { path: /Project/Data/Target.frt, $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50 }\n",
		types.Loadout);
	EXPECT_EQ(
		out,
		"$type: WalkTest.Loadout\n"
		"Damage: 10.5\n"
		"Precise: 1\n"
		"Small: 7\n"
		"Big: lots\n"   // its field cannot read it: left as written (the gatherer reports it)
		"bAuto: true\n"
		"Muzzle: { $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50, path: /Project/Data/Target.frt }\n"
		"Tint: [ 1, 0, 0.5, 1 ]\n"
		"Legacy: 10.50\n");
}

TEST(DocumentIOTest, FieldsComeInDescriptorOrderAndKeyedArraysStringMapsAndFlowStructsFollowThePolicy)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	FString input(
		"$version: 3\n"
		"Counts: { z: 1, a: 2 }\n"
		"Unknown2: x\n"
		"$type: WalkTest.Loadout\n"
		"Modes: [Single]\n"
		"Recoil: { Yaw: 2.0 }\n"
		"Unknown1: why\n");
	input += "FireModes:\n  Single: { Rate: 300.0 }\n  Auto:\n    Rate: 900\n";
	FString expected(
		"$type: WalkTest.Loadout\n"
		"$version: 3\n"
		"Modes: [ Single ]\n"
		"Recoil:\n"
		"  Yaw: 2\n");
	expected += "FireModes:\n  Auto: { Rate: 900 }\n  Single: { Rate: 300 }\n";
	expected +=
		"Counts:\n"
		"  a: 2\n"
		"  z: 1\n"
		"Unknown2: x\n"
		"Unknown1: why\n";
	EXPECT_EQ(Emit(input.View(), types.Loadout), expected);

	// Flow where the document holds a flow position (a custom value written in block style comes out flow), block for a
	// mapping keyed by $-ids, whose entries are sorted.
	FString withTint(input);
	withTint +=
		"Tint:\n  - 1\n  - 0\n  - 0\n  - 1\nParts: { $00000000000000a2: { Max: 2 }, $00000000000000a1: { Max: 1 } }\n";
	const FString flowed = Emit(withTint.View(), types.Loadout);
	EXPECT_TRUE(flowed.View().Contains("\nTint: [ ")) << flowed.CStr();
	EXPECT_TRUE(flowed.View().Contains("\nParts:\n  $00000000000000a1:")) << flowed.CStr();
	EXPECT_TRUE(flowed.View().Contains("\nModes: [ Single ]\n")) << flowed.CStr();
}

TEST(DocumentIOTest, ANestedVersionIsKeptAsWrittenSkippedByTheReadersAndNoUnknownField)
{
	// [G7]: GP2 gives each component map its own `$version`. EmitDocument drops `$version: 1` only at the root; a nested
	// one stays as written, ReadTyped and MergeLayers skip it, and it is no unknown field.
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const FString text("$type: WalkTest.Loadout\nRecoil:\n  $version: 1\n  Yaw: 2\n");
	EXPECT_EQ(Emit(text.View(), types.Loadout), text) << "the bytes round-trip unchanged";

	SLoadout loadout;
	SWalkReport report;
	const auto first = [&report] { return report.Diagnostics.empty() ? FString() : report.Diagnostics[0].Message; };
	ASSERT_TRUE(ReadTyped(types.Loadout, Parse(text.View()).GetRoot(), &loadout, {}, &report)) << first().CStr();
	EXPECT_EQ(loadout.Recoil.Yaw, 2.f);
	EXPECT_TRUE(report.Diagnostics.empty()) << first().CStr();
	const CDataTree root = Parse(text.View());
	const HDataNode layers[] = { root.GetRoot() };
	const CDataTree merged = MergeLayers(types.Loadout, layers);
	EXPECT_EQ(merged.Find("Recoil.Yaw").GetText(), "2");
}

TEST(DocumentIOTest, AStructThatReachesItselfIsCanonicalAtEveryDepthItNests)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	// Ten levels of one node each, written in two key orders: the same content gives the same bytes, with the fields in
	// descriptor order, the numbers canonical and the color flow at every level.
	const auto build = [] (bool bReversed)
	{
		CDataTreeBuilder builder;
		builder.BeginMap(0u, 0u, ECollectionStyle::Block);
		builder.Key("$type", 0u, 0u);
		builder.Scalar("WalkTest.TreeNode", EScalarStyle::Plain, 0u, 0u);
		BuildTreeNode(builder, 0u, 10u, bReversed);
		builder.End();
		CDataTree tree;
		SDiagnostic error;
		EXPECT_TRUE(builder.Finish(tree, &error)) << error.Message.CStr();
		return tree;
	};
	const CDataTree reversed = build(true);
	const CDataTree ordered = build(false);
	FString fromReversed;
	FString fromOrdered;
	SDiagnostic error;
	ASSERT_TRUE(EmitDocument(reversed, types.TreeNode, fromReversed, &error)) << error.Message.CStr();
	ASSERT_TRUE(EmitDocument(ordered, types.TreeNode, fromOrdered, &error)) << error.Message.CStr();
	EXPECT_EQ(fromReversed, fromOrdered);
	// Every level in descriptor order, its number canonical and its color in flow, down to the tenth.
	uint32 levels = 0u;
	for (FStringView rest = fromOrdered.View();; ++levels)
	{
		const uint32 name = rest.Find(FString::Format("Name: n{}\n", levels).View());
		if (name == FStringView::NotFound)
		{
			break;
		}
		rest = rest.RightChop(name);
		const uint32 weight = rest.Find(FString::Format("Weight: {}.5\n", levels).View());
		const uint32 tint = rest.Find("Tint: [ 1, 0, 0.5, 1 ]\n");
		const uint32 children = rest.Find("Children:");
		ASSERT_NE(weight, FStringView::NotFound) << fromOrdered.CStr();
		ASSERT_NE(tint, FStringView::NotFound) << fromOrdered.CStr();
		EXPECT_LT(weight, tint);
		EXPECT_TRUE(levels == 9u || tint < children);
	}
	EXPECT_EQ(levels, 10u) << fromOrdered.CStr();
}

TEST(DocumentIOTest, AFormerNameBesideItsCurrentNameIsAnUnknownKeyAndKeepsItsBytes)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	// ClipSize is MagazineSize's former name; with MagazineSize there, it is unknown and its number is no field's.
	constexpr FStringView asset =
		"$type: WalkTest.Loadout\n"
		"MagazineSize: 30\n"
		"ClipSize: 012\n";
	EXPECT_EQ(Emit(asset, types.Loadout), asset);
	// Alone, it is read as the field (until an upgrade renames it), so its number is the field's.
	EXPECT_EQ(
		Emit("$type: WalkTest.Loadout\nClipSize: 012\n", types.Loadout), "$type: WalkTest.Loadout\nClipSize: 12\n");
}

TEST(DocumentIOTest, AnUnknownKeySpelledAsAWildcardSortsOnlyItsOwnDollarIdMap)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	constexpr FStringView input =
		"$type: WalkTest.Loadout\n"
		"Extra:\n"
		"  \"*\":\n"
		"    $00000000000000b2: 1\n"
		"    $00000000000000a1: 2\n"
		"  other:\n"
		"    z: 1\n"
		"    a: 2\n";
	EXPECT_EQ(
		Emit(input, types.Loadout),
		"$type: WalkTest.Loadout\n"
		"Extra:\n"
		"  \"*\":\n"
		"    $00000000000000a1: 2\n"
		"    $00000000000000b2: 1\n"
		"  other:\n"
		"    z: 1\n"
		"    a: 2\n");
}

TEST(DocumentIOTest, DollarIdsAtDepthThreeAreEmittedCanonically)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const FString out = Emit(
		"$type: WalkTest.Loadout\n"
		"Entities:\n"
		"  $00000000000000c2:\n"
		"    Children:\n"
		"      $00000000000000d2: { Name: x }\n"
		"      $00000000000000d1:\n"
		"        Name: why\n"
		"        $id: $00000000000000ee\n"
		"        $note: kept\n"
		"    $note: second\n"
		"  $00000000000000c1: {}\n"
		"Parts:\n"
		"  $00000000000000b2:\n"
		"    Max: 5.0\n"
		"    $note: two\n"
		"  $00000000000000a1:\n"
		"    Current: 1\n",
		types.Loadout);
	EXPECT_EQ(
		out,
		"$type: WalkTest.Loadout\n"
		"Parts:\n"
		"  $00000000000000a1:\n"
		"    Current: 1\n"
		"  $00000000000000b2:\n"
		"    $note: two\n"
		"    Max: 5\n"
		"Entities:\n"
		"  $00000000000000c1: {}\n"
		"  $00000000000000c2:\n"
		"    $note: second\n"
		"    Children:\n"
		"      $00000000000000d1:\n"
		"        $id: $00000000000000ee\n"
		"        $note: kept\n"
		"        Name: why\n"
		"      $00000000000000d2:\n"
		"        Name: x\n");
}

TEST(DocumentIOTest, ATableIsRecognisedByItsTypeIdAndItsRowsByTheRowType)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const FString out = Emit(
		"Rows:\n"
		"  Rifle: { Caliber: 556, Damage: +24, Odd: 1.0 }\n"
		"  Alpha: { Penetration: 0.50 }\n"
		"$rowVersion: 1\n"
		"$rowType: WalkTest.Row\n"
		"$type: frt.DataTable\n"
		"Defaults: { Damage: 020 }\n",
		core_types::Get().DataTable);
	EXPECT_EQ(
		out,
		"$type: frt.DataTable\n"
		"$rowType: WalkTest.Row\n"
		"Defaults:\n"
		"  Damage: 20\n"
		"Rows:\n"
		"  Alpha:\n"
		"    Penetration: 0.5\n"
		"  Rifle:\n"
		"    Damage: 24\n"
		"    Caliber: 556\n"
		"    Odd: 1.0\n");

	// A document that is no map is refused.
	FString bytes;
	SDiagnostic error;
	EXPECT_FALSE(EmitDocument(Parse("[1, 2]\n"), types.Loadout, bytes, &error));
	EXPECT_TRUE(bytes.IsEmpty());
	EXPECT_FALSE(error.Message.IsEmpty());
}

// M7 decision 14: `base` is a reserved document key, so the writer puts a root `base:` after the `$`-keys and before the
// fields in every document, whatever its type (a material's, a data asset's, a table's): inheritance for more types will
// change only gathering and the schema. Its reference map is flow and keeps its bytes; a `base` below the root is an
// unknown key like any.
TEST(DocumentIOTest, ARootBaseKeyIsWrittenAfterTheDollarKeysAndBeforeTheFieldsOfEveryDocumentType)
{
	FRT_TEST_MEMORY_POOL();
	SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	EXPECT_EQ(
		Emit(
			"roughness: 0.50\n"
			"$version: 4\n"
			"albedo:\n"
			"  color: [1, 1, 1]\n"
			"base:\n"
			"  path: /Project/Матеріали/Base.frt\n"
			"  $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9\n"
			"$type: frt.Material\n",
			core_types::Get().Material),
		"$type: frt.Material\n"
		"$version: 4\n"
		"base: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9, path: /Project/Матеріали/Base.frt }\n"
		"albedo:\n"
		"  color: [ 1, 1, 1, 1 ]\n"
		"roughness: 0.5\n");
	EXPECT_EQ(
		Emit(
			"Damage: 2.50\n"
			"Zeta: 1\n"
			"base: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9 }\n"
			"$type: WalkTest.Loadout\n",
			types.Loadout),
		"$type: WalkTest.Loadout\n"
		"base: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9 }\n"
		"Damage: 2.5\n"
		"Zeta: 1\n");
	EXPECT_EQ(
		Emit(
			"Rows:\n"
			"  Rifle: { Damage: 24, base: 1 }\n"
			"Defaults: { Damage: 20 }\n"
			"base: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9 }\n"
			"$rowType: WalkTest.Row\n"
			"$type: frt.DataTable\n",
			core_types::Get().DataTable),
		"$type: frt.DataTable\n"
		"$rowType: WalkTest.Row\n"
		"base: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9 }\n"
		"Defaults:\n"
		"  Damage: 20\n"
		"Rows:\n"
		"  Rifle:\n"
		"    Damage: 24\n"
		"    base: 1\n");
}
