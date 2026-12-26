// CAssetManager's metadata calls (AssetManager.h; design §10.6) over a hand-made view: GetTag for every type a field may
// have, what makes it answer false, and Query and QueryRows with their errors - refused once in the log and every time in
// OutError. What a query means is CatalogQueryTest's; that dev and a package answer alike is CatalogQueryFuzzTest's and
// DevCatalogViewTest's. The names the catalog gives primary assets are at the end.
#include <gtest/gtest.h>

#include <vector>

#include "Assets/Catalog/HandCatalogView.h"
#include "Assets/Manager/ManagerTestTypes.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Log/LogCapture.h"
#include "TestCommon.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/PrimaryAssetId.h"

using namespace frt;
using namespace frt::assets;
using test::CHandCatalogView;
using test::CStreamableTestWorld;
using test::TestGuid;
using test::TestId;
using test::manager::EFireMode;
using test::manager::SAmmoRow;
using test::manager::SCharacter;
using test::manager::SLootRow;
using test::manager::SPart;
using test::manager::SWeapon;


namespace
{
[[nodiscard]] STagValue Real (double Value)
{
	return STagValue::FromDouble(Value);
}


// Two weapons (the second without a value of any key), a character, two parts, a table of rows that ship and one of rows
// that do not.
class CQueriesWorld
{
public:
	CQueriesWorld ()
		: Manager(SAssetManagerDesc { .Catalog = &World.Catalog, .Streamable = &World.Get() })
	{
		EXPECT_TRUE(Types.IsRegistered());
		const reflect::TypeId table = reflect::core_types::Get().DataTable;
		Add(1u, Types.Weapon, "Rifle",
			{
				{ "bSilenced", { STagValue::FromBool(true) } },
				{ "Damage", { STagValue::FromInt64(42) } },
				{ "Spread", { Real(0.25) } },
				{ "FireMode", { CHandCatalogView::Enum(2u) } },
				{ "Range", { Real(350.5) } },
				{ "DisplayName", { STagValue::FromString("Гвинтівка") } },
				{ "Maker", { STagValue::FromName("Acme") } },
				{ "Traits", { STagValue::FromName("Long"), STagValue::FromName("Old") } },
				{ "Frame", { CHandCatalogView::Ref(TestId(4u)) } },
				{ "DPS", { Real(84.0) } }
			},
			"Rifle");
		Add(2u, Types.Weapon, "Musket", {}, "Musket");
		Add(3u, Types.Character, "Hero", {}, "Hero");
		Add(4u, Types.Part, "Stock", {});
		Add(5u, table, "Ammo", {}, "Ammo");
		Add(6u, table, "Loot", {}, "Loot");
		View.AddTable(TestId(5u), Types.AmmoRow);
		View.AddRow(TestId(5u), "Small", { { "Damage", { STagValue::FromInt64(3) } } });
		View.AddRow(TestId(5u), "Large", { { "Damage", { STagValue::FromInt64(9) } } });
		View.AddTable(TestId(6u), Types.LootRow);
		View.AddRow(TestId(6u), "Coin", {});
		World.Catalog.SetView(View.Finish());
	}

	void Add (
		uint32 Number,
		reflect::TypeId Type,
		FStringView Name,
		CHandCatalogView::FValues Values,
		FStringView PrimaryName = {})
	{
		const EAssetTypeIndex assetType = GetDefaultAssetType(Type);
		World.Catalog.Add(SAssetId { TestGuid(Number), 0u }, assetType, Type, FString::Format("/Project/{}.frt", Name));
		if (!PrimaryName.IsEmpty())
		{
			World.Catalog.AddPrimary(GetPrimaryAlias(assetType, Type), PrimaryName, TestId(Number));
		}
		View.AddAsset(Type, { TestId(Number), FString(Name), std::move(Values), false, FString(PrimaryName) });
	}

	test::manager::CManagerTestTypes Types;
	CHandCatalogView View;
	CStreamableTestWorld World;
	CAssetManager Manager;
};


[[nodiscard]] uint32 CountLines (const test::CLogCapture& Capture, log::ELevel Level, FStringView Text)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Level == Level && entry.Text.Contains(Text) ? 1u : 0u;
	}
	return count;
}

// A message is logged once in a process, so a test that counts one sees it in its first run only (--gtest_repeat).
[[nodiscard]] bool IsFirstRun (bool& bRan)
{
	const bool bFirst = !bRan;
	bRan = true;
	return bFirst;
}
}


