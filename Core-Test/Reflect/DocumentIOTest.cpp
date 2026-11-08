// The one `.frt` writer (Reflect/DocumentIO.h, design §3.7, §3.8, M5 decisions 14 and 15): unknown keys, a number
// without a descriptor (`1.10`) and `$note` (at the root and inside a row) survive byte for byte; scalars with a
// descriptor are re-texted canonically at their field's width and nothing else is; fields come in descriptor order,
// then unknown keys in their order; rows, keyed arrays, string maps and mappings keyed by `$`-ids (at any depth, typed or
// not) are sorted; `$`-keys lead every map at any depth; meta::Flow structs and custom values are flow; `$version` is
// written only above 1; frt.DataTable is recognised by its TypeId and its rows by `$rowType`.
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
		"Muzzle: { path: /Project/Data/Target.frt, $asset: 2d8f1e4a6b3c4d5e8f9a0b1c2d3e4f50 }\n", types.Loadout);
	EXPECT_EQ(out,
		"$type: WalkTest.Loadout\n"
		"Damage: 10.5\n"
		"Precise: 1\n"
		"Small: 7\n"
		"Big: lots\n"                    // its field cannot read it: left as written (the gatherer reports it)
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
#if FRT_WITH_EDITOR_DATA
	input += "FireModes:\n  Single: { Rate: 300.0 }\n  Auto:\n    Rate: 900\n";
#endif
	FString expected(
		"$type: WalkTest.Loadout\n"
		"$version: 3\n"
		"Modes: [ Single ]\n"
		"Recoil:\n"
		"  Yaw: 2\n");
#if FRT_WITH_EDITOR_DATA
	expected += "FireModes:\n  Auto: { Rate: 900 }\n  Single: { Rate: 300 }\n";
#endif
	expected +=
		"Counts:\n"
		"  a: 2\n"
		"  z: 1\n"
		"Unknown2: x\n"
		"Unknown1: why\n";
	EXPECT_EQ(Emit(input.View(), types.Loadout), expected);

	// The policy itself: a rule per struct path, sorted maps, flow where the type says so.
	const CEmitPolicy policy = MakeEmitPolicy(types.Loadout);
	bool bCounts = false;
	bool bTint = false;
	for (const SEmitRule& rule : policy.GetRules())
	{
		bCounts = bCounts || (rule.Path == "Counts" && rule.bSortKeys);
		bTint = bTint || (rule.Path == "Tint" && rule.bFlow);
	}
	EXPECT_TRUE(bCounts);
	EXPECT_TRUE(bTint);
	EXPECT_EQ(policy.GetRules().front().KeyOrder.front(), "DisplayName");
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
		"    Current: 1\n", types.Loadout);
	EXPECT_EQ(out,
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
		"Defaults: { Damage: 020 }\n", core_types::Get().DataTable);
	EXPECT_EQ(out,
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
