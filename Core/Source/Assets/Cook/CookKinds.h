#pragma once

#include "Core.h"
#include "CoreTypes.h"


namespace frt::assets
{
struct SAssetData;

// What the cook makes of a kind (M6 decision 32, M7 decision 35, M8 decision 29, M9a decision 38): converted, copied raw by the
// packager, or neither. A sub-asset's kind is its own (a texture's `variant:` is an frt.Texture, a model's `mesh:#flat` an
// frt.Mesh and its `material:` entries frt.Material).
enum class ECookKind : uint8
{
	Cooked,
	Raw,
	None,
};

// By the record, not its asset type alone: an input map or action ships cooked from its `.frt` document and raw from its
// legacy file (`.frtinputmap`, `.frtinputaction`), which only its own reader takes.
[[nodiscard]] FRT_CORE_API ECookKind GetCookKind (const SAssetData& Data) noexcept;
}
