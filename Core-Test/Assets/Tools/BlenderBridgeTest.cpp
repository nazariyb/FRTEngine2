// The persistent-process model of an external tool (Assets/Tools/ToolBridge.h; M9c decisions 14 and 17-20) behind
// CExternalTools' Blender (Assets/Tools/BlenderTool.h), run against the out-of-process fake Blender (FakeBlenderChild.h:
// Core-Test's "fake-blender" child mode, which the locator's seam makes Blender's executable), so the bridge under test is
// the real one. Invariants:
// - one process serves sequential requests; it starts with decision 19's command line and environment (BLENDER_*,
//   OCIO*, PYTHON* and TMPDIR removed, PYTHONHASHSEED=0, PYTHONNOUSERSITE=1, BLENDER_USER_RESOURCES and TEMP in its own
//   directory), and a request's log is its lines between the markers, those that come through the drain after the reply
//   included; an edited export script makes the idle processes stale;
// - a kill during an export retries the request once in a fresh process, which serves it, and the requests after it are
//   served too (starts 2, retries 1, kills 1, nothing crashed): a restart loses no request; two kills in one request fail
//   it with bCrashed and both processes' last lines; a process killed while idle is replaced with no crash counted, and
//   two found ended before the write fail the request without bCrashed; a request over 64 MiB is not sent and its
//   process serves the next one;
// - a tool that fails to start twice (it ends before its hello, or its hello lacks exporter arguments) is unavailable
//   after exactly two starts, with the reason, the generation rises, and the requests after it fail at once with the
//   IMP010 text, starting nothing; a Reconfigure tries it again; a request starts two processes at most whatever other
//   requests' starts did; a start failure or an answer of a configuration a Reconfigure replaced never decides the new
//   configuration's status; a start that never connects is killed at its connect wait (the kill counted) with no exit
//   wait, which only a process that ends on its own gets - a refused hello's, and one whose pipe closed before its hello
//   (it is exiting: no kill); an Abort while a process is spawned kills it once;
// - a hang is killed at the timeout and fails without a retry, and the next request starts a process; an idle process
//   exits on EOF at its deadline, one that ignores EOF is killed after the exit wait (each its own, from its close), and a
//   request made while the idle close holds the dispatch lock starts a new process and is served (no retry); a process its
//   kill cannot end (stuck in the kernel) holds neither the worker that finalizes it, nor the idle thread, nor Shutdown: it
//   is left running with an error naming it; nor does one that exited but whose exit code cannot be read;
// - AbortRunning ends an export in flight within a second, Cancelled, its process killed, nothing retried; it also ends
//   a request waiting for an old process's exit (starting nothing after it) and one whose reply came but whose result was
//   not taken yet; a soft cancel (the worker's task cancelled) is never read once a request was sent: the reply arrives;
// - the determinism check's warm-up (bWarmUpIfFresh, decision 24): on a process that has served nothing (started for the
//   request, or for a hello) a request exports twice there and answers the second, its log saying so; on one that has
//   served, once; an abort during the warm-up or after its reply cancels the request; a crash during it is the request's,
//   retried once in a fresh process that warms up again;
// - an AbortRunning during a start for EnsureIdentity's hello ends it with no reason and no start failure: the tool stays
//   available, and the next request starts a process;
// - the process's temporary directory stays between two requests that write into it; each request directory is deleted
//   after its reply, one whose delete is refused is logged and left, the serials are never reused, and the process
//   directory and the bridge's own go once the process exited;
// - with two processes, two requests run at once in two processes (never more), idle exit is per process, and a kill of
//   one process retries its request only;
// - a busy bridge (more requests than processes) asserts in dev and fails otherwise; a client posing as the tool (another
//   process id) is refused, and a tool that connects before the host waits is served.
// BlenderBridgeTest.Real* run the real Blender the engine finds (decision 15), headless, and skip without one ("Blender
// not found (I29): <reason>"), a skip that fails the gate on PC-ROG; see their own comment below.
// Seen failing, each case under a mutation of the bridge (T2's harness mutate2.py, Development): PYTHON* left in the
// environment and request directories kept (the sequential case); no retry of a crash (the kill, the two-kill and the
// two-process cases; RealKill too); a write to a dead idle process taken as a crash, with dead idle processes neither
// dropped nor reaped (the killed-while-idle case: Retries 1); a start failure not retried, through the watcher not closing
// the pipe on an exit (the ends-before-hello case took the 60 s connect wait); missing exporter arguments accepted; a hang
// retried (served on the retry); the idle close killing instead of closing (the idle-exit case: Kills 1); the idle close
// done outside the dispatch lock (the request was served by the closing process: starts 1); no kill after the exit wait
// (the EOF-ignoring process lived on); Abort killing nothing (the abort case waited out the 20 s delay); the reply read in
// slices that look at the worker's cancel (the soft-cancel case answered Cancelled); temp/ made again per request (the
// temp case lost the first request's file); one idle deadline for every process (the two-process case's later process
// ended with the first); Shutdown leaving the processes (the directories case); another client taken as a start failure
// (the impostor case); the busy assert removed (the death case); for the Real* cases also the hello never stored (the
// identity cache missed it) and the export written beside the source (the export case). The cases the review fix added
// (T2-fix) say each how it was seen failing, against the code before its fix.
// Dev builds (the locator's seam; the busy case runs in every configuration on a bridge of its own). Every case's TearDown
// resets the tools. Scratch goes below FRT_USER_DATA_DIR when it is set, else the temporary folder.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Discovery/DiscoveryTestUtils.h"
#include "Assets/Tools/FakeBlenderChild.h"
#include "Assets/Tools/FakeExternalTool.h"
#include "Log/LogCapture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

#include "Assets/Tools/BlenderTool.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolBridge.h"
#include "Assets/Tools/ToolProtocol.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "Containers/WideString.h"
#include "EnginePaths.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Module.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "TestCommon.h"

#include <Windows.h>
#include <TlHelp32.h>

using namespace frt;
using namespace frt::assets;
using namespace std::chrono_literals;


namespace
{
// Where a test's scratch goes: FRT_USER_DATA_DIR's folder when the run sets one (so nothing of it lands in %TEMP%), else the
// temporary folder.
std::filesystem::path ScratchBase ()
{
	if (std::filesystem::path dir = platform::GetEnvironmentPath("FRT_USER_DATA_DIR"); !dir.empty())
	{
		return dir;
	}
	std::error_code ec;
	return std::filesystem::temp_directory_path(ec);
}

std::filesystem::path MakeTestDir (FStringView Suite)
{
	const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
	std::filesystem::path dir = ScratchBase()
		/ FString::Format("{} Блендер {}", Suite, platform::GetCurrentProcessId()).ToPath()
		/ FStringView(test->name()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	return dir;
}

void RemoveTestDir (const std::filesystem::path& Dir)
{
	std::error_code ec;
	std::filesystem::remove_all(Dir, ec);
	std::filesystem::remove(Dir.parent_path(), ec);   // only when it is empty
}

// Ends a process this test's bridge started, as a crash or a user would: TerminateProcess, then its exit.
bool TerminateById (uint32 ProcessId)
{
	const HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, ProcessId);
	if (process == nullptr)
	{
		return false;
	}
	const bool bDone = TerminateProcess(process, 0xDEADu) != 0 && WaitForSingleObject(process, 10000u) == WAIT_OBJECT_0;
	CloseHandle(process);
	return bDone;
}

bool WaitGone (uint32 ProcessId, std::chrono::milliseconds Timeout = 60s)
{
	return test::WaitUntil([ProcessId] { return !platform::IsProcessAlive(ProcessId); }, Timeout);
}

SToolRequest MakeRequest (
	const std::filesystem::path& Source,
	uint32 DelayMs = 0u,
	bool bCrash = false,
	bool bFresh = false)
{
	SToolRequest request;
	request.Tool = "Blender";
	request.Source = FString::FromPath(Source);
	request.Settings = { { "ApplyModifiers", "true" }, { "IncludeHidden", "false" } };
	request.DebugDelayMs = DelayMs;
	request.bDebugCrash = bCrash;
	request.bFreshProcess = bFresh;
	return request;
}

std::vector<FString> ListNames (const std::filesystem::path& Dir)
{
	std::vector<FString> names;
	std::error_code ec;
	for (std::filesystem::recursive_directory_iterator it(Dir, ec), end; !ec && it != end; it.increment(ec))
	{
		names.push_back(FString::FromPath(it->path().lexically_relative(Dir), EPathStyle::Generic));
	}
	std::sort(names.begin(), names.end());
	return names;
}

FString AsText (const std::vector<uint8>& Bytes)
{
	return FString(FStringView(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size())));
}

// <DdcRoot>/Tmp/Tools/<this process>-<start>/: the bridge's directory, and its process directories.
std::filesystem::path HostDir (const std::filesystem::path& Ddc)
{
	return CToolBridge::GetHostDirectory(Ddc);
}

std::vector<std::filesystem::path> ProcessDirs (const std::filesystem::path& Ddc)
{
	std::vector<std::filesystem::path> dirs;
	std::error_code ec;
	for (std::filesystem::directory_iterator it(HostDir(Ddc), ec), end; !ec && it != end; it.increment(ec))
	{
		dirs.push_back(it->path());
	}
	return dirs;
}
}


#if FRT_WITH_DEV_TOOLS
class BlenderBridgeTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		CExternalTools::Get().ResetForTest();
		Dir = MakeTestDir("BB");
		Ddc = Dir / FStringView("ДДК").ToPath();
		Source = Dir / FStringView("Корабель.blend").ToPath();
		ASSERT_TRUE(platform::WriteFileText(Source, "BLENDER-v403 a fake source the fake never reads"));
		Fake.emplace(Dir / "control");
		Configure();
		CExternalTools::Get().SetLocatorRootsForTest(Fake->MakeRoots());
		SToolBridgeTestHooks hooks;
		hooks.ExitWaitMs = 3000u;
		SetToolBridgeTestHooks(std::move(hooks));
	}

	virtual void TearDown () override
	{
		CExternalTools::Get().ResetForTest();
		RemoveTestDir(Dir);
	}

	void Configure (uint32 Processes = 1u, uint32 IdleExitSec = 300u, uint32 TimeoutSec = 600u)
	{
		SToolSettings settings;
		settings.BlenderProcesses = Processes;
		settings.IdleExitSec = IdleExitSec;
		settings.TimeoutSec = TimeoutSec;
		settings.DdcRoot = Ddc;
		CExternalTools::Get().Reconfigure(settings);
	}

	EBuildResult Run (SToolResult& Out, uint32 DelayMs = 0u, bool bCrash = false, bool bFresh = false)
	{
		return CExternalTools::Get().Run(MakeRequest(Source, DelayMs, bCrash, bFresh), Out);
	}

	static SExternalToolCounters Counters () { return CExternalTools::Get().GetCounters(); }

	std::filesystem::path Dir;
	std::filesystem::path Ddc;
	std::filesystem::path Source;
	std::optional<test::CFakeBlender> Fake;
};


// One process serves sequential requests, started as decision 19 says, each request's log its own lines.
TEST_F(BlenderBridgeTest, OneProcessServesSequentialRequests)
{
	// What the bridge must remove from the environment it passes on: set here, restored after.
	ASSERT_TRUE(platform::SetEnvironmentValue("PYTHONPATH", "C:/Somewhere/Python"));
	ASSERT_TRUE(platform::SetEnvironmentValue("Blender_System_Scripts", "C:/Somewhere/Scripts"));   // any case
	ASSERT_TRUE(platform::SetEnvironmentValue("BLENDER_USER_CONFIG", "C:/Somewhere/Config"));
	ASSERT_TRUE(platform::SetEnvironmentValue("BLENDER_OCIO", "C:/Somewhere/config.ocio"));   // a colour configuration
	ASSERT_TRUE(platform::SetEnvironmentValue("OCIO", "C:/Somewhere/aces.ocio"));
	ASSERT_TRUE(platform::SetEnvironmentValue("OCIO_ACTIVE_DISPLAYS", "sRGB"));
	ASSERT_TRUE(platform::SetEnvironmentValue("TMPDIR", "C:/Somewhere/Temp"));   // Python's tempfile reads it first
	const SToolStatus status = CExternalTools::Get().GetStatus("Blender");
	ASSERT_TRUE(status.bAvailable) << status.Reason.CStr();
	EXPECT_EQ(
		status.Exe, FString::FromPath(platform::NormalizePath(platform::GetExecutablePath()), EPathStyle::Generic));
	std::vector<SToolResult> results(3u);
	for (SToolResult& result : results)
	{
		ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	}
	(void)platform::SetEnvironmentValue("PYTHONPATH", "");
	(void)platform::SetEnvironmentValue("Blender_System_Scripts", "");
	(void)platform::SetEnvironmentValue("BLENDER_USER_CONFIG", "");
	for (const FStringView name : {
		FStringView("BLENDER_OCIO"), FStringView("OCIO"), FStringView("OCIO_ACTIVE_DISPLAYS"), FStringView("TMPDIR")
	})
	{
		(void)platform::SetEnvironmentValue(name, "");
	}

	EXPECT_EQ(Fake->GetStarts(), 1u) << "one process";
	EXPECT_EQ(Counters().Starts, 1u);
	EXPECT_EQ(Counters().Exports, 3u);
	EXPECT_EQ(Counters().Retries, 0u);
	for (const SToolResult& result : results)
	{
		ASSERT_EQ(result.Files.size(), 3u);
		EXPECT_EQ(result.Files[0].Name, "export.bin");
		EXPECT_EQ(AsText(result.Files[0].Bytes), "BIN0");
		EXPECT_EQ(result.Files[1].Name, "export.gltf");
		EXPECT_TRUE(AsText(result.Files[1].Bytes).Contains("Корабель.blend")) << AsText(result.Files[1].Bytes).CStr();
		EXPECT_EQ(result.Files[2].Name, "tex.png");
		EXPECT_EQ(result.Identity.Version, "4.5.3 0123456789ab io_scene_gltf2 4.5.47");
		EXPECT_EQ(result.Identity.BridgeVersion, GetBlenderBridgeVersion());
		EXPECT_EQ(result.Identity.ScriptHash, status.ScriptHash) << "the script the process read";
		EXPECT_FALSE(result.bCrashed);
		ASSERT_EQ(result.Warnings.size(), 1u);
		// Its own lines, both streams, no marker and nothing of another request.
		EXPECT_TRUE(result.Log.Contains("fake-blender: exporting")) << result.Log.CStr();
		EXPECT_TRUE(result.Log.Contains("fake-blender: a warning of request")) << result.Log.CStr();
		EXPECT_FALSE(result.Log.Contains("[frt-export] end")) << result.Log.CStr();
		EXPECT_FALSE(result.Log.Contains("starts (pid")) << "the start's line is no request's: " << result.Log.CStr();
	}
	EXPECT_NE(results[0].Log, results[1].Log) << "each request's own marker";

	const std::optional<FString> launch = Fake->ReadLaunch(1u);
	ASSERT_TRUE(launch.has_value());
	const std::filesystem::path process = ProcessDirs(Ddc).at(0u);
	const FString script = FString::FromPath(GetBlenderExportScript());
	FString expected = FString::Format(
		"--background\n--factory-startup\n--disable-autoexec\n--offline-mode\n--python-use-system-env\n"
		"--python-exit-code\n1\n--python\n{}\n--\n--pipe\n",
		script);
	EXPECT_TRUE(launch->Contains(expected.View())) << launch->CStr();
	EXPECT_TRUE(launch->Contains("\nenv PYTHONHASHSEED=0\n")) << launch->CStr();
	EXPECT_TRUE(launch->Contains("\nenv PYTHONNOUSERSITE=1\n")) << launch->CStr();
	EXPECT_TRUE(launch->Contains(
		FString::Format("\nenv BLENDER_USER_RESOURCES={}\n", FString::FromPath(process / "user")).View()))
		<< launch->CStr();
	EXPECT_TRUE(launch->Contains(FString::Format("\nenv TEMP={}\n", FString::FromPath(process / "temp")).View()))
		<< launch->CStr();
	EXPECT_EQ(process, platform::NormalizePath(process)) << "the process directory is a normal path";
	EXPECT_FALSE(launch->Contains("inherited "))
		<< "BLENDER_*, OCIO*, PYTHON* and TMPDIR are removed: " << launch->CStr();
	EXPECT_TRUE(FString::FromPath(process.filename()).StartsWith("p"));
	EXPECT_TRUE(ListNames(process / "export").empty()) << "each request's directory went after its reply";
}

