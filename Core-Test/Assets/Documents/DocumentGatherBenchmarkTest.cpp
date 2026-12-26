// The D7 gate's benchmark (design §5.5, §5.11, §18 D7; M5 decision 6; piece H5): parse + gather of a generated data table
// in §3.6's shape (frt::test::MakeDataTable, the bytes DataTreeYamlTest's parse-rate test reads), on one thread, bytes in
// memory to a finished SAnalyzeResult, as ms per MB through CheckBudget (§5.11: <= 125 ms/MB = 8 MB/s), median of 5,
// with parse + tree build, gather and the total printed separately so the share rule can be applied on a miss (parse +
// tree build over 100 ms/MB: rapidyaml; otherwise the miss is GatherFromTree's). The 5k-row table runs in the normal
// suite (judged in optimized builds; Debug runs FixtureSize(5000) once and prints); the 50k-row table and the 16-thread
// run are DISABLED_ and run alone (the nightly's relative check; FRT_PERF_STRICT=1 in a manual Release run). The 5k-row Analyze job is the
// whole DocumentImporter Analyze from a file in the OS cache (read + hash, header, parse, upgraders, gather, tree-cache
// Put), each part printed, judged against §5.11's 150 ms worker. The row type is this file's (CScopedTestTypes), so the
// suite runs on its own in every configuration: --gtest_filter=DocumentGatherBenchmark.* The row type also holds a struct
// no row writes, untagged (NotSearchable) and with a non-empty C++ default: the gatherer must not walk that default per row
// for tags it cannot yield.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <thread>
#include <vector>

#include "Assets/BenchmarkBudget.h"
#include "Assets/DataTree/DataTableFixture.h"
#include "Assets/Importers/ImporterTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetRef.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Pipeline/Gather.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/DocumentImporter.h"
#include "Assets/Pipeline/TreeCache.h"
#include "Platform/Timestamp.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::bench;


