// ERecordFlags::LabelsPending in the registry (M9c decision 30; piece R): a tool-backed record whose Analyze found no label
// index entry for the file (ToolRecordTestSupport.h's Test.ToolRecords importer, over the fake tool) commits LabelsPending
// without sub-entries; a pending result over a record that has sub-entries keeps them, the edges they declare and their
// Analyze problems (the store's keep-labels rule, RegistryStore.cpp KeepLabelsOfPendingResults), while the file's own parts
// are the new result's; a hit replaces them and clears the flag; the flag survives a snapshot (persisted like NoBuild); and
// the catalog counts it among VolatileFlags, so a re-analysis that only clears it lists nothing a loader follows. Seen
// failing: without KeepLabelsOfPendingResults (the pending re-save dropped the record's two parts, its edge and its
// warning); with LabelsPending left out of VolatileFlags (DrainChanged listed the followed record when the hit cleared the
// flag). Dev builds only (the test seams); non-ASCII scratch paths, a registry of its own, no DDC.
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Registry/ToolRecordTestSupport.h"
#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "BuildConfig.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::tool_records;


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringView ShipPath = "/Project/Кораблі/Корабель.rtool";
constexpr FStringView ShipRelative = "Кораблі/Корабель.rtool";
constexpr FStringView ShipV1 = "label hull\nlabel mast\n";
constexpr FStringView ShipV2 = "label hull\nlabel mast\n# moved the camera\n";

std::vector<uint8> BytesOf (FStringView Text)
{
	const std::span<const uint8> bytes = Text.AsBytes();
	return std::vector<uint8>(bytes.begin(), bytes.end());
}

class LabelsPendingTest : public ::testing::Test
{
protected:
	void SetUp () override
	{
		ASSERT_TRUE(Records.IsRegistered());
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Мітки 标签 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT LabelsPending" });
	}

	void TearDown () override
	{
		Catalog.reset();
		StopRegistry();
		Pool.reset();
		Tree.reset();
	}

	void Write (FStringView Text) const
	{
		Tree->WriteProjectContent(ShipRelative, Text);
	}

	void StartRegistry (bool bWriter = false, bool bLoadSnapshots = false)
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		desc.bWriter = bWriter;
		desc.bLoadSnapshots = bLoadSnapshots;
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(Settle());
	}

	void StopRegistry ()
	{
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
	}

	bool Settle ()
	{
		return test::WaitUntil([this] { Pool->PumpCompletions(); Registry->Pump(); return Registry->IsIdle(); }, std::chrono::seconds(60));
	}

	void Rescan ()
	{
		ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { FString(ShipPath) }, 60.0));
		ASSERT_TRUE(Settle());
	}

	void AnalyzeAgain ()
	{
		ASSERT_TRUE(Registry->RequestAnalyze(ShipPath));
		ASSERT_TRUE(Settle());
	}

	[[nodiscard]] SAssetData Ship () const
	{
		SAssetData data;
		const std::optional<SRecordId> record = Registry->Live().FindByPath(ShipPath);
		EXPECT_TRUE(record.has_value() && Registry->Live().GetRecord(*record, data)) << "the ship has a record";
		return data;
	}

	[[nodiscard]] std::vector<FString> Labels () const
	{
		std::vector<FString> labels;
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(ShipPath);
		if (record)
		{
			view.ForEachSubEntry(*record, [&] (SRecordId Sub)
			{
				SAssetData data;
				if (view.GetRecord(Sub, data))
				{
					labels.push_back(data.Name);
				}
			});
		}
		return labels;
	}

	// The sub-entries' declared edges (FieldPath "Parts.<n>"), as "<field> -> <target path>".
	[[nodiscard]] std::vector<FString> PartEdges () const
	{
		std::vector<FString> edges;
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(ShipPath);
		if (record)
		{
			view.ForEachDependency(*record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
			{
				if (Edge.FromSub != 0u)
				{
					edges.push_back(FString::Format("{} -> {}{}", Edge.FieldPath, Edge.TargetPath, Edge.To.IsValid() ? "" : " (unresolved)"));
				}
			});
		}
		return edges;
	}

	// The Analyze problems whose subject is a sub-asset of the ship.
	[[nodiscard]] std::vector<FString> PartProblems () const
	{
		std::vector<FString> problems;
		Registry->Live().ForEachProblem([&] (FStringView Subject, EProblemSource Source, const SDiagnostic& Diagnostic)
		{
			if (Source == EProblemSource::Analyze && Subject.StartsWith(ShipPath) && Subject.Len() > ShipPath.Len() && Subject[ShipPath.Len()] == '#')
			{
				problems.push_back(FString::Format("{}: {}", Subject, Diagnostic.Message));
			}
		});
		return problems;
	}

	CScopedToolRecords Records;
	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	std::unique_ptr<CRegistryCatalog> Catalog;
};
}

