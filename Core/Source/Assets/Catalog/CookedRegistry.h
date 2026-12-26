#pragma once

#include <bit>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Io/ChunkCodec.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Targets.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"
#include "Reflect/TypeDesc.h"


/**
 * The cooked runtime registry (AssetManager-Design §5.10, §11.5-§11.6; M6 decisions 33, 34; piece I6): what a package
 * knows of its assets before it reads one byte of them, as `Content/AssetRegistry.bin` beside a loose cook's
 * `Content/Chunks/` (from M12 the same bytes are a region of each pak). The cooker writes it
 * (Assets/Cook/CookedRegistryWriter.h); a Release host mounts it at start-up (§8.1 step 6) and reads it through ICatalog;
 * CLooseChunkSource (Assets/Io/LooseChunkSource.h) resolves chunks through its CHUNKS section. Compiled into Release.
 *
 * File format, version 3. Little endian, and read in place, so a host that mounts one is little endian too. A fixed
 * header, a section table, then the sections, each at a 16-byte aligned offset with zero padding between them. Every
 * integer is written byte by byte.
 *
 *   offset  0  "FRTCREG1"                         8  u32 FormatVersion (3)       12 u32 SectionCount (15)
 *          16  the target's name, 32 bytes, zero padded ("Win64-D3D12")
 *          48  CookId: the BLAKE3-160 of the CHUNKS section's bytes (20 bytes)
 *          68  u32 Flags (bit 0: debug names in NAMES, bit 1: path lookup, Cook.PathLookup)
 *          72  u32 RecordCount   76 u32 TypeCount   80 u32 ChunkCount
 *          84  u32 0                                     88 u64 HeaderHash: XXH3_64 of the header and the section table
 *                                                           with these 8 bytes zero
 *          96  section table, one 32-byte entry per section in ECookedSection order:
 *              { u32 Id; u32 Count; u64 Offset; u64 Size; u64 Hash = XXH3_64 of the section's Size bytes }
 *
 *   Ids        Count N: u64 SAssetId64[N], strictly ascending. A record's index is its slot index (lock-free reads).
 *   Records    Count N, columns each padded to 16 bytes: Guid 16 B[N]; SubId u64[N]; FirstChunk u32[N] (its first CHUNKS
 *              entry, ~0 with no chunk); DebugName u32[N] (a NAMES offset, ~0 none); AssetType u16[N] (a TYPES index);
 *              Type u16[N], RowType u16[N] (TYPES indices, 0xFFFF none; a table's row type, rows or none); Flags u16[N]
 *              (1 Override, 2 Primary); Chunk u16[N]; ChunkCount u16[N].
 *   Removes    Count 0 in M6: u64 tombstones of lower paks' ids (a Base cook removes nothing).
 *   HardDeps   Count M: u32 Offsets[N + 1] (padded to 16), u64 Targets[M] (canonical ids, padded), u8 Flags[M] (1: a row
 *              of the target table). The preload closure's edges (§8.5 step 1), in a stable order, each target once; from
 *              M9a a model's include its own mesh and materials (its record's Hard edges inside its file, the G1 amendment).
 *   Closure    Count 0: nothing fills it.
 *   Aliases    Count K: u64 Alias[K] strictly ascending, then u64 Canonical[K]: what dev's lookup finds for each id that was
 *              retired, where that ships - by a live alias or, when Safety.IdLedger is on and none has the id, by the id
 *              ledger - a whole-GUID one also as {GUID, s} -> each cooked sub-asset s of its record (a texture's variants) and
 *              each row s of its table; then the row-key aliases of each table (the id a row's key derives -> the row's id, for
 *              a pinned or renamed row; AppendRowKeyAliases), each where the id is not there already.
 *   Paths      Count P: { u64 Hash; u64 Id } ascending, Hash = HashCookedText(mount path): the paths that resolve to each
 *              record as dev's FindByPath resolves them - its own (unless a case-only twin makes it ambiguous) and the
 *              FormerPaths dev gives it (no live file at that path, and the first in file order of the records listing
 *              it); a cooked sub-asset's "file#label" for each of its file's paths (a texture's variant), unless the file has
 *              a twin: another sub-asset, shipped or not, whose label is equal under the fold, or one that does not ship and
 *              had such a label before a rename. ResolvePath splits a "path#label" as dev does and takes a row key to
 *              ResolveRow, and a sub-asset's label first to the record of the id it gives, {the file's GUID,
 *              MakeSubId(label)}, then to the text's own entry. So all resolves as in dev, except the label of a sub-asset
 *              with a twin where dev finds it by the label's text and not by its id: a renamed one's label now, and another
 *              spelling of any. Those resolve to nothing. Count 0 without Flags bit 1.
 *   Primary    Count Q: { u64 AliasHash; u64 NameHash; u64 Id; u32 Alias; u32 Name } ascending by (AliasHash,
 *              NameHash), Alias and Name STRINGS offsets: `Alias:Name` resolves as in dev. A name the asset had before has
 *              an entry too: NameHash is the former name's, Name the name it has now, so a listing passes it over.
 *   Bundles    Count B: { u64 Id; u64 NameHash; u32 Name (STRINGS); u32 First; u32 Count; u32 0 } ascending by (Id,
 *              NameHash = HashCookedText(name)), then u64 Members[] that First/Count index: the direct members of a primary
 *              asset's bundle that ship, ascending, in entry order. Count 0: the bundle is there and none of it ships.
 *   Types      Count T: 96-byte entries { u64 NameHash (XXH3_64 of the stable name); u32 Name (STRINGS); u8 Kind
 *              (ECookedTypeKind); u8 0; u16 Flags (1: LayoutHash checked); u32 TypeVersion; u32 FormerFirst; u32
 *              FormerCount; u32 0; SchemaHash 20 B; DefaultsHash 20 B; LayoutHash 20 B; 4 zero bytes }, ascending by
 *              (Kind, name bytes), then u32 FormerNames[] (STRINGS offsets) that FormerFirst/FormerCount index: each type's
 *              after the last one's, and no other. A type is here for a record that names it or for its table below.
 *   TypeTables Count: a table per reflected type that has a record or a cooked key, by type name: what GetView gives a
 *              query of its Types (CatalogView.h). { u32 Type (TYPES); u32 Rows; u32 Columns; u32 0; u64 ColumnsAt; u64 IdsAt;
 *              u64 SubAssetsAt }, then the columns of all tables in that order { u32 Name (STRINGS); u8 TagType (ETagType);
 *              u8 Flags (1: multi-value); u16 0; u64 CellsAt; u64 PresentAt; u64 RangesAt; u64 PoolAt; u32 PoolCount; u32 0 },
 *              then the arrays, table by table: Ids u64[Rows] ascending; SubAssets, a bit a row, in u64 words; and for each
 *              column Cells u64[Rows]; Present, a bit a row; for a multi-value one Ranges u32[Rows + 1] and Pool
 *              u64[PoolCount] (else RangesAt, PoolAt and PoolCount are 0). Offsets are from the section's start and multiples
 *              of 8. The Rows of a type are exactly the records of it.
 *   RowTables  Count: a table per table record, by its id: the view's Rows. { u64 TableId; u32 Type (its row type: TYPES,
 *              0xFFFF none); u32 Rows; u32 Columns; u32 KeyIds; u64 ColumnsAt; u64 IdsAt; u64 KeyIdsAt }, then columns and
 *              arrays as above, with KeyIds { u64 KeyHash; u64 RowId }[KeyIds] ascending in SubAssets' place. Columns is 0
 *              for a row type without meta::CookRowTags: its rows' ids alone.
 *   Names      Count = names: a pool of { u32 Length; Length UTF-8 bytes }: the records' debug names (Flags bit 0).
 *   Strings    Count = strings: the same pool form. The view's pool first, at offset 0 and as it was built, so the offsets
 *              in a text's cell are the section's; then type names, former names, column names, primary aliases and names,
 *              bundle names.
 *   Chunks     Count C: 56-byte entries { u32 AssetIdLow; u32 AssetIdHigh; u16 Index; u8 Kind (EIoChunkKind); u8 Codec
 *              (EChunkCodec); u32 StoredSize; u64 Offset (in its asset's chunk file); u32 RawSize; u32 0; RawHash 20 B
 *              (BLAKE3-160 of the raw bytes); u32 0 }, ascending by (asset id, index); an asset's chunks are contiguous
 *              with indices 0, 1, ... in order (decision 33).
 *
 * Mount checks (any failure refuses the whole file with LOAD005, Subject = the file): the size, magic, version (a file of
 * an older format, written by an older cook, names `FRT.bat package`: a package is always remade with its executable) and
 * section count; HeaderHash; every section's bounds, alignment and XXH3; Target against the executable's; CookId against
 * CHUNKS; the sections' internal consistency (counts, order, offsets, indices); then the TYPES remap (§5.10 "Type remap at
 * mount"): each entry's name - or one of its former names - is looked up in this process (an asset type in
 * CAssetTypeRegistry by FindExact, a reflected type in CTypeRegistry by Find, which follows the runtime's own
 * FormerTypeNames), and TypeVersion, the cook SchemaHash and DefaultsHash must equal the runtime's (LayoutHash too where
 * the entry says so: rows loaded in place, none in M6). A reflected type that this process does not have is passed over where
 * no record names it: a dev tool's type with cooked keys, of which nothing ships; the view has no table of it. Then each
 * table's keys against its type's fields and computed tags in this process, whose schema hashes do not cover them: every
 * column is a key of the type with the same tag type, cooked by meta::CookTag or, an engine type's, by a rule file; every key
 * with meta::CookTag has its column, and every type with one its table (a row type, where it has meta::CookRowTags); a row
 * table has columns exactly where its row type has meta::CookRowTags. Without that check a query would find nothing, or not
 * compile, where the same query works in dev. A Base cook's mismatch can only be a packaging bug, so the mount
 * refuses to start naming the type; higher paks (M12) reject only their entries of it.
 *
 * Threads: Mount on one thread; afterwards every member is a read of immutable arrays, safe on any thread at once
 * (ICatalog's lock-free reads; §5.10, "read-only means no locks").
 */
