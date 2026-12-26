// Core-TestGame's cross-asset validator, Test.UniqueDisplayName, through the validator registry (design §6.8 layer 3, M6
// decision 30; piece V6's tests). Invariants:
// - loading the module registers its validator with no refusal, and it reports DATA010 once for two Test.Named documents
//   sharing a DisplayName, on the first of them in the query's order, naming both - never a record whose DisplayName is
//   unique or empty; `validate` lists that one result with its File; the module's unload forgets the validator;
// - a reload with the validator's module replaced (another copy of the DLL, from another directory) runs the new code's
//   validator, and the old one was released in the barrier's ReleaseModule phase, while its image was still mapped. In
//   a child process: a registry that kept the released validator would call into an unmapped image and take the whole
//   test run with it;
// - `AssetTool validate --ci` over a project whose game module is Core-TestGame exits 1 for the shared name, DATA010 its
//   one error, naming both records.
// Core-TestGame and AssetTool exist in Debug and Development only: in Release (monolithic) these skip, saying why.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <memory>
#include <span>
#include <system_error>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Meta/MigrationsTestUtils.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "TestGame/TestGame.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Validation/DataValidator.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "EnginePaths.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Platform.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeJson.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;


#if FRT_MONOLITHIC

TEST(DataValidatorModuleTest, CoreTestGamesValidatorReportsData010OnceForTwoNamedDocumentsSharingADisplayNameNamingBoth)
{
	GTEST_SKIP()
		<< "Release is monolithic: Core-TestGame, Core-TestGameStale and the frozen templates' DLLs exist in Debug and "
			"Development only, so the tests that load them run there";
}

TEST(DataValidatorModuleTest, AReloadWithTheValidatorsModuleReplacedRunsTheNewCodeAndReleasedTheOldOneAtTheBarrier)
{
	GTEST_SKIP()
		<< "Release is monolithic: Core-TestGame, Core-TestGameStale and the frozen templates' DLLs exist in Debug and "
			"Development only, so the tests that load them run there";
}

TEST(DataValidatorModuleTest, ValidateCiExitsOneForTwoNamedDocumentsSharingADisplayNameAndNamesBoth)
{
	GTEST_SKIP() << "Release builds no AssetTool, and Core-TestGame exists in Debug and Development only";
}

#else

namespace
{
using namespace frt::test_game;

constexpr FStringLiteral AlphaPath = "/Project/Named/Alpha.frt";
constexpr FStringLiteral GammaPath = "/Project/Named/Gamma.frt";

::testing::AssertionResult IsTestGameBuilt ()
{
	std::error_code ec;
	const std::filesystem::path file = GetModuleFile(GetTestBinariesDir(), ModuleName);
	return std::filesystem::is_regular_file(file, ec)
		? ::testing::AssertionSuccess()
		: (::testing::AssertionFailure() << FString::FromPath(file).CStr()
			<< " is not built: build Core-TestGame (it builds with Core-Test)");
}

// Alpha and Gamma share Sword; Beta is Axe; two documents leave DisplayName empty, which is no name.
constexpr FStringLiteral NamedDocuments[][2] = {
	{ "Named/Alpha.frt", "$type: Test.Named\nDisplayName: Sword\n" },
	{ "Named/Beta.frt", "$type: Test.Named\nDisplayName: Axe\n" },
	{ "Named/Empty1.frt", "$type: Test.Named\n" },
	{ "Named/Empty2.frt", "$type: Test.Named\nDisplayName: \"\"\n" },
	{ "Named/Gamma.frt", "$type: Test.Named\nDisplayName: Sword\n" },
};

// With both roots' Schemas/Migrations.yml up to date, so that `validate` finds no MIG001 there.
void WriteNamed (const test::rules::CRulesTree& Tree)
{
	Tree.WriteEngineRules("FormatVersion: 1\n");
	Tree.WriteProjectRules("FormatVersion: 1\n");
	test::meta::WriteCurrentMigrations(Tree.Tree.EngineDir());
	test::meta::WriteCurrentMigrations(Tree.Tree.ProjectDir());
	for (const auto& [file, text] : NamedDocuments)
	{
		Tree.WriteProjectContent(file, text);
	}
}


// Core-TestGame loaded through CGameModule as the engine loads a game, with the core release listener and a pool.
struct SGame
{
	explicit SGame (uint32 Threads = 2u)
		: Variant("FRT_TEST_GAME_VARIANT", "base")
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = Threads })
		, Module(&Pool)
	{
		Module.SetQuiet(true);
	}

	::testing::AssertionResult Load (const std::filesystem::path& Directory)
	{
		if (!Module.Load(ModuleName, Directory))
		{
			return ::testing::AssertionFailure() << Module.GetLoadError().CStr();
		}
		return ::testing::AssertionSuccess();
	}

	test::CScopedEnvironment Variant;
	jobs::CWorkerPool Pool;
	const CCoreModuleReleaseListener Core;
	CGameModule Module;
};


