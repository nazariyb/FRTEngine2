// assets::CBuildScheduler, the build scheduler skeleton (design §7.8, §7.3, §7.9), with fake steps: steps
// run on the worker pool in (priority, sequence) order and Escalate moves a request ahead; two requests for
// one key share one run, until a finished step is detached from its key (DetachFinished): then the next request runs a
// new step while what holds the old one keeps its output; stamps (§7.9): a finished step whose stamp is older than its
// asker's (a request's, or a step's that names it in a Need) stops answering its key and the asker gets a new step, while
// a running one is joined, and an outcome carries the oldest stamp of its step and of every step it needed, a failed one
// included; a step that failed on what a repair brings back (SBuildStepResult::bRepairable) fails what waits for it the same
// way, down a chain and whenever it joined, and answers no later asker of its key, while one that failed for its own reason
// goes on answering; a step that returns Need runs again once the steps it named are built, and sees
// their outputs; a fourth Need, or steps that need each other, fail with a cycle error instead of waiting
// forever; a failed or missing input fails its step without another run; cancelling a request cancels its
// step only when nothing else needs it, a running step sees IsCancelled and its inputs nobody else needs go
// too, and cancelling every request, or some, starts none of the steps it cancels; CancelUnstarted cancels what no worker has
// started - a run that waits in the pool among it, which then never starts - and leaves a started step and its request
// alone; a run that ignores its cancel drains: until it
// has returned no new step of its key runs beside it, it holds its place under the limit, and a wait until nothing runs
// waits for it; a run that no worker has started gives its place under the limit to a more urgent step that the pool would
// start before it, and goes to the pool again when its step is raised (neither with jobs::ECommitOrder::Sequence), and is
// never stopped for a more urgent one once it has started; what is handed to the pool while it drains runs once the drain
// is over; every
// request's OnComplete runs exactly once, on the owner thread in a Tick, in request order with
// jobs::ECommitOrder::Sequence whatever finishes first; a step whose run the pool discards (a new epoch,
// the module barrier) runs again, never beside its first run, and its request completes; a scheduler is a
// module-release listener for its whole life, which cancels every request at the barrier's Gate (its owner does
// nothing) and drops the module's callbacks unrun; the steps of an admission class (M9c decision 17: a tool's, the serial
// class) run at most its limit at once, queued ones in (priority, sequence) order beside steps of other classes, and a
// cancelled running one holds its place until it returns while a cancelled queued one never starts, and an admitted one runs
// ahead of the pool's Normal work, so an Escalated step of its class does not wait behind that work too; the resolver sees the
// priority it resolves a step for; and a random
// graph of steps under random delays
// always completes with the outputs a sequential build gives - an owner that waits by pumping never
// deadlocks.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#include "TestProcess.h"

#include "Assets/BuildScheduler.h"
#include "Jobs/WorkerPool.h"
#include "Platform/ModuleRelease.h"

using namespace frt;
using namespace frt::assets;


namespace
{
constexpr double TestTimeoutSeconds = 60.0;
// A condition only a worker changes (a step reached its gate) is polled for, not pumped for: the pool
// wakes a pump for completions, not for what a running step does.
constexpr std::chrono::milliseconds WorkerTimeout = std::chrono::seconds(60);

using FFakeStep = std::function<SBuildStepResult(CBuildStepContext&)>;

SBuildStep MakeStep (FStringView Key, FFakeStep Step)
{
	return SBuildStep { FString(Key), [Step = std::move(Step)] (CBuildStepContext& Context) { return Step(Context); } };
}


// Fake steps by key, for the resolver; filled before the scheduler runs, read on the owner thread only. A key's stamp
// (SetStamp, 0 unless set) is the one the resolver's step for it carries from then on, as a plan made at that revision.
class CFakeSteps
{
public:
	void Add (FStringView Key, FFakeStep Step) { Steps[FString(Key)] = std::move(Step); }

	void SetStamp (FStringView Key, uint64 Stamp) { Stamps[FString(Key)] = Stamp; }

	[[nodiscard]] uint32 GetResolveCount (FStringView Key) const
	{
		const auto it = Resolves.find(FString(Key));
		return it != Resolves.end() ? it->second : 0u;
	}

	FBuildStepResolver MakeResolver ()
	{
		return [this] (FStringView Key) -> std::optional<SBuildStep>
		{
			const auto it = Steps.find(FString(Key));
			if (it == Steps.end())
			{
				return std::nullopt;
			}
			++Resolves[FString(Key)];
			SBuildStep step = MakeStep(Key, it->second);
			const auto stamp = Stamps.find(FString(Key));
			step.Stamp = stamp != Stamps.end() ? stamp->second : 0u;
			return step;
		};
	}

private:
	std::map<FString, FFakeStep> Steps;
	std::map<FString, uint64> Stamps;
	std::map<FString, uint32> Resolves;
};


// What ran, in the order it started, from any thread.
class CRunLog
{
public:
	void Add (FStringView Key)
	{
		const std::lock_guard lock(Mutex);
		Runs.emplace_back(Key);
	}

	[[nodiscard]] std::vector<FString> Get () const
	{
		const std::lock_guard lock(Mutex);
		return Runs;
	}

	[[nodiscard]] size_t Count (FStringView Key) const
	{
		const std::lock_guard lock(Mutex);
		return static_cast<size_t>(std::count(Runs.begin(), Runs.end(), Key));
	}

private:
	mutable std::mutex Mutex;
	std::vector<FString> Runs;
};


// Opened once by the test; a step waits on it. Declared before the pool, so it outlives the work.
struct SGate
{
	std::atomic<bool> bOpen = false;
	std::atomic<bool> bReached = false;

	void Open () { bOpen.store(true); }

	// Returns once the gate opens or the step is cancelled (or a minute passes: a broken test ends).
	void Wait ()
	{
		bReached.store(true);
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		while (!bOpen.load() && !CBuildStepContext::IsCancelled() && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::microseconds(100));
		}
	}
};


// A step that waits for Gate, then succeeds with its key's bytes.
FFakeStep GatedStep (SGate& Gate, CRunLog& Log)
{
	return [&Gate, &Log] (CBuildStepContext& Context)
	{
		Log.Add(Context.GetKey());
		Gate.Wait();
		return SBuildStepResult::Success(std::vector<uint8>(Context.GetKey().begin(), Context.GetKey().end()));
	};
}

// A step that logs and succeeds with its key's bytes.
FFakeStep QuickStep (CRunLog& Log)
{
	return [&Log] (CBuildStepContext& Context)
	{
		Log.Add(Context.GetKey());
		return SBuildStepResult::Success(std::vector<uint8>(Context.GetKey().begin(), Context.GetKey().end()));
	};
}

std::vector<uint8> Bytes (FStringView Text)
{
	return std::vector<uint8>(Text.begin(), Text.end());
}

bool AnyContains (const std::vector<FString>& Lines, FStringView Text)
{
	return std::any_of(Lines.begin(), Lines.end(), [&] (const FString& Line) { return Line.Contains(Text); });
}

FString Join (const std::vector<FString>& Lines)
{
	FString text;
	for (const FString& line : Lines)
	{
		text.AppendFormat("{}{}", text.IsEmpty() ? "" : " | ", line);
	}
	return text;
}


// Every outcome a test's requests got, in the order their OnComplete ran.
struct SOutcomes
{
	std::vector<SBuildOutcome> List;

	FBuildCompletion Collect ()
	{
		return [this] (const SBuildOutcome& Outcome) { List.push_back(Outcome); };
	}

	[[nodiscard]] const SBuildOutcome* Find (uint64 Request) const
	{
		for (const SBuildOutcome& outcome : List)
		{
			if (outcome.Request == Request)
			{
				return &outcome;
			}
		}
		return nullptr;
	}
};


// Counts its destruction (not a moved-from husk's): captured by a callable, it tells when that callable went.
struct SDestroyed
{
	std::shared_ptr<std::atomic<int>> Count = std::make_shared<std::atomic<int>>(0);
	SDestroyed () = default;

	SDestroyed (SDestroyed&& Other) noexcept
		: Count(std::move(Other.Count))
	{}

	SDestroyed& operator= (SDestroyed&&) = delete;

	~SDestroyed ()
	{
		if (Count)
		{
			++*Count;
		}
	}
};


// Pumps Scheduler in short rounds until Done (60 s at most): for what a worker does only after the owner's pump let it (a
// restart reaching its gate), which no completion announces to wake PumpUntil.
template <typename FDone>
bool PumpInShortRoundsUntil (CBuildScheduler& Scheduler, FDone Done)
{
	const auto deadline = std::chrono::steady_clock::now() + WorkerTimeout;
	while (!Done() && std::chrono::steady_clock::now() < deadline)
	{
		(void)Scheduler.PumpUntil(Done, 0.005);
	}
	return Done();
}

jobs::SWorkerPoolDesc Threads (uint32 Count)
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = Count;
	return desc;
}
}


TEST(BuildSchedulerTest, ARequestRunsItsStepOnAWorkerAndCommitsOnTheOwnerThread)
{
	jobs::CWorkerPool pool(Threads(2));
	CBuildScheduler scheduler(pool);
	std::atomic<bool> bOnWorker = false;
	const std::thread::id owner = std::this_thread::get_id();
	std::optional<SBuildOutcome> result;
	std::thread::id callbackThread;

	const uint64 request = scheduler.Request(MakeStep("A", [&] (CBuildStepContext& Context)
	{
		bOnWorker.store(jobs::CWorkerPool::IsWorkerThread());
		EXPECT_EQ(Context.GetRestartCount(), 0u);
		return SBuildStepResult::Success(Bytes("output"));
	}), EBuildPriority::Visible, [&] (const SBuildOutcome& Outcome)
	{
		result = Outcome;
		callbackThread = std::this_thread::get_id();
	});
	EXPECT_EQ(request, 1u);
	EXPECT_FALSE(result.has_value());   // never inside Request

	ASSERT_TRUE(scheduler.PumpUntil([&] { return result.has_value(); }, TestTimeoutSeconds));
	EXPECT_TRUE(bOnWorker.load());
	EXPECT_EQ(callbackThread, owner);
	EXPECT_EQ(result->Request, request);
	EXPECT_EQ(result->Key, "A");
	EXPECT_EQ(result->Outcome, EBuildOutcome::Succeeded);
	ASSERT_NE(result->Output, nullptr);
	EXPECT_EQ(*result->Output, Bytes("output"));
	EXPECT_EQ(result->Restarts, 0u);
	EXPECT_TRUE(scheduler.IsIdle());
	const SBuildSchedulerStats stats = scheduler.GetStats();
	EXPECT_EQ(stats.Requests, 1u);
	EXPECT_EQ(stats.Runs, 1u);
	EXPECT_EQ(stats.Succeeded, 1u);
	EXPECT_EQ(stats.Committed, 1u);
}

TEST(BuildSchedulerTest, StepsStartInPriorityThenSequenceOrder)
{
	SGate gate;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 1u;
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;

	scheduler.Request(MakeStep("Block", GatedStep(gate, log)), EBuildPriority::Escalated, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return gate.bReached.load(); }, WorkerTimeout));
	scheduler.Request(MakeStep("c1", QuickStep(log)), EBuildPriority::Cook, outcomes.Collect());
	scheduler.Request(MakeStep("b1", QuickStep(log)), EBuildPriority::Background, outcomes.Collect());
	scheduler.Request(MakeStep("v1", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	scheduler.Request(MakeStep("e1", QuickStep(log)), EBuildPriority::Escalated, outcomes.Collect());
	scheduler.Request(MakeStep("b2", QuickStep(log)), EBuildPriority::Background, outcomes.Collect());
	scheduler.Request(MakeStep("v2", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	EXPECT_EQ(scheduler.GetStats().Queued, 6u);

	gate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 7u; }, TestTimeoutSeconds));
	EXPECT_EQ(log.Get(), (std::vector<FString> { "Block", "e1", "v1", "v2", "b1", "b2", "c1" }));
}

TEST(BuildSchedulerTest, EscalateMovesAQueuedRequestAheadWithWhatItNeeds)
{
	SGate gate;
	CRunLog log;
	CFakeSteps steps;
	steps.Add("x.input", QuickStep(log));
	jobs::CWorkerPool pool(Threads(1));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 1u;
	CBuildScheduler scheduler(pool, steps.MakeResolver(), desc);
	SOutcomes outcomes;

	scheduler.Request(MakeStep("Block", GatedStep(gate, log)), EBuildPriority::Escalated, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return gate.bReached.load(); }, WorkerTimeout));
	const uint64 x = scheduler.Request(MakeStep("x", [&log] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		return Context.FindInput("x.input") ? SBuildStepResult::Success() : SBuildStepResult::Need({ "x.input" });
	}), EBuildPriority::Background, outcomes.Collect());
	scheduler.Request(MakeStep("y", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	scheduler.Request(MakeStep("z", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	EXPECT_TRUE(scheduler.Escalate(x, EBuildPriority::Escalated));
	EXPECT_FALSE(scheduler.Escalate(12345u, EBuildPriority::Escalated));

	gate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 4u; }, TestTimeoutSeconds));
	// x first; its input inherits its urgency and goes before y and z too; then x again.
	EXPECT_EQ(log.Get(), (std::vector<FString> { "Block", "x", "x.input", "x", "y", "z" }));
}

TEST(BuildSchedulerTest, TwoRequestsForOneKeyShareOneRun)
{
	SGate gate;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(2));
	CBuildScheduler scheduler(pool);
	SOutcomes outcomes;

	const uint64 first =
		scheduler.Request(MakeStep("Shared", GatedStep(gate, log)), EBuildPriority::Background, outcomes.Collect());
	const uint64 second =
		scheduler.Request(MakeStep("Shared", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	gate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));

	EXPECT_EQ(log.Count("Shared"), 1u);
	const SBuildOutcome* a = outcomes.Find(first);
	const SBuildOutcome* b = outcomes.Find(second);
	ASSERT_TRUE(a && b);
	EXPECT_EQ(a->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(b->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(a->Output, b->Output);   // the same output, shared
	EXPECT_EQ(scheduler.GetStats().StepsCreated, 1u);

	// Once nothing holds it, the step is gone: a new request runs it anew.
	EXPECT_FALSE(scheduler.FindStepState("Shared").has_value());
	scheduler.Request(MakeStep("Shared", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 3u; }, TestTimeoutSeconds));
	EXPECT_EQ(log.Count("Shared"), 2u);
}

TEST(BuildSchedulerTest, AFinishedStepDetachedFromItsKeyRunsAnewForTheNextRequestWhileItsHolderKeepsItsOutput)
{
	SGate holderGate;
	SGate secondUpGate;
	CRunLog log;
	std::atomic<uint32> upRuns = 0u;
	CFakeSteps steps;
	// Up answers with how often it ran ("up1", "up2"); its second run waits for secondUpGate.
	steps.Add("Up", [&] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		const uint32 run = upRuns.fetch_add(1u) + 1u;
		if (run == 2u)
		{
			secondUpGate.Wait();
		}
		return SBuildStepResult::Success(Bytes(FString::Format("up{}", run).View()));
	});
	// Holder needs Up, then waits for holderGate with Up's output in hand: its needs hold Up's finished step meanwhile.
	steps.Add("Holder", [&] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		const std::vector<uint8>* up = Context.FindInput("Up");
		if (up == nullptr)
		{
			return SBuildStepResult::Need({ "Up" });
		}
		holderGate.Wait();
		return SBuildStepResult::Success(*up);
	});
	jobs::CWorkerPool pool(Threads(3));
	CBuildScheduler scheduler(pool, steps.MakeResolver());
	SOutcomes outcomes;

	const uint64 holder = scheduler.Request("Holder", EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(PumpInShortRoundsUntil(scheduler, [&] { return holderGate.bReached.load(); }));
	EXPECT_EQ(scheduler.FindStepState("Up"), EBuildStepState::Succeeded) << "held by the holder's needs";

	EXPECT_FALSE(scheduler.DetachFinished("Holder")) << "still running";
	EXPECT_FALSE(scheduler.DetachFinished("Nothing"));
	EXPECT_TRUE(scheduler.DetachFinished("Up"));
	EXPECT_FALSE(scheduler.FindStepState("Up").has_value());
	EXPECT_FALSE(scheduler.DetachFinished("Up")) << "no step has the key any more";

	// A request for Up now gets a new step - Up's second run, held - not the detached step's output.
	const uint64 second = scheduler.Request("Up", EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return secondUpGate.bReached.load(); }, WorkerTimeout));
	EXPECT_EQ(scheduler.FindStepState("Up"), EBuildStepState::Running);

	// The holder lets go of the detached step, which goes without taking the key from the new one: a request joins that.
	holderGate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.Find(holder) != nullptr; }, TestTimeoutSeconds));
	EXPECT_EQ(scheduler.FindStepState("Up"), EBuildStepState::Running);
	const uint64 third = scheduler.Request("Up", EBuildPriority::Visible, outcomes.Collect());
	secondUpGate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 3u; }, TestTimeoutSeconds));

	const SBuildOutcome* held = outcomes.Find(holder);
	const SBuildOutcome* fresh = outcomes.Find(second);
	const SBuildOutcome* joined = outcomes.Find(third);
	ASSERT_TRUE(held && fresh && joined);
	ASSERT_EQ(held->Outcome, EBuildOutcome::Succeeded) << Join(held->Diagnostics).CStr();
	ASSERT_EQ(fresh->Outcome, EBuildOutcome::Succeeded) << Join(fresh->Diagnostics).CStr();
	ASSERT_EQ(joined->Outcome, EBuildOutcome::Succeeded) << Join(joined->Diagnostics).CStr();
	EXPECT_EQ(*held->Output, Bytes("up1")) << "the detached step's output, which its holder kept";
	EXPECT_EQ(*fresh->Output, Bytes("up2"));
	EXPECT_EQ(joined->Output, fresh->Output) << "the third request shared the new step's run";
	EXPECT_EQ(log.Count("Up"), 2u);
	EXPECT_TRUE(scheduler.IsIdle());
}

