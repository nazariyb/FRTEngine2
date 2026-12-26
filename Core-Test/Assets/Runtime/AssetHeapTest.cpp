// CAssetHeap (AssetManager-Design §8.7, §8.15; M6 piece B6): the tagged, thread-safe allocator of I/O destinations,
// decode outputs and bulk payloads. Invariants: any thread allocates and frees, and a block freed on another thread
// uncounts from the heap that allocated it; every counter (total, class, asset type, load set) returns to zero once
// every block is freed, and its peak is the most bytes ever live at once under that tag; blocks of LargeBlockBytes or
// more each get a range of their own (counted as a virtual range, started on the allocation granularity) and those
// ranges go back to the OS; every block is aligned as asked and exactly as large as asked; the last reference frees;
// dev metadata counts under its own class; and in Debug a late reader sees poison (small blocks, filled with 0xDD by the
// heap before the CRT frees them) or faults (large ranges are decommitted at once and stay reserved for a while), while
// other builds release a large range at once. Seeds are fixed and printed with every failure.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <latch>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "Assets/BenchmarkBudget.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Platform/VirtualMemory.h"

#include <Windows.h>
#if FRT_BUILD_DEBUG
#include <crtdbg.h>
#endif

using namespace frt;
using namespace frt::assets;


namespace
{
constexpr uint64 MiB = 1024u * 1024u;

// What the OS says about the page at Address: MEM_COMMIT, MEM_RESERVE or MEM_FREE.
DWORD GetPageState (const void* Address)
{
	MEMORY_BASIC_INFORMATION info = {};
	if (VirtualQuery(Address, &info, sizeof(info)) == 0u)
	{
		return 0u;
	}
	return info.State;
}

bool IsAligned (const void* Address, uint64 Align)
{
	return (reinterpret_cast<uintptr_t>(Address) & (Align - 1u)) == 0u;
}

[[nodiscard]] testing::AssertionResult CountersAreZero (const SAssetHeapCounters& Counters)
{
	if (Counters.Bytes == 0u && Counters.Blocks == 0u && Counters.VirtualRanges == 0u)
	{
		return testing::AssertionSuccess();
	}
	return testing::AssertionFailure() << Counters.Bytes << " bytes, " << Counters.Blocks << " blocks, "
		<< Counters.VirtualRanges << " virtual ranges still counted";
}
}


