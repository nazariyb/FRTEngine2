// Locating a tool without starting it (Assets/Tools/ToolLocate.h; M9c decision 15), through the roots seam: temporary
// Program Files and Steam trees under a scratch folder with a non-ASCII name, fake blender.exe files whose versions come
// from the version query's stand-in (as SToolLocatorRoots::Versions gives them), and Blender's install layout. Invariants:
// - an explicit setting wins over every candidate found, and one that names no file (or a folder) is unavailable with
//   "Blender not found at <path> ([Tools] BlenderExe)", with no fallback to auto-detect;
// - candidates are ordered by file version, highest first, across Program Files and Steam; ties keep the search order
//   (Program Files folders in order, then the Steam root, then the libraries libraryfolders.vdf lists); an executable
//   without a version comes after every one with;
// - only "<Program Files>/Blender Foundation/Blender */blender.exe" and "steamapps/common/Blender/blender.exe" are
//   candidates: blender-launcher.exe never is, version folders are never read, other folders are not looked in;
// - empty roots find nothing, whatever the machine has (FakeExternalToolTest relies on it), and the plain "not found" has
//   no reason of its own; nothing found under real but empty roots either;
// - a located executable older than 4.2 is unavailable with "Blender <v> is older than 4.2 (<path>)", explicit or found;
// - libraryfolders.vdf's "path" values are read with their \\ escapes undone (Steam's older numbered form too, comments
//   skipped, nested blocks ignored, a malformed file keeps what came before the fault), and the Steam root is a library
//   whether or not the file lists it, each library once.
// Seen failing: the explicit setting's fallback to auto-detect (the missing case found Steam's), the sort without its
// version comparison (the highest-first case kept the search order), the Steam root not added (the unlisted-root case found
// nothing), the escapes kept (the parse case read "\\\\"), and every exe name accepted (the launcher counted).
// Through CExternalTools (ToolLocateTest.TheRegistryLocatesInTheSeamsRootsOnly, dev builds): its Blender is located in the
// locator seam's roots exactly - the highest version there, by the seam's version stand-in - and with empty roots it is
// found nowhere, on this machine too (S0's request 9: never the platform's folders).
// Seen failing (the registry case): the empty seam roots replaced by the platform's (found Steam's Blender on this PC).
// Every configuration: no process; the cases but the registry one pass the roots in directly.
#include <gtest/gtest.h>

#include <filesystem>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

#include "Assets/Tools/ExternalTools.h"
#include "BuildConfig.h"
#include "Assets/Tools/ToolLocate.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// Blender's install layout (decision 15), as BlenderTool gives it.
constexpr SToolInstallLayout BlenderLayout {
	"Blender Foundation", "Blender ", "Blender", "blender.exe", platform::SFileVersion { 4u, 2u, 0u, 0u }
};
constexpr SExternalToolInfo Blender { "Blender", "BlenderExe", true };

platform::SFileVersion V (uint16 Major, uint16 Minor, uint16 Build = 0u)
{
	return platform::SFileVersion { Major, Minor, Build, 0u };
}

FString Escaped (const std::filesystem::path& Path)
{
	return FString::FromPath(Path, EPathStyle::Preferred).Replace("\\", "\\\\");
}
}


class ToolLocateTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Пошук 工具 {}", platform::GetCurrentProcessId()).ToPath()
			/ FStringView(test->name()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
		ProgramFiles = Dir / FStringView("Program Files").ToPath();
		ProgramFilesX86 = Dir / FStringView("Program Files (x86)").ToPath();
		SteamRoot = Dir / FStringView("Steam").ToPath();
		Library = Dir / FStringView("Бібліотека Steam").ToPath();
	}

	virtual void TearDown () override
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::remove(Dir.parent_path(), ec);
	}

	// A fake executable at Path, reporting Version (none: no version resource).
	std::filesystem::path MakeExe (const std::filesystem::path& Path, std::optional<platform::SFileVersion> Version)
	{
		EXPECT_TRUE(platform::WriteFileBytes(Path, FStringView("MZ fake").AsBytes())) << FString::FromPath(Path).CStr();
		if (Version.has_value())
		{
			Versions.emplace_back(platform::NormalizePath(Path), *Version);
		}
		return platform::NormalizePath(Path);
	}

	std::filesystem::path ProgramFilesExe (
		const std::filesystem::path& Root,
		FStringView Folder,
		std::optional<platform::SFileVersion> Version)
	{
		return MakeExe(Root / FStringView("Blender Foundation").ToPath() / Folder.ToPath() / "blender.exe", Version);
	}

	std::filesystem::path SteamExe (
		const std::filesystem::path& LibraryRoot,
		std::optional<platform::SFileVersion> Version)
	{
		return MakeExe(LibraryRoot / "steamapps" / "common" / "Blender" / "blender.exe", Version);
	}

	// SteamRoot's libraryfolders.vdf, listing Libraries in order (Steam's 2021+ form, escapes as Steam writes them).
	void WriteLibraryFolders (const std::vector<std::filesystem::path>& Libraries)
	{
		FString vdf = "\"libraryfolders\"\n{\n";
		for (size_t i = 0u; i < Libraries.size(); ++i)
		{
			vdf += FString::Format(
				"\t\"{}\"\n\t{{\n\t\t\"path\"\t\t\"{}\"\n\t\t\"label\"\t\t\"\"\n\t\t\"apps\"\n\t\t{{\n\t\t\t\"365670\"\t\t\"1234\"\n\t\t}}\n\t}}\n",
				i, Escaped(Libraries[i]));
		}
		vdf += "}\n";
		ASSERT_TRUE(platform::WriteFileText(SteamRoot / "steamapps" / "libraryfolders.vdf", vdf));
	}

	[[nodiscard]] std::optional<platform::SFileVersion> VersionOf (const std::filesystem::path& Exe) const
	{
		for (const auto& [path, version] : Versions)
		{
			if (platform::GetRelativePath(Exe, path) == std::optional<FString>(FString()))
			{
				return version;
			}
		}
		return std::nullopt;
	}

	[[nodiscard]] SToolSearchRoots AllRoots () const
	{
		return SToolSearchRoots { { ProgramFiles, ProgramFilesX86 }, SteamRoot };
	}

	[[nodiscard]] SToolLocation Locate (FStringView Explicit, const SToolSearchRoots& Roots) const
	{
		return LocateToolExecutable(
			Blender, Explicit, BlenderLayout, Roots,
			[this] (const std::filesystem::path& Exe) { return VersionOf(Exe); });
	}

	[[nodiscard]] std::vector<SToolCandidate> Candidates (const SToolSearchRoots& Roots) const
	{
		return FindToolCandidates(
			BlenderLayout, Roots, [this] (const std::filesystem::path& Exe) { return VersionOf(Exe); });
	}

	std::filesystem::path Dir;
	std::filesystem::path ProgramFiles;
	std::filesystem::path ProgramFilesX86;
	std::filesystem::path SteamRoot;
	std::filesystem::path Library;
	std::vector<std::pair<std::filesystem::path, platform::SFileVersion>> Versions;
};


TEST_F(ToolLocateTest, AnExplicitSettingWinsOverEveryCandidate)
{
	(void)SteamExe(SteamRoot, V(5u, 3u));
	const std::filesystem::path chosen = MakeExe(Dir / FStringView("Мій Blender").ToPath() / "blender.exe", V(4u, 2u));
	const SToolLocation location = Locate(FString::FromPath(chosen), AllRoots());
	ASSERT_TRUE(location.bFound) << location.Reason.CStr();
	EXPECT_EQ(location.Exe, chosen);
	ASSERT_TRUE(location.Version.has_value());
	EXPECT_EQ(FormatFileVersion(*location.Version), "4.2");
	EXPECT_TRUE(location.Reason.IsEmpty());
}

