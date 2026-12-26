// The registry's half of the exit order (M6 decision 6; CAssetRegistry::Quiesce): before the game module's barrier the
// registry finishes the main-thread steps of the deferred computed tags (module code), commits what is pending, writes
// the exit snapshot while the module's types are still bound - so the snapshot holds every game type table with its
// tags - and closes its journal. After it the registry writes no file: the module barrier, ShutDown and every request
// that would write (a snapshot now, a watcher fence, a scan) leave the snapshot, the journal and Rules.cache untouched,
// while the registry stays readable and idle. A Quiesce during the initial scan leaves the scan incomplete for good, and
// the waits for it return at once. The "game" types are a test module's (query_bench::CBenchTypes through
// CScopedTestTypes: Bench.Weapon's DPS is a main-thread step), every configuration; a tree with non-ASCII names in the
// temp directory. The start after a quiesced exit is DocumentRestartTest's.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <optional>
#include <thread>
#include <vector>

#include "../Query/QueryBenchmarkGenerator.h"
#include "../Rules/RulesTestUtils.h"
#include "../Snapshot/SnapshotTestUtils.h"
#include "AssetRegistryTestAccess.h"
#include "RegistryTestFixture.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/AssetRegistry.h"
#include "Assets/MountPaths.h"
#include "Assets/Registry/Journal.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/Snapshot.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/DataTreeYaml.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;


namespace
{
constexpr FStringView WeaponPath = "/Project/Дані/Rifle.frt";


// A file's bytes and last write time: what "not written" compares.
struct SFileState
{
	bool bExists = false;
	std::vector<uint8> Bytes;
	std::filesystem::file_time_type WriteTime {};

	[[nodiscard]] bool operator== (const SFileState&) const = default;
};


SFileState ReadFileState (const std::filesystem::path& Path)
{
	SFileState state;
	std::error_code ec;
	state.bExists = std::filesystem::is_regular_file(Path, ec);
	if (state.bExists)
	{
		state.Bytes = snapshot_test::ReadBytes(Path);
		state.WriteTime = std::filesystem::last_write_time(Path, ec);
	}
	return state;
}

std::optional<double> GetDouble (const CRegistryView& View, FStringView Path, FStringView Key)
{
	STagValue value;
	return View.GetTag(FindRecord(View, Path), Key, value) ? std::optional<double>(value.AsDouble()) : std::nullopt;
}

ERecordFlags GetFlags (const CRegistryView& View, FStringView Path)
{
	SAssetData data;
	return View.GetRecord(FindRecord(View, Path), data) ? data.Flags : ERecordFlags::None;
}
}


