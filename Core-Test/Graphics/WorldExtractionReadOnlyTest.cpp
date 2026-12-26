// Portal quads at BuildWorld and read-only extraction (Graphics/Render/Scene/WorldExtraction.h; AssetManager-Design §8.14,
// §14.3, §16.2's M9b verification; M9b decisions 23-25; piece PQ), over a CWorldScene of this file's own with legacy entities,
// portals and an ECS floor, Core's frt.Mesh, frt.Model and frt.Material loaders in a streamable test world
// (Graphics/ModelTestWorld.h) and a GPU scene that is only described (no device: extraction calls BeginFrame and the Add*
// functions alone). Invariants:
// - BuildPortalMeshes gives every legacy entity with a portal, enabled or not, and a render model with no model a Ready quad
//   model (a mesh and a model of its own, and a default material); an entity with a model keeps it, one without a portal or
//   a render model gets none, and a second call makes nothing. Counted by type, over portals with edges of their own, so the
//   counts hold whether identical transients share a slot (M9b decision 19) or not.
// - ExtractRenderScene reads only (decisions 24, 25): a portal's quad is an instance when its portal is enabled and
//   bShowPortalMeshes is set, whatever its RenderModel->bVisible says, and a disabled portal's never; it writes neither the
//   quad nor bVisible, registers no slot and creates no ECS pool (a world without an ECS Comp_Portal pool keeps its count).
// - Over Demo's portal setup with the option on, the legacy instances are the ones M9a's extraction gave (its rule, with its
//   bVisible write made on a copy): the same models, Key, bHelper, transform and position; the quad's mesh-contents line is
//   FromMesh(BuildPortalQuad(...))'s and MeshKernel-Demo.txt's frozen `transient BuildPortalQuad(...)` line.
// - A world clone made after BuildPortalMeshes shares the quad's slot (M9a decision 45: no slot more), and extracting the clone
//   registers nothing.
// - Dev builds with assertions: a write to the world inside extraction - the test hook (detail::SetExtractionTestHook)
//   flipping a portal's bVisible, assigning another model, creating an ECS pool through the mutable View(), removing and adding
//   again a component of a pool extraction does not read (its size kept), writing one's value there, by itself or through the
//   pool's dense array, taking one of a pool it reads through the mutable Get - fails the world digest's assert, named on stderr ("world digest"), and a FromMesh there
//   fails the SNoTransientScope's ("ExtractRenderScene"), each in a child process the parent waits for with a 10 s deadline; an equal
//   write fires nothing (in-process, started with bVisible != bShowPortalMeshes, so M9a's write would fire it: seen failing
//   with M9a's two lines put back).
// The instance lists are the scene's frame instances, read after each extraction through CGpuSceneTestAccess::FrameInstances
// (BeginFrame clears them, AddInstance appends each that has a model and a valid handle), so those checks run in every
// configuration, Release included (decision 36's Release rule: no dev seam), as do the slot, handle, bVisible, pool and mesh
// checks and decision 24's rule itself (graphics::IsLegacyInstance, which extraction reads), over Demo's setup against
// M9a's. Only the test hook's cases are dev builds'. Seen failing in Release with extraction's legacy loop reading bVisible
// in place of IsLegacyInstance: the three instance-list cases failed and the rule's own case passed. Not in Headless, whose
// Core has no WorldExtraction.
#include <gtest/gtest.h>

#include "TestCommon.h"

#if !defined(FRT_HEADLESS)
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "TestProcess.h"
#include "Graphics/GpuSceneTestAccess.h"
#include "Graphics/ModelTestWorld.h"

#include "Entity.h"
#include "EnginePaths.h"
#include "WorldScene.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/MeshContentsLine.h"
#include "Assets/Types/MeshTypes.h"
#include "ECS/CoreComponents.h"
#include "ECS/World.h"
#include "Graphics/Comp_Portal.h"
#include "Graphics/GeometryScript.h"
#include "Graphics/MeshGeneration.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Graphics/Render/Scene/WorldExtraction.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;