TEST(AssetManagerQueriesTest, GetTagReadsAFieldOfEveryTypeIntoItsOwnType)
{
	FRT_TEST_MEMORY_POOL();
	const CQueriesWorld world;
	const CAssetManager& manager = world.Manager;
	const SAssetId64 rifle = TestId(1u);
	bool bSilenced = false;
	EXPECT_TRUE(manager.GetTag(rifle, &SWeapon::bSilenced, bSilenced));
	EXPECT_TRUE(bSilenced);
	int32 damage = 0;
	EXPECT_TRUE(manager.GetTag(rifle, &SWeapon::Damage, damage));
	EXPECT_EQ(damage, 42);
	float spread = 0.0f;
	EXPECT_TRUE(manager.GetTag(rifle, &SWeapon::Spread, spread));
	EXPECT_EQ(spread, 0.25f);
	double range = 0.0;
	EXPECT_TRUE(manager.GetTag(rifle, &SWeapon::Range, range));
	EXPECT_EQ(range, 350.5);
	EFireMode mode = EFireMode::Single;
	EXPECT_TRUE(manager.GetTag(rifle, &SWeapon::FireMode, mode));
	EXPECT_EQ(mode, EFireMode::Auto);
	FString text;
	EXPECT_TRUE(manager.GetTag(rifle, &SWeapon::DisplayName, text));
	EXPECT_EQ(text, "Гвинтівка");
	EXPECT_TRUE(manager.GetTag(rifle, &SWeapon::Maker, text));
	EXPECT_EQ(text, "Acme") << "a key of names";
	SAssetId64 frame;
	EXPECT_TRUE(manager.GetTag(rifle, &SWeapon::Frame, frame));
	EXPECT_EQ(frame, TestId(4u));
}

TEST(AssetManagerQueriesTest, GetTagIsFalseAndLeavesOutAloneForWhatIsNotThere)
{
	FRT_TEST_MEMORY_POOL();
	const CQueriesWorld world;
	test::CLogCapture capture;
	int32 damage = 7;
	EXPECT_FALSE(world.Manager.GetTag(TestId(2u), &SWeapon::Damage, damage)) << "no value";
	EXPECT_FALSE(world.Manager.GetTag(TestId(3u), &SWeapon::Damage, damage)) << "a character is no weapon";
	EXPECT_FALSE(world.Manager.GetTag(TestId(9u), &SWeapon::Damage, damage)) << "no such asset";
	EXPECT_FALSE(world.Manager.GetTag(SAssetId64 {}, &SWeapon::Damage, damage));
	EXPECT_EQ(damage, 7);
	EXPECT_EQ(CountLines(capture, log::ELevel::Error, "GetTag"), 0u) << "none of it is a mistake of the caller";
}

TEST(AssetManagerQueriesTest, GetTagOfAFieldThatDoesNotShipIsOneErrorHoweverOftenItIsRead)
{
	FRT_TEST_MEMORY_POOL();
	static bool bRan = false;
	const bool bFirst = IsFirstRun(bRan);
	const CQueriesWorld world;
	test::CLogCapture capture;
	int32 price = 7;
	for (uint32 i = 0u; i < 3u; ++i)
	{
		EXPECT_FALSE(world.Manager.GetTag(TestId(1u), &SWeapon::Price, price));
	}
	EXPECT_EQ(price, 7);
	EXPECT_EQ(
		CountLines(
			capture, log::ELevel::Error,
			"GetTag: COOK004 `Price` is not cooked for `ManagerTest.Weapon`: add `meta::CookTag`"),
		bFirst ? 1u : 0u);
}

TEST(AssetManagerQueriesTest, AQueryReplacesOutAndAnErrorEmptiesItFillsOutErrorAndIsLoggedOnce)
{
	FRT_TEST_MEMORY_POOL();
	static bool bRan = false;
	const bool bFirst = IsFirstRun(bRan);
	const CQueriesWorld world;
	std::vector<SAssetId64> ids { TestId(9u) };
	SDiagnostic error;
	error.Message = "of an earlier call";
	EXPECT_EQ(
		world.Manager.Query(SAssetQuery().OfType<SWeapon>().Where(&SWeapon::Damage, ECompare::Gt, 10), ids, &error),
		1u);
	EXPECT_EQ(ids, (std::vector<SAssetId64> { TestId(1u) }));
	EXPECT_TRUE(error.Message.IsEmpty()) << "what OutError held is no error of this query";

	test::CLogCapture capture;
	const SAssetQuery uncooked =
		SAssetQuery().OfType<SWeapon>().Where("Rating", ECompare::Gt, STagValue::FromDouble(1.0));
	for (uint32 i = 0u; i < 3u; ++i)
	{
		ids = { TestId(9u) };
		error = SDiagnostic {};
		EXPECT_EQ(world.Manager.Query(uncooked, ids, &error), 0u);
		EXPECT_TRUE(ids.empty());
		EXPECT_EQ(error.Code, Cook004) << "every time, whatever the log said before";
		EXPECT_EQ(error.Message, "`Rating` is not cooked for `ManagerTest.Weapon`: add `meta::CookTag`");
	}
	EXPECT_EQ(world.Manager.Query(uncooked, ids), 0u) << "OutError is optional";
	EXPECT_EQ(CountLines(capture, log::ELevel::Error, "Query: COOK004 `Rating` is not cooked"), bFirst ? 1u : 0u);
}

