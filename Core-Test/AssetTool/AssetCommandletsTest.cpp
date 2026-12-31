// The verbs about whole files, through AssetTool (design §12.6, §13.2), on a scratch project with non-ASCII paths: move takes
// each file's meta along and says where the asset is now, duplicate gives a copy a GUID of its own, and delete names who uses
// what goes; --dry-run prints the steps and writes nothing, a command that cannot be done writes nothing and ends with 1 and
// its reasons, and arguments that say no command end with 2. What the commands do to a project is PlanFilesTest's. No test here
// lets delete write: it would fill the trash of whoever runs it. Release builds no AssetTool: skipped there.
#include <gtest/gtest.h>

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include "Assets/DccFixtures.h"
#include "Assets/Meta/MigrationsTestUtils.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "BuildConfig.h"
#include "Containers/String.h"
#include "EnginePaths.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

using namespace frt;


namespace
{
constexpr FStringLiteral kStone = "5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f";
constexpr FStringLiteral kSand = "6d1f2e3a4b5c4d6e9f0a1b2c3d4e5f60";


class AssetCommandletsTest_T : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
#if FRT_BUILD_RELEASE
		GTEST_SKIP() << "Release builds no AssetTool";
#else
		ASSERT_TRUE(std::filesystem::exists(GetAssetTool()));
		Tree = std::make_unique<test::rules::CRulesTree>("Файли 文件");
		const std::filesystem::path project = Tree->Tree.ProjectDir();
		ASSERT_TRUE(platform::WriteFileText(
			project / "AssetCommandlets.frtproject",
			FString::Format(
				"[Project]\nName=AssetCommandlets\nEngine={}\n", FString::FromPath(paths::GetEngineDir()))));
		test::meta::WriteCurrentMigrations(project);
		UserData.emplace("FRT_USER_DATA_DIR", FString::FromPath(Tree->Tree.Root / "UserData"));
		Ddc.emplace("FRT_DDC_DIR", FString::FromPath(Tree->Tree.Root / "Ddc"));
		Tree->WriteProjectRules("FormatVersion: 1\nScan:\n  Raw: [ \"/Project/**/*.bin\" ]\n");
		WriteAsset("Дані/Камінь.bin", kStone);
		WriteAsset("Дані/Пісок.bin", kSand);
#endif
	}

	virtual void TearDown () override
	{
		Ddc.reset();
		UserData.reset();
		Tree.reset();
	}

	// AssetTool beside this executable, named as the build names it.
	[[nodiscard]] static std::filesystem::path GetAssetTool ()
	{
		const FString stem = FString::FromPath(platform::GetExecutablePath().stem());
		constexpr FStringLiteral prefix = "Core-Test";
		const FStringView suffix = stem.StartsWith(prefix) ? stem.View().RightChop(prefix.Len()) : FStringView();
		return platform::GetExecutablePath().parent_path() / FString::Format("AssetTool{}.exe", suffix).ToPath();
	}

	void WriteAsset (FStringView Relative, FStringView Guid) const
	{
		Tree->WriteProjectContent(Relative, Relative);
		Tree->WriteProjectContent(
			FString::Format("{}.meta", Relative), FString::Format("FormatVersion: 1\nGuid: {}\n", Guid));
	}

	[[nodiscard]] std::filesystem::path GetContent () const { return Tree->Tree.ProjectDir() / "Content"; }

	// Every file below Content/ by its path in it, with its text.
	[[nodiscard]] std::map<FString, FString> ReadContent () const
	{
		std::map<FString, FString> files;
		for (const std::filesystem::directory_entry& entry :
			std::filesystem::recursive_directory_iterator(GetContent()))
		{
			if (entry.is_regular_file())
			{
				const FString path = FString::FromPath(std::filesystem::relative(entry.path(), GetContent()));
				files[path.Replace("\\", "/")] =
					platform::ReadFileText(entry.path(), ETextFileEncoding::Raw).value_or(FString("(unreadable)"));
			}
		}
		return files;
	}

	[[nodiscard]] test::SProcessResult Run (std::vector<FString> Arguments) const
	{
		Arguments.insert(
			Arguments.begin(),
			"-Project=" + FString::FromPath(Tree->Tree.ProjectDir() / "AssetCommandlets.frtproject"));
		return test::RunProcess(GetAssetTool(), Arguments, Tree->Tree.ProjectDir());
	}

	// The project's folder as a repository with its files committed, without the folder that programs keep their own files in.
	// The path of git; empty: there is none on this machine, and the test is skipped.
	[[nodiscard]] std::filesystem::path CommitAll () const
	{
		const std::filesystem::path git = platform::FindOnPath("git");
		if (!git.empty())
		{
			const std::filesystem::path project = Tree->Tree.ProjectDir();
			test::rules::WriteFile(project / ".gitignore", "Local/\n");
			EXPECT_EQ(test::RunGit(git, project, { "init", "-q", "-b", "main" }).ExitCode, 0);
			EXPECT_EQ(test::RunGit(git, project, { "add", "-A" }).ExitCode, 0);
			EXPECT_EQ(test::RunGit(git, project, { "commit", "-q", "-m", "Усе" }).ExitCode, 0);
		}
		return git;
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::optional<test::CScopedEnvironment> UserData;
	std::optional<test::CScopedEnvironment> Ddc;
};
}


