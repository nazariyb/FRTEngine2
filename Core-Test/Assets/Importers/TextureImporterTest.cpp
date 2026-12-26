// The Texture importer's Analyze (E3, design §7.11): every image format the importer claims yields Width, Height,
// Channels and HasAlpha from its header alone - read through Platform/ and handed to stb as bytes - including a JPEG
// whose frame header and a paletted PNG whose palette lie past the 64 KiB prefix (read further up to a 16 MiB cap,
// and only for those two signatures), and a file stb cannot read is AnalyzeFailed with a code-0 error while its
// record keeps the texture type. Since M8: Settings.Variants declares one frt.Texture sub-asset `variant:<Space>` per
// listed colour space, in enum order, from a meta or a rule (decision 26), and a bad name fails Analyze with one error at
// Settings.Variants in the file that sets it; every texture setting is Analyze-relevant, so a rule or meta edit of
// ColorSpace (or of Variants) changes the AnalyzeStamp, and the importer's VersionGuid is M8's (decision 25). Its builds
// (M8 piece K8b, decision 22): the Texture builder for the image (SubId 0) and for each `variant:<Space>` sub-asset, through
// the importer and GetImporterBuilds alike, and no build for a sub-entry of another label.
#include <gtest/gtest.h>

#include <filesystem>
#include <system_error>
#include <vector>

#include "ImporterTestUtils.h"
#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/Meta/MetaFile.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/TextureBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::importers;


