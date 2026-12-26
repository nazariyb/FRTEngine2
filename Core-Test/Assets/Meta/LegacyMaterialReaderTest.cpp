// The legacy material read over the tree archive (Assets/Meta/LegacyMaterialReader.h; AssetManager-Design §14.1; M7
// decisions 15, 36, 45; piece D7, which moved the reading cases of the legacy serializers' test here and deleted both).
// Invariants: the version probe and the reader agree on what a file holds (a v2 or v3 file by the YAML reader, a v1 file by
// the key:value reader, decoded as a text file, a UTF-16 one included; any other version, and YAML FRT's parser refuses, is
// the named, derived default and false); the format's words - alpha modes and the raster state - read in any ASCII case,
// NotEqual only in v1; a v1 value that does not parse keeps its field, and a v1 value's trailing comment is skipped while a
// name or a path keeps its " #"; the reader keeps yaml-cpp's meaning where the formats could tell them apart: every null
// spelling yaml-cpp has (an empty value, `~`, `null`, `Null`, `NULL`) leaves its field, group or colour component at the
// default, a quoted "Null" is text, and booleans take yaml-cpp's words in a flexible case; a number only yaml-cpp took
// (a quoted one) keeps the default, the one deliberate difference; the text form reads what the file form reads without
// opening the file. Every case writes committed-style bytes into a temp directory with a non-ASCII name. The reader is a
// dev tool since D7 (the migrations' reference read): in Release one case says so and skips. Since M9a's decision 61 it
// reads into the migrations' record (SMaterialFields), which holds no runtime bookkeeping (SourcePath, Version), and a
// texture string stays as written, its file found against the material's folder (ResolveLegacyTexturePath).
#include <gtest/gtest.h>

#include "TestCommon.h"

#if FRT_WITH_DEV_TOOLS
#include <filesystem>
#include <optional>
#include <system_error>

#include "Assets/Meta/LegacyMaterialReader.h"
#include "Containers/String.h"
#include "Graphics/Render/MaterialFields.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::graphics;


namespace
{
// The file a Windows tool writes as "Unicode" (UTF-16LE after a BOM), for ASCII text.
FString MakeUtf16LeFile (FStringView Ascii)
{
	FString bytes("\xFF\xFE");
	for (const char ch : Ascii)
	{
		bytes.AppendChar(ch);
		bytes.AppendChar('\0');
	}
	return bytes;
}


// In a directory with a non-ASCII name, of this process's own.
class LegacyMaterialReader : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Легасі 材质 {}", platform::GetCurrentProcessId()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	}

	virtual void TearDown () override
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
	}

	[[nodiscard]] std::filesystem::path Write (FStringView Name, FStringView Bytes) const
	{
		const std::filesystem::path file = Dir / Name.ToPath();
		EXPECT_TRUE(platform::WriteFileBytes(file, Bytes.AsBytes()));
		return file;
	}

	// Bytes in a file Name, read over Default; the read's result in bOutRead.
	[[nodiscard]] SMaterialFields Read (
		FStringView Name,
		FStringView Bytes,
		const SMaterialFields& Default = SMaterialFields(),
		bool* bOutRead = nullptr,
		FString* OutError = nullptr) const
	{
		const std::filesystem::path file = Write(Name, Bytes);
		SMaterialFields read;
		FString error;
		const bool bRead = assets::ReadLegacyMaterialFile(file, Default, read, error);
		if (bOutRead != nullptr)
		{
			*bOutRead = bRead;
		}
		else
		{
			EXPECT_TRUE(bRead) << error.CStr();
		}
		if (OutError != nullptr)
		{
			*OutError = error;
		}
		return read;
	}

	std::filesystem::path Dir;
};


// The words material files spell the raster state with: every project's files hold them.
struct SCullModeWord
{
	ELegacyCullMode Mode;
	FStringLiteral Word;
};


constexpr SCullModeWord CullModeWords[] = {
	{ ELegacyCullMode::None, "none" },
	{ ELegacyCullMode::Front, "front" },
	{ ELegacyCullMode::Back, "back" },
};


struct SCompareFuncWord
{
	ELegacyCompareFunc Func;
	FStringLiteral Word;
};


