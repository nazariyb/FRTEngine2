// BuildCatalogView and UpdateCatalogView (Assets/Catalog/CatalogViewBuilder.h; design §10.6) over hand-made registry stores:
// which keys a table has, that its cells are the registry's values (references by the id their target has now, text once and
// folded, a primary asset's name by the registry's one rule), that a data table without rows still has its row type, what is
// an error, what a table of rows whose type cooks no tags still tells, and that a view brought up to date
// after commits is the one a whole build makes, with the tables of the touched types alone made again.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <utility>
#include <vector>

#include "Assets/Catalog/CatalogTestTypes.h"
#include "Assets/Query/QueryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "TestCommon.h"

#include "Assets/Catalog/CatalogQuery.h"
#include "Assets/Catalog/CatalogViewBuilder.h"
#include "Assets/Cook/CookMembers.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::query_test;


namespace
{
[[nodiscard]] SAssetId64 IdOf (FStringView Path)
{
	return MakeAssetId64(SAssetId { MakeProvisionalGuid(Path), 0u });
}

[[nodiscard]] STagDecl Tag (FStringView Key, ETagType Type, uint64 Bits)
{
	STagValue value;
	value.Type = Type;
	value.Bits = Bits;
	return { FString(Key), value };
}

[[nodiscard]] STagDecl Ref (FStringView Key, SAssetId64 Id)
{
	return Tag(Key, ETagType::AssetRef, Id.Value);
}

[[nodiscard]] STagDecl Decimal (FStringView Key, double Value)
{
	return { FString(Key), STagValue::FromDouble(Value) };
}

// The view as text, every cell with its text and every id: two views are the same content when these are equal.
[[nodiscard]] FString Describe (const SCatalogView& View)
{
	FString out;
	const auto describe = [&] (const SCatalogTable& Table)
	{
		out.AppendFormat(
			"table {} owner {:016x}{}\n", GetTypeName(Table.Type), Table.Owner.Value,
			Table.bRowColumns ? " columns" : "");
		for (uint32 row = 0u; row < Table.Ids.size(); ++row)
		{
			const bool bSub = !Table.SubAssets.empty() && (Table.SubAssets[row / 64u] >> (row % 64u) & 1u) != 0u;
			out.AppendFormat("  {:016x}{}", Table.Ids[row], bSub ? " sub" : "");
			for (const SCatalogColumn& column : Table.Columns)
			{
				out.AppendFormat(" {}=", column.Name);
				ForEachCatalogValue(View, column, row, [&out] (const STagValue& Value)
				{
					Value.Text.IsEmpty()
						? out.AppendFormat("{:x};", Value.Bits)
						: out.AppendFormat("'{}';", Value.Text);
				});
				const bool bPresent = (column.Present[row / 64u] >> (row % 64u) & 1u) != 0u;
				if (bPresent && (column.Type == ETagType::Name || column.Type == ETagType::String))
				{
					out.AppendFormat("({})", GetCatalogFoldedText(View, column.Cells[row]));
				}
			}
			out += "\n";
		}
		for (const SCatalogKeyId& key : Table.KeyIds)
		{
			out.AppendFormat("  key {:016x} is {:016x}\n", key.KeyHash, key.RowId);
		}
	};
	for (const SCatalogTable& table : View.Types)
	{
		describe(table);
	}
	for (const SCatalogTable& table : View.Rows)
	{
		describe(table);
	}
	return out;
}


// A store with the two mounts, the rules of an empty project, and the views of it.
class CViewWorld
{
public:
	explicit CViewWorld (FStringView Name, FStringView ProjectRules = {})
		: Tree(Name)
		, Mounts(ResolveMounts(Tree, ProjectRules))
		, Rules(Mounts)
		, CookRules(Rules, GetCurrentTarget())
	{
		Rules.LoadMountRules();
		SRegistryDelta delta;
		delta.Mounts.push_back(SMountUpsert { "Engine", false, EngineMountId });
		delta.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
		Store.Commit(std::move(delta));
	}

	static SRecordUpsert& Add (
		SRegistryDelta& Delta,
		FStringView Path,
		reflect::TypeId Type,
		std::vector<STagDecl> Tags = {})
	{
		Delta.FileUpserts.push_back(MakeFile(Path, 100u));
		SRecordUpsert& record = Delta.RecordUpserts.emplace_back(MakeRecord(Path, Type, "Test"));
		record.Tags = std::move(Tags);
		return record;
	}

	void Build (SCatalogViewData& Out)
	{
		const std::shared_ptr<const CRegistryView> view = Store.Acquire();
		CCookMembers members(*view, CookRules, false);
		BuildCatalogView(*view, members, Keys, Out);
	}

