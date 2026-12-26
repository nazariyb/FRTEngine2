// The external tools of a process (Assets/Tools/ExternalTools.h; M9c decisions 14, 15 and 38), with the code list's real
// Blender (BlenderTool.h) located in the locator's seam and, where a process runs, the out-of-process fake Blender
// (FakeBlenderChild.h). Invariants:
// - locating is lazy: nothing locates before a tool's first status, a status of a name no tool has locates nothing, and a
//   Configure locates nothing either;
// - Configure, then Reconfigure, change availability and the generation: an explicit [Tools] BlenderExe that names no
//   file is unavailable with decision 15's reason and no fallback, one that names a file is available, the same answer
//   again bumps nothing;
// - Shutdown ends every process of the tool and the bridge's directories;
// - a bridge's destructor without Shutdown returns at once, without joining or waiting: its process is left to its job
//   (still running when it ignores EOF), and an error is logged; it returns at once with a request in flight too, its
//   worker parked inside the wait for the reply (a busy process's pipe is never closed there);
// - with no DdcRoot a Run fails with "no scratch directory", starting nothing;
// - [Tools] ToolIdleExitSec and ToolTimeoutSec of 0, or past what 32-bit milliseconds hold, are refused for their defaults
//   with a warning, and a located Blender's bridge takes its milliseconds in 64 bits (the cross-piece fix bridge-3).
// Seen failing under mutations (T2's mutate2.py, Development): Configure locating every tool (and empty seam roots taken as
// the platform's: found Steam's Blender), the explicit setting ignored (found Steam's), Shutdown leaving the processes
// (still alive), the destructor calling Shutdown (it waited 10 s and killed the process), the no-scratch text changed.
// Dev builds (the seams). Every case's TearDown resets the tools.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Tools/FakeBlenderChild.h"
#include "Log/LogCapture.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "Assets/Tools/BlenderTool.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolBridge.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Module.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;
using namespace std::chrono_literals;


#if FRT_WITH_DEV_TOOLS
namespace
{
std::filesystem::path ScratchBase ()
{
	if (std::filesystem::path dir = platform::GetEnvironmentPath("FRT_USER_DATA_DIR"); !dir.empty())
	{
		return dir;
	}
	std::error_code ec;
	return std::filesystem::temp_directory_path(ec);
}

SToolRequest MakeRequest (const std::filesystem::path& Source)
{
	SToolRequest request;
	request.Tool = "Blender";
	request.Source = FString::FromPath(Source);
	return request;
}
}


class ExternalToolsTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		CExternalTools::Get().ResetForTest();
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Dir = ScratchBase() / FString::Format("ET Інструменти {}", platform::GetCurrentProcessId()).ToPath()
			/ FStringView(test->name()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::create_directories(Dir, ec);
		Ddc = Dir / "ddc";
		Source = Dir / FStringView("Човен.blend").ToPath();
		ASSERT_TRUE(platform::WriteFileText(Source, "BLENDER-v403"));
	}

	virtual void TearDown () override
	{
		CExternalTools::Get().ResetForTest();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::remove(Dir.parent_path(), ec);
	}

	SToolSettings Settings (FStringView BlenderExe = {}, uint32 Processes = 1u) const
	{
		SToolSettings settings;
		settings.BlenderExe = FString(BlenderExe);
		settings.BlenderProcesses = Processes;
		settings.DdcRoot = Ddc;
		return settings;
	}

	std::filesystem::path Dir;
	std::filesystem::path Ddc;
	std::filesystem::path Source;
};


// Decision 14 [48]: nothing locates before a tool's first status; another name's status locates nothing; Configure locates
// nothing; the first Blender status locates once, and the next ones not again.
TEST_F(ExternalToolsTest, LocatingIsLazy)
{
	CExternalTools& tools = CExternalTools::Get();
	tools.SetLocatorRootsForTest(SToolLocatorRoots {});
	tools.Configure(Settings());
	EXPECT_EQ(tools.GetCounters().Locates, 0u) << "no status asked: nothing located";
	EXPECT_FALSE(tools.GetStatus("Krita").bAvailable);
	EXPECT_EQ(tools.GetCounters().Locates, 0u) << "a name no tool has locates nothing";
	const uint64 generation = tools.GetGeneration();
	EXPECT_FALSE(tools.GetStatus("Blender").bAvailable) << "empty roots, no setting: found nowhere (request 9)";
	EXPECT_EQ(tools.GetCounters().Locates, 1u);
	(void)tools.GetStatus("blender");
	(void)tools.GetStatus("Blender");
	EXPECT_EQ(tools.GetCounters().Locates, 1u) << "located once";
	EXPECT_EQ(tools.GetGeneration(), generation) << "a first locate bumps nothing";
	EXPECT_EQ(tools.GetCounters().Starts, 0u) << "a locate never starts the tool";
	EXPECT_EQ(
		DescribeToolUnavailable(tools.GetStatus("Blender")),
		"Blender not found: set `[Tools] BlenderExe=` in `Local/UserSettings.ini`");
}

