#pragma once

#include <filesystem>
#include <optional>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Platform/Platform.h"


namespace frt::platform
{
/**
 * Why a file operation failed, as far as a caller acts on it. OutError says it in words; this says
 * whether to retry: a file that is gone or in use may well be readable after the watcher's settle
 * window (§5.4), the rest will not clear by itself.
 */
enum class EFileFailure : uint8
{
	None,       // it did not fail
	NotFound,   // no such file, or a directory on the way is missing
	InUse,      // another process holds the file, or the bytes asked for, in a way that refuses this access for now
	            // (Windows: a sharing violation - a writer that denies reading - or a byte-range lock from LockFileEx)
	Denied,     // access to a file (not a directory) denied: no permission, or a delete that is pending, which Windows
	            // answers alike (an I/O backend's OpenFile tries again for IoOpenRetryBudgetMs, IoBackend.h)
	Other,      // anything else: a directory, a device error, a reader that is not open
};

/**
 * Synchronous, positional reads of one file: open, size, ReadAt(offset, bytes), close.
 *
 * The asset system reads in ranges (a chunk of a cooked file, one record of a DDC value, a file
 * hashed in pieces), and its files can pass 4 GB, where ReadWholeFile and anything sized by a
 * uint32 stop. So every offset and count here is 64-bit, a read names its own offset (no shared
 * file pointer to seek), and a read larger than one ReadFile call can carry is split.
 *
 * Buffered I/O through the OS cache (no FILE_FLAG_NO_BUFFERING, so offsets and sizes need no
 * sector alignment). The file is opened sharing read, write and delete, like ReadFileText: a
 * reader never makes an editor's save fail, and an atomic replace of the file (WriteFileAtomic)
 * goes through while it is open - the reader keeps the old bytes. Whether the file changed while
 * it was read is the caller's question (ReadFileChunksStable in FileSystem.h answers it).
 *
 * This is the synchronous per-file reader the tools, the cooker and the tests use: BuildState,
 * ReadFileChunksStable and ReadFileBytes read through it, and the synchronous IIoBackend,
 * CBlockingIoBackend (Platform/BlockingIoBackend.h, M6 decision 13), holds one per open file
 * from its OpenFile to its CloseFile. Uses no engine allocator: safe on worker threads and before
 * the memory pool exists. A reader is not meant to be shared between threads; open one per
 * thread, or use it from one thread at a time.
 */
class FRT_CORE_API CBlockingFileReader
{
public:
	CBlockingFileReader () noexcept = default;
	~CBlockingFileReader ();

	CBlockingFileReader (const CBlockingFileReader&) = delete;
	CBlockingFileReader& operator= (const CBlockingFileReader&) = delete;
	CBlockingFileReader (CBlockingFileReader&& Other) noexcept;
	CBlockingFileReader& operator= (CBlockingFileReader&& Other) noexcept;

	// Opens Path for reading (closing whatever was open) and takes its size. False if it cannot be
	// opened (missing, a directory, no access), with the reason in OutError.
	bool Open (const std::filesystem::path& Path, FString* OutError = nullptr);
	template <NarrowText T>
	bool Open (const T&, FString* = nullptr) = delete;

	void Close () noexcept;
	[[nodiscard]] bool IsOpen () const noexcept { return Handle != nullptr; }

	// The file's size when it was opened. A file that grows or shrinks afterwards keeps this value;
	// ReadAt reports what is really there.
	[[nodiscard]] uint64 GetSize () const noexcept { return Size; }

	// Reads up to Destination.size() bytes from Offset. Returns the number of bytes read: fewer at
	// the end of the file, 0 at or past it. nullopt if the read failed or the reader is not open.
	[[nodiscard]] std::optional<uint64> ReadAt (uint64 Offset, std::span<uint8> Destination, FString* OutError = nullptr);
	// Exactly Destination.size() bytes from Offset; false on a failed or short read.
	[[nodiscard]] bool ReadExactAt (uint64 Offset, std::span<uint8> Destination, FString* OutError = nullptr);

	// Why the last Open or ReadAt failed (None after a success; a short read is no failure).
	// ReadFileChunksStable retries InUse and NotFound instead of reporting them.
	[[nodiscard]] EFileFailure GetLastFailure () const noexcept { return LastFailure; }

private:
	void* Handle = nullptr;   // the OS file handle; nullptr when closed
	uint64 Size = 0u;
	EFileFailure LastFailure = EFileFailure::None;
};
}