	void Update (std::initializer_list<FStringView> Changed, SCatalogViewData& InOut)
	{
		std::vector<SAssetId64> ids;
		for (const FStringView path : Changed)
		{
			ids.push_back(IdOf(path));
		}
		Update(ids, InOut);
	}

	void Update (std::span<const SAssetId64> Changed, SCatalogViewData& InOut)
	{
		const std::shared_ptr<const CRegistryView> view = Store.Acquire();
		CCookMembers members(*view, CookRules, false);
		UpdateCatalogView(*view, members, Keys, Changed, InOut);
	}

	[[nodiscard]] static CMountTable ResolveMounts (const test::rules::CRulesTree& Tree, FStringView ProjectRules)
	{
		if (!ProjectRules.IsEmpty())
		{
			Tree.WriteProjectRules(ProjectRules);
		}
		return Tree.Resolve();
	}

	test::catalog::CCatalogTestTypes Types;
	test::rules::CRulesTree Tree;
	CMountTable Mounts;
	CRulesEngine Rules;
	CStoredCookRules CookRules;
	CRegistryStore Store;
	SCookedKeys Keys = MakeCookedKeys({});
};


[[nodiscard]] FString JoinColumns (const SCatalogTable& Table)
{
	FString names;
	for (const SCatalogColumn& column : Table.Columns)
	{
		names.AppendFormat("{}{}", names.IsEmpty() ? "" : " ", column.Name);
	}
	return names;
}

[[nodiscard]] FString ReadValue (const SCatalogView& View, const SCatalogTable& Table, uint64 Id, FStringView Key)
{
	const SCatalogColumn* column = FindCatalogColumn(Table, Key);
	const std::optional<uint32> row = FindCatalogRow(Table, Id);
	if (column == nullptr || !row)
	{
		return column == nullptr ? "no column" : "no row";
	}
	FString text;
	ForEachCatalogValue(View, *column, *row, [&text] (const STagValue& Value)
	{
		text.AppendFormat("{}{}", text.IsEmpty() ? "" : ",", FormatColumnValue(Value));
	});
	return text.IsEmpty() ? FString("absent") : text;
}
}


TEST(CatalogViewBuilderTest, ATypesColumnsAreItsNameItsPrimaryNameItsCookedKeysAndWhatARuleFileLists)
{
	FRT_TEST_MEMORY_POOL();
	CViewWorld world("ViewColumns");
	ASSERT_TRUE(world.Types.IsRegistered());
	SCatalogViewData data;
	world.Build(data);
	// Nothing ships yet: every type with a cooked key has its table, so that a query on it finds nothing and not an error.
	const auto columnsOf = [&data] (reflect::TypeId Type)
	{
		const SCatalogTable* table = FindCatalogTypeTable(data.View, Type);
		return table != nullptr ? JoinColumns(*table) : FString("no table");
	};
	EXPECT_EQ(columnsOf(world.Types.Gear), "$Name Armor Weight Vendor");
	EXPECT_EQ(columnsOf(world.Types.Helmet), "$Name Armor Weight Vendor Element")
		<< "a derived type has its base's keys";
	EXPECT_EQ(columnsOf(world.Types.Shield), "$Name Element") << "its Armor has no meta::CookTag";
	EXPECT_EQ(columnsOf(world.Types.Relic), "$Name $PrimaryName Title Traits Power bCursed Holder Element Worth");
	EXPECT_EQ(columnsOf(world.Types.PlainRow), "no table")
		<< "a row type without meta::CookRowTags ships none of its tags";
	EXPECT_EQ(columnsOf(reflect::core_types::Get().Texture), "no table") << "no key of it is cooked and none is listed";

	// Cook.CookedTags of a base is its derived types' too.
	world.Keys = MakeCookedKeys(std::vector<SCookedTagsList> {
		{ world.Types.Gear, "CatalogTest.Gear", { "$Labels" } },
		{ reflect::core_types::Get().Texture, "frt.Texture", { "Width", "$Labels" } }
	});
	world.Build(data);
	EXPECT_EQ(columnsOf(world.Types.Gear), "$Name Armor Weight Vendor $Labels");
	EXPECT_EQ(columnsOf(world.Types.Helmet), "$Name Armor Weight Vendor Element $Labels");
	EXPECT_EQ(columnsOf(reflect::core_types::Get().Texture), "$Name Width $Labels");
	EXPECT_EQ(columnsOf(world.Types.Shield), "$Name Element");
}