TEST_F(AssetCommandletsTest_T, MoveRenamesAFileWithItsMetaAndADryRunOnlySaysSo)
{
	const std::map<FString, FString> before = ReadContent();
	const std::vector<FString> arguments = { "move", "/Project/Дані/Камінь.bin", "/Project/Дані/Скеля.bin" };
	std::vector<FString> dry = arguments;
	dry.push_back("--dry-run");
	const test::SProcessResult plan = Run(dry);
	EXPECT_EQ(plan.ExitCode, 0) << plan.Output.CStr() << plan.Errors.CStr();
	EXPECT_TRUE(plan.Output.Contains("/Project/Дані/Камінь.bin  ->  /Project/Дані/Скеля.bin")) << plan.Output.CStr();
	EXPECT_TRUE(plan.Output.Contains("nothing written (a dry run)")) << plan.Output.CStr();
	EXPECT_EQ(ReadContent(), before);

	const test::SProcessResult moved = Run(arguments);
	EXPECT_EQ(moved.ExitCode, 0) << moved.Output.CStr() << moved.Errors.CStr();
	EXPECT_TRUE(moved.Output.Contains(FString::Format("  /Project/Дані/Скеля.bin  {{{}}}", kStone)))
		<< moved.Output.CStr();
	const std::map<FString, FString> after = ReadContent();
	EXPECT_EQ(after.size(), before.size());
	ASSERT_TRUE(after.contains("Дані/Скеля.bin") && after.contains("Дані/Скеля.bin.meta")) << moved.Output.CStr();
	EXPECT_EQ(after.at("Дані/Скеля.bin"), "Дані/Камінь.bin") << "the bytes of before";
	const FString& meta = after.at("Дані/Скеля.bin.meta");
	EXPECT_TRUE(meta.Contains(kStone) && meta.Contains("/Project/Дані/Камінь.bin")) << meta.CStr();
}

// Into a folder that is not there yet, one by its GUID and one by its path on disk: "/" at the end says that it is a folder.
TEST_F(AssetCommandletsTest_T, MoveBringsSeveralThingsIntoANewFolder)
{
	const test::SProcessResult moved = Run({ "move", kStone, "Content/Дані/Пісок.bin", "/Project/Нове/" });
	EXPECT_EQ(moved.ExitCode, 0) << moved.Output.CStr() << moved.Errors.CStr();
	const std::map<FString, FString> after = ReadContent();
	EXPECT_TRUE(after.contains("Нове/Камінь.bin") && after.contains("Нове/Камінь.bin.meta")) << moved.Output.CStr();
	EXPECT_TRUE(after.contains("Нове/Пісок.bin") && after.contains("Нове/Пісок.bin.meta")) << moved.Output.CStr();
	EXPECT_EQ(after.size(), 4u);
	// Back into a folder that is there, named without the "/".
	const test::SProcessResult back = Run({ "move", "/Project/Нове/Камінь.bin", "/Project/Дані" });
	EXPECT_EQ(back.ExitCode, 0) << back.Output.CStr() << back.Errors.CStr();
	EXPECT_TRUE(ReadContent().contains("Дані/Камінь.bin")) << back.Output.CStr();
}

TEST_F(AssetCommandletsTest_T, DuplicateMakesACopyWithAGuidOfItsOwn)
{
	const std::map<FString, FString> before = ReadContent();
	const test::SProcessResult beside = Run({ "duplicate", "/Project/Дані/Камінь.bin" });
	EXPECT_EQ(beside.ExitCode, 0) << beside.Output.CStr() << beside.Errors.CStr();
	EXPECT_TRUE(beside.Output.Contains("  /Project/Дані/Камінь_1.bin  {")) << beside.Output.CStr();
	const test::SProcessResult named = Run({ "duplicate", "/Project/Дані", "--to=/Project/Копія" });
	EXPECT_EQ(named.ExitCode, 0) << named.Output.CStr() << named.Errors.CStr();
	const std::map<FString, FString> after = ReadContent();
	for (const auto& [path, text] : before)
	{
		ASSERT_TRUE(after.contains(path)) << path.CStr();
		EXPECT_EQ(after.at(path), text) << path.CStr() << ": the original stays as it is";
	}
	for (const char* const path : { "Дані/Камінь_1.bin", "Копія/Камінь.bin", "Копія/Камінь_1.bin", "Копія/Пісок.bin" })
	{
		const FString meta = FString::Format("{}.meta", FStringView(path));
		ASSERT_TRUE(after.contains(path) && after.contains(meta)) << path;
		EXPECT_FALSE(after.at(meta).Contains(kStone) || after.at(meta).Contains(kSand)) << after.at(meta).CStr();
	}
	EXPECT_EQ(after.size(), 12u);
}

// A model that is copied to another folder looks there for its picture: the verb names what it would not find, and --together
// copies it along. (Fails when the option is not taken, or when the copy lies there alone and nothing says so.)
TEST_F(AssetCommandletsTest_T, DuplicateTakesAlongWhatAModelNamesByItsPath)
{
	Tree->WriteProjectContent("Дані/Качка.gltf", R"({"asset":{"version":"2.0"},"images":[{"uri":"Барви/Перо.png"}]})");
	Tree->WriteProjectContent("Дані/Качка.gltf.meta", "FormatVersion: 1\nGuid: 7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061\n");
	Tree->WriteProjectContent("Дані/Барви/Перо.png", "перо");
	Tree->WriteProjectContent("Дані/Барви/Перо.png.meta", "FormatVersion: 1\nGuid: 8f3b405c6d7e4f809b1c2d3e4f506172\n");
	constexpr FStringLiteral kLeft = "left behind        /Project/Дані/Барви/Перо.png";
	const std::map<FString, FString> before = ReadContent();

	std::vector<FString> arguments = { "duplicate", "/Project/Дані/Качка.gltf", "--to=/Project/Став/", "--dry-run" };
	const test::SProcessResult alone = Run(arguments);
	EXPECT_EQ(alone.ExitCode, 0) << alone.Output.CStr() << alone.Errors.CStr();
	EXPECT_TRUE(alone.Output.Contains(kLeft)) << alone.Output.CStr();
	EXPECT_EQ(ReadContent(), before);

	arguments.back() = "--together";
	const test::SProcessResult together = Run(arguments);
	EXPECT_EQ(together.ExitCode, 0) << together.Output.CStr() << together.Errors.CStr();
	EXPECT_FALSE(together.Output.Contains("left behind")) << together.Output.CStr();
	const std::map<FString, FString> after = ReadContent();
	EXPECT_EQ(after.size(), before.size() + 4u);
	for (const char* const path : { "Став/Качка.gltf", "Став/Барви/Перо.png" })
	{
		EXPECT_TRUE(after.contains(path) && after.contains(FString::Format("{}.meta", FStringView(path)))) << path;
	}

	// Beside the original the copy finds everything already.
	const test::SProcessResult beside = Run({ "duplicate", "/Project/Дані/Качка.gltf", "--together" });
	EXPECT_NE(beside.ExitCode, 0) << beside.Output.CStr();
	EXPECT_TRUE((beside.Output + beside.Errors).Contains("can only be copied along to another folder"))
		<< beside.Output.CStr() << beside.Errors.CStr();
	EXPECT_EQ(ReadContent().size(), after.size());
}

