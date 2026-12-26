// The .blend header (Importers/BlenderHeader.h; M9c decision 28): Analyze reads the version, pointer size and byte order of
// each form Blender writes - the 12-byte header of 2.x to 4.x, the 17-byte header of 5.x, either inside a zstd frame - and
// recognises a gzip member without a version; anything else is "not a .blend file" with one of four reasons. Every prefix
// and every changed byte of a header gives one of those defined results, never a read past the bytes given (the sweep of
// the brief's "Fixtures"; std::span checks every index in Debug).
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <vector>

#include "Assets/Pipeline/Importers/BlenderHeader.h"
#include "Containers/String.h"
#include "Hash/Compression.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;


namespace
{
std::vector<uint8> Bytes (FStringView Text)
{
	return std::vector<uint8>(
		reinterpret_cast<const uint8*>(Text.GetData()), reinterpret_cast<const uint8*>(Text.GetData()) + Text.Len());
}

// Header followed by Length bytes of a block's worth of what a .blend holds after it (here: a counter's bytes).
std::vector<uint8> WithBody (FStringView Header, size_t Length)
{
	std::vector<uint8> bytes = Bytes(Header);
	for (size_t i = 0u; i < Length; ++i)
	{
		bytes.push_back(static_cast<uint8>((i * 131u) >> 3u));
	}
	return bytes;
}

// Data zstd cannot shrink (its blocks stay raw): a 64-bit LCG's high bytes.
std::vector<uint8> WithIncompressibleBody (FStringView Header, size_t Length)
{
	std::vector<uint8> bytes = Bytes(Header);
	uint64 state = 0x9E3779B97F4A7C15ull;
	for (size_t i = 0u; i < Length; ++i)
	{
		state = state * 6364136223846793005ull + 1442695040888963407ull;
		bytes.push_back(static_cast<uint8>(state >> 56u));
	}
	return bytes;
}

// The error a failed read reports; a value no read writes before the call, so a read that forgets it is seen.
constexpr EBlenderHeaderError Unset = static_cast<EBlenderHeaderError>(0xFFu);

std::optional<SBlenderHeader> Read (std::span<const uint8> Bytes, EBlenderHeaderError& OutError)
{
	OutError = Unset;
	return ReadBlenderHeader(Bytes, &OutError);
}

// The failure of Bytes, or Unset when it reads.
EBlenderHeaderError FailureOf (std::span<const uint8> Bytes)
{
	EBlenderHeaderError error = Unset;
	return Read(Bytes, error).has_value() ? Unset : error;
}

SBlenderHeader MakeHeader (
	EBlenderCompression Compression,
	uint8 Size,
	uint8 PointerSize,
	bool bBigEndian,
	uint8 Format,
	uint16 Version)
{
	SBlenderHeader header;
	header.Compression = Compression;
	header.HeaderSize = Size;
	header.PointerSize = PointerSize;
	header.bBigEndian = bBigEndian;
	header.FormatVersion = Format;
	header.Version = Version;
	return header;
}

/**
 * One of the defined results: a header of a known form with fields in their ranges (a gzip member with none), or one of the
 * four errors with its "not a .blend file" text. Empty when it is; else what is wrong.
 */
FString CheckDefined (const std::optional<SBlenderHeader>& Header, EBlenderHeaderError Error)
{
	if (!Header.has_value())
	{
		const bool bKnown = Error == EBlenderHeaderError::Truncated || Error == EBlenderHeaderError::NotBlend
			|| Error == EBlenderHeaderError::BadField || Error == EBlenderHeaderError::BadZstd;
		if (!bKnown)
		{
			return FString::Format("an undefined error {}", static_cast<uint32>(Error));
		}
		return DescribeBlenderHeaderError(Error).StartsWith("not a .blend file: ")
			? FString()
			: FString("an error text of another form");
	}
	if (Error != Unset)
	{
		return FString("a header and an error");
	}
	if (Header->Compression == EBlenderCompression::Gzip)
	{
		return *Header == MakeHeader(EBlenderCompression::Gzip, 0u, 0u, false, 0u, 0u)
			? FString()
			: FString("a gzip header with fields");
	}
	const bool bOld = Header->HeaderSize == 12u && Header->FormatVersion == 0u;
	const bool bNew = Header->HeaderSize == 17u && Header->FormatVersion >= 1u && Header->FormatVersion <= 99u;
	const bool bCompression =
		Header->Compression == EBlenderCompression::None || Header->Compression == EBlenderCompression::Zstd;
	const bool bPointer = Header->PointerSize == 4u || Header->PointerSize == 8u;
	const bool bVersion = Header->Version >= 1u && Header->Version <= (bOld ? 999u : 9999u);
	return (bOld || bNew) && bCompression && bPointer && bVersion
		? FString()
		: FString("a header with a field out of its range");
}

// Every prefix of Bytes shorter than it, then every change of one byte to each other value: each a copy of exactly its
// own size, so a read past it is an index past a span's end (checked in Debug). Calls Check for every case.
template <typename TCheck>
void Sweep (std::span<const uint8> Bytes, uint32 ValuesPerByte, TCheck&& Check)
{
	for (size_t length = 0u; length < Bytes.size(); ++length)
	{
		const std::vector<uint8> prefix(Bytes.begin(), Bytes.begin() + static_cast<std::ptrdiff_t>(length));
		Check(prefix, length, -1, 0u);
	}
	std::vector<uint8> changed(Bytes.begin(), Bytes.end());
	for (size_t at = 0u; at < Bytes.size(); ++at)
	{
		const uint8 original = changed[at];
		for (uint32 step = 1u; step <= ValuesPerByte; ++step)
		{
			// Every other value (ValuesPerByte 255), or a flip of one bit each (ValuesPerByte 8).
			changed[at] = ValuesPerByte == 8u
				? static_cast<uint8>(original ^ (1u << (step - 1u)))
				: static_cast<uint8>(original + step);
			Check(changed, Bytes.size(), static_cast<int32>(at), changed[at]);
		}
		changed[at] = original;
	}
}
}


