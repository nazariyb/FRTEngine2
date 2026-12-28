// AssetTool's verbs over what a package would hold (design §10.6, §13.1), on a scratch project whose rule file ships two of
// the engine's keys: `query --cooked` answers a runtime query as the package does - its records, its columns, its order, its
// refusals - for this executable's target or a named one, `query --cooked-registry` of a file a cook wrote, `dump types`
// tells which keys ship and `--cooked` what ships of them, and `dump bundles` refuses an asset that is not primary. With the
// test game's types besides: `dump bundles` prints a bundle's members, what a member brings by its own bundle and what the
// package leaves out; `query`, with --cooked and without, and `dump types --cooked` answer with every record's computed tags,
// and a cook from cold ships those of thousands; a name an asset had before finds it in a query, and `explain` lists those
// names. Release builds no AssetTool: skipped there.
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
#include "TestGame/TestGame.h"
#include "TestProcess.h"

#include "Assets/Cook/Cooker.h"
#include "Assets/Targets.h"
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
	virtual void SetUp () override
	{
#if FRT_BUILD_RELEASE
		GTEST_SKIP() << "Release builds no AssetTool";
#else
		ASSERT_TRUE(std::filesystem::exists(GetAssetToolPath()));
		Tree = std::make_unique<test::rules::CRulesTree>("Запит 查询");
		const std::filesystem::path project = Tree->Tree.ProjectDir();
		ASSERT_TRUE(platform::WriteFileText(
			project / "CookedQuery.frtproject",
			FString::Format("[Project]\nName=CookedQuery\nEngine={}\n", FString::FromPath(paths::GetEngineDir()))));
		test::meta::WriteCurrentMigrations(project);
		UserData.emplace("FRT_USER_DATA_DIR", FString::FromPath(Tree->Tree.Root / "UserData"));
		Ddc.emplace("FRT_DDC_DIR", FString::FromPath(Tree->Tree.Root / "Ddc"));
		Tree->WriteProjectRules(
			"FormatVersion: 1\nRules:\n  - { Match: \"/Project/Never/**\", Cook: Never }\n  - { Match: \"/Project/Art/**\", Labels: [ Art ] }\n"
			"Cook:\n  CookedTags: { frt.Texture: [ Width, $Labels ] }\n");
		WriteImage("Art/Rock.tga", 64u);
		WriteImage("Art/Sand.tga", 16u);
		WriteImage("Never/Draft.tga", 128u);
		Write("Tables/Stats.frt", "$type: frt.DataTable\n$rowType: Game.Stat\nRows: { }\n");
#endif
	}

	virtual void TearDown () override
	{
		Ddc.reset();
		UserData.reset();
		Tree.reset();
	}

	[[nodiscard]] static FString GuidOf (FStringView Relative)
	{
		return assets::MakeDerivedGuid(assets::SGuid {}, "cooked-query-verb", Relative).ToString();
	}

	void Write (FStringView Relative, FStringView Text, FStringView MoreMeta = {}) const
	{
		Tree->WriteProjectContent(Relative, Text);
		Tree->WriteProjectContent(
			FString::Format("{}.meta", Relative).View(),
			FString::Format("FormatVersion: 1\nGuid: {}\n{}", GuidOf(Relative), MoreMeta).View());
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
		Arguments.insert(
			Arguments.begin(), "-Project=" + FString::FromPath(Tree->Tree.ProjectDir() / "CookedQuery.frtproject"));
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
		const auto it =
			std::find_if(lines.begin(), lines.end(), [Head] (const FString& Line) { return Line.StartsWith(Head); });
		return it != lines.end() && it + 1 != lines.end() ? *(it + 1) : FString();
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::optional<test::CScopedEnvironment> UserData;
	std::optional<test::CScopedEnvironment> Ddc;
};


