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
// And a load restarted while it loads (a first-import .blend model whose re-analysis gives it its dependencies, M9c R-6), in a
// wait or in a full Pump, keeps a place in issue order before the parent that waits for it, with unique keys, so the
// deterministic load ends and finalizes in one order whatever the seed (M9c cross-piece review, codex-1); interactively too.
// A Failed load that loads again while an owner keyed before it still loads - retried after its asset changed, by a new
// request, or by a restart walk in a later entry - is keyed before that owner too, and the load ends; the keys a restart
// gives are the same whatever had finalized when it came, and a hard dependency the catalog cannot describe is keyed in
// its own walk's entry (the review of the cross-piece fix XF1: ordering 2 and 3, Codex 1 and 2).
// The same holds when the owners that wait are transients - a mesh over the failed asset and a model over the mesh - whether a
// new request, a second transient over the asset or a module reload loads it again.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <map>
#include <optional>
#include <set>

#include "Assets/BenchmarkBudget.h"
#include "Assets/Runtime/BoundedWaits.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Reflect/ScopedTestTypes.h"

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
	std::vector<FString> Sequence;   // "frame:asset:change:version", in GetChanges order
	std::vector<EAssetChange> Changes;
	std::vector<uint64> Orders;   // the fake's CompletionOrders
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
			world.AddAsset(
				TestId(i), test::STestAssetTypes::BlobIndex,
				{ FString::Format("blob {}", i), FString::Format("bulk {}", i) });
		}
		world.AddAsset(
			TestId(11u), test::STestAssetTypes::ModelIndex,
			{ FString::Format("model hard {} hard {}", test::TestGuid(1u).ToString(), test::TestGuid(2u).ToString()) });
		world.AddAsset(
			TestId(12u), test::STestAssetTypes::ModelIndex,
			{ FString::Format("model hard {}", test::TestGuid(11u).ToString()) });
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
				result.Sequence.push_back(FString::Format(
					"{}:{}:{}:{}", world.Frame, number, static_cast<int>(change.Change), change.ContentVersion));
				result.Changes.push_back(change.Change);
				const auto issued = issueFrame.find(change.Id.Value);
				if (change.Change == EAssetChange::Published && issued != issueFrame.end()
					&& world.Frame < issued->second + LatencyFrames)
				{
					result.LatencyViolations.push_back(FString::Format(
						"asset {} issued in frame {} published in frame {}", number, issued->second, world.Frame));
				}
			}
		};

		request({ 1u, 2u, 3u });
		pump();   // frame 1
		request({ 11u });
		pump();   // frame 2
		request({ 4u, 5u, 12u });
		request({ 6u }).Cancel();   // cancelled while its read is in flight: a tombstone
		pump();                     // frame 3
		request({ 7u, 13u });
		handles.front().Release();   // 3 goes Cached
		pump();                      // frame 4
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
		EXPECT_TRUE(result.LatencyViolations.empty())
			<< "seed " << run << ": " << (result.LatencyViolations.empty() ? "" : result.LatencyViolations[0].CStr());
		orders.insert(result.Orders);
		blocked += result.DeterministicWaits;
	}
	EXPECT_TRUE(first.LatencyViolations.empty())
		<< (first.LatencyViolations.empty() ? "" : first.LatencyViolations[0].CStr());
	EXPECT_GE(orders.size(), runs / 2u) << "the seeds must change the completion order (" << orders.size()
		<< " distinct of " << runs << ")";
	EXPECT_GT(blocked, 0u) << "the deterministic wait never blocked: the test would prove nothing";
	// What the script publishes: 13 assets, one failure, no Unloaded (the Cached slot stays), the cancelled one never.
	const auto count = [&] (EAssetChange Change)
	{
		return static_cast<uint32>(std::count(first.Changes.begin(), first.Changes.end(), Change));
	};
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


// ---- A load restarted while it loads (M9c R-6) keeps its place in issue order (cross-piece review, codex-1) ----


