// The Data Browser's view model (design §12.2, M5 piece L5; Assets/Registry/DataView.h). Invariants:
// - the columns are the system columns and the rows' tag keys (a row type's fields, computed tags included); a query that
//   matches nothing still shows the columns of the types it names;
// - a field with no tag (NotSearchable) is an optional slow column read from the document's tree: the binary tree the
//   Analyze cached in the DDC (no parse), else the file parsed on a worker, counted ("slow column: N files read"); its
//   value is the effective one (C++ default < a table's Defaults: < the row); a CSV table's rows read the mapped tree
//   its importer cached under MakeCsvTreeKey (never parsed as YAML; "?" without that tree);
// - a computed column of a TagsPending record says "pending", never a stale value;
// - per-column filters add predicates keyed by their column (a column named Type or Order filters like any other), a sort
//   is the query's order key over a window that follows the rows shown (it at least doubles as they scroll past it, and
//   a revision's run fetches only up to the rows last shown), and pivots open a reference's target (a row reference's
//   row too) and a record's referencers;
// - slow reads hand their trees back: a tree the LRU cannot hold is read once and shown, and a file whose bytes no longer
//   hash to the registry's content hash is not cached under it;
// - the column set and the type layouts are resolved again after a module barrier (the pool epoch moved): Core-TestGame
//   base -> field adds TestGame.Weapon's Weight column, and a rebound type's new C++ default reaches its slow cells;
// - saved views round-trip through their canonical YAML, and a save keeps the views of a file it cannot read;
// - a list with fixed columns that is sorted by name is in the order people expect from its first row to its last, and one of
//   more than kMaxPeopleSorted rows in the engine's, whichever pages were fetched when;
// - commits that stream in run the query at most four times a second, and the last of them is never missed;
// - a query that is wrong changes no row, and no query takes away what the list is limited to (SetScope, SetFilter);
// - what is wrong in one part of what is asked holds back no other part: the rows of a new scope are never those of the old;
// - a limit counts the rows that are shown, and what it leaves out is not shown.
// Core-TestGame exists in Debug and Development only: its tests skip in Release (monolithic), saying why; the slow-column
// tests use types registered through CScopedTestTypes and run in every configuration.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Browsing/BrowsingTestWorld.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Query/QueryBenchmarkGenerator.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "Reflect/ScopedTestTypes.h"
#include "TestGame/TestGame.h"

#include "Assets/AssetId.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/DataView.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Jobs/WorkerPool.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeRegistry.h"
#include "Assets/BenchmarkBudget.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;


namespace dataview
{
// A row type with a field no tag reaches, for the slow column of rows.
struct SNoteRow
{
	int32 Damage = 1;
	FString Notes = FString("none");
};
}


FRT_DECLARE_TYPE(dataview::SNoteRow, "DataViewTest.NoteRow");
FRT_REFLECT_STRUCT(dataview::SNoteRow, meta::TableRow)
	FRT_FIELD(Damage)
	FRT_FIELD(Notes, meta::NotSearchable)
FRT_REFLECT_END()


namespace dataview
{
// Fields spelled like the query's reserved words: their columns filter like any other.
struct SReservedItem
{
	int32 Type = 0;
	int32 Order = 0;
	int32 Label = 0;
};


// One stable name, two definitions (a module reloaded with another C++ default for a slow field).
struct SSlowBefore
{
	int32 Damage = 1;
	FString Notes = FString("before");
};


struct SSlowAfter
{
	int32 Damage = 1;
	FString Notes = FString("after");
};
}


FRT_DECLARE_TYPE(dataview::SReservedItem, "DataViewTest.ReservedItem");
FRT_REFLECT_STRUCT(dataview::SReservedItem, meta::DataAsset)
	FRT_FIELD(Type)
	FRT_FIELD(Order)
	FRT_FIELD(Label)
FRT_REFLECT_END()

FRT_DECLARE_TYPE(dataview::SSlowBefore, "DataViewTest.Slow");
FRT_DECLARE_TYPE(dataview::SSlowAfter, "DataViewTest.Slow");
FRT_REFLECT_STRUCT(dataview::SSlowBefore, meta::DataAsset)
	FRT_FIELD(Damage)
	FRT_FIELD(Notes, meta::NotSearchable)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(dataview::SSlowAfter, meta::DataAsset)
	FRT_FIELD(Damage)
	FRT_FIELD(Notes, meta::NotSearchable)
FRT_REFLECT_END()


namespace
{
bool Settle (jobs::CWorkerPool& Pool, CAssetRegistry& Registry)
{
	return test::WaitUntil([&]
	{
		Pool.PumpCompletions();
		Registry.Pump();
		return Registry.IsIdle();
	}, std::chrono::seconds(60));
}

std::vector<FString> ColumnKeys (const std::vector<SDataColumn>& Columns)
{
	std::vector<FString> keys;
	for (const SDataColumn& column : Columns)
	{
		keys.push_back(column.Key);
	}
	return keys;
}

bool HasColumn (const std::vector<SDataColumn>& Columns, FStringView Key, EDataColumnKind Kind)
{
	return std::any_of(
		Columns.begin(), Columns.end(),
		[&] (const SDataColumn& Column) { return Column.Key.View() == Key && Column.Kind == Kind; });
}

FString Join (const std::vector<FString>& Keys)
{
	FString text;
	for (const FString& key : Keys)
	{
		text += text.IsEmpty() ? "" : ", ";
		text += key;
	}
	return text;
}

// Every cell of the fetched rows, as a panel that shows them all draws them (slow reads are queued for each).
void DrawAll (CDataView& View, const CRegistryView& Registry)
{
	for (uint32 row = 0u; row < View.GetFetchedCount(); ++row)
	{
		for (uint32 column = 0u; column < View.GetColumns().size(); ++column)
		{
			(void)View.FormatCell(Registry, row, column);
		}
	}
}

// The cell of the row whose $Name is Name, in the column Key ("" when either is missing).
FString CellOf (CDataView& View, const CRegistryView& Registry, FStringView Name, FStringView Key)
{
	const std::optional<uint32> nameColumn = View.FindColumn("$Name");
	const std::optional<uint32> column = View.FindColumn(Key);
	if (!nameColumn || !column)
	{
		return {};
	}
	for (uint32 row = 0u; row < View.GetFetchedCount(); ++row)
	{
		if (View.FormatCell(Registry, row, *nameColumn).View() == Name)
		{
			return View.FormatCell(Registry, row, *column);
		}
	}
	return {};
}

uint32 Count (const CRegistryView& View, FStringView Query)
{
	std::vector<SRecordId> records;
	SDiagnostic error;
	const std::optional<uint32> count = View.RunText(Query, records, &error);
	EXPECT_TRUE(count.has_value()) << Query.ToStdString() << ": " << error.Message.CStr();
	return count.value_or(0u);
}
}


TEST(DataViewTest, AColumnFilterBecomesAPredicateTheQueryParserTakes)
{
	EXPECT_EQ(CDataView::MakeFilterPredicate("Damage", ">=10"), FString("Damage>=10"));
	EXPECT_EQ(CDataView::MakeFilterPredicate("Damage", " != 3 "), FString("Damage!=3"));
	EXPECT_EQ(CDataView::MakeFilterPredicate("Damage", "<= 4"), FString("Damage<=4"));
	EXPECT_EQ(CDataView::MakeFilterPredicate("DamageType", "Fire"), FString("DamageType:Fire"));
	EXPECT_EQ(CDataView::MakeFilterPredicate("Caliber", "5.56 mm"), FString("Caliber:\"5.56 mm\""));
	EXPECT_EQ(CDataView::MakeFilterPredicate("Caliber", "=\"a b\""), FString("Caliber=\"a b\""));
	EXPECT_EQ(CDataView::MakeFilterPredicate("DamageType", "in (Fire, Shock)"), FString("DamageType in (Fire, Shock)"));
	EXPECT_EQ(CDataView::MakeFilterPredicate("$Name", "Rifle"), FString("$Name:Rifle"));
	EXPECT_FALSE(CDataView::MakeFilterPredicate("Damage", "   ").has_value());
	EXPECT_FALSE(CDataView::MakeFilterPredicate("Damage", ">=").has_value());
	EXPECT_EQ(CDataView::QuoteQueryValue("say \"hi\" (x)"), FString("\"say \\\"hi\\\" (x)\""));

	// What runs: each filter parsed as one predicate, then keyed by its column, whatever its spelling.
	FString why;
	const std::optional<SQueryPredicate> ge = CDataView::ParseColumnFilter("Type", ">=2", &why);
	ASSERT_TRUE(ge.has_value()) << why.CStr();
	EXPECT_EQ(ge->Key, FString("Type")) << "a reserved query word as a column stays a column";
	EXPECT_EQ(ge->Op, ECompare::Ge);
	EXPECT_EQ(ge->Values.size(), 1u);
	const std::optional<SQueryPredicate> in = CDataView::ParseColumnFilter("Order", "in (1, \"a b\")", &why);
	ASSERT_TRUE(in.has_value()) << why.CStr();
	EXPECT_EQ(in->Key, FString("Order"));
	EXPECT_EQ(in->Op, ECompare::In);
	EXPECT_EQ(in->Values.size(), 2u);
	const std::optional<SQueryPredicate> match = CDataView::ParseColumnFilter("$Name", "Rifle", &why);
	ASSERT_TRUE(match.has_value()) << why.CStr();
	EXPECT_EQ(match->Op, ECompare::Match);
	EXPECT_FALSE(CDataView::ParseColumnFilter("Damage", "  ", &why).has_value());
	EXPECT_TRUE(why.IsEmpty()) << "a blank filter is no filter, not an error";
	EXPECT_FALSE(CDataView::ParseColumnFilter("Label", "in (1) extra", &why).has_value());
	EXPECT_FALSE(why.IsEmpty()) << "two terms are not one comparison";

	CDataView view;
	view.SetColumnFilter("Damage", ">=10");
	view.SetColumnFilter("Caliber", "5.56 mm");
	view.SetColumnFilter("Caliber", "");
	EXPECT_EQ(view.GetColumnFilters().size(), 1u) << "an empty filter removes the column's";
}

