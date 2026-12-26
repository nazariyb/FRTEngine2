#include "BlankData.h"


namespace
{
// Version 1 of Blank.ShapeRow (until M9a) named a shape's material by an enum of the template's three material files,
// EBlankShapeMaterial { Floor, Shape, Light } (default Shape), which BuildWorld turned into Content/Materials/<name>.frt.
// Version 2 holds a reference to the material asset: each name becomes that file's reference, by the GUID of its committed
// meta, with its mount path as the hint (the text form `{ $asset, path }`).
struct SFormerMaterial
{
	frt::FStringLiteral Name;
	frt::FStringLiteral Guid;
	frt::FStringLiteral Path;
};


constexpr SFormerMaterial FormerMaterials[] = {
	{ "Floor", "55f7bd0fe90549b99f3a850eed11b1b9", "/Project/Materials/Floor.frt" },
	{ "Shape", "38b60dc10f7b44c4a521f8867f856994", "/Project/Materials/Shape.frt" },
	{ "Light", "0830f233234c412ea36211829c6e3fb1", "/Project/Materials/Light.frt" },
};
constexpr const SFormerMaterial& FormerDefaultMaterial = FormerMaterials[1];   // Shape: version 1's C++ default

/**
 * Upgrade(1): a row's (or the table's Defaults') Material from version 1's enum name to the reference of the material it
 * named, so every row names the same material as before.
 * - A name of the enum, as an enum value is read (exactly), becomes its material's reference.
 * - A row that leaves the field out had the enum's default, Shape, unless the table's Defaults name a material (the row
 *   still takes theirs): it gets Shape's reference, since version 2's default is the null reference. Defaults that leave it
 *   out are left alone (the rows say it).
 * - Anything else is left as written: a reference map already, a null, or a name that is none of the three, which the
 *   gatherer reports at the row's Material as a value the reference cannot hold (DATA009, an error, as an unknown enum
 *   name was DATA004 before).
 */
bool UpgradeShapeRowV1 (frt::reflect::SUpgradeContext& Ctx, frt::reflect::SDataNodeRef Row)
{
	const SFormerMaterial* former = nullptr;
	if (const frt::reflect::SDataNodeRef material = Row.Find("Material"); material.IsValid())
	{
		if (material.GetKind() != frt::reflect::EDataNodeKind::Scalar)
		{
			return true;
		}
		const frt::FStringView name = material.GetText();
		for (const SFormerMaterial& candidate : FormerMaterials)
		{
			if (name == frt::FStringView(candidate.Name))
			{
				former = &candidate;
				break;
			}
		}
		if (former == nullptr)
		{
			return true;
		}
	}
	else
	{
		const frt::reflect::SDataNodeRef defaults = Ctx.GetDocument().Find("Defaults");
		if (defaults.IsValid() && (defaults.Node == Row.Node || defaults.Has("Material")))
		{
			return true;
		}
		former = &FormerDefaultMaterial;
	}
	const frt::reflect::SDataNodeRef reference = Row.AddMap("Material");
	return reference.IsValid() && reference.SetString("$asset", former->Guid)
		&& reference.SetString("path", former->Path);
}
}


// The descriptors of BlankData.h's types: each field serialized under its member's name, in this order. The enum is
// described by its declaration there. A generator's divisions are held to what it takes (MinShapeDivisions).
FRT_REFLECT_STRUCT(SBlankShapeRow, meta::TableRow, meta::Version(2), meta::Upgrade(1, &UpgradeShapeRowV1))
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