TEST_F(ToolLocateTest, AnExplicitSettingThatNamesNoFileIsNotFoundWithoutAFallback)
{
	(void)SteamExe(SteamRoot, V(5u, 3u));
	(void)ProgramFilesExe(ProgramFiles, "Blender 5.3", V(5u, 3u));
	ASSERT_EQ(Candidates(AllRoots()).size(), 2u) << "auto-detect would find two";

	const FString missing = FString::FromPath(Dir / FStringView("ніде").ToPath() / "blender.exe");
	const SToolLocation location = Locate(missing, AllRoots());
	EXPECT_FALSE(location.bFound);
	EXPECT_TRUE(location.Exe.empty()) << "no candidate stands in for the setting";
	EXPECT_EQ(location.Reason, FString::Format("Blender not found at {} ([Tools] BlenderExe)", missing));

	SToolStatus status;
	status.Info = Blender;
	status.Reason = location.Reason;
	EXPECT_EQ(DescribeToolUnavailable(status), location.Reason) << "IMP010's text is the reason";

	const SToolLocation folder = Locate(FString::FromPath(Dir), AllRoots());
	EXPECT_FALSE(folder.bFound) << "a folder is not an executable";
	EXPECT_TRUE(folder.Reason.StartsWith("Blender not found at ")) << folder.Reason.CStr();
}

TEST_F(ToolLocateTest, TheHighestVersionComesFirstAcrossSources)
{
	const std::filesystem::path programFiles = ProgramFilesExe(ProgramFiles, "Blender 4.5", V(4u, 5u));
	const std::filesystem::path steam = SteamExe(SteamRoot, V(5u, 3u, 1u));
	const std::vector<SToolCandidate> candidates = Candidates(AllRoots());
	ASSERT_EQ(candidates.size(), 2u);
	EXPECT_EQ(candidates[0].Exe, steam);
	EXPECT_EQ(candidates[0].Source, EToolCandidateSource::Steam);
	EXPECT_EQ(candidates[1].Exe, programFiles);
	EXPECT_EQ(candidates[1].Source, EToolCandidateSource::ProgramFiles);
	EXPECT_EQ(Locate("", AllRoots()).Exe, steam);

	// The other way round: Program Files' is newer.
	Versions.clear();
	Versions.emplace_back(programFiles, V(5u, 4u));
	Versions.emplace_back(steam, V(5u, 3u, 1u));
	EXPECT_EQ(Locate("", AllRoots()).Exe, programFiles);

	// Builds count: 5.3.1 over 5.3.
	const std::filesystem::path older = ProgramFilesExe(ProgramFilesX86, "Blender 5.3", V(5u, 3u));
	Versions.clear();
	Versions.emplace_back(programFiles, V(4u, 5u));
	Versions.emplace_back(steam, V(5u, 3u, 1u));
	Versions.emplace_back(older, V(5u, 3u));
	const std::vector<SToolCandidate> three = Candidates(AllRoots());
	ASSERT_EQ(three.size(), 3u);
	EXPECT_EQ(three[0].Exe, steam);
	EXPECT_EQ(three[1].Exe, older);
	EXPECT_EQ(three[2].Exe, programFiles);
}

TEST_F(ToolLocateTest, TiesKeepTheSearchOrder)
{
	// Same version everywhere: Program Files folders in order and by name, then the Steam root, then the listed libraries
	// in the file's order; an executable without a version after every one with.
	const std::filesystem::path unversioned = ProgramFilesExe(ProgramFiles, "Blender 0 dev", std::nullopt);
	const std::filesystem::path pfB = ProgramFilesExe(ProgramFiles, "blender 5.3 b", V(5u, 3u));
	const std::filesystem::path pfA = ProgramFilesExe(ProgramFiles, "Blender 5.3 a", V(5u, 3u));
	const std::filesystem::path pfX86 = ProgramFilesExe(ProgramFilesX86, "Blender 5.3", V(5u, 3u));
	const std::filesystem::path root = SteamExe(SteamRoot, V(5u, 3u));
	const std::filesystem::path other = Dir / FStringView("Інша бібліотека").ToPath();
	const std::filesystem::path listedSecond = SteamExe(other, V(5u, 3u));
	const std::filesystem::path listedFirst = SteamExe(Library, V(5u, 3u));
	WriteLibraryFolders({ Library, other });

	const std::vector<SToolCandidate> candidates = Candidates(AllRoots());
	std::vector<std::filesystem::path> order;
	for (const SToolCandidate& candidate : candidates)
	{
		order.push_back(candidate.Exe);
	}
	EXPECT_EQ(
		order, (std::vector<std::filesystem::path> { pfA, pfB, pfX86, root, listedFirst, listedSecond, unversioned }));
	EXPECT_FALSE(candidates.back().Version.has_value());
	EXPECT_EQ(Locate("", AllRoots()).Exe, pfA);

	// Two roots reaching one executable list it once.
	const SToolSearchRoots twice { { ProgramFiles, ProgramFiles }, SteamRoot };
	EXPECT_EQ(Candidates(twice).size(), candidates.size() - 1u);
}

