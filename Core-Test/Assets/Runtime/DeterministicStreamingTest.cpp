// Deterministic mode (AssetManager-Design §8.10; M6 V15; piece G6). Invariant: with SetDeterministic, what GetChanges
// publishes in which frame is a function of the requests and their frames alone - never of the order or the time I/O
// completes in. Each test runs the same script FixtureSize(100) times (20 in Debug), seed i for run i: a CFakeIoBackend
// that reports its groups on its own thread in an order the seed decides, 5% of them 4 ms late (past the latency window;
// frames here take no time, so that is several frames' worth, and the Windows timer makes it more), serving the chunks
// itself or wrapping a CBlockingIoBackend over real files; LatencyFrames 0 or 2. The script requests blobs, a model whose
// hard dependencies are still reading, a model of a model, a request cancelled while reading (a tombstone in issue order)
// and an asset whose decode fails, over five frames, and pumps until frame 10. Every run must publish the sequence run 0
// published; the runs must have completed their groups in at least half as many distinct orders as there were runs (the
// seeds changed the order); the deterministic wait must have blocked in some run (a manager counter); at LatencyFrames 2
// nothing a request asked for is published before its issue frame + 2. Each test takes about 1-2 s: 100 short runs.
#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <set>

#include "Assets/BenchmarkBudget.h"
#include "Assets/Runtime/FakeCatalog.h"

#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Platform/IoBackend.h"

using namespace frt;
using namespace frt::assets;
using test::CFakeIoBackend;
using test::CStreamableTestWorld;
using test::SStreamableWorldDesc;
using test::TestId;


