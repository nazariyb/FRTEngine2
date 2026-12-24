// What reloads files in dev builds. Input action maps reload through the file watcher service
// (Assets/FileWatcherService.h) instead of polling every file's time: a map is read again inside the pump
// that reports its file, and dropping the watcher ends every subscription. The rule the watcher's users
// share, IsFileAffected and CAffectedFiles: a file is affected by a change of its path or of a directory
// above it, not by a removal, nor by its .meta beside it. A map or an action file that is not there gives an empty one and
// is not created. An input map's or an action's document reloads through the asset pipeline, as the materials below: a
// playing game's evaluator reads the saved map, and then the saved action, with the key held all along.
// Materials reload through the asset pipeline (AssetManager-Design §9.1, §9.2; M7 decisions 4, 13, 23; piece
// R7a), the watcher feeding the registry, never the material library: a material document rewritten in a
// project and the watcher flushed reloads once - a payload swap into the same slot (ContentVersion + 1, the new
// value; M9a decision 33); a malformed rewrite keeps the values and logs LOAD001 once; a key deleted from the
// file falls back to SMaterial{}'s value (M9a decision 5: the caller's default is no longer applied); rewriting a
// base reloads a loaded material whose `base:` names it, once, with the new inherited value, and an unrelated
// loaded material does not reload.
// Textures reload the same way (M8 decision 19): an image rewritten in a project, claimed as the GPU scene claims it, and
// the watcher flushed reloads its slot once (one Reloaded change, ContentVersion + 1) and the GpuTextures pool (on the
// fake device, its writes landed by a fake I/O backend wrapping the blocking one) replaces the texture - the old SRV until
// the new one publishes, then the old resource released; a malformed rewrite keeps the published texture and logs LOAD001
// once. (The other half of decision 10's retry, an image added after a default string failed to resolve, went with module
// ABI 10: a material names its textures by id, M9a decision 4, and the GPU scene claims an id however late it appears.)
// Models reload the same way (M9a decisions 12, 16, 17, 33; piece R9b; the tip's amendments G3 and G4): a glTF's buffer
// rewritten runs Translate once more, the mesh alone reloads in its slot and the GpuGeometry pool replaces it, the model's
// scene entry following the published version; a malformed buffer keeps the published mesh and logs LOAD001 once per slot
// of the model's loaded closure; a glTF material factor edited in the JSON reloads the remapped document whose base: is
// that material (a payload swap) and replaces no mesh, and a document edit is a payload swap too; a mesh replacement whose
// write failed is retried by a save of the same buffer, and the next equal save is cut off.
// Everything runs in directories with non-ASCII names, on the real Windows watcher; the document and texture cases need
// the dev pipeline (the registry and the build service), so Release skips them; the texture cases need the pool, which
// Headless does not compile.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Assets/AssetRegistry.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Containers/String.h"
#include "EnginePaths.h"
#include "Graphics/MaterialStageWorld.h"
#include "Log/LogCapture.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Input/InputActionData.h"
#include "Input/InputActionLibrary.h"
#include "Input/InputMapEvaluator.h"
#include "Input/InputSystem.h"
#include "Input/PlatformInput.h"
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

// Game code of module ABI 9 asks for its map by the version 1 path, which names no file once the project's input files are
// documents: it gets a map without actions, and no file appears in the project's content.
TEST_F(WatchedReloadTest, AnActionMapOrActionWithoutAFileIsEmptyAndCreatesNone)
{
	FRT_TEST_MEMORY_POOL();
	const std::filesystem::path path = Dir / FStringView("Input/IAM_Нема.frtinputmap").ToPath();
	const std::filesystem::path action = Dir / FStringView("Input/IA_Нема.frtinputaction").ToPath();

	input::CInputActionLibrary library;
	test::CLogCapture capture;
	input::SInputActionMapAsset* map = library.LoadOrCreateActionMap(path);
	ASSERT_NE(map, nullptr);
	EXPECT_EQ(map->Name, "IAM_Нема");
	EXPECT_EQ(map->ActionMap.GetActions().Count(), 0u);
	EXPECT_EQ(library.LoadOrCreateActionMap(path), map) << "the same one again";
	// An absolute path stands for itself below the project's Input folder.
	input::SInputActionDefinitionAsset* definition = library.LoadOrCreateAction(FString::FromPath(action));
	ASSERT_NE(definition, nullptr);
	EXPECT_EQ(definition->SourcePath, action);
	EXPECT_EQ(definition->Action.Kind, input::EInputActionKind::Button);

	std::error_code ec;
	EXPECT_FALSE(std::filesystem::exists(path, ec));
	EXPECT_FALSE(std::filesystem::exists(action, ec));
	EXPECT_FALSE(std::filesystem::exists(path.parent_path(), ec)) << "nor its folder";
	EXPECT_EQ(std::count_if(capture.GetEntries().begin(), capture.GetEntries().end(), [] (const test::CLogCapture::SEntry& Entry)
	{
		return Entry.Category == "input" && Entry.Level == log::ELevel::Warning;
	}), 2) << "each says so once";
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
constexpr FStringLiteral GuidInputMap = "d3e5f7a9b1c3d5e7f9a1b3c5d7e9f104";
constexpr FStringLiteral GuidInputAction = "d3e5f7a9b1c3d5e7f9a1b3c5d7e9f105";

// What the reload tests load their materials over: values every document overrides, and one no document decides - which
// since M9a decision 5 holds SMaterial{}'s value, the default only reported (MIG002).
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

// The captured lines that contain Text, one per line: what a count's failure shows.
FString LinesWith (const test::CLogCapture& Capture, FStringView Text)
{
	FString lines;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		if (entry.Line.Contains(Text))
		{
			lines += entry.Line;
			lines += '\n';
		}
	}
	return lines;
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

	// Frames until Material's ContentVersion passes Version (true), or Seconds pass (false); then frames until idle and a
	// few more, so a second reload would show.
	bool WaitForReapply (const assets::TAssetPtr<graphics::SMaterial>& Material, uint32 Version, double Seconds = 20.0)
	{
		const bool bReapplied = World.FramesUntil([&] { return Material.GetContentVersion() > Version; }, Seconds);
		(void)World.WaitIdle();
		for (uint32 i = 0u; i < 10u; ++i)
		{
			World.Frame();
		}
		return bReapplied;
	}

	~SReloadWorld ()
	{
		// Held through the stage's exit, they would be its leaks.
		Brick.Reset();
		Stone.Reset();
		World.Stop();
	}

	CMaterialStage World;
	std::filesystem::path BrickFile;
	std::filesystem::path StoneFile;
	assets::TAssetPtr<graphics::SMaterial> Brick;
	assets::TAssetPtr<graphics::SMaterial> Stone;
};
}