TEST(RegistryQuiesceTest, QuiesceFinishesTheDeferredComputedTagsWritesTheExitSnapshotAndThenNothingWritesAFile)
{
	FRT_TEST_MEMORY_POOL();
	std::optional<query_bench::CBenchTypes> types;
	types.emplace();
	ASSERT_TRUE(types->IsRegistered());
	const reflect::TypeId weaponType = types->Weapon;
	const test::rules::CRulesTree tree("Тиша перед виходом");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Дані/Notes.txt", "unclaimed");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	desc.bWriter = true;
	desc.FrameBudgetMs = 0.0;   // a Pump commits one delta and runs no main-thread step after it
	CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(60)));
	const std::filesystem::path snapshot = registry.GetSnapshotPath();
	const std::filesystem::path journal = GetJournalPath(snapshot);
	const std::filesystem::path rulesCache = GetRulesCachePath(tree.Tree.ProjectDir());
	ASSERT_NE(SAssetRegistryTestAccess::GetJournal(registry), nullptr) << "a writer journals its commits";

	// A data asset of the module's type, committed TagsPending: its DPS waits for the main-thread step (module code).
	SRegistryDelta add;
	add.FileUpserts.push_back(MakeFile(WeaponPath));
	SRecordUpsert weapon = MakeRecord(WeaponPath, weaponType, "Document");
	weapon.Flags = ERecordFlags::Primary | ERecordFlags::TagsPending;
	weapon.Tags = {
		STagDecl { "Damage", STagValue::FromDouble(12.0) },
		STagDecl { "Rate", STagValue::FromDouble(300.0) }
	};
	add.RecordUpserts.push_back(std::move(weapon));
	auto document = std::make_shared<reflect::CDataTree>();
	ASSERT_TRUE(reflect::ParseYaml("$type: Bench.Weapon\nDamage: 12\nRate: 300\nModes: [1]\n", *document));
	SAssetRegistryTestAccess::QueueAnalyzed(
		registry, std::move(add), WeaponPath, weaponType, reflect::InvalidTypeId, std::move(document));
	pool.PumpCompletions();
	registry.Pump();
	ASSERT_TRUE(HasAnyFlags(GetFlags(registry.Live(), WeaponPath), ERecordFlags::TagsPending))
		<< "committed, its step not run yet";
	ASSERT_FALSE(GetDouble(registry.Live(), WeaponPath, "DPS").has_value());
	ASSERT_FALSE(registry.IsIdle());
	const uint64 snapshotsBefore = registry.GetCounters().SnapshotsWritten;

	registry.Quiesce();
	EXPECT_TRUE(registry.IsQuiesced());
	EXPECT_TRUE(registry.IsIdle());
	query_bench::SBenchWeapon expected;
	expected.Damage = 12.f;
	expected.Rate = 300.f;
	EXPECT_EQ(GetDouble(registry.Live(), WeaponPath, "DPS"), query_bench::ComputeBenchDps(expected))
		<< "the step ran before Quiesce returned";
	EXPECT_FALSE(HasAnyFlags(GetFlags(registry.Live(), WeaponPath), ERecordFlags::TagsPending));
	EXPECT_EQ(registry.GetCounters().SnapshotsWritten, snapshotsBefore + 1u) << "the exit snapshot";
	EXPECT_EQ(SAssetRegistryTestAccess::GetJournal(registry), nullptr) << "the journal is closed";
	const SFileState snapshotState = ReadFileState(snapshot);
	const SFileState journalState = ReadFileState(journal);
	const SFileState rulesState = ReadFileState(rulesCache);
	ASSERT_TRUE(snapshotState.bExists);
	{
		// The snapshot holds the module's type table with its tags: a process with the type takes it whole.
		CRegistryStore loaded;
		const SSnapshotSource sources[] = { SSnapshotSource { snapshot, SGuid {}, true, 0u } };
		const SSnapshotLoadResult load = LoadSnapshots(loaded, sources);
		ASSERT_EQ(load.Files.size(), 1u);
		ASSERT_EQ(load.Files[0].State, ESnapshotFileState::Loaded) << load.Files[0].Message.CStr();
		EXPECT_TRUE(load.Files[0].DroppedTypeTables.empty());
		EXPECT_EQ(GetDouble(loaded.Live(), WeaponPath, "DPS"), query_bench::ComputeBenchDps(expected));
		EXPECT_FALSE(
			HasAnyFlags(GetFlags(loaded.Live(), WeaponPath), ERecordFlags::StaleTags | ERecordFlags::TagsPending));
	}

	// The module's barrier, then everything that would write: none does.
	types.reset();
	ASSERT_FALSE(reflect::CTypeRegistry::Get().IsBound(weaponType));
	pool.PumpCompletions();
	registry.Pump();
	EXPECT_FALSE(registry.WriteSnapshotNow());
	EXPECT_FALSE(registry.Flush(1.0));
	EXPECT_FALSE(registry.RequestAnalyze(WeaponPath));
	const FString folder[] = { FString("/Project/Дані") };
	EXPECT_FALSE(registry.ScanPathsSynchronous(folder, 5.0));
	EXPECT_TRUE(registry.IsIdle());
	EXPECT_EQ(GetDouble(registry.Live(), WeaponPath, "DPS"), query_bench::ComputeBenchDps(expected))
		<< "still readable";
	registry.ShutDown();
	EXPECT_EQ(registry.GetScanState(), EScanState::ShutDown);
	EXPECT_EQ(registry.GetCounters().SnapshotsWritten, snapshotsBefore + 1u) << "no second snapshot";
	EXPECT_TRUE(ReadFileState(snapshot) == snapshotState)
		<< "the barrier and ShutDown left the snapshot's bytes as Quiesce wrote them";
	EXPECT_TRUE(ReadFileState(journal) == journalState);
	EXPECT_TRUE(ReadFileState(rulesCache) == rulesState);
}

