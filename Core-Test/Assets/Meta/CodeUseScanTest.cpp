// The source scanner (Assets/Meta/CodeUseScan.h; design §12.8), without a registry: the tokenizer finds both forms of
// FRT_ASSET with their place and the bytes between the parentheses, across line ends and with comments inside, and takes
// nothing for a use that C++ takes for a comment, a string, a raw string or the macro's own #define; it runs no
// preprocessor; it survives every cut of a file. PinCodeArguments writes the GUID and the path and leaves every other byte.
// ScanCodeFiles reads a folder's C++ files, one again only when its size or time changed or another file took its place, follows
// no link, and names what it cannot read, a file in UTF-16 included. Dev builds only.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <thread>
#include <vector>

#include "Assets/Rules/RulesTestUtils.h"
#include "TestCommon.h"

#include "Assets/Meta/CodeUseScan.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "EnginePaths.h"
#include "Platform/FileLock.h"
#include "Platform/FileSystem.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringLiteral kRock = "5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f";
constexpr FStringLiteral kSand = "6d1f2e3a4b5c4d6e9f0a1b2c3d4e5f60";

[[nodiscard]] SGuid GuidOf (FStringView Text)
{
	return SGuid::Parse(Text).value_or(SGuid {});
}

// The text a use of Text has between its parentheses.
[[nodiscard]] FString ArgumentsOf (FStringView Text, const CodeUse_D& Use)
{
	return FString(Text.Mid(Use.Begin, Use.End - Use.Begin));
}

// The paths of Text's uses, in order: which of several were found.
[[nodiscard]] std::vector<FString> PathsIn (FStringView Text)
{
	std::vector<FString> paths;
	for (const CodeUse_D& use : ScanCodeUses(Text))
	{
		paths.push_back(use.Path);
	}
	return paths;
}

using Paths_D = std::vector<FString>;
}


TEST(CodeUseScan, FindsBothFormsWithTheirPlaceAndTheBytesOfTheirArguments)
{
	const FString text = FString::Format(
		"// Гра\nconstexpr TAssetRef<CTexture> kRock = FRT_ASSET(\"{}\", \"/Project/Камінь.png\");\n"
		"\tauto Sand = FRT_ASSET (\"/Project/Sand.png\"), Same = FRT_ASSET(\"/Project/Sand.png\");\n",
		kRock);
	const std::vector<CodeUse_D> uses = ScanCodeUses(text);
	ASSERT_EQ(uses.size(), 3u);
	EXPECT_EQ(uses[0].Form, CodeUseForm_E::GuidAndPath);
	EXPECT_EQ(uses[0].Guid, GuidOf(kRock));
	EXPECT_EQ(uses[0].Path, "/Project/Камінь.png");
	EXPECT_EQ(uses[0].Line, 2u);
	EXPECT_EQ(uses[0].Column, 39u);
	EXPECT_EQ(ArgumentsOf(text, uses[0]), FString::Format("\"{}\", \"/Project/Камінь.png\"", kRock));
	EXPECT_EQ(uses[1].Form, CodeUseForm_E::PathOnly);
	EXPECT_FALSE(uses[1].Guid.IsValid());
	EXPECT_EQ(uses[1].Path, "/Project/Sand.png");
	EXPECT_EQ(uses[1].Line, 3u);
	EXPECT_EQ(uses[1].Column, 14u);
	EXPECT_EQ(ArgumentsOf(text, uses[1]), "\"/Project/Sand.png\"");
	EXPECT_EQ(uses[2].Line, 3u);
	EXPECT_GT(uses[2].Column, uses[1].Column);
	EXPECT_TRUE(uses[2].File.IsEmpty());
	EXPECT_FALSE(uses[2].Resolved.IsValid());
}

