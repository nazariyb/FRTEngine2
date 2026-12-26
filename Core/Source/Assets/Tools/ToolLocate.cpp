#include "Assets/Tools/ToolLocate.h"

#include <algorithm>
#include <tuple>

#include "Platform/FileSystem.h"
#include "Platform/Platform.h"


namespace frt::assets
{
namespace
{
// Nesting deeper than this in a .vdf is not Steam's: the parse stops there (a hostile file never recurses without end).
constexpr uint32 VdfMaxDepth = 16u;


// libraryfolders.vdf's tokens: quoted strings (escapes undone), bare words, braces; "//" comments skipped.
class CVdfTokenizer
{
public:
	enum class EToken : uint8
	{
		End,
		Open,
		Close,
		Text,
		Fault,   // an unterminated quoted string
	};

	explicit CVdfTokenizer (FStringView InText)
		: Text(InText)
	{}

	EToken Next (FString& Out)
	{
		Out.Clear();
		SkipSpaceAndComments();
		if (At >= Text.Len())
		{
			return EToken::End;
		}
		const char c = Text[At];
		if (c == '{')
		{
			++At;
			return EToken::Open;
		}
		if (c == '}')
		{
			++At;
			return EToken::Close;
		}
		if (c == '"')
		{
			++At;
			while (At < Text.Len())
			{
				const char d = Text[At++];
				if (d == '"')
				{
					return EToken::Text;
				}
				if (d == '\\' && At < Text.Len())
				{
					const char e = Text[At++];
					switch (e)
					{
						case '\\': Out += '\\'; break;
						case '"': Out += '"'; break;
						case 'n': Out += '\n'; break;
						case 't': Out += '\t'; break;
						// Not an escape KeyValues knows: kept as written.
						default:
							Out += '\\';
							Out += e;
							break;
					}
					continue;
				}
				Out += d;
			}
			return EToken::Fault;
		}
		while (At < Text.Len())
		{
			const char d = Text[At];
			if (d == '{' || d == '}' || d == '"' || IsSpace(d))
			{
				break;
			}
			Out += d;
			++At;
		}
		return EToken::Text;
	}

private:
	[[nodiscard]] static bool IsSpace (char C) noexcept
	{
		return C == ' ' || C == '\t' || C == '\r' || C == '\n' || C == '\f' || C == '\v';
	}

	void SkipSpaceAndComments ()
	{
		while (At < Text.Len())
		{
			if (IsSpace(Text[At]))
			{
				++At;
			}
			else if (Text[At] == '/' && At + 1u < Text.Len() && Text[At + 1u] == '/')
			{
				while (At < Text.Len() && Text[At] != '\n')
				{
					++At;
				}
			}
			else
			{
				break;
			}
		}
	}

