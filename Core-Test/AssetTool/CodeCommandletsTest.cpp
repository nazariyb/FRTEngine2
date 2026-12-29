// What the source code names, through AssetTool (design §12.8, §13.2), on a scratch project with non-ASCII paths: scan-code
// lists every use of FRT_ASSET with what it names and exits with 1 for one that names nothing; --fix writes the GUID and the
// path of today, --dry-run only says so, a read-only run writes nothing, and what cannot be written is named and keeps nothing
// else from being written; a rule file's severities count; validate and fix report the uses, and validate
// --staged those of the files that a commit holds; the cook verb stops on them. Release builds no AssetTool: skipped there.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "Assets/Meta/MigrationsTestUtils.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/ProblemList.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "EnginePaths.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;


namespace
{
constexpr FStringLiteral kRock = "5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f";
constexpr FStringLiteral kSand = "6d1f2e3a4b5c4d6e9f0a1b2c3d4e5f60";

// AssetTool beside this executable, named as the build names it.
[[nodiscard]] std::filesystem::path GetAssetToolPath ()
{
	const FString stem = FString::FromPath(platform::GetExecutablePath().stem());
	constexpr FStringLiteral prefix = "Core-Test";
	const FStringView suffix = stem.StartsWith(prefix) ? stem.View().RightChop(prefix.Len()) : FStringView();
	return platform::GetExecutablePath().parent_path() / FString::Format("AssetTool{}.exe", suffix).ToPath();
}


class CodeCommandletsTest_T : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
#if FRT_BUILD_RELEASE
		GTEST_SKIP() << "Release builds no AssetTool";
#else
		ASSERT_TRUE(std::filesystem::exists(GetAssetToolPath()));
		Tree = std::make_unique<test::rules::CRulesTree>("Код 代码");
		const std::filesystem::path project = Tree->Tree.ProjectDir();
		ASSERT_TRUE(platform::WriteFileText(
			project / "CodeCommandlets.frtproject",
			FString::Format("[Project]\nName=CodeCommandlets\nEngine={}\n", FString::FromPath(paths::GetEngineDir()))));
		test::meta::WriteCurrentMigrations(project);
		UserData.emplace("FRT_USER_DATA_DIR", FString::FromPath(Tree->Tree.Root / "UserData"));
		Ddc.emplace("FRT_DDC_DIR", FString::FromPath(Tree->Tree.Root / "Ddc"));
		Tree->WriteProjectRules("FormatVersion: 1\nScan:\n  Raw: [ \"/Project/**/*.bin\" ]\n");
		WriteAsset("Дані/Камінь.bin", kRock, "FormerPaths: [ /Project/Старе.bin ]\n");
		WriteAsset("Дані/Пісок.bin", kSand);
#endif
	}

	virtual void TearDown () override
	{
		Ddc.reset();
		UserData.reset();
		Tree.reset();
	}

	void WriteAsset (FStringView Relative, FStringView Guid, FStringView MoreMeta = {}) const
	{
		Tree->WriteProjectContent(Relative, Relative);
		Tree->WriteProjectContent(
			FString::Format("{}.meta", Relative), FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, MoreMeta));
	}

	[[nodiscard]] std::filesystem::path SourceFile () const
	{
		return Tree->Tree.ProjectDir() / "Source" / FStringView("Гра.cpp").ToPath();
	}

	[[nodiscard]] FString ReadSource () const
	{
		return platform::ReadFileText(SourceFile(), ETextFileEncoding::Raw).value_or(FString("(unreadable)"));
	}

	[[nodiscard]] test::SProcessResult Run (std::vector<FString> Arguments) const
	{
		Arguments.insert(
			Arguments.begin(), "-Project=" + FString::FromPath(Tree->Tree.ProjectDir() / "CodeCommandlets.frtproject"));
		return test::RunProcess(GetAssetToolPath(), Arguments, Tree->Tree.ProjectDir());
	}

	// How many of Output's lines have Text.
	[[nodiscard]] static uint32 CountLines (FStringView Output, FStringView Text)
	{
		uint32 count = 0u;
		for (const FStringView line : Output.Lines())
		{
			count += line.Contains(Text) ? 1u : 0u;
		}
		return count;
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::optional<test::CScopedEnvironment> UserData;
	std::optional<test::CScopedEnvironment> Ddc;
};


constexpr FStringLiteral kSource =
	"// FRT_ASSET(\"/Project/Нема.bin\")\r\n"
	"auto a = FRT_ASSET(\"5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f\", \"/Project/Дані/Камінь.bin\");\r\n"
	"auto b = FRT_ASSET(\"5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f\", \"/Project/Старе.bin\");\r\n"
	"auto c = FRT_ASSET(\"/Project/Дані/Пісок.bin\");\r\n";