TEST_F(WatchedReloadTest, ARewrittenMaterialDocumentReloadsOnceIntoTheSameSlot)
{
	FRT_TEST_MEMORY_POOL();
	SReloadWorld world("Перезавантаження 重载 документ");
	ASSERT_TRUE(world.Start("roughness: 0.1\n", "roughness: 0.2\n"));
	ASSERT_TRUE(world.Brick.IsReady());
	EXPECT_FLOAT_EQ(world.Brick->Roughness, 0.1f);
	const assets::HAsset slot = world.Brick.GetSlot();
	const uint32 version = world.Brick.GetContentVersion();
	const uint32 stoneVersion = world.Stone.GetContentVersion();

	ASSERT_TRUE(RewriteAndFlush(world.World, world.BrickFile, MaterialDocument("roughness: 0.6\n").View()));
	ASSERT_TRUE(world.WaitForReapply(world.Brick, version)) << "the pipeline reloaded it";
	EXPECT_EQ(world.Brick.GetSlot(), slot) << "the same slot";
	EXPECT_EQ(CMaterialStage::SlotOf(IdOf(GuidBrick)), slot) << "the id's resident slot";
	EXPECT_EQ(world.Brick.GetContentVersion(), version + 1u) << "one reload";
	EXPECT_FLOAT_EQ(world.Brick->Roughness, 0.6f) << "the new value";
	EXPECT_FLOAT_EQ(world.Brick->Metallic, graphics::SMaterial {}.Metallic) << "SMaterial{}'s value where the document is silent";
	EXPECT_EQ(world.Stone.GetContentVersion(), stoneVersion) << "another material does not reload";
}

TEST_F(WatchedReloadTest, AMalformedRewriteKeepsTheValuesAndLogsLoad001Once)
{
	FRT_TEST_MEMORY_POOL();
	SReloadWorld world("Перезавантаження 重载 зламаний");
	ASSERT_TRUE(world.Start("roughness: 0.1\n", "roughness: 0.2\n"));
	ASSERT_TRUE(world.Brick.IsReady());
	const uint32 version = world.Brick.GetContentVersion();

	test::CLogCapture capture;
	ASSERT_TRUE(RewriteAndFlush(world.World, world.BrickFile, MaterialDocument("roughness: [ 1, 2 ]\n").View()));
	EXPECT_TRUE(world.World.FramesUntil([&] { return CountLines(capture, "LOAD001") != 0u; })) << "the failed reload is logged";
	EXPECT_FALSE(world.WaitForReapply(world.Brick, version, 1.0)) << "nothing re-applied";
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "once";
	EXPECT_EQ(world.Brick.GetContentVersion(), version);
	EXPECT_FLOAT_EQ(world.Brick->Roughness, 0.1f) << "the last good values stay";
}

TEST_F(WatchedReloadTest, AKeyDeletedFromTheFileFallsBackToTheMaterialDefault)
{
	FRT_TEST_MEMORY_POOL();
	SReloadWorld world("Перезавантаження 重载 ключ");
	ASSERT_TRUE(world.Start("roughness: 0.1\nmetallic: 0.8\n", "roughness: 0.2\n"));
	ASSERT_TRUE(world.Brick.IsReady());
	EXPECT_FLOAT_EQ(world.Brick->Metallic, 0.8f);
	const uint32 version = world.Brick.GetContentVersion();

	ASSERT_TRUE(RewriteAndFlush(world.World, world.BrickFile, MaterialDocument("roughness: 0.1\n").View()));
	ASSERT_TRUE(world.WaitForReapply(world.Brick, version));
	EXPECT_EQ(world.Brick.GetContentVersion(), version + 1u);
	EXPECT_FLOAT_EQ(world.Brick->Metallic, graphics::SMaterial {}.Metallic)
		<< "the deleted key: SMaterial{}'s value (not the caller's default, decision 5), not its last file value";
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
	ASSERT_TRUE(world.Brick.IsReady());
	EXPECT_FLOAT_EQ(world.Brick->Roughness, 0.4f) << "inherited from its base";
	EXPECT_FLOAT_EQ(world.Brick->Ior, 1.33f);
	const assets::HAsset slot = world.Brick.GetSlot();
	const uint32 version = world.Brick.GetContentVersion();
	const uint32 stoneVersion = world.Stone.GetContentVersion();

	ASSERT_TRUE(RewriteAndFlush(world.World, baseFile, MaterialDocument("roughness: 0.7\nmetallic: 0.6\n").View()));
	ASSERT_TRUE(world.WaitForReapply(world.Brick, version)) << "the base's change reached its loaded dependent";
	EXPECT_EQ(world.Brick.GetSlot(), slot);
	EXPECT_EQ(world.Brick.GetContentVersion(), version + 1u) << "once";
	EXPECT_FLOAT_EQ(world.Brick->Roughness, 0.7f) << "the new inherited value";
	EXPECT_FLOAT_EQ(world.Brick->Ior, 1.33f);
	EXPECT_EQ(world.Stone.GetContentVersion(), stoneVersion) << "an unrelated loaded material does not reload";
}

