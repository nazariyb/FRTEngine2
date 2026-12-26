// The zstd wrapper (Hash/Compression.h): every frame decodes to exactly the bytes it was made from,
// compression is a pure function of input and level (content-addressed stores and byte-identical cooks
// depend on it) and frozen frames pin it across builds and zstd updates, and anything but one intact
// frame of the expected size is refused rather than returned as wrong bytes. A prefix decode (M9c
// decision 28) gives the first bytes of one frame, cut or whole, and stops at MaxBytes however much the
// frame holds or claims.
#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <span>
#include <vector>

#include "Containers/String.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"

using namespace frt;


namespace
{
// Text-like data that compresses well: a few repeating sentences with a counter.
std::vector<uint8> MakeCompressible (size_t Length)
{
	constexpr char sentence[] = "The quick brown fox jumps over the lazy dog. Привіт, світе! ";
	std::vector<uint8> bytes(Length);
	for (size_t i = 0u; i < Length; ++i)
	{
		bytes[i] = static_cast<uint8>(sentence[i % (sizeof(sentence) - 1u)] + (i / 4096u) % 3u);
	}
	return bytes;
}

// Pseudo-random words from a small vocabulary: matches at many offsets and lengths and entropy-coded
// literals, the paths a real asset's frame takes, where MakeCompressible is mostly long repeats.
std::vector<uint8> MakeWords (size_t Length)
{
	constexpr char words[][16] = {
		"mesh", "texture", "material", "shader", "scene", "light", "camera", "sound", "font", "level", "actor",
		"prefab", "Ґанок", "світло", "0.25", "1024"
	};
	std::vector<uint8> bytes;
	bytes.reserve(Length + sizeof(words[0]));
	uint64 state = 0x2545F4914F6CDD1Dull;
	while (bytes.size() < Length)
	{
		state = state * 6364136223846793005ull + 1442695040888963407ull;
		for (const char* c = words[state >> 60u]; *c != 0; ++c)
		{
			bytes.push_back(static_cast<uint8>(*c));
		}
		bytes.push_back((state >> 40u) % 7u == 0u ? uint8 { 0x0A } : uint8 { 0x20 });   // newline or space
	}
	bytes.resize(Length);
	return bytes;
}

// A zstd frame written by hand (RFC 8878): ContentSize bytes of Byte as RLE blocks of 128 KiB (4 bytes
// each, so a GiB is a 32 KiB frame), the content size recorded or not, a window of 2^WindowLog (128 KiB;
// 17 to 31). BlockType 3 makes every block of the reserved type, which zstd refuses.
std::vector<uint8> MakeRleFrame (
	uint64 ContentSize,
	bool bRecordSize,
	uint8 Byte,
	uint32 BlockType = 1u,
	uint32 WindowLog = 17u)
{
	std::vector<uint8> frame = { 0x28u, 0xB5u, 0x2Fu, 0xFDu };
	frame.push_back(bRecordSize ? uint8 { 0xC0u } : uint8 { 0x00u });   // 8-byte content size, or none; a window descriptor
	frame.push_back(static_cast<uint8>((WindowLog - 10u) << 3u));       // window 2^(10 + exponent), no mantissa
	if (bRecordSize)
	{
		for (uint32 i = 0u; i < 8u; ++i)
		{
			frame.push_back(static_cast<uint8>(ContentSize >> (8u * i)));
		}
	}
	constexpr uint64 blockMax = 128u * 1024u;
	uint64 left = ContentSize;
	do
	{
		const uint64 size = left < blockMax ? left : blockMax;
		left -= size;
		const uint32 header = (left == 0u ? 1u : 0u) | (BlockType << 1u) | static_cast<uint32>(size << 3u);
		frame.push_back(static_cast<uint8>(header));
		frame.push_back(static_cast<uint8>(header >> 8u));
		frame.push_back(static_cast<uint8>(header >> 16u));
		frame.push_back(Byte);
	}
	while (left > 0u);
	return frame;
}

// Data zstd cannot shrink: a 64-bit LCG's high bytes.
std::vector<uint8> MakeIncompressible (size_t Length)
{
	std::vector<uint8> bytes(Length);
	uint64 state = 0x9E3779B97F4A7C15ull;
	for (uint8& byte : bytes)
	{
		state = state * 6364136223846793005ull + 1442695040888963407ull;
		byte = static_cast<uint8>(state >> 56u);
	}
	return bytes;
}
}