// §7.9 "Cancellation" through stamps: a key names a step, not what its plan read. A finished step a holder keeps answers a
// request of its stamp (or of none), but one whose stamp is newer gets a new step from the resolver - the holder keeps the
// old one's output - and a running step is joined whatever the asker's stamp, its outcome saying how old it is.
TEST(BuildSchedulerTest, AFinishedStepOlderThanItsAskerStopsAnsweringItsKeyAndARunningOneIsJoined)
{
	SGate holderGate;
	SGate secondUpGate;
	CRunLog log;
	std::atomic<uint32> upRuns = 0u;
	CFakeSteps steps;
	// Up answers with how often it ran; its second run waits for secondUpGate.
	steps.Add("Up", [&] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		const uint32 run = upRuns.fetch_add(1u) + 1u;
		if (run == 2u)
		{
			secondUpGate.Wait();
		}
		return SBuildStepResult::Success(Bytes(FString::Format("up{}", run).View()));
	});
	// Holder needs Up, then waits for holderGate with Up's output in hand: its needs hold Up's finished step meanwhile.
	steps.Add("Holder", [&] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		const std::vector<uint8>* up = Context.FindInput("Up");
		if (up == nullptr)
		{
			return SBuildStepResult::Need({ "Up" });
		}
		holderGate.Wait();
		return SBuildStepResult::Success(*up);
	});
	steps.SetStamp("Up", 1u);
	steps.SetStamp("Holder", 1u);
	jobs::CWorkerPool pool(Threads(3));
	CBuildScheduler scheduler(pool, steps.MakeResolver());
	SOutcomes outcomes;

	const uint64 holder = scheduler.Request("Holder", EBuildPriority::Visible, outcomes.Collect(), 1u);
	ASSERT_TRUE(PumpInShortRoundsUntil(scheduler, [&] { return holderGate.bReached.load(); }));
	ASSERT_EQ(scheduler.FindStepState("Up"), EBuildStepState::Succeeded) << "held by the holder's needs";
	ASSERT_EQ(steps.GetResolveCount("Up"), 1u);
	const uint64 created = scheduler.GetStats().StepsCreated;

	// Asked with its own stamp, or with none: the finished step answers.
	const uint64 sameStamp = scheduler.Request("Up", EBuildPriority::Visible, outcomes.Collect(), 1u);
	const uint64 noStamp = scheduler.Request("Up", EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil(
		[&] { return outcomes.Find(sameStamp) != nullptr && outcomes.Find(noStamp) != nullptr; }, TestTimeoutSeconds));
	EXPECT_EQ(steps.GetResolveCount("Up"), 1u);
	EXPECT_EQ(scheduler.GetStats().StepsCreated, created);

	// Asked with a newer stamp: a new step, resolved anew (its second run, held), not the finished step's output.
	steps.SetStamp("Up", 2u);
	const uint64 newer = scheduler.Request("Up", EBuildPriority::Visible, outcomes.Collect(), 2u);
	ASSERT_TRUE(test::WaitUntil([&] { return secondUpGate.bReached.load(); }, WorkerTimeout));
	EXPECT_EQ(steps.GetResolveCount("Up"), 2u) << "the resolver was asked again";
	EXPECT_EQ(scheduler.GetStats().StepsCreated, created + 1u);
	EXPECT_EQ(scheduler.FindStepState("Up"), EBuildStepState::Running);

	// A running step is joined whatever the asker's stamp: no second run of the key at once.
	const uint64 newest = scheduler.Request("Up", EBuildPriority::Visible, outcomes.Collect(), 3u);
	EXPECT_EQ(steps.GetResolveCount("Up"), 2u);
	EXPECT_EQ(scheduler.GetStats().StepsCreated, created + 1u);
	secondUpGate.Open();
	holderGate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 5u; }, TestTimeoutSeconds));

	for (const uint64 request : { holder, sameStamp, noStamp, newer, newest })
	{
		const SBuildOutcome* outcome = outcomes.Find(request);
		ASSERT_NE(outcome, nullptr) << request;
		ASSERT_EQ(outcome->Outcome, EBuildOutcome::Succeeded) << Join(outcome->Diagnostics).CStr();
	}
	EXPECT_EQ(*outcomes.Find(holder)->Output, Bytes("up1")) << "the old step's output, which its holder kept";
	EXPECT_EQ(*outcomes.Find(sameStamp)->Output, Bytes("up1"));
	EXPECT_EQ(*outcomes.Find(noStamp)->Output, Bytes("up1"));
	EXPECT_EQ(*outcomes.Find(newer)->Output, Bytes("up2"));
	EXPECT_EQ(outcomes.Find(newest)->Output, outcomes.Find(newer)->Output)
		<< "the newest request shared the new step's run";
	EXPECT_EQ(outcomes.Find(holder)->Stamp, 1u);
	EXPECT_EQ(outcomes.Find(sameStamp)->Stamp, 1u);
	EXPECT_EQ(outcomes.Find(newer)->Stamp, 2u);
	EXPECT_EQ(outcomes.Find(newest)->Stamp, 2u) << "older than its asker's 3: it says so";
	EXPECT_EQ(log.Count("Up"), 2u);
	EXPECT_TRUE(scheduler.IsIdle());
}

// What an outcome rests on: its step's stamp and that of every step it needed, folded when it finishes, a failed input
// included; and a step that names, in a Need, a finished step older than its own plan gets a new one from the resolver.
TEST(BuildSchedulerTest, AnOutcomeCarriesTheOldestStampOfItsStepAndOfEveryStepItNeededFailuresIncluded)
{
	SGate aGate;
	SGate holderGate;
	CRunLog log;
	CFakeSteps steps;
	// A waits for aGate, then succeeds; F fails; B, C and E each need one of them; Holder needs A, then waits for holderGate.
	steps.Add("A", GatedStep(aGate, log));
	steps.Add("F", [&] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		return SBuildStepResult::Failure("F fails");
	});
	const auto needs = [&log] (FStringView Key, SGate* Gate)
	{
		return [&log, NeedKey = FString(Key), Gate] (CBuildStepContext& Context)
		{
			log.Add(Context.GetKey());
			const std::vector<uint8>* input = Context.FindInput(NeedKey);
			if (input == nullptr)
			{
				return SBuildStepResult::Need({ NeedKey });
			}
			if (Gate != nullptr)
			{
				Gate->Wait();
			}
			return SBuildStepResult::Success(*input);
		};
	};
	steps.Add("B", needs("A", nullptr));
	steps.Add("C", needs("F", nullptr));
	steps.Add("E", needs("A", nullptr));
	steps.Add("Holder", needs("A", &holderGate));
	steps.SetStamp("A", 1u);
	steps.SetStamp("F", 1u);
	steps.SetStamp("B", 2u);
	steps.SetStamp("C", 2u);
	steps.SetStamp("E", 2u);
	steps.SetStamp("Holder", 1u);
	jobs::CWorkerPool pool(Threads(3));
	CBuildScheduler scheduler(pool, steps.MakeResolver());
	SOutcomes outcomes;

	// B (2) needs A (1), running when B names it: B rests on A's older plan.
	const uint64 b = scheduler.Request("B", EBuildPriority::Visible, outcomes.Collect(), 2u);
	ASSERT_TRUE(PumpInShortRoundsUntil(scheduler, [&] { return aGate.bReached.load(); }));
	aGate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.Find(b) != nullptr; }, TestTimeoutSeconds));
	ASSERT_EQ(outcomes.Find(b)->Outcome, EBuildOutcome::Succeeded) << Join(outcomes.Find(b)->Diagnostics).CStr();
	EXPECT_EQ(outcomes.Find(b)->Stamp, 1u) << "the oldest plan it rests on: A's";

	// C (2) fails because F (1) failed: the failure rests on F's plan too.
	const uint64 c = scheduler.Request("C", EBuildPriority::Visible, outcomes.Collect(), 2u);
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.Find(c) != nullptr; }, TestTimeoutSeconds));
	ASSERT_EQ(outcomes.Find(c)->Outcome, EBuildOutcome::Failed);
	EXPECT_TRUE(AnyContains(outcomes.Find(c)->Diagnostics, "its input 'F' failed"))
		<< Join(outcomes.Find(c)->Diagnostics).CStr();
	EXPECT_EQ(outcomes.Find(c)->Stamp, 1u) << "a failure through an input rests on that input's plan";

	// Holder (1) needs A, resolved anew at 1, and holds it finished. E (2) names A in a Need: the finished step is older than
	// E's plan, so A is resolved anew, now at 2, and E rests on its own plan alone.
	const uint64 holder = scheduler.Request("Holder", EBuildPriority::Visible, outcomes.Collect(), 1u);
	ASSERT_TRUE(PumpInShortRoundsUntil(scheduler, [&] { return holderGate.bReached.load(); }));
	ASSERT_EQ(scheduler.FindStepState("A"), EBuildStepState::Succeeded) << "held by Holder's needs";
	ASSERT_EQ(steps.GetResolveCount("A"), 2u);
	steps.SetStamp("A", 2u);
	const uint64 e = scheduler.Request("E", EBuildPriority::Visible, outcomes.Collect(), 2u);
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.Find(e) != nullptr; }, TestTimeoutSeconds));
	ASSERT_EQ(outcomes.Find(e)->Outcome, EBuildOutcome::Succeeded) << Join(outcomes.Find(e)->Diagnostics).CStr();
	EXPECT_EQ(steps.GetResolveCount("A"), 3u) << "the resolver was asked again for E";
	EXPECT_EQ(outcomes.Find(e)->Stamp, 2u) << "not the older step Holder holds";
	holderGate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.Find(holder) != nullptr; }, TestTimeoutSeconds));
	ASSERT_EQ(outcomes.Find(holder)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(outcomes.Find(holder)->Stamp, 1u);
	EXPECT_EQ(log.Count("A"), 3u);
	EXPECT_TRUE(scheduler.IsIdle());
}

// A key a step holds is answered by the step it holds, even once a newer asker has detached that one and another answers
// the key: a step that names it again in a later Need (with another key) neither waits for the newer step nor fails with it.
TEST(BuildSchedulerTest, AStepThatNamesAKeyItHoldsAgainKeepsTheStepItHoldsThoughANewerOneAnswersTheKey)
{
	SGate waiterGate;
	SGate secondUpGate;
	CRunLog log;
	std::atomic<uint32> upRuns = 0u;
	CFakeSteps steps;
	// Up's first run succeeds; its second waits for secondUpGate, then fails.
	steps.Add("Up", [&] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		if (upRuns.fetch_add(1u) + 1u == 2u)
		{
			secondUpGate.Wait();
			return SBuildStepResult::Failure("the newer Up fails");
		}
		return SBuildStepResult::Success(Bytes("up1"));
	});
	steps.Add("Y", QuickStep(log));
	// Waiter needs Up; holding it, waits for waiterGate, then names Up again with Y; with both, it succeeds with Up's output.
	std::atomic<uint32> waiterRuns = 0u;
	steps.Add("Waiter", [&] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		const uint32 run = waiterRuns.fetch_add(1u) + 1u;
		const std::vector<uint8>* up = Context.FindInput("Up");
		if (up == nullptr)
		{
			return SBuildStepResult::Need({ "Up" });
		}
		if (Context.FindInput("Y") == nullptr)
		{
			if (run == 2u)
			{
				waiterGate.Wait();
			}
			return SBuildStepResult::Need({ "Up", "Y" });
		}
		return SBuildStepResult::Success(*up);
	});
	steps.SetStamp("Up", 1u);
	steps.SetStamp("Y", 1u);
	steps.SetStamp("Waiter", 1u);
	jobs::CWorkerPool pool(Threads(3));
	CBuildScheduler scheduler(pool, steps.MakeResolver());
	SOutcomes outcomes;

	const uint64 waiter = scheduler.Request("Waiter", EBuildPriority::Visible, outcomes.Collect(), 1u);
	ASSERT_TRUE(PumpInShortRoundsUntil(scheduler, [&] { return waiterGate.bReached.load(); }));
	ASSERT_EQ(scheduler.FindStepState("Up"), EBuildStepState::Succeeded) << "held by Waiter's needs";

	// A newer asker detaches the finished Up from its key and gets a new step, which waits (and will fail).
	steps.SetStamp("Up", 2u);
	const uint64 newer = scheduler.Request("Up", EBuildPriority::Visible, outcomes.Collect(), 2u);
	ASSERT_TRUE(test::WaitUntil([&] { return secondUpGate.bReached.load(); }, WorkerTimeout));
	ASSERT_EQ(steps.GetResolveCount("Up"), 2u);

	// Waiter names Up again, with Y: it keeps the Up it holds, so it runs again once Y is built, before the newer Up ends.
	waiterGate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.Find(waiter) != nullptr; }, TestTimeoutSeconds))
		<< "Waiter waits for the newer Up";
	ASSERT_EQ(outcomes.Find(waiter)->Outcome, EBuildOutcome::Succeeded)
		<< Join(outcomes.Find(waiter)->Diagnostics).CStr();
	EXPECT_EQ(*outcomes.Find(waiter)->Output, Bytes("up1")) << "the Up it held";
	EXPECT_EQ(outcomes.Find(waiter)->Stamp, 1u);
	EXPECT_EQ(scheduler.FindStepState("Up"), EBuildStepState::Running) << "the newer Up still runs";

	secondUpGate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.Find(newer) != nullptr; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.Find(newer)->Outcome, EBuildOutcome::Failed);
	EXPECT_EQ(log.Count("Up"), 2u);
	EXPECT_EQ(log.Count("Waiter"), 3u);
	EXPECT_TRUE(scheduler.IsIdle());
}

TEST(BuildSchedulerTest, AStepThatNeedsInputsRunsAgainWithTheirOutputs)
{
	CRunLog log;
	CFakeSteps steps;
	// A needs B and C; B needs D. Each succeeds with its inputs' outputs and its own key appended.
	const auto composite = [&log] (std::vector<FString> Needs)
	{
		return [&log, Needs] (CBuildStepContext& Context)
		{
			log.Add(Context.GetKey());
			std::vector<uint8> output;
			std::vector<FString> missing;
			for (const FString& need : Needs)
			{
				if (const std::vector<uint8>* input = Context.FindInput(need))
				{
					output.insert(output.end(), input->begin(), input->end());
				}
				else
				{
					missing.push_back(need);
				}
			}
			if (!missing.empty())
			{
				return SBuildStepResult::Need(missing);
			}
			output.insert(output.end(), Context.GetKey().begin(), Context.GetKey().end());
			return SBuildStepResult::Success(output);
		};
	};
	steps.Add("A", composite({ "B", "C" }));
	steps.Add("B", composite({ "D" }));
	steps.Add("C", composite({}));
	steps.Add("D", composite({}));
	jobs::CWorkerPool pool(Threads(3));
	CBuildScheduler scheduler(pool, steps.MakeResolver());
	SOutcomes outcomes;

	const uint64 request = scheduler.Request("A", EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 1u; }, TestTimeoutSeconds));
	const SBuildOutcome& outcome = outcomes.List[0];
	EXPECT_EQ(outcome.Request, request);
	ASSERT_EQ(outcome.Outcome, EBuildOutcome::Succeeded) << Join(outcome.Diagnostics).CStr();
	EXPECT_EQ(*outcome.Output, Bytes("DBCA"));
	EXPECT_EQ(outcome.Restarts, 1u);
	EXPECT_EQ(log.Count("A"), 2u);
	EXPECT_EQ(log.Count("B"), 2u);
	EXPECT_EQ(log.Count("C"), 1u);
	EXPECT_EQ(log.Count("D"), 1u);
	EXPECT_EQ(scheduler.GetStats().Restarts, 2u);
	// The inputs went with the step that needed them.
	EXPECT_TRUE(scheduler.IsIdle());
}

TEST(BuildSchedulerTest, AFourthNeedFailsTheStepAsACycle)
{
	CRunLog log;
	CFakeSteps steps;
	for (uint32 i = 0u; i < 10u; ++i)
	{
		steps.Add(FString::Format("G{}", i), QuickStep(log));
	}
	// Discovers a new input on every run, forever.
	steps.Add("Greedy", [&log] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		return SBuildStepResult::Need({ FString::Format("G{}", Context.GetRestartCount()) });
	});
	jobs::CWorkerPool pool(Threads(2));
	CBuildScheduler scheduler(pool, steps.MakeResolver());
	SOutcomes outcomes;

	scheduler.Request("Greedy", EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 1u; }, TestTimeoutSeconds));
	const SBuildOutcome& outcome = outcomes.List[0];
	EXPECT_EQ(outcome.Outcome, EBuildOutcome::Failed);
	EXPECT_TRUE(AnyContains(outcome.Diagnostics, "cycle")) << Join(outcome.Diagnostics).CStr();
	EXPECT_TRUE(AnyContains(outcome.Diagnostics, "after 3 restarts")) << Join(outcome.Diagnostics).CStr();
	EXPECT_EQ(outcome.Restarts, MaxBuildStepRestarts);
	EXPECT_EQ(log.Count("Greedy"), MaxBuildStepRestarts + 1u);
	EXPECT_EQ(log.Count("G3"), 0u);
	EXPECT_TRUE(scheduler.IsIdle());
}

TEST(BuildSchedulerTest, StepsThatNeedEachOtherFailWithACycleInsteadOfWaiting)
{
	CRunLog log;
	CFakeSteps steps;
	const auto needs = [&log] (FStringView Need)
	{
		return [&log, need = FString(Need)] (CBuildStepContext& Context)
		{
			log.Add(Context.GetKey());
			return Context.FindInput(need) ? SBuildStepResult::Success() : SBuildStepResult::Need({ need });
		};
	};
	steps.Add("A", needs("B"));
	steps.Add("B", needs("C"));
	steps.Add("C", needs("A"));
	steps.Add("Self", needs("Self"));
	jobs::CWorkerPool pool(Threads(2));
	CBuildScheduler scheduler(pool, steps.MakeResolver());
	SOutcomes outcomes;

	const uint64 loop = scheduler.Request("A", EBuildPriority::Visible, outcomes.Collect());
	const uint64 self = scheduler.Request("Self", EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));

	const SBuildOutcome* a = outcomes.Find(loop);
	ASSERT_NE(a, nullptr);
	EXPECT_EQ(a->Outcome, EBuildOutcome::Failed);
	// C closes the loop and fails with it; B and A fail because their input did.
	EXPECT_TRUE(AnyContains(a->Diagnostics, "its input 'B' failed")) << Join(a->Diagnostics).CStr();
	const SBuildOutcome* s = outcomes.Find(self);
	ASSERT_NE(s, nullptr);
	EXPECT_EQ(s->Outcome, EBuildOutcome::Failed);
	EXPECT_TRUE(AnyContains(s->Diagnostics, "cycle: Self -> Self")) << Join(s->Diagnostics).CStr();
	EXPECT_TRUE(scheduler.IsIdle());

	// Asked for directly, the step that closes the loop names it.
	SOutcomes direct;
	scheduler.Request("C", EBuildPriority::Visible, direct.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return direct.List.size() == 1u; }, TestTimeoutSeconds));
	EXPECT_TRUE(AnyContains(direct.List[0].Diagnostics, "its input 'A' failed"))
		<< Join(direct.List[0].Diagnostics).CStr();
	EXPECT_EQ(log.Count("A"), 2u);   // once for each request of the loop
}

