// frt.Model's loader (Assets/Types/ModelType.h; AssetManager-Design §6.2, §8.5, §8.9; M9a decisions 2, 21, 36; piece R9b),
// driven without a manager over a slot table whose FindSlot the test answers, and in a streamable manager with the real
// frt.Mesh loader beside it (FakeCatalog.h's world, the two loaders added to its local registry). Invariants:
// - a cooked model (WriteCookedModel's Header: the mesh's import, then one per Assimp material) decodes on a worker and
//   finalizes into a graphics::SRenderModel whose Mesh handle and Materials handles, in Assimp index order, are the
//   slots FindSlot gives for its imports as authored: a zero GUID is the model itself (its slot's GUID with the import's
//   sub-id), any other id is resolved through ResolveId; a Failed material's slot is taken (its handle serves that
//   material's Failed placeholder), a material import naming no slot is a null handle, and a mesh import naming no slot
//   fails the model (LOAD001; LOAD003 in Release); an import whose slot is of another type than its role (a material import
//   naming the mesh, the mesh import naming a material) fails the model naming the import, while a slot with no type at all
//   (an unknown id's Failed slot) is taken as before;
// - a Header or a chunk set that is not one cooked model - the container, an import index outside the table, a node table,
//   a material count the payload's size does not hold, a bulk chunk - is refused by Decode naming what is wrong;
// - the placeholders are a model with no mesh and no material, Loading and Failed alike; the type has no pool (CpuData);
// - in a streamable manager: a model whose record lists its mesh and materials as hard dependencies finalizes after them,
//   its mesh named by a zero GUID ("this asset", as the Model builder writes it) resolving to its own mesh:#flat through the
//   SAssetId the catalog hands out for its slot (the tip's S0 amendment O20, fd2d9499), its handles resolve
//   (TAssetHandle::Resolve) to the mesh's payload and the materials' slots, a material whose load failed
//   serving its Failed placeholder; and decision 2's revive rule with a real frt.Mesh: a Cached model whose mesh its pool
//   evicted is not revived in place but loads again in its own slot, Ready only once its new Finalize names the mesh's new
//   slot, ContentVersion + 1, the new mesh admitted to the pool;
// - and the builder and the loader agree (dev builds): what the real Model builder (K9b) makes of Demo's Duck decodes into
//   its mesh:#flat and its two materials (blinn3-fx, then Assimp's appended #default), each the slot of its label's id.
// How each was seen to fail: mutations of ModelType.cpp (the self GUID ignored, so a zero-GUID import resolves through
// ResolveId alone; a mesh naming no slot left null instead of failing; the handles written in reverse) each failed its case;
// without the type check the wrong-type case finalized a model whose material handle names the mesh's slot; the manager case
// with its model's record added by its id64 alone (no SAssetId for the slot to carry) failed the model ("its mesh (import 0:
// this asset ...) is no asset this load holds").
#include <gtest/gtest.h>

#include <cstring>
#include <map>
#include <span>
#include <vector>

#include "TestCommon.h"
#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Types/DataTypeDriver.h"
#include "Assets/Types/RecordingGeometryPool.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/CookedLayout.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "Assets/Types/ModelType.h"
#include "BuildConfig.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::datatypes;
using frt::test::CRecordingGeometryPool;


