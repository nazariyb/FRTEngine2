#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * The tool identity cache (design §7.12; M9c decision 16): the warm start of a tool's identity. A process's hello is the
 * truth (its version string); this file remembers the last one each executable said, so a host can key a tool step
 * without starting the tool. It is a fact about the machine's executable, like the tool verdicts, so it lives in the DDC
 * beside ToolVerdicts.txt: `<DdcRoot>/ToolIdentity.cache`.
 *
 * - **The key** is what would change if the tool changed: the tool's name, the executable's absolute path, its size and
 *   last write time, and the size and last write time of the tool's exporter file (Blender's
 *   `<exe dir>/<major.minor>/scripts/addons_core/io_scene_gltf2/__init__.py`, from the file version; all 0 when it does
 *   not exist). A Steam update changes a size or a time and misses, and so does an exporter-only update.
 * - **The file**: a header line, then one line per entry, tab-separated (no path, version or name holds a tab or a line
 *   break: such an entry is never written):
 *   `<name>\t<exe path>\t<exe size>\t<exe write time>\t<exporter size>\t<exporter write time>\t<version>`.
 *   Times are file times (100 ns ticks since 1601-01-01 UTC, platform::SFileStat). One entry per tool and executable; the
 *   newest ToolIdentityCacheMaxEntries are kept.
 * - **Written atomically** (platform::WriteFileAtomic) by any host, since the DDC is writable in read-only runs: a reader
 *   sees the old file or the new one. Two hosts storing at once: the last write wins, and a lost entry is only a miss.
 *   Within a process the caller serializes its stores (the bridge's mutex).
 * - **Read leniently**: a missing file, another header, or a line that does not parse is a miss, never an error; the
 *   other lines still answer.
 *
 * Any thread; each call reads the file afresh (it is a few lines).
 */
namespace frt::assets
{
inline constexpr FStringLiteral ToolIdentityCacheFileName = "ToolIdentity.cache";
// The file's first line: another one (an older or newer format) makes every line a miss.
inline constexpr FStringLiteral ToolIdentityCacheHeader = "# FRT tool identity cache 1";
inline constexpr uint32 ToolIdentityCacheMaxEntries = 32u;

// What a cached version string is valid for.
struct SToolIdentityKey
{
	FString Tool;                    // the code list's name ("Blender")
	FString Exe;                     // absolute, lexically normal, '/'-separated
	uint64 ExeSize = 0u;
	int64 ExeWriteTime = 0;
	uint64 ExporterSize = 0u;        // 0 and 0: the exporter file does not exist
	int64 ExporterWriteTime = 0;

	[[nodiscard]] bool operator== (const SToolIdentityKey&) const = default;
};

struct SToolIdentityEntry
{
	SToolIdentityKey Key;
	FString Version;                 // SToolIdentity::Version as the process's hello made it

	[[nodiscard]] bool operator== (const SToolIdentityEntry&) const = default;
};

// <DdcRoot>/ToolIdentity.cache.
[[nodiscard]] FRT_CORE_API std::filesystem::path GetToolIdentityCachePath (const std::filesystem::path& DdcRoot);

// Tool's key for Exe and its exporter file, from their stats now; nullopt when Exe is not a file.
[[nodiscard]] FRT_CORE_API std::optional<SToolIdentityKey> MakeToolIdentityKey (FStringView Tool, const std::filesystem::path& Exe,
	const std::filesystem::path& Exporter);

// The version cached for Key in CacheFile; nullopt on a miss (no file, another header, no line with exactly this key).
// Tool names compare ignoring case, executable paths as NTFS compares names.
[[nodiscard]] FRT_CORE_API std::optional<FString> FindToolIdentity (const std::filesystem::path& CacheFile, const SToolIdentityKey& Key);
/**
 * Stores Version for Key in CacheFile: the entry of the same tool and executable is replaced (a hello that differs from
 * the cache updates it), every other entry kept, the oldest dropped past ToolIdentityCacheMaxEntries; then the whole file
 * is written atomically, its directory created when needed. False, with the reason, when a field holds a tab or a line
 * break, or the write failed.
 */
FRT_CORE_API bool StoreToolIdentity (const std::filesystem::path& CacheFile, const SToolIdentityKey& Key, FStringView Version, FString* OutError = nullptr);

// The file's codec, for tests: the entries of Text (lines that do not parse skipped; none without the header), and the
// text of Entries (the header, then one line each, LF-terminated).
[[nodiscard]] FRT_CORE_API std::vector<SToolIdentityEntry> ParseToolIdentityCache (FStringView Text);
[[nodiscard]] FRT_CORE_API FString FormatToolIdentityCache (std::span<const SToolIdentityEntry> Entries);
}
