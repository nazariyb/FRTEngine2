// The in-process fake tool (Core-Test/Assets/Tools/FakeExternalTool.h; M9c decision 54, [76]), the external-tool registry's
// test seam it is set through (CExternalTools::SetToolForTest, Assets/Tools/ExternalTools.h), the one IMP010 text
// (DescribeToolUnavailable) and the fake tool importer, over a scratch folder with a non-ASCII name. Invariants:
// - through the seam, the tool named like the fake is the fake: GetStatus locates through it once (until the seam changes or
//   a Reconfigure), with its identity and the process limit, and Run forwards to it; the code list's Blender, with no setting
//   and no Program Files or Steam root to look in, answers unavailable with its IMP010 text, and a name no tool has answers
//   unavailable too;
// - a first locate bumps no generation; a change of availability (Reconfigure over a missing fake), of identity (a result
//   naming another one) or of the script's hash bumps it, and ResetForTest moves it too; the script's hash is known whatever
//   the tool's availability or identity (a missing tool, a cold identity cache);
// - the fake's starts: one for the first request, none for the next in the same process, one for a bFreshProcess request,
//   one for EnsureIdentity when no process runs; a crash reports bCrashed and its retry's start; a start failure two starts,
//   and the tool is unavailable from then on, with "could not start" in GetStatus' reason;
// - Abort (AbortRunning) ends a request waiting out its DelayMs at once, Cancelled;
// - a bWarmUpIfFresh request exports twice on a process that has served nothing (the first dropped) and once on one that
//   has served;
// - the latch holds requests until the test lets them through (a permit each, in arrival order, or all), and an Abort ends
//   a held one;
// - mutate grows the named file inside the run, after the reported inputs were statted (an input it grows is reported with
//   its stat from before); leaky bytes depend on the process's export count and nondeterministic bytes on every export's;
//   canned exports report their inputs with the stat the script would take, missing ones included;
// - DescribeToolUnavailable is empty for an available tool, the reason when there is one, else "<Name> not found: set
//   `[Tools] <ExeSetting>=` in `Local/UserSettings.ini`";
// - the fake tool importer's Translate runs the tool through IBuildContext::RunTool and writes its intermediate and its
//   Labels JSON lines from the result.
// Seen failing: the seam's generation bumped by the first locate (the generation case), Abort not waking the delay (the
// cancel case took the whole delay), the fake's leaky byte taken from every export (the leaky case's fresh process differed),
// the inputs statted after mutate (the grown input reported with its new size), the status's script hash taken from an
// available tool's identity alone (the missing and cold cases read zero).
// Dev builds (the seams); DescribeToolUnavailable's case runs in every configuration. Every case's TearDown resets the tools.
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <future>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Tools/FakeExternalTool.h"

#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Tools/ExternalTools.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;


namespace
{
std::vector<uint8> Bytes (FStringView Text)
{
	return std::vector<uint8>(Text.AsBytes().begin(), Text.AsBytes().end());
}

FString AsText (std::span<const uint8> Bytes)
{
	return FString(FStringView(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size())));
}


/**
 * The fake tool importer's door to the world: ReadSource and RunTool, the latter forwarding to CExternalTools::Run with the
 * source filled as the build service fills it (piece S maps the reported paths; here each input's mount path is its leaf).
 */
class CToolContext final : public IBuildContext
{
public:
	explicit CToolContext (std::filesystem::path InSource)
		: Source(std::move(InSource))
	{}

	virtual std::span<const uint8> ReadSource () override { return {}; }
	virtual EInputResult ReadInputFile (FStringView, std::vector<uint8>&) override { return EInputResult::Missing; }

	virtual EInputResult GetUpstream (const SAssetId&, FStringView, SBlobView&) override
	{
		return EInputResult::Missing;
	}

	virtual EInputResult GetConfig (FStringView, FStringView, FString&) override { return EInputResult::Missing; }
	virtual reflect::TypeId GetType (FStringView) override { return reflect::InvalidTypeId; }
	virtual SAssetId ResolvePath (FStringView, FStringView) override { return {}; }
	virtual uint32 AddReference (const SAssetId&, EDepFlags, FStringView) override { return 0u; }
	virtual bool PeekForValidation (FStringView, std::vector<uint8>&) override { return false; }
	virtual void* AllocScratch (size_t, size_t) override { return nullptr; }
	virtual const STargetView& GetTarget () const override { return Target; }
	virtual void Report (const SDiagnostic& Diagnostic) override { Diagnostics.push_back(Diagnostic); }
	virtual bool IsCancelled () const override { return false; }
	virtual const SBuildAssetInfo& GetAsset () const override { return Asset; }
	virtual EInputResult GetIntermediate (FStringView, SBlobView&) override { return EInputResult::Missing; }

