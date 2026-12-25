#include "DemoGame.h"

#include "Entity.h"
#include "WorldScene.h"
#include "Assets/AssetRefConst.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "ECS/Comp_Name.h"
#include "ECS/World.h"
#include "Graphics/FlyCamera.h"
#include "Graphics/GeometryScript.h"
#include "Graphics/MeshGeneration.h"
#include "Graphics/Model.h"
// MIGRATION v11: these three replace Input/InputActionLibrary.h (and EnginePaths.h, which only found the map's file).
#include "Input/InputActionData.h"
#include "Input/InputMapEvaluator.h"
#include "Input/InputSystem.h"
#include "Math/Comp_LocalTransform.h"
#include "Math/Comp_WorldTransform.h"


using namespace frt;
using namespace frt::graphics;

namespace
{
// The models and materials BuildWorld builds with, and the input map BeginPlay plays with: named by the GUIDs in their metas,
// so a rename or a move keeps them; the path is a hint the editor checks once (FRT_ASSET, Assets/AssetRefConst.h).
constexpr assets::SAssetRefConst SkullModel = FRT_ASSET("b62e4a7261214016b78654921ddcafbf", "/Project/Models/Skull/scene.gltf");
constexpr assets::SAssetRefConst DuckModel = FRT_ASSET("38cc1301eff24814951eedafd5800f8d", "/Project/Models/Duck/Duck.gltf");
constexpr assets::SAssetRefConst SponzaModel = FRT_ASSET("6a206175ca79435082bc96b57a22904d", "/Project/Models/Sponza/Sponza.gltf");
constexpr assets::SAssetRefConst FloorMaterial = FRT_ASSET("186096d5de0a4d97bd218ed55f297ac3", "/Project/Models/Floor/floor_mat0.frt");
constexpr assets::SAssetRefConst PillarMaterial = FRT_ASSET("a843e4d9a7e349d9867a62ed740aafeb", "/Project/Models/Pillar/pillar_mat0.frt");
constexpr assets::SAssetRefConst CubeMaterial = FRT_ASSET("58da2f02450d4cb8b97f75fc3a094821", "/Project/Models/Cube/cube_mat0.frt");
constexpr assets::SAssetRefConst LightMaterial = FRT_ASSET("59a213952b164ae4b126ea31db683ab1", "/Project/Light/light_mat0.frt");
// MIGRATION v11: the map is an asset, named by its GUID; version 10 passed its path to LoadOrCreateActionMap.
constexpr assets::SAssetRefConst FlyMap = FRT_ASSET("7e8d9bb3b8b7450b958b27b53d5f659c", "/Project/Input/IAM_Editor.frt");

// MIGRATION v11: ReadFlyCameraInput is game code now, copied from Templates/Demo/Source with this helper of its own.
float AxisValue (const input::CInputMapEvaluator& Input, FStringView Name)
{
	const input::SInputActionState* state = Input.FindActionState(Name);
	return state != nullptr ? state->Value : 0.0f;
}

// What the fly camera does this frame, by the names IAM_Editor gives its actions.
SFlyCameraInput ReadFlyCameraInput (const input::CInputMapEvaluator& Input, const input::CInputSystem& Device, const Vector2f& LookDelta)
{
	SFlyCameraInput out;
	const input::SInputActionState* enableMove = Input.FindActionState("IA_EnableMove");
	out.bActive = enableMove != nullptr && enableMove->bDown;
	if (!out.bActive)
	{
		return out;
	}
	out.LookDelta = LookDelta;
	out.Move = Vector3f::ForwardVector * AxisValue(Input, "IA_MoveForward")
		+ Vector3f::LeftVector * AxisValue(Input, "IA_MoveLeft")
		+ Vector3f::UpVector * AxisValue(Input, "IA_MoveUp");
	out.Wheel = Device.GetMouseWheelDelta();
	return out;
}
}

