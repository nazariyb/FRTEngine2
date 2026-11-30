// CIoDispatcher's GPU writes (Assets/Io/IoTypes.h: IssueGpuWrites, GetGpuFence; AssetManager-Design §8.6; M8 decisions 3,
// 9, 17; piece D8), over CFakeIoBackend's GPU-batch model (Assets/Runtime/FakeIoBackend.h). Invariants:
// - a call's writes go to the backend as one batch, grouped as given, never split; each group's status reaches the
//   caller's sink exactly once, and the dispatcher counts the groups in GroupsInFlight until then: IsIdle is false while
//   one is in flight; GetGpuFence answers the batch's fence for a GPU batch of this dispatcher's, and false for a CPU
//   batch's handle or none;
// - CancelSlot fails the GPU groups of that slot's cancel tag alone, CancelAll every one;
// - DrainForBarrier returns only once every GPU group was reported to the caller's sink, and so does the destructor;
// - a write longer than the backend's GetMaxReadBytes() is refused (bRefused), never split - one read of it reaches the
//   backend - with one line naming [Assets] IoStagingMB and its size, while its batch's other group writes.
// The fake's ViolationCount() is 0 throughout (no source freed or written early). Every wait is bounded. Headless-guarded,
// as every GPU-destination test is (M8 conventions).
#include <gtest/gtest.h>

#include "TestCommon.h"

#if !defined(FRT_HEADLESS)

#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/FakeIoBackend.h"
#include "Assets/Types/TextureTypes.h"
#include "Containers/String.h"
#include "Jobs/WorkerPool.h"
#include "Log/LogCapture.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;
using test::CFakeGpuTexture;
using test::CFakeIoBackend;


namespace
{
std::filesystem::path SourceRoot ()
{
	return std::filesystem::temp_directory_path() / FString::Format("FRT Запис GPU 写入 😀 {}", platform::GetCurrentProcessId()).ToPath();
}

jobs::SWorkerPoolDesc MakePoolDesc ()
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = 2u;
	desc.Name = "FRT GpuWriteTest";
	return desc;
}

uint64 TagOf (uint32 Slot, uint32 LoadEpoch = 1u)
{
	return (static_cast<uint64>(LoadEpoch) << 32u) | Slot;
}

// Records each status the dispatcher forwards, on whichever thread; the test reads them under the lock.
class CRecordingSink final : public platform::IIoCompletionSink
{
public:
	void OnGroupsComplete (platform::HIoBatch Batch, std::span<const platform::SIoGroupStatus> Groups) override
	{
		const std::lock_guard lock(Mutex);
		for (const platform::SIoGroupStatus& status : Groups)
		{
			Reports.emplace_back(Batch.Value, status);
		}
	}

	[[nodiscard]] size_t GetCount ()
	{
		const std::lock_guard lock(Mutex);
		return Reports.size();
	}

	// Group's status, or a default one (Group ~0) when it was not reported.
	[[nodiscard]] platform::SIoGroupStatus Of (uint32 Group)
	{
		const std::lock_guard lock(Mutex);
		for (const auto& [batch, status] : Reports)
		{
			if (status.Group == Group)
			{
				return status;
			}
		}
		return platform::SIoGroupStatus { ~0u, false, 0u, false };
	}

	std::mutex Mutex;
	std::vector<std::pair<uint64, platform::SIoGroupStatus>> Reports;
};

class IoDispatcherGpuWriteTest : public ::testing::Test
{
protected:
	IoDispatcherGpuWriteTest ()
	{
		CAssetHeap::EnableLiveTracking();   // before any source exists, so the fake checks every one
	}

	// A memory-source write of mips [First, First + Count) of Texture, its source a heap block of the range's footprint
	// layout filled with Fill (kept alive in Blocks).
	platform::SIoRead MakeWrite (CFakeGpuTexture& Texture, uint32 First, uint32 Count, uint8 Fill, uint64 CancelTag)
	{
		const uint64 total = ComputeTextureFootprints(Texture.Width, Texture.Height, First, Count, {});
		SAssetHeapBlock& block = Blocks.emplace_back(Heap.Allocate(total, 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u }));
		std::memset(block.GetData(), Fill, static_cast<size_t>(total));
		platform::SIoRead write;
		write.SourceMemory = block.GetData();
		write.Size = static_cast<uint32>(total);
		write.RawSize = write.Size;
		write.NativeResource = Texture.GetNative();
		write.FirstSubresource = static_cast<uint16>(First);
		write.SubresourceCount = static_cast<uint16>(Count);
		write.CancelTag = CancelTag;
		return write;
	}

	// Pumps the dispatcher's owner side until Done(); false after 10 s.
	template <typename F>
	bool Pump (CIoDispatcher& Dispatcher, F&& Done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			Pool.PumpCompletions();
			(void)Dispatcher.DrainCompletions([] (SIoGroupResult&) {});
			Pool.WaitForCompletions(0.002);
		}
		return true;
	}

	CAssetHeap Heap;
	std::deque<SAssetHeapBlock> Blocks;   // the writes' sources, freed once the test's dispatcher is gone
	CDdcChunkSource Source { SourceRoot() };
	jobs::CWorkerPool Pool { MakePoolDesc() };
};
}


