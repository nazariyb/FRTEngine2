// What reloads files in dev builds. Input action maps reload through the file watcher service
// (Assets/FileWatcherService.h) instead of polling every file's time: a map is read again inside the pump
// that reports its file, and dropping the watcher ends every subscription. The rule the watcher's users
// share, IsFileAffected and CAffectedFiles: a file is affected by a change of its path or of a directory
// above it, not by a removal, nor by its .meta beside it.
// Materials reload through the asset pipeline (AssetManager-Design §9.1, §9.2; M7 decisions 4, 13, 23; piece
// R7a), the watcher feeding the registry, never the material library: a material document rewritten in a
// project and the watcher flushed re-applies once into the same live object (the same address, Version + 1,
// the new value); a malformed rewrite keeps the values and logs LOAD001 once; a key deleted from the file
// falls back to the caller's default; rewriting a base reloads a loaded material whose `base:` names it,
// once, with the new inherited value, and an unrelated loaded material does not reload.
// Everything runs in directories with non-ASCII names, on the real Windows watcher; the material cases need
// the dev pipeline (the registry and the build service), so Release skips them.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <system_error>
#include <thread>

#include "Assets/AssetRegistry.h"
#include "Assets/FileWatcherService.h"
#include "Containers/String.h"
#include "Graphics/MaterialStageWorld.h"
#include "Log/LogCapture.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Input/InputActionLibrary.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace std::chrono_literals;


namespace
{
constexpr FStringLiteral MapText =
	"version: 1\n"
	"action: IA_Стрибок\n"
	"type: Button\n"
	"bind: Key Space\n";

constexpr FStringLiteral MapTextWithTwoActions =
	"version: 1\n"
	"action: IA_Стрибок\n"
	"type: Button\n"
	"bind: Key Space\n"
	"\n"
	"action: IA_Присід\n"
	"type: Button\n"
	"bind: Key C\n";

class WatchedReloadTest : public ::testing::Test
{
protected:
	void SetUp () override
	{
		Dir = std::filesystem::temp_directory_path() / FString::Format("FRT Перезавантаження 重载 {}", platform::GetCurrentProcessId()).ToPath()
			/ "WatchedReload";
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	}

	void TearDown () override
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::remove(Dir.parent_path(), ec);
	}

	// Writes Text to Path and moves its write time a few seconds on, so the change is seen whatever
	// the file system clock's granularity.
	static void Rewrite (const std::filesystem::path& Path, FStringView Text, int Seconds = 5)
	{
		std::error_code ec;
		const std::filesystem::file_time_type before = std::filesystem::last_write_time(Path, ec);
		ASSERT_TRUE(platform::WriteFileBytes(Path, Text.AsBytes())) << FString::FromPath(Path).CStr();
		std::filesystem::last_write_time(Path, before + std::chrono::seconds(Seconds), ec);
		ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	}

	// Pumps Service every few milliseconds until Done() or Timeout.
	static bool PumpUntil (assets::CFileWatcherService& Service, const std::function<bool ()>& Done, std::chrono::milliseconds Timeout = 5s)
	{
		const auto deadline = std::chrono::steady_clock::now() + Timeout;
		for (;;)
		{
			Service.Pump();
			if (Done())
			{
				return true;
			}
			if (std::chrono::steady_clock::now() >= deadline)
			{
				return false;
			}
			std::this_thread::sleep_for(5ms);
		}
	}

	std::filesystem::path Dir;
};
}


