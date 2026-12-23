// AssetTool's verbs over what a package would hold (design §10.6, §13.1), on a scratch project whose rule file ships two of
// the engine's keys: `query --cooked` answers a runtime query as the package does - its records, its columns, its order, its
// refusals - for this executable's target or a named one, `dump types` tells which keys ship and `--cooked` what ships of
// them, and `dump bundles` refuses an asset that is not primary. Release builds no AssetTool: skipped there.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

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
// AssetTool beside this executable, named as the build names it.
[[nodiscard]] std::filesystem::path GetAssetToolPath ()
{
	const FString stem = FString::FromPath(platform::GetExecutablePath().stem());
	constexpr FStringLiteral prefix = "Core-Test";
	const FStringView suffix = stem.StartsWith(prefix) ? stem.View().RightChop(prefix.Len()) : FStringView();
	return platform::GetExecutablePath().parent_path() / FString::Format("AssetTool{}.exe", suffix).ToPath();
}

class CookedQueryVerbTest : public ::testing::Test
{
protected:
	void SetUp () override
	{
#if FRT_BUILD_RELEASE
		GTEST_SKIP() << "Release builds no AssetTool";
#else
		ASSERT_TRUE(std::filesystem::exists(GetAssetToolPath()));
		Tree = std::make_unique<test::rules::CRulesTree>("Запит 查询");
		const std::filesystem::path project = Tree->Tree.ProjectDir();
		ASSERT_TRUE(platform::WriteFileText(project / "CookedQuery.frtproject", FString::Format("[Project]\nName=CookedQuery\nEngine={}\n",
			FString::FromPath(paths::GetEngineDir()))));
		test::meta::WriteCurrentMigrations(project);
		UserData.emplace("FRT_USER_DATA_DIR", FString::FromPath(Tree->Tree.Root / "UserData"));
		Ddc.emplace("FRT_DDC_DIR", FString::FromPath(Tree->Tree.Root / "Ddc"));
		Tree->WriteProjectRules("FormatVersion: 1\nRules:\n  - { Match: \"/Project/Never/**\", Cook: Never }\n  - { Match: \"/Project/Art/**\", Labels: [ Art ] }\n"
			"Cook:\n  CookedTags: { frt.Texture: [ Width, $Labels ] }\n");
		WriteImage("Art/Rock.tga", 64u);
		WriteImage("Art/Sand.tga", 16u);
		WriteImage("Never/Draft.tga", 128u);
		Write("Tables/Stats.frt", "$type: frt.DataTable\n$rowType: Game.Stat\nRows: { }\n");
#endif
	}

	void TearDown () override
	{
		Ddc.reset();
		UserData.reset();
		Tree.reset();
	}

	void Write (FStringView Relative, FStringView Text) const
	{
		Tree->WriteProjectContent(Relative, Text);
		Tree->WriteProjectContent(FString::Format("{}.meta", Relative).View(),
			FString::Format("FormatVersion: 1\nGuid: {}\n", assets::MakeDerivedGuid(assets::SGuid {}, "cooked-query-verb", Relative).ToString()).View());
	}

	// An uncompressed 32-bit TGA of Width x 1 texels.
	void WriteImage (FStringView Relative, uint8 Width) const
	{
		std::vector<char> bytes = { 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, static_cast<char>(Width), 0, 1, 0, 32, 0x28 };
		bytes.resize(bytes.size() + Width * 4u, 'x');
		Write(Relative, FStringView(bytes.data(), static_cast<uint32>(bytes.size())));
	}

	[[nodiscard]] test::SProcessResult Run (std::vector<FString> Arguments) const
	{
		Arguments.insert(Arguments.begin(), "-Project=" + FString::FromPath(Tree->Tree.ProjectDir() / "CookedQuery.frtproject"));
		return test::RunProcess(GetAssetToolPath(), Arguments, Tree->Tree.ProjectDir());
	}

	[[nodiscard]] static std::vector<FString> LinesOf (FStringView Text)
	{
		std::vector<FString> lines;
		for (const FStringView line : Text.Lines())
		{
			lines.emplace_back(line);
		}
		return lines;
	}

	// The line after the one that starts with Head: a type's keys.
	[[nodiscard]] static FString LineAfter (FStringView Text, FStringView Head)
	{
		const std::vector<FString> lines = LinesOf(Text);
		const auto it = std::find_if(lines.begin(), lines.end(), [Head] (const FString& Line) { return Line.StartsWith(Head); });
		return it != lines.end() && it + 1 != lines.end() ? *(it + 1) : FString();
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::optional<test::CScopedEnvironment> UserData;
	std::optional<test::CScopedEnvironment> Ddc;
};
}


