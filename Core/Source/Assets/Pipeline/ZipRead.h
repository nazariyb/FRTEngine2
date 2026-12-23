#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * The zip reader (AssetManager-Design I28 as amended by M9c decision 5: no third-party zip library): the central directory
 * of an archive, and its stored and deflated entries, the deflate through stb_image's raw zlib decoder (vendored; its one
 * implementation is the texture kernel's, Pipeline/Builders/TextureKernel.cpp) and the engine's CRC-32 (Hash/Crc32.h). It
 * reads `.kra` and `.ora` files for the Texture.Krita importer (decisions 6-8). Pure and span-based: it does no I/O of its
 * own - the importer reads the ranges it names (the file's tail, an entry's local header and data) and hands them over.
 * A source of the Translate:Texture.Krita row (Assets/BuilderVersions.inl). Any thread.
 *
 * What it trusts: the central directory alone gives an entry's sizes and CRC; the local header gives only the data's offset
 * (its own name and extra lengths: Krita 5.2.2 writes a zip64 extra into every local header and none into the central
 * directory) and must repeat the central directory's name and method. So general-purpose bit 3's data descriptors never
 * matter. A local header that differs, a stream that does not inflate to exactly the directory's size, a CRC that differs, an
 * offset plus a size that wraps 2^64 or passes the bytes there are, all make a damaged archive, never a read past them.
 * ZIP64 is honoured where a field of the end record or of a central record is 0xFFFF / 0xFFFFFFFF (APPNOTE 4.3.14-4.3.16,
 * 4.5.3). Multi-volume archives, encryption and every method but stored (0) and deflated (8) are refused.
 */
namespace frt::assets
{
// The end of central directory record (22 bytes and a comment of up to 65535), the ZIP64 locator (20) and the smallest ZIP64
// end record (56): the file's last bytes ReadZipDirectory looks through for them.
inline constexpr uint64 ZipTailMaxBytes = 65535u + 22u + 20u + 56u;
// The tail of a file of FileSize bytes to read first.
[[nodiscard]] constexpr uint64 GetZipTailBytes (uint64 FileSize) noexcept
{
	return FileSize < ZipTailMaxBytes ? FileSize : ZipTailMaxBytes;
}
// The largest central directory ReadZipDirectory asks for when it starts before the tail it was given
// (SZipDirectory::TailBytesNeeded; about 700 000 entries of Krita's names): a larger one, or one - or a ZIP64 end record - that
// lies further than this and ZipTailMaxBytes from the file's end, is refused, so a damaged offset never asks for the file.
inline constexpr uint64 ZipDirectoryMaxBytes = 64ull * 1024u * 1024u;
// The largest entry extracted (decision 5): an entry over it is refused before anything is allocated. Under INT_MAX, stb's
// int lengths. The largest merged image seen on this PC is 69.7 MB; the Texture builder's own limits refuse what it
// cannot mip.
inline constexpr uint64 ZipEntryMaxBytes = 1ull << 30;
// The most bytes one byte of deflate data inflates to: a 258-byte copy from a one-bit length code and a one-bit distance code,
// the shortest codes there are. A deflated entry whose central directory says more than this many bytes a byte of its data,
// and one byte's worth more (the zero bits stb pads past the data's end finish at most the symbol across it), is damaged,
// refused before anything is allocated: a few hundred bytes claiming 1 GiB cost nothing.
inline constexpr uint64 ZipDeflateMaxRatio = 1032u;
// The fixed part of a local header, which its name and extra field follow.
inline constexpr uint32 ZipLocalHeaderBytes = 30u;
// The bounded prefix of an entry (decision 7): the decoded bytes DecodeZipEntryPrefix gives, at most, and the data it reads
// for them, at most. Its inflate stops at a buffer of ZipPrefixOutputBytes + ZipStoredBlockMaxBytes: a symbol writes at most
// 258 bytes, but stb copies a stored block (up to 65535 bytes) whole or not at all, so stopping there still leaves the first
// 64 KiB complete. The data bound gives that buffer 1.5 bytes of data a byte and one stored block that crosses it (stb
// checks a stored block's data before the buffer's room); no deflate encoder needs more.
inline constexpr uint32 ZipPrefixOutputBytes = 64u * 1024u;
inline constexpr uint32 ZipStoredBlockMaxBytes = 65535u;
inline constexpr uint32 ZipPrefixInputBytes = 256u * 1024u;

// One central directory record.
struct SZipEntry
{
	FString Name;                  // as stored, read as UTF-8 (flag bit 11; CP437 otherwise, whose ASCII is the same; any byte that is
	                               // not UTF-8 replaced): FRT looks up ASCII names only
	uint32 NameBytes = 0u;         // the stored name's length in bytes, which its local header repeats
	uint16 Flags = 0u;             // general-purpose bits: 0 encrypted, 3 sizes in a data descriptor, 11 UTF-8 name
	uint16 Method = 0u;            // 0 stored, 8 deflated; every other one is refused at extraction
	uint32 Crc32 = 0u;
	uint64 CompressedSize = 0u;    // with the ZIP64 extra applied
	uint64 UncompressedSize = 0u;
	uint64 LocalHeaderOffset = 0u;
};

// What ReadZipDirectory found.
struct SZipDirectory
{
	std::vector<SZipEntry> Entries;   // in the central directory's order
	uint64 DirectoryOffset = 0u;      // the central directory's offset and size in the file
	uint64 DirectorySize = 0u;
	bool bZip64 = false;              // the end record named a ZIP64 end record
	// Set (non-zero) by a ReadZipDirectory that failed because the central directory, or the ZIP64 end record, starts before
	// the tail it was given: call it again with the file's last TailBytesNeeded bytes (more than were given). A call for a
	// ZIP64 end record can then ask once more, for the directory before the record. 0 for every other failure.
	uint64 TailBytesNeeded = 0u;