TEST(BlenderHeaderTest, TheTwelveByteHeaderGivesItsPointerSizeByteOrderAndVersion)
{
	EBlenderHeaderError error = Unset;
	EXPECT_EQ(
		Read(WithBody("BLENDER-v279", 500u), error), MakeHeader(EBlenderCompression::None, 12u, 8u, false, 0u, 279u));
	EXPECT_EQ(Read(Bytes("BLENDER_V403"), error), MakeHeader(EBlenderCompression::None, 12u, 4u, true, 0u, 403u))
		<< "the header alone";
	EXPECT_EQ(Read(Bytes("BLENDER-V300REND"), error), MakeHeader(EBlenderCompression::None, 12u, 8u, true, 0u, 300u));
	EXPECT_EQ(Read(Bytes("BLENDER_v100"), error), MakeHeader(EBlenderCompression::None, 12u, 4u, false, 0u, 100u));
	EXPECT_EQ(error, Unset) << "a read writes no error";

	EXPECT_EQ(FormatBlenderVersion(279u), "2.79");
	EXPECT_EQ(FormatBlenderVersion(403u), "4.3");
	EXPECT_EQ(FormatBlenderVersion(300u), "3.0");
	EXPECT_EQ(FormatBlenderVersion(280u), "2.80");
	EXPECT_EQ(FormatBlenderVersion(0u), "") << "unknown";
}

