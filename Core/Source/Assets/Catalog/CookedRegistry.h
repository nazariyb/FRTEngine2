#pragma once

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
 * File format, version 2 (M7 decision 11: version 1 had no raw records; M8's cooked sub-asset records, a texture's
 * variants, need no change: M8 decision 29). Little endian. A fixed header, a section table, then the sections, each at
 * a 16-byte aligned offset with zero padding between them. Every integer is written byte by byte, so the bytes are the
 * same on any host.
 *
 *   offset  0  "FRTCREG1"                         8  u32 FormatVersion (2)       12 u32 SectionCount (15)
 *          16  the target's name, 32 bytes, zero padded ("Win64-D3D12")
 *          48  CookId: the BLAKE3-160 of the CHUNKS section's bytes (20 bytes)
 *          68  u32 Flags (bit 0: debug names in NAMES)   72 u32 RecordCount   76 u32 TypeCount   80 u32 ChunkCount
 *          84  u32 0                                     88 u64 HeaderHash: XXH3_64 of the header and the section table
 *                                                           with these 8 bytes zero
 *          96  section table, one 32-byte entry per section in ECookedSection order:
 *              { u32 Id; u32 Count; u64 Offset; u64 Size; u64 Hash = XXH3_64 of the section's Size bytes }
 *
 *   Ids        Count N: u64 SAssetId64[N], strictly ascending. A record's index is its slot index (lock-free reads).
 *   Records    Count N, columns each padded to 16 bytes: Guid 16 B[N]; SubId u64[N]; FirstChunk u32[N] (its first CHUNKS
 *              entry, ~0 with no chunk); DebugName u32[N] (a NAMES offset, ~0 none); AssetType u16[N] (a TYPES index);
 *              Type u16[N], RowType u16[N] (TYPES indices, 0xFFFF none); Flags u16[N] (1 Override, 2 Primary, 4 Raw);
 *              Chunk u16[N]; ChunkCount u16[N]. A raw record (Flags 4) is an asset of a kind the packager still copies
 *              raw (InputActionMap and InputAction until M10; Texture until M8, Model and Mesh until M9a) that a cooked
 *              asset's Header imports: no chunk (FirstChunk ~0, ChunkCount 0), its asset and reflected types, its mount path
 *              in NAMES whatever Flags bit 0 says ("file#label" for a sub-asset), and its own PATHS entry - the only
 *              path a package keeps of a file it ships raw (FindRawMountPath).
 *   Removes    Count 0 in M6: u64 tombstones of lower paks' ids (a Base cook removes nothing).
 *   HardDeps   Count M: u32 Offsets[N + 1] (padded to 16), u64 Targets[M] (canonical ids, padded), u8 Flags[M] (1: a row
 *              of the target table). The preload closure's edges (§8.5 step 1), in a stable order, each target once; from
 *              M9a a model's include its own mesh and materials (its record's Hard edges inside its file, the G1 amendment).
 *   Closure    Count 0 until M10 (no format change then).
 *   Aliases    Count K: u64 Alias[K] strictly ascending, then u64 Canonical[K]: live aliases (and the id ledger's entries
 *              when Safety.IdLedger is on, a whole-GUID one also as {GUID, s} -> each cooked sub-asset s of its record
 *              (a texture's variants)), then the row-key aliases of each table (the id a row's key derives -> the row's
 *              id, for a pinned or renamed row; AppendRowKeyAliases), each where no live alias has that id already.
 *   Paths      Count P: { u64 Hash; u64 Id } ascending, Hash = HashCookedText(mount path): the paths that resolve to each
 *              record as dev's FindByPath resolves them - its own (unless a case-only twin makes it ambiguous) and the
 *              FormerPaths dev gives it (no live file at that path, and the first in file order of the records listing
 *              it); a raw record's own mount path; a cooked sub-asset's "file#label" for each of its file's paths (from
 *              M8, a texture's variant: M8 decision 29). A "path#label" resolves through its own entry (a cooked
 *              sub-asset's, or a raw record's of a sub-asset) or through its file's path and ResolveRow (a row key).
 *   Primary    Count Q: { u64 AliasHash; u64 NameHash; u64 Id; u32 Alias; u32 Name } ascending by (AliasHash,
 *              NameHash), Alias and Name STRINGS offsets: `Alias:Name` resolves as in dev (decision 4).
 *   Bundles    Count 0 until M10.
 *   Types      Count T: 96-byte entries { u64 NameHash (XXH3_64 of the stable name); u32 Name (STRINGS); u8 Kind
 *              (ECookedTypeKind); u8 0; u16 Flags (1: LayoutHash checked); u32 TypeVersion; u32 FormerFirst; u32
 *              FormerCount; u32 0; SchemaHash 20 B; DefaultsHash 20 B; LayoutHash 20 B; 4 zero bytes }, ascending by
 *              (Kind, name bytes), then u32 FormerNames[] (STRINGS offsets) that FormerFirst/FormerCount index.
 *   TypeTables Count 0 until M10.
 *   RowTables  Count 0 until M10.
 *   Names      Count = names: a pool of { u32 Length; Length UTF-8 bytes }; the records' debug names (Flags bit 0), and
 *              every raw record's mount path (always).
 *   Strings    Count = strings: the same pool form; type names, former names, primary aliases and names.
 *   Chunks     Count C: 56-byte entries { u32 AssetIdLow; u32 AssetIdHigh; u16 Index; u8 Kind (EIoChunkKind); u8 Codec
 *              (EChunkCodec); u32 StoredSize; u64 Offset (in its asset's chunk file); u32 RawSize; u32 0; RawHash 20 B
 *              (BLAKE3-160 of the raw bytes); u32 0 }, ascending by (asset id, index); an asset's chunks are contiguous
 *              with indices 0, 1, ... in order (decision 33).
 *
 * Mount checks (any failure refuses the whole file with LOAD005, Subject = the file): the size, magic, version (a file of
 * an older format, written by an older cook, names `FRT.bat package`: a package is always remade with its executable) and
 * section count; HeaderHash; every section's bounds, alignment and XXH3; Target against the executable's; CookId against
 * CHUNKS; the sections' internal consistency (counts, order, offsets, indices; a raw record has no chunk and has its mount
 * path in NAMES); then the TYPES remap (§5.10 "Type remap at
 * mount"): each entry's name - or one of its former names - is looked up in this process (an asset type in
 * CAssetTypeRegistry by FindExact, a reflected type in CTypeRegistry by Find, which follows the runtime's own
 * FormerTypeNames), and TypeVersion, the cook SchemaHash and DefaultsHash must equal the runtime's (LayoutHash too where
 * the entry says so: rows loaded in place, none in M6). A Base cook's mismatch can only be a packaging bug, so the mount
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
inline constexpr uint32 FormatVersion = 2u;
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