TEST(FileChangeRule, AFileIsAffectedByAChangeOfItsPathOrOfADirectoryAboveItButNotByARemoval)
{
	const std::filesystem::path root = std::filesystem::temp_directory_path() / FStringView("Корінь").ToPath();
	const std::filesystem::path file = root / FStringView("Матеріали/Цегла.frtmat.yml").ToPath();

	assets::SFileChange modified;
	modified.Kind = assets::EFileChange::Modified;
	modified.Path = root / FStringView("матеріали/цегла.FRTMAT.yml").ToPath();
	EXPECT_TRUE(assets::IsFileAffected(modified, file)) << "names compare ignoring case";

	assets::SFileChange other = modified;
	other.Path = root / FStringView("Матеріали/Камінь.frtmat.yml").ToPath();
	EXPECT_FALSE(assets::IsFileAffected(other, file));

	// Its meta (M4) is another file: the runtime loads by path and never reads one (design §3.2).
	assets::SFileChange meta = modified;
	meta.Path = root / FStringView("Матеріали/Цегла.frtmat.yml.meta").ToPath();
	EXPECT_FALSE(assets::IsFileAffected(meta, file));

	assets::SFileChange rescan;
	rescan.Kind = assets::EFileChange::Rescan;
	rescan.bDirectory = true;
	rescan.Path = root;
	EXPECT_TRUE(assets::IsFileAffected(rescan, file)) << "a directory change stands for everything below it";

	assets::SFileChange fileAbove = modified;
	fileAbove.Path = root / FStringView("Матеріали").ToPath();
	EXPECT_FALSE(assets::IsFileAffected(fileAbove, file)) << "a file change is about that file only";

	assets::SFileChange moved;
	moved.Kind = assets::EFileChange::Moved;
	moved.Path = file;
	moved.OldPath = root / FStringView("Старе.frtmat.yml").ToPath();
	EXPECT_TRUE(assets::IsFileAffected(moved, file)) << "moved onto it";
	EXPECT_FALSE(assets::IsFileAffected(moved, moved.OldPath)) << "gone from the old path";

	assets::SFileChange removed = modified;
	removed.Kind = assets::EFileChange::Removed;
	EXPECT_FALSE(assets::IsFileAffected(removed, file));
	removed.bDirectory = true;
	removed.Path = root;
	EXPECT_FALSE(assets::IsFileAffected(removed, file));
}

TEST(FileChangeRule, AnIndexOfChangesAnswersAsTheRuleDoes)
{
	const std::filesystem::path root = std::filesystem::temp_directory_path() / FStringView("Корінь").ToPath();
	std::vector<assets::SFileChange> changes(4u);
	changes[0].Kind = assets::EFileChange::Modified;
	changes[0].Path = root / FStringView("Матеріали/Цегла.frtmat.yml").ToPath();
	changes[1].Kind = assets::EFileChange::Rescan;
	changes[1].bDirectory = true;
	changes[1].Path = root / FStringView("Шейдери").ToPath();
	changes[2].Kind = assets::EFileChange::Removed;
	changes[2].Path = root / FStringView("Старе.frtmat.yml").ToPath();
	changes[3].Kind = assets::EFileChange::Moved;
	changes[3].Path = root / FStringView("s.ini").ToPath();
	changes[3].OldPath = root / FStringView("Було.ini").ToPath();
	const assets::CAffectedFiles affected(changes);

	const std::filesystem::path files[] = {
		root / FStringView("матеріали/ЦЕГЛА.frtmat.yml").ToPath(), root / FStringView("Шейдери/Common.hlsli").ToPath(),
		root / FStringView("Шейдери/Глибше/x.hlsli").ToPath(), root / FStringView("Старе.frtmat.yml").ToPath(), root / FStringView("s.ini").ToPath(),
		root / FStringView("\u017f.ini").ToPath(), root / FStringView("Було.ini").ToPath(), root / FStringView("Шейдери2/x.hlsli").ToPath(),
		root / FStringView("Матеріали/../Шейдери/y.hlsli").ToPath() };
	for (const std::filesystem::path& file : files)
	{
		bool bAny = false;
		for (const assets::SFileChange& change : changes)
		{
			bAny = bAny || assets::IsFileAffected(change, file);
		}
		EXPECT_EQ(affected.Contains(file), bAny) << FString::FromPath(file).CStr();
	}
	EXPECT_TRUE(affected.Contains(files[0]));
	EXPECT_TRUE(affected.Contains(files[2])) << "below a rescanned directory";
	EXPECT_TRUE(affected.Contains(files[8])) << "spelled with '..'";
	EXPECT_FALSE(affected.Contains(files[3])) << "a removal affects nothing loaded";
	EXPECT_FALSE(affected.Contains(files[5])) << "U+017F is not 's' on NTFS";
	EXPECT_FALSE(affected.Contains(files[7]));
	EXPECT_TRUE(assets::CAffectedFiles(std::span(changes).subspan(2u, 1u)).IsEmpty());
}