// The same project with the test game as its module, in the variant whose TestGame.Kit declares bundles.
class CookedQueryGameTest : public CookedQueryVerbTest
{
protected:
	virtual void SetUp () override
	{
		CookedQueryVerbTest::SetUp();
		if (IsSkipped() || HasFatalFailure())
		{
			return;
		}
		const std::filesystem::path project = Tree->Tree.ProjectDir();
		const std::filesystem::path built =
			test_game::GetModuleFile(test_game::GetTestBinariesDir(), test_game::ModuleName);
		ASSERT_TRUE(platform::Stat(built).has_value())
			<< "the test game is not built: " << FString::FromPath(built).CStr();
		const std::filesystem::path binaries = project / "Binaries" / test_game::GetTestBinariesDir().filename();
		std::error_code ec;
		std::filesystem::create_directories(binaries, ec);
		std::filesystem::copy_file(
			built, test_game::GetModuleFile(binaries, "TestGame"), std::filesystem::copy_options::overwrite_existing,
			ec);
		ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
		ASSERT_TRUE(platform::WriteFileText(
			project / "CookedQuery.frtproject",
			FString::Format(
				"[Project]\nName=CookedQuery\nModule=TestGame\nEngine={}\n",
				FString::FromPath(paths::GetEngineDir()))));
		Variant.emplace("FRT_TEST_GAME_VARIANT", "bundles");
		Tree->WriteProjectRules("FormatVersion: 1\nRules:\n  - { Match: \"/Project/Never/**\", Cook: Never }\n");
	}

	virtual void TearDown () override
	{
		Variant.reset();
		CookedQueryVerbTest::TearDown();
	}

	[[nodiscard]] static FString RefTo (FStringView Relative)
	{
		return FString::Format("{{ $asset: {}, path: /Project/{} }}", GuidOf(Relative), Relative);
	}

	std::optional<test::CScopedEnvironment> Variant;
};
}


TEST_F(CookedQueryVerbTest, ACookedQueryAnswersWithThePackagesRecordsColumnsAndOrder)
{
	const test::SProcessResult json = Run({ "query", "type:Texture order:Width", "--cooked=Win64-D3D12", "--json" });
	ASSERT_EQ(json.ExitCode, 0) << json.Errors.CStr();
	const std::vector<FString> lines = LinesOf(json.Output);
	ASSERT_EQ(lines.size(), 3u) << json.Output.CStr();
	EXPECT_TRUE(lines[0].Contains("\"name\":\"Sand\"") && lines[0].Contains("\"path\":\"/Project/Art/Sand.tga\""))
		<< lines[0].CStr();
	EXPECT_TRUE(lines[0].Contains("\"Width\":\"16\"") && lines[0].Contains("\"labels\":[\"Art\"]")) << lines[0].CStr();
	EXPECT_FALSE(lines[0].Contains("Height")) << "a key the rule file does not list: " << lines[0].CStr();
	EXPECT_TRUE(lines[1].Contains("\"name\":\"Rock\"")) << lines[1].CStr();
	EXPECT_EQ(lines[2], "{\"shown\":2}") << "the draft is Cook: Never";

	const test::SProcessResult table =
		Run({ "query", "type:Texture Width>20", "--cooked=Win64-D3D12", "--columns=$Name,Width" });
	ASSERT_EQ(table.ExitCode, 0) << table.Errors.CStr();
	EXPECT_EQ(LinesOf(table.Output), (std::vector<FString> { "$Name  Width", "Rock   64", "1 record(s)" }));

	const test::SProcessResult headless = Run({ "query", "type:Texture", "--cooked=Win64-Headless" });
	ASSERT_EQ(headless.ExitCode, 0) << headless.Errors.CStr();
	EXPECT_TRUE(headless.Output.Contains("0 record(s)"))
		<< "a target with no RHI has no textures: " << headless.Output.CStr();
}

