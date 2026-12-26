// platform::CBlockingIoBackend (Platform/BlockingIoBackend.h, M6 decisions 13, 14, 16): every read of a batch lands
// exactly the bytes of its range in its own destination, at any 64-bit offset, through files opened in any directory;
// the sink hears every group exactly once, on the calling thread, before Issue returns; a GPU destination, a memory
// source, GDeflate, a codec-less raw size, an unknown handle and a short read each fail their own group alone and leave
// its destinations as they were, and the reads the backend will never do - a GPU destination (tools and the cooker never
// write GPU memory), a memory source, GDeflate, a codec-less raw size, a missing destination - say so with bRefused (M8
// decision 17), which an unknown handle and a short read do not; a batch of GPU writes, texture and (M9a) buffer writes
// alike, is refused group by group; and
// handles never mix up files - 16 threads opening, reading and closing 200 files at once each read only their own file
// through their own handle until they close it; and an open another handle refuses for now (a holder that shares no
// reading, a pending delete) is tried again for IoOpenRetryBudgetMs, where a missing file and a directory fail at once
// (M8 XF5).
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <random>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "Assets/BenchmarkBudget.h"
#include "Containers/String.h"
#include "Log/LogCapture.h"
#include "Platform/BlockingIoBackend.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

#include <Windows.h>

using namespace frt;
using platform::CBlockingIoBackend;
using platform::HIoBatch;
using platform::HIoFile;
using platform::SIoGroupStatus;
using platform::SIoRead;


namespace
{
// Byte Offset of the file Seed: differs from file to file and offset to offset, so a read of the wrong file or place shows.
uint8 FileByte (uint64 Seed, uint64 Offset)
{
	uint64 value = (Seed * 0x9E3779B97F4A7C15ull) ^ (Offset * 0xBF58476D1CE4E5B9ull);
	value ^= value >> 29u;
	return static_cast<uint8>(value ^ (value >> 13u));
}

std::vector<uint8> FileBytes (uint64 Seed, size_t Size)
{
	std::vector<uint8> bytes(Size);
	for (size_t i = 0u; i < Size; ++i)
	{
		bytes[i] = FileByte(Seed, i);
	}
	return bytes;
}

// Records every report and the thread that made it, as the dispatcher's sink would post it.
class CRecordingSink final : public platform::IIoCompletionSink
{
public:
	struct SReport
	{
		uint64 Batch = 0u;
		SIoGroupStatus Status;
		std::thread::id Thread;
	};

	void OnGroupsComplete (HIoBatch Batch, std::span<const SIoGroupStatus> Groups) override
	{
		const std::lock_guard lock(Mutex);
		++Calls;
		for (const SIoGroupStatus& status : Groups)
		{
			Reports.push_back(SReport { Batch.Value, status, std::this_thread::get_id() });
		}
	}

	std::mutex Mutex;
	std::vector<SReport> Reports;
	uint32 Calls = 0u;
};

SIoRead MakeRead (HIoFile File, uint64 Offset, std::span<uint8> Destination)
{
	SIoRead read;
	read.File = File;
	read.Offset = Offset;
	read.Size = static_cast<uint32>(Destination.size());
	read.RawSize = read.Size;
	read.Memory = Destination.data();
	return read;
}

class BlockingIoBackendTest : public ::testing::Test
{
protected:
	void SetUp () override
	{
		Dir = std::filesystem::temp_directory_path() / FString::Format("FRT Блокування 阻塞 😀 {}", GetCurrentProcessId()).ToPath()
			/ FStringView(::testing::UnitTest::GetInstance()->current_test_info()->name()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	}

	void TearDown () override
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::remove(Dir.parent_path(), ec);
	}

	// Writes the file of Seed with Size bytes and returns its UTF-8 path, as the dispatcher passes it to OpenFile.
	FString WriteTestFile (FStringView Name, uint64 Seed, size_t Size)
	{
		const std::filesystem::path path = Dir / Name.ToPath();
		EXPECT_TRUE(platform::WriteFileBytes(path, FileBytes(Seed, Size)));
		return FString::FromPath(path);
	}

	std::filesystem::path Dir;
};
}


