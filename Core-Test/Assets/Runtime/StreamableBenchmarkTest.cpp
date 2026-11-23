// The streamable manager's runtime benchmarks (M6 brief, piece N6; AssetManager-Design §8.6's budget "load 10k small
// data assets from a warm DDC in <= 300 ms", §8.7's "peak CPU memory during a load <= 1.1 x resident"). How a row is
// judged: ../BenchmarkBudget.h.
//
// - ThousandSmallDataAssetsLoadFromAWarmDdc (normal suite, FixtureSize(1000), a regression guard only) and
//   DISABLED_TenThousandSmallDataAssetsLoadFromAWarmDdc (the nightly, §8.6's 300 ms as the design target): the dev hosts'
//   path over DataAssetFixture.h's set with CBlockingIoBackend - the registry, the build service over a warm BuildState,
//   the DDC, the dispatcher and frt.DataAsset's loader. One untimed warm-up pass (the files in the OS cache), then the
//   median of 5 passes; each pass is a new manager, one Request of every id and one PumpUntil until it completes, and
//   fails the test when a payload's values are not its document's. Figures: LoadMs, MainThreadUsPerAsset (the main
//   thread's CPU time), RequestReleaseNsPerAsset (a request of the resident set and its release), PeakCpuMB (the peak of
//   CAssetHeap + TLSF bytes above the pass's start, sampled at every wait round), ResidentCpuMB (the CpuData pool's charge
//   at all-Ready) and OpenTaskMs (the dispatcher's open tasks); the files opened and the peak's ratio to §8.7's 1.1 x
//   are printed as notes, so a miss of §8.6 can be attributed. The DirectStorage twin is D6c's
//   (DirectStorageIoBackendTest). The 1k set is the normal suite's stated exception to the 200-file rule and to the 2 s
//   rule: about 4k files, built cold once per process (the smallest set whose per-asset cost is above timer noise).
// - IdlePumpAndAPumpWithAHundredChangesOverTenThousandReadySlots (normal suite, FixtureSize(10000)): the one cost every
//   frame pays - CEngineAccess::Pump with 10k Ready slots and nothing to do, median of 1000 calls (IdlePumpUsAt10k,
//   guarded) - and the same pump with 100 loads to publish (PumpWithChangesUs, median of 11, reported), over the fake
//   catalog and backend (CStreamableTestWorld), so no file is touched.
// - DISABLED_LaysTheTenThousandSetOutAsAProjectForTheEditorStartFigure: writes the 10k set's documents and metas into
//   $FRT_N6_PROJECT_DIR/Content for the orchestrator's editor-start figure (§5.11; skipped without the variable).
//
// Guards (Release, Development) are provisional, set from runs of the test alone while other worktrees built (see the
// commit): the orchestrator re-derives them from whole-suite runs (M6 brief, "Tests").
#define FRT_DATA_ASSET_FIXTURE_DESCRIPTOR
#include "Assets/Runtime/DataAssetFixture.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <vector>

#include "TestCommon.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"

#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "BuildConfig.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;
using bench::CheckBudget;
using bench::FixtureSize;
using bench::SBudget;


