#include "Assets/BuildScheduler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <utility>

#include "Jobs/WorkerPool.h"


namespace frt::assets
{
namespace
{
// The pool has three queues; the scheduler orders its four priorities itself and hands each run over
// with the nearest one, so that a build step and other work on the pool share it sensibly.
jobs::EWorkPriority ToWorkPriority (EBuildPriority Priority) noexcept
{
	switch (Priority)
	{
		case EBuildPriority::Escalated: return jobs::EWorkPriority::High;
		case EBuildPriority::Visible: return jobs::EWorkPriority::Normal;
		case EBuildPriority::Background:
		case EBuildPriority::Cook: break;
	}
	return jobs::EWorkPriority::Low;
}

bool IsFinal (EBuildStepState State) noexcept
{
	return State == EBuildStepState::Succeeded || State == EBuildStepState::Failed
		|| State == EBuildStepState::Cancelled;
}

// (Priority, Sequence) is more urgent than (OtherPriority, OtherSequence).
bool IsMoreUrgent (
	EBuildPriority Priority,
	uint64 Sequence,
	EBuildPriority OtherPriority,
	uint64 OtherSequence) noexcept
{
	return Priority != OtherPriority ? Priority < OtherPriority : Sequence < OtherSequence;
}

// The older of two stamps, 0 being none.
uint64 OlderStamp (uint64 Stamp, uint64 Other) noexcept
{
	return Stamp == 0u ? Other : (Other == 0u ? Stamp : std::min(Stamp, Other));
}


// Raises Flag when destroyed (not when moved from). A run's work callable holds one: the pool destroys
// that callable once it has returned, or unrun when it drops the task, so the flag says the run no longer
// uses the step's callable, whichever way the pool ended it - also when its completion is discarded.
class CReleaseFlag
{
public:
	explicit CReleaseFlag (std::shared_ptr<std::atomic<bool>> InFlag) noexcept
		: Flag(std::move(InFlag))
	{}

	CReleaseFlag (CReleaseFlag&&) noexcept = default;
	CReleaseFlag& operator= (CReleaseFlag&&) = delete;
	CReleaseFlag (const CReleaseFlag&) = delete;
	CReleaseFlag& operator= (const CReleaseFlag&) = delete;