TEST(RegistryQuiesceTest, ShutDownWithoutAQuiesceStillQuiescesAndASecondQuiesceDoesNothing)
{
	// A host that never quiesces (AssetTool, a test) still gets the exit snapshot from ShutDown; Quiesce twice is once.
	const test::rules::CRulesTree tree("Тиша двічі");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Input/IA_Jump.frtinputaction", "version: 1\naction: IA_Jump\ntype: Button\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	const auto makeDesc = [&]
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
		desc.Pool = &pool;
		desc.bWriter = true;
		return desc;
	};
	{
		CAssetRegistry registry(makeDesc());
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		ASSERT_TRUE(test::WaitUntil([&]
		{
			pool.PumpCompletions();
			registry.Pump();
			return registry.IsIdle();
		}, std::chrono::seconds(60)));
		EXPECT_FALSE(registry.IsQuiesced());
		registry.ShutDown();
		EXPECT_TRUE(registry.IsQuiesced());
		EXPECT_EQ(registry.GetCounters().SnapshotsWritten, 1u);
	}
	{
		CAssetRegistry registry(makeDesc());
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		ASSERT_TRUE(test::WaitUntil([&]
		{
			pool.PumpCompletions();
			registry.Pump();
			return registry.IsIdle();
		}, std::chrono::seconds(60)));
		EXPECT_EQ(registry.GetCounters().Analyzed, 0u) << "the snapshot ShutDown wrote";
		registry.Quiesce();
		const uint64 written = registry.GetCounters().SnapshotsWritten;
		registry.Quiesce();
		EXPECT_EQ(registry.GetCounters().SnapshotsWritten, written);
		registry.ShutDown();
		EXPECT_EQ(registry.GetCounters().SnapshotsWritten, written);
	}
	{
		// Never started: Quiesce and ShutDown do nothing and write nothing.
		CAssetRegistry registry(makeDesc());
		registry.Quiesce();
		EXPECT_TRUE(registry.IsQuiesced());
		registry.ShutDown();
		EXPECT_EQ(registry.GetCounters().SnapshotsWritten, 0u);
	}
}

TEST(RegistryQuiesceTest, AnInitialScanThatQuiesceCutShortStaysIncompleteAndTheWaitsForItReturnAtOnce)
{
	// An exit during the initial scan: Quiesce cuts every initial pass short, and from then on the registry says the scan
	// is not complete - not Ready, no complete report, no change set with bScanCompleted, no exit snapshot - since the
	// files it did not analyze are not in it. Its waits for the scan return at once instead of pumping until the pool,
	// which the engine shares with other work, has nothing left: here another task holds a worker for up to 5 s.
	const test::rules::CRulesTree tree("Вихід під час сканування");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	constexpr uint32 FileCount = 16u;
	for (uint32 i = 0u; i < FileCount; ++i)
	{
		tree.WriteProjectContent(
			FString::Format("Input/IA_Дія{}.frtinputaction", i),
			FString::Format("version: 1\naction: IA_Дія{}\ntype: Button\n", i));
	}
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	desc.bWriter = true;
	CAssetRegistry registry(desc);
	bool bScanCompleted = false;
	const SDelegateHandle handle = registry.OnAssetsChanged().Add([&] (const SAssetChangeSet& Changes)
	{
		bScanCompleted = bScanCompleted || Changes.bScanCompleted;
	});
	registry.Start();
	// No pump ran since Start, so no scan batch was taken yet: Quiesce takes each one as the pass's last.
	registry.Quiesce();
	ASSERT_TRUE(registry.IsQuiesced());
	EXPECT_FALSE(registry.IsInitialScanComplete());
	EXPECT_NE(registry.GetScanState(), EScanState::Ready);
	EXPECT_FALSE(registry.GetInitialScanReport().bComplete);
	EXPECT_LT(registry.Live().GetRecordCount(), FileCount) << "the scan was cut short before it analyzed every file";
	EXPECT_EQ(registry.GetCounters().SnapshotsWritten, 0u) << "something was left undone: no exit snapshot";

	std::atomic<bool> bRelease = false;
	pool.Submit(jobs::EWorkPriority::Normal, jobs::NoCancelGroup, [&bRelease]
	{
		const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!bRelease.load() && std::chrono::steady_clock::now() < until)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	});
	const auto start = std::chrono::steady_clock::now();
	EXPECT_FALSE(registry.WaitForInitialScan());
	(void)registry.WaitBeforeBuildWorld();
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	bRelease.store(true);
	EXPECT_LT(seconds, 2.0) << "the waits waited for the other task";
	EXPECT_TRUE(pool.PumpUntil([&] { return pool.IsIdle(); }, 10.0));
	registry.Pump();
	EXPECT_FALSE(registry.IsInitialScanComplete());
	EXPECT_FALSE(bScanCompleted) << "no change set said the scan completed";
	registry.OnAssetsChanged().Remove(handle);
	registry.ShutDown();
	EXPECT_EQ(registry.GetCounters().SnapshotsWritten, 0u);
}
