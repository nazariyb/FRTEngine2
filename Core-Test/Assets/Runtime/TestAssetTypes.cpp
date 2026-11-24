// The reflected payload of the test asset-type family (TestAssetTypes.h): its descriptor, defined once.
#include "Assets/Runtime/TestAssetTypes.h"


FRT_REFLECT_STRUCT(frt::test::STestBlob)
	FRT_FIELD(Text)
	FRT_FIELD(Number)
FRT_REFLECT_END()
