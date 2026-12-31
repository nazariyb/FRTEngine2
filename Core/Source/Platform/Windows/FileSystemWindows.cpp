#include "Platform/FileSystem.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <system_error>
#include <utility>
#include <vector>

#include "Containers/StringMap.h"
#include "Containers/WideString.h"
#include "Log/Log.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/FileMove.h"
#include "Platform/Windows/WindowsCommon.h"


namespace frt::platform
{
namespace
{
using windows::CScopedHandle;

// One directory listing call: room for hundreds of entries, and no larger than 64 KB, beyond which
// directory queries fail on some network shares.
constexpr DWORD DirectoryBufferBytes = 64u * 1024u;

// The most one WriteFile call is given: its count is a DWORD.
constexpr uint64 MaxWritePerCall = 1ull << 30u;

// ReplaceFileAtomic's retry on a target held open by someone else: sleeps doubling from 1 ms,
// at most 100 ms each, until about a second has passed.
constexpr DWORD ReplaceRetryBudgetMs = 1000u;
constexpr DWORD ReplaceRetryMaxSleepMs = 100u;

// MoveFolderNoReplace's: a scanner goes through a new folder file by file, and what waits is a whole cook.
constexpr DWORD FolderMoveRetryBudgetMs = 10'000u;

// UTF-16 units of the target's name kept in a temporary file's name: enough to recognise it, short
// enough that the decorations still fit the 255-unit component limit.
constexpr size_t TempNameUnits = 64u;

std::atomic<uint32> gTempFileCounter = 0u;


// ---------------- Identity ----------------

SFileIdentity MakeIdentity (uint64 VolumeSerial, const uint8 (&FileId)[16]) noexcept
{
	SFileIdentity identity;
	std::memcpy(identity.Bytes, &VolumeSerial, sizeof(VolumeSerial));
	std::memcpy(identity.Bytes + sizeof(VolumeSerial), FileId, sizeof(FileId));
	return identity;
}


// The volume serial number and file id that go into identities: FILE_ID_INFO's 64-bit serial and
// 128-bit id, else the 32-bit serial and 64-bit index every file system reports in
// BY_HANDLE_FILE_INFORMATION (for one without FILE_ID_INFO). Stat and EnumerateDirectory both take
// the serial from here, so their identities agree.
struct SHandleIds
{
	uint64 VolumeSerial = 0u;
	uint8 FileId[16] = {};
};


SHandleIds QueryHandleIds (HANDLE Handle, const BY_HANDLE_FILE_INFORMATION& Info) noexcept
{
	SHandleIds ids;
	FILE_ID_INFO idInfo = {};
	if (GetFileInformationByHandleEx(Handle, FileIdInfo, &idInfo, sizeof(idInfo)))
	{
		static_assert(sizeof(idInfo.FileId.Identifier) == sizeof(ids.FileId));
		ids.VolumeSerial = idInfo.VolumeSerialNumber;
		std::memcpy(ids.FileId, idInfo.FileId.Identifier, sizeof(ids.FileId));
		return ids;
	}

	// The 64-bit file index, zero-extended: what FILE_ID_INFO holds on NTFS too.
	const uint64 index = (static_cast<uint64>(Info.nFileIndexHigh) << 32u) | Info.nFileIndexLow;
	ids.VolumeSerial = Info.dwVolumeSerialNumber;
	std::memcpy(ids.FileId, &index, sizeof(index));
	return ids;
}

// Opens Path for its attributes only: no read, write or delete access, so no share mode of another
// process can refuse it. Directories need FILE_FLAG_BACKUP_SEMANTICS; links are followed.
HANDLE OpenForAttributes (const std::filesystem::path& Path) noexcept
{
	const std::filesystem::path win32 = windows::ToWin32Path(Path);
	return CreateFileW(
		win32.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
}

std::optional<SFileStat> StatHandle (HANDLE Handle, const std::filesystem::path& Path, FString* OutError)
{
	BY_HANDLE_FILE_INFORMATION info = {};
	if (!GetFileInformationByHandle(Handle, &info))
	{
		windows::SetError(OutError, "Cannot stat", Path, GetLastError());
		return std::nullopt;
	}
	const SHandleIds ids = QueryHandleIds(Handle, info);

	SFileStat stat;
	stat.bDirectory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u;
	stat.bReadOnly = (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0u;
	stat.Size = stat.bDirectory ? 0u : (static_cast<uint64>(info.nFileSizeHigh) << 32u) | info.nFileSizeLow;
	stat.LastWriteTime = windows::ToFileTime(info.ftLastWriteTime);
	stat.CreationTime = windows::ToFileTime(info.ftCreationTime);
	stat.Identity = MakeIdentity(ids.VolumeSerial, ids.FileId);
	return stat;
}


// ---------------- Writing ----------------

// Directory and every missing directory above it. CreateDirectoryW on extended-length paths, not
// std::filesystem::create_directories, which passes the path to Win32 as it is and so stops at
// MAX_PATH. Prefixed from CreateDirectoryW's own limit, 12 units below MAX_PATH: unprefixed, a
// directory path of 248-259 units fails with ERROR_FILENAME_EXCED_RANGE, which no parent fixes.
// Walks up only past missing parents, then creates downward.
void CreateDirectories (const std::filesystem::path& Directory)
{
	const std::filesystem::path win32 = windows::ToWin32Path(Directory, windows::MaxDirectoryPathUnits);
	if (CreateDirectoryW(win32.c_str(), nullptr) || GetLastError() != ERROR_PATH_NOT_FOUND)
	{
		return;   // created, there already (ERROR_ALREADY_EXISTS), or a failure no parent fixes
	}
	const std::filesystem::path parent = Directory.parent_path();
	if (!parent.empty() && parent != Directory)
	{
		CreateDirectories(parent);
		CreateDirectoryW(win32.c_str(), nullptr);
	}
}

void CreateParentDirectories (const std::filesystem::path& Path)
{
	// A failure shows as the file's creation failing next.
	if (Path.has_parent_path())
	{
		CreateDirectories(Path.parent_path());
	}
}

bool WriteAll (HANDLE File, std::span<const uint8> Bytes, const std::filesystem::path& Path, FString* OutError)
{
	uint64 done = 0u;
	while (done < Bytes.size())
	{
		const uint64 remaining = Bytes.size() - done;
		const DWORD wanted = static_cast<DWORD>(remaining < MaxWritePerCall ? remaining : MaxWritePerCall);
		DWORD written = 0u;
		if (!WriteFile(File, Bytes.data() + done, wanted, &written, nullptr) || written == 0u)
		{
			windows::SetError(OutError, "Cannot write", Path, GetLastError());
			return false;
		}
		done += written;
	}
	return true;
}

// ".<up to TempNameUnits units of the name>.<pid>-<n>.tmp" beside Target: a dot-name and a .tmp,
// so asset scans and the watcher's built-in excludes skip it (§3.5.2), and unique per process and
// call. The name is cut between UTF-16 units, never inside a surrogate pair.
std::filesystem::path MakeTempPath (const std::filesystem::path& Target, uint32 Number)
{
	const std::filesystem::path fileName = Target.filename();
	const std::filesystem::path::string_type& name = fileName.native();
	size_t keep = name.size() < TempNameUnits ? name.size() : TempNameUnits;
	if (keep < name.size() && keep > 0u && IS_HIGH_SURROGATE(name[keep - 1u]))
	{
		--keep;
	}

	std::filesystem::path::string_type tempName = L".";
	tempName.append(name, 0u, keep);
	tempName += ToWide(FString::Format(".{}-{}.tmp", GetCurrentProcessId(), Number)).View();
	return Target.parent_path() / tempName;
}

bool HasAttribute (const std::filesystem::path& Path, DWORD Attribute) noexcept
{
	const DWORD attributes = GetFileAttributesW(windows::ToWin32Path(Path).c_str());
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & Attribute) != 0u;
}


// What RenamePosix did: Error is ERROR_SUCCESS or the code of the step that failed; bRenamed says
// whether the name switched over (a failed flush comes after it).
struct SRenameResult
{
	DWORD Error = ERROR_SUCCESS;
	bool bRenamed = false;
};


// Renames Temp over Target with POSIX semantics (FILE_RENAME_FLAG_POSIX_SEMANTICS, Windows 10 1709
// and later, NTFS): the name switches over even while other handles have the old target open with
// FILE_SHARE_DELETE - a reader keeps the old file, as on POSIX. MoveFileExW's classic semantics
// refuse that with access denied as long as any handle is open (measured).
//
// Then it flushes the renamed file through the same handle, so the rename is on disk when this
// returns - what MOVEFILE_WRITE_THROUGH asks of MoveFileExW. NTFS journals the rename but writes
// its log lazily; after a power loss the name could otherwise come back pointing at the old file,
// although the caller was told the write succeeded. The rename rewrites the file's own record (its
// $FILE_NAME), and FlushFileBuffers writes that record's changes and the log up to them, which
// holds the whole rename (NtFlushBuffersFileEx: without flags, data and metadata, then a hardware
// flush). FlushFileBuffers needs write access, hence FILE_WRITE_DATA; FILE_FLAG_WRITE_THROUGH asks
// the same of the rename itself.
//
// EWriteDurability::Fast (the derived-data cache, M8 decision 2) renames the same way but opens
// without write-through or write access and does not flush: the rename is atomic, and NTFS writes it
// to disk when its log is next written.
SRenameResult RenamePosix (
	const std::filesystem::path& Temp,
	const std::filesystem::path& Target,
	EWriteDurability Durability)
{
	const bool bDurable = Durability == EWriteDurability::Durable;
	const DWORD access = DELETE | SYNCHRONIZE | (bDurable ? static_cast<DWORD>(FILE_WRITE_DATA) : 0u);
	const DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | (bDurable ? static_cast<DWORD>(FILE_FLAG_WRITE_THROUGH) : 0u);
	const CScopedHandle file(CreateFileW(
		Temp.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, flags,
		nullptr));
	if (!file.IsValid())
	{
		return { GetLastError(), false };
	}

	// FILE_RENAME_INFO ends in the name; 8-byte aligned storage for its HANDLE member.
	const std::filesystem::path::string_type& name = Target.native();
	const size_t nameBytes = name.size() * sizeof(name[0]);
	std::vector<uint64> storage((sizeof(FILE_RENAME_INFO) + nameBytes + sizeof(uint64) - 1u) / sizeof(uint64) + 1u);
	auto* info = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
	info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
	info->RootDirectory = nullptr;
	info->FileNameLength = static_cast<DWORD>(nameBytes);
	std::memcpy(info->FileName, name.c_str(), nameBytes + sizeof(name[0]));
	const DWORD infoBytes = static_cast<DWORD>(storage.size() * sizeof(uint64));
	if (!SetFileInformationByHandle(file.Get(), FileRenameInfoEx, info, infoBytes))
	{
		return { GetLastError(), false };
	}
	if (!bDurable)
	{
		return { ERROR_SUCCESS, true };
	}
	return { FlushFileBuffers(file.Get()) ? static_cast<DWORD>(ERROR_SUCCESS) : GetLastError(), true };
}

// What a file system or server without POSIX renames answers (FAT, older Windows, some SMB servers).
bool IsUnsupportedRename (DWORD Error) noexcept
{
	return Error == ERROR_INVALID_PARAMETER || Error == ERROR_NOT_SUPPORTED || Error == ERROR_INVALID_FUNCTION
		|| Error == ERROR_INVALID_LEVEL;
}

// Path has a name and is not read-only (the replace would fail at the end: say so before writing).
bool CheckAtomicTarget (const std::filesystem::path& Path, FString* OutError)
{
	if (!Path.has_filename())
	{
		windows::SetErrorText(OutError, "Cannot write", Path, "no file name");
		return false;
	}
	if (HasAttribute(Path, FILE_ATTRIBUTE_READONLY))
	{
		windows::SetErrorText(OutError, "Cannot write", Path, "the file is read-only");
		return false;
	}
	return true;
}

// Whether the file at Path is the one that Seen was taken of, and nobody has written it since.
bool IsUnchanged (const std::filesystem::path& Path, const SFileStat& Seen)
{
	const std::optional<SFileStat> now = Stat(Path);
	return now.has_value() && !now->bDirectory && now->Identity == Seen.Identity && now->Size == Seen.Size
		&& now->LastWriteTime == Seen.LastWriteTime;
}

// ReplaceFileAtomic (FileSystem.h) at either durability: Fast renames without write-through and
// flushes nothing (RenamePosix), and its fallback moves without MOVEFILE_WRITE_THROUGH; the retries
// are the same. With Replaced only over that very file: it is looked at before each try, since what
// a holder kept from being replaced may be saved by the time that he lets go of it. bOutChanged:
// it was another one, and stays.
bool ReplaceAtomically (
	const std::filesystem::path& Temp,
	const std::filesystem::path& Target,
	EWriteDurability Durability,
	FString* OutError,
	const SFileStat* Replaced = nullptr,
	bool* bOutChanged = nullptr)
{
	// Absolute (the rename's name would be resolved against the working directory too, but an
	// absolute one cannot surprise), and extended-length where long: WriteFileAtomic's temporary
	// name is longer than the target's.
	const std::filesystem::path temp = windows::ToWin32Path(Temp);
	const std::filesystem::path target = windows::ToWin32Path(Target);
	const DWORD moveFlags = MOVEFILE_REPLACE_EXISTING
		| (Durability == EWriteDurability::Durable ? static_cast<DWORD>(MOVEFILE_WRITE_THROUGH) : 0u);

	bool bPosix = true;
	DWORD sleepMs = 1u;
	DWORD sleptMs = 0u;
	while (true)
	{
		// Open for reading while it is looked at and replaced, sharing no writing: otherwise a save that falls between the two
		// is lost. Whoever has it open for writing is waited for like any other holder. A file that this process may not read
		// is replaced without. MoveFileExW replaces no open file, so there the gap stays. Let go before each pause, or nobody
		// could save meanwhile.
		const bool bHold = Replaced != nullptr && bPosix;
		const HANDLE rawTarget = bHold
			? CreateFileW(
				target.c_str(), FILE_READ_DATA, FILE_SHARE_READ | FILE_SHARE_DELETE,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)
			: INVALID_HANDLE_VALUE;
		const bool bBeingWritten =
			bHold && rawTarget == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION;
		CScopedHandle heldTarget(rawTarget);
		if (Replaced != nullptr && !IsUnchanged(Target, *Replaced))
		{
			windows::SetErrorText(
				OutError, "Cannot replace", Target, "it is not the file any more that was to be replaced");
			*bOutChanged = true;
			return false;
		}
		DWORD error = ERROR_SUCCESS;
		if (bBeingWritten)
		{
			error = ERROR_SHARING_VIOLATION;
		}
		else if (bPosix)
		{
			const SRenameResult rename = RenamePosix(temp, target, Durability);
			if (rename.bRenamed)
			{
				if (rename.Error == ERROR_SUCCESS)
				{
					return true;
				}
				// The new file is in place, but not known to be on disk: not the durable replace the
				// caller asked for. No retry - Temp is gone.
				if (OutError != nullptr)
				{
					*OutError = FString::Format(
						"Replaced '{}' but cannot flush it to disk: {} ({})", FString::FromPath(Target),
						GetSystemErrorMessage(rename.Error), rename.Error);
				}
				return false;
			}
			error = rename.Error;
			if (IsUnsupportedRename(error))
			{
				bPosix = false;
				continue;
			}
		}
		else
		{
			if (MoveFileExW(temp.c_str(), target.c_str(), moveFlags))
			{
				return true;
			}
			error = GetLastError();
		}

		// Transient: the target is open without FILE_SHARE_DELETE (a sharing violation, or access
		// denied while a delete is pending or, for MoveFileExW, while any handle is open), or the
		// temporary file is open without FILE_SHARE_WRITE. Access denied for a read-only file or a
		// directory is not.
		const bool bTransient = error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION
			|| (error == ERROR_ACCESS_DENIED
				&& !HasAttribute(target, FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY)
				&& !HasAttribute(temp, FILE_ATTRIBUTE_READONLY));
		if (!bTransient || sleptMs >= ReplaceRetryBudgetMs)
		{
			if (OutError != nullptr)
			{
				*OutError = FString::Format(
					"Cannot replace '{}' with '{}': {} ({})", FString::FromPath(Target), FString::FromPath(Temp),
					GetSystemErrorMessage(error), error);
			}
			return false;
		}
		heldTarget.Reset();
		Sleep(sleepMs);
		sleptMs += sleepMs;
		sleepMs = sleepMs * 2u < ReplaceRetryMaxSleepMs ? sleepMs * 2u : ReplaceRetryMaxSleepMs;
	}
}

// The second half of every atomic write: Bytes into the new temporary file open in File, flushed
// (Durable only), closed, then renamed over Path. Deletes the temporary file on any failure.
// Replaced and bOutChanged: ReplaceAtomically's.
bool WriteFlushAndReplace (
	CScopedHandle& File,
	const std::filesystem::path& Temp,
	const std::filesystem::path& Path,
	std::span<const uint8> Bytes,
	EWriteDurability Durability,
	FString* OutError,
	const SFileStat* Replaced = nullptr,
	bool* bOutChanged = nullptr)
{
	bool bWritten = WriteAll(File.Get(), Bytes, Temp, OutError);
	// On disk before the rename makes it visible: otherwise a power loss could leave the new name
	// pointing at bytes that were never written. Fast leaves that to the reader's checks.
	if (bWritten && Durability == EWriteDurability::Durable && !FlushFileBuffers(File.Get()))
	{
		windows::SetError(OutError, "Cannot flush", Temp, GetLastError());
		bWritten = false;
	}
	if (!File.Reset() && bWritten)
	{
		windows::SetError(OutError, "Cannot close", Temp, GetLastError());
		bWritten = false;
	}

	if (!bWritten || !ReplaceAtomically(Temp, Path, Durability, OutError, Replaced, bOutChanged))
	{
		// Gone already when the replace went through but could not be flushed.
		DeleteFileW(windows::ToWin32Path(Temp).c_str());
		return false;
	}
	return true;
}


// ---------------- Volumes ----------------

// CfGetSyncRootInfoByPath (cldapi.dll, Windows 10 1709+) succeeds for any path inside a Cloud Files
// sync root (OneDrive, and other sync clients built on that API). Loaded at run time: cfapi.h needs
// NTSTATUS from the native headers, and a missing cldapi.dll must not stop Core from loading. The
// two declarations below are cfapi.h's CF_SYNC_ROOT_INFO_BASIC and CF_SYNC_ROOT_BASIC_INFO.
constexpr int CloudSyncRootInfoBasic = 0;


struct SCloudSyncRootBasicInfo
{
	LARGE_INTEGER SyncRootFileId;
};


using FCfGetSyncRootInfoByPath =
	HRESULT(WINAPI*)(LPCWSTR FilePath, int InfoClass, void* InfoBuffer, DWORD InfoBufferLength, DWORD* ReturnedLength);

bool IsInCloudSyncRoot (const std::filesystem::path& Directory) noexcept
{
	static const FCfGetSyncRootInfoByPath getSyncRootInfo = []
	{
		const HMODULE module = LoadLibraryExW(L"cldapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		return module != nullptr
			? reinterpret_cast<FCfGetSyncRootInfoByPath>(
				reinterpret_cast<void*>(GetProcAddress(module, "CfGetSyncRootInfoByPath")))
			: nullptr;
	}();
	if (getSyncRootInfo == nullptr)
	{
		return false;
	}
	SCloudSyncRootBasicInfo info = {};
	DWORD returned = 0u;
	const std::filesystem::path win32 = windows::ToWin32Path(Directory);
	return SUCCEEDED(getSyncRootInfo(win32.c_str(), CloudSyncRootInfoBasic, &info, sizeof(info), &returned));
}

// The attributes cloud sync clients put on placeholders (files and folders whose bytes are not all
// local) and on files they manage.
constexpr DWORD CloudPlaceholderAttributes = FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
	| FILE_ATTRIBUTE_PINNED | FILE_ATTRIBUTE_UNPINNED | FILE_ATTRIBUTE_OFFLINE;

// The volume root holding Path ("C:\", "\\server\share\", a mounted folder), for GetDriveTypeW.
std::filesystem::path GetVolumeRoot (const std::filesystem::path& Path)
{
	// The root is a prefix of the absolute path, plus a trailing separator at most.
	const std::filesystem::path win32 = windows::ToWin32Path(Path);
	std::vector<wchar_t> root((win32.native().size() > MAX_PATH ? win32.native().size() : MAX_PATH) + 2u);
	if (!GetVolumePathNameW(win32.c_str(), root.data(), static_cast<DWORD>(root.size())))
	{
		return {};
	}
	return std::filesystem::path(root.begin(), std::find(root.begin(), root.end(), L'\0'));
}
}


// ---------------- Stat ----------------

std::filesystem::path NormalizePath (const std::filesystem::path& Path)
{
	std::error_code ec;
	std::filesystem::path path = std::filesystem::absolute(Path, ec);
	if (ec)
	{
		path = Path;
	}
	path = path.lexically_normal();
	if (!path.has_filename() && path.has_relative_path())
	{
		path = path.parent_path();
	}
	return path;
}

std::optional<FString> GetRelativePath (
	const std::filesystem::path& Path,
	const std::filesystem::path& Directory,
	bool bCaseSensitive)
{
	// Generic text, compared by key: the keys of equal names are byte-equal and keep every '/' where it
	// was, so Directory's names are a prefix of Path's exactly when its key is a prefix of Path's key
	// ending at a '/', and what follows is Path's own names after as many as Directory has.
	const FString path = FString::FromPath(Path, EPathStyle::Generic);
	const FString directoryFull = FString::FromPath(Directory, EPathStyle::Generic);
	const FString directoryText(directoryFull.View().TrimEnd("/"));
	const FString pathKey = bCaseSensitive ? path : MakePathKey(path);
	const FString directoryKey = bCaseSensitive ? directoryText : MakePathKey(directoryText);
	if (!pathKey.View().StartsWith(directoryKey)
		|| (pathKey.Len() > directoryKey.Len() && pathKey.View()[directoryKey.Len()] != '/'))
	{
		return std::nullopt;
	}
	FStringView below = path.View();
	for (uint32 names = directoryText.CountOccurrences("/") + 1u; names > 0u; --names)
	{
		const uint32 slash = below.Find('/');
		below = slash == FStringView::NotFound ? FStringView() : below.RightChop(slash + 1u);
	}
	return FString(below.TrimStart("/"));
}

bool IsAtOrBelowResolved (const std::filesystem::path& Path, const std::filesystem::path& Directory)
{
	std::error_code ec;
	std::filesystem::path path = std::filesystem::weakly_canonical(Path, ec);
	if (ec)
	{
		path = Path;
	}
	std::filesystem::path directory = std::filesystem::weakly_canonical(Directory, ec);
	if (ec)
	{
		directory = Directory;
	}
	return IsAtOrBelow(NormalizePath(path), NormalizePath(directory));
}


namespace
{
// How much of Text names its volume rather than a folder on it - what no listing of a parent spells - with the separator after
// it when there is one: "C:\", "\\server\share\" (std::filesystem reads "\\server" as the root name and the share as the
// first segment), "\\?\C:\" and "\\.\<device>\" (it reads "\\?" as the root name), "\\?\UNC\server\share\". 0 for a path
// without one.
[[nodiscard]] size_t GetVolumeLength (const std::filesystem::path::string_type& Text)
{
	const auto isSeparator = [] (wchar_t C) { return C == L'\\' || C == L'/'; };
	// The end of the segment that starts at At.
	const auto segmentEnd = [&Text, &isSeparator] (size_t At)
	{
		while (At < Text.size() && !isSeparator(Text[At]))
		{
			++At;
		}
		return At;
	};
	if (Text.size() >= 2u && Text[1] == L':')
	{
		return Text.size() >= 3u && isSeparator(Text[2]) ? 3u : 2u;
	}
	if (Text.size() < 2u || !isSeparator(Text[0]) || !isSeparator(Text[1]))
	{
		return 0u;
	}
	size_t at = 2u;
	uint32 segments = 2u;   // the server and the share
	if (Text.size() >= 4u && (Text[2] == L'?' || Text[2] == L'.') && isSeparator(Text[3]))
	{
		at = 4u;
		const size_t first = segmentEnd(at);
		segments = CompareStringOrdinal(Text.data() + at, static_cast<int>(first - at), L"UNC", 3, TRUE) == CSTR_EQUAL
			? 3u
			: 1u;
	}
	for (; segments > 0u; --segments)
	{
		at = segmentEnd(at);
		at += at < Text.size() ? 1u : 0u;
	}
	return at;
}
}


std::filesystem::path GetListedSpelling (const std::filesystem::path& Absolute)
{
	// Each segment as FindFirstFileExW finds it in its parent: the listing's name, matched as NTFS matches a name (in any
	// case; an 8.3 alias finds the long name it stands for). No link is followed: the path stays the one given, never its
	// target's - a junction or symbolic link is listed as itself in its parent, and the segments below it as the listing
	// through it spells them. A name with a wildcard in it cannot be on disk and would match another one: it is kept as
	// given, as are the segments from the first one that is not found. The volume - a drive, a UNC path's server and share,
	// an extended or device path's prefix and volume - is in no listing, and is kept as given too.
	const std::filesystem::path normal = NormalizePath(Absolute);
	const std::filesystem::path::string_type& text = normal.native();
	const size_t volume = GetVolumeLength(text);
	std::filesystem::path listed(text.substr(0u, volume));
	bool bListing = volume > 0u;
	for (const std::filesystem::path& segment : std::filesystem::path(text.substr(volume)))
	{
		bListing = bListing && segment.native().find_first_of(L"*?<>\"") == std::filesystem::path::string_type::npos;
		WIN32_FIND_DATAW found = {};
		const HANDLE find = bListing
			? FindFirstFileExW(
				windows::ToWin32Path(listed / segment).c_str(), FindExInfoBasic, &found,
				FindExSearchNameMatch, nullptr, 0u)
			: INVALID_HANDLE_VALUE;
		if (find == INVALID_HANDLE_VALUE)
		{
			bListing = false;
			listed /= segment;
			continue;
		}
		FindClose(find);
		listed /= std::filesystem::path(found.cFileName);
	}
	return listed;
}

std::optional<SFileStat> Stat (const std::filesystem::path& Path, FString* OutError)
{
	const CScopedHandle handle(OpenForAttributes(Path));
	if (!handle.IsValid())
	{
		windows::SetError(OutError, "Cannot stat", Path, GetLastError());
		return std::nullopt;
	}
	return StatHandle(handle.Get(), Path, OutError);
}

std::optional<SFileIdentity> GetFileIdentity (const std::filesystem::path& Path, FString* OutError)
{
	const std::optional<SFileStat> stat = Stat(Path, OutError);
	if (!stat.has_value())
	{
		return std::nullopt;
	}
	return stat->Identity;
}


// ---------------- Directory listing ----------------

bool EnumerateDirectory (
	const std::filesystem::path& Directory,
	TFunctionRef<bool(const SDirectoryEntry&)> OnEntry,
	FString* OutError)
{
	const CScopedHandle directory(CreateFileW(
		windows::ToWin32Path(Directory).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
		nullptr));
	if (!directory.IsValid())
	{
		windows::SetError(OutError, "Cannot open the directory", Directory, GetLastError());
		return false;
	}

	BY_HANDLE_FILE_INFORMATION info = {};
	if (!GetFileInformationByHandle(directory.Get(), &info))
	{
		windows::SetError(OutError, "Cannot stat", Directory, GetLastError());
		return false;
	}
	if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u)
	{
		windows::SetErrorText(OutError, "Cannot list", Directory, "not a directory");
		return false;
	}
	const SHandleIds directoryIds = QueryHandleIds(directory.Get(), info);

	// FILE_ID_EXTD_DIR_INFO holds LARGE_INTEGERs: 8-byte aligned storage.
	std::vector<uint64> buffer(DirectoryBufferBytes / sizeof(uint64));
	const auto* bytes = reinterpret_cast<const uint8*>(buffer.data());

	SDirectoryEntry entry;
	FString name;
	// The first call restarts the listing explicitly (UE's FileJournalIterateDirectory does too).
	FILE_INFO_BY_HANDLE_CLASS infoClass = FileIdExtdDirectoryRestartInfo;
	bool bFirstCall = true;
	while (true)
	{
		if (!GetFileInformationByHandleEx(directory.Get(), infoClass, buffer.data(), DirectoryBufferBytes))
		{
			const DWORD error = GetLastError();
			// ERROR_NO_MORE_FILES ends every listing; ERROR_FILE_NOT_FOUND is an empty first page (a
			// volume root has no "." and ".." entries).
			if (error == ERROR_NO_MORE_FILES || (bFirstCall && error == ERROR_FILE_NOT_FOUND))
			{
				return true;
			}
			if (bFirstCall
				&& (error == ERROR_INVALID_PARAMETER || error == ERROR_INVALID_LEVEL || error == ERROR_NOT_SUPPORTED))
			{
				windows::SetErrorText(
					OutError, "Cannot list", Directory,
					"the file system does not report file ids in directory listings (FileIdExtdDirectoryInfo)");
				return false;
			}
			windows::SetError(OutError, "Cannot list", Directory, error);
			return false;
		}
		infoClass = FileIdExtdDirectoryInfo;
		bFirstCall = false;

		size_t offset = 0u;
		while (true)
		{
			const auto* record = reinterpret_cast<const FILE_ID_EXTD_DIR_INFO*>(bytes + offset);
			const size_t nameUnits = record->FileNameLength / sizeof(record->FileName[0]);
			const bool bDots = (nameUnits == 1u && record->FileName[0] == L'.')
				|| (nameUnits == 2u && record->FileName[0] == L'.' && record->FileName[1] == L'.');
			if (!bDots)
			{
				static_assert(sizeof(record->FileId.Identifier) == 16u);
				name = FString::FromWide(record->FileName, nameUnits);
				entry.Name = name.View();
				entry.Stat.bDirectory = (record->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u;
				entry.Stat.bReadOnly = (record->FileAttributes & FILE_ATTRIBUTE_READONLY) != 0u;
				entry.Stat.Size = entry.Stat.bDirectory ? 0u : static_cast<uint64>(record->EndOfFile.QuadPart);
				entry.Stat.LastWriteTime = windows::ToFileTime(record->LastWriteTime);
				entry.Stat.CreationTime = windows::ToFileTime(record->CreationTime);
				entry.Stat.Identity = MakeIdentity(directoryIds.VolumeSerial, record->FileId.Identifier);
				entry.bReparsePoint = (record->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u;
				// The record's ReparsePointTag means something only when the attribute is set.
				entry.bNameSurrogate = entry.bReparsePoint && IsReparseTagNameSurrogate(record->ReparsePointTag);
				if (!OnEntry(entry))
				{
					return true;
				}
			}
			if (record->NextEntryOffset == 0u)
			{
				break;
			}
			offset += record->NextEntryOffset;
		}
	}
}


// ---------------- Writing ----------------

std::optional<std::vector<uint8>> ReadFileBytesUncached (const std::filesystem::path& Path, FString* OutError)
{
	CScopedHandle file(CreateFileW(
		windows::ToWin32Path(Path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
	if (!file.IsValid())
	{
		windows::SetError(OutError, "Cannot open", Path, GetLastError());
		return std::nullopt;
	}
	LARGE_INTEGER size {};
	if (!GetFileSizeEx(file.Get(), &size))
	{
		windows::SetError(OutError, "Cannot size", Path, GetLastError());
		return std::nullopt;
	}
	// Unbuffered reads take whole sectors into sector-aligned memory: a page-aligned block of whole MiB.
	constexpr DWORD ChunkBytes = 4u << 20u;
	void* const buffer = VirtualAlloc(nullptr, ChunkBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (buffer == nullptr)
	{
		windows::SetError(OutError, "Cannot allocate a read buffer for", Path, GetLastError());
		return std::nullopt;
	}
	std::vector<uint8> bytes;
	bytes.reserve(static_cast<size_t>(size.QuadPart));
	bool bOk = true;
	while (bytes.size() < static_cast<uint64>(size.QuadPart))
	{
		DWORD read = 0u;
		if (!ReadFile(file.Get(), buffer, ChunkBytes, &read, nullptr))
		{
			windows::SetError(OutError, "Cannot read", Path, GetLastError());
			bOk = false;
			break;
		}
		if (read == 0u)
		{
			break;
		}
		const size_t take = (std::min)(static_cast<size_t>(read), static_cast<size_t>(size.QuadPart) - bytes.size());
		bytes.insert(bytes.end(), static_cast<const uint8*>(buffer), static_cast<const uint8*>(buffer) + take);
	}
	VirtualFree(buffer, 0u, MEM_RELEASE);
	if (!bOk)
	{
		return std::nullopt;
	}
	if (bytes.size() != static_cast<uint64>(size.QuadPart))
	{
		windows::SetErrorText(OutError, "Cannot read", Path, "the file is shorter than when it was opened");
		return std::nullopt;
	}
	return bytes;
}

bool WriteFileBytes (
	const std::filesystem::path& Path,
	std::span<const uint8> Bytes,
	bool bCreateDirectories,
	FString* OutError)
{
	if (bCreateDirectories)
	{
		CreateParentDirectories(Path);
	}

	CScopedHandle file(CreateFileW(
		windows::ToWin32Path(Path).c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL, nullptr));
	if (!file.IsValid())
	{
		windows::SetError(OutError, "Cannot create", Path, GetLastError());
		return false;
	}
	const bool bWritten = WriteAll(file.Get(), Bytes, Path, OutError);
	// Closing can still fail (a full disk, a network share): that is a failed write too.
	if (!file.Reset() && bWritten)
	{
		windows::SetError(OutError, "Cannot close", Path, GetLastError());
		return false;
	}
	return bWritten;
}

bool ReplaceFileAtomic (const std::filesystem::path& Temp, const std::filesystem::path& Target, FString* OutError)
{
	return ReplaceAtomically(Temp, Target, EWriteDurability::Durable, OutError);
}

bool MoveFileNoReplace (const std::filesystem::path& From, const std::filesystem::path& To, FString* OutError)
{
	const std::filesystem::path from = windows::ToWin32Path(From);
	const std::filesystem::path to = windows::ToWin32Path(To);

	DWORD sleepMs = 1u;
	DWORD sleptMs = 0u;
	while (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH))
	{
		// Transient as in ReplaceFileAtomic: the file is open without FILE_SHARE_DELETE, as a virus scanner has one just
		// written. To existing is not.
		const DWORD error = GetLastError();
		const bool bTransient = error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION
			|| (error == ERROR_ACCESS_DENIED && !HasAttribute(from, FILE_ATTRIBUTE_DIRECTORY));
		if (!bTransient || sleptMs >= ReplaceRetryBudgetMs)
		{
			if (OutError != nullptr)
			{
				*OutError = FString::Format(
					"Cannot move '{}' to '{}': {} ({})", FString::FromPath(From), FString::FromPath(To),
					GetSystemErrorMessage(error), error);
			}
			return false;
		}
		Sleep(sleepMs);
		sleptMs += sleepMs;
		sleepMs = sleepMs * 2u < ReplaceRetryMaxSleepMs ? sleepMs * 2u : ReplaceRetryMaxSleepMs;
	}

	// MOVEFILE_WRITE_THROUGH only promises anything for a move that copies. On one volume the rename is in NTFS's log, and
	// flushing the file forces that log out. A directory or a read-only file cannot be opened for that (access denied); there
	// the rename is as durable as the file system's own log flush makes it, soon after. A scanner that holds the file just
	// moved without FILE_SHARE_WRITE is waited for as the rename waits for one. From here on the file has moved, so the
	// answer is true whatever the flush does: false would tell a batch that nothing moved, and it would leave this file
	// where it is while it undoes the others. A flush that cannot be had is a warning instead.
	HANDLE rawFile = INVALID_HANDLE_VALUE;
	DWORD error = ERROR_SUCCESS;
	sleepMs = 1u;
	sleptMs = 0u;
	while (true)
	{
		rawFile = CreateFileW(
			to.c_str(), FILE_WRITE_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		error = rawFile != INVALID_HANDLE_VALUE ? ERROR_SUCCESS : GetLastError();
		if ((error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) || sleptMs >= ReplaceRetryBudgetMs)
		{
			break;
		}
		Sleep(sleepMs);
		sleptMs += sleepMs;
		sleepMs = sleepMs * 2u < ReplaceRetryMaxSleepMs ? sleepMs * 2u : ReplaceRetryMaxSleepMs;
	}
	const CScopedHandle file(rawFile);
	if (file.IsValid() && !FlushFileBuffers(file.Get()))
	{
		error = GetLastError();
	}
	else if (file.IsValid() || error == ERROR_ACCESS_DENIED || error == ERROR_FILE_NOT_FOUND)
	{
		// Flushed; or a directory or read-only file, left to the log; or already moved on by somebody else.
		return true;
	}
	log::Write(
		log::Platform, log::ELevel::Warning,
		FString::Format(
			"Moved '{}' to '{}' but cannot flush it to disk, so the move "
			"may not survive a crash: {} ({})",
			FString::FromPath(From), FString::FromPath(To), GetSystemErrorMessage(error), error));
	return true;
}

bool MoveFolderNoReplace (const std::filesystem::path& From, const std::filesystem::path& To, FString* OutError)
{
	const std::filesystem::path from = windows::ToWin32Path(From);
	const std::filesystem::path to = windows::ToWin32Path(To);

	DWORD sleepMs = 1u;
	DWORD sleptMs = 0u;
	while (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH))
	{
		// Access denied is what an open file below From gives, and the rename says no more than that: a folder nobody may move
		// waits as long.
		const DWORD error = GetLastError();
		const bool bTransient =
			error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION || error == ERROR_ACCESS_DENIED;
		if (!bTransient || sleptMs >= FolderMoveRetryBudgetMs)
		{
			if (OutError != nullptr)
			{
				*OutError = FString::Format(
					"Cannot move '{}' to '{}': {} ({})", FString::FromPath(From), FString::FromPath(To),
					GetSystemErrorMessage(error), error);
			}
			return false;
		}
		Sleep(sleepMs);
		sleptMs += sleepMs;
		sleepMs = sleepMs * 2u < ReplaceRetryMaxSleepMs ? sleepMs * 2u : ReplaceRetryMaxSleepMs;
	}
	return true;
}

bool WriteFileNew (const std::filesystem::path& Path, std::span<const uint8> Bytes, FString* OutError, bool* bOutExists)
{
	if (bOutExists != nullptr)
	{
		*bOutExists = false;
	}
	if (!Path.has_filename())
	{
		windows::SetErrorText(OutError, "Cannot write", Path, "no file name");
		return false;
	}
	const auto exists = [&Path, bOutExists]
	{
		const bool bExists = GetFileAttributesW(windows::ToWin32Path(Path).c_str()) != INVALID_FILE_ATTRIBUTES;
		if (bOutExists != nullptr)
		{
			*bOutExists = bExists;
		}
		return bExists;
	};
	if (exists())
	{
		windows::SetErrorText(OutError, "Cannot create", Path, "the file exists");
		return false;
	}

	// As WriteFileAtomic: a new temporary file beside Path, written and flushed before it is moved in.
	std::filesystem::path temp;
	HANDLE rawFile = INVALID_HANDLE_VALUE;
	for (uint32 attempt = 0u; attempt < 16u && rawFile == INVALID_HANDLE_VALUE; ++attempt)
	{
		temp = MakeTempPath(Path, gTempFileCounter.fetch_add(1u, std::memory_order_relaxed));
		rawFile = CreateFileW(
			windows::ToWin32Path(temp).c_str(), GENERIC_WRITE, 0u, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (rawFile == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS)
		{
			break;
		}
	}
	CScopedHandle file(rawFile);
	if (!file.IsValid())
	{
		windows::SetError(OutError, "Cannot create a temporary file for", Path, GetLastError());
		return false;
	}
	bool bWritten = WriteAll(file.Get(), Bytes, temp, OutError);
	if (bWritten && !FlushFileBuffers(file.Get()))
	{
		windows::SetError(OutError, "Cannot flush", temp, GetLastError());
		bWritten = false;
	}
	if (!file.Reset() && bWritten)
	{
		windows::SetError(OutError, "Cannot close", temp, GetLastError());
		bWritten = false;
	}
	if (bWritten && MoveFileNoReplace(temp, Path, OutError))
	{
		return true;
	}
	DeleteFileW(windows::ToWin32Path(temp).c_str());
	(void)exists();
	return false;
}


namespace
{
// Everything of From into the open and empty file To, flushed. Hash, when given, takes the bytes on the way. The read's own
// outcome in OutRead; false: To cannot be written.
bool StreamInto (
	const std::filesystem::path& From,
	HANDLE To,
	const std::filesystem::path& ToPath,
	hash::CContentHasher* Hash,
	EStableRead& OutRead,
	FString* OutError)
{
	bool bWritten = true;
	OutRead = ReadFileChunksStable(From, [&] (std::span<const uint8> Bytes)
	{
		if (!bWritten)
		{
			return;
		}
		if (Hash != nullptr)
		{
			Hash->Update(Bytes);
		}
		bWritten = WriteAll(To, Bytes, ToPath, OutError);
	});
	if (bWritten && OutRead == EStableRead::Stable && !FlushFileBuffers(To))
	{
		windows::SetError(OutError, "Cannot flush", ToPath, GetLastError());
		bWritten = false;
	}
	return bWritten;
}
}


CopyFileResult_E CopyFileNew (
	const std::filesystem::path& From,
	const std::filesystem::path& To,
	const std::filesystem::path& Temp,
	const hash::SContentHash& Hash,
	const SFileStat* Replaced,
	FString* OutError)
{
	if (!CheckAtomicTarget(To, OutError))
	{
		return CopyFileResult_E::Failed;
	}
	const std::filesystem::path temp = windows::ToWin32Path(Temp);
	const auto fail = [&temp] (CopyFileResult_E Result)
	{
		DeleteFileW(temp.c_str());
		return Result;
	};

	EStableRead read = EStableRead::Changed;
	hash::CContentHasher hasher;
	// Once more from the start while somebody writes From or holds it locked, or holds what the last try left in Temp, for as
	// long as a rename waits for a holder.
	DWORD sleepMs = 1u;
	DWORD sleptMs = 0u;
	const auto pause = [&]
	{
		Sleep(sleepMs);
		sleptMs += sleepMs;
		sleepMs = sleepMs * 2u < ReplaceRetryMaxSleepMs ? sleepMs * 2u : ReplaceRetryMaxSleepMs;
	};
	while (read == EStableRead::Changed)
	{
		CScopedHandle file(
			CreateFileW(temp.c_str(), GENERIC_WRITE, 0u, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
		if (!file.IsValid())
		{
			const DWORD error = GetLastError();
			if (error == ERROR_SHARING_VIOLATION && sleptMs < ReplaceRetryBudgetMs)
			{
				pause();
				continue;
			}
			windows::SetError(OutError, "Cannot create a temporary file for", To, error);
			return CopyFileResult_E::Failed;
		}
		hasher.Reset();
		bool bWritten = StreamInto(From, file.Get(), Temp, &hasher, read, OutError);
		if (!file.Reset() && bWritten)
		{
			windows::SetError(OutError, "Cannot close", Temp, GetLastError());
			bWritten = false;
		}
		if (!bWritten)
		{
			return fail(CopyFileResult_E::Failed);
		}
		if (read == EStableRead::Changed)
		{
			if (sleptMs >= ReplaceRetryBudgetMs || !Stat(From).has_value())
			{
				break;
			}
			pause();
		}
	}
	if (read != EStableRead::Stable)
	{
		const std::optional<SFileStat> source = Stat(From);
		if (!source.has_value() || source->bDirectory)
		{
			windows::SetErrorText(OutError, "Cannot copy", From, "the file is gone");
			return fail(CopyFileResult_E::SourceChanged);
		}
		windows::SetErrorText(OutError, "Cannot copy", From, "it cannot be read, or another program is writing it");
		return fail(CopyFileResult_E::Failed);
	}
	if (hasher.Finalize() != Hash)
	{
		windows::SetErrorText(
			OutError, "Cannot copy", From, "it does not hold the bytes any more that were to be copied");
		return fail(CopyFileResult_E::SourceChanged);
	}
	const auto failWhole = [&] (CopyFileResult_E Result)
	{
		hash::CContentHasher now;
		const EStableRead again =
			ReadFileChunksStable(From, [&now] (std::span<const uint8> Bytes) { now.Update(Bytes); });
		return again == EStableRead::Stable && now.Finalize() == Hash ? fail(Result) : Result;
	};

	if (Replaced == nullptr)
	{
		if (MoveFileNoReplace(Temp, To, OutError))
		{
			return CopyFileResult_E::Copied;
		}
		return failWhole(Stat(To).has_value() ? CopyFileResult_E::TargetChanged : CopyFileResult_E::Failed);
	}
	bool bChanged = false;
	if (ReplaceAtomically(Temp, To, EWriteDurability::Durable, OutError, Replaced, &bChanged))
	{
		return CopyFileResult_E::Copied;
	}
	return failWhole(bChanged ? CopyFileResult_E::TargetChanged : CopyFileResult_E::Failed);
}

bool LinkOrCopyFile (
	const std::filesystem::path& From,
	const std::filesystem::path& To,
	FString* OutError,
	bool* bOutLinked)
{
	const std::filesystem::path to = windows::ToWin32Path(To);
	const bool bLinked = CreateHardLinkW(to.c_str(), windows::ToWin32Path(From).c_str(), nullptr) != 0;
	if (bOutLinked != nullptr)
	{
		*bOutLinked = bLinked;
	}
	if (bLinked)
	{
		return true;
	}
	CScopedHandle file(CreateFileW(to.c_str(), GENERIC_WRITE, 0u, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
	if (!file.IsValid())
	{
		windows::SetError(OutError, "Cannot create", To, GetLastError());
		return false;
	}
	EStableRead read = EStableRead::Failed;
	bool bWritten = StreamInto(From, file.Get(), To, nullptr, read, OutError);
	if (!file.Reset() && bWritten)
	{
		windows::SetError(OutError, "Cannot close", To, GetLastError());
		bWritten = false;
	}
	if (bWritten && read != EStableRead::Stable)
	{
		windows::SetErrorText(OutError, "Cannot copy", From, "it cannot be read, or another program is writing it");
		bWritten = false;
	}
	if (!bWritten)
	{
		DeleteFileW(to.c_str());
	}
	return bWritten;
}

bool MakeFolder (const std::filesystem::path& Path, FString* OutError)
{
	CreateDirectories(Path);
	const DWORD attributes = GetFileAttributesW(windows::ToWin32Path(Path).c_str());
	if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0u)
	{
		return true;
	}
	if (attributes != INVALID_FILE_ATTRIBUTES)
	{
		windows::SetErrorText(OutError, "Cannot make the folder", Path, "a file has that name");
		return false;
	}
	// Once more for the reason why.
	const std::filesystem::path win32 = windows::ToWin32Path(Path, windows::MaxDirectoryPathUnits);
	if (CreateDirectoryW(win32.c_str(), nullptr))
	{
		return true;
	}
	windows::SetError(OutError, "Cannot make the folder", Path, GetLastError());
	return false;
}


namespace
{
// WriteFileAtomic, and with Replaced only over that very file (ReplaceAtomically).
bool WriteOver (
	const std::filesystem::path& Path,
	std::span<const uint8> Bytes,
	FString* OutError,
	const SFileStat* Replaced = nullptr,
	bool* bOutChanged = nullptr)
{
	// CREATE_NEW: never reuse a file that happens to have the name (a temporary file left by a
	// crashed process that had the same id). Its name is longer than the target's, so its path may
	// pass MAX_PATH where the target's does not: opened by its extended-length form then.
	std::filesystem::path temp;
	HANDLE rawFile = INVALID_HANDLE_VALUE;
	for (uint32 attempt = 0u; attempt < 16u && rawFile == INVALID_HANDLE_VALUE; ++attempt)
	{
		temp = MakeTempPath(Path, gTempFileCounter.fetch_add(1u, std::memory_order_relaxed));
		rawFile = CreateFileW(
			windows::ToWin32Path(temp).c_str(), GENERIC_WRITE, 0u, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (rawFile == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS)
		{
			break;
		}
	}
	CScopedHandle file(rawFile);
	if (!file.IsValid())
	{
		windows::SetError(OutError, "Cannot create a temporary file for", Path, GetLastError());
		return false;
	}
	return WriteFlushAndReplace(file, temp, Path, Bytes, EWriteDurability::Durable, OutError, Replaced, bOutChanged);
}
}


bool WriteFileAtomic (
	const std::filesystem::path& Path,
	std::span<const uint8> Bytes,
	bool bCreateDirectories,
	FString* OutError)
{
	if (!CheckAtomicTarget(Path, OutError))
	{
		return false;
	}
	if (bCreateDirectories)
	{
		CreateParentDirectories(Path);
	}
	return WriteOver(Path, Bytes, OutError);
}

bool WriteFileIfUnchanged (
	const std::filesystem::path& Path,
	std::span<const uint8> Bytes,
	const SFileStat& Replaced,
	FString* OutError,
	bool* bOutChanged)
{
	bool bChanged = false;
	const bool bWritten = CheckAtomicTarget(Path, OutError) && WriteOver(Path, Bytes, OutError, &Replaced, &bChanged);
	if (bOutChanged != nullptr)
	{
		*bOutChanged = bChanged;
	}
	return bWritten;
}

bool WriteFileAtomicVia (
	const std::filesystem::path& Path,
	const std::filesystem::path& Temp,
	std::span<const uint8> Bytes,
	bool bCreateDirectories,
	FString* OutError,
	EWriteDurability Durability)
{
	if (!CheckAtomicTarget(Path, OutError))
	{
		return false;
	}
	if (bCreateDirectories)
	{
		CreateParentDirectories(Path);
		CreateParentDirectories(Temp);
	}

	// CREATE_NEW: a name another writer is using (or a crashed one left) is refused, never shared.
	CScopedHandle file(CreateFileW(
		windows::ToWin32Path(Temp).c_str(), GENERIC_WRITE, 0u, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
	if (!file.IsValid())
	{
		windows::SetError(OutError, "Cannot create the temporary file", Temp, GetLastError());
		return false;
	}
	return WriteFlushAndReplace(file, Temp, Path, Bytes, Durability, OutError);
}

bool WriteFileAtomic (const std::filesystem::path& Path, FStringView Text, bool bCreateDirectories, FString* OutError)
{
	return WriteFileAtomic(Path, Text.AsBytes(), bCreateDirectories, OutError);
}


// ---------------- Append-only files ----------------

CAppendFile::~CAppendFile ()
{
	Close();
}

CAppendFile::CAppendFile (CAppendFile&& Other) noexcept
	: Handle(std::exchange(Other.Handle, nullptr))
	, Path(std::move(Other.Path))
{}

CAppendFile& CAppendFile::operator= (CAppendFile&& Other) noexcept
{
	if (this != &Other)
	{
		Close();
		Handle = std::exchange(Other.Handle, nullptr);
		Path = std::move(Other.Path);
	}
	return *this;
}

bool CAppendFile::Open (const std::filesystem::path& InPath, bool bCreateDirectories, FString* OutError)
{
	Close();
	if (bCreateDirectories)
	{
		CreateParentDirectories(InPath);
	}

	// FILE_APPEND_DATA without FILE_WRITE_DATA: every write goes to the end of the file, whatever
	// other appenders did meanwhile (see the header). FILE_READ_ATTRIBUTES for GetSize.
	CScopedHandle file(CreateFileW(
		windows::ToWin32Path(InPath).c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
	if (!file.IsValid())
	{
		windows::SetError(OutError, "Cannot open for appending", InPath, GetLastError());
		return false;
	}
	Handle = file.Release();
	Path = InPath;
	return true;
}

void CAppendFile::Close () noexcept
{
	if (Handle != nullptr)
	{
		CloseHandle(static_cast<HANDLE>(Handle));
		Handle = nullptr;
	}
}

bool CAppendFile::Append (std::span<const uint8> Bytes, FString* OutError)
{
	if (Handle == nullptr)
	{
		windows::SetErrorText(OutError, "Cannot append to", Path, "the file is not open");
		return false;
	}
	if (Bytes.size() > MaxWritePerCall)
	{
		// Two writes could be split by another appender's record: refuse rather than tear.
		windows::SetErrorText(OutError, "Cannot append to", Path, "a single append is limited to 1 GiB");
		return false;
	}
	if (Bytes.empty())
	{
		return true;
	}
	DWORD written = 0u;
	if (!WriteFile(static_cast<HANDLE>(Handle), Bytes.data(), static_cast<DWORD>(Bytes.size()), &written, nullptr))
	{
		windows::SetError(OutError, "Cannot append to", Path, GetLastError());
		return false;
	}
	if (written != Bytes.size())
	{
		windows::SetErrorText(OutError, "Cannot append to", Path, "the write was cut short");
		return false;
	}
	return true;
}

std::optional<uint64> CAppendFile::GetSize (FString* OutError) const
{
	LARGE_INTEGER size = {};
	if (Handle == nullptr || !GetFileSizeEx(static_cast<HANDLE>(Handle), &size))
	{
		windows::SetError(
			OutError, "Cannot get the size of", Path, Handle == nullptr ? ERROR_INVALID_HANDLE : GetLastError());
		return std::nullopt;
	}
	return static_cast<uint64>(size.QuadPart);
}

bool CAppendFile::Flush (FString* OutError)
{
	if (Handle == nullptr || !FlushFileBuffers(static_cast<HANDLE>(Handle)))
	{
		windows::SetError(OutError, "Cannot flush", Path, Handle == nullptr ? ERROR_INVALID_HANDLE : GetLastError());
		return false;
	}
	return true;
}


// ---------------- Deleting ----------------


namespace
{
// RemoveFile's handle on Path: DELETE access (plus Extra), sharing everything, so a reader that has the file open does not
// refuse it. FILE_FLAG_OPEN_REPARSE_POINT deletes a link itself, never its target; no backup semantics, so a directory does
// not open at all.
HANDLE OpenForDelete (const std::filesystem::path& Path, DWORD Extra) noexcept
{
	return CreateFileW(
		windows::ToWin32Path(Path).c_str(), DELETE | Extra, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
}

// RemoveFile's delete through File: POSIX semantics, so the name goes at once even while readers that share delete hold the
// file, and delete on last close where the file system has none (FAT, older systems). ERROR_SUCCESS, or the error.
DWORD DeleteThrough (HANDLE File) noexcept
{
	FILE_DISPOSITION_INFO_EX posix = {};
	posix.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;
	if (SetFileInformationByHandle(File, FileDispositionInfoEx, &posix, sizeof(posix)))
	{
		return ERROR_SUCCESS;
	}
	const DWORD error = GetLastError();
	if (!IsUnsupportedRename(error))
	{
		return error;
	}
	FILE_DISPOSITION_INFO classic = {};
	classic.DeleteFile = TRUE;
	return SetFileInformationByHandle(File, FileDispositionInfo, &classic, sizeof(classic))
		? static_cast<DWORD>(ERROR_SUCCESS)
		: GetLastError();
}
}


bool RemoveFile (const std::filesystem::path& Path, FString* OutError)
{
	const CScopedHandle file(OpenForDelete(Path, 0u));
	if (!file.IsValid())
	{
		const DWORD error = GetLastError();
		if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
		{
			return true;
		}
		windows::SetError(OutError, "Cannot delete", Path, error);
		return false;
	}
	if (const DWORD error = DeleteThrough(file.Get()); error != ERROR_SUCCESS)
	{
		windows::SetError(OutError, "Cannot delete", Path, error);
		return false;
	}
	return true;
}

bool RemoveFileIfSame (const std::filesystem::path& Path, const SFileIdentity& Identity, FString* OutError)
{
	const CScopedHandle file(OpenForDelete(Path, FILE_READ_ATTRIBUTES));
	if (!file.IsValid())
	{
		const DWORD error = GetLastError();
		if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
		{
			return true;
		}
		windows::SetError(OutError, "Cannot delete", Path, error);
		return false;
	}
	BY_HANDLE_FILE_INFORMATION info = {};
	if (!GetFileInformationByHandle(file.Get(), &info))
	{
		windows::SetError(OutError, "Cannot stat", Path, GetLastError());
		return false;
	}
	const SHandleIds ids = QueryHandleIds(file.Get(), info);
	if (MakeIdentity(ids.VolumeSerial, ids.FileId) != Identity)
	{
		return true;   // another file has the name now (renamed over it since): the one Identity names is not here
	}
	if (const DWORD error = DeleteThrough(file.Get()); error != ERROR_SUCCESS)
	{
		windows::SetError(OutError, "Cannot delete", Path, error);
		return false;
	}
	return true;
}

bool CanOpenForDelete (const std::filesystem::path& Path, FString* OutError, EFileFailure* OutFailure)
{
	DWORD sleepMs = 1u;
	for (DWORD sleptMs = 0u;;)
	{
		const CScopedHandle file(OpenForDelete(Path, 0u));
		if (file.IsValid())
		{
			return true;
		}
		const DWORD error = GetLastError();
		if ((error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) || sleptMs >= ReplaceRetryBudgetMs)
		{
			windows::SetError(OutError, "Cannot move or delete", Path, error);
			if (OutFailure != nullptr)
			{
				const bool bHeld = error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION;
				*OutFailure = bHeld ? EFileFailure::InUse : EFileFailure::Other;
			}
			return false;
		}
		Sleep(sleepMs);
		sleptMs += sleepMs;
		sleepMs = sleepMs * 2u < ReplaceRetryMaxSleepMs ? sleepMs * 2u : ReplaceRetryMaxSleepMs;
	}
}

EFileFailure ProbeOpenSharingReadOnly (const std::filesystem::path& Path)
{
	const std::filesystem::path win32 = windows::ToWin32Path(Path);
	const CScopedHandle file(CreateFileW(
		win32.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
	if (file.IsValid())
	{
		return EFileFailure::None;
	}
	switch (GetLastError())
	{
		case ERROR_FILE_NOT_FOUND:
		case ERROR_PATH_NOT_FOUND: return EFileFailure::NotFound;
		case ERROR_SHARING_VIOLATION:
		case ERROR_LOCK_VIOLATION: return EFileFailure::InUse;
		case ERROR_DELETE_PENDING: return EFileFailure::Denied;
		case ERROR_ACCESS_DENIED:
			// A pending delete answers this too; a directory (no backup semantics) as well, which is no file.
			return HasAttribute(Path, FILE_ATTRIBUTE_DIRECTORY) ? EFileFailure::Other : EFileFailure::Denied;
		default: return EFileFailure::Other;
	}
}


namespace
{
// Deletes the one entry at Path by a handle to it: a file, an empty directory, or a link itself (never its target), a
// read-only one too. ERROR_SUCCESS when it is gone, also when it was not there; else the error that refused it.
DWORD DeleteEntry (const std::filesystem::path& Path, bool bDirectory)
{
	const DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT | (bDirectory ? FILE_FLAG_BACKUP_SEMANTICS : 0u);
	const CScopedHandle entry(CreateFileW(
		windows::ToWin32Path(Path).c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, flags, nullptr));
	if (!entry.IsValid())
	{
		const DWORD error = GetLastError();
		return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
			? static_cast<DWORD>(ERROR_SUCCESS)
			: error;
	}
	FILE_DISPOSITION_INFO_EX posix = {};
	posix.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS
		| FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE;
	if (SetFileInformationByHandle(entry.Get(), FileDispositionInfoEx, &posix, sizeof(posix)))
	{
		return ERROR_SUCCESS;
	}
	const DWORD error = GetLastError();
	if (!IsUnsupportedRename(error))
	{
		return error;
	}
	// No POSIX semantics here (FAT, older systems): deleted when the last handle closes, and a read-only file is refused.
	FILE_DISPOSITION_INFO classic = {};
	classic.DeleteFile = TRUE;
	return SetFileInformationByHandle(entry.Get(), FileDispositionInfo, &classic, sizeof(classic))
		? static_cast<DWORD>(ERROR_SUCCESS)
		: GetLastError();
}
}


bool RemoveEmptyFolder (const std::filesystem::path& Path, FString* OutError)
{
	if (OutError != nullptr)
	{
		OutError->Clear();
	}
	const DWORD attributes = GetFileAttributesW(windows::ToWin32Path(Path).c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES)
	{
		const DWORD error = GetLastError();
		if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
		{
			return true;
		}
		windows::SetError(OutError, "Cannot remove the folder", Path, error);
		return false;
	}
	if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0u)
	{
		return true;   // a file has the name: no folder is here
	}
	if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u)
	{
		return false;
	}
	const DWORD error = DeleteEntry(Path, true);
	if (error != ERROR_SUCCESS && error != ERROR_DIR_NOT_EMPTY)
	{
		windows::SetError(OutError, "Cannot remove the folder", Path, error);
	}
	return error == ERROR_SUCCESS;
}

bool RemoveTree (const std::filesystem::path& Path, FString* OutError)
{
	// Path's own attributes: a link's, never its target's.
	const DWORD attributes = GetFileAttributesW(windows::ToWin32Path(Path).c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES)
	{
		const DWORD error = GetLastError();
		if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
		{
			return true;
		}
		windows::SetError(OutError, "Cannot delete", Path, error);
		return false;
	}
	const bool bDirectory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0u;
	const bool bLink = (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u;

	FString firstError;
	const auto failed = [&firstError] (const std::filesystem::path& Entry, DWORD Error)
	{
		if (Error != ERROR_SUCCESS && firstError.IsEmpty())
		{
			windows::SetError(&firstError, "Cannot delete", Entry, Error);
		}
	};
	if (bDirectory && !bLink)
	{
		// Every directory of the tree in the order it was found (breadth first, so each comes after its parent), listed once:
		// the files and links in it are deleted then, the directories afterwards, in reverse order, so each one is empty by
		// the time its turn comes (a POSIX delete takes the name away at once).
		std::vector<std::filesystem::path> directories { Path };
		std::vector<std::pair<std::filesystem::path, bool>> entries;   // path, and whether it is a directory link
		for (size_t next = 0u; next < directories.size(); ++next)
		{
			const std::filesystem::path directory = directories[next];   // a copy: the listing below adds to directories
			entries.clear();
			FString listError;
			const bool bListed = EnumerateDirectory(directory, [&] (const SDirectoryEntry& Entry)
			{
				std::filesystem::path child = directory / Entry.Name.ToPath();
				if (Entry.Stat.bDirectory && !Entry.bReparsePoint)
				{
					directories.push_back(std::move(child));
				}
				else
				{
					entries.emplace_back(std::move(child), Entry.Stat.bDirectory);
				}
			}, &listError);
			if (!bListed && firstError.IsEmpty())
			{
				firstError = std::move(listError);
			}
			for (const auto& [entry, bDirectoryLink] : entries)
			{
				failed(entry, DeleteEntry(entry, bDirectoryLink));
			}
		}
		for (auto directory = directories.rbegin(); directory != directories.rend(); ++directory)
		{
			failed(*directory, DeleteEntry(*directory, true));
		}
	}
	else
	{
		failed(Path, DeleteEntry(Path, bDirectory));
	}
	if (firstError.IsEmpty())
	{
		return true;
	}
	if (OutError != nullptr)
	{
		*OutError = std::move(firstError);
	}
	return false;
}


// ---------------- Times ----------------

bool TouchFile (const std::filesystem::path& Path, FString* OutError)
{
	// Attribute access only, sharing everything; no backup semantics, so a directory does not open.
	const CScopedHandle file(CreateFileW(
		windows::ToWin32Path(Path).c_str(), FILE_WRITE_ATTRIBUTES,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
		nullptr));
	if (!file.IsValid())
	{
		windows::SetError(OutError, "Cannot open", Path, GetLastError());
		return false;
	}
	FILETIME now = {};
	GetSystemTimeAsFileTime(&now);
	if (!SetFileTime(file.Get(), nullptr, nullptr, &now))
	{
		windows::SetError(OutError, "Cannot set the last write time of", Path, GetLastError());
		return false;
	}
	return true;
}


// ---------------- Volumes ----------------

std::optional<SVolumeInfo> QueryVolumeInfo (const std::filesystem::path& Path, FString* OutError)
{
	std::error_code ec;
	const std::filesystem::path absolute = std::filesystem::absolute(Path, ec);
	CScopedHandle pathHandle(OpenForAttributes(absolute));
	BY_HANDLE_FILE_INFORMATION info = {};
	if (!pathHandle.IsValid() || !GetFileInformationByHandle(pathHandle.Get(), &info))
	{
		windows::SetError(OutError, "Cannot open", Path, GetLastError());
		return std::nullopt;
	}

	// For a file, the facts of the directory it is in.
	const bool bFile = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u;
	const std::filesystem::path directory = bFile ? absolute.parent_path() : absolute;
	const CScopedHandle handle(bFile ? OpenForAttributes(directory) : pathHandle.Release());
	if (!handle.IsValid() || (bFile && !GetFileInformationByHandle(handle.Get(), &info)))
	{
		windows::SetError(OutError, "Cannot open", directory, GetLastError());
		return std::nullopt;
	}

	wchar_t fileSystemName[MAX_PATH + 1] = {};
	DWORD serial = 0u;
	DWORD maxComponentLength = 0u;
	DWORD flags = 0u;
	if (!GetVolumeInformationByHandleW(
		handle.Get(), nullptr, 0u, &serial, &maxComponentLength, &flags, fileSystemName, MAX_PATH + 1))
	{
		windows::SetError(OutError, "Cannot query the volume of", directory, GetLastError());
		return std::nullopt;
	}

	SVolumeInfo volume;
	volume.FileSystemName = FString::FromWide(fileSystemName);
	volume.MaxComponentLength = maxComponentLength;
	volume.bVolumeCaseSensitive = (flags & FILE_CASE_SENSITIVE_SEARCH) != 0u;
	volume.bCasePreserving = (flags & FILE_CASE_PRESERVED_NAMES) != 0u;
	volume.bReadOnly = (flags & FILE_READ_ONLY_VOLUME) != 0u;

	// Fails on file systems without the attribute (FAT, older Windows): not case-sensitive then.
	FILE_CASE_SENSITIVE_INFO caseInfo = {};
	if (GetFileInformationByHandleEx(handle.Get(), FileCaseSensitiveInfo, &caseInfo, sizeof(caseInfo)))
	{
		volume.bDirectoryCaseSensitive = (caseInfo.Flags & FILE_CS_FLAG_CASE_SENSITIVE_DIR) != 0u;
	}
	// What FRT's own opens do (FileSystem.h): the kernel's obcaseinsensitive plays no part.
	volume.bCaseSensitive = volume.bVolumeCaseSensitive && volume.bDirectoryCaseSensitive;

	const std::filesystem::path root = GetVolumeRoot(directory);
	if (!root.empty())
	{
		const UINT driveType = GetDriveTypeW(root.c_str());
		volume.bRemote = driveType == DRIVE_REMOTE;
		volume.bRemovable = driveType == DRIVE_REMOVABLE;
	}

	volume.bCloudPlaceholder =
		(info.dwFileAttributes & CloudPlaceholderAttributes) != 0u || IsInCloudSyncRoot(directory);
	return volume;
}
}