// A registry over the mounts of Roots on Game's pool, scanned and idle (bSettled).
struct SScannedRegistry
{
	SScannedRegistry (SGame& InGame, const SMountRoots& Roots)
		: Game(InGame)
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(Roots, nullptr));
		desc.Pool = &Game.Pool;
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		bSettled = Registry->WaitForInitialScan(60.0) && Settle();
	}

	~SScannedRegistry () { Registry->ShutDown(); }

	bool Settle ()
	{
		return test::WaitUntil([&]
		{
			Game.Pool.PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60));
	}

	SGame& Game;
	std::unique_ptr<CAssetRegistry> Registry;
	bool bSettled = false;
};


SMountRoots RootsOf (const std::filesystem::path& Root)
{
	SMountRoots roots;   // the layout of test::rules::CRulesTree
	roots.EngineDir = Root / "Engine";
	roots.EngineContentDir = roots.EngineDir / "Content";
	roots.EngineConfigDir = roots.EngineDir / "Config";
	roots.ProjectDir = Root / FStringView("Проєкт 项目").ToPath();
	return roots;
}

std::vector<SDiagnostic> RunAll (const CRegistryView& View)
{
	std::vector<SDiagnostic> results;
	(void)RunDataValidators(View, [&] (const SDiagnostic& Result) { results.push_back(Result); });
	return results;
}

// The one result Test.UniqueDisplayName gives over NamedDocuments, as RunDataValidators hands it over.
::testing::AssertionResult IsSharedSwordResult (const SDiagnostic& Result)
{
	const FString message = FString::Format(
		"{}: DisplayName 'Sword' is shared by 2 {} records: {}, {}", UniqueDisplayNameValidatorName, NamedTypeName,
		AlphaPath, GammaPath);
	if (Result.Code != Data010 || Result.Severity != ESeverity::Error || Result.Subject != AlphaPath
		|| Result.FieldPath != "DisplayName" || Result.Message != message)
	{
		return ::testing::AssertionFailure()
			<< "[" << FormatDiagnosticCode(Result.Code).CStr() << "] " << Result.Subject.CStr() << " "
			<< Result.FieldPath.CStr() << ": " << Result.Message.CStr() << "\nexpected [DATA010] error "
			<< FString(AlphaPath).CStr() << " DisplayName: " << message.CStr();
	}
	return ::testing::AssertionSuccess();
}

/**
 * The reload child. Arguments: the rules tree's root, the directory holding the replacement copy of the module. Loads
 * Core-TestGame from beside this executable, scans the tree, runs the validators, then loads the module again from the
 * other directory (CGameModule::Load: the barrier, then the new DLL) and runs them again. Prints what it saw, one
 * "key=value" per line; a run that reached the end exits 0.
 */
