#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Types/CookedContainer.h"
#include "Containers/String.h"


/**
 * The cooked container's one generic reader and writer (AssetManager-Design §11.3; M8 decision 23; piece S0b): the Header
 * chunk of every cooked asset, read and written as a whole - its fixed header, its import table, its bulk table and its
 * payload - whatever the type. Every builder that writes a cooked asset writes through it and every reader of one reads
 * through it: textures, meshes, models, `dump asset` and the cook's raw-record pass directly, the reflected payloads (data
 * assets, tables, materials) through WriteCookedDataChunk and ReadCookedDataChunk (Assets/Types/CookedContainer.h) and
 * frt.Raw through WriteRawOutputs and ReadRawHeader (Pipeline/Builders/RawBuilder.h), which add only what their formats
 * promise beyond it. Little endian, fixed width, every field read with ReadCookedLe (no pointer cast):
 *
 *   offset  0  'F' 'R' 'T' 'C'                       magic bytes
 *           4  u16 ContainerVersion 1                6  u16 TypeVersion (the payload layout's version, per type)
 *           8  u8  ByteOrder 0 (little endian)       9  3 zero bytes
 *          12  u32 ImportCount                       16 u64 TypeId = XXH3_64 of the stable type name
 *          24  u64 SchemaHash                        32 u64 LayoutHash
 *          40  u32 BulkCount                         44 u32 PayloadOffset      48 u32 PayloadSize
 *          52  SCookedImport { 16-byte SGuid; u64 SubId }[ImportCount]
 *          ..  SCookedBulk { u16 Index; u8 Kind; u8 Destination; u32 Flags; u64 RawSize }[BulkCount]
 *          ..  zero padding to the payload's alignment, then the payload (PayloadOffset, PayloadSize bytes)
 *
 * The table order is settled (decision 23): header, imports, bulk, payload. frt.Raw has no import, its bulk at 52 and its
 * payload unpadded at 68; the data containers have no bulk, their imports at 52 and the payload padded to 16. The writer
 * pads the payload to SCookedContainerDesc::PayloadAlignment; the reader takes PayloadOffset and PayloadSize from the
 * header and never computes them, so Raw's unpadded 68 reads too.
 *
 * A builder source of every row that writes a cooked asset (Assets/BuilderVersions.inl lists CookedLayout.* in Raw,
 * DataAsset, DataTable, Material, Texture, Mesh and Model): an edit here moves all seven. Pure functions, any thread.
 */
namespace frt::assets
{
// The container's version, its fixed header and one bulk table entry.
inline constexpr uint16 CookedLayoutContainerVersion = 1u;
inline constexpr uint32 CookedLayoutHeaderBytes = 52u;
inline constexpr uint32 CookedBulkEntryBytes = 16u;

// SCookedBulk::Kind and Destination values a container stores (EIoChunkKind, Assets/Io/IoTypes.h, and EOutputDestination,
// Pipeline/Builders/AssetBuilder.h, which CookedLayout.cpp checks they equal).
inline constexpr uint8 CookedBulkKindBulk = 1u;
inline constexpr uint8 CookedBulkKindOptionalBulk = 2u;
inline constexpr uint8 CookedBulkKindRaw = 4u;
inline constexpr uint8 CookedDestinationCpu = 0u;
inline constexpr uint8 CookedDestinationGpuBuffer = 1u;
inline constexpr uint8 CookedDestinationGpuTexture = 2u;

// One bulk table entry (§11.3's SCookedBulk): the chunk index of a bulk value, what it holds, where it goes, its raw size.
struct SCookedBulkEntry
{
	uint16 Index = 0u;        // the chunk index (the Header is 0)
	uint8 Kind = CookedBulkKindBulk;
	uint8 Destination = CookedDestinationCpu;
	uint32 Flags = 0u;        // §11.3's Optional, M13
	uint64 RawSize = 0u;

	constexpr bool operator== (const SCookedBulkEntry&) const noexcept = default;
};

// What WriteCookedContainer writes.
struct SCookedContainerDesc
{
	uint16 TypeVersion = 1u;
	uint64 TypeId = 0u;
	uint64 SchemaHash = 0u;
	uint64 LayoutHash = 0u;
	std::span<const SCookedImport> Imports;
	std::span<const SCookedBulkEntry> Bulk;
	std::span<const uint8> Payload;
	// What PayloadOffset is padded to: CookedPayloadAlignment for every format but frt.Raw, whose payload follows its tables
	// at 68 (1: no padding).
	uint32 PayloadAlignment = CookedPayloadAlignment;
};

// The fixed header's fields as they stand in the bytes: nothing of the tables or the payload checked against the chunk.
struct SCookedHeaderFields
{
	uint16 TypeVersion = 0u;
	uint64 TypeId = 0u;
	uint64 SchemaHash = 0u;
	uint64 LayoutHash = 0u;
	uint32 ImportCount = 0u;
	uint32 BulkCount = 0u;
	uint32 PayloadOffset = 0u;
	uint32 PayloadSize = 0u;
};

// A Header chunk as ReadCookedContainer read it: its fields, and views into the chunk's bytes.
struct SCookedContainerView
{
	uint16 TypeVersion = 0u;
	uint64 TypeId = 0u;
	uint64 SchemaHash = 0u;
	uint64 LayoutHash = 0u;
	uint32 ImportCount = 0u;
	uint32 BulkCount = 0u;
	std::span<const uint8> Imports;   // ImportCount * CookedImportBytes
	std::span<const uint8> Bulk;      // BulkCount * CookedBulkEntryBytes
	uint32 PayloadOffset = 0u;        // from the chunk's start
	std::span<const uint8> Payload;

	// Import Index (a default SCookedImport outside the table).
	[[nodiscard]] FRT_CORE_API SCookedImport GetImport (uint32 Index) const noexcept;
	// Bulk entry Index (a default entry outside the table).
	[[nodiscard]] FRT_CORE_API SCookedBulkEntry GetBulk (uint32 Index) const noexcept;
};

// Appends one Header chunk: the header, the import table, the bulk table, zero padding to Desc.PayloadAlignment, the payload.
FRT_CORE_API void WriteCookedContainer (const SCookedContainerDesc& Desc, std::vector<uint8>& Out);

/**
 * The fixed header alone, the one reading of it: a chunk of at least CookedLayoutHeaderBytes with the magic, the container
 * version, little endian and zero reserved bytes. False with Error. Core's own: ReadCookedContainer's first step, and
 * ReadCookedDataChunk's, which refuses a bulk table before it looks at the others.
 */
[[nodiscard]] bool ReadCookedHeader (std::span<const uint8> Chunk, SCookedHeaderFields& Out, FString& Error);

/**
 * Reads a Header chunk: the magic, the container version, little endian, zero reserved bytes, the import table right after
 * the header and the bulk table right after it both inside the chunk, each bulk entry naming a chunk after the Header in
 * ascending order, and the payload inside the chunk at or after the tables' end (PayloadOffset and PayloadSize as the
 * header says). False with Error saying what is wrong; the caller checks TypeVersion, TypeId, the hashes and the entries
 * against what its type expects.
 */
[[nodiscard]] FRT_CORE_API bool ReadCookedContainer (std::span<const uint8> Chunk, SCookedContainerView& Out, FString& Error);
}
