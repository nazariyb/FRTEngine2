// The Raw builder (Assets/Pipeline/Builders/RawBuilder.h; AssetManager-Design §7.11, §11.3; M6 piece C6). Invariants: Raw's
// Header is the §11.3 cooked container, byte for byte - magic, versions, little-endian byte order, frt.Raw's type id, one
// Cpu bulk entry at index 1 of the file's size and the size as payload - and Data is the file's bytes unchanged, for
// any size including zero; ReadRawHeader reads exactly that header back and refuses any changed byte of it; the builder
// is facet None, reaches its source only through IBuildContext, keys nothing but the source (no settings), carries its
// BuilderVersions.inl row's version and is a Core builder of the registry in dev builds; the Raw importer names it as its
// build itself (M7 decision 21).
#include <gtest/gtest.h>

#include <vector>

#include "TestCommon.h"

#include "Assets/BuilderGuard.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/KeyWriter.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/RawBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "BuildConfig.h"
#include "Hash/StableHash.h"

using namespace frt;
using namespace frt::assets;


static_assert(RawDataChunkKind == static_cast<uint8>(EIoChunkKind::Raw), "Raw's bulk entry names its chunk kind");
static_assert(RawHeaderBytes == 76u);


namespace
{
// A context that hands the builder its source and records whether anything else was asked: the Raw builder reads nothing
// but its source.
class CSourceOnlyContext final : public IBuildContext
{
public:
	explicit CSourceOnlyContext (std::vector<uint8> InSource) : Source(std::move(InSource)) {}

	std::span<const uint8> ReadSource () override { ++SourceReads; return Source; }
	EInputResult ReadInputFile (FStringView, std::vector<uint8>&) override { ++OtherCalls; return EInputResult::Missing; }
	EInputResult GetUpstream (const SAssetId&, FStringView, SBlobView&) override { ++OtherCalls; return EInputResult::Missing; }
	EInputResult GetConfig (FStringView, FStringView, FString&) override { ++OtherCalls; return EInputResult::Missing; }
	reflect::TypeId GetType (FStringView) override { ++OtherCalls; return reflect::InvalidTypeId; }
	SAssetId ResolvePath (FStringView, FStringView) override { ++OtherCalls; return SAssetId {}; }
	uint32 AddReference (const SAssetId&, EDepFlags, FStringView) override { ++OtherCalls; return 0u; }
	bool PeekForValidation (FStringView, std::vector<uint8>&) override { ++OtherCalls; return false; }
	void* AllocScratch (size_t, size_t) override { ++OtherCalls; return nullptr; }
	const STargetView& GetTarget () const override { return Target; }
	void Report (const SDiagnostic&) override { ++OtherCalls; }
	bool IsCancelled () const override { return false; }
	const SBuildAssetInfo& GetAsset () const override { return Asset; }
	// M9a's appended members (AssetBuilder.h): this fake has no Translate step and no SubAssets.Remap.
	EInputResult GetIntermediate (FStringView /*Value*/, SBlobView& Out) override
	{
		Out = SBlobView {};
		return EInputResult::Missing;
	}
	bool GetSubAssetRemap (FStringView /*Label*/, SAssetId& Out, EAssetTypeIndex& OutAssetType) override
	{
		Out = SAssetId {};
		OutAssetType = EAssetTypeIndex::Invalid;
		return false;
	}

	// M9c (decision 50): no tool runs here, and the record has no Translate step.
	EInputResult RunTool (const SToolRequest& /*Request*/, SToolResult& /*Out*/) override
	{
		return EInputResult::Missing;
	}

	bool HasTranslate () const override
	{
		return false;
	}

