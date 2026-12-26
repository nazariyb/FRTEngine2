#pragma once

#include <optional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRef.h"
#include "Assets/Catalog/CatalogView.h"
#include "Assets/Registry/AssetQuery.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Reflect/TypeDesc.h"


namespace frt
{
struct SDiagnostic;
}


/**
 * Runtime queries (AssetManager-Design §10.6): an SAssetQuery run over an SCatalogView, the same code in dev and in a package,
 * so a query that works in Play works in the package. What a query means - types, operators, literals, comparison, order - is
 * the registry's query engine's too and written once (Assets/Registry/QueryValues.h); this executor adds where a key's column
 * is, what a package cannot answer, and the scan. A query compiles on each call; there is no plan to keep.
 *
 * What a query may name:
 * - the cooked keys of a type: its fields and computed tags with meta::CookTag, and what a rule file's Cook.CookedTags lists
 *   for it. A key counts as cooked when the view's table of the type has its column;
 * - $Type, $Name, $PrimaryName and $Chunk, and $Labels where Cook.CookedTags lists it.
 * What a package lacks does not compile, with COOK004: a key that is not cooked, rows of a type without meta::CookRowTags, an editor
 * scope (a folder, a label, text, `ref:`, `is:`, the other system columns), a reference literal that names nothing that ships.
 * A type of the scope without the key drops out, as in the editor; so does, unless a type term names it, one that no asset has
 * (a nested struct, an importer's settings). A type that has the key and does not cook it is an error, because the result would
 * depend on what was cooked. The scope is this executable's types, whatever the view holds, so the
 * same query compiles or fails alike in dev and in a package. The other errors are the editor's, word for word, and
 * have no code.
 *
 * Reference literals are the text forms a document may hold (§4.4): a mount path, "Alias:Name", and a row of a table behind
 * either, "/Project/Data/Ammo.frt#Row" or "Alias:Name#Row", by its key or one it was renamed from. A bare name is an editor form. A
 * table is named the same way or by its bare name ("Ammo" is "DataTable:Ammo").
 *
 * Order: the query's order key, then the asset's id, then the row's (a package has no paths).
 *
 * Threads: any, while the view is valid; the catalog's own rule holds for the catalog (dev: the main thread).
 */
namespace frt::assets
{
class ICatalog;

/**
 * The shipped assets (and imported sub-assets) Query matches, replacing Out. False with Out empty and OutError filled when the
 * query does not compile; COOK004 is its code when a package lacks what the query names, else it has none. A path literal
 * compiles only where the package keeps its paths (ICatalog::HasPathLookup).
 */
FRT_CORE_API bool RunCatalogQuery (
	const SCatalogView& View,
	const ICatalog& Catalog,
	const SAssetQuery& Query,
	std::vector<SAssetId64>& Out,
	SDiagnostic& OutError);

// The same over the rows of the shipped tables whose row type has meta::CookRowTags.
FRT_CORE_API bool RunCatalogQuery (
	const SCatalogView& View,
	const ICatalog& Catalog,
	const SAssetQuery& Query,
	std::vector<SRowKey>& Out,
	SDiagnostic& OutError);

/**
 * One value of a cooked key of a shipped asset, read as the record type RecordType: the asset's type must be it or derive from
 * it. A multi-value key gives its first value. False, Out untouched: no such asset, another type, no value, or a key that is
 * not cooked, which alone fills OutError (COOK004, whichever the asset is; otherwise its Code is 0).
 */
FRT_CORE_API bool ReadCatalogTag (
	const SCatalogView& View,
	const ICatalog& Catalog,
	SAssetId64 Id,
	reflect::TypeId RecordType,
	FStringView Key,
	STagValue& Out,
	SDiagnostic& OutError);


// ---------------- Reading a view ----------------

// The table of a type's shipped assets, or of a shipped table's rows; null for none.
[[nodiscard]] FRT_CORE_API const SCatalogTable* FindCatalogTypeTable (
	const SCatalogView& View,
	reflect::TypeId Type) noexcept;
[[nodiscard]] FRT_CORE_API const SCatalogTable* FindCatalogRowTable (
	const SCatalogView& View,
	SAssetId64 Owner) noexcept;
// The place of an id in a table's Ids.
[[nodiscard]] FRT_CORE_API std::optional<uint32> FindCatalogRow (const SCatalogTable& Table, uint64 Id) noexcept;
// The id of the row with that key: the row the key is pinned or renamed to, else the one named by its hash.
[[nodiscard]] FRT_CORE_API std::optional<uint64> FindCatalogRowId (
	const SCatalogTable& Table,
	FStringView RowKey) noexcept;
// By its name, byte for byte.
[[nodiscard]] FRT_CORE_API const SCatalogColumn* FindCatalogColumn (
	const SCatalogTable& Table,
	FStringView Name) noexcept;
// Each value a row has in a column, in the order it was written; none for an absent one.
FRT_CORE_API void ForEachCatalogValue (
	const SCatalogView& View,
	const SCatalogColumn& Column,
	uint32 Row,
	TFunctionRef<void(const STagValue& Value)> Visit);
// The text of a Name's or a String's cell: as it was written, and folded.
[[nodiscard]] FRT_CORE_API FStringView GetCatalogText (const SCatalogView& View, uint64 Cell) noexcept;
[[nodiscard]] FRT_CORE_API FStringView GetCatalogFoldedText (const SCatalogView& View, uint64 Cell) noexcept;
}