TEST_F(BlockingIoBackendTest, ABatchReadsEveryRangeIntoItsOwnDestinationInANonAsciiDirectory)
{
	const FString first = WriteTestFile("Перший 第一.bin", 11u, 20000u);
	const FString second = WriteTestFile("Другий 第二 😀.bin", 22u, 5000u);
	CBlockingIoBackend backend;
	EXPECT_EQ(backend.GetName(), FStringView("Blocking"));

	FString error;
	const HIoFile a = backend.OpenFile(first, &error);
	ASSERT_TRUE(a.IsValid()) << error.CStr();
	const HIoFile b = backend.OpenFile(second, &error);
	ASSERT_TRUE(b.IsValid()) << error.CStr();
	EXPECT_NE(a, b);

	// Three groups: two ranges of the first file and one of the second; the second alone; a range that ends at the end.
	std::vector<uint8> d0(100u), d1(4096u), d2(1000u), d3(5000u), d4(1u), d5(7u);
	const SIoRead reads[] = {
		MakeRead(a, 0u, d0), MakeRead(a, 12345u, d1), MakeRead(b, 17u, d2),
		MakeRead(b, 0u, d3),
		MakeRead(a, 19999u, d4), MakeRead(a, 19993u, d5),
	};
	const uint32 groupEnds[] = { 3u, 4u, 6u };
	CRecordingSink sink;
	const HIoBatch batch = backend.Issue(reads, groupEnds, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(batch.IsValid());

	ASSERT_EQ(sink.Reports.size(), 3u);
	for (uint32 group = 0u; group < 3u; ++group)
	{
		EXPECT_EQ(sink.Reports[group].Batch, batch.Value);
		EXPECT_EQ(sink.Reports[group].Status.Group, group);
		EXPECT_FALSE(sink.Reports[group].Status.bFailed) << group;
	}
	const auto expect = [] (std::span<const uint8> Read, uint64 Seed, uint64 Offset)
	{
		for (size_t i = 0u; i < Read.size(); ++i)
		{
			if (Read[i] != FileByte(Seed, Offset + i))
			{
				ADD_FAILURE() << "byte " << i << " of the read at " << Offset << " of file " << Seed;
				return;
			}
		}
	};
	expect(d0, 11u, 0u);
	expect(d1, 11u, 12345u);
	expect(d2, 22u, 17u);
	expect(d3, 22u, 0u);
	expect(d4, 11u, 19999u);
	expect(d5, 11u, 19993u);

	const platform::SIoBackendStats stats = backend.GetStats();
	EXPECT_EQ(stats.FilesOpened, 2u);
	EXPECT_EQ(stats.FilesOpen, 2u);
	EXPECT_EQ(stats.BatchesIssued, 1u);
	EXPECT_EQ(stats.ReadsIssued, 6u);
	EXPECT_EQ(stats.BytesRead, 100u + 4096u + 1000u + 5000u + 1u + 7u);
	EXPECT_EQ(stats.GroupsFailed, 0u);
	EXPECT_EQ(stats.ReadsInFlight, 0u);

	// Nothing is in flight to cancel; a closed handle reads nothing and fails its group.
	backend.Cancel(~0ull, 5u);
	EXPECT_EQ(backend.GetStats().CancelCalls, 1u);
	backend.CloseFile(a);
	EXPECT_EQ(backend.GetStats().FilesOpen, 1u);
	std::vector<uint8> late(16u, 0xABu);
	const SIoRead lateRead[] = { MakeRead(a, 0u, late) };
	const uint32 lateEnd[] = { 1u };
	CRecordingSink lateSink;
	backend.Issue(lateRead, lateEnd, platform::EIoPriority::Low, lateSink);
	ASSERT_EQ(lateSink.Reports.size(), 1u);
	EXPECT_TRUE(lateSink.Reports[0].Status.bFailed);
	EXPECT_EQ(late, std::vector<uint8>(16u, 0xABu));
	backend.CloseFile(b);
	EXPECT_EQ(backend.GetStats().FilesOpen, 0u);

	// A missing file does not open, and says why.
	error.Clear();
	EXPECT_FALSE(backend.OpenFile(FString::FromPath(Dir / FStringView("Немає.bin").ToPath()), &error).IsValid());
	EXPECT_TRUE(error.Contains("Немає.bin")) << error.CStr();
	EXPECT_EQ(backend.GetStats().OpenFailures, 1u);
}

// Offsets past 2^32 in a 5 GiB sparse file (no disk space used): a 32-bit offset anywhere between SIoRead and the reader
// would read the wrong place. Skipped where the temp volume has no sparse files.
TEST_F(BlockingIoBackendTest, AReadPastFourGibibytesInASparseFileReadsItsOwnRange)
{
	constexpr uint64 FileSize = 5ull << 30u;
	const std::filesystem::path file = Dir / FStringView("Розріджений 稀疏.bin").ToPath();
	const uint64 markers[] = { (1ull << 32u) - 8u, (1ull << 32u) + 4096u, FileSize - 16u };
	{
		const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		ASSERT_NE(handle, INVALID_HANDLE_VALUE);
		DWORD returned = 0u;
		if (!DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0u, nullptr, 0u, &returned, nullptr))
		{
			CloseHandle(handle);
			GTEST_SKIP() << "the temp volume has no sparse files";
		}
		LARGE_INTEGER end = {};
		end.QuadPart = static_cast<LONGLONG>(FileSize);
		bool bWritten = SetFilePointerEx(handle, end, nullptr, FILE_BEGIN) && SetEndOfFile(handle);
		for (const uint64 offset : markers)
		{
			uint8 marker[16];
			for (uint64 i = 0u; i < sizeof(marker); ++i)
			{
				marker[i] = FileByte(5u, offset + i);
			}
			OVERLAPPED overlapped = {};
			overlapped.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFull);
			overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32u);
			DWORD written = 0u;
			bWritten = bWritten && WriteFile(handle, marker, sizeof(marker), &written, &overlapped) && written == sizeof(marker);
		}
		CloseHandle(handle);
		ASSERT_TRUE(bWritten);
	}

	CBlockingIoBackend backend;
	FString error;
	const HIoFile handle = backend.OpenFile(FString::FromPath(file), &error);
	ASSERT_TRUE(handle.IsValid()) << error.CStr();
	uint8 got[3][16] = {};
	uint8 hole[32];
	std::memset(hole, 0xCD, sizeof(hole));
	const SIoRead reads[] = { MakeRead(handle, markers[0], got[0]), MakeRead(handle, markers[1], got[1]), MakeRead(handle, markers[2], got[2]),
		MakeRead(handle, 3ull << 30u, hole),
	};
	const uint32 groupEnds[] = { 2u, 4u };
	CRecordingSink sink;
	backend.Issue(reads, groupEnds, platform::EIoPriority::High, sink);
	ASSERT_EQ(sink.Reports.size(), 2u);
	EXPECT_FALSE(sink.Reports[0].Status.bFailed);
	EXPECT_FALSE(sink.Reports[1].Status.bFailed);
	for (uint32 m = 0u; m < 3u; ++m)
	{
		for (uint64 i = 0u; i < 16u; ++i)
		{
			EXPECT_EQ(got[m][i], FileByte(5u, markers[m] + i)) << "offset " << markers[m] + i;
		}
	}
	for (const uint8 byte : hole)
	{
		EXPECT_EQ(byte, 0u);
	}
	backend.CloseFile(handle);
}

