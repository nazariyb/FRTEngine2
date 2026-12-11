// The slot table and the exported slot functions (AssetManager-Design §8.2, §8.3, §8.7, §8.9; M6 decisions 2, 21, 50,
// 51; piece B6). Invariants: a slot is never freed while any of its three counts is held, and every slot whose counts
// all reach zero is pushed to the zero queue exactly once, however many threads release at once (TAssetPtr copies and
// drops from one or more on 16 threads; two counts dropped to zero by two threads at the same moment); each drop to zero
// is reported once, even when a releaser that saw it reaches its push only after the drain reported it; the drain
// reports what holds when it looks, not what held at the push, and never reports a slot for an entry its index's earlier
// occupant left; a stale HAsset (its slot freed and reused) resolves invalid and
// changes nothing; columns commit in 64 KiB steps as slots are first used, and a full table refuses the next slot; the
// id map answers as std::unordered_map does over a million random operations; ids are found by state (FindResident:
// Ready or Cached, FindLoaded: Failed too); cooked slots are their record index and recycle in place; the cold columns
// keep what the loader stores until the slot is freed; G4-2's dependency-gone bit (M9b decision 13) is clear for a new
// occupant, set and read beside the state without changing it, kept by the same state set again and cleared by any other
// state and by FreeSlot (a cooked slot recycled in place included), and a stale handle neither sets nor reads it; the
// state and the bit read together come from one load, so a reader on another thread never pairs them torn; a first
// requester's file name is a copy that survives the unload of the module it came from; raising a count from zero and looking an id up off the main thread assert; a typed handle
// of an unrelated type (or a table view of another row type) is a death test in Debug and, elsewhere, an empty handle
// with exactly one LOAD001 line per slot occupant; a read of an Unbound slot asserts in Debug and is null elsewhere; and
// after ShutDown every exported function is a no-op, while StartUp may run again. Seeds are fixed and printed.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <filesystem>
#include <latch>
#include <random>
#include <semaphore>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Assets/BenchmarkBudget.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Log/LogCapture.h"
#include "Platform/ModuleImage.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"
#include "Reflect/TypeRegistry.h"
#include "TestModule/TestModule.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;


namespace slottest
{
struct SItem
{
	int32 Price = 10;
};

struct SWeapon : SItem
{
	int32 Damage = 3;
};

struct SOther
{
	int32 Charges = 1;
};

struct SRowA
{
	int32 A = 0;
};

struct SRowB
{
	int32 B = 0;
};
}

FRT_DECLARE_TYPE(slottest::SItem, "SlotTest.Item");
FRT_DECLARE_TYPE(slottest::SWeapon, "SlotTest.Weapon");
FRT_DECLARE_TYPE(slottest::SOther, "SlotTest.Other");
FRT_DECLARE_TYPE(slottest::SRowA, "SlotTest.RowA");
FRT_DECLARE_TYPE(slottest::SRowB, "SlotTest.RowB");

FRT_REFLECT_STRUCT(slottest::SItem, meta::DataAsset)
	FRT_FIELD(Price)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(slottest::SWeapon, meta::DataAsset, meta::Base<slottest::SItem>())
	FRT_FIELD(Damage)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(slottest::SOther, meta::DataAsset)
	FRT_FIELD(Charges)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(slottest::SRowA, meta::TableRow)
	FRT_FIELD(A)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(slottest::SRowB, meta::TableRow)
	FRT_FIELD(B)
FRT_REFLECT_END()

namespace
{
using slottest::SItem;
using slottest::SOther;
using slottest::SRowA;
using slottest::SRowB;
using slottest::SWeapon;

constexpr uint32 TestCapacity = 1u << 18u;

SAssetId64 TestId (uint32 N)
{
	return SAssetId64 { 0x5107000000000000ull + N };
}

// A started table of its own, current for the test, shut down and released at the end; and the test types.
class CSlotTableFixture
{
public:
	explicit CSlotTableFixture (uint32 Capacity = TestCapacity)
		: Table(Capacity)
	{
		Table.StartUp();
		Item = test::CScopedTestTypes::Find<SItem>();
		Weapon = test::CScopedTestTypes::Find<SWeapon>();
		Other = test::CScopedTestTypes::Find<SOther>();
		RowA = test::CScopedTestTypes::Find<SRowA>();
		RowB = test::CScopedTestTypes::Find<SRowB>();
	}

	~CSlotTableFixture ()
	{
		Table.ShutDown();
	}

	HAsset Create (uint32 N, reflect::TypeId Type, const void* Payload = &Placeholder, reflect::TypeId Row = reflect::InvalidTypeId)
	{
		SSlotInit init;
		init.Id64 = TestId(N);
		init.Type = Type;
		init.RowType = Row;
		init.AssetType = EAssetTypeIndex::DataAsset;
		init.Payload = Payload;
		init.DebugName = "/Project/Data/Slot";
		return Table.CreateSlot(init);
	}

	test::CScopedTestTypes Types { test::TypeDescOf<SItem>(), test::TypeDescOf<SWeapon>(), test::TypeDescOf<SOther>(),
		test::TypeDescOf<SRowA>(), test::TypeDescOf<SRowB>() };
	CSlotTable Table;
	reflect::TypeId Item = reflect::InvalidTypeId;
	reflect::TypeId Weapon = reflect::InvalidTypeId;
	reflect::TypeId Other = reflect::InvalidTypeId;
	reflect::TypeId RowA = reflect::InvalidTypeId;
	reflect::TypeId RowB = reflect::InvalidTypeId;

	static inline const SItem Placeholder {};
};

uint32 CountLines (const test::CLogCapture& Capture, FStringView Needle)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Text.Contains(Needle) ? 1u : 0u;
	}
	return count;
}
}


