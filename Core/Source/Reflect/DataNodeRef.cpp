#include "Reflect/TypeDesc.h"


// Stage-0 stub (design M5 brief, S0 item 1): the exports an upgrader calls link, and every one answers as an invalid
// handle does (no CDataTreeEdit exists yet). Piece E5 replaces this file with the calls into CDataTreeEdit.
namespace frt::reflect
{
bool SDataNodeRef::IsValid () const noexcept
{
	return Tree != nullptr;
}

EDataNodeKind SDataNodeRef::GetKind () const noexcept
{
	return EDataNodeKind::Null;
}

SDataNodeRef SDataNodeRef::Find (FStringView /*Path*/) const noexcept
{
	return {};
}

bool SDataNodeRef::Has (FStringView /*Key*/) const noexcept
{
	return false;
}

uint32 SDataNodeRef::GetCount () const noexcept
{
	return 0u;
}

FStringView SDataNodeRef::GetKey (uint32 /*Index*/) const noexcept
{
	return {};
}

SDataNodeRef SDataNodeRef::GetValue (uint32 /*Index*/) const noexcept
{
	return {};
}

FStringView SDataNodeRef::GetText () const noexcept
{
	return {};
}

bool SDataNodeRef::GetBool (FStringView /*Key*/, bool Default) const
{
	return Default;
}

int64 SDataNodeRef::GetInt64 (FStringView /*Key*/, int64 Default) const
{
	return Default;
}

double SDataNodeRef::GetDouble (FStringView /*Key*/, double Default) const
{
	return Default;
}

FStringView SDataNodeRef::GetString (FStringView /*Key*/, FStringView Default) const
{
	return Default;
}

bool SDataNodeRef::SetBool (FStringView /*Key*/, bool /*Value*/) const
{
	return false;
}

bool SDataNodeRef::SetInt64 (FStringView /*Key*/, int64 /*Value*/) const
{
	return false;
}

bool SDataNodeRef::SetDouble (FStringView /*Key*/, double /*Value*/) const
{
	return false;
}

bool SDataNodeRef::SetString (FStringView /*Key*/, FStringView /*Value*/) const
{
	return false;
}

bool SDataNodeRef::SetNull (FStringView /*Key*/) const
{
	return false;
}

bool SDataNodeRef::SetSubtree (FStringView /*Key*/, SDataNodeRef /*Source*/) const
{
	return false;
}

bool SDataNodeRef::Remove (FStringView /*Key*/) const
{
	return false;
}

bool SDataNodeRef::Rename (FStringView /*Key*/, FStringView /*NewKey*/) const
{
	return false;
}

SDataNodeRef SDataNodeRef::AddMap (FStringView /*Key*/) const
{
	return {};
}

SDataNodeRef SDataNodeRef::AddSequence (FStringView /*Key*/) const
{
	return {};
}

SDataNodeRef SDataNodeRef::AppendMap () const
{
	return {};
}

bool SDataNodeRef::AppendString (FStringView /*Value*/) const
{
	return false;
}

bool SDataNodeRef::RemoveAt (uint32 /*Index*/) const
{
	return false;
}

uint32 SUpgradeContext::GetFromVersion () const noexcept
{
	return 0u;
}

uint32 SUpgradeContext::GetTypeVersion () const noexcept
{
	return 0u;
}

SDataNodeRef SUpgradeContext::GetDocument () const noexcept
{
	return {};
}

void SUpgradeContext::Report (ESeverity /*Severity*/, FStringView /*FieldPath*/, FStringView /*Message*/) const
{
}
}