TEST_F(WatchedReloadTest, AnActionMapIsReadAgainInsideThePumpThatReportsItsFile)
{
	FRT_TEST_MEMORY_POOL();
	const std::filesystem::path path = Dir / FStringView("IAM_Гра.frtinputmap").ToPath();
	ASSERT_TRUE(platform::WriteFileText(path, MapText));

	assets::CFileWatcherService service;
	input::CInputActionLibrary library;
	library.SetFileWatcher(&service);
	input::SInputActionMapAsset* map = library.LoadOrCreateActionMap(path);
	ASSERT_NE(map, nullptr);
	EXPECT_NE(map->ActionMap.FindAction("IA_Стрибок"), nullptr);
	EXPECT_EQ(map->ActionMap.FindAction("IA_Присід"), nullptr);
	EXPECT_EQ(service.GetStats().Subscriptions, 1u);

	// Read right in the callback: a frame's BeginFrame pumps the watcher before it evaluates the maps.
	Rewrite(path, MapTextWithTwoActions);
	ASSERT_TRUE(service.Flush(Dir));
	EXPECT_NE(map->ActionMap.FindAction("IA_Присід"), nullptr) << "the saved binding is there";

	library.SetFileWatcher(nullptr);
	EXPECT_EQ(service.GetStats().Subscriptions, 0u);
	Rewrite(path, MapText, 10);
	EXPECT_FALSE(service.Flush(Dir)) << "nothing watches the directory any more";
	EXPECT_NE(map->ActionMap.FindAction("IA_Присід"), nullptr) << "and nothing is read";
}


#if FRT_WITH_DEV_TOOLS
namespace
{
using test::material_stage::CMaterialStage;
using test::material_stage::IdOf;
using test::material_stage::MaterialDocument;
using test::material_stage::WriteAsset;

constexpr FStringLiteral GuidBrick = "d3e5f7a9b1c3d5e7f9a1b3c5d7e9f101";
constexpr FStringLiteral GuidStone = "d3e5f7a9b1c3d5e7f9a1b3c5d7e9f102";
constexpr FStringLiteral GuidBase = "d3e5f7a9b1c3d5e7f9a1b3c5d7e9f103";

// What the reload tests load their materials over: values every document overrides, and one no document decides.
graphics::SMaterial MakeDefault ()
{
	graphics::SMaterial material;
	material.Roughness = 0.9f;
	material.Metallic = 0.3f;
	return material;
}

// Text written to Path, its write time moved a few seconds on (whatever the file system clock's granularity), then the
// watcher flushed for its directory and the registry for its commit: the change is in the registry's next delta.
::testing::AssertionResult RewriteAndFlush (CMaterialStage& World, const std::filesystem::path& Path, FStringView Text)
{
	std::error_code ec;
	const std::filesystem::file_time_type before = std::filesystem::last_write_time(Path, ec);
	if (!platform::WriteFileBytes(Path, Text.AsBytes()))
	{
		return ::testing::AssertionFailure() << FString::FromPath(Path).CStr() << " was not written";
	}
	std::filesystem::last_write_time(Path, before + std::chrono::seconds(5), ec);
	if (!World.Watcher->Flush(Path.parent_path()) || !World.Stage->GetCatalogRegistry()->Flush(30.0))
	{
		return ::testing::AssertionFailure() << "the watcher or the registry did not settle";
	}
	return ::testing::AssertionSuccess();
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Text)
{
	return static_cast<uint32>(std::count_if(Capture.GetEntries().begin(), Capture.GetEntries().end(),
		[&] (const test::CLogCapture::SEntry& Entry) { return Entry.Line.Contains(Text); }));
}

// The stage with the watcher, Brick and Stone loaded through the façade in a loading phase, as BuildWorld loads them.
struct SReloadWorld
{
	explicit SReloadWorld (FStringView Name)
		: World(Name)
	{
	}