// 16 threads each hold some of every slot's counts - TAssetPtr<SItem> handles made on the main thread, private refs and
// load pins - and for FixtureSize(4000) random operations copy and drop handles and add and release counts from one or
// more, then release everything in a random order. The main thread drains the zero queue all the while and frees each
// slot it is given. No thread ever finds a slot it holds freed, every slot is reported once, the queue saw exactly one
// push per slot, and the table ends empty. FixtureSize(2048) slots, seed printed.
TEST(SlotTable, SixteenThreadsCopyingAndDroppingRefsNeverFreeAHeldSlotAndPushEachZeroExactlyOnce)
{
	constexpr uint32 ThreadCount = 16u;
	constexpr uint64 Seed = 0x5107B6ull;
	const uint32 slotCount = assets::bench::FixtureSize(2048u);
	const uint32 operations = assets::bench::FixtureSize(4000u);
	SCOPED_TRACE(testing::Message() << "seed " << Seed);

	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;

	struct SHolding
	{
		HAsset Slot;
		ESlotCount Count = ESlotCount::Public;
		TAssetPtr<SItem> Pointer;   // Public only
	};
	std::vector<std::vector<SHolding>> holdings(ThreadCount);
	std::vector<HAsset> slots;
	for (uint32 s = 0u; s < slotCount; ++s)
	{
		const HAsset slot = fixture.Create(s, fixture.Item);
		ASSERT_TRUE(slot.IsValid());
		slots.push_back(slot);
		for (uint32 t = 0u; t < ThreadCount; ++t)
		{
			if (t == s % ThreadCount || (s * 13u + t) % 3u == 0u)
			{
				TAssetPtr<SItem> pointer = TAssetPtr<SItem>::FromSlot(slot);
				ASSERT_TRUE(pointer.IsValid());
				holdings[t].push_back(SHolding { slot, ESlotCount::Public, std::move(pointer) });
			}
			if ((s * 7u + t) % 5u == 0u)
			{
				table.AddRef(slot, ESlotCount::Private);
				holdings[t].push_back(SHolding { slot, ESlotCount::Private, {} });
			}
			if ((s * 11u + t) % 7u == 0u)
			{
				table.AddRef(slot, ESlotCount::InFlight);
				holdings[t].push_back(SHolding { slot, ESlotCount::InFlight, {} });
			}
		}
	}
	const uint64 pushesBefore = table.GetZeroQueuePushCount();

	std::atomic<uint32> heldButFreed { 0u };
	std::atomic<uint32> running { ThreadCount };
	std::latch start(ThreadCount + 1u);
	const auto run = [&] (uint32 Thread)
	{
		std::mt19937_64 random(Seed * 31u + Thread);
		std::vector<SHolding>& mine = holdings[Thread];
		std::vector<TAssetPtr<SItem>> copies;
		std::vector<SHolding> extraCounts;
		start.arrive_and_wait();
		for (uint32 op = 0u; op < operations && !mine.empty(); ++op)
		{
			const SHolding& held = mine[static_cast<size_t>(random() % mine.size())];
			heldButFreed.fetch_add(table.IsLive(held.Slot) ? 0u : 1u);
			switch (random() % 4u)
			{
			case 0u:
				if (held.Count == ESlotCount::Public)
				{
					copies.push_back(held.Pointer);   // from one or more: any thread
				}
				else
				{
					table.AddRef(held.Slot, held.Count);
					extraCounts.push_back(SHolding { held.Slot, held.Count, {} });
				}
				break;
			case 1u:
				if (!copies.empty())
				{
					const size_t index = static_cast<size_t>(random() % copies.size());
					std::swap(copies[index], copies.back());
					copies.pop_back();
				}
				break;
			case 2u:
				if (!extraCounts.empty())
				{
					const SHolding extra = extraCounts.back();
					extraCounts.pop_back();
					table.ReleaseRef(extra.Slot, extra.Count);
				}
				break;
			default:
				if (held.Pointer.IsValid())
				{
					const TAssetPtr<SItem> copy = held.Pointer;
					heldButFreed.fetch_add(copy.Get() == &CSlotTableFixture::Placeholder ? 0u : 1u);
				}
				break;
			}
		}
		// Everything back, in a random order: the last release of each slot happens on whichever thread comes last.
		copies.clear();
		for (const SHolding& extra : extraCounts)
		{
			table.ReleaseRef(extra.Slot, extra.Count);
		}
		std::shuffle(mine.begin(), mine.end(), random);
		for (SHolding& held : mine)
		{
			heldButFreed.fetch_add(table.IsLive(held.Slot) ? 0u : 1u);
			if (held.Count == ESlotCount::Public)
			{
				held.Pointer.Reset();
			}
			else
			{
				table.ReleaseRef(held.Slot, held.Count);
			}
		}
		running.fetch_sub(1u);
	};

	std::vector<std::thread> threads;
	for (uint32 t = 0u; t < ThreadCount; ++t)
	{
		threads.emplace_back(run, t);
	}
	std::vector<uint32> reports(slotCount, 0u);
	uint32 nonZeroAtVisit = 0u;
	const auto visit = [&] (HAsset Slot)
	{
		++reports[Slot.Index];
		for (uint32 k = 0u; k < SlotCountKinds; ++k)
		{
			nonZeroAtVisit += table.GetCount(Slot, static_cast<ESlotCount>(k)) != 0u ? 1u : 0u;
		}
		table.FreeSlot(Slot);
	};
	start.arrive_and_wait();
	while (running.load() != 0u)
	{
		table.DrainZeroQueue(visit);
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	table.DrainZeroQueue(visit);

	EXPECT_EQ(heldButFreed.load(), 0u) << "a slot was freed while a thread held one of its counts";
	EXPECT_EQ(nonZeroAtVisit, 0u);
	uint32 wrong = 0u;
	for (uint32 s = 0u; s < slotCount; ++s)
	{
		wrong += reports[s] == 1u ? 0u : 1u;
	}
	EXPECT_EQ(wrong, 0u) << "slots not reported exactly once";
	EXPECT_EQ(table.GetZeroQueuePushCount() - pushesBefore, slotCount) << "one push per slot";
	EXPECT_EQ(table.GetLiveCount(), 0u);
	for (const HAsset slot : slots)
	{
		EXPECT_FALSE(table.IsLive(slot));
	}
}

// The store-buffering case on its own: one thread drops the last public ref while another drops the last load pin, at
// the same moment, FixtureSize(5000) times. Each time at least one of them sees the other's zero (the seq_cst
// decrement-then-load), and the Armed -> Queued exchange lets only one push: exactly one push and one report per slot.
TEST(SlotTable, TwoThreadsDroppingTwoCountsToZeroAtOncePushTheSlotExactlyOnce)
{
	const uint32 rounds = assets::bench::FixtureSize(5000u);
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	HAsset slot;
	std::barrier sync(3);
	std::atomic<bool> stop { false };
	const auto releaser = [&] (ESlotCount Count)
	{
		for (;;)
		{
			sync.arrive_and_wait();
			if (stop.load())
			{
				return;
			}
			table.ReleaseRef(slot, Count);
			sync.arrive_and_wait();
		}
	};
	std::thread a(releaser, ESlotCount::Public);
	std::thread b(releaser, ESlotCount::InFlight);
	uint32 wrongReports = 0u;
	uint32 wrongPushes = 0u;
	for (uint32 round = 0u; round < rounds; ++round)
	{
		slot = fixture.Create(1u, fixture.Item);
		table.AddRef(slot, ESlotCount::Public);
		table.AddRef(slot, ESlotCount::InFlight);
		const uint64 pushes = table.GetZeroQueuePushCount();
		sync.arrive_and_wait();   // both release
		sync.arrive_and_wait();   // both done
		uint32 reported = 0u;
		table.DrainZeroQueue([&] (HAsset Zero)
		{
			reported += Zero == slot ? 1u : 100u;
			table.FreeSlot(Zero);
		});
		wrongReports += reported == 1u ? 0u : 1u;
		wrongPushes += table.GetZeroQueuePushCount() - pushes == 1u ? 0u : 1u;
	}
	stop.store(true);
	sync.arrive_and_wait();
	a.join();
	b.join();
	EXPECT_EQ(wrongReports, 0u) << "of " << rounds << " rounds";
	EXPECT_EQ(wrongPushes, 0u) << "of " << rounds << " rounds";
}

// The window between a releaser's look at the counts and its push, held open with the release hook: the slot is already
// queued for an earlier drop (raised again before the drain looked); a thread drops its last count, sees all three at
// zero and is held before its push while the main thread drains and reports that zero, keeping the slot allocated (as a
// soft-cached asset stays). Let go, the releaser must find the zero reported: no second push, and no second report
// however often the main thread drains; the slot's next drop is reported again. The waits are bounded (10 s each), so a
// releaser that never reaches the hook fails the test instead of hanging it.
TEST(SlotTable, AReleaserThatReachesItsPushAfterTheDrainReportedItsZeroPushesNothing)
{
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	const HAsset slot = fixture.Create(1u, fixture.Item);
	table.AddRef(slot, ESlotCount::Public);
	table.ReleaseRef(slot, ESlotCount::Public);    // pushed
	table.AddRef(slot, ESlotCount::InFlight);       // raised again before the drain looked
	const uint64 pushes = table.GetZeroQueuePushCount();

	struct SGate
	{
		std::binary_semaphore Held { 0 };
		std::binary_semaphore Drained { 0 };
		std::atomic<uint32> Calls { 0u };
		std::atomic<bool> bDrainedInTime { false };
	} gate;
	table.SetZeroReleaseHookForTest([] (void* Context, HAsset)
	{
		SGate& held = *static_cast<SGate*>(Context);
		held.Calls.fetch_add(1u);
		held.Held.release();
		held.bDrainedInTime.store(held.Drained.try_acquire_for(std::chrono::seconds(10)));
	}, &gate);
	std::thread releaser([&table, slot] () { table.ReleaseRef(slot, ESlotCount::InFlight); });
	const bool bHeld = gate.Held.try_acquire_for(std::chrono::seconds(10));
	uint32 reports = 0u;
	const auto count = [&] (HAsset Zero) { reports += Zero == slot ? 1u : 100u; };
	const uint32 reportedWhileHeld = table.DrainZeroQueue(count);   // the earlier entry, and the counts all zero now
	gate.Drained.release();
	releaser.join();
	table.SetZeroReleaseHookForTest(nullptr, nullptr);
	table.DrainZeroQueue(count);
	table.DrainZeroQueue(count);

	EXPECT_TRUE(bHeld) << "the releaser never saw the zero";
	EXPECT_EQ(gate.Calls.load(), 1u);
	EXPECT_TRUE(gate.bDrainedInTime.load());
	EXPECT_EQ(reportedWhileHeld, 1u);
	EXPECT_EQ(reports, 1u) << "one drop to zero, one report";
	EXPECT_EQ(table.GetZeroQueuePushCount(), pushes) << "its zero was queued already, then reported: nothing to push";
	EXPECT_TRUE(table.IsLive(slot));

	table.AddRef(slot, ESlotCount::Public);
	table.ReleaseRef(slot, ESlotCount::Public);
	EXPECT_EQ(table.GetZeroQueuePushCount(), pushes + 1u);
	EXPECT_EQ(table.DrainZeroQueue(count), 1u) << "the next drop is reported";
	EXPECT_EQ(reports, 2u);
}

// The drain reports what holds when it looks: a slot raised again before the drain is not reported, and its second drop
// to zero pushes nothing more (its entry is still queued) but is reported then; a slot freed while queued is skipped;
// an entry a freed slot left reports nothing for the index's next occupant, whose counts were never raised, and once
// that occupant is raised and dropped it is its own drop that is reported.
TEST(SlotTable, TheDrainReportsOnlySlotsThatAreAllocatedAndAtZeroWhenItLooks)
{
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	std::vector<HAsset> reported;
	const auto collect = [&] (HAsset Slot) { reported.push_back(Slot); };

	const HAsset raised = fixture.Create(1u, fixture.Item);
	const uint64 pushes = table.GetZeroQueuePushCount();
	table.AddRef(raised, ESlotCount::Public);
	EXPECT_EQ(table.ReleaseRef(raised, ESlotCount::Public), 0u);
	EXPECT_EQ(table.GetZeroQueuePushCount(), pushes + 1u);
	table.AddRef(raised, ESlotCount::Private);   // raised again on the main thread before the drain
	EXPECT_EQ(table.DrainZeroQueue(collect), 0u);
	EXPECT_TRUE(reported.empty());

	table.AddRef(raised, ESlotCount::Public);
	table.ReleaseRef(raised, ESlotCount::Public);
	table.ReleaseRef(raised, ESlotCount::Private);
	EXPECT_EQ(table.GetZeroQueuePushCount(), pushes + 2u) << "the first entry was drained, so this zero pushes again";
	table.AddRef(raised, ESlotCount::InFlight);
	table.ReleaseRef(raised, ESlotCount::InFlight);
	EXPECT_EQ(table.GetZeroQueuePushCount(), pushes + 2u) << "still queued: no second push";
	EXPECT_EQ(table.DrainZeroQueue(collect), 1u);
	ASSERT_EQ(reported.size(), 1u);
	EXPECT_EQ(reported[0], raised);

	const HAsset freed = fixture.Create(2u, fixture.Item);
	table.AddRef(freed, ESlotCount::Public);
	table.ReleaseRef(freed, ESlotCount::Public);
	table.FreeSlot(freed);
	reported.clear();
	EXPECT_EQ(table.DrainZeroQueue(collect), 0u) << "a freed slot is skipped";

	const HAsset reusedBefore = fixture.Create(3u, fixture.Item);
	table.AddRef(reusedBefore, ESlotCount::Public);
	table.ReleaseRef(reusedBefore, ESlotCount::Public);
	table.FreeSlot(reusedBefore);
	const HAsset occupant = fixture.Create(4u, fixture.Item);
	ASSERT_EQ(occupant.Index, reusedBefore.Index);
	table.AddRef(occupant, ESlotCount::Public);
	EXPECT_EQ(table.DrainZeroQueue(collect), 0u) << "the next occupant is held";
	table.ReleaseRef(occupant, ESlotCount::Public);
	EXPECT_EQ(table.DrainZeroQueue(collect), 1u) << "its own zero is pushed and reported: the old entry was cleared";
	EXPECT_EQ(reported.back(), occupant);

	const HAsset leftBehind = fixture.Create(5u, fixture.Item);
	table.AddRef(leftBehind, ESlotCount::InFlight);
	table.ReleaseRef(leftBehind, ESlotCount::InFlight);
	table.FreeSlot(leftBehind);
	const HAsset fresh = fixture.Create(6u, fixture.Item);
	ASSERT_EQ(fresh.Index, leftBehind.Index);
	const uint64 pushesBeforeFresh = table.GetZeroQueuePushCount();
	reported.clear();
	EXPECT_EQ(table.DrainZeroQueue(collect), 0u) << "a slot whose counts were never raised dropped to no zero";
	table.AddRef(fresh, ESlotCount::Private);
	table.ReleaseRef(fresh, ESlotCount::Private);
	EXPECT_EQ(table.GetZeroQueuePushCount(), pushesBeforeFresh + 1u) << "the old entry was retired: its own drop pushes";
	EXPECT_EQ(table.DrainZeroQueue(collect), 1u);
	ASSERT_EQ(reported.size(), 1u);
	EXPECT_EQ(reported[0], fresh);
	EXPECT_EQ(table.DrainZeroQueue(collect), 0u) << "a slot left allocated at zero is not reported again";
}

// A stale handle - its slot freed and the index handed to a new occupant (most recently freed first) - resolves invalid
// and reads and changes nothing: no payload, state, id or version, and its ref calls leave the occupant's counts alone.
TEST(SlotTable, AStaleHandleAfterAFreeAndAReuseResolvesInvalid)
{
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	const HAsset first = fixture.Create(1u, fixture.Item);
	table.SetState(first, EAssetState::Ready);
	table.BumpContentVersion(first);
	EXPECT_EQ(assets::detail::Resolve(first), first);
	table.FreeSlot(first);
	const SItem occupantPayload {};
	const HAsset second = fixture.Create(2u, fixture.Item, &occupantPayload);
	table.SetState(second, EAssetState::Ready);

	EXPECT_EQ(second.Index, first.Index) << "the most recently freed index is reused first";
	EXPECT_NE(second.Generation, first.Generation);
	EXPECT_FALSE(table.IsLive(first));
	EXPECT_FALSE(assets::detail::Resolve(first).IsValid());
	EXPECT_EQ(assets::detail::Resolve(second), second);
	EXPECT_FALSE(TAssetHandle<SItem> { first }.Resolve().IsValid());
	EXPECT_EQ(assets::detail::GetPayload(first), nullptr);
	EXPECT_EQ(assets::detail::GetPayload(second), &occupantPayload);
	EXPECT_FALSE(assets::detail::IsReady(first));
	EXPECT_EQ(assets::detail::GetState(first), EAssetState::Registered);
	EXPECT_EQ(assets::detail::GetContentVersion(first), 0u);
	EXPECT_FALSE(assets::detail::GetSlotId(first).IsValid());
	EXPECT_EQ(assets::detail::GetSlotId(second), TestId(2u));
	EXPECT_FALSE(assets::detail::MakeTypedRef(first, fixture.Item).IsValid());

	assets::detail::AddPublicRef(first);
	EXPECT_EQ(table.GetCount(second, ESlotCount::Public), 0u) << "a stale add reaches nothing";
	assets::detail::AddPublicRef(second);
	assets::detail::ReleasePublicRef(first);
	EXPECT_EQ(table.GetCount(second, ESlotCount::Public), 1u) << "a stale release reaches nothing";
	assets::detail::ReleasePublicRef(second);
	EXPECT_FALSE(table.Find(TestId(1u)).IsValid()) << "the freed slot's id is unmapped";
	EXPECT_EQ(table.Find(TestId(2u)), second);
}

// Each column commits in 64 KiB steps as the high-water mark rises: the committed total is always a whole number of
// steps, grows many times over 70000 slots (the widest column steps every few hundred slots), every column of a slot
// past the narrowest columns' first step is writable, and no column runs more than a step ahead. A full table refuses
// the next slot.
TEST(SlotTable, ColumnsCommitIn64KiBStepsAsSlotsAreFirstUsedAndAFullTableRefusesTheNext)
{
	constexpr uint32 Capacity = 100000u;
	constexpr uint32 Used = 70000u;
	CSlotTableFixture fixture(Capacity);
	CSlotTable& table = fixture.Table;
	EXPECT_EQ(table.GetCommittedBytes(), 0u) << "a new table commits nothing";
	EXPECT_GE(table.GetReservedBytes(), static_cast<uint64>(Capacity) * 60u);

	uint32 growths = 0u;
	uint32 wholeSteps = 0u;
	uint64 committed = 0u;
	HAsset last;
	for (uint32 i = 0u; i < Used; ++i)
	{
		last = fixture.Create(i, fixture.Item);
		ASSERT_TRUE(last.IsValid()) << i;
		const uint64 now = table.GetCommittedBytes();
		if (now != committed)
		{
			++growths;
			wholeSteps += now % CSlotTable::CommitStepBytes == 0u ? 1u : 0u;
			committed = now;
		}
	}
	EXPECT_GT(growths, 50u);
	EXPECT_EQ(wholeSteps, growths);
	EXPECT_GE(table.GetCommittedSlots(), Used);
	EXPECT_LT(table.GetCommittedSlots(), Used + 65536u) << "no column more than one step ahead";
	EXPECT_LT(table.GetCommittedBytes(), table.GetReservedBytes());

	// Every column of the last slot (index 69999: past the first 64 KiB of the one-byte columns) is writable.
	const HAsset imports[] = { last };
	table.SetState(last, EAssetState::Ready);
	table.SetPayload(last, &CSlotTableFixture::Placeholder);
	table.BumpContentVersion(last);
	table.BumpLoadEpoch(last);
	table.AddRef(last, ESlotCount::Public);
	table.AddRef(last, ESlotCount::Private);
	table.AddRef(last, ESlotCount::InFlight);
	table.SetImports(last, imports);
	table.SetLastUsedFrame(last, 7u);
	table.SetResidentBytes(last, 0u, 99u);
	EXPECT_EQ(table.GetState(last), EAssetState::Ready);
	EXPECT_EQ(table.GetCount(last, ESlotCount::InFlight), 1u);
	EXPECT_EQ(table.GetLastUsedFrame(last), 7u);
	table.ReleaseRef(last, ESlotCount::Public);
	table.ReleaseRef(last, ESlotCount::Private);
	table.ReleaseRef(last, ESlotCount::InFlight);
	table.DrainZeroQueue([] (HAsset) {});

	for (uint32 i = Used; i < Capacity; ++i)
	{
		ASSERT_TRUE(fixture.Create(i, fixture.Item).IsValid()) << i;
	}
	EXPECT_EQ(table.GetLiveCount(), Capacity);
	EXPECT_FALSE(fixture.Create(Capacity, fixture.Item).IsValid()) << "a full table refuses the next slot";
}

// The open-addressing id map against std::unordered_map: FixtureSize(1000000) random inserts, erases and finds over a
// key pool small enough to reinsert erased keys through tombstones; every answer and the final contents agree, and
// live entries plus tombstones never pass three quarters of the capacity. Seed printed.
TEST(SlotIdMap, AnswersAsStdUnorderedMapDoesOverAMillionRandomOperations)
{
	constexpr uint64 Seed = 0x1D3A9ull;
	SCOPED_TRACE(testing::Message() << "seed " << Seed);
	const uint32 operations = assets::bench::FixtureSize(1000000u);
	std::mt19937_64 random(Seed);
	std::vector<uint64> keys(40000u);
	for (uint64& key : keys)
	{
		do
		{
			key = random();
		}
		while (key == 0u);
	}
	CSlotIdMap map;
	std::unordered_map<uint64, uint32> reference;
	uint32 mismatches = 0u;
	uint32 overfull = 0u;
	for (uint32 op = 0u; op < operations; ++op)
	{
		const uint64 key = keys[static_cast<size_t>(random() % keys.size())];
		const uint32 choice = static_cast<uint32>(random() % 100u);
		if (choice < 45u)
		{
			const uint32 value = static_cast<uint32>(random() % 0xFFFFFF00u);
			const bool bInserted = map.Insert(SAssetId64 { key }, value);
			const bool bReference = reference.emplace(key, value).second;
			mismatches += bInserted == bReference ? 0u : 1u;
		}
		else if (choice < 75u)
		{
			mismatches += map.Erase(SAssetId64 { key }) == (reference.erase(key) == 1u) ? 0u : 1u;
		}
		else
		{
			const auto found = reference.find(key);
			mismatches += map.Find(SAssetId64 { key }) == (found != reference.end() ? found->second : CSlotIdMap::NotFound) ? 0u : 1u;
		}
		overfull += static_cast<uint64>(map.GetCount() + map.GetTombstoneCount()) * 4u > static_cast<uint64>(map.GetCapacity()) * 3u ? 1u : 0u;
		if (mismatches != 0u)
		{
			FAIL() << "first mismatch at operation " << op;
		}
	}
	EXPECT_EQ(overfull, 0u);
	EXPECT_EQ(map.GetCount(), reference.size());
	uint32 visited = 0u;
	map.ForEach([&] (SAssetId64 Id, uint32 Value)
	{
		++visited;
		const auto found = reference.find(Id.Value);
		mismatches += found != reference.end() && found->second == Value ? 0u : 1u;
	});
	EXPECT_EQ(visited, reference.size());
	EXPECT_EQ(mismatches, 0u);
	EXPECT_EQ(map.Find(SAssetId64 {}), CSlotIdMap::NotFound) << "the null id is never present";
}

// FindResident answers Ready and Cached slots, FindLoaded Failed ones too, neither a slot still loading or a freed one.
TEST(SlotTable, FindResidentAndFindLoadedAnswerByState)
{
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	const HAsset slot = fixture.Create(1u, fixture.Item);
	const struct
	{
		EAssetState State;
		bool bResident;
		bool bLoaded;
	} cases[] = {
		{ EAssetState::Registered, false, false }, { EAssetState::Queued, false, false }, { EAssetState::Reading, false, false },
		{ EAssetState::Finalizing, false, false }, { EAssetState::Ready, true, true }, { EAssetState::Cached, true, true },
		{ EAssetState::Failed, false, true }, { EAssetState::Unbound, false, false },
	};
	for (const auto& entry : cases)
	{
		table.SetState(slot, entry.State);
		EXPECT_EQ(assets::detail::FindResident(TestId(1u)).IsValid(), entry.bResident) << static_cast<uint32>(entry.State);
		EXPECT_EQ(assets::detail::FindLoaded(TestId(1u)).IsValid(), entry.bLoaded) << static_cast<uint32>(entry.State);
		EXPECT_EQ(assets::detail::IsReady(slot), entry.bResident) << static_cast<uint32>(entry.State);
		EXPECT_EQ(assets::detail::HasFailed(slot), entry.State == EAssetState::Failed);
	}
	table.SetState(slot, EAssetState::Ready);
	EXPECT_EQ(assets::detail::FindLoaded(TestId(1u)), slot);
	EXPECT_FALSE(assets::detail::FindResident(TestId(2u)).IsValid()) << "an id with no slot";
	EXPECT_FALSE(assets::detail::FindResident(SAssetId64 {}).IsValid());
	table.FreeSlot(slot);
	EXPECT_FALSE(assets::detail::FindLoaded(TestId(1u)).IsValid());
}

// Cooked mode: every record's slot exists at mount with index = record index and its id mapped; transient slots come
// from above; freeing a cooked slot recycles it in place (same index, new generation, id still mapped, payload kept),
// while a transient one goes back to the free list.
TEST(SlotTable, CookedSlotsAreTheirRecordIndexAndRecycleInPlace)
{
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	ASSERT_TRUE(table.MountCooked(5u, [&] (uint32 Index, SSlotInit& Out)
	{
		Out.Id64 = TestId(100u + Index);
		Out.Type = fixture.Item;
		Out.AssetType = EAssetTypeIndex::DataAsset;
		Out.Payload = &CSlotTableFixture::Placeholder;
	}));
	EXPECT_EQ(table.GetCookedCount(), 5u);
	EXPECT_EQ(table.GetLiveCount(), 5u);
	for (uint32 i = 0u; i < 5u; ++i)
	{
		EXPECT_EQ(table.Find(TestId(100u + i)).Index, i);
	}
	EXPECT_FALSE(table.MountCooked(1u, [] (uint32, SSlotInit&) {})) << "only right after StartUp";
	const HAsset transient = fixture.Create(1u, fixture.Item);
	EXPECT_EQ(transient.Index, 5u) << "transient slots above the cooked range";

	const HAsset cooked = table.Find(TestId(102u));
	table.FreeSlot(cooked);
	const HAsset recycled = table.Find(TestId(102u));
	EXPECT_EQ(recycled.Index, 2u);
	EXPECT_NE(recycled.Generation, cooked.Generation);
	EXPECT_FALSE(table.IsLive(cooked));
	EXPECT_TRUE(table.IsLive(recycled));
	EXPECT_EQ(table.GetPayload(recycled), &CSlotTableFixture::Placeholder);
	EXPECT_EQ(table.GetType(recycled), fixture.Item);
	EXPECT_EQ(table.GetLiveCount(), 6u);

	table.FreeSlot(transient);
	const HAsset again = fixture.Create(2u, fixture.Item);
	EXPECT_EQ(again.Index, 5u) << "not a cooked index";
	EXPECT_NE(again.Generation, transient.Generation);
}

// The cold columns keep what the loader stores - imports, set membership, the code-type closure, error text, debug name
// (dev builds), last-used frame, resident bytes - and freeing the slot drops all of it.
TEST(SlotTable, ColdColumnsKeepWhatTheLoaderStoresUntilTheSlotIsFreed)
{
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	const HAsset slot = fixture.Create(1u, fixture.Weapon);
	const HAsset dependency = fixture.Create(2u, fixture.Item);
	const HAsset imports[] = { dependency, dependency };
	const reflect::TypeId closure[] = { fixture.Weapon, fixture.Item };
	table.SetImports(slot, imports);
	table.SetCodeTypeClosure(slot, closure);
	EXPECT_TRUE(table.AddSet(slot, 7u));
	EXPECT_TRUE(table.AddSet(slot, 9u));
	EXPECT_FALSE(table.AddSet(slot, 7u)) << "each set once";
	EXPECT_TRUE(table.RemoveSet(slot, 7u));
	EXPECT_FALSE(table.RemoveSet(slot, 8u));
	table.SetErrorText(slot, "decode failed: a truncated header longer than the inline buffer");
	table.SetLastUsedFrame(slot, 1234u);
	table.SetResidentBytes(slot, 2u, 4096u);

	ASSERT_EQ(table.GetImports(slot).size(), 2u);
	EXPECT_EQ(table.GetImports(slot)[1], dependency);
	ASSERT_EQ(table.GetCodeTypeClosure(slot).size(), 2u);
	EXPECT_EQ(table.GetCodeTypeClosure(slot)[0], fixture.Weapon);
	ASSERT_EQ(table.GetSets(slot).size(), 1u);
	EXPECT_EQ(table.GetSets(slot)[0], 9u);
	EXPECT_EQ(table.GetErrorText(slot), "decode failed: a truncated header longer than the inline buffer");
	EXPECT_EQ(table.GetLastUsedFrame(slot), 1234u);
	EXPECT_EQ(table.GetResidentBytes(slot, 2u), 4096u);
	EXPECT_EQ(table.GetResidentBytes(slot, SlotPoolCount), 0u);
#if FRT_WITH_DEV_TOOLS
	EXPECT_EQ(table.GetDebugName(slot), "/Project/Data/Slot");
#else
	EXPECT_TRUE(table.GetDebugName(slot).IsEmpty()) << "debug names are dev-only";
#endif
	EXPECT_EQ(table.GetAssetType(slot), EAssetTypeIndex::DataAsset);

	table.FreeSlot(slot);
	const HAsset next = fixture.Create(3u, fixture.Item);
	ASSERT_EQ(next.Index, slot.Index);
	EXPECT_TRUE(table.GetImports(next).empty());
	EXPECT_TRUE(table.GetCodeTypeClosure(next).empty());
	EXPECT_TRUE(table.GetSets(next).empty());
	EXPECT_TRUE(table.GetErrorText(next).IsEmpty());
	EXPECT_EQ(table.GetLastUsedFrame(next), 0u);
	EXPECT_EQ(table.GetResidentBytes(next, 2u), 0u);
	EXPECT_FALSE(table.GetFirstRequester(next).IsSet());
}

// G4-2's marker (M9b decision 13): one bit per slot beside its state. A new slot starts clear; the bit is set and read on
// the main thread and leaves the state as it was (until M9b's sub-piece L, nothing reads it: FindResident and IsReady
// answer by the state alone); the same state set again keeps it, another state clears it (a revival), and FreeSlot clears
// it, so the next occupant of the index starts clear - a cooked slot recycled in place under a new generation too. A stale
// handle sets nothing on the next occupant and reads false. Seen failing with SetState keeping the bit through a change of
// state, and with FreeSlot keeping it.
TEST(SlotTable, TheDependencyGoneBitIsClearedByAStateChangeAndByFreeSlotAndAStaleHandleIsANoOp)
{
	{
		CSlotTableFixture fixture;
		CSlotTable& table = fixture.Table;
		const HAsset owner = fixture.Create(1u, fixture.Item);
		EXPECT_FALSE(table.HasDependencyGone(owner)) << "a new slot starts clear";
		table.SetState(owner, EAssetState::Cached);
		table.SetDependencyGone(owner, true);
		EXPECT_TRUE(table.HasDependencyGone(owner));
		EXPECT_EQ(table.GetState(owner), EAssetState::Cached) << "the bit is not the state";
		EXPECT_EQ(assets::detail::GetState(owner), EAssetState::Cached);
		EXPECT_EQ(assets::detail::FindResident(TestId(1u)), owner) << "nothing reads the bit until M9b's sub-piece L reads it";
		table.SetState(owner, EAssetState::Cached);
		EXPECT_TRUE(table.HasDependencyGone(owner)) << "the same state again is no change of state";
		table.SetDependencyGone(owner, false);
		EXPECT_FALSE(table.HasDependencyGone(owner));
		table.SetDependencyGone(owner, true);
		table.SetState(owner, EAssetState::WaitingDeps);   // revived
		EXPECT_FALSE(table.HasDependencyGone(owner)) << "a change of state clears it";
		EXPECT_EQ(table.GetState(owner), EAssetState::WaitingDeps);

		table.SetState(owner, EAssetState::Cached);
		table.SetDependencyGone(owner, true);
		table.FreeSlot(owner);
		EXPECT_FALSE(table.HasDependencyGone(owner)) << "a stale handle reads false";
		const HAsset next = fixture.Create(2u, fixture.Item);
		ASSERT_EQ(next.Index, owner.Index);
		EXPECT_FALSE(table.HasDependencyGone(next)) << "FreeSlot cleared it: the next occupant starts clear";
		table.SetDependencyGone(owner, true);
		EXPECT_FALSE(table.HasDependencyGone(next)) << "a stale handle sets nothing";
		EXPECT_EQ(table.GetState(next), EAssetState::Registered);
	}
	{
		CSlotTableFixture fixture;
		CSlotTable& table = fixture.Table;
		ASSERT_TRUE(table.MountCooked(2u, [&] (uint32 Index, SSlotInit& Out)
		{
			Out.Id64 = TestId(200u + Index);
			Out.Type = fixture.Item;
			Out.AssetType = EAssetTypeIndex::DataAsset;
			Out.Payload = &CSlotTableFixture::Placeholder;
		}));
		const HAsset cooked = table.Find(TestId(201u));
		table.SetState(cooked, EAssetState::Cached);
		table.SetDependencyGone(cooked, true);
		ASSERT_TRUE(table.HasDependencyGone(cooked));
		EXPECT_FALSE(table.HasDependencyGone(table.Find(TestId(200u)))) << "one bit per slot";
		table.FreeSlot(cooked);
		const HAsset recycled = table.Find(TestId(201u));
		ASSERT_EQ(recycled.Index, cooked.Index);
		EXPECT_FALSE(table.HasDependencyGone(recycled)) << "recycled in place, clear";
	}
}

// The state and G4-2's bit read together (M9b decision 13): GetState (Slot, bOutDependencyGone) answers what GetState and
// HasDependencyGone answer, for every state with the bit clear and set, and Registered and false for a stale handle. It is
// one load: while the main thread takes a slot round Cached, Cached with the bit and WaitingDeps (a revival, which clears
// the bit), a reader on another thread never sees the bit beside WaitingDeps, a pair the slot never held. Two loads can
// pair them: the bit of the Cached byte before a revival with the WaitingDeps after it, or the other way round. The
// writer goes on until the reader has seen each of the three pairs the slot holds 1000 times. Seen failing with the bit
// answered false (for every state, and the reader never saw Cached with the bit), and with the accessor made of two loads:
// the bit first, torn pairs in 10 runs of 10; the state first, in 9 of 10.
TEST(SlotTable, TheStateAndTheDependencyGoneBitComeFromOneLoadSoAReaderOnAnotherThreadNeverPairsAStateWithABitItDidNotHold)
{
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	const HAsset owner = fixture.Create(1u, fixture.Item);
	for (uint32 value = 0u; value < AssetStateCount; ++value)
	{
		const EAssetState state = static_cast<EAssetState>(value);
		table.SetState(owner, state);
		bool bGone = true;
		EXPECT_EQ(table.GetState(owner, bGone), state);
		EXPECT_FALSE(bGone) << "state " << value;
		table.SetDependencyGone(owner, true);
		EXPECT_EQ(table.GetState(owner, bGone), state) << "the bit is not the state";
		EXPECT_TRUE(bGone) << "state " << value;
		EXPECT_EQ(table.GetState(owner), state);
		EXPECT_TRUE(table.HasDependencyGone(owner));
		table.SetDependencyGone(owner, false);
	}

	table.SetState(owner, EAssetState::WaitingDeps);
	std::atomic<bool> bStop { false };
	std::atomic<uint64> cachedClear { 0u };
	std::atomic<uint64> cachedGone { 0u };
	std::atomic<uint64> waitingClear { 0u };
	std::atomic<uint64> torn { 0u };
	std::thread reader([&] ()
	{
		while (!bStop.load(std::memory_order_acquire))
		{
			bool bGone = false;
			const EAssetState state = table.GetState(owner, bGone);
			if (state == EAssetState::Cached)
			{
				(bGone ? cachedGone : cachedClear).fetch_add(1u, std::memory_order_relaxed);
			}
			else if (state == EAssetState::WaitingDeps && !bGone)
			{
				waitingClear.fetch_add(1u, std::memory_order_relaxed);
			}
			else
			{
				torn.fetch_add(1u, std::memory_order_relaxed);
			}
		}
	});
	constexpr uint64 Seen = 1000u;
	constexpr uint64 MaxRounds = 200'000'000u;
	uint64 rounds = 0u;
	while (rounds < MaxRounds && (cachedClear.load(std::memory_order_relaxed) < Seen || cachedGone.load(std::memory_order_relaxed) < Seen
		|| waitingClear.load(std::memory_order_relaxed) < Seen))
	{
		table.SetState(owner, EAssetState::Cached);
		table.SetDependencyGone(owner, true);
		table.SetState(owner, EAssetState::WaitingDeps);
		++rounds;
	}
	bStop.store(true, std::memory_order_release);
	reader.join();
	EXPECT_EQ(torn.load(), 0u) << "a reader paired the bit with a state it was not set beside";
	EXPECT_GE(cachedClear.load(), Seen) << rounds << " rounds";
	EXPECT_GE(cachedGone.load(), Seen) << rounds << " rounds";
	EXPECT_GE(waitingClear.load(), Seen) << rounds << " rounds";

	table.FreeSlot(owner);
	bool bGone = true;
	EXPECT_EQ(table.GetState(owner, bGone), EAssetState::Registered) << "a stale handle";
	EXPECT_FALSE(bGone) << "a stale handle";
}

// The first requester is copied: a file name that lives in Core-TestModule.dll's constant data reads back the same
// after the DLL is unloaded, from memory outside the DLL's image, and only the first requester is kept.
TEST(SlotTable, AFirstRequesterRecordedFromATestDllSurvivesItsUnload)
{
	using namespace frt::test_module;
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	const HAsset slot = fixture.Create(1u, fixture.Item);

	const std::filesystem::path path = test::GetTestModulePath();
	ASSERT_FALSE(path.empty());
	HMODULE module = LoadLibraryW(path.c_str());
	ASSERT_NE(module, nullptr) << "cannot load " << FString::FromPath(path).CStr() << " (built with Core-Test)";
	const platform::SModuleImage image = platform::GetModuleImage(module);
	const auto getScopeName = reinterpret_cast<GetScopeNameFunction>(reinterpret_cast<void*>(GetProcAddress(module, GetScopeNameName)));
	ASSERT_NE(getScopeName, nullptr);
	FStringLiteral fileInModule;
	getScopeName(&fileInModule);
	ASSERT_TRUE(image.Contains(fileInModule.GetData()));
	EXPECT_TRUE(table.SetFirstRequester(slot, FStringView(fileInModule), 42u));
	EXPECT_FALSE(table.SetFirstRequester(slot, std::source_location::current())) << "only the first requester is kept";
	ASSERT_TRUE(FreeLibrary(module));
	ASSERT_EQ(GetModuleHandleW(path.c_str()), nullptr) << "Core-TestModule.dll is still loaded";

	const SSlotRequester requester = table.GetFirstRequester(slot);
	EXPECT_EQ(requester.File, "TestModule.UnloadedScope");
	EXPECT_EQ(requester.Line, 42u);
	EXPECT_FALSE(image.Contains(requester.File.GetData())) << "a copy, not a pointer into the unloaded image";
}

// Decision 51, the accepted side, in every configuration: a typed handle takes its own type and every type derived from
// it (one public ref each), a table view checks the row type exactly, and IsSlotOfType answers the same without a ref.
TEST(SlotTable, ATypedHandleTakesItsTypeAndDerivedTypesAndATableViewItsRowType)
{
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	const HAsset weapon = fixture.Create(1u, fixture.Weapon);
	{
		const TAssetPtr<SItem> asItem = TAssetPtr<SItem>::FromSlot(weapon);
		const TAssetPtr<SWeapon> asWeapon = TAssetPtr<SWeapon>::FromSlot(weapon);
		EXPECT_TRUE(asItem.IsValid());
		EXPECT_TRUE(asWeapon.IsValid());
		EXPECT_EQ(table.GetCount(weapon, ESlotCount::Public), 2u);
		EXPECT_EQ(asItem.GetId(), TestId(1u));
		EXPECT_EQ(asItem.GetHandle().Resolve(), asItem);
	}
	EXPECT_EQ(table.GetCount(weapon, ESlotCount::Public), 0u);
	EXPECT_TRUE(assets::detail::IsSlotOfType(weapon, fixture.Item));
	const HAsset table0 = fixture.Create(2u, fixture.Other, &CSlotTableFixture::Placeholder, fixture.RowA);
	const HAsset typed = assets::detail::MakeTypedRef(table0, fixture.Other, fixture.RowA);
	EXPECT_EQ(typed, table0);
	EXPECT_EQ(table.GetCount(table0, ESlotCount::Public), 1u);
	assets::detail::ReleasePublicRef(typed);
	EXPECT_EQ(table.GetCount(table0, ESlotCount::Public), 0u);
	EXPECT_EQ(assets::detail::FindRefTypeId("SlotTest.Weapon"), fixture.Weapon);
	EXPECT_EQ(assets::detail::FindRefTypeId("SlotTest.Nothing"), reflect::InvalidTypeId);
}

#if FRT_BUILD_DEBUG
// Decision 51 in Debug: a typed handle of an unrelated type, a base-typed slot read as a derived type and a table view of
// another row type each assert.
TEST(SlotTableDeathTest, ATypedHandleOfAnUnrelatedTypeAssertsInDebug)
{
	CSlotTableFixture fixture;
	const HAsset item = fixture.Create(1u, fixture.Item);
	const HAsset table0 = fixture.Create(2u, fixture.Other, &CSlotTableFixture::Placeholder, fixture.RowA);
	EXPECT_DEATH((void)TAssetPtr<SOther>::FromSlot(item), "ASSERT FAILED");
	EXPECT_DEATH((void)TAssetPtr<SWeapon>::FromSlot(item), "ASSERT FAILED");
	EXPECT_DEATH((void)assets::detail::MakeTypedRef(table0, fixture.Other, fixture.RowB), "ASSERT FAILED");
	EXPECT_DEATH((void)assets::detail::IsSlotOfType(item, fixture.Other), "ASSERT FAILED");
}

// Debug: a typed read of a slot that holds the Unbound sentinel (its type's module was released) asserts.
TEST(SlotTableDeathTest, AReadOfAnUnboundSlotAssertsInDebug)
{
	CSlotTableFixture fixture;
	const HAsset slot = fixture.Create(1u, fixture.Item, CSlotTable::GetUnboundSentinel());
	EXPECT_FALSE(assets::detail::IsBound(slot));
	EXPECT_DEATH((void)assets::detail::GetPayload(slot), "ASSERT FAILED");
}
#else
// Decision 51 outside Debug: the handle is empty and takes nothing, and LOAD001 is logged once per slot occupant - not
// again for a second handle or an IsSlotOfType of the same slot, again for another slot or the slot's next occupant.
TEST(SlotTable, ATypedHandleOfAnUnrelatedTypeIsEmptyWithOneLoad001LinePerSlot)
{
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	const HAsset item = fixture.Create(1u, fixture.Item);
	const HAsset table0 = fixture.Create(2u, fixture.Other, &CSlotTableFixture::Placeholder, fixture.RowA);
	test::CLogCapture capture;
	const TAssetPtr<SOther> first = TAssetPtr<SOther>::FromSlot(item);
	const TAssetPtr<SOther> second = TAssetPtr<SOther>::FromSlot(item);
	const TAssetPtr<SWeapon> derived = TAssetPtr<SWeapon>::FromSlot(item);
	EXPECT_FALSE(first.IsValid());
	EXPECT_FALSE(second.IsValid());
	EXPECT_FALSE(derived.IsValid()) << "a base-typed slot is no derived type";
	EXPECT_FALSE(assets::detail::IsSlotOfType(item, fixture.Other));
	EXPECT_EQ(table.GetCount(item, ESlotCount::Public), 0u);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	EXPECT_EQ(CountLines(capture, "SlotTest.Other"), 1u);
	EXPECT_EQ(CountLines(capture, "/Project/Data/Slot") + CountLines(capture, "asset 5107000000000001"), 1u);

	EXPECT_FALSE(assets::detail::MakeTypedRef(table0, fixture.Other, fixture.RowB).IsValid());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 2u) << "another slot: one more line";
	EXPECT_EQ(CountLines(capture, "SlotTest.RowB"), 1u);

	table.FreeSlot(item);
	const HAsset occupant = fixture.Create(3u, fixture.Item);
	ASSERT_EQ(occupant.Index, item.Index);
	EXPECT_FALSE(TAssetPtr<SOther>::FromSlot(occupant).IsValid());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 3u) << "the next occupant is reported for itself";
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		EXPECT_EQ(entry.Level, log::ELevel::Error);
		EXPECT_EQ(entry.Category, "assets");
	}
}

