#include "Reflect/TypeDesc.h"

#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/Upgrade.h"


// The exports a module's upgrader calls (TypeDesc.h, SDataNodeRef and SUpgradeContext): each forwards to the document's
// working copy (CDataTreeEdit), so the tree class stays out of the module ABI. Every call on an invalid handle (no tree,
// or a node that is gone) answers with the empty answer, the default or false, as the contract says.
namespace frt::reflect
{
namespace
{
[[nodiscard]] FString NumberText (int64 Value)
{
	FString text;
	AppendCanonicalNumber(text, Value);
	return text;
}

[[nodiscard]] FString NumberText (double Value)
{
	FString text;
	AppendCanonicalNumber(text, Value);
	return text;
}

[[nodiscard]] SDataNodeRef MakeRef (CDataTreeEdit* Tree, uint32 Node) noexcept
{
	return Node == CDataTreeEdit::InvalidNode ? SDataNodeRef {} : SDataNodeRef { Tree, Node };
}
}


bool SDataNodeRef::IsValid () const noexcept
{
	return Tree != nullptr && Tree->IsValid(Node);
}

EDataNodeKind SDataNodeRef::GetKind () const noexcept
{
	return Tree != nullptr ? Tree->GetKind(Node) : EDataNodeKind::Null;
}

SDataNodeRef SDataNodeRef::Find (FStringView Path) const noexcept
{
	return IsValid() ? MakeRef(Tree, Tree->Find(Node, Path)) : SDataNodeRef {};
}

bool SDataNodeRef::Has (FStringView Key) const noexcept
{
	return IsValid() && Tree->FindChild(Node, Key) != CDataTreeEdit::InvalidNode;
}

uint32 SDataNodeRef::GetCount () const noexcept
{
	return Tree != nullptr ? Tree->GetCount(Node) : 0u;
}

FStringView SDataNodeRef::GetKey (uint32 Index) const noexcept
{
	return Tree != nullptr ? Tree->GetKey(Node, Index) : FStringView();
}

SDataNodeRef SDataNodeRef::GetValue (uint32 Index) const noexcept
{
	return Tree != nullptr ? MakeRef(Tree, Tree->GetValue(Node, Index)) : SDataNodeRef {};
}

FStringView SDataNodeRef::GetText () const noexcept
{
	return Tree != nullptr && Tree->GetKind(Node) == EDataNodeKind::Scalar ? Tree->GetText(Node) : FStringView();
}

bool SDataNodeRef::GetBool (FStringView Key, bool Default) const
{
	if (!IsValid())
	{
		return Default;
	}
	return Tree->AsBool(Tree->FindChild(Node, Key)).value_or(Default);
}

int64 SDataNodeRef::GetInt64 (FStringView Key, int64 Default) const
{
	if (!IsValid())
	{
		return Default;
	}
	return Tree->AsInt64(Tree->FindChild(Node, Key)).value_or(Default);
}

double SDataNodeRef::GetDouble (FStringView Key, double Default) const
{
	if (!IsValid())
	{
		return Default;
	}
	return Tree->AsDouble(Tree->FindChild(Node, Key)).value_or(Default);
}

FStringView SDataNodeRef::GetString (FStringView Key, FStringView Default) const
{
	if (!IsValid())
	{
		return Default;
	}
	const uint32 child = Tree->FindChild(Node, Key);
	if (Tree->GetKind(child) != EDataNodeKind::Scalar || Tree->IsNull(child))
	{
		return Default;
	}
	return Tree->GetText(child);
}

bool SDataNodeRef::SetBool (FStringView Key, bool Value) const
{
	return IsValid()
		&& Tree->SetScalar(Node, Key, Value ? FStringView("true") : FStringView("false")) != CDataTreeEdit::InvalidNode;
}

bool SDataNodeRef::SetInt64 (FStringView Key, int64 Value) const
{
	return IsValid() && Tree->SetScalar(Node, Key, NumberText(Value).View()) != CDataTreeEdit::InvalidNode;
}

bool SDataNodeRef::SetDouble (FStringView Key, double Value) const
{
	return IsValid() && Tree->SetScalar(Node, Key, NumberText(Value).View()) != CDataTreeEdit::InvalidNode;
}

bool SDataNodeRef::SetString (FStringView Key, FStringView Value) const
{
	// Text is text whatever it spells: quoted, so "10" stays a string (the emitter drops quotes that are not needed).
	return IsValid() && Tree->SetScalar(Node, Key, Value, EScalarStyle::DoubleQuoted) != CDataTreeEdit::InvalidNode;
}

bool SDataNodeRef::SetNull (FStringView Key) const
{
	return IsValid() && Tree->SetNull(Node, Key) != CDataTreeEdit::InvalidNode;
}

bool SDataNodeRef::SetSubtree (FStringView Key, SDataNodeRef Source) const
{
	if (!IsValid() || !Source.IsValid())
	{
		return false;
	}
	if (Source.Tree == Tree)
	{
		return Tree->SetSubtree(Node, Key, Source.Node) != CDataTreeEdit::InvalidNode;
	}
	CDataTree copy;
	return Source.Tree->FinishSubtree(Source.Node, copy)
		&& Tree->SetSubtree(Node, Key, copy.GetRoot()) != CDataTreeEdit::InvalidNode;
}

bool SDataNodeRef::Remove (FStringView Key) const
{
	return IsValid() && Tree->Remove(Node, Key);
}

bool SDataNodeRef::Rename (FStringView Key, FStringView NewKey) const
{
	return IsValid() && Tree->Rename(Node, Key, NewKey);
}

SDataNodeRef SDataNodeRef::AddMap (FStringView Key) const
{
	if (!IsValid())
	{
		return {};
	}
	if (Tree->GetKind(Node) == EDataNodeKind::Sequence)
	{
		return MakeRef(Tree, Tree->AppendMap(Node));
	}
	return MakeRef(Tree, Tree->SetMap(Node, Key));
}

SDataNodeRef SDataNodeRef::AddSequence (FStringView Key) const
{
	if (!IsValid())
	{
		return {};
	}
	if (Tree->GetKind(Node) == EDataNodeKind::Sequence)
	{
		return MakeRef(Tree, Tree->AppendSequence(Node));
	}
	return MakeRef(Tree, Tree->SetSequence(Node, Key));
}

SDataNodeRef SDataNodeRef::AppendMap () const
{
	return IsValid() ? MakeRef(Tree, Tree->AppendMap(Node)) : SDataNodeRef {};
}

bool SDataNodeRef::AppendString (FStringView Value) const
{
	return IsValid() && Tree->AppendScalar(Node, Value, EScalarStyle::DoubleQuoted) != CDataTreeEdit::InvalidNode;
}

bool SDataNodeRef::RemoveAt (uint32 Index) const
{
	return IsValid() && Tree->RemoveAt(Node, Index);
}


uint32 SUpgradeContext::GetFromVersion () const noexcept
{
	return Impl != nullptr ? static_cast<const detail::SUpgradeRun*>(Impl)->FromVersion : 0u;
}

uint32 SUpgradeContext::GetTypeVersion () const noexcept
{
	return Impl != nullptr ? static_cast<const detail::SUpgradeRun*>(Impl)->TypeVersion : 0u;
}

SDataNodeRef SUpgradeContext::GetDocument () const noexcept
{
	if (Impl == nullptr)
	{
		return {};
	}
	const detail::SUpgradeRun& run = *static_cast<const detail::SUpgradeRun*>(Impl);
	return SDataNodeRef { run.Tree, run.Document };
}

void SUpgradeContext::Report (ESeverity Severity, FStringView FieldPath, FStringView Message) const
{
	if (Impl == nullptr)
	{
		return;
	}
	detail::SUpgradeRun& run = *static_cast<detail::SUpgradeRun*>(Impl);
	if (run.Diagnostics == nullptr)
	{
		return;
	}
	SDiagnostic diagnostic;
	diagnostic.Severity = Severity;
	diagnostic.Subject = FString(run.Subject);
	FString path(run.FieldPrefix);
	if (!FieldPath.IsEmpty())
	{
		if (!path.IsEmpty())
		{
			path += '.';
		}
		path += FieldPath;
	}
	diagnostic.FieldPath = std::move(path);
	diagnostic.Message = FString(Message);
	run.Diagnostics->push_back(std::move(diagnostic));
	run.bReportedError = run.bReportedError || Severity == ESeverity::Error;
}
}
