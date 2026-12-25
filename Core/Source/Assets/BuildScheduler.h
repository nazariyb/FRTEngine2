#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Functional/UniqueFunction.h"
#include "Jobs/WorkerPool.h"
#include "Platform/ModuleRelease.h"


/**
 * The build scheduler (design §7.8, §7.3, §7.9): decides which build step runs next, runs it on the
 * worker pool, and hands each request its outcome on the owner thread. A skeleton: a step is a callable
 * with a key, nothing more - no DDC lookups, BuildState, registry or diagnostics records yet (M2 on).
 *
 * Owner thread. The scheduler lives on the thread that owns the worker pool (the main thread in the
 * engine, the AssetTool loop) and is ticked by its pump: Tick() admits steps and commits outcomes, the
 * pool's PumpCompletions() delivers finished steps to it. Every wait is a pump loop (PumpUntil), never a
 * block on a step, so a step that needs another step is built by the same loop that waits (§7.3: nothing
 * ever waits on the worker pool alone).
 *
 * Requests carry (priority, sequence): EBuildPriority, then the order they were made in. Steps run in
 * that order, as many at once as MaxInFlight allows (the pool's thread count by default), and the steps
 * a step needs inherit the best (priority, sequence) of whatever waits for them. Escalate raises a
 * waiting request - a load that has become blocking - and everything it needs with it.
 *
 * The limit. A run takes one of MaxInFlight places when it is handed to the pool and keeps it until its completion is
 * pumped (a cancelled one: until it drains, see Cancellation), so the step functions running at once never exceed the
 * limit. A run that no worker has started yet does not count against a more urgent step that the pool would start before
 * it: it may wait there behind any amount of other work (the registry's Analyze batches), and a load that blocks must not
 * wait for that too. When every place is taken, the most urgent queued step whose run would go to a queue of the pool
 * before that of the least urgent such run takes its place, and that run's step goes back to the scheduler's queue. So a
 * step waits for running functions, for steps more urgent than it, or behind runs the pool starts first anyway. A run in
 * the same queue of the pool (Cook and Background share the lowest) stays: the pool's queues are first in, first out, and
 * taking it back would only lose its turn there; a step of a class goes to the highest (see Admission), so it finds the
 * runs of less urgent steps in both others. Likewise a step raised while its run waits in the pool is handed over again at
 * its new priority. One atomic exchange decides whether a worker starts a run or the scheduler takes it back, so a started
 * step is never stopped for a more urgent one. A step that has returned holds its place until the next pump delivers its
 * completion. With jobs::ECommitOrder::Sequence that is after the completions of all the pool's work before it, and no run
 * is taken back for a more urgent step, on purpose: which step a reproducible tool starts next then follows from the order of
 * its work, not from which worker was faster. That holds for steps that run to their end. One that is let go of while its run
 * is out (its request was cancelled, or the step that needed it failed for another input) gives its place back as soon as that
 * run has ended or will never start, and when that is, the workers decide.
 *
 * Steps. A step's key names it: two requests for the same key share one run (the second joins the first,
 * §7.6 "build once"; but see Stamps), and its run callable gets a CBuildStepContext. A step never spawns tasks and never
 * blocks on another step (§7.3, HH 166): when it finds that it needs other steps' outputs, it returns
 * Need(keys). The scheduler builds those first - asking the resolver for any key it has no step for yet -
 * and then runs the step again, whose context now offers their outputs (FindInput). A step restarts at
 * most MaxBuildStepRestarts times; needing inputs once more after that, or needing a step that (through
 * its own needs) waits for this one, fails it with a cycle error instead of waiting forever. A step whose
 * input failed or was cancelled fails without running again.
 *
 * Stamps (§7.9 "Cancellation": a newer request is never answered by an older result). A key names a step, not what
 * its plan read, so a step may carry the revision of what its plan read (SBuildStep::Stamp; the build service: the
 * registry's revision when it planned the step; 0: none). When a step finishes, its stamp folds in the stamp of every
 * step it needed, whatever their final state: the oldest of them is what its result rests on, and its outcome carries
 * it (SBuildOutcome::Stamp), so whoever commits it can tell how old it is. A finished step whose stamp is older than
 * the stamp of what asks for its key - a request (Request's Stamp, or its step's) or a step that names the key in a
 * Need (that step's own stamp) - stops answering the key, as DetachFinished does (what holds it keeps it, by id), and
 * the asker gets a new step: the one its request gives, or the resolver's. An unfinished step is joined whatever its
 * stamp, so two runs of one key never run at once; its outcome's stamp says how old it is. A stamp of 0 on either side
 * keeps the join, as without stamps.
 *
 * Repairs. A step may fail on something its key does not name and a repair brings back: the build service's stored output
 * of a step it needed, gone or damaged. Its run says so (SBuildStepResult::bRepairable), and the failure is then no answer
 * to whoever asks for the key next: once it finished, the step stops answering the key, as one older than its asker does
 * (see Stamps), so a later request or need gets a new step, which finds what was repaired, never the old failure again,
 * however long a request keeps the failed step. What waited for the step fails with it, and is repairable for the same
 * reason, down a chain of needs whatever joined it when; each such request's outcome says so (SBuildOutcome::bRepairable),
 * and running it again is up to its owner, which has the repair made and decides how often. A step that fails for its own
 * reason goes on answering its key as before.
 *
 * Cancellation. Cancel(request) ends the request (its outcome is Cancelled) and releases its step, which
 * is cancelled only when nothing else needs it - no other request, no step waiting for its output (§7.9:
 * "cancelled only when no other request pins its output"). A cancelled step's queued run is dropped, a
 * running one sees IsCancelled() and its result is discarded, and the steps it needed are released in
 * turn. A run may go on after its cancel (it polls late, or never, as a tool's export): it drains. Until it
 * has let go of the step's callable it holds its place under MaxInFlight and its class's (see Admission), and
 * its key is not admitted: a new step for the key waits in the queue, and steps of other keys pass it. So two
 * runs of one key never run at once, whether one of them was cancelled or not, and the runs on workers never
 * exceed the limit. A draining run counts as Running (GetStats), and PumpUntil goes on for it, so who waits
 * until nothing runs any more waits for it too; it is no step, so IsIdle does not count it. An owner that wants
 * the requests whose step has started finished and nothing else started (an exit) cancels its requests with
 * CancelUnstarted: the same exchange as in The limit tells a requested step on a worker, which goes on and commits,
 * from one that waits in the pool. A step on a worker that only a request cancelled so needs is no exception to the
 * above: nothing needs it any more, so it is cancelled too and its result discarded.
 *
 * Admission (M9c decision 17; §7.8, §7.3 "the per-tool queue"). A step may carry an admission class
 * (SBuildStep::Admission): the steps of one class run at most its Limit at once - 1 for the serial class of a builder
 * that is not thread-safe (SAssetBuilderInfo::bThreadSafe false), the tool's process limit for the steps that run an
 * external tool (SToolStatus::ProcessLimit) - so a tool step blocks at most that many workers, and the tool's bridge
 * never queues. Admit starts queued steps in (priority, sequence) order and passes over one whose class is full: it
 * stays queued in its place, and steps of other classes, and of none, start beside it. The one queue for both: no
 * second admission queue exists anywhere. A class's place is held from a step's start until its run has let go of the
 * step's callable: a running step cancelled because nothing needs it any more (it may go on to its end, as a tool's export
 * does) drains with its class's place (see Cancellation), so the runs of one class never exceed its limit.
 * A cancelled queued step is dropped, never started. A step of a class goes to the pool at High,
 * whatever its own priority: its place is taken when it is handed to the pool, not when a worker starts it, so a Background
 * step holding its class's only place must not wait behind the pool's Normal and Low work while an Escalated step of its
 * class waits for it (M9c cross-piece review, admission-1). At most the classes' limits together run so (one per serial
 * class, a tool's process limit), and a tool step's worker mostly waits on its process.
 *
 * Epochs. The pool discards, unrun, the completion of a task submitted before its epoch moved on
 * (CWorkerPool::BumpEpoch, CancelAllAndDrain: a game-module reload, §6.7), so a step running across a new
 * epoch never reports back. Each Tick looks for such steps: it cancels the run (it may stop early; its
 * result goes unused) and, once the run has let go of the step's callable - returned, or been dropped
 * unstarted - queues the step again, so its requests still complete ("their work re-queued", §5.9) and the
 * callable still never runs twice at once. A run the pool refuses, since it drains and what it drops asks for a
 * step as it goes, is queued again the same way.
 *
 * Commit order. Every request's OnComplete runs exactly once, in a Tick on the owner thread, with its
 * outcome - Succeeded, Failed or Cancelled - unless the scheduler is destroyed first. Interactively
 * (jobs::ECommitOrder::Completion) each Tick commits every request that has finished, in sequence order;
 * deterministic runs and reproducible tools (jobs::ECommitOrder::Sequence) commit strictly in request
 * order, a finished request waiting for every earlier one (§7.8 "Commit order", §8.10). The order is the
 * pool's (CWorkerPool::GetCommitOrder) unless SBuildSchedulerDesc names one, so a deterministic host sets
 * it once, on the pool, for builds and for the work it submits to the pool directly. OnComplete may
 * make, cancel or escalate requests.
 *
 * Memory and threads: std containers and the CRT heap only; every function on the owner thread. A step's
 * callable runs on a worker and must follow the worker rules (Jobs/WorkerPool.h: no TLSF, TArray,
 * TRefShared or world); its result is moved back to the owner thread, and the outputs it reads through
 * FindInput are immutable, shared with the scheduler.
 *
 * Modules. A scheduler is a module-release listener (Platform/ModuleRelease.h) from its construction to its
 * destruction, so whoever owns one has it released with every game module, as the asset registry is: at Gate it
 * cancels every open request (before the barrier's CancelAllAndDrain, so no step's callable - possibly the module's
 * code - runs again); in Callbacks it cancels what was requested since and destroys, unrun, the OnComplete callbacks
 * and the resolver whose code lies in the image. The cancelled requests still commit Cancelled at the next Tick,
 * running the OnComplete callbacks that are not the module's. A request whose step finished but has not committed yet
 * cannot be cancelled; it holds no step callable, which a step drops once it is final. A barrier with an empty image
 * (a load that released no module, GameModule.h) unloads no code: the scheduler cancels nothing, and the runs its drain
 * stopped run again in the new epoch, as after any drain.
 */