namespace
{
struct SRestartRun
{
	bool bCompleted = false;
	std::vector<uint32> Finalized;                // the assets' numbers, in Finalize order
	std::map<uint32, assets::SIssueOrder> Keys;   // each one's issue order at its Finalize
	std::vector<FString> Problems;                // what the payloads say went wrong
};


// 1 is a model imported for the first time (no hard dependency, its build held: a LabelsPending .blend), 2 a parent that
// hard-references it, 3 on the NewDeps blobs the model's re-analysis gives it. The model's build ends and its record changes
// (its new dependencies, its new chunk) while it loads, so its load starts again and walks its new closure:
// - bInWait: a blocking load of 2 waits, and the change lands inside the wait (DeferWaitChanges); a wait that cannot end
//   fails after 10 s;
// - otherwise a request for 2 and full Pumps, and the change lands in one (StartQueuedReloads); bounded by 300 frames
//   (interactively by 10 s: its frames do not wait for the workers).
SRestartRun RunRestart (uint32 NewDeps, uint64 Seed, bool bDeterministic, bool bInWait)
{
	SRestartRun result;
	SStreamableWorldDesc desc;
	desc.Seed = Seed;
	desc.bProvider = true;
	desc.Name = "RestartInWait";
	CStreamableTestWorld world(desc);
	world.AddAsset(TestId(1u), test::STestAssetTypes::ModelIndex, { "model, a first import" });
	world.AddAsset(
		TestId(2u), test::STestAssetTypes::ModelIndex,
		{ FString::Format("parent hard {}", test::TestGuid(1u).ToString()) });
	world.Catalog.AddHardDependency(TestId(2u), TestId(1u));
	for (uint32 i = 0u; i < NewDeps; ++i)
	{
		world.AddAsset(TestId(3u + i), test::STestAssetTypes::BlobIndex, { FString::Format("mesh {}", i) });
	}
	world.Provider.SetBuilding(TestId(1u), test::CFakeBuildProvider::Held);
	if (bDeterministic)
	{
		world.Engine().SetDeterministic(true, 0u);
	}
	const auto record = [&result, NewDeps] (const assets::SFinalizeContext& Context)
	{
		for (uint32 i = 1u; i <= 2u + NewDeps; ++i)
		{
			if (TestId(i) == Context.Id)
			{
				result.Finalized.push_back(i);
				result.Keys[i] = Context.IssueOrder;
			}
		}
	};
	world.Types.Model.FinalizeHook = record;
	world.Types.Blob.FinalizeHook = record;
	bool bExported = false;
	world.Catalog.OnTick = [&] (assets::EPumpScope Scope)
	{
		const HAsset model = world.Table.Find(TestId(1u));
		if (bExported || Scope != (bInWait ? assets::EPumpScope::Wait : assets::EPumpScope::Frame) || !model.IsValid()
			|| world.Table.GetState(model) != assets::EAssetState::Building)
		{
			return;
		}
		bExported = true;
		// The export committed and re-analyzed the model: it now hard-references its new sub-assets, and its build is done.
		FString text = "model, exported";
		for (uint32 i = 0u; i < NewDeps; ++i)
		{
			world.Catalog.AddHardDependency(TestId(1u), TestId(3u + i));
			text += FString::Format(" hard {}", test::TestGuid(3u + i).ToString());
		}
		world.SetChunks(TestId(1u), { text });
		world.Catalog.MarkChanged(TestId(1u));
		world.Provider.Finish(TestId(1u));
	};

	HAsset parent;
	CStreamableHandle request;
	if (bInWait)
	{
		parent = test::LoadNowWithin(world.Get(), TestId(2u), 10.0);
	}
	else
	{
		const SAssetId64 id = TestId(2u);
		request = world.Get().Request(std::span<const SAssetId64>(&id, 1u), assets::ELoadPriority::High);
		// A deterministic frame waits for what it finalizes, so 300 of them bound a stall. An interactive one does not wait
		// for the workers' reads and decodes, and 300 of them can pass in 2 ms, before a decode ends: 10 s bound those.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		for (uint32 frame = 0u;
			!request.IsComplete() && (bDeterministic ? frame < 300u : std::chrono::steady_clock::now() < deadline);
			++frame)
		{
			world.Pump();
		}
		if (request.IsComplete())
		{
			parent = request.GetSlot(0u);
		}
		else
		{
			ADD_FAILURE() << "the load of the parent did not complete in "
				<< (bDeterministic ? "300 frames" : "10 s of frames");
		}
	}
	result.bCompleted = parent.IsValid() && world.StateOf(parent) == assets::EAssetState::Ready;
	if (!bExported)
	{
		result.Problems.push_back("the model's build never waited while it loaded: nothing restarted");
	}
	const HAsset model = world.Table.Find(TestId(1u));
	if (result.bCompleted && model.IsValid())
	{
		const auto* parentPayload = static_cast<const test::STestModel*>(assets::detail::GetPayload(parent));
		const auto* modelPayload = static_cast<const test::STestModel*>(assets::detail::GetPayload(model));
		if (parentPayload->Deps.size() != 1u || parentPayload->Deps[0] != model || !parentPayload->bDepsSettled)
		{
			result.Problems.push_back("the parent finalized without its model settled");
		}
		if (modelPayload->Deps.size() != NewDeps || !modelPayload->bDepsSettled)
		{
			result.Problems.push_back(FString::Format(
				"the model finalized with {} dependencies (settled {}), not its {} new ones", modelPayload->Deps.size(),
				modelPayload->bDepsSettled, NewDeps));
		}
	}
	request = {};
	world.Types.Model.FinalizeHook = nullptr;
	world.Types.Blob.FinalizeHook = nullptr;
	world.Catalog.OnTick = nullptr;
	return result;
}

// Its keys: every one's different, each new dependency's before the model's and the model's before its parent's
// (AssetType.h's SIssueOrder: dependencies order before owners).
void ExpectKeysInDependencyOrder (const SRestartRun& Run, uint32 NewDeps)
{
	ASSERT_EQ(Run.Keys.size(), 2u + NewDeps) << "every asset finalized once";
	std::set<assets::SIssueOrder> distinct;
	for (const auto& [number, key] : Run.Keys)
	{
		distinct.insert(key);
	}
	EXPECT_EQ(distinct.size(), Run.Keys.size()) << "two loads share an issue order";
	const auto describe = [] (const assets::SIssueOrder& Key)
	{
		return FString::Format("({}, {:x})", Key.Request, Key.Local);
	};
	for (uint32 i = 0u; i < NewDeps; ++i)
	{
		EXPECT_LT(Run.Keys.at(3u + i), Run.Keys.at(1u))
			<< "new dependency " << i << " " << describe(Run.Keys.at(3u + i)).CStr() << " is not before the model "
			<< describe(Run.Keys.at(1u)).CStr();
	}
	EXPECT_LT(Run.Keys.at(1u), Run.Keys.at(2u)) << "the model " << describe(Run.Keys.at(1u)).CStr()
		<< " is not before its parent " << describe(Run.Keys.at(2u)).CStr();
}

