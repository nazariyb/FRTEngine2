#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Runtime/AssetType.h"


/**
 * The loader of data assets (AssetManager-Design §6.2, §6.4, §8.5, §8.9, §11.3; M6 decisions 2, 22, 23): the payload is the
 * plain reflected struct (`const SWeaponData*`), whatever its type. One class, one instance per asset type whose documents
 * the DataAsset builder cooks: frt.DataAsset, for every reflected type of role DataAsset that no asset type names, and Core's
 * document types with an asset type of their own, frt.InputActionMap and frt.InputAction. An instance's GetInfo is the
 * registered entry (Assets/CoreAssetTypes.cpp).
 *
 * - Decode (worker) reads the Header chunk the DataAsset builder wrote (Assets/Types/CookedContainer.h) and checks it
 *   against the registry's type: TypeVersion, TypeId (XXH3 of the type's name or one of its FormerTypeNames), the cook
 *   SchemaHash, no LayoutHash. A bWorkerConstructible type without references is built there, in a CAssetHeap block
 *   that is the output's only block, Blocks[0], with SDecodeOutput::WorkerPayload (its references would need the
 *   catalog's canonical ids, which only Finalize has, decision 22).
 * - Finalize (main thread) adopts that payload, or constructs the instance in the CAssetHeap block Decode allocated for it
 *   (Blocks[1]; Decode tags every payload block with the slot's asset type and load set, which Finalize does not know)
 *   and reads the cooked stream onto it (ReadCooked) with the import table resolved through SFinalizeContext::ResolveId:
 *   canonical ids, a zero
 *   GUID naming the asset itself; an import the catalog does not know keeps its authored id (a soft reference to a
 *   missing asset reads as one that resolves to nothing). A stream that does not read - an import index outside the
 *   table, or bytes the type cannot take - fails the asset with LOAD004.
 * - Unload destroys the instance with the type's code (a module's payloads unload before its image goes, §6.7) and frees
 *   the block. A discarded decode output that holds a worker-built payload (SDecodeOutput::WorkerPayload) is passed to
 *   Unload before its blocks are dropped, so the instance's members are destroyed.
 * - The Loading and Failed placeholder is the type's default instance (GetDefaultInstance, main thread, decision 23).
 * - Pool: the one SetDataTypesPool names (the CpuData pool); reload cost: the bytes the payload holds.
 */
namespace frt::assets
{
[[nodiscard]] FRT_CORE_API const IAssetType& GetDataAssetType () noexcept;
[[nodiscard]] FRT_CORE_API const IAssetType& GetInputActionMapType () noexcept;
[[nodiscard]] FRT_CORE_API const IAssetType& GetInputActionType () noexcept;

/**
 * The residency pool the data-asset, table and raw types name (IAssetType::GetPool): the asset stage's CpuData pool, set
 * once at start-up on the main thread before anything loads, null when none (tests that drive a type directly). Any
 * thread reads it.
 */
FRT_CORE_API void SetDataTypesPool (IResidencyPool* Pool) noexcept;
[[nodiscard]] FRT_CORE_API IResidencyPool* GetDataTypesPool () noexcept;

struct SCookedDataView;


namespace detail
{
/**
 * Finalize's import table (decision 22): each import of View as Context resolves it, in table order, into Out (replaced).
 * A zero GUID is the asset itself (its slot's GUID, else Context.Id for SubId 0); an import the catalog does not know keeps
 * MakeAssetId64 of the authored id. Main thread. Shared by the data-asset and table types.
 */
void ResolveCookedImports (const SFinalizeContext& Context, const SCookedDataView& View, std::vector<SAssetId64>& Out);

// Whether TypeId (a cooked header's) is XXH3 of Info's name or of one of its FormerTypeNames.
[[nodiscard]] bool IsCookedTypeIdOf (const reflect::STypeInfo& Info, uint64 TypeId) noexcept;
}
}