TEST(BlenderHeaderTest, TheSeventeenByteHeaderOfBlender5GivesItsFormatVersionToo)
{
	EBlenderHeaderError error = Unset;
	EXPECT_EQ(
		Read(WithBody("BLENDER17-01v0501", 500u), error),
		MakeHeader(EBlenderCompression::None, 17u, 8u, false, 1u, 501u));
	EXPECT_EQ(Read(Bytes("BLENDER17-01v0500"), error), MakeHeader(EBlenderCompression::None, 17u, 8u, false, 1u, 500u))
		<< "the header alone";
	EXPECT_EQ(Read(Bytes("BLENDER17_02V1203"), error), MakeHeader(EBlenderCompression::None, 17u, 4u, true, 2u, 1203u));
	EXPECT_EQ(error, Unset);
	EXPECT_EQ(FormatBlenderVersion(501u), "5.1");
	EXPECT_EQ(FormatBlenderVersion(1203u), "12.3");
}

TEST(BlenderHeaderTest, AZstdFileIsReadThroughTheStartOfItsFirstFrame)
{
	// Blender 3.0's "Compress": the file is zstd frames whose content starts with the header. Analyze gives the first
	// BlenderHeaderReadBytes of the file, enough for the first block whatever it holds.
	EBlenderHeaderError error = Unset;
	const std::vector<uint8> modern = compression::CompressZstd(WithBody("BLENDER17-01v0501", 300000u));
	EXPECT_EQ(Read(modern, error), MakeHeader(EBlenderCompression::Zstd, 17u, 8u, false, 1u, 501u));
	const std::vector<uint8> older = compression::CompressZstd(WithBody("BLENDER-v300", 300000u));
	EXPECT_EQ(Read(older, error), MakeHeader(EBlenderCompression::Zstd, 12u, 8u, false, 0u, 300u));

	// Raw blocks of 128 KiB: the first block ends inside the bytes Analyze reads, and is all a read needs.
	const std::vector<uint8> raw = compression::CompressZstd(WithIncompressibleBody("BLENDER17-01v0502", 1u << 20u));
	ASSERT_GT(raw.size(), BlenderHeaderReadBytes);
	EXPECT_EQ(
		Read(std::span<const uint8>(raw).first(BlenderHeaderReadBytes), error),
		MakeHeader(EBlenderCompression::Zstd, 17u, 8u, false, 1u, 502u));
	EXPECT_EQ(error, Unset);

	// Bytes that end inside the first compressed block decode nothing yet; a damaged block is refused; a frame of another
	// content, or of a header no form has, is not a .blend.
	EXPECT_EQ(FailureOf(std::span<const uint8>(modern).first(16u)), EBlenderHeaderError::Truncated);
	EXPECT_EQ(FailureOf(std::span<const uint8>(modern).first(4u)), EBlenderHeaderError::Truncated) << "the magic alone";
	std::vector<uint8> damaged = modern;
	damaged[4] |= 0x08u;   // the frame header descriptor's reserved bit
	EXPECT_EQ(FailureOf(damaged), EBlenderHeaderError::BadZstd);
	EXPECT_EQ(FailureOf(compression::CompressZstd(Bytes("PK\x03\x04 not a blend"))), EBlenderHeaderError::NotBlend);
	EXPECT_EQ(FailureOf(compression::CompressZstd(Bytes("BLENDER-x279"))), EBlenderHeaderError::BadField);
	EXPECT_EQ(FailureOf(compression::CompressZstd(Bytes("BLENDER-v27"))), EBlenderHeaderError::Truncated)
		<< "a frame of fewer bytes than a header";
	std::vector<uint8> badBlock = { 0x28u, 0xB5u, 0x2Fu, 0xFDu, 0x00u, 0x38u, 0x07u, 0x00u, 0x00u, 0x00u };   // a block of the reserved type 3
	EXPECT_EQ(FailureOf(badBlock), EBlenderHeaderError::BadZstd);
}

TEST(BlenderHeaderTest, AGzipMemberIsRecognisedWithoutAVersion)
{
	// Blender before 3.0 compressed with gzip: Analyze goes on with no BlenderVersion (decision 28).
	EBlenderHeaderError error = Unset;
	const std::vector<uint8> gzip = { 0x1Fu, 0x8Bu, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x03u };
	EXPECT_EQ(Read(gzip, error), MakeHeader(EBlenderCompression::Gzip, 0u, 0u, false, 0u, 0u));
	EXPECT_EQ(
		Read(std::span<const uint8>(gzip).first(2u), error),
		MakeHeader(EBlenderCompression::Gzip, 0u, 0u, false, 0u, 0u));
	EXPECT_EQ(error, Unset);
	EXPECT_EQ(FailureOf(std::span<const uint8>(gzip).first(1u)), EBlenderHeaderError::Truncated);
}

