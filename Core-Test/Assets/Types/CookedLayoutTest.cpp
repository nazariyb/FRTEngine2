// The cooked container's generic codec (Assets/Types/CookedLayout.h; AssetManager-Design §11.3; M8 decision 23; piece S0b).
// Invariants:
// - the formats read alike through their own readers and the generic one: for the Header chunk each committed builder writes
//   today - frt.Raw's (bulk at 52, the payload unpadded at 68), a frt.DataAsset with imports, a frt.DataTable with in-place
//   rows (a LayoutHash) and a frt.Material with texture imports - ReadCookedContainer's view equals ReadCookedDataChunk's or
//   ReadRawHeader's, and WriteCookedContainer reproduces the bytes;
// - WriteCookedDataChunk and WriteRawOutputs write the bytes of the two self-contained writers this file holds as oracles
//   (the formats spelled out field by field, not through the codec under test), whatever the imports, the payload's length
//   and the place in the output the chunk starts at: a stored value's bytes never depend on which code wrote it;
// - ReadCookedDataChunk refuses each hostile header with its own message - what a decoder's LOAD001 and a material's `base:`
//   error quote - and leaves nothing half read;
// - the table order is header, imports, bulk, payload; the writer pads the payload to 16, and the reader takes the payload's
//   offset and size from the header;
// - a texture-shaped header (imports and bulk together) round-trips;
// - the reader refuses each malformed field once, saying what is wrong.
// The builders are driven directly over a fake build context (Core-Test/Assets/Types/DataTypesTestTypes.h), the code that
// writes their bytes in every build; the Material builder is dev-only (Release builds no material), so its case runs in dev
// builds. Everything else runs in every configuration: the codec is compiled into Release.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "Assets/Types/DataTypesTestTypes.h"

#include <optional>
#include <vector>

#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/DataAssetBuilder.h"
#include "Assets/Pipeline/Builders/DataTableBuilder.h"
#include "Assets/Pipeline/Builders/MaterialBuilder.h"
#include "Assets/Pipeline/Builders/RawBuilder.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/CookedLayout.h"
#include "BuildConfig.h"
#include "Hash/StableHash.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::datatypes;