TEST(BuildSchedulerTest, ACycleErrorNamesTheLoop)
{
	CFakeSteps steps;
	steps.Add("P", [] (CBuildStepContext& Context)
	{
		return Context.FindInput("Q") ? SBuildStepResult::Success() : SBuildStepResult::Need({ "Q" });
	});
	steps.Add("Q", [] (CBuildStepContext& Context)
	{
		return Context.FindInput("P") ? SBuildStepResult::Success() : SBuildStepResult::Need({ "P" });
	});
	jobs::CWorkerPool pool(Threads(1));
	CBuildScheduler scheduler(pool, steps.MakeResolver());
	SOutcomes outcomes;
	// Q's own request sees the cycle error Q got when it named P, which waits for Q.
	scheduler.Request("P", EBuildPriority::Visible, outcomes.Collect());
	const uint64 q = scheduler.Request("Q", EBuildPriority::Background, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
	const SBuildOutcome* outcome = outcomes.Find(q);
	ASSERT_NE(outcome, nullptr);
	EXPECT_EQ(outcome->Outcome, EBuildOutcome::Failed);
	EXPECT_TRUE(AnyContains(outcome->Diagnostics, "cycle: Q -> P -> Q")) << Join(outcome->Diagnostics).CStr();
}

TEST(BuildSchedulerTest, AFailedOrMissingInputFailsTheStepWithoutAnotherRun)
{
	CRunLog log;
	CFakeSteps steps;
	steps.Add("Bad", [&log] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		return SBuildStepResult::Failure("broken source");
	});
	steps.Add("NeedsBad", [&log] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		return SBuildStepResult::Need({ "Bad" });
	});
	steps.Add("NeedsMissing", [&log] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		return SBuildStepResult::Need({ "Missing" });
	});
	steps.Add("NeedsNothing", [] (CBuildStepContext&) { return SBuildStepResult::Need({}); });
	jobs::CWorkerPool pool(Threads(2));
	CBuildScheduler scheduler(pool, steps.MakeResolver());
	SOutcomes outcomes;

	const uint64 bad = scheduler.Request("NeedsBad", EBuildPriority::Visible, outcomes.Collect());
	const uint64 missing = scheduler.Request("NeedsMissing", EBuildPriority::Visible, outcomes.Collect());
	const uint64 nothing = scheduler.Request("NeedsNothing", EBuildPriority::Visible, outcomes.Collect());
	const uint64 unknown = scheduler.Request("Unknown", EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 4u; }, TestTimeoutSeconds));

	EXPECT_EQ(outcomes.Find(bad)->Outcome, EBuildOutcome::Failed);
	EXPECT_TRUE(AnyContains(outcomes.Find(bad)->Diagnostics, "its input 'Bad' failed"))
		<< Join(outcomes.Find(bad)->Diagnostics).CStr();
	EXPECT_EQ(log.Count("NeedsBad"), 1u);
	EXPECT_EQ(log.Count("Bad"), 1u);
	EXPECT_EQ(outcomes.Find(missing)->Outcome, EBuildOutcome::Failed);
	EXPECT_TRUE(AnyContains(outcomes.Find(missing)->Diagnostics, "needs 'Missing', and there is no build step for it"));
	EXPECT_EQ(outcomes.Find(nothing)->Outcome, EBuildOutcome::Failed);
	EXPECT_TRUE(AnyContains(outcomes.Find(nothing)->Diagnostics, "named none"));
	EXPECT_EQ(outcomes.Find(unknown)->Outcome, EBuildOutcome::Failed);
	EXPECT_EQ(outcomes.Find(unknown)->Key, "Unknown");
	EXPECT_TRUE(AnyContains(outcomes.Find(unknown)->Diagnostics, "no build step for 'Unknown'"));

	// A failed step's own diagnostics reach its request.
	SOutcomes direct;
	scheduler.Request("Bad", EBuildPriority::Visible, direct.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return direct.List.size() == 1u; }, TestTimeoutSeconds));
	EXPECT_EQ(direct.List[0].Diagnostics, std::vector<FString> { "broken source" });
}

TEST(BuildSchedulerTest, CancellingAQueuedRequestDropsItsStep)
{
	SGate gate;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 1u;
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;

	const uint64 block =
		scheduler.Request(MakeStep("Block", GatedStep(gate, log)), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return gate.bReached.load(); }, WorkerTimeout));
	const uint64 queued =
		scheduler.Request(MakeStep("Queued", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	EXPECT_EQ(scheduler.FindStepState("Queued"), EBuildStepState::Queued);

	EXPECT_TRUE(scheduler.Cancel(queued));
	EXPECT_FALSE(scheduler.Cancel(queued));
	EXPECT_FALSE(scheduler.FindStepState("Queued").has_value());
	EXPECT_TRUE(outcomes.List.empty());   // committed in a Tick, not inside Cancel
	scheduler.Tick();
	ASSERT_EQ(outcomes.List.size(), 1u);
	EXPECT_EQ(outcomes.List[0].Request, queued);
	EXPECT_EQ(outcomes.List[0].Key, "Queued");
	EXPECT_EQ(outcomes.List[0].Outcome, EBuildOutcome::Cancelled);

	gate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.Find(block) != nullptr; }, TestTimeoutSeconds));
	EXPECT_EQ(log.Count("Queued"), 0u);
	EXPECT_EQ(scheduler.GetStats().Cancelled, 1u);
}

TEST(BuildSchedulerTest, CancellingARunningRequestCancelsItsStepAndARequestAfterRunsAnew)
{
	std::atomic<bool> bStarted = false;
	std::atomic<bool> bSawCancel = false;
	std::atomic<uint32> runs = 0u;
	CFakeSteps steps;
	steps.Add("Long", [&] (CBuildStepContext&)
	{
		if (runs.fetch_add(1u) > 0u)
		{
			return SBuildStepResult::Success(Bytes("second"));
		}
		bStarted.store(true);
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		while (!CBuildStepContext::IsCancelled() && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::yield();
		}
		bSawCancel.store(CBuildStepContext::IsCancelled());
		return SBuildStepResult::Success(Bytes("first"));
	});
	jobs::CWorkerPool pool(Threads(2));
	CBuildScheduler scheduler(pool, steps.MakeResolver());
	SOutcomes outcomes;

	const uint64 first = scheduler.Request("Long", EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return bStarted.load(); }, WorkerTimeout));
	EXPECT_EQ(scheduler.FindStepState("Long"), EBuildStepState::Running);
	EXPECT_TRUE(scheduler.Cancel(first));
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 1u; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.List[0].Outcome, EBuildOutcome::Cancelled);
	EXPECT_EQ(outcomes.List[0].Output, nullptr);
	EXPECT_TRUE(test::WaitUntil([&] { return bSawCancel.load(); }));

	const uint64 second = scheduler.Request("Long", EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.Find(second)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(*outcomes.Find(second)->Output, Bytes("second"));
}

// §16.2 M6: "cancelling one of two requests for a shared asset leaves it loading and never Failed".
TEST(BuildSchedulerTest, CancellingOneOfTwoRequestsForAStepLeavesItRunning)
{
	SGate gate;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(2));
	CBuildScheduler scheduler(pool);
	SOutcomes outcomes;

	const uint64 first =
		scheduler.Request(MakeStep("Shared", GatedStep(gate, log)), EBuildPriority::Visible, outcomes.Collect());
	const uint64 second =
		scheduler.Request(MakeStep("Shared", GatedStep(gate, log)), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return gate.bReached.load(); }, WorkerTimeout));
	EXPECT_TRUE(scheduler.Cancel(first));
	EXPECT_EQ(scheduler.FindStepState("Shared"), EBuildStepState::Running);
	gate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.Find(first)->Outcome, EBuildOutcome::Cancelled);
	EXPECT_EQ(outcomes.Find(second)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(log.Count("Shared"), 1u);
	EXPECT_EQ(scheduler.GetStats().Cancelled, 0u);
}

TEST(BuildSchedulerTest, CancellingARequestReleasesTheInputsNothingElseNeeds)
{
	SGate gate;
	CRunLog log;
	CFakeSteps steps;
	steps.Add("Own", GatedStep(gate, log));
	steps.Add("Common", GatedStep(gate, log));
	steps.Add("Top", [&log] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		return Context.FindInput("Own") ? SBuildStepResult::Success() : SBuildStepResult::Need({ "Own", "Common" });
	});
	jobs::CWorkerPool pool(Threads(3));
	CBuildScheduler scheduler(pool, steps.MakeResolver());
	SOutcomes outcomes;

	const uint64 top = scheduler.Request("Top", EBuildPriority::Visible, outcomes.Collect());
	const uint64 common = scheduler.Request("Common", EBuildPriority::Background, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil(
		[&] { return scheduler.FindStepState("Top") == EBuildStepState::WaitingForInputs; }, TestTimeoutSeconds));
	EXPECT_TRUE(scheduler.Cancel(top));
	EXPECT_FALSE(scheduler.FindStepState("Top").has_value());
	EXPECT_FALSE(scheduler.FindStepState("Own").has_value());     // needed by Top alone: cancelled
	EXPECT_TRUE(scheduler.FindStepState("Common").has_value());   // its own request still wants it

	gate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.Find(top)->Outcome, EBuildOutcome::Cancelled);
	EXPECT_EQ(outcomes.Find(common)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(log.Count("Top"), 1u);
	EXPECT_TRUE(scheduler.IsIdle());
}

// A failure over something a repair brings back (a stored input gone behind a step that says it is there) is no answer to
// who asks next: with the failed steps held by requests that wait their turn (sequence order), a request made after the
// failure gets new steps all the way down and succeeds, while every request that waited - for the step itself, for one that
// needs it, for one two needs away - fails, told that a repair may mend it. A failure of the step's own goes on answering its
// key: the later request fails on it at once, nothing runs again, and nobody is told of a repair.
TEST(BuildSchedulerTest, AStepThatFailedOnWhatARepairBringsBackAnswersNoLaterAskerAndItsWaitersFailTheSameWay)
{
	for (const bool bRepairable : { true, false })
	{
		SCOPED_TRACE(bRepairable ? "a failure a repair mends" : "a failure of its own");
		SGate longGate;
		SGate upGate;
		CRunLog log;
		std::atomic<uint32> upRuns = 0u;
		CFakeSteps steps;
		steps.Add("Long", GatedStep(longGate, log));
		// Up's first run waits for upGate and fails; a second one succeeds.
		steps.Add("Up", [&] (CBuildStepContext& Context)
		{
			log.Add(Context.GetKey());
			if (upRuns.fetch_add(1u) == 0u)
			{
				upGate.Wait();
				SBuildStepResult result = SBuildStepResult::Failure("up is torn");
				result.bRepairable = bRepairable;
				return result;
			}
			return SBuildStepResult::Success(Bytes("up"));
		});
		for (const auto& [key, needed] : {
			std::pair { FStringView("Mid"), FStringView("Up") },
			std::pair { FStringView("Top"), FStringView("Mid") },
			std::pair { FStringView("Late"), FStringView("Mid") }
		})
		{
			steps.Add(key, [&log, need = FString(needed)] (CBuildStepContext& Context)
			{
				log.Add(Context.GetKey());
				const std::vector<uint8>* const input = Context.FindInput(need);
				return input != nullptr ? SBuildStepResult::Success(*input) : SBuildStepResult::Need({ need });
			});
		}
		jobs::CWorkerPool pool(Threads(3));
		SBuildSchedulerDesc desc;
		desc.CommitOrder = jobs::ECommitOrder::Sequence;
		CBuildScheduler scheduler(pool, steps.MakeResolver(), desc);
		SOutcomes outcomes;

		// Long holds every commit back, so the failed steps stay with the requests that wait for their turn.
		const uint64 longest = scheduler.Request("Long", EBuildPriority::Visible, outcomes.Collect());
		const uint64 top = scheduler.Request("Top", EBuildPriority::Visible, outcomes.Collect());
		const uint64 mid = scheduler.Request("Mid", EBuildPriority::Visible, outcomes.Collect());
		ASSERT_TRUE(PumpInShortRoundsUntil(scheduler, [&]
		{
			return upGate.bReached.load() && scheduler.FindStepState("Top") == EBuildStepState::WaitingForInputs
				&& scheduler.FindStepState("Mid") == EBuildStepState::WaitingForInputs;
		}));
		const uint64 up = scheduler.Request("Up", EBuildPriority::Visible, outcomes.Collect());
		upGate.Open();
		ASSERT_TRUE(PumpInShortRoundsUntil(
			scheduler, [&] { return scheduler.FindStepState("Top") == EBuildStepState::Failed; }));
		EXPECT_EQ(scheduler.FindStepState("Mid"), EBuildStepState::Failed);
		EXPECT_EQ(scheduler.FindStepState("Up"), EBuildStepState::Failed);
		EXPECT_TRUE(outcomes.List.empty()) << "all wait for Long's turn";

		// Asked for after the failure: by a need two levels up, and by requests of the failed keys themselves.
		const uint64 late = scheduler.Request("Late", EBuildPriority::Visible, outcomes.Collect());
		const uint64 midAgain = scheduler.Request("Mid", EBuildPriority::Visible, outcomes.Collect());
		const uint64 upAgain = scheduler.Request("Up", EBuildPriority::Visible, outcomes.Collect());
		const EBuildStepState expected = bRepairable ? EBuildStepState::Succeeded : EBuildStepState::Failed;
		EXPECT_TRUE(PumpInShortRoundsUntil(scheduler, [&] { return scheduler.FindStepState("Late") == expected; }));
		longGate.Open();
		ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 7u; }, TestTimeoutSeconds));

		const auto expect =
			[&] (uint64 Request, EBuildOutcome Outcome, bool bExpectRepairable, FStringView Line, const char* Name)
		{
			SCOPED_TRACE(Name);
			const SBuildOutcome* const outcome = outcomes.Find(Request);
			ASSERT_NE(outcome, nullptr);
			EXPECT_EQ(outcome->Outcome, Outcome) << Join(outcome->Diagnostics).CStr();
			EXPECT_EQ(outcome->bRepairable, bExpectRepairable);
			if (Outcome == EBuildOutcome::Failed)
			{
				EXPECT_EQ(outcome->Diagnostics, std::vector<FString> { FString(Line) });
			}
		};
		expect(longest, EBuildOutcome::Succeeded, false, "", "Long");
		expect(top, EBuildOutcome::Failed, bRepairable, "its input 'Mid' failed", "Top");
		expect(mid, EBuildOutcome::Failed, bRepairable, "its input 'Up' failed", "Mid");
		expect(up, EBuildOutcome::Failed, bRepairable, "up is torn", "Up");
		const EBuildOutcome later = bRepairable ? EBuildOutcome::Succeeded : EBuildOutcome::Failed;
		expect(late, later, false, "its input 'Mid' failed", "Late");
		expect(midAgain, later, false, "its input 'Up' failed", "Mid, asked for again");
		expect(upAgain, later, false, "up is torn", "Up, asked for again");
		EXPECT_EQ(log.Count("Up"), bRepairable ? 2u : 1u) << "one new step for the three later askers, or none";
		EXPECT_EQ(steps.GetResolveCount("Up"), bRepairable ? 2u : 1u);
		EXPECT_EQ(steps.GetResolveCount("Mid"), bRepairable ? 2u : 1u);
		EXPECT_EQ(steps.GetResolveCount("Top"), 1u);
		EXPECT_TRUE(scheduler.IsIdle());
	}
}

// One commit order for a host (§7.8): a scheduler takes the pool's unless its desc names one, so a
// deterministic run sets it once, on the pool, for builds and for the work it submits directly.
TEST(BuildSchedulerTest, TheCommitOrderIsThePoolsUnlessTheDescNamesOne)
{
	jobs::CWorkerPool pool(Threads(1));
	EXPECT_EQ(CBuildScheduler(pool).GetCommitOrder(), jobs::ECommitOrder::Completion);
	pool.SetCommitOrder(jobs::ECommitOrder::Sequence);
	EXPECT_EQ(CBuildScheduler(pool).GetCommitOrder(), jobs::ECommitOrder::Sequence);
	SBuildSchedulerDesc desc;
	desc.CommitOrder = jobs::ECommitOrder::Completion;
	EXPECT_EQ(CBuildScheduler(pool, nullptr, desc).GetCommitOrder(), jobs::ECommitOrder::Completion);
}

TEST(BuildSchedulerTest, SequenceOrderCommitsInRequestOrderWhateverFinishesFirst)
{
	for (const jobs::ECommitOrder order : { jobs::ECommitOrder::Sequence, jobs::ECommitOrder::Completion })
	{
		SCOPED_TRACE(order == jobs::ECommitOrder::Sequence ? "Sequence" : "Completion");
		SGate gates[3];
		CRunLog log;
		jobs::CWorkerPool pool(Threads(3));
		SBuildSchedulerDesc desc;
		desc.CommitOrder = order;
		CBuildScheduler scheduler(pool, nullptr, desc);
		std::vector<FString> committed;
		const auto collect = [&committed] (const SBuildOutcome& Outcome) { committed.push_back(Outcome.Key); };

		for (uint32 i = 0u; i < 3u; ++i)
		{
			scheduler.Request(
				MakeStep(FString::Format("{}", i + 1u), GatedStep(gates[i], log)), EBuildPriority::Visible, collect);
		}
		ASSERT_TRUE(test::WaitUntil(
			[&] { return gates[0].bReached && gates[1].bReached && gates[2].bReached; }, WorkerTimeout));
		// They finish last to first, each committed (or not) before the next finishes.
		for (int32 i = 2; i >= 0; --i)
		{
			gates[i].Open();
			ASSERT_TRUE(scheduler.PumpUntil([&]
			{
				return scheduler.FindStepState(FString::Format("{}", i + 1)) == EBuildStepState::Succeeded
					|| !scheduler.FindStepState(FString::Format("{}", i + 1)).has_value();
			}, TestTimeoutSeconds));
			scheduler.Tick();
		}
		ASSERT_TRUE(scheduler.PumpUntil([&] { return committed.size() == 3u; }, TestTimeoutSeconds));
		if (order == jobs::ECommitOrder::Sequence)
		{
			EXPECT_EQ(committed, (std::vector<FString> { "1", "2", "3" }));
		}
		else
		{
			EXPECT_EQ(committed, (std::vector<FString> { "3", "2", "1" }));
		}
	}
}

TEST(BuildSchedulerTest, ACallbackMayMakeAndCancelRequests)
{
	CRunLog log;
	jobs::CWorkerPool pool(Threads(2));
	CBuildScheduler scheduler(pool);
	SOutcomes outcomes;
	uint64 next = 0u;

	scheduler.Request(MakeStep("First", QuickStep(log)), EBuildPriority::Visible, [&] (const SBuildOutcome& Outcome)
	{
		outcomes.List.push_back(Outcome);
		next = scheduler.Request(MakeStep("Next", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
		const uint64 dropped =
			scheduler.Request(MakeStep("Dropped", QuickStep(log)), EBuildPriority::Background, outcomes.Collect());
		EXPECT_TRUE(scheduler.Cancel(dropped));
	});
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 3u; }, TestTimeoutSeconds));
	ASSERT_NE(outcomes.Find(next), nullptr);
	EXPECT_EQ(outcomes.Find(next)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_TRUE(scheduler.IsIdle());
}

TEST(BuildSchedulerTest, PumpUntilEndsWhenNothingIsOpenOrTheTimeRunsOut)
{
	SGate gate;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	CBuildScheduler scheduler(pool);
	EXPECT_FALSE(scheduler.PumpUntil([] { return false; }));   // nothing open: it would never end

	SOutcomes outcomes;
	const uint64 request =
		scheduler.Request(MakeStep("Stuck", GatedStep(gate, log)), EBuildPriority::Visible, outcomes.Collect());
	const auto start = std::chrono::steady_clock::now();
	EXPECT_FALSE(scheduler.PumpUntil([] { return false; }, 0.05));
	EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
	EXPECT_TRUE(scheduler.Cancel(request));
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 1u; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.List[0].Outcome, EBuildOutcome::Cancelled);
}

