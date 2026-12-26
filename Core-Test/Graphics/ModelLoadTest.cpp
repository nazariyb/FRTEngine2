// Models loaded as a game loads them (AssetManager-Design §14.7): asked for with a world's assets, or by an explicit LoadNow.
// Invariants, over a dev stage (CMaterialStage, MaterialStageWorld.h) of a scratch project holding Demo's Duck folder:
// - inside a loading phase, a request for the Duck gives the model's slot at once and it is Ready when the phase ends, with
//   no synchronous load: the slot TryGet<SRenderModel>(FRT_ASSET(<Duck GUID>, <path>)) gives, its payload naming the Duck's
//   mesh (its vertex and index counts the golden's) and its two materials;
// - outside a phase LoadNow returns it Ready and counts one synchronous load (LOAD002 once under SyncLoadPolicy=Fail);
//   TryGet gives the resident model with no wait and no count;
// - a path that names nothing gives an empty pointer and a LOAD001 naming it; a path to an asset of another type gives an
//   empty pointer and one LOAD001 naming both types (a Debug build asserts there);
// - over a loose cook with the .gltf absent (every configuration, Release included: the cooked writers are Core's), the path
//   resolves through the cook's PATHS: in a loading phase the model is Ready when the phase ends - its mesh and its material
//   the cooked ones its hard dependencies pinned - and the slot its FRT_ASSET constant gives; outside a phase LoadNow returns
//   it Ready with one synchronous load; a path that names nothing gives an empty pointer and a LOAD003;
//   a Cached model whose mesh was evicted meanwhile (its pool's eviction walk) is not handed out as it is: LoadNow is one
//   more counted synchronous load that loads it again in its own slot, Ready on return with a live mesh, never the Cached
//   payload naming the mesh's old slot.
// Every wait is bounded. The dev pipeline builds the Duck: Release skips the stage's cases.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <array>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "Graphics/MaterialStageWorld.h"
#include "Log/LogCapture.h"

#include "Assets/AssetRefConst.h"
#include "Assets/AssetTypes.h"
#include "Assets/Cook/ChunkWriter.h"
#include "Assets/Cook/CookedRegistryWriter.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Targets.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "Assets/Types/RecordingGeometryPool.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Config/Config.h"
#include "Engine/AssetStage.h"
#include "EnginePaths.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Material.h"

using namespace frt;
using namespace frt::graphics;


#if FRT_WITH_DEV_TOOLS
namespace
{
using test::material_stage::CMaterialStage;

constexpr assets::SAssetRefConst DuckRef =
	FRT_ASSET("38cc1301eff24814951eedafd5800f8d", "/Project/Models/Duck/Duck.gltf");

uint32 CountLines (const test::CLogCapture& Capture, FStringView Text)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Text) ? 1u : 0u;
	}
	return count;
}

// Demo's Duck folder (the model, its buffer, its texture, its v9 material documents, every meta) copied into World's
// Content/Models/Duck; false when a file did not copy.
bool CopyDuck (CMaterialStage& World)
{
	const std::filesystem::path from = paths::GetEngineDir() / "Templates" / "Demo" / "Content" / "Models" / "Duck";
	const std::filesystem::path to = World.Content(FStringView("Models/Duck"));
	std::error_code ec;
	std::filesystem::create_directories(to, ec);
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(from, ec))
	{
		if (entry.is_regular_file()
			&& !std::filesystem::copy_file(
				entry.path(), to / entry.path().filename(), std::filesystem::copy_options::overwrite_existing, ec))
		{
			return false;
		}
	}
	return !ec && std::filesystem::exists(to / "Duck.gltf");
}

// What the Duck's payload must hold: its mesh Ready with the golden's counts, its two materials (blinn3-fx, then the default
// Assimp appends) Ready.
::testing::AssertionResult IsTheDuck (const assets::TAssetPtr<SRenderModel>& Model)
{
	if (!Model.IsReady())
	{
		return ::testing::AssertionFailure() << "the model is not Ready";
	}
	const assets::TAssetPtr<SMesh> mesh = Model->Mesh.Resolve();
	if (!mesh.IsReady() || mesh->Vertices.size() != 2399u || mesh->Indices.size() != 3u * 4212u)
	{
		return ::testing::AssertionFailure()
			<< "its mesh is not the Duck's (" << (mesh.IsReady() ? mesh->Vertices.size() : 0u) << " vertices)";
	}
	if (Model->Materials.size() != 2u || !Model->Materials[0].Resolve().IsReady()
		|| !Model->Materials[1].Resolve().IsReady())
	{
		return ::testing::AssertionFailure()
			<< "it does not name two Ready materials (" << Model->Materials.size() << ")";
	}
	return ::testing::AssertionSuccess();
}
}


