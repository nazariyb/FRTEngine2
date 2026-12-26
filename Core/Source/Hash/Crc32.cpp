#include "Hash/Crc32.h"

#include <array>


// A source of the Translate:Texture.Krita row (Assets/BuilderVersions.inl): pure, a constant table and a loop.
namespace frt::hash
{
namespace
{
constexpr uint32 Polynomial = 0xEDB88320u;

constexpr std::array<uint32, 256> MakeTable () noexcept
{
	std::array<uint32, 256> table {};
	for (uint32 byte = 0u; byte < 256u; ++byte)
	{
		uint32 crc = byte;
		for (uint32 bit = 0u; bit < 8u; ++bit)
		{
			crc = (crc >> 1u) ^ (Polynomial & (0u - (crc & 1u)));
		}
		table[byte] = crc;
	}
	return table;
}

constexpr std::array<uint32, 256> Table = MakeTable();
static_assert(
	Table[1] == 0x77073096u && Table[128] == 0xEDB88320u && Table[255] == 0x2D02EF8Du,
	"the zlib CRC-32 table");
}


uint32 Crc32 (std::span<const uint8> Bytes, uint32 Seed) noexcept
{
	uint32 crc = ~Seed;
	for (const uint8 byte : Bytes)
	{
		crc = Table[(crc ^ byte) & 0xFFu] ^ (crc >> 8u);
	}
	return ~crc;
}
}
