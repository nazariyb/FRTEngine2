#pragma once

#include "CoreTypes.h"


namespace frt::assets
{
/**
 * How a chunk's stored bytes encode its raw bytes (M6 decision 14): stored as they are, or one zstd frame. The codec of a
 * chunk location (Assets/Io/IoTypes.h) and of a DDC value location (Assets/DerivedDataCache.h); the dispatcher and the
 * decoder own it, never an I/O backend (platform::EIoCodec is the backend's own). The values equal the DDC's `.val` codec
 * byte and the loose cook's (decision 33), and do not change.
 */
enum class EChunkCodec : uint8
{
	None = 0u,
	Zstd = 1u,
};
}
