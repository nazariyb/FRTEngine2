// The one eviction order and the one over-budget test (Assets/Runtime/EvictionOrder.h; AssetManager-Design §8.7; M9b
// decisions 5 and 7; piece S0). Invariants:
// - EvictsBefore decides by its keys in order - load priority, last used (oldest first), cost (smallest first), id, slot
//   index, slot generation, each ascending - and each key decides alone when every earlier one is equal, whatever the
//   later ones say;
// - two ranks equal but for the slot keys (two transients registered apart under one Id64, decision 19) are ordered by
//   them, index before generation, and equal ranks are not ordered at all (a strict weak order: a sort of a shuffled set
//   gives one sequence for every shuffle);
// - IsOverBudget is resident bytes above the budget bytes, not at them.
// The manager's walk sorting through it with no change (Cached slots' ids are unique) is StreamableEviction's and
// StreamablePools' tests, unchanged. Seen failing with the cost and the id swapped in EvictsBefore, with the generation
// compared before the index, and with IsOverBudget's > made >=.
#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <vector>

#include "TestCommon.h"

#include "Assets/Runtime/EvictionOrder.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// A pool whose figures the test sets.
class CFiguresPool final : public IResidencyPool
{
public:
	[[nodiscard]] virtual FStringLiteral GetName () const override { return "Test.Figures"; }
	[[nodiscard]] virtual uint64 GetBudgetBytes () const override { return Budget; }
	[[nodiscard]] virtual uint64 GetResidentBytes () const override { return Resident; }
	virtual void TickCpu (const SResidencyContext& /*Context*/) override {}
	virtual uint64 Trim (uint64 /*BytesToFree*/, ETrimReason /*Reason*/) override { return 0u; }
	[[nodiscard]] virtual bool IsIdle () const override { return true; }

	uint64 Budget = 0u;
	uint64 Resident = 0u;
};


// A rank whose every key is the middle of its range, so each can be made smaller or larger alone.
SEvictionRank Middle ()
{
	return SEvictionRank { ELoadPriority::Normal, 100u, 100u, 100u, 100u, 100u };
}

// Changes Key of Rank by Delta (-1 or +1): 0 priority, 1 last used, 2 cost, 3 id, 4 slot index, 5 slot generation.
SEvictionRank With (SEvictionRank Rank, uint32 Key, int32 Delta)
{
	switch (Key)
	{
		case 0u: Rank.Priority = Delta < 0 ? ELoadPriority::Background : ELoadPriority::High; break;
		case 1u: Rank.LastUsed += static_cast<uint64>(static_cast<int64>(Delta)); break;
		case 2u: Rank.Cost += static_cast<uint64>(static_cast<int64>(Delta)); break;
		case 3u: Rank.Id += static_cast<uint64>(static_cast<int64>(Delta)); break;
		case 4u: Rank.SlotIndex += static_cast<uint32>(Delta); break;
		default: Rank.SlotGeneration += static_cast<uint32>(Delta); break;
	}
	return Rank;
}

constexpr const char* KeyNames[] = { "priority", "last used", "cost", "id", "slot index", "slot generation" };
}


// Each key decides when every earlier key is equal, in the order priority, last used, cost, id, slot index, generation,
// smaller first, and no later key can overturn it: a rank smaller in key k and larger in every key after k goes first.
TEST(EvictionOrder, EachKeyDecidesInOrderWhenTheEarlierKeysAreEqualAndNoLaterKeyOverturnsIt)
{
	for (uint32 key = 0u; key < 6u; ++key)
	{
		SCOPED_TRACE(KeyNames[key]);
		SEvictionRank smaller = With(Middle(), key, -1);
		SEvictionRank larger = Middle();
		EXPECT_TRUE(EvictsBefore(smaller, larger));
		EXPECT_FALSE(EvictsBefore(larger, smaller));
		for (uint32 later = key + 1u; later < 6u; ++later)
		{
			smaller = With(smaller, later, +1);
			larger = With(larger, later, -1);
		}
		EXPECT_TRUE(EvictsBefore(smaller, larger)) << "every later key says the opposite";
		EXPECT_FALSE(EvictsBefore(larger, smaller));
	}
	// The order's own sense: the least wanted, the longest unused and the cheapest go first.
	SEvictionRank background = Middle();
	background.Priority = ELoadPriority::Background;
	SEvictionRank critical = Middle();
	critical.Priority = ELoadPriority::Critical;
	EXPECT_TRUE(EvictsBefore(background, critical));
	SEvictionRank old = Middle();
	old.LastUsed = 1u;
	EXPECT_TRUE(EvictsBefore(old, Middle()));
	SEvictionRank cheap = Middle();
	cheap.Cost = 0u;
	EXPECT_TRUE(EvictsBefore(cheap, Middle()));
}

// Two ranks equal but for the slot keys - two kept transients registered apart under one Id64 (decision 19) - are ordered
// by the slot index, then the generation; equal ranks are not ordered, so a sort gives one sequence whatever order the
// candidates came in.
TEST(EvictionOrder, TwoRanksEqualButForTheSlotKeysAreOrderedByThemAndASortIsOneSequenceForEveryShuffle)
{
	SEvictionRank first = Middle();
	SEvictionRank second = Middle();
	second.SlotIndex = first.SlotIndex + 1u;
	second.SlotGeneration = first.SlotGeneration - 1u;
	EXPECT_TRUE(EvictsBefore(first, second)) << "the index before the generation";
	EXPECT_FALSE(EvictsBefore(second, first));
	SEvictionRank reused = first;
	reused.SlotGeneration = first.SlotGeneration + 1u;
	EXPECT_TRUE(EvictsBefore(first, reused)) << "one index, two generations";
	EXPECT_FALSE(EvictsBefore(first, first)) << "equal ranks: neither before the other";

	std::vector<SEvictionRank> ranks;
	for (uint32 i = 0u; i < 64u; ++i)
	{
		SEvictionRank rank = Middle();
		rank.Priority = static_cast<ELoadPriority>(i % 4u);
		rank.LastUsed = i % 3u;
		rank.Cost = i % 2u;
		rank.Id = 7u;   // one Id64 for all: the slot keys decide the rest
		rank.SlotIndex = i % 5u;
		rank.SlotGeneration = i;
		ranks.push_back(rank);
	}
	std::vector<SEvictionRank> expected = ranks;
	std::sort(expected.begin(), expected.end(), EvictsBefore);
	std::mt19937 random(20261211u);
	for (uint32 round = 0u; round < 20u; ++round)
	{
		std::vector<SEvictionRank> shuffled = ranks;
		std::shuffle(shuffled.begin(), shuffled.end(), random);
		std::sort(shuffled.begin(), shuffled.end(), EvictsBefore);
		for (size_t i = 0u; i < expected.size(); ++i)
		{
			ASSERT_EQ(shuffled[i].SlotGeneration, expected[i].SlotGeneration) << "round " << round << ", place " << i;
		}
	}
}

// Over budget is resident bytes above the budget: at the budget is not over it.
TEST(EvictionOrder, IsOverBudgetIsResidentBytesAboveTheBudget)
{
	CFiguresPool pool;
	pool.Budget = 1000u;
	pool.Resident = 999u;
	EXPECT_FALSE(IsOverBudget(pool));
	pool.Resident = 1000u;
	EXPECT_FALSE(IsOverBudget(pool)) << "at the budget";
	pool.Resident = 1001u;
	EXPECT_TRUE(IsOverBudget(pool));
	pool.Budget = 0u;
	pool.Resident = 0u;
	EXPECT_FALSE(IsOverBudget(pool)) << "an empty pool with no budget";
}
