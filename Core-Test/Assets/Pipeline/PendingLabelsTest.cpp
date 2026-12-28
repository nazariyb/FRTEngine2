// The pending-label resolver (Assets/Pipeline/PendingLabels.h; M9c decision 30, piece R), over ToolRecordTestSupport.h's
// Test.ToolRecords importer (its Translate step and its tool named by the seam, S0's fake tool behind it), a registry, a DDC
// and a build service of its own, in a scratch project with non-ASCII paths. Its Translate records the file's labels in the
// test's label index (CToolLabels, the stand-in for decision 29's, which piece S writes at the commit), so these cases prove
// the resolver's own rules:
// - a LabelsPending record is asked for its export once per stat (EnsureTranslate at Background), the translate-ready hook
//   asks the registry to analyze it again, and the re-analysis gives it its labels; asked again, it is not;
// - a failed export is not asked again until the file changes;
// - ResolveNow returns once nothing it asked for is still waiting - each export failed or re-analyzed - with the exported
//   record labelled and the failed one still pending;
// - a record of an unavailable tool is never asked for (ImporterUnavailable, so never pending), and one whose tool goes
//   while it waits is dropped by its re-analysis.
// - an export that ended without telling the hook (a module barrier's Gate dropped its request while it waited for its tool's
//   admission) is asked again, by Tick and by ResolveNow, and a file saved again while its export ran is asked again for its
//   new bytes once that export's answer came (R-fix, the reviews' first finding);
// - a record analyzed while its tool was there that commits after the tool went is analyzed again at its commit (R-fix,
//   the reviews' second finding);
// - the tool missing for another reason is a change the host's watch is told of, so its records' IMP010 follows the reason
//   (the cross-piece review's unavailable-2).
// Pending on piece S's merge (R's result lists them): the round trip through S's own label index written at the commit, and
// the blocking ensure of a pending record's main asset through the manager's PumpUntil (MakePlan's escalation is S's).
// Seen failing against four mutations of PendingLabels.cpp: the Ready hook asking no re-analysis (the record stayed pending,
// three cases); Tick asking every record not exported at every call (the failed export asked again, three cases); the Failed
// hook leaving the record waiting (three cases); Tick asking a record whose tool went (the unavailable case). Dev builds only;
// every wait bounded.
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
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/PendingLabels.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "BuildConfig.h"
#include "Jobs/WorkerPool.h"
#include "Platform/ModuleRelease.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::tool_records;


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringView ShipPath = "/Project/Флот/Корабель.rtool";
constexpr FStringView ShipRelative = "Флот/Корабель.rtool";
constexpr FStringView BoatPath = "/Project/Флот/Човен.rtool";
constexpr FStringView BoatRelative = "Флот/Човен.rtool";


class PendingLabelsTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		ASSERT_TRUE(Records.IsRegistered());
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Мітки чекають 待定 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
		Tree->WriteProjectContent(ShipRelative, "label hull\nlabel mast\n");
		Pool = std::make_unique<jobs::CWorkerPool>(
			jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT PendingLabels" });
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath()));
	}

	virtual void TearDown () override
	{
		Labels.reset();
		if (Service)
		{
			Service->Quiesce();
			Service.reset();
		}
		Source.reset();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Pool.reset();
		Ddc.Close();
		Tree.reset();
	}

	void Start ()
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(Settle());
		Source = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		SBuildServiceDesc service;
		service.Ddc = &Ddc;
		service.Registry = Registry.get();
		service.Pool = Pool.get();
		service.ChunkSource = Source.get();
		service.Heap = &Heap;
		Service = CreateBuildService(service);
		ASSERT_NE(Service, nullptr);
		Labels = std::make_unique<CPendingLabels>(*Registry, *Service);
	}

	bool Settle ()
	{
		return test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60));
	}

	void Rescan (FStringView Path)
	{
		ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { FString(Path) }, 60.0));
		ASSERT_TRUE(Settle());
	}

	// The hook tells of Count more exports (Ready or Failed) within 30 s, then the registry commits what it asked for.
	void WaitForExports (uint64 Count)
	{
		const SPendingLabelsCounters before = Labels->GetCounters();
		ASSERT_TRUE(Service->PumpUntil([&]
		{
			const SPendingLabelsCounters now = Labels->GetCounters();
			return now.Ready + now.Failed >= before.Ready + before.Failed + Count;
		}, 30.0)) << "the hook did not tell of the export";
		ASSERT_TRUE(Settle());
	}

	// The first export has read its source and is in flight (held, while bHoldTranslate is set): within 10 s.
	[[nodiscard]] static bool WaitForExportInFlight (uint32 Count = 1u)
	{
		return test::WaitUntil(
			[Count] { return ToolRecordsState().SourcesRead.load() >= Count; }, std::chrono::seconds(10));
	}

	// A game module's barrier as a reload makes it, over an image that holds none of this code: the scheduler's Gate cancels
	// every open request (BuildScheduler.h "Modules"). A tool step already running goes on to its end and commits (piece S's
	// soft cancel, decision 18); one still waiting for its tool's admission (FakeTool: one process) is dropped unrun, and the
	// hook is told nothing of it.
	static void RunModuleBarrier ()
	{
		static const uint8 fakeImage[64] = {};
		platform::RunModuleRelease(
			platform::SModuleImage { fakeImage, fakeImage + sizeof(fakeImage) }, platform::SModuleReleaseSteps {});
	}

	// Ticks and pumps (the host's frames) until Done holds, at most Seconds.
	template <typename F>
	bool TicksUntil (F&& Done, double Seconds = 30.0)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(Seconds);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			Labels->Tick();
			(void)Service->PumpUntil([] { return false; }, 0.02);
			Pool->PumpCompletions();
			Registry->Pump();
		}
		return true;
	}

	[[nodiscard]] SAssetData RecordAt (FStringView Path) const
	{
		SAssetData data;
		const std::optional<SRecordId> record = Registry->Live().FindByPath(Path);
		EXPECT_TRUE(record.has_value() && Registry->Live().GetRecord(*record, data)) << FString(Path).CStr();
		return data;
	}

	[[nodiscard]] uint32 SubEntriesAt (FStringView Path) const
	{
		uint32 count = 0u;
		const std::optional<SRecordId> record = Registry->Live().FindByPath(Path);
		if (record)
		{
			Registry->Live().ForEachSubEntry(*record, [&count] (SRecordId) { ++count; });
		}
		return count;
	}

	CScopedToolRecords Records;
	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<CAssetRegistry> Registry;
	std::unique_ptr<CDdcChunkSource> Source;
	std::unique_ptr<CBuildService> Service;
	std::unique_ptr<CPendingLabels> Labels;
};
}


// The round trip through the resolver: the pending ship is asked for its export once (Tick), its Translate runs once and
// commits Ready, the hook asks the registry to analyze it again, and the re-analysis finds its labels: two parts, the flag
// cleared, nothing waiting. More Ticks ask nothing.
TEST_F(PendingLabelsTest, APendingRecordIsExportedOncePerStatAndGetsItsLabelsFromTheReAnalysis)
{
	Start();
	ASSERT_TRUE(HasAnyFlags(RecordAt(ShipPath).Flags, ERecordFlags::LabelsPending)) << "the premise: a miss";
	EXPECT_EQ(Labels->GetWaitingCount(), 1u);
	EXPECT_EQ(Labels->GetCounters().Asked, 0u) << "nothing asked before the tick";

	Labels->Tick();
	EXPECT_EQ(Labels->GetCounters().Asked, 1u);
	WaitForExports(1u);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 1u);
	EXPECT_EQ(Labels->GetCounters().Ready, 1u);
	EXPECT_EQ(Labels->GetCounters().Reanalyzed, 1u);
	EXPECT_FALSE(HasAnyFlags(RecordAt(ShipPath).Flags, ERecordFlags::LabelsPending));
	EXPECT_EQ(SubEntriesAt(ShipPath), 2u);
	EXPECT_EQ(Labels->GetWaitingCount(), 0u);
	EXPECT_EQ(Service->GetCounters().Builds, 0u) << "nothing but the Translate step";

	for (uint32 i = 0u; i < 3u; ++i)
	{
		Labels->Tick();
	}
	EXPECT_EQ(Labels->GetCounters().Asked, 1u);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 1u);
	EXPECT_EQ(Labels->GetImportersOf(ToolName), std::vector<FString> { FString(ImporterName) });
	std::vector<FString> tools;
	Labels->DrainToolsMet([&tools] (FStringView Tool) { tools.emplace_back(Tool); });
	EXPECT_EQ(tools, std::vector<FString> { FString(ToolName) });
	tools.clear();
	Labels->DrainToolsMet([&tools] (FStringView Tool) { tools.emplace_back(Tool); });
	EXPECT_TRUE(tools.empty()) << "each tool once";
}