// 16 threads, each with its own tag, allocate and free random sizes on both sides of LargeBlockBytes at random
// alignments, and hand some blocks to other threads to free (under a shared tag). Each thread knows the most bytes its
// own tag ever had live, which only it allocates and frees, so the heap's per-tag peaks must equal those exactly. Before
// they free the rest, every thread holds a large block at once, so the total counts at least 16 live ranges; at the end
// every counter is zero. 16 threads x FixtureSize(1500) operations (300 in Debug), seed printed.
TEST(AssetHeap, SixteenThreadsAllocatingAndFreeingAcrossTheLargeBoundaryLeaveEveryCounterAtZeroWithExactPeaks)
{
	constexpr uint32 ThreadCount = 16u;
	const uint32 OperationsPerThread = bench::FixtureSize(1500u);
	constexpr uint64 Seed = 0xB6A55E7ull;
	constexpr uint16 SharedAssetType = 0xFFF0u;
	constexpr uint32 SharedLoadSet = 0xFFFFFFF0u;
	SCOPED_TRACE(testing::Message() << "seed " << Seed);

	CAssetHeap heap;
	std::mutex handOffMutex;
	std::vector<SAssetHeapBlock> handOff;
	std::latch allHoldALargeBlock(ThreadCount + 1u);
	std::latch counted(1u);
	std::atomic<uint32> misaligned { 0u };
	std::atomic<uint32> wrongSize { 0u };
	std::atomic<uint32> failedAllocations { 0u };
	std::atomic<uint32> largeAllocations { 0u };
	std::vector<uint64> maxLiveBytes(ThreadCount, 0u);

	const auto run = [&] (uint32 Thread)
	{
		std::mt19937_64 random(Seed + Thread);
		const SAssetHeapTag ownTag {
			static_cast<EAssetHeapClass>(Thread % 4u), static_cast<uint16>(Thread + 1u), 1000u + Thread
		};
		const SAssetHeapTag sharedTag { EAssetHeapClass::Test, SharedAssetType, SharedLoadSet };
		std::vector<SAssetHeapBlock> held;
		uint64 liveBytes = 0u;

		const auto allocate = [&] (uint64 Bytes, const SAssetHeapTag& Tag) -> SAssetHeapBlock
		{
			const uint32 align = 1u << (random() % 13u);   // 1 ... 4096
			SAssetHeapBlock block = heap.Allocate(Bytes, align, Tag);
			if (!block.IsValid())
			{
				failedAllocations.fetch_add(1u);
				return block;
			}
			misaligned.fetch_add(IsAligned(block.GetData(), align) ? 0u : 1u);
			wrongSize.fetch_add(block.GetSize() == Bytes ? 0u : 1u);
			largeAllocations.fetch_add(Bytes >= CAssetHeap::LargeBlockBytes ? 1u : 0u);
			uint8* const bytes = static_cast<uint8*>(block.GetData());
			bytes[0] = static_cast<uint8>(Thread);   // both ends are writable memory
			bytes[Bytes - 1u] = static_cast<uint8>(Thread);
			return block;
		};
		const auto pickSize = [&] () -> uint64
		{
			const uint32 kind = static_cast<uint32>(random() % 100u);
			if (kind < 85u)
			{
				return 1u + random() % (64u * 1024u);
			}
			if (kind < 90u)
			{
				return CAssetHeap::LargeBlockBytes - 1u - random() % 4096u;   // just under the boundary
			}
			return CAssetHeap::LargeBlockBytes + random() % MiB;   // on it or above
		};

		for (uint32 op = 0u; op < OperationsPerThread; ++op)
		{
			const uint32 choice = static_cast<uint32>(random() % 100u);
			if (choice < 50u || held.empty())
			{
				const uint64 bytes = pickSize();
				SAssetHeapBlock block = allocate(bytes, ownTag);
				if (block.IsValid())
				{
					liveBytes += bytes;
					maxLiveBytes[Thread] = std::max(maxLiveBytes[Thread], liveBytes);
					held.push_back(std::move(block));
				}
			}
			else if (choice < 90u)
			{
				const size_t index = static_cast<size_t>(random() % held.size());
				liveBytes -= held[index].GetSize();
				std::swap(held[index], held.back());
				held.pop_back();
			}
			else
			{
				// A block of the shared tag for whichever thread comes next to free (or the test, at the end).
				SAssetHeapBlock block = allocate(pickSize(), sharedTag);
				const std::lock_guard lock(handOffMutex);
				if (!handOff.empty() && random() % 2u == 0u)
				{
					handOff.pop_back();
				}
				if (block.IsValid())
				{
					handOff.push_back(std::move(block));
				}
			}
		}

		SAssetHeapBlock large = allocate(CAssetHeap::LargeBlockBytes + 4096u * Thread, ownTag);
		if (large.IsValid())
		{
			liveBytes += large.GetSize();
			maxLiveBytes[Thread] = std::max(maxLiveBytes[Thread], liveBytes);
		}
		allHoldALargeBlock.arrive_and_wait();
		counted.wait();
		large.Reset();
		std::shuffle(held.begin(), held.end(), random);
		held.clear();
	};

	std::vector<std::thread> threads;
	for (uint32 t = 0u; t < ThreadCount; ++t)
	{
		threads.emplace_back(run, t);
	}
	allHoldALargeBlock.arrive_and_wait();
	const SAssetHeapCounters whileHeld = heap.GetTotal();
	counted.count_down();
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	EXPECT_EQ(heap.GetAssetTypeCounters(SharedAssetType).Blocks, handOff.size())
		<< "what is left of the handed-off blocks";
	handOff.clear();

	EXPECT_EQ(failedAllocations.load(), 0u);
	EXPECT_EQ(misaligned.load(), 0u);
	EXPECT_EQ(wrongSize.load(), 0u);
	EXPECT_GE(largeAllocations.load(), ThreadCount * 2u) << "the run crossed the large-block boundary";
	EXPECT_GE(whileHeld.VirtualRanges, ThreadCount) << "every thread held a large block of its own range at once";
	EXPECT_GE(whileHeld.Blocks, whileHeld.VirtualRanges);

	const SAssetHeapCounters total = heap.GetTotal();
	EXPECT_TRUE(CountersAreZero(total));
	uint64 largestTagPeak = 0u;
	uint64 sumOfPeaks = 0u;
	for (uint32 t = 0u; t < ThreadCount; ++t)
	{
		const SAssetHeapCounters byType = heap.GetAssetTypeCounters(static_cast<uint16>(t + 1u));
		const SAssetHeapCounters bySet = heap.GetLoadSetCounters(1000u + t);
		EXPECT_TRUE(CountersAreZero(byType)) << "thread " << t;
		EXPECT_TRUE(CountersAreZero(bySet)) << "thread " << t;
		EXPECT_EQ(byType.PeakBytes, maxLiveBytes[t])
			<< "thread " << t << ": the per-type peak is the most it ever held";
		EXPECT_EQ(bySet.PeakBytes, maxLiveBytes[t]) << "thread " << t << ": the per-set peak is the most it ever held";
		largestTagPeak = std::max(largestTagPeak, byType.PeakBytes);
		sumOfPeaks += byType.PeakBytes;
	}
	const SAssetHeapCounters shared = heap.GetAssetTypeCounters(SharedAssetType);
	EXPECT_TRUE(CountersAreZero(shared));
	EXPECT_TRUE(CountersAreZero(heap.GetLoadSetCounters(SharedLoadSet)));
	sumOfPeaks += shared.PeakBytes;
	EXPECT_GE(total.PeakBytes, largestTagPeak);
	EXPECT_LE(total.PeakBytes, sumOfPeaks);
	for (uint32 c = 0u; c < AssetHeapClassCount; ++c)
	{
		EXPECT_TRUE(CountersAreZero(heap.GetClassCounters(static_cast<EAssetHeapClass>(c)))) << "class " << c;
	}
}

