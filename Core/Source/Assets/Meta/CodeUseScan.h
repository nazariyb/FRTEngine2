#pragma once

#include "Core.h"
#include "CoreTypes.h"


/**
 * Reading what C++ source names of the assets: the uses of FRT_ASSET in a text. CodeUses.h holds what was found. Dev builds
 * only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
// The two forms of the macro.
enum class CodeUseForm_E : uint8
{
	GuidAndPath,
	PathOnly
};
}
#endif
