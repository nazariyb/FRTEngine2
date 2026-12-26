#pragma once

#include <filesystem>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Cook/CookedRegistryWriter.h"
#include "Assets/Io/ChunkCodec.h"
#include "Assets/Io/IoTypes.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"


/**
 * The loose chunk writer (AssetManager-Design §3.4 "The loose layout", §11.4's last bullet; M6 decision 33; piece I6): one
 * asset's chunk file, `Content/Chunks/<aa>/<AssetId64>.chunk`, made from the DDC values the build service located. The
 * Header chunk (index 0) is first, at offset 0; each further chunk starts at the next multiple of LooseChunkAlignment (4
 * KiB), the bytes between are zero; the file ends where its last chunk ends. Each chunk's bytes are its value's stored bytes
 * exactly as the DDC holds them (zstd level 3 or stored, written single-threaded, so two cooks from empty DDCs write the same
 * bytes; a value another zstd version compressed is copied as it is and `cook --verify` shows the divergence).
 *
 * Before a chunk is written its stored bytes are checked against the raw hash its location names (a zstd value is
 * decompressed to check): a value that cannot be read or does not match is a DDC miss for the cooker, which asks the build
 * service to rebuild it (decision 36) - the failing chunk is reported, nothing is written.
 *
 * Compiled in every configuration; the cooker alone calls it (dev hosts). Any thread; reads and writes only the files named.
 */
namespace frt::assets
{
// One chunk's stored bytes: Size bytes at Offset of File (a DDC record or value file), and what they encode.
struct SChunkCopy
{
	std::filesystem::path File;
	uint64 Offset = 0u;
	uint32 StoredSize = 0u;
	uint32 RawSize = 0u;
	EChunkCodec Codec = EChunkCodec::None;
	hash::SContentHash RawHash;
	EIoChunkKind Kind = EIoChunkKind::Header;
};


struct SChunkFileResult
{
	bool bWritten = false;
	// The chunk whose bytes could not be read or did not match their raw hash (a DDC miss); ~0u when the failure was the
	// write itself (or there was none).
	uint32 FailedChunk = ~0u;
	FString Error;
	std::vector<SCookedChunkDesc> Chunks;   // each chunk's place in the file, in index order
	uint64 FileBytes = 0u;
};


// Where each chunk of these stored sizes starts in a loose chunk file (decision 33), and the file's size: Offsets[0] = 0.
[[nodiscard]] FRT_CORE_API uint64 LayOutLooseChunks (
	std::span<const uint32> StoredSizes,
	std::vector<uint64>& OutOffsets);

/**
 * Writes the chunk file at Path (its folders created; an existing file replaced) from Chunks, in index order. The result's
 * Chunks are the CHUNKS entries of the asset. bWritten false: see FailedChunk and Error; nothing was written then.
 */
[[nodiscard]] FRT_CORE_API SChunkFileResult WriteLooseChunkFile (
	const std::filesystem::path& Path,
	std::span<const SChunkCopy> Chunks);
}