	~CReleaseFlag ()
	{
		if (Flag)
		{
			Flag->store(true, std::memory_order_release);
		}
	}

private:
	std::shared_ptr<std::atomic<bool>> Flag;
};


// Settles who has a run: the worker about to call the step's callable, or the owner thread, which cancels it or takes it
// back. True for the first to ask, and only for it: the callable runs when that was the worker, and never otherwise.
bool Claim (std::atomic<bool>& ClaimedFlag) noexcept
{
	return !ClaimedFlag.exchange(true, std::memory_order_acq_rel);
}
}


// A run's result, filled on the worker and read by the completion on the owner thread; whether the run has let go of the
// step's callable (CReleaseFlag); whether it has been claimed (Claim); and the queue of the pool it went to.
struct CBuildScheduler::SRunState
{
	SBuildStepResult Result;
	std::shared_ptr<std::atomic<bool>> ReleasedFlag = std::make_shared<std::atomic<bool>>(false);
	std::shared_ptr<std::atomic<bool>> ClaimedFlag = std::make_shared<std::atomic<bool>>(false);
	jobs::EWorkPriority WorkPriority = jobs::EWorkPriority::Low;
};


SBuildStepResult SBuildStepResult::Success (std::vector<uint8> Output)
{
	SBuildStepResult result;
	result.Status = EBuildStepStatus::Succeeded;
	result.Output = std::move(Output);
	return result;
}

SBuildStepResult SBuildStepResult::Failure (FString Message)
{
	SBuildStepResult result;
	result.Status = EBuildStepStatus::Failed;
	result.Diagnostics.push_back(std::move(Message));
	return result;
}

SBuildStepResult SBuildStepResult::Need (std::vector<FString> Steps)
{
	SBuildStepResult result;
	result.Status = EBuildStepStatus::NeedInputs;
	result.NeededSteps = std::move(Steps);
	return result;
}


bool CBuildStepContext::IsCancelled () noexcept
{
	return jobs::CWorkerPool::IsCancelled();
}

const std::vector<uint8>* CBuildStepContext::FindInput (FStringView StepKey) const noexcept
{
	for (const auto& [key, output] : Inputs)
	{
		if (key == StepKey)
		{
			return output.get();
		}
	}
	return nullptr;
}


CBuildScheduler::CBuildScheduler (
	jobs::CWorkerPool& InPool,
	FBuildStepResolver InResolver,
	const SBuildSchedulerDesc& Desc)
	: Pool(InPool)
	, Resolver(std::move(InResolver))
	, MaxInFlight(Desc.MaxInFlight != 0u ? Desc.MaxInFlight : std::max(InPool.GetThreadCount(), 1u))
	, CommitOrder(Desc.CommitOrder.value_or(InPool.GetCommitOrder()))
{
	CheckOwnerThread();
	// Refused only when the list is full: then a module's release would not reach this scheduler (the message says so).
	bListening = platform::AddModuleReleaseListener(*this);
	frt_assert(bListening);
}

CBuildScheduler::~CBuildScheduler ()
{
	CheckOwnerThread();
	if (bListening)
	{
		platform::RemoveModuleReleaseListener(*this);
	}
	CancelAll();
	// What was cancelled would commit in the next Tick: there is none. The pool discards the cancelled
	// runs' completions (they hold `this`) unrun; a run still on a worker holds only its own context.
	Requests.clear();
	ReadyToCommit.clear();
}

void CBuildScheduler::CheckOwnerThread () const
{
	frt_assert(Pool.IsOwnerThread())
}

CBuildScheduler::SNode* CBuildScheduler::FindNode (uint64 Id)
{
	const auto it = Nodes.find(Id);
	return it != Nodes.end() ? &it->second : nullptr;
}

const CBuildScheduler::SNode* CBuildScheduler::FindNode (uint64 Id) const
{
	const auto it = Nodes.find(Id);
	return it != Nodes.end() ? &it->second : nullptr;
}


// ---------------- Requests ----------------

uint64 CBuildScheduler::Request (SBuildStep Step, EBuildPriority Priority, FBuildCompletion OnComplete)
{
	CheckOwnerThread();
	const uint64 sequence = NextRequest++;
	++Totals.Requests;
	const uint64 id = GetOrCreateNode(std::move(Step), Priority, sequence);
	SNode& node = Nodes.at(id);
	Pin(node);
	Raise(id, Priority, sequence);

	SRequestRecord& record = Requests[sequence];
	record.Key = node.Key;
	record.Node = id;
	record.Priority = Priority;
	record.OnComplete = std::move(OnComplete);
	if (IsFinal(node.State))
	{
		ReadyToCommit.insert(sequence);
	}
	Admit();
	return sequence;
}

uint64 CBuildScheduler::Request (FStringView Key, EBuildPriority Priority, FBuildCompletion OnComplete, uint64 Stamp)
{
	CheckOwnerThread();
	if (const auto existing = NodesByKey.find(FString(Key)); existing != NodesByKey.end())
	{
		if (!HasStoppedAnswering(Nodes.at(existing->second), Stamp))
		{
			return Request(SBuildStep { FString(Key), nullptr, Stamp }, Priority, std::move(OnComplete));
		}
		// Finished, and older than what the asker's plan read (see Stamps), or failed on what a repair brings back (see
		// Repairs): it stops answering the key, and the asker gets the resolver's step - its own plan, when it offered one.
		NodesByKey.erase(existing);
	}
	std::optional<SBuildStep> step;
	if (Resolver)
	{
		const std::optional<EBuildPriority> outer = std::exchange(ResolvePriority, Priority);
		step = Resolver(Key);
		ResolvePriority = outer;
	}
	if (step && step->Run)
	{
		step->Key = Key;
		return Request(std::move(*step), Priority, std::move(OnComplete));
	}

	// No step for the key: the request ends Failed at the next commit, with no step behind it.
	const uint64 sequence = NextRequest++;
	++Totals.Requests;
	SRequestRecord& record = Requests[sequence];
	record.Key = Key;
	record.Priority = Priority;
	record.OnComplete = std::move(OnComplete);
	SBuildOutcome& failure = record.Failure.emplace();
	failure.Key = Key;
	failure.Outcome = EBuildOutcome::Failed;
	failure.Diagnostics.push_back(FString::Format("no build step for '{}'", Key));
	ReadyToCommit.insert(sequence);
	return sequence;
}

bool CBuildScheduler::Cancel (uint64 RequestId)
{
	CheckOwnerThread();
	if (!CancelRequest(RequestId))
	{
		return false;
	}
	// A place the cancelled step gave back goes to the next queued step.
	Admit();
	return true;
}

bool CBuildScheduler::CancelRequest (uint64 RequestId)
{
	const auto it = Requests.find(RequestId);
	if (it == Requests.end() || it->second.bCancelled || ReadyToCommit.contains(RequestId))
	{
		return false;
	}
	it->second.bCancelled = true;
	ReadyToCommit.insert(RequestId);
	const uint64 node = std::exchange(it->second.Node, 0u);
	if (node != 0u)
	{
		Unpin(node);
	}
	return true;
}

bool CBuildScheduler::Escalate (uint64 RequestId, EBuildPriority Priority)
{
	CheckOwnerThread();
	const auto it = Requests.find(RequestId);
	if (it == Requests.end() || it->second.bCancelled || ReadyToCommit.contains(RequestId) || it->second.Node == 0u)
	{
		return false;
	}
	if (Priority < it->second.Priority)
	{
		it->second.Priority = Priority;
	}
	Raise(it->second.Node, it->second.Priority, RequestId);
	// What it raised may take the place of a run that waits in the pool (see The limit), as a new request's step may.
	Admit();
	return true;
}

void CBuildScheduler::CancelAll ()
{
	CheckOwnerThread();
	std::vector<uint64> open;
	for (const auto& [id, record] : Requests)
	{
		open.push_back(id);
	}
	CancelAll(open);
}

void CBuildScheduler::CancelAll (std::span<const uint64> RequestIds)
{
	CheckOwnerThread();
	// No Admit between the cancels, nor after them. Cancelling a step whose run still waits in the pool frees its place,
	// and admitting then would hand it to a queued step this loop cancels next: the pool could start that run before the
	// cancel reached it, and at a module barrier's Gate a step's callable - possibly the module's code - would run once
	// more. With every request cancelled no step is left to admit; the next Tick admits whatever else there is.
	for (const uint64 id : RequestIds)
	{
		CancelRequest(id);
	}
}

uint32 CBuildScheduler::CancelUnstarted (std::span<const uint64> RequestIds)
{
	CheckOwnerThread();
	// No Admit here either, for CancelAll's reason.
	const uint64 epoch = Pool.GetEpoch();
	uint32 cancelled = 0u;
	for (const uint64 id : RequestIds)
	{
		const auto request = Requests.find(id);
		SNode* const node = request != Requests.end() ? FindNode(request->second.Node) : nullptr;
		if (node != nullptr && node->State == EBuildStepState::Running && node->RunEpoch >= epoch)
		{
			if (node->Run == nullptr || !TakeBack(*node))
			{
				continue;   // a worker has started it, or it has just returned
			}
			Enqueue(*node);   // as if it had never been handed over: the cancel drops it, unless something else needs it
		}
		cancelled += CancelRequest(id) ? 1u : 0u;
	}
	return cancelled;
}

void CBuildScheduler::SetModuleBarrierHook (TUniqueFunction<void(platform::EModuleReleasePhase Phase)> Hook)
{
	CheckOwnerThread();
	BarrierHook = std::move(Hook);
}

bool CBuildScheduler::DetachFinished (FStringView Key)
{
	CheckOwnerThread();
	const auto it = NodesByKey.find(FString(Key));
	if (it == NodesByKey.end() || !IsFinal(Nodes.at(it->second).State))
	{
		return false;
	}
	// The node stays while it is pinned (a waiter's Needs, a request still to commit), found by id, never by key again: Unpin
	// erases a key only while it still names the node.
	NodesByKey.erase(it);
	return true;
}

void CBuildScheduler::OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& Image)
{
	CheckOwnerThread();
	if (BarrierHook
		&& (Phase == platform::EModuleReleasePhase::Gate || Phase == platform::EModuleReleasePhase::AfterUnload))
	{
		BarrierHook(Phase);   // the build service's hold of its tools' requests, an empty image's barrier included
	}
	if (Image.Begin == Image.End)
	{
		// A barrier that unloads no code (CGameModule::LoadFrom's before registering, when no module was loaded): no step,
		// callback or resolver goes away, so nothing is cancelled. The drain's stopped and dropped runs are made stale by
		// the epoch that follows, and RequeueStaleRuns runs them again at the next Tick.
		return;
	}
	switch (Phase)
	{
		case platform::EModuleReleasePhase::Gate:
			// Before the pool's drain: queued runs are dropped, running ones see IsCancelled, and no step is queued again
			// once the drain's new epoch makes their runs stale (RequeueStaleRuns finds no step left to run).
			CancelAll();
			break;
		case platform::EModuleReleasePhase::Callbacks:
		{
			// Whatever a Gate listener after this one requested meanwhile goes the same way.
			CancelAll();
			// The commits wait for the next Tick, after the unload: the module's callbacks go now, unrun.
			for (auto& [id, record] : Requests)
			{
				if (record.OnComplete && record.OnComplete.RefersToImage(Image))
				{
					record.OnComplete = nullptr;
				}
			}
			if (Resolver && Resolver.RefersToImage(Image))
			{
				Resolver = nullptr;
			}
			// So does a barrier hook of the module's (the build service's is Core's): it hears this barrier's Gate, never its
			// AfterUnload, which comes after the code is gone.
			if (BarrierHook && BarrierHook.RefersToImage(Image))
			{
				BarrierHook = nullptr;
			}
			break;
		}
		case platform::EModuleReleasePhase::Discard:
		case platform::EModuleReleasePhase::ReleaseImage:
		case platform::EModuleReleasePhase::ReleaseTypes:
		case platform::EModuleReleasePhase::ReleaseModule:
		case platform::EModuleReleasePhase::Verify:
		case platform::EModuleReleasePhase::AfterUnload: break;
	}
}