// Deterministic: the load ends, with the keys in dependency order, and every seed finalizes in one order: the new
// dependencies, the model, the parent. With the code at 290572ee: in the wait, two new dependencies keyed the model after its
// parent and the wait broke at the parent in every round (the 10 s bound ran out), and one gave the model its parent's very
// key, a tie the sort happened to settle the model's way; in a full Pump the restart's new sequence keyed the model after its
// parent with one new dependency or two, and the load never ended (the 300 frames ran out).
void CheckDeterministicRestart (uint32 NewDeps, bool bInWait)
{
	const SRestartRun first = RunRestart(NewDeps, 0u, true, bInWait);
	ASSERT_TRUE(first.bCompleted) << "the load of the parent did not end in deterministic streaming";
	EXPECT_TRUE(first.Problems.empty()) << first.Problems.front().CStr();
	ExpectKeysInDependencyOrder(first, NewDeps);
	std::vector<uint32> expected;
	for (uint32 i = 0u; i < NewDeps; ++i)
	{
		expected.push_back(3u + i);
	}
	expected.push_back(1u);
	expected.push_back(2u);
	EXPECT_EQ(first.Finalized, expected) << "the new dependencies, the model, then its parent";
	for (uint32 seed = 1u; seed < bench::FixtureSize(10u); ++seed)
	{
		const SRestartRun run = RunRestart(NewDeps, seed, true, bInWait);
		ASSERT_TRUE(run.bCompleted) << "seed " << seed;
		EXPECT_EQ(run.Finalized, first.Finalized) << "seed " << seed << ": another Finalize order than seed 0's";
	}
}
}


TEST(DeterministicStreaming, AModelRestartedInsideTheWaitWithTwoNewDependenciesFinalizesBeforeItsParentInOneOrder)
{
	CheckDeterministicRestart(2u, true);
}

// The tie: with one new dependency the walk's post-order gave the model its parent's own key.
TEST(DeterministicStreaming, AModelRestartedInsideTheWaitWithOneNewDependencyKeysBeforeItsParentAndFinalizesInOneOrder)
{
	CheckDeterministicRestart(1u, true);
}

// The same restart when the re-analysis lands in a full Pump (StartQueuedReloads), not in a wait.
TEST(DeterministicStreaming, AModelRestartedInAFullPumpWithOneOrTwoNewDependenciesFinalizesBeforeItsParentInOneOrder)
{
	for (const uint32 newDeps : { 1u, 2u })
	{
		SCOPED_TRACE(newDeps);
		CheckDeterministicRestart(newDeps, false);
	}
}

// Interactive streaming (FinalizePass's walk of the needed loads' Deps): the same restarts end the load, in the wait and in
// a full Pump, and their keys are in dependency order too.
TEST(DeterministicStreaming, InteractivelyAModelRestartedWhileItLoadsEndsReadyWithItsKeysInDependencyOrder)
{
	for (const bool bInWait : { true, false })
	{
		for (const uint32 newDeps : { 1u, 2u })
		{
			SCOPED_TRACE(FString::Format("{}, {} new", bInWait ? "in the wait" : "in a full Pump", newDeps).CStr());
			const SRestartRun run = RunRestart(newDeps, 0u, false, bInWait);
			ASSERT_TRUE(run.bCompleted) << "the load of the parent did not end interactively";
			EXPECT_TRUE(run.Problems.empty()) << run.Problems.front().CStr();
			ExpectKeysInDependencyOrder(run, newDeps);
		}
	}
}


// ---- The keys a restart gives (XF1's review, Codex 2) ----


