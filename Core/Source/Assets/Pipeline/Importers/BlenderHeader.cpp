#include "Assets/Pipeline/Importers/BlenderHeader.h"

#include <algorithm>
#include <vector>

#include "Hash/Compression.h"


namespace frt::assets
{
namespace
{
constexpr uint8 BlenderMagic[] = { 'B', 'L', 'E', 'N', 'D', 'E', 'R' };
constexpr uint8 ZstdMagic[] = { 0x28u, 0xB5u, 0x2Fu, 0xFDu };
constexpr uint8 GzipMagic[] = { 0x1Fu, 0x8Bu };

constexpr uint8 OldHeaderSize = 12u;
constexpr uint8 NewHeaderSize = 17u;

// Bytes starts with Magic.
bool StartsWith (std::span<const uint8> Bytes, std::span<const uint8> Magic) noexcept
{
	return Bytes.size() >= Magic.size() && std::equal(Magic.begin(), Magic.end(), Bytes.begin());
}

// Bytes is shorter than Magic and the start of it: a file that ends inside the magic.
bool IsCutMagic (std::span<const uint8> Bytes, std::span<const uint8> Magic) noexcept
{
	return Bytes.size() < Magic.size() && std::equal(Bytes.begin(), Bytes.end(), Magic.begin());
}

// The number the ASCII digits of Digits spell; nullopt when one is no digit.
std::optional<uint32> ReadDigits (std::span<const uint8> Digits) noexcept
{
	uint32 value = 0u;
	for (const uint8 digit : Digits)
	{
		if (digit < '0' || digit > '9')
		{
			return std::nullopt;
		}
		value = value * 10u + static_cast<uint32>(digit - '0');
	}
	return value;
}

// '_' 4 bytes, '-' 8 bytes, 0 for anything else.
uint8 ReadPointerSize (uint8 Code) noexcept
{
	return Code == '_' ? uint8 { 4u } : (Code == '-' ? uint8 { 8u } : uint8 { 0u });
}

/**
 * A header of either plain form at the start of Bytes (the file's, or a zstd frame's decoded content). Every index is checked
 * against the size first, so a cut header is Truncated, never a read past Bytes.
 */
std::optional<SBlenderHeader> ReadPlainHeader (std::span<const uint8> Bytes, EBlenderHeaderError& OutError)
{
	if (!StartsWith(Bytes, BlenderMagic))
	{
		OutError = IsCutMagic(Bytes, BlenderMagic) ? EBlenderHeaderError::Truncated : EBlenderHeaderError::NotBlend;
		return std::nullopt;
	}
	const size_t magic = std::size(BlenderMagic);
	if (Bytes.size() <= magic)
	{
		OutError = EBlenderHeaderError::Truncated;
		return std::nullopt;
	}

	SBlenderHeader header;
	std::span<const uint8> fields;   // pointer size, byte order, digits: the rest of the header after "BLENDER" and the 17-byte form's size and format
	size_t versionDigits = 0u;
	if (Bytes[magic] >= '0' && Bytes[magic] <= '9')
	{
		// "BLENDER17-01v0501": the header's own size first, then the pointer size, the format version, the byte order and four digits.
		if (Bytes.size() < magic + 2u)
		{
			OutError = EBlenderHeaderError::Truncated;
			return std::nullopt;
		}
		const std::optional<uint32> size = ReadDigits(Bytes.subspan(magic, 2u));
		if (!size.has_value() || *size != NewHeaderSize)
		{
			OutError = EBlenderHeaderError::BadField;
			return std::nullopt;
		}
		if (Bytes.size() < NewHeaderSize)
		{
			OutError = EBlenderHeaderError::Truncated;
			return std::nullopt;
		}
		const std::optional<uint32> format = ReadDigits(Bytes.subspan(magic + 3u, 2u));
		if (!format.has_value() || *format == 0u)
		{
			OutError = EBlenderHeaderError::BadField;
			return std::nullopt;
		}
		header.HeaderSize = NewHeaderSize;
		header.FormatVersion = static_cast<uint8>(*format);
		header.PointerSize = ReadPointerSize(Bytes[magic + 2u]);
		fields = Bytes.subspan(magic + 5u, NewHeaderSize - magic - 5u);   // byte order, four digits
		versionDigits = 4u;
	}
	else
	{
		// "BLENDER-v279": the pointer size, the byte order and three digits.
		if (Bytes.size() < OldHeaderSize)
		{
			OutError = EBlenderHeaderError::Truncated;
			return std::nullopt;
		}
		header.HeaderSize = OldHeaderSize;
		header.PointerSize = ReadPointerSize(Bytes[magic]);
		fields = Bytes.subspan(magic + 1u, OldHeaderSize - magic - 1u);   // byte order, three digits
		versionDigits = 3u;
	}

	const uint8 order = fields[0];
	const std::optional<uint32> version = ReadDigits(fields.subspan(1u, versionDigits));
	if (header.PointerSize == 0u || (order != 'v' && order != 'V') || !version.has_value() || *version == 0u)
	{
		OutError = EBlenderHeaderError::BadField;
		return std::nullopt;
	}
	header.bBigEndian = order == 'V';
	header.Version = static_cast<uint16>(*version);   // at most 9999
	return header;
}
}


std::optional<SBlenderHeader> ReadBlenderHeader (std::span<const uint8> FileStart, EBlenderHeaderError* OutError)
{
	EBlenderHeaderError error = EBlenderHeaderError::NotBlend;
	std::optional<SBlenderHeader> header;
	if (StartsWith(FileStart, ZstdMagic))
	{
		// The frame's first bytes only: a bounded decode of its first block, however large the frame is or says it is.
		const std::optional<std::vector<uint8>> content =
			compression::DecompressZstdPrefix(FileStart, BlenderHeaderDecodeBytes);
		if (!content.has_value())
		{
			error = EBlenderHeaderError::BadZstd;
		}
		else
		{
			header = ReadPlainHeader(*content, error);
			if (header.has_value())
			{
				header->Compression = EBlenderCompression::Zstd;
			}
		}
	}
	else if (StartsWith(FileStart, GzipMagic))
	{
		header = SBlenderHeader {};
		header->Compression = EBlenderCompression::Gzip;
	}
	else if (IsCutMagic(FileStart, ZstdMagic) || IsCutMagic(FileStart, GzipMagic))
	{
		error = EBlenderHeaderError::Truncated;
	}
	else
	{
		header = ReadPlainHeader(FileStart, error);
	}

	if (!header.has_value() && OutError != nullptr)
	{
		*OutError = error;
	}
	return header;
}

FStringView DescribeBlenderHeaderError (EBlenderHeaderError Error) noexcept
{
	switch (Error)
	{
		case EBlenderHeaderError::Truncated: return "not a .blend file: it ends inside its header";
		case EBlenderHeaderError::NotBlend:
			return "not a .blend file: it starts with neither Blender's header nor a zstd or gzip stream";
		case EBlenderHeaderError::BadField: return "not a .blend file: its header has a field no Blender header has";
		case EBlenderHeaderError::BadZstd: return "not a .blend file: its zstd stream cannot be decoded";
	}
	return "not a .blend file";
}

FString FormatBlenderVersion (uint16 Version)
{
	if (Version == 0u)
	{
		return FString();
	}
	return FString::Format("{}.{}", Version / 100u, Version % 100u);
}
}