	virtual bool GetSubAssetRemap (FStringView, SAssetId& Out, EAssetTypeIndex& OutAssetType) override
	{
		Out = SAssetId {};
		OutAssetType = EAssetTypeIndex::Invalid;
		return false;
	}

	virtual EInputResult RunTool (const SToolRequest& Request, SToolResult& Out) override
	{
		SToolRequest request = Request;
		request.Source = FString::FromPath(Source);
		if (CExternalTools::Get().Run(request, Out) != EBuildResult::Ok)
		{
			return EInputResult::Failed;
		}
		for (SToolInput& input : Out.Inputs)
		{
			input.MountPath = FString::Format("/Project/{}", FString::FromPath(input.AbsolutePath.ToPath().filename()));
		}
		return EInputResult::Ok;
	}

	virtual bool HasTranslate () const override { return true; }

	std::filesystem::path Source;
	STargetView Target;
	SBuildAssetInfo Asset;
	std::vector<SDiagnostic> Diagnostics;
};
}


class FakeExternalToolTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Інструмент 工具 {}", platform::GetCurrentProcessId()).ToPath()
			/ FStringView(test->name()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
		Source = Dir / FStringView("Корабель.faketool").ToPath();
		ASSERT_TRUE(platform::WriteFileBytes(Source, Bytes("a ship")));
	}

	virtual void TearDown () override
	{
#if FRT_WITH_DEV_TOOLS
		CExternalTools::Get().ResetForTest();
#endif
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::remove(Dir.parent_path(), ec);
	}

	[[nodiscard]] SToolRequest MakeRequest (bool bFresh = false) const
	{
		SToolRequest request;
		request.Tool = "FakeTool";
		request.Source = FString::FromPath(Source);
		request.bFreshProcess = bFresh;
		return request;
	}

	std::filesystem::path Dir;
	std::filesystem::path Source;
	test::CFakeExternalTool Fake;
};


TEST_F(FakeExternalToolTest, DescribeToolUnavailableWritesTheOneImp010Text)
{
	SToolStatus status;
	status.Info = CExternalTools::GetToolInfos()[0];
	EXPECT_EQ(FStringView(status.Info.Name), FStringView("Blender"));
	EXPECT_EQ(
		DescribeToolUnavailable(status), "Blender not found: set `[Tools] BlenderExe=` in `Local/UserSettings.ini`");
	status.Reason = "Blender 4.1 is older than 4.2";
	EXPECT_EQ(DescribeToolUnavailable(status), "Blender 4.1 is older than 4.2");
	status.bAvailable = true;
	EXPECT_TRUE(DescribeToolUnavailable(status).IsEmpty());
	EXPECT_EQ(CExternalTools::GetToolInfos().size(), 1u) << "v1's code list: Blender alone";
	EXPECT_TRUE(CExternalTools::GetToolInfos()[0].bDeterministic);
}

