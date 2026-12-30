// The game module's loader and its release barrier (Engine/GameModule.h, Platform/Module.h, Platform/ModuleRelease.h;
// design §6.1 "Module start-up and release", §6.7, M5 decision 29). Invariants: a module built for an older ABI is refused
// with the message naming its README migration note and asking for the rebuild (M9a decision 1), and version 10's game
// code with the note's edits, rebuilt against today's headers, loads (the frozen Blank template) and plays the same world
// (the frozen Demo); modules
// load, export and unload from any directory; a module's build stamp is its own and the same for every copy of one
// build; and nothing of a module runs once it is unloaded - every job running or queued in its code is drained or
// dropped, every pending callable it made is destroyed while its code is still mapped, a build of its step and a decode
// in it end before the image goes, completions of the old epoch are discarded, and the image is really unmapped. The
// barrier runs every phase in order around the drain and the unload, the CPU profiler collects the scopes the unload
// itself recorded, and an engine's shutdown unloads its module through the same barrier.
//
// The modules: Core-TestGame and Core-TestGameStale (Core-Test/TestGame/TestGame.h) and the frozen v10 templates, all
// DLLs in Debug and Development only (a test that needs one fails when it is missing there, and skips in Release, where
// games are linked in); Core-TestModule (Core-Test/TestModule/TestModule.h), a DLL in every configuration.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Meta/MigrationsTestUtils.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "BuildConfig.h"
#include "TestGame/TestGame.h"
#include "TestModule/TestModule.h"
#if FRT_BUILD_DEVELOPMENT && !defined(FRT_HEADLESS)
#include "Graphics/MaterialGoldens.h"
#include "Graphics/MaterialStageWorld.h"
#include "Log/LogCapture.h"
#endif

#include "Assets/AssetRegistry.h"
#include "Assets/BuildScheduler.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetRepairs.h"
#include "EnginePaths.h"
#include "Containers/String.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Module.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Profiler/CpuProfiler.h"
#include "Reflect/TypeRegistry.h"
#if FRT_BUILD_DEVELOPMENT && !defined(FRT_HEADLESS)
#include "Assets/Manager/LoadSet.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MeshType.h"
#include "ECS/CoreComponents.h"
#include "ECS/World.h"
#include "Entity.h"
#include "GameInstance.h"
#include "Graphics/Model.h"
#include "Input/InputSystem.h"
#include "Input/PlatformInput.h"
#include "Math/Comp_LocalTransform.h"
#include "Project/Project.h"
#include "WorldScene.h"
#endif

using namespace frt;
using namespace frt::test_game;


namespace
{
using platform::EModuleReleasePhase;

constexpr std::chrono::seconds Watchdog(10);

// A module the test needs, built with Core-Test in Debug and Development: missing is a failure, never a silent skip.
::testing::AssertionResult IsBuilt (const std::filesystem::path& File)
{
	std::error_code ec;
	if (std::filesystem::is_regular_file(File, ec))
	{
		return ::testing::AssertionSuccess();
	}
	return ::testing::AssertionFailure()
		<< FString::FromPath(File).CStr()
		<< " is missing: it is built with Core-Test (Premake/Projects/core-test.lua); build the engine (FRT.bat build)";
}

#if !FRT_MONOLITHIC
const char* PhaseName (EModuleReleasePhase Phase)
{
	switch (Phase)
	{
		case EModuleReleasePhase::Gate: return "Gate";
		case EModuleReleasePhase::Discard: return "Discard";
		case EModuleReleasePhase::Callbacks: return "Callbacks";
		case EModuleReleasePhase::ReleaseImage: return "ReleaseImage";
		case EModuleReleasePhase::ReleaseTypes: return "ReleaseTypes";
		case EModuleReleasePhase::ReleaseModule: return "ReleaseModule";
		case EModuleReleasePhase::Verify: return "Verify";
		case EModuleReleasePhase::AfterUnload: return "AfterUnload";
	}
	return "?";
}

// The phases every release runs, in order (Verify in Debug only).
std::vector<EModuleReleasePhase> ExpectedPhases ()
{
	std::vector<EModuleReleasePhase> phases {
		EModuleReleasePhase::Gate, EModuleReleasePhase::Discard, EModuleReleasePhase::Callbacks,
		EModuleReleasePhase::ReleaseImage, EModuleReleasePhase::ReleaseTypes, EModuleReleasePhase::ReleaseModule
	};
#if FRT_BUILD_DEBUG
	phases.push_back(EModuleReleasePhase::Verify);
#endif
	phases.push_back(EModuleReleasePhase::AfterUnload);
	return phases;
}


// Records what it sees: each phase, whether the module's file was still mapped then and the pool's epoch; each load.
// Removes itself when destroyed, as an object listener must.
class CRecordingListener final : public platform::IModuleReleaseListener
{
public:
	explicit CRecordingListener (const jobs::CWorkerPool* InPool = nullptr)
		: Pool(InPool)
	{
		const bool bAdded = platform::AddModuleReleaseListener(*this);
		EXPECT_TRUE(bAdded);
	}

	virtual ~CRecordingListener () override { platform::RemoveModuleReleaseListener(*this); }

	virtual void OnModuleRelease (EModuleReleasePhase Phase, const platform::SModuleImage& Image) override
	{
		Phases.push_back(Phase);
		Images.push_back(Image);
		Mapped.push_back(!WatchedFile.empty() && platform::IsModuleLoaded(WatchedFile));
		Epochs.push_back(Pool != nullptr ? Pool->GetEpoch() : 0u);
		if (OnPhase)
		{
			OnPhase(Phase, Image);
		}
	}

	virtual void OnModuleLoaded (const platform::SModuleLoadInfo& Info) override
	{
		Loads.push_back(SLoad { Info.Image, std::vector<uint16>(Info.ChangedTypes.begin(), Info.ChangedTypes.end()) });
	}

	// Forgets the phases seen so far (a load's own barrier), keeping the loads.
	void ForgetPhases ()
	{
		Phases.clear();
		Images.clear();
		Mapped.clear();
		Epochs.clear();
	}


	struct SLoad
	{
		platform::SModuleImage Image;
		std::vector<uint16> ChangedTypes;
	};


	const jobs::CWorkerPool* Pool = nullptr;
	std::filesystem::path WatchedFile;
	TUniqueFunction<void(EModuleReleasePhase, const platform::SModuleImage&)> OnPhase;
	std::vector<EModuleReleasePhase> Phases;
	std::vector<platform::SModuleImage> Images;
	std::vector<bool> Mapped;
	std::vector<uint64> Epochs;
	std::vector<SLoad> Loads;
};


size_t IndexOf (const std::vector<EModuleReleasePhase>& Phases, EModuleReleasePhase Phase)
{
	return static_cast<size_t>(std::find(Phases.begin(), Phases.end(), Phase) - Phases.begin());
}

template <typename F>
F FindHook (const CGameModule& Module, const char* Name)
{
	return reinterpret_cast<F>(Module.FindSymbol(Name));
}
#endif

// The hot-reload copies (<Directory>/HotReload/<pid>-<n>, GameModule.cpp) this process left in Directory: none once every
// module it loaded from there was unloaded or refused.
std::vector<std::filesystem::path> GetOwnHotReloadCopies (const std::filesystem::path& Directory)
{
	std::vector<std::filesystem::path> copies;
	const FString prefix = FString::Format("{}-", platform::GetCurrentProcessId());
	std::error_code ec;
	for (const std::filesystem::directory_entry& entry :
		std::filesystem::directory_iterator(Directory / "HotReload", ec))
	{
		if (FString::FromPath(entry.path().filename()).StartsWith(prefix))
		{
			copies.push_back(entry.path());
		}
	}
	return copies;
}


// Core-TestModule-<config>.dll copied into a directory whose name is not ASCII; removed with it.
class CNonAsciiModuleCopy
{
public:
	CNonAsciiModuleCopy ()
	{
		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Модуль 模块 😀 {}", platform::GetCurrentProcessId()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::create_directories(Dir, ec);
		const std::filesystem::path source = test::GetTestModulePath();
		File = Dir / source.filename();
		std::filesystem::copy_file(source, File, std::filesystem::copy_options::overwrite_existing, ec);
	}

	~CNonAsciiModuleCopy ()
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
	}

	std::filesystem::path Dir;
	std::filesystem::path File;
};
}


TEST(GameModule, ModulesLoadExportAndUnloadFromADirectoryWhoseNameIsNotAscii)
{
	const CNonAsciiModuleCopy copy;
	ASSERT_TRUE(IsBuilt(test::GetTestModulePath()));
	ASSERT_TRUE(IsBuilt(copy.File));

	platform::SModuleLoadError error;
	void* const module = platform::LoadModule(copy.File, &error);
	ASSERT_NE(module, nullptr) << error.Code << ": " << error.Message.CStr();
	EXPECT_TRUE(platform::IsModuleLoaded(copy.File));
	EXPECT_EQ(platform::GetModuleImage(module).Begin, module) << "a module's handle is its image's base";

	const auto addOne = platform::FindModuleFunction<test_module::AddOneFunction>(module, test_module::AddOneName);
	ASSERT_NE(addOne, nullptr);
	int total = 0;
	addOne(total);
	EXPECT_EQ(total, 1);
	EXPECT_EQ(platform::FindModuleSymbol(module, "FrtTestModule_NoSuchExport"), nullptr);

	ASSERT_TRUE(platform::UnloadModule(module));
	EXPECT_FALSE(platform::IsModuleLoaded(copy.File)) << "the image is still mapped after its last reference went";
}

TEST(GameModule, AModuleThatDoesNotExistIsAFailureThatSaysWhy)
{
	platform::SModuleLoadError error;
	const std::filesystem::path missing = std::filesystem::temp_directory_path() / "FRT Немає модуля" / "Nothing.dll";
	EXPECT_EQ(platform::LoadModule(missing, &error), nullptr);
	EXPECT_NE(error.Code, 0u);
	EXPECT_FALSE(error.Message.IsEmpty());
	EXPECT_FALSE(platform::IsModuleLoaded(missing));
	EXPECT_FALSE(platform::UnloadModule(nullptr));
}

