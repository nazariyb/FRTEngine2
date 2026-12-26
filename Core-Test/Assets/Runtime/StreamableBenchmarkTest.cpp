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
// - DISABLED_LaysTheTenThousandSetOutAsAProjectForTheEditorStartFigure: makes $FRT_N6_PROJECT_DIR - a project FRT.bat new
//   made from Blank or Demo - the synthetic 10k project of the orchestrator's editor-start figure (§5.11; skipped without
//   the variable): the 10k set's documents and metas under Content/N6Data, and N6Test.SmallData in its game module
//   (SmallDataType.h copied as Source/N6SmallData.h, its descriptor in Source/N6SmallData.cpp, registered in the game's
//   RegisterTypes), so the documents gather as data assets once the project is generated again and built. Dev builds
//   only (FRT_WITH_DEV_TOOLS, M7 decision 39): the figure is the editor's, a dev host's; Release skips it.
//
// Guards (Release, Development) follow the everyday guards' rule (0762326): at least 2x the largest reading of the test
// alone (unpinned and on CCD1), 2x the median and 1.25x the largest reading inside whole Core-Test runs, from the
// orchestrator's runs at M6's end (see the commit and _m6/M6-Report.md).
#define FRT_DATA_ASSET_FIXTURE_DESCRIPTOR
#include "Assets/Runtime/DataAssetFixture.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"

#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "BuildConfig.h"
#include "EnginePaths.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;
using bench::CheckBudget;
using bench::FixtureSize;
using bench::SBudget;


namespace
{
constexpr const char* Prefix = test::dataset::BenchmarkPrefix;
using test::dataset::Median;
using test::dataset::SWarmLoadBudgets;
}


TEST(StreamableBenchmarkTest, ThousandSmallDataAssetsLoadFromAWarmDdc)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP()
		<< "a warm DDC is the dev hosts' path: the registry and the build service are dev tools (Release reads a loose cook)";
#else
	FRT_TEST_MEMORY_POOL();
	// Development guards only (Release has no warm-DDC path), from the orchestrator's runs at M6's end (1bb1aa1, the
	// machine otherwise idle): three whole Development Core-Test runs (LoadMs 23.4-24.2 ms, main thread 22.8-23.0 us per
	// asset, Request and Release 239-249 ns per asset) and ten runs of this test alone, five unpinned and five on CCD1
	// (LoadMs 18.7-26.9 ms, main thread 18.1-25.1 us, Request and Release 235-260 ns). Each guard is about 2x the largest
	// alone reading, the largest of the rule's three terms; peak 0.121 MB and resident 0.114 MB are the same on every run
	// and machine, so their guards are about 2x those.
	SWarmLoadBudgets budgets;
	budgets.LoadMs = SBudget { -1.0, -1.0, -1.0, 55.0 };
	budgets.MainThreadUsPerAsset = SBudget { -1.0, -1.0, -1.0, 52.0 };
	budgets.RequestReleaseNsPerAsset = SBudget { -1.0, -1.0, -1.0, 550.0 };
	budgets.PeakCpuMB = SBudget { -1.0, -1.0, -1.0, 0.25 };
	budgets.ResidentCpuMB = SBudget { -1.0, -1.0, -1.0, 0.25 };
	test::dataset::MeasureWarmDdcLoad(FixtureSize(1000u), budgets);
#endif
}

TEST(StreamableBenchmarkTest, DISABLED_TenThousandSmallDataAssetsLoadFromAWarmDdc)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP()
		<< "a warm DDC is the dev hosts' path: the registry and the build service are dev tools (Release reads a loose cook)";
#else
	FRT_TEST_MEMORY_POOL();
	SWarmLoadBudgets budgets;
	budgets.LoadMs = SBudget { 300.0 };   // §8.6
	test::dataset::MeasureWarmDdcLoad(FixtureSize(10000u), budgets);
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

	// Guards from the orchestrator's runs at M6's end: 0.3-0.4 us inside whole Core-Test runs and 0.3-0.5 us alone
	// (unpinned and on CCD1) in both builds, so 1 us is 2x the largest alone reading, ten of the timer's 0.1 us steps.
	CheckBudget(
		Prefix, "IdlePumpUsAt10k", Median(idle), SBudget { -1.0, -1.0, 1.0, 1.0 }, "us",
		"(median of 1000 calls: Ready slots held, nothing queued, loading or cached)");
	CheckBudget(
		Prefix, "PumpWithChangesUs", Median(withChanges), SBudget {}, "us", "(median of 11: 100 loads to publish)");
}

