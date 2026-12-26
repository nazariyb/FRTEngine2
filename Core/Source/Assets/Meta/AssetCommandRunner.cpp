#include "Assets/Meta/AssetCommandRunner.h"

#include <algorithm>
#include <atomic>
#include <deque>

#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Meta/AssetCommandPlanners.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Unicode/DisplayText.h"


#if FRT_WITH_DEV_TOOLS
// The tickets and the plans, and the commands about open documents: an Edit, a Save, Undo and Redo become requests to
// CDocumentSet, and their ticket ends when the documents have taken them or refused them. Nothing else is run yet: Submit
// plans the command and refuses it, with the plan's reasons or, where the plan has none, as "not built yet".
//
// There is no history over all commands yet. What stands for it is the undo stack of the document that is selected, which is
// the one that the inspector shows.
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


// A document that a command is about, and what the command asked of it.
struct DocumentPart_D
{
	SAssetId Id;
	FString Path;   // to name it when it is closed
	std::vector<std::shared_ptr<const DocumentRequest_D>> Requests;
};


struct Ticket_T
{
	uint64 Number = 0u;
	bool bPlan = false;   // RequestPlan's, not Submit's
	AssetCommandOutcome_D Outcome;
	std::shared_ptr<PlanJob_T> Job;                   // while it is planned
	std::shared_ptr<const AssetCommandPlan_D> Plan;   // a plan's, once it is made
	// Of a command about open documents, and what it says once all of its requests have ended.
	std::vector<DocumentPart_D> Documents;
	FString Success;   // "Saved Weapons.frt."; empty: the status line has nothing to say
	FString Failure;   // "Not saved"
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

		// The documents say whether they take it, when they do.
		case AssetCommandKind_E::Edit:
		case AssetCommandKind_E::Save: return;