// CancelAll cancels in request order, so the step the pool holds goes first; when no worker has started it, its place
// under the limit is free at once. That place must not go to the queued step the same call cancels next: the pool could
// start it before its cancel arrives, and at a module barrier's Gate that is the module's code running once more. Nothing
// more reaches the pool, both requests commit Cancelled, and no step runs that was not running. Two arms: the first step
// waits in the pool behind other work (seen failing with an Admit after each cancel: the queued step was submitted), or
// it is on its worker, whose place the cancel does not free.
TEST(BuildSchedulerTest, CancelAllStartsNoneOfTheStepsItCancels)
{
	for (const bool bStarted : { false, true })
	{
		SCOPED_TRACE(bStarted ? "the first step is on its worker" : "the first step waits in the pool");
		SGate busy;
		SGate gate;
		CRunLog log;
		jobs::CWorkerPool pool(Threads(1));
		CBuildScheduler scheduler(pool);
		SOutcomes outcomes;
		if (!bStarted)
		{
			(void)pool.Submit(jobs::EWorkPriority::Normal, jobs::NoCancelGroup, [&busy] { busy.Wait(); });
			ASSERT_TRUE(test::WaitUntil([&] { return busy.bReached.load(); }, WorkerTimeout));
		}
		scheduler.Request(MakeStep("First", GatedStep(gate, log)), EBuildPriority::Visible, outcomes.Collect());
		scheduler.Request(MakeStep("Queued", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
		if (bStarted)
		{
			ASSERT_TRUE(test::WaitUntil([&] { return gate.bReached.load(); }, WorkerTimeout));
		}
		EXPECT_EQ(scheduler.FindStepState("Queued"), EBuildStepState::Queued);
		const uint64 submitted = pool.GetStats().Submitted;

		scheduler.CancelAll();
		EXPECT_EQ(pool.GetStats().Submitted, submitted) << "CancelAll submitted a step it was about to cancel";
		EXPECT_EQ(scheduler.GetStats().Runs, 1u);
		busy.Open();
		ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
		for (const SBuildOutcome& outcome : outcomes.List)
		{
			EXPECT_EQ(outcome.Outcome, EBuildOutcome::Cancelled) << outcome.Key.CStr();
		}
		EXPECT_TRUE(pool.PumpUntil([&] { return pool.IsIdle(); }, TestTimeoutSeconds));
		EXPECT_TRUE(scheduler.IsIdle());
		EXPECT_EQ(log.Count("First"), bStarted ? 1u : 0u);
		EXPECT_EQ(log.Count("Queued"), 0u);
	}
}

TEST(BuildSchedulerTest, CancellingSomeRequestsAtOnceStartsNoStepOfTheOthersBeforeTheNextTick)
{
	SGate busy;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 1u;
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;
	(void)pool.Submit(jobs::EWorkPriority::Normal, jobs::NoCancelGroup, [&busy] { busy.Wait(); });
	ASSERT_TRUE(test::WaitUntil([&] { return busy.bReached.load(); }, WorkerTimeout));
	const uint64 requests[] = {
		scheduler.Request(MakeStep("InPool", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect()),
		scheduler.Request(MakeStep("Queued", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect()),
	};
	const uint64 kept =
		scheduler.Request(MakeStep("Kept", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	const uint64 submitted = pool.GetStats().Submitted;

	scheduler.CancelAll(requests);
	EXPECT_EQ(pool.GetStats().Submitted, submitted);
	EXPECT_EQ(scheduler.FindStepState("Kept"), EBuildStepState::Queued);
	EXPECT_FALSE(scheduler.FindStepState("InPool").has_value() || scheduler.FindStepState("Queued").has_value());
	busy.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 3u; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.Find(kept)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(outcomes.Find(requests[0])->Outcome, EBuildOutcome::Cancelled);
	EXPECT_EQ(outcomes.Find(requests[1])->Outcome, EBuildOutcome::Cancelled);
	EXPECT_EQ(log.Get(), std::vector<FString> { FString("Kept") });
}

// One worker runs a step and the other is busy with something else, so every other step is where a step can be without having
// started: handed to the pool, queued behind its class or the limit, or waiting for an input that is in the pool itself.
// Seen failing with Cancel's Admit after each cancel (it handed Kept to the pool), and with a run in the pool taken for a
// started one (Tool, Shared and Last stayed).
TEST(BuildSchedulerTest, CancelUnstartedLeavesWhatAWorkerRunsAndStartsNothing)
{
	for (const jobs::ECommitOrder order : { jobs::ECommitOrder::Completion, jobs::ECommitOrder::Sequence })
	{
		SCOPED_TRACE(order == jobs::ECommitOrder::Sequence ? "in sequence order" : "as steps finish");
		SGate busy;
		SGate gate;
		CRunLog log;
		CFakeSteps steps;
		steps.Add("Top", [&log] (CBuildStepContext& Context)
		{
			log.Add(Context.GetKey());
			return Context.FindInput("Input") != nullptr
				? SBuildStepResult::Success()
				: SBuildStepResult::Need({ "Input" });
		});
		steps.Add("Input", QuickStep(log));
		jobs::CWorkerPool pool(Threads(2));
		SBuildSchedulerDesc desc;
		desc.MaxInFlight = 5u;
		desc.CommitOrder = order;
		CBuildScheduler scheduler(pool, steps.MakeResolver(), desc);
		SOutcomes outcomes;
		const auto request = [&] (FStringView Key, FFakeStep Step, FStringView Class = {})
		{
			SBuildStep step = MakeStep(Key, std::move(Step));
			step.Admission = SBuildAdmission { FString(Class), 1u };
			return scheduler.Request(std::move(step), EBuildPriority::Visible, outcomes.Collect());
		};
		(void)pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [&busy] { busy.Wait(); });
		ASSERT_TRUE(test::WaitUntil([&] { return busy.bReached.load(); }, WorkerTimeout));
		const uint64 top = scheduler.Request("Top", EBuildPriority::Visible, outcomes.Collect());
		// Top has returned its Need, which waits for a pump, and the worker takes the next step first.
		ASSERT_TRUE(test::WaitUntil([&] { return pool.GetStats().CompletionsWaiting == 1u; }, WorkerTimeout));
		const uint64 started = request("Started", GatedStep(gate, log));
		ASSERT_TRUE(test::WaitUntil([&] { return gate.bReached.load(); }, WorkerTimeout));
		pool.PumpCompletions();
		ASSERT_EQ(scheduler.FindStepState("Top"), EBuildStepState::WaitingForInputs);
		ASSERT_EQ(scheduler.FindStepState("Input"), EBuildStepState::Running);
		const uint64 tool = request("Tool", QuickStep(log), "a tool");
		const uint64 nextTool = request("NextTool", QuickStep(log), "a tool");
		const uint64 shared = request("Shared", QuickStep(log));
		const uint64 sharedToo = request("Shared", QuickStep(log));
		const uint64 last = request("Last", QuickStep(log));
		const uint64 kept = request("Kept", QuickStep(log));
		for (const FStringView key : { FStringView("Tool"), FStringView("Shared"), FStringView("Last") })
		{
			ASSERT_EQ(scheduler.FindStepState(key), EBuildStepState::Running) << "handed to the pool, where it waits";
		}
		ASSERT_EQ(scheduler.FindStepState("NextTool"), EBuildStepState::Queued);
		ASSERT_EQ(scheduler.FindStepState("Kept"), EBuildStepState::Queued);
		ASSERT_EQ(pool.GetStats().Queued, 4u) << "Input, Tool, Shared and Last";
		const uint64 submitted = pool.GetStats().Submitted;

		const uint64 requests[] = { top, started, tool, nextTool, shared, last, 9999u };
		EXPECT_EQ(scheduler.CancelUnstarted(requests), 5u) << "all but the started one and the one nobody made";
		EXPECT_EQ(pool.GetStats().Submitted, submitted)
			<< "a step was handed to the pool between the cancels, or after them";
		EXPECT_EQ(pool.GetStats().Queued, 0u);
		EXPECT_EQ(scheduler.FindStepState("Started"), EBuildStepState::Running);
		for (const FStringView key : {
			FStringView("Top"), FStringView("Input"), FStringView("Tool"), FStringView("NextTool"), FStringView("Last")
		})
		{
			EXPECT_FALSE(scheduler.FindStepState(key).has_value()) << FString(key).CStr();
		}
		EXPECT_EQ(scheduler.FindStepState("Shared"), EBuildStepState::Queued) << "the other request still needs it";
		EXPECT_EQ(scheduler.FindStepState("Kept"), EBuildStepState::Queued);
		EXPECT_EQ(scheduler.GetAdmitted("a tool"), 0u);
		EXPECT_EQ(scheduler.GetStats().Running, 1u);
		EXPECT_EQ(scheduler.CancelUnstarted(requests), 0u) << "each is cancelled or runs";

		gate.Open();
		busy.Open();
		ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 8u; }, TestTimeoutSeconds));
		for (const uint64 done : { started, sharedToo, kept })
		{
			EXPECT_EQ(outcomes.Find(done)->Outcome, EBuildOutcome::Succeeded) << outcomes.Find(done)->Key.CStr();
		}
		for (const uint64 gone : { top, tool, nextTool, shared, last })
		{
			EXPECT_EQ(outcomes.Find(gone)->Outcome, EBuildOutcome::Cancelled) << outcomes.Find(gone)->Key.CStr();
		}
		EXPECT_TRUE(scheduler.IsIdle());
		for (const FStringView key :
			{ FStringView("Top"), FStringView("Started"), FStringView("Shared"), FStringView("Kept") })
		{
			EXPECT_EQ(log.Count(key), 1u) << FString(key).CStr();
		}
		EXPECT_EQ(log.Get().size(), 4u) << Join(log.Get()).CStr();
		EXPECT_EQ(scheduler.GetStats().Runs, 5u)
			<< "the four and Input's, which was dropped with Top; one taken back is no run";
	}
}

// Nobody gets the result of a run that a new epoch caught, so nothing is gained by waiting for it: the step would run again.
TEST(BuildSchedulerTest, CancelUnstartedCancelsAStepWhoseRunIsOfAnOlderEpoch)
{
	SGate gate;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	CBuildScheduler scheduler(pool);
	SOutcomes outcomes;
	const uint64 request =
		scheduler.Request(MakeStep("Old", GatedStep(gate, log)), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return gate.bReached.load(); }, WorkerTimeout));
	EXPECT_EQ(scheduler.CancelUnstarted(std::span<const uint64>(&request, 1u)), 0u) << "it runs";
	pool.BumpEpoch();
	EXPECT_EQ(scheduler.CancelUnstarted(std::span<const uint64>(&request, 1u)), 1u);
	ASSERT_TRUE(scheduler.PumpUntil(
		[&] { return outcomes.List.size() == 1u && scheduler.GetStats().Running == 0u; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.List[0].Outcome, EBuildOutcome::Cancelled);
	EXPECT_EQ(log.Count("Old"), 1u) << "it does not run again";
	EXPECT_TRUE(scheduler.IsIdle());
}

TEST(BuildSchedulerTest, DestroyingTheSchedulerCancelsItsWorkWithoutCallingBack)
{
	SGate gate;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	bool bCalled = false;
	{
		CBuildScheduler scheduler(pool);
		scheduler.Request(
			MakeStep("Running", GatedStep(gate, log)), EBuildPriority::Visible,
			[&] (const SBuildOutcome&) { bCalled = true; });
		scheduler.Request(
			MakeStep("Queued", QuickStep(log)), EBuildPriority::Visible,
			[&] (const SBuildOutcome&) { bCalled = true; });
		ASSERT_TRUE(test::WaitUntil([&] { return gate.bReached.load(); }, WorkerTimeout));
	}
	// The queued step never reached the pool: had the destructor handed it the worker the cancelled running step
	// freed, that worker could start it before its own cancel arrived (CancelAllStartsNoneOfTheStepsItCancels).
	EXPECT_EQ(pool.GetStats().Submitted, 1u);
	pool.CancelAllAndDrain();
	pool.PumpCompletions();
	EXPECT_FALSE(bCalled);
	EXPECT_TRUE(pool.IsIdle());
	EXPECT_EQ(log.Count("Queued"), 0u);
}

// The pool discards, unrun, the completion of a task from an older epoch (a module reload, §6.7). A step
// that was running when the epoch moved on runs again once its first run has returned - never beside it,
// even when that run ignores the cancel - and one the pool had queued but not started is dropped and runs
// once; both requests complete, with the outputs of the runs after the new epoch.
TEST(BuildSchedulerTest, StepsCaughtByANewEpochRunAgainAndTheirRequestsComplete)
{
	std::atomic<uint32> longRuns = 0u;
	std::atomic<uint32> longActive = 0u;
	std::atomic<uint32> longMostActive = 0u;
	std::atomic<bool> bRelease = false;
	std::atomic<bool> bFirstSawCancel = false;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 2u;   // "Next" waits in the pool's queue behind "Long"
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;

	const uint64 longRequest = scheduler.Request(MakeStep("Long", [&] (CBuildStepContext&)
	{
		const uint32 active = longActive.fetch_add(1u) + 1u;
		uint32 most = longMostActive.load();
		while (most < active && !longMostActive.compare_exchange_weak(most, active))
		{}
		const uint32 run = longRuns.fetch_add(1u);
		if (run == 0u)
		{
			// A long first run that never polls for cancellation: it ends when the test lets it.
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
			while (!bRelease.load() && std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::sleep_for(std::chrono::microseconds(100));
			}
			bFirstSawCancel.store(CBuildStepContext::IsCancelled());
		}
		longActive.fetch_sub(1u);
		return SBuildStepResult::Success(Bytes(run == 0u ? "first" : "rerun"));
	}), EBuildPriority::Visible, outcomes.Collect());
	const uint64 nextRequest =
		scheduler.Request(MakeStep("Next", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return longRuns.load() == 1u; }, WorkerTimeout));
	EXPECT_EQ(scheduler.GetStats().Running, 2u);

	pool.BumpEpoch();
	// The first run of "Long" still holds the step: nothing runs beside it, and nothing can commit.
	EXPECT_FALSE(scheduler.PumpUntil([&] { return !outcomes.List.empty(); }, 0.2));
	EXPECT_EQ(longRuns.load(), 1u);
	EXPECT_EQ(scheduler.FindStepState("Long"), EBuildStepState::Running);
	EXPECT_EQ(log.Count("Next"), 0u);
	EXPECT_EQ(scheduler.GetStats().Reruns, 1u);   // "Next", dropped unstarted and submitted again

	bRelease.store(true);
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
	EXPECT_TRUE(bFirstSawCancel.load());
	EXPECT_EQ(longRuns.load(), 2u);
	EXPECT_EQ(longMostActive.load(), 1u);
	EXPECT_EQ(log.Count("Next"), 1u);
	const SBuildOutcome* longOutcome = outcomes.Find(longRequest);
	ASSERT_NE(longOutcome, nullptr);
	EXPECT_EQ(longOutcome->Outcome, EBuildOutcome::Succeeded);
	ASSERT_NE(longOutcome->Output, nullptr);
	EXPECT_EQ(*longOutcome->Output, Bytes("rerun"));
	EXPECT_EQ(longOutcome->Restarts, 0u);
	ASSERT_NE(outcomes.Find(nextRequest), nullptr);
	EXPECT_EQ(outcomes.Find(nextRequest)->Outcome, EBuildOutcome::Succeeded);
	const SBuildSchedulerStats stats = scheduler.GetStats();
	EXPECT_EQ(stats.Runs, 4u);
	EXPECT_EQ(stats.Reruns, 2u);
	EXPECT_EQ(stats.Succeeded, 2u);
	EXPECT_TRUE(scheduler.IsIdle());
}

// CancelAllAndDrain - the module barrier - cancels the running step, drops the queued one and starts a new
// epoch, discarding both completions: the next Tick runs both again and their requests complete.
TEST(BuildSchedulerTest, StepsTheModuleBarrierDrainedRunAgainAndTheirRequestsComplete)
{
	SGate gate;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 2u;
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;

	scheduler.Request(MakeStep("Running", GatedStep(gate, log)), EBuildPriority::Visible, outcomes.Collect());
	scheduler.Request(MakeStep("Queued", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return gate.bReached.load(); }, WorkerTimeout));
	pool.CancelAllAndDrain();   // the gated step sees the cancel and returns; the queued one never starts
	EXPECT_EQ(log.Count("Queued"), 0u);
	gate.Open();

	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
	for (const SBuildOutcome& outcome : outcomes.List)
	{
		EXPECT_EQ(outcome.Outcome, EBuildOutcome::Succeeded)
			<< outcome.Key.CStr() << ": " << Join(outcome.Diagnostics).CStr();
	}
	EXPECT_EQ(log.Count("Running"), 2u);
	EXPECT_EQ(log.Count("Queued"), 1u);
	EXPECT_EQ(scheduler.GetStats().Reruns, 2u);
	EXPECT_TRUE(scheduler.IsIdle());
}