constexpr FStringLiteral kFixed =
	"// FRT_ASSET(\"/Project/Нема.bin\")\r\n"
	"auto a = FRT_ASSET(\"5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f\", \"/Project/Дані/Камінь.bin\");\r\n"
	"auto b = FRT_ASSET(\"5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f\", \"/Project/Дані/Камінь.bin\");\r\n"
	"auto c = FRT_ASSET(\"6d1f2e3a4b5c4d6e9f0a1b2c3d4e5f60\", \"/Project/Дані/Пісок.bin\");\r\n";
constexpr FStringLiteral kDead = "auto d = FRT_ASSET(\"/Project/Нема.bin\");\r\n";
}


TEST_F(CodeCommandletsTest_T, ScanCodeListsTheUsesAndItsFixWritesTheNamesOfToday)
{
	test::rules::WriteFile(SourceFile(), kSource);
	const test::SProcessResult plain = Run({ "scan-code" });
	EXPECT_EQ(plain.ExitCode, 0) << plain.Output.CStr() << plain.Errors.CStr();
	EXPECT_TRUE(plain.Output.Contains("  Source/Гра.cpp:4:10  path  /Project/Дані/Пісок.bin")) << plain.Output.CStr();
	EXPECT_TRUE(
		plain.Output.Contains("3 use(s) of FRT_ASSET in 1 file(s): 0 name(s) nothing, 1 by path alone, 1 stale"))
		<< plain.Output.CStr();
	const test::SProcessResult strict = Run({ "scan-code", "--ci" });
	EXPECT_EQ(strict.ExitCode, 1) << "a path alone is a warning, which --ci does not let pass";
	EXPECT_TRUE(strict.Output.Contains("1 stale: not clean (--ci allows no warning)")) << strict.Output.CStr();

	const test::SProcessResult json = Run({ "scan-code", "--json" });
	EXPECT_EQ(CountLines(json.Output, "{\"kind\":\"use\","), 3u) << json.Output.CStr();
	EXPECT_EQ(
		CountLines(
			json.Output,
			FString::Format(
				"{{\"kind\":\"use\",\"file\":\"Source/Гра.cpp\",\"line\":3,\"column\":10,\"form\":\"guid\",\"guid\":\"{}\","
				"\"path\":\"/Project/Старе.bin\",\"asset\":\"/Project/Дані/Камінь.bin\",\"code\":\"REF006\"}}",
				kRock)),
		1u)
		<< json.Output.CStr();
	EXPECT_EQ(CountLines(json.Output, "\"code\":\"REF010\",\"severity\":\"warning\""), 1u) << json.Output.CStr();
	EXPECT_EQ(
		CountLines(
			json.Output,
			"{\"kind\":\"summary\",\"verb\":\"scan-code\",\"files\":1,\"uses\":3,\"dead\":0,\"pathOnly\":1,\"stale\":1,\"fixed\":0,"
			"\"refused\":0,\"unread\":0,\"dryRun\":false,\"clean\":true}"),
		1u)
		<< json.Output.CStr();

	const test::SProcessResult dry = Run({ "scan-code", "--fix", "--dry-run", "--ci" });
	EXPECT_EQ(CountLines(dry.Output, "would write Source/Гра.cpp:"), 2u) << dry.Output.CStr();
	EXPECT_EQ(Run({ "scan-code", "--fix", "--ci" }).ExitCode, 2);
	EXPECT_EQ(Run({ "scan-code", "Source" }).ExitCode, 2);
	EXPECT_EQ(ReadSource(), kSource);

	const test::SProcessResult fix = Run({ "scan-code", "--fix" });
	EXPECT_EQ(fix.ExitCode, 0) << fix.Output.CStr() << fix.Errors.CStr();
	EXPECT_EQ(ReadSource(), kFixed);
	EXPECT_TRUE(fix.Output.Contains("Гра.cpp written: undo it in your code editor")) << fix.Output.CStr();
	EXPECT_TRUE(fix.Output.Contains("0 name(s) nothing, 0 by path alone, 0 stale")) << fix.Output.CStr();
	EXPECT_EQ(Run({ "scan-code", "--ci" }).ExitCode, 0);

	test::rules::WriteFile(SourceFile(), kDead);
	const test::SProcessResult dead = Run({ "scan-code", "--fix" });
	EXPECT_EQ(dead.ExitCode, 1) << dead.Output.CStr();
	EXPECT_EQ(CountLines(dead.Output, "REF008"), 1u) << dead.Output.CStr();
	EXPECT_TRUE(dead.Output.Contains("path  (nothing)")) << dead.Output.CStr();
	EXPECT_EQ(ReadSource(), kDead);
}

