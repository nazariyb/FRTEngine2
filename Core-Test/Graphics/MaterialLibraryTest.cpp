// The material façade (Graphics/Render/MaterialLibrary.h; AssetManager-Design §14.1, §8.11; M7 decisions 5-9, 25, 48;
// piece R7a), attached to a stage as CEngine attaches it, or detached. Invariants:
// - inside a loading phase LoadOrCreateMaterial returns at once with the caller's default, and the phase's end completes
//   the material; outside one it waits for that load, counted as a synchronous load (LOAD002 under SyncLoadPolicy=Fail);
// - every spelling of one material - its path, a former path (FormerPaths), another case - is one GUID and one object, and
//   a spelling that is not the file's current one is a REF006 notice, once, at Verbose;
// - a texture the asset does not decide names the file the caller's relative string means beside the path it asked for
//   (decision 10), wherever the material's document now lives: a model's material document moved to another folder
//   resolves the model's default texture as an unmoved one does, which is what Release resolves (SourcePath stays the
//   current file); unmoved, the resolved path is byte for byte the one SourcePath's folder gave;
// - a path that resolves to nothing never writes: a standalone caller gets LOAD001 once and a transient built from its
//   default (shared by repeated calls), a model's caller one Info line and no code; the project's files are unchanged;
// - a detached library hands out cached transients of the caller's default and reads, writes and reports nothing; an attach
//   ends when its stage's bridge is uninstalled, even if that address is installed again later, until the next Attach;
// - nothing at run time reads or rewrites a legacy material (decisions 15, 20; piece C7d): a version-1 key:value
//   .frtmat.yml left in a project that recorded documents.material (a MIG002 stray, in a writable project) has no build,
//   so its load gives the caller's default with one LOAD001, and the file keeps its bytes and its write time;
// - -Assets:Loader=0 (decision 25) gives the same values as the streamable manager for every material of Blank, read in
//   place, loads a `base:` chain, and rebuilds a value its DDC does not hold (decision 36's miss) instead of failing.
// Scratch projects live under non-ASCII paths with their own DDCs; Blank is read in place, read-only. Every wait is
// bounded; each stage installs its own bridge and leaves none. The detached case runs in every configuration; the rest
// needs the dev pipeline (the registry and the build service), so Release skips it.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <system_error>
#include <vector>

#include "Graphics/MaterialGoldens.h"
#include "Graphics/MaterialStageWorld.h"
#include "Log/Log.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Containers/String.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Graphics/Render/MaterialUseRecorder.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

#if FRT_WITH_DEV_TOOLS
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/RegistryView.h"
#include "Graphics/Render/MaterialApply.h"
#endif

using namespace frt;
using namespace frt::graphics;


namespace
{
// Every file below Root with its bytes, by its path relative to Root: a directory "unchanged" compares equal.
std::map<FString, std::vector<uint8>> SnapshotFiles (const std::filesystem::path& Root)
{
	std::map<FString, std::vector<uint8>> files;
	std::error_code ec;
	for (std::filesystem::recursive_directory_iterator it(Root, ec), end; !ec && it != end; it.increment(ec))
	{
		if (it->is_regular_file(ec))
		{
			std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(it->path());
			files.emplace(FString::FromPath(it->path().lexically_relative(Root), EPathStyle::Generic), bytes ? std::move(*bytes) : std::vector<uint8>());
		}
	}
	return files;
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Text)
{
	return static_cast<uint32>(std::count_if(Capture.GetEntries().begin(), Capture.GetEntries().end(),
		[&] (const test::CLogCapture::SEntry& Entry) { return Entry.Line.Contains(Text); }));
}

SMaterial MakeDefault (float Roughness)
{
	SMaterial material;
	material.Roughness = Roughness;
	material.Metallic = 0.5f;
	material.BaseColorTexturePath = "albedo.png";
	return material;
}

// A directory of this process's own, with a non-ASCII name.
class CScratchDir
{
public:
	explicit CScratchDir (FStringView Name)
		: Dir(std::filesystem::temp_directory_path() / FString::Format("FRT Фасад 外观 {} {}", Name, platform::GetCurrentProcessId()).ToPath())
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::create_directories(Dir, ec);
	}