TEST_F(FakeExternalToolTest, TheSeamsToolIsLocatedOnceAndRunsItsRequests)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the seam is a dev tool";
#else
	CExternalTools& tools = CExternalTools::Get();
	// No setting and no place to look (no Program Files, no Steam): Blender is found nowhere, on any machine, the stub's or
	// piece T's locate alike.
	tools.Configure(SToolSettings {});
	tools.SetLocatorRootsForTest(SToolLocatorRoots {});
	const SToolStatus blender = tools.GetStatus("Blender");
	EXPECT_FALSE(blender.bAvailable) << "found nowhere";
	EXPECT_FALSE(DescribeToolUnavailable(blender).IsEmpty());
	EXPECT_FALSE(tools.GetStatus("NoSuchTool").bAvailable);
	EXPECT_TRUE(tools.GetStatus("FakeTool").Reason.Contains("FakeTool")) << "a name no tool has, said so";

	tools.SetToolForTest(&Fake);
	const SToolStatus status = tools.GetStatus("faketool");   // the portable fold
	EXPECT_TRUE(status.bAvailable) << status.Reason.CStr();
	ASSERT_TRUE(status.Identity.has_value());
	EXPECT_EQ(*status.Identity, Fake.GetIdentity());
	EXPECT_EQ(status.Exe, Fake.GetIdentity().Exe);
	EXPECT_EQ(status.ProcessLimit, 1u);
	EXPECT_EQ(FStringView(status.Info.Name), FStringView("FakeTool"));
	(void)tools.GetStatus("FakeTool");
	EXPECT_EQ(Fake.GetLocates(), 1u) << "located once";

	SToolResult result;
	ASSERT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Ok) << result.Log.CStr();
	ASSERT_EQ(result.Files.size(), 1u);
	EXPECT_EQ(result.Files[0].Name, "export.gltf");
	EXPECT_EQ(result.Files[0].Bytes, Bytes("a ship")) << "a source without a canned export exports its bytes";
	EXPECT_EQ(result.Identity, Fake.GetIdentity());
	EXPECT_EQ(Fake.GetStarts(), 1u);
	ASSERT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Ok);
	EXPECT_EQ(Fake.GetStarts(), 1u) << "the same process";
	ASSERT_EQ(tools.Run(MakeRequest(true), result), EBuildResult::Ok);
	EXPECT_EQ(Fake.GetStarts(), 2u) << "a bFreshProcess request starts one";
	EXPECT_EQ(Fake.GetRuns(), 3u);
	EXPECT_TRUE(Fake.GetRequests().back().bFreshProcess);

	Fake.Shutdown();
	EXPECT_EQ(tools.EnsureIdentity("FakeTool"), Fake.GetIdentity()) << "known at its locate: no start";
	EXPECT_EQ(Fake.GetStarts(), 2u);
	test::CFakeExternalTool cold;
	cold.SetColdCache(true);
	tools.SetToolForTest(&cold);
	EXPECT_FALSE(tools.GetStatus("FakeTool").Identity.has_value())
		<< "a cold identity cache: no Version before a start";
	EXPECT_EQ(tools.GetStatus("FakeTool").ScriptHash, cold.GetIdentity().ScriptHash)
		<< "the script's hash is known without an identity";
	EXPECT_EQ(tools.EnsureIdentity("FakeTool"), cold.GetIdentity());
	EXPECT_EQ(cold.GetStarts(), 1u) << "EnsureIdentity started a process for its hello";
	EXPECT_EQ(tools.GetStatus("FakeTool").Identity, cold.GetIdentity());
	tools.SetToolForTest(nullptr);   // before cold goes
#endif
}

TEST_F(FakeExternalToolTest, AFirstLocateBumpsNoGenerationAndAChangeDoes)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the seam is a dev tool";
#else
	CExternalTools& tools = CExternalTools::Get();
	tools.SetToolForTest(&Fake);
	const uint64 before = tools.GetGeneration();
	const SToolStatus first = tools.GetStatus("FakeTool");
	EXPECT_EQ(tools.GetGeneration(), before) << "a first locate changes nothing";
	EXPECT_EQ(first.Generation, before);

	// Another identity in a result: the status takes it, and the generation moves.
	SToolIdentity updated = Fake.GetIdentity();
	updated.Version = "1.0.1 111111111111 fake_exporter 1.0.1";
	Fake.SetIdentity(updated);
	EXPECT_EQ(tools.GetStatus("FakeTool").Identity, first.Identity) << "a change of the fake bumps nothing by itself";
	SToolResult result;
	ASSERT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Ok);
	const SToolStatus second = tools.GetStatus("FakeTool");
	EXPECT_EQ(second.Identity, updated);
	EXPECT_GT(second.Generation, first.Generation);
	EXPECT_EQ(tools.GetGeneration(), second.Generation);

	// Unavailable on Reconfigure: located again, with the reason, and the generation moves.
	Fake.SetMissing("FakeTool not found at C:/Nowhere/FakeTool.exe ([Tools] FakeToolExe)");
	tools.Reconfigure(SToolSettings {});
	const SToolStatus third = tools.GetStatus("FakeTool");
	EXPECT_FALSE(third.bAvailable);
	EXPECT_EQ(DescribeToolUnavailable(third), "FakeTool not found at C:/Nowhere/FakeTool.exe ([Tools] FakeToolExe)");
	EXPECT_GT(third.Generation, second.Generation);
	EXPECT_EQ(third.ScriptHash, updated.ScriptHash)
		<< "a missing tool's script hash is known: the label index's key needs it";
	EXPECT_NE(third.ScriptHash, hash::SContentHash {});

	// The script edited while the tool is missing: the status takes its hash, and the generation moves.
	SToolIdentity rescripted = Fake.GetIdentity();
	rescripted.ScriptHash = hash::HashContent(FStringView("the fake tool's script, edited").AsBytes());
	Fake.SetIdentity(rescripted);
	tools.Reconfigure(SToolSettings {});
	const SToolStatus fourth = tools.GetStatus("FakeTool");
	EXPECT_FALSE(fourth.bAvailable);
	EXPECT_EQ(fourth.ScriptHash, rescripted.ScriptHash);
	EXPECT_GT(fourth.Generation, third.Generation) << "a changed script moves the generation, available or not";
	Fake.SetMissing();
	tools.Reconfigure(SToolSettings {});
	EXPECT_EQ(
		DescribeToolUnavailable(tools.GetStatus("FakeTool")),
		"FakeTool not found: set `[Tools] FakeToolExe=` in `Local/UserSettings.ini`");
	tools.Reconfigure(SToolSettings {});
	EXPECT_EQ(tools.GetStatus("FakeTool").Generation, tools.GetGeneration()) << "the same answer again bumps nothing";

	const uint64 reset = tools.GetGeneration();
	tools.ResetForTest();
	EXPECT_GT(tools.GetGeneration(), reset) << "no snapshot taken before a reset matches one after";