namespace
{
// A blocking load of 2, a parent that hard-references 1 and 3 (blobs) and 4 (a model imported for the first time, its build
// held); inside the wait the model's re-analysis gives it 5. bFirstDone: 1 has finalized when that lands (3 still builds);
// else 1 builds too. What builds is held until the re-analysis is made. Each one's issue order at its Finalize.
std::map<uint32, assets::SIssueOrder> RunRestartAfterSiblings (bool bFirstDone)
{
	std::map<uint32, assets::SIssueOrder> keys;
	SStreamableWorldDesc desc;
	desc.bProvider = true;
	desc.Name = "RestartAfterSiblings";
	CStreamableTestWorld world(desc);
	world.AddAsset(TestId(1u), test::STestAssetTypes::BlobIndex, { "texture 1" });
	world.AddAsset(TestId(3u), test::STestAssetTypes::BlobIndex, { "texture 3" });
	world.AddAsset(TestId(4u), test::STestAssetTypes::ModelIndex, { "model, a first import" });
	world.AddAsset(TestId(5u), test::STestAssetTypes::BlobIndex, { "texture 5, the model's" });
	world.AddAsset(
		TestId(2u), test::STestAssetTypes::ModelIndex,
		{
			FString::Format(
				"parent hard {} hard {} hard {}", test::TestGuid(1u).ToString(), test::TestGuid(3u).ToString(),
				test::TestGuid(4u).ToString())
		});
	for (const uint32 i : { 1u, 3u, 4u })
	{
		world.Catalog.AddHardDependency(TestId(2u), TestId(i));
	}
	if (!bFirstDone)
	{
		world.Provider.SetBuilding(TestId(1u), test::CFakeBuildProvider::Held);
	}
	world.Provider.SetBuilding(TestId(3u), test::CFakeBuildProvider::Held);
	world.Provider.SetBuilding(TestId(4u), test::CFakeBuildProvider::Held);
	world.Engine().SetDeterministic(true, 0u);
	const auto record = [&keys] (const assets::SFinalizeContext& Context)
	{
		for (uint32 i = 1u; i <= 5u; ++i)
		{
			if (TestId(i) == Context.Id)
			{
				keys[i] = Context.IssueOrder;
			}
		}
	};
	world.Types.Model.FinalizeHook = record;
	world.Types.Blob.FinalizeHook = record;
	bool bExported = false;
	world.Catalog.OnTick = [&] (assets::EPumpScope Scope)
	{
		const HAsset first = world.Table.Find(TestId(1u));
		const HAsset model = world.Table.Find(TestId(4u));
		if (bExported || Scope != assets::EPumpScope::Wait || !model.IsValid()
			|| world.Table.GetState(model) != assets::EAssetState::Building
			|| (bFirstDone && (!first.IsValid() || world.Table.GetState(first) != assets::EAssetState::Ready)))
		{
			return;
		}
		bExported = true;
		world.Catalog.AddHardDependency(TestId(4u), TestId(5u));
		world.SetChunks(TestId(4u), { FString::Format("model, exported hard {}", test::TestGuid(5u).ToString()) });
		world.Catalog.MarkChanged(TestId(4u));
		world.Provider.Finish(TestId(4u));
		world.Provider.Finish(TestId(3u));   // their loads go on after the change landed: this round takes the changes first
		if (!bFirstDone)
		{
			world.Provider.Finish(TestId(1u));
		}
	};
	const HAsset parent = test::LoadNowWithin(world.Get(), TestId(2u), 10.0);
	EXPECT_TRUE(bExported) << "the re-analysis never landed";
	EXPECT_TRUE(parent.IsValid() && world.StateOf(parent) == assets::EAssetState::Ready) << "the load did not end";
	world.Types.Model.FinalizeHook = nullptr;
	world.Types.Blob.FinalizeHook = nullptr;
	world.Catalog.OnTick = nullptr;
	return keys;
}
}


// Codex 2: the keys a restart inside a wait gives (RekeyEntry) do not depend on how many of the entry's loads had finalized
// when it came, and none repeats a finalized one's: 1 finalized first or still building, every load gets the same key.
// Seen failing at XF1's 55fdb9c2 (RekeyEntry numbered from 0): with 1 finalized, 3 took 1's key and 5 another than with
// 1 building.
TEST(DeterministicStreaming, TheKeysARestartGivesAreTheSameWhateverHadFinalizedBeforeIt)
{
	const std::map<uint32, assets::SIssueOrder> firstDone = RunRestartAfterSiblings(true);
	const std::map<uint32, assets::SIssueOrder> firstBuilding = RunRestartAfterSiblings(false);
	ASSERT_EQ(firstDone.size(), 5u);
	ASSERT_EQ(firstBuilding.size(), 5u);
	std::set<assets::SIssueOrder> distinct;
	for (const auto& [number, key] : firstDone)
	{
		distinct.insert(key);
	}
	EXPECT_EQ(distinct.size(), 5u) << "two loads share an issue order";
	const auto describe = [] (const assets::SIssueOrder& Key)
	{
		return FString::Format("({}, {:x})", Key.Request, Key.Local);
	};
	for (uint32 i = 1u; i <= 5u; ++i)
	{
		EXPECT_EQ(firstDone.at(i), firstBuilding.at(i))
			<< "asset " << i << ": " << describe(firstDone.at(i)).CStr() << " with 1 finalized first, "
			<< describe(firstBuilding.at(i)).CStr() << " with 1 building";
	}
	EXPECT_LT(firstDone.at(5u), firstDone.at(4u)) << "the model's new dependency before it";
	EXPECT_LT(firstDone.at(4u), firstDone.at(2u)) << "the model before its parent";
}


// ---- A Failed load loading again keeps its place before its waiting owners (XF1's review: ordering 2, Codex 1) ----


