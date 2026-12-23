#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * The DataTable builder (AssetManager-Design §7.1, §7.11, §8.13, §11.3; M6 decisions 15, 33; piece H6): a table - a `.frt`
 * document with `$type: frt.DataTable`, or a CSV through DataTable.Csv's Translate step (Importers/CsvTableImporter.h), whose
 * intermediate has the same tree shape - built into one value, its Header chunk with the table payload inline
 * (Assets/Types/CookedContainer.h). Facet None. Bucket "DataTable".
 *
 * Build, on a worker, never creating a typed instance (decision 15):
 * 1. the tree: the document parsed and upgraded as the DataAsset builder does (RunUpgraders runs the row type's upgraders
 *    on `Defaults:` and on every row), or, for a record with a Translate step, that step's intermediate
 *    (TableIntermediateValue, an Upstream input); the row type is `$rowType` (the CSV's RowType setting), taken through
 *    IBuildContext::GetType, a recorded Schema input (an empty table has no row to give the build service its row type);
 * 2. the rows' keys checked as the registry checks them (§3.6, §4.3): the key pattern, no case-only twin, a `$id` pin
 *    of `$` and 16 hex digits (a pin of 0 is 1), else MakeSubId("row:" + key), no id twice - each a ROW001 error, and any
 *    error fails the build; a row's value is a map of its fields or null (else DATA009); then the file's `.meta`
 *    SubAssets.Renamed, taken through IBuildContext::GetSubAssetRenames (that section alone is the input), applied as the
 *    registry applies it: a renamed row keeps its old label's id and is pinned (a CSV's row renames live there);
 * 3. rows in key order (byte order); each cooked with WriteCookedFromTree over [GetDefaultsTree(RowType), `Defaults:`,
 *    row], Cook variant, through one import table for the whole table (DataAssetBuilder.h's CImportTable), text-form
 *    references resolved first;
 * 4. a POD row type - bWorkerConstructible, no reference, no EditorOnly or transient field, every field a number, bool,
 *    enum, flags or a struct of them, aligned to at most 16 - is written in its in-memory layout (each field's cooked
 *    little-endian bytes at its offset, padding zero) with its LayoutHash, so the loader points into the decoded block;
 *    any other row type is written as each row's cooked stream;
 * 5. the payload: the sorted (RowId, Index) array, the pinned-alias array (pinned rows by MakeSubId("row:" + key)), the
 *    rows, the key strings (always kept in M6, decision 33) and, per meta::RuntimeIndex field, its values' sorted keys
 *    with the row indices in that order (a field whose kind the index does not cover - a reference, a container, a
 *    struct, a custom value - is written as an empty index and reported once as a warning);
 * 6. the Header: TypeVersion DataTableTypeVersion, TypeId = XXH3_64("frt.DataTable"), SchemaHash and LayoutHash those of
 *    the payload's header.
 * Settings: none keyed. A CSV's frt.CsvTableSettings are its Translate step's; a `.frt` table has none.
 */
namespace frt::assets
{
class IAssetBuilder;

inline constexpr FStringLiteral DataTableBucket = "DataTable";
// The value of a table's Translate step: the table document as a tree in its binary form (CDataTree::Serialize).
inline constexpr FStringLiteral TableIntermediateValue = "Intermediate";

// The DataTable builder, a stateless singleton (any thread).
[[nodiscard]] FRT_CORE_API const IAssetBuilder& GetDataTableBuilder () noexcept;
}