#endif
}

TEST_F(FakeExternalToolTest, CrashesAndStartFailuresCountTheirProcessesAndAStartFailureMakesTheToolUnavailable)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the seam is a dev tool";
#else
	CExternalTools& tools = CExternalTools::Get();
	tools.SetToolForTest(&Fake);
	ASSERT_TRUE(tools.GetStatus("FakeTool").bAvailable);
	SToolResult result;
	Fake.SetOutcome(test::EFakeToolOutcome::Crashed, 1u);
	EXPECT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Failed);
	EXPECT_TRUE(result.bCrashed);
	EXPECT_EQ(Fake.GetStarts(), 2u) << "its process and the retry's";
	EXPECT_FALSE(Fake.IsProcessRunning());
	EXPECT_TRUE(tools.GetStatus("FakeTool").bAvailable) << "a crash is the file's, not the tool's";
	ASSERT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Ok) << "one request crashed: the next exports";
	EXPECT_EQ(Fake.GetStarts(), 3u);

	Fake.SetOutcome(test::EFakeToolOutcome::Failed, 1u);
	EXPECT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Failed);
	EXPECT_FALSE(result.bCrashed);
	EXPECT_TRUE(tools.GetStatus("FakeTool").bAvailable) << "the tool's own failure keeps it available";

	SToolRequest crashing = MakeRequest();
	crashing.bDebugCrash = true;
	EXPECT_EQ(tools.Run(crashing, result), EBuildResult::Failed);
	EXPECT_TRUE(result.bCrashed) << "a request's bDebugCrash is a crash";

	const uint64 before = tools.GetGeneration();
	const uint32 starts = Fake.GetStarts();
	Fake.SetOutcome(test::EFakeToolOutcome::StartFailure, 1u);
	EXPECT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Failed);
	EXPECT_EQ(Fake.GetStarts(), starts + 2u) << "a start and its retry";
	const SToolStatus status = tools.GetStatus("FakeTool");
	EXPECT_FALSE(status.bAvailable);
	EXPECT_TRUE(DescribeToolUnavailable(status).Contains("could not start")) << DescribeToolUnavailable(status).CStr();
	EXPECT_GT(status.Generation, before);
	EXPECT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Failed) << "unavailable for the session";
	EXPECT_EQ(tools.EnsureIdentity("FakeTool"), std::nullopt);
#endif
}