// Where another file has the name already at the new place, the model uses that one from then on: whoever leaves the partner
// behind hears it, from both verbs and from every line of --json. (Fails when "left behind" is all that is said.)
TEST_F(AssetCommandletsTest_T, WhatStaysBehindNamesTheFileThatIsUsedInItsPlace)
{
	Tree->WriteProjectContent("Дані/Качка.gltf", R"({"asset":{"version":"2.0"},"images":[{"uri":"Барви/Перо.png"}]})");
	Tree->WriteProjectContent("Дані/Качка.gltf.meta", "FormatVersion: 1\nGuid: 7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061\n");
	Tree->WriteProjectContent("Дані/Барви/Перо.png", "перо");
	Tree->WriteProjectContent("Дані/Барви/Перо.png.meta", "FormatVersion: 1\nGuid: 8f3b405c6d7e4f809b1c2d3e4f506172\n");
	Tree->WriteProjectContent("Став/Барви/Перо.png", "чуже");
	Tree->WriteProjectContent("Став/Барви/Перо.png.meta", "FormatVersion: 1\nGuid: 9f4b405c6d7e4f809b1c2d3e4f506183\n");
	const std::vector<std::vector<FString>> commands = {
		{ "duplicate", "/Project/Дані/Качка.gltf", "--to=/Project/Став/" },
		{ "move", "/Project/Дані/Качка.gltf", "/Project/Став/" }
	};
	for (const std::vector<FString>& command : commands)
	{
		SCOPED_TRACE(command[0].CStr());
		std::vector<FString> arguments = command;
		arguments.push_back("--dry-run");
		const test::SProcessResult asked = Run(arguments);
		EXPECT_EQ(asked.ExitCode, 0) << asked.Output.CStr() << asked.Errors.CStr();
		EXPECT_TRUE(asked.Output.Contains(
			"left behind        /Project/Дані/Барви/Перо.png  (uses the 'Перо.png' that is there already)"))
			<< asked.Output.CStr();
		arguments.push_back("--json");
		const test::SProcessResult json = Run(arguments);
		EXPECT_TRUE(json.Output.Contains(
			R"("kind":"left","path":"/Project/Дані/Барви/Перо.png","instead":"/Project/Став/Барви/Перо.png")"))
			<< json.Output.CStr();
		arguments[arguments.size() - 3u] = command[0] == "move" ? "/Project/Ліс/" : "--to=/Project/Ліс/";
		const test::SProcessResult elsewhere = Run(arguments);
		EXPECT_TRUE(elsewhere.Output.Contains(R"("path":"/Project/Дані/Барви/Перо.png","instead":"")"))
			<< elsewhere.Output.CStr();
	}
}

// Whoever put the picture somewhere else puts it back, with --together or without: it goes where the model looks for it, and
// nothing else moves. (Fails when the model comes along: its folder was built into itself, and the model had lost its picture.)
TEST_F(AssetCommandletsTest_T, APictureGoesBackBesideItsModel)
{
	Tree->WriteProjectContent("Дані/Качка.gltf", R"({"asset":{"version":"2.0"},"images":[{"uri":"Барви/Перо.png"}]})");
	Tree->WriteProjectContent("Дані/Качка.gltf.meta", "FormatVersion: 1\nGuid: 7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061\n");
	Tree->WriteProjectContent("Дані/Барви/Перо.png", "перо");
	Tree->WriteProjectContent("Дані/Барви/Перо.png.meta", "FormatVersion: 1\nGuid: 8f3b405c6d7e4f809b1c2d3e4f506172\n");
	const std::map<FString, FString> before = ReadContent();
	for (const bool bTogether : { false, true })
	{
		SCOPED_TRACE(bTogether);
		const test::SProcessResult away = Run({ "move", "/Project/Дані/Барви/Перо.png", "/Project/Склад/" });
		ASSERT_EQ(away.ExitCode, 0) << away.Output.CStr() << away.Errors.CStr();
		std::vector<FString> back = { "move", "/Project/Склад/Перо.png", "/Project/Дані/Барви/" };
		if (bTogether)
		{
			back.push_back("--together");
		}
		const test::SProcessResult moved = Run(back);
		EXPECT_EQ(moved.ExitCode, 0) << moved.Output.CStr() << moved.Errors.CStr();
		EXPECT_FALSE(moved.Output.Contains("used by")) << moved.Output.CStr();
		const std::map<FString, FString> after = ReadContent();
		EXPECT_EQ(after.size(), before.size());
		for (const auto& [path, text] : before)
		{
			ASSERT_TRUE(after.contains(path)) << path.CStr();
			EXPECT_TRUE(after.at(path) == text || path == "Дані/Барви/Перо.png.meta") << path.CStr();
		}
	}
}