namespace
{
void AppendU32BE (std::vector<uint8>& Out, uint32 Value)
{
	for (int shift = 24; shift >= 0; shift -= 8)
	{
		Out.push_back(static_cast<uint8>(Value >> shift));
	}
}

void AppendU16LE (std::vector<uint8>& Out, uint32 Value)
{
	Out.push_back(static_cast<uint8>(Value));
	Out.push_back(static_cast<uint8>(Value >> 8u));
}

void AppendU32LE (std::vector<uint8>& Out, uint32 Value)
{
	AppendU16LE(Out, Value & 0xFFFFu);
	AppendU16LE(Out, Value >> 16u);
}

// A PNG chunk (stb reads but never checks the CRC; a zero one keeps the fixtures short).
void AppendPngChunk (std::vector<uint8>& Out, const char (&Type)[5], std::initializer_list<uint8> Data)
{
	AppendU32BE(Out, static_cast<uint32>(Data.size()));
	Out.insert(Out.end(), Type, Type + 4);
	Out.insert(Out.end(), Data.begin(), Data.end());
	AppendU32BE(Out, 0u);
}

// A paletted PNG's header: signature, IHDR, optional ancillary padding (a tEXt chunk of PaddingBytes before the
// palette), PLTE, optional tRNS, then the start of the image data.
std::vector<uint8> MakePalettedPngHeader (uint32 Width, uint32 Height, bool bTransparent, uint32 PaddingBytes = 0u)
{
	std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	std::vector<uint8> ihdr;
	AppendU32BE(ihdr, Width);
	AppendU32BE(ihdr, Height);
	ihdr.insert(ihdr.end(), { 8u, 3u, 0u, 0u, 0u });
	AppendU32BE(png, 13u);
	png.insert(png.end(), { 'I', 'H', 'D', 'R' });
	png.insert(png.end(), ihdr.begin(), ihdr.end());
	AppendU32BE(png, 0u);
	if (PaddingBytes > 0u)
	{
		AppendU32BE(png, PaddingBytes);
		png.insert(png.end(), { 't', 'E', 'X', 't' });
		png.insert(png.end(), PaddingBytes, uint8('a'));
		AppendU32BE(png, 0u);
	}
	AppendPngChunk(png, "PLTE", { 255u, 0u, 0u });
	if (bTransparent)
	{
		AppendPngChunk(png, "tRNS", { 128u });
	}
	AppendPngChunk(png, "IDAT", {});
	return png;
}

// An uncompressed 24- or 32-bit TGA header followed by its pixels.
std::vector<uint8> MakeTga (uint32 Width, uint32 Height, uint32 Bits)
{
	std::vector<uint8> tga = { 0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
	AppendU16LE(tga, Width);
	AppendU16LE(tga, Height);
	tga.push_back(static_cast<uint8>(Bits));
	tga.push_back(Bits == 32u ? 8u : 0u);
	tga.insert(tga.end(), static_cast<size_t>(Width) * Height * (Bits / 8u), uint8(0x7F));
	return tga;
}

// A 24-bit BMP (BITMAPINFOHEADER) with its pixel rows.
std::vector<uint8> MakeBmp (uint32 Width, uint32 Height)
{
	const uint32 rowBytes = (Width * 3u + 3u) & ~3u;
	const uint32 pixels = rowBytes * Height;
	std::vector<uint8> bmp = { 'B', 'M' };
	AppendU32LE(bmp, 54u + pixels);
	AppendU32LE(bmp, 0u);
	AppendU32LE(bmp, 54u);
	AppendU32LE(bmp, 40u);
	AppendU32LE(bmp, Width);
	AppendU32LE(bmp, Height);
	AppendU16LE(bmp, 1u);
	AppendU16LE(bmp, 24u);
	AppendU32LE(bmp, 0u);
	AppendU32LE(bmp, pixels);
	AppendU32LE(bmp, 2835u);
	AppendU32LE(bmp, 2835u);
	AppendU32LE(bmp, 0u);
	AppendU32LE(bmp, 0u);
	bmp.insert(bmp.end(), pixels, uint8(0x40));
	return bmp;
}

void ExpectTexture (const SAnalyzeResult& Result, int64 Width, int64 Height, int64 Channels, bool bAlpha)
{
	ASSERT_EQ(Result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(Result).CStr();
	EXPECT_EQ(Result.Type, reflect::core_types::Get().Texture);
	ASSERT_EQ(Result.Tags.size(), 4u);
	EXPECT_EQ(Result.Tags[0].Key, "Width");
	EXPECT_EQ(GetIntTag(Result.Tags, "Width"), Width);
	EXPECT_EQ(GetIntTag(Result.Tags, "Height"), Height);
	EXPECT_EQ(GetIntTag(Result.Tags, "Channels"), Channels);
	const STagDecl* alpha = FindTag(Result.Tags, "HasAlpha");
	ASSERT_NE(alpha, nullptr);
	EXPECT_EQ(alpha->Value, STagValue::FromBool(bAlpha));
	EXPECT_TRUE(Result.Diagnostics.empty()) << DescribeDiagnostics(Result).CStr();
	EXPECT_TRUE(Result.SubEntries.empty());
	EXPECT_TRUE(Result.Edges.empty());
	EXPECT_FALSE(Result.ContentHash.has_value());   // headers only: nothing hashed
}
}


TEST(TextureImporterTest, DemoImagesGiveTheirHeaderFacts)
{
	const CMountTable mounts = ResolveDemoMounts();
	ExpectTexture(AnalyzeAt(mounts, "/Project/Models/Cube/Cube_BaseColor.png"), 512, 512, 4, true);
	ExpectTexture(AnalyzeAt(mounts, "/Project/Models/Sponza/white.png"), 4, 4, 3, false);
	ExpectTexture(AnalyzeAt(mounts, "/Project/Models/Sponza/8773302468495022225.jpg"), 1024, 1024, 3, false);

	// DuckCM.png is paletted: 3 or 4 channels by its tRNS chunk, as stb counts them.
	const SAnalyzeResult duck = AnalyzeAt(mounts, "/Project/Models/Duck/DuckCM.png");
	ASSERT_EQ(duck.Status, EImportStatus::Analyzed) << DescribeDiagnostics(duck).CStr();
	EXPECT_EQ(GetIntTag(duck.Tags, "Width"), 512);
	EXPECT_EQ(GetIntTag(duck.Tags, "Height"), 512);
}

TEST(TextureImporterTest, PalettedPngCountsTransparencyAsAlpha)
{
	const CImporterTree tree("Paletted");
	tree.WriteBinary("Тексту́ри/opaque.png", MakePalettedPngHeader(7u, 9u, false));
	tree.WriteBinary("Тексту́ри/clear.png", MakePalettedPngHeader(7u, 9u, true));
	ExpectTexture(tree.Analyze("Тексту́ри/opaque.png"), 7, 9, 3, false);
	ExpectTexture(tree.Analyze("Тексту́ри/clear.png"), 7, 9, 4, true);
}

TEST(TextureImporterTest, TgaAndBmpHeadersAreRead)
{
	const CImporterTree tree("TgaBmp");
	tree.WriteBinary("rgba.tga", MakeTga(5u, 3u, 32u));
	tree.WriteBinary("rgb.tga", MakeTga(6u, 2u, 24u));
	tree.WriteBinary("image.bmp", MakeBmp(10u, 4u));
	ExpectTexture(tree.Analyze("rgba.tga"), 5, 3, 4, true);
	ExpectTexture(tree.Analyze("rgb.tga"), 6, 2, 3, false);
	ExpectTexture(tree.Analyze("image.bmp"), 10, 4, 3, false);
}

TEST(TextureImporterTest, JpegWhoseFrameHeaderLiesPastThePrefixIsReadFurther)
{
	const std::optional<std::vector<uint8>> jpeg = platform::ReadFileBytes(
		paths::GetEngineDir() / "Templates" / "Demo" / "Content" / "Models" / "Sponza" / "8773302468495022225.jpg");
	ASSERT_TRUE(jpeg.has_value());
	ASSERT_GE(jpeg->size(), 4u);

	// SOI, then two 60 KiB APP15 segments (stb skips application segments), then the rest of the file: its SOF
	// lands past the 64 KiB prefix.
	std::vector<uint8> padded = { 0xFF, 0xD8 };
	for (int i = 0; i < 2; ++i)
	{
		constexpr uint32 SegmentBytes = 60u * 1024u;
		padded.insert(
			padded.end(),
			{
				0xFF, 0xEF, static_cast<uint8>((SegmentBytes + 2u) >> 8u),
				static_cast<uint8>((SegmentBytes + 2u) & 0xFFu)
			});
		padded.insert(padded.end(), SegmentBytes, uint8(0x20));
	}
	padded.insert(padded.end(), jpeg->begin() + 2, jpeg->end());

	const CImporterTree tree("LateJpegHeader");
	tree.WriteBinary("late.jpeg", padded);
	ExpectTexture(tree.Analyze("late.jpeg"), 1024, 1024, 3, false);
}

TEST(TextureImporterTest, PalettedPngWhosePaletteLiesPastThePrefixIsReadFurther)
{
	const CImporterTree tree("LatePalette");
	tree.WriteBinary("late.png", MakePalettedPngHeader(3u, 5u, true, 300u * 1024u));
	ExpectTexture(tree.Analyze("late.png"), 3, 5, 4, true);
}

// A PNG's chunks are walked before stb reads its header: a length past the file's end and a critical chunk stb does not know
// are the record's error, by the chunk's name. The walk stops where stb's header scan does, so the image data's own length is
// the build's to refuse (TextureKernelTest), and the record keeps its facts.
TEST(TextureImporterTest, APngWhoseChunksPassTheFilesEndOrAreUnknownFailsNamingTheChunk)
{
	const CImporterTree tree("PngChunks");
	const std::vector<uint8> whole = MakePalettedPngHeader(3u, 5u, false);
	constexpr size_t afterIhdr = 8u + 8u + 13u + 4u;

	std::vector<uint8> past = whole;
	past[afterIhdr] = 0x7Fu;   // PLTE's length: 0x7F000003
	tree.WriteBinary("past.png", past);
	const SAnalyzeResult pastResult = tree.Analyze("past.png");
	EXPECT_EQ(pastResult.Status, EImportStatus::AnalyzeFailed);
	EXPECT_NE(FindDiagnostic(pastResult, "PNG chunk `PLTE` at byte 33 says 2130706435 bytes, 19 are left"), nullptr)
		<< DescribeDiagnostics(pastResult).CStr();

	std::vector<uint8> unknown = whole;
	std::vector<uint8> chunk;
	AppendPngChunk(chunk, "QuIZ", { 1u, 2u });
	unknown.insert(unknown.begin() + afterIhdr, chunk.begin(), chunk.end());
	tree.WriteBinary("unknown.png", unknown);
	const SAnalyzeResult unknownResult = tree.Analyze("unknown.png");
	EXPECT_EQ(unknownResult.Status, EImportStatus::AnalyzeFailed);
	EXPECT_NE(FindDiagnostic(unknownResult, "PNG chunk `QuIZ` at byte 33 is critical and unknown"), nullptr)
		<< DescribeDiagnostics(unknownResult).CStr();

	std::vector<uint8> data = whole;
	data[data.size() - 12u] = 0x40u;   // IDAT, the last chunk: 1 GiB
	tree.WriteBinary("data.png", data);
	ExpectTexture(tree.Analyze("data.png"), 3, 5, 3, false);
}

// What no longer read could change is said at once, of a file larger than the read's cap too, by the chunk's name and with the
// bytes the file has left - not the bytes read of it; a chunk that ends inside the file and past the cap is the cap's failure.
TEST(TextureImporterTest, ALargePngsBadChunkIsNamedAndNotTakenForAFarHeader)
{
	constexpr uint32 paddingBytes = 17u * 1024u * 1024u;
	const CImporterTree tree("LargePngChunks");
	const std::vector<uint8> whole = MakePalettedPngHeader(3u, 5u, false, paddingBytes);
	constexpr size_t afterIhdr = 8u + 8u + 13u + 4u;

	std::vector<uint8> past = whole;
	past[afterIhdr] = 0x7Fu;   // the padding's length: about 2 GiB
	tree.WriteBinary("past.png", past);
	const SAnalyzeResult pastResult = tree.Analyze("past.png");
	EXPECT_EQ(pastResult.Status, EImportStatus::AnalyzeFailed);
	const FString text = FString::Format(
		"PNG chunk `tEXt` at byte 33 says {} bytes, {} are left", 0x7F000000u | paddingBytes,
		past.size() - afterIhdr - 8u);
	EXPECT_NE(FindDiagnostic(pastResult, text.View()), nullptr) << DescribeDiagnostics(pastResult).CStr();

	std::vector<uint8> unknown = whole;
	std::vector<uint8> chunk;
	AppendPngChunk(chunk, "QuIZ", { 1u, 2u });
	unknown.insert(unknown.begin() + afterIhdr, chunk.begin(), chunk.end());
	tree.WriteBinary("unknown.png", unknown);
	const SAnalyzeResult unknownResult = tree.Analyze("unknown.png");
	EXPECT_EQ(unknownResult.Status, EImportStatus::AnalyzeFailed);
	EXPECT_NE(FindDiagnostic(unknownResult, "PNG chunk `QuIZ` at byte 33 is critical and unknown"), nullptr)
		<< DescribeDiagnostics(unknownResult).CStr();

	tree.WriteBinary("far.png", whole);
	const SAnalyzeResult farResult = tree.Analyze("far.png");
	EXPECT_EQ(farResult.Status, EImportStatus::AnalyzeFailed);
	EXPECT_NE(FindDiagnostic(farResult, "at most 16 MiB"), nullptr) << DescribeDiagnostics(farResult).CStr();
}

// The longer read stops at 16 MiB: a JPEG whose SOF lies beyond is a failure that says why, and a file without a
// JPEG or PNG signature is never read past its prefix (a large misnamed file fails like a small one).
TEST(TextureImporterTest, LongerReadsStopAtTheCap)
{
	std::vector<uint8> jpeg = { 0xFF, 0xD8 };
	constexpr uint32 SegmentBytes = 0xFFF0u;
	while (jpeg.size() < 17u * 1024u * 1024u)
	{
		jpeg.insert(
			jpeg.end(),
			{
				0xFF, 0xEF, static_cast<uint8>((SegmentBytes + 2u) >> 8u),
				static_cast<uint8>((SegmentBytes + 2u) & 0xFFu)
			});
		jpeg.insert(jpeg.end(), SegmentBytes, uint8(0x20));
	}
	std::vector<uint8> misnamed(2u * 1024u * 1024u, uint8(0x5A));

	const CImporterTree tree("HeaderCap");
	tree.WriteBinary("huge.jpg", jpeg);
	tree.WriteBinary("archive.png", misnamed);
	const SAnalyzeResult huge = tree.Analyze("huge.jpg");
	EXPECT_EQ(huge.Status, EImportStatus::AnalyzeFailed);
	ASSERT_EQ(CountDiagnostics(huge, ESeverity::Error, 0u), 1u) << DescribeDiagnostics(huge).CStr();
	EXPECT_NE(FindDiagnostic(huge, "at most 16 MiB"), nullptr) << DescribeDiagnostics(huge).CStr();

	const SAnalyzeResult archive = tree.Analyze("archive.png");
	EXPECT_EQ(archive.Status, EImportStatus::AnalyzeFailed);
	ASSERT_EQ(CountDiagnostics(archive, ESeverity::Error, 0u), 1u) << DescribeDiagnostics(archive).CStr();
	EXPECT_NE(FindDiagnostic(archive, "cannot read the image's header"), nullptr)
		<< DescribeDiagnostics(archive).CStr();
}

TEST(TextureImporterTest, UnreadableImageFailsAndKeepsTheTextureType)
{
	const CImporterTree tree("Unreadable");
	tree.Write("broken.png", "this is not an image");
	tree.Write("empty.jpg", "");

	for (const FStringView file : { FStringView("broken.png"), FStringView("empty.jpg") })
	{
		const SAnalyzeResult result = tree.Analyze(file);
		EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
		EXPECT_EQ(result.Type, reflect::core_types::Get().Texture);
		EXPECT_TRUE(result.Tags.empty());
		ASSERT_EQ(result.Diagnostics.size(), 1u) << DescribeDiagnostics(result).CStr();
		const SDiagnostic& error = result.Diagnostics[0];
		EXPECT_EQ(error.Severity, ESeverity::Error);
		EXPECT_EQ(error.Code, 0u);
		EXPECT_EQ(error.Subject, CImporterTree::MountPath(file));
		EXPECT_EQ(error.File, FString::Format("Content/{}", file));
		EXPECT_FALSE(result.bSourceChanged);
	}
}

TEST(TextureImporterTest, MissingFileFailsWithAReason)
{
	const CImporterTree tree("Missing");
	const SAnalyzeResult result = tree.Analyze("gone.png");
	EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
	ASSERT_EQ(CountDiagnostics(result, ESeverity::Error, 0u), 1u) << DescribeDiagnostics(result).CStr();
	EXPECT_NE(FindDiagnostic(result, "cannot open"), nullptr);
}


// ---------------- Settings since M8 (decisions 25, 26) ----------------


namespace
{
constexpr FStringLiteral MetaHead = "FormatVersion: 1\nGuid: 6e2f8b4c0d1e4a5f9a8b7c6d5e4f3a21\n";


// A rules engine over a tree with a PNG at /Project/T/Rock.png, its meta (when Meta is not empty: its Settings block),
// and Rules as the project's rule file; the file's effective settings as a scan resolves them.
struct SResolvedTexture
{
	SEffectiveFileSettings Settings;
	SAnalyzeResult Result;
	uint64 Stamp = 0u;
};


SResolvedTexture ResolveAndAnalyze (FStringView Name, FStringView Rules, FStringView Meta)
{
	const test::rules::CRulesTree tree(Name);
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(Rules);
	const std::filesystem::path png = tree.Tree.ProjectContent() / "T" / "Rock.png";
	std::error_code ec;
	std::filesystem::create_directories(png.parent_path(), ec);
	EXPECT_TRUE(platform::WriteFileBytes(png, MakePalettedPngHeader(8u, 4u, false)));
	SMetaParseResult meta;
	SFileFacts facts;
	if (!Meta.IsEmpty())
	{
		const FString text = FString(MetaHead.View()) + Meta;
		std::filesystem::path metaPath = png;
		metaPath += ".meta";
		EXPECT_TRUE(platform::WriteFileBytes(metaPath, text.AsBytes()));
		ParseMeta(text, meta);
		EXPECT_EQ(meta.State, EMetaParseState::Ok) << text.CStr();
		facts.Meta = &meta.Meta;
	}
	const CMountTable mounts = tree.Resolve();
	CRulesEngine engine(mounts, {});
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const SScanScope> scope = engine.OpenScope("/Project", diagnostics);
	EXPECT_NE(scope, nullptr) << test::rules::DescribeDiagnostics(diagnostics).CStr();
	SResolvedTexture out;
	if (scope == nullptr)
	{
		return out;
	}
	out.Settings = engine.ResolveFile(*scope, "/Project/T/Rock.png", facts);
	EXPECT_EQ(out.Settings.Importer, FindImporter("Texture"));
	if (out.Settings.Importer != nullptr)
	{
		out.Stamp = MakeAnalyzeStamp(out.Settings.Importer->AnalyzeVersion, out.Settings.Settings.AnalyzeHash);
	}
	const SMount* mount = mounts.Find("Project");
	const std::optional<SAnalyzeInput> input =
		mount != nullptr ? SAnalyzeInput::FromMount(*mount, "/Project/T/Rock.png") : std::nullopt;
	EXPECT_TRUE(input.has_value());
	if (input.has_value())
	{
		(void)AnalyzeFile(*input, out.Settings, out.Result);
	}
	return out;
}
}


// Decision 26: Settings.Variants names the colour spaces the texture is also built in, each a sub-asset `variant:<Space>`
// of type frt.Texture (SubId: its label's), in enum order however they are listed - from a meta or a rule alike - beside
// the header facts; no Variants, no sub-asset.
TEST(TextureImporterTest, AVariantsSettingDeclaresOneTextureSubAssetPerOtherSpace)
{
	const auto expectVariants = [] (const SAnalyzeResult& Result, std::initializer_list<FStringView> Labels)
	{
		ASSERT_EQ(Result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(Result).CStr();
		EXPECT_EQ(GetIntTag(Result.Tags, "Width"), 8);
		ASSERT_EQ(Result.SubEntries.size(), Labels.size());
		size_t i = 0u;
		for (const FStringView label : Labels)
		{
			const SSubEntryDecl& sub = Result.SubEntries[i++];
			EXPECT_EQ(sub.Label, label);
			EXPECT_EQ(sub.SubId, MakeSubId(label));
			EXPECT_EQ(sub.Type, reflect::core_types::Get().Texture);
		}
	};
	const SResolvedTexture meta =
		ResolveAndAnalyze("Варіанти мета", "FormatVersion: 1\n", "Settings:\n  Variants: \"Normal Linear\"\n");
	expectVariants(meta.Result, { "variant:Linear", "variant:Normal" });
	const SResolvedTexture rule = ResolveAndAnalyze(
		"Варіанти правило",
		"FormatVersion: 1\nRules:\n  - { Match: \"T/**\", For: Texture, Settings: { ColorSpace: Normal, Variants: Srgb } }\n",
		"");
	expectVariants(rule.Result, { "variant:Srgb" });
	const SResolvedTexture none = ResolveAndAnalyze("Без варіантів", "FormatVersion: 1\n", "");
	expectVariants(none.Result, {});
}

// Decision 22 (piece K8b): the importer names the Texture builder for the image and for each variant sub-asset its Analyze
// declared, in the analysis' order, through GetImporterBuilds as by itself; a sub-entry whose label is no variant (none
// is declared, but a record's could be renamed or stale) names no build.
TEST(TextureImporterTest, ItNamesTheTextureBuilderForTheImageAndEachVariant)
{
	const SImporterDesc* const desc = FindImporter("Texture");
	ASSERT_NE(desc, nullptr);
	const SResolvedTexture variants =
		ResolveAndAnalyze("Збірки варіантів", "FormatVersion: 1\n", "Settings:\n  Variants: \"Normal Linear\"\n");
	ASSERT_EQ(variants.Result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(variants.Result).CStr();
	SAnalyzeResult analysis = variants.Result;
	SSubEntryDecl& other = analysis.SubEntries.emplace_back();
	other.Label = "image:Other";
	other.SubId = MakeSubId(other.Label);
	other.Type = reflect::core_types::Get().Texture;
	std::vector<SBuildRequest> builds;
	GetImporterBuilds(*desc, analysis, builds);
	ASSERT_EQ(builds.size(), 3u);
	EXPECT_EQ(builds[0].Builder, FStringView(TextureBuilderName));
	EXPECT_EQ(builds[0].SubId, 0u);
	EXPECT_EQ(builds[1].Builder, FStringView(TextureBuilderName));
	EXPECT_EQ(builds[1].SubId, MakeSubId("variant:Linear"));
	EXPECT_EQ(builds[2].Builder, FStringView(TextureBuilderName));
	EXPECT_EQ(builds[2].SubId, MakeSubId("variant:Normal"));

	const SResolvedTexture plain = ResolveAndAnalyze("Збірка без варіантів", "FormatVersion: 1\n", "");
	std::vector<SBuildRequest> own;
	FindAssetImporter(*desc)->GetBuilds(plain.Result, own);
	ASSERT_EQ(own.size(), 1u) << "the image alone";
	EXPECT_EQ(own[0].Builder, FStringView(TextureBuilderName));
	EXPECT_EQ(own[0].SubId, 0u);
}

// Decision 26: an unknown, repeated or main-space name fails Analyze with one error at Settings.Variants, in the file that
// sets it - the meta, at its key's line, or the rule, by the resolver's provenance; nothing is declared.
TEST(TextureImporterTest, ABadVariantNameFailsAnalyzeAtTheSettingInTheFileThatSetsIt)
{
	struct SCase
	{
		FStringView Name;
		FStringView Meta;
		FStringView Expected;
	};
	const SCase cases[] = {
		{ "Невідомий", "Settings:\n  Variants: \"Linear Bogus\"\n", "'Bogus' is no colour space" },
		{ "Двічі", "Settings:\n  Variants: \"Linear Linear\"\n", "'Linear' is listed twice" },
		{ "Головний", "Settings:\n  ColorSpace: Normal\n  Variants: Normal\n", "'Normal' is the main ColorSpace" },
	};
	for (const SCase& c : cases)
	{
		SCOPED_TRACE(c.Name.ToStdString());
		const SResolvedTexture texture = ResolveAndAnalyze(c.Name, "FormatVersion: 1\n", c.Meta);
		EXPECT_EQ(texture.Result.Status, EImportStatus::AnalyzeFailed);
		EXPECT_TRUE(texture.Result.SubEntries.empty());
		ASSERT_EQ(texture.Result.Diagnostics.size(), 1u) << DescribeDiagnostics(texture.Result).CStr();
		const SDiagnostic& error = texture.Result.Diagnostics[0];
		EXPECT_EQ(error.Severity, ESeverity::Error);
		EXPECT_EQ(error.FieldPath, "Settings.Variants");
		EXPECT_TRUE(error.Message.Contains(c.Expected)) << error.Message.CStr();
		EXPECT_EQ(error.Subject, "/Project/T/Rock.png");
		EXPECT_EQ(error.File, "Content/T/Rock.png.meta") << "the meta sets it";
		EXPECT_GT(error.Line, 2u) << "at its key, below the meta's head";
	}
	const SResolvedTexture rule = ResolveAndAnalyze(
		"Правило", "FormatVersion: 1\nRules:\n  - { Match: \"T/**\", For: Texture, Settings: { Variants: Purple } }\n",
		"");
	ASSERT_EQ(rule.Result.Diagnostics.size(), 1u) << DescribeDiagnostics(rule.Result).CStr();
	EXPECT_EQ(rule.Result.Diagnostics[0].FieldPath, "Settings.Variants");
	EXPECT_EQ(rule.Result.Diagnostics[0].File, "Config/Assets.yml")
		<< "the rule that sets it, by the resolver's provenance";
	EXPECT_EQ(rule.Result.Diagnostics[0].Line, 3u);
}

// Decision 25: every field of frt.TextureSettings is Analyze-relevant, so a rule edit or a meta edit of any of them -
// ColorSpace here, and Variants - gives the record another AnalyzeStamp (the file is analyzed again and the catalog's
// InputsOf moves); the importer's VersionGuid is M8's.
TEST(TextureImporterTest, ARuleEditAndAMetaEditOfColorSpaceEachChangeTheAnalyzeStamp)
{
	const SSettingsSchema* schema = FindImporter("Texture")->GetSettings();
	ASSERT_NE(schema, nullptr);
	EXPECT_TRUE(schema->bAllAnalyzeRelevant);
	EXPECT_TRUE(FindImporter("Model.Gltf")->GetSettings()->bAllAnalyzeRelevant) << "since M9a (decision 11)";
	EXPECT_EQ(
		FindImporter("Texture")->AnalyzeVersion, SGuid::Parse("99f8af0eb39542119d481c8a22ad29f5").value_or(SGuid {}));

	const SResolvedTexture plain = ResolveAndAnalyze("Штамп", "FormatVersion: 1\n", "");
	const SResolvedTexture rule = ResolveAndAnalyze(
		"Штамп правило",
		"FormatVersion: 1\nRules:\n  - { Match: \"T/**\", For: Texture, Settings: { ColorSpace: Linear } }\n", "");
	const SResolvedTexture meta =
		ResolveAndAnalyze("Штамп мета", "FormatVersion: 1\n", "Settings:\n  ColorSpace: Linear\n");
	const SResolvedTexture variants =
		ResolveAndAnalyze("Штамп варіанти", "FormatVersion: 1\n", "Settings:\n  Variants: Normal\n");
	const SResolvedTexture spelled =
		ResolveAndAnalyze("Штамп явно", "FormatVersion: 1\n", "Settings:\n  ColorSpace: Srgb\n");
	EXPECT_NE(plain.Settings.Settings.AnalyzeHash, 0u) << "every texture setting enters the hash, defaults included";
	EXPECT_NE(rule.Stamp, plain.Stamp) << "a rule's ColorSpace";
	EXPECT_NE(meta.Stamp, plain.Stamp) << "a meta's ColorSpace";
	EXPECT_EQ(meta.Stamp, rule.Stamp) << "the same effective settings, wherever they are set";
	EXPECT_NE(variants.Stamp, plain.Stamp) << "Variants";
	EXPECT_EQ(spelled.Stamp, plain.Stamp) << "the default spelled out is the default";
}
