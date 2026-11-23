#pragma once

#include "CoreTypes.h"
#include "Assets/AssetRef.h"
#include "Containers/Array.h"
#include "Math/Math.h"
#include "Reflect/ReflectMacros.h"


// The game's data types (Docs/Assets.md, "Types and reflection"): what Content/Data/BlankScene.frt
// and Content/Data/BlankShapes.frt hold, and what BuildWorld spawns the world from (BlankGame.cpp). Declared here; their
// descriptors are in BlankData.cpp, the one place a module defines them. Blank's RegisterTypes registers them.

// Which of the engine's mesh generators makes a shape (Graphics/MeshGeneration.h).
enum class EBlankShapeMesh : uint8
{
	Grid,
	Cube,
	Sphere,
};

// A shape's material: one of the template's three material files (Content/Materials), which BuildWorld names. An enum, so
// a typo cannot name a file the material library would create; a reference to the material asset replaces it once
// materials are assets.
enum class EBlankShapeMaterial : uint8
{
	Floor,
	Shape,
	Light,
};

// A shape of the world: a row of BlankShapes.frt, whose key names the entity. Each generator reads its own parameters and
// none of the others'.
struct SBlankShapeRow
{
	EBlankShapeMesh Mesh = EBlankShapeMesh::Cube;
	// Grid: its size along x and z, and its cells along each (mesh::GenerateGrid).
	float Width = 1.f;
	float Depth = 1.f;
	uint32 CellsWide = 1u;
	uint32 CellsDeep = 1u;
	// Cube: its extent and subdivisions (mesh::GenerateCube).
	Vector3f Extent = Vector3f(1.f);
	uint32 Subdivisions = 0u;
	// Sphere: its radius, and its slices and stacks (mesh::GenerateSphere).
	float Radius = .5f;
	uint32 Slices = 16u;
	uint32 Stacks = 16u;
	EBlankShapeMaterial Material = EBlankShapeMaterial::Shape;
	Vector3f Translation = Vector3f(0.f);
	bool bRayTraced = true;
};

// The world BuildWorld builds (BlankScene.frt): where the camera stands, and the shapes to spawn, in that order. A shape is
// a hard row reference: the table loads with the scene.
struct SBlankSceneData
{
	Vector3f CameraTranslation = Vector3f(0.f);
	frt::TArray<frt::assets::TRowRef<SBlankShapeRow>> Shapes;
};

FRT_DECLARE_ENUM_REFLECTION(EBlankShapeMesh,
	FRT_ENUM_ENTRY(EBlankShapeMesh, Grid),
	FRT_ENUM_ENTRY(EBlankShapeMesh, Cube),
	FRT_ENUM_ENTRY(EBlankShapeMesh, Sphere));
FRT_DECLARE_TYPE(EBlankShapeMesh, "Blank.ShapeMesh");

FRT_DECLARE_ENUM_REFLECTION(EBlankShapeMaterial,
	FRT_ENUM_ENTRY(EBlankShapeMaterial, Floor),
	FRT_ENUM_ENTRY(EBlankShapeMaterial, Shape),
	FRT_ENUM_ENTRY(EBlankShapeMaterial, Light));
FRT_DECLARE_TYPE(EBlankShapeMaterial, "Blank.ShapeMaterial");

FRT_DECLARE_TYPE(SBlankShapeRow, "Blank.ShapeRow");
FRT_DECLARE_TYPE(SBlankSceneData, "Blank.SceneData");