TEST(CatalogViewBuilderTest, CellsAreTheRegistrysValuesAndAReferenceIsTheIdItsTargetHasNow)
{
	FRT_TEST_MEMORY_POOL();
	CViewWorld world("ViewCells");
	const SGuid former = MakeDerivedGuid(SGuid {}, "catalog-view", "former");
	SRegistryDelta delta;
	CViewWorld::Add(
		delta, "/Project/Boots.frt", world.Types.Gear,
		{ Int("Armor", -4), Decimal("Weight", std::numeric_limits<double>::quiet_NaN()), Name("Vendor", "Žižka") })
		.Aliases = { SAssetId { former, 0u } };
	CViewWorld::Add(delta, "/Project/Cloak.frt", world.Types.Gear, { Name("Vendor", "ŽIŽKA") });
	SRecordUpsert& relic = CViewWorld::Add(
		delta, "/Project/Crown.frt", world.Types.Relic,
		{
			STagDecl { "Title", STagValue::FromString("Стара корона") },
			Name("Traits", "Gold"),
			Name("Traits", "Old"),
			Decimal("Power", 2.5),
			Decimal("Worth", 25.0),
			query_test::Bool("bCursed", true),
			Ref("Holder", MakeAssetId64(SAssetId { former, 0u })),
			Tag("Element", ETagType::Enum, 2u),
			Int("Secret", 9)
		});
	relic.Flags = ERecordFlags::Primary;
	relic.PrimaryName = "TheCrown";
	CViewWorld::Add(delta, "/Project/Shard.frt", world.Types.Relic);
	world.Store.Commit(std::move(delta));
	SCatalogViewData data;
	world.Build(data);
	EXPECT_TRUE(data.Errors.empty());

	const SCatalogView& view = data.View;
	const SCatalogTable& gear = *FindCatalogTypeTable(view, world.Types.Gear);
	const uint64 boots = IdOf("/Project/Boots.frt").Value;
	const uint64 cloak = IdOf("/Project/Cloak.frt").Value;
	ASSERT_EQ(gear.Ids.size(), 2u);
	EXPECT_TRUE(std::is_sorted(gear.Ids.begin(), gear.Ids.end()));
	EXPECT_EQ(ReadValue(view, gear, boots, "Armor"), "-4");
	EXPECT_EQ(
		ReadValue(view, gear, boots, "Weight"),
		FormatColumnValue(STagValue::FromDouble(std::numeric_limits<double>::quiet_NaN())))
		<< "NaN is a value";
	EXPECT_EQ(ReadValue(view, gear, boots, "Vendor"), "Žižka");
	EXPECT_EQ(ReadValue(view, gear, cloak, "Armor"), "absent");
	EXPECT_EQ(ReadValue(view, gear, cloak, "Vendor"), "ŽIŽKA");
	// One spelling each, one fold for both.
	const SCatalogColumn& vendor = *FindCatalogColumn(gear, "Vendor");
	const uint64 a = vendor.Cells[*FindCatalogRow(gear, boots)];
	const uint64 b = vendor.Cells[*FindCatalogRow(gear, cloak)];
	EXPECT_NE(a & 0xFFFFFFFFu, b & 0xFFFFFFFFu);
	EXPECT_EQ(a >> 32u, b >> 32u) << "equal folds are one string";
	EXPECT_EQ(GetCatalogFoldedText(view, a), FString("Žižka").FoldCase());

	const SCatalogTable& relics = *FindCatalogTypeTable(view, world.Types.Relic);
	const uint64 crown = IdOf("/Project/Crown.frt").Value;
	EXPECT_EQ(ReadValue(view, relics, crown, "$Name"), "Crown");
	EXPECT_EQ(ReadValue(view, relics, crown, "$PrimaryName"), "TheCrown");
	EXPECT_EQ(ReadValue(view, relics, crown, "Title"), "Стара корона");
	EXPECT_EQ(ReadValue(view, relics, crown, "Traits"), "Gold,Old");
	EXPECT_EQ(ReadValue(view, relics, crown, "Worth"), "25") << "a computed tag like a field's";
	EXPECT_EQ(FindCatalogColumn(relics, "Secret"), nullptr);
	const SCatalogColumn& holder = *FindCatalogColumn(relics, "Holder");
	EXPECT_EQ(holder.Cells[*FindCatalogRow(relics, crown)], boots)
		<< "the former id is the asset's own: what a package compares";
	EXPECT_EQ(ReadValue(view, relics, IdOf("/Project/Shard.frt").Value, "Traits"), "absent");
	EXPECT_EQ(ReadValue(view, relics, IdOf("/Project/Shard.frt").Value, "$PrimaryName"), "Shard")
		<< "no name of its own: its file's stem";
}

