#include "Assets/Editing/DocumentSet.h"

#include <algorithm>
#include <utility>

#include "Jobs/WorkerPool.h"
#include "Reflect/TreeWalkers.h"


namespace frt::assets
{
namespace
{
constexpr FStringLiteral NoteKey = "$note";
constexpr FStringLiteral kClosed = "its document was closed";

[[nodiscard]] SAssetId MainOf (const SAssetId& Id) noexcept
{
	return SAssetId { Id.Guid, 0u };
}
}


CDocumentSet::CDocumentSet (IDataDocumentHost* InHost) noexcept
	: Host(InHost)
{}

CDocumentSet::~CDocumentSet () = default;

void CDocumentSet::ShutDown ()
{
	if (CheckOutPool != nullptr && !CheckOuts.empty())
	{
		// One not started yet is dropped (its guard says finished); one running is waited for.
		(void)CheckOutPool->Cancel(CheckOutGroup);
		(void)CheckOutPool->PumpUntil([this]
		{
			return std::all_of(
				CheckOuts.begin(), CheckOuts.end(),
				[] (const auto& Entry) { return Entry.second->bFinished.load(std::memory_order_acquire); });
		});
	}
	CheckOuts.clear();
}

CDocumentSet::ECheckOutWait CDocumentSet::StepCheckOut (
	jobs::CWorkerPool& Pool,
	CDataDocument& Document,
	const SAssetCommand& Command,
	FString& OutError)
{
	const SGuid guid = Document.GetId().Guid;
	if (const auto found = CheckOuts.find(guid); found != CheckOuts.end())
	{
		const std::shared_ptr<SCheckOutJob> job = found->second;
		if (!job->bFinished.load(std::memory_order_acquire))
		{
			return ECheckOutWait::Hold;
		}
		CheckOuts.erase(found);
		if (job->bRan.load(std::memory_order_acquire))
		{
			return Document.FinishCheckOut(job->Outcome, &OutError) ? ECheckOutWait::Ready : ECheckOutWait::Refused;
		}
		// Dropped before it ran (a module barrier drained the pool): asked again below.
	}
	// An edit that does not apply asks the VCS nothing.
	if (!Document.CanApply(Command, &OutError))
	{
		return ECheckOutWait::Refused;
	}
	CDataDocument::SCheckOutTask task;
	switch (Document.PrepareCheckOut(task, &OutError))
	{
		case CDataDocument::ECheckOutStep::Done: return ECheckOutWait::Ready;
		case CDataDocument::ECheckOutStep::Busy: return ECheckOutWait::Hold;
		case CDataDocument::ECheckOutStep::Refused: return ECheckOutWait::Refused;
		case CDataDocument::ECheckOutStep::Run: break;
	}
	if (CheckOutPool != &Pool)
	{
		CheckOutPool = &Pool;
		CheckOutGroup = Pool.CreateCancelGroup();
	}
	// The work holds the job's state and the task (the provider outlives it: ShutDown waits before the providers go), never
	// this set or the document, which may be closed meanwhile.
	struct SFinishGuard
	{
		std::shared_ptr<SCheckOutJob> Job;
		explicit SFinishGuard (std::shared_ptr<SCheckOutJob> InJob)
			: Job(std::move(InJob))
		{}
		SFinishGuard (SFinishGuard&& Other) noexcept = default;
		SFinishGuard& operator= (SFinishGuard&&) = delete;
		~SFinishGuard ()
		{
			if (Job)
			{
				Job->bFinished.store(true, std::memory_order_release);
			}
		}
	};
	auto job = std::make_shared<SCheckOutJob>();
	CheckOuts.emplace(guid, job);
	(void)Pool.Submit(jobs::EWorkPriority::High, CheckOutGroup, [guard = SFinishGuard(job), task = std::move(task)] ()
	{
		guard.Job->Outcome = CDataDocument::RunCheckOut(task);
		guard.Job->bRan.store(true, std::memory_order_release);
	});
	return ECheckOutWait::Hold;
}

CDataDocument* CDocumentSet::Open (const SAssetId& Id, FStringView MountPath, SDiagnostic* OutProblem)
{
	if (CDataDocument* open = Find(Id))
	{
		return open;
	}
	std::unique_ptr<CDataDocument> document = CDataDocument::Open(Host, MainOf(Id), MountPath, OutProblem);
	if (document == nullptr)
	{
		return nullptr;
	}
	CDataDocument* raw = document.get();
	Documents.emplace(Id.Guid, std::move(document));
	return raw;
}

CDataDocument* CDocumentSet::Find (const SAssetId& Id) const noexcept
{
	const auto found = Documents.find(Id.Guid);
	return found != Documents.end() ? found->second.get() : nullptr;
}

bool CDocumentSet::Close (const SAssetId& Id, bool bDiscard)
{
	const auto found = Documents.find(Id.Guid);
	if (found == Documents.end() || (found->second->IsDirty() && !bDiscard))
	{
		return false;
	}
	std::erase_if(Pending, [&] (const SRequest& Request)
	{
		if (Request.Document.Guid != Id.Guid)
		{
			return false;
		}
		EndRequest(Request, true, kClosed);
		return true;
	});
	LastEdits.erase(Id.Guid);
	CheckOuts.erase(Id.Guid);   // a check-out in flight finishes on its own state; its answer is dropped
	ReconciledHashes.erase(Id.Guid);
	Documents.erase(found);
	return true;
}

void CDocumentSet::CloseClean ()
{
	std::vector<SAssetId> clean;
	for (const auto& [guid, document] : Documents)
	{
		if (!document->IsDirty())
		{
			clean.push_back(document->GetId());
		}
	}
	for (const SAssetId& id : clean)
	{
		(void)Close(id);
	}
}

std::vector<CDataDocument*> CDocumentSet::GetDocuments () const
{
	std::vector<CDataDocument*> out;
	for (const auto& [guid, document] : Documents)
	{
		out.push_back(document.get());
	}
	return out;
}

std::vector<CDataDocument*> CDocumentSet::GetDirtyDocuments () const
{
	std::vector<CDataDocument*> out;
	for (const auto& [guid, document] : Documents)
	{
		if (document->IsDirty())
		{
			out.push_back(document.get());
		}
	}
	return out;
}

uint32 CDocumentSet::ReconcileWithDisk (TFunctionRef<hash::SContentHash(FStringView MountPath)> RegistryHash)
{
	if (!Pending.empty())
	{
		return 0u;
	}
	uint32 changed = 0u;
	std::map<SGuid, SReconciled> reconciled;
	for (const auto& [guid, document] : Documents)
	{
		const hash::SContentHash registry = RegistryHash(document->GetMountPath());
		if (registry == hash::SContentHash {})
		{
			continue;
		}
		const auto last = ReconciledHashes.find(guid);
		const bool bNewHash = last == ReconciledHashes.end() || last->second.Hash != registry;
		// A dirty document flagged for this hash that has become clean since (its edits undone) reads the file again now.
		const bool bUndoneSinceFlagged = !bNewHash && last->second.bFlagged && !document->IsDirty();
		SReconciled& entry = reconciled[guid];
		entry.Hash = registry;
		if (registry == document->GetDiskHash() || (!bNewHash && !bUndoneSinceFlagged))
		{
			entry.bFlagged = !bNewHash && last->second.bFlagged && document->IsDirty();
			continue;
		}
		++changed;
		if (!document->IsDirty())
		{
			RequestRevert(document->GetId());
		}
		else
		{
			document->SetStatus(
				"The file changed on disk: Revert takes that version (your edits go), Save is refused", true);
			entry.bFlagged = true;
		}
	}
	ReconciledHashes.swap(reconciled);
	return changed;
}

void CDocumentSet::AddRequest (ERequest Kind, const SAssetId& Document, SAssetCommand Command)
{
	Pending.push_back(SRequest { Kind, MainOf(Document), std::move(Command), nullptr });
	if (Kind != ERequest::Save && Kind != ERequest::Revert)
	{
		LastEdits[Document.Guid] = ++EditCount;
	}
}

void CDocumentSet::Enqueue (SAssetCommand Command)
{
	const SAssetId document = Command.Target;
	AddRequest(ERequest::Edit, document, std::move(Command));
}

void CDocumentSet::RequestUndo (const SAssetId& Document)
{
	AddRequest(ERequest::Undo, Document);
}

void CDocumentSet::RequestRedo (const SAssetId& Document)
{
	AddRequest(ERequest::Redo, Document);
}

void CDocumentSet::RequestSave (const SAssetId& Document)
{
	AddRequest(ERequest::Save, Document);
}

void CDocumentSet::RequestRevert (const SAssetId& Document)
{
	AddRequest(ERequest::Revert, Document);
}

std::shared_ptr<const DocumentRequest_D> CDocumentSet::FollowLastRequest ()
{
	frt_assert(!Pending.empty());
	SRequest& last = Pending.back();
	if (last.Followed == nullptr)
	{
		last.Followed = std::make_shared<DocumentRequest_D>();
	}
	return last.Followed;
}

void CDocumentSet::EndRequest (const SRequest& Request, bool bRefused, FStringView Reason)
{
	if (Request.Followed != nullptr)
	{
		*Request.Followed = { true, bRefused, FString(Reason) };
	}
}

bool CDocumentSet::HasPending (const SAssetId& Document) const noexcept
{
	return std::ranges::any_of(
		Pending, [&Document] (const SRequest& Request) { return Request.Document.Guid == Document.Guid; });
}

bool CDocumentSet::HasPendingEdit (const SAssetId& Document) const noexcept
{
	return std::ranges::any_of(Pending, [&Document] (const SRequest& Request)
	{
		return Request.Document.Guid == Document.Guid && Request.Kind != ERequest::Save
			&& Request.Kind != ERequest::Revert;
	});
}

bool CDocumentSet::IsCheckingOut (const SAssetId& Document) const noexcept
{
	return CheckOuts.contains(Document.Guid);
}

uint64 CDocumentSet::GetLastEdit (const SAssetId& Document) const noexcept
{
	const auto found = LastEdits.find(Document.Guid);
	return found != LastEdits.end() ? found->second : 0u;
}

void CDocumentSet::EndLostInteraction ()
{
	// No edit belongs to a drag yet: each is a step of its own, and nothing is left open.
}

uint32 CDocumentSet::ApplyPending ()
{
	std::vector<SRequest> requests;
	requests.swap(Pending);
	uint32 applied = 0u;
	std::vector<SGuid> held;   // documents whose save waits for a busy writer, or whose edit for its check-out: the rest waits too
	for (SRequest& request : requests)
	{
		if (std::find(held.begin(), held.end(), request.Document.Guid) != held.end())
		{
			Pending.push_back(std::move(request));
			continue;
		}
		CDataDocument* document = Find(request.Document);
		if (document == nullptr)
		{
			EndRequest(request, true, kClosed);
			continue;
		}
		FString error;
		bool bOk = false;
		switch (request.Kind)
		{
			case ERequest::Edit:
			{
				// The first check-out on the host's pool, never on this thread: the edit (and what follows it) waits for it.
				jobs::CWorkerPool* pool = Host != nullptr ? Host->GetWorkerPool() : nullptr;
				if (pool != nullptr && document->NeedsCheckOut())
				{
					const ECheckOutWait wait = StepCheckOut(*pool, *document, request.Command, error);
					if (wait == ECheckOutWait::Hold)
					{
						held.push_back(request.Document.Guid);
						Pending.push_back(std::move(request));
						continue;
					}
					if (wait == ECheckOutWait::Refused)
					{
						break;
					}
				}
				bOk = document->Execute(request.Command, &error);
				if (bOk)
				{
					document->SetStatus(DescribeAssetCommand(request.Command), false);
				}
				break;
			}
			case ERequest::Undo:
			{
				const FString what =
					document->CanUndo() ? DescribeAssetCommand(document->GetUndoStack().back()) : FString();
				bOk = document->Undo(&error);
				if (bOk)
				{
					document->SetStatus(FString::Format("Undone ({})", what), false);
				}
				break;
			}
			case ERequest::Redo:
				bOk = document->Redo(&error);
				if (bOk)
				{
					document->SetStatus("Redone", false);
				}
				break;
			case ERequest::Save:
			{
				bool bBusy = false;
				bOk = document->Save(&error, &bBusy);
				if (bBusy)
				{
					held.push_back(request.Document.Guid);
					Pending.push_back(std::move(request));
					continue;
				}
				if (bOk)
				{
					document->SetStatus("Saved", false);
				}
				break;
			}
			case ERequest::Revert:
				bOk = document->Revert(&error);
				if (bOk)
				{
					document->SetStatus("Reverted to the file", false);
				}
				break;
		}
		EndRequest(request, !bOk, error);
		if (!bOk)
		{
			document->SetStatus(std::move(error), true);
		}
		++applied;
	}
	return applied;
}


CDocumentAccess::CDocumentAccess (CDocumentSet& InSet, const SAssetId& InTarget, reflect::TypeId InObjectType)
	: CTreeLayersAccess(InObjectType, reflect::SWalkOptions {})
	, Set(&InSet)
	, Target(InTarget)
	, ObjectType(InObjectType)
{}

bool CDocumentAccess::EnsureCurrent () const
{
	const CDataDocument* document = Set->Find(Target);
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(ObjectType);
	const bool bBound = info != nullptr && info->bBound;
	if (document == BuiltFor && document != nullptr && document->GetRevision() == BuiltRevision && bBound == bBuiltBound
		&& (info == nullptr || info->Schema == BuiltSchema))
	{
		return Own.IsValid();
	}
	BuiltFor = document;
	BuiltRevision = document != nullptr ? document->GetRevision() : 0u;
	BuiltSchema = info != nullptr ? info->Schema : reflect::SSchemaRecord {};
	bBuiltBound = bBound;
	Effective = reflect::CDataTree();
	Own = {};
	if (document != nullptr && document->GetObjectType() == ObjectType)
	{
		const std::vector<reflect::HDataNode> layers = document->GetLayers(Target);
		if (!layers.empty())
		{
			Own = layers.back();
			Effective = reflect::MergeLayers(ObjectType, layers);
		}
	}
	// SetTrees only points the base at trees this object holds (or the document's), so it is a read's own business.
	const_cast<CDocumentAccess*>(this)->SetTrees(Own, Effective.IsEmpty() ? reflect::HDataNode() : Effective.GetRoot());
	return Own.IsValid();
}

bool CDocumentAccess::ForEachField (FStringView Path, TFunctionRef<void(const reflect::SReflectedField&)> Visit) const
{
	if (!EnsureCurrent())
	{
		return false;
	}
	// A field a whole value leaves out reads as ReadEffective reads it: its C++ default there.
	return CTreeLayersAccess::ForEachField(Path, [&] (const reflect::SReflectedField& Field)
	{
		if (Field.Value.IsValid() || Field.bKeyField)
		{
			Visit(Field);
			return;
		}
		reflect::SReflectedField filled = Field;
		filled.Value = FindLeftOutDefault(ObjectType, Field.Path);
		Visit(filled);
	});
}

reflect::HDataNode CDocumentAccess::Read (FStringView Path) const
{
	if (!EnsureCurrent())
	{
		return {};
	}
	// "<path>.$note" / "$note": the own map's comment there (never inherited, never a field).
	if (Path == NoteKey.View() || Path.EndsWith(".$note"))
	{
		const FStringView owner = Path == NoteKey.View() ? FStringView() : Path.LeftChop(NoteKey.Len() + 1u);
		FString canonical;
		if (!owner.IsEmpty()
			&& !reflect::CanonicalReflectedPath(reflect::CTypeRegistry::Get(), ObjectType, owner, canonical))
		{
			return {};
		}
		reflect::HDataNode node = Own;
		FStringView rest = canonical.View();
		while (node.IsValid() && !rest.IsEmpty())
		{
			const SStringSplit split = rest.SplitFirst('.');
			node = node.Find(split.Left);
			rest = split.bFound ? split.Right : FStringView();
		}
		return node.IsMap() ? node.FindChild(NoteKey) : reflect::HDataNode();
	}
	const reflect::HDataNode value = CTreeLayersAccess::Read(Path);
	if (value.IsValid() || Path.IsEmpty()
		|| !reflect::ResolveReflectedPath(reflect::CTypeRegistry::Get(), ObjectType, Path).bValid)
	{
		return value;
	}
	FString canonical;
	return reflect::CanonicalReflectedPath(reflect::CTypeRegistry::Get(), ObjectType, Path, canonical)
		? FindLeftOutDefault(ObjectType, canonical)
		: reflect::HDataNode();
}

bool CDocumentAccess::IsPresent (FStringView Path) const
{
	return EnsureCurrent() && CTreeLayersAccess::IsPresent(Path);
}

bool CDocumentAccess::IsReadOnly () const
{
	const CDataDocument* document = Set->Find(Target);
	return document == nullptr || document->IsReadOnly() || !EnsureCurrent() || !bBuiltBound;
}

bool CDocumentAccess::RequestEdit (const reflect::SReflectedEdit& Edit)
{
	if (IsReadOnly())
	{
		return false;
	}
	Set->Enqueue(SAssetCommand { Target, Edit });
	return true;
}
}