// A hint may be empty: that is no problem, so there is nothing to put right.
TEST_F(CodeCommandletsTest_T, TheFixLeavesAUseThatHasNoProblem)
{
	const FString source = FString::Format("auto a = FRT_ASSET(\"{}\", \"\");\n", kRock);
	test::rules::WriteFile(SourceFile(), source);
	EXPECT_EQ(Run({ "scan-code", "--ci" }).ExitCode, 0);
	const test::SProcessResult fix = Run({ "scan-code", "--fix", "--json" });
	EXPECT_EQ(fix.ExitCode, 0) << fix.Output.CStr();
	EXPECT_EQ(CountLines(fix.Output, "\"fixed\":0,"), 1u) << fix.Output.CStr();
	EXPECT_EQ(ReadSource(), source);
}

TEST_F(CodeCommandletsTest_T, AUseThatCannotGetAGuidIsNamedAndTheOthersOfItsFileAreFixed)
{
	Tree->WriteProjectContent("Дані/Новий.bin", "an asset without a .meta");
	constexpr FStringLiteral line = "auto a = FRT_ASSET(\"/Project/Дані/Новий.bin\");\n";
	constexpr FStringLiteral dead = "auto d = FRT_ASSET(\"/Project/Нема.bin\");\n";
	test::rules::WriteFile(SourceFile(), FString(line) + "auto b = FRT_ASSET(\"/Project/Дані/Пісок.bin\");\n" + dead);
	const test::SProcessResult fix = Run({ "scan-code", "--fix" });
	EXPECT_EQ(
		ReadSource(),
		FString(line) + FString::Format("auto b = FRT_ASSET(\"{}\", \"/Project/Дані/Пісок.bin\");\n", kSand) + dead)
		<< fix.Output.CStr();
	EXPECT_EQ(fix.ExitCode, 1);
	EXPECT_EQ(CountLines(fix.Output, "  left Source/Гра.cpp:1:10: '/Project/Дані/Новий.bin' has no .meta yet"), 1u)
		<< fix.Output.CStr();
	EXPECT_EQ(CountLines(fix.Output, "  left Source/Гра.cpp:3:10: it names nothing"), 1u) << fix.Output.CStr();
	EXPECT_TRUE(fix.Output.Contains("1 name(s) nothing, 1 by path alone, 0 stale, 1 not fixed")) << fix.Output.CStr();
	const test::SProcessResult json = Run({ "scan-code", "--fix", "--dry-run", "--json" });
	EXPECT_EQ(
		CountLines(json.Output, "{\"kind\":\"left\",\"file\":\"Source/Гра.cpp\",\"line\":1,\"column\":10,\"why\":\""),
		1u)
		<< json.Output.CStr();
	EXPECT_EQ(CountLines(json.Output, "\"fixed\":0,\"refused\":1,"), 1u) << json.Output.CStr();
}

TEST_F(CodeCommandletsTest_T, TheSeveritiesOfTheRuleFilesCountAsTheyDoForValidate)
{
	test::rules::WriteFile(SourceFile(), "auto a = FRT_ASSET(\"/Project/Дані/Пісок.bin\");\n");
	const auto rules = [&] (FStringView Validation)
	{
		Tree->WriteProjectRules(FString::Format(
			"FormatVersion: 1\nScan:\n  Raw: [ \"/Project/**/*.bin\" ]\nValidation: {{ {} }}\n", Validation));
	};
	rules("REF010: Info");
	const test::SProcessResult info = Run({ "scan-code", "--ci", "--json" });
	EXPECT_EQ(info.ExitCode, 0) << info.Output.CStr();
	for (const test::SProcessResult& result : { info, Run({ "validate", "--json" }) })
	{
		EXPECT_EQ(CountLines(result.Output, "\"code\":\"REF010\",\"severity\":\"info\""), 1u) << result.Output.CStr();
	}
	rules("REF010: Error");
	EXPECT_EQ(Run({ "scan-code" }).ExitCode, 1);

	// One that names nothing is what the verb looks for, unless the rules say that it is none.
	test::rules::WriteFile(SourceFile(), kDead);
	EXPECT_EQ(Run({ "scan-code" }).ExitCode, 1);
	rules("REF008: Info");
	EXPECT_EQ(Run({ "scan-code", "--ci" }).ExitCode, 0);
}