// ---------------- Steps ----------------

bool CBuildScheduler::HasStoppedAnswering (const SNode& Node, uint64 Stamp) noexcept
{
	if (!IsFinal(Node.State))
	{
		return false;
	}
	const bool bOlder = Node.OldestStamp != 0u && Stamp != 0u && Node.OldestStamp < Stamp;
	return bOlder || (Node.State == EBuildStepState::Failed && Node.bRepairable);
}

uint64 CBuildScheduler::GetOrCreateNode (SBuildStep&& Step, EBuildPriority Priority, uint64 Sequence)
{
	if (const auto existing = NodesByKey.find(Step.Key); existing != NodesByKey.end())
	{
		if (!HasStoppedAnswering(Nodes.at(existing->second), Step.Stamp))
		{
			return existing->second;
		}
		// Detached, as DetachFinished does: whatever holds it keeps it (see Stamps and Repairs).
		NodesByKey.erase(existing);
	}
	const uint64 id = NextNodeId++;
	++Totals.StepsCreated;
	SNode& node = Nodes[id];
	node.Id = id;
	node.Key = Step.Key;
	node.Priority = Priority;
	node.Sequence = Sequence;
	node.Stamp = Step.Stamp;
	node.OldestStamp = Step.Stamp;
	node.Admission = std::move(Step.Admission);
	if (Step.Run)
	{
		auto definition = std::make_shared<SStepDefinition>();
		definition->Run = std::move(Step.Run);
		node.Definition = std::move(definition);
		Enqueue(node);
	}
	else
	{
		node.State = EBuildStepState::Failed;
		node.Diagnostics.push_back(FString::Format("no build step for '{}'", node.Key));
		++Totals.Failed;
	}
	NodesByKey.emplace(node.Key, id);
	return id;
}

void CBuildScheduler::Pin (SNode& Node)
{
	++Node.Pins;
}