int RunReloadChild (std::span<const FString> Arguments)
{
	if (Arguments.size() != 2u)
	{
		return 2;
	}
	SGame game(1u);
	if (!game.Load(GetTestBinariesDir()))
	{
		std::fprintf(stderr, "load: %s\n", game.Module.GetLoadError().CStr());
		return 3;
	}
	SScannedRegistry registry(game, RootsOf(Arguments[0].ToPath()));
	if (!registry.bSettled)
	{
		return 4;
	}
	const platform::SModuleImage firstImage = game.Module.GetImage();
	const FString firstPath = FString::FromPath(game.Module.GetLoadedPath());
	const std::vector<SDiagnostic> first = RunAll(registry.Registry->Live());
	std::printf("first=%u\n", static_cast<unsigned>(first.size()));
	std::printf("firstShared=%d\n", first.size() == 1u && IsSharedSwordResult(first[0]) ? 1 : 0);

	// Constructed after SGame's core listener, so in each phase it runs after it: in ReleaseModule the old image is still
	// mapped, and its validator must be gone already.
	class CProbe final : public platform::IModuleReleaseListener
	{
	public:
		CProbe () { bAdded = platform::AddModuleReleaseListener(*this); }
		virtual ~CProbe () override { platform::RemoveModuleReleaseListener(*this); }

		virtual void OnModuleRelease (
			platform::EModuleReleasePhase Phase,
			const platform::SModuleImage& /*Image*/) override
		{
			if (Phase == platform::EModuleReleasePhase::ReleaseModule)
			{
				CountAtRelease = static_cast<int>(GetDataValidatorCount());
			}
		}

		bool bAdded = false;
		int CountAtRelease = -1;
	};
	CProbe probe;
	if (!probe.bAdded)
	{
		return 5;
	}
	std::fflush(stdout);   // what it saw so far survives a crash in the reload
	if (!game.Load(Arguments[1].ToPath()))
	{
		std::fprintf(stderr, "reload: %s\n", game.Module.GetLoadError().CStr());
		return 6;
	}
	if (!registry.Settle())
	{
		return 7;
	}
	const CGameModule::SRegistrationCount& validators = game.Module.GetAssetRegistrations().Validators;
	std::printf("atRelease=%d\n", probe.CountAtRelease);
	std::printf("offered=%u refused=%u\n", validators.Offered, validators.Refused);
	std::printf("count=%u\n", static_cast<unsigned>(GetDataValidatorCount()));
	std::printf(
		"replaced=%d\n",
		FString::FromPath(game.Module.GetLoadedPath()) != firstPath
				&& FString::FromPath(game.Module.GetLoadedPath()).Contains(FString::FromPath(Arguments[1].ToPath()))
			? 1
			: 0);
	std::printf("sameImage=%d\n", firstImage.Begin == game.Module.GetImage().Begin ? 1 : 0);
	std::fflush(stdout);
	const std::vector<SDiagnostic> second = RunAll(registry.Registry->Live());
	std::printf("second=%u\n", static_cast<unsigned>(second.size()));
	std::printf("secondShared=%d\n", second.size() == 1u && IsSharedSwordResult(second[0]) ? 1 : 0);
	game.Module.Unload();
	std::printf("afterUnload=%u\n", static_cast<unsigned>(GetDataValidatorCount()));
	return 0;
}

const bool bReloadChildRegistered = test::RegisterChildMode("data-validator-reload", &RunReloadChild);

// AssetTool beside this executable, named as the build names it: Core-Test-<config>.exe runs AssetTool-<config>.exe.
std::filesystem::path GetAssetToolPath ()
{
	const FString stem = FString::FromPath(platform::GetExecutablePath().stem());
	constexpr FStringLiteral prefix = "Core-Test";
	const FString suffix(stem.View().RightChop(stem.StartsWith(prefix) ? prefix.Len() : stem.Len()));
	return platform::GetExecutablePath().parent_path() / ("AssetTool" + suffix + ".exe").ToPath();
}

FString JsonText (const reflect::CDataTree& Tree, FStringView Path)
{
	return FString(Tree.Find(Path).AsText().value_or(FStringView()));
}
}


TEST(DataValidatorModuleTest, CoreTestGamesValidatorReportsData010OnceForTwoNamedDocumentsSharingADisplayNameNamingBoth)
{
	ASSERT_TRUE(IsTestGameBuilt());
	const test::rules::CRulesTree tree("Спільне ім'я 名字");
	WriteNamed(tree);
	SGame game;
	const uint32 before = GetDataValidatorCount();
	ASSERT_TRUE(game.Load(GetTestBinariesDir()));
	const CGameModule::SRegistrationCount& validators = game.Module.GetAssetRegistrations().Validators;
	EXPECT_EQ(validators.Offered, 1u);
	EXPECT_EQ(validators.Refused, 0u) << "V6 owns this member: its refusals are 0";
	EXPECT_EQ(GetDataValidatorCount(), before + 1u);
	{
		SScannedRegistry registry(game, RootsOf(tree.Tree.Root));
		ASSERT_TRUE(registry.bSettled);
		const CRegistryView& view = registry.Registry->Live();
		ASSERT_TRUE(FindRecord(view, AlphaPath).IsValid()) << Dump(view).CStr();

		const std::vector<SDiagnostic> results = RunAll(view);
		ASSERT_EQ(results.size(), 1u) << test::rules::DescribeDiagnostics(results).CStr();
		EXPECT_TRUE(IsSharedSwordResult(results[0]));

		SValidateOptions options;
		options.Mounts = &registry.Registry->GetMounts();
		options.Rules = &registry.Registry->GetRules();
		std::vector<SDiagnostic> problems;
		RunValidation(view, options, problems);
		ASSERT_EQ(test::rules::CountCode(problems, Data010), 1u) << test::rules::DescribeDiagnostics(problems).CStr();
		const auto listed = std::find_if(
			problems.begin(), problems.end(), [] (const SDiagnostic& Problem) { return Problem.Code == Data010; });
		EXPECT_EQ(listed->Subject, AlphaPath);
		EXPECT_EQ(listed->File, "Content/Named/Alpha.frt");
		EXPECT_EQ(listed->Message, results[0].Message);
		EXPECT_EQ(CountValidation(problems).Errors, 1u) << test::rules::DescribeDiagnostics(problems).CStr();

		game.Module.Unload();
		EXPECT_EQ(GetDataValidatorCount(), before) << "released with its module";
		EXPECT_TRUE(RunAll(registry.Registry->Live()).empty());
	}
}