// Every size on both sides of the boundary at every alignment: the data starts aligned, the block is exactly the size
// asked, every byte is writable, the tag comes back; a large block starts on the allocation granularity (a range of its
// own) and counts one virtual range, a small one none.
TEST(AssetHeap, EveryBlockIsAlignedAsAskedExactlyAsLargeAsAskedAndLargeOnesAreRangesOfTheirOwn)
{
	CAssetHeap heap;
	const uint64 sizes[] = {
		1u, 7u, 64u, 4095u, 65536u, CAssetHeap::LargeBlockBytes - 1u, CAssetHeap::LargeBlockBytes,
		CAssetHeap::LargeBlockBytes + 1u, 3u * MiB + 5u
	};
	const uint32 aligns[] = { 1u, 2u, 4u, 8u, 16u, 64u, 256u, 4096u };
	const uint64 granularity = platform::GetAllocationGranularity();
	for (const uint64 size : sizes)
	{
		for (const uint32 align : aligns)
		{
			const SAssetHeapTag tag { EAssetHeapClass::Decode, static_cast<uint16>(align), static_cast<uint32>(size) };
			const uint64 rangesBefore = heap.GetTotal().VirtualRanges;
			SAssetHeapBlock block = heap.Allocate(size, align, tag);
			ASSERT_TRUE(block.IsValid()) << size << " bytes at " << align;
			EXPECT_TRUE(IsAligned(block.GetData(), align)) << size << " bytes at " << align;
			EXPECT_EQ(block.GetSize(), size);
			EXPECT_EQ(block.GetBytes().size(), size);
			EXPECT_EQ(block.GetTag().Class, EAssetHeapClass::Decode);
			EXPECT_EQ(block.GetTag().AssetType, static_cast<uint16>(align));
			EXPECT_EQ(block.GetTag().LoadSet, static_cast<uint32>(size));
			std::memset(block.GetData(), 0x5A, static_cast<size_t>(size));
			const bool bLarge = size >= CAssetHeap::LargeBlockBytes;
			EXPECT_EQ(heap.GetTotal().VirtualRanges, rangesBefore + (bLarge ? 1u : 0u)) << size << " bytes";
			if (bLarge)
			{
				EXPECT_TRUE(IsAligned(block.GetData(), granularity)) << "a large block is a range of its own";
				EXPECT_EQ(GetPageState(block.GetData()), static_cast<DWORD>(MEM_COMMIT));
			}
		}
	}
	EXPECT_TRUE(CountersAreZero(heap.GetTotal()));
}