TEST(DataViewTest, AColumnSpelledLikeAReservedQueryWordFiltersLikeAnyOther)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<dataview::SReservedItem>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId item = test::CScopedTestTypes::Find<dataview::SReservedItem>();
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	SRegistryDelta delta;
	for (int32 i = 0; i < 4; ++i)
	{
		const FString path = FString::Format("/Project/Items/Item{}.frt", i);
		delta.FileUpserts.push_back(MakeFile(path.View()));
		SRecordUpsert record = MakeRecord(path.View(), item, "Document");
		record.Tags.push_back(MakeIntTag("Type", i));
		record.Tags.push_back(MakeIntTag("Order", 10 * i));
		record.Tags.push_back(MakeIntTag("Label", i % 2));
		delta.RecordUpserts.push_back(std::move(record));
	}
	store.Commit(std::move(delta));

	CDataView view;
	view.SetQuery("type:DataViewTest.ReservedItem");
	ASSERT_TRUE(view.Update(store.Live()));
	ASSERT_EQ(view.GetMatched(), 4u) << view.GetError().CStr();
	ASSERT_TRUE(view.FindColumn("Type") && view.FindColumn("Order") && view.FindColumn("Label"))
		<< Join(ColumnKeys(view.GetColumns())).CStr();

	view.SetColumnFilter("Type", ">=2");
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_TRUE(view.GetError().IsEmpty()) << view.GetError().CStr();
	EXPECT_EQ(view.GetMatched(), 2u) << "Type>=2, not a second type: term";
	view.SetColumnFilter("Type", "");
	view.SetColumnFilter("Order", "10");
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_TRUE(view.GetError().IsEmpty()) << view.GetError().CStr();
	EXPECT_EQ(view.GetMatched(), 1u) << "Order:10, not an order: option";
	view.SetColumnFilter("Order", "");
	view.SetColumnFilter("Label", "in (1)");
	view.SetSort("Order", true);
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_TRUE(view.GetError().IsEmpty()) << view.GetError().CStr();
	ASSERT_EQ(view.GetMatched(), 2u) << "Label in (1), not a label: term";
	EXPECT_EQ(view.FormatCell(store.Live(), 0u, *view.FindColumn("$Name")), FString("Item3"))
		<< "sorted by Order, descending";

	view.SetColumnFilter("Label", "in (1) extra");
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_TRUE(view.GetError().View().Contains("Label"))
		<< "the filter that is not one comparison is named: " << view.GetError().CStr();
}

TEST(DataViewTest, SavedViewsRoundTripThroughTheirCanonicalYaml)
{
	SDataViewSettings ammo;
	ammo.Name = "Ammo";
	ammo.Query = "rows type:TestGame.AmmoRow";
	ammo.Columns = { "Notes" };
	// Filters are written by column, `$`-columns first (the canonical emitter's rule), and read back in that order.
	ammo.Filters = {
		SDataColumnFilter { "$Name", "Rifle: \"x\"" },
		SDataColumnFilter { "Caliber", "5.56" },
		SDataColumnFilter { "Damage", ">=10" }
	};
	ammo.SortColumn = "Damage";
	ammo.bDescending = true;
	SDataViewSettings textures;
	textures.Name = "Big textures";
	textures.Query = "type:frt.Texture Width>=2048";
	const SDataViewSettings views[] = { textures, ammo };

	const FString text = EmitSavedViews(views);
	ASSERT_FALSE(text.IsEmpty());
	std::vector<SDataViewSettings> read;
	FString error;
	ASSERT_TRUE(ParseSavedViews(text, read, &error)) << error.CStr() << "\n" << text.CStr();
	ASSERT_EQ(read.size(), 2u) << text.CStr();
	EXPECT_EQ(read[0], ammo) << "views are sorted by name";
	EXPECT_EQ(read[1], textures);
	const SDataViewSettings sorted[] = { ammo, textures };
	EXPECT_EQ(EmitSavedViews(sorted), text) << "canonical: the order given does not matter";
	EXPECT_TRUE(text.View().StartsWith("FormatVersion: 1\nViews:\n")) << text.CStr();

	EXPECT_TRUE(ParseSavedViews("", read, &error));
	EXPECT_TRUE(read.empty());
	EXPECT_FALSE(ParseSavedViews("FormatVersion: 2\nViews: {}\n", read, &error));
	EXPECT_FALSE(ParseSavedViews("Views: [ 1, 2 ]\nFormatVersion: 1\n", read, &error));

	// A save reads the file as it is: other views are kept, the one of its name replaced, and a file it cannot read
	// is left alone (nothing to write) rather than replaced by the one view.
	SDataViewSettings later;
	later.Name = "Later";
	later.Query = "type:frt.Mesh";
	FString saved;
	std::vector<SDataViewSettings> held;
	ASSERT_TRUE(UpsertSavedView(text, later, saved, held, &error)) << error.CStr();
	EXPECT_EQ(held.size(), 3u);
	ASSERT_TRUE(ParseSavedViews(saved, read, &error));
	EXPECT_EQ(read.size(), 3u) << saved.CStr();
	SDataViewSettings ammoAgain = ammo;
	ammoAgain.Query = "rows type:TestGame.AmmoRow Damage>1";
	const FString before = saved;
	ASSERT_TRUE(UpsertSavedView(before, ammoAgain, saved, held, &error)) << error.CStr();
	ASSERT_TRUE(ParseSavedViews(saved, read, &error));
	ASSERT_EQ(read.size(), 3u) << "replaced by name";
	EXPECT_EQ(read[0], ammoAgain);
	ASSERT_TRUE(UpsertSavedView("", later, saved, held, &error)) << "no file yet: " << error.CStr();
	EXPECT_EQ(held.size(), 1u);
	const FString broken = text + "  : bad indent\n";
	EXPECT_FALSE(UpsertSavedView(broken, later, saved, held, &error));
	EXPECT_TRUE(saved.IsEmpty()) << "nothing to write over a file it cannot read";
	EXPECT_FALSE(error.IsEmpty());
}

TEST(DataViewTest, AQueryThatMatchesNothingShowsTheColumnsOfTheTypesItNames)
{
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	CDataView view;
	view.SetQuery("type:frt.Texture");
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_TRUE(view.GetError().IsEmpty()) << view.GetError().CStr();
	EXPECT_EQ(view.GetMatched(), 0u);
	const std::vector<FString> keys = ColumnKeys(view.GetColumns());
	ASSERT_GE(keys.size(), 5u);
	EXPECT_EQ(keys[0], FString("$Name"));
	EXPECT_EQ(keys[1], FString("$Path"));
	EXPECT_EQ(keys[2], FString("$Problems"));
	EXPECT_EQ(keys[3], FString("$Referencers"));
	EXPECT_TRUE(HasColumn(view.GetColumns(), "Width", EDataColumnKind::Tag)) << Join(keys).CStr();
	EXPECT_FALSE(view.Update(store.Live())) << "nothing changed: no run";

	view.SetQuery("type:frt.Texture Width>");
	view.Update(store.Live());
	EXPECT_FALSE(view.GetError().IsEmpty());
	EXPECT_GT(view.GetErrorColumn(), 0u);
}

TEST(DataViewTest, TheWindowGrowsAsRowsAreAskedForAndASortIsTheEnginesPartialSort)
{
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	constexpr uint32 Textures = 2500u;
	SRegistryDelta delta;
	for (uint32 i = 0u; i < Textures; ++i)
	{
		AddTexture(delta, FString::Format("/Project/Textures/T{:05}.png", i).View(), (i * 7919u) % Textures, 64);
	}
	store.Commit(std::move(delta));

	CDataView view;
	view.SetQuery("type:frt.Texture");
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_EQ(view.GetMatched(), Textures);
	EXPECT_EQ(view.GetRowCount(), Textures);
	EXPECT_EQ(view.GetFetchedCount(), CDataView::PageRows) << "the first page only";
	view.RequireRows(2000u);
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_GE(view.GetFetchedCount(), 2000u);
	EXPECT_EQ(view.GetMatched(), Textures);

	view.SetSort("Width", true);
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_EQ(view.GetFetchedCount(), CDataView::PageRows) << "a new order starts at the first page again";
	const uint32 width = *view.FindColumn("Width");
	EXPECT_EQ(view.FormatCell(store.Live(), 0u, width), FString::Format("{}", Textures - 1u));
	EXPECT_EQ(view.FormatCell(store.Live(), 1u, width), FString::Format("{}", Textures - 2u));

	view.SetQuery("type:frt.Texture limit:10");
	view.SetSort("", false);
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_EQ(view.GetMatched(), Textures);
	EXPECT_EQ(view.GetRowCount(), 10u) << "the query's own limit";
	EXPECT_EQ(view.GetFetchedCount(), 10u);

	// A commit moves the revision: the view runs again.
	SRegistryDelta more;
	AddTexture(more, "/Project/Textures/Extra.png", 1, 1);
	store.Commit(std::move(more));
	EXPECT_TRUE(view.Update(store.Live()));
	EXPECT_EQ(view.GetMatched(), Textures + 1u);
}