namespace frt::assets
{
// Ordered most urgent first: Escalated < Visible < Background < Cook.
enum class EBuildPriority : uint8
{
	Escalated,    // a blocking load or a scripted frame waits for it
	Visible,      // a load or a visible thumbnail
	Background,   // the warm pass
	Cook,         // the cooker, behind everything interactive
};

inline constexpr uint32 BuildPriorityCount = 4u;

// How many times a step may be run again after returning Need, before it fails as a cycle (§7.3).
inline constexpr uint32 MaxBuildStepRestarts = 3u;

// What a step's run returned.
enum class EBuildStepStatus : uint8
{
	Succeeded,
	Failed,
	NeedInputs,   // NeededSteps must be built first; then the step runs again
};

struct SBuildStepResult
{
	EBuildStepStatus Status = EBuildStepStatus::Succeeded;
	bool bRepairable = false;             // Failed: on what a repair brings back (see Repairs in the class comment)
	std::vector<uint8> Output;            // Succeeded: the step's output (opaque here; values and records later)
	std::vector<FString> Diagnostics;     // problems, as text lines until structured diagnostics are stored per step
	std::vector<FString> NeededSteps;     // NeedInputs: the keys of the steps to build first

	[[nodiscard]] FRT_CORE_API static SBuildStepResult Success (std::vector<uint8> Output = {});
	[[nodiscard]] FRT_CORE_API static SBuildStepResult Failure (FString Message);
	[[nodiscard]] FRT_CORE_API static SBuildStepResult Need (std::vector<FString> Steps);
};

/**
 * What a step's run gets, on its worker. Read-only, owned by the run: the outputs it offers are
 * immutable and stay alive while the run holds the context.
 */
class FRT_CORE_API CBuildStepContext
{
public:
	[[nodiscard]] FStringView GetKey () const noexcept { return Key; }
	// 0 on the first run; n after the n-th restart.
	[[nodiscard]] uint32 GetRestartCount () const noexcept { return RestartCount; }
	// The step was cancelled (CWorkerPool::IsCancelled): long work polls it and returns early.
	[[nodiscard]] static bool IsCancelled () noexcept;
	// The output of a step this one named in an earlier Need, which succeeded; nullptr for any other key.
	[[nodiscard]] const std::vector<uint8>* FindInput (FStringView StepKey) const noexcept;

private:
	friend class CBuildScheduler;

