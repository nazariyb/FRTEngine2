// An ImporterUnavailable record (M9c decisions 36-38; piece R): a file of an importer that runs an external tool, analyzed
// while the tool is missing on this machine, is registered, explained, never built and never dropped. Over
// ToolRecordTestSupport.h's Test.ToolRecords importer (its tool, "FakeTool", named by the seam; S0's fake tool behind it, made
// missing and found again), in a scratch project with non-ASCII paths, a registry, a DDC, a build service and a streamable
// manager of its own:
// - the file is registered ImporterUnavailable under its meta's GUID, with IMP010 (a warning, DescribeToolUnavailable's text);
// - a rescan keeps it (analyzing nothing: its stamp's tool term says unavailable), a snapshot round-trips it, and the meta
//   lifecycle's repairs neither drop nor touch it;
// - the tool coming back re-analyzes it - by its stamp in a scan, and by RequestAnalyzeImporter while running - and no other
//   file (the registry's Analyzed counter), and the tool going again does the same the other way; the rules' semantics hash
//   moves for neither (decision 38: availability is no rule input);
// - the tool missing for another reason re-analyzes its files too - a rescan, and a start from the snapshot - so their IMP010
//   follows the reason (the cross-piece review's unavailable-2), and missing for the same reason re-analyzes nothing;
// - a load of its main asset and of a sub-asset the label index gave it ends Failed through the build service's plan
//   (GetRecordBuildPlan's IMP010), each with one LOAD001 naming IMP010's text, and no tool start, no Translate;
// - a watcher Modified of the file re-analyzes it, still ImporterUnavailable, and builds nothing (no Translate, no tool run).
// The GUID rule for a sub-asset the registry never held (decision 37 [50]) is not reached in M9c: R's result says why, so no
// case here. Seen failing: AnalyzeFile overwriting the importer's status (Analyzed: the load case's Translate ran and the plan
// was no IMP010); the upsert leaving the record unstamped (the rescan analyzed it again); MakeRecordAnalyzeStamp without the
// tool term (the scan after the tool came back analyzed nothing); RequestAnalyzeImporter requesting nothing. Dev builds only.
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
#include "Assets/Runtime/BoundedWaits.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "BuildConfig.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/IoBackend.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::tool_records;


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringView BoatPath = "/Project/Кораблі/Човен.rtool";
constexpr FStringView BoatRelative = "Кораблі/Човен.rtool";
constexpr FStringView BoatText = "label hull\nlabel mast\n";
constexpr FStringView BoatGuid = "4f1c2a9e7b3d4e60a8c51d2e3f4a5b6c";
constexpr FStringView BlobRelative = "Raw/Блоб.bin";

std::vector<uint8> BytesOf (FStringView Text)
{
	const std::span<const uint8> bytes = Text.AsBytes();
	return std::vector<uint8>(bytes.begin(), bytes.end());
}


class ImporterUnavailableTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		ASSERT_TRUE(Records.IsRegistered());
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(
			FString::Format("Без інструмента 无工具 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\nScan:\n  Raw: [ \"/Project/Raw/*.bin\" ]\n");
		Tree->WriteProjectContent(BoatRelative, BoatText);
		Tree->WriteProjectContent(
			FString::Format("{}.meta", BoatRelative).View(),
			FString::Format("FormatVersion: 1\nGuid: {}\n", BoatGuid).View());
		Tree->WriteProjectContent(BlobRelative, "a blob");
		Pool = std::make_unique<jobs::CWorkerPool>(
			jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT ImporterUnavailable" });
		SetToolMissing(true);
	}

	virtual void TearDown () override
	{
		StopRuntime();
		StopRegistry();
		Watcher.reset();
		Pool.reset();
		Ddc.Close();
		Tree.reset();
	}

	// The fake tool missing (or found) from the next locate on, located again at once (the seam's relocate), as a
	// Reconfigure or a start failure makes it while a host runs. Reason: why it is missing (empty: the plain "not found").
	void SetToolMissing (bool bMissing, FString Reason = {})
	{
		if (bMissing)
		{
			Records.Tool.SetMissing(std::move(Reason));
		}
		else
		{
			Records.Tool.SetFound();
		}
		CExternalTools::Get().SetToolForTest(&Records.Tool);
	}

	void StartRegistry (bool bWriter = false, bool bLoadSnapshots = false, CFileWatcherService* FileWatcher = nullptr)
	{
		Lifecycle.bRepairs = bWriter;
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		desc.bWriter = bWriter;
		desc.bLoadSnapshots = bLoadSnapshots;
		desc.Lifecycle = &Lifecycle;
		desc.Watcher = FileWatcher;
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
		return test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60));
	}

	void Rescan ()
	{
		ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { FString("/Project") }, 60.0));
		ASSERT_TRUE(Settle());
	}

	[[nodiscard]] std::optional<SStoredFile> Boat () const { return FindStoredFile(Registry->Live(), BoatPath); }

	[[nodiscard]] std::vector<SDiagnostic> BoatProblems () const
	{
		std::vector<SDiagnostic> problems;
		Registry->Live().ForEachProblem([&] (FStringView Subject, EProblemSource Source, const SDiagnostic& Diagnostic)
		{
			if (Source == EProblemSource::Analyze && Subject.StartsWith(BoatPath))
			{
				problems.push_back(Diagnostic);
			}
		});
		return problems;
	}

	[[nodiscard]] uint64 Analyzed () const { return Registry->GetCounters().Analyzed; }

	// The dev runtime over the registry: the DDC, the build service, the chunk source, the dispatcher, the catalog, a
	// manager over Core's asset types.
	void StartRuntime ()
	{
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath()));
		Table.emplace(4096u);
		Table->StartUp();
		Backend = platform::CreateBlockingIoBackend();
		Source = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		Dispatcher = std::make_unique<CIoDispatcher>(*Backend, *Source, *Pool, &Heap);
		Catalog = std::make_unique<CRegistryCatalog>(*Registry);
		SBuildServiceDesc service;
		service.Ddc = &Ddc;
		service.Registry = Registry.get();
		service.Pool = Pool.get();
		service.ChunkSource = Source.get();
		service.Dispatcher = Dispatcher.get();
		service.Heap = &Heap;
		Service = CreateBuildService(service);
		ASSERT_NE(Service, nullptr);
		SStreamableDesc desc;
		desc.Catalog = Catalog.get();
		desc.Dispatcher = Dispatcher.get();
		desc.BuildProvider = Service.get();
		desc.WorkerPool = Pool.get();
		desc.Heap = &Heap;
		Manager = std::make_unique<CStreamableManager>(desc);
	}

	void StopRuntime ()
	{
		if (Manager)
		{
			(void)test::CStreamableTestAccess::Engine(*Manager).UnloadAll();
			Manager.reset();
		}
		if (Service)
		{
			Service->Quiesce();
			Service.reset();
		}
		// The registry quiesced before the pool's drain below, as the stage does (CAssetRegistry::Quiesce's contract; log
		// decision 41.3): the drain destroys every completion unrun, and a scan still in flight (the watcher case's Modified)
		// would stay counted for good, so StopRegistry's ShutDown would wait for it forever. A case that stopped the registry
		// itself has none to quiesce.
		if (Registry)
		{
			Registry->Quiesce();
		}
		Catalog.reset();
		if (Dispatcher)
		{
			Dispatcher->DrainForBarrier();
			(void)Dispatcher->DrainCompletions([] (SIoGroupResult&) {});
		}
		if (Pool)
		{
			Pool->CancelAllAndDrain();
		}
		Dispatcher.reset();
		Source.reset();
		if (Table)
		{
			(void)Table->ShutDown();
			Table.reset();
		}
	}

	void PumpFrame ()
	{
		++Frame;
		test::CStreamableTestAccess::Engine(*Manager).Pump(SPumpParams { Frame, 1000.0 });
	}

	CScopedToolRecords Records;
	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	SLifecycleDesc Lifecycle;
	std::unique_ptr<CFileWatcherService> Watcher;   // outlives the registry, which subscribes to it
	std::unique_ptr<CAssetRegistry> Registry;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::optional<CSlotTable> Table;
	std::unique_ptr<platform::IIoBackend> Backend;
	std::unique_ptr<CDdcChunkSource> Source;
	std::unique_ptr<CIoDispatcher> Dispatcher;
	std::unique_ptr<CRegistryCatalog> Catalog;
	std::unique_ptr<CBuildService> Service;
	std::unique_ptr<CStreamableManager> Manager;
	uint64 Frame = 0u;
};
}


