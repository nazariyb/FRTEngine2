// The DirectStorage I/O backend (Platform/Windows/DirectStorageIoBackend.cpp, M6 decisions 10, 11, 14, 16-18), the one
// Core-Test file that loads DirectStorage (and the one that may call platform::CreateHostIoBackend): CPU-destination
// reads of many groups at every priority land exactly their own bytes and each group is reported exactly once, on the
// backend's I/O thread, a failed read failing only its own group; 20,000 single-read groups in one Issue (more than one
// submission slice and more than the status ring holds) each report once; workers opening and closing files beside the
// owner's reads never mix up handles; a cancelled group fails alone, cancelled alone (bCancelled), and no destination
// changes after its group was reported (canaries), cancelled ones included; CPU destinations need no device (V12's unit
// half) and a GPU write in a batch of CPU reads is refused; GpuDecompression=Off sets DisableGpuDecompression and a dev
// host buffers its files (the configuration seam); a missing runtime or entry point fails with a message naming it; the
// runtime loads from beside the executable, whose directory is where dstorage.dll looks for its core after System32
// (the layout proof, in child processes); a DirectStorage handle shares reading only, so it blocks a replace or a
// delete of its file until it closes (the share mode), and the dispatcher therefore closes DDC files once their groups
// reported, while an open that a handle with delete access refuses (a DDC writer's rename, a delete) is tried again for
// IoOpenRetryBudgetMs (M8 XF5); no image imports dstorage.dll, and AssetTool starts without the runtime.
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
// GPU writes (M8 decisions 3, 6, 9, 17, 24, 40; piece D8), from memory into textures in COMMON: a GPU write the backend
// never takes - no device, a buffer write of 0 bytes, a file source, no source, a codec, more than one request holds, or in a
// batch of CPU reads - is refused in its own group before any device call (every configuration). On the I/O test device,
// WARP (D8's probe: DirectStorage 1.3.0 takes it for its memory-source queues; GpuTestSupport.h): a 256x256 mip chain written
// as two bands, a mip of its own and a tail range, and an odd-sized chain mip by mip, read back equal once the batch's
// fence is reached, which it is whenever a group of the batch is reported (decision 9, checked in the sink); a hundred
// batches of random sizes at two priorities, published in issue order as the pool will, each fence reached at its
// publication and every texture read back; a cancelled write fails its group alone, with bCancelled: one on the queue
// lands whole while its source stays the caller's until the batch reported (overwritten at once afterwards, it never
// reaches the texture), and one still waiting goes on the queue empty and never reaches it; a band past its subresource
// and a write of the wrong size fail their groups alone, unrefused and before DirectStorage sees them - its neighbours
// land, DirectStorage logs no error, and the next batch lands too (D8's probe: DirectStorage 1.3.0 fails every later GPU
// write on a device after one bad request); the device's detach waits for its GPU batches, takes the fences with the
// queues, refuses GPU writes until a device comes again, and the destructor reports a batch in flight; a backend's first
// GPU queue, wanted while thousands of file reads are on DirectStorage's queue, is made once they completed, so
// DirectStorage's buffer registration neither crashes the process nor loses a read (twelve new backends in a child),
// and a GPU batch whose queue so waits fails unwritten when its device is detached meanwhile, the detach waiting for no
// read; and the fake (CFakeIoBackend) and DirectStorage report the same groups with the same statuses for the same
// batches (the fake's parity). Buffer writes (M9a decision 27, piece D9), from memory into buffers in COMMON, on WARP too
// (DirectStorage 1.3.0 takes a DESTINATION_BUFFER request there): a 1 MiB, a 13.9 MiB and a 16 MiB buffer each written in
// one, two and four writes at increasing offsets read back equal once their fence is reached; a batch mixes texture mips
// and buffer writes, a group too; a buffer write the backend never takes - no device, a file source, 0 bytes, an offset or
// an end past the buffer's, more than one request, a texture given as a buffer, a texture write into a buffer - is refused
// at Issue, before DirectStorage sees it, and a valid write after each lands on the same factory; and the fake's parity
// covers buffer batches. On the hardware adapter (DirectStorageGpuTest, FRT_GPU_TESTS=1, under the GPU lock,
// decision 40): 200 batches of mixed sizes, texture and (M9a) buffer writes, each report counted against its fence (0
// reported before it), and the bad band in the middle group of a batch. DirectStorage logs no error record in any of them.
//
// No DirectStorage header, type or name appears here (the platform lint's dstorage gate covers Core-Test): the backend
// is reached through IIoBackend, the host factory and the two seams declared below; the GPU tests' D3D12 is GpuTestSupport's
// (void* and FRT types).
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <initializer_list>
#include <iterator>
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
#include "Assets/Types/TextureTypes.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "Graphics/Render/RHI/GpuTestSupport.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Log/LogCapture.h"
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
FRT_CORE_API std::unique_ptr<IIoBackend> CreateDirectStorageIoBackend (
	const SIoBackendDesc& Desc,
	const std::filesystem::path& RuntimeDirectory,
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


	virtual void OnGroupsComplete (HIoBatch Batch, std::span<const SIoGroupStatus> Groups) override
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
{};


/**
 * A sink that holds its first call - on the I/O thread, deliberately against IIoCompletionSink's rule - until Release, so
 * a test knows the backend's I/O thread takes, enqueues and reports nothing meanwhile. The groups of that first call are
 * kept. Release before the backend goes (its destructor reports to the sink); a held call gives up after 30 s.
 */
class CHeldSink final : public CRecordingSink
{
public:
	virtual void OnGroupsComplete (HIoBatch Batch, std::span<const SIoGroupStatus> Statuses) override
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

private:
	std::mutex GateMutex;
	std::condition_variable GateChanged;
	std::vector<uint32> FirstCall;
	bool bHeld = false;
	bool bReleased = false;
};


// Releases Sink on every way out of a scope, so a backend destroyed after it never waits on a held call.
struct SReleaseOnExit
{
	CHeldSink& Sink;
	~SReleaseOnExit () { Sink.Release(); }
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
	virtual void SetUp () override
	{
		Dir = MakeTempDir(FStringView(::testing::UnitTest::GetInstance()->current_test_info()->name()));
		ASSERT_TRUE(std::filesystem::is_directory(Dir));
	}

	virtual void TearDown () override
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


TEST_F(
	DirectStorageIoBackendTest,
	ReadsOfManyGroupsAtEveryPriorityLandInTheirOwnDestinationsAndAFailedReadFailsOnlyItsGroup)
{
	struct SFile
	{
		const char* Name;
		uint64 Seed;
		uint64 Size;
	};
	const SFile files[] = {
		{ "Перший 第一.bin", 11u, 300000u },
		{ "Другий 第二 😀.bin", 22u, 70001u },
		{ "Третій 第三.bin", 33u, 1u << 20u }
	};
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
		plans[priority].Batch = backend->Issue(
			plans[priority].IoReads, plans[priority].GroupEnds, static_cast<platform::EIoPriority>(priority), sink);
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
				EXPECT_EQ(wrong, expected.Destination.size())
					<< "priority " << priority << " group " << group << " read " << read << ": byte " << wrong << " of "
					<< expected.Destination.size() << " at offset " << expected.Offset;
			}
		}
		for (uint32 group = 0u; group < groupsPerBatch; ++group)
		{
			EXPECT_EQ(seen[group], 1u) << "priority " << priority << " group " << group;
		}
	}
	// The error record usually names the failed read itself; FirstFailure falls back to the group's first read.
	std::printf(
		"[          ] FirstFailure named the read past the end in %u of %u failed groups\n", namedExactly,
		platform::IoPriorityCount);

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
		reads.push_back(MakeRead(
			file, uint64(group) * Stride, std::span<uint8>(destination).subspan(group * Stride, Stride), group));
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
		owned.push_back(SOwned {
			Open(*backend, WriteTestFile(FString::Format("Власник {} 主人.bin", i), 300u + i, 200000u)), 300u + i,
			200000u
		});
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
		backend->Issue(
			reads, groupEnds, static_cast<platform::EIoPriority>(random() % platform::IoPriorityCount), sink);
		ASSERT_TRUE(sink.WaitFor(groups)) << "batch " << batches;
		for (const CRecordingSink::SReport& report : sink.GetReports())
		{
			const uint32 g = report.Status.Group;
			EXPECT_FALSE(report.Status.bFailed) << "batch " << batches << " group " << g;
			EXPECT_EQ(FindWrongByte(destinations[g], owned[which[g]].Seed, offsets[g]), destinations[g].size())
				<< "batch " << batches << " group " << g;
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
	constexpr uint32 BigGroups = 48u;   // 0..47: two halves of 512 KiB each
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
			: Destinations(InDestinations)
			, Offsets(InOffsets)
			, BytesRight(InDestinations.size(), 0u)
		{}

		virtual void OnGroupsComplete (HIoBatch Batch, std::span<const SIoGroupStatus> Statuses) override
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
		virtual void OnReport (uint64 /*Batch*/, const SIoGroupStatus& Status) override
		{
			std::vector<uint8>& destination = Destinations[Status.Group];
			BytesRight[Status.Group] =
				FindWrongByte(destination, Seed, Offsets[Status.Group]) == destination.size() ? 1u : 0u;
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
			reads.push_back(
				MakeRead(file, offsets[group], std::span<uint8>(destination).first(BigBytes / 2u), tagOf(group)));
			reads.push_back(MakeRead(
				file, offsets[group] + BigBytes / 2u, std::span<uint8>(destination).last(BigBytes / 2u), tagOf(group)));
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
	const auto isCancelledAtOnce = [] (uint32 Group)
	{
		return (Group >= 32u && Group < 40u) || (Group > 40u && Group < BigGroups && Group % 2u == 1u);
	};
	const auto isCancelledWhileHeld = [] (uint32 Group)
	{
		return (Group >= 20u && Group < 24u) || (Group >= 8432u && (Group >= 8440u || Group % 2u == 0u));
	};
	const auto wasReportedFirst = [&] (uint32 Group)
	{
		return std::find(firstCall.begin(), firstCall.end(), Group) != firstCall.end();
	};
	std::vector<uint8> seen(Groups, 0u);
	uint32 othersFailed = 0u;      // groups no cancel matched: each must succeed with its bytes
	uint32 othersCancelled = 0u;   // and none says bCancelled
	uint32 othersWrong = 0u;
	uint32 firstBadOther = Groups;
	uint32 cancelledFailed = 0u;
	uint32 decidedExactly = 0u;   // cancelled groups that were not reported when their cancel returned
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
			othersCancelled += report.Status.bCancelled ? 1u : 0u;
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
			EXPECT_TRUE(report.Status.bCancelled) << "group " << group << ": a cancel alone failed it";
			EXPECT_FALSE(report.Status.bRefused) << "group " << group;
		}
		else
		{
			EXPECT_TRUE(sink.BytesRight[group]) << "group " << group;
			EXPECT_FALSE(report.Status.bCancelled) << "group " << group << " did not fail";
		}
	}
	EXPECT_EQ(std::count(seen.begin(), seen.end(), uint8(1u)), Groups);
	EXPECT_EQ(othersFailed, 0u) << "first: group " << firstBadOther;
	EXPECT_EQ(othersCancelled, 0u);
	EXPECT_EQ(othersWrong, 0u) << "first: group " << firstBadOther;
	// The last twelve at least: none of them was enqueued before the first report.
	EXPECT_GE(decidedExactly, 12u);
	const auto lateReportedFirst =
		std::count_if(firstCall.begin(), firstCall.end(), [] (uint32 Group) { return Group >= 20u && Group < 24u; });
	std::printf(
		"[          ] the sink's first call held %zu group(s), %d of groups 20..23 among them; %u cancelled groups failed, %u of them "
		"not reported when their cancel returned, %u with their bytes landed anyway\n",
		firstCall.size(), static_cast<int>(lateReportedFirst), cancelledFailed, decidedExactly, cancelledLanded);

	// Every canary intact: nothing was written into any destination after its group was reported.
	uint32 changed = 0u;
	for (uint32 group = 0u; group < Groups; ++group)
	{
		const auto wrong = std::find_if(
			destinations[group].begin(), destinations[group].end(), [] (uint8 Byte) { return Byte != Canary; });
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

// A cancel that reaches a group whose read DirectStorage failed on its own (a read past its file's end) before the group
// was reported fails it, but not as cancelled alone: bCancelled stays false (IoBackend.h), since its reads issued again
// would fail again. The order is made, not hoped for: the batch's other group reads nothing, so the I/O thread reports it
// in the round that enqueues the failing read, and the sink holds that call while the test cancels and DirectStorage -
// which hears of no cancel while the I/O thread is held - fails the read. An attempt proves nothing when the failing
// read was reported in that first call (decided before the cancel) or when the cancel still reached DirectStorage first
// (an aborted read's status says ERROR_OPERATION_ABORTED, which is the cancel's doing); it is made again, at most 16
// times. Any attempt's report must fail the group at its read, unrefused.
TEST_F(DirectStorageIoBackendTest, ACancelledGroupWhoseReadFailedOnItsOwnIsNoCancelledOnlyFailure)
{
	constexpr uint64 Seed = 77u;
	constexpr uint64 FileSize = 4096u;
	constexpr uint32 MaxAttempts = 16u;
	// The sinks and destinations outlive the backend, whose destructor reports what is left.
	std::deque<CHeldSink> sinks;
	std::deque<std::vector<uint8>> destinations;
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	const HIoFile file = Open(*backend, WriteTestFile("Невдале читання 失败.bin", Seed, FileSize));
	ASSERT_TRUE(file.IsValid());
	uint32 attempts = 0u;
	uint32 decidedFirst = 0u;
	uint32 abortedFirst = 0u;
	bool bSeen = false;
	while (attempts < MaxAttempts && !bSeen)
	{
		++attempts;
		const uint64 tag = (uint64 { attempts } << 32u) | 1u;
		std::vector<uint8>& past = destinations.emplace_back(110u, uint8 { 0xCDu });   // from 10 bytes before the end, 100 past it
		const SIoRead reads[] = { MakeRead(file, FileSize - 10u, past, tag), MakeRead(file, 0u, {}, tag + 1u) };
		const uint32 ends[] = { 1u, 2u };
		CHeldSink& sink = sinks.emplace_back();
		const SReleaseOnExit release { sink };
		const HIoBatch batch = backend->Issue(reads, ends, platform::EIoPriority::Normal, sink);
		const std::vector<uint32> firstCall = sink.WaitUntilHeld();
		ASSERT_FALSE(firstCall.empty()) << "nothing was reported";
		backend->Cancel(~0ull, tag);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));   // DirectStorage fails the read meanwhile
		sink.Release();
		ASSERT_TRUE(sink.WaitFor(2u)) << sink.GetCount() << " of 2 reported";
		const std::vector<CRecordingSink::SReport> reports = sink.GetReports();
		const auto failing = std::find_if(
			reports.begin(), reports.end(),
			[] (const CRecordingSink::SReport& Report) { return Report.Status.Group == 0u; });
		ASSERT_NE(failing, reports.end());
		EXPECT_EQ(failing->Batch, batch.Value);
		EXPECT_TRUE(failing->Status.bFailed) << "attempt " << attempts;
		EXPECT_FALSE(failing->Status.bRefused) << "attempt " << attempts;
		EXPECT_EQ(failing->Status.FirstFailure, 0u) << "attempt " << attempts;
		if (std::find(firstCall.begin(), firstCall.end(), 0u) != firstCall.end())
		{
			EXPECT_FALSE(failing->Status.bCancelled) << "attempt " << attempts << ": reported before its cancel";
			++decidedFirst;
		}
		else if (failing->Status.bCancelled)
		{
			++abortedFirst;   // the cancel came before the read was enqueued, or reached DirectStorage before it failed
		}
		else
		{
			bSeen = true;
		}
	}
	EXPECT_TRUE(bSeen) << "no attempt of " << attempts
		<< " saw a failed read beside a cancel reported as anything but cancelled (" << decidedFirst
		<< " decided before the cancel, " << abortedFirst << " cancelled before their read failed)";
	std::printf(
		"[          ] %u attempt(s): %u decided before the cancel, %u cancelled before their read failed\n", attempts,
		decidedFirst, abortedFirst);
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
	std::sort(
		reports.begin(), reports.end(), [] (const auto& A, const auto& B) { return A.Status.Group < B.Status.Group; });
	ASSERT_EQ(reports.size(), 3u);
	EXPECT_FALSE(reports[0].Status.bFailed);
	EXPECT_TRUE(reports[1].Status.bFailed);
	EXPECT_TRUE(reports[1].Status.bRefused) << "a GPU write in a batch of CPU reads (M8 decision 17)";
	EXPECT_EQ(reports[1].Status.FirstFailure, 1u);
	EXPECT_FALSE(reports[2].Status.bFailed);
	EXPECT_FALSE(reports[0].Status.bRefused || reports[2].Status.bRefused);
	EXPECT_EQ(reports[0].Batch, batch.Value);
	EXPECT_EQ(FindWrongByte(first, 66u, 0u), first.size());
	EXPECT_EQ(FindWrongByte(second, 66u, 4000u), second.size());
	EXPECT_EQ(untouched, std::vector<uint8>(64u, 0xABu));

	// A device only matters to GPU writes (decision 10): CPU reads go on as before with one attached, and after it is gone.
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
	EXPECT_FALSE(backend->GetGpuFence(batch, fence)) << "no GPU batch: a batch of CPU reads has no fence";
	backend->CloseFile(file);
}

