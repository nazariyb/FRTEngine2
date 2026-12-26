// The GPU scene's keys (Graphics/Render/Scene/GpuScene.h; AssetManager-Design §16.2's ABA regression; M9a decisions 25, 26,
// 31, 33, 44; piece R9b), over CGpuSceneTestAccess (Graphics/GpuSceneTestAccess.h) with the scene's GpuGeometry pool on
// Core-Test's FakeGeometryDevice, registered with a streamable test world that holds Core's frt.Mesh, frt.Model and
// frt.Material loaders (Graphics/ModelTestWorld.h). Invariants:
// - a material slot freed and reused at its index by another material (the slot table's LIFO free list hands the freed
//   index to the next slot, with the next generation: the test first proves the index is reused) gets an entry and a row of
//   its own, written with its own payload; the freed material's entry is never read again (its row and its last update
//   stay) and goes by the 600-update rule (its claims released);
// - the same for a model: model B at model A's freed index gets an entry of its own whose mesh is B's, used and written by the
//   pool (one more use, buffer set and publication) and drawn with B's geometry (its triangle count and bounds), while A's
//   entry is never read and goes by the 600-update rule; A's buffers are released once A's mesh unloads, after the fence;
// - the check can fail (dev builds): with the key seam set (the scene's maps keyed by the slot index alone, as a scene keyed
//   by slot index would be), each scenario fails - B is drawn through A's entry, with A's row or A's geometry;
// - the module-reload counter (decision 44's `cooked mesh uploads`) counts: three cooked models drawn upload one cooked mesh
//   each; drawn again while their entries live, nothing uploads; once the entries were dropped (the 600-update rule) their
//   meshes are kept (M9b decision 4), so a rebuild that draws them again within the budget re-uses the buffers and uploads
//   nothing; dropped again and released by the pool's LRU (Trim), a rebuild uploads exactly one more per cooked mesh, and a
//   transient model drawn beside them never counts there.
// - a model entry's geometry rows follow what they are built from (decision 31's in-place refresh, decision 33): a payload
//   that names another published mesh - same ContentVersion, same section count - refreshes the entry's triangle count and
//   bounds and dirties the geometry table, and so does the model's own ContentVersion moving (a swap that remaps a section
//   to another material keeps the mesh); a drawn model whose mesh no longer publishes anything (replaced by an empty mesh)
//   releases its BLAS at once instead of keeping it alive while it is drawn.
// - M9b decision 17 (sub-piece K2): a model whose mesh is published and whose BLAS waits in the pool's queue (at
//   BlasBuildsPerFrame = 1, the second of two models published in one Update) is in that Update's draw list and TLAS, its
//   instance naming no BLAS (inactive), and names its BLAS from the Update that builds it; a model whose BLAS build failed is
//   drawn the same way in every Update, an inactive instance; and the queue moves no instance: five models drawn at
//   BlasBuildsPerFrame = 1 and at 0 (unlimited) give the same TLAS instances in the same order in every Update, only which of
//   them name a BLAS differs. Seen failing with the erase's BLAS clause put back (M9a's and K1's): the waiting and failed
//   models were no instance, and the count at 1 followed the builds; and with the pool's count not applied, or 0 read as
//   a count: the waiting model had its BLAS, or no instance ever named one.
// - M9b decision 17 (K2's review fix): the light tables follow the draw list - an emissive model whose BLAS waits registers
//   its triangles - except over a mesh with no RT stream, which is drawn in raster, an inactive instance, and registers no
//   emitter triangle (next-event estimation would read it through an RT vertex SRV no descriptor has). Seen failing with
//   BuildGeometryRows' RT-stream clause dropped.
// How the counter case was seen to fail: the pool's UploadsCooked never incremented (GpuGeometryPool.cpp) fails it at the
// build's 3. How the rows cases were seen to fail: with EnsureModel's refresh keyed on the mesh version and section count
// alone (before this check), the mesh swap kept A's 1 triangle and left the table clean, and the version bump left it clean;
// without the release, the emptied model's BLAS stayed counted in BlasBytes. Every wait is bounded. Not in Headless, whose Core has no GPU scene; the seam exists in dev builds only.
#include <gtest/gtest.h>

#include "TestCommon.h"

#if !defined(FRT_HEADLESS)
#include <chrono>
#include <cstdio>
#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "Graphics/FakeGeometryDevice.h"
#include "Graphics/GpuSceneTestAccess.h"
#include "Graphics/GpuSceneWorld.h"
#include "Graphics/ModelTestWorld.h"
#include "Log/LogCapture.h"

#include "Assets/AssetId.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "Assets/Types/ModelType.h"
#include "Engine/AssetStage.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/Scene/GpuScene.h"

using namespace frt;
using frt::test::CGpuSceneTestAccess;