TEST(GameModule, TheExecutablesBuildStampIsItsLinkTime)
{
	const platform::SCodeStamp stamp = platform::GetModuleBuildStamp(platform::GetModuleImage(nullptr));
	EXPECT_NE(stamp, platform::SCodeStamp {}) << "the executable has a TimeDateStamp";
	for (size_t i = 4u; i < sizeof(stamp.Bytes); ++i)
	{
		EXPECT_EQ(stamp.Bytes[i], 0u) << "byte " << i
			<< ": the executable's stamp is its 4-byte TimeDateStamp, zero-padded";
	}
	EXPECT_EQ(platform::GetModuleBuildStamp(platform::SModuleImage {}), platform::SCodeStamp {});
}

TEST(GameModule, FileWritesAndProcessesAreSeenAsTheyAre)
{
	const std::filesystem::path file = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Запис {}.bin", platform::GetCurrentProcessId()).ToPath();
	{
		std::ofstream writer(file, std::ios::binary);
		ASSERT_TRUE(writer.is_open());
		EXPECT_FALSE(platform::IsFileWriteFinished(file)) << "a file another handle has open is still being written";
	}
	EXPECT_TRUE(platform::IsFileWriteFinished(file));
	std::error_code ec;
	std::filesystem::remove(file, ec);
	EXPECT_TRUE(platform::IsFileWriteFinished(file)) << "a missing file is finished";

	EXPECT_TRUE(platform::IsProcessAlive(platform::GetCurrentProcessId()));
	EXPECT_FALSE(platform::IsProcessAlive(0u));
}

// ---- The asset registry's work and the barrier's drain (child process: a hang must end in a failure) ----


namespace
{
// Sets a flag in Gate. Registered before the registry, so its Gate runs first: a thread waiting for the flag knows the
// release has begun, and the registry's Gate (which waits for its repairs) is about to run or running.
class CGateFlag final : public platform::IModuleReleaseListener
{
public:
	CGateFlag () { bAdded = platform::AddModuleReleaseListener(*this); }
	virtual ~CGateFlag () override { platform::RemoveModuleReleaseListener(*this); }

	virtual void OnModuleRelease (EModuleReleasePhase Phase, const platform::SModuleImage&) override
	{
		if (Phase == EModuleReleasePhase::Gate)
		{
			bGate.store(true);
		}
	}

	bool bAdded = false;
	std::atomic<bool> bGate = false;
};


/**
 * A writer registry with meta repairs whose run is queued on the pool (behind a job holding its only worker) when a
 * module's barrier drains the pool, with no listener in front of the registry but a flag. Nobody else waits for the
 * registry: its own Gate lets the run finish (a second thread frees the worker once Gate has begun), since a drain that
 * destroyed the run's completion would leave the repairs working for good (no run of theirs would start again).
 * Prints whether the repairs worked when the release began and after it, then that ShutDown returned (it waits until
 * the repairs work no more, or nothing can change any more).
 */
int RunRegistryRepairsReleaseChild (std::span<const FString> /*Arguments*/)
{
	const test::rules::CRulesTree tree("Ремонт і реліз");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	for (int i = 0; i < 8; ++i)
	{
		tree.WriteProjectContent(FString::Format("Тека {}/Нотатка {}.txt", i % 2, i));
	}
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	const CGateFlag flag;
	test::CRecordingVcsProvider vcs;
	assets::SLifecycleDesc lifecycle;
	lifecycle.Providers = { { assets::ProjectMountId, &vcs } };
	lifecycle.ProjectSalt = "release-repairs";
	lifecycle.bRepairs = true;
	assets::SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const assets::CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	desc.bWriter = true;
	desc.bLoadSnapshots = false;
	desc.bSnapshotAtShutDown = false;
	desc.Lifecycle = &lifecycle;
	assets::CAssetRegistry registry(std::move(desc));
	registry.Start();
	assets::CAssetRepairs* repairs = registry.GetRepairs();
	if (!flag.bAdded || repairs == nullptr || !registry.WaitForInitialScan(30.0)
		|| !repairs->Settle(assets::GetLifecycleNowMs(), 30.0))
	{
		std::printf("no start\n");
		return 3;
	}

	// The pool's only worker held; a run of the repairs queued behind it.
	std::atomic<bool> bHolding = false;
	std::atomic<bool> bFree = false;
	pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [&bHolding, &bFree]
	{
		bHolding.store(true);
		const auto deadline = std::chrono::steady_clock::now() + Watchdog;
		while (!bFree.load() && !jobs::CWorkerPool::IsCancelled() && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	});
	while (!bHolding.load())
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	repairs->OnRulesChanged();
	repairs->Tick(assets::GetLifecycleNowMs());
	const bool bWorkingBefore = repairs->IsWorking();
	std::thread freer([&flag, &bFree]
	{
		const auto deadline = std::chrono::steady_clock::now() + Watchdog;
		while (!flag.bGate.load() && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		bFree.store(true);
	});
	static const uint8 fakeImage[16] = {};
	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&pool] { pool.CancelAllAndDrain(); };
	platform::RunModuleRelease(platform::SModuleImage { fakeImage, fakeImage + sizeof(fakeImage) }, steps);
	pool.BumpEpoch();   // as CGameModule::Unload does after AfterUnload
	freer.join();
	std::printf("working before %d after %d\n", bWorkingBefore ? 1 : 0, repairs->IsWorking() ? 1 : 0);
	std::fflush(stdout);
	registry.ShutDown();
	std::printf("shut down\n");
	std::fflush(stdout);
	return 0;
}

const bool bRegistryRepairsReleaseChildRegistered =
	test::RegisterChildMode("engine-registry-repairs-release", &RunRegistryRepairsReleaseChild);
}


// A module release while the asset registry's meta repairs have a run in flight, the one job of the registry's own that
// no loss-aware path re-issues: the registry, a module-release listener needing no other in front of it (there is no
// engine gate any more), lets the run finish at its own Gate, so the drain loses none of it and the registry still shuts
// down - as it must when the editor reloads its game module while the repairs run. The registry's scans and snapshot
// load across a drain: RegistryTypeTablesTest.AModuleBarrierThatDrainsThePoolLosesNoneOfTheRegistrysScansOrItsSnapshotLoad.
TEST(GameModule, TheAssetRegistryFinishesItsRepairsRunAtGateBeforeTheBarrierDrainsThePool)
{
	const std::vector<FString> arguments { FString(test::ChildModeSwitch) + "engine-registry-repairs-release" };
	const test::SProcessResult result =
		test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(60));
	ASSERT_EQ(result.ExitCode, 0) << "the registry did not shut down after the drain (killed after 60 s): "
		<< result.Output.CStr() << result.Errors.CStr();
	EXPECT_EQ(result.Output.Replace("\r\n", "\n"), "working before 1 after 0\nshut down\n") << result.Errors.CStr();
}

// With the meta repairs idle, the registry's Gate waits for nothing and runs nothing: a pool completion waiting for the
// pump - the module's code, for all the registry knows - is destroyed unrun by the barrier's drain (§6.7 step 3), never
// run at the registry's Gate.
TEST(GameModule, TheAssetRegistrysGateRunsNoPoolCompletionWhenItsRepairsAreIdle)
{
	const test::rules::CRulesTree tree("Ремонт без роботи");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Тека/Нотатка.txt");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	test::CRecordingVcsProvider vcs;
	assets::SLifecycleDesc lifecycle;
	lifecycle.Providers = { { assets::ProjectMountId, &vcs } };
	lifecycle.ProjectSalt = "idle-repairs";
	lifecycle.bRepairs = true;
	assets::SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const assets::CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	desc.bWriter = true;
	desc.bLoadSnapshots = false;
	desc.bSnapshotAtShutDown = false;
	desc.Lifecycle = &lifecycle;
	assets::CAssetRegistry registry(std::move(desc));
	registry.Start();
	assets::CAssetRepairs* repairs = registry.GetRepairs();
	ASSERT_NE(repairs, nullptr);
	ASSERT_TRUE(registry.WaitForInitialScan(30.0));
	ASSERT_TRUE(repairs->Settle(assets::GetLifecycleNowMs(), 30.0));
	ASSERT_TRUE(pool.PumpUntil([&] { return pool.IsIdle(); }, 30.0));
	ASSERT_FALSE(repairs->IsWorking());

	bool bCompletionRan = false;
	std::atomic<bool> bWorked = false;
	pool.Submit(
		jobs::EWorkPriority::High, jobs::NoCancelGroup, [&bWorked] { bWorked.store(true); },
		[&bCompletionRan] { bCompletionRan = true; });
	// The task ended and handed its completion over in one step (WorkerPool.cpp RunTask): its worker is idle.
	ASSERT_TRUE(test::WaitUntil([&]
	{
		const jobs::SWorkerPoolStats stats = pool.GetStats();
		return bWorked.load() && stats.Running == 0u && stats.CompletionsWaiting >= 1u;
	}, std::chrono::seconds(30)));

	static const uint8 fakeImage[16] = {};
	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&pool] { pool.CancelAllAndDrain(); };
	platform::RunModuleRelease(platform::SModuleImage { fakeImage, fakeImage + sizeof(fakeImage) }, steps);
	pool.BumpEpoch();
	pool.PumpCompletions();
	EXPECT_FALSE(bCompletionRan) << "the registry's Gate pumped the pool's completions with its repairs idle";
	registry.ShutDown();
}

// Why a module of another ABI is refused, in every configuration: Release checks the game linked into its executable, which
// Core-Test has not, so the text is asked for itself. Seen failing with the version branch taken out: the first case.
TEST(GameModule, ARefusedModuleNamesTheReadmeNoteWhenItIsOlderAndOnlyTheRebuildOtherwise)
{
	EXPECT_EQ(
		CGameModule::DescribeAbiMismatch("the linked game module", FRT_GAME_MODULE_ABI - 0x10000u),
		FString::Printf(
			"the linked game module was built for game API version %u, this engine is %u: apply README.md's 'ABI version %u' edits, "
			"then rebuild it",
			FRT_GAME_API_VERSION - 1u, FRT_GAME_API_VERSION, FRT_GAME_API_VERSION));
	// The other headless layout, a newer engine's module, and one that gives no version.
	for (const uint32 built : { FRT_GAME_MODULE_ABI ^ 0x100u, FRT_GAME_MODULE_ABI + 0x10000u, 0x1u })
	{
		EXPECT_EQ(
			CGameModule::DescribeAbiMismatch("'Game.dll'", built),
			FString::Printf(
				"'Game.dll' was built for another engine ABI (0x%08x, expected 0x%08x): rebuild it", built,
				FRT_GAME_MODULE_ABI));
	}
}

