// The asset system's file layer (Platform/FileSystem.h): identities follow a file through a rename
// and tell a copy apart, directory listings agree with Stat, WriteFileAtomic never leaves a torn
// file - not even when the writing process is killed at a random moment - and works on every path
// WriteFileBytes can write; the derived-data cache's fast write (WriteFileAtomicVia with
// EWriteDurability::Fast, no flush) is the same atomic replace - a killed writer leaves one complete
// version, readers see the old bytes or the new ones, no temporary file stays; every call reads, stats and lists what the layer writes past MAX_PATH,
// a writer creates its parent directories at every length (CreateDirectoryW stops 12 units short of
// MAX_PATH unprefixed), appends from several handles never tear each other, RemoveFile frees a name a reader still holds,
// RemoveFileIfSame keeps a file renamed over the name since,
// RemoveTree deletes a tree past MAX_PATH and a junction in it as a link, TouchFile moves only the write time, WriteFileNew never replaces a file, and ReadFileChunksStable
// never calls a read stable when the file changed underneath it, and retries a file a writer still holds. Everything runs in directories
// with non-ASCII names, which every path conversion on the way has to survive, and nothing is left
// behind - not even in the Recycle Bin.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "Assets/Discovery/DiscoveryTestUtils.h"
#include "Log/LogCapture.h"
#include "Platform/RecycleBinTestUtils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <vector>

#include "Containers/String.h"
#include "Containers/WideString.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

#include <Windows.h>
#include <KnownFolders.h>
#include <ShlObj.h>
#include <ShObjIdl.h>
#include <shellapi.h>
#include <shlguid.h>
#include <wrl/client.h>

using namespace frt;
using namespace std::chrono_literals;


namespace
{
// Narrow text never becomes a path: the deleted twins catch every narrow spelling (Platform.h).
template <typename T>
concept CanStat = requires (const T& Path)
{
	{ platform::Stat(Path) };
};

template <typename T>
concept CanWriteAtomic = requires (const T& Path)
{
	{ platform::WriteFileAtomic(Path, FStringView("x")) };
};

template <typename T>
concept CanEnumerate = requires (const T& Path)
{
	{ platform::EnumerateDirectory(Path, [] (const platform::SDirectoryEntry&) {}) };
};

template <typename T>
concept CanReadStable = requires (const T& Path)
{
	{ platform::ReadFileChunksStable(Path, [] (std::span<const uint8>) {}) };
};

static_assert(CanStat<std::filesystem::path>);
static_assert(!CanStat<const char*>);
static_assert(!CanStat<std::string>);
static_assert(!CanStat<std::string_view>);
static_assert(!CanStat<FString>);
static_assert(!CanStat<FStringView>);
static_assert(CanWriteAtomic<std::filesystem::path>);
static_assert(!CanWriteAtomic<const char*>);
static_assert(!CanWriteAtomic<std::string>);
static_assert(CanEnumerate<std::filesystem::path>);
static_assert(!CanEnumerate<const char*>);
static_assert(CanReadStable<std::filesystem::path>);
static_assert(!CanReadStable<std::string_view>);


// Bytes that differ for every seed, so two versions of a file never compare equal by accident.
std::vector<uint8> MakeBytes (size_t Size, uint32 Seed)
{
	std::vector<uint8> bytes(Size);
	uint32 state = Seed * 2654435761u + 0x9E3779B9u;
	for (uint8& byte : bytes)
	{
		state ^= state << 13u;
		state ^= state >> 17u;
		state ^= state << 5u;
		byte = static_cast<uint8>(state >> 24u);
	}
	return bytes;
}

std::vector<uint8> ReadBytes (const std::filesystem::path& Path)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}

// A literal's bytes, for the byte-span overloads: AsBytes("x") reads better in a call than
// FStringView("x").AsBytes().
std::span<const uint8> AsBytes (FStringView Text)
{
	return Text.AsBytes();
}

// The names in Directory, sorted, as UTF-8.
std::vector<FString> ListNames (const std::filesystem::path& Directory)
{
	std::vector<FString> names;
	platform::EnumerateDirectory(
		Directory, [&names] (const platform::SDirectoryEntry& Entry) { names.emplace_back(Entry.Name); });
	std::sort(names.begin(), names.end());
	return names;
}


// Identities as keys of a hash set, the way the scan's pairing tables use them.
struct SIdentityHash
{
	size_t operator() (const platform::SFileIdentity& Identity) const noexcept
	{
		return static_cast<size_t>(Identity.GetHash());
	}
};


// What WriteFileAtomic's temporary files are called (FileSystem.h): ".<name>.<pid>-<n>.tmp".
bool IsTemporaryName (FStringView Name)
{
	return Name.StartsWith('.') && Name.EndsWith(".tmp");
}

// The last write time a file had an hour ago: a rewrite now is certain to change it, whatever the
// granularity of the file system's clock (FileSystem.h, SFileStat).
void AgeFile (const std::filesystem::path& Path)
{
	std::error_code ec;
	std::filesystem::last_write_time(Path, std::filesystem::file_time_type::clock::now() - 1h, ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
}


// ---------------- The Recycle Bin ----------------

// Where the Recycle Bin says an item came from (its "Original Location" column: PSGUID_DISPLACED
// and PID_DISPLACED_FROM of shlguid.h).
constexpr PROPERTYKEY RecycledFromKey = {
	{ 0x9B174B33u, 0x40FFu, 0x11D2u, { 0xA2u, 0x7Eu, 0x00u, 0xC0u, 0x4Fu, 0xC3u, 0x08u, 0x71u } }, 2u
};
}


namespace frt::test
{
namespace
{
using Microsoft::WRL::ComPtr;


struct RecycledItem_D
{
	ComPtr<IShellItem> Item;
	std::wstring Name;   // its own, without the folder it came from
};


// The items of the Bin that RecycleBinTestUtils.h's functions are about. The calling thread has COM.
std::vector<RecycledItem_D> FindRecycled (FStringView NamePrefix, const std::filesystem::path& Directory)
{
	std::vector<RecycledItem_D> matches;
	const std::optional<platform::SFileIdentity> directory = platform::GetFileIdentity(Directory);
	ComPtr<IShellItem> bin;
	ComPtr<IEnumShellItems> items;
	if (!directory.has_value()
		|| FAILED(SHGetKnownFolderItem(FOLDERID_RecycleBinFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&bin)))
		|| FAILED(bin->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&items))))
	{
		return matches;
	}
	ComPtr<IShellItem> item;
	while (items->Next(1u, item.ReleaseAndGetAddressOf(), nullptr) == S_OK)
	{
		// The display name of an item in the Bin is its original path (measured); its last part is
		// the file's name as Explorer shows it, without the extension where it hides them: a
		// prefix match.
		PWSTR name = nullptr;
		bool bMatch = SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &name));
		const std::filesystem::path leaf = bMatch ? std::filesystem::path(name).filename() : std::filesystem::path();
		bMatch = bMatch && FString::FromPath(leaf).StartsWith(NamePrefix);
		CoTaskMemFree(name);

		ComPtr<IShellItem2> details;
		PWSTR from = nullptr;
		bMatch = bMatch && SUCCEEDED(item.As(&details)) && SUCCEEDED(details->GetString(RecycledFromKey, &from))
			&& platform::GetFileIdentity(std::filesystem::path(from)) == directory;
		CoTaskMemFree(from);
		if (bMatch)
		{
			// The extension, which the item's own file in the Bin keeps ("$RX4Q1ZN.txt") whatever Explorer shows.
			PWSTR file = nullptr;
			std::wstring full = leaf.native();
			if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &file)))
			{
				const std::wstring extension = std::filesystem::path(file).extension().native();
				if (!full.ends_with(extension))
				{
					full += extension;
				}
			}
			CoTaskMemFree(file);
			matches.push_back({ item, std::move(full) });
		}
	}
	return matches;
}

// Does Queue(operation, item) for each of those items in one shell operation; how many there were, 0 when it failed.
template <typename TQueue>
uint32 RunOnRecycled (FStringView NamePrefix, const std::filesystem::path& Directory, TQueue&& Queue)
{
	const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	uint32 done = 0u;
	{
		const std::vector<RecycledItem_D> matches = FindRecycled(NamePrefix, Directory);
		ComPtr<IFileOperation> operation;
		if (!matches.empty()
			&& SUCCEEDED(CoCreateInstance(__uuidof(FileOperation), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&operation)))
			&& SUCCEEDED(operation->SetOperationFlags(FOF_NO_UI)))
		{
			bool bQueued = true;
			for (const RecycledItem_D& match : matches)
			{
				bQueued = bQueued && SUCCEEDED(Queue(*operation.Get(), match));
			}
			BOOL bAborted = FALSE;
			if (bQueued && SUCCEEDED(operation->PerformOperations())
				&& SUCCEEDED(operation->GetAnyOperationsAborted(&bAborted)) && !bAborted)
			{
				done = static_cast<uint32>(matches.size());
			}
		}
	}
	if (SUCCEEDED(init))
	{
		CoUninitialize();
	}
	return done;
}
}


uint32 PurgeFromRecycleBin (FStringView NamePrefix, const std::filesystem::path& Directory)
{
	// Deleting an item that is in the Recycle Bin deletes it for good (no FOFX_RECYCLEONDELETE).
	return RunOnRecycled(NamePrefix, Directory, [] (IFileOperation& Operation, const RecycledItem_D& Match)
	{
		return Operation.DeleteItem(Match.Item.Get(), nullptr);
	});
}

uint32 RestoreFromRecycleBin (FStringView NamePrefix, const std::filesystem::path& Directory)
{
	return RunOnRecycled(NamePrefix, Directory, [&Directory] (IFileOperation& Operation, const RecycledItem_D& Match)
	{
		ComPtr<IShellItem> folder;
		const HRESULT found =
			SHCreateItemFromParsingName(std::filesystem::absolute(Directory).c_str(), nullptr, IID_PPV_ARGS(&folder));
		return FAILED(found) ? found : Operation.MoveItem(Match.Item.Get(), folder.Get(), Match.Name.c_str(), nullptr);
	});
}
}


namespace
{


// ---------------- The atomic writer child ----------------

// Version N of the file the atomic-writer child writes: its size and every byte follow from N, so a
// reader can tell one complete version from anything else - a torn mix of two, or a cut-off one.
// Sizes vary from 256 KiB to 1 MiB, so a write takes long enough to be killed in the middle.
std::vector<uint8> MakeAtomicVersion (uint32 Version)
{
	const size_t size = 256u * 1024u + (static_cast<size_t>(Version) * 40503u) % (768u * 1024u);
	std::vector<uint8> bytes = MakeBytes(size, Version);
	const FString header = FString::Format("FRT atomic v{}\n", Version);
	std::memcpy(bytes.data(), header.GetData(), header.Len());
	return bytes;
}

// The version Bytes are, when they are exactly one.
std::optional<uint32> ParseAtomicVersion (std::span<const uint8> Bytes)
{
	const FStringView text(
		reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size() < 32u ? Bytes.size() : 32u));
	constexpr FStringLiteral Prefix = "FRT atomic v";
	const uint32 end = text.Find('\n');
	if (!text.StartsWith(Prefix) || end == FStringView::NotFound)
	{
		return std::nullopt;
	}
	const std::optional<uint32> version = text.Left(end).RightChop(Prefix.Len()).ToUInt32();
	if (!version.has_value())
	{
		return std::nullopt;
	}
	const std::vector<uint8> expected = MakeAtomicVersion(*version);
	if (expected.size() != Bytes.size() || std::memcmp(expected.data(), Bytes.data(), Bytes.size()) != 0)
	{
		return std::nullopt;
	}
	return version;
}

// The derived-data cache's write (M8 decision 2): WriteFileAtomicVia without any flush, through a
// temporary file in a directory of its own, named "<pid>-<n>.tmp" there.
bool WriteFast (
	const std::filesystem::path& Target,
	const std::filesystem::path& TempDir,
	std::span<const uint8> Bytes,
	uint32 Number,
	FString* OutError = nullptr)
{
	const std::filesystem::path temp = TempDir / FString::Format("{}-{}.tmp", GetCurrentProcessId(), Number).ToPath();
	return platform::WriteFileAtomicVia(Target, temp, Bytes, true, OutError, platform::EWriteDurability::Fast);
}

// "Core-Test --frt-test-child=atomic-writer <file> [fast <temporary directory>]": rewrites the file
// with WriteFileAtomic (or, with "fast", WriteFast through that directory), one version after the
// other, until it is killed. Starts after the version the file holds, so versions keep rising from
// child to child. Gives up after a minute, so it never outlives a parent that died without killing
// it (the parent's job object normally sees to that).
int RunAtomicWriter (std::span<const FString> Arguments)
{
	if (Arguments.empty())
	{
		return 2;
	}
	const std::filesystem::path target = Arguments[0].ToPath();
	const bool bFast = Arguments.size() >= 3u && Arguments[1] == "fast";
	const std::filesystem::path tempDir = bFast ? Arguments[2].ToPath() : std::filesystem::path();

	uint32 version = 0u;
	if (const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(target))
	{
		version = ParseAtomicVersion(*bytes).value_or(0u);
	}

	const auto deadline = std::chrono::steady_clock::now() + 60s;
	while (std::chrono::steady_clock::now() < deadline)
	{
		++version;
		if (bFast)
		{
			WriteFast(target, tempDir, MakeAtomicVersion(version), version);
		}
		else
		{
			platform::WriteFileAtomic(target, MakeAtomicVersion(version), false);
		}
	}
	return 0;
}

const bool bAtomicWriterRegistered = test::RegisterChildMode("atomic-writer", &RunAtomicWriter);


// A job object whose processes die when its last handle closes: a child started in it cannot
// outlive the test, whatever happens to the test.
class CKillOnCloseJob
{
public:
	CKillOnCloseJob ()
		: Job(CreateJobObjectW(nullptr, nullptr))
	{
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
		limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		if (Job != nullptr && !SetInformationJobObject(Job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
		{
			CloseHandle(Job);
			Job = nullptr;
		}
	}

	~CKillOnCloseJob ()
	{
		if (Job != nullptr)
		{
			CloseHandle(Job);
		}
	}

	CKillOnCloseJob (const CKillOnCloseJob&) = delete;
	CKillOnCloseJob& operator= (const CKillOnCloseJob&) = delete;

	[[nodiscard]] HANDLE Get () const { return Job; }

private:
	HANDLE Job = nullptr;
};


// Every test works in a directory of this process's own with a non-ASCII name (PlatformTest.cpp has
// the reasons for a per-process parent).
class FileSystemTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Файли 文件 😀 {}", GetCurrentProcessId()).ToPath() / "FileSystem";
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	}