namespace
{
struct SRunResult
{
	std::vector<FString> Sequence;    // "frame:asset:change:version", in GetChanges order
	std::vector<EAssetChange> Changes;
	std::vector<uint64> Orders;       // the fake's CompletionOrders
	uint64 DeterministicWaits = 0u;
	std::vector<FString> LatencyViolations;
};

SRunResult RunScript (uint64 Seed, uint32 LatencyFrames, bool bWrapBlocking)
{
	std::unique_ptr<platform::IIoBackend> blocking = bWrapBlocking ? platform::CreateBlockingIoBackend() : nullptr;
	SStreamableWorldDesc desc;
	desc.Seed = Seed;
	desc.MaxDelayMs = 0.0;
	desc.LateFraction = 0.05;
	desc.LateDelayMs = 4.0;
	desc.Inner = blocking.get();
	desc.bSharedFile = true;   // one open per run: each request's groups reach the fake as one batch the seed orders
	desc.Name = "Deterministic";
	SRunResult result;
	{
		CStreamableTestWorld world(desc);
		// 1-10 blobs, 11 a model of 1 and 2, 12 a model of 11, 13 a blob whose decode fails.
		for (uint32 i = 1u; i <= 10u; ++i)
		{
			world.AddAsset(TestId(i), test::STestAssetTypes::BlobIndex, { FString::Format("blob {}", i), FString::Format("bulk {}", i) });
		}
		world.AddAsset(TestId(11u), test::STestAssetTypes::ModelIndex, { FString::Format("model hard {} hard {}", test::TestGuid(1u).ToString(),
			test::TestGuid(2u).ToString()) });
		world.AddAsset(TestId(12u), test::STestAssetTypes::ModelIndex, { FString::Format("model hard {}", test::TestGuid(11u).ToString()) });
		world.AddAsset(TestId(13u), test::STestAssetTypes::BlobIndex, { "fail-decode" });
		world.Catalog.AddHardDependency(TestId(11u), TestId(1u));
		world.Catalog.AddHardDependency(TestId(11u), TestId(2u));
		world.Catalog.AddHardDependency(TestId(12u), TestId(11u));
		world.WriteSharedFile();
		world.Engine().SetDeterministic(true, LatencyFrames);

		std::map<uint64, uint64> issueFrame;   // id -> the frame its first request was issued in
		std::vector<CStreamableHandle> handles;
		const auto request = [&] (std::initializer_list<uint32> Numbers) -> CStreamableHandle&
		{
			std::vector<SAssetId64> ids;
			for (const uint32 number : Numbers)
			{
				ids.push_back(TestId(number));
				issueFrame.emplace(TestId(number).Value, world.Frame);
			}
			handles.push_back(world.Get().Request(ids));
			return handles.back();
		};
		const auto pump = [&] ()
		{
			world.Pump();
			for (const SStreamableChange& change : world.Get().GetChanges())
			{
				uint32 number = 0u;
				for (uint32 i = 1u; i <= 13u; ++i)
				{
					number = TestId(i) == change.Id ? i : number;
				}
				result.Sequence.push_back(FString::Format("{}:{}:{}:{}", world.Frame, number, static_cast<int>(change.Change), change.ContentVersion));
				result.Changes.push_back(change.Change);
				const auto issued = issueFrame.find(change.Id.Value);
				if (change.Change == EAssetChange::Published && issued != issueFrame.end() && world.Frame < issued->second + LatencyFrames)
				{
					result.LatencyViolations.push_back(FString::Format("asset {} issued in frame {} published in frame {}", number, issued->second, world.Frame));
				}
			}
		};

		request({ 1u, 2u, 3u });
		pump();                                   // frame 1
		request({ 11u });
		pump();                                   // frame 2
		request({ 4u, 5u, 12u });
		request({ 6u }).Cancel();                 // cancelled while its read is in flight: a tombstone
		pump();                                   // frame 3
		request({ 7u, 13u });
		handles.front().Release();                // 3 goes Cached
		pump();                                   // frame 4
		request({ 8u, 9u, 10u });
		while (world.Frame < 10u)
		{
			pump();
		}
		result.DeterministicWaits = world.Get().GetStats().DeterministicWaitsTotal;
		handles.clear();
		world.ShutDown();
		result.Orders = world.Fake.CompletionOrders();
		EXPECT_EQ(world.Fake.ViolationCount(), 0u) << "seed " << Seed;
	}
	return result;
}

void RunDeterminismCheck (uint32 LatencyFrames, bool bWrapBlocking)
{
	const uint32 runs = bench::FixtureSize(100u);
	const SRunResult first = RunScript(0u, LatencyFrames, bWrapBlocking);
	ASSERT_FALSE(first.Sequence.empty());
	std::set<std::vector<uint64>> orders { first.Orders };
	uint64 blocked = first.DeterministicWaits;
	for (uint32 run = 1u; run < runs; ++run)
	{
		const SRunResult result = RunScript(run, LatencyFrames, bWrapBlocking);
		ASSERT_EQ(result.Sequence, first.Sequence) << "seed " << run << ": another publish sequence than seed 0's";
		EXPECT_TRUE(result.LatencyViolations.empty()) << "seed " << run << ": " << (result.LatencyViolations.empty() ? "" : result.LatencyViolations[0].CStr());
		orders.insert(result.Orders);
		blocked += result.DeterministicWaits;
	}
	EXPECT_TRUE(first.LatencyViolations.empty()) << (first.LatencyViolations.empty() ? "" : first.LatencyViolations[0].CStr());
	EXPECT_GE(orders.size(), runs / 2u) << "the seeds must change the completion order (" << orders.size() << " distinct of " << runs << ")";
	EXPECT_GT(blocked, 0u) << "the deterministic wait never blocked: the test would prove nothing";
	// What the script publishes: 13 assets, one failure, no Unloaded (the Cached slot stays), the cancelled one never.
	const auto count = [&] (EAssetChange Change) { return static_cast<uint32>(std::count(first.Changes.begin(), first.Changes.end(), Change)); };
	const uint32 published = count(EAssetChange::Published);
	const uint32 failed = count(EAssetChange::Failed);
	EXPECT_EQ(published, 11u) << "1-5, 7-12 (6 was cancelled; 13 failed)";
	EXPECT_EQ(failed, 1u);
}
}


TEST(DeterministicStreaming, OneHundredSeedsPublishOneSequenceAtLatencyZero)
{
	RunDeterminismCheck(0u, false);
}

TEST(DeterministicStreaming, OneHundredSeedsPublishOneSequenceAtLatencyTwoNoEarlierThanIssuePlusTwo)
{
	RunDeterminismCheck(2u, false);
}

TEST(DeterministicStreaming, OneHundredSeedsOverTheBlockingBackendPublishOneSequenceAtLatencyZero)
{
	RunDeterminismCheck(0u, true);
}

TEST(DeterministicStreaming, OneHundredSeedsOverTheBlockingBackendPublishOneSequenceAtLatencyTwo)
{
	RunDeterminismCheck(2u, true);
}
