// The bytes an operation of the asset writer replaces or trashes, kept for its undo (Assets/Meta/OpUndo.h). First what the
// keeping rests on: a second name of a file (platform::LinkOrCopyFile) still has the old bytes after an atomic replace, a trip
// to the Recycle Bin and back and a git checkout, and loses them only to a program that writes into the file itself.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Discovery/DiscoveryTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "Platform/RecycleBinTestUtils.h"

#include <filesystem>
#include <fstream>
#include <optional>
#include <random>
#include <vector>

#include "Containers/String.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

using namespace frt;


namespace
{
[[nodiscard]] FString ReadText (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes.has_value()
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), bytes->size()))
		: FString("(no file)");
}

[[nodiscard]] bool IsSameFile (const std::filesystem::path& One, const std::filesystem::path& Other)
{
	const std::optional<platform::SFileIdentity> identity = platform::GetFileIdentity(One);
	return identity.has_value() && identity == platform::GetFileIdentity(Other);
}

// "Core-Test --frt-test-child=write-in-place <file> <text>": writes text over the beginning of the file's own bytes, as a
// program does that saves without a temporary file.
int RunWriteInPlace (std::span<const FString> Arguments)
{
	if (Arguments.size() != 2u)
	{
		return 2;
	}
	std::fstream file(Arguments[0].ToPath(), std::ios::in | std::ios::out | std::ios::binary);
	file.write(Arguments[1].GetData(), static_cast<std::streamsize>(Arguments[1].Len()));
	file.close();
	return file ? 0 : 3;
}

const bool kbWriteInPlaceRegistered = test::RegisterChildMode("write-in-place", &RunWriteInPlace);

[[nodiscard]] int32 WriteInPlaceByAnotherProgram (const std::filesystem::path& File, FStringView Text)
{
	const std::vector<FString> arguments = {
		FString(test::ChildModeSwitch) + "write-in-place", FString::FromPath(File), FString(Text)
	};
	return test::RunProcess(platform::GetExecutablePath(), arguments).ExitCode;
}


// A file with its second name in another folder of the same volume, as an undo folder is to the content.
struct KeptFile_T
{
	explicit KeptFile_T (FStringView Name)
		: Tree("Друге ім'я")
	{
		std::random_device random;
		Stem = FString::Format("FRT Core-Test посилання {:08x}{:08x}", random(), random());
		Folder = Tree / "Вміст";
		File = Folder / FString(Stem + Name).ToPath();
		Kept = Tree / "Скасування" / FStringView("0").ToPath();
		EXPECT_TRUE(platform::MakeFolder(Folder));
		EXPECT_TRUE(platform::MakeFolder(Kept.parent_path()));
		EXPECT_TRUE(platform::WriteFileText(File, "old"));
		bool bLinked = false;
		FString error;
		EXPECT_TRUE(platform::LinkOrCopyFile(File, Kept, &error, &bLinked)) << error.CStr();
		EXPECT_TRUE(bLinked) << "the volume of %TEMP% has hard links";
		EXPECT_TRUE(IsSameFile(File, Kept));
	}

	test::discovery::CDiscoveryTree Tree;
	FString Stem;
	std::filesystem::path Folder;
	std::filesystem::path File;
	std::filesystem::path Kept;
};
}


TEST(OpUndoLinkTest, AReplacedFileLeavesItsOldBytesToTheSecondName)
{
	KeptFile_T kept(".txt");
	const std::filesystem::path temp = kept.Folder / "new.tmp";
	ASSERT_TRUE(platform::WriteFileText(temp, "new"));
	FString error;
	ASSERT_TRUE(platform::ReplaceFileAtomic(temp, kept.File, &error)) << error.CStr();
	EXPECT_EQ(ReadText(kept.File), "new");
	EXPECT_EQ(ReadText(kept.Kept), "old");
	EXPECT_FALSE(IsSameFile(kept.File, kept.Kept));

	// From now on nobody can reach the kept bytes through the file's own name, not even by writing in place.
	ASSERT_EQ(WriteInPlaceByAnotherProgram(kept.File, "NEW"), 0);
	EXPECT_EQ(ReadText(kept.File), "NEW");
	EXPECT_EQ(ReadText(kept.Kept), "old");
}