// A random graph of steps - each needs a few earlier ones, discovers them all on its first run, sleeps a
// random while - requested at random priorities: every request completes, every step the scheduler made
// ran at most twice (its first run and the restart once its needs are built; a step nothing holds any more
// goes, and one needed again later is made anew), and every output equals what a sequential build
// computes. With jobs::ECommitOrder::Sequence the commits come in request order every time.
TEST(BuildSchedulerTest, ARandomGraphOfStepsAlwaysCompletesWithTheSequentialOutputs)
{
	constexpr uint32 StepCount = 120u;
	constexpr uint32 RequestCount = 40u;
	std::mt19937 random(20261025u);
	std::vector<std::vector<uint32>> needs(StepCount);
	for (uint32 i = 1u; i < StepCount; ++i)
	{
		const uint32 count = random() % 4u;
		for (uint32 n = 0u; n < count; ++n)
		{
			const uint32 need = random() % i;
			if (std::find(needs[i].begin(), needs[i].end(), need) == needs[i].end())
			{
				needs[i].push_back(need);
			}
		}
	}
	const auto keyOf = [] (uint32 I) { return FString::Format("S{}", I); };
	// The output of step i: its index, then each need's output's first byte and size, in order.
	std::vector<std::vector<uint8>> expected(StepCount);
	for (uint32 i = 0u; i < StepCount; ++i)
	{
		expected[i].push_back(static_cast<uint8>(i));
		for (const uint32 need : needs[i])
		{
			expected[i].push_back(expected[need][0]);
			expected[i].push_back(static_cast<uint8>(expected[need].size()));
		}
	}
	std::vector<uint32> requested;
	std::vector<EBuildPriority> priorities;
	for (uint32 r = 0u; r < RequestCount; ++r)
	{
		requested.push_back(random() % StepCount);
		priorities.push_back(static_cast<EBuildPriority>(random() % BuildPriorityCount));
	}

	for (uint32 round = 0u; round < 2u; ++round)
	{
		SCOPED_TRACE(round);
		CRunLog log;
		CFakeSteps steps;
		for (uint32 i = 0u; i < StepCount; ++i)
		{
			steps.Add(keyOf(i), [&log, &keyOf, i, need = needs[i], seed = 7u * i + round] (CBuildStepContext& Context)
			{
				log.Add(Context.GetKey());
				std::this_thread::sleep_for(std::chrono::microseconds((seed * 2654435761u) % 400u));
				std::vector<uint8> output = { static_cast<uint8>(i) };
				std::vector<FString> missing;
				for (const uint32 n : need)
				{
					const std::vector<uint8>* input = Context.FindInput(keyOf(n));
					if (input == nullptr)
					{
						missing.push_back(keyOf(n));
						continue;
					}
					output.push_back((*input)[0]);
					output.push_back(static_cast<uint8>(input->size()));
				}
				return missing.empty() ? SBuildStepResult::Success(output) : SBuildStepResult::Need(missing);
			});
		}
		jobs::CWorkerPool pool(Threads(4));
		SBuildSchedulerDesc desc;
		desc.CommitOrder = jobs::ECommitOrder::Sequence;
		CBuildScheduler scheduler(pool, steps.MakeResolver(), desc);
		SOutcomes outcomes;
		std::vector<uint64> requests;
		for (uint32 r = 0u; r < RequestCount; ++r)
		{
			requests.push_back(scheduler.Request(keyOf(requested[r]), priorities[r], outcomes.Collect()));
		}
		ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == RequestCount; }, TestTimeoutSeconds));

		for (uint32 r = 0u; r < RequestCount; ++r)
		{
			const SBuildOutcome& outcome = outcomes.List[r];
			EXPECT_EQ(outcome.Request, requests[r]);   // request order
			ASSERT_EQ(outcome.Outcome, EBuildOutcome::Succeeded) << Join(outcome.Diagnostics).CStr();
			EXPECT_EQ(*outcome.Output, expected[requested[r]]) << outcome.Key.CStr();
		}
		const SBuildSchedulerStats stats = scheduler.GetStats();
		EXPECT_LE(stats.Runs, 2u * stats.StepsCreated);
		EXPECT_LE(stats.Restarts, stats.StepsCreated);
		EXPECT_EQ(stats.Runs, log.Get().size());
		EXPECT_EQ(stats.Failed, 0u);
		EXPECT_TRUE(scheduler.IsIdle());
	}
}


// ---- The module barrier (Platform/ModuleRelease.h): the scheduler is its own listener ----

TEST(BuildSchedulerTest, ASchedulerIsAModuleReleaseListenerFromConstructionToDestruction)
{
	jobs::CWorkerPool pool(Threads(1));
	const uint32 before = platform::GetModuleReleaseListenerCount();
	{
		CBuildScheduler scheduler(pool);
		EXPECT_TRUE(platform::IsModuleReleaseListener(scheduler));
		EXPECT_EQ(platform::GetModuleReleaseListenerCount(), before + 1u);
	}
	EXPECT_EQ(platform::GetModuleReleaseListenerCount(), before);
}

/**
 * A module's barrier with a build running, one queued and a request whose OnComplete is the module's code (a fake image
 * around that callable's invoker): nobody but the scheduler itself acts on the barrier. Gate cancels both requests;
 * the module's OnComplete is destroyed unrun in Callbacks, the other one commits Cancelled at the next Tick, and the
 * step the drain stopped is not queued again once the epoch has moved on (which a scheduler that cancelled nothing
 * does: its requests still wait for their steps).
 */
TEST(BuildSchedulerTest, AModuleBarrierCancelsEveryRequestAndDropsTheModulesCallbacksUnrun)
{
	SGate gate;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	CBuildScheduler scheduler(pool);
	SOutcomes outcomes;
	bool bModuleCallbackRan = false;
	SDestroyed destroyed;
	const std::shared_ptr<std::atomic<int>> destroyedCount = destroyed.Count;
	FBuildCompletion moduleCallback = [&bModuleCallbackRan, destroyed = std::move(destroyed)] (const SBuildOutcome&)
	{
		bModuleCallbackRan = true;
	};
	const uint8* const invoker = static_cast<const uint8*>(moduleCallback.GetInvoker());
	const platform::SModuleImage image { invoker, invoker + 1 };
	ASSERT_TRUE(moduleCallback.RefersToImage(image));

	const uint64 running = scheduler.Request(
		MakeStep("Running", GatedStep(gate, log)), EBuildPriority::Visible, std::move(moduleCallback));
	const uint64 queued =
		scheduler.Request(MakeStep("Queued", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return gate.bReached.load(); }, WorkerTimeout));

	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&pool] { pool.CancelAllAndDrain(); };
	platform::RunModuleRelease(image, steps);
	pool.BumpEpoch();   // as CGameModule::Unload does after AfterUnload
	EXPECT_EQ(*destroyedCount, 1) << "the module's OnComplete was not destroyed in the barrier";
	EXPECT_EQ(pool.GetStats().Submitted, 1u) << "the Gate submitted the queued step it cancels";

	EXPECT_EQ(scheduler.Tick(), 2u);
	EXPECT_FALSE(bModuleCallbackRan);
	ASSERT_EQ(outcomes.List.size(), 1u);
	EXPECT_EQ(outcomes.List[0].Request, queued);
	EXPECT_EQ(outcomes.List[0].Outcome, EBuildOutcome::Cancelled);
	EXPECT_TRUE(pool.PumpUntil([&] { return pool.IsIdle(); }, TestTimeoutSeconds));
	scheduler.Tick();
	EXPECT_TRUE(scheduler.IsIdle());
	EXPECT_EQ(log.Count("Running"), 1u) << "the cancelled step was queued again after the barrier";
	EXPECT_EQ(log.Count("Queued"), 0u);
	(void)running;
}

// A resolver whose code is the module's goes with it: a request by key after the barrier ends Failed (no step) instead
// of calling into the unloaded image.
TEST(BuildSchedulerTest, AResolverInTheModulesImageIsDroppedByItsBarrier)
{
	CRunLog log;
	CFakeSteps steps;
	steps.Add("Step", QuickStep(log));
	FBuildStepResolver resolver = steps.MakeResolver();
	const uint8* const invoker = static_cast<const uint8*>(resolver.GetInvoker());
	const platform::SModuleImage image { invoker, invoker + 1 };
	jobs::CWorkerPool pool(Threads(1));
	CBuildScheduler scheduler(pool, std::move(resolver));
	platform::RunModuleRelease(image, {});

	SOutcomes outcomes;
	scheduler.Request("Step", EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 1u; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.List[0].Outcome, EBuildOutcome::Failed);
	EXPECT_EQ(log.Count("Step"), 0u);
}

// The barrier hook (log decision 32) goes the way of the scheduler's other callables: one whose code is the module's (a fake
// image around its invoker) hears that module's barrier's Gate and is dropped in its Callbacks phase, never called at its
// AfterUnload, after the unload; one whose code another module's barrier does not unload (an image around a byte of the
// test's own) hears both phases of it, and of an empty image's barrier. Seen failing without the drop (the module's hook
// heard the AfterUnload). The second image is no lambda's: a linker that folds identical code (Release's /OPT:ICF) gives
// both hooks one invoker.
TEST(BuildSchedulerTest, ABarrierHookInTheModulesImageIsDroppedByItsBarrier)
{
	jobs::CWorkerPool pool(Threads(1));
	CBuildScheduler scheduler(pool);
	const auto moduleHeard = std::make_shared<std::vector<platform::EModuleReleasePhase>>();
	TUniqueFunction<void(platform::EModuleReleasePhase Phase)> moduleHook =
		[moduleHeard] (platform::EModuleReleasePhase Phase) { moduleHeard->push_back(Phase); };
	const uint8* const invoker = static_cast<const uint8*>(moduleHook.GetInvoker());
	const platform::SModuleImage image { invoker, invoker + 1 };
	ASSERT_TRUE(moduleHook.RefersToImage(image));
	scheduler.SetModuleBarrierHook(std::move(moduleHook));
	platform::RunModuleRelease(image, {});
	EXPECT_EQ(*moduleHeard, std::vector<platform::EModuleReleasePhase> { platform::EModuleReleasePhase::Gate })
		<< "heard " << moduleHeard->size() << " phase(s)";

	static const uint8 OtherModule[1] = {};
	const platform::SModuleImage other { OtherModule, OtherModule + 1 };
	const auto coreHeard = std::make_shared<std::vector<platform::EModuleReleasePhase>>();
	TUniqueFunction<void(platform::EModuleReleasePhase Phase)> coreHook =
		[coreHeard] (platform::EModuleReleasePhase Phase) { coreHeard->push_back(Phase); };
	ASSERT_FALSE(coreHook.RefersToImage(other));
	scheduler.SetModuleBarrierHook(std::move(coreHook));
	platform::RunModuleRelease(other, {});
	platform::RunModuleRelease(platform::SModuleImage {}, {});
	const std::vector<platform::EModuleReleasePhase> both {
		platform::EModuleReleasePhase::Gate, platform::EModuleReleasePhase::AfterUnload
	};
	std::vector<platform::EModuleReleasePhase> twice = both;
	twice.insert(twice.end(), both.begin(), both.end());
	EXPECT_EQ(*coreHeard, twice) << "heard " << coreHeard->size() << " phase(s)";
	EXPECT_EQ(moduleHeard->size(), 1u) << "the dropped hook heard more";
}

/**
 * A request whose step has finished but not committed yet cannot be cancelled, so a barrier leaves it to commit at the
 * next Tick, after the unload. Its step's callable - the module's code here (a fake image around its invoker) - must not
 * wait for that commit: it is destroyed by the time the barrier returns, and the request still commits Succeeded.
 */
TEST(BuildSchedulerTest, AFinishedStepsCallableIsGoneBeforeTheBarrierThatUnloadsItsCodeReturns)
{
	jobs::CWorkerPool pool(Threads(1));
	CBuildScheduler scheduler(pool);
	SOutcomes outcomes;
	SDestroyed destroyed;
	const std::shared_ptr<std::atomic<int>> destroyedCount = destroyed.Count;
	SBuildStep step {
		"Step",
		[destroyed = std::move(destroyed)] (CBuildStepContext& Context)
		{
			return SBuildStepResult::Success(std::vector<uint8>(Context.GetKey().begin(), Context.GetKey().end()));
		}
	};
	const uint8* const invoker = static_cast<const uint8*>(step.Run.GetInvoker());
	const platform::SModuleImage image { invoker, invoker + 1 };
	ASSERT_TRUE(step.Run.RefersToImage(image));

	scheduler.Request(std::move(step), EBuildPriority::Visible, outcomes.Collect());
	// The step finishes and its completion runs - the request is ready to commit - but no Tick commits it.
	ASSERT_TRUE(pool.PumpUntil([&] { return scheduler.GetStats().Succeeded == 1u; }, TestTimeoutSeconds));
	EXPECT_TRUE(outcomes.List.empty());

	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&pool] { pool.CancelAllAndDrain(); };
	platform::RunModuleRelease(image, steps);
	pool.BumpEpoch();
	EXPECT_EQ(*destroyedCount, 1) << "the finished step's callable outlived the barrier that unloads its code";

	EXPECT_EQ(scheduler.Tick(), 1u);
	ASSERT_EQ(outcomes.List.size(), 1u);
	EXPECT_EQ(outcomes.List[0].Outcome, EBuildOutcome::Succeeded) << Join(outcomes.List[0].Diagnostics).CStr();
	EXPECT_EQ(*outcomes.List[0].Output, Bytes("Step"));
	EXPECT_TRUE(scheduler.IsIdle());
}

/**
 * A barrier that unloads no code (an empty image: CGameModule::LoadFrom's when no module was loaded) cancels nothing.
 * The drain stops the running step and drops the queued one; once the epoch moves on, both run again and their requests
 * complete Succeeded. The step the drain stopped runs twice, never twice at once.
 */
TEST(BuildSchedulerTest, ABarrierWithAnEmptyImageCancelsNothingAndItsDrainedStepsRunAgain)
{
	SGate gate;
	CRunLog log;
	std::atomic<int> runningNow = 0;
	std::atomic<int> mostAtOnce = 0;
	jobs::CWorkerPool pool(Threads(2));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 1u;   // the queued step waits in the scheduler's queue, not the pool's
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;
	const FFakeStep gated = GatedStep(gate, log);
	scheduler.Request(MakeStep("Running", [&, gated] (CBuildStepContext& Context)
	{
		mostAtOnce.store(std::max(mostAtOnce.load(), ++runningNow));
		SBuildStepResult result = gated(Context);
		--runningNow;
		return result;
	}), EBuildPriority::Visible, outcomes.Collect());
	scheduler.Request(MakeStep("Queued", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return gate.bReached.load(); }, WorkerTimeout));

	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&pool] { pool.CancelAllAndDrain(); };
	platform::RunModuleRelease(platform::SModuleImage {}, steps);
	pool.BumpEpoch();
	gate.Open();

	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
	for (const SBuildOutcome& outcome : outcomes.List)
	{
		EXPECT_EQ(outcome.Outcome, EBuildOutcome::Succeeded)
			<< outcome.Key.CStr() << ": " << Join(outcome.Diagnostics).CStr();
	}
	EXPECT_EQ(log.Count("Running"), 2u);
	EXPECT_EQ(log.Count("Queued"), 1u);
	EXPECT_EQ(mostAtOnce.load(), 1);
	EXPECT_TRUE(scheduler.IsIdle());
}


// ---- Admission classes (M9c decision 17): the per-tool queue, and the serial class of a builder that is not thread-safe ----


namespace
{
// Counts the steps of a class that run at once, and the most at once.
struct SClassCount
{
	std::atomic<uint32> Now = 0u;
	std::atomic<uint32> Most = 0u;

	void Enter ()
	{
		const uint32 now = Now.fetch_add(1u) + 1u;
		uint32 most = Most.load();
		while (most < now && !Most.compare_exchange_weak(most, now))
		{}
	}

	void Leave () { Now.fetch_sub(1u); }
};


// A gate a step waits at whatever its cancel says (as a tool's export blocks its worker until the tool answers): opened by
// the test, or a minute passes.
struct SStubbornGate
{
	std::atomic<bool> bOpen = false;
	std::atomic<uint32> Reached = 0u;

	void Wait ()
	{
		Reached.fetch_add(1u);
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		while (!bOpen.load() && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::microseconds(100));
		}
	}
};


// A step of class Class (Limit at once) that logs, counts itself in Count, waits at Gate and succeeds.
SBuildStep ClassStep (
	FStringView Key,
	FStringView Class,
	uint32 Limit,
	SStubbornGate& Gate,
	CRunLog& Log,
	SClassCount& Count)
{
	SBuildStep step = MakeStep(Key, [&Gate, &Log, &Count] (CBuildStepContext& Context)
	{
		Log.Add(Context.GetKey());
		Count.Enter();
		Gate.Wait();
		Count.Leave();
		return SBuildStepResult::Success(Bytes("class"));
	});
	step.Admission = SBuildAdmission { FString(Class), Limit };
	return step;
}

// The keys Log holds that start with Prefix, in the order they started.
std::vector<FString> Started (const CRunLog& Log, FStringView Prefix)
{
	std::vector<FString> started;
	for (const FString& key : Log.Get())
	{
		if (key.View().StartsWith(Prefix))
		{
			started.push_back(key);
		}
	}
	return started;
}
}


// A class of limit 1 runs one step at a time, the queued ones in (priority, sequence) order, while steps of no class start
// beside the running one on the other workers; a class of limit 2 runs two at a time, in the same order. The queued steps of
// a full class keep their place: none starts before the one more urgent than it. Seen failing with Admit ignoring the class
// (the queued steps started past the limit, none of them queued).
TEST(BuildSchedulerTest, AStepsOfAnAdmissionClassRunAtMostItsLimitAtOnceInPriorityOrderBesideOtherSteps)
{
	for (const uint32 limit : { 1u, 2u })
	{
		SCOPED_TRACE(limit);
		SStubbornGate first;
		SStubbornGate rest;
		CRunLog log;
		SClassCount count;
		jobs::CWorkerPool pool(Threads(6));
		CBuildScheduler scheduler(pool);
		SOutcomes outcomes;

		for (uint32 i = 0u; i < limit; ++i)
		{
			scheduler.Request(
				ClassStep(FString::Format("tool.first{}", i).View(), "tool:Fake", limit, first, log, count),
				EBuildPriority::Background, outcomes.Collect());
		}
		ASSERT_TRUE(test::WaitUntil([&] { return first.Reached.load() == limit; }, WorkerTimeout));
		scheduler.Request(
			ClassStep("tool.background", "tool:Fake", limit, rest, log, count), EBuildPriority::Background,
			outcomes.Collect());
		scheduler.Request(
			ClassStep("tool.cook", "tool:Fake", limit, rest, log, count), EBuildPriority::Cook, outcomes.Collect());
		scheduler.Request(
			ClassStep("tool.escalated", "tool:Fake", limit, rest, log, count), EBuildPriority::Escalated,
			outcomes.Collect());
		const uint64 other =
			scheduler.Request(MakeStep("other", QuickStep(log)), EBuildPriority::Cook, outcomes.Collect());
		ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.Find(other) != nullptr; }, TestTimeoutSeconds))
			<< "a step of no class waited behind the full class";
		(void)scheduler.PumpUntil([] { return false; }, 0.1);
		EXPECT_EQ(rest.Reached.load(), 0u) << "a step started past the class's limit";
		EXPECT_EQ(scheduler.GetAdmitted("tool:Fake"), limit);
		EXPECT_EQ(scheduler.GetStats().Queued, 3u);

		first.bOpen.store(true);
		if (limit == 1u)
		{
			rest.bOpen.store(true);   // one place: each starts after the one before it returned, so the log is their order
			ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 5u; }, TestTimeoutSeconds));
			EXPECT_EQ(
				Started(log, "tool."),
				(std::vector<FString> { "tool.first0", "tool.escalated", "tool.background", "tool.cook" }));
		}
		else
		{
			// The two places go to the two most urgent queued steps; the third waits for one of them.
			ASSERT_TRUE(PumpInShortRoundsUntil(scheduler, [&] { return rest.Reached.load() == 2u; }));
			(void)scheduler.PumpUntil([] { return false; }, 0.1);
			EXPECT_EQ(log.Count("tool.escalated"), 1u);
			EXPECT_EQ(log.Count("tool.background"), 1u);
			EXPECT_EQ(log.Count("tool.cook"), 0u);
			EXPECT_EQ(rest.Reached.load(), 2u);
			rest.bOpen.store(true);
			ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 6u; }, TestTimeoutSeconds));
			EXPECT_EQ(log.Count("tool.cook"), 1u);
		}
		EXPECT_EQ(count.Most.load(), limit);
		for (const SBuildOutcome& outcome : outcomes.List)
		{
			EXPECT_EQ(outcome.Outcome, EBuildOutcome::Succeeded) << outcome.Key.CStr();
		}
		EXPECT_EQ(scheduler.GetAdmitted("tool:Fake"), 0u);
		EXPECT_TRUE(scheduler.IsIdle());
	}
}