// Outside Debug a typed read of an Unbound slot is null.
TEST(SlotTable, AReadOfAnUnboundSlotIsNullOutsideDebug)
{
	CSlotTableFixture fixture;
	const HAsset slot = fixture.Create(1u, fixture.Item, CSlotTable::GetUnboundSentinel());
	EXPECT_FALSE(assets::detail::IsBound(slot));
	EXPECT_EQ(assets::detail::GetPayload(slot), nullptr);
	const HAsset bound = fixture.Create(2u, fixture.Item);
	EXPECT_TRUE(assets::detail::IsBound(bound));
}
#endif

#if FRT_ASSERTIONS_ENABLED
// Raising a count from zero races with the drain and with eviction, so only the main thread may (§8.3); a thread that
// holds one may add more.
TEST(SlotTableDeathTest, RaisingACountFromZeroOffTheMainThreadAsserts)
{
	CSlotTableFixture fixture;
	const HAsset slot = fixture.Create(1u, fixture.Item);
	EXPECT_DEATH(
		{
			std::thread worker([slot] () { assets::detail::AddPublicRef(slot); });
			worker.join();
		},
		"ASSERT FAILED");
	assets::detail::AddPublicRef(slot);
	std::thread holder([slot] () { assets::detail::AddPublicRef(slot); assets::detail::ReleasePublicRef(slot); });
	holder.join();
	EXPECT_EQ(fixture.Table.GetCount(slot, ESlotCount::Public), 1u) << "from one: fine on any thread";
	assets::detail::ReleasePublicRef(slot);
}