// A failed export records the stat it was asked under: more Ticks ask nothing, until the file changes.
TEST_F(PendingLabelsTest, AFailedExportIsNotAskedAgainUntilTheFileChanges)
{
	ToolRecordsState().bTranslateFails.store(true);
	Start();
	Labels->Tick();
	WaitForExports(1u);
	EXPECT_EQ(Labels->GetCounters().Failed, 1u);
	EXPECT_EQ(Labels->GetCounters().Reanalyzed, 0u);
	EXPECT_EQ(Labels->GetWaitingCount(), 0u) << "nothing to wait for under this stat";
	for (uint32 i = 0u; i < 3u; ++i)
	{
		Labels->Tick();
		(void)Service->PumpUntil([] { return false; }, 0.05);
	}
	EXPECT_EQ(Labels->GetCounters().Asked, 1u);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 1u);
	EXPECT_TRUE(HasAnyFlags(RecordAt(ShipPath).Flags, ERecordFlags::LabelsPending));

	// The file changes: its new stat is asked for, and this time the export succeeds.
	ToolRecordsState().bTranslateFails.store(false);
	Tree->WriteProjectContent(ShipRelative, "label hull\nlabel mast\nlabel keel\n");
	Rescan(ShipPath);
	EXPECT_EQ(Labels->GetWaitingCount(), 1u);
	Labels->Tick();
	EXPECT_EQ(Labels->GetCounters().Asked, 2u);
	WaitForExports(1u);
	EXPECT_EQ(SubEntriesAt(ShipPath), 3u);
	EXPECT_FALSE(HasAnyFlags(RecordAt(ShipPath).Flags, ERecordFlags::LabelsPending));
}

// ResolveNow asks every pending record and returns once none is still waiting: the boat's export fails (its "fail" line), the
// ship's commits and the ship is analyzed again with its labels; the boat stays pending, its stat recorded. A second
// ResolveNow asks nothing.
TEST_F(PendingLabelsTest, ResolveNowReturnsWhenNothingItAskedForIsStillWaiting)
{
	Tree->WriteProjectContent(BoatRelative, "label oar\nfail\n");
	Start();
	ASSERT_EQ(Labels->GetWaitingCount(), 2u);
	EXPECT_TRUE(Labels->ResolveNow(60.0));
	EXPECT_EQ(Labels->GetWaitingCount(), 0u);
	EXPECT_EQ(Labels->GetCounters().Asked, 2u);
	EXPECT_EQ(Labels->GetCounters().Ready, 1u);
	EXPECT_EQ(Labels->GetCounters().Failed, 1u);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 2u);
	EXPECT_FALSE(HasAnyFlags(RecordAt(ShipPath).Flags, ERecordFlags::LabelsPending));
	EXPECT_EQ(SubEntriesAt(ShipPath), 2u);
	EXPECT_TRUE(HasAnyFlags(RecordAt(BoatPath).Flags, ERecordFlags::LabelsPending));
	EXPECT_EQ(SubEntriesAt(BoatPath), 0u);

	EXPECT_TRUE(Labels->ResolveNow(5.0));
	EXPECT_EQ(Labels->GetCounters().Asked, 2u);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 2u);
}

// A failed export ends ResolveNow's wait for that record: it returns true with the record still pending, its stat recorded.
TEST_F(PendingLabelsTest, ResolveNowEndsWithAFailedExport)
{
	ToolRecordsState().bTranslateFails.store(true);
	Start();
	EXPECT_TRUE(Labels->ResolveNow(60.0));
	EXPECT_EQ(Labels->GetCounters().Failed, 1u);
	EXPECT_EQ(Labels->GetWaitingCount(), 0u);
	EXPECT_TRUE(HasAnyFlags(RecordAt(ShipPath).Flags, ERecordFlags::LabelsPending));
	EXPECT_EQ(ToolRecordsState().Translates.load(), 1u);
}