TEST(ModelLoadTest, InALoadingPhaseARequestedModelIsReadyWhenThePhaseEndsAndIsTheSlotTryGetGives)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Модель 模型 фаза");
	ASSERT_TRUE(CopyDuck(world));
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::CStreamableManager& manager = world.Manager();
	const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;

	test::CLogCapture capture;
	assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("BuildWorld");
	assets::TAssetPtr<SRenderModel> duck = world.Request<SRenderModel>("Models/Duck/Duck.gltf");
	ASSERT_TRUE(duck.IsValid()) << "the model's slot, at once";
	EXPECT_FALSE(duck.IsReady()) << "until the phase's end it loads";
	ASSERT_TRUE(phase.End(120.0));
	EXPECT_TRUE(IsTheDuck(duck));
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore) << "no synchronous load";
	const assets::TAssetPtr<SRenderModel> byId = world.Assets().TryGet<SRenderModel>(DuckRef);
	EXPECT_EQ(byId.GetSlot(), duck.GetSlot()) << "the slot the Duck's FRT_ASSET constant gives";
	EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);
	duck.Reset();
}

TEST(ModelLoadTest, OutsideAPhaseLoadNowIsReadyOnReturnAndCountsASyncLoadWhichIsLoad002UnderTheFailPolicy)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Модель 模型 синхронно");
	ASSERT_TRUE(CopyDuck(world));
	world.Config.SetOverride("Assets", "SyncLoadPolicy", "Fail");
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::CStreamableManager& manager = world.Manager();
	const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;

	test::CLogCapture capture;
	assets::TAssetPtr<SRenderModel> duck = world.Assets().LoadNow<SRenderModel>(DuckRef);
	EXPECT_TRUE(IsTheDuck(duck)) << "Ready on return";
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u) << "counted as a synchronous load";
	EXPECT_EQ(CountLines(capture, "LOAD002"), 1u) << "LOAD002 under [Assets] SyncLoadPolicy=Fail";
	// Resident now: what a game that must not wait asks with.
	const assets::TAssetPtr<SRenderModel> again = world.Assets().TryGet<SRenderModel>(DuckRef);
	EXPECT_EQ(again.GetSlot(), duck.GetSlot());
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u);
	EXPECT_EQ(CountLines(capture, "LOAD002"), 1u);
	duck.Reset();
}

TEST(ModelLoadTest, AMissingPathIsLoad001AndAPathOfAnotherTypeIsAnEmptyPointer)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Модель 模型 шляхи");
	ASSERT_TRUE(CopyDuck(world));
	ASSERT_TRUE(world.Start().IsEmpty());

	test::CLogCapture capture;
	EXPECT_FALSE(world.Assets().LoadNow<SRenderModel>("/Project/Models/Немає.gltf").IsValid()) << "a missing file";
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	EXPECT_EQ(CountLines(capture, "the path /Project/Models/Немає.gltf names no asset the catalog holds"), 1u);
	EXPECT_FALSE(world.Assets().LoadNow<SRenderModel>("/Elsewhere/Models/Duck/Duck.gltf").IsValid())
		<< "a path under no mount";
	EXPECT_EQ(CountLines(capture, "the path /Elsewhere/Models/Duck/Duck.gltf names no asset the catalog holds"), 1u);
#if !FRT_BUILD_DEBUG   // a Debug build asserts where the wrong type is asked for
	EXPECT_FALSE(world.Assets().LoadNow<SRenderModel>("/Project/Models/Duck/DuckCM.png").IsValid())
		<< "a texture is no frt.Model";
	EXPECT_FALSE(world.Request<SRenderModel>("Models/Duck/DuckCM.png").IsValid());
	EXPECT_EQ(CountLines(capture, "a handle of type frt.Model refers to an asset of type frt.Texture"), 1u)
		<< "said once per asset";
#endif
}
#endif


// ---------------- Over a loose cook (every configuration) ----------------