inline constexpr uint32 HeaderFlagDebugNames = 1u;
inline constexpr uint16 TypeFlagLayoutChecked = 1u;
inline constexpr uint16 RecordFlagOverride = 1u;
inline constexpr uint16 RecordFlagPrimary = 2u;
// M7 decision 11 (from format 2): a raw record - an asset of a raw-copied kind a cooked asset imports, with no chunk
// (FirstChunk ~0), its mount path always in NAMES and its own PATHS entry.
inline constexpr uint16 RecordFlagRaw = 4u;
inline constexpr uint8 HardDepFlagRow = 1u;
inline constexpr uint16 NoTypeIndex = 0xFFFFu;
inline constexpr uint32 NoString = ~0u;
inline constexpr uint32 NoChunk = ~0u;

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
	uint64 Offset = 0u;          // in its asset's chunk file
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
	~CCookedRegistry () override;
	CCookedRegistry (const CCookedRegistry&) = delete;
	CCookedRegistry& operator= (const CCookedRegistry&) = delete;

	/**
	 * Reads ContentDir/AssetRegistry.bin whole and mounts it for Target (§11.6). False, with one LOAD005 diagnostic whose
	 * message says which check failed and Subject the file, when the file is missing, unreadable or refused by a check
	 * (see the comment above); the registry is then empty. Mounting again replaces what was mounted.
	 */
	bool Mount (const std::filesystem::path& ContentDir, ETarget Target, SDiagnostic* OutError = nullptr);
	// The same over bytes already read (tests, `assets dump cooked-registry`). Subject names them in the diagnostic.
	bool MountBytes (std::vector<uint8> Bytes, const SCookedMountOptions& Options, FStringView Subject, SDiagnostic* OutError = nullptr);

	[[nodiscard]] bool IsMounted () const noexcept;

	// ---- ICatalog (Assets/Catalog/Catalog.h) ----
	[[nodiscard]] SAssetId64 ResolveAlias (SAssetId64 Id) const override;
	[[nodiscard]] std::optional<SCatalogEntry> Find (SAssetId64 Id) const override;
	// The record's RECORDS Guid and SubId (GetAssetId), which resolve its zero-GUID imports (§4.5); an alias is not followed.
	[[nodiscard]] std::optional<SAssetId> FindAssetId (SAssetId64 Id) const override;
	void ForEachHardDependency (SAssetId64 Id, TFunctionRef<void (SAssetId64 Target, bool bRow)> Visit) const override;
	[[nodiscard]] std::optional<SAssetId64> ResolvePath (FStringView MountPath) const override;
	[[nodiscard]] std::optional<SAssetId64> ResolvePrimary (FStringView Alias, FStringView Name) const override;
	// The id RowKey derives (MakeSubId("row:" + key)) through ALIASES, where the cook maps the key of every row whose id is
	// not that (a `$id` pin, a renamed row) to the row's id, so a key resolves as dev's FindTableRow resolves it. nullopt
	// when Table is no table record here, or the key is empty or holds ':'. M6 holds no ROWTABLES (M10), so a key the
	// table lacks still answers the id it derives, where dev answers nullopt: the miss shows when the loaded table is asked
	// for the row (TRowRef::Get is null). Dev parity holds for every key the table has.
	[[nodiscard]] std::optional<SAssetId64> ResolveRow (SAssetId64 Table, FStringView RowKey) const override;
	// The record's debug name (NAMES), or "<16 hex digits>" without one.
	void GetDebugName (SAssetId64 Id, FString& Out) const override;
	// Not built yet: the format's BUNDLES, TYPETABLES and ROWTABLES are empty, so no bundle, no list and an empty view.
	bool ForEachBundleMember (SAssetId64 Id, FStringView Bundle, TFunctionRef<void (SAssetId64 Member)> Visit) const override;
	void ForEachPrimary (FStringView Alias, TFunctionRef<void (FStringView Name, SAssetId64 Id)> Visit) const override;
	[[nodiscard]] bool GetPrimaryId (SAssetId64 Id, SPrimaryAssetId& Out) const override;
	[[nodiscard]] const SCatalogView* GetView () const override;
	/**
	 * The mount path of Id's raw record (RecordFlagRaw: an asset the package copies raw, M7 decision 11), from NAMES - a
	 * sub-asset's is "file#label" - or nullopt when Id is no record's id (an alias is not followed: ResolveAlias first) or
	 * its record is not raw. The view points into the mounted file. Not on ICatalog, which grows only by appending (game
	 * ABI: M9a appended FindAssetId, the G2 amendment) and names no raw record. Since M8 (decision 11) no runtime code reads
	 * it: it stays for `dump cooked-registry` and the input kinds still raw until M10 (M9a cooks models and meshes; it goes
	 * with the last raw kind in M12).
	 * Any thread.
	 */
	[[nodiscard]] std::optional<FStringView> FindRawMountPath (SAssetId64 Id) const;
	[[nodiscard]] bool IsInitialScanComplete () const override { return true; }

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
	// Alias, Name, Id.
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
	 * hash, the types, then each record with its chunks and hard dependencies (a raw record with its mount path), aliases,
	 * paths and primary names, every list in file order. Equal files give equal dumps.
	 */
	void DumpText (FString& Out) const;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
