#pragma once

#include <span>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Reflect/TypeDesc.h"


/**
 * What runtime queries read (AssetManager-Design §10.6): the shipped records' cooked tags as plain columns, the same in dev
 * and in a package. ICatalog::GetView hands it out: the dev catalog builds it from the registry's live view on demand, the
 * cooked one points it into the mounted file, and the query code sees no difference. Spans only: the catalog owns the
 * memory, and a view is valid until its next Tick or, in dev, the next GetView after a commit of the registry or after a type
 * registered.
 *
 * - Tables. Types holds one table per reflected type that has a shipped record or a cooked key, main assets and imported
 *   sub-assets together (SubAssets tells them apart). Rows holds one table per shipped table asset: always its row ids and
 *   the keys that do not name their row (KeyIds), its columns only where the row type has meta::CookRowTags. A type table's
 *   asset type is GetDefaultAssetType(Type), which whoever builds a view asserts.
 * - Cells are what the registry's STagColumn holds: an integer, the bits of a double, 0 or 1, an enum's number, a canonical
 *   asset id, a row key. Text is the exception: the raw string's offset in the low 32 bits and the folded string's in the
 *   high 32, both into Strings, where each string is stored as the cooked registry's STRINGS section stores one (a u32
 *   length, then that many UTF-8 bytes; CookedRegistry.h). So text compares folded without folding, and ties by the raw text.
 * - A value that is absent has its Present bit clear; its cell is 0 and means nothing.
 *
 * Any thread may read a view while it is valid.
 */
namespace frt::assets
{
struct SCatalogColumn
{
	FStringView Name;                      // "$Name", "Damage", "FireModes.Name"
	ETagType Type = ETagType::None;
	bool bMultiValue = false;
	std::span<const uint64> Cells;         // one a row; for a multi-value key the row's first value
	std::span<const uint64> Present;       // bit r % 64 of word r / 64
	std::span<const uint32> Ranges;        // multi-value: rows + 1 offsets into Pool
	std::span<const uint64> Pool;
};

// A row that is not named by its key's hash: pinned, or renamed.
struct SCatalogKeyId
{
	uint64 KeyHash = 0u;                   // the id that the key alone would give
	uint64 RowId = 0u;
};

struct SCatalogTable
{
	reflect::TypeId Type = reflect::InvalidTypeId;    // this executable's; a row table's row type
	SAssetId64 Owner;                                 // a row table's asset; a type table: none
	bool bRowColumns = false;                         // a row table with meta::CookRowTags; false: ids only
	std::span<const uint64> Ids;                      // ascending: asset ids, or row ids
	std::span<const uint64> SubAssets;                // type tables: bit r set for a sub-asset
	std::span<const SCatalogColumn> Columns;
	std::span<const SCatalogKeyId> KeyIds;            // row tables: ascending by KeyHash
};

struct SCatalogView
{
	std::span<const SCatalogTable> Types;             // by type name
	std::span<const SCatalogTable> Rows;              // by Owner
	std::span<const char> Strings;
	uint64 Revision = 0u;                             // changes when the content does
};
}