TEST(CompressionTest, RoundTripRestoresTheBytes)
{
	for (const std::vector<uint8>& input :
		{ MakeCompressible(1u << 20u), MakeIncompressible(100000u), MakeCompressible(1u) })
	{
		const std::vector<uint8> frame = compression::CompressZstd(input);
		ASSERT_FALSE(frame.empty());
		const std::optional<std::vector<uint8>> output = compression::DecompressZstd(frame, input.size());
		ASSERT_TRUE(output.has_value()) << "input of " << input.size() << " bytes";
		EXPECT_EQ(*output, input);
	}
}

TEST(CompressionTest, CompressibleDataShrinks)
{
	const std::vector<uint8> input = MakeCompressible(1u << 20u);
	EXPECT_LT(compression::CompressZstd(input).size(), input.size() / 20u);
	EXPECT_LT(compression::CompressZstd(input, 19).size(), compression::CompressZstd(input, 1).size());
}

TEST(CompressionTest, EmptyInputIsAValidFrame)
{
	const std::vector<uint8> frame = compression::CompressZstd({});
	EXPECT_FALSE(frame.empty());
	const std::optional<std::vector<uint8>> output = compression::DecompressZstd(frame, 0u);
	ASSERT_TRUE(output.has_value());
	EXPECT_TRUE(output->empty());
}

TEST(CompressionTest, OutputIsDeterministic)
{
	const std::vector<uint8> input = MakeCompressible(300000u);
	for (const int32 level : { -5, 1, compression::DefaultZstdLevel, 9, 19 })
	{
		EXPECT_EQ(compression::CompressZstd(input, level), compression::CompressZstd(input, level))
			<< "level " << level;
	}
	// Out-of-range levels are clamped, not refused.
	const std::vector<uint8> clamped = compression::CompressZstd(input, 1000);
	ASSERT_FALSE(clamped.empty());
	EXPECT_EQ(compression::DecompressZstd(clamped, input.size()), input);
}

// The frames themselves, not only "the same twice in one process": a build flag (ZSTD_MULTITHREAD,
// another default parameter) or a zstd update that changes the bytes changes every cooked and cached
// value, so it must fail here. Frozen once from zstd 1.5.7 (ThirdParty/zstd/VERSION.txt); a deliberate
// re-freeze is a cooked-output change.
TEST(CompressionTest, FramesAreFrozen)
{
	enum class EInput
	{
		Compressible,
		Words,
		Incompressible
	};
	struct SFrozenFrame
	{
		EInput Input;
		size_t InputSize;
		int32 Level;
		size_t FrameSize;
		FStringLiteral FrameHash;   // BLAKE3-160 of the frame
	};
	constexpr int32 defaultLevel = compression::DefaultZstdLevel;
	constexpr SFrozenFrame frozen[] = {
		{ EInput::Compressible, 300000u, defaultLevel, 516u, "822e30f803db34e1f8fcb64809cb03f18179da12" },
		{ EInput::Compressible, 300000u, 19, 414u, "f166cf76c9e7c7b5371b38a4740b33f5aa6bb2fc" },
		{ EInput::Words, 300000u, defaultLevel, 54517u, "9da431ff0268c9864d632be9826e91f6b40145e7" },
		{ EInput::Words, 300000u, 19, 38705u, "59c4592fd88897dbaa131c948f44053c7b776196" },
		{ EInput::Incompressible, 100000u, defaultLevel, 100012u, "1a6d447e958456b08185555b61c81fe1dd4ae5bd" },
	};
	for (const SFrozenFrame& expected : frozen)
	{
		const std::vector<uint8> input = expected.Input == EInput::Compressible ? MakeCompressible(expected.InputSize)
			: expected.Input == EInput::Words ? MakeWords(expected.InputSize)
			: MakeIncompressible(expected.InputSize);
		const std::vector<uint8> frame = compression::CompressZstd(input, expected.Level);
		EXPECT_EQ(frame.size(), expected.FrameSize) << input.size() << " bytes, level " << expected.Level;
		EXPECT_EQ(hash::HashContent(frame).ToString(), expected.FrameHash)
			<< input.size() << " bytes, level " << expected.Level;
		EXPECT_EQ(compression::DecompressZstd(frame, input.size()), input)
			<< input.size() << " bytes, level " << expected.Level;
	}
}