TEST(CatalogViewBuilderTest, OnlyWhatTheCookShipsIsInTheTables)
{
	FRT_TEST_MEMORY_POOL();
	CViewWorld world("ViewShipped");
	SRegistryDelta delta;
	for (const auto& [path, rule] : std::initializer_list<std::pair<FStringView, ECookRule>> {
		{ "/Project/Auto.frt", ECookRule::Auto },
		{ "/Project/Always.frt", ECookRule::Always },
		{ "/Project/Never.frt", ECookRule::Never },
		{ "/Project/Editor.frt", ECookRule::EditorOnly },
		{ "/Project/Dev.frt", ECookRule::DevelopmentOnly }
	})
	{
		CViewWorld::Add(delta, path, world.Types.Gear).CookRule = rule;
	}
	CViewWorld::Add(delta, "/Project/Flagged.frt", world.Types.Gear).Flags = ERecordFlags::EditorOnly;
	CViewWorld::Add(delta, "/Project/TypeExcluded.frt", world.Types.Gear).Flags = ERecordFlags::TypeExcluded;
	SRecordUpsert& hidden = CViewWorld::Add(delta, "/Project/HiddenTable.frt", reflect::core_types::Get().DataTable);
	hidden.CookRule = ECookRule::Never;
	hidden.SubEntries.push_back(SSubEntryDecl { "Orc", MakeRowId("Orc"), world.Types.StatRow });
	world.Store.Commit(std::move(delta));
	SCatalogViewData data;
	world.Build(data);
	std::vector<uint64> expected { IdOf("/Project/Auto.frt").Value, IdOf("/Project/Always.frt").Value };
	std::sort(expected.begin(), expected.end());
	const SCatalogTable& gear = *FindCatalogTypeTable(data.View, world.Types.Gear);
	EXPECT_EQ(std::vector<uint64>(gear.Ids.begin(), gear.Ids.end()), expected);
	EXPECT_TRUE(data.View.Rows.empty()) << "a table that does not ship has no rows either";
	EXPECT_EQ(FindCatalogTypeTable(data.View, reflect::core_types::Get().DataTable), nullptr)
		<< "nothing of it ships and it has no cooked key";
}

TEST(CatalogViewBuilderTest, ARowTableHasItsIdsItsRowTypeAndTheKeysThatDoNotNameTheirRow)
{
	FRT_TEST_MEMORY_POOL();
	CViewWorld world("ViewRows");
	const reflect::TypeId table = reflect::core_types::Get().DataTable;
	SRegistryDelta delta;
	SRecordUpsert& stats = CViewWorld::Add(delta, "/Project/Stats.frt", table);
	stats.SubEntries.push_back(SSubEntryDecl {
		"Orc", MakeRowId("Orc"), world.Types.StatRow, ERecordFlags::None, { Int("Points", 3), Int("Cost", 9) }
	});
	stats.SubEntries.push_back(
		SSubEntryDecl { "Ent", 77u, world.Types.StatRow, ERecordFlags::None, { Int("Points", 5) } });
	SRecordUpsert& plain = CViewWorld::Add(delta, "/Project/Plain.frt", table);
	plain.SubEntries.push_back(
		SSubEntryDecl { "Low", MakeRowId("Low"), world.Types.PlainRow, ERecordFlags::None, { Int("Points", 1) } });
	plain.SubEntries.push_back(
		SSubEntryDecl { "High", 88u, world.Types.PlainRow, ERecordFlags::None, { Int("Points", 2) } });
	CViewWorld::Add(delta, "/Project/Empty.frt", table).RowType = world.Types.StatRow;
	CViewWorld::Add(delta, "/Project/Untyped.frt", table);
	world.Store.Commit(std::move(delta));
	SCatalogViewData data;
	world.Build(data);
	const SCatalogView& view = data.View;
	ASSERT_EQ(view.Rows.size(), 4u) << "every shipped table has one, rows or not";
	EXPECT_TRUE(std::is_sorted(
		view.Rows.begin(), view.Rows.end(),
		[] (const SCatalogTable& A, const SCatalogTable& B) { return A.Owner < B.Owner; }));

	const SCatalogTable& statRows = *FindCatalogRowTable(view, IdOf("/Project/Stats.frt"));
	EXPECT_EQ(statRows.Type, world.Types.StatRow);
	EXPECT_TRUE(statRows.bRowColumns);
	EXPECT_EQ(JoinColumns(statRows), "$Name Points Ratio Title Gear");
	EXPECT_EQ(ReadValue(view, statRows, 77u, "$Name"), "Ent");
	EXPECT_EQ(ReadValue(view, statRows, 77u, "Points"), "5");
	EXPECT_EQ(FindCatalogRowId(statRows, "Orc"), std::optional<uint64>(MakeRowId("Orc")));
	EXPECT_EQ(FindCatalogRowId(statRows, "Ent"), std::optional<uint64>(77u)) << "a pinned row is found by its key";
	EXPECT_EQ(FindCatalogRowId(statRows, "Elf"), std::nullopt);

	const SCatalogTable& plainRows = *FindCatalogRowTable(view, IdOf("/Project/Plain.frt"));
	EXPECT_EQ(plainRows.Type, world.Types.PlainRow);
	EXPECT_FALSE(plainRows.bRowColumns);
	EXPECT_TRUE(plainRows.Columns.empty()) << "ids only, though its Points has meta::CookTag";
	EXPECT_EQ(plainRows.Ids.size(), 2u);
	ASSERT_EQ(plainRows.KeyIds.size(), 1u);
	EXPECT_EQ(plainRows.KeyIds[0].KeyHash, MakeRowId("High"));
	EXPECT_EQ(plainRows.KeyIds[0].RowId, 88u);

	// Without rows, the type its file declares: a query on that type has the table in it, and its keys are its type's.
	const SCatalogTable& emptyRows = *FindCatalogRowTable(view, IdOf("/Project/Empty.frt"));
	EXPECT_EQ(emptyRows.Type, world.Types.StatRow);
	EXPECT_TRUE(emptyRows.bRowColumns);
	EXPECT_EQ(JoinColumns(emptyRows), "$Name Points Ratio Title Gear");
	EXPECT_TRUE(emptyRows.Ids.empty());
	EXPECT_EQ(FindCatalogRowTable(view, IdOf("/Project/Untyped.frt"))->Type, reflect::InvalidTypeId)
		<< "no row type is registered for it";
}

