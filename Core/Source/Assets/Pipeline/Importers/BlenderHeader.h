#pragma once

#include <optional>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * The header of a .blend file (AssetManager-Design §7.12 "Analyze"; M9c decision 28): all that Model.Blender's Analyze
 * reads of the file - its first bytes, never Blender - for the BlenderVersion tag (decision 35) and the warning for a file
 * a newer Blender saved (decision 33). The forms:
 *	- the 12-byte header of Blender 2.x to 4.x: "BLENDER", the pointer size ('_' 4 bytes, '-' 8 bytes), the byte order
 *	  ('v' little-endian, 'V' big-endian) and three digits of version, major * 100 + minor ("BLENDER-v279" is 2.79);
 *	- the 17-byte header of Blender 5.x: "BLENDER", two digits of header size ("17"), the pointer size, two digits of file
 *	  format version ("01"), the byte order and four digits of version ("BLENDER17-01v0501" is 5.1);
 *	- either of them as the content of a zstd frame (28 B5 2F FD; Blender 3.0's "Compress"), whose first bytes are decoded
 *	  through compression::DecompressZstdPrefix, at most BlenderHeaderDecodeBytes of them;
 *	- a gzip member (1F 8B; the "Compress" of Blender before 3.0): recognised and not decoded, so its version is unknown
 *	  (Version 0) and the tag stays absent, and Analyze goes on.
 * Anything else is not a .blend file (EBlenderHeaderError). Nothing past the header is read: what the file holds is the
 * export's business (Blender reads the file, §7.12).
 *
 * Pure: no file access, no global state; bounds-checked through std::span (a Debug build checks every index). Any thread.
 */
namespace frt::assets
{
// The bytes Analyze reads from the start of a .blend (the whole file when it is shorter): a zstd frame's header (at most 18
// bytes), its first block's header (3) and that block (at most 128 KiB, zstd's ZSTD_BLOCKSIZE_MAX), which is decoded whole
// before any of its bytes is known. A plain header needs 17 of them.
inline constexpr size_t BlenderHeaderReadBytes = 128u * 1024u + 64u;

// The content bytes a zstd .blend's header is decoded from: more than either header form takes.
inline constexpr size_t BlenderHeaderDecodeBytes = 64u;

// How the file stores the header.
enum class EBlenderCompression : uint8
{
	None,   // the header is the file's first bytes
	Zstd,   // the file is zstd frames, the header their content's first bytes
	Gzip,   // the file is a gzip member: the header is not read
};


// A .blend file's header. For Gzip only Compression is known; every other field is 0.
struct SBlenderHeader
{
	EBlenderCompression Compression = EBlenderCompression::None;
	uint8 HeaderSize = 0u;    // 12 or 17
	uint8 PointerSize = 0u;   // 4 or 8
	bool bBigEndian = false;
	uint8 FormatVersion = 0u;   // the 17-byte header's file format version ("01": 1); 0 in the 12-byte header
	uint16 Version = 0u;        // major * 100 + minor, as Blender writes it (279, 501); 0: unknown (Gzip)

	bool operator== (const SBlenderHeader&) const = default;
};


// Why bytes are not a .blend header. Every value is a "not a .blend file" of decision 28 (AnalyzeFailed).
enum class EBlenderHeaderError : uint8
{
	Truncated,   // the bytes end inside the header (or inside the zstd frame's first block before the header is decoded)
	NotBlend,    // neither "BLENDER" nor a zstd frame or a gzip member; or a zstd frame whose content is not "BLENDER"
	BadField,    // "BLENDER" followed by a header size, pointer size, byte order or digit no header form has
	BadZstd,     // a zstd frame whose first block zstd refuses
};

/**
 * The header of the .blend whose first bytes FileStart holds: at least BlenderHeaderReadBytes of them, or the whole file when
 * it is shorter (fewer can make a zstd file Truncated). nullopt for anything that is no header of the forms above, with the
 * reason in OutError when given.
 */
[[nodiscard]] FRT_CORE_API std::optional<SBlenderHeader> ReadBlenderHeader (
	std::span<const uint8> FileStart,
	EBlenderHeaderError* OutError = nullptr);

// AnalyzeFailed's text for Error: "not a .blend file: ..." (decision 28).
[[nodiscard]] FRT_CORE_API FStringView DescribeBlenderHeaderError (EBlenderHeaderError Error) noexcept;

// A header's Version as the BlenderVersion tag spells it (decision 35): major "." minor, the minor without leading zeros
// (279 is "2.79", 501 is "5.1", 300 is "3.0"); empty for 0 (unknown).
[[nodiscard]] FRT_CORE_API FString FormatBlenderVersion (uint16 Version);
}