namespace
{
constexpr uint32 ExpectedFailure = FRT_WITH_DEV_TOOLS ? Load001 : Load003;

const SGuid ModelGuid = SGuid::Parse("6a1c9e0b2d3f4a5b8c7d6e5f4a3b2c1d").value_or(SGuid {});
const SGuid RemapGuid = SGuid::Parse("0f1e2d3c4b5a69788796a5b4c3d2e1f0").value_or(SGuid {});

using SMaterialHandle = TAssetHandle<graphics::SMaterial>;

[[nodiscard]] SAssetId64 IdOfLabel (const SGuid& Guid, FStringView Label)
{
	return MakeAssetId64(SAssetId { Guid, Label.IsEmpty() ? 0u : MakeSubId(Label) });
}

// A cooked model as the Model builder writes one: the mesh's import, then Materials (as authored) in Assimp order.
std::vector<uint8> MakeModelHeader (std::span<const SCookedImport> Materials)
{
	SCookedModel model;
	model.Imports.push_back(SCookedImport { SGuid {}, MakeSubId(FlatMeshLabel) });
	model.MeshImport = 0u;
	for (const SCookedImport& material : Materials)
	{
		model.MaterialImports.push_back(static_cast<uint32>(model.Imports.size()));
		model.Imports.push_back(material);
	}
	std::vector<uint8> header;
	FString error;
	EXPECT_TRUE(WriteCookedModel(model, header, &error)) << error.CStr();
	return header;
}


/**
 * A model's load without a manager: the driver's slot table and worker, a slot per import the test makes (by canonical id,
 * in the state it says), and a Finalize context whose ResolveId answers an authored id's MakeAssetId64 and whose FindSlot
 * answers the test's slots (an invalid handle for any other).
 */
class CModelLoad
{
public:
	HAsset AddSlot (
		SAssetId64 Id,
		EAssetState State,
		const void* Payload = nullptr,
		reflect::TypeId Type = reflect::InvalidTypeId)
	{
		SSlotInit init;
		init.Id64 = Id;
		init.Type = Type;
		init.Payload = Payload;
		const HAsset slot = Driver.Table.CreateSlot(init);
		Driver.Table.SetState(slot, State);
		Slots[Id.Value] = slot;
		return slot;
	}

	// The model's own slot, which knows its GUID (so its zero-GUID imports name its sub-assets).
	HAsset AddModelSlot (const SGuid& Guid)
	{
		SSlotInit init;
		init.Id = SAssetId { Guid, 0u };
		init.Id64 = MakeAssetId64(init.Id);
		init.AssetType = EAssetTypeIndex::Model;
		init.Payload =
			GetModelAssetType().GetPlaceholder(EPlaceholder::Loading, reflect::InvalidTypeId, reflect::InvalidTypeId);
		return Driver.Table.CreateSlot(init);
	}

	SDriveResult Load (std::span<const std::vector<uint8>> Chunks, HAsset Model)
	{
		SDriveResult result;
		result.Slot = Model;
		result.Chunks = CTypeDriver::MakeChunks(Chunks, EAssetTypeIndex::Model);
		SDecodeInput in;
		in.Slot = Model;
		in.Id = Driver.Table.GetId64(Model);
		in.AssetType = EAssetTypeIndex::Model;
		in.Chunks = result.Chunks;
		in.Heap = &CAssetHeap::Get();
		in.Tag = SAssetHeapTag { EAssetHeapClass::Decode, static_cast<uint16>(EAssetTypeIndex::Model), 0u };
		SDecodeOutput out;
		result.Decode = Driver.Decode(GetModelAssetType(), in, out);
		if (result.Decode != EDecodeResult::Ok)
		{
			result.ErrorCode = out.ErrorCode;
			result.ErrorText = out.ErrorText;
			return result;
		}
		SFinalizeContext context;
		context.Slot = Model;
		context.Owner = Model;
		context.Id = in.Id;
		context.AssetType = EAssetTypeIndex::Model;
		context.Manager = this;
		context.ResolveIdFn = &ResolveThunk;
		context.FindSlotFn = &FindSlotThunk;
		void* payload = nullptr;
		result.Finalize = GetModelAssetType().Finalize(context, std::move(out), payload);
		result.ErrorCode = context.ErrorCode;
		result.ErrorText = context.ErrorText;
		result.Payload = payload;
		if (payload != nullptr)
		{
			Payloads.push_back(payload);
		}
		return result;
	}

	~CModelLoad ()
	{
		for (void* payload : Payloads)
		{
			SUnloadContext context;
			GetModelAssetType().Unload(payload, context);
		}
	}

	CTypeDriver Driver;
	std::map<uint64, HAsset> Slots;
	std::vector<void*> Payloads;

private:
	static SAssetId64 ResolveThunk (void* /*Manager*/, const SAssetId& Authored)
	{
		return Authored.Guid.IsValid() ? MakeAssetId64(Authored) : SAssetId64 {};
	}

