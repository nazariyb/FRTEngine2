#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "Assets/Archive.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"


/**
 * The one rewriter of references (design §4.4, §4.6). Whatever changes a reference in a YAML asset or a meta does it with
 * RewriteReferences: the dedupe's new GUIDs, the refresh of `path` hints, the replacement of an asset by another, a row's
 * new key. It works on the tree and knows no schema: a reference is a map with `$asset`, and what else it says of its
 * target is in `sub`, `row`, `id` and `path`. Reading and writing the file stay with ReadDocumentForWrite and
 * EmitDocument (DocumentWriters.h), or ParseMeta and EmitMeta.
 */
namespace frt::reflect
{
class CDataTreeEdit;
}


namespace frt::assets
{
/**
 * What a reference is to become. Of two forms:
 * - of one reference (OfReference): From is what the reference says, its GUID and its sub-asset or row as SArchiveRef::Id
 *   has them (0: the asset itself), and it says all that To says afterwards;
 * - of a whole asset (OfAsset): every reference to the GUID, whatever sub-asset or row of it, gets another GUID, a new
 *   hint or both, and keeps its `sub`, `row` and `id`.
 */
struct ReferenceChange_D
{
	SAssetId From;
	SArchiveRef To;
	bool bWholeAsset = false;

	[[nodiscard]] static ReferenceChange_D OfReference (const SAssetId& From, SArchiveRef To)
	{
		return ReferenceChange_D { From, std::move(To), false };
	}

	// NewPath: the asset's mount path for the hints; empty: they stay as they are.
	[[nodiscard]] static ReferenceChange_D OfAsset (const SGuid& From, const SGuid& To, FStringView NewPath = {})
	{
		return ReferenceChange_D { SAssetId { From, 0u }, SArchiveRef::MakeAsset(To, NewPath), true };
	}
};


/**
 * Changes the references in Tree, at any depth, as Changes say; true if something changed.
 *
 * - A reference is changed once: by the first change of its own, else by the first one of its whole asset. So swapping two
 *   assets is two changes, and none follows another.
 * - A GUID is found in any spelling SGuid::Parse takes. What says the same already stays as it is written.
 * - A hint is refreshed where the reference has one and To.Path is not empty; a reference without a hint gets none.
 * - Everything else stays as read: the order of the keys (a new `sub`, `row` or `id` comes where the canonical form has
 *   it), keys that no reference has, and whatever a `$note` holds.
 *
 * OutLeft gets the field path ("Layers.0.Texture"; empty: the tree's root) of each reference that a change of one
 * reference may mean and that is left as it is, in the document's order: a map that is no well-formed reference, so
 * that nothing says which sub-asset or row it means. Also there, whatever the form of the change: a To that no reference
 * can say (the null reference, a row with a sub-asset's label); and a hint to refresh that is no text, where everything
 * else of the reference changes.
 */
FRT_CORE_API bool RewriteReferences (
	reflect::CDataTreeEdit& Tree,
	std::span<const ReferenceChange_D> Changes,
	std::vector<FString>& OutLeft);
}