// The file a cook wrote answers as `--cooked` does; the project behind it has moved on.
TEST_F(CookedQueryVerbTest, ACookedRegistryFileAnswersAQueryAsThePackageItIsPartOf)
{
	// The row type is no type of this project, which a cook does not take.
	std::error_code ec;
	std::filesystem::remove_all(Tree->Tree.ProjectContent() / "Tables", ec);
	const test::SProcessResult cook = Run({ "cook", "--target=Win64-D3D12" });
	ASSERT_EQ(cook.ExitCode, 0) << cook.Errors.CStr() << cook.Output.CStr();
	const FString file = FString::FromPath(
		assets::GetCookedDir(Tree->Tree.ProjectDir(), assets::ETarget::Win64_D3D12) / "Content" / "AssetRegistry.bin");
	const std::vector<FString> query { "query", "type:Texture order:Width", "--json" };
	const auto with = [] (std::vector<FString> Arguments, const FString& More)
	{
		Arguments.push_back(More);
		return Arguments;
	};
	const test::SProcessResult project = Run(with(query, "--cooked=Win64-D3D12"));
	ASSERT_EQ(LinesOf(project.Output).size(), 3u) << project.Output.CStr() << project.Errors.CStr();
	WriteImage("Art/Clay.tga", 8u);
	const test::SProcessResult cooked = Run(with(query, "--cooked-registry=" + file));
	EXPECT_EQ(cooked.ExitCode, 0) << cooked.Errors.CStr();
	EXPECT_EQ(LinesOf(cooked.Output), LinesOf(project.Output));
	EXPECT_EQ(LinesOf(Run(with(query, "--cooked=Win64-D3D12")).Output).size(), 4u) << "the project has one more";

	const test::SProcessResult uncooked = Run({ "query", "type:Texture Height>1", "--cooked-registry=" + file });
	EXPECT_EQ(uncooked.ExitCode, 2);
	EXPECT_TRUE(uncooked.Errors.Contains("COOK004 `Height` is not cooked for `frt.Texture`")) << uncooked.Errors.CStr();
	EXPECT_EQ(Run({ "query", "type:Texture", "--cooked-registry=" + file, "--cooked" }).ExitCode, 2)
		<< "one of the two";
	EXPECT_EQ(Run({ "query", "type:Texture", "--cooked-registry" }).ExitCode, 2) << "no file";
	EXPECT_EQ(Run({ "query", "type:Texture", "--cooked-registry=" + file + ".none" }).ExitCode, 2);
	ASSERT_TRUE(platform::WriteFileText(Tree->Tree.ProjectDir() / "Other.bin", "no registry"));
	const test::SProcessResult other = Run({ "query", "type:Texture", "--cooked-registry=Other.bin" });
	EXPECT_EQ(other.ExitCode, 1);
	EXPECT_TRUE(other.Errors.Contains("LOAD005")) << other.Errors.CStr();
}