// Decisions 15 and 38: Configure, then Reconfigure, change availability and the generation; an explicit setting is used as
// given, with no fallback.
TEST_F(ExternalToolsTest, ConfigureThenReconfigureChangeAvailabilityAndTheGeneration)
{
	CExternalTools& tools = CExternalTools::Get();
	// A Steam root holding a Blender: the explicit setting still wins over it.
	const std::filesystem::path steam = Dir / "Steam";
	ASSERT_TRUE(platform::WriteFileText(steam / "steamapps" / "common" / "Blender" / "blender.exe", "MZ"));
	SToolLocatorRoots roots;
	roots.SteamRoot = steam;
	roots.Versions = {
		{ steam / "steamapps" / "common" / "Blender" / "blender.exe", platform::SFileVersion { 5u, 3u, 0u, 0u } }
	};
	tools.SetLocatorRootsForTest(roots);
	const std::filesystem::path missing = Dir / FStringView("Немає/blender.exe").ToPath();
	tools.Configure(Settings(FString::FromPath(missing).View()));
	const SToolStatus first = tools.GetStatus("Blender");
	EXPECT_FALSE(first.bAvailable);
	EXPECT_EQ(
		DescribeToolUnavailable(first),
		FString::Format("Blender not found at {} ([Tools] BlenderExe)", FString::FromPath(missing)))
		<< "the setting as given, and no fallback to auto-detect";
	const uint64 before = tools.GetGeneration();

	const std::filesystem::path present = Dir / FStringView("Є/blender.exe").ToPath();
	ASSERT_TRUE(platform::WriteFileText(present, "MZ"));
	tools.Reconfigure(Settings(FString::FromPath(present).View()));
	const SToolStatus second = tools.GetStatus("Blender");
	EXPECT_TRUE(second.bAvailable) << second.Reason.CStr();
	EXPECT_EQ(second.Exe, FString::FromPath(platform::NormalizePath(present), EPathStyle::Generic));
	EXPECT_GT(second.Generation, before);
	EXPECT_EQ(tools.GetGeneration(), second.Generation);
	EXPECT_FALSE(second.Identity.has_value()) << "a cold identity cache: no version before a start";
	EXPECT_NE(second.ScriptHash, hash::SContentHash {}) << "the script's hash, known without a start";

	tools.Reconfigure(Settings(FString::FromPath(present).View()));
	EXPECT_EQ(tools.GetStatus("Blender").Generation, second.Generation) << "the same answer again bumps nothing";
	tools.Reconfigure(Settings());
	const SToolStatus third = tools.GetStatus("Blender");
	EXPECT_TRUE(third.bAvailable) << "auto-detect: Steam's";
	EXPECT_EQ(
		third.Exe,
		FString::FromPath(
			platform::NormalizePath(steam / "steamapps" / "common" / "Blender" / "blender.exe"), EPathStyle::Generic));
	EXPECT_GT(third.Generation, second.Generation);
	EXPECT_EQ(tools.GetCounters().Starts, 0u);
}

