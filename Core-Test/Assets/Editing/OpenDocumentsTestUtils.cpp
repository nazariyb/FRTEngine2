#include "Assets/Editing/OpenDocumentsTestUtils.h"

#include "Reflect/ReflectMacros.h"


FRT_REFLECT_STRUCT(frt::test::documents::Weapon_D, meta::DataAsset)
	FRT_FIELD(Damage)
	FRT_FIELD(Range)
	FRT_FIELD(Name)
	FRT_FIELD(Levels)
FRT_REFLECT_END()