// Decision 20: a request's log is its lines up to its markers even when they come through the output drain after the
// reply (the fake writes its last lines and markers 300 ms after it); the next request's log is its own. Seen failing:
// before the bridge waited for the markers, the first log was empty (no marker yet: its lines were left pending, then
// dropped by the next send).
TEST_F(BlenderBridgeTest, ARequestsLogHoldsItsLinesThatCameAfterItsReply)
{
	Fake->Set("late-log-exports", "1");
	SToolResult first;
	ASSERT_EQ(Run(first), EBuildResult::Ok) << first.Log.CStr();
	const std::optional<uint64> id = Fake->WaitAnyExporting(0ms);
	ASSERT_TRUE(id.has_value());
	EXPECT_TRUE(first.Log.Contains("fake-blender: exporting")) << first.Log.CStr();
	EXPECT_TRUE(first.Log.Contains(FString::Format("fake-blender: a late line of request {}", *id).View()))
		<< first.Log.CStr();
	EXPECT_TRUE(first.Log.Contains(FString::Format("fake-blender: a late traceback of request {}", *id).View()))
		<< first.Log.CStr();
	EXPECT_FALSE(first.Log.Contains("[frt-export] end")) << first.Log.CStr();
	SToolResult second;
	ASSERT_EQ(Run(second), EBuildResult::Ok) << second.Log.CStr();
	EXPECT_TRUE(second.Log.Contains(FString::Format("fake-blender: a warning of request {}", *id + 1u).View()))
		<< second.Log.CStr();
	EXPECT_FALSE(second.Log.Contains("late")) << "nothing of the first request: " << second.Log.CStr();
}

// The row's "a Blender restart mid-session loses no request" (decision 18): a kill during an export retries it once in a
// fresh process, and the three requests made after it are served. The first export is held (hold-exports) until the kill:
// no delay decides that the kill comes during it (log decision 22).
TEST_F(BlenderBridgeTest, AKillDuringAnExportRetriesOnceAndTheRequestsAfterItComplete)
{
	Fake->Set("hold-exports", "1");
	std::vector<SToolResult> results(4u);
	std::vector<EBuildResult> answers(4u, EBuildResult::Failed);
	std::jthread caller([&] ()
	{
		for (size_t i = 0u; i < results.size(); ++i)
		{
			answers[i] = Run(results[i]);
		}
	});
	const test::SReleaseOnExit release { *Fake, {} };   // a failed assertion lets the held export go before the join
	ASSERT_TRUE(Fake->WaitHeld(1u)) << "the first export is in flight";
	const std::optional<uint64> first = Fake->WaitAnyExporting();
	ASSERT_TRUE(first.has_value());
	EXPECT_EQ(CExternalTools::Get().KillProcessesForTest(), 1u);
	caller.join();
	for (size_t i = 0u; i < results.size(); ++i)
	{
		EXPECT_EQ(answers[i], EBuildResult::Ok) << i << ": " << results[i].Log.CStr();
		EXPECT_FALSE(results[i].bCrashed);
		EXPECT_EQ(results[i].Files.size(), 3u);
	}
	EXPECT_TRUE(results[0].Log.Contains("ended while it exported"))
		<< "the retried one says what happened: " << results[0].Log.CStr();
	const SExternalToolCounters counters = Counters();
	EXPECT_EQ(counters.Starts, 2u);
	EXPECT_EQ(counters.Retries, 1u);
	EXPECT_EQ(counters.Kills, 1u);
	EXPECT_EQ(counters.Exports, 4u) << "the killed export never replied; its retry and the three after it did";
	EXPECT_EQ(Fake->GetStarts(), 2u);
}

// Decision 18: a second crash of one request fails it, with bCrashed and both processes' last lines. Each export is held
// until its kill (log decision 22).
TEST_F(BlenderBridgeTest, TwoKillsInOneRequestFailItWithBothProcessesLastLines)
{
	Fake->Set("hold-exports", "1,2");
	SToolResult result;
	EBuildResult answer = EBuildResult::Ok;
	std::jthread caller([&] () { answer = Run(result); });
	const test::SReleaseOnExit release { *Fake, {} };   // a failed assertion lets the held exports go before the join
	std::vector<uint32> killed;
	for (int kill = 0; kill < 2; ++kill)
	{
		const std::optional<uint64> id = Fake->WaitAnyExporting();
		ASSERT_TRUE(id.has_value());
		const std::optional<uint32> pid = Fake->WaitExporting(*id);
		ASSERT_TRUE(pid.has_value());
		killed.push_back(*pid);
		(void)std::filesystem::remove(Fake->GetControl() / FString::Format("exporting-{}", *id).ToPath());
		EXPECT_EQ(CExternalTools::Get().KillProcessesForTest(), 1u);
	}
	caller.join();
	EXPECT_EQ(answer, EBuildResult::Failed);
	EXPECT_TRUE(result.bCrashed);
	EXPECT_TRUE(result.Files.empty());
	for (const uint32 pid : killed)
	{
		EXPECT_TRUE(result.Log.Contains(FString::Format("process {} ended while it exported", pid).View()))
			<< pid << ": " << result.Log.CStr();
	}
	EXPECT_TRUE(result.Log.Contains("fake-blender: exporting")) << "their last lines: " << result.Log.CStr();
	EXPECT_EQ(Counters().Starts, 2u);
	EXPECT_EQ(Counters().Retries, 1u);
	EXPECT_EQ(Counters().Kills, 2u);
	EXPECT_TRUE(CExternalTools::Get().GetStatus("Blender").bAvailable) << "a crash is the file's, not the tool's";
}

// Decision 18 [42]: a process found dead before the request was written is replaced, and no crash is counted.
TEST_F(BlenderBridgeTest, AProcessKilledWhileIdleIsReplacedWithoutACrash)
{
	SToolResult result;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(CExternalTools::Get().KillProcessesForTest(), 1u);
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_FALSE(result.bCrashed);
	EXPECT_FALSE(result.Log.Contains("ended while it exported")) << result.Log.CStr();
	EXPECT_EQ(Counters().Starts, 2u);
	EXPECT_EQ(Counters().Retries, 0u) << "a process killed while idle is no crash of the request";
	EXPECT_EQ(Fake->GetExports(), 2u);
}

// Decision 16: a process reads the export script at its start, so an edit of the script makes the idle processes stale:
// the next request is served by a process that read the new script, and its result names the new hash (a status that
// re-located after the edit and a process of the old script never answer each other's hash back and forth). Seen failing:
// before, the process of the old script served the request (starts 1, the old hash).
TEST_F(BlenderBridgeTest, AnEditedExportScriptMakesTheIdleProcessesStale)
{
	SToolBridgeDesc desc = MakeBlenderBridgeDesc();
	desc.Script = Dir / "frt_export.py";
	ASSERT_TRUE(platform::WriteFileText(desc.Script, "# the script, version 1\n"));
	CToolBridge bridge(std::move(desc));
	SToolBridgeConfig config;
	config.Exe = platform::GetExecutablePath();
	config.PrependArguments = Fake->GetPrependArguments();
	config.DdcRoot = Ddc;
	bridge.Configure(config);
	SToolResult first;
	ASSERT_EQ(bridge.Run(MakeRequest(Source), first), EBuildResult::Ok) << first.Log.CStr();
	SToolResult same;
	ASSERT_EQ(bridge.Run(MakeRequest(Source), same), EBuildResult::Ok) << same.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 1u) << "an unchanged script keeps its process";
	EXPECT_EQ(same.Identity.ScriptHash, first.Identity.ScriptHash);

	ASSERT_TRUE(platform::WriteFileText(bridge.GetDesc().Script, "# the script, version 2\n"));
	SToolResult second;
	ASSERT_EQ(bridge.Run(MakeRequest(Source), second), EBuildResult::Ok) << second.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 2u) << "a process that read the new script served it";
	const std::optional<std::vector<uint8>> script = platform::ReadFileBytes(bridge.GetDesc().Script);
	ASSERT_TRUE(script.has_value());
	EXPECT_EQ(second.Identity.ScriptHash, hash::HashContent(*script));
	EXPECT_NE(second.Identity.ScriptHash, first.Identity.ScriptHash);
	bridge.Shutdown();
}

// Decision 18 [42]: a request no process received is never a crash - two processes found ended before the write (each
// killed at the hook, as an idle process dies) fail the request without bCrashed, so the step is not refused for the
// session, and the tool stays available; a request too large for one frame (over 64 MiB) fails without being sent, and
// its process serves the next request untouched. Seen failing: before the fix the two ended processes set bCrashed, and
// the oversized request was taken for a dead process, killing two healthy ones (starts 4) and setting bCrashed too.
TEST_F(BlenderBridgeTest, ARequestNoProcessReceivedIsNeverACrash)
{
	const auto sends = std::make_shared<std::atomic<uint32>>(0u);
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 3000u;
	hooks.OnBeforeSend = [sends] (uint32 ProcessId)
	{
		if (sends->fetch_add(1u) < 2u)
		{
			(void)TerminateById(ProcessId);
		}
	};
	SetToolBridgeTestHooks(std::move(hooks));
	SToolResult result;
	EXPECT_EQ(Run(result), EBuildResult::Failed);
	EXPECT_FALSE(result.bCrashed) << "no process received it: " << result.Log.CStr();
	EXPECT_TRUE(result.Log.Contains("was gone before the request was written")) << result.Log.CStr();
	EXPECT_TRUE(result.Log.Contains("could not send the request")) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 2u);
	EXPECT_EQ(Fake->GetExports(), 0u) << "neither process received it";
	EXPECT_EQ(Counters().Retries, 0u);
	EXPECT_TRUE(CExternalTools::Get().GetStatus("Blender").bAvailable);
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 3u);

	SToolRequest huge = MakeRequest(Source);
	const std::vector<char> bytes(ToolFrameMaxBytes, 'x');
	huge.Settings.emplace_back("Huge", FString(bytes.data(), bytes.size()));
	EXPECT_EQ(CExternalTools::Get().Run(huge, result), EBuildResult::Failed);
	EXPECT_FALSE(result.bCrashed);
	EXPECT_TRUE(result.Log.Contains("over the pipe protocol's 64 MiB frame")) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 3u) << "its process was not touched";
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 3u) << "and served the next request";
	EXPECT_EQ(Counters().Kills, 0u);
}

// Decision 18 [42]: a tool that cannot start twice is unavailable after exactly two starts; the generation rises, the
// requests after it fail at once with the IMP010 text and start nothing; a Reconfigure tries again.
TEST_F(BlenderBridgeTest, AToolThatEndsBeforeItsHelloTwiceIsUnavailableAfterExactlyTwoStarts)
{
	Fake->Set("exit-before-connect", "1");
	Fake->Set("exit-before-hello", "2");
	CExternalTools& tools = CExternalTools::Get();
	const SToolStatus before = tools.GetStatus("Blender");
	ASSERT_TRUE(before.bAvailable);
	SToolResult result;
	const auto started = std::chrono::steady_clock::now();
	EXPECT_EQ(Run(result), EBuildResult::Failed);
	EXPECT_LT(std::chrono::steady_clock::now() - started, 50s)
		<< "an exit is seen at once, not after the 60 s connect wait";
	EXPECT_FALSE(result.bCrashed) << "a start failure is the tool's, not the file's";
	EXPECT_EQ(Fake->GetStarts(), 2u);
	EXPECT_EQ(Counters().StartFailures, 2u);
	const SToolStatus after = tools.GetStatus("Blender");
	EXPECT_FALSE(after.bAvailable);
	const FString why = DescribeToolUnavailable(after);
	EXPECT_TRUE(why.Contains("could not start")) << why.CStr();
	EXPECT_TRUE(why.Contains("before its hello")) << why.CStr();
	EXPECT_TRUE(why.Contains("told to exit before its hello")) << "its last lines: " << why.CStr();
	EXPECT_GT(after.Generation, before.Generation);
	EXPECT_EQ(result.Log, why);
	for (int queued = 0; queued < 3; ++queued)
	{
		EXPECT_EQ(Run(result), EBuildResult::Failed);
		EXPECT_EQ(result.Log, why) << "the IMP010 text, at once";
	}
	EXPECT_EQ(Fake->GetStarts(), 2u) << "nothing started after the second failure";
	EXPECT_FALSE(tools.EnsureIdentity("Blender").has_value());

	Fake->Set("exit-before-connect", "");
	Fake->Set("exit-before-hello", "");
	Configure();
	EXPECT_TRUE(tools.GetStatus("Blender").bAvailable) << "a Reconfigure tries again";
	EXPECT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 3u);
}

