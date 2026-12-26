// Materials loaded as a game loads them (AssetManager-Design §8.11, §14.1): asked for by path with a world's assets, or by an
// explicit LoadNow. Invariants:
// - inside a loading phase the request returns at once with a handle that is not Ready yet, and the phase's end completes
//   the material; outside one LoadNow waits for the load, counted as a synchronous load (LOAD002 under
//   SyncLoadPolicy=Fail); TryGet gives a resident material's slot with no wait and no count; what the document does not
//   decide is SMaterial{}'s;
// - every spelling of one material - its path, a former path (FormerPaths), another case - is one GUID and one slot, and a
//   path whose file name holds a '#' names that file; a
//   model's material document moved to another folder loads through the model's former spelling, its undecided textures
//   null;
// - a path that resolves to nothing gives an empty pointer and one LOAD001 for each LoadNow of it, and writes nothing: the
//   project's files are unchanged;
// - nothing at run time reads or rewrites a legacy material: a version-1 key:value .frtmat.yml left in a project that
//   recorded documents.material (a MIG002 stray, in a writable project) has no build, so its load gives the Failed
//   placeholder with one LOAD001, and the file keeps its bytes and its write time.
// Scratch projects live under non-ASCII paths with their own DDCs. Every wait the test starts is bounded; LoadNow's own is
// not. Every case drops its handles before its stage stops. The dev pipeline (the registry and the build service) builds
// the materials, so Release skips them.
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
#include "Assets/AssetRefConst.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/MaterialType.h"
#include "Containers/String.h"
#include "Graphics/Render/Material.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

#if FRT_WITH_DEV_TOOLS
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/RegistryView.h"
#endif

using namespace frt;
using namespace frt::graphics;


#if FRT_WITH_DEV_TOOLS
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
			files.emplace(
				FString::FromPath(it->path().lexically_relative(Root), EPathStyle::Generic),
				bytes ? std::move(*bytes) : std::vector<uint8>());
		}
	}
	return files;
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Text)
{
	return static_cast<uint32>(std::count_if(
		Capture.GetEntries().begin(), Capture.GetEntries().end(),
		[&] (const test::CLogCapture::SEntry& Entry) { return Entry.Line.Contains(Text); }));
}

using test::material_stage::CMaterialStage;
using test::material_stage::IdOf;
using test::material_stage::MaterialDocument;
using test::material_stage::WriteAsset;

constexpr FStringLiteral GuidBrick = "b17a0c3e5d6f4a1b8c9d0e1f2a3b4c01";
constexpr FStringLiteral GuidMoss = "b17a0c3e5d6f4a1b8c9d0e1f2a3b4c02";
constexpr FStringLiteral GuidStone = "b17a0c3e5d6f4a1b8c9d0e1f2a3b4c03";
constexpr FStringLiteral GuidTexture = "b17a0c3e5d6f4a1b8c9d0e1f2a3b4c04";
}