TEST_F(ToolLocateTest, OnlyTheToolsOwnExecutableInItsOwnFoldersIsACandidate)
{
	// Steam's folder: the GUI wrapper and stale version folders, no blender.exe.
	const std::filesystem::path steamFolder = SteamRoot / "steamapps" / "common" / "Blender";
	(void)MakeExe(steamFolder / "blender-launcher.exe", V(5u, 3u));
	for (const FStringView stale : { FStringView("4.0"), FStringView("4.1"), FStringView("5.2") })
	{
		ASSERT_TRUE(platform::WriteFileText(steamFolder / stale.ToPath() / "python" / "README.txt", "stale"));
	}
	(void)MakeExe(steamFolder / "5.2" / "blender.exe", V(5u, 2u));   // never looked for in a version folder
	// Program Files: a launcher alone, and a folder that is not "Blender *".
	(void)MakeExe(
		ProgramFiles / FStringView("Blender Foundation").ToPath() / "Blender 5.3" / "blender-launcher.exe", V(5u, 3u));
	(void)MakeExe(ProgramFiles / FStringView("Blender Foundation").ToPath() / "Tools" / "blender.exe", V(9u, 0u));
	(void)MakeExe(ProgramFiles / "Blender" / "blender.exe", V(9u, 0u));
	EXPECT_TRUE(Candidates(AllRoots()).empty());
	EXPECT_FALSE(Locate("", AllRoots()).bFound);

	// The executable's own version decides, never a folder's name.
	const std::filesystem::path exe = SteamExe(SteamRoot, V(5u, 3u));
	const std::vector<SToolCandidate> candidates = Candidates(AllRoots());
	ASSERT_EQ(candidates.size(), 1u);
	EXPECT_EQ(candidates[0].Exe, exe);
	EXPECT_EQ(FormatFileVersion(*candidates[0].Version), "5.3");
}

TEST_F(ToolLocateTest, NothingIsFoundWithEmptyRootsOrEmptyFolders)
{
	// No roots and no setting: nothing, on any machine (no PATH, no file association, no registry of the tool's own).
	const SToolLocation none = Locate("", SToolSearchRoots {});
	EXPECT_FALSE(none.bFound);
	EXPECT_TRUE(none.Reason.IsEmpty()) << "the plain 'not found'";
	EXPECT_TRUE(none.Exe.empty());
	SToolStatus status;
	status.Info = Blender;
	status.Reason = none.Reason;
	EXPECT_EQ(
		DescribeToolUnavailable(status), "Blender not found: set `[Tools] BlenderExe=` in `Local/UserSettings.ini`");

	// Roots that exist but hold nothing, and roots that do not exist.
	std::error_code ec;
	std::filesystem::create_directories(ProgramFiles, ec);
	std::filesystem::create_directories(SteamRoot / "steamapps", ec);
	EXPECT_FALSE(Locate("", AllRoots()).bFound);
	const SToolSearchRoots absent { { Dir / "nowhere" }, Dir / "no steam" };
	EXPECT_FALSE(Locate("", absent).bFound);
	EXPECT_TRUE(Candidates(absent).empty());
}