TEST(CodeUseScan, ReadsArgumentsOverSeveralLinesWithCommentsBetweenThem)
{
	const FString text = FString::Format(
		"auto a = FRT_ASSET( // the rock, \"/Project/No.png\")\r\n\t\"{}\" /* , \"/Project/No.png\" ) */,\r\n"
		"\t\"/Project/\" \\\r\n\t\"Rock.png\"\r\n);\r\nauto b = FRT_ASSET(\"/Project/B.png\");\r\n",
		kRock);
	const std::vector<CodeUse_D> uses = ScanCodeUses(text);
	ASSERT_EQ(uses.size(), 2u);
	EXPECT_EQ(uses[0].Guid, GuidOf(kRock));
	EXPECT_EQ(uses[0].Path, "/Project/Rock.png") << "literals side by side are one";
	EXPECT_EQ(uses[0].Line, 1u);
	EXPECT_EQ(uses[1].Line, 6u) << "CRLF is one line end";
	EXPECT_EQ(uses[1].Column, 10u);
	EXPECT_EQ(ScanCodeUses(text.Replace("\r\n", "\n")).size(), 2u);
	EXPECT_EQ(PathsIn("FRT_ASSET(R\"(/Project/Raw.png)\")"), Paths_D { FString("/Project/Raw.png") });
	EXPECT_EQ(PathsIn("FRT_ASSET(\"/Project/a\\\"b\\\\c.png\")"), Paths_D { FString("/Project/a\"b\\c.png") });
	EXPECT_EQ(PathsIn("FRT_ASSET(\"" + FString(kRock) + "\", \"\")"), Paths_D { FString() }) << "a hint may be empty";
}

TEST(CodeUseScan, TakesNoCommentNoStringAndNotTheMacrosOwnDefinitionForAUse)
{
	const FStringLiteral use = "FRT_ASSET(\"/Project/No.png\")";
	EXPECT_TRUE(ScanCodeUses(FString("// ") + use + "\n").empty());
	EXPECT_TRUE(ScanCodeUses(FString("// continued \\\n") + use + "\n").empty())
		<< "a line comment goes on behind a '\\'";
	EXPECT_TRUE(ScanCodeUses(FString("/* ") + use + "\n * " + use + " */").empty());
	EXPECT_TRUE(ScanCodeUses("const char* s = \"FRT_ASSET(\\\"/Project/No.png\\\")\";").empty());
	EXPECT_TRUE(ScanCodeUses(FString("auto s = R\"(") + use + ")\";").empty());
	EXPECT_TRUE(ScanCodeUses(FString("auto s = u8R\"yml(\n )\" ") + use + "\n)yml\";").empty())
		<< "its own delimiter ends it";
	EXPECT_TRUE(
		ScanCodeUses("#define FRT_ASSET(...) ::frt::MakeRef(__VA_ARGS__)\n#  define FRT_ASSET(\"/A\")\n").empty());
	EXPECT_TRUE(ScanCodeUses("MY_FRT_ASSET(\"/A\") FRT_ASSET_PATH(\"/A\") FRT_ASSET FRT_ASSET;").empty());

	// A '\' at the end of a line joins it with the next one before anything else is read.
	for (const FStringView end : { "\n", "\r\n" })
	{
		EXPECT_TRUE(ScanCodeUses(FString("/\\") + end + "/ " + use + end).empty());
		EXPECT_TRUE(ScanCodeUses(FString("/\\") + end + "\\" + end + "* " + use + " */").empty());
		EXPECT_TRUE(ScanCodeUses(FString("MY_\\") + end + use).empty());
		EXPECT_EQ(
			PathsIn(FString("/* *\\") + end + "/ FRT_ASSET(\"/Project/Yes.png\")"),
			Paths_D { FString("/Project/Yes.png") });
		EXPECT_EQ(
			PathsIn(FString("FRT_ASSET\\") + end + "(\"/Project/Yes.png\")"), Paths_D { FString("/Project/Yes.png") });
	}

	// None of these hides the use behind it.
	constexpr FStringLiteral befores[] = {
		"/* \" */ ", "// it's\n", "'\"' ", "'\\'' ", "\"//\" ", "\"/*\" ", "R\"(\")\" ", "R\"x()\")x\" ", "1'000'000 ",
		"0x1'F ",
		"#include <it's>\n", "#error don't\n", "\"open\n", "LR\"(\\)\" ", "FRT_ASSET ", "FRT_ASSET( ", "a / b * c ", "'"
	};
	for (const FStringLiteral& before : befores)
	{
		EXPECT_EQ(
			PathsIn(FString(before) + "\nFRT_ASSET(\"/Project/Yes.png\")"), Paths_D { FString("/Project/Yes.png") })
			<< before.GetData();
	}
}