// One call is one batch of the given groups at the given priority: GroupsInFlight counts them and IsIdle is false until
// the fake completes the batch (whole, after its fence); then each status reached the caller's sink once, the textures
// hold their sources, GetGpuFence answers the batch's reached fence, and false for a CPU batch's handle and for none.
TEST_F(IoDispatcherGpuWriteTest, GpuWritesGoAsOneBatchAndEachGroupsStatusReachesTheCallersSinkOnce)
{
	CFakeIoBackend fake(CFakeIoBackend::SDesc { .Seed = 3u, .Mode = CFakeIoBackend::EMode::ManualStep });
	int device = 0;
	fake.AttachGpuDevice(&device);
	CRecordingSink sink;
	{
		CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
		CFakeGpuTexture first(64u, 32u, 7u);
		CFakeGpuTexture second(17u, 9u, 5u);
		const platform::SIoRead writes[] = { MakeWrite(first, 0u, 1u, 0x11u, TagOf(1u)), MakeWrite(first, 1u, 6u, 0x12u, TagOf(1u)),
			MakeWrite(second, 0u, 5u, 0x21u, TagOf(2u)) };
		const uint32 groupEnds[] = { 2u, 3u };
		const platform::HIoBatch batch = dispatcher.IssueGpuWrites(writes, groupEnds, ELoadPriority::High, sink);
		ASSERT_TRUE(batch.IsValid());
		EXPECT_EQ(fake.GetStats().BatchesIssued, 1u);
		EXPECT_EQ(fake.GetStats().ReadsIssued, 3u) << "never split";
		EXPECT_EQ(fake.GetPendingGroupCount(), 2u);
		EXPECT_FALSE(dispatcher.IsIdle()) << "a GPU batch in flight";
		EXPECT_EQ(dispatcher.GetStats().GroupsInFlight, 2u);
		EXPECT_EQ(sink.GetCount(), 0u);

		EXPECT_EQ(fake.CompleteAll(), 1u) << "a GPU batch completes whole";
		EXPECT_EQ(sink.GetCount(), 2u);
		EXPECT_FALSE(sink.Of(0u).bFailed);
		EXPECT_FALSE(sink.Of(1u).bFailed);
		EXPECT_TRUE(dispatcher.IsIdle());
		EXPECT_EQ(dispatcher.GetStats().GroupsInFlight, 0u);
		EXPECT_EQ(first.ReadTight(0u), std::vector<uint8>(64u * 4u * 32u, 0x11u));
		EXPECT_EQ(first.ReadTight(6u), std::vector<uint8>(4u, 0x12u));
		EXPECT_EQ(second.ReadTight(4u), std::vector<uint8>(4u, 0x21u));

		platform::SNativeFence fence;
		ASSERT_TRUE(dispatcher.GetGpuFence(batch, fence));
		EXPECT_EQ(test::GetFakeFenceCompletedValue(fence), fence.Value) << "reached once reported";
		EXPECT_FALSE(dispatcher.GetGpuFence(platform::HIoBatch {}, fence));
		EXPECT_FALSE(dispatcher.GetGpuFence(platform::HIoBatch { batch.Value + 100u }, fence)) << "no batch of this dispatcher's";
	}
	EXPECT_EQ(fake.ViolationCount(), 0u);
}

// Cancel tags reach GPU writes as they reach reads: CancelSlot fails that slot's group alone, CancelAll every group.
TEST_F(IoDispatcherGpuWriteTest, CancelSlotFailsThatSlotsGpuGroupAloneAndCancelAllEveryOne)
{
	CFakeIoBackend fake(CFakeIoBackend::SDesc { .Seed = 4u, .Mode = CFakeIoBackend::EMode::ManualStep, .bCancelledReadsMayLand = false });
	int device = 0;
	fake.AttachGpuDevice(&device);
	CRecordingSink bySlot;
	CRecordingSink byAll;
	{
		CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
		CFakeGpuTexture a(16u, 16u, 1u);
		CFakeGpuTexture b(16u, 16u, 1u);
		CFakeGpuTexture c(16u, 16u, 1u);
		const platform::SIoRead writes[] = { MakeWrite(a, 0u, 1u, 0xAAu, TagOf(1u)), MakeWrite(b, 0u, 1u, 0xBBu, TagOf(2u)),
			MakeWrite(c, 0u, 1u, 0xCCu, TagOf(3u)) };
		const uint32 groupEnds[] = { 1u, 2u, 3u };
		dispatcher.IssueGpuWrites(writes, groupEnds, ELoadPriority::Normal, bySlot);
		dispatcher.CancelSlot(HAsset { 2u, 1u }, 1u);
		fake.CompleteAll();
		ASSERT_EQ(bySlot.GetCount(), 3u);
		EXPECT_FALSE(bySlot.Of(0u).bFailed);
		EXPECT_TRUE(bySlot.Of(1u).bFailed);
		EXPECT_EQ(bySlot.Of(1u).FirstFailure, 1u);
		EXPECT_FALSE(bySlot.Of(2u).bFailed);
		EXPECT_EQ(b.ReadTight(0u), std::vector<uint8>(16u * 4u * 16u, 0u)) << "a cancelled write that does not land";

		dispatcher.IssueGpuWrites(writes, groupEnds, ELoadPriority::Normal, byAll);
		dispatcher.CancelAll();
		fake.CompleteAll();
		ASSERT_EQ(byAll.GetCount(), 3u);
		for (uint32 group = 0u; group < 3u; ++group)
		{
			EXPECT_TRUE(byAll.Of(group).bFailed) << "group " << group;
		}
		EXPECT_TRUE(dispatcher.IsIdle());
	}
	EXPECT_EQ(fake.ViolationCount(), 0u);
}