namespace d7bench
{
enum class ERarity : uint8
{
	Common,
	Rare,
	Epic,
	Legendary
};


struct STracerFx
{
	float Width = 1.f;
};


// No row writes it, and it has no tags (NotSearchable): its default is never walked.
struct SBallistics
{
	float Drag = 0.3f;
	float Mass = 4.f;
	int32 Grains = 55;
	FString Profile = FString("G1");
	uint8 Twist = 7u;
	bool BoatTail = true;
};


// MakeDataTable's row: `$rowType: Game.AmmoRow`, `$rowVersion: 2`.
struct SAmmoRow
{
	int32 Damage = 0;
	float Penetration = 0.f;
	int32 Range = 0;
	ERarity Rarity = ERarity::Common;
	FString DisplayName;
	assets::TSoftAssetRef<STracerFx> Tracer;
	SBallistics Ballistics;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	d7bench::ERarity,
	FRT_ENUM_ENTRY(d7bench::ERarity, Common),
	FRT_ENUM_ENTRY(d7bench::ERarity, Rare),
	FRT_ENUM_ENTRY(d7bench::ERarity, Epic),
	FRT_ENUM_ENTRY(d7bench::ERarity, Legendary));
FRT_DECLARE_TYPE(d7bench::ERarity, "Game.Rarity");
FRT_DECLARE_TYPE(d7bench::STracerFx, "Game.TracerFx");
FRT_DECLARE_TYPE(d7bench::SBallistics, "Game.Ballistics");
FRT_DECLARE_TYPE(d7bench::SAmmoRow, "Game.AmmoRow");
FRT_REFLECT_STRUCT(d7bench::STracerFx, meta::DataAsset)
	FRT_FIELD(Width)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(d7bench::SBallistics)
	FRT_FIELD(Drag)
	FRT_FIELD(Mass)
	FRT_FIELD(Grains)
	FRT_FIELD(Profile)
	FRT_FIELD(Twist)
	FRT_FIELD(BoatTail)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(d7bench::SAmmoRow, meta::TableRow, meta::Version(2))
	FRT_FIELD(Damage)
	FRT_FIELD(Penetration)
	FRT_FIELD(Range)
	FRT_FIELD(Rarity)
	FRT_FIELD(DisplayName)
	FRT_FIELD(Tracer)
	FRT_FIELD(Ballistics, meta::NotSearchable)
FRT_REFLECT_END()


namespace
{
constexpr double BytesPerMb = 1000.0 * 1000.0;
constexpr double D7MsPerMb = 125.0;      // §5.11: 8 MB/s per thread, parse + gather
constexpr double AnalyzeJobMs = 150.0;   // §5.11: the 5k-row table edit's worker

double MillisecondsSince (uint64 Start) noexcept
{
	return platform::TimestampToSeconds(platform::ReadTimestamp() - Start) * 1000.0;
}

double Median (std::vector<double> Values)
{
	std::sort(Values.begin(), Values.end());
	return Values.empty() ? 0.0 : Values[Values.size() / 2u];
}


class CBenchTypes
{
public:
	test::CScopedTestTypes Types { test::TypeDescOf<d7bench::STracerFx>(), test::TypeDescOf<d7bench::SAmmoRow>() };
	reflect::TypeId Row = test::CScopedTestTypes::Find<d7bench::SAmmoRow>();
};


SAnalyzeInput MakeInput ()
{
	SAnalyzeInput input;
	input.FileMountPath = FString("/Project/Data/Ammo.frt");
	input.SourceFile = FString("Content/Data/Ammo.frt");
	return input;
}


struct SRun
{
	double ParseMs = 0.0;
	double GatherMs = 0.0;
	uint32 Rows = 0u;
	uint32 Diagnostics = 0u;
};


// One parse + gather of Text, bytes in memory to a finished SAnalyzeResult.
SRun ParseAndGather (FStringView Text, reflect::TypeId Row)
{
	SRun run;
	uint64 start = platform::ReadTimestamp();
	reflect::CDataTree tree;
	const bool bParsed = reflect::ParseYaml(Text, tree);
	run.ParseMs = MillisecondsSince(start);
	if (!bParsed)
	{
		return run;
	}
	start = platform::ReadTimestamp();
	SAnalyzeResult result;
	GatherFromTree(reflect::core_types::Get().DataTable, Row, tree, MakeInput(), result);
	run.GatherMs = MillisecondsSince(start);
	run.Rows = static_cast<uint32>(result.SubEntries.size());
	run.Diagnostics = static_cast<uint32>(result.Diagnostics.size());
	return run;
}

/**
 * The gate at RowCount rows: median of Runs (parse and gather separately, and their sum per run), as ms per MB.
 * SizeName names the rows in the printed lines ("5k", "50k"); Guard*: the regression guards of the normal suite.
 */
void RunGate (uint32 RowCount, const char* SizeName, uint32 Runs, double ReleaseGuard, double DevelopmentGuard)
{
	const CBenchTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const FString text = test::MakeDataTable(RowCount);
	const double megabytes = static_cast<double>(text.Len()) / BytesPerMb;
	std::vector<double> parse;
	std::vector<double> gather;
	std::vector<double> total;
	for (uint32 i = 0u; i < Runs; ++i)
	{
		const SRun run = ParseAndGather(text.View(), types.Row);
		ASSERT_EQ(run.Rows, RowCount);
		ASSERT_EQ(run.Diagnostics, 0u);
		parse.push_back(run.ParseMs / megabytes);
		gather.push_back(run.GatherMs / megabytes);
		total.push_back((run.ParseMs + run.GatherMs) / megabytes);
	}
	const double medianTotal = Median(total);
	const FString note = FString::Format(
		"({} rows, {:.2f} MB, median of {}: parse + tree build {:.2f} ms/MB, gather {:.2f} ms/MB; "
		"{:.1f} MB/s per thread)",
		RowCount, megabytes, Runs, Median(parse), Median(gather), medianTotal > 0.0 ? 1000.0 / medianTotal : 0.0);
	CheckBudget(
		"[d7]", FString::Format("ParseTreeMsPerMb{}", SizeName).CStr(), Median(parse), SBudget { .Spec = 100.0 },
		"ms/MB", "(the parser's share: over 100 ms/MB, rapidyaml)", false);
	CheckBudget(
		"[d7]", FString::Format("GatherMsPerMb{}", SizeName).CStr(), Median(gather), SBudget {}, "ms/MB", "", false);
	CheckBudget(
		"[d7]", FString::Format("ParseGatherMsPerMb{}", SizeName).CStr(), medianTotal,
		SBudget { .Spec = D7MsPerMb, .Release = ReleaseGuard, .Development = DevelopmentGuard }, "ms/MB", note.CStr());
}
}


TEST(DocumentGatherBenchmark, FiveThousandRowTableParsesAndGathersWithinTheD7Budget)
{
	// Debug: FixtureSize(5000) rows once, printed only.
	RunGate(FixtureSize(5000u), "5k", FRT_BUILD_DEBUG ? 1u : 5u, 250.0, 400.0);
}

TEST(DocumentGatherBenchmark, DISABLED_FiftyThousandRowTableParsesAndGathersWithinTheD7Budget)
{
	// Alone, Release: judged under FRT_PERF_STRICT like the 5k table (no guard otherwise).
	RunGate(50000u, "50k", 5u, -1.0, -1.0);
}

TEST(DocumentGatherBenchmark, FiveThousandRowTableAnalyzeJobFitsTheWorkersBudget)
{
	// The whole Document Analyze from a file in the OS cache, each part printed; a fresh content hash per run (a
	// trailing comment), so every run parses and puts its tree as a table edit does.
	const CBenchTypes types;
	const uint32 rows = FixtureSize(5000u);
	const test::importers::CImporterTree tree("D7 Аналіз");
	CDerivedDataCache ddc;
	FString error;
	ASSERT_TRUE(ddc.Open(tree.Tree / "DDC", &error)) << error.CStr();
	CTreeCache cache(&ddc);
	const FString table = test::MakeDataTable(rows);
	const CMountTable mounts = tree.Resolve();
	const uint32 runs = FRT_BUILD_DEBUG ? 1u : 5u;
	std::vector<double> totals;
	SDocumentTimings median;
	std::vector<SDocumentTimings> all;
	for (uint32 i = 0u; i < runs; ++i)
	{
		tree.Write("Data/Ammo.frt", FString::Format("{}# edit {}\n", table, i).View());
		(void)platform::ReadFileBytesUncached(tree.File("Data/Ammo.frt"));   // in the OS cache, as after a save
		std::optional<SAnalyzeInput> input =
			SAnalyzeInput::FromMount(*mounts.Find("Project"), "/Project/Data/Ammo.frt");
		ASSERT_TRUE(input.has_value());
		SDocumentTimings timings;
		SAnalyzeContext context;
		context.TreeCache = &cache;
		context.Timings = &timings;
		input->Context = &context;
		SAnalyzeResult result;
		const uint64 start = platform::ReadTimestamp();
		ASSERT_TRUE(AnalyzeFile(*input, test::importers::MakeSettings(FindImporter("Document")), result));
		totals.push_back(MillisecondsSince(start));
		ASSERT_EQ(result.SubEntries.size(), rows);
		ASSERT_EQ(timings.Parsed, 1u);
		all.push_back(timings);
	}
	const auto medianOf = [&] (double SDocumentTimings::* Member)
	{
		std::vector<double> values;
		for (const SDocumentTimings& timings : all)
		{
			values.push_back(timings.*Member);
		}
		return Median(values);
	};
	const FString note = FString::Format(
		"({} rows, median of {}: read + hash {:.2f}, header {:.3f}, parse {:.2f}, upgraders {:.3f}, "
		"gather {:.2f}, tree-cache put {:.2f} ms)",
		rows, runs, medianOf(&SDocumentTimings::ReadHash), medianOf(&SDocumentTimings::Header),
		medianOf(&SDocumentTimings::Parse), medianOf(&SDocumentTimings::Upgrade), medianOf(&SDocumentTimings::Gather),
		medianOf(&SDocumentTimings::CachePut));
	CheckBudget(
		"[d7]", "AnalyzeJobMs5k", Median(totals),
		SBudget { .Spec = AnalyzeJobMs, .Release = 300.0, .Development = 500.0 }, "ms", note.CStr());
}

TEST(DocumentGatherBenchmark, DISABLED_SixteenThreadsEachParseAndGatherAFiveThousandRowTable)
{
	// Reported, not judged (decision 6): heap contention with 16 workers at once; a per-thread rate under 8 MB/s here is
	// noted in the D7 verdict.
	const CBenchTypes types;
	constexpr uint32 Threads = 16u;
	const FString text = test::MakeDataTable(5000u);
	const double megabytes = static_cast<double>(text.Len()) / BytesPerMb;
	std::vector<SRun> runs(Threads);
	std::vector<std::thread> threads;
	const uint64 start = platform::ReadTimestamp();
	for (uint32 i = 0u; i < Threads; ++i)
	{
		threads.emplace_back([&, i] { runs[i] = ParseAndGather(text.View(), types.Row); });
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	const double wallMs = MillisecondsSince(start);
	double slowest = 0.0;
	for (const SRun& run : runs)
	{
		EXPECT_EQ(run.Rows, 5000u);
		slowest = std::max(slowest, run.ParseMs + run.GatherMs);
	}
	std::printf(
		"[d7] 16 threads x 5k rows: wall %.1f ms, aggregate %.1f MB/s, slowest thread %.1f ms = %.1f MB/s (%.1f ms/MB)\n",
		wallMs, Threads * megabytes / (wallMs / 1000.0), slowest, megabytes / (slowest / 1000.0), slowest / megabytes);
	ReportFigure(
		"[d7]", "SixteenThreadAggregateMBps", Threads * megabytes / (wallMs / 1000.0), "MB/s", SBudget {}, false,
		EBetter::Higher);
	ReportFigure("[d7]", "SixteenThreadSlowestMsPerMb", slowest / megabytes, "ms/MB", SBudget {}, false);
}
