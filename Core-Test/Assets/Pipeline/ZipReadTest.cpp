// The zip reader (Assets/Pipeline/ZipRead.h; M9c decisions 5-7, the I28 amendment), over archives the test writes
// (DccFixtures.h: two raw-deflate encoders, every CRC hash::Crc32's). Invariants:
// - the directory lists every entry with the central directory's name, method, CRC, sizes and offset, in order; ExtractZipEntry
//   of a stored, a stored-block and a fixed-Huffman entry gives exactly the bytes written, the CRC-32 checked;
// - only the central directory's sizes and CRC count: a local ZIP64 extra (Krita 5.2.2), and bit 3's zeroed local fields with a
//   descriptor after the data (with and without its signature, and with 8-byte sizes) extract alike; a local header whose name
//   or method differs from the central directory's is a damaged archive;
// - a ZIP64 end record is honoured; the end record is the last signature whose comment reaches the file's end (a fake one in
//   a 65535-byte comment is passed over); a central directory that starts before the tail given asks for the longer tail it
//   needs (TailBytesNeeded) and reads from it; a ZIP64 end record before the tail asks for itself, then for its directory;
// - an end record pointing further back than ZipDirectoryMaxBytes and the tail is refused, never asked for;
// - the counted records must fill the directory: a second mergedimage.png the end record does not count makes the archive
//   damaged; a digital signature record that ends the directory exactly is allowed;
// - a ZIP64 extra whose offset plus size wraps 2^64, a truncated central directory and a bad CRC are damaged; an entry claiming
//   2 GiB is TooLarge with Out's capacity still 0 (Out is the reader's only allocation); a deflated entry claiming more than
//   ZipDeflateMaxRatio bytes a byte of its data (1 GiB from 984 bytes) is Damaged with Out's capacity still 0, and its prefix
//   Damaged too, while a run of 258-byte copies extracts; encryption and method 12 are Unsupported, naming the method; two
//   root entries of one name are counted; the prefix refuses whatever the extraction refuses from the directory alone (the
//   cross-piece fix formats-1): a stored entry whose two sizes differ is Damaged, and 1 GiB + 1 claimed from enough deflated
//   data, or stored, or a compressed size past INT_MAX TooLarge, before Out grows; that check (CheckZipEntryExtractable,
//   which Analyze's whole-entry read asks first) gives the extraction's answer for each, and admits a compressed size past
//   1 GiB within INT_MAX (an incompressible entry at the cap in deflate's stored blocks), as the extraction does;
// - the bounded prefix (decision 7): the first 64 KiB of a stored entry and of the bounded inflate of stored blocks, a 320 KiB
//   literal-only Huffman block, a Huffman block then stored blocks, and any of them after empty stored blocks (a sync flush) -
//   from the whole data and from the data cut at ZipPrefixInputBytes alike - are the full extraction's first bytes, so
//   GetImageInfo reads the same header from each; a stream that fails within cut data (a stored block across the cut, 60000
//   empty blocks first) is Undecided and decided by its whole data, one that fails within its whole data Damaged; a valid
//   stream the bound cuts one byte into its final block ends within the cut (stb's zero padding reads as the block's end)
//   and is Undecided too, not Damaged; a stream corrupted early fails the prefix or the extraction;
// - a block of the reserved type 3 after the first fails the prefix as damaged, whatever reason an earlier call left on the
//   thread (stb names none for it);
// - the sweep: every prefix length and every single-byte flip (XOR 0x01 and 0xFF) of one small `.kra` gives a defined result -
//   a refused directory, or entries whose extraction either fails or gives exactly the merged image's bytes - never a crash or
//   a read past the span (Debug's checked spans).
#include <gtest/gtest.h>

#include <algorithm>
#include <climits>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "../DccFixtures.h"

#include "Assets/Pipeline/Importers/KritaTranslate.h"
#include "Assets/Pipeline/Importers/TextureImport.h"
#include "Assets/Pipeline/ZipRead.h"
#include "Hash/Crc32.h"

using namespace frt;
using namespace frt::assets;


namespace
{
std::vector<uint8> Text (const char* Value)
{
	return std::vector<uint8>(
		reinterpret_cast<const uint8*>(Value), reinterpret_cast<const uint8*>(Value) + std::strlen(Value));
}

test::SZipEntrySpec Entry (const char* Name, std::vector<uint8> Bytes, test::EZipEncoding Encoding)
{
	test::SZipEntrySpec entry;
	entry.Name = Name;
	entry.Bytes = std::move(Bytes);
	entry.Encoding = Encoding;
	return entry;
}

// The directory of a whole archive as the importer reads it: its tail, then each longer tail it asks for when the central
// directory or the ZIP64 end record starts before the one given (OutReads: how many reads that took).
SZipDirectory Directory (std::span<const uint8> Archive, uint32* OutReads = nullptr)
{
	SZipDirectory directory;
	FString error;
	size_t tail = static_cast<size_t>(GetZipTailBytes(Archive.size()));
	uint32 reads = 1u;
	bool bRead = ReadZipDirectory(Archive.last(tail), Archive.size(), directory, error);
	while (!bRead && directory.TailBytesNeeded > tail)
	{
		EXPECT_LE(directory.TailBytesNeeded, Archive.size());
		tail = static_cast<size_t>((std::min)(directory.TailBytesNeeded, uint64 { Archive.size() }));
		++reads;
		bRead = ReadZipDirectory(Archive.last(tail), Archive.size(), directory, error);
	}
	EXPECT_TRUE(bRead) << error.CStr();
	if (OutReads != nullptr)
	{
		*OutReads = reads;
	}
	return directory;
}

std::vector<uint8> Extract (std::span<const uint8> Archive, const SZipEntry& Entry)
{
	std::vector<uint8> out;
	FString error;
	EXPECT_EQ(ExtractZipEntry(Archive, Entry, out, error), EZipRead::Ok) << error.CStr();
	return out;
}

// The data of Entry in Archive (its local header read as the importer reads it).
std::span<const uint8> DataOf (std::span<const uint8> Archive, const SZipEntry& Entry)
{
	uint64 offset = 0u;
	FString error;
	EXPECT_EQ(
		ReadZipLocalHeader(
			Archive.subspan(static_cast<size_t>(Entry.LocalHeaderOffset)), Entry, Archive.size(), offset, error),
		EZipRead::Ok)
		<< error.CStr();
	return Archive.subspan(static_cast<size_t>(offset), static_cast<size_t>(Entry.CompressedSize));
}

std::vector<uint8> Png (uint32 Width, uint32 Height, uint32 Seed)
{
	return test::MakePng(Width, Height, test::MakeNoiseRgba(Width, Height, Seed));
}
}