// The barrier's drain reaches GPU batches: DrainForBarrier returns only once every GPU group was reported to the caller's
// sink (the fake reports 100-200 ms later, on its own thread), and the dispatcher's destructor waits the same way.
TEST_F(IoDispatcherGpuWriteTest, DrainForBarrierAndTheDestructorWaitForEveryGpuGroup)
{
	CFakeIoBackend fake(CFakeIoBackend::SDesc { .Seed = 6u, .Mode = CFakeIoBackend::EMode::Scheduled, .MaxDelayMs = 100.0, .LateFraction = 1.0,
		.LateDelayMs = 100.0 });
	int device = 0;
	fake.AttachGpuDevice(&device);
	CFakeGpuTexture texture(32u, 32u, 6u);
	CRecordingSink drained;
	CRecordingSink destroyed;
	{
		CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
		const platform::SIoRead writes[] = { MakeWrite(texture, 0u, 1u, 1u, TagOf(1u)), MakeWrite(texture, 1u, 5u, 2u, TagOf(2u)) };
		const uint32 groupEnds[] = { 1u, 2u };
		dispatcher.IssueGpuWrites(writes, groupEnds, ELoadPriority::Normal, drained);
		EXPECT_FALSE(dispatcher.IsIdle());
		const auto start = std::chrono::steady_clock::now();
		dispatcher.DrainForBarrier();
		EXPECT_EQ(drained.GetCount(), 2u) << "DrainForBarrier returned before the GPU batch reported";
		EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(50)) << "the fake's delay is 100 ms or more";
		EXPECT_TRUE(dispatcher.IsIdle());

		dispatcher.IssueGpuWrites(writes, groupEnds, ELoadPriority::Normal, destroyed);
	}
	EXPECT_EQ(destroyed.GetCount(), 2u) << "the destructor returned before the GPU batch reported";
	EXPECT_EQ(fake.ViolationCount(), 0u);
}

// Never split, never asserted (decision 17): with a backend whose largest request is 8 MiB, a 16 MiB write (a 2048x2048
// mip) is refused - its group fails with bRefused, the fake saw it as one read - and one line names [Assets] IoStagingMB
// and its size; the batch's other group writes.
TEST_F(IoDispatcherGpuWriteTest, AWriteLargerThanTheBackendTakesIsRefusedNeverSplitAndItsLineNamesTheStagingSetting)
{
	CFakeIoBackend fake(CFakeIoBackend::SDesc { .Seed = 7u, .Mode = CFakeIoBackend::EMode::ManualStep, .MaxReadBytes = 8u << 20u });
	int device = 0;
	fake.AttachGpuDevice(&device);
	CRecordingSink sink;
	test::CLogCapture capture;
	{
		CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
		CFakeGpuTexture huge(2048u, 2048u, 1u);
		CFakeGpuTexture tiny(8u, 8u, 1u);
		const platform::SIoRead writes[] = { MakeWrite(huge, 0u, 1u, 0x3Cu, TagOf(1u)), MakeWrite(tiny, 0u, 1u, 0x5Au, TagOf(2u)) };
		ASSERT_EQ(writes[0].Size, 16u << 20u);
		const uint32 groupEnds[] = { 1u, 2u };
		dispatcher.IssueGpuWrites(writes, groupEnds, ELoadPriority::Normal, sink);
		EXPECT_EQ(fake.GetStats().ReadsIssued, 2u) << "never split";
		fake.CompleteAll();
		ASSERT_TRUE(Pump(dispatcher, [&] { return dispatcher.IsIdle(); }));
		ASSERT_EQ(sink.GetCount(), 2u);
		EXPECT_TRUE(sink.Of(0u).bFailed && sink.Of(0u).bRefused);
		EXPECT_FALSE(sink.Of(1u).bFailed);
		EXPECT_EQ(tiny.ReadTight(0u), std::vector<uint8>(8u * 4u * 8u, 0x5Au));
		EXPECT_EQ(huge.WritesLanded, 0u);
	}
	uint32 named = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		named += entry.Line.Contains("[Assets] IoStagingMB") && entry.Line.Contains("16777216 bytes") ? 1u : 0u;
	}
	EXPECT_EQ(named, 1u);
	EXPECT_EQ(fake.ViolationCount(), 0u);
}

#endif