// The reload runs in a child (see the file comment); the replacement is a copy of the DLL in a directory of the test's.
TEST(DataValidatorModuleTest, AReloadWithTheValidatorsModuleReplacedRunsTheNewCodeAndReleasedTheOldOneAtTheBarrier)
{
	ASSERT_TRUE(IsTestGameBuilt());
	const test::rules::CRulesTree tree("Заміна модуля 模块");
	WriteNamed(tree);
	const std::filesystem::path replacement = tree.Tree.Root / FStringView("Нова збірка").ToPath();
	std::error_code ec;
	std::filesystem::create_directories(replacement, ec);
	std::filesystem::copy_file(
		GetModuleFile(GetTestBinariesDir(), ModuleName), GetModuleFile(replacement, ModuleName),
		std::filesystem::copy_options::overwrite_existing, ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();

	const std::vector<FString> arguments {
		FString(test::ChildModeSwitch) + "data-validator-reload", FString::FromPath(tree.Tree.Root),
		FString::FromPath(replacement)
	};
	const test::SProcessResult child =
		test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(120));
	ASSERT_EQ(child.ExitCode, 0) << child.Output.CStr() << child.Errors.CStr();
	const FString output = child.Output.Replace("\r\n", "\n");
	EXPECT_TRUE(output.Contains("first=1\nfirstShared=1\n")) << output.CStr();
	EXPECT_TRUE(output.Contains("atRelease=0\n"))
		<< "the old validator went in ReleaseModule, while its image was mapped: " << output.CStr();
	EXPECT_TRUE(output.Contains("offered=1 refused=0\ncount=1\n"))
		<< "the new module's validator took the name again: " << output.CStr();
	EXPECT_TRUE(output.Contains("replaced=1\n"))
		<< "the second load is the copy from the other directory: " << output.CStr();
	EXPECT_TRUE(output.Contains("second=1\nsecondShared=1\n"))
		<< "the new code ran and reported the same result: " << output.CStr();
	EXPECT_TRUE(output.Contains("afterUnload=0\n")) << output.CStr();
}