TEST(OpUndoLinkTest, ATripToTheRecycleBinAndBackLeavesTheSecondNameItsBytes)
{
	KeptFile_T kept(".txt");
	FString error;
	ASSERT_TRUE(platform::MoveToTrash(kept.File, &error)) << error.CStr();
	EXPECT_FALSE(platform::Stat(kept.File).has_value());
	EXPECT_EQ(ReadText(kept.Kept), "old");

	ASSERT_EQ(test::RestoreFromRecycleBin(kept.Stem, kept.Folder), 1u);
	EXPECT_EQ(ReadText(kept.File), "old");
	EXPECT_EQ(ReadText(kept.Kept), "old");
	// Restored by hand it is one file with two names again: what is written into it is written into the kept bytes.
	EXPECT_TRUE(IsSameFile(kept.File, kept.Kept));
	EXPECT_EQ(test::PurgeFromRecycleBin(kept.Stem, kept.Folder), 0u) << "nothing of it is left in the Bin";
}

TEST(OpUndoLinkTest, AGitCheckoutLeavesTheOldBytesToTheSecondName)
{
	const std::filesystem::path git = platform::FindOnPath("git");
	if (git.empty())
	{
		GTEST_SKIP() << "git is not on PATH";
	}
	KeptFile_T kept(".txt");
	const auto run = [&] (std::vector<FString> Arguments)
	{
		const test::SProcessResult result = test::RunGit(git, kept.Folder, std::move(Arguments));
		EXPECT_EQ(result.ExitCode, 0) << result.Errors.CStr();
	};
	run({ "init", "-q", "-b", "main" });
	run({ "add", "-A" });
	run({ "commit", "-q", "-m", "old" });
	ASSERT_TRUE(platform::WriteFileAtomic(kept.File, FStringView("newer"), false));
	run({ "commit", "-q", "-a", "-m", "newer" });
	run({ "checkout", "-q", "HEAD~1", "--", "." });
	ASSERT_EQ(ReadText(kept.File), "old");

	// The second name belongs to the file of the first commit again; git puts another file in its place.
	std::filesystem::remove(kept.Kept);
	ASSERT_TRUE(platform::LinkOrCopyFile(kept.File, kept.Kept));
	run({ "checkout", "-q", "HEAD", "--", "." });
	run({ "checkout", "-q", "main", "--", "." });
	EXPECT_EQ(ReadText(kept.File), "newer");
	EXPECT_EQ(ReadText(kept.Kept), "old");
}

TEST(OpUndoLinkTest, AWriteInPlaceTakesTheOldBytesFromTheSecondNameToo)
{
	KeptFile_T kept(".txt");
	ASSERT_EQ(WriteInPlaceByAnotherProgram(kept.File, "NEW"), 0);
	EXPECT_EQ(ReadText(kept.File), "NEW");
	EXPECT_EQ(ReadText(kept.Kept), "NEW") << "the one way to lose them: an undo compares the kept file's hash first";
}

// More names than a file can have (NTFS: 1024): what would be the next one is a copy.
TEST(OpUndoLinkTest, AFileThatTakesNoMoreNamesIsCopied)
{
	KeptFile_T kept(".txt");
	bool bLinked = true;
	FString error;
	std::filesystem::path last;
	for (uint32 name = 0u; name < 1100u && bLinked; ++name)
	{
		last = kept.Kept.parent_path() / FString::Format("n{}", name).ToPath();
		ASSERT_TRUE(platform::LinkOrCopyFile(kept.File, last, &error, &bLinked)) << error.CStr();
	}
	EXPECT_FALSE(bLinked);
	EXPECT_EQ(ReadText(last), "old");
	EXPECT_FALSE(IsSameFile(kept.File, last));
	ASSERT_EQ(WriteInPlaceByAnotherProgram(kept.File, "NEW"), 0);
	EXPECT_EQ(ReadText(last), "old");

	// Neither a link nor a copy lands on a file that is there.
	EXPECT_FALSE(platform::LinkOrCopyFile(kept.File, last, &error));
	EXPECT_EQ(ReadText(last), "old");
}