TEST_F(CookedQueryVerbTest, ACookedQueryRefusesWhatAPackageLacks)
{
	const test::SProcessResult uncooked = Run({ "query", "type:Texture Height>1", "--cooked" });
	EXPECT_EQ(uncooked.ExitCode, 2);
	EXPECT_TRUE(
		uncooked.Errors.Contains("COOK004 `Height` is not cooked for `frt.Texture`: list it under `Cook.CookedTags`"))
		<< uncooked.Errors.CStr();
	const test::SProcessResult folder = Run({ "query", "dir:/Project/Art", "--cooked" });
	EXPECT_EQ(folder.ExitCode, 2);
	EXPECT_TRUE(folder.Errors.Contains("COOK004 `dir:/Project/Art` is an editor scope: a package has no folders"))
		<< folder.Errors.CStr();
	EXPECT_EQ(Run({ "query", "dir:/Project/Art" }).ExitCode, 0) << "the same query of the project";
	const test::SProcessResult vcs = Run({ "query", "type:Texture vcs:modified", "--cooked" });
	EXPECT_EQ(vcs.ExitCode, 2);
	EXPECT_TRUE(vcs.Errors.Contains("COOK004 `$Vcs` is an editor scope: a package has no version control"))
		<< vcs.Errors.CStr();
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
	EXPECT_EQ(
		LineAfter(types.Output, "frt.Texture, frt.Texture"),
		"  Width Int64 cooked, Height Int64, Channels Int64, HasAlpha Bool")
		<< types.Output.CStr();
	EXPECT_TRUE(types.Output.Contains("alias DataTable")) << types.Output.CStr();
	EXPECT_FALSE(types.Output.Contains("frt.TextureSettings")) << "no type of a record";
	const test::SProcessResult cooked = Run({ "dump", "types", "--cooked=Win64-D3D12" });
	ASSERT_EQ(cooked.ExitCode, 0) << cooked.Errors.CStr();
	EXPECT_EQ(LinesOf(cooked.Output).front(), "What ships for Win64-D3D12:");
	EXPECT_EQ(
		LineAfter(cooked.Output, "frt.Texture: 2 asset(s), 0 sub-asset(s)"),
		"  $Name Name, Width Int64, $Labels Name[]")
		<< cooked.Output.CStr();
	EXPECT_EQ(
		LineAfter(cooked.Output, "no row type: 0 row(s) of 1 table(s)"),
		"  row keys not cooked: no runtime query reads them (meta::CookRowTags)")
		<< cooked.Output.CStr();
}

TEST_F(CookedQueryVerbTest, DumpBundlesRefusesAnAssetThatIsNotPrimary)
{
	const test::SProcessResult bundles = Run({ "dump", "bundles", "/Project/Art/Rock.tga" });
	EXPECT_EQ(bundles.ExitCode, 2);
	EXPECT_TRUE(bundles.Errors.Contains("/Project/Art/Rock.tga is no primary asset, so it has no bundles"))
		<< bundles.Errors.CStr();
	EXPECT_EQ(Run({ "dump", "bundles", "/Project/Art/Nope.tga" }).ExitCode, 2);
}

// The kit's UI bundle has a gadget and two kits, one of which the package leaves out; the other kit's UI bundle has a gadget of
// its own and the first kit again. Its World bundle is empty.
TEST_F(CookedQueryGameTest, DumpBundlesPrintsTheMembersWhatAMembersOwnBundleBringsAndWhatIsLeftOut)
{
	Write("Gadgets/Badge.frt", "$type: TestGame.Gadget\n");
	Write("Gadgets/Buckle.frt", "$type: TestGame.Gadget\n");
	Write("Never/Spare.frt", "$type: TestGame.Kit\n");
	Write(
		"Kits/Belt.frt",
		FString::Format(
			"$type: TestGame.Kit\nEmblem: {}\nParts:\n  - {}\n", RefTo("Gadgets/Buckle.frt"), RefTo("Kits/Hero.frt")));
	Write(
		"Kits/Hero.frt",
		FString::Format(
			"$type: TestGame.Kit\nEmblem: {}\nParts:\n  - {}\n  - {}\n", RefTo("Gadgets/Badge.frt"),
			RefTo("Kits/Belt.frt"), RefTo("Never/Spare.frt")));

	const test::SProcessResult text = Run({ "dump", "bundles", "/Project/Kits/Hero.frt" });
	ASSERT_EQ(text.ExitCode, 0) << text.Errors.CStr();
	std::vector<FString> lines = LinesOf(text.Output);
	ASSERT_EQ(lines.size(), 7u) << text.Output.CStr();
	std::sort(lines.begin() + 2, lines.begin() + 4);   // the two direct members, in the order of their ids
	EXPECT_EQ(
		lines,
		(std::vector<FString> {
			"/Project/Kits/Hero.frt (Kit:Hero, TestGame.Kit): 2 bundle(s)",
			"  UI: 2 member(s), 3 asset(s) in all",
			"    Kit:Belt",
			"    TestGame.Gadget:Badge",
			"    TestGame.Gadget:Buckle  (through a member's own bundle)",
			"    Kit:Spare  (left out of the package)",
			"  World: 0 member(s), 0 asset(s) in all"
		}))
		<< text.Output.CStr();

	const test::SProcessResult json = Run({ "dump", "bundles", "/Project/Kits/Hero.frt", "--json" });
	ASSERT_EQ(json.ExitCode, 0) << json.Errors.CStr();
	lines = LinesOf(json.Output);
	ASSERT_EQ(lines.size(), 2u) << json.Output.CStr();
	EXPECT_TRUE(lines[0].Contains("\"primaryId\":\"Kit:Hero\"") && lines[0].Contains("\"bundle\":\"UI\""))
		<< lines[0].CStr();
	EXPECT_TRUE(lines[0].Contains("\"omitted\":[\"Kit:Spare\"]")) << lines[0].CStr();
	EXPECT_TRUE(lines[0].Contains("\"TestGame.Gadget:Buckle\"]")) << "the expansion ends with it: " << lines[0].CStr();
	EXPECT_TRUE(lines[1].Contains("\"bundle\":\"World\",\"members\":[],\"omitted\":[],\"expansion\":[]"))
		<< lines[1].CStr();
}