namespace
{
enum class ERetry : uint8
{
	Changed,     // its asset changed: StartQueuedReloads restarts it under a new sequence (RestartInPlace)
	Requested,   // the provider would build it again, and a new request walks it under that request's sequence
};


// 1 is a dependency whose build fails, 2 a parent that hard-references it, requested after 1 failed. With LatencyFrames 2
// the parent finalizes two frames after its request; one frame after it, 1 loads again (Retry), so it loads while its
// owner does and is keyed after it unless the manager keys it before. The parent must end Ready, with 1 settled, and 1
// finalize before it. Bounded by 60 frames.
struct SRetryRun
{
	bool bCompleted = false;
	std::vector<uint32> Finalized;
	std::vector<FString> Problems;
};


SRetryRun RunRetryWhileTheOwnerLoads (ERetry Retry)
{
	SRetryRun result;
	SStreamableWorldDesc desc;
	desc.bProvider = true;
	desc.Name = "RetryWhileOwnerLoads";
	CStreamableTestWorld world(desc);
	world.AddAsset(TestId(1u), test::STestAssetTypes::BlobIndex, { "a dependency" });
	world.AddAsset(
		TestId(2u), test::STestAssetTypes::ModelIndex,
		{ FString::Format("parent hard {}", test::TestGuid(1u).ToString()) });
	world.Catalog.AddHardDependency(TestId(2u), TestId(1u));
	world.Provider.SetFailed(TestId(1u), "the test builder refuses it");
	world.Engine().SetDeterministic(true, 2u);
	const auto record = [&result] (const assets::SFinalizeContext& Context)
	{
		for (uint32 i = 1u; i <= 2u; ++i)
		{
			if (TestId(i) == Context.Id)
			{
				result.Finalized.push_back(i);
			}
		}
	};
	world.Types.Model.FinalizeHook = record;
	world.Types.Blob.FinalizeHook = record;

	const SAssetId64 dependency = TestId(1u);
	CStreamableHandle failed =
		world.Get().Request(std::span<const SAssetId64>(&dependency, 1u), assets::ELoadPriority::High);
	for (uint32 frame = 0u; frame < 20u && !failed.IsComplete(); ++frame)
	{
		world.Pump();
	}
	const HAsset slot = world.Table.Find(dependency);
	if (!failed.IsComplete() || world.StateOf(slot) != assets::EAssetState::Failed)
	{
		result.Problems.push_back("the dependency's build did not fail first");
		return result;
	}
	const SAssetId64 parentId = TestId(2u);
	CStreamableHandle parent =
		world.Get().Request(std::span<const SAssetId64>(&parentId, 1u), assets::ELoadPriority::High);
	CStreamableHandle again;
	world.Provider.SetReady(dependency);   // it builds now
	if (Retry == ERetry::Changed)
	{
		world.SetChunks(dependency, { "a dependency, fixed" });
		world.Republish(dependency);
		world.Catalog.MarkChanged(dependency);
	}
	else
	{
		again = world.Get().Request(std::span<const SAssetId64>(&dependency, 1u), assets::ELoadPriority::High);
	}
	for (uint32 frame = 0u; frame < 60u && !parent.IsComplete(); ++frame)
	{
		world.Pump();
	}
	result.bCompleted = parent.IsComplete() && world.StateOf(parent.GetSlot()) == assets::EAssetState::Ready;
	if (result.bCompleted)
	{
		const auto* payload = static_cast<const test::STestModel*>(assets::detail::GetPayload(parent.GetSlot()));
		if (world.StateOf(slot) != assets::EAssetState::Ready || payload->Deps.size() != 1u || payload->Deps[0] != slot
			|| !payload->bDepsSettled)
		{
			result.Problems.push_back("the parent finalized without its dependency loaded again and settled");
		}
	}
	failed = {};
	parent = {};
	again = {};
	world.Types.Model.FinalizeHook = nullptr;
	world.Types.Blob.FinalizeHook = nullptr;
	return result;
}
}


// Ordering 2: a Failed dependency retried after its asset changed (StartQueuedReloads' RestartInPlace, a new sequence),
// and one a new request walks once the provider would build it again, while the owner that waits for it still loads. Seen
// failing at XF1's 55fdb9c2 (the restart keyed it under its new sequence, after its owner): the parent's load never ended
// (60 frames), in both.
TEST(DeterministicStreaming, AFailedDependencyLoadingAgainWhileItsOwnerLoadsFinalizesBeforeIt)
{
	for (const ERetry retry : { ERetry::Changed, ERetry::Requested })
	{
		SCOPED_TRACE(retry == ERetry::Changed ? "its asset changed" : "a new request");
		const SRetryRun run = RunRetryWhileTheOwnerLoads(retry);
		EXPECT_TRUE(run.Problems.empty()) << (run.Problems.empty() ? "" : run.Problems.front().CStr());
		EXPECT_TRUE(run.bCompleted) << "the parent's load did not end in deterministic streaming";
		if (run.bCompleted)
		{
			EXPECT_EQ(run.Finalized, (std::vector<uint32> { 1u, 2u })) << "the dependency, then its parent";
		}
	}
}