TEST(BlenderHeaderTest, AnythingElseIsNotABlendFileWithItsReason)
{
	const std::pair<FStringView, EBlenderHeaderError> cases[] = {
		{ "", EBlenderHeaderError::Truncated },
		{ "BLEND", EBlenderHeaderError::Truncated },
		{ "BLENDER", EBlenderHeaderError::Truncated },
		{ "BLENDER-v27", EBlenderHeaderError::Truncated },
		{ "BLENDER1", EBlenderHeaderError::Truncated },
		{ "BLENDER17-01v050", EBlenderHeaderError::Truncated },
		{ "blender-v279", EBlenderHeaderError::NotBlend },
		{ "PK\x03\x04", EBlenderHeaderError::NotBlend },
		{ "BLENDEX-v279", EBlenderHeaderError::NotBlend },
		{ "BLENDER*v279", EBlenderHeaderError::BadField },
		{ "BLENDER-x279", EBlenderHeaderError::BadField },
		{ "BLENDER-v2a9", EBlenderHeaderError::BadField },
		{ "BLENDER-v000", EBlenderHeaderError::BadField },
		{ "BLENDER18-01v0501", EBlenderHeaderError::BadField },
		{ "BLENDER1x-01v0501", EBlenderHeaderError::BadField },
		{ "BLENDER17*01v0501", EBlenderHeaderError::BadField },
		{ "BLENDER17-00v0501", EBlenderHeaderError::BadField },
		{ "BLENDER17-0xv0501", EBlenderHeaderError::BadField },
		{ "BLENDER17-01x0501", EBlenderHeaderError::BadField },
		{ "BLENDER17-01v05.1", EBlenderHeaderError::BadField },
		{ "BLENDER17-01v0000", EBlenderHeaderError::BadField },
	};
	for (const auto& [text, expected] : cases)
	{
		EXPECT_EQ(FailureOf(Bytes(text)), expected) << "'" << FString(text).CStr() << "'";
	}
	const std::vector<uint8> cutZstd = { 0x28u, 0xB5u };
	EXPECT_EQ(FailureOf(cutZstd), EBlenderHeaderError::Truncated);
	const std::vector<uint8> notZstd = { 0x28u, 0xB5u, 0x2Fu, 0xFEu, 0x00u };
	EXPECT_EQ(FailureOf(notZstd), EBlenderHeaderError::NotBlend);

	for (const EBlenderHeaderError error : {
		EBlenderHeaderError::Truncated, EBlenderHeaderError::NotBlend, EBlenderHeaderError::BadField,
		EBlenderHeaderError::BadZstd
	})
	{
		EXPECT_TRUE(DescribeBlenderHeaderError(error).StartsWith("not a .blend file: ")) << static_cast<uint32>(error);
	}
}