void CBuildScheduler::Unpin (uint64 Id)
{
	SNode* node = FindNode(Id);
	if (node == nullptr || node->Pins == 0u || --node->Pins > 0u)
	{
		return;
	}
	// Nothing needs it any more: a step still to finish is cancelled (§7.9), and it goes.
	if (!IsFinal(node->State))
	{
		if (node->State == EBuildStepState::Queued)
		{
			Dequeue(*node);
		}
		else if (node->State == EBuildStepState::Running && node->Run != nullptr)   // no run: it has just returned (OnRunFinished)
		{
			DropRun(*node);
		}
		node->State = EBuildStepState::Cancelled;
		++Totals.Cancelled;
	}
	const std::vector<uint64> needs = std::move(node->Needs);
	// A detached node's key may name a newer node by now (DetachFinished).
	if (const auto byKey = NodesByKey.find(node->Key); byKey != NodesByKey.end() && byKey->second == Id)
	{
		NodesByKey.erase(byKey);
	}
	Nodes.erase(Id);
	for (const uint64 need : needs)
	{
		// It no longer waits for them.
		if (SNode* needed = FindNode(need))
		{
			std::erase(needed->Waiters, Id);
		}
		Unpin(need);
	}
}

void CBuildScheduler::Raise (uint64 Id, EBuildPriority Priority, uint64 Sequence)
{
	SNode* node = FindNode(Id);
	if (node == nullptr || IsFinal(node->State) || !IsMoreUrgent(Priority, Sequence, node->Priority, node->Sequence))
	{
		return;
	}
	const bool bQueued = node->State == EBuildStepState::Queued;
	if (bQueued)
	{
		Dequeue(*node);
	}
	// The urgency of whatever waits for it most urgently: a better priority brings its sequence along.
	node->Priority = Priority;
	node->Sequence = Sequence;
	if (bQueued)
	{
		Enqueue(*node);
	}
	else if (node->State == EBuildStepState::Running && node->Run != nullptr
		&& ToWorkPriority(Priority) < node->Run->WorkPriority && CommitOrder == jobs::ECommitOrder::Completion
		&& TakeBack(*node))
	{
		// Its run still waited in the pool, in the queue of the priority it had (see The limit in the class comment). A step
		// with no run has just returned: the resolver, asked for a step it needs, may raise it (HandleNeed).
		HandOver(*node);
	}
	// Each step's urgency only ever improves, and cycles are refused: this ends.
	const std::vector<uint64> needs = node->Needs;
	for (const uint64 need : needs)
	{
		Raise(need, Priority, Sequence);
	}
}

void CBuildScheduler::Enqueue (SNode& Node)
{
	Node.State = EBuildStepState::Queued;
	Queue.emplace(static_cast<uint8>(Node.Priority), Node.Sequence, Node.Id);
	QueuedOfClasses += Node.Admission.Class.IsEmpty() ? 0u : 1u;
}

void CBuildScheduler::Dequeue (SNode& Node)
{
	Queue.erase(SQueueEntry(static_cast<uint8>(Node.Priority), Node.Sequence, Node.Id));
	QueuedOfClasses -= Node.Admission.Class.IsEmpty() ? 0u : 1u;
}

bool CBuildScheduler::HasAdmissionRoom (const SNode& Node) const
{
	if (Node.Admission.Class.IsEmpty())
	{
		return true;
	}
	const auto admitted = Admitted.find(Node.Admission.Class);
	return admitted == Admitted.end() || admitted->second < std::max(Node.Admission.Limit, 1u);
}

void CBuildScheduler::ReleaseAdmissionPlace (const FString& Class)
{
	if (const auto admitted = Admitted.find(Class); admitted != Admitted.end() && --admitted->second == 0u)
	{
		Admitted.erase(admitted);
	}
}

void CBuildScheduler::ReleaseAdmission (SNode& Node)
{
	if (Node.bAdmitted)
	{
		Node.bAdmitted = false;
		ReleaseAdmissionPlace(Node.Admission.Class);
	}
}

void CBuildScheduler::DropRun (SNode& Node)
{
	const bool bNeverStarts = Claim(*Node.Run->ClaimedFlag);
	Pool.Cancel(Node.CancelGroup);
	if (bNeverStarts || Node.Run->ReleasedFlag->load(std::memory_order_acquire))
	{
		--InFlight;
		ReleaseAdmission(Node);
		return;
	}
	// It may go on to its end (it sees IsCancelled when it polls; a tool's export does not).
	DrainingRuns.push_back(
		SDrainingRun { Node.Key, Node.bAdmitted ? Node.Admission.Class : FString(), Node.Run->ReleasedFlag });
	Node.bAdmitted = false;
}

void CBuildScheduler::ReleaseDrainedAdmissions ()
{
	std::erase_if(DrainingRuns, [this] (const SDrainingRun& Draining)
	{
		if (!Draining.ReleasedFlag->load(std::memory_order_acquire))
		{
			return false;
		}
		--InFlight;
		if (!Draining.Class.IsEmpty())
		{
			ReleaseAdmissionPlace(Draining.Class);
		}
		return true;
	});
}

bool CBuildScheduler::IsDraining (const FString& Key) const
{
	return std::any_of(
		DrainingRuns.begin(), DrainingRuns.end(),
		[&Key] (const SDrainingRun& Draining) { return Draining.Key == Key; });
}

uint32 CBuildScheduler::GetAdmitted (FStringView Class) const
{
	const auto admitted = Admitted.find(FString(Class));
	return admitted != Admitted.end() ? admitted->second : 0u;
}