TEST_F(ToolLocateTest, AVersionBelowTheMinimumIsUnavailable)
{
	const std::filesystem::path old = SteamExe(SteamRoot, V(4u, 1u));
	const SToolLocation found = Locate("", AllRoots());
	EXPECT_FALSE(found.bFound);
	EXPECT_EQ(found.Reason, FString::Format("Blender 4.1 is older than 4.2 ({})", FString::FromPath(old)));
	EXPECT_EQ(found.Exe, old) << "the executable it rejected";

	const std::filesystem::path explicitOld = MakeExe(Dir / "old" / "blender.exe", V(3u, 6u, 5u));
	const SToolLocation given = Locate(FString::FromPath(explicitOld), AllRoots());
	EXPECT_FALSE(given.bFound);
	EXPECT_EQ(given.Reason, FString::Format("Blender 3.6.5 is older than 4.2 ({})", FString::FromPath(explicitOld)));

	// 4.2 itself is accepted, and so is an executable without a version resource (its hello checks the exporter).
	Versions.clear();
	Versions.emplace_back(old, V(4u, 2u));
	EXPECT_TRUE(Locate("", AllRoots()).bFound);
	Versions.clear();
	EXPECT_TRUE(Locate("", AllRoots()).bFound);
}

TEST_F(ToolLocateTest, LibraryFoldersVdfIsReadWithItsEscapesUndone)
{
	// This PC's shape (decision 15's table), with an apps block and a comment.
	const FStringView vdf =
		"// written by Steam\n"
		"\"libraryfolders\"\n{\n"
		"\t\"0\"\n\t{\n\t\t\"path\"\t\t\"C:\\\\Program Files (x86)\\\\Steam\"\n\t\t\"label\"\t\t\"\"\n"
		"\t\t\"apps\"\n\t\t{\n\t\t\t\"228980\"\t\t\"1\"\n\t\t}\n\t}\n"
		"\t\"1\"\n\t{\n\t\t\"PATH\"\t\t\"G:\\\\SteamLibrary\"\n\t}\n"
		"\t\"2\"\n\t{\n\t\t\"path\"\t\t\"P:\\\\Бібліотека \\\"Steam\\\"\"\n\t}\n"
		"}\n";
	const std::vector<std::filesystem::path> libraries = ParseSteamLibraryFolders(vdf);
	ASSERT_EQ(libraries.size(), 3u);
	EXPECT_EQ(FString::FromPath(libraries[0]), "C:\\Program Files (x86)\\Steam");
	EXPECT_EQ(FString::FromPath(libraries[1]), "G:\\SteamLibrary");
	EXPECT_EQ(FString::FromPath(libraries[2]), "P:\\Бібліотека \"Steam\"");

	// Steam's older form: a library is a numbered key's value; other keys are not libraries.
	const std::vector<std::filesystem::path> old = ParseSteamLibraryFolders(
		"\"LibraryFolders\"\n{\n\t\"TimeNextStatsReport\"\t\t\"1700000000\"\n\t\"ContentStatsID\"\t\t\"-123\"\n\t\"1\"\t\t\"D:\\\\Games\\\\Steam\"\n}\n");
	ASSERT_EQ(old.size(), 1u);
	EXPECT_EQ(FString::FromPath(old[0]), "D:\\Games\\Steam");

	// A malformed file keeps what came before the fault; a file of another kind gives nothing.
	const std::vector<std::filesystem::path> cut =
		ParseSteamLibraryFolders("\"libraryfolders\" { \"0\" { \"path\" \"E:\\\\A\" } \"1\" { \"path\" \"E:\\\\B");
	ASSERT_EQ(cut.size(), 1u);
	EXPECT_EQ(FString::FromPath(cut[0]), "E:\\A");
	EXPECT_TRUE(ParseSteamLibraryFolders("\"config\" { \"0\" { \"path\" \"E:\\\\A\" } }").empty());
	EXPECT_TRUE(ParseSteamLibraryFolders("").empty());
	EXPECT_TRUE(ParseSteamLibraryFolders("}}}}").empty());
}