// Decision 18 with two processes: a request retries a failed start once, whatever the bridge's other requests did in
// between - here another request's start succeeds between this one's two failed starts, which resets the consecutive
// count: the request fails after its own two starts, and the tool stays available (one failure in a row). Seen failing:
// before, the request started a third process, and its failure made two in a row: the tool unavailable (starts 4).
TEST_F(BlenderBridgeTest, ARequestStartsTwoProcessesAtMostWhateverOtherRequestsStartsDid)
{
	Configure(2u);
	Fake->Set("exit-before-hello", "1,2,4");
	struct SState
	{
		std::atomic<uint32> Spawns = 0u;
		test::CFakeBlender* Fake = nullptr;
		std::filesystem::path Source;
		SToolResult B;
		EBuildResult AnswerB = EBuildResult::Failed;
	};
	const auto state = std::make_shared<SState>();
	state->Fake = &*Fake;
	state->Source = Source;
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 3000u;
	hooks.OnSpawned = [state] (uint32 ProcessId, FStringView)
	{
		if (state->Spawns.fetch_add(1u) + 1u != 2u)
		{
			return;
		}
		// This request's retry is spawned (start 2, which connects and then exits before its hello): another request runs
		// now, from start to reply, on the bridge's second process (start 3, which serves it).
		(void)state->Fake->WaitConnected(ProcessId);
		std::jthread other([state] ()
		{
			state->AnswerB = CExternalTools::Get().Run(MakeRequest(state->Source), state->B);
		});
	};
	SetToolBridgeTestHooks(std::move(hooks));
	SToolResult a;
	EXPECT_EQ(Run(a), EBuildResult::Failed);
	EXPECT_FALSE(a.bCrashed);
	EXPECT_TRUE(a.Log.Contains("could not start")) << a.Log.CStr();
	EXPECT_EQ(state->AnswerB, EBuildResult::Ok)
		<< "the premise: the other request was served between: " << state->B.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 3u) << "two for this request, one for the other";
	EXPECT_TRUE(CExternalTools::Get().GetStatus("Blender").bAvailable) << "one failure in a row: still available";
	ResetToolBridgeTestHooks();
}

// Decision 38: a Reconfigure to another executable while a request of the old one runs - the old request's identity names
// its own executable, and it never overwrites the new status nor moves the generation. Seen failing: before, the old
// request's answer published its identity and executable over the new status.
TEST_F(BlenderBridgeTest, ARequestOfAnExecutableReconfiguredAwayLeavesTheNewStatus)
{
	const std::filesystem::path exe = platform::GetExecutablePath();
	const std::filesystem::path link = Dir / "bin-link";   // another path to the same executable, its DLLs beside it
	ASSERT_TRUE(test::discovery::MakeJunction(link, exe.parent_path()));
	struct SJunction
	{
		std::filesystem::path Link;
		~SJunction () { test::discovery::RemoveJunction(Link); }
	} const junction { link };
	CExternalTools& tools = CExternalTools::Get();
	const SToolStatus before = tools.GetStatus("Blender");
	ASSERT_TRUE(before.bAvailable) << before.Reason.CStr();
	SToolResult old;
	EBuildResult answer = EBuildResult::Failed;
	Fake->Set("hold-exports", "1");   // the old request runs until the Reconfigure is done (log decision 22)
	std::jthread caller([&] () { answer = Run(old); });
	const test::SReleaseOnExit release { *Fake, {} };   // a failed assertion lets the held export go before the join
	ASSERT_TRUE(Fake->WaitHeld(1u));
	SToolLocatorRoots roots = Fake->MakeRoots();
	roots.ExeOverride = link / exe.filename();
	roots.Versions = { { roots.ExeOverride, platform::SFileVersion { 4u, 5u, 0u, 0u } } };
	tools.SetLocatorRootsForTest(roots);
	const SToolStatus reconfigured = tools.GetStatus("Blender");
	ASSERT_TRUE(reconfigured.bAvailable) << reconfigured.Reason.CStr();
	ASSERT_NE(reconfigured.Exe, before.Exe) << "the premise: another executable";
	Fake->ReleaseAll();
	caller.join();
	ASSERT_EQ(answer, EBuildResult::Ok) << old.Log.CStr();
	EXPECT_EQ(old.Identity.Exe, before.Exe) << "the old request's identity names its own executable";
	const SToolStatus after = tools.GetStatus("Blender");
	EXPECT_EQ(after.Exe, reconfigured.Exe) << "the old request did not overwrite the new status";
	EXPECT_EQ(after.Generation, reconfigured.Generation);
}

// Decision 18 with decision 38: a start that fails after the tool was reconfigured says nothing of the new configuration:
// one failure of the old one and one of the new make no two in a row, and the tool stays available. Seen failing: before,
// the two made the new configuration unavailable.
TEST_F(BlenderBridgeTest, AStartFailureOfAConfigurationReconfiguredAwayDoesNotCountAgainstTheNewOne)
{
	Fake->Set("exit-before-hello", "1");
	test::CFakeBlender other(Dir / "control-other");
	other.Set("exit-before-hello", "1");
	struct SState
	{
		std::atomic<bool> bDone = false;
		test::CFakeBlender* Other = nullptr;
	};
	const auto state = std::make_shared<SState>();
	state->Other = &other;
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 3000u;
	hooks.OnSpawned = [state] (uint32, FStringView)
	{
		if (!state->bDone.exchange(true))
		{
			// The first start is under way: the tool is reconfigured (the other fake's arguments).
			CExternalTools::Get().SetLocatorRootsForTest(state->Other->MakeRoots());
		}
	};
	SetToolBridgeTestHooks(std::move(hooks));
	SToolResult result;
	EXPECT_EQ(Run(result), EBuildResult::Failed) << "its first start and its retry, one of each configuration, fail";
	EXPECT_FALSE(result.bCrashed);
	EXPECT_EQ(Fake->GetStarts(), 1u);
	EXPECT_EQ(other.GetStarts(), 1u) << "the retry ran the new configuration";
	EXPECT_TRUE(CExternalTools::Get().GetStatus("Blender").bAvailable)
		<< "one failure of the new configuration: still available";
	ResetToolBridgeTestHooks();
}

// Decision 18: a hello that lacks exporter arguments is a start failure; twice, and the tool is unavailable, the list in
// its reason.
TEST_F(BlenderBridgeTest, MissingExporterArgumentsMakeTheToolUnavailableWithTheList)
{
	Fake->Set("missing", "export_keep_originals,will_save_settings");
	SToolResult result;
	EXPECT_EQ(Run(result), EBuildResult::Failed);
	EXPECT_EQ(Fake->GetStarts(), 2u);
	const SToolStatus status = CExternalTools::Get().GetStatus("Blender");
	EXPECT_FALSE(status.bAvailable);
	EXPECT_TRUE(status.Reason.Contains("lacks export_keep_originals, will_save_settings")) << status.Reason.CStr();
	EXPECT_TRUE(status.Reason.StartsWith("Blender at ")) << status.Reason.CStr();
	EXPECT_EQ(Counters().Kills, 0u) << "a refused hello's process exits on its pipe's EOF";
}

// The cross-piece fix bridge-2: a start that never connects fails at its connect wait and its process is killed at once,
// the kill counted - no exit wait: a process that never opened its pipe cannot read its EOF - and so is its retry's. Only a
// refused hello gets the exit wait (the case above: no kill). The seam shortens the connect wait to 2 s and keeps decision
// 18's 10 s exit wait. Seen failing under the code of 290572ee (every failed start with its process running given the exit
// wait, its kill not counted): 24.1 s, Kills 0.
TEST_F(BlenderBridgeTest, AStartThatNeverConnectsIsKilledAtItsConnectWaitWithoutTheExitWait)
{
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 10000u;
	hooks.StartWaitMs = 2000u;
	SetToolBridgeTestHooks(std::move(hooks));
	Fake->Set("connect-delay-ms", "600000");   // it never opens its pipe
	SToolResult result;
	const auto started = std::chrono::steady_clock::now();
	EXPECT_EQ(Run(result), EBuildResult::Failed);
	const auto took = std::chrono::steady_clock::now() - started;
	EXPECT_LT(took, 12s) << "two connect waits of 2 s, each process killed at once, not after a 10 s exit wait";
	EXPECT_GE(took, 4s) << "each start waited its connect";
	EXPECT_TRUE(result.Log.Contains("did not connect to its pipe within 2 s")) << result.Log.CStr();
	EXPECT_FALSE(result.bCrashed);
	EXPECT_EQ(Counters().Starts, 2u);
	EXPECT_EQ(Counters().StartFailures, 2u);
	EXPECT_EQ(Counters().Kills, 2u) << "each start's process killed, and the kill counted";
	EXPECT_FALSE(CExternalTools::Get().GetStatus("Blender").bAvailable) << "two start failures";
	Fake->Set("connect-delay-ms", "");
}

// Decision 18: a hang is killed at ToolTimeoutSec and fails without a retry; the next request starts a fresh process.
TEST_F(BlenderBridgeTest, AHangIsKilledAtTheTimeoutWithoutARetry)
{
	Configure(1u, 300u, 1u);
	Fake->Set("hang-exports", "1");
	SToolResult result;
	const auto started = std::chrono::steady_clock::now();
	EXPECT_EQ(Run(result), EBuildResult::Failed);
	EXPECT_LT(std::chrono::steady_clock::now() - started, 15s);
	EXPECT_FALSE(result.bCrashed);
	EXPECT_TRUE(result.Log.Contains("did not answer within 1 s")) << result.Log.CStr();
	EXPECT_TRUE(result.Log.Contains("fake-blender: exporting")) << "its last lines: " << result.Log.CStr();
	EXPECT_EQ(Counters().Timeouts, 1u);
	EXPECT_EQ(Counters().Kills, 1u);
	EXPECT_EQ(Counters().Retries, 0u);
	EXPECT_EQ(Fake->GetStarts(), 1u) << "not retried";
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 2u) << "the next request starts a fresh process";
	EXPECT_TRUE(CExternalTools::Get().GetStatus("Blender").bAvailable);
}

// Decision 18: IdleExitSec after its last reply the pipe closes and the process exits on that EOF (no kill), its
// directories go; the next request starts one again.
TEST_F(BlenderBridgeTest, AnIdleProcessExitsAtItsDeadline)
{
	Configure(1u, 1u);
	SToolResult result;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	const std::optional<uint64> id = Fake->WaitAnyExporting(0ms);
	ASSERT_TRUE(id.has_value());
	const std::optional<uint32> pid = Fake->WaitExporting(*id);
	ASSERT_TRUE(pid.has_value());
	EXPECT_TRUE(platform::IsProcessAlive(*pid));
	const auto replied = std::chrono::steady_clock::now();
	ASSERT_TRUE(WaitGone(*pid));
	EXPECT_GE(std::chrono::steady_clock::now() - replied, 500ms) << "not before its idle time";
	EXPECT_EQ(Counters().Kills, 0u) << "it exited on EOF";
	// exists' error_code form: a folder whose delete is pending answers "access denied" (the wait goes on), never an exception.
	EXPECT_TRUE(test::WaitUntil([&]
	{
		std::error_code ec;
		return !std::filesystem::exists(HostDir(Ddc), ec) && !ec;
	}, 10s)) << "its directories went";
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 2u);
}

// Decision 18 [69]: a request made while the idle close holds the dispatch lock starts a new process and is served, with no
// retry (the closing process is never given a request).
TEST_F(BlenderBridgeTest, ARequestMadeAtTheIdleCloseStartsANewProcessAndIsServed)
{
	Configure(1u, 1u);
	// Shared with the hooks, which the bridge's threads may still hold after this body ends.
	struct SRace
	{
		std::atomic<bool> bTaken = false;
		std::atomic<bool> bStarted = false;   // Racer is set
		std::mutex Mutex;
		std::condition_variable Wake;
		bool bEntered = false;
		SToolResult Raced;
		EBuildResult Answer = EBuildResult::Failed;
		std::jthread Racer;
	};
	const auto race = std::make_shared<SRace>();
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 3000u;
	hooks.OnRunEntered = [race] ()
	{
		const std::lock_guard lock(race->Mutex);
		race->bEntered = true;
		race->Wake.notify_all();
	};
	hooks.OnIdleClose = [this, race] ()
	{
		if (race->bTaken.exchange(true))
		{
			return;
		}
		{
			const std::lock_guard lock(race->Mutex);
			race->bEntered = false;
		}
		race->Racer = std::jthread([this, race] () { race->Answer = Run(race->Raced); });
		race->bStarted = true;
		// The request has entered Run and is about to wait for the dispatch lock this close holds.
		std::unique_lock lock(race->Mutex);
		race->Wake.wait_for(lock, 10s, [&] { return race->bEntered; });
	};
	SetToolBridgeTestHooks(std::move(hooks));
	SToolResult result;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	ASSERT_TRUE(test::WaitUntil([&] { return race->bTaken.load(); }, 60s)) << "the idle close came";
	ASSERT_TRUE(test::WaitUntil([&] { return race->bStarted.load(); }, 60s));
	race->Racer.join();
	ResetToolBridgeTestHooks();
	EXPECT_EQ(race->Answer, EBuildResult::Ok) << race->Raced.Log.CStr();
	EXPECT_FALSE(race->Raced.bCrashed);
	EXPECT_EQ(Counters().Retries, 0u) << "the closing process was never given the request";
	EXPECT_EQ(Fake->GetStarts(), 2u) << "a new process served it";
	EXPECT_EQ(Counters().Kills, 0u);
}

// Decision 18 [53]: a process that ignores EOF is killed after the exit wait (here shortened to 0.5 s).
TEST_F(BlenderBridgeTest, AProcessThatIgnoresEofIsKilledAfterTheExitWait)
{
	Configure(1u, 1u);
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 500u;
	SetToolBridgeTestHooks(std::move(hooks));
	Fake->Set("ignore-eof", "1");
	SToolResult result;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	const std::optional<uint32> pid = Fake->WaitExporting(Fake->WaitAnyExporting(0ms).value_or(0u));
	ASSERT_TRUE(pid.has_value());
	ASSERT_TRUE(WaitGone(*pid));
	EXPECT_TRUE(test::WaitUntil([] { return CExternalTools::Get().GetCounters().Kills == 1u; }, 5s))
		<< "killed past its wait";
}

