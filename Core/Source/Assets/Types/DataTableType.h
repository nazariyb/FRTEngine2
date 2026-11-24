#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Runtime/AssetType.h"


/**
 * frt.DataTable's loader (AssetManager-Design §8.5, §8.9, §8.13, §11.3; M6 decisions 22, 23; piece H6), registered as
 * frt.DataTable's SAssetTypeInfo::Runtime (Assets/CoreAssetTypes.cpp). Its payload is a CDataTable
 * (Assets/Types/DataTable.h) whose rows are one contiguous array in a CAssetHeap block.
 *
 * - Decode (worker) reads the Header chunk the DataTable builder wrote (CookedContainer.h): the container, then the table
 *   payload's header and every section's bounds, against the row type the catalog names (SDecodeInput::RowType): its
 *   name or a FormerTypeName (RowTypeHash), its cook SchemaHash, and, for rows written in their in-memory layout, its
 *   LayoutHash, size and alignment. POD rows whose layout matches are used in place: the rows are a pointer into the
 *   decoded block, no copy. Other rows get one block of RowCount x sizeof(row); a bWorkerConstructible row type without
 *   references is constructed and read into it there. Decode makes the CDataTable itself, in a block of its own that it
 *   hands over as Blocks[0] with SDecodeOutput::WorkerPayload (the output's only block; the table holds the Header chunk
 *   and the rows), every block it allocates tagged as a payload of the slot's asset type and load set.
 * - Finalize (main thread) adopts that CDataTable and, for the remaining rows, constructs and reads them (ReadCooked with
 *   the import table resolved through the context, decision 22), returning Continue when its step is used up: a fixed
 *   TableRowsPerStep rows in deterministic mode (§8.10), else until the context's deadline (at least TableMinRowsPerStep).
 *   A row that does not read fails the table with LOAD004 (an import index outside the table, or bytes the type cannot
 *   take) after destroying the rows built so far.
 * - Unload destroys the constructed rows with the row type's code and frees the blocks: for a published payload, for one
 *   Finalize left between two Continue steps, and for a discarded decode output's WorkerPayload, which the pipeline passes
 *   to Unload before it drops the output's blocks (so rows built on the worker are destroyed with the row type's code).
 * - The Loading and Failed placeholder is an engine-owned empty CDataTable per row type, made on first use (main thread,
 *   decision 23); ReleaseTablePlaceholders frees them.
 */
namespace frt::assets
{
// Rows Finalize constructs per call in deterministic mode, and at least per call otherwise.
inline constexpr uint32 TableRowsPerStep = 64u;
inline constexpr uint32 TableMinRowsPerStep = 16u;

[[nodiscard]] FRT_CORE_API const IAssetType& GetDataTableType () noexcept;

/**
 * Frees the engine-owned empty tables (decision 23's placeholders): those whose row type is no longer bound (bUnboundOnly:
 * §6.7 step 6, after a module's types became stubs and every slot holding one of them was pointed at the Unbound
 * sentinel; the table of no row type, which belongs to no image, is kept), or all of them (the asset stage's ShutDown).
 * Main thread. Returns how many were freed.
 */
FRT_CORE_API uint32 ReleaseTablePlaceholders (bool bUnboundOnly);
// How many empty tables are held (tests).
[[nodiscard]] FRT_CORE_API uint32 GetTablePlaceholderCount () noexcept;
}
