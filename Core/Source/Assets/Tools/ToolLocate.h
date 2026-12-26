#pragma once

#include <filesystem>
#include <optional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Tools/ExternalTool.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Platform/Process.h"


/**
 * Locating a tool's executable without starting it (design §7.12 "Locating Blender"; M9c decision 15). Portable Core code:
 * the platform answers where programs and Steam live (platform::GetProgramFilesDirs, FindSteamRoot) and what version an
 * executable carries (platform::GetExecutableVersion); this file turns that into the one ordered candidate list. The
 * tool's own facts - its install folders, its executable's name, its minimum version - are an SToolInstallLayout its tool
 * gives (Blender's: BlenderTool.cpp).
 *
 * - **An explicit setting wins** ([Tools] <ExeSetting>=, from any config layer). It is used as given: a value that names no
 *   file is unavailable with "<Tool> not found at <path> ([Tools] <ExeSetting>)", and there is no fallback to auto-detect.
 * - **Otherwise auto-detect**, in exactly these places and no others (no PATH, no file association, no registry key of the
 *   tool's own - so empty roots find nothing, on any machine):
 *   1. every "<Program Files>/<ProgramFilesVendor>/<ProgramFilesPrefix>*" folder's <ExeName>, for each Program Files
 *      folder in its order and the folders below it by name (ordinal, ignoring case);
 *   2. "steamapps/common/<SteamAppFolder>/<ExeName>" in every Steam library: the libraries libraryfolders.vdf lists
 *      under the Steam root (its "path" values, \\ escapes undone), with the root itself first when the file does not
 *      list it.
 *   A candidate is a regular file of exactly that name (so a GUI wrapper such as blender-launcher.exe beside it never is),
 *   listed once even when two roots reach it. Version folders beside an executable are never read: Steam leaves stale
 *   4.0-5.2 folders that hold no executable.
 * - **The order**: the executable's file version, highest first; ties, and executables without a version resource (after
 *   every one with), keep the search order above. The first one is located.
 * - **The minimum.** A located executable whose file version is known and lower than MinVersion is unavailable with "<Tool>
 *   <v> is older than <min> (<path>)"; one without a version resource is accepted (its process's hello still checks the
 *   exporter's arguments, decision 20).
 *
 * The file version only orders candidates; a process's hello is the tool's identity (decision 16). Any thread: a few
 * stats, one directory listing per Program Files vendor folder, and libraryfolders.vdf.
 */
namespace frt::assets
{
// Where auto-detect looks: the platform's folders, or a test's (CExternalTools::SetLocatorRootsForTest).
struct SToolSearchRoots
{
	std::vector<std::filesystem::path> ProgramFiles;
	std::optional<std::filesystem::path> SteamRoot;
};


// Where a tool installs, and the oldest version that is accepted (a tool's facts).
struct SToolInstallLayout
{
	FStringView ProgramFilesVendor;      // "Blender Foundation"
	FStringView ProgramFilesPrefix;      // "Blender ": the vendor folder's "Blender *" folders
	FStringView SteamAppFolder;          // "Blender": steamapps/common/Blender
	FStringView ExeName;                 // "blender.exe" (name and the platform's executable suffix)
	platform::SFileVersion MinVersion;   // { 4, 2 }
};


// Where a candidate was found (its source, for ties).
enum class EToolCandidateSource : uint8
{
	ProgramFiles,
	Steam,
};


struct SToolCandidate
{
	std::filesystem::path Exe;                       // absolute, lexically normal
	std::optional<platform::SFileVersion> Version;   // its version resource; nullopt without one
	EToolCandidateSource Source = EToolCandidateSource::ProgramFiles;
};


// What a locate found: Exe and its Version when bFound; else Reason in IMP010's words (empty for the plain "not found",
// which DescribeToolUnavailable writes) and, for a too-old executable, the Exe it rejected.
struct SToolLocation
{
	bool bFound = false;
	std::filesystem::path Exe;
	std::optional<platform::SFileVersion> Version;
	FString Reason;
};


// An executable's file version: platform::GetExecutableVersion, or a test's stand-in.
using FToolVersionQuery = TFunctionRef<std::optional<platform::SFileVersion>(const std::filesystem::path& Exe)>;

// The "path" values of libraryfolders.vdf's "libraryfolders" block, in file order, with KeyValues escapes undone (\\ \"
// \n \t). Steam's older form, a library as a numbered key's value, is read too. A malformed file gives the paths read
// before the fault.
[[nodiscard]] FRT_CORE_API std::vector<std::filesystem::path> ParseSteamLibraryFolders (FStringView Vdf);
// Every Steam library under SteamRoot: the root first unless the file lists it, then steamapps/libraryfolders.vdf's, each
// once (paths compared as NormalizePath and GetRelativePath compare). Just the root when the file is missing or unreadable.
[[nodiscard]] FRT_CORE_API std::vector<std::filesystem::path> ListSteamLibraries (
	const std::filesystem::path& SteamRoot);

// Every candidate of Layout under Roots, in the order above (highest version first; ties by search order).
[[nodiscard]] FRT_CORE_API std::vector<SToolCandidate> FindToolCandidates (
	const SToolInstallLayout& Layout,
	const SToolSearchRoots& Roots,
	FToolVersionQuery GetVersion);
/**
 * Where Tool is: ExplicitExe when it is set (decision 15's explicit-wins rule, Tool.ExeSetting naming the setting in the
 * reason), else the first of FindToolCandidates; then the minimum-version check.
 */
[[nodiscard]] FRT_CORE_API SToolLocation LocateToolExecutable (
	const SExternalToolInfo& Tool,
	FStringView ExplicitExe,
	const SToolInstallLayout& Layout,
	const SToolSearchRoots& Roots,
	FToolVersionQuery GetVersion);

// "5.3" for { 5, 3, 0, 0 }, "4.2.1" for { 4, 2, 1, 0 }, "1.2.3.4" for all four: how a reason names a file version.
[[nodiscard]] FRT_CORE_API FString FormatFileVersion (const platform::SFileVersion& Version);
// -1, 0 or 1: Major, then Minor, Build and Revision.
[[nodiscard]] FRT_CORE_API int32 CompareFileVersions (
	const platform::SFileVersion& A,
	const platform::SFileVersion& B) noexcept;
}
