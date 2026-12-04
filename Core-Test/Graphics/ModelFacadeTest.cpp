// The model façade of module ABI 10 (Graphics/Model.h SRenderModel::LoadFromFile; AssetManager-Design §14.7; M9a decisions
// 2, 5, 21; piece R9b): v9's LoadFromFile(path, library) kept for game code until v11, now a façade over frt.Model assets.
// Invariants, over a dev stage (CMaterialStage, MaterialStageWorld.h) of a scratch project holding Demo's Duck folder:
// - inside a loading phase, LoadFromFile(<absolute path of Duck.gltf>, Library) returns the model's slot at once and it is
//   Ready when the phase ends, with no synchronous load: the slot TryGet<SRenderModel>(FRT_ASSET(<Duck GUID>, <path>))
//   gives, its payload naming the Duck's mesh (its vertex and index counts the golden's) and its two materials;
// - outside a phase it is Ready on return and counts one synchronous load (LOAD002 once under SyncLoadPolicy=Fail); a
//   resident model waits for nothing;
// - a missing path, a path to an asset of another type and a path outside every mount each give a null handle and one
//   LOAD001 naming the path, once per path;
// - a detached library gives a null handle and reads nothing;
// - over a loose cook with the .gltf absent (every configuration, Release included: the cooked writers are Core's), the path
//   resolves through the cook's PATHS: in a loading phase the model is Ready when the phase ends - its mesh and its material
//   the cooked ones its hard dependencies pinned - and the slot its FRT_ASSET constant gives; outside a phase it is Ready on
//   return with one synchronous load; a missing path and one outside every mount each give one LOAD001 and a null handle;
//   a Cached model whose mesh was evicted meanwhile (its pool's eviction walk) is not handed out as it is: outside a phase
//   the façade's call is one more counted synchronous load that loads it again in its own slot, Ready on return with a live
//   mesh (decision 2), never the Cached payload naming the mesh's old slot.
// The two cases that load the Duck rest on the tip's fd2d9499 and b5666db4 (a zero-GUID import resolves to the owner's own
// sub-asset; a model's dev closure holds its own mesh and materials): without them the model fails its Finalize with LOAD001
// "its mesh ... is no asset this load holds".
// Every wait is bounded. The dev pipeline builds the Duck: Release skips the stage's cases.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <array>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <system_error>
#include <vector>

#include "Graphics/MaterialStageWorld.h"
#include "Log/LogCapture.h"

#include "Graphics/MaterialTestAccess.h"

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
#include "Graphics/Render/MaterialLibraryAttach.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Material.h"

using namespace frt;
using namespace frt::graphics;


#if FRT_WITH_DEV_TOOLS
namespace
{
using test::material_stage::CMaterialStage;

constexpr assets::SAssetRefConst DuckRef = FRT_ASSET("38cc1301eff24814951eedafd5800f8d", "/Project/Models/Duck/Duck.gltf");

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
		if (entry.is_regular_file() && !std::filesystem::copy_file(entry.path(), to / entry.path().filename(), std::filesystem::copy_options::overwrite_existing, ec))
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
		return ::testing::AssertionFailure() << "its mesh is not the Duck's (" << (mesh.IsReady() ? mesh->Vertices.size() : 0u) << " vertices)";
	}
	if (Model->Materials.size() != 2u || !Model->Materials[0].Resolve().IsReady() || !Model->Materials[1].Resolve().IsReady())
	{
		return ::testing::AssertionFailure() << "it does not name two Ready materials (" << Model->Materials.size() << ")";
	}
	return ::testing::AssertionSuccess();
}
}


TEST(ModelFacadeTest, InALoadingPhaseLoadFromFileIsReadyWhenThePhaseEndsAndIsTheSlotTryGetGives)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Модель 模型 фаза");
	ASSERT_TRUE(CopyDuck(world));
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::CStreamableManager& manager = world.Manager();
	const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;

	test::CLogCapture capture;
	assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("BuildWorld");
	assets::TAssetPtr<SRenderModel> duck = SRenderModel::LoadFromFile(world.Content(FStringView("Models/Duck/Duck.gltf")), world.Library);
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