namespace
{
constexpr const char* TextureGuid = "60f1e2d3c4b54a99d8e7f60514233e4f";
constexpr const char* OtherTextureGuid = "71a2b3c4d5e64baae9f80716253440a1";

// ReadCookedContainer's view equals ReadCookedDataChunk's (a data or material Header), and WriteCookedContainer, given the
// view's fields, writes the same bytes.
void ExpectDataCodecsAgree (const std::vector<uint8>& Header, uint32 ExpectedImports)
{
	SCookedDataView data;
	FString dataError;
	ASSERT_TRUE(ReadCookedDataChunk(Header, data, &dataError)) << dataError.CStr();
	SCookedContainerView view;
	FString error;
	ASSERT_TRUE(ReadCookedContainer(Header, view, error)) << error.CStr();
	EXPECT_EQ(view.TypeVersion, data.Header.TypeVersion);
	EXPECT_EQ(view.TypeId, data.Header.TypeId);
	EXPECT_EQ(view.SchemaHash, data.Header.SchemaHash);
	EXPECT_EQ(view.LayoutHash, data.Header.LayoutHash);
	EXPECT_EQ(view.ImportCount, data.ImportCount);
	EXPECT_EQ(view.ImportCount, ExpectedImports);
	EXPECT_EQ(view.BulkCount, 0u);
	EXPECT_TRUE(view.Bulk.empty());
	EXPECT_EQ(view.Imports.data(), data.Imports.data());
	EXPECT_EQ(view.Imports.size(), data.Imports.size());
	EXPECT_EQ(view.PayloadOffset, data.PayloadOffset);
	EXPECT_EQ(view.Payload.data(), data.Payload.data());
	EXPECT_EQ(view.Payload.size(), data.Payload.size());
	std::vector<SCookedImport> imports;
	for (uint32 i = 0u; i < view.ImportCount; ++i)
	{
		EXPECT_EQ(view.GetImport(i), data.GetImport(i)) << "import " << i;
		imports.push_back(view.GetImport(i));
	}

	SCookedContainerDesc desc;
	desc.TypeVersion = view.TypeVersion;
	desc.TypeId = view.TypeId;
	desc.SchemaHash = view.SchemaHash;
	desc.LayoutHash = view.LayoutHash;
	desc.Imports = imports;
	desc.Payload = view.Payload;
	std::vector<uint8> written;
	WriteCookedContainer(desc, written);
	EXPECT_EQ(written, Header) << "WriteCookedContainer reproduces the builder's bytes";
}

SResolvedSettings NoSettings ()
{
	return SResolvedSettings {};
}

void Poke (std::vector<uint8>& Bytes, uint64 Offset, uint64 Value, uint32 Size)
{
	for (uint32 i = 0u; i < Size; ++i)
	{
		Bytes[static_cast<size_t>(Offset) + i] = static_cast<uint8>(Value >> (8u * i));
	}
}

// The oracle's little-endian append: this file's own, so that a mistake in AppendCookedLe cannot hide in both writers.
void AppendOracleLe (std::vector<uint8>& Out, uint64 Value, uint32 Bytes)
{
	for (uint32 i = 0u; i < Bytes; ++i)
	{
		Out.push_back(static_cast<uint8>(Value >> (8u * i)));
	}
}

// The data container (CookedContainer.h's table) written field by field: no bulk, imports at 52, zero bytes to the next
// multiple of 16 from the chunk's start, the payload.
void WriteDataChunkOracle (
	const SCookedDataHeader& Header,
	std::span<const SCookedImport> Imports,
	std::span<const uint8> Payload,
	std::vector<uint8>& Out)
{
	const size_t start = Out.size();
	const uint64 importsEnd = 52u + static_cast<uint64>(Imports.size()) * 24u;
	const uint64 payloadOffset = (importsEnd + 15u) / 16u * 16u;
	for (const char ch : { 'F', 'R', 'T', 'C' })
	{
		Out.push_back(static_cast<uint8>(ch));
	}
	AppendOracleLe(Out, 1u, 2u);   // ContainerVersion
	AppendOracleLe(Out, Header.TypeVersion, 2u);
	AppendOracleLe(Out, 0u, 4u);   // ByteOrder: little endian; reserved
	AppendOracleLe(Out, Imports.size(), 4u);
	AppendOracleLe(Out, Header.TypeId, 8u);
	AppendOracleLe(Out, Header.SchemaHash, 8u);
	AppendOracleLe(Out, Header.LayoutHash, 8u);
	AppendOracleLe(Out, 0u, 4u);   // BulkCount
	AppendOracleLe(Out, payloadOffset, 4u);
	AppendOracleLe(Out, Payload.size(), 4u);
	for (const SCookedImport& import : Imports)
	{
		Out.insert(Out.end(), std::begin(import.Guid.Bytes), std::end(import.Guid.Bytes));
		AppendOracleLe(Out, import.SubId, 8u);
	}
	while (Out.size() - start < payloadOffset)
	{
		Out.push_back(0u);
	}
	Out.insert(Out.end(), Payload.begin(), Payload.end());
}

// frt.Raw's Header (RawBuilder.h's table) written field by field: one Cpu Raw bulk entry at 52 and the size at 68, unpadded.
std::vector<uint8> WriteRawHeaderOracle (uint64 Size)
{
	std::vector<uint8> out { 'F', 'R', 'T', 'C' };
	AppendOracleLe(out, 1u, 2u);   // ContainerVersion
	AppendOracleLe(out, 1u, 2u);   // TypeVersion
	AppendOracleLe(out, 0u, 4u);   // ByteOrder and reserved
	AppendOracleLe(out, 0u, 4u);   // ImportCount
	AppendOracleLe(out, hash::Xxh3_64(FStringView("frt.Raw")), 8u);
	AppendOracleLe(out, 0u, 8u);   // SchemaHash: a hand-written layout
	AppendOracleLe(out, 0u, 8u);   // LayoutHash
	AppendOracleLe(out, 1u, 4u);   // BulkCount
	AppendOracleLe(out, 68u, 4u);
	AppendOracleLe(out, 8u, 4u);
	AppendOracleLe(out, 1u, 2u);   // the bulk entry: chunk 1
	AppendOracleLe(out, 4u, 1u);   // EIoChunkKind::Raw
	AppendOracleLe(out, 0u, 1u);   // Cpu
	AppendOracleLe(out, 0u, 4u);   // Flags
	AppendOracleLe(out, Size, 8u);
	AppendOracleLe(out, Size, 8u);
	return out;
}


// A texture-shaped container: two imports, three bulk entries, a payload of 21 bytes.
struct STextureShaped
{
	std::vector<SCookedImport> Imports { SCookedImport { MakeGuid(TextureGuid), 0u }, SCookedImport { SGuid {}, 7u } };
	std::vector<SCookedBulkEntry> Bulk {
		SCookedBulkEntry { 1u, CookedBulkKindBulk, CookedDestinationGpuTexture, 0u, 1u << 20u },
		SCookedBulkEntry { 2u, CookedBulkKindBulk, CookedDestinationGpuTexture, 0u, 65536u },
		SCookedBulkEntry { 4u, CookedBulkKindOptionalBulk, CookedDestinationCpu, 1u, 3u },
	};
	std::vector<uint8> Payload = std::vector<uint8>(21u, 0xA5u);