TEST_F(FakeExternalToolTest, AbortEndsAWaitingRequestAtOnce)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the seam is a dev tool";
#else
	CExternalTools& tools = CExternalTools::Get();
	tools.SetToolForTest(&Fake);
	Fake.SetDelayMs(20000u);
	const auto start = std::chrono::steady_clock::now();
	std::future<EBuildResult> run = std::async(std::launch::async, [this]
	{
		SToolResult result;
		return CExternalTools::Get().Run(MakeRequest(), result);
	});
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (Fake.GetRuns() == 0u && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	ASSERT_EQ(Fake.GetRuns(), 1u);
	tools.AbortRunning();
	ASSERT_EQ(run.wait_for(std::chrono::seconds(10)), std::future_status::ready) << "Abort ended the wait";
	EXPECT_EQ(run.get(), EBuildResult::Cancelled);
	EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10)) << "not the 20 s delay";
	EXPECT_FALSE(Fake.IsProcessRunning()) << "the hard cancel ends the process";
#endif
}

// Decision 24's warm-up (SToolRequest::bWarmUpIfFresh): on a process that has served nothing one request exports twice and
// answers the second - its leaky byte (the exports its process made before it) is 1, as after another request's export - and
// its Log says so; on a process that has served one it exports once. Seen failing with the flag ignored (one export each, the
// fresh request's leaky byte 0).
// The latch (log decision 22): held requests wait until the test lets them through - one per ReleaseExports permit, in
// arrival order, every one after OpenExports - and an Abort ends a held one, Cancelled; nothing of it is timed. Seen failing
// with ReleaseExports letting every held request through (both answered after one permit).
TEST_F(FakeExternalToolTest, TheLatchHoldsRequestsUntilTheTestLetsThemThrough)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the seam is a dev tool";
#else
	CExternalTools& tools = CExternalTools::Get();
	tools.SetToolForTest(&Fake);
	Fake.HoldExports();
	const auto run = [this]
	{
		return std::async(std::launch::async, [this]
		{
			SToolResult result;
			return CExternalTools::Get().Run(MakeRequest(true), result);
		});
	};
	const auto heldReach = [this] (uint32 Count)
	{
		return test::WaitUntil([&] { return Fake.GetHeld() == Count; }, std::chrono::seconds(10));
	};
	std::future<EBuildResult> first = run();
	ASSERT_TRUE(heldReach(1u));
	std::future<EBuildResult> second = run();
	ASSERT_TRUE(heldReach(2u));
	EXPECT_EQ(Fake.GetExports(), 0u);
	Fake.ReleaseExports(1u);
	ASSERT_EQ(first.wait_for(std::chrono::seconds(10)), std::future_status::ready) << "the first arrival passed";
	EXPECT_EQ(first.get(), EBuildResult::Ok);
	EXPECT_EQ(Fake.GetHeld(), 1u) << "the second still waits";
	EXPECT_EQ(Fake.GetExports(), 1u);
	tools.AbortRunning();
	ASSERT_EQ(second.wait_for(std::chrono::seconds(10)), std::future_status::ready) << "Abort ended the held one";
	EXPECT_EQ(second.get(), EBuildResult::Cancelled);
	std::future<EBuildResult> third = run();
	ASSERT_TRUE(heldReach(1u));
	Fake.OpenExports();
	ASSERT_EQ(third.wait_for(std::chrono::seconds(10)), std::future_status::ready);
	EXPECT_EQ(third.get(), EBuildResult::Ok);
	SToolResult result;
	EXPECT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Ok) << "an open latch holds nothing";
	EXPECT_EQ(Fake.GetHeld(), 0u);
#endif
}