TEST(CodeUseScan, RunsNoPreprocessorSoAUseThatIsNotCompiledIsFoundToo)
{
	EXPECT_EQ(
		PathsIn(
			"#if 0\nauto a = FRT_ASSET(\"/Project/Off.png\");\n#endif\n#define ROCK FRT_ASSET(\"/Project/Rock.png\")\n"),
		(Paths_D { FString("/Project/Off.png"), FString("/Project/Rock.png") }));
	EXPECT_EQ(
		PathsIn("#define A(x) \\\n\tFRT_ASSET(\"/Project/Next.png\")\n"), Paths_D { FString("/Project/Next.png") });
}

TEST(CodeUseScan, TakesOnlyWhatTheMacroTakes)
{
	const FString guid(kRock);
	for (const FString& arguments : {
		FString("\"Project/NoSlash.png\""), FString("\"\""), FString(), FString("kPath"), FString("Prefix \"/A.png\""),
		FString("\"/A.png\" kSuffix"), FString("u8\"/A.png\""), FString("\"/A.png\\n\""), "\"" + guid + "\"",
		"\"" + guid + "\", \"NoSlash.png\"", "\"" + guid.Left(31u) + "\", \"/A.png\"", "\"{" + guid + "}\", \"/A.png\"",
		"\"" + guid + "\", \"/A.png\", 3", "\"" + guid + "\" \"/A.png\"", FString("\"/A.png\", \"") + guid + "\""
	})
	{
		EXPECT_TRUE(ScanCodeUses("FRT_ASSET(" + arguments + ")").empty()) << arguments.CStr();
	}
	EXPECT_EQ(PathsIn("FRT_ASSET(Get(FRT_ASSET(\"/Project/In.png\")))"), Paths_D { FString("/Project/In.png") });
}

TEST(CodeUseScan, AGuidOfZerosIsNoneAsItIsAtRunTime)
{
	const FString zeros = "\"00000000000000000000000000000000\"";
	const std::vector<CodeUse_D> uses =
		ScanCodeUses("FRT_ASSET(" + zeros + ", \"/Project/A.png\"); FRT_ASSET(" + zeros + ", \"\");");
	ASSERT_EQ(uses.size(), 1u)
		<< "with neither a GUID nor a path it is the null reference, which names nothing on purpose";
	EXPECT_EQ(uses[0].Form, CodeUseForm_E::PathOnly);
	EXPECT_EQ(uses[0].Path, "/Project/A.png");
	EXPECT_EQ(
		PinCodeArguments(zeros + ", \"/Project/A.png\"", GuidOf(kRock), "/Project/A.png"),
		FString::Format("\"{}\", \"/Project/A.png\"", kRock));
}

TEST(CodeUseScan, AnEscapeInALiteralIsWhatTheCompilerMakesOfIt)
{
	EXPECT_EQ(PathsIn("FRT_ASSET(\"/Project/\\u041A.png\")"), Paths_D { FString("/Project/К.png") });
	EXPECT_EQ(PathsIn("FRT_ASSET(\"/Project/\\U0001F600.png\")"), Paths_D { FString("/Project/😀.png") });
	EXPECT_EQ(PathsIn("FRT_ASSET(\"/Project/\\x41\\102\\1031.png\")"), Paths_D { FString("/Project/ABC1.png") });
	for (const FStringView escape :
		{ "\\n", "\\t", "\\0", "\\x1F", "\\x100", "\\x", "\\u04", "\\uD800", "\\U00110000", "\\400", "\\q", "\\8" })
	{
		EXPECT_TRUE(ScanCodeUses(FString::Format("FRT_ASSET(\"/A{}.png\")", escape)).empty())
			<< FString(escape).CStr() << ": not C++, or no character of a path";
		EXPECT_EQ(
			PathsIn(FString::Format("auto s = \"{}\"; FRT_ASSET(\"/Project/Yes.png\")", escape)),
			Paths_D { FString("/Project/Yes.png") });
	}
	const FString spelled = "\"" + FString(kRock) + "\", \"/Project/\\u041A.png\"";
	EXPECT_EQ(PinCodeArguments(spelled, GuidOf(kRock), "/Project/К.png"), spelled) << "a right path stays as written";
}

