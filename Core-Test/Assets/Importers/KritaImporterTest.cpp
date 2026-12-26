// The Texture.Krita importer (Assets/Pipeline/Importers/KritaImporter.cpp, KritaTranslate.h; M9c decisions 5-8 and 12), over
// archives the test writes (DccFixtures.h). Invariants:
// - `.kra` and `.ora` are claimed by Texture.Krita (frt.TextureSettings, the Translate step Translate:Texture.Krita) and give the
//   Texture importer's record: Width, Height, Channels and HasAlpha from the merged PNG's header (GetImageInfo, the `.png`'s
//   reader) - stored, or a bounded inflate whatever the blocks (Huffman, stored ones across 96 KiB of data, an empty first one),
//   or the whole entry when the bounded data does not decide - also behind a ZIP64 end record that starts before the first
//   tail (two longer reads) - one `variant:<Space>` sub-asset per Settings.Variants name,
//   the Texture builder for the image and each variant, and ContentHash nullopt;
// - a paletted merged PNG whose PLTE and tRNS follow a large ancillary chunk takes the whole-entry path and gets its Channels;
// - a whole archive without a root mergedimage.png is IMP011 (AnalyzeFailed); a damaged one (cut short, a bad local header,
//   two merged images, counted or hidden from the end record's count, a merged image claiming 1 GiB from 1 KB of deflate
//   data, a stored one whose two sizes differ, an empty merged image - named so, never by a failure reason an earlier stb
//   call left) is AnalyzeFailed with a code-0 error naming the damage; a merged image past the 1 GiB cap (stored, or deflated
//   from enough data) is AnalyzeFailed naming the cap, not damage, as its extraction would be refused (the cross-piece fix
//   formats-1); a mimetype that is neither Krita's nor OpenRaster's is a warning - one FRT cannot read (encrypted, method
//   12) too - and a missing one nothing; by hand (DISABLED_: 1 GiB on disk), a merged image at the cap whose deflate data
//   passes 1 GiB and whose header needs the whole entry is Analyzed, as its extraction admits it;
// - the ranged-read helper: a file rewritten between the tail read and the entry read (its test callback) gives
//   bSourceChanged, not a failure;
// - through a registry with the watcher: half a `.kra` written and held 600 ms (past the 200 ms settle window) is AnalyzeFailed
//   naming the damage; with the rest written the record recovers to Analyzed with the new file's tags, and no problem is left;
// - the Translate step writes `Image` (TranslatedImage.h, FromSettings, the PNG byte for byte); a `.kra` whose
//   mergedimage.png vanished since Analyze fails it with IMP011, and a damaged one with BUILD001;
// - the presets apply as to a `.png`: Rock_n.kra under a `*_n.*` rule is Texture/Normal.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <system_error>
#include <thread>
#include <vector>

#include "ImporterTestUtils.h"
#include "TestCommon.h"
#include "TestProcess.h"
#include "../DccFixtures.h"
#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/AssetRegistry.h"
#include "Assets/BuilderGuard.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/TextureBuilder.h"
#include "Assets/Pipeline/Builders/TranslatedImage.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/KritaTranslate.h"
#include "Assets/Pipeline/Importers/TextureImport.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "BuildConfig.h"
#include "Jobs/WorkerPool.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::importers;


namespace
{
std::vector<uint8> Png (uint32 Width, uint32 Height, uint32 Seed)
{
	return test::MakePng(Width, Height, test::MakeNoiseRgba(Width, Height, Seed));
}

void ExpectTags (const SAnalyzeResult& Result, int64 Width, int64 Height, int64 Channels, bool bAlpha)
{
	ASSERT_EQ(Result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(Result).CStr();
	EXPECT_EQ(Result.Type, reflect::core_types::Get().Texture);
	ASSERT_EQ(Result.Tags.size(), 4u);
	EXPECT_EQ(GetIntTag(Result.Tags, "Width"), Width);
	EXPECT_EQ(GetIntTag(Result.Tags, "Height"), Height);
	EXPECT_EQ(GetIntTag(Result.Tags, "Channels"), Channels);
	const STagDecl* alpha = FindTag(Result.Tags, "HasAlpha");
	ASSERT_NE(alpha, nullptr);
	EXPECT_EQ(alpha->Value, STagValue::FromBool(bAlpha));
	EXPECT_TRUE(Result.SubEntries.empty());
	EXPECT_FALSE(Result.ContentHash.has_value()) << "the directory and the PNG's start: nothing hashed";
}

void AppendBe32 (std::vector<uint8>& Out, uint32 Value)
{
	Out.insert(Out.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) });
}

