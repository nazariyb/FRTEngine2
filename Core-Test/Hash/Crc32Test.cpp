// The engine's CRC-32 (Hash/Crc32.h; M9c decision 5): the zip/PNG checksum - reflected polynomial 0xEDB88320, initial value
// and final XOR all ones - so the zip reader's entry check and a PNG chunk's CRC agree with every other implementation:
// the standard check value of "123456789" and zlib's values of fixed inputs, and a seeded continuation over a split equal
// to the CRC of the whole, at every split.
#include <gtest/gtest.h>

#include <cstring>
#include <span>
#include <vector>

#include "Hash/Crc32.h"

using namespace frt;


namespace
{
std::span<const uint8> BytesOf (const char* Text)
{
	return std::span<const uint8>(reinterpret_cast<const uint8*>(Text), std::strlen(Text));
}
}


TEST(Crc32Test, TheStandardCheckValuesAndZlibsValues)
{
	EXPECT_EQ(hash::Crc32(BytesOf("123456789")), 0xCBF43926u) << "the CRC-32 check value";
	EXPECT_EQ(hash::Crc32({}), 0u) << "nothing, from the start";
	EXPECT_EQ(hash::Crc32(BytesOf("a")), 0xE8B7BE43u);
	EXPECT_EQ(hash::Crc32(BytesOf("The quick brown fox jumps over the lazy dog")), 0x414FA339u);
	// A PNG's IEND chunk: the CRC over its type alone, as every PNG ends.
	EXPECT_EQ(hash::Crc32(BytesOf("IEND")), 0xAE426082u);
	const std::vector<uint8> zeros(32u, 0u);
	EXPECT_EQ(hash::Crc32(zeros), 0x190A55ADu);
	const std::vector<uint8> ones(32u, 0xFFu);
	EXPECT_EQ(hash::Crc32(ones), 0xFF6CAB0Bu);
}

TEST(Crc32Test, ASeededContinuationEqualsTheWholeAtEverySplit)
{
	std::vector<uint8> bytes(1000u);
	uint32 state = 12345u;
	for (uint8& byte : bytes)
	{
		state = state * 1664525u + 1013904223u;
		byte = static_cast<uint8>(state >> 24u);
	}
	const uint32 whole = hash::Crc32(bytes);
	for (size_t split = 0u; split <= bytes.size(); ++split)
	{
		const std::span<const uint8> all(bytes);
		ASSERT_EQ(hash::Crc32(all.subspan(split), hash::Crc32(all.first(split))), whole) << "split at " << split;
	}
	EXPECT_EQ(hash::Crc32({}, whole), whole) << "nothing more changes nothing";
}
