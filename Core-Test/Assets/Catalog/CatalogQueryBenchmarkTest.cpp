// What a runtime query costs (design §10.6), over the query benchmark's project (Query/QueryBenchmarkGenerator.h: 10,000
// assets, 50,000 table rows): the editor benchmark's cases that a package can answer, run by the registry's query engine and
// by the runtime's executor in turn in one run, whole calls (a runtime query keeps no plan, so both compile each time), and
// what a dev host pays for the view: made whole, and brought up to date after a commit of one texture and of one table.
//
// Reported, not judged: the runtime executor's aim is 1.25 times the engine's time for the same case in the same run.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <optional>
#include <vector>

#include "../BenchmarkBudget.h"
#include "Assets/Query/QueryBenchmarkGenerator.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "TestCommon.h"

#include "Assets/Catalog/CatalogQuery.h"
#include "Assets/Catalog/CatalogViewBuilder.h"
#include "Assets/Cook/CookMembers.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Targets.h"
#include "Platform/Timestamp.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::bench;
using namespace frt::assets::query_bench;


namespace
{
void Report (const char* Name, double Measured, const char* Unit, const char* Note = "")
{
	CheckBudget("[runtime-query]", Name, Measured, SBudget {}, Unit, Note, false);
}

template <class F>
[[nodiscard]] double Time (F&& Run)
{
	const uint64 start = platform::ReadTimestamp();
	Run();
	return platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
}

[[nodiscard]] SAssetQuery Parse (FStringView Text)
{
	SDiagnostic error;
	const std::optional<SAssetQuery> query = SAssetQuery::Parse(Text, &error);
	EXPECT_TRUE(query.has_value()) << error.Message.CStr();
	return query.value_or(SAssetQuery {});
}

// A query by both executors in turn, the best of the rounds each: the same hits, and what each took.
void Compare (
	const char* Name,
	const CRegistryView& Registry,
	const SCatalogView& View,
	const ICatalog& Catalog,
	const SAssetQuery& Query)
{
	SDiagnostic error;
	const bool bRows = Query.Records == ERecordScope::Rows;
	std::vector<SRecordId> records;
	std::vector<SAssetId64> ids;
	std::vector<SRowKey> rows;
	double engineMs = 1e30;
	double runtimeMs = 1e30;
	for (uint32 round = 0u; round < 20u; ++round)
	{
		bool bCompiled = false;
		engineMs = (std::min)(engineMs, Time([&]
		{
			SCompiledQuery plan;
			bCompiled = Registry.Compile(Query, plan, &error);
			Registry.Run(plan, records);
		}));
		ASSERT_TRUE(bCompiled) << error.Message.CStr();
		runtimeMs = (std::min)(runtimeMs, Time([&]
		{
			bCompiled = bRows
				? RunCatalogQuery(View, Catalog, Query, rows, error)
				: RunCatalogQuery(View, Catalog, Query, ids, error);
		}));
		ASSERT_TRUE(bCompiled) << error.Message.CStr();
	}
	EXPECT_GT(records.size(), 0u) << Name;
	EXPECT_EQ(bRows ? rows.size() : ids.size(), records.size()) << Name;
	const double times = runtimeMs / engineMs;
	Report(
		FString::Format("{}Ms", FStringView(Name)).CStr(), runtimeMs, "ms",
		FString::Format("[{} hits; the query engine {:.4f} ms: {:.2f}x]", records.size(), engineMs, times).CStr());
}
}