void CBuildScheduler::Admit ()
{
	ReleaseDrainedAdmissions();
	// In (priority, sequence) order; a step whose class is full, or whose key still has a cancelled run on a worker, keeps
	// its place in the queue, and the steps after it start (see Admission and Cancellation in the class comment).
	SNode* waiting = nullptr;
	bool bLook = true;   // for the least urgent waiting run: at first, and again whenever it may be another one
	for (auto entry = Queue.begin(); entry != Queue.end();)
	{
		SNode& node = Nodes.at(std::get<2>(*entry));
		const bool bFull = InFlight >= MaxInFlight;
		if (bFull)
		{
			if (CommitOrder == jobs::ECommitOrder::Sequence)
			{
				break;   // whether a worker has started a run is a matter of speed: the order must not depend on it
			}
			// Only the least urgent run that waits in the pool can give this step a place (see The limit).
			if (std::exchange(bLook, false))
			{
				waiting = FindLeastUrgentWaiting();
			}
			if (waiting == nullptr || !IsMoreUrgent(node.Priority, node.Sequence, waiting->Priority, waiting->Sequence))
			{
				break;   // nor is any step after this one more urgent than it
			}
			if (GetWorkPriority(node) >= waiting->Run->WorkPriority)
			{
				// The pool starts that run first. Of the steps after this one, only one of a class would go before it there.
				if (QueuedOfClasses == 0u)
				{
					break;
				}
				++entry;
				continue;
			}
		}
		if (!HasAdmissionRoom(node) || IsDraining(node.Key))
		{
			++entry;
			continue;
		}
		bLook = true;
		if (bFull)
		{
			if (!TakeBack(*waiting))
			{
				continue;   // a worker started it just now: look for another
			}
			Enqueue(*waiting);   // after this entry: it is less urgent
		}
		++entry;
		Dequeue(node);
		HandOver(node);
	}
}

jobs::EWorkPriority CBuildScheduler::GetWorkPriority (const SNode& Node) noexcept
{
	// A step of a class holds its class's place from its hand-over, not from its start (see Admission), and every queued
	// step of its class waits for it whatever their priority: so it waits behind no other work on the pool.
	return Node.Admission.Class.IsEmpty() ? ToWorkPriority(Node.Priority) : jobs::EWorkPriority::High;
}

void CBuildScheduler::HandOver (SNode& Node)
{
	if (!Node.Admission.Class.IsEmpty())
	{
		++Admitted[Node.Admission.Class];
		Node.bAdmitted = true;
	}
	Node.State = EBuildStepState::Running;
	Node.CancelGroup = Pool.CreateCancelGroup();
	++InFlight;
	++Totals.Runs;

	CBuildStepContext context;
	context.Key = Node.Key;
	context.RestartCount = Node.Restarts;
	for (const uint64 need : Node.Needs)
	{
		const SNode* needed = FindNode(need);
		if (needed != nullptr && needed->State == EBuildStepState::Succeeded)
		{
			context.Inputs.emplace_back(needed->Key, needed->Output);
		}
	}

	// The work holds only what it reads (its definition and context), the state it writes and its
	// release flag: never the scheduler, which a cancelled run may outlive.
	auto run = std::make_shared<SRunState>();
	Node.Run = run;
	Node.RunEpoch = Pool.GetEpoch();   // the epoch Submit tags the task with: both on this thread
	Node.bRunStale = false;
	CReleaseFlag release(run->ReleasedFlag);
	run->WorkPriority = GetWorkPriority(Node);
	if (run->WorkPriority != jobs::EWorkPriority::High)   // nothing goes ahead of High: such a run is never taken back
	{
		if (HandedRuns.size() >= 2u * static_cast<size_t>(MaxInFlight))
		{
			std::erase_if(
				HandedRuns,
				[] (const SHandedRun& Handed) { return Handed.ClaimedFlag->load(std::memory_order_relaxed); });
		}
		HandedRuns.push_back(SHandedRun { Node.Id, run->ClaimedFlag });
	}
	const uint64 submitted = Pool.Submit(
		run->WorkPriority, Node.CancelGroup,
		[definition = Node.Definition, context = std::move(context), run, release = std::move(release)] () mutable
	{
		if (Claim(*run->ClaimedFlag))
		{
			run->Result = definition->Run(context);
		}
	}, [this, id = Node.Id, group = Node.CancelGroup, run] () { OnRunFinished(id, group, std::move(run->Result)); });
	if (submitted == 0u)
	{
		// The pool drains and takes nothing (CancelAllAndDrain: what it drops may ask for a step as it dies). The run is gone,
		// with no completion to come, as one of an older epoch is: the next Tick queues its step again (RequeueStaleRuns).
		(void)Claim(*run->ClaimedFlag);
		Node.RunEpoch = 0u;   // older than any the pool has
		++StaleRuns;
	}
}

bool CBuildScheduler::TakeBack (SNode& Node)
{
	if (!Claim(*Node.Run->ClaimedFlag))
	{
		return false;
	}
	// The pool drops it; a worker that took it from the queue a moment ago finds it claimed, and returns.
	Pool.Cancel(Node.CancelGroup);
	Node.CancelGroup = 0u;
	Node.Run.reset();
	Node.bRunStale = false;
	--InFlight;
	ReleaseAdmission(Node);
	--Totals.Runs;
	return true;
}