	FString Key;
	uint32 RestartCount = 0u;
	std::vector<std::pair<FString, std::shared_ptr<const std::vector<uint8>>>> Inputs;
};

using FBuildStepFunction = TUniqueFunction<SBuildStepResult (CBuildStepContext& Context)>;

// A step's admission class (see Admission in the class comment): an empty Class admits the step whenever a worker is free;
// otherwise at most Limit steps of Class run at once (a Limit of 0 counts as 1).
struct SBuildAdmission
{
	FString Class;
	uint32 Limit = 0u;
};

// A step: its key and what runs it. The callable may run more than once (restarts), never twice at once.
struct SBuildStep
{
	FString Key;
	FBuildStepFunction Run;
	// The revision of what its plan read (see Stamps in the class comment); 0: none.
	uint64 Stamp = 0u;
	// Its admission class (see Admission in the class comment); fixed when its step is made.
	SBuildAdmission Admission;
};

// The step for a key that a running step needs, or nullopt when there is none (the needing step fails).
using FBuildStepResolver = TUniqueFunction<std::optional<SBuildStep> (FStringView Key)>;

enum class EBuildOutcome : uint8
{
	Succeeded,
	Failed,
	Cancelled,
};

// What a request's OnComplete gets.
struct SBuildOutcome
{
	uint64 Request = 0u;
	FString Key;
	EBuildOutcome Outcome = EBuildOutcome::Cancelled;
	// Failed: its step, or one that step needed at any depth, failed on what a repair brings back (see Repairs in the class
	// comment), so a new request may succeed.
	bool bRepairable = false;
	std::shared_ptr<const std::vector<uint8>> Output;   // Succeeded: the step's output, shared with other requests for it
	std::vector<FString> Diagnostics;
	uint32 Restarts = 0u;                               // how often the step ran again after needing inputs
	// The oldest non-zero stamp of its step and of every step that step needed, failed and cancelled ones included (0: none,
	// and for a request cancelled or with no step): the oldest plan the outcome rests on (see Stamps in the class comment).
	uint64 Stamp = 0u;
};

using FBuildCompletion = TUniqueFunction<void (const SBuildOutcome& Outcome)>;

// Where a step is (tests, panels).
enum class EBuildStepState : uint8
{
	Queued,             // waiting for a place under the limit, or in its admission class
	Running,            // handed to the pool: on a worker, or waiting there for one (see The limit in the class comment;
	                    // CancelUnstarted tells the two apart)
	WaitingForInputs,   // returned Need; restarts once its inputs have finished
	Succeeded,
	Failed,
	Cancelled,
};

struct SBuildSchedulerDesc
{
	// Steps on workers at once; 0: the pool's thread count (see The limit in the class comment).
	uint32 MaxInFlight = 0u;
	// Unset: the pool's, when the scheduler is made (see the class comment).
	std::optional<jobs::ECommitOrder> CommitOrder;
};

// Counts since construction, and the state now.
struct SBuildSchedulerStats
{
	uint64 Requests = 0u;
	uint64 StepsCreated = 0u;
	uint64 Runs = 0u;          // step runs handed to the pool and not taken back unstarted, restarts and reruns included
	uint64 Restarts = 0u;
	uint64 Reruns = 0u;        // runs queued again: the pool's epoch moved on while they ran, discarding their results
	uint64 Succeeded = 0u;     // steps
	uint64 Failed = 0u;        // steps
	uint64 Cancelled = 0u;     // steps
	uint64 Committed = 0u;     // requests whose OnComplete ran
	uint32 Queued = 0u;
	uint32 Running = 0u;       // cancelled runs still draining included (see Cancellation in the class comment)
	uint32 Waiting = 0u;
	uint32 OpenRequests = 0u;
};

class FRT_CORE_API CBuildScheduler final : public platform::IModuleReleaseListener
{
public:
	// On the pool's owner thread, which is the main thread wherever a module can be released. Resolver may be empty:
	// then only steps given to Request exist. Adds the scheduler to the module-release listeners.
	CBuildScheduler (jobs::CWorkerPool& Pool, FBuildStepResolver Resolver = nullptr, const SBuildSchedulerDesc& Desc = {});
	// Cancels everything; OnComplete callbacks still waiting are destroyed without running. Removes the listener.
	~CBuildScheduler () override;