namespace
{
// Demo's Portal1 (DemoGame.cpp:145-153): its transform and its component's edges and normal.
const Vector3f PortalTranslation(-2.75f, 9.f, 0.f);
const Vector3f PortalRotation(math::PI_OVER_TWO, 0.f, 0.f);
const Vector3f PortalNormal(0.f, 0.f, -1.f);
const Vector3f PortalEdge1(0.75f, 0.f, 0.f);
const Vector3f PortalEdge2(0.f, 0.8f, 0.f);

// FromMesh's slots per call at most: the mesh, the model and its default material. Fewer once identical transients share a
// slot (decision 19: every default material is one).
constexpr uint32 MaxSlotsPerQuad = 3u;


/**
 * A world as Demo's BuildWorld leaves it around its portal (DemoGame.cpp:68-153; its drawn transients, not its cooked
 * models): Pillar, Cube, Light 1 and Ceiling, then Portal1 with Demo's transform and component, an entity after it, and the
 * ECS floor. The ECS world has no Comp_Portal or Comp_Light pool. The streamable test world first: it outlives every handle
 * the world holds.
 */
struct SPortalWorld
{
	SPortalWorld ()
	{
		(void)World.Initialize();
		const auto spawn = [this] (FStringView Name, graphics::SMesh&& Mesh, const Vector3f& Translation)
		{
			memory::TRefShared<CEntity> entity = World.SpawnEntity(Name);
			entity->RenderModel->Model = graphics::SRenderModel::FromMesh(std::move(Mesh));
			entity->Transform.SetTranslation(Translation);
			return entity;
		};
		(void)spawn(
			"Pillar", graphics::mesh::GenerateCube(Vector3f(.65f, 1.8f, .65f), 1u), Vector3f(-2.5f, -0.2f, 0.f));
		(void)spawn("Cube", graphics::mesh::GenerateCube(Vector3f(1.f), 1u), Vector3f(1.5f, 0.f, -1.5f));
		(void)spawn("Light 1", graphics::mesh::GenerateSphere(.3f, 12u, 12u), Vector3f(0.f, 2.f, -3.f));
		graphics::SGeometryScript ceilingScript;
		ceilingScript.Ops.Add({
			graphics::SGeometryScript::EShape::Rect, graphics::SGeometryScript::EMergeOp::AddBase, Vector2f(0.f, 0.f),
			Vector2f(5.1f, 3.f)
		});
		ceilingScript.Ops.Add({
			graphics::SGeometryScript::EShape::Rect, graphics::SGeometryScript::EMergeOp::Cut, Vector2f(-1.5f, 0.f),
			Vector2f(0.5f, 0.8f)
		});
		memory::TRefShared<CEntity> ceiling =
			spawn("Ceiling", graphics::mesh::BuildFromScript(ceilingScript), Vector3f(-0.5f, 9.f, 0.f));
		ceiling->Transform.SetRotation(math::PI_OVER_TWO, 0.f, 0.f);
		ceiling->Transform.SetScale({ 1.5f, 1.f, 1.f });

		Portal = World.SpawnEntity("Portal1");
		Portal->Transform.SetTranslation(PortalTranslation);
		Portal->Transform.SetRotation(PortalRotation);
		Portal->Portal = memory::NewShared<graphics::Comp_Portal>();
		Portal->Portal->Normal = PortalNormal;
		Portal->Portal->Edge1 = PortalEdge1;
		Portal->Portal->Edge2 = PortalEdge2;

		(void)spawn("After", graphics::mesh::GenerateCube(Vector3f(.5f), 1u), Vector3f(3.f, 0.f, 0.f));

		CWorld& ecs = World.GetEcsWorld();
		Floor = ecs.Spawn();
		ecs.Add<Comp_LocalTransform>(Floor, Vector3r::DownVector * 1.f);
		ecs.Add<Comp_WorldTransform>(Floor);
		ecs.Add<graphics::Comp_RenderModel>(
			Floor, graphics::SRenderModel::FromMesh(graphics::mesh::GenerateGrid(10.f, 10.f, 4u, 4u)));
		World.Update(0.0f);   // Finalize: the ECS floor's world transform
	}

	[[nodiscard]] uint32 LiveSlots () const { return Models.World.Table.GetLiveCount(); }

	// The live slots of one asset type (the slot table's type column).
	[[nodiscard]] uint32 LiveSlotsOf (assets::EAssetTypeIndex Type) const
	{
		uint32 count = 0u;
		Models.World.Table.ForEachLive([this, Type, &count] (assets::HAsset Slot)
		{
			count += Models.World.Table.GetAssetType(Slot) == Type ? 1u : 0u;
		});
		return count;
	}

	test::CModelTestWorld Models;
	CWorldScene World;
	graphics::CGpuScene Scene;
	memory::TRefShared<CEntity> Portal;
	EntityId Floor;   // the ECS floor
};


uint32 CountPools (const CWorld& World)
{
	uint32 count = 0u;
	World.ForEachPool([&count] (const IComponentPool&) { ++count; });
	return count;
}

std::span<const uint8> AsBytes (const void* Data, size_t Size)
{
	return std::span<const uint8>(static_cast<const uint8*>(Data), Size);
}

// The mesh-contents line of a model's mesh (MeshContentsLine.h, over the payload's own spans); empty when either is not Ready.
FString MeshLineOf (const assets::TAssetPtr<graphics::SRenderModel>& Model)
{
	if (!Model.IsReady())
	{
		return {};
	}
	const assets::TAssetPtr<graphics::SMesh> mesh = Model->Mesh.Resolve();
	if (!mesh.IsReady())
	{
		return {};
	}
	assets::SMeshContents contents;
	contents.Vertices = AsBytes(mesh->Vertices.Data, uint64 { mesh->Vertices.size() } * assets::SVertexBytes);
	contents.Indices = AsBytes(mesh->Indices.Data, uint64 { mesh->Indices.size() } * sizeof(uint32));
	contents.RtVertices = AsBytes(mesh->RtVertices.Data, mesh->RtVertices.size());
	contents.Sections = std::span<const graphics::SMeshSection>(mesh->Sections.Data, mesh->Sections.size());
	contents.BoundsMin = mesh->BoundsMin;
	contents.BoundsMax = mesh->BoundsMax;
	return assets::FormatMeshContentsLine(contents);
}

// MeshKernel-Demo.txt's frozen line for Call ("transient <Call> vb ... stats ..."), without "transient <Call> ".
std::optional<FString> GoldenTransientLine (FStringView Call)
{
	const std::optional<std::vector<uint8>> bytes =
		platform::ReadFileBytes(paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / "MeshKernel-Demo.txt");
	if (!bytes)
	{
		return std::nullopt;
	}
	const FString text =
		FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
			.Replace("\r\n", "\n");
	const FString prefix = FString::Format("transient {} ", Call);
	for (const FStringView line : text.View().Split('\n'))
	{
		if (line.StartsWith(prefix.View()))
		{
			return FString(line.RightChop(prefix.Len()));
		}
	}
	return std::nullopt;
}

bool SameTransform (const DirectX::XMFLOAT3X4& A, const DirectX::XMFLOAT3X4& B)
{
	return std::memcmp(&A, &B, sizeof(A)) == 0;
}


// The instances the last extraction gave Scene, in order: a copy of its frame instances, taken right after the
// ExtractRenderScene call (every configuration).
struct SExtractedFrame
{
	explicit SExtractedFrame (const graphics::CGpuScene& Scene)
		: Instances(test::CGpuSceneTestAccess::FrameInstances(Scene))
	{}