namespace
{
constexpr FStringLiteral CookedDuckGuid = "5a1e0c3b7d9f4e2a8b6c4d2e0f1a3b5c";
constexpr assets::SAssetRefConst CookedDuckRef =
	FRT_ASSET("5a1e0c3b7d9f4e2a8b6c4d2e0f1a3b5c", "/Project/Models/Duck/Duck.gltf");

std::span<const uint8> AsBytes (const std::vector<uint8>& Bytes)
{
	return std::span<const uint8>(Bytes.data(), Bytes.size());
}


/**
 * A loose cook of a model at /Project/Models/Duck/Duck.gltf whose source is absent, as the cook lays one out (Content/
 * AssetRegistry.bin, a chunk file per asset under Content/Chunks), through Core's cooked writers: the model (its imports its
 * own `mesh:#flat` and `material:blinn3-fx`, decision 21), its mesh (one quad with its RT stream) and its material (roughness
 * 0.4), each with its path in PATHS and the model's two hard dependencies in HARDDEPS; the package's mount table
 * (CMountTable::ForPackage) over an engine and a project Content/ that hold no file.
 */
class CCookedDuck
{
public:
	CCookedDuck ()
		: Root(
			std::filesystem::temp_directory_path()
			/ FString::Format("FRT Модель 模型 кук {}", platform::GetCurrentProcessId()).ToPath())
	{
		std::error_code ec;
		std::filesystem::remove_all(Root, ec);
		std::filesystem::create_directories(EngineContent(), ec);
		std::filesystem::create_directories(ProjectContent(), ec);
		std::filesystem::create_directories(CookContent(), ec);
		Mounts = std::make_shared<const assets::CMountTable>(
			assets::CMountTable::ForPackage(EngineContent(), ProjectContent()));
		bOk = Write();
	}

	~CCookedDuck ()
	{
		std::error_code ec;
		std::filesystem::remove_all(Root, ec);
	}

	CCookedDuck (const CCookedDuck&) = delete;
	CCookedDuck& operator= (const CCookedDuck&) = delete;

	[[nodiscard]] std::filesystem::path EngineContent () const { return Root / "Engine" / "Content"; }
	[[nodiscard]] std::filesystem::path ProjectContent () const { return Root / "Project" / "Content"; }
	[[nodiscard]] std::filesystem::path CookContent () const { return Root / "Cooked" / "Content"; }

	std::filesystem::path Root;
	std::shared_ptr<const assets::CMountTable> Mounts;
	bool bOk = false;
	FString Error;

private:
	// One record's chunks (Header first) into a value file and its loose chunk file; the record appended to Desc.
	bool AddRecord (
		assets::SCookedRegistryDesc& Desc,
		const assets::SAssetId& Id,
		assets::EAssetTypeIndex AssetType,
		FStringView Path,
		std::span<const std::vector<uint8>> Chunks,
		std::vector<std::pair<assets::SAssetId64, bool>> HardDependencies = {})
	{
		const assets::SAssetId64 id = assets::MakeAssetId64(Id);
		const std::filesystem::path values = Root / "Values" / FString::Format("{:016x}.bin", id.Value).ToPath();
		std::vector<assets::SChunkCopy> copies;
		std::vector<uint8> bytes;
		for (size_t c = 0u; c < Chunks.size(); ++c)
		{
			assets::SChunkCopy& copy = copies.emplace_back();
			copy.File = values;
			copy.Offset = bytes.size();
			copy.StoredSize = static_cast<uint32>(Chunks[c].size());
			copy.RawSize = copy.StoredSize;
			copy.Codec = assets::EChunkCodec::None;
			copy.RawHash = hash::HashContent(AsBytes(Chunks[c]));
			copy.Kind = c == 0u ? assets::EIoChunkKind::Header : assets::EIoChunkKind::Bulk;
			bytes.insert(bytes.end(), Chunks[c].begin(), Chunks[c].end());
		}
		std::error_code ec;
		std::filesystem::create_directories(values.parent_path(), ec);
		if (!platform::WriteFileBytes(values, bytes))
		{
			Error = "a value file was not written";
			return false;
		}
		const assets::SChunkFileResult written =
			assets::WriteLooseChunkFile(CookContent() / assets::GetLooseChunkPath(id).ToPath(), copies);
		if (!written.bWritten)
		{
			Error = written.Error;
			return false;
		}
		const std::optional<assets::SCookedTypeDesc> assetType = assets::DescribeCookedAssetType(AssetType);
		const std::optional<assets::SCookedTypeDesc> reflected =
			assets::DescribeCookedReflectedType(assets::GetReflectedTypeOf(AssetType));
		if (!assetType.has_value())
		{
			Error = "an asset type has no cook metadata";
			return false;
		}
		const auto addType = [&Desc] (const assets::SCookedTypeDesc& Type)
		{
			if (std::none_of(Desc.Types.begin(), Desc.Types.end(), [&] (const assets::SCookedTypeDesc& Other)
				{
					return Other.Name == Type.Name && Other.Kind == Type.Kind;
				}))
			{
				Desc.Types.push_back(Type);
			}
		};
		addType(*assetType);
		if (reflected.has_value())
		{
			addType(*reflected);
		}
		assets::SCookedRecordDesc& record = Desc.Records.emplace_back();
		record.Id = Id;
		record.AssetType = assetType->Name;
		record.Type = reflected.has_value() ? reflected->Name : FString();
		record.DebugName = FString(Path);
		record.Paths = { FString(Path) };
		record.Chunks = written.Chunks;
		record.HardDependencies = std::move(HardDependencies);
		return true;
	}