TEST(AssetManagerQueriesTest, APathNamesAnAssetOnlyWhereThePackageKeepsItsPaths)
{
	FRT_TEST_MEMORY_POOL();
	CQueriesWorld world;
	SDiagnostic error;
	const std::optional<SAssetQuery> query = SAssetQuery::Parse("type:Weapon Frame=/Project/Stock.frt", &error);
	ASSERT_TRUE(query.has_value()) << error.Message.CStr();
	std::vector<SAssetId64> ids;
	EXPECT_EQ(world.Manager.Query(*query, ids, &error), 1u) << error.Message.CStr();
	world.World.Catalog.SetPathLookup(false);
	EXPECT_EQ(world.Manager.Query(*query, ids, &error), 0u);
	EXPECT_TRUE(error.Message.Contains("PathLookup")) << error.Message.CStr();
	std::vector<SRowKey> rows;
	EXPECT_EQ(world.Manager.QueryRows(SAssetQuery().OfType<SAmmoRow>().RowsOf("/Project/Ammo.frt"), rows, &error), 0u);
	EXPECT_TRUE(error.Message.Contains("PathLookup")) << error.Message.CStr();
}

TEST(AssetManagerQueriesTest, QueryRowsAnswersTheRowsOfTypesThatCookTheirTags)
{
	FRT_TEST_MEMORY_POOL();
	const CQueriesWorld world;
	std::vector<SRowKey> rows { SRowKey { TestId(9u), 1u } };
	EXPECT_EQ(world.Manager.QueryRows(SAssetQuery().OfType<SAmmoRow>().OrderBy("Damage", false), rows), 2u);
	EXPECT_EQ(
		rows,
		(std::vector<SRowKey> {
			SRowKey { TestId(5u), MakeRowId("Large") },
			SRowKey { TestId(5u), MakeRowId("Small") }
		}));

	SDiagnostic error;
	EXPECT_EQ(world.Manager.QueryRows(SAssetQuery().OfType<SLootRow>(), rows, &error), 0u);
	EXPECT_TRUE(rows.empty());
	EXPECT_EQ(error.Code, Cook004);
	EXPECT_EQ(error.Message, "rows of `ManagerTest.LootRow` are not cooked: add `meta::CookRowTags`");
	EXPECT_EQ(world.Manager.QueryRows(SAssetQuery().OfType<SWeapon>(), rows, &error), 0u) << "assets are Query's";
	EXPECT_FALSE(error.Message.IsEmpty());
}

TEST(AssetManagerQueriesTest, AQueryBeforeTheFirstScanEndsAnswersWhatIsKnown)
{
	FRT_TEST_MEMORY_POOL();
	static bool bRan = false;
	const bool bFirst = IsFirstRun(bRan);
	CQueriesWorld world;
	world.World.Catalog.SetInitialScanComplete(false);
	test::CLogCapture capture;
	std::vector<SAssetId64> ids;
	EXPECT_EQ(world.Manager.Query(SAssetQuery().OfType<SWeapon>(), ids), 2u);
	EXPECT_EQ(world.Manager.Query(SAssetQuery().OfType<SPart>(), ids), 1u);
	EXPECT_EQ(CountLines(capture, log::ELevel::Warning, "before the initial scan was complete"), bFirst ? 1u : 0u);
}

TEST(AssetManagerQueriesTest, TheIdsOfAnAliasAreItsAssetsByNameAndNoneForAnAliasNobodyHas)
{
	FRT_TEST_MEMORY_POOL();
	const CQueriesWorld world;
	const auto namesOf = [&world] (FStringView Alias)
	{
		std::vector<SPrimaryAssetId> ids { SPrimaryAssetId {} };
		world.Manager.GetPrimaryAssetIds(Alias, ids);
		std::vector<FString> names;
		for (const SPrimaryAssetId& id : ids)
		{
			EXPECT_TRUE(id.IsValid());
			EXPECT_TRUE(world.Manager.Resolve(id).has_value());
			names.push_back(id.Name);
		}
		return names;
	};
	EXPECT_EQ(namesOf("TestWeapon"), (std::vector<FString> { "Musket", "Rifle" }));
	EXPECT_EQ(namesOf("testweapon"), (std::vector<FString> { "Musket", "Rifle" })) << "in any case";
	EXPECT_EQ(namesOf("DataTable"), (std::vector<FString> { "Ammo", "Loot" }));
	EXPECT_EQ(namesOf("InputMap"), std::vector<FString> {}) << "an alias without an asset";
	EXPECT_EQ(namesOf("NobodysAlias"), std::vector<FString> {});
	EXPECT_EQ(namesOf("TestCharacter"), (std::vector<FString> { "Hero" }));
}