// Decision 18 [53]: the exit wait after an idle close is each process's own, from its close: two idle processes that
// ignore EOF are both killed one exit wait after they were closed, not one after the other (the idle thread never blocks
// on a process's exit). Seen failing: before, the idle thread waited for each in turn, and the second died a whole exit
// wait after the first (both gone 4 s after the first close).
TEST_F(BlenderBridgeTest, IdleProcessesThatIgnoreEofAreEachKilledOneExitWaitAfterTheirClose)
{
	Configure(2u, 1u);
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 2000u;
	SetToolBridgeTestHooks(std::move(hooks));
	Fake->Set("ignore-eof", "1");
	Fake->Set("hold-exports", "1,2");   // both in flight at once, so two processes (log decision 22: not a delay)
	SToolResult a;
	SToolResult b;
	EBuildResult answerA = EBuildResult::Failed;
	EBuildResult answerB = EBuildResult::Failed;
	{
		std::jthread first([&] () { answerA = Run(a); });
		std::jthread second([&] () { answerB = Run(b); });
		const test::SReleaseOnExit release { *Fake, {} };   // a failed assertion lets the held exports go before the joins
		ASSERT_TRUE(Fake->WaitHeld(2u)) << "two exports at once";
		Fake->ReleaseAll();
	}
	ASSERT_EQ(answerA, EBuildResult::Ok) << a.Log.CStr();
	ASSERT_EQ(answerB, EBuildResult::Ok) << b.Log.CStr();
	const std::vector<test::SFakeBlenderSpan> spans = Fake->GetSpans();
	ASSERT_EQ(spans.size(), 2u);
	ASSERT_NE(spans[0].ProcessId, spans[1].ProcessId) << "the premise: two processes";
	ASSERT_TRUE(test::WaitUntil(
		[&] () { return Fake->WaitEof(spans[0].ProcessId, 0ms) || Fake->WaitEof(spans[1].ProcessId, 0ms); }, 30s));
	const auto firstClose = std::chrono::steady_clock::now();
	ASSERT_TRUE(WaitGone(spans[0].ProcessId, 30s));
	ASSERT_TRUE(WaitGone(spans[1].ProcessId, 30s));
	const auto bothGone = std::chrono::steady_clock::now();
	EXPECT_LT(bothGone - firstClose, 2900ms) << "each was killed one exit wait (2 s) after its own close";
	EXPECT_GE(bothGone - firstClose, 1500ms) << "not before its exit wait";
	EXPECT_TRUE(test::WaitUntil([] { return CExternalTools::Get().GetCounters().Kills == 2u; }, 5s));
	Fake->Set("ignore-eof", "");
}


namespace
{
// A process its kill cannot end (stuck in the kernel), for the cases below (the cross-piece fix bridge-1). The gate holds
// such processes until the case releases it; Kills counts their kills.
struct SStuckGate
{
	std::mutex Mutex;
	std::condition_variable Wake;
	bool bReleased = false;
	std::atomic<uint32> Kills { 0u };
	std::mutex IdsMutex;
	std::vector<uint32> Ids;   // the stuck processes, in start order

	void Release ()
	{
		{
			const std::lock_guard lock(Mutex);
			bReleased = true;
		}
		Wake.notify_all();
	}

	[[nodiscard]] std::vector<uint32> GetIds ()
	{
		const std::lock_guard lock(IdsMutex);
		return Ids;
	}
};


// Around a real process (the fake Blender): Kill ends the real one - nothing of it is left - and returns at once, as the
// platform's Kill returns after its 30 s, but this one still runs until the gate is released: IsRunning true, WaitExit
// nullopt after its timeout (never, for UINT32_MAX).
class CStuckProcess final : public platform::IToolProcess
{
public:
	CStuckProcess (std::unique_ptr<platform::IToolProcess> InReal, std::shared_ptr<SStuckGate> InGate)
		: Real(std::move(InReal))
		, Gate(std::move(InGate))
	{}

	[[nodiscard]] virtual uint32 GetId () const override { return Real->GetId(); }

	[[nodiscard]] virtual bool IsRunning () const override
	{
		{
			const std::lock_guard lock(Gate->Mutex);
			if (!Gate->bReleased)
			{
				return true;
			}
		}
		return Real->IsRunning();
	}

	virtual std::optional<int32> WaitExit (uint32 TimeoutMs) override
	{
		{
			std::unique_lock lock(Gate->Mutex);
			const auto released = [this] { return Gate->bReleased; };
			if (TimeoutMs == UINT32_MAX)
			{
				Gate->Wake.wait(lock, released);
			}
			else if (!Gate->Wake.wait_for(lock, std::chrono::milliseconds(TimeoutMs), released))
			{
				return std::nullopt;
			}
		}
		return Real->WaitExit(TimeoutMs);
	}

	virtual void Kill () override
	{
		Real->Kill();
		Gate->Kills.fetch_add(1u);
	}

	virtual void TakeLines (platform::EToolStream Stream, std::vector<FString>& Out) override
	{
		Real->TakeLines(Stream, Out);
	}

private:
	std::unique_ptr<platform::IToolProcess> Real;
	std::shared_ptr<SStuckGate> Gate;
};


// The hooks that make the first Stuck processes the bridge starts stuck (every one for 0).
SToolBridgeTestHooks MakeStuckHooks (const std::shared_ptr<SStuckGate>& Gate, uint32 ExitWaitMs, uint32 Stuck)
{
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = ExitWaitMs;
	hooks.WrapProcess =
		[Gate, Stuck] (std::unique_ptr<platform::IToolProcess> Process) -> std::unique_ptr<platform::IToolProcess>
	{
		const std::lock_guard lock(Gate->IdsMutex);
		if (Stuck != 0u && Gate->Ids.size() >= Stuck)
		{
			return Process;
		}
		Gate->Ids.push_back(Process->GetId());
		return std::make_unique<CStuckProcess>(std::move(Process), Gate);
	};
	return hooks;
}

// Runs Call on a thread of its own and waits up to Timeout for it to return: true when it did. Otherwise the gate is released
// (the stuck processes end, and so does whatever waits on them) and the thread joined, so a failing case ends.
bool ReturnsWithin (const std::function<void()>& Call, std::chrono::milliseconds Timeout, SStuckGate& Gate)
{
	std::promise<void> done;
	std::future<void> returned = done.get_future();
	std::jthread caller([&] ()
	{
		Call();
		done.set_value();
	});
	const bool bReturned = returned.wait_for(Timeout) == std::future_status::ready;
	if (!bReturned)
	{
		Gate.Release();
	}
	return bReturned;
}

// How many of Capture's errors say that process ProcessId was left running (ToolBridge.cpp's Finalize).
size_t CountLeftRunning (const test::CLogCapture& Capture, uint32 ProcessId)
{
	const FString text = FString::Format("its process {} did not end when it was killed", ProcessId);
	return static_cast<size_t>(std::count_if(
		Capture.GetEntries().begin(), Capture.GetEntries().end(), [&text] (const test::CLogCapture::SEntry& Entry)
	{
		return Entry.Level == log::ELevel::Error && Entry.Text.Contains(text.View());
	}));
}
}


// The cross-piece fix bridge-1: a process its kill cannot end (stuck in the kernel; the platform's Kill gives up after 30 s)
// never holds the worker that finalizes it: the hang's kill leaves it running, with an error naming it, the request fails
// as a hang at once, and the next request starts a process and is served. Seen failing at 290572ee (the watcher waited
// for the exit with no stop, and Finalize joined it): the Run did not return within 20 s, only once the gate let it go.
TEST_F(BlenderBridgeTest, AHungProcessThatOutlivesItsKillDoesNotHoldTheWorker)
{
	Configure(1u, 300u, 1u);
	Fake->Set("hang-exports", "1");
	const auto gate = std::make_shared<SStuckGate>();
	SetToolBridgeTestHooks(MakeStuckHooks(gate, 3000u, 1u));
	test::CLogCapture capture;
	SToolResult result;
	EBuildResult answer = EBuildResult::Ok;
	EXPECT_TRUE(ReturnsWithin([&] () { answer = Run(result); }, 20s, *gate))
		<< "the worker is held by the process its kill did not end";
	EXPECT_EQ(answer, EBuildResult::Failed);
	EXPECT_TRUE(result.Log.Contains("did not answer within 1 s")) << result.Log.CStr();
	EXPECT_EQ(gate->Kills.load(), 1u);
	EXPECT_EQ(Counters().Kills, 1u);
	EXPECT_EQ(Counters().Timeouts, 1u);
	ASSERT_EQ(Run(result), EBuildResult::Ok) << "the next request starts a process: " << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 2u);
	CExternalTools::Get().Shutdown();   // no thread of the bridge logs any more: the capture is read below
	gate->Release();
	const std::vector<uint32> stuck = gate->GetIds();
	ASSERT_EQ(stuck.size(), 1u);
	EXPECT_EQ(CountLeftRunning(capture, stuck[0]), 1u) << "an error names the process left running";
}

// The cross-piece fix bridge-1: nor the idle thread, nor Shutdown. An idle process that its kill past the exit wait did not
// end is left running with an error, the idle thread goes on, and a Shutdown that finalizes another such process returns
// within seconds. Seen failing at 290572ee: the idle thread stayed in its join, so Shutdown (joining that thread) did not
// return within 20 s, only once the gate let the processes go.
TEST_F(BlenderBridgeTest, AnIdleProcessThatOutlivesItsKillHoldsNeitherTheIdleThreadNorShutdown)
{
	Configure(1u, 1u);
	const auto gate = std::make_shared<SStuckGate>();
	SetToolBridgeTestHooks(MakeStuckHooks(gate, 500u, 0u));
	test::CLogCapture capture;
	SToolResult result;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	// Closed 1 s after its reply, then killed 0.5 s later, past its exit wait: the kill leaves it running.
	EXPECT_TRUE(test::WaitUntil([&] { return gate->Kills.load() >= 1u; }, 20s))
		<< "the idle thread killed it past its exit wait";
	Configure(1u, 300u);
	ASSERT_EQ(Run(result), EBuildResult::Ok) << "a new process serves the next request: " << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 2u);
	EXPECT_TRUE(ReturnsWithin([] () { CExternalTools::Get().Shutdown(); }, 20s, *gate))
		<< "Shutdown is held by a process its kill did not end";
	EXPECT_EQ(gate->Kills.load(), 2u) << "Shutdown killed the second past its exit wait";
	gate->Release();
	const std::vector<uint32> stuck = gate->GetIds();
	ASSERT_EQ(stuck.size(), 2u);
	EXPECT_EQ(CountLeftRunning(capture, stuck[0]), 1u) << "the idle thread's";
	EXPECT_EQ(CountLeftRunning(capture, stuck[1]), 1u) << "Shutdown's";
}


namespace
{
// Around a real process (the fake Blender): its exit is reported Delay after the real one ended, as a tool that closed its
// pipe and still runs its own exit (Blender after frt_export.py's pipe closed). A kill reports it at once, and is counted.
class CLateExitProcess final : public platform::IToolProcess
{
public:
	using FClock = std::chrono::steady_clock;

	CLateExitProcess (
		std::unique_ptr<platform::IToolProcess> InReal,
		std::chrono::milliseconds InDelay,
		std::shared_ptr<std::atomic<uint32>> InKills)
		: Real(std::move(InReal))
		, Delay(InDelay)
		, Kills(std::move(InKills))
	{}

	[[nodiscard]] virtual uint32 GetId () const override { return Real->GetId(); }

	[[nodiscard]] virtual bool IsRunning () const override { return Real->IsRunning() || FClock::now() < ReportAt(); }

	virtual std::optional<int32> WaitExit (uint32 TimeoutMs) override
	{
		const FClock::time_point deadline =
			TimeoutMs == UINT32_MAX ? FClock::time_point::max() : FClock::now() + std::chrono::milliseconds(TimeoutMs);
		const std::optional<int32> code = Real->WaitExit(TimeoutMs);
		if (!code)
		{
			return std::nullopt;
		}
		const FClock::time_point at = ReportAt();
		if (at > deadline)
		{
			std::this_thread::sleep_until(deadline);
			return std::nullopt;
		}
		std::this_thread::sleep_until(at);
		return code;
	}

	virtual void Kill () override
	{
		{
			const std::lock_guard lock(Mutex);
			bKilled = true;
		}
		Kills->fetch_add(1u);
		Real->Kill();
	}

	virtual void TakeLines (platform::EToolStream Stream, std::vector<FString>& Out) override
	{
		Real->TakeLines(Stream, Out);
	}

private:
	// When its exit is reported: Delay after the real exit was first seen, at once once killed; the far future while the
	// real one runs.
	[[nodiscard]] FClock::time_point ReportAt () const
	{
		const std::lock_guard lock(Mutex);
		if (bKilled)
		{
			return FClock::time_point::min();
		}
		if (!ExitSeen)
		{
			if (Real->IsRunning())
			{
				return FClock::time_point::max();
			}
			ExitSeen = FClock::now();
		}
		return *ExitSeen + Delay;
	}

	std::unique_ptr<platform::IToolProcess> Real;
	std::chrono::milliseconds Delay;
	std::shared_ptr<std::atomic<uint32>> Kills;
	mutable std::mutex Mutex;
	mutable std::optional<FClock::time_point> ExitSeen;
	bool bKilled = false;
};
}


// The review of XF1 (lifetimes, finding 1): a tool whose pipe closes before its hello is ending on its own (frt_export.py's
// pipe closes when an error before its hello unwinds, and Blender then runs its own exit): it gets the exit wait, not a
// kill - here processes whose exit comes 1 s after their pipe closed, twice - and its two start failures make the tool
// unavailable with no kill counted. Seen failing with only a refused hello given the exit wait (XF1's 5bd30e2d): both
// processes killed, Kills 2.
TEST_F(BlenderBridgeTest, AToolWhosePipeClosesBeforeItsHelloGetsTheExitWaitNotAKill)
{
	Fake->Set("exit-before-hello", "1,2");
	const auto kills = std::make_shared<std::atomic<uint32>>(0u);
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 10000u;
	hooks.WrapProcess =
		[kills] (std::unique_ptr<platform::IToolProcess> Process) -> std::unique_ptr<platform::IToolProcess>
	{
		return std::make_unique<CLateExitProcess>(std::move(Process), 1000ms, kills);
	};
	SetToolBridgeTestHooks(std::move(hooks));
	SToolResult result;
	const auto started = std::chrono::steady_clock::now();
	EXPECT_EQ(Run(result), EBuildResult::Failed);
	EXPECT_LT(std::chrono::steady_clock::now() - started, 10s)
		<< "each process's own exit awaited (about 1 s), not the whole exit wait";
	EXPECT_TRUE(result.Log.Contains("before its hello")) << result.Log.CStr();
	EXPECT_FALSE(result.bCrashed);
	EXPECT_EQ(Fake->GetStarts(), 2u);
	EXPECT_EQ(Counters().StartFailures, 2u);
	EXPECT_EQ(kills->load(), 0u) << "a process ending on its own is not killed";
	EXPECT_EQ(Counters().Kills, 0u);
	EXPECT_FALSE(CExternalTools::Get().GetStatus("Blender").bAvailable) << "two start failures";
	Fake->Set("exit-before-hello", "");
}