	[[nodiscard]] std::vector<uint8> Write () const
	{
		SCookedContainerDesc desc;
		desc.TypeVersion = 3u;
		desc.TypeId = hash::Xxh3_64(FStringView("frt.Texture"));
		desc.SchemaHash = 11u;
		desc.LayoutHash = 12u;
		desc.Imports = Imports;
		desc.Bulk = Bulk;
		desc.Payload = Payload;
		std::vector<uint8> bytes;
		WriteCookedContainer(desc, bytes);
		return bytes;
	}
};
}


TEST(CookedLayoutTest, RawsHeaderReadsAsReadRawHeaderReadsItAndIsWrittenAgainByteForByte)
{
	FRT_TEST_MEMORY_POOL();
	for (const uint64 size : { uint64 { 0u }, uint64 { 1u }, uint64 { 70000u } })
	{
		SCOPED_TRACE(size);
		const std::vector<uint8> file(static_cast<size_t>(size), 0x5Cu);
		SBuildOutputs outputs;
		WriteRawOutputs(file, outputs);
		ASSERT_FALSE(outputs.Values.empty());
		const std::vector<uint8>& header = outputs.Values[0].Bytes;
		const std::optional<uint64> raw = ReadRawHeader(header);
		ASSERT_TRUE(raw.has_value());
		EXPECT_EQ(*raw, size);

		SCookedContainerView view;
		FString error;
		ASSERT_TRUE(ReadCookedContainer(header, view, error)) << error.CStr();
		EXPECT_EQ(view.TypeVersion, RawTypeVersion);
		EXPECT_EQ(view.TypeId, hash::Xxh3_64(FStringView(RawTypeName)));
		EXPECT_EQ(view.ImportCount, 0u);
		ASSERT_EQ(view.BulkCount, 1u);
		EXPECT_EQ(view.GetBulk(0u), (SCookedBulkEntry { 1u, CookedBulkKindRaw, CookedDestinationCpu, 0u, size }));
		EXPECT_EQ(view.PayloadOffset, 68u) << "Raw's payload is unpadded: the reader takes the offset from the header";
		ASSERT_EQ(view.Payload.size(), 8u);
		EXPECT_EQ(ReadCookedLe(view.Payload, 0u, 8u), *raw);

		const SCookedBulkEntry bulk = view.GetBulk(0u);
		SCookedContainerDesc desc;
		desc.TypeVersion = view.TypeVersion;
		desc.TypeId = view.TypeId;
		desc.Bulk = std::span<const SCookedBulkEntry>(&bulk, 1u);
		desc.Payload = view.Payload;
		desc.PayloadAlignment = 1u;
		std::vector<uint8> written;
		WriteCookedContainer(desc, written);
		EXPECT_EQ(written, header);
	}
}