// A game that plays and reads its map each frame, a key held all along: the map's document saved from a text editor, then
// an action's, each decides the held key's value a few frames later. Nothing but the frames waits for the watcher here, and
// both are told as the settled changes they are: within the watcher's longest settle window and the seconds a busy machine
// may take to build and load a small document, and held back by nothing (a burst, a rescan).
TEST_F(WatchedReloadTest, ASavedInputMapAndThenASavedActionDecideAHeldKeyWhileTheGamePlays)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Перезавантаження 重载 ввід");
	const std::filesystem::path mapFile = world.Content(FStringView("Ввід/IAM_Гра.frt"));
	const std::filesystem::path actionFile = world.Content(FStringView("Ввід/IA_Вперед.frt"));
	const auto actionText = [] (FStringView Kind) { return FString::Format("$type: frt.InputAction\n$version: 2\nKind: {}\n", Kind); };
	const auto mapText = [] (FStringView Scale)
	{
		return FString::Format("$type: frt.InputActionMap\n$version: 2\nActions:\n  IA_Вперед:\n    Action: {{ $asset: {} }}\n    Bindings:\n"
			"      - Key W scale={}\n", FStringView(GuidInputAction), Scale);
	};
	ASSERT_TRUE(WriteAsset(mapFile, mapText("0.5").View(), GuidInputMap));
	ASSERT_TRUE(WriteAsset(actionFile, actionText("Axis").View(), GuidInputAction));
	CMaterialStage::SOptions options;
	options.bWatcher = true;
	const FString error = world.Start(options);
	ASSERT_TRUE(error.IsEmpty()) << error.CStr();
	{
		constexpr input::WindowId Window = 7u;
		input::CInputMapEvaluator game;
		{
			const assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BeginPlay");
			game.SetMap(world.Manager().LoadNow(assets::TSoftAssetRef<input::SInputActionMapData> { IdOf(GuidInputMap) }));
		}
		ASSERT_TRUE(game.GetMap().IsReady());

		input::CInputSystem device;
		device.Clear();
		device.SetDefaultWindow(Window);
		input::SKeyboardEventData event;
		event.Header.Window = Window;
		event.Key = input::KeyCode::W;
		event.Action = input::EInputAction::Pressed;
		input::CPlatformInputQueue::Enqueue(event);
		uint32 presses = 0u;
		uint32 releases = 0u;
		float value = 0.0f;
		const auto frameReads = [&] (float Value)
		{
			world.Watcher->Pump();   // the engine's frame begins with it
			device.Update(1.0f / 60.0f);
			game.Evaluate(&device);
			const input::SInputActionState* const state = game.FindActionState("IA_Вперед");
			value = state != nullptr ? state->Value : -1.0f;
			presses += state != nullptr && state->bPressed ? 1u : 0u;
			releases += state != nullptr && state->bReleased ? 1u : 0u;
			return value == Value;
		};
		ASSERT_TRUE(frameReads(0.5f)) << value;

		const double seconds = world.Watcher->GetSettings().MaxLatencyMs / 1000.0 + 3.0;
		const assets::SFileWatcherStats before = world.Watcher->GetStats();
		ASSERT_TRUE(platform::WriteFileText(mapFile, mapText("0.25")));
		EXPECT_TRUE(world.FramesUntil([&] { return frameReads(0.25f); }, seconds)) << "the saved map's scale; the last value was " << value;
		// No KindOverride: the action's own kind counts. A button is down or not, whatever its binding's scale.
		ASSERT_TRUE(platform::WriteFileText(actionFile, actionText("Button")));
		EXPECT_TRUE(world.FramesUntil([&] { return frameReads(1.0f); }, seconds)) << "the saved action's kind; the last value was " << value;
		const assets::SFileWatcherStats after = world.Watcher->GetStats();
		EXPECT_EQ(after.Bursts, before.Bursts) << "a save is no version control operation";
		EXPECT_EQ(after.Rescans, before.Rescans) << "each file's own change is what reloads it";
		EXPECT_EQ(presses, 1u) << "the first frame's";
		EXPECT_EQ(releases, 0u) << "held through both reloads";
		device.Clear();
	}
	world.Stop();
}
#endif


#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/FakeIoBackend.h"
#include "Assets/Types/TextureType.h"
#include "Graphics/FakeTextureDevice.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Graphics/Render/Scene/GpuTexturePool.h"
#include "Platform/IoBackend.h"

namespace
{
constexpr FStringLiteral GuidRust = "d3e5f7a9b1c3d5e7f9a1b3c5d7e9f104";

// A 4x4 uncompressed 32-bit TGA (top-left origin), its texels a function of Seed.
std::vector<uint8> MakeTga (uint8 Seed)
{
	std::vector<uint8> tga = { 0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 4u, 0u, 4u, 0u, 32u, 0x28u };
	for (uint32 i = 0u; i < 16u; ++i)
	{
		tga.push_back(static_cast<uint8>(Seed + i * 7u));
		tga.push_back(static_cast<uint8>(Seed * 3u + i * 11u));
		tga.push_back(static_cast<uint8>(255u - Seed - i));
		tga.push_back(255u);
	}
	return tga;
}

/**
 * The stage with the watcher, read through a fake I/O backend wrapping the blocking one (the files are real; the pool's GPU
 * writes land in the fake device's textures), and the GPU scene's GpuTextures pool on the fake device registered, attached
 * and installed as CRenderer::AttachAssets does; Rust.tga claimed as the GPU scene claims it. Frame() is one engine frame:
 * the stage's Pump, then the GPU tick. The destructor is the renderer's detach, then the stage's shutdown.
 */
struct STextureReloadWorld
{
	explicit STextureReloadWorld (FStringView Name)
		: World(Name)
		, Fake(MakeFakeDesc())
		, Inner(platform::CreateBlockingIoBackend())
	{
		Fake.SetInner(Inner.get());
		Render.ExternalWaits = &Waits;
	}

	~STextureReloadWorld ()
	{
		Claim.Release();
		if (World.Stage != nullptr && bAttached)
		{
			(void)Pool.DrainForDetach(10.0);
			(void)World.Manager().PumpUntil([&] { return World.Manager().IsIdle(); }, 10.0, assets::EPumpScope::Frame);
			Engine().UnregisterPool(Pool);
			Installed.reset();
			Pool.ReleaseAll();
			Engine().AttachGpuDevice(nullptr);
		}
		World.Stop();
	}

	static test::CFakeIoBackend::SDesc MakeFakeDesc ()
	{
		test::CFakeIoBackend::SDesc fake;
		fake.Seed = 3u;
		return fake;
	}

	[[nodiscard]] assets::CStreamableManager::CEngineAccess Engine () { return test::CStreamableTestAccess::Engine(World.Manager()); }

	::testing::AssertionResult Start ()
	{
		RustFile = World.Content(FStringView("Текстури/Іржа.tga"));
		const std::vector<uint8> tga = MakeTga(40u);
		if (!WriteAsset(RustFile, tga, GuidRust))
		{
			return ::testing::AssertionFailure() << "the texture was not written";
		}
		CMaterialStage::SOptions options;
		options.bWatcher = true;
		options.Backend = &Fake;
		if (const FString error = World.Start(options); !error.IsEmpty())
		{
			return ::testing::AssertionFailure() << error.CStr();
		}
		Pool.Initialize(Device);
		Engine().RegisterPool(Pool);
		Engine().AttachGpuDevice(&DeviceToken);
		Pool.Attach(Engine().GetIoDispatcher(), World.Manager().GetDesc().Gpu);
		Installed.emplace(Pool);
		bAttached = true;
		const assets::SAssetId64 id = IdOf(GuidRust);
		Claim = World.Manager().Request(std::span<const assets::SAssetId64>(&id, 1u), assets::ELoadPriority::Normal);
		if (!FramesUntil([&] { return Claim.IsComplete() && Pool.GetSlotState(Claim.GetSlot()).bPublished; }))
		{
			return ::testing::AssertionFailure() << "the texture was not published";
		}
		return ::testing::AssertionSuccess();
	}