	~CScratchDir ()
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
	}

	CScratchDir (const CScratchDir&) = delete;
	CScratchDir& operator= (const CScratchDir&) = delete;

	std::filesystem::path Dir;
};
}


TEST(MaterialLibraryTest, ADetachedLibraryReturnsCachedTransientsOfTheDefaultAndTouchesNoFile)
{
	FRT_TEST_MEMORY_POOL();
	const CScratchDir scratch("відʼєднана");
	const std::filesystem::path legacy = scratch.Dir / FStringView("Цегла.frtmat.yml").ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(legacy, FStringView("version: 1\nroughness: 0.25\n").AsBytes()));
	const std::map<FString, std::vector<uint8>> before = SnapshotFiles(scratch.Dir);
	std::error_code ec;
	const std::filesystem::file_time_type time = std::filesystem::last_write_time(legacy, ec);

	test::CLogCapture capture;
	CMaterialLibrary library;
	const memory::TRefShared<SMaterial> brick = library.LoadOrCreateMaterial(legacy, MakeDefault(0.9f));
	const memory::TRefShared<SMaterial> again = library.LoadOrCreateMaterial(legacy, MakeDefault(0.1f));
	const memory::TRefShared<SMaterial> missing = library.LoadOrCreateMaterial(scratch.Dir / "Missing.frtmat.yml", MakeDefault(0.4f));
	ASSERT_TRUE(brick && again && missing);
	EXPECT_EQ(brick.GetRawIgnoringLifetime(), again.GetRawIgnoringLifetime()) << "cached by path";
	EXPECT_EQ(brick->Roughness, 0.9f) << "the caller's default: the file is not read";
	EXPECT_EQ(brick->Metallic, 0.5f);
	EXPECT_TRUE(brick->Flags.HasFlag(EMaterialFlags::UseBaseColorTexture)) << "with its derived state";
	EXPECT_EQ(brick->Name, "Цегла.frtmat") << "named after the file's stem, as the legacy library named it";
	EXPECT_EQ(brick->SourcePath, legacy);
	EXPECT_EQ(missing->Roughness, 0.4f);
	EXPECT_EQ(SnapshotFiles(scratch.Dir), before) << "nothing created, nothing rewritten";
	EXPECT_EQ(std::filesystem::last_write_time(legacy, ec), time);
	EXPECT_TRUE(capture.GetEntries().empty()) << "a detached library reports nothing";
	uint32 visited = 0u;
	library.ForEachMaterial([&] (const memory::TRefShared<SMaterial>&) { ++visited; });
	EXPECT_EQ(visited, 2u);
}


#if FRT_WITH_DEV_TOOLS
namespace
{
using test::material_stage::CMaterialStage;
using test::material_stage::IdOf;
using test::material_stage::MaterialDocument;
using test::material_stage::WriteAsset;

constexpr FStringLiteral GuidBrick = "b17a0c3e5d6f4a1b8c9d0e1f2a3b4c01";
constexpr FStringLiteral GuidMoss = "b17a0c3e5d6f4a1b8c9d0e1f2a3b4c02";
constexpr FStringLiteral GuidStone = "b17a0c3e5d6f4a1b8c9d0e1f2a3b4c03";
constexpr FStringLiteral GuidTexture = "b17a0c3e5d6f4a1b8c9d0e1f2a3b4c04";
}


TEST(MaterialLibraryTest, InsideALoadingPhaseTheCallReturnsAtOnceAndThePhasesEndCompletesTheMaterial)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 фаза");
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Матеріали/Цегла.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick));
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::CStreamableManager& manager = world.Manager();
	const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;

	assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("BuildWorld");
	const memory::TRefShared<SMaterial> brick = world.Library.LoadOrCreateMaterial(world.Content(FStringView("Матеріали/Цегла.frt")), MakeDefault(0.9f));
	ASSERT_TRUE(brick);
	EXPECT_EQ(brick->Roughness, 0.9f) << "until the phase's end the material holds the caller's default";
	EXPECT_EQ(brick->Metallic, 0.5f);
	ASSERT_TRUE(phase.End(30.0));
	EXPECT_EQ(brick->Roughness, 0.25f) << "the phase's end completed it";
	EXPECT_EQ(brick->Metallic, 0.5f) << "what the document does not decide is the caller's default";
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore) << "no synchronous load";
	EXPECT_EQ(world.Bridge().FindLive(IdOf(GuidBrick)).GetRawIgnoringLifetime(), brick.GetRawIgnoringLifetime());
}