namespace frt::assets
{
enum class ECookedSection : uint32
{
	Ids,
	Records,
	Removes,
	HardDeps,
	Closure,
	Aliases,
	Paths,
	Primary,
	Bundles,
	Types,
	TypeTables,
	RowTables,
	Names,
	Strings,
	Chunks,
	Count,
};

// What a TYPES entry names: how a record loads (an asset type), or what its data is (a reflected type).
enum class ECookedTypeKind : uint8
{
	AssetType = 0u,
	Reflected = 1u,
};


namespace cooked_registry
{
inline constexpr char Magic[8] = { 'F', 'R', 'T', 'C', 'R', 'E', 'G', '1' };
inline constexpr uint32 FormatVersion = 3u;
inline constexpr uint32 SectionCount = static_cast<uint32>(ECookedSection::Count);
inline constexpr uint32 HeaderFixedBytes = 96u;
inline constexpr uint32 HeaderHashOffset = 88u;
inline constexpr uint32 SectionEntryBytes = 32u;
inline constexpr uint32 HeaderBytes = HeaderFixedBytes + SectionCount * SectionEntryBytes;
inline constexpr uint32 SectionAlignment = 16u;
inline constexpr uint32 TargetNameBytes = 32u;
inline constexpr uint32 TypeEntryBytes = 96u;
inline constexpr uint32 PathEntryBytes = 16u;
inline constexpr uint32 PrimaryEntryBytes = 32u;
inline constexpr uint32 ChunkEntryBytes = 56u;
inline constexpr uint32 BundleEntryBytes = 32u;
inline constexpr uint32 TypeTableEntryBytes = 40u;
inline constexpr uint32 RowTableEntryBytes = 48u;
inline constexpr uint32 TableColumnBytes = 48u;
inline constexpr uint32 TableArrayAlignment = 8u;

inline constexpr uint32 HeaderFlagDebugNames = 1u;
inline constexpr uint32 HeaderFlagPathLookup = 2u;
inline constexpr uint16 TypeFlagLayoutChecked = 1u;
inline constexpr uint16 RecordFlagOverride = 1u;
inline constexpr uint16 RecordFlagPrimary = 2u;
inline constexpr uint8 HardDepFlagRow = 1u;
inline constexpr uint8 ColumnFlagMultiValue = 1u;
inline constexpr uint16 NoTypeIndex = 0xFFFFu;
inline constexpr uint32 NoString = ~0u;
inline constexpr uint32 NoChunk = ~0u;

// GetView's tables are the file's own bytes, and the writer copies the view's into it.
static_assert(std::endian::native == std::endian::little);

// "IDS", "RECORDS", ...: the section's name in messages and dumps.
[[nodiscard]] FRT_CORE_API FStringView GetSectionName (ECookedSection Section) noexcept;

/**
 * The key of PATHS and PRIMARY: XXH3_64 of Text under the portable fold (§5.2: FString::FoldCase, which every runtime
 * platform computes alike), so a package resolves `/Project/Data/Rock.frt`, `/project/data/rock.frt`, `Alias:Name` and
 * `alias:name` as the dev registry does.
 */
[[nodiscard]] FRT_CORE_API uint64 HashCookedText (FStringView Text) noexcept;
// A TYPES entry's NameHash and §11.3's SCookedHeader::TypeId: XXH3_64 of the stable name's bytes, no fold.
[[nodiscard]] FRT_CORE_API uint64 HashTypeName (FStringView Name) noexcept;
}


inline constexpr FStringLiteral CookedRegistryFileName = "AssetRegistry.bin";
inline constexpr FStringLiteral LooseChunksDirectory = "Chunks";
// A loose chunk file's bulk chunks start at multiples of this (decision 33).
inline constexpr uint32 LooseChunkAlignment = 4096u;

// "Chunks/<aa>/<AssetId64 as 16 lowercase hex digits>.chunk" ('/' separated, relative to Content/): <aa> is its first two
// digits (decision 33).
[[nodiscard]] FRT_CORE_API FString GetLooseChunkPath (SAssetId64 Asset);


// One CHUNKS entry.
struct SCookedChunk
{
	SIoChunkId Id;
	EChunkCodec Codec = EChunkCodec::None;
	uint64 Offset = 0u;   // in its asset's chunk file
	uint32 StoredSize = 0u;
	uint32 RawSize = 0u;
	hash::SContentHash RawHash;
};


// One TYPES entry as read, with what it maps to in this process (when the mount remapped types).
struct SCookedType
{
	ECookedTypeKind Kind = ECookedTypeKind::AssetType;
	uint16 Flags = 0u;
	uint32 TypeVersion = 0u;
	uint64 NameHash = 0u;
	FStringView Name;
	std::vector<FStringView> FormerNames;
	hash::SContentHash SchemaHash;
	hash::SContentHash DefaultsHash;
	hash::SContentHash LayoutHash;
	// The remap (SCookedMountOptions::bRemapTypes): Kind AssetType sets AssetType, Kind Reflected sets Type.
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
	reflect::TypeId Type = reflect::InvalidTypeId;
};


struct SCookedMountOptions
{
	// The executable's target, which the file's must equal; nullopt: any (tools that inspect a cook).
	std::optional<ETarget> Target;
	// Remap TYPES onto this process's registries and refuse a mismatch (LOAD005). False: names only (a dump of a cook
	// another build made); Find then answers invalid types.
	bool bRemapTypes = true;
};


class FRT_CORE_API CCookedRegistry final : public ICatalog
{
public:
	CCookedRegistry ();
	virtual ~CCookedRegistry () override;
	CCookedRegistry (const CCookedRegistry&) = delete;
	CCookedRegistry& operator= (const CCookedRegistry&) = delete;

