#include "Assets/Tools/ToolIdentityCache.h"

#include <algorithm>

#include "Platform/FileSystem.h"
#include "Platform/Platform.h"


namespace frt::assets
{
namespace
{
constexpr uint32 FieldCount = 7u;

[[nodiscard]] bool HoldsLineBreakOrTab (FStringView Text) noexcept
{
	return Text.FindFirstOf("\t\r\n") != FStringView::NotFound;
}

// Path text as entries hold it: absolute, lexically normal, '/'-separated.
[[nodiscard]] FString ToEntryPath (FStringView Path)
{
	const std::optional<std::filesystem::path> path = Path.TryToPath();
	return path.has_value() ? FString::FromPath(platform::NormalizePath(*path), EPathStyle::Generic) : FString(Path);
}

[[nodiscard]] bool IsSameExecutable (const SToolIdentityKey& A, const SToolIdentityKey& B)
{
	return FStringView(A.Tool).Equals<ESearchCase::IgnoreCase>(B.Tool)
		&& string_impl::EqualsPath(ToEntryPath(A.Exe), ToEntryPath(B.Exe));
}

[[nodiscard]] std::optional<SToolIdentityEntry> ParseLine (FStringView Line)
{
	FStringView fields[FieldCount];
	uint32 count = 0u;
	for (const FStringView field : Line.Split('\t'))
	{
		if (count == FieldCount)
		{
			return std::nullopt;   // more fields than an entry has
		}
		fields[count++] = field;
	}
	if (count != FieldCount)
	{
		return std::nullopt;
	}
	const std::optional<uint64> exeSize = fields[2].ToUInt64();
	const std::optional<int64> exeTime = fields[3].ToInt64();
	const std::optional<uint64> exporterSize = fields[4].ToUInt64();
	const std::optional<int64> exporterTime = fields[5].ToInt64();
	if (fields[0].IsEmpty() || fields[1].IsEmpty() || fields[6].IsEmpty() || !exeSize || !exeTime || !exporterSize
		|| !exporterTime)
	{
		return std::nullopt;
	}
	SToolIdentityEntry entry;
	entry.Key.Tool = FString(fields[0]);
	entry.Key.Exe = FString(fields[1]);
	entry.Key.ExeSize = *exeSize;
	entry.Key.ExeWriteTime = *exeTime;
	entry.Key.ExporterSize = *exporterSize;
	entry.Key.ExporterWriteTime = *exporterTime;
	entry.Version = FString(fields[6]);
	return entry;
}

[[nodiscard]] std::vector<SToolIdentityEntry> ReadEntries (const std::filesystem::path& CacheFile)
{
	const std::optional<FString> text = platform::ReadFileText(CacheFile);
	return text.has_value() ? ParseToolIdentityCache(*text) : std::vector<SToolIdentityEntry> {};
}
}


std::filesystem::path GetToolIdentityCachePath (const std::filesystem::path& DdcRoot)
{
	return DdcRoot / FStringView(ToolIdentityCacheFileName).ToPath();
}

std::optional<SToolIdentityKey> MakeToolIdentityKey (
	FStringView Tool,
	const std::filesystem::path& Exe,
	const std::filesystem::path& Exporter)
{
	const std::optional<platform::SFileStat> exe = platform::Stat(Exe);
	if (!exe.has_value() || exe->bDirectory)
	{
		return std::nullopt;
	}
	SToolIdentityKey key;
	key.Tool = FString(Tool);
	key.Exe = FString::FromPath(platform::NormalizePath(Exe), EPathStyle::Generic);
	key.ExeSize = exe->Size;
	key.ExeWriteTime = exe->LastWriteTime;
	if (const std::optional<platform::SFileStat> exporter = platform::Stat(Exporter);
		exporter.has_value() && !exporter->bDirectory)
	{
		key.ExporterSize = exporter->Size;
		key.ExporterWriteTime = exporter->LastWriteTime;
	}
	return key;
}

std::optional<FString> FindToolIdentity (const std::filesystem::path& CacheFile, const SToolIdentityKey& Key)
{
	for (const SToolIdentityEntry& entry : ReadEntries(CacheFile))
	{
		if (IsSameExecutable(entry.Key, Key) && entry.Key.ExeSize == Key.ExeSize
			&& entry.Key.ExeWriteTime == Key.ExeWriteTime && entry.Key.ExporterSize == Key.ExporterSize
			&& entry.Key.ExporterWriteTime == Key.ExporterWriteTime)
		{
			return entry.Version;
		}
	}
	return std::nullopt;
}

bool StoreToolIdentity (
	const std::filesystem::path& CacheFile,
	const SToolIdentityKey& Key,
	FStringView Version,
	FString* OutError)
{
	SToolIdentityEntry entry { Key, FString(Version) };
	entry.Key.Exe = ToEntryPath(Key.Exe);
	if (entry.Key.Tool.IsEmpty() || entry.Key.Exe.IsEmpty() || Version.IsEmpty() || HoldsLineBreakOrTab(entry.Key.Tool)
		|| HoldsLineBreakOrTab(entry.Key.Exe) || HoldsLineBreakOrTab(Version))
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format(
				"not stored in {}: an empty field, or a tab or line break in '{}' '{}' '{}'",
				FString::FromPath(CacheFile), entry.Key.Tool, entry.Key.Exe, Version);
		}
		return false;
	}
	std::vector<SToolIdentityEntry> entries = ReadEntries(CacheFile);
	std::erase_if(
		entries, [&entry] (const SToolIdentityEntry& Known) { return IsSameExecutable(Known.Key, entry.Key); });
	entries.push_back(std::move(entry));
	if (entries.size() > ToolIdentityCacheMaxEntries)
	{
		entries.erase(
			entries.begin(),
			entries.begin() + static_cast<std::ptrdiff_t>(entries.size() - ToolIdentityCacheMaxEntries));
	}
	return platform::WriteFileAtomic(CacheFile, FStringView(FormatToolIdentityCache(entries)), true, OutError);
}

std::vector<SToolIdentityEntry> ParseToolIdentityCache (FStringView Text)
{
	std::vector<SToolIdentityEntry> entries;
	bool bHeader = false;
	for (const FStringView line : Text.Lines())
	{
		if (!bHeader)
		{
			if (line != FStringView(ToolIdentityCacheHeader))
			{
				return {};   // another format: every line a miss
			}
			bHeader = true;
			continue;
		}
		if (std::optional<SToolIdentityEntry> entry = ParseLine(line); entry.has_value())
		{
			entries.push_back(std::move(*entry));
		}
	}
	return entries;
}

FString FormatToolIdentityCache (std::span<const SToolIdentityEntry> Entries)
{
	FString text = FString::Format("{}\n", FStringView(ToolIdentityCacheHeader));
	for (const SToolIdentityEntry& entry : Entries)
	{
		text += FString::Format(
			"{}\t{}\t{}\t{}\t{}\t{}\t{}\n", entry.Key.Tool, entry.Key.Exe, entry.Key.ExeSize, entry.Key.ExeWriteTime,
			entry.Key.ExporterSize, entry.Key.ExporterWriteTime, entry.Version);
	}
	return text;
}
}
