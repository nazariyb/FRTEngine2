#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Containers/String.h"
#include "Reflect/TypeDesc.h"


/**
 * The exported slot functions (AssetManager-Design §8.2, §8.3, §8.7; M6 decisions 2, 21, 50, 51): the only way inline code
 * in a game-visible type (TAssetPtr, TAssetHandle, the reference value types, CStreamableHandle's templates) reaches a
 * slot. The out-of-line rule: no inline code touches a slot column, so the slot table's layout is never module ABI and
 * M8-M12 change it without an ABI bump. EAssetState is the exception: its values reach game code (GetState, and
 * SStreamingStats::SlotsPerState, indexed by it), so they are module ABI v9, pinned by
 * Core-Test/Engine/GameModuleAbiTest.cpp - a new state is appended, below AssetStateCapacity, never inserted. B6 defines
 * these in Assets/Runtime/SlotApi.cpp over its slot table (Assets/Runtime/SlotTable.h).
 *
 * Threads (decision 21, §8.8): a count rises from zero only on the main thread; a holder of a reference may copy, drop and
 * read through it on any thread; id lookups and weak-to-strong conversions assert the main thread. After
 * CAssetStage::ShutDown (decision 50) every function is a no-op returning null, false, 0 or an invalid handle, so a
 * TAssetPtr a static destroys late does nothing.
 */
namespace frt::assets
{
/**
 * A slot's load state (§8.5). Reloading is not a state: a Ready slot reloads while its old payload serves (§9.1).
 * Registered: the slot exists (a cooked catalog creates every record's at mount) and nothing loads it. The values are
 * module ABI v9 (see above): append only.
 */
enum class EAssetState : uint8
{
	Registered,
	Queued,        // waiting: admission control, the initial scan (decision 52), a module barrier's gate
	Building,      // dev: the build provider ensures its values (§8.5 step 2)
	Reading,       // its I/O group is in flight
	Decoding,      // on a worker
	WaitingDeps,   // decoded; a hard dependency is not Ready or Failed yet
	Finalizing,    // main thread; EFinalizeResult::Continue keeps it here across pumps
	Ready,
	Cached,        // Ready with no public refs: the soft cache (§8.7)
	Failed,        // a real error; the Failed placeholder serves (§8.9)
	Unloading,
	Unbound,       // its type's module was unloaded (§6.7): the Unbound sentinel serves
};

inline constexpr uint32 AssetStateCount = 12u;
// How many states SStreamingStats::SlotsPerState holds (module ABI v9): room for states M8-M12 append without a bump.
inline constexpr uint32 AssetStateCapacity = 16u;
static_assert(AssetStateCount <= AssetStateCapacity, "a new state needs room in SStreamingStats (or an ABI bump)");

namespace detail
{
// One more public ref. From one or more: any thread holding one. From zero: the main thread only (asserted).
FRT_CORE_API void AddPublicRef (HAsset Slot) noexcept;
// One public ref less, on any thread holding it. One to zero only enqueues the slot; the next full Pump decides (§8.7).
FRT_CORE_API void ReleasePublicRef (HAsset Slot) noexcept;

/**
 * Decision 51, decided once when a typed handle is made, on the main thread: whether Slot's type is Type or derived from
 * it (and, for a table view, whether the table's row type is RowType). True: one public ref is taken and Slot returned.
 * False: Debug asserts; Development and Release log one LOAD001 line per slot and return an invalid handle, taking
 * nothing. An invalid or stale Slot returns an invalid handle and logs nothing, and so does a slot with no type at all
 * (an unknown id's or path's Failed slot, §8.9: a reference that does not resolve, whose failure logged its own line).
 */
FRT_CORE_API HAsset MakeTypedRef (HAsset Slot, reflect::TypeId Type, reflect::TypeId RowType = reflect::InvalidTypeId) noexcept;
// The same check without a ref (TAssetRef::Get and other raw-pointer paths), with the same assert and LOAD001 line.
FRT_CORE_API bool IsSlotOfType (HAsset Slot, reflect::TypeId Type, reflect::TypeId RowType = reflect::InvalidTypeId) noexcept;

/**
 * The slot's payload, any thread holding a ref: always valid for a valid slot of a bound type - the payload, or the type's
 * Loading or Failed placeholder (§8.9). A slot whose type is unbound (§6.7) holds the Unbound sentinel: Debug asserts,
 * Development and Release return null. Null for an invalid handle. No type argument: MakeTypedRef checked it.
 */
FRT_CORE_API const void* GetPayload (HAsset Slot) noexcept;

FRT_CORE_API bool IsReady (HAsset Slot) noexcept;       // Ready or Cached: the payload is the loaded one
FRT_CORE_API bool HasFailed (HAsset Slot) noexcept;
FRT_CORE_API bool IsBound (HAsset Slot) noexcept;       // its type's code is loaded (not Unbound)
FRT_CORE_API EAssetState GetState (HAsset Slot) noexcept;
// ++ on every publish and reload (§8.2); consumers that cache derived values compare it.
FRT_CORE_API uint32 GetContentVersion (HAsset Slot) noexcept;
// The slot's 64-bit id (Id64 column); invalid for an invalid or stale handle.
FRT_CORE_API SAssetId64 GetSlotId (HAsset Slot) noexcept;

// Main thread: Slot when its generation is still the slot's, else an invalid handle.
FRT_CORE_API HAsset Resolve (HAsset Slot) noexcept;
// Main thread: the slot of Id when it is resident (Ready or Cached), else an invalid handle. An id lookup in the slot
// table's map: no catalog, no I/O, no build, no ref taken. What soft references and TryGet use.
FRT_CORE_API HAsset FindResident (SAssetId64 Id) noexcept;
// Main thread: the slot of Id when its load has an answer - Ready, Cached or Failed (a Failed slot serves its type's
// Failed placeholder, §8.9) - else an invalid handle; otherwise as FindResident. What hard references (TAssetRef::Get,
// TRowRef::Get and GetTable) use: their owner's private ref holds the target through either outcome.
FRT_CORE_API HAsset FindLoaded (SAssetId64 Id) noexcept;

// Main thread: the reflected TypeId of a type name (byte for byte, FormerTypeNames followed; reflect::CTypeRegistry), for
// the inline code of typed handles; InvalidTypeId when unknown.
FRT_CORE_API reflect::TypeId FindRefTypeId (FStringView TypeName) noexcept;
}
}