TEST_F(CookedQueryVerbTest, ACookedQueryAnswersWithThePackagesRecordsColumnsAndOrder)
{
	const test::SProcessResult json = Run({ "query", "type:Texture order:Width", "--cooked=Win64-D3D12", "--json" });
	ASSERT_EQ(json.ExitCode, 0) << json.Errors.CStr();
	const std::vector<FString> lines = LinesOf(json.Output);
	ASSERT_EQ(lines.size(), 3u) << json.Output.CStr();
	EXPECT_TRUE(lines[0].Contains("\"name\":\"Sand\"") && lines[0].Contains("\"path\":\"/Project/Art/Sand.tga\"")) << lines[0].CStr();
	EXPECT_TRUE(lines[0].Contains("\"Width\":\"16\"") && lines[0].Contains("\"labels\":[\"Art\"]")) << lines[0].CStr();
	EXPECT_FALSE(lines[0].Contains("Height")) << "a key the rule file does not list: " << lines[0].CStr();
	EXPECT_TRUE(lines[1].Contains("\"name\":\"Rock\"")) << lines[1].CStr();
	EXPECT_EQ(lines[2], "{\"shown\":2}") << "the draft is Cook: Never";

	const test::SProcessResult table = Run({ "query", "type:Texture Width>20", "--cooked=Win64-D3D12", "--columns=$Name,Width" });
	ASSERT_EQ(table.ExitCode, 0) << table.Errors.CStr();
	EXPECT_EQ(LinesOf(table.Output), (std::vector<FString> { "$Name  Width", "Rock   64", "1 record(s)" }));

	const test::SProcessResult headless = Run({ "query", "type:Texture", "--cooked=Win64-Headless" });
	ASSERT_EQ(headless.ExitCode, 0) << headless.Errors.CStr();
	EXPECT_TRUE(headless.Output.Contains("0 record(s)")) << "a target with no RHI has no textures: " << headless.Output.CStr();
}

TEST_F(CookedQueryVerbTest, ACookedQueryRefusesWhatAPackageLacks)
{
	const test::SProcessResult uncooked = Run({ "query", "type:Texture Height>1", "--cooked" });
	EXPECT_EQ(uncooked.ExitCode, 2);
	EXPECT_TRUE(uncooked.Errors.Contains("COOK004 `Height` is not cooked for `frt.Texture`: list it under `Cook.CookedTags`")) << uncooked.Errors.CStr();
	const test::SProcessResult folder = Run({ "query", "dir:/Project/Art", "--cooked" });
	EXPECT_EQ(folder.ExitCode, 2);
	EXPECT_TRUE(folder.Errors.Contains("COOK004 `dir:/Project/Art` is an editor scope: a package has no folders")) << folder.Errors.CStr();
	EXPECT_EQ(Run({ "query", "dir:/Project/Art" }).ExitCode, 0) << "the same query of the project";
	const test::SProcessResult target = Run({ "query", "type:Texture", "--cooked=Win32" });
	EXPECT_EQ(target.ExitCode, 2);
	EXPECT_TRUE(target.Errors.Contains("--cooked=Win32 names no target")) << target.Errors.CStr();
	const test::SProcessResult column = Run({ "query", "type:Texture", "--cooked", "--columns=Height" });
	EXPECT_EQ(column.ExitCode, 2);
	EXPECT_TRUE(column.Errors.Contains("no cooked column 'Height'")) << column.Errors.CStr();
}

TEST_F(CookedQueryVerbTest, DumpTypesTellsWhichKeysShipAndCookedHowManyAssets)
{
	const test::SProcessResult types = Run({ "dump", "types" });
	ASSERT_EQ(types.ExitCode, 0) << types.Errors.CStr();
	EXPECT_EQ(LineAfter(types.Output, "frt.Texture, frt.Texture"), "  Width Int64 cooked, Height Int64, Channels Int64, HasAlpha Bool") << types.Output.CStr();
	EXPECT_TRUE(types.Output.Contains("alias DataTable")) << types.Output.CStr();
	EXPECT_FALSE(types.Output.Contains("frt.TextureSettings")) << "no type of a record";
	const test::SProcessResult cooked = Run({ "dump", "types", "--cooked=Win64-D3D12" });
	ASSERT_EQ(cooked.ExitCode, 0) << cooked.Errors.CStr();
	EXPECT_EQ(LinesOf(cooked.Output).front(), "What ships for Win64-D3D12:");
	EXPECT_EQ(LineAfter(cooked.Output, "frt.Texture: 2 asset(s), 0 sub-asset(s)"), "  $Name Name, Width Int64, $Labels Name[]") << cooked.Output.CStr();
	EXPECT_EQ(LineAfter(cooked.Output, "no row type: 0 row(s) of 1 table(s)"), "  row keys not cooked: no runtime query reads them (meta::CookRowTags)")
		<< cooked.Output.CStr();
}

TEST_F(CookedQueryVerbTest, DumpBundlesRefusesAnAssetThatIsNotPrimary)
{
	const test::SProcessResult bundles = Run({ "dump", "bundles", "/Project/Art/Rock.tga" });
	EXPECT_EQ(bundles.ExitCode, 2);
	EXPECT_TRUE(bundles.Errors.Contains("/Project/Art/Rock.tga is no primary asset, so it has no bundles")) << bundles.Errors.CStr();
	EXPECT_EQ(Run({ "dump", "bundles", "/Project/Art/Nope.tga" }).ExitCode, 2);
}
