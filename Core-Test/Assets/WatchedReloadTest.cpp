// What reloads files in dev builds. Input action maps reload through the file watcher service
// (Assets/FileWatcherService.h) instead of polling every file's time: a map is read again inside the pump
// that reports its file, and dropping the watcher ends every subscription. The rule the watcher's users
// share, IsFileAffected and CAffectedFiles: a file is affected by a change of its path or of a directory
// above it, not by a removal, nor by its .meta beside it.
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
// Everything runs in directories with non-ASCII names, on the real Windows watcher; the material and texture cases need
// the dev pipeline (the registry and the build service), so Release skips them; the texture cases need the pool, which
// Headless does not compile.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "Assets/AssetRegistry.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Runtime/StreamableManager.h"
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
#endif
