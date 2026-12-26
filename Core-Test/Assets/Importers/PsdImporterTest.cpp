// The Texture.Psd importer's Analyze (Assets/Pipeline/Importers/PsdImporter.cpp; M9c decisions 9, 10 and 12), over PSDs the
// test writes (DccFixtures.h). Invariants:
// - a `.psd` is claimed by Texture.Psd (frt.TextureSettings, no Translate step) and gives the Texture importer's record: the
//   tags Width, Height, Channels (the composite's colour channels, plus one with merged transparency) and HasAlpha (true only
//   then) - RGB, RGBA with a negative layer count, RGB with a saved alpha channel, Grayscale with and without transparency,
//   16 bits, a count in an Lr16 block - from its header sections alone (ContentHash nullopt), one `variant:<Space>` sub-asset
//   per Settings.Variants name, and the Texture builder for the image and each variant;
// - image resources past 64 KiB (an ICC profile) and a composite past the prefix are read through further bounded reads, and a
//   resource block of 17 MiB is passed over (the header sections are read block header by block header);
// - IMP011 (an error, code IMP011, AnalyzeFailed, the record keeping its texture type) with the fix for every composite the
//   reader refuses: CMYK, 32 bits, no real composite, a ZIP composite, version 2;
// - a damaged file (cut short, or an RGB header with two channels, which the build refuses) is AnalyzeFailed with a code-0
//   error;
// - a file rewritten between Analyze's reads (its test callback: in place at the same length, or cut past every field read)
//   gives bSourceChanged, never one version's header with the next one's facts;
// - the presets apply as to a `.png`: Rock_n.psd under a `*_n.*` rule is Texture/Normal (ColorSpace Normal);
// - PSD bytes the Texture importer gets (a `.psd` a rule pins to it, or a misnamed `.png`) are analyzed as Texture.Psd
//   analyzes them: its tags and its IMP011.
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <system_error>
#include <vector>

#include "ImporterTestUtils.h"
#include "../DccFixtures.h"
#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/Meta/MetaFile.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/PsdKernel.h"
#include "Assets/Pipeline/Builders/TextureBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/TextureImport.h"
#include "Assets/Pipeline/Rules.h"
#include "BuildConfig.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::importers;


namespace
{
test::SPsdSpec Spec (uint16 Mode, uint16 Depth, uint16 Channels, int32 LayerCount, uint16 Compression = 1u)
{
	test::SPsdSpec spec;
	spec.ColorMode = Mode;
	spec.Depth = Depth;
	spec.Channels = Channels;
	spec.LayerCount = LayerCount;
	spec.Compression = Compression;
	spec.Width = 40u;
	spec.Height = 24u;
	return spec;
}

void ExpectTags (const SAnalyzeResult& Result, int64 Width, int64 Height, int64 Channels, bool bAlpha)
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
	EXPECT_FALSE(Result.ContentHash.has_value()) << "the header sections alone: nothing hashed";
}
}


TEST(PsdImporterTest, APsdIsClaimedByTexturePsdWithTheTextureSettingsAndNoTranslateStep)
{
	const SImporterDesc* const psd = FindImporter("Texture.Psd");
	ASSERT_NE(psd, nullptr);
	EXPECT_TRUE(psd->bAvailable);
	EXPECT_EQ(FindImporterForFile("Камінь.PSD"), psd);
	EXPECT_EQ(psd->GetSettings(), FindImporter("Texture")->GetSettings());
	EXPECT_TRUE(GetTranslateBuilder(*psd).IsEmpty());
	EXPECT_NE(FindAssetImporter(*psd), nullptr);
	EXPECT_EQ(FindImporterForFile("Камінь.psb"), nullptr) << ".psb stays unclaimed";
}