	CBuildScheduler (const CBuildScheduler&) = delete;
	CBuildScheduler& operator= (const CBuildScheduler&) = delete;

	/**
	 * Requests a step's output and returns the request (its sequence number, from 1). The step joins
	 * an existing one with the same key (Step.Run is then dropped unused), unless that one finished with
	 * a stamp older than Step.Stamp (see Stamps) or failed repairably (see Repairs); otherwise it is new.
	 * The second form asks the resolver for the step (OnComplete gets Failed when there is none), Stamp
	 * being the asker's.
	 */
	uint64 Request (SBuildStep Step, EBuildPriority Priority, FBuildCompletion OnComplete = nullptr);
	uint64 Request (FStringView Key, EBuildPriority Priority, FBuildCompletion OnComplete = nullptr, uint64 Stamp = 0u);

	// Ends the request with Cancelled (committed in the next Tick) and releases its step. False when
	// it already finished or does not exist.
	bool Cancel (uint64 Request);
	// Raises a request (and what it needs) to Priority, when that is more urgent, and starts what may start
	// now. False when it already finished or does not exist.
	bool Escalate (uint64 Request, EBuildPriority Priority);
	// Cancels every open request, starting none of their steps: the workers it frees wait for the next Tick.
	void CancelAll ();
	// The same for these requests alone; one that has finished or does not exist is passed over.
	void CancelAll (std::span<const uint64> RequestIds);
	/**
	 * CancelAll for those of these requests whose step no worker has started: one that is queued, waits for inputs, or was
	 * handed to the pool and waits there, whose run then never starts. A requested step on a worker goes on, and its request
	 * with it; one on a worker that only the cancelled requests need, an input they waited for, is cancelled with them. A
	 * run of an older epoch, whose result nobody gets (see Epochs), counts as not started. A step that another request or
	 * step still needs goes back to the queue. Returns how many requests it cancelled.
	 */
	uint32 CancelUnstarted (std::span<const uint64> RequestIds);
	// The finished step with Key stops answering it: the next Request or Need of Key gets a new step (the one Request is
	// given, or the resolver's), while the requests and steps that hold this one keep it, and its output, until they let go
	// (what a finished step older than its asker, or one that failed repairably, gets by itself: see Stamps and Repairs).
	// The build service's repair of an upstream whose stored output a step found unreadable (M8 decision 2): a finished step
	// that handed that output on must not hand it to the steps that need the repair. False when no step has Key or its step
	// has not finished.
	bool DetachFinished (FStringView Key);