	static HAsset FindSlotThunk (void* Manager, SAssetId64 Canonical)
	{
		const CModelLoad& load = *static_cast<const CModelLoad*>(Manager);
		const auto found = load.Slots.find(Canonical.Value);
		return found != load.Slots.end() ? found->second : HAsset {};
	}
};


[[nodiscard]] const graphics::SRenderModel& ModelOf (const SDriveResult& Result)
{
	return *static_cast<const graphics::SRenderModel*>(Result.Payload);
}

void PokeLe (std::vector<uint8>& Bytes, uint64 At, uint64 Value, uint32 Width)
{
	ASSERT_LE(At + Width, Bytes.size());
	for (uint32 i = 0u; i < Width; ++i)
	{
		Bytes[At + i] = static_cast<uint8>(Value >> (8u * i));
	}
}

[[nodiscard]] FString ChunkText (std::span<const uint8> Bytes)
{
	return FString(FStringView(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size())));
}
}


TEST(ModelTypeTest, ACookedModelsHandlesNameTheSlotsItsImportsResolveToInAssimpOrder)
{
	FRT_TEST_MEMORY_POOL();
	CModelLoad load;
	const graphics::SMesh meshPayload {};
	const HAsset mesh = load.AddSlot(IdOfLabel(ModelGuid, FlatMeshLabel), EAssetState::Ready, &meshPayload);
	const HAsset own = load.AddSlot(IdOfLabel(ModelGuid, "material:Сталь"), EAssetState::Ready);
	const int failedPlaceholder = 0;   // the Failed material's placeholder payload (opaque to the model)
	const HAsset remapped = load.AddSlot(IdOfLabel(RemapGuid, {}), EAssetState::Failed, &failedPlaceholder);
	const SCookedImport materials[] = {
		{ SGuid {}, MakeSubId("material:Сталь") },     // a material of the model's own file
		{ RemapGuid, 0u },                              // a SubAssets.Remap target (decision 16), whose load failed
		{ SGuid {}, MakeSubId(DefaultMaterialLabel) },  // no slot: the load holds none
	};
	const std::vector<std::vector<uint8>> chunks = { MakeModelHeader(materials) };
	const HAsset model = load.AddModelSlot(ModelGuid);
	const SDriveResult result = load.Load(chunks, model);
	ASSERT_EQ(result.Decode, EDecodeResult::Ok) << result.ErrorText.CStr();
	ASSERT_EQ(result.Finalize, EFinalizeResult::Done) << result.ErrorText.CStr();
	EXPECT_NE(load.Driver.DecodeThread, std::this_thread::get_id()) << "decoded on a worker";

	const graphics::SRenderModel& payload = ModelOf(result);
	EXPECT_EQ(payload.Mesh.Handle, mesh) << "the zero GUID names the model's own mesh:#flat";
	ASSERT_EQ(payload.Materials.size(), 3u);
	EXPECT_EQ(payload.Materials[0].Handle, own) << "a material of its own file, by its label's sub-id";
	EXPECT_EQ(payload.Materials[1].Handle, remapped)
		<< "the Remap target's slot, Failed: it serves its Failed placeholder";
	EXPECT_EQ(load.Driver.Table.GetPayload(payload.Materials[1].Handle), &failedPlaceholder);
	EXPECT_TRUE(payload.Materials[2].IsNull()) << "an import naming no slot is a null handle";
	EXPECT_EQ(GetModelAssetType().GetReloadCost(result.Payload), 3u * sizeof(SMaterialHandle));
}

TEST(ModelTypeTest, AModelWhoseMeshNamesNoSlotOfItsLoadFailsAndOneWithNoMaterialHasAnEmptyList)
{
	FRT_TEST_MEMORY_POOL();
	CModelLoad load;
	const std::vector<std::vector<uint8>> chunks = { MakeModelHeader({}) };
	const HAsset model = load.AddModelSlot(ModelGuid);
	const SDriveResult failed = load.Load(chunks, model);
	ASSERT_EQ(failed.Decode, EDecodeResult::Ok) << failed.ErrorText.CStr();
	EXPECT_EQ(failed.Finalize, EFinalizeResult::Failed);
	EXPECT_EQ(failed.ErrorCode, ExpectedFailure);
	EXPECT_TRUE(failed.ErrorText.Contains("its mesh")) << failed.ErrorText.CStr();

	(void)load.AddSlot(IdOfLabel(ModelGuid, FlatMeshLabel), EAssetState::Failed);
	const SDriveResult empty = load.Load(chunks, model);
	ASSERT_EQ(empty.Finalize, EFinalizeResult::Done) << "a Failed mesh's slot is taken: " << empty.ErrorText.CStr();
	EXPECT_TRUE(ModelOf(empty).Materials.empty());
	EXPECT_EQ(ModelOf(empty).Mesh.Handle, load.Slots.at(IdOfLabel(ModelGuid, FlatMeshLabel).Value));
	EXPECT_EQ(GetModelAssetType().GetReloadCost(empty.Payload), 0u);
}