	bool Write ()
	{
		const assets::SGuid guid = assets::SGuid::Parse(CookedDuckGuid).value_or(assets::SGuid {});
		const assets::SAssetId modelId { guid, 0u };
		const assets::SAssetId meshId { guid, assets::MakeSubId(assets::FlatMeshLabel) };
		const assets::SAssetId materialId { guid, assets::MakeSubId("material:blinn3-fx") };

		assets::SCookedMesh mesh;
		mesh.VertexCount = 4u;
		mesh.IndexCount = 6u;
		mesh.RtLayout = assets::ERtVertexLayout::Rt28;
		mesh.Flags = assets::MeshFlagHasRtStream;
		graphics::SMeshSection& section = mesh.Sections.emplace_back();
		section.IndexCount = 6u;
		section.VertexCount = 4u;
		std::vector<uint8> meshHeader;
		std::vector<uint8> indices(24u);
		const uint32 quad[6] = { 0u, 1u, 2u, 0u, 2u, 3u };
		std::memcpy(indices.data(), quad, sizeof(quad));
		graphics::SMaterial material;
		material.Roughness = 0.4f;
		const assets::SAssetHeapBlock materialBlock = assets::MakeTransientMaterialChunk(material);
		assets::SCookedModel model;
		model.Imports = { { assets::SGuid {}, meshId.SubId }, { assets::SGuid {}, materialId.SubId } };
		model.MeshImport = 0u;
		model.MaterialImports = { 1u };
		std::vector<uint8> modelHeader;
		if (!assets::WriteCookedMesh(mesh, meshHeader, &Error) || !assets::WriteCookedModel(model, modelHeader, &Error)
			|| !materialBlock.IsValid())
		{
			Error = Error.IsEmpty() ? FString("the material's chunk was not made") : Error;
			return false;
		}
		const std::vector<uint8> materialHeader(
			static_cast<const uint8*>(materialBlock.GetData()),
			static_cast<const uint8*>(materialBlock.GetData()) + materialBlock.GetSize());

		assets::SCookedRegistryDesc desc;
		desc.Target = assets::GetCurrentTarget();
		const std::array<std::vector<uint8>, 4> meshChunks {
			meshHeader, std::vector<uint8>(4u * assets::SVertexBytes, 0x31u), indices,
			std::vector<uint8>(4u * assets::SRtVertexBytes, 0x32u)
		};
		const std::array<std::vector<uint8>, 1> materialChunks { materialHeader };
		const std::array<std::vector<uint8>, 1> modelChunks { modelHeader };
		if (!AddRecord(
				desc, meshId, assets::EAssetTypeIndex::Mesh, "/Project/Models/Duck/Duck.gltf#mesh:#flat", meshChunks)
			|| !AddRecord(
				desc, materialId, assets::EAssetTypeIndex::Material,
				"/Project/Models/Duck/Duck.gltf#material:blinn3-fx", materialChunks)
			|| !AddRecord(
				desc, modelId, assets::EAssetTypeIndex::Model, "/Project/Models/Duck/Duck.gltf", modelChunks,
				{ { assets::MakeAssetId64(materialId), false }, { assets::MakeAssetId64(meshId), false } }))
		{
			return false;
		}
		std::vector<uint8> registry;
		if (!assets::WriteCookedRegistry(desc, registry, nullptr, &Error))
		{
			Error = FString::Format("WriteCookedRegistry refused the cook: {}", Error);
			return false;
		}
		if (!platform::WriteFileBytes(CookContent() / assets::CookedRegistryFileName.ToPath(), registry))
		{
			Error = "AssetRegistry.bin was not written";
			return false;
		}
		return true;
	}
};


/**
 * A cooked asset stage over Cook, as a packaged game starts one, with the package's mount table.
 */
class CCookedStage
{
public:
	explicit CCookedStage (const CCookedDuck& Cook, bool bFailSyncLoads = false)
		: Pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u, .Name = "FRT ModelCook" })
	{
		if (bFailSyncLoads)
		{
			Config.SetOverride("Assets", "SyncLoadPolicy", "Fail");
		}
		SAssetStageDesc desc;
		desc.Mode = EAssetStageMode::Cooked;
		desc.Config = &Config;
		desc.Pool = &Pool;
		desc.bHostBackend = false;
		desc.Mounts = Cook.Mounts;
		desc.CookedContentDir = Cook.CookContent();
		bStarted = Stage.StartUp(desc);
	}

	~CCookedStage () { Stop(); }

	CCookedStage (const CCookedStage&) = delete;
	CCookedStage& operator= (const CCookedStage&) = delete;

	void Stop ()
	{
		if (bStarted)
		{
			bStarted = false;
			Stage.ShutDown();
		}
	}

	config::CConfig Config;
	jobs::CWorkerPool Pool;
	CAssetStage Stage;
	bool bStarted = false;
};


