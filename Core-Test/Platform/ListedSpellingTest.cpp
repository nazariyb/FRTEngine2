// GetListedSpelling (Platform/FileSystem.h; M9c decision 22, [46]): an absolute path with each existing segment spelled as a
// listing of its parent spells it, so a path a tool reports in whatever case the artist typed maps to the registry's mount
// path. Normalized lexically first; a segment that does not exist keeps the given spelling, and so does every segment below
// it; no link is followed: a junction is listed as itself, the segments below it as the listing through it spells them,
// and the path never becomes its target's; a name with a wildcard is never matched against another file.
#include <gtest/gtest.h>

#include "Assets/Discovery/DiscoveryTestUtils.h"

#include <filesystem>
#include <system_error>

#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

#include <Windows.h>

using namespace frt;


namespace
{
std::filesystem::path P (FStringView Text)
{
	return Text.ToPath();
}


// A tree of this test's own under a directory with a non-ASCII name, gone afterwards:
//   <Dir>/Ваша Тека/Підтека/Файл.TXT
//   <Dir>/Ціль Junction/Всередині.txt
class ListedSpellingTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		// Listed itself, so that the expectations below do not depend on how %TEMP% spells the folders above it.
		Dir = platform::GetListedSpelling(
			std::filesystem::temp_directory_path()
			/ FString::Format("FRT Написання 拼写 {}", ::GetCurrentProcessId()).ToPath());
		test::discovery::RemoveTree(Dir);
		std::error_code ec;
		ASSERT_TRUE(std::filesystem::create_directories(Dir / P("Ваша Тека/Підтека"), ec));
		ASSERT_TRUE(platform::WriteFileText(Dir / P("Ваша Тека/Підтека/Файл.TXT"), "x"));
		ASSERT_TRUE(std::filesystem::create_directories(Dir / P("Ціль"), ec));
		ASSERT_TRUE(platform::WriteFileText(Dir / P("Ціль/Всередині.txt"), "x"));
	}

	virtual void TearDown () override { test::discovery::RemoveTree(Dir); }

	std::filesystem::path Dir;
};
}


TEST_F(ListedSpellingTest, APathTypedInAnotherCaseGetsTheDisksSpelling)
{
	EXPECT_EQ(
		platform::GetListedSpelling(Dir / P("ваша тека/ПІДТЕКА/файл.txt")), Dir / P("Ваша Тека/Підтека/Файл.TXT"));
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("ВАША ТЕКА")), Dir / P("Ваша Тека"));
	// Spelled right already: unchanged.
	EXPECT_EQ(
		platform::GetListedSpelling(Dir / P("Ваша Тека/Підтека/Файл.TXT")), Dir / P("Ваша Тека/Підтека/Файл.TXT"));

	// The folders above are listed too: the whole path typed in upper case comes back as Dir spells it.
	const FString upper = FString::FromPath(Dir).ToUpper();
	EXPECT_EQ(platform::GetListedSpelling(upper.ToPath() / P("ваша тека")), Dir / P("Ваша Тека"));
}

TEST_F(ListedSpellingTest, ThePathIsNormalizedLexicallyFirst)
{
	// '/' separators, "." and ".." segments, a trailing separator.
	const FString generic = FString::FromPath(Dir, EPathStyle::Generic) + "/ВАША ТЕКА/./зайва/../підтека/";
	EXPECT_EQ(platform::GetListedSpelling(generic.ToPath()), Dir / P("Ваша Тека/Підтека"));

	// A relative path is taken against the current directory, as NormalizePath takes it.
	const std::filesystem::path previous = std::filesystem::current_path();
	std::filesystem::current_path(Dir);
	EXPECT_EQ(platform::GetListedSpelling(P("ваша тека/файл-немає.txt")), Dir / P("Ваша Тека/файл-немає.txt"));
	std::filesystem::current_path(previous);

	// A volume root is its own spelling.
	const std::filesystem::path root = Dir.root_path();
	EXPECT_EQ(platform::GetListedSpelling(root), root);
}

TEST_F(ListedSpellingTest, AMissingTailKeepsTheTypedSpelling)
{
	EXPECT_EQ(
		platform::GetListedSpelling(Dir / P("ваша тека/Немає/ще ОДНА.txt")), Dir / P("Ваша Тека/Немає/ще ОДНА.txt"));
	// Below a missing segment nothing is looked up, even a name that exists elsewhere.
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("немає/ваша тека")), Dir / P("немає/ваша тека"));
	// A file is no folder: nothing is below it.
	EXPECT_EQ(
		platform::GetListedSpelling(Dir / P("ваша тека/підтека/файл.txt/далі")),
		Dir / P("Ваша Тека/Підтека/Файл.TXT/далі"));
}