TEST(CatalogViewBuilderTest, ARecordWhoseComputedTagsArePendingIsAnErrorThatNamesIt)
{
	FRT_TEST_MEMORY_POOL();
	CViewWorld world("ViewPending");
	SRegistryDelta delta;
	CViewWorld::Add(
		delta, "/Project/Settled.frt", world.Types.Relic, { Decimal("Power", 1.0), Decimal("Worth", 10.0) });
	CViewWorld::Add(delta, "/Project/Pending.frt", world.Types.Relic, { Decimal("Power", 2.0) }).Flags =
		ERecordFlags::TagsPending;
	SRecordUpsert& hidden = CViewWorld::Add(delta, "/Project/PendingButNever.frt", world.Types.Relic);
	hidden.Flags = ERecordFlags::TagsPending;
	hidden.CookRule = ECookRule::Never;
	world.Store.Commit(std::move(delta));
	SCatalogViewData data;
	world.Build(data);
	ASSERT_EQ(data.Errors.size(), 1u) << "one that does not ship stops nothing";
	EXPECT_EQ(data.Errors[0].File, IdOf("/Project/Pending.frt"));
	EXPECT_EQ(data.Errors[0].Diagnostic.Severity, ESeverity::Error);
	EXPECT_EQ(data.Errors[0].Diagnostic.Subject, "/Project/Pending.frt");
	EXPECT_EQ(
		data.Errors[0].Diagnostic.Message,
		"/Project/Pending.frt cannot go into the runtime queries' view: its computed tags are still pending");

	// Its computed tags came: the error goes with the update.
	SRegistryDelta settled;
	CViewWorld::Add(
		settled, "/Project/Pending.frt", world.Types.Relic, { Decimal("Power", 2.0), Decimal("Worth", 20.0) });
	world.Store.Commit(std::move(settled));
	world.Update({ "/Project/Pending.frt" }, data);
	EXPECT_TRUE(data.Errors.empty());
	EXPECT_EQ(
		ReadValue(
			data.View, *FindCatalogTypeTable(data.View, world.Types.Relic), IdOf("/Project/Pending.frt").Value,
			"Worth"),
		"20");
}