TEST(MaterialLibraryTest, OutsideAPhaseTheCallWaitsAndCountsASyncLoadWhichIsLoad002UnderTheFailPolicy)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 синхронно");
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Цегла.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick));
	world.Config.SetOverride("Assets", "SyncLoadPolicy", "Fail");
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::CStreamableManager& manager = world.Manager();
	const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;

	test::CLogCapture capture;
	const memory::TRefShared<SMaterial> brick = world.Library.LoadOrCreateMaterial(world.Content(FStringView("Цегла.frt")), MakeDefault(0.9f));
	EXPECT_EQ(brick->Roughness, 0.25f) << "waited for its load";
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u) << "counted as a synchronous load";
	EXPECT_EQ(CountLines(capture, "LOAD002"), 1u) << "LOAD002 under [Assets] SyncLoadPolicy=Fail";
	// A cache hit waits for nothing.
	(void)world.Library.LoadOrCreateMaterial(world.Content(FStringView("Цегла.frt")), MakeDefault(0.9f));
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u);
}

TEST(MaterialLibraryTest, EverySpellingOfOneMaterialIsOneObjectAndAFormerOneIsARef006NoticeOnce)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 написання");
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Матеріали/Brick.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick,
		{ FString("/Project/Old/Brick.frtmat.yml"), FString("/Project/Older/Brick.frtmat.yml") }));
	ASSERT_TRUE(world.Start().IsEmpty());

	test::CLogCapture capture;
	assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BuildWorld");
	const memory::TRefShared<SMaterial> current = world.Library.LoadOrCreateMaterial(world.Content(FStringView("Матеріали/Brick.frt")), MakeDefault(0.9f));
	// At the runtime log's level (Info) a former spelling writes nothing; at Verbose it is the one REF006 notice.
	const memory::TRefShared<SMaterial> older = world.Library.LoadOrCreateMaterial(world.Content("Older/Brick.frtmat.yml"), MakeDefault(0.1f));
	EXPECT_EQ(CountLines(capture, "REF006"), 0u) << "the runtime log stays quiet";
	ASSERT_TRUE(log::SetMinLevel(log::Assets, log::ELevel::Verbose));
	const memory::TRefShared<SMaterial> former = world.Library.LoadOrCreateMaterial(world.Content("Old/Brick.frtmat.yml"), MakeDefault(0.1f));
	const memory::TRefShared<SMaterial> formerAgain = world.Library.LoadOrCreateMaterial(world.Content("Old/Brick.frtmat.yml"), MakeDefault(0.1f));
	const memory::TRefShared<SMaterial> upper = world.Library.LoadOrCreateMaterial(world.Content(FStringView("Матеріали/BRICK.FRT")), MakeDefault(0.1f));
	log::ResetMinLevel(log::Assets);
	ASSERT_TRUE(phase.End(30.0));
	EXPECT_EQ(former.GetRawIgnoringLifetime(), current.GetRawIgnoringLifetime()) << "a former path is the same GUID";
	EXPECT_EQ(older.GetRawIgnoringLifetime(), current.GetRawIgnoringLifetime());
	EXPECT_EQ(formerAgain.GetRawIgnoringLifetime(), current.GetRawIgnoringLifetime());
	EXPECT_EQ(upper.GetRawIgnoringLifetime(), current.GetRawIgnoringLifetime()) << "another case is the same file";
	EXPECT_EQ(current->Roughness, 0.25f);
	EXPECT_EQ(current->Metallic, 0.5f) << "the first caller's default";
	EXPECT_EQ(current->SourcePath.filename(), std::filesystem::path("Brick.frt")) << "the material's current file";
	EXPECT_EQ(CountLines(capture, "REF006 '/Project/Old/Brick.frtmat.yml'"), 1u) << "the former spelling noted once";
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		if (entry.Line.Contains("REF006"))
		{
			EXPECT_EQ(entry.Level, log::ELevel::Verbose) << "a notice for Verbose only";
		}
	}
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
}

