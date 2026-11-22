#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Hash/StableHash.h"
#include "Reflect/TypeDesc.h"


namespace frt::reflect
{
class CTypeRegistry;
struct SFieldInfo;
}


/**
 * The cooked container of reflected payloads (AssetManager-Design §11.3; M6 piece H6): the Header chunk that the DataAsset
 * and DataTable builders write and CDataAssetType and CDataTableType decode, the one definition of its bytes. A data
 * payload has no bulk chunk: its payload is inline in the Header chunk. Little endian, packed, every offset explicit:
 *
 *   offset  0  'F' 'R' 'T' 'C'                       magic bytes
 *           4  u16 ContainerVersion 1                6  u16 TypeVersion (the payload layout's version, per type)
 *           8  u8  ByteOrder 0 (little endian)       9  3 zero bytes
 *          12  u32 ImportCount                       16 u64 TypeId = XXH3_64 of the stable type name
 *          24  u64 SchemaHash (the first 8 bytes of the cook SchemaHash, little endian)
 *          32  u64 LayoutHash (in-place rows: the first 8 bytes of the row type's LayoutHash; else 0)
 *          40  u32 BulkCount 0                       44 u32 PayloadOffset      48 u32 PayloadSize
 *          52  SCookedImport { 16-byte SGuid; u64 SubId }[ImportCount]: the references as authored (a zero GUID: this
 *              asset), in first-use order; the cooked stream stores an index into this table
 *          ... zero padding to a multiple of CookedPayloadAlignment, then the payload (PayloadOffset)
 *
 * The data asset's payload is the type's cooked stream (Reflect/CookedWriter.h, the Cook variant). The table's payload is
 * STablePayload's layout below. Raw (Pipeline/Builders/RawBuilder.h) writes the same header with one bulk entry; it keeps
 * its own writer and reader, and the constants it shares with this file agree (CookedContainerVersion, the header size).
 *
 * Pure functions of their inputs, any thread: a builder source (the DataAsset and DataTable rows of
 * Assets/BuilderVersions.inl list this file) and a decoder's (Assets/Types/), so the two cannot drift apart.
 */
namespace frt::assets
{
inline constexpr uint16 CookedDataContainerVersion = 1u;
inline constexpr uint32 CookedDataHeaderBytes = 52u;
inline constexpr uint32 CookedImportBytes = 24u;
// The payload (and every table section) starts at a multiple of this many bytes from the chunk's start, so in-place rows
// of an alignment up to 16 are aligned in any block the dispatcher reads into.
inline constexpr uint32 CookedPayloadAlignment = 16u;

// The payload layout versions (SCookedHeader::TypeVersion) of frt.DataAsset and frt.DataTable.
inline constexpr uint16 DataAssetTypeVersion = 1u;
inline constexpr uint16 DataTableTypeVersion = 1u;

// One import as authored (§7.3: GUIDs and sub-ids as the referrer's text says; aliases resolve at load, decision 22). A
// zero Guid names the asset itself.
struct SCookedImport
{
	SGuid Guid;
	uint64 SubId = 0u;

	constexpr bool operator== (const SCookedImport&) const noexcept = default;
};

// What a Header chunk says besides its imports and payload.
struct SCookedDataHeader
{
	uint16 TypeVersion = 1u;
	uint64 TypeId = 0u;
	uint64 SchemaHash = 0u;
	uint64 LayoutHash = 0u;
};

// XXH3_64 of a stable type name: SCookedHeader::TypeId and the table's RowTypeHash.
[[nodiscard]] FRT_CORE_API uint64 GetCookedTypeId (FStringView StableName) noexcept;
// The first 8 bytes of a BLAKE3-160 hash, read little endian: the header's SchemaHash and LayoutHash.
[[nodiscard]] FRT_CORE_API uint64 GetCookedHashPrefix (const hash::SContentHash& Hash) noexcept;

// Appends one Header chunk: the header, the import table, zero padding, the payload.
FRT_CORE_API void WriteCookedDataChunk (const SCookedDataHeader& Header, std::span<const SCookedImport> Imports,
	std::span<const uint8> Payload, std::vector<uint8>& Out);

// A Header chunk as read: views into the chunk's bytes.
struct SCookedDataView
{
	SCookedDataHeader Header;
	uint32 ImportCount = 0u;
	std::span<const uint8> Imports;   // ImportCount * CookedImportBytes
	uint32 PayloadOffset = 0u;        // from the chunk's start
	std::span<const uint8> Payload;