TEST(PsdImporterTest, AnalyzeGivesTheHeaderFactsOfEveryCompositeItReads)
{
	test::SPsdSpec lr16 = Spec(3u, 16u, 4u, -3);
	lr16.bCountInLr16 = true;
	test::SPsdSpec late = Spec(3u, 8u, 4u, -1, 0u);
	late.IccBytes = 200u * 1024u;   // the resources past 64 KiB: a range read past the first
	test::SPsdSpec distant = Spec(3u, 8u, 4u, -1);
	distant.GlobalMaskBytes = 300u * 1024u;   // the composite past the first read: its compression read in a range of its own
	test::SPsdSpec lr16Far = lr16;
	lr16Far.GlobalMaskBytes = 150u * 1024u;   // the Lr16 block past the first read: a range read at it
	test::SPsdSpec ancestors = Spec(3u, 8u, 4u, -1);
	ancestors.IccBytes = 17u * 1024u * 1024u;   // a resource block past 16 MiB (Photoshop's XMP can be): passed over, never read
	ancestors.ResolutionName = "Resolution";
	const struct
	{
		const char* Name;
		test::SPsdSpec Spec;
		int64 Channels;
		bool bAlpha;
	} cases[] = {
		{ "RGB.psd", Spec(3u, 8u, 3u, 0), 3, false },
		{ "Прозорий.psd", Spec(3u, 8u, 4u, -2), 4, true },
		{ "Saved alpha.psd", Spec(3u, 8u, 4u, 1), 3, false },
		{ "Grey.psd", Spec(1u, 8u, 1u, 0), 1, false },
		{ "Grey alpha.psd", Spec(1u, 16u, 2u, -1), 2, true },
		{ "Deep.psd", Spec(3u, 16u, 3u, 0, 0u), 3, false },
		{ "Lr16.psd", lr16, 4, true },
		{ "Late.psd", late, 4, true },
		{ "Far.psd", distant, 4, true },
		{ "Lr16 far.psd", lr16Far, 4, true },
		{ "Spot.psd", Spec(3u, 8u, 5u, -1), 4, true },
		{ "Ancestors.psd", ancestors, 4, true },
	};
	const CImporterTree tree("Psd tags");
	for (const auto& c : cases)
	{
		SCOPED_TRACE(c.Name);
		tree.WriteBinary(FString::Format("Текстури/{}", c.Name).View(), test::MakePsd(c.Spec));
		ExpectTags(tree.Analyze(FString::Format("Текстури/{}", c.Name).View()), 40, 24, c.Channels, c.bAlpha);
	}
}

TEST(PsdImporterTest, ACompositeTheReaderRefusesIsImp011WithItsFix)
{
	test::SPsdSpec blank = Spec(3u, 8u, 3u, 0);
	blank.RealMergedData = uint8 { 0u };
	test::SPsdSpec large = Spec(3u, 8u, 3u, 0);
	large.Version = 2u;
	test::SPsdSpec zip = Spec(3u, 8u, 3u, 0, 2u);
	zip.GlobalMaskBytes = 100u * 1024u;   // the compression field past the prefix: read on its own
	const struct
	{
		const char* Name;
		test::SPsdSpec Spec;
		const char* Fix;
	} cases[] = {
		{ "Cmyk.psd", Spec(4u, 8u, 4u, 0), "convert to RGB" },
		{ "Float.psd", Spec(3u, 32u, 3u, 0, 0u), "convert to 8 or 16 bits per channel" },
		{ "Blank.psd", blank, "re-save with Maximize Compatibility" },
		{ "Zip.psd", zip, "re-save with Maximize Compatibility" },
		{ "Large.psd", large, "save as PSD" },
	};
	const CImporterTree tree("Psd IMP011");
	for (const auto& c : cases)
	{
		SCOPED_TRACE(c.Name);
		tree.WriteBinary(c.Name, test::MakePsd(c.Spec));
		const SAnalyzeResult result = tree.Analyze(c.Name);
		EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
		EXPECT_EQ(result.Type, reflect::core_types::Get().Texture);
		EXPECT_TRUE(result.Tags.empty());
		ASSERT_EQ(result.Diagnostics.size(), 1u) << DescribeDiagnostics(result).CStr();
		const SDiagnostic& error = result.Diagnostics[0];
		EXPECT_EQ(error.Severity, ESeverity::Error);
		EXPECT_EQ(error.Code, Imp011);
		EXPECT_TRUE(error.Message.Contains(c.Fix)) << error.Message.CStr();
		EXPECT_EQ(error.Subject, CImporterTree::MountPath(c.Name));
		EXPECT_FALSE(result.bSourceChanged);
	}
}

TEST(PsdImporterTest, ADamagedPsdIsAnalyzeFailedWithACodeZeroError)
{
	const std::vector<uint8> psd = test::MakePsd(Spec(3u, 8u, 3u, 0));
	const CImporterTree tree("Psd damaged");
	tree.WriteBinary("Cut.psd", std::span<const uint8>(psd).first(40u));
	tree.Write("Text.psd", "this is not a PSD");
	// An RGB header with two channels: the build would refuse it, so Analyze does.
	tree.WriteBinary("Two channels.psd", test::MakePsd(Spec(3u, 8u, 2u, 0)));
	for (const FStringView file : { FStringView("Cut.psd"), FStringView("Text.psd"), FStringView("Two channels.psd") })
	{
		SCOPED_TRACE(file.ToStdString());
		const SAnalyzeResult result = tree.Analyze(file);
		EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
		EXPECT_TRUE(result.Tags.empty());
		ASSERT_EQ(CountDiagnostics(result, ESeverity::Error, 0u), 1u) << DescribeDiagnostics(result).CStr();
		EXPECT_NE(FindDiagnostic(result, "the PSD cannot be read"), nullptr) << DescribeDiagnostics(result).CStr();
	}
	EXPECT_NE(FindDiagnostic(tree.Analyze("Two channels.psd"), "2 channels"), nullptr);
}

