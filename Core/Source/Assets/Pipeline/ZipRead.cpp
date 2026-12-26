#include "Assets/Pipeline/ZipRead.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <optional>

// stb_image's raw zlib decoder (decision 5): its implementation is the texture kernel's (Pipeline/Builders/TextureKernel.cpp,
// the engine's one STB_IMAGE_IMPLEMENTATION, which compiles zlib in), declared extern here.
#include <stb_image.h>

#include "Hash/Crc32.h"


// A source of the Translate:Texture.Krita row (Assets/BuilderVersions.inl): pure, spans in, no I/O.
namespace frt::assets
{
namespace
{
constexpr uint32 EndSignature = 0x06054B50u;   // end of central directory record
constexpr uint32 Zip64LocatorSignature = 0x07064B50u;
constexpr uint32 Zip64EndSignature = 0x06064B50u;
constexpr uint32 CentralSignature = 0x02014B50u;
constexpr uint32 LocalSignature = 0x04034B50u;
constexpr uint32 DigitalSignatureSignature = 0x05054B50u;   // the central directory's optional last record
constexpr uint64 EndBytes = 22u;
constexpr uint64 Zip64LocatorBytes = 20u;
constexpr uint64 Zip64EndBytes = 56u;
constexpr uint64 CentralBytes = 46u;
constexpr uint16 Zip64ExtraId = 0x0001u;
constexpr uint16 EncryptedFlag = 0x0001u;

uint16 Le16 (std::span<const uint8> Bytes, size_t At) noexcept
{
	return static_cast<uint16>(Bytes[At] | (Bytes[At + 1u] << 8u));
}

uint32 Le32 (std::span<const uint8> Bytes, size_t At) noexcept
{
	return static_cast<uint32>(Bytes[At]) | (static_cast<uint32>(Bytes[At + 1u]) << 8u)
		| (static_cast<uint32>(Bytes[At + 2u]) << 16u) | (static_cast<uint32>(Bytes[At + 3u]) << 24u);
}

uint64 Le64 (std::span<const uint8> Bytes, size_t At) noexcept
{
	return static_cast<uint64>(Le32(Bytes, At)) | (static_cast<uint64>(Le32(Bytes, At + 4u)) << 32u);
}

// A + B, false when it wraps 2^64.
bool AddChecked (uint64 A, uint64 B, uint64& Out) noexcept
{
	Out = A + B;
	return Out >= A;
}

FStringView DescribeMethod (uint16 Method) noexcept
{
	switch (Method)
	{
		case 0u: return "stored";
		case 8u: return "deflated";
		case 9u: return "deflate64";
		case 12u: return "bzip2";
		case 14u: return "LZMA";
		case 93u: return "zstd";
		case 95u: return "xz";
		case 98u: return "PPMd";
		case 99u: return "AES-encrypted";
		default: return "unknown";
	}
}

const FString& NameOf (const SZipEntry& Entry)
{
	return Entry.Name;
}

// Encryption and the method, before anything is read or allocated.
EZipRead CheckReadable (const SZipEntry& Entry, FString& OutError)
{
	if ((Entry.Flags & EncryptedFlag) != 0u)
	{
		OutError = FString::Format("entry '{}' is encrypted: FRT reads no encrypted entry", NameOf(Entry));
		return EZipRead::Unsupported;
	}
	if (Entry.Method != 0u && Entry.Method != 8u)
	{
		OutError = FString::Format(
			"entry '{}' is compressed with method {} ({}): FRT reads stored (0) and deflated (8) entries",
			NameOf(Entry), Entry.Method, DescribeMethod(Entry.Method));
		return EZipRead::Unsupported;
	}
	return EZipRead::Ok;
}

// Whether a deflated entry's data can inflate to the size the central directory says (ZipDeflateMaxRatio bytes a byte, and
// one byte's worth more), checked before anything is read or allocated: no allocation follows from a size its data cannot fill.
EZipRead CheckInflatable (const SZipEntry& Entry, FString& OutError)
{
	if (Entry.Method != 8u)
	{
		return EZipRead::Ok;
	}
	const uint64 most = Entry.CompressedSize >= (~uint64 { 0u } - ZipDeflateMaxRatio) / ZipDeflateMaxRatio
		? ~uint64 { 0u }
		: (Entry.CompressedSize + 1u) * ZipDeflateMaxRatio;
	if (Entry.UncompressedSize > most)
	{
		OutError = FString::Format(
			"entry '{}' is {} bytes uncompressed from {} deflated bytes, which inflate to {} at most: the central directory's "
			"sizes are damaged",
			NameOf(Entry), Entry.UncompressedSize, Entry.CompressedSize, most);
		return EZipRead::Damaged;
	}
	return EZipRead::Ok;
}

/**
 * stb_image's failure reason is per thread and set only by a failure that names one, and a deflate block of the reserved type
 * 3 after the first block fails naming none (stbi__parse_zlib): a reason an earlier call left on this thread - another
 * entry's "output buffer limit" - would be taken for this call's. So it is replaced before each inflate: an empty input fails
 * at once with "zlib corrupt" (its first block read as a stored one whose LEN and NLEN are both zero), never "output buffer
 * limit".
 */
void ResetStbFailureReason () noexcept
{
	char none = 0;
	(void)stbi_zlib_decode_noheader_buffer(&none, 0, &none, 0);
}

// The ZIP64 extra field of a central record (APPNOTE 4.5.3): the 64-bit values of exactly the fields whose 32-bit form is
// all ones, in the order uncompressed size, compressed size, local header offset. False when it is too short for them.
bool ApplyZip64Extra (std::span<const uint8> Extra, bool bUsize, bool bCsize, bool bOffset, SZipEntry& Entry)
{
	size_t at = 0u;
	while (at + 4u <= Extra.size())
	{
		const uint16 id = Le16(Extra, at);
		const uint16 size = Le16(Extra, at + 2u);
		if (at + 4u + size > Extra.size())
		{
			return false;
		}
		if (id == Zip64ExtraId)
		{
			const std::span<const uint8> field = Extra.subspan(at + 4u, size);
			size_t read = 0u;
			const auto take = [&] (uint64& Value)
			{
				if (read + 8u > field.size())
				{
					return false;
				}
				Value = Le64(field, read);
				read += 8u;
				return true;
			};
			if ((bUsize && !take(Entry.UncompressedSize)) || (bCsize && !take(Entry.CompressedSize))
				|| (bOffset && !take(Entry.LocalHeaderOffset)))
			{
				return false;
			}
			return true;
		}
		at += 4u + size;
	}
	// No ZIP64 extra: an all-ones field keeps its value, which the checks after this bound like any other.
	return true;
}
}


const SZipEntry* SZipDirectory::Find (FStringView Name, uint32* OutCount) const noexcept
{
	const SZipEntry* first = nullptr;
	uint32 count = 0u;
	for (const SZipEntry& entry : Entries)
	{
		if (entry.Name == Name)
		{
			first = first != nullptr ? first : &entry;
			++count;
		}
	}
	if (OutCount != nullptr)
	{
		*OutCount = count;
	}
	return first;
}

/**
 * Every refusal the central directory alone decides, before anything is read or allocated, in this order: encryption and the
 * method (CheckReadable), the cap (TooLarge: over ZipEntryMaxBytes uncompressed, or compressed past stb's int lengths), a
 * deflated entry's ratio (CheckInflatable) and a stored entry whose two sizes differ (Damaged). ExtractZipEntry and
 * DecodeZipEntryPrefix both call it, and so does Analyze's whole-entry read before it reads the data (KritaImporter.cpp), so
 * every path refuses exactly what the extraction would from the same facts.
 */
EZipRead CheckZipEntryExtractable (const SZipEntry& Entry, FString& OutError)
{
	if (const EZipRead readable = CheckReadable(Entry, OutError); readable != EZipRead::Ok)
	{
		return readable;
	}
	if (Entry.UncompressedSize > ZipEntryMaxBytes || Entry.CompressedSize > static_cast<uint64>(INT_MAX))
	{
		OutError = FString::Format(
			"entry '{}' is {} bytes uncompressed ({} compressed): FRT extracts at most {} MiB", NameOf(Entry),
			Entry.UncompressedSize, Entry.CompressedSize, ZipEntryMaxBytes / (1024u * 1024u));
		return EZipRead::TooLarge;
	}
	if (const EZipRead inflatable = CheckInflatable(Entry, OutError); inflatable != EZipRead::Ok)
	{
		return inflatable;
	}
	if (Entry.Method == 0u && Entry.CompressedSize != Entry.UncompressedSize)
	{
		OutError = FString::Format(
			"stored entry '{}' is {} bytes compressed and {} uncompressed", NameOf(Entry), Entry.CompressedSize,
			Entry.UncompressedSize);
		return EZipRead::Damaged;
	}
	return EZipRead::Ok;
}

bool ReadZipDirectory (std::span<const uint8> Tail, uint64 FileSize, SZipDirectory& Out, FString& OutError)
{
	Out = SZipDirectory {};
	if (Tail.size() > FileSize)
	{
		OutError = FString::Format("{} bytes were given as the end of a {}-byte file", Tail.size(), FileSize);
		return false;
	}
	if (Tail.size() < EndBytes)
	{
		OutError = FString::Format("the file is {} bytes: too short for a zip archive's end record", FileSize);
		return false;
	}
	const uint64 tailStart = FileSize - Tail.size();

	// The end record: the last signature whose comment length reaches the end (one inside a comment does not).
	std::optional<size_t> end;
	const size_t lowest = Tail.size() > EndBytes + 65535u ? Tail.size() - EndBytes - 65535u : 0u;
	for (size_t at = Tail.size() - EndBytes + 1u; at-- > lowest;)
	{
		if (Le32(Tail, at) == EndSignature && at + EndBytes + Le16(Tail, at + 20u) == Tail.size())
		{
			end = at;
			break;
		}
	}
	if (!end)
	{
		OutError = FString::Format(
			"no zip end record in the file's last {} bytes (not a zip archive, or one cut short)", Tail.size());
		return false;
	}
	const uint64 endOffset = tailStart + *end;
	uint64 disk = Le16(Tail, *end + 4u);
	uint64 directoryDisk = Le16(Tail, *end + 6u);
	uint64 entriesOnDisk = Le16(Tail, *end + 8u);
	uint64 entries = Le16(Tail, *end + 10u);
	uint64 directorySize = Le32(Tail, *end + 12u);
	uint64 directoryOffset = Le32(Tail, *end + 16u);
	uint64 directoryLimit = endOffset;   // the directory ends before this

	if (entries == 0xFFFFu || entriesOnDisk == 0xFFFFu || directorySize == 0xFFFFFFFFu || directoryOffset == 0xFFFFFFFFu
		|| disk == 0xFFFFu || directoryDisk == 0xFFFFu)
	{
		// ZIP64: the locator right before the end record names the ZIP64 end record.
		Out.bZip64 = true;
		if (endOffset < Zip64LocatorBytes || endOffset - Zip64LocatorBytes < tailStart)
		{
			OutError = FString("the end record asks for a ZIP64 end record, and no ZIP64 locator precedes it");
			return false;
		}
		const size_t locator = static_cast<size_t>(endOffset - Zip64LocatorBytes - tailStart);
		if (Le32(Tail, locator) != Zip64LocatorSignature)
		{
			OutError = FString("the end record asks for a ZIP64 end record, and no ZIP64 locator precedes it");
			return false;
		}
		const uint64 zip64End = Le64(Tail, locator + 8u);
		if (Le32(Tail, locator + 4u) != 0u || Le32(Tail, locator + 16u) > 1u)
		{
			OutError = FString("a multi-volume zip archive: FRT reads single-file archives");
			return false;
		}
		uint64 zip64EndLast = 0u;
		if (!AddChecked(zip64End, Zip64EndBytes, zip64EndLast) || zip64EndLast > endOffset - Zip64LocatorBytes)
		{
			OutError = FString::Format("the ZIP64 locator names an end record at {}, past the locator", zip64End);
			return false;
		}
		if (zip64End < tailStart)
		{
			if (FileSize - zip64End > ZipDirectoryMaxBytes + ZipTailMaxBytes)
			{
				OutError = FString::Format(
					"the ZIP64 end record lies {} bytes before the file's end: FRT reads at most {} MiB of a file's end",
					FileSize - zip64End, (ZipDirectoryMaxBytes + ZipTailMaxBytes) / (1024u * 1024u));
				return false;
			}
			Out.TailBytesNeeded = FileSize - zip64End;
			OutError = FString::Format(
				"the ZIP64 end record lies {} bytes before the file's end, before the bytes read", FileSize - zip64End);
			return false;
		}
		const size_t record = static_cast<size_t>(zip64End - tailStart);
		if (Le32(Tail, record) != Zip64EndSignature)
		{
			OutError = FString::Format("no ZIP64 end record at {}, where the locator says", zip64End);
			return false;
		}
		disk = Le32(Tail, record + 16u);
		directoryDisk = Le32(Tail, record + 20u);
		entriesOnDisk = Le64(Tail, record + 24u);
		entries = Le64(Tail, record + 32u);
		directorySize = Le64(Tail, record + 40u);
		directoryOffset = Le64(Tail, record + 48u);
		directoryLimit = zip64End;
	}
	if (disk != 0u || directoryDisk != 0u || entriesOnDisk != entries)
	{
		OutError = FString("a multi-volume zip archive: FRT reads single-file archives");
		return false;
	}
	uint64 directoryEnd = 0u;
	if (!AddChecked(directoryOffset, directorySize, directoryEnd) || directoryEnd > directoryLimit)
	{
		OutError = FString::Format(
			"the central directory ({} bytes at {}) runs past its end record at {}", directorySize, directoryOffset,
			directoryLimit);
		return false;
	}
	if (entries > directorySize / CentralBytes)
	{
		OutError = FString::Format(
			"the end record counts {} entries, more than a {}-byte central directory holds", entries, directorySize);
		return false;
	}
	if (directoryOffset < tailStart)
	{
		if (directorySize > ZipDirectoryMaxBytes || FileSize - directoryOffset > ZipDirectoryMaxBytes + ZipTailMaxBytes)
		{
			OutError = FString::Format(
				"the central directory is {} bytes, {} bytes before the file's end: FRT reads at most {} MiB of a file's end",
				directorySize, FileSize - directoryOffset, (ZipDirectoryMaxBytes + ZipTailMaxBytes) / (1024u * 1024u));
			return false;
		}
		Out.TailBytesNeeded = FileSize - directoryOffset;
		OutError = FString::Format(
			"the central directory starts {} bytes before the file's end, before the bytes read",
			FileSize - directoryOffset);
		return false;
	}

	const std::span<const uint8> directory =
		Tail.subspan(static_cast<size_t>(directoryOffset - tailStart), static_cast<size_t>(directorySize));
	Out.Entries.reserve(static_cast<size_t>(entries));
	size_t at = 0u;
	for (uint64 index = 0u; index < entries; ++index)
	{
		if (at + CentralBytes > directory.size() || Le32(directory, at) != CentralSignature)
		{
			OutError = FString::Format(
				"the central directory is cut short or damaged at its record {} of {}", index + 1u, entries);
			Out.Entries.clear();
			return false;
		}
		SZipEntry& entry = Out.Entries.emplace_back();
		entry.Flags = Le16(directory, at + 8u);
		entry.Method = Le16(directory, at + 10u);
		entry.Crc32 = Le32(directory, at + 16u);
		entry.CompressedSize = Le32(directory, at + 20u);
		entry.UncompressedSize = Le32(directory, at + 24u);
		const size_t nameLength = Le16(directory, at + 28u);
		const size_t extraLength = Le16(directory, at + 30u);
		const size_t commentLength = Le16(directory, at + 32u);
		entry.LocalHeaderOffset = Le32(directory, at + 42u);
		if (at + CentralBytes + nameLength + extraLength + commentLength > directory.size())
		{
			OutError =
				FString::Format("the central directory is cut short in its record {} of {}", index + 1u, entries);
			Out.Entries.clear();
			return false;
		}
		entry.Name = FString::FromUtf8Lossy(
			FStringView(reinterpret_cast<const char*>(directory.data() + at + CentralBytes), nameLength));
		entry.NameBytes = static_cast<uint32>(nameLength);
		if (!ApplyZip64Extra(
			directory.subspan(at + CentralBytes + nameLength, extraLength), entry.UncompressedSize == 0xFFFFFFFFu,
			entry.CompressedSize == 0xFFFFFFFFu, entry.LocalHeaderOffset == 0xFFFFFFFFu, entry))
		{
			OutError = FString::Format("entry '{}' has a damaged extra field", NameOf(entry));
			Out.Entries.clear();
			return false;
		}
		// Never a read past the file: the local header and the data must fit before its end, with no sum wrapping.
		uint64 last = 0u;
		if (!AddChecked(entry.LocalHeaderOffset, ZipLocalHeaderBytes + nameLength, last)
			|| !AddChecked(last, entry.CompressedSize, last) || last > FileSize)
		{
			OutError = FString::Format(
				"entry '{}' ({} bytes at {}) passes the file's end", NameOf(entry), entry.CompressedSize,
				entry.LocalHeaderOffset);
			Out.Entries.clear();
			return false;
		}
		at += CentralBytes + nameLength + extraLength + commentLength;
	}
	// The counted records must fill the directory: bytes past them are records the end record does not count - a second
	// mergedimage.png, which a reader walking the directory by its size sees and this one would not. Only a digital signature
	// record (APPNOTE 4.3.13) that ends the directory exactly may follow them.
	if (const std::span<const uint8> rest = directory.subspan(at);
		!rest.empty()
		&& !(rest.size() >= 6u && Le32(rest, 0u) == DigitalSignatureSignature && 6u + Le16(rest, 4u) == rest.size()))
	{
		OutError = FString::Format(
			"the central directory holds {} bytes past the {} records its end record counts", rest.size(), entries);
		Out.Entries.clear();
		return false;
	}
	Out.DirectoryOffset = directoryOffset;
	Out.DirectorySize = directorySize;
	return true;
}

EZipRead ReadZipLocalHeader (
	std::span<const uint8> Header,
	const SZipEntry& Entry,
	uint64 FileSize,
	uint64& OutDataOffset,
	FString& OutError)
{
	OutDataOffset = 0u;
	if (Header.size() < ZipLocalHeaderBytes || Le32(Header, 0u) != LocalSignature)
	{
		OutError = FString::Format("no local header for entry '{}' at {}", NameOf(Entry), Entry.LocalHeaderOffset);
		return EZipRead::Damaged;
	}
	const size_t nameLength = Le16(Header, 26u);
	const uint64 extraLength = Le16(Header, 28u);
	if (Le16(Header, 8u) != Entry.Method || nameLength != Entry.NameBytes
		|| Header.size() < ZipLocalHeaderBytes + nameLength
		|| FString::FromUtf8Lossy(
			FStringView(reinterpret_cast<const char*>(Header.data() + ZipLocalHeaderBytes), nameLength)) != Entry.Name)
	{
		OutError = FString::Format(
			"the local header at {} does not match the central directory's entry '{}'", Entry.LocalHeaderOffset,
			NameOf(Entry));
		return EZipRead::Damaged;
	}
	uint64 data = 0u;
	uint64 last = 0u;
	if (!AddChecked(Entry.LocalHeaderOffset, ZipLocalHeaderBytes + nameLength + extraLength, data)
		|| !AddChecked(data, Entry.CompressedSize, last) || last > FileSize)
	{
		OutError = FString::Format(
			"entry '{}' ({} bytes after its local header at {}) passes the file's end", NameOf(Entry),
			Entry.CompressedSize, Entry.LocalHeaderOffset);
		return EZipRead::Damaged;
	}
	OutDataOffset = data;
	return EZipRead::Ok;
}

EZipRead ExtractZipEntry (
	std::span<const uint8> Archive,
	const SZipEntry& Entry,
	std::vector<uint8>& Out,
	FString& OutError)
{
	Out.clear();
	if (const EZipRead extractable = CheckZipEntryExtractable(Entry, OutError); extractable != EZipRead::Ok)
	{
		return extractable;
	}
	if (Entry.LocalHeaderOffset >= Archive.size())
	{
		OutError = FString::Format(
			"entry '{}' has its local header at {}, past the archive's {} bytes", NameOf(Entry),
			Entry.LocalHeaderOffset, Archive.size());
		return EZipRead::Damaged;
	}
	uint64 dataOffset = 0u;
	if (const EZipRead header = ReadZipLocalHeader(
			Archive.subspan(static_cast<size_t>(Entry.LocalHeaderOffset)), Entry, Archive.size(), dataOffset, OutError);
		header != EZipRead::Ok)
	{
		return header;
	}
	const std::span<const uint8> data =
		Archive.subspan(static_cast<size_t>(dataOffset), static_cast<size_t>(Entry.CompressedSize));
	if (Entry.Method == 0u)
	{
		Out.assign(data.begin(), data.end());   // its two sizes are equal (CheckZipEntryExtractable)
	}
	else
	{
		Out.resize(static_cast<size_t>(Entry.UncompressedSize));
		// A one-byte stand-in for an empty entry's buffer: stb is given room for 0 bytes either way.
		char empty = 0;
		char* const buffer = Out.empty() ? &empty : reinterpret_cast<char*>(Out.data());
		ResetStbFailureReason();
		const int decoded = stbi_zlib_decode_noheader_buffer(
			buffer, static_cast<int>(Out.size()), reinterpret_cast<const char*>(data.data()),
			static_cast<int>(data.size()));
		if (decoded < 0 || static_cast<uint64>(decoded) != Entry.UncompressedSize)
		{
			const char* const reason = stbi_failure_reason();
			OutError = decoded < 0
				? FString::Format(
					"entry '{}' does not inflate to its {} bytes: {}", NameOf(Entry), Entry.UncompressedSize,
					reason != nullptr ? FStringView(reason) : FStringView("no reason given"))
				: FString::Format(
					"entry '{}' inflates to {} bytes, and the central directory says {}", NameOf(Entry), decoded,
					Entry.UncompressedSize);
			Out.clear();
			return EZipRead::Damaged;
		}
	}
	if (const uint32 crc = hash::Crc32(Out); crc != Entry.Crc32)
	{
		OutError = FString::Format(
			"entry '{}' has CRC-32 {:08x}, and the central directory says {:08x}", NameOf(Entry), crc, Entry.Crc32);
		Out.clear();
		return EZipRead::Damaged;
	}
	return EZipRead::Ok;
}

EZipRead DecodeZipEntryPrefix (
	std::span<const uint8> Data,
	const SZipEntry& Entry,
	std::vector<uint8>& Out,
	FString& OutError)
{
	Out.clear();
	if (const EZipRead extractable = CheckZipEntryExtractable(Entry, OutError); extractable != EZipRead::Ok)
	{
		return extractable;   // Analyze refuses what the extraction would, from the same directory facts
	}
	const size_t want = static_cast<size_t>((std::min)(Entry.UncompressedSize, uint64 { ZipPrefixOutputBytes }));
	if (Entry.Method == 0u || want == 0u)
	{
		const size_t available =
			(std::min)(Data.size(), static_cast<size_t>((std::min)(Entry.CompressedSize, uint64 { want })));
		Out.assign(Data.begin(), Data.begin() + static_cast<ptrdiff_t>(available));
		return EZipRead::Ok;
	}
	if (Data.empty())
	{
		OutError = FString::Format("entry '{}' has no data to inflate", NameOf(Entry));
		return EZipRead::Damaged;
	}
	const uint32 blockType = (Data[0] >> 1u) & 3u;
	if (blockType == 3u)
	{
		OutError = FString::Format("entry '{}' starts with a deflate block of the reserved type 3", NameOf(Entry));
		return EZipRead::Damaged;
	}
	// The bounded inflate. stb stops at the buffer's end having written all of it but at most the last symbol (258 bytes) or
	// the last stored block (65535 bytes, copied whole or not at all), so the first ZipPrefixOutputBytes are complete.
	const bool bWhole = Entry.UncompressedSize <= ZipPrefixOutputBytes + ZipStoredBlockMaxBytes;
	const size_t room =
		static_cast<size_t>(bWhole ? Entry.UncompressedSize : uint64 { ZipPrefixOutputBytes + ZipStoredBlockMaxBytes });
	const size_t input = (std::min)({
		Data.size(), static_cast<size_t>(ZipPrefixInputBytes),
		static_cast<size_t>((std::min)(Entry.CompressedSize, uint64 { ZipPrefixInputBytes }))
	});
	Out.resize(room);
	ResetStbFailureReason();   // "output buffer limit" below must be this call's
	const int decoded = stbi_zlib_decode_noheader_buffer(
		reinterpret_cast<char*>(Out.data()), static_cast<int>(room), reinterpret_cast<const char*>(Data.data()),
		static_cast<int>(input));
	if (decoded >= 0)
	{
		// The stream ended inside the buffer. Within data cut short of the entry's end that proves nothing: the zero bits stb
		// pads past the cut read as an end of block when the cut leaves a final block's first bits (its header and a code
		// starting with zeros), and a symbol across the cut can be finished from them. Only the whole entry decides.
		if (input < Entry.CompressedSize)
		{
			OutError = FString::Format(
				"entry '{}' ends after {} bytes within its first {} of {} bytes of data: its whole data decides",
				NameOf(Entry), decoded, input, Entry.CompressedSize);
			Out.clear();
			return EZipRead::Undecided;
		}
		// The whole data: the stream is the whole entry, which must be exactly the directory's size.
		if (static_cast<uint64>(decoded) != Entry.UncompressedSize)
		{
			OutError = FString::Format(
				"entry '{}' inflates to {} bytes, and the central directory says {}", NameOf(Entry), decoded,
				Entry.UncompressedSize);
			Out.clear();
			return EZipRead::Damaged;
		}
		Out.resize(want);
		return EZipRead::Ok;
	}
	const char* const reason = stbi_failure_reason();
	const FStringView why = reason != nullptr ? FStringView(reason) : FStringView("no reason given");
	const bool bLimit = why == FStringView("output buffer limit");
	if (bLimit && !bWhole)
	{
		Out.resize(want);
		return EZipRead::Ok;
	}
	Out.clear();
	if (input < Entry.CompressedSize)
	{
		// The data was cut: a stored block or a symbol across the cut fails as damage would. Only the whole entry decides.
		OutError = FString::Format(
			"entry '{}' does not inflate from its first {} of {} bytes ({}): its whole data decides", NameOf(Entry),
			input, Entry.CompressedSize, why);
		return EZipRead::Undecided;
	}
	OutError = bLimit
		? FString::Format(
			"entry '{}' inflates past the {} bytes the central directory says", NameOf(Entry), Entry.UncompressedSize)
		: FString::Format("entry '{}' does not inflate: {}", NameOf(Entry), why);
	return EZipRead::Damaged;
}
}