	// Admits queued steps to the pool and commits finished requests (see the class comment). Returns how
	// many requests it committed.
	uint32 Tick ();
	// The wait: pumps the pool's completions and ticks until Done() holds (true), TimeoutSeconds runs out
	// (negative: no limit) or nothing could change any more - no open request, and no cancelled run still
	// draining (false). It sleeps between rounds until the pool has news; a Done() that something else turns
	// true is seen within a second.
	bool PumpUntil (TFunctionRef<bool ()> Done, double TimeoutSeconds = -1.0);

	void SetCommitOrder (jobs::ECommitOrder Order) noexcept { CommitOrder = Order; }
	[[nodiscard]] jobs::ECommitOrder GetCommitOrder () const noexcept { return CommitOrder; }

	// No open request and no step (a cancelled run may still drain: GetStats' Running tells).
	[[nodiscard]] bool IsIdle () const noexcept { return Requests.empty() && Nodes.empty(); }
	/**
	 * A step may be waiting for the end of a run that no completion tells of: a cancelled one that still drains while steps
	 * are queued (see Cancellation), or one of an older epoch (see Epochs). The pool wakes its owner for that end, but a pump
	 * that comes between it and the sleep takes the news away and has nothing to deliver. So an owner that pumps between its
	 * Tick and its sleep must not sleep for long while this holds: the next Tick sees the end. PumpUntil sleeps right after
	 * its Tick, and needs no such care.
	 */
	[[nodiscard]] bool WaitsForUnannouncedEnd () const noexcept { return (!DrainingRuns.empty() && !Queue.empty()) || StaleRuns != 0u; }
	[[nodiscard]] SBuildSchedulerStats GetStats () const;
	// The state of the step with Key, while anything holds it; nullopt otherwise.
	[[nodiscard]] std::optional<EBuildStepState> FindStepState (FStringView Key) const;
	// How many steps of the admission class Class hold a place now (see Admission in the class comment): started and not
	// yet let go of their callable, a cancelled one still on a worker included.
	[[nodiscard]] uint32 GetAdmitted (FStringView Class) const;
	/**
	 * While the resolver runs: the priority of what it resolves a step for - the request a Request(Key) makes, or the step
	 * whose Need names the key (its inherited priority) - so a resolver that asks for more work on the side (the build
	 * service's escalation of a record's Translate step, M9c decision 30) asks at that priority. nullopt outside the
	 * resolver.
	 */
	[[nodiscard]] std::optional<EBuildPriority> GetResolvePriority () const noexcept { return ResolvePriority; }

