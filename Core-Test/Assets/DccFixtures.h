#pragma once

#include <algorithm>
#include <optional>
#include <span>
#include <vector>

#include "CoreTypes.h"
#include "Containers/String.h"
#include "Hash/Crc32.h"


/**
 * Fixtures of DCC sources, written by test code (M9c decision 54: no binary fixture is committed). S0 started this header
 * with the one PNG writer the DCC tests share - a Krita archive's merged image, an embedded glTF image, a translated image -
 * and M9c's piece X adds the DCC writers (DccFixtures.cpp): Photoshop files (MakePsd), zip archives with three raw-deflate
 * encoders (MakeZip: stored blocks, Krita 5's shape; a literal-only fixed-Huffman stream with one length/distance pair, which
 * the zip reader's bounded inflate needs; a fixed-Huffman block then stored blocks; any of them after empty stored blocks; or a
 * hand-made stream, DeflateFixedBlock's symbols), and Krita and OpenRaster archives over them (MakeKra, MakeOra). Every CRC
 * is hash::Crc32's. Pure functions of their arguments.
 */
namespace frt::test
{
namespace dcc_detail
{
inline void AppendBe32 (std::vector<uint8>& Out, uint32 Value)
{
	Out.insert(Out.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) });
}

inline void AppendLe (std::vector<uint8>& Out, uint32 Value, uint32 Bytes)
{
	for (uint32 i = 0u; i < Bytes; ++i)
	{
		Out.push_back(static_cast<uint8>(Value >> (8u * i)));
	}
}
}


/**
 * An RGBA PNG of Rgba8 (Width x Height texels, 8 bits a channel, no interlace): one IDAT of stored deflate blocks, the CRCs
 * and the Adler-32 written, so stb_image decodes it exactly to Rgba8 (the form TextureBuilderTest.cpp's own MakePng writes).
 */
[[nodiscard]] inline std::vector<uint8> MakePng (uint32 Width, uint32 Height, std::span<const uint8> Rgba8)
{
	std::vector<uint8> raw;
	raw.reserve(static_cast<size_t>(Height) * (Width * 4u + 1u));
	for (uint32 y = 0u; y < Height; ++y)
	{
		raw.push_back(0u);   // filter: none
		const uint8* row = Rgba8.data() + static_cast<size_t>(y) * Width * 4u;
		raw.insert(raw.end(), row, row + static_cast<size_t>(Width) * 4u);
	}
	uint32 a = 1u;
	uint32 b = 0u;
	for (const uint8 byte : raw)
	{
		a = (a + byte) % 65521u;
		b = (b + a) % 65521u;
	}
	std::vector<uint8> zlib = { 0x78, 0x01 };
	for (size_t at = 0u; at < raw.size() || at == 0u;)
	{
		const uint32 length = static_cast<uint32>((std::min)(raw.size() - at, size_t { 65535u }));
		zlib.push_back(at + length == raw.size() ? 1u : 0u);
		dcc_detail::AppendLe(zlib, length, 2u);
		dcc_detail::AppendLe(zlib, ~length & 0xFFFFu, 2u);
		zlib.insert(
			zlib.end(), raw.begin() + static_cast<ptrdiff_t>(at), raw.begin() + static_cast<ptrdiff_t>(at + length));
		at += length;
		if (length == 0u)
		{
			break;
		}
	}
	dcc_detail::AppendBe32(zlib, (b << 16u) | a);

	std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	const auto chunk = [&] (const char* Type, std::span<const uint8> Data)
	{
		dcc_detail::AppendBe32(png, static_cast<uint32>(Data.size()));
		const size_t typeAt = png.size();
		png.insert(png.end(), Type, Type + 4);
		png.insert(png.end(), Data.begin(), Data.end());
		dcc_detail::AppendBe32(png, hash::Crc32(std::span<const uint8>(png).subspan(typeAt)));
	};
	std::vector<uint8> header;
	dcc_detail::AppendBe32(header, Width);
	dcc_detail::AppendBe32(header, Height);
	header.insert(header.end(), { 8u, 6u, 0u, 0u, 0u });
	chunk("IHDR", header);
	chunk("IDAT", zlib);
	chunk("IEND", {});
	return png;
}


