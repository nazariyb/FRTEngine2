// The cook verbs through AssetTool (AssetTool/Source/CookCommandlets.cpp and dump's cooked forms in RegistryCommandlets.cpp;
// M6 decision 48; piece I6), over a scratch project with a non-ASCII path, a user data directory and a DDC of its own.
// Invariants: `assets cook` cooks the project's Raw file (and the engine's fonts) into Local/Cooked/<Target>/ and reports it
// in --json; `cook --verify` finds two cooks from empty DDCs byte-identical and leaves no verify directory behind; `why`
// gives the asset's BuildState step and its instigator in the last cook; `size --json` reports the cook's assets; `dump
// chunk` checks each chunk of a chunk file against the cooked registry beside it; `dump cooked-registry` mounts the file
// and says this executable would mount it. Six AssetTool launches, each scanning /Engine, and the cooks build the engine's
// four fonts into their empty DDCs: 0.8 s in Development, 2.3 s in Debug (the Debug AssetTool), which is over the ~2 s rule
// for that reason alone.
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <system_error>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Meta/MigrationsTestUtils.h"

#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaTypes.h"
#include "BuildConfig.h"
#include "EnginePaths.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;


TEST(CookVerbTest, AssetsCookVerifyWhySizeAndTheCookedDumpsRunOverAProject)
{
#if FRT_BUILD_RELEASE
	GTEST_SKIP() << "Release builds no AssetTool";
#else
	const FString suffix = [] ()
	{
		const FString stem = FString::FromPath(platform::GetExecutablePath().stem());
		constexpr FStringLiteral prefix = "Core-Test";
		return FString(stem.View().RightChop(stem.StartsWith(prefix) ? prefix.Len() : stem.Len()));
	} ();
	const std::filesystem::path exe = platform::GetExecutablePath().parent_path() / ("AssetTool" + suffix + ".exe").ToPath();
	ASSERT_TRUE(std::filesystem::exists(exe)) << FString::FromPath(exe).CStr();
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Кукінг AssetTool 烹饪 {}", platform::GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	const std::filesystem::path project = dir / FStringView("Гра 游戏").ToPath();
	ASSERT_TRUE(std::filesystem::create_directories(project / "Content" / "Bin", ec));
	const std::filesystem::path projectFile = project / "CookVerb.frtproject";
	ASSERT_TRUE(platform::WriteFileText(projectFile, FString::Format("[Project]\nName=CookVerb\nEngine={}\n", FString::FromPath(paths::GetEngineDir()))));
	test::meta::WriteCurrentMigrations(project);
	ASSERT_TRUE(platform::WriteFileText(project / "Config" / "Assets.yml", "FormatVersion: 1\nScan:\n  Raw: [ \"/Project/Bin/*.bin\" ]\n"));
	ASSERT_TRUE(platform::WriteFileText(project / "Content" / "Bin" / FStringView("Шрифт.bin").ToPath(), "glyphs glyphs glyphs"));
	// Its meta, as new-meta would write it: a file without one is META001, an error that fails the cook.
	SAssetMeta meta;
	meta.Guid = SGuid::Parse("c6b15e0a9d2f4c7ea1b3d5f7092c4e6a").value_or(SGuid {});
	FString metaText;
	ASSERT_TRUE(EmitMeta(meta, metaText));
	ASSERT_TRUE(platform::WriteFileText(project / "Content" / "Bin" / FStringView("Шрифт.bin.meta").ToPath(), metaText));
	const std::filesystem::path previousUserData = platform::GetEnvironmentPath("FRT_USER_DATA_DIR");
	const std::filesystem::path previousDdc = platform::GetEnvironmentPath("FRT_DDC_DIR");
	ASSERT_TRUE(platform::SetEnvironmentPath("FRT_USER_DATA_DIR", dir / "UserData"));
	ASSERT_TRUE(platform::SetEnvironmentPath("FRT_DDC_DIR", dir / FStringView("Кеш DDC").ToPath()));
	const FString projectOption = "-Project=" + FString::FromPath(projectFile);
	const auto run = [&] (std::vector<FString> Arguments)
	{
		Arguments.push_back(projectOption);
		return test::RunProcess(exe, Arguments, project, std::chrono::seconds(120));
	};

	const test::SProcessResult cook = run({ "cook", "--json" });
	EXPECT_EQ(cook.ExitCode, 0) << cook.Output.CStr() << cook.Errors.CStr();
	EXPECT_TRUE(cook.Output.Contains("\"kind\":\"cook\",\"target\":\"Win64-D3D12\",\"succeeded\":true")) << cook.Output.CStr();
	const std::filesystem::path cooked = GetCookedDir(project, ETarget::Win64_D3D12);
	const std::optional<FString> sources = platform::ReadFileText(cooked / "Metadata" / CookedSourcesFileName.ToPath(), ETextFileEncoding::Raw);
	ASSERT_TRUE(sources.has_value());
	EXPECT_TRUE(sources->Contains("/Project/Bin/Шрифт.bin\n")) << sources->CStr();

	const test::SProcessResult verify = run({ "cook", "--verify", "--json" });
	EXPECT_EQ(verify.ExitCode, 0) << verify.Output.CStr() << verify.Errors.CStr();
	EXPECT_TRUE(verify.Output.Contains("\"kind\":\"verify\"") && verify.Output.Contains("\"differences\":0")) << verify.Output.CStr();
	EXPECT_FALSE(std::filesystem::exists(FString::FromPath(cooked).Append(".verify").ToPath())) << "a verify that matched leaves nothing";

	const test::SProcessResult why = run({ "why", "/Project/Bin/Шрифт.bin", "--json" });
	EXPECT_EQ(why.ExitCode, 0) << why.Output.CStr() << why.Errors.CStr();
	EXPECT_TRUE(why.Output.Contains("\"kind\":\"step\"") && why.Output.Contains("\"builder\":\"Raw\"")) << why.Output.CStr();
	EXPECT_TRUE(why.Output.Contains("\"state\":\"cooked\",\"chain\":\"AllIncluded → /Project/Bin/Шрифт.bin (cook rule: default)\"")) << why.Output.CStr();

	const test::SProcessResult size = run({ "size", "--json", "--top=2" });
	EXPECT_EQ(size.ExitCode, 0) << size.Output.CStr() << size.Errors.CStr();
	EXPECT_TRUE(size.Output.Contains("\"kind\":\"cook\",\"target\":\"Win64-D3D12\",\"assets\":5")) << "the project's file and the engine's four fonts"
		<< size.Output.CStr();

	const std::vector<FString> chunks = [&] ()
	{
		std::vector<FString> files;
		for (std::filesystem::recursive_directory_iterator it(cooked / "Content" / "Chunks", ec), end; !ec && it != end; it.increment(ec))
		{
			if (it->is_regular_file(ec))
			{
				files.push_back(FString::FromPath(it->path()));
			}
		}
		return files;
	} ();
	ASSERT_EQ(chunks.size(), 5u);
	const test::SProcessResult dumpChunk = run({ "dump", "chunk", chunks[0], "--json" });
	EXPECT_EQ(dumpChunk.ExitCode, 0) << dumpChunk.Output.CStr() << dumpChunk.Errors.CStr();
	EXPECT_TRUE(dumpChunk.Output.Contains("\"kind\":\"chunk\",\"index\":1")) << dumpChunk.Output.CStr();
	EXPECT_FALSE(dumpChunk.Output.Contains("\"hashMatches\":false")) << dumpChunk.Output.CStr();

	const test::SProcessResult dumpRegistry = run({ "dump", "cooked-registry", FString::FromPath(cooked / "Content" / CookedRegistryFileName.ToPath()) });
	EXPECT_EQ(dumpRegistry.ExitCode, 0) << dumpRegistry.Output.CStr() << dumpRegistry.Errors.CStr();
	EXPECT_TRUE(dumpRegistry.Output.Contains("cooked registry: format 1, target Win64-D3D12")) << dumpRegistry.Output.CStr();
	EXPECT_TRUE(dumpRegistry.Output.Contains("this executable mounts it")) << dumpRegistry.Output.CStr();

	platform::SetEnvironmentPath("FRT_USER_DATA_DIR", previousUserData);
	platform::SetEnvironmentPath("FRT_DDC_DIR", previousDdc);
	std::filesystem::remove_all(dir, ec);
#endif
}