// Decision 16: the only difference from the asynchronous backend is the thread that calls the sink - the calling one,
// before Issue returns, every group exactly once, in one call.
TEST_F(BlockingIoBackendTest, TheSinkHearsEveryGroupOnTheCallingThreadBeforeIssueReturns)
{
	const FString path = WriteTestFile("Синк 回调.bin", 3u, 4096u);
	CBlockingIoBackend backend;
	const HIoFile file = backend.OpenFile(path);
	ASSERT_TRUE(file.IsValid());

	std::vector<std::vector<uint8>> destinations(10u, std::vector<uint8>(64u));
	std::vector<SIoRead> reads;
	std::vector<uint32> groupEnds;
	for (uint32 i = 0u; i < 10u; ++i)
	{
		reads.push_back(MakeRead(file, i * 64u, destinations[i]));
		if (i % 2u == 1u)
		{
			groupEnds.push_back(i + 1u);   // five groups of two reads
		}
	}
	CRecordingSink sink;
	const HIoBatch first = backend.Issue(reads, groupEnds, platform::EIoPriority::Realtime, sink);
	// Before the next statement: every group is reported, on this thread.
	ASSERT_EQ(sink.Reports.size(), 5u);
	EXPECT_EQ(sink.Calls, 1u);
	std::vector<uint32> groups;
	for (const CRecordingSink::SReport& report : sink.Reports)
	{
		EXPECT_EQ(report.Thread, std::this_thread::get_id());
		EXPECT_EQ(report.Batch, first.Value);
		EXPECT_FALSE(report.Status.bFailed);
		groups.push_back(report.Status.Group);
	}
	std::sort(groups.begin(), groups.end());
	EXPECT_EQ(groups, (std::vector<uint32> { 0u, 1u, 2u, 3u, 4u }));

	const HIoBatch second = backend.Issue(reads, groupEnds, platform::EIoPriority::Low, sink);
	EXPECT_NE(first, second);
	EXPECT_EQ(sink.Reports.size(), 10u);
	backend.CloseFile(file);
}