// A paletted PNG's header whose PLTE and tRNS follow a tEXt chunk of PaddingBytes (stb reads but never checks chunk CRCs).
std::vector<uint8> PalettedPng (uint32 Width, uint32 Height, uint32 PaddingBytes)
{
	std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	const auto chunk = [&] (const char* Type, std::span<const uint8> Data)
	{
		AppendBe32(png, static_cast<uint32>(Data.size()));
		png.insert(png.end(), Type, Type + 4);
		png.insert(png.end(), Data.begin(), Data.end());
		AppendBe32(png, 0u);
	};
	std::vector<uint8> ihdr;
	AppendBe32(ihdr, Width);
	AppendBe32(ihdr, Height);
	ihdr.insert(ihdr.end(), { 8u, 3u, 0u, 0u, 0u });
	chunk("IHDR", ihdr);
	chunk("tEXt", std::vector<uint8>(PaddingBytes, uint8('a')));
	const uint8 palette[] = { 255u, 0u, 0u };
	chunk("PLTE", palette);
	const uint8 transparency[] = { 128u };
	chunk("tRNS", transparency);
	chunk("IDAT", {});
	return png;
}


// A build context over Source for a Translate step: what it reports and reads.
class CTranslateContext final : public IBuildContext
{
public:
	explicit CTranslateContext (std::vector<uint8> InSource)
		: Source(std::move(InSource))
	{
		Asset.Id = SAssetId { *SGuid::Parse("5a1b2c3d4e5f4a6b8c7d9e0f1a2b3c4d"), 0u };
		Asset.Id64 = MakeAssetId64(Asset.Id);
		Asset.MountPath = FStringView("/Project/Камінь.kra");
		Asset.AssetType = EAssetTypeIndex::Texture;
	}

	virtual std::span<const uint8> ReadSource () override { return Source; }