namespace
{
using test::CGpuSceneWorld;
using test::InstanceOf;
using test::MakeFan;
using test::MakeMaterial;
constexpr double WaitSeconds = test::CGpuSceneWorld::WaitSeconds;

// The slot table's LIFO free list: Reused takes Freed's index, at the next generation (the precondition of both scenarios).
::testing::AssertionResult IsReusedIndex (assets::HAsset Freed, assets::HAsset Reused)
{
	if (Reused.Index != Freed.Index || Reused.Generation == Freed.Generation)
	{
		return ::testing::AssertionFailure()
			<< "the scenario needs the freed index reused at the next generation: freed <" << Freed.Index << ","
			<< Freed.Generation << ">, new <" << Reused.Index << "," << Reused.Generation << ">";
	}
	return ::testing::AssertionSuccess();
}

/**
 * The material scenario (see the header): A (roughness 0.25) drawn, released and freed; B (0.75) made at A's index and
 * drawn. Holds when B has an entry and a row of its own written with B's payload, A's entry was not read, and the 600-update
 * rule releases A's claims while B keeps its own.
 */
::testing::AssertionResult RunMaterialScenario ()
{
	CGpuSceneWorld world;
	graphics::CGpuScene& scene = world.Scene;
	assets::HAsset slotA;
	uint32 rowA = 0u;
	uint64 ensuredA = 0u;
	{
		const assets::TAssetPtr<graphics::SMaterial> a = MakeMaterial(world, 0.25f, 1u);
		if (!a.IsReady())
		{
			return ::testing::AssertionFailure() << "material A is not Ready";
		}
		slotA = a.GetSlot();
		CGpuSceneTestAccess::UpdateMaterials(scene, { slotA });
		rowA = CGpuSceneTestAccess::RowIndex(scene, slotA);
		ensuredA = CGpuSceneTestAccess::EnsuredUpdate(scene, slotA);
		if (CGpuSceneTestAccess::TableRow(scene, slotA).Roughness != 0.25f)
		{
			return ::testing::AssertionFailure() << "A's row is not A's";
		}
	}
	world.World().Pump();
	if (world.World().Table.IsLive(slotA))
	{
		return ::testing::AssertionFailure() << "A's transient slot was not freed once nothing held it";
	}

	const assets::TAssetPtr<graphics::SMaterial> b = MakeMaterial(world, 0.75f, 2u);
	if (!b.IsReady())
	{
		return ::testing::AssertionFailure() << "material B is not Ready";
	}
	const assets::HAsset slotB = b.GetSlot();
	if (const ::testing::AssertionResult reused = IsReusedIndex(slotA, slotB); !reused)
	{
		return reused;
	}
	CGpuSceneTestAccess::UpdateMaterials(scene, { slotB });
	if (CGpuSceneTestAccess::TableRow(scene, slotB).Roughness != 0.75f)
	{
		return ::testing::AssertionFailure()
			<< "B's row holds roughness " << CGpuSceneTestAccess::TableRow(scene, slotB).Roughness << ", not B's 0.75";
	}
	if (CGpuSceneTestAccess::RowIndex(scene, slotB) == rowA)
	{
		return ::testing::AssertionFailure() << "B is drawn through A's row " << rowA;
	}
	if (CGpuSceneTestAccess::EntryCount(scene) != 2u)
	{
		return ::testing::AssertionFailure()
			<< "B has no entry of its own: " << CGpuSceneTestAccess::EntryCount(scene) << " entries";
	}
	if (CGpuSceneTestAccess::EnsuredUpdate(scene, slotA) != ensuredA
		|| CGpuSceneTestAccess::TableRow(scene, slotA).Roughness != 0.25f)
	{
		return ::testing::AssertionFailure() << "A's entry was read or written after A's slot was freed";
	}

	// The 600-update rule: A's entry, undrawn, releases its claims; B, drawn, keeps its own.
	if (!CGpuSceneTestAccess::HoldsClaims(scene, slotA))
	{
		return ::testing::AssertionFailure() << "A's entry let its claims go before the 600-update rule";
	}
	CGpuSceneTestAccess::SkipUpdates(scene, 600u);
	CGpuSceneTestAccess::UpdateMaterials(scene, { slotB });
	if (CGpuSceneTestAccess::HoldsClaims(scene, slotA) || !CGpuSceneTestAccess::HoldsClaims(scene, slotB))
	{
		return ::testing::AssertionFailure() << "after 600 updates A's entry still holds claims, or B's lost them";
	}
	return ::testing::AssertionSuccess();
}

/**
 * The model scenario (see the header): model A (one triangle) drawn until published, released and freed with its mesh; model
 * B (four triangles, larger) made at A's index and drawn. Holds when B's entry is its own - its mesh B's, used, written and
 * published by the pool, its geometry B's - A's entry was not read, A's buffers were released, and the 600-update rule drops
 * A's entry while B stays drawn.
 */
::testing::AssertionResult RunModelScenario ()
{
	CGpuSceneWorld world;
	graphics::CGpuScene& scene = world.Scene;
	// One material for both, so neither call makes a default material slot that could take the freed index.
	const assets::TAssetPtr<graphics::SMaterial> material = MakeMaterial(world, 0.5f, 3u);
	assets::HAsset slotA;
	assets::HAsset meshA;
	uint32 setA = ~0u;
	uint64 lastUsedA = 0u;
	{
		const assets::TAssetPtr<graphics::SRenderModel> a =
			graphics::SRenderModel::FromMesh(MakeFan(1u, 1.0f), material);
		if (!a.IsReady())
		{
			return ::testing::AssertionFailure() << "model A is not Ready";
		}
		slotA = a.GetSlot();
		meshA = a->Mesh.Handle;
		const graphics::SSceneInstance instance = InstanceOf(a, 1u);
		if (!world.FramesUntilDrawn(std::span<const graphics::SSceneInstance>(&instance, 1u), 1u))
		{
			return ::testing::AssertionFailure() << "model A was not drawn within " << WaitSeconds << " s";
		}
		const CGpuSceneTestAccess::SModelEntryView entry = CGpuSceneTestAccess::ModelEntry(scene, slotA);
		if (entry.Mesh != meshA || !entry.bMeshUsed || entry.TriangleCount != 1u)
		{
			return ::testing::AssertionFailure() << "A's entry does not hold A's mesh and geometry";
		}
		setA = static_cast<uint32>(world.Device.Sets.size()) - 1u;
		lastUsedA = entry.LastUsedFrame;
	}
	(void)world.Frame();
	if (world.World().Table.IsLive(slotA) || world.World().Table.IsLive(meshA))
	{
		return ::testing::AssertionFailure() << "A's transient model or mesh slot was not freed once nothing held it";
	}
	if (!world.FramesUntil({}, [&] { return world.Device.Sets[setA].bReleased; }))
	{
		return ::testing::AssertionFailure() << "A's buffers were not released after its mesh unloaded";
	}
	const assets::SGeometryPoolStats before = world.Stats();
	const size_t setsBefore = world.Device.Sets.size();

	const assets::TAssetPtr<graphics::SRenderModel> b = graphics::SRenderModel::FromMesh(MakeFan(4u, 2.0f), material);
	if (!b.IsReady())
	{
		return ::testing::AssertionFailure() << "model B is not Ready";
	}
	const assets::HAsset slotB = b.GetSlot();
	if (const ::testing::AssertionResult reused = IsReusedIndex(slotA, slotB); !reused)
	{
		return reused;
	}
	const graphics::SSceneInstance instance = InstanceOf(b, 2u);
	if (!world.FramesUntilDrawn(std::span<const graphics::SSceneInstance>(&instance, 1u), 1u))
	{
		return ::testing::AssertionFailure() << "model B was not drawn within " << WaitSeconds << " s";
	}
	const CGpuSceneTestAccess::SModelEntryView entryB = CGpuSceneTestAccess::ModelEntry(scene, slotB);
	if (entryB.TriangleCount != 4u || entryB.BoundsMax.x != 10.0f)
	{
		return ::testing::AssertionFailure()
			<< "B is drawn with " << entryB.TriangleCount << " triangles and bounds up to x " << entryB.BoundsMax.x
			<< ": not B's geometry (4 triangles, up to x 10)";
	}
	if (CGpuSceneTestAccess::ModelEntryCount(scene) != 2u)
	{
		return ::testing::AssertionFailure()
			<< "B has no entry of its own: " << CGpuSceneTestAccess::ModelEntryCount(scene) << " entries";
	}
	if (entryB.Mesh != b->Mesh.Handle || !entryB.bMeshUsed)
	{
		return ::testing::AssertionFailure() << "B's entry does not hold a use of B's mesh";
	}
	const assets::SGeometryPoolStats after = world.Stats();
	if (after.Used != before.Used + 1u || after.Published != before.Published + 1u
		|| world.Device.Sets.size() != setsBefore + 1u)
	{
		return ::testing::AssertionFailure()
			<< "B's mesh was not used, written and published once: used " << before.Used << " -> " << after.Used
			<< ", published " << before.Published << " -> " << after.Published << ", buffer sets " << setsBefore
			<< " -> " << world.Device.Sets.size();
	}
	if (CGpuSceneTestAccess::ModelEntry(scene, slotA).LastUsedFrame != lastUsedA)
	{
		return ::testing::AssertionFailure() << "A's entry was read after A's slot was freed";
	}

	// The 600-update rule: A's entry, undrawn, goes; B's stays and is drawn.
	CGpuSceneTestAccess::SkipUpdates(scene, 600u);
	if (world.Frame({ instance }).TlasInstances != 1u)
	{
		return ::testing::AssertionFailure() << "B is no longer drawn";
	}
	if (CGpuSceneTestAccess::HasModelEntry(scene, slotA) || CGpuSceneTestAccess::ModelEntryCount(scene) != 1u)
	{
		return ::testing::AssertionFailure() << "A's entry did not go by the 600-update rule";
	}
	if (world.Device.Violations != 0u)
	{
		return ::testing::AssertionFailure() << world.Device.Violations << " calls on released or unknown buffer sets";
	}
	return ::testing::AssertionSuccess();
}
}