TEST(CookedLayoutTest, TheDataAndRawWritersWriteTheOraclesBytesForEveryShapeOfHeader)
{
	FRT_TEST_MEMORY_POOL();
	const SCookedImport imports[3] = {
		SCookedImport { MakeGuid(TextureGuid), 0u },
		SCookedImport { SGuid {}, 0x8000000000000001ull },
		SCookedImport { MakeGuid(OtherTextureGuid), 42u }
	};
	std::vector<uint8> payload(33u);
	for (uint32 i = 0u; i < payload.size(); ++i)
	{
		payload[i] = static_cast<uint8>(0xF0u - i * 7u);
	}
	const SCookedDataHeader headers[2] = {
		SCookedDataHeader {},
		SCookedDataHeader { 0xBEEFu, 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull, 0x8877665544332211ull }
	};
	uint32 compared = 0u;
	for (const SCookedDataHeader& header : headers)
	{
		for (uint32 importCount = 0u; importCount <= 3u; ++importCount)
		{
			for (uint32 payloadBytes = 0u; payloadBytes <= 33u; ++payloadBytes)
			{
				for (const uint32 before : { 0u, 5u })   // appended after what Out already holds: padded from the chunk's own start
				{
					const std::span<const SCookedImport> table =
						std::span<const SCookedImport>(imports).first(importCount);
					const std::span<const uint8> bytes = std::span<const uint8>(payload).first(payloadBytes);
					std::vector<uint8> expected(before, 0xEEu);
					std::vector<uint8> written(before, 0xEEu);
					WriteDataChunkOracle(header, table, bytes, expected);
					WriteCookedDataChunk(header, table, bytes, written);
					ASSERT_EQ(written, expected)
						<< importCount << " imports, " << payloadBytes << " payload bytes after " << before;
					++compared;

					SCookedDataView view;
					FString error;
					ASSERT_TRUE(ReadCookedDataChunk(std::span<const uint8>(written).subspan(before), view, &error))
						<< error.CStr();
					ASSERT_EQ(view.ImportCount, importCount);
					ASSERT_EQ(
						std::vector<uint8>(view.Payload.begin(), view.Payload.end()),
						std::vector<uint8>(bytes.begin(), bytes.end()));
				}
			}
		}
	}
	EXPECT_EQ(compared, 2u * 4u * 34u * 2u);

	for (const uint64 size : { uint64 { 0u }, uint64 { 1u }, uint64 { 15u }, uint64 { 16u }, uint64 { 70001u } })
	{
		const std::vector<uint8> file(static_cast<size_t>(size), 0x5Cu);
		SBuildOutputs outputs;
		WriteRawOutputs(file, outputs);
		ASSERT_EQ(outputs.Values.size(), 2u);
		EXPECT_EQ(outputs.Values[0].Bytes, WriteRawHeaderOracle(size)) << "a file of " << size << " bytes";
		EXPECT_EQ(outputs.Values[1].Bytes, file);
	}
	// A size no test can hold in a file still reads from its header.
	EXPECT_EQ(ReadRawHeader(WriteRawHeaderOracle(0xFFFFFFFFFFull)), std::optional<uint64>(0xFFFFFFFFFFull));
}

TEST(CookedLayoutTest, ADataAssetsHeaderWithImportsReadsAsReadCookedDataChunkReadsIt)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	ASSERT_TRUE(types.Scope.IsRegistered());
	const FString document = FString::Format(
		"$type: H6Test.Weapon\nMuzzle: {{ $asset: {0} }}\nIcon: {{ $asset: {1} }}\nAmmo: {{ $asset: {2}, row: Heavy }}\n"
		"SoftAmmo: {{ $asset: {2}, row: Light, id: $00000000000000ab }}\n",
		TargetGuid, SelfGuid, TableGuid);
	CFakeBuildContext context(document.View(), "/Project/Data/Rifle.frt", MakeGuid(SelfGuid), types.Weapon);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetDataAssetBuilder(), context, NoSettings());
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	ExpectDataCodecsAgree(*header, 3u);

	CFakeBuildContext simple(
		"$type: H6Test.Simple\nValue: 3\nText: hi\n", "/Project/Data/Simple.frt", MakeGuid(SelfGuid), types.Simple);
	const std::optional<std::vector<uint8>> plain = BuildHeader(GetDataAssetBuilder(), simple, NoSettings());
	ASSERT_TRUE(plain.has_value()) << simple.Describe().CStr();
	ExpectDataCodecsAgree(*plain, 0u);
}