// A tool-backed file whose labels the index does not hold commits LabelsPending with no sub-entries, its status Analyzed and
// its tool available.
TEST_F(LabelsPendingTest, AMissCommitsLabelsPendingWithoutSubEntries)
{
	Write(ShipV1);
	StartRegistry();
	const SAssetData ship = Ship();
	EXPECT_TRUE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending));
	EXPECT_TRUE(Labels().empty());
	const std::optional<SStoredFile> stored = FindStoredFile(Registry->Live(), ShipPath);
	ASSERT_TRUE(stored.has_value());
	EXPECT_EQ(stored->ImportStatus, EImportStatus::Analyzed);
	EXPECT_EQ(stored->Importer, ImporterName);
}

// A re-save the index has no labels for (a viewport-only save: the export has not run) keeps the record's sub-entries, the
// edge one declares and the problem one has, while the record itself is the new result's - flagged LabelsPending. A hit then
// replaces them: a vanished label goes, a new one comes, and the flag is cleared.
TEST_F(LabelsPendingTest, APendingResultKeepsTheRecordsSubEntriesTheirEdgesAndProblemsAndAHitReplacesThem)
{
	Write(ShipV1);
	ToolLabels().Set(ShipPath, BytesOf(ShipV1), { FString("hull"), FString("mast") });
	StartRegistry();
	ASSERT_FALSE(HasAnyFlags(Ship().Flags, ERecordFlags::LabelsPending));
	const std::vector<FString> labels = { FString("part:hull"), FString("part:mast") };
	ASSERT_EQ(Labels(), labels);
	const std::vector<FString> edges = PartEdges();
	ASSERT_EQ(edges.size(), 1u);
	EXPECT_EQ(edges[0], FString::Format("Parts.1 -> {}#part:hull", ShipPath));
	const std::vector<FString> problems = PartProblems();
	ASSERT_EQ(problems.size(), 1u);
	EXPECT_EQ(problems[0], FString::Format("{}#part:mast: {}", ShipPath, PartWarning));
	const SAssetId hullId = SAssetId { Ship().Id.Guid, MakeSubId("part:hull") };

	// The re-save: a miss. The record is pending, and keeps what it had.
	Write(ShipV2);
	Rescan();
	const SAssetData pending = Ship();
	EXPECT_TRUE(HasAnyFlags(pending.Flags, ERecordFlags::LabelsPending));
	EXPECT_EQ(Labels(), labels) << "kept";
	EXPECT_EQ(PartEdges(), edges) << "kept, still resolved";
	EXPECT_EQ(PartProblems(), problems) << "kept";
	EXPECT_TRUE(Registry->Live().Find(MakeAssetId64(hullId)).has_value()) << "a reference to a sub-asset keeps resolving";

	// The export of the new bytes found a renamed label: the hit replaces the sub-entries and clears the flag.
	ToolLabels().Set(ShipPath, BytesOf(ShipV2), { FString("hull"), FString("sail") });
	AnalyzeAgain();
	const SAssetData hit = Ship();
	EXPECT_FALSE(HasAnyFlags(hit.Flags, ERecordFlags::LabelsPending));
	EXPECT_EQ(Labels(), (std::vector<FString> { FString("part:hull"), FString("part:sail") }));
	ASSERT_EQ(PartEdges().size(), 1u);
	EXPECT_EQ(PartEdges()[0], FString::Format("Parts.1 -> {}#part:hull", ShipPath));
	const std::vector<FString> after = PartProblems();
	ASSERT_EQ(after.size(), 1u);
	EXPECT_EQ(after[0], FString::Format("{}#part:sail: {}", ShipPath, PartWarning)) << "the vanished part's problem went with it";
	EXPECT_EQ(hit.Id.Guid, pending.Id.Guid);
}