CBuildScheduler::SNode* CBuildScheduler::FindLeastUrgentWaiting ()
{
	SNode* last = nullptr;
	std::erase_if(HandedRuns, [this, &last] (const SHandedRun& Handed)
	{
		if (Handed.ClaimedFlag->load(std::memory_order_relaxed))
		{
			return true;   // started, taken back or cancelled: never to be found again
		}
		// Unclaimed: the run is its step's current one, whatever ends a run otherwise claims it. And it waits in the queue of
		// its step's priority (Raise hands it over again when that changes), so the least urgent is in the lowest of them.
		SNode& node = Nodes.at(Handed.Node);
		if (last == nullptr || IsMoreUrgent(last->Priority, last->Sequence, node.Priority, node.Sequence))
		{
			last = &node;
		}
		return false;
	});
	return last;
}

void CBuildScheduler::RequeueStaleRuns ()
{
	// Epochs only grow, and only on this thread: a run submitted in an older one has a completion the
	// pool will discard (or has discarded), so OnRunFinished never comes for it.
	const uint64 epoch = Pool.GetEpoch();
	if (epoch == CheckedEpoch && StaleRuns == 0u)
	{
		return;
	}
	CheckedEpoch = epoch;
	StaleRuns = 0u;
	for (auto& [id, node] : Nodes)
	{
		if (node.State != EBuildStepState::Running || node.RunEpoch >= epoch)
		{
			continue;
		}
		if (!node.bRunStale)
		{
			// Its result goes unused: let it stop early, or drop it if it has not started.
			node.bRunStale = true;
			Pool.Cancel(node.CancelGroup);
		}
		if (!node.Run->ReleasedFlag->load(std::memory_order_acquire))
		{
			++StaleRuns;   // still on a worker: the rerun waits, so the step's callable never runs twice at once
			continue;
		}
		--InFlight;
		ReleaseAdmission(node);                // the stale run let go: its class's place is free for whichever step admits next
		(void)Claim(*node.Run->ClaimedFlag);   // the pool may have dropped it unstarted: it is nobody's to take back now
		node.CancelGroup = 0u;
		node.Run.reset();
		node.bRunStale = false;
		++Totals.Reruns;
		Enqueue(node);
	}
}

void CBuildScheduler::OnRunFinished (uint64 Id, uint64 CancelGroup, SBuildStepResult&& Result)
{
	SNode* node = FindNode(Id);
	if (node == nullptr || node->State != EBuildStepState::Running || node->CancelGroup != CancelGroup)
	{
		return;   // cancelled meanwhile (the pool discards those; this is the belt to its braces)
	}
	--InFlight;
	ReleaseAdmission(*node);   // its run returned (the pool runs a completion after its work)
	node->CancelGroup = 0u;
	node->Run.reset();
	switch (Result.Status)
	{
		case EBuildStepStatus::Succeeded:
			node->Output = std::make_shared<const std::vector<uint8>>(std::move(Result.Output));
			node->Diagnostics = std::move(Result.Diagnostics);
			Finish(*node, EBuildStepState::Succeeded);
			break;
		case EBuildStepStatus::Failed:
			node->Diagnostics = std::move(Result.Diagnostics);
			if (node->Diagnostics.empty())
			{
				node->Diagnostics.push_back("the step failed");
			}
			node->bRepairable = Result.bRepairable;
			Finish(*node, EBuildStepState::Failed);
			break;
		case EBuildStepStatus::NeedInputs:
			node->Diagnostics = std::move(Result.Diagnostics);
			HandleNeed(*node, std::move(Result.NeededSteps));
			break;
	}
	Admit();
}

void CBuildScheduler::HandleNeed (SNode& Node, std::vector<FString>&& Keys)
{
	if (Keys.empty())
	{
		Fail(Node, "the step needs inputs but named none");
		return;
	}
	if (Node.Restarts >= MaxBuildStepRestarts)
	{
		FString names;
		for (const FString& key : Keys)
		{
			names.AppendFormat("{}'{}'", names.IsEmpty() ? "" : ", ", key);
		}
		Fail(
			Node,
			FString::Format("cycle: the step still needs inputs ({}) after {} restarts", names, MaxBuildStepRestarts));
		return;
	}

	const uint64 id = Node.Id;
	for (const FString& key : Keys)
	{
		// The step may have failed (and been released) through an earlier key of this list.
		SNode* waiter = FindNode(id);
		if (waiter == nullptr || IsFinal(waiter->State))
		{
			return;
		}
		// A key it named in an earlier Need is answered by the step it holds for it, whichever step answers the key now: a
		// newer asker may have detached the one it holds (see Stamps; DetachFinished), and the step already has that output.
		const auto holdsKey = [this, &key] (uint64 Held)
		{
			const SNode* held = FindNode(Held);
			return held != nullptr && held->Key == key;
		};
		if (std::any_of(waiter->Needs.begin(), waiter->Needs.end(), holdsKey))
		{
			continue;
		}
		uint64 need = 0u;
		if (const auto existing = NodesByKey.find(key); existing != NodesByKey.end())
		{
			need = existing->second;
			// A step that finished older than this one's plan (see Stamps), or failed on what a repair brings back (see
			// Repairs), stops answering the key: the key is resolved anew, as a missing one is.
			if (HasStoppedAnswering(Nodes.at(need), waiter->Stamp))
			{
				NodesByKey.erase(existing);
				need = 0u;
			}
		}
		if (need == 0u)
		{
			std::optional<SBuildStep> step;
			if (Resolver)
			{
				const std::optional<EBuildPriority> outer = std::exchange(ResolvePriority, waiter->Priority);
				step = Resolver(key);
				ResolvePriority = outer;
			}
			if (!step || !step->Run)
			{
				Fail(*waiter, FString::Format("needs '{}', and there is no build step for it", key));
				return;
			}
			step->Key = key;
			need = GetOrCreateNode(std::move(*step), waiter->Priority, waiter->Sequence);
			waiter = FindNode(id);   // the map may have rebalanced; the node did not move, but be plain about it
		}
		if (std::find(waiter->Needs.begin(), waiter->Needs.end(), need) != waiter->Needs.end())
		{
			continue;   // named before: pinned already, and finished or waited for
		}

		std::vector<uint64> path;
		if (need == id || WaitsFor(need, id, path))
		{
			FString chain = waiter->Key;
			chain.AppendFormat(" -> {}", Nodes.at(need).Key);
			for (const uint64 step : path)
			{
				chain.AppendFormat(" -> {}", Nodes.at(step).Key);
			}
			if (need != id)
			{
				chain.AppendFormat(" -> {}", waiter->Key);
			}
			Fail(*waiter, "cycle: " + chain);
			return;
		}

		SNode& needed = Nodes.at(need);
		waiter->Needs.push_back(need);
		Pin(needed);
		if (needed.State == EBuildStepState::Failed || needed.State == EBuildStepState::Cancelled)
		{
			FailOnNeed(*waiter, needed.Key, needed.State, needed.bRepairable);
			return;
		}
		if (needed.State != EBuildStepState::Succeeded)
		{
			needed.Waiters.push_back(id);
			++waiter->PendingNeeds;
			Raise(need, waiter->Priority, waiter->Sequence);
		}
	}

	SNode& waiter = Nodes.at(id);
	++waiter.Restarts;
	++Totals.Restarts;
	if (waiter.PendingNeeds == 0u)
	{
		Enqueue(waiter);
	}
	else
	{
		waiter.State = EBuildStepState::WaitingForInputs;
	}
}

