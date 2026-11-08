// Upgraders and renamed names on the document's working copy (Reflect/Upgrade.h, design §6.6, M5 decisions 26 and 27):
// a v1 document runs every upgrader to the type's version in order, each on the tree through the module handle, and
// ends at that version; a table's row type upgrades its Defaults and every row; a FormerTypeName in `$type`/`$rowType`
// and a FormerName at any depth become the current names with the redirect bit; a version above the type's runs
// nothing and is TYPE005; a failing upgrader stops the run and says why with its field path.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"
#include "Reflect/Upgrade.h"
#include "ScopedTestTypes.h"

using namespace frt;
using namespace frt::reflect;


namespace uptest
{
struct SStats
{
	int32 Weight = 1;
};

struct SWeapon
{
	float Damage = 10.f;
	float RoundsPerMinute = 600.f;
	SStats Stats;
};

struct SAmmo
{
	int32 Damage = 10;
};

struct SBroken
{
	int32 X = 0;
};

struct SSeen
{
	uint32 From = 0u;
	uint32 TypeVersion = 0u;
	uint32 Calls = 0u;
};
SSeen GSeen;

// v1 stored Dps; v2 calls it DamagePerSecond.
bool UpgradeWeaponV1 (SUpgradeContext& Ctx, SDataNodeRef Weapon)
{
	GSeen.From = Ctx.GetFromVersion();
	GSeen.TypeVersion = Ctx.GetTypeVersion();
	++GSeen.Calls;
	return !Weapon.Has("Dps") || Weapon.Rename("Dps", "DamagePerSecond");
}

// v2 stored DamagePerSecond; v3 stores per-shot Damage (§6.6's example).
bool UpgradeWeaponV2 (SUpgradeContext& /*Ctx*/, SDataNodeRef Weapon)
{
	++GSeen.Calls;
	const double dps = Weapon.GetDouble("DamagePerSecond", 0.0);
	const double rpm = Weapon.GetDouble("RoundsPerMinute", 600.0);
	Weapon.Remove("DamagePerSecond");
	return Weapon.SetDouble("Damage", dps * 60.0 / rpm);
}

// v1 rows stored Dmg; a row reads the table's Defaults through the document.
bool UpgradeAmmoV1 (SUpgradeContext& Ctx, SDataNodeRef Row)
{
	if (!Ctx.GetDocument().Find("Defaults").IsValid())
	{
		return false;
	}
	if (Row.Has("Dmg"))
	{
		Ctx.Report(ESeverity::Info, "Dmg", "renamed to Damage");
		return Row.Rename("Dmg", "Damage");
	}
	return true;
}

bool UpgradeBroken (SUpgradeContext& Ctx, SDataNodeRef /*Object*/)
{
	Ctx.Report(ESeverity::Error, "X", "cannot be upgraded");
	return false;
}

bool UpgradeSilently (SUpgradeContext& /*Ctx*/, SDataNodeRef /*Object*/)
{
	return false;
}
}

FRT_DECLARE_TYPE(uptest::SStats, "UpTest.Stats");
FRT_DECLARE_TYPE(uptest::SWeapon, "UpTest.Weapon");
FRT_DECLARE_TYPE(uptest::SAmmo, "UpTest.Ammo");
FRT_DECLARE_TYPE(uptest::SBroken, "UpTest.Broken");

