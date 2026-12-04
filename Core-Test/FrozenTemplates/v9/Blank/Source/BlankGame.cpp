#include "BlankGame.h"

#include <span>

#include "EnginePaths.h"
#include "Entity.h"
#include "WorldScene.h"
#include "Assets/AssetRefConst.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Types/DataTable.h"
#include "Graphics/MeshGeneration.h"
#include "Graphics/Model.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Log/Log.h"


using namespace frt;
using namespace frt::graphics;

namespace
{
// The scene BuildWorld builds: named by the GUID in its meta, so a rename or a move keeps it; the path is a hint the editor
// checks once (FRT_ASSET, Assets/AssetRefConst.h).
constexpr assets::SAssetRefConst SceneAsset = FRT_ASSET("7c425d2180ca46f7a016c462d46a7e47", "/Project/Data/BlankScene.frt");

SMesh GenerateMesh (const SBlankShapeRow& Shape)
{
	switch (Shape.Mesh)
	{
	case EBlankShapeMesh::Grid:
		return mesh::GenerateGrid(Shape.Width, Shape.Depth, Shape.CellsWide, Shape.CellsDeep);
	case EBlankShapeMesh::Cube:
		return mesh::GenerateCube(Shape.Extent, Shape.Subdivisions);
	case EBlankShapeMesh::Sphere:
		return mesh::GenerateSphere(Shape.Radius, Shape.Slices, Shape.Stacks);
	}
	return SMesh();
}

const char* GetMaterialFile (EBlankShapeMaterial Material)
{
	switch (Material)
	{
	case EBlankShapeMaterial::Floor:
		return "Floor.frt";
	case EBlankShapeMaterial::Shape:
		return "Shape.frt";
	case EBlankShapeMaterial::Light:
		return "Light.frt";
	}
	return "Shape.frt";
}

// A shape's name: its row's key in the table (rows are contiguous, in key order).
FStringView GetShapeName (const assets::TDataTable<SBlankShapeRow>& Table, const SBlankShapeRow& Shape)
{
	const std::span<const SBlankShapeRow> rows = Table.GetRows();
	return Table.GetKey(static_cast<uint32>(&Shape - rows.data()));
}
}

void BlankGame::BuildWorld (const SGameContext& Context)
{
	CWorldScene& world = Context.World;
	CMaterialLibrary& materials = Context.Materials;
	// The project's Content/, where its materials are.
	const std::filesystem::path content = paths::GetProjectContentDir();

	// The scene, and through its hard row references the shapes' table, held by the world's load set for as long as the
	// world lives. One wait: BuildWorld is a loading phase, so it counts as no synchronous load of gameplay.
	Context.WorldAssets.Preload({ SceneAsset });
	Context.WorldAssets.WaitUntilComplete();
	const assets::TAssetPtr<SBlankSceneData> scene = Context.Assets.TryGet<SBlankSceneData>(SceneAsset);
	if (!scene)
	{
		return;   // it failed to load, and said why ([assets] LOAD...): an empty world
	}

	world.Camera.Transform.SetTranslation(scene->CameraTranslation);
	for (const assets::TRowRef<SBlankShapeRow>& reference : scene->Shapes)
	{
		const SBlankShapeRow* shape = reference.Get();
		const assets::TAssetPtr<assets::TDataTable<SBlankShapeRow>> table = reference.GetTable();
		if (shape == nullptr || !table)
		{
			continue;   // a row the table no longer has
		}
		const FStringView name = GetShapeName(*table, *shape);
		if (!CanGenerateShape(*shape))
		{
			// Validation refuses such a row (DATA002) where it has editor data; a cooked game or a hand-edited file can
			// still hold one, and the generator would divide by zero or assert.
			log::Error(log::Game, "BlankShapes row {}: its divisions are outside {}..{}, so it is not spawned", name, MinShapeDivisions,
				MaxShapeDivisions);
			continue;
		}
		auto entity = world.SpawnEntity(name);
		// MIGRATION v10: SRenderModel::FromMesh returns the handle (no memory::NewShared<SRenderModel> wrapper).
		entity->RenderModel->Model = SRenderModel::FromMesh(
			GenerateMesh(*shape),
			materials.LoadOrCreateMaterial(content / "Materials" / GetMaterialFile(shape->Material), {}));
		entity->bRayTraced = shape->bRayTraced;
		entity->Transform.SetTranslation(shape->Translation);
	}
}