TEST(ModelFacadeTest, OutsideAPhaseLoadFromFileIsReadyOnReturnAndCountsASyncLoadWhichIsLoad002UnderTheFailPolicy)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Модель 模型 синхронно");
	ASSERT_TRUE(CopyDuck(world));
	world.Config.SetOverride("Assets", "SyncLoadPolicy", "Fail");
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::CStreamableManager& manager = world.Manager();
	const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;

	test::CLogCapture capture;
	assets::TAssetPtr<SRenderModel> duck = SRenderModel::LoadFromFile(world.Content(FStringView("Models/Duck/Duck.gltf")), world.Library);
	EXPECT_TRUE(IsTheDuck(duck)) << "Ready on return";
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u) << "counted as a synchronous load";
	EXPECT_EQ(CountLines(capture, "LOAD002"), 1u) << "LOAD002 under [Assets] SyncLoadPolicy=Fail";
	// A resident model waits for nothing and counts nothing.
	const assets::TAssetPtr<SRenderModel> again = SRenderModel::LoadFromFile(world.Content(FStringView("Models/Duck/Duck.gltf")), world.Library);
	EXPECT_EQ(again.GetSlot(), duck.GetSlot());
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u);
	EXPECT_EQ(CountLines(capture, "LOAD002"), 1u);
	duck.Reset();
}

TEST(ModelFacadeTest, AMissingANonModelAndAnOutsideMountPathEachGiveOneLoad001AndANullHandle)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Модель 模型 шляхи");
	ASSERT_TRUE(CopyDuck(world));
	ASSERT_TRUE(world.Start().IsEmpty());

	test::CLogCapture capture;
	const std::filesystem::path missing = world.Content(FStringView("Models/Немає.gltf"));
	const std::filesystem::path texture = world.Content(FStringView("Models/Duck/DuckCM.png"));
	const std::filesystem::path outside = std::filesystem::temp_directory_path() / "FRT поза 外 mounts" / "Duck.gltf";
	for (uint32 round = 0u; round < 2u; ++round)
	{
		EXPECT_FALSE(SRenderModel::LoadFromFile(missing, world.Library).IsValid()) << "a missing file";
		EXPECT_FALSE(SRenderModel::LoadFromFile(texture, world.Library).IsValid()) << "a texture is no frt.Model";
		EXPECT_FALSE(SRenderModel::LoadFromFile(outside, world.Library).IsValid()) << "a path outside every mount";
	}
	EXPECT_EQ(CountLines(capture, "LOAD001"), 3u) << "one line per path, however often it is asked";
	EXPECT_EQ(CountLines(capture, "Немає.gltf"), 1u);
	EXPECT_EQ(CountLines(capture, "DuckCM.png"), 1u);
	EXPECT_EQ(CountLines(capture, "Duck.gltf"), 1u) << "the outside path's line (the Duck itself was never asked for)";
}
#endif


// A detached library (no asset stage attached it, as in a host before CEngine attaches it) gives a null handle and reads
// nothing, in every configuration.
TEST(ModelFacadeTest, ADetachedLibraryGivesANullHandleAndReadsNothing)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialLibrary library;
	test::CLogCapture capture;
	const std::filesystem::path duck = paths::GetEngineDir() / "Templates" / "Demo" / "Content" / "Models" / "Duck" / "Duck.gltf";
	EXPECT_FALSE(SRenderModel::LoadFromFile(duck, library).IsValid());
	EXPECT_TRUE(capture.GetEntries().empty()) << "no line, no read";
}


// ---------------- Over a loose cook (every configuration) ----------------

