// The cook verbs through AssetTool (AssetTool/Source/CookCommandlets.cpp and dump's cooked forms in RegistryCommandlets.cpp;
// M6 decision 48; piece I6), over a scratch project with a non-ASCII path, a user data directory and a DDC of its own.
// Invariants: `assets cook` cooks the project's Raw file (and the engine's fonts) into Local/Cooked/<Target>/ and reports it
// in --json; `cook --verify` removes an earlier verify's directory, its files past MAX_PATH included, finds two cooks from
// empty DDCs byte-identical and leaves no verify directory behind; `why` gives the asset's BuildState step and its
// instigator in the last cook; `size --json` reports the cook's assets; `dump
// chunk` checks each chunk of a chunk file against the cooked registry beside it; `dump cooked-registry` mounts the file
// and says this executable would mount it. Six AssetTool launches, each scanning /Engine, and the cooks build the engine's
// four fonts into their empty DDCs: 0.8 s in Development, 2.3 s in Debug (the Debug AssetTool), which is over the ~2 s rule
// for that reason alone. The target is this configuration's own (an AssetTool of the same suffix cooks for it by default:
// Win64-D3D12, or Win64-Headless under a *-Headless Core-Test), and the environment the runs need is put back and the
// scratch directory removed however the test ends.
// Materials (M7, piece I7) and textures (M8, piece I8): over a project with a frt.Material document referencing a texture,
// `dump asset` prints the material's present mask by the decided leaves' key paths and its payload as a document
// (ReadCookedTree, the texture by its GUID), and the texture's container, header (format, size, colour space, mean colour,
// tight and footprint bytes) and mip table (chunk, offset) through ReadCookedContainer and ReadCookedTexturePayload;
// `dump cooked-registry` lists the texture as a cooked record with its chunks (text and --json), `dump chunk` of the
// material's chunk file prints the same mask and document and of the texture's the same header and mips; `cook
// --verify` checks every chunk of its first cook against its DDC value's raw hash (M8 decision 2), the textures' Header
// and Tail among them (the asset and chunk counts exact), and `size --ddc` counts the values the project's BuildState
// points at per asset type (decision 30). For Win64-Headless (a *-Headless Core-Test) the texture has no build and is
// excluded.
// Ten AssetTool launches over a three-asset project, the verify's two cooks building the engine's fonts into empty DDCs:
// 1.2 s in Development, 3.3 s in Debug (the Debug AssetTool), over the ~2 s rule in Debug for that reason alone (M7's
// four launches took 1.4 s there).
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


namespace
{
// The path of this configuration's AssetTool beside this Core-Test (Core-Test<suffix>.exe -> AssetTool<suffix>.exe).
std::filesystem::path AssetToolBesideCoreTest ()
{
	const FString stem = FString::FromPath(platform::GetExecutablePath().stem());
	constexpr FStringLiteral prefix = "Core-Test";
	const FString suffix(stem.View().RightChop(stem.StartsWith(prefix) ? prefix.Len() : stem.Len()));
	return platform::GetExecutablePath().parent_path() / ("AssetTool" + suffix + ".exe").ToPath();
}
}


namespace
{
// FRT_USER_DATA_DIR and FRT_DDC_DIR pointed into Dir for the AssetTool runs, and on any exit (a failed ASSERT returns early)
// put back as they were, with Dir removed: nothing of this test reaches the tests after it.
class CScopedCookVerbEnvironment
{
public:
	explicit CScopedCookVerbEnvironment (std::filesystem::path InDir)
		: Dir(std::move(InDir))
		, PreviousUserData(platform::GetEnvironmentPath("FRT_USER_DATA_DIR"))
		, PreviousDdc(platform::GetEnvironmentPath("FRT_DDC_DIR"))
	{}

	~CScopedCookVerbEnvironment ()
	{
		platform::SetEnvironmentPath("FRT_USER_DATA_DIR", PreviousUserData);
		platform::SetEnvironmentPath("FRT_DDC_DIR", PreviousDdc);
		(void)platform::RemoveTree(Dir);
	}

	CScopedCookVerbEnvironment (const CScopedCookVerbEnvironment&) = delete;
	CScopedCookVerbEnvironment& operator= (const CScopedCookVerbEnvironment&) = delete;