	// The legacy list's instances (Key bit 62), then the ECS's (bit 63).
	[[nodiscard]] std::vector<graphics::SSceneInstance> Legacy () const
	{
		std::vector<graphics::SSceneInstance> legacy;
		for (const graphics::SSceneInstance& instance : Instances)
		{
			if ((instance.Key >> 62u) == 1u)
			{
				legacy.push_back(instance);
			}
		}
		return legacy;
	}

	[[nodiscard]] const graphics::SSceneInstance* Find (uint64 Key) const
	{
		for (const graphics::SSceneInstance& instance : Instances)
		{
			if (instance.Key == Key)
			{
				return &instance;
			}
		}
		return nullptr;
	}

	std::vector<graphics::SSceneInstance> Instances;
};


#if FRT_WITH_DEV_TOOLS
// The test hook, cleared again when it goes.
struct SHookGuard
{
	explicit SHookGuard (TUniqueFunction<void(CWorldScene&)> Hook)
	{
		graphics::detail::SetExtractionTestHook(std::move(Hook));
	}

	~SHookGuard () { graphics::detail::SetExtractionTestHook({}); }

	SHookGuard (const SHookGuard&) = delete;
	SHookGuard& operator= (const SHookGuard&) = delete;
};
#endif

uint64 KeyOf (const CEntity& Entity)
{
	return (1ull << 62u) | Entity.Id;
}

/**
 * M9a's legacy-list instances (WorldExtraction.cpp at ed6c2297, :117-184), computed without writing anything: an enabled
 * portal's bVisible was the option (M9a's write, :154), every other entity's its own; then a Ready model and bVisible made an
 * instance, with the same fields.
 */
std::vector<graphics::SSceneInstance> M9aLegacyInstances (const CWorldScene& World, bool bShowPortalMeshes)
{
	std::vector<graphics::SSceneInstance> instances;
	for (const memory::TRefShared<CEntity>& ref : World.GetEntities())
	{
		const CEntity* entity = ref.GetRawIgnoringLifetime();
		if (entity == nullptr || !entity->RenderModel)
		{
			continue;
		}
		const bool bVisible =
			entity->Portal && entity->Portal->bEnabled ? bShowPortalMeshes : entity->RenderModel->bVisible;
		if (entity->RenderModel->Model.IsReady() && bVisible)
		{
			graphics::SSceneInstance& instance = instances.emplace_back();
			instance.Model = entity->RenderModel->Model.Get();
			instance.ModelHandle = entity->RenderModel->Model.GetHandle().Handle;
			instance.ObjectToWorld = entity->Transform.GetRaytracingTransform();
			instance.Key = KeyOf(*entity);
			instance.bHelper = static_cast<bool>(entity->Portal);
		}
	}
	return instances;
}
}


// Each portal entity has edges of its own, so each quad BuildPortalMeshes could make is a mesh of its own: the mesh and model
// counts are exact whether identical transients share a slot (decision 19) or not, and only the default material's count
// depends on that (one shared slot, or one per call).
TEST(
	WorldExtractionReadOnly,
	BuildPortalMeshesGivesEveryPortalWithARenderModelAReadyQuadEnabledOrNotAndASecondCallMakesNothing)
{
	FRT_TEST_MEMORY_POOL();
	SPortalWorld fixture;
	const auto addPortal = [&fixture] (FStringView Name, float EdgeScale)
	{
		memory::TRefShared<CEntity> entity = fixture.World.SpawnEntity(Name);
		entity->Portal = memory::NewShared<graphics::Comp_Portal>(*fixture.Portal->Portal);
		entity->Portal->Edge1 = PortalEdge1 * EdgeScale;
		entity->Portal->Edge2 = PortalEdge2 * EdgeScale;
		return entity;
	};
	memory::TRefShared<CEntity> disabled = addPortal("Disabled portal", 1.5f);
	disabled->Portal->bEnabled = false;
	memory::TRefShared<CEntity> withModel = addPortal("Portal with a model", 2.f);
	withModel->RenderModel->Model = graphics::SRenderModel::FromMesh(graphics::mesh::GenerateCube(Vector3f(.25f), 1u));
	const assets::HAsset ownModel = withModel->RenderModel->Model.GetSlot();
	memory::TRefShared<CEntity> noRenderModel = addPortal("Portal without a render model", 2.5f);
	noRenderModel->RenderModel.Release();
	memory::TRefShared<CEntity> plain = fixture.World.SpawnEntity("No portal, no model");
	ASSERT_FALSE(fixture.Portal->RenderModel->Model.IsValid());

	const uint32 before = fixture.LiveSlots();
	const uint32 meshesBefore = fixture.LiveSlotsOf(fixture.Models.MeshIndex);
	const uint32 modelsBefore = fixture.LiveSlotsOf(fixture.Models.ModelIndex);
	graphics::BuildPortalMeshes(fixture.World);
	EXPECT_EQ(fixture.LiveSlotsOf(fixture.Models.MeshIndex), meshesBefore + 2u)
		<< "a quad mesh for the enabled and the disabled portal, for no other entity";
	EXPECT_EQ(fixture.LiveSlotsOf(fixture.Models.ModelIndex), modelsBefore + 2u) << "and a quad model each";
	EXPECT_GE(fixture.LiveSlots(), before + 4u);
	EXPECT_LE(fixture.LiveSlots(), before + 2u * MaxSlotsPerQuad)
		<< "and at most a default material each: nothing else";
	ASSERT_TRUE(fixture.Portal->RenderModel->Model.IsReady()) << "the enabled portal's quad, Ready on return";
	ASSERT_TRUE(disabled->RenderModel->Model.IsReady()) << "the disabled portal's quad too (decision 23, [86])";
	EXPECT_NE(fixture.Portal->RenderModel->Model.GetSlot(), disabled->RenderModel->Model.GetSlot());
	EXPECT_EQ(withModel->RenderModel->Model.GetSlot(), ownModel) << "a portal with a model keeps it";
	EXPECT_FALSE(noRenderModel->RenderModel) << "a portal without a render model gets none";
	EXPECT_FALSE(plain->RenderModel->Model.IsValid()) << "an entity without a portal gets none";
	for (const memory::TRefShared<CEntity>& portal : { fixture.Portal, disabled })
	{
		SCOPED_TRACE(portal->Name.CStr());
		const graphics::Comp_Portal& cp = *portal->Portal;
		const FString quadLine = MeshLineOf(
			graphics::SRenderModel::FromMesh(graphics::mesh::BuildPortalQuad(cp.Edge1, cp.Edge2, cp.Normal)));
		ASSERT_FALSE(quadLine.IsEmpty());
		EXPECT_EQ(MeshLineOf(portal->RenderModel->Model).View(), quadLine.View())
			<< "BuildPortalQuad of the portal's edges and normal";
	}

	const assets::HAsset quad = fixture.Portal->RenderModel->Model.GetSlot();
	const assets::HAsset disabledQuad = disabled->RenderModel->Model.GetSlot();
	const uint32 built = fixture.LiveSlots();
	graphics::BuildPortalMeshes(fixture.World);
	EXPECT_EQ(fixture.LiveSlots(), built) << "a second call makes nothing";
	EXPECT_EQ(fixture.Portal->RenderModel->Model.GetSlot(), quad);
	EXPECT_EQ(disabled->RenderModel->Model.GetSlot(), disabledQuad);

	graphics::SRenderExtractOptions options;
	options.bShowPortalMeshes = true;
	graphics::ExtractRenderScene(fixture.World, options, fixture.Scene);
	const SExtractedFrame frame(fixture.Scene);
	EXPECT_NE(frame.Find(KeyOf(*fixture.Portal)), nullptr) << "the enabled portal's quad is shown";
	EXPECT_EQ(frame.Find(KeyOf(*disabled)), nullptr) << "the disabled portal's never is (decision 24)";
	EXPECT_NE(frame.Find(KeyOf(*withModel)), nullptr) << "an enabled portal's own model follows the same rule";
}