FRT_REFLECT_STRUCT(uptest::SStats)
	FRT_FIELD(Weight, meta::FormerNames("Mass"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(uptest::SWeapon, meta::DataAsset, meta::Version(3), meta::FormerTypeNames("UpTest.WeaponDef"),
	meta::Upgrade(1, &uptest::UpgradeWeaponV1), meta::Upgrade(2, &uptest::UpgradeWeaponV2))
	FRT_FIELD(Damage)
	FRT_FIELD(RoundsPerMinute)
	FRT_FIELD(Stats)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(uptest::SAmmo, meta::TableRow, meta::Version(2), meta::FormerTypeNames("UpTest.OldAmmo"),
	meta::Upgrade(1, &uptest::UpgradeAmmoV1))
	FRT_FIELD(Damage)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(uptest::SBroken, meta::DataAsset, meta::Version(3), meta::Upgrade(1, &uptest::UpgradeBroken),
	meta::Upgrade(2, &uptest::UpgradeSilently))
	FRT_FIELD(X)
FRT_REFLECT_END()


namespace
{
struct SUpgradeTypes
{
	test::CScopedTestTypes Types { test::TypeDescOf<uptest::SWeapon>(), test::TypeDescOf<uptest::SAmmo>(),
		test::TypeDescOf<uptest::SBroken>() };
	TypeId Weapon = test::CScopedTestTypes::Find<uptest::SWeapon>();
	TypeId Broken = test::CScopedTestTypes::Find<uptest::SBroken>();
};

CDataTreeEdit Edit (FStringView Text)
{
	CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(ParseYaml(Text, tree, &error)) << error.Message.CStr();
	return CDataTreeEdit(tree);
}
}

TEST(UpgradeTest, AVersionOneDocumentRunsEveryUpgraderInOrderAndEndsAtTheTypesVersion)
{
	SUpgradeTypes types;
	ASSERT_TRUE(types.Types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	uptest::GSeen = {};
	CDataTreeEdit edit = Edit("$type: UpTest.Weapon\nDps: 60\nRoundsPerMinute: 600\nStats: { Mass: 2 }\n");
	const SUpgradeResult result = RunUpgraders(types.Weapon, edit, SUpgradeOptions { nullptr, "/Project/Rifle.frt" });
	EXPECT_TRUE(result.bOk);
	EXPECT_TRUE(result.bUpgraded);
	EXPECT_FALSE(result.bNewerVersion);
	EXPECT_TRUE(result.bThroughRedirect);    // Stats.Mass is Weight's former name
	EXPECT_EQ(result.FromVersion, 1u);
	EXPECT_EQ(result.ToVersion, 3u);
	EXPECT_EQ(uptest::GSeen.Calls, 2u);
	EXPECT_EQ(uptest::GSeen.From, 1u);
	EXPECT_EQ(uptest::GSeen.TypeVersion, 3u);

	const CDataTree upgraded = edit.Finish();
	EXPECT_EQ(upgraded.Find("Damage").GetText(), "6");
	EXPECT_FALSE(upgraded.Find("Dps").IsValid());
	EXPECT_FALSE(upgraded.Find("DamagePerSecond").IsValid());
	EXPECT_EQ(upgraded.Find("$version").GetText(), "3");
	EXPECT_EQ(upgraded.Find("Stats.Weight").GetText(), "2");
	EXPECT_FALSE(upgraded.Find("Stats.Mass").IsValid());

	// A v2 document runs only the second step; a current one nothing (and is left alone).
	uptest::GSeen = {};
	CDataTreeEdit v2 = Edit("$type: UpTest.Weapon\n$version: 2\nDamagePerSecond: 30\nRoundsPerMinute: 300\n");
	EXPECT_TRUE(RunUpgraders(types.Weapon, v2).bUpgraded);
	EXPECT_EQ(uptest::GSeen.Calls, 1u);
	EXPECT_EQ(v2.Finish().Find("Damage").GetText(), "6");
	CDataTreeEdit current = Edit("$type: UpTest.Weapon\n$version: 3\nDamage: 1\n");
	const SUpgradeResult none = RunUpgraders(types.Weapon, current);
	EXPECT_FALSE(none.bUpgraded);
	EXPECT_FALSE(none.bThroughRedirect);
	EXPECT_TRUE(none.Diagnostics.empty());
}

TEST(UpgradeTest, AVersionAboveTheTypesRunsNothingAndIsTYPE005)
{
	SUpgradeTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	uptest::GSeen = {};
	CDataTreeEdit edit = Edit("$type: UpTest.Weapon\n$version: 4\nDps: 60\nStats: { Mass: 2 }\n");
	const SUpgradeResult result = RunUpgraders(types.Weapon, edit, SUpgradeOptions { nullptr, "/Project/New.frt" });
	EXPECT_TRUE(result.bNewerVersion);
	EXPECT_FALSE(result.bUpgraded);
	EXPECT_EQ(uptest::GSeen.Calls, 0u);
	ASSERT_EQ(result.Diagnostics.size(), 1u);
	EXPECT_EQ(result.Diagnostics[0].Code, assets::Type005);
	EXPECT_EQ(result.Diagnostics[0].Severity, ESeverity::Warning);
	EXPECT_EQ(result.Diagnostics[0].Subject, "/Project/New.frt");
	EXPECT_EQ(result.Diagnostics[0].FieldPath, "$version");
	EXPECT_EQ(result.Diagnostics[0].Line, 2u);
	const CDataTree untouched = edit.Finish();
	EXPECT_EQ(untouched.Find("Stats.Mass").GetText(), "2");   // nothing renamed either
	EXPECT_EQ(untouched.Find("$version").GetText(), "4");

	// A version that is no positive integer is an error.
	CDataTreeEdit bad = Edit("$type: UpTest.Weapon\n$version: two\n");
	EXPECT_FALSE(RunUpgraders(types.Weapon, bad).bOk);
}

TEST(UpgradeTest, AFormerTypeNameBecomesTheCurrentNameWithTheRedirectBit)
{
	SUpgradeTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	CDataTreeEdit edit = Edit("$type: UpTest.WeaponDef\n$version: 3\nDamage: 1\n");
	const SUpgradeResult result = RunUpgraders(types.Weapon, edit);
	EXPECT_TRUE(result.bThroughRedirect);
	EXPECT_FALSE(result.bUpgraded);
	EXPECT_EQ(edit.Finish().Find("$type").GetText(), "UpTest.Weapon");
}

TEST(UpgradeTest, ATablesRowTypeUpgradesItsDefaultsAndEveryRow)
{
	SUpgradeTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	CDataTreeEdit edit = Edit(
		"$type: frt.DataTable\n"
		"$rowType: UpTest.OldAmmo\n"
		"Defaults: { Dmg: 5 }\n"
		"Rows:\n"
		"  A: { Dmg: 7 }\n"
		"  B: {}\n");
	const SUpgradeResult result = RunUpgraders(core_types::Get().DataTable, edit, SUpgradeOptions { nullptr, "/Project/Ammo.frt" });
	EXPECT_TRUE(result.bOk);
	EXPECT_TRUE(result.bUpgraded);
	EXPECT_TRUE(result.bThroughRedirect);
	EXPECT_EQ(result.ToVersion, 2u);
	const CDataTree upgraded = edit.Finish();
	EXPECT_EQ(upgraded.Find("$rowType").GetText(), "UpTest.Ammo");
	EXPECT_EQ(upgraded.Find("$rowVersion").GetText(), "2");
	EXPECT_EQ(upgraded.Find("Defaults.Damage").GetText(), "5");
	EXPECT_EQ(upgraded.Find("Rows.A.Damage").GetText(), "7");
	EXPECT_EQ(upgraded.Find("Rows.B").GetCount(), 0u);
	ASSERT_EQ(result.Diagnostics.size(), 2u);
	EXPECT_EQ(result.Diagnostics[0].FieldPath, "Defaults.Dmg");
	EXPECT_EQ(result.Diagnostics[1].FieldPath, "Rows.A.Dmg");
	EXPECT_EQ(result.Diagnostics[1].Severity, ESeverity::Info);
	EXPECT_EQ(result.Diagnostics[1].Subject, "/Project/Ammo.frt");

	// An unknown row type leaves the document alone (TYPE001 is the gatherer's).
	CDataTreeEdit unknown = Edit("$type: frt.DataTable\n$rowType: UpTest.Nothing\nRows: { A: { Dmg: 1 } }\n");
	const SUpgradeResult nothing = RunUpgraders(core_types::Get().DataTable, unknown);
	EXPECT_TRUE(nothing.bOk);
	EXPECT_FALSE(nothing.bUpgraded);
	EXPECT_EQ(unknown.Finish().Find("Rows.A.Dmg").GetText(), "1");
}

TEST(UpgradeTest, AFailingUpgraderStopsTheRunAndSaysWhy)
{
	SUpgradeTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	CDataTreeEdit edit = Edit("$type: UpTest.Broken\nX: 1\n");
	const SUpgradeResult result = RunUpgraders(types.Broken, edit);
	EXPECT_FALSE(result.bOk);
	ASSERT_EQ(result.Diagnostics.size(), 1u);
	EXPECT_EQ(result.Diagnostics[0].FieldPath, "X");
	EXPECT_EQ(result.Diagnostics[0].Message, "cannot be upgraded");
	EXPECT_FALSE(edit.Finish().Find("$version").IsValid());

	// An upgrader that fails without a word gets one said for it.
	CDataTreeEdit silent = Edit("$type: UpTest.Broken\n$version: 2\nX: 1\n");
	const SUpgradeResult quiet = RunUpgraders(types.Broken, silent);
	EXPECT_FALSE(quiet.bOk);
	ASSERT_EQ(quiet.Diagnostics.size(), 1u);
	EXPECT_TRUE(quiet.Diagnostics[0].Message.View().Contains("from version 2")) << quiet.Diagnostics[0].Message.CStr();
}
