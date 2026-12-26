#include "Assets/Meta/AssetCommandRunner.h"

#include <algorithm>
#include <atomic>
#include <deque>

#include "Assets/AssetRegistry.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Meta/AssetCommandPlanners.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"


#if FRT_WITH_DEV_TOOLS
// The tickets and the plans. Nothing is run yet: Submit plans its command and refuses it, with the plan's reasons or, where
// the plan has none, as "not built yet".
namespace frt::assets
{
namespace
{
// A command on its way through its planner. The worker writes Plan and bRan; bFinished is set when its work is gone, run or
// dropped (a module barrier's drain), by the guard that the work holds.
struct PlanJob_T
{
	SAssetCommand Command;
	std::shared_ptr<const CRegistryView> View;   // keeps what Context points at
	PlanContext_H Context;
	AssetCommandPlan_D Plan;
	std::atomic<bool> bRan = false;
	std::atomic<bool> bFinished = false;
};


struct FinishGuard_T
{
	explicit FinishGuard_T (std::shared_ptr<PlanJob_T> InJob)
		: Job(std::move(InJob))
	{}

	FinishGuard_T (FinishGuard_T&& Other) noexcept = default;
	FinishGuard_T& operator= (FinishGuard_T&&) = delete;

	~FinishGuard_T ()
	{
		if (Job != nullptr)
		{
			Job->bFinished.store(true, std::memory_order_release);
		}
	}

	std::shared_ptr<PlanJob_T> Job;
};


struct Ticket_T
{
	uint64 Number = 0u;
	bool bPlan = false;   // RequestPlan's, not Submit's
	AssetCommandOutcome_D Outcome;
	std::shared_ptr<PlanJob_T> Job;                   // while it is planned
	std::shared_ptr<const AssetCommandPlan_D> Plan;   // a plan's, once it is made
};


[[nodiscard]] bool HasEnded (AssetCommandState_E State) noexcept
{
	return State != AssetCommandState_E::Queued && State != AssetCommandState_E::Running;
}

void Refuse (FString Message, AssetCommandPlan_D& Out)
{
	SDiagnostic& refusal = Out.Refusals.emplace_back();
	refusal.Message = std::move(Message);
}

// On a worker.
void MakePlan (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	bool bPlanned = false;
	switch (Command.Kind)
	{
		case AssetCommandKind_E::SetMeta: bPlanned = PlanSetMeta(Context, Command, Out); break;
		case AssetCommandKind_E::Save: bPlanned = PlanSave(Context, Command, Out); break;
		case AssetCommandKind_E::Create: bPlanned = PlanCreate(Context, Command, Out); break;
		case AssetCommandKind_E::Import: bPlanned = PlanImport(Context, Command, Out); break;
		case AssetCommandKind_E::NewFolder: bPlanned = PlanNewFolder(Context, Command, Out); break;
		case AssetCommandKind_E::Move: bPlanned = PlanMove(Context, Command, Out); break;
		case AssetCommandKind_E::Duplicate: bPlanned = PlanDuplicate(Context, Command, Out); break;
		case AssetCommandKind_E::Delete: bPlanned = PlanDelete(Context, Command, Out); break;
		case AssetCommandKind_E::Repair: bPlanned = PlanRepair(Context, Command, Out); break;
		case AssetCommandKind_E::Consolidate: bPlanned = PlanConsolidate(Context, Command, Out); break;
		case AssetCommandKind_E::ReplaceReferences: bPlanned = PlanReplaceReferences(Context, Command, Out); break;
		case AssetCommandKind_E::RefreshReferences: bPlanned = PlanRefreshReferences(Context, Command, Out); break;
		case AssetCommandKind_E::PruneAliases: bPlanned = PlanPruneAliases(Context, Command, Out); break;
		case AssetCommandKind_E::ExtractMaterials: bPlanned = PlanExtractMaterials(Context, Command, Out); break;
		case AssetCommandKind_E::ConfirmRename: bPlanned = PlanConfirmRename(Context, Command, Out); break;
		case AssetCommandKind_E::AddRow: bPlanned = PlanAddRow(Context, Command, Out); break;
		case AssetCommandKind_E::RenameRow: bPlanned = PlanRenameRow(Context, Command, Out); break;
		case AssetCommandKind_E::DuplicateRows: bPlanned = PlanDuplicateRows(Context, Command, Out); break;
		case AssetCommandKind_E::DeleteRows: bPlanned = PlanDeleteRows(Context, Command, Out); break;
		case AssetCommandKind_E::ImportCsv: bPlanned = PlanImportCsv(Context, Command, Out); break;
		case AssetCommandKind_E::ConvertTable: bPlanned = PlanConvertTable(Context, Command, Out); break;

		// Without a planner, by their nature. They need no plan, but none of them can be run yet.
		case AssetCommandKind_E::Edit:
		case AssetCommandKind_E::RetryOperation:
		case AssetCommandKind_E::AbandonOperation:
		case AssetCommandKind_E::PinCodeUse:
		case AssetCommandKind_E::Rebuild:
		case AssetCommandKind_E::RetryBuild:
		case AssetCommandKind_E::EditSource:
			Refuse(FString::Format("{}: not built yet", enum_::ToString(Command.Kind)), Out);
			return;
	}
	if (!enum_::IsValid(Command.Kind))
	{
		Refuse(FString::Format("command kind {}: not built yet", static_cast<uint32>(Command.Kind)), Out);
	}
	if (!bPlanned)
	{
		// Whatever a planner left behind on its way to a no.
		Out.Op = {};
		Out.Edits.clear();
	}
}

// What a refused command says in one line.
[[nodiscard]] FString DescribeRefusal (const AssetCommandPlan_D& Plan)
{
	return Plan.Refusals.empty() ? FString() : Plan.Refusals.front().Message;
}
}


struct AssetCommands_T::Impl_T
{
	explicit Impl_T (const AssetCommandsDesc_D& InDesc)
		: Desc(InDesc)
		, CancelGroup(InDesc.WorkerPool->CreateCancelGroup())
	{}