	void Frame ()
	{
		World.Frame();
		Engine().TickGpu(Render);
		Waits.clear();
		for (const assets::SStreamableChange& change : World.Manager().GetChanges())
		{
			Reloads += change.Change == assets::EAssetChange::Reloaded && change.Slot == Claim.GetSlot() ? 1u : 0u;
		}
	}

	bool FramesUntil (const std::function<bool ()>& Done, double Seconds = 20.0)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(Seconds);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			Frame();
			std::this_thread::sleep_for(1ms);
		}
		return true;
	}

	[[nodiscard]] uint32 Srv () const { return Pool.GetSrv(Claim.GetSlot()); }

	CMaterialStage World;
	test::CFakeIoBackend Fake;
	std::unique_ptr<platform::IIoBackend> Inner;
	test::CFakeTextureDevice Device;
	graphics::CGpuTexturePool Pool;
	std::optional<assets::CScopedTexturePool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	assets::CStreamableHandle Claim;
	std::filesystem::path RustFile;
	uint32 Reloads = 0u;
	int DeviceToken = 0;
	bool bAttached = false;
};
}


// M8 decision 19 through the watcher: the rewritten image's slot reloads once (one Reloaded change, ContentVersion + 1, the
// same slot), the pool queues the new texture as the owner's replacement and keeps answering the old SRV until it publishes,
// then answers the new one and releases the old resource; its payload has the new mean colour.
TEST_F(WatchedReloadTest, ARewrittenImageReloadsItsTextureOnceAndThePoolReplacesItAfterThePublication)
{
	FRT_TEST_MEMORY_POOL();
	STextureReloadWorld world("Перезавантаження 重载 текстура");
	ASSERT_TRUE(world.Start());
	const assets::HAsset slot = world.Claim.GetSlot();
	const uint32 oldSrv = world.Srv();
	ASSERT_NE(oldSrv, graphics::rhi::InvalidDescriptorIndex);
	const uint32 version = assets::CSlotTable::GetCurrent()->GetContentVersion(slot);
	const DirectX::XMFLOAT4 oldMean = world.Pool.GetAverageColor(slot);

	const std::vector<uint8> newer = MakeTga(200u);
	ASSERT_TRUE(RewriteAndFlush(world.World, world.RustFile, FStringView(reinterpret_cast<const char*>(newer.data()), static_cast<uint32>(newer.size()))));
	ASSERT_TRUE(world.FramesUntil([&] { return world.Pool.GetStats().Replaced == 1u; })) << "the replacement published";
	for (uint32 i = 0u; i < 20u; ++i)
	{
		world.Frame();
	}
	EXPECT_EQ(world.Reloads, 1u) << "one Reloaded change";
	EXPECT_EQ(world.Claim.GetSlot(), slot) << "the same slot";
	EXPECT_EQ(assets::CSlotTable::GetCurrent()->GetContentVersion(slot), version + 1u);
	EXPECT_EQ(world.Pool.GetStats().Replaced, 1u) << "once";
	EXPECT_NE(world.Srv(), oldSrv) << "the new texture's SRV";
	const DirectX::XMFLOAT4 newMean = world.Pool.GetAverageColor(slot);
	EXPECT_TRUE(newMean.x != oldMean.x || newMean.y != oldMean.y || newMean.z != oldMean.z) << "the new image's mean colour";
	const test::CFakeTextureDevice::STexture* old = world.Device.FindBySrv(oldSrv);
	ASSERT_NE(old, nullptr);
	EXPECT_TRUE(old->bReleased) << "the old resource released once the replacement published";
	EXPECT_EQ(world.Device.Violations, 0u);
	EXPECT_EQ(world.Pool.GetStats().Failed, 0u);
}

// A malformed rewrite (bytes no decoder reads) fails the rebuild: LOAD001 once, and the published texture stays - its SRV
// and its slot's content version unchanged, nothing replaced.
TEST_F(WatchedReloadTest, AMalformedImageRewriteKeepsThePublishedTextureAndLogsLoad001Once)
{
	FRT_TEST_MEMORY_POOL();
	STextureReloadWorld world("Перезавантаження 重载 зламана текстура");
	ASSERT_TRUE(world.Start());
	const assets::HAsset slot = world.Claim.GetSlot();
	const uint32 oldSrv = world.Srv();
	const uint32 version = assets::CSlotTable::GetCurrent()->GetContentVersion(slot);

	test::CLogCapture capture;
	ASSERT_TRUE(RewriteAndFlush(world.World, world.RustFile, "not an image at all"));
	EXPECT_TRUE(world.FramesUntil([&] { return CountLines(capture, "LOAD001") != 0u; })) << "the failed reload is logged";
	for (uint32 i = 0u; i < 30u; ++i)
	{
		world.Frame();
	}
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "once";
	EXPECT_EQ(world.Srv(), oldSrv) << "the published texture stays";
	EXPECT_EQ(assets::CSlotTable::GetCurrent()->GetContentVersion(slot), version);
	EXPECT_EQ(world.Pool.GetStats().Replaced, 0u);
	EXPECT_EQ(world.Reloads, 0u);
}
// ---------------- Models (M9a decisions 12, 16, 17, 33; piece R9b) ----------------
//
// Over the Duck copied into the scratch project (its glTF, buffer, texture and metas), loaded through the stage and drawn by
// a GPU scene whose GpuGeometry pool is on the fake device (CGpuSceneTestAccess's model Update: the geometry-use pass, the
// GPU tick, EnsureModel), read through the fake I/O backend wrapping the blocking one so the pool's writes land in the fake
// buffers. They load the Duck through the tip's fd2d9499 and b5666db4 (the model's own mesh and materials resolved and
// pinned). A rewritten buffer, the glTF's declared companion, lists every loaded sub-entry of its owner (amendment G3,
// ea4a0e4f), and a reload whose rebuild makes the payload its slot already holds is dropped before it reads (amendment G4,
// da02e62a), unless the slot's GPU copy is not that payload's (IResidencyPool::IsCopyCurrent, e41e89eb): so only the slots
// whose built bytes changed reload, and a failed rebuild fails each listed slot's reload once.

