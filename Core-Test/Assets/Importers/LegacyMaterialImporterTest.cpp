// The Material.Legacy importer's Analyze (E3, design §4.4 "Legacy path references", §14.1; M7 decisions 15, 16, 21, piece
// L7): `.frtmat.yml` files are dispatched by their version as the runtime dispatches them - v2, v3 and decision 16's v4
// body under a legacy header through ParseYaml, v1 through a port of the runtime's line reader - converted by
// ConvertLegacyMaterialTree and gathered as the frt.Material document they become: the record is a frt.Material whose
// fields are tags (keys no field has are TYPE003), a v4 body's `$asset` maps are Soft edges with no REF007, and every
// legacy texture path is, as before M7, a Build | Path edge relative to the material's folder (on the v4 field's path)
// with one REF007 notice at its value and the LegacyReferences flag - a machine path a warning with no edge. A file the
// conversion refuses (a malformed colour, a texture that is no text) and a file outside FRT's YAML subset keep their
// record with an error (code 0); the file is hashed in its one read; it names no build (decision 15, piece C7d: nothing loads a
// `.frtmat.yml`). The Demo case reads BASE's committed bytes from literals, so it survives the content migrations.
#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <vector>

#include "ImporterTestUtils.h"

#include "Assets/AssetId.h"
#include "Assets/FileHash.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "BuildConfig.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::importers;


namespace
{
constexpr EDepFlags LegacyEdgeFlags = EDepFlags::Build | EDepFlags::Path;

void ExpectLegacyEdge (const SAnalyzeResult& Result, FStringView Target, FStringView FieldPath)
{
	const SEdgeDecl* edge = FindEdgeTo(Result, Target);
	ASSERT_NE(edge, nullptr) << Target.ToStdString();
	EXPECT_EQ(edge->Flags, LegacyEdgeFlags);
	EXPECT_EQ(edge->FieldPath, FieldPath);
	EXPECT_EQ(edge->FromSub, 0u);
	EXPECT_FALSE(edge->Target.IsValid());
}

std::optional<double> DoubleTag (const SAnalyzeResult& Result, FStringView Key)
{
	const STagDecl* tag = FindTag(Result.Tags, Key);
	if (tag == nullptr || tag->Value.Type != ETagType::Double)
	{
		return std::nullopt;
	}
	return tag->Value.AsDouble();
}
}