	virtual void TearDown () override
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::remove(Dir.parent_path(), ec);
	}

	[[nodiscard]] std::filesystem::path File (FStringView Name) const { return Dir / Name.ToPath(); }

	std::filesystem::path Dir;
};
}


// ---------------- Identity and stat ----------------

TEST_F(FileSystemTest, IdentitySurvivesARenameAndDiffersAfterACopy)
{
	const std::filesystem::path original = File("Оригінал 原件.bin");
	ASSERT_TRUE(platform::WriteFileBytes(original, MakeBytes(1000u, 1u)));
	const std::optional<platform::SFileIdentity> identity = platform::GetFileIdentity(original);
	ASSERT_TRUE(identity.has_value());
	EXPECT_TRUE(identity->IsValid());

	// A rename into another directory of the same volume keeps it.
	const std::filesystem::path renamed = File("Підтека 子目录") / FStringView("Перейменований 改名.bin").ToPath();
	std::error_code ec;
	std::filesystem::create_directories(renamed.parent_path(), ec);
	std::filesystem::rename(original, renamed, ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	EXPECT_EQ(platform::GetFileIdentity(renamed), identity);
	EXPECT_FALSE(platform::GetFileIdentity(original).has_value());

	// A copy is another file with the same bytes.
	const std::filesystem::path copy = File("Копія 副本.bin");
	ASSERT_TRUE(std::filesystem::copy_file(renamed, copy, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	const std::optional<platform::SFileIdentity> copyIdentity = platform::GetFileIdentity(copy);
	ASSERT_TRUE(copyIdentity.has_value());
	EXPECT_NE(*copyIdentity, *identity);
	EXPECT_NE(copyIdentity->GetHash(), identity->GetHash());
	EXPECT_EQ(ReadBytes(copy), ReadBytes(renamed));

	// Directories have identities of their own too.
	const std::optional<platform::SFileIdentity> directory = platform::GetFileIdentity(renamed.parent_path());
	ASSERT_TRUE(directory.has_value());
	EXPECT_TRUE(directory->IsValid());
	EXPECT_NE(*directory, *identity);

	EXPECT_FALSE(platform::SFileIdentity().IsValid());
}

TEST_F(FileSystemTest, AtomicWritesGiveANewIdentityInPlaceWritesKeepIt)
{
	const std::filesystem::path file = File("Ідентичність.bin");
	ASSERT_TRUE(platform::WriteFileBytes(file, MakeBytes(100u, 1u)));
	const std::optional<platform::SFileIdentity> first = platform::GetFileIdentity(file);
	ASSERT_TRUE(first.has_value());

	ASSERT_TRUE(platform::WriteFileBytes(file, MakeBytes(200u, 2u)));
	EXPECT_EQ(platform::GetFileIdentity(file), first);

	ASSERT_TRUE(platform::WriteFileAtomic(file, MakeBytes(300u, 3u)));
	const std::optional<platform::SFileIdentity> replaced = platform::GetFileIdentity(file);
	ASSERT_TRUE(replaced.has_value());
	EXPECT_NE(*replaced, *first);
}

TEST(PathContainment, NamesBelowADirectoryCompareAsNtfsDoesAndKeepTheirSpelling)
{
	const std::filesystem::path root = std::filesystem::temp_directory_path() / FStringView("Корінь 根").ToPath();
	EXPECT_EQ(platform::NormalizePath(root / "a" / ".." / "b" / ""), root / "b")
		<< "absolute, normal, no trailing separator";
	EXPECT_EQ(platform::NormalizePath(L"C:\\"), std::filesystem::path(L"C:\\")) << "a volume root keeps its own";

	EXPECT_EQ(
		platform::GetRelativePath(root / FStringView("Під/Файл.txt").ToPath(), root),
		std::optional<FString>("Під/Файл.txt"));
	EXPECT_EQ(
		platform::GetRelativePath(root / FStringView("ПІД/файл.TXT").ToPath(), root / FStringView("під").ToPath()),
		std::optional<FString>("файл.TXT"))
		<< "ignoring case, in the path's own spelling";
	EXPECT_EQ(platform::GetRelativePath(root, root / ""), std::optional<FString>(""));
	EXPECT_FALSE(
		platform::GetRelativePath(root / FStringView("Під").ToPath(), root / FStringView("Пі").ToPath()).has_value())
		<< "a name that starts like the directory's is not below it";
	EXPECT_FALSE(platform::GetRelativePath(root / FStringView("s/x").ToPath(), root / FStringView("\u017f").ToPath())
		.has_value())
		<< "'s' and U+017F are two names on NTFS";
	EXPECT_FALSE(
		platform::GetRelativePath(root / FStringView("Під/x").ToPath(), root / FStringView("під").ToPath(), true)
			.has_value())
		<< "case-sensitive when asked";
	EXPECT_EQ(platform::GetRelativePath(L"C:\\x\\y", L"C:\\"), std::optional<FString>("x/y"));
	EXPECT_TRUE(platform::IsAtOrBelow(root / "a", root));
	EXPECT_FALSE(platform::IsAtOrBelow(root, root / "a"));
}

TEST_F(FileSystemTest, StatDescribesFilesAndDirectories)
{
	const std::filesystem::path file = File("Стат 統計.bin");
	ASSERT_TRUE(platform::WriteFileBytes(file, MakeBytes(12345u, 7u)));
	AgeFile(file);

	const std::optional<platform::SFileStat> stat = platform::Stat(file);
	ASSERT_TRUE(stat.has_value());
	EXPECT_EQ(stat->Size, 12345u);
	EXPECT_FALSE(stat->bDirectory);
	EXPECT_FALSE(stat->bReadOnly);
	EXPECT_EQ(stat->Identity, platform::GetFileIdentity(file));
	EXPECT_NE(stat->CreationTime, 0);

	// The documented unit: MSVC's file_time_type ticks (100 ns since 1601).
	std::error_code ec;
	EXPECT_EQ(stat->LastWriteTime, std::filesystem::last_write_time(file, ec).time_since_epoch().count());

	const FWideString wideFile(FString::FromPath(file));
	ASSERT_TRUE(SetFileAttributesW(wideFile.CStr(), FILE_ATTRIBUTE_READONLY));
	const std::optional<platform::SFileStat> readOnly = platform::Stat(file);
	SetFileAttributesW(wideFile.CStr(), FILE_ATTRIBUTE_NORMAL);
	ASSERT_TRUE(readOnly.has_value());
	EXPECT_TRUE(readOnly->bReadOnly);

	const std::optional<platform::SFileStat> directory = platform::Stat(Dir);
	ASSERT_TRUE(directory.has_value());
	EXPECT_TRUE(directory->bDirectory);
	EXPECT_EQ(directory->Size, 0u);

	FString error;
	EXPECT_FALSE(platform::Stat(File("Немає.bin"), &error).has_value());
	EXPECT_TRUE(error.Contains("Немає.bin")) << error.CStr();
}

TEST_F(FileSystemTest, StatIsNotRefusedByAnExclusiveOpen)
{
	const std::filesystem::path file = File("Замкнений.bin");
	ASSERT_TRUE(platform::WriteFileBytes(file, MakeBytes(10u, 1u)));

	// Another process holding the file with no sharing at all (a writer that locks it).
	const HANDLE exclusive = CreateFileW(
		file.c_str(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(exclusive, INVALID_HANDLE_VALUE);
	const std::optional<platform::SFileStat> stat = platform::Stat(file);
	CloseHandle(exclusive);
	ASSERT_TRUE(stat.has_value());
	EXPECT_EQ(stat->Size, 10u);
}


// ---------------- Directory listings ----------------

TEST_F(FileSystemTest, ListingMatchesStat)
{
	// Cyrillic, CJK, an emoji (a surrogate pair), an unpaired surrogate (allowed by NTFS, WTF-8 in
	// the listing), an empty file, a file over 2 MB, a directory.
	std::vector<std::filesystem::path> files = {
		File("Звичайний.txt"), File("漢字 😀.bin"), File("порожній"), File("Великий файл.bin"),
		Dir / std::filesystem::path(L"Lone \xD800 surrogate.txt"),
	};
	ASSERT_TRUE(platform::WriteFileBytes(files[0], AsBytes("abc")));
	ASSERT_TRUE(platform::WriteFileBytes(files[1], MakeBytes(4321u, 2u)));
	ASSERT_TRUE(platform::WriteFileBytes(files[2], {}));
	ASSERT_TRUE(platform::WriteFileBytes(files[3], MakeBytes(3u * 1024u * 1024u + 1u, 3u)));
	ASSERT_TRUE(platform::WriteFileBytes(files[4], AsBytes("x")));
	const std::filesystem::path directory = File("Тека 文件夹");
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::create_directory(directory, ec));
	files.push_back(directory);

	std::set<FString> expected;
	for (const std::filesystem::path& file : files)
	{
		expected.insert(FString::FromPath(file.filename()));
	}

	std::set<FString> seen;
	FString error;
	const bool bListed = platform::EnumerateDirectory(Dir, [&] (const platform::SDirectoryEntry& Entry)
	{
		EXPECT_TRUE(seen.insert(FString(Entry.Name)).second) << "listed twice: " << FString(Entry.Name).CStr();
		const std::optional<platform::SFileStat> stat = platform::Stat(Dir / Entry.Name.ToPath());
		ASSERT_TRUE(stat.has_value()) << FString(Entry.Name).CStr();
		EXPECT_EQ(Entry.Stat.Identity, stat->Identity) << FString(Entry.Name).CStr();
		EXPECT_EQ(Entry.Stat.Size, stat->Size) << FString(Entry.Name).CStr();
		EXPECT_EQ(Entry.Stat.LastWriteTime, stat->LastWriteTime) << FString(Entry.Name).CStr();
		EXPECT_EQ(Entry.Stat.CreationTime, stat->CreationTime) << FString(Entry.Name).CStr();
		EXPECT_EQ(Entry.Stat.bDirectory, stat->bDirectory) << FString(Entry.Name).CStr();
		EXPECT_FALSE(Entry.bReparsePoint);
	}, &error);
	EXPECT_TRUE(bListed) << error.CStr();
	EXPECT_EQ(seen, expected);   // no "." or "..", and every name round-trips
}

TEST_F(FileSystemTest, ListingOfALargeDirectoryIsComplete)
{
	// Long names: about 300 entries fit one 64 KB listing call, so this takes several.
	constexpr uint32 Count = 1200u;
	for (uint32 i = 0u; i < Count; ++i)
	{
		ASSERT_TRUE(platform::WriteFileBytes(
			File(FString::Format("Файл з досить довгою назвою, номер {:05}.txt", i)), {}, false));
	}

	uint32 listed = 0u;
	std::set<FString> names;
	std::unordered_set<platform::SFileIdentity, SIdentityHash> identities;
	ASSERT_TRUE(platform::EnumerateDirectory(Dir, [&] (const platform::SDirectoryEntry& Entry)
	{
		++listed;
		names.insert(FString(Entry.Name));
		EXPECT_TRUE(Entry.Stat.Identity.IsValid());
		identities.insert(Entry.Stat.Identity);
	}));
	EXPECT_EQ(listed, Count);
	EXPECT_EQ(names.size(), Count);
	EXPECT_EQ(identities.size(), Count);   // every file its own identity
}

TEST_F(FileSystemTest, ListingStopsWhenTheCallbackSaysSoAndReportsErrors)
{
	for (uint32 i = 0u; i < 5u; ++i)
	{
		ASSERT_TRUE(platform::WriteFileBytes(File(FString::Format("{}.txt", i)), {}));
	}
	uint32 calls = 0u;
	EXPECT_TRUE(
		platform::EnumerateDirectory(Dir, [&calls] (const platform::SDirectoryEntry&) { return ++calls < 2u; }));
	EXPECT_EQ(calls, 2u);

	FString error;
	EXPECT_FALSE(platform::EnumerateDirectory(File("Немає"), [] (const platform::SDirectoryEntry&) {}, &error));
	EXPECT_TRUE(error.Contains("Немає")) << error.CStr();

	// A file is no directory.
	error.Clear();
	EXPECT_FALSE(platform::EnumerateDirectory(File("0.txt"), [] (const platform::SDirectoryEntry&) {}, &error));
	EXPECT_FALSE(error.IsEmpty());

	// An empty directory lists nothing and succeeds.
	const std::filesystem::path empty = File("Порожня");
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::create_directory(empty, ec));
	EXPECT_TRUE(ListNames(empty).empty());
	EXPECT_TRUE(platform::EnumerateDirectory(empty, [] (const platform::SDirectoryEntry&) { ADD_FAILURE(); }));
}


// ---------------- Writes ----------------

TEST_F(FileSystemTest, WriteFileBytesRoundTrip)
{
	const std::filesystem::path file = File("Байти") / FStringView("дані 😀.bin").ToPath();
	const std::vector<uint8> bytes = MakeBytes(70000u, 4u);
	ASSERT_TRUE(platform::WriteFileBytes(file, bytes));   // creates the directory
	EXPECT_EQ(ReadBytes(file), bytes);

	ASSERT_TRUE(platform::WriteFileBytes(file, AsBytes("short")));
	EXPECT_EQ(ReadBytes(file), std::vector<uint8>(AsBytes("short").begin(), AsBytes("short").end()));

	FString error;
	EXPECT_FALSE(platform::WriteFileBytes(File("Немає") / "a.bin", AsBytes("x"), false, &error));
	EXPECT_FALSE(error.IsEmpty());
}

TEST_F(FileSystemTest, AnUncachedReadGivesTheFilesBytes)
{
	// Past the cache, in whole sectors: sizes that are not a sector's multiple, larger than one 4 MiB chunk,
	// empty; a missing file fails with the reason.
	for (const size_t size : { size_t(0u), size_t(1u), size_t(4095u), size_t(70000u), size_t((4u << 20u) + 4097u) })
	{
		const std::filesystem::path file = File("Без кешу") / FString::Format("{}.bin", size).ToPath();
		const std::vector<uint8> bytes = MakeBytes(size, 9u);
		ASSERT_TRUE(platform::WriteFileAtomic(file, bytes));
		FString error;
		const std::optional<std::vector<uint8>> read = platform::ReadFileBytesUncached(file, &error);
		ASSERT_TRUE(read.has_value()) << error.CStr();
		EXPECT_EQ(*read, bytes) << size;
	}
	FString error;
	EXPECT_FALSE(platform::ReadFileBytesUncached(File("Немає.bin"), &error).has_value());
	EXPECT_FALSE(error.IsEmpty());
}

TEST_F(FileSystemTest, WriteFileAtomicReplacesAndLeavesNoTemporaryFile)
{
	const std::filesystem::path subdirectory = File("Атомарно 原子");
	const std::filesystem::path file = subdirectory / FStringView("Мета 😀.meta").ToPath();
	const std::vector<uint8> first = MakeBytes(5000u, 1u);
	ASSERT_TRUE(platform::WriteFileAtomic(file, first));   // creates the directory
	EXPECT_EQ(ReadBytes(file), first);

	const std::vector<uint8> second = MakeBytes(100u, 2u);
	ASSERT_TRUE(platform::WriteFileAtomic(file, second));
	EXPECT_EQ(ReadBytes(file), second);

	ASSERT_TRUE(platform::WriteFileAtomic(file, FStringView("Guid: текст\n")));
	EXPECT_EQ(platform::ReadFileText(file).value_or("<unreadable>"), "Guid: текст\n");

	ASSERT_TRUE(platform::WriteFileAtomic(file, std::span<const uint8>()));
	EXPECT_TRUE(ReadBytes(file).empty());

	// Only the file itself: every temporary file was renamed into place.
	EXPECT_EQ(ListNames(subdirectory), std::vector<FString> { FString("Мета 😀.meta") });

	// A name longer than the part of it the temporary file's name keeps (64 UTF-16 units), cut where
	// a surrogate pair would be split ("a" puts every emoji's high surrogate at an odd unit). Short
	// enough for the whole path to stay within MAX_PATH, which the engine does not lift.
	const std::filesystem::path longName = File("a" + FString::Repeat("😀", 60u) + ".txt");
	FString error;
	ASSERT_TRUE(platform::WriteFileAtomic(longName, AsBytes("long"), true, &error)) << error.CStr();
	EXPECT_EQ(ReadBytes(longName).size(), 4u);
}

// The temporary file's name is longer than the target's, and the engine does not lift MAX_PATH (no
// longPathAware manifest): a target whose path is a little under the limit must still be written
// atomically wherever WriteFileBytes can write it in place. The target's path is 255 UTF-16 units,
// its temporary file's well over 259.
TEST_F(FileSystemTest, WriteFileAtomicWorksWhereverWriteFileBytesDoes)
{
	constexpr size_t TargetUnits = 255u;
	constexpr size_t NameUnits = 14u;
	const std::filesystem::path parentStart = Dir / FStringView("Довгий шлях ").ToPath();
	const size_t fill = TargetUnits - NameUnits - 1u - parentStart.native().size();
	ASSERT_LT(fill, 255u);
	const std::filesystem::path parent =
		Dir / (FStringView("Довгий шлях ").ToPath().native() + std::wstring(fill, L'ш'));
	const std::filesystem::path target = parent / FStringView("Ціль 目标 файл.b").ToPath();
	ASSERT_EQ(target.filename().native().size(), NameUnits);
	ASSERT_EQ(target.native().size(), TargetUnits);
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::create_directories(parent, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();

	FString error;
	ASSERT_TRUE(platform::WriteFileBytes(target, AsBytes("in place"), false, &error)) << error.CStr();

	const std::vector<uint8> first = MakeBytes(3000u, 21u);
	ASSERT_TRUE(platform::WriteFileAtomic(target, first, false, &error)) << error.CStr();
	EXPECT_EQ(ReadBytes(target), first);
	const std::vector<uint8> second = MakeBytes(100u, 22u);
	ASSERT_TRUE(platform::WriteFileAtomic(target, second, false, &error)) << error.CStr();
	EXPECT_EQ(ReadBytes(target), second);
	EXPECT_EQ(ListNames(parent), std::vector<FString> { FString::FromPath(target.filename()) });
}

// Past MAX_PATH every call of the file layer runs on extended-length paths, so what it writes there
// it can read, stat, list and write again: a target of about 290 units in two directories that
// WriteFileAtomic creates (the inner one starts past MAX_PATH too), the rename's new name included.
// Only the cleanup goes through "\\?\" paths by hand: the engine deletes nothing outright.
TEST_F(FileSystemTest, EveryFileCallTakesAPathPastMaxPath)
{
	const std::wstring prefix = L"\\\\?\\";
	const std::filesystem::path outer = Dir / std::filesystem::path(std::wstring(200u, L'д'));
	const std::filesystem::path parent = outer / std::filesystem::path(std::wstring(40u, L'ш'));
	const std::filesystem::path target = parent / FStringView("Ціль 目标.bin").ToPath();
	const std::filesystem::path text = parent / FStringView("Текст.txt").ToPath();
	ASSERT_GE(parent.native().size(), static_cast<size_t>(MAX_PATH));

	FString error;
	EXPECT_TRUE(platform::WriteFileAtomic(target, AsBytes("first"), true, &error)) << error.CStr();
	EXPECT_TRUE(platform::WriteFileAtomic(target, AsBytes("past MAX_PATH"), false, &error)) << error.CStr();

	const std::optional<platform::SFileStat> stat = platform::Stat(target, &error);
	ASSERT_TRUE(stat.has_value()) << error.CStr();
	EXPECT_EQ(stat->Size, 13u);
	EXPECT_FALSE(stat->bDirectory);
	const std::optional<platform::SFileIdentity> identity = platform::GetFileIdentity(target, &error);
	ASSERT_TRUE(identity.has_value()) << error.CStr();
	EXPECT_EQ(*identity, stat->Identity);

	// Only the file: no temporary file left behind.
	std::vector<FString> names;
	EXPECT_TRUE(platform::EnumerateDirectory(parent, [&] (const platform::SDirectoryEntry& Entry)
	{
		names.emplace_back(Entry.Name);
		EXPECT_EQ(Entry.Stat.Identity, stat->Identity);
	}, &error)) << error.CStr();
	EXPECT_EQ(names, std::vector<FString> { FString::FromPath(target.filename()) });

	FString read;
	EXPECT_EQ(platform::ReadFileChunksStable(target, [&read] (std::span<const uint8> Bytes)
	{
		read.Append(FStringView(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size())));
	}), platform::EStableRead::Stable);
	EXPECT_EQ(read, "past MAX_PATH");
	EXPECT_EQ(platform::ReadFileText(target).value_or("<unreadable>"), "past MAX_PATH");
	EXPECT_TRUE(platform::QueryVolumeInfo(target, &error).has_value()) << error.CStr();

	EXPECT_TRUE(platform::WriteFileBytes(target, AsBytes("in place"), false, &error)) << error.CStr();
	EXPECT_EQ(ReadBytes(target).size(), 8u);
	EXPECT_TRUE(platform::WriteFileText(text, "text"));
	EXPECT_EQ(platform::ReadFileText(text).value_or("<unreadable>"), "text");

	EXPECT_TRUE(DeleteFileW((prefix + target.native()).c_str()));
	EXPECT_TRUE(DeleteFileW((prefix + text.native()).c_str()));
	EXPECT_TRUE(RemoveDirectoryW((prefix + parent.native()).c_str()))
		<< platform::GetSystemErrorMessage(GetLastError()).CStr();
	EXPECT_TRUE(RemoveDirectoryW((prefix + outer.native()).c_str()))
		<< platform::GetSystemErrorMessage(GetLastError()).CStr();
}

// CreateDirectoryW's own limit is 12 units below MAX_PATH (room for an 8.3 name inside): unprefixed, a directory path of
// 248-259 units fails with ERROR_FILENAME_EXCED_RANGE, which no parent fixes, so a writer that creates its parent
// directories prefixes them from 248 units, not from MAX_PATH - a cooked chunk's or a DDC value's directory can land in
// that window. Each write creates two missing directories, the inner one exactly 247, 248, 255 or 259 units long (both
// edges of the window and its middle), and its file in it.
TEST_F(FileSystemTest, AWriterCreatesItsParentDirectoriesAtEveryLengthBelowMaxPath)
{
	const std::wstring prefix = L"\\\\?\\";
	for (const size_t units : { 247u, 248u, 255u, 259u })
	{
		SCOPED_TRACE(FString::Format("a directory of {} UTF-16 units", units).CStr());
		const std::filesystem::path outer =
			std::filesystem::absolute(Dir / FString::Format("Тека {} 目录", units).ToPath());
		ASSERT_LT(outer.native().size() + 2u, units);
		const std::filesystem::path inner =
			outer / std::filesystem::path(std::wstring(units - outer.native().size() - 1u, L'ш'));
		ASSERT_EQ(inner.native().size(), units);
		const std::filesystem::path file = inner / FStringView("Файл 文件.bin").ToPath();

		FString error;
		EXPECT_TRUE(platform::WriteFileBytes(file, AsBytes("written"), true, &error)) << error.CStr();
		const std::optional<platform::SFileStat> stat = platform::Stat(inner, &error);
		ASSERT_TRUE(stat.has_value()) << error.CStr();
		EXPECT_TRUE(stat->bDirectory);
		EXPECT_EQ(platform::ReadFileText(file).value_or("<unreadable>"), "written");

		// The file's path is past MAX_PATH from 248 units on: removed through "\\?\" paths by hand, since the engine
		// deletes nothing outright.
		EXPECT_TRUE(DeleteFileW((prefix + file.native()).c_str()))
			<< platform::GetSystemErrorMessage(GetLastError()).CStr();
		EXPECT_TRUE(RemoveDirectoryW((prefix + inner.native()).c_str()))
			<< platform::GetSystemErrorMessage(GetLastError()).CStr();
	}
}

TEST_F(FileSystemTest, WriteFileAtomicRefusesAReadOnlyFileAndKeepsIt)
{
	const std::filesystem::path file = File("Тільки читання.txt");
	ASSERT_TRUE(platform::WriteFileAtomic(file, AsBytes("old")));
	const FWideString wideFile(FString::FromPath(file));
	ASSERT_TRUE(SetFileAttributesW(wideFile.CStr(), FILE_ATTRIBUTE_READONLY));

	const auto start = std::chrono::steady_clock::now();
	FString error;
	const bool bWritten = platform::WriteFileAtomic(file, AsBytes("new"), true, &error);
	const auto elapsed = std::chrono::steady_clock::now() - start;
	SetFileAttributesW(wideFile.CStr(), FILE_ATTRIBUTE_NORMAL);

	EXPECT_FALSE(bWritten);
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_LT(elapsed, 500ms);   // no retrying: it will not clear by itself
	EXPECT_EQ(platform::ReadFileText(file).value_or("<unreadable>"), "old");
	EXPECT_EQ(ListNames(Dir), std::vector<FString> { FString("Тільки читання.txt") });
}

TEST_F(FileSystemTest, ReplaceFileAtomicWaitsForAHolderToLetGo)
{
	const std::filesystem::path target = File("Ціль.txt");
	const std::filesystem::path temp = File("Тимчасовий.tmp");
	ASSERT_TRUE(platform::WriteFileBytes(target, AsBytes("old")));
	ASSERT_TRUE(platform::WriteFileBytes(temp, AsBytes("new")));

	// Held open without FILE_SHARE_DELETE, as an indexer or a viewer may: the replace fails until the
	// handle is closed, 150 ms later.
	const HANDLE holder = CreateFileW(
		target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);
	std::thread release([holder]
	{
		std::this_thread::sleep_for(150ms);
		CloseHandle(holder);
	});

	FString error;
	const bool bReplaced = platform::ReplaceFileAtomic(temp, target, &error);
	release.join();
	EXPECT_TRUE(bReplaced) << error.CStr();
	EXPECT_EQ(platform::ReadFileText(target).value_or("<unreadable>"), "new");
	EXPECT_FALSE(std::filesystem::exists(temp));
}

TEST_F(FileSystemTest, ReplaceFileAtomicGivesUpOnAFileThatStaysHeld)
{
	const std::filesystem::path target = File("Ціль.txt");
	const std::filesystem::path temp = File("Тимчасовий.tmp");
	ASSERT_TRUE(platform::WriteFileBytes(target, AsBytes("old")));
	ASSERT_TRUE(platform::WriteFileBytes(temp, AsBytes("new")));

	const HANDLE holder = CreateFileW(
		target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);
	FString error;
	const bool bReplaced = platform::ReplaceFileAtomic(temp, target, &error);
	CloseHandle(holder);

	EXPECT_FALSE(bReplaced);
	EXPECT_TRUE(error.Contains("Ціль.txt")) << error.CStr();
	// Both untouched: the temporary file is the caller's to delete or retry.
	EXPECT_EQ(platform::ReadFileText(target).value_or("<unreadable>"), "old");
	EXPECT_EQ(platform::ReadFileText(temp).value_or("<unreadable>"), "new");
}


namespace
{
// The test I3 asks for: a writer killed at random moments, as a crash would stop it, never leaves the
// file torn. Each round starts Core-Test again as an atomic-writer child (in a job that kills it if
// this process dies), waits until it is writing, lets it run a random few milliseconds more and kills
// it with TerminateProcess - no cleanup runs, whatever it was doing. The file must then hold one
// complete version, newer than before; temporary files of the killed writes may be left behind in
// TempDir (they show the kills landed mid-write), nothing else. TempDir is the target's own directory
// for WriteFileAtomic, the given directory for a fast write (ChildArguments "fast <TempDir>").
void ExpectKilledWritersLeaveOneCompleteVersion (
	const std::filesystem::path& Target,
	const std::filesystem::path& TempDir,
	FStringView ChildArguments)
{
	const std::filesystem::path& target = Target;
	const CKillOnCloseJob job;
	ASSERT_NE(job.Get(), nullptr);

	const uint32 seed = std::random_device()();
	SCOPED_TRACE(::testing::Message() << "seed " << seed);
	std::mt19937 random(seed);
	std::uniform_int_distribution<uint32> extraMs(0u, 40u);

	// At least MinRounds kills, and more until one has landed mid-write (a temporary file is left), so the
	// test proves what it claims however the scheduler times the kills: random 0-40 ms delays usually hit
	// a write in progress within a few rounds, but not always within a fixed count.
	constexpr uint32 MinRounds = 16u;
	constexpr uint32 MaxRounds = 64u;
	const FString targetName = FString::FromPath(target.filename());
	const bool bOwnTempDir = TempDir != target.parent_path();
	// WriteFileAtomic's ".<name>.<pid>-<n>.tmp" beside the target, or anything ending ".tmp" in a directory of its own.
	const auto isTemporary = [&] (const FString& Name)
	{
		return Name != targetName && (bOwnTempDir ? Name.EndsWith(".tmp") : IsTemporaryName(Name));
	};
	const auto countTemporaryFiles = [&] ()
	{
		uint32 count = 0u;
		for (const FString& name : ListNames(TempDir))
		{
			count += isTemporary(name) ? 1u : 0u;
		}
		return count;
	};
	uint32 version = 0u;
	for (uint32 round = 0u; round < MaxRounds && (round < MinRounds || countTemporaryFiles() == 0u); ++round)
	{
		const std::optional<platform::SFileIdentity> identityBefore = platform::GetFileIdentity(target);
		ASSERT_TRUE(identityBefore.has_value());

		FWideString commandLine(FString::Format(
			"\"{}\" {}atomic-writer \"{}\"{}{}",
			FString::FromPath(platform::GetExecutablePath()), test::ChildModeSwitch,
			FString::FromPath(target), ChildArguments.IsEmpty() ? "" : " ", ChildArguments).View());
		STARTUPINFOW startup = {};
		startup.cb = sizeof(startup);
		PROCESS_INFORMATION process = {};
		ASSERT_TRUE(CreateProcessW(
			nullptr, commandLine.GetData(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
			nullptr, &startup, &process))
			<< platform::GetSystemErrorMessage(GetLastError()).CStr();
		const bool bInJob = AssignProcessToJobObject(job.Get(), process.hProcess) != 0;
		ResumeThread(process.hThread);

		// Writing: its first replace gave the file a new identity.
		const auto deadline = std::chrono::steady_clock::now() + 20s;
		bool bWriting = false;
		while (!bWriting && std::chrono::steady_clock::now() < deadline
			&& WaitForSingleObject(process.hProcess, 0u) == WAIT_TIMEOUT)
		{
			const std::optional<platform::SFileIdentity> identity = platform::GetFileIdentity(target);
			bWriting = identity.has_value() && *identity != *identityBefore;
			if (!bWriting)
			{
				std::this_thread::sleep_for(1ms);
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(extraMs(random)));

		TerminateProcess(process.hProcess, 9u);
		WaitForSingleObject(process.hProcess, 10'000u);
		CloseHandle(process.hThread);
		CloseHandle(process.hProcess);
		ASSERT_TRUE(bInJob);
		ASSERT_TRUE(bWriting) << "round " << round << ": the child never wrote";

		const std::vector<uint8> bytes = ReadBytes(target);
		const std::optional<uint32> found = ParseAtomicVersion(bytes);
		ASSERT_TRUE(found.has_value()) << "round " << round << ": the file holds no complete version (" << bytes.size()
			<< " bytes)";
		EXPECT_GT(*found, version) << "round " << round;
		version = *found;
	}

	uint32 temporaryFiles = 0u;
	for (const FString& name : ListNames(TempDir))
	{
		if (name == targetName)
		{
			continue;
		}
		EXPECT_TRUE(isTemporary(name)) << name.CStr();
		++temporaryFiles;
	}
	if (bOwnTempDir)
	{
		// The target's directory holds the target only: every unfinished write stayed in its own directory.
		EXPECT_EQ(ListNames(target.parent_path()), std::vector<FString> { targetName });
	}
	// At least one kill landed between creating a temporary file and renaming it: the test killed
	// writes in progress, not only a writer between writes.
	EXPECT_GT(temporaryFiles, 0u);
	::testing::Test::RecordProperty("LastVersion", static_cast<int>(version));
	::testing::Test::RecordProperty("TemporaryFilesLeft", static_cast<int>(temporaryFiles));
}
}


TEST_F(FileSystemTest, WriteFileAtomicSurvivesAKilledWriter)
{
	const std::filesystem::path target = File("Атомарний запис 原子.bin");
	ASSERT_TRUE(platform::WriteFileAtomic(target, MakeAtomicVersion(0u)));
	ExpectKilledWritersLeaveOneCompleteVersion(target, Dir, {});
}

// The same for the derived-data cache's fast write (M8 decision 2): it drops only the flushes, so a killed
// writer - a crash of the process, not of the OS - still leaves one complete version, and its unfinished
// writes only in the temporary directory.
TEST_F(FileSystemTest, AFastWriteSurvivesAKilledWriter)
{
	const std::filesystem::path target = File("Швидкий запис 快速") / FStringView("Значення.val").ToPath();
	const std::filesystem::path tempDir = File("Тимчасові 临时");
	FString error;
	ASSERT_TRUE(WriteFast(target, tempDir, MakeAtomicVersion(0u), 0u, &error)) << error.CStr();
	ExpectKilledWritersLeaveOneCompleteVersion(
		target, tempDir, FString::Format("fast \"{}\"", FString::FromPath(tempDir)).View());
}

// A fast write is the same atomic replace without the flushes: it creates and replaces the file with
// each version whole (larger, smaller, empty), leaves no temporary file anywhere, refuses a temporary
// name that is taken, and keeps the target's directory free of temporary names.
TEST_F(FileSystemTest, AFastWriteReplacesAtomicallyAndLeavesNoTemporaryFile)
{
	const std::filesystem::path target = File("Кеш 缓存") / FStringView("Значення 😀.val").ToPath();
	const std::filesystem::path tempDir = File("Тимчасові 临时");
	FString error;
	uint32 number = 0u;
	for (const std::vector<uint8>& bytes :
		{ MakeBytes(5000u, 41u), MakeBytes(300000u, 42u), MakeBytes(100u, 43u), std::vector<uint8>() })
	{
		ASSERT_TRUE(WriteFast(target, tempDir, bytes, ++number, &error)) << error.CStr();   // the first creates both directories
		EXPECT_EQ(ReadBytes(target), bytes) << bytes.size();
		EXPECT_TRUE(ListNames(tempDir).empty()) << "renamed into place";
		EXPECT_EQ(ListNames(target.parent_path()), std::vector<FString> { FString("Значення 😀.val") });
	}

	const std::filesystem::path taken = tempDir / FStringView("зайнятий.tmp").ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(taken, AsBytes("someone else's")));
	EXPECT_FALSE(platform::WriteFileAtomicVia(
		target, taken, MakeBytes(10u, 44u), true, &error, platform::EWriteDurability::Fast));
	EXPECT_TRUE(error.Contains("зайнятий.tmp")) << error.CStr();
	EXPECT_TRUE(ReadBytes(target).empty()) << "the last version stays";
	EXPECT_EQ(platform::ReadFileText(taken).value_or("<unreadable>"), "someone else's");

	// A read-only target is refused before anything is written, as for a durable write.
	const std::filesystem::path readOnly = File("Кеш 缓存") / FStringView("Тільки читання.val").ToPath();
	ASSERT_TRUE(WriteFast(readOnly, tempDir, AsBytes("old"), ++number, &error)) << error.CStr();
	const FWideString wideReadOnly(FString::FromPath(readOnly));
	ASSERT_TRUE(SetFileAttributesW(wideReadOnly.CStr(), FILE_ATTRIBUTE_READONLY));
	EXPECT_FALSE(WriteFast(readOnly, tempDir, AsBytes("new"), ++number, &error));
	SetFileAttributesW(wideReadOnly.CStr(), FILE_ATTRIBUTE_NORMAL);
	EXPECT_EQ(platform::ReadFileText(readOnly).value_or("<unreadable>"), "old");
	EXPECT_TRUE(ListNames(tempDir) == std::vector<FString> { FString("зайнятий.tmp") })
		<< "no temporary file of a refused write";
}

// Readers of a file that fast writes keep replacing see one whole version or the next, never a mix or
// a cut-off one: the rename is what makes a write visible, flushed or not. Two readers on threads of
// their own read the file again and again while a writer replaces it with versions of 256 KiB to 1 MiB.
TEST_F(FileSystemTest, AReaderSeesTheOldOrTheNewBytesOfAFastWrite)
{
	const std::filesystem::path target = File("Читання 读取") / FStringView("Значення.val").ToPath();
	const std::filesystem::path tempDir = File("Тимчасові 临时");
	FString error;
	ASSERT_TRUE(WriteFast(target, tempDir, MakeAtomicVersion(1u), 1u, &error)) << error.CStr();

	std::atomic<bool> bStop = false;
	struct SReaderResult
	{
		uint32 Reads = 0u;
		uint32 Unreadable = 0u;   // the open met the rename (a sharing violation): no bytes, so nothing seen
		uint32 Mixed = 0u;
		uint32 Backwards = 0u;
	};
	SReaderResult results[2];
	std::vector<std::thread> readers;
	for (SReaderResult& result : results)
	{
		readers.emplace_back([&target, &bStop, &result] ()
		{
			uint32 last = 0u;
			while (!bStop.load())
			{
				const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(target);
				if (!bytes)
				{
					++result.Unreadable;
					continue;
				}
				++result.Reads;
				const std::optional<uint32> version = ParseAtomicVersion(*bytes);
				if (!version)
				{
					++result.Mixed;
					continue;
				}
				result.Backwards += *version < last ? 1u : 0u;
				last = *version;
			}
		});
	}
	uint32 written = 0u;
	for (uint32 version = 2u; version <= 60u; ++version)
	{
		written += WriteFast(target, tempDir, MakeAtomicVersion(version), version, &error) ? 1u : 0u;
	}
	bStop = true;
	for (std::thread& reader : readers)
	{
		reader.join();
	}

	EXPECT_EQ(written, 59u) << error.CStr();
	EXPECT_EQ(ParseAtomicVersion(ReadBytes(target)), std::optional<uint32>(60u));
	for (const SReaderResult& result : results)
	{
		EXPECT_GT(result.Reads, 0u);
		EXPECT_EQ(result.Mixed, 0u) << "of " << result.Reads << " reads";
		EXPECT_EQ(result.Backwards, 0u) << "a reader saw an older version after a newer one";
	}
	EXPECT_TRUE(ListNames(tempDir).empty());
	RecordProperty("Reads", static_cast<int>(results[0].Reads + results[1].Reads));
	RecordProperty("Unreadable", static_cast<int>(results[0].Unreadable + results[1].Unreadable));
}


TEST_F(FileSystemTest, WriteFileAtomicViaWritesThroughTheGivenTemporaryFile)
{
	const std::filesystem::path target = File("Ціль 目标") / FStringView("Запис.bin").ToPath();
	const std::filesystem::path tmpDir = File("Тимчасові");
	const std::vector<uint8> first = MakeBytes(5000u, 31u);
	FString error;
	ASSERT_TRUE(platform::WriteFileAtomicVia(target, tmpDir / FStringView("один.tmp").ToPath(), first, true, &error))
		<< error.CStr();
	EXPECT_EQ(ReadBytes(target), first);
	EXPECT_TRUE(ListNames(tmpDir).empty());   // renamed into place
	EXPECT_EQ(ListNames(target.parent_path()), std::vector<FString> { FString("Запис.bin") });

	const std::vector<uint8> second = MakeBytes(100u, 32u);
	ASSERT_TRUE(platform::WriteFileAtomicVia(target, tmpDir / FStringView("два.tmp").ToPath(), second, true, &error))
		<< error.CStr();
	EXPECT_EQ(ReadBytes(target), second);

	// A temporary name that is taken (another writer's, or a crashed one's) is refused, never shared:
	// the target and the other file stay as they were.
	const std::filesystem::path taken = tmpDir / FStringView("зайнятий.tmp").ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(taken, AsBytes("someone else's")));
	EXPECT_FALSE(platform::WriteFileAtomicVia(target, taken, MakeBytes(10u, 33u), true, &error));
	EXPECT_TRUE(error.Contains("зайнятий.tmp")) << error.CStr();
	EXPECT_EQ(ReadBytes(target), second);
	EXPECT_EQ(platform::ReadFileText(taken).value_or("<unreadable>"), "someone else's");
}

TEST_F(FileSystemTest, AppendFileAppendsAtTheEndAndReportsItsSize)
{
	const std::filesystem::path file = File("Журнал 日志") / FStringView("записи.log").ToPath();
	platform::CAppendFile log;
	EXPECT_FALSE(log.IsOpen());
	FString error;
	EXPECT_FALSE(log.Append(AsBytes("x"), &error));
	ASSERT_TRUE(log.Open(file, true, &error)) << error.CStr();   // creates the directory and the file
	EXPECT_EQ(log.GetSize(), 0u);
	ASSERT_TRUE(log.Append(AsBytes("перший\n"), &error)) << error.CStr();
	ASSERT_TRUE(log.Append({}, &error)) << error.CStr();
	ASSERT_TRUE(log.Append(AsBytes("second\n"), &error)) << error.CStr();
	EXPECT_TRUE(log.Flush(&error)) << error.CStr();
	EXPECT_EQ(log.GetSize(), FStringView("перший\nsecond\n").Len());

	// Readers are never refused while it is open, and see every append at once.
	EXPECT_EQ(platform::ReadFileText(file).value_or("<unreadable>"), "перший\nsecond\n");

	// Opening again appends after what is there; a write from another handle lands at the end too.
	platform::CAppendFile other;
	ASSERT_TRUE(other.Open(file, false, &error)) << error.CStr();
	ASSERT_TRUE(other.Append(AsBytes("third\n"), &error)) << error.CStr();
	ASSERT_TRUE(log.Append(AsBytes("fourth\n"), &error)) << error.CStr();
	EXPECT_EQ(platform::ReadFileText(file).value_or("<unreadable>"), "перший\nsecond\nthird\nfourth\n");

	// Moves keep the handle; an atomic replace of the file goes through while it is open.
	platform::CAppendFile moved = std::move(log);
	EXPECT_FALSE(log.IsOpen());
	EXPECT_TRUE(moved.IsOpen());
	EXPECT_TRUE(platform::WriteFileAtomic(file, AsBytes("compacted\n"), false, &error)) << error.CStr();
	moved.Close();
	other.Close();
	ASSERT_TRUE(moved.Open(file, false, &error)) << error.CStr();
	ASSERT_TRUE(moved.Append(AsBytes("after\n"), &error)) << error.CStr();
	EXPECT_EQ(platform::ReadFileText(file).value_or("<unreadable>"), "compacted\nafter\n");

	EXPECT_FALSE(platform::CAppendFile().Open(File("Немає") / "a.log", false, &error));
	EXPECT_FALSE(error.IsEmpty());
}

// Appenders on separate handles - as separate processes would hold them - never tear each other's
// records: every record is found whole, each exactly once.
TEST_F(FileSystemTest, ConcurrentAppendsNeverInterleave)
{
	const std::filesystem::path file = File("Спільний.log");
	constexpr uint32 Writers = 4u;
	constexpr uint32 RecordsPerWriter = 500u;
	std::vector<std::thread> threads;
	for (uint32 writer = 0u; writer < Writers; ++writer)
	{
		threads.emplace_back([&file, writer]
		{
			platform::CAppendFile log;
			if (!log.Open(file))
			{
				return;
			}
			for (uint32 i = 0u; i < RecordsPerWriter; ++i)
			{
				// Records of different lengths, up to 3 KB: "<writer> <i> <filler>\n".
				FString record = FString::Format("{} {} ", writer, i)
					+ FString::Repeat("x", (writer * 997u + i * 31u) % 3000u) + "\n";
				log.Append(record.AsBytes());
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}

	const FString text = platform::ReadFileText(file).value_or("");
	std::set<std::pair<uint32, uint32>> seen;
	for (const FStringView line : text.Lines())
	{
		FStringView rest = line;
		const std::optional<uint32> writer = rest.ConsumeToken(' ').TryParse<uint32>();
		const std::optional<uint32> i = rest.ConsumeToken(' ').TryParse<uint32>();
		ASSERT_TRUE(writer.has_value() && i.has_value()) << "a torn record";
		EXPECT_EQ(rest, FString::Repeat("x", (*writer * 997u + *i * 31u) % 3000u)) << "record " << *writer << " " << *i;
		EXPECT_TRUE(seen.emplace(*writer, *i).second);
	}
	EXPECT_EQ(seen.size(), Writers * RecordsPerWriter);
}

TEST_F(FileSystemTest, RemoveFileDeletesAFileEvenWhileAReaderHasItOpen)
{
	const std::filesystem::path file = File("Видалити 删除.bin");
	ASSERT_TRUE(platform::WriteFileBytes(file, MakeBytes(1000u, 41u)));
	FString error;
	EXPECT_TRUE(platform::RemoveFile(file, &error)) << error.CStr();
	EXPECT_FALSE(std::filesystem::exists(file));
	// Already gone: nothing to do, and that is success.
	EXPECT_TRUE(platform::RemoveFile(file, &error)) << error.CStr();
	EXPECT_TRUE(platform::RemoveFile(File("Немає") / "a.bin", &error)) << error.CStr();

	// A reader keeps its bytes; the name is free at once for a new file.
	const std::vector<uint8> bytes = MakeBytes(4096u, 42u);
	ASSERT_TRUE(platform::WriteFileBytes(file, bytes));
	platform::CBlockingFileReader reader;
	ASSERT_TRUE(reader.Open(file));
	EXPECT_TRUE(platform::RemoveFile(file, &error)) << error.CStr();
	EXPECT_FALSE(std::filesystem::exists(file));
	ASSERT_TRUE(platform::WriteFileBytes(file, AsBytes("new")));
	std::vector<uint8> read(bytes.size());
	EXPECT_TRUE(reader.ReadExactAt(0u, read));
	EXPECT_EQ(read, bytes);
	reader.Close();
	EXPECT_EQ(platform::ReadFileText(file).value_or("<unreadable>"), "new");

	// Never a directory, and not a read-only file.
	const std::filesystem::path directory = File("Тека");
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::create_directory(directory, ec));
	EXPECT_FALSE(platform::RemoveFile(directory, &error));
	EXPECT_TRUE(std::filesystem::exists(directory));
	const FWideString wideFile(FString::FromPath(file));
	ASSERT_TRUE(SetFileAttributesW(wideFile.CStr(), FILE_ATTRIBUTE_READONLY));
	EXPECT_FALSE(platform::RemoveFile(file, &error));
	SetFileAttributesW(wideFile.CStr(), FILE_ATTRIBUTE_NORMAL);
	EXPECT_TRUE(std::filesystem::exists(file));
	EXPECT_TRUE(platform::RemoveFile(file, &error)) << error.CStr();
}

// M8 XF5: RemoveFileIfSame deletes the file only while the name still holds the one the identity names - also while a reader
// that shares delete holds it - and keeps a file an atomic replace put there since; nothing there, or another file, is
// success. A holder that shares no delete refuses it with the reason.
TEST_F(FileSystemTest, RemoveFileIfSameDeletesOnlyTheFileItsIdentityNames)
{
	const std::filesystem::path file = File("Порівняти 比较.bin");
	ASSERT_TRUE(platform::WriteFileBytes(file, MakeBytes(1000u, 43u)));
	const platform::SFileIdentity first = platform::GetFileIdentity(file).value_or(platform::SFileIdentity {});
	ASSERT_TRUE(first.IsValid());
	FString error;

	// Replaced since: the new file stays, and the one the identity names is not there - success.
	ASSERT_TRUE(platform::WriteFileAtomic(file, MakeBytes(1000u, 44u)));
	const platform::SFileIdentity second = platform::GetFileIdentity(file).value_or(platform::SFileIdentity {});
	ASSERT_TRUE(second.IsValid() && second != first);
	EXPECT_TRUE(platform::RemoveFileIfSame(file, first, &error)) << error.CStr();
	EXPECT_EQ(platform::ReadFileBytes(file).value_or(std::vector<uint8>()), MakeBytes(1000u, 44u));

	// Still the same file: deleted, also beside a reader that shares delete; then nothing there is success.
	{
		platform::CBlockingFileReader reader;
		ASSERT_TRUE(reader.Open(file));
		EXPECT_TRUE(platform::RemoveFileIfSame(file, second, &error)) << error.CStr();
		EXPECT_FALSE(std::filesystem::exists(file));
	}
	EXPECT_TRUE(platform::RemoveFileIfSame(file, second, &error)) << error.CStr();
	EXPECT_TRUE(platform::RemoveFileIfSame(File("Немає") / "a.bin", second, &error)) << error.CStr();

	// A holder that shares no delete refuses it.
	ASSERT_TRUE(platform::WriteFileBytes(file, MakeBytes(100u, 45u)));
	const platform::SFileIdentity third = platform::GetFileIdentity(file).value_or(platform::SFileIdentity {});
	{
		const HANDLE holder = CreateFileW(
			file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		ASSERT_NE(holder, INVALID_HANDLE_VALUE);
		EXPECT_FALSE(platform::RemoveFileIfSame(file, third, &error));
		EXPECT_TRUE(error.Contains("(32)")) << error.CStr();
		CloseHandle(holder);
	}
	EXPECT_TRUE(std::filesystem::exists(file));
	EXPECT_TRUE(platform::RemoveFileIfSame(file, third, &error)) << error.CStr();
	EXPECT_FALSE(std::filesystem::exists(file));
}

// M8 XF5: ProbeOpenSharingReadOnly says whether a reader that shares only reading - DirectStorage's open - can open the file
// now: readers that share reading do not refuse it; write access, delete access (a rename's handle kept open) and a reader
// that shares nothing do (InUse), and so does a pending delete (Denied); no file is NotFound, a directory Other. The probe
// leaves the file as it was.
TEST_F(FileSystemTest, ProbeOpenSharingReadOnlyNamesWhatRefusesAReaderThatSharesOnlyReading)
{
	const std::filesystem::path file = File("Зонд 探测.bin");
	const std::vector<uint8> bytes = MakeBytes(2000u, 46u);
	ASSERT_TRUE(platform::WriteFileBytes(file, bytes));
	constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
	struct SHolder
	{
		const char* What;
		DWORD Access;
		DWORD Share;
		platform::EFileFailure Expected;
	};
	const SHolder holders[] = {
		{ "a reader sharing reading", GENERIC_READ, FILE_SHARE_READ, platform::EFileFailure::None },
		{ "a reader sharing everything", GENERIC_READ, ShareAll, platform::EFileFailure::None },
		{ "an attribute writer (a touch)", FILE_WRITE_ATTRIBUTES, ShareAll, platform::EFileFailure::None },
		{ "a writer sharing everything", GENERIC_WRITE, ShareAll, platform::EFileFailure::InUse },
		{ "a rename's handle", DELETE | SYNCHRONIZE, ShareAll, platform::EFileFailure::InUse },
		{ "a reader sharing nothing", GENERIC_READ, 0u, platform::EFileFailure::InUse },
	};
	EXPECT_EQ(platform::ProbeOpenSharingReadOnly(file), platform::EFileFailure::None);
	for (const SHolder& holder : holders)
	{
		SCOPED_TRACE(holder.What);
		const HANDLE handle = CreateFileW(
			file.c_str(), holder.Access, holder.Share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		ASSERT_NE(handle, INVALID_HANDLE_VALUE);
		EXPECT_EQ(platform::ProbeOpenSharingReadOnly(file), holder.Expected);
		CloseHandle(handle);
	}
	EXPECT_EQ(platform::ProbeOpenSharingReadOnly(file), platform::EFileFailure::None);
	EXPECT_EQ(platform::ReadFileBytes(file).value_or(std::vector<uint8>()), bytes);

	const HANDLE deleter =
		CreateFileW(file.c_str(), DELETE, ShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	ASSERT_NE(deleter, INVALID_HANDLE_VALUE);
	FILE_DISPOSITION_INFO_EX posix = {};
	posix.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;
	ASSERT_TRUE(SetFileInformationByHandle(deleter, FileDispositionInfoEx, &posix, sizeof(posix)));
	EXPECT_EQ(platform::ProbeOpenSharingReadOnly(file), platform::EFileFailure::Denied) << "a pending delete";
	CloseHandle(deleter);
	EXPECT_EQ(platform::ProbeOpenSharingReadOnly(file), platform::EFileFailure::NotFound);
	EXPECT_EQ(platform::ProbeOpenSharingReadOnly(File("Немає") / "a.bin"), platform::EFileFailure::NotFound);
	EXPECT_EQ(platform::ProbeOpenSharingReadOnly(Dir), platform::EFileFailure::Other);
}

// What the cook deletes its <Target>.tmp and <Target>.old with: a tree whose files the file layer wrote past MAX_PATH
// (std::filesystem::remove_all fails there), a read-only file and an empty directory in it, and a junction to a directory
// outside it, which goes as a link while its target stays. A file held open without FILE_SHARE_DELETE is refused: the
// error names it, everything else goes, and so do the directories not above it. Nothing there is success.
TEST_F(FileSystemTest, RemoveTreeDeletesATreePastMaxPathAndAJunctionInItAsALink)
{
	const std::filesystem::path tree = File("Дерево 树");
	const std::filesystem::path deep =
		tree / std::filesystem::path(std::wstring(200u, L'д')) / std::filesystem::path(std::wstring(40u, L'ш'));
	const std::filesystem::path deepFile = deep / FStringView("Далеко 远.bin").ToPath();
	ASSERT_GE(deep.native().size(), static_cast<size_t>(MAX_PATH)) << "the premise: past MAX_PATH";
	ASSERT_TRUE(platform::WriteFileBytes(deepFile, MakeBytes(300u, 51u)));
	ASSERT_TRUE(platform::WriteFileBytes(deep / "Другий.bin", MakeBytes(10u, 52u)));
	const std::filesystem::path readOnly = tree / FStringView("Лише читання.txt").ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(readOnly, AsBytes("read-only")));
	ASSERT_TRUE(SetFileAttributesW(readOnly.c_str(), FILE_ATTRIBUTE_READONLY));
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::create_directories(tree / FStringView("Порожня").ToPath(), ec));
	const std::filesystem::path target = File("Ціль 目标");
	ASSERT_TRUE(platform::WriteFileBytes(target / "Лишається.bin", AsBytes("stays")));
	const std::filesystem::path link = tree / FStringView("Посилання").ToPath();
	ASSERT_TRUE(test::discovery::MakeJunction(link, target));
	const std::filesystem::path held = tree / FStringView("Тримаю.bin").ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(held, AsBytes("held")));

	FString error;
	{
		const HANDLE holder = CreateFileW(
			held.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		ASSERT_NE(holder, INVALID_HANDLE_VALUE);
		EXPECT_FALSE(platform::RemoveTree(tree, &error));
		CloseHandle(holder);
	}
	EXPECT_TRUE(error.Contains("Тримаю.bin")) << error.CStr();
	EXPECT_TRUE(platform::Stat(held).has_value()) << "the held file stays";
	EXPECT_FALSE(platform::Stat(deepFile).has_value()) << "what lies past MAX_PATH went";
	EXPECT_FALSE(platform::Stat(deep.parent_path()).has_value())
		<< "and so did its directories, which hold nothing held";
	EXPECT_FALSE(platform::Stat(readOnly).has_value()) << "a read-only file goes too";
	EXPECT_FALSE(platform::Stat(link).has_value()) << "the junction went";
	EXPECT_EQ(platform::ReadFileText(target / "Лишається.bin").value_or("<unreadable>"), "stays")
		<< "but not what it pointed to";

	EXPECT_TRUE(platform::RemoveTree(tree, &error)) << error.CStr();
	EXPECT_FALSE(platform::Stat(tree).has_value());
	EXPECT_TRUE(platform::RemoveTree(tree, &error)) << error.CStr() << ": nothing there is nothing to do";
	EXPECT_TRUE(platform::RemoveTree(target / "Лишається.bin", &error)) << error.CStr() << ": a file alone";
	EXPECT_FALSE(platform::Stat(target / "Лишається.bin").has_value());
}

// What the derived-data cache's collector relies on: a touched file's write time is now - also while
// a reader holds it open - and nothing else about it changes.
TEST_F(FileSystemTest, TouchFileMovesTheWriteTimeToNowAndKeepsTheFile)
{
	const std::filesystem::path file = File("Торкнутися 触摸.bin");
	const std::vector<uint8> bytes = MakeBytes(5000u, 43u);
	ASSERT_TRUE(platform::WriteFileBytes(file, bytes));
	std::error_code ec;
	std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now() - 3h, ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	const std::optional<platform::SFileStat> before = platform::Stat(file);
	ASSERT_TRUE(before.has_value());

	platform::CBlockingFileReader reader;
	ASSERT_TRUE(reader.Open(file));
	FString error;
	ASSERT_TRUE(platform::TouchFile(file, &error)) << error.CStr();
	reader.Close();

	const std::optional<platform::SFileStat> after = platform::Stat(file);
	ASSERT_TRUE(after.has_value());
	const int64 now = std::filesystem::file_time_type::clock::now().time_since_epoch().count();
	constexpr int64 Minute = 60ll * 10'000'000ll;
	EXPECT_GT(after->LastWriteTime, before->LastWriteTime + 2ll * 60ll * Minute);
	EXPECT_LE(std::abs(now - after->LastWriteTime), Minute);
	EXPECT_EQ(after->Size, before->Size);
	EXPECT_EQ(after->Identity, before->Identity);
	EXPECT_EQ(after->CreationTime, before->CreationTime);
	EXPECT_EQ(platform::ReadFileBytes(file).value_or(std::vector<uint8>()), bytes);

	// No file, or a directory: nothing to touch.
	EXPECT_FALSE(platform::TouchFile(File("Немає"), &error));
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_FALSE(std::filesystem::exists(File("Немає")));
	EXPECT_FALSE(platform::TouchFile(Dir, &error));
}


// ---------------- Stable reads ----------------

TEST_F(FileSystemTest, StableReadDeliversEveryByteOfAnUnchangedFile)
{
	const std::filesystem::path file = File("Хеш 哈希.bin");
	const std::vector<uint8> bytes = MakeBytes(3u * 1024u * 1024u + 512u * 1024u, 5u);
	ASSERT_TRUE(platform::WriteFileBytes(file, bytes));

	std::vector<uint8> delivered;
	std::vector<size_t> chunks;
	const platform::EStableRead result = platform::ReadFileChunksStable(file, [&] (std::span<const uint8> Chunk)
	{
		delivered.insert(delivered.end(), Chunk.begin(), Chunk.end());
		chunks.push_back(Chunk.size());
	});
	EXPECT_EQ(result, platform::EStableRead::Stable);
	EXPECT_EQ(delivered, bytes);
	EXPECT_EQ(chunks, (std::vector<size_t> { 1048576u, 1048576u, 1048576u, 524288u }));

	// Smaller chunks on request.
	chunks.clear();
	EXPECT_EQ(
		platform::ReadFileChunksStable(
			file, [&] (std::span<const uint8> Chunk) { chunks.push_back(Chunk.size()); }, 1500000u),
		platform::EStableRead::Stable);
	EXPECT_EQ(chunks, (std::vector<size_t> { 1500000u, 1500000u, 670016u }));

	// An empty file is stable and delivers nothing.
	const std::filesystem::path empty = File("Порожній");
	ASSERT_TRUE(platform::WriteFileBytes(empty, {}));
	EXPECT_EQ(
		platform::ReadFileChunksStable(empty, [] (std::span<const uint8>) { ADD_FAILURE(); }),
		platform::EStableRead::Stable);

	EXPECT_EQ(
		platform::ReadFileChunksStable(File("Немає"), [] (std::span<const uint8>) {}), platform::EStableRead::Failed);
	EXPECT_EQ(platform::ReadFileChunksStable(Dir, [] (std::span<const uint8>) {}), platform::EStableRead::Failed);
}

// The rewrite-during-hash tests: another thread rewrites the file while the first chunk is being
// hashed, and the result must not be Stable - whatever was computed from the chunks is stale.
TEST_F(FileSystemTest, StableReadReportsAnInPlaceRewrite)
{
	const std::filesystem::path file = File("Перезапис.bin");
	const std::vector<uint8> bytes = MakeBytes(3u * 1024u * 1024u, 6u);
	ASSERT_TRUE(platform::WriteFileBytes(file, bytes));
	AgeFile(file);

	bool bRewritten = false;
	const platform::EStableRead result = platform::ReadFileChunksStable(file, [&] (std::span<const uint8>)
	{
		if (!bRewritten)
		{
			// Same size, other bytes, in place (same identity): only the write time tells.
			std::thread writer([&] { bRewritten = platform::WriteFileBytes(file, MakeBytes(bytes.size(), 7u)); });
			writer.join();
		}
	});
	ASSERT_TRUE(bRewritten);
	EXPECT_EQ(result, platform::EStableRead::Changed);
}

TEST_F(FileSystemTest, StableReadReportsAnAtomicReplace)
{
	const std::filesystem::path file = File("Заміна.bin");
	const std::vector<uint8> bytes = MakeBytes(3u * 1024u * 1024u, 8u);
	ASSERT_TRUE(platform::WriteFileBytes(file, bytes));

	bool bReplaced = false;
	std::vector<uint8> delivered;
	const platform::EStableRead result = platform::ReadFileChunksStable(file, [&] (std::span<const uint8> Chunk)
	{
		delivered.insert(delivered.end(), Chunk.begin(), Chunk.end());
		if (!bReplaced)
		{
			std::thread writer([&] { bReplaced = platform::WriteFileAtomic(file, MakeBytes(bytes.size(), 9u)); });
			writer.join();
		}
	});
	ASSERT_TRUE(bReplaced);
	EXPECT_EQ(result, platform::EStableRead::Changed);
	// The open reader kept reading the old file to its end: consistent, but no longer the file.
	EXPECT_EQ(delivered, bytes);
}

TEST_F(FileSystemTest, StableReadReportsATruncation)
{
	const std::filesystem::path file = File("Обрізаний.bin");
	ASSERT_TRUE(platform::WriteFileBytes(file, MakeBytes(3u * 1024u * 1024u, 10u)));

	bool bTruncated = false;
	const platform::EStableRead result = platform::ReadFileChunksStable(file, [&] (std::span<const uint8>)
	{
		if (!bTruncated)
		{
			std::thread writer([&] { bTruncated = platform::WriteFileBytes(file, MakeBytes(1000u, 11u)); });
			writer.join();
		}
	});
	ASSERT_TRUE(bTruncated);
	EXPECT_EQ(result, platform::EStableRead::Changed);
}

// A writer that holds the file without letting anyone read it (share mode 0, as some editors save)
// is in the middle of a save: the read is retried after the settle window (§5.4 backs off on a
// sharing violation), not reported as a failure.
TEST_F(FileSystemTest, StableReadRetriesAFileAWriterHoldsExclusively)
{
	const std::filesystem::path file = File("Зайнятий 占用.bin");
	ASSERT_TRUE(platform::WriteFileBytes(file, MakeBytes(1000u, 12u)));

	const HANDLE writer =
		CreateFileW(file.c_str(), GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(writer, INVALID_HANDLE_VALUE);
	const platform::EStableRead held = platform::ReadFileChunksStable(file, [] (std::span<const uint8>) {});
	CloseHandle(writer);
	EXPECT_EQ(held, platform::EStableRead::Changed);

	EXPECT_EQ(platform::ReadFileChunksStable(file, [] (std::span<const uint8>) {}), platform::EStableRead::Stable);
}

// The same for a writer that locks the bytes it is rewriting (LockFileEx): the read of a locked range
// fails for now, and the read is retried.
TEST_F(FileSystemTest, StableReadRetriesARangeAWriterLocked)
{
	const std::filesystem::path file = File("Замкнений діапазон.bin");
	ASSERT_TRUE(platform::WriteFileBytes(file, MakeBytes(100000u, 13u)));

	const HANDLE writer = CreateFileW(
		file.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(writer, INVALID_HANDLE_VALUE);
	OVERLAPPED range = {};
	range.Offset = 50000u;
	ASSERT_TRUE(LockFileEx(writer, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0u, 1000u, 0u, &range));
	const platform::EStableRead locked = platform::ReadFileChunksStable(file, [] (std::span<const uint8>) {}, 4096u);
	UnlockFileEx(writer, 0u, 1000u, 0u, &range);
	CloseHandle(writer);
	EXPECT_EQ(locked, platform::EStableRead::Changed);

	EXPECT_EQ(
		platform::ReadFileChunksStable(file, [] (std::span<const uint8>) {}, 4096u), platform::EStableRead::Stable);
}

// Many reads while a writer keeps replacing the file, pausing a random few milliseconds between
// versions so that some reads fall between two writes and others across one: every read called
// Stable must have delivered exactly one complete version - the hash a scan would store is never of
// a mix. The deterministic cases above cover Changed; this one needs some Stable reads to mean
// anything.
TEST_F(FileSystemTest, StableReadNeverCallsAMixedReadStable)
{
	const std::filesystem::path file = File("Гонка 竞争.bin");
	ASSERT_TRUE(platform::WriteFileAtomic(file, MakeAtomicVersion(1u)));

	const uint32 seed = std::random_device()();
	SCOPED_TRACE(::testing::Message() << "seed " << seed);
	std::atomic<bool> bStop = false;
	std::thread writer([&]
	{
		std::mt19937 random(seed);
		std::uniform_int_distribution<uint32> pauseMs(0u, 8u);
		for (uint32 version = 2u; !bStop.load(); ++version)
		{
			platform::WriteFileAtomic(file, MakeAtomicVersion(version));
			std::this_thread::sleep_for(std::chrono::milliseconds(pauseMs(random)));
		}
	});

	uint32 stable = 0u;
	uint32 changed = 0u;
	const auto deadline = std::chrono::steady_clock::now() + 400ms;
	while (std::chrono::steady_clock::now() < deadline)
	{
		std::vector<uint8> delivered;
		const platform::EStableRead result = platform::ReadFileChunksStable(
			file, [&] (std::span<const uint8> Chunk) { delivered.insert(delivered.end(), Chunk.begin(), Chunk.end()); },
			64u * 1024u);
		if (result == platform::EStableRead::Stable)
		{
			++stable;
			EXPECT_TRUE(ParseAtomicVersion(delivered).has_value()) << delivered.size() << " bytes";
		}
		else
		{
			EXPECT_EQ(result, platform::EStableRead::Changed);
			++changed;
		}
	}
	bStop = true;
	writer.join();
	EXPECT_GT(stable, 0u);
	RecordProperty("Stable", static_cast<int>(stable));
	RecordProperty("Changed", static_cast<int>(changed));
}


// ---------------- Recycle Bin ----------------

// The file is gone from its directory, MoveToTrash says it reached the Bin, and it is there. (What comes back out of it:
// Core-Test/Assets/Meta/OpUndoTest.cpp.) Then it deletes its two files from the Bin for good, so no run leaves anything in
// the user's Recycle Bin.
TEST_F(FileSystemTest, MoveToTrashRemovesTheFile)
{
	// A name no other item in the Bin has: the clean-up deletes nothing but what this test put there.
	std::random_device random;
	const FString stem = FString::Format("FRT Core-Test кошик {:08x}{:08x}", random(), random());
	const std::filesystem::path file = File(stem + " 🗑.txt");
	ASSERT_TRUE(platform::WriteFileBytes(file, AsBytes("в кошик")));
	FString error;
	EXPECT_TRUE(platform::MoveToTrash(file, &error)) << error.CStr();
	EXPECT_FALSE(std::filesystem::exists(file));

	error.Clear();
	EXPECT_FALSE(platform::MoveToTrash(File("Немає.txt"), &error));
	EXPECT_FALSE(error.IsEmpty());

	// From a thread in the multithreaded apartment, where IFileOperation cannot run itself.
	const std::filesystem::path other = File(stem + " MTA.txt");
	ASSERT_TRUE(platform::WriteFileBytes(other, AsBytes("в кошик")));
	bool bTrashed = false;
	std::thread mta([&]
	{
		const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		bTrashed = platform::MoveToTrash(other, &error);
		if (SUCCEEDED(init))
		{
			CoUninitialize();
		}
	});
	mta.join();
	EXPECT_TRUE(bTrashed) << error.CStr();
	EXPECT_FALSE(std::filesystem::exists(other));

	EXPECT_EQ(test::PurgeFromRecycleBin(stem, Dir), 2u) << "both files should be in the Recycle Bin";
	EXPECT_EQ(test::PurgeFromRecycleBin(stem, Dir), 0u) << "and gone from it after the clean-up";
}

// The limit is the shell's own: a file whose path is that long goes to the Bin, one unit more and it does not. Whoever asks
// first (assets::GetTrashProblem) never finds out by trying.
TEST_F(FileSystemTest, TheTrashTakesAPathUpToItsLimitAndNoLonger)
{
	const uint32 limit = platform::GetTrashPathLimit();
	std::random_device random;
	const FString stem = FString::Format("FRT Core-Test ліміт {:08x}{:08x} ", random(), random());
	const auto fileOfLength = [&] (size_t Length)
	{
		std::filesystem::path file = File(stem);
		const size_t length = file.native().size();
		file += FString::Repeat("x", static_cast<uint32>(Length - length)).ToPath();
		return file;
	};
	const std::filesystem::path longest = fileOfLength(limit);
	const std::filesystem::path tooLong = fileOfLength(limit + 1u);
	ASSERT_EQ(longest.native().size(), limit);
	ASSERT_TRUE(platform::WriteFileBytes(longest, AsBytes("1")));
	ASSERT_TRUE(platform::WriteFileBytes(tooLong, AsBytes("2")));
	// A drive that keeps a short name beside each long one (C: does by default) lets the shell take a longer path by it.
	wchar_t shortForm[MAX_PATH] = {};
	const DWORD shortLength = GetShortPathNameW(longest.c_str(), shortForm, MAX_PATH);
	ASSERT_NE(shortLength, 0u);
	const bool bHasShortNames = shortLength < limit;

	FString error;
	EXPECT_TRUE(platform::MoveToTrash(longest, &error)) << error.CStr();
	EXPECT_FALSE(platform::Stat(longest).has_value());
	const bool bTookTooLong = platform::MoveToTrash(tooLong, &error);
	EXPECT_TRUE(bHasShortNames || !bTookTooLong);
	EXPECT_EQ(platform::Stat(tooLong).has_value(), !bTookTooLong) << "what the Bin does not take stays where it is";
	EXPECT_EQ(test::PurgeFromRecycleBin(stem, Dir), bTookTooLong ? 2u : 1u) << "and what it takes is in it";
	EXPECT_TRUE(bTookTooLong || platform::RemoveFile(tooLong)) << "the fixture's clean-up takes no path that long";
}

TEST_F(FileSystemTest, TheTrashHasACapacityOnAFixedDriveAndNoneWithoutAVolume)
{
	const std::optional<uint64> capacity = platform::GetTrashCapacity(File("Немає/ще нема.txt"));
	ASSERT_TRUE(capacity.has_value()) << "the drive of %TEMP% has a Recycle Bin";
	EXPECT_GT(*capacity, 1u << 20u);

	const DWORD drives = GetLogicalDrives();
	for (char letter = 'Z'; letter > 'D'; --letter)
	{
		if ((drives & (1u << (letter - 'A'))) == 0u)
		{
			EXPECT_FALSE(platform::GetTrashCapacity(FString::Format("{}:/a.txt", letter).ToPath()).has_value());
			break;
		}
	}
}


// ---------------- CopyFileNew, folders, CanOpenForDelete ----------------


namespace
{
[[nodiscard]] hash::SContentHash HashOf (std::span<const uint8> Bytes)
{
	return hash::HashContent(Bytes);
}

[[nodiscard]] size_t CountEntries (const std::filesystem::path& Folder)
{
	size_t count = 0u;
	EXPECT_TRUE(platform::EnumerateDirectory(Folder, [&count] (const platform::SDirectoryEntry&)
	{
		++count;
		return true;
	}));
	return count;
}
}


TEST_F(FileSystemTest, CopyFileNewTakesItsPlaceWholeOrNotAtAll)
{
	std::vector<uint8> bytes(5u * 1024u * 1024u + 7u);   // more than the copy holds at once
	for (size_t i = 0u; i < bytes.size(); ++i)
	{
		bytes[i] = static_cast<uint8>(i * 2654435761u >> 24u);
	}
	const std::filesystem::path from = File("Звідки 来自.bin");
	const std::filesystem::path to = File("Куди 去往.bin");
	const std::filesystem::path temp = File(".копія.tmp");
	ASSERT_TRUE(platform::WriteFileBytes(from, bytes));
	ASSERT_TRUE(platform::WriteFileBytes(temp, AsBytes("half of an earlier try")));
	FString error;
	EXPECT_EQ(platform::CopyFileNew(from, to, temp, HashOf(bytes), nullptr, &error), platform::CopyFileResult_E::Copied)
		<< error.CStr();
	EXPECT_EQ(platform::ReadFileBytes(to), bytes);
	EXPECT_EQ(CountEntries(Dir), 2u) << "no temporary file is left";

	// Nothing lands on a file that is there, and nothing of a source that is not what was asked for lands at all.
	ASSERT_TRUE(platform::WriteFileBytes(to, AsBytes("somebody's")));
	EXPECT_EQ(
		platform::CopyFileNew(from, to, temp, HashOf(bytes), nullptr, &error),
		platform::CopyFileResult_E::TargetChanged);
	EXPECT_EQ(platform::ReadFileText(to), "somebody's");
	const std::filesystem::path other = File("Інше.bin");
	EXPECT_EQ(
		platform::CopyFileNew(from, other, temp, HashOf(AsBytes("not these")), nullptr, &error),
		platform::CopyFileResult_E::SourceChanged);
	EXPECT_EQ(
		platform::CopyFileNew(File("Немає.bin"), other, temp, HashOf(bytes), nullptr, &error),
		platform::CopyFileResult_E::SourceChanged);
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_EQ(CountEntries(Dir), 2u);

	// A replace, only of the file that was looked at.
	const std::optional<platform::SFileStat> seen = platform::Stat(to);
	ASSERT_TRUE(seen.has_value());
	ASSERT_TRUE(platform::WriteFileAtomic(to, FStringView("saved since"), false));
	EXPECT_EQ(
		platform::CopyFileNew(from, to, temp, HashOf(bytes), &*seen, &error),
		platform::CopyFileResult_E::TargetChanged);
	EXPECT_EQ(platform::ReadFileText(to), "saved since");
	const std::optional<platform::SFileStat> now = platform::Stat(to);
	ASSERT_TRUE(now.has_value());
	EXPECT_EQ(platform::CopyFileNew(from, to, temp, HashOf(bytes), &*now, &error), platform::CopyFileResult_E::Copied)
		<< error.CStr();
	EXPECT_EQ(platform::ReadFileBytes(to), bytes);
	EXPECT_EQ(CountEntries(Dir), 2u);
}

// A copy waits for a program that holds the file it is to replace, and looks at that file again before each try: what was
// saved in the meantime is not what was to be replaced.
TEST_F(FileSystemTest, CopyFileNewReplacesNothingThatWasSavedWhileItWaited)
{
	const std::filesystem::path from = File("Нове.bin");
	const std::filesystem::path to = File("Утримуване.bin");
	const std::filesystem::path temp = File(".копія.tmp");
	ASSERT_TRUE(platform::WriteFileBytes(from, AsBytes("new")));
	ASSERT_TRUE(platform::WriteFileBytes(to, AsBytes("old")));
	const std::optional<platform::SFileStat> seen = platform::Stat(to);
	ASSERT_TRUE(seen.has_value());
	const HANDLE holder = CreateFileW(
		to.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);
	std::thread saves([holder]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		DWORD written = 0u;
		(void)WriteFile(holder, "saved since", 11u, &written, nullptr);
		CloseHandle(holder);
	});
	FString error;
	const platform::CopyFileResult_E result =
		platform::CopyFileNew(from, to, temp, HashOf(AsBytes("new")), &*seen, &error);
	saves.join();
	EXPECT_EQ(result, platform::CopyFileResult_E::TargetChanged) << error.CStr();
	EXPECT_EQ(platform::ReadFileText(to), "saved since");
	EXPECT_EQ(CountEntries(Dir), 2u) << "no temporary file is left";
}

// While a reader keeps the file from being replaced, another program can save it, in one of the pauses between the tries.
TEST_F(FileSystemTest, CopyFileNewLetsOthersSaveWhileItWaits)
{
	const std::filesystem::path from = File("Нове.bin");
	const std::filesystem::path to = File("Читане.bin");
	ASSERT_TRUE(platform::WriteFileBytes(from, AsBytes("new")));
	ASSERT_TRUE(platform::WriteFileBytes(to, AsBytes("old")));
	const std::optional<platform::SFileStat> seen = platform::Stat(to);
	ASSERT_TRUE(seen.has_value());
	const HANDLE reader = CreateFileW(
		to.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
		nullptr);
	ASSERT_NE(reader, INVALID_HANDLE_VALUE);
	bool bSaved = false;
	std::thread saves([&]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		for (uint32 attempt = 0u; attempt < 40u && !bSaved; ++attempt)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
			const HANDLE writer = CreateFileW(
				to.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL, nullptr);
			if (writer != INVALID_HANDLE_VALUE)
			{
				DWORD written = 0u;
				bSaved = WriteFile(writer, "saved since", 11u, &written, nullptr) != FALSE;
				CloseHandle(writer);
			}
		}
		CloseHandle(reader);
	});
	FString error;
	const platform::CopyFileResult_E result =
		platform::CopyFileNew(from, to, File(".копія.tmp"), HashOf(AsBytes("new")), &*seen, &error);
	saves.join();
	EXPECT_TRUE(bSaved);
	EXPECT_EQ(result, platform::CopyFileResult_E::TargetChanged) << error.CStr();
	EXPECT_EQ(platform::ReadFileText(to), "saved since");
}

// What was looked at before is written over, and nothing else: not what was saved since, nor the place of a file that went.
TEST_F(FileSystemTest, WriteFileIfUnchangedReplacesOnlyTheFileThatWasLookedAt)
{
	const std::filesystem::path path = File("Спільне 共享.yml");
	ASSERT_TRUE(platform::WriteFileBytes(path, AsBytes("old")));
	const std::optional<platform::SFileStat> seen = platform::Stat(path);
	ASSERT_TRUE(seen.has_value());
	FString error;
	bool bChanged = true;
	EXPECT_TRUE(platform::WriteFileIfUnchanged(path, AsBytes("first"), *seen, &error, &bChanged)) << error.CStr();
	EXPECT_FALSE(bChanged);
	EXPECT_EQ(platform::ReadFileText(path), "first");

	EXPECT_FALSE(platform::WriteFileIfUnchanged(path, AsBytes("second"), *seen, &error, &bChanged));
	EXPECT_TRUE(bChanged) << "it is another file since the first write";
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_EQ(platform::ReadFileText(path), "first");

	const std::optional<platform::SFileStat> now = platform::Stat(path);
	ASSERT_TRUE(now.has_value());
	ASSERT_TRUE(platform::RemoveFile(path));
	bChanged = false;
	EXPECT_FALSE(platform::WriteFileIfUnchanged(path, AsBytes("third"), *now, &error, &bChanged));
	EXPECT_TRUE(bChanged) << "it is gone";
	EXPECT_EQ(CountEntries(Dir), 0u) << "no temporary file is left";
}

TEST_F(FileSystemTest, WriteFileIfUnchangedKeepsWhatWasSavedWhileItWaited)
{
	for (const bool bSaves : { true, false })
	{
		SCOPED_TRACE(bSaves ? "the holder saves" : "he only reads");
		const std::filesystem::path path = File("Утримуване.yml");
		ASSERT_TRUE(platform::WriteFileBytes(path, AsBytes("old")));
		const std::optional<platform::SFileStat> seen = platform::Stat(path);
		ASSERT_TRUE(seen.has_value());
		const HANDLE holder = CreateFileW(
			path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		ASSERT_NE(holder, INVALID_HANDLE_VALUE);
		std::thread saves([holder, bSaves]
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			DWORD written = 0u;
			if (bSaves)
			{
				(void)WriteFile(holder, "saved since", 11u, &written, nullptr);
			}
			CloseHandle(holder);
		});
		FString error;
		bool bChanged = !bSaves;
		const bool bWritten = platform::WriteFileIfUnchanged(path, AsBytes("new"), *seen, &error, &bChanged);
		saves.join();
		EXPECT_EQ(bWritten, !bSaves) << error.CStr();
		EXPECT_EQ(bChanged, bSaves);
		EXPECT_EQ(platform::ReadFileText(path), bSaves ? "saved since" : "new");
		EXPECT_EQ(CountEntries(Dir), 1u) << "no temporary file is left";
	}
}

// A virus scanner may hold what an earlier try has just written.
TEST_F(FileSystemTest, CopyFileNewWaitsForAHolderOfItsTemporaryFile)
{
	const std::filesystem::path from = File("Нове.bin");
	const std::filesystem::path to = File("Копія.bin");
	const std::filesystem::path temp = File(".копія.tmp");
	ASSERT_TRUE(platform::WriteFileBytes(from, AsBytes("new")));
	ASSERT_TRUE(platform::WriteFileBytes(temp, AsBytes("half of an earlier try")));
	const HANDLE scanner = CreateFileW(
		temp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(scanner, INVALID_HANDLE_VALUE);
	std::thread release([scanner]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(150));
		CloseHandle(scanner);
	});
	FString error;
	EXPECT_EQ(
		platform::CopyFileNew(from, to, temp, HashOf(AsBytes("new")), nullptr, &error),
		platform::CopyFileResult_E::Copied)
		<< error.CStr();
	release.join();
	EXPECT_EQ(platform::ReadFileText(to), "new");
	EXPECT_EQ(CountEntries(Dir), 2u);
}

// The source goes while the copy waits for a holder of its place: nobody has the bytes then but the temporary file.
TEST_F(FileSystemTest, CopyFileNewLeavesTheOnlyCopyInItsTemporaryFile)
{
	const std::filesystem::path from = File("Останнє.bin");
	const std::filesystem::path to = File("Утримуване.bin");
	const std::filesystem::path temp = File(".копія.tmp");
	for (const bool bGoes : { false, true })
	{
		SCOPED_TRACE(bGoes);
		ASSERT_TRUE(platform::WriteFileBytes(from, AsBytes("new")));
		ASSERT_TRUE(platform::WriteFileBytes(to, AsBytes("old")));
		const std::optional<platform::SFileStat> seen = platform::Stat(to);
		ASSERT_TRUE(seen.has_value());
		const HANDLE holder = CreateFileW(
			to.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
			nullptr);
		ASSERT_NE(holder, INVALID_HANDLE_VALUE);
		std::atomic<bool> bDone = false;
		std::thread takes([&]
		{
			while (!bDone && platform::ReadFileText(temp) != "new")
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			if (bGoes)
			{
				(void)platform::RemoveFile(from);
			}
		});
		FString error;
		const platform::CopyFileResult_E result =
			platform::CopyFileNew(from, to, temp, HashOf(AsBytes("new")), &*seen, &error);
		bDone = true;
		takes.join();
		CloseHandle(holder);
		EXPECT_EQ(result, platform::CopyFileResult_E::Failed) << error.CStr();
		EXPECT_EQ(platform::ReadFileText(to), "old");
		EXPECT_EQ(platform::ReadFileText(temp), bGoes ? std::optional<FString>("new") : std::nullopt);
	}
}

TEST_F(FileSystemTest, OnlyAnEmptyFolderIsRemovedAndNeverALink)
{
	const std::filesystem::path folder = File("Тека") / FStringView("Всередині").ToPath();
	FString error;
	ASSERT_TRUE(platform::MakeFolder(folder, &error)) << error.CStr();
	EXPECT_TRUE(platform::MakeFolder(folder, &error)) << "it is there already";
	EXPECT_FALSE(platform::RemoveEmptyFolder(folder.parent_path(), &error));
	EXPECT_TRUE(error.IsEmpty()) << "a folder that holds something is no failure: " << error.CStr();
	EXPECT_TRUE(platform::RemoveEmptyFolder(folder, &error));
	EXPECT_FALSE(platform::Stat(folder).has_value());
	EXPECT_TRUE(platform::RemoveEmptyFolder(folder, &error)) << "it is gone already";

	const std::filesystem::path file = File("Файл");
	ASSERT_TRUE(platform::WriteFileBytes(file, AsBytes("x")));
	EXPECT_FALSE(platform::MakeFolder(file, &error));
	EXPECT_FALSE(error.IsEmpty());

	const std::filesystem::path link = File("Посилання");
	ASSERT_TRUE(test::discovery::MakeJunction(link, folder.parent_path()));
	EXPECT_FALSE(platform::RemoveEmptyFolder(link, &error)) << "the folder behind it is empty";
	EXPECT_TRUE(platform::Stat(link).has_value());
	EXPECT_TRUE(platform::Stat(folder.parent_path()).has_value());
}

TEST_F(FileSystemTest, CanOpenForDeleteWaitsForAHolderAndNamesOneThatStays)
{
	const std::filesystem::path file = File("Зайнятий.txt");
	ASSERT_TRUE(platform::WriteFileBytes(file, AsBytes("x")));
	FString error;
	EXPECT_TRUE(platform::CanOpenForDelete(file, &error)) << error.CStr();
	platform::EFileFailure failure = platform::EFileFailure::None;
	EXPECT_FALSE(platform::CanOpenForDelete(File("Немає.txt"), &error, &failure));
	EXPECT_EQ(failure, platform::EFileFailure::Other) << "nobody holds what is not there";

	HANDLE held = CreateFileW(
		file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0u, nullptr);
	ASSERT_NE(held, INVALID_HANDLE_VALUE);
	error.Clear();
	EXPECT_FALSE(platform::CanOpenForDelete(file, &error, &failure));
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_EQ(failure, platform::EFileFailure::InUse);
	std::thread release([held]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(150));
		CloseHandle(held);
	});
	EXPECT_TRUE(platform::CanOpenForDelete(file, &error)) << "a scanner lets go within a second: " << error.CStr();
	release.join();
	EXPECT_EQ(platform::ReadFileText(file), "x") << "asking changes nothing";
}


// ---------------- MoveFileNoReplace, MoveFolderNoReplace ----------------

TEST_F(FileSystemTest, MoveFileNoReplaceMovesAFileAndKeepsItsIdentity)
{
	const std::filesystem::path from = File("Звідки 来自.txt");
	const std::filesystem::path to = File("Куди 去往.txt");
	ASSERT_TRUE(platform::WriteFileBytes(from, AsBytes("вміст")));
	const std::optional<platform::SFileIdentity> identity = platform::GetFileIdentity(from);

	FString error;
	EXPECT_TRUE(platform::MoveFileNoReplace(from, to, &error)) << error.CStr();
	EXPECT_FALSE(std::filesystem::exists(from));
	EXPECT_EQ(platform::GetFileIdentity(to), identity);
	EXPECT_EQ(platform::ReadFileText(to).value_or(FString()), "вміст");
}

// A scanner reads a file just written, and refuses the write access a flush needs, not the delete access a rename does.
TEST_F(FileSystemTest, MoveFileNoReplaceWaitsForAHolderToFlush)
{
	const test::CLogCapture capture;
	const std::filesystem::path from = File("Тримають.txt");
	const std::filesystem::path to = File("Відпустили.txt");
	ASSERT_TRUE(platform::WriteFileBytes(from, AsBytes("вміст")));
	const HANDLE holder = CreateFileW(
		from.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
		nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);

	std::atomic<bool> bReleased = false;
	std::thread release([&]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		bReleased = true;
		CloseHandle(holder);
	});
	FString error;
	const bool bMoved = platform::MoveFileNoReplace(from, to, &error);
	const bool bReleasedOnReturn = bReleased;
	release.join();

	EXPECT_TRUE(bMoved) << error.CStr();
	EXPECT_TRUE(bReleasedOnReturn) << "it returned without the flush it promises";
	EXPECT_TRUE(capture.GetEntries().empty());
}

// False would say that nothing moved, and a batch would then leave this file where it is while it undoes the others.
// Windows moves no folder while a file in it is open, even by a reader that shares everything, as a scanner has each file just written.
TEST_F(FileSystemTest, MoveFolderNoReplaceWaitsForAFileInItToBeLetGo)
{
	const std::filesystem::path from = File("Тека 文件夹");
	const std::filesystem::path to = File("Перенесена 移动");
	std::error_code ec;
	std::filesystem::create_directories(from / "Inner", ec);
	const std::filesystem::path inside = from / "Inner" / FStringView("Щойно записаний.txt").ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(inside, AsBytes("вміст")));
	const HANDLE holder = CreateFileW(
		inside.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);

	std::atomic<bool> bReleased = false;
	std::thread release([&]
	{
		std::this_thread::sleep_for(1200ms);   // longer than a file's move waits
		bReleased = true;
		CloseHandle(holder);
	});
	FString error;
	const bool bMoved = platform::MoveFolderNoReplace(from, to, &error);
	const bool bReleasedOnReturn = bReleased;
	release.join();

	EXPECT_TRUE(bMoved) << error.CStr();
	EXPECT_TRUE(bReleasedOnReturn) << "the premise: an open file in a folder keeps it where it is";
	EXPECT_FALSE(std::filesystem::exists(from));
	EXPECT_EQ(
		platform::ReadFileText(to / "Inner" / FStringView("Щойно записаний.txt").ToPath()).value_or(FString()),
		"вміст");
}

TEST_F(FileSystemTest, MoveFolderNoReplaceNeverReplacesAndDoesNotWaitForWhatWillNotChange)
{
	const std::filesystem::path from = File("Нова тека");
	const std::filesystem::path to = File("Зайнята тека");
	std::error_code ec;
	std::filesystem::create_directories(from, ec);
	std::filesystem::create_directories(to, ec);   // empty, so nothing but its being there refuses the move
	ASSERT_TRUE(platform::WriteFileBytes(from / "New.txt", AsBytes("new")));

	const auto start = std::chrono::steady_clock::now();
	FString error;
	EXPECT_FALSE(platform::MoveFolderNoReplace(from, to, &error));
	EXPECT_TRUE(error.Contains("Зайнята тека")) << error.CStr();
	FString missing;
	EXPECT_FALSE(platform::MoveFolderNoReplace(File("Немає теки"), File("Куди тека"), &missing));
	EXPECT_TRUE(missing.Contains("Немає теки")) << missing.CStr();
	EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
	EXPECT_TRUE(std::filesystem::exists(from / "New.txt"));
	EXPECT_TRUE(std::filesystem::is_empty(to));
}

TEST_F(FileSystemTest, MoveFileNoReplaceThatCannotFlushHasStillMovedAndSaysSo)
{
	const test::CLogCapture capture;
	const std::filesystem::path from = File("Не відпускають.txt");
	const std::filesystem::path to = File("Перейшов.txt");
	ASSERT_TRUE(platform::WriteFileBytes(from, AsBytes("вміст")));
	const HANDLE holder = CreateFileW(
		from.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
		nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);

	FString error;
	const bool bMoved = platform::MoveFileNoReplace(from, to, &error);
	CloseHandle(holder);

	EXPECT_TRUE(bMoved) << error.CStr();
	EXPECT_FALSE(std::filesystem::exists(from));
	EXPECT_EQ(platform::ReadFileText(to).value_or(FString()), "вміст");
	ASSERT_EQ(capture.GetEntries().size(), 1u);
	EXPECT_EQ(capture.GetEntries()[0].Level, log::ELevel::Warning);
	EXPECT_TRUE(capture.GetEntries()[0].Text.Contains("Перейшов.txt")) << capture.GetEntries()[0].Text.CStr();
}

TEST_F(FileSystemTest, MoveFileNoReplaceNeverDestroysWhatItWouldLandOn)
{
	const std::filesystem::path from = File("Перший.txt");
	const std::filesystem::path to = File("Другий.txt");
	ASSERT_TRUE(platform::WriteFileBytes(from, AsBytes("перший")));
	ASSERT_TRUE(platform::WriteFileBytes(to, AsBytes("другий")));

	FString error;
	EXPECT_FALSE(platform::MoveFileNoReplace(from, to, &error));
	EXPECT_TRUE(error.Contains("Другий.txt")) << error.CStr();
	EXPECT_EQ(platform::ReadFileText(from).value_or(FString()), "перший");
	EXPECT_EQ(platform::ReadFileText(to).value_or(FString()), "другий");

	error.Clear();
	EXPECT_FALSE(platform::MoveFileNoReplace(File("Немає.txt"), File("Куди.txt"), &error));
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_FALSE(std::filesystem::exists(File("Куди.txt")));
}

TEST_F(FileSystemTest, MoveFileNoReplaceRenamesACaseOnlySpelling)
{
	const std::filesystem::path from = File("текстура.PNG");
	const std::filesystem::path to = File("Текстура.png");
	ASSERT_TRUE(platform::WriteFileBytes(from, AsBytes("x")));
	const std::optional<platform::SFileIdentity> identity = platform::GetFileIdentity(from);

	FString error;
	EXPECT_TRUE(platform::MoveFileNoReplace(from, to, &error)) << error.CStr();
	EXPECT_EQ(platform::GetFileIdentity(to), identity);
	std::vector<std::filesystem::path> names;
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(Dir))
	{
		names.push_back(entry.path().filename());
	}
	ASSERT_EQ(names.size(), 1u);
	EXPECT_EQ(names[0], to.filename());

	// The same spelling is nothing to do, not a collision.
	EXPECT_TRUE(platform::MoveFileNoReplace(to, to, &error)) << error.CStr();
	EXPECT_TRUE(std::filesystem::exists(to));
}