void DemoGame::BuildWorld (const SGameContext& Context)
{
	CWorldScene& World = Context.World;
	// Models and materials are assets (module ABI 10): the world's load set holds them for as long as the world lives. One
	// wait: BuildWorld is a loading phase, so it counts as no synchronous load of gameplay.
	Context.WorldAssets.Preload({ SkullModel, DuckModel, SponzaModel, FloorMaterial, PillarMaterial, CubeMaterial, LightMaterial });
	Context.WorldAssets.WaitUntilComplete();
	// MIGRATION v11: TryGet in version 10, which gives an empty handle for an asset that did not load; LoadNow gives that one too,
	// so its entity shows it once its file is repaired.
	const auto material = [&Context] (const assets::SAssetRefConst& Ref) { return Context.Assets.LoadNow<SMaterial>(Ref); };
	const auto model = [&Context] (const assets::SAssetRefConst& Ref) { return Context.Assets.LoadNow<SRenderModel>(Ref); };

	World.Camera.Transform.SetTranslation(4.9f, 2.2f, -1.5f);
	World.Camera.Transform.SetRotation(-0.038f, -1.356f, .0f);

	// auto floor = World.SpawnEntity("Floor");
	// floor->RenderModel->Model = SRenderModel::FromMesh(mesh::GenerateGrid(10.f, 10.f, 16u, 16u), material(FloorMaterial));
	// floor->bRayTraced = true;
	// floor->Transform.SetTranslation(0.f, -1.f, 0.f);

	auto floorEnt = World.GetEcsWorld().Spawn();
	World.GetEcsWorld().Add<Comp_LocalTransform>(floorEnt, Vector3r::DownVector * 1.f);
	World.GetEcsWorld().Add<Comp_WorldTransform>(floorEnt);
	World.GetEcsWorld().Add<Comp_Name>(floorEnt, "Floor");
	World.GetEcsWorld().Add<Comp_RenderModel>(floorEnt,
		SRenderModel::FromMesh(
			mesh::GenerateGrid(10.f, 10.f, 16u, 16u),
			material(FloorMaterial)));

	auto pillar = World.SpawnEntity("Pillar");
	pillar->RenderModel->Model =
		SRenderModel::FromMesh(
			mesh::GenerateCube(Vector3f(.65f, 1.8f, .65f), 1),
			// mesh::GenerateCylinder(0.65f, 0.65f, 1.8f, 20u, 2u),
			material(PillarMaterial));
	pillar->bRayTraced = true;
	pillar->Transform.SetTranslation(-2.5f, -0.2f, 0.f);

	auto mirror = World.SpawnEntity("Mirror");
	mirror->RenderModel->Model =
		SRenderModel::FromMesh(
			mesh::GenerateQuad(3.f, 3.f),
			material(PillarMaterial));
	mirror->Transform.SetTranslation(3.f, 1.f, -.5f);
	mirror->Transform.SetRotation(0.f, 0.f, math::PI_OVER_TWO);

	auto cube = World.SpawnEntity("Cube");
	cube->RenderModel->Model =
		SRenderModel::FromMesh(
			mesh::GenerateCube(Vector3f(1.f), 1),
			material(CubeMaterial));
	cube->Transform.SetTranslation(1.5f, 0.f, -1.5f);

	// Cylinder = World->SpawnEntity();
	// Cylinder->RenderModel->Model = graphics::SRenderModel::FromMesh(mesh::GenerateCylinder(1.f, 0.5, 1.f, 10u, 10u));

	auto Sphere = World.SpawnEntity("Sphere");
	Sphere->RenderModel->Model = graphics::SRenderModel::FromMesh(mesh::GenerateSphere(.3f, 30u, 30u));

	auto skullEnt = World.SpawnEntity("Skull");
	skullEnt->RenderModel->Model = model(SkullModel);
	skullEnt->Transform.SetTranslation(-2.5f, 1.5f, 0.f);
	skullEnt->Transform.SetScale(Vector3f(.45f));
	skullEnt->RotationSpeed = Vector3f::UpVector * (math::PI_OVER_FOUR * 0.25f);

	auto duckEnt = World.SpawnEntity("Duck");
	duckEnt->RenderModel->Model = model(DuckModel);
	duckEnt->Transform.SetTranslation(0.f, 0.f, 0.f);

	// TODO: When Sponza is added, the renderer crashes. Probably multiple sections aren't handled properly
	auto sponzaEnt = World.SpawnEntity("Sponza");
	sponzaEnt->RenderModel->Model = model(SponzaModel);
	// sponzaEnt->Transform.SetTranslation(1.f, 0.f, 0.f);
	sponzaEnt->bRayTraced = false;

	auto lightSource1 = World.SpawnEntity("Light 1");
	lightSource1->RenderModel->Model =
		SRenderModel::FromMesh(mesh::GenerateSphere(.3f, 30u, 30u),
			material(LightMaterial));
	lightSource1->Transform.SetTranslation(0.f, 2.f, -3.f);

	graphics::SGeometryScript ceilingScript;
	using EShape = graphics::SGeometryScript::EShape;
	using EMerge = graphics::SGeometryScript::EMergeOp;

	// outer 10×6 wall
	ceilingScript.Ops.Add({ EShape::Rect, EMerge::AddBase,
		Vector2f(0.f, 0.f), Vector2f(5.1f, 3.f) });
	// window: 1×1.6 at (-1.5, 0)
	ceilingScript.Ops.Add({ EShape::Rect, EMerge::Cut,
		Vector2f(-1.5f, 0.f), Vector2f(0.5f, 0.8f) });
	// door: 0.8×2.4 at (1.5, -0.3)
	// ceilingScript.Ops.Add({ EShape::Rect, EMerge::Cut,
	// 	Vector2f(1.5f, -0.3f), Vector2f(0.4f, 1.2f) });

	auto ceiling = World.SpawnEntity("Ceiling");
	ceiling->RenderModel->Model =
		SRenderModel::FromMesh(
			graphics::mesh::BuildFromScript(ceilingScript),
			material(CubeMaterial));
	ceiling->bRayTraced = true;
	ceiling->Transform.SetTranslation(-0.5f, 9.f, 0.f);
	ceiling->Transform.SetRotation(math::PI_OVER_TWO, 0.f, 0.f);
	ceiling->Transform.SetScale({ 1.5f, 1.f, 1.f });

	auto portal = World.SpawnEntity("Portal1");
	// Window centre: the ceiling's cut at local (-1.5, 0), scaled by 1.5 and offset by -0.5.
	portal->Transform.SetTranslation(-2.75f, 9.f, 0.f);
	portal->Transform.SetRotation(math::PI_OVER_TWO, 0.f, 0.f);
	portal->Portal = memory::NewShared<graphics::Comp_Portal>();
	portal->Portal->Normal = Vector3f(0, 0, -1);       // faces interior
	portal->Portal->Edge1  = Vector3f(0.75f, 0, 0);    // half-width (0.5 scaled by the ceiling's 1.5)
	portal->Portal->Edge2  = Vector3f(0, 0.8f, 0);     // half-height
}