namespace
{
constexpr const char* Prefix = "[streaming]";

double Median (std::vector<double> Values)
{
	if (Values.empty())
	{
		return 0.0;
	}
	std::sort(Values.begin(), Values.end());
	return Values[Values.size() / 2u];
}

FString Describe (const test::dataset::SLoadPassResult& Pass)
{
	return FString::Format("{} (not Ready {}, mismatches {})", Pass.Error, Pass.NotReady, Pass.Mismatches);
}

// The figures of the warm-DDC load, one budget each (MainThreadUsPerAsset not measured where no thread clock exists).
struct SWarmLoadBudgets
{
	SBudget LoadMs;
	SBudget MainThreadUsPerAsset;
	SBudget RequestReleaseNsPerAsset;
	SBudget PeakCpuMB;
	SBudget ResidentCpuMB;
};

void MeasureWarmDdcLoad (uint32 Count, const SWarmLoadBudgets& Budgets)
{
	test::dataset::SDataAssetSet& set = test::dataset::GetDataAssetSet(Count);
	ASSERT_EQ(set.DocumentFiles, 2u * Count) << "documents and metas written";
	test::dataset::CDataAssetRuntime runtime(set);
	ASSERT_TRUE(runtime.IsOk()) << runtime.GetError().CStr();
	ASSERT_TRUE(runtime.BuildAll()) << runtime.GetError().CStr();

	const test::dataset::SLoadPassResult warmUp = runtime.RunLoadPass();
	ASSERT_TRUE(warmUp.bOk) << "warm-up: " << Describe(warmUp).CStr();
	std::vector<double> load;
	std::vector<double> mainThread;
	std::vector<double> requestRelease;
	std::vector<double> peak;
	std::vector<double> resident;
	std::vector<double> openTasks;
	std::vector<double> filesOpened;
	for (uint32 pass = 0u; pass < 5u; ++pass)
	{
		const test::dataset::SLoadPassResult result = runtime.RunLoadPass();
		ASSERT_TRUE(result.bOk) << "pass " << pass << ": " << Describe(result).CStr();
		load.push_back(result.LoadMs);
		mainThread.push_back(result.MainThreadMs);
		requestRelease.push_back(result.RequestReleaseNs);
		peak.push_back(static_cast<double>(result.PeakCpuBytes));
		resident.push_back(static_cast<double>(result.ResidentCpuBytes));
		openTasks.push_back(result.OpenTaskMs);
		filesOpened.push_back(static_cast<double>(result.FilesOpened));
		std::printf("%s   pass %u: %.3f ms (the Request call %.3f ms), main thread %.3f ms, %u wait rounds, %llu files opened\n", Prefix, pass,
			result.LoadMs, result.RequestMs, result.MainThreadMs, result.Samples, static_cast<unsigned long long>(result.FilesOpened));
	}

	constexpr double MB = 1024.0 * 1024.0;
	const double count = static_cast<double>(Count);
	CheckBudget(Prefix, "LoadMs", Median(load), Budgets.LoadMs, "ms", "(median of 5 passes, each a new manager, after a warm-up pass)");
	const double mainThreadMs = Median(mainThread);
	if (mainThreadMs >= 0.0)
	{
		CheckBudget(Prefix, "MainThreadUsPerAsset", mainThreadMs * 1000.0 / count, Budgets.MainThreadUsPerAsset, "us", "(the main thread's CPU time)");
	}
	else
	{
		std::printf("%s MainThreadUsPerAsset not measured: no thread clock on this platform\n", Prefix);
	}
	CheckBudget(Prefix, "RequestReleaseNsPerAsset", Median(requestRelease) / count, Budgets.RequestReleaseNsPerAsset, "ns",
		"(a request of the resident set, complete at once, and its release)");
	const double peakMB = Median(peak) / MB;
	const double residentMB = Median(resident) / MB;
	CheckBudget(Prefix, "PeakCpuMB", peakMB, Budgets.PeakCpuMB, "MB", "(CAssetHeap + TLSF above the pass's start, sampled at every wait round)");
	CheckBudget(Prefix, "ResidentCpuMB", residentMB, Budgets.ResidentCpuMB, "MB", "(the CpuData pool's charge at all-Ready)");
	CheckBudget(Prefix, "OpenTaskMs", Median(openTasks), SBudget {}, "ms", "(the dispatcher's open tasks, summed)");
	std::printf("%s note: %.0f files opened per pass; peak / resident = %.3f (§8.7: <= 1.1, %s)\n", Prefix, Median(filesOpened),
		residentMB > 0.0 ? peakMB / residentMB : 0.0, residentMB > 0.0 && peakMB <= 1.1 * residentMB ? "met" : "MISSED");
	EXPECT_GT(residentMB, 0.0) << "every payload is charged to the CpuData pool";
}
}


TEST(StreamableBenchmarkTest, ThousandSmallDataAssetsLoadFromAWarmDdc)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "a warm DDC is the dev hosts' path: the registry and the build service are dev tools (Release reads a loose cook)";
#else
	FRT_TEST_MEMORY_POOL();
	// Development guards only (Release has no warm-DDC path), provisional: about 2.5x the slowest of three runs of this test
	// while other worktrees built (LoadMs 35.7-40.6 ms, main thread 32.9-36.4 us per asset, Request and Release 261-432 ns
	// per asset, peak 0.121 MB, resident 0.114 MB); memory is the same on every machine.
	SWarmLoadBudgets budgets;
	budgets.LoadMs = SBudget { -1.0, -1.0, -1.0, 100.0 };
	budgets.MainThreadUsPerAsset = SBudget { -1.0, -1.0, -1.0, 90.0 };
	budgets.RequestReleaseNsPerAsset = SBudget { -1.0, -1.0, -1.0, 1100.0 };
	budgets.PeakCpuMB = SBudget { -1.0, -1.0, -1.0, 0.5 };
	budgets.ResidentCpuMB = SBudget { -1.0, -1.0, -1.0, 0.25 };
	MeasureWarmDdcLoad(FixtureSize(1000u), budgets);
#endif
}