// Registered and explained: the record keeps its meta's GUID and its importer, is ImporterUnavailable, stamped with the tool
// term "unavailable", and its Analyze problem is IMP010 - a warning with DescribeToolUnavailable's text.
TEST_F(ImporterUnavailableTest, AFileOfAMissingToolIsRegisteredWithItsMetaAndIMP010)
{
	StartRegistry();
	const std::optional<SStoredFile> boat = Boat();
	ASSERT_TRUE(boat.has_value() && boat->Record.IsValid());
	EXPECT_EQ(boat->ImportStatus, EImportStatus::ImporterUnavailable);
	EXPECT_EQ(boat->Importer, ImporterName);
	EXPECT_EQ(boat->Guid, *SGuid::Parse(BoatGuid));
	EXPECT_EQ(boat->Class, EFileClass::Asset);
	EXPECT_EQ(boat->AnalyzeStamp, MakeRecordAnalyzeStamp(*FindImporter(ImporterName), 0u));
	EXPECT_EQ(boat->AnalyzeStamp, MakeAnalyzeStamp(FindImporter(ImporterName)->AnalyzeVersion, 0u, 2u));
	const std::vector<SDiagnostic> problems = BoatProblems();
	ASSERT_EQ(problems.size(), 1u);
	EXPECT_EQ(problems[0].Code, Imp010);
	EXPECT_EQ(problems[0].Severity, ESeverity::Warning);
	EXPECT_EQ(problems[0].Message, DescribeToolUnavailable(CExternalTools::Get().GetStatus(ToolName)));
	EXPECT_EQ(Records.Tool.GetStarts(), 0u);
}

// Never dropped: a rescan keeps it and analyzes nothing (its stamp is current), a writer's snapshot carries it to the next
// start unchanged, and the meta lifecycle's repairs plan nothing for it.
TEST_F(ImporterUnavailableTest, RescansSnapshotsAndRepairsKeepIt)
{
	StartRegistry(true);
	ASSERT_EQ(Boat()->ImportStatus, EImportStatus::ImporterUnavailable);
	const uint64 analyzed = Analyzed();
	const uint32 analyzes = ToolRecordsState().Analyzes.load();
	Rescan();
	EXPECT_EQ(Analyzed(), analyzed) << "its stamp is current";
	EXPECT_EQ(ToolRecordsState().Analyzes.load(), analyzes);
	ASSERT_TRUE(Boat().has_value());
	EXPECT_EQ(Boat()->ImportStatus, EImportStatus::ImporterUnavailable);

	SRepairOptions repairs;
	repairs.Paths = { FString("/Project") };
	const SRepairReport report = Registry->GetRepairs()->RunNow(repairs);
	for (const SLifecycleAction& action : report.Planned)
	{
		EXPECT_NE(action.Path, BoatPath) << "no repair touches it: " << enum_::ToString(action.Kind).GetData();
	}
	ASSERT_TRUE(Settle());
	ASSERT_TRUE(Boat().has_value() && Boat()->Record.IsValid());
	EXPECT_EQ(Boat()->Guid, *SGuid::Parse(BoatGuid));
	EXPECT_TRUE(std::filesystem::exists(
		Tree->Tree.ProjectContent() / FString::Format("{}.meta", BoatRelative).View().ToPath()));

	ASSERT_TRUE(Registry->WriteSnapshotNow());
	StopRegistry();
	const uint32 beforeLoad = ToolRecordsState().Analyzes.load();
	StartRegistry(false, true);
	ASSERT_TRUE(Boat().has_value());
	EXPECT_EQ(Boat()->ImportStatus, EImportStatus::ImporterUnavailable) << "from the snapshot";
	EXPECT_EQ(Boat()->Guid, *SGuid::Parse(BoatGuid));
	EXPECT_EQ(ToolRecordsState().Analyzes.load(), beforeLoad) << "the snapshot's stamp is current";
	ASSERT_EQ(BoatProblems().size(), 1u);
	EXPECT_EQ(BoatProblems()[0].Code, Imp010);
}