	std::vector<uint8> Source;
	STargetView Target;
	SBuildAssetInfo Asset;
	uint32 SourceReads = 0u;
	uint32 OtherCalls = 0u;
};

uint64 ReadLe (std::span<const uint8> Bytes, uint32 Offset, uint32 Count)
{
	uint64 value = 0u;
	for (uint32 i = 0u; i < Count; ++i)
	{
		value |= static_cast<uint64>(Bytes[Offset + i]) << (8u * i);
	}
	return value;
}

std::vector<uint8> MakeBytes (uint32 Size)
{
	std::vector<uint8> bytes(Size);
	for (uint32 i = 0u; i < Size; ++i)
	{
		bytes[i] = static_cast<uint8>(i * 131u + 7u);
	}
	return bytes;
}
}


TEST(RawBuilderTest, TheHeaderIsTheCookedContainerOfTheSizeAndDataIsTheBytesUnchanged)
{
	for (const uint32 size : { 0u, 1u, 4096u, 70001u })
	{
		const std::vector<uint8> bytes = MakeBytes(size);
		SBuildOutputs outputs;
		WriteRawOutputs(bytes, outputs);
		ASSERT_EQ(outputs.Values.size(), 2u);
		EXPECT_EQ(outputs.Values[0].Name, FString("Header"));
		EXPECT_EQ(outputs.Values[1].Name, FString("Data"));
		EXPECT_EQ(outputs.Values[1].Bytes, bytes) << "size " << size;
		EXPECT_EQ(outputs.Values[1].Destination, EOutputDestination::Cpu);

		const std::vector<uint8>& header = outputs.Values[0].Bytes;
		ASSERT_EQ(header.size(), 76u);
		EXPECT_EQ(header[0], 'F');
		EXPECT_EQ(header[1], 'R');
		EXPECT_EQ(header[2], 'T');
		EXPECT_EQ(header[3], 'C');
		EXPECT_EQ(ReadLe(header, 4u, 2u), 1u);                                  // ContainerVersion
		EXPECT_EQ(ReadLe(header, 6u, 2u), 1u);                                  // TypeVersion
		EXPECT_EQ(ReadLe(header, 8u, 4u), 0u);                                  // ByteOrder and Reserved
		EXPECT_EQ(ReadLe(header, 12u, 4u), 0u);                                 // ImportCount
		EXPECT_EQ(ReadLe(header, 16u, 8u), hash::Xxh3_64(FStringView("frt.Raw")));
		EXPECT_EQ(ReadLe(header, 24u, 8u), 0u);                                 // SchemaHash
		EXPECT_EQ(ReadLe(header, 32u, 8u), 0u);                                 // LayoutHash
		EXPECT_EQ(ReadLe(header, 40u, 4u), 1u);                                 // BulkCount
		EXPECT_EQ(ReadLe(header, 44u, 4u), 68u);                                // PayloadOffset
		EXPECT_EQ(ReadLe(header, 48u, 4u), 8u);                                 // PayloadSize
		EXPECT_EQ(ReadLe(header, 52u, 2u), 1u);                                 // the bulk entry: Data's index
		EXPECT_EQ(ReadLe(header, 54u, 1u), static_cast<uint64>(EIoChunkKind::Raw));
		EXPECT_EQ(ReadLe(header, 55u, 1u), 0u);                                 // Cpu
		EXPECT_EQ(ReadLe(header, 56u, 4u), 0u);                                 // required
		EXPECT_EQ(ReadLe(header, 60u, 8u), size);                               // RawSize
		EXPECT_EQ(ReadLe(header, 68u, 8u), size);                               // the payload
		EXPECT_EQ(ReadRawHeader(header), std::optional<uint64>(size));
	}
}

TEST(RawBuilderTest, ReadRawHeaderRefusesEveryChangedByteAndOtherSizes)
{
	SBuildOutputs outputs;
	WriteRawOutputs(MakeBytes(300u), outputs);
	const std::vector<uint8> header = outputs.Values[0].Bytes;
	ASSERT_EQ(ReadRawHeader(header), std::optional<uint64>(300u));
	for (uint32 i = 0u; i < header.size(); ++i)
	{
		std::vector<uint8> changed = header;
		changed[i] ^= 0x5Au;
		// Every byte is checked: the two size fields must agree, so changing one of them alone is refused too.
		EXPECT_FALSE(ReadRawHeader(changed).has_value()) << "byte " << i;
	}
	std::vector<uint8> longer = header;
	longer.push_back(0u);
	EXPECT_FALSE(ReadRawHeader(longer).has_value());
	EXPECT_FALSE(ReadRawHeader(std::span<const uint8>(header).first(75u)).has_value());
	EXPECT_FALSE(ReadRawHeader({}).has_value());
}