uint32 CountCookedLines (const test::CLogCapture& Capture, FStringView Text)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Text) ? 1u : 0u;
	}
	return count;
}

::testing::AssertionResult IsTheCookedDuck (const assets::TAssetPtr<SRenderModel>& Model)
{
	if (!Model.IsReady())
	{
		return ::testing::AssertionFailure() << "the model is not Ready";
	}
	const assets::TAssetPtr<SMesh> mesh = Model->Mesh.Resolve();
	if (!mesh.IsReady() || mesh->Vertices.size() != 4u || mesh->Indices.size() != 6u)
	{
		return ::testing::AssertionFailure() << "its mesh is not the cooked quad";
	}
	const assets::TAssetPtr<SMaterial> material =
		Model->Materials.size() == 1u ? Model->Materials[0].Resolve() : assets::TAssetPtr<SMaterial> {};
	if (!material.IsReady() || material->Roughness != 0.4f)
	{
		return ::testing::AssertionFailure() << "it does not name the cooked material";
	}
	return ::testing::AssertionSuccess();
}
}


TEST(ModelLoadTest, OverALooseCookWithTheGltfAbsentTheCookedPathLoadsInAPhaseAndOutsideOneAndABadPathIsLoad003)
{
	FRT_TEST_MEMORY_POOL();
	const CCookedDuck cook;
	ASSERT_TRUE(cook.bOk) << cook.Error.CStr();
	ASSERT_FALSE(std::filesystem::exists(cook.ProjectContent() / "Models" / "Duck" / "Duck.gltf"))
		<< "the source is absent";
	constexpr FStringLiteral duck = "/Project/Models/Duck/Duck.gltf";
	{
		CCookedStage stage(cook);
		ASSERT_TRUE(stage.bStarted) << stage.Stage.GetStartUpError().CStr();
		assets::CStreamableManager& manager = *stage.Stage.GetStreamableManager();
		const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;
		test::CLogCapture capture;
		assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("BuildWorld");
		const std::optional<assets::SAssetId64> id = stage.Stage.GetAssets().Resolve(duck);
		ASSERT_TRUE(id.has_value()) << "the cooked path resolved";
		assets::CStreamableHandle request = manager.Request(std::span<const assets::SAssetId64>(&*id, 1u));
		assets::TAssetPtr<SRenderModel> model = request.Get<SRenderModel>();
		ASSERT_TRUE(model.IsValid()) << "the slot at once";
		ASSERT_TRUE(phase.End(30.0));
		EXPECT_TRUE(IsTheCookedDuck(model));
		EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore) << "no synchronous load";
		EXPECT_EQ(stage.Stage.GetAssets().TryGet<SRenderModel>(CookedDuckRef).GetSlot(), model.GetSlot())
			<< "the FRT_ASSET constant's slot";

		EXPECT_FALSE(stage.Stage.GetAssets().LoadNow<SRenderModel>("/Project/Models/Немає.gltf").IsValid());
		EXPECT_EQ(CountCookedLines(capture, "LOAD003"), 1u);
		EXPECT_EQ(
			CountCookedLines(capture, "the path /Project/Models/Немає.gltf names no asset the catalog holds"), 1u);
		model.Reset();
	}
	{
		CCookedStage stage(cook, true);
		ASSERT_TRUE(stage.bStarted) << stage.Stage.GetStartUpError().CStr();
		assets::CStreamableManager& manager = *stage.Stage.GetStreamableManager();
		const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;
		test::CLogCapture capture;
		assets::TAssetPtr<SRenderModel> model = stage.Stage.GetAssets().LoadNow<SRenderModel>(duck);
		EXPECT_TRUE(IsTheCookedDuck(model)) << "Ready on return";
		EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u) << "one synchronous load";
		EXPECT_EQ(CountCookedLines(capture, "LOAD002"), 1u) << "LOAD002 under SyncLoadPolicy=Fail";
		model.Reset();
	}
}