// Decision 10 after the M7 review (F5): SRenderModel::LoadFromFile's defaults hold texture paths relative to the model's
// folder, and it asks for <model folder>/<stem>_mat<N>.frtmat.yml. One material document stays beside the model, the other
// was moved to another folder (its FormerPaths keep the model's spelling, as decision 7 follows it); neither decides the
// normal texture. Both must resolve the default's normal texture to the model folder's file - what a package resolves
// against the requested path - not to a file beside the moved document, while SourcePath stays the material's current file.
TEST(MaterialLibraryTest, AModelDefaultsUndecidedTextureNamesTheSameFileAfterItsMaterialDocumentMoves)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 переміщений");
	const std::filesystem::path model = world.Content(FStringView("Моделі/Качка/Качка.gltf"));
	const std::filesystem::path normal = world.Content(FStringView("Моделі/Качка/Качка нормаль.png"));
	ASSERT_TRUE(WriteAsset(normal, test::material_stage::TinyPng, GuidTexture));
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Моделі/Качка/Качка_mat0.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick,
		{ FString("/Project/Моделі/Качка/Качка_mat0.frtmat.yml") }));
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Матеріали/Качка_mat1.frt")), MaterialDocument("roughness: 0.75\n").View(), GuidMoss,
		{ FString("/Project/Моделі/Качка/Качка_mat1.frtmat.yml") }));
	ASSERT_TRUE(world.Start().IsEmpty());

	// The model's defaults: the normal map relative to the model's folder, as ImportMaterial writes it.
	SMaterial modelDefault;
	modelDefault.NormalTexturePath = FStringView("Качка нормаль.png");
	const std::filesystem::path unmovedRequest = world.Content(FStringView("Моделі/Качка/Качка_mat0.frtmat.yml"));
	const std::filesystem::path movedRequest = world.Content(FStringView("Моделі/Качка/Качка_mat1.frtmat.yml"));
	memory::TRefShared<SMaterial> unmoved;
	memory::TRefShared<SMaterial> moved;
	{
		assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BuildWorld");
		{
			const SMaterialCallerScope caller(model, 0u);
			unmoved = world.Library.LoadOrCreateMaterial(unmovedRequest, modelDefault);
		}
		{
			const SMaterialCallerScope caller(model, 1u);
			moved = world.Library.LoadOrCreateMaterial(movedRequest, modelDefault);
		}
		ASSERT_TRUE(phase.End(30.0));
	}
	ASSERT_TRUE(unmoved && moved);
	ASSERT_EQ(unmoved->Roughness, 0.25f) << "loaded from its document";
	ASSERT_EQ(moved->Roughness, 0.75f) << "the moved document, found through its FormerPaths";
	EXPECT_EQ(moved->SourcePath.filename(), std::filesystem::path(FStringView("Качка_mat1.frt").ToPath())) << "SourcePath: the current file";
	EXPECT_EQ(moved->SourcePath.parent_path().filename(), std::filesystem::path(FStringView("Матеріали").ToPath()));

	const std::filesystem::path movedFile = moved->ResolveTexturePath(moved->NormalTexturePath);
	const std::filesystem::path unmovedFile = unmoved->ResolveTexturePath(unmoved->NormalTexturePath);
	const std::filesystem::path requested = (movedRequest.parent_path() / FStringView("Качка нормаль.png").ToPath()).lexically_normal();
	EXPECT_EQ(movedFile.native(), requested.native()) << "the moved document's undecided texture is the model folder's file, as a package resolves it";
	EXPECT_EQ(unmovedFile.native(), requested.native());
	EXPECT_TRUE(std::filesystem::exists(movedFile)) << FString::FromPath(movedFile, EPathStyle::Generic).CStr();
	// Unmoved, byte for byte what SourcePath's folder gave the caller's relative string.
	const std::filesystem::path beside = (unmoved->SourcePath.parent_path() / FStringView("Качка нормаль.png").ToPath()).lexically_normal();
	EXPECT_EQ(unmovedFile.native(), beside.native());
}

