// Transient deduplication through SRenderModel::FromMesh (Graphics/Model.h; AssetManager-Design §8.14, §14.3; M9b decisions
// 19-22; piece DT) over Core's frt.Mesh, frt.Model and frt.Material types (Graphics/ModelTestWorld.h) and, not in Headless,
// the GPU scene over the fake geometry device (Graphics/GpuSceneWorld.h and GpuSceneTestAccess.h, read only). Invariants:
// - Two FromMesh calls of equal streams and sections share one mesh slot - RegisterTransient's deduplication, confirmed byte
//   for byte - whatever their materials: two materials make two model slots over it, one material one model slot, and no
//   material the one transient default SMaterial{} every such call shares (Demo's Sphere and Light 1; decision 22).
// - Equal streams with another section table are another mesh: the mesh's identity hashes its streams alone (decision 20),
//   so the two collide, and the second registers apart with one collision line in dev builds; its model, which differs from
//   the first's only by that mesh slot, registers apart with no line of its own.
// - Sharing changes no payload (decision 21): a MakeMesh output kept by value, whose blocks the shared payload adopted, and the
//   payload itself keep every byte the first call made.
// - The GPU scene keys its entries by the model's slot (decision 21): two entities of one shared model are one entry and one
//   GPU use; two models of one shared mesh are two entries over one mesh, written once - one buffer set, published once.
// - The held rule (decisions 19, 21): a world of FromMesh models dropped and built again registers every mesh, model and
//   default material anew whether or not a Pump runs between, and the pool counts each transient mesh's use again
//   (UsedTransient rises by the world's distinct meshes), the two orders alike.
// - DISABLED_RegistrationCost: decision 37's one-off dedupe figure (µs per FromMesh, distinct and identical, and the kept
//   registration's bytes per transient), run alone on request, never a guard.
// How each was seen failing: in the piece's result (M9a's RegisterTransient, or the mutation named there).
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

#include "Graphics/ModelTestWorld.h"
#if !defined(FRT_HEADLESS)
#include "Graphics/GpuSceneWorld.h"
#endif
#include "Log/LogCapture.h"

#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MaterialType.h"
#include "Engine/AssetStage.h"
#include "Graphics/Mesh.h"
#include "Graphics/MeshGeneration.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Material.h"

using namespace frt;
using namespace frt::assets;


namespace
{
using graphics::SMesh;
using graphics::SRenderModel;

// Demo's Sphere and Light 1 (DemoGame.cpp: GenerateSphere(.3f, 30u, 30u)).
SMesh MakeSphere ()
{
	return graphics::mesh::GenerateSphere(.3f, 30u, 30u);
}

// A transient material of roughness Roughness under identity Identity (frt.Material's transient chunk), Ready on return.
TAssetPtr<graphics::SMaterial> MakeTestMaterial (CStreamableManager& Manager, float Roughness, uint64 Identity)
{
	graphics::SMaterial material;
	material.Roughness = Roughness;
	const SAssetHeapBlock chunk = MakeTransientMaterialChunk(material);
	CStreamableHandle handle = CAssetStage::RegisterTransient(
		Manager, SDerivedIdentity { "TransientDedupeTest", Identity }, FStringView("frt.Material"),
		std::span<const SAssetHeapBlock>(&chunk, 1u));
	return handle.Get<graphics::SMaterial>(0u);
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Needle)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Needle) ? 1u : 0u;
	}
	return count;
}

template <typename T>
std::vector<uint8> BytesOf (const TAssetSpan<T>& Span)
{
	const uint8* const data = reinterpret_cast<const uint8*>(Span.Data);
	return std::vector<uint8>(data, data + uint64 { Span.size() } * sizeof(T));
}
}