#if FRT_MONOLITHIC

// Release links Core-Test without a game: FrtCreateGame, FrtGameModuleAbi, FrtGameModuleName and FrtRegisterGameTypes
// bind to their fallbacks (/ALTERNATENAME, Engine/GameModule.cpp), and the loader says no game is linked in.
TEST(GameModule, CoreTestLinksWithoutAGameAndLoadsNone)
{
	CGameModule module;
	module.SetQuiet(true);
	EXPECT_FALSE(module.Load(ModuleName));
	EXPECT_FALSE(module.IsLoaded());
	EXPECT_TRUE(module.GetLoadError().Contains("no game module is linked")) << module.GetLoadError().CStr();
	EXPECT_EQ(module.GetRegisteredTypeCount(), 0u);
}

TEST(GameModule, TheGameModulesOfTheTestsAreDllsOfDebugAndDevelopmentOnly)
{
	GTEST_SKIP()
		<< "Release is monolithic: Core-TestGame, Core-TestGameStale and the frozen templates' DLLs exist in Debug and "
			"Development only, so the tests that load them run there";
}

#else

TEST(GameModule, AModuleBuiltForAnotherAbiIsRefusedWithTheRebuildMessage)
{
	const std::filesystem::path file = GetModuleFile(GetTestBinariesDir(), StaleModuleName);
	ASSERT_TRUE(IsBuilt(file));
	CRecordingListener listener;
	CGameModule module;
	module.SetQuiet(true);
	EXPECT_FALSE(module.Load(StaleModuleName, GetTestBinariesDir()));
	EXPECT_FALSE(module.IsLoaded());
	// M9a decision 1: an older module's refusal names both versions and the README note to apply before the rebuild.
	EXPECT_TRUE(module.GetLoadError().Contains(FString::Printf(
		"was built for game API version %u, this engine is %u: apply README.md's "
		"'ABI version %u' edits, then rebuild it",
		FRT_GAME_API_VERSION - 1u, FRT_GAME_API_VERSION, FRT_GAME_API_VERSION)))
		<< module.GetLoadError().CStr();
	EXPECT_TRUE(module.GetLoadError().EndsWith("rebuild it")) << module.GetLoadError().CStr();
	const std::optional<FString> readme = platform::ReadFileText(paths::GetEngineDir() / "README.md");
	ASSERT_TRUE(readme.has_value());
	EXPECT_TRUE(readme->Contains(FString::Printf("**ABI version %u**", FRT_GAME_API_VERSION)))
		<< "README.md has no note of that name";
	EXPECT_TRUE(readme->Contains(FString::Printf("**Migration from %u", FRT_GAME_API_VERSION - 1u)))
		<< "README.md's note lists no edits";
	EXPECT_FALSE(module.IsMissing()) << "the build is there: it does not load";
	EXPECT_EQ(module.GetName(), StaleModuleName) << "the name is kept, so the next build is loaded the same way";
	EXPECT_TRUE(module.GetLoadedPath().empty());
	EXPECT_EQ(module.GetRegisteredTypeCount(), 0u) << "a refused module registers nothing";
	EXPECT_TRUE(listener.Phases.empty()) << "nothing was loaded, so nothing was released";
	EXPECT_TRUE(listener.Loads.empty());
	// By base name: the module was loaded from its hot-reload copy, never from the build output itself.
	EXPECT_FALSE(platform::IsModuleLoaded(file.filename())) << "the refused module is still mapped";
	EXPECT_TRUE(GetOwnHotReloadCopies(GetTestBinariesDir()).empty())
		<< "the refused module's copy stays in the binaries";
}

// M9a decision 1 for a module the loader refuses before its version can be asked (a DLL importing what a version removed: the
// OS loader fails on its imports): the refusal still names the README note. A file that is no DLL stands in for it here (the
// loader refuses it the same way, before any export is read). Seen failing before the hint: "error 193: ..." alone.
TEST(GameModule, AModuleTheLoaderRefusesNamesTheReadmeNoteOfThisGameApiVersion)
{
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Модуль 外观 {}", platform::GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	const std::unique_ptr<const std::filesystem::path, void (*)(const std::filesystem::path*)> removeDir(
		&dir, [] (const std::filesystem::path* Dir)
	{
		std::error_code ignored;
		std::filesystem::remove_all(*Dir, ignored);
	});
	constexpr FStringLiteral name = "Core-TestGameNotADll";
	ASSERT_TRUE(platform::WriteFileBytes(GetModuleFile(dir, name), std::vector<uint8>(4096u, 0x5au)));
	CGameModule module;
	module.SetQuiet(true);
	EXPECT_FALSE(module.Load(name, dir));
	EXPECT_FALSE(module.IsLoaded());
	EXPECT_FALSE(module.IsMissing()) << "the file is there: it does not load";
	EXPECT_TRUE(module.GetLoadError().StartsWith(FString::Format("cannot load game module '{}'", name)))
		<< module.GetLoadError().CStr();
	EXPECT_TRUE(module.GetLoadError().EndsWith(
		FString::Printf("apply README.md's 'ABI version %u' edits, then rebuild it", FRT_GAME_API_VERSION)))
		<< module.GetLoadError().CStr();
}

// Version 10's game code (Core-Test/FrozenTemplates/v10/Blank, which the v11 note edits nowhere), rebuilt against today's
// headers by gameProject, is a v11 module: it registers its two reflected types (BlankData.h's) and touches none of the
// registrar's asset members.
TEST(GameModule, TheFrozenBlankTemplateLoadsPassesTheAbiCheckAndRegistersItsTwoTypes)
{
	ASSERT_TRUE(IsBuilt(GetModuleFile(GetFrozenBlankBinariesDir(), "FrozenTemplate-Blank")));
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	const CCoreModuleReleaseListener core;
	CGameModule module(&pool);
	module.SetQuiet(true);
	ASSERT_TRUE(module.Load("FrozenTemplate-Blank", GetFrozenBlankBinariesDir())) << module.GetLoadError().CStr();
	EXPECT_TRUE(module.GetLoadError().IsEmpty());
	EXPECT_EQ(module.GetRegisteredTypeCount(), 2u) << "BlankData.h's shape row and scene types";
	EXPECT_EQ(module.GetRefusedTypeCount(), 0u);
	const CGameModule::SAssetRegistrations& registrations = module.GetAssetRegistrations();
	EXPECT_EQ(
		registrations.AssetTypes.Offered + registrations.Importers.Offered + registrations.Builders.Offered
			+ registrations.Validators.Offered,
		0u)
		<< "Blank offers no asset member of the registrar";
	EXPECT_NE(module.GetCodeStamp(), platform::SCodeStamp {});
	const std::filesystem::path loaded = module.GetLoadedPath();
	EXPECT_TRUE(platform::IsModuleLoaded(loaded));
	module.Unload();
	EXPECT_FALSE(platform::IsModuleLoaded(loaded));
}

TEST(GameModule, AGameModulesBuildStampIsItsOwnAndTheSameForEveryLoadOfOneBuild)
{
	ASSERT_TRUE(IsBuilt(GetModuleFile(GetTestBinariesDir(), ModuleName)));
	ASSERT_TRUE(IsBuilt(test::GetTestModulePath()));
	const CCoreModuleReleaseListener core;
	CGameModule module;
	module.SetQuiet(true);

	ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();
	const platform::SCodeStamp first = module.GetCodeStamp();
	EXPECT_EQ(first, platform::GetModuleBuildStamp(module.GetImage()));
	const std::filesystem::path firstCopy = module.GetLoadedPath();
	EXPECT_TRUE(platform::IsModuleLoaded(firstCopy.filename())) << "a loaded copy is found by its file's name alone";
	ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();
	const platform::SCodeStamp second = module.GetCodeStamp();
	EXPECT_NE(module.GetLoadedPath(), firstCopy) << "hot reload loads every build from a copy of its own";
	EXPECT_FALSE(platform::IsModuleLoaded(firstCopy));
	module.Unload();

	EXPECT_NE(first, platform::SCodeStamp {}) << "a DLL linked with a PDB has a CodeView record";
	EXPECT_EQ(first, second) << "two copies of one build";

	void* const other = platform::LoadModule(test::GetTestModulePath());
	ASSERT_NE(other, nullptr);
	const platform::SCodeStamp otherStamp = platform::GetModuleBuildStamp(platform::GetModuleImage(other));
	platform::UnloadModule(other);
	EXPECT_NE(otherStamp, platform::SCodeStamp {});
	EXPECT_NE(otherStamp, first) << "another module, another PDB";
}

