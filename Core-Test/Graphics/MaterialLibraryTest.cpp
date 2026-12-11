// The material façade (Graphics/Render/MaterialLibrary.h; AssetManager-Design §14.1, §8.11; M7 decisions 5-9, 25, 48;
// M9a decisions 5, 35; pieces R7a, then R9b), attached to a stage as CEngine attaches it, or detached. Invariants:
// - the façade hands out the material's slot (decision 35): inside a loading phase LoadOrCreateMaterial returns at once
//   with a handle that is not Ready yet, and the phase's end completes the material; outside one it waits for that load,
//   counted as a synchronous load (LOAD002 under SyncLoadPolicy=Fail); a material resident already is that slot, with no
//   wait and no count;
// - the caller's default is no longer applied (decision 5): what the document does not decide is SMaterial{}'s, and a
//   default that differs from SMaterial{} is one MIG002 per (path, default), naming the fields to write into the document;
// - every spelling of one material - its path, a former path (FormerPaths), another case - is one GUID and one slot, and
//   a spelling that is not the file's current one is a REF006 notice, once, at Verbose; a model's material document moved
//   to another folder loads through the model's former spelling, its undecided textures null (no default string resolves
//   any more);
// - a path that resolves to nothing never writes: every caller gets LOAD001 once and a transient built from its default's
//   factors (shared by repeated calls) and its textures, each texture id the catalog knows kept (claimed as the default's
//   was; an id no record holds is dropped); the project's files are unchanged; ReleaseRequests drops the façade's requests
//   and transients, so the slots only it held go;
// - a detached library hands out null handles and reads, writes and reports nothing; every Attach starts the façade over
//   (its transients and the lines it logged dropped);
// - nothing at run time reads or rewrites a legacy material (decisions 15, 20; piece C7d): a version-1 key:value
//   .frtmat.yml left in a project that recorded documents.material (a MIG002 stray, in a writable project) has no build,
//   so its load gives the Failed placeholder with one LOAD001, and the file keeps its bytes and its write time.
// Scratch projects live under non-ASCII paths with their own DDCs. Every wait the test starts is bounded; the façade's
// internal LoadNowSlot is not (M7 report, "Known limits", D3: the façades go in M10). Every case drops its handles before
// its stage stops. The detached case runs in every configuration; the rest needs the dev pipeline (the registry and the
// build service), so Release skips it.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <system_error>
#include <vector>

#include "Graphics/MaterialStageWorld.h"
#include "Log/Log.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/MaterialType.h"
#include "Containers/String.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Reflect/TypeRegistry.h"

#if FRT_WITH_DEV_TOOLS
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/RegistryView.h"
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