// Decision 22 on Demo's pair: two GenerateSphere(.3f, 30u, 30u) with two materials are one mesh slot and two model slots;
// with one material they are one model slot too. Seen failing at M9a's RegisterTransient (two mesh slots).
TEST(TransientDedupeTest, TwoEqualMeshesShareOneMeshSlotAndOneMaterialMakesThemOneModel)
{
	FRT_TEST_MEMORY_POOL();
	test::CModelTestWorld world;
	const TAssetPtr<graphics::SMaterial> light = MakeTestMaterial(world.World.Get(), 0.25f, 1u);
	const TAssetPtr<graphics::SMaterial> other = MakeTestMaterial(world.World.Get(), 0.75f, 2u);
	ASSERT_TRUE(light.IsReady() && other.IsReady());
	const TAssetPtr<SRenderModel> lit = SRenderModel::FromMesh(MakeSphere(), light);
	const TAssetPtr<SRenderModel> shaded = SRenderModel::FromMesh(MakeSphere(), other);
	const TAssetPtr<SRenderModel> litAgain = SRenderModel::FromMesh(MakeSphere(), light);
	ASSERT_TRUE(lit.IsReady() && shaded.IsReady() && litAgain.IsReady());
	EXPECT_EQ(lit->Mesh.Handle, shaded->Mesh.Handle) << "one mesh slot for equal streams and sections";
	EXPECT_NE(lit.GetSlot(), shaded.GetSlot()) << "two materials: two models";
	EXPECT_EQ(lit->Materials[0].Handle, light.GetSlot());
	EXPECT_EQ(shaded->Materials[0].Handle, other.GetSlot());
	EXPECT_EQ(litAgain.GetSlot(), lit.GetSlot()) << "the same mesh and material: one model";
	EXPECT_EQ(world.World.CountOf(lit->Mesh.Handle, ESlotCount::Private), 2u)
		<< "held by the two models it is imported by";
}

// Decision 19 on the default material: FromMesh with no material registers SMaterial{}, one slot for every call while one
// is held - two meshes, one default - and two calls of one mesh with no material are one model (the Sphere and the portal
// quad share the default; only the live-slot count shows it). Seen failing at M9a's RegisterTransient (a default per call).
TEST(TransientDedupeTest, EveryFromMeshWithoutAMaterialSharesOneDefaultMaterial)
{
	FRT_TEST_MEMORY_POOL();
	test::CModelTestWorld world;
	const uint32 liveBefore = world.World.Table.GetLiveCount();
	const TAssetPtr<SRenderModel> sphere = SRenderModel::FromMesh(MakeSphere());
	const TAssetPtr<SRenderModel> cube = SRenderModel::FromMesh(graphics::mesh::GenerateCube(Vector3f(1.f), 1u));
	const TAssetPtr<SRenderModel> sphereAgain = SRenderModel::FromMesh(MakeSphere());
	ASSERT_TRUE(sphere.IsReady() && cube.IsReady() && sphereAgain.IsReady());
	ASSERT_EQ(sphere->Materials.size(), 1u);
	EXPECT_EQ(sphere->Materials[0].Handle, cube->Materials[0].Handle) << "one default material";
	EXPECT_EQ(sphereAgain.GetSlot(), sphere.GetSlot()) << "the same mesh with the default: one model";
	EXPECT_EQ(world.World.Table.GetLiveCount(), liveBefore + 5u) << "two meshes, two models, one default material";
}