// A snapshot of a process with another module: the registry files such a record under frt.Unknown, which is a type of this one.
TEST(CatalogViewBuilderTest, ARecordOfATypeThatIsNotRegisteredHereIsAnErrorThatNamesIt)
{
	FRT_TEST_MEMORY_POOL();
	CViewWorld world("ViewUnknownType");
	SRegistryDelta delta;
	CViewWorld::Add(delta, "/Project/Known.frt", world.Types.Gear);
	SRecordUpsert& lost = CViewWorld::Add(delta, "/Project/Lost.frt", reflect::InvalidTypeId, { Int("Armor", 4) });
	lost.AssetType = EAssetTypeIndex::DataAsset;
	lost.Pending = SPendingType { "CatalogTest.Gear", ComputeTagSchemaHash(world.Types.Gear) };
	world.Store.Commit(std::move(delta));
	SCatalogViewData data;
	world.Build(data);
	ASSERT_EQ(data.Errors.size(), 1u);
	EXPECT_EQ(data.Errors[0].File, IdOf("/Project/Lost.frt"));
	EXPECT_EQ(
		data.Errors[0].Diagnostic.Message,
		"/Project/Lost.frt cannot go into the runtime queries' view: its type is not registered in this process");
	EXPECT_EQ(FindCatalogTypeTable(data.View, world.Types.Gear)->Ids.size(), 1u);
	EXPECT_EQ(FindCatalogTypeTable(data.View, reflect::core_types::Get().Unknown), nullptr);

	// Its module came.
	ASSERT_EQ(world.Store.RefreshAllTypeTables().Bound, 1u);
	world.Update({ "/Project/Lost.frt" }, data);
	EXPECT_TRUE(data.Errors.empty());
	EXPECT_EQ(
		ReadValue(
			data.View, *FindCatalogTypeTable(data.View, world.Types.Gear), IdOf("/Project/Lost.frt").Value, "Armor"),
		"4");
}

// The registry evaluated the rule of a record while its type was unknown, and keeps the answer when the type comes.
TEST(CatalogViewBuilderTest, ARuleOfATypeCountsForARecordThatWasStoredBeforeItsTypeWasKnown)
{
	FRT_TEST_MEMORY_POOL();
	CViewWorld world("ViewLateType", "FormatVersion: 1\nRules:\n  - { Type: CatalogTest.Gear, Cook: Never }\n");
	SRegistryDelta delta;
	CViewWorld::Add(delta, "/Project/Kite.frt", world.Types.Shield);
	SRecordUpsert& late = CViewWorld::Add(delta, "/Project/Late.frt", reflect::InvalidTypeId, { Int("Armor", 4) });
	late.AssetType = EAssetTypeIndex::DataAsset;
	late.Pending = SPendingType { "CatalogTest.Gear", ComputeTagSchemaHash(world.Types.Gear) };
	world.Store.Commit(std::move(delta));
	ASSERT_EQ(world.Store.RefreshAllTypeTables().Bound, 1u);
	SCatalogViewData data;
	world.Build(data);
	EXPECT_EQ(FindCatalogTypeTable(data.View, world.Types.Shield)->Ids.size(), 1u);
	EXPECT_EQ(FindCatalogTypeTable(data.View, world.Types.Gear)->Ids.size(), 0u)
		<< "a cook asks the rules with the type it knows, and leaves it out";
}