	FStringView Text;
	uint32 At = 0u;
};


[[nodiscard]] bool EqualsIgnoreCase (FStringView A, FStringView B) noexcept
{
	return A.Equals<ESearchCase::IgnoreCase>(B);
}

[[nodiscard]] bool IsAllDigits (FStringView Text) noexcept
{
	return !Text.IsEmpty() && std::all_of(Text.begin(), Text.end(), [] (char C) { return C >= '0' && C <= '9'; });
}

/**
 * One block's entries (after its '{', or the file's top level at Depth 0), collecting library paths into Out. Path holds
 * the keys of the blocks it is in: ["libraryfolders"] for a library's numbered entry, ["libraryfolders", "<n>"] inside
 * one. False after a fault (the caller stops).
 */
bool ParseVdfBlock (
	CVdfTokenizer& Tokens,
	uint32 Depth,
	std::vector<FString>& Path,
	std::vector<std::filesystem::path>& Out)
{
	FString key;
	FString value;
	for (;;)
	{
		const CVdfTokenizer::EToken token = Tokens.Next(key);
		if (token == CVdfTokenizer::EToken::End)
		{
			return Depth == 0u;
		}
		if (token == CVdfTokenizer::EToken::Close)
		{
			return Depth != 0u;
		}
		if (token != CVdfTokenizer::EToken::Text)
		{
			return false;
		}
		const CVdfTokenizer::EToken next = Tokens.Next(value);
		if (next == CVdfTokenizer::EToken::Open)
		{
			if (Depth + 1u >= VdfMaxDepth)
			{
				return false;
			}
			Path.push_back(key);
			const bool bOk = ParseVdfBlock(Tokens, Depth + 1u, Path, Out);
			Path.pop_back();
			if (!bOk)
			{
				return false;
			}
			continue;
		}
		if (next != CVdfTokenizer::EToken::Text)
		{
			return false;
		}
		const bool bInLibraries = !Path.empty() && EqualsIgnoreCase(Path[0], "libraryfolders");
		const bool bLibraryPath = bInLibraries && Path.size() == 2u && EqualsIgnoreCase(key, "path");   // Steam since 2021
		const bool bOldLibrary = bInLibraries && Path.size() == 1u && IsAllDigits(key);                 // Steam before
		if ((bLibraryPath || bOldLibrary) && !value.IsEmpty())
		{
			if (const std::optional<std::filesystem::path> path = FStringView(value).TryToPath(); path.has_value())
			{
				Out.push_back(*path);
			}
		}
	}
}

[[nodiscard]] bool IsSamePath (const std::filesystem::path& A, const std::filesystem::path& B)
{
	const std::optional<FString> relative = platform::GetRelativePath(A, B);
	return relative.has_value() && relative->IsEmpty();
}

// The search order's tie-break for folder names: ordinal ignoring case, then as written.
[[nodiscard]] bool FolderNameLess (const FString& A, const FString& B) noexcept
{
	const int32 folded = FStringView(A).Compare<ESearchCase::IgnoreCase>(B);
	return folded != 0 ? folded < 0 : FStringView(A).Compare(B) < 0;
}
}


std::vector<std::filesystem::path> ParseSteamLibraryFolders (FStringView Vdf)
{
	std::vector<std::filesystem::path> libraries;
	std::vector<FString> path;
	CVdfTokenizer tokens(Vdf);
	(void)ParseVdfBlock(tokens, 0u, path, libraries);   // a fault keeps what was read before it
	return libraries;
}

std::vector<std::filesystem::path> ListSteamLibraries (const std::filesystem::path& SteamRoot)
{
	const std::filesystem::path root = platform::NormalizePath(SteamRoot);
	std::vector<std::filesystem::path> listed;
	if (const std::optional<FString> text = platform::ReadFileText(root / "steamapps" / "libraryfolders.vdf");
		text.has_value())
	{
		listed = ParseSteamLibraryFolders(*text);
	}
	std::vector<std::filesystem::path> libraries;
	const auto add = [&libraries] (const std::filesystem::path& Library)
	{
		if (!Library.is_absolute())
		{
			return;   // a library is a folder somewhere: a relative one names nothing
		}
		const std::filesystem::path normal = platform::NormalizePath(Library);
		if (std::none_of(
			libraries.begin(), libraries.end(),
			[&normal] (const std::filesystem::path& Known) { return IsSamePath(Known, normal); }))
		{
			libraries.push_back(normal);
		}
	};
	if (std::none_of(listed.begin(), listed.end(), [&root] (const std::filesystem::path& Library)
		{
			return Library.is_absolute() && IsSamePath(Library, root);
		}))
	{
		add(root);
	}
	for (const std::filesystem::path& library : listed)
	{
		add(library);
	}
	return libraries;
}

std::vector<SToolCandidate> FindToolCandidates (
	const SToolInstallLayout& Layout,
	const SToolSearchRoots& Roots,
	FToolVersionQuery GetVersion)
{
	std::vector<SToolCandidate> candidates;
	const std::filesystem::path exeName = Layout.ExeName.ToPath();
	const auto add = [&] (const std::filesystem::path& Exe, EToolCandidateSource Source)
	{
		const std::filesystem::path exe = platform::NormalizePath(Exe);
		const std::optional<platform::SFileStat> stat = platform::Stat(exe);
		if (!stat.has_value() || stat->bDirectory)
		{
			return;
		}
		if (std::any_of(
			candidates.begin(), candidates.end(),
			[&exe] (const SToolCandidate& Known) { return IsSamePath(Known.Exe, exe); }))
		{
			return;
		}
		candidates.push_back(SToolCandidate { exe, GetVersion(exe), Source });
	};

	if (!Layout.ProgramFilesVendor.IsEmpty() && !Layout.ExeName.IsEmpty())
	{
		for (const std::filesystem::path& programFiles : Roots.ProgramFiles)
		{
			const std::filesystem::path vendor = programFiles / Layout.ProgramFilesVendor.ToPath();
			std::vector<FString> folders;
			(void)platform::EnumerateDirectory(vendor, [&folders, &Layout] (const platform::SDirectoryEntry& Entry)
			{
				if (Entry.Stat.bDirectory && Entry.Name.StartsWith<ESearchCase::IgnoreCase>(Layout.ProgramFilesPrefix))
				{
					folders.emplace_back(Entry.Name);
				}
			});
			std::sort(folders.begin(), folders.end(), FolderNameLess);
			for (const FString& folder : folders)
			{
				add(vendor / folder.ToPath() / exeName, EToolCandidateSource::ProgramFiles);
			}
		}
	}
	if (Roots.SteamRoot.has_value() && !Layout.SteamAppFolder.IsEmpty() && !Layout.ExeName.IsEmpty())
	{
		for (const std::filesystem::path& library : ListSteamLibraries(*Roots.SteamRoot))
		{
			add(library / "steamapps" / "common" / Layout.SteamAppFolder.ToPath() / exeName,
				EToolCandidateSource::Steam);
		}
	}

	// Highest version first; a candidate without a version after every one with; ties keep the search order.
	std::stable_sort(candidates.begin(), candidates.end(), [] (const SToolCandidate& A, const SToolCandidate& B)
	{
		if (A.Version.has_value() != B.Version.has_value())
		{
			return A.Version.has_value();
		}
		return A.Version.has_value() && CompareFileVersions(*A.Version, *B.Version) > 0;
	});
	return candidates;
}

SToolLocation LocateToolExecutable (
	const SExternalToolInfo& Tool,
	FStringView ExplicitExe,
	const SToolInstallLayout& Layout,
	const SToolSearchRoots& Roots,
	FToolVersionQuery GetVersion)
{
	SToolLocation location;
	if (!ExplicitExe.IsEmpty())
	{
		// Used as given, never a fallback to auto-detect: the setting is how a machine with the tool forces "missing".
		const std::optional<std::filesystem::path> exe = ExplicitExe.TryToPath();
		const std::optional<platform::SFileStat> stat = exe.has_value() ? platform::Stat(*exe) : std::nullopt;
		if (!stat.has_value() || stat->bDirectory)
		{
			location.Reason =
				FString::Format("{} not found at {} ([Tools] {})", Tool.Name, ExplicitExe, Tool.ExeSetting);
			return location;
		}
		location.Exe = platform::NormalizePath(*exe);
		location.Version = GetVersion(location.Exe);
	}
	else
	{
		const std::vector<SToolCandidate> candidates = FindToolCandidates(Layout, Roots, GetVersion);
		if (candidates.empty())
		{
			return location;   // the plain "not found": DescribeToolUnavailable says where to set it
		}
		location.Exe = candidates.front().Exe;
		location.Version = candidates.front().Version;
	}
	if (location.Version.has_value() && CompareFileVersions(*location.Version, Layout.MinVersion) < 0)
	{
		location.Reason = FString::Format(
			"{} {} is older than {} ({})", Tool.Name, FormatFileVersion(*location.Version),
			FormatFileVersion(Layout.MinVersion), FString::FromPath(location.Exe));
		return location;
	}
	location.bFound = true;
	return location;
}

FString FormatFileVersion (const platform::SFileVersion& Version)
{
	if (Version.Revision != 0u)
	{
		return FString::Format("{}.{}.{}.{}", Version.Major, Version.Minor, Version.Build, Version.Revision);
	}
	if (Version.Build != 0u)
	{
		return FString::Format("{}.{}.{}", Version.Major, Version.Minor, Version.Build);
	}
	return FString::Format("{}.{}", Version.Major, Version.Minor);
}

int32 CompareFileVersions (const platform::SFileVersion& A, const platform::SFileVersion& B) noexcept
{
	const auto a = std::tie(A.Major, A.Minor, A.Build, A.Revision);
	const auto b = std::tie(B.Major, B.Minor, B.Build, B.Revision);
	return a < b ? -1 : (b < a ? 1 : 0);
}
}
