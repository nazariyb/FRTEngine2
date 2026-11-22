#include "Assets/Runtime/SlotApi.h"


// Stage-0 stub (design M6 brief, S0 item 3): there is no slot table yet, so every handle answers as an invalid one does:
// no ref changes, no payload, no type. Piece B6 replaces this file with the slot API over Assets/Runtime/SlotTable.h.
namespace frt::assets::detail
{
void AddPublicRef (HAsset /*Slot*/) noexcept
{
}

void ReleasePublicRef (HAsset /*Slot*/) noexcept
{
}

HAsset MakeTypedRef (HAsset /*Slot*/, reflect::TypeId /*Type*/, reflect::TypeId /*RowType*/) noexcept
{
	return {};
}

bool IsSlotOfType (HAsset /*Slot*/, reflect::TypeId /*Type*/, reflect::TypeId /*RowType*/) noexcept
{
	return false;
}

const void* GetPayload (HAsset /*Slot*/) noexcept
{
	return nullptr;
}

bool IsReady (HAsset /*Slot*/) noexcept
{
	return false;
}

bool HasFailed (HAsset /*Slot*/) noexcept
{
	return false;
}

bool IsBound (HAsset /*Slot*/) noexcept
{
	return false;
}

EAssetState GetState (HAsset /*Slot*/) noexcept
{
	return EAssetState::Registered;
}

uint32 GetContentVersion (HAsset /*Slot*/) noexcept
{
	return 0u;
}

SAssetId64 GetSlotId (HAsset /*Slot*/) noexcept
{
	return {};
}

HAsset Resolve (HAsset /*Slot*/) noexcept
{
	return {};
}

HAsset FindResident (SAssetId64 /*Id*/) noexcept
{
	return {};
}

HAsset FindLoaded (SAssetId64 /*Id*/) noexcept
{
	return {};
}

reflect::TypeId FindRefTypeId (FStringView /*TypeName*/) noexcept
{
	return reflect::InvalidTypeId;
}
}