TEST(ModelTypeTest, AnImportWhoseSlotIsOfAnotherTypeThanItsRoleFailsTheModelNamingIt)
{
	FRT_TEST_MEMORY_POOL();
	const reflect::TypeId meshType = assets::detail::TRefTypeIds<graphics::SMesh>::GetType();
	const reflect::TypeId materialType = assets::detail::TRefTypeIds<graphics::SMaterial>::GetType();
	ASSERT_NE(meshType, reflect::InvalidTypeId);
	ASSERT_NE(materialType, reflect::InvalidTypeId);
	const graphics::SMesh meshPayload {};

	// A material import naming the model's own mesh:#flat (an in-range index of a malformed table): the GPU scene would read
	// the mesh's payload as an SMaterial.
	{
		CModelLoad load;
		(void)load.AddSlot(IdOfLabel(ModelGuid, FlatMeshLabel), EAssetState::Ready, &meshPayload, meshType);
		const SCookedImport materials[] = { { SGuid {}, MakeSubId(FlatMeshLabel) } };
		const std::vector<std::vector<uint8>> chunks = { MakeModelHeader(materials) };
		const SDriveResult result = load.Load(chunks, load.AddModelSlot(ModelGuid));
		ASSERT_EQ(result.Decode, EDecodeResult::Ok) << result.ErrorText.CStr();
		EXPECT_EQ(result.Finalize, EFinalizeResult::Failed) << "a model whose material handle names its mesh's slot";
		EXPECT_EQ(result.ErrorCode, ExpectedFailure);
		EXPECT_TRUE(
			result.ErrorText.Contains("its material 0 (import 1:")
			&& result.ErrorText.Contains("frt.Mesh, not frt.Material"))
			<< result.ErrorText.CStr();
	}
	// The mesh import naming a material.
	{
		CModelLoad load;
		const int materialPayload = 0;
		(void)load.AddSlot(IdOfLabel(ModelGuid, FlatMeshLabel), EAssetState::Ready, &materialPayload, materialType);
		const std::vector<std::vector<uint8>> chunks = { MakeModelHeader({}) };
		const SDriveResult result = load.Load(chunks, load.AddModelSlot(ModelGuid));
		EXPECT_EQ(result.Finalize, EFinalizeResult::Failed);
		EXPECT_TRUE(
			result.ErrorText.Contains("its mesh (import 0:") && result.ErrorText.Contains("frt.Material, not frt.Mesh"))
			<< result.ErrorText.CStr();
	}
	// Each of the right type finalizes.
	{
		CModelLoad load;
		const HAsset mesh =
			load.AddSlot(IdOfLabel(ModelGuid, FlatMeshLabel), EAssetState::Ready, &meshPayload, meshType);
		const HAsset material =
			load.AddSlot(IdOfLabel(ModelGuid, "material:a"), EAssetState::Ready, nullptr, materialType);
		const SCookedImport materials[] = { { SGuid {}, MakeSubId("material:a") } };
		const std::vector<std::vector<uint8>> chunks = { MakeModelHeader(materials) };
		const SDriveResult result = load.Load(chunks, load.AddModelSlot(ModelGuid));
		ASSERT_EQ(result.Finalize, EFinalizeResult::Done) << result.ErrorText.CStr();
		EXPECT_EQ(ModelOf(result).Mesh.Handle, mesh);
		ASSERT_EQ(ModelOf(result).Materials.size(), 1u);
		EXPECT_EQ(ModelOf(result).Materials[0].Handle, material);
	}
}