// Decision 24: the option is read, never written. Started with the portal's bVisible false, so M9a's rule (bVisible) would
// never show it and M9a's write would have set it.
TEST(WorldExtractionReadOnly, TheOptionShowsAnEnabledPortalsQuadWhateverItsBVisibleAndExtractionWritesNothing)
{
	FRT_TEST_MEMORY_POOL();
	SPortalWorld fixture;
	graphics::BuildPortalMeshes(fixture.World);
	ASSERT_TRUE(fixture.Portal->RenderModel->Model.IsReady());
	fixture.Portal->RenderModel->bVisible = false;
	const assets::HAsset quad = fixture.Portal->RenderModel->Model.GetSlot();
	const uint32 slots = fixture.LiveSlots();
	const CWorld& ecs = fixture.World.GetEcsWorld();
	const uint32 pools = CountPools(ecs);
	ASSERT_EQ(ecs.FindPool<graphics::Comp_Portal>(), nullptr) << "the fixture's ECS world has no Comp_Portal pool";

	for (const bool bShow : { false, true, false, true })
	{
		SCOPED_TRACE(testing::Message() << "bShowPortalMeshes " << bShow);
		graphics::SRenderExtractOptions options;
		options.bShowPortalMeshes = bShow;
		graphics::ExtractRenderScene(fixture.World, options, fixture.Scene);
		const SExtractedFrame frame(fixture.Scene);
		EXPECT_FALSE(fixture.Portal->RenderModel->bVisible) << "bVisible is not written";
		EXPECT_EQ(fixture.Portal->RenderModel->Model.GetSlot(), quad) << "the quad is not replaced";
		EXPECT_EQ(fixture.LiveSlots(), slots) << "no slot is registered";
		EXPECT_EQ(CountPools(ecs), pools) << "no ECS pool is created";
		EXPECT_EQ(ecs.FindPool<graphics::Comp_Portal>(), nullptr);
		const graphics::SSceneInstance* shown = frame.Find(KeyOf(*fixture.Portal));
		EXPECT_EQ(shown != nullptr, bShow) << "the quad is an instance exactly when the option is set";
		if (shown != nullptr)
		{
			EXPECT_TRUE(shown->bHelper) << "camera rays only";
			EXPECT_EQ(shown->ModelHandle, quad);
		}
		EXPECT_EQ(frame.Legacy().size(), bShow ? 6u : 5u)
			<< "Pillar, Cube, Light 1, Ceiling, After, and the quad when shown";
		EXPECT_EQ(frame.Instances.size(), frame.Legacy().size() + 1u) << "and the ECS floor";
	}
}

// The ECS part reads through const views (decision 25 (b)): a world whose ECS has no Comp_Portal or Comp_Light pool keeps its
// pool count, and has neither pool after any number of extractions. Seen failing with SceneExtraction's views taken through
// View() (the count grew by two at the first extraction).
TEST(WorldExtractionReadOnly, AWorldWithoutAnEcsPortalPoolKeepsItsPoolCountAcrossExtraction)
{
	FRT_TEST_MEMORY_POOL();
	SPortalWorld fixture;
	graphics::BuildPortalMeshes(fixture.World);
	const CWorld& ecs = fixture.World.GetEcsWorld();
	const uint32 pools = CountPools(ecs);
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		graphics::ExtractRenderScene(fixture.World, graphics::SRenderExtractOptions {}, fixture.Scene);
	}
	EXPECT_EQ(CountPools(ecs), pools);
	EXPECT_EQ(ecs.FindPool<graphics::Comp_Portal>(), nullptr);
	EXPECT_EQ(ecs.FindPool<graphics::Comp_Light>(), nullptr);
	EXPECT_NE(ecs.FindPool<graphics::Comp_RenderModel>(), nullptr)
		<< "the check can fail: the floor's pools are counted";
}