	[[nodiscard]] bool Set (const std::filesystem::path& UserData, const std::filesystem::path& Ddc) const
	{
		return platform::SetEnvironmentPath("FRT_USER_DATA_DIR", UserData)
			&& platform::SetEnvironmentPath("FRT_DDC_DIR", Ddc);
	}

private:
	std::filesystem::path Dir;
	std::filesystem::path PreviousUserData;
	std::filesystem::path PreviousDdc;
};
}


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
	}();
	const std::filesystem::path exe =
		platform::GetExecutablePath().parent_path() / ("AssetTool" + suffix + ".exe").ToPath();
	ASSERT_TRUE(std::filesystem::exists(exe)) << FString::FromPath(exe).CStr();
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Кукінг AssetTool 烹饪 {}", platform::GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	const CScopedCookVerbEnvironment environment(dir);
	const std::filesystem::path project = dir / FStringView("Гра 游戏").ToPath();
	ASSERT_TRUE(std::filesystem::create_directories(project / "Content" / "Bin", ec));
	const std::filesystem::path projectFile = project / "CookVerb.frtproject";
	ASSERT_TRUE(platform::WriteFileText(
		projectFile,
		FString::Format("[Project]\nName=CookVerb\nEngine={}\n", FString::FromPath(paths::GetEngineDir()))));
	test::meta::WriteCurrentMigrations(project);
	ASSERT_TRUE(platform::WriteFileText(
		project / "Config" / "Assets.yml", "FormatVersion: 1\nScan:\n  Raw: [ \"/Project/Bin/*.bin\" ]\n"));
	ASSERT_TRUE(platform::WriteFileText(
		project / "Content" / "Bin" / FStringView("Шрифт.bin").ToPath(), "glyphs glyphs glyphs"));
	// Its meta, as new-meta would write it: a file without one is META001, an error that fails the cook.
	SAssetMeta meta;
	meta.Guid = SGuid::Parse("c6b15e0a9d2f4c7ea1b3d5f7092c4e6a").value_or(SGuid {});
	FString metaText;
	ASSERT_TRUE(EmitMeta(meta, metaText));
	ASSERT_TRUE(
		platform::WriteFileText(project / "Content" / "Bin" / FStringView("Шрифт.bin.meta").ToPath(), metaText));
	ASSERT_TRUE(environment.Set(dir / "UserData", dir / FStringView("Кеш DDC").ToPath()));
	const ETarget target = GetCurrentTarget();
	const FStringView targetName = GetTargetDesc(target).Name;
	const FString projectOption = "-Project=" + FString::FromPath(projectFile);
	const auto run = [&] (std::vector<FString> Arguments)
	{
		Arguments.push_back(projectOption);
		return test::RunProcess(exe, Arguments, project, std::chrono::seconds(120));
	};

	const test::SProcessResult cook = run({ "cook", "--json" });
	EXPECT_EQ(cook.ExitCode, 0) << cook.Output.CStr() << cook.Errors.CStr();
	EXPECT_TRUE(
		cook.Output.Contains(FString::Format("\"kind\":\"cook\",\"target\":\"{}\",\"succeeded\":true", targetName)))
		<< cook.Output.CStr();
	const std::filesystem::path cooked = GetCookedDir(project, target);
	const std::optional<FString> sources =
		platform::ReadFileText(cooked / "Metadata" / CookedSourcesFileName.ToPath(), ETextFileEncoding::Raw);
	ASSERT_TRUE(sources.has_value());
	EXPECT_TRUE(sources->Contains("/Project/Bin/Шрифт.bin\n")) << sources->CStr();

	// An earlier verify's leftover, past MAX_PATH as a DDC file is from a project root of about 164 characters: it goes
	// before the cooks (their DDCs start empty) and the verify that matched leaves nothing either (I6b).
	const std::filesystem::path verifyDir = FString::FromPath(cooked).Append(".verify").ToPath();
	FString deep;
	for (uint32 letter = 0u; letter < 200u; ++letter)
	{
		deep.Append("д");
	}
	const std::filesystem::path leftover =
		verifyDir / "A" / "DDC" / deep.ToPath() / FStringView("Залишок.val").ToPath();
	ASSERT_GE(leftover.native().size(), 260u) << "the premise: past MAX_PATH";
	ASSERT_TRUE(platform::WriteFileBytes(leftover, FStringView("stale").AsBytes()));
	const test::SProcessResult verify = run({ "cook", "--verify", "--json" });
	EXPECT_EQ(verify.ExitCode, 0) << verify.Output.CStr() << verify.Errors.CStr();
	EXPECT_TRUE(verify.Output.Contains("\"kind\":\"verify\"") && verify.Output.Contains("\"differences\":0"))
		<< verify.Output.CStr();
	EXPECT_FALSE(platform::Stat(verifyDir).has_value()) << "a verify that matched leaves nothing";

	const test::SProcessResult why = run({ "why", "/Project/Bin/Шрифт.bin", "--json" });
	EXPECT_EQ(why.ExitCode, 0) << why.Output.CStr() << why.Errors.CStr();
	EXPECT_TRUE(why.Output.Contains("\"kind\":\"step\"") && why.Output.Contains("\"builder\":\"Raw\""))
		<< why.Output.CStr();
	EXPECT_TRUE(why.Output.Contains(
		"\"state\":\"cooked\",\"chain\":\"AllIncluded → /Project/Bin/Шрифт.bin (cook rule: default)\""))
		<< why.Output.CStr();

	const test::SProcessResult size = run({ "size", "--json", "--top=2" });
	EXPECT_EQ(size.ExitCode, 0) << size.Output.CStr() << size.Errors.CStr();
	EXPECT_TRUE(size.Output.Contains(FString::Format("\"kind\":\"cook\",\"target\":\"{}\",\"assets\":5", targetName)))
		<< "the project's file and the engine's four fonts" << size.Output.CStr();
	EXPECT_TRUE(size.Output.Contains(FString::Format(
		"{{\"kind\":\"registrySection\",\"target\":\"{}\",\"section\":\"RECORDS\",\"entries\":5,\"bytes\":",
		targetName)))
		<< size.Output.CStr();

	const std::vector<FString> chunks = [&] ()
	{
		std::vector<FString> files;
		for (std::filesystem::recursive_directory_iterator it(cooked / "Content" / "Chunks", ec), end; !ec && it != end;
			it.increment(ec))
		{
			if (it->is_regular_file(ec))
			{
				files.push_back(FString::FromPath(it->path()));
			}
		}
		return files;
	}();
	ASSERT_EQ(chunks.size(), 5u);
	const test::SProcessResult dumpChunk = run({ "dump", "chunk", chunks[0], "--json" });
	EXPECT_EQ(dumpChunk.ExitCode, 0) << dumpChunk.Output.CStr() << dumpChunk.Errors.CStr();
	EXPECT_TRUE(dumpChunk.Output.Contains("\"kind\":\"chunk\",\"index\":1")) << dumpChunk.Output.CStr();
	EXPECT_FALSE(dumpChunk.Output.Contains("\"hashMatches\":false")) << dumpChunk.Output.CStr();

	const test::SProcessResult dumpRegistry =
		run({ "dump", "cooked-registry", FString::FromPath(cooked / "Content" / CookedRegistryFileName.ToPath()) });
	EXPECT_EQ(dumpRegistry.ExitCode, 0) << dumpRegistry.Output.CStr() << dumpRegistry.Errors.CStr();
	EXPECT_TRUE(dumpRegistry.Output.Contains(FString::Format("cooked registry: format 3, target {}", targetName)))
		<< dumpRegistry.Output.CStr();
	EXPECT_TRUE(dumpRegistry.Output.Contains("this executable mounts it")) << dumpRegistry.Output.CStr();
