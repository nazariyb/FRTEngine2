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

// The divisions the engine's generators take (Graphics/MeshGeneration.cpp): a grid divides by CellsWide - 1 and
// CellsDeep - 1, and a sphere asserts more than one slice and stack, so each needs at least 2; at most 1024 keeps every
// vertex and index count far inside uint32. The fields' meta::Range (BlankData.cpp) holds a document to them where it is
// validated (DATA002) and edited (the inspector clamps); BuildWorld skips a row outside them (CanGenerateShape), as a
// build without editor data checks no range.
inline constexpr uint32 MinShapeDivisions = 2u;
inline constexpr uint32 MaxShapeDivisions = 1024u;

// A shape of the world: a row of BlankShapes.frt, whose key names the entity. Each generator reads its own parameters and
// none of the others'. Every default is one its generator takes, so a row may leave any of them out.
struct SBlankShapeRow
{
	EBlankShapeMesh Mesh = EBlankShapeMesh::Cube;
	// Grid: its size along x and z, and its vertices along each (mesh::GenerateGrid: CellsWide - 1 cells across).
	float Width = 1.f;
	float Depth = 1.f;
	uint32 CellsWide = 2u;
	uint32 CellsDeep = 2u;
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

// Whether Row's own generator takes Row's divisions (MinShapeDivisions to MaxShapeDivisions); the other generators' fields
// are not read. False for a mesh kind this build does not know.
[[nodiscard]] constexpr bool CanGenerateShape (const SBlankShapeRow& Row) noexcept
{
	const auto takes = [] (uint32 Divisions) { return Divisions >= MinShapeDivisions && Divisions <= MaxShapeDivisions; };
	switch (Row.Mesh)
	{
	case EBlankShapeMesh::Grid:
		return takes(Row.CellsWide) && takes(Row.CellsDeep);
	case EBlankShapeMesh::Cube:
		return true;   // mesh::GenerateCube takes any extent, and reads no subdivisions yet
	case EBlankShapeMesh::Sphere:
		return takes(Row.Slices) && takes(Row.Stacks);
	}
	return false;
}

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