// The shown quad (PQ's "Before its last commit"): no switch shows it in a run, so the proof that decision 24's read draws what
// M9a's write drew is this one. Over Demo's portal setup with the option on, the legacy instances equal M9a's (its rule over
// the same world, its bVisible write made on a copy) - models, handles, Key, bHelper, transform, position - and the quad's mesh
// is FromMesh(BuildPortalQuad(...))'s and MeshKernel-Demo.txt's frozen line (M9a decision 19).
TEST(WorldExtractionReadOnly, OverDemosPortalSetupWithTheOptionOnTheInstancesAreM9asAndTheQuadIsTheGoldenMesh)
{
	FRT_TEST_MEMORY_POOL();
	SPortalWorld fixture;
	graphics::BuildPortalMeshes(fixture.World);
	ASSERT_TRUE(fixture.Portal->RenderModel->Model.IsReady());

	const FString call = assets::FormatPortalQuadCall(PortalEdge1, PortalEdge2, PortalNormal);
	const std::optional<FString> golden = GoldenTransientLine(call.View());
	ASSERT_TRUE(golden.has_value()) << "no `transient " << call.CStr()
		<< "` line in Core-Test/Assets/Golden/MeshKernel-Demo.txt";
	EXPECT_EQ(MeshLineOf(fixture.Portal->RenderModel->Model).View(), golden->View()) << call.CStr();
	EXPECT_EQ(
		MeshLineOf(
			graphics::SRenderModel::FromMesh(graphics::mesh::BuildPortalQuad(PortalEdge1, PortalEdge2, PortalNormal)))
			.View(),
		golden->View())
		<< "M9a's call gives the same line";

	for (const bool bShow : { true, false })
	{
		SCOPED_TRACE(testing::Message() << "bShowPortalMeshes " << bShow);
		graphics::SRenderExtractOptions options;
		options.bShowPortalMeshes = bShow;
		graphics::ExtractRenderScene(fixture.World, options, fixture.Scene);
		const SExtractedFrame frame(fixture.Scene);
		const std::vector<graphics::SSceneInstance> legacy = frame.Legacy();
		const std::vector<graphics::SSceneInstance> m9a = M9aLegacyInstances(fixture.World, bShow);
		ASSERT_EQ(legacy.size(), m9a.size());
		for (size_t i = 0u; i < legacy.size(); ++i)
		{
			SCOPED_TRACE(testing::Message() << "instance " << i);
			EXPECT_EQ(legacy[i].Key, m9a[i].Key);
			EXPECT_EQ(legacy[i].bHelper, m9a[i].bHelper);
			EXPECT_EQ(legacy[i].Model, m9a[i].Model);
			EXPECT_EQ(legacy[i].ModelHandle, m9a[i].ModelHandle);
			EXPECT_TRUE(SameTransform(legacy[i].ObjectToWorld, m9a[i].ObjectToWorld));
		}
		const graphics::SSceneInstance* quad = frame.Find(KeyOf(*fixture.Portal));
		ASSERT_EQ(quad != nullptr, bShow);
		if (quad != nullptr)
		{
			EXPECT_EQ(quad - frame.Instances.data(), 4)
				<< "after Pillar, Cube, Light 1 and Ceiling, before After: the entity order";
			EXPECT_TRUE(quad->bHelper);
			EXPECT_TRUE(SameTransform(quad->ObjectToWorld, fixture.Portal->Transform.GetRaytracingTransform()));
			EXPECT_EQ(MeshLineOf(fixture.Portal->RenderModel->Model).View(), golden->View())
				<< "the instance draws the golden quad";
		}
	}
}

// Decision 24's rule itself (graphics::IsLegacyInstance, which extraction reads), in every configuration, apart from what
// extraction emits: the cases above check extraction's instances (the scene's frame instances), this one the rule it calls.
// Seen failing with the rule reading a portal's bVisible too.
TEST(WorldExtractionReadOnly, TheInstanceRuleShowsAnEnabledPortalsQuadByTheOptionAloneAndEveryOtherEntityByItsBVisible)
{
	FRT_TEST_MEMORY_POOL();
	SPortalWorld fixture;
	graphics::BuildPortalMeshes(fixture.World);
	ASSERT_TRUE(fixture.Portal->RenderModel->Model.IsReady());
	graphics::SRenderExtractOptions shown;
	shown.bShowPortalMeshes = true;
	const graphics::SRenderExtractOptions hidden;

	CEntity& portal = *fixture.Portal;
	for (const bool bVisible : { true, false })
	{
		SCOPED_TRACE(testing::Message() << "the portal's bVisible " << bVisible);
		portal.RenderModel->bVisible = bVisible;
		EXPECT_TRUE(graphics::IsLegacyInstance(portal, shown))
			<< "the option shows an enabled portal's quad, whatever its bVisible";
		EXPECT_FALSE(graphics::IsLegacyInstance(portal, hidden));
		portal.Portal->bEnabled = false;
		EXPECT_FALSE(graphics::IsLegacyInstance(portal, shown)) << "a disabled portal's quad never";
		EXPECT_FALSE(graphics::IsLegacyInstance(portal, hidden));
		portal.Portal->bEnabled = true;
	}
	portal.RenderModel->bVisible = true;

	CEntity& pillar = *fixture.World.GetEntities()[0];
	ASSERT_FALSE(pillar.Portal);
	for (const graphics::SRenderExtractOptions& options : { shown, hidden })
	{
		SCOPED_TRACE(testing::Message() << "bShowPortalMeshes " << options.bShowPortalMeshes);
		pillar.RenderModel->bVisible = true;
		EXPECT_TRUE(graphics::IsLegacyInstance(pillar, options))
			<< "any other entity by its bVisible, whatever the option";
		pillar.RenderModel->bVisible = false;
		EXPECT_FALSE(graphics::IsLegacyInstance(pillar, options));
	}
	pillar.RenderModel->bVisible = true;

	memory::TRefShared<CEntity> noModel = fixture.World.SpawnEntity("No model");
	EXPECT_FALSE(graphics::IsLegacyInstance(*noModel, shown)) << "only a Ready model";
	memory::TRefShared<CEntity> noRenderModel = fixture.World.SpawnEntity("No render model");
	noRenderModel->RenderModel.Release();
	EXPECT_FALSE(graphics::IsLegacyInstance(*noRenderModel, shown));

	// Over Demo's portal setup, the entities it accepts are the ones M9a's extraction made instances, in the same order.
	for (const bool bShow : { true, false })
	{
		graphics::SRenderExtractOptions options;
		options.bShowPortalMeshes = bShow;
		std::vector<uint64> accepted;
		for (const memory::TRefShared<CEntity>& entity : fixture.World.GetEntities())
		{
			if (graphics::IsLegacyInstance(*entity, options))
			{
				accepted.push_back(KeyOf(*entity));
			}
		}
		std::vector<uint64> m9a;
		for (const graphics::SSceneInstance& instance : M9aLegacyInstances(fixture.World, bShow))
		{
			m9a.push_back(instance.Key);
		}
		EXPECT_EQ(accepted, m9a) << "bShowPortalMeshes " << bShow;
		EXPECT_EQ(accepted.size(), bShow ? 6u : 5u) << "Pillar, Cube, Light 1, Ceiling, After, and the quad when shown";
	}
}

