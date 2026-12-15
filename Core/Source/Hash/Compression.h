#pragma once

#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"


/**
 * zstd for cached and cooked bytes (vendored, ThirdParty/zstd; seen only by Compression.cpp).
 *
 * One frame per call, single-threaded, so the output is a pure function of the input, the level and
 * the zstd version: two machines compressing the same value write the same bytes, which content-
 * addressed stores and byte-identical cooks rely on. The frame records the content size; no frame
 * checksum, because every caller already holds a hash of the raw bytes and verifies that instead.
 *
 * std::vector (CRT heap) rather than TArray: these run on worker threads and before the memory pool
 * exists. Thread-safe.
 */
namespace frt::compression
{
// zstd's own default level, and the one the derived-data cache stores its values with.
inline constexpr int32 DefaultZstdLevel = 3;

// One zstd frame holding Bytes (an empty span gives a valid frame). Level as zstd takes it: 1 to
// ZSTD_maxCLevel() (22), negative levels trade ratio for speed, 0 is the default; out-of-range levels
// are clamped. Empty only if zstd failed (it allocates its context), which a valid frame never is.
[[nodiscard]] FRT_CORE_API std::vector<uint8> CompressZstd (std::span<const uint8> Bytes, int32 Level = DefaultZstdLevel);

// The bytes of exactly one frame, as CompressZstd writes it, which must decode to exactly ExpectedSize
// bytes. nullopt for anything else: not zstd, corrupt or truncated, trailing bytes, a frame whose
// recorded size differs. ExpectedSize comes from the caller's own record, never from the frame, so a
// damaged header cannot make it allocate more.
[[nodiscard]] FRT_CORE_API std::optional<std::vector<uint8>> DecompressZstd (std::span<const uint8> Frame, size_t ExpectedSize);

// The first bytes of the content of the zstd frame Frame starts with (M9c decision 28: a zstd
// .blend's header): at most MaxBytes, fewer when the frame's content is shorter or when Frame - the
// start of a file - ends before more is decoded (a compressed block is decoded whole, so a Frame cut
// inside its first block gives none). A bounded streaming decode that stops at MaxBytes, so a frame
// that expands to, or records, any size costs one result of at most MaxBytes (its only allocation of
// that size; zstd's own buffers are the frame's window, at most zstd's default limit of 128 MiB, or
// its recorded content size when that is smaller). It stops at the frame's end too: nothing after the
// frame is read. nullopt when Frame does not start with a zstd frame's magic (a skippable frame's is
// not one), or when zstd refuses the frame before MaxBytes are decoded.
[[nodiscard]] FRT_CORE_API std::optional<std::vector<uint8>> DecompressZstdPrefix (std::span<const uint8> Frame, size_t MaxBytes);
}