	/**
	 * Reads ContentDir/AssetRegistry.bin whole and mounts it for Target (§11.6). False, with one LOAD005 diagnostic whose
	 * message says which check failed and Subject the file, when the file is missing, unreadable or refused by a check
	 * (see the comment above); the registry is then empty. Mounting again replaces what was mounted.
	 */
	bool Mount (const std::filesystem::path& ContentDir, ETarget Target, SDiagnostic* OutError = nullptr);
	// The same over bytes already read (tests, `assets dump cooked-registry`). Subject names them in the diagnostic.
	bool MountBytes (
		std::vector<uint8> Bytes,
		const SCookedMountOptions& Options,
		FStringView Subject,
		SDiagnostic* OutError = nullptr);
	// The same over memory that stays the caller's, at a multiple of 16, for as long as it is mounted.
	bool MountMemory (
		std::span<const uint8> Bytes,
		const SCookedMountOptions& Options,
		FStringView Subject,
		SDiagnostic* OutError = nullptr);

	[[nodiscard]] bool IsMounted () const noexcept;

	// ---- ICatalog (Assets/Catalog/Catalog.h) ----
	[[nodiscard]] virtual SAssetId64 ResolveAlias (SAssetId64 Id) const override;
	[[nodiscard]] virtual std::optional<SCatalogEntry> Find (SAssetId64 Id) const override;
	// The record's RECORDS Guid and SubId (GetAssetId), which resolve its zero-GUID imports (§4.5); an alias is not followed.
	[[nodiscard]] virtual std::optional<SAssetId> FindAssetId (SAssetId64 Id) const override;
	virtual void ForEachHardDependency (
		SAssetId64 Id,
		TFunctionRef<void(SAssetId64 Target, bool bRow)> Visit) const override;
	[[nodiscard]] virtual std::optional<SAssetId64> ResolvePath (FStringView MountPath) const override;
	[[nodiscard]] virtual std::optional<SAssetId64> ResolvePrimary (FStringView Alias, FStringView Name) const override;
	// As dev resolves it (FindCatalogRowId over the table's ROWTABLES entry): the row that has the key, else the row pinned to
	// the id the key gives. nullopt when Table is no table record here or has no such row.
	[[nodiscard]] virtual std::optional<SAssetId64> ResolveRow (SAssetId64 Table, FStringView RowKey) const override;
	// The record's debug name (NAMES), or "<16 hex digits>" without one.
	virtual void GetDebugName (SAssetId64 Id, FString& Out) const override;
	// The members that ship, by id; ForEachOmittedBundleMember names none, as a package knows nothing of what it left out.
	virtual bool ForEachBundleMember (
		SAssetId64 Id,
		FStringView Bundle,
		TFunctionRef<void(SAssetId64 Member)> Visit) const override;
	virtual void ForEachPrimary (
		FStringView Alias,
		TFunctionRef<void(FStringView Name, SAssetId64 Id)> Visit) const override;
	[[nodiscard]] virtual bool GetPrimaryId (SAssetId64 Id, SPrimaryAssetId& Out) const override;
	// Points into the mounted file, until the next mount. Without the types' remap its tables have no type, so no query runs.
	[[nodiscard]] virtual const SCatalogView* GetView () const override;
	[[nodiscard]] virtual bool HasPathLookup () const override;
	[[nodiscard]] virtual bool IsInitialScanComplete () const override { return true; }