// The tool's availability re-analyzes exactly its importer's files: by the stamp's tool term in a scan when it comes back,
// and by RequestAnalyzeImporter (the hosts' availability watch) when it goes again - the other file of the project never.
// The rules' semantics hash moves for neither.
TEST_F(ImporterUnavailableTest, ToolAvailabilityReAnalyzesExactlyItsImportersFiles)
{
	StartRegistry();
	ASSERT_EQ(Boat()->ImportStatus, EImportStatus::ImporterUnavailable);
	const uint64 semantics = Registry->GetRules().GetSemanticsHash();

	SetToolMissing(false);
	uint64 analyzed = Analyzed();
	Rescan();
	EXPECT_EQ(Analyzed(), analyzed + 1u) << "the boat, and only the boat";
	EXPECT_EQ(Boat()->ImportStatus, EImportStatus::Analyzed);
	EXPECT_EQ(Boat()->AnalyzeStamp, MakeAnalyzeStamp(FindImporter(ImporterName)->AnalyzeVersion, 0u, 1u));
	EXPECT_TRUE(BoatProblems().empty());
	EXPECT_EQ(Registry->GetRules().GetSemanticsHash(), semantics);
	analyzed = Analyzed();
	Rescan();
	EXPECT_EQ(Analyzed(), analyzed) << "current again";

	SetToolMissing(true);
	analyzed = Analyzed();
	EXPECT_EQ(Registry->RequestAnalyzeImporter(ImporterName), 1u);
	EXPECT_EQ(Registry->RequestAnalyzeImporter("Raw"), 1u) << "the blob's importer has its one file too";
	EXPECT_EQ(Registry->RequestAnalyzeImporter("NoSuchImporter"), 0u);
	ASSERT_TRUE(Settle());
	EXPECT_EQ(Analyzed(), analyzed + 2u) << "the boat and the blob asked for";
	EXPECT_EQ(Boat()->ImportStatus, EImportStatus::ImporterUnavailable);
	ASSERT_EQ(BoatProblems().size(), 1u);
	EXPECT_EQ(BoatProblems()[0].Code, Imp010);
	EXPECT_EQ(Registry->GetRules().GetSemanticsHash(), semantics);

	// Only the boat: RequestAnalyzeImporter of its importer alone, the tool back.
	SetToolMissing(false);
	analyzed = Analyzed();
	EXPECT_EQ(Registry->RequestAnalyzeImporter(ImporterName), 1u);
	ASSERT_TRUE(Settle());
	EXPECT_EQ(Analyzed(), analyzed + 1u);
	EXPECT_EQ(Boat()->ImportStatus, EImportStatus::Analyzed);
}

// The cross-piece review's unavailable-2: IMP010's text follows why the tool is missing, not only whether it is. The tool
// missing at one location (`assets scan -Tools:BlenderExe=<a missing exe>`), then at another (a later start without the
// override, a Reconfigure from one bad location to another): a rescan analyzes the boat again - and no other file - and its
// IMP010 names the new reason; missing again for the same reason, a rescan analyzes nothing; and a start from the snapshot
// with the first reason back (the editor after that AssetTool scan) analyzes the boat again too. Seen failing at 290572ee
// (the stamp's tool term 2 whatever the reason, and CToolTerms leaving an ImporterUnavailable record on the fast path while
// its tool is missing): no rescan analyzed the boat, whose IMP010 kept the first reason.
TEST_F(ImporterUnavailableTest, AToolMissingForAnotherReasonAnalyzesItsFilesAgainAndTheirIMP010Follows)
{
	const FString first = "FakeTool not found at C:/Старе 旧/FakeTool.exe ([Tools] FakeToolExe)";
	const FString second = "FakeTool not found at D:/Інше 另/FakeTool.exe ([Tools] FakeToolExe)";
	SetToolMissing(true, first);
	StartRegistry(true);
	ASSERT_EQ(Boat()->ImportStatus, EImportStatus::ImporterUnavailable);
	ASSERT_EQ(BoatProblems().size(), 1u);
	EXPECT_EQ(BoatProblems()[0].Message, first);
	const SGuid analyzeVersion = FindImporter(ImporterName)->AnalyzeVersion;
	EXPECT_NE(Boat()->AnalyzeStamp, MakeAnalyzeStamp(analyzeVersion, 0u, 2u)) << "the reason is in the tool term";
	EXPECT_NE(Boat()->AnalyzeStamp, MakeAnalyzeStamp(analyzeVersion, 0u, 1u));
	uint64 analyzed = Analyzed();
	Rescan();
	EXPECT_EQ(Analyzed(), analyzed) << "missing for the same reason: its stamp is current";

	SetToolMissing(true, second);
	analyzed = Analyzed();
	const uint32 analyzes = ToolRecordsState().Analyzes.load();
	Rescan();
	EXPECT_EQ(Analyzed(), analyzed + 1u) << "the boat, and only the boat";
	EXPECT_EQ(ToolRecordsState().Analyzes.load(), analyzes + 1u);
	EXPECT_EQ(Boat()->ImportStatus, EImportStatus::ImporterUnavailable);
	ASSERT_EQ(BoatProblems().size(), 1u);
	EXPECT_EQ(BoatProblems()[0].Code, Imp010);
	EXPECT_EQ(BoatProblems()[0].Message, second);
	analyzed = Analyzed();
	Rescan();
	EXPECT_EQ(Analyzed(), analyzed) << "current again";

	ASSERT_TRUE(Registry->WriteSnapshotNow());
	StopRegistry();
	SetToolMissing(true, first);
	const uint32 beforeLoad = ToolRecordsState().Analyzes.load();
	StartRegistry(false, true);
	EXPECT_EQ(ToolRecordsState().Analyzes.load(), beforeLoad + 1u)
		<< "the boat from the snapshot, analyzed again for the first reason";
	EXPECT_EQ(Boat()->ImportStatus, EImportStatus::ImporterUnavailable);
	ASSERT_EQ(BoatProblems().size(), 1u);
	EXPECT_EQ(BoatProblems()[0].Message, first);
}