// A picture is moved and that is not committed; then a commit comes in which somebody changed its meta, and git writes that meta
// again at the old place. The picture keeps its GUID, and with it all that refers to it. (Fails when what is committed decides:
// the picture gets another GUID, and the material points at nothing.)
TEST_F(AssetCommandletsTest_T, WhatWasMovedKeepsItsGuidWhenGitBringsItsOldMetaBack)
{
	constexpr FStringLiteral kSteel = "7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061";
	constexpr FStringLiteral kWall = "8f3b4c5d6e7f4a8b9c0d1e2f3a4b5c6d";
	const std::filesystem::path picture = GetContent() / FStringView("Текстури/Сталь.png").ToPath();
	test::rules::MakeDirectories(picture.parent_path());
	const std::vector<uint8> texels(16u, 200u);
	ASSERT_TRUE(platform::WriteFileBytes(picture, test::MakePng(2u, 2u, texels)));
	const FString meta = FString::Format("FormatVersion: 1\nGuid: {}\n", kSteel);
	Tree->WriteProjectContent("Текстури/Сталь.png.meta", meta);
	Tree->WriteProjectContent(
		"Стіна.frt",
		FString::Format(
			"$type: frt.Material\n$version: 4\nalbedo:\n  texture: {{ $asset: {}, path: /Project/Текстури/Сталь.png }}\n",
			kSteel));
	Tree->WriteProjectContent("Стіна.frt.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", kWall));
	const std::filesystem::path git = CommitAll();
	if (git.empty())
	{
		GTEST_SKIP() << "no git.exe on PATH";
	}
	const std::filesystem::path project = Tree->Tree.ProjectDir();
	const auto expectGit = [&] (std::vector<FString> Arguments)
	{
		const test::SProcessResult result = test::RunGit(git, project, Arguments);
		EXPECT_EQ(result.ExitCode, 0) << Arguments[0].CStr() << ": " << result.Output.CStr() << result.Errors.CStr();
	};
	expectGit({ "checkout", "-q", "-b", "colleague" });
	Tree->WriteProjectContent("Текстури/Сталь.png.meta", FString::Format("{}Labels: [ Metal ]\n", meta));
	expectGit({ "commit", "-q", "-a", "-m", "Мітка" });
	expectGit({ "checkout", "-q", "main" });

	const test::SProcessResult moved = Run({ "move", "/Project/Текстури/Сталь.png", "/Project/Метал/Сталь.png" });
	ASSERT_EQ(moved.ExitCode, 0) << moved.Output.CStr() << moved.Errors.CStr();
	expectGit({ "merge", "-q", "--ff-only", "colleague" });
	const std::map<FString, FString> pulled = ReadContent();
	ASSERT_TRUE(pulled.contains("Текстури/Сталь.png.meta") && !pulled.contains("Текстури/Сталь.png"));

	const test::SProcessResult fixed = Run({ "fix" });
	EXPECT_EQ(fixed.ExitCode, 0) << fixed.Output.CStr() << fixed.Errors.CStr();
	EXPECT_EQ(ReadContent(), pulled) << fixed.Output.CStr();
	const test::SProcessResult checked = Run({ "validate" });
	EXPECT_EQ(checked.ExitCode, 0) << checked.Output.CStr() << checked.Errors.CStr();
	EXPECT_FALSE(checked.Output.Contains("REF001")) << checked.Output.CStr();
	EXPECT_TRUE(checked.Output.Contains(
		"orphan meta: /Project/Текстури/Сталь.png is gone, and its asset is /Project/Метал/Сталь.png now. This meta has "
		"other settings than the asset: take over what is wanted before it is deleted"))
		<< checked.Output.CStr();

	// The same meta that the picture has, but for what the move wrote into that one.
	Tree->WriteProjectContent("Текстури/Сталь.png.meta", meta);
	const test::SProcessResult same = Run({ "validate" });
	EXPECT_TRUE(same.Output.Contains("now. This meta has the settings that the asset has: it can be deleted"))
		<< same.Output.CStr();
}

// The same between two mounts of one repository, each of which is looked at by itself. (Fails when the meta without a file is
// taken for the one that git has and the asset has to give its GUID away.)
TEST_F(AssetCommandletsTest_T, WhatWasMovedToAnotherMountKeepsItsGuidWhenGitBringsItsOldMetaBack)
{
	Tree->WritePluginRules("Гори", "FormatVersion: 1\nScan:\n  Raw: [ \"/Plugin.Гори/**/*.bin\" ]\n");
	Tree->WritePluginContent("Гори", "Стежка.bin", "a path");
	Tree->WritePluginContent("Гори", "Стежка.bin.meta", "FormatVersion: 1\nGuid: 7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061\n");
	const std::filesystem::path git = CommitAll();
	if (git.empty())
	{
		GTEST_SKIP() << "no git.exe on PATH";
	}
	const std::filesystem::path plugin = Tree->PluginDir("Гори") / "Content";
	const auto move = [&] (const std::filesystem::path& From, const std::filesystem::path& To)
	{
		for (const char* const ending : { "", ".meta" })
		{
			std::filesystem::path from = From;
			std::filesystem::path to = To;
			std::error_code error;
			std::filesystem::rename(from += ending, to += ending, error);
			ASSERT_FALSE(error) << error.message();
		}
	};
	// One each way: whichever mount is named first, the lone meta is not the asset's.
	const std::filesystem::path stone = FStringView("Дані/Камінь.bin").ToPath();
	const std::filesystem::path trail = FStringView("Стежка.bin").ToPath();
	move(GetContent() / stone, plugin / stone.filename());
	move(plugin / trail, GetContent() / trail);
	const auto read = [&]
	{
		std::map<FString, FString> texts;
		for (const std::filesystem::path& file :
			{ GetContent() / stone, plugin / stone.filename(), plugin / trail, GetContent() / trail })
		{
			std::filesystem::path meta = file;
			meta += ".meta";
			texts[FString::FromPath(meta)] =
				platform::ReadFileText(meta, ETextFileEncoding::Raw).value_or(FString("(none)"));
		}
		return texts;
	};
	const test::SProcessResult back = test::RunGit(
		git, Tree->Tree.ProjectDir(),
		{
			"checkout", "-q", "--", FString("Content/Дані/Камінь.bin.meta"),
			FString("Plugins/Гори/Content/Стежка.bin.meta")
		});
	ASSERT_EQ(back.ExitCode, 0) << back.Errors.CStr();
	const std::map<FString, FString> before = read();
	const test::SProcessResult fixed = Run({ "fix" });
	EXPECT_EQ(fixed.ExitCode, 0) << fixed.Output.CStr() << fixed.Errors.CStr();
	EXPECT_EQ(read(), before) << fixed.Output.CStr();
}