	::testing::AssertionResult Start (FStringView BrickBody, FStringView StoneBody)
	{
		BrickFile = World.Content(FStringView("Матеріали/Цегла.frt"));
		StoneFile = World.Content(FStringView("Матеріали/Камінь.frt"));
		if (!WriteAsset(BrickFile, MaterialDocument(BrickBody).View(), GuidBrick) || !WriteAsset(StoneFile, MaterialDocument(StoneBody).View(), GuidStone))
		{
			return ::testing::AssertionFailure() << "the materials were not written";
		}
		CMaterialStage::SOptions options;
		options.bWatcher = true;
		if (const FString error = World.Start(options); !error.IsEmpty())
		{
			return ::testing::AssertionFailure() << error.CStr();
		}
		assets::SLoadingPhaseScope phase = World.Manager().BeginLoadingPhase("BuildWorld");
		Brick = World.Library.LoadOrCreateMaterial(BrickFile, MakeDefault());
		Stone = World.Library.LoadOrCreateMaterial(StoneFile, MakeDefault());
		if (!phase.End(30.0) || !World.WaitIdle())
		{
			return ::testing::AssertionFailure() << "the materials did not load";
		}
		return ::testing::AssertionSuccess();
	}

	// Frames until Material's Version passes Version (true), or Seconds pass (false); then frames until idle and a few more,
	// so a second re-apply would show.
	bool WaitForReapply (const memory::TRefShared<graphics::SMaterial>& Material, uint32 Version, double Seconds = 20.0)
	{
		const bool bReapplied = World.FramesUntil([&] { return Material->Version > Version; }, Seconds);
		(void)World.WaitIdle();
		for (uint32 i = 0u; i < 10u; ++i)
		{
			World.Frame();
		}
		return bReapplied;
	}

	CMaterialStage World;
	std::filesystem::path BrickFile;
	std::filesystem::path StoneFile;
	memory::TRefShared<graphics::SMaterial> Brick;
	memory::TRefShared<graphics::SMaterial> Stone;
};
}


TEST_F(WatchedReloadTest, ARewrittenMaterialDocumentReAppliesOnceIntoTheSameLiveObject)
{
	FRT_TEST_MEMORY_POOL();
	SReloadWorld world("Перезавантаження 重载 документ");
	ASSERT_TRUE(world.Start("roughness: 0.1\n", "roughness: 0.2\n"));
	EXPECT_FLOAT_EQ(world.Brick->Roughness, 0.1f);
	const graphics::SMaterial* const address = world.Brick.GetRawIgnoringLifetime();
	const uint32 version = world.Brick->Version;
	const uint32 stoneVersion = world.Stone->Version;

	ASSERT_TRUE(RewriteAndFlush(world.World, world.BrickFile, MaterialDocument("roughness: 0.6\n").View()));
	ASSERT_TRUE(world.WaitForReapply(world.Brick, version)) << "the pipeline reloaded it";
	EXPECT_EQ(world.Brick.GetRawIgnoringLifetime(), address) << "the same live object";
	EXPECT_EQ(world.World.Bridge().FindLive(IdOf(GuidBrick)).GetRawIgnoringLifetime(), address);
	EXPECT_EQ(world.Brick->Version, version + 1u) << "one re-apply";
	EXPECT_FLOAT_EQ(world.Brick->Roughness, 0.6f) << "the new value";
	EXPECT_FLOAT_EQ(world.Brick->Metallic, 0.3f) << "the caller's default where the document is silent";
	EXPECT_EQ(world.Stone->Version, stoneVersion) << "another material does not reload";
}