TEST(GpuSceneKeyTest, AMaterialSlotFreedAndReusedAtItsIndexGetsANewEntryAndRowAndTheFreedEntryIsNeverReadAgain)
{
	FRT_TEST_MEMORY_POOL();
	EXPECT_TRUE(RunMaterialScenario());
#if FRT_WITH_DEV_TOOLS
	::testing::AssertionResult bySlotIndex = ::testing::AssertionSuccess();
	{
		const CGpuSceneTestAccess::CKeyBySlotIndex seam;
		bySlotIndex = RunMaterialScenario();
	}
	EXPECT_FALSE(bySlotIndex) << "keyed by the slot index alone the scenario must fail, and it held";
	std::printf(
		"[ key      ] material, keyed by slot index: %s\n", bySlotIndex ? "held (wrong)" : bySlotIndex.message());
#endif
}

TEST(
	GpuSceneKeyTest,
	AModelSlotFreedAndReusedAtItsIndexGetsANewEntryWhoseMeshIsUsedAndWrittenAndTheFreedEntryGoesBy600Updates)
{
	FRT_TEST_MEMORY_POOL();
	EXPECT_TRUE(RunModelScenario());
#if FRT_WITH_DEV_TOOLS
	::testing::AssertionResult bySlotIndex = ::testing::AssertionSuccess();
	{
		const CGpuSceneTestAccess::CKeyBySlotIndex seam;
		bySlotIndex = RunModelScenario();
	}
	EXPECT_FALSE(bySlotIndex) << "keyed by the slot index alone the scenario must fail, and it held";
	std::printf("[ key      ] model, keyed by slot index: %s\n", bySlotIndex ? "held (wrong)" : bySlotIndex.message());
#endif
}