// Every value but NotEqual, which the YAML format has no word for.
constexpr SCompareFuncWord YamlCompareFuncWords[] = {
	{ ELegacyCompareFunc::Never, "never" },
	{ ELegacyCompareFunc::Less, "less" },
	{ ELegacyCompareFunc::Equal, "equal" },
	{ ELegacyCompareFunc::LessEqual, "less_equal" },
	{ ELegacyCompareFunc::Greater, "greater" },
	{ ELegacyCompareFunc::GreaterEqual, "greater_equal" },
	{ ELegacyCompareFunc::Always, "always" },
};

// The v1 format's words, its abbreviations and NotEqual included.
constexpr SCompareFuncWord LegacyCompareFuncWords[] = {
	{ ELegacyCompareFunc::Never, "never" },
	{ ELegacyCompareFunc::Less, "less" },
	{ ELegacyCompareFunc::Equal, "equal" },
	{ ELegacyCompareFunc::LessEqual, "less_equal" },
	{ ELegacyCompareFunc::LessEqual, "lequal" },
	{ ELegacyCompareFunc::Greater, "greater" },
	{ ELegacyCompareFunc::NotEqual, "not_equal" },
	{ ELegacyCompareFunc::NotEqual, "notequal" },
	{ ELegacyCompareFunc::GreaterEqual, "greater_equal" },
	{ ELegacyCompareFunc::GreaterEqual, "gequal" },
	{ ELegacyCompareFunc::Always, "always" },
};
}


TEST_F(LegacyMaterialReader, AYamlVersionWithATrailingCommentIsRead)
{
	FRT_TEST_MEMORY_POOL();
	const SMaterialFields read =
		Read("Цегла.frtmat.yml", "version: 3  # bumped for v3\nname: Цегла\nroughness: 0.25\n");
	EXPECT_EQ(read.Name, "Цегла");
	EXPECT_EQ(read.Roughness, 0.25f);
}

TEST_F(LegacyMaterialReader, AVersionOneUtf16FileIsReadAsItsVersionWasProbed)
{
	const SMaterialFields read =
		Read("Brick.frtmat", MakeUtf16LeFile("version: 1\r\nname: Brick\r\nroughness: 0.25\r\nalpha_blend: yes\r\n"));
	EXPECT_EQ(read.Name, "Brick") << "read as UTF-16 bytes, no key matches";
	EXPECT_EQ(read.Roughness, 0.25f);
	EXPECT_TRUE(read.bAlphaBlend);
}

