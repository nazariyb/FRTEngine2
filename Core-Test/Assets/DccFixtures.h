#pragma once

#include <algorithm>
#include <span>
#include <vector>

#include "CoreTypes.h"


/**
 * Fixtures of DCC sources, written by test code (M9c decision 54: no binary fixture is committed). This header starts with
 * the one PNG writer the DCC tests share - a Krita archive's merged image, an embedded glTF image, a translated image - and
 * the DCC writers (PSD, zip, Krita and OpenRaster) join it with M9c's piece X. Pure functions of their arguments.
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
		zlib.insert(zlib.end(), raw.begin() + static_cast<ptrdiff_t>(at), raw.begin() + static_cast<ptrdiff_t>(at + length));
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
		uint32 crc = 0xFFFFFFFFu;
		for (size_t i = typeAt; i < png.size(); ++i)
		{
			crc ^= png[i];
			for (uint32 bit = 0u; bit < 8u; ++bit)
			{
				crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
			}
		}
		dcc_detail::AppendBe32(png, ~crc);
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
}