// Decisions 31 and 33: an entry's rows (its geometry table range, triangle count and bounds) are rebuilt when the model names
// another mesh, even one of the same ContentVersion and section count whose buffers another model already published, and
// when the model's ContentVersion moves; never only when the mesh's version or section count does.
TEST(GpuSceneKeyTest, AModelEntrysRowsFollowItsPublishedMeshAndItsOwnContentVersion)
{
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world;
	graphics::CGpuScene& scene = world.Scene;
	const assets::TAssetPtr<graphics::SMaterial> material = MakeMaterial(world, 0.5f, 4u);
	const assets::TAssetPtr<graphics::SRenderModel> a = graphics::SRenderModel::FromMesh(MakeFan(1u, 1.0f), material);
	const assets::TAssetPtr<graphics::SRenderModel> b = graphics::SRenderModel::FromMesh(MakeFan(3u, 2.0f), material);
	ASSERT_TRUE(a.IsReady() && b.IsReady());
	ASSERT_NE(a->Mesh.Handle, b->Mesh.Handle);
	ASSERT_EQ(
		world.World().Table.GetContentVersion(a->Mesh.Handle), world.World().Table.GetContentVersion(b->Mesh.Handle))
		<< "the scenario needs both meshes at one ContentVersion";
	const std::vector<graphics::SSceneInstance> both { InstanceOf(a, 1u), InstanceOf(b, 2u) };
	ASSERT_TRUE(world.FramesUntilDrawn(both, 2u));
	for (uint32 frame = 0u; frame < 4u; ++frame)
	{
		(void)world.Frame(both);   // settled: compactions done, nothing left dirty
	}
	ASSERT_FALSE(world.Frame(both).bGeometryTableDirty) << "a settled scene rebuilds no geometry table";
	ASSERT_EQ(CGpuSceneTestAccess::ModelEntry(scene, a.GetSlot()).TriangleCount, 1u);

	// A's payload as a swap would leave it naming B's mesh (published already, by B): A's slot drawn with B's payload.
	graphics::SSceneInstance swapped = InstanceOf(a, 1u);
	swapped.Model = b.Get();
	const std::vector<graphics::SSceneInstance> afterSwap { swapped, InstanceOf(b, 2u) };
	const CGpuSceneTestAccess::SModelUpdate meshSwap = world.Frame(afterSwap);
	const CGpuSceneTestAccess::SModelEntryView entry = CGpuSceneTestAccess::ModelEntry(scene, a.GetSlot());
	EXPECT_EQ(entry.Mesh, b->Mesh.Handle);
	EXPECT_EQ(entry.TriangleCount, 3u)
		<< "A's rows still describe its old mesh: 1 triangle where its payload's mesh has 3";
	EXPECT_EQ(entry.BoundsMax.x, 8.0f) << "A's bounds are not its new mesh's";
	EXPECT_TRUE(meshSwap.bGeometryTableDirty) << "the table keeps A's rows over the old mesh's buffers and SRVs";
	EXPECT_TRUE(meshSwap.bChanged);
	EXPECT_EQ(meshSwap.TlasInstances, 2u);
	ASSERT_FALSE(world.Frame(afterSwap).bGeometryTableDirty) << "the refresh happens once";

	// The model's own version moves (a payload swap that names other materials for the same mesh): the rows are rebuilt.
	(void)world.World().Table.BumpContentVersion(a.GetSlot());
	const CGpuSceneTestAccess::SModelUpdate modelSwap = world.Frame(afterSwap);
	EXPECT_TRUE(modelSwap.bGeometryTableDirty) << "a model whose ContentVersion moved keeps its old material rows";
	EXPECT_TRUE(modelSwap.bChanged);
	EXPECT_EQ(
		CGpuSceneTestAccess::ModelEntry(scene, a.GetSlot()).ContentVersion,
		world.World().Table.GetContentVersion(a.GetSlot()));
	EXPECT_FALSE(world.Frame(afterSwap).bGeometryTableDirty);
	EXPECT_EQ(world.Device.Violations, 0u);
}

// Decisions 25 and 30: a drawn model whose mesh no longer publishes anything (here its payload names an empty mesh, as a
// reload to an empty mesh leaves it) has no TLAS instance, and its BLAS over the old geometry goes at once, not when the model
// stops being drawn.
TEST(GpuSceneKeyTest, ADrawnModelWhoseMeshPublishesNothingReleasesItsBlas)
{
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world;
	graphics::CGpuScene& scene = world.Scene;
	const assets::TAssetPtr<graphics::SMaterial> material = MakeMaterial(world, 0.5f, 5u);
	const assets::TAssetPtr<graphics::SRenderModel> a = graphics::SRenderModel::FromMesh(MakeFan(2u, 1.0f), material);
	const assets::TAssetPtr<graphics::SRenderModel> empty =
		graphics::SRenderModel::FromMesh(graphics::SMesh(), material);
	ASSERT_TRUE(a.IsReady() && empty.IsReady());
	const graphics::SSceneInstance drawn = InstanceOf(a, 1u);
	ASSERT_TRUE(world.FramesUntilDrawn(std::span<const graphics::SSceneInstance>(&drawn, 1u), 1u));
	const uint64 blasBytes = world.Stats().BlasBytes;
	ASSERT_GT(blasBytes, 0u);
	ASSERT_TRUE(CGpuSceneTestAccess::ModelEntry(scene, a.GetSlot()).bBlas);

	graphics::SSceneInstance emptied = InstanceOf(a, 1u);
	emptied.Model = empty.Get();
	for (uint32 frame = 0u; frame < 4u; ++frame)
	{
		EXPECT_EQ(world.Frame({ emptied }).TlasInstances, 0u) << "a model with nothing published is no instance";
	}
	EXPECT_TRUE(CGpuSceneTestAccess::HasModelEntry(scene, a.GetSlot())) << "the drawn model keeps its entry";
	EXPECT_EQ(world.Stats().BlasBytes, 0u) << "the emptied model still holds its BLAS of " << blasBytes << " bytes";
	EXPECT_TRUE(world.Device.Blases.back().bReleased) << "its structure was not released";
	EXPECT_EQ(world.Device.Violations, 0u);
}