// Copies share one block: the counters see it once, a copy outlives the original, and the last reference frees it and
// uncounts its tag - on another thread than the one that allocated it.
TEST(AssetHeap, TheLastReferenceFreesTheBlockOnWhateverThreadDropsIt)
{
	CAssetHeap heap;
	const SAssetHeapTag tag { EAssetHeapClass::Payload, 9u, 77u };
	SAssetHeapBlock original = heap.Allocate(256u, 16u, tag);
	ASSERT_TRUE(original.IsValid());
	SAssetHeapBlock copy = original;
	EXPECT_EQ(original.GetRefCount(), 2u);
	EXPECT_TRUE(copy == original);
	EXPECT_EQ(heap.GetTotal().Blocks, 1u);
	original.Reset();
	EXPECT_FALSE(original.IsValid());
	EXPECT_EQ(copy.GetRefCount(), 1u);
	EXPECT_EQ(heap.GetAssetTypeCounters(9u).Bytes, 256u) << "the copy keeps the block";

	std::thread other([moved = std::move(copy)] () mutable { moved.Reset(); });
	other.join();
	EXPECT_TRUE(CountersAreZero(heap.GetTotal()));
	EXPECT_TRUE(CountersAreZero(heap.GetAssetTypeCounters(9u)));
	EXPECT_TRUE(CountersAreZero(heap.GetLoadSetCounters(77u)));
	EXPECT_EQ(heap.GetAssetTypeCounters(9u).PeakBytes, 256u);
}

// The peak is the most bytes ever live at once, per tag and in total: 100 + 200 + 300 live, then 200 freed and 50 more
// is 450 bytes against a peak of 600.
TEST(AssetHeap, ThePeakIsTheMostBytesEverLiveAtOnce)
{
	CAssetHeap heap;
	const SAssetHeapTag tag { EAssetHeapClass::Io, 3u, 5u };
	SAssetHeapBlock a = heap.Allocate(100u, 8u, tag);
	SAssetHeapBlock b = heap.Allocate(200u, 8u, tag);
	SAssetHeapBlock c = heap.Allocate(300u, 8u, tag);
	b.Reset();
	SAssetHeapBlock d = heap.Allocate(50u, 8u, tag);
	for (const SAssetHeapCounters& counters : {
		heap.GetTotal(), heap.GetClassCounters(EAssetHeapClass::Io), heap.GetAssetTypeCounters(3u),
		heap.GetLoadSetCounters(5u)
	})
	{
		EXPECT_EQ(counters.Bytes, 450u);
		EXPECT_EQ(counters.Blocks, 3u);
		EXPECT_EQ(counters.PeakBytes, 600u);
	}
}

// Dev-only metadata counts under its own class, so what a package would hold (every other class) is the total minus it.
TEST(AssetHeap, DevMetadataCountsUnderItsOwnClass)
{
	CAssetHeap heap;
	SAssetHeapBlock payload = heap.Allocate(1000u, 16u, SAssetHeapTag { EAssetHeapClass::Payload, 8u, 1u });
	SAssetHeapBlock metadata = heap.Allocate(4000u, 16u, SAssetHeapTag { EAssetHeapClass::DevMetadata });
	EXPECT_EQ(heap.GetClassCounters(EAssetHeapClass::DevMetadata).Bytes, 4000u);
	EXPECT_EQ(heap.GetClassCounters(EAssetHeapClass::Payload).Bytes, 1000u);
	EXPECT_EQ(heap.GetTotal().Bytes, 5000u);
	EXPECT_EQ(heap.GetTotal().Bytes - heap.GetClassCounters(EAssetHeapClass::DevMetadata).Bytes, 1000u);
}