TEST(CookedLayoutTest, ADataTablesHeaderWithInPlaceRowsReadsAsReadCookedDataChunkReadsIt)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	ASSERT_TRUE(types.Scope.IsRegistered());
	const FStringView table =
		"$type: frt.DataTable\n"
		"$rowType: H6Test.PodRow\n"
		"Defaults: { Tier: 2 }\n"
		"Rows:\n"
		"  Light: ~\n"
		"  Heavy: { bRare: true, Damage: 40, Weight: 3.5, Grade: Epic, Tier: 3, Offset: { X: 1, Y: -2 }, Bias: Low }\n";
	CFakeBuildContext context(
		table, "/Project/Data/Ammo.frt", MakeGuid(TableGuid), reflect::core_types::Get().DataTable, types.PodRow);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetDataTableBuilder(), context, NoSettings());
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	ExpectDataCodecsAgree(*header, 0u);
	SCookedContainerView view;
	FString error;
	ASSERT_TRUE(ReadCookedContainer(*header, view, error));
	EXPECT_NE(view.LayoutHash, 0u) << "in-place rows carry their layout";
}

TEST(CookedLayoutTest, AMaterialsHeaderWithTextureImportsReadsAsReadCookedDataChunkReadsIt)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Material builder is dev-only: Release builds no asset";
#else
	FRT_TEST_MEMORY_POOL();
	const FString document = FString::Format(
		"$type: frt.Material\n$version: 4\n"
		"albedo: {{ color: [0.5, 0.25, 1, 1], texture: {{ $asset: {}, path: /Project/T/Rock.png }} }}\n"
		"normal: {{ texture: {{ $asset: {} }} }}\nroughness: 0.5\n",
		TextureGuid, OtherTextureGuid);
	CFakeBuildContext context(
		document.View(), "/Project/Materials/Rock.frt", MakeGuid(SelfGuid),
		reflect::CTypeRegistry::Get().Find("frt.Material").Type);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetMaterialBuilder(), context, NoSettings());
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	ExpectDataCodecsAgree(*header, 2u);
#endif
}