// Cancelling the request of a queued step of a full class drops it unrun. Cancelling the running one - which goes on to its
// end, as a tool's export does - frees no place until its run returns: the next queued step of its class starts only then,
// so the class never runs more than its limit. Seen failing with the place freed at the cancel (the next step started beside
// the cancelled run, still on its worker).
TEST(BuildSchedulerTest, ACancelledRunningStepOfAClassHoldsItsPlaceUntilItReturnsAndACancelledQueuedOneNeverRuns)
{
	SStubbornGate gate;
	CRunLog log;
	SClassCount count;
	jobs::CWorkerPool pool(Threads(4));
	CBuildScheduler scheduler(pool);
	SOutcomes outcomes;

	const uint64 running = scheduler.Request(
		ClassStep("tool.running", "serial", 1u, gate, log, count), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return gate.Reached.load() == 1u; }, WorkerTimeout));
	const uint64 dropped = scheduler.Request(
		ClassStep("tool.dropped", "serial", 1u, gate, log, count), EBuildPriority::Escalated, outcomes.Collect());
	const uint64 next = scheduler.Request(
		ClassStep("tool.next", "serial", 1u, gate, log, count), EBuildPriority::Visible, outcomes.Collect());

	EXPECT_TRUE(scheduler.Cancel(dropped));
	EXPECT_TRUE(scheduler.Cancel(running));
	(void)scheduler.PumpUntil([] { return false; }, 0.2);
	EXPECT_EQ(log.Count("tool.next"), 0u) << "started beside the cancelled run, which is still on its worker";
	EXPECT_EQ(scheduler.GetAdmitted("serial"), 1u);

	gate.bOpen.store(true);
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.Find(next) != nullptr; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.Find(next)->Outcome, EBuildOutcome::Succeeded);
	ASSERT_NE(outcomes.Find(dropped), nullptr);
	EXPECT_EQ(outcomes.Find(dropped)->Outcome, EBuildOutcome::Cancelled);
	EXPECT_EQ(outcomes.Find(running)->Outcome, EBuildOutcome::Cancelled);
	EXPECT_EQ(log.Count("tool.dropped"), 0u) << "a cancelled queued step is never started";
	EXPECT_EQ(count.Most.load(), 1u);
	EXPECT_TRUE(scheduler.PumpUntil(
		[&] { return scheduler.IsIdle() && scheduler.GetAdmitted("serial") == 0u; }, TestTimeoutSeconds));
}

// ---- A cancelled run that is still on its worker (Cancellation in BuildScheduler.h) ----


namespace
{
// A step whose first run ignores its cancel: it waits at Gate, then says it has returned. Later runs end at once. Count
// tells how many of its runs are alive, and the most at once; the output names the run.
struct SStubbornStep
{
	SStubbornGate Gate;
	SClassCount Count;
	std::atomic<uint32> Runs = 0u;
	std::atomic<bool> bFirstReturned = false;
	std::atomic<bool> bStartedBeforeTheFirstReturned = false;

	FFakeStep Make ()
	{
		return [this] (CBuildStepContext&)
		{
			Count.Enter();
			const uint32 run = Runs.fetch_add(1u);
			if (run == 0u)
			{
				Gate.Wait();
				bFirstReturned.store(true);
			}
			else if (!bFirstReturned.load())
			{
				bStartedBeforeTheFirstReturned.store(true);
			}
			Count.Leave();
			return SBuildStepResult::Success(Bytes(run == 0u ? "first" : "later"));
		};
	}
};
}


/**
 * A step that ignores its cancel, let go of and needed again while it still runs, never has two runs alive: the new step
 * of its key stays queued until the first run returns, and then runs. Meanwhile a step of another key runs beside it. Two
 * arms: a request holds the step, or a step that needs it does. Seen failing with the run forgotten at the cancel, and
 * with admission not asking whether a key drains (two runs alive at once in both).
 */
TEST(BuildSchedulerTest, AStepThatIgnoresItsCancelNeverRunsBesideTheNextStepOfItsKey)
{
	for (const bool bThroughANeed : { false, true })
	{
		SCOPED_TRACE(bThroughANeed ? "held by a step that needs it" : "held by a request");
		SStubbornStep stubborn;
		CRunLog log;
		CFakeSteps steps;
		steps.Add("Stubborn", stubborn.Make());
		steps.Add("Other", QuickStep(log));
		for (const char* const user : { "UserA", "UserB" })
		{
			steps.Add(user, [] (CBuildStepContext& Context)
			{
				const std::vector<uint8>* const input = Context.FindInput("Stubborn");
				return input != nullptr ? SBuildStepResult::Success(*input) : SBuildStepResult::Need({ "Stubborn" });
			});
		}
		jobs::CWorkerPool pool(Threads(4));
		CBuildScheduler scheduler(pool, steps.MakeResolver());
		SOutcomes outcomes;

		const uint64 first =
			scheduler.Request(bThroughANeed ? "UserA" : "Stubborn", EBuildPriority::Visible, outcomes.Collect());
		ASSERT_TRUE(PumpInShortRoundsUntil(scheduler, [&] { return stubborn.Gate.Reached.load() == 1u; }));
		EXPECT_TRUE(scheduler.Cancel(first));
		EXPECT_FALSE(scheduler.FindStepState("Stubborn").has_value()) << "nothing needs it";
		const uint64 second =
			scheduler.Request(bThroughANeed ? "UserB" : "Stubborn", EBuildPriority::Escalated, outcomes.Collect());
		const uint64 other = scheduler.Request("Other", EBuildPriority::Cook, outcomes.Collect());

		ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.Find(other) != nullptr; }, TestTimeoutSeconds));
		EXPECT_EQ(outcomes.Find(other)->Outcome, EBuildOutcome::Succeeded)
			<< "a step of another key waited for the cancelled run";
		(void)scheduler.PumpUntil([] { return false; }, 0.2);
		EXPECT_EQ(stubborn.Runs.load(), 1u) << "started beside the cancelled run of its key";
		EXPECT_EQ(scheduler.FindStepState("Stubborn"), EBuildStepState::Queued);
		EXPECT_EQ(outcomes.Find(second), nullptr);

		stubborn.Gate.bOpen.store(true);
		ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.Find(second) != nullptr; }, TestTimeoutSeconds));
		EXPECT_EQ(outcomes.Find(first)->Outcome, EBuildOutcome::Cancelled);
		EXPECT_EQ(outcomes.Find(second)->Outcome, EBuildOutcome::Succeeded);
		ASSERT_NE(outcomes.Find(second)->Output, nullptr);
		EXPECT_EQ(*outcomes.Find(second)->Output, Bytes("later")) << "the cancelled run's result is dropped";
		EXPECT_EQ(stubborn.Runs.load(), 2u);
		EXPECT_EQ(stubborn.Count.Most.load(), 1u) << "two runs of one key at once";
		EXPECT_FALSE(stubborn.bStartedBeforeTheFirstReturned.load());
		EXPECT_TRUE(scheduler.IsIdle());
		EXPECT_EQ(scheduler.GetStats().Running, 0u);
	}
}

// A cancelled run on its worker holds its place under the limit until it returns, though the pool has workers to spare: with
// a limit of 1 the next step starts only then, and with the place back the limit admits as before (a place never given back
// would leave the last step queued for ever). Seen failing with the place freed at the cancel (the next step ran beside the
// cancelled one), and with it never freed (nothing ran any more).
TEST(BuildSchedulerTest, ACancelledRunHoldsItsPlaceUnderTheLimitUntilItReturns)
{
	SStubbornStep stubborn;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(4));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 1u;
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;

	const uint64 running =
		scheduler.Request(MakeStep("Stubborn", stubborn.Make()), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return stubborn.Gate.Reached.load() == 1u; }, WorkerTimeout));
	const uint64 next =
		scheduler.Request(MakeStep("Next", QuickStep(log)), EBuildPriority::Escalated, outcomes.Collect());
	const uint64 last =
		scheduler.Request(MakeStep("Last", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	EXPECT_TRUE(scheduler.Cancel(running));
	(void)scheduler.PumpUntil([] { return false; }, 0.2);
	EXPECT_TRUE(log.Get().empty()) << "a step ran beside the cancelled run, past the limit";
	EXPECT_EQ(scheduler.GetStats().Queued, 2u);
	EXPECT_EQ(scheduler.GetStats().Running, 1u) << "the cancelled run";

	stubborn.Gate.bOpen.store(true);
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 3u; }, TestTimeoutSeconds));
	EXPECT_EQ(log.Get(), (std::vector<FString> { "Next", "Last" }));
	EXPECT_EQ(outcomes.Find(next)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(outcomes.Find(last)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_TRUE(scheduler.IsIdle());
}

/**
 * The wait CBuildService::Quiesce makes - until no step runs - goes on for a cancelled run though no request is open: it
 * times out while the run is held, and holds once the run has returned. With nothing open and nothing draining a wait
 * whose condition does not hold still ends at once. Seen failing with the draining run not counted as Running (the wait
 * held at once), and with PumpUntil ending when no request is open (it gave up at once).
 */
TEST(BuildSchedulerTest, AWaitUntilNothingRunsWaitsForACancelledRunToo)
{
	SStubbornStep stubborn;
	jobs::CWorkerPool pool(Threads(2));
	CBuildScheduler scheduler(pool);
	SOutcomes outcomes;
	const uint64 request =
		scheduler.Request(MakeStep("Stubborn", stubborn.Make()), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return stubborn.Gate.Reached.load() == 1u; }, WorkerTimeout));
	EXPECT_TRUE(scheduler.Cancel(request));
	EXPECT_EQ(scheduler.Tick(), 1u);
	EXPECT_TRUE(scheduler.IsIdle()) << "no request and no step: only the cancelled run is left";

	const auto nothingRuns = [&scheduler] { return scheduler.GetStats().Running == 0u; };
	EXPECT_FALSE(scheduler.PumpUntil(nothingRuns, 0.1)) << "the cancelled run is still on its worker";
	std::thread opener([&stubborn]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		stubborn.Gate.bOpen.store(true);
	});
	EXPECT_TRUE(scheduler.PumpUntil(nothingRuns, TestTimeoutSeconds)) << "the wait gave up on the cancelled run";
	EXPECT_TRUE(stubborn.bFirstReturned.load());
	opener.join();
	scheduler.Tick();
	EXPECT_FALSE(scheduler.PumpUntil([] { return false; })) << "nothing is open and nothing drains";
	EXPECT_EQ(stubborn.Runs.load(), 1u);
}

// A module barrier's drain ends a cancelled run as its own end does: its key is free again, and the next request for it runs
// once, in the new epoch, never beside the first.
TEST(BuildSchedulerTest, AKeyIsFreeAgainOnceTheModuleBarrierHasDrainedItsCancelledRun)
{
	SStubbornStep stubborn;
	jobs::CWorkerPool pool(Threads(2));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 1u;
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;
	scheduler.Request(MakeStep("Stubborn", stubborn.Make()), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return stubborn.Gate.Reached.load() == 1u; }, WorkerTimeout));

	static const uint8 Module[1] = {};
	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&pool, &stubborn]
	{
		stubborn.Gate.bOpen.store(true);   // the Gate has cancelled it; the drain waits for its end
		pool.CancelAllAndDrain();
	};
	platform::RunModuleRelease(platform::SModuleImage { Module, Module + 1 }, steps);
	pool.BumpEpoch();
	const uint64 second =
		scheduler.Request(MakeStep("Stubborn", stubborn.Make()), EBuildPriority::Visible, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.Find(second)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(stubborn.Runs.load(), 2u);
	EXPECT_EQ(stubborn.Count.Most.load(), 1u);
	EXPECT_EQ(scheduler.GetStats().Reruns, 0u) << "the cancelled step was run again";
	EXPECT_TRUE(scheduler.IsIdle());
}

// ---- The limit, and the runs that wait in the pool (The limit in BuildScheduler.h) ----


namespace
{
// Tasks of the pool that are not the scheduler's, queued at Normal: each waits until bGo (5 s at most, from Submit), then
// counts itself. What a step finds in Done tells how much of the pool's other work went before it.
struct SFillers
{
	std::atomic<bool> bGo = false;
	std::atomic<uint32> Done = 0u;

	void Submit (jobs::CWorkerPool& Pool, uint32 Count)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		for (uint32 i = 0u; i < Count; ++i)
		{
			(void)Pool.Submit(jobs::EWorkPriority::Normal, jobs::NoCancelGroup, [this, deadline]
			{
				while (!bGo.load() && std::chrono::steady_clock::now() < deadline)
				{
					std::this_thread::sleep_for(std::chrono::microseconds(100));
				}
				Done.fetch_add(1u);
			});
		}
	}
};


// Occupies every worker of Pool until Gate opens.
void OccupyWorkers (jobs::CWorkerPool& Pool, SStubbornGate& Gate)
{
	const uint32 count = Pool.GetThreadCount();
	for (uint32 i = 0u; i < count; ++i)
	{
		(void)Pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [&Gate] { Gate.Wait(); });
	}
	ASSERT_TRUE(test::WaitUntil([&] { return Gate.Reached.load() == count; }, WorkerTimeout));
}
}


/**
 * Steps of one priority under a limit of 2: two hold a place - both running, or with one worker one running and one that
 * waits in the pool - the others stay queued, and each step that ends admits the next. Never three at once, though the
 * pool has four workers in the second arm. Seen failing in both arms with a limit that ignores the runs waiting in the
 * pool (all four steps went to the pool at once).
 */
TEST(BuildSchedulerTest, ALimitOfTwoAdmitsTheNextStepWhenOneEnds)
{
	constexpr uint32 StepCount = 4u;
	for (const uint32 workers : { 1u, 4u })
	{
		SCOPED_TRACE(workers);
		SStubbornGate gates[StepCount];
		SClassCount count;
		jobs::CWorkerPool pool(Threads(workers));
		SBuildSchedulerDesc desc;
		desc.MaxInFlight = 2u;
		CBuildScheduler scheduler(pool, nullptr, desc);
		SOutcomes outcomes;
		for (uint32 i = 0u; i < StepCount; ++i)
		{
			scheduler.Request(MakeStep(FString::Format("s{}", i), [&gate = gates[i], &count] (CBuildStepContext&)
			{
				count.Enter();
				gate.Wait();
				count.Leave();
				return SBuildStepResult::Success();
			}), EBuildPriority::Visible, outcomes.Collect());
		}
		for (uint32 ended = 0u; ended < StepCount; ++ended)
		{
			SCOPED_TRACE(ended);
			const uint32 placed = std::min(StepCount - ended, 2u);
			ASSERT_TRUE(test::WaitUntil([&] { return count.Now.load() == std::min(placed, workers); }, WorkerTimeout))
				<< count.Most.load() << " steps have run at once";
			const SBuildSchedulerStats stats = scheduler.GetStats();
			EXPECT_EQ(stats.Running, placed);
			EXPECT_EQ(stats.Queued, StepCount - ended - placed);
			EXPECT_EQ(stats.Runs, ended + placed) << "a step that ends admits exactly the next";
			const jobs::SWorkerPoolStats poolStats = pool.GetStats();
			EXPECT_EQ(poolStats.Running + poolStats.Queued, placed);
			gates[ended].bOpen.store(true);
			ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == ended + 1u; }, TestTimeoutSeconds));
		}
		EXPECT_EQ(count.Most.load(), std::min(workers, 2u));
		EXPECT_TRUE(scheduler.IsIdle());
	}
}

/**
 * Both places of the limit go to Background runs, which wait in the pool behind its other work (Normal tasks that go only
 * once the third Escalated step is admitted, or after 5 s). Escalated steps take their places, the least urgent run's
 * first; a third one, and a Visible one, find only runs the pool starts first anyway, and wait. So the Escalated steps
 * start before any of the other work ends, and never more than two steps run at once. The steps whose runs were taken back
 * keep their place in the scheduler's order and run once each. Seen failing with the limit counting every run handed to
 * the pool (the first Escalated step started after all 8 fillers), with a limit that ignores the waiting runs (all went to
 * the pool, and three ran at once), and with the most urgent waiting run taken back first (b1 lost its place before b2).
 */
TEST(BuildSchedulerTest, AnEscalatedStepTakesThePlaceOfARunThatWaitsInThePool)
{
	constexpr uint32 FillerCount = 8u;
	for (const uint32 workers : { 1u, 4u })
	{
		SCOPED_TRACE(workers);
		SStubbornGate busy;
		SFillers fillers;
		SClassCount count;
		CRunLog log;
		std::atomic<uint32> fillersAtEscalated = 0u;   // the most any of the first two found done
		jobs::CWorkerPool pool(Threads(workers));
		SBuildSchedulerDesc desc;
		desc.MaxInFlight = 2u;
		CBuildScheduler scheduler(pool, nullptr, desc);
		SOutcomes outcomes;
		const auto request = [&] (FStringView Key, EBuildPriority Priority)
		{
			scheduler.Request(MakeStep(Key, [&] (CBuildStepContext& Context)
			{
				count.Enter();
				log.Add(Context.GetKey());
				if (Context.GetKey() == "e1" || Context.GetKey() == "e2")
				{
					uint32 most = fillersAtEscalated.load();
					const uint32 done = fillers.Done.load();
					while (most < done && !fillersAtEscalated.compare_exchange_weak(most, done))
					{}
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(2));   // long enough for one too many to overlap
				count.Leave();
				return SBuildStepResult::Success();
			}), Priority, outcomes.Collect());
		};

		OccupyWorkers(pool, busy);
		fillers.Submit(pool, FillerCount);
		request("b1", EBuildPriority::Background);
		request("b2", EBuildPriority::Background);
		request("c", EBuildPriority::Cook);
		EXPECT_EQ(scheduler.FindStepState("b1"), EBuildStepState::Running);
		EXPECT_EQ(scheduler.FindStepState("b2"), EBuildStepState::Running);
		EXPECT_EQ(scheduler.FindStepState("c"), EBuildStepState::Queued);

		request("e1", EBuildPriority::Escalated);
		EXPECT_EQ(scheduler.FindStepState("e1"), EBuildStepState::Running) << "it waits for runs that wait themselves";
		EXPECT_EQ(scheduler.FindStepState("b1"), EBuildStepState::Running);
		EXPECT_EQ(scheduler.FindStepState("b2"), EBuildStepState::Queued)
			<< "the least urgent waiting run is taken back";
		request("e2", EBuildPriority::Escalated);
		EXPECT_EQ(scheduler.FindStepState("e2"), EBuildStepState::Running);
		EXPECT_EQ(scheduler.FindStepState("b1"), EBuildStepState::Queued);
		request("e3", EBuildPriority::Escalated);
		request("v", EBuildPriority::Visible);
		EXPECT_EQ(scheduler.FindStepState("e3"), EBuildStepState::Queued) << "nothing waits in the pool behind it";
		EXPECT_EQ(scheduler.FindStepState("v"), EBuildStepState::Queued);
		EXPECT_EQ(scheduler.GetStats().Running, 2u);
		EXPECT_EQ(scheduler.GetStats().Runs, 2u) << "a run taken back unstarted is no run";
		EXPECT_EQ(pool.GetStats().Queued, FillerCount + 2u) << "the runs taken back have left the pool";

		busy.bOpen.store(true);
		ASSERT_TRUE(scheduler.PumpUntil([&]
		{
			if (scheduler.FindStepState("e3") != EBuildStepState::Queued)
			{
				fillers.bGo.store(true);
			}
			return outcomes.List.size() == 7u;
		}, TestTimeoutSeconds));
		EXPECT_EQ(fillersAtEscalated.load(), 0u) << "an Escalated step waited behind the pool's Normal work";
		EXPECT_LE(count.Most.load(), 2u) << "more steps ran at once than the limit allows";
		std::vector<FString> started = log.Get();
		if (workers == 1u)
		{
			EXPECT_EQ(started, (std::vector<FString> { "e1", "e2", "e3", "v", "b1", "b2", "c" }));
		}
		std::sort(started.begin(), started.end());
		EXPECT_EQ(started, (std::vector<FString> { "b1", "b2", "c", "e1", "e2", "e3", "v" })) << "each step runs once";
		for (const SBuildOutcome& outcome : outcomes.List)
		{
			EXPECT_EQ(outcome.Outcome, EBuildOutcome::Succeeded) << outcome.Key.CStr();
		}
		EXPECT_EQ(scheduler.GetStats().Runs, 7u);
		EXPECT_TRUE(scheduler.IsIdle());
		EXPECT_TRUE(test::WaitUntil([&] { return fillers.Done.load() == FillerCount; }, WorkerTimeout));
	}
}