TEST(ZipReadTest, TheDirectoryListsEveryEntryAndEachExtractsToTheBytesWritten)
{
	const std::vector<uint8> png = Png(16u, 8u, 1u);
	test::SZipSpec spec;
	spec.Entries.push_back(Entry("mimetype", Text("application/x-krita"), test::EZipEncoding::Stored));
	spec.Entries.push_back(Entry("stored.png", png, test::EZipEncoding::Stored));
	spec.Entries.push_back(Entry("blocks.png", png, test::EZipEncoding::StoredBlocks));
	spec.Entries.push_back(Entry("Камінь/fixed.png", png, test::EZipEncoding::FixedHuffman));
	spec.Entries.push_back(Entry("empty", {}, test::EZipEncoding::StoredBlocks));
	const std::vector<uint8> zip = test::MakeZip(spec);

	const SZipDirectory directory = Directory(zip);
	ASSERT_EQ(directory.Entries.size(), spec.Entries.size());
	EXPECT_FALSE(directory.bZip64);
	EXPECT_EQ(directory.TailBytesNeeded, 0u);
	for (size_t i = 0u; i < spec.Entries.size(); ++i)
	{
		const SZipEntry& entry = directory.Entries[i];
		SCOPED_TRACE(entry.Name.CStr());
		EXPECT_EQ(entry.Name, spec.Entries[i].Name);
		EXPECT_EQ(entry.Method, spec.Entries[i].Encoding == test::EZipEncoding::Stored ? 0u : 8u);
		EXPECT_EQ(entry.UncompressedSize, spec.Entries[i].Bytes.size());
		EXPECT_EQ(entry.Crc32, hash::Crc32(spec.Entries[i].Bytes));
		EXPECT_EQ(Extract(zip, entry), spec.Entries[i].Bytes);
	}
	EXPECT_LT(directory.Entries[3].CompressedSize, directory.Entries[3].UncompressedSize + 64u)
		<< "a Huffman stream, not stored blocks";
	EXPECT_EQ(directory.Find("blocks.png"), &directory.Entries[2]);
	EXPECT_EQ(directory.Find("BLOCKS.PNG"), nullptr) << "names are bytes";
	uint32 count = 9u;
	EXPECT_EQ(directory.Find("nothing", &count), nullptr);
	EXPECT_EQ(count, 0u);
}

// Decision 5: the local header gives only the data's offset; its sizes, CRC and flags are never read.
TEST(ZipReadTest, OnlyTheCentralDirectorysSizesAndCrcCountTheLocalHeaderGivesTheOffset)
{
	const std::vector<uint8> png = Png(8u, 8u, 2u);
	struct SCase
	{
		const char* Name;
		void (*Shape)(test::SZipEntrySpec&);
	};
	const SCase cases[] = {
		{ "a local ZIP64 extra (Krita 5.2.2)", [] (test::SZipEntrySpec& E) { E.bLocalZip64Extra = true; } },
		{ "bit 3, a descriptor with its signature", [] (test::SZipEntrySpec& E) { E.bDataDescriptor = true; } },
		{
			"bit 3, a descriptor without its signature",
			[] (test::SZipEntrySpec& E)
			{
				E.bDataDescriptor = true;
				E.bDescriptorSignature = false;
			}
		},
		{
			"bit 3, a ZIP64 descriptor",
			[] (test::SZipEntrySpec& E)
			{
				E.bDataDescriptor = true;
				E.bZip64Descriptor = true;
			}
		},
		{ "sizes and offset in the central ZIP64 extra", [] (test::SZipEntrySpec& E) { E.bCentralZip64 = true; } },
	};
	for (const SCase& c : cases)
	{
		SCOPED_TRACE(c.Name);
		for (const test::EZipEncoding encoding :
			{ test::EZipEncoding::Stored, test::EZipEncoding::StoredBlocks, test::EZipEncoding::FixedHuffman })
		{
			test::SZipSpec spec;
			spec.Entries = test::MakeKraEntries(std::span<const uint8>(png), encoding);
			for (test::SZipEntrySpec& entry : spec.Entries)
			{
				c.Shape(entry);
			}
			const std::vector<uint8> zip = test::MakeZip(spec);
			const SZipDirectory directory = Directory(zip);
			uint32 count = 0u;
			const SZipEntry* merged = FindKritaMergedImage(directory, count);
			ASSERT_NE(merged, nullptr);
			EXPECT_EQ(count, 1u);
			EXPECT_EQ(Extract(zip, *merged), png);
		}
	}
}

TEST(ZipReadTest, ALocalHeaderWhoseNameOrMethodDiffersIsADamagedArchive)
{
	const std::vector<uint8> png = Png(8u, 8u, 3u);
	for (const bool bName : { true, false })
	{
		SCOPED_TRACE(bName ? "the name" : "the method");
		test::SZipSpec spec;
		spec.Entries.push_back(Entry("mergedimage.png", png, test::EZipEncoding::Stored));
		if (bName)
		{
			spec.Entries[0].LocalName = FString("mergedimage.pnG");
		}
		else
		{
			spec.Entries[0].LocalMethod = uint16 { 8u };
		}
		const std::vector<uint8> zip = test::MakeZip(spec);
		const SZipDirectory directory = Directory(zip);
		ASSERT_EQ(directory.Entries.size(), 1u);
		std::vector<uint8> out;
		FString error;
		EXPECT_EQ(ExtractZipEntry(zip, directory.Entries[0], out, error), EZipRead::Damaged);
		EXPECT_TRUE(error.Contains("does not match the central directory")) << error.CStr();
		EXPECT_TRUE(out.empty());
	}
}

TEST(ZipReadTest, AZip64EndRecordIsHonoured)
{
	const std::vector<uint8> png = Png(8u, 8u, 4u);
	test::SZipSpec spec;
	spec.Entries = test::MakeKraEntries(std::span<const uint8>(png));
	spec.bZip64End = true;
	const std::vector<uint8> zip = test::MakeZip(spec);
	const SZipDirectory directory = Directory(zip);
	EXPECT_TRUE(directory.bZip64);
	ASSERT_EQ(directory.Entries.size(), spec.Entries.size());
	uint32 count = 0u;
	ASSERT_NE(FindKritaMergedImage(directory, count), nullptr);
	EXPECT_EQ(Extract(zip, *FindKritaMergedImage(directory, count)), png);
}

// A ZIP64 end record with extensible data behind a maximal comment starts before the first tail: the first call asks for
// the record, the second (the record read) for its directory before it, the third reads the directory.
TEST(ZipReadTest, AZip64EndRecordBeforeTheTailAsksForItselfThenForItsDirectory)
{
	const std::vector<uint8> png = Png(8u, 8u, 16u);
	test::SZipSpec spec;
	spec.Entries = test::MakeKraEntries(std::span<const uint8>(png));
	spec.bZip64End = true;
	spec.Zip64ExtensibleBytes = 1u;   // a 57-byte record: it starts one byte before the first tail
	spec.Comment.assign(65535u, uint8('c'));
	const std::vector<uint8> zip = test::MakeZip(spec);
	ASSERT_EQ(GetZipTailBytes(zip.size()), ZipTailMaxBytes);
	SZipDirectory first;
	FString error;
	EXPECT_FALSE(ReadZipDirectory(std::span<const uint8>(zip).last(ZipTailMaxBytes), zip.size(), first, error));
	EXPECT_EQ(first.TailBytesNeeded, ZipTailMaxBytes + 1u) << error.CStr();
	EXPECT_TRUE(error.Contains("ZIP64 end record")) << error.CStr();
	uint32 reads = 0u;
	const SZipDirectory directory = Directory(zip, &reads);
	EXPECT_EQ(reads, 3u);
	EXPECT_TRUE(directory.bZip64);
	ASSERT_EQ(directory.Entries.size(), spec.Entries.size());
	uint32 count = 0u;
	ASSERT_NE(FindKritaMergedImage(directory, count), nullptr);
	EXPECT_EQ(Extract(zip, *FindKritaMergedImage(directory, count)), png);
}