namespace
{
// Around a real process: once the real one has exited, WaitExit says nullopt - as when the code of a signalled process
// cannot be read (GetExitCodeProcess failing) - until the gate is released, waiting up to its timeout for that; IsRunning
// says what the real one does. Kill is the real one's, counted.
class CNoExitCodeProcess final : public platform::IToolProcess
{
public:
	CNoExitCodeProcess (std::unique_ptr<platform::IToolProcess> InReal, std::shared_ptr<SStuckGate> InGate)
		: Real(std::move(InReal))
		, Gate(std::move(InGate))
	{}

	[[nodiscard]] virtual uint32 GetId () const override { return Real->GetId(); }
	[[nodiscard]] virtual bool IsRunning () const override { return Real->IsRunning(); }

	virtual std::optional<int32> WaitExit (uint32 TimeoutMs) override
	{
		const auto started = std::chrono::steady_clock::now();
		const std::optional<int32> code = Real->WaitExit(TimeoutMs);
		if (!code)
		{
			return std::nullopt;
		}
		std::unique_lock lock(Gate->Mutex);
		const auto released = [this] { return Gate->bReleased; };
		if (TimeoutMs == UINT32_MAX)
		{
			Gate->Wake.wait(lock, released);
		}
		else if (!Gate->Wake.wait_until(lock, started + std::chrono::milliseconds(TimeoutMs), released))
		{
			return std::nullopt;
		}
		return code;
	}

	virtual void Kill () override
	{
		Real->Kill();
		Gate->Kills.fetch_add(1u);
	}

	virtual void TakeLines (platform::EToolStream Stream, std::vector<FString>& Out) override
	{
		Real->TakeLines(Stream, Out);
	}

private:
	std::unique_ptr<platform::IToolProcess> Real;
	std::shared_ptr<SStuckGate> Gate;
};


// How many of Capture's errors say that some process was left running.
size_t CountAnyLeftRunning (const test::CLogCapture& Capture)
{
	return static_cast<size_t>(std::count_if(
		Capture.GetEntries().begin(), Capture.GetEntries().end(), [] (const test::CLogCapture::SEntry& Entry)
	{
		return Entry.Level == log::ELevel::Error && Entry.Text.Contains("did not end when it was killed");
	}));
}
}


// The review of XF1 (lifetimes, finding 2): a process that has exited but whose exit code cannot be read (WaitExit nullopt
// from a process no longer running) ends its exit watcher all the same, so the Shutdown that finalizes it returns, and
// nothing says it was left running. Seen failing with the watcher looping on WaitExit alone (XF1's f01af61f): Shutdown did
// not return within 20 s, only once the gate let the exit code through.
TEST_F(BlenderBridgeTest, AProcessWhoseExitCodeCannotBeReadEndsItsWatcherAllTheSame)
{
	const auto gate = std::make_shared<SStuckGate>();
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 3000u;
	hooks.WrapProcess =
		[gate] (std::unique_ptr<platform::IToolProcess> Process) -> std::unique_ptr<platform::IToolProcess>
	{
		return std::make_unique<CNoExitCodeProcess>(std::move(Process), gate);
	};
	SetToolBridgeTestHooks(std::move(hooks));
	test::CLogCapture capture;
	SToolResult result;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_TRUE(ReturnsWithin([] () { CExternalTools::Get().Shutdown(); }, 20s, *gate))
		<< "Shutdown is held by the watcher of a process that exited";
	gate->Release();
	EXPECT_EQ(CountAnyLeftRunning(capture), 0u) << "it ended: nothing was left running";
}

// The review of XF1 (Codex, finding 3): an Abort that comes while a process is spawned has it killed once, by its start's
// Finalize - a process the system cannot end (the platform's Kill gives up after 30 s) is not tried a second time - and
// the kill counted once; the request is cancelled. Seen failing with the start killing it itself first (290572ee, and XF1
// before this fix): two kills, Kills 2.
TEST_F(BlenderBridgeTest, AnAbortWhileAProcessIsSpawnedKillsItOnce)
{
	const auto gate = std::make_shared<SStuckGate>();
	struct SSteps
	{
		std::atomic<bool> bWrapped { false };
		std::promise<void> Spawned;
		std::promise<void> Aborted;
		std::shared_future<void> AbortedSeen;
	};
	const auto steps = std::make_shared<SSteps>();
	steps->AbortedSeen = steps->Aborted.get_future().share();
	std::future<void> spawned = steps->Spawned.get_future();
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 3000u;
	hooks.WrapProcess =
		[gate, steps] (std::unique_ptr<platform::IToolProcess> Process) -> std::unique_ptr<platform::IToolProcess>
	{
		if (steps->bWrapped.exchange(true))
		{
			return Process;
		}
		{
			const std::lock_guard lock(gate->IdsMutex);
			gate->Ids.push_back(Process->GetId());
		}
		// The test's thread aborts now, after the spawn and before the start looks at the abort.
		steps->Spawned.set_value();
		steps->AbortedSeen.wait();
		return std::make_unique<CStuckProcess>(std::move(Process), gate);
	};
	SetToolBridgeTestHooks(std::move(hooks));
	test::CLogCapture capture;
	SToolResult result;
	EBuildResult answer = EBuildResult::Ok;
	std::jthread worker([&] () { answer = Run(result); });
	const bool bSpawned = spawned.wait_for(60s) == std::future_status::ready;
	if (bSpawned)
	{
		CExternalTools::Get().AbortRunning();
	}
	steps->Aborted.set_value();
	worker.join();
	ASSERT_TRUE(bSpawned) << "no process was spawned";
	EXPECT_EQ(answer, EBuildResult::Cancelled) << result.Log.CStr();
	EXPECT_EQ(gate->Kills.load(), 1u) << "one kill of the process the abort found starting";
	EXPECT_EQ(Counters().Kills, 1u);
	EXPECT_EQ(Counters().Starts, 1u) << "nothing started after the abort";
	CExternalTools::Get().Shutdown();   // no thread of the bridge logs any more: the capture is read below
	gate->Release();
	const std::vector<uint32> stuck = gate->GetIds();
	ASSERT_EQ(stuck.size(), 1u);
	EXPECT_EQ(CountLeftRunning(capture, stuck[0]), 1u) << "an error names the process left running";
}

// Decision 18 [36]: AbortRunning ends an export in flight within a second; Run answers Cancelled, the process was killed,
// nothing is retried.
TEST_F(BlenderBridgeTest, AbortRunningCancelsAnExportInFlightWithinASecond)
{
	Fake->Set("hold-exports", "1");   // in flight until the abort (log decision 22: not a delay)
	SToolResult result;
	EBuildResult answer = EBuildResult::Ok;
	std::chrono::steady_clock::time_point returned;
	std::atomic<bool> bReturned = false;
	std::jthread caller([&] ()
	{
		answer = Run(result);
		returned = std::chrono::steady_clock::now();
		bReturned = true;
	});
	const test::SReleaseOnExit release { *Fake, {} };   // a failed assertion lets the held export go before the join
	ASSERT_TRUE(Fake->WaitHeld(1u));
	const auto aborted = std::chrono::steady_clock::now();
	CExternalTools::Get().AbortRunning();
	// An abort that left the request running (the regression this case is for) fails below at once: the hold is let go.
	(void)test::WaitUntil([&] { return bReturned.load(); }, 10s);
	Fake->ReleaseAll();
	caller.join();
	EXPECT_EQ(answer, EBuildResult::Cancelled) << result.Log.CStr();
	EXPECT_LT(returned - aborted, 1s);
	EXPECT_EQ(Counters().Kills, 1u);
	EXPECT_EQ(Counters().Retries, 0u);
	EXPECT_EQ(Fake->GetStarts(), 1u) << "nothing retried";
	EXPECT_TRUE(CExternalTools::Get().GetStatus("Blender").bAvailable);
	ASSERT_EQ(Run(result), EBuildResult::Ok) << "an abort is not sticky: " << result.Log.CStr();
}

// Decision 18 [36]: a hard cancel that comes after the reply arrived but before Run took its result ends the request too:
// Run answers Cancelled with no files, so nothing of an aborted request is committed; the next request runs. Seen failing:
// before the fix Run answered Ok with the export's three files.
TEST_F(BlenderBridgeTest, AnAbortAfterTheReplyBeforeItsResultWasTakenCancelsIt)
{
	const auto aborted = std::make_shared<std::atomic<bool>>(false);
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 3000u;
	hooks.OnReplied = [aborted] (uint32)
	{
		if (!aborted->exchange(true))
		{
			CExternalTools::Get().AbortRunning();
		}
	};
	SetToolBridgeTestHooks(std::move(hooks));
	SToolResult result;
	EXPECT_EQ(Run(result), EBuildResult::Cancelled) << result.Log.CStr();
	EXPECT_TRUE(result.Files.empty());
	EXPECT_TRUE(aborted->load()) << "the premise: the hook aborted";
	EXPECT_EQ(Counters().Retries, 0u);
	EXPECT_TRUE(CExternalTools::Get().GetStatus("Blender").bAvailable);
	ASSERT_EQ(Run(result), EBuildResult::Ok) << "an abort is not sticky: " << result.Log.CStr();
	EXPECT_EQ(result.Files.size(), 3u);
}

// Decision 18 [36]: a hard cancel is at once even while a request waits for an old process to exit: a fresh request
// (decision 24) on a one-process bridge closes the idle process that served, and when that process ignores EOF the abort
// ends the wait (it kills the process), and no process is started after it. Seen failing: before, the request waited out
// the 10 s exit wait, then started a process only to kill it (starts 2).
TEST_F(BlenderBridgeTest, AnAbortEndsARequestThatWaitsForAnOldProcessToExit)
{
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 10000u;
	SetToolBridgeTestHooks(std::move(hooks));
	Fake->Set("ignore-eof", "1");
	SToolResult result;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	const std::optional<uint32> pid = Fake->WaitExporting(Fake->WaitAnyExporting(0ms).value_or(0u));
	ASSERT_TRUE(pid.has_value());
	EBuildResult answer = EBuildResult::Ok;
	std::chrono::steady_clock::time_point returned;
	std::jthread caller([&] ()
	{
		answer = Run(result, 0u, false, true);
		returned = std::chrono::steady_clock::now();
	});
	ASSERT_TRUE(Fake->WaitEof(*pid)) << "the premise: the fresh request closed the old process";
	const auto aborted = std::chrono::steady_clock::now();
	CExternalTools::Get().AbortRunning();
	caller.join();
	EXPECT_EQ(answer, EBuildResult::Cancelled) << result.Log.CStr();
	EXPECT_LT(returned - aborted, 1s) << "not after the old process's exit wait";
	EXPECT_EQ(Counters().Starts, 1u) << "nothing started after the abort";
	EXPECT_TRUE(WaitGone(*pid, 5s)) << "the abort ended the process that ignored EOF";
	Fake->Set("ignore-eof", "");
	ASSERT_EQ(Run(result), EBuildResult::Ok) << "an abort is not sticky: " << result.Log.CStr();
}


namespace
{
SToolRequest MakeWarmUpRequest (const std::filesystem::path& Source, uint32 DelayMs = 0u)
{
	SToolRequest request = MakeRequest(Source, DelayMs);
	request.bWarmUpIfFresh = true;
	return request;
}
}