// Load: the ABI check, then FrtRegisterGameTypes (GameInstance::RegisterTypes, once per load, reading the variant), then
// OnModuleLoaded for every listener. A reload of the same build changes no type's schema record; a Load that fails after
// releasing a module still tells the listeners (an empty image: no module now).
TEST(GameModule, LoadRegistersTheGamesTypesAndTellsTheListenersWhatChanged)
{
	ASSERT_TRUE(IsBuilt(GetModuleFile(GetTestBinariesDir(), ModuleName)));
	// Given back however the test ends: a later test loading Core-TestGame in this process registers the base variant.
	const test::CScopedEnvironment variant("FRT_TEST_GAME_VARIANT", "layout");
	ASSERT_EQ(platform::GetEnvironmentValue("FRT_TEST_GAME_VARIANT"), FString("layout"));
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	const CCoreModuleReleaseListener core;
	CRecordingListener listener(&pool);
	CGameModule module(&pool);
	module.SetQuiet(true);

	ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();
	const auto getVariant = FindHook<GetVariantFunction>(module, GetVariantName);
	const auto getRegisterCalls = FindHook<GetRegisterCallsFunction>(module, GetRegisterCallsName);
	ASSERT_NE(getVariant, nullptr);
	ASSERT_NE(getRegisterCalls, nullptr);
	EXPECT_STREQ(getVariant(), "layout");
	EXPECT_EQ(getRegisterCalls(), 1u);
	EXPECT_EQ(module.GetRefusedTypeCount(), 0u);
	ASSERT_EQ(listener.Loads.size(), 1u);
	EXPECT_EQ(listener.Loads[0].Image.Begin, module.GetImage().Begin);
	EXPECT_EQ(listener.Loads[0].Image.End, module.GetImage().End);
	// Whatever the first load registered is new; none of it is a Core type.
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	for (const uint16 type : listener.Loads[0].ChangedTypes)
	{
		const reflect::STypeInfo* info = types.Get(type);
		ASSERT_NE(info, nullptr) << type;
		EXPECT_TRUE(info->Desc != nullptr && module.GetImage().Contains(info->Desc)) << FString(info->Name).CStr();
	}
	// Nothing was loaded before, so nothing was released; the barrier ran all the same, with no image, because the
	// registration changes the type registry that workers read between barriers.
	EXPECT_EQ(listener.Phases, ExpectedPhases());
	for (const platform::SModuleImage& image : listener.Images)
	{
		EXPECT_EQ(image.Begin, nullptr);
	}
	listener.ForgetPhases();

	// The same build again: released, loaded, nothing changed.
	const std::filesystem::path firstCopy = module.GetLoadedPath();
	ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();
	EXPECT_FALSE(platform::IsModuleLoaded(firstCopy)) << "the released module is still mapped";
	EXPECT_EQ(FindHook<GetRegisterCallsFunction>(module, GetRegisterCallsName)(), 1u) << "once per load";
	EXPECT_EQ(listener.Phases, ExpectedPhases());
	ASSERT_EQ(listener.Loads.size(), 2u);
	EXPECT_TRUE(listener.Loads[1].ChangedTypes.empty()) << listener.Loads[1].ChangedTypes.size() << " type(s) changed";

	// A build that does not load: the old one is released all the same, and the listeners hear that no module came.
	const std::filesystem::path secondCopy = module.GetLoadedPath();
	EXPECT_FALSE(module.Load("Core-TestGameThatIsNotBuilt", GetTestBinariesDir()));
	EXPECT_FALSE(platform::IsModuleLoaded(secondCopy)) << "the released module is still mapped";
	EXPECT_FALSE(module.GetLoadError().IsEmpty());
	EXPECT_TRUE(module.IsMissing()) << "no file: not built";
	ASSERT_EQ(listener.Loads.size(), 3u);
	EXPECT_EQ(listener.Loads[2].Image.Begin, nullptr);
	EXPECT_EQ(listener.Loads[2].ChangedTypes, listener.Loads[0].ChangedTypes)
		<< "every type of the released module is gone";
}

/**
 * ABI 9's registrar (M6 decision 2, brief S0 items 8 and 9): Load hands the module every member, counts what it registers
 * through the asset members apart from the types, and a refusal there - every one, until C6 and V6 replace the stage-0
 * adapters - never fails the load or touches GetRefusedTypeCount. Core-TestGame registers one importer, two builders
 * (Test.Blob and, from ABI 10, Test.Tally) and one validator in every variant, and from ABI 10 one asset type
 * (TestGame.Tally, which ABI 10's MakeModuleAssetTypeRegistrar accepts: no refusal). The counts of offers hold whatever
 * the owners decide; each owner's own test asserts its refusals are 0.
 */
TEST(GameModule, LoadHandsTheModuleTheV9RegistrarAndARefusedRegistrationNeverFailsTheLoad)
{
	ASSERT_TRUE(IsBuilt(GetModuleFile(GetTestBinariesDir(), ModuleName)));
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	const CCoreModuleReleaseListener core;
	CGameModule module(&pool);
	module.SetQuiet(true);

	ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();
	EXPECT_TRUE(module.GetLoadError().IsEmpty());
	EXPECT_EQ(module.GetRefusedTypeCount(), 0u) << "the asset members' refusals are counted apart";
	const CGameModule::SAssetRegistrations& registrations = module.GetAssetRegistrations();
	EXPECT_EQ(registrations.AssetTypes.Offered, 1u) << "TestGame.Tally";
	EXPECT_EQ(registrations.AssetTypes.Refused, 0u) << "ABI 10 accepts game asset types";
	EXPECT_EQ(registrations.Importers.Offered, 1u);
	EXPECT_EQ(registrations.Builders.Offered, 2u) << "Test.Blob and Test.Tally";
	EXPECT_EQ(registrations.Validators.Offered, 1u);
	EXPECT_LE(registrations.Importers.Refused, registrations.Importers.Offered);
	EXPECT_LE(registrations.Builders.Refused, registrations.Builders.Offered);
	EXPECT_LE(registrations.Validators.Refused, registrations.Validators.Offered);

	// A reload counts afresh: the counts are the last Load's, not a running total.
	ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();
	EXPECT_EQ(module.GetAssetRegistrations().Importers.Offered, 1u);
	EXPECT_EQ(module.GetAssetRegistrations().Builders.Offered, 2u);
	EXPECT_EQ(module.GetAssetRegistrations().AssetTypes.Offered, 1u);
	EXPECT_EQ(module.GetAssetRegistrations().Validators.Offered, 1u);
	module.Unload();
}

/**
 * Test.Named (brief S0 item 9) is registered last in every variant, after TestGame.Weapon (or its variant), its enum, its
 * row type and TestGame.Gadget, so its arrival moved no TypeId of theirs; and FrtTestGame_GetPayloadCounters is the
 * counter its destructor - the module's code - increments: the default instance the type registry made is destroyed by
 * the barrier's ReleaseModule phase, one count, while the image is still mapped.
 */
TEST(GameModule, TestNamedIsRegisteredLastAndItsDestructorCountsIntoThePayloadCounter)
{
	ASSERT_TRUE(IsBuilt(GetModuleFile(GetTestBinariesDir(), ModuleName)));
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	const CCoreModuleReleaseListener core;
	// Constructed after core: in each phase it runs after CCoreModuleReleaseListener, which destroys default instances in
	// ReleaseModule.
	CRecordingListener listener(&pool);
	CGameModule module(&pool);
	module.SetQuiet(true);

	ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();
	reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const reflect::TypeId named = types.Find(NamedTypeName).Type;
	ASSERT_NE(named, reflect::InvalidTypeId);
	for (const FStringLiteral other : { WeaponTypeName, AmmoRowTypeName, GadgetTypeName, DamageTypeName })
	{
		const reflect::TypeId type = types.Find(other).Type;
		ASSERT_NE(type, reflect::InvalidTypeId) << FString(other).CStr();
		EXPECT_LT(type, named) << FString(other).CStr() << " was registered after Test.Named";
	}

	const auto getCounters = FindHook<GetPayloadCountersFunction>(module, GetPayloadCountersName);
	ASSERT_NE(getCounters, nullptr);
	SDestroyCounter* const counter = getCounters();
	ASSERT_NE(counter, nullptr);
	ASSERT_TRUE(module.GetImage().Contains(counter)) << "the counter is the module's";
	ASSERT_NE(types.GetDefaultInstance(named), nullptr);
	const int before = counter->Destroyed.load(std::memory_order_acquire);
	std::optional<int> atReleaseModule;
	listener.OnPhase = [&] (EModuleReleasePhase Phase, const platform::SModuleImage& /*Image*/)
	{
		if (Phase == EModuleReleasePhase::ReleaseModule)
		{
			atReleaseModule = counter->Destroyed.load(std::memory_order_acquire);
		}
	};
	module.Unload();
	ASSERT_TRUE(atReleaseModule.has_value());
	EXPECT_EQ(*atReleaseModule, before + 1)
		<< "the default instance was destroyed with the module's code, before the unload";
}

/**
 * A load that released no module - here the next build after a load that failed, as an editor or a launcher retries -
 * still registers its types behind a barrier (no image, nothing to unload): registering changes the type registry, which
 * pool work reads lock-free between barriers (the asset registry's Analyze jobs and snapshot writes). A pool task reading
 * CTypeRegistry::Find in a loop has stopped by Discard (the drain cancelled it and waited for it), the game's types are
 * registered only after that, and the epoch moved on, so what resolved against the old registry resolves again.
 */
TEST(GameModule, ALoadThatReleasedNoModuleRegistersItsTypesBehindABarrier)
{
	ASSERT_TRUE(IsBuilt(GetModuleFile(GetTestBinariesDir(), ModuleName)));
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	const CCoreModuleReleaseListener core;
	CRecordingListener listener(&pool);
	CGameModule module(&pool);
	module.SetQuiet(true);

	EXPECT_FALSE(module.Load("Core-TestGameThatIsNotBuilt", GetTestBinariesDir()));
	EXPECT_TRUE(listener.Phases.empty()) << "a load that failed registered nothing, so it needed no barrier";

	std::atomic<bool> bReading = false;
	std::atomic<bool> bReaderStopped = false;
	pool.Submit(jobs::EWorkPriority::Normal, jobs::NoCancelGroup, [&bReading, &bReaderStopped]
	{
		bReading.store(true);
		const auto deadline = std::chrono::steady_clock::now() + Watchdog;
		while (!jobs::CWorkerPool::IsCancelled() && std::chrono::steady_clock::now() < deadline)
		{
			(void)reflect::CTypeRegistry::Get().Find("frt.STransform");
		}
		bReaderStopped.store(true);
	});
	ASSERT_TRUE(test::WaitUntil([&] { return bReading.load(); }));
	// Bound types: an earlier test's game types are released-type stubs now, which the load binds again.
	const auto countBound = []
	{
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		uint32 bound = 0u;
		for (uint32 type = 0u; type < types.GetCount(); ++type)
		{
			bound += types.IsBound(static_cast<reflect::TypeId>(type)) ? 1u : 0u;
		}
		return bound;
	};
	const uint32 typesBefore = countBound();
	bool bStoppedAtDiscard = false;
	uint32 typesAtDiscard = 0u;
	listener.OnPhase = [&] (EModuleReleasePhase Phase, const platform::SModuleImage&)
	{
		if (Phase == EModuleReleasePhase::Discard)
		{
			bStoppedAtDiscard = bReaderStopped.load();
			typesAtDiscard = countBound();
		}
	};
	const uint64 epochBefore = pool.GetEpoch();
	ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();

	EXPECT_EQ(listener.Phases, ExpectedPhases()) << "no barrier before the registration";
	for (const platform::SModuleImage& image : listener.Images)
	{
		EXPECT_EQ(image.Begin, nullptr) << "a barrier with nothing to release has no image";
	}
	EXPECT_TRUE(bStoppedAtDiscard) << "the reader still ran when the types were about to be registered";
	EXPECT_EQ(typesAtDiscard, typesBefore) << "types were registered before the drain";
	EXPECT_GT(countBound(), typesBefore) << "Core-TestGame registers types";
	EXPECT_GT(pool.GetEpoch(), epochBefore + 1u) << "the drain's epoch, and one more after the barrier";
	ASSERT_FALSE(listener.Loads.empty());
	EXPECT_EQ(listener.Loads.back().Image.Begin, module.GetImage().Begin);
	module.Unload();
}