// What a decoder's LOAD001 and a material's `base:` error quote of a damaged or foreign Header: the data reader's messages, in
// the order it looks - the shared header fields, then the bulk table, then the import table and the payload together.
TEST(CookedLayoutTest, TheDataReaderRefusesEachHostileHeaderWithItsOwnMessage)
{
	const SCookedImport imports[2] = {
		SCookedImport { MakeGuid(TextureGuid), 0u },
		SCookedImport { MakeGuid(OtherTextureGuid), 3u }
	};
	const std::vector<uint8> payload(20u, 0xA5u);
	std::vector<uint8> good;
	WriteDataChunkOracle(SCookedDataHeader { 2u, 7u, 8u, 9u }, imports, payload, good);
	ASSERT_EQ(good.size(), 132u);   // 52 + 2 * 24 = 100, padded to 112, and 20
	struct SCase
	{
		const char* Name;
		uint64 Offset;
		uint64 Value;
		uint32 Size;
		const char* Expected;
	};
	const SCase cases[] = {
		{ "wrong magic", 0u, 'X', 1u, "the header chunk does not start with 'FRTC'" },
		{ "container version", 4u, 2u, 2u, "cooked container version 2, this build reads 1" },
		{ "byte order", 8u, 1u, 1u, "the payload is not little endian" },
		{ "reserved bytes", 11u, 0x80u, 1u, "the header's reserved bytes are not zero" },
		{ "a bulk entry in a data chunk", 40u, 1u, 4u, "a reflected payload has bulk chunks" },
		{
			"an import count past the end", 12u, 4u, 4u,
			"the import table (4 entries) or the payload (20 bytes at 112) lies outside the 132-byte chunk"
		},
		{
			"an import count whose bytes overflow 32 bits", 12u, 0xFFFFFFFFu, 4u,
			"the import table (4294967295 entries) or the payload (20 bytes at 112) lies outside the 132-byte chunk"
		},
		{
			"a payload offset past the end", 44u, 0xFFFFFFF0u, 4u,
			"the import table (2 entries) or the payload (20 bytes at 4294967280) lies outside the 132-byte chunk"
		},
		{
			"a payload offset in the tables", 44u, 96u, 4u,
			"the import table (2 entries) or the payload (20 bytes at 96) lies outside the 132-byte chunk"
		},
		{
			"a payload not at a multiple of 16", 44u, 104u, 4u,
			"the import table (2 entries) or the payload (20 bytes at 104) lies outside the 132-byte chunk"
		},
		{
			"a payload size past the end", 48u, 21u, 4u,
			"the import table (2 entries) or the payload (21 bytes at 112) lies outside the 132-byte chunk"
		},
	};
	for (const SCase& hostile : cases)
	{
		SCOPED_TRACE(hostile.Name);
		std::vector<uint8> bytes = good;
		Poke(bytes, hostile.Offset, hostile.Value, hostile.Size);
		SCookedDataView view;
		FString error;
		EXPECT_FALSE(ReadCookedDataChunk(bytes, view, &error));
		EXPECT_EQ(error, FString(hostile.Expected));
		EXPECT_TRUE(view.ImportCount == 0u && view.Imports.empty() && view.Payload.empty()) << "nothing half read";
		EXPECT_FALSE(ReadCookedDataChunk(bytes, view)) << "without a reason asked for";
	}
	SCookedDataView view;
	FString error;
	EXPECT_FALSE(ReadCookedDataChunk(std::span<const uint8>(good).first(51u), view, &error));
	EXPECT_EQ(error, FString("the header chunk has 51 bytes, fewer than the 52 of a cooked header"));
	ASSERT_TRUE(ReadCookedDataChunk(good, view, &error)) << "the unchanged header reads: " << error.CStr();
	EXPECT_EQ(view.Header.TypeVersion, 2u);
	EXPECT_EQ(view.Header.TypeId, 7u);
	EXPECT_EQ(view.Header.SchemaHash, 8u);
	EXPECT_EQ(view.Header.LayoutHash, 9u);
	EXPECT_EQ(view.PayloadOffset, 112u);

	// Raw's own Header is refused for its bulk, although its unpadded payload is wrong for a data chunk too.
	const std::vector<uint8> raw = WriteRawHeaderOracle(3u);
	EXPECT_FALSE(ReadCookedDataChunk(raw, view, &error));
	EXPECT_EQ(error, FString("a reflected payload has bulk chunks"));
}

