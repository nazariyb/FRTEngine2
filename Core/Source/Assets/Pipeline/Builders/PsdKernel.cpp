#include "Assets/Pipeline/Builders/PsdKernel.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <vector>


// A source of the Texture row (Assets/BuilderVersions.inl): pure, spans in, std::vector out (PsdKernel.h).
namespace frt::assets
{
namespace
{
// Photoshop's limits for a version 1 file: 1 to 56 channels, 1 to 30000 pixels a side.
constexpr uint32 MaxChannels = 56u;
constexpr uint32 MaxSide = 30000u;
constexpr uint16 VersionInfoResource = 0x0421u;

uint16 Be16 (std::span<const uint8> Bytes, uint64 At) noexcept
{
	return static_cast<uint16>((Bytes[static_cast<size_t>(At)] << 8u) | Bytes[static_cast<size_t>(At) + 1u]);
}

uint32 Be32 (std::span<const uint8> Bytes, uint64 At) noexcept
{
	return (static_cast<uint32>(Be16(Bytes, At)) << 16u) | Be16(Bytes, At + 2u);
}

bool HasTag (std::span<const uint8> Bytes, uint64 At, const char (&Tag)[5]) noexcept
{
	return std::memcmp(Bytes.data() + At, Tag, 4u) == 0;
}

// A + B, false when it wraps 2^64.
bool AddChecked (uint64 A, uint64 B, uint64& Out) noexcept
{
	Out = A + B;
	return Out >= A;
}

FStringView DescribeColorMode (uint16 Mode) noexcept
{
	switch (static_cast<EPsdColorMode>(Mode))
	{
		case EPsdColorMode::Bitmap: return "Bitmap";
		case EPsdColorMode::Grayscale: return "Grayscale";
		case EPsdColorMode::Indexed: return "Indexed";
		case EPsdColorMode::Rgb: return "RGB";
		case EPsdColorMode::Cmyk: return "CMYK";
		case EPsdColorMode::Multichannel: return "Multichannel";
		case EPsdColorMode::Duotone: return "Duotone";
		case EPsdColorMode::Lab: return "Lab";
	}
	return "unknown";
}

FStringView DescribeCompression (uint16 Compression) noexcept
{
	switch (Compression)
	{
		case 0u: return "raw";
		case 1u: return "PackBits RLE";
		case 2u: return "ZIP";
		case 3u: return "ZIP with prediction";
		default: return "an unknown method";
	}
}

/**
 * The 8-bit un-matting of a composite with merged transparency, as stb_image 2.30 does it (stb_image.h, "remove weird white
 * matte from PSD"): the same float operations in the same order. stb's last step is `(unsigned char)` of the float, which
 * MSVC compiles as a truncation to int and its low byte; written so here, defined for every value the formula gives (at
 * least 255 - 255 * 255).
 */
uint8 Unmatte (uint8 Color, float Ra, float InvA) noexcept
{
	return static_cast<uint8>(static_cast<int32>(static_cast<float>(Color) * Ra + InvA));
}
}


bool ReadPsdInfo (std::span<const uint8> Prefix, uint64 FileSize, SPsdInfo& Out, FString& OutError)
{
	Out = SPsdInfo {};
	if (Prefix.size() > FileSize)
	{
		OutError = FString::Format("{} bytes were given as the start of a {}-byte file", Prefix.size(), FileSize);
		return false;
	}
	// The prefix must reach End to read What: a file that ends before is cut short; a prefix that does asks for more.
	const auto need = [&] (uint64 End, FStringView What)
	{
		if (End <= Prefix.size())
		{
			return true;
		}
		if (End > FileSize)
		{
			OutError = FString::Format("the file ends at {}, inside its {} (which needs {} bytes)", FileSize, What, End);
			return false;
		}
		Out.PrefixBytesNeeded = End;
		OutError = FString::Format("its {} lies past the first {} bytes read", What, Prefix.size());
		return false;
	};
	if (FileSize < 4u || (Prefix.size() >= 4u && !HasTag(Prefix, 0u, "8BPS")))
	{
		OutError = FString("not a Photoshop file: it does not start with 8BPS");
		return false;
	}
	if (!need(PsdHeaderBytes, "header"))
	{
		return false;
	}
	if (!HasTag(Prefix, 0u, "8BPS"))
	{
		OutError = FString("not a Photoshop file: it does not start with 8BPS");
		return false;
	}
	Out.Version = Be16(Prefix, 4u);
	Out.Channels = Be16(Prefix, 12u);
	Out.Height = Be32(Prefix, 14u);
	Out.Width = Be32(Prefix, 18u);
	Out.Depth = Be16(Prefix, 22u);
	Out.ColorMode = Be16(Prefix, 24u);
	if (Out.Version != 1u && Out.Version != 2u)
	{
		OutError = FString::Format("its header says version {}: Photoshop writes 1 (PSD) and 2 (PSB)", Out.Version);
		return false;
	}
	if (Out.Version == 2u)
	{
		return true;   // the large document format's sections have other sizes: CheckPsdSupported refuses it
	}
	if (Out.Channels == 0u || Out.Channels > MaxChannels)
	{
		OutError = FString::Format("its header says {} channels: a PSD has 1 to {}", Out.Channels, MaxChannels);
		return false;
	}
	if (Out.Width == 0u || Out.Height == 0u || Out.Width > MaxSide || Out.Height > MaxSide)
	{
		OutError = FString::Format("its header says {}x{} pixels: a PSD has 1 to {} a side", Out.Width, Out.Height, MaxSide);
		return false;
	}
	// The modes the reader takes must hold their colour channels; with fewer the file is damaged, at Analyze as at the build.
	// (Every other mode is CheckPsdSupported's IMP011, whatever its count.)
	if ((Out.ColorMode == static_cast<uint16>(EPsdColorMode::Rgb) || Out.ColorMode == static_cast<uint16>(EPsdColorMode::Grayscale))
		&& Out.Channels < Out.GetColorChannels())
	{
		OutError = FString::Format("its header says {} channels, and a {} composite has {}", Out.Channels, DescribeColorMode(Out.ColorMode),
			Out.GetColorChannels());
		return false;
	}

	// The colour mode data (a palette, a duotone's curves): skipped by its length.
	uint64 at = PsdHeaderBytes;
	if (!need(at + 4u, "colour mode data's length"))
	{
		return false;
	}
	(void)AddChecked(at + 4u, Be32(Prefix, at), at);   // 30 + a 32-bit length: no wrap

	// The image resources, walked block by block to the version info (0x0421).
	if (!need(at + 4u, "image resources' length"))
	{
		return false;
	}
	const uint64 resources = at + 4u;
	const uint64 resourcesEnd = resources + Be32(Prefix, at);   // two 32-bit lengths past the header: no wrap
	if (!need(resourcesEnd + 4u, "image resources and the layer section's length"))
	{
		return false;
	}
	for (uint64 block = resources; block < resourcesEnd;)
	{
		// Signature, id, a Pascal name padded to an even length (two bytes at least), the data's size.
		if (resourcesEnd - block < 12u)
		{
			OutError = FString::Format("the image resource block at {} is cut short by the section's end at {}", block, resourcesEnd);
			return false;
		}
		if (!HasTag(Prefix, block, "8BIM") && !HasTag(Prefix, block, "MeSa") && !HasTag(Prefix, block, "AgHg") && !HasTag(Prefix, block, "PHUT")
			&& !HasTag(Prefix, block, "DCSR"))
		{
			OutError = FString::Format("no image resource signature at {}: the resources are damaged", block);
			return false;
		}
		const uint16 id = Be16(Prefix, block + 4u);
		const uint64 nameBytes = (1u + static_cast<uint64>(Prefix[static_cast<size_t>(block + 6u)]) + 1u) & ~uint64 { 1u };
		const uint64 sizeAt = block + 6u + nameBytes;
		if (sizeAt + 4u > resourcesEnd)
		{
			OutError = FString::Format("the image resource block at {} is cut short by the section's end at {}", block, resourcesEnd);
			return false;
		}
		const uint64 size = Be32(Prefix, sizeAt);
		const uint64 data = sizeAt + 4u;
		if (size > resourcesEnd - data)
		{
			OutError = FString::Format("image resource {:04x} at {} ({} bytes) passes the section's end at {}", id, block, size, resourcesEnd);
			return false;
		}
		if (id == VersionInfoResource)
		{
			// Version (4 bytes), then hasRealMergedData (1), the writer's and reader's names and the file version.
			if (size < 5u)
			{
				OutError = FString::Format("the version info resource at {} is {} bytes: it needs 5 at least", block, size);
				return false;
			}
			Out.bVersionInfo = true;
			Out.bRealMergedData = Prefix[static_cast<size_t>(data + 4u)] != 0u;
		}
		block = data + size + (size & 1u);
	}

	// The layer and mask section: its length, and the layer count's sign.
	Out.LayerSectionOffset = resourcesEnd + 4u;
	Out.LayerSectionLength = Be32(Prefix, resourcesEnd);
	if (!AddChecked(Out.LayerSectionOffset, Out.LayerSectionLength, Out.CompositeOffset) || Out.CompositeOffset > FileSize
		|| FileSize - Out.CompositeOffset < 2u)
	{
		OutError = FString::Format("the layer section ({} bytes at {}) leaves no composite before the file's end at {}", Out.LayerSectionLength,
			Out.LayerSectionOffset, FileSize);
		return false;
	}
	const uint64 sectionEnd = Out.CompositeOffset;
	if (Out.LayerSectionLength >= 4u)
	{
		if (!need(Out.LayerSectionOffset + 4u, "layer info's length"))
		{
			return false;
		}
		const uint64 layerInfo = Be32(Prefix, Out.LayerSectionOffset);
		if (layerInfo > Out.LayerSectionLength - 4u)
		{
			OutError = FString::Format("the layer info ({} bytes at {}) passes its section's end at {}", layerInfo, Out.LayerSectionOffset + 4u, sectionEnd);
			return false;
		}
		if (layerInfo >= 2u)
		{
			if (!need(Out.LayerSectionOffset + 6u, "layer count"))
			{
				return false;
			}
			Out.LayerCount = static_cast<int16>(Be16(Prefix, Out.LayerSectionOffset + 4u));
		}
		else if (Out.Depth == 16u || Out.Depth == 32u)
		{
			// A 16- or 32-bit file keeps its layers in an Lr16 / Lr32 block after the global layer mask info, whose data starts
			// with the layer count.
			uint64 block = Out.LayerSectionOffset + 4u + layerInfo;
			if (block + 4u <= sectionEnd)
			{
				if (!need(block + 4u, "global layer mask info's length"))
				{
					return false;
				}
				if (!AddChecked(block + 4u, Be32(Prefix, block), block))
				{
					block = sectionEnd;
				}
			}
			while (block <= sectionEnd && sectionEnd - block >= 12u)
			{
				if (!need(block + 12u, "additional layer information"))
				{
					return false;
				}
				if (!HasTag(Prefix, block, "8BIM") && !HasTag(Prefix, block, "8B64"))
				{
					break;   // not a tagged block: no layer count to find
				}
				const uint64 size = Be32(Prefix, block + 8u);
				const uint64 data = block + 12u;
				if (HasTag(Prefix, block + 4u, "Lr16") || HasTag(Prefix, block + 4u, "Lr32"))
				{
					if (size >= 2u && data + 2u <= sectionEnd)
					{
						if (!need(data + 2u, "Lr16 block's layer count"))
						{
							return false;
						}
						Out.LayerCount = static_cast<int16>(Be16(Prefix, data));
					}
					break;
				}
				if (size > sectionEnd - data)
				{
					break;
				}
				block = data + size + (size & 1u);
			}
		}
	}
	if (Out.CompositeOffset + 2u <= Prefix.size())
	{
		Out.Compression = Be16(Prefix, Out.CompositeOffset);
	}
	return true;
}

bool CheckPsdSupported (const SPsdInfo& Info, FString& OutMessage)
{
	if (Info.Version == 2u)
	{
		OutMessage = FString("the file is in Photoshop's large document format (PSB, version 2), which FRT does not read: large document format: "
			"save as PSD");
		return false;
	}
	if (Info.ColorMode != static_cast<uint16>(EPsdColorMode::Rgb) && Info.ColorMode != static_cast<uint16>(EPsdColorMode::Grayscale))
	{
		OutMessage = FString::Format("its colour mode is {} ({}); FRT reads RGB and Grayscale composites: convert to RGB",
			DescribeColorMode(Info.ColorMode), Info.ColorMode);
		return false;
	}
	if (Info.Depth != 8u && Info.Depth != 16u)
	{
		OutMessage = FString::Format("it has {} bits per channel{}; FRT reads 8 and 16: convert to 8 or 16 bits per channel", Info.Depth,
			Info.Depth == 32u ? FStringView(" (32-bit float)") : FStringView());
		return false;
	}
	if (!Info.bRealMergedData)
	{
		OutMessage = FString("it was saved without Maximize Compatibility, so its composite is blank: re-save with Maximize Compatibility");
		return false;
	}
	if (Info.Compression.has_value() && *Info.Compression > 1u)
	{
		OutMessage = FString::Format("its composite is compressed with {} ({}), which FRT does not read: re-save with Maximize Compatibility",
			DescribeCompression(*Info.Compression), *Info.Compression);
		return false;
	}
	return true;
}

bool DecodePsdComposite (std::span<const uint8> File, STextureImage& Out, FString& OutError, bool* bOutUnsupported)
{
	Out = STextureImage {};
	if (bOutUnsupported != nullptr)
	{
		*bOutUnsupported = false;
	}
	SPsdInfo info;
	if (!ReadPsdInfo(File, File.size(), info, OutError))
	{
		return false;
	}
	if (!CheckPsdSupported(info, OutError))
	{
		if (bOutUnsupported != nullptr)
		{
			*bOutUnsupported = true;
		}
		return false;
	}
	const uint64 pixels = static_cast<uint64>(info.Width) * info.Height;
	if (pixels * 4u > static_cast<uint64>(INT_MAX))
	{
		OutError = FString::Format("a {}x{} composite is more than {} bytes as RGBA8", info.Width, info.Height, INT_MAX);
		return false;
	}
	const uint32 colors = info.GetColorChannels();   // at most info.Channels: ReadPsdInfo checked it
	const bool bAlpha = info.HasMergedAlpha();
	const uint32 planes = colors + (bAlpha ? 1u : 0u);
	const uint64 sampleBytes = info.Depth / 8u;
	const uint64 rowBytes = info.Width * sampleBytes;
	const uint64 data = info.CompositeOffset + 2u;

	// The planes read must be in the file before the image is allocated, so a header that claims a large image over a few
	// bytes is refused at once: raw planes are their size; a PackBits row of n bytes takes two bytes per 128 at least.
	if (*info.Compression == 0u)
	{
		const uint64 needed = rowBytes * info.Height * planes;
		if (data > File.size() || File.size() - data < needed)
		{
			OutError = FString::Format("the composite is cut short: its {} channels need {} bytes at {}, and the file ends at {}", planes, needed, data,
				File.size());
			return false;
		}
	}
	else
	{
		const uint64 tableBytes = static_cast<uint64>(info.Channels) * info.Height * 2u;
		if (data > File.size() || File.size() - data < tableBytes)
		{
			OutError = FString::Format("the composite is cut short: its row byte counts need {} bytes at {}, and the file ends at {}", tableBytes, data,
				File.size());
			return false;
		}
		const uint64 leastRow = (rowBytes + 127u) / 128u * 2u;
		uint64 needed = 0u;
		for (uint64 row = 0u; row < static_cast<uint64>(planes) * info.Height; ++row)
		{
			const uint64 count = Be16(File, data + row * 2u);
			if (count < leastRow)
			{
				OutError = FString::Format("row {} of channel {} is {} bytes of RLE data, and a row of {} bytes needs {} at least: the row counts are damaged",
					row % info.Height, row / info.Height, count, rowBytes, leastRow);
				return false;
			}
			needed += count;
		}
		if (File.size() - data - tableBytes < needed)
		{
			OutError = FString::Format("the composite is cut short: its rows need {} bytes at {}, and the file ends at {}", needed, data + tableBytes,
				File.size());
			return false;
		}
	}

	Out.Width = info.Width;
	Out.Height = info.Height;
	Out.Texels.assign(static_cast<size_t>(pixels * 4u), 0u);
	// The planes' destinations: colour 0-2 (a Grayscale's one into 0, copied after), alpha 3.
	const auto store = [&] (uint32 Plane, uint32 Row, std::span<const uint8> Samples)
	{
		const size_t channel = Plane < colors ? Plane : 3u;
		uint8* texel = Out.Texels.data() + static_cast<size_t>(Row) * info.Width * 4u + channel;
		for (uint32 x = 0u; x < info.Width; ++x, texel += 4)
		{
			*texel = Samples[static_cast<size_t>(x * sampleBytes)];   // 16 bits: the high byte, stb's `>> 8`
		}
	};

	if (*info.Compression == 0u)
	{
		const uint64 planeBytes = rowBytes * info.Height;
		for (uint32 plane = 0u; plane < planes; ++plane)
		{
			const uint64 start = data + plane * planeBytes;
			if (start > File.size() || File.size() - start < planeBytes)
			{
				OutError = FString::Format("the composite is cut short: channel {} needs {} bytes at {}, and the file ends at {}", plane, planeBytes, start,
					File.size());
				Out = STextureImage {};
				return false;
			}
			for (uint32 y = 0u; y < info.Height; ++y)
			{
				store(plane, y, File.subspan(static_cast<size_t>(start + y * rowBytes), static_cast<size_t>(rowBytes)));
			}
		}
	}
	else
	{
		// PackBits: the byte counts of every channel's rows (2 bytes each), then the rows, channel by channel.
		const uint64 table = data;
		const uint64 tableBytes = static_cast<uint64>(info.Channels) * info.Height * 2u;
		if (table > File.size() || File.size() - table < tableBytes)
		{
			OutError = FString::Format("the composite is cut short: its row byte counts need {} bytes at {}, and the file ends at {}", tableBytes, table,
				File.size());
			Out = STextureImage {};
			return false;
		}
		std::vector<uint8> row(static_cast<size_t>(rowBytes));
		uint64 at = table + tableBytes;
		for (uint32 plane = 0u; plane < planes; ++plane)
		{
			for (uint32 y = 0u; y < info.Height; ++y)
			{
				const uint64 count = Be16(File, table + (static_cast<uint64>(plane) * info.Height + y) * 2u);
				if (at > File.size() || File.size() - at < count)
				{
					OutError = FString::Format("the composite is cut short: row {} of channel {} needs {} bytes at {}, and the file ends at {}", y, plane,
						count, at, File.size());
					Out = STextureImage {};
					return false;
				}
				const uint64 end = at + count;
				uint64 in = at;
				uint64 out = 0u;
				while (out < rowBytes)
				{
					if (in >= end)
					{
						OutError = FString::Format("row {} of channel {} at {} ends after {} of its {} bytes: the RLE data is damaged", y, plane, at, out, rowBytes);
						Out = STextureImage {};
						return false;
					}
					const uint8 header = File[static_cast<size_t>(in++)];
					if (header < 128u)
					{
						const uint64 length = header + 1u;
						if (length > end - in || length > rowBytes - out)
						{
							OutError = FString::Format("row {} of channel {} at {}: a literal run of {} at {} passes the row: the RLE data is damaged", y, plane, at,
								length, in - 1u);
							Out = STextureImage {};
							return false;
						}
						std::memcpy(row.data() + out, File.data() + in, static_cast<size_t>(length));
						in += length;
						out += length;
					}
					else if (header > 128u)
					{
						const uint64 length = 257u - header;
						if (in >= end || length > rowBytes - out)
						{
							OutError = FString::Format("row {} of channel {} at {}: a repeat run of {} at {} passes the row: the RLE data is damaged", y, plane, at,
								length, in - 1u);
							Out = STextureImage {};
							return false;
						}
						std::memset(row.data() + out, File[static_cast<size_t>(in++)], static_cast<size_t>(length));
						out += length;
					}
					// 128: no operation.
				}
				store(plane, y, row);
				at = end;
			}
		}
	}

	uint8* texel = Out.Texels.data();
	for (uint64 i = 0u; i < pixels; ++i, texel += 4)
	{
		if (colors == 1u)
		{
			texel[1] = texel[0];
			texel[2] = texel[0];
		}
		if (!bAlpha)
		{
			texel[3] = 255u;
		}
		else if (texel[3] != 0u && texel[3] != 255u)
		{
			const float a = texel[3] / 255.0f;
			const float ra = 1.0f / a;
			const float invA = 255.0f * (1 - ra);
			texel[0] = Unmatte(texel[0], ra, invA);
			texel[1] = Unmatte(texel[1], ra, invA);
			texel[2] = Unmatte(texel[2], ra, invA);
		}
	}
	return true;
}
}