// The live-block hook covers large blocks as it covers small ones: a serial while live, for the block's own bytes only,
// and 0 once freed.
TEST(AssetHeap, LargeBlocksHaveLiveSerialsUntilFreed)
{
	CAssetHeap::EnableLiveTracking();
	CAssetHeap heap;
	SAssetHeapBlock block = heap.Allocate(2u * MiB, 64u, SAssetHeapTag { EAssetHeapClass::Test });
	ASSERT_TRUE(block.IsValid());
	const uint64 serial = CAssetHeap::GetLiveSerial(block.GetData(), block.GetSize());
	EXPECT_NE(serial, 0u);
	EXPECT_EQ(CAssetHeap::GetLiveSerial(static_cast<uint8*>(block.GetData()) + MiB, MiB), serial);
	EXPECT_EQ(CAssetHeap::GetLiveSerial(block.GetData(), block.GetSize() + 1u), 0u) << "past the block's end";
	const void* const address = block.GetData();
	block.Reset();
	EXPECT_EQ(CAssetHeap::GetLiveSerial(address, 2u * MiB), 0u);
}

// A freed large range: Debug decommits it at once and keeps it reserved (a late reader faults rather than read a later
// block at the same addresses), releasing the oldest ones once enough are kept; other builds release it at once.
TEST(AssetHeap, AFreedLargeRangeIsDecommittedAtOnceInDebugAndReleasedAtOnceOtherwise)
{
	CAssetHeap heap;
	const SAssetHeapTag tag { EAssetHeapClass::Test };
	SAssetHeapBlock block = heap.Allocate(CAssetHeap::LargeBlockBytes, 4096u, tag);
	ASSERT_TRUE(block.IsValid());
	const void* const first = block.GetData();
	EXPECT_EQ(GetPageState(first), static_cast<DWORD>(MEM_COMMIT));
	block.Reset();
#if FRT_BUILD_DEBUG
	EXPECT_EQ(GetPageState(first), static_cast<DWORD>(MEM_RESERVE)) << "decommitted, still reserved";
	// Many more frees push the first range out of the bounded quarantine. All of them are allocated first, while the
	// first range is still kept, so that no new reservation can take back an address the quarantine released.
	std::vector<SAssetHeapBlock> more;
	for (uint32 i = 0u; i < 200u; ++i)
	{
		more.push_back(heap.Allocate(CAssetHeap::LargeBlockBytes, 4096u, tag));
		ASSERT_TRUE(more.back().IsValid());
	}
	const void* const second = more.front().GetData();
	const void* const last = more.back().GetData();
	for (SAssetHeapBlock& held : more)
	{
		held.Reset();   // freed in allocation order
	}
	EXPECT_EQ(GetPageState(first), static_cast<DWORD>(MEM_FREE)) << "the oldest quarantined range went back";
	EXPECT_EQ(GetPageState(second), static_cast<DWORD>(MEM_FREE)) << "the next oldest too";
	EXPECT_EQ(GetPageState(last), static_cast<DWORD>(MEM_RESERVE)) << "the newest is still kept";
#else
	EXPECT_EQ(GetPageState(first), static_cast<DWORD>(MEM_FREE)) << "released with the block";
#endif
	EXPECT_TRUE(CountersAreZero(heap.GetTotal()));
}