#include "Assets/Pipeline/BuildService.h"
#include "Graphics/FakeGeometryDevice.h"
#include "Graphics/GpuSceneTestAccess.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Scene/GpuGeometryPool.h"
#include "Graphics/Render/Scene/GpuScene.h"

namespace
{
constexpr FStringLiteral GuidDuck = "38cc1301eff24814951eedafd5800f8d";
constexpr FStringLiteral GuidDuckDocument = "d3e5f7a9b1c3d5e7f9a1b3c5d7e9f105";

// The first POSITION float of Duck0.bin (Duck.gltf: accessor 2, buffer view 1 at byte 0, its offset 28788).
constexpr size_t DuckFirstPositionByte = 28788u;

/**
 * The stage with the watcher over a scratch project holding Demo's Duck - with bRemap, its material `blinn3-fx` remapped to
 * a document whose `base:` names that imported material and which overrides its roughness; without, a meta that remaps
 * nothing, so the model imports its own blinn3-fx and #default (Demo's meta remaps both to Demo's documents since C9's
 * content commit 2ce29430, and the scratch project holds neither) - and the GPU scene's GpuGeometry
 * pool on the fake device registered, attached and installed as CRenderer::AttachAssets does. Start loads the Duck and draws
 * it until it is a TLAS instance. Frame() is one engine frame: the stage's Pump, then the scene's model and material work
 * with the GPU tick inside (CGpuSceneTestAccess), the Reloaded changes counted per slot. The destructor is the scene's and
 * the renderer's teardown, then the stage's shutdown.
 */
struct SModelReloadWorld
{
	explicit SModelReloadWorld (FStringView Name)
		: World(Name)
		, Fake(MakeFakeDesc())
		, Inner(platform::CreateBlockingIoBackend())
	{
		Fake.SetInner(Inner.get());
		Render.ExternalWaits = &Waits;
	}

	~SModelReloadWorld ()
	{
		Model.Reset();
		Request.Release();
		if (World.Stage != nullptr && bAttached)
		{
			test::CGpuSceneTestAccess::DropModelEntries(Scene);
			(void)Scene.GetGeometry().DrainForDetach(10.0);
			(void)World.Manager().PumpUntil([&] { return World.Manager().IsIdle(); }, 10.0, assets::EPumpScope::Frame);
			Engine().UnregisterPool(Scene.GetGeometry());
			Installed.reset();
			Scene.GetGeometry().ReleaseAll();
			Engine().AttachGpuDevice(nullptr);
		}
		World.Stop();
	}

	static test::CFakeIoBackend::SDesc MakeFakeDesc ()
	{
		test::CFakeIoBackend::SDesc fake;
		fake.Seed = 5u;
		return fake;
	}

	[[nodiscard]] assets::CStreamableManager::CEngineAccess Engine () { return test::CStreamableTestAccess::Engine(World.Manager()); }

	::testing::AssertionResult Start (bool bRemap)
	{
		const std::filesystem::path from = paths::GetEngineDir() / "Templates" / "Demo" / "Content" / "Models" / "Duck";
		DuckDir = World.Content(FStringView("Моделі/Качка"));
		std::error_code ec;
		std::filesystem::create_directories(DuckDir, ec);
		for (const FStringView file : { FStringView("Duck.gltf"), FStringView("Duck.gltf.meta"), FStringView("Duck0.bin"), FStringView("DuckCM.png"),
			FStringView("DuckCM.png.meta") })
		{
			if (!std::filesystem::copy_file(from / file.ToPath(), DuckDir / file.ToPath(), std::filesystem::copy_options::overwrite_existing, ec))
			{
				return ::testing::AssertionFailure() << FString(file).CStr() << " did not copy";
			}
		}
		if (bRemap)
		{
			DocumentFile = World.Content(FStringView("Моделі/Качка/Качка.frt"));
			const FString meta = FString::Format("FormatVersion: 1\nGuid: {}\nSubAssets:\n  Remap:\n    \"material:blinn3-fx\": {{ $asset: {} }}\n", GuidDuck,
				GuidDuckDocument);
			if (!platform::WriteFileBytes(DuckDir / "Duck.gltf.meta", meta.View().AsBytes())
				|| !WriteAsset(DocumentFile, DocumentText(0.25f).View(), GuidDuckDocument))
			{
				return ::testing::AssertionFailure() << "the remapped meta or the document was not written";
			}
		}
		else if (const FString meta = FString::Format("FormatVersion: 1\nGuid: {}\n", GuidDuck);
			!platform::WriteFileBytes(DuckDir / "Duck.gltf.meta", meta.View().AsBytes()))
		{
			return ::testing::AssertionFailure() << "the meta was not written";
		}
		CMaterialStage::SOptions options;
		options.bWatcher = true;
		options.Backend = &Fake;
		if (const FString error = World.Start(options); !error.IsEmpty())
		{
			return ::testing::AssertionFailure() << error.CStr();
		}
		test::CGpuSceneTestAccess::InitGeometry(Scene, Device);
		Engine().RegisterPool(Scene.GetGeometry());
		Engine().AttachGpuDevice(&DeviceToken);
		Scene.GetGeometry().Attach(Engine().GetIoDispatcher(), World.Manager().GetDesc().Gpu);
		Installed.emplace(Scene.GetGeometry());
		bAttached = true;
		const assets::SAssetId64 id = IdOf(GuidDuck);
		Request = World.Manager().Request(std::span<const assets::SAssetId64>(&id, 1u), assets::ELoadPriority::Normal);
		if (!FramesUntil([&] { return Request.IsComplete(); }) || Request.HasFailures())
		{
			return ::testing::AssertionFailure() << "the Duck did not load";
		}
		Model = Request.Get<graphics::SRenderModel>(0u);
		for (const auto& material : Model->Materials)
		{
			if (material.IsNull())
			{
				return ::testing::AssertionFailure() << "a material import of the Duck names no asset of the scratch project";
			}
		}
		if (!FramesUntil([&] { return Last.TlasInstances == 1u; }))
		{
			return ::testing::AssertionFailure() << "the Duck was not drawn";
		}
		return ::testing::AssertionSuccess();
	}