	// The module barrier (see the class comment). Main thread.
	void OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& Image) override;
	/**
	 * M9c decision 18 (log decision 32): Hook hears of each module barrier's Gate and AfterUnload phases, first, before the
	 * scheduler's own handling, and whatever the image (an empty one's too, which cancels nothing): the build service holds
	 * its external tools' requests from the Gate until the barrier ends, so a step a worker starts between the barrier's
	 * AbortRunning and the pool's drain sends nothing. Null removes it. A hook whose code is in the image a barrier unloads
	 * goes in that barrier's Callbacks phase, as the resolver and the requests' callbacks do (it hears the Gate, never the
	 * AfterUnload). Main thread.
	 */
	void SetModuleBarrierHook (TUniqueFunction<void (platform::EModuleReleasePhase Phase)> Hook);

private:
	struct SStepDefinition
	{
		FBuildStepFunction Run;
	};

	// One run of a step, shared by its work and its completion (BuildScheduler.cpp).
	struct SRunState;

	struct SNode
	{
		uint64 Id = 0u;
		FString Key;
		std::shared_ptr<const SStepDefinition> Definition;
		EBuildStepState State = EBuildStepState::Queued;
		EBuildPriority Priority = EBuildPriority::Cook;
		uint64 Sequence = 0u;
		uint32 Restarts = 0u;
		uint32 Pins = 0u;                  // open requests and steps that need it
		std::vector<uint64> Needs;         // the steps it named in Need, in order, each once (pinned)
		uint32 PendingNeeds = 0u;          // of those, how many have not finished
		std::vector<uint64> Waiters;       // steps waiting for this one to finish
		uint64 CancelGroup = 0u;           // of its run on the pool, while Running
		uint64 RunEpoch = 0u;              // the pool's epoch its run was submitted in, while Running
		std::shared_ptr<SRunState> Run;    // its run, while Running
		bool bRunStale = false;            // the epoch moved on while it ran: cancelled, a rerun waits for it
		std::shared_ptr<const std::vector<uint8>> Output;
		std::vector<FString> Diagnostics;
		uint64 Stamp = 0u;                 // its step's (see Stamps)
		uint64 OldestStamp = 0u;           // its own, and once it finished the oldest of its needs' too (MakeOutcome's)
		bool bRepairable = false;          // Failed: its run said so, or the need it failed on had failed so (see Repairs)
		SBuildAdmission Admission;         // its step's (see Admission)
		bool bAdmitted = false;            // it holds a place of its class: from its start until its run let go of it
	};