TEST(MaterialLibraryTest, AMissingStandaloneMaterialLogsLoad001OnceAndWritesNothing)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 відсутній");
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Цегла.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick));
	ASSERT_TRUE(world.Start().IsEmpty());
	ASSERT_TRUE(world.WaitIdle());
	const std::map<FString, std::vector<uint8>> before = SnapshotFiles(world.ProjectDir / "Content");

	test::CLogCapture capture;
	const std::filesystem::path path = world.Content(FStringView("Матеріали/Немає.frtmat.yml"));
	const memory::TRefShared<SMaterial> first = world.Library.LoadOrCreateMaterial(path, MakeDefault(0.4f));
	const memory::TRefShared<SMaterial> again = world.Library.LoadOrCreateMaterial(path, MakeDefault(0.7f));
	ASSERT_TRUE(first && again);
	EXPECT_EQ(first.GetRawIgnoringLifetime(), again.GetRawIgnoringLifetime()) << "the transient is cached under its path";
	EXPECT_EQ(first->Roughness, 0.4f) << "built from the caller's default";
	EXPECT_TRUE(first->Flags.HasFlag(EMaterialFlags::UseBaseColorTexture)) << "with its derived state";
	EXPECT_EQ(CountLines(capture, "LOAD001 /Project/Матеріали/Немає.frtmat.yml: material not found"), 1u) << "LOAD001 once, its subject the path";
	EXPECT_TRUE(world.WaitIdle());
	EXPECT_EQ(SnapshotFiles(world.ProjectDir / "Content"), before) << "a missing material is never created";
	EXPECT_FALSE(std::filesystem::exists(path));
}

TEST(MaterialLibraryTest, AMissingModelMaterialLogsOneInfoLineAndNoCode)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 модель");
	ASSERT_TRUE(world.Start().IsEmpty());

	test::CLogCapture capture;
	const std::filesystem::path path = world.Content(FStringView("Моделі/Герой_mat0.frtmat.yml"));
	memory::TRefShared<SMaterial> first;
	{
		const SMaterialCallerScope caller(world.Content(FStringView("Моделі/Герой.gltf")), 0u);
		first = world.Library.LoadOrCreateMaterial(path, MakeDefault(0.3f));
		(void)world.Library.LoadOrCreateMaterial(path, MakeDefault(0.3f));
	}
	EXPECT_EQ(first->Roughness, 0.3f) << "the model's imported values render";
	EXPECT_EQ(CountLines(capture, "/Project/Моделі/Герой_mat0.frtmat.yml"), 1u) << "one line per path";
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		EXPECT_EQ(entry.Level, log::ELevel::Info) << entry.Line.CStr();
		EXPECT_FALSE(entry.Line.Contains("LOAD00")) << "no code: not a failure until M9a";
	}
	EXPECT_FALSE(std::filesystem::exists(path));
}