// Decision 24's warm-up (SToolRequest::bWarmUpIfFresh): a request that takes a fresh process - one that only said its hello
// (EnsureIdentity), or one it starts - exports twice on it and answers the second: the fake's two exports in one process, the
// counters' two exports and no other start, the answer's bytes the second export's (the fake writes its export number), the
// answer's log its own request's lines after the warm-up's note, and both request directories gone. Seen failing with the flag
// ignored by the bridge (one export, the answer the first).
TEST_F(BlenderBridgeTest, AWarmUpRequestOnAFreshProcessExportsTwiceAndAnswersTheSecond)
{
	Fake->Set("nondeterministic", "1");   // each export's number in its export.gltf
	ASSERT_TRUE(CExternalTools::Get().EnsureIdentity("Blender").has_value())
		<< "a process that said its hello and served nothing";
	ASSERT_EQ(Fake->GetStarts(), 1u);
	SToolResult result;
	ASSERT_EQ(CExternalTools::Get().Run(MakeWarmUpRequest(Source), result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 1u) << "the hello's process took it";
	EXPECT_EQ(Fake->GetExports(), 2u) << "the warm-up, then the answer";
	EXPECT_EQ(Counters().Starts, 1u);
	EXPECT_EQ(Counters().Exports, 2u);
	EXPECT_EQ(Counters().Retries, 0u);
	const std::vector<test::SFakeBlenderSpan> spans = Fake->GetSpans();
	ASSERT_EQ(spans.size(), 2u);
	EXPECT_EQ(spans[0].ProcessId, spans[1].ProcessId) << "one process";
	ASSERT_EQ(result.Files.size(), 3u);
	EXPECT_TRUE(AsText(result.Files[1].Bytes).Contains("\"export\":2"))
		<< "the second export answers: " << AsText(result.Files[1].Bytes).CStr();
	EXPECT_TRUE(result.Log.StartsWith("Blender exported ")) << result.Log.CStr();
	EXPECT_TRUE(result.Log.Contains("(the determinism check's warm-up)")) << result.Log.CStr();
	EXPECT_TRUE(result.Log.Contains(FString::Format("a warning of request {}", spans[1].Id).View()))
		<< result.Log.CStr();
	EXPECT_FALSE(result.Log.Contains(FString::Format("a warning of request {}", spans[0].Id).View()))
		<< "the warm-up's own lines: " << result.Log.CStr();
	EXPECT_TRUE(ListNames(ProcessDirs(Ddc).at(0u) / "export").empty()) << "the warm-up's directory went too";

	// A process the request starts has served nothing either.
	CExternalTools::Get().Shutdown();
	ASSERT_EQ(CExternalTools::Get().Run(MakeWarmUpRequest(Source), result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 2u);
	EXPECT_EQ(Fake->GetExports(), 4u);
	EXPECT_EQ(Counters().Exports, 4u);
	EXPECT_TRUE(AsText(result.Files[1].Bytes).Contains("\"export\":4")) << AsText(result.Files[1].Bytes).CStr();
}

// Decision 24: on a process that has served a request the warm-up flag sends the request once - one export, no note. Seen
// failing with the warm-up made whatever the process served (three exports).
TEST_F(BlenderBridgeTest, AWarmUpRequestOnAServedProcessExportsOnce)
{
	SToolResult result;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	ASSERT_EQ(CExternalTools::Get().Run(MakeWarmUpRequest(Source), result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 1u);
	EXPECT_EQ(Fake->GetExports(), 2u) << "one each";
	EXPECT_EQ(Counters().Exports, 2u);
	EXPECT_FALSE(result.Log.Contains("warm-up")) << result.Log.CStr();
}

// Decision 18 with decision 24: a hard cancel during the warm-up ends the request - Cancelled within a second, its process
// killed, nothing retried, the answer's export never sent - and so does one that comes after the warm-up's reply and before
// the second send (the OnReplied hook); the next request runs. Seen failing with the abort epoch taken again after the
// warm-up (the abort after its reply was lost: the request restarted on a new process and answered Ok).
TEST_F(BlenderBridgeTest, AnAbortDuringOrAfterTheWarmUpCancelsTheRequest)
{
	Fake->Set("hold-exports", "1");   // the warm-up export, in flight until the abort
	SToolResult result;
	EBuildResult answer = EBuildResult::Ok;
	std::chrono::steady_clock::time_point returned;
	std::atomic<bool> bReturned = false;
	std::jthread caller([&] ()
	{
		answer = CExternalTools::Get().Run(MakeWarmUpRequest(Source), result);
		returned = std::chrono::steady_clock::now();
		bReturned = true;
	});
	const test::SReleaseOnExit release { *Fake, {} };   // a failed assertion lets the held export go before the join
	ASSERT_TRUE(Fake->WaitHeld(1u)) << "the warm-up export is in flight";
	const auto aborted = std::chrono::steady_clock::now();
	CExternalTools::Get().AbortRunning();
	// An abort that left the request running fails below at once: the hold is let go.
	(void)test::WaitUntil([&] { return bReturned.load(); }, 10s);
	Fake->ReleaseAll();
	caller.join();
	EXPECT_EQ(answer, EBuildResult::Cancelled) << result.Log.CStr();
	EXPECT_LT(returned - aborted, 1s);
	EXPECT_EQ(Fake->GetExports(), 1u) << "the answer's export was never sent";
	EXPECT_EQ(Counters().Exports, 0u);
	EXPECT_EQ(Counters().Kills, 1u);
	EXPECT_EQ(Counters().Retries, 0u);
	EXPECT_EQ(Fake->GetStarts(), 1u) << "nothing retried";

	const auto bAborted = std::make_shared<std::atomic<bool>>(false);
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 3000u;
	hooks.OnReplied = [bAborted] (uint32)
	{
		if (!bAborted->exchange(true))
		{
			CExternalTools::Get().AbortRunning();   // after the warm-up's reply, before the second send
		}
	};
	SetToolBridgeTestHooks(std::move(hooks));
	EXPECT_EQ(CExternalTools::Get().Run(MakeWarmUpRequest(Source), result), EBuildResult::Cancelled)
		<< result.Log.CStr();
	EXPECT_TRUE(bAborted->load()) << "the premise: the hook aborted";
	EXPECT_TRUE(result.Files.empty());
	EXPECT_EQ(Fake->GetStarts(), 2u);
	EXPECT_EQ(Fake->GetExports(), 2u) << "the warm-up's export alone: the second send never came";
	EXPECT_EQ(Counters().Retries, 0u);
	ResetToolBridgeTestHooks();
	ASSERT_EQ(Run(result), EBuildResult::Ok) << "an abort is not sticky: " << result.Log.CStr();
}

// Decision 18 with decision 24: a crash during the warm-up is a crash of the request - retried once in a fresh process,
// which warms up again (it has served nothing) and answers; a second crash, in the retry's warm-up, fails the request with
// bCrashed and both processes' last lines. Seen failing with the warm-up made only on a request's first process (the
// retry answered its first export: one export of the retry's process, Exports 1).
TEST_F(BlenderBridgeTest, ACrashDuringTheWarmUpIsTheRequestsCrashAndIsRetriedOnce)
{
	Fake->Set("crash-exports", "1");   // the fake's first export: the first process's warm-up
	SToolResult result;
	ASSERT_EQ(CExternalTools::Get().Run(MakeWarmUpRequest(Source), result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_FALSE(result.bCrashed);
	EXPECT_TRUE(result.Log.Contains("ended while it exported")) << result.Log.CStr();
	EXPECT_TRUE(result.Log.Contains("(the determinism check's warm-up)"))
		<< "the retry warmed up: " << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 2u);
	EXPECT_EQ(Fake->GetExports(), 3u) << "the crashed warm-up, the retry's warm-up and its answer";
	EXPECT_EQ(Counters().Retries, 1u);
	EXPECT_EQ(Counters().Exports, 2u) << "the retry's two replies";

	CExternalTools::Get().Shutdown();
	Fake->Set("crash-exports", "4,5");   // both warm-ups of the next request
	EXPECT_EQ(CExternalTools::Get().Run(MakeWarmUpRequest(Source), result), EBuildResult::Failed);
	EXPECT_TRUE(result.bCrashed) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 4u);
	EXPECT_EQ(Fake->GetExports(), 5u);
	EXPECT_TRUE(CExternalTools::Get().GetStatus("Blender").bAvailable) << "a crash is the file's, not the tool's";
}

// Decision 18 with decision 24 (XW's review): a process that ends right after its warm-up's reply - before the request is
// sent to it again - ended while it served this request (it exported the request's source), so it is the request's crash,
// whichever the bridge sees first, the end or its second write: retried once in a fresh process, which warms up again and
// answers; a second such end fails the request with bCrashed. The fake ends the process after the warm-up's reply
// (exit-after-exports), and the OnReplied hook waits for that end, so the second send always finds the process gone before
// it writes. Seen failing with that process taken for one found dead before the write (no retry counted, nothing in the
// answer's log; then Failed without bCrashed: "each process it took had ended before the request was written").
TEST_F(BlenderBridgeTest, AProcessThatEndsAfterItsWarmUpsReplyIsTheRequestsCrash)
{
	const std::filesystem::path control = Fake->GetControl();
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 3000u;
	hooks.OnReplied = [control] (uint32 ProcessId)
	{
		std::error_code ec;
		if (std::filesystem::exists(control / FString::Format("exit-after-{}", ProcessId).ToPath(), ec))
		{
			(void)WaitGone(ProcessId, 30s);   // ended before the bridge sends the request again
		}
	};
	SetToolBridgeTestHooks(std::move(hooks));
	Fake->Set("exit-after-exports", "1");   // the first process's warm-up
	SToolResult result;
	ASSERT_EQ(CExternalTools::Get().Run(MakeWarmUpRequest(Source), result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_FALSE(result.bCrashed);
	EXPECT_TRUE(result.Log.Contains("(the determinism check's warm-up), before the request was sent to it again"))
		<< result.Log.CStr();
	EXPECT_EQ(Counters().Retries, 1u) << "a crash's one retry";
	EXPECT_EQ(Fake->GetStarts(), 2u);
	EXPECT_EQ(Fake->GetExports(), 3u) << "the ended process's warm-up, the retry's warm-up and its answer";

	CExternalTools::Get().Shutdown();
	Fake->Set("exit-after-exports", "4,5");   // both warm-ups of the next request
	EXPECT_EQ(CExternalTools::Get().Run(MakeWarmUpRequest(Source), result), EBuildResult::Failed);
	EXPECT_TRUE(result.bCrashed) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 4u);
	EXPECT_EQ(Fake->GetExports(), 5u);
	EXPECT_TRUE(CExternalTools::Get().GetStatus("Blender").bAvailable) << "a crash is the file's, not the tool's";
}

// Decision 18 with decision 16 (log decision 31, S-Result request 4): an AbortRunning that comes while a process starts for
// EnsureIdentity's hello (the fake's hello held back by a long hello-delay-ms, which only the abort ends) ends that start at
// once: the bridge's EnsureIdentity answers false with an empty reason - so CExternalTools logs no "identity could not be
// had" - no start failure is counted, the tool stays available, and the next request starts a process and is served. Seen
// failing with an aborted start counted as a start failure (StartWithRetry's early return for an abort removed:
// StartFailures 1).
TEST_F(BlenderBridgeTest, AnAbortDuringAHelloStartEndsItWithoutAStartFailure)
{
	Fake->Set("hello-delay-ms", "600000");
	const auto spawned = std::make_shared<std::atomic<uint32>>(0u);
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 3000u;
	hooks.OnSpawned = [spawned] (uint32 ProcessId, FStringView) { spawned->store(ProcessId); };
	SetToolBridgeTestHooks(std::move(hooks));
	const auto waitHelloStart = [&] ()
	{
		return test::WaitUntil([&] { return spawned->load() != 0u; }, 60s) && Fake->WaitConnected(spawned->load());
	};

	// The bridge's own answer (a bridge of its own, as CExternalTools' Blender is): false, with an empty reason.
	{
		CToolBridge bridge(MakeBlenderBridgeDesc());
		SToolBridgeConfig config;
		config.Exe = platform::GetExecutablePath();
		config.PrependArguments = Fake->GetPrependArguments();
		config.DdcRoot = Ddc;
		bridge.Configure(config);
		SToolIdentity identity;
		FString why = "not answered";
		bool bStarted = true;
		std::chrono::steady_clock::time_point returned;
		std::jthread starter([&] ()
		{
			bStarted = bridge.EnsureIdentity(identity, why);
			returned = std::chrono::steady_clock::now();
		});
		ASSERT_TRUE(waitHelloStart()) << "the start waits for its hello";
		const auto aborted = std::chrono::steady_clock::now();
		bridge.Abort();
		starter.join();
		EXPECT_FALSE(bStarted);
		EXPECT_TRUE(why.IsEmpty()) << why.CStr();
		EXPECT_LT(returned - aborted, 1s);
		EXPECT_EQ(bridge.GetCounters().StartFailures, 0u);
		EXPECT_FALSE(bridge.GetStartFailure().has_value());
		bridge.Shutdown();
	}

	// Through CExternalTools, as a host's barrier or exit makes it: the tool stays available, and the next request is served.
	spawned->store(0u);
	CExternalTools& tools = CExternalTools::Get();
	ASSERT_TRUE(tools.GetStatus("Blender").bAvailable);
	test::CLogCapture capture;
	std::optional<SToolIdentity> identity = SToolIdentity {};
	std::jthread starter([&] () { identity = tools.EnsureIdentity("Blender"); });
	ASSERT_TRUE(waitHelloStart()) << "the start waits for its hello";
	tools.AbortRunning();
	starter.join();
	EXPECT_FALSE(identity.has_value());
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		EXPECT_FALSE(entry.Text.Contains("identity could not be had"))
			<< "a reason for an aborted start: " << entry.Text.CStr();
	}
	EXPECT_EQ(Counters().StartFailures, 0u);
	const SToolStatus status = tools.GetStatus("Blender");
	EXPECT_TRUE(status.bAvailable) << status.Reason.CStr();
	Fake->Set("hello-delay-ms", "");
	const uint32 starts = Fake->GetStarts();
	SToolResult result;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), starts + 1u) << "the next request started a process";
	ResetToolBridgeTestHooks();
}

// Decision 18: a soft cancel - the worker's task cancelled after the request was sent - is never read by the bridge: the
// reply arrives, and the run is Ok with its files.
TEST_F(BlenderBridgeTest, ASoftCancelAfterTheRequestWasSentLetsTheReplyArrive)
{
	FRT_TEST_MEMORY_POOL();
	// What the task writes is declared before the pool, and the release after it: a failed assertion lets the held export
	// go, then the pool's destructor drains the task, and only then do these go.
	std::atomic<bool> bDone = false;
	std::atomic<bool> bSawCancel = false;
	SToolResult result;
	EBuildResult answer = EBuildResult::Failed;
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	const test::SReleaseOnExit release { *Fake, {} };
	const uint64 group = pool.CreateCancelGroup();
	Fake->Set("hold-exports", "1");   // the request is in flight until the cancel came (log decision 22)
	pool.Submit(jobs::EWorkPriority::Normal, group, [&] ()
	{
		answer = Run(result);
		bSawCancel = jobs::CWorkerPool::IsCancelled();
		bDone = true;
	});
	ASSERT_TRUE(Fake->WaitHeld(1u));
	pool.Cancel(group);
	Fake->ReleaseAll();
	ASSERT_TRUE(pool.PumpUntil([&] { return bDone.load(); }, 30.0));
	EXPECT_TRUE(bSawCancel) << "the premise: the task was cancelled while its request ran";
	EXPECT_EQ(answer, EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(result.Files.size(), 3u);
	EXPECT_EQ(Counters().Kills, 0u);
}

// Decision 19 [93]: the process's temporary directory lives as long as the process: two requests that write into %TEMP%
// both succeed, and what the first wrote is still there when the second comes.
TEST_F(BlenderBridgeTest, TwoRequestsWritingIntoTempBothSucceedAndTheTempDirectoryStays)
{
	Fake->Set("temp-write", "1");
	SToolResult first;
	ASSERT_EQ(Run(first), EBuildResult::Ok) << first.Log.CStr();
	const std::optional<uint64> firstId = Fake->WaitAnyExporting(0ms);
	ASSERT_TRUE(firstId.has_value());
	const std::filesystem::path process = ProcessDirs(Ddc).at(0u);
	EXPECT_TRUE(std::filesystem::exists(process / "temp" / FString::Format("fake-export-{}.tmp", *firstId).ToPath()))
		<< "temp/ holds the first export's file between the two";
	SToolResult second;
	ASSERT_EQ(Run(second), EBuildResult::Ok) << second.Log.CStr();
	const std::optional<FString> record = Fake->ReadTempRecord(*firstId + 1u);
	ASSERT_TRUE(record.has_value());
	EXPECT_EQ(*record, FString::Format("{}\nexists\n", FString::FromPath(process / "temp")));
	EXPECT_TRUE(std::filesystem::exists(process / "temp" / FString::Format("fake-export-{}.tmp", *firstId).ToPath()))
		<< "what the first wrote is still there after the second";
	EXPECT_TRUE(
		std::filesystem::exists(process / "temp" / FString::Format("fake-export-{}.tmp", *firstId + 1u).ToPath()));
	EXPECT_EQ(Fake->GetStarts(), 1u);
}

// Decision 19 [38]: each request's directory goes after its reply, a refused delete is logged and left, serials are never
// reused, and the process directory (with what was left) and the bridge's own go once the process exited.
TEST_F(BlenderBridgeTest, RequestDirectoriesGoAfterTheReplyAndTheProcessDirectoryAfterTheExit)
{
	SToolResult result;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	const std::filesystem::path process = ProcessDirs(Ddc).at(0u);
	EXPECT_TRUE(ListNames(process / "export").empty());

	Fake->Set("keep-open", "1");
	test::CLogCapture capture;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	std::vector<FString> left = ListNames(process / "export");
	ASSERT_FALSE(left.empty()) << "the refused delete left its directory";
	const FString heldSerial = FString::FromPath(std::filesystem::path(left[0].ToPath()).begin()->native());
	size_t warnings = 0u;
	for (const FString& line : capture.GetLines())
	{
		warnings += line.Contains("could not be deleted, and is left for assets ddc gc") ? 1u : 0u;
	}
	EXPECT_EQ(warnings, 1u) << "logged once, never retried";
	Fake->Set("keep-open", "");
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	left = ListNames(process / "export");
	EXPECT_TRUE(
		std::find_if(left.begin(), left.end(), [&] (const FString& Name) { return Name.StartsWith(heldSerial.View()); })
		!= left.end());
	EXPECT_EQ(Fake->GetExports(), 3u);
	std::set<FString> serials;
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(Fake->GetControl()))
	{
		const FString name = FString::FromPath(entry.path().filename());
		if (name.StartsWith("exporting-"))
		{
			serials.insert(name);
		}
	}
	EXPECT_EQ(serials.size(), 3u) << "three requests, three serials";

	CExternalTools::Get().Shutdown();
	EXPECT_FALSE(std::filesystem::exists(process)) << "the process directory went once it exited";
	EXPECT_FALSE(std::filesystem::exists(HostDir(Ddc))) << "and the bridge's own";
}

// [8]: with BlenderProcesses = 2 two requests run at once in two processes (never three), idle exit is per process, and a
// kill of one process retries its request and leaves the other's untouched.
TEST_F(BlenderBridgeTest, TwoProcessesServeTwoRequestsAtOnceAndAKillRetriesOnlyItsOwn)
{
	Configure(2u, 2u);
	ASSERT_EQ(CExternalTools::Get().GetStatus("Blender").ProcessLimit, 2u);
	SToolResult a;
	SToolResult b;
	EBuildResult answerA = EBuildResult::Failed;
	EBuildResult answerB = EBuildResult::Failed;
	// Both exports are held until both are in flight (two at once: log decision 22, not delays); export 1 is let through
	// first and export 2 1.5 s after its reply, so export 1's process idles first and its deadline (2 s) comes first.
	Fake->Set("hold-exports", "1,2");
	std::atomic<uint32> answered = 0u;
	{
		std::jthread first([&] ()
		{
			answerA = Run(a);
			++answered;
		});
		std::jthread second([&] ()
		{
			answerB = Run(b);
			++answered;
		});
		// A failed assertion lets the held exports go before the joins (by number: the kill below holds two more).
		const test::SReleaseOnExit release { *Fake, { 1u, 2u } };
		ASSERT_TRUE(Fake->WaitHeld(2u)) << "two exports at once";
		Fake->Release(1u);
		ASSERT_TRUE(test::WaitUntil([&] { return answered.load() == 1u; }, 60s)) << "export 1's request answered";
		std::this_thread::sleep_for(1500ms);   // export 1's process idles meanwhile: a margin by construction, one-sided
		Fake->Release(2u);
		first.join();
		second.join();
	}
	ASSERT_EQ(answerA, EBuildResult::Ok) << a.Log.CStr();
	ASSERT_EQ(answerB, EBuildResult::Ok) << b.Log.CStr();
	EXPECT_EQ(Fake->GetPeakConcurrency(), 2u) << "two at once, in two processes";
	EXPECT_EQ(Fake->GetStarts(), 2u);
	const std::vector<test::SFakeBlenderSpan> spans = Fake->GetSpans();
	ASSERT_EQ(spans.size(), 2u);
	EXPECT_NE(spans[0].ProcessId, spans[1].ProcessId);
	// Idle exit per process: the short one's process idles first, and exits while the long one's still runs.
	const test::SFakeBlenderSpan& shortSpan = spans[0].End < spans[1].End ? spans[0] : spans[1];
	const test::SFakeBlenderSpan& longSpan = spans[0].End < spans[1].End ? spans[1] : spans[0];
	ASSERT_TRUE(WaitGone(shortSpan.ProcessId));
	EXPECT_TRUE(platform::IsProcessAlive(longSpan.ProcessId)) << "its own deadline is later";
	ASSERT_TRUE(WaitGone(longSpan.ProcessId));

	// A kill of one process: its request is retried, the other's is untouched.
	{
		Fake->Set("hold-exports", "3,4");   // both in flight until the kill (log decision 22); the retry's export 5 is not held
		std::jthread first([&] () { answerA = Run(a); });
		std::jthread second([&] () { answerB = Run(b); });
		const test::SReleaseOnExit release { *Fake, {} };
		std::optional<uint32> victim;
		const bool bBoth = test::WaitUntil([&] ()
		{
			std::vector<uint32> pids;
			std::error_code ec;
			for (std::filesystem::directory_iterator it(Fake->GetControl(), ec), end; !ec && it != end;
				it.increment(ec))
			{
				const FString name = FString::FromPath(it->path().filename());
				const std::optional<uint64> id =
					name.StartsWith("exporting-") ? name.View().RightChop(10u).TryParse<uint64>() : std::nullopt;
				if (id && *id > (std::max)(shortSpan.Id, longSpan.Id))
				{
					if (const std::optional<uint32> pid = Fake->WaitExporting(*id, 0ms))
					{
						pids.push_back(*pid);
					}
				}
			}
			if (pids.size() == 2u)
			{
				victim = (std::min)(pids[0], pids[1]);
			}
			return victim.has_value();
		}, 60s);
		const bool bKilled = bBoth && TerminateById(*victim);
		Fake->ReleaseAll();
		first.join();
		second.join();
		ASSERT_TRUE(bBoth) << "two requests in two processes; starts " << Fake->GetStarts() << ", A: " << a.Log.CStr()
			<< "\nB: " << b.Log.CStr();
		EXPECT_TRUE(bKilled);
		ASSERT_EQ(answerA, EBuildResult::Ok) << a.Log.CStr();
		ASSERT_EQ(answerB, EBuildResult::Ok) << b.Log.CStr();
		const FString ended = FString::Format("process {} ended while it exported", *victim);
		EXPECT_NE(a.Log.Contains(ended.View()), b.Log.Contains(ended.View())) << "exactly one request was retried";
	}
	EXPECT_EQ(Counters().Retries, 1u);
	EXPECT_EQ(Fake->GetStarts(), 5u) << "two, two after the idle exits, one retry";
	EXPECT_LE(Fake->GetPeakConcurrency(), 2u) << "never three at once";
}

// Decision 20 [53]: a client posing as the tool - another process opening the pipe first - is refused, and the tool's own
// process is then served; a tool that connects before the host waits is served too [102].
TEST_F(BlenderBridgeTest, AClientPosingAsTheToolIsRefusedAndAnEarlyOneIsServed)
{
	HANDLE impostor = INVALID_HANDLE_VALUE;
	Fake->Set("connect-delay-ms", "500");   // so this process opens the pipe first
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 3000u;
	hooks.OnSpawned = [&] (uint32, FStringView Pipe)
	{
		// This process (not the spawned one) opens the pipe before the bridge waits for its client.
		impostor = CreateFileW(
			FWideString(Pipe).CStr(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, 0u, nullptr);
		if (impostor != INVALID_HANDLE_VALUE)
		{
			const char bogus[] = "\x10\0\0\0{\"type\":\"hello\"}";
			DWORD written = 0u;
			WriteFile(impostor, bogus, sizeof(bogus) - 1u, &written, nullptr);
		}
	};
	SetToolBridgeTestHooks(std::move(hooks));
	SToolResult result;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	ASSERT_NE(impostor, INVALID_HANDLE_VALUE) << "the premise: the impostor opened the pipe";
	DWORD available = 0u;
	EXPECT_FALSE(PeekNamedPipe(impostor, nullptr, 0u, nullptr, &available, nullptr)) << "the impostor was disconnected";
	CloseHandle(impostor);
	EXPECT_EQ(Fake->GetStarts(), 1u);
	EXPECT_EQ(Counters().StartFailures, 0u);
	EXPECT_EQ(result.Identity.Version, "4.5.3 0123456789ab io_scene_gltf2 4.5.47")
		<< "the tool's own hello, not the impostor's";

	// Early: the bridge waits only once the tool has connected (ERROR_PIPE_CONNECTED).
	CExternalTools::Get().Shutdown();
	SToolBridgeTestHooks early;
	early.OnSpawned = [this] (uint32 ProcessId, FStringView) { (void)Fake->WaitConnected(ProcessId); };
	SetToolBridgeTestHooks(std::move(early));
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(Fake->GetStarts(), 2u);
}
#endif


// Decision 14 [30]: the bridge never queues - a request that finds every process busy (two callers on a one-process bridge)
// is a programming error: it asserts in dev, and fails otherwise. A bridge of its own (every configuration). The first
// request is held by the fake's hang, not by a delay: seen failing in Release (4 of 20 runs) while it was a 3 s
// DebugDelayMs, which Release does not send, so the first export could end before the second request came.
namespace
{
void RunBusyBridge (const std::filesystem::path& Dir, SToolResult& Second, EBuildResult& SecondAnswer)
{
	test::CFakeBlender fake(Dir / "control");
	// The first request holds its process until the abort below, in every configuration: a request's delay_ms is a dev
	// field (Release sends none), and without it the first export could end before the second request came.
	fake.Set("hang-exports", "1");
	CToolBridge bridge(MakeBlenderBridgeDesc());
	SToolBridgeConfig config;
	config.Exe = platform::GetExecutablePath();
	config.PrependArguments = fake.GetPrependArguments();
	config.DdcRoot = Dir / "ddc";
	bridge.Configure(config);
	SToolResult first;
	std::jthread caller([&] () { (void)bridge.Run(MakeRequest(Dir / "a.blend"), first); });
	(void)fake.WaitAnyExporting();
	SecondAnswer = bridge.Run(MakeRequest(Dir / "b.blend"), Second);
	bridge.Abort();   // ends the held request
	caller.join();
	bridge.Shutdown();
}
}


TEST(BlenderBridgeDeathTest, ABusyBridgeAssertsInDevAndFailsOtherwise)
{
	// Not by process id: the death test's child, which runs this body too, makes the same folder, and this process removes it.
	const std::filesystem::path dir = ScratchBase() / FStringView("BBD Блендер").ToPath();
	{
		std::error_code ec;
		std::filesystem::remove_all(dir, ec);
		std::filesystem::create_directories(dir, ec);
	}
	SToolResult second;
	EBuildResult answer = EBuildResult::Ok;
#if FRT_ASSERTIONS_ENABLED
	EXPECT_DEATH(RunBusyBridge(dir, second, answer), "ASSERT FAILED");
#else
	RunBusyBridge(dir, second, answer);
	EXPECT_EQ(answer, EBuildResult::Failed);
	EXPECT_TRUE(second.Log.Contains("is busy: more than one build service uses it")) << second.Log.CStr();
#endif
	// The child's fake ended with it (its job): its files may still be closing.
	(void)test::WaitUntil([&dir]
	{
		std::error_code ec;
		std::filesystem::remove_all(dir, ec);
		return !std::filesystem::exists(dir, ec) && !ec;
	}, 10s);
}


// ---------------- The real Blender ----------------
//
// BlenderBridgeTest.Real*: the Blender this PC has, found as the engine finds it ([Tools] BlenderExe, Program Files, Steam;
// decision 15: the locator's seam is withdrawn), run headless through the real bridge. Each skips with "Blender not found
// (I29): <reason>" when there is none; on PC-ROG that skip fails the gate. The fixtures come from
// Tools/Blender/Tests/make_fixtures.py, made once per run by the first Real case, in a private folder with a private
// BLENDER_USER_RESOURCES and TEMP (decision 19). Assertions are shapes and relations, never Blender's own version or bytes
// [97]. They print what T's result quotes: the cold and warm start's hello times, one export's time, the crash's elapsed
// time and open_mainfile's load time of the largest fixture.
#if FRT_WITH_DEV_TOOLS
namespace
{
// The real-Blender cases' shared fixtures: made once, by the first case that needs them.
struct SRealFixtures
{
	std::filesystem::path Dir;
	std::filesystem::path Exe;
	FString Error;

	// They go with the process (Core-Test runs the suite once).
	~SRealFixtures ()
	{
		std::error_code ec;
		if (!Dir.empty())
		{
			std::filesystem::remove_all(Dir, ec);
		}
	}
};


const SRealFixtures& GetRealFixtures (const std::filesystem::path& Exe)
{
	static SRealFixtures fixtures;
	static std::once_flag once;
	std::call_once(once, [&Exe] ()
	{
		fixtures.Exe = Exe;
		fixtures.Dir = ScratchBase() / FString::Format("BBR Блендер {}", platform::GetCurrentProcessId()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(fixtures.Dir, ec);
		std::filesystem::create_directories(fixtures.Dir / "fixtures", ec);
		std::filesystem::create_directories(fixtures.Dir / "temp", ec);
		platform::SToolProcessDesc desc;
		desc.Executable = Exe;
		desc.Arguments = {
			"--background", "--factory-startup", "--python",
			FString::FromPath(paths::GetEngineDir() / "Tools" / "Blender" / "Tests" / "make_fixtures.py"),
			"--", FString::FromPath(fixtures.Dir / "fixtures"), "lib,main,determinism,twin"
		};
		desc.UnsetEnvironment = MakeBlenderBridgeDesc().UnsetEnvironment;   // the bridge's rules (decision 19)
		desc.SetEnvironment = {
			{ "BLENDER_USER_RESOURCES", FString::FromPath(fixtures.Dir / "user") },
			{ "PYTHONHASHSEED", "0" }
		};
		desc.TempDir = fixtures.Dir / "temp";
		desc.WorkingDir = fixtures.Dir;
		desc.TimeoutMs = 180000u;
		const platform::SToolProcessResult made = platform::RunToolProcess(desc);
		fixtures.Error = !made.bStarted ? FString("make_fixtures.py: Blender did not start")
			: made.ExitCode == 3 ? FString("make_fixtures.py: the %TEMP% refusal (a save refused four times)")
			: made.ExitCode != 0 ? FString::Format("make_fixtures.py exited with {}: {}", made.ExitCode, made.Stderr)
			: FString();
	});
	return fixtures;
}

// The blender.exe processes running now (the user's own Blender among them).
uint32 CountBlenders ()
{
	uint32 count = 0u;
	const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0u);
	if (snapshot == INVALID_HANDLE_VALUE)
	{
		return UINT32_MAX;
	}
	PROCESSENTRY32W entry {};
	entry.dwSize = sizeof(entry);
	for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry))
	{
		count +=
			SStringEqualIgnoreCase()(FString::FromWide(entry.szExeFile).View(), FStringView("blender.exe")) ? 1u : 0u;
	}
	CloseHandle(snapshot);
	return count;
}
}