TEST(BlenderHeaderTest, EveryPrefixAndEveryChangedByteOfAHeaderGivesADefinedResult)
{
	// The brief's "Fixtures" sweep (M's part): the 17-byte header, and the 12-byte one, with every prefix (each Truncated
	// but the whole) and every other value of each byte; then a zstd frame of the 17-byte header with every prefix and every
	// bit flip. Each case is a copy of exactly its own bytes, so a read past them stops a Debug build at its span check.
	uint32 cases = 0u;
	uint32 headers = 0u;
	for (const FStringView text : { FStringView("BLENDER17-01v0501"), FStringView("BLENDER-v279") })
	{
		const std::vector<uint8> header = Bytes(text);
		Sweep(header, 255u, [&] (std::span<const uint8> Case, size_t Length, int32 At, uint8 Value)
		{
			++cases;
			EBlenderHeaderError error = Unset;
			const std::optional<SBlenderHeader> read = Read(Case, error);
			const FString problem = CheckDefined(read, error);
			EXPECT_TRUE(problem.IsEmpty()) << FString(text).CStr() << ", length " << Length << ", byte " << At << " = "
				<< uint32 { Value } << ": " << problem.CStr();
			if (At < 0)
			{
				EXPECT_EQ(error, EBlenderHeaderError::Truncated) << FString(text).CStr() << ", length " << Length;
			}
			headers += read.has_value() ? 1u : 0u;
		});
	}
	EXPECT_GT(headers, 0u) << "some changed bytes still make a header (another digit, the other byte order)";

	const std::vector<uint8> frame = compression::CompressZstd(WithBody("BLENDER17-01v0501", 47u));
	Sweep(frame, 8u, [&] (std::span<const uint8> Case, size_t Length, int32 At, uint8 Value)
	{
		++cases;
		EBlenderHeaderError error = Unset;
		const std::optional<SBlenderHeader> read = Read(Case, error);
		const FString problem = CheckDefined(read, error);
		EXPECT_TRUE(problem.IsEmpty()) << "zstd, length " << Length << ", byte " << At << " = " << uint32 { Value }
			<< ": " << problem.CStr();
	});
	EXPECT_EQ(cases, 17u + 17u * 255u + 12u + 12u * 255u + frame.size() * 9u);
}

// The manual cross-check of the forms against real files (the brief's "External tools", sample files read in place): a list
// file, one path per line, named by FRT_BLEND_HEADER_LIST; each file's first BlenderHeaderReadBytes read and its header
// printed by index, never by path. Not run by Core-Test: the files are the machine's own.
TEST(BlenderHeaderTest, DISABLED_TheFilesAListNamesHaveHeaders)
{
	const std::filesystem::path list = platform::GetEnvironmentPath("FRT_BLEND_HEADER_LIST");
	if (list.empty())
	{
		GTEST_SKIP() << "FRT_BLEND_HEADER_LIST names no list";
	}
	const std::optional<FString> text = platform::ReadFileText(list);
	ASSERT_TRUE(text.has_value());
	uint32 index = 0u;
	uint32 counts[3] = {};
	FStringView rest = text->View();
	while (!rest.IsEmpty())
	{
		const SStringSplit split = rest.SplitFirst('\n');
		FStringView line = split.bFound ? split.Left : rest;
		rest = split.bFound ? split.Right : FStringView();
		line = line.TrimEnd();
		if (line.IsEmpty())
		{
			continue;
		}
		std::ifstream file(line.ToPath(), std::ios::binary);
		std::vector<uint8> start(BlenderHeaderReadBytes);
		file.read(reinterpret_cast<char*>(start.data()), static_cast<std::streamsize>(start.size()));
		start.resize(static_cast<size_t>(file.gcount()));
		EBlenderHeaderError error = Unset;
		const std::optional<SBlenderHeader> header = Read(start, error);
		++index;
		if (!header.has_value())
		{
			ADD_FAILURE() << "file " << index << ": " << FString(DescribeBlenderHeaderError(error)).CStr();
			continue;
		}
		++counts[static_cast<uint32>(header->Compression)];
		std::printf(
			"file %u: %s, header %u bytes, pointers %u bytes, %s-endian, format %u, Blender %s\n", index,
			header->Compression == EBlenderCompression::Zstd
				? "zstd"
				: (header->Compression == EBlenderCompression::Gzip ? "gzip" : "plain"),
			uint32 { header->HeaderSize }, uint32 { header->PointerSize }, header->bBigEndian ? "big" : "little",
			uint32 { header->FormatVersion }, FormatBlenderVersion(header->Version).CStr());
	}
	std::printf("%u files: %u plain, %u zstd, %u gzip\n", index, counts[0], counts[1], counts[2]);
	EXPECT_GT(index, 0u);
}