namespace
{
constexpr FStringLiteral CookedDuckGuid = "5a1e0c3b7d9f4e2a8b6c4d2e0f1a3b5c";
constexpr assets::SAssetRefConst CookedDuckRef = FRT_ASSET("5a1e0c3b7d9f4e2a8b6c4d2e0f1a3b5c", "/Project/Models/Duck/Duck.gltf");

std::span<const uint8> AsBytes (const std::vector<uint8>& Bytes) { return std::span<const uint8>(Bytes.data(), Bytes.size()); }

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
		: Root(std::filesystem::temp_directory_path() / FString::Format("FRT Фасад 外观 кук {}", platform::GetCurrentProcessId()).ToPath())
	{
		std::error_code ec;
		std::filesystem::remove_all(Root, ec);
		std::filesystem::create_directories(EngineContent(), ec);
		std::filesystem::create_directories(ProjectContent(), ec);
		std::filesystem::create_directories(CookContent(), ec);
		Mounts = std::make_shared<const assets::CMountTable>(assets::CMountTable::ForPackage(EngineContent(), ProjectContent()));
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
	bool AddRecord (assets::SCookedRegistryDesc& Desc, const assets::SAssetId& Id, assets::EAssetTypeIndex AssetType, FStringView Path,
		std::span<const std::vector<uint8>> Chunks, std::vector<std::pair<assets::SAssetId64, bool>> HardDependencies = {})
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
		const assets::SChunkFileResult written = assets::WriteLooseChunkFile(CookContent() / assets::GetLooseChunkPath(id).ToPath(), copies);
		if (!written.bWritten)
		{
			Error = written.Error;
			return false;
		}
		const std::optional<assets::SCookedTypeDesc> assetType = assets::DescribeCookedAssetType(AssetType);
		const std::optional<assets::SCookedTypeDesc> reflected = assets::DescribeCookedReflectedType(assets::GetReflectedTypeOf(AssetType));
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
		if (!assets::WriteCookedMesh(mesh, meshHeader, &Error) || !assets::WriteCookedModel(model, modelHeader, &Error) || !materialBlock.IsValid())
		{
			Error = Error.IsEmpty() ? FString("the material's chunk was not made") : Error;
			return false;
		}
		const std::vector<uint8> materialHeader(static_cast<const uint8*>(materialBlock.GetData()),
			static_cast<const uint8*>(materialBlock.GetData()) + materialBlock.GetSize());

		assets::SCookedRegistryDesc desc;
		desc.Target = assets::GetCurrentTarget();
		const std::array<std::vector<uint8>, 4> meshChunks { meshHeader, std::vector<uint8>(4u * assets::SVertexBytes, 0x31u), indices,
			std::vector<uint8>(4u * assets::SRtVertexBytes, 0x32u) };
		const std::array<std::vector<uint8>, 1> materialChunks { materialHeader };
		const std::array<std::vector<uint8>, 1> modelChunks { modelHeader };
		if (!AddRecord(desc, meshId, assets::EAssetTypeIndex::Mesh, "/Project/Models/Duck/Duck.gltf#mesh:#flat", meshChunks)
			|| !AddRecord(desc, materialId, assets::EAssetTypeIndex::Material, "/Project/Models/Duck/Duck.gltf#material:blinn3-fx", materialChunks)
			|| !AddRecord(desc, modelId, assets::EAssetTypeIndex::Model, "/Project/Models/Duck/Duck.gltf", modelChunks,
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
 * A cooked asset stage over Cook, as a packaged game starts one: the package's mount table installed for paths::ToMountPath
 * (as CEngine installs it) and the façade attached as CEngine attaches it; Stop releases the façade's requests, detaches it
 * and shuts the stage down, then puts the mount table back.
 */
class CCookedStage
{
public:
	explicit CCookedStage (const CCookedDuck& Cook, bool bFailSyncLoads = false)
		: Pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u, .Name = "FRT FacadeCook" })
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
		if (bStarted)
		{
			Previous = paths::GetMountTable();
			paths::SetMountTable(Cook.Mounts);
			graphics::SMaterialLibraryAttach attach;
			attach.Assets = &Stage.GetAssets();
			test::CMaterialTestAccess::Engine(Library).Attach(attach);
		}
	}

	~CCookedStage () { Stop(); }

	CCookedStage (const CCookedStage&) = delete;
	CCookedStage& operator= (const CCookedStage&) = delete;

	void Stop ()
	{
		if (bStarted)
		{
			bStarted = false;
			test::CMaterialTestAccess::Engine(Library).ReleaseRequests();
			test::CMaterialTestAccess::Engine(Library).Attach({});
			Stage.ShutDown();
			paths::SetMountTable(Previous);
		}
	}

	config::CConfig Config;
	jobs::CWorkerPool Pool;
	CAssetStage Stage;
	CMaterialLibrary Library;
	std::shared_ptr<const assets::CMountTable> Previous;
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
	const assets::TAssetPtr<SMaterial> material = Model->Materials.size() == 1u ? Model->Materials[0].Resolve() : assets::TAssetPtr<SMaterial> {};
	if (!material.IsReady() || material->Roughness != 0.4f)
	{
		return ::testing::AssertionFailure() << "it does not name the cooked material";
	}
	return ::testing::AssertionSuccess();
}
}