TEST(MaterialLibraryTest, ADetachedLibraryHandsOutNullHandlesAndTouchesNoFile)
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
	const assets::TAssetPtr<SMaterial> brick = library.LoadOrCreateMaterial(legacy, MakeDefault(0.9f));
	const assets::TAssetPtr<SMaterial> missing = library.LoadOrCreateMaterial(scratch.Dir / "Missing.frtmat.yml", MakeDefault(0.4f));
	EXPECT_FALSE(brick.IsValid()) << "detached: no handle (decision 35), the file not read";
	EXPECT_FALSE(missing.IsValid());
	EXPECT_EQ(SnapshotFiles(scratch.Dir), before) << "nothing created, nothing rewritten";
	EXPECT_EQ(std::filesystem::last_write_time(legacy, ec), time);
	EXPECT_TRUE(capture.GetEntries().empty()) << "a detached library reports nothing";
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

	test::CLogCapture capture;
	assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("BuildWorld");
	assets::TAssetPtr<SMaterial> brick = world.Library.LoadOrCreateMaterial(world.Content(FStringView("Матеріали/Цегла.frt")), MakeDefault(0.9f));
	ASSERT_TRUE(brick.IsValid()) << "the material's slot, at once";
	EXPECT_FALSE(brick.IsReady()) << "until the phase's end it loads";
	ASSERT_TRUE(phase.End(30.0));
	ASSERT_TRUE(brick.IsReady()) << "the phase's end completed it";
	EXPECT_EQ(brick->Roughness, 0.25f);
	EXPECT_EQ(brick->Metallic, SMaterial {}.Metallic) << "what the document does not decide is SMaterial{}'s (decision 5)";
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore) << "no synchronous load";
	EXPECT_EQ(brick.GetSlot(), CMaterialStage::SlotOf(IdOf(GuidBrick))) << "the material's own slot";
	EXPECT_EQ(CountLines(capture, "MIG002"), 1u) << "the caller default that differs from SMaterial{} is reported";
	EXPECT_EQ(CountLines(capture, "write metallic: 0.5"), 1u) << "naming what to write into the document";
	brick.Reset();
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
	assets::TAssetPtr<SMaterial> brick = world.Library.LoadOrCreateMaterial(world.Content(FStringView("Цегла.frt")), SMaterial {});
	ASSERT_TRUE(brick.IsReady());
	EXPECT_EQ(brick->Roughness, 0.25f) << "waited for its load";
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u) << "counted as a synchronous load";
	EXPECT_EQ(CountLines(capture, "LOAD002"), 1u) << "LOAD002 under [Assets] SyncLoadPolicy=Fail";
	// A resident material waits for nothing.
	const assets::TAssetPtr<SMaterial> again = world.Library.LoadOrCreateMaterial(world.Content(FStringView("Цегла.frt")), SMaterial {});
	EXPECT_EQ(again.GetSlot(), brick.GetSlot());
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u);
	EXPECT_EQ(CountLines(capture, "MIG002"), 0u) << "SMaterial{} as the default reports nothing";
	brick.Reset();
}

TEST(MaterialLibraryTest, EverySpellingOfOneMaterialIsOneSlotAndAFormerOneIsARef006NoticeOnce)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 написання");
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Матеріали/Brick.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick,
		{ FString("/Project/Old/Brick.frtmat.yml"), FString("/Project/Older/Brick.frtmat.yml") }));
	ASSERT_TRUE(world.Start().IsEmpty());

	test::CLogCapture capture;
	std::vector<assets::TAssetPtr<SMaterial>> spellings;
	{
		assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BuildWorld");
		spellings.push_back(world.Library.LoadOrCreateMaterial(world.Content(FStringView("Матеріали/Brick.frt")), SMaterial {}));
		// At the runtime log's level (Info) a former spelling writes nothing; at Verbose it is the one REF006 notice.
		spellings.push_back(world.Library.LoadOrCreateMaterial(world.Content("Older/Brick.frtmat.yml"), SMaterial {}));
		EXPECT_EQ(CountLines(capture, "REF006"), 0u) << "the runtime log stays quiet";
		ASSERT_TRUE(log::SetMinLevel(log::Assets, log::ELevel::Verbose));
		spellings.push_back(world.Library.LoadOrCreateMaterial(world.Content("Old/Brick.frtmat.yml"), SMaterial {}));
		spellings.push_back(world.Library.LoadOrCreateMaterial(world.Content("Old/Brick.frtmat.yml"), SMaterial {}));
		spellings.push_back(world.Library.LoadOrCreateMaterial(world.Content(FStringView("Матеріали/BRICK.FRT")), SMaterial {}));
		log::ResetMinLevel(log::Assets);
		ASSERT_TRUE(phase.End(30.0));
	}
	const assets::TAssetPtr<SMaterial>& current = spellings[0];
	ASSERT_TRUE(current.IsReady());
	for (const assets::TAssetPtr<SMaterial>& spelling : spellings)
	{
		EXPECT_EQ(spelling.GetSlot(), current.GetSlot()) << "a former path, another case: the same GUID, the same slot";
	}
	EXPECT_EQ(current->Roughness, 0.25f);
	EXPECT_EQ(current->Name, "Brick") << "named after the material's current file";
	EXPECT_EQ(CountLines(capture, "REF006 '/Project/Old/Brick.frtmat.yml'"), 1u) << "the former spelling noted once";
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		if (entry.Line.Contains("REF006"))
		{
			EXPECT_EQ(entry.Level, log::ELevel::Verbose) << "a notice for Verbose only";
		}
	}
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
	spellings.clear();
}