TEST(ModelTypeTest, EachMalformedFieldOfTheHeaderOrOfTheChunkSetIsRefusedByDecode)
{
	FRT_TEST_MEMORY_POOL();
	CModelLoad load;
	const SCookedImport materials[] = {
		{ SGuid {}, MakeSubId("material:a") },
		{ SGuid {}, MakeSubId(DefaultMaterialLabel) }
	};
	const std::vector<uint8> good = MakeModelHeader(materials);
	SCookedContainerView container;
	FString error;
	ASSERT_TRUE(ReadCookedContainer(good, container, error)) << error.CStr();
	const uint32 payload = container.PayloadOffset;

	struct SCase
	{
		const char* What;
		std::vector<std::vector<uint8>> Chunks;
		const char* Needle;
	};
	std::vector<SCase> cases;
	const auto with = [&] (const char* What, const char* Needle, auto&& Edit)
	{
		SCase& c = cases.emplace_back(SCase { What, { good }, Needle });
		Edit(c.Chunks);
	};
	with("no chunk at all", "has no header chunk", [] (auto& C) { C.clear(); });
	with("an empty Header chunk", "has no header chunk", [] (auto& C) { C[0].clear(); });
	with("a Header that is no container", "no cooked model", [] (auto& C) { C[0].assign(64u, 0x42u); });
	with("a mesh's Header", "no cooked model", [] (auto& C)
	{
		SCookedMesh mesh;
		C[0].clear();
		EXPECT_TRUE(WriteCookedMesh(mesh, C[0]));   // an empty mesh: no bulk chunk to read
	});
	with(
		"another payload layout version", "no cooked model",
		[] (auto& C) { PokeLe(C[0], 6u, ModelTypeVersion + 1u, 2u); });
	with(
		"the mesh's import outside the table", "no cooked model",
		[&] (auto& C) { PokeLe(C[0], payload + 0u, 9u, 4u); });
	with(
		"a material's import outside the table", "no cooked model",
		[&] (auto& C) { PokeLe(C[0], payload + 12u, 3u, 4u); });
	with(
		"a material count the payload's size does not hold", "no cooked model",
		[&] (auto& C) { PokeLe(C[0], payload + 4u, 3u, 4u); });
	with("a node table", "no cooked model", [&] (auto& C) { PokeLe(C[0], payload + 16u, 1u, 4u); });
	with("a bulk chunk", "a model has none", [] (auto& C) { C.push_back(std::vector<uint8>(16u, 0u)); });

	const HAsset model = load.AddModelSlot(ModelGuid);
	(void)load.AddSlot(IdOfLabel(ModelGuid, FlatMeshLabel), EAssetState::Ready);
	for (SCase& c : cases)
	{
		SCOPED_TRACE(c.What);
		const SDriveResult result = load.Load(c.Chunks, model);
		EXPECT_EQ(result.Decode, EDecodeResult::Failed);
		EXPECT_EQ(result.ErrorCode, ExpectedFailure);
		EXPECT_TRUE(result.ErrorText.Contains(c.Needle)) << result.ErrorText.CStr();
	}
	const std::vector<std::vector<uint8>> control = { good };
	EXPECT_EQ(load.Load(control, model).Finalize, EFinalizeResult::Done) << "the unmutated model loads";
}

TEST(ModelTypeTest, ThePlaceholdersAreAModelWithNoMeshAndNoMaterialAndItsSlotsAreCpuData)
{
	const auto* const loading = static_cast<const graphics::SRenderModel*>(
		GetModelAssetType().GetPlaceholder(EPlaceholder::Loading, reflect::InvalidTypeId, reflect::InvalidTypeId));
	const auto* const failed = static_cast<const graphics::SRenderModel*>(
		GetModelAssetType().GetPlaceholder(EPlaceholder::Failed, reflect::InvalidTypeId, reflect::InvalidTypeId));
	ASSERT_NE(loading, nullptr);
	EXPECT_EQ(loading, failed) << "Loading and Failed alike (decision 36)";
	EXPECT_TRUE(loading->Mesh.IsNull());
	EXPECT_TRUE(loading->Materials.empty());
	EXPECT_EQ(GetModelAssetType().GetPool(), nullptr);
	EXPECT_EQ(GetModelAssetType().GetInfo().Name, ModelTypeName);
	EXPECT_EQ(GetModelAssetType().GetInfo().TypeVersion, ModelTypeVersion);
	EXPECT_EQ(GetModelAssetType().GetInfo().Runtime, &GetModelAssetType());
	EXPECT_EQ(GetModelAssetType().GetReloadCost(nullptr), 0u);
}