#if FRT_WITH_DEV_TOOLS
namespace
{
// The line a project made from the Demo template (FRT.bat new) declares its game's types with, and the layout's in its
// place.
constexpr FStringView TemplateRegisterTypes = "static void RegisterTypes (frt::SGameTypeRegistrar& /*Registrar*/) {}";
constexpr FStringView LaidOutRegisterTypes =
	"static void RegisterTypes (frt::SGameTypeRegistrar& Registrar) { (void)FRT_REGISTER_TYPES(Registrar.Types, frt::test::dataset::SSmallData); }";
// A game that registers types already (Blank: its scene and shape rows, BlankGame.h): its one FRT_REGISTER_TYPES call
// gains the type as its first.
constexpr FStringView RegisteringRegisterTypes = "static void RegisterTypes (frt::SGameTypeRegistrar& Registrar)";
constexpr FStringView RegisterTypesCall = "FRT_REGISTER_TYPES(Registrar.Types, ";
constexpr FStringView LaidOutRegisterTypesCall = "FRT_REGISTER_TYPES(Registrar.Types, frt::test::dataset::SSmallData, ";
constexpr FStringView GameInstanceInclude = "#include \"GameInstance.h\"";
constexpr FStringView SmallDataInclude = "#include \"N6SmallData.h\"";
// What the game header includes after GameInstance.h, which declares SGameTypeRegistrar only: its definition and the type.
constexpr FStringView LaidOutIncludes = "#include \"Engine/GameTypes.h\"\n#include \"N6SmallData.h\"";

/**
 * Makes the game module of the project at Project (one FRT.bat new made from Blank or Demo) compile and register
 * N6Test.SmallData, so the laid-out documents gather as data assets: SmallDataType.h copied as Source/N6SmallData.h, its
 * descriptor defined in Source/N6SmallData.cpp, and the game header's RegisterTypes registering the type (Demo's empty
 * one replaced; Blank's one FRT_REGISTER_TYPES call given the type first; the struct's closure brings its enum). Again
 * on a project laid out already, it changes nothing in the game header. Empty on success, else what to do by hand.
 */
FString RegisterSmallDataInProject (const std::filesystem::path& Project)
{
	const std::filesystem::path source = Project / "Source";
	const std::filesystem::path type = paths::GetEngineDir() / "Core-Test" / "Assets" / "Runtime" / "SmallDataType.h";
	FString error;
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(type, &error);
	if (!bytes.has_value())
	{
		return FString::Format("cannot read {}: {}", FString::FromPath(type), error);
	}
	if (!platform::WriteFileBytes(source / "N6SmallData.h", std::span<const uint8>(*bytes))
		|| !platform::WriteFileText(
			source / "N6SmallData.cpp",
			"// N6Test.SmallData's descriptor (Core-Test's StreamableBenchmarkTest laid this project out).\n"
			"#define FRT_DATA_ASSET_FIXTURE_DESCRIPTOR\n#include \"N6SmallData.h\"\n"))
	{
		return FString::Format("cannot write N6SmallData.h and N6SmallData.cpp under {}", FString::FromPath(source));
	}
	std::error_code ec;
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(source, ec))
	{
		if (!entry.is_regular_file(ec) || entry.path().extension() != ".h"
			|| entry.path().filename() == "N6SmallData.h")
		{
			continue;
		}
		const std::optional<FString> text = platform::ReadFileText(entry.path());
		if (!text.has_value())
		{
			continue;
		}
		if (text->Contains(SmallDataInclude))
		{
			return {};   // laid out before
		}
		if (!text->Contains(GameInstanceInclude))
		{
			continue;
		}
		FString registered;
		const FStringView view = text->View();
		if (text->Contains(TemplateRegisterTypes))
		{
			registered = text->Replace(TemplateRegisterTypes, LaidOutRegisterTypes);
		}
		else if (text->Contains(RegisteringRegisterTypes) && view.Find(RegisterTypesCall) != FStringView::NotFound
			&& view.Find(RegisterTypesCall) == view.FindLast(RegisterTypesCall))
		{
			registered = text->Replace(RegisterTypesCall, LaidOutRegisterTypesCall);
		}
		else
		{
			continue;
		}
		const FString patched = std::move(registered)
			.Replace(GameInstanceInclude, FString::Format("{}\n{}", GameInstanceInclude, LaidOutIncludes).View());
		if (!platform::WriteFileText(entry.path(), patched.View()))
		{
			return FString::Format("cannot write {}", FString::FromPath(entry.path()));
		}
		return {};
	}
	return FString::Format(
		"no header under {} includes GameInstance.h and declares the template's RegisterTypes (Demo's empty one, "
		"or one with a single FRT_REGISTER_TYPES call): include N6SmallData.h in the game's header and register "
		"frt::test::dataset::SSmallData in its RegisterTypes by hand",
		FString::FromPath(source));
}
}
#endif

TEST(StreamableBenchmarkTest, DISABLED_LaysTheTenThousandSetOutAsAProjectForTheEditorStartFigure)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP()
		<< "a tool for the editor-start figure, a dev host's: the registry, metas and the editor are dev tools";
#else
	const std::filesystem::path project = platform::GetEnvironmentPath("FRT_N6_PROJECT_DIR");
	if (project.empty())
	{
		GTEST_SKIP()
			<< "FRT_N6_PROJECT_DIR names the project to lay the 10k set out in (FRT.bat new --template=Blank makes one)";
	}
	ASSERT_TRUE(std::filesystem::is_directory(project / "Source"))
		<< "not a project with a game module: " << FString::FromPath(project).CStr();
	const FString registration = RegisterSmallDataInProject(project);
	ASSERT_TRUE(registration.IsEmpty()) << registration.CStr();
	const uint32 written = test::dataset::WriteDataAssetDocuments(project / "Content", 10000u);
	EXPECT_EQ(written, 20000u);
	std::printf(
		"%s laid out 10000 N6Test.SmallData documents and their metas under %s, and N6Test.SmallData in the game module "
		"(Source/N6SmallData.h and .cpp, registered in its RegisterTypes): generate and build the project (FRT.bat generate and build "
		"--project=<its .frtproject>, the new .cpp needs the generate) before the editor-start figure\n",
		Prefix, FString::FromPath(project / "Content" / "N6Data").CStr());
#endif
}