TEST(CodeUseScan, ATextCutAnywhereIsReadToItsEnd)
{
	const FString text = FString::Format(
		"/* a */ 'b' \"c\" R\"d(e)d\" 1'0 // f\n#define G \\\n h\nFRT_ASSET(/* i */ \"{}\", // j\n R\"k(/Project/L.png)k\" )",
		kRock);
	ASSERT_EQ(ScanCodeUses(text).size(), 1u);
	for (uint32 length = 0u; length < text.Len(); ++length)
	{
		EXPECT_TRUE(ScanCodeUses(text.View().Left(length)).empty()) << length << ": the use is not whole";
	}
	EXPECT_TRUE(ScanCodeUses("FRT_ASSET(\"/Project/A.png\"").empty());
	EXPECT_TRUE(ScanCodeUses(FStringView("FRT_ASSET(\"/Pro\0ject\")\0", 21u)).size() <= 1u);
}

TEST(CodeUseScan, TheEditWritesTheGuidAndThePathAndNoOtherByte)
{
	const SGuid rock = GuidOf(kRock);
	EXPECT_EQ(
		PinCodeArguments(" /* a */ \"/Project/Old.png\" // b\r\n\t", rock, "/Project/New.png"),
		FString::Format(" /* a */ \"{}\", \"/Project/New.png\" // b\r\n\t", kRock));
	EXPECT_EQ(
		PinCodeArguments("\"/Project/Old.png\"", rock, "/Project/Old.png"),
		FString::Format("\"{}\", \"/Project/Old.png\"", kRock));
	const FString both = FString::Format("\r\n\t\"{}\" /* the rock */ ,\t\"/Project/\"\r\n\t\"Old.png\"\r\n", kSand);
	EXPECT_EQ(
		PinCodeArguments(both, rock, "/Project/New.png"),
		FString::Format("\r\n\t\"{}\" /* the rock */ ,\t\"/Project/New.png\"\r\n", kRock));
	EXPECT_EQ(PinCodeArguments(both, rock, "/Project/Old.png"), both.Replace(kSand, kRock))
		<< "a right path stays as written";
	EXPECT_EQ(PinCodeArguments(both, GuidOf(kSand), "/Project/Old.png"), both) << "nothing to write";
	const FString spelled = "\"" + FString(kRock).ToUpper() + "\", R\"(/Project/Old.png)\"";
	EXPECT_EQ(PinCodeArguments(spelled, rock, "/Project/Old.png"), spelled) << "another spelling of the same";

	// The literals of a path or a GUID side by side become one; a comment between them stays where it is.
	EXPECT_EQ(
		PinCodeArguments("\"/Project/\" /* the old one */ \"Old\"\n\t\".png\" // why\n", rock, "/Project/New.png"),
		FString::Format("\"{}\", \"/Project/New.png\" /* the old one */  // why\n", kRock));
	EXPECT_EQ(
		PinCodeArguments(
			"\"" + FString(kSand.View().Left(8u)) + "\" // first\n\t\"" + FString(kSand.View().Mid(8u))
				+ "\", \"/Project/New.png\"",
			rock, "/Project/New.png"),
		FString::Format("\"{}\" // first\n\t, \"/Project/New.png\"", kRock));

	// What a path may hold, its literal says; what it cannot, it refuses.
	const std::optional<FString> odd = PinCodeArguments("\"/A\"", rock, "/Project/a\"b\\Їжак ).png");
	ASSERT_TRUE(odd.has_value());
	const std::vector<CodeUse_D> read = ScanCodeUses("FRT_ASSET(" + *odd + ")");
	ASSERT_EQ(read.size(), 1u) << odd->CStr();
	EXPECT_EQ(read[0].Path, "/Project/a\"b\\Їжак ).png");
	EXPECT_EQ(read[0].Guid, rock);
	EXPECT_FALSE(PinCodeArguments("\"/A\"", rock, "/Project/a\nb.png").has_value());
	EXPECT_FALSE(PinCodeArguments("\"/A\"", SGuid {}, "/Project/a.png").has_value());
	EXPECT_FALSE(PinCodeArguments("\"/A\") + (\"/B\"", rock, "/Project/a.png").has_value()) << "no use's arguments";
}


