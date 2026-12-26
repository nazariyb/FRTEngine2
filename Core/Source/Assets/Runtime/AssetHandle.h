#pragma once

#include <compare>

#include "CoreTypes.h"


/**
 * Live asset handles (AssetManager-Design §4.5, §8.2, §8.3; M6 decision 2): an HAsset names one slot of the runtime slot
 * table by index and generation, so a handle to a freed and reused slot no longer resolves. Never persisted: files, saves
 * and network messages hold SAssetId64.
 *
 * Module ABI v9 (pinned by Core-Test/Engine/GameModuleAbiTest.cpp): HAsset and TAssetHandle<T> are 8 bytes, PODs. The slot
 * table's layout is not module ABI: everything that reads a slot goes through the exported functions of
 * Assets/Runtime/SlotApi.h.
 */
namespace frt::assets
{
template <typename T>
class TAssetPtr;


/**
 * One slot: its index in the slot table and the generation it had when the handle was made. Generation 0 is never a live
 * slot's (the slot table starts every slot at 1 and skips 0 when it wraps), so a zero-initialized handle is invalid. In a
 * cooked catalog a slot's index equals its record index (§8.2).
 */
struct HAsset
{
	uint32 Index = 0u;
	uint32 Generation = 0u;

	[[nodiscard]] constexpr bool IsValid () const noexcept { return Generation != 0u; }

	constexpr auto operator<=> (const HAsset&) const noexcept = default;
};


static_assert(sizeof(HAsset) == 8u);


/**
 * A weak, typed handle (§8.3): a POD HAsset that holds nothing. Resolve (main thread, decision 21) checks the generation
 * and the slot's type (decision 51) and returns a strong TAssetPtr<T>, empty when the slot was freed; its definition is in
 * Assets/Runtime/AssetPtr.h, which a caller of Resolve includes.
 */
template <typename T>
struct TAssetHandle
{
	HAsset Handle;

	[[nodiscard]] constexpr bool IsNull () const noexcept { return !Handle.IsValid(); }
	[[nodiscard]] TAssetPtr<T> Resolve () const;

	constexpr bool operator== (const TAssetHandle&) const noexcept = default;
};
}