TEST(CompressionTest, WrongExpectedSizeIsRefused)
{
	const std::vector<uint8> input = MakeCompressible(5000u);
	const std::vector<uint8> frame = compression::CompressZstd(input);
	EXPECT_FALSE(compression::DecompressZstd(frame, input.size() - 1u));
	EXPECT_FALSE(compression::DecompressZstd(frame, input.size() + 1u));
	EXPECT_FALSE(compression::DecompressZstd(frame, 0u));
}

TEST(CompressionTest, DamagedFramesAreRefused)
{
	const std::vector<uint8> input = MakeIncompressible(5000u);
	const std::vector<uint8> frame = compression::CompressZstd(input);
	const std::span<const uint8> all(frame);

	EXPECT_FALSE(compression::DecompressZstd({}, input.size()));
	EXPECT_FALSE(compression::DecompressZstd(all.first(all.size() - 1u), input.size()));   // truncated
	EXPECT_FALSE(compression::DecompressZstd(all.first(4u), input.size()));                // magic only

	std::vector<uint8> trailing = frame;
	trailing.push_back(0u);
	EXPECT_FALSE(compression::DecompressZstd(trailing, input.size()));

	std::vector<uint8> twoFrames = frame;
	twoFrames.insert(twoFrames.end(), frame.begin(), frame.end());
	EXPECT_FALSE(compression::DecompressZstd(twoFrames, 2u * input.size()));

	std::vector<uint8> badMagic = frame;
	badMagic[0] ^= 0xFFu;
	EXPECT_FALSE(compression::DecompressZstd(badMagic, input.size()));

	// Raw (incompressible) blocks carry no checksum of their own, so a flipped payload byte can decode
	// "successfully" to other bytes: callers verify the raw hash (Hash/StableHash.h). It must never be
	// out of bounds or the wrong size, though.
	std::vector<uint8> flipped = frame;
	flipped[flipped.size() / 2u] ^= 0x5Au;
	const std::optional<std::vector<uint8>> output = compression::DecompressZstd(flipped, input.size());
	if (output)
	{
		EXPECT_EQ(output->size(), input.size());
	}
}

TEST(CompressionTest, APrefixIsTheFirstBytesOfAFrameWholeOrCutShort)
{
	// A frame cut at 64 bytes of content: exactly the content's first 64, and no more room than that.
	const std::vector<uint8> words = MakeWords(300000u);
	const std::vector<uint8> frame = compression::CompressZstd(words);
	const std::optional<std::vector<uint8>> first = compression::DecompressZstdPrefix(frame, 64u);
	ASSERT_TRUE(first.has_value());
	EXPECT_EQ(*first, std::vector<uint8>(words.begin(), words.begin() + 64));
	EXPECT_LE(first->capacity(), 64u);

	// More than the frame holds: the whole content, in room the frame's recorded size bounds; a frame after it is not read.
	std::vector<uint8> twoFrames = frame;
	twoFrames.insert(twoFrames.end(), frame.begin(), frame.end());
	const std::optional<std::vector<uint8>> whole = compression::DecompressZstdPrefix(twoFrames, 1u << 24u);
	ASSERT_TRUE(whole.has_value());
	EXPECT_EQ(*whole, words);
	EXPECT_LE(whole->capacity(), words.size());

	// The start of a file only: raw blocks stream, so a frame cut past its first block gives at least that block's bytes,
	// a prefix of the content; a compressed block is decoded whole, so a frame cut inside its first one gives none.
	const std::vector<uint8> noise = MakeIncompressible(400000u);
	const std::vector<uint8> rawFrame = compression::CompressZstd(noise);
	const std::optional<std::vector<uint8>> cut =
		compression::DecompressZstdPrefix(std::span<const uint8>(rawFrame).first(200000u), noise.size());
	ASSERT_TRUE(cut.has_value());
	EXPECT_GE(cut->size(), 128u * 1024u);
	EXPECT_LT(cut->size(), noise.size());
	EXPECT_TRUE(std::equal(cut->begin(), cut->end(), noise.begin()));
	const std::optional<std::vector<uint8>> inside =
		compression::DecompressZstdPrefix(std::span<const uint8>(frame).first(100u), 64u);
	ASSERT_TRUE(inside.has_value());
	EXPECT_TRUE(inside->empty());
	const std::optional<std::vector<uint8>> none = compression::DecompressZstdPrefix(frame, 0u);
	ASSERT_TRUE(none.has_value());
	EXPECT_TRUE(none->empty());

	// Not a zstd frame of its own: refused, a skippable frame included; a block of the reserved type too.
	const std::vector<uint8> text = { 'B', 'L', 'E', 'N', 'D', 'E', 'R', '-', 'v', '2', '7', '9' };
	EXPECT_FALSE(compression::DecompressZstdPrefix(text, 64u).has_value());
	EXPECT_FALSE(compression::DecompressZstdPrefix({}, 64u).has_value());
	EXPECT_FALSE(compression::DecompressZstdPrefix(std::span<const uint8>(frame).first(3u), 64u).has_value());
	std::vector<uint8> skippable = { 0x50u, 0x2Au, 0x4Du, 0x18u, 0x04u, 0x00u, 0x00u, 0x00u, 1u, 2u, 3u, 4u };
	skippable.insert(skippable.end(), frame.begin(), frame.end());
	EXPECT_FALSE(compression::DecompressZstdPrefix(skippable, 64u).has_value());
	EXPECT_FALSE(compression::DecompressZstdPrefix(MakeRleFrame(1000u, true, 0x5Au, 3u), 64u).has_value());
}