// ---------------- Photoshop files (M9c piece X) ----------------


// What MakePsd writes. The defaults are a 64x64 8-bit RGB file without layers, its composite PackBits RLE.
struct SPsdSpec
{
	uint16 Version = 1u;     // 2: a PSB header (the rest written as version 1's)
	uint16 ColorMode = 3u;   // 0 Bitmap, 1 Grayscale, 2 Indexed, 3 RGB, 4 CMYK, 7 Multichannel, 8 Duotone, 9 Lab
	uint16 Depth = 8u;       // bits per channel
	uint32 Width = 64u;
	uint32 Height = 64u;
	uint16 Channels = 3u;                                 // the composite's planes, all written (PsdSample's values)
	int32 LayerCount = 0;                                 // the layer info's count; 0: no layer info at all (an empty layer section)
	bool bCountInLr16 = false;                            // with LayerCount: an empty layer info and the count in an Lr16 block (a 16-bit file's way)
	uint16 Compression = 1u;                              // 0 raw, 1 PackBits RLE; 2 or 3 (ZIP) are written as raw data with that label
	std::optional<uint8> RealMergedData = uint8 { 1u };   // the version info resource 0x0421's hasRealMergedData; nullopt: none
	uint32 IccBytes = 0u;                                 // an ICC profile resource (0x040F) of this many bytes before 0x0421 (past 64 KiB: a long prefix)
	const char* ResolutionName = "";                      // the first resource's (0x03ED) Pascal name: a named block keeps its size after the name
	uint32 ColorModeDataBytes = 0u;                       // colour mode data (an Indexed file's 768-byte palette)
	uint32 GlobalMaskBytes = 0u;                          // global layer mask info of this many bytes (pushes the composite past a first read)
};


// The sample MakePsd writes for channel Channel at (X, Y), in the file's depth (16 bits: big-endian in the file): a pattern
// with flat runs (the first quarter of the rows, for PackBits' repeats) and varied ones.
[[nodiscard]] uint32 PsdSample (const SPsdSpec& Spec, uint32 Channel, uint32 X, uint32 Y) noexcept;

// A Photoshop file as Spec says: header, colour mode data, image resources, layer and mask section, composite.
[[nodiscard]] std::vector<uint8> MakePsd (const SPsdSpec& Spec);


// ---------------- Zip archives (M9c piece X) ----------------

// How an entry's bytes are stored.
enum class EZipEncoding : uint8
{
	Stored,              // method 0
	StoredBlocks,        // method 8: raw deflate of stored blocks (`01 LEN NLEN data`, Krita 5's shape)
	FixedHuffman,        // method 8: one fixed-Huffman block, every byte its literal code, plus one length/distance pair
	HuffmanThenStored,   // method 8: a fixed-Huffman block (not final) of the first 40000 bytes, then stored blocks (zlib's and
						 // 7-Zip's shape for data that stops compressing)
};


// One entry of MakeZip, and the faults it can carry.
struct SZipEntrySpec
{
	FString Name;
	std::vector<uint8> Bytes;
	EZipEncoding Encoding = EZipEncoding::StoredBlocks;
	uint32 LeadingEmptyBlocks = 0u;                  // method 8: this many empty stored blocks (a sync flush's) before the stream
	std::optional<std::vector<uint8>> RawData;       // method 8: these bytes as the entry's data instead of Bytes' encoding (Bytes
													 // still gives the CRC and the sizes written: a hand-made stream, DeflateFixedBlock)
	uint16 ExtraFlags = 0u;                          // more general-purpose bits (bit 0: encrypted)
	std::optional<uint16> Method;                    // the method written in both headers instead of the encoding's (12: bzip2)
	std::optional<FString> LocalName;                // the local header's name, when it differs from the central directory's
	std::optional<uint16> LocalMethod;               // the local header's method, when it differs
	bool bLocalZip64Extra = false;                   // a ZIP64 extra in the local header alone (Krita 5.2.2)
	bool bDataDescriptor = false;                    // bit 3: zero CRC and sizes in the local header, a descriptor after the data
	bool bDescriptorSignature = true;                // the descriptor's optional 0x08074b50 signature
	bool bZip64Descriptor = false;                   // 8-byte sizes in the descriptor
	std::optional<uint32> CentralCrc;                // a CRC-32 in the central directory other than the bytes'
	std::optional<uint64> CentralUncompressedSize;   // a size in the central directory other than the bytes' (in the ZIP64 extra past 32 bits)
	bool bCentralZip64 = false;                      // sizes and offset 0xFFFFFFFF in the central record, their values in its ZIP64 extra
	std::optional<uint64> Zip64CompressedSize;       // with bCentralZip64: the extra's compressed size instead of the real one
	std::optional<uint64> Zip64Offset;               // with bCentralZip64: the extra's local header offset instead of the real one
};