// ---------------- The files ----------------


TEST(CodeUseScan, AFoldersSourceFilesAreReadAndAFileAgainOnlyWhenItsSizeOrTimeChanged)
{
	const test::rules::CRulesTree tree("Скан коду");
	const std::filesystem::path source = tree.Tree.ProjectDir() / "Source";
	const std::filesystem::path game = source / FStringView("Гра/Гра.cpp").ToPath();
	test::rules::WriteFile(game, "FRT_ASSET(\"/Project/A.png\");\n");
	test::rules::WriteFile(source / "Uses.INL", "\nFRT_ASSET(\"/Project/B.png\");\n");
	test::rules::WriteFile(source / "Notes.md", "FRT_ASSET(\"/Project/No.png\");\n");
	const std::filesystem::path folders[] = { source, tree.Tree.ProjectDir() / "NoSuchFolder" };

	const CodeScan_D first = ScanCodeFiles(folders);
	ASSERT_EQ(first.Files.size(), 2u);
	EXPECT_TRUE(first.Unread.empty());
	const FString name = FString::FromPath(platform::NormalizePath(game), EPathStyle::Generic);
	ASSERT_TRUE(first.Files.contains(name)) << name.CStr() << " is not " << first.Files.begin()->first.CStr();
	const CodeFile_D& file = first.Files.at(name);
	ASSERT_EQ(file.Uses.size(), 1u);
	EXPECT_EQ(file.Uses[0].File, name);
	EXPECT_EQ(file.Hash, hash::HashContent(FStringView("FRT_ASSET(\"/Project/A.png\");\n").AsBytes()));

	// Another text of the same size and time shows that the file was not read; with another time it is.
	const std::optional<platform::SFileStat> stat = platform::Stat(game);
	ASSERT_TRUE(stat.has_value());
	test::rules::WriteFile(game, "FRT_ASSET(\"/Project/C.png\");\n");
	CodeScan_D before = first;
	before.Files.at(name).LastWriteTime = platform::Stat(game)->LastWriteTime;
	EXPECT_EQ(ScanCodeFiles(folders, &before).Files.at(name).Uses[0].Path, "/Project/A.png");
	before.Files.at(name).LastWriteTime -= 1;
	const CodeScan_D second = ScanCodeFiles(folders, &before);
	EXPECT_EQ(second.Files.at(name).Uses[0].Path, "/Project/C.png");
	EXPECT_EQ(second.Files.size(), 2u);

	std::error_code ec;
	std::filesystem::remove(game, ec);
	EXPECT_EQ(ScanCodeFiles(folders, &second).Files.size(), 1u) << "a file that is gone names nothing";
}

