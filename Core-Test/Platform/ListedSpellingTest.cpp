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
	void SetUp () override
	{
		// Listed itself, so that the expectations below do not depend on how %TEMP% spells the folders above it.
		Dir = platform::GetListedSpelling(std::filesystem::temp_directory_path() / FString::Format("FRT Написання 拼写 {}",
			::GetCurrentProcessId()).ToPath());
		test::discovery::RemoveTree(Dir);
		std::error_code ec;
		ASSERT_TRUE(std::filesystem::create_directories(Dir / P("Ваша Тека/Підтека"), ec));
		ASSERT_TRUE(platform::WriteFileText(Dir / P("Ваша Тека/Підтека/Файл.TXT"), "x"));
		ASSERT_TRUE(std::filesystem::create_directories(Dir / P("Ціль"), ec));
		ASSERT_TRUE(platform::WriteFileText(Dir / P("Ціль/Всередині.txt"), "x"));
	}

	void TearDown () override
	{
		test::discovery::RemoveTree(Dir);
	}

	std::filesystem::path Dir;
};
}


TEST_F(ListedSpellingTest, APathTypedInAnotherCaseGetsTheDisksSpelling)
{
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("ваша тека/ПІДТЕКА/файл.txt")), Dir / P("Ваша Тека/Підтека/Файл.TXT"));
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("ВАША ТЕКА")), Dir / P("Ваша Тека"));
	// Spelled right already: unchanged.
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("Ваша Тека/Підтека/Файл.TXT")), Dir / P("Ваша Тека/Підтека/Файл.TXT"));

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
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("ваша тека/Немає/ще ОДНА.txt")), Dir / P("Ваша Тека/Немає/ще ОДНА.txt"));
	// Below a missing segment nothing is looked up, even a name that exists elsewhere.
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("немає/ваша тека")), Dir / P("немає/ваша тека"));
	// A file is no folder: nothing is below it.
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("ваша тека/підтека/файл.txt/далі")), Dir / P("Ваша Тека/Підтека/Файл.TXT/далі"));
}

TEST_F(ListedSpellingTest, AWildcardIsNeverMatchedAgainstAnotherName)
{
	// FindFirstFileExW would read these as patterns, and "Ваша*" would find "Ваша Тека".
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("Ваша*")), Dir / P("Ваша*"));
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("ваша тека/Підтек?/файл.txt")), Dir / P("Ваша Тека/Підтек?/файл.txt"));
	EXPECT_EQ(platform::GetListedSpelling(Dir / P("ваша тека/<")), Dir / P("Ваша Тека/<"));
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