	// The document's text: its base the Duck's imported blinn3-fx, its roughness Roughness.
	static FString DocumentText (float Roughness)
	{
		return MaterialDocument(FString::Format("base: {{ $asset: {}, sub: \"material:blinn3-fx\" }}\nroughness: {}\n", GuidDuck, Roughness).View());
	}

	void Frame ()
	{
		World.Frame();
		graphics::SSceneInstance instance;
		if (Model.IsReady())
		{
			instance.Model = Model.Get();
			instance.ModelHandle = Model.GetSlot();
			instance.ObjectToWorld = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
			instance.Key = 1u;
		}
		Last = test::CGpuSceneTestAccess::UpdateModels(Scene, Render, std::span<const graphics::SSceneInstance>(&instance, Model.IsReady() ? 1u : 0u),
			[this] { Engine().TickGpu(Render); });
		if (Model.IsReady() && !Model->Materials.empty())
		{
			test::CGpuSceneTestAccess::UpdateMaterials(Scene, { Model->Materials[0].Handle });
			bMaterialVersionChanged = bMaterialVersionChanged || Scene.HasMaterialVersionChanged();
		}
		Waits.clear();
		for (const assets::SStreamableChange& change : World.Manager().GetChanges())
		{
			if (change.Change == assets::EAssetChange::Reloaded)
			{
				++Reloads[change.Slot.Index];
			}
		}
	}

	bool FramesUntil (const std::function<bool ()>& Done, double Seconds = 60.0)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(Seconds);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			Frame();
			std::this_thread::sleep_for(1ms);
		}
		return true;
	}

	[[nodiscard]] uint64 Translated () const { return World.Stage->GetBuildService()->GetCounters().Translated; }
	[[nodiscard]] assets::HAsset MeshSlot () const { return Model.IsReady() ? Model->Mesh.Handle : assets::HAsset {}; }
	[[nodiscard]] uint32 ReloadsOf (assets::HAsset Slot) const
	{
		const auto it = Reloads.find(Slot.Index);
		return it != Reloads.end() ? it->second : 0u;
	}

	CMaterialStage World;
	test::CFakeIoBackend Fake;
	std::unique_ptr<platform::IIoBackend> Inner;
	test::CFakeGeometryDevice Device;
	graphics::CGpuScene Scene;
	std::optional<assets::CScopedGeometryPool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	assets::CStreamableHandle Request;
	assets::TAssetPtr<graphics::SRenderModel> Model;
	test::CGpuSceneTestAccess::SModelUpdate Last;
	std::unordered_map<uint32, uint32> Reloads;
	std::filesystem::path DuckDir;
	std::filesystem::path DocumentFile;
	int DeviceToken = 0;
	bool bAttached = false;
	bool bMaterialVersionChanged = false;
};

std::vector<uint8> ReadBytes (const std::filesystem::path& File)
{
	return platform::ReadFileBytes(File).value_or(std::vector<uint8>());
}
}


// Decisions 12 and 33 through the watcher: the Duck's buffer rewritten (its first vertex moved) runs Translate once more, the
// mesh reloads in its slot (ContentVersion + 1) and the pool publishes it as the owner's replacement, and the model's scene
// entry refreshes from the new published version (GpuScene.cpp's MeshContentVersion check, decision 31), not from a model
// reload: the model and its materials rebuild to the bytes they hold and do not reload (amendment G4). The model stays drawn
// throughout.
TEST_F(WatchedReloadTest, ARewrittenGltfBufferTranslatesOnceReplacesTheMeshAndTheModelsEntryRefreshes)
{
	FRT_TEST_MEMORY_POOL();
	SModelReloadWorld world("Перезавантаження 重载 модель");
	ASSERT_TRUE(world.Start(false));
	const assets::HAsset mesh = world.MeshSlot();
	const uint32 meshVersion = assets::CSlotTable::GetCurrent()->GetContentVersion(mesh);
	const uint64 translated = world.Translated();
	ASSERT_EQ(test::CGpuSceneTestAccess::ModelEntry(world.Scene, world.Model.GetSlot()).MeshContentVersion, meshVersion);

	std::vector<uint8> buffer = ReadBytes(world.DuckDir / "Duck0.bin");
	ASSERT_GT(buffer.size(), DuckFirstPositionByte + 4u);
	float x = 0.0f;
	std::memcpy(&x, buffer.data() + DuckFirstPositionByte, 4u);
	x *= 0.5f;
	std::memcpy(buffer.data() + DuckFirstPositionByte, &x, 4u);
	ASSERT_TRUE(RewriteAndFlush(world.World, world.DuckDir / "Duck0.bin", FStringView(reinterpret_cast<const char*>(buffer.data()), static_cast<uint32>(buffer.size()))));
	// The mesh published, and every reload the change listed - the model's and the materials' included, judged on their own
	// schedule - settled, so the counts below are final.
	ASSERT_TRUE(world.FramesUntil([&] { return world.Scene.GetGeometry().GetStats().Replaced == 1u && world.World.Manager().IsIdle(); }))
		<< "the new mesh published as a replacement";
	for (uint32 i = 0u; i < 10u; ++i)
	{
		world.Frame();
	}
	EXPECT_EQ(world.Translated(), translated + 1u) << "Translate once more";
	EXPECT_EQ(world.MeshSlot(), mesh) << "the model names the same mesh slot";
	EXPECT_EQ(assets::CSlotTable::GetCurrent()->GetContentVersion(mesh), meshVersion + 1u) << "the mesh reloaded once";
	EXPECT_EQ(world.ReloadsOf(mesh), 1u);
	EXPECT_EQ(test::CGpuSceneTestAccess::ModelEntry(world.Scene, world.Model.GetSlot()).MeshContentVersion, meshVersion + 1u)
		<< "the model's entry follows the published version";
	EXPECT_EQ(world.ReloadsOf(world.Model.GetSlot()), 0u) << "the model's bytes did not change";
	for (const auto& material : world.Model->Materials)
	{
		EXPECT_EQ(world.ReloadsOf(material.Handle), 0u) << "nor its materials'";
	}
	EXPECT_EQ(world.Last.TlasInstances, 1u) << "drawn throughout";
	EXPECT_EQ(world.Device.Violations, 0u);
}