// M9a decision 45 over a portal ([11]): a clone made after BuildPortalMeshes shares the quad's slot - its component is its
// own, its handle the same - and extracting the clone, with the option off or on, registers nothing.
TEST(WorldExtractionReadOnly, ACloneSharesTheQuadsSlotAndExtractingItRegistersNothing)
{
	FRT_TEST_MEMORY_POOL();
	SPortalWorld fixture;
	graphics::BuildPortalMeshes(fixture.World);
	const assets::HAsset quad = fixture.Portal->RenderModel->Model.GetSlot();
	const uint32 slots = fixture.LiveSlots();
	const uint32 refs = fixture.Models.World.CountOf(quad, assets::ESlotCount::Public);

	std::unique_ptr<CWorldScene> clone = fixture.World.Clone();
	const CEntity* clonedPortal = nullptr;
	for (const memory::TRefShared<CEntity>& entity : clone->GetEntities())
	{
		if (entity->Portal)
		{
			clonedPortal = entity.GetRawIgnoringLifetime();
		}
	}
	ASSERT_NE(clonedPortal, nullptr);
	EXPECT_NE(clonedPortal->RenderModel.GetRawIgnoringLifetime(), fixture.Portal->RenderModel.GetRawIgnoringLifetime())
		<< "a component of its own";
	EXPECT_EQ(clonedPortal->RenderModel->Model.GetSlot(), quad) << "the same slot";
	EXPECT_EQ(fixture.LiveSlots(), slots) << "no slot more";
	EXPECT_EQ(fixture.Models.World.CountOf(quad, assets::ESlotCount::Public), refs + 1u)
		<< "the check can fail: one AddRef, the clone's";

	for (const bool bShow : { false, true })
	{
		graphics::SRenderExtractOptions options;
		options.bShowPortalMeshes = bShow;
		graphics::ExtractRenderScene(*clone, options, fixture.Scene);
		EXPECT_EQ(fixture.LiveSlots(), slots) << "extracting the clone registers nothing (option " << bShow << ")";
		EXPECT_EQ(clonedPortal->RenderModel->Model.GetSlot(), quad);
	}
	clone.reset();
	EXPECT_EQ(fixture.Models.World.CountOf(quad, assets::ESlotCount::Public), refs);
}


// ---------------- decision 25 (d): the assert fires ----------------

#if FRT_WITH_DEV_TOOLS
// An equal write - the hook sets the portal's bVisible to the value it has - fires nothing (in-process). Started with
// bVisible (true) != bShowPortalMeshes (false): with M9a's two lines put back (the quad's FromMesh and the bVisible write) the
// digest's assert fired here, at the bVisible write.
TEST(WorldExtractionReadOnly, AnEqualWriteInsideExtractionFiresNothing)
{
	FRT_TEST_MEMORY_POOL();
	SPortalWorld fixture;
	graphics::BuildPortalMeshes(fixture.World);
	fixture.Portal->RenderModel->bVisible = true;
	graphics::SRenderExtractOptions options;
	options.bShowPortalMeshes = false;
	uint32 calls = 0u;
	CEntity* const portal = fixture.Portal.GetRawIgnoringLifetime();
	{
		SHookGuard hook([&calls, portal] (CWorldScene&)
		{
			portal->RenderModel->bVisible = portal->RenderModel->bVisible;
			++calls;
		});
		graphics::ExtractRenderScene(fixture.World, options, fixture.Scene);
		graphics::ExtractRenderScene(fixture.World, options, fixture.Scene);
	}
	EXPECT_EQ(calls, 2u) << "the hook runs once per extraction";
	EXPECT_TRUE(fixture.Portal->RenderModel->bVisible);
	graphics::ExtractRenderScene(fixture.World, options, fixture.Scene);
	EXPECT_EQ(calls, 2u) << "a cleared hook is not called";
}
#endif