// Decision 48: an attach ends when its stage's bridge is uninstalled, whatever is installed later. A stage shut down
// without a detach puts its bridge back, and a later stage's bridge may be allocated at the freed address; a bridge that
// goes in over the attached one and comes out again leaves that same address installed, so this test makes the case
// without freeing anything. The façade is then detached: a new path gets a transient of its default and registers nothing
// with the bridge, and a path it handed out still gives that material. The next Attach loads assets again.
TEST(MaterialLibraryTest, AnAttachEndsWhenItsBridgeIsUninstalledEvenIfThatAddressIsInstalledAgain)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 та сама адреса");
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Цегла.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick));
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Мох.frt")), MaterialDocument("roughness: 0.6\n").View(), GuidMoss));
	ASSERT_TRUE(world.Start().IsEmpty());
	const std::filesystem::path brickPath = world.Content(FStringView("Цегла.frt"));
	const std::filesystem::path mossPath = world.Content(FStringView("Мох.frt"));
	memory::TRefShared<SMaterial> brick;
	{
		assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BuildWorld");
		brick = world.Library.LoadOrCreateMaterial(brickPath, MakeDefault(0.9f));
		ASSERT_TRUE(phase.End(30.0));
	}
	ASSERT_TRUE(brick);
	ASSERT_EQ(brick->Roughness, 0.25f) << "attached: loaded as an asset";

	assets::CMaterialBridge* const stageBridge = assets::GetInstalledMaterialBridge();
	{
		const assets::CScopedMaterialBridge over;
	}
	ASSERT_EQ(assets::GetInstalledMaterialBridge(), stageBridge) << "the attached address is installed again";

	test::CLogCapture capture;
	const memory::TRefShared<SMaterial> moss = world.Library.LoadOrCreateMaterial(mossPath, MakeDefault(0.4f));
	ASSERT_TRUE(moss);
	EXPECT_EQ(moss->Roughness, 0.4f) << "detached: a transient of the caller's default, not the document's 0.6";
	EXPECT_FALSE(world.Bridge().FindLive(IdOf(GuidMoss))) << "nothing registered with the bridge";
	EXPECT_EQ(world.Library.LoadOrCreateMaterial(brickPath, MakeDefault(0.1f)).GetRawIgnoringLifetime(), brick.GetRawIgnoringLifetime())
		<< "a path it handed out gives that material";
	EXPECT_EQ(CountLines(capture, "/Project/Мох.frt"), 0u) << "a detached library reports nothing";

	world.MaterialTestAccess().Attach(world.MakeAttach());
	assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BuildWorld");
	const memory::TRefShared<SMaterial> attachedMoss = world.Library.LoadOrCreateMaterial(mossPath, MakeDefault(0.4f));
	ASSERT_TRUE(phase.End(30.0));
	ASSERT_TRUE(attachedMoss);
	EXPECT_EQ(attachedMoss->Roughness, 0.6f) << "a new attach loads assets again";
	EXPECT_EQ(world.Bridge().FindLive(IdOf(GuidMoss)).GetRawIgnoringLifetime(), attachedMoss.GetRawIgnoringLifetime());
	EXPECT_NE(attachedMoss.GetRawIgnoringLifetime(), moss.GetRawIgnoringLifetime()) << "the transient never was the live object";
}

TEST(MaterialLibraryTest, AVersionOneStrayInAMigratedWritableProjectKeepsItsBytesAndTimeAndGivesTheDefaultWithLoad001Once)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 залишок");
	constexpr FStringLiteral stray = "version: 1\nroughness: 0.25\nmetallic: 1\n";
	const std::filesystem::path file = world.Content(FStringView("Матеріали/Камінь.frtmat.yml"));
	ASSERT_TRUE(WriteAsset(file, stray, GuidStone));
	// The project recorded documents.material (decision 20), with every step this engine has.
	std::vector<FString> applied = test::meta::GetCurrentMigrationNames();
	if (std::find(applied.begin(), applied.end(), FString("documents.material")) == applied.end())
	{
		applied.emplace_back("documents.material");
	}
	std::sort(applied.begin(), applied.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
	FString ledger;
	ASSERT_TRUE(assets::EmitMigrations(applied, ledger));
	ASSERT_TRUE(platform::WriteFileBytes(assets::GetMigrationsPath(world.ProjectDir), ledger.View().AsBytes()));
	std::error_code ec;
	std::filesystem::last_write_time(file, std::filesystem::last_write_time(file, ec) - std::chrono::hours(1), ec);
	const std::filesystem::file_time_type time = std::filesystem::last_write_time(file, ec);
	ASSERT_TRUE(world.Start().IsEmpty());
	ASSERT_NE(world.Stage->GetAssetRegistry(), nullptr);
	ASSERT_TRUE(world.Stage->GetAssetRegistry()->IsWriter()) << "a writable project: today's library would have rewritten the file";

	test::CLogCapture capture;
	assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BuildWorld");
	const memory::TRefShared<SMaterial> stone = world.Library.LoadOrCreateMaterial(file, MakeDefault(0.9f));
	ASSERT_TRUE(phase.End(30.0)) << "a failed load completes the phase";
	ASSERT_TRUE(stone);
	EXPECT_EQ(stone->Roughness, 0.9f) << "no build (Material.Legacy names none): the caller's default, not the file's 0.25";
	EXPECT_EQ(stone->Metallic, 0.5f);
	EXPECT_EQ(world.Library.LoadOrCreateMaterial(file, MakeDefault(0.9f)).GetRawIgnoringLifetime(), stone.GetRawIgnoringLifetime())
		<< "one object for the path";
	ASSERT_TRUE(world.WaitIdle());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "LOAD001 once, for both calls";
	EXPECT_EQ(CountLines(capture, "LOAD001 /Project/Матеріали/Камінь.frtmat.yml: its build failed: /Project/Матеріали/Камінь.frtmat.yml: "
		"its importer Material.Legacy names no build for it"), 1u) << "its subject the path, its reason the importer's";
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(file);
	ASSERT_TRUE(bytes.has_value());
	EXPECT_EQ(*bytes, std::vector<uint8>(stray.AsBytes().begin(), stray.AsBytes().end())) << "no upgrade-on-load write";
	EXPECT_EQ(std::filesystem::last_write_time(file, ec), time);

	// MIG002: the stray of a root that recorded documents.material.
	assets::CAssetRegistry& registry = *world.Stage->GetAssetRegistry();
	assets::SValidateOptions options;
	options.Mounts = &registry.GetMounts();
	options.Rules = &registry.GetRules();
	std::vector<SDiagnostic> problems;
	assets::RunValidation(*registry.Acquire(), options, problems);
	EXPECT_TRUE(std::any_of(problems.begin(), problems.end(), [] (const SDiagnostic& Problem)
	{
		return Problem.Code == assets::Mig002 && Problem.Subject == FStringView("/Project/Матеріали/Камінь.frtmat.yml");
	})) << "the stray is MIG002";
}