// What fix cannot write it does not send its reader to fix for.
TEST_F(AssetCommandletsTest_T, FixSaysWhatIsInTheWayOfAReadOnlyFile)
{
	Tree->WriteProjectContent("Дані/Глина.bin");
	const std::filesystem::path clay = GetContent() / FStringView("Дані/Глина.bin").ToPath();
	const auto setReadOnly = [&clay] (bool bReadOnly)
	{
		std::error_code error;
		std::filesystem::permissions(
			clay,
			std::filesystem::perms::owner_write | std::filesystem::perms::group_write
				| std::filesystem::perms::others_write,
			bReadOnly ? std::filesystem::perm_options::remove : std::filesystem::perm_options::add, error);
		ASSERT_FALSE(error) << error.message();
	};
	setReadOnly(true);
	const test::SProcessResult fixed = Run({ "fix" });
	setReadOnly(false);
	const FString said = fixed.Output + fixed.Errors;
	EXPECT_TRUE(said.Contains("no meta: the file is read-only. Make it writable, or check it out, first"))
		<< said.CStr();
	EXPECT_FALSE(said.Contains("assets fix makes it")) << said.CStr();
	EXPECT_FALSE(ReadContent().contains("Дані/Глина.bin.meta"));
	EXPECT_EQ(Run({ "fix" }).ExitCode, 0);
	EXPECT_TRUE(ReadContent().contains("Дані/Глина.bin.meta"));
}

TEST_F(AssetCommandletsTest_T, DeleteNamesWhoUsesWhatWouldGo)
{
	test::rules::WriteFile(
		Tree->Tree.ProjectDir() / "Source" / FStringView("Гра.cpp").ToPath(),
		FString::Format("auto a = FRT_ASSET(\"{}\", \"/Project/Дані/Камінь.bin\");\n", kStone));
	const std::map<FString, FString> before = ReadContent();
	const test::SProcessResult text = Run({ "delete", "/Project/Дані", "--dry-run" });
	EXPECT_EQ(text.ExitCode, 0) << text.Output.CStr() << text.Errors.CStr();
	EXPECT_TRUE(text.Output.Contains("  used by            Source/Гра.cpp  (code, 1:10)")) << text.Output.CStr();
	const test::SProcessResult json = Run({ "delete", "/Project/Дані", "--dry-run", "--json" });
	EXPECT_EQ(json.ExitCode, 0) << json.Output.CStr() << json.Errors.CStr();
	EXPECT_TRUE(json.Output.Contains(R"("kind":"step")")) << json.Output.CStr();
	EXPECT_TRUE(json.Output.Contains(R"("path":"/Project/Дані/Пісок.bin.meta")")) << json.Output.CStr();
	EXPECT_TRUE(json.Output.Contains(R"("kind":"use","use":"code","path":"Source/Гра.cpp","where":"1:10")"))
		<< json.Output.CStr();
	EXPECT_TRUE(json.Output.Contains(R"("kind":"summary","verb":"delete")")) << json.Output.CStr();
	EXPECT_TRUE(json.Output.Contains(R"("dryRun":true,"done":true)")) << json.Output.CStr();
	EXPECT_EQ(ReadContent(), before);
}

TEST_F(AssetCommandletsTest_T, WhatCannotBeDoneWritesNothingAndEndsWithItsReason)
{
	const std::map<FString, FString> before = ReadContent();
	for (const bool bDry : { true, false })
	{
		std::vector<FString> arguments = { "move", "/Project/Дані/Камінь.bin", "/Project/Дані/Пісок.bin" };
		if (bDry)
		{
			arguments.push_back("--dry-run");
		}
		const test::SProcessResult taken = Run(arguments);
		EXPECT_EQ(taken.ExitCode, 1) << taken.Output.CStr() << taken.Errors.CStr();
		EXPECT_TRUE(taken.Output.Contains("Пісок.bin")) << taken.Output.CStr();
		EXPECT_TRUE(taken.Output.Contains("move: refused, and nothing written")) << taken.Output.CStr();
	}
	const std::vector<std::vector<FString>> unsaid = {
		{ "move", "/Project/Дані/Камінь.bin" },
		{ "move", "/Project/Дані/Камінь.bin", "/Project/Дані/Пісок.bin", "/Project/Нова.bin" },
		{ "move", "/Project/Дані/Камінь.bin", "/Engine/Камінь.bin" },
		{ "move", "/Project/Дані/Камінь.bin", "/Project/Скеля.bin", "--ci" },
		{ "move", "/Project/Дані/Камінь.bin", "/Project/Скеля.bin", "--to=/Project/Скеля.bin" },
		{ "move", "00000000000040008000000000000001", "/Project/Скеля.bin" },
		{ "duplicate" },
		{ "duplicate", "/Project/Дані/Камінь.bin", "--to=" },
		{ "delete" },
		{ "delete", "/Project" },
		{ "delete", "/Project/Дані/Камінь.bin", "--ci" }
	};
	for (const std::vector<FString>& arguments : unsaid)
	{
		const test::SProcessResult usage = Run(arguments);
		EXPECT_EQ(usage.ExitCode, 2) << arguments[0].CStr() << " with " << arguments.size() - 1u
			<< " argument(s): " << usage.Output.CStr() << usage.Errors.CStr();
	}
	EXPECT_EQ(ReadContent(), before);
}