// Decision 14 and the M6 limits: what the blocking backend cannot do fails its group, with a logged reason, and touches
// nothing of it; the other groups of the batch read as if alone.
TEST_F(BlockingIoBackendTest, RefusedAndFailedReadsFailTheirGroupAloneAndLeaveItsDestinationsAlone)
{
	const FString path = WriteTestFile("Відмови 拒绝.bin", 7u, 1000u);
	CBlockingIoBackend backend;
	const HIoFile file = backend.OpenFile(path);
	ASSERT_TRUE(file.IsValid());

	constexpr uint32 GroupCount = 8u;
	std::vector<std::vector<uint8>> firsts(GroupCount, std::vector<uint8>(10u, 0xEEu));
	std::vector<std::vector<uint8>> seconds(GroupCount, std::vector<uint8>(10u, 0xEEu));
	std::vector<SIoRead> reads;
	std::vector<uint32> groupEnds;
	int gpuResource = 0;
	const uint8 memorySource[10] = {};
	for (uint32 group = 0u; group < GroupCount; ++group)
	{
		SIoRead first = MakeRead(file, 100u, firsts[group]);
		SIoRead second = MakeRead(file, 200u, seconds[group]);
		switch (group)
		{
		// A GPU destination (M8).
		case 1u: second.Memory = nullptr; second.NativeResource = &gpuResource; break;
		// GDeflate (M12).
		case 2u: second.Codec = platform::EIoCodec::GDeflate; second.RawSize = 40u; break;
		case 3u: second.SourceMemory = memorySource; break;                               // a memory source (M8)
		case 4u: second.RawSize = 20u; break;                                             // no codec, two sizes
		case 5u: second.Offset = 995u; break;                                             // short: 5 of 10 bytes
		case 6u: second.File = HIoFile { 999u }; break;                                    // a handle it never gave
		case 7u: first.Memory = nullptr; break;                                            // no destination (first read)
		default: break;                                                                    // 0: reads
		}
		reads.push_back(first);
		reads.push_back(second);
		groupEnds.push_back(static_cast<uint32>(reads.size()));
	}
	CRecordingSink sink;
	backend.Issue(reads, groupEnds, platform::EIoPriority::Normal, sink);
	ASSERT_EQ(sink.Reports.size(), GroupCount);

	const std::vector<uint8> untouched(10u, 0xEEu);
	for (const CRecordingSink::SReport& report : sink.Reports)
	{
		const uint32 group = report.Status.Group;
		SCOPED_TRACE(FString::Format("group {}", group).CStr());
		if (group == 0u)
		{
			EXPECT_FALSE(report.Status.bFailed);
			EXPECT_FALSE(report.Status.bRefused);
			const std::vector<uint8> contents = FileBytes(7u, 1000u);
			EXPECT_EQ(firsts[0], std::vector<uint8>(contents.begin() + 100, contents.begin() + 110));
			EXPECT_EQ(seconds[0], std::vector<uint8>(contents.begin() + 200, contents.begin() + 210));
			continue;
		}
		EXPECT_TRUE(report.Status.bFailed);
		EXPECT_EQ(report.Status.FirstFailure, group == 7u ? 2u * group : 2u * group + 1u);
		// M8 decision 17: what the backend will never do is refused; a short read or an unknown handle is a failure only.
		EXPECT_EQ(report.Status.bRefused, group != 5u && group != 6u);
		if (group == 7u)
		{
			// The first read failed: the rest of its group is not read.
			EXPECT_EQ(seconds[group], untouched);
		}
		else if (group != 5u)
		{
			// Refused before any I/O: the failing read's destination keeps its bytes. (A short read may have
			// written part of its destination - it was handed to the backend - but its group still fails.)
			EXPECT_EQ(seconds[group], untouched);
		}
	}
	EXPECT_EQ(backend.GetStats().GroupsFailed, GroupCount - 1u);
	backend.CloseFile(file);
}