// The flag is persisted: a writer's snapshot carries it to the next start, whose scan finds the stamp current and analyzes
// nothing.
TEST_F(LabelsPendingTest, TheFlagSurvivesASnapshot)
{
	Write(ShipV1);
	StartRegistry(true);
	ASSERT_TRUE(HasAnyFlags(Ship().Flags, ERecordFlags::LabelsPending));
	ASSERT_TRUE(Registry->WriteSnapshotNow());
	StopRegistry();
	const uint32 analyzesBefore = ToolRecordsState().Analyzes.load();

	StartRegistry(false, true);
	EXPECT_TRUE(HasAnyFlags(Ship().Flags, ERecordFlags::LabelsPending)) << "from the snapshot";
	EXPECT_EQ(ToolRecordsState().Analyzes.load(), analyzesBefore) << "the stamp is current: nothing analyzed";
	EXPECT_TRUE(Labels().empty());
}

// LabelsPending is one of the catalog's VolatileFlags: the re-analysis after an export that found the labels the record kept
// only clears the flag, so a loader following the record (and its parts) is told of nothing; a hit that changes the labels
// is told of.
TEST_F(LabelsPendingTest, ClearingTheFlagAloneChangesNothingALoaderFollows)
{
	Write(ShipV1);
	ToolLabels().Set(ShipPath, BytesOf(ShipV1), { FString("hull"), FString("mast") });
	StartRegistry();
	Write(ShipV2);
	Rescan();
	ASSERT_TRUE(HasAnyFlags(Ship().Flags, ERecordFlags::LabelsPending));
	ASSERT_EQ(Labels().size(), 2u);

	Catalog = std::make_unique<CRegistryCatalog>(*Registry);
	const SAssetData ship = Ship();
	const SAssetId64 hull = MakeAssetId64(SAssetId { ship.Id.Guid, MakeSubId("part:hull") });
	ASSERT_TRUE(Catalog->Find(ship.Id64).has_value());   // followed from now on
	ASSERT_TRUE(Catalog->Find(hull).has_value());
	Catalog->DrainChanged([] (SAssetId64) {});

	const uint64 revision = Registry->GetRevision();
	ToolLabels().Set(ShipPath, BytesOf(ShipV2), { FString("hull"), FString("mast") });
	AnalyzeAgain();
	ASSERT_GT(Registry->GetRevision(), revision) << "the re-analysis committed";
	ASSERT_FALSE(HasAnyFlags(Ship().Flags, ERecordFlags::LabelsPending));
	std::vector<uint64> changed;
	Catalog->DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id.Value); });
	EXPECT_TRUE(std::find(changed.begin(), changed.end(), ship.Id64.Value) == changed.end()) << "the flag alone is volatile";
	EXPECT_TRUE(std::find(changed.begin(), changed.end(), hull.Value) == changed.end());

	// A hit that renames a part is told of.
	Write("label hull\nlabel keel\n");
	ToolLabels().Set(ShipPath, BytesOf("label hull\nlabel keel\n"), { FString("hull"), FString("keel") });
	Rescan();
	changed.clear();
	Catalog->DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id.Value); });
	EXPECT_TRUE(std::find(changed.begin(), changed.end(), ship.Id64.Value) != changed.end());
}
#endif