	void CheckOwnerThread () const { frt_assert(bQuiesced || Desc.WorkerPool->IsOwnerThread()); }

	[[nodiscard]] Ticket_T* Find (uint64 Number)
	{
		const auto found = std::find_if(
			Tickets.begin(), Tickets.end(), [Number] (const Ticket_T& Ticket) { return Ticket.Number == Number; });
		return found != Tickets.end() ? &*found : nullptr;
	}

	// A new ticket, its command on its way to a worker.
	Ticket_T& Start (SAssetCommand Command, bool bPlan)
	{
		// The oldest that has ended goes. One that has not is never forgotten, however many came after it.
		while (Tickets.size() >= kMaxOutcomes)
		{
			const auto oldest = std::find_if(
				Tickets.begin(), Tickets.end(), [] (const Ticket_T& Ticket) { return HasEnded(Ticket.Outcome.State); });
			if (oldest == Tickets.end())
			{
				break;
			}
			Tickets.erase(oldest);
		}
		Ticket_T& ticket = Tickets.emplace_back();
		ticket.Number = ++LastTicket;
		ticket.bPlan = bPlan;
		if (bQuiesced)
		{
			GiveUp(ticket);
			return ticket;
		}
		ticket.Job = StartPlan(std::move(Command));
		return ticket;
	}

	[[nodiscard]] std::shared_ptr<PlanJob_T> StartPlan (SAssetCommand Command)
	{
		auto job = std::make_shared<PlanJob_T>();
		job->Command = std::move(Command);
		job->View = Desc.Registry->Acquire();
		FillContext(*job);
		Desc.WorkerPool->Submit(jobs::EWorkPriority::High, CancelGroup, [guard = FinishGuard_T(job)] ()
		{
			PlanJob_T& planned = *guard.Job;
			if (planned.View != nullptr)
			{
				MakePlan(planned.Context, planned.Command, planned.Plan);
			}
			else
			{
				Refuse("the assets are still being read", planned.Plan);
			}
			planned.bRan.store(true, std::memory_order_release);
		});
		return job;
	}

