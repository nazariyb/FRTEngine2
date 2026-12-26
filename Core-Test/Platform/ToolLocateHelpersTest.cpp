// The helpers that locate a tool's executable without starting it (Platform/Process.h; M9c decision 15): FindSteamRoot
// answers Steam's folder or nullopt and never throws; GetProgramFilesDirs gives the known Program Files folders, each once;
// GetExecutableVersion reads an executable's version resource (VS_FIXEDFILEINFO's file version), and gives nullopt for a
// file without one or no file, at any path; GetExecutableSuffix is the platform's. They read the registry, the shell's
// known folders and files: nothing is started, nothing is written.
#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>
#include <optional>
#include <system_error>
#include <vector>

#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

#include <Windows.h>

using namespace frt;


namespace
{
FString ToText (const platform::SFileVersion& Version)
{
	return FString::Format("{}.{}.{}.{}", Version.Major, Version.Minor, Version.Build, Version.Revision);
}

bool IsSameFolder (const std::filesystem::path& A, const std::filesystem::path& B)
{
	const std::filesystem::path a = platform::NormalizePath(A);
	const std::filesystem::path b = platform::NormalizePath(B);
	return CompareStringOrdinal(
		a.c_str(), static_cast<int>(a.native().size()), b.c_str(), static_cast<int>(b.native().size()), TRUE)
		== CSTR_EQUAL;
}


// A directory of this test's own with a non-ASCII name, gone afterwards.
class ToolLocateHelpersTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Пошук 查找 {}", ::GetCurrentProcessId()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec));
	}

	virtual void TearDown () override
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
	}

	std::filesystem::path Dir;
};
}


TEST_F(ToolLocateHelpersTest, TheExecutableSuffixIsExe)
{
	EXPECT_EQ(platform::GetExecutableSuffix(), FStringView(".exe"));
}

TEST_F(ToolLocateHelpersTest, FindSteamRootAnswersOrGivesNulloptAndNeverThrows)
{
	std::optional<std::filesystem::path> root;
	EXPECT_NO_THROW(root = platform::FindSteamRoot());
	if (!root.has_value())
	{
		std::printf(
			"[ steam ] no Steam on this machine (HKCU\\Software\\Valve\\Steam\\SteamPath is not set, or names no folder)\n");
		return;
	}
	// An absolute folder that exists, normalized: Windows' separators, no trailing one. Compared as text: paths compare
	// equal whatever their separators, and the registry's value has '/' ("c:/program files (x86)/steam").
	EXPECT_TRUE(root->is_absolute());
	EXPECT_EQ(FString::FromPath(*root), FString::FromPath(platform::NormalizePath(*root)));
	const std::optional<platform::SFileStat> stat = platform::Stat(*root);
	ASSERT_TRUE(stat.has_value());
	EXPECT_TRUE(stat->bDirectory);
	std::printf("[ steam ] %s\n", FString::FromPath(*root).CStr());
}

TEST_F(ToolLocateHelpersTest, TheProgramFilesDirsAreTheKnownFoldersEachOnce)
{
	const std::vector<std::filesystem::path> folders = platform::GetProgramFilesDirs();
	ASSERT_FALSE(folders.empty());
	for (const std::filesystem::path& folder : folders)
	{
		EXPECT_TRUE(folder.is_absolute()) << FString::FromPath(folder).CStr();
		const std::optional<platform::SFileStat> stat = platform::Stat(folder);
		EXPECT_TRUE(stat.has_value() && stat->bDirectory) << FString::FromPath(folder).CStr();
	}
	for (size_t i = 0u; i < folders.size(); ++i)
	{
		for (size_t j = i + 1u; j < folders.size(); ++j)
		{
			EXPECT_FALSE(IsSameFolder(folders[i], folders[j])) << FString::FromPath(folders[i]).CStr();
		}
	}

	// The same folders Windows gives a 64-bit process as %ProgramFiles% and %ProgramFiles(x86)%, in that order.
	const std::filesystem::path programFiles = platform::GetEnvironmentPath("ProgramFiles");
	const std::filesystem::path programFilesX86 = platform::GetEnvironmentPath("ProgramFiles(x86)");
	ASSERT_FALSE(programFiles.empty());
	EXPECT_TRUE(IsSameFolder(folders[0], programFiles)) << FString::FromPath(folders[0]).CStr();
	if (!programFilesX86.empty() && !IsSameFolder(programFiles, programFilesX86))
	{
		ASSERT_EQ(folders.size(), 2u);
		EXPECT_TRUE(IsSameFolder(folders[1], programFilesX86)) << FString::FromPath(folders[1]).CStr();
	}
	else
	{
		EXPECT_EQ(folders.size(), 1u);
	}
}