// A record of an unavailable tool is never asked for: the file is ImporterUnavailable (no flag), so nothing is held; a pending
// record whose tool goes while it waits is asked nothing, then analyzed again (the hosts' watch) and dropped.
TEST_F(PendingLabelsTest, AnUnavailableToolsRecordsAreNeverRequested)
{
	Records.Tool.SetMissing();
	CExternalTools::Get().SetToolForTest(&Records.Tool);
	Start();
	EXPECT_EQ(FindStoredFile(Registry->Live(), ShipPath)->ImportStatus, EImportStatus::ImporterUnavailable);
	EXPECT_EQ(Labels->GetWaitingCount(), 0u);
	Labels->Tick();
	EXPECT_TRUE(Labels->ResolveNow(5.0));
	EXPECT_EQ(Labels->GetCounters().Asked, 0u);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 0u);
	EXPECT_EQ(Records.Tool.GetRuns(), 0u);

	// Back, the ship pending; then gone again before any tick: the re-analysis drops it.
	Records.Tool.SetFound();
	CExternalTools::Get().SetToolForTest(&Records.Tool);
	EXPECT_EQ(Registry->RequestAnalyzeImporter(ImporterName), 1u);
	ASSERT_TRUE(Settle());
	ASSERT_TRUE(HasAnyFlags(RecordAt(ShipPath).Flags, ERecordFlags::LabelsPending));
	EXPECT_EQ(Labels->GetWaitingCount(), 1u);
	Records.Tool.SetMissing();
	CExternalTools::Get().SetToolForTest(&Records.Tool);
	Labels->Tick();
	EXPECT_EQ(Labels->GetCounters().Asked, 0u) << "its tool went before the tick: nothing asked";
	EXPECT_EQ(Registry->RequestAnalyzeImporter(ImporterName), 1u);
	ASSERT_TRUE(Settle());
	EXPECT_EQ(Labels->GetWaitingCount(), 0u);
	Labels->Tick();
	EXPECT_EQ(Labels->GetCounters().Asked, 0u);
}

// Two pending records, one tool process: the first export runs, the second waits for the tool's admission. A module barrier
// cancels both requests (the scheduler's Gate): the running export goes on to its end and commits (S's soft cancel), the
// waiting one is dropped unrun and the hook is told nothing of it, so its record stays asked - and the next Ticks plan its
// export again, which commits Ready and gives it its labels. The first export is held until the barrier has run (log decision
// 22: no delay decides it). Seen failing with Tick asking only records not asked yet (as before R-fix): the queued record
// was never exported, pending for good.
TEST_F(PendingLabelsTest, AnExportAModuleBarrierDroppedIsAskedForAgain)
{
	Tree->WriteProjectContent(BoatRelative, "label oar\n");
	ToolRecordsState().bHoldTranslate.store(true);
	Start();
	ASSERT_EQ(Labels->GetWaitingCount(), 2u);
	Labels->Tick();
	ASSERT_TRUE(WaitForExportInFlight());
	ASSERT_EQ(ToolRecordsState().Translates.load(), 1u) << "the premise: the second export waits for the tool";
	RunModuleBarrier();
	ToolRecordsState().bHoldTranslate.store(false);
	const auto labelled = [&] (FStringView Path)
	{
		return !HasAnyFlags(RecordAt(Path).Flags, ERecordFlags::LabelsPending);
	};
	EXPECT_TRUE(TicksUntil([&] { return labelled(ShipPath) && labelled(BoatPath); }))
		<< "Translates " << ToolRecordsState().Translates.load() << ", Ready " << Labels->GetCounters().Ready;
	EXPECT_EQ(SubEntriesAt(ShipPath), 2u);
	EXPECT_EQ(SubEntriesAt(BoatPath), 1u);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 2u) << "the running export, then the dropped one asked again";
	EXPECT_EQ(Labels->GetCounters().Asked, 2u) << "one stat each";
	EXPECT_EQ(Labels->GetWaitingCount(), 0u);
}