TEST(MaterialLibraryTest, TheBypassGivesTheLoadersValuesForEveryBlankMaterial)
{
	FRT_TEST_MEMORY_POOL();
	using namespace frt::test::material_goldens;
	const CScratchDir ddc("обхід DDC");
	const assets::CMountTable mounts = ResolveTemplateMounts("Blank");
	std::vector<SCommittedMaterial> materials;
	FString error;
	ASSERT_TRUE(FindCommittedMaterials(mounts, materials, error)) << error.CStr();
	ASSERT_FALSE(materials.empty());
	// Each material over the default its recorded use passed (Blank's uses have one per GUID), else SMaterial{}.
	const std::optional<FString> usesText = ReadGoldenText(GetMaterialUsesPath("Blank"));
	ASSERT_TRUE(usesText.has_value());
	std::vector<SMaterialUse> uses;
	ASSERT_TRUE(ReadMaterialUses(usesText->View(), uses, error)) << error.CStr();
	const auto defaultOf = [&] (const assets::SGuid& Guid)
	{
		const auto it = std::find_if(uses.begin(), uses.end(), [&] (const SMaterialUse& Use) { return Use.Guid == Guid; });
		return it != uses.end() ? MakeRecordedDefault(*it) : SMaterial {};
	};

	std::vector<SMaterial> loaded;
	for (const bool bBypass : { false, true })
	{
		CMaterialStage world(paths::GetEngineDir() / "Templates" / "Blank", mounts, ddc.Dir);
		CMaterialStage::SOptions options;
		options.bWriter = false;
		options.bBypassLoader = bBypass;
		ASSERT_TRUE(world.Start(options).IsEmpty());
		test::CLogCapture capture;
		assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BuildWorld");
		std::vector<memory::TRefShared<SMaterial>> live;
		for (const SCommittedMaterial& material : materials)
		{
			live.push_back(world.Library.LoadOrCreateMaterial(material.File, defaultOf(material.Guid)));
		}
		ASSERT_TRUE(phase.End(60.0));
		EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);
		if (bBypass)
		{
			EXPECT_EQ(world.Manager().GetStats().PublishedTotal, 0u) << "the bypass issues no request";
		}
		else
		{
			EXPECT_GE(world.Manager().GetStats().PublishedTotal, materials.size()) << "the loader published every material";
		}
		for (uint32 i = 0u; i < materials.size(); ++i)
		{
			// Positive evidence that the material was applied from its asset in this pass, not left at the caller's default.
			const assets::SMaterialBridgeEntry* entry = world.Bridge().GetEntry(assets::MakeAssetId64(assets::SAssetId { materials[i].Guid, 0u }));
			EXPECT_TRUE(entry != nullptr && entry->PresentMask != 0u && entry->TextureIds.size() == MaterialTextureCount)
				<< materials[i].MountPath.CStr() << (bBypass ? ": the bypass" : ": the loader") << " applied no asset value";
			SMaterial fields = *live[i];
			ASSERT_TRUE(ToMountTextures(fields, mounts, error)) << error.CStr();
			if (!bBypass)
			{
				loaded.push_back(std::move(fields));
				continue;
			}
			const std::optional<FString> diff = DiffMaterialFields(fields, loaded[i]);
			EXPECT_FALSE(diff.has_value()) << materials[i].MountPath.CStr() << ": " << (diff ? diff->CStr() : "");
		}
	}
	EXPECT_EQ(loaded.size(), materials.size());
}