	[[nodiscard]] FRT_CORE_API SCookedImport GetImport (uint32 Index) const noexcept;
};

/**
 * Reads a Header chunk written by WriteCookedDataChunk: magic, container version, byte order, zero reserved bytes, no
 * bulk entry, an import table and a payload inside the chunk, the payload aligned. False with OutError saying what is
 * wrong; the caller checks TypeVersion, TypeId and the hashes against what it expects.
 */
[[nodiscard]] FRT_CORE_API bool ReadCookedDataChunk (std::span<const uint8> Chunk, SCookedDataView& Out, FString* OutError = nullptr);


/**
 * The table payload (§11.3 "Data table", §8.13), little endian, every offset from the payload's start and a multiple of
 * CookedPayloadAlignment:
 *
 *   offset  0  u64 RowTypeHash = XXH3_64 of the row type's stable name
 *           8  u64 SchemaHash = the first 8 bytes of the row type's cook SchemaHash
 *          16  u64 LayoutHash = the first 8 bytes of the row type's LayoutHash when the rows are in place, else 0
 *          24  u32 RowCount     28 u32 Flags (TableRowsInPlace)
 *          32  u32 RowStride (in place: the row's size; else 0)      36 u32 RowAlignment (in place; else 0)
 *          40  u32 PinnedCount  44 u32 IndexCount (meta::RuntimeIndex fields)
 *          48  u32 IdsOffset    RowCount x { u64 RowId; u32 Index; u32 0 }, sorted by RowId (FindById)
 *          52  u32 PinnedOffset PinnedCount x { u64 KeyHash; u32 Index; u32 0 }, sorted by KeyHash: the rows whose RowId is
 *                               a `$id` pin, by MakeSubId("row:" + key) (FindByKey's second look)
 *          56  u32 RowsOffset   in place: RowCount x RowStride bytes, the rows in their in-memory layout, padding zero;
 *                               else (RowCount + 1) x u32 offsets from the end of that table, then each row's cooked
 *                               stream (Reflect/CookedWriter.h, Cook variant)
 *          60  u32 KeysOffset   (RowCount + 1) x u32 offsets from the end of that table, then the keys' bytes
 *          64  u32 IndexOffset  IndexCount x { u32 Ordinal; u32 Kind (ETableIndexKind); u32 KeysOffset; u32 RowsOffset }:
 *                               per RuntimeIndex field (Ordinal: its place among the row type's RuntimeIndex fields,
 *                               base fields first), RowCount u64 sort keys in ascending order and the RowCount u32 row
 *                               indices in that order (equal keys by row index); a String key is (offset << 0 |
 *                               length << 32) of its text in the keys' bytes (offsets from the payload's start)
 *          68  12 zero bytes; 80 bytes in all
 *
 * Rows are in key order (byte order of the keys), so GetRow(i) and GetKey(i) agree with the key strings.
 */
inline constexpr uint32 TablePayloadHeaderBytes = 80u;
inline constexpr uint32 TableIdEntryBytes = 16u;
inline constexpr uint32 TableIndexEntryBytes = 16u;
inline constexpr uint32 TableRowsInPlace = 1u << 0u;

enum class ETableIndexKind : uint32
{
	None,       // a field kind the index does not cover (FindAll answers nothing)
	Signed,     // integers and signed enums: the value as int64, its bits xor 1 << 63
	Unsigned,   // unsigned integers, unsigned enums, bool: the value as uint64
	Float,      // float and double as double: sign-flipped bits (total order, one NaN)
	String,     // FString: text in byte order
};

// The sort key of a Signed, Unsigned or Float value (ETableIndexKind's encodings).
[[nodiscard]] FRT_CORE_API uint64 MakeTableIndexKey (ETableIndexKind Kind, uint64 Bits) noexcept;

// A table payload's fixed header as read.
struct STablePayloadHeader
{
	uint64 RowTypeHash = 0u;
	uint64 SchemaHash = 0u;
	uint64 LayoutHash = 0u;
	uint32 RowCount = 0u;
	uint32 Flags = 0u;
	uint32 RowStride = 0u;
	uint32 RowAlignment = 0u;
	uint32 PinnedCount = 0u;
	uint32 IndexCount = 0u;
	uint32 IdsOffset = 0u;
	uint32 PinnedOffset = 0u;
	uint32 RowsOffset = 0u;
	uint32 KeysOffset = 0u;
	uint32 IndexOffset = 0u;
};

FRT_CORE_API void WriteTablePayloadHeader (const STablePayloadHeader& Header, std::vector<uint8>& Out);
/**
 * Reads the fixed header and checks that every section lies inside Payload: the id and pinned arrays, the row offsets (or
 * the in-place rows), the key offsets with their bytes, and the index entries with their arrays. False with OutError.
 */
[[nodiscard]] FRT_CORE_API bool ReadTablePayloadHeader (std::span<const uint8> Payload, STablePayloadHeader& Out, FString* OutError = nullptr);

/**
 * The meta::RuntimeIndex fields of the row type Type in cooked order (its base's fields first), each with its number (the
 * RuntimeIndex argument of CDataTable::FindAll): the one order the DataTable builder writes the index directory in and
 * TDataTable::FindAll maps a member to. Visit returns false to stop.
 */
FRT_CORE_API void ForEachRuntimeIndexField (const reflect::CTypeRegistry& Registry, reflect::TypeId Type,
	TFunctionRef<bool (const reflect::SFieldInfo& Field, uint32 Number)> Visit);

// Little-endian integer reads of the cooked formats (Offset + Bytes inside Data: the callers checked).
[[nodiscard]] FRT_CORE_API uint64 ReadCookedLe (std::span<const uint8> Data, uint64 Offset, uint32 Bytes) noexcept;
FRT_CORE_API void AppendCookedLe (std::vector<uint8>& Out, uint64 Value, uint32 Bytes);
// Zero bytes until Out's size is a multiple of Alignment.
FRT_CORE_API void PadCooked (std::vector<uint8>& Out, uint32 Alignment);
}