// A version control system writes many files within one tick of the clock, and a use has the same length with any GUID. The
// names of two such files are swapped here: neither size nor time says so, only that each name has another file now.
TEST(CodeUseScan, TwoFilesOfOneSizeAndTimeThatSwapTheirNamesAreReadAgain)
{
	const test::rules::CRulesTree tree("Обмін файлів");
	const std::filesystem::path source = tree.Tree.ProjectDir() / "Source";
	const std::filesystem::path rock = source / "Rock.cpp";
	const std::filesystem::path sand = source / "Sand.cpp";
	test::rules::WriteFile(rock, "FRT_ASSET(\"/Project/A.png\");\n");
	test::rules::WriteFile(sand, "FRT_ASSET(\"/Project/B.png\");\n");
	const std::filesystem::file_time_type time = std::filesystem::last_write_time(rock);
	std::filesystem::last_write_time(sand, time);
	const std::filesystem::path folders[] = { source };
	const CodeScan_D before = ScanCodeFiles(folders);
	ASSERT_EQ(before.Files.size(), 2u);
	const CodeFile_D& oldRock = before.Files.begin()->second;
	const CodeFile_D& oldSand = before.Files.rbegin()->second;
	ASSERT_EQ(oldRock.Uses.size(), 1u);
	ASSERT_EQ(oldRock.Uses[0].Path, "/Project/A.png");
	ASSERT_EQ(oldRock.Size, oldSand.Size);
	ASSERT_EQ(oldRock.LastWriteTime, oldSand.LastWriteTime);

	std::filesystem::rename(rock, source / "Rock.old");
	std::filesystem::rename(sand, rock);
	std::filesystem::rename(source / "Rock.old", sand);
	ASSERT_EQ(platform::Stat(rock)->LastWriteTime, oldRock.LastWriteTime) << "a rename keeps the time";
	const CodeScan_D after = ScanCodeFiles(folders, &before);
	EXPECT_EQ(after.Files, ScanCodeFiles(folders).Files) << "what a scan from nothing finds";
	ASSERT_EQ(after.Files.size(), 2u);
	EXPECT_EQ(after.Files.begin()->second.Uses[0].Path, "/Project/B.png");
	EXPECT_EQ(after.Files.begin()->second.Hash, oldSand.Hash) << "a fix would refuse the file for good";
	EXPECT_EQ(after.Files.rbegin()->second.Uses[0].Path, "/Project/A.png");
}