TEST(StreamableBenchmarkTest, DISABLED_TenThousandSmallDataAssetsLoadFromAWarmDdc)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "a warm DDC is the dev hosts' path: the registry and the build service are dev tools (Release reads a loose cook)";
#else
	FRT_TEST_MEMORY_POOL();
	SWarmLoadBudgets budgets;
	budgets.LoadMs = SBudget { 300.0 };   // §8.6
	MeasureWarmDdcLoad(FixtureSize(10000u), budgets);
#endif
}

TEST(StreamableBenchmarkTest, IdlePumpAndAPumpWithAHundredChangesOverTenThousandReadySlots)
{
	FRT_TEST_MEMORY_POOL();
	const uint32 readyCount = FixtureSize(10000u);
	constexpr uint32 ChangeRounds = 11u;
	constexpr uint32 ChangesPerRound = 100u;
	constexpr uint32 IdleCalls = 1000u;
	test::CStreamableTestWorld world(test::SStreamableWorldDesc { .Threads = 4u, .Name = "IdlePump" });
	const uint32 total = readyCount + ChangeRounds * ChangesPerRound;
	std::vector<SAssetId64> ids;
	ids.reserve(total);
	for (uint32 i = 0u; i < total; ++i)
	{
		ids.push_back(test::TestId(i));
		world.AddAsset(ids.back(), test::STestAssetTypes::BlobIndex, { FString::Format("blob {}", i) });
	}

	// The resident set: requested, waited for, published, settled. (Handles keeps every request; reserved, so the references
	// taken to its elements below stay valid.)
	world.Handles.reserve(ChangeRounds + 1u);
	const std::span<const SAssetId64> ready(ids.data(), readyCount);
	world.Handles.push_back(world.Get().Request(ready, ELoadPriority::High));
	const CStreamableHandle& all = world.Handles.back();
	ASSERT_TRUE(world.Get().PumpUntil([&] { return all.IsComplete(); }, 120.0));
	ASSERT_FALSE(all.HasFailures());
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		world.Pump();
	}
	ASSERT_EQ(world.Get().GetStats().SlotsPerState[static_cast<uint32>(EAssetState::Ready)], readyCount);

	std::vector<double> idle;
	idle.reserve(IdleCalls);
	uint32 changedFrames = 0u;
	for (uint32 call = 0u; call < IdleCalls; ++call)
	{
		const double start = test::dataset::NowSeconds();
		world.Pump();
		idle.push_back((test::dataset::NowSeconds() - start) * 1e6);
		changedFrames += world.Get().GetChanges().empty() ? 0u : 1u;
	}
	EXPECT_EQ(changedFrames, 0u) << "an idle pump publishes nothing";

	// Each round: 100 loads finished inside a wait (which publishes nothing), then the one full Pump that publishes them.
	std::vector<double> withChanges;
	for (uint32 round = 0u; round < ChangeRounds; ++round)
	{
		const std::span<const SAssetId64> batch(ids.data() + readyCount + round * ChangesPerRound, ChangesPerRound);
		world.Handles.push_back(world.Get().Request(batch, ELoadPriority::High));
		const CStreamableHandle& handle = world.Handles.back();
		ASSERT_TRUE(world.Get().PumpUntil([&] { return handle.IsComplete(); }, 60.0)) << "round " << round;
		const double start = test::dataset::NowSeconds();
		world.Pump();
		withChanges.push_back((test::dataset::NowSeconds() - start) * 1e6);
		EXPECT_EQ(world.Get().GetChanges().size(), ChangesPerRound) << "round " << round;
	}

	// Provisional guards: 10x what three runs alone measured in Development (0.3 us; Release is no slower), well above the
	// timer's 0.1 us.
	CheckBudget(Prefix, "IdlePumpUsAt10k", Median(idle), SBudget { -1.0, -1.0, 3.0, 3.0 }, "us",
		"(median of 1000 calls: Ready slots held, nothing queued, loading or cached)");
	CheckBudget(Prefix, "PumpWithChangesUs", Median(withChanges), SBudget {}, "us", "(median of 11: 100 loads to publish)");
}

TEST(StreamableBenchmarkTest, DISABLED_LaysTheTenThousandSetOutAsAProjectForTheEditorStartFigure)
{
	const std::filesystem::path project = platform::GetEnvironmentPath("FRT_N6_PROJECT_DIR");
	if (project.empty())
	{
		GTEST_SKIP() << "FRT_N6_PROJECT_DIR names the project to lay the 10k set out in";
	}
	const uint32 written = test::dataset::WriteDataAssetDocuments(project / "Content", 10000u);
	EXPECT_EQ(written, 20000u);
	std::printf("%s laid out 10000 N6Test.SmallData documents and their metas under %s\n", Prefix, FString::FromPath(project / "Content" / "N6Data").CStr());
}