// Every phase across the listeners in order, the drain between Gate and Discard (a new epoch), the image mapped until
// Verify and gone at AfterUnload, one more epoch after it; the CPU profiler collects the module's scopes by name before
// the unload, and the scope its unload recorded (a static destructor at DLL_PROCESS_DETACH) without reading the name.
TEST(GameModule, TheBarrierRunsEveryPhaseInOrderAroundTheDrainAndTheUnload)
{
	ASSERT_TRUE(IsBuilt(GetModuleFile(GetTestBinariesDir(), ModuleName)));
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	const CCoreModuleReleaseListener core;
	CRecordingListener first(&pool);
	CRecordingListener second(&pool);
	std::vector<const CRecordingListener*> order;
	first.OnPhase = [&] (EModuleReleasePhase, const platform::SModuleImage&) { order.push_back(&first); };
	second.OnPhase = [&] (EModuleReleasePhase, const platform::SModuleImage&) { order.push_back(&second); };
	CGameModule module(&pool);
	module.SetQuiet(true);
	ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();
	// The load's own barrier (no image, nothing to unload) is another test's.
	first.ForgetPhases();
	second.ForgetPhases();
	order.clear();
	const platform::SModuleImage image = module.GetImage();
	first.WatchedFile = module.GetLoadedPath();
	const auto recordScope = FindHook<RecordScopeFunction>(module, RecordScopeName);
	ASSERT_NE(recordScope, nullptr);

	profiler::CCpuProfiler::BeginFrame();
	recordScope();
	const uint64 epochBefore = pool.GetEpoch();
	module.Unload();
	profiler::CCpuProfiler::BeginFrame();

	const std::vector<EModuleReleasePhase> expected = ExpectedPhases();
	EXPECT_EQ(first.Phases, expected);
	EXPECT_EQ(second.Phases, expected);
	ASSERT_EQ(order.size(), expected.size() * 2u);
	for (size_t i = 0; i < order.size(); i += 2u)
	{
		EXPECT_EQ(order[i], &first) << "registration order within phase " << PhaseName(expected[i / 2u]);
		EXPECT_EQ(order[i + 1u], &second) << "registration order within phase " << PhaseName(expected[i / 2u]);
	}
	for (size_t i = 0; i < first.Phases.size(); ++i)
	{
		EXPECT_EQ(first.Images[i].Begin, image.Begin) << PhaseName(first.Phases[i]);
		EXPECT_EQ(first.Mapped[i], first.Phases[i] != EModuleReleasePhase::AfterUnload) << PhaseName(first.Phases[i]);
	}
	ASSERT_EQ(first.Epochs.size(), expected.size());
	EXPECT_EQ(first.Epochs[0], epochBefore) << "Gate comes before the drain";
	EXPECT_GT(first.Epochs[IndexOf(expected, EModuleReleasePhase::Discard)], epochBefore)
		<< "the drain started an epoch";
	EXPECT_GT(pool.GetEpoch(), first.Epochs.back()) << "and the barrier one more after the unload";
	EXPECT_TRUE(module.GetLoadedPath().empty());
	EXPECT_FALSE(module.IsLoaded());

	const profiler::SCpuFrame& frame = profiler::CCpuProfiler::GetLastFrame();
	const auto named = std::count_if(
		frame.Events.begin(), frame.Events.end(),
		[] (const profiler::SCpuScopeEvent& Event) { return Event.Name == ScopeName; });
	EXPECT_EQ(named, 1) << "collected by name in ReleaseModule, while the module was mapped";
	const auto unloaded = std::count_if(
		frame.Events.begin(), frame.Events.end(), [] (const profiler::SCpuScopeEvent& Event)
	{
		return Event.Name == profiler::CCpuProfiler::UnloadedModuleName && Event.BeginTicks == DetachScopeBeginTicks
			&& Event.EndTicks == DetachScopeEndTicks;
	});
	EXPECT_EQ(unloaded, 1) << "the unload's own scope, collected in AfterUnload without reading its name";
}

/**
 * The module unloads while its code runs and is held everywhere the engine keeps work (design §6.7, §15 I20): a pool job
 * blocked in it, a queued job holding a callable it made, a pending callback (TUniqueFunction) whose invoker it is, a
 * build of its step (CBuildScheduler) and a decode in it (the shape of the renderer's texture streaming: a job with no
 * completion writing a slot). A second thread releases the blocked code once Gate is observed; a 10 s watchdog
 * releases it too and fails the test instead of hanging it. Before the image goes: every job ran to its end or was
 * dropped, every callable of the module was destroyed (their destructors are its code), no completion ran; after it:
 * the image is unmapped, the build is committed Cancelled, a completion submitted during the release (the old epoch)
 * is discarded.
 */