TEST(LegacyMaterialImporterTest, YamlMaterialRecordsEveryTextureKey)
{
	const CImporterTree tree("Yaml");
	tree.Write(
		"Матеріали/Brick.frtmat.yml",
		"version: 3\n"
		"name: Brick\n"
		"albedo:\n"
		"  color: { r: 1, g: 1, b: 1, a: 1 }\n"
		"  texture: Textures/brick_albedo.png\n"
		"emissive:\n"
		"  texture: \"../Shared/glow.png\"\n"
		"metallicRoughnessTexture: Textures\\orm.png\n"
		"normal:\n"
		"  texture: Textures/normal.png\n"
		"occlusion:\n"
		"  texture: ''\n"
		"roughness: 0.5\n");
	const SAnalyzeResult result = tree.Analyze("Матеріали/Brick.frtmat.yml");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(result.Type, reflect::core_types::Get().Material);
	EXPECT_EQ(DoubleTag(result, "roughness"), 0.5) << "the fields are tags, as a frt.Material document's";
	EXPECT_TRUE((result.Flags & ERecordFlags::LegacyReferences) != ERecordFlags::None);

	ASSERT_EQ(result.Edges.size(), 4u);
	ExpectLegacyEdge(result, "/Project/Матеріали/Textures/brick_albedo.png", "albedo.texture");
	ExpectLegacyEdge(result, "/Project/Shared/glow.png", "emissive.texture");
	ExpectLegacyEdge(result, "/Project/Матеріали/Textures/orm.png", "metallicRoughnessTexture");
	ExpectLegacyEdge(result, "/Project/Матеріали/Textures/normal.png", "normal.texture");

	// One REF007 notice per reference, pointing at the value.
	ASSERT_EQ(CountDiagnostics(result, ESeverity::Info, Ref007), 4u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(result.Diagnostics.size(), 4u) << DescribeDiagnostics(result).CStr();
	const SDiagnostic& albedo = result.Diagnostics[0];
	EXPECT_EQ(albedo.Subject, "/Project/Матеріали/Brick.frtmat.yml");
	EXPECT_EQ(albedo.File, "Content/Матеріали/Brick.frtmat.yml");
	EXPECT_EQ(albedo.Line, 5u);
	EXPECT_EQ(albedo.Column, 12u);
	EXPECT_EQ(albedo.FieldPath, "albedo.texture");
	EXPECT_TRUE(albedo.Message.View().Contains("Textures/brick_albedo.png"));

	ASSERT_TRUE(result.ContentHash.has_value());
	EXPECT_EQ(result.ContentHash, HashFileStable(tree.File("Матеріали/Brick.frtmat.yml")));
}

TEST(LegacyMaterialImporterTest, TheRecordIsAFrtMaterialWhoseFieldsAreTagsAndAKeyNoFieldHasIsType003)
{
	const CImporterTree tree("Поля");
	tree.Write(
		"Mat/Glass.frtmat.yml",
		"version: 3\n"
		"name: Glass\n"
		"roughness: 0.25\n"
		"doubleSided: true\n"
		"alpha:\n"
		"  mode: Blend\n"
		"glint: 3\n");
	const SAnalyzeResult result = tree.Analyze("Mat/Glass.frtmat.yml");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(result.Type, reflect::core_types::Get().Material);
	EXPECT_EQ(result.AssetType, EAssetTypeIndex::Material);
	EXPECT_EQ(DoubleTag(result, "roughness"), 0.25);
	EXPECT_EQ(DoubleTag(result, "metallic"), 0.0) << "a field the file leaves out has its default tag";
	const STagDecl* doubleSided = FindTag(result.Tags, "doubleSided");
	ASSERT_NE(doubleSided, nullptr);
	EXPECT_TRUE(doubleSided->Value.AsBool());
	const STagDecl* mode = FindTag(result.Tags, "alpha.mode");
	ASSERT_NE(mode, nullptr);
	EXPECT_EQ(mode->Value.AsInt64(), 2) << "the word lower-cased: blend";
	EXPECT_TRUE(result.Edges.empty());
	EXPECT_TRUE((result.Flags & ERecordFlags::LegacyReferences) == ERecordFlags::None);
	ASSERT_EQ(CountDiagnostics(result, ESeverity::Warning, Type003), 1u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(FindDiagnostic(result, "glint")->Line, 7u);
	EXPECT_EQ(result.Diagnostics.size(), 1u) << DescribeDiagnostics(result).CStr();
}

TEST(LegacyMaterialImporterTest, AV4BodyUnderALegacyHeaderGivesSoftEdgesAndNoRef007)
{
	// Decision 16: what `migrate material-refs` leaves - the legacy header, then the canonical v4 body.
	const CImporterTree tree("V4 тіло");
	tree.Write(
		"Models/Duck/Duck_mat0.frtmat.yml",
		"version: 4\n"
		"name: blinn3-fx\n"
		"albedo:\n"
		"  texture: { $asset: 66d6cc786ffc48999852aeab007e9eee, path: /Project/Models/Duck/DuckCM.png }\n"
		"roughness: 0.9\n");
	const SAnalyzeResult result = tree.Analyze("Models/Duck/Duck_mat0.frtmat.yml");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	EXPECT_TRUE((result.Flags & ERecordFlags::LegacyReferences) == ERecordFlags::None) << "no legacy path is left";
	ASSERT_EQ(result.Edges.size(), 1u);
	const SEdgeDecl& edge = result.Edges[0];
	const SGuid duckCm = *SGuid::Parse("66d6cc786ffc48999852aeab007e9eee");
	EXPECT_EQ(edge.Target.Guid, duckCm);
	EXPECT_EQ(edge.TargetPath, "/Project/Models/Duck/DuckCM.png");
	EXPECT_EQ(edge.FieldPath, "albedo.texture");
	EXPECT_FALSE(HasAnyFlags(edge.Flags, EDepFlags::Hard)) << "a soft reference";
	EXPECT_TRUE(HasAnyFlags(edge.Flags, EDepFlags::Declared));
	EXPECT_FALSE(HasAnyFlags(edge.Flags, EDepFlags::Build | EDepFlags::Path | EDepFlags::Hard));
	const STagDecl* texture = FindTag(result.Tags, "albedo.texture");
	ASSERT_NE(texture, nullptr);
	EXPECT_EQ(texture->Value.Bits, MakeAssetId64(SAssetId { duckCm, 0u }).Value);
	EXPECT_EQ(DoubleTag(result, "roughness"), static_cast<double>(0.9f));
}

TEST(LegacyMaterialImporterTest, LineFormatIsReadAsTheRuntimeReadsIt)
{
	const CImporterTree tree("LineFormat");
	tree.Write(
		"Old/stone.frtmat.yml",
		"version = 1  # legacy\n"
		"name = stone\n"
		"base_color_texture = first.png\n"
		"color = RGBA(1, 1, 1, 1)\n"
		"base_color_texture: \"Тексту́ри/stone #1.png\"\n");
	const SAnalyzeResult result = tree.Analyze("Old/stone.frtmat.yml");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	// The runtime overwrites a repeated key: the last value wins; quotes are removed, " #" kept in a path. The edge is on the
	// v4 field the key becomes.
	ASSERT_EQ(result.Edges.size(), 1u);
	ExpectLegacyEdge(result, "/Project/Old/Тексту́ри/stone #1.png", "albedo.texture");
	ASSERT_EQ(result.Diagnostics.size(), 1u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(result.Diagnostics[0].Code, Ref007);
	EXPECT_EQ(result.Diagnostics[0].Line, 5u);
	EXPECT_EQ(result.Diagnostics[0].Column, 22u);
}

TEST(LegacyMaterialImporterTest, AColourOrATextureTheConversionRefusesIsAnErrorAndTheRecordStays)
{
	const CImporterTree tree("Refused");
	// `1 1 1` is none of v1's colour forms (the runtime ignored it; the conversion will not guess).
	tree.Write("v1.frtmat.yml", "version = 1\nname = v1\nbase_color_texture = a.png\ncolor = 1 1 1\n");
	// A texture that is no text names no texture: the runtime read none.
	tree.Write("map.frtmat.yml", "version: 2\nemissive:\n  texture: { path: x }\n");
	const struct
	{
		FStringView File;
		FStringView Field;
		uint32 Line;
	} cases[] = {
		{ "v1.frtmat.yml", "albedo.color", 4u },
		{ "map.frtmat.yml", "emissive.texture", 3u },
	};
	for (const auto& refused : cases)
	{
		SCOPED_TRACE(refused.File.ToStdString());
		const SAnalyzeResult result = tree.Analyze(refused.File);
		EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
		EXPECT_EQ(result.Type, reflect::core_types::Get().Material) << "the record keeps its type";
		EXPECT_TRUE(result.ContentHash.has_value());
		ASSERT_EQ(result.Diagnostics.size(), 1u) << DescribeDiagnostics(result).CStr();
		EXPECT_EQ(result.Diagnostics[0].Severity, ESeverity::Error);
		EXPECT_EQ(result.Diagnostics[0].FieldPath, refused.Field);
		EXPECT_EQ(result.Diagnostics[0].Line, refused.Line);
		EXPECT_EQ(result.Diagnostics[0].Subject, CImporterTree::MountPath(refused.File));
		EXPECT_TRUE(result.Edges.empty());
	}
}

// The line reader keeps the last line of a repeated key, in that line's place, and stays linear in the number of
// keys (a misnamed or hostile file of 100k distinct keys analyzes in a fraction of a second).
TEST(LegacyMaterialImporterTest, LineFormatWithManyKeysStaysLinear)
{
	FString text("version = 1\nbase_color_texture = a.png\n");
	constexpr uint32 Keys = 100000u;
	for (uint32 i = 0u; i < Keys; ++i)
	{
		text.AppendFormat("key_{} = {}\n", i, i);
	}
	text += "base_color_texture = b.png\n";
	const CImporterTree tree("ManyKeys");
	tree.Write("many.frtmat.yml", text);
	const auto begin = std::chrono::steady_clock::now();
	const SAnalyzeResult result = tree.Analyze("many.frtmat.yml");
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	ASSERT_EQ(result.Edges.size(), 1u);
	ExpectLegacyEdge(result, "/Project/b.png", "albedo.texture");
	EXPECT_EQ(result.Diagnostics[0].Line, Keys + 3u);
	std::printf("[ PERF     ] v1 material of %u keys: %.1f ms\n", Keys + 2u, seconds * 1000.0);
#if !FRT_BUILD_DEBUG
	EXPECT_LT(seconds, 2.0);   // the quadratic reader made ~5e9 key comparisons here
#endif
}

TEST(LegacyMaterialImporterTest, ATextSourceOverTheCapIsNotReadAndKeepsItsRecord)
{
	// Up to 16 workers read sources whole: a misnamed huge file must not be buffered (MaxSourceTextBytes), and an
	// input file the same way. Analyze fails with a code-0 error that says why; the record and its type stay.
	FString text("version = 2\n");
	while (text.Len() <= importers::MaxSourceTextBytes)
	{
		text += "# padding padding padding padding padding padding padding padding padding padding padding padding\n";
	}
	const CImporterTree tree("TooLarge");
	tree.Write("huge.frtmat.yml", text);
	tree.Write("Input/huge.frtinputaction", text);
	for (const FStringView file : { FStringView("huge.frtmat.yml"), FStringView("Input/huge.frtinputaction") })
	{
		const SAnalyzeResult result = tree.Analyze(file);
		EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed) << file.GetData();
		EXPECT_FALSE(result.ContentHash.has_value());
		ASSERT_EQ(result.Diagnostics.size(), 1u) << DescribeDiagnostics(result).CStr();
		EXPECT_EQ(result.Diagnostics[0].Code, 0u);
		EXPECT_TRUE(result.Diagnostics[0].Message.Contains("bytes this importer reads whole"))
			<< result.Diagnostics[0].Message.CStr();
	}
	EXPECT_EQ(tree.Analyze("huge.frtmat.yml").Type, reflect::core_types::Get().Material);
}

TEST(LegacyMaterialImporterTest, ReferencesTheRuntimeReadsAsMachinePathsAreWarnings)
{
	const CImporterTree tree("MachinePaths");
	tree.Write(
		"m.frtmat.yml",
		"version: 2\n"
		"albedo:\n"
		"  texture: C:/Textures/a.png\n"
		"normal:\n"
		"  texture: ../../outside.png\n");
	const SAnalyzeResult result = tree.Analyze("m.frtmat.yml");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_TRUE(result.Edges.empty());
	// No edge and no REF007, but legacy path references all the same: `is:legacy-ref` finds the material.
	EXPECT_TRUE((result.Flags & ERecordFlags::LegacyReferences) != ERecordFlags::None);
	ASSERT_EQ(CountDiagnostics(result, ESeverity::Warning, 0u), 2u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(CountDiagnostics(result, ESeverity::Info), 0u);
	const SDiagnostic* drive = FindDiagnostic(result, "C:/Textures/a.png");
	ASSERT_NE(drive, nullptr);
	EXPECT_EQ(drive->FieldPath, "albedo.texture");
	EXPECT_EQ(drive->Line, 3u);
	EXPECT_EQ(drive->Column, 12u);
	EXPECT_NE(FindDiagnostic(result, "../../outside.png"), nullptr);
}

// A file outside FRT's YAML subset fails as one that is no YAML does: with an error (code 0), since nothing reads a
// `.frtmat.yml` after C7d (AnalyzeFile allows a warning only while the runtime still reads the file), and its message
// says so and names the rewrite - not "the runtime still reads it".
TEST(LegacyMaterialImporterTest, YamlOutsideTheSubsetKeepsTheRecordWithAnErrorSayingNothingReadsIt)
{
	const CImporterTree tree("Subset");
	// The legacy runtime's yaml-cpp took a duplicate key; ParseYaml refuses it, and so do both migrations.
	tree.Write("dup.frtmat.yml", "version: 3\nname: a\nname: b\nalbedo:\n  texture: a.png\n");
	tree.Write("syntax.frtmat.yml", "version: 3\nalbedo: [unclosed\n");
	tree.Write("future.frtmat.yml", "version: 9\nalbedo:\n  texture: a.png\n");
	tree.Write("unversioned.frtmat.yml", "albedo:\n  texture: a.png\n");

	const SAnalyzeResult dup = tree.Analyze("dup.frtmat.yml");
	EXPECT_EQ(dup.Status, EImportStatus::AnalyzeFailed);
	EXPECT_EQ(dup.Type, reflect::core_types::Get().Material);
	ASSERT_EQ(dup.Diagnostics.size(), 1u) << DescribeDiagnostics(dup).CStr();
	EXPECT_EQ(dup.Diagnostics[0].Severity, ESeverity::Error);
	EXPECT_EQ(dup.Diagnostics[0].Code, 0u);
	EXPECT_EQ(dup.Diagnostics[0].Line, 3u);
	EXPECT_TRUE(dup.Diagnostics[0].Message.Contains("outside FRT's YAML subset")) << dup.Diagnostics[0].Message.CStr();
	EXPECT_TRUE(dup.Diagnostics[0].Message.Contains("nothing reads a .frtmat.yml"))
		<< dup.Diagnostics[0].Message.CStr();
	EXPECT_TRUE(dup.Diagnostics[0].Message.Contains("rewritten inside the subset"))
		<< dup.Diagnostics[0].Message.CStr();
	EXPECT_FALSE(dup.Diagnostics[0].Message.Contains("still reads")) << dup.Diagnostics[0].Message.CStr();
	EXPECT_TRUE(dup.ContentHash.has_value());

	for (const FStringView file :
		{ FStringView("syntax.frtmat.yml"), FStringView("future.frtmat.yml"), FStringView("unversioned.frtmat.yml") })
	{
		SCOPED_TRACE(file.ToStdString());
		const SAnalyzeResult result = tree.Analyze(file);
		EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
		ASSERT_EQ(result.Diagnostics.size(), 1u) << DescribeDiagnostics(result).CStr();
		EXPECT_EQ(result.Diagnostics[0].Severity, ESeverity::Error);
		EXPECT_EQ(result.Diagnostics[0].Code, 0u);
	}
}

TEST(LegacyMaterialImporterTest, Utf16MaterialIsDecodedAsTheRuntimeDecodesIt)
{
	const CImporterTree tree("Utf16");
	const FStringView text = "version: 3\nalbedo:\n  texture: тест.png\n";
	std::vector<uint8> bytes = { 0xFF, 0xFE };
	for (const char32_t codePoint : text.CodePoints())
	{
		bytes.push_back(static_cast<uint8>(codePoint & 0xFFu));
		bytes.push_back(static_cast<uint8>(codePoint >> 8u));
	}
	tree.WriteBinary("wide.frtmat.yml", bytes);
	const SAnalyzeResult result = tree.Analyze("wide.frtmat.yml");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	ExpectLegacyEdge(result, "/Project/тест.png", "albedo.texture");
}

TEST(LegacyMaterialImporterTest, DemoMaterialsReferenceTheirTextures)
{
	// BASE's (0b338aa) bytes of two of Demo's materials, in Demo's layout beside the texture one of them names: the same
	// edges and REF007 as Demo's own files gave before the content migrations.
	const CImporterTree tree("Демо");
	tree.Write(
		"Models/Duck/Duck_mat0.frtmat.yml",
		"version: 2\n"
		"name: blinn3-fx\n"
		"\n"
		"shaders:\n"
		"  vertex: VertexShader\n"
		"  pixel: PixelShader\n"
		"\n"
		"albedo:\n"
		"  texture: DuckCM.png\n"
		"\n"
		"roughness: 0.9\n");
	tree.Write(
		"Light/light_mat0.frtmat.yml",
		"version: 2\n"
		"name: light_mat0\n"
		"\n"
		"emissive:\n"
		"  color: { r: 0.75, g: 0.3, b: 0.1 }\n"
		"  intensity: 50\n");
	const uint8 png[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
	tree.WriteBinary("Models/Duck/DuckCM.png", png);

	const SAnalyzeResult duck = tree.Analyze("Models/Duck/Duck_mat0.frtmat.yml");
	ASSERT_EQ(duck.Status, EImportStatus::Analyzed) << DescribeDiagnostics(duck).CStr();
	ASSERT_EQ(duck.Edges.size(), 1u);
	ExpectLegacyEdge(duck, "/Project/Models/Duck/DuckCM.png", "albedo.texture");
	EXPECT_EQ(CountDiagnostics(duck, ESeverity::Info, Ref007), 1u);
	EXPECT_EQ(duck.Diagnostics.size(), 1u) << DescribeDiagnostics(duck).CStr();
	EXPECT_EQ(duck.Diagnostics[0].Line, 9u);
	EXPECT_EQ(duck.Diagnostics[0].Column, 12u);

	// No texture, no reference, no notice.
	const SAnalyzeResult light = tree.Analyze("Light/light_mat0.frtmat.yml");
	ASSERT_EQ(light.Status, EImportStatus::Analyzed) << DescribeDiagnostics(light).CStr();
	EXPECT_TRUE(light.Edges.empty());
	EXPECT_TRUE(light.Diagnostics.empty()) << DescribeDiagnostics(light).CStr();
	EXPECT_TRUE((light.Flags & ERecordFlags::LegacyReferences) == ERecordFlags::None);
	EXPECT_EQ(DoubleTag(light, "emissive.intensity"), 50.0);
}

// M7 decision 15 (piece C7d): Material.Legacy is Analyze only - it names no build for its frt.Material records, itself or
// through GetImporterBuilds, so the build service never builds a `.frtmat.yml` (HasBuild false; a texture's was too until M8).
TEST(LegacyMaterialImporterTest, ItNamesNoBuildForItsRecords)
{
	const SImporterDesc* const importer = FindImporter("Material.Legacy");
	ASSERT_NE(importer, nullptr);
	const IAssetImporter* const implementation = FindAssetImporter(*importer);
	ASSERT_NE(implementation, nullptr);
	SAnalyzeResult analysis;
	analysis.AssetType = EAssetTypeIndex::Material;
	analysis.Type = reflect::core_types::Get().Material;
	analysis.Status = EImportStatus::Analyzed;
	std::vector<SBuildRequest> own;
	implementation->GetBuilds(analysis, own);
	EXPECT_TRUE(own.empty());
	std::vector<SBuildRequest> builds;
	GetImporterBuilds(*importer, analysis, builds);
	EXPECT_TRUE(builds.empty());
}