#if !defined(FRT_HEADLESS)
// M8 decision 17: a GPU write the backend will never take fails its own group, refused, at once - before the backend looks
// at its resource or its device, which are fakes here, so this runs in Release too (Headless-guarded, as every
// GPU-destination test is) - and the batch's other groups
// are unaffected: without a device every write is refused; with one, a buffer write of 0 bytes (M9a decision 27: refused
// before its resource is looked at; DirectStorage is never given an empty request), a file source, no source
// memory, a backend codec and a write longer than one request (GetMaxReadBytes: never split) each refuse their group; a
// group with two refused writes names its first. A refusal is logged as one, and nothing reaches DirectStorage. (Buffer
// writes on a device: the buffer cases below.)
TEST_F(DirectStorageIoBackendTest, GpuWritesItNeverTakesAreRefusedInTheirOwnGroupsBeforeAnyDeviceCall)
{
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	test::CLogCapture capture;
	int fakeTexture = 0;   // never dereferenced: every write below is refused first
	int fakeDevice = 0;
	std::vector<uint8> source(256u, 0x5Au);
	const auto gpuWrite = [&] ()
	{
		SIoRead write;
		write.SourceMemory = source.data();
		write.Size = static_cast<uint32>(source.size());
		write.RawSize = write.Size;
		write.NativeResource = &fakeTexture;
		write.FirstSubresource = 0u;
		write.SubresourceCount = 1u;
		return write;
	};

	// No device attached: every group of a GPU batch is refused.
	{
		const SIoRead writes[] = { gpuWrite(), gpuWrite(), gpuWrite() };
		const uint32 groupEnds[] = { 1u, 3u };
		CSink sink;
		const HIoBatch batch = backend->Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
		ASSERT_TRUE(sink.WaitFor(2u));
		for (const CRecordingSink::SReport& report : sink.GetReports())
		{
			EXPECT_TRUE(report.Status.bFailed && report.Status.bRefused) << "group " << report.Status.Group;
			EXPECT_EQ(report.Status.FirstFailure, report.Status.Group == 0u ? 0u : 1u);
		}
		platform::SNativeFence fence;
		EXPECT_FALSE(backend->GetGpuFence(batch, fence)) << "nothing went on a GPU queue";
	}

	// A device attached: each kind the backend never takes, one group each.
	backend->AttachGpuDevice(&fakeDevice);
	std::vector<SIoRead> writes;
	std::vector<uint32> groupEnds;
	const auto addGroup = [&] (std::initializer_list<SIoRead> Group)
	{
		writes.insert(writes.end(), Group.begin(), Group.end());
		groupEnds.push_back(static_cast<uint32>(writes.size()));
	};
	SIoRead buffer = gpuWrite();
	buffer.SubresourceCount = 0u;
	buffer.BufferOffset = 4096u;
	buffer.Size = 0u;
	buffer.RawSize = 0u;
	addGroup({ buffer });   // 0: a buffer write of 0 bytes (M9a)
	SIoRead fileSource = gpuWrite();
	fileSource.File = HIoFile { 1u };
	addGroup({ fileSource });   // 1: a file source (M12's paks)
	SIoRead noSource = gpuWrite();
	noSource.SourceMemory = nullptr;
	addGroup({ noSource });   // 2: no source memory
	SIoRead codec = gpuWrite();
	codec.Codec = platform::EIoCodec::GDeflate;
	addGroup({ codec });   // 3: a backend codec (M12)
	SIoRead tooLarge = gpuWrite();
	tooLarge.Size = backend->GetMaxReadBytes() + 1u;
	tooLarge.RawSize = tooLarge.Size;
	addGroup({ tooLarge });             // 4: longer than one request: never split
	addGroup({ buffer, fileSource });   // 5: two refusals, the first named
	CSink sink;
	const HIoBatch batch = backend->Issue(writes, groupEnds, platform::EIoPriority::High, sink);
	ASSERT_TRUE(sink.WaitFor(groupEnds.size()));
	const std::vector<CRecordingSink::SReport> reports = sink.GetReports();
	ASSERT_EQ(reports.size(), groupEnds.size());
	for (const CRecordingSink::SReport& report : reports)
	{
		const uint32 group = report.Status.Group;
		EXPECT_TRUE(report.Status.bFailed && report.Status.bRefused) << "group " << group;
		EXPECT_EQ(report.Status.FirstFailure, group == 0u ? 0u : groupEnds[group - 1u]) << "group " << group;
		EXPECT_EQ(report.Batch, batch.Value);
	}
	platform::SNativeFence fence;
	EXPECT_FALSE(backend->GetGpuFence(batch, fence));
	backend->AttachGpuDevice(nullptr);   // at once: no GPU queue was ever made
	const platform::SIoBackendStats stats = backend->GetStats();
	EXPECT_EQ(stats.GroupsFailed, 2u + groupEnds.size());
	EXPECT_EQ(stats.ReadsInFlight, 0u);
	EXPECT_EQ(stats.GroupsInFlight, 0u);
	backend.reset();

	uint32 refusals = 0u;
	uint32 errorRecords = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		refusals += entry.Line.Contains(" refused: ") ? 1u : 0u;
		errorRecords += entry.Line.Contains("request(s) failed") ? 1u : 0u;
	}
	EXPECT_EQ(refusals, 2u + groupEnds.size()) << "one line per refused group";
	EXPECT_EQ(errorRecords, 0u);
}
#endif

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
	EXPECT_EQ(
		describe(false, false),
		FStringView(
			"NumSubmitThreads=0 NumBuiltInCpuDecompressionThreads=0 ForceMappingLayer=0 "
			"DisableBypassIO=0 DisableTelemetry=1 DisableGpuDecompressionMetacommand=0 DisableGpuDecompression=0 ForceFileBuffering=0"));
	EXPECT_EQ(
		describe(false, true),
		FStringView(
			"NumSubmitThreads=0 NumBuiltInCpuDecompressionThreads=0 ForceMappingLayer=0 "
			"DisableBypassIO=0 DisableTelemetry=1 DisableGpuDecompressionMetacommand=0 DisableGpuDecompression=1 ForceFileBuffering=0"));
	EXPECT_EQ(
		describe(true, false),
		FStringView(
			"NumSubmitThreads=0 NumBuiltInCpuDecompressionThreads=0 ForceMappingLayer=0 "
			"DisableBypassIO=1 DisableTelemetry=1 DisableGpuDecompressionMetacommand=0 DisableGpuDecompression=0 ForceFileBuffering=1"));
	EXPECT_EQ(
		describe(true, true),
		FStringView(
			"NumSubmitThreads=0 NumBuiltInCpuDecompressionThreads=0 ForceMappingLayer=0 "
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
	virtual void OnGroupsComplete (HIoBatch /*Batch*/, std::span<const SIoGroupStatus> Groups) override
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
	WriteOutput(FString::Format(
		"dstorage={}\ndstoragecore={}\nread={}\nerror={}\n",
		FString::FromPath(platform::GetLoadedModulePath("dstorage.dll")),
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
	const std::unique_ptr<IIoBackend> backend =
		platform::CreateDirectStorageIoBackend(DevHostDesc(), Arguments[0].ToPath(), &error);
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
		return Offset + Size <= reader.GetSize()
			&& reader.ReadExactAt(Offset, std::span<uint8>(static_cast<uint8*>(Out), Size));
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
	const uint64 sectionTable = static_cast<uint64>(dos.e_lfanew) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader)
		+ nt.FileHeader.SizeOfOptionalHeader;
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
		if (!readAt(
			*offset, name, static_cast<size_t>(std::min<uint64>(sizeof(name) - 1u, reader.GetSize() - *offset))))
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
			const uint32 rva = descriptor.Attributes.RvaBased
				? descriptor.DllNameRVA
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
		const std::filesystem::path runtime =
			Dir / (bCoreOnly ? FStringView("Лише ядро 仅核心") : FStringView("Без рантайму 无运行时")).ToPath();
		std::error_code ec;
		ASSERT_TRUE(std::filesystem::create_directories(runtime, ec));
		if (bCoreOnly)
		{
			ASSERT_TRUE(std::filesystem::copy_file(exeDir / "dstoragecore.dll", runtime / "dstoragecore.dll", ec))
				<< FString::FromUtf8Lossy(ec.message()).CStr();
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
	ASSERT_TRUE(std::filesystem::copy_file(test::GetTestModulePath(), impostor / "dstorage.dll", ec))
		<< FString::FromUtf8Lossy(ec.message()).CStr();
	const FString arguments[] = { FString(test::ChildModeSwitch) + EntryPointChildMode, FString::FromPath(impostor) };
	const test::SProcessResult child =
		test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(60));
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
		? std::filesystem::path(systemDirectory) / L"dstoragecore.dll"
		: std::filesystem::path();
	const bool bSystemCore = !systemCore.empty() && std::filesystem::is_regular_file(systemCore, ec);
	const auto isExpectedCore = [&] (const FString& Core)
	{
		return IsSameFile(Core.ToPath(), exeDir / "dstoragecore.dll")
			|| (bSystemCore && IsSameFile(Core.ToPath(), systemCore));
	};

	// The host's way: both from beside the executable (or the core from System32), and a read through them lands.
	const FString hostArguments[] = { FString(test::ChildModeSwitch) + LayoutChildMode, file, "88", "70000" };
	const test::SProcessResult host =
		test::RunProcess(platform::GetExecutablePath(), hostArguments, {}, std::chrono::seconds(60));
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
	const FString elsewhereArguments[] = {
		FString(test::ChildModeSwitch) + LayoutChildMode, file, "88", "70000", FString::FromPath(elsewhere)
	};
	const test::SProcessResult other =
		test::RunProcess(platform::GetExecutablePath(), elsewhereArguments, {}, std::chrono::seconds(60));
	EXPECT_EQ(other.ExitCode, 0) << other.Output.CStr() << other.Errors.CStr();
	const FString otherRuntime = OutputValue(other.Output, "dstorage");
	const FString otherCore = OutputValue(other.Output, "dstoragecore");
	EXPECT_TRUE(IsSameFile(otherRuntime.ToPath(), elsewhere / "dstorage.dll")) << otherRuntime.CStr();
	EXPECT_TRUE(isExpectedCore(otherCore)) << otherCore.CStr() << " (not the one beside its loader)";
	EXPECT_FALSE(IsSameFile(otherCore.ToPath(), elsewhere / "dstoragecore.dll")) << otherCore.CStr();
	std::printf(
		"[          ] host: dstorage=%s dstoragecore=%s\n[          ] runtime elsewhere: dstorage=%s dstoragecore=%s\n"
		"[          ] System32: %s\n",
		hostRuntime.CStr(), hostCore.CStr(), otherRuntime.CStr(), otherCore.CStr(),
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
			const HANDLE handle = CreateFileW(
				win32.c_str(), Access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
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

TEST_F(DirectStorageIoBackendTest, AnOpenThatADeleteAccessHandleRefusesIsTriedAgainForItsBudget)
{
	// The other side of the share mode (M8 XF5): DirectStorage, sharing reading only, cannot open a file while any handle with
	// delete access is open on it - a DDC writer's rename handle, which names the file after its rename until it closes, or
	// RemoveFile's - and gets 0x80070020; nor one whose delete is pending (0x80070005). Each window is one call long, so
	// OpenFile tries again for IoOpenRetryBudgetMs (IoBackend.h): the empty-DDC Demo run's LOAD001 was a texture's second read
	// meeting another writer's handle on a value or record of the same content-addressed key. A holder that lets go within the
	// budget costs a short wait and the file reads whole; one that holds on fails the open after about the budget, never at
	// once and never much later; a missing file fails at once.
	using namespace std::chrono_literals;
	const auto elapsedMs = [] (std::chrono::steady_clock::time_point Start)
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - Start).count();
	};
	for (const platform::SIoBackendDesc& desc : { DevHostDesc(), GameDesc() })
	{
		SCOPED_TRACE(desc.bDevHost ? "dev host" : "game");
		std::unique_ptr<IIoBackend> backend = CreateBackend(desc);
		ASSERT_NE(backend, nullptr);
		const FString path = WriteTestFile("Перейменований 重命名.val", 66u, 65536u);
		const std::filesystem::path win32 = path.ToPath();
		const auto holdForDelete = [&win32] ()
		{
			return CreateFileW(
				win32.c_str(), DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
				OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
		};

		// Let go 5 ms after the open began: the open waits for it, and the file reads whole through the handle it gives. The
		// releasing thread is running before the open begins and waits for bOpening, so neither its start nor a loaded
		// machine eats much of the open's budget, whose margin stays about 80 ms even at the default timer resolution.
		{
			const HANDLE holder = holdForDelete();
			ASSERT_NE(holder, INVALID_HANDLE_VALUE);
			std::atomic<bool> bOpening = false;
			std::thread release([holder, &bOpening]
			{
				while (!bOpening.load(std::memory_order_acquire))
				{
					std::this_thread::yield();
				}
				std::this_thread::sleep_for(5ms);
				CloseHandle(holder);
			});
			FString error;
			bOpening.store(true, std::memory_order_release);
			const HIoFile file = backend->OpenFile(path, &error);
			release.join();
			ASSERT_TRUE(file.IsValid()) << "refused for 5 ms: " << error.CStr();
			std::vector<uint8> bytes(65536u, 0xCDu);
			SIoRead read;
			read.File = file;
			read.Size = static_cast<uint32>(bytes.size());
			read.RawSize = read.Size;
			read.Memory = bytes.data();
			CSink sink;
			const uint32 end = 1u;
			(void)backend->Issue(
				std::span<const SIoRead>(&read, 1u), std::span<const uint32>(&end, 1u), platform::EIoPriority::Normal,
				sink);
			ASSERT_TRUE(sink.WaitFor(1u));
			EXPECT_FALSE(sink.GetReports()[0].Status.bFailed);
			EXPECT_EQ(bytes, FileBytes(66u, 65536u));
			backend->CloseFile(file);
		}

		// Held for a second: the open fails after about the budget, with the sharing violation.
		{
			const HANDLE holder = holdForDelete();
			ASSERT_NE(holder, INVALID_HANDLE_VALUE);
			std::thread release([holder]
			{
				std::this_thread::sleep_for(1000ms);
				CloseHandle(holder);
			});
			const auto start = std::chrono::steady_clock::now();
			FString error;
			const HIoFile file = backend->OpenFile(path, &error);
			const auto ms = elapsedMs(start);
			release.join();
			EXPECT_FALSE(file.IsValid());
			EXPECT_TRUE(error.Contains("0x80070020")) << error.CStr();
			EXPECT_GE(ms, int64(platform::IoOpenRetryBudgetMs) - 5) << "tried again for the budget";
			EXPECT_LT(ms, 800) << "and not much longer";
		}

		// A missing file fails at once.
		const auto start = std::chrono::steady_clock::now();
		FString error;
		EXPECT_FALSE(
			backend->OpenFile(FString::FromPath(Dir / FStringView("Немає 没有.val").ToPath()), &error).IsValid());
		EXPECT_LT(elapsedMs(start), int64(platform::IoOpenRetryBudgetMs) / 2) << error.CStr();
		EXPECT_TRUE(error.Contains("0x80070002")) << error.CStr();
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
		if (const std::filesystem::path binaries = entry.path() / "Binaries" / "Win64";
			std::filesystem::is_directory(binaries, ec))
		{
			addImages(binaries);
		}
	}
	// The image the backend is compiled into is one of them.
	HMODULE backendModule = nullptr;
	ASSERT_TRUE(GetModuleHandleExW(
		GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(&platform::CreateHostIoBackend), &backendModule));
	const std::filesystem::path backendImage = platform::GetModulePath(backendModule);
	ASSERT_FALSE(backendImage.empty());
	EXPECT_NE(
		std::find_if(images.begin(), images.end(), [&] (const auto& Image) { return IsSameFile(Image, backendImage); }),
		images.end())
		<< FString::FromPath(backendImage).CStr();

	uint32 checked = 0u;
	for (const std::filesystem::path& image : images)
	{
		const std::optional<std::vector<FString>> modules = ReadImportedModules(image);
		ASSERT_TRUE(modules.has_value()) << FString::FromPath(image).CStr();
		// The reader finds what every image imports, so it is reading the tables.
		EXPECT_NE(
			std::find_if(
				modules->begin(), modules->end(),
				[] (const FString& Name) { return Name.ToLower() == FStringView("kernel32.dll"); }),
			modules->end())
			<< FString::FromPath(image).CStr();
		for (const FString& module : *modules)
		{
			const FStringView name =
				module.View().StartsWith("delay-load ") ? module.View().RightChop(11u) : module.View();
			EXPECT_FALSE(IsDirectStorageRuntime(name))
				<< FString::FromPath(image).CStr() << " imports " << module.CStr();
		}
		++checked;
	}
	std::printf(
		"[          ] %u images checked (the backend's: %s), none imports dstorage.dll or dstoragecore.dll\n", checked,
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
	const std::filesystem::path assetTool =
		exeDir / ("AssetTool" + FString(stem.View().RightChop(FStringView("Core-Test").Len())) + ".exe").ToPath();
	ASSERT_TRUE(std::filesystem::is_regular_file(assetTool)) << FString::FromPath(assetTool).CStr();
	const std::filesystem::path bare =
		exeDir.parent_path() / FString::Format("FRT Без DirectStorage 无 {}", GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(bare, ec);
	ASSERT_TRUE(std::filesystem::create_directories(bare, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	struct SRemove
	{
		std::filesystem::path Dir;
		~SRemove ()
		{
			std::error_code error;
			std::filesystem::remove_all(Dir, error);
		}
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
		if (entry.is_regular_file(ec) && FString::FromPath(entry.path().extension()).ToLower() == FStringView(".dll")
			&& !IsDirectStorageRuntime(name))
		{
			ASSERT_TRUE(place(entry.path())) << name.CStr();
		}
	}
	ASSERT_FALSE(std::filesystem::exists(bare / "dstorage.dll"));
	ASSERT_FALSE(std::filesystem::exists(bare / "dstoragecore.dll"));
	ASSERT_FALSE(std::filesystem::exists(bare / "DirectStorage"));

	const FString arguments[] = { FString("-Run=Help") };
	const test::SProcessResult help =
		test::RunProcess(bare / assetTool.filename(), arguments, {}, std::chrono::seconds(60));
	EXPECT_EQ(help.ExitCode, 0) << help.Output.CStr() << help.Errors.CStr();
	EXPECT_TRUE(help.Output.ToLower().Contains("newguid")) << help.Output.CStr();
#endif
}

TEST_F(
	DirectStorageIoBackendTest,
	DdcFilesTheDispatcherReadsThroughDirectStorageCloseOnceTheirGroupsReportedSoAReplaceAndADeleteGoThrough)
{
	// The share-mode finding's consequence (A6's dispatcher, the D6b follow-up): DirectStorage shares reading only, so
	// under CDdcChunkSource the dispatcher keeps no idle DDC file open - once a file's groups reported, its handle is
	// closed and the DDC can replace or delete the file at once - while with a backend that shares delete (the blocking
	// one) the files stay in the LRU for the next batch.
	const std::filesystem::path root = Dir / FStringView("Сховище 存储").ToPath();
	const assets::SAssetId64 assetsToLoad[2] = {
		assets::SAssetId64 { 0xD6B0000000000001ull },
		assets::SAssetId64 { 0xD6B0000000000002ull }
	};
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
				batch.Add(
					assets::SIoChunkId::Make(assetsToLoad[a], 0u, assets::EIoChunkKind::Header), {},
					assets::HAsset { a + 1u, 1u }, LoadEpoch);
			}
			EXPECT_EQ(batch.Issue(), 2u);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while (!dispatcher.IsIdle() || results.size() < 2u)
			{
				pool.PumpCompletions();
				dispatcher.DrainCompletions([&] (assets::SIoGroupResult& Result)
				{
					results.push_back(std::move(Result));
				});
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
				const std::span<const uint8> bytes(
					static_cast<const uint8*>(result.Chunks[0].Block.GetData()), result.Chunks[0].StoredSize);
				EXPECT_EQ(std::vector<uint8>(bytes.begin(), bytes.end()), FileBytes(100u + a, 5000u + a * 1000u))
					<< "asset " << a;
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
			EXPECT_TRUE(
				platform::WriteFileAtomic(root / FStringView(files[0]).ToPath(), FileBytes(100u, 5000u), true, &error))
				<< error.CStr();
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
	const SCase cases[] = {
		{ 1u, (3u << 20u) + 4097u, 1u << 20u, 4u },
		{ 17u, (17u << 20u) + 1u, platform::MaxIoRequestBytes, 2u }
	};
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
			batch.Add(
				assets::SIoChunkId::Make(asset, 0u, assets::EIoChunkKind::Bulk), {}, assets::HAsset { 1u, 1u }, 1u);
			ASSERT_EQ(batch.Issue(), 1u);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			while (!dispatcher.IsIdle() || results.empty())
			{
				pool.PumpCompletions();
				dispatcher.DrainCompletions([&] (assets::SIoGroupResult& Result)
				{
					results.push_back(std::move(Result));
				});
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
		const std::span<const uint8> read(
			static_cast<const uint8*>(results[0].Chunks[0].Block.GetData()), results[0].Chunks[0].StoredSize);
		EXPECT_EQ(read.size(), bytes.size());
		EXPECT_TRUE(std::equal(read.begin(), read.end(), bytes.begin(), bytes.end()))
			<< "at byte " << FindWrongByte(read, 200u + c, 0u);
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
	std::vector<FString> Chunks;   // raw bytes, the Header first
	assets::EChunkCodec Codec = assets::EChunkCodec::None;
	std::vector<uint32> HardDependencies;               // a model's, in its Header's order
	std::vector<assets::SDdcValueLocation> Locations;   // its values below the fixture's root, in chunk order
	uint64 Digest = 0u;                                 // PayloadDigest of the payload it must load as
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
		const auto it = std::find_if(
			Assets.begin(), Assets.end(), [&] (const SFixtureAsset& Asset) { return Asset.Number == Number; });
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
	fixture.Assets.push_back(
		SFixtureAsset { .Number = FailingBlob, .Chunks = { FString::Format("fail-decode {}", FailingBlob) } });
	fixture.Assets.push_back(SFixtureAsset {
		.Number = CancelledBlob,
		.Chunks = { FString::Format("blob {} ", CancelledBlob) + Filler(CancelledBlob, 64u) }
	});
	const std::pair<uint32, std::vector<uint32>> models[] = {
		{ ModelLeaf, { 1u, 2u, 3u } },
		{ ModelMiddle, { ModelLeaf, 4u } },
		{ ModelRoot, { ModelMiddle, 5u, 6u } }
	};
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
		asset.Digest = PayloadDigest(
			text.View(), asset.Type == STestAssetTypes::ModelIndex ? &asset.HardDependencies : nullptr, true);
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
			Catalog.Add(
				id, asset.Type, reflect::InvalidTypeId, FString::Format("/Project/D6c/{}", asset.Number).View());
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

	~CManagerRunWorld () { ShutDown(); }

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

	[[nodiscard]] assets::CStreamableManager::CEngineAccess Engine ()
	{
		return test::CStreamableTestAccess::Engine(*Manager);
	}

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
	std::vector<FString> Sequence;   // "frame:asset:change:content version:payload digest", in GetChanges order
	uint32 Published = 0u;           // of the fixture's publishable assets
	uint32 Failed = 0u;              // of blob 101
	uint32 OtherChanges = 0u;        // anything else: must stay 0
	uint32 WrongPayloads = 0u;       // published payloads whose digest is not the fixture's
	FString FirstWrong;
	uint64 ReadFailures = 0u;         // the manager's ReadFailuresTotal: a raw-hash mismatch or a failed read, each a rebuild
	uint32 Rebuilds = 0u;             // the provider's ReportReadFailure calls
	uint64 DeterministicWaits = 0u;   // Pumps whose deterministic wait blocked
	uint32 IdleFilesOpen = 0u;        // the dispatcher's open files once every load settled
	uint64 BackendReads = 0u;         // reads the backend under the dispatcher (or under the fake) was issued in the run
	uint64 BackendFilesOpenAfter = 0u;
	std::vector<uint64> Orders;   // the fake's completion orders (wrapped runs)
	uint32 Violations = 0u;       // the fake's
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
		const auto request = [&] (
			uint32 First,
			uint32 Last,
			std::initializer_list<uint32> More,
			assets::ELoadPriority Priority) -> assets::CStreamableHandle&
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
				if (change.Change == assets::EAssetChange::Published && asset != nullptr && number != FailingBlob
					&& number != CancelledBlob)
				{
					++run.Published;
					const uint64 value = DigestOfSlot(Fixture, *asset, change.Slot);
					digest = FString::Format("{:016x}", value);
					if (value != asset->Digest && run.WrongPayloads++ == 0u)
					{
						const auto* blob = static_cast<const test::STestBlob*>(assets::detail::GetPayload(change.Slot));
						run.FirstWrong = FString::Format(
							"asset {}: '{}'", number,
							blob != nullptr ? blob->Text.View().Left(80u) : FStringView("<null>"));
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
				run.Sequence.push_back(FString::Format(
					"{}:{}:{}:{}:{}", world.Frame, number, static_cast<int>(change.Change), change.ContentVersion,
					digest));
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
				run.Problem = FString::Format(
					"request {} at frame {}: complete {}, failures {}", i, world.Frame, handle.IsComplete(),
					handle.HasFailures());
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
	const std::unique_ptr<IIoBackend> backend = kind == FStringView("blocking")
		? platform::CreateBlockingIoBackend()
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
		FString text = FString::Format(
			"run={} seed={} sequence={:016x} changes={} published={} failed={} other={} wrong={} readfailures={} "
			"rebuilds={} waits={} idlefiles={} reads={} filesafter={} violations={} leaked={} late={} orders={:016x}\n",
			run, bWrapped ? wrap.Seed : 0u, hash::Xxh3_64(joined.View()), result.Sequence.size(), result.Published,
			result.Failed, result.OtherChanges, result.WrongPayloads, result.ReadFailures, result.Rebuilds,
			result.DeterministicWaits, result.IdleFilesOpen, result.BackendReads, result.BackendFilesOpenAfter,
			result.Violations, result.LeakedSlots, CountLateReports(result.Orders), HashOrders(result.Orders));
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
	WriteOutput(
		FString::Format("backend-files-open={} backend-groups-in-flight={}\n", stats.FilesOpen, stats.GroupsInFlight));
	return 0;
}

const bool bManagerRunsChildRegistered = test::RegisterChildMode(ManagerRunsChildMode, &RunManagerRunsChild);

using FRunFigures = std::unordered_map<FString, uint64>;


// One child's runs, as its output says.
struct SChildRuns
{
	test::SProcessResult Process;
	FString Backend;
	std::vector<FRunFigures> Runs;   // each run's figures by key ("sequence" and "orders" read as hexadecimal)
	std::vector<FString> Notes;      // problem, wrong-payload, error lines, and the sequences of runs that differ from run 0
	std::vector<FString> Sequence;   // run 0's full sequence
	uint64 BackendFilesOpen = ~0ull;
};


SChildRuns RunManagerRunsInChild (
	const std::filesystem::path& Root,
	FStringView Kind,
	uint32 Runs,
	std::chrono::seconds Timeout)
{
	SChildRuns result;
	const FString arguments[] = {
		FString(test::ChildModeSwitch) + ManagerRunsChildMode, FString::FromPath(Root), FString(Kind),
		FString::Format("{}", Runs)
	};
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
	ASSERT_EQ(Child.Process.ExitCode, 0)
		<< "-1 is the timeout: a group never reported?\n"
		<< Child.Process.Output.CStr()
		<< FString(errors.RightChop(errors.Len() > 4000u ? errors.Len() - 4000u : 0u)).CStr();
	ASSERT_EQ(Child.Runs.size(), Runs) << Child.Process.Output.CStr();
	EXPECT_EQ(Child.Backend, Backend);
	EXPECT_TRUE(Child.Notes.empty()) << Child.Notes.size()
		<< " note(s), the first: " << (Child.Notes.empty() ? "" : Child.Notes[0].CStr());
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


TEST_F(
	DirectStorageIoBackendTest,
	TheManagerPublishesOneSequenceOfTheSamePayloadsThroughDirectStorageAndTheBlockingBackendTenRunsEach)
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
	EXPECT_EQ(direct.Sequence, blocking.Sequence)
		<< "DirectStorage's first run published another sequence than the blocking backend's";

	const uint64 reference = FigureOf(blocking.Runs[0], "sequence");
	uint64 blockingIdleFiles = 0u;
	uint64 waits = 0u;
	for (uint32 run = 0u; run < Runs; ++run)
	{
		ExpectSoundRun(blocking.Runs[run], fixture, FString::Format("blocking run {}", run));
		ExpectSoundRun(direct.Runs[run], fixture, FString::Format("DirectStorage run {}", run));
		EXPECT_EQ(FigureOf(blocking.Runs[run], "sequence"), reference)
			<< "blocking run " << run << ": another publish sequence than run 0's";
		EXPECT_EQ(FigureOf(direct.Runs[run], "sequence"), reference)
			<< "DirectStorage run " << run << ": another publish sequence than the blocking backend's";
		EXPECT_EQ(FigureOf(direct.Runs[run], "idlefiles"), 0u)
			<< "DirectStorage run " << run << ": an idle DDC file stayed open";
		blockingIdleFiles = std::max(blockingIdleFiles, FigureOf(blocking.Runs[run], "idlefiles"));
		waits += FigureOf(direct.Runs[run], "waits");
	}
	EXPECT_GT(blockingIdleFiles, 0u) << "the blocking backend's runs keep their DDC files in the dispatcher's LRU";
	// How many Pumps had to block for DirectStorage's reads is printed, not judged: it depends on the build and the
	// machine (a Debug main thread often finds them done), and the next test's delays make the wait block every run.
	std::printf(
		"[          ] %u assets in %u files, %u reads a run, %zu changes; 10 + 10 runs: the blocking backend kept up to %llu DDC "
		"files idle, DirectStorage none; %llu DirectStorage Pumps blocked in the deterministic wait\n",
		static_cast<uint32>(fixture.Assets.size()), fixture.Files, fixture.Reads, blocking.Sequence.size(),
		static_cast<unsigned long long>(blockingIdleFiles), static_cast<unsigned long long>(waits));
}

TEST_F(
	DirectStorageIoBackendTest,
	DelayedAndReorderedDirectStorageCompletionsPublishTheBlockingBackendsSequenceForEverySeed)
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
		EXPECT_EQ(FigureOf(run, "sequence"), sequence)
			<< "seed " << seed << ": another publish sequence than the blocking backend's";
		orders.insert(FigureOf(run, "orders"));
		const uint64 late = FigureOf(run, "late");
		reordered += late != 0u ? 1u : 0u;
		lateReports += late;
		waits += FigureOf(run, "waits");
	}
	EXPECT_GE(reordered, runs / 2u) << "the seeds must reorder the completions";
	EXPECT_GE(orders.size(), runs / 2u) << "the seeds must change the completion order (" << orders.size()
		<< " distinct of " << runs << ")";
	EXPECT_GT(waits, 0u) << "the deterministic wait never blocked: the runs would prove nothing";
	std::printf(
		"[          ] %u seeds: %u reordered (%llu reports after a later-issued group's), %zu distinct completion orders, %llu Pumps "
		"blocked in the deterministic wait\n",
		runs, reordered, static_cast<unsigned long long>(lateReports), orders.size(),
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
	GTEST_SKIP()
		<< "a warm DDC is the dev hosts' path: the registry and the build service are dev tools (Release reads a loose cook)";
#else
	FRT_TEST_MEMORY_POOL();
	std::unique_ptr<IIoBackend> backend = CreateBackend(DevHostDesc());
	ASSERT_NE(backend, nullptr);
	ASSERT_EQ(backend->GetName(), FStringView("DirectStorage"));
	test::dataset::SWarmLoadBudgets budgets;
	budgets.LoadMs = assets::bench::SBudget { 300.0 };   // §8.6
	test::dataset::MeasureWarmDdcLoad(
		assets::bench::FixtureSize(10000u), budgets,
		test::dataset::SDataAssetRuntimeDesc { .Backend = std::move(backend) });
#endif
}


// ---------------- GPU writes on a device (M8 decisions 3, 6, 9, 17, 24, 40; piece D8) ----------------

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

// Defined in RHI/D3D12/GpuIoTestSupport.cpp beside GpuTestSupport.h's I/O half, and declared here alone (GpuTestSupport.h
// is an S0 header): the hardware adapter's device for the DirectStorageGpuTest cases, a texture and (D9) a buffer and their
// readbacks on a given device, and a native fence's completed value. A signature that drifts fails to link.
namespace frt::graphics::rhi::gputest
{
FRT_CORE_API void* GetHardwareIoTestDevice (FString* OutError);
FRT_CORE_API void* CreateIoTestTextureOn (
	void* NativeDevice,
	uint32 Width,
	uint32 Height,
	uint32 MipCount,
	FString* OutError);
FRT_CORE_API void ReleaseIoTestTexture (void* Texture);
FRT_CORE_API bool ReadBackIoTestTextureMip (
	void* Texture,
	uint32 Mip,
	const platform::SNativeFence& Fence,
	std::vector<uint8>& Out,
	FString* OutError);
FRT_CORE_API void* CreateIoTestBufferOn (void* NativeDevice, uint64 Bytes, FString* OutError);
FRT_CORE_API void ReleaseIoTestBuffer (void* Buffer);
FRT_CORE_API bool ReadBackIoTestBuffer (
	void* Buffer,
	const platform::SNativeFence& Fence,
	std::vector<uint8>& Out,
	FString* OutError);
FRT_CORE_API uint64 GetNativeFenceCompletedValue (const platform::SNativeFence& Fence);
FRT_CORE_API void SetIoTestReadBackTimeout (uint32 Milliseconds);
FRT_CORE_API bool RemoveIoTestDevice (void* NativeDevice);
}


namespace
{
namespace gputest = graphics::rhi::gputest;

// The row Row of mip Mip of texture Texture as the tests write it, Bytes long: a hash of (texture, mip, row) then a byte
// sequence along the row with no short period, so a write of the wrong source, mip, rows or offset shows; never 0, so a
// texel never written (0) shows too. Cheap enough for 16 MiB mips.
void FillRow (uint8* Out, uint32 Texture, uint32 Mip, uint32 Row, uint32 Bytes)
{
	uint32 seed = (Texture + 1u) * 0x9E3779B1u ^ (Mip + 1u) * 0x85EBCA77u ^ (Row + 1u) * 0xC2B2AE3Du;
	seed ^= seed >> 15u;
	seed *= 0x2C1B3C6Du;
	seed ^= seed >> 12u;
	for (uint32 x = 0u; x < Bytes; ++x)
	{
		Out[x] = static_cast<uint8>((seed + x * 0x9Du + (x >> 8u) * 0x3Bu) | 1u);
	}
}


/**
 * A Width x Height RGBA8 texture of its full mip chain in COMMON on Device: GpuTestSupport's CIoTestTexture on the I/O test
 * device, else the exported functions (the hardware adapter). Id names its texels (FillRow).
 */
class CTestTexture
{
public:
	CTestTexture (void* Device, uint32 InId, uint32 InWidth, uint32 InHeight, uint32 InMips = 0u)
		: Id(InId)
		, Width(InWidth)
		, Height(InHeight)
		, Mips(InMips != 0u ? InMips : assets::ComputeTextureMipCount(InWidth, InHeight))
	{
		if (Device == gputest::GetIoTestDevice())
		{
			Io = std::make_unique<gputest::CIoTestTexture>(Width, Height, Mips);
		}
		else
		{
			Raw = gputest::CreateIoTestTextureOn(Device, Width, Height, Mips, &Error);
		}
	}

	~CTestTexture () { gputest::ReleaseIoTestTexture(Raw); }

	CTestTexture (const CTestTexture&) = delete;
	CTestTexture& operator= (const CTestTexture&) = delete;

	[[nodiscard]] void* GetNative () const { return Io ? Io->GetNative() : Raw; }

	bool ReadBack (uint32 Mip, const platform::SNativeFence& Fence, std::vector<uint8>& Out, FString* OutError)
	{
		return Io
			? Io->ReadBackMip(Mip, Fence, Out, OutError)
			: gputest::ReadBackIoTestTextureMip(Raw, Mip, Fence, Out, OutError);
	}

	const uint32 Id;
	const uint32 Width;
	const uint32 Height;
	const uint32 Mips;
	FString Error;

private:
	std::unique_ptr<gputest::CIoTestTexture> Io;
	void* Raw = nullptr;
};


// A write of mips [First, First + Count) of Texture as one range (MULTIPLE_SUBRESOURCES_RANGE): Source gets the range's
// footprint layout, its padding 0xCD.
SIoRead MakeRangeWrite (
	const CTestTexture& Texture,
	uint32 First,
	uint32 Count,
	std::vector<uint8>& Source,
	uint64 CancelTag = 0u)
{
	std::vector<assets::STextureFootprint> footprints(Count);
	const uint64 total = assets::ComputeTextureFootprints(Texture.Width, Texture.Height, First, Count, footprints);
	Source.assign(static_cast<size_t>(total), 0xCDu);
	for (uint32 i = 0u; i < Count; ++i)
	{
		const assets::STextureFootprint& footprint = footprints[i];
		for (uint32 row = 0u; row < footprint.RowCount; ++row)
		{
			FillRow(
				Source.data() + footprint.Offset + static_cast<uint64>(row) * footprint.RowPitch, Texture.Id, First + i,
				row, footprint.RowBytes);
		}
	}
	SIoRead write;
	write.SourceMemory = Source.data();
	write.Size = static_cast<uint32>(total);
	write.RawSize = write.Size;
	write.NativeResource = Texture.GetNative();
	write.FirstSubresource = static_cast<uint16>(First);
	write.SubresourceCount = static_cast<uint16>(Count);
	write.CancelTag = CancelTag;
	return write;
}

// A write of rows [Top, Bottom) of mip Mip of Texture (TEXTURE_REGION, a band): its rows at the mip's pitch, the last
// unpadded, whether or not they are inside the mip (a bad band's are not).
SIoRead MakeBandWrite (
	const CTestTexture& Texture,
	uint32 Mip,
	uint32 Top,
	uint32 Bottom,
	std::vector<uint8>& Source,
	uint64 CancelTag = 0u)
{
	assets::STextureFootprint footprint;
	(void)assets::ComputeTextureFootprints(
		Texture.Width, Texture.Height, Mip, 1u, std::span<assets::STextureFootprint>(&footprint, 1u));
	const uint64 bytes = assets::GetTextureRowsBytes(footprint.RowPitch, footprint.RowBytes, Bottom - Top);
	Source.assign(static_cast<size_t>(bytes), 0xCDu);
	for (uint32 row = Top; row < Bottom; ++row)
	{
		FillRow(
			Source.data() + static_cast<size_t>(row - Top) * footprint.RowPitch, Texture.Id, Mip, row,
			footprint.RowBytes);
	}
	SIoRead write;
	write.SourceMemory = Source.data();
	write.Size = static_cast<uint32>(bytes);
	write.RawSize = write.Size;
	write.NativeResource = Texture.GetNative();
	write.FirstSubresource = static_cast<uint16>(Mip);
	write.SubresourceCount = 1u;
	write.RegionTop = Top;
	write.RegionBottom = Bottom;
	write.CancelTag = CancelTag;
	return write;
}

// Mip of Texture as FillRow writes it: tight rows.
std::vector<uint8> ExpectedMip (const CTestTexture& Texture, uint32 Mip)
{
	const uint32 width = std::max(Texture.Width >> Mip, 1u);
	const uint32 height = std::max(Texture.Height >> Mip, 1u);
	std::vector<uint8> bytes(static_cast<size_t>(width) * 4u * height);
	for (uint32 row = 0u; row < height; ++row)
	{
		FillRow(bytes.data() + static_cast<size_t>(row) * width * 4u, Texture.Id, Mip, row, width * 4u);
	}
	return bytes;
}

// Whether mips [First, First + Count) of Texture read back as written, after Fence; names the first wrong byte.
::testing::AssertionResult ReadsBackAsWritten (
	CTestTexture& Texture,
	const platform::SNativeFence& Fence,
	uint32 First,
	uint32 Count)
{
	for (uint32 mip = First; mip < First + Count; ++mip)
	{
		std::vector<uint8> bytes;
		FString error;
		if (!Texture.ReadBack(mip, Fence, bytes, &error))
		{
			return ::testing::AssertionFailure() << "texture " << Texture.Id << " mip " << mip << ": " << error.CStr();
		}
		const std::vector<uint8> expected = ExpectedMip(Texture, mip);
		if (bytes.size() != expected.size())
		{
			return ::testing::AssertionFailure() << "texture " << Texture.Id << " mip " << mip << ": " << bytes.size()
				<< " bytes, not " << expected.size();
		}
		const auto wrong = std::mismatch(bytes.begin(), bytes.end(), expected.begin());
		if (wrong.first != bytes.end())
		{
			return ::testing::AssertionFailure()
				<< "texture " << Texture.Id << " (" << Texture.Width << "x" << Texture.Height << ") mip " << mip
				<< ": byte " << (wrong.first - bytes.begin()) << " is " << uint32(*wrong.first) << ", not "
				<< uint32(*wrong.second);
		}
	}
	return ::testing::AssertionSuccess();
}

// Bytes [Offset, Offset + Count) of test buffer Buffer as the tests write them (M9a decision 27): each 64 KiB block starts
// from a hash of (buffer, block), then a byte sequence along it with no short period, so a write of the wrong source or
// at the wrong offset shows; never 0, so a byte never written (0) shows too. Cheap enough for 16 MiB.
void FillBufferBytes (uint8* Out, uint32 Buffer, uint64 Offset, size_t Count)
{
	constexpr uint32 BlockShift = 16u;
	uint64 block = ~0ull;
	uint8 seed = 0u;
	for (size_t i = 0u; i < Count; ++i)
	{
		const uint64 x = Offset + i;
		if ((x >> BlockShift) != block)
		{
			block = x >> BlockShift;
			uint64 value = (uint64 { Buffer } + 1u) * 0x9E3779B97F4A7C15ull ^ (block + 1u) * 0xBF58476D1CE4E5B9ull;
			value ^= value >> 31u;
			seed = static_cast<uint8>(value ^ (value >> 17u));
		}
		Out[i] = static_cast<uint8>((seed + x * 0x9Du + (x >> 8u) * 0x3Bu) | 1u);
	}
}


/**
 * A Size-byte buffer in COMMON on Device (M9a decision 27): GpuTestSupport's CIoTestBuffer on the I/O test device, else the
 * exported functions (the hardware adapter). Bytes are its contents as the tests write them (FillBufferBytes of its Id),
 * the source of its writes, kept as long as it is.
 */
class CTestBuffer
{
public:
	CTestBuffer (void* Device, uint32 InId, uint64 InSize)
		: Id(InId)
		, Size(InSize)
		, Bytes(MakeBytes(InId, InSize))
	{
		if (Device == gputest::GetIoTestDevice())
		{
			Io = std::make_unique<gputest::CIoTestBuffer>(Size);
		}
		else
		{
			Raw = gputest::CreateIoTestBufferOn(Device, Size, &Error);
		}
	}

	~CTestBuffer () { gputest::ReleaseIoTestBuffer(Raw); }

	CTestBuffer (const CTestBuffer&) = delete;
	CTestBuffer& operator= (const CTestBuffer&) = delete;

	[[nodiscard]] void* GetNative () const { return Io ? Io->GetNative() : Raw; }

	bool ReadBack (const platform::SNativeFence& Fence, std::vector<uint8>& Out, FString* OutError)
	{
		return Io ? Io->ReadBack(Fence, Out, OutError) : gputest::ReadBackIoTestBuffer(Raw, Fence, Out, OutError);
	}

	const uint32 Id;
	const uint64 Size;
	const std::vector<uint8> Bytes;
	FString Error;

private:
	static std::vector<uint8> MakeBytes (uint32 Id, uint64 Size)
	{
		std::vector<uint8> bytes(static_cast<size_t>(Size));
		FillBufferBytes(bytes.data(), Id, 0u, bytes.size());
		return bytes;
	}

	std::unique_ptr<gputest::CIoTestBuffer> Io;
	void* Raw = nullptr;
};


// One write of Size bytes at Offset of Buffer from Source (a buffer write: SubresourceCount 0).
SIoRead MakeBufferWrite (void* NativeBuffer, uint64 Offset, const void* Source, uint32 Size, uint64 CancelTag = 0u)
{
	SIoRead write;
	write.SourceMemory = Source;
	write.Size = Size;
	write.RawSize = Size;
	write.NativeResource = NativeBuffer;
	write.SubresourceCount = 0u;
	write.BufferOffset = Offset;
	write.CancelTag = CancelTag;
	return write;
}

// Bytes [Begin, End) of Buffer from its own Bytes as Pieces writes at increasing offsets - the GpuGeometry pool's split of a
// stream, all in one group - their bounds at Begin + (End - Begin) * i / Pieces (odd offsets and sizes for an odd range).
void AddBufferWrites (
	const CTestBuffer& Buffer,
	uint64 Begin,
	uint64 End,
	uint32 Pieces,
	std::vector<SIoRead>& Out,
	uint64 CancelTag = 0u)
{
	for (uint32 i = 0u; i < Pieces; ++i)
	{
		const uint64 from = Begin + (End - Begin) * i / Pieces;
		const uint64 to = Begin + (End - Begin) * (i + 1u) / Pieces;
		Out.push_back(MakeBufferWrite(
			Buffer.GetNative(), from, Buffer.Bytes.data() + from, static_cast<uint32>(to - from), CancelTag));
	}
}

// Where two buffers of one size differ: how many bytes, and the first of them with their offsets and both values. What wrote
// there can be told from that: a write's own bytes, another resource's, or one flipped bit.
FString DescribeDifference (std::span<const uint8> Bytes, std::span<const uint8> Expected)
{
	constexpr uint32 MaxListed = 16u;
	uint64 count = 0u;
	uint64 last = 0u;
	FString listed;
	for (uint64 i = 0u; i < Bytes.size(); ++i)
	{
		if (Bytes[i] == Expected[i])
		{
			continue;
		}
		if (count++ < MaxListed)
		{
			listed.AppendFormat(
				"{}byte {} is {}, not {}", listed.IsEmpty() ? "" : "; ", i, uint32 { Bytes[i] },
				uint32 { Expected[i] });
		}
		last = i;
	}
	return count == 0u
		? FString("no byte differs")
		: FString::Format("{} byte(s) differ, the last at {}: {}", count, last, listed);
}

// Whether Buffer reads back, after Fence, as Expected; names what differs.
::testing::AssertionResult BufferReadsBackAs (
	CTestBuffer& Buffer,
	const platform::SNativeFence& Fence,
	std::span<const uint8> Expected)
{
	std::vector<uint8> bytes;
	FString error;
	if (!Buffer.ReadBack(Fence, bytes, &error))
	{
		return ::testing::AssertionFailure() << "buffer " << Buffer.Id << ": " << error.CStr();
	}
	if (bytes.size() != Buffer.Size)
	{
		return ::testing::AssertionFailure()
			<< "buffer " << Buffer.Id << ": " << bytes.size() << " bytes, not " << Buffer.Size;
	}
	if (std::memcmp(bytes.data(), Expected.data(), bytes.size()) != 0)
	{
		return ::testing::AssertionFailure() << "buffer " << Buffer.Id << " (" << Buffer.Size
			<< " bytes): " << DescribeDifference(bytes, Expected).CStr();
	}
	return ::testing::AssertionSuccess();
}

// Whether Buffer reads back, after Fence, as its Bytes in [Begin, End) and zero elsewhere (a committed buffer starts
// zero-filled: a write that landed outside its range shows).
::testing::AssertionResult BufferReadsBackAsWritten (
	CTestBuffer& Buffer,
	const platform::SNativeFence& Fence,
	uint64 Begin,
	uint64 End)
{
	std::vector<uint8> expected(static_cast<size_t>(Buffer.Size), uint8 { 0u });
	std::memcpy(expected.data() + Begin, Buffer.Bytes.data() + Begin, static_cast<size_t>(End - Begin));
	const ::testing::AssertionResult result = BufferReadsBackAs(Buffer, Fence, expected);
	if (!result)
	{
		return ::testing::AssertionFailure() << result.message() << " (written [" << Begin << ", " << End << "))";
	}
	return result;
}


/**
 * The GPU writes' sink: each report with what GetGpuFence answered for its batch at that moment and the fence's completed
 * value then (decision 9: a GPU batch is reported only once its fence reached the batch's value). A report of a batch
 * with a fence that had not reached its value is a violation. Notifies under its lock (CRecordingSink's reason).
 */
class CGpuSink final : public platform::IIoCompletionSink
{
public:
	struct SReport
	{
		uint64 Batch = 0u;
		SIoGroupStatus Status;
		bool bFence = false;
		platform::SNativeFence Fence;
		uint64 Completed = 0u;
		uint32 Call = 0u;
	};


	// bFakeFences: Backend is a CFakeIoBackend, whose fences are SFakeGpuFence objects, not native ones.
	explicit CGpuSink (const IIoBackend& InBackend, bool bInFakeFences = false)
		: Backend(InBackend)
		, bFakeFences(bInFakeFences)
	{}

	virtual void OnGroupsComplete (HIoBatch Batch, std::span<const SIoGroupStatus> Groups) override
	{
		platform::SNativeFence fence;
		const bool bFence = Backend.GetGpuFence(Batch, fence);
		const uint64 completed = !bFence ? 0u
			: bFakeFences ? test::GetFakeFenceCompletedValue(fence)
			: gputest::GetNativeFenceCompletedValue(fence);
		const std::lock_guard lock(Mutex);
		++Calls;
		for (const SIoGroupStatus& status : Groups)
		{
			Reports.push_back(SReport { Batch.Value, status, bFence, fence, completed, Calls });
			FencedReports += bFence ? 1u : 0u;
			Violations += bFence && completed < fence.Value ? 1u : 0u;
		}
		Changed.notify_all();
	}

	bool WaitFor (size_t Count, std::chrono::milliseconds Timeout = std::chrono::seconds(60))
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

	// Batch's reports in group order.
	std::vector<SReport> Of (HIoBatch Batch)
	{
		std::vector<SReport> reports;
		{
			const std::lock_guard lock(Mutex);
			std::copy_if(
				Reports.begin(), Reports.end(), std::back_inserter(reports),
				[&] (const SReport& Report) { return Report.Batch == Batch.Value; });
		}
		std::sort(
			reports.begin(), reports.end(),
			[] (const SReport& A, const SReport& B) { return A.Status.Group < B.Status.Group; });
		return reports;
	}

	uint32 GetViolations ()
	{
		const std::lock_guard lock(Mutex);
		return Violations;
	}

	uint32 GetFencedReports ()
	{
		const std::lock_guard lock(Mutex);
		return FencedReports;
	}

private:
	const IIoBackend& Backend;
	const bool bFakeFences;
	std::mutex Mutex;
	std::condition_variable Changed;
	std::vector<SReport> Reports;
	uint32 Calls = 0u;
	uint32 FencedReports = 0u;
	uint32 Violations = 0u;
};


/**
 * Declared after everything a test's GPU batches read, write or report to - their sources, their textures and their sink
 * - so that on every way out of the test, a failed ASSERT or a timed-out wait included, the backend goes first: its
 * destructor reports every batch (a GPU batch after GpuDrainTimeout at most) to a sink still alive, and DirectStorage
 * never reads a freed source or writes a released texture. A backend the test reset already is left alone; Dismiss keeps
 * it for a later scope.
 */
class CBackendFirst
{
public:
	explicit CBackendFirst (std::unique_ptr<IIoBackend>& InBackend) noexcept
		: Backend(&InBackend)
	{}

	~CBackendFirst ()
	{
		if (Backend != nullptr)
		{
			Backend->reset();
		}
	}

	CBackendFirst (const CBackendFirst&) = delete;
	CBackendFirst& operator= (const CBackendFirst&) = delete;

	void Dismiss () noexcept { Backend = nullptr; }

private:
	std::unique_ptr<IIoBackend>* Backend;
};


// DirectStorage's error-record lines (RetrieveErrorRecords) in a capture: none is expected where every write is valid.
uint32 CountDirectStorageErrors (const test::CLogCapture& Capture)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains("request(s) failed") || entry.Line.Contains("command(s) failed") ? 1u : 0u;
	}
	return count;
}

// The I/O test device (WARP, D8's probe), or a test failure naming why it is missing.
void* IoTestDevice ()
{
	FString error;
	void* const device = gputest::GetIoTestDevice(&error);
	EXPECT_NE(device, nullptr) << error.CStr();
	EXPECT_FALSE(gputest::IsIoTestDeviceHardware()) << "D8's probe found DirectStorage 1.3.0 takes WARP";
	return device;
}

// FRT_GPU_TESTS=1: the hardware adapter's tests run (verify's Core-Test GPU tests step, under the GPU lock; decision 40).
bool AreGpuTestsOn ()
{
	const std::optional<FString> value = platform::GetEnvironmentValue("FRT_GPU_TESTS");
	return value.has_value() && FStringView(*value) == FStringView("1");
}

/**
 * Issues GPU batches of random sizes on Device (1 to 3 textures each, every mip its own write, one group a texture; a
 * side up to MaxSide, or one batch in eight up to LargeSide; Normal or High at random), as frames would: after each issue it
 * publishes as the GpuTextures pool will - the unpublished batches in issue order, stopping at the first not yet reported -
 * checking at each publication that the batch's fence is reached, and reads the first and last mip of every texture of
 * one published batch in five back. Every report is counted against its fence by the sink. Returns how many batches were
 * reported after a batch issued after them. With bBuffers (M9a decision 27), each batch also writes 0 to 2 buffers, one
 * group each, after its textures: up to MaxSide * MaxSide * 4 bytes, or one buffer in eight up to 20 MiB, in writes of at
 * most GetMaxReadBytes() at increasing offsets. Half of them, at random, are split as the GpuGeometry pool splits a stream
 * - writes of GetMaxReadBytes(), the last shorter - and read back whole where their batch's textures are; the other half
 * start with a write of an odd length below that, so every later write of the buffer is at an odd offset from an unaligned
 * source address, and each such buffer is read back whole at its batch's publication (on the hardware adapter the pool's
 * split alone never leaves offsets 0 and 16 MiB or the vector's aligned base: D9's review).
 */
uint32 RunGpuBatches (
	void* Device,
	uint32 Batches,
	uint32 MaxSide,
	uint32 LargeSide,
	uint64 Seed,
	bool bBuffers = false)
{
	std::unique_ptr<IIoBackend> backend;
	{
		FString error;
		backend = platform::CreateHostIoBackend(DevHostDesc(), &error);
		EXPECT_NE(backend, nullptr) << error.CStr();
		if (backend == nullptr)
		{
			return 0u;
		}
	}
	test::CLogCapture capture;
	backend->AttachGpuDevice(Device);
	CGpuSink sink(*backend);
	std::mt19937_64 random(Seed);
	struct SIssued
	{
		HIoBatch Batch;
		uint32 Groups = 0u;
		std::vector<std::unique_ptr<CTestTexture>> Textures;
		std::vector<std::unique_ptr<CTestBuffer>> Buffers;
		std::vector<uint8> OddOffsets;   // per buffer: written at odd offsets (read back at every publication)
		std::deque<std::vector<uint8>> Sources;
	};
	const uint32 maxWriteBytes = backend->GetMaxReadBytes();
	uint32 buffersWritten = 0u;
	uint32 buffersSplit = 0u;
	uint32 buffersAtOddOffsets = 0u;
	uint32 oddBuffersReadBack = 0u;
	std::deque<SIssued> unpublished;
	CBackendFirst backendFirst(backend);
	std::vector<uint64> issueOrder;
	std::vector<uint64> publishOrder;
	uint32 nextTexture = 0u;
	size_t groupsIssued = 0u;
	const auto publish = [&] ()
	{
		while (!unpublished.empty() && sink.Of(unpublished.front().Batch).size() == unpublished.front().Groups)
		{
			SIssued& front = unpublished.front();
			platform::SNativeFence fence;
			EXPECT_TRUE(backend->GetGpuFence(front.Batch, fence)) << "batch " << front.Batch.Value;
			EXPECT_GE(gputest::GetNativeFenceCompletedValue(fence), fence.Value)
				<< "batch " << front.Batch.Value << ": published before its fence";
			for (const CGpuSink::SReport& report : sink.Of(front.Batch))
			{
				EXPECT_FALSE(report.Status.bFailed)
					<< "batch " << front.Batch.Value << " group " << report.Status.Group;
			}
			const bool bReadBack = publishOrder.size() % 5u == 0u;
			if (bReadBack)
			{
				for (std::unique_ptr<CTestTexture>& texture : front.Textures)
				{
					EXPECT_TRUE(ReadsBackAsWritten(*texture, fence, 0u, 1u));
					EXPECT_TRUE(ReadsBackAsWritten(*texture, fence, texture->Mips - 1u, 1u));
				}
			}
			for (size_t n = 0u; n < front.Buffers.size(); ++n)
			{
				if (bReadBack || front.OddOffsets[n] != 0u)
				{
					EXPECT_TRUE(BufferReadsBackAsWritten(*front.Buffers[n], fence, 0u, front.Buffers[n]->Size));
					oddBuffersReadBack += front.OddOffsets[n] != 0u ? 1u : 0u;
				}
			}
			publishOrder.push_back(front.Batch.Value);
			unpublished.pop_front();
		}
	};
	for (uint32 b = 0u; b < Batches; ++b)
	{
		SIssued& issued = unpublished.emplace_back();
		std::vector<SIoRead> writes;
		std::vector<uint32> groupEnds;
		const uint32 side = random() % 8u == 0u ? LargeSide : MaxSide;
		const uint32 textures = 1u + static_cast<uint32>(random() % 3u);
		for (uint32 t = 0u; t < textures; ++t)
		{
			const uint32 width = 1u + static_cast<uint32>(random() % side);
			const uint32 height = 1u + static_cast<uint32>(random() % side);
			CTestTexture& texture =
				*issued.Textures.emplace_back(std::make_unique<CTestTexture>(Device, nextTexture++, width, height));
			EXPECT_NE(texture.GetNative(), nullptr) << texture.Error.CStr();
			for (uint32 mip = 0u; mip < texture.Mips; ++mip)
			{
				writes.push_back(MakeRangeWrite(texture, mip, 1u, issued.Sources.emplace_back()));
			}
			groupEnds.push_back(static_cast<uint32>(writes.size()));
		}
		const uint32 buffers = bBuffers ? static_cast<uint32>(random() % 3u) : 0u;
		for (uint32 n = 0u; n < buffers; ++n)
		{
			const uint64 limit = random() % 8u == 0u ? uint64 { 20u << 20u } : uint64 { MaxSide } * MaxSide * 4u;
			const uint64 size = 1u + random() % limit;
			CTestBuffer& buffer =
				*issued.Buffers.emplace_back(std::make_unique<CTestBuffer>(Device, nextTexture++, size));
			EXPECT_NE(buffer.GetNative(), nullptr) << buffer.Error.CStr();
			// The first write: GetMaxReadBytes() (or the whole buffer), or an odd length in [1, that] - after which every
			// write of the buffer starts at an odd offset (GetMaxReadBytes() is even) from an unaligned source address.
			const uint64 whole = std::min<uint64>(maxWriteBytes, size);
			const uint64 first = random() % 2u == 0u ? whole : 1u + 2u * (random() % ((whole + 1u) / 2u));
			for (uint64 offset = 0u; offset < size;)
			{
				const uint64 bytes = offset == 0u ? first : std::min<uint64>(maxWriteBytes, size - offset);
				writes.push_back(MakeBufferWrite(
					buffer.GetNative(), offset, buffer.Bytes.data() + offset, static_cast<uint32>(bytes)));
				offset += bytes;
			}
			groupEnds.push_back(static_cast<uint32>(writes.size()));
			issued.OddOffsets.push_back(first < whole ? 1u : 0u);
			++buffersWritten;
			buffersSplit += size > maxWriteBytes ? 1u : 0u;
			buffersAtOddOffsets += first < whole ? 1u : 0u;
		}
		issued.Groups = textures + buffers;
		groupsIssued += textures + buffers;
		const platform::EIoPriority priority =
			random() % 2u == 0u ? platform::EIoPriority::Normal : platform::EIoPriority::High;
		issued.Batch = backend->Issue(writes, groupEnds, priority, sink);
		issueOrder.push_back(issued.Batch.Value);
		publish();
	}
	EXPECT_TRUE(sink.WaitFor(groupsIssued)) << sink.GetCount() << " of " << groupsIssued << " groups reported";
	publish();
	EXPECT_TRUE(unpublished.empty());
	EXPECT_EQ(publishOrder, issueOrder) << "published in issue order";

	// Every group exactly once; every report saw its batch's fence reached.
	const std::vector<CGpuSink::SReport> reports = sink.GetReports();
	EXPECT_EQ(reports.size(), groupsIssued);
	EXPECT_EQ(sink.GetFencedReports(), groupsIssued);
	EXPECT_EQ(sink.GetViolations(), 0u) << "a GPU batch was reported before its fence reached its value";
	uint32 lateReports = 0u;
	uint64 latest = 0u;
	for (const CGpuSink::SReport& report : reports)
	{
		lateReports += report.Batch < latest ? 1u : 0u;
		latest = std::max(latest, report.Batch);
	}
	backend->AttachGpuDevice(nullptr);
	const platform::SIoBackendStats stats = backend->GetStats();
	EXPECT_EQ(stats.GroupsFailed, 0u);
	EXPECT_EQ(stats.GroupsInFlight, 0u);
	EXPECT_EQ(stats.ReadsInFlight, 0u);
	backend.reset();
	EXPECT_EQ(CountDirectStorageErrors(capture), 0u);
	if (bBuffers)
	{
		EXPECT_GT(oddBuffersReadBack, 0u) << "no buffer written at odd offsets was read back";
		EXPECT_EQ(oddBuffersReadBack, buffersAtOddOffsets) << "every buffer written at odd offsets is read back";
	}
	std::printf(
		"[          ] %u batches, %zu groups (%u buffers, %u split, %u at odd offsets), %u reported after a later-issued batch, "
		"%u fenced reports, %u before their fence\n",
		Batches, groupsIssued, buffersWritten, buffersSplit, buffersAtOddOffsets, lateReports, sink.GetFencedReports(),
		sink.GetViolations());
	return lateReports;
}

/**
 * A batch of three groups on Device whose middle group writes a band past its subresource: that group fails alone, without
 * the refusal flag and with one line naming the rows, before DirectStorage sees it - which would fail every later GPU write
 * on the device (D8's probe) - so its neighbours land and read back equal, DirectStorage logs no error record, and the
 * next batch, the middle texture written whole, lands too. A write of the wrong size fails the same way.
 */
void RunBadBand (void* Device)
{
	std::unique_ptr<IIoBackend> backend;
	{
		FString error;
		backend = platform::CreateHostIoBackend(DevHostDesc(), &error);
		ASSERT_NE(backend, nullptr) << error.CStr();
	}
	test::CLogCapture capture;
	backend->AttachGpuDevice(Device);
	CTestTexture first(Device, 1u, 256u, 256u);
	CTestTexture middle(Device, 2u, 256u, 256u);
	CTestTexture last(Device, 3u, 256u, 256u);
	ASSERT_TRUE(first.GetNative() != nullptr && middle.GetNative() != nullptr && last.GetNative() != nullptr);
	std::deque<std::vector<uint8>> sources;
	std::vector<SIoRead> writes;
	writes.push_back(MakeRangeWrite(first, 0u, first.Mips, sources.emplace_back()));
	writes.push_back(MakeBandWrite(middle, 1u, 32u, 160u, sources.emplace_back()));   // mip 1 has 128 rows
	writes.push_back(MakeRangeWrite(last, 0u, last.Mips, sources.emplace_back()));
	const uint32 groupEnds[] = { 1u, 2u, 3u };
	CGpuSink sink(*backend);
	CBackendFirst backendFirst(backend);
	const HIoBatch batch = backend->Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(sink.WaitFor(3u));
	const std::vector<CGpuSink::SReport> reports = sink.Of(batch);
	ASSERT_EQ(reports.size(), 3u);
	EXPECT_FALSE(reports[0].Status.bFailed);
	EXPECT_TRUE(reports[1].Status.bFailed);
	EXPECT_FALSE(reports[1].Status.bRefused) << "a bad band is the caller's error, not a write the backend never takes";
	EXPECT_EQ(reports[1].Status.FirstFailure, 1u);
	EXPECT_FALSE(reports[2].Status.bFailed);
	EXPECT_EQ(reports[0].Call, reports[2].Call) << "a GPU batch reports whole";
	platform::SNativeFence fence;
	ASSERT_TRUE(backend->GetGpuFence(batch, fence));
	EXPECT_TRUE(ReadsBackAsWritten(first, fence, 0u, first.Mips));
	EXPECT_TRUE(ReadsBackAsWritten(last, fence, 0u, last.Mips));

	// The next batch lands: the bad band never reached DirectStorage. Its second group writes the wrong size.
	std::vector<SIoRead> again;
	again.push_back(MakeRangeWrite(middle, 0u, middle.Mips, sources.emplace_back()));
	SIoRead wrongSize = MakeRangeWrite(first, 0u, 1u, sources.emplace_back());
	wrongSize.Size -= 4u;
	wrongSize.RawSize = wrongSize.Size;
	again.push_back(wrongSize);
	const uint32 againEnds[] = { 1u, 2u };
	const HIoBatch next = backend->Issue(again, againEnds, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(sink.WaitFor(5u));
	const std::vector<CGpuSink::SReport> nextReports = sink.Of(next);
	ASSERT_EQ(nextReports.size(), 2u);
	EXPECT_FALSE(nextReports[0].Status.bFailed);
	EXPECT_TRUE(nextReports[1].Status.bFailed && !nextReports[1].Status.bRefused && !nextReports[1].Status.bCancelled);
	ASSERT_TRUE(backend->GetGpuFence(next, fence));
	EXPECT_TRUE(ReadsBackAsWritten(middle, fence, 0u, middle.Mips));
	EXPECT_EQ(sink.GetViolations(), 0u);
	backend->AttachGpuDevice(nullptr);
	backend.reset();

	uint32 named = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		named += entry.Line.Contains("rows [32, 160) of subresource 1, which has 128") ? 1u : 0u;
	}
	EXPECT_EQ(named, 1u) << "the bad band is logged once, naming its rows";
	EXPECT_EQ(CountDirectStorageErrors(capture), 0u) << "DirectStorage never saw a bad request";
}

constexpr FStringLiteral RemovedDeviceChildMode = "dstorage-removed-device";

/**
 * The removed-device child (a process of its own: removing the WARP device removes it for the whole process): four 16 MiB
 * writes on the WARP device's Normal queue, which a first small batch made, the device removed right after their Issue.
 * Prints one line - whether the batch reported within 30 s, after how long, its groups, how many failed, how many reports
 * saw the fence at UINT64_MAX, and in how many sink calls - then lets the backend go.
 */
int RunRemovedDeviceChild (std::span<const FString> /*Arguments*/)
{
	FString error;
	void* const device = gputest::GetIoTestDevice(&error);
	std::unique_ptr<IIoBackend> backend =
		device != nullptr ? platform::CreateHostIoBackend(DevHostDesc(), &error) : nullptr;
	if (backend == nullptr)
	{
		WriteOutput(FString::Format("error=no WARP device or backend: {}\n", error));
		return 1;
	}
	backend->AttachGpuDevice(device);
	std::vector<std::unique_ptr<CTestTexture>> textures;
	std::deque<std::vector<uint8>> sources;
	std::vector<SIoRead> writes;
	std::vector<uint32> groupEnds;
	for (uint32 t = 0u; t < 4u; ++t)
	{
		CTestTexture& texture =
			*textures.emplace_back(std::make_unique<CTestTexture>(device, 80u + t, 2048u, 2048u, 1u));
		writes.push_back(MakeRangeWrite(texture, 0u, 1u, sources.emplace_back()));
		groupEnds.push_back(static_cast<uint32>(writes.size()));
	}
	CTestTexture first(device, 84u, 4u, 4u, 1u);
	CGpuSink sink(*backend);
	CBackendFirst backendFirst(backend);
	const SIoRead firstWrite = MakeRangeWrite(first, 0u, 1u, sources.emplace_back());
	const uint32 firstEnd[] = { 1u };
	(void)backend->Issue(std::span<const SIoRead>(&firstWrite, 1u), firstEnd, platform::EIoPriority::Normal, sink);
	if (!sink.WaitFor(1u))
	{
		WriteOutput(FString("error=the first batch never reported\n"));
		return 1;
	}
	const auto start = std::chrono::steady_clock::now();
	const HIoBatch batch = backend->Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	if (!gputest::RemoveIoTestDevice(device))
	{
		WriteOutput(FString("error=RemoveIoTestDevice could not remove the device\n"));
		return 1;
	}
	const bool bReported = sink.WaitFor(1u + groupEnds.size(), std::chrono::seconds(30));
	const auto ms =
		std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
	uint32 failed = 0u;
	uint32 removedFence = 0u;
	std::vector<uint32> calls;
	const std::vector<CGpuSink::SReport> reports = sink.Of(batch);
	for (const CGpuSink::SReport& report : reports)
	{
		failed += report.Status.bFailed ? 1u : 0u;
		removedFence += report.bFence && report.Completed == UINT64_MAX ? 1u : 0u;
		if (std::find(calls.begin(), calls.end(), report.Call) == calls.end())
		{
			calls.push_back(report.Call);
		}
	}
	WriteOutput(FString::Format(
		"removed reported={} ms={} groups={} failed={} removedfence={} calls={}\n", bReported ? 1 : 0, ms,
		reports.size(), failed, removedFence, calls.size()));
	return 0;
}

const bool bRemovedDeviceChildRegistered = test::RegisterChildMode(RemovedDeviceChildMode, &RunRemovedDeviceChild);

constexpr FStringLiteral FirstGpuQueueChildMode = "dstorage-first-gpu-queue";

/**
 * The first-GPU-queue child (a process of its own: what it guards against crashes its process or loses a read for good).
 * Rounds times: a new backend - so a new DirectStorage factory, whose first memory-source queue on a device makes that
 * device's staging resources and registers their buffers on its IoRings - reads File at Normal priority in one batch:
 * FirstGpuQueueFillerGroups groups of one 256 KiB read each into one scratch buffer of 256 KiB (512 MiB in all, so
 * DirectStorage still reads while the GPU queue is made, its staging heap included), then FirstGpuQueueGroups groups of
 * one 64 KiB read each into destinations of their own. Once the first group reported, with the others on DirectStorage's
 * file queue, it issues a one-write GPU batch on the I/O test device: the backend's first GPU batch, so it makes the
 * first GPU queue. Every group must report within 20 s, unfailed, the 64 KiB ones with File's bytes, and the GPU write
 * must land. Prints "first-gpu-queue rounds=<n> lost=<groups never reported> wrong=<groups failed or with wrong bytes>
 * gpu=<GPU writes failed or wrong>"; after a lost group it ends at once (the backend could never be destroyed: it waits
 * for every group).
 * Arguments: <file> <seed> <file size> <rounds>.
 */
constexpr uint32 FirstGpuQueueGroups = 1024u;
constexpr uint32 FirstGpuQueueReadBytes = 64u << 10u;
constexpr uint32 FirstGpuQueueFillerGroups = 2048u;
constexpr uint32 FirstGpuQueueFillerBytes = 256u << 10u;

int RunFirstGpuQueueChild (std::span<const FString> Arguments)
{
	if (Arguments.size() != 4u)
	{
		return 2;
	}
	const uint64 seed = Arguments[1].View().ToUInt64().value_or(0u);
	const uint32 fileSize = Arguments[2].View().ToUInt32().value_or(0u);
	const uint32 rounds = Arguments[3].View().ToUInt32().value_or(0u);
	FString error;
	void* const device = gputest::GetIoTestDevice(&error);
	if (device == nullptr || fileSize < FirstGpuQueueFillerBytes)
	{
		WriteOutput(FString::Format("error=no I/O test device ({}) or a file of {} bytes\n", error, fileSize));
		return 1;
	}
	const uint32 blocks = fileSize / FirstGpuQueueReadBytes;
	const uint32 fillerBlocks = fileSize / FirstGpuQueueFillerBytes;
	std::vector<uint8> destination(static_cast<size_t>(FirstGpuQueueGroups) * FirstGpuQueueReadBytes);
	std::vector<uint8> scratch(FirstGpuQueueFillerBytes);
	constexpr uint32 Groups = FirstGpuQueueFillerGroups + FirstGpuQueueGroups;
	uint32 lost = 0u;
	uint32 wrong = 0u;
	uint32 gpu = 0u;
	uint32 round = 0u;
	const auto report = [&] ()
	{
		WriteOutput(FString::Format("first-gpu-queue rounds={} lost={} wrong={} gpu={}\n", round, lost, wrong, gpu));
	};
	for (; round < rounds; ++round)
	{
		std::unique_ptr<IIoBackend> backend = platform::CreateHostIoBackend(DevHostDesc(), &error);
		const HIoFile file = backend != nullptr ? backend->OpenFile(Arguments[0], &error) : HIoFile {};
		if (!file.IsValid())
		{
			WriteOutput(FString::Format("error=no backend or file: {}\n", error));
			return 1;
		}
		backend->AttachGpuDevice(device);
		std::fill(destination.begin(), destination.end(), uint8 { 0xCDu });
		std::vector<SIoRead> reads;
		std::vector<uint32> groupEnds;
		for (uint32 g = 0u; g < FirstGpuQueueFillerGroups; ++g)
		{
			reads.push_back(MakeRead(file, uint64 { (g * 7u) % fillerBlocks } * FirstGpuQueueFillerBytes, scratch));
			groupEnds.push_back(g + 1u);
		}
		for (uint32 g = 0u; g < FirstGpuQueueGroups; ++g)
		{
			const uint64 offset = uint64 { (g * 37u) % blocks } * FirstGpuQueueReadBytes;
			const std::span<uint8> into =
				std::span<uint8>(destination).subspan(size_t { g } * FirstGpuQueueReadBytes, FirstGpuQueueReadBytes);
			reads.push_back(MakeRead(file, offset, into));
			groupEnds.push_back(FirstGpuQueueFillerGroups + g + 1u);
		}
		CTestTexture texture(device, 900u + round, 64u, 64u, 1u);
		std::deque<std::vector<uint8>> sources;
		const SIoRead write = MakeRangeWrite(texture, 0u, 1u, sources.emplace_back());
		const uint32 writeEnd[] = { 1u };
		CSink sink;
		CGpuSink gpuSink(*backend);
		CBackendFirst backendFirst(backend);
		(void)backend->Issue(reads, groupEnds, platform::EIoPriority::Normal, sink);
		// The first group reported: the I/O thread took the batch onto the file queue, and DirectStorage reads the rest.
		const bool bStarted = sink.WaitFor(1u, std::chrono::seconds(20));
		const HIoBatch gpuBatch =
			backend->Issue(std::span<const SIoRead>(&write, 1u), writeEnd, platform::EIoPriority::Normal, gpuSink);
		const bool bAll = bStarted && sink.WaitFor(Groups, std::chrono::seconds(20));
		const bool bGpu = gpuSink.WaitFor(1u, std::chrono::seconds(20));
		if (!bAll || !bGpu)
		{
			lost += Groups - static_cast<uint32>(sink.GetCount()) + (bGpu ? 0u : 1u);
			report();
			std::_Exit(1);   // the backend's destructor would wait for the lost group for ever
		}
		std::vector<bool> failed(Groups, false);
		for (const CRecordingSink::SReport& entry : sink.GetReports())
		{
			failed[entry.Status.Group] = entry.Status.bFailed;
		}
		for (uint32 g = 0u; g < Groups; ++g)
		{
			if (g < FirstGpuQueueFillerGroups)
			{
				wrong += failed[g] ? 1u : 0u;
				continue;
			}
			const size_t at = size_t { g - FirstGpuQueueFillerGroups } * FirstGpuQueueReadBytes;
			const std::span<const uint8> bytes(destination.data() + at, FirstGpuQueueReadBytes);
			wrong += failed[g] || FindWrongByte(bytes, seed, reads[g].Offset) != bytes.size() ? 1u : 0u;
		}
		platform::SNativeFence fence;
		const std::vector<CGpuSink::SReport> written = gpuSink.Of(gpuBatch);
		const bool bLanded = written.size() == 1u && !written[0].Status.bFailed && backend->GetGpuFence(gpuBatch, fence)
			&& ReadsBackAsWritten(texture, fence, 0u, 1u);
		gpu += bLanded ? 0u : 1u;
		backend->CloseFile(file);
		backend->AttachGpuDevice(nullptr);
		backend.reset();
	}
	report();
	return lost == 0u && wrong == 0u && gpu == 0u ? 0 : 1;
}

const bool bFirstGpuQueueChildRegistered = test::RegisterChildMode(FirstGpuQueueChildMode, &RunFirstGpuQueueChild);
}


// A memory-source write of a 256x256 RGBA8 mip chain - mip 0 as two bands (TEXTURE_REGION), mip 1 as a chunk of its own,
// mips 2-8 as one tail range (MULTIPLE_SUBRESOURCES_RANGE) - and of a 200x72 chain mip by mip, one group each, in one batch:
// both groups reported in one call once the batch's fence reached its value, every mip of both reads back equal to its
// source rows, and the fence goes with the GPU queues at the detach.
TEST_F(DirectStorageIoBackendTest, AMemorySourceWriteOfAMipChainLandsInItsTextureAndReadsBackEqualOnceItsFenceIsReached)
{
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	test::CLogCapture capture;
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	backend->AttachGpuDevice(device);
	CTestTexture chain(device, 10u, 256u, 256u);
	CTestTexture odd(device, 11u, 200u, 72u);
	ASSERT_EQ(chain.Mips, 9u);
	ASSERT_TRUE(chain.GetNative() != nullptr && odd.GetNative() != nullptr);
	std::deque<std::vector<uint8>> sources;
	std::vector<SIoRead> writes;
	writes.push_back(MakeBandWrite(chain, 0u, 0u, 128u, sources.emplace_back(), 7u));
	writes.push_back(MakeBandWrite(chain, 0u, 128u, 256u, sources.emplace_back(), 7u));
	writes.push_back(MakeRangeWrite(chain, 1u, 1u, sources.emplace_back(), 7u));
	writes.push_back(MakeRangeWrite(chain, 2u, 7u, sources.emplace_back(), 7u));
	std::vector<uint32> groupEnds = { static_cast<uint32>(writes.size()) };
	for (uint32 mip = 0u; mip < odd.Mips; ++mip)
	{
		writes.push_back(MakeRangeWrite(odd, mip, 1u, sources.emplace_back(), 8u));
	}
	groupEnds.push_back(static_cast<uint32>(writes.size()));
	uint64 bytes = 0u;
	for (const SIoRead& write : writes)
	{
		bytes += write.Size;
	}

	CGpuSink sink(*backend);
	CBackendFirst backendFirst(backend);
	const HIoBatch batch = backend->Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(sink.WaitFor(2u));
	const std::vector<CGpuSink::SReport> reports = sink.Of(batch);
	ASSERT_EQ(reports.size(), 2u);
	for (const CGpuSink::SReport& report : reports)
	{
		EXPECT_FALSE(report.Status.bFailed) << "group " << report.Status.Group;
		EXPECT_TRUE(report.bFence);
		EXPECT_GE(report.Completed, report.Fence.Value) << "reported before its fence reached the batch's value";
		EXPECT_EQ(report.Call, 1u) << "a GPU batch reports whole, in one call";
	}
	platform::SNativeFence fence;
	ASSERT_TRUE(backend->GetGpuFence(batch, fence)) << "still answered after the report, for the pool's publication";
	EXPECT_EQ(fence.Fence, reports[0].Fence.Fence);
	EXPECT_EQ(fence.Value, reports[0].Fence.Value);
	EXPECT_TRUE(ReadsBackAsWritten(chain, fence, 0u, chain.Mips));
	EXPECT_TRUE(ReadsBackAsWritten(odd, fence, 0u, odd.Mips));
	const platform::SIoBackendStats stats = backend->GetStats();
	EXPECT_EQ(stats.BytesRead, bytes);
	EXPECT_EQ(stats.GroupsFailed, 0u);
	EXPECT_EQ(stats.ReadsInFlight, 0u);
	EXPECT_EQ(stats.GroupsInFlight, 0u);
	backend->AttachGpuDevice(nullptr);
	EXPECT_FALSE(backend->GetGpuFence(batch, fence)) << "the fences go with the GPU queues";
	backend.reset();
	EXPECT_EQ(CountDirectStorageErrors(capture), 0u);
}

// Decision 9 and 7's publication rule: a hundred batches of random sizes (one in eight with sides up to 600) at Normal and
// High, published as the pool will - in issue order, each only once reported and its fence reached - the first and last
// mip of one batch in five read back equal, and the sink saw every fence reached. Seed 8, printed with the count of reports
// that came after a later-issued batch's, which must not be 0: the run must have held a reported batch for an earlier one.
TEST_F(DirectStorageIoBackendTest, AHundredGpuBatchesOfRandomSizesPublishInIssueOrderWhateverOrderTheyReportIn)
{
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	// The publication rule is only exercised when some batch reports before one issued earlier, held until that one
	// reports (the two priorities' queues complete in no common order: 17 to 88 such reports of 201 in 20 runs here).
	EXPECT_GT(RunGpuBatches(device, 100u, 96u, 600u, 8u), 0u)
		<< "every batch reported in issue order: nothing was held";
}

// A cancelled write (decision 16's cancel tags) fails its group alone, cancelled alone (bCancelled, unrefused), and its
// source stays the caller's until its batch reported: overwritten with 0xEE as soon as the report is in, it never reaches
// the texture. The cancel reaches the group's mark, never DirectStorage's GPU queue (see "Groups and cancel" in the
// backend), so a write already on the queue runs to its end and lands whole. Each attempt issues three 16 MiB writes and
// cancels the middle one as soon as GetGpuFence names the batch's fence: the backend publishes it as it takes the batch's
// last group onto the queue, after it decided which groups go on empty, so the cancel meets a write on the queue, never
// one still waiting (the next test cancels one of those). Whatever the outcome, an attempt checks its invariants: the
// cancel landed (the middle group failed, cancelled alone, at its read) - which it must have when the fence was not
// reached as Cancel returned, since a GPU batch reports only once it is - or it came too late (nothing failed, nothing
// says cancelled); every group is reported in one call once the fence was reached; and all three writes land whole.
// Attempts are made until one saw the cancel land (at most 16, and 10 s), and the test prints how many it took.
TEST_F(DirectStorageIoBackendTest, ACancelledGpuWriteFailsItsGroupAloneAndItsSourceStaysTheCallersUntilItsBatchReported)
{
	constexpr uint32 MaxAttempts = 16u;
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	test::CLogCapture capture;
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	backend->AttachGpuDevice(device);
	// An attempt's textures and sources, kept until its batch reported and was read back.
	std::vector<std::unique_ptr<CTestTexture>> textures;
	std::deque<std::vector<uint8>> sources;
	CGpuSink sink(*backend);
	CBackendFirst backendFirst(backend);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	uint32 attempts = 0u;
	uint32 landed = 0u;
	uint32 late = 0u;
	size_t reported = 0u;
	while (attempts < MaxAttempts && landed == 0u && (attempts == 0u || std::chrono::steady_clock::now() < deadline))
	{
		++attempts;
		SCOPED_TRACE(FString::Format("attempt {}", attempts).CStr());
		textures.clear();
		sources.clear();
		std::vector<SIoRead> writes;
		std::vector<uint32> groupEnds;
		for (uint32 t = 0u; t < 3u; ++t)
		{
			CTestTexture& texture = *textures.emplace_back(
				std::make_unique<CTestTexture>(device, 20u + 3u * attempts + t, 2048u, 2048u, 1u));
			ASSERT_NE(texture.GetNative(), nullptr);
			writes.push_back(
				MakeRangeWrite(texture, 0u, 1u, sources.emplace_back(), (uint64 { attempts } << 32u) | (100u + t)));
			groupEnds.push_back(static_cast<uint32>(writes.size()));
		}
		ASSERT_EQ(writes[1].Size, 16u << 20u);
		const HIoBatch batch = backend->Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
		// The batch's fence, published as its groups were taken onto the queue: the writes are on it now.
		platform::SNativeFence fence;
		const auto takenBy = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!backend->GetGpuFence(batch, fence) && std::chrono::steady_clock::now() < takenBy)
		{
			std::this_thread::yield();
		}
		ASSERT_NE(fence.Fence, nullptr) << "the batch was not taken onto its queue within 5 s";
		backend->Cancel(~0ull, writes[1].CancelTag);
		const bool bBeforeFence = gputest::GetNativeFenceCompletedValue(fence) < fence.Value;
		ASSERT_TRUE(sink.WaitFor(reported + 3u));
		reported += 3u;
		std::fill(sources[1].begin(), sources[1].end(), uint8 { 0xEEu });   // the caller's again: the backend reads it no more
		const std::vector<CGpuSink::SReport> reports = sink.Of(batch);
		ASSERT_EQ(reports.size(), 3u);
		EXPECT_FALSE(reports[0].Status.bFailed || reports[0].Status.bCancelled);
		EXPECT_FALSE(reports[2].Status.bFailed || reports[2].Status.bCancelled);
		EXPECT_FALSE(reports[1].Status.bRefused);
		if (reports[1].Status.bFailed)
		{
			++landed;
			EXPECT_TRUE(reports[1].Status.bCancelled)
				<< "a cancel alone failed it: the same write issued again may land";
			EXPECT_EQ(reports[1].Status.FirstFailure, 1u);
		}
		else
		{
			++late;
			EXPECT_FALSE(bBeforeFence)
				<< "the fence was not reached as Cancel returned, so the batch was not reported yet: the cancel must fail it";
			EXPECT_FALSE(reports[1].Status.bCancelled);
		}
		// The cancelled group too was reported with its batch, in the one call that came once the fence was reached: never
		// at the cancel, never before DirectStorage was done with its source.
		for (const CGpuSink::SReport& report : reports)
		{
			EXPECT_TRUE(report.bFence && report.Completed >= report.Fence.Value)
				<< "group " << report.Status.Group << " reported before its fence";
			EXPECT_EQ(report.Call, reports[0].Call)
				<< "group " << report.Status.Group << " reported apart from its batch";
		}
		ASSERT_TRUE(backend->GetGpuFence(batch, fence));
		EXPECT_TRUE(ReadsBackAsWritten(*textures[0], fence, 0u, 1u));
		EXPECT_TRUE(ReadsBackAsWritten(*textures[1], fence, 0u, 1u))
			<< "a write on the queue lands whole, from its source as the caller left it";
		EXPECT_TRUE(ReadsBackAsWritten(*textures[2], fence, 0u, 1u));
	}
	EXPECT_GE(landed, 1u) << "no cancel of " << attempts << " attempt(s) came before its batch was reported";
	EXPECT_EQ(sink.GetViolations(), 0u);
	std::printf("[          ] %u attempt(s): the cancel landed in %u, came too late in %u\n", attempts, landed, late);
	backend->AttachGpuDevice(nullptr);
	backend.reset();
	EXPECT_EQ(CountDirectStorageErrors(capture), 0u);
}

// A write still waiting when its cancel comes goes onto the queue empty - no request, no status entry - and fails its
// group alone, cancelled alone (bCancelled, unrefused); its batch still reports whole, once its fence was reached, its
// other writes land and the cancelled one's texture is never written. Deterministic: a first batch's sink holds its report
// on the I/O thread, which therefore takes nothing of the second batch (GetGpuFence names no fence for it) until the test
// has cancelled and released it.
TEST_F(DirectStorageIoBackendTest, AGpuWriteCancelledWhileStillWaitingGoesOnTheQueueEmptyAndFailsItsGroupAlone)
{
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	test::CLogCapture capture;
	std::vector<std::unique_ptr<CTestTexture>> textures;
	std::deque<std::vector<uint8>> sources;
	CHeldSink held;
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	backend->AttachGpuDevice(device);
	CGpuSink sink(*backend);
	CBackendFirst backendFirst(backend);
	const SReleaseOnExit release { held };
	for (uint32 t = 0u; t < 4u; ++t)
	{
		ASSERT_NE(
			textures.emplace_back(std::make_unique<CTestTexture>(device, 40u + t, 256u, 256u, 1u))->GetNative(),
			nullptr);
	}
	const SIoRead firstWrite = MakeRangeWrite(*textures[3], 0u, 1u, sources.emplace_back());
	const uint32 firstEnd[] = { 1u };
	(void)backend->Issue(std::span<const SIoRead>(&firstWrite, 1u), firstEnd, platform::EIoPriority::Normal, held);
	ASSERT_FALSE(held.WaitUntilHeld().empty()) << "the first batch was not reported within 30 s";
	// The I/O thread is in the first batch's report: it takes nothing of this batch until the release.
	std::vector<SIoRead> writes;
	std::vector<uint32> groupEnds;
	for (uint32 t = 0u; t < 3u; ++t)
	{
		writes.push_back(MakeRangeWrite(*textures[t], 0u, 1u, sources.emplace_back(), 200u + t));
		groupEnds.push_back(static_cast<uint32>(writes.size()));
	}
	const HIoBatch batch = backend->Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	backend->Cancel(~0ull, 201u);
	platform::SNativeFence fence;
	EXPECT_FALSE(backend->GetGpuFence(batch, fence)) << "the batch was taken while the I/O thread was held";
	held.Release();
	ASSERT_TRUE(sink.WaitFor(3u));
	ASSERT_TRUE(held.WaitFor(1u));
	EXPECT_FALSE(held.GetReports()[0].Status.bFailed);
	std::fill(sources[1].begin(), sources[1].end(), uint8 { 0xEEu });
	const std::vector<CGpuSink::SReport> reports = sink.Of(batch);
	ASSERT_EQ(reports.size(), 3u);
	EXPECT_FALSE(reports[0].Status.bFailed);
	EXPECT_TRUE(reports[1].Status.bFailed);
	EXPECT_TRUE(reports[1].Status.bCancelled) << "a cancel alone failed it: the same write issued again may land";
	EXPECT_FALSE(reports[1].Status.bRefused);
	EXPECT_EQ(reports[1].Status.FirstFailure, 1u);
	EXPECT_FALSE(reports[2].Status.bFailed);
	for (const CGpuSink::SReport& report : reports)
	{
		EXPECT_TRUE(report.bFence && report.Completed >= report.Fence.Value)
			<< "group " << report.Status.Group << " reported before its fence";
		EXPECT_EQ(report.Call, reports[0].Call) << "group " << report.Status.Group << " reported apart from its batch";
	}
	EXPECT_EQ(sink.GetViolations(), 0u);
	ASSERT_TRUE(backend->GetGpuFence(batch, fence));
	EXPECT_TRUE(ReadsBackAsWritten(*textures[0], fence, 0u, 1u));
	EXPECT_TRUE(ReadsBackAsWritten(*textures[2], fence, 0u, 1u));
	std::vector<uint8> cancelled;
	FString error;
	ASSERT_TRUE(textures[1]->ReadBack(0u, fence, cancelled, &error)) << error.CStr();
	EXPECT_EQ(static_cast<size_t>(std::count(cancelled.begin(), cancelled.end(), uint8 { 0u })), cancelled.size())
		<< "the cancelled write was written";
	backend->AttachGpuDevice(nullptr);
	backend.reset();
	EXPECT_EQ(CountDirectStorageErrors(capture), 0u);
}

// A GPU batch of more groups than a queue's status ring holds (DSTORAGE_MAX_QUEUE_CAPACITY, 8192): the pool issues one
// group per texture in a tick, and a ring the batch filled with its own first groups could never take its last group and
// signal, so the batch never reported. 8448 one-row bands of one 64x8448 texture, one group each: every group reported,
// in one call once the fence was reached, and every row read back as written.
TEST_F(DirectStorageIoBackendTest, AGpuBatchOfMoreGroupsThanTheStatusRingHoldsReportsWholeOnceEveryGroupLanded)
{
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	test::CLogCapture capture;
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	backend->AttachGpuDevice(device);
	constexpr uint32 Rows = 8192u + 256u;
	CTestTexture texture(device, 70u, 64u, Rows, 1u);
	ASSERT_NE(texture.GetNative(), nullptr) << texture.Error.CStr();
	std::deque<std::vector<uint8>> sources;
	std::vector<SIoRead> writes;
	std::vector<uint32> groupEnds;
	for (uint32 row = 0u; row < Rows; ++row)
	{
		writes.push_back(MakeBandWrite(texture, 0u, row, row + 1u, sources.emplace_back()));
		groupEnds.push_back(row + 1u);
	}
	CGpuSink sink(*backend);
	CBackendFirst backendFirst(backend);
	const HIoBatch batch = backend->Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(sink.WaitFor(Rows, std::chrono::seconds(30)))
		<< sink.GetCount() << " of " << Rows << " groups reported";
	const std::vector<CGpuSink::SReport> reports = sink.Of(batch);
	ASSERT_EQ(reports.size(), Rows);
	uint32 failed = 0u;
	for (const CGpuSink::SReport& report : reports)
	{
		failed += report.Status.bFailed ? 1u : 0u;
		EXPECT_EQ(report.Call, reports[0].Call) << "group " << report.Status.Group << " reported apart from its batch";
	}
	EXPECT_EQ(failed, 0u);
	EXPECT_EQ(sink.GetViolations(), 0u);
	platform::SNativeFence fence;
	ASSERT_TRUE(backend->GetGpuFence(batch, fence));
	EXPECT_TRUE(ReadsBackAsWritten(texture, fence, 0u, 1u));
	backend->AttachGpuDevice(nullptr);
	backend.reset();
	EXPECT_EQ(CountDirectStorageErrors(capture), 0u);
}

// Decision 9's removed device: a GPU batch in flight when its device is removed reports - every group failed, in one
// call - within the backend's bound, so neither the pool's deterministic wait nor a barrier's drain waits on it for ever.
// On WARP DirectStorage completes the statuses with DXGI_ERROR_DEVICE_REMOVED at once (about 5 ms, the fence reading
// UINT64_MAX, printed as removedfence); a device whose statuses never complete is given up GpuDrainTimeout (10 s) after
// the removal was first seen, inside the 12 s this case allows. In a child process (RunRemovedDeviceChild), about 1.2 s
// with the WARP device's creation.
TEST_F(DirectStorageIoBackendTest, AGpuBatchInFlightWhenItsDeviceIsRemovedReportsEveryGroupFailedInOneCall)
{
	const FString arguments[] = { FString(test::ChildModeSwitch) + RemovedDeviceChildMode };
	const test::SProcessResult child =
		test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(60));
	ASSERT_EQ(child.ExitCode, 0) << "-1 is the timeout\n" << child.Output.CStr() << child.Errors.CStr();
	FString line;
	for (const FStringView text : child.Output.View().Lines())
	{
		if (text.TrimEnd().StartsWith("removed "))
		{
			line = FString(text.TrimEnd());
		}
	}
	ASSERT_FALSE(line.IsEmpty()) << child.Output.CStr();
	std::printf("[          ] %s\n", line.CStr());
	const auto figure = [&] (FStringView Key)
	{
		for (const FStringView field : line.View().Split(' '))
		{
			if (const SStringSplit pair = field.SplitFirst('='); pair && pair.Left == Key)
			{
				return pair.Right.ToUInt64().value_or(~0ull);
			}
		}
		return ~0ull;
	};
	EXPECT_EQ(figure("reported"), 1u) << "the batch never reported";
	EXPECT_LT(figure("ms"), 12000u) << "longer than the backend's bound";
	EXPECT_EQ(figure("groups"), 4u);
	EXPECT_EQ(figure("failed"), 4u) << "a group of a removed device's batch did not fail";
	EXPECT_EQ(figure("calls"), 1u) << "a GPU batch reports whole";
}

// DirectStorage 1.3.0 registers a device's staging buffers on its IoRings when it makes the first queue on that device
// (the backend's first GPU queue): it submits the registration on the ring the file reads use and takes the next completion
// as its own, while its completion thread takes completions from the same ring. With file reads in flight the registration
// may take a read's completion, which that read then never gets, and the completion thread the registration's, which it
// reads as a request at address 0 - the editor's empty-DDC smoke's access violation at 0x74 in dstoragecore.dll. So the
// backend makes a GPU queue only while no file read is in flight (the backend's file comment). Twelve rounds in a child
// (RunFirstGpuQueueChild), each a new backend whose first GPU batch comes while about 3000 file reads are on
// DirectStorage's queue: every read reports with its bytes, the GPU write lands, and the child ends normally. The race is
// DirectStorage's, so no test can make it certain; without the wait the child crashed (0xC0000005) in its first round in
// 10 runs of 10, a breakpoint trace showing about 200 reads in flight as the registration ran and took one's completion.
TEST_F(
	DirectStorageIoBackendTest,
	ABackendsFirstGpuQueueWaitsForItsFileReadsInFlightSoDirectStorageNeitherCrashesNorLosesARead)
{
	constexpr uint64 Seed = 61u;
	constexpr uint32 FileSize = 8u << 20u;
	const FString file = WriteTestFile("first-gpu-queue.bin", Seed, FileSize);
	const FString arguments[] = {
		FString(test::ChildModeSwitch) + FirstGpuQueueChildMode, file, FString::Format("{}", Seed),
		FString::Format("{}", FileSize), FString("12")
	};
	const test::SProcessResult child =
		test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(120));
	FString line;
	for (const FStringView text : child.Output.View().Lines())
	{
		if (text.TrimEnd().StartsWith("first-gpu-queue "))
		{
			line = FString(text.TrimEnd());
		}
	}
	std::printf("[          ] %s (exit %d)\n", line.IsEmpty() ? "no summary line" : line.CStr(), child.ExitCode);
	ASSERT_EQ(child.ExitCode, 0) << "-1 is the timeout; 3 or 0xC0000005 a crash\n"
		<< child.Output.CStr() << child.Errors.CStr();
	EXPECT_EQ(line, FStringView("first-gpu-queue rounds=12 lost=0 wrong=0 gpu=0")) << child.Output.CStr();
}

// The previous test's wait has no bound of its own - it lasts as long as the file reads do - so a GPU batch whose queue
// waits for file reads fails at once, unwritten, when its device is detached meanwhile: failed, neither refused nor
// cancelled, with no fence. The detach waits for no file read, and no GPU queue is made on the device it gave back. An
// attempt reads 4094 groups of 256 KiB into one scratch buffer - two slices, 1 GiB in all - and once the first slice
// reported, the second still on DirectStorage's queue, issues a one-write GPU batch, the backend's first since its device
// was attached, and detaches the device. An attempt whose file reads were all complete before the I/O thread looked at the
// batch makes the queue and lands the write instead; attempts are made until one saw the batch wait (at most 8, and 20 s).
// Every file group lands unfailed; the platform log names a GPU queue made for each attempt that landed its write and none
// for one that saw it wait; and a device attached again gets its queue, and its write lands.
TEST_F(
	DirectStorageIoBackendTest,
	AGpuBatchWhoseQueueWaitsForFileReadsFailsUnwrittenAtItsDevicesDetachAndTheDetachWaitsForNoRead)
{
	constexpr uint32 MaxAttempts = 8u;
	constexpr uint32 FillerGroups = 2u * 2047u;
	constexpr uint32 ReadBytes = 256u << 10u;
	constexpr uint64 Seed = 67u;
	constexpr uint32 FileSize = 8u << 20u;
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	const FString path = WriteTestFile("held-gpu-queue.bin", Seed, FileSize);
	// The platform log verbose for this test alone: the backend names each GPU queue it makes.
	struct SVerbosePlatformLog
	{
		SVerbosePlatformLog () { log::SetMinLevel(log::Platform, log::ELevel::Verbose); }
		~SVerbosePlatformLog () { log::ResetMinLevel(log::Platform); }
	} verbose;
	test::CLogCapture capture;
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	const HIoFile file = Open(*backend, path);
	ASSERT_TRUE(file.IsValid());
	std::vector<uint8> scratch(ReadBytes);
	std::vector<SIoRead> reads;
	std::vector<uint32> groupEnds;
	for (uint32 g = 0u; g < FillerGroups; ++g)
	{
		reads.push_back(MakeRead(file, uint64 { (g * 7u) % (FileSize / ReadBytes) } * ReadBytes, scratch));
		groupEnds.push_back(g + 1u);
	}
	std::vector<std::unique_ptr<CTestTexture>> textures;
	CTestTexture again(device, 49u, 64u, 64u);   // written once a device is attached again, below
	ASSERT_NE(again.GetNative(), nullptr);
	std::deque<std::vector<uint8>> sources;
	CSink fileSink;
	CGpuSink gpuSink(*backend);
	CBackendFirst backendFirst(backend);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	uint32 attempts = 0u;
	uint32 held = 0u;
	uint32 landed = 0u;
	size_t fileReported = 0u;
	while (attempts < MaxAttempts && held == 0u && (attempts == 0u || std::chrono::steady_clock::now() < deadline))
	{
		++attempts;
		SCOPED_TRACE(FString::Format("attempt {}", attempts).CStr());
		backend->AttachGpuDevice(device);
		CTestTexture& texture =
			*textures.emplace_back(std::make_unique<CTestTexture>(device, 40u + attempts, 64u, 64u, 1u));
		ASSERT_NE(texture.GetNative(), nullptr);
		const SIoRead write = MakeRangeWrite(texture, 0u, 1u, sources.emplace_back());
		const uint32 writeEnd[] = { 1u };
		(void)backend->Issue(reads, groupEnds, platform::EIoPriority::Normal, fileSink);
		// The first slice reported: the second is on DirectStorage's queue, read for a while yet.
		ASSERT_TRUE(fileSink.WaitFor(fileReported + 1u, std::chrono::seconds(20)));
		const HIoBatch batch =
			backend->Issue(std::span<const SIoRead>(&write, 1u), writeEnd, platform::EIoPriority::Normal, gpuSink);
		backend->AttachGpuDevice(nullptr);
		const size_t readsAtDetach = fileSink.GetCount() - fileReported;
		const std::vector<CGpuSink::SReport> reports = gpuSink.Of(batch);
		ASSERT_EQ(reports.size(), 1u) << "the detach returned before its GPU batch reported";
		const SIoGroupStatus& status = reports[0].Status;
		EXPECT_FALSE(status.bRefused || status.bCancelled)
			<< "the batch's device was attached at its Issue, and no Cancel came";
		if (status.bFailed)
		{
			++held;
			EXPECT_FALSE(reports[0].bFence) << "a batch failed unwritten has no fence";
			EXPECT_EQ(status.FirstFailure, 0u);
		}
		else
		{
			++landed;
			EXPECT_TRUE(reports[0].bFence);
		}
		std::printf(
			"[          ] attempt %u: the GPU batch %s, %zu of %u file groups reported as the detach returned\n",
			attempts, status.bFailed ? "failed unwritten" : "landed", readsAtDetach, FillerGroups);
		ASSERT_TRUE(fileSink.WaitFor(fileReported + FillerGroups, std::chrono::seconds(30)));
		fileReported += FillerGroups;
	}
	EXPECT_GE(held, 1u) << "no GPU batch of " << attempts << " attempt(s) waited for the file reads";
	uint32 failedReads = 0u;
	for (const CRecordingSink::SReport& report : fileSink.GetReports())
	{
		failedReads += report.Status.bFailed ? 1u : 0u;
	}
	EXPECT_EQ(fileSink.GetCount(), fileReported);
	EXPECT_EQ(failedReads, 0u);

	// A device again: its queue is made, and the write lands.
	backend->AttachGpuDevice(device);
	const SIoRead againWrite = MakeRangeWrite(again, 0u, again.Mips, sources.emplace_back());
	const uint32 againEnd[] = { 1u };
	const HIoBatch next =
		backend->Issue(std::span<const SIoRead>(&againWrite, 1u), againEnd, platform::EIoPriority::High, gpuSink);
	ASSERT_TRUE(gpuSink.WaitFor(attempts + 1u));
	EXPECT_FALSE(gpuSink.Of(next).at(0).Status.bFailed);
	platform::SNativeFence fence;
	ASSERT_TRUE(backend->GetGpuFence(next, fence));
	EXPECT_TRUE(ReadsBackAsWritten(again, fence, 0u, again.Mips));
	EXPECT_EQ(gpuSink.GetViolations(), 0u);
	backend->CloseFile(file);
	backend->AttachGpuDevice(nullptr);
	backend.reset();

	uint32 made = 0u;
	uint32 failedUnwritten = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		made += entry.Line.Contains("made on the renderer's device") ? 1u : 0u;
		failedUnwritten += entry.Line.Contains("fail unwritten") ? 1u : 0u;
	}
	EXPECT_EQ(made, landed + 1u) << "a GPU queue was made for a batch that failed unwritten";
	EXPECT_EQ(failedUnwritten, held);
	EXPECT_EQ(CountDirectStorageErrors(capture), 0u);
	std::printf(
		"[          ] %u attempt(s): the GPU batch waited and failed unwritten in %u, landed in %u\n", attempts, held,
		landed);
}

// The readback helper's own failure path (decision 40: every wait bounded, and a failure fails its test alone): a readback
// whose queue waits for a fence never reached fails after its timeout and retires the device's readback queue, so the
// next readback fails at once instead of resetting the list still pending or freeing the buffer it writes; once the fence
// is reached and that list completed, the queue serves again. The timeout is cut to 200 ms for the test.
TEST_F(DirectStorageIoBackendTest, AReadBackPastItsTimeoutRetiresTheDevicesReadBackQueueUntilItsListCompletes)
{
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	CTestTexture texture(device, 60u, 16u, 16u, 1u);
	ASSERT_NE(texture.GetNative(), nullptr);
	gputest::CTestFence fence(device, 0u);
	ASSERT_TRUE(fence.IsValid());
	// On every way out: the fence reached, so the stuck list completes and the queue serves the later tests, and the
	// timeout back at 10 s.
	struct SRestore
	{
		gputest::CTestFence& Fence;
		~SRestore ()
		{
			Fence.Signal(1u);
			gputest::SetIoTestReadBackTimeout(10000u);
		}
	} restore { fence };
	gputest::SetIoTestReadBackTimeout(200u);

	std::vector<uint8> bytes;
	FString error;
	EXPECT_FALSE(texture.ReadBack(0u, fence.At(1u), bytes, &error));
	EXPECT_TRUE(error.Contains("did not complete in 200 ms")) << error.CStr();
	error.Clear();
	EXPECT_FALSE(texture.ReadBack(0u, platform::SNativeFence {}, bytes, &error))
		<< "a readback reset the list still pending";
	EXPECT_TRUE(error.Contains("retired")) << error.CStr();

	fence.Signal(1u);
	bool bServed = false;
	for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		!bServed && std::chrono::steady_clock::now() < deadline;)
	{
		bServed = texture.ReadBack(0u, platform::SNativeFence {}, bytes, &error);
		if (!bServed)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}
	EXPECT_TRUE(bServed) << "the queue still retired after its list completed: " << error.CStr();
	EXPECT_EQ(bytes, std::vector<uint8>(16u * 16u * 4u, uint8 { 0u })) << "a texture never written reads back as zeros";
}

// The bad request on the I/O test device (RunBadBand): a band past its subresource fails its group alone, its neighbours
// land, DirectStorage logs nothing, and the next batch lands.
TEST_F(
	DirectStorageIoBackendTest, ABandPastItsSubresourceFailsItsGroupAloneBeforeDirectStorageSeesItAndItsNeighboursLand)
{
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	RunBadBand(device);
}

// Decision 16 and the device's life: AttachGpuDevice(nullptr) returns only once every GPU batch reported, and the fences
// go with the queues; GPU writes are refused until a device comes again, then the queues are made anew and write; the
// destructor reports a GPU batch in flight (failed or written, each group once, none as cancelled alone).
TEST_F(DirectStorageIoBackendTest, TheDetachWaitsForGpuBatchesAndAReattachMakesTheQueuesAgain)
{
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	backend->AttachGpuDevice(device);
	CTestTexture texture(device, 30u, 1024u, 1024u);
	ASSERT_NE(texture.GetNative(), nullptr);
	std::deque<std::vector<uint8>> sources;
	std::vector<SIoRead> writes;
	for (uint32 mip = 0u; mip < texture.Mips; ++mip)
	{
		writes.push_back(MakeRangeWrite(texture, mip, 1u, sources.emplace_back()));
	}
	const uint32 groupEnds[] = { 1u, static_cast<uint32>(writes.size()) };
	CTestTexture again(device, 31u, 64u, 64u);   // written after the re-attach below
	ASSERT_NE(again.GetNative(), nullptr);
	CGpuSink sink(*backend);
	CBackendFirst backendFirst(backend);
	const HIoBatch batch = backend->Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	backend->AttachGpuDevice(nullptr);
	EXPECT_EQ(sink.GetCount(), 2u) << "the detach returned before its GPU batch reported";
	for (const CGpuSink::SReport& report : sink.Of(batch))
	{
		EXPECT_FALSE(report.Status.bFailed) << "group " << report.Status.Group;
	}
	platform::SNativeFence fence;
	EXPECT_FALSE(backend->GetGpuFence(batch, fence));
	EXPECT_TRUE(ReadsBackAsWritten(texture, platform::SNativeFence {}, 0u, texture.Mips));

	// No device: refused.
	const HIoBatch refused = backend->Issue(
		std::span<const SIoRead>(writes).first(1u), std::span<const uint32>(groupEnds).first(1u),
		platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(sink.WaitFor(3u));
	EXPECT_TRUE(sink.Of(refused).at(0).Status.bRefused);

	// A device again: new queues, and the write lands.
	backend->AttachGpuDevice(device);
	std::vector<SIoRead> againWrites = { MakeRangeWrite(again, 0u, again.Mips, sources.emplace_back()) };
	const uint32 againEnd[] = { 1u };
	const HIoBatch landed = backend->Issue(againWrites, againEnd, platform::EIoPriority::High, sink);
	ASSERT_TRUE(sink.WaitFor(4u));
	EXPECT_FALSE(sink.Of(landed).at(0).Status.bFailed);
	ASSERT_TRUE(backend->GetGpuFence(landed, fence));
	EXPECT_TRUE(ReadsBackAsWritten(again, fence, 0u, again.Mips));

	// The destructor with a batch in flight: every group reported once before it returns, and none as cancelled alone - the
	// shutdown marks what is left, but no Cancel call reached it (SIoGroupStatus::bCancelled).
	const HIoBatch inFlight = backend->Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	backend.reset();
	EXPECT_EQ(sink.Of(inFlight).size(), 2u);
	uint32 shutdownFailed = 0u;
	for (const CGpuSink::SReport& report : sink.Of(inFlight))
	{
		EXPECT_FALSE(report.Status.bCancelled) << "group " << report.Status.Group;
		shutdownFailed += report.Status.bFailed ? 1u : 0u;
	}
	std::printf("[          ] the destructor's batch: %u of 2 groups failed by the shutdown\n", shutdownFailed);
	EXPECT_EQ(sink.GetCount(), 6u);
	EXPECT_EQ(sink.GetViolations(), 0u);
}


// ---- buffer writes (M9a decision 27, piece D9), on the I/O test device (WARP) ----

// A 1 MiB, a 14,575,206-byte (13.9 MiB, about Sponza's raster vertex stream) and a 16 MiB buffer, each written from memory
// whole in one write, in two and in four at increasing offsets - the GpuGeometry pool's split of a stream, all in the
// buffer's group (the odd size's halves and quarters at odd offsets and of odd sizes) - nine groups in one batch: every
// group reported in one call once the batch's fence reached its value, and every buffer reads back equal to its source,
// byte for byte, with no byte written outside it; DirectStorage logs no error record.
TEST_F(
	DirectStorageIoBackendTest,
	BuffersWrittenFromMemoryInOneTwoAndFourWritesAtIncreasingOffsetsReadBackEqualOnceTheirFenceIsReached)
{
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	test::CLogCapture capture;
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	ASSERT_EQ(backend->GetMaxReadBytes(), 16u << 20u) << "a 16 MiB write is one request at the default IoStagingMB";
	backend->AttachGpuDevice(device);
	constexpr uint64 Sizes[] = { 1u << 20u, 14575206u, 16u << 20u };
	constexpr uint32 Pieces[] = { 1u, 2u, 4u };
	std::vector<std::unique_ptr<CTestBuffer>> buffers;
	std::vector<SIoRead> writes;
	std::vector<uint32> groupEnds;
	uint64 bytes = 0u;
	for (const uint64 size : Sizes)
	{
		for (const uint32 pieces : Pieces)
		{
			CTestBuffer& buffer = *buffers.emplace_back(
				std::make_unique<CTestBuffer>(device, 100u + static_cast<uint32>(buffers.size()), size));
			ASSERT_NE(buffer.GetNative(), nullptr) << buffer.Error.CStr();
			AddBufferWrites(buffer, 0u, size, pieces, writes, 300u + buffers.size());
			groupEnds.push_back(static_cast<uint32>(writes.size()));
			bytes += size;
		}
	}
	ASSERT_EQ(writes.size(), 3u * (1u + 2u + 4u));
	EXPECT_EQ(writes[1u + 2u + 1u].BufferOffset, 262144u) << "the 1 MiB buffer's second quarter";
	EXPECT_EQ(writes[1u + 2u + 4u + 1u + 1u].BufferOffset, 7287603u)
		<< "the 13.9 MiB buffer's second half starts at an odd offset";

	CGpuSink sink(*backend);
	CBackendFirst backendFirst(backend);
	const HIoBatch batch = backend->Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(sink.WaitFor(groupEnds.size()));
	const std::vector<CGpuSink::SReport> reports = sink.Of(batch);
	ASSERT_EQ(reports.size(), groupEnds.size());
	for (const CGpuSink::SReport& report : reports)
	{
		EXPECT_FALSE(report.Status.bFailed) << "group " << report.Status.Group;
		EXPECT_TRUE(report.bFence && report.Completed >= report.Fence.Value)
			<< "group " << report.Status.Group << " reported before its fence";
		EXPECT_EQ(report.Call, 1u) << "a GPU batch reports whole, in one call";
	}
	platform::SNativeFence fence;
	ASSERT_TRUE(backend->GetGpuFence(batch, fence));
	for (std::unique_ptr<CTestBuffer>& buffer : buffers)
	{
		EXPECT_TRUE(BufferReadsBackAsWritten(*buffer, fence, 0u, buffer->Size));
	}
	const platform::SIoBackendStats stats = backend->GetStats();
	EXPECT_EQ(stats.BytesRead, bytes);
	EXPECT_EQ(stats.GroupsFailed, 0u);
	EXPECT_EQ(stats.ReadsInFlight, 0u);
	EXPECT_EQ(stats.GroupsInFlight, 0u);
	EXPECT_EQ(sink.GetViolations(), 0u);
	backend->AttachGpuDevice(nullptr);
	backend.reset();
	EXPECT_EQ(CountDirectStorageErrors(capture), 0u);
}

// Batches mix texture and buffer writes freely (one queue per priority): a batch of a texture's mip chain, a buffer written
// in three pieces, and a group holding both a texture band and a buffer write reports every group in one call once its
// fence was reached, and every destination reads back as written; a second such batch at High priority on its own queue
// lands too.
TEST_F(
	DirectStorageIoBackendTest,
	ABatchMixingTextureMipsAndBufferWritesReportsWholeOnceItsFenceIsReachedAndEveryDestinationReadsBackEqual)
{
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	test::CLogCapture capture;
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	backend->AttachGpuDevice(device);
	CTestTexture chain(device, 110u, 256u, 256u);
	CTestTexture banded(device, 111u, 64u, 64u, 1u);
	CTestTexture second(device, 112u, 96u, 40u);
	CTestBuffer pieces(device, 120u, 300001u);
	CTestBuffer shared(device, 121u, 65536u);
	CTestBuffer secondBuffer(device, 122u, 4097u);
	ASSERT_TRUE(chain.GetNative() != nullptr && banded.GetNative() != nullptr && second.GetNative() != nullptr);
	ASSERT_TRUE(pieces.GetNative() != nullptr && shared.GetNative() != nullptr && secondBuffer.GetNative() != nullptr);
	std::deque<std::vector<uint8>> sources;
	std::vector<SIoRead> writes;
	std::vector<uint32> groupEnds;
	writes.push_back(MakeRangeWrite(chain, 0u, chain.Mips, sources.emplace_back()));
	groupEnds.push_back(static_cast<uint32>(writes.size()));
	AddBufferWrites(pieces, 0u, pieces.Size, 3u, writes);
	groupEnds.push_back(static_cast<uint32>(writes.size()));
	writes.push_back(MakeBandWrite(banded, 0u, 0u, 64u, sources.emplace_back()));
	AddBufferWrites(shared, 0u, shared.Size, 1u, writes);
	groupEnds.push_back(static_cast<uint32>(writes.size()));

	CGpuSink sink(*backend);
	CBackendFirst backendFirst(backend);
	const HIoBatch batch = backend->Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	std::vector<SIoRead> next;
	next.push_back(MakeRangeWrite(second, 0u, second.Mips, sources.emplace_back()));
	AddBufferWrites(secondBuffer, 0u, secondBuffer.Size, 2u, next);
	const uint32 nextEnds[] = { 1u, static_cast<uint32>(next.size()) };
	const HIoBatch nextBatch = backend->Issue(next, nextEnds, platform::EIoPriority::High, sink);
	ASSERT_TRUE(sink.WaitFor(groupEnds.size() + 2u));
	for (const HIoBatch handle : { batch, nextBatch })
	{
		const std::vector<CGpuSink::SReport> reports = sink.Of(handle);
		ASSERT_FALSE(reports.empty());
		for (const CGpuSink::SReport& report : reports)
		{
			EXPECT_FALSE(report.Status.bFailed) << "batch " << handle.Value << " group " << report.Status.Group;
			EXPECT_TRUE(report.bFence && report.Completed >= report.Fence.Value)
				<< "batch " << handle.Value << " group " << report.Status.Group;
			EXPECT_EQ(report.Call, reports[0].Call) << "a GPU batch reports whole, in one call";
		}
	}
	EXPECT_EQ(sink.Of(batch).size(), groupEnds.size());
	EXPECT_EQ(sink.Of(nextBatch).size(), 2u);
	platform::SNativeFence fence;
	ASSERT_TRUE(backend->GetGpuFence(batch, fence));
	EXPECT_TRUE(ReadsBackAsWritten(chain, fence, 0u, chain.Mips));
	EXPECT_TRUE(ReadsBackAsWritten(banded, fence, 0u, 1u));
	EXPECT_TRUE(BufferReadsBackAsWritten(pieces, fence, 0u, pieces.Size));
	EXPECT_TRUE(BufferReadsBackAsWritten(shared, fence, 0u, shared.Size));
	platform::SNativeFence nextFence;
	ASSERT_TRUE(backend->GetGpuFence(nextBatch, nextFence));
	EXPECT_NE(nextFence.Fence, fence.Fence) << "High has a queue, and a fence, of its own";
	EXPECT_TRUE(ReadsBackAsWritten(second, nextFence, 0u, second.Mips));
	EXPECT_TRUE(BufferReadsBackAsWritten(secondBuffer, nextFence, 0u, secondBuffer.Size));
	EXPECT_EQ(sink.GetViolations(), 0u);
	backend->AttachGpuDevice(nullptr);
	backend.reset();
	EXPECT_EQ(CountDirectStorageErrors(capture), 0u);
}

/**
 * A buffer write the backend never takes (M9a decision 27) fails its group alone, refused, at Issue - before DirectStorage
 * sees it, which would fail every later GPU write of the factory on the device (D8's probe): a file source, 0 bytes, no
 * device attached (the device detached after GPU queues were made, and attached again), an offset past the buffer's end,
 * an end past it, more than GetMaxReadBytes() (never split by the backend), a texture given as a buffer, and a texture
 * write into a buffer. Each is followed by a valid buffer write on the
 * same backend, so the same factory and queues, that lands - the next 4 KiB of a witness buffer, read back with every earlier
 * one - so nothing was poisoned; the refused writes' destinations read back as they did before the first refusal; one line
 * names each refusal, and DirectStorage logs no error record. A buffer of another device needs a second device, the hardware adapter's:
 * DirectStorageGpuTest.ABufferOfAnotherDeviceIsRefusedAtIssueAndTheWritesAroundItLandOnTheSameFactory.
 */
TEST_F(
	DirectStorageIoBackendTest, BufferWritesItNeverTakesAreRefusedAtIssueAndAValidWriteAfterEachLandsOnTheSameFactory)
{
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	test::CLogCapture capture;
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	backend->AttachGpuDevice(device);
	const uint32 maxBytes = backend->GetMaxReadBytes();
	CTestBuffer target(device, 130u, 8192u);
	CTestBuffer large(device, 131u, uint64 { maxBytes } + 64u);
	CTestBuffer witness(device, 132u, 16u * 4096u);
	CTestTexture texture(device, 133u, 32u, 32u, 1u);
	ASSERT_TRUE(
		target.GetNative() != nullptr && large.GetNative() != nullptr && witness.GetNative() != nullptr
		&& texture.GetNative() != nullptr);
	std::deque<std::vector<uint8>> sources;
	// What the refused writes' destinations hold before the backend sees any write. D3D12 zeroes a committed buffer; one that
	// does not start so is said here, and is not a refused write that landed.
	const auto readBeforeAnyWrite = [] (CTestBuffer& Buffer)
	{
		std::vector<uint8> bytes;
		FString error;
		EXPECT_TRUE(Buffer.ReadBack(platform::SNativeFence {}, bytes, &error))
			<< "buffer " << Buffer.Id << ": " << error.CStr();
		EXPECT_EQ(bytes.size(), Buffer.Size);
		bytes.resize(static_cast<size_t>(Buffer.Size));
		if (std::any_of(bytes.begin(), bytes.end(), [] (uint8 Byte) { return Byte != 0u; }))
		{
			std::printf(
				"[          ] buffer %u is not zero before any write: %s\n", Buffer.Id,
				DescribeDifference(bytes, std::vector<uint8>(bytes.size(), uint8 { 0u })).CStr());
		}
		return bytes;
	};
	const std::vector<uint8> targetBefore = readBeforeAnyWrite(target);
	const std::vector<uint8> largeBefore = readBeforeAnyWrite(large);

	struct SCase
	{
		const char* Name;
		SIoRead Write;
		const char* Logged;   // what its refusal line names
		bool bDetach = false;
	};
	SIoRead fileSource = MakeBufferWrite(target.GetNative(), 0u, target.Bytes.data(), 256u);
	fileSource.File = HIoFile { 9u };
	SIoRead textureWrite = MakeRangeWrite(texture, 0u, 1u, sources.emplace_back());
	textureWrite.NativeResource = target.GetNative();
	const SCase cases[] = {
		{ "a file source", fileSource, "a file source" },
		{ "0 bytes", MakeBufferWrite(target.GetNative(), 0u, target.Bytes.data(), 0u), "a buffer write of 0 bytes" },
		{ "no device", MakeBufferWrite(target.GetNative(), 0u, target.Bytes.data(), 256u), "no device attached", true },
		{
			"an offset past the end", MakeBufferWrite(target.GetNative(), 8193u, target.Bytes.data(), 16u),
			"bytes [8193, 8209) of a buffer of 8192 bytes"
		},
		{
			"an end past the buffer's", MakeBufferWrite(target.GetNative(), 8184u, target.Bytes.data(), 16u),
			"bytes [8184, 8200) of a buffer of 8192 bytes"
		},
		{
			"more than one request", MakeBufferWrite(large.GetNative(), 0u, large.Bytes.data(), maxBytes + 1u),
			"more than one request takes"
		},
		// 16 bytes: inside the texture's Width (32), so only the resource's kind refuses it.
		{
			"a texture given as a buffer", MakeBufferWrite(texture.GetNative(), 0u, target.Bytes.data(), 16u),
			"a texture given as a buffer"
		},
		{ "a texture write into a buffer", textureWrite, "a texture write into a buffer" },
	};

	CGpuSink sink(*backend);
	CBackendFirst backendFirst(backend);
	size_t reported = 0u;
	uint64 witnessEnd = 0u;
	for (const SCase& refusal : cases)
	{
		SCOPED_TRACE(refusal.Name);
		if (refusal.bDetach)
		{
			backend->AttachGpuDevice(nullptr);
		}
		const uint32 end[] = { 1u };
		const HIoBatch refused =
			backend->Issue(std::span<const SIoRead>(&refusal.Write, 1u), end, platform::EIoPriority::Normal, sink);
		ASSERT_TRUE(sink.WaitFor(++reported));
		const std::vector<CGpuSink::SReport> refusedReports = sink.Of(refused);
		ASSERT_EQ(refusedReports.size(), 1u);
		EXPECT_TRUE(
			refusedReports[0].Status.bFailed && refusedReports[0].Status.bRefused
			&& !refusedReports[0].Status.bCancelled);
		EXPECT_EQ(refusedReports[0].Status.FirstFailure, 0u);
		platform::SNativeFence fence;
		EXPECT_FALSE(backend->GetGpuFence(refused, fence)) << "a refused batch never went on a GPU queue";
		if (refusal.bDetach)
		{
			backend->AttachGpuDevice(device);
		}

		// The same factory takes the next valid write: the witness's next 4 KiB.
		std::vector<SIoRead> valid;
		AddBufferWrites(witness, witnessEnd, witnessEnd + 4096u, 1u, valid);
		witnessEnd += 4096u;
		const HIoBatch landed = backend->Issue(valid, end, platform::EIoPriority::Normal, sink);
		ASSERT_TRUE(sink.WaitFor(++reported));
		ASSERT_EQ(sink.Of(landed).size(), 1u);
		EXPECT_FALSE(sink.Of(landed)[0].Status.bFailed) << "a write after the refusal failed: the factory was poisoned";
		ASSERT_TRUE(backend->GetGpuFence(landed, fence));
		EXPECT_TRUE(BufferReadsBackAsWritten(witness, fence, 0u, witnessEnd));
	}
	EXPECT_TRUE(BufferReadsBackAs(target, platform::SNativeFence {}, targetBefore))
		<< "a refused write's buffer changed";
	EXPECT_TRUE(BufferReadsBackAs(large, platform::SNativeFence {}, largeBefore)) << "a refused write's buffer changed";
	std::vector<uint8> texels;
	FString error;
	ASSERT_TRUE(texture.ReadBack(0u, platform::SNativeFence {}, texels, &error)) << error.CStr();
	EXPECT_EQ(static_cast<size_t>(std::count(texels.begin(), texels.end(), uint8 { 0u })), texels.size())
		<< "a refused write landed";
	EXPECT_EQ(sink.GetViolations(), 0u);
	backend->AttachGpuDevice(nullptr);
	backend.reset();

	for (const SCase& refusal : cases)
	{
		uint32 named = 0u;
		for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
		{
			named += entry.Line.Contains(" refused: ") && entry.Line.Contains(refusal.Logged) ? 1u : 0u;
		}
		EXPECT_EQ(named, 1u) << refusal.Name << ": its refusal is logged once, naming '" << refusal.Logged << "'";
	}
	EXPECT_EQ(CountDirectStorageErrors(capture), 0u) << "DirectStorage never saw a bad request";
}

/**
 * The fake's parity (FakeIoBackend.h's GPU-batch model is what the pool's tests run on): the same batches, issued one at a
 * time to CFakeIoBackend (ManualStep) and to DirectStorage on WARP, are reported with the same statuses - group
 * by group: failed, refused, first failed read - and the groups that wrote read back the same texels and bytes from both:
 * valid texture writes, a texture given as a buffer, a write longer than one request and a file source (refused), a wrong
 * size (failed unrefused), a cancelled group, and a batch issued without a device; and from M9a (decision 27, piece D9)
 * buffer writes - whole, split in two writes, cancelled, mixed with texture writes in a batch (written) - and the buffer
 * writes both refuse: 0 bytes, past the buffer's end, more than one request, and a texture write into a buffer.
 */
TEST_F(DirectStorageIoBackendTest, TheFakeAndDirectStorageReportTheSameGroupsWithTheSameStatusesForTheSameGpuBatches)
{
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	std::unique_ptr<IIoBackend> backend = CreateBackend();
	ASSERT_NE(backend, nullptr);
	CFakeIoBackend::SDesc fakeDesc;
	fakeDesc.Seed = 5u;
	fakeDesc.Mode = CFakeIoBackend::EMode::ManualStep;   // completed after the cancel, on this thread
	fakeDesc.MaxReadBytes = backend->GetMaxReadBytes();
	CFakeIoBackend fake(fakeDesc);   // before the sources: it turns on the heap's live tracking
	assets::CAssetHeap heap;
	int fakeDevice = 0;

	// One batch's description, written for either backend: Kind per group.
	enum class EKind : uint8
	{
		Valid, TextureAsBuffer, TooLarge, FileSource, WrongSize, Cancelled,
		BufferValid, BufferSplit, BufferEmpty, BufferPastEnd, BufferTooLarge, BufferAsTexture, BufferCancelled,
	};
	struct SBatchCase
	{
		std::vector<EKind> Groups;
		bool bDevice = true;
	};
	const SBatchCase cases[] = {
		{ { EKind::Valid, EKind::Valid, EKind::Valid } },
		{ { EKind::Valid, EKind::TextureAsBuffer, EKind::Valid } },
		{ { EKind::WrongSize, EKind::Valid, EKind::TooLarge } },
		{ { EKind::FileSource, EKind::FileSource } },
		{ { EKind::Valid, EKind::Cancelled, EKind::Valid } },
		{ { EKind::Valid, EKind::Valid }, false },
		{ { EKind::BufferValid, EKind::Valid, EKind::BufferSplit } },
		{ { EKind::BufferEmpty, EKind::BufferValid, EKind::BufferPastEnd } },
		{ { EKind::BufferTooLarge, EKind::BufferAsTexture, EKind::BufferValid } },
		{ { EKind::Valid, EKind::BufferCancelled, EKind::BufferSplit } },
		{ { EKind::BufferValid, EKind::Valid }, false },
	};
	const auto isBuffer = [] (EKind Kind) { return Kind >= EKind::BufferValid; };
	const auto isCancelled = [] (EKind Kind) { return Kind == EKind::Cancelled || Kind == EKind::BufferCancelled; };
	struct SStatus
	{
		uint32 Group;
		bool bFailed;
		bool bRefused;
		bool bCancelled;
		uint32 FirstFailure;
		bool operator== (const SStatus&) const = default;
	};
	uint32 textureId = 40u;
	for (uint32 c = 0u; c < std::size(cases); ++c)
	{
		const SBatchCase& batchCase = cases[c];
		SCOPED_TRACE(FString::Format("batch case {}", c).CStr());
		std::vector<std::vector<SStatus>> statuses(2u);
		// Per backend, per written group: its texture's mip 0 as tight bytes, or its buffer's bytes.
		std::vector<std::vector<std::vector<uint8>>> texels(2u);
		for (uint32 side = 0u; side < 2u; ++side)
		{
			const bool bFake = side == 0u;
			IIoBackend& target = bFake ? static_cast<IIoBackend&>(fake) : *backend;
			target.AttachGpuDevice(batchCase.bDevice ? (bFake ? static_cast<void*>(&fakeDevice) : device) : nullptr);
			std::vector<std::unique_ptr<CTestTexture>> textures;   // per group: its texture, or null
			std::vector<std::unique_ptr<CTestBuffer>> buffers;     // per group: its buffer (also the fake side's bytes), or null
			std::vector<std::unique_ptr<test::CFakeGpuTexture>> fakeTextures;
			std::vector<std::unique_ptr<test::CFakeGpuBuffer>> fakeBuffers;
			std::vector<assets::SAssetHeapBlock> blocks;
			std::vector<SIoRead> writes;
			std::vector<uint32> groupEnds;
			// Source bytes in a heap block of their own (the fake checks a source's liveness by its block).
			const auto heapCopy = [&] (const uint8* Bytes, size_t Size)
			{
				assets::SAssetHeapBlock& block = blocks.emplace_back(heap.Allocate(
					std::max<size_t>(Size, 16u), 16u, assets::SAssetHeapTag { assets::EAssetHeapClass::Test, 0u, 0u }));
				std::memcpy(block.GetData(), Bytes, Size);
				return static_cast<const uint8*>(block.GetData());
			};
			for (uint32 g = 0u; g < batchCase.Groups.size(); ++g)
			{
				const EKind kind = batchCase.Groups[g];
				const uint64 cancelTag = 500u + g;
				if (!isBuffer(kind))
				{
					const uint32 width = kind == EKind::TooLarge ? 4096u : 48u + 16u * g;
					const uint32 height = kind == EKind::TooLarge ? 2048u : 40u;
					CTestTexture& texture = *textures.emplace_back(
						std::make_unique<CTestTexture>(device, textureId + g, width, height, 1u));
					buffers.emplace_back();
					std::vector<uint8> source;
					SIoRead write = MakeRangeWrite(texture, 0u, 1u, source, cancelTag);
					write.SourceMemory = heapCopy(source.data(), source.size());
					if (bFake)
					{
						write.NativeResource =
							fakeTextures.emplace_back(std::make_unique<test::CFakeGpuTexture>(width, height, 1u))
								->GetNative();
					}
					switch (kind)
					{
						case EKind::TextureAsBuffer:
							write.SubresourceCount = 0u;
							write.BufferOffset = 256u;
							break;
						case EKind::FileSource: write.File = HIoFile { 77u }; break;
						case EKind::WrongSize:
							write.Size -= 4u;
							write.RawSize = write.Size;
							break;
						default: break;
					}
					writes.push_back(write);
					groupEnds.push_back(static_cast<uint32>(writes.size()));
					continue;
				}
				const uint64 size = kind == EKind::BufferTooLarge ? uint64 { backend->GetMaxReadBytes() } + 64u
					: kind == EKind::BufferSplit ? 70001u + 1000u * g
					: 4099u + 512u * g;
				CTestBuffer& buffer = *buffers.emplace_back(std::make_unique<CTestBuffer>(device, textureId + g, size));
				textures.emplace_back();
				void* const native = bFake
					? fakeBuffers.emplace_back(std::make_unique<test::CFakeGpuBuffer>(size))->GetNative()
					: buffer.GetNative();
				const uint8* const source = heapCopy(buffer.Bytes.data(), buffer.Bytes.size());
				switch (kind)
				{
					case EKind::BufferSplit:
						writes.push_back(MakeBufferWrite(native, 0u, source, 30000u, cancelTag));
						writes.push_back(MakeBufferWrite(
							native, 30000u, source + 30000u, static_cast<uint32>(size - 30000u), cancelTag));
						break;
					case EKind::BufferEmpty:
						writes.push_back(MakeBufferWrite(native, 0u, source, 0u, cancelTag));
						break;
					case EKind::BufferPastEnd:
						writes.push_back(MakeBufferWrite(native, size - 100u, source, 200u, cancelTag));
						break;
					case EKind::BufferTooLarge:
						writes.push_back(MakeBufferWrite(
							native, 0u, source, static_cast<uint32>(backend->GetMaxReadBytes()) + 1u, cancelTag));
						break;
					case EKind::BufferAsTexture:
					{
						// A 16x16 mip's footprint, written as a texture's subresource into the buffer.
						SIoRead write = MakeBufferWrite(native, 0u, source, 16u * 16u * 4u, cancelTag);
						write.FirstSubresource = 0u;
						write.SubresourceCount = 1u;
						writes.push_back(write);
						break;
					}
					default:
						writes.push_back(MakeBufferWrite(native, 0u, source, static_cast<uint32>(size), cancelTag));
						break;
				}
				groupEnds.push_back(static_cast<uint32>(writes.size()));
			}
			CGpuSink sink(target, bFake);
			// A failed wait below returns with DirectStorage's batch in flight: then the backend goes before this side's
			// sink, sources and textures. A side that ends normally keeps it for the next case.
			CBackendFirst backendFirst(backend);
			if (bFake)
			{
				backendFirst.Dismiss();
			}
			const HIoBatch batch = target.Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
			for (uint32 g = 0u; g < batchCase.Groups.size(); ++g)
			{
				if (isCancelled(batchCase.Groups[g]))
				{
					target.Cancel(~0ull, 500u + g);
				}
			}
			if (bFake)
			{
				EXPECT_EQ(fake.CompleteAll(), 1u) << "a GPU batch completes whole";
			}
			ASSERT_TRUE(sink.WaitFor(groupEnds.size()));
			for (const CGpuSink::SReport& report : sink.Of(batch))
			{
				statuses[side].push_back(SStatus {
					report.Status.Group, report.Status.bFailed, report.Status.bRefused, report.Status.bCancelled,
					report.Status.bFailed ? report.Status.FirstFailure : 0u
				});
			}
			platform::SNativeFence fence;
			const bool bFence = target.GetGpuFence(batch, fence);
			for (const CGpuSink::SReport& report : sink.Of(batch))
			{
				if (report.Status.bFailed)
				{
					continue;
				}
				EXPECT_TRUE(bFence) << "a batch that wrote has a fence";
				const uint32 group = report.Status.Group;
				const SIoRead& write = writes[group == 0u ? 0u : groupEnds[group - 1u]];   // its group's first
				std::vector<uint8> bytes;
				FString error;
				if (bFake && isBuffer(batchCase.Groups[group]))
				{
					bytes = test::CFakeGpuBuffer::FromNative(write.NativeResource).Bytes;
				}
				else if (bFake)
				{
					bytes = test::CFakeGpuTexture::FromNative(write.NativeResource).ReadTight(0u);
				}
				else if (isBuffer(batchCase.Groups[group]))
				{
					EXPECT_TRUE(buffers[group]->ReadBack(fence, bytes, &error)) << error.CStr();
				}
				else
				{
					EXPECT_TRUE(textures[group]->ReadBack(0u, fence, bytes, &error)) << error.CStr();
				}
				texels[side].push_back(std::move(bytes));
			}
			target.AttachGpuDevice(nullptr);
			backendFirst.Dismiss();
		}
		EXPECT_EQ(statuses[0], statuses[1]) << "the fake and DirectStorage report the batch differently";
		ASSERT_EQ(texels[0].size(), texels[1].size());
		for (size_t i = 0u; i < texels[0].size(); ++i)
		{
			EXPECT_TRUE(texels[0][i] == texels[1][i]) << "written group " << i << " reads back differently";
		}
		textureId += 10u;
	}
	EXPECT_EQ(fake.ViolationCount(), 0u);
}


// ---- on the hardware adapter (decision 40: *GpuTest*, FRT_GPU_TESTS=1, under the GPU lock) ----

// Decision 9 on a real GPU: 200 batches of mixed sizes (one in eight with sides up to 2048, a 16 MiB mip 0) at Normal and
// High, every report counted against its batch's fence - 0 before it - published in issue order, read back equal. From M9a
// (decision 27, piece D9) the batches mix buffer writes with the texture writes: 0 to 2 buffers a batch, one in eight up to
// 20 MiB, in writes of at most GetMaxReadBytes() at increasing offsets - half split as the pool splits a stream and read back
// whole in the published batches whose textures are read back, half written at odd offsets from unaligned sources after an
// odd first write and each read back whole; DirectStorage logs no error record (RunGpuBatches).
TEST(DirectStorageGpuTest, TwoHundredBatchesOfMixedSizesAreReportedOnlyOnceTheirFenceIsReached)
{
	if (!AreGpuTestsOn())
	{
		GTEST_SKIP() << "the hardware adapter's tests run with FRT_GPU_TESTS=1, under the GPU lock (decision 40)";
	}
	FString error;
	void* const device = gputest::GetHardwareIoTestDevice(&error);
	ASSERT_NE(device, nullptr) << error.CStr();
	(void)RunGpuBatches(device, 200u, 256u, 2048u, 9u, true);
}

/**
 * The buffer write's device check (M9a decision 27) on two real devices: the I/O test device (WARP) and the hardware
 * adapter's are two devices of one process, so a write into a buffer of the hardware device, issued to a backend the WARP
 * device is attached to, is refused at Issue - its group alone, with one line naming a buffer of another device - before
 * DirectStorage sees it, which would fail every later GPU write of the factory on the device (D8's probe). After a first
 * valid write made the GPU queue, the group beside the refused one in its batch and the next batch's write, on the same
 * backend and so the same factory and queue, land and read back equal; the foreign buffer reads back untouched (zero), and
 * DirectStorage logs no error record. D3D12 makes one device per adapter in a process, so the second device is the hardware
 * adapter's and the case a *GpuTest*.
 */
TEST(DirectStorageGpuTest, ABufferOfAnotherDeviceIsRefusedAtIssueAndTheWritesAroundItLandOnTheSameFactory)
{
	if (!AreGpuTestsOn())
	{
		GTEST_SKIP() << "the hardware adapter's tests run with FRT_GPU_TESTS=1, under the GPU lock (decision 40)";
	}
	FString error;
	void* const hardware = gputest::GetHardwareIoTestDevice(&error);
	ASSERT_NE(hardware, nullptr) << error.CStr();
	void* const device = IoTestDevice();
	ASSERT_NE(device, nullptr);
	ASSERT_NE(device, hardware) << "two devices: WARP's and the hardware adapter's";
	test::CLogCapture capture;
	std::unique_ptr<IIoBackend> backend = platform::CreateHostIoBackend(DevHostDesc(), &error);
	ASSERT_NE(backend, nullptr) << error.CStr();
	backend->AttachGpuDevice(device);
	CTestBuffer foreign(hardware, 140u, 8192u);
	CTestBuffer witness(device, 141u, 3u * 4096u);
	ASSERT_NE(foreign.GetNative(), nullptr) << foreign.Error.CStr();
	ASSERT_NE(witness.GetNative(), nullptr) << witness.Error.CStr();

	CGpuSink sink(*backend);
	CBackendFirst backendFirst(backend);
	const uint32 oneGroup[] = { 1u };
	std::vector<SIoRead> before;
	AddBufferWrites(witness, 0u, 4096u, 1u, before);
	const HIoBatch first = backend->Issue(before, oneGroup, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(sink.WaitFor(1u));
	ASSERT_EQ(sink.Of(first).size(), 1u);
	EXPECT_FALSE(sink.Of(first)[0].Status.bFailed) << "the first valid write, which made the GPU queue";

	std::vector<SIoRead> mixed;
	mixed.push_back(MakeBufferWrite(foreign.GetNative(), 0u, foreign.Bytes.data(), 256u));
	AddBufferWrites(witness, 4096u, 8192u, 1u, mixed);
	const uint32 twoGroups[] = { 1u, 2u };
	const HIoBatch refused = backend->Issue(mixed, twoGroups, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(sink.WaitFor(3u));
	const std::vector<CGpuSink::SReport> reports = sink.Of(refused);
	ASSERT_EQ(reports.size(), 2u);
	EXPECT_TRUE(reports[0].Status.bFailed && reports[0].Status.bRefused && !reports[0].Status.bCancelled)
		<< "the foreign buffer's group is refused";
	EXPECT_EQ(reports[0].Status.FirstFailure, 0u);
	EXPECT_FALSE(reports[1].Status.bFailed) << "the group beside the refused one lands";

	std::vector<SIoRead> after;
	AddBufferWrites(witness, 8192u, 3u * 4096u, 1u, after);
	const HIoBatch last = backend->Issue(after, oneGroup, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(sink.WaitFor(4u));
	ASSERT_EQ(sink.Of(last).size(), 1u);
	EXPECT_FALSE(sink.Of(last)[0].Status.bFailed) << "a write after the refusal failed: the factory was poisoned";
	platform::SNativeFence fence;
	ASSERT_TRUE(backend->GetGpuFence(last, fence));
	EXPECT_TRUE(BufferReadsBackAsWritten(witness, fence, 0u, witness.Size));
	EXPECT_TRUE(BufferReadsBackAsWritten(foreign, platform::SNativeFence {}, 0u, 0u)) << "the refused write landed";
	EXPECT_EQ(sink.GetViolations(), 0u);
	backend->AttachGpuDevice(nullptr);
	backend.reset();

	uint32 named = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		named +=
			entry.Line.Contains(" refused: ") && entry.Line.Contains("a buffer of another device than the attached one")
				? 1u
				: 0u;
	}
	EXPECT_EQ(named, 1u) << "the refusal is logged once, naming the other device";
	EXPECT_EQ(CountDirectStorageErrors(capture), 0u) << "DirectStorage never saw the foreign buffer";
}

// The bad request on a real GPU (RunBadBand): the middle group's band past its subresource fails that group alone, its two
// neighbours land and read back equal, its one line is logged and DirectStorage logs no error record.
TEST(DirectStorageGpuTest, ABandPastItsSubresourceInTheMiddleGroupFailsItAloneAndItsNeighboursLand)
{
	if (!AreGpuTestsOn())
	{
		GTEST_SKIP() << "the hardware adapter's tests run with FRT_GPU_TESTS=1, under the GPU lock (decision 40)";
	}
	FString error;
	void* const device = gputest::GetHardwareIoTestDevice(&error);
	ASSERT_NE(device, nullptr) << error.CStr();
	RunBadBand(device);
}

#endif