// The file is saved again while its export runs (the export read the first bytes): that export's answer is the earlier
// stat's, so it re-arms the record, which is asked again for its new bytes and gets their three labels. Seen failing
// without the stale mark (as before R-fix): the first export's Ready asked a re-analysis, which missed for the new bytes and
// settled the record, pending for good with no second export. The first export is held until the save was rescanned (log
// decision 22: no delay decides that it still runs).
TEST_F(PendingLabelsTest, AFileSavedAgainDuringItsExportIsExportedAgainForItsNewBytes)
{
	ToolRecordsState().bHoldTranslate.store(true);
	Start();
	Labels->Tick();
	ASSERT_TRUE(WaitForExportInFlight());
	Tree->WriteProjectContent(ShipRelative, "label hull\nlabel mast\nlabel keel\n");
	Rescan(ShipPath);
	ASSERT_EQ(ToolRecordsState().Translates.load(), 1u) << "the premise: the first export still runs";
	EXPECT_EQ(Labels->GetWaitingCount(), 1u);
	ToolRecordsState().bHoldTranslate.store(false);
	EXPECT_TRUE(TicksUntil([&]
	{
		return SubEntriesAt(ShipPath) == 3u && !HasAnyFlags(RecordAt(ShipPath).Flags, ERecordFlags::LabelsPending);
	})) << "Translates " << ToolRecordsState().Translates.load() << ", sub-entries " << SubEntriesAt(ShipPath);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 2u);
	EXPECT_EQ(Labels->GetCounters().Asked, 2u) << "once per stat";
	EXPECT_EQ(Labels->GetWaitingCount(), 0u);
}

// A record analyzed while its tool was available (the Analyze saw it there) commits after the tool went - a Reconfigure or a
// start failure between the worker's Analyze and the commit: the resolver compares its status with the tool's availability
// at the commit and asks its re-analysis, which makes it ImporterUnavailable. The host's watch walked the registry before
// that commit, so nothing else would. Seen failing without the commit's comparison (as before R-fix): the ship stayed
// Analyzed with its tool missing, and no re-analysis was asked.
TEST_F(PendingLabelsTest, ARecordAnalyzedBeforeItsToolWentIsAnalyzedAgainAtItsCommit)
{
	Start();
	ASSERT_EQ(FindStoredFile(Registry->Live(), ShipPath)->ImportStatus, EImportStatus::Analyzed);
	// The export ran meanwhile (its labels are in the index), so the analysis held below finds them: a change that commits.
	const FStringView text = "label hull\nlabel mast\n";
	const std::span<const uint8> bytes = text.AsBytes();
	ToolLabels().Set(ShipPath, std::vector<uint8>(bytes.begin(), bytes.end()), { FString("hull"), FString("mast") });
	ToolRecordsState().bHoldAnalyze.store(true);
	ASSERT_TRUE(Registry->RequestAnalyze(ShipPath));
	ASSERT_TRUE(test::WaitUntil([this]
	{
		Pool->PumpCompletions();
		Registry->Pump();
		return ToolRecordsState().AnalyzesHeld.load() >= 1u;
	}, std::chrono::seconds(10))) << "the Analyze did not start";
	Records.Tool.SetMissing();
	CExternalTools::Get().SetToolForTest(&Records.Tool);
	ToolRecordsState().bHoldAnalyze.store(false);
	ASSERT_TRUE(Settle());
	ASSERT_TRUE(Settle());
	EXPECT_EQ(FindStoredFile(Registry->Live(), ShipPath)->ImportStatus, EImportStatus::ImporterUnavailable);
	EXPECT_EQ(SubEntriesAt(ShipPath), 2u) << "the label index's, without the tool";
	EXPECT_EQ(Labels->GetCounters().Reconciled, 1u);
	EXPECT_EQ(Labels->GetWaitingCount(), 0u);
	std::vector<std::pair<FString, bool>> changed;
	Labels->DrainToolsChanged([&changed] (FStringView Tool, bool bAvailable)
	{
		changed.emplace_back(FString(Tool), bAvailable);
	});
	EXPECT_EQ(changed, (std::vector<std::pair<FString, bool>> { { FString(ToolName), false } }))
		<< "the host's watch is told too";
}

