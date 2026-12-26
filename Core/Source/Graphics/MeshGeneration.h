#pragma once

#include "CoreTypes.h"
#include "Containers/Array.h"
#include "Graphics/Mesh.h"
#include "Math/Math.h"


namespace frt::graphics::mesh
{
FRT_CORE_API SMesh GenerateCube (const Vector3f& Extent, uint32 SubdivisionsCount);
FRT_CORE_API SMesh GenerateSphere (float Radius, uint32 SliceCount, uint32 StackCount);
FRT_CORE_API SMesh GenerateGeosphere (float Radius, uint32 SubdivisionsCount);
FRT_CORE_API SMesh GenerateCylinder (
	float BottomRadius,
	float TopRadius,
	float Height,
	uint32 SliceCount,
	uint32 StackCount);
FRT_CORE_API SMesh GenerateGrid (float Width, float Depth, uint32 CellCountWidth, uint32 CellCountDepth);
FRT_CORE_API SMesh GenerateQuad (float Width, float Depth);

void Subdivide (TArray<SVertex>& InOutVertices, TArray<uint32>& InOutIndices, uint32 SubdivisionsCount);
SVertex MidPoint (const SVertex& A, const SVertex& B);


namespace _private
{
void BuildCylinderCap (
	bool bTop,
	float Radius,
	float Height,
	uint32 SliceCount,
	TArray<SVertex>& OutVertices,
	TArray<uint32>& OutIndices);
}
}