	// The entry named Name exactly (bytes, case and all), the first of several; with OutCount, how many have it.
	[[nodiscard]] FRT_CORE_API const SZipEntry* Find (FStringView Name, uint32* OutCount = nullptr) const noexcept;
};

// An extraction's result.
enum class EZipRead : uint8
{
	Ok,
	Damaged,       // the bytes are not what the central directory says (see the comment at the top)
	Unsupported,   // encrypted, or a method other than stored (0) and deflated (8)
	TooLarge,      // over ZipEntryMaxBytes uncompressed (or a compressed size past INT_MAX): refused before any allocation
	Undecided,     // DecodeZipEntryPrefix only: its data was cut short of the entry's end, and the inflate failed or ended before
	               // the prefix was complete, which the cut can cause (a stored block or a symbol across it, the zero bits padded
	               // past it read as a final block's end): ExtractZipEntry decides
};

/**
 * The central directory of a zip archive of FileSize bytes from Tail, its last bytes: GetZipTailBytes(FileSize) of them
 * first, the whole archive at most. The end record is the last signature in the tail whose comment length reaches the file's
 * end (a signature inside a comment is passed over); its ZIP64 locator and end record are read where one of its fields
 * says so. The records the end record counts must fill the directory's size (only a digital signature record may follow
 * them): a record it does not count would be an entry other readers see and this one would not. False with OutError saying
 * what is wrong, and Out.TailBytesNeeded set when only more of the file's end is needed
 * (the directory or the ZIP64 end record starts before the tail; at most ZipDirectoryMaxBytes of directory): a caller asks
 * again while that grows, at most twice.
 */
[[nodiscard]] FRT_CORE_API bool ReadZipDirectory (std::span<const uint8> Tail, uint64 FileSize, SZipDirectory& Out, FString& OutError);

/**
 * The offset of Entry's data in its file of FileSize bytes, from its local header: Header holds the file's bytes from
 * Entry.LocalHeaderOffset on, at least ZipLocalHeaderBytes + Entry.NameBytes of them (fewer only where the file ends).
 * Damaged for a missing signature, a name or a method other than the central directory's, or data that would pass the
 * file's end; the local sizes, CRC and flags are never read.
 */
[[nodiscard]] FRT_CORE_API EZipRead ReadZipLocalHeader (std::span<const uint8> Header, const SZipEntry& Entry, uint64 FileSize, uint64& OutDataOffset,
	FString& OutError);

/**
 * Every refusal of ExtractZipEntry's that Entry's central-directory facts alone decide, before anything is read or allocated:
 * Unsupported (encrypted, another method), TooLarge (over ZipEntryMaxBytes uncompressed, or compressed past INT_MAX), Damaged
 * (a deflated entry claiming more than ZipDeflateMaxRatio bytes a byte of its data, a stored one whose two sizes differ), each
 * with OutError; Ok otherwise. ExtractZipEntry and DecodeZipEntryPrefix ask it first, and so does a caller that reads an
 * entry's data whole to extract it (KritaImporter.cpp's Analyze), so that every path refuses the same entries (the cross-piece
 * review's formats-1). A compressed size past 1 GiB within INT_MAX is no refusal: an incompressible entry at the cap, in
 * deflate's stored blocks (5 bytes more each 65535), is 1 GiB and 80 KiB.
 */
[[nodiscard]] FRT_CORE_API EZipRead CheckZipEntryExtractable (const SZipEntry& Entry, FString& OutError);

/**
 * Entry's bytes, whole, into Out, from Archive: the archive's bytes (or any span holding the entry's local header at
 * Entry.LocalHeaderOffset and its data after it, the span's end standing for the file's). Stored entries are copied;
 * deflated ones go through stbi_zlib_decode_noheader_buffer into exactly UncompressedSize bytes, which the stream must fill
 * exactly. Then the CRC-32 is checked. The cap, the method and the sizes (a deflated entry may claim at most
 * ZipDeflateMaxRatio bytes a byte of its data, a stored one's two sizes must be equal) are checked before anything is read
 * or allocated, as DecodeZipEntryPrefix checks them: a TooLarge, an Unsupported or such a Damaged call leaves Out empty with
 * its capacity untouched. Out is empty after any failure.
 */
[[nodiscard]] FRT_CORE_API EZipRead ExtractZipEntry (std::span<const uint8> Archive, const SZipEntry& Entry, std::vector<uint8>& Out,
	FString& OutError);

/**
 * The first decoded bytes of Entry (decision 7) into Out, from Data: the entry's data from its start (ReadZipLocalHeader's
 * offset), of which at most ZipPrefixInputBytes are read (give min(CompressedSize, ZipPrefixInputBytes)). Out holds exactly
 * the entry's first min(UncompressedSize, ZipPrefixOutputBytes) bytes:
 * - stored (method 0): the data's first bytes;
 * - deflated: a bounded inflate into min(UncompressedSize, ZipPrefixOutputBytes + ZipStoredBlockMaxBytes) bytes, which stops
 *   at the buffer's end (stb's "output buffer limit", this call's), whatever the blocks: Huffman, or stored ones of any
 *   length (Krita writes some), empty ones (a sync flush) included.
 * No CRC is checked (the whole entry is not read). First, before anything is read or allocated, every refusal of
 * ExtractZipEntry's that the central directory alone decides, through the same check, so Analyze refuses what the extraction
 * would: Unsupported (encrypted, another method), TooLarge (over ZipEntryMaxBytes, or compressed past INT_MAX), Damaged (a
 * deflated entry claiming more than ZipDeflateMaxRatio bytes a byte of its data, a stored one whose two sizes differ). Then
 * Damaged for a stream that fails or ends early within the whole data, a stream that inflates past UncompressedSize,
 * or a first block of the reserved type; Undecided for one that fails, or ends, within data cut short of the entry's end
 * (read it whole: the zero bits the decoder pads past a cut can read as a final block's end). When the inflate stops at the
 * buffer's end, those bits never reach the first 64 KiB: the buffer's 65535 bytes past them are far more than the few
 * symbols they decode.
 */
[[nodiscard]] FRT_CORE_API EZipRead DecodeZipEntryPrefix (std::span<const uint8> Data, const SZipEntry& Entry, std::vector<uint8>& Out,
	FString& OutError);
}