	// PlanContext_H::Writer stays null, as for a reader. CAssetRepairs makes its writers anew once every version control
	// provider has settled, so before that a worker must not read one.
	void FillContext (PlanJob_T& Job) const
	{
		PlanContext_H& context = Job.Context;
		context.View = Job.View.get();
		context.Mounts = &Desc.Registry->GetMounts();
		context.Rules = &Desc.Registry->GetRules();
		if (Desc.CodeUses != nullptr)
		{
			context.CodeUses = Desc.CodeUses->GetSnapshot();
		}
		if (Desc.Documents == nullptr)
		{
			return;
		}
		for (const CDataDocument* document : Desc.Documents->GetDirtyDocuments())
		{
			context.DirtyDocuments.push_back(document->GetMountPath());
		}
		if (!Job.Command.Items.empty())
		{
			// The rows of one command lie in one table.
			const CDataDocument* const document = Desc.Documents->Find(Job.Command.Items.front().Asset);
			if (document != nullptr && document->IsTable())
			{
				context.Document = document->TakeSnapshot();
			}
		}
	}

	// Takes the plans that are made. True: something went on, and the pool may have new work.
	bool Pump ()
	{
		bool bMoved = false;
		for (Ticket_T& ticket : Tickets)
		{
			if (ticket.Job == nullptr || !ticket.Job->bFinished.load(std::memory_order_acquire))
			{
				continue;
			}
			bMoved = true;
			const std::shared_ptr<PlanJob_T> job = std::move(ticket.Job);
			if (!job->bRan.load(std::memory_order_acquire))
			{
				if (bQuiesced)
				{
					GiveUp(ticket);
				}
				else
				{
					ticket.Job = StartPlan(std::move(job->Command));   // dropped by a drain before it ran
				}
				continue;
			}
			Take(ticket, *job);
		}
		return bMoved;
	}

	void Take (Ticket_T& Ticket, PlanJob_T& Job)
	{
		if (!Ticket.bPlan && Job.Plan.Refusals.empty())
		{
			Refuse(FString::Format("{}: not built yet", enum_::ToString(Job.Command.Kind)), Job.Plan);
		}
		Ticket.Outcome.Problems = Job.Plan.Refusals;
		Ticket.Outcome.Text = DescribeRefusal(Job.Plan);
		Ticket.Outcome.State = Job.Plan.Refusals.empty() ? AssetCommandState_E::Applied : AssetCommandState_E::Refused;
		if (Ticket.bPlan)
		{
			Ticket.Plan = std::make_shared<const AssetCommandPlan_D>(std::move(Job.Plan));
		}
		else
		{
			Status = { Ticket.Number, Ticket.Outcome.Text, true, false };
		}
	}

	void GiveUp (Ticket_T& Ticket)
	{
		Ticket.Outcome.State = AssetCommandState_E::NotApplied;
		Ticket.Outcome.Text = "Not applied: the project is closing";
		if (!Ticket.bPlan)
		{
			Status = { Ticket.Number, Ticket.Outcome.Text, true, false };
		}
	}

	void Quiesce ()
	{
		if (bQuiesced)
		{
			return;
		}
		CheckOwnerThread();
		bQuiesced = true;
		(void)Desc.WorkerPool->Cancel(CancelGroup);
		// What no worker has begun is dropped already (its guard says finished); what one makes is waited for.
		(void)Desc.WorkerPool->PumpUntil([this]
		{
			return std::all_of(Tickets.begin(), Tickets.end(), [] (const Ticket_T& Ticket)
			{
				return Ticket.Job == nullptr || Ticket.Job->bFinished.load(std::memory_order_acquire);
			});
		});
		Pump();
	}