		// Without a planner, by their nature. They need no plan, but none of them can be run yet.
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

// "Weapons.frt", as a person reads it.
[[nodiscard]] FString GetFileName (FStringView MountPath)
{
	return unicode::ToDisplayText(GetMountPathLeaf(MountPath));
}

[[nodiscard]] FString GetFileName (const CDataDocument& Document)
{
	return GetFileName(Document.GetMountPath().View());
}

/**
 * What an entry of a document's stack stands for, as the user did it. An entry sets a value or deletes its key
 * (CDataDocument). One of the redo stack does the edit again; one of the undo stack takes it back, so there it is turned round.
 */
[[nodiscard]] FString DescribeEntry (const CDataDocument& Document, const SAssetCommand& Entry, bool bRedo)
{
	using reflect::EReflectedEditOp;
	SAssetCommand done;
	done.Edit.FieldPath = Entry.Edit.FieldPath;
	done.Edit.Op = Entry.Edit.Op;
	if (!bRedo)
	{
		// Without a value there now, the edit was the one that deleted its key.
		const bool bHasValue = Document.GetOwnNode(Entry.Target).Find(Entry.Edit.FieldPath).IsValid();
		done.Edit.Op = bHasValue ? EReflectedEditOp::Set : EReflectedEditOp::Reset;
	}
	return FString::Format("{} in {}", DescribeAssetCommand(done), GetFileName(Document));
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

	Ticket_T& AddTicket (bool bPlan)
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
		}
		return ticket;
	}

	// A new ticket, its command on its way to a worker.
	Ticket_T& Start (SAssetCommand Command, bool bPlan)
	{
		Ticket_T& ticket = AddTicket(bPlan);
		if (!bQuiesced)
		{
			ticket.Job = StartPlan(std::move(Command));
		}
		return ticket;
	}

	// An Edit or a Save: requests to its documents, all of them or, where one refuses at once, none.
	uint64 SubmitToDocuments (const SAssetCommand& Command)
	{
		Ticket_T& ticket = AddTicket(false);
		if (bQuiesced)
		{
			return ticket.Number;
		}
		const bool bSave = Command.Kind == AssetCommandKind_E::Save;
		ticket.Failure = bSave ? "Not saved" : "Not applied";
		std::vector<SAssetId> targets;
		for (const AssetCommandItem_D& item : Command.Items)
		{
			targets.push_back(item.Asset);
		}
		if (targets.empty() && !bSave)
		{
			targets.push_back(Command.Target);
		}
		else if (targets.empty() && Desc.Documents != nullptr)
		{
			for (const CDataDocument* document : Desc.Documents->GetDocuments())
			{
				if (document->IsDirty() || Desc.Documents->HasPendingEdit(document->GetId()))
				{
					targets.push_back(document->GetId());
				}
			}
		}
		const auto makeEdit = [&Command] (const SAssetId& Target)
		{
			SAssetCommand edit;
			edit.Target = Target;
			edit.Edit = Command.Edit;
			edit.Options = Command.Options;
			return edit;
		};
		std::vector<FString> names;
		for (const SAssetId& target : targets)
		{
			CDataDocument* const document = Desc.Documents != nullptr ? Desc.Documents->Find(target) : nullptr;
			if (document == nullptr)
			{
				AddProblem(ticket, {}, "its document is not open here");
				continue;
			}
			FString error;
			// Behind a request that waits, only the document can say it, when its turn comes.
			if (!bSave && !Desc.Documents->HasPending(target) && !document->CanApply(makeEdit(target), &error))
			{
				AddProblem(ticket, document->GetMountPath(), error);
			}
			if (std::ranges::find(ticket.Documents, document->GetId(), &DocumentPart_D::Id) == ticket.Documents.end())
			{
				ticket.Documents.push_back({ document->GetId(), FString(document->GetMountPath()), {} });
				names.push_back(GetFileName(*document));
			}
		}
		if (!ticket.Outcome.Problems.empty())
		{
			End(ticket);
			return ticket.Number;
		}
		for (DocumentPart_D& part : ticket.Documents)
		{
			if (bSave)
			{
				Desc.Documents->RequestSave(part.Id);
				part.Requests.push_back(Desc.Documents->FollowLastRequest());
				continue;
			}
			for (const SAssetId& target : targets)
			{
				if (target.Guid == part.Id.Guid)
				{
					Desc.Documents->Enqueue(makeEdit(target));
					part.Requests.push_back(Desc.Documents->FollowLastRequest());
				}
			}
		}
		if (names.empty())
		{
			ticket.Success = "Nothing to save.";
			End(ticket);
			return ticket.Number;
		}
		const FString what = names.size() == 1u ? names.front() : FString::Format("{} files", names.size());
		ticket.Outcome.State = AssetCommandState_E::Running;
		ticket.Outcome.FilesTotal = bSave ? static_cast<uint32>(names.size()) : 0u;
		if (bSave)
		{
			ticket.Success = FString::Format("Saved {}.", what);
			Status = { ticket.Number, FString::Format("Saving {}", what), false, false };
		}
		return ticket.Number;
	}

	// The document whose undo stack stands for the history; null: there is none that can be written.
	[[nodiscard]] CDataDocument* FindHistory () const
	{
		const SelectionEntry_D* const focused = Desc.Selection != nullptr ? Desc.Selection->GetFocused() : nullptr;
		if (focused == nullptr || !focused->Asset.IsValid() || Desc.Documents == nullptr)
		{
			return nullptr;
		}
		CDataDocument* const document = Desc.Documents->Find(focused->Asset);
		return document != nullptr && !document->IsReadOnly() ? document : nullptr;
	}

	// What Undo, or Redo, would take; empty: nothing.
	[[nodiscard]] FString DescribeHistory (bool bRedo) const
	{
		const CDataDocument* const document = FindHistory();
		if (document == nullptr)
		{
			return {};
		}
		const std::span<const SAssetCommand> stack = bRedo ? document->GetRedoStack() : document->GetUndoStack();
		return stack.empty() ? FString() : DescribeEntry(*document, stack.back(), bRedo);
	}

	uint64 MoveInHistory (bool bRedo)
	{
		const CDataDocument* const document = FindHistory();
		if (bQuiesced || document == nullptr)
		{
			return 0u;
		}
		FString what = DescribeHistory(bRedo);
		if (Desc.Documents->HasPending(document->GetId()))
		{
			what = FString::Format("the last change in {}", GetFileName(*document));   // the one that waits, whatever it is
		}
		else if (what.IsEmpty())
		{
			return 0u;
		}
		const SAssetId id = document->GetId();
		if (bRedo)
		{
			Desc.Documents->RequestRedo(id);
		}
		else
		{
			Desc.Documents->RequestUndo(id);
		}
		Ticket_T& ticket = AddTicket(false);
		ticket.Documents.push_back({ id, FString(document->GetMountPath()), { Desc.Documents->FollowLastRequest() } });
		ticket.Success = FString::Format("{}: {}.", bRedo ? "Redid" : "Undid", what);
		ticket.Failure = bRedo ? "Not redone" : "Not undone";
		ticket.Outcome.State = AssetCommandState_E::Running;
		Status = { ticket.Number, FString::Format("{} {}", bRedo ? "Redo" : "Undo", what), false, false };
		return ticket.Number;
	}

	static void AddProblem (Ticket_T& Ticket, FStringView MountPath, FStringView Message)
	{
		SDiagnostic& problem = Ticket.Outcome.Problems.emplace_back();
		problem.Subject = FString(MountPath);
		problem.Message = FString(Message);
	}

	// Ends the ticket of a command about open documents once all of its requests have ended.
	bool UpdateDocuments (Ticket_T& Ticket)
	{
		for (const DocumentPart_D& part : Ticket.Documents)
		{
			if (!std::ranges::all_of(part.Requests, &DocumentRequest_D::bEnded))
			{
				return false;
			}
		}
		for (const DocumentPart_D& part : Ticket.Documents)
		{
			const auto refused = std::ranges::find_if(part.Requests, &DocumentRequest_D::bRefused);
			if (refused != part.Requests.end())
			{
				AddProblem(Ticket, part.Path, (*refused)->Reason);
			}
			else if (Ticket.Outcome.FilesTotal != 0u)
			{
				++Ticket.Outcome.FilesDone;
			}
		}
		End(Ticket);
		return true;
	}

	// The end of a command about open documents, by its problems. Of a save of several files the others are written all the same.
	void End (Ticket_T& Ticket)
	{
		AssetCommandOutcome_D& outcome = Ticket.Outcome;
		if (outcome.Problems.empty())
		{
			outcome.State = AssetCommandState_E::Applied;
			outcome.Text = Ticket.Success;
			// Whoever asked for this had not seen a refusal that came after it.
			const bool bUnseen = Status.bRefused && Ticket.Number <= LastTicketAtRefusal;
			if (!bUnseen && (!Ticket.Success.IsEmpty() || Status.bRefused))
			{
				Status = { Ticket.Success.IsEmpty() ? 0u : Ticket.Number, Ticket.Success, false, false };
			}
			return;
		}
		outcome.State = AssetCommandState_E::Refused;
		const SDiagnostic& first = outcome.Problems.front();
		if (Ticket.Documents.size() > 1u)
		{
			outcome.Text =
				FString::Format("{}: {} of {} files", Ticket.Failure, outcome.Problems.size(), Ticket.Documents.size());
		}
		else if (first.Subject.IsEmpty())
		{
			outcome.Text = FString::Format("{}: {}", Ticket.Failure, first.Message);
		}
		else
		{
			outcome.Text = FString::Format("{}: {}: {}", Ticket.Failure, GetFileName(first.Subject), first.Message);
		}
		SayRefused(Ticket);
	}

	void SayRefused (const Ticket_T& Ticket)
	{
		Status = { Ticket.Number, Ticket.Outcome.Text, true, false };
		LastTicketAtRefusal = LastTicket;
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
			if (!ticket.Documents.empty() && !HasEnded(ticket.Outcome.State))
			{
				if (bQuiesced)
				{
					GiveUp(ticket);
				}
				else
				{
					bMoved = UpdateDocuments(ticket) || bMoved;
				}
				continue;
			}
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
			SayRefused(Ticket);
		}
	}

	void GiveUp (Ticket_T& Ticket)
	{
		Ticket.Outcome.State = AssetCommandState_E::NotApplied;
		Ticket.Outcome.Text = "Not applied: the project is closing";
		if (!Ticket.bPlan)
		{
			SayRefused(Ticket);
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
	uint64 LastTicketAtRefusal = 0u;   // LastTicket when Status became one
	bool bQuiesced = false;            // from then on nothing of Desc is touched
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
	if (Command.Kind == AssetCommandKind_E::Edit || Command.Kind == AssetCommandKind_E::Save)
	{
		return Impl->SubmitToDocuments(Command);
	}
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
	return false;   // no command is under way for longer than a frame but a save that waits for the writer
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
		if (const Ticket_T* const waiting = Impl->Find(Ticket);
			waiting != nullptr && !waiting->Documents.empty() && !HasEnded(waiting->Outcome.State))
		{
			(void)Impl->Desc.Documents->ApplyPending();   // no frame begins meanwhile
		}
		bMoved = Impl->Pump();
		const Ticket_T* const ticket = Impl->Find(Ticket);
		return ticket == nullptr || HasEnded(ticket->Outcome.State);
	};
	const auto isCheckingOut = [this, Ticket]
	{
		const Ticket_T* const waiting = Impl->Find(Ticket);
		return std::ranges::any_of(
			waiting->Documents,
			[this] (const DocumentPart_D& Part) { return Impl->Desc.Documents->IsCheckingOut(Part.Id); });
	};
	// The pool gives up when it was idle before it asked; what it was handed since is one more reason to wait.
	while (!Impl->Desc.WorkerPool->PumpUntil(done) && (bMoved || isCheckingOut()))
	{}
	return GetOutcome(Ticket);
}

FString AssetCommands_T::DescribeUndo () const
{
	Impl->CheckOwnerThread();
	return Impl->DescribeHistory(false);
}

FString AssetCommands_T::DescribeRedo () const
{
	Impl->CheckOwnerThread();
	return Impl->DescribeHistory(true);
}

uint64 AssetCommands_T::Undo ()
{
	Impl->CheckOwnerThread();
	return Impl->MoveInHistory(false);
}

uint64 AssetCommands_T::Redo ()
{
	Impl->CheckOwnerThread();
	return Impl->MoveInHistory(true);
}

void AssetCommands_T::Quiesce ()
{
	Impl->Quiesce();
}
}
#endif