// Codex 1: one request of two entries - 2, a parent of the Failed 1, and 4, a model imported for the first time - and the
// model's re-analysis, landing in a full Pump one frame after the request, gives it 1 as a hard dependency while the
// provider would build 1 again: the model's restart walk (in entry 1) loads 1 again, which the parent in entry 0 waits for.
// Seen failing at XF1's 55fdb9c2 (1 keyed in entry 1, after the parent; RekeyEntry keys entry 1 only): the load never
// ended (60 frames).
TEST(DeterministicStreaming, AFailedDependencyARestartWalkInALaterEntryLoadsAgainFinalizesBeforeItsOwnerInAnEarlierOne)
{
	SStreamableWorldDesc desc;
	desc.bProvider = true;
	desc.Name = "RestartAcrossEntries";
	CStreamableTestWorld world(desc);
	world.AddAsset(TestId(1u), test::STestAssetTypes::BlobIndex, { "a dependency" });
	world.AddAsset(
		TestId(2u), test::STestAssetTypes::ModelIndex,
		{ FString::Format("parent hard {}", test::TestGuid(1u).ToString()) });
	world.Catalog.AddHardDependency(TestId(2u), TestId(1u));
	world.AddAsset(TestId(4u), test::STestAssetTypes::ModelIndex, { "model, a first import" });
	world.Provider.SetFailed(TestId(1u), "the test builder refuses it");
	world.Engine().SetDeterministic(true, 2u);
	std::vector<uint32> finalized;
	const auto record = [&finalized] (const assets::SFinalizeContext& Context)
	{
		for (const uint32 i : { 1u, 2u, 4u })
		{
			if (TestId(i) == Context.Id)
			{
				finalized.push_back(i);
			}
		}
	};
	world.Types.Model.FinalizeHook = record;
	world.Types.Blob.FinalizeHook = record;

	const SAssetId64 dependency = TestId(1u);
	CStreamableHandle failed =
		world.Get().Request(std::span<const SAssetId64>(&dependency, 1u), assets::ELoadPriority::High);
	for (uint32 frame = 0u; frame < 20u && !failed.IsComplete(); ++frame)
	{
		world.Pump();
	}
	const HAsset slot = world.Table.Find(dependency);
	ASSERT_EQ(world.StateOf(slot), assets::EAssetState::Failed) << "the dependency's build did not fail first";
	const std::array<SAssetId64, 2u> ids { TestId(2u), TestId(4u) };
	CStreamableHandle request = world.Get().Request(std::span<const SAssetId64>(ids), assets::ELoadPriority::High);
	// The export committed and re-analyzed the model: it now hard-references 1, which the provider would build again.
	world.Catalog.AddHardDependency(TestId(4u), TestId(1u));
	world.SetChunks(TestId(4u), { FString::Format("model, exported hard {}", test::TestGuid(1u).ToString()) });
	world.Republish(TestId(4u));
	world.Catalog.MarkChanged(TestId(4u));
	world.Provider.SetReady(dependency);
	for (uint32 frame = 0u; frame < 60u && !request.IsComplete(); ++frame)
	{
		world.Pump();
	}
	ASSERT_TRUE(request.IsComplete()) << "the load did not end in deterministic streaming";
	const HAsset parent = request.GetSlot(0u);
	const HAsset model = request.GetSlot(1u);
	EXPECT_EQ(world.StateOf(slot), assets::EAssetState::Ready);
	ASSERT_EQ(world.StateOf(parent), assets::EAssetState::Ready);
	ASSERT_EQ(world.StateOf(model), assets::EAssetState::Ready);
	const auto* parentPayload = static_cast<const test::STestModel*>(assets::detail::GetPayload(parent));
	const auto* modelPayload = static_cast<const test::STestModel*>(assets::detail::GetPayload(model));
	EXPECT_TRUE(parentPayload->Deps.size() == 1u && parentPayload->Deps[0] == slot && parentPayload->bDepsSettled);
	EXPECT_TRUE(modelPayload->Deps.size() == 1u && modelPayload->Deps[0] == slot && modelPayload->bDepsSettled);
	ASSERT_EQ(finalized.size(), 3u);
	EXPECT_EQ(finalized.front(), 1u) << "the dependency before both its owners";
	failed = {};
	request = {};
	world.Types.Model.FinalizeHook = nullptr;
	world.Types.Blob.FinalizeHook = nullptr;
}


// ---- The same with owners that are transients ----