	virtual EInputResult ReadInputFile (FStringView, std::vector<uint8>&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual EInputResult GetUpstream (const SAssetId&, FStringView, SBlobView&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual EInputResult GetConfig (FStringView, FStringView, FString&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual reflect::TypeId GetType (FStringView) override
	{
		++OtherInputs;
		return reflect::InvalidTypeId;
	}

	virtual SAssetId ResolvePath (FStringView, FStringView) override
	{
		++OtherInputs;
		return SAssetId {};
	}

	virtual uint32 AddReference (const SAssetId&, EDepFlags, FStringView) override
	{
		++OtherInputs;
		return 0u;
	}

	virtual bool PeekForValidation (FStringView, std::vector<uint8>&) override
	{
		++OtherInputs;
		return false;
	}

	virtual void* AllocScratch (size_t, size_t) override { return nullptr; }
	virtual const STargetView& GetTarget () const override { return Target; }
	virtual void Report (const SDiagnostic& Diagnostic) override { Diagnostics.push_back(Diagnostic); }
	virtual bool IsCancelled () const override { return false; }
	virtual const SBuildAssetInfo& GetAsset () const override { return Asset; }

	virtual EInputResult GetIntermediate (FStringView, SBlobView& Out) override
	{
		++OtherInputs;
		Out = SBlobView {};
		return EInputResult::Missing;
	}

	virtual bool GetSubAssetRemap (FStringView, SAssetId& Out, EAssetTypeIndex& OutAssetType) override
	{
		Out = SAssetId {};
		OutAssetType = EAssetTypeIndex::Invalid;
		return false;
	}

	virtual EInputResult RunTool (const SToolRequest&, SToolResult&) override
	{
		++OtherInputs;
		return EInputResult::Missing;
	}

	virtual bool HasTranslate () const override { return true; }

	std::vector<uint8> Source;
	SBuildAssetInfo Asset;
	STargetView Target { "D3D12", "Win64-D3D12" };
	std::vector<SDiagnostic> Diagnostics;
	uint32 OtherInputs = 0u;
};


EBuildResult Translate (CTranslateContext& Context, SBuildOutputs& Out)
{
	const IAssetImporter* const importer = FindAssetImporter("Texture.Krita");
	EXPECT_NE(importer, nullptr);
	return importer != nullptr ? importer->Translate(Context, SResolvedSettings {}, Out) : EBuildResult::Failed;
}
}


TEST(KritaImporterTest, KraAndOraAreClaimedByTextureKritaWithTheTextureSettingsAndItsTranslateStep)
{
	const SImporterDesc* const krita = FindImporter("Texture.Krita");
	ASSERT_NE(krita, nullptr);
	EXPECT_TRUE(krita->bAvailable);
	EXPECT_EQ(FindImporterForFile("Камінь.kra"), krita);
	EXPECT_EQ(FindImporterForFile("Камінь.ORA"), krita);
	EXPECT_EQ(krita->GetSettings(), FindImporter("Texture")->GetSettings());
	EXPECT_EQ(GetTranslateBuilder(*krita), FStringView(KritaTranslateBuilderName));
	EXPECT_NE(FindBuilder(KritaTranslateBuilderName), nullptr) << "Assets/BuilderVersions.inl has its row";
	EXPECT_TRUE(GetExternalTool(*krita).IsEmpty());
}

TEST(KritaImporterTest, AnalyzeGivesTheMergedPngsHeaderFactsHoweverItIsStored)
{
	const CImporterTree tree("Krita tags");
	const std::vector<uint8> little = Png(30u, 20u, 1u);
	const std::vector<uint8> big = Png(256u, 200u, 2u);   // over 64 KiB: the bounded inflate's buffer limit
	// A Krita archive whose mergedimage.png is Image in Encoding after EmptyBlocks empty stored blocks (a sync flush's).
	const auto kraAfter = [] (const std::vector<uint8>& Image, test::EZipEncoding Encoding, uint32 EmptyBlocks)
	{
		test::SZipSpec spec;
		spec.Entries = test::MakeKraEntries(std::span<const uint8>(Image), Encoding);
		spec.Entries[4].LeadingEmptyBlocks = EmptyBlocks;
		return test::MakeZip(spec);
	};
	const struct
	{
		const char* Name;
		std::vector<uint8> Bytes;
		int64 Width;
		int64 Height;
	} cases[] = {
		{ "Stored.kra", test::MakeKra(little, test::EZipEncoding::Stored), 30, 20 },
		{ "Blocks.kra", test::MakeKra(little, test::EZipEncoding::StoredBlocks), 30, 20 },
		{ "Huffman.kra", test::MakeKra(little, test::EZipEncoding::FixedHuffman), 30, 20 },
		{ "Великий.kra", test::MakeKra(big, test::EZipEncoding::FixedHuffman), 256, 200 },
		{ "Великий stored.kra", test::MakeKra(big, test::EZipEncoding::StoredBlocks), 256, 200 },
		{ "Mixed.kra", test::MakeKra(big, test::EZipEncoding::HuffmanThenStored), 256, 200 },   // a stored block across 96 KiB
		{ "Sync flush.kra", kraAfter(little, test::EZipEncoding::StoredBlocks, 1u), 30, 20 },   // an empty first block
		{ "Empty blocks.kra", kraAfter(big, test::EZipEncoding::StoredBlocks, 60000u), 256, 200 },   // undecided: read whole
		{ "Image.ora", test::MakeOra(little, test::EZipEncoding::FixedHuffman), 30, 20 },
	};
	for (const auto& c : cases)
	{
		SCOPED_TRACE(c.Name);
		tree.WriteBinary(c.Name, c.Bytes);
		const SAnalyzeResult result = tree.Analyze(c.Name);
		ExpectTags(result, c.Width, c.Height, 4, true);
		EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	}

	// A ZIP64 end record with extensible data behind a 65535-byte comment: it starts before the first tail, so the tail is read
	// twice more (the record, then its directory).
	{
		SCOPED_TRACE("Zip64 behind a comment.kra");
		test::SZipSpec spec;
		spec.Entries = test::MakeKraEntries(std::span<const uint8>(little), test::EZipEncoding::FixedHuffman);
		spec.bZip64End = true;
		spec.Zip64ExtensibleBytes = 1u;
		spec.Comment.assign(65535u, uint8('c'));
		tree.WriteBinary("Zip64 behind a comment.kra", test::MakeZip(spec));
		const SAnalyzeResult result = tree.Analyze("Zip64 behind a comment.kra");
		ExpectTags(result, 30, 20, 4, true);
		EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	}

	// A paletted PNG whose PLTE and tRNS follow 100 KiB of text: past the prefix, so the entry is read whole.
	tree.WriteBinary(
		"Paletted.kra", test::MakeKra(PalettedPng(7u, 9u, 100u * 1024u), test::EZipEncoding::FixedHuffman));
	ExpectTags(tree.Analyze("Paletted.kra"), 7, 9, 4, true);
}

TEST(KritaImporterTest, AWholeArchiveWithoutAMergedImageIsImp011AndADamagedOneFails)
{
	const CImporterTree tree("Krita faults");
	const std::vector<uint8> png = Png(8u, 8u, 3u);
	test::SZipSpec none;
	none.Entries = test::MakeKraEntries(std::nullopt);
	tree.WriteBinary("None.kra", test::MakeZip(none));
	const SAnalyzeResult missing = tree.Analyze("None.kra");
	EXPECT_EQ(missing.Status, EImportStatus::AnalyzeFailed);
	EXPECT_EQ(missing.Type, reflect::core_types::Get().Texture);
	ASSERT_EQ(missing.Diagnostics.size(), 1u) << DescribeDiagnostics(missing).CStr();
	EXPECT_EQ(missing.Diagnostics[0].Code, Imp011);
	EXPECT_TRUE(missing.Diagnostics[0].Message.Contains("mergedimage.png")) << missing.Diagnostics[0].Message.CStr();
	EXPECT_TRUE(missing.Diagnostics[0].Message.Contains("save it again from Krita"))
		<< missing.Diagnostics[0].Message.CStr();
	EXPECT_FALSE(missing.bSourceChanged);

	const std::vector<uint8> kra = test::MakeKra(png);
	test::SZipSpec twice;
	twice.Entries = test::MakeKraEntries(std::span<const uint8>(png));
	twice.Entries.push_back(twice.Entries[4]);
	test::SZipSpec mismatched;
	mismatched.Entries = test::MakeKraEntries(std::span<const uint8>(png));
	mismatched.Entries[4].LocalName = FString("mergedimage.pnG");
	// About 1 KB of deflate data (a PNG signature, then 600 copies of 258 bytes) whose directory claims 1 GiB: refused from
	// the sizes, before the 1 GiB the whole-entry read would allocate.
	test::SZipSpec claims;
	claims.Entries = test::MakeKraEntries(std::span<const uint8>(png));
	{
		std::vector<test::SDeflateToken> tokens;
		std::vector<uint8> bytes(png.begin(), png.begin() + 8);
		for (const uint8 byte : bytes)
		{
			tokens.push_back({ byte, 0u, 0u });
		}
		for (uint32 i = 0u; i < 600u; ++i)
		{
			tokens.push_back({ 0u, 258u, 1u });
			bytes.insert(bytes.end(), 258u, bytes.back());
		}
		claims.Entries[4].Bytes = bytes;
		claims.Entries[4].Encoding = test::EZipEncoding::FixedHuffman;
		claims.Entries[4].RawData = test::DeflateFixedBlock(tokens, true);
		claims.Entries[4].CentralUncompressedSize = ZipEntryMaxBytes;
	}
	// A stored merged image whose directory says 100000 bytes more than its data holds: refused from the sizes, as the
	// extraction refuses it (the cross-piece fix formats-1; at 290572ee its prefix was the data's bytes, and it was Analyzed).
	test::SZipSpec storedSizes;
	storedSizes.Entries = test::MakeKraEntries(std::span<const uint8>(png), test::EZipEncoding::Stored);
	storedSizes.Entries[4].CentralUncompressedSize = png.size() + 100000u;
	// The second merged image hidden from the count: the end record counts one record less than the directory holds.
	std::vector<uint8> undercounted = test::MakeZip(twice);
	undercounted[undercounted.size() - 22u + 8u] = static_cast<uint8>(twice.Entries.size() - 1u);
	undercounted[undercounted.size() - 22u + 10u] = static_cast<uint8>(twice.Entries.size() - 1u);
	const struct
	{
		const char* Name;
		std::vector<uint8> Bytes;
		const char* Damage;
	} damaged[] = {
		{
			"Cut.kra", std::vector<uint8>(kra.begin(), kra.begin() + static_cast<ptrdiff_t>(kra.size() / 2u)),
			"no zip end record"
		},
		{ "Twice.kra", test::MakeZip(twice), "2 entries named mergedimage.png" },
		{ "Twice counted once.kra", undercounted, "past the 6 records its end record counts" },
		{ "Mismatched.kra", test::MakeZip(mismatched), "does not match the central directory" },
		{ "Claims 1 GiB.kra", test::MakeZip(claims), "the central directory's sizes are damaged" },
		{ "Stored sizes differ.kra", test::MakeZip(storedSizes), "stored entry 'mergedimage.png' is" },
		{ "Text.kra", std::vector<uint8>(64u, uint8('t')), "no zip end record" },
	};
	for (const auto& c : damaged)
	{
		SCOPED_TRACE(c.Name);
		tree.WriteBinary(c.Name, c.Bytes);
		const SAnalyzeResult result = tree.Analyze(c.Name);
		EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
		ASSERT_EQ(CountDiagnostics(result, ESeverity::Error, 0u), 1u) << DescribeDiagnostics(result).CStr();
		EXPECT_NE(FindDiagnostic(result, "the archive is damaged"), nullptr) << DescribeDiagnostics(result).CStr();
		EXPECT_NE(FindDiagnostic(result, c.Damage), nullptr) << DescribeDiagnostics(result).CStr();
		EXPECT_FALSE(result.bSourceChanged) << "a stable stat: damaged, not changing";
	}

	// An empty merged image, stored and deflated, after a deflated mimetype: the text names the empty entry, never the
	// failure reason the mimetype's inflate left on the thread ("zlib corrupt", the reset before each inflate).
	for (const test::EZipEncoding encoding : { test::EZipEncoding::Stored, test::EZipEncoding::FixedHuffman })
	{
		SCOPED_TRACE(static_cast<int>(encoding));
		test::SZipSpec empty;
		empty.Entries = test::MakeKraEntries(std::span<const uint8>(), encoding);
		empty.Entries[0].Encoding = test::EZipEncoding::FixedHuffman;
		tree.WriteBinary("Empty merged.kra", test::MakeZip(empty));
		const SAnalyzeResult result = tree.Analyze("Empty merged.kra");
		EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
		ASSERT_EQ(CountDiagnostics(result, ESeverity::Error, 0u), 1u) << DescribeDiagnostics(result).CStr();
		EXPECT_NE(FindDiagnostic(result, "the archive is damaged: its mergedimage.png holds no bytes"), nullptr)
			<< DescribeDiagnostics(result).CStr();
		EXPECT_EQ(FindDiagnostic(result, "zlib corrupt"), nullptr) << DescribeDiagnostics(result).CStr();
	}
}

// A merged image past decision 5's cap, as the directory says - 1 GiB + 1 claimed by a stored entry, and by a deflated one with
// more data than the ratio check needs (about 1 MB: a stream of a PNG, then padding) - is refused at Analyze as the extraction
// would refuse it (the cross-piece fix formats-1): AnalyzeFailed with one code-0 error naming the cap, not "the archive is
// damaged", and no change of the file. (Seen failing at 290572ee: both were Analyzed with the PNG's header, for a Translate
// whose extraction refuses them; with the zip reader fixed and the importer not, both read "the archive is damaged: ...".)
TEST(KritaImporterTest, AMergedImagePastTheCapIsRefusedAtAnalyzeNamingTheCapNotAsDamage)
{
	const CImporterTree tree("Krita too large");
	const std::vector<uint8> png = Png(256u, 200u, 5u);   // past the bounded inflate's buffer: its limit ends the prefix
	test::SZipSpec stored;
	stored.Entries = test::MakeKraEntries(std::span<const uint8>(png), test::EZipEncoding::Stored);
	stored.Entries[4].CentralUncompressedSize = ZipEntryMaxBytes + 1u;
	test::SZipSpec deflated;
	deflated.Entries = test::MakeKraEntries(std::span<const uint8>(png), test::EZipEncoding::StoredBlocks);
	std::vector<uint8> data = test::Deflate(png, test::EZipEncoding::StoredBlocks);
	data.resize(1100000u, uint8 { 0u });   // (1 GiB + 1) / ZipDeflateMaxRatio is 1040403 bytes: the ratio admits the claim
	deflated.Entries[4].RawData = std::move(data);
	deflated.Entries[4].CentralUncompressedSize = ZipEntryMaxBytes + 1u;
	const struct
	{
		const char* Name;
		std::vector<uint8> Bytes;
	} cases[] = {
		{ "Stored 1 GiB.kra", test::MakeZip(stored) },
		{ "Deflated 1 GiB.kra", test::MakeZip(deflated) },
	};
	for (const auto& c : cases)
	{
		SCOPED_TRACE(c.Name);
		tree.WriteBinary(c.Name, c.Bytes);
		const SAnalyzeResult result = tree.Analyze(c.Name);
		EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
		EXPECT_EQ(CountDiagnostics(result, ESeverity::Error, 0u), 1u) << DescribeDiagnostics(result).CStr();
		EXPECT_NE(FindDiagnostic(result, "the archive's mergedimage.png is too large to extract"), nullptr)
			<< DescribeDiagnostics(result).CStr();
		EXPECT_NE(FindDiagnostic(result, "FRT extracts at most 1024 MiB"), nullptr)
			<< DescribeDiagnostics(result).CStr();
		EXPECT_EQ(FindDiagnostic(result, "the archive is damaged"), nullptr) << DescribeDiagnostics(result).CStr();
		EXPECT_FALSE(result.bSourceChanged);
	}
}

// By hand (DISABLED_: about 1 GiB on disk under %TEMP% and 3 GiB of memory): a merged image at the cap whose deflate data
// passes 1 GiB - incompressible, so stored blocks, 5 bytes more each 65535 - and whose header needs more than the prefix (a
// paletted PNG whose PLTE and tRNS follow nearly 1 GiB of text) takes Analyze's whole-entry read, which refuses what the
// extraction refuses and nothing more (the cross-piece review's formats-1, CheckZipEntryExtractable): Analyzed with its tags,
// as its Translate's extraction admits it. (Seen failing at 7941c5a3, whose whole-entry read capped the compressed size at
// 1 GiB too: AnalyzeFailed, "the archive's mergedimage.png is too large to extract".)
TEST(KritaImporterTest, DISABLED_AMergedImageAtTheCapWhoseDataPassesOneGiBIsAnalyzed)
{
	const CImporterTree tree("Krita at the cap");
	const std::vector<uint8> png = PalettedPng(7u, 9u, static_cast<uint32>(ZipEntryMaxBytes - 85u));
	ASSERT_EQ(png.size(), size_t { ZipEntryMaxBytes });
	tree.WriteBinary("At the cap.kra", test::MakeKra(png, test::EZipEncoding::StoredBlocks));
	ExpectTags(tree.Analyze("At the cap.kra"), 7, 9, 4, true);
}

TEST(KritaImporterTest, AForeignMimetypeIsAWarningAndAMissingOneNothing)
{
	const CImporterTree tree("Krita mimetype");
	const std::vector<uint8> png = Png(8u, 8u, 4u);
	test::SZipSpec foreign;
	foreign.Entries =
		test::MakeKraEntries(std::span<const uint8>(png), test::EZipEncoding::StoredBlocks, "application/zip");
	foreign.Entries[0].Encoding = test::EZipEncoding::FixedHuffman;   // deflated, as some real files have it
	tree.WriteBinary("Foreign.kra", test::MakeZip(foreign));
	const SAnalyzeResult warned = tree.Analyze("Foreign.kra");
	ASSERT_EQ(warned.Status, EImportStatus::Analyzed) << DescribeDiagnostics(warned).CStr();
	ASSERT_EQ(warned.Diagnostics.size(), 1u) << DescribeDiagnostics(warned).CStr();
	EXPECT_EQ(warned.Diagnostics[0].Severity, ESeverity::Warning);
	EXPECT_TRUE(warned.Diagnostics[0].Message.Contains("not a Krita or OpenRaster file"))
		<< warned.Diagnostics[0].Message.CStr();

	// A mimetype FRT cannot read (encrypted, or method 12) is no damage either: the same warning, and the merged image read.
	for (const bool bEncrypted : { true, false })
	{
		const char* const name = bEncrypted ? "Encrypted mimetype.kra" : "Bzip2 mimetype.kra";
		SCOPED_TRACE(name);
		test::SZipSpec unreadable;
		unreadable.Entries = test::MakeKraEntries(std::span<const uint8>(png));
		ASSERT_EQ(unreadable.Entries[0].Name, "mimetype");
		if (bEncrypted)
		{
			unreadable.Entries[0].ExtraFlags = 0x0001u;
		}
		else
		{
			unreadable.Entries[0].Method = uint16 { 12u };
		}
		tree.WriteBinary(name, test::MakeZip(unreadable));
		const SAnalyzeResult result = tree.Analyze(name);
		ExpectTags(result, 8, 8, 4, true);
		ASSERT_EQ(result.Diagnostics.size(), 1u) << DescribeDiagnostics(result).CStr();
		EXPECT_EQ(result.Diagnostics[0].Severity, ESeverity::Warning);
		EXPECT_TRUE(result.Diagnostics[0].Message.Contains("not a Krita or OpenRaster file"))
			<< result.Diagnostics[0].Message.CStr();
		EXPECT_TRUE(result.Diagnostics[0].Message.Contains(bEncrypted ? "encrypted" : "method 12"))
			<< result.Diagnostics[0].Message.CStr();
	}

	test::SZipSpec none;
	none.Entries = test::MakeKraEntries(std::span<const uint8>(png), test::EZipEncoding::StoredBlocks, "");
	tree.WriteBinary("No mimetype.kra", test::MakeZip(none));
	const SAnalyzeResult quiet = tree.Analyze("No mimetype.kra");
	ASSERT_EQ(quiet.Status, EImportStatus::Analyzed) << DescribeDiagnostics(quiet).CStr();
	EXPECT_TRUE(quiet.Diagnostics.empty()) << DescribeDiagnostics(quiet).CStr();
}

#if FRT_WITH_DEV_TOOLS
namespace
{
std::vector<uint8> GRewrite;
bool GRewritten = false;

void RewriteBeforeTheSecondRead (const std::filesystem::path& File, uint32 Read)
{
	if (Read == 1u && !GRewritten)
	{
		GRewritten = platform::WriteFileBytes(File, GRewrite);
	}
}
}
#endif

// Decision 6: the ranged-read helper stats before and after; a file rewritten between its reads is changing, not damaged.
TEST(KritaImporterTest, AFileRewrittenBetweenTheTailReadAndTheEntryReadGivesBSourceChanged)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the ranged-read helper's test callback is a dev seam";
#else
	const CImporterTree tree("Krita rewritten");
	const std::vector<uint8> a = test::MakeKra(Png(16u, 16u, 5u));
	GRewrite = test::MakeKra(Png(32u, 24u, 6u));
	GRewritten = false;
	tree.WriteBinary("Камінь.kra", a);
	importers::SetKritaReadHookForTest(&RewriteBeforeTheSecondRead);
	const SAnalyzeResult result = tree.Analyze("Камінь.kra");
	importers::SetKritaReadHookForTest(nullptr);
	ASSERT_TRUE(GRewritten);
	EXPECT_TRUE(result.bSourceChanged);
	EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
	EXPECT_NE(FindDiagnostic(result, "changed while it was read"), nullptr) << DescribeDiagnostics(result).CStr();
	ExpectTags(tree.Analyze("Камінь.kra"), 32, 24, 4, true);   // read again once it settles: the new file
#endif
}

// Decision 6 through the registry and the watcher: a torn save held past the settle window is a damaged archive until the
// rest lands, and then the record recovers with no problem left.
TEST(KritaImporterTest, AHalfWrittenKraHeldPastTheSettleWindowFailsAndRecoversWhenTheRestLands)
{
	const test::rules::CRulesTree tree("Krita torn");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	const std::filesystem::path file = tree.Tree.ProjectContent() / "Текстури" / "Камінь.kra";
	std::error_code ec;
	std::filesystem::create_directories(file.parent_path(), ec);
	ASSERT_TRUE(platform::WriteFileBytes(file, test::MakeKra(Png(16u, 16u, 7u))));
	const std::vector<uint8> b = test::MakeKra(Png(48u, 40u, 8u), test::EZipEncoding::FixedHuffman);

	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SFileWatcherSettings settings;   // the default settle window, 200 ms
	CFileWatcherService watcher(settings);
	const std::shared_ptr<const CMountTable> mounts = std::make_shared<const CMountTable>(tree.Resolve());
	for (const SMount& mount : mounts->GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
		watcher.AddMount(mount.RulesFile.parent_path());
	}
	SAssetRegistryDesc desc;
	desc.Mounts = mounts;
	desc.Pool = &pool;
	desc.Watcher = &watcher;
	desc.bLoadSnapshots = false;
	CAssetRegistry registry(std::move(desc));
	struct SShutDown
	{
		CAssetRegistry& Registry;
		~SShutDown () { Registry.ShutDown(); }
	} shutDown { registry };
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	const std::filesystem::path content = tree.Tree.ProjectContent();
	// What a host's frames do: the watcher's pump tells the registry what settled, the registry's commits it.
	const auto frames = [&] (std::chrono::milliseconds For)
	{
		const auto end = std::chrono::steady_clock::now() + For;
		while (std::chrono::steady_clock::now() < end)
		{
			watcher.Pump();
			pool.PumpCompletions();
			registry.Pump();
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	};
	constexpr FStringView path = "/Project/Текстури/Камінь.kra";
	const auto status = [&] ()
	{
		const CRegistryView& view = registry.Live();
		const std::optional<SRecordId> record = view.FindByPath(path);
		return record ? GetTables(view).Assets.ImportStatus[record->Value] : EImportStatus::NotAnalyzed;
	};
	const auto problems = [&] ()
	{
		std::vector<SDiagnostic> found;
		registry.Live().ForEachProblem([&] (FStringView Subject, EProblemSource, const SDiagnostic& Diagnostic)
		{
			if (Subject == path)
			{
				found.push_back(Diagnostic);
			}
		});
		return found;
	};
	const auto width = [&] ()
	{
		const CRegistryView& view = registry.Live();
		const std::optional<SRecordId> record = view.FindByPath(path);
		STagValue value;
		return record && view.GetTag(*record, "Width", value) ? value.AsInt64() : int64 { -1 };
	};
	ASSERT_EQ(status(), EImportStatus::Analyzed);
	EXPECT_EQ(width(), 16);

	// Half of B, held 600 ms: the watcher settles and the registry analyzes a stable, damaged archive.
	ASSERT_TRUE(platform::WriteFileBytes(file, std::span<const uint8>(b).first(b.size() / 2u)));
	frames(std::chrono::milliseconds(600));
	ASSERT_TRUE(watcher.Flush(content, 10.0));
	ASSERT_TRUE(registry.Flush(30.0));
	EXPECT_EQ(status(), EImportStatus::AnalyzeFailed);
	const std::vector<SDiagnostic> torn = problems();
	ASSERT_EQ(torn.size(), 1u);
	EXPECT_TRUE(torn[0].Message.Contains("the archive is damaged")) << torn[0].Message.CStr();

	// The rest lands: the record recovers with B's tags, and no problem is left.
	ASSERT_TRUE(platform::WriteFileBytes(file, b));
	frames(std::chrono::milliseconds(300));
	ASSERT_TRUE(watcher.Flush(content, 10.0));
	ASSERT_TRUE(registry.Flush(30.0));
	EXPECT_EQ(status(), EImportStatus::Analyzed);
	EXPECT_EQ(width(), 48);
	EXPECT_TRUE(problems().empty());
}

// Decision 8: the Translate step's one value, `Image`: the translated image's header (FromSettings) and the PNG as stored.
TEST(KritaImporterTest, TheTranslateWritesTheMergedPngAsTheImageValue)
{
	const std::vector<uint8> png = Png(40u, 30u, 9u);
	for (const test::EZipEncoding encoding :
		{ test::EZipEncoding::Stored, test::EZipEncoding::StoredBlocks, test::EZipEncoding::FixedHuffman })
	{
		CTranslateContext context(test::MakeKra(png, encoding));
		SBuildOutputs out;
		ASSERT_EQ(Translate(context, out), EBuildResult::Ok) << context.Diagnostics.size();
		ASSERT_EQ(out.Values.size(), 1u);
		EXPECT_EQ(out.Values[0].Name, FStringView(TranslatedImageValueName));
		const std::optional<STranslatedImage> image = ReadTranslatedImage(out.Values[0].Bytes);
		ASSERT_TRUE(image.has_value());
		EXPECT_EQ(image->Space, ETranslatedImageSpace::FromSettings);
		EXPECT_TRUE(std::equal(image->Image.begin(), image->Image.end(), png.begin(), png.end()))
			<< "the PNG byte for byte";
		EXPECT_EQ(context.OtherInputs, 0u) << "a Translate step reads its source alone";
		EXPECT_TRUE(context.Diagnostics.empty());
	}
}

// Decision 8, [13]: Analyze saw the merged image; the file was saved again without it before the Translate ran.
TEST(KritaImporterTest, AKraWhoseMergedImageVanishedSinceAnalyzeFailsTheTranslateWithImp011)
{
	const CImporterTree tree("Krita vanished");
	tree.WriteBinary("Камінь.kra", test::MakeKra(Png(8u, 8u, 10u)));
	ExpectTags(tree.Analyze("Камінь.kra"), 8, 8, 4, true);
	test::SZipSpec without;
	without.Entries = test::MakeKraEntries(std::nullopt);
	CTranslateContext vanished(test::MakeZip(without));
	SBuildOutputs out;
	EXPECT_EQ(Translate(vanished, out), EBuildResult::Failed);
	ASSERT_EQ(vanished.Diagnostics.size(), 1u);
	EXPECT_EQ(vanished.Diagnostics[0].Code, Imp011);
	EXPECT_EQ(vanished.Diagnostics[0].Severity, ESeverity::Error);
	EXPECT_TRUE(out.Values.empty());

	// A damaged archive, and a bad CRC: BUILD001.
	std::vector<uint8> broken = test::MakeKra(Png(8u, 8u, 11u), test::EZipEncoding::Stored);
	test::SZipSpec crc;
	crc.Entries = test::MakeKraEntries(Png(8u, 8u, 12u));
	crc.Entries[4].CentralCrc = 0x12345678u;
	for (std::vector<uint8> bytes : { std::vector<uint8>(broken.begin(), broken.end() - 30), test::MakeZip(crc) })
	{
		CTranslateContext damaged(std::move(bytes));
		SBuildOutputs none;
		EXPECT_EQ(Translate(damaged, none), EBuildResult::Failed);
		ASSERT_EQ(damaged.Diagnostics.size(), 1u);
		EXPECT_EQ(damaged.Diagnostics[0].Code, Build001);
		EXPECT_TRUE(none.Values.empty());
	}
}


namespace
{
SEffectiveFileSettings ResolveKra (
	FStringView Name,
	FStringView File,
	FStringView Rules,
	FStringView Meta,
	SAnalyzeResult& OutResult)
{
	const test::rules::CRulesTree tree(Name);
	tree.WriteEngineRules(
		"FormatVersion: 1\nPresets:\n  Texture/Color:  { ColorSpace: Srgb,   Mips: Box, Compression: None }\n"
		"  Texture/Normal: { ColorSpace: Normal, Mips: Box, Compression: None }\nRules:\n"
		"  - { Match: \"**/*.{png,jpg,jpeg,tga,bmp,psd,kra,ora}\", Preset: Texture/Color }\n");
	tree.WriteProjectRules(Rules);
	const std::filesystem::path path = tree.Tree.ProjectContent() / "T" / File.ToPath();
	std::error_code ec;
	std::filesystem::create_directories(path.parent_path(), ec);
	EXPECT_TRUE(platform::WriteFileBytes(path, test::MakeKra(Png(12u, 10u, 13u))));
	SMetaParseResult meta;
	SFileFacts facts;
	if (!Meta.IsEmpty())
	{
		const FString text = FString::Format("FormatVersion: 1\nGuid: 6e2f8b4c0d1e4a5f9a8b7c6d5e4f3a21\n{}", Meta);
		std::filesystem::path metaPath = path;
		metaPath += ".meta";
		EXPECT_TRUE(platform::WriteFileBytes(metaPath, text.AsBytes()));
		ParseMeta(text, meta);
		facts.Meta = &meta.Meta;
	}
	const CMountTable mounts = tree.Resolve();
	CRulesEngine engine(mounts, {});
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const SScanScope> scope = engine.OpenScope("/Project", diagnostics);
	EXPECT_NE(scope, nullptr) << test::rules::DescribeDiagnostics(diagnostics).CStr();
	if (scope == nullptr)
	{
		return {};
	}
	const FString mountPath = FString::Format("/Project/T/{}", File);
	SEffectiveFileSettings settings = engine.ResolveFile(*scope, mountPath.View(), facts);
	const std::optional<SAnalyzeInput> input = SAnalyzeInput::FromMount(*mounts.Find("Project"), mountPath.View());
	EXPECT_TRUE(input.has_value());
	if (input.has_value())
	{
		(void)AnalyzeFile(*input, settings, OutResult);
	}
	return settings;
}
}


// Decision 12: Texture's settings, presets and variants apply to a `.kra` as to a `.png`.
TEST(KritaImporterTest, ThePresetsAndVariantsApplyAsToAPng)
{
	SAnalyzeResult normal;
	const SEffectiveFileSettings normalSettings = ResolveKra(
		"Krita preset", "Rock_n.kra", "FormatVersion: 1\nRules:\n  - { Match: \"*_n.*\", Preset: Texture/Normal }\n",
		"", normal);
	EXPECT_EQ(normalSettings.Importer, FindImporter("Texture.Krita"));
	EXPECT_EQ(FindSettingValue(normalSettings.Settings, "ColorSpace"), "Normal")
		<< "Rock_n.kra matches *_n.* like Rock_n.png";
	EXPECT_EQ(normal.Status, EImportStatus::Analyzed) << DescribeDiagnostics(normal).CStr();

	SAnalyzeResult variants;
	(void)ResolveKra("Krita variants", "Rock.ora", "FormatVersion: 1\n", "Settings:\n  Variants: Linear\n", variants);
	ASSERT_EQ(variants.Status, EImportStatus::Analyzed) << DescribeDiagnostics(variants).CStr();
	ASSERT_EQ(variants.SubEntries.size(), 1u);
	EXPECT_EQ(variants.SubEntries[0].Label, "variant:Linear");
	std::vector<SBuildRequest> builds;
	GetImporterBuilds(*FindImporter("Texture.Krita"), variants, builds);
	ASSERT_EQ(builds.size(), 2u);
	EXPECT_EQ(builds[0].Builder, FStringView(TextureBuilderName));
	EXPECT_EQ(builds[0].SubId, 0u);
	EXPECT_EQ(builds[1].SubId, MakeSubId("variant:Linear"));
}
