#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Reflect/TypeDesc.h"


/**
 * What a reference that leads to nothing may have meant. One function, so that the message of REF001, the picker's "Locate"
 * and the fix-its all offer the same. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CRegistryView;
struct SArchiveRef;


// Why an asset is a candidate, the likeliest reason first.
enum class ReferenceCandidateReason_E : uint8
{
	OwnFile,      // the file that the named image entry of a model stands for
	FormerPath,   // it was once at the path that the reference names
	Content,      // it holds the bytes of the file that is gone
	FileName      // it has the same file name in another folder
};


struct ReferenceCandidate_D
{
	SAssetId Asset;
	FString Path;   // its mount path, a sub-asset's or row's with "#<label>"
	ReferenceCandidateReason_E Reason = ReferenceCandidateReason_E::FileName;

	[[nodiscard]] bool operator== (const ReferenceCandidate_D&) const = default;
};


/**
 * The assets that Reference may mean, the likeliest first, each once and with its best reason; empty: none. Type is what the
 * place that refers takes (its assets and those of derived types are candidates); reflect::InvalidTypeId takes any. A pure
 * function of the view, on any thread.
 */
[[nodiscard]] FRT_CORE_API std::vector<ReferenceCandidate_D> FindReferenceCandidates (
	const CRegistryView& View,
	const SArchiveRef& Reference,
	reflect::TypeId Type);
}
#endif