TEST(DataViewTest, TheWindowFollowsTheRowsShown)
{
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	constexpr uint32 Textures = 12000u;
	SRegistryDelta delta;
	for (uint32 i = 0u; i < Textures; ++i)
	{
		AddTexture(delta, FString::Format("/Project/Textures/T{:05}.png", i).View(), i, 64);
	}
	store.Commit(std::move(delta));

	CDataView view;
	view.SetQuery("type:frt.Texture");
	ASSERT_TRUE(view.Update(store.Live()));
	ASSERT_EQ(view.GetFetchedCount(), CDataView::PageRows);
	// Scrolling to the end, 40 rows a frame: the window at least doubles, so the runs are few.
	const uint32 runsBefore = view.GetStats().Runs;
	for (uint32 end = 40u; end <= Textures; end += 40u)
	{
		view.RequireRows(end);
		(void)view.Update(store.Live());
	}
	EXPECT_EQ(view.GetFetchedCount(), Textures);
	EXPECT_LE(view.GetStats().Runs - runsBefore, 5u) << "1k -> 2k -> 4k -> 8k -> 16k, not one run per page";

	// Back at the top, a commit runs the query again: it fetches what is shown now, not the most ever shown.
	view.RequireRows(40u);
	EXPECT_FALSE(view.Update(store.Live())) << "scrolling back needs no run";
	SRegistryDelta more;
	AddTexture(more, "/Project/Textures/Extra.png", 1, 1);
	store.Commit(std::move(more));
	view.RequireRows(40u);
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_EQ(view.GetMatched(), Textures + 1u);
	EXPECT_EQ(view.GetFetchedCount(), CDataView::PageRows);
}


namespace
{
// Count images "Їжак 0", "Їжак 1", ... in one folder. The order of the paths is another one than that of the numbers.
void AddHedgehogs (CRegistryStore& Store, uint32 Count)
{
	SRegistryDelta delta = MakeMountsDelta();
	for (uint32 i = 0u; i < Count; ++i)
	{
		AddTexture(delta, FString::Format("/Project/Їжаки/Їжак {}.png", i));
	}
	Store.Commit(std::move(delta));
}

// The names of the rows that are there, from First on.
std::vector<FString> NamesFrom (const CDataView& List, uint32 First)
{
	std::vector<FString> names;
	for (uint32 row = First; row < List.GetFetchedCount(); ++row)
	{
		SAssetData data;
		EXPECT_TRUE(List.GetView().GetRecord(List.GetRecord(row), data)) << row;
		names.emplace_back(data.Name);
	}
	return names;
}

// All rows of a list, fetched page by page as somebody scrolls down, each name read when its row was first there.
std::vector<FString> ScrollThrough (CDataView& List, const CRegistryView& View)
{
	std::vector<FString> names;
	(void)List.Update(View);
	do
	{
		const std::vector<FString> page = NamesFrom(List, static_cast<uint32>(names.size()));
		names.insert(names.end(), page.begin(), page.end());
		List.RequireRows(static_cast<uint32>(names.size()) + 1u);
	}
	while (List.Update(View) && List.GetFetchedCount() > names.size());
	return names;
}
}


TEST(DataViewTest, AListOfNamesIsInPeoplesOrderFromItsFirstRowToItsLast)
{
	FRT_TEST_MEMORY_POOL();
	constexpr uint32 kCount = 4000u;
	static_assert(kCount <= kMaxPeopleSorted && kCount > 3u * CDataView::PageRows);
	CRegistryStore store;
	AddHedgehogs(store, kCount);
	CDataView list;
	list.SetFixedColumns({ "$Name", "$Folder" });
	list.SetSort("$Name", false);
	const std::vector<FString> names = ScrollThrough(list, store.Live());
	ASSERT_EQ(names.size(), kCount);
	for (uint32 i = 0u; i < kCount; ++i)
	{
		ASSERT_EQ(names[i], FString::Format("Їжак {}", i)) << i;
	}
	list.SetSort("$Name", true);
	(void)list.Update(store.Live());
	EXPECT_EQ(NamesFrom(list, 0u).front(), "Їжак 3999");
	EXPECT_EQ(list.FormatCell(0u, 1u), "/Project/Їжаки");
}

TEST(DataViewTest, AListOfTooManyNamesIsInTheEnginesOrderAcrossEveryPage)
{
	FRT_TEST_MEMORY_POOL();
	constexpr uint32 kCount = 5000u;
	static_assert(kCount > kMaxPeopleSorted);
	CRegistryStore store;
	AddHedgehogs(store, kCount);
	std::optional<SAssetQuery> query = SAssetQuery::Parse("order:$Name");
	ASSERT_TRUE(query);
	SCompiledQuery compiled;
	ASSERT_TRUE(store.Live().Compile(*query, compiled));
	std::vector<SRecordId> records;
	ASSERT_EQ(store.Live().Run(compiled, records), kCount);
	std::vector<FString> expected;
	for (const SRecordId record : records)
	{
		SAssetData data;
		ASSERT_TRUE(store.Live().GetRecord(record, data));
		expected.emplace_back(data.Name);
	}

	CDataView list;
	list.SetFixedColumns({ "$Name" });
	list.SetSort("$Name", false);
	EXPECT_EQ(ScrollThrough(list, store.Live()), expected);

	// And so is one that is fetched at once.
	list.SetSort("$Name", true);
	(void)list.Update(store.Live());
	ASSERT_LT(list.GetFetchedCount(), kCount);
	const std::vector<FString> top = NamesFrom(list, 0u);
	list.FetchAll();
	std::ranges::reverse(expected);
	const std::vector<FString> all = NamesFrom(list, 0u);
	EXPECT_EQ(all, expected);
	EXPECT_TRUE(std::equal(top.begin(), top.end(), all.begin())) << "the rows that were there kept their places";
}

TEST(DataViewTest, ANameIsFoundInEitherCase)
{
	FRT_TEST_MEMORY_POOL();
	const test::browsing::BrowsingWorld_T world;
	CDataView list;
	list.SetFixedColumns({ "$Name" });
	for (const char* const typed : { "дерево", "ДЕРЕВО", "Дер" })
	{
		list.SetQuery(typed);
		(void)list.Update(world.View());
		EXPECT_EQ(NamesFrom(list, 0u), std::vector<FString> { "Дерево" }) << typed;
	}
}

// Another status changes no revision: the list runs again when its query asks for one, and a shown state changes anyway.
TEST(DataViewTest, AnotherStatusInVersionControlChangesWhatIsFoundAndShown)
{
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	SRegistryDelta delta;
	AddTexture(delta, "/Project/Textures/A.png", 1, 1);
	AddTexture(delta, "/Project/Textures/B.png", 1, 1);
	store.Commit(std::move(delta));
	const auto status = [] (EVcsState OfA, EVcsState OfB)
	{
		VcsMountStatus_D project;
		project.Files.insert_or_assign(FString("/Project/Textures/A.png"), VcsStatus_D { OfA, {} });
		project.Files.insert_or_assign(FString("/Project/Textures/B.png"), VcsStatus_D { OfB, {} });
		VcsSnapshot_D snapshot;
		snapshot.Mounts.resize(ProjectMountId + 1u);
		snapshot.Mounts[ProjectMountId] = std::make_shared<const VcsMountStatus_D>(std::move(project));
		return std::make_shared<const VcsSnapshot_D>(std::move(snapshot));
	};

	CDataView view;
	view.SetFixedColumns({ "$Name", "$Vcs" });
	view.SetQuery("type:frt.Texture vcs:modified");
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_EQ(view.GetMatched(), 0u) << "nothing is known";
	const std::shared_ptr<const VcsSnapshot_D> first = status(EVcsState::Modified, EVcsState::Clean);
	view.SetVcsStatus(first);
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_EQ(view.GetMatched(), 1u);
	EXPECT_EQ(CellOf(view, store.Live(), "A", "$Vcs"), "modified");
	view.SetVcsStatus(first);
	EXPECT_FALSE(view.Update(store.Live())) << "the same one";
	view.SetVcsStatus(status(EVcsState::Clean, EVcsState::Modified));
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_EQ(view.GetMatched(), 1u);
	EXPECT_EQ(CellOf(view, store.Live(), "B", "$Vcs"), "modified");

	view.SetQuery("type:frt.Texture");
	ASSERT_TRUE(view.Update(store.Live()));
	EXPECT_EQ(CellOf(view, store.Live(), "A", "$Vcs"), "clean");
	view.SetVcsStatus(status(EVcsState::Conflicted, EVcsState::Clean));
	EXPECT_FALSE(view.Update(store.Live())) << "the query does not ask for it";
	EXPECT_EQ(CellOf(view, store.Live(), "A", "$Vcs"), "conflicted");
}

