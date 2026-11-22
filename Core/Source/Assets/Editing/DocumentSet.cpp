#include "Assets/Editing/DocumentSet.h"

#include <utility>

#include "Reflect/TreeWalkers.h"


namespace frt::assets
{
namespace
{
constexpr FStringLiteral NoteKey = "$note";

[[nodiscard]] SAssetId MainOf (const SAssetId& Id) noexcept
{
	return SAssetId { Id.Guid, 0u };
}
}


CDocumentSet::CDocumentSet (IDataDocumentHost* InHost) noexcept
	: Host(InHost)
{}

CDocumentSet::~CDocumentSet () = default;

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
	std::erase_if(Pending, [&] (const SRequest& Request) { return Request.Document.Guid == Id.Guid; });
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

uint32 CDocumentSet::ReconcileWithDisk (TFunctionRef<hash::SContentHash (FStringView MountPath)> RegistryHash)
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
			document->SetStatus("The file changed on disk: Revert takes that version (your edits go), Save is refused", true);
			entry.bFlagged = true;
		}
	}
	ReconciledHashes.swap(reconciled);
	return changed;
}

void CDocumentSet::Enqueue (SAssetCommand Command)
{
	SRequest& request = Pending.emplace_back();
	request.Kind = ERequest::Edit;
	request.Document = MainOf(Command.Target);
	request.Command = std::move(Command);
}

void CDocumentSet::RequestUndo (const SAssetId& Document)
{
	Pending.push_back(SRequest { ERequest::Undo, MainOf(Document), {} });
}

void CDocumentSet::RequestRedo (const SAssetId& Document)
{
	Pending.push_back(SRequest { ERequest::Redo, MainOf(Document), {} });
}

void CDocumentSet::RequestSave (const SAssetId& Document)
{
	Pending.push_back(SRequest { ERequest::Save, MainOf(Document), {} });
}

void CDocumentSet::RequestRevert (const SAssetId& Document)
{
	Pending.push_back(SRequest { ERequest::Revert, MainOf(Document), {} });
}

uint32 CDocumentSet::ApplyPending ()
{
	std::vector<SRequest> requests;
	requests.swap(Pending);
	uint32 applied = 0u;
	std::vector<SGuid> held;   // documents whose save waits for a busy writer: their later requests wait with it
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
			continue;
		}
		FString error;
		bool bOk = false;
		switch (request.Kind)
		{
		case ERequest::Edit:
			bOk = document->Execute(request.Command, &error);
			if (bOk)
			{
				document->SetStatus(DescribeAssetCommand(request.Command), false);
			}
			break;
		case ERequest::Undo:
		{
			const FString what = document->CanUndo() ? DescribeAssetCommand(document->GetUndoStack().back()) : FString();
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

bool CDocumentAccess::ForEachField (FStringView Path, TFunctionRef<void (const reflect::SReflectedField&)> Visit) const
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
		if (!owner.IsEmpty() && !reflect::CanonicalReflectedPath(reflect::CTypeRegistry::Get(), ObjectType, owner, canonical))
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
	if (value.IsValid() || Path.IsEmpty() || !reflect::ResolveReflectedPath(reflect::CTypeRegistry::Get(), ObjectType, Path).bValid)
	{
		return value;
	}
	FString canonical;
	return reflect::CanonicalReflectedPath(reflect::CTypeRegistry::Get(), ObjectType, Path, canonical) ? FindLeftOutDefault(ObjectType, canonical)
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