// A run that has started keeps its place whatever waits for it: the Escalated step stays queued, and the Background one is
// not cancelled and ends with its output. Seen failing with a started run taken back all the same (it saw a cancel, and ran
// a second time).
TEST(BuildSchedulerTest, AStartedRunIsNeverTakenBackForAMoreUrgentStep)
{
	SGate gate;
	CRunLog log;
	std::atomic<bool> bSawCancel = false;
	jobs::CWorkerPool pool(Threads(2));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 1u;
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;
	const uint64 background = scheduler.Request(MakeStep("background", [&] (CBuildStepContext& Context)
	{
		log.Add(Context.GetKey());
		gate.Wait();
		if (CBuildStepContext::IsCancelled())
		{
			bSawCancel.store(true);
		}
		return SBuildStepResult::Success(Bytes("background"));
	}), EBuildPriority::Background, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil([&] { return gate.bReached.load(); }, WorkerTimeout));

	const uint64 escalated =
		scheduler.Request(MakeStep("escalated", QuickStep(log)), EBuildPriority::Escalated, outcomes.Collect());
	EXPECT_TRUE(scheduler.Escalate(background, EBuildPriority::Visible));   // nor when its own step is raised
	(void)scheduler.PumpUntil([] { return false; }, 0.1);
	EXPECT_EQ(scheduler.FindStepState("escalated"), EBuildStepState::Queued);
	EXPECT_EQ(scheduler.FindStepState("background"), EBuildStepState::Running);
	EXPECT_EQ(scheduler.GetStats().Runs, 1u);

	gate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
	EXPECT_FALSE(bSawCancel.load());
	EXPECT_EQ(log.Get(), (std::vector<FString> { "background", "escalated" }));
	EXPECT_EQ(outcomes.Find(escalated)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(outcomes.Find(background)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(*outcomes.Find(background)->Output, Bytes("background"));
}

// A waiting run in the same queue of the pool as the step that wants its place - Cook and Background share the lowest -
// keeps it: the pool would start it first anyway. Seen failing with every less urgent waiting run taken back.
TEST(BuildSchedulerTest, AWaitingRunKeepsItsPlaceFromAStepOfTheSameQueueOfThePool)
{
	SStubbornGate busy;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 1u;
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;
	OccupyWorkers(pool, busy);
	scheduler.Request(MakeStep("cook", QuickStep(log)), EBuildPriority::Cook, outcomes.Collect());
	scheduler.Request(MakeStep("background", QuickStep(log)), EBuildPriority::Background, outcomes.Collect());
	EXPECT_EQ(scheduler.FindStepState("cook"), EBuildStepState::Running);
	EXPECT_EQ(scheduler.FindStepState("background"), EBuildStepState::Queued);
	EXPECT_EQ(pool.GetStats().Dropped, 0u);
	busy.bOpen.store(true);
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
	EXPECT_EQ(log.Get(), (std::vector<FString> { "cook", "background" }));
}

/**
 * A Background step whose run waits in the pool becomes urgent - its request is escalated, or an Escalated request joins
 * it - and starts before the pool's Normal work, its one run handed over again. A raise that changes no queue of the pool
 * leaves the run where it is. Seen failing with the raise reaching the scheduler's queue alone (the step started after all
 * 8 fillers).
 */
TEST(BuildSchedulerTest, RaisingAStepWhoseRunWaitsInThePoolMovesItAheadOfThePoolsOtherWork)
{
	constexpr uint32 FillerCount = 8u;
	for (const bool bJoined : { false, true })
	{
		SCOPED_TRACE(bJoined ? "an Escalated request joins it" : "its request is escalated");
		SStubbornGate busy;
		SFillers fillers;
		std::atomic<uint32> fillersAtStart = ~0u;
		CRunLog log;
		jobs::CWorkerPool pool(Threads(1));
		CBuildScheduler scheduler(pool);
		SOutcomes outcomes;
		OccupyWorkers(pool, busy);
		fillers.bGo.store(true);
		fillers.Submit(pool, FillerCount);
		const auto step = [&] (CBuildStepContext& Context)
		{
			log.Add(Context.GetKey());
			fillersAtStart.store(fillers.Done.load());
			return SBuildStepResult::Success();
		};
		const uint64 request = scheduler.Request(MakeStep("step", step), EBuildPriority::Cook, outcomes.Collect());
		EXPECT_TRUE(scheduler.Escalate(request, EBuildPriority::Background));
		EXPECT_EQ(pool.GetStats().Dropped, 0u) << "the same queue of the pool: its run keeps its turn there";

		if (bJoined)
		{
			scheduler.Request(MakeStep("step", step), EBuildPriority::Escalated, outcomes.Collect());
		}
		else
		{
			EXPECT_TRUE(scheduler.Escalate(request, EBuildPriority::Escalated));
		}
		EXPECT_EQ(scheduler.FindStepState("step"), EBuildStepState::Running);
		EXPECT_EQ(scheduler.GetStats().Runs, 1u);
		busy.bOpen.store(true);
		ASSERT_TRUE(
			scheduler.PumpUntil([&] { return outcomes.List.size() == (bJoined ? 2u : 1u); }, TestTimeoutSeconds));
		EXPECT_EQ(fillersAtStart.load(), 0u) << "the raised step waited behind the pool's Normal work";
		EXPECT_EQ(log.Count("step"), 1u);
		EXPECT_TRUE(scheduler.IsIdle());
		EXPECT_TRUE(test::WaitUntil([&] { return fillers.Done.load() == FillerCount; }, WorkerTimeout));
	}
}

// The resolver, asked for a step that a running one has just named in its Need, may raise that very step (the build service
// escalates a record's Translate step there): its run has returned, so there is none to hand over again, and what it needs
// takes the new priority. Seen failing without the look whether there is a run (an access violation).
TEST(BuildSchedulerTest, AResolverMayRaiseTheStepWhoseNeedItAnswers)
{
	CBuildScheduler* self = nullptr;
	uint64 request = 0u;
	uint32 runs = 0u;
	jobs::CWorkerPool pool(Threads(1));
	CBuildScheduler scheduler(pool, [&] (FStringView Key) -> std::optional<SBuildStep>
	{
		if (Key == "needed")
		{
			EXPECT_TRUE(self->Escalate(request, EBuildPriority::Escalated));
			return MakeStep(Key, [] (CBuildStepContext&) { return SBuildStepResult::Success(); });
		}
		return MakeStep(Key, [&runs] (CBuildStepContext& Context)
		{
			++runs;
			return Context.FindInput("needed") != nullptr
				? SBuildStepResult::Success()
				: SBuildStepResult::Need({ "needed" });
		});
	});
	self = &scheduler;
	SOutcomes outcomes;
	request = scheduler.Request("asker", EBuildPriority::Background, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 1u; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.List[0].Outcome, EBuildOutcome::Succeeded) << Join(outcomes.List[0].Diagnostics).CStr();
	EXPECT_EQ(runs, 2u);
	EXPECT_EQ(scheduler.GetStats().Runs, 3u);
	EXPECT_TRUE(scheduler.IsIdle());
}

// A run that waits in the pool when a new epoch starts is dropped and handed over again; the scheduler looks for a place to
// take among the new run only, then and after the step has gone. Seen failing with the dropped run still taken for a waiting
// one (a step that no longer exists was looked up).
TEST(BuildSchedulerTest, ARunANewEpochDroppedIsNoLongerOneThatWaits)
{
	SStubbornGate busy;
	SStubbornGate busyAgain;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 1u;
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;
	OccupyWorkers(pool, busy);
	scheduler.Request(MakeStep("b1", QuickStep(log)), EBuildPriority::Background, outcomes.Collect());
	pool.BumpEpoch();
	scheduler.Tick();
	EXPECT_EQ(scheduler.GetStats().Reruns, 1u);
	EXPECT_EQ(scheduler.FindStepState("b1"), EBuildStepState::Running) << "handed over again";
	scheduler.Request(MakeStep("e1", QuickStep(log)), EBuildPriority::Escalated, outcomes.Collect());
	EXPECT_EQ(scheduler.FindStepState("b1"), EBuildStepState::Queued);
	EXPECT_EQ(scheduler.FindStepState("e1"), EBuildStepState::Running);
	busy.bOpen.store(true);
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));

	OccupyWorkers(pool, busyAgain);
	scheduler.Request(MakeStep("b2", QuickStep(log)), EBuildPriority::Background, outcomes.Collect());
	scheduler.Request(MakeStep("e2", QuickStep(log)), EBuildPriority::Escalated, outcomes.Collect());
	busyAgain.bOpen.store(true);
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 4u; }, TestTimeoutSeconds));
	EXPECT_EQ(log.Get(), (std::vector<FString> { "e1", "b1", "e2", "b2" }));
	EXPECT_TRUE(scheduler.IsIdle());
}

/**
 * A queued step takes the place of a run that waits in the pool as soon as its request is escalated, as a new Escalated
 * request's does, and so does the step an escalated request waits for: no Tick comes between, before which a worker could
 * start the run that waits. Seen failing with the escalation reaching the scheduler's queue alone (the step stayed queued).
 */
TEST(BuildSchedulerTest, EscalatingAQueuedRequestTakesTheWaitingRunsPlaceAtOnce)
{
	for (const bool bThroughANeed : { false, true })
	{
		SCOPED_TRACE(bThroughANeed ? "the step a waiting one needs" : "the request's own step");
		SGate asked;
		SStubbornGate busy;
		CRunLog log;
		CFakeSteps steps;
		steps.Add("background", QuickStep(log));
		steps.Add("input", QuickStep(log));
		steps.Add("asker", [&] (CBuildStepContext& Context)
		{
			if (Context.FindInput("input") == nullptr)
			{
				asked.Wait();
				return SBuildStepResult::Need({ "input" });
			}
			log.Add(Context.GetKey());
			return SBuildStepResult::Success();
		});
		jobs::CWorkerPool pool(Threads(1));
		SBuildSchedulerDesc desc;
		desc.MaxInFlight = 1u;
		CBuildScheduler scheduler(pool, steps.MakeResolver(), desc);
		SOutcomes outcomes;

		uint64 request = 0u;
		if (bThroughANeed)
		{
			request = scheduler.Request("asker", EBuildPriority::Cook, outcomes.Collect());
			ASSERT_TRUE(test::WaitUntil([&] { return asked.bReached.load(); }, WorkerTimeout));
			(void)pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [&busy] { busy.Wait(); });
			scheduler.Request("background", EBuildPriority::Background, outcomes.Collect());
			asked.Open();
			ASSERT_TRUE(PumpInShortRoundsUntil(scheduler, [&]
			{
				return scheduler.FindStepState("asker") == EBuildStepState::WaitingForInputs
					&& busy.Reached.load() == 1u;
			}));
		}
		else
		{
			OccupyWorkers(pool, busy);
			scheduler.Request("background", EBuildPriority::Background, outcomes.Collect());
			request = scheduler.Request("input", EBuildPriority::Cook, outcomes.Collect());
		}
		EXPECT_EQ(scheduler.FindStepState("background"), EBuildStepState::Running) << "it waits in the pool";
		EXPECT_EQ(scheduler.FindStepState("input"), EBuildStepState::Queued);

		EXPECT_TRUE(scheduler.Escalate(request, EBuildPriority::Escalated));
		EXPECT_EQ(scheduler.FindStepState("input"), EBuildStepState::Running) << "no place until the next Tick";
		EXPECT_EQ(scheduler.FindStepState("background"), EBuildStepState::Queued);
		busy.bOpen.store(true);
		ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
		EXPECT_EQ(
			log.Get(),
			(bThroughANeed
				? std::vector<FString> { "input", "asker", "background" }
				: std::vector<FString> { "input", "background" }));
		EXPECT_TRUE(scheduler.IsIdle());
	}
}

/**
 * A step of a class goes to the pool at High whatever its priority, so with every place taken it finds more runs that wait
 * behind it there: a Background tool step takes a Cook run's place, though the Background step of no class queued before it
 * cannot (it would go to that run's own queue of the pool), and starts before the pool's Normal work. It takes no place from
 * a step more urgent than itself, a Visible one's say, though the pool would start it before that one too. Seen failing with
 * the step's own priority taken for its queue of the pool (it stayed queued, and started after all 8 fillers), with the
 * search ended by the first step that finds no place, and with the steps' urgency not compared (the Visible run lost its
 * place).
 */
TEST(BuildSchedulerTest, AStepOfAClassTakesThePlaceOfALessUrgentRunThatWaitsInThePool)
{
	constexpr uint32 FillerCount = 8u;
	SStubbornGate busy;
	SFillers fillers;
	std::atomic<uint32> fillersAtTool = ~0u;
	CRunLog log;
	const auto toolStep = [&]
	{
		SBuildStep step = MakeStep("tool", [&] (CBuildStepContext& Context)
		{
			fillersAtTool.store(fillers.Done.load());
			log.Add(Context.GetKey());
			return SBuildStepResult::Success();
		});
		step.Admission = SBuildAdmission { FString("tool:Fake"), 1u };
		return step;
	};
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 1u;
	{
		jobs::CWorkerPool pool(Threads(1));
		CBuildScheduler scheduler(pool, nullptr, desc);
		SOutcomes outcomes;
		OccupyWorkers(pool, busy);
		fillers.bGo.store(true);
		fillers.Submit(pool, FillerCount);
		scheduler.Request(MakeStep("cook", QuickStep(log)), EBuildPriority::Cook, outcomes.Collect());
		scheduler.Request(MakeStep("background", QuickStep(log)), EBuildPriority::Background, outcomes.Collect());
		EXPECT_EQ(scheduler.FindStepState("cook"), EBuildStepState::Running);
		EXPECT_EQ(scheduler.FindStepState("background"), EBuildStepState::Queued);
		scheduler.Request(toolStep(), EBuildPriority::Background, outcomes.Collect());
		EXPECT_EQ(scheduler.FindStepState("tool"), EBuildStepState::Running)
			<< "the pool would start it before the run that has the place";
		EXPECT_EQ(scheduler.FindStepState("cook"), EBuildStepState::Queued);
		EXPECT_EQ(scheduler.FindStepState("background"), EBuildStepState::Queued);
		EXPECT_EQ(scheduler.GetAdmitted("tool:Fake"), 1u);
		EXPECT_EQ(scheduler.GetStats().Runs, 1u);
		busy.bOpen.store(true);
		ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 3u; }, TestTimeoutSeconds));
		EXPECT_EQ(log.Get(), (std::vector<FString> { "tool", "background", "cook" }));
		EXPECT_EQ(fillersAtTool.load(), 0u) << "the tool step waited behind the pool's Normal work";
		EXPECT_EQ(scheduler.GetAdmitted("tool:Fake"), 0u);
		EXPECT_TRUE(scheduler.IsIdle());
		EXPECT_TRUE(test::WaitUntil([&] { return fillers.Done.load() == FillerCount; }, WorkerTimeout));
	}
	SStubbornGate busyAgain;
	jobs::CWorkerPool pool(Threads(1));
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;
	OccupyWorkers(pool, busyAgain);
	scheduler.Request(MakeStep("visible", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
	scheduler.Request(toolStep(), EBuildPriority::Background, outcomes.Collect());
	EXPECT_EQ(scheduler.FindStepState("visible"), EBuildStepState::Running) << "it is the more urgent one";
	EXPECT_EQ(scheduler.FindStepState("tool"), EBuildStepState::Queued);
	busyAgain.bOpen.store(true);
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
	EXPECT_EQ(log.Get(), (std::vector<FString> { "tool", "background", "cook", "visible", "tool" }));
}

/**
 * WaitsForUnannouncedEnd tells an owner that pumps between its Tick and its sleep that the sleep must be short: a queued step
 * waits for a cancelled run of its key, or a step waits for its own run of an older epoch, and the pump that comes after that
 * run's end delivers nothing and leaves nothing to wake for. It holds only while a step waits so, and the next Tick starts
 * that step. Seen failing with either half of it missing.
 */
TEST(BuildSchedulerTest, AnOwnerIsToldThatAStepWaitsForTheEndOfARunNoCompletionTellsOf)
{
	for (const bool bOlderEpoch : { false, true })
	{
		SCOPED_TRACE(bOlderEpoch ? "a run of an older epoch" : "a cancelled run");
		SStubbornStep stubborn;
		jobs::CWorkerPool pool(Threads(2));
		CBuildScheduler scheduler(pool);
		SOutcomes outcomes;
		const uint64 first =
			scheduler.Request(MakeStep("Stubborn", stubborn.Make()), EBuildPriority::Visible, outcomes.Collect());
		ASSERT_TRUE(test::WaitUntil([&] { return stubborn.Gate.Reached.load() == 1u; }, WorkerTimeout));
		scheduler.Tick();
		EXPECT_FALSE(scheduler.WaitsForUnannouncedEnd()) << "its completion will tell";
		if (bOlderEpoch)
		{
			pool.BumpEpoch();
			scheduler.Tick();
		}
		else
		{
			EXPECT_TRUE(scheduler.Cancel(first));
			scheduler.Tick();
			EXPECT_FALSE(scheduler.WaitsForUnannouncedEnd()) << "nothing is queued";
			scheduler.Request(MakeStep("Stubborn", stubborn.Make()), EBuildPriority::Visible, outcomes.Collect());
			EXPECT_EQ(scheduler.FindStepState("Stubborn"), EBuildStepState::Queued);
			scheduler.Tick();
		}
		EXPECT_TRUE(scheduler.WaitsForUnannouncedEnd());

		stubborn.Gate.bOpen.store(true);
		ASSERT_TRUE(test::WaitUntil([&] { return pool.GetStats().Running == 0u; }, WorkerTimeout));
		EXPECT_EQ(pool.PumpCompletions(), 0u);
		EXPECT_FALSE(pool.WaitForCompletions(0.01)) << "the premise: the pump took the news of the run's end";
		EXPECT_TRUE(scheduler.WaitsForUnannouncedEnd()) << "nothing else tells the owner to go on";
		scheduler.Tick();
		EXPECT_FALSE(scheduler.WaitsForUnannouncedEnd());
		EXPECT_EQ(scheduler.FindStepState("Stubborn"), EBuildStepState::Running);
		ASSERT_TRUE(
			scheduler.PumpUntil([&] { return outcomes.List.size() == (bOlderEpoch ? 1u : 2u); }, TestTimeoutSeconds));
		EXPECT_EQ(outcomes.List.back().Outcome, EBuildOutcome::Succeeded);
		EXPECT_EQ(stubborn.Runs.load(), 2u);
		EXPECT_EQ(stubborn.Count.Most.load(), 1u);
	}
}

/**
 * What the pool drops when it drains (a module barrier) dies on the owner thread, and may ask the scheduler for work as it
 * goes: here it escalates a request whose run waited in the pool, and requests a new step. The pool takes nothing until the
 * drain is over, so what the scheduler hands over then is gone, with no completion to come. The next Tick queues both steps
 * again, and each runs once. Seen failing with the pool's answer to Submit not looked at: neither request ever completed.
 */
TEST(BuildSchedulerTest, WhatIsHandedToAPoolThatDrainsRunsOnceTheDrainIsOver)
{
	struct SWhenDropped
	{
		std::function<void()> Call;
		explicit SWhenDropped (std::function<void()> InCall)
			: Call(std::move(InCall))
		{}
		SWhenDropped (SWhenDropped&& Other) noexcept
			: Call(std::exchange(Other.Call, nullptr))
		{}
		SWhenDropped& operator= (SWhenDropped&&) = delete;
		~SWhenDropped ()
		{
			if (Call)
			{
				Call();
			}
		}
	};
	SStubbornGate busy;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 2u;   // a place for each of the two steps
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;
	OccupyWorkers(pool, busy);
	const uint64 waiting =
		scheduler.Request(MakeStep("waiting", QuickStep(log)), EBuildPriority::Background, outcomes.Collect());
	uint64 late = 0u;
	(void)pool.Submit(jobs::EWorkPriority::Normal, jobs::NoCancelGroup, [dropped = SWhenDropped([&]
	{
		EXPECT_TRUE(scheduler.Escalate(waiting, EBuildPriority::Escalated));
		late = scheduler.Request(MakeStep("late", QuickStep(log)), EBuildPriority::Visible, outcomes.Collect());
		busy.bOpen.store(true);   // the drain waits for the running task too
	})] {});

	pool.CancelAllAndDrain();
	ASSERT_NE(late, 0u) << "the premise: the drain dropped the task";
	EXPECT_TRUE(log.Get().empty());
	EXPECT_TRUE(scheduler.WaitsForUnannouncedEnd())
		<< "nothing tells that the two refused steps are to be queued again";
	EXPECT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, 10.0)) << "a request never completed";
	ASSERT_NE(outcomes.Find(waiting), nullptr);
	ASSERT_NE(outcomes.Find(late), nullptr);
	EXPECT_EQ(outcomes.Find(waiting)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(outcomes.Find(late)->Outcome, EBuildOutcome::Succeeded);
	EXPECT_EQ(log.Count("waiting"), 1u);
	EXPECT_EQ(log.Count("late"), 1u);
	EXPECT_EQ(scheduler.GetStats().Reruns, 2u);
	EXPECT_EQ(scheduler.GetStats().Running, 0u);
	EXPECT_TRUE(scheduler.IsIdle());
}

