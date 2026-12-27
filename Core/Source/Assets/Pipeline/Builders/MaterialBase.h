#pragma once

#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Reflect/DataTree.h"


/**
 * What a material's `base:` gives the material over it (AssetManager-Design §7.11, §14.1): the base's cooked Header read
 * back as a frt.Material tree. The one reading of a base, a pure function of bytes, so the Material builder, which gets
 * them from IBuildContext::GetUpstream, and an editor that shows the values a material inherits, which reads them from the
 * DDC on a worker, always agree. A builder source (Assets/BuilderVersions.inl, the Material row).
 */
namespace frt::assets
{
struct MaterialBase_D
{
	// The leaves the base decides, itself or through a base of its own, as a document would state them: a group with none is
	// left out, and a reference names its target by id (one to the base's own asset by the base's GUID).
	reflect::CDataTree Tree;
	uint64 Mask = 0u;   // those leaves as a present mask: bit i is graphics::MaterialLeafPaths[i]
};


/**
 * Reads Header, the "Header" value of the built frt.Material that Id names, into Out. False with OutWhy, a sentence without
 * the field it is about, for bytes that are no Header, one of another type, and one that another version of the type or of
 * its cook schema wrote; Out is then unspecified. Any thread.
 */
[[nodiscard]] FRT_CORE_API bool ReadMaterialBase (
	std::span<const uint8> Header,
	const SAssetId& Id,
	MaterialBase_D& Out,
	FString& OutWhy);

// An asset's id as the messages about a base name it: its GUID, and `#` with the sub-id when it has one.
[[nodiscard]] FRT_CORE_API FString DescribeMaterialId (const SAssetId& Id);
}
