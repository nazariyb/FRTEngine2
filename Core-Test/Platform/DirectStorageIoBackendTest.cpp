// The DirectStorage I/O backend (Platform/Windows/DirectStorageIoBackend.cpp, M6 decisions 10, 11, 14, 16-18), the one
// Core-Test file that loads DirectStorage (and the one that may call platform::CreateHostIoBackend): CPU-destination
// reads of many groups at every priority land exactly their own bytes and each group is reported exactly once, on the
// backend's I/O thread, a failed read failing only its own group; 20,000 single-read groups in one Issue (more than one
// submission slice and more than the status ring holds) each report once; workers opening and closing files beside the
// owner's reads never mix up handles; a cancelled group fails alone, and no destination changes after its group was
// reported (canaries), cancelled ones included; CPU destinations need no device (V12's unit half) and a GPU destination
// fails its group in M6; GpuDecompression=Off sets DisableGpuDecompression and a dev host buffers its files (the
// configuration seam); a missing runtime or entry point fails with a message naming it; the runtime loads from beside
// the executable, whose directory is where dstorage.dll looks for its core after System32 (the layout proof, in child
// processes); a
// DirectStorage handle shares reading only, so it blocks a replace or a delete of its file until it closes (the share
// mode), and the dispatcher therefore closes DDC files once their groups reported; no image imports dstorage.dll, and
// AssetTool starts without the runtime.
//
// Through the streamable manager (piece D6c; V11, I25's random-order runs, V15's DirectStorage half): a fixed fixture of
// small DDC values - 100 blobs, one whose decode fails, one a request cancels at once, and a three-level model-like
// closure, 105 assets in 132 files, as separate values and as values inside records, stored and zstd - loaded by one
// script over eight frames in deterministic mode publishes the same GetChanges sequence, with the same XXH3-64 of every
// published payload (its text, and a model's hard dependencies), through CBlockingIoBackend and through DirectStorage
// directly under the dispatcher (the host's DDC policy: no idle DDC handle), 10 runs each in every configuration, with 0
// raw-hash rebuilds (the manager's read-failure counter and the provider's); then FixtureSize(100) runs, seeds 1-100,
// with CFakeIoBackend wrapping the DirectStorage backend to delay and reorder its completions publish it too. Every
// published payload is also checked against the fixture's own text, so two backends agreeing on wrong bytes fail. The
// runs execute in child processes with a timeout: the manager's waits have no deadline, and a lost completion would
// otherwise hang Core-Test. And DISABLED_TenThousandSmallDataAssetsLoadFromAWarmDdc: N6's warm-DDC load of 10k small data
// assets (DataAssetFixture.h's method, the dev host's path) through DirectStorage, the backend §8.6's 300 ms design
// target names - the twin of StreamableBenchmarkTest's CBlockingIoBackend run, for the nightly and the orchestrator's
// runs alone.
//
// No DirectStorage header, type or name appears here (the platform lint's dstorage gate covers Core-Test): the backend
// is reached through IIoBackend, the host factory and the two seams declared below.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Assets/BenchmarkBudget.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/DataAssetFixture.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/BlockingIoBackend.h"
#include "Platform/FileSystem.h"
#include "Platform/IoBackend.h"
#include "Platform/Platform.h"
#include "Platform/Thread.h"

#include <Windows.h>

// Defined in Platform/Windows/DirectStorageIoBackend.cpp, which has no header (no SDK type leaves it); its other
// declaration is HostIoBackendWindows.cpp's. A signature that drifts fails to link.
namespace frt::platform
{
FRT_CORE_API std::unique_ptr<IIoBackend> CreateDirectStorageIoBackend (const SIoBackendDesc& Desc, const std::filesystem::path& RuntimeDirectory,
	FString* OutError);
FRT_CORE_API FString DescribeDirectStorageConfiguration (const SIoBackendDesc& Desc);
}

using namespace frt;
using platform::HIoBatch;
using platform::HIoFile;
using platform::IIoBackend;
using platform::SIoGroupStatus;
using platform::SIoRead;


namespace
{
// Byte Offset of the file Seed: differs from file to file and offset to offset, so a read of the wrong file or place
// shows.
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

// The first byte of Read that is not file Seed's at Offset + i, or Read.size() when all are.
size_t FindWrongByte (std::span<const uint8> Read, uint64 Seed, uint64 Offset)
{
	for (size_t i = 0u; i < Read.size(); ++i)
	{
		if (Read[i] != FileByte(Seed, Offset + i))
		{
			return i;
		}
	}
	return Read.size();
}

SIoRead MakeRead (HIoFile File, uint64 Offset, std::span<uint8> Destination, uint64 CancelTag = 0u)
{
	SIoRead read;
	read.File = File;
	read.Offset = Offset;
	read.Size = static_cast<uint32>(Destination.size());
	read.RawSize = read.Size;
	read.Memory = Destination.data();
	read.CancelTag = CancelTag;
	return read;
}

// Records every report, in the order the sink heard them, with the thread that made it, as the dispatcher's sink would
// post it; OnReport runs first, on the reporting thread. It notifies under its lock: a waiter whose count is reached may
// return and destroy the sink as soon as it gets the lock, so the reporting thread touches nothing of it after the unlock.
class CRecordingSink : public platform::IIoCompletionSink
{
public:
	struct SReport
	{
		uint64 Batch = 0u;
		SIoGroupStatus Status;
		std::thread::id Thread;
		FString ThreadName;
	};

	void OnGroupsComplete (HIoBatch Batch, std::span<const SIoGroupStatus> Groups) override
	{
		for (const SIoGroupStatus& status : Groups)
		{
			OnReport(Batch.Value, status);
		}
		const FString threadName = platform::GetCurrentThreadName();
		const std::lock_guard lock(Mutex);
		++Calls;
		for (const SIoGroupStatus& status : Groups)
		{
			Reports.push_back(SReport { Batch.Value, status, std::this_thread::get_id(), threadName });
		}
		Changed.notify_all();
	}

	// Waits until Count groups were reported in all; false after Timeout.
	bool WaitFor (size_t Count, std::chrono::milliseconds Timeout = std::chrono::seconds(30))
	{
		std::unique_lock lock(Mutex);
		return Changed.wait_for(lock, Timeout, [&] { return Reports.size() >= Count; });
	}

	size_t GetCount ()
	{
		const std::lock_guard lock(Mutex);
		return Reports.size();
	}

	std::vector<SReport> GetReports ()
	{
		const std::lock_guard lock(Mutex);
		return Reports;
	}