TEST_F(FakeExternalToolTest, AWarmUpRequestExportsTwiceOnAFreshProcessAndOnceOnAServedOne)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the seam is a dev tool";
#else
	CExternalTools& tools = CExternalTools::Get();
	tools.SetToolForTest(&Fake);
	Fake.SetLeaky(true);
	SToolResult result;
	ASSERT_EQ(tools.Run(MakeRequest(true), result), EBuildResult::Ok) << result.Log.CStr();
	ASSERT_EQ(result.Files.size(), 1u);
	EXPECT_EQ(result.Files[0].Bytes.back(), 0u) << "the premise: a fresh process's first export";
	EXPECT_EQ(Fake.GetExports(), 1u);

	SToolRequest warm = MakeRequest(true);
	warm.bWarmUpIfFresh = true;
	ASSERT_EQ(tools.Run(warm, result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(Fake.GetRuns(), 2u) << "one request";
	EXPECT_EQ(Fake.GetExports(), 3u) << "two exports: the warm-up, then the answer";
	ASSERT_EQ(result.Files.size(), 1u);
	EXPECT_EQ(result.Files[0].Bytes.back(), 1u) << "the answer followed an export of its process";
	EXPECT_TRUE(result.Log.Contains("(the warm-up)")) << result.Log.CStr();
	EXPECT_EQ(Fake.GetStarts(), 2u);

	warm.bFreshProcess = false;   // the same process, which has served
	ASSERT_EQ(tools.Run(warm, result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(Fake.GetExports(), 4u) << "one export: no warm-up on a process that has served";
	EXPECT_EQ(result.Files[0].Bytes.back(), 2u);
	EXPECT_FALSE(result.Log.Contains("warm-up")) << result.Log.CStr();
	EXPECT_EQ(Fake.GetStarts(), 2u);
#endif
}

TEST_F(FakeExternalToolTest, MutateLeakyNondeterministicAndCannedExportsDoWhatTheySay)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the seam is a dev tool";
#else
	CExternalTools& tools = CExternalTools::Get();
	tools.SetToolForTest(&Fake);
	SToolResult result;

	// Mutate: the source grows by one byte inside each of the next two runs, and not in the third.
	Fake.SetMutate(Source, 2u);
	for (const uint64 size : { 7u, 8u, 8u })
	{
		ASSERT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Ok);
		EXPECT_EQ(platform::Stat(Source)->Size, size);
	}

	// Leaky: the byte is the process's export count before this one.
	Fake.SetLeaky(true);
	ASSERT_EQ(tools.Run(MakeRequest(true), result), EBuildResult::Ok);
	const std::vector<uint8> firstInProcess = result.Files[0].Bytes;
	ASSERT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Ok);
	EXPECT_NE(result.Files[0].Bytes, firstInProcess) << "another export preceded it in this process";
	ASSERT_EQ(tools.Run(MakeRequest(true), result), EBuildResult::Ok);
	EXPECT_EQ(result.Files[0].Bytes, firstInProcess) << "the first export of a fresh process";
	Fake.SetLeaky(false);

	// Nondeterministic: every export differs, fresh process or not.
	Fake.SetNondeterministic(true);
	ASSERT_EQ(tools.Run(MakeRequest(true), result), EBuildResult::Ok);
	const std::vector<uint8> a = result.Files[0].Bytes;
	ASSERT_EQ(tools.Run(MakeRequest(true), result), EBuildResult::Ok);
	EXPECT_NE(result.Files[0].Bytes, a);
	Fake.SetNondeterministic(false);

	// A canned export: its files and pass-throughs as given, its inputs statted when the request runs.
	const std::filesystem::path library = Dir / FStringView("Бібліотека.blend").ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(library, Bytes("lib")));
	const std::filesystem::path missing = Dir / FStringView("Немає.png").ToPath();
	test::SFakeToolExport canned;
	canned.Files = { SToolFile { "export.gltf", Bytes("{}") }, SToolFile { "export.bin", Bytes("bin") } };
	canned.Inputs = { library, missing };
	canned.PassThrough = { SToolPassThrough { "Wood.png", FString::FromPath(Dir / "Wood.png"), {} } };
	canned.Warnings = { "a scripted driver was left off" };
	Fake.SetExport(Source, canned);
	ASSERT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Ok);
	ASSERT_EQ(result.Files.size(), 2u);
	EXPECT_EQ(result.Files[1].Name, "export.bin");
	ASSERT_EQ(result.Inputs.size(), 2u);
	EXPECT_TRUE(result.Inputs[0].bExists);
	EXPECT_EQ(result.Inputs[0].Size, 3u);
	EXPECT_NE(result.Inputs[0].FileIndex, 0u);
	EXPECT_GT(result.Inputs[0].LastWriteTimeNs, 1600000000ll * 1000000000ll) << "nanoseconds since 1970: after 2020";
	EXPECT_FALSE(result.Inputs[1].bExists);
	EXPECT_EQ(result.Inputs[1].Size, 0u);
	EXPECT_EQ(result.Inputs[1].AbsolutePath, FString::FromPath(missing));
	ASSERT_EQ(result.PassThrough.size(), 1u);
	EXPECT_EQ(result.PassThrough[0].File, "Wood.png");
	EXPECT_EQ(result.Warnings, std::vector<FString> { "a scripted driver was left off" });

	// Mutate of a reported input: it changes inside the run, after the script's stat, so the result holds the stat from before
	// the change (decision 22's re-check sees the difference).
	Fake.SetMutate(library, 1u);
	ASSERT_EQ(tools.Run(MakeRequest(), result), EBuildResult::Ok);
	ASSERT_EQ(result.Inputs.size(), 2u);
	EXPECT_EQ(result.Inputs[0].Size, 3u) << "statted before the change";
	EXPECT_EQ(platform::Stat(library)->Size, 4u) << "changed inside the run";