class BlenderBridgeRealCase
{
public:
	// The real Blender in place of the fake: false (the case skips) when this machine has none.
	static bool Prepare (
		const std::filesystem::path& Ddc,
		std::filesystem::path& OutFixtures,
		FString& OutSkip,
		FString& OutError)
	{
		CExternalTools& tools = CExternalTools::Get();
		tools.SetLocatorRootsForTest(std::nullopt);
		SToolSettings settings;
		settings.DdcRoot = Ddc;
		tools.Reconfigure(settings);
		const SToolStatus status = tools.GetStatus("Blender");
		if (!status.bAvailable)
		{
			OutSkip = DescribeToolUnavailable(status);
			return false;
		}
		const SRealFixtures& fixtures = GetRealFixtures(status.Exe.ToPath());
		OutFixtures = fixtures.Dir / "fixtures";
		OutError = fixtures.Error;
		return true;
	}
};


#define FRT_PREPARE_REAL_BLENDER()\
	std::filesystem::path fixtures;\
	{\
		FString skip;\
		FString error;\
		if (!BlenderBridgeRealCase::Prepare(Ddc, fixtures, skip, error))\
		{\
			GTEST_SKIP() << "Blender not found (I29): " << skip.CStr();\
		}\
		ASSERT_TRUE(error.IsEmpty()) << error.CStr();\
	}