TEST(CatalogQueryBenchmarkTest, ARuntimeQueryAgainstTheQueryEngineAndTheMakingOfItsView)
{
	FRT_TEST_MEMORY_POOL();
	const CBenchTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	SGeneratorSpec spec;
	spec.Assets = FixtureSize(10000u);
	spec.Rows = FixtureSize(50000u);
	const SGeneratorReport generated = Generate(store, spec);
	store.CompactGraph();

	const test::rules::CRulesTree tree("runtime query benchmark");
	const CMountTable mounts = tree.Resolve();
	CRulesEngine rules(mounts);
	rules.LoadMountRules();
	// The client target in every build: a Headless package has no textures, which most of the cases ask for.
	CStoredCookRules cookRules(rules, ETarget::Win64_D3D12);
	const std::vector<SCookedTagsList> listed {
		{ reflect::core_types::Get().Texture, "frt.Texture", { "Width", "$Labels" } }
	};
	const SCookedKeys keys = MakeCookedKeys(listed);
	SCatalogViewData data;
	const auto update = [&] (std::vector<SAssetId64> Changed)
	{
		const std::shared_ptr<const CRegistryView> view = store.Acquire();
		CCookMembers members(*view, cookRules, false);
		UpdateCatalogView(*view, members, keys, Changed, data);
	};

	double wholeMs = 1e30;
	for (uint32 round = 0u; round < 5u; ++round)
	{
		wholeMs = (std::min)(wholeMs, Time([&]
		{
			const std::shared_ptr<const CRegistryView> view = store.Acquire();
			CCookMembers members(*view, cookRules, false);
			BuildCatalogView(*view, members, keys, data);
		}));
	}
	ASSERT_TRUE(data.Errors.empty());
	size_t assets = 0u;
	size_t rows = 0u;
	for (const SCatalogTable& table : data.View.Types)
	{
		assets += table.Ids.size();
	}
	for (const SCatalogTable& table : data.View.Rows)
	{
		rows += table.Ids.size();
	}
	EXPECT_EQ(rows, generated.Rows);
	Report("ViewBuildMs", wholeMs, "ms", FString::Format("[{} assets and sub-assets, {} rows]", assets, rows).CStr());

	{
		const std::shared_ptr<const CRegistryView> view = store.Acquire();
		const test::CFakeCatalog catalog;
		Compare("UnindexedPredicate", *view, data.View, catalog, Parse("type:Texture Width>=8192"));
		Compare(
			"ThreePredicateRow", *view, data.View, catalog,
			Parse("rows type:Bench.Row MeshCount>=4 VertexCount<50000 TriangleCount>=100000"));
		Compare(
			"ThreePredicateRowLimit50", *view, data.View, catalog,
			Parse("rows type:Bench.Row MeshCount>=4 VertexCount<50000 TriangleCount>=100000 limit:50"));
		Compare("OrderByTagLimit50", *view, data.View, catalog, Parse("type:Texture order:Width desc limit:50"));
		Compare(
			"NameSubstring", *view, data.View, catalog,
			SAssetQuery()
				.OfType("frt.Texture")
				.Where("$Name", ECompare::Contains, STagValue::FromName("rock_detail_1")));
	}

	// One record changed, as an edit in the editor commits it: only its type's table is made again.
	const auto commit = [&] (const char* Name, SRecordUpsert Record)
	{
		const SAssetId64 id = MakeAssetId64(SAssetId { Record.Guid, 0u });
		double best = 1e30;
		for (uint32 round = 0u; round < 5u; ++round)
		{
			SRegistryDelta delta;
			delta.RecordUpserts.push_back(Record);
			store.Commit(std::move(delta));
			const uint32 made = data.TypeTablesBuilt;
			best = (std::min)(best, Time([&] { update({ id }); }));
			EXPECT_EQ(data.TypeTablesBuilt, made + 1u);
		}
		Report(Name, best, "ms");
	};
	SRecordUpsert texture;
	texture.FileMountPath = GetTexturePath(1u);
	texture.Guid = MakeProvisionalGuid(texture.FileMountPath.View());
	texture.Type = reflect::core_types::Get().Texture;
	texture.Importer = "Texture";
	texture.ImportStatus = EImportStatus::Analyzed;
	texture.Tags.push_back({ "Width", STagValue::FromInt64(512) });
	commit("ViewUpdateOneTextureMs", std::move(texture));
	commit("ViewUpdateOneTableMs", MakeTableRecord(types, 1u, 500u, spec.Seed, generated.Textures));
}
