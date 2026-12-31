#pragma once

#include <filesystem>
#include <optional>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"


/**
 * Moves, copies and folders that never destroy what they land on (design §4.6, §12.9), and what has to be known before a file
 * is moved away, replaced or trashed. Apart from Platform/FileSystem.h only so that adding to it does not rebuild everything
 * that includes that header. ReplaceFileAtomic and std::filesystem::rename both overwrite their target on Windows, and an
 * orphan-pairing or Explorer-race move must not silently destroy another asset's meta.
 */
namespace frt::platform
{
// From is at To afterwards, flushed to disk when this returns. Fails if To exists, unless From and To name the same file (a
// case-only rename). False always means that nothing moved: once the file has moved the answer is true, and a flush that
// cannot be had (a holder that keeps the file past the retries, a failing disk) is a warning in the log. A read-only file
// and a directory cannot be opened to flush, so their move is as durable as the file system's own log makes it, soon after.
// Windows: MoveFileExW with MOVEFILE_WRITE_THROUGH and without MOVEFILE_REPLACE_EXISTING, then FlushFileBuffers on To, each
// retried for about a second while a scanner holds the file; implemented beside the other file functions in
// Platform/Windows/FileSystemWindows.cpp.
FRT_CORE_API bool MoveFileNoReplace (
	const std::filesystem::path& From,
	const std::filesystem::path& To,
	FString* OutError = nullptr);

template <NarrowText T, NarrowText U>
bool MoveFileNoReplace (const T&, const U&, FString* = nullptr) = delete;

// MoveFileNoReplace for a folder with everything in it, such as a cook just finished. Windows moves no folder while a file
// anywhere in it is open, whatever the holder shares, and a scanner opens each file just written in its turn: so this waits
// up to about ten seconds for the folder to be let go. A target that exists and a source that does not fail at once. The
// move is as durable as the file system's own log makes it, soon after.
FRT_CORE_API bool MoveFolderNoReplace (
	const std::filesystem::path& From,
	const std::filesystem::path& To,
	FString* OutError = nullptr);

template <NarrowText T, NarrowText U>
bool MoveFolderNoReplace (const T&, const U&, FString* = nullptr) = delete;

// A new file at Path holding Bytes, or nothing at all: WriteFileAtomic's temporary file, flushed, then moved in with
// MoveFileNoReplace, so a file that appears at Path meanwhile is kept and the write fails (bOutExists set, Path untouched).
// For the asset writer's creates (OpJournal.h's Prior Absent): a meta that a sync delivers between the check and the write
// must never be replaced. Never creates folders. The temporary file is gone after any failure.
FRT_CORE_API bool WriteFileNew (
	const std::filesystem::path& Path,
	std::span<const uint8> Bytes,
	FString* OutError = nullptr,
	bool* bOutExists = nullptr);

template <NarrowText T>
bool WriteFileNew (const T&, std::span<const uint8>, FString* = nullptr, bool* = nullptr) = delete;

// WriteFileAtomic over the very file that Replaced is the stat of: it still has that identity, size and write time right before
// each try, since whoever holds it is waited for, and may have saved it. One who has it open for writing is waited for too,
// whatever he shares. False with bOutChanged set: it was saved since, or is gone, and stays as it is. Never creates folders.
FRT_CORE_API bool WriteFileIfUnchanged (
	const std::filesystem::path& Path,
	std::span<const uint8> Bytes,
	const SFileStat& Replaced,
	FString* OutError = nullptr,
	bool* bOutChanged = nullptr);

template <NarrowText T>
bool WriteFileIfUnchanged (const T&, std::span<const uint8>, const SFileStat&, FString* = nullptr, bool* = nullptr) =
	delete;


// ---- copies ----

enum class CopyFileResult_E : uint8
{
	Copied,
	SourceChanged,   // From is gone, or does not hold the bytes of the hash any more
	TargetChanged,   // something is at To (a new file), or To is not the file any more that was to be replaced
	Failed           // anything else, a From that somebody keeps writing or holds locked too: a later try may do
};

/**
 * From's bytes at To, durable, or To as it was. They are streamed into Temp, a file beside To, a megabyte at a time and hashed
 * on the way, so what takes its place is what Hash names, whatever happened to From meanwhile. Then Temp is flushed and moved
 * to To: with MoveFileNoReplace, or, where Replaced is given, over the file at To, if that still has Replaced's identity, size
 * and write time right before each try: whoever holds it is waited for, and may have saved it. Temp is the caller's name for
 * it, so that a later process finds what a killed one left there: a file with that name is written over. After a failure none
 * is left, unless all of From was in it and From is gone or another file by now: it may be the last one then, and the caller
 * says what becomes of it. Never creates folders. The copy has the bytes only, no times, attributes or streams.
 */
FRT_CORE_API CopyFileResult_E CopyFileNew (
	const std::filesystem::path& From,
	const std::filesystem::path& To,
	const std::filesystem::path& Temp,
	const hash::SContentHash& Hash,
	const SFileStat* Replaced = nullptr,
	FString* OutError = nullptr);

// A second name for From's file at To, which nothing may be at, or, where the file system has none to give (FAT, another
// volume, a file with too many names already), a copy of it. A second name costs no space and keeps the bytes for as long as
// nobody writes into the file itself: a replace, a rename, a delete and the trash all leave it as it is. A copy that does not
// fit on the volume fails, and leaves nothing.
FRT_CORE_API bool LinkOrCopyFile (
	const std::filesystem::path& From,
	const std::filesystem::path& To,
	FString* OutError = nullptr,
	bool* bOutLinked = nullptr);

template <NarrowText T, NarrowText U>
bool LinkOrCopyFile (const T&, const U&, FString* = nullptr, bool* = nullptr) = delete;


// ---- folders ----

// The folder and every missing one above it. True when it is there afterwards, also when it was before.
FRT_CORE_API bool MakeFolder (const std::filesystem::path& Path, FString* OutError = nullptr);

// True when no folder is at Path afterwards. False with an empty OutError for one that holds anything, hidden files too, and
// for a link or a junction, which is never taken for the folder it leads to.
FRT_CORE_API bool RemoveEmptyFolder (const std::filesystem::path& Path, FString* OutError = nullptr);

template <NarrowText T>
bool MakeFolder (const T&, FString* = nullptr) = delete;
template <NarrowText T>
bool RemoveEmptyFolder (const T&, FString* = nullptr) = delete;


// ---- what a move, a replace and the trash need ----

// Whether the file at Path could be moved away, replaced or deleted now: nobody holds it without sharing that, and this
// process may. A holder is waited for as the renames wait for one, about a second (a scanner lets go within that).
// *OutFailure is EFileFailure::InUse where such a holder is the reason, and EFileFailure::Other for any other.
[[nodiscard]] FRT_CORE_API bool CanOpenForDelete (
	const std::filesystem::path& Path,
	FString* OutError = nullptr,
	EFileFailure* OutFailure = nullptr);

template <NarrowText T>
bool CanOpenForDelete (const T&, FString* = nullptr, EFileFailure* = nullptr) = delete;

// The longest absolute path MoveToTrash takes on every drive, counted as std::filesystem::path counts (Windows: 259 UTF-16
// units, which is all the shell knows; the file layer itself writes longer ones). A drive that keeps short names beside the
// long ones may take a longer path by its short form: do not count on it, a copy of the project on another drive has none.
[[nodiscard]] FRT_CORE_API uint32 GetTrashPathLimit () noexcept;

// The largest file, in bytes, that the trash of the volume holding Path takes; ~0 when nothing says. nullopt: that volume has
// no trash (a network share, a memory stick), or it is switched off there. Path need not exist.
[[nodiscard]] FRT_CORE_API std::optional<uint64> GetTrashCapacity (const std::filesystem::path& Path);

template <NarrowText T>
std::optional<uint64> GetTrashCapacity (const T&) = delete;
}