// Decision 44's module-reload counter can fail: the line's `cooked mesh uploads` is the pool's UploadsCooked difference, and
// a rebuild after the scene's entries were dropped and the pool's LRU released their kept buffers uploads one cooked mesh per
// cooked model again - so the reload's required 0 means the entries and the uses survived it, or the buffers were kept (M9b
// decision 4: a rebuild within the budget re-uses them). How the kept half was seen to fail: at M9a's code the rebuild after
// the 600-update drop uploaded 3 more.
TEST(GpuSceneKeyTest, ARebuildAfterTheScenesEntriesWereDroppedUploadsOneCookedMeshPerCookedModelAndATransientNever)
{
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world;
	// Three cooked models, each with its cooked mesh.
	std::vector<assets::CStreamableHandle> handles;
	std::vector<assets::TAssetPtr<graphics::SRenderModel>> models;
	for (uint32 n = 1u; n <= 3u; ++n)
	{
		const assets::SAssetId64 modelId = world.Models.AddCookedModel(test::TestGuid(100u + n), n);
		assets::CStreamableHandle& handle =
			handles.emplace_back(world.World().Get().Request(std::span<const assets::SAssetId64>(&modelId, 1u)));
		ASSERT_TRUE(handle.WaitUntilComplete(WaitSeconds));
		models.push_back(handle.Get<graphics::SRenderModel>(0u));
		ASSERT_TRUE(models.back().IsReady()) << "cooked model " << n;
	}
	const assets::TAssetPtr<graphics::SRenderModel> transient = graphics::SRenderModel::FromMesh(MakeFan(2u, 1.0f));
	ASSERT_TRUE(transient.IsReady());
	std::vector<graphics::SSceneInstance> instances;
	for (size_t i = 0u; i < models.size(); ++i)
	{
		instances.push_back(InstanceOf(models[i], i + 1u));
	}
	instances.push_back(InstanceOf(transient, 10u));

	// The world built: each cooked mesh uploaded once, the transient apart.
	ASSERT_TRUE(world.FramesUntilDrawn(instances, 4u));
	EXPECT_EQ(world.Stats().UploadsCooked, 3u) << "one upload per cooked mesh";
	EXPECT_EQ(world.Stats().UsedCooked, 3u);
	EXPECT_EQ(world.Stats().UsedTransient, 1u);

	// Drawn again while the entries live (a reload that keeps them): nothing uploads.
	for (uint32 frame = 0u; frame < 4u; ++frame)
	{
		EXPECT_EQ(world.Frame(instances).TlasInstances, 4u);
	}
	EXPECT_EQ(world.Stats().UploadsCooked, 3u) << "a redraw with the entries kept uploads nothing";

	// The scene's entries dropped (no instance for 600 updates: the rule releases each BLAS and use); the pool keeps each mesh's
	// buffers, and a rebuild within the budget re-uses them: nothing uploads, no buffer is made.
	CGpuSceneTestAccess::SkipUpdates(world.Scene, 600u);
	(void)world.Frame();
	EXPECT_EQ(CGpuSceneTestAccess::ModelEntryCount(world.Scene), 0u);
	size_t sets = world.Device.Sets.size();
	EXPECT_EQ(world.Device.GetLiveSetCount(), 4u) << "kept (M9b decision 4)";
	EXPECT_GT(world.Stats().KeptBytes, 0u);
	ASSERT_TRUE(world.FramesUntilDrawn(instances, 4u));
	EXPECT_EQ(world.Stats().UploadsCooked, 3u) << "a rebuild that re-uses kept buffers uploads nothing";
	EXPECT_EQ(world.Device.Sets.size(), sets) << "and makes no buffer";
	EXPECT_EQ(world.Stats().KeptBytes, 0u);

	// Dropped again, and the pool's LRU releases the kept buffers (Trim, as budget pressure would).
	CGpuSceneTestAccess::SkipUpdates(world.Scene, 600u);
	(void)world.Frame();
	EXPECT_EQ(CGpuSceneTestAccess::ModelEntryCount(world.Scene), 0u);
	EXPECT_GT(world.Scene.GetGeometry().Trim(~0ull, assets::ETrimReason::Budget), 0u);
	EXPECT_EQ(world.Stats().KeptBytes, 0u);
	sets = world.Device.Sets.size();

	// The rebuild draws them again: one more upload per cooked mesh, exactly, and the transient's upload counted apart.
	ASSERT_TRUE(world.FramesUntilDrawn(instances, 4u));
	EXPECT_EQ(world.Stats().UploadsCooked, 6u) << "the rebuild uploads each cooked mesh once more";
	EXPECT_EQ(world.Device.Sets.size(), sets + 4u) << "three cooked meshes and the transient written into new buffers";
	EXPECT_EQ(world.Device.Violations, 0u);
	std::printf(
		"[ key      ] cooked mesh uploads: 3 at the build, +0 on a redraw, +%u after the entries were dropped\n",
		world.Stats().UploadsCooked - 3u);
}


// ---------------- M9b decision 17: a model without its BLAS is drawn and an inactive TLAS instance ----------------