TEST(ModelFacadeTest, OverALooseCookWithTheGltfAbsentTheCookedPathLoadsInAPhaseAndOutsideOneAndABadPathIsLoad001)
{
	FRT_TEST_MEMORY_POOL();
	const CCookedDuck cook;
	ASSERT_TRUE(cook.bOk) << cook.Error.CStr();
	const std::filesystem::path duck = cook.ProjectContent() / "Models" / "Duck" / "Duck.gltf";
	ASSERT_FALSE(std::filesystem::exists(duck)) << "the source is absent";
	{
		CCookedStage stage(cook);
		ASSERT_TRUE(stage.bStarted) << stage.Stage.GetStartUpError().CStr();
		assets::CStreamableManager& manager = *stage.Stage.GetStreamableManager();
		const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;
		test::CLogCapture capture;
		assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("BuildWorld");
		assets::TAssetPtr<SRenderModel> model = SRenderModel::LoadFromFile(duck, stage.Library);
		ASSERT_TRUE(model.IsValid()) << "the cooked path resolved, the slot at once";
		ASSERT_TRUE(phase.End(30.0));
		EXPECT_TRUE(IsTheCookedDuck(model));
		EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore) << "no synchronous load";
		EXPECT_EQ(stage.Stage.GetAssets().TryGet<SRenderModel>(CookedDuckRef).GetSlot(), model.GetSlot()) << "the FRT_ASSET constant's slot";

		const std::filesystem::path missing = cook.ProjectContent() / "Models" / "Немає.gltf";
		const std::filesystem::path outside = cook.Root / "Elsewhere" / "Duck.gltf";
		for (uint32 round = 0u; round < 2u; ++round)
		{
			EXPECT_FALSE(SRenderModel::LoadFromFile(missing, stage.Library).IsValid());
			EXPECT_FALSE(SRenderModel::LoadFromFile(outside, stage.Library).IsValid());
		}
		EXPECT_EQ(CountCookedLines(capture, "LOAD001"), 2u) << "one line per path";
		model.Reset();
	}
	{
		CCookedStage stage(cook, true);
		ASSERT_TRUE(stage.bStarted) << stage.Stage.GetStartUpError().CStr();
		assets::CStreamableManager& manager = *stage.Stage.GetStreamableManager();
		const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;
		test::CLogCapture capture;
		assets::TAssetPtr<SRenderModel> model = SRenderModel::LoadFromFile(duck, stage.Library);
		EXPECT_TRUE(IsTheCookedDuck(model)) << "Ready on return";
		EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u) << "one synchronous load";
		EXPECT_EQ(CountCookedLines(capture, "LOAD002"), 1u) << "LOAD002 under SyncLoadPolicy=Fail";
		model.Reset();
	}
}

// Decision 2 through the façade: a Cached model whose mesh its pool evicted names the mesh's old slot, so the façade may not
// hand it out as it was cached (IsReady would hold, its mesh handle would resolve to nothing, and a loading phase would have
// no request to wait for); outside a phase the call is the counted synchronous load, which loads the model again in its own
// slot over a new mesh. The cooked stage's mesh slots belong to a recording geometry pool, whose eviction walk takes them
// alone (the model is CpuData's): TrimPool in dev builds, the same walk from that pool's budget pressure in Release.
TEST(ModelFacadeTest, OverALooseCookACachedModelWhoseMeshWasEvictedLoadsAgainInItsSlotThroughTheFacade)
{
	FRT_TEST_MEMORY_POOL();
	const CCookedDuck cook;
	ASSERT_TRUE(cook.bOk) << cook.Error.CStr();
	const std::filesystem::path duck = cook.ProjectContent() / "Models" / "Duck" / "Duck.gltf";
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
		const assets::TAssetPtr<SRenderModel> model = SRenderModel::LoadFromFile(duck, stage.Library);
		ASSERT_TRUE(IsTheCookedDuck(model));
		modelSlot = model.GetSlot();
		oldMesh = model->Mesh.Handle;
	}
	stage.Stage.Pump(++frame);
	ASSERT_EQ(assets::detail::GetState(modelSlot), assets::EAssetState::Cached) << "nothing holds the model once its handle went";
	ASSERT_EQ(assets::detail::GetState(oldMesh), assets::EAssetState::Cached);
#if FRT_WITH_DEV_TOOLS
	(void)engine.TrimPool(pool, ~0ull, assets::ETrimReason::Budget);
#else
	pool.Budget = 0u;
	stage.Stage.Pump(++frame);
	pool.Budget = ~0ull;
#endif
	ASSERT_FALSE(assets::detail::Resolve(oldMesh).IsValid()) << "the mesh's pool evicted it";
	ASSERT_EQ(assets::detail::GetState(modelSlot), assets::EAssetState::Cached) << "the model is CpuData's, not that pool's";

	const uint64 syncBefore = manager.GetStats().SyncLoadsInGameplay;
	assets::TAssetPtr<SRenderModel> again = SRenderModel::LoadFromFile(duck, stage.Library);
	EXPECT_TRUE(IsTheCookedDuck(again)) << "Ready on return, its mesh live: not the Cached payload naming the mesh's old slot";
	EXPECT_EQ(again.GetSlot(), modelSlot) << "loaded again in its own slot";
	EXPECT_NE(again.IsValid() ? again->Mesh.Handle : assets::HAsset {}, oldMesh);
	EXPECT_EQ(assets::detail::GetContentVersion(modelSlot), 2u) << "ContentVersion + 1";
	EXPECT_EQ(manager.GetStats().SyncLoadsInGameplay, syncBefore + 1u) << "outside a phase the call is a counted synchronous load";
	EXPECT_EQ(pool.Admits.size(), 2u) << "the mesh admitted again";
	again.Reset();
	stage.Stop();
}