TEST(DataViewTest, CommitsThatStreamInRunTheQueryAFewTimesASecond)
{
	FRT_TEST_MEMORY_POOL();
	CRegistryStore store;
	AddHedgehogs(store, 3u);
	CDataView list;
	list.SetFixedColumns({ "$Name" });
	list.SetSort("$Name", false);
	double seconds = 100.0;
	ASSERT_TRUE(list.Update(store.Live(), nullptr, seconds));
	const uint32 before = list.GetStats().Runs;
	constexpr uint32 kCommits = 30u;
	for (uint32 i = 0u; i < kCommits; ++i)
	{
		SRegistryDelta delta;
		AddTexture(delta, FString::Format("/Project/Їжаки/Новий {}.png", i));
		// The first one goes: its row must not turn into another asset's while the list waits.
		if (i == 0u)
		{
			delta.FileRemoves.emplace_back("/Project/Їжаки/Їжак 0.png");
		}
		store.Commit(std::move(delta));
		seconds += 1.0 / kCommits;
		if (!list.Update(store.Live(), nullptr, seconds) && list.GetFetchedCount() == 3u)
		{
			EXPECT_EQ(NamesFrom(list, 0u), (std::vector<FString> { "Їжак 0", "Їжак 1", "Їжак 2" }));
		}
	}
	EXPECT_LE(list.GetStats().Runs - before, 4u);
	EXPECT_GE(list.GetStats().Runs - before, 3u) << "somebody watches the list grow";
	// Nothing is committed any more, and the last one is there soon.
	(void)list.Update(store.Live(), nullptr, seconds + CDataView::kSecondsBetweenRuns);
	EXPECT_EQ(list.GetFetchedCount(), 2u + kCommits);
	EXPECT_EQ(NamesFrom(list, 0u).back(), "Новий 29");
	EXPECT_EQ(list.GetShownRevision(), store.Live().GetRevision());
	// What the user does is not held up.
	SRegistryDelta delta;
	AddTexture(delta, "/Project/Їжаки/Останній.png");
	store.Commit(std::move(delta));
	list.SetQuery("Останній");
	EXPECT_TRUE(list.Update(store.Live(), nullptr, seconds + CDataView::kSecondsBetweenRuns));
	EXPECT_EQ(list.GetFetchedCount(), 1u);
}

TEST(DataViewTest, AWrongQueryKeepsTheRowsAndNoQueryLeavesTheScope)
{
	FRT_TEST_MEMORY_POOL();
	const test::browsing::BrowsingWorld_T world;
	CDataView list;
	list.SetFixedColumns({ "$Name" });
	list.SetSort("$Name", false);
	list.SetScope(SAssetQuery().InFolder("/Project/Images", true));
	(void)list.Update(world.View());
	const std::vector<FString> all = { "Rock2", "Rock10", "Дерево", "Цегла" };
	EXPECT_EQ(NamesFrom(list, 0u), all);
	for (const char* const wrong : { "Width>", "(", "type:НемаТакого" })
	{
		list.SetQuery(wrong);
		(void)list.Update(world.View());
		EXPECT_FALSE(list.GetError().IsEmpty()) << wrong;
		EXPECT_EQ(NamesFrom(list, 0u), all) << wrong;
	}
	for (const char* const wide : { "", "Rock or type:Material", "dir:/Project/Data or Цегла", "Rock or -label:old" })
	{
		list.SetQuery(wide);
		(void)list.Update(world.View());
		EXPECT_TRUE(list.GetError().IsEmpty()) << wide << ": " << list.GetError().CStr();
		for (uint32 row = 0u; row < list.GetFetchedCount(); ++row)
		{
			SAssetData data;
			ASSERT_TRUE(world.View().GetRecord(list.GetRecord(row), data));
			EXPECT_TRUE(data.MountPath.StartsWith("/Project/Images/"))
				<< wide << ": " << FString(data.MountPath).CStr();
		}
	}
	EXPECT_EQ(NamesFrom(list, 0u), all) << "none of them has a label";

	// A filter has the last word on a row, and the count knows it.
	list.SetQuery("");
	list.SetFilter([] (const CRegistryView& View, SRecordId Record)
	{
		SAssetData data;
		return View.GetRecord(Record, data) && !data.Name.StartsWith("Rock");
	});
	(void)list.Update(world.View());
	EXPECT_EQ(NamesFrom(list, 0u), (std::vector<FString> { "Дерево", "Цегла" }));
	EXPECT_EQ(list.GetRowCount(), 2u);
	const SAssetId asked[] = {
		world.IdOf("/Project/Images/Цегла.png"), world.IdOf("/Project/Images/Rock2.png"),
		world.IdOf("/Project/Data/Ammo.frt")
	};
	EXPECT_EQ(list.FindShown(asked), std::vector<SAssetId> { asked[0] });
}

TEST(DataViewTest, WhatIsWrongInOnePartHoldsBackNoOther)
{
	FRT_TEST_MEMORY_POOL();
	const test::browsing::BrowsingWorld_T world;
	CDataView list;
	list.SetFixedColumns({ "$Name" });
	list.SetSort("$Name", false);
	list.SetScope(SAssetQuery().InFolder("/Project/Images", true));
	list.SetQuery("Rock");
	(void)list.Update(world.View());
	EXPECT_EQ(NamesFrom(list, 0u), (std::vector<FString> { "Rock2", "Rock10" }));
	list.SetQuery("Rock (");
	(void)list.Update(world.View());
	EXPECT_EQ(NamesFrom(list, 0u), (std::vector<FString> { "Rock2", "Rock10" }));
	EXPECT_EQ(list.GetShownQuery(), "Rock");

	// Another folder is opened while the text is wrong.
	list.SetScope(SAssetQuery().InFolder("/Project/Data", true));
	(void)list.Update(world.View());
	EXPECT_FALSE(list.GetError().IsEmpty());
	EXPECT_EQ(NamesFrom(list, 0u), std::vector<FString> {}) << "no rock is there";
	const SAssetId rock = world.IdOf("/Project/Images/Rock2.png");
	EXPECT_TRUE(list.FindShown({ &rock, 1u }).empty());
	list.SetScope(SAssetQuery().InFolder("/Project/Images", true));

	// A click on a header and the filter of a column count too, and a wrong filter does not take the text with it.
	list.SetSort("$Name", true);
	(void)list.Update(world.View());
	EXPECT_EQ(NamesFrom(list, 0u), (std::vector<FString> { "Rock10", "Rock2" }));
	list.SetColumnFilter("$Name", "Rock2");
	(void)list.Update(world.View());
	EXPECT_EQ(NamesFrom(list, 0u), std::vector<FString> { "Rock2" });
	EXPECT_FALSE(list.GetError().IsEmpty()) << "the text is still wrong";
	list.SetQuery("Rock10 or Rock2");
	list.SetColumnFilter("$Name", "in (a, b) c");
	(void)list.Update(world.View());
	EXPECT_FALSE(list.GetError().IsEmpty());
	EXPECT_EQ(NamesFrom(list, 0u), std::vector<FString> { "Rock2" }) << "with the filter that was right";
	EXPECT_EQ(list.GetShownQuery(), "Rock10 or Rock2");
	list.SetQuery("");
	list.SetColumnFilter("$Name", "");
	list.SetScope(SAssetQuery().InFolder("/Project/Data", true));
	(void)list.Update(world.View());
	EXPECT_TRUE(list.GetError().IsEmpty()) << list.GetError().CStr();
	EXPECT_EQ(list.GetRowCount(), 4u);
}

TEST(DataViewTest, ALimitCountsTheRowsThatAreShown)
{
	FRT_TEST_MEMORY_POOL();
	const test::browsing::BrowsingWorld_T world;
	CDataView list;
	list.SetFixedColumns({ "$Name" });
	list.SetSort("$Name", false);
	list.SetScope(SAssetQuery().InFolder("/Project/Images", true));
	list.SetQuery("limit:2");
	(void)list.Update(world.View());
	EXPECT_EQ(NamesFrom(list, 0u), (std::vector<FString> { "Rock2", "Rock10" })) << "the first of the list without it";
	const SAssetId asked[] = { world.IdOf("/Project/Images/Цегла.png"), world.IdOf("/Project/Images/Rock10.png") };
	EXPECT_EQ(list.FindShown(asked), std::vector<SAssetId> { asked[1] });

	// The first row is refused by the filter.
	list.SetFilter([] (const CRegistryView& View, SRecordId Record)
	{
		SAssetData data;
		return View.GetRecord(Record, data) && data.Name != FStringView("Rock2");
	});
	for (const char* const column : { "$Name", "" })
	{
		list.SetSort(column, false);
		for (const uint32 limit : { 1u, 2u, 3u, 4u })
		{
			list.SetQuery(FString::Format("limit:{}", limit));
			(void)list.Update(world.View());
			EXPECT_EQ(list.GetFetchedCount(), std::min(limit, 3u)) << limit;
			EXPECT_EQ(list.GetRowCount(), std::min(limit, 3u)) << limit;
			const uint32 runs = list.GetStats().Runs;
			for (uint32 frame = 0u; frame < 5u; ++frame)
			{
				list.RequireRows(list.GetRowCount());
				(void)list.Update(world.View());
			}
			EXPECT_EQ(list.GetStats().Runs, runs) << "every row is there";
		}
	}
}

TEST(DataViewTest, AListWhoseRowsWereDroppedHoldsNoViewUntilItIsUpdated)
{
	FRT_TEST_MEMORY_POOL();
	const test::browsing::BrowsingWorld_T world;
	CDataView list;
	list.SetFixedColumns({ "$Name" });
	list.SetQuery("Rock");
	ASSERT_TRUE(list.Update(world.View()));
	ASSERT_EQ(list.GetRowCount(), 2u);
	list.DropRows();
	EXPECT_EQ(list.GetRowCount(), 0u);
	EXPECT_EQ(list.GetFetchedCount(), 0u);
	EXPECT_EQ(list.GetView().GetRevision(), CRegistryView().GetRevision());
	EXPECT_FALSE(list.GetView().Find(world.IdOf("/Project/Images/Rock2.png")));
	EXPECT_TRUE(list.Update(world.View())) << "nothing changed but this";
	EXPECT_EQ(list.GetRowCount(), 2u);
}

