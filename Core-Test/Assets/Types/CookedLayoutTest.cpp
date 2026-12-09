// The cooked container's generic codec (Assets/Types/CookedLayout.h; AssetManager-Design §11.3; M8 decision 23; piece S0b).
// Invariants:
// - the three codecs agree: for the Header chunk each committed builder writes today - frt.Raw's (Raw's own writer: bulk at
//   52, the payload unpadded at 68), a frt.DataAsset with imports, a frt.DataTable with in-place rows (a LayoutHash) and a
//   frt.Material with texture imports - ReadCookedContainer's view equals ReadCookedDataChunk's or ReadRawHeader's, and
//   WriteCookedContainer reproduces the bytes;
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

	CFakeBuildContext simple("$type: H6Test.Simple\nValue: 3\nText: hi\n", "/Project/Data/Simple.frt", MakeGuid(SelfGuid), types.Simple);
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
	CFakeBuildContext context(table, "/Project/Data/Ammo.frt", MakeGuid(TableGuid), reflect::core_types::Get().DataTable, types.PodRow);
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
	CFakeBuildContext context(document.View(), "/Project/Materials/Rock.frt", MakeGuid(SelfGuid),
		reflect::CTypeRegistry::Get().Find("frt.Material").Type);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetMaterialBuilder(), context, NoSettings());
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	ExpectDataCodecsAgree(*header, 2u);
#endif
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
	EXPECT_EQ(ReadCookedLe(bytes, CookedLayoutHeaderBytes + 2u * CookedImportBytes, 2u), 1u) << "the bulk table after the imports";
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
		{ "a bulk entry naming the Header", CookedLayoutHeaderBytes + 2u * CookedImportBytes, 0u, 2u, "bulk entry 0 names chunk 0" },
		{ "bulk entries out of order", CookedLayoutHeaderBytes + 2u * CookedImportBytes + CookedBulkEntryBytes, 1u, 2u,
			"bulk entry 1 names chunk 1, not one after 1" },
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