TEST(CatalogViewBuilderTest, ACommitMakesOnlyTheTablesOfTheTypesItTouched)
{
	FRT_TEST_MEMORY_POOL();
	CViewWorld world("ViewCounters");
	const reflect::TypeId table = reflect::core_types::Get().DataTable;
	SRegistryDelta delta;
	CViewWorld::Add(delta, "/Project/Boots.frt", world.Types.Gear, { Int("Armor", 1) });
	CViewWorld::Add(delta, "/Project/Helm.frt", world.Types.Helmet, { Int("Armor", 2) });
	CViewWorld::Add(delta, "/Project/Crown.frt", world.Types.Relic, { Decimal("Power", 1.0) });
	CViewWorld::Add(delta, "/Project/A.frt", table)
		.SubEntries.push_back(SSubEntryDecl { "Orc", MakeRowId("Orc"), world.Types.StatRow });
	CViewWorld::Add(delta, "/Project/B.frt", table)
		.SubEntries.push_back(SSubEntryDecl { "Elf", MakeRowId("Elf"), world.Types.StatRow });
	world.Store.Commit(std::move(delta));
	SCatalogViewData data;
	world.Build(data);
	const auto expectBuilt =
		[&] (uint32 TypeTables, uint32 RowTables, std::initializer_list<FStringView> Changed, const char* What)
	{
		const uint32 types = data.TypeTablesBuilt;
		const uint32 rows = data.RowTablesBuilt;
		world.Update(Changed, data);
		EXPECT_EQ(data.TypeTablesBuilt - types, TypeTables) << What;
		EXPECT_EQ(data.RowTablesBuilt - rows, RowTables) << What;
		SCatalogViewData whole;
		world.Build(whole);
		EXPECT_EQ(Describe(data.View), Describe(whole.View)) << What;
	};

	SRegistryDelta one;
	CViewWorld::Add(one, "/Project/Boots.frt", world.Types.Gear, { Int("Armor", 7) });
	world.Store.Commit(std::move(one));
	const uint64 before = data.View.Revision;
	expectBuilt(1u, 0u, { "/Project/Boots.frt" }, "one value of one type: its table");
	EXPECT_NE(data.View.Revision, before);

	SRegistryDelta retyped;
	CViewWorld::Add(retyped, "/Project/Boots.frt", world.Types.Helmet, { Int("Armor", 7) });
	world.Store.Commit(std::move(retyped));
	expectBuilt(2u, 0u, { "/Project/Boots.frt" }, "an asset of another type now: the tables of both");

	SRegistryDelta rows;
	CViewWorld::Add(rows, "/Project/A.frt", table)
		.SubEntries.push_back(
			SSubEntryDecl { "Orc", MakeRowId("Orc"), world.Types.StatRow, ERecordFlags::None, { Int("Points", 1) } });
	world.Store.Commit(std::move(rows));
	expectBuilt(1u, 1u, { "/Project/A.frt" }, "one table: the tables' table and its own rows, not another's");

	SRegistryDelta removed;
	removed.FileRemoves.push_back("/Project/Crown.frt");
	removed.FileRemoves.push_back("/Project/B.frt");
	world.Store.Commit(std::move(removed));
	expectBuilt(
		2u, 0u, { "/Project/Crown.frt", "/Project/B.frt" },
		"removed: the types' tables, and the table's rows are gone");
	EXPECT_EQ(FindCatalogRowTable(data.View, IdOf("/Project/B.frt")), nullptr);

	SRegistryDelta image;
	CViewWorld::Add(image, "/Project/Rock.png", reflect::core_types::Get().Texture).CookRule = ECookRule::Never;
	world.Store.Commit(std::move(image));
	const uint64 revision = data.View.Revision;
	expectBuilt(0u, 0u, { "/Project/Rock.png" }, "nothing of it ships");
	EXPECT_EQ(data.View.Revision, revision) << "the content did not change, so nobody has to look again";
}

// A copy of a file with its meta, before the copy gets a GUID of its own: every lookup by id answers the first by path.
TEST(CatalogViewBuilderTest, OfTwoFilesWithOneGuidTheOneThatTheIdFindsIsInTheView)
{
	FRT_TEST_MEMORY_POOL();
	CViewWorld world("ViewTwins");
	SRegistryDelta delta;
	CViewWorld::Add(delta, "/Project/B.frt", world.Types.Gear, { Int("Armor", 2) });
	CViewWorld::Add(delta, "/Project/Copy.frt", world.Types.Relic, { Decimal("Power", 3.0) }).Guid =
		MakeProvisionalGuid("/Project/B.frt");
	CViewWorld::Add(delta, "/Project/Crown.frt", world.Types.Relic, { Decimal("Power", 1.0) });
	world.Store.Commit(std::move(delta));
	SCatalogViewData data;
	world.Build(data);
	const uint64 id = IdOf("/Project/B.frt").Value;
	EXPECT_EQ(ReadValue(data.View, *FindCatalogTypeTable(data.View, world.Types.Gear), id, "Armor"), "2");
	EXPECT_EQ(FindCatalogTypeTable(data.View, world.Types.Relic)->Ids.size(), 1u)
		<< "the copy is not the asset of that id";
	const auto expectWhole = [&] (const char* What)
	{
		world.Update({ "/Project/B.frt" }, data);
		SCatalogViewData whole;
		world.Build(whole);
		EXPECT_EQ(Describe(data.View), Describe(whole.View)) << What;
	};

	SRegistryDelta edited;
	CViewWorld::Add(edited, "/Project/B.frt", world.Types.Gear, { Int("Armor", 5) });
	world.Store.Commit(std::move(edited));
	expectWhole("the first one changed");
	SRegistryDelta earlier;
	CViewWorld::Add(earlier, "/Project/A.frt", world.Types.Helmet, { Int("Armor", 9) }).Guid =
		MakeProvisionalGuid("/Project/B.frt");
	world.Store.Commit(std::move(earlier));
	expectWhole("one that comes before it");
	EXPECT_EQ(ReadValue(data.View, *FindCatalogTypeTable(data.View, world.Types.Helmet), id, "Armor"), "9");
	SRegistryDelta gone;
	gone.FileRemoves.push_back("/Project/A.frt");
	gone.FileRemoves.push_back("/Project/B.frt");
	world.Store.Commit(std::move(gone));
	expectWhole("the copy alone is left");
	EXPECT_EQ(ReadValue(data.View, *FindCatalogTypeTable(data.View, world.Types.Relic), id, "Power"), "3");
}