// A malformed buffer (a few bytes) fails the Translate, and with it the rebuild of every slot the companion's change listed
// (amendment G3): each of the Duck's loaded closure - the model, its mesh and its two materials - logs LOAD001 once, its
// reload failed, a line of its own each (none twice, none missing); and the published mesh stays - its slot's
// ContentVersion, nothing replaced, the model still drawn.
TEST_F(WatchedReloadTest, AMalformedGltfBufferRewriteKeepsThePublishedMeshAndLogsLoad001Once)
{
	FRT_TEST_MEMORY_POOL();
	SModelReloadWorld world("Перезавантаження 重载 зламана модель");
	ASSERT_TRUE(world.Start(false));
	const assets::HAsset mesh = world.MeshSlot();
	const uint32 meshVersion = assets::CSlotTable::GetCurrent()->GetContentVersion(mesh);
	ASSERT_EQ(world.Model->Materials.size(), 2u) << "blinn3-fx and Assimp's #default";
	constexpr uint32 Closure = 4u;   // the model, its mesh and its two materials

	test::CLogCapture capture;
	ASSERT_TRUE(RewriteAndFlush(world.World, world.DuckDir / "Duck0.bin", "not a buffer"));
	EXPECT_TRUE(world.FramesUntil([&] { return CountLines(capture, "LOAD001") >= Closure && world.World.Manager().IsIdle(); }))
		<< "every failed reload is logged";
	for (uint32 i = 0u; i < 30u; ++i)
	{
		world.Frame();
	}
	EXPECT_EQ(CountLines(capture, "LOAD001"), Closure) << "once per failed slot:\n" << LinesWith(capture, "LOAD001").CStr();
	// Each slot's line once: a line's subject is its referrer chain, the slot last ("<model> → <model>#<label>"), then ": ".
	for (const FStringView slot : { FStringView("Duck.gltf: "), FStringView("Duck.gltf#mesh:#flat: "), FStringView("Duck.gltf#material:blinn3-fx: "),
		FStringView("Duck.gltf#material:#default: ") })
	{
		EXPECT_EQ(std::count_if(capture.GetEntries().begin(), capture.GetEntries().end(), [&] (const test::CLogCapture::SEntry& Entry)
			{
				return Entry.Line.Contains("LOAD001") && Entry.Line.Contains(slot);
			}), 1) << "the line of '" << FString(slot).CStr() << "' once:\n" << LinesWith(capture, "LOAD001").CStr();
	}
	EXPECT_EQ(assets::CSlotTable::GetCurrent()->GetContentVersion(mesh), meshVersion) << "the published mesh stays";
	EXPECT_EQ(world.Scene.GetGeometry().GetStats().Replaced, 0u);
	EXPECT_EQ(world.Last.TlasInstances, 1u) << "still drawn";
}

// Decisions 16, 17 and 33 and §9.2's base edge: a glTF material factor edited in the .gltf's JSON runs Translate once more,
// and the remapped document whose base: is that imported material reloads - a payload swap, ContentVersion + 1, the new
// factor through its base, its own override kept, HasMaterialVersionChanged - while no mesh is replaced (its bytes did not
// change: early cutoff). An edit of the document itself is a payload swap too.
TEST_F(WatchedReloadTest, AGltfMaterialFactorEditReloadsTheRemappedDocumentReplacesNoMeshAndADocumentEditIsAPayloadSwap)
{
	FRT_TEST_MEMORY_POOL();
	SModelReloadWorld world("Перезавантаження 重载 матеріал моделі");
	ASSERT_TRUE(world.Start(true));
	ASSERT_EQ(world.Model->Materials.size(), 2u);
	const assets::HAsset document = world.Model->Materials[0].Handle;
	ASSERT_EQ(document, CMaterialStage::SlotOf(IdOf(GuidDuckDocument))) << "the remap target is the model's first material";
	const auto payload = [&] { return static_cast<const graphics::SMaterial*>(assets::CSlotTable::GetCurrent()->GetPayload(document)); };
	ASSERT_FLOAT_EQ(payload()->Metallic, 0.0f) << "blinn3-fx's metallic factor, through the base";
	ASSERT_FLOAT_EQ(payload()->Roughness, 0.25f) << "the document's own";
	const assets::HAsset mesh = world.MeshSlot();
	const uint32 meshVersion = assets::CSlotTable::GetCurrent()->GetContentVersion(mesh);
	const uint32 version = assets::CSlotTable::GetCurrent()->GetContentVersion(document);
	const uint64 translated = world.Translated();
	world.bMaterialVersionChanged = false;

	const std::vector<uint8> gltf = ReadBytes(world.DuckDir / "Duck.gltf");
	const FString edited = FString(FStringView(reinterpret_cast<const char*>(gltf.data()), static_cast<uint32>(gltf.size())))
		.Replace("\"metallicFactor\": 0.0", "\"metallicFactor\": 0.5");
	ASSERT_NE(edited.View(), FStringView(reinterpret_cast<const char*>(gltf.data()), static_cast<uint32>(gltf.size())));
	ASSERT_TRUE(RewriteAndFlush(world.World, world.DuckDir / "Duck.gltf", edited.View()));
	// The document swapped, and every other reload the edit listed (the mesh's, the model's) settled, so no late one follows.
	ASSERT_TRUE(world.FramesUntil([&] { return assets::CSlotTable::GetCurrent()->GetContentVersion(document) > version && world.World.Manager().IsIdle(); }))
		<< "the document reloaded through its base";
	for (uint32 i = 0u; i < 10u; ++i)
	{
		world.Frame();
	}
	EXPECT_EQ(world.Translated(), translated + 1u) << "Translate once more";
	EXPECT_EQ(assets::CSlotTable::GetCurrent()->GetContentVersion(document), version + 1u) << "one payload swap";
	EXPECT_EQ(world.Model->Materials[0].Handle, document) << "the same slot";
	EXPECT_FLOAT_EQ(payload()->Metallic, 0.5f) << "the new factor through the base";
	EXPECT_FLOAT_EQ(payload()->Roughness, 0.25f) << "the document's own override kept";
	EXPECT_TRUE(world.bMaterialVersionChanged) << "the scene's entry saw the swap";
	EXPECT_EQ(assets::CSlotTable::GetCurrent()->GetContentVersion(mesh), meshVersion) << "no mesh reloaded: its bytes did not change";
	EXPECT_EQ(world.Scene.GetGeometry().GetStats().Replaced, 0u) << "no mesh replaced";
	EXPECT_EQ(world.ReloadsOf(world.Model.GetSlot()), 0u) << "nor the model: its import table did not change";

	// The document edited itself: a payload swap.
	ASSERT_TRUE(RewriteAndFlush(world.World, world.DocumentFile, SModelReloadWorld::DocumentText(0.75f).View()));
	ASSERT_TRUE(world.FramesUntil([&] { return assets::CSlotTable::GetCurrent()->GetContentVersion(document) > version + 1u; }));
	EXPECT_FLOAT_EQ(payload()->Roughness, 0.75f);
	EXPECT_FLOAT_EQ(payload()->Metallic, 0.5f);
	EXPECT_EQ(world.Model->Materials[0].Handle, document);
}