// A load of the record's main asset and of a sub-asset the label index gave it (its labels were exported while the tool was
// there) ends Failed, through the build service's plan: one LOAD001 each, naming IMP010's text, and no tool start, no
// Translate. A watcher Modified of the file re-analyzes it, still ImporterUnavailable, and the reload it asks for builds
// nothing either.
TEST_F(ImporterUnavailableTest, ALoadEndsFailedWithIMP010AndAModifiedRequestsNoBuild)
{
	ToolLabels().Set(BoatPath, BytesOf(BoatText), { FString("hull"), FString("mast") });
	SFileWatcherSettings watcherSettings;
	watcherSettings.SettleMs = 50u;
	Watcher = std::make_unique<CFileWatcherService>(watcherSettings);
	Watcher->AddMount(Tree->Tree.ProjectContent());
	StartRegistry(false, false, Watcher.get());
	ASSERT_EQ(Boat()->ImportStatus, EImportStatus::ImporterUnavailable);
	const SAssetId64 boat = MakeAssetId64(SAssetId { *SGuid::Parse(BoatGuid), 0u });
	const SAssetId64 hull = MakeAssetId64(SAssetId { *SGuid::Parse(BoatGuid), MakeSubId("part:hull") });
	ASSERT_TRUE(Registry->Live().Find(hull).has_value()) << "the label index's sub-asset is registered";
	StartRuntime();
	const FString why = DescribeToolUnavailable(CExternalTools::Get().GetStatus(ToolName));

	for (const SAssetId64 id : { boat, hull })
	{
		test::CLogCapture capture;
		const HAsset slot = test::LoadNowWithin(*Manager, id, 30.0);
		EXPECT_TRUE(assets::detail::HasFailed(slot));
		uint32 load001 = 0u;
		for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
		{
			if (entry.Line.Contains("LOAD001"))
			{
				++load001;
				EXPECT_TRUE(entry.Line.Contains("IMP010")) << entry.Line.CStr();
				EXPECT_TRUE(entry.Line.Contains(why.View())) << entry.Line.CStr();
			}
		}
		EXPECT_EQ(load001, 1u);
	}
	EXPECT_EQ(Records.Tool.GetStarts(), 0u);
	EXPECT_EQ(Records.Tool.GetRuns(), 0u);
	EXPECT_EQ(CExternalTools::Get().GetCounters().Starts, 0u);
	EXPECT_EQ(Service->GetCounters().Translated, 0u);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 0u);

	// A Modified: the boat is analyzed again, still ImporterUnavailable, and nothing builds.
	const HAsset held = test::LoadNowWithin(*Manager, boat, 30.0);
	CStreamableHandle keep = Manager->Request(std::span<const SAssetId64>(&boat, 1u), ELoadPriority::High);
	const uint32 analyzes = ToolRecordsState().Analyzes.load();
	Tree->WriteProjectContent(BoatRelative, "label hull\nlabel mast\n# saved again\n");
	const bool bAnalyzed = test::WaitUntil([&]
	{
		Watcher->Pump();
		PumpFrame();
		return ToolRecordsState().Analyzes.load() > analyzes && Registry->IsIdle();
	}, std::chrono::seconds(30));
	ASSERT_TRUE(bAnalyzed) << "the watcher's Modified was analyzed";
	for (uint32 i = 0u; i < 4u; ++i)
	{
		PumpFrame();
	}
	EXPECT_EQ(Boat()->ImportStatus, EImportStatus::ImporterUnavailable);
	EXPECT_TRUE(assets::detail::HasFailed(held));
	EXPECT_EQ(Service->GetCounters().Translated, 0u);
	EXPECT_EQ(Service->GetCounters().Builds, 0u);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 0u);
	EXPECT_EQ(Records.Tool.GetRuns(), 0u);
	keep = CStreamableHandle {};
}
#endif