TEST(CookedLayoutTest, ATextureShapedHeaderPutsImportsThenBulkThenThePaddedPayload)
{
	const STextureShaped shaped;
	const std::vector<uint8> bytes = shaped.Write();
	const uint32 tablesEnd = CookedLayoutHeaderBytes + 2u * CookedImportBytes + 3u * CookedBulkEntryBytes;   // 148
	ASSERT_EQ(tablesEnd, 148u);
	ASSERT_EQ(bytes.size(), 160u + shaped.Payload.size()) << "the payload at 148 rounded up to 16";
	EXPECT_EQ(ReadCookedLe(bytes, 12u, 4u), 2u);
	EXPECT_EQ(ReadCookedLe(bytes, 40u, 4u), 3u);
	EXPECT_EQ(ReadCookedLe(bytes, 44u, 4u), 160u);
	EXPECT_EQ(ReadCookedLe(bytes, 48u, 4u), 21u);
	EXPECT_EQ(ReadCookedLe(bytes, CookedLayoutHeaderBytes + 2u * CookedImportBytes, 2u), 1u)
		<< "the bulk table after the imports";
	for (uint32 i = tablesEnd; i < 160u; ++i)
	{
		EXPECT_EQ(bytes[i], 0u) << "zero padding at " << i;
	}

	SCookedContainerView view;
	FString error;
	ASSERT_TRUE(ReadCookedContainer(bytes, view, error)) << error.CStr();
	EXPECT_EQ(view.TypeVersion, 3u);
	EXPECT_EQ(view.TypeId, hash::Xxh3_64(FStringView("frt.Texture")));
	EXPECT_EQ(view.SchemaHash, 11u);
	EXPECT_EQ(view.LayoutHash, 12u);
	ASSERT_EQ(view.ImportCount, 2u);
	EXPECT_EQ(view.GetImport(0u), shaped.Imports[0]);
	EXPECT_EQ(view.GetImport(1u), shaped.Imports[1]);
	EXPECT_EQ(view.GetImport(2u), SCookedImport {}) << "outside the table";
	ASSERT_EQ(view.BulkCount, 3u);
	for (uint32 i = 0u; i < 3u; ++i)
	{
		EXPECT_EQ(view.GetBulk(i), shaped.Bulk[i]) << "bulk entry " << i;
	}
	EXPECT_EQ(view.GetBulk(3u), SCookedBulkEntry {});
	EXPECT_EQ(view.PayloadOffset, 160u);
	EXPECT_EQ(std::vector<uint8>(view.Payload.begin(), view.Payload.end()), shaped.Payload);

	// A payload the header places past its own padding (a writer of another alignment) still reads: the offset is read.
	std::vector<uint8> later = bytes;
	Poke(later, 44u, 176u, 4u);
	later.insert(later.begin() + 160, 16u, 0u);
	ASSERT_TRUE(ReadCookedContainer(later, view, error)) << error.CStr();
	EXPECT_EQ(view.PayloadOffset, 176u);
	EXPECT_EQ(std::vector<uint8>(view.Payload.begin(), view.Payload.end()), shaped.Payload);
}

TEST(CookedLayoutTest, TheReaderRefusesEachMalformedFieldOnce)
{
	const std::vector<uint8> good = STextureShaped().Write();
	struct SCase
	{
		const char* Name;
		uint64 Offset;
		uint64 Value;
		uint32 Size;
		const char* Expected;
	};
	const SCase cases[] = {
		{ "magic", 0u, 'X', 1u, "'FRTC'" },
		{ "container version", 4u, 2u, 2u, "container version 2" },
		{ "byte order", 8u, 1u, 1u, "little endian" },
		{ "reserved", 10u, 1u, 1u, "reserved bytes" },
		{ "import count", 12u, 1000u, 4u, "import table" },
		{ "bulk count", 40u, 1000u, 4u, "bulk table" },
		{ "payload offset inside the tables", 44u, 140u, 4u, "over its tables" },
		{ "payload offset past the end", 44u, 1000u, 4u, "lies outside" },
		{ "payload size", 48u, 1000u, 4u, "lies outside" },
		{
			"a bulk entry naming the Header", CookedLayoutHeaderBytes + 2u * CookedImportBytes, 0u, 2u,
			"bulk entry 0 names chunk 0"
		},
		{
			"bulk entries out of order", CookedLayoutHeaderBytes + 2u * CookedImportBytes + CookedBulkEntryBytes, 1u,
			2u, "bulk entry 1 names chunk 1, not one after 1"
		},
	};
	for (const SCase& malformed : cases)
	{
		SCOPED_TRACE(malformed.Name);
		std::vector<uint8> bytes = good;
		Poke(bytes, malformed.Offset, malformed.Value, malformed.Size);
		SCookedContainerView view;
		FString error;
		EXPECT_FALSE(ReadCookedContainer(bytes, view, error));
		EXPECT_TRUE(error.Contains(malformed.Expected)) << error.CStr();
		EXPECT_TRUE(view.Payload.empty() && view.Imports.empty() && view.Bulk.empty()) << "nothing half read";
	}
	SCookedContainerView view;
	FString error;
	const std::vector<uint8> truncated(good.begin(), good.begin() + 51);
	EXPECT_FALSE(ReadCookedContainer(truncated, view, error));
	EXPECT_TRUE(error.Contains("fewer than the 52")) << error.CStr();
	EXPECT_TRUE(ReadCookedContainer(good, view, error)) << "the unchanged header reads: " << error.CStr();
}
