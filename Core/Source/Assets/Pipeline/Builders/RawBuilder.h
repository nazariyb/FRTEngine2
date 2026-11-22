#pragma once

#include <optional>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * The Raw builder (AssetManager-Design §7.11, §11.3; M6 piece C6): a file that is its own payload - the engine's fonts,
 * a rule file's Raw list - built into two values, chunk 0 Header and chunk 1 Data, the bytes unchanged. Facet None, so
 * one output serves every target. Its row in Assets/BuilderVersions.inl lists this builder's files, the only sources of
 * its output (decision 15); the writer of frt.Raw's format, WriteRawOutputs (Pipeline/Builders/AssetBuilder.h), lives
 * here too, so Core-TestGame's Test.Blob, which writes frt.Raw records, writes them through the same code.
 *
 * Header is the §11.3 container, little endian, packed (76 bytes):
 *
 *   offset  0  'F' 'R' 'T' 'C'           magic bytes
 *           4  u16 ContainerVersion 1    6  u16 TypeVersion 1 (Raw's payload layout)
 *           8  u8  ByteOrder 0           9  3 zero bytes
 *          12  u32 ImportCount 0         16 u64 TypeId = XXH3_64("frt.Raw")
 *          24  u64 SchemaHash 0          32 u64 LayoutHash 0 (a hand-written layout)
 *          40  u32 BulkCount 1           44 u32 PayloadOffset 68     48 u32 PayloadSize 8
 *          52  SCookedBulk { u16 Index 1; u8 Kind 4 (EIoChunkKind::Raw); u8 Destination 0 (Cpu); u32 Flags 0;
 *                            u64 RawSize = the file's size }
 *          68  payload: u64 the file's size
 *
 * Data is the file's bytes. CRawType (H6) reads the header with ReadRawHeader and serves Data as a span.
 */
namespace frt::assets
{
class IAssetBuilder;

inline constexpr FStringLiteral RawBuilderName = "Raw";
inline constexpr FStringLiteral RawBucket = "Raw";
inline constexpr FStringLiteral RawTypeName = "frt.Raw";

inline constexpr uint16 CookedContainerVersion = 1u;
inline constexpr uint16 RawTypeVersion = 1u;
inline constexpr uint32 CookedHeaderBytes = 52u;   // SCookedHeader, packed
inline constexpr uint32 CookedBulkBytes = 16u;     // SCookedBulk, packed
inline constexpr uint32 RawHeaderBytes = CookedHeaderBytes + CookedBulkBytes + 8u;
inline constexpr uint8 RawDataChunkKind = 4u;      // EIoChunkKind::Raw (Assets/Io/IoTypes.h; RawBuilderTest checks it)

// Raw's builder, a stateless singleton (any thread).
[[nodiscard]] FRT_CORE_API const IAssetBuilder& GetRawBuilder () noexcept;

// The size Data holds, read from a Raw Header chunk; nullopt when Header is not one exactly as WriteRawOutputs writes it
// (magic, versions, byte order, type id, one Cpu bulk value at index 1 of the payload's size). Any thread.
[[nodiscard]] FRT_CORE_API std::optional<uint64> ReadRawHeader (std::span<const uint8> Header) noexcept;
}