// A folder that is not there yet, without the "/": the file would get its name and be no asset. (Fails when it is renamed so.)
TEST_F(AssetCommandletsTest_T, AFileDoesNotGetTheNameThatWasMeantForAFolder)
{
	const std::map<FString, FString> before = ReadContent();
	for (const char* const verb : { "move", "duplicate" })
	{
		for (const bool bDry : { true, false })
		{
			std::vector<FString> arguments = { verb, "/Project/Дані/Камінь.bin" };
			arguments.push_back(FStringView(verb) == "move" ? "/Project/НоваТека" : "--to=/Project/НоваТека");
			if (bDry)
			{
				arguments.push_back("--dry-run");
			}
			const test::SProcessResult result = Run(arguments);
			EXPECT_EQ(result.ExitCode, 1) << verb << result.Output.CStr() << result.Errors.CStr();
			EXPECT_TRUE((result.Output + result.Errors).Contains("it would be no asset")) << result.Output.CStr();
			EXPECT_TRUE((result.Output + result.Errors).Contains("end it with '/' for a new folder"))
				<< result.Output.CStr() << result.Errors.CStr();
		}
	}
	EXPECT_EQ(ReadContent(), before);
}

// The drive finds a file by its name in any case, and what the verb means is that file, by the names that it and its folders
// have there. Only a new name that differs from the old one in its case alone is one: somebody renames it so on purpose.
// (Fails when the file and its list of former paths take over what was typed.)
TEST_F(AssetCommandletsTest_T, APathInAnotherCaseKeepsTheNamesThatAreOnTheDisk)
{
	WriteAsset("Склад/Глина.bin", "7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061");
	const auto expect = [this] (std::vector<FString> Arguments, FStringView File, FStringView Former)
	{
		const test::SProcessResult result = Run(Arguments);
		EXPECT_EQ(result.ExitCode, 0) << result.Output.CStr() << result.Errors.CStr();
		const std::map<FString, FString> files = ReadContent();
		const FString meta = FString::Format("{}.meta", File);
		ASSERT_TRUE(files.contains(FString(File)) && files.contains(meta)) << FString(File).CStr() << '\n'
			<< result.Output.CStr();
		EXPECT_TRUE(Former.IsEmpty() || files.at(meta).Contains(FString::Format("  - {}\n", Former)))
			<< files.at(meta).CStr();
	};
	expect({ "move", "content/ДАНІ/камінь.BIN", "/project/СКЛАД" }, "Склад/Камінь.bin", "/Project/Дані/Камінь.bin");
	expect(
		{ "move", "/project/склад/КАМІНЬ.bin", "/project/ДАНІ/Скеля.bin" }, "Дані/Скеля.bin",
		"/Project/Склад/Камінь.bin");
	expect(
		{ "move", "/project/ДАНІ/скеля.bin", "/project/дані/СКЕЛЯ.bin" }, "Дані/СКЕЛЯ.bin",
		"/Project/Склад/Камінь.bin");
	expect({ "duplicate", "content/дані/пісок.BIN", "--to=/PROJECT/СКЛАД/" }, "Склад/Пісок.bin", "");
	const test::SProcessResult gone = Run({ "delete", "/project/ДАНІ/пісок.BIN", "--dry-run" });
	EXPECT_EQ(gone.ExitCode, 0) << gone.Output.CStr() << gone.Errors.CStr();
	EXPECT_TRUE(gone.Output.Contains(" /Project/Дані/Пісок.bin")) << gone.Output.CStr();
}

// One of two whose meta is in the middle of a merge stays, and the other goes. Whoever goes by the exit code or by the last
// line of --json hears that not all of it was done, from a dry run too. (Fails when the verb says that it moved both.)
TEST_F(AssetCommandletsTest_T, WhatIsLeftOutIsNotReportedAsDone)
{
	Tree->WriteProjectContent(
		"Дані/Пісок.bin.meta",
		FString::Format(
			"FormatVersion: 1\nGuid: {}\nLabels:\n<<<<<<< HEAD\n  - Наша\n=======\n  - Їхня\n>>>>>>> гілка\n", kSand));
	constexpr FStringLiteral kNote = "Пісок.bin.meta has merge conflicts: resolve them first. Пісок.bin is left out";
	std::vector<FString> arguments = {
		"move", "/Project/Дані/Камінь.bin", "/Project/Дані/Пісок.bin", "/Project/Склад/", "--dry-run", "--json"
	};
	const test::SProcessResult plan = Run(arguments);
	EXPECT_EQ(plan.ExitCode, 1) << plan.Output.CStr();
	EXPECT_TRUE(plan.Output.Contains(kNote)) << plan.Output.CStr();
	EXPECT_TRUE(plan.Output.Contains("\"done\":false") && plan.Output.Contains("\"leftOut\":1")) << plan.Output.CStr();

	arguments.resize(4u);
	const test::SProcessResult moved = Run(arguments);
	EXPECT_EQ(moved.ExitCode, 1) << moved.Output.CStr();
	EXPECT_TRUE(moved.Output.Contains(kNote)) << moved.Output.CStr();
	EXPECT_TRUE(moved.Output.Contains("Moved Камінь.bin to Склад")) << moved.Output.CStr();
	EXPECT_TRUE(ReadContent().contains("Склад/Камінь.bin") && ReadContent().contains("Дані/Пісок.bin"));

	const test::SProcessResult copied =
		Run({ "duplicate", "/Project/Склад/Камінь.bin", "/Project/Дані/Пісок.bin", "--json" });
	EXPECT_EQ(copied.ExitCode, 1) << copied.Output.CStr();
	EXPECT_TRUE(copied.Output.Contains("\"text\":\"Duplicated Камінь.bin.\",\"leftOut\":1}")) << copied.Output.CStr();
	const test::SProcessResult whole = Run({ "duplicate", "/Project/Склад/Камінь.bin", "--json" });
	EXPECT_EQ(whole.ExitCode, 0) << whole.Output.CStr();
	EXPECT_FALSE(whole.Output.Contains("leftOut")) << whole.Output.CStr();
}