bool CBuildScheduler::WaitsFor (uint64 Need, uint64 Waiter, std::vector<uint64>& Path) const
{
	// Depth first over the steps Need waits for (unfinished needs of waiting steps): small graphs, and
	// each step at most once.
	std::vector<std::pair<uint64, size_t>> stack = { { Need, 0u } };
	std::set<uint64> seen = { Need };
	while (!stack.empty())
	{
		auto& [current, next] = stack.back();
		const SNode* node = FindNode(current);
		if (node == nullptr || next >= node->Needs.size())
		{
			stack.pop_back();
			continue;
		}
		const uint64 candidate = node->Needs[next++];
		const SNode* candidateNode = FindNode(candidate);
		if (candidateNode == nullptr || IsFinal(candidateNode->State))
		{
			continue;
		}
		if (candidate == Waiter)
		{
			Path.clear();
			for (size_t i = 1u; i < stack.size(); ++i)
			{
				Path.push_back(stack[i].first);
			}
			return true;
		}
		if (seen.insert(candidate).second)
		{
			stack.emplace_back(candidate, 0u);
		}
	}
	return false;
}

void CBuildScheduler::Fail (SNode& Node, FString Message)
{
	Node.Diagnostics.push_back(std::move(Message));
	Finish(Node, EBuildStepState::Failed);
}

void CBuildScheduler::FailOnNeed (
	SNode& Waiter,
	const FString& NeedKey,
	EBuildStepState NeedState,
	bool bNeedRepairable)
{
	Waiter.bRepairable = bNeedRepairable;
	Fail(
		Waiter,
		FString::Format(
			"its input '{}' {}", NeedKey, NeedState == EBuildStepState::Failed ? "failed" : "was cancelled"));
}

void CBuildScheduler::Finish (SNode& Node, EBuildStepState State)
{
	if (Node.State == EBuildStepState::Queued)
	{
		Dequeue(Node);
	}
	Node.State = State;
	// What its outcome rests on (see Stamps): its own plan and what each step it needed rests on, whatever their state (a
	// failed one included: a waiter its input failed holds it among its Needs), folded before they are released below.
	for (const uint64 need : Node.Needs)
	{
		if (const SNode* needed = FindNode(need))
		{
			Node.OldestStamp = OlderStamp(Node.OldestStamp, needed->OldestStamp);
		}
	}
	// A final step never runs again, and a run still on a worker holds its own reference: its callable - possibly a
	// module's code, which a barrier after this may unload while the request waits to commit - goes now.
	Node.Definition.reset();
	++(State == EBuildStepState::Succeeded
		? Totals.Succeeded
		: (State == EBuildStepState::Failed ? Totals.Failed : Totals.Cancelled));
	const uint64 id = Node.Id;
	const FString key = Node.Key;
	const bool bRepairable = Node.bRepairable;
	MarkRequestsReady(id);

	// Wake what waited for it: restart a step whose last input this was, fail one whose input failed.
	const std::vector<uint64> waiters = std::move(Node.Waiters);
	for (const uint64 waiterId : waiters)
	{
		SNode* waiter = FindNode(waiterId);
		if (waiter == nullptr || waiter->State != EBuildStepState::WaitingForInputs)
		{
			continue;
		}
		--waiter->PendingNeeds;
		if (State != EBuildStepState::Succeeded)
		{
			FailOnNeed(*waiter, key, State, bRepairable);
		}
		else if (waiter->PendingNeeds == 0u)
		{
			Enqueue(*waiter);
		}
	}

	// A finished step needs its inputs no more; they stay while anything else holds them.
	if (SNode* node = FindNode(id))
	{
		const std::vector<uint64> needs = std::move(node->Needs);
		node->PendingNeeds = 0u;
		for (const uint64 need : needs)
		{
			if (SNode* needed = FindNode(need))
			{
				std::erase(needed->Waiters, id);
			}
			Unpin(need);
		}
	}
}