void DemoGame::BeginPlay (const SGameContext& Context)
{
	// MIGRATION v11: FlyActions = Context.InputActions.LoadOrCreateActionMap(...) became these three lines.
	// The map, and the actions it names with it. BeginPlay is a loading phase, as BuildWorld is, so LoadNow is no hitch here;
	// unlike TryGet it also gives the handle of a map that did not load, whose actions come once its file is repaired.
	Context.WorldAssets.Preload({ FlyMap });
	Context.WorldAssets.WaitUntilComplete();
	FlyInput = input::CInputMapEvaluator(Context.Assets.LoadNow<input::SInputActionMapData>(FlyMap));
}

void DemoGame::Tick (const SGameContext& Context, const SGameFrame& Frame)
{
	// MIGRATION v11: the engine evaluated every map before Tick; the game evaluates its own.
	// In a frame without input too (the editor's other panels have it): that releases what was held.
	FlyInput.Evaluate(Frame.Input.Device);
	// Flies on wall-clock time, so the camera still moves while the world is paused.
	if (Frame.Input.Device != nullptr)
	{
		// MIGRATION v11: reads the evaluator, not the map.
		const SFlyCameraInput fly = ReadFlyCameraInput(FlyInput, *Frame.Input.Device, Frame.Input.LookDelta);
		UpdateFlyCamera(Context.World.Camera, fly, Frame.RealDeltaSeconds, Frame.Input.ViewAspect);
	}
}