#endif
}

TEST_F(FakeExternalToolTest, TheFakeToolImporterWritesItsIntermediateAndLabelsFromTheExport)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the seam is a dev tool";
#else
	CExternalTools::Get().SetToolForTest(&Fake);
	const std::filesystem::path library = Dir / FStringView("Бібліотека.blend").ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(library, Bytes("lib")));
	test::SFakeToolExport canned;
	canned.Files = { SToolFile { "export.gltf", Bytes("{\"asset\":{}}") }, SToolFile { "export.bin", Bytes("xyz") } };
	canned.Inputs = { library, Dir / "Gone.png" };
	Fake.SetExport(Source, canned);

	const test::CFakeToolImporter importer;
	EXPECT_EQ(FStringView(importer.GetInfo().Name), FStringView(test::FakeToolImporterName));
	CToolContext context(Source);
	SBuildOutputs outputs;
	ASSERT_EQ(importer.Translate(context, SResolvedSettings {}, outputs), EBuildResult::Ok);
	ASSERT_EQ(outputs.Values.size(), 2u);
	const SBuildOutputValue* intermediate = outputs.Find(test::FakeToolIntermediateValueName);
	const SBuildOutputValue* labels = outputs.Find(test::FakeToolLabelsValueName);
	ASSERT_NE(intermediate, nullptr);
	ASSERT_NE(labels, nullptr);
	EXPECT_EQ(AsText(intermediate->Bytes), "export.gltf\n12\n{\"asset\":{}}export.bin\n3\nxyz");
	EXPECT_EQ(
		AsText(labels->Bytes),
		FString(
			"{\"label\":\"part:export.gltf\"}\n{\"label\":\"part:export.bin\"}\n"
			"{\"input\":\"/Project/Бібліотека.blend\",\"exists\":true}\n{\"input\":\"/Project/Gone.png\",\"exists\":false}\n"));
	ASSERT_EQ(Fake.GetRequests().size(), 1u);
	EXPECT_EQ(FStringView(Fake.GetRequests()[0].Tool), FStringView("FakeTool"));
	EXPECT_EQ(Fake.GetRequests()[0].Source, FString::FromPath(Source));

	// A failed run fails the Translate (RunTool reported why).
	Fake.SetOutcome(test::EFakeToolOutcome::Failed, 1u);
	SBuildOutputs failed;
	EXPECT_EQ(importer.Translate(context, SResolvedSettings {}, failed), EBuildResult::Failed);
	EXPECT_TRUE(failed.Values.empty());
#endif
}

// test::RenameWithRetry (TestCommon.h), every DCC test's rename or replace: a rename that works is done; one that fails for
// another reason than the machine's refusal (here: no file to rename) fails at once with its own message, never called the
// "%TEMP% refusal" that the run rules rerun rather than debug. Seen failing with every error retried and called the refusal.
TEST_F(FakeExternalToolTest, RenameWithRetryCallsOnlyARefusedRenameTheTempRefusal)
{
	const std::filesystem::path renamed = Dir / FStringView("Перейменовано.faketool").ToPath();
	FString error;
	ASSERT_TRUE(test::RenameWithRetry(Source, renamed, &error)) << error.CStr();
	EXPECT_TRUE(std::filesystem::exists(renamed));
	EXPECT_FALSE(std::filesystem::exists(Source));

	const std::filesystem::path missing = Dir / FStringView("Немає.faketool").ToPath();
	EXPECT_FALSE(test::RenameWithRetry(missing, Dir / FStringView("Деінде.faketool").ToPath(), &error));
	EXPECT_FALSE(error.Contains("%TEMP% refusal")) << error.CStr();
	EXPECT_TRUE(error.Contains(FString::FromPath(missing).View())) << error.CStr();
}