// A path that leads to nothing is a mistake of whoever typed it, not a clean project: a job that checks one folder would be green
// for ever after that folder is renamed. A file that is gone and whose meta is there still is something, and so is what is typed
// in another case. (Fails when the run is limited to nothing and finds nothing.)
TEST_F(AssetCommandletsTest_T, APathThatLeadsToNothingIsRefused)
{
	const std::map<FString, FString> before = ReadContent();
	for (const char* const verb : { "validate", "fix", "new-meta", "refs", "referencers", "explain" })
	{
		SCOPED_TRACE(verb);
		const test::SProcessResult nowhere = Run({ verb, "/Project/Нема" });
		EXPECT_NE(nowhere.ExitCode, 0) << nowhere.Output.CStr() << nowhere.Errors.CStr();
		EXPECT_FALSE(nowhere.Output.Contains("0 error(s)")) << nowhere.Output.CStr();
	}
	for (const char* const verb : { "validate", "fix" })
	{
		SCOPED_TRACE(verb);
		const test::SProcessResult nowhere = Run({ verb, "/Project/Дані/Камінь.bin", "/Project/Дані/Нема.bin" });
		EXPECT_EQ(nowhere.ExitCode, 2) << nowhere.Output.CStr() << nowhere.Errors.CStr();
		EXPECT_TRUE(
			nowhere.Errors.Contains(FString::Format("{}: there is no /Project/Дані/Нема.bin", FStringView(verb))))
			<< nowhere.Errors.CStr();
		const test::SProcessResult there = Run({ verb, "/project/ДАНІ/камінь.BIN", "Content/дані" });
		EXPECT_EQ(there.ExitCode, 0) << there.Output.CStr() << there.Errors.CStr();
	}
	EXPECT_EQ(ReadContent(), before);

	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(GetContent() / FStringView("Дані/Пісок.bin").ToPath(), ec));
	for (const char* const path : { "/Project/Дані/Пісок.bin", "/Project/Дані/Пісок.bin.meta" })
	{
		const test::SProcessResult gone = Run({ "validate", path });
		EXPECT_EQ(gone.ExitCode, 0) << gone.Output.CStr() << gone.Errors.CStr();
		EXPECT_TRUE(gone.Output.Contains("META002")) << path << ": " << gone.Output.CStr();
	}
}

// A model whose buffer is gone does not build: validate says so on the model, with the file's path, and status counts it.
TEST_F(AssetCommandletsTest_T, ValidateNamesTheFileThatAModelNeedsAndThatIsGone)
{
	Tree->WriteProjectContent(
		"Качка.gltf", R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":4,"uri":"Качка.bin"}]})");
	Tree->WriteProjectContent("Качка.gltf.meta", "FormatVersion: 1\nGuid: 7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061\n");
	Tree->WriteProjectContent("Качка.bin", "1234");
	constexpr FStringLiteral kLine = "it needs /Project/Качка.bin, which is not there";
	const test::SProcessResult whole = Run({ "validate", "--ci" });
	EXPECT_EQ(whole.ExitCode, 0) << whole.Output.CStr() << whole.Errors.CStr();
	EXPECT_FALSE(whole.Output.Contains(kLine)) << whole.Output.CStr();
	EXPECT_FALSE(Run({ "status" }).Output.Contains("REF001"));

	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(GetContent() / FStringView("Качка.bin").ToPath(), ec));
	const test::SProcessResult gone = Run({ "validate", "--ci" });
	EXPECT_EQ(gone.ExitCode, 1) << gone.Output.CStr() << gone.Errors.CStr();
	EXPECT_TRUE(gone.Output.Contains("REF001") && gone.Output.Contains(kLine)) << gone.Output.CStr();
	EXPECT_TRUE(Run({ "status" }).Output.Contains("REF001"));
}

// Nobody can say what a document in the middle of a merge uses: the verbs that say who uses an asset, and the one that deletes
// it, name such a document. (Fails when they list what they know and nothing else.)
TEST_F(AssetCommandletsTest_T, WhoAsksWhatUsesAnAssetHearsWhatCannotBeRead)
{
	constexpr FStringLiteral kNote = "1 document cannot be read, so what it uses is not known: Комин.frt";
	const std::vector<FString> commands[] = {
		{ "referencers", "/Project/Дані/Пісок.bin" }, { "referencers", "/Project/Дані/Пісок.bin", "--transitive" },
		{ "delete", "/Project/Дані/Пісок.bin", "--dry-run" }
	};
	for (const std::vector<FString>& command : commands)
	{
		SCOPED_TRACE(command.front().CStr());
		const test::SProcessResult asked = Run(command);
		EXPECT_EQ(asked.ExitCode, 0) << asked.Output.CStr() << asked.Errors.CStr();
		EXPECT_FALSE(asked.Output.Contains("cannot be read")) << asked.Output.CStr();
	}
	Tree->WriteProjectContent(
		"Комин.frt",
		"$type: frt.Material\n$version: 4\n<<<<<<< HEAD\nroughness: 0.25\n=======\nroughness: 0.5\n>>>>>>> гілка\n");
	Tree->WriteProjectContent("Комин.frt.meta", "FormatVersion: 1\nGuid: 7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061\n");
	for (const std::vector<FString>& command : commands)
	{
		SCOPED_TRACE(command.front().CStr());
		const test::SProcessResult asked = Run(command);
		EXPECT_EQ(asked.ExitCode, 0) << asked.Output.CStr() << asked.Errors.CStr();
		EXPECT_TRUE(asked.Output.Contains(kNote)) << asked.Output.CStr();
	}
	const test::SProcessResult own = Run({ "refs", "/Project/Комин.frt" });
	EXPECT_EQ(own.ExitCode, 0) << own.Output.CStr() << own.Errors.CStr();
	EXPECT_TRUE(own.Output.Contains("Комин.frt cannot be read, so what it uses is not known")) << own.Output.CStr();
}

