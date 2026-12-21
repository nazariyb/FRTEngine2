#pragma once

#include <span>

#include "Core.h"
#include "CoreTypes.h"


/**
 * CRC-32 (ISO 3309, ITU-T V.42; the zip, PNG and gzip checksum): the reflected polynomial 0xEDB88320, initial value and
 * final XOR 0xFFFFFFFF, one constexpr table of 256 entries (M9c decision 5). The zip reader checks an extracted entry
 * against its central directory's CRC with it (Assets/Pipeline/ZipRead.h): raw deflate carries no Adler-32 and stb_image
 * skips PNG chunk CRCs, so it is the archive's only integrity check. Pure; any thread.
 */
namespace frt::hash
{
/**
 * The CRC-32 of Bytes, continuing from Seed: Crc32(B, Crc32(A)) is Crc32 of A followed by B, and Seed 0 starts a new
 * checksum ("123456789" gives 0xCBF43926, the standard check value).
 */
[[nodiscard]] FRT_CORE_API uint32 Crc32 (std::span<const uint8> Bytes, uint32 Seed = 0u) noexcept;
}