// ---------------- In a streamable manager, with the real frt.Mesh ----------------


namespace
{
// A cooked mesh of one quad (4 vertices, 6 indices) with its RT stream: Header, Vertices, Indices, RtVertices.
std::vector<FString> QuadMeshChunks ()
{
	SCookedMesh mesh;
	mesh.VertexCount = 4u;
	mesh.IndexCount = 6u;
	mesh.RtLayout = ERtVertexLayout::Rt28;
	mesh.Flags = MeshFlagHasRtStream;
	graphics::SMeshSection& section = mesh.Sections.emplace_back();
	section.IndexCount = 6u;
	section.VertexCount = 4u;
	std::vector<uint8> header;
	EXPECT_TRUE(WriteCookedMesh(mesh, header));
	std::vector<uint8> indices(24u);
	const uint32 quad[6] = { 0u, 1u, 2u, 0u, 2u, 3u };
	std::memcpy(indices.data(), quad, sizeof(quad));
	return {
		ChunkText(header), ChunkText(std::vector<uint8>(4u * SVertexBytes, 0x11u)), ChunkText(indices),
		ChunkText(std::vector<uint8>(4u * SRtVertexBytes, 0x22u))
	};
}

// The model's Pool's Cached slots evicted by that pool: TrimPool in dev; Release has no such seam, so the same walk from
// that pool's budget pressure in a Pump's step 8 (StreamableTransientTest's EvictDependencies).
void EvictMeshes (test::CStreamableTestWorld& World, CRecordingGeometryPool& Pool)
{
#if FRT_WITH_DEV_TOOLS
	(void)World.Engine().TrimPool(Pool, ~0ull, ETrimReason::Budget);
#else
	Pool.Budget = 0u;
	World.Pump();
	Pool.Budget = ~0ull;
#endif
}
}