// Decision 36 under the bypass: a value the DDC does not hold where the build service published it - here a later stage
// over the same project, whose BuildState says the material is built, with the DDC's records deleted meanwhile, as when a
// BuildState names another DDC's records - is a miss the service rebuilds (ReportReadFailure), not a LOAD001: the material
// still gets its asset's values.
TEST(MaterialLibraryTest, TheBypassRebuildsAValueItsDdcDoesNotHoldInsteadOfFailingTheLoad)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 промах");
	ASSERT_TRUE(WriteAsset(world.Content("Brick.frt"), MaterialDocument("roughness: 0.3\n").View(), GuidBrick));
	CMaterialStage::SOptions options;
	options.bBypassLoader = true;
	ASSERT_TRUE(world.Start(options).IsEmpty());
	ASSERT_EQ(world.Library.LoadOrCreateMaterial(world.Content("Brick.frt"), SMaterial {})->Roughness, 0.3f) << "built into the DDC";
	world.Stop();
	// Every record and value of the DDC gone; the project's BuildState still says the material is built.
	std::error_code ec;
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(world.Ddc.GetRoot(), ec))
	{
		std::filesystem::remove_all(entry.path(), ec);
	}
	ASSERT_TRUE(world.Start(options).IsEmpty());
	test::CLogCapture capture;
	const memory::TRefShared<SMaterial> again = world.Library.LoadOrCreateMaterial(world.Content("Brick.frt"), SMaterial {});
	EXPECT_EQ(again->Roughness, 0.3f) << "the asset's value, built again";
	EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);
	EXPECT_GE(world.Stage->GetBuildService()->GetCounters().Misses, 1u) << "the miss was reported to the build service";
}

TEST(MaterialLibraryTest, ABaseChainLoadsUnderTheBypass)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 база");
	ASSERT_TRUE(WriteAsset(world.Content("A.frt"), MaterialDocument("metallic: 0.75\nroughness: 0.3\n").View(), GuidBrick));
	const FString b = FString::Format("base: {{ $asset: {}, path: /Project/A.frt }}\nroughness: 0.5\n", FStringView(GuidBrick));
	ASSERT_TRUE(WriteAsset(world.Content("B.frt"), MaterialDocument(b.View()).View(), GuidMoss));
	const FString c = FString::Format("base: {{ $asset: {}, path: /Project/B.frt }}\nspecular: {{ ior: 1.33 }}\n", FStringView(GuidMoss));
	ASSERT_TRUE(WriteAsset(world.Content("C.frt"), MaterialDocument(c.View()).View(), GuidStone));
	CMaterialStage::SOptions options;
	options.bBypassLoader = true;
	ASSERT_TRUE(world.Start(options).IsEmpty());

	test::CLogCapture capture;
	const memory::TRefShared<SMaterial> material = world.Library.LoadOrCreateMaterial(world.Content("C.frt"), SMaterial {});
	EXPECT_EQ(material->Ior, 1.33f) << "C's own key";
	EXPECT_EQ(material->Roughness, 0.5f) << "B's, through C's base";
	EXPECT_EQ(material->Metallic, 0.75f) << "A's, through B's base";
	EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);
	EXPECT_EQ(world.Manager().GetStats().PublishedTotal, 0u) << "no request: the build service and the DDC's value";
	EXPECT_EQ(world.Bridge().FindLive(IdOf(GuidStone)).GetRawIgnoringLifetime(), material.GetRawIgnoringLifetime());
}
#endif