TEST(GameModule, UnloadingWithWorkInFlightLeavesNothingOfTheModuleToRun)
{
	ASSERT_TRUE(IsBuilt(GetModuleFile(GetTestBinariesDir(), ModuleName)));
	// What the workers and the pool's completions use, declared before the pool and the module so that it outlives their
	// drain however the test ends: the gates the module's code blocks on, the counters, the decode's slot.
	SModuleGate jobGate;
	SModuleGate stepGate;
	SModuleGate decodeGate;
	SDestroyCounter queuedCounter;
	SDestroyCounter pendingCounter;
	std::atomic<int> completionsRun = 0;
	std::atomic<bool> bQueuedRan = false;
	std::atomic<int> lateCompletionsRun = 0;
	std::optional<assets::EBuildOutcome> outcome;
	const auto slot = std::make_shared<SDecodeSlot>();

	// Three blocked workers; a fourth job stays queued.
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 3u });
	const CCoreModuleReleaseListener core;
	CGameModule module(&pool);
	module.SetQuiet(true);
	ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();
	const std::filesystem::path loaded = module.GetLoadedPath();
	const auto blockInModule = FindHook<BlockInModuleFunction>(module, BlockInModuleName);
	const auto makeCallback = FindHook<MakeCallbackFunction>(module, MakeCallbackName);
	const auto makeBuildStep = FindHook<MakeBuildStepFunction>(module, MakeBuildStepName);
	const auto decode = FindHook<DecodeFunction>(module, DecodeName);
	ASSERT_TRUE(blockInModule && makeCallback && makeBuildStep && decode);
	assets::CBuildScheduler scheduler(pool);

	// An ASSERT below returns with the module's code still blocked on the workers, before the releaser thread exists:
	// this lets it go first (destroyed before the scheduler, the module and the pool), so the module's destructor drains
	// the pool and the test fails instead of hanging.
	struct SReleaseGatesOnExit
	{
		SModuleGate* Gates[3];
		~SReleaseGatesOnExit ()
		{
			for (SModuleGate* gate : Gates)
			{
				gate->Release = true;
			}
		}
	} const releaseOnExit { { &jobGate, &stepGate, &decodeGate } };

	// 1. A job running the module's code, with a completion that must never run.
	pool.Submit(
		jobs::EWorkPriority::Normal, jobs::NoCancelGroup, [&jobGate, blockInModule] { blockInModule(&jobGate); },
		[&completionsRun] { ++completionsRun; });
	// 2. A build whose step is the module's callable.
	assets::FBuildStepFunction step;
	makeBuildStep(&step, &stepGate);
	scheduler.Request(
		assets::SBuildStep { "TestGame.Step", std::move(step) }, assets::EBuildPriority::Visible,
		[&outcome] (const assets::SBuildOutcome& Outcome) { outcome = Outcome.Outcome; });
	scheduler.Tick();
	// 3. A decode in the module's code, its slot the hand-over.
	pool.Submit(
		jobs::EWorkPriority::Normal, jobs::NoCancelGroup,
		[&decodeGate, decode, slot] { decode(&decodeGate, slot.get()); });
	ASSERT_TRUE(test::WaitUntil([&] { return jobGate.Entered && stepGate.Entered && decodeGate.Entered; }))
		<< "the module's code never started on the workers";
	// 4. A job queued behind them, holding a callable the module made: dropped unrun.
	test_game::TestCallback queued;
	makeCallback(&queued, &queuedCounter);
	pool.Submit(jobs::EWorkPriority::Low, jobs::NoCancelGroup, [callback = std::move(queued), &bQueuedRan] () mutable
	{
		int total = 0;
		callback(total);
		bQueuedRan = true;
	}, [&completionsRun] { ++completionsRun; });
	// 5. A pending callback of the module's, as a streamable request's OnComplete would be.
	std::vector<test_game::TestCallback> pending(1u);
	makeCallback(&pending[0], &pendingCounter);
	ASSERT_TRUE(pending[0].RefersToImage(module.GetImage()));

	// What the owners of the work do in the barrier (they are listeners): the scheduler is one itself (it cancels its
	// requests at Gate, registered before this listener, so its Gate has run when this one's runs) and the pending
	// callbacks of the image go in Callbacks; a completion submitted during the release is of the old types.
	std::atomic<bool> bGateObserved = false;
	struct SBeforeUnload
	{
		bool bSnapshot = false;
		int QueuedDestroyed = -1;
		int PendingDestroyed = -1;
		int Returned = -1;
		bool bDecodeFinished = false;
		bool bMapped = false;
	} beforeUnload;
	CRecordingListener owners(&pool);
	owners.WatchedFile = loaded;
	owners.OnPhase = [&] (EModuleReleasePhase Phase, const platform::SModuleImage& Image)
	{
		switch (Phase)
		{
			case EModuleReleasePhase::Gate: bGateObserved = true; break;
			case EModuleReleasePhase::Callbacks:
				std::erase_if(
					pending,
					[&Image] (const test_game::TestCallback& Callback) { return Callback.RefersToImage(Image); });
				pool.Submit(
					jobs::EWorkPriority::High, jobs::NoCancelGroup, [] {},
					[&lateCompletionsRun] { ++lateCompletionsRun; });
				break;
			case EModuleReleasePhase::ReleaseModule:
				beforeUnload.bSnapshot = true;
				beforeUnload.QueuedDestroyed = queuedCounter.Destroyed;
				beforeUnload.PendingDestroyed = pendingCounter.Destroyed;
				beforeUnload.Returned = jobGate.Returned + stepGate.Returned + decodeGate.Returned;
				beforeUnload.bDecodeFinished = slot->bFinished;
				beforeUnload.bMapped = platform::IsModuleLoaded(loaded);
				break;
			default: break;
		}
	};

	std::atomic<bool> bUnloaded = false;
	std::atomic<bool> bWatchdogFired = false;
	const auto releaseAll = [&]
	{
		jobGate.Release = true;
		stepGate.Release = true;
		decodeGate.Release = true;
	};
	std::thread releaser([&]
	{
		const auto deadline = std::chrono::steady_clock::now() + Watchdog;
		while (!bGateObserved && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		releaseAll();
		while (!bUnloaded && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (!bUnloaded)
		{
			bWatchdogFired = true;
		}
	});
	const uint64 epochBefore = pool.GetEpoch();
	module.Unload();
	bUnloaded = true;
	releaser.join();

	EXPECT_FALSE(bWatchdogFired) << "the unload took longer than " << Watchdog.count() << " s";
	EXPECT_TRUE(bGateObserved);
	EXPECT_FALSE(platform::IsModuleLoaded(loaded)) << "the image is still mapped";
	ASSERT_TRUE(beforeUnload.bSnapshot);
	EXPECT_TRUE(beforeUnload.bMapped);
	EXPECT_EQ(beforeUnload.Returned, 3) << "every blocked call into the module returned before it was released";
	EXPECT_TRUE(beforeUnload.bDecodeFinished);
	EXPECT_EQ(beforeUnload.QueuedDestroyed, 1) << "the dropped job's callable was destroyed with the module's code";
	EXPECT_EQ(beforeUnload.PendingDestroyed, 1) << "the pending callback was destroyed with the module's code";
	EXPECT_TRUE(pending.empty());
	EXPECT_FALSE(bQueuedRan) << "a queued job of the module ran during its release";

	// After the unload: nothing of the old epoch completes, the build reports Cancelled, and the pool is empty.
	EXPECT_GT(pool.GetEpoch(), epochBefore + 1u) << "the drain's epoch, and one more after the unload";
	EXPECT_TRUE(pool.PumpUntil([&] { return pool.IsIdle(); }, 10.0));
	scheduler.Tick();
	EXPECT_EQ(completionsRun, 0) << "a completion of work in the module's code ran";
	EXPECT_EQ(lateCompletionsRun, 0) << "a completion submitted during the release ran under the new epoch";
	ASSERT_TRUE(outcome.has_value());
	EXPECT_EQ(*outcome, assets::EBuildOutcome::Cancelled);
	EXPECT_TRUE(scheduler.IsIdle());
	EXPECT_EQ(stepGate.Returned, 1) << "the step ran once and was not queued again into freed code";
	EXPECT_EQ(queuedCounter.Destroyed, 1);
	EXPECT_EQ(pendingCounter.Destroyed, 1);
}

// ---- An engine's shutdown (child process: a CEngine owns process-wide state) ----


namespace
{
// A tool-host engine whose game module is Core-TestGame: it prints "loaded", each release phase (with the worker pool
// still there at Gate) and, after ShutDown, whether the module's file is still mapped.
int RunEngineShutdownChild (std::span<const FString> /*Arguments*/)
{
	SEngineDesc desc;
	desc.bToolHost = true;
	desc.GameModule = FString(ModuleName);
	CEngine engine;
	if (!engine.StartUp(desc))
	{
		std::printf("no start\n");
		return 3;
	}
	if (!engine.GetGameModule().IsLoaded())
	{
		std::printf("not loaded: %s\n", engine.GetGameModuleError().CStr());
		return 4;
	}
	std::printf("loaded\n");
	const std::filesystem::path loaded = engine.GetGameModule().GetLoadedPath();
	{
		CRecordingListener listener(&engine.GetWorkerPool());
		listener.OnPhase = [&] (EModuleReleasePhase Phase, const platform::SModuleImage&)
		{
			std::printf(
				"phase %s%s\n", PhaseName(Phase),
				Phase == EModuleReleasePhase::Gate && engine.GetWorkerPool().GetThreadCount() > 0u ? " pool" : "");
		};
		engine.ShutDown();
	}
	std::printf("mapped %d\n", platform::IsModuleLoaded(loaded) ? 1 : 0);
	std::fflush(stdout);
	return 0;
}

const bool bEngineShutdownChildRegistered = test::RegisterChildMode("engine-game-shutdown", &RunEngineShutdownChild);
}


// Exit is a module unload too (design §6.7): CEngine::ShutDown unloads its game module first, through the barrier, while
// the worker pool it drains still stands, and the image is gone afterwards.
TEST(GameModule, TheEnginesShutDownUnloadsItsModuleThroughTheBarrier)
{
	ASSERT_TRUE(IsBuilt(GetModuleFile(GetTestBinariesDir(), ModuleName)));
	const std::vector<FString> arguments { FString(test::ChildModeSwitch) + "engine-game-shutdown" };
	const test::SProcessResult result = test::RunProcess(platform::GetExecutablePath(), arguments);
	ASSERT_EQ(result.ExitCode, 0) << result.Output.CStr() << result.Errors.CStr();
	FString expected = "loaded\n";
	for (const EModuleReleasePhase phase : ExpectedPhases())
	{
		expected.Append(
			FString::Format("phase {}{}\n", PhaseName(phase), phase == EModuleReleasePhase::Gate ? " pool" : ""));
	}
	expected.Append("mapped 0\n");
	EXPECT_EQ(result.Output.Replace("\r\n", "\n"), expected) << result.Errors.CStr();
}

#if FRT_WITH_GAME_HOT_RELOAD
/**
 * A host that polls each few frames never waits for the drive: the pool's only worker is held, as by a volume that does not
 * answer, and the look still returns, without an answer. Seen failing with a look on the calling thread, which is what the
 * editor did before. What becomes of a look: dropped by a drain, it is asked for again; one that ends after the module is
 * released, or after the module object itself is gone, tells nobody.
 */
TEST(GameModule, ALookForANewerBuildWaitsForNoDriveAndEndsWithItsModule)
{
	const std::filesystem::path directory = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Збірка {}", platform::GetCurrentProcessId()).ToPath();
	std::filesystem::create_directories(directory);
	constexpr FStringLiteral kNotBuilt = "Core-TestGameThatIsNotBuilt";
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	std::atomic<bool> bHeld = false;
	std::atomic<bool> bFree = false;
	const auto hold = [&]
	{
		bHeld = false;
		bFree = false;
		pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [&]
		{
			bHeld = true;
			const auto deadline = std::chrono::steady_clock::now() + Watchdog;
			while (!bFree && !jobs::CWorkerPool::IsCancelled() && std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});
		return test::WaitUntil([&] { return bHeld.load(); });
	};
	const auto isIdle = [&] { return pool.IsIdle(); };

	std::optional<CGameModule> module(std::in_place, &pool);
	module->SetQuiet(true);
	module->LookForNewerBuild();
	module->LookForNewerBuild(true);
	EXPECT_FALSE(module->TakeNewerBuild());
	EXPECT_EQ(pool.GetStats().Submitted, 0u) << "a host without a game asks nothing";

	EXPECT_FALSE(module->Load(kNotBuilt, directory));
	const std::filesystem::path build = module->GetBuildPath();
	module->LookForNewerBuild();
	ASSERT_TRUE(test::WaitUntil(isIdle));
	EXPECT_FALSE(module->TakeNewerBuild()) << "there is no file";

	ASSERT_TRUE(platform::WriteFileText(build, "a build"));
	ASSERT_TRUE(hold());
	module->LookForNewerBuild();
	EXPECT_FALSE(module->TakeNewerBuild()) << "nobody has looked yet";
	const uint64 submitted = pool.GetStats().Submitted;
	module->LookForNewerBuild();
	EXPECT_EQ(pool.GetStats().Submitted, submitted) << "one look at a time";
	bFree = true;
	EXPECT_TRUE(test::WaitUntil([&] { return module->TakeNewerBuild(); }));
	EXPECT_FALSE(module->TakeNewerBuild()) << "told once";

	// Asked for at once, whatever the workers do: here, and what was on its way is forgotten.
	ASSERT_TRUE(test::WaitUntil(isIdle));
	ASSERT_TRUE(hold());
	module->LookForNewerBuild();
	module->LookForNewerBuild(true);
	EXPECT_TRUE(module->TakeNewerBuild());
	bFree = true;
	ASSERT_TRUE(test::WaitUntil(isIdle));
	EXPECT_FALSE(module->TakeNewerBuild());

	// A module barrier drops what no worker has begun.
	ASSERT_TRUE(hold());
	module->LookForNewerBuild();
	pool.CancelAllAndDrain();
	EXPECT_FALSE(module->TakeNewerBuild());
	module->LookForNewerBuild();
	EXPECT_TRUE(test::WaitUntil([&] { return module->TakeNewerBuild(); })) << "it was asked for again";

	// What was found of a build that is released is no news of the next one.
	module->LookForNewerBuild();
	ASSERT_TRUE(test::WaitUntil(isIdle));
	module->Unload();
	EXPECT_FALSE(module->TakeNewerBuild());

	EXPECT_FALSE(module->Load("Core-TestGameThatIsNotBuiltEither", directory));
	// Nor does a look that no worker has begun open the files of a build that is released: the next Load copies them.
	std::atomic<uint32> looks = 0u;
	module->SetBeforeBuildLookForTest([&looks] { ++looks; });
	ASSERT_TRUE(hold());
	module->LookForNewerBuild();
	module->Unload();
	bFree = true;
	ASSERT_TRUE(test::WaitUntil(isIdle));
	EXPECT_EQ(looks, 0u);
	EXPECT_FALSE(module->Load("Core-TestGameThatIsNotBuiltEither", directory));
	module->LookForNewerBuild();
	ASSERT_TRUE(test::WaitUntil(isIdle));
	EXPECT_EQ(looks, 1u);
	EXPECT_FALSE(module->TakeNewerBuild());

	ASSERT_TRUE(hold());
	module->LookForNewerBuild();
	module.reset();
	bFree = true;
	EXPECT_TRUE(test::WaitUntil(isIdle)) << "the task needs nothing of the module";
	std::error_code ec;
	std::filesystem::remove_all(directory, ec);
}
#endif

// AssetTool loads the project's game module, as every host does (design §6.1): a module that loads is silent, a build
// that is there but does not load (built for another engine) is one warning on stderr, and the run goes on. Two runs of
// newguid, which needs no project, over scratch projects whose Binaries hold a copy of each test game.
TEST(GameModule, AssetToolLoadsTheProjectsModuleAndSaysOnceWhenABuiltOneDoesNotLoad)
{
	const std::filesystem::path assetTool =
		GetTestBinariesDir() / FString::Format("AssetTool-{}.exe", FRT_CONFIG_NAME).ToPath();
	ASSERT_TRUE(IsBuilt(assetTool));
	ASSERT_TRUE(IsBuilt(GetModuleFile(GetTestBinariesDir(), ModuleName)));
	ASSERT_TRUE(IsBuilt(GetModuleFile(GetTestBinariesDir(), StaleModuleName)));
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Модуль гри 游戏 {}", platform::GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	const std::filesystem::path userData = platform::GetEnvironmentPath("FRT_USER_DATA_DIR");
	ASSERT_TRUE(platform::SetEnvironmentPath("FRT_USER_DATA_DIR", dir / "UserData"));

	// A project's module name has letters, digits and underscores only: each copy takes the project's.
	const auto runWith = [&] (FStringView Built, FStringView Module)
	{
		const std::filesystem::path project = dir / FString(Module).ToPath();
		const std::filesystem::path binaries = project / "Binaries" / GetTestBinariesDir().filename();
		std::filesystem::create_directories(binaries, ec);
		EXPECT_TRUE(platform::WriteFileText(
			project / "Game.frtproject",
			FString::Format(
				"[Project]\nName=Game\nModule={}\nEngine={}\n", Module, FString::FromPath(paths::GetEngineDir()))));
		test::meta::WriteCurrentMigrations(project);
		std::filesystem::copy_file(
			GetModuleFile(GetTestBinariesDir(), Built), GetModuleFile(binaries, Module),
			std::filesystem::copy_options::overwrite_existing, ec);
		EXPECT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
		const std::vector<FString> arguments {
			"newguid", "1", "-Project=" + FString::FromPath(project / "Game.frtproject")
		};
		return test::RunProcess(assetTool, arguments, dir);
	};
	const auto countLines = [] (const FString& Text)
	{
		return std::count(Text.GetData(), Text.GetData() + Text.Len(), '\n');
	};

	const test::SProcessResult good = runWith(ModuleName, "TestGame");
	EXPECT_EQ(good.ExitCode, 0) << good.Errors.CStr();
	EXPECT_EQ(good.Errors, "") << "a module that loads says nothing";
	EXPECT_EQ(countLines(good.Output), 1) << good.Output.CStr();

	const test::SProcessResult stale = runWith(StaleModuleName, "StaleGame");
	EXPECT_EQ(stale.ExitCode, 0) << stale.Errors.CStr();
	EXPECT_TRUE(stale.Errors.StartsWith("warning: the game module did not load (")) << stale.Errors.CStr();
	EXPECT_TRUE(stale.Errors.Contains("rebuild it")) << stale.Errors.CStr();
	EXPECT_EQ(countLines(stale.Errors), 1) << "one line: " << stale.Errors.CStr();
	EXPECT_EQ(countLines(stale.Output), 1) << "and the verb ran: " << stale.Output.CStr();

	// Neither run left its hot-reload copy in the project's binaries: the loaded one goes at the unload, the refused one at
	// once (each run's copies live in Binaries/<platform>/HotReload/<pid>-<n>).
	for (const FStringView project : { FStringView("TestGame"), FStringView("StaleGame") })
	{
		const std::filesystem::path hotReload =
			dir / project.ToPath() / "Binaries" / GetTestBinariesDir().filename() / "HotReload";
		const bool bEmpty = !std::filesystem::exists(hotReload, ec) || std::filesystem::is_empty(hotReload, ec);
		EXPECT_TRUE(bEmpty) << FString(project).CStr() << ": a copy stays in " << FString::FromPath(hotReload).CStr();
	}

	platform::SetEnvironmentPath("FRT_USER_DATA_DIR", userData);
	std::filesystem::remove_all(dir, ec);
}

#endif


// ---------------- Version 10's game code plays today's world (M9a decision 1; M10 decision 41) ----------------
//
// FrozenTemplate-Demo is the Demo's game code as it was at module ABI 10 (Core-Test/FrozenTemplates/v10/Demo) with the v11
// note's edits (its `// MIGRATION v11:` lines: the input map's load, its evaluator, the fly camera's reading, the call that
// takes its models and materials), rebuilt against today's headers. Built over the Demo template in place - a dev stage, read-only, CPU-only (no GPU pool installed),
// a DDC of its own - and played as the Launcher builds and plays a world (a new world and its load set, BuildWorld and
// BeginPlay each inside a loading phase, then a Tick a frame), it gives what the live Demo (Templates/Demo) gives:
// - every entity in the same place, bit for bit, with the same model id - the glTF's record, Ready, or the transient id the
//   same generator call derives - and the same material ids in order; Skull, Duck and Sponza each a Ready model in both
//   worlds (a null model on both sides would compare equal);
// - the same camera after each of 60 frames of one script of device events, bit for bit; and the camera obeys the script:
//   it stands still until the right mouse button is held, moves with W, then with A and Space too, and stands still in a
//   frame without a device and after the button goes up;
// - with no synchronous load and no MIG002 or LOAD00x line.
// Development only: the live Demo module is built there (and Debug's Translate of Sponza is slow). Its DDC goes on every
// exit, a failed assertion's included.
#if FRT_BUILD_DEVELOPMENT && !defined(FRT_HEADLESS)
namespace
{
// Each byte of Value in hex: equal texts are equal bits.
template <typename T>
void AppendBits (FString& Out, const T& Value)
{
	for (const std::byte part : std::as_bytes(std::span<const T, 1u>(&Value, 1u)))
	{
		Out.AppendFormat("{:02x}", static_cast<uint32>(part));
	}
	Out += " ";
}


// One entity of a built world: its name, where it stands (the bits of its transform and of what else BuildWorld sets), its
// model's id (0: none) and whether it is Ready, and its model's materials' ids in order.
struct SEntityAssets
{
	FString Name;
	FString Place;
	uint64 Model = 0u;
	bool bReady = false;
	std::vector<uint64> Materials;

	[[nodiscard]] FString Describe () const
	{
		FString text =
			FString::Format("{}: at {}model {:016x}{}, materials", Name, Place, Model, bReady ? "" : " (not Ready)");
		for (const uint64 material : Materials)
		{
			text.AppendFormat(" {:016x}", material);
		}
		return text;
	}
};


SEntityAssets AssetsOf (FStringView Name, const assets::TAssetPtr<graphics::SRenderModel>& Model)
{
	SEntityAssets out;
	out.Name = FString(Name);
	const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
	if (!Model.IsValid() || table == nullptr)
	{
		return out;
	}
	out.Model = table->GetId64(Model.GetSlot()).Value;
	out.bReady = Model.IsReady();
	if (out.bReady)
	{
		for (const assets::TAssetHandle<graphics::SMaterial>& material : Model->Materials)
		{
			out.Materials.push_back(material.Handle.IsValid() ? table->GetId64(material.Handle).Value : 0u);
		}
	}
	return out;
}


// The Demo template as this process's project while it lives (paths::SetProject, as a host sets it before StartUp), the
// project before it put back after.
class CScopedDemoProject
{
public:
	CScopedDemoProject ()
		: Previous(paths::GetProject())
		, bHadProject(paths::HasProject())
	{
		project::SProjectDescriptor demo;
		bSet = project::SProjectDescriptor::Load(
			paths::GetEngineDir() / "Templates" / "Demo" / "Demo.frtproject", demo, &Error)
			&& paths::SetProject(demo);
	}

	~CScopedDemoProject () { (void)paths::SetProject(bHadProject ? Previous : project::SProjectDescriptor {}); }

	CScopedDemoProject (const CScopedDemoProject&) = delete;
	CScopedDemoProject& operator= (const CScopedDemoProject&) = delete;

	project::SProjectDescriptor Previous;
	bool bHadProject = false;
	bool bSet = false;
	FString Error;
};


constexpr uint32 PlayedFrames = 60u;
constexpr input::WindowId PlayWindow = 42u;
// The script's frames: what changes before the frame's update.
constexpr uint32 LookFrame = 4u;        // the right mouse button goes down: the mouse turns the camera
constexpr uint32 ForwardFrame = 10u;    // W too
constexpr uint32 LeftUpFrame = 20u;     // A and Space too
constexpr uint32 NoDeviceFrame = 30u;   // this frame reaches the game without a device, every key still held
constexpr uint32 ReleaseFrame = 45u;    // the right mouse button goes up, the keys still held

void SendKey (input::KeyCode Key, bool bDown)
{
	input::SKeyboardEventData data;
	data.Header.Window = PlayWindow;
	data.Key = Key;
	data.Action = bDown ? input::EInputAction::Pressed : input::EInputAction::Released;
	input::CPlatformInputQueue::Enqueue(data);
}

void SendRightMouseButton (bool bDown)
{
	input::SMouseButtonEventData data;
	data.Header.Window = PlayWindow;
	data.Button = input::EMouseButton::Right;
	data.Action = bDown ? input::EInputAction::Pressed : input::EInputAction::Released;
	input::CPlatformInputQueue::Enqueue(data);
}

void SendScript (uint32 Frame)
{
	switch (Frame)
	{
		case LookFrame: SendRightMouseButton(true); break;
		case ForwardFrame: SendKey(input::KeyCode::W, true); break;
		case LeftUpFrame:
			SendKey(input::KeyCode::A, true);
			SendKey(input::KeyCode::Space, true);
			break;
		case ReleaseFrame: SendRightMouseButton(false); break;
		default: break;
	}
}


// What a module's game made of the template: the entities BuildWorld placed, and the camera before the first Tick (entry 0)
// and after each.
struct SPlayedWorld
{
	std::vector<SEntityAssets> Entities;
	std::vector<FString> Looks;    // the camera's rotation, in bits
	std::vector<FString> Places;   // its translation and speed, in bits
};


/**
 * Module GameModuleName (from Directory) loaded beside Stage, its world built and played as the Launcher does it: the
 * entities (the CEntity list in spawn order, then the named ECS entities with a model) after BuildWorld, and the camera
 * through PlayedFrames of SendScript's input; the module unloaded again. Error says why when it did not load or build.
 */
SPlayedWorld PlayModuleWorld (
	test::material_stage::CMaterialStage& Stage,
	FStringView GameModuleName,
	const std::filesystem::path& Directory,
	FString& Error)
{
	SPlayedWorld out;
	CGameModule module(&Stage.Pool);
	module.SetQuiet(true);
	if (!module.Load(GameModuleName, Directory))
	{
		Error = FString::Format("{} did not load: {}", GameModuleName, module.GetLoadError());
		return out;
	}
	Stage.Stage->OnModuleLoaded(module);
	{
		assets::CLoadSet worldAssets("World");
		CWorldScene world;
		std::unique_ptr<GameInstance> game = world.Initialize() ? module.CreateGame() : nullptr;
		if (game == nullptr)
		{
			Error = FString::Format("{} made no world or no game", GameModuleName);
		}
		else
		{
			const SGameContext context {
				world, Stage.Assets(), worldAssets, Stage.Stage->GetModuleAssets(), Stage.Config
			};
			const auto inPhase = [&] (FStringView Phase, const auto& Call)
			{
				assets::SLoadingPhaseScope phase = Stage.Manager().BeginLoadingPhase(Phase);
				Call();
				if (!phase.End(600.0))
				{
					Error = FString::Format("{}'s {} phase did not end within 600 s", GameModuleName, Phase);
				}
			};
			inPhase("BuildWorld", [&] { game->BuildWorld(context); });
			for (const memory::TRefShared<CEntity>& entity : world.GetEntities())
			{
				SEntityAssets& placed = out.Entities.emplace_back(
					entity->RenderModel
						? AssetsOf(entity->Name, entity->RenderModel->Model)
						: AssetsOf(entity->Name, {}));
				AppendBits(placed.Place, entity->Transform.GetTranslation());
				AppendBits(placed.Place, entity->Transform.GetRotation());
				AppendBits(placed.Place, entity->Transform.GetScale());
				AppendBits(placed.Place, entity->RotationSpeed);
				AppendBits(placed.Place, entity->bRayTraced);
				if (entity->Portal)
				{
					AppendBits(placed.Place, entity->Portal->Normal);
					AppendBits(placed.Place, entity->Portal->Edge1);
					AppendBits(placed.Place, entity->Portal->Edge2);
				}
			}
			for (auto [id, name, model, transform] :
				world.GetEcsWorld()
					.View<const Comp_Name, const graphics::Comp_RenderModel, const Comp_LocalTransform>())
			{
				SEntityAssets& placed = out.Entities.emplace_back(AssetsOf(FStringView(name.Get()), model.Model));
				AppendBits(placed.Place, transform.GetTranslation());
				AppendBits(placed.Place, transform.GetRotation());
				AppendBits(placed.Place, transform.GetScale());
			}

			const auto noteCamera = [&]
			{
				AppendBits(out.Looks.emplace_back(), world.Camera.Transform.GetRotation());
				FString& place = out.Places.emplace_back();
				AppendBits(place, world.Camera.Transform.GetTranslation());
				AppendBits(place, world.Camera.MovementSpeed);
			};
			inPhase("BeginPlay", [&] { game->BeginPlay(context); });
			noteCamera();
			input::CInputSystem device;
			device.Clear();   // what another test queued
			device.SetDefaultWindow(PlayWindow);
			for (uint32 frame = 0u; frame < PlayedFrames; ++frame)
			{
				SendScript(frame);
				device.Update(1.0f / 60.0f);
				SGameFrame gameFrame;
				gameFrame.RealDeltaSeconds = 1.0f / 60.0f;
				gameFrame.GameDeltaSeconds = 1.0f / 60.0f;
				gameFrame.Input.Device = frame == NoDeviceFrame ? nullptr : &device;
				gameFrame.Input.LookDelta = Vector2f(1.5f + 0.25f * static_cast<float>(frame), -0.75f);
				gameFrame.Input.ViewAspect = 16.0f / 9.0f;
				game->Tick(context, gameFrame);
				noteCamera();
			}
			device.Clear();
			game->EndPlay(context);
			game.reset();
		}
	}
	module.Unload();
	return out;
}
}


TEST(GameModule, FrozenV10DemoPlaysTheSameWorld)
{
	FRT_TEST_MEMORY_POOL();
	const auto start = std::chrono::steady_clock::now();
	const std::filesystem::path frozen = GetTestBinariesDir().parent_path().parent_path() / "Intermediate"
		/ "FrozenTemplates" / "Demo" / "Binaries" / GetTestBinariesDir().filename();
	const std::filesystem::path live =
		paths::GetEngineDir() / "Templates" / "Demo" / "Binaries" / GetTestBinariesDir().filename();
	ASSERT_TRUE(IsBuilt(GetModuleFile(frozen, "FrozenTemplate-Demo"))) << "FrozenTemplate-Demo is not built";
	ASSERT_TRUE(IsBuilt(GetModuleFile(live, "Demo")))
		<< "the Demo template's module is not built: FRT.bat build -Project=Templates/Demo";

	std::error_code ec;
	const std::filesystem::path ddc = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Frozen Demo DDC {}", platform::GetCurrentProcessId()).ToPath();
	std::filesystem::remove_all(ddc, ec);
	std::filesystem::create_directories(ddc, ec);
	// Removed on every exit (an ASSERT returns early), after the stage below has stopped and closed it.
	const std::unique_ptr<const std::filesystem::path, void (*)(const std::filesystem::path*)> removeDdc(
		&ddc, [] (const std::filesystem::path* Dir)
	{
		std::error_code ignored;
		std::filesystem::remove_all(*Dir, ignored);
	});
	const CScopedDemoProject project;
	ASSERT_TRUE(project.bSet) << "the Demo's project descriptor did not load: " << project.Error.CStr();
	SPlayedWorld v10;
	SPlayedWorld today;
	uint64 syncLoads = 0u;
	uint32 problems = 0u;
	FString problemLines;
	{
		test::material_stage::CMaterialStage stage(
			paths::GetEngineDir() / "Templates" / "Demo", test::material_goldens::ResolveTemplateMounts("Demo"), ddc);
		test::material_stage::CMaterialStage::SOptions options;
		options.bWriter = false;
		ASSERT_TRUE(stage.Start(options).IsEmpty());
		ASSERT_EQ(assets::GetInstalledGeometryPool(), nullptr) << "CPU-only: no geometry pool";
		const uint64 syncBefore = stage.Manager().GetStats().SyncLoadsInGameplay;
		FString error;
		{
			test::CLogCapture capture;
			v10 = PlayModuleWorld(stage, "FrozenTemplate-Demo", frozen, error);
			for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
			{
				if (entry.Line.Contains("MIG002") || entry.Line.Contains("LOAD00"))
				{
					++problems;
					problemLines += entry.Line;
				}
			}
		}
		ASSERT_TRUE(error.IsEmpty()) << error.CStr();
		syncLoads = stage.Manager().GetStats().SyncLoadsInGameplay - syncBefore;
		today = PlayModuleWorld(stage, "Demo", live, error);
		ASSERT_TRUE(error.IsEmpty()) << error.CStr();
		stage.Stop();
	}

	EXPECT_EQ(syncLoads, 0u) << "what version 10's code asks for loads with its phases: no synchronous load";
	EXPECT_EQ(problems, 0u) << problemLines.CStr();
	ASSERT_FALSE(today.Entities.empty());
	ASSERT_EQ(v10.Entities.size(), today.Entities.size()) << "the same entities";
	uint32 glTFs = 0u;
	for (size_t i = 0u; i < today.Entities.size(); ++i)
	{
		const SEntityAssets& entity = today.Entities[i];
		EXPECT_EQ(v10.Entities[i].Describe(), entity.Describe()) << "version 10's entity differs from today's";
		// A portal's entity holds no model until a host's BuildPortalMeshes builds the quad at BuildWorld (M9b decision 23);
		// this test builds the world through the module alone (M9a decision 45).
		EXPECT_TRUE(entity.bReady || entity.Model == 0u) << entity.Describe().CStr();
		if (entity.Name == "Skull" || entity.Name == "Duck" || entity.Name == "Sponza")
		{
			// Equal descriptions would also hold for a null model on both sides: each glTF is a Ready model in both worlds.
			EXPECT_TRUE(entity.Model != 0u && entity.bReady) << "today's " << entity.Describe().CStr();
			EXPECT_TRUE(v10.Entities[i].Model != 0u && v10.Entities[i].bReady)
				<< "version 10's " << v10.Entities[i].Describe().CStr();
			++glTFs;
		}
	}

	// The cameras: entry i + 1 is the one after frame i.
	ASSERT_EQ(today.Places.size(), PlayedFrames + 1u);
	EXPECT_EQ(v10.Looks, today.Looks) << "version 10's camera turned otherwise";
	EXPECT_EQ(v10.Places, today.Places) << "version 10's camera moved otherwise";
	std::vector<uint32> heldFrames;     // the right mouse button down, a device there
	std::vector<uint32> movingFrames;   // of those, the ones with W down
	for (uint32 frame = LookFrame; frame < ReleaseFrame; ++frame)
	{
		if (frame != NoDeviceFrame)
		{
			heldFrames.push_back(frame);
			if (frame >= ForwardFrame)
			{
				movingFrames.push_back(frame);
			}
		}
	}
	const auto framesOfChange = [] (const std::vector<FString>& Camera)
	{
		std::vector<uint32> frames;
		for (uint32 frame = 0u; frame + 1u < Camera.size(); ++frame)
		{
			if (Camera[frame + 1u] != Camera[frame])
			{
				frames.push_back(frame);
			}
		}
		return frames;
	};
	EXPECT_EQ(framesOfChange(today.Looks), heldFrames) << "today's camera turns while the right mouse button is held";
	EXPECT_EQ(framesOfChange(today.Places), movingFrames) << "today's camera moves with W, A and Space";
	EXPECT_EQ(framesOfChange(v10.Looks), heldFrames)
		<< "version 10's camera turns while the right mouse button is held";
	EXPECT_EQ(framesOfChange(v10.Places), movingFrames) << "version 10's camera moves with W, A and Space";
	EXPECT_EQ(glTFs, 3u) << "the three glTF models are among them";
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	std::printf(
		"[ frozen   ] version 10's Demo world: %u entities with today's places and assets, the camera of %u frames the same; %.2f s\n",
		static_cast<uint32>(today.Entities.size()), PlayedFrames, seconds);
}
#endif