TEST_F(ToolLocateTest, TheSteamRootIsALibraryWhetherOrNotTheFileListsIt)
{
	std::error_code ec;
	std::filesystem::create_directories(SteamRoot, ec);
	EXPECT_EQ(
		ListSteamLibraries(SteamRoot), (std::vector<std::filesystem::path> { platform::NormalizePath(SteamRoot) }))
		<< "no file: the root alone";

	WriteLibraryFolders({ Library });
	EXPECT_EQ(
		ListSteamLibraries(SteamRoot),
		(std::vector<std::filesystem::path> { platform::NormalizePath(SteamRoot), platform::NormalizePath(Library) }));

	// Listed (in another case, after another library): the file's order, and each library once.
	const std::filesystem::path upper = FString::FromPath(SteamRoot).ToUpper().ToPath();
	WriteLibraryFolders({ Library, upper, Library });
	const std::vector<std::filesystem::path> listed = ListSteamLibraries(SteamRoot);
	ASSERT_EQ(listed.size(), 2u);
	EXPECT_EQ(listed[0], platform::NormalizePath(Library));
	EXPECT_EQ(listed[1], platform::NormalizePath(upper));

	// Found through the root when the file lists no library.
	WriteLibraryFolders({});
	const std::filesystem::path exe = SteamExe(SteamRoot, V(5u, 3u));
	EXPECT_EQ(Locate("", SToolSearchRoots { {}, SteamRoot }).Exe, exe);
}

TEST(ToolLocateVersionTest, VersionsFormatAndCompareFieldByField)
{
	EXPECT_EQ(FormatFileVersion(platform::SFileVersion { 5u, 3u, 0u, 0u }), "5.3");
	EXPECT_EQ(FormatFileVersion(platform::SFileVersion { 4u, 2u, 1u, 0u }), "4.2.1");
	EXPECT_EQ(FormatFileVersion(platform::SFileVersion { 1u, 2u, 0u, 4u }), "1.2.0.4");
	EXPECT_LT(
		CompareFileVersions(platform::SFileVersion { 4u, 10u, 0u, 0u }, platform::SFileVersion { 5u, 0u, 0u, 0u }), 0);
	EXPECT_GT(
		CompareFileVersions(platform::SFileVersion { 4u, 10u, 0u, 0u }, platform::SFileVersion { 4u, 2u, 0u, 0u }), 0)
		<< "numeric, not text";
	EXPECT_GT(
		CompareFileVersions(platform::SFileVersion { 5u, 3u, 1u, 0u }, platform::SFileVersion { 5u, 3u, 0u, 9u }), 0);
	EXPECT_EQ(
		CompareFileVersions(platform::SFileVersion { 5u, 3u, 1u, 2u }, platform::SFileVersion { 5u, 3u, 1u, 2u }), 0);
}


#if FRT_WITH_DEV_TOOLS
// The registry's Blender locates in the seam's roots exactly (request 9): their highest candidate, and with empty roots
// nothing, whatever this machine has.
TEST_F(ToolLocateTest, TheRegistryLocatesInTheSeamsRootsOnly)
{
	struct SReset
	{
		~SReset () { CExternalTools::Get().ResetForTest(); }
	} reset;
	CExternalTools& tools = CExternalTools::Get();
	tools.ResetForTest();
	const std::filesystem::path programFiles = ProgramFilesExe(ProgramFiles, "Blender 4.5", V(4u, 5u));
	const std::filesystem::path steam = SteamExe(SteamRoot, V(5u, 3u, 1u));
	SToolLocatorRoots roots;
	roots.ProgramFiles = { ProgramFiles, ProgramFilesX86 };
	roots.SteamRoot = SteamRoot;
	roots.Versions = Versions;
	tools.SetLocatorRootsForTest(roots);
	tools.Configure(SToolSettings {});
	const SToolStatus found = tools.GetStatus("Blender");
	ASSERT_TRUE(found.bAvailable) << found.Reason.CStr();
	EXPECT_EQ(found.Exe, FString::FromPath(platform::NormalizePath(steam), EPathStyle::Generic))
		<< "the highest version in the seam's roots";

	tools.SetLocatorRootsForTest(SToolLocatorRoots {});
	const SToolStatus none = tools.GetStatus("Blender");
	EXPECT_FALSE(none.bAvailable) << "empty roots: found nowhere, never in the platform's folders";
	EXPECT_EQ(
		DescribeToolUnavailable(none), "Blender not found: set `[Tools] BlenderExe=` in `Local/UserSettings.ini`");
	EXPECT_TRUE(none.Exe.IsEmpty());
	EXPECT_GT(none.Generation, found.Generation);
	EXPECT_EQ(tools.GetCounters().Starts, 0u);
	(void)programFiles;
}
#endif