struct SZipSpec
{
	std::vector<SZipEntrySpec> Entries;
	bool bZip64End = false;             // a ZIP64 end record and locator, the end record's fields all ones
	uint32 Zip64ExtensibleBytes = 0u;   // with bZip64End: this many bytes of extensible data in the ZIP64 end record (APPNOTE
										// 4.3.14.2; its size field counts them), so the record is longer than 56 bytes
	std::vector<uint8> Comment;         // the end record's comment (at most 65535 bytes)
};


// The raw deflate stream of Bytes in Encoding (StoredBlocks, FixedHuffman or HuffmanThenStored), after LeadingEmptyBlocks empty
// stored blocks.
[[nodiscard]] std::vector<uint8> Deflate (
	std::span<const uint8> Bytes,
	EZipEncoding Encoding,
	uint32 LeadingEmptyBlocks = 0u);


// One symbol of a hand-made deflate block: a literal byte, or a copy of Length bytes (3 to 258) from Distance back (1 to 32768).
struct SDeflateToken
{
	uint8 Literal = 0u;
	uint16 Length = 0u;   // 0: the literal
	uint16 Distance = 0u;
};


// One fixed-Huffman block of Tokens (RFC 1951 3.2.6), then its end-of-block code, the last byte's spare bits zero: the final
// block when bFinal. A copy of 258 bytes from 1 back is 13 bits, so a run of them gives fixed codes' best ratio, about 159 to 1.
[[nodiscard]] std::vector<uint8> DeflateFixedBlock (std::span<const SDeflateToken> Tokens, bool bFinal);

// A zip archive as Spec says: each entry's local header, data and descriptor, the central directory, the end records.
[[nodiscard]] std::vector<uint8> MakeZip (const SZipSpec& Spec);

// The entries of a Krita document around MergedPng (when given): `mimetype` (stored, first; Mimetype empty: none), maindoc.xml,
// a layer, mergedimage.png in Encoding, a preview.
[[nodiscard]] std::vector<SZipEntrySpec> MakeKraEntries (
	std::optional<std::span<const uint8>> MergedPng,
	EZipEncoding Encoding = EZipEncoding::StoredBlocks,
	FStringView Mimetype = "application/x-krita");

// A Krita document (.kra) whose mergedimage.png is MergedPng.
[[nodiscard]] std::vector<uint8> MakeKra (
	std::span<const uint8> MergedPng,
	EZipEncoding Encoding = EZipEncoding::StoredBlocks);

// An OpenRaster image (.ora): mimetype `image/openraster` stored first, stack.xml, data/layer0.png, mergedimage.png (MergedPng)
// and Thumbnails/thumbnail.png.
[[nodiscard]] std::vector<uint8> MakeOra (
	std::span<const uint8> MergedPng,
	EZipEncoding Encoding = EZipEncoding::StoredBlocks);

// Width x Height RGBA8 texels of a fixed pseudo-random pattern (an LCG: the same bytes everywhere).
[[nodiscard]] std::vector<uint8> MakeNoiseRgba (uint32 Width, uint32 Height, uint32 Seed);
}