// Amendment G4's cutoff over a GPU copy (IResidencyPool::IsCopyCurrent, e41e89eb): the Duck's buffer rewritten while the fake
// backend fails every GPU write reloads the mesh (ContentVersion + 1), but its replacement's write fails - the pool's one
// "the mesh loaded before stays" line, nothing replaced, the version published before still drawn. The same buffer saved
// again, the writes landing now, makes the payload the slot holds; it is still no unchanged reload, since the pool's copy is
// not that payload: the mesh reloads and its replacement publishes. The next save of the same bytes is cut off - no reload,
// nothing replaced. Translate runs once (the later saves key the first one's intermediate), and the model reloads at no step.
TEST_F(WatchedReloadTest, ASaveOfTheSameBufferRetriesAMeshReplacementWhoseWriteFailedAndTheNextEqualSaveIsCutOff)
{
	FRT_TEST_MEMORY_POOL();
	SModelReloadWorld world("Перезавантаження 重载 повтор моделі");
	auto bFail = std::make_shared<std::atomic<bool>>(false);
	world.Fake.SetFaultHook([bFail] (const test::CFakeIoBackend::SReadInfo& Read)
	{
		test::CFakeIoBackend::SReadFault fault;
		fault.bFail = bFail->load() && Read.Path.IsEmpty();   // a GPU write (its source is memory, no file), while armed
		return fault;
	});
	ASSERT_TRUE(world.Start(false));
	const assets::HAsset model = world.Model.GetSlot();
	const assets::HAsset mesh = world.MeshSlot();
	const auto meshVersion = [&] { return assets::CSlotTable::GetCurrent()->GetContentVersion(mesh); };
	const auto entryVersion = [&] { return test::CGpuSceneTestAccess::ModelEntry(world.Scene, model).MeshContentVersion; };
	const uint32 version = meshVersion();
	const uint64 translated = world.Translated();
	ASSERT_EQ(world.Scene.GetGeometry().GetStats().Failed, 0u);

	std::vector<uint8> buffer = ReadBytes(world.DuckDir / "Duck0.bin");
	ASSERT_GT(buffer.size(), DuckFirstPositionByte + 4u);
	float x = 0.0f;
	std::memcpy(&x, buffer.data() + DuckFirstPositionByte, 4u);
	x *= 0.5f;
	std::memcpy(buffer.data() + DuckFirstPositionByte, &x, 4u);
	const FStringView bytes(reinterpret_cast<const char*>(buffer.data()), static_cast<uint32>(buffer.size()));
	test::CLogCapture capture;

	// The reload whose replacement's write fails: the payload is the new buffer's, the mesh drawn the one published before.
	bFail->store(true);
	ASSERT_TRUE(RewriteAndFlush(world.World, world.DuckDir / "Duck0.bin", bytes));
	ASSERT_TRUE(world.FramesUntil([&] { return world.Scene.GetGeometry().GetStats().Failed == 1u; })) << "the replacement's write failed";
	bFail->store(false);
	for (uint32 i = 0u; i < 10u; ++i)
	{
		world.Frame();
	}
	EXPECT_EQ(meshVersion(), version + 1u) << "the mesh reloaded once";
	EXPECT_EQ(CountLines(capture, "the mesh loaded before stays"), 1u);
	EXPECT_EQ(world.Scene.GetGeometry().GetStats().Replaced, 0u);
	EXPECT_EQ(entryVersion(), version) << "the scene draws the version published before";
	EXPECT_FALSE(world.Scene.GetGeometry().IsCopyCurrent(mesh));

	// The same buffer saved again: the pool's copy is not the payload's, so the reload is not cut off; it publishes now.
	ASSERT_TRUE(RewriteAndFlush(world.World, world.DuckDir / "Duck0.bin", bytes));
	ASSERT_TRUE(world.FramesUntil([&] { return world.Scene.GetGeometry().GetStats().Replaced == 1u; })) << "retried and published";
	for (uint32 i = 0u; i < 10u; ++i)
	{
		world.Frame();
	}
	EXPECT_EQ(meshVersion(), version + 2u) << "reloaded again";
	EXPECT_EQ(world.ReloadsOf(mesh), 2u);
	EXPECT_EQ(entryVersion(), version + 2u) << "the model's entry follows the published version";
	EXPECT_TRUE(world.Scene.GetGeometry().IsCopyCurrent(mesh));

	// Once more: the pool's copy is the payload's, so the reload is cut off once the build service has judged the save.
	const auto judged = [&]
	{
		const assets::SBuildServiceCounters counters = world.World.Stage->GetBuildService()->GetCounters();
		return counters.StateHits + counters.WorkerStateHits + counters.DdcHits;
	};
	const uint64 before = judged();
	ASSERT_TRUE(RewriteAndFlush(world.World, world.DuckDir / "Duck0.bin", bytes));
	ASSERT_TRUE(world.FramesUntil([&] { return judged() > before && world.World.Manager().IsIdle(); })) << "the save was judged";
	for (uint32 i = 0u; i < 10u; ++i)
	{
		world.Frame();
	}
	EXPECT_EQ(meshVersion(), version + 2u) << "cut off";
	EXPECT_EQ(world.ReloadsOf(mesh), 2u);
	EXPECT_EQ(world.Scene.GetGeometry().GetStats().Replaced, 1u) << "nothing replaced";
	EXPECT_EQ(world.Scene.GetGeometry().GetStats().Failed, 1u);
	EXPECT_EQ(world.Translated(), translated + 1u) << "the later saves key the first one's intermediate";
	EXPECT_EQ(world.ReloadsOf(model), 0u) << "the model reloads at no step";
	EXPECT_EQ(world.Last.TlasInstances, 1u) << "drawn throughout";
	EXPECT_EQ(world.Device.Violations, 0u);
}

#endif