TEST(RawBuilderTest, TheBuilderReadsOnlyItsSourceIsFacetNoneAndKeysNoSettings)
{
	const IAssetBuilder& builder = GetRawBuilder();
	const SAssetBuilderInfo& info = builder.GetInfo();
	EXPECT_EQ(FStringView(info.Name), FStringView("Raw"));
	EXPECT_EQ(FStringView(info.Bucket), FStringView("Raw"));
	EXPECT_EQ(info.Facet, ETargetFacet::None);
	EXPECT_FALSE(info.bNeedsRhi);
	EXPECT_TRUE(info.bDeterministic);
	EXPECT_EQ(info.Cache, ECachePolicy::Store);
	const SBuilderInfo* const row = FindBuilder("Raw");
	ASSERT_NE(row, nullptr) << "Raw has a row in Assets/BuilderVersions.inl";
	EXPECT_EQ(info.Version, row->Version);

	CSourceOnlyContext context(MakeBytes(1000u));
	SBuildOutputs outputs;
	ASSERT_EQ(builder.Build(context, SResolvedSettings {}, outputs), EBuildResult::Ok);
	EXPECT_EQ(context.SourceReads, 1u);
	EXPECT_EQ(context.OtherCalls, 0u);
	SBuildOutputs expected;
	WriteRawOutputs(context.Source, expected);
	ASSERT_EQ(outputs.Values.size(), expected.Values.size());
	for (size_t i = 0u; i < outputs.Values.size(); ++i)
	{
		EXPECT_EQ(outputs.Values[i].Name, expected.Values[i].Name);
		EXPECT_EQ(outputs.Values[i].Bytes, expected.Values[i].Bytes);
	}

	CKeyWriter key;
	builder.WriteKeySettings(SResolvedSettings {}, STargetView {}, key);
	const std::optional<std::vector<uint8>> blob = key.Finish();
	ASSERT_TRUE(blob.has_value());
	EXPECT_EQ(blob->size(), 1u) << "an empty record: Raw has no settings";
}

TEST(RawBuilderTest, RawIsACoreBuilderAndTheRawImporterRoutesToIt)
{
#if FRT_WITH_DEV_TOOLS
	const std::optional<SRegisteredBuilder> registered = CBuilderRegistry::Get().Find("Raw");
	ASSERT_TRUE(registered.has_value());
	EXPECT_EQ(registered->Builder, &GetRawBuilder());
	EXPECT_EQ(registered->Origin, EBuilderOrigin::Core);
#else
	EXPECT_FALSE(CBuilderRegistry::Get().Find("Raw").has_value()) << "Release registers no builder";
#endif
	const SImporterDesc* const raw = FindImporter("Raw");
	ASSERT_NE(raw, nullptr);
	std::vector<SBuildRequest> builds;
	GetImporterBuilds(*raw, SAnalyzeResult {}, builds);
	ASSERT_EQ(builds.size(), 1u);
	EXPECT_EQ(builds[0].Builder, FStringView("Raw"));
	EXPECT_EQ(builds[0].SubId, 0u);
	// The Raw importer names it itself (M7 decision 21): GetImporterBuilds routes no Core row any more.
	const IAssetImporter* const importer = FindAssetImporter(*raw);
	ASSERT_NE(importer, nullptr);
	std::vector<SBuildRequest> own;
	importer->GetBuilds(SAnalyzeResult {}, own);
	ASSERT_EQ(own.size(), 1u);
	EXPECT_EQ(own[0].Builder, FStringView("Raw"));
}