	uint32 GetCalls ()
	{
		const std::lock_guard lock(Mutex);
		return Calls;
	}

protected:
	~CRecordingSink () = default;
	virtual void OnReport (uint64 /*Batch*/, const SIoGroupStatus& /*Status*/) {}

private:
	std::mutex Mutex;
	std::condition_variable Changed;
	std::vector<SReport> Reports;
	uint32 Calls = 0u;
};

class CSink final : public CRecordingSink
{
};

// A dev host's configuration (the editor and the dev Launcher, which read the DDC): what this process's backends use.
// The layout proof's child runs a packaged game's (bDevHost false), so both reach DirectStorage.
platform::SIoBackendDesc DevHostDesc ()
{
	platform::SIoBackendDesc desc;
	desc.bDevHost = true;
	return desc;
}

platform::SIoBackendDesc GameDesc ()
{
	return platform::SIoBackendDesc {};
}

std::filesystem::path MakeTempDir (FStringView Name)
{
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Пряме сховище 直接存储 😀 {}", GetCurrentProcessId()).ToPath() / Name.ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	return dir;
}

class DirectStorageIoBackendTest : public ::testing::Test
{
protected:
	void SetUp () override
	{
		Dir = MakeTempDir(FStringView(::testing::UnitTest::GetInstance()->current_test_info()->name()));
		ASSERT_TRUE(std::filesystem::is_directory(Dir));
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

	// The host's backend, as CAssetStage creates it.
	static std::unique_ptr<IIoBackend> CreateBackend (const platform::SIoBackendDesc& Desc = DevHostDesc())
	{
		FString error;
		std::unique_ptr<IIoBackend> backend = platform::CreateHostIoBackend(Desc, &error);
		EXPECT_NE(backend, nullptr) << error.CStr();
		return backend;
	}

	static HIoFile Open (IIoBackend& Backend, const FString& Path)
	{
		FString error;
		const HIoFile file = Backend.OpenFile(Path, &error);
		EXPECT_TRUE(file.IsValid()) << error.CStr();
		return file;
	}

	std::filesystem::path Dir;
};
}


TEST_F(DirectStorageIoBackendTest, ReadsOfManyGroupsAtEveryPriorityLandInTheirOwnDestinationsAndAFailedReadFailsOnlyItsGroup)
{
	struct SFile
	{
		const char* Name;
		uint64 Seed;
		uint64 Size;
	};
	const SFile files[] = { { "Перший 第一.bin", 11u, 300000u }, { "Другий 第二 😀.bin", 22u, 70001u }, { "Третій 第三.bin", 33u, 1u << 20u } };
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	EXPECT_EQ(backend->GetName(), FStringView("DirectStorage"));
	HIoFile handles[3];
	for (uint32 i = 0u; i < 3u; ++i)
	{
		handles[i] = Open(*backend, WriteTestFile(files[i].Name, files[i].Seed, files[i].Size));
		ASSERT_TRUE(handles[i].IsValid());
	}

	constexpr uint64 Seed = 0xD6B00001ull;
	SCOPED_TRACE(FString::Format("seed {:#x}", Seed).CStr());
	std::mt19937_64 random(Seed);
	const uint32 groupsPerBatch = assets::bench::FixtureSize(60u);
	constexpr uint32 FailingGroup = 7u;   // one per batch: a read past the end of its file

	struct SExpected
	{
		uint32 File = 0u;
		uint64 Offset = 0u;
		std::vector<uint8> Destination;
	};
	struct SBatchPlan
	{
		std::vector<SExpected> Reads;
		std::vector<SIoRead> IoReads;
		std::vector<uint32> GroupEnds;
		uint32 FailingRead = 0u;
		HIoBatch Batch;
	};
	SBatchPlan plans[platform::IoPriorityCount];
	for (SBatchPlan& plan : plans)
	{
		for (uint32 group = 0u; group < groupsPerBatch; ++group)
		{
			const uint32 reads = 1u + static_cast<uint32>(random() % 4u);
			for (uint32 read = 0u; read < reads; ++read)
			{
				SExpected& expected = plan.Reads.emplace_back();
				expected.File = static_cast<uint32>(random() % 3u);
				const uint64 size = files[expected.File].Size;
				expected.Offset = random() % size;
				expected.Destination.assign(1u + random() % std::min<uint64>(65536u, size - expected.Offset), 0xCDu);
			}
			if (group == FailingGroup)
			{
				// Starts inside the file and runs 100 bytes past its end.
				SExpected& past = plan.Reads.emplace_back();
				past.File = 1u;
				past.Offset = files[1].Size - 10u;
				past.Destination.assign(110u, 0xCDu);
				plan.FailingRead = static_cast<uint32>(plan.Reads.size() - 1u);
			}
			plan.GroupEnds.push_back(static_cast<uint32>(plan.Reads.size()));
		}
		for (SExpected& expected : plan.Reads)
		{
			plan.IoReads.push_back(MakeRead(handles[expected.File], expected.Offset, expected.Destination));
		}
	}

	// Every batch is in flight before any is waited for: the four queues complete them in whatever order they do.
	CSink sink;
	for (uint32 priority = 0u; priority < platform::IoPriorityCount; ++priority)
	{
		plans[priority].Batch = backend->Issue(plans[priority].IoReads, plans[priority].GroupEnds, static_cast<platform::EIoPriority>(priority), sink);
		ASSERT_TRUE(plans[priority].Batch.IsValid());
	}
	ASSERT_TRUE(sink.WaitFor(platform::IoPriorityCount * groupsPerBatch)) << sink.GetCount();
	std::this_thread::sleep_for(std::chrono::milliseconds(20));   // a report too many would come in now
	const std::vector<CRecordingSink::SReport> reports = sink.GetReports();
	ASSERT_EQ(reports.size(), platform::IoPriorityCount * groupsPerBatch);

	uint32 namedExactly = 0u;
	for (uint32 priority = 0u; priority < platform::IoPriorityCount; ++priority)
	{
		const SBatchPlan& plan = plans[priority];
		std::vector<uint32> seen(groupsPerBatch, 0u);
		for (const CRecordingSink::SReport& report : reports)
		{
			if (report.Batch != plan.Batch.Value)
			{
				continue;
			}
			ASSERT_LT(report.Status.Group, groupsPerBatch);
			++seen[report.Status.Group];
			EXPECT_NE(report.Thread, std::this_thread::get_id());
			EXPECT_EQ(report.ThreadName, FStringView("FRT I/O"));
			const uint32 group = report.Status.Group;
			const uint32 begin = group == 0u ? 0u : plan.GroupEnds[group - 1u];
			const uint32 end = plan.GroupEnds[group];
			if (group == FailingGroup)
			{
				EXPECT_TRUE(report.Status.bFailed) << "priority " << priority;
				EXPECT_GE(report.Status.FirstFailure, begin);
				EXPECT_LT(report.Status.FirstFailure, end);
				namedExactly += report.Status.FirstFailure == plan.FailingRead ? 1u : 0u;
				continue;
			}
			EXPECT_FALSE(report.Status.bFailed) << "priority " << priority << " group " << group;
			for (uint32 read = begin; read < end; ++read)
			{
				const SExpected& expected = plan.Reads[read];
				const size_t wrong = FindWrongByte(expected.Destination, files[expected.File].Seed, expected.Offset);
				EXPECT_EQ(wrong, expected.Destination.size()) << "priority " << priority << " group " << group << " read " << read
					<< ": byte " << wrong << " of " << expected.Destination.size() << " at offset " << expected.Offset;
			}
		}
		for (uint32 group = 0u; group < groupsPerBatch; ++group)
		{
			EXPECT_EQ(seen[group], 1u) << "priority " << priority << " group " << group;
		}
	}
	// The error record usually names the failed read itself; FirstFailure falls back to the group's first read.
	std::printf("[          ] FirstFailure named the read past the end in %u of %u failed groups\n", namedExactly, platform::IoPriorityCount);

	const platform::SIoBackendStats stats = backend->GetStats();
	EXPECT_EQ(stats.FilesOpened, 3u);
	EXPECT_EQ(stats.FilesOpen, 3u);
	EXPECT_EQ(stats.BatchesIssued, platform::IoPriorityCount);
	EXPECT_EQ(stats.GroupsFailed, platform::IoPriorityCount);
	EXPECT_EQ(stats.ReadsInFlight, 0u);
	EXPECT_EQ(stats.GroupsInFlight, 0u);
	for (const HIoFile file : handles)
	{
		backend->CloseFile(file);
	}
	EXPECT_EQ(backend->GetStats().FilesOpen, 0u);
}

TEST_F(DirectStorageIoBackendTest, TwentyThousandSingleReadGroupsInOneIssueEachReportOnceWithTheirOwnBytes)
{
	// 20,000 groups of one read are 40,000 queue entries: about ten slices of half the queue's 8192 entries, and 2.4
	// times the status ring (one entry per group), so slicing, the queue's free slots and ring reuse all take part.
	constexpr uint32 Groups = 20000u;
	constexpr uint32 Stride = 48u;
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	const HIoFile file = Open(*backend, WriteTestFile("Двадцять тисяч 两万.bin", 44u, Groups * Stride));
	ASSERT_TRUE(file.IsValid());

	std::vector<uint8> destination(Groups * Stride, 0xCDu);
	std::vector<SIoRead> reads;
	std::vector<uint32> groupEnds;
	reads.reserve(Groups);
	groupEnds.reserve(Groups);
	for (uint32 group = 0u; group < Groups; ++group)
	{
		reads.push_back(MakeRead(file, uint64(group) * Stride, std::span<uint8>(destination).subspan(group * Stride, Stride), group));
		groupEnds.push_back(group + 1u);
	}
	CSink sink;
	const auto start = std::chrono::steady_clock::now();
	const HIoBatch batch = backend->Issue(reads, groupEnds, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(sink.WaitFor(Groups)) << sink.GetCount() << " of " << Groups << " reported";
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	std::this_thread::sleep_for(std::chrono::milliseconds(20));

	const std::vector<CRecordingSink::SReport> reports = sink.GetReports();
	ASSERT_EQ(reports.size(), Groups);
	std::vector<uint8> seen(Groups, 0u);
	uint32 failed = 0u;
	for (const CRecordingSink::SReport& report : reports)
	{
		ASSERT_EQ(report.Batch, batch.Value);
		ASSERT_LT(report.Status.Group, Groups);
		++seen[report.Status.Group];
		failed += report.Status.bFailed ? 1u : 0u;
	}
	EXPECT_EQ(failed, 0u);
	EXPECT_EQ(std::count(seen.begin(), seen.end(), uint8(1u)), Groups);
	EXPECT_EQ(FindWrongByte(destination, 44u, 0u), destination.size());
	// More than one report call: groups are reported slice by slice, not when the whole batch is done.
	EXPECT_GE(sink.GetCalls(), 2u);
	std::printf("[          ] 20,000 groups in %.1f ms, %u sink calls\n", seconds * 1000.0, sink.GetCalls());
	backend->CloseFile(file);
}

TEST_F(DirectStorageIoBackendTest, WorkersOpeningAndClosingFilesWhileTheOwnerReadsNeverMixUpHandles)
{
	// The dispatcher's pattern: open tasks on workers open and close files through the factory while the owner issues
	// reads and the I/O thread enqueues them. Eight workers each open, check and close their own files over and over
	// (FixtureSize(40) rounds each); meanwhile the owner reads random ranges of four files of its own and checks every
	// byte. Seeds: worker w uses 0xD6B10 + w, the owner 0xD6B1F.
	constexpr uint32 Workers = 8u;
	const uint32 rounds = assets::bench::FixtureSize(40u);
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	std::vector<FString> workerFiles;
	for (uint32 w = 0u; w < Workers; ++w)
	{
		workerFiles.push_back(WriteTestFile(FString::Format("Робітник {} 工人.bin", w), 200u + w, 4096u));
	}
	struct SOwned
	{
		HIoFile File;
		uint64 Seed = 0u;
		uint64 Size = 0u;
	};
	std::vector<SOwned> owned;
	for (uint32 i = 0u; i < 4u; ++i)
	{
		owned.push_back(SOwned { Open(*backend, WriteTestFile(FString::Format("Власник {} 主人.bin", i), 300u + i, 200000u)), 300u + i, 200000u });
		ASSERT_TRUE(owned.back().File.IsValid());
	}

	std::atomic<uint32> workerFailures { 0u };
	std::atomic<uint32> workersDone { 0u };
	std::vector<std::thread> threads;
	for (uint32 w = 0u; w < Workers; ++w)
	{
		threads.emplace_back([&, w]
		{
			for (uint32 round = 0u; round < rounds; ++round)
			{
				FString error;
				const HIoFile file = backend->OpenFile(workerFiles[w], &error);
				if (!file.IsValid())
				{
					workerFailures.fetch_add(1u);
					continue;
				}
				for (const SOwned& other : owned)
				{
					if (other.File == file)
					{
						workerFailures.fetch_add(1u);   // a handle given twice
					}
				}
				backend->CloseFile(file);
			}
			workersDone.fetch_add(1u);
		});
	}

	constexpr uint64 OwnerSeed = 0xD6B1Full;
	SCOPED_TRACE(FString::Format("owner seed {:#x}", OwnerSeed).CStr());
	std::mt19937_64 random(OwnerSeed);
	uint32 batches = 0u;
	while (workersDone.load() < Workers || batches < 8u)
	{
		std::vector<std::vector<uint8>> destinations;
		std::vector<SIoRead> reads;
		std::vector<uint32> groupEnds;
		std::vector<uint32> which;
		std::vector<uint64> offsets;
		const uint32 groups = 1u + static_cast<uint32>(random() % 8u);
		destinations.reserve(groups);
		for (uint32 g = 0u; g < groups; ++g)
		{
			const uint32 file = static_cast<uint32>(random() % owned.size());
			const uint64 offset = random() % (owned[file].Size - 1u);
			destinations.emplace_back(1u + random() % std::min<uint64>(8192u, owned[file].Size - offset), 0xCDu);
			reads.push_back(MakeRead(owned[file].File, offset, destinations.back(), g));
			groupEnds.push_back(g + 1u);
			which.push_back(file);
			offsets.push_back(offset);
		}
		CSink sink;
		backend->Issue(reads, groupEnds, static_cast<platform::EIoPriority>(random() % platform::IoPriorityCount), sink);
		ASSERT_TRUE(sink.WaitFor(groups)) << "batch " << batches;
		for (const CRecordingSink::SReport& report : sink.GetReports())
		{
			const uint32 g = report.Status.Group;
			EXPECT_FALSE(report.Status.bFailed) << "batch " << batches << " group " << g;
			EXPECT_EQ(FindWrongByte(destinations[g], owned[which[g]].Seed, offsets[g]), destinations[g].size()) << "batch " << batches << " group " << g;
		}
		++batches;
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	EXPECT_EQ(workerFailures.load(), 0u);
	const platform::SIoBackendStats stats = backend->GetStats();
	EXPECT_EQ(stats.FilesOpen, owned.size());
	EXPECT_EQ(stats.FilesOpened, owned.size() + Workers * rounds);
	for (const SOwned& file : owned)
	{
		backend->CloseFile(file.File);
	}
	std::printf("[          ] %u workers x %u opens beside %u owner batches\n", Workers, rounds, batches);
}

TEST_F(DirectStorageIoBackendTest, ACancelledGroupFailsAloneAndNoDestinationChangesAfterItsGroupReported)
{
	// A group that was not reported when its Cancel returned fails, whatever DirectStorage did with its reads; a cancel
	// fails no other group; and no destination changes after its group was reported, cancelled or not. Canaries: as each
	// group is reported the sink (on the I/O thread) checks its bytes and fills its destination with a pattern, which a
	// cancelled read landing late would break once everything has settled.
	//
	// When the backend decides a group's outcome is its own business, and when the sink records the report says nothing
	// about it; what the test can know is which groups had been reported when it cancelled. So the sink holds its first
	// call (on the I/O thread, deliberately against IIoCompletionSink's rule) until the test has made its cancels: a
	// group outside that call was not reported when its Cancel returned and must fail, and a group inside it was
	// reported before any cancel made while the call is held, which then changes nothing. Group 48 reads nothing and is
	// reported without I/O, so the first call comes while the 1 MiB groups 0..47 are still on the queue. The batch holds
	// 8448 groups, more than the status ring's 8192 entries (a queue's capacity), so its last ones cannot have been
	// enqueued before the first report however fast the reads are: their cancels are decided exactly in every run.
	constexpr uint32 BigGroups = 48u;          // 0..47: two halves of 512 KiB each
	constexpr uint32 BigBytes = 1u << 20u;
	constexpr uint32 EmptyGroup = BigGroups;   // 48: one read of no bytes
	constexpr uint32 Groups = 8448u;           // 49..8447: one read of 64 bytes each
	constexpr uint32 SmallBytes = 64u;
	constexpr uint64 Seed = 55u;
	constexpr uint64 Epoch = 7u;
	constexpr uint8 Canary = 0xC5u;
	const auto tagOf = [] (uint32 Group) { return (Epoch << 32u) | Group; };

	std::vector<std::vector<uint8>> destinations(Groups);
	std::vector<uint64> offsets(Groups, 0u);

	class CCanarySink final : public CRecordingSink
	{
	public:
		CCanarySink (std::vector<std::vector<uint8>>& InDestinations, const std::vector<uint64>& InOffsets)
			: Destinations(InDestinations), Offsets(InOffsets), BytesRight(InDestinations.size(), 0u)
		{
		}

		void OnGroupsComplete (HIoBatch Batch, std::span<const SIoGroupStatus> Statuses) override
		{
			{
				std::unique_lock lock(GateMutex);
				if (!bHeld)
				{
					for (const SIoGroupStatus& status : Statuses)
					{
						FirstCall.push_back(status.Group);
					}
					bHeld = true;
					GateChanged.notify_all();
					GateChanged.wait_for(lock, std::chrono::seconds(30), [&] { return bReleased; });
				}
			}
			CRecordingSink::OnGroupsComplete(Batch, Statuses);
		}

		// The groups of the first call, which waits until Release; empty when none came within 30 s.
		std::vector<uint32> WaitUntilHeld ()
		{
			std::unique_lock lock(GateMutex);
			GateChanged.wait_for(lock, std::chrono::seconds(30), [&] { return bHeld; });
			return FirstCall;
		}

		void Release ()
		{
			const std::lock_guard lock(GateMutex);
			bReleased = true;
			GateChanged.notify_all();
		}

		std::vector<std::vector<uint8>>& Destinations;
		const std::vector<uint64>& Offsets;
		std::vector<uint8> BytesRight;   // the group's bytes were the file's when it was reported (written by the I/O thread)

	protected:
		void OnReport (uint64 /*Batch*/, const SIoGroupStatus& Status) override
		{
			std::vector<uint8>& destination = Destinations[Status.Group];
			BytesRight[Status.Group] = FindWrongByte(destination, Seed, Offsets[Status.Group]) == destination.size() ? 1u : 0u;
			if (!destination.empty())
			{
				std::memset(destination.data(), Canary, destination.size());
			}
		}

	private:
		std::mutex GateMutex;
		std::condition_variable GateChanged;
		std::vector<uint32> FirstCall;
		bool bHeld = false;
		bool bReleased = false;
	};
	// The sink outlives the backend, whose destructor reports what is left; the first call is released before that.
	CCanarySink sink(destinations, offsets);
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	struct SReleaseOnExit
	{
		CCanarySink& Sink;
		~SReleaseOnExit () { Sink.Release(); }
	} releaseOnExit { sink };

	const uint64 fileSize = uint64(BigGroups) * BigBytes + uint64(Groups - EmptyGroup - 1u) * SmallBytes;
	const HIoFile file = Open(*backend, WriteTestFile("Скасування 取消.bin", Seed, fileSize));
	ASSERT_TRUE(file.IsValid());
	std::vector<SIoRead> reads;
	std::vector<uint32> groupEnds;
	std::vector<uint32> firstReads(Groups, 0u);
	for (uint32 group = 0u; group < Groups; ++group)
	{
		// One cancel tag per group: (epoch << 32) | slot.
		firstReads[group] = static_cast<uint32>(reads.size());
		std::vector<uint8>& destination = destinations[group];
		if (group < BigGroups)
		{
			offsets[group] = uint64(group) * BigBytes;
			destination.assign(BigBytes, 0u);
			reads.push_back(MakeRead(file, offsets[group], std::span<uint8>(destination).first(BigBytes / 2u), tagOf(group)));
			reads.push_back(MakeRead(file, offsets[group] + BigBytes / 2u, std::span<uint8>(destination).last(BigBytes / 2u), tagOf(group)));
		}
		else if (group == EmptyGroup)
		{
			reads.push_back(MakeRead(file, 0u, {}, tagOf(group)));
		}
		else
		{
			offsets[group] = uint64(BigGroups) * BigBytes + uint64(group - EmptyGroup - 1u) * SmallBytes;
			destination.assign(SmallBytes, 0u);
			reads.push_back(MakeRead(file, offsets[group], destination, tagOf(group)));
		}
		groupEnds.push_back(static_cast<uint32>(reads.size()));
	}

	const HIoBatch batch = backend->Issue(reads, groupEnds, platform::EIoPriority::Low, sink);
	// Right away: groups 32..39 by one masked cancel (the low three bits free), 41, 43, 45 and 47 one by one.
	backend->Cancel(~0ull ^ 7ull, tagOf(32u));
	for (const uint32 group : { 41u, 43u, 45u, 47u })
	{
		backend->Cancel(~0ull, tagOf(group));
	}
	// While the sink holds its first call: groups 20..23, likely on the queue, and the last twelve, which cannot have been
	// enqueued yet - 8432, 8434, 8436 and 8438 one by one, 8440..8447 by one masked cancel.
	const std::vector<uint32> firstCall = sink.WaitUntilHeld();
	ASSERT_FALSE(firstCall.empty()) << "no group was reported";
	for (uint32 group = 20u; group < 24u; ++group)
	{
		backend->Cancel(~0ull, tagOf(group));
	}
	for (const uint32 group : { 8432u, 8434u, 8436u, 8438u })
	{
		backend->Cancel(~0ull, tagOf(group));
	}
	backend->Cancel(~0ull ^ 7ull, tagOf(8440u));
	// A cancel of a tag no read carries changes nothing.
	backend->Cancel(~0ull, (Epoch + 1u) << 32u);
	sink.Release();

	ASSERT_TRUE(sink.WaitFor(Groups)) << sink.GetCount() << " of " << Groups << " reported";
	// Everything settles - the last statuses, any error event and its record - and then some.
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	EXPECT_EQ(backend->GetStats().GroupsInFlight, 0u);
	std::this_thread::sleep_for(std::chrono::milliseconds(50));

	const std::vector<CRecordingSink::SReport> reports = sink.GetReports();
	ASSERT_EQ(reports.size(), Groups);
	const auto isCancelledAtOnce = [] (uint32 Group) { return (Group >= 32u && Group < 40u) || (Group > 40u && Group < BigGroups && Group % 2u == 1u); };
	const auto isCancelledWhileHeld = [] (uint32 Group) { return (Group >= 20u && Group < 24u) || (Group >= 8432u && (Group >= 8440u || Group % 2u == 0u)); };
	const auto wasReportedFirst = [&] (uint32 Group) { return std::find(firstCall.begin(), firstCall.end(), Group) != firstCall.end(); };
	std::vector<uint8> seen(Groups, 0u);
	uint32 othersFailed = 0u;        // groups no cancel matched: each must succeed with its bytes
	uint32 othersWrong = 0u;
	uint32 firstBadOther = Groups;
	uint32 cancelledFailed = 0u;
	uint32 decidedExactly = 0u;      // cancelled groups that were not reported when their cancel returned
	uint32 cancelledLanded = 0u;
	for (const CRecordingSink::SReport& report : reports)
	{
		const uint32 group = report.Status.Group;
		ASSERT_EQ(report.Batch, batch.Value);
		ASSERT_LT(group, Groups);
		++seen[group];
		if (!isCancelledAtOnce(group) && !isCancelledWhileHeld(group))
		{
			othersFailed += report.Status.bFailed ? 1u : 0u;
			othersWrong += sink.BytesRight[group] ? 0u : 1u;
			if (report.Status.bFailed || !sink.BytesRight[group])
			{
				firstBadOther = std::min(firstBadOther, group);
			}
			continue;
		}
		if (!wasReportedFirst(group))
		{
			// Every cancel was made before the first call was released, and until then no other group was reported.
			EXPECT_TRUE(report.Status.bFailed) << "group " << group << " was not reported when its cancel returned";
			++decidedExactly;
		}
		else if (isCancelledWhileHeld(group))
		{
			EXPECT_FALSE(report.Status.bFailed) << "group " << group << " was reported before its cancel";
		}
		// A group cancelled at once and reported in the first call may have been decided before its cancel or after it.
		if (report.Status.bFailed)
		{
			++cancelledFailed;
			cancelledLanded += sink.BytesRight[group];
			EXPECT_EQ(report.Status.FirstFailure, firstReads[group]) << "group " << group;   // its first read: every read carries the tag
		}
		else
		{
			EXPECT_TRUE(sink.BytesRight[group]) << "group " << group;
		}
	}
	EXPECT_EQ(std::count(seen.begin(), seen.end(), uint8(1u)), Groups);
	EXPECT_EQ(othersFailed, 0u) << "first: group " << firstBadOther;
	EXPECT_EQ(othersWrong, 0u) << "first: group " << firstBadOther;
	// The last twelve at least: none of them was enqueued before the first report.
	EXPECT_GE(decidedExactly, 12u);
	const auto lateReportedFirst = std::count_if(firstCall.begin(), firstCall.end(), [] (uint32 Group) { return Group >= 20u && Group < 24u; });
	std::printf("[          ] the sink's first call held %zu group(s), %d of groups 20..23 among them; %u cancelled groups failed, %u of them "
		"not reported when their cancel returned, %u with their bytes landed anyway\n", firstCall.size(), static_cast<int>(lateReportedFirst),
		cancelledFailed, decidedExactly, cancelledLanded);

	// Every canary intact: nothing was written into any destination after its group was reported.
	uint32 changed = 0u;
	for (uint32 group = 0u; group < Groups; ++group)
	{
		const auto wrong = std::find_if(destinations[group].begin(), destinations[group].end(), [] (uint8 Byte) { return Byte != Canary; });
		if (wrong != destinations[group].end())
		{
			ADD_FAILURE() << "group " << group << " changed at byte " << (wrong - destinations[group].begin())
				<< " after it was reported";
			if (++changed == 10u)
			{
				break;
			}
		}
	}
	const platform::SIoBackendStats stats = backend->GetStats();
	EXPECT_EQ(stats.CancelCalls, 1u + 4u + 4u + 4u + 1u + 1u);
	EXPECT_EQ(stats.GroupsFailed, cancelledFailed);
	backend->CloseFile(file);
}

TEST_F(DirectStorageIoBackendTest, WithNoDeviceAttachedCpuDestinationsWorkAndAGpuDestinationFailsItsGroupAlone)
{
	// V12's unit half: a headless host attaches no device, and CPU destinations need none.
	std::unique_ptr<IIoBackend> backend = CreateBackend(GameDesc());
	ASSERT_NE(backend, nullptr);
	backend->AttachGpuDevice(nullptr);
	const HIoFile file = Open(*backend, WriteTestFile("Без пристрою 无设备.bin", 66u, 10000u));
	ASSERT_TRUE(file.IsValid());

	std::vector<uint8> first(4000u, 0xCDu);
	std::vector<uint8> second(6000u, 0xCDu);
	std::vector<uint8> untouched(64u, 0xABu);
	SIoRead gpu = MakeRead(file, 0u, untouched);
	gpu.Memory = nullptr;
	int fakeResource = 0;
	gpu.NativeResource = &fakeResource;   // never dereferenced: the group is refused before any I/O
	const SIoRead reads[] = { MakeRead(file, 0u, first), gpu, MakeRead(file, 4000u, second) };
	const uint32 groupEnds[] = { 1u, 2u, 3u };
	CSink sink;
	const HIoBatch batch = backend->Issue(reads, groupEnds, platform::EIoPriority::High, sink);
	ASSERT_TRUE(sink.WaitFor(3u));
	std::vector<CRecordingSink::SReport> reports = sink.GetReports();
	std::sort(reports.begin(), reports.end(), [] (const auto& A, const auto& B) { return A.Status.Group < B.Status.Group; });
	ASSERT_EQ(reports.size(), 3u);
	EXPECT_FALSE(reports[0].Status.bFailed);
	EXPECT_TRUE(reports[1].Status.bFailed);
	EXPECT_EQ(reports[1].Status.FirstFailure, 1u);
	EXPECT_FALSE(reports[2].Status.bFailed);
	EXPECT_EQ(reports[0].Batch, batch.Value);
	EXPECT_EQ(FindWrongByte(first, 66u, 0u), first.size());
	EXPECT_EQ(FindWrongByte(second, 66u, 4000u), second.size());
	EXPECT_EQ(untouched, std::vector<uint8>(64u, 0xABu));

	// The device is only stored in M6 (decision 10): CPU reads go on as before with one attached, and after it is gone.
	int fakeDevice = 0;
	backend->AttachGpuDevice(&fakeDevice);
	std::vector<uint8> again(10000u, 0xCDu);
	const SIoRead read[] = { MakeRead(file, 0u, again) };
	const uint32 end[] = { 1u };
	CSink attachedSink;
	backend->Issue(read, end, platform::EIoPriority::Realtime, attachedSink);
	ASSERT_TRUE(attachedSink.WaitFor(1u));
	EXPECT_FALSE(attachedSink.GetReports()[0].Status.bFailed);
	EXPECT_EQ(FindWrongByte(again, 66u, 0u), again.size());
	backend->AttachGpuDevice(nullptr);
	platform::SNativeFence fence;
	EXPECT_FALSE(backend->GetGpuFence(batch, fence));   // no GPU batches until M8
	backend->CloseFile(file);
}

TEST(DirectStorageIoBackendConfiguration, GpuDecompressionOffSetsDisableGpuDecompressionAndADevHostBuffersItsFiles)
{
	// Every field of the configuration the backend applies before the factory, for each switch it reads (decision 18):
	// telemetry always off; GpuDecompression=Off -> DisableGpuDecompression; a dev host -> ForceFileBuffering with the
	// DisableBypassIO DirectStorage requires for it; the rest DirectStorage's defaults.
	const auto describe = [] (bool bDevHost, bool bDisableGpuDecompression)
	{
		platform::SIoBackendDesc desc;
		desc.bDevHost = bDevHost;
		desc.bDisableGpuDecompression = bDisableGpuDecompression;
		return platform::DescribeDirectStorageConfiguration(desc);
	};
	EXPECT_EQ(describe(false, false), FStringView("NumSubmitThreads=0 NumBuiltInCpuDecompressionThreads=0 ForceMappingLayer=0 "
		"DisableBypassIO=0 DisableTelemetry=1 DisableGpuDecompressionMetacommand=0 DisableGpuDecompression=0 ForceFileBuffering=0"));
	EXPECT_EQ(describe(false, true), FStringView("NumSubmitThreads=0 NumBuiltInCpuDecompressionThreads=0 ForceMappingLayer=0 "
		"DisableBypassIO=0 DisableTelemetry=1 DisableGpuDecompressionMetacommand=0 DisableGpuDecompression=1 ForceFileBuffering=0"));
	EXPECT_EQ(describe(true, false), FStringView("NumSubmitThreads=0 NumBuiltInCpuDecompressionThreads=0 ForceMappingLayer=0 "
		"DisableBypassIO=1 DisableTelemetry=1 DisableGpuDecompressionMetacommand=0 DisableGpuDecompression=0 ForceFileBuffering=1"));
	EXPECT_EQ(describe(true, true), FStringView("NumSubmitThreads=0 NumBuiltInCpuDecompressionThreads=0 ForceMappingLayer=0 "
		"DisableBypassIO=1 DisableTelemetry=1 DisableGpuDecompressionMetacommand=0 DisableGpuDecompression=1 ForceFileBuffering=1"));
}


namespace
{
constexpr FStringLiteral LayoutChildMode = "dstorage-layout";
constexpr FStringLiteral EntryPointChildMode = "dstorage-entry-point";

// A sink one group long that a thread can wait on: the children's.
class COneGroupSink final : public platform::IIoCompletionSink
{
public:
	void OnGroupsComplete (HIoBatch /*Batch*/, std::span<const SIoGroupStatus> Groups) override
	{
		const std::lock_guard lock(Mutex);
		for (const SIoGroupStatus& status : Groups)
		{
			bFailed |= status.bFailed;
			++Reported;
		}
		Changed.notify_all();
	}

	// True once a group was reported within Timeout.
	bool Wait (std::chrono::milliseconds Timeout)
	{
		std::unique_lock lock(Mutex);
		return Changed.wait_for(lock, Timeout, [&] { return Reported != 0u; });
	}

	std::mutex Mutex;
	std::condition_variable Changed;
	uint32 Reported = 0u;
	bool bFailed = false;
};

void WriteOutput (const FString& Text)
{
	std::fwrite(Text.GetData(), 1u, Text.Len(), stdout);
	std::fflush(stdout);
}

/**
 * The layout proof's child (decision 18): a fresh process creates the backend - through the host factory, or over the
 * runtime directory given - opens File, reads its first Size bytes, checks they are file Seed's and prints which
 * dstorage.dll and dstoragecore.dll it has mapped: "dstorage=<path>", "dstoragecore=<path>", "read=ok|failed|wrong".
 * The platform log is verbose, so its standard error holds the backend's start-up line naming its core. Arguments:
 * <file> <seed> <size> [<runtime directory>].
 */
int RunLayoutChild (std::span<const FString> Arguments)
{
	if (Arguments.size() < 3u)
	{
		return 2;
	}
	log::SetMinLevel(log::Platform, log::ELevel::Verbose);
	FString error;
	std::unique_ptr<IIoBackend> backend = Arguments.size() > 3u
		? platform::CreateDirectStorageIoBackend(GameDesc(), Arguments[3].ToPath(), &error)
		: platform::CreateHostIoBackend(GameDesc(), &error);
	FStringView read = "failed";
	if (backend != nullptr)
	{
		const uint64 seed = Arguments[1].View().ToUInt64().value_or(0u);
		const uint32 size = Arguments[2].View().ToUInt32().value_or(0u);
		const HIoFile file = backend->OpenFile(Arguments[0], &error);
		std::vector<uint8> bytes(size, 0xCDu);
		if (file.IsValid())
		{
			const SIoRead reads[] = { MakeRead(file, 0u, bytes) };
			const uint32 groupEnds[] = { 1u };
			COneGroupSink sink;
			backend->Issue(reads, groupEnds, platform::EIoPriority::Normal, sink);
			if (sink.Wait(std::chrono::seconds(20)) && !sink.bFailed)
			{
				read = FindWrongByte(bytes, seed, 0u) == bytes.size() ? FStringView("ok") : FStringView("wrong");
			}
			backend->CloseFile(file);
		}
	}
	WriteOutput(FString::Format("dstorage={}\ndstoragecore={}\nread={}\nerror={}\n", FString::FromPath(platform::GetLoadedModulePath("dstorage.dll")),
		FString::FromPath(platform::GetLoadedModulePath("dstoragecore.dll")), read, error));
	return read == FStringView("ok") ? 0 : 1;
}

// A child that creates the backend over a runtime directory whose dstorage.dll is no DirectStorage runtime and prints
// the factory's message ("error=..."). Exit 0 when the factory refused. Arguments: <runtime directory>.
int RunEntryPointChild (std::span<const FString> Arguments)
{
	if (Arguments.size() != 1u)
	{
		return 2;
	}
	FString error;
	const std::unique_ptr<IIoBackend> backend = platform::CreateDirectStorageIoBackend(DevHostDesc(), Arguments[0].ToPath(), &error);
	WriteOutput(FString::Format("error={}\n", error));
	return backend == nullptr ? 0 : 1;
}

const bool bLayoutChildRegistered = test::RegisterChildMode(LayoutChildMode, &RunLayoutChild);
const bool bEntryPointChildRegistered = test::RegisterChildMode(EntryPointChildMode, &RunEntryPointChild);

// The value of "<Key>=" in a child's output, up to its line's end; empty without one.
FString OutputValue (FStringView Output, FStringView Key)
{
	for (const FStringView line : Output.Lines())
	{
		if (line.StartsWith(Key) && line.Len() > Key.Len() && line[Key.Len()] == '=')
		{
			return FString(line.RightChop(Key.Len() + 1u).TrimEnd());
		}
	}
	return {};
}

bool IsSameFile (const std::filesystem::path& A, const std::filesystem::path& B)
{
	std::error_code ec;
	return !A.empty() && !B.empty() && std::filesystem::equivalent(A, B, ec) && !ec;
}

bool IsDirectStorageRuntime (FStringView FileName)
{
	const FString lower = FString(FileName).ToLower();
	return lower == FStringView("dstorage.dll") || lower == FStringView("dstoragecore.dll");
}

// The DLL names an image imports - its import table, and its delay-load table as "delay-load <name>" - read from the
// file; nullopt when the file is no PE32+ image this reader understands.
std::optional<std::vector<FString>> ReadImportedModules (const std::filesystem::path& Image)
{
	platform::CBlockingFileReader reader;
	if (!reader.Open(Image))
	{
		return std::nullopt;
	}
	const auto readAt = [&] (uint64 Offset, void* Out, size_t Size)
	{
		return Offset + Size <= reader.GetSize() && reader.ReadExactAt(Offset, std::span<uint8>(static_cast<uint8*>(Out), Size));
	};
	IMAGE_DOS_HEADER dos {};
	IMAGE_NT_HEADERS64 nt {};
	if (!readAt(0u, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0
		|| !readAt(static_cast<uint64>(dos.e_lfanew), &nt, sizeof(nt)) || nt.Signature != IMAGE_NT_SIGNATURE
		|| nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
	{
		return std::nullopt;
	}
	std::vector<IMAGE_SECTION_HEADER> sections(nt.FileHeader.NumberOfSections);
	const uint64 sectionTable = static_cast<uint64>(dos.e_lfanew) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
	if (!sections.empty() && !readAt(sectionTable, sections.data(), sections.size() * sizeof(IMAGE_SECTION_HEADER)))
	{
		return std::nullopt;
	}
	const auto toOffset = [&] (uint32 Rva) -> std::optional<uint64>
	{
		for (const IMAGE_SECTION_HEADER& section : sections)
		{
			const uint32 size = std::max<uint32>(section.Misc.VirtualSize, section.SizeOfRawData);
			if (Rva >= section.VirtualAddress && Rva < section.VirtualAddress + size)
			{
				return uint64(section.PointerToRawData) + (Rva - section.VirtualAddress);
			}
		}
		return std::nullopt;
	};
	const auto readName = [&] (uint32 Rva) -> std::optional<FString>
	{
		const std::optional<uint64> offset = toOffset(Rva);
		if (!offset || *offset >= reader.GetSize())
		{
			return std::nullopt;
		}
		char name[260] {};
		if (!readAt(*offset, name, static_cast<size_t>(std::min<uint64>(sizeof(name) - 1u, reader.GetSize() - *offset))))
		{
			return std::nullopt;
		}
		return FString(FStringView(name, static_cast<uint32>(std::strlen(name))));
	};

	std::vector<FString> modules;
	const IMAGE_DATA_DIRECTORY& imports = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (imports.VirtualAddress != 0u)
	{
		const std::optional<uint64> offset = toOffset(imports.VirtualAddress);
		if (!offset)
		{
			return std::nullopt;
		}
		for (uint64 at = *offset;; at += sizeof(IMAGE_IMPORT_DESCRIPTOR))
		{
			IMAGE_IMPORT_DESCRIPTOR descriptor {};
			if (!readAt(at, &descriptor, sizeof(descriptor)))
			{
				return std::nullopt;
			}
			if (descriptor.Name == 0u)
			{
				break;
			}
			const std::optional<FString> name = readName(descriptor.Name);
			if (!name)
			{
				return std::nullopt;
			}
			modules.push_back(*name);
		}
	}
	const IMAGE_DATA_DIRECTORY& delayed = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
	if (delayed.VirtualAddress != 0u)
	{
		const std::optional<uint64> offset = toOffset(delayed.VirtualAddress);
		if (!offset)
		{
			return std::nullopt;
		}
		for (uint64 at = *offset;; at += sizeof(IMAGE_DELAYLOAD_DESCRIPTOR))
		{
			IMAGE_DELAYLOAD_DESCRIPTOR descriptor {};
			if (!readAt(at, &descriptor, sizeof(descriptor)))
			{
				return std::nullopt;
			}
			if (descriptor.DllNameRVA == 0u)
			{
				break;
			}
			// Every MSVC link writes RVA-based descriptors; an old VA-based one holds an address.
			const uint32 rva = descriptor.Attributes.RvaBased ? descriptor.DllNameRVA
				: static_cast<uint32>(descriptor.DllNameRVA - nt.OptionalHeader.ImageBase);
			const std::optional<FString> name = readName(rva);
			if (!name)
			{
				return std::nullopt;
			}
			modules.push_back(FString("delay-load ") + *name);
		}
	}
	return modules;
}
}


TEST_F(DirectStorageIoBackendTest, AMissingRuntimeFailsWithAMessageNamingTheFileAndOneWithoutTheEntryPointNamesIt)
{
	// An empty directory, then one holding only dstoragecore.dll: either way dstorage.dll is missing, by its full path.
	const std::filesystem::path exeDir = platform::GetExecutablePath().parent_path();
	for (const bool bCoreOnly : { false, true })
	{
		const std::filesystem::path runtime = Dir / (bCoreOnly ? FStringView("Лише ядро 仅核心") : FStringView("Без рантайму 无运行时")).ToPath();
		std::error_code ec;
		ASSERT_TRUE(std::filesystem::create_directories(runtime, ec));
		if (bCoreOnly)
		{
			ASSERT_TRUE(std::filesystem::copy_file(exeDir / "dstoragecore.dll", runtime / "dstoragecore.dll", ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
		}
		FString error;
		EXPECT_EQ(platform::CreateDirectStorageIoBackend(DevHostDesc(), runtime, &error), nullptr);
		EXPECT_TRUE(error.Contains("cannot load the DirectStorage runtime")) << error.CStr();
		EXPECT_TRUE(error.Contains(FString::FromPath(runtime / "dstorage.dll"))) << error.CStr();
		EXPECT_TRUE(error.Contains("(126)")) << error.CStr();   // ERROR_MOD_NOT_FOUND
	}

	// A dstorage.dll that is another DLL (Core-TestModule, which links nothing of Core) has no entry point: named, in a
	// child process, so this one never maps a second module of that name.
	const std::filesystem::path impostor = Dir / FStringView("Самозванець 冒名").ToPath();
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::create_directories(impostor, ec));
	ASSERT_TRUE(std::filesystem::copy_file(test::GetTestModulePath(), impostor / "dstorage.dll", ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	const FString arguments[] = { FString(test::ChildModeSwitch) + EntryPointChildMode, FString::FromPath(impostor) };
	const test::SProcessResult child = test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(60));
	ASSERT_EQ(child.ExitCode, 0) << child.Output.CStr() << child.Errors.CStr();
	const FString error = OutputValue(child.Output, "error");
	EXPECT_TRUE(error.Contains("has no entry point")) << error.CStr();
	EXPECT_TRUE(error.Contains("SetConfiguration1")) << error.CStr();
	EXPECT_TRUE(error.Contains(FString::FromPath(impostor / "dstorage.dll"))) << error.CStr();
}

TEST_F(DirectStorageIoBackendTest, TheRuntimeLoadsBesideTheExecutableAndItsCoreComesFromThereWhereverItsLoaderIs)
{
	// The layout proof (decision 18), in fresh processes. dstorage.dll maps DStorageCore.dll from System32 if Windows has
	// one, else from beside the executable - never from beside itself - so the runtime lives beside the executable, as
	// the prebuild copies it, and not in a DirectStorage/ subdirectory (where every entry point answered E_NOTIMPL). No
	// Windows this ran on shipped a core; where one does, it is expected as well as the executable's.
	const std::filesystem::path exeDir = platform::GetExecutablePath().parent_path();
	ASSERT_TRUE(std::filesystem::is_regular_file(exeDir / "dstorage.dll"));
	ASSERT_TRUE(std::filesystem::is_regular_file(exeDir / "dstoragecore.dll"));
	const FString file = WriteTestFile("Розкладка 布局.bin", 88u, 70000u);
	wchar_t systemDirectory[MAX_PATH + 1u] {};
	const UINT systemLength = GetSystemDirectoryW(systemDirectory, MAX_PATH + 1u);
	std::error_code ec;
	const std::filesystem::path systemCore = systemLength != 0u && systemLength <= MAX_PATH
		? std::filesystem::path(systemDirectory) / L"dstoragecore.dll" : std::filesystem::path();
	const bool bSystemCore = !systemCore.empty() && std::filesystem::is_regular_file(systemCore, ec);
	const auto isExpectedCore = [&] (const FString& Core)
	{
		return IsSameFile(Core.ToPath(), exeDir / "dstoragecore.dll") || (bSystemCore && IsSameFile(Core.ToPath(), systemCore));
	};

	// The host's way: both from beside the executable (or the core from System32), and a read through them lands.
	const FString hostArguments[] = { FString(test::ChildModeSwitch) + LayoutChildMode, file, "88", "70000" };
	const test::SProcessResult host = test::RunProcess(platform::GetExecutablePath(), hostArguments, {}, std::chrono::seconds(60));
	EXPECT_EQ(host.ExitCode, 0) << host.Output.CStr() << host.Errors.CStr();
	EXPECT_EQ(OutputValue(host.Output, "read"), FStringView("ok")) << host.Output.CStr();
	const FString hostRuntime = OutputValue(host.Output, "dstorage");
	const FString hostCore = OutputValue(host.Output, "dstoragecore");
	EXPECT_TRUE(IsSameFile(hostRuntime.ToPath(), exeDir / "dstorage.dll")) << hostRuntime.CStr();
	EXPECT_TRUE(isExpectedCore(hostCore)) << hostCore.CStr();
	// The backend's start-up line names the core it runs, so a host log shows a core from System32.
	EXPECT_TRUE(host.Errors.Contains(FString::Format("with its core '{}'", hostCore))) << host.Errors.CStr();

	// dstorage.dll loaded from a directory that holds both DLLs: its core still comes from beside the executable (or from
	// System32), never from beside its loader.
	const std::filesystem::path elsewhere = Dir / FStringView("Деінде 别处").ToPath();
	ASSERT_TRUE(std::filesystem::create_directories(elsewhere, ec));
	ASSERT_TRUE(std::filesystem::copy_file(exeDir / "dstorage.dll", elsewhere / "dstorage.dll", ec));
	ASSERT_TRUE(std::filesystem::copy_file(exeDir / "dstoragecore.dll", elsewhere / "dstoragecore.dll", ec));
	const FString elsewhereArguments[] = { FString(test::ChildModeSwitch) + LayoutChildMode, file, "88", "70000", FString::FromPath(elsewhere) };
	const test::SProcessResult other = test::RunProcess(platform::GetExecutablePath(), elsewhereArguments, {}, std::chrono::seconds(60));
	EXPECT_EQ(other.ExitCode, 0) << other.Output.CStr() << other.Errors.CStr();
	const FString otherRuntime = OutputValue(other.Output, "dstorage");
	const FString otherCore = OutputValue(other.Output, "dstoragecore");
	EXPECT_TRUE(IsSameFile(otherRuntime.ToPath(), elsewhere / "dstorage.dll")) << otherRuntime.CStr();
	EXPECT_TRUE(isExpectedCore(otherCore)) << otherCore.CStr() << " (not the one beside its loader)";
	EXPECT_FALSE(IsSameFile(otherCore.ToPath(), elsewhere / "dstoragecore.dll")) << otherCore.CStr();
	std::printf("[          ] host: dstorage=%s dstoragecore=%s\n[          ] runtime elsewhere: dstorage=%s dstoragecore=%s\n"
		"[          ] System32: %s\n", hostRuntime.CStr(), hostCore.CStr(), otherRuntime.CStr(), otherCore.CStr(),
		bSystemCore ? FString::FromPath(systemCore).CStr() : "no dstoragecore.dll");
}

TEST_F(DirectStorageIoBackendTest, ADirectStorageHandleSharesOnlyReadingSoItBlocksAReplaceOrDeleteUntilItCloses)
{
	// The share mode (decision 18 / D6b). The DDC shares its files lock-free: another writer replaces a value file
	// atomically (ReplaceFileAtomic) and a miss deletes its record's files (DeleteRecord) while a reader may hold them,
	// which works with A6's CBlockingFileReader (it shares read, write and delete). A DirectStorage handle, buffered (a
	// dev host) or not, shares reading only: while it is open neither a delete nor a replace gets the file, and once the
	// backend closed it both go through at once. So the dispatcher closes a DDC file as soon as no group reads it (its
	// cross-batch LRU is for loose cooked chunks, which nothing replaces), which DdcFilesTheDispatcherReads... below
	// proves end to end.
	for (const platform::SIoBackendDesc& desc : { DevHostDesc(), GameDesc() })
	{
		SCOPED_TRACE(desc.bDevHost ? "dev host" : "game");
		std::unique_ptr<IIoBackend> backend = CreateBackend(desc);
		ASSERT_NE(backend, nullptr);
		const FString path = WriteTestFile("Спільний 共享.val", 55u, 65536u);
		const HIoFile file = Open(*backend, path);
		ASSERT_TRUE(file.IsValid());
		const std::filesystem::path win32 = path.ToPath();
		// Which access another opener gets beside the DirectStorage handle, sharing everything itself (no retries).
		const auto canOpen = [&] (DWORD Access)
		{
			const HANDLE handle = CreateFileW(win32.c_str(), Access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL, nullptr);
			const DWORD error = handle == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
			if (handle != INVALID_HANDLE_VALUE)
			{
				CloseHandle(handle);
			}
			return error;
		};
		EXPECT_EQ(canOpen(GENERIC_READ), DWORD(ERROR_SUCCESS));
		EXPECT_EQ(canOpen(GENERIC_WRITE), DWORD(ERROR_SHARING_VIOLATION));
		EXPECT_EQ(canOpen(DELETE), DWORD(ERROR_SHARING_VIOLATION));

		// Closed, it blocks nothing: the replace and the delete go through without ReplaceFileAtomic's retries.
		backend->CloseFile(file);
		const auto start = std::chrono::steady_clock::now();
		FString error;
		EXPECT_TRUE(platform::WriteFileAtomic(win32, FileBytes(77u, 65536u), true, &error)) << error.CStr();
		EXPECT_EQ(platform::ReadFileBytes(win32), std::optional<std::vector<uint8>>(FileBytes(77u, 65536u)));
		EXPECT_TRUE(platform::RemoveFile(win32, &error)) << error.CStr();
		EXPECT_FALSE(std::filesystem::exists(win32));
		EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(500));
	}
}

TEST(DirectStorageIoBackendImages, NoImageImportsTheDirectStorageRuntime)
{
	// Decision 18: nothing links dstorage.lib and nothing delay-loads it, so no process maps the runtime unless it creates
	// the backend - AssetTool (through Core.dll in Debug and Development) included. Every image beside this executable
	// (Core.dll in Debug and Development; this monolithic Core-Test, which holds the backend, and the Launcher in
	// Release) and the Release game executables of the frozen templates, when built.
	const std::filesystem::path exeDir = platform::GetExecutablePath().parent_path();
	std::vector<std::filesystem::path> images;
	const auto addImages = [&] (const std::filesystem::path& Directory)
	{
		std::error_code ec;
		for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(Directory, ec))
		{
			const FString extension = FString::FromPath(entry.path().extension()).ToLower();
			if (entry.is_regular_file(ec) && (extension == FStringView(".exe") || extension == FStringView(".dll"))
				&& !IsDirectStorageRuntime(FString::FromPath(entry.path().filename())))
			{
				images.push_back(entry.path());
			}
		}
	};
	addImages(exeDir);
	std::error_code ec;
	const std::filesystem::path frozen = exeDir.parent_path().parent_path() / "Intermediate" / "FrozenTemplates";
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(frozen, ec))
	{
		if (const std::filesystem::path binaries = entry.path() / "Binaries" / "Win64"; std::filesystem::is_directory(binaries, ec))
		{
			addImages(binaries);
		}
	}
	// The image the backend is compiled into is one of them.
	HMODULE backendModule = nullptr;
	ASSERT_TRUE(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(&platform::CreateHostIoBackend), &backendModule));
	const std::filesystem::path backendImage = platform::GetModulePath(backendModule);
	ASSERT_FALSE(backendImage.empty());
	EXPECT_NE(std::find_if(images.begin(), images.end(), [&] (const auto& Image) { return IsSameFile(Image, backendImage); }), images.end())
		<< FString::FromPath(backendImage).CStr();

	uint32 checked = 0u;
	for (const std::filesystem::path& image : images)
	{
		const std::optional<std::vector<FString>> modules = ReadImportedModules(image);
		ASSERT_TRUE(modules.has_value()) << FString::FromPath(image).CStr();
		// The reader finds what every image imports, so it is reading the tables.
		EXPECT_NE(std::find_if(modules->begin(), modules->end(), [] (const FString& Name) { return Name.ToLower() == FStringView("kernel32.dll"); }),
			modules->end()) << FString::FromPath(image).CStr();
		for (const FString& module : *modules)
		{
			const FStringView name = module.View().StartsWith("delay-load ") ? module.View().RightChop(11u) : module.View();
			EXPECT_FALSE(IsDirectStorageRuntime(name)) << FString::FromPath(image).CStr() << " imports " << module.CStr();
		}
		++checked;
	}
	std::printf("[          ] %u images checked (the backend's: %s), none imports dstorage.dll or dstoragecore.dll\n", checked,
		FString::FromPath(backendImage.filename()).CStr());
}

TEST_F(DirectStorageIoBackendTest, AssetToolStartsInADirectoryWithoutTheDirectStorageRuntime)
{
#if FRT_BUILD_RELEASE
	GTEST_SKIP() << "Release builds no AssetTool";
#else
	// AssetTool beside this executable, with every DLL it could need - all of this directory's but the runtime's two -
	// linked into a directory of its own beside Binaries/Win64 (the same depth, so it finds the engine as it would).
	const std::filesystem::path exeDir = platform::GetExecutablePath().parent_path();
	const FString stem = FString::FromPath(platform::GetExecutablePath().stem());
	const std::filesystem::path assetTool = exeDir / ("AssetTool" + FString(stem.View().RightChop(FStringView("Core-Test").Len())) + ".exe").ToPath();
	ASSERT_TRUE(std::filesystem::is_regular_file(assetTool)) << FString::FromPath(assetTool).CStr();
	const std::filesystem::path bare = exeDir.parent_path() / FString::Format("FRT Без DirectStorage 无 {}", GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(bare, ec);
	ASSERT_TRUE(std::filesystem::create_directories(bare, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	struct SRemove
	{
		std::filesystem::path Dir;
		~SRemove () { std::error_code error; std::filesystem::remove_all(Dir, error); }
	} remove { bare };

	// Hard links (one volume), else copies.
	const auto place = [&] (const std::filesystem::path& Source)
	{
		const std::filesystem::path target = bare / Source.filename();
		std::error_code error;
		std::filesystem::create_hard_link(Source, target, error);
		if (error)
		{
			std::filesystem::copy_file(Source, target, error);
		}
		return !error;
	};
	ASSERT_TRUE(place(assetTool));
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(exeDir, ec))
	{
		const FString name = FString::FromPath(entry.path().filename());
		if (entry.is_regular_file(ec) && FString::FromPath(entry.path().extension()).ToLower() == FStringView(".dll") && !IsDirectStorageRuntime(name))
		{
			ASSERT_TRUE(place(entry.path())) << name.CStr();
		}
	}
	ASSERT_FALSE(std::filesystem::exists(bare / "dstorage.dll"));
	ASSERT_FALSE(std::filesystem::exists(bare / "dstoragecore.dll"));
	ASSERT_FALSE(std::filesystem::exists(bare / "DirectStorage"));

	const FString arguments[] = { FString("-Run=Help") };
	const test::SProcessResult help = test::RunProcess(bare / assetTool.filename(), arguments, {}, std::chrono::seconds(60));
	EXPECT_EQ(help.ExitCode, 0) << help.Output.CStr() << help.Errors.CStr();
	EXPECT_TRUE(help.Output.ToLower().Contains("newguid")) << help.Output.CStr();
#endif
}

TEST_F(DirectStorageIoBackendTest, DdcFilesTheDispatcherReadsThroughDirectStorageCloseOnceTheirGroupsReportedSoAReplaceAndADeleteGoThrough)
{
	// The share-mode finding's consequence (A6's dispatcher, the D6b follow-up): DirectStorage shares reading only, so
	// under CDdcChunkSource the dispatcher keeps no idle DDC file open - once a file's groups reported, its handle is
	// closed and the DDC can replace or delete the file at once - while with a backend that shares delete (the blocking
	// one) the files stay in the LRU for the next batch.
	const std::filesystem::path root = Dir / FStringView("Сховище 存储").ToPath();
	const assets::SAssetId64 assetsToLoad[2] = { assets::SAssetId64 { 0xD6B0000000000001ull }, assets::SAssetId64 { 0xD6B0000000000002ull } };
	const char* const files[2] = { "Values/d6/один.val", "Values/b0/два.val" };
	assets::CDdcChunkSource source(root);
	for (uint32 a = 0u; a < 2u; ++a)
	{
		const std::vector<uint8> bytes = FileBytes(100u + a, 5000u + a * 1000u);
		ASSERT_TRUE(platform::WriteFileBytes(root / FStringView(files[a]).ToPath(), bytes));
		assets::SDdcValueLocation location;
		location.File = files[a];
		location.StoredSize = static_cast<uint32>(bytes.size());
		location.RawSize = location.StoredSize;
		location.RawHash = hash::HashContent(bytes);
		ASSERT_TRUE(source.Publish(assetsToLoad[a], std::span<const assets::SDdcValueLocation>(&location, 1u)));
	}

	assets::CAssetHeap heap;
	jobs::SWorkerPoolDesc poolDesc;
	poolDesc.ThreadCount = 2u;
	poolDesc.Name = "FRT DsTest";
	jobs::CWorkerPool pool(poolDesc);
	// Loads both assets through a dispatcher over Backend; returns how many files the backend still holds open after.
	const auto load = [&] (IIoBackend& Backend, uint32 LoadEpoch) -> uint64
	{
		std::vector<assets::SIoGroupResult> results;
		{
			assets::CIoDispatcher dispatcher(Backend, source, pool, &heap);
			assets::CIoBatch batch = dispatcher.NewBatch(assets::ELoadPriority::Normal);
			for (uint32 a = 0u; a < 2u; ++a)
			{
				batch.Add(assets::SIoChunkId::Make(assetsToLoad[a], 0u, assets::EIoChunkKind::Header), {}, assets::HAsset { a + 1u, 1u }, LoadEpoch);
			}
			EXPECT_EQ(batch.Issue(), 2u);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while (!dispatcher.IsIdle() || results.size() < 2u)
			{
				pool.PumpCompletions();
				dispatcher.DrainCompletions([&] (assets::SIoGroupResult& Result) { results.push_back(std::move(Result)); });
				if (std::chrono::steady_clock::now() > deadline)
				{
					ADD_FAILURE() << "the dispatcher did not finish";
					break;
				}
				pool.WaitForCompletions(0.002);
			}
			EXPECT_EQ(results.size(), 2u);
			for (const assets::SIoGroupResult& result : results)
			{
				EXPECT_FALSE(result.bFailed) << result.Error.CStr();
				const uint32 a = result.Slot.Index - 1u;
				if (result.Chunks.size() != 1u)
				{
					ADD_FAILURE() << "asset " << a << " has " << result.Chunks.size() << " chunks";
					continue;
				}
				const std::span<const uint8> bytes(static_cast<const uint8*>(result.Chunks[0].Block.GetData()), result.Chunks[0].StoredSize);
				EXPECT_EQ(std::vector<uint8>(bytes.begin(), bytes.end()), FileBytes(100u + a, 5000u + a * 1000u)) << "asset " << a;
			}
			EXPECT_EQ(dispatcher.GetStats().FilesOpen, Backend.GetStats().FilesOpen);
			results.clear();
			const uint64 open = Backend.GetStats().FilesOpen;
			if (open != 0u)
			{
				return open;   // the dispatcher closes them as it goes
			}
			// Nothing holds the files: the DDC's own writes go through at once.
			const auto start = std::chrono::steady_clock::now();
			FString error;
			EXPECT_TRUE(platform::WriteFileAtomic(root / FStringView(files[0]).ToPath(), FileBytes(100u, 5000u), true, &error)) << error.CStr();
			EXPECT_TRUE(platform::TouchFile(root / FStringView(files[1]).ToPath(), &error)) << error.CStr();
			EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(500));
		}
		return 0u;
	};

	{
		platform::CBlockingIoBackend blocking;
		EXPECT_EQ(load(blocking, 1u), 2u);   // shares delete: its files stay in the LRU
	}
	std::unique_ptr<IIoBackend> backend = CreateBackend(DevHostDesc());
	ASSERT_NE(backend, nullptr);
	EXPECT_EQ(load(*backend, 2u), 0u);
	// And a delete of a file the last load read goes through at once too.
	FString error;
	EXPECT_TRUE(platform::RemoveFile(root / FStringView(files[1]).ToPath(), &error)) << error.CStr();
	EXPECT_EQ(heap.GetTotal().Blocks, 0u);
}

TEST_F(DirectStorageIoBackendTest, AValueLongerThanTheStagingBufferIsReadThroughTheDispatcherInPiecesTheBufferHolds)
{
	// DirectStorage fails a read its staging buffer ([Assets] IoStagingMB) cannot hold, and under CDdcChunkSource the
	// manager takes a failed group for a DDC miss that deletes and rebuilds the record, then fails the load (LOAD001;
	// LOAD003 in a package). So the backend reports the smaller of its staging buffer and MaxIoRequestBytes as its largest
	// read, and the dispatcher reads a longer value in pieces of that size: 3 MiB + 4097 bytes through a 1 MiB buffer
	// (four reads), and 17 MiB + 1 byte through a 17 MiB one, capped at 16 MiB (two reads), every byte in place.
	struct SCase
	{
		uint32 StagingMB;
		uint32 Bytes;
		uint32 MaxRead;
		uint32 Reads;
	};
	const SCase cases[] = { { 1u, (3u << 20u) + 4097u, 1u << 20u, 4u }, { 17u, (17u << 20u) + 1u, platform::MaxIoRequestBytes, 2u } };
	const std::filesystem::path root = Dir / FStringView("Сховище 存储").ToPath();
	assets::CAssetHeap heap;
	jobs::SWorkerPoolDesc poolDesc;
	poolDesc.ThreadCount = 2u;
	poolDesc.Name = "FRT DsTest";
	jobs::CWorkerPool pool(poolDesc);
	for (uint32 c = 0u; c < std::size(cases); ++c)
	{
		const SCase& test = cases[c];
		SCOPED_TRACE(FString::Format("IoStagingMB={}, a value of {} bytes", test.StagingMB, test.Bytes).CStr());
		const assets::SAssetId64 asset { 0xD6B0000000000010ull + c };
		const FString file = FString::Format("Values/d6/{:02x}/великий 大.val", c);
		const std::vector<uint8> bytes = FileBytes(200u + c, test.Bytes);
		ASSERT_TRUE(platform::WriteFileBytes(root / file.ToPath(), bytes));
		assets::CDdcChunkSource source(root);
		assets::SDdcValueLocation location;
		location.File = file;
		location.StoredSize = test.Bytes;
		location.RawSize = test.Bytes;
		location.RawHash = hash::HashContent(bytes);
		ASSERT_TRUE(source.Publish(asset, std::span<const assets::SDdcValueLocation>(&location, 1u)));

		platform::SIoBackendDesc desc = DevHostDesc();
		desc.StagingMB = test.StagingMB;
		std::unique_ptr<IIoBackend> backend = CreateBackend(desc);
		ASSERT_NE(backend, nullptr);
		EXPECT_EQ(backend->GetMaxReadBytes(), test.MaxRead);
		std::vector<assets::SIoGroupResult> results;
		{
			assets::CIoDispatcher dispatcher(*backend, source, pool, &heap);
			assets::CIoBatch batch = dispatcher.NewBatch(assets::ELoadPriority::Normal);
			batch.Add(assets::SIoChunkId::Make(asset, 0u, assets::EIoChunkKind::Bulk), {}, assets::HAsset { 1u, 1u }, 1u);
			ASSERT_EQ(batch.Issue(), 1u);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while (!dispatcher.IsIdle() || results.empty())
			{
				pool.PumpCompletions();
				dispatcher.DrainCompletions([&] (assets::SIoGroupResult& Result) { results.push_back(std::move(Result)); });
				if (std::chrono::steady_clock::now() > deadline)
				{
					ADD_FAILURE() << "the dispatcher did not finish";
					break;
				}
				pool.WaitForCompletions(0.002);
			}
		}
		ASSERT_EQ(results.size(), 1u);
		ASSERT_FALSE(results[0].bFailed) << results[0].Error.CStr();
		ASSERT_EQ(results[0].Chunks.size(), 1u);
		const std::span<const uint8> read(static_cast<const uint8*>(results[0].Chunks[0].Block.GetData()), results[0].Chunks[0].StoredSize);
		EXPECT_EQ(read.size(), bytes.size());
		EXPECT_TRUE(std::equal(read.begin(), read.end(), bytes.begin(), bytes.end())) << "at byte " << FindWrongByte(read, 200u + c, 0u);
		const platform::SIoBackendStats stats = backend->GetStats();
		EXPECT_EQ(stats.ReadsIssued, test.Reads);
		EXPECT_EQ(stats.GroupsFailed, 0u);
		EXPECT_EQ(stats.BytesRead, test.Bytes);
		results.clear();
	}
	EXPECT_EQ(heap.GetTotal().Blocks, 0u);
}


// ---------------- Through the streamable manager (piece D6c) ----------------

namespace
{
using test::CFakeIoBackend;
using test::STestAssetTypes;

// The fixture's assets by number (asset n is test::TestId(n)): blobs 1..100; 101, whose decode fails; 102, which a
// request cancels at once; and the model-like closure 112 -> {111, 5, 6}, 111 -> {110, 4}, 110 -> {1, 2, 3}.
constexpr uint32 FixtureBlobs = 100u;
constexpr uint32 FailingBlob = 101u;
constexpr uint32 CancelledBlob = 102u;
constexpr uint32 ModelLeaf = 110u;
constexpr uint32 ModelMiddle = 111u;
constexpr uint32 ModelRoot = 112u;
// What the script publishes: blobs 1..100 and the three models (101 fails, 102 never loads).
constexpr uint32 FixturePublished = FixtureBlobs + 3u;
// The script's last frame.
constexpr uint64 ScriptFrames = 8u;

struct SFixtureAsset
{
	uint32 Number = 0u;
	assets::EAssetTypeIndex Type = STestAssetTypes::BlobIndex;
	std::vector<FString> Chunks;                       // raw bytes, the Header first
	assets::EChunkCodec Codec = assets::EChunkCodec::None;
	std::vector<uint32> HardDependencies;              // a model's, in its Header's order
	std::vector<assets::SDdcValueLocation> Locations;  // its values below the fixture's root, in chunk order
	uint64 Digest = 0u;                                // PayloadDigest of the payload it must load as
};

struct SManagerFixture
{
	std::filesystem::path Root;
	std::vector<SFixtureAsset> Assets;
	std::unordered_map<uint64, uint32> Numbers;   // id -> number
	uint32 Files = 0u;                            // written
	uint32 Reads = 0u;                            // chunks of every asset but the cancelled one: one read each per run

	[[nodiscard]] uint32 NumberOf (assets::SAssetId64 Id) const
	{
		const auto it = Numbers.find(Id.Value);
		return it != Numbers.end() ? it->second : 0u;
	}

	[[nodiscard]] const SFixtureAsset* Find (uint32 Number) const
	{
		const auto it = std::find_if(Assets.begin(), Assets.end(), [&] (const SFixtureAsset& Asset) { return Asset.Number == Number; });
		return it != Assets.end() ? &*it : nullptr;
	}
};

// XXH3-64 of a payload's canonical bytes: its text (a blob's chunks joined by '|', a model's Header), then for a model
// its hard dependencies' numbers in its order and whether every one had settled when it finalized.
uint64 PayloadDigest (FStringView Text, const std::vector<uint32>* HardDependencies, bool bSettled)
{
	FString canonical(Text);
	if (HardDependencies != nullptr)
	{
		canonical.Append("\nhard");
		for (const uint32 number : *HardDependencies)
		{
			canonical.AppendFormat(" {}", number);
		}
		canonical.AppendFormat("\nsettled {}", bSettled ? 1 : 0);
	}
	return hash::Xxh3_64(canonical.View());
}

// The digest of the payload Slot serves, read as Asset's type.
uint64 DigestOfSlot (const SManagerFixture& Fixture, const SFixtureAsset& Asset, assets::HAsset Slot)
{
	const auto* blob = static_cast<const test::STestBlob*>(assets::detail::GetPayload(Slot));
	if (blob == nullptr)
	{
		return 0u;
	}
	if (Asset.Type != STestAssetTypes::ModelIndex)
	{
		return PayloadDigest(blob->Text.View(), nullptr, true);
	}
	const auto* model = static_cast<const test::STestModel*>(blob);
	std::vector<uint32> dependencies;
	for (const assets::HAsset dependency : model->Deps)
	{
		dependencies.push_back(Fixture.NumberOf(assets::detail::GetSlotId(dependency)));
	}
	return PayloadDigest(blob->Text.View(), &dependencies, model->bDepsSettled);
}

// Count letters the seed decides.
FString Filler (uint64 Seed, uint32 Count)
{
	FString text;
	for (uint32 i = 0u; i < Count; ++i)
	{
		text += static_cast<char>('a' + test::FakeIoMix(Seed * 1000003u + i) % 26u);
	}
	return text;
}

bool WriteFixtureFile (const std::filesystem::path& Root, const FString& File, std::span<const uint8> Bytes)
{
	const std::filesystem::path path = Root / File.ToPath();
	std::error_code ec;
	std::filesystem::create_directories(path.parent_path(), ec);
	return platform::WriteFileBytes(path, Bytes);
}

/**
 * The manager-level runs' DDC values below Root, written there when bWriteFiles (the parent writes them, its children
 * only describe them). Blob n's Header is "blob n " and (37n mod 900) letters; every third has a bulk chunk too, every
 * fourth from 1 is zstd. Every fifth blob, 101, 102 and the models keep their values in one record file each (a 40-byte
 * header, then each value at a 16-byte boundary, as a record inlines small values); every other blob has one value file
 * per chunk, so a group may read two files. 132 files.
 */
SManagerFixture DescribeManagerFixture (const std::filesystem::path& Root, bool bWriteFiles)
{
	SManagerFixture fixture;
	fixture.Root = Root;
	for (uint32 n = 1u; n <= FixtureBlobs; ++n)
	{
		SFixtureAsset& asset = fixture.Assets.emplace_back();
		asset.Number = n;
		asset.Chunks.push_back(FString::Format("blob {} ", n) + Filler(n, (n * 37u) % 900u));
		if (n % 3u == 0u)
		{
			asset.Chunks.push_back(FString::Format("bulk {} ", n) + Filler(n + 7919u, 1u + (n * 53u) % 1500u));
		}
		asset.Codec = n % 4u == 1u ? assets::EChunkCodec::Zstd : assets::EChunkCodec::None;
	}
	fixture.Assets.push_back(SFixtureAsset { .Number = FailingBlob, .Chunks = { FString::Format("fail-decode {}", FailingBlob) } });
	fixture.Assets.push_back(SFixtureAsset { .Number = CancelledBlob,
		.Chunks = { FString::Format("blob {} ", CancelledBlob) + Filler(CancelledBlob, 64u) } });
	const std::pair<uint32, std::vector<uint32>> models[] = { { ModelLeaf, { 1u, 2u, 3u } }, { ModelMiddle, { ModelLeaf, 4u } },
		{ ModelRoot, { ModelMiddle, 5u, 6u } } };
	for (const auto& [number, dependencies] : models)
	{
		SFixtureAsset& asset = fixture.Assets.emplace_back();
		asset.Number = number;
		asset.Type = STestAssetTypes::ModelIndex;
		asset.HardDependencies = dependencies;
		FString header = FString::Format("model {}", number);
		for (const uint32 dependency : dependencies)
		{
			header.AppendFormat(" hard {}", test::TestGuid(dependency).ToString());
		}
		asset.Chunks.push_back(std::move(header));
	}

	for (SFixtureAsset& asset : fixture.Assets)
	{
		const assets::SAssetId64 id = test::TestId(asset.Number);
		fixture.Numbers.emplace(id.Value, asset.Number);
		const bool bRecord = asset.Number > FixtureBlobs || asset.Number % 5u == 0u;
		const uint64 folder = id.Value >> 56u;
		std::vector<uint8> record(40u, 0xEEu);
		FString text;
		for (uint32 chunk = 0u; chunk < asset.Chunks.size(); ++chunk)
		{
			const std::span<const uint8> raw = asset.Chunks[chunk].View().AsBytes();
			std::vector<uint8> stored(raw.begin(), raw.end());
			if (asset.Codec == assets::EChunkCodec::Zstd)
			{
				stored = compression::CompressZstd(raw);
			}
			assets::SDdcValueLocation& location = asset.Locations.emplace_back();
			location.StoredSize = static_cast<uint32>(stored.size());
			location.RawSize = static_cast<uint32>(raw.size());
			location.Codec = asset.Codec;
			location.RawHash = hash::HashContent(raw);
			if (bRecord)
			{
				record.resize((record.size() + 15u) & ~size_t(15u), 0xEEu);
				location.File = FString::Format("Records/{:02x}/{:016x} запис 记录.rec", folder, id.Value);
				location.Offset = record.size();
				record.insert(record.end(), stored.begin(), stored.end());
			}
			else
			{
				location.File = FString::Format("Values/{:02x}/{:016x}-{}.val", folder, id.Value, chunk);
				fixture.Files += !bWriteFiles || WriteFixtureFile(Root, location.File, stored) ? 1u : 0u;
			}
			if (chunk != 0u)
			{
				text += '|';
			}
			text += asset.Chunks[chunk].View();
			fixture.Reads += asset.Number != CancelledBlob ? 1u : 0u;
		}
		if (bRecord)
		{
			fixture.Files += !bWriteFiles || WriteFixtureFile(Root, asset.Locations[0].File, record) ? 1u : 0u;
		}
		asset.Digest = PayloadDigest(text.View(), asset.Type == STestAssetTypes::ModelIndex ? &asset.HardDependencies : nullptr, true);
	}
	return fixture;
}

/**
 * One run's streamable manager, as CStreamableTestWorld builds one but with the backend under the dispatcher chosen by
 * the run: its own heap, slot-table session, worker pool (4 workers), CDdcChunkSource over the fixture's files (published
 * again for each run), dispatcher, CFakeCatalog with every asset and hard edge, CFakeBuildProvider (a dev host's: every
 * value current, a failed read a miss it rebuilds) and the test asset types; deterministic mode at latency 0, as
 * [Automation] DeterministicStreaming sets it. The dispatcher reads through Backend directly, or through a CFakeIoBackend
 * that wraps it (Wrap).
 */
class CManagerRunWorld
{
public:
	CManagerRunWorld (const SManagerFixture& Fixture, IIoBackend& Backend, const CFakeIoBackend::SDesc* Wrap)
		: Fake(Wrap != nullptr ? std::make_unique<CFakeIoBackend>(*Wrap) : nullptr)
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT D6c" })
		, Source(Fixture.Root)
		, Dispatcher(Fake != nullptr ? static_cast<IIoBackend&>(*Fake) : Backend, Source, Pool, &Heap)
	{
		if (Fake != nullptr)
		{
			Fake->SetInner(&Backend);
		}
		for (const SFixtureAsset& asset : Fixture.Assets)
		{
			const assets::SAssetId64 id = test::TestId(asset.Number);
			bPublished = Source.Publish(id, asset.Locations) && bPublished;
			Catalog.Add(id, asset.Type, reflect::InvalidTypeId, FString::Format("/Project/D6c/{}", asset.Number).View());
			for (const uint32 dependency : asset.HardDependencies)
			{
				Catalog.AddHardDependency(id, test::TestId(dependency));
			}
		}
		Table.StartUp();
		assets::SStreamableDesc desc;
		desc.Catalog = &Catalog;
		desc.Dispatcher = &Dispatcher;
		desc.BuildProvider = &Provider;
		desc.AssetTypes = &Types.Registry;
		desc.WorkerPool = &Pool;
		desc.Heap = &Heap;
		Manager = std::make_unique<assets::CStreamableManager>(desc);
		Engine().SetDeterministic(true, 0u);
	}

	~CManagerRunWorld ()
	{
		ShutDown();
	}

	CManagerRunWorld (const CManagerRunWorld&) = delete;
	CManagerRunWorld& operator= (const CManagerRunWorld&) = delete;

	// CStreamableTestWorld's order: what the run holds released, every slot unloaded, the dispatcher drained, the pool's
	// work, the manager, the session. Idempotent.
	void ShutDown ()
	{
		if (!Manager)
		{
			return;
		}
		Handles.clear();
		Engine().UnloadAll();
		Dispatcher.DrainForBarrier();
		(void)Dispatcher.DrainCompletions([] (assets::SIoGroupResult&) {});
		Pool.CancelAllAndDrain();
		Manager.reset();
		(void)Dispatcher.DrainCompletions([] (assets::SIoGroupResult&) {});
		LeakedSlots = Table.ShutDown();
	}

	[[nodiscard]] assets::CStreamableManager& Get () { return *Manager; }
	[[nodiscard]] assets::CStreamableManager::CEngineAccess Engine () { return test::CStreamableTestAccess::Engine(*Manager); }

	// One frame: the full Pump with the next frame number.
	void Pump ()
	{
		++Frame;
		Engine().Pump(assets::SPumpParams { Frame, 1000.0 });
	}

	// Declared first, destroyed last: every block goes back into it. The fake comes before any destination (liveness).
	assets::CAssetHeap Heap;
	std::unique_ptr<CFakeIoBackend> Fake;
	assets::CSlotTable Table { 64u * 1024u };
	jobs::CWorkerPool Pool;
	assets::CDdcChunkSource Source;
	assets::CIoDispatcher Dispatcher;
	test::CFakeCatalog Catalog;
	test::CFakeBuildProvider Provider;
	STestAssetTypes Types;
	std::unique_ptr<assets::CStreamableManager> Manager;
	std::vector<assets::CStreamableHandle> Handles;
	uint64 Frame = 0u;
	uint32 LeakedSlots = 0u;
	bool bPublished = true;
};

// What one run of the script saw.
struct SManagerRun
{
	std::vector<FString> Sequence;    // "frame:asset:change:content version:payload digest", in GetChanges order
	uint32 Published = 0u;            // of the fixture's publishable assets
	uint32 Failed = 0u;               // of blob 101
	uint32 OtherChanges = 0u;         // anything else: must stay 0
	uint32 WrongPayloads = 0u;        // published payloads whose digest is not the fixture's
	FString FirstWrong;
	uint64 ReadFailures = 0u;         // the manager's ReadFailuresTotal: a raw-hash mismatch or a failed read, each a rebuild
	uint32 Rebuilds = 0u;             // the provider's ReportReadFailure calls
	uint64 DeterministicWaits = 0u;   // Pumps whose deterministic wait blocked
	uint32 IdleFilesOpen = 0u;        // the dispatcher's open files once every load settled
	uint64 BackendReads = 0u;         // reads the backend under the dispatcher (or under the fake) was issued in the run
	uint64 BackendFilesOpenAfter = 0u;
	std::vector<uint64> Orders;       // the fake's completion orders (wrapped runs)
	uint32 Violations = 0u;           // the fake's
	uint32 LeakedSlots = 0u;
	FString Problem;
};

/**
 * The script, over eight frames in deterministic mode: frame 0 requests blobs 1..30; frame 1 the model 112 (High; its
 * closure 111, 110 and blobs 1..6) and blobs 31..60 (Background); frame 2 blobs 61..100 and 101, and 102 in a request
 * cancelled at once, and releases the first request (7..30 go to the soft cache, 1..6 stay held through 112's); frame 3
 * requests 7..9 again (resident: complete at once, nothing published); then Pumps up to frame 8. Every change is
 * recorded with its frame, and every published payload's digest with it.
 */
SManagerRun RunManagerScript (const SManagerFixture& Fixture, IIoBackend& Backend, const CFakeIoBackend::SDesc* Wrap)
{
	SManagerRun run;
	const uint64 readsBefore = Backend.GetStats().ReadsIssued;
	{
		CManagerRunWorld world(Fixture, Backend, Wrap);
		if (!world.bPublished)
		{
			run.Problem = "the fixture's locations did not publish";
			return run;
		}
		world.Handles.reserve(8u);
		const auto request = [&] (uint32 First, uint32 Last, std::initializer_list<uint32> More, assets::ELoadPriority Priority)
			-> assets::CStreamableHandle&
		{
			std::vector<assets::SAssetId64> ids;
			for (uint32 n = First; n != 0u && n <= Last; ++n)
			{
				ids.push_back(test::TestId(n));
			}
			for (const uint32 n : More)
			{
				ids.push_back(test::TestId(n));
			}
			world.Handles.push_back(world.Get().Request(ids, Priority));
			return world.Handles.back();
		};
		const auto pump = [&] ()
		{
			world.Pump();
			for (const assets::SStreamableChange& change : world.Get().GetChanges())
			{
				const uint32 number = Fixture.NumberOf(change.Id);
				const SFixtureAsset* asset = Fixture.Find(number);
				FString digest("-");
				if (change.Change == assets::EAssetChange::Published && asset != nullptr && number != FailingBlob && number != CancelledBlob)
				{
					++run.Published;
					const uint64 value = DigestOfSlot(Fixture, *asset, change.Slot);
					digest = FString::Format("{:016x}", value);
					if (value != asset->Digest && run.WrongPayloads++ == 0u)
					{
						const auto* blob = static_cast<const test::STestBlob*>(assets::detail::GetPayload(change.Slot));
						run.FirstWrong = FString::Format("asset {}: '{}'", number, blob != nullptr ? blob->Text.View().Left(80u) : FStringView("<null>"));
					}
				}
				else if (change.Change == assets::EAssetChange::Failed && number == FailingBlob)
				{
					++run.Failed;
				}
				else
				{
					++run.OtherChanges;
				}
				run.Sequence.push_back(FString::Format("{}:{}:{}:{}:{}", world.Frame, number, static_cast<int>(change.Change),
					change.ContentVersion, digest));
			}
		};

		request(1u, 30u, {}, assets::ELoadPriority::Normal);
		pump();
		request(0u, 0u, { ModelRoot }, assets::ELoadPriority::High);
		request(31u, 60u, {}, assets::ELoadPriority::Background);
		pump();
		request(61u, FixtureBlobs, { FailingBlob }, assets::ELoadPriority::Normal);
		request(0u, 0u, { CancelledBlob }, assets::ELoadPriority::Normal).Cancel();
		world.Handles.front().Release();
		pump();
		request(7u, 9u, {}, assets::ELoadPriority::Normal);
		while (world.Frame < ScriptFrames)
		{
			pump();
		}

		for (uint32 i = 0u; i < world.Handles.size(); ++i)
		{
			const assets::CStreamableHandle& handle = world.Handles[i];
			if (handle.IsValid() && (!handle.IsComplete() || handle.HasFailures() != (i == 3u)))
			{
				run.Problem = FString::Format("request {} at frame {}: complete {}, failures {}", i, world.Frame, handle.IsComplete(), handle.HasFailures());
			}
		}
		if (!world.Get().IsIdle())
		{
			run.Problem = FString::Format("the manager is not idle at frame {}", world.Frame);
		}
		const assets::SStreamingStats stats = world.Get().GetStats();
		run.ReadFailures = stats.ReadFailuresTotal;
		run.DeterministicWaits = stats.DeterministicWaitsTotal;
		run.Rebuilds = world.Provider.ReadFailures;
		run.IdleFilesOpen = world.Dispatcher.GetStats().FilesOpen;
		world.ShutDown();
		run.LeakedSlots = world.LeakedSlots;
		if (world.Fake != nullptr)
		{
			run.Orders = world.Fake->CompletionOrders();
			run.Violations = world.Fake->ViolationCount();
		}
	}
	const platform::SIoBackendStats after = Backend.GetStats();
	run.BackendReads = after.ReadsIssued - readsBefore;
	run.BackendFilesOpenAfter = after.FilesOpen;
	return run;
}

// How many reports came after a group issued later than them had been reported: 0 when the groups completed in issue order.
uint32 CountLateReports (std::span<const uint64> Orders)
{
	uint32 late = 0u;
	for (size_t i = 1u, highest = 0u; i < Orders.size(); ++i)
	{
		late += Orders[i] < Orders[highest] ? 1u : 0u;
		highest = Orders[i] > Orders[highest] ? i : highest;
	}
	return late;
}

// The fake's completion orders folded into 64 bits, which a child prints.
uint64 HashOrders (std::span<const uint64> Orders)
{
	return hash::Xxh3_64(std::span<const uint8>(reinterpret_cast<const uint8*>(Orders.data()), Orders.size_bytes()));
}

constexpr FStringLiteral ManagerRunsChildMode = "dstorage-manager-runs";

/**
 * The manager-level runs' child: Runs runs of the script over the fixture at Root (only described: the parent wrote it)
 * through one backend - "blocking" (CBlockingIoBackend), "directstorage" (a dev host's DirectStorage backend directly
 * under the dispatcher) or "wrapped" (that backend under a CFakeIoBackend whose seed is the run's number from 1, every
 * group's report held back by up to 0.5 ms and 5% of them by 2 ms more) - each run a new manager, dispatcher, chunk
 * source, pool and session over the one backend, as a host has one. It prints the backend's name, one line of figures
 * per run ("run=<i> key=value ..."), a run's problem and first wrong payload on lines of their own, the full sequence of
 * its first run and of every run whose sequence differs from it ("sequence <i> | <entry>"), and the backend's open files
 * at the end. A child process, because the manager's deterministic wait, the barrier's drain and the backend's destructor
 * wait without a deadline: a backend that never reports a group fails its test at the parent's timeout instead of hanging
 * Core-Test. Arguments: <root> <kind> <runs>; exit 0 once every run ran.
 */
int RunManagerRunsChild (std::span<const FString> Arguments)
{
	if (Arguments.size() != 3u)
	{
		return 2;
	}
	const SManagerFixture fixture = DescribeManagerFixture(Arguments[0].ToPath(), false);
	const FStringView kind = Arguments[1].View();
	const bool bWrapped = kind == FStringView("wrapped");
	const uint32 runs = Arguments[2].View().ToUInt32().value_or(0u);
	FString error;
	const std::unique_ptr<IIoBackend> backend = kind == FStringView("blocking") ? platform::CreateBlockingIoBackend()
		: platform::CreateHostIoBackend(DevHostDesc(), &error);
	if (backend == nullptr || runs == 0u)
	{
		WriteOutput(FString::Format("error=no backend or no runs: {}\n", error));
		return 1;
	}
	WriteOutput(FString::Format("backend={}\n", backend->GetName()));
	std::vector<FString> first;
	for (uint32 run = 0u; run < runs; ++run)
	{
		CFakeIoBackend::SDesc wrap;
		wrap.Seed = run + 1u;
		wrap.MaxDelayMs = 0.5;
		wrap.LateFraction = 0.05;
		wrap.LateDelayMs = 2.0;
		const SManagerRun result = RunManagerScript(fixture, *backend, bWrapped ? &wrap : nullptr);
		FString joined;
		for (const FString& entry : result.Sequence)
		{
			joined += entry.View();
			joined += '\n';
		}
		FString text = FString::Format("run={} seed={} sequence={:016x} changes={} published={} failed={} other={} wrong={} readfailures={} "
			"rebuilds={} waits={} idlefiles={} reads={} filesafter={} violations={} leaked={} late={} orders={:016x}\n", run,
			bWrapped ? wrap.Seed : 0u, hash::Xxh3_64(joined.View()), result.Sequence.size(), result.Published, result.Failed,
			result.OtherChanges, result.WrongPayloads, result.ReadFailures, result.Rebuilds, result.DeterministicWaits, result.IdleFilesOpen,
			result.BackendReads, result.BackendFilesOpenAfter, result.Violations, result.LeakedSlots, CountLateReports(result.Orders),
			HashOrders(result.Orders));
		if (!result.Problem.IsEmpty())
		{
			text.AppendFormat("problem {}: {}\n", run, result.Problem);
		}
		if (!result.FirstWrong.IsEmpty())
		{
			text.AppendFormat("wrong {}: {}\n", run, result.FirstWrong);
		}
		if (run == 0u)
		{
			first = result.Sequence;
		}
		if (run == 0u || result.Sequence != first)
		{
			for (const FString& entry : result.Sequence)
			{
				text.AppendFormat("sequence {} | {}\n", run, entry);
			}
		}
		WriteOutput(text);
	}
	const platform::SIoBackendStats stats = backend->GetStats();
	WriteOutput(FString::Format("backend-files-open={} backend-groups-in-flight={}\n", stats.FilesOpen, stats.GroupsInFlight));
	return 0;
}

const bool bManagerRunsChildRegistered = test::RegisterChildMode(ManagerRunsChildMode, &RunManagerRunsChild);

using FRunFigures = std::unordered_map<FString, uint64>;

// One child's runs, as its output says.
struct SChildRuns
{
	test::SProcessResult Process;
	FString Backend;
	std::vector<FRunFigures> Runs;    // each run's figures by key ("sequence" and "orders" read as hexadecimal)
	std::vector<FString> Notes;       // problem, wrong-payload, error lines, and the sequences of runs that differ from run 0
	std::vector<FString> Sequence;    // run 0's full sequence
	uint64 BackendFilesOpen = ~0ull;
};

SChildRuns RunManagerRunsInChild (const std::filesystem::path& Root, FStringView Kind, uint32 Runs, std::chrono::seconds Timeout)
{
	SChildRuns result;
	const FString arguments[] = { FString(test::ChildModeSwitch) + ManagerRunsChildMode, FString::FromPath(Root), FString(Kind),
		FString::Format("{}", Runs) };
	result.Process = test::RunProcess(platform::GetExecutablePath(), arguments, {}, Timeout);
	for (const FStringView line : result.Process.Output.View().Lines())
	{
		const FStringView text = line.TrimEnd();
		if (text.StartsWith("run="))
		{
			FRunFigures& run = result.Runs.emplace_back();
			for (const FStringView field : text.Split(' '))
			{
				if (const SStringSplit pair = field.SplitFirst('='))
				{
					const bool bHex = pair.Left == FStringView("sequence") || pair.Left == FStringView("orders");
					run[FString(pair.Left)] = pair.Right.ToUInt64(bHex ? 16u : 10u).value_or(~0ull);
				}
			}
		}
		else if (text.StartsWith("sequence 0 | "))
		{
			result.Sequence.push_back(FString(text.RightChop(13u)));
		}
		else if (text.StartsWith("backend="))
		{
			result.Backend = FString(text.RightChop(8u));
		}
		else if (text.StartsWith("backend-files-open="))
		{
			result.BackendFilesOpen = text.RightChop(19u).SplitFirst(' ').Left.ToUInt64().value_or(~0ull);
		}
		else if (!text.IsEmpty())
		{
			result.Notes.push_back(FString(text));
		}
	}
	return result;
}

[[nodiscard]] uint64 FigureOf (const FRunFigures& Run, FStringView Key)
{
	const auto it = Run.find(FString(Key));
	return it != Run.end() ? it->second : ~0ull;
}

// A child ran every run through the backend named Backend, said nothing amiss and left no file open.
void ExpectChildRan (const SChildRuns& Child, uint32 Runs, FStringView Backend)
{
	const FStringView errors = Child.Process.Errors.View();
	ASSERT_EQ(Child.Process.ExitCode, 0) << "-1 is the timeout: a group never reported?\n" << Child.Process.Output.CStr()
		<< FString(errors.RightChop(errors.Len() > 4000u ? errors.Len() - 4000u : 0u)).CStr();
	ASSERT_EQ(Child.Runs.size(), Runs) << Child.Process.Output.CStr();
	EXPECT_EQ(Child.Backend, Backend);
	EXPECT_TRUE(Child.Notes.empty()) << Child.Notes.size() << " note(s), the first: " << (Child.Notes.empty() ? "" : Child.Notes[0].CStr());
	EXPECT_EQ(Child.BackendFilesOpen, 0u);
}

// What every run must show, whatever reads for it: the script's publications (blobs 1..100 and the three models, 101
// failed, 102 never) with the fixture's payloads, no rebuild (decision 36: a raw-hash mismatch is a miss the provider
// rebuilds), no liveness violation, nothing leaked, every file closed, and one read of every chunk the script loads
// (102's may or may not be issued before its cancel).
void ExpectSoundRun (const FRunFigures& Run, const SManagerFixture& Fixture, const FString& Label)
{
	const auto figure = [&] (FStringView Key) { return FigureOf(Run, Key); };
	EXPECT_EQ(figure("changes"), FixturePublished + 1u) << Label.CStr();
	EXPECT_EQ(figure("published"), FixturePublished) << Label.CStr();
	EXPECT_EQ(figure("failed"), 1u) << Label.CStr() << ": blob 101's decode fails, once";
	EXPECT_EQ(figure("other"), 0u) << Label.CStr() << ": nothing else is published (102 was cancelled)";
	EXPECT_EQ(figure("wrong"), 0u) << Label.CStr() << ": payloads whose digest is not the fixture's";
	EXPECT_EQ(figure("readfailures"), 0u) << Label.CStr() << ": raw-hash mismatches or failed reads, each a rebuild";
	EXPECT_EQ(figure("rebuilds"), 0u) << Label.CStr();
	EXPECT_EQ(figure("violations"), 0u) << Label.CStr();
	EXPECT_EQ(figure("leaked"), 0u) << Label.CStr();
	EXPECT_EQ(figure("filesafter"), 0u) << Label.CStr();
	EXPECT_GE(figure("reads"), Fixture.Reads) << Label.CStr();
	EXPECT_LE(figure("reads"), Fixture.Reads + 1u) << Label.CStr();
}
}


TEST_F(DirectStorageIoBackendTest, TheManagerPublishesOneSequenceOfTheSamePayloadsThroughDirectStorageAndTheBlockingBackendTenRunsEach)
{
	// V11 (piece D6c): the script over the fixture, 10 runs with CBlockingIoBackend and 10 with DirectStorage directly
	// under the dispatcher (a dev host's backend, as the editor reads the DDC), in two child processes (120 s each), in
	// every configuration: every run publishes the first blocking run's sequence - frames, changes, content versions and
	// payload digests - and every payload is the fixture's, with no raw-hash rebuild (Debug and Development verify raw
	// hashes; Release does not, and the digests stand alone there). DirectStorage shares its files for reading only, so
	// under it the dispatcher keeps no idle DDC file, which the blocking backend's LRU does.
	constexpr uint32 Runs = 10u;
	const std::filesystem::path root = Dir / FStringView("Сховище DDC 缓存").ToPath();
	const SManagerFixture fixture = DescribeManagerFixture(root, true);
	ASSERT_EQ(fixture.Assets.size(), FixtureBlobs + 5u);
	ASSERT_GT(fixture.Files, 100u);

	const SChildRuns blocking = RunManagerRunsInChild(root, "blocking", Runs, std::chrono::seconds(120));
	ASSERT_NO_FATAL_FAILURE(ExpectChildRan(blocking, Runs, "Blocking"));
	const SChildRuns direct = RunManagerRunsInChild(root, "directstorage", Runs, std::chrono::seconds(120));
	ASSERT_NO_FATAL_FAILURE(ExpectChildRan(direct, Runs, "DirectStorage"));
	ASSERT_EQ(blocking.Sequence.size(), FixturePublished + 1u);
	EXPECT_EQ(direct.Sequence, blocking.Sequence) << "DirectStorage's first run published another sequence than the blocking backend's";

	const uint64 reference = FigureOf(blocking.Runs[0], "sequence");
	uint64 blockingIdleFiles = 0u;
	uint64 waits = 0u;
	for (uint32 run = 0u; run < Runs; ++run)
	{
		ExpectSoundRun(blocking.Runs[run], fixture, FString::Format("blocking run {}", run));
		ExpectSoundRun(direct.Runs[run], fixture, FString::Format("DirectStorage run {}", run));
		EXPECT_EQ(FigureOf(blocking.Runs[run], "sequence"), reference) << "blocking run " << run << ": another publish sequence than run 0's";
		EXPECT_EQ(FigureOf(direct.Runs[run], "sequence"), reference) << "DirectStorage run " << run
			<< ": another publish sequence than the blocking backend's";
		EXPECT_EQ(FigureOf(direct.Runs[run], "idlefiles"), 0u) << "DirectStorage run " << run << ": an idle DDC file stayed open";
		blockingIdleFiles = std::max(blockingIdleFiles, FigureOf(blocking.Runs[run], "idlefiles"));
		waits += FigureOf(direct.Runs[run], "waits");
	}
	EXPECT_GT(blockingIdleFiles, 0u) << "the blocking backend's runs keep their DDC files in the dispatcher's LRU";
	// How many Pumps had to block for DirectStorage's reads is printed, not judged: it depends on the build and the
	// machine (a Debug main thread often finds them done), and the next test's delays make the wait block every run.
	std::printf("[          ] %u assets in %u files, %u reads a run, %zu changes; 10 + 10 runs: the blocking backend kept up to %llu DDC "
		"files idle, DirectStorage none; %llu DirectStorage Pumps blocked in the deterministic wait\n", static_cast<uint32>(fixture.Assets.size()),
		fixture.Files, fixture.Reads, blocking.Sequence.size(), static_cast<unsigned long long>(blockingIdleFiles),
		static_cast<unsigned long long>(waits));
}

TEST_F(DirectStorageIoBackendTest, DelayedAndReorderedDirectStorageCompletionsPublishTheBlockingBackendsSequenceForEverySeed)
{
	// I25's random completion order, V15's DirectStorage half (piece D6c): FixtureSize(100) runs of the script (20 in
	// Debug), seed s for run s from 1, each through a CFakeIoBackend wrapping the one DirectStorage backend - which reads,
	// on its own thread - that holds every group's report back by up to 0.5 ms and 5% of them by 2 ms more (each a
	// function of the seed, the batch and the group: Scheduled mode) and reports them in that order; in a child process
	// (300 s), the reference run of CBlockingIoBackend, unwrapped, in another (120 s). Every run must publish the
	// reference's sequence with the fixture's payloads, with no raw-hash rebuild and no liveness violation; the seeds must
	// have reordered the reports (a group reported after a later-issued one) in at least half the runs and given at least
	// half as many distinct orders as runs; and some Pump's deterministic wait must have blocked, or the runs prove
	// nothing. About 1.7 s in Development and Release (1.1 s in Debug, 20 runs): a hundred runs of 105 assets and two
	// child processes.
	const std::filesystem::path root = Dir / FStringView("Сховище DDC 缓存").ToPath();
	const SManagerFixture fixture = DescribeManagerFixture(root, true);
	ASSERT_GT(fixture.Files, 100u);
	const SChildRuns reference = RunManagerRunsInChild(root, "blocking", 1u, std::chrono::seconds(120));
	ASSERT_NO_FATAL_FAILURE(ExpectChildRan(reference, 1u, "Blocking"));
	ExpectSoundRun(reference.Runs[0], fixture, FString("the blocking reference"));
	ASSERT_EQ(reference.Sequence.size(), FixturePublished + 1u);

	const uint32 runs = assets::bench::FixtureSize(100u);
	const SChildRuns wrapped = RunManagerRunsInChild(root, "wrapped", runs, std::chrono::seconds(300));
	ASSERT_NO_FATAL_FAILURE(ExpectChildRan(wrapped, runs, "DirectStorage"));
	EXPECT_EQ(wrapped.Sequence, reference.Sequence) << "seed 1 published another sequence than the blocking backend's";
	const uint64 sequence = FigureOf(reference.Runs[0], "sequence");
	std::set<uint64> orders;
	uint32 reordered = 0u;
	uint64 lateReports = 0u;
	uint64 waits = 0u;
	for (const FRunFigures& run : wrapped.Runs)
	{
		const uint64 seed = FigureOf(run, "seed");
		ExpectSoundRun(run, fixture, FString::Format("seed {} of 1..{}", seed, runs));
		EXPECT_EQ(FigureOf(run, "sequence"), sequence) << "seed " << seed << ": another publish sequence than the blocking backend's";
		orders.insert(FigureOf(run, "orders"));
		const uint64 late = FigureOf(run, "late");
		reordered += late != 0u ? 1u : 0u;
		lateReports += late;
		waits += FigureOf(run, "waits");
	}
	EXPECT_GE(reordered, runs / 2u) << "the seeds must reorder the completions";
	EXPECT_GE(orders.size(), runs / 2u) << "the seeds must change the completion order (" << orders.size() << " distinct of " << runs << ")";
	EXPECT_GT(waits, 0u) << "the deterministic wait never blocked: the runs would prove nothing";
	std::printf("[          ] %u seeds: %u reordered (%llu reports after a later-issued group's), %zu distinct completion orders, %llu Pumps "
		"blocked in the deterministic wait\n", runs, reordered, static_cast<unsigned long long>(lateReports), orders.size(),
		static_cast<unsigned long long>(waits));
}

TEST_F(DirectStorageIoBackendTest, DISABLED_TenThousandSmallDataAssetsLoadFromAWarmDdc)
{
	// §8.6's design target, "load 10k small data assets from a warm DDC in <= 300 ms" (V13), with the backend it names:
	// DirectStorage, as a dev host creates it (bDevHost, the editor's), under N6's method and fixture
	// (DataAssetFixture.h: the registry, the build service over a warm BuildState, the DDC, the dispatcher - which closes
	// each DDC file once its groups reported under DirectStorage - and frt.DataAsset's loader; a warm-up pass, then the
	// median of 5). The twin of StreamableBenchmarkTest.DISABLED_TenThousandSmallDataAssetsLoadFromAWarmDdc
	// (CBlockingIoBackend, whose LRU keeps files open between batches): the same figures, for the nightly and the
	// orchestrator's runs alone on CCD0; run both in one process and the set is built cold only once. Development only: a
	// warm DDC is the dev hosts' path. Design target only, no guard (a DISABLED_ size).
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "a warm DDC is the dev hosts' path: the registry and the build service are dev tools (Release reads a loose cook)";
#else
	FRT_TEST_MEMORY_POOL();
	std::unique_ptr<IIoBackend> backend = CreateBackend(DevHostDesc());
	ASSERT_NE(backend, nullptr);
	ASSERT_EQ(backend->GetName(), FStringView("DirectStorage"));
	test::dataset::SWarmLoadBudgets budgets;
	budgets.LoadMs = assets::bench::SBudget { 300.0 };   // §8.6
	test::dataset::MeasureWarmDdcLoad(assets::bench::FixtureSize(10000u), budgets,
		test::dataset::SDataAssetRuntimeDesc { .Backend = std::move(backend) });
#endif
}