// Decision 14: Shutdown ends every process of the tool, and the bridge's directories go.
TEST_F(ExternalToolsTest, ShutdownEndsEveryProcess)
{
	test::CFakeBlender fake(Dir / "control");
	CExternalTools& tools = CExternalTools::Get();
	tools.SetLocatorRootsForTest(fake.MakeRoots());
	tools.Configure(Settings({}, 2u));
	SToolResult a;
	SToolResult b;
	EBuildResult answerA = EBuildResult::Failed;
	EBuildResult answerB = EBuildResult::Failed;
	fake.Set("hold-exports", "1,2");   // both in flight at once, so two processes (log decision 22: not a delay)
	std::jthread first([&] () { answerA = tools.Run(MakeRequest(Source), a); });
	std::jthread second([&] () { answerB = tools.Run(MakeRequest(Source), b); });
	const test::SReleaseOnExit release { fake, {} };   // a failed assertion lets the held exports go before the joins
	ASSERT_TRUE(fake.WaitHeld(2u)) << "two exports at once";
	fake.ReleaseAll();
	first.join();
	second.join();
	ASSERT_EQ(answerA, EBuildResult::Ok) << a.Log.CStr();
	ASSERT_EQ(answerB, EBuildResult::Ok) << b.Log.CStr();
	ASSERT_EQ(fake.GetStarts(), 2u) << "the premise: two processes";
	std::vector<uint32> pids;
	for (uint32 start = 1u; start <= 2u; ++start)
	{
		const std::optional<FString> pid =
			platform::ReadFileText(fake.GetControl() / FString::Format("start-{}", start).ToPath());
		ASSERT_TRUE(pid.has_value());
		pids.push_back(pid->View().TrimEnd("\n").TryParse<uint32>().value_or(0u));
		EXPECT_TRUE(platform::IsProcessAlive(pids.back()));
	}
	tools.Shutdown();
	for (const uint32 pid : pids)
	{
		EXPECT_FALSE(platform::IsProcessAlive(pid)) << pid << " ended by Shutdown";
	}
	EXPECT_FALSE(std::filesystem::exists(CToolBridge::GetHostDirectory(Ddc))) << "and its directories";
	EXPECT_EQ(tools.GetCounters().Kills, 0u) << "they exited on EOF";
}

// Decision 14 [48]: the destructor never joins or waits. Without Shutdown it closes the pipes, leaves a process to its job
// (one that ignores EOF still runs), and logs an error, at once.
TEST_F(ExternalToolsTest, ABridgeDestroyedWithoutShutdownReturnsAtOnce)
{
	test::CFakeBlender fake(Dir / "control");
	fake.Set("ignore-eof", "1");
	auto tool = std::make_unique<CBlenderTool>();
	SBlenderLocateConfig config;
	const SToolLocatorRoots roots = fake.MakeRoots();
	config.ExeOverride = roots.ExeOverride;
	config.PrependArguments = roots.PrependArguments;
	config.Versions = roots.Versions;
	config.DdcRoot = Ddc;
	tool->SetLocateConfig(config, false);
	SToolIdentity identity;
	FString why;
	ASSERT_TRUE(tool->Locate(identity, why)) << why.CStr();
	ASSERT_TRUE(tool->EnsureIdentity(identity, why)) << why.CStr();
	const std::vector<uint32> pids = tool->GetBridge().GetProcessIds();
	ASSERT_EQ(pids.size(), 1u);
	test::CLogCapture capture;
	const auto started = std::chrono::steady_clock::now();
	tool.reset();
	EXPECT_LT(std::chrono::steady_clock::now() - started, 1s) << "no join, no wait";
	EXPECT_TRUE(platform::IsProcessAlive(pids[0])) << "left to its job: it ignores EOF, and nothing killed it";
	bool bLogged = false;
	for (const FString& line : capture.GetLines())
	{
		bLogged = bLogged || line.Contains("destroyed without Shutdown");
	}
	EXPECT_TRUE(bLogged);
	// The test's own clean-up: what the job would end at this process's exit.
	const HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pids[0]);
	ASSERT_NE(process, nullptr);
	TerminateProcess(process, 1u);
	WaitForSingleObject(process, 10000u);
	CloseHandle(process);
}