#if FRT_WITH_DEV_TOOLS
TEST(DataViewTest, WhatIsSelectedStaysThroughASortAQueryAndARename)
{
	FRT_TEST_MEMORY_POOL();
	test::browsing::BrowsingWorld_T world;
	CDataView list;
	list.SetFixedColumns({ "$Name" });
	list.SetScope(SAssetQuery().InFolder("/Project/Images", true));
	list.SetSort("$Name", false);
	(void)list.Update(world.View());
	const auto entryOf = [&] (uint32 Row)
	{
		SAssetData data;
		(void)list.GetView().GetRecord(list.GetRecord(Row), data);
		return SelectionEntry_D { data.Id, {} };
	};
	AssetSelection_T selection;
	selection.Select({ entryOf(1u), entryOf(3u) }, 1u);   // Rock10, Цегла
	ASSERT_TRUE(selection.ApplyPending());
	const auto namesOfSelected = [&]
	{
		std::vector<FString> names;
		for (uint32 row = 0u; row < list.GetFetchedCount(); ++row)
		{
			if (selection.IsSelected(entryOf(row)))
			{
				names.push_back(NamesFrom(list, row).front());
			}
		}
		return names;
	};
	EXPECT_EQ(namesOfSelected(), (std::vector<FString> { "Rock10", "Цегла" }));
	list.SetSort("$Name", true);
	(void)list.Update(world.View());
	EXPECT_EQ(namesOfSelected(), (std::vector<FString> { "Цегла", "Rock10" }));
	list.SetQuery("Rock");
	(void)list.Update(world.View());
	EXPECT_EQ(namesOfSelected(), (std::vector<FString> { "Rock10" }));
	world.Rename("/Project/Images/Rock10.png", "/Project/Images/Валун.png");
	list.SetQuery("");
	(void)list.Update(world.View());
	EXPECT_EQ(namesOfSelected(), (std::vector<FString> { "Цегла", "Валун" }));
	EXPECT_EQ(selection.GetEntries().size(), 2u);
}
#endif

TEST(DataViewTest, AComputedColumnOfATagsPendingRecordSaysPending)
{
	FRT_TEST_MEMORY_POOL();
	using namespace frt::test::documents;
	const test::CScopedTestTypes types { test::TypeDescOf<SLoadout>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId loadout = test::CScopedTestTypes::Find<SLoadout>();
	CRegistryStore store;
	store.Commit(MakeMountsDelta());
	SRegistryDelta delta;
	delta.FileUpserts.push_back(MakeFile("/Project/Loadouts/Pending.frt"));
	SRecordUpsert pending = MakeRecord("/Project/Loadouts/Pending.frt", loadout, "Document");
	pending.Flags = ERecordFlags::TagsPending;
	pending.Tags.push_back(MakeIntTag("Weight", 4));
	delta.RecordUpserts.push_back(std::move(pending));
	delta.FileUpserts.push_back(MakeFile("/Project/Loadouts/Done.frt"));
	SRecordUpsert done = MakeRecord("/Project/Loadouts/Done.frt", loadout, "Document");
	done.Tags.push_back(MakeIntTag("Weight", 6));
	done.Tags.push_back(MakeIntTag("SlotCount", 3));
	delta.RecordUpserts.push_back(std::move(done));
	store.Commit(std::move(delta));

	CDataView view;
	view.SetQuery("type:DocTest.Loadout");
	ASSERT_TRUE(view.Update(store.Live()));
	ASSERT_EQ(view.GetMatched(), 2u) << view.GetError().CStr();
	ASSERT_TRUE(view.FindColumn("SlotCount").has_value()) << Join(ColumnKeys(view.GetColumns())).CStr();
	EXPECT_EQ(CellOf(view, store.Live(), "Pending", "SlotCount"), FString(CDataView::PendingText));
	EXPECT_EQ(CellOf(view, store.Live(), "Pending", "Weight"), FString("4"))
		<< "a column gathered on the worker is shown";
	EXPECT_EQ(CellOf(view, store.Live(), "Done", "SlotCount"), FString("3"));
	EXPECT_TRUE(HasAnyFlags(view.GetRowFlags(store.Live(), 1u), ERecordFlags::TagsPending))
		<< "rows sort by path: Done, Pending";
}

TEST(DataViewTest, ANotSearchableFieldIsReadFromTheCachedTreesAndCounted)
{
	FRT_TEST_MEMORY_POOL();
	using namespace frt::test::documents;
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Повільна колонка");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Weapons/Alpha.frt", "$type: DocTest.Weapon\nDisplayName: Alpha\nSecret: 42\n");
	tree.WriteProjectContent("Weapons/Beta.frt", "$type: DocTest.Weapon\nDisplayName: Beta\n");
	CDerivedDataCache ddc;
	FString error;
	ASSERT_TRUE(ddc.Open(tree.Tree / "ДДК", &error)) << error.CStr();
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	desc.Ddc = &ddc;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));

	CDataView view(&ddc, &pool);
	view.SetQuery("type:DocTest.Weapon");
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	ASSERT_EQ(view.GetMatched(), 2u) << view.GetError().CStr();
	EXPECT_FALSE(view.FindColumn("Secret").has_value()) << "NotSearchable: not a column until asked for";
	EXPECT_TRUE(view.FindColumn("Damage").has_value());
	ASSERT_TRUE(HasColumn(view.GetOptionalColumns(), "Secret", EDataColumnKind::Slow))
		<< Join(ColumnKeys(view.GetOptionalColumns())).CStr();

	const uint64 parses = reflect::GetYamlParseCount();
	view.ShowColumn("Secret", true);
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	ASSERT_TRUE(view.FindColumn("Secret").has_value());
	EXPECT_EQ(view.GetColumns().back().Kind, EDataColumnKind::Slow);
	EXPECT_EQ(CellOf(view, registry.Live(), "Alpha", "Secret"), FString(CDataView::LoadingText))
		<< "read on a worker: not there yet";
	DrawAll(view, registry.Live());
	EXPECT_EQ(view.GetStats().SlowInFlight + view.GetStats().SlowFilesRead, 2u)
		<< "one read per document, however often its cells are drawn";
	ASSERT_TRUE(test::WaitUntil([&]
	{
		view.Update(registry.Live(), &registry.GetMounts());
		return view.GetStats().SlowInFlight == 0u;
	}));
	EXPECT_EQ(CellOf(view, registry.Live(), "Alpha", "Secret"), FString("42"));
	EXPECT_EQ(CellOf(view, registry.Live(), "Beta", "Secret"), FString("7"))
		<< "absent from the document: the C++ default";
	const SDataViewStats stats = view.GetStats();
	EXPECT_EQ(stats.SlowFilesRead, 2u);
	EXPECT_EQ(stats.SlowFromCache, 2u) << "the binary trees the Analyze put in the DDC";
	EXPECT_EQ(stats.SlowParsed, 0u);
	EXPECT_EQ(reflect::GetYamlParseCount(), parses) << "slow columns from cached trees parse nothing";

	// A later run keeps the trees it read (the LRU): asking again reads no file.
	view.SetQuery("type:DocTest.Weapon DisplayName:Alpha");
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	EXPECT_EQ(CellOf(view, registry.Live(), "Alpha", "Secret"), FString("42"));
	EXPECT_EQ(view.GetStats().SlowFilesRead, 0u) << "the count starts again with the query, and the tree was held";

	// Without a DDC (and without a pool: at once) the file is parsed.
	CDataView uncached;
	uncached.SetQuery("type:DocTest.Weapon");
	uncached.ShowColumn("Secret", true);
	ASSERT_TRUE(uncached.Update(registry.Live(), &registry.GetMounts()));
	EXPECT_EQ(CellOf(uncached, registry.Live(), "Alpha", "Secret"), FString("42"));
	EXPECT_EQ(CellOf(uncached, registry.Live(), "Beta", "Secret"), FString("7"));
	EXPECT_EQ(uncached.GetStats().SlowParsed, 2u);
	EXPECT_EQ(reflect::GetYamlParseCount(), parses + 2u);
	registry.ShutDown();
}

TEST(DataViewTest, ASlowCellOfARowTakesTheTablesDefaultsOverTheCppDefault)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<dataview::SNoteRow>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Рядки з нотатками");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent(
		"Data/Notes.frt",
		"$type: frt.DataTable\n$rowType: DataViewTest.NoteRow\nDefaults:\n  Notes: from defaults\nRows:\n  Own: { Notes: own text }\n  Inherits: { Damage: 2 }\n");
	tree.WriteProjectContent(
		"Data/Plain.frt", "$type: frt.DataTable\n$rowType: DataViewTest.NoteRow\nRows:\n  Bare: { Damage: 3 }\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));

	CDataView view;
	view.SetQuery("rows type:DataViewTest.NoteRow");
	view.ShowColumn("Notes", true);
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	ASSERT_EQ(view.GetMatched(), 3u) << view.GetError().CStr();
	EXPECT_EQ(
		ColumnKeys(view.GetColumns()),
		(std::vector<FString> { "$Name", "$Path", "$Problems", "$Referencers", "Damage", "Notes" }));
	EXPECT_EQ(CellOf(view, registry.Live(), "Own", "Notes"), FString("own text"));
	EXPECT_EQ(CellOf(view, registry.Live(), "Inherits", "Notes"), FString("from defaults"));
	EXPECT_EQ(CellOf(view, registry.Live(), "Bare", "Notes"), FString("none"));
	EXPECT_EQ(CellOf(view, registry.Live(), "Inherits", "Damage"), FString("2"));
	EXPECT_EQ(CellOf(view, registry.Live(), "Own", "Damage"), FString("1"));
	EXPECT_EQ(view.GetStats().SlowParsed, 2u) << "two documents, each read once for its rows";

	// The rows of one table.
	view.SetQuery("table:Notes");
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	EXPECT_EQ(view.GetMatched(), 2u) << view.GetError().CStr();
	registry.ShutDown();
}