TEST_F(CodeCommandletsTest_T, AProjectWithoutSourceCodeHasNoUses)
{
	const test::SProcessResult none = Run({ "scan-code", "--ci" });
	EXPECT_EQ(none.ExitCode, 0) << none.Output.CStr() << none.Errors.CStr();
	EXPECT_TRUE(none.Output.Contains("0 use(s) of FRT_ASSET in 0 file(s)")) << none.Output.CStr();
}

TEST_F(CodeCommandletsTest_T, ASourceFileThatCannotBeReadIsNamed)
{
	test::rules::WriteFile(SourceFile(), kDead);
	const std::filesystem::path source = SourceFile();
	const HANDLE busy = ::CreateFileW(
		source.c_str(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(busy, INVALID_HANDLE_VALUE);
	const test::SProcessResult scan = Run({ "scan-code", "--json" });
	const test::SProcessResult text = Run({ "scan-code" });
	const test::SProcessResult validate = Run({ "validate", "--json" });
	::CloseHandle(busy);
	for (const test::SProcessResult* const result : { &scan, &validate })
	{
		EXPECT_EQ(CountLines(result->Output, "Source/Гра.cpp"), 1u) << result->Output.CStr();
		EXPECT_EQ(CountLines(result->Output, "cannot be read"), 1u) << result->Output.CStr();
	}
	EXPECT_EQ(CountLines(scan.Output, "\"unread\":1"), 1u) << scan.Output.CStr();
	EXPECT_EQ(scan.ExitCode, 1) << "nobody knows what is in it";
	EXPECT_EQ(CountLines(text.Output, "0 stale, 1 not read"), 1u) << text.Output.CStr();
	EXPECT_EQ(validate.ExitCode, 0) << "a warning";
}

#if FRT_WITH_DEV_TOOLS
// The editor's list is made of the same function: a file in UTF-16 is the same line in both, and two files are two.
TEST_F(CodeCommandletsTest_T, FilesThatNobodyCanReadAreTheSameLinesInTheEditorsList)
{
	const std::filesystem::path folder = Tree->Tree.ProjectDir() / "Source";
	const std::u16string_view text = u"\uFEFFauto a = FRT_ASSET(\"/Project/Нема.bin\");\n";
	test::rules::MakeDirectories(folder);
	for (const FStringView name : { FStringView("Гра.cpp"), FStringView("Інша.cpp") })
	{
		ASSERT_TRUE(platform::WriteFileBytes(
			folder / name.ToPath(),
			std::span(reinterpret_cast<const uint8*>(text.data()), text.size() * sizeof(char16_t))));
	}
	const test::SProcessResult validate = Run({ "validate", "--json" });

	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	assets::SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const assets::CMountTable>(Tree->Resolve());
	desc.Pool = &pool;
	desc.bLoadSnapshots = false;
	desc.bSnapshotAtShutDown = false;
	assets::CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	std::vector<FString> lines;
	{
		assets::CodeUses_T uses(registry, pool);
		const auto list = [&]
		{
			(void)pool.PumpCompletions();
			registry.Pump();
			uses.Pump();
			lines.clear();
			if (uses.GetSnapshot() == nullptr)
			{
				return false;
			}
			for (const assets::SProblemEntry& entry :
				assets::ListAssetProblems(registry.Live(), assets::MakeProblemListOptions(registry, &uses, nullptr)))
			{
				const SDiagnostic& problem = entry.Problem;
				if (problem.Message.StartsWith("cannot be read"))
				{
					lines.push_back(FString::Format(
						"\"severity\":\"warning\",\"subject\":\"{}\",\"file\":\"{}\",\"line\":0,\"column\":0,\"field\":\"{}\","
						"\"message\":\"{}\"",
						problem.Subject, problem.File, problem.FieldPath, problem.Message));
				}
			}
			return !lines.empty();
		};
		const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(15);
		while (!list() && std::chrono::steady_clock::now() < end)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}
	registry.ShutDown();
	EXPECT_EQ(lines.size(), 2u);
	EXPECT_EQ(CountLines(validate.Output, "cannot be read"), 2u) << validate.Output.CStr();
	for (const FString& line : lines)
	{
		EXPECT_EQ(CountLines(validate.Output, line), 1u) << line.CStr() << "\n" << validate.Output.CStr();
	}
}
#endif

TEST_F(CodeCommandletsTest_T, ValidateAndFixReportTheUsesAndTheCookStopsOnADeadOne)
{
	test::rules::WriteFile(SourceFile(), kSource);
	const test::SProcessResult validate = Run({ "validate", "--json" });
	EXPECT_EQ(CountLines(validate.Output, "\"code\":\"REF010\""), 1u) << validate.Output.CStr();
	EXPECT_EQ(CountLines(validate.Output, "\"code\":\"REF006\""), 1u) << validate.Output.CStr();
	EXPECT_EQ(validate.ExitCode, 0) << validate.Output.CStr();
	const test::SProcessResult fix = Run({ "fix", "--json" });
	EXPECT_EQ(CountLines(fix.Output, "\"code\":\"REF010\""), 1u) << fix.Output.CStr();
	EXPECT_EQ(ReadSource(), kSource) << "fix repairs metas, scan-code --fix the source";
	EXPECT_EQ(Run({ "cook" }).ExitCode, 0) << "the package has the paths";

	test::rules::WriteFile(SourceFile(), kDead);
	const test::SProcessResult cook = Run({ "cook" });
	EXPECT_EQ(cook.ExitCode, 1) << cook.Output.CStr();
	EXPECT_EQ(CountLines(cook.Output + cook.Errors, "REF008"), 1u) << cook.Output.CStr() << cook.Errors.CStr();
	EXPECT_EQ(CountLines(Run({ "validate", "--json" }).Output, "\"code\":\"REF008\",\"severity\":\"warning\""), 1u);
}

TEST_F(CodeCommandletsTest_T, ACommitIsAskedOnlyForTheCodeItHoldsAndTheAssetsItMoves)
{
	const std::filesystem::path git = platform::FindOnPath("git");
	if (git.empty())
	{
		GTEST_SKIP() << "no git.exe on PATH";
	}
	const std::filesystem::path project = Tree->Tree.ProjectDir();
	test::rules::WriteFile(project / "Source" / "Other.cpp", "auto e = FRT_ASSET(\"/Project/Дані/Пісок.bin\");\n");
	const auto run = [&] (std::vector<FString> Arguments)
	{
		return test::RunGit(git, project, std::move(Arguments)).ExitCode;
	};
	ASSERT_EQ(run({ "init", "-q" }), 0);
	ASSERT_EQ(run({ "add", "--all" }), 0);
	ASSERT_EQ(run({ "commit", "-q", "-m", "A project" }), 0);
	const auto validate = [&] { return Run({ "validate", "--staged", "--ci", "--json" }); };
	EXPECT_EQ(validate().ExitCode, 0) << "nothing is staged";

	test::rules::WriteFile(SourceFile(), kSource);
	EXPECT_EQ(CountLines(validate().Output, "\"code\":\"REF"), 0u) << "written, not staged";
	ASSERT_EQ(run({ "add", "--all" }), 0);
	const test::SProcessResult staged = validate();
	EXPECT_EQ(staged.ExitCode, 1) << staged.Output.CStr();
	EXPECT_EQ(CountLines(staged.Output, "\"code\":\"REF010\""), 1u) << "not Other.cpp's: " << staged.Output.CStr();

	// The asset moves without its uses: every one of them is this commit's matter.
	ASSERT_EQ(run({ "commit", "-q", "-m", "Code" }), 0);
	ASSERT_EQ(run({ "rm", "-q", "--", "Content/Дані/Пісок.bin", "Content/Дані/Пісок.bin.meta" }), 0);
	const test::SProcessResult moved = validate();
	EXPECT_EQ(CountLines(moved.Output, "\"code\":\"REF008\""), 2u) << moved.Output.CStr();

	// A file that nobody can read is a commit's matter only when the commit holds it.
	ASSERT_EQ(run({ "commit", "-q", "-m", "No sand" }), 0);
	test::rules::WriteFile(project / "Source" / "Clean.cpp", "// nothing\n");
	ASSERT_EQ(run({ "add", "--", "Source/Clean.cpp" }), 0);
	const auto validateBeside = [&] (const std::filesystem::path& Busy)
	{
		const HANDLE busy = ::CreateFileW(
			Busy.c_str(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		EXPECT_NE(busy, INVALID_HANDLE_VALUE);
		const test::SProcessResult result = validate();
		::CloseHandle(busy);
		return result;
	};
	const test::SProcessResult beside = validateBeside(project / "Source" / "Other.cpp");
	EXPECT_EQ(beside.ExitCode, 0) << beside.Output.CStr();
	const test::SProcessResult held = validateBeside(project / "Source" / "Clean.cpp");
	EXPECT_EQ(held.ExitCode, 1) << held.Output.CStr();
	EXPECT_EQ(CountLines(held.Output, "Source/Clean.cpp"), 1u) << held.Output.CStr();
}