#if FRT_WITH_DEV_TOOLS
namespace
{
std::vector<uint8> GPsdRewrite;
bool GPsdRewritten = false;

void RewritePsdBeforeTheSecondRead (const std::filesystem::path& File, uint32 Read)
{
	if (Read == 1u && !GPsdRewritten)
	{
		GPsdRewritten = platform::WriteFileBytes(File, GPsdRewrite);
	}
}
}
#endif

// Analyze stats the PSD before its first read and after its last, as Krita's reads do (decision 6): a file rewritten between
// the first 64 KiB and a field past them - in place at the same length, which only its write time tells, or cut short past
// every field Analyze needs - is changing (bSourceChanged), never the header of one version with the layer count of the next.
// The next Analyze reads the new file.
TEST(PsdImporterTest, APsdRewrittenBetweenAnalyzesReadsGivesBSourceChanged)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the ranged reads' test callback is a dev seam";
#else
	const CImporterTree tree("Psd rewritten");
	// The version info resource after a 70 000-byte ICC profile: past the first 64 KiB, so Analyze reads twice.
	test::SPsdSpec first = Spec(3u, 8u, 3u, 0, 0u);
	first.IccBytes = 70000u;
	test::SPsdSpec second = first;
	second.Width = 20u;
	second.Height = 48u;   // the same composite size: a file of the same length
	const std::vector<uint8> bytes = test::MakePsd(first);
	const std::vector<uint8> rewritten = test::MakePsd(second);
	ASSERT_EQ(bytes.size(), rewritten.size());
	SPsdInfo info;
	FString error;
	ASSERT_TRUE(ReadPsdInfo(rewritten, rewritten.size(), info, error)) << error.CStr();
	const struct
	{
		const char* Name;
		std::vector<uint8> Rewrite;
		int64 Width;
		int64 Height;
	} cases[] = {
		{ "rewritten at the same length", rewritten, 20, 48 },
		{
			"cut after the compression field",
			std::vector<uint8>(bytes.begin(), bytes.begin() + static_cast<ptrdiff_t>(info.CompositeOffset + 2u)), 40, 24
		},
	};
	for (const auto& c : cases)
	{
		SCOPED_TRACE(c.Name);
		tree.WriteBinary("Шар.psd", bytes);
		// The first version an hour old, so the rewrite's write time differs whatever the file system clock's tick.
		std::error_code ec;
		std::filesystem::last_write_time(
			tree.File("Шар.psd"), std::filesystem::file_time_type::clock::now() - std::chrono::hours(1), ec);
		ASSERT_FALSE(ec) << ec.message();
		GPsdRewrite = c.Rewrite;
		GPsdRewritten = false;
		importers::SetPsdReadHookForTest(&RewritePsdBeforeTheSecondRead);
		const SAnalyzeResult result = tree.Analyze("Шар.psd");
		importers::SetPsdReadHookForTest(nullptr);
		ASSERT_TRUE(GPsdRewritten);
		EXPECT_TRUE(result.bSourceChanged);
		EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
		EXPECT_TRUE(result.Tags.empty());
		EXPECT_NE(FindDiagnostic(result, "changed while it was read"), nullptr) << DescribeDiagnostics(result).CStr();
		if (c.Rewrite.size() == bytes.size())
		{
			ExpectTags(tree.Analyze("Шар.psd"), c.Width, c.Height, 3, false);   // read again once it settles: the new file
		}
	}
#endif
}


namespace
{
// The effective settings and Analyze of /Project/T/<File> under a project rule file Rules (the engine's presets as
// Core/Config/Assets.yml has them), its meta's Settings block Meta when not empty.
struct SResolved
{
	SEffectiveFileSettings Settings;
	SAnalyzeResult Result;
};


SResolved ResolveAndAnalyze (
	FStringView Name,
	FStringView File,
	std::span<const uint8> Bytes,
	FStringView Rules,
	FStringView Meta)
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
	EXPECT_TRUE(platform::WriteFileBytes(path, Bytes));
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
	SResolved out;
	if (scope == nullptr)
	{
		return out;
	}
	const FString mountPath = FString::Format("/Project/T/{}", File);
	out.Settings = engine.ResolveFile(*scope, mountPath.View(), facts);
	const std::optional<SAnalyzeInput> input = SAnalyzeInput::FromMount(*mounts.Find("Project"), mountPath.View());
	EXPECT_TRUE(input.has_value());
	if (input.has_value())
	{
		(void)AnalyzeFile(*input, out.Settings, out.Result);
	}
	return out;
}
}