TEST(ZipReadTest, AFakeEndSignatureInsideAMaximalCommentIsPassedOver)
{
	const std::vector<uint8> png = Png(8u, 8u, 5u);
	test::SZipSpec spec;
	spec.Entries = test::MakeKraEntries(std::span<const uint8>(png));
	// A 65535-byte comment holding an end record's signature, with a comment length that does not reach the end, near its end.
	spec.Comment.assign(65535u, uint8('c'));
	const uint8 fake[] = { 'P', 'K', 5, 6, 0, 0, 0, 0, 1, 0, 1, 0, 46, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	std::copy(std::begin(fake), std::end(fake), spec.Comment.begin() + (65535 - 100));
	const std::vector<uint8> zip = test::MakeZip(spec);
	ASSERT_EQ(GetZipTailBytes(zip.size()), ZipTailMaxBytes);
	SZipDirectory first;
	FString error;
	EXPECT_FALSE(ReadZipDirectory(std::span<const uint8>(zip).last(ZipTailMaxBytes), zip.size(), first, error));
	EXPECT_GT(first.TailBytesNeeded, ZipTailMaxBytes)
		<< "the real end record was found: its directory lies before the comment";
	const SZipDirectory directory = Directory(zip);
	ASSERT_EQ(directory.Entries.size(), spec.Entries.size());
	uint32 count = 0u;
	EXPECT_NE(FindKritaMergedImage(directory, count), nullptr);
}

TEST(ZipReadTest, ADirectoryBeforeTheTailAsksForTheLongerTailItNeeds)
{
	const std::vector<uint8> png = Png(8u, 8u, 6u);
	test::SZipSpec spec;
	spec.Entries = test::MakeKraEntries(std::span<const uint8>(png));
	for (uint32 i = 0u; i < 1500u; ++i)
	{
		// Many layers' entries: a central directory of about 100 KiB.
		spec.Entries.push_back(Entry(
			FString::Format("Unnamed/layers/layer{}.defaultpixel-with-a-long-name", i).CStr(), { uint8(i) },
			test::EZipEncoding::Stored));
	}
	const std::vector<uint8> zip = test::MakeZip(spec);
	const std::span<const uint8> all(zip);
	SZipDirectory directory;
	FString error;
	EXPECT_FALSE(
		ReadZipDirectory(all.last(static_cast<size_t>(GetZipTailBytes(zip.size()))), zip.size(), directory, error));
	ASSERT_GT(directory.TailBytesNeeded, GetZipTailBytes(zip.size())) << error.CStr();
	ASSERT_LE(directory.TailBytesNeeded, zip.size());
	EXPECT_TRUE(
		ReadZipDirectory(all.last(static_cast<size_t>(directory.TailBytesNeeded)), zip.size(), directory, error))
		<< error.CStr();
	EXPECT_EQ(directory.Entries.size(), spec.Entries.size());
	EXPECT_EQ(directory.TailBytesNeeded, 0u);
}

TEST(ZipReadTest, AWrappingZip64ExtraATruncatedDirectoryAndABadCrcAreDamaged)
{
	const std::vector<uint8> png = Png(8u, 8u, 7u);
	SZipDirectory directory;
	FString error;
	{
		// Offset + size wraps 2^64: refused while the directory is read, never a read.
		test::SZipSpec spec;
		spec.Entries.push_back(Entry("mergedimage.png", png, test::EZipEncoding::Stored));
		spec.Entries[0].bCentralZip64 = true;
		spec.Entries[0].Zip64CompressedSize = 0xFFFFFFFFFFFFFF00ull;
		spec.Entries[0].Zip64Offset = 0x200u;
		const std::vector<uint8> zip = test::MakeZip(spec);
		EXPECT_FALSE(ReadZipDirectory(zip, zip.size(), directory, error));
		EXPECT_TRUE(error.Contains("passes the file's end")) << error.CStr();
		EXPECT_TRUE(directory.Entries.empty());
		EXPECT_EQ(directory.TailBytesNeeded, 0u);
	}
	{
		// The end record counts one more entry than the directory holds.
		test::SZipSpec spec;
		spec.Entries = test::MakeKraEntries(std::span<const uint8>(png));
		std::vector<uint8> zip = test::MakeZip(spec);
		const size_t end = zip.size() - 22u;
		zip[end + 8u] = static_cast<uint8>(zip[end + 8u] + 1u);
		zip[end + 10u] = static_cast<uint8>(zip[end + 10u] + 1u);
		EXPECT_FALSE(ReadZipDirectory(zip, zip.size(), directory, error));
		EXPECT_TRUE(error.Contains("cut short")) << error.CStr();
	}
	{
		test::SZipSpec spec;
		spec.Entries.push_back(Entry("mergedimage.png", png, test::EZipEncoding::StoredBlocks));
		spec.Entries[0].CentralCrc = hash::Crc32(png) ^ 1u;
		const std::vector<uint8> zip = test::MakeZip(spec);
		const SZipDirectory read = Directory(zip);
		std::vector<uint8> out;
		EXPECT_EQ(ExtractZipEntry(zip, read.Entries[0], out, error), EZipRead::Damaged);
		EXPECT_TRUE(error.Contains("CRC-32")) << error.CStr();
		EXPECT_TRUE(out.empty());
	}
	{
		// Not a zip at all, and a file cut before its end record.
		const std::vector<uint8> notZip(100u, uint8('x'));
		EXPECT_FALSE(ReadZipDirectory(notZip, notZip.size(), directory, error));
		EXPECT_TRUE(error.Contains("no zip end record")) << error.CStr();
		test::SZipSpec spec;
		spec.Entries = test::MakeKraEntries(std::span<const uint8>(png));
		const std::vector<uint8> zip = test::MakeZip(spec);
		const std::span<const uint8> cut = std::span<const uint8>(zip).first(zip.size() - 10u);
		EXPECT_FALSE(ReadZipDirectory(cut, cut.size(), directory, error));
	}
}

// The end record's count must account for the whole directory: two root mergedimage.png counted as one would hide the
// second (a reader walking the directory by its size sees both), so the archive is damaged; a digital signature record that
// ends the directory is the one structure allowed after the counted records.
TEST(ZipReadTest, ADirectoryHoldingRecordsItsEndRecordDoesNotCountIsDamaged)
{
	const std::vector<uint8> png = Png(8u, 8u, 15u);
	test::SZipSpec spec;
	spec.Entries = test::MakeKraEntries(std::span<const uint8>(png));
	spec.Entries.push_back(spec.Entries[4]);   // a second mergedimage.png, last
	const std::vector<uint8> zip = test::MakeZip(spec);
	ASSERT_EQ(Directory(zip).Entries.size(), spec.Entries.size());
	const size_t end = zip.size() - 22u;

	std::vector<uint8> undercounted = zip;
	undercounted[end + 8u] = static_cast<uint8>(spec.Entries.size() - 1u);
	undercounted[end + 10u] = static_cast<uint8>(spec.Entries.size() - 1u);
	SZipDirectory directory;
	FString error;
	EXPECT_FALSE(ReadZipDirectory(undercounted, undercounted.size(), directory, error));
	EXPECT_TRUE(error.Contains(FString::Format("past the {} records its end record counts", spec.Entries.size() - 1u)))
		<< error.CStr();
	EXPECT_TRUE(directory.Entries.empty());

	// A digital signature record (8 bytes, 2 of data) inserted before the end record, whose directory size counts it.
	std::vector<uint8> signedZip = zip;
	const uint8 signature[] = { 0x50u, 0x4Bu, 0x05u, 0x05u, 0x02u, 0x00u, 0xABu, 0xCDu };
	signedZip.insert(signedZip.begin() + static_cast<ptrdiff_t>(end), std::begin(signature), std::end(signature));
	const size_t sizeField = end + sizeof(signature) + 12u;
	const uint32 size = signedZip[sizeField] | (signedZip[sizeField + 1u] << 8u) | (signedZip[sizeField + 2u] << 16u)
		| (static_cast<uint32>(signedZip[sizeField + 3u]) << 24u);
	const uint32 signedSize = size + static_cast<uint32>(sizeof(signature));
	for (uint32 i = 0u; i < 4u; ++i)
	{
		signedZip[sizeField + i] = static_cast<uint8>(signedSize >> (8u * i));
	}
	EXPECT_TRUE(ReadZipDirectory(signedZip, signedZip.size(), directory, error)) << error.CStr();
	EXPECT_EQ(directory.Entries.size(), spec.Entries.size());
	// A signature record whose size leaves bytes after it does not end the directory.
	signedZip[end + 4u] = 0x00u;
	EXPECT_FALSE(ReadZipDirectory(signedZip, signedZip.size(), directory, error));
	EXPECT_TRUE(error.Contains("past the")) << error.CStr();
}

// A damaged end record must not make the importer read the file: a directory (or a ZIP64 end record) further from the end
// than ZipDirectoryMaxBytes and the tail is refused, never asked for.
TEST(ZipReadTest, AnEndRecordThatPointsFarBackIsRefusedNotAskedFor)
{
	test::SZipSpec spec;
	spec.Entries.push_back(Entry(
		"big.bin", std::vector<uint8>(static_cast<size_t>(ZipDirectoryMaxBytes + 2u * ZipTailMaxBytes), uint8(0)),
		test::EZipEncoding::Stored));
	std::vector<uint8> zip = test::MakeZip(spec);
	// The end record's directory offset moved to the file's start, where the local header is.
	const size_t end = zip.size() - 22u;
	zip[end + 16u] = zip[end + 17u] = zip[end + 18u] = zip[end + 19u] = 0u;
	SZipDirectory directory;
	FString error;
	EXPECT_FALSE(ReadZipDirectory(std::span<const uint8>(zip).last(ZipTailMaxBytes), zip.size(), directory, error));
	EXPECT_EQ(directory.TailBytesNeeded, 0u) << "refused, not asked for";
	EXPECT_TRUE(error.Contains("FRT reads at most")) << error.CStr();
}

// Decision 5: the cap is checked before any allocation, and so are encryption and the method.
TEST(ZipReadTest, AnEntryClaiming2GiBIsRefusedBeforeAnyAllocationAndEncryptionAndMethod12AreUnsupported)
{
	const std::vector<uint8> png = Png(8u, 8u, 8u);
	test::SZipSpec spec;
	spec.Entries.push_back(Entry("huge.png", png, test::EZipEncoding::StoredBlocks));
	spec.Entries[0].CentralUncompressedSize = 2ull * 1024u * 1024u * 1024u;
	spec.Entries.push_back(Entry("secret.png", png, test::EZipEncoding::StoredBlocks));
	spec.Entries[1].ExtraFlags = 0x0001u;
	spec.Entries.push_back(Entry("bzip2.png", png, test::EZipEncoding::Stored));
	spec.Entries[2].Method = uint16 { 12u };
	spec.Entries.push_back(Entry("mergedimage.png", png, test::EZipEncoding::Stored));
	spec.Entries.push_back(Entry("mergedimage.png", png, test::EZipEncoding::StoredBlocks));
	const std::vector<uint8> zip = test::MakeZip(spec);
	const SZipDirectory directory = Directory(zip);
	ASSERT_EQ(directory.Entries.size(), 5u);

	FString error;
	std::vector<uint8> out;
	EXPECT_EQ(ExtractZipEntry(zip, directory.Entries[0], out, error), EZipRead::TooLarge);
	EXPECT_EQ(out.capacity(), 0u) << "refused before Out grew";
	EXPECT_TRUE(error.Contains("at most 1024 MiB")) << error.CStr();
	EXPECT_EQ(ExtractZipEntry(zip, directory.Entries[1], out, error), EZipRead::Unsupported);
	EXPECT_TRUE(error.Contains("encrypted")) << error.CStr();
	EXPECT_EQ(
		DecodeZipEntryPrefix(DataOf(zip, directory.Entries[1]), directory.Entries[1], out, error),
		EZipRead::Unsupported);
	EXPECT_EQ(ExtractZipEntry(zip, directory.Entries[2], out, error), EZipRead::Unsupported);
	EXPECT_TRUE(error.Contains("method 12 (bzip2)")) << error.CStr();
	EXPECT_EQ(out.capacity(), 0u);
	uint32 count = 0u;
	EXPECT_EQ(FindKritaMergedImage(directory, count), &directory.Entries[3]);
	EXPECT_EQ(count, 2u) << "two root mergedimage.png: the importer's damaged archive";
}

// Deflate gives at most ZipDeflateMaxRatio bytes a byte: an entry whose central directory claims more than its data can
// inflate to is damaged before anything is allocated - the extraction (Out's capacity stays 0, where it was 1 GiB of zeros)
// and the bounded prefix alike, so Analyze refuses what the Translate would - while a long run of 258-byte copies, fixed
// codes' best ratio, extracts, and a claim of exactly the bound is inflated and found short.
TEST(ZipReadTest, ADeflatedEntryClaimingMoreThanItsDataCanInflateToIsDamagedBeforeAnyAllocation)
{
	// A PNG's signature, then 600 copies of its last byte 258 at a time: about 984 bytes of data for 154 808 bytes, past the
	// bounded inflate's buffer, so the prefix alone would stop at its limit with a full 64 KiB.
	static constexpr uint8 Signature[] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	std::vector<test::SDeflateToken> tokens;
	std::vector<uint8> bytes(std::begin(Signature), std::end(Signature));
	for (const uint8 byte : Signature)
	{
		tokens.push_back({ byte, 0u, 0u });
	}
	for (uint32 i = 0u; i < 600u; ++i)
	{
		tokens.push_back({ 0u, 258u, 1u });
		bytes.insert(bytes.end(), 258u, bytes.back());
	}
	const std::vector<uint8> stream = test::DeflateFixedBlock(tokens, true);
	ASSERT_LT(stream.size(), 1000u);
	ASSERT_GT(bytes.size(), size_t { ZipPrefixOutputBytes + ZipStoredBlockMaxBytes });

	std::vector<uint8> out;
	FString error;
	// The whole stream, at the size it inflates to: extracted.
	test::SZipSpec spec;
	spec.Entries.push_back(Entry("mergedimage.png", bytes, test::EZipEncoding::FixedHuffman));
	spec.Entries[0].RawData = stream;
	const std::vector<uint8> zip = test::MakeZip(spec);
	const SZipDirectory directory = Directory(zip);
	ASSERT_EQ(directory.Entries.size(), 1u);
	EXPECT_EQ(Extract(zip, directory.Entries[0]), bytes);

	const struct
	{
		uint64 Claim;
		bool bRefused;   // before any allocation
	} claims[] = {
		{ ZipEntryMaxBytes, true },
		{ (stream.size() + 1u) * ZipDeflateMaxRatio + 1u, true },
		{ (stream.size() + 1u) * ZipDeflateMaxRatio, false },   // the bound itself: inflated, and found short
	};
	for (const auto& claim : claims)
	{
		SCOPED_TRACE(claim.Claim);
		SZipEntry claimed = directory.Entries[0];
		claimed.UncompressedSize = claim.Claim;
		out = std::vector<uint8> {};
		EXPECT_EQ(ExtractZipEntry(zip, claimed, out, error), EZipRead::Damaged);
		EXPECT_TRUE(out.empty());
		if (claim.bRefused)
		{
			EXPECT_EQ(out.capacity(), 0u) << "refused before Out grew";
			EXPECT_TRUE(error.Contains("the central directory's sizes are damaged")) << error.CStr();
		}
		else
		{
			EXPECT_TRUE(error.Contains(FString::Format("inflates to {} bytes", bytes.size()))) << error.CStr();
		}
		std::vector<uint8> prefix;
		const EZipRead read = DecodeZipEntryPrefix(DataOf(zip, directory.Entries[0]), claimed, prefix, error);
		if (claim.bRefused)
		{
			EXPECT_EQ(read, EZipRead::Damaged) << "Analyze refuses what the extraction would";
			EXPECT_TRUE(prefix.empty());
			EXPECT_TRUE(error.Contains("the central directory's sizes are damaged")) << error.CStr();
		}
		else
		{
			EXPECT_EQ(read, EZipRead::Ok) << error.CStr();   // the buffer's limit: the bound admits it
		}
	}
}

// The bounded prefix refuses everything the extraction refuses from the central directory alone, through one check (M9c's
// cross-piece fix formats-1), so Analyze refuses what every Translate would: a stored entry whose two sizes differ is Damaged
// (its prefix was the data's 1000 bytes, not the 64 KiB promised), and an entry past the cap - 1 GiB + 1 claimed from more
// deflated data than the ratio check needs, or stored, or a compressed size past INT_MAX - is TooLarge, each before Out
// grows. The oversized entries are directories made here over small data: nothing near 1 GiB is allocated. (Seen failing at
// 290572ee: the prefix of the first three was Ok - the stored one's 1000 bytes - and of the last Undecided, which sends
// Analyze to read the entry whole.)
TEST(ZipReadTest, ThePrefixRefusesWhatTheExtractionRefusesFromTheDirectoryAlone)
{
	const std::vector<uint8> png = Png(256u, 200u, 10u);   // past the bounded inflate's buffer: its limit ends a prefix
	ASSERT_GT(png.size(), size_t { ZipPrefixOutputBytes + ZipStoredBlockMaxBytes });
	FString error;

	// A stored entry whose directory says 100000 bytes from its 1000 bytes of data.
	{
		test::SZipSpec spec;
		spec.Entries.push_back(
			Entry("mergedimage.png", std::vector<uint8>(png.begin(), png.begin() + 1000), test::EZipEncoding::Stored));
		spec.Entries[0].CentralUncompressedSize = 100000u;
		const std::vector<uint8> zip = test::MakeZip(spec);
		const SZipDirectory directory = Directory(zip);
		ASSERT_EQ(directory.Entries.size(), 1u);
		std::vector<uint8> out;
		EXPECT_EQ(ExtractZipEntry(zip, directory.Entries[0], out, error), EZipRead::Damaged);
		EXPECT_EQ(out.capacity(), 0u);
		std::vector<uint8> prefix;
		EXPECT_EQ(
			DecodeZipEntryPrefix(DataOf(zip, directory.Entries[0]), directory.Entries[0], prefix, error),
			EZipRead::Damaged)
			<< "the extraction's refusal: " << error.CStr();
		EXPECT_TRUE(prefix.empty());
		EXPECT_TRUE(error.Contains("stored entry 'mergedimage.png' is 1000 bytes compressed and 100000 uncompressed"))
			<< error.CStr();
	}

	// Past the cap, from the directory alone: Data is a whole deflate stream of the PNG, which the prefix of an entry within the
	// cap reads to its buffer's limit.
	const std::vector<uint8> stream = test::Deflate(png, test::EZipEncoding::StoredBlocks);
	SZipEntry within;
	within.Name = FString("mergedimage.png");
	within.NameBytes = within.Name.Len();
	within.Method = 8u;
	within.CompressedSize = 1100000u;   // (1 GiB + 1) / ZipDeflateMaxRatio is 1040403: the ratio admits 1 GiB + 1
	within.UncompressedSize = ZipEntryMaxBytes;
	{
		std::vector<uint8> prefix;
		ASSERT_EQ(DecodeZipEntryPrefix(stream, within, prefix, error), EZipRead::Ok) << "at the cap: " << error.CStr();
		ASSERT_EQ(prefix.size(), size_t { ZipPrefixOutputBytes });
	}
	const struct
	{
		const char* What;
		uint16 Method;
		uint64 Compressed;
		uint64 Uncompressed;
	} past[] = {
		{ "deflated, 1 GiB + 1", 8u, within.CompressedSize, ZipEntryMaxBytes + 1u },
		{ "stored, 1 GiB + 1 (the cap before the sizes)", 0u, 1000u, ZipEntryMaxBytes + 1u },
		{ "compressed past INT_MAX", 8u, uint64 { INT_MAX } + 1u, 100u },
	};
	for (const auto& c : past)
	{
		SCOPED_TRACE(c.What);
		SZipEntry entry = within;
		entry.Method = c.Method;
		entry.CompressedSize = c.Compressed;
		entry.UncompressedSize = c.Uncompressed;
		std::vector<uint8> out;
		EXPECT_EQ(ExtractZipEntry({}, entry, out, error), EZipRead::TooLarge) << error.CStr();
		EXPECT_EQ(out.capacity(), 0u);
		std::vector<uint8> prefix;
		EXPECT_EQ(DecodeZipEntryPrefix(stream, entry, prefix, error), EZipRead::TooLarge)
			<< "the extraction's refusal: " << error.CStr();
		EXPECT_EQ(prefix.capacity(), 0u) << "refused before Out grew";
		EXPECT_TRUE(error.Contains("FRT extracts at most 1024 MiB")) << error.CStr();
	}
}

// The directory check itself (CheckZipEntryExtractable), which Analyze's whole-entry read asks before it reads an entry's
// data (KritaImporter.cpp, the cross-piece review's formats-1): its answer is the extraction's for every entry the extraction
// refuses from the directory alone, and for one it admits - a compressed size past 1 GiB within INT_MAX, as an incompressible
// entry at the cap has in deflate's stored blocks (5 bytes more each 65535: 1 GiB and 81925 bytes), which the extraction
// refuses only for its missing data, never as too large. The entries are directories made here: nothing near 1 GiB is
// allocated. (Seen failing with the check's cap at 1 GiB for both sizes, as Analyze's whole-entry read had its own: TooLarge
// for the entry the extraction admits.)
TEST(ZipReadTest, TheDirectoryCheckIsTheExtractionsAndAdmitsACompressedSizePastOneGiB)
{
	SZipEntry atCap;
	atCap.Name = FString("mergedimage.png");
	atCap.NameBytes = atCap.Name.Len();
	atCap.Method = 8u;
	atCap.UncompressedSize = ZipEntryMaxBytes;
	atCap.CompressedSize = ZipEntryMaxBytes + 81925u;
	FString error;
	EXPECT_EQ(CheckZipEntryExtractable(atCap, error), EZipRead::Ok) << error.CStr();
	{
		std::vector<uint8> out;
		EXPECT_EQ(ExtractZipEntry({}, atCap, out, error), EZipRead::Damaged)
			<< "its data is missing, and nothing else: " << error.CStr();
		EXPECT_FALSE(error.Contains("FRT extracts at most")) << error.CStr();
	}

	const struct
	{
		const char* What;
		uint16 Method;
		uint16 Flags;
		uint64 Compressed;
		uint64 Uncompressed;
		EZipRead Expected;
	} refused[] = {
		{ "deflated, 1 GiB + 1", 8u, 0u, 1100000u, ZipEntryMaxBytes + 1u, EZipRead::TooLarge },
		{ "compressed past INT_MAX", 8u, 0u, uint64 { INT_MAX } + 1u, ZipEntryMaxBytes, EZipRead::TooLarge },
		{ "deflated, more than the ratio admits", 8u, 0u, 1000u, ZipEntryMaxBytes, EZipRead::Damaged },
		{ "stored, two sizes", 0u, 0u, 1000u, 100000u, EZipRead::Damaged },
		{ "encrypted", 8u, 0x0001u, 1000u, 1000u, EZipRead::Unsupported },
		{ "method 12", 12u, 0u, 1000u, 1000u, EZipRead::Unsupported },
	};
	for (const auto& c : refused)
	{
		SCOPED_TRACE(c.What);
		SZipEntry entry = atCap;
		entry.Method = c.Method;
		entry.Flags = c.Flags;
		entry.CompressedSize = c.Compressed;
		entry.UncompressedSize = c.Uncompressed;
		FString checked;
		EXPECT_EQ(CheckZipEntryExtractable(entry, checked), c.Expected) << checked.CStr();
		std::vector<uint8> out;
		FString extracted;
		EXPECT_EQ(ExtractZipEntry({}, entry, out, extracted), c.Expected) << extracted.CStr();
		EXPECT_EQ(checked, extracted) << "the extraction's own words";
	}
}

// Decision 7: the first decoded bytes are the full extraction's first bytes however the entry is stored - stored; stored blocks
// (each copied whole or not at all, so the buffer's end can fall a whole block short of it); one Huffman block; a Huffman block
// then stored blocks, the first crossing 96 KiB of data; any of them after an empty stored block (a sync flush) - from the
// whole data and from the data cut at ZipPrefixInputBytes alike, so GetImageInfo reads the same header from each.
TEST(ZipReadTest, TheBoundedPrefixIsTheExtractionsFirstBytesWhateverTheBlocks)
{
	const std::vector<uint8> big = Png(320u, 256u, 9u);   // about 320 KiB, incompressible: past ZipPrefixInputBytes
	ASSERT_GT(big.size(), size_t { ZipPrefixInputBytes });
	const std::vector<uint8> little = Png(30u, 20u, 10u);
	const struct
	{
		test::EZipEncoding Encoding;
		uint32 EmptyBlocks;
	} shapes[] = {
		{ test::EZipEncoding::Stored, 0u },
		{ test::EZipEncoding::StoredBlocks, 0u },
		{ test::EZipEncoding::FixedHuffman, 0u },
		{ test::EZipEncoding::HuffmanThenStored, 0u },
		{ test::EZipEncoding::StoredBlocks, 1u },
		{ test::EZipEncoding::FixedHuffman, 1u },
		{ test::EZipEncoding::HuffmanThenStored, 3u },
	};
	for (const std::vector<uint8>* png : { &big, &little })
	{
		for (const auto& shape : shapes)
		{
			SCOPED_TRACE(
				::testing::Message() << png->size() << " bytes, encoding " << static_cast<int>(shape.Encoding)
					<< " after " << shape.EmptyBlocks << " empty blocks");
			test::SZipSpec spec;
			spec.Entries = test::MakeKraEntries(std::span<const uint8>(*png), shape.Encoding);
			spec.Entries[4].LeadingEmptyBlocks = shape.EmptyBlocks;
			const std::vector<uint8> zip = test::MakeZip(spec);
			const SZipDirectory directory = Directory(zip);
			uint32 count = 0u;
			const SZipEntry* merged = FindKritaMergedImage(directory, count);
			ASSERT_NE(merged, nullptr);
			const std::vector<uint8> whole = Extract(zip, *merged);
			ASSERT_EQ(whole, *png);
			const std::span<const uint8> data = DataOf(zip, *merged);
			std::vector<std::span<const uint8>> inputs = { data };
			if (data.size() > ZipPrefixInputBytes)
			{
				inputs.push_back(data.first(ZipPrefixInputBytes));   // what the importer reads
			}
			for (const std::span<const uint8> input : inputs)
			{
				std::vector<uint8> prefix;
				FString error;
				ASSERT_EQ(DecodeZipEntryPrefix(input, *merged, prefix, error), EZipRead::Ok) << error.CStr();
				EXPECT_EQ(prefix.size(), (std::min)(whole.size(), size_t { ZipPrefixOutputBytes }));
				EXPECT_TRUE(std::equal(prefix.begin(), prefix.end(), whole.begin()))
					<< "the prefix is the extraction's first bytes";
				const std::optional<importers::SImageInfo> fromPrefix = importers::GetImageInfo(prefix);
				const std::optional<importers::SImageInfo> fromWhole = importers::GetImageInfo(whole);
				ASSERT_TRUE(fromPrefix.has_value() && fromWhole.has_value());
				EXPECT_EQ(fromPrefix->Width, fromWhole->Width);
				EXPECT_EQ(fromPrefix->Height, fromWhole->Height);
				EXPECT_EQ(fromPrefix->Channels, fromWhole->Channels);
			}
		}
	}
}

// A stream that fails within data cut short of the entry's end may be whole and fine past the cut - a stored block across it,
// or more data before the first 64 KiB than the bound allows (here 60000 empty stored blocks) - so the prefix is Undecided,
// and the extraction decides (the importer reads the entry whole); a stream that fails within its whole data is Damaged.
TEST(ZipReadTest, AStreamThatFailsWithinCutDataIsUndecidedAndTheExtractionDecides)
{
	const std::vector<uint8> png = Png(320u, 256u, 14u);
	const auto entryOf = [&] (test::EZipEncoding Encoding, uint32 EmptyBlocks)
	{
		test::SZipSpec spec;
		spec.Entries.push_back(Entry("mergedimage.png", png, Encoding));
		spec.Entries[0].LeadingEmptyBlocks = EmptyBlocks;
		return test::MakeZip(spec);
	};
	const struct
	{
		const char* Name;
		std::vector<uint8> Zip;
		size_t Cut;
		bool bBoundDecides;   // whether the data the importer reads (ZipPrefixInputBytes) holds the first 64 KiB
	} cases[] = {
		{ "a stored block across the cut", entryOf(test::EZipEncoding::HuffmanThenStored, 0u), 100000u, true },
		{
			"60000 empty blocks first",
			entryOf(test::EZipEncoding::StoredBlocks, 60000u),
			size_t { ZipPrefixInputBytes },
			false
		},
	};
	for (const auto& c : cases)
	{
		SCOPED_TRACE(c.Name);
		const SZipDirectory directory = Directory(c.Zip);
		ASSERT_EQ(directory.Entries.size(), 1u);
		const SZipEntry& entry = directory.Entries[0];
		const std::span<const uint8> data = DataOf(c.Zip, entry);
		ASSERT_GT(data.size(), c.Cut);
		std::vector<uint8> prefix;
		FString error;
		EXPECT_EQ(DecodeZipEntryPrefix(data.first(c.Cut), entry, prefix, error), EZipRead::Undecided);
		EXPECT_TRUE(prefix.empty());
		EXPECT_TRUE(error.Contains("its whole data decides")) << error.CStr();
		EXPECT_EQ(Extract(c.Zip, entry), png);
		const EZipRead bounded = DecodeZipEntryPrefix(
			data.first((std::min)(data.size(), size_t { ZipPrefixInputBytes })), entry, prefix, error);
		if (c.bBoundDecides)
		{
			ASSERT_EQ(bounded, EZipRead::Ok) << error.CStr();
			EXPECT_TRUE(prefix.size() == ZipPrefixOutputBytes && std::equal(prefix.begin(), prefix.end(), png.begin()));
		}
		else
		{
			EXPECT_EQ(bounded, EZipRead::Undecided) << error.CStr();
		}
	}
	// The whole data of a stream that fails: damaged, not undecided.
	std::vector<uint8> zip = entryOf(test::EZipEncoding::HuffmanThenStored, 0u);
	const SZipDirectory directory = Directory(zip);
	const std::span<const uint8> data = DataOf(zip, directory.Entries[0]);
	std::vector<uint8> broken(data.begin(), data.end());
	broken.resize(60000u);
	SZipEntry cut = directory.Entries[0];
	cut.CompressedSize = broken.size();   // the directory says the stream ends there
	std::vector<uint8> prefix;
	FString error;
	EXPECT_EQ(DecodeZipEntryPrefix(broken, cut, prefix, error), EZipRead::Damaged) << error.CStr();
}

// A valid stream the bound cuts one byte into its final block - empty stored blocks, a stored block of a PNG's first bytes,
// then a final fixed-Huffman block whose first byte holds its header and the first five bits of a copy's code, all zero -
// ends within the bounded data, at the stored bytes: stb's zero padding past the cut reads as the block's end. That is no
// damage: the prefix is Undecided, and the extraction gives the PNG.
TEST(ZipReadTest, AStreamThatEndsWithinCutDataIsUndecidedNotDamaged)
{
	// One colour: the IDAT's stored data repeats bytes, so the final block can start with a copy of 3 bytes from 1 back.
	const std::vector<uint8> png = test::MakePng(20u, 10u, std::vector<uint8>(20u * 10u * 4u, uint8(0x37)));
	constexpr size_t BlockBytes = 5u;   // an empty stored block, and a stored block's header
	size_t split = 0u;
	for (size_t at = 48u; at + 3u < png.size() && split == 0u; ++at)
	{
		const bool bRun = png[at - 1u] == png[at] && png[at] == png[at + 1u] && png[at + 1u] == png[at + 2u];
		if (bRun && (ZipPrefixInputBytes - 1u - BlockBytes - at) % BlockBytes == 0u)
		{
			split = at;
		}
	}
	ASSERT_GT(split, 0u);
	std::vector<uint8> stream;
	for (size_t i = 0u; i < (ZipPrefixInputBytes - 1u - BlockBytes - split) / BlockBytes; ++i)
	{
		stream.insert(stream.end(), { 0x00u, 0x00u, 0x00u, 0xFFu, 0xFFu });
	}
	stream.insert(stream.end(), { 0x00u, uint8(split), uint8(split >> 8u), uint8(~split), uint8(~split >> 8u) });
	stream.insert(stream.end(), png.begin(), png.begin() + static_cast<ptrdiff_t>(split));
	ASSERT_EQ(stream.size(), ZipPrefixInputBytes - 1u);
	std::vector<test::SDeflateToken> tokens = { { 0u, 3u, 1u } };
	for (size_t at = split + 3u; at < png.size(); ++at)
	{
		tokens.push_back({ png[at], 0u, 0u });
	}
	const std::vector<uint8> last = test::DeflateFixedBlock(tokens, true);
	ASSERT_EQ(last[0], 0x03u) << "the final block's header, then five zero bits of the copy's code";
	stream.insert(stream.end(), last.begin(), last.end());

	test::SZipSpec spec;
	spec.Entries.push_back(Entry("mergedimage.png", png, test::EZipEncoding::FixedHuffman));
	spec.Entries[0].RawData = stream;
	const std::vector<uint8> zip = test::MakeZip(spec);
	const SZipDirectory directory = Directory(zip);
	ASSERT_EQ(directory.Entries.size(), 1u);
	const SZipEntry& entry = directory.Entries[0];
	EXPECT_EQ(Extract(zip, entry), png) << "a valid stream";
	const std::span<const uint8> data = DataOf(zip, entry);
	ASSERT_GT(data.size(), size_t { ZipPrefixInputBytes });
	std::vector<uint8> prefix;
	FString error;
	EXPECT_EQ(DecodeZipEntryPrefix(data.first(ZipPrefixInputBytes), entry, prefix, error), EZipRead::Undecided)
		<< error.CStr();
	EXPECT_TRUE(prefix.empty());
	EXPECT_TRUE(error.Contains(FString::Format("ends after {} bytes", split))) << error.CStr();
	EXPECT_TRUE(error.Contains("its whole data decides")) << error.CStr();
}

TEST(ZipReadTest, AStreamCorruptedBeforeTheBoundedInflateFillsFailsThePrefixOrTheExtraction)
{
	const std::vector<uint8> png = Png(256u, 200u, 11u);
	const std::vector<uint8> zip = test::MakeKra(png, test::EZipEncoding::FixedHuffman);
	const SZipDirectory directory = Directory(zip);
	uint32 count = 0u;
	const SZipEntry* merged = FindKritaMergedImage(directory, count);
	ASSERT_NE(merged, nullptr);
	const std::span<const uint8> data = DataOf(zip, *merged);
	uint32 analyzeCaught = 0u;
	for (const size_t at : { size_t { 3u }, size_t { 9u }, size_t { 40u }, size_t { 5000u }, size_t { 60000u } })
	{
		SCOPED_TRACE(at);
		std::vector<uint8> broken = zip;
		broken[static_cast<size_t>(data.data() - zip.data()) + at] ^= 0x5Au;
		const std::span<const uint8> brokenData = DataOf(broken, *merged);
		std::vector<uint8> prefix;
		FString error;
		const EZipRead read = DecodeZipEntryPrefix(
			brokenData.first((std::min)(brokenData.size(), size_t { ZipPrefixInputBytes })), *merged, prefix, error);
		// Analyze fails when the prefix does not inflate or holds no PNG header; else it reads one, and the Translate fails.
		const std::optional<importers::SImageInfo> header =
			read == EZipRead::Ok ? importers::GetImageInfo(prefix) : std::nullopt;
		analyzeCaught += header.has_value() ? 0u : 1u;
		EXPECT_FALSE(
			read == EZipRead::Ok && prefix.size() == ZipPrefixOutputBytes
			&& std::equal(prefix.begin(), prefix.end(), png.begin()))
			<< "the corruption lies before the prefix's end";
		std::vector<uint8> out;
		EXPECT_EQ(ExtractZipEntry(broken, *merged, out, error), EZipRead::Damaged)
			<< "the extraction's inflate or CRC-32 catches it";
		EXPECT_TRUE(out.empty());
	}
	EXPECT_GT(analyzeCaught, 0u) << "a corruption of the PNG's signature or IHDR fails Analyze already";
}

// stb names no failure for a block of the reserved type 3 after the first, and its failure reason is per thread: the
// "output buffer limit" an earlier bounded inflate left on this thread must not make such a stream a complete prefix.
TEST(ZipReadTest, AReservedBlockTypeAfterTheFirstBlockIsDamagedWhateverAnEarlierCallLeft)
{
	// An earlier entry's bounded inflate on this thread stops at the buffer's end ("output buffer limit").
	const std::vector<uint8> big = Png(256u, 200u, 13u);
	const std::vector<uint8> zip = test::MakeKra(big, test::EZipEncoding::FixedHuffman);
	const SZipDirectory directory = Directory(zip);
	uint32 count = 0u;
	const SZipEntry* merged = FindKritaMergedImage(directory, count);
	ASSERT_NE(merged, nullptr);
	std::vector<uint8> prefix;
	FString error;
	ASSERT_EQ(DecodeZipEntryPrefix(DataOf(zip, *merged), *merged, prefix, error), EZipRead::Ok) << error.CStr();
	ASSERT_EQ(prefix.size(), ZipPrefixOutputBytes);

	// A fixed-Huffman block (not final) of one literal 'A', then a final block of the reserved type 3: bits 0, 10 (fixed),
	// 0x71's eight, seven zeros (end of block), 1, 11. Zero bytes after it, never read, make the data long enough to claim
	// 1 MiB (ZipDeflateMaxRatio), so the reserved block, not the size, is what fails.
	std::vector<uint8> stream = { 0x72u, 0x04u, 0x1Cu };
	stream.resize(1100u, 0u);
	SZipEntry entry;
	entry.Name = FString("mergedimage.png");
	entry.NameBytes = 15u;
	entry.Method = 8u;
	entry.CompressedSize = stream.size();
	entry.UncompressedSize = 1024u * 1024u;   // more than the bounded inflate's buffer: its limit would mean a complete prefix
	EXPECT_EQ(DecodeZipEntryPrefix(stream, entry, prefix, error), EZipRead::Damaged);
	EXPECT_TRUE(prefix.empty());
	EXPECT_FALSE(error.Contains("output buffer limit")) << error.CStr();
	EXPECT_TRUE(error.Contains("does not inflate")) << error.CStr();
}

// Decision 54's sweep: every prefix length and every single-byte flip of one small `.kra` gives a defined result.
TEST(ZipReadTest, EveryPrefixAndEverySingleByteFlipOfASmallKraGivesADefinedResult)
{
	const std::vector<uint8> png = Png(6u, 5u, 12u);
	const std::vector<uint8> kra = test::MakeKra(png, test::EZipEncoding::FixedHuffman);
	// What a reader does with File: the directory from its tail, then each entry's prefix and extraction. An extraction that
	// succeeds is exactly what was written (the CRC); every other answer is a refusal.
	const auto read = [&] (std::span<const uint8> File)
	{
		SZipDirectory directory;
		FString error;
		if (!ReadZipDirectory(
			File.last(static_cast<size_t>(GetZipTailBytes(File.size()))), File.size(), directory, error))
		{
			return 0u;
		}
		uint32 extracted = 0u;
		for (const SZipEntry& entry : directory.Entries)
		{
			std::vector<uint8> out;
			uint64 dataOffset = 0u;
			if (ReadZipLocalHeader(
					File.subspan(static_cast<size_t>(entry.LocalHeaderOffset)), entry, File.size(), dataOffset, error)
				== EZipRead::Ok)
			{
				(void)DecodeZipEntryPrefix(
					File.subspan(static_cast<size_t>(dataOffset), static_cast<size_t>(entry.CompressedSize)), entry,
					out, error);
			}
			if (ExtractZipEntry(File, entry, out, error) == EZipRead::Ok)
			{
				EXPECT_EQ(hash::Crc32(out), entry.Crc32);
				if (entry.Name == "mergedimage.png")
				{
					EXPECT_EQ(out, png) << "an extraction that succeeds is the bytes written";
				}
				++extracted;
			}
		}
		return extracted;
	};
	EXPECT_EQ(read(kra), test::MakeKraEntries(std::span<const uint8>(png)).size());
	for (size_t length = 0u; length < kra.size(); ++length)
	{
		(void)read(std::span<const uint8>(kra).first(length));
	}
	std::vector<uint8> flipped = kra;
	for (size_t at = 0u; at < kra.size(); ++at)
	{
		for (const uint8 mask : { uint8 { 0x01u }, uint8 { 0xFFu } })
		{
			flipped[at] = static_cast<uint8>(kra[at] ^ mask);
			(void)read(flipped);
			flipped[at] = kra[at];
		}
	}
}