	// A run cancelled while it ran (DropRun), until it has let go of its step's callable (see Cancellation).
	struct SDrainingRun
	{
		FString Key;
		FString Class;                     // whose place it holds; empty: none
		std::shared_ptr<std::atomic<bool>> ReleasedFlag;
	};

	// A run in one of the pool's lower queues: while its flag is down no worker has started it, and it may be taken back.
	struct SHandedRun
	{
		uint64 Node = 0u;
		std::shared_ptr<std::atomic<bool>> ClaimedFlag;
	};

	struct SRequestRecord
	{
		FString Key;
		uint64 Node = 0u;                  // 0 once released (cancelled)
		EBuildPriority Priority = EBuildPriority::Cook;
		FBuildCompletion OnComplete;
		bool bCancelled = false;
		std::optional<SBuildOutcome> Failure;   // ended before it had a step (no step for its key)
	};

	// (priority, sequence, node id): the order steps start in.
	using SQueueEntry = std::tuple<uint8, uint64, uint64>;

	void CheckOwnerThread () const;
	// Cancel without its Admit (CancelAll and CancelUnstarted admit nothing).
	bool CancelRequest (uint64 RequestId);
	SNode* FindNode (uint64 Id);
	const SNode* FindNode (uint64 Id) const;
	// The node for Step's key, created (queued) when there is none, or when the one there no longer answers an asker of
	// Step.Stamp (HasStoppedAnswering: it is detached from the key).
	uint64 GetOrCreateNode (SBuildStep&& Step, EBuildPriority Priority, uint64 Sequence);
	// Node has finished, and no longer answers an asker of stamp Stamp: with an older one (both non-zero: see Stamps), or it
	// failed repairably (see Repairs).
	[[nodiscard]] static bool HasStoppedAnswering (const SNode& Node, uint64 Stamp) noexcept;
	void Pin (SNode& Node);
	void Unpin (uint64 Id);
	// Raises Node and what it needs to (Priority, Sequence) where that is more urgent.
	void Raise (uint64 Id, EBuildPriority Priority, uint64 Sequence);
	void Enqueue (SNode& Node);
	void Dequeue (SNode& Node);
	void Admit ();
	// The queue of the pool that a run of Node goes to: its priority's, and the highest for a step of a class.
	[[nodiscard]] static jobs::EWorkPriority GetWorkPriority (const SNode& Node) noexcept;
	// Gives a queued step (already out of Queue), or one whose run was taken back, a place and hands a run to the pool.
	void HandOver (SNode& Node);
	// Takes Node's run back from the pool and its place with it, leaving Node for Enqueue or HandOver. False when a worker
	// has started it: then it goes on.
	bool TakeBack (SNode& Node);
	// The least urgent step whose run waits in one of the pool's lower queues, so in the lowest that has any; nullptr when
	// there is none.
	SNode* FindLeastUrgentWaiting ();
	// Node's class has a place free (see Admission): always for a step of no class.
	[[nodiscard]] bool HasAdmissionRoom (const SNode& Node) const;
	// Node's run let go of its callable: its class's place is free again.
	void ReleaseAdmission (SNode& Node);
	void ReleaseAdmissionPlace (const FString& Class);
	// Cancels Node's run, which nothing needs any more. Its places are free at once when no worker has started it, or it has
	// returned; else it joins DrainingRuns with them.
	void DropRun (SNode& Node);
	// The places and the keys of the cancelled runs that have let go since (ReleasedFlag) are free again.
	void ReleaseDrainedAdmissions ();
	// A cancelled run of Key has not let go yet.
	[[nodiscard]] bool IsDraining (const FString& Key) const;
	// Queues again every running step whose run the pool will discard (an older epoch), once that run has
	// let go of the step's callable.
	void RequeueStaleRuns ();
	void OnRunFinished (uint64 Id, uint64 CancelGroup, SBuildStepResult&& Result);
	void HandleNeed (SNode& Node, std::vector<FString>&& Keys);
	// Final states: records it, wakes or fails what waits for it, releases what it needed.
	void Finish (SNode& Node, EBuildStepState State);
	void Fail (SNode& Node, FString Message);
	// Fails Waiter, the step NeedKey it needs having ended in NeedState without an output: repairably when that one failed so
	// (see Repairs).
	void FailOnNeed (SNode& Waiter, const FString& NeedKey, EBuildStepState NeedState, bool bNeedRepairable);
	// Node Waiter waits for Need: whether Need (through what it waits for) waits for Waiter. Path gets
	// the keys from Need to Waiter when it does.
	bool WaitsFor (uint64 Need, uint64 Waiter, std::vector<uint64>& Path) const;
	void MarkRequestsReady (uint64 NodeId);
	SBuildOutcome MakeOutcome (uint64 RequestId, const SRequestRecord& Record) const;