// Decision 12: Texture's settings, presets and variants apply to a `.psd` as to a `.png`.
TEST(PsdImporterTest, ThePresetsAndVariantsApplyAsToAPng)
{
	const std::vector<uint8> psd = test::MakePsd(Spec(3u, 8u, 4u, -1));
	const SResolved normal = ResolveAndAnalyze(
		"Psd preset", "Rock_n.psd", psd, "FormatVersion: 1\nRules:\n  - { Match: \"*_n.*\", Preset: Texture/Normal }\n",
		"");
	EXPECT_EQ(normal.Settings.Importer, FindImporter("Texture.Psd"));
	EXPECT_EQ(FindSettingValue(normal.Settings.Settings, "ColorSpace"), "Normal")
		<< "Rock_n.psd matches *_n.* like Rock_n.png";
	EXPECT_EQ(normal.Result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(normal.Result).CStr();

	const SResolved variants = ResolveAndAnalyze(
		"Psd variants", "Rock.psd", psd, "FormatVersion: 1\n", "Settings:\n  Variants: \"Normal Linear\"\n");
	ASSERT_EQ(variants.Result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(variants.Result).CStr();
	EXPECT_EQ(FindSettingValue(variants.Settings.Settings, "ColorSpace"), "Srgb");
	ASSERT_EQ(variants.Result.SubEntries.size(), 2u);
	EXPECT_EQ(variants.Result.SubEntries[0].Label, "variant:Linear");
	EXPECT_EQ(variants.Result.SubEntries[1].Label, "variant:Normal");
	std::vector<SBuildRequest> builds;
	GetImporterBuilds(*FindImporter("Texture.Psd"), variants.Result, builds);
	ASSERT_EQ(builds.size(), 3u);
	for (const SBuildRequest& build : builds)
	{
		EXPECT_EQ(build.Builder, FStringView(TextureBuilderName));
	}
	EXPECT_EQ(builds[1].SubId, MakeSubId("variant:Linear"));
	EXPECT_EQ(builds[2].SubId, MakeSubId("variant:Normal"));

	const SResolved bad =
		ResolveAndAnalyze("Psd bad variant", "Rock.psd", psd, "FormatVersion: 1\n", "Settings:\n  Variants: Purple\n");
	EXPECT_EQ(bad.Result.Status, EImportStatus::AnalyzeFailed);
	ASSERT_EQ(bad.Result.Diagnostics.size(), 1u) << DescribeDiagnostics(bad.Result).CStr();
	EXPECT_EQ(bad.Result.Diagnostics[0].FieldPath, "Settings.Variants");
}

// Stb's PSD path is compiled out, and the build decodes `8BPS` bytes with the PSD reader whatever the importer: a `.psd` a
// rule pins to the Texture importer, and PSD bytes under a `.png` name, are analyzed as Texture.Psd analyzes them - the
// same tags (a saved alpha channel is no transparency, where stb's header reader said 4 channels) and the same IMP011.
TEST(PsdImporterTest, PsdBytesTheTextureImporterGetsAreReadAsTexturePsdReadsThem)
{
	const SResolved pinned = ResolveAndAnalyze(
		"Psd pinned", "Rock.psd", test::MakePsd(Spec(3u, 8u, 4u, 1)),
		"FormatVersion: 1\nRules:\n  - { Match: \"*.psd\", Importer: Texture }\n", "");
	EXPECT_EQ(pinned.Settings.Importer, FindImporter("Texture"));
	ExpectTags(pinned.Result, 40, 24, 3, false);

	const SResolved misnamed =
		ResolveAndAnalyze("Psd misnamed", "Rock.png", test::MakePsd(Spec(3u, 8u, 4u, -1)), "FormatVersion: 1\n", "");
	EXPECT_EQ(misnamed.Settings.Importer, FindImporter("Texture"));
	ExpectTags(misnamed.Result, 40, 24, 4, true);

	const SResolved cmyk = ResolveAndAnalyze(
		"Psd pinned CMYK", "Rock.psd", test::MakePsd(Spec(4u, 8u, 4u, 0)),
		"FormatVersion: 1\nRules:\n  - { Match: \"*.psd\", Importer: Texture }\n", "");
	EXPECT_EQ(cmyk.Result.Status, EImportStatus::AnalyzeFailed);
	ASSERT_EQ(cmyk.Result.Diagnostics.size(), 1u) << DescribeDiagnostics(cmyk.Result).CStr();
	EXPECT_EQ(cmyk.Result.Diagnostics[0].Code, Imp011);
	EXPECT_TRUE(cmyk.Result.Diagnostics[0].Message.Contains("convert to RGB"))
		<< cmyk.Result.Diagnostics[0].Message.CStr();
}