#endif
}


TEST(CookVerbTest, DumpShowsAMaterialsMaskAndDocumentATexturesHeaderAndMipsAndTheCookedRegistrysTextureRecord)
{
#if FRT_BUILD_RELEASE
	GTEST_SKIP() << "Release builds no AssetTool";
#else
	const std::filesystem::path exe = AssetToolBesideCoreTest();
	ASSERT_TRUE(std::filesystem::exists(exe)) << FString::FromPath(exe).CStr();
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Матеріал AssetTool 材质 {}", platform::GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	const CScopedCookVerbEnvironment environment(dir);
	const std::filesystem::path project = dir / FStringView("Гра 游戏").ToPath();
	const std::filesystem::path projectFile = project / "CookMaterial.frtproject";
	ASSERT_TRUE(platform::WriteFileText(
		projectFile,
		FString::Format("[Project]\nName=CookMaterial\nEngine={}\n", FString::FromPath(paths::GetEngineDir()))));
	test::meta::WriteCurrentMigrations(project);
	ASSERT_TRUE(platform::WriteFileText(project / "Config" / "Assets.yml", "FormatVersion: 1\n"));
	constexpr const char* textureGuid = "7c1d2e3f4a5b4c6d8e7f9a0b1c2d3e4f";
	constexpr const char* materialGuid = "8d2e3f4a5b6c4d7e9f8a0b1c2d3e4f5a";
	constexpr FStringLiteral texturePath = "/Project/Текстури/Камінь.tga";
	constexpr FStringLiteral materialPath = "/Project/Матеріали/Камінь.frt";
	const auto write = [&] (FStringView MountPath, const char* Guid, std::span<const uint8> Bytes)
	{
		const std::filesystem::path file = project / "Content" / MountPath.RightChop(9u).ToPath();
		std::filesystem::path meta = file;
		meta += ".meta";
		return platform::WriteFileBytes(file, Bytes)
			&& platform::WriteFileText(meta, FString::Format("FormatVersion: 1\nGuid: {}\n", Guid));
	};
	// A 2x2 uncompressed 32-bit TGA, rows top to bottom (BGRA texels), which the Texture builder decodes and builds (M8):
	// its two mips (2x2, 1x1) are its Tail, one bulk chunk.
	const std::vector<uint8> tga = {
		0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 2, 0, 32, 0x28, 0x10, 0x20, 0x30, 0xFF, 0x40, 0x50, 0x60, 0xFF, 0x70,
		0x80, 0x90, 0xFF, 0xA0, 0xB0, 0xC0, 0xFF
	};
	ASSERT_TRUE(write(texturePath, textureGuid, tga));
	// A copy of it under another name and GUID, which nothing references: cooked as its own asset, its values the same bytes
	// as the first one's (a texture's Header names no id), so size --ddc counts them once.
	ASSERT_TRUE(write("/Project/Текстури/Копія.tga", "9e3f4a5b6c7d4e8f9a0b1c2d3e4f5a6b", tga));
	const FString material = FString::Format(
		"$type: frt.Material\n$version: 4\nalbedo: {{ texture: {{ $asset: {}, path: {} }} }}\nroughness: 0.5\n",
		textureGuid, texturePath);
	ASSERT_TRUE(write(materialPath, materialGuid, material.View().AsBytes()));
	ASSERT_TRUE(environment.Set(dir / "UserData", dir / FStringView("Кеш DDC").ToPath()));
	const ETarget target = GetCurrentTarget();
	const FString projectOption = "-Project=" + FString::FromPath(projectFile);
	const auto run = [&] (std::vector<FString> Arguments)
	{
		Arguments.push_back(projectOption);
		test::SProcessResult result = test::RunProcess(exe, Arguments, project, std::chrono::seconds(120));
		result.Output = result.Output.Replace("\r\n", "\n");
		return result;
	};
	const SAssetId64 textureId = MakeAssetId64(SAssetId { SGuid::Parse(textureGuid).value_or(SGuid {}), 0u });
	const SAssetId64 materialId = MakeAssetId64(SAssetId { SGuid::Parse(materialGuid).value_or(SGuid {}), 0u });

	// dump asset: the mask by the decided leaves' key paths (albedo.texture, roughness: bits 1 and 3), then the document.
	const test::SProcessResult dumped = run({ "dump", "asset", FString(materialPath) });
	EXPECT_EQ(dumped.ExitCode, 0) << dumped.Output.CStr() << dumped.Errors.CStr();
	EXPECT_TRUE(dumped.Output.Contains("\n    present mask 000000000000000a: albedo.texture, roughness\n"))
		<< dumped.Output.CStr();
	EXPECT_TRUE(dumped.Output.Contains("\n    payload as a document:\n")) << dumped.Output.CStr();
	EXPECT_TRUE(dumped.Output.Contains(FString::Format("$asset: {}", textureGuid).View()))
		<< "the texture by its GUID: " << dumped.Output.CStr();
	EXPECT_TRUE(dumped.Output.Contains("\n      roughness: 0.5\n")) << dumped.Output.CStr();
	EXPECT_FALSE(dumped.Output.Contains("    payload: "))
		<< "the payload is read and written: " << dumped.Output.CStr();

	// The texture is built and cooked for a target with a renderer; for Win64-Headless (a *-Headless Core-Test's AssetTool)
	// it has no build, and the cook excludes it (M8 decision 29).
	const bool bRhi = FStringView(GetTargetDesc(target).Rhi) != "None";

	// dump asset of the texture: its container read through ReadCookedContainer, then its header and mip table through
	// ReadCookedTexturePayload - 2x2, Srgb (no meta setting), two mips, both in the Tail (chunk 1), mip 1 at the 512-byte
	// placement (decision 23).
	const test::SProcessResult texture = run({ "dump", "asset", FString(texturePath) });
	if (bRhi)
	{
		EXPECT_EQ(texture.ExitCode, 0) << texture.Output.CStr() << texture.Errors.CStr();
		EXPECT_TRUE(texture.Output.Contains("\n    container 1, type version 1, byte order 0, type id "))
			<< texture.Output.CStr();
		EXPECT_TRUE(texture.Output.Contains(
			"(frt.Texture), schema 0000000000000000, layout 0000000000000000, 0 import(s), 1 bulk value(s), "))
			<< texture.Output.CStr();
		EXPECT_TRUE(texture.Output.Contains("\n    bulk 1: kind 1, destination 2, flags 0, 516 raw bytes\n"))
			<< texture.Output.CStr();
		EXPECT_TRUE(texture.Output.Contains("\n    texture: Rgba8Unorm 2x2, Srgb, 2 mip(s), mean colour "))
			<< texture.Output.CStr();
		EXPECT_TRUE(texture.Output.Contains("tight 20 bytes, footprint 516 bytes, 1 chunk(s)\n"))
			<< texture.Output.CStr();
		EXPECT_TRUE(texture.Output.Contains("\n    mip 0: 2x2, row pitch 256, 2 rows, chunk 1 (Tail) at 0\n"))
			<< texture.Output.CStr();
		EXPECT_TRUE(texture.Output.Contains("\n    mip 1: 1x1, row pitch 256, 1 rows, chunk 1 (Tail) at 512\n"))
			<< texture.Output.CStr();
		EXPECT_FALSE(texture.Output.Contains("MISMATCH")) << texture.Output.CStr();
	}
	else
	{
		EXPECT_EQ(texture.ExitCode, 1) << texture.Output.CStr();
		EXPECT_TRUE(texture.Errors.Contains("has no build")) << texture.Errors.CStr();
	}

	// cook: the material and, with a renderer, the texture cooked.
	const test::SProcessResult cook = run({ "cook", "--json" });
	ASSERT_EQ(cook.ExitCode, 0) << cook.Output.CStr() << cook.Errors.CStr();
	EXPECT_TRUE(cook.Output.Contains(bRhi ? FStringView("\"excluded\":0,") : FStringView("\"excluded\":2,")))
		<< cook.Output.CStr();
	const std::filesystem::path content = GetCookedDir(project, target) / "Content";

	// dump cooked-registry: the texture is a cooked record with its chunks (none for Win64-Headless), as text and as --json.
	const FString registryFile = FString::FromPath(content / CookedRegistryFileName.ToPath());
	const test::SProcessResult dumpText = run({ "dump", "cooked-registry", registryFile });
	EXPECT_EQ(dumpText.ExitCode, 0) << dumpText.Output.CStr() << dumpText.Errors.CStr();
	EXPECT_TRUE(dumpText.Output.Contains("  frt.Material: 1 assets\n      columns $Name:Name"))
		<< dumpText.Output.CStr();
	EXPECT_EQ(
		dumpText.Output.Contains(FString::Format(
			"{:016x} {{{}}} frt.Texture frt.Texture chunk 0 flags 0 name {}\n", textureId.Value,
			SGuid::Parse(textureGuid).value_or(SGuid {}).ToString(), texturePath).View()),
		bRhi)
		<< dumpText.Output.CStr();
	EXPECT_TRUE(dumpText.Output.Contains(FString::Format(
		"{:016x} {{{}}} frt.Material frt.Material chunk 0 flags 0 name {}\n", materialId.Value,
		SGuid::Parse(materialGuid).value_or(SGuid {}).ToString(), materialPath).View()))
		<< dumpText.Output.CStr();
	const test::SProcessResult dumpJson = run({ "dump", "cooked-registry", registryFile, "--json" });
	EXPECT_EQ(dumpJson.ExitCode, 0) << dumpJson.Output.CStr() << dumpJson.Errors.CStr();
	EXPECT_EQ(dumpJson.Output.Contains(FString::Format("\"name\":\"{}\",\"chunks\":2}}", texturePath).View()), bRhi)
		<< dumpJson.Output.CStr();
	EXPECT_TRUE(dumpJson.Output.Contains(FString::Format("\"name\":\"{}\",\"chunks\":1}}", materialPath).View()))
		<< dumpJson.Output.CStr();

	// dump chunk of the material's chunk file: the same mask and document, read against the cooked registry beside it; of
	// the texture's, the same header and mip table as dump asset printed, each chunk matching its hash.
	const test::SProcessResult chunk =
		run({ "dump", "chunk", FString::FromPath(content / GetLooseChunkPath(materialId).ToPath()) });
	EXPECT_EQ(chunk.ExitCode, 0) << chunk.Output.CStr() << chunk.Errors.CStr();
	EXPECT_TRUE(chunk.Output.Contains("\n    present mask 000000000000000a: albedo.texture, roughness\n"))
		<< chunk.Output.CStr();
	EXPECT_TRUE(chunk.Output.Contains(FString::Format("$asset: {}", textureGuid).View())) << chunk.Output.CStr();
	EXPECT_TRUE(chunk.Output.Contains("\n      roughness: 0.5\n")) << chunk.Output.CStr();
	if (bRhi)
	{
		const test::SProcessResult textureChunk =
			run({ "dump", "chunk", FString::FromPath(content / GetLooseChunkPath(textureId).ToPath()) });
		EXPECT_EQ(textureChunk.ExitCode, 0) << textureChunk.Output.CStr() << textureChunk.Errors.CStr();
		EXPECT_TRUE(textureChunk.Output.Contains("\n    texture: Rgba8Unorm 2x2, Srgb, 2 mip(s), mean colour "))
			<< textureChunk.Output.CStr();
		EXPECT_TRUE(textureChunk.Output.Contains("\n    mip 1: 1x1, row pitch 256, 1 rows, chunk 1 (Tail) at 512\n"))
			<< textureChunk.Output.CStr();
		EXPECT_TRUE(textureChunk.Output.Contains("  chunk 1: ")) << textureChunk.Output.CStr();
		EXPECT_FALSE(textureChunk.Output.Contains("MISMATCH")) << textureChunk.Output.CStr();
	}

	// cook --verify over the texture: byte-identical cooks, and every chunk of the first is its DDC value's bytes (M8 decision
	// 2's package-side check): the material's Header, with a renderer the texture's Header and Tail, and the engine's fonts.
	const test::SProcessResult verify = run({ "cook", "--verify", "--json" });
	EXPECT_EQ(verify.ExitCode, 0) << verify.Output.CStr() << verify.Errors.CStr();
	EXPECT_TRUE(verify.Output.Contains("\"kind\":\"verify\"") && verify.Output.Contains("\"differences\":0"))
		<< verify.Output.CStr();
	// Every cooked asset and every chunk of it, counted exactly (a check that skipped the textures, or read only Headers,
	// would count fewer): with a renderer the material (1 chunk), the two textures (Header and Tail each: 4) and the four
	// fonts (Header and Data each: 8), 7 assets and 13 chunks; for Win64-Headless the material and the fonts, 5 and 9.
	const FStringView checked = bRhi
		? FStringView("\"assetsChecked\":7,\"chunksChecked\":13,")
		: FStringView("\"assetsChecked\":5,\"chunksChecked\":9,");
	EXPECT_TRUE(verify.Output.Contains(checked)) << verify.Output.CStr();

	// size --ddc (M8 decision 30): the values the project's BuildState points at, by asset type, each once by its raw hash -
	// the material's Header, with a renderer the two textures' Header and Tail (the copy's are the same bytes: two values for
	// two steps), and the engine's four fonts (Header and Data each), which the project's cook built as the project's owner:
	// so their steps are in its BuildState.
	const test::SProcessResult ddc = run({ "size", "--ddc", "--json" });
	EXPECT_EQ(ddc.ExitCode, 0) << ddc.Output.CStr() << ddc.Errors.CStr();
	EXPECT_TRUE(ddc.Output.Contains("{\"kind\":\"ddcType\",\"assetType\":\"frt.Material\",\"values\":1,"))
		<< ddc.Output.CStr();
	EXPECT_EQ(ddc.Output.Contains("{\"kind\":\"ddcType\",\"assetType\":\"frt.Texture\",\"values\":2,"), bRhi)
		<< "each value once" << ddc.Output.CStr();
	EXPECT_TRUE(ddc.Output.Contains("{\"kind\":\"ddcType\",\"assetType\":\"frt.Raw\",\"values\":8,"))
		<< ddc.Output.CStr();
	EXPECT_TRUE(ddc.Output.Contains(
		bRhi ? FStringView("\"steps\":7,\"values\":11,") : FStringView("\"steps\":5,\"values\":9,")))
		<< "the total: " << ddc.Output.CStr();
	EXPECT_EQ(run({ "size", "--ddc", "--top=2" }).ExitCode, 2) << "--ddc takes no --top";
#endif
}