TEST_F(WatchedReloadTest, AMalformedRewriteKeepsTheValuesAndLogsLoad001Once)
{
	FRT_TEST_MEMORY_POOL();
	SReloadWorld world("Перезавантаження 重载 зламаний");
	ASSERT_TRUE(world.Start("roughness: 0.1\n", "roughness: 0.2\n"));
	const uint32 version = world.Brick->Version;

	test::CLogCapture capture;
	ASSERT_TRUE(RewriteAndFlush(world.World, world.BrickFile, MaterialDocument("roughness: [ 1, 2 ]\n").View()));
	EXPECT_TRUE(world.World.FramesUntil([&] { return CountLines(capture, "LOAD001") != 0u; })) << "the failed reload is logged";
	EXPECT_FALSE(world.WaitForReapply(world.Brick, version, 1.0)) << "nothing re-applied";
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "once";
	EXPECT_EQ(world.Brick->Version, version);
	EXPECT_FLOAT_EQ(world.Brick->Roughness, 0.1f) << "the last good values stay";
}

TEST_F(WatchedReloadTest, AKeyDeletedFromTheFileFallsBackToTheCallersDefault)
{
	FRT_TEST_MEMORY_POOL();
	SReloadWorld world("Перезавантаження 重载 ключ");
	ASSERT_TRUE(world.Start("roughness: 0.1\nmetallic: 0.8\n", "roughness: 0.2\n"));
	EXPECT_FLOAT_EQ(world.Brick->Metallic, 0.8f);
	const uint32 version = world.Brick->Version;

	ASSERT_TRUE(RewriteAndFlush(world.World, world.BrickFile, MaterialDocument("roughness: 0.1\n").View()));
	ASSERT_TRUE(world.WaitForReapply(world.Brick, version));
	EXPECT_EQ(world.Brick->Version, version + 1u);
	EXPECT_FLOAT_EQ(world.Brick->Metallic, 0.3f) << "the deleted key: the caller's default, not its last file value";
	EXPECT_FLOAT_EQ(world.Brick->Roughness, 0.1f);
}

TEST_F(WatchedReloadTest, RewritingABaseReloadsALoadedDependentOnceAndNotAnUnrelatedMaterial)
{
	FRT_TEST_MEMORY_POOL();
	SReloadWorld world("Перезавантаження 重载 база");
	const std::filesystem::path baseFile = world.World.Content(FStringView("Матеріали/Основа.frt"));
	ASSERT_TRUE(WriteAsset(baseFile, MaterialDocument("roughness: 0.4\nmetallic: 0.6\n").View(), GuidBase));
	const FString dependent = FString::Format("base: {{ $asset: {} }}\nspecular: {{ ior: 1.33 }}\n", FStringView(GuidBase));
	ASSERT_TRUE(world.Start(dependent.View(), "roughness: 0.2\n"));
	EXPECT_FLOAT_EQ(world.Brick->Roughness, 0.4f) << "inherited from its base";
	EXPECT_FLOAT_EQ(world.Brick->Ior, 1.33f);
	const graphics::SMaterial* const address = world.Brick.GetRawIgnoringLifetime();
	const uint32 version = world.Brick->Version;
	const uint32 stoneVersion = world.Stone->Version;

	ASSERT_TRUE(RewriteAndFlush(world.World, baseFile, MaterialDocument("roughness: 0.7\nmetallic: 0.6\n").View()));
	ASSERT_TRUE(world.WaitForReapply(world.Brick, version)) << "the base's change reached its loaded dependent";
	EXPECT_EQ(world.Brick.GetRawIgnoringLifetime(), address);
	EXPECT_EQ(world.Brick->Version, version + 1u) << "once";
	EXPECT_FLOAT_EQ(world.Brick->Roughness, 0.7f) << "the new inherited value";
	EXPECT_FLOAT_EQ(world.Brick->Ior, 1.33f);
	EXPECT_EQ(world.Stone->Version, stoneVersion) << "an unrelated loaded material does not reload";
}
#endif