namespace
{
assets::SGpuResidencyDesc WithBlasBuildsPerFrame (uint32 Count)
{
	assets::SGpuResidencyDesc gpu;
	gpu.BlasBuildsPerFrame = Count;
	return gpu;
}

// The keys of an Update's TLAS instances, in order.
std::vector<uint64> KeysOf (const CGpuSceneTestAccess::SModelUpdate& Update)
{
	std::vector<uint64> keys;
	for (const CGpuSceneTestAccess::STlasInstanceView& instance : Update.Instances)
	{
		keys.push_back(instance.Key);
	}
	return keys;
}


// Five fans of 1 to 5 triangles drawn as instances of keys 3, 1, 5, 2, 4 for eight Updates over a scene whose pool is attached
// at BlasBuildsPerFrame Count: per Update, the TLAS instances' keys in order and how many named no BLAS.
struct SFiveFans
{
	std::vector<std::vector<uint64>> Keys;
	std::vector<uint32> Inactive;
};


SFiveFans DrawFiveFans (uint32 Count)
{
	CGpuSceneWorld world(WithBlasBuildsPerFrame(Count));
	const assets::TAssetPtr<graphics::SMaterial> material = MakeMaterial(world, 0.5f, 30u);
	std::vector<assets::TAssetPtr<graphics::SRenderModel>> models;
	for (uint32 triangles = 1u; triangles <= 5u; ++triangles)
	{
		models.push_back(graphics::SRenderModel::FromMesh(MakeFan(triangles, 1.0f), material));
		EXPECT_TRUE(models.back().IsReady());
	}
	std::vector<graphics::SSceneInstance> instances;
	for (const uint64 key : { 3u, 1u, 5u, 2u, 4u })
	{
		instances.push_back(InstanceOf(models[key - 1u], key));
	}
	SFiveFans drawn;
	for (uint32 frame = 0u; frame < 8u; ++frame)
	{
		const CGpuSceneTestAccess::SModelUpdate update = world.Frame(instances);
		drawn.Keys.push_back(KeysOf(update));
		drawn.Inactive.push_back(update.InactiveInstances);
	}
	EXPECT_EQ(world.Device.Violations, 0u);
	EXPECT_TRUE(world.Scene.GetGeometry().IsIdle()) << "BlasBuildsPerFrame " << Count;
	return drawn;
}
}


// At BlasBuildsPerFrame = 1, two models published in one Update: the first asked builds, the second waits, and both are drawn,
// two TLAS instances in instance order, the second naming no BLAS; the next Update builds the second's, which its instance
// names from then on, and the landing changes the scene (the path tracer's accumulation restarts).
TEST(GpuSceneKeyTest, AModelWhoseBlasWaitsInTheQueueIsDrawnAndItsTlasInstanceNamesNoBlas)
{
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world(WithBlasBuildsPerFrame(1u));
	const assets::TAssetPtr<graphics::SMaterial> material = MakeMaterial(world, 0.5f, 31u);
	const assets::TAssetPtr<graphics::SRenderModel> a = graphics::SRenderModel::FromMesh(MakeFan(1u, 1.0f), material);
	const assets::TAssetPtr<graphics::SRenderModel> b = graphics::SRenderModel::FromMesh(MakeFan(2u, 1.0f), material);
	ASSERT_TRUE(a.IsReady() && b.IsReady());
	const std::vector<graphics::SSceneInstance> both { InstanceOf(a, 1u), InstanceOf(b, 2u) };
	CGpuSceneTestAccess::SModelUpdate first;
	for (uint32 frame = 0u; frame < 50u && first.TlasInstances == 0u; ++frame)
	{
		first = world.Frame(both);
	}
	ASSERT_EQ(first.TlasInstances, 2u) << "both published in one Update, both drawn";
	ASSERT_EQ(first.Instances.size(), 2u);
	EXPECT_EQ(KeysOf(first), (std::vector<uint64> { 1u, 2u })) << "instance order";
	EXPECT_TRUE(first.Instances[0].bBlas) << "the first asked is built";
	EXPECT_FALSE(first.Instances[1].bBlas) << "the second waits: an inactive instance";
	EXPECT_EQ(first.InactiveInstances, 1u);
	EXPECT_EQ(world.Stats().BlasBuilt, 1u);
	EXPECT_FALSE(CGpuSceneTestAccess::ModelEntry(world.Scene, b.GetSlot()).bBlas);
	EXPECT_TRUE(CGpuSceneTestAccess::ModelEntry(world.Scene, b.GetSlot()).bPublished);
	EXPECT_FALSE(world.Scene.GetGeometry().IsIdle()) << "its record waits";

	const CGpuSceneTestAccess::SModelUpdate next = world.Frame(both);
	EXPECT_EQ(KeysOf(next), (std::vector<uint64> { 1u, 2u }));
	EXPECT_EQ(next.InactiveInstances, 0u) << "the second's BLAS landed";
	EXPECT_TRUE(next.bChanged) << "a landing changes the scene";
	EXPECT_EQ(world.Stats().BlasBuilt, 2u);
	EXPECT_EQ(world.Stats().BlasDeferred, 1u);
	EXPECT_TRUE(world.Scene.GetGeometry().IsIdle());
	EXPECT_EQ(world.Device.Violations, 0u);
}