// Decisions 5 and 7 for a model's material documents (M7's F5 case, after the defaults went): one stays beside the model,
// the other was moved to another folder (its FormerPaths keep the model's spelling); neither decides the normal texture.
// Both load through the model's spelling, and the undecided normal texture is null in both - no caller default string
// resolves any more (decision 4: a material names its textures by id) - so a package and a dev host agree.
TEST(MaterialLibraryTest, AMovedModelMaterialDocumentLoadsThroughItsFormerSpellingAndItsUndecidedTextureStaysNull)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 переміщений");
	const std::filesystem::path normal = world.Content(FStringView("Моделі/Качка/Качка нормаль.png"));
	ASSERT_TRUE(WriteAsset(normal, test::material_stage::TinyPng, GuidTexture));
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Моделі/Качка/Качка_mat0.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick,
		{ FString("/Project/Моделі/Качка/Качка_mat0.frtmat.yml") }));
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Матеріали/Качка_mat1.frt")), MaterialDocument("roughness: 0.75\n").View(), GuidMoss,
		{ FString("/Project/Моделі/Качка/Качка_mat1.frtmat.yml") }));
	ASSERT_TRUE(world.Start().IsEmpty());

	const std::filesystem::path unmovedRequest = world.Content(FStringView("Моделі/Качка/Качка_mat0.frtmat.yml"));
	const std::filesystem::path movedRequest = world.Content(FStringView("Моделі/Качка/Качка_mat1.frtmat.yml"));
	assets::TAssetPtr<SMaterial> unmoved;
	assets::TAssetPtr<SMaterial> moved;
	{
		assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BuildWorld");
		unmoved = world.Library.LoadOrCreateMaterial(unmovedRequest, SMaterial {});
		moved = world.Library.LoadOrCreateMaterial(movedRequest, SMaterial {});
		ASSERT_TRUE(phase.End(30.0));
	}
	ASSERT_TRUE(unmoved.IsReady() && moved.IsReady());
	EXPECT_EQ(unmoved->Roughness, 0.25f) << "loaded from its document";
	EXPECT_EQ(moved->Roughness, 0.75f) << "the moved document, found through its FormerPaths";
	EXPECT_EQ(moved.GetSlot(), CMaterialStage::SlotOf(IdOf(GuidMoss)));
	EXPECT_EQ(moved->Name, "Качка_mat1") << "named after its current file";
	EXPECT_TRUE(unmoved->NormalTexture.IsNull()) << "undecided: no texture, wherever the document lives";
	EXPECT_TRUE(moved->NormalTexture.IsNull());
	unmoved.Reset();
	moved.Reset();
}

TEST(MaterialLibraryTest, AMissingMaterialLogsLoad001OnceGivesATransientOfTheDefaultsFactorsAndWritesNothing)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 відсутній");
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Цегла.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick));
	ASSERT_TRUE(world.Start().IsEmpty());
	ASSERT_TRUE(world.WaitIdle());
	const std::map<FString, std::vector<uint8>> before = SnapshotFiles(world.ProjectDir / "Content");

	test::CLogCapture capture;
	const std::filesystem::path path = world.Content(FStringView("Матеріали/Немає.frtmat.yml"));
	assets::TAssetPtr<SMaterial> first = world.Library.LoadOrCreateMaterial(path, MakeDefault(0.4f));
	assets::TAssetPtr<SMaterial> again = world.Library.LoadOrCreateMaterial(path, MakeDefault(0.7f));
	ASSERT_TRUE(first.IsReady() && again.IsReady());
	EXPECT_EQ(again.GetSlot(), first.GetSlot()) << "the transient is cached under its path";
	EXPECT_EQ(first->Roughness, 0.4f) << "built from the caller's default's factors";
	EXPECT_EQ(first->Metallic, 0.5f);
	EXPECT_TRUE(first->BaseColorTexture.IsNull()) << "a transient names no texture";
	EXPECT_EQ(CountLines(capture, "LOAD001 /Project/Матеріали/Немає.frtmat.yml: no asset has this path"), 1u) << "LOAD001 once, its subject the path";
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	EXPECT_TRUE(world.WaitIdle());
	EXPECT_EQ(SnapshotFiles(world.ProjectDir / "Content"), before) << "a missing material is never created";
	EXPECT_FALSE(std::filesystem::exists(path));
	first.Reset();
	again.Reset();
}