// A CSV table's rows (DataTable.Csv, claimed by a rule that names their row type) have slow cells too: the mapped tree its
// Analyze put in the DDC under MakeCsvTreeKey, read as a `.frt` table's tree is, with the C++ default for an empty cell
// and nothing parsed as YAML. A view with no DDC has no such tree, and says "?" instead of reading the CSV as YAML.
TEST(DataViewTest, ACsvTablesRowsReadTheirSlowCellsFromTheTreeItsImporterCached)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<dataview::SNoteRow>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Нотатки в CSV");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"Data/*.csv\", Importer: DataTable.Csv, Settings: { RowType: DataViewTest.NoteRow } }\n");
	tree.WriteProjectContent("Data/Notes.csv", "Key,Damage,Notes\nOwn,2,own text\nBare,3,\n");
	CDerivedDataCache ddc;
	FString error;
	ASSERT_TRUE(ddc.Open(tree.Tree / "ДДК", &error)) << error.CStr();
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	desc.Ddc = &ddc;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));

	CDataView view(&ddc, &pool);
	view.SetQuery("rows type:DataViewTest.NoteRow");
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	ASSERT_EQ(view.GetMatched(), 2u) << view.GetError().CStr();
	ASSERT_TRUE(HasColumn(view.GetOptionalColumns(), "Notes", EDataColumnKind::Slow))
		<< Join(ColumnKeys(view.GetOptionalColumns())).CStr();
	const uint64 parses = reflect::GetYamlParseCount();
	view.ShowColumn("Notes", true);
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	DrawAll(view, registry.Live());
	ASSERT_TRUE(test::WaitUntil([&]
	{
		view.Update(registry.Live(), &registry.GetMounts());
		return view.GetStats().SlowInFlight == 0u;
	}));
	EXPECT_EQ(CellOf(view, registry.Live(), "Own", "Notes"), FString("own text"));
	EXPECT_EQ(CellOf(view, registry.Live(), "Bare", "Notes"), FString("none")) << "an empty cell: the C++ default";
	EXPECT_EQ(CellOf(view, registry.Live(), "Own", "Damage"), FString("2"));
	const SDataViewStats stats = view.GetStats();
	EXPECT_EQ(stats.SlowFilesRead, 1u) << "one table, read once for both rows";
	EXPECT_EQ(stats.SlowFromCache, 1u) << "the mapped tree the importer put in the DDC";
	EXPECT_EQ(stats.SlowParsed, 0u);
	EXPECT_EQ(stats.SlowUnreadable, 0u);
	EXPECT_EQ(reflect::GetYamlParseCount(), parses) << "a CSV is never parsed as YAML";

	CDataView uncached;
	uncached.SetQuery("rows type:DataViewTest.NoteRow");
	uncached.ShowColumn("Notes", true);
	ASSERT_TRUE(uncached.Update(registry.Live(), &registry.GetMounts()));
	EXPECT_EQ(CellOf(uncached, registry.Live(), "Own", "Notes"), FString("?")) << "no DDC, no mapped tree";
	EXPECT_EQ(uncached.GetStats().SlowParsed, 0u);
	EXPECT_EQ(reflect::GetYamlParseCount(), parses);
	registry.ShutDown();
}

// A CSV table whose mapped tree is no longer in the DDC (garbage collection trimmed it; a tree-cache version bump, a row
// type whose fields changed or a table analyzed with no DDC miss alike) gets it back without an edit: the view asks for
// the table to be analyzed again (SetAnalyzeAgain: the editor's CAssetRegistry::RequestAnalyze), shows "..." meanwhile,
// and reads once more after the registry's commit. A view that cannot ask says "?".
TEST(DataViewTest, ACsvTableWhoseTreeLeftTheDdcIsAnalyzedAgainAndShowsItsSlowCells)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<dataview::SNoteRow>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Нотатки після прибирання");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"Data/*.csv\", Importer: DataTable.Csv, Settings: { RowType: DataViewTest.NoteRow } }\n");
	tree.WriteProjectContent("Data/Notes.csv", "Key,Damage,Notes\nOwn,2,own text\nBare,3,\n");
	CDerivedDataCache ddc;
	FString error;
	ASSERT_TRUE(ddc.Open(tree.Tree / "ДДК", &error)) << error.CStr();
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	desc.Ddc = &ddc;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	const SDdcGcResult gc = ddc.CollectGarbage(0u);
	ASSERT_GE(gc.RecordsEvicted, 1u) << "the mapped tree is trimmed";
	const auto readAll = [&] (CDataView& View)
	{
		ASSERT_TRUE(View.Update(registry.Live(), &registry.GetMounts()));
		DrawAll(View, registry.Live());
		ASSERT_TRUE(test::WaitUntil([&]
		{
			View.Update(registry.Live(), &registry.GetMounts());
			return View.GetStats().SlowInFlight == 0u;
		}));
	};

	CDataView unable(&ddc, &pool);
	unable.SetQuery("rows type:DataViewTest.NoteRow");
	unable.ShowColumn("Notes", true);
	readAll(unable);
	EXPECT_EQ(CellOf(unable, registry.Live(), "Own", "Notes"), FString("?")) << "no one to ask: the tree is not there";

	uint32 asked = 0u;
	CDataView view(&ddc, &pool);
	view.SetAnalyzeAgain([&] (FStringView MountPath)
	{
		++asked;
		EXPECT_EQ(MountPath, FStringView("/Project/Data/Notes.csv"));
		return registry.RequestAnalyze(MountPath);
	});
	view.SetQuery("rows type:DataViewTest.NoteRow");
	view.ShowColumn("Notes", true);
	readAll(view);
	EXPECT_EQ(CellOf(view, registry.Live(), "Own", "Notes"), FString(CDataView::LoadingText))
		<< "the table is being analyzed again";
	EXPECT_EQ(CellOf(view, registry.Live(), "Bare", "Notes"), FString(CDataView::LoadingText));
	EXPECT_EQ(asked, 1u) << "once per table, however many rows and draws";

	EXPECT_TRUE(Settle(pool, registry));
	EXPECT_TRUE(test::WaitUntil([&]
	{
		pool.PumpCompletions();
		view.Update(registry.Live(), &registry.GetMounts());
		DrawAll(view, registry.Live());
		return CellOf(view, registry.Live(), "Own", "Notes") == FString("own text");
	})) << CellOf(view, registry.Live(), "Own", "Notes").CStr();
	EXPECT_EQ(CellOf(view, registry.Live(), "Bare", "Notes"), FString("none"));
	EXPECT_EQ(asked, 1u);
	EXPECT_EQ(view.GetStats().SlowParsed, 0u) << "a CSV is never parsed as YAML";
	registry.ShutDown();
}

TEST(DataViewTest, ATreeTheCacheCannotHoldIsReadOnceAndShown)
{
	FRT_TEST_MEMORY_POOL();
	using namespace frt::test::documents;
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Завеликі дерева");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Weapons/Alpha.frt", "$type: DocTest.Weapon\nDisplayName: Alpha\nSecret: 42\n");
	tree.WriteProjectContent("Weapons/Beta.frt", "$type: DocTest.Weapon\nDisplayName: Beta\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));

	// A tree cache of one byte holds no tree: every read is handed back to the view, which keeps it until it is used.
	CDataView view(nullptr, &pool, 1u);
	view.SetQuery("type:DocTest.Weapon");
	view.ShowColumn("Secret", true);
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	ASSERT_EQ(view.GetMatched(), 2u) << view.GetError().CStr();
	DrawAll(view, registry.Live());
	ASSERT_TRUE(test::WaitUntil([&]
	{
		view.Update(registry.Live(), &registry.GetMounts());
		DrawAll(view, registry.Live());
		return CellOf(view, registry.Live(), "Alpha", "Secret") == FString("42")
			&& CellOf(view, registry.Live(), "Beta", "Secret") == FString("7");
	}, std::chrono::seconds(30)))
		<< "a tree the LRU does not hold is shown: " << CellOf(view, registry.Live(), "Alpha", "Secret").CStr();
	for (int frame = 0; frame < 20; ++frame)
	{
		view.Update(registry.Live(), &registry.GetMounts());
		DrawAll(view, registry.Live());
	}
	EXPECT_EQ(view.GetStats().SlowInFlight, 0u) << "not read again every frame";
	EXPECT_EQ(view.GetStats().SlowParsed, 2u) << "each document read once";

	// Without a pool (at once): the cell resolves in the same call.
	CDataView direct(nullptr, nullptr, 1u);
	direct.SetQuery("type:DocTest.Weapon");
	direct.ShowColumn("Secret", true);
	ASSERT_TRUE(direct.Update(registry.Live(), &registry.GetMounts()));
	EXPECT_EQ(CellOf(direct, registry.Live(), "Alpha", "Secret"), FString("42"));
	EXPECT_EQ(direct.GetStats().SlowParsed, 1u);
	registry.ShutDown();
}

TEST(DataViewTest, AFileChangedOnDiskIsNotReadUnderItsOldContentHash)
{
	FRT_TEST_MEMORY_POOL();
	using namespace frt::test::documents;
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Змінений файл");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	constexpr FStringLiteral Original = "$type: DocTest.Weapon\nDisplayName: Alpha\nSecret: 42\n";
	tree.WriteProjectContent("Weapons/Alpha.frt", Original);
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));

	// Edited after the scan, before the registry rescans it (nothing pumps it here): the view holds the old hash.
	tree.WriteProjectContent("Weapons/Alpha.frt", "$type: DocTest.Weapon\nDisplayName: Alpha\nSecret: 99\n");
	CDataView view;
	view.SetQuery("type:DocTest.Weapon");
	view.ShowColumn("Secret", true);
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	ASSERT_EQ(view.GetMatched(), 1u) << view.GetError().CStr();
	EXPECT_EQ(view.FormatCell(registry.Live(), 0u, *view.FindColumn("Secret")), FString(CDataView::LoadingText))
		<< "bytes that no longer hash to the record's content are not shown as it";
	EXPECT_EQ(view.GetStats().SlowParsed, 0u);

	// Back to the scanned bytes: the next run reads them, and nothing of the edit was cached under the old hash.
	tree.WriteProjectContent("Weapons/Alpha.frt", Original);
	view.SetQuery("type:DocTest.Weapon DisplayName:Alpha");
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	EXPECT_EQ(view.FormatCell(registry.Live(), 0u, *view.FindColumn("Secret")), FString("42"));
	registry.ShutDown();
}

TEST(DataViewTest, ASlowCellTakesAReboundTypesNewCppDefaultAfterABarrier)
{
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes before { test::TypeDescOf<dataview::SSlowBefore>() };
	ASSERT_TRUE(before.IsRegistered());
	const reflect::TypeId type = test::CScopedTestTypes::Find<dataview::SSlowBefore>();
	const test::rules::CRulesTree tree("Новий типовий");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Data/Plain.frt", "$type: DataViewTest.Slow\nDamage: 2\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));

	CDataView view(nullptr, &pool);
	view.SetQuery("type:DataViewTest.Slow");
	view.ShowColumn("Notes", true);
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	ASSERT_EQ(view.GetMatched(), 1u) << view.GetError().CStr();
	const auto notes = [&]
	{
		FString cell;
		(void)test::WaitUntil([&]
		{
			view.Update(registry.Live(), &registry.GetMounts());
			cell = view.FormatCell(registry.Live(), 0u, view.FindColumn("Notes").value_or(0u));
			return cell != FString(CDataView::LoadingText);
		}, std::chrono::seconds(30));
		return cell;
	};
	EXPECT_EQ(notes(), FString("before")) << "absent from the document: the C++ default";

	// The module barrier: the type released and registered again with another default, and the pool epoch moved. The
	// view drops the layouts it resolved (the C++ defaults tree among them) and resolves them again.
	before.Release();
	test::CScopedTestTypes after { test::TypeDescOf<dataview::SSlowAfter>() };
	ASSERT_TRUE(after.IsRegistered());
	ASSERT_EQ(test::CScopedTestTypes::Find<dataview::SSlowAfter>(), type) << "the same name rebinds the same TypeId";
	const uint32 resolves = view.GetStats().LayoutResolves;
	(void)pool.BumpEpoch();
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	EXPECT_EQ(view.GetStats().LayoutResolves, resolves + 1u);
	EXPECT_EQ(notes(), FString("after")) << "the rebound type's C++ default, not the layout cached before the barrier";
	registry.ShutDown();
}


#if !FRT_MONOLITHIC
namespace
{
using namespace frt::test_game;

::testing::AssertionResult IsTestGameBuilt ()
{
	std::error_code ec;
	const std::filesystem::path file = GetModuleFile(GetTestBinariesDir(), ModuleName);
	return std::filesystem::is_regular_file(file, ec)
		? ::testing::AssertionSuccess()
		: (::testing::AssertionFailure() << FString::FromPath(file).CStr()
			<< " is not built: build Core-TestGame (it builds with Core-Test)");
}


// Core-TestGame loaded through CGameModule as the engine loads a game, with its own pool.
struct SGame
{
	SGame ()
		: Environment("FRT_TEST_GAME_VARIANT", "base")
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u })
		, Module(&Pool)
	{
		Module.SetQuiet(true);
	}

	::testing::AssertionResult Load (FStringView Variant)
	{
		platform::SetEnvironmentValue("FRT_TEST_GAME_VARIANT", Variant);
		if (!Module.Load(ModuleName, GetTestBinariesDir()))
		{
			return ::testing::AssertionFailure() << Module.GetLoadError().CStr();
		}
		if (Module.GetRefusedTypeCount() != 0u)
		{
			return ::testing::AssertionFailure() << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
		}
		return ::testing::AssertionSuccess();
	}

	test::CScopedEnvironment Environment;
	jobs::CWorkerPool Pool;
	const CCoreModuleReleaseListener Core;
	CGameModule Module;
};


void WriteGameFixture (const test::rules::CRulesTree& Tree)
{
	Tree.WriteEngineRules("FormatVersion: 1\n");
	Tree.WriteProjectRules("FormatVersion: 1\n");
	const FString ammo = MakeProvisionalGuid("/Project/Data/Ammo.frt").ToString();
	const FString rifle = MakeProvisionalGuid("/Project/Weapons/Rifle.frt").ToString();
	Tree.WriteProjectContent(
		"Weapons/Rifle.frt",
		FString::Format(
			"$type: TestGame.Weapon\n$version: 2\nDamage: 12\nDamageType: Fire\nSpareAmmo: {{ $asset: {}, row: Rifle556 }}\n",
			ammo).View());
	Tree.WriteProjectContent(
		"Data/Ammo.frt",
		"$type: frt.DataTable\n$rowType: TestGame.AmmoRow\nRows:\n  Rifle556: { Damage: 9, Caliber: \"5.56\" }\n  Pistol9: { Speed: 250 }\n");
	Tree.WriteProjectContent(
		"Gadgets/Grapple.frt",
		FString::Format(
			"$type: TestGame.Gadget\nCharges: 5\nWeapon: {{ $asset: {}, path: /Project/Weapons/Rifle.frt }}\n", rifle)
			.View());
}
}


TEST(DataViewTest, TheRowsOfATestGameRowTypeShowItsFieldsAsColumnsAndPivot)
{
	ASSERT_TRUE(IsTestGameBuilt());
	const test::rules::CRulesTree tree("Огляд даних");
	WriteGameFixture(tree);
	SGame game;
	ASSERT_TRUE(game.Load("base"));
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &game.Pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(game.Pool, registry));
	const CRegistryView& live = registry.Live();

	CDataView view(nullptr, &game.Pool);
	view.SetQuery("rows type:TestGame.AmmoRow");
	ASSERT_TRUE(view.Update(live, &registry.GetMounts()));
	ASSERT_EQ(view.GetMatched(), 2u) << view.GetError().CStr();
	EXPECT_EQ(
		ColumnKeys(view.GetColumns()),
		(std::vector<FString> { "$Name", "$Path", "$Problems", "$Referencers", "Damage", "Speed", "Caliber" }));
	EXPECT_EQ(CellOf(view, live, "Rifle556", "Damage"), FString("9"));
	EXPECT_EQ(CellOf(view, live, "Pistol9", "Damage"), FString("10")) << "the C++ default";
	EXPECT_EQ(CellOf(view, live, "Pistol9", "Speed"), FString("250"));
	EXPECT_EQ(CellOf(view, live, "Rifle556", "Caliber"), FString("5.56"));
	EXPECT_EQ(CellOf(view, live, "Rifle556", "$Path"), FString("/Project/Data/Ammo.frt#Rifle556"));
	EXPECT_EQ(CellOf(view, live, "Rifle556", "$Referencers"), FString("1")) << "the rifle's SpareAmmo";

	// Filters and the sort go through the query engine.
	view.SetColumnFilter("Damage", ">=10");
	ASSERT_TRUE(view.Update(live, &registry.GetMounts()));
	ASSERT_EQ(view.GetMatched(), 1u) << view.GetError().CStr();
	EXPECT_EQ(view.FormatCell(live, 0u, *view.FindColumn("$Name")), FString("Pistol9"));
	view.SetColumnFilter("Damage", ">=abc");
	ASSERT_TRUE(view.Update(live, &registry.GetMounts()));
	EXPECT_FALSE(view.GetError().IsEmpty()) << "an integer column compared with text";
	EXPECT_TRUE(view.FindColumn("Damage").has_value())
		<< "the columns stay, so the filter can be fixed where it was typed";
	view.SetColumnFilter("Damage", "");
	view.SetSort("Damage", false);
	ASSERT_TRUE(view.Update(live, &registry.GetMounts()));
	ASSERT_EQ(view.GetMatched(), 2u);
	EXPECT_EQ(view.FormatCell(live, 0u, *view.FindColumn("$Name")), FString("Rifle556")) << "Damage 9 before 10";

	// Referencers opens ref:...; a reference cell opens its target.
	const SRecordId rifle556 = view.GetRecord(0u);
	EXPECT_EQ(CDataView::MakeReferencersQuery(live, rifle556), FString("ref:/Project/Data/Ammo.frt#Rifle556"));
	EXPECT_EQ(Count(live, CDataView::MakeReferencersQuery(live, rifle556).View()), 1u);
	const FString openRow = CDataView::MakeOpenQuery(live, rifle556);
	EXPECT_EQ(openRow, FString("table:/Project/Data/Ammo.frt $Name=Rifle556"));
	EXPECT_EQ(Count(live, openRow.View()), 1u);

	view.SetSort("", false);
	view.SetQuery("type:TestGame.Gadget");
	ASSERT_TRUE(view.Update(live, &registry.GetMounts()));
	ASSERT_EQ(view.GetMatched(), 1u) << view.GetError().CStr();
	const std::optional<uint32> weapon = view.FindColumn("Weapon");
	ASSERT_TRUE(weapon.has_value()) << Join(ColumnKeys(view.GetColumns())).CStr();
	EXPECT_EQ(view.FormatCell(live, 0u, *weapon), FString("Rifle")) << "a reference by its target's name";
	const std::optional<SRecordId> target = view.FindReferenceTarget(live, 0u, *weapon);
	ASSERT_TRUE(target.has_value());
	EXPECT_EQ(*target, FindRecord(live, "/Project/Weapons/Rifle.frt"));
	const FString open = CDataView::MakeOpenQuery(live, *target);
	EXPECT_EQ(open, FString("type=TestGame.Weapon $Path=/Project/Weapons/Rifle.frt"));
	std::vector<SRecordId> opened;
	ASSERT_EQ(live.RunText(open, opened), std::optional<uint32>(1u));
	EXPECT_EQ(opened[0], *target);

	// A data asset's enum by name, its computed tag (gathered on the worker) and units.
	view.SetQuery("type:TestGame.Weapon");
	ASSERT_TRUE(view.Update(live, &registry.GetMounts()));
	EXPECT_EQ(CellOf(view, live, "Rifle", "DamageType"), FString("Fire"));
	EXPECT_EQ(CellOf(view, live, "Rifle", "DPS"), FString("120"));
	// A row reference by its table and row, opening the row.
	EXPECT_EQ(CellOf(view, live, "Rifle", "SpareAmmo"), FString("Ammo#Rifle556"));
	const std::optional<uint32> spareAmmo = view.FindColumn("SpareAmmo");
	ASSERT_TRUE(spareAmmo.has_value()) << Join(ColumnKeys(view.GetColumns())).CStr();
	ASSERT_EQ(view.GetMatched(), 1u);
	const std::optional<SRecordId> row = view.FindReferenceTarget(live, 0u, *spareAmmo);
	ASSERT_TRUE(row.has_value()) << "a row reference is a link";
	EXPECT_EQ(*row, FindRecord(live, "/Project/Data/Ammo.frt#Rifle556"));
	EXPECT_EQ(Count(live, CDataView::MakeOpenQuery(live, *row).View()), 1u);
	registry.ShutDown();
}

TEST(DataViewTest, TheColumnSetIsResolvedAgainAfterABaseToFieldReload)
{
	ASSERT_TRUE(IsTestGameBuilt());
	const test::rules::CRulesTree tree("Перезавантаження колонок");
	WriteGameFixture(tree);
	SGame game;
	ASSERT_TRUE(game.Load("base"));
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &game.Pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(game.Pool, registry));

	CDataView view(nullptr, &game.Pool);
	view.SetQuery("type:TestGame.Weapon");
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()));
	ASSERT_EQ(view.GetMatched(), 1u) << view.GetError().CStr();
	EXPECT_FALSE(view.FindColumn("Weight").has_value());
	EXPECT_TRUE(view.FindColumn("Damage").has_value());
	const uint32 resolves = view.GetStats().LayoutResolves;

	// The field variant adds a searchable Weight to TestGame.Weapon: the barrier moves the pool epoch, and the view
	// resolves its layout again, then shows the new column once the registry has gathered the type again.
	ASSERT_TRUE(game.Load("field"));
	ASSERT_TRUE(view.Update(registry.Live(), &registry.GetMounts()))
		<< "the epoch moved: the view runs again before any commit";
	EXPECT_EQ(view.GetStats().LayoutResolves, resolves + 1u);
	ASSERT_TRUE(Settle(game.Pool, registry));
	view.Update(registry.Live(), &registry.GetMounts());
	ASSERT_EQ(view.GetMatched(), 1u) << view.GetError().CStr();
	ASSERT_TRUE(view.FindColumn("Weight").has_value()) << Join(ColumnKeys(view.GetColumns())).CStr();
	EXPECT_EQ(view.FormatCell(registry.Live(), 0u, *view.FindColumn("Weight")), FString("5"));
	EXPECT_EQ(view.GetStats().LayoutResolves, resolves + 1u);
	registry.ShutDown();
}
#else
TEST(DataViewTest, TheRowsOfATestGameRowTypeShowItsFieldsAsColumnsAndPivot)
{
	GTEST_SKIP() << "Core-TestGame is a game DLL: Release links the game in (monolithic) and loads none";
}

TEST(DataViewTest, TheColumnSetIsResolvedAgainAfterABaseToFieldReload)
{
	GTEST_SKIP() << "Core-TestGame is a game DLL: Release links the game in (monolithic) and loads none";
}
#endif


// ---- The frame cost of a large result (§12.2: "virtualized rows (500k-row result: frame cost reported)") ----


namespace
{
// Generates Spec into a store and measures what the panel does: the first run (compile, run, partial sort of the first
// page, columns), one frame's cells of a visible window, a scroll to the middle (the window grows) and a sort.
void MeasureLargeResult (const query_bench::SGeneratorSpec& Spec, FStringView Label)
{
	FRT_TEST_MEMORY_POOL();
	const query_bench::CBenchTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	const query_bench::SGeneratorReport report = query_bench::Generate(store, Spec);
	ASSERT_TRUE(report.bRealRows);
	const CRegistryView& live = store.Live();
	constexpr uint32 VisibleRows = 40u;
	const auto milliseconds = [] (uint64 Start)
	{
		return platform::TimestampToSeconds(platform::ReadTimestamp() - Start) * 1000.0;
	};

	CDataView view;
	view.SetQuery("rows type:Bench.Row");
	uint64 start = platform::ReadTimestamp();
	ASSERT_TRUE(view.Update(live));
	const double firstRun = milliseconds(start);
	ASSERT_EQ(view.GetMatched(), report.Rows);
	ASSERT_EQ(view.GetColumns().size(), 4u + 5u);

	const auto drawFrame = [&] (uint32 First)
	{
		size_t bytes = 0u;
		const uint64 frame = platform::ReadTimestamp();
		for (uint32 row = First; row < First + VisibleRows && row < view.GetFetchedCount(); ++row)
		{
			for (uint32 column = 0u; column < view.GetColumns().size(); ++column)
			{
				bytes += view.FormatCell(live, row, column).Len();
			}
		}
		EXPECT_GT(bytes, 0u);
		return milliseconds(frame);
	};
	const double topFrame = drawFrame(0u);

	const uint32 middle = report.Rows / 2u;
	view.RequireRows(middle + VisibleRows);
	start = platform::ReadTimestamp();
	ASSERT_TRUE(view.Update(live));
	const double scroll = milliseconds(start);
	ASSERT_GE(view.GetFetchedCount(), middle + VisibleRows);
	const double middleFrame = drawFrame(middle);

	view.SetSort("VertexCount", true);
	start = platform::ReadTimestamp();
	ASSERT_TRUE(view.Update(live));
	const double sort = milliseconds(start);
	const double sortedFrame = drawFrame(0u);
	std::printf(
		"[ DataView ] %.*s: %u rows - first run %.2f ms, a frame of %u visible rows %.3f ms; scroll to row %u %.2f ms "
		"(frame %.3f ms); sort by VertexCount %.2f ms (frame %.3f ms)\n",
		static_cast<int>(Label.Len()), Label.GetData(), report.Rows, firstRun, VisibleRows, topFrame, middle, scroll,
		middleFrame, sort, sortedFrame);
	namespace bench = frt::assets::bench;
	bench::ReportFigure("dataview", "DataViewFirstRunMs", firstRun, "ms", bench::SBudget {}, false);
	bench::ReportFigure("dataview", "DataViewFrameMs", topFrame, "ms", bench::SBudget {}, false);
	bench::ReportFigure("dataview", "DataViewScrollMs", scroll, "ms", bench::SBudget {}, false);
	bench::ReportFigure("dataview", "DataViewSortMs", sort, "ms", bench::SBudget {}, false);
}
}


TEST(DataViewTest, ALargeResultCostsAPageToRunAndItsVisibleRowsToDraw)
{
	query_bench::SGeneratorSpec spec;
#if FRT_BUILD_DEBUG
	// Printed only: Debug generates a fifth of the set, so the suite stays within its time.
	spec.Assets = 2000u;
	spec.Rows = 10000u;
	MeasureLargeResult(spec, "2k assets + 10k rows (Debug)");
#else
	spec.Assets = 10000u;
	spec.Rows = 50000u;
	MeasureLargeResult(spec, "10k assets + 50k rows");
#endif
}

TEST(DataViewTest, DISABLED_ALargeResultAt100kAssetsAnd500kRows)
{
	query_bench::SGeneratorSpec spec;
	spec.Assets = 100000u;
	spec.Rows = 500000u;
	MeasureLargeResult(spec, "100k assets + 500k rows");
}