namespace
{
enum class ETransientOwnerRetry : uint8
{
	Requested,            // a new request for the failed import, while the transients over it load
	SecondTransient,      // a second transient over it, then
	ReloadWhileLoading,   // a module reload, then: every payload is of the module's type
	ReloadUnderAnOwner,   // the same, but the model is of an engine type: it keeps waiting through the reload
	Reload,               // every payload of the module's type, once the transients are Ready, past the failed import
};

const char* NameOf (ETransientOwnerRetry Retry)
{
	switch (Retry)
	{
		case ETransientOwnerRetry::Requested: return "a new request";
		case ETransientOwnerRetry::SecondTransient: return "a second transient";
		case ETransientOwnerRetry::ReloadWhileLoading: return "a module reload while they load";
		case ETransientOwnerRetry::ReloadUnderAnOwner:
			return "a module reload under an engine type's transient that waits";
		default: return "a module reload";
	}
}


// 1 is an asset with a file whose build fails, "mesh" a transient over it and "model" one over the mesh, both in the Pump form.
// With LatencyFrames 2 they finalize two frames after their registration; one frame after it 1 would build, and Retry makes it
// load again, under a sequence after theirs. The model must end Ready over the mesh and the mesh over 1 settled, 1 finalized
// before the mesh and the mesh before the model. Bounded by 60 frames.
struct STransientOwnerRun
{
	bool bCompleted = false;
	std::vector<FString> Finalized;
	std::vector<FString> Problems;
};


STransientOwnerRun RunRetryUnderTransientOwners (ETransientOwnerRetry Retry)
{
	STransientOwnerRun result;
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	const reflect::TypeId type = test::CScopedTestTypes::Find<test::STestBlob>();
	SStreamableWorldDesc desc;
	desc.bProvider = true;
	desc.Name = "RetryUnderTransients";
	CStreamableTestWorld world(desc);
	const SAssetId64 dependency = TestId(1u);
	world.AddAsset(dependency, test::STestAssetTypes::BlobIndex, { "a dependency" }, assets::EChunkCodec::None, type);
	world.Provider.SetFailed(dependency, "the test builder refuses it");
	world.Engine().SetDeterministic(true, 2u);
	CStreamableHandle failed =
		world.Get().Request(std::span<const SAssetId64>(&dependency, 1u), assets::ELoadPriority::High);
	for (uint32 frame = 0u; frame < 20u && !failed.IsComplete(); ++frame)
	{
		world.Pump();
	}
	const HAsset slot = failed.GetSlot();
	if (!failed.IsComplete() || world.StateOf(slot) != assets::EAssetState::Failed)
	{
		result.Problems.push_back("the dependency's build did not fail first");
		return result;
	}

	const auto registerOver =
		[&] (FStringView Head, uint64 Params, const assets::SAssetId& Authored, HAsset Import, reflect::TypeId Type)
	{
		const FString text = FString::Format("{} hard {}", Head, Authored.Guid.ToString());
		assets::SAssetHeapBlock bytes =
			world.Heap.Allocate(text.Len(), 16u, assets::SAssetHeapTag { assets::EAssetHeapClass::Test, 0u, 0u });
		std::memcpy(bytes.GetData(), text.GetData(), text.Len());
		const assets::STransientImport import { Authored, Import };
		return world.Engine().RegisterTransient(
			assets::SDerivedIdentity { "Test.Transient", Params }, test::STestAssetTypes::ModelIndex, Type,
			std::span<const assets::SAssetHeapBlock>(&bytes, 1u),
			std::span<const assets::STransientImport>(&import, 1u), assets::ETransientPublish::Pump);
	};
	const assets::SAssetId authored { test::TestGuid(1u), 0u };
	CStreamableHandle mesh = registerOver("mesh", 1u, authored, slot, type);
	CStreamableHandle model = registerOver(
		"model", 2u, world.Table.GetAssetId(mesh.GetSlot()), mesh.GetSlot(),
		Retry == ETransientOwnerRetry::ReloadUnderAnOwner ? reflect::InvalidTypeId : type);
	const HAsset meshSlot = mesh.GetSlot();
	const HAsset modelSlot = model.GetSlot();
	CStreamableHandle again;
	const auto record = [&] (const assets::SFinalizeContext& Context)
	{
		const SAssetId64 id = Context.Id;
		result.Finalized.push_back(
			id == dependency ? "dependency" : id == mesh.GetId() ? "mesh" : id == model.GetId() ? "model" : "second");
	};
	if (Retry == ETransientOwnerRetry::Reload)
	{
		for (uint32 frame = 0u; frame < 20u && !(mesh.IsComplete() && model.IsComplete()); ++frame)
		{
			world.Pump();
		}
	}
	else
	{
		world.Pump();
	}
	if (model.IsComplete() != (Retry == ETransientOwnerRetry::Reload)
		|| world.StateOf(slot) != assets::EAssetState::Failed)
	{
		result.Problems.push_back("the transients did not load over the failed dependency as this case needs");
	}
	world.Types.Model.FinalizeHook = record;
	world.Types.Blob.FinalizeHook = record;
	world.Provider.SetReady(dependency);   // it builds now
	std::optional<test::CScopedTestTypes> rebuilt;
	switch (Retry)
	{
		case ETransientOwnerRetry::Requested:
			again = world.Get().Request(std::span<const SAssetId64>(&dependency, 1u), assets::ELoadPriority::High);
			break;
		case ETransientOwnerRetry::SecondTransient: again = registerOver("second", 3u, authored, slot, type); break;
		default:
			types.Release();
			rebuilt.emplace(std::initializer_list<const reflect::STypeDesc*> { test::TypeDescOf<test::STestBlob>() });
			world.Engine().OnModuleLoaded();
			break;
	}
	const auto isReady = [&] (HAsset Slot) { return world.StateOf(Slot) == assets::EAssetState::Ready; };
	const auto isDone = [&]
	{
		return isReady(slot) && isReady(meshSlot) && isReady(modelSlot) && (!again.IsValid() || again.IsComplete());
	};
	for (uint32 frame = 0u; frame < 60u && !isDone(); ++frame)
	{
		world.Pump();
	}
	result.bCompleted = isDone();
	if (result.bCompleted)
	{
		const auto depsOf = [] (HAsset Slot)
		{
			return static_cast<const test::STestModel*>(assets::detail::GetPayload(Slot))->Deps;
		};
		if (depsOf(meshSlot) != std::vector<HAsset> { slot } || depsOf(modelSlot) != std::vector<HAsset> { meshSlot })
		{
			result.Problems.push_back("a transient finalized without its import");
		}
	}
	failed = {};
	mesh = {};
	model = {};
	again = {};
	world.Types.Model.FinalizeHook = nullptr;
	world.Types.Blob.FinalizeHook = nullptr;
	world.ShutDown();   // before the types go
	return result;
}
}