// The id map is main-thread only (decision 21): FindResident, FindLoaded and CSlotTable::Find off it assert.
TEST(SlotTableDeathTest, AnIdLookupOffTheMainThreadAsserts)
{
	CSlotTableFixture fixture;
	const HAsset slot = fixture.Create(1u, fixture.Item);
	fixture.Table.SetState(slot, EAssetState::Ready);
	EXPECT_DEATH(
		{
			std::thread worker([] () { (void)assets::detail::FindResident(TestId(1u)); });
			worker.join();
		},
		"ASSERT FAILED");
	EXPECT_DEATH(
		{
			std::thread worker([&fixture] () { (void)fixture.Table.Find(TestId(1u)); });
			worker.join();
		},
		"ASSERT FAILED");
	EXPECT_EQ(assets::detail::FindResident(TestId(1u)), slot) << "the main thread may";
}
#endif

// After ShutDown every exported function is a no-op answering null, false, 0 or an invalid handle - a TAssetPtr dropped
// late included - and StartUp may run again, where no handle of the earlier session resolves.
TEST(SlotTable, EveryExportedFunctionIsANoOpAfterShutDownAndStartUpMayRunAgain)
{
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	const HAsset slot = fixture.Create(1u, fixture.Item);
	table.SetState(slot, EAssetState::Ready);
	table.BumpContentVersion(slot);
	TAssetPtr<SItem> leaked = TAssetPtr<SItem>::FromSlot(slot);
	ASSERT_TRUE(leaked.IsValid());
	ASSERT_NE(leaked.Get(), nullptr);

	EXPECT_EQ(table.ShutDown(), 1u) << "the slot a leaked ref holds";
	EXPECT_EQ(table.ShutDown(), 0u) << "once";
	EXPECT_TRUE(table.IsShutDown());
	EXPECT_EQ(CSlotTable::GetCurrent(), &table);
	assets::detail::AddPublicRef(slot);
	assets::detail::ReleasePublicRef(slot);
	assets::detail::ReleasePublicRef(slot);
	EXPECT_FALSE(assets::detail::MakeTypedRef(slot, fixture.Item).IsValid());
	EXPECT_FALSE(assets::detail::IsSlotOfType(slot, fixture.Item));
	EXPECT_EQ(assets::detail::GetPayload(slot), nullptr);
	EXPECT_FALSE(assets::detail::IsReady(slot));
	EXPECT_FALSE(assets::detail::HasFailed(slot));
	EXPECT_FALSE(assets::detail::IsBound(slot));
	EXPECT_EQ(assets::detail::GetState(slot), EAssetState::Registered);
	EXPECT_EQ(assets::detail::GetContentVersion(slot), 0u);
	EXPECT_FALSE(assets::detail::GetSlotId(slot).IsValid());
	EXPECT_FALSE(assets::detail::Resolve(slot).IsValid());
	EXPECT_FALSE(assets::detail::FindResident(TestId(1u)).IsValid());
	EXPECT_FALSE(assets::detail::FindLoaded(TestId(1u)).IsValid());
	EXPECT_EQ(assets::detail::FindRefTypeId("SlotTest.Item"), reflect::InvalidTypeId);
	EXPECT_EQ(leaked.Get(), nullptr);
	EXPECT_FALSE(leaked.IsReady());
	leaked.Reset();   // a late drop: nothing happens

	table.StartUp();
	EXPECT_TRUE(table.IsStarted());
	EXPECT_FALSE(table.IsLive(slot));
	const HAsset again = fixture.Create(1u, fixture.Item);
	ASSERT_TRUE(again.IsValid());
	EXPECT_EQ(again.Index, slot.Index);
	EXPECT_NE(again.Generation, slot.Generation) << "generations are never reset";
	EXPECT_FALSE(assets::detail::Resolve(slot).IsValid());
	EXPECT_EQ(assets::detail::Resolve(again), again);
}

