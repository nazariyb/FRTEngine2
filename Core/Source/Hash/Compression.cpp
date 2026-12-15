#include "Hash/Compression.h"

#include <algorithm>
#include <iterator>
#include <memory>

#include <zstd.h>


namespace frt::compression
{
std::vector<uint8> CompressZstd (std::span<const uint8> Bytes, int32 Level)
{
	std::vector<uint8> frame(ZSTD_compressBound(Bytes.size()));
	const size_t written = ZSTD_compress(frame.data(), frame.size(), Bytes.data(), Bytes.size(), Level);
	if (ZSTD_isError(written))
	{
		return {};
	}
	frame.resize(written);
	return frame;
}

std::optional<std::vector<uint8>> DecompressZstd (std::span<const uint8> Frame, size_t ExpectedSize)
{
	// One whole frame and nothing after it: ZSTD_decompress alone would also accept several.
	const size_t frameSize = ZSTD_findFrameCompressedSize(Frame.data(), Frame.size());
	if (ZSTD_isError(frameSize) || frameSize != Frame.size())
	{
		return std::nullopt;
	}

	// A frame that records its size must record this one; refused before anything is allocated.
	const unsigned long long recorded = ZSTD_getFrameContentSize(Frame.data(), Frame.size());
	if (recorded == ZSTD_CONTENTSIZE_ERROR || (recorded != ZSTD_CONTENTSIZE_UNKNOWN && recorded != ExpectedSize))
	{
		return std::nullopt;
	}

	// A frame that decodes to more than ExpectedSize fails with dstSize_tooSmall.
	std::vector<uint8> bytes(ExpectedSize);
	const size_t written = ZSTD_decompress(bytes.data(), bytes.size(), Frame.data(), Frame.size());
	if (ZSTD_isError(written) || written != ExpectedSize)
	{
		return std::nullopt;
	}
	return bytes;
}

std::optional<std::vector<uint8>> DecompressZstdPrefix (std::span<const uint8> Frame, size_t MaxBytes)
{
	// A zstd frame of its own: ZSTD_decompressStream would also pass over a skippable frame, giving nothing.
	constexpr uint8 magic[] = { 0x28u, 0xB5u, 0x2Fu, 0xFDu };
	static_assert(ZSTD_MAGICNUMBER == 0xFD2FB528u);
	if (Frame.size() < std::size(magic) || !std::equal(std::begin(magic), std::end(magic), Frame.begin()))
	{
		return std::nullopt;
	}

	// Never more room than the frame records, when its header is there and records a size; the decode below decides
	// what is there.
	size_t capacity = MaxBytes;
	const unsigned long long recorded = ZSTD_getFrameContentSize(Frame.data(), Frame.size());
	if (recorded != ZSTD_CONTENTSIZE_UNKNOWN && recorded != ZSTD_CONTENTSIZE_ERROR && recorded < capacity)
	{
		capacity = static_cast<size_t>(recorded);
	}

	const std::unique_ptr<ZSTD_DCtx, size_t (*)(ZSTD_DCtx*)> context(ZSTD_createDCtx(), &ZSTD_freeDCtx);
	if (context == nullptr)
	{
		return std::nullopt;
	}
	std::vector<uint8> bytes(capacity);
	ZSTD_inBuffer in { Frame.data(), Frame.size(), 0u };
	ZSTD_outBuffer out { bytes.data(), bytes.size(), 0u };
	while (out.pos < out.size)
	{
		const size_t inBefore = in.pos;
		const size_t outBefore = out.pos;
		const size_t result = ZSTD_decompressStream(context.get(), &out, &in);
		if (ZSTD_isError(result))
		{
			return std::nullopt;
		}
		// 0: the frame ended (whatever follows it is not read). No progress either way: Frame ended inside the frame.
		if (result == 0u || (in.pos == inBefore && out.pos == outBefore))
		{
			break;
		}
	}
	bytes.resize(out.pos);
	return bytes;
}
}