// The cross-piece review's unavailable-2, in a running host: the tool missing for another reason (a Reconfigure from one bad
// location to another) moves CExternalTools' generation, and the resolver's baseline - availability and reason - tells the
// host's watch of it (ObserveTools, then DrainToolsChanged: the tool, unavailable), so the host analyzes its importer's
// records again and their IMP010 follows; the same reason again tells nothing. Seen failing at 290572ee (the baseline held
// the availability alone): nothing was drained, and the ship kept the first reason's IMP010.
TEST_F(PendingLabelsTest, AToolMissingForAnotherReasonIsAChangeTheHostsWatchIsToldOf)
{
	const FString first = "FakeTool not found at C:/Старе 旧/FakeTool.exe ([Tools] FakeToolExe)";
	const FString second = "FakeTool not found at D:/Інше 另/FakeTool.exe ([Tools] FakeToolExe)";
	const auto imp010 = [&]
	{
		FString message;
		Registry->Live().ForEachProblem([&] (FStringView Subject, EProblemSource Origin, const SDiagnostic& Diagnostic)
		{
			if (Origin == EProblemSource::Analyze && Subject.StartsWith(ShipPath) && Diagnostic.Code == Imp010)
			{
				message = Diagnostic.Message;
			}
		});
		return message;
	};
	const auto drain = [&]
	{
		std::vector<std::pair<FString, bool>> changed;
		Labels->DrainToolsChanged([&changed] (FStringView Tool, bool bAvailable)
		{
			changed.emplace_back(FString(Tool), bAvailable);
		});
		return changed;
	};
	Records.Tool.SetMissing(first);
	CExternalTools::Get().SetToolForTest(&Records.Tool);
	Start();
	ASSERT_EQ(FindStoredFile(Registry->Live(), ShipPath)->ImportStatus, EImportStatus::ImporterUnavailable);
	EXPECT_EQ(imp010(), first);
	Labels->ObserveTools();
	EXPECT_TRUE(drain().empty()) << "nothing changed since the resolver saw the ship";

	const uint64 generation = CExternalTools::Get().GetGeneration();
	Records.Tool.SetMissing(second);
	CExternalTools::Get().SetToolForTest(&Records.Tool);
	EXPECT_NE(CExternalTools::Get().GetGeneration(), generation) << "the premise: the host's watch asks the resolver";
	Labels->ObserveTools();
	EXPECT_EQ(drain(), (std::vector<std::pair<FString, bool>> { { FString(ToolName), false } }));
	EXPECT_EQ(Registry->RequestAnalyzeImporter(ImporterName), 1u) << "what the host's watch asks for the tool";
	ASSERT_TRUE(Settle());
	EXPECT_EQ(FindStoredFile(Registry->Live(), ShipPath)->ImportStatus, EImportStatus::ImporterUnavailable);
	EXPECT_EQ(imp010(), second);
	Labels->ObserveTools();
	EXPECT_TRUE(drain().empty()) << "the re-analysis's commit saw the same reason";
	EXPECT_EQ(Labels->GetCounters().Asked, 0u);
	EXPECT_EQ(Records.Tool.GetRuns(), 0u);
}

// ResolveNow asks again an export a barrier dropped before it (a host's reload while it waited for its tool), and waits for
// that one: it returns with both records labelled, not while an export still runs. Seen failing with ResolveNow's old end of
// the wait (as before R-fix: the ask again answered Building with no request open, and the record was given up): ResolveNow
// returned true with a record still pending. The first export is held until the barrier has run (log decision 22).
TEST_F(PendingLabelsTest, ResolveNowWaitsForAnExportItAsksAgainAfterACancellation)
{
	Tree->WriteProjectContent(BoatRelative, "label oar\n");
	ToolRecordsState().bHoldTranslate.store(true);
	Start();
	Labels->Tick();
	ASSERT_TRUE(WaitForExportInFlight());
	ASSERT_EQ(ToolRecordsState().Translates.load(), 1u) << "the premise: the second export waits for the tool";
	RunModuleBarrier();
	ToolRecordsState().bHoldTranslate.store(false);
	EXPECT_TRUE(Labels->ResolveNow(60.0));
	EXPECT_FALSE(HasAnyFlags(RecordAt(ShipPath).Flags, ERecordFlags::LabelsPending));
	EXPECT_FALSE(HasAnyFlags(RecordAt(BoatPath).Flags, ERecordFlags::LabelsPending));
	EXPECT_EQ(SubEntriesAt(ShipPath), 2u);
	EXPECT_EQ(SubEntriesAt(BoatPath), 1u);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 2u);
	EXPECT_EQ(Labels->GetWaitingCount(), 0u);
}

/**
 * A tool file with a meta, so the same asset at its new place, renamed while its export is under way: before the export reads it
 * (the export fails), while the export runs, after the export's end, before it is analyzed again, and between the scans of its two
 * places. The labels are kept under
 * the file's place, so each is exported once more and gets its sub-entries there.
 */
