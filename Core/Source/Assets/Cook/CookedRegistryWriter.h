#pragma once

#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Catalog/CatalogView.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Io/ChunkCodec.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Targets.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"
#include "Reflect/TypeDesc.h"


/**
 * The cooked registry's writer (AssetManager-Design §5.10; M6 decision 34, M8 decision 29; pieces I6, I7, I8): one
 * SCookedRegistryDesc in, the bytes of `Content/AssetRegistry.bin` out, in the format Assets/Catalog/CookedRegistry.h
 * lays out (cooked_registry::FormatVersion). A cooked sub-asset (a texture's `variant:<Space>`) is a record like any other -
 * its SAssetId's SubId, its own chunks, its own PATHS entries "file#label". No I/O and no asset registry, and of globals only
 * the hash functions and, for the view's types, the type registry: the same description always gives the same bytes (two cooks
 * of the same inputs are byte-identical, `cook --verify`), and a test can write a registry of synthetic records straight
 * through it (CookedRegistryTest's mount fixture). The cooker (Assets/Cook/Cooker.h) fills the description from the asset
 * registry.
 *
 * Order. Records go out ascending by SAssetId64 (IDS; the record index is the slot index), whatever order the description
 * lists them in; TYPES ascending by (kind, name bytes); CHUNKS by (asset, index); ALIASES, PATHS, PRIMARY and BUNDLES by
 * their keys; TYPETABLES and ROWTABLES as the view has them. STRINGS starts with the view's pool as it is, then interns the
 * types and their former names, the tables' column names, then the primary aliases and names and the bundle names in record
 * order; NAMES in record order. Hard dependencies keep the description's order per record, each target once.
 *
 * Refusals (false, the reason in OutError; nothing is written): a record without an id or asset type, two records with
 * one SAssetId64, a type name no SCookedTypeDesc describes (or of the wrong kind), two type names with one NameHash, more
 * than 65535 types or chunks of one record, a hard dependency on an id no record has, an alias that is a record's id or
 * maps to two ids, two different paths (or primary names) with one hash and different records - the collisions COOK002
 * names (the cooker checks them first, to name the assets; this is the writer's own guard) - and one path (under the
 * portable fold) given to two records, which is no collision but the caller's to settle (the cooker gives each path to
 * the record dev's FindByPath resolves it to); two bundle names with one hash (COOK002 too), a bundle member that no record
 * is; a table of the view whose type this process does not register or whose arrays do not fit its rows; more entries or
 * bytes than the format's u32 counts and offsets hold. Whether the view is of these records is the mount's to check, which
 * the cooker does with what it wrote.
 *
 * Compiled in every configuration; only the cooker and Core-Test call it (FRT_WITH_DEV_TOOLS hosts).
 */