	jobs::CWorkerPool& Pool;
	FBuildStepResolver Resolver;
	TUniqueFunction<void (platform::EModuleReleasePhase Phase)> BarrierHook;   // SetModuleBarrierHook
	uint32 MaxInFlight = 1u;
	jobs::ECommitOrder CommitOrder = jobs::ECommitOrder::Completion;

	std::map<uint64, SNode> Nodes;               // by id: creation order
	std::map<FString, uint64> NodesByKey;
	std::map<uint64, SRequestRecord> Requests;   // open requests, by sequence
	std::set<uint64> ReadyToCommit;              // requests whose outcome is known
	std::set<SQueueEntry> Queue;
	uint32 QueuedOfClasses = 0u;                 // how many steps of Queue have an admission class
	uint32 InFlight = 0u;                        // places taken under MaxInFlight: every Running step's and DrainingRuns'
	std::map<FString, uint32> Admitted;          // places held per admission class (see Admission)
	std::vector<SDrainingRun> DrainingRuns;      // at most one of a key, and at most MaxInFlight
	std::vector<SHandedRun> HandedRuns;          // every run that may be taken back, and claimed ones not swept out yet
	std::optional<EBuildPriority> ResolvePriority;   // while the resolver runs (GetResolvePriority)
	uint64 CheckedEpoch = 0u;                    // the pool's epoch when RequeueStaleRuns last looked
	uint32 StaleRuns = 0u;                       // stale runs it found still holding their step's callable
	uint64 NextNodeId = 1u;
	uint64 NextRequest = 1u;
	SBuildSchedulerStats Totals;
	bool bListening = false;                     // added to the module-release listeners (refused: the list was full)
};
}