TEST_F(PendingLabelsTest, AFileThatMovedDuringItsExportIsExportedAgainAtItsNewPlace)
{
	Tree->WriteProjectContent(
		FString::Format("{}.meta", ShipRelative), "FormatVersion: 1\nGuid: 5d1e7a3b9c0f42d68e1a2b3c4d5e6f70\n");
	Start();
	const SAssetId64 id = RecordAt(ShipPath).Id64;
	const std::filesystem::path content = Tree->Tree.ProjectContent();
	const auto move = [&] (FStringView From, FStringView To)
	{
		std::error_code ec;
		std::filesystem::rename(content / From.ToPath(), content / To.ToPath(), ec);
		ASSERT_FALSE(ec) << ec.message();
	};
	const auto expectLabelsAt = [&] (FStringView Path)
	{
		EXPECT_TRUE(TicksUntil([&]
		{
			return SubEntriesAt(Path) == 2u && !HasAnyFlags(RecordAt(Path).Flags, ERecordFlags::LabelsPending);
		})) << FString(Path).CStr() << ": " << SubEntriesAt(Path) << " sub-entries after "
			<< ToolRecordsState().Translates.load() << " exports";
		EXPECT_EQ(RecordAt(Path).Id64, id) << "the premise: the same asset";
		EXPECT_EQ(Labels->GetWaitingCount(), 0u);
	};

	move("Флот", "Гавань");   // the export reads nothing: the registry still says Флот
	Labels->Tick();
	ASSERT_TRUE(Service->PumpUntil([&] { return Labels->GetCounters().Failed == 1u; }, 30.0));
	Rescan("/Project");
	expectLabelsAt("/Project/Гавань/Корабель.rtool");

	ToolRecordsState().bHoldTranslate.store(true);
	Tree->WriteProjectContent("Гавань/Корабель.rtool", "label hull\nlabel mast\n\n");
	Rescan("/Project/Гавань/Корабель.rtool");
	uint32 read = ToolRecordsState().SourcesRead.load();
	Labels->Tick();
	ASSERT_TRUE(WaitForExportInFlight(read + 1u));
	move("Гавань", "Верф");
	Rescan("/Project");
	ToolRecordsState().bHoldTranslate.store(false);
	expectLabelsAt("/Project/Верф/Корабель.rtool");

	Tree->WriteProjectContent("Верф/Корабель.rtool", "label hull\nlabel mast\n\n\n");
	Rescan("/Project/Верф/Корабель.rtool");
	const uint64 ready = Labels->GetCounters().Ready;
	ToolRecordsState().bHoldTranslate.store(true);
	read = ToolRecordsState().SourcesRead.load();
	Labels->Tick();
	ASSERT_TRUE(WaitForExportInFlight(read + 1u));
	move("Верф", "Море");
	ToolRecordsState().bHoldTranslate.store(false);
	ASSERT_TRUE(Service->PumpUntil([&] { return Labels->GetCounters().Ready == ready + 1u; }, 30.0));
	Rescan("/Project");
	expectLabelsAt("/Project/Море/Корабель.rtool");

	// The new place scanned first: the asset is added there, and removed here in a later change set. While it is at both, its id
	// leads to the path that sorts first, the old one: an export asked for then finds no file, and says so before that change
	// set or after it.
	enum class Asked_E : uint8
	{
		Never,
		AndFailed,
		AndFailsLater
	};


	FString at = "Море";
	FString text = "label hull\nlabel mast\n\n\n";
	for (const auto& [next, asked] : {
		std::pair("Озеро", Asked_E::Never), std::pair("Пристань", Asked_E::AndFailed),
		std::pair("Рейд", Asked_E::AndFailsLater)
	})
	{
		SCOPED_TRACE(next);
		text += "\n";
		Tree->WriteProjectContent(at + "/Корабель.rtool", text);
		Rescan(FString::Format("/Project/{}/Корабель.rtool", at));
		move(at, next);
		Rescan(FString::Format("/Project/{}", next));
		const uint64 failed = Labels->GetCounters().Failed;
		if (asked != Asked_E::Never)
		{
			Labels->Tick();
		}
		if (asked == Asked_E::AndFailed)
		{
			ASSERT_TRUE(Service->PumpUntil([&] { return Labels->GetCounters().Failed == failed + 1u; }, 30.0));
		}
		Rescan(FString::Format("/Project/{}", at));
		EXPECT_EQ(Labels->GetWaitingCount(), 1u);
		expectLabelsAt(FString::Format("/Project/{}/Корабель.rtool", next));
		EXPECT_EQ(Labels->GetCounters().Failed, failed + (asked != Asked_E::Never ? 1u : 0u)) << "the premise";
		at = next;
	}
	EXPECT_EQ(Labels->GetCounters().LabelsNotFound, 0u);
}
#endif
