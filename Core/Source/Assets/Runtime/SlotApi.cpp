#include "Assets/Runtime/SlotApi.h"

#include "Asserts.h"
#include "Assets/Runtime/SlotTable.h"
#include "Log/Log.h"
#include "Reflect/TypeRegistry.h"


// The exported slot functions (AssetManager-Design §8.2, §8.3, §8.9; M6 decisions 2, 21, 50, 51; piece B6) over the
// current slot table (CSlotTable::GetCurrent). Every function first finds a started table and a live handle: with none
// (no table started yet, ShutDown ran, an invalid or stale handle) it does nothing and answers null, false, 0 or an
// invalid handle. Main-thread rules are frt_assert (Debug and Development); decision 51's wrong type and the Unbound
// sentinel assert in Debug only, as the decisions say, and are logged or answered null elsewhere.
namespace frt::assets::detail
{
namespace
{
// The started current table, or null.
CSlotTable* GetActive () noexcept
{
	CSlotTable* const table = CSlotTable::GetCurrent();
	return table != nullptr && table->IsStarted() ? table : nullptr;
}

// Whether Type is Want or derives from it (STypeInfo::Base, through the process-wide registry).
bool IsTypeOrDerived (reflect::TypeId Type, reflect::TypeId Want) noexcept
{
	if (Want == reflect::InvalidTypeId)
	{
		return false;
	}
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	for (uint32 depth = 0u; depth < 64u && Type != reflect::InvalidTypeId; ++depth)
	{
		if (Type == Want)
		{
			return true;
		}
		const reflect::STypeInfo* const info = registry.Get(Type);
		Type = info != nullptr ? info->Base : reflect::InvalidTypeId;
	}
	return false;
}

FStringView GetTypeName (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* const info =
		Type != reflect::InvalidTypeId ? reflect::CTypeRegistry::Get().Get(Type) : nullptr;
	return info != nullptr ? info->Name : FStringView("an unregistered type");
}

/**
 * Decision 51's check for a live Slot: its type is Type or derived from it and, for a table view, its row type is RowType
 * (exactly: rows are stored by their own type). On a mismatch, one LOAD001 line per slot occupant (Subject: the debug
 * name, else the id), and Debug asserts after it. A slot with no type at all - no asset type, no reflected type, no row
 * type: the Failed slot the manager makes for an id or path the catalog does not hold (§8.9) - is no mismatch but a
 * reference that does not resolve, a content error its own failure reports once (LOAD001, LOAD003 cooked): false, with no
 * second line and no assert.
 */
bool CheckSlotType (CSlotTable& Table, HAsset Slot, reflect::TypeId Type, reflect::TypeId RowType) noexcept
{
	const reflect::TypeId slotType = Table.GetType(Slot);
	const reflect::TypeId slotRowType = Table.GetRowType(Slot);
	if (IsTypeOrDerived(slotType, Type) && (RowType == reflect::InvalidTypeId || slotRowType == RowType))
	{
		return true;
	}
	if (slotType == reflect::InvalidTypeId && slotRowType == reflect::InvalidTypeId
		&& Table.GetAssetType(Slot) == EAssetTypeIndex::Invalid)
	{
		return false;
	}
	if (Table.MarkWrongTypeReported(Slot))
	{
		const FStringView name = Table.GetDebugName(Slot);
		const FString subject =
			!name.IsEmpty() ? FString(name) : FString::Format("asset {:016x}", Table.GetId64(Slot).Value);
		if (RowType != reflect::InvalidTypeId)
		{
			log::Error(
				log::Assets,
				"LOAD001 {}: a handle of a table of {} rows refers to a {} of {} rows; the handle is empty", subject,
				GetTypeName(RowType), GetTypeName(slotType), GetTypeName(slotRowType));
		}
		else
		{
			log::Error(
				log::Assets, "LOAD001 {}: a handle of type {} refers to an asset of type {}; the handle is empty",
				subject, GetTypeName(Type), GetTypeName(slotType));
		}
	}
#if FRT_BUILD_DEBUG
	[[maybe_unused]] const bool bTypedHandleMatchesItsSlotType = false;
	frt_assert(bTypedHandleMatchesItsSlotType);
#endif
	return false;
}

bool IsLoadedState (EAssetState State, bool bFailedToo) noexcept
{
	return State == EAssetState::Ready || State == EAssetState::Cached || (bFailedToo && State == EAssetState::Failed);
}

// FindResident and FindLoaded: an id lookup, main thread only (decision 21). A Cached owner whose payload names a slot that
// was freed is neither (M9b decision 13, G4-2: the slot table's dependency-gone bit, read with the state from one load) until
// a request or a revival loads it again.
HAsset FindInState (SAssetId64 Id, bool bFailedToo) noexcept
{
	CSlotTable* const table = GetActive();
	if (table == nullptr || !Id.IsValid())
	{
		return {};
	}
	frt_assert(table->IsMainThread());
	const HAsset slot = table->Find(Id);
	if (!slot.IsValid())
	{
		return {};
	}
	bool bDependencyGone = false;
	const EAssetState state = table->GetState(slot, bDependencyGone);
	return IsLoadedState(state, bFailedToo) && !bDependencyGone ? slot : HAsset {};
}
}


void AddPublicRef (HAsset Slot) noexcept
{
	if (CSlotTable* const table = GetActive())
	{
		table->AddRef(Slot, ESlotCount::Public);
	}
}

void ReleasePublicRef (HAsset Slot) noexcept
{
	if (CSlotTable* const table = GetActive())
	{
		table->ReleaseRef(Slot, ESlotCount::Public);
	}
}

HAsset MakeTypedRef (HAsset Slot, reflect::TypeId Type, reflect::TypeId RowType) noexcept
{
	CSlotTable* const table = GetActive();
	if (table == nullptr)
	{
		return {};
	}
	frt_assert(table->IsMainThread());
	if (!table->IsLive(Slot) || !CheckSlotType(*table, Slot, Type, RowType))
	{
		return {};
	}
	table->AddRef(Slot, ESlotCount::Public);
	return Slot;
}

bool IsSlotOfType (HAsset Slot, reflect::TypeId Type, reflect::TypeId RowType) noexcept
{
	CSlotTable* const table = GetActive();
	if (table == nullptr)
	{
		return false;
	}
	frt_assert(table->IsMainThread());
	return table->IsLive(Slot) && CheckSlotType(*table, Slot, Type, RowType);
}

const void* GetPayload (HAsset Slot) noexcept
{
	CSlotTable* const table = GetActive();
	if (table == nullptr)
	{
		return nullptr;
	}
	const void* const payload = table->GetPayload(Slot);
	if (payload == CSlotTable::GetUnboundSentinel())
	{
#if FRT_BUILD_DEBUG
		// A typed read of a slot whose type's module was released (§6.7, §8.9).
		[[maybe_unused]] const bool bSlotTypeIsBound = false;
		frt_assert(bSlotTypeIsBound);
#endif
		return nullptr;
	}
	return payload;
}

bool IsReady (HAsset Slot) noexcept
{
	// Any thread: the state and the dependency-gone bit from one load (M9b decision 13, G4-2: a Cached owner whose payload
	// names a freed slot is not Ready; a stale handle reads Registered).
	CSlotTable* const table = GetActive();
	if (table == nullptr)
	{
		return false;
	}
	bool bDependencyGone = false;
	const EAssetState state = table->GetState(Slot, bDependencyGone);
	return IsLoadedState(state, false) && !bDependencyGone;
}

bool HasFailed (HAsset Slot) noexcept
{
	CSlotTable* const table = GetActive();
	return table != nullptr && table->IsLive(Slot) && table->GetState(Slot) == EAssetState::Failed;
}

bool IsBound (HAsset Slot) noexcept
{
	CSlotTable* const table = GetActive();
	return table != nullptr && table->IsLive(Slot) && table->GetPayload(Slot) != CSlotTable::GetUnboundSentinel();
}

EAssetState GetState (HAsset Slot) noexcept
{
	CSlotTable* const table = GetActive();
	return table != nullptr ? table->GetState(Slot) : EAssetState::Registered;
}

uint32 GetContentVersion (HAsset Slot) noexcept
{
	CSlotTable* const table = GetActive();
	return table != nullptr ? table->GetContentVersion(Slot) : 0u;
}

SAssetId64 GetSlotId (HAsset Slot) noexcept
{
	CSlotTable* const table = GetActive();
	return table != nullptr ? table->GetId64(Slot) : SAssetId64 {};
}

HAsset Resolve (HAsset Slot) noexcept
{
	CSlotTable* const table = GetActive();
	if (table == nullptr)
	{
		return {};
	}
	frt_assert(table->IsMainThread());
	return table->IsLive(Slot) ? Slot : HAsset {};
}

HAsset FindResident (SAssetId64 Id) noexcept
{
	return FindInState(Id, false);
}

HAsset FindLoaded (SAssetId64 Id) noexcept
{
	return FindInState(Id, true);
}

reflect::TypeId FindRefTypeId (FStringView TypeName) noexcept
{
	const CSlotTable* const table = CSlotTable::GetCurrent();
	if (table != nullptr && table->IsShutDown())
	{
		return reflect::InvalidTypeId;
	}
	return reflect::CTypeRegistry::Get().Find(TypeName).Type;
}
}