#if !defined(FRT_HEADLESS)
// M8 decision 17: tools and the cooker never write GPU memory, so a batch of GPU writes (memory sources, texture
// destinations and, from M9a, buffer destinations: decision 27) is refused group by group, with bRefused, before Issue
// returns - with or without a device - and nothing is written into the source; the refusal line names textures and
// buffers alike. Headless-guarded, as every GPU-destination test is.
TEST_F(BlockingIoBackendTest, GpuWritesAreRefusedGroupByGroupWithOrWithoutADevice)
{
	CBlockingIoBackend backend;
	std::vector<uint8> source(64u, 0x77u);
	int resource = 0;   // never dereferenced
	SIoRead write;
	write.SourceMemory = source.data();
	write.Size = 64u;
	write.RawSize = 64u;
	write.NativeResource = &resource;
	write.SubresourceCount = 1u;
	SIoRead bufferWrite = write;
	bufferWrite.SubresourceCount = 0u;
	bufferWrite.BufferOffset = 128u;
	const SIoRead writes[] = { write, write, write, bufferWrite, bufferWrite, write };
	const uint32 groupEnds[] = { 1u, 3u, 4u, 6u };
	int device = 0;
	test::CLogCapture capture;
	for (void* attached : { static_cast<void*>(nullptr), static_cast<void*>(&device) })
	{
		backend.AttachGpuDevice(attached);
		CRecordingSink sink;
		const HIoBatch batch = backend.Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
		ASSERT_EQ(sink.Reports.size(), 4u) << "every group before Issue returns";
		for (const CRecordingSink::SReport& report : sink.Reports)
		{
			const uint32 group = report.Status.Group;
			EXPECT_TRUE(report.Status.bFailed && report.Status.bRefused) << "group " << group;
			EXPECT_EQ(report.Status.FirstFailure, group == 0u ? 0u : groupEnds[group - 1u]) << "group " << group;
		}
		platform::SNativeFence fence;
		EXPECT_FALSE(backend.GetGpuFence(batch, fence));
	}
	EXPECT_EQ(source, std::vector<uint8>(64u, 0x77u));
	uint32 named = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		named += entry.Line.Contains("refused a GPU destination, texture or buffer alike") ? 1u : 0u;
	}
	EXPECT_EQ(named, 8u) << "one line per refused group, naming textures and buffers alike";
}
#endif