#if FRT_BUILD_DEBUG
namespace
{
// The debug CRT's allocation hook, armed around one free on one thread. The CRT calls it for the free of the CRT block
// that holds an aligned allocation before it fills that block with its own 0xDD (ucrt debug_heap.cpp, _free_dbg_nolock),
// so it sees whether the heap had already poisoned Data.
struct SPoisonProbe
{
	std::atomic<bool> bArmed { false };
	DWORD Thread = 0u;
	const uint8* Data = nullptr;
	size_t Size = 0u;
	_CRT_ALLOC_HOOK Previous = nullptr;
	bool bSawFree = false;
	bool bPoisonedBeforeTheCrtFree = false;
};


SPoisonProbe GPoisonProbe;

int __cdecl PoisonProbeHook (
	int AllocType,
	void* UserData,
	size_t Size,
	int BlockType,
	long Request,
	const unsigned char* File,
	int Line)
{
	SPoisonProbe& probe = GPoisonProbe;
	if (AllocType == _HOOK_FREE && UserData != nullptr && probe.bArmed.load() && GetCurrentThreadId() == probe.Thread)
	{
		// The CRT block of an aligned allocation starts a little below the aligned header, and the data follows that.
		const uintptr_t block = reinterpret_cast<uintptr_t>(UserData);
		const uintptr_t data = reinterpret_cast<uintptr_t>(probe.Data);
		if (block < data && data - block <= 512u)
		{
			probe.bSawFree = true;
			probe.bPoisonedBeforeTheCrtFree =
				std::all_of(probe.Data, probe.Data + probe.Size, [] (uint8 Byte) { return Byte == 0xDDu; });
		}
	}
	return probe.Previous != nullptr ? probe.Previous(AllocType, UserData, Size, BlockType, Request, File, Line) : TRUE;
}
}


// Debug: the heap fills a freed small block with 0xDD before the CRT gets it back. The debug CRT fills freed blocks with
// the same byte afterwards, so the check runs inside the CRT's allocation hook, which the CRT calls before its own fill:
// without the heap's poison the data still holds what the test wrote (0x5A) there. Afterwards a late reader sees 0xDD
// past the first 64 bytes (the CRT may keep its own free-list words at the start of a freed allocation).
TEST(AssetHeap, AFreedSmallBlockIsPoisonedBeforeTheCrtGetsItBackInDebug)
{
	constexpr uint32 Bytes = 2048u;
	CAssetHeap heap;
	SAssetHeapBlock block = heap.Allocate(Bytes, 16u, SAssetHeapTag { EAssetHeapClass::Test });
	ASSERT_TRUE(block.IsValid());
	std::memset(block.GetData(), 0x5A, Bytes);
	const volatile uint8* const bytes = static_cast<const uint8*>(block.GetData());

	SPoisonProbe& probe = GPoisonProbe;
	probe.Thread = GetCurrentThreadId();
	probe.Data = static_cast<const uint8*>(block.GetData());
	probe.Size = Bytes;
	probe.bSawFree = false;
	probe.bPoisonedBeforeTheCrtFree = false;
	probe.Previous = _CrtSetAllocHook(&PoisonProbeHook);
	probe.bArmed.store(true);
	block.Reset();
	probe.bArmed.store(false);
	_CrtSetAllocHook(probe.Previous);
	// Read before any expectation: a failing one allocates its message, which may reuse the freed block.
	uint32 poisoned = 0u;
	for (uint32 i = 64u; i < Bytes; ++i)
	{
		poisoned += bytes[i] == 0xDDu ? 1u : 0u;
	}

	EXPECT_TRUE(probe.bSawFree) << "the CRT hook never saw the block's free";
	EXPECT_TRUE(probe.bPoisonedBeforeTheCrtFree) << "the heap did not fill the block with 0xDD before freeing it";
	EXPECT_EQ(poisoned, Bytes - 64u);
}

// Debug: reading a freed large block faults. GoogleTest would catch the access violation as a test failure inside the
// death test's child (which still exits non-zero, but through a path that depends on how far SEH unwinding runs
// destructors); with exception catching off for the read, the fault ends the child as an assert does.
TEST(AssetHeapDeathTest, ReadingAFreedLargeBlockFaultsInDebug)
{
	EXPECT_DEATH(
		{
			GTEST_FLAG_SET(catch_exceptions, false);
			CAssetHeap heap;
			SAssetHeapBlock block =
				heap.Allocate(CAssetHeap::LargeBlockBytes, 16u, SAssetHeapTag { EAssetHeapClass::Test });
			const volatile uint8* const bytes = static_cast<const uint8*>(block.GetData());
			block.Reset();
			const uint8 late = bytes[100];
			std::fprintf(stderr, "read %u from a freed block\n", static_cast<uint32>(late));
			std::fflush(stderr);
		},
		"");
}
#endif