// A model whose BLAS build failed is drawn the same way (decision 17: one rule for a pending and a failed BLAS): in every
// Update after its mesh published, one TLAS instance naming no BLAS, the failure settled (logged once, not built again, no
// idle held).
TEST(GpuSceneKeyTest, AModelWhoseBlasBuildFailedIsDrawnAndItsTlasInstanceNamesNoBlas)
{
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world;
	const test::CLogCapture capture;
	const assets::TAssetPtr<graphics::SMaterial> material = MakeMaterial(world, 0.5f, 32u);
	const assets::TAssetPtr<graphics::SRenderModel> a = graphics::SRenderModel::FromMesh(MakeFan(3u, 1.0f), material);
	ASSERT_TRUE(a.IsReady());
	world.Device.FailBuilds = 1u;
	const graphics::SSceneInstance instance = InstanceOf(a, 7u);
	ASSERT_TRUE(world.FramesUntilDrawn(std::span<const graphics::SSceneInstance>(&instance, 1u), 1u));
	for (uint32 frame = 0u; frame < 4u; ++frame)
	{
		const CGpuSceneTestAccess::SModelUpdate update = world.Frame({ instance });
		EXPECT_EQ(update.TlasInstances, 1u) << "frame " << frame << ": drawn";
		EXPECT_EQ(update.InactiveInstances, 1u) << "frame " << frame << ": its instance names no BLAS";
	}
	EXPECT_EQ(world.Device.CountOps(test::CFakeGeometryDevice::EOp::BuildBlas), 1u) << "settled: not built again";
	EXPECT_EQ(world.Stats().BlasBuilt, 0u);
	EXPECT_TRUE(world.Scene.GetGeometry().IsIdle());
	uint32 lines = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		lines +=
			entry.Line.Contains("could not be built") && entry.Line.Contains(": its model is drawn but not ray traced")
				? 1u
				: 0u;
	}
	EXPECT_EQ(lines, 1u);
	EXPECT_EQ(world.Device.Violations, 0u);
}

// The queue moves no instance: five models drawn at BlasBuildsPerFrame = 1 and at 0 give the same TLAS instances in the same
// order (the instance order, 3 1 5 2 4) in each of eight Updates; at 1 their BLASes land one an Update (four instances
// without one in the publishing Update, then 3, 2, 1, 0), at 0 all in the publishing Update.
TEST(GpuSceneKeyTest, TheQueueMovesNoTlasInstanceOnlyWhichOfThemNameABlas)
{
	FRT_TEST_MEMORY_POOL();
	const SFiveFans one = DrawFiveFans(1u);
	const SFiveFans unlimited = DrawFiveFans(0u);
	EXPECT_EQ(one.Keys, unlimited.Keys) << "the instances and their order";
	const auto published = std::find_if(
		unlimited.Keys.begin(), unlimited.Keys.end(), [] (const std::vector<uint64>& Keys) { return !Keys.empty(); });
	ASSERT_NE(published, unlimited.Keys.end()) << "nothing drawn in eight Updates";
	EXPECT_EQ(*published, (std::vector<uint64> { 3u, 1u, 5u, 2u, 4u }));
	const size_t from = static_cast<size_t>(published - unlimited.Keys.begin());
	ASSERT_LE(from + 5u, one.Inactive.size());
	for (size_t update = from; update < one.Inactive.size(); ++update)
	{
		const uint32 left = update - from < 4u ? static_cast<uint32>(4u - (update - from)) : 0u;
		EXPECT_EQ(one.Inactive[update], left) << "Update " << update << " at 1";
		EXPECT_EQ(unlimited.Inactive[update], 0u) << "Update " << update << " at 0";
	}
}


// ---------------- M9b decision 17: a model over a mesh with no RT stream lights nothing ----------------


namespace
{
// An emissive transient material (white, intensity 1), Ready on return: MakeMaterial's way.
assets::TAssetPtr<graphics::SMaterial> MakeEmissiveMaterial (CGpuSceneWorld& World, uint64 Identity)
{
	graphics::SMaterial material;
	material.Emissive = SColor::White;
	material.EmissiveIntensity = 1.0f;
	const assets::SAssetHeapBlock chunk = assets::MakeTransientMaterialChunk(material);
	assets::CStreamableHandle handle = CAssetStage::RegisterTransient(
		World.World().Get(), assets::SDerivedIdentity { "GpuSceneKeyTest", Identity }, FStringView("frt.Material"),
		std::span<const assets::SAssetHeapBlock>(&chunk, 1u));
	return handle.Get<graphics::SMaterial>(0u);
}

// A cooked model of one quad (two triangles) whose mesh has no RT stream, as a cook for a target without an RHI writes it
// (RtLayout None, no flag, no RtVertices chunk; GeometryBudgetPressureTest's LoadModelWithoutRtStream), Ready in World, its
// handle kept in Handles; N picks its GUID.
assets::TAssetPtr<graphics::SRenderModel> LoadQuadWithoutRtStream (
	CGpuSceneWorld& World,
	std::vector<assets::CStreamableHandle>& Handles,
	uint32 N)
{
	test::CModelTestWorld& models = World.Models;
	const assets::SGuid guid = test::TestGuid(600u + N);
	const assets::SAssetId64 modelId = assets::MakeAssetId64(assets::SAssetId { guid, 0u });
	const assets::SAssetId64 meshId =
		assets::MakeAssetId64(assets::SAssetId { guid, assets::MakeSubId(assets::FlatMeshLabel) });
	assets::SCookedModel model;
	model.Imports = { { guid, assets::MakeSubId(assets::FlatMeshLabel) } };
	model.MeshImport = 0u;
	std::vector<uint8> modelHeader;
	EXPECT_TRUE(assets::WriteCookedModel(model, modelHeader));
	assets::SCookedMesh mesh;
	mesh.VertexCount = 4u;
	mesh.IndexCount = 6u;
	mesh.RtLayout = assets::ERtVertexLayout::None;
	mesh.Flags = 0u;
	graphics::SMeshSection& section = mesh.Sections.emplace_back();
	section.IndexCount = mesh.IndexCount;
	section.VertexCount = mesh.VertexCount;
	std::vector<uint8> meshHeader;
	EXPECT_TRUE(assets::WriteCookedMesh(mesh, meshHeader));
	std::vector<FString> chunks = test::CModelTestWorld::CookedQuadsChunks(1u);   // Header, Vertices, Indices, RtVertices
	chunks[0] = test::CModelTestWorld::ChunkText(meshHeader);
	chunks.pop_back();
	models.World.AddAsset(
		meshId, models.MeshIndex, chunks, assets::EChunkCodec::None,
		assets::detail::FindRefTypeId(assets::MeshTypeName));
	models.World.AddAsset(
		modelId, models.ModelIndex, { test::CModelTestWorld::ChunkText(modelHeader) }, assets::EChunkCodec::None,
		assets::detail::FindRefTypeId(assets::ModelTypeName));
	models.World.Catalog.AddHardDependency(modelId, meshId);
	assets::CStreamableHandle& handle =
		Handles.emplace_back(World.World().Get().Request(std::span<const assets::SAssetId64>(&modelId, 1u)));
	EXPECT_TRUE(handle.WaitUntilComplete(WaitSeconds));
	return handle.Get<graphics::SRenderModel>(0u);
}
}