#if FRT_WITH_DEV_TOOLS && FRT_ASSERTIONS_ENABLED
namespace
{
// The failed assert's exit code (platform::ExitOnCrash) in the children below.
constexpr int32 ExtractionAssertExit = 74;

enum class EExtractionWrite : uint8
{
	FlipVisible,         // the portal's RenderModel->bVisible
	OtherModel,          // the portal's RenderModel->Model, another model's handle
	CreatePool,          // an ECS pool, through the mutable View()
	RegisterTransient,   // a FromMesh
	ReAddUnread,         // a pool extraction does not read: the floor's Comp_LocalTransform removed and added again (same size)
	WriteUnread,         // a pool extraction does not read: the floor's Comp_LocalTransform moved (every pool's size and entities kept)
	WriteUnreadDense,    // the same pool, written through its dense array (GetData)
	WriteRead            // a pool extraction reads: the floor's Comp_RenderModel through the mutable Get (a write by its rule)
};

/**
 * "Core-Test --frt-test-child=extraction-<write>": Demo's portal setup with its quad built and bVisible (true) !=
 * bShowPortalMeshes (false), and a second ECS entity with a Comp_LocalTransform after the floor's, extracted once with the
 * hook making Write. Its assert ends the process with ExtractionAssertExit; 0 means extraction returned - whatever the
 * process's teardown does then (the fixture is not destroyed, so the asset heap's own check at unload would fail: that
 * crash exits with 0 too).
 */
int RunExtractionWrite (EExtractionWrite Write)
{
	platform::ExitOnCrash(ExtractionAssertExit);
	FRT_TEST_MEMORY_POOL();
	SPortalWorld fixture;
	graphics::BuildPortalMeshes(fixture.World);
	fixture.Portal->RenderModel->bVisible = true;
	CWorld& ecs = fixture.World.GetEcsWorld();
	ecs.Add<Comp_LocalTransform>(ecs.Spawn(), Vector3r::UpVector * 1.f);   // so the floor's is not the pool's last
	CEntity* const portal = fixture.Portal.GetRawIgnoringLifetime();
	const EntityId floor = fixture.Floor;
	const assets::TAssetPtr<graphics::SRenderModel> other = fixture.World.GetEntities()[0]->RenderModel->Model;
	graphics::detail::SetExtractionTestHook([Write, portal, floor, &other] (CWorldScene& World)
	{
		switch (Write)
		{
			case EExtractionWrite::FlipVisible: portal->RenderModel->bVisible = !portal->RenderModel->bVisible; break;
			case EExtractionWrite::OtherModel: portal->RenderModel->Model = other; break;
			case EExtractionWrite::CreatePool: (void)World.GetEcsWorld().View<const graphics::Comp_Portal>(); break;
			case EExtractionWrite::RegisterTransient:
				(void)graphics::SRenderModel::FromMesh(
					graphics::mesh::BuildPortalQuad(PortalEdge1, PortalEdge2, PortalNormal));
				break;
			case EExtractionWrite::ReAddUnread:
			{
				const Comp_LocalTransform local = World.GetEcsWorld().ConstPool<Comp_LocalTransform>().Get(floor);
				World.GetEcsWorld().Remove<Comp_LocalTransform>(floor);
				World.GetEcsWorld().Add<Comp_LocalTransform>(floor, local);
				break;
			}
			case EExtractionWrite::WriteUnread:
				World.GetEcsWorld().Get<Comp_LocalTransform>(floor).MoveBy(Vector3r::UpVector * 1.f);
				break;
			case EExtractionWrite::WriteUnreadDense:
				World.GetEcsWorld().Pool<Comp_LocalTransform>().GetData()[0].MoveBy(Vector3r::UpVector * 1.f);
				break;
			case EExtractionWrite::WriteRead: (void)World.GetEcsWorld().Get<graphics::Comp_RenderModel>(floor); break;
		}
	});
	graphics::ExtractRenderScene(fixture.World, graphics::SRenderExtractOptions {}, fixture.Scene);
	std::fputs("extraction returned: no assert fired\n", stderr);
	std::fflush(stderr);
	platform::ExitOnCrash(0);
	std::_Exit(0);
}

int RunFlipVisible (std::span<const FString>)
{
	return RunExtractionWrite(EExtractionWrite::FlipVisible);
}

int RunOtherModel (std::span<const FString>)
{
	return RunExtractionWrite(EExtractionWrite::OtherModel);
}

int RunCreatePool (std::span<const FString>)
{
	return RunExtractionWrite(EExtractionWrite::CreatePool);
}

int RunRegisterTransient (std::span<const FString>)
{
	return RunExtractionWrite(EExtractionWrite::RegisterTransient);
}

int RunReAddUnread (std::span<const FString>)
{
	return RunExtractionWrite(EExtractionWrite::ReAddUnread);
}

int RunWriteUnread (std::span<const FString>)
{
	return RunExtractionWrite(EExtractionWrite::WriteUnread);
}

int RunWriteUnreadDense (std::span<const FString>)
{
	return RunExtractionWrite(EExtractionWrite::WriteUnreadDense);
}

int RunWriteRead (std::span<const FString>)
{
	return RunExtractionWrite(EExtractionWrite::WriteRead);
}

const bool bFlipVisibleRegistered = test::RegisterChildMode("extraction-flip-visible", &RunFlipVisible);
const bool bOtherModelRegistered = test::RegisterChildMode("extraction-other-model", &RunOtherModel);
const bool bCreatePoolRegistered = test::RegisterChildMode("extraction-create-pool", &RunCreatePool);
const bool bRegisterTransientRegistered =
	test::RegisterChildMode("extraction-register-transient", &RunRegisterTransient);
const bool bReAddUnreadRegistered = test::RegisterChildMode("extraction-re-add-unread", &RunReAddUnread);
const bool bWriteUnreadRegistered = test::RegisterChildMode("extraction-write-unread", &RunWriteUnread);
const bool bWriteUnreadDenseRegistered = test::RegisterChildMode("extraction-write-unread-dense", &RunWriteUnreadDense);
const bool bWriteReadRegistered = test::RegisterChildMode("extraction-write-read", &RunWriteRead);


struct SChildResult
{
	int32 Code = -1;
	FString Errors;
	FString Output;
};


// Runs a child mode, waiting at most 10 s (then kills it: Code -1).
SChildResult RunChild (FStringView Mode)
{
	SChildResult result;
	const FString arguments[] = { FString(test::ChildModeSwitch) + Mode };
	test::CTestProcess child;
	FString error;
	if (!child.Start(platform::GetExecutablePath(), arguments, false, {}, &error))
	{
		result.Errors = error;
		return result;
	}
	child.CloseInput();
	result.Code = child.Wait(std::chrono::seconds(10));
	if (result.Code == -1)
	{
		child.Kill();
	}
	result.Output = child.ReadOutput();
	result.Errors = child.ReadErrors();
	return result;
}
}


