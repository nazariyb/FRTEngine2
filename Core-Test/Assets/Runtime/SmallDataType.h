#pragma once

// N6Test.SmallData, the data asset of the runtime benchmarks' fixture (DataAssetFixture.h; M6 brief, piece N6): what a
// game's tuning record looks like - a few scalars, an enum, a name and a soft reference to another record.
//
// Engine headers only, and nothing of Core-Test's: StreamableBenchmarkTest's project layout
// (DISABLED_LaysTheTenThousandSetOutAsAProjectForTheEditorStartFigure) copies this very file into a project's Source as
// N6SmallData.h, so the project's game module registers the type its laid-out documents name, as Core-Test does.
//
// The descriptor is defined once, in the file that defines FRT_DATA_ASSET_FIXTURE_DESCRIPTOR before including this header
// (StreamableBenchmarkTest.cpp; the layout's N6SmallData.cpp); every other includer gets the declarations only.

#include "CoreTypes.h"
#include "Assets/AssetRef.h"
#include "Containers/String.h"
#include "Reflect/ReflectMacros.h"


namespace frt::test::dataset
{
enum class ESmallKind : uint8
{
	Plain,
	Rare,
	Epic,
	Mythic,
};


struct SSmallData
{
	int32 Count = 0;
	float Weight = 1.0f;
	double Ratio = 0.5;
	bool bEnabled = false;
	ESmallKind Kind = ESmallKind::Plain;
	FString Name;
	assets::TSoftAssetRef<SSmallData> Next;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::test::dataset::ESmallKind,
	FRT_ENUM_ENTRY(frt::test::dataset::ESmallKind, Plain),
	FRT_ENUM_ENTRY(frt::test::dataset::ESmallKind, Rare),
	FRT_ENUM_ENTRY(frt::test::dataset::ESmallKind, Epic),
	FRT_ENUM_ENTRY(frt::test::dataset::ESmallKind, Mythic));
FRT_DECLARE_TYPE(frt::test::dataset::ESmallKind, "N6Test.SmallKind");
FRT_DECLARE_TYPE(frt::test::dataset::SSmallData, "N6Test.SmallData");

#if defined(FRT_DATA_ASSET_FIXTURE_DESCRIPTOR)
FRT_REFLECT_STRUCT(frt::test::dataset::SSmallData, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Weight)
	FRT_FIELD(Ratio)
	FRT_FIELD(bEnabled)
	FRT_FIELD(Kind)
	FRT_FIELD(Name)
	FRT_FIELD(Next)
FRT_REFLECT_END()
#endif