TEST_F(ListedSpellingTest, AWildcardIsNeverMatchedAgainstAnotherName)
{
	// FindFirstFileExW would read these as patterns, and "Ваша*" would find "Ваша Тека".
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("Ваша*")), Dir / P("Ваша*"));
	EXPECT_EQ(
		platform::GetListedSpelling(Dir / P("ваша тека/Підтек?/файл.txt")), Dir / P("Ваша Тека/Підтек?/файл.txt"));
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("ваша тека/<")), Dir / P("Ваша Тека/<"));
}

TEST_F(ListedSpellingTest, AnExtendedPathKeepsItsPrefixAndVolumeAndIsListedBelowThem)
{
	// "\\?\C:\...": no listing has the prefix or the volume (std::filesystem reads "\\?" as the root and "C:" as a segment);
	// they are kept as given, and what is below them is listed as in the plain path.
	const FString upper = FString::FromPath(Dir).ToUpper();
	const FString volume = FString::Format("\\\\?\\{}", upper.View().Left(3));   // "\\?\C:\" as given
	EXPECT_EQ(
		platform::GetListedSpelling(P(volume + upper.View().RightChop(3)) / P("ваша тека/ПІДТЕКА")),
		P(volume + FString::FromPath(Dir).View().RightChop(3)) / P("Ваша Тека/Підтека"));
	// The volume alone is its own spelling, as NormalizePath gives it.
	EXPECT_EQ(platform::GetListedSpelling(P(volume)), platform::NormalizePath(P(volume)));
}

TEST_F(ListedSpellingTest, AUncPathKeepsItsServerAndShareAndIsListedBelowThem)
{
	// "\\server\share\...": no listing has the share (std::filesystem reads "\\server" as the root and the share as a segment);
	// the server and the share are kept as given, and what is below them is listed. Reached here through this machine's
	// administrative share of Dir's drive, plain and with the extended prefix.
	const FString dir = FString::FromPath(Dir);
	ASSERT_EQ(dir.View()[1u], ':') << dir.CStr();
	const FString below(dir.View().RightChop(3));   // what follows "C:\"
	const FString drive = FString(dir.View().Left(1)).ToLower();
	const FString share = FString::Format("\\\\LocalHost\\{}$", drive);
	std::error_code ec;
	if (!std::filesystem::is_directory(P(share) / P(below), ec))
	{
		GTEST_SKIP() << "this machine's administrative share " << share.CStr()
			<< " does not reach the test's folder (no Server "
				"service, or no access to it)";
	}
	EXPECT_EQ(
		platform::GetListedSpelling(P(share) / P(below.ToUpper()) / P("ваша тека/ПІДТЕКА/файл.txt")),
		P(share) / P(below) / P("Ваша Тека/Підтека/Файл.TXT"));
	const FString extendedShare = FString::Format("\\\\?\\UNC\\LocalHost\\{}$", drive);
	EXPECT_EQ(
		platform::GetListedSpelling(P(extendedShare) / P(below.ToUpper()) / P("ВАША ТЕКА")),
		P(extendedShare) / P(below) / P("Ваша Тека"));
	// The share alone is its own spelling.
	EXPECT_EQ(platform::GetListedSpelling(P(share)), P(share));
}

TEST_F(ListedSpellingTest, AJunctionIsListedButNotFollowed)
{
	const std::filesystem::path link = Dir / P("Посилання");
	if (!test::discovery::MakeJunction(link, Dir / P("Ціль")))
	{
		GTEST_SKIP() << "cannot make a junction here";
	}
	// The junction's own name comes from its parent's listing, and the names below it from the listing through it; the
	// path stays the junction's, never its target's "Ціль" (which std::filesystem::canonical would give).
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("посилання")), link);
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("ПОСИЛАННЯ/всередині.TXT")), link / P("Всередині.txt"));
	EXPECT_EQ(platform::GetListedSpelling(link / P("Немає/всередині.TXT")), link / P("Немає/всередині.TXT"));
	test::discovery::RemoveJunction(link);
}