// Decision 5's "a missing material renders the default", its textures included: the transient keeps each texture id the
// catalog names (an import of its own table, which the material type's Finalize resolves as a cooked document's), so its base
// colour texture is the default's and UseBaseColorTexture follows the record; an id no record holds is dropped. Seen failing
// before the fix: the transient's every texture was null.
TEST(MaterialLibraryTest, AMissingMaterialsTransientKeepsEachTextureOfTheDefaultTheCatalogKnows)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 текстури");
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Текстури/Основа.png")), test::material_stage::TinyPng, GuidTexture));
	ASSERT_TRUE(world.Start().IsEmpty());
	ASSERT_TRUE(world.WaitIdle());
	SMaterial fallback = MakeDefault(0.4f);
	fallback.BaseColorTexture.Id = IdOf(GuidTexture);
	fallback.NormalTexture.Id = IdOf(GuidTexture);
	fallback.EmissiveTexture.Id = assets::SAssetId64 { 0x5eed5eed5eed5eedull };   // no record holds it
	assets::TAssetPtr<SMaterial> transient = world.Library.LoadOrCreateMaterial(world.Content(FStringView("Немає.frt")), fallback);
	ASSERT_TRUE(transient.IsReady());
	EXPECT_EQ(transient->Roughness, 0.4f);
	EXPECT_EQ(transient->BaseColorTexture.Id, IdOf(GuidTexture)) << "the default's base colour texture";
	EXPECT_EQ(transient->NormalTexture.Id, IdOf(GuidTexture)) << "one import serves both slots";
	EXPECT_TRUE(transient->Flags.HasFlag(EMaterialFlags::UseBaseColorTexture)) << "the base colour id has a record";
	EXPECT_TRUE(transient->EmissiveTexture.IsNull()) << "an id no record holds has no import to give";
	EXPECT_TRUE(transient->MetallicRoughnessTexture.IsNull());
	transient.Reset();
}

// Decision 35 at the exit (CEngine::UnloadGameModuleForExit): the façade holds the requests of a phase until they complete
// and the transients it handed out; ReleaseRequests drops both, so a slot nothing else holds goes - the exit's leak report
// then names none of the façade's.
TEST(MaterialLibraryTest, ReleaseRequestsDropsTheFacadesTransientsAndRequestsSoTheSlotsOnlyItHeldGo)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 звільнення");
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::HAsset slot;
	{
		const assets::TAssetPtr<SMaterial> transient = world.Library.LoadOrCreateMaterial(world.Content(FStringView("Немає.frt")), MakeDefault(0.4f));
		ASSERT_TRUE(transient.IsReady());
		slot = transient.GetSlot();
	}
	world.Frame();
	EXPECT_TRUE(assets::CSlotTable::GetCurrent()->IsLive(slot)) << "the façade still holds its transient";
	world.MaterialTestAccess().ReleaseRequests();
	EXPECT_TRUE(world.FramesUntil([&] { return !assets::CSlotTable::GetCurrent()->IsLive(slot); })) << "released, the transient goes";
}