// Two launches: schema-lock --update (a whole run checks the project's lock, TYPE002, which would fail it on its own),
// then validate --ci --json.
TEST(DataValidatorModuleTest, ValidateCiExitsOneForTwoNamedDocumentsSharingADisplayNameAndNamesBoth)
{
	ASSERT_TRUE(IsTestGameBuilt());
	const std::filesystem::path assetTool = GetAssetToolPath();
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::is_regular_file(assetTool, ec)) << FString::FromPath(assetTool).CStr();
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Валідатори 校验器 {}", platform::GetCurrentProcessId()).ToPath();
	std::filesystem::remove_all(dir, ec);
	const std::filesystem::path project = dir / FStringView("Гра 游戏").ToPath();
	const test::CScopedEnvironment userData("FRT_USER_DATA_DIR", FString::FromPath(dir / "UserData").View());
	const test::CScopedEnvironment ddc("FRT_DDC_DIR", FString::FromPath(dir / FStringView("Кеш DDC").ToPath()).View());

	// The project, its module (a copy of Core-TestGame named TestGame, where CGameModule::Load finds it) and its content,
	// each document with its committed meta.
	constexpr FStringLiteral module = "TestGame";
	const std::filesystem::path binaries = project / "Binaries" / GetTestBinariesDir().filename();
	ASSERT_TRUE(std::filesystem::create_directories(binaries, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	std::filesystem::copy_file(
		GetModuleFile(GetTestBinariesDir(), ModuleName), GetModuleFile(binaries, module),
		std::filesystem::copy_options::overwrite_existing, ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	const std::filesystem::path projectFile = project / "Game.frtproject";
	ASSERT_TRUE(platform::WriteFileText(
		projectFile,
		FString::Format(
			"[Project]\nName=Game\nModule={}\nEngine={}\n", module, FString::FromPath(paths::GetEngineDir()))));
	test::meta::WriteCurrentMigrations(project);
	constexpr FStringLiteral guids[] = {
		"a1b2c3d4e5f647188a9b0c1d2e3f4a51", "a1b2c3d4e5f647188a9b0c1d2e3f4a52", "a1b2c3d4e5f647188a9b0c1d2e3f4a53",
		"a1b2c3d4e5f647188a9b0c1d2e3f4a54", "a1b2c3d4e5f647188a9b0c1d2e3f4a55"
	};
	static_assert(std::size(guids) == std::size(NamedDocuments));
	for (size_t i = 0u; i < std::size(NamedDocuments); ++i)
	{
		const std::filesystem::path file = project / "Content" / NamedDocuments[i][0].View().ToPath();
		std::filesystem::create_directories(file.parent_path(), ec);
		ASSERT_TRUE(platform::WriteFileText(file, NamedDocuments[i][1]));
		ASSERT_TRUE(platform::WriteFileText(
			file.parent_path() / (FString::FromPath(file.filename()) + ".meta").ToPath(),
			FString::Format("FormatVersion: 1\nGuid: {}\n", guids[i])));
	}
	const auto run = [&] (std::initializer_list<FStringView> Verb)
	{
		std::vector<FString> arguments { "-Project=" + FString::FromPath(projectFile) };
		for (const FStringView word : Verb)
		{
			arguments.emplace_back(word);
		}
		return test::RunProcess(assetTool, arguments, project);
	};

	const test::SProcessResult lock = run({ "schema-lock", "--update" });
	ASSERT_EQ(lock.ExitCode, 0) << lock.Output.CStr() << lock.Errors.CStr();

	const test::SProcessResult validated = run({ "validate", "--ci", "--json" });
	EXPECT_EQ(validated.ExitCode, 1) << validated.Output.CStr() << validated.Errors.CStr();
	EXPECT_FALSE(validated.Errors.Contains("game module"))
		<< "the module loads, so nothing is missing: " << validated.Errors.CStr();
	uint32 problems = 0u;
	bool bSummary = false;
	for (const FStringView line : validated.Output.View().Lines())
	{
		if (line.TrimStartAndEnd().IsEmpty())
		{
			continue;
		}
		reflect::CDataTree json;
		SDiagnostic error;
		ASSERT_TRUE(reflect::ParseJson(line, json, &error)) << error.Message.CStr() << ": " << FString(line).CStr();
		if (JsonText(json, "kind") == "problem")
		{
			++problems;
			EXPECT_EQ(JsonText(json, "code"), "DATA010") << validated.Output.CStr();
			EXPECT_EQ(JsonText(json, "severity"), "error");
			EXPECT_EQ(JsonText(json, "subject"), AlphaPath);
			EXPECT_EQ(JsonText(json, "file"), "Content/Named/Alpha.frt");
			EXPECT_EQ(JsonText(json, "field"), "DisplayName");
			const FString message = JsonText(json, "message");
			EXPECT_TRUE(message.StartsWith(FString::Format("{}: ", UniqueDisplayNameValidatorName))) << message.CStr();
			EXPECT_TRUE(message.Contains(AlphaPath) && message.Contains(GammaPath))
				<< "naming both: " << message.CStr();
		}
		else if (JsonText(json, "kind") == "summary")
		{
			bSummary = true;
			EXPECT_EQ(json.Find("errors").AsInt64(), std::optional<int64>(1)) << validated.Output.CStr();
			EXPECT_EQ(json.Find("warnings").AsInt64(), std::optional<int64>(0)) << validated.Output.CStr();
		}
	}
	EXPECT_EQ(problems, 1u) << "once, and the only problem: " << validated.Output.CStr();
	EXPECT_TRUE(bSummary) << validated.Output.CStr();
	std::filesystem::remove_all(dir, ec);
}

#endif
