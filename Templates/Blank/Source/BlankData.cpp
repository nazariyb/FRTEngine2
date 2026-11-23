#include "BlankData.h"


// The descriptors of BlankData.h's types: each field serialized under its member's name, in this order. The enums are
// described by their declarations there. A generator's divisions are held to what it takes (MinShapeDivisions).
FRT_REFLECT_STRUCT(SBlankShapeRow, meta::TableRow)
	FRT_FIELD(Mesh)
	FRT_FIELD(Width)
	FRT_FIELD(Depth)
	FRT_FIELD(CellsWide, meta::Range(MinShapeDivisions, MaxShapeDivisions))
	FRT_FIELD(CellsDeep, meta::Range(MinShapeDivisions, MaxShapeDivisions))
	FRT_FIELD(Extent)
	FRT_FIELD(Subdivisions)
	FRT_FIELD(Radius)
	FRT_FIELD(Slices, meta::Range(MinShapeDivisions, MaxShapeDivisions))
	FRT_FIELD(Stacks, meta::Range(MinShapeDivisions, MaxShapeDivisions))
	FRT_FIELD(Material)
	FRT_FIELD(Translation)
	FRT_FIELD(bRayTraced)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(SBlankSceneData, meta::DataAsset)
	FRT_FIELD(CameraTranslation)
	FRT_FIELD(Shapes)
FRT_REFLECT_END()