TEST(
	ModelTypeTest,
	InAManagerItsHandlesResolveAFailedMaterialServesItsPlaceholderAndACachedModelWhoseMeshWasEvictedLoadsAgainInItsSlot)
{
	FRT_TEST_MEMORY_POOL();
	CRecordingGeometryPool pool;
	CScopedGeometryPool installed(pool);
	test::CStreamableTestWorld world;
	// frt.Mesh's and frt.Model's loaders beside the world's test types (the world's registry is its own, not the process's).
	const EAssetTypeIndex meshType = world.Types.Registry.Register(GetMeshAssetType().GetInfo());
	const EAssetTypeIndex modelType = world.Types.Registry.Register(GetModelAssetType().GetInfo());
	ASSERT_NE(meshType, EAssetTypeIndex::Invalid);
	ASSERT_NE(modelType, EAssetTypeIndex::Invalid);
	world.Engine().RegisterPool(pool);

	// The model names its mesh as the Model builder does, by a zero GUID ("this asset") and its label's sub-id. The catalog
	// hands out the model's and the mesh's SAssetIds (the SAssetId form of CFakeCatalog::Add, as CRegistryCatalog's
	// FindAssetId does, M9a's S0 amendment O20), so the model's slot carries its GUID and Finalize resolves the import to
	// its own mesh:#flat through that GUID: frt.Model, as the data types' ResolveCookedImports, puts its slot's GUID in a
	// zero GUID's place and asks ResolveId for {GUID, SubId}. The manager's own answer to {SGuid{}, SubId}, which frt.Model
	// asks only for a slot without a GUID, is StreamableSelfImportTest's.
	const SAssetId64 modelId = IdOfLabel(ModelGuid, {});
	const SAssetId64 meshId = IdOfLabel(ModelGuid, FlatMeshLabel);
	const SAssetId64 good = test::TestId(31u);
	const SAssetId64 broken = test::TestId(32u);
	SCookedModel model;
	model.Imports = {
		{ SGuid {}, MakeSubId(FlatMeshLabel) },
		{ test::TestGuid(31u), 0u },
		{ test::TestGuid(32u), 0u }
	};
	model.MaterialImports = { 1u, 2u };
	std::vector<uint8> header;
	ASSERT_TRUE(WriteCookedModel(model, header));
	const reflect::TypeId materialType = assets::detail::FindRefTypeId("frt.Material");
	world.Catalog.Add(
		SAssetId { ModelGuid, MakeSubId(FlatMeshLabel) }, meshType, assets::detail::FindRefTypeId(MeshTypeName),
		"/Project/Test/Model.gltf#mesh:#flat");
	world.AddChunks(meshId, QuadMeshChunks());
	world.AddAsset(good, test::STestAssetTypes::BlobIndex, { "a material" }, EChunkCodec::None, materialType);
	world.AddAsset(
		broken, test::STestAssetTypes::BlobIndex, { "fail-decode: a material that does not load" }, EChunkCodec::None,
		materialType);
	world.Catalog.Add(
		SAssetId { ModelGuid, 0u }, modelType, assets::detail::FindRefTypeId(ModelTypeName),
		"/Project/Test/Model.gltf");
	world.AddChunks(modelId, { ChunkText(header) });
	world.Catalog.AddHardDependency(modelId, meshId);
	world.Catalog.AddHardDependency(modelId, good);
	world.Catalog.AddHardDependency(modelId, broken);
	// On every exit, a failed ASSERT's early return included: the pool leaves the world before the world shuts down (else
	// the world's teardown unloads into a pool still registered and the run stops there), and the streams the pool kept,
	// blocks of the world's heap, go with the world.
	struct SShutDownOnExit
	{
		test::CStreamableTestWorld& World;
		CRecordingGeometryPool& Pool;
		~SShutDownOnExit ()
		{
			World.Engine().UnregisterPool(Pool);
			World.ShutDown();
			Pool.Admits.clear();
		}
	} const shutDownOnExit { world, pool };

	HAsset modelSlot;
	HAsset oldMesh;
	{
		CStreamableHandle first = world.Get().Request(std::span<const SAssetId64>(&modelId, 1u));
		ASSERT_TRUE(first.WaitUntilComplete(10.0));
		modelSlot = world.Table.Find(modelId);
		oldMesh = world.Table.Find(meshId);
		ASSERT_EQ(world.StateOf(modelSlot), EAssetState::Ready);
		ASSERT_EQ(world.StateOf(oldMesh), EAssetState::Ready);
		ASSERT_EQ(world.Table.GetAssetId(modelSlot).Guid, ModelGuid)
			<< "the slot carries the GUID the catalog hands out";
		const auto& payload = *static_cast<const graphics::SRenderModel*>(assets::detail::GetPayload(modelSlot));
		EXPECT_EQ(payload.Mesh.Handle, oldMesh) << "the zero GUID names the model's own mesh:#flat";
		{
			const TAssetPtr<graphics::SMesh> mesh = payload.Mesh.Resolve();
			ASSERT_TRUE(mesh.IsReady());
			EXPECT_EQ(mesh.Get(), assets::detail::GetPayload(oldMesh)) << "the handle resolves to the mesh's payload";
			EXPECT_EQ(mesh.Get()->Vertices.size(), 4u);
			EXPECT_EQ(mesh.Get()->Indices.size(), 6u);
		}
		ASSERT_EQ(payload.Materials.size(), 2u);
		EXPECT_EQ(payload.Materials[0].Handle, world.Table.Find(good));
		EXPECT_EQ(world.StateOf(payload.Materials[0].Handle), EAssetState::Ready);
		EXPECT_EQ(payload.Materials[1].Handle, world.Table.Find(broken));
		EXPECT_EQ(world.StateOf(payload.Materials[1].Handle), EAssetState::Failed);
		EXPECT_EQ(assets::detail::GetPayload(payload.Materials[1].Handle), &world.Types.Blob.GetFailed())
			<< "the Failed material's handle serves its Failed placeholder";
		ASSERT_EQ(pool.Admits.size(), 1u) << "the mesh was admitted to the installed pool at its Finalize";
		EXPECT_EQ(pool.Admits[0].Owner, oldMesh);
		EXPECT_EQ(assets::detail::GetContentVersion(modelSlot), 1u);
	}
	world.Pump();
	ASSERT_EQ(world.StateOf(modelSlot), EAssetState::Cached);
	ASSERT_EQ(world.StateOf(oldMesh), EAssetState::Cached);

	EvictMeshes(world, pool);
	EXPECT_FALSE(world.Table.IsLive(oldMesh)) << "the mesh's pool evicted it";
	ASSERT_EQ(pool.Removes.size(), 1u);
	EXPECT_EQ(pool.Removes[0], oldMesh);
	ASSERT_EQ(world.StateOf(modelSlot), EAssetState::Cached) << "the model is CpuData's, not that pool's";

	CStreamableHandle again = world.Get().Request(std::span<const SAssetId64>(&modelId, 1u));
	EXPECT_FALSE(again.IsComplete()) << "not revived in place: its payload names the mesh's old slot (decision 2)";
	EXPECT_EQ(again.GetSlot(), modelSlot) << "its own slot";
	ASSERT_TRUE(again.WaitUntilComplete(10.0));
	const HAsset newMesh = world.Table.Find(meshId);
	ASSERT_TRUE(newMesh.IsValid());
	EXPECT_NE(newMesh, oldMesh);
	EXPECT_EQ(world.StateOf(modelSlot), EAssetState::Ready);
	const auto& reloaded = *static_cast<const graphics::SRenderModel*>(assets::detail::GetPayload(modelSlot));
	EXPECT_EQ(reloaded.Mesh.Handle, newMesh) << "its new Finalize names the mesh's new slot";
	EXPECT_EQ(assets::detail::GetContentVersion(modelSlot), 2u) << "ContentVersion + 1";
	ASSERT_EQ(pool.Admits.size(), 2u);
	EXPECT_EQ(pool.Admits[1].Owner, newMesh) << "the mesh made again was admitted again";
	world.Handles.push_back(std::move(again));
	world.Pump();
}