/**
 * With jobs::ECommitOrder::Sequence (a tool whose output has to be reproducible) a step that has returned keeps its place
 * under the limit until the pool delivers its completion, after those of all the work before it: so which step starts next
 * follows from the order of the work, not from which worker was faster. Here b has returned while a, before it, still runs;
 * c starts only once a has returned too. Seen failing with a place freed as soon as its step returns.
 */
TEST(BuildSchedulerTest, InSequenceOrderAReturnedStepKeepsItsPlaceUntilItsTurn)
{
	SGate gate;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(3));
	pool.SetCommitOrder(jobs::ECommitOrder::Sequence);
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 2u;
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;
	scheduler.Request(MakeStep("a", GatedStep(gate, log)), EBuildPriority::Cook, outcomes.Collect());
	scheduler.Request(MakeStep("b", QuickStep(log)), EBuildPriority::Cook, outcomes.Collect());
	scheduler.Request(MakeStep("c", QuickStep(log)), EBuildPriority::Cook, outcomes.Collect());
	ASSERT_TRUE(test::WaitUntil(
		[&] { return gate.bReached.load() && log.Count("b") == 1u && pool.GetStats().Running == 1u; }, WorkerTimeout));
	(void)scheduler.PumpUntil([] { return false; }, 0.05);
	EXPECT_EQ(scheduler.FindStepState("c"), EBuildStepState::Queued)
		<< "it started because b's worker was faster than a's";
	EXPECT_EQ(log.Count("c"), 0u);
	gate.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 3u; }, TestTimeoutSeconds));
	EXPECT_EQ(log.Count("c"), 1u);
	EXPECT_TRUE(scheduler.IsIdle());
}

/**
 * With jobs::ECommitOrder::Sequence no run is taken back from the pool either: whether a worker has started it depends on
 * the workers' speed, and the order in which a cook starts its builds and its tools' exports must not. A more urgent step
 * waits for its place, and a run keeps the turn it got in the pool when its step is raised. Seen failing with the take-back
 * allowed for a place (the tool step went first) and for a raise (the run went ahead of the pool's Normal work).
 */
TEST(BuildSchedulerTest, InSequenceOrderNoRunIsTakenBackFromThePool)
{
	constexpr uint32 FillerCount = 8u;
	SStubbornGate busy;
	SFillers fillers;
	std::atomic<uint32> fillersAtCook = ~0u;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	pool.SetCommitOrder(jobs::ECommitOrder::Sequence);
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 1u;
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;
	OccupyWorkers(pool, busy);
	fillers.bGo.store(true);
	fillers.Submit(pool, FillerCount);
	const uint64 cook = scheduler.Request(MakeStep("cook", [&] (CBuildStepContext& Context)
	{
		fillersAtCook.store(fillers.Done.load());
		log.Add(Context.GetKey());
		return SBuildStepResult::Success();
	}), EBuildPriority::Cook, outcomes.Collect());
	SBuildStep tool = MakeStep("tool", QuickStep(log));
	tool.Admission = SBuildAdmission { FString("tool:Fake"), 1u };
	scheduler.Request(std::move(tool), EBuildPriority::Background, outcomes.Collect());
	EXPECT_EQ(scheduler.FindStepState("cook"), EBuildStepState::Running);
	EXPECT_EQ(scheduler.FindStepState("tool"), EBuildStepState::Queued);
	EXPECT_TRUE(scheduler.Escalate(cook, EBuildPriority::Escalated));

	busy.bOpen.store(true);
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 2u; }, TestTimeoutSeconds));
	EXPECT_EQ(log.Get(), (std::vector<FString> { "cook", "tool" }));
	EXPECT_EQ(fillersAtCook.load(), FillerCount) << "the raised run left its turn in the pool";
	EXPECT_TRUE(scheduler.IsIdle());
}

/**
 * Requests, cancels, escalations and new epochs at random over a few keys, whose steps now and then ignore their cancel or
 * need another key, two of them of one admission class, on a pool that is busy with other work too: whatever a worker and
 * the owner thread do at the same moment, no key ever has two runs alive, never more steps run than the limit, and never
 * two of the class. Every request gets one outcome, and at the end every place is free again: as many steps as the limit
 * allows run at once.
 */
TEST(BuildSchedulerTest, RandomCancelsAndRaisesNeverRunAKeyTwiceAtOnceNorPassTheLimitNorLoseAPlace)
{
	constexpr uint32 KeyCount = 8u;
	constexpr uint32 Limit = 3u;
	constexpr uint32 Rounds = 4000u;
	SClassCount perKey[KeyCount];
	SClassCount all;
	SClassCount ofClass;
	std::atomic<uint32> runs = 0u;
	SStubbornGate last;
	jobs::CWorkerPool pool(Threads(5));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = Limit;
	const auto keyOf = [] (uint32 I) { return FString::Format("k{}", I); };
	CBuildScheduler scheduler(pool, [&] (FStringView Key) -> std::optional<SBuildStep>
	{
		const uint32 index = static_cast<uint32>(Key.Last() - '0');
		const bool bOfClass = index == 4u || index == 5u;
		SBuildStep step = MakeStep(Key, [&, index, bOfClass] (CBuildStepContext& Context)
		{
			all.Enter();
			perKey[index].Enter();
			if (bOfClass)
			{
				ofClass.Enter();
			}
			const uint32 run = runs.fetch_add(1u);
			const bool bIgnoresCancel = run % 5u == 0u;
			const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds((run * 2654435761u) % 300u);
			while (std::chrono::steady_clock::now() < end && (bIgnoresCancel || !CBuildStepContext::IsCancelled()))
			{
				std::this_thread::yield();
			}
			const bool bNeeds = index % 4u == 3u && Context.FindInput(keyOf(index - 1u)) == nullptr;
			if (bOfClass)
			{
				ofClass.Leave();
			}
			perKey[index].Leave();
			all.Leave();
			return bNeeds ? SBuildStepResult::Need({ keyOf(index - 1u) }) : SBuildStepResult::Success();
		});
		if (bOfClass)
		{
			step.Admission = SBuildAdmission { FString("class"), 1u };
		}
		return step;
	}, desc);
	std::map<uint64, uint32> outcomes;
	std::vector<uint64> made;
	std::mt19937 random(20261223u);
	for (uint32 round = 0u; round < Rounds; ++round)
	{
		const uint32 what = random() % 100u;
		if (what < 55u)
		{
			made.push_back(scheduler.Request(
				keyOf(random() % KeyCount), static_cast<EBuildPriority>(random() % BuildPriorityCount),
				[&outcomes] (const SBuildOutcome& Outcome) { ++outcomes[Outcome.Request]; }));
		}
		else if (what < 75u && !made.empty())
		{
			(void)scheduler.Cancel(made[made.size() - 1u - random() % std::min<size_t>(made.size(), 12u)]);
		}
		else if (what < 85u && !made.empty())
		{
			(void)scheduler.Escalate(
				made[made.size() - 1u - random() % std::min<size_t>(made.size(), 12u)],
				static_cast<EBuildPriority>(random() % 2u));
		}
		else if (what < 90u)
		{
			(void)pool.Submit(
				jobs::EWorkPriority::Normal, jobs::NoCancelGroup,
				[] { std::this_thread::sleep_for(std::chrono::microseconds(100)); });
		}
		else if (what < 91u)
		{
			pool.BumpEpoch();
		}
		else
		{
			(void)scheduler.PumpUntil([] { return false; }, 0.0005);
		}
		ASSERT_LE(scheduler.GetStats().Running, Limit) << "round " << round;
	}
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.size() == made.size(); }, TestTimeoutSeconds));
	ASSERT_TRUE(scheduler.PumpUntil([&] { return scheduler.GetStats().Running == 0u; }, TestTimeoutSeconds));
	for (const auto& [request, count] : outcomes)
	{
		EXPECT_EQ(count, 1u) << "request " << request;
	}
	for (uint32 i = 0u; i < KeyCount; ++i)
	{
		EXPECT_LE(perKey[i].Most.load(), 1u) << "two runs of k" << i << " at once";
	}
	EXPECT_LE(all.Most.load(), Limit) << "more steps ran at once than the limit allows";
	EXPECT_EQ(ofClass.Most.load(), 1u) << "two steps of the class at once";
	EXPECT_EQ(scheduler.GetAdmitted("class"), 0u) << "a place of the class was lost";
	EXPECT_TRUE(scheduler.IsIdle());

	for (uint32 i = 0u; i < Limit + 1u; ++i)
	{
		scheduler.Request(MakeStep(FString::Format("last{}", i), [&last] (CBuildStepContext&)
		{
			last.Wait();
			return SBuildStepResult::Success();
		}), EBuildPriority::Visible, [&outcomes] (const SBuildOutcome& Outcome) { ++outcomes[Outcome.Request]; });
	}
	EXPECT_TRUE(PumpInShortRoundsUntil(scheduler, [&] { return last.Reached.load() == Limit; })) << "a place was lost";
	EXPECT_EQ(scheduler.GetStats().Queued, 1u);
	last.bOpen.store(true);
	ASSERT_TRUE(scheduler.PumpUntil([&] { return scheduler.IsIdle(); }, TestTimeoutSeconds));
}

// A step of a class holds its class's place from the moment Admit hands it to the pool, so it must not wait there behind the
// pool's other work (M9c cross-piece review, admission-1): the pool's one worker busy and a Normal backlog queued behind it
// (the registry's Analyze batches, Visible builds), a Background step of a class of limit 1 is admitted, then an Escalated
// step of the same class is requested. Both start before the backlog drains: the Background one first, then the Escalated
// one as soon as the place is free. Each filler waits (at most 5 s) for the Escalated step's admission, so the backlog drains
// only once that happened, or late. Seen failing at 290572ee (the Background step went to the pool at Low): both class steps
// started after all 8 fillers, once the first one's 5 s had run out.
TEST(BuildSchedulerTest, AnAdmittedStepOfAClassRunsAheadOfThePoolsNormalWorkSoAnEscalatedStepOfItsClassWaitsOnlyForIt)
{
	constexpr uint32 FillerCount = 8u;
	SGate blocker;
	std::atomic<bool> bEscalatedAdmitted = false;
	std::atomic<uint32> fillersDone = 0u;
	std::atomic<uint32> fillersAtBackground = ~0u;
	std::atomic<uint32> fillersAtEscalated = ~0u;
	CRunLog log;
	jobs::CWorkerPool pool(Threads(1));
	SBuildSchedulerDesc desc;
	desc.MaxInFlight = 4u;   // only the class's place holds the Escalated step back
	CBuildScheduler scheduler(pool, nullptr, desc);
	SOutcomes outcomes;

	(void)pool.Submit(jobs::EWorkPriority::Normal, jobs::NoCancelGroup, [&blocker] { blocker.Wait(); });
	ASSERT_TRUE(test::WaitUntil([&] { return blocker.bReached.load(); }, WorkerTimeout));
	const auto fillerDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	for (uint32 i = 0u; i < FillerCount; ++i)
	{
		(void)pool.Submit(
			jobs::EWorkPriority::Normal, jobs::NoCancelGroup, [&bEscalatedAdmitted, &fillersDone, fillerDeadline]
		{
			while (!bEscalatedAdmitted.load() && std::chrono::steady_clock::now() < fillerDeadline)
			{
				std::this_thread::sleep_for(std::chrono::microseconds(100));
			}
			fillersDone.fetch_add(1u);
		});
	}
	const auto classStep = [&] (FStringView Key, std::atomic<uint32>& FillersAtStart)
	{
		SBuildStep step = MakeStep(Key, [&log, &fillersDone, &FillersAtStart] (CBuildStepContext& Context)
		{
			FillersAtStart.store(fillersDone.load());
			log.Add(Context.GetKey());
			return SBuildStepResult::Success(Bytes("class"));
		});
		step.Admission = SBuildAdmission { FString("tool:Fake"), 1u };
		return step;
	};
	scheduler.Request(
		classStep("tool.background", fillersAtBackground), EBuildPriority::Background, outcomes.Collect());
	scheduler.Request(classStep("tool.escalated", fillersAtEscalated), EBuildPriority::Escalated, outcomes.Collect());
	EXPECT_EQ(scheduler.GetAdmitted("tool:Fake"), 1u);
	EXPECT_EQ(scheduler.FindStepState("tool.escalated"), EBuildStepState::Queued) << "its class's place is taken";

	blocker.Open();
	ASSERT_TRUE(scheduler.PumpUntil([&]
	{
		if (scheduler.FindStepState("tool.escalated") == EBuildStepState::Running)
		{
			bEscalatedAdmitted.store(true);   // the fillers may go now
		}
		return outcomes.List.size() == 2u;
	}, TestTimeoutSeconds));
	EXPECT_EQ(log.Get(), (std::vector<FString> { "tool.background", "tool.escalated" }));
	EXPECT_EQ(fillersAtBackground.load(), 0u) << "the admitted Background step waited behind the pool's Normal work";
	EXPECT_LT(fillersAtEscalated.load(), FillerCount) << "the Escalated step waited for the whole Normal backlog";
	for (const SBuildOutcome& outcome : outcomes.List)
	{
		EXPECT_EQ(outcome.Outcome, EBuildOutcome::Succeeded) << outcome.Key.CStr();
	}
	EXPECT_EQ(scheduler.GetAdmitted("tool:Fake"), 0u);
	EXPECT_TRUE(test::WaitUntil([&] { return fillersDone.load() == FillerCount; }, WorkerTimeout));
}

// The resolver sees the priority of what it resolves a step for: a request's, or the inherited priority of the step whose
// Need names the key (GetResolvePriority); none outside it. Seen failing with the priority not set around the Need's
// resolve (nullopt).
TEST(BuildSchedulerTest, TheResolverSeesThePriorityItResolvesFor)
{
	CRunLog log;
	std::map<FString, std::optional<EBuildPriority>> seen;
	CBuildScheduler* self = nullptr;
	jobs::CWorkerPool pool(Threads(2));
	CBuildScheduler scheduler(pool, [&] (FStringView Key) -> std::optional<SBuildStep>
	{
		seen[FString(Key)] = self->GetResolvePriority();
		if (Key == "needed")
		{
			return MakeStep(Key, QuickStep(log));
		}
		return MakeStep(Key, [] (CBuildStepContext& Context)
		{
			return Context.FindInput("needed") != nullptr
				? SBuildStepResult::Success()
				: SBuildStepResult::Need({ "needed" });
		});
	});
	self = &scheduler;
	SOutcomes outcomes;
	EXPECT_FALSE(scheduler.GetResolvePriority().has_value());
	scheduler.Request("asker", EBuildPriority::Escalated, outcomes.Collect());
	ASSERT_TRUE(scheduler.PumpUntil([&] { return outcomes.List.size() == 1u; }, TestTimeoutSeconds));
	EXPECT_EQ(outcomes.List[0].Outcome, EBuildOutcome::Succeeded) << Join(outcomes.List[0].Diagnostics).CStr();
	ASSERT_TRUE(seen["asker"].has_value());
	EXPECT_EQ(*seen["asker"], EBuildPriority::Escalated);
	ASSERT_TRUE(seen["needed"].has_value()) << "no priority around the Need's resolve";
	EXPECT_EQ(*seen["needed"], EBuildPriority::Escalated) << "the asker's inherited priority";
	EXPECT_FALSE(scheduler.GetResolvePriority().has_value());
}