// hello's version has decision 16's shape, its x.y is the executable's file version, and the hash seed is pinned (a hello
// with randomization on is refused). Prints the cold and the warm start's hello times.
TEST_F(BlenderBridgeTest, RealHelloHasTheVersionShapeOfTheFileVersion)
{
	FRT_PREPARE_REAL_BLENDER();
	CExternalTools& tools = CExternalTools::Get();
	const SToolStatus status = tools.GetStatus("Blender");
	CToolBridge bridge(MakeBlenderBridgeDesc());
	SToolBridgeConfig config;
	config.Exe = status.Exe.ToPath();
	config.DdcRoot = Ddc;
	const std::optional<platform::SFileVersion> file = platform::GetExecutableVersion(config.Exe);
	ASSERT_TRUE(file.has_value());
	config.CacheKey = MakeToolIdentityKey("Blender", config.Exe, GetBlenderExporterFile(config.Exe, *file));
	bridge.Configure(config);
	SToolIdentity identity;
	FString why;
	const auto cold = std::chrono::steady_clock::now();
	ASSERT_TRUE(bridge.EnsureIdentity(identity, why)) << why.CStr();
	const double coldMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cold).count();
	bridge.Shutdown();
	SToolIdentity warmIdentity;
	const auto warm = std::chrono::steady_clock::now();
	ASSERT_TRUE(bridge.EnsureIdentity(warmIdentity, why)) << why.CStr();
	const double warmMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - warm).count();
	bridge.Shutdown();
	std::printf("[ real ] Blender identity: %s (%s)\n", identity.Version.CStr(), identity.Exe.CStr());
	std::printf("[ real ] Blender start to hello: first %.0f ms, second %.0f ms\n", coldMs, warmMs);
	// "<x.y.z> <12 hex> io_scene_gltf2 <x.y.z>"
	FStringView rest = identity.Version.View();
	const FStringView blender = rest.ConsumeToken(' ');
	const FStringView build = rest.ConsumeToken(' ');
	const FStringView exporter = rest.ConsumeToken(' ');
	const auto isVersion = [] (FStringView Text)
	{
		uint32 parts = 0u;
		for (FStringView left = Text; !left.IsEmpty(); ++parts)
		{
			if (!left.ConsumeToken('.').TryParse<uint32>().has_value())
			{
				return false;
			}
		}
		return parts == 3u;
	};
	ASSERT_TRUE(isVersion(blender)) << identity.Version.CStr();
	ASSERT_TRUE(build.Len() == 12u && build.TryParse<uint64>(16u).has_value()) << identity.Version.CStr();
	ASSERT_EQ(exporter, FStringView("io_scene_gltf2")) << identity.Version.CStr();
	ASSERT_TRUE(isVersion(rest)) << identity.Version.CStr();
	FStringView versionParts = blender;
	const std::optional<uint32> major = versionParts.ConsumeToken('.').TryParse<uint32>();
	const std::optional<uint32> minor = versionParts.ConsumeToken('.').TryParse<uint32>();
	EXPECT_EQ(major, std::optional<uint32>(file->Major)) << "its x.y is the executable's file version";
	EXPECT_EQ(minor, std::optional<uint32>(file->Minor));
	EXPECT_EQ(identity.BridgeVersion, GetBlenderBridgeVersion());
	EXPECT_EQ(warmIdentity, identity);
	ASSERT_TRUE(config.CacheKey.has_value());
	EXPECT_GT(config.CacheKey->ExporterSize, 0u) << "the exporter's file is where decision 16 says";
	EXPECT_EQ(
		FindToolIdentity(GetToolIdentityCachePath(Ddc), *config.CacheKey), std::optional<FString>(identity.Version))
		<< "the hello was stored in the identity cache";
}

// An export of main.blend (which links lib.blend and uses an external image) writes export.gltf and export.bin and reports
// its inputs with the stats the script took; the script writes nothing beside the source and no __pycache__; the process's
// user resources hold only what Blender made at its start, and the user's own Blender profile is untouched when no other
// Blender runs. Prints one export's time.
TEST_F(BlenderBridgeTest, RealExportWritesGltfAndReportsItsInputsAndWritesNothingElse)
{
	FRT_PREPARE_REAL_BLENDER();
	CExternalTools& tools = CExternalTools::Get();
	const std::filesystem::path main = fixtures / "main.blend";
	const std::filesystem::path lib = fixtures / "lib.blend";
	ASSERT_TRUE(std::filesystem::exists(main));
	const std::vector<FString> sourceFolderBefore = ListNames(fixtures);
	const std::filesystem::path appData = platform::GetEnvironmentPath("APPDATA") / "Blender Foundation";
	const bool bAlone = CountBlenders() == 0u;
	const std::vector<FString> profileBefore = bAlone ? ListNames(appData) : std::vector<FString> {};
	ASSERT_TRUE(tools.EnsureIdentity("Blender").has_value());
	const std::filesystem::path process = ProcessDirs(Ddc).at(0u);
	const std::vector<FString> userAtStart = ListNames(process / "user");

	SToolResult result;
	const auto exported = std::chrono::steady_clock::now();
	ASSERT_EQ(tools.Run(MakeRequest(main), result), EBuildResult::Ok) << result.Log.CStr();
	const double exportMs =
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - exported).count();
	std::printf("[ real ] one export of main.blend in a started process: %.0f ms\n", exportMs);
	std::vector<FString> names;
	for (const SToolFile& file : result.Files)
	{
		names.push_back(file.Name);
		EXPECT_FALSE(file.Bytes.empty()) << file.Name.CStr();
	}
	EXPECT_NE(std::find(names.begin(), names.end(), "export.gltf"), names.end());
	EXPECT_NE(std::find(names.begin(), names.end(), "export.bin"), names.end());
	const SToolInput* library = nullptr;
	for (const SToolInput& input : result.Inputs)
	{
		if (SStringEqualIgnoreCase()(
			FString::FromPath(platform::NormalizePath(input.AbsolutePath.ToPath())).View(),
			FString::FromPath(platform::NormalizePath(lib)).View()))
		{
			library = &input;
		}
	}
	ASSERT_NE(library, nullptr) << "the linked library is an input";
	const SToolInput stat = test::StatToolInput(lib);
	EXPECT_TRUE(library->bExists);
	EXPECT_EQ(library->Size, stat.Size);
	EXPECT_EQ(library->LastWriteTimeNs, stat.LastWriteTimeNs);
	EXPECT_EQ(library->FileIndex, stat.FileIndex);
	EXPECT_GE(result.Inputs.size(), 2u) << "the library and the external image";
	// Decision 21: the external colour PNG passes through as its own file; the packed one and the composed metallic and
	// roughness images are written files.
	ASSERT_EQ(result.PassThrough.size(), 1u) << result.Log.CStr();
	EXPECT_TRUE(SStringEqualIgnoreCase()(
		FString::FromPath(platform::NormalizePath(result.PassThrough[0].Source.ToPath())).View(),
		FString::FromPath(platform::NormalizePath(fixtures / "textures" / "main_color.png")).View()))
		<< result.PassThrough[0].Source.CStr();

	EXPECT_EQ(ListNames(fixtures), sourceFolderBefore) << "nothing written beside the source";
	EXPECT_FALSE(std::filesystem::exists(GetBlenderExportScript().parent_path() / "__pycache__"))
		<< "no bytecode in the engine";
	EXPECT_EQ(ListNames(process / "user"), userAtStart)
		<< "BLENDER_USER_RESOURCES holds only what Blender made at its start";
	tools.Shutdown();
	if (bAlone && CountBlenders() == 0u)
	{
		EXPECT_EQ(ListNames(appData), profileBefore) << "the user's Blender profile is untouched";
	}
	else
	{
		std::printf("[ real ] the user's Blender profile: not checked: another Blender runs\n");
	}
}

// Decision 21 with the real Blender: a written image passes through as the file image it was written from - the file of
// its name that the material uses - never as another byte-equal file of the .blend (make_fixtures.py's twin: an unused
// copy of the same name in backup/, first by path, and an unused copy of another name). Seen failing: before, the image
// was reported as backup/'s copy (the first byte-equal file by path).
TEST_F(BlenderBridgeTest, RealPassThroughNamesTheImageTheMaterialUses)
{
	FRT_PREPARE_REAL_BLENDER();
	CExternalTools& tools = CExternalTools::Get();
	SToolResult result;
	ASSERT_EQ(tools.Run(MakeRequest(fixtures / "twin.blend"), result), EBuildResult::Ok) << result.Log.CStr();
	ASSERT_EQ(result.PassThrough.size(), 1u) << result.Log.CStr();
	EXPECT_TRUE(
		std::find_if(
			result.Files.begin(), result.Files.end(),
			[&] (const SToolFile& File) { return File.Name == result.PassThrough[0].File; }) != result.Files.end())
		<< "a written file: " << result.PassThrough[0].File.CStr();
	EXPECT_TRUE(SStringEqualIgnoreCase()(
		FString::FromPath(platform::NormalizePath(result.PassThrough[0].Source.ToPath())).View(),
		FString::FromPath(platform::NormalizePath(fixtures / "textures" / "twin_twin.png")).View()))
		<< result.PassThrough[0].Source.CStr();
	tools.Shutdown();
}

// Decision 18 with the real Blender: a kill during an export (DebugDelayMs holds it there) is retried once and served; a
// dev-only crash request ends Blender with an access violation and no dialog, and is retried once and served. Prints the
// crash's elapsed time.
TEST_F(BlenderBridgeTest, RealKillAndCrashDuringAnExportAreRetriedAndServed)
{
	FRT_PREPARE_REAL_BLENDER();
	CExternalTools& tools = CExternalTools::Get();
	ASSERT_TRUE(tools.EnsureIdentity("Blender").has_value());
	const SExternalToolCounters before = tools.GetCounters();
	SToolResult result;
	EBuildResult answer = EBuildResult::Failed;
	std::jthread caller([&] () { answer = tools.Run(MakeRequest(fixtures / "lib.blend", 4000u), result); });
	std::this_thread::sleep_for(1500ms);   // inside the request's 4 s delay: the file is open, the export not begun
	EXPECT_EQ(tools.KillProcessesForTest(), 1u);
	caller.join();
	EXPECT_EQ(answer, EBuildResult::Ok) << result.Log.CStr();
	EXPECT_FALSE(result.bCrashed);
	EXPECT_EQ(tools.GetCounters().Retries, before.Retries + 1u);

	SToolResult crashed;
	const auto started = std::chrono::steady_clock::now();
	EXPECT_EQ(tools.Run(MakeRequest(fixtures / "lib.blend", 0u, true), crashed), EBuildResult::Ok)
		<< crashed.Log.CStr();
	const double crashMs =
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
	EXPECT_FALSE(crashed.bCrashed);
	EXPECT_TRUE(crashed.Log.Contains("0xC0000005")) << "an access violation ended it: " << crashed.Log.CStr();
	EXPECT_EQ(tools.GetCounters().Retries, before.Retries + 2u);
	std::printf(
		"[ real ] a crash request, retried and served: %.0f ms\n[ real ] the crash's text:\n%s\n", crashMs,
		crashed.Log.CStr());
}

// Decision 21's file-sharing window: how long open_mainfile holds the largest fixture (printed, not judged).
TEST_F(BlenderBridgeTest, RealOpenMainfileOfTheLargestFixtureIsPrinted)
{
	FRT_PREPARE_REAL_BLENDER();
	std::filesystem::path largest;
	uintmax_t size = 0u;
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(fixtures))
	{
		if (entry.path().extension() == ".blend" && entry.file_size() > size)
		{
			size = entry.file_size();
			largest = entry.path();
		}
	}
	ASSERT_FALSE(largest.empty());
	platform::SToolProcessDesc desc;
	desc.Executable = CExternalTools::Get().GetStatus("Blender").Exe.ToPath();
	const FString script = FString::Format(
		"import bpy, time\nfor run in range(5):\n    t = time.perf_counter()\n    "
		"bpy.ops.wm.open_mainfile(filepath=r'{}', load_ui=False, use_scripts=False)\n    print('open_mainfile_ms', (time.perf_counter() - t) * 1000.0)\n",
		FString::FromPath(largest));
	desc.Arguments = { "--background", "--factory-startup", "--disable-autoexec", "--python-expr", script };
	desc.UnsetEnvironment = MakeBlenderBridgeDesc().UnsetEnvironment;
	desc.SetEnvironment = { { "BLENDER_USER_RESOURCES", FString::FromPath(Dir / "user") } };
	desc.TempDir = Dir / "temp";
	std::error_code ec;
	std::filesystem::create_directories(desc.TempDir, ec);
	desc.WorkingDir = Dir;
	desc.TimeoutMs = 120000u;
	const platform::SToolProcessResult run = platform::RunToolProcess(desc);
	ASSERT_EQ(run.ExitCode, 0) << run.Stderr.CStr();
	const FString output(
		FStringView(reinterpret_cast<const char*>(run.Stdout.data()), static_cast<uint32>(run.Stdout.size())));
	std::vector<FString> times;
	for (FStringView rest = output.View(); !rest.IsEmpty();)
	{
		const FStringView line = rest.ConsumeToken('\n').TrimEnd("\r");
		if (line.StartsWith("open_mainfile_ms "))
		{
			times.emplace_back(line.RightChop(17u));
		}
	}
	ASSERT_EQ(times.size(), 5u) << output.CStr();
	std::printf(
		"[ real ] open_mainfile of %s (%llu bytes), 5 loads in ms: %s\n", FString::FromPath(largest.filename()).CStr(),
		static_cast<unsigned long long>(size), FString::Join(times, ", ").CStr());
}

#endif