// A kit's PartCount is computed by the game's code after the scan, on the main thread, one kit at a time.
TEST_F(CookedQueryGameTest, AVerbThatAnswersByComputedTagsWaitsForThem)
{
	Write("Kits/Belt.frt", "$type: TestGame.Kit\n");
	Write("Kits/Hero.frt", FString::Format("$type: TestGame.Kit\nParts:\n  - {}\n", RefTo("Kits/Belt.frt")));
	Write("Kits/Pouch.frt", "$type: TestGame.Kit\n");
	const test::SProcessResult project = Run({ "query", "type:TestGame.Kit order:$Name", "--columns=$Name,PartCount" });
	EXPECT_EQ(project.ExitCode, 0) << project.Errors.CStr();
	EXPECT_EQ(
		LinesOf(project.Output),
		(std::vector<FString> { "$Name  PartCount", "Belt   0", "Hero   1", "Pouch  0", "3 of 3 record(s)" }));
	const test::SProcessResult cooked =
		Run({ "query", "type:TestGame.Kit order:$Name", "--columns=$Name,PartCount", "--cooked" });
	EXPECT_EQ(cooked.ExitCode, 0) << cooked.Errors.CStr();
	EXPECT_EQ(
		LinesOf(cooked.Output),
		(std::vector<FString> { "$Name  PartCount", "Belt   0", "Hero   1", "Pouch  0", "3 record(s)" }));
	const test::SProcessResult types = Run({ "dump", "types", "--cooked" });
	EXPECT_EQ(types.ExitCode, 0) << types.Errors.CStr();
	EXPECT_EQ(
		LineAfter(types.Output, "TestGame.Kit: 3 asset(s), 0 sub-asset(s)"),
		"  $Name Name, $PrimaryName Name, PartCount Int64")
		<< types.Output.CStr();
}

