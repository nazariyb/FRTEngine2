#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Archive.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Containers/StringView.h"


/**
 * What a reference may name, and so what a picker lists and what may be dropped or pasted into a reference cell: one rule for
 * all of them, without a window. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CRegistryView;
struct VcsSnapshot_D;


// What is picked for. The user cannot change any of it, but for the folder.
struct PickerRequest_D
{
	// Assets of this type and of those derived from it, or rows of such a type (bRow). InvalidTypeId: any asset.
	reflect::TypeId Target = reflect::InvalidTypeId;
	bool bRow = false;
	std::vector<reflect::TypeId> AllowedTypes;   // of them only these and what is derived from these; empty: all
	FString Folder;                              // a mount path: only what is in it or below; empty: everywhere
	bool bRequired = false;                      // to pick nothing is refused
	bool bExact = false;                         // nothing of a type derived from Target
	std::vector<SAssetId> Excluded;              // what a replacement is picked for: none of them

	[[nodiscard]] bool operator== (const PickerRequest_D&) const = default;
};


/**
 * Everything that may be picked, as a query: what a user types is searched within it (CDataView::SetScope). It cannot say of an
 * `image:` entry of a model whether the image lies in the model, nor what is exact and excluded, so its rows go through
 * MakePickerFilter (CDataView::SetFilter).
 */
[[nodiscard]] FRT_CORE_API SAssetQuery MakePickerQuery (const PickerRequest_D& Request);
[[nodiscard]] FRT_CORE_API std::function<bool(const CRegistryView& View, SRecordId Record)> MakePickerFilter (
	const PickerRequest_D& Request);
// False for an `image:` entry that only names an image file beside its model: the file is picked, never the entry.
[[nodiscard]] FRT_CORE_API bool IsPickable (const CRegistryView& View, SRecordId Record);
// Whether the request takes that record. OutRefusal says why not: "wants Texture, this is Material".
[[nodiscard]] FRT_CORE_API bool CanPick (
	const CRegistryView& View,
	const PickerRequest_D& Request,
	SRecordId Record,
	FString* OutRefusal = nullptr);
/**
 * Those of Assets that are there, that the request takes and that Typed, what the user searches for, matches; in the order of
 * Assets, each once: what stands above the list, the recent ones or the candidates for a broken reference. Vcs: what vcs:
 * asks for.
 */
[[nodiscard]] FRT_CORE_API std::vector<SRecordId> FindPickable (
	const CRegistryView& View,
	const PickerRequest_D& Request,
	std::span<const SAssetId> Assets,
	const SAssetQuery& Typed = {},
	std::shared_ptr<const VcsSnapshot_D> Vcs = nullptr);

// The reference to a record, as a field holds it; null for one that is gone. A sub-asset is named by its label, and by its id
// where the label leads to another one, as that of "B" does which was "A" when "C" was "B" (`SubAssets.Renamed`).
[[nodiscard]] FRT_CORE_API SArchiveRef MakeReference (const CRegistryView& View, SRecordId Record);
// What "Copy reference" copies: the reference as a text file holds it, `{ $asset: <guid>, path: /Project/T_Rust.png }`.
[[nodiscard]] FRT_CORE_API FString MakeReferenceText (const CRegistryView& View, SRecordId Record);
// The record that a copied text names: such a reference, a mount path with an optional "#label", "Alias:Name" or
// "DataTable:Name#Row". nullopt: it is no such text, or nothing is there.
[[nodiscard]] FRT_CORE_API std::optional<SRecordId> FindByReferenceText (const CRegistryView& View, FStringView Text);

// "Texture", "row of WeaponRow", "asset"; of a request with AllowedTypes these: "Texture or Material".
[[nodiscard]] FRT_CORE_API FString DescribePicked (const PickerRequest_D& Request);
// Up to MaxColumns keys of a row type, what a list of rows shows beside their names: its first searchable numbers and names.
[[nodiscard]] FRT_CORE_API std::vector<FString> FindRowColumns (reflect::TypeId RowType, uint32 MaxColumns = 3u);
}
#endif