// ShutDown answers the leak count: the slots a count still held - a leaked handle, a private ref, a load pin, a cooked
// slot's included - not the cooked slots unloading recycled in place nor a slot left allocated at zero, though it frees
// every one of them.
TEST(SlotTable, ShutDownCountsOnlyTheSlotsALeakedCountStillHolds)
{
	CSlotTableFixture fixture;
	CSlotTable& table = fixture.Table;
	ASSERT_TRUE(table.MountCooked(4u, [&] (uint32 Index, SSlotInit& Out)
	{
		Out.Id64 = TestId(200u + Index);
		Out.Type = fixture.Item;
		Out.AssetType = EAssetTypeIndex::DataAsset;
		Out.Payload = &CSlotTableFixture::Placeholder;
	}));
	table.FreeSlot(table.Find(TestId(201u)));   // unloaded: recycled in place, still allocated
	const HAsset cookedPinned = table.Find(TestId(202u));
	table.AddRef(cookedPinned, ESlotCount::InFlight);
	const HAsset cached = fixture.Create(1u, fixture.Item);   // allocated, every count 0
	const HAsset privateHeld = fixture.Create(2u, fixture.Item);
	table.AddRef(privateHeld, ESlotCount::Private);
	const HAsset publicHeld = fixture.Create(3u, fixture.Item);
	TAssetPtr<SItem> leaked = TAssetPtr<SItem>::FromSlot(publicHeld);
	ASSERT_TRUE(leaked.IsValid());
	ASSERT_EQ(table.GetLiveCount(), 7u);
	std::vector<HAsset> live;
	table.ForEachLive([&] (HAsset Slot) { live.push_back(Slot); });

	EXPECT_EQ(table.ShutDown(), 3u) << "the pinned cooked slot, the private ref and the leaked handle";
	EXPECT_EQ(table.GetLiveCount(), 0u);
	uint32 stillLive = 0u;
	for (const HAsset slot : live)
	{
		stillLive += table.IsLive(slot) ? 1u : 0u;
	}
	EXPECT_EQ(stillLive, 0u) << "every slot is freed, counted or not";
	EXPECT_FALSE(table.IsLive(cached));
}