// The light tables follow the draw list (decision 17's accepted cost), except over a mesh with no RT stream: at
// BlasBuildsPerFrame = 1 two emissive models published in one Update both register their triangles as emitters (3 and 4),
// the one whose BLAS waits too; a model over a mesh with no RT stream (a cook for a target without an RHI) drawn with the same
// emissive material is drawn in raster, an inactive TLAS instance (it never gets a BLAS), and registers none - next-event
// estimation reads an emitter's triangle through its row's RT vertex SRV, which no descriptor has for it - while the other
// two keep theirs. Seen failing with BuildGeometryRows' RT-stream clause dropped: the quad registered its 2 triangles.
TEST(GpuSceneKeyTest, AModelOverAMeshWithNoRtStreamIsDrawnAndRegistersNoEmitterTriangle)
{
	FRT_TEST_MEMORY_POOL();
	CGpuSceneWorld world(WithBlasBuildsPerFrame(1u));
	std::vector<assets::CStreamableHandle> handles;
	const assets::TAssetPtr<graphics::SMaterial> emissive = MakeEmissiveMaterial(world, 33u);
	ASSERT_TRUE(emissive.IsReady() && emissive->IsEmissive());
	const assets::TAssetPtr<graphics::SRenderModel> a = graphics::SRenderModel::FromMesh(MakeFan(3u, 1.0f), emissive);
	const assets::TAssetPtr<graphics::SRenderModel> b = graphics::SRenderModel::FromMesh(MakeFan(4u, 1.0f), emissive);
	const assets::TAssetPtr<graphics::SRenderModel> noRt = LoadQuadWithoutRtStream(world, handles, 1u);
	ASSERT_TRUE(a.IsReady() && b.IsReady() && noRt.IsReady());

	// A and B published in one Update: B's BLAS waits, and both are emitters.
	const std::vector<graphics::SSceneInstance> lit { InstanceOf(a, 1u), InstanceOf(b, 3u) };
	CGpuSceneTestAccess::SModelUpdate first;
	for (uint32 frame = 0u; frame < 50u && first.TlasInstances == 0u; ++frame)
	{
		first = world.Frame(lit);
	}
	ASSERT_EQ(first.TlasInstances, 2u) << "both published in one Update, both drawn";
	EXPECT_EQ(first.InactiveInstances, 1u) << "B's BLAS waits";
	EXPECT_EQ(CGpuSceneTestAccess::EmissiveTriangles(world.Scene, lit), (std::vector<uint32> { 3u, 4u }))
		<< "the light tables follow the draw list, a model whose BLAS waits included";

	// The cooked quad drawn with its own mesh and A's materials (a payload of the test's: the scene reads an instance's mesh and
	// materials from its payload, and keys its entry by its slot).
	graphics::SRenderModel quad = *noRt.Get();
	quad.Materials = a->Materials;
	graphics::SSceneInstance quadInstance = InstanceOf(noRt, 2u);
	quadInstance.Model = &quad;
	const std::vector<graphics::SSceneInstance> all { InstanceOf(a, 1u), quadInstance, InstanceOf(b, 3u) };
	CGpuSceneTestAccess::SModelUpdate drawn;
	for (uint32 frame = 0u; frame < 50u && drawn.TlasInstances < 3u; ++frame)
	{
		drawn = world.Frame(all);
	}
	ASSERT_EQ(drawn.TlasInstances, 3u) << "the quad drawn in raster";
	ASSERT_EQ(drawn.Instances.size(), 3u);
	EXPECT_EQ(KeysOf(drawn), (std::vector<uint64> { 1u, 2u, 3u }));
	EXPECT_FALSE(drawn.Instances[1].bBlas) << "no RT stream, no BLAS: an inactive instance";
	EXPECT_EQ(
		world.Scene.GetGeometry()
			.GetSlotState(CGpuSceneTestAccess::ModelEntry(world.Scene, noRt.GetSlot()).Mesh)
			.RtVertexSrv,
		~0u)
		<< "the quad's mesh has no RT vertex buffer";
	EXPECT_EQ(CGpuSceneTestAccess::EmissiveTriangles(world.Scene, all), (std::vector<uint32> { 3u, 0u, 4u }))
		<< "the quad over a mesh with no RT stream is no emitter; the others keep theirs";
	EXPECT_EQ(world.Device.Violations, 0u);
}

#endif