	// ---- What the file holds (tools, CLooseChunkSource, tests) ----
	[[nodiscard]] FStringView GetTargetName () const noexcept;
	[[nodiscard]] const hash::SContentHash& GetCookId () const noexcept;
	[[nodiscard]] bool HasDebugNames () const noexcept;
	[[nodiscard]] uint32 GetRecordCount () const noexcept;
	// The ids in record order (ascending): index = slot index.
	[[nodiscard]] std::span<const uint64> GetIds () const noexcept;
	[[nodiscard]] std::optional<uint32> FindRecord (SAssetId64 Id) const noexcept;
	[[nodiscard]] SAssetId GetAssetId (uint32 Record) const noexcept;
	// The record's TYPES entries (null: none).
	[[nodiscard]] const SCookedType* GetAssetType (uint32 Record) const noexcept;
	[[nodiscard]] const SCookedType* GetType (uint32 Record) const noexcept;
	[[nodiscard]] const SCookedType* GetRowType (uint32 Record) const noexcept;
	[[nodiscard]] uint16 GetRecordFlags (uint32 Record) const noexcept;
	[[nodiscard]] uint16 GetChunkId (uint32 Record) const noexcept;   // the chunk (§11.2), 0 in M6
	[[nodiscard]] FStringView GetDebugNameOf (uint32 Record) const noexcept;
	[[nodiscard]] std::span<const SCookedType> GetTypes () const noexcept;