// Decision 14 [48]: the destructor never waits, even with a request in flight whose worker cannot move - as at a host's
// exit, where ExitProcess ended the worker inside its wait for the reply, holding the pipe: a busy process is left to its
// job and only idle pipes are closed, so it returns at once; the leaked state lets the worker go on, and its reply comes.
// The case parks the worker with SuspendThread inside that wait. Seen failing: before, the destructor closed the busy
// process's pipe too, and that Close waited for the parked reader: it had not returned after 5 s.
TEST_F(ExternalToolsTest, ABridgeDestroyedWithARequestInFlightReturnsAtOnce)
{
	test::CFakeBlender fake(Dir / "control");
	auto bridge = std::make_unique<CToolBridge>(MakeBlenderBridgeDesc());
	SToolBridgeConfig config;
	config.Exe = platform::GetExecutablePath();
	config.PrependArguments = fake.GetPrependArguments();
	config.DdcRoot = Ddc;
	bridge->Configure(config);
	SToolResult result;
	EBuildResult answer = EBuildResult::Failed;
	const SToolRequest request = MakeRequest(Source);
	fake.Set("hold-exports", "1");   // its reply comes only once the case lets it (log decision 22: not a delay)
	CToolBridge* const raw = bridge.get();
	// A jthread, and the release after it: an assertion that fails before the case lets the export go joins the worker once
	// the hold is let go (a std::thread still running at its destruction ends the process).
	std::jthread worker([&] () { answer = raw->Run(request, result); });
	const test::SReleaseOnExit release { fake, {} };
	ASSERT_TRUE(fake.WaitAnyExporting().has_value());
	const std::vector<uint32> pids = bridge->GetProcessIds();
	ASSERT_EQ(pids.size(), 1u);
	std::this_thread::sleep_for(200ms);   // the worker is in its wait for the reply: the request arrived long since
	const HANDLE thread = static_cast<HANDLE>(worker.native_handle());
	ASSERT_NE(SuspendThread(thread), static_cast<DWORD>(-1));
	std::atomic<bool> bDestroyed = false;
	std::thread destroyer([&] ()
	{
		bridge.reset();
		bDestroyed = true;
	});
	const bool bAtOnce = test::WaitUntil([&] () { return bDestroyed.load(); }, 5s);
	ResumeThread(thread);   // the worker goes on, on the leaked state
	fake.ReleaseAll();
	destroyer.join();
	worker.join();
	EXPECT_TRUE(bAtOnce) << "the destructor waited for the parked worker";
	EXPECT_EQ(answer, EBuildResult::Ok) << "the busy process was left alone, and its reply came: " << result.Log.CStr();
	// The test's own clean-up: the process the leaked bridge keeps idle (its job would end it at this process's exit). Its
	// exit wakes the leaked bridge's idle thread, which deletes the process's directory; the case waits for that, so the
	// TearDown finds the folder free.
	const HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pids[0]);
	if (process != nullptr)
	{
		TerminateProcess(process, 1u);
		WaitForSingleObject(process, 10000u);
		CloseHandle(process);
	}
	// exists' error_code form: a folder whose delete is pending answers "access denied" (the wait goes on), never an exception.
	EXPECT_TRUE(test::WaitUntil([&] ()
	{
		std::error_code ec;
		return !std::filesystem::exists(CToolBridge::GetHostDirectory(Ddc), ec) && !ec;
	}, 10s)) << "the leaked bridge's idle thread deleted the ended process's directory";
}

// Decision 14: with no DdcRoot (no scratch directory) a Run fails, saying so, and starts nothing.
TEST_F(ExternalToolsTest, WithNoDdcRootARunFailsWithNoScratchDirectory)
{
	test::CFakeBlender fake(Dir / "control");
	CExternalTools& tools = CExternalTools::Get();
	tools.SetLocatorRootsForTest(fake.MakeRoots());
	tools.Configure(SToolSettings {});
	ASSERT_TRUE(tools.GetStatus("Blender").bAvailable);
	SToolResult result;
	EXPECT_EQ(tools.Run(MakeRequest(Source), result), EBuildResult::Failed);
	EXPECT_TRUE(result.Log.Contains("no scratch directory")) << result.Log.CStr();
	EXPECT_EQ(fake.GetStarts(), 0u);
	EXPECT_EQ(tools.GetCounters().Starts, 0u);
	test::CLogCapture capture;
	EXPECT_FALSE(tools.EnsureIdentity("Blender").has_value());
	EXPECT_EQ(fake.GetStarts(), 0u);
	// The tool stays available (DescribeToolUnavailable has nothing to say), so the reason goes to the log. Seen failing:
	// before, nothing was logged and the reason was lost.
	EXPECT_TRUE(tools.GetStatus("Blender").bAvailable);
	bool bLogged = false;
	for (const FString& line : capture.GetLines())
	{
		bLogged = bLogged || (line.Contains("identity could not be had") && line.Contains("no scratch directory"));
	}
	EXPECT_TRUE(bLogged);
}