TEST(CodeUseScan, AFileThatSomebodyIsWritingIsReadAgainAndOneThatStaysBusyIsNamed)
{
	const test::rules::CRulesTree tree("Зайнятий файл");
	const std::filesystem::path source = tree.Tree.ProjectDir() / "Source";
	const std::filesystem::path game = source / "Game.cpp";
	test::rules::WriteFile(game, "FRT_ASSET(\"/Project/A.png\");\n");
	const std::filesystem::path folders[] = { source };
	const CodeScan_D before = ScanCodeFiles(folders);
	ASSERT_EQ(before.Files.size(), 1u);
	const FString name = before.Files.begin()->first;

	const HANDLE busy = ::CreateFileW(
		game.c_str(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(busy, INVALID_HANDLE_VALUE);
	const CodeScan_D alone = ScanCodeFiles(folders);
	EXPECT_EQ(alone.Unread, std::vector<FString> { name });
	EXPECT_TRUE(alone.Files.empty());
	CodeScan_D older = before;
	older.Files.at(name).LastWriteTime -= 1;
	const CodeScan_D known = ScanCodeFiles(folders, &older);
	EXPECT_EQ(known.Unread, std::vector<FString> { name });
	EXPECT_EQ(known.Files, older.Files) << "what was known of it stays";
	::CloseHandle(busy);
	EXPECT_EQ(ScanCodeFiles(folders, &older).Files, before.Files);
}

TEST(CodeUseScan, AFileThatIsDeletedWhileItsFolderIsReadIsNoneThatCannotBeRead)
{
	const test::rules::CRulesTree tree("Видалені файли");
	const std::filesystem::path source = tree.Tree.ProjectDir() / "Source";
	constexpr uint32 count = 400u;
	const auto file = [&source] (uint32 Index) { return source / FString::Format("File{:03}.cpp", Index).ToPath(); };
	for (uint32 i = 0u; i < count; ++i)
	{
		test::rules::WriteFile(file(i), "FRT_ASSET(\"/Project/A.png\");\n");
	}
	const std::filesystem::path folders[] = { source };
	std::thread deleter([&file]
	{
		for (uint32 i = count; i > 0u; --i)
		{
			std::error_code ec;
			std::filesystem::remove(file(i - 1u), ec);
		}
	});
	const CodeScan_D scan = ScanCodeFiles(folders);
	deleter.join();
	EXPECT_EQ(scan.Unread, std::vector<FString> {});
	EXPECT_TRUE(ScanCodeFiles(folders).Files.empty());
}

// Compilers read UTF-16 behind a byte order mark. The scan does not, so it says so of a file that names the macro.
TEST(CodeUseScan, AFileInUtf16IsNamedWhenItHasTheMacroInIt)
{
	const test::rules::CRulesTree tree("Файли в UTF-16");
	const std::filesystem::path source = tree.Tree.ProjectDir() / "Source";
	const auto write = [&source] (FStringView Name, FStringView Text, bool bBigEndian)
	{
		std::vector<uint8> bytes =
			bBigEndian ? std::vector<uint8> { 0xFEu, 0xFFu } : std::vector<uint8> { 0xFFu, 0xFEu };
		for (const char ch : Text)
		{
			const uint8 low = static_cast<uint8>(ch);
			bytes.push_back(bBigEndian ? uint8 { 0u } : low);
			bytes.push_back(bBigEndian ? low : uint8 { 0u });
		}
		ASSERT_TRUE(platform::WriteFileBytes(source / Name.ToPath(), bytes));
	};
	write("Little.cpp", "auto a = FRT_ASSET(\"/Project/No.png\");\n", false);
	write("Big.cpp", "auto a = FRT_ASSET(\"/Project/No.png\");\n", true);
	write("resource.h", "#define IDI_ICON 101\n", false);
	const std::filesystem::path folders[] = { source };
	const CodeScan_D scan = ScanCodeFiles(folders);
	const auto nameOf = [&source] (FStringView Name)
	{
		return FString::FromPath(platform::NormalizePath(source / Name.ToPath()), EPathStyle::Generic);
	};
	EXPECT_EQ(scan.Unread, (std::vector<FString> { nameOf("Big.cpp"), nameOf("Little.cpp") }));
	EXPECT_EQ(scan.Files.size(), 1u) << "what names nothing is no trouble in any encoding";
}

// The file behind a link is another folder's, and writing it whole would put a copy in the link's place.
TEST(CodeUseScan, ALinkToAFileIsNotFollowed)
{
	const test::rules::CRulesTree tree("Посилання на файл");
	const std::filesystem::path source = tree.Tree.ProjectDir() / "Source";
	const std::filesystem::path elsewhere = tree.Tree.ProjectDir() / "Elsewhere.cpp";
	test::rules::WriteFile(source / "Game.cpp", "FRT_ASSET(\"/Project/A.png\");\n");
	test::rules::WriteFile(elsewhere, "FRT_ASSET(\"/Project/B.png\");\n");
	if (!::CreateSymbolicLinkW(
		(source / "Linked.cpp").c_str(), elsewhere.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE))
	{
		GTEST_SKIP() << "this account may not make symbolic links: " << ::GetLastError();
	}
	const std::filesystem::path folders[] = { source };
	const CodeScan_D scan = ScanCodeFiles(folders);
	EXPECT_TRUE(scan.Unread.empty());
	ASSERT_EQ(scan.Files.size(), 1u);
	EXPECT_TRUE(scan.Files.begin()->first.EndsWith("/Game.cpp"));
}

// By hand (grep FRT_ASSET): the engine's four constants of its fonts, and those of the two templates' games. The macro's own
// header, comments, strings and the smoke test of the editor (no scanned folder) name it too.
TEST(CodeUseScan, TheEnginesAndTheTemplatesSourcesHaveTheUsesThatTheyHaveByHand)
{
	const std::filesystem::path engine = paths::GetEngineDir();
	const auto count = [] (const std::filesystem::path& Folder)
	{
		const std::filesystem::path folders[] = { Folder };
		const auto began = std::chrono::steady_clock::now();
		const CodeScan_D scan = ScanCodeFiles(folders);
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
		EXPECT_TRUE(scan.Unread.empty());
		uint32 uses = 0u;
		for (const auto& [name, file] : scan.Files)
		{
			for (const CodeUse_D& use : file.Uses)
			{
				std::printf(
					"  %s:%u:%u %s %s\n", name.CStr(), use.Line, use.Column, use.Guid.ToString().CStr(),
					use.Path.CStr());
				++uses;
			}
		}
		std::printf("[ %zu files, %u uses, %.1f ms ]\n", scan.Files.size(), uses, ms);
		return uses;
	};
	EXPECT_EQ(count(engine / "Core" / "Source"), 4u);
	EXPECT_EQ(count(engine / "Templates" / "Blank" / "Source"), 1u);
	EXPECT_EQ(count(engine / "Templates" / "Demo" / "Source"), 8u);
}
#endif