void CBuildScheduler::MarkRequestsReady (uint64 NodeId)
{
	for (const auto& [id, record] : Requests)
	{
		if (record.Node == NodeId)
		{
			ReadyToCommit.insert(id);
		}
	}
}


// ---------------- Ticks ----------------

SBuildOutcome CBuildScheduler::MakeOutcome (uint64 RequestId, const SRequestRecord& Record) const
{
	if (Record.Failure)
	{
		SBuildOutcome outcome = *Record.Failure;
		outcome.Request = RequestId;
		return outcome;
	}
	SBuildOutcome outcome;
	outcome.Request = RequestId;
	outcome.Key = Record.Key;
	const SNode* node = FindNode(Record.Node);
	if (node != nullptr)
	{
		outcome.Restarts = node->Restarts;
		outcome.Diagnostics = node->Diagnostics;
		outcome.Stamp = node->OldestStamp;
	}
	if (Record.bCancelled || node == nullptr)
	{
		outcome.Outcome = EBuildOutcome::Cancelled;
		return outcome;
	}
	outcome.Outcome = node->State == EBuildStepState::Succeeded
		? EBuildOutcome::Succeeded
		: (node->State == EBuildStepState::Failed ? EBuildOutcome::Failed : EBuildOutcome::Cancelled);
	if (outcome.Outcome == EBuildOutcome::Succeeded)
	{
		outcome.Output = node->Output;
	}
	outcome.bRepairable = outcome.Outcome == EBuildOutcome::Failed && node->bRepairable;
	return outcome;
}

uint32 CBuildScheduler::Tick ()
{
	CheckOwnerThread();
	RequeueStaleRuns();
	Admit();

	// Which requests commit now: every ready one (interactive), or the ready ones at the front of the
	// request order (deterministic). Their outcomes are taken and their state released first; the
	// callbacks run last, so a callback that makes or cancels requests sees a consistent scheduler.
	std::vector<uint64> committing;
	if (CommitOrder == jobs::ECommitOrder::Completion)
	{
		committing.assign(ReadyToCommit.begin(), ReadyToCommit.end());
	}
	else
	{
		for (const auto& [id, record] : Requests)
		{
			if (!ReadyToCommit.contains(id))
			{
				break;
			}
			committing.push_back(id);
		}
	}

	std::vector<std::pair<FBuildCompletion, SBuildOutcome>> callbacks;
	callbacks.reserve(committing.size());
	for (const uint64 id : committing)
	{
		auto it = Requests.find(id);
		ReadyToCommit.erase(id);
		if (it == Requests.end())
		{
			continue;
		}
		callbacks.emplace_back(std::move(it->second.OnComplete), MakeOutcome(id, it->second));
		const uint64 node = it->second.Node;
		Requests.erase(it);
		if (node != 0u)
		{
			Unpin(node);
		}
		++Totals.Committed;
	}
	Admit();

	for (auto& [callback, outcome] : callbacks)
	{
		if (callback)
		{
			callback(outcome);
		}
	}
	return static_cast<uint32>(callbacks.size());
}

bool CBuildScheduler::PumpUntil (TFunctionRef<bool()> Done, double TimeoutSeconds)
{
	CheckOwnerThread();
	using clock = std::chrono::steady_clock;
	const clock::time_point deadline = TimeoutSeconds >= 0.0
		? clock::now() + std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(TimeoutSeconds))
		: clock::time_point::max();
	for (;;)
	{
		Pool.PumpCompletions();
		Tick();
		if (Done())
		{
			return true;
		}
		// Nothing open, and no cancelled run whose end is still to come: nothing this loop does can change Done() any more.
		if (Requests.empty() && DrainingRuns.empty())
		{
			return false;
		}
		// Something to commit already (a callback may have made it so): go round again at once.
		if (!ReadyToCommit.empty() && CommitOrder == jobs::ECommitOrder::Completion)
		{
			continue;
		}
		const clock::time_point now = clock::now();
		if (now >= deadline)
		{
			return false;
		}
		const double remaining =
			deadline == clock::time_point::max() ? -1.0 : std::chrono::duration<double>(deadline - now).count();
		Pool.WaitForCompletions(remaining >= 0.0 ? std::min(remaining, 1.0) : 1.0);
	}
}

SBuildSchedulerStats CBuildScheduler::GetStats () const
{
	SBuildSchedulerStats stats = Totals;
	for (const auto& [id, node] : Nodes)
	{
		stats.Queued += node.State == EBuildStepState::Queued ? 1u : 0u;
		stats.Running += node.State == EBuildStepState::Running ? 1u : 0u;
		stats.Waiting += node.State == EBuildStepState::WaitingForInputs ? 1u : 0u;
	}
	for (const SDrainingRun& draining : DrainingRuns)
	{
		stats.Running += draining.ReleasedFlag->load(std::memory_order_acquire) ? 0u : 1u;
	}
	stats.OpenRequests = static_cast<uint32>(Requests.size());
	return stats;
}

std::optional<EBuildStepState> CBuildScheduler::FindStepState (FStringView Key) const
{
	const auto it = NodesByKey.find(FString(Key));
	if (it == NodesByKey.end())
	{
		return std::nullopt;
	}
	return Nodes.at(it->second).State;
}
}