// The handle table under concurrency (iterations: FixtureSize(60) opens per thread, 16 threads, 200 files; seed printed
// on failure): every open gets a handle of its own, every read through it returns its own file's bytes until it is
// closed, and nothing stays open afterwards. Threads read through Issue on their own handles, as different files may.
TEST_F(BlockingIoBackendTest, SixteenThreadsOpeningAndClosing200FilesEachReadOnlyTheirOwnFile)
{
	constexpr uint32 FileCount = 200u;
	constexpr uint32 ThreadCount = 16u;
	const uint32 opensPerThread = assets::bench::FixtureSize(60u);   // Debug runs a fifth
	constexpr uint64 Seed = 0xA6B10C5EEDull;

	std::vector<FString> paths;
	std::vector<uint32> sizes;
	std::mt19937_64 sizeRandom(Seed);
	for (uint32 i = 0u; i < FileCount; ++i)
	{
		sizes.push_back(1u + static_cast<uint32>(sizeRandom() % 16384u));
		paths.push_back(WriteTestFile(FString::Format("Файл {} 文件.bin", i), 1000u + i, sizes.back()));
	}

	CBlockingIoBackend backend;
	std::atomic<uint32> failures { 0u };
	std::atomic<uint32> opens { 0u };
	std::vector<std::thread> threads;
	for (uint32 t = 0u; t < ThreadCount; ++t)
	{
		threads.emplace_back([&, t] ()
		{
			std::mt19937_64 random(Seed ^ (0x9E37ull * (t + 1u)));
			struct SOpen
			{
				HIoFile Handle;
				uint32 File = 0u;
			};
			std::vector<SOpen> open;
			CRecordingSink sink;
			const auto readSome = [&] (const SOpen& Open)
			{
				const uint32 size = sizes[Open.File];
				const uint32 offset = static_cast<uint32>(random() % size);
				const uint32 length = 1u + static_cast<uint32>(random() % (size - offset));
				std::vector<uint8> buffer(length);
				const SIoRead read[] = { MakeRead(Open.Handle, offset, buffer) };
				const uint32 end[] = { 1u };
				const size_t before = sink.Reports.size();
				backend.Issue(read, end, platform::EIoPriority::Normal, sink);
				if (sink.Reports.size() != before + 1u || sink.Reports.back().Status.bFailed)
				{
					failures.fetch_add(1u);
					return;
				}
				for (uint32 i = 0u; i < length; ++i)
				{
					if (buffer[i] != FileByte(1000u + Open.File, offset + i))
					{
						failures.fetch_add(1u);
						return;
					}
				}
			};
			for (uint32 n = 0u; n < opensPerThread; ++n)
			{
				const uint32 fileIndex = static_cast<uint32>(random() % FileCount);
				const HIoFile handle = backend.OpenFile(paths[fileIndex]);
				if (!handle.IsValid())
				{
					failures.fetch_add(1u);
					continue;
				}
				opens.fetch_add(1u);
				open.push_back(SOpen { handle, fileIndex });
				for (const SOpen& each : open)
				{
					readSome(each);   // every handle still open reads its own file, while others open and close
				}
				if (open.size() > 4u || (random() & 1u) != 0u)
				{
					const size_t victim = static_cast<size_t>(random() % open.size());
					readSome(open[victim]);
					backend.CloseFile(open[victim].Handle);
					open.erase(open.begin() + static_cast<ptrdiff_t>(victim));
				}
			}
			for (const SOpen& each : open)
			{
				readSome(each);
				backend.CloseFile(each.Handle);
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	EXPECT_EQ(failures.load(), 0u) << "seed " << Seed;
	const platform::SIoBackendStats stats = backend.GetStats();
	EXPECT_EQ(opens.load(), ThreadCount * opensPerThread) << "seed " << Seed;
	EXPECT_EQ(stats.FilesOpened, ThreadCount * opensPerThread) << "seed " << Seed;
	EXPECT_EQ(stats.FilesOpen, 0u) << "seed " << Seed;
	EXPECT_EQ(stats.GroupsFailed, 0u) << "seed " << Seed;
}

TEST_F(BlockingIoBackendTest, CreateBlockingIoBackendGivesTheBlockingBackend)
{
	const std::unique_ptr<platform::IIoBackend> backend = platform::CreateBlockingIoBackend();
	ASSERT_NE(backend, nullptr);
	EXPECT_EQ(backend->GetName(), FStringView("Blocking"));
	platform::SNativeFence fence;
	EXPECT_FALSE(backend->GetGpuFence(HIoBatch { 1u }, fence));
	backend->AttachGpuDevice(&fence);   // ignored: CPU destinations need no device
	backend->AttachGpuDevice(nullptr);
}

// M8 XF5: an open another handle refuses for now is tried again for IoOpenRetryBudgetMs (IoBackend.h), and only that. The
// backend's reader shares everything, so what refuses it is a holder that shares no reading (a scanner, a writer that
// denies reading) or a delete that is pending - RemoveFile's handle with its POSIX disposition still open, which answers
// access denied. A holder that lets go within the budget costs the open a short wait; one that does not fails it after
// about the budget, never at once and never much later; a pending delete ends in a missing file, which fails as missing;
// a missing file and a directory fail at once.
TEST_F(BlockingIoBackendTest, AnOpenRefusedForNowIsTriedAgainForItsBudgetAndAMissingFileFailsAtOnce)
{
	using namespace std::chrono_literals;
	CBlockingIoBackend backend;
	const FString path = WriteTestFile("Зайнятий 占用.bin", 41u, 8192u);
	const std::filesystem::path win32 = path.ToPath();
	const auto elapsedMs = [] (std::chrono::steady_clock::time_point Start)
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - Start).count();
	};
	// Closes Handle 5 ms after bOpening is set, just before the open begins: the thread is already running then, so neither
	// its start nor a loaded machine eats much of the open's budget (IoOpenRetryBudgetMs), whose margin stays about 80 ms
	// even at the default timer resolution.
	const auto releaseOnceOpening = [] (HANDLE Handle, std::atomic<bool>& bOpening)
	{
		return std::thread([Handle, &bOpening]
		{
			while (!bOpening.load(std::memory_order_acquire))
			{
				std::this_thread::yield();
			}
			std::this_thread::sleep_for(5ms);
			CloseHandle(Handle);
		});
	};

	// A holder sharing nothing lets go 5 ms after the open began: the open waits for it and reads the file.
	{
		const HANDLE holder = CreateFileW(win32.c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		ASSERT_NE(holder, INVALID_HANDLE_VALUE);
		std::atomic<bool> bOpening = false;
		std::thread release = releaseOnceOpening(holder, bOpening);
		FString error;
		bOpening.store(true, std::memory_order_release);
		const HIoFile file = backend.OpenFile(path, &error);
		release.join();
		ASSERT_TRUE(file.IsValid()) << "refused for 5 ms: " << error.CStr();
		std::vector<uint8> bytes(8192u);
		CRecordingSink sink;
		const SIoRead read = MakeRead(file, 0u, bytes);
		const uint32 end = 1u;
		(void)backend.Issue(std::span<const SIoRead>(&read, 1u), std::span<const uint32>(&end, 1u), platform::EIoPriority::Normal, sink);
		ASSERT_EQ(sink.Reports.size(), 1u);
		EXPECT_FALSE(sink.Reports[0].Status.bFailed);
		EXPECT_EQ(bytes, FileBytes(41u, 8192u));
		backend.CloseFile(file);
	}

	// One that holds on for a second fails the open after about the budget, with the sharing violation.
	{
		const HANDLE holder = CreateFileW(win32.c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		ASSERT_NE(holder, INVALID_HANDLE_VALUE);
		std::thread release([holder] { std::this_thread::sleep_for(1000ms); CloseHandle(holder); });
		const auto start = std::chrono::steady_clock::now();
		FString error;
		const HIoFile file = backend.OpenFile(path, &error);
		const auto ms = elapsedMs(start);
		release.join();
		EXPECT_FALSE(file.IsValid());
		EXPECT_TRUE(error.Contains("(32)")) << error.CStr();
		EXPECT_GE(ms, int64(platform::IoOpenRetryBudgetMs) - 5) << "tried again for the budget";
		EXPECT_LT(ms, 800) << "and not much longer";
	}

	// A pending delete answers access denied until its handle closes; then the file is gone, which fails as missing.
	{
		const HANDLE deleter = CreateFileW(win32.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
			FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
		ASSERT_NE(deleter, INVALID_HANDLE_VALUE);
		FILE_DISPOSITION_INFO_EX posix = {};
		posix.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;
		ASSERT_TRUE(SetFileInformationByHandle(deleter, FileDispositionInfoEx, &posix, sizeof(posix)));
		std::atomic<bool> bOpening = false;
		std::thread release = releaseOnceOpening(deleter, bOpening);
		FString error;
		bOpening.store(true, std::memory_order_release);
		const HIoFile file = backend.OpenFile(path, &error);
		release.join();
		EXPECT_FALSE(file.IsValid());
		EXPECT_TRUE(error.Contains("(2)")) << "missing once the delete went through, not access denied: " << error.CStr();
		EXPECT_FALSE(std::filesystem::exists(win32));
	}

	// A missing file and a directory fail at once.
	for (const std::filesystem::path& missing : { win32, Dir })
	{
		const auto start = std::chrono::steady_clock::now();
		FString error;
		EXPECT_FALSE(backend.OpenFile(FString::FromPath(missing), &error).IsValid());
		EXPECT_LT(elapsedMs(start), int64(platform::IoOpenRetryBudgetMs) / 2) << error.CStr();
	}
	EXPECT_EQ(backend.GetStats().FilesOpen, 0u);
}