// Decision 20: the mesh's identity hashes its streams, not its sections, so equal streams with another section table share
// an identity; decision 19's byte comparison tells them apart - two mesh slots, one collision line (dev builds) - and the
// second model, whose only difference is that mesh slot, registers apart with no line. Seen failing with the comparison
// removed (one mesh slot, the second section table lost).
TEST(TransientDedupeTest, EqualStreamsWithAnotherSectionTableAreTwoMeshSlotsAndOneCollisionLine)
{
	FRT_TEST_MEMORY_POOL();
	test::CModelTestWorld world;
	test::CLogCapture capture;
	SMesh twoSections = test::CModelTestWorld::MakeSectionedMesh(2u);
	SMesh oneSection = twoSections;   // the same stream blocks, another section table
	graphics::SMeshSection all;
	all.IndexCount = static_cast<uint32>(oneSection.Indices.size());
	all.VertexCount = static_cast<uint32>(oneSection.Vertices.size());
	SAssetHeapBlock block =
		CAssetHeap::Get().Allocate(sizeof(all), 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
	std::memcpy(block.GetData(), &all, sizeof(all));
	oneSection.Sections = MakeAssetSpan<graphics::SMeshSection>(block, 0u, 1u);
	const TAssetPtr<SRenderModel> first = SRenderModel::FromMesh(std::move(twoSections));
	const TAssetPtr<SRenderModel> second = SRenderModel::FromMesh(std::move(oneSection));
	ASSERT_TRUE(first.IsReady() && second.IsReady());
	EXPECT_NE(first->Mesh.Handle, second->Mesh.Handle) << "two mesh slots";
	EXPECT_EQ(world.World.Table.GetId64(first->Mesh.Handle), world.World.Table.GetId64(second->Mesh.Handle))
		<< "one identity";
	EXPECT_EQ(test::CModelTestWorld::GetSectionCount(*first.Get()), 2u);
	EXPECT_EQ(test::CModelTestWorld::GetSectionCount(*second.Get()), 1u) << "each keeps its own section table";
	EXPECT_NE(first.GetSlot(), second.GetSlot()) << "two models";
	EXPECT_EQ(CountLines(capture, "transient identity collision: FromMesh "), FRT_WITH_DEV_TOOLS ? 1u : 0u)
		<< "the mesh's";
	EXPECT_EQ(CountLines(capture, "transient identity collision"), FRT_WITH_DEV_TOOLS ? 1u : 0u)
		<< "and none for the model";
}

// Decision 21: a payload is never changed once loaded, shared or not. A MakeMesh output kept by value - whose stream blocks
// the first call's payload adopted - keeps the generator's bytes, and the payload the second, identical call shares keeps
// every byte it had after the first call (its streams the generator's, its sections FromMesh's derived ones).
TEST(TransientDedupeTest, SharingLeavesAMakeMeshOutputKeptByValueAndTheSharedPayloadUntouched)
{
	FRT_TEST_MEMORY_POOL();
	test::CModelTestWorld world;
	const SMesh kept = MakeSphere();
	const std::vector<uint8> vertices = BytesOf(kept.Vertices);
	const std::vector<uint8> indices = BytesOf(kept.Indices);
	const std::vector<uint8> sections = BytesOf(kept.Sections);
	SMesh firstCopy = kept;
	SMesh secondCopy = kept;
	const TAssetPtr<SRenderModel> first = SRenderModel::FromMesh(std::move(firstCopy));
	ASSERT_TRUE(first.IsReady());
	const TAssetPtr<SMesh> payload = first->Mesh.Resolve();
	ASSERT_TRUE(payload.IsReady());
	EXPECT_EQ(BytesOf(payload->Vertices), vertices) << "the payload's vertices are the generator's";
	EXPECT_EQ(BytesOf(payload->Indices), indices);
	const std::vector<uint8> payloadSections = BytesOf(payload->Sections);
	const std::vector<uint8> payloadRt = BytesOf(payload->RtVertices);
	const SMesh* const before = payload.Get();
	const TAssetPtr<SRenderModel> second = SRenderModel::FromMesh(std::move(secondCopy));
	ASSERT_TRUE(second.IsReady());
	ASSERT_EQ(second->Mesh.Handle, first->Mesh.Handle) << "shared";
	EXPECT_EQ(second->Mesh.Resolve().Get(), before) << "the same payload, not a new one";
	EXPECT_EQ(BytesOf(kept.Vertices), vertices) << "the caller's mesh keeps the generator's bytes";
	EXPECT_EQ(BytesOf(kept.Indices), indices);
	EXPECT_EQ(BytesOf(kept.Sections), sections);
	EXPECT_EQ(BytesOf(payload->Vertices), vertices) << "the shared payload keeps every byte";
	EXPECT_EQ(BytesOf(payload->Indices), indices);
	EXPECT_EQ(BytesOf(payload->Sections), payloadSections);
	EXPECT_EQ(BytesOf(payload->RtVertices), payloadRt);
}


#if !defined(FRT_HEADLESS)
namespace
{
using test::CGpuSceneTestAccess;
using test::CGpuSceneWorld;
using test::InstanceOf;
}


// Decision 21 in the GPU scene, keyed by the model's slot: two entities of one shared model are one entry and one GPU use of
// its mesh; a second model of that mesh (another material) is a second entry, and the mesh is written once - one buffer set,
// published once - with one use per entry. Seen failing at M9a's RegisterTransient (two meshes used and published).
TEST(TransientDedupeTest, EntitiesOfOneSharedModelAreOneSceneEntryAndASharedMeshIsWrittenOnce)
{
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world;
	const TAssetPtr<graphics::SMaterial> light = test::MakeMaterial(world, 0.25f, 1u);
	const TAssetPtr<SRenderModel> sphere = SRenderModel::FromMesh(MakeSphere());
	const TAssetPtr<SRenderModel> sphereAgain = SRenderModel::FromMesh(MakeSphere());
	const TAssetPtr<SRenderModel> lit = SRenderModel::FromMesh(MakeSphere(), light);
	ASSERT_TRUE(sphere.IsReady() && sphereAgain.IsReady() && lit.IsReady());
	ASSERT_EQ(sphereAgain.GetSlot(), sphere.GetSlot());
	const HAsset mesh = sphere->Mesh.Handle;
	ASSERT_EQ(lit->Mesh.Handle, mesh);

	const graphics::SSceneInstance two[] = { InstanceOf(sphere, 1u), InstanceOf(sphereAgain, 2u) };
	ASSERT_TRUE(world.FramesUntilDrawn(two, 2u));
	EXPECT_EQ(CGpuSceneTestAccess::ModelEntryCount(world.Scene), 1u) << "two entities of one model: one entry";
	EXPECT_EQ(world.Scene.GetGeometry().GetSlotState(mesh).Uses, 1u) << "one GPU use";

	const graphics::SSceneInstance three[] = {
		InstanceOf(sphere, 1u), InstanceOf(sphereAgain, 2u), InstanceOf(lit, 3u)
	};
	ASSERT_TRUE(world.FramesUntilDrawn(three, 3u));
	EXPECT_EQ(CGpuSceneTestAccess::ModelEntryCount(world.Scene), 2u) << "two models: two entries";
	EXPECT_EQ(CGpuSceneTestAccess::ModelEntry(world.Scene, lit.GetSlot()).Mesh, mesh);
	EXPECT_EQ(world.Scene.GetGeometry().GetSlotState(mesh).Uses, 2u) << "one use per entry";
	const SGeometryPoolStats stats = world.Stats();
	EXPECT_EQ(stats.Used, 1u);
	EXPECT_EQ(stats.UsedTransient, 1u);
	EXPECT_EQ(stats.Published, 1u) << "the sphere published once";
	EXPECT_EQ(stats.BuffersCreated, 3u) << "one buffer set";
	EXPECT_EQ(world.Device.Sets.size(), 1u) << "written once";
	EXPECT_EQ(world.Device.Violations, 0u);
}

// Decisions 19 and 21's held rule end to end: a world of FromMesh models (Demo's pair over one sphere, with and without a
// material, and a cube) drawn, then dropped and built again - with no Pump between, as both hosts rebuild, and with one -
// registers every mesh, model and default material in a new slot (the dropped world's are doomed, so none is shared), and
// the pool counts each of the world's distinct transient meshes used again; both orders alike. Seen failing with every
// candidate counted as held (the rebuild shared the doomed slots: UsedTransient did not rise).
TEST(TransientDedupeTest, AWorldDroppedAndBuiltAgainUsesEveryTransientMeshAgainWithOrWithoutAPumpBetween)
{
	struct SWorld
	{
		std::vector<TAssetPtr<SRenderModel>> Models;
		std::vector<graphics::SSceneInstance> Instances;
	};
	uint32 risen[2] = {};
	for (const bool bPumpBetween : { false, true })
	{
		SCOPED_TRACE(bPumpBetween ? "one Pump between" : "no Pump between");
		FRT_TEST_MEMORY_POOL();
		CGpuSceneWorld world;
		const TAssetPtr<graphics::SMaterial> light = test::MakeMaterial(world, 0.25f, 1u);   // the world's load set holds it
		const auto build = [&]
		{
			SWorld built;
			built.Models.push_back(SRenderModel::FromMesh(MakeSphere()));
			built.Models.push_back(SRenderModel::FromMesh(MakeSphere(), light));
			built.Models.push_back(SRenderModel::FromMesh(graphics::mesh::GenerateCube(Vector3f(1.f), 1u), light));
			for (size_t i = 0u; i < built.Models.size(); ++i)
			{
				built.Instances.push_back(InstanceOf(built.Models[i], i + 1u));
			}
			return built;
		};
		SWorld first = build();
		ASSERT_TRUE(world.FramesUntilDrawn(first.Instances, 3u));
		const uint32 usedBefore = world.Stats().UsedTransient;
		EXPECT_EQ(usedBefore, 2u) << "two distinct transient meshes";
		const HAsset oldMesh = first.Models[0]->Mesh.Handle;
		const HAsset oldDefault = first.Models[0]->Materials[0].Handle;
		std::vector<HAsset> oldModels;
		for (const TAssetPtr<SRenderModel>& model : first.Models)
		{
			oldModels.push_back(model.GetSlot());
		}
		first.Models.clear();   // the world drops
		first.Instances.clear();
		if (bPumpBetween)
		{
			world.World().Pump();
		}
		SWorld second = build();
		for (size_t i = 0u; i < second.Models.size(); ++i)
		{
			ASSERT_TRUE(second.Models[i].IsReady());
			EXPECT_NE(second.Models[i].GetSlot(), oldModels[i]) << "model " << i << ": a new slot";
		}
		EXPECT_NE(second.Models[0]->Mesh.Handle, oldMesh) << "a new mesh slot";
		EXPECT_EQ(second.Models[1]->Mesh.Handle, second.Models[0]->Mesh.Handle)
			<< "the rebuilt pair shares its new mesh";
		EXPECT_NE(second.Models[0]->Materials[0].Handle, oldDefault) << "a new default material";
		ASSERT_TRUE(world.FramesUntilDrawn(second.Instances, 3u));
		risen[bPumpBetween ? 1 : 0] = world.Stats().UsedTransient - usedBefore;
		EXPECT_FALSE(world.World().Table.IsLive(oldMesh)) << "the old slots went at a Pump";
		EXPECT_FALSE(world.World().Table.IsLive(oldDefault));
	}
	EXPECT_EQ(risen[0], 2u) << "UsedTransient rises by the world's distinct transient meshes";
	EXPECT_EQ(risen[0], risen[1]) << "both orders alike";
}
#endif


// Decision 37's one-off figure, run alone on request (--gtest_also_run_disabled_tests), never a guard and never in the
// nightly: 1000 FromMesh calls of distinct meshes, then 1000 of one mesh while the first is held (each shares it), in µs per
// call - the dedupe lookup is one index probe and a memcmp of bytes already resident - and the kept registrations' heap
// bytes: the Header blocks the meshes and the models keep for their life, and the one default material's chunk (the stream
// blocks are the payload's own). They are the asset heap's Decode-class bytes the distinct calls left live less the
// payloads' own Decode-class blocks, which M9a kept too (each mesh's decoded sections, each model's material handles),
// reported per FromMesh and per kept registration (two per call, and the default's). Each record's vectors come on top:
// per FromMesh five chunk records, two imports and two holder entries.
TEST(TransientDedupeTest, DISABLED_RegistrationCost)
{
	FRT_TEST_MEMORY_POOL();
	test::CModelTestWorld world;
	constexpr uint32 Count = 1000u;
	const auto quad = [] (uint32 Seed)
	{
		std::vector<graphics::SVertex> vertices(4u);
		for (uint32 v = 0u; v < 4u; ++v)
		{
			vertices[v].Position = Vector3f(
				static_cast<float>(v & 1u) + 0.001f * static_cast<float>(Seed), static_cast<float>(v >> 1u), 0.0f);
			vertices[v].Normal = Vector3f(0.0f, 0.0f, 1.0f);
		}
		const uint32 indices[] = { 0u, 1u, 2u, 2u, 1u, 3u };
		return graphics::MakeMesh(vertices, indices);
	};
	const uint64 decodeBefore = CAssetHeap::Get().GetClassCounters(EAssetHeapClass::Decode).Bytes;
	std::vector<TAssetPtr<SRenderModel>> distinct;
	distinct.reserve(Count);
	const auto distinctStart = std::chrono::steady_clock::now();
	for (uint32 i = 0u; i < Count; ++i)
	{
		distinct.push_back(SRenderModel::FromMesh(quad(i + 1u)));
	}
	const double distinctUs =
		std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - distinctStart).count() / Count;
	const uint64 decodeLive = CAssetHeap::Get().GetClassCounters(EAssetHeapClass::Decode).Bytes - decodeBefore;
	uint64 payloadBytes = 0u;
	for (const TAssetPtr<SRenderModel>& model : distinct)
	{
		ASSERT_TRUE(model.IsReady());
		const TAssetPtr<SMesh> mesh = model->Mesh.Resolve();
		ASSERT_TRUE(mesh.IsReady());
		payloadBytes += model->Materials.Block.GetSize() + mesh->Sections.Block.GetSize();
	}
	ASSERT_GE(decodeLive, payloadBytes);
	const uint64 keptBytes = decodeLive - payloadBytes;
	std::vector<TAssetPtr<SRenderModel>> identical;
	identical.reserve(Count);
	const auto identicalStart = std::chrono::steady_clock::now();
	for (uint32 i = 0u; i < Count; ++i)
	{
		identical.push_back(SRenderModel::FromMesh(quad(0u)));
	}
	const double identicalUs =
		std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - identicalStart).count() / Count;
	for (const TAssetPtr<SRenderModel>& model : identical)
	{
		ASSERT_EQ(model.GetSlot(), identical.front().GetSlot()) << "every identical call shares the first's model";
	}
	std::printf(
		"[ dedupe   ] FromMesh: %.2f us per call over %u distinct meshes, %.2f us per call over %u identical ones; kept "
		"registrations %.1f heap bytes per FromMesh, %.1f per kept registration (%u: mesh and model Headers, the default "
		"material's chunk; the payloads' own %.1f bytes per FromMesh excluded), plus per FromMesh 5 chunk records, 2 imports of "
		"%zu bytes and 2 holder entries of %zu bytes in the records\n",
		distinctUs, Count, identicalUs, Count, static_cast<double>(keptBytes) / Count,
		static_cast<double>(keptBytes) / (2u * Count + 1u), 2u * Count + 1u, static_cast<double>(payloadBytes) / Count,
		sizeof(STransientImport), sizeof(HAsset));
}
