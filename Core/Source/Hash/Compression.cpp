#include "Hash/Compression.h"

#include <algorithm>
#include <iterator>
#include <memory>

// zstd's advanced API for DecompressZstdPrefix's buffer-less decode (ZSTD_decompressBegin, ZSTD_decompressContinue): stable in
// the vendored 1.5.7, declared only under this macro; this file is the only one that sees zstd (Compression.h).
#define ZSTD_STATIC_LINKING_ONLY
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
	if (context == nullptr || ZSTD_isError(ZSTD_decompressBegin(context.get())))
	{
		return std::nullopt;
	}
	// Buffer-less: each block decodes into the output right after the one before it (the output is its own window), so
	// nothing is allocated for the window the frame's header claims - ZSTD_decompressStream allocates it, up to 128 MiB per
	// call, from a frame header a damaged or crafted .blend chooses, on each worker that analyzes one. The output has room for
	// one whole block past capacity: a block regenerates at most ZSTD_BLOCKSIZE_MAX bytes, more is zstd's error.
	std::vector<uint8> decoded(capacity != 0u ? capacity + ZSTD_BLOCKSIZE_MAX : 0u);
	size_t read = 0u;
	size_t written = 0u;
	while (written < capacity)
	{
		// 0: the frame ended (whatever follows it is not read). More than is left: Frame ends inside the frame (a header, a
		// block or a checksum zstd takes only whole).
		const size_t next = ZSTD_nextSrcSizeToDecompress(context.get());
		if (next == 0u || next > Frame.size() - read)
		{
			break;
		}
		const size_t result = ZSTD_decompressContinue(
			context.get(), decoded.data() + written, decoded.size() - written, Frame.data() + read, next);
		if (ZSTD_isError(result))
		{
			return std::nullopt;
		}
		read += next;
		written += result;
	}
	return std::vector<uint8>(
		decoded.begin(), decoded.begin() + static_cast<std::ptrdiff_t>((std::min)(written, capacity)));
}
}