TEST_F(ToolLocateHelpersTest, AnExecutablesVersionIsItsVersionResource)
{
	// notepad.exe has one: Windows 10 and 11 files say 10.0.<build>. Read from a copy outside the system folder, at a
	// non-ASCII path: in System32 itself Windows answers a process that is not manifested for Windows 8.1 or later (as
	// Core-Test is not) 6.2 for its own files' Major.Minor, a compatibility lie of GetFileVersionInfo; a tool's executable,
	// which is no system file, reads as it is.
	wchar_t system[MAX_PATH] = {};
	ASSERT_NE(GetSystemDirectoryW(system, MAX_PATH), 0u);
	const std::filesystem::path notepad = std::filesystem::path(system) / "notepad.exe";
	const std::filesystem::path copy = Dir / FStringView("Блокнот 记事本.exe").ToPath();
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::copy_file(notepad, copy, ec)) << ec.message();
	const std::optional<platform::SFileVersion> version = platform::GetExecutableVersion(copy);
	ASSERT_TRUE(version.has_value()) << FString::FromPath(copy).CStr();
	EXPECT_EQ(version->Major, 10u);
	EXPECT_EQ(version->Minor, 0u);
	EXPECT_GE(version->Build, 10240u);
	const FString systemDir = FString::FromPath(notepad.parent_path());
	std::printf("[ version ] notepad.exe copied out of %s: %s\n", systemDir.CStr(), ToText(*version).CStr());

	// The file in place: the same build and revision, whatever Major.Minor the lie gives.
	const std::optional<platform::SFileVersion> inPlace = platform::GetExecutableVersion(notepad);
	ASSERT_TRUE(inPlace.has_value());
	EXPECT_EQ(inPlace->Build, version->Build);
	EXPECT_EQ(inPlace->Revision, version->Revision);
	EXPECT_TRUE((inPlace->Major == 10u && inPlace->Minor == 0u) || (inPlace->Major == 6u && inPlace->Minor == 2u))
		<< ToText(*inPlace).CStr();
	std::printf("[ version ] %s in place: %s\n", FString::FromPath(notepad).CStr(), ToText(*inPlace).CStr());

	// Core-Test.exe: its own version resource, if its build gave it one, else none.
	const std::filesystem::path self = platform::GetExecutablePath();
	// RT_VERSION is resource type 16, named here in its wide form whatever UNICODE says.
	const bool bHasResource =
		FindResourceW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(VS_VERSION_INFO), MAKEINTRESOURCEW(16)) != nullptr;
	const std::optional<platform::SFileVersion> own = platform::GetExecutableVersion(self);
	EXPECT_EQ(own.has_value(), bHasResource);
	std::printf(
		"[ version ] %s has %s\n", FString::FromPath(self.filename()).CStr(),
		own.has_value() ? FString::Format("version resource {}", ToText(*own)).CStr() : "no version resource");

	// A file that is no executable, and no file.
	const std::filesystem::path text = Dir / FStringView("текст.exe").ToPath();
	ASSERT_TRUE(platform::WriteFileText(text, "not an executable"));
	EXPECT_FALSE(platform::GetExecutableVersion(text).has_value());
	EXPECT_FALSE(platform::GetExecutableVersion(Dir / FStringView("Немає.exe").ToPath()).has_value());
}