TEST_F(LegacyMaterialReader, NonAsciiTextAndTheNamedValuesAreReadAsWritten)
{
	FRT_TEST_MEMORY_POOL();
	const SMaterialFields read = Read(
		FStringView(u8"Стіна.frtmat.yml"),
		"version: 3\nname: Цегляна стіна\nalbedo:\n  texture: 纹理/砖墙.png\n"
		"alpha:\n  mode: mask\ndepth:\n  func: greater_equal\ncull: back\n");
	EXPECT_EQ(read.Name, "Цегляна стіна");
	EXPECT_EQ(read.BaseColorTexturePath, "纹理/砖墙.png");
	EXPECT_EQ(read.AlphaMode, EAlphaMode::Mask);
	EXPECT_EQ(read.DepthFunc, ELegacyCompareFunc::GreaterEqual);
	EXPECT_EQ(read.CullMode, ELegacyCullMode::Back);
	EXPECT_EQ(
		assets::ResolveLegacyTexturePath(Dir / FStringView(u8"Стіна.frtmat.yml").ToPath(), read.BaseColorTexturePath),
		(Dir / u8"纹理" / u8"砖墙.png").lexically_normal());
	EXPECT_TRUE(read.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
}

TEST_F(LegacyMaterialReader, TheNamedValuesIgnoreAsciiCase)
{
	FRT_TEST_MEMORY_POOL();
	const SMaterialFields read =
		Read("Glass.frtmat.yml", "version: 2\nalpha:\n  mode: Blend\ndepth:\n  func: ALWAYS\ncull: Front\n");
	EXPECT_EQ(read.AlphaMode, EAlphaMode::Blend);
	EXPECT_TRUE(read.bAlphaBlend) << "derived from the blend mode";
	EXPECT_EQ(read.DepthFunc, ELegacyCompareFunc::Always);
	EXPECT_EQ(read.CullMode, ELegacyCullMode::Front);
}

TEST_F(LegacyMaterialReader, EachRasterStateWordOfTheYamlFormatIsReadAndNotEqualIsNone)
{
	FRT_TEST_MEMORY_POOL();
	for (const SCompareFuncWord& entry : YamlCompareFuncWords)
	{
		// No word reads as NotEqual, so a value read replaces it.
		SMaterialFields initial;
		initial.DepthFunc = ELegacyCompareFunc::NotEqual;
		const SMaterialFields read =
			Read("State.frtmat.yml", FString::Format("version: 3\ndepth:\n  func: {}\n", entry.Word), initial);
		EXPECT_EQ(read.DepthFunc, entry.Func) << entry.Word.CStr();
	}
	// not_equal is no word of this format: the field keeps what it held.
	SMaterialFields always;
	always.DepthFunc = ELegacyCompareFunc::Always;
	EXPECT_EQ(
		Read("State.frtmat.yml", "version: 3\ndepth:\n  func: not_equal\n", always).DepthFunc,
		ELegacyCompareFunc::Always);

	for (const SCullModeWord& entry : CullModeWords)
	{
		SMaterialFields initial;
		initial.CullMode = entry.Mode == ELegacyCullMode::Back ? ELegacyCullMode::Front : ELegacyCullMode::Back;
		const SMaterialFields read =
			Read("State.frtmat.yml", FString::Format("version: 3\ncull: {}\n", entry.Word), initial);
		EXPECT_EQ(read.CullMode, entry.Mode) << entry.Word.CStr();
	}
}

TEST_F(LegacyMaterialReader, EachRasterStateWordOfTheVersionOneFormatIsRead)
{
	for (const SCompareFuncWord& entry : LegacyCompareFuncWords)
	{
		SMaterialFields initial;
		initial.DepthFunc =
			entry.Func == ELegacyCompareFunc::Always ? ELegacyCompareFunc::Never : ELegacyCompareFunc::Always;
		const SMaterialFields read =
			Read("State.frtmat", FString::Format("version: 1\ndepth_func: {}\n", entry.Word), initial);
		EXPECT_EQ(read.DepthFunc, entry.Func) << entry.Word.CStr();
	}
	for (const SCullModeWord& entry : CullModeWords)
	{
		SMaterialFields initial;
		initial.CullMode = entry.Mode == ELegacyCullMode::Back ? ELegacyCullMode::Front : ELegacyCullMode::Back;
		const SMaterialFields read =
			Read("State.frtmat", FString::Format("version: 1\ncull: {}\n", entry.Word), initial);
		EXPECT_EQ(read.CullMode, entry.Mode) << entry.Word.CStr();
	}
}

TEST_F(LegacyMaterialReader, AVersionOneValueThatDoesNotParseKeepsTheField)
{
	SMaterialFields initial;
	initial.Metallic = 0.75f;
	initial.EmissiveIntensity = 3.0f;
	const SMaterialFields read = Read(
		"Brick.frtmat",
		"version: 1\nname: Цегла\nmetallic: shiny\nroughness: 0.25\nemissive_intensity: 2x\n"
		"color: RGBA(0.5, 0.25, 1, 1)\ncull: BACK\ndepth_func: gequal\ndepth_write: maybe\n",
		initial);
	EXPECT_EQ(read.Name, "Цегла");
	EXPECT_EQ(read.Metallic, 0.75f);
	EXPECT_EQ(read.Roughness, 0.25f);
	EXPECT_EQ(read.EmissiveIntensity, 3.0f);
	EXPECT_EQ(read.DiffuseAlbedo.G, 0.25f);
	EXPECT_EQ(read.CullMode, ELegacyCullMode::Back);
	EXPECT_EQ(read.DepthFunc, ELegacyCompareFunc::GreaterEqual);
	EXPECT_TRUE(read.bDepthWrite);
}

TEST_F(LegacyMaterialReader, AVersionOneValueWithATrailingCommentIsRead)
{
	const SMaterialFields read = Read(
		"Brick.frtmat",
		"version: 1  # old\nname: Brick # 2\nroughness: 0.25  # glossy\nmetallic: \"0.5\"\t# quoted\n"
		"emissive_intensity: 2 # lamp\ncolor: #FF8000  # orange\ncull: back  # x\ndepth_func: gequal # x\n"
		"depth_write: no # x\nalpha_blend: yes # x\nbase_color_texture: textures/C# 2.png\n");
	EXPECT_EQ(read.Roughness, 0.25f);
	EXPECT_EQ(read.Metallic, 0.5f);
	EXPECT_EQ(read.EmissiveIntensity, 2.0f);
	EXPECT_EQ(read.DiffuseAlbedo.ToHex(), "#FF8000FF");
	EXPECT_EQ(read.CullMode, ELegacyCullMode::Back);
	EXPECT_EQ(read.DepthFunc, ELegacyCompareFunc::GreaterEqual);
	EXPECT_FALSE(read.bDepthWrite);
	EXPECT_TRUE(read.bAlphaBlend);
	// Names and paths are text, taken as written: a '#' in them is theirs.
	EXPECT_EQ(read.Name, "Brick # 2");
	EXPECT_EQ(read.BaseColorTexturePath, "textures/C# 2.png");
}

TEST_F(LegacyMaterialReader, EveryYamlCppNullSpellingLeavesItsFieldGroupOrComponentAtTheDefault)
{
	FRT_TEST_MEMORY_POOL();
	SMaterialFields initial;
	initial.BaseColorTexturePath = "imported.png";
	initial.DiffuseAlbedo = SColor(0.1f, 0.2f, 0.3f, 0.4f);
	initial.Metallic = 0.6f;
	initial.Roughness = 0.7f;
	initial.Emissive = SColor(0.5f, 0.5f, 0.5f, 1.0f);
	initial.EmissiveIntensity = 2.0f;
	initial.NormalTexturePath = "normal.png";
	initial.bDoubleSided = true;
	const SMaterialFields read = Read(
		FStringView("Нулі.frtmat.yml"),
		"version: 3\nname: NULL\nalbedo:\n  color: { r: 0.9, g: null, b: Null, a: NULL }\n"
		"  texture: Null\nmetallic: ~\nroughness: NULL\nemissive:\nnormal: Null\ndoubleSided: null\n"
		"occlusion:\n  texture: \"Null\"\n",
		initial);
	EXPECT_EQ(read.Name, "Нулі.frtmat") << "a null name keeps the default's, and the stem names an unnamed material";
	EXPECT_EQ(read.BaseColorTexturePath, "imported.png");
	EXPECT_EQ(read.DiffuseAlbedo.R, 0.9f) << "the component written is read";
	EXPECT_EQ(read.DiffuseAlbedo.G, 0.2f);
	EXPECT_EQ(read.DiffuseAlbedo.B, 0.3f);
	EXPECT_EQ(read.DiffuseAlbedo.A, 0.4f);
	EXPECT_EQ(read.Metallic, 0.6f);
	EXPECT_EQ(read.Roughness, 0.7f);
	EXPECT_EQ(read.Emissive.R, 0.5f) << "an empty group decides nothing";
	EXPECT_EQ(read.EmissiveIntensity, 2.0f);
	EXPECT_EQ(read.NormalTexturePath, "normal.png") << "a null group decides nothing";
	EXPECT_TRUE(read.bDoubleSided);
	EXPECT_EQ(read.OcclusionTexturePath, "Null") << "a quoted Null is text";
}

TEST_F(LegacyMaterialReader, BooleansTakeYamlCppsWordsInAFlexibleCase)
{
	FRT_TEST_MEMORY_POOL();
	constexpr FStringLiteral truths[] = {
		"true", "True", "TRUE", "yes", "Yes", "YES", "y", "Y", "on", "On", "ON", "\"yes\""
	};
	for (const FStringLiteral word : truths)
	{
		const SMaterialFields read =
			Read("Bool.frtmat.yml", FString::Format("version: 3\ndoubleSided: {}\nblend:\n  enable: {}\n", word, word));
		EXPECT_TRUE(read.bDoubleSided) << word.CStr();
		EXPECT_TRUE(read.bAlphaBlend) << word.CStr();
	}
	SMaterialFields set;
	set.bDoubleSided = true;
	set.bDepthWrite = true;
	constexpr FStringLiteral falsehoods[] = {
		"false", "False", "FALSE", "no", "No", "NO", "n", "N", "off", "Off", "OFF"
	};
	for (const FStringLiteral word : falsehoods)
	{
		const SMaterialFields read = Read(
			"Bool.frtmat.yml", FString::Format("version: 3\ndoubleSided: {}\ndepth:\n  write: {}\n", word, word), set);
		EXPECT_FALSE(read.bDoubleSided) << word.CStr();
		EXPECT_FALSE(read.bDepthWrite) << word.CStr();
	}
	// Not a flexible case, and not a word: the field keeps what it held.
	constexpr FStringLiteral others[] = { "yES", "tRUE", "1", "maybe" };
	for (const FStringLiteral word : others)
	{
		EXPECT_TRUE(Read("Bool.frtmat.yml", FString::Format("version: 3\ndoubleSided: {}\n", word), set).bDoubleSided)
			<< word.CStr();
	}
}

TEST_F(LegacyMaterialReader, ANumberOnlyYamlCppTookKeepsTheDefault)
{
	FRT_TEST_MEMORY_POOL();
	SMaterialFields initial;
	initial.Roughness = 0.7f;
	initial.Metallic = 0.6f;
	const SMaterialFields read = Read("Quoted.frtmat.yml", "version: 3\nroughness: \"0.5\"\nmetallic: 0.25\n", initial);
	EXPECT_EQ(read.Roughness, 0.7f) << "a quoted number is text to the strict reader (decision 45)";
	EXPECT_EQ(read.Metallic, 0.25f);
}

TEST_F(LegacyMaterialReader, TheTextFormReadsWhatTheFileFormReadsWithoutOpeningTheFile)
{
	FRT_TEST_MEMORY_POOL();
	constexpr FStringLiteral bytes =
		"version: 2\nname: blinn3-fx\n\nalbedo:\n  texture: DuckCM.png\n  color: { r: 0.5, g: 0.25 }\n\nroughness: 0.9\n";
	SMaterialFields initial;
	initial.DiffuseAlbedo = SColor(1.0f, 1.0f, 0.75f, 0.5f);
	const SMaterialFields fromFile = Read("Duck_mat0.frtmat.yml", bytes, initial);

	const std::filesystem::path absent = Dir / "Absent" / "Duck_mat0.frtmat.yml";
	SMaterialFields fromText;
	FString error;
	ASSERT_TRUE(assets::ReadLegacyMaterialText(bytes, absent, initial, fromText, error)) << error.CStr();
	EXPECT_FALSE(std::filesystem::exists(absent));
	EXPECT_EQ(fromText.Name, fromFile.Name);
	EXPECT_EQ(fromText.BaseColorTexturePath, fromFile.BaseColorTexturePath);
	EXPECT_EQ(fromText.Roughness, fromFile.Roughness);
	EXPECT_EQ(fromText.DiffuseAlbedo.ToHex(), fromFile.DiffuseAlbedo.ToHex());
	EXPECT_EQ(fromText.DiffuseAlbedo.R, 0.5f) << "a partial colour overlays the components it writes";
	EXPECT_EQ(fromText.DiffuseAlbedo.G, 0.25f);
	EXPECT_EQ(fromText.DiffuseAlbedo.B, 0.75f) << "and keeps the default's others";
	EXPECT_EQ(fromText.DiffuseAlbedo.A, 0.5f);
	EXPECT_EQ(
		fromText.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture),
		fromFile.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
}

TEST_F(LegacyMaterialReader, AVersionNoReaderTakesAndYamlFrtsParserRefusesAreTheNamedDefault)
{
	FRT_TEST_MEMORY_POOL();
	SMaterialFields initial;
	initial.Roughness = 0.7f;
	constexpr FStringLiteral files[] = {
		"version: 4\nname: Body\n$type: frt.Material\n$version: 4\nroughness: 0.5\n", "roughness: 0.5\n",
		"version: 3\nroughness: [ 0.5\n"
	};
	for (const FStringLiteral bytes : files)
	{
		bool bRead = true;
		FString error;
		const SMaterialFields read = Read("Камінь.frtmat.yml", bytes, initial, &bRead, &error);
		EXPECT_FALSE(bRead) << bytes.CStr();
		EXPECT_FALSE(error.IsEmpty()) << bytes.CStr();
		EXPECT_EQ(read.Roughness, 0.7f) << bytes.CStr();
		EXPECT_EQ(read.Name, "Камінь.frtmat") << bytes.CStr();
	}
}
#else
TEST(LegacyMaterialReader, IsADevTool)
{
	GTEST_SKIP()
		<< "the legacy material read is a dev tool since D7 (only the migrations and the field golden read a legacy "
			"file)";
}
#endif