TEST(MaterialLoadTest, InsideALoadingPhaseTheRequestReturnsAtOnceAndThePhasesEndCompletesTheMaterial)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Матеріал 材质 фаза");
	ASSERT_TRUE(WriteAsset(
		world.Content(FStringView("Матеріали/Цегла.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick));
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::CStreamableManager& manager = world.Manager();
	const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;

	assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("BuildWorld");
	assets::TAssetPtr<SMaterial> brick = world.Request<SMaterial>("Матеріали/Цегла.frt");
	ASSERT_TRUE(brick.IsValid()) << "the material's slot, at once";
	EXPECT_FALSE(brick.IsReady()) << "until the phase's end it loads";
	ASSERT_TRUE(phase.End(30.0));
	ASSERT_TRUE(brick.IsReady()) << "the phase's end completed it";
	EXPECT_EQ(brick->Roughness, 0.25f);
	EXPECT_EQ(brick->Metallic, SMaterial {}.Metallic) << "what the document does not decide is SMaterial{}'s";
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore) << "no synchronous load";
	EXPECT_EQ(brick.GetSlot(), CMaterialStage::SlotOf(IdOf(GuidBrick))) << "the material's own slot";
	brick.Reset();
}

TEST(MaterialLoadTest, OutsideAPhaseLoadNowWaitsAndCountsASyncLoadWhichIsLoad002UnderTheFailPolicy)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Матеріал 材质 синхронно");
	ASSERT_TRUE(
		WriteAsset(world.Content(FStringView("Цегла.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick));
	world.Config.SetOverride("Assets", "SyncLoadPolicy", "Fail");
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::CStreamableManager& manager = world.Manager();
	const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;

	test::CLogCapture capture;
	assets::TAssetPtr<SMaterial> brick = world.Assets().LoadNow<SMaterial>("/Project/Цегла.frt");
	ASSERT_TRUE(brick.IsReady());
	EXPECT_EQ(brick->Roughness, 0.25f) << "waited for its load";
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u) << "counted as a synchronous load";
	EXPECT_EQ(CountLines(capture, "LOAD002"), 1u) << "LOAD002 under [Assets] SyncLoadPolicy=Fail";
	// Resident now: what a game that must not wait asks with.
	const assets::TAssetPtr<SMaterial> again = world.Assets().TryGet<SMaterial>(FRT_ASSET("/Project/Цегла.frt"));
	EXPECT_EQ(again.GetSlot(), brick.GetSlot());
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u);
	EXPECT_EQ(CountLines(capture, "LOAD002"), 1u);
	brick.Reset();
}

TEST(MaterialLoadTest, EverySpellingOfOneMaterialIsOneSlot)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Матеріал 材质 написання");
	ASSERT_TRUE(WriteAsset(
		world.Content(FStringView("Матеріали/Brick.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick,
		{ FString("/Project/Old/Brick.frtmat.yml"), FString("/Project/Older/Brick.frtmat.yml") }));
	ASSERT_TRUE(WriteAsset(
		world.Content(FStringView("Матеріали/Камінь#1.frt")), MaterialDocument("roughness: 0.75\n").View(), GuidStone));
	ASSERT_TRUE(world.Start().IsEmpty());

	test::CLogCapture capture;
	std::vector<assets::TAssetPtr<SMaterial>> spellings;
	assets::TAssetPtr<SMaterial> stone;
	{
		assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BuildWorld");
		for (const FStringView spelling : {
			FStringView("Матеріали/Brick.frt"), FStringView("Older/Brick.frtmat.yml"),
			FStringView("Old/Brick.frtmat.yml"), FStringView("Матеріали/BRICK.FRT")
		})
		{
			spellings.push_back(world.Request<SMaterial>(spelling));
			ASSERT_TRUE(spellings.back().IsValid()) << FString(spelling).CStr();
		}
		stone = world.Request<SMaterial>("Матеріали/Камінь#1.frt");
		ASSERT_TRUE(phase.End(30.0));
	}
	EXPECT_EQ(stone.GetSlot(), CMaterialStage::SlotOf(IdOf(GuidStone)))
		<< "a '#' in a file's name begins no sub-asset label";
	EXPECT_TRUE(stone.IsReady());
	const assets::TAssetPtr<SMaterial>& current = spellings[0];
	ASSERT_TRUE(current.IsReady());
	for (const assets::TAssetPtr<SMaterial>& spelling : spellings)
	{
		EXPECT_EQ(spelling.GetSlot(), current.GetSlot()) << "a former path, another case: the same GUID, the same slot";
	}
	EXPECT_EQ(current->Roughness, 0.25f);
	EXPECT_EQ(current->Name, "Brick") << "named after the material's current file";
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
	spellings.clear();
	stone.Reset();
}

// A model's material documents: one stays beside the model, the other was moved to another folder (its FormerPaths keep the
// model's spelling); neither decides the normal texture. Both load through the model's spelling, and the undecided normal
// texture is null in both, whatever image lies beside the model.
TEST(MaterialLoadTest, AMovedModelMaterialDocumentLoadsThroughItsFormerSpellingAndItsUndecidedTextureStaysNull)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Матеріал 材质 переміщений");
	const std::filesystem::path normal = world.Content(FStringView("Моделі/Качка/Качка нормаль.png"));
	ASSERT_TRUE(WriteAsset(normal, test::material_stage::TinyPng, GuidTexture));
	ASSERT_TRUE(WriteAsset(
		world.Content(FStringView("Моделі/Качка/Качка_mat0.frt")), MaterialDocument("roughness: 0.25\n").View(),
		GuidBrick, { FString("/Project/Моделі/Качка/Качка_mat0.frtmat.yml") }));
	ASSERT_TRUE(WriteAsset(
		world.Content(FStringView("Матеріали/Качка_mat1.frt")), MaterialDocument("roughness: 0.75\n").View(), GuidMoss,
		{ FString("/Project/Моделі/Качка/Качка_mat1.frtmat.yml") }));
	ASSERT_TRUE(world.Start().IsEmpty());

	assets::TAssetPtr<SMaterial> unmoved;
	assets::TAssetPtr<SMaterial> moved;
	{
		assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BuildWorld");
		unmoved = world.Request<SMaterial>("Моделі/Качка/Качка_mat0.frtmat.yml");
		moved = world.Request<SMaterial>("Моделі/Качка/Качка_mat1.frtmat.yml");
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

TEST(MaterialLoadTest, AMissingMaterialGivesAnEmptyPointerWithLoad001AndWritesNothing)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Матеріал 材质 відсутній");
	ASSERT_TRUE(
		WriteAsset(world.Content(FStringView("Цегла.frt")), MaterialDocument("roughness: 0.25\n").View(), GuidBrick));
	ASSERT_TRUE(world.Start().IsEmpty());
	ASSERT_TRUE(world.WaitIdle());
	const std::map<FString, std::vector<uint8>> before = SnapshotFiles(world.ProjectDir / "Content");

	test::CLogCapture capture;
	EXPECT_FALSE(world.Assets().Resolve("/Project/Матеріали/Немає.frt").has_value());
	EXPECT_FALSE(world.Assets().LoadNow<SMaterial>("/Project/Матеріали/Немає.frt").IsValid());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	EXPECT_EQ(CountLines(capture, "the path /Project/Матеріали/Немає.frt names no asset the catalog holds"), 1u)
		<< "its subject the path";
	EXPECT_TRUE(world.WaitIdle());
	EXPECT_EQ(SnapshotFiles(world.ProjectDir / "Content"), before) << "a missing material is never created";
}

TEST(
	MaterialLoadTest,
	AVersionOneStrayInAMigratedWritableProjectKeepsItsBytesAndTimeAndGivesTheFailedPlaceholderWithLoad001Once)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Матеріал 材质 залишок");
	constexpr FStringLiteral stray = "version: 1\nroughness: 0.25\nmetallic: 1\n";
	const std::filesystem::path file = world.Content(FStringView("Матеріали/Камінь.frtmat.yml"));
	ASSERT_TRUE(WriteAsset(file, stray, GuidStone));
	// The project recorded documents.material, with every step this engine has.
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
	ASSERT_TRUE(world.Stage->GetAssetRegistry()->IsWriter()) << "a writable project, whose files could be rewritten";

	test::CLogCapture capture;
	assets::TAssetPtr<SMaterial> stone;
	{
		assets::SLoadingPhaseScope phase = world.Manager().BeginLoadingPhase("BuildWorld");
		stone = world.Request<SMaterial>("Матеріали/Камінь.frtmat.yml");
		ASSERT_TRUE(phase.End(30.0)) << "a failed load completes the phase";
	}
	ASSERT_TRUE(stone.IsValid());
	EXPECT_TRUE(stone.HasFailed()) << "no build (Material.Legacy names none)";
	const void* const placeholder = assets::GetMaterialAssetType().GetPlaceholder(
		assets::EPlaceholder::Failed, reflect::core_types::Get().Material, reflect::InvalidTypeId);
	EXPECT_EQ(static_cast<const void*>(stone.Get()), placeholder) << "the Failed placeholder, not the file's 0.25";
	EXPECT_EQ(world.Request<SMaterial>("Матеріали/Камінь.frtmat.yml").GetSlot(), stone.GetSlot())
		<< "one slot for the path";
	ASSERT_TRUE(world.WaitIdle());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "LOAD001 once, for both requests";
	EXPECT_EQ(
		CountLines(
			capture,
			"/Project/Матеріали/Камінь.frtmat.yml: its build failed: /Project/Матеріали/Камінь.frtmat.yml: "
			"its importer Material.Legacy names no build for it"),
		1u)
		<< "its subject the path, its reason the importer's";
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