	// CHUNKS, in file order.
	[[nodiscard]] std::span<const SCookedChunk> GetChunks () const noexcept;
	// The CHUNKS index of (asset, index), one binary search; nullopt when the cook has no such chunk.
	[[nodiscard]] std::optional<uint32> FindChunk (const SIoChunkId& Id) const noexcept;
	// The record's chunks: [first, first + count) of GetChunks(); count 0 when it has none.
	[[nodiscard]] std::pair<uint32, uint32> GetChunkRange (uint32 Record) const noexcept;

	// The other sections, for the dump.
	[[nodiscard]] uint32 GetAliasCount () const noexcept;
	[[nodiscard]] std::pair<SAssetId64, SAssetId64> GetAlias (uint32 Index) const noexcept;
	[[nodiscard]] uint32 GetPathCount () const noexcept;
	[[nodiscard]] std::pair<uint64, SAssetId64> GetPath (uint32 Index) const noexcept;
	[[nodiscard]] uint32 GetPrimaryCount () const noexcept;
	// Alias, Name, Id. A former name's entry gives the name the asset has now.
	[[nodiscard]] std::tuple<FStringView, FStringView, SAssetId64> GetPrimary (uint32 Index) const noexcept;
	[[nodiscard]] uint32 GetHardDependencyCount () const noexcept;


	// Each section's offset, size and count as the table states them.
	struct SSectionInfo
	{
		ECookedSection Section = ECookedSection::Ids;
		uint32 Count = 0u;
		uint64 Offset = 0u;
		uint64 Size = 0u;
		uint64 Hash = 0u;
	};


	[[nodiscard]] std::span<const SSectionInfo> GetSections () const noexcept;
	[[nodiscard]] uint64 GetFileSize () const noexcept;

	/**
	 * The deterministic text dump of `assets dump cooked-registry` (decision 48): the header, every section's count and
	 * hash, the types, then each record with its chunks and hard dependencies, aliases, paths, primary names (a former one by
	 * its hash), bundles with their members, and the type and row tables with every row's values, every list in file order.
	 * Equal files give equal dumps.
	 */
	void DumpText (FString& Out) const;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