// ---------------- The Model builder's output (dev builds) ----------------


namespace
{
class ModelTypeBuilderTest : public test::models::CModelProjectTest
{};
}


TEST_F(ModelTypeBuilderTest, WhatTheModelBuilderMakesOfDuckDecodesIntoItsMeshAndItsTwoMaterialsInAssimpOrder)
{
	CopyDemo("Models/Duck/Duck.gltf", "Качка/Duck.gltf");
	CopyDemo("Models/Duck/Duck0.bin", "Качка/Duck0.bin");
	CopyDemo("Models/Duck/DuckCM.png", "Качка/DuckCM.png");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 duck = IdOf("/Project/Качка/Duck.gltf");
	FString failure;
	ASSERT_EQ(Build(service, duck, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> values = ValuesOf(service, duck);
	ASSERT_EQ(values.size(), 1u) << "a model is its Header alone";

	FRT_TEST_MEMORY_POOL();
	CModelLoad load;
	const HAsset mesh = load.AddSlot(IdOfLabel(ModelGuid, FlatMeshLabel), EAssetState::Ready);
	const HAsset blinn = load.AddSlot(IdOfLabel(ModelGuid, "material:blinn3-fx"), EAssetState::Ready);
	const HAsset appended = load.AddSlot(IdOfLabel(ModelGuid, DefaultMaterialLabel), EAssetState::Ready);
	const SDriveResult result = load.Load(values, load.AddModelSlot(ModelGuid));
	ASSERT_EQ(result.Decode, EDecodeResult::Ok) << result.ErrorText.CStr();
	ASSERT_EQ(result.Finalize, EFinalizeResult::Done) << result.ErrorText.CStr();
	const graphics::SRenderModel& payload = ModelOf(result);
	EXPECT_EQ(payload.Mesh.Handle, mesh);
	ASSERT_EQ(payload.Materials.size(), 2u) << "Duck's one glTF material and Assimp's appended default";
	EXPECT_EQ(payload.Materials[0].Handle, blinn);
	EXPECT_EQ(payload.Materials[1].Handle, appended) << "the appended default last (decision 10)";
}