// Decision 25 (d), case 1: a flipped bVisible (M9a's write) fails the world digest's assert.
TEST(WorldExtractionReadOnly, AVisibilityFlipInsideExtractionFailsTheWorldDigestInAChild)
{
	const SChildResult child = RunChild("extraction-flip-visible");
	ASSERT_NE(child.Code, -1) << "the child did not end within 10 s\n" << child.Output.CStr() << child.Errors.CStr();
	EXPECT_EQ(child.Code, ExtractionAssertExit) << child.Output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("ASSERT FAILED: bWorldDigestUnchanged")) << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("world digest")) << child.Errors.CStr();
}

// Case 2: another model's handle assigned to the portal (M9a's quad write) fails the world digest's assert.
TEST(WorldExtractionReadOnly, AnotherModelHandleInsideExtractionFailsTheWorldDigestInAChild)
{
	const SChildResult child = RunChild("extraction-other-model");
	ASSERT_NE(child.Code, -1) << "the child did not end within 10 s\n" << child.Output.CStr() << child.Errors.CStr();
	EXPECT_EQ(child.Code, ExtractionAssertExit) << child.Output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("ASSERT FAILED: bWorldDigestUnchanged")) << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("world digest")) << child.Errors.CStr();
}

// Case 3: an ECS pool created through the mutable View() fails the world digest's assert.
TEST(WorldExtractionReadOnly, AnEcsPoolCreatedInsideExtractionFailsTheWorldDigestInAChild)
{
	const SChildResult child = RunChild("extraction-create-pool");
	ASSERT_NE(child.Code, -1) << "the child did not end within 10 s\n" << child.Output.CStr() << child.Errors.CStr();
	EXPECT_EQ(child.Code, ExtractionAssertExit) << child.Output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("ASSERT FAILED: bWorldDigestUnchanged")) << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("world digest")) << child.Errors.CStr();
}

// Case 4: a FromMesh inside extraction fails the SNoTransientScope's assert, which names extraction's scope.
TEST(WorldExtractionReadOnly, AFromMeshInsideExtractionFailsTheNoTransientScopeInAChild)
{
	const SChildResult child = RunChild("extraction-register-transient");
	ASSERT_NE(child.Code, -1) << "the child did not end within 10 s\n" << child.Output.CStr() << child.Errors.CStr();
	EXPECT_EQ(child.Code, ExtractionAssertExit) << child.Output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("ASSERT FAILED: bOutsideEveryNoTransientScope")) << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("SNoTransientScope \"ExtractRenderScene\"")) << child.Errors.CStr();
}

// Beyond decision 25 (d)'s four: a pool extraction does not read, its size kept - the floor's Comp_LocalTransform removed and
// added again, which moves the pool's structural version - fails the world digest's assert.
TEST(WorldExtractionReadOnly, ARemoveAndAddInAPoolExtractionDoesNotReadFailsTheWorldDigestInAChild)
{
	const SChildResult child = RunChild("extraction-re-add-unread");
	ASSERT_NE(child.Code, -1) << "the child did not end within 10 s\n" << child.Output.CStr() << child.Errors.CStr();
	EXPECT_EQ(child.Code, ExtractionAssertExit) << child.Output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("ASSERT FAILED: bWorldDigestUnchanged")) << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("world digest")) << child.Errors.CStr();
}

// A write to a value of such a pool - the floor's Comp_LocalTransform moved, every pool's size and entities kept - fails it
// through the pool's version (IComponentPool::GetVersion). Seen failing with the versions of the pools extraction reads alone
// in the digest: the child exited with 0.
TEST(WorldExtractionReadOnly, AValueWriteInAPoolExtractionDoesNotReadFailsTheWorldDigestInAChild)
{
	const SChildResult child = RunChild("extraction-write-unread");
	ASSERT_NE(child.Code, -1) << "the child did not end within 10 s\n" << child.Output.CStr() << child.Errors.CStr();
	EXPECT_EQ(child.Code, ExtractionAssertExit) << child.Output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("ASSERT FAILED: bWorldDigestUnchanged")) << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("world digest")) << child.Errors.CStr();
}

// The same write through the pool's dense array, whose mutable GetData counts as a write to all of it. Seen failing while
// GetData handed the array out and moved no version: the child exited with 0.
TEST(WorldExtractionReadOnly, AWriteThroughAPoolsDenseArrayFailsTheWorldDigestInAChild)
{
	const SChildResult child = RunChild("extraction-write-unread-dense");
	ASSERT_NE(child.Code, -1) << "the child did not end within 10 s\n" << child.Output.CStr() << child.Errors.CStr();
	EXPECT_EQ(child.Code, ExtractionAssertExit) << child.Output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("ASSERT FAILED: bWorldDigestUnchanged")) << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("world digest")) << child.Errors.CStr();
}

// And a write to a pool extraction reads - the floor's Comp_RenderModel taken through the mutable Get, which bumps the pool's
// version, its size and entities kept.
TEST(WorldExtractionReadOnly, AMutableGetFromAPoolExtractionReadsFailsTheWorldDigestInAChild)
{
	const SChildResult child = RunChild("extraction-write-read");
	ASSERT_NE(child.Code, -1) << "the child did not end within 10 s\n" << child.Output.CStr() << child.Errors.CStr();
	EXPECT_EQ(child.Code, ExtractionAssertExit) << child.Output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("ASSERT FAILED: bWorldDigestUnchanged")) << child.Errors.CStr();
	EXPECT_TRUE(child.Errors.Contains("world digest")) << child.Errors.CStr();
}
#endif
#endif