TEST(CatalogViewBuilderTest, AViewBroughtUpToDateAfterAnyCommitsIsTheOneAWholeBuildMakes)
{
	FRT_TEST_MEMORY_POOL();
	CViewWorld world("ViewUpdates");
	const reflect::TypeId tableType = reflect::core_types::Get().DataTable;
	world.Keys =
		MakeCookedKeys(std::vector<SCookedTagsList> { { world.Types.Gear, "CatalogTest.Gear", { "$Labels" } } });
	constexpr uint64 seed = 20261223u;
	std::printf("[view] seed %llu\n", static_cast<unsigned long long>(seed));
	std::mt19937_64 random(seed);
	const auto pick = [&random] (uint32 Count) { return static_cast<uint32>(random() % Count); };
	SCatalogViewData data;
	world.Build(data);
	const uint32 commits = FRT_BUILD_DEBUG ? 120u : 400u;
	for (uint32 commit = 0u; commit < commits; ++commit)
	{
		SRegistryDelta delta;
		std::vector<SAssetId64> changed;
		std::vector<FString> paths;
		for (uint32 i = 1u + pick(4u); i > 0u; --i)
		{
			const FString path = FString::Format("/Project/A{:02}.frt", pick(40u));
			if (std::find(paths.begin(), paths.end(), path) != paths.end())
			{
				continue;
			}
			paths.push_back(path);
			changed.push_back(IdOf(path));
			const uint32 what = pick(10u);
			if (what < 2u)
			{
				delta.FileRemoves.push_back(path);
				continue;
			}
			if (what < 5u)
			{
				SRecordUpsert& record = CViewWorld::Add(delta, path, tableType);
				for (uint32 r = pick(6u); r > 0u; --r)
				{
					record.SubEntries.push_back(SSubEntryDecl {
						FString::Format("R{}", r),
						pick(3u) == 0u ? 100u + r : MakeRowId(FString::Format("R{}", r)),
						world.Types.StatRow,
						ERecordFlags::None,
						{
							Int("Points", pick(5u)),
							Ref("Gear", IdOf(FString::Format("/Project/A{:02}.frt", pick(40u))))
						}
					});
				}
				record.CookRule = pick(5u) == 0u ? ECookRule::Never : ECookRule::Auto;
				continue;
			}
			const reflect::TypeId types[] = { world.Types.Gear, world.Types.Helmet, world.Types.Relic };
			const reflect::TypeId type = types[pick(3u)];
			SRecordUpsert& record = CViewWorld::Add(delta, path, type);
			if (type == world.Types.Relic)
			{
				record.Tags = {
					STagDecl { "Title", STagValue::FromString(FString::Format("Title {} of {}", pick(50u), commit)) },
					Name("Traits", FString::Format("T{}", pick(4u))),
					Name("Traits", "Old"),
					Ref("Holder", IdOf(FString::Format("/Project/A{:02}.frt", pick(40u))))
				};
			}
			else
			{
				record.Tags = { Int("Armor", pick(9u)), Name("Vendor", pick(2u) == 0u ? "Acme" : "ACME") };
				record.RuleLabels = { FString::Format("L{}", pick(3u)) };
			}
			record.Flags = pick(9u) == 0u ? ERecordFlags::TagsPending : ERecordFlags::None;
			record.CookRule = pick(6u) == 0u ? ECookRule::EditorOnly : ECookRule::Auto;
			if (pick(12u) == 0u)
			{
				record.Aliases = { SAssetId {
					MakeDerivedGuid(SGuid {}, "catalog-view", FString::Format("former {}", pick(5u))), 0u
				} };
			}
		}
		world.Store.Commit(std::move(delta));
		world.Update(changed, data);
		SCatalogViewData whole;
		world.Build(whole);
		ASSERT_EQ(Describe(data.View), Describe(whole.View)) << "commit " << commit;
		std::vector<FString> errors;   // in one order, whichever commit found them
		std::vector<FString> wholeErrors;
		for (const SCatalogViewData::SError& error : data.Errors)
		{
			errors.push_back(error.Diagnostic.Message);
		}
		for (const SCatalogViewData::SError& error : whole.Errors)
		{
			wholeErrors.push_back(error.Diagnostic.Message);
		}
		ASSERT_EQ(errors, wholeErrors) << "commit " << commit;
		EXPECT_LE(data.Strings.size(), whole.Strings.size() * 2u + 128u * 1024u)
			<< "the strings of tables that are gone do not pile up";
	}
}