// The cross-piece fix bridge-3: [Tools] ToolIdleExitSec and ToolTimeoutSec as the hosts read them (ValidateToolTimeSettings,
// which the asset stage's tool settings and AssetTool's ConfigureTools call): 0, and a value whose milliseconds do not fit
// 32 bits (4294968, which the bridge's product wrapped to 704 ms), are refused with a warning naming the setting and the
// default, which is used; an ordinary value and the largest that fits (4294967) are kept, silently. Seen failing with the
// helper accepting every value, as the hosts' reads did at 290572ee: 0 and 4294968 kept, no warning.
TEST_F(ExternalToolsTest, ToolTimeSettingsOfZeroOrTooManyMillisecondsAreRefusedForTheirDefaults)
{
	using FSeconds = std::pair<uint32, uint32>;   // IdleExitSec, TimeoutSec
	std::vector<FString> warnings;
	const auto validate = [&warnings] (uint32 IdleExitSec, uint32 TimeoutSec)
	{
		SToolSettings settings;
		settings.IdleExitSec = IdleExitSec;
		settings.TimeoutSec = TimeoutSec;
		test::CLogCapture capture;
		ValidateToolTimeSettings(settings);
		for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
		{
			if (entry.Level == log::ELevel::Warning)
			{
				warnings.push_back(entry.Text);
			}
		}
		return FSeconds(settings.IdleExitSec, settings.TimeoutSec);
	};
	EXPECT_EQ(validate(0u, 4294968u), FSeconds(300u, 600u));
	ASSERT_EQ(warnings.size(), 2u);
	EXPECT_EQ(
		warnings[0],
		"[Tools] ToolIdleExitSec=0 is refused (it must be 1 to 4294967 seconds); the default 300 s is used");
	EXPECT_EQ(
		warnings[1],
		"[Tools] ToolTimeoutSec=4294968 is refused (it must be 1 to 4294967 seconds); the default 600 s is used");
	warnings.clear();
	EXPECT_EQ(validate(4294968u, 0u), FSeconds(300u, 600u));
	ASSERT_EQ(warnings.size(), 2u);
	EXPECT_TRUE(warnings[0].StartsWith("[Tools] ToolIdleExitSec=4294968 is refused")) << warnings[0].CStr();
	EXPECT_TRUE(warnings[1].StartsWith("[Tools] ToolTimeoutSec=0 is refused")) << warnings[1].CStr();
	warnings.clear();
	EXPECT_EQ(validate(7u, 9u), FSeconds(7u, 9u));
	EXPECT_EQ(validate(4294967u, 1u), FSeconds(4294967u, 1u)) << "the largest whose milliseconds fit";
	EXPECT_TRUE(warnings.empty());
}

// The cross-piece fix bridge-3: a located Blender's bridge takes its milliseconds in 64 bits - 4294968 s, more than a
// uint32 holds, is no deadline (UINT32_MAX), never the 704 ms the 32-bit product wrapped to - and an ordinary setting's
// exactly. Seen failing at 290572ee: IdleExitMs and TimeoutMs were 704.
TEST_F(ExternalToolsTest, ALocatedBlendersBridgeTakesItsMillisecondsInSixtyFourBits)
{
	test::CFakeBlender fake(Dir / "control");
	const SToolLocatorRoots roots = fake.MakeRoots();
	CBlenderTool tool;
	SBlenderLocateConfig config;
	config.ExeOverride = roots.ExeOverride;
	config.Versions = roots.Versions;
	config.DdcRoot = Ddc;
	config.IdleExitSec = 4294968u;
	config.TimeoutSec = 4294968u;
	tool.SetLocateConfig(config, false);
	SToolIdentity identity;
	FString why;
	ASSERT_TRUE(tool.Locate(identity, why)) << why.CStr();
	EXPECT_EQ(tool.GetBridge().GetConfig().IdleExitMs, UINT32_MAX);
	EXPECT_EQ(tool.GetBridge().GetConfig().TimeoutMs, UINT32_MAX);
	config.IdleExitSec = 7u;
	config.TimeoutSec = 9u;
	tool.SetLocateConfig(config, false);
	ASSERT_TRUE(tool.Locate(identity, why)) << why.CStr();
	EXPECT_EQ(tool.GetBridge().GetConfig().IdleExitMs, 7000u);
	EXPECT_EQ(tool.GetBridge().GetConfig().TimeoutMs, 9000u);
	tool.Shutdown();
}
#endif