// The kits' tags take the main thread longer than one frame gives them, and nothing has them yet: the cook waits for all of them
// and writes what one writes that finds them in the registry's snapshot and the payloads in the DDC.
TEST_F(CookedQueryGameTest, ACookFromColdHoldsEveryComputedTagAndWritesWhatAWarmOneDoes)
{
	constexpr uint32 KitCount = 2000u;
	std::error_code ec;
	std::filesystem::remove_all(Tree->Tree.ProjectContent() / "Tables", ec);   // its row type is none of the game's
	std::vector<FString> expected { "$Name     PartCount" };
	for (uint32 i = 0u; i < KitCount; ++i)
	{
		FString text("$type: TestGame.Kit\n");
		for (uint32 part = 0u; part < i % 4u; ++part)
		{
			text += FString::Format(
				"{}  - {}\n", part == 0u ? "Parts:\n" : "", RefTo(FString::Format("Kits/Kit_{:04}.frt", part)));
		}
		Write(FString::Format("Kits/Kit_{:04}.frt", i), text);
		expected.push_back(FString::Format("Kit_{:04}  {}", i, i % 4u));
	}
	expected.push_back(FString::Format("{} record(s)", KitCount));
	const std::filesystem::path file =
		assets::GetCookedDir(Tree->Tree.ProjectDir(), assets::ETarget::Win64_D3D12) / "Content" / "AssetRegistry.bin";
	const auto cook = [&] (const char* Which)
	{
		const test::SProcessResult run = Run({ "cook", "--target=Win64-D3D12" });
		EXPECT_EQ(run.ExitCode, 0) << Which << ": " << run.Errors.CStr() << run.Output.CStr();
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(file);
		EXPECT_TRUE(bytes.has_value()) << Which;
		return bytes.value_or(std::vector<uint8> {});
	};
	const std::vector<uint8> cold = cook("the first cook");
	ASSERT_FALSE(cold.empty());
	const test::SProcessResult query = Run({
		"query", "type:TestGame.Kit order:$Name", "--columns=$Name,PartCount", "--limit=100000",
		"--cooked-registry=" + FString::FromPath(file)
	});
	EXPECT_EQ(query.ExitCode, 0) << query.Errors.CStr();
	const std::vector<FString> lines = LinesOf(query.Output);
	ASSERT_EQ(lines.size(), expected.size());
	EXPECT_EQ(
		std::mismatch(lines.begin(), lines.end(), expected.begin()).first - lines.begin(),
		static_cast<ptrdiff_t>(lines.size()))
		<< "the first line that is another";
	const test::SProcessResult scan = Run({ "scan" });
	EXPECT_EQ(scan.ExitCode, 0) << scan.Errors.CStr() << scan.Output.CStr();
	const std::vector<uint8> warm = cook("the second cook");
	EXPECT_TRUE(cold == warm) << cold.size() << " and " << warm.size() << " bytes";
}

TEST_F(CookedQueryGameTest, ANameAnAssetHadBeforeFindsItAndExplainListsIt)
{
	Write("Weapons/Rifle.frt", "$type: TestGame.Weapon\n$version: 2\n", "FormerNames: [ Carbine, Musket ]\n");
	Write("Weapons/Blunderbuss.frt", "$type: TestGame.Weapon\n$version: 2\n", "FormerNames: [ Musket ]\n");
	Write("Gadgets/Sling.frt", FString::Format("$type: TestGame.Gadget\nWeapon: {}\n", RefTo("Weapons/Rifle.frt")));
	const test::SProcessResult query = Run({ "query", "ref:Weapon:Carbine", "--columns=$Path" });
	ASSERT_EQ(query.ExitCode, 0) << query.Errors.CStr();
	EXPECT_EQ(
		LinesOf(query.Output), (std::vector<FString> { "$Path", "/Project/Gadgets/Sling.frt", "1 of 1 record(s)" }));
	EXPECT_EQ(Run({ "query", "ref:Weapon:Musket" }).ExitCode, 2) << "two assets had it";

	const test::SProcessResult text = Run({ "explain", "/Project/Weapons/Rifle.frt" });
	ASSERT_EQ(text.ExitCode, 0) << text.Errors.CStr();
	EXPECT_EQ(
		LineAfter(text.Output, "  formerly  Carbine (its meta's FormerNames)"),
		"  formerly  Musket (its meta's FormerNames; finds nothing or another asset, NAME003)")
		<< text.Output.CStr();
	const test::SProcessResult json = Run({ "explain", "/Project/Weapons/Rifle.frt", "--json" });
	EXPECT_TRUE(json.Output.Contains("\"formerNames\":[\"Carbine\",\"Musket\"]")) << json.Output.CStr();
}