// Whoever moves a folder to another place under another name reads both in the last line. (Fails when it has the place alone.)
TEST_F(AssetCommandletsTest_T, TheLastLineOfAMoveHasTheNewNameToo)
{
	const auto expect = [this] (std::vector<FString> Arguments, FStringView Line)
	{
		const test::SProcessResult moved = Run(Arguments);
		EXPECT_EQ(moved.ExitCode, 0) << moved.Output.CStr() << moved.Errors.CStr();
		EXPECT_TRUE(moved.Output.Contains(Line)) << FString(Line).CStr() << '\n' << moved.Output.CStr();
	};
	expect({ "move", "/Project/Дані", "/Project/Склад/" }, "Moved Дані to Склад.");
	expect({ "move", "/Project/Склад/Дані", "/Project/Скрині" }, "Moved Дані to Project as Скрині.");
	expect({ "move", "/Project/Скрині", "/Project/Ящики" }, "Renamed Скрині to Ящики.");
	expect(
		{ "move", "/Project/Ящики/Камінь.bin", "/Project/Склад/Скеля.bin" }, "Moved Камінь.bin to Склад as Скеля.bin.");
}

// fix writes the ledger of ids too, and what it could not write is not done. (Fails when the exit code says that all is well.)
TEST_F(AssetCommandletsTest_T, FixSaysWhenTheIdLedgerWasNotWritten)
{
	const std::filesystem::path project = Tree->Tree.ProjectDir();
	Tree->WriteProjectRules("FormatVersion: 1\nScan:\n  Raw: [ \"/Project/**/*.bin\" ]\nSafety:\n  IdLedger: true\n");
	Tree->WriteProjectContent(
		"Дані/Пісок.bin.meta",
		FString::Format("FormatVersion: 1\nGuid: {}\nAliases:\n  - 7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061\n", kSand));
	const FString broken = "FormatVersion: 1\nEntries:\n<<<<<<< HEAD\n  []\n=======\n  - {}\n>>>>>>> гілка\n";
	test::rules::WriteFile(project / "Schemas" / "Ids.lock.yml", broken);
	const test::SProcessResult refused = Run({ "fix" });
	EXPECT_EQ(refused.ExitCode, 1) << refused.Output.CStr() << refused.Errors.CStr();
	EXPECT_TRUE(refused.Errors.Contains("fix: the id ledger ") && refused.Errors.Contains("(line 3)"))
		<< refused.Errors.CStr();
	EXPECT_TRUE(refused.Output.Contains(": the id ledger was not written")) << refused.Output.CStr();
	EXPECT_EQ(platform::ReadFileText(project / "Schemas" / "Ids.lock.yml").value_or(FString()), broken);

	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(project / "Schemas" / "Ids.lock.yml", ec));
	const test::SProcessResult written = Run({ "fix" });
	EXPECT_EQ(written.ExitCode, 0) << written.Output.CStr() << written.Errors.CStr();
	EXPECT_TRUE(std::filesystem::exists(project / "Schemas" / "Ids.lock.yml"));
}

// What the source code names in FRT_ASSET is found; a path that it has as mere text is not, which whoever moves or deletes a
// file has to know. A project without code hears nothing of it. (Fails when only the editor's dialogs say it.)
TEST_F(AssetCommandletsTest_T, WhereThereIsCodeTheVerbsSayThatPathsInPlainTextAreNotFound)
{
	constexpr FStringLiteral kSentence = "Paths written as plain text in code are not found.";
	const auto count = [] (const FString& Output)
	{
		uint32 found = 0u;
		for (uint32 at = Output.View().Find(kSentence); at != FStringView::NotFound;
			at = Output.View().Find(kSentence, at + kSentence.Len()))
		{
			++found;
		}
		return found;
	};
	const std::vector<FString> move = { "move", "/Project/Дані/Камінь.bin", "/Project/Скеля.bin", "--dry-run" };
	const std::vector<FString> remove = { "delete", "/Project/Дані/Камінь.bin", "--dry-run" };
	EXPECT_EQ(count(Run(move).Output), 0u);
	test::rules::WriteFile(
		Tree->Tree.ProjectDir() / "Source" / FStringView("Гра.cpp").ToPath(),
		"const char* path = \"/Project/Дані/Камінь.bin\";\n");
	for (std::vector<FString> arguments : { move, remove })
	{
		SCOPED_TRACE(arguments[0].CStr());
		const test::SProcessResult text = Run(arguments);
		EXPECT_EQ(text.ExitCode, 0) << text.Errors.CStr();
		EXPECT_EQ(count(text.Output), 1u) << text.Output.CStr();
		arguments.push_back("--json");
		const test::SProcessResult json = Run(arguments);
		EXPECT_EQ(json.ExitCode, 0) << json.Errors.CStr();
		EXPECT_EQ(count(json.Output), 1u) << json.Output.CStr();
		EXPECT_TRUE(json.Output.Contains(FString::Format("nothing written (a dry run)\",\"note\":\"{}\"}}", kSentence)))
			<< json.Output.CStr();
	}
	EXPECT_EQ(count(Run({ "duplicate", "/Project/Дані/Камінь.bin", "--dry-run" }).Output), 0u)
		<< "nothing of what is there changes";
	const test::SProcessResult moved = Run({ "move", "/Project/Дані/Камінь.bin", "/Project/Скеля.bin" });
	EXPECT_EQ(moved.ExitCode, 0) << moved.Errors.CStr();
	EXPECT_EQ(count(moved.Output), 1u) << moved.Output.CStr();
}