namespace frt::assets
{
// One TYPES entry: an asset type's (Kind AssetType: TypeVersion its §6.2 TypeVersion, the hashes zero) or a reflected
// type's (TypeVersion its version; the cook SchemaHash, the DefaultsHash and the LayoutHash, which is checked at mount only
// with cooked_registry::TypeFlagLayoutChecked - rows loaded in place, none in M6).
struct SCookedTypeDesc
{
	ECookedTypeKind Kind = ECookedTypeKind::AssetType;
	FString Name;
	std::vector<FString> FormerNames;
	uint32 TypeVersion = 1u;
	uint16 Flags = 0u;
	hash::SContentHash SchemaHash;
	hash::SContentHash DefaultsHash;
	hash::SContentHash LayoutHash;
};

// The TYPES entry of an asset type or a reflected type as this process registers it; nullopt for an unknown or unbound one.
[[nodiscard]] FRT_CORE_API std::optional<SCookedTypeDesc> DescribeCookedAssetType (EAssetTypeIndex AssetType);
[[nodiscard]] FRT_CORE_API std::optional<SCookedTypeDesc> DescribeCookedReflectedType (reflect::TypeId Type);

// One chunk of a record, in chunk-index order (index 0 the Header): where it lies in the record's loose chunk file.
struct SCookedChunkDesc
{
	EIoChunkKind Kind = EIoChunkKind::Header;
	EChunkCodec Codec = EChunkCodec::None;
	uint64 Offset = 0u;
	uint32 StoredSize = 0u;
	uint32 RawSize = 0u;
	hash::SContentHash RawHash;
};

// A primary asset's bundle, by its declared name.
struct SCookedBundleDesc
{
	FString Name;
	std::vector<SAssetId64> Members;   // records of the cook, in any order; none: the bundle is there and nothing of it ships
};

struct SCookedRecordDesc
{
	SAssetId Id;                    // its SAssetId64 is MakeAssetId64(Id)
	FString AssetType;              // a TYPES name of kind AssetType ("frt.Raw")
	FString Type;                   // a TYPES name of kind Reflected; empty: none
	FString RowType;                // a table's row type; empty: none
	uint16 Flags = 0u;              // cooked_registry::RecordFlag*
	uint16 Chunk = 0u;              // §11.2's chunk; 0 in M6
	FString DebugName;              // NAMES, when the description has bDebugNames; empty: none
	std::vector<SCookedChunkDesc> Chunks;
	// The canonical targets of its hard edges (bRow: a row of the target table), each once, in a stable order.
	std::vector<std::pair<SAssetId64, bool>> HardDependencies;
	// The paths that resolve to it: its mount path, then those of its FormerPaths that dev resolves to it (the cooker leaves
	// out a path another live record holds or a former path another record wins, Assets/Cook/Cooker.h).
	std::vector<FString> Paths;
	FString PrimaryAlias;           // both set: in PRIMARY as Alias:Name
	FString PrimaryName;
	std::vector<FString> FormerNames;   // names Alias:Name still finds it by; one equal to PrimaryName under the fold adds nothing
	std::vector<SCookedBundleDesc> Bundles;
};

struct SCookedRegistryDesc
{
	ETarget Target = ETarget::Win64_D3D12;
	bool bDebugNames = true;
	bool bPathLookup = true;                 // Cook.PathLookup; false: the records' Paths are not written
	std::vector<SCookedTypeDesc> Types;      // every name the records use (others are left out)
	std::vector<SCookedRecordDesc> Records;
	// TYPETABLES and ROWTABLES: the runtime queries' view of exactly these records (BuildCatalogView). Null: neither is
	// written, so no query, no GetTag and no row key finds anything in the package.
	const SCatalogView* View = nullptr;
	// ALIASES: alias id -> canonical id (a record's, or a row's or sub-asset's of one: a pinned row, a renamed label).
	std::vector<std::pair<SAssetId64, SAssetId64>> Aliases;
	// PATHS' hash (null: cooked_registry::HashCookedText): a test seam that makes two paths collide (COOK002).
	uint64 (*HashPath) (FStringView MountPath) = nullptr;
	// The same for the names of bundles.
	uint64 (*HashBundle) (FStringView Name) = nullptr;
};

/**
 * The ALIASES a table needs so that the id a row's key gives finds the row as dev's alias index does (an id written before
 * the row was pinned or renamed): for each row (key, SubId) of the table Table whose SubId is not the id its key derives
 * (MakeSubId("row:" + key): a `$id` pin, a row renamed through the meta's SubAssets.Renamed), the derived id -> the row's
 * id, appended to Out in Rows' order. Left out: an empty key or one holding ':' (no row's), and a derived id that is
 * another row's SubId (that row keeps its own id). The cooker adds them after the live aliases, each where
 * no live alias has that id.
 */
FRT_CORE_API void AppendRowKeyAliases (const SGuid& Table, std::span<const std::pair<FString, uint64>> Rows,
	std::vector<std::pair<SAssetId64, SAssetId64>>& Out);

/**
 * Writes Desc as a cooked registry into Out (replaced); OutCookId: the CookId it wrote (the BLAKE3-160 of CHUNKS). False,
 * with the reason, on a refusal listed above.
 */
FRT_CORE_API bool WriteCookedRegistry (const SCookedRegistryDesc& Desc, std::vector<uint8>& Out, hash::SContentHash* OutCookId = nullptr,
	FString* OutError = nullptr);
}