TEST_F(FileSystemTest, MoveFileNoReplaceMovesAReadOnlyFile)
{
	const std::filesystem::path from = File("Лише читання.txt");
	const std::filesystem::path to = File("Перейменований.txt");
	ASSERT_TRUE(platform::WriteFileBytes(from, AsBytes("x")));
	std::filesystem::permissions(
		from,
		std::filesystem::perms::owner_write | std::filesystem::perms::group_write
			| std::filesystem::perms::others_write,
		std::filesystem::perm_options::remove);

	FString error;
	EXPECT_TRUE(platform::MoveFileNoReplace(from, to, &error)) << error.CStr();
	EXPECT_TRUE(platform::Stat(to)->bReadOnly);
	std::filesystem::permissions(to, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
}

// The asset writer's creates: a meta that is there by the time the bytes would go in is kept, and nothing is left behind.
TEST_F(FileSystemTest, WriteFileNewCreatesAFileAndNeverReplacesOne)
{
	const std::filesystem::path path = File("Новий 新.meta");
	FString error;
	bool bExists = true;
	EXPECT_TRUE(platform::WriteFileNew(path, AsBytes("перший"), &error, &bExists)) << error.CStr();
	EXPECT_FALSE(bExists);
	EXPECT_EQ(platform::ReadFileText(path).value_or(FString()), "перший");

	EXPECT_FALSE(platform::WriteFileNew(path, AsBytes("другий"), &error, &bExists));
	EXPECT_TRUE(bExists);
	EXPECT_EQ(platform::ReadFileText(path).value_or(FString()), "перший");
	EXPECT_FALSE(platform::WriteFileNew(File("Немає/x.meta"), AsBytes("x"), &error, &bExists)) << "no folder is made";
	EXPECT_FALSE(bExists);
	EXPECT_FALSE(std::filesystem::exists(File("Немає")));
	size_t count = 0u;
	for ([[maybe_unused]] const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(Dir))
	{
		++count;
	}
	EXPECT_EQ(count, 1u) << "no temporary file is left";
}


// ---------------- Volumes ----------------

TEST_F(FileSystemTest, VolumeInfoOfTheTempDirectory)
{
	FString error;
	const std::optional<platform::SVolumeInfo> volume = platform::QueryVolumeInfo(Dir, &error);
	ASSERT_TRUE(volume.has_value()) << error.CStr();
	EXPECT_FALSE(volume->FileSystemName.IsEmpty());
	EXPECT_GT(volume->MaxComponentLength, 0u);
	EXPECT_FALSE(volume->bRemote);
	EXPECT_FALSE(volume->bReadOnly);
	EXPECT_FALSE(volume->bDirectoryCaseSensitive);   // a fresh directory never is
	EXPECT_TRUE(volume->bCasePreserving);
	if (volume->FileSystemName == "NTFS")
	{
		// NTFS can hold names that differ only in case, but lookups here do not tell them apart.
		EXPECT_TRUE(volume->bVolumeCaseSensitive);
	}
	// Whatever the kernel's obcaseinsensitive says: FRT's opens fold case outside case-sensitive
	// directories either way.
	EXPECT_FALSE(volume->bCaseSensitive);

	// A file: the facts of its directory.
	const std::filesystem::path file = File("Том.txt");
	ASSERT_TRUE(platform::WriteFileBytes(file, AsBytes("x")));
	const std::optional<platform::SVolumeInfo> ofFile = platform::QueryVolumeInfo(file);
	ASSERT_TRUE(ofFile.has_value());
	EXPECT_EQ(ofFile->FileSystemName, volume->FileSystemName);
	EXPECT_EQ(ofFile->bCaseSensitive, volume->bCaseSensitive);

	error.Clear();
	EXPECT_FALSE(platform::QueryVolumeInfo(File("Немає"), &error).has_value());
	EXPECT_FALSE(error.IsEmpty());
}

// The per-directory attribute of "fsutil file setCaseSensitiveInfo": set on an empty directory, it
// makes names that differ only in case two files there. Setting it needs NTFS and, on some Windows
// versions, the WSL feature: skipped where it cannot be set.
TEST_F(FileSystemTest, VolumeInfoSeesACaseSensitiveDirectory)
{
	const std::filesystem::path directory = File("Чутлива до регістру");
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::create_directory(directory, ec));

	const HANDLE handle = CreateFileW(
		directory.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	ASSERT_NE(handle, INVALID_HANDLE_VALUE);
	FILE_CASE_SENSITIVE_INFO caseInfo = {};
	caseInfo.Flags = FILE_CS_FLAG_CASE_SENSITIVE_DIR;
	const bool bSet = SetFileInformationByHandle(handle, FileCaseSensitiveInfo, &caseInfo, sizeof(caseInfo)) != 0;
	const DWORD setError = GetLastError();
	CloseHandle(handle);
	if (!bSet)
	{
		GTEST_SKIP() << "cannot make a directory case-sensitive here: "
			<< platform::GetSystemErrorMessage(setError).CStr();
	}

	const std::optional<platform::SVolumeInfo> volume = platform::QueryVolumeInfo(directory);
	ASSERT_TRUE(volume.has_value());
	EXPECT_TRUE(volume->bDirectoryCaseSensitive);
	EXPECT_TRUE(volume->bCaseSensitive);

	// And it is so: two files.
	const std::filesystem::path upper = directory / FStringView("Ім'я.txt").ToPath();
	const std::filesystem::path lower = directory / FStringView("ім'я.txt").ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(upper, AsBytes("upper")));
	ASSERT_TRUE(platform::WriteFileBytes(lower, AsBytes("lower")));
	EXPECT_EQ(ListNames(directory).size(), 2u);
	EXPECT_NE(platform::GetFileIdentity(upper), platform::GetFileIdentity(lower));

	// Its parent is not.
	const std::optional<platform::SVolumeInfo> parent = platform::QueryVolumeInfo(Dir);
	ASSERT_TRUE(parent.has_value());
	EXPECT_FALSE(parent->bDirectoryCaseSensitive);
}