// Decision 48: every Attach starts the façade over - its transients dropped and the lines it logged forgotten - and writes
// nothing to the stage; a path missing before is reported again, with a new transient: the façade's memo no longer holds
// the first, so once its caller dropped it too it is doomed, and the registration again takes its identity over in a slot
// of its own (M9b decision 19; a memo kept would hand back the first's slot). Another missing path with the same default
// shares that transient while it is held (decision 19: RegisterTransient dedupes the façade's defaults across paths).
TEST(MaterialLibraryTest, EveryAttachStartsTheFacadeOverItsTransientsAndLinesDropped)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Фасад 外观 повторне");
	ASSERT_TRUE(WriteAsset(world.Content(FStringView("Мох.frt")), MaterialDocument("roughness: 0.6\n").View(), GuidMoss));
	ASSERT_TRUE(world.Start().IsEmpty());
	const std::filesystem::path missing = world.Content(FStringView("Немає.frt"));
	test::CLogCapture capture;
	assets::TAssetPtr<SMaterial> first = world.Library.LoadOrCreateMaterial(missing, MakeDefault(0.4f));
	ASSERT_TRUE(first.IsReady());
	(void)world.Library.LoadOrCreateMaterial(missing, MakeDefault(0.4f));
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	const assets::HAsset firstSlot = first.GetSlot();
	first.Reset();   // the façade's memo is the only holder left

	world.MaterialTestAccess().Attach(world.MakeAttach());
	assets::TAssetPtr<SMaterial> second = world.Library.LoadOrCreateMaterial(missing, MakeDefault(0.4f));
	ASSERT_TRUE(second.IsReady());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 2u) << "reported again after the attach";
	EXPECT_NE(second.GetSlot(), firstSlot) << "a transient of its own: the attach dropped the façade's memo of the first";
	assets::TAssetPtr<SMaterial> elsewhere = world.Library.LoadOrCreateMaterial(world.Content(FStringView("Інше.frt")), MakeDefault(0.4f));
	ASSERT_TRUE(elsewhere.IsReady());
	EXPECT_EQ(elsewhere.GetSlot(), second.GetSlot()) << "another path's identical default, shared while held (M9b decision 19)";
	assets::TAssetPtr<SMaterial> moss = world.Library.LoadOrCreateMaterial(world.Content(FStringView("Мох.frt")), SMaterial {});
	ASSERT_TRUE(moss.IsReady());
	EXPECT_EQ(moss->Roughness, 0.6f) << "the new attach loads assets";
	second.Reset();
	elsewhere.Reset();
	moss.Reset();
}

TEST(MaterialLibraryTest, AVersionOneStrayInAMigratedWritableProjectKeepsItsBytesAndTimeAndGivesTheFailedPlaceholderWithLoad001Once)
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
	assets::TAssetPtr<SMaterial> stone;
	{
		assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BuildWorld");
		stone = world.Library.LoadOrCreateMaterial(file, SMaterial {});
		ASSERT_TRUE(phase.End(30.0)) << "a failed load completes the phase";
	}
	ASSERT_TRUE(stone.IsValid());
	EXPECT_TRUE(stone.HasFailed()) << "no build (Material.Legacy names none)";
	const void* const placeholder = assets::GetMaterialAssetType().GetPlaceholder(assets::EPlaceholder::Failed, reflect::core_types::Get().Material,
		reflect::InvalidTypeId);
	EXPECT_EQ(static_cast<const void*>(stone.Get()), placeholder) << "the Failed placeholder, not the file's 0.25";
	EXPECT_EQ(world.Library.LoadOrCreateMaterial(file, SMaterial {}).GetSlot(), stone.GetSlot()) << "one slot for the path";
	ASSERT_TRUE(world.WaitIdle());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "LOAD001 once, for both calls";
	EXPECT_EQ(CountLines(capture, "/Project/Матеріали/Камінь.frtmat.yml: its build failed: /Project/Матеріали/Камінь.frtmat.yml: "
		"its importer Material.Legacy names no build for it"), 1u) << "its subject the path, its reason the importer's";
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(file);
	ASSERT_TRUE(bytes.has_value());
	EXPECT_EQ(*bytes, std::vector<uint8>(stray.AsBytes().begin(), stray.AsBytes().end())) << "no upgrade-on-load write";
	EXPECT_EQ(std::filesystem::last_write_time(file, ec), time);
	stone.Reset();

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
#endif