	AssetCommandsDesc_D Desc;
	uint64 CancelGroup = 0u;
	std::deque<Ticket_T> Tickets;   // by number, the newest last
	uint64 LastTicket = 0u;
	AssetCommandStatus_D Status;
	bool bQuiesced = false;   // from then on nothing of Desc is touched
};


AssetCommands_T::AssetCommands_T (const AssetCommandsDesc_D& Desc)
	: Impl(std::make_unique<Impl_T>(Desc))
{
	Impl->CheckOwnerThread();
}

AssetCommands_T::~AssetCommands_T ()
{
	Impl->Quiesce();
}

uint64 AssetCommands_T::RequestPlan (SAssetCommand Command)
{
	Impl->CheckOwnerThread();
	return Impl->Start(std::move(Command), true).Number;
}

const AssetCommandPlan_D* AssetCommands_T::GetPlan (uint64 Ticket) const
{
	Impl->CheckOwnerThread();
	const Ticket_T* const ticket = Impl->Find(Ticket);
	return ticket != nullptr ? ticket->Plan.get() : nullptr;
}

uint64 AssetCommands_T::Submit (SAssetCommand Command)
{
	Impl->CheckOwnerThread();
	FString text = FString::Format("{}...", enum_::ToString(Command.Kind));
	const Ticket_T& ticket = Impl->Start(std::move(Command), false);
	if (!HasEnded(ticket.Outcome.State))
	{
		Impl->Status = { ticket.Number, std::move(text), false, false };
	}
	return ticket.Number;
}

AssetCommandOutcome_D AssetCommands_T::GetOutcome (uint64 Ticket) const
{
	Impl->CheckOwnerThread();
	if (const Ticket_T* const ticket = Impl->Find(Ticket))
	{
		return ticket->Outcome;
	}
	AssetCommandOutcome_D forgotten;
	forgotten.State = AssetCommandState_E::Forgotten;
	return forgotten;
}

AssetCommandStatus_D AssetCommands_T::GetStatus () const
{
	Impl->CheckOwnerThread();
	return Impl->Status;
}

void AssetCommands_T::DismissStatus ()
{
	Impl->CheckOwnerThread();
	const Ticket_T* const ticket = Impl->Find(Impl->Status.Ticket);
	if (ticket == nullptr || HasEnded(ticket->Outcome.State))
	{
		Impl->Status = {};
	}
}

bool AssetCommands_T::IsTouched (const SAssetId& Asset, FStringView MountPath) const
{
	(void)Asset;
	(void)MountPath;
	Impl->CheckOwnerThread();
	return false;   // no command gets as far as touching anything
}

void AssetCommands_T::Pump ()
{
	Impl->CheckOwnerThread();
	Impl->Pump();
}

AssetCommandOutcome_D AssetCommands_T::WaitFor (uint64 Ticket)
{
	Impl->CheckOwnerThread();
	bool bMoved = false;
	const auto done = [this, Ticket, &bMoved]
	{
		bMoved = Impl->Pump();
		const Ticket_T* const ticket = Impl->Find(Ticket);
		return ticket == nullptr || HasEnded(ticket->Outcome.State);
	};
	// The pool gives up when it was idle before it asked; what Pump has handed it since is one more reason to wait.
	while (!Impl->Desc.WorkerPool->PumpUntil(done) && bMoved)
	{}
	return GetOutcome(Ticket);
}

// The history has no entry yet.
FString AssetCommands_T::DescribeUndo () const
{
	Impl->CheckOwnerThread();
	return {};
}

FString AssetCommands_T::DescribeRedo () const
{
	Impl->CheckOwnerThread();
	return {};
}

uint64 AssetCommands_T::Undo ()
{
	Impl->CheckOwnerThread();
	return 0u;
}

uint64 AssetCommands_T::Redo ()
{
	Impl->CheckOwnerThread();
	return 0u;
}

void AssetCommands_T::Quiesce ()
{
	Impl->Quiesce();
}
}
#endif