TEST(DeterministicStreaming, AFailedImportLoadingAgainUnderTransientOwnersFinalizesBeforeThem)
{
	for (const ETransientOwnerRetry retry : {
		ETransientOwnerRetry::Requested, ETransientOwnerRetry::SecondTransient,
		ETransientOwnerRetry::ReloadWhileLoading, ETransientOwnerRetry::ReloadUnderAnOwner, ETransientOwnerRetry::Reload
	})
	{
		SCOPED_TRACE(NameOf(retry));
		const STransientOwnerRun run = RunRetryUnderTransientOwners(retry);
		EXPECT_TRUE(run.Problems.empty()) << (run.Problems.empty() ? "" : run.Problems.front().CStr());
		EXPECT_TRUE(run.bCompleted) << "a load over the import did not end in deterministic streaming";
		if (run.bCompleted)
		{
			std::vector<FString> expected { "dependency", "mesh", "model" };
			if (retry == ETransientOwnerRetry::SecondTransient)
			{
				expected.push_back("second");
			}
			EXPECT_EQ(run.Finalized, expected);
		}
	}
}


// ---- A hard dependency the catalog cannot describe (XF1's review, ordering 3) ----

// Ordering 3: a hard dependency the catalog cannot describe (an unknown id: LOAD001 in dev) is keyed in its own walk's
// entry, where post-order leaves it, not at the request's very first key: its failure publishes in issue order, after the
// loads of the entries before its own. One request: 2, a parent of 1 and 3 (blobs), then 4, a parent of the unknown 9; 3
// builds until 1 has finalized. Seen failing at XF1's 55fdb9c2 (keyed the request's first key, as 1's): 9 failed while 3 still built.
TEST(DeterministicStreaming, AnUnknownHardDependencyFailsInItsOwnEntrysIssueOrder)
{
	SStreamableWorldDesc desc;
	desc.bProvider = true;
	desc.Name = "UnknownDependencyKey";
	CStreamableTestWorld world(desc);
	world.AddAsset(TestId(1u), test::STestAssetTypes::BlobIndex, { "blob 1" });
	world.AddAsset(TestId(3u), test::STestAssetTypes::BlobIndex, { "blob 3" });
	world.AddAsset(
		TestId(2u), test::STestAssetTypes::ModelIndex,
		{ FString::Format("parent hard {} hard {}", test::TestGuid(1u).ToString(), test::TestGuid(3u).ToString()) });
	world.Catalog.AddHardDependency(TestId(2u), TestId(1u));
	world.Catalog.AddHardDependency(TestId(2u), TestId(3u));
	world.AddAsset(
		TestId(4u), test::STestAssetTypes::ModelIndex,
		{ FString::Format("parent hard {}", test::TestGuid(9u).ToString()) });
	world.Catalog.AddHardDependency(TestId(4u), TestId(9u));   // 9 is in no record: unknown
	world.Provider.SetBuilding(TestId(3u), test::CFakeBuildProvider::Held);
	world.Engine().SetDeterministic(true, 0u);
	bool bSeen = false;
	bool bFailedEarly = false;
	world.Catalog.OnTick = [&] (assets::EPumpScope Scope)
	{
		const HAsset first = world.Table.Find(TestId(1u));
		const HAsset slow = world.Table.Find(TestId(3u));
		const HAsset unknown = world.Table.Find(TestId(9u));
		if (bSeen || Scope != assets::EPumpScope::Wait || !first.IsValid()
			|| world.Table.GetState(first) != assets::EAssetState::Ready || !slow.IsValid()
			|| world.Table.GetState(slow) != assets::EAssetState::Building || !unknown.IsValid())
		{
			return;
		}
		bSeen = true;
		bFailedEarly = world.Table.GetState(unknown) == assets::EAssetState::Failed;
		world.Provider.Finish(TestId(3u));
	};
	const std::array<SAssetId64, 2u> ids { TestId(2u), TestId(4u) };
	CStreamableHandle request = world.Get().Request(std::span<const SAssetId64>(ids), assets::ELoadPriority::High);
	ASSERT_TRUE(request.WaitUntilComplete(10.0)) << "the load did not end";
	world.Catalog.OnTick = nullptr;
	ASSERT_TRUE(bSeen) << "1 never finalized while 3 still built";
	EXPECT_FALSE(bFailedEarly)
		<< "the unknown dependency of the second entry failed before the first entry's 3 finalized";
	EXPECT_EQ(world.StateOf(world.Table.Find(TestId(9u))), assets::EAssetState::Failed);
	EXPECT_EQ(world.StateOf(request.GetSlot(1u)), assets::EAssetState::Ready)
		<< "the owner finalizes past its unknown dependency";
	request = {};
}