TEST(CompressionTest, APrefixOfABombFrameStopsAtMaxBytes)
{
	// The hand-written frames are frames: zstd decodes a small one whole, its size recorded or not.
	for (const bool bRecord : { true, false })
	{
		const uint64 size = 3u * 128u * 1024u + 5u;
		EXPECT_EQ(
			compression::DecompressZstd(MakeRleFrame(size, bRecord, 0x5Au), size), std::vector<uint8>(size, 0x5Au))
			<< bRecord;
	}

	// A GiB of one byte in a 32 KiB frame, its size recorded or not: a prefix decode stops at MaxBytes, in room of MaxBytes.
	for (const bool bRecord : { true, false })
	{
		const std::vector<uint8> bomb = MakeRleFrame(uint64 { 1u } << 30u, bRecord, 0x5Au);
		EXPECT_LT(bomb.size(), 40000u);
		for (const size_t maxBytes : { size_t { 64u }, size_t { (1u << 20u) + 1u } })
		{
			const std::optional<std::vector<uint8>> prefix = compression::DecompressZstdPrefix(bomb, maxBytes);
			ASSERT_TRUE(prefix.has_value()) << bRecord << " " << maxBytes;
			EXPECT_EQ(prefix->size(), maxBytes) << bRecord;
			EXPECT_LE(prefix->capacity(), maxBytes) << bRecord;
			EXPECT_TRUE(std::all_of(prefix->begin(), prefix->end(), [] (uint8 Byte) { return Byte == 0x5Au; }))
				<< bRecord;
		}
	}
}

// A frame's header chooses its window, up to 2 GiB, and a streaming decode allocates it (ZSTD_decompressStream: up to its 128
// MiB limit, refusing more): a damaged or crafted .blend's would cost that per Analyze, on each worker. The prefix decode
// allocates no window: a frame that claims the largest one zstd's format allows still gives its first bytes, and one at the
// streaming limit too. (Seen failing with the streaming decode restored: the frame claiming 2 GiB was refused, nullopt.)
TEST(CompressionTest, APrefixAllocatesNoWindowWhateverTheFrameClaims)
{
	for (const bool bRecord : { true, false })
	{
		const std::vector<uint8> claims = MakeRleFrame(uint64 { 1u } << 30u, bRecord, 0x33u, 1u, 31u);
		ASSERT_TRUE(compression::DecompressZstdPrefix(claims, 64u).has_value()) << bRecord;
		EXPECT_EQ(*compression::DecompressZstdPrefix(claims, 64u), std::vector<uint8>(64u, 0x33u)) << bRecord;
		const std::vector<uint8> atTheLimit = MakeRleFrame(3u * 128u * 1024u, bRecord, 0x44u, 1u, 27u);
		EXPECT_EQ(
			compression::DecompressZstdPrefix(atTheLimit, 64u),
			std::optional<std::vector<uint8>>(std::vector<uint8>(64u, 0x44u)))
			<< bRecord;
	}
}