// A Cached model whose mesh its pool evicted names the mesh's old slot, so it may not be handed out as it was cached (IsReady
// would hold, its mesh handle would resolve to nothing): LoadNow is a counted synchronous load, which loads the model again in
// its own slot over a new mesh. The cooked stage's mesh slots belong to a recording geometry pool, whose eviction walk takes them
// alone (the model is CpuData's): TrimPool in dev builds, the same walk from that pool's budget pressure in Release.
TEST(ModelLoadTest, OverALooseCookACachedModelWhoseMeshWasEvictedLoadsAgainInItsSlot)
{
	FRT_TEST_MEMORY_POOL();
	const CCookedDuck cook;
	ASSERT_TRUE(cook.bOk) << cook.Error.CStr();
	test::CRecordingGeometryPool pool;
	const assets::CScopedGeometryPool installed(pool);
	CCookedStage stage(cook);
	ASSERT_TRUE(stage.bStarted) << stage.Stage.GetStartUpError().CStr();
	assets::CStreamableManager& manager = *stage.Stage.GetStreamableManager();
	assets::CStreamableManager::CEngineAccess engine = test::CStreamableTestAccess::Engine(manager);
	engine.RegisterPool(pool);
	uint64 frame = 0u;

	assets::HAsset modelSlot;
	assets::HAsset oldMesh;
	{
		const assets::TAssetPtr<SRenderModel> model = stage.Stage.GetAssets().LoadNow<SRenderModel>(CookedDuckRef);
		ASSERT_TRUE(IsTheCookedDuck(model));
		modelSlot = model.GetSlot();
		oldMesh = model->Mesh.Handle;
	}
	stage.Stage.Pump(++frame);
	ASSERT_EQ(assets::detail::GetState(modelSlot), assets::EAssetState::Cached)
		<< "nothing holds the model once its handle went";
	ASSERT_EQ(assets::detail::GetState(oldMesh), assets::EAssetState::Cached);
#if FRT_WITH_DEV_TOOLS
	(void)engine.TrimPool(pool, ~0ull, assets::ETrimReason::Budget);
#else
	pool.Budget = 0u;
	stage.Stage.Pump(++frame);
	pool.Budget = ~0ull;
#endif
	ASSERT_FALSE(assets::detail::Resolve(oldMesh).IsValid()) << "the mesh's pool evicted it";
	ASSERT_EQ(assets::detail::GetState(modelSlot), assets::EAssetState::Cached)
		<< "the model is CpuData's, not that pool's";

	const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;
	assets::TAssetPtr<SRenderModel> again = stage.Stage.GetAssets().LoadNow<SRenderModel>(CookedDuckRef);
	EXPECT_TRUE(IsTheCookedDuck(again))
		<< "Ready on return, its mesh live: not the Cached payload naming the mesh's old slot";
	EXPECT_EQ(again.GetSlot(), modelSlot) << "loaded again in its own slot";
	EXPECT_NE(again.IsValid() ? again->Mesh.Handle : assets::HAsset {}, oldMesh);
	EXPECT_EQ(assets::detail::GetContentVersion(modelSlot), 2u) << "ContentVersion + 1";
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u)
		<< "outside a phase the call is a counted synchronous load";
	EXPECT_EQ(pool.Admits.size(), 2u) << "the mesh admitted again";
	again.Reset();
	stage.Stop();
}
