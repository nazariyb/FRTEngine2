#pragma once

#include <memory>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Runtime/Priorities.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"


namespace frt::assets
{
class DocumentSnapshot_D;        // Assets/Editing/DocumentSnapshot.h
enum class EPumpScope : uint8;   // Assets/Runtime/StreamableManager.h
}


/**
 * Build on demand (AssetManager-Design §8.5 step 2, §7.4, §9.3; M6 decisions 25, 36, 52-54): how the streamable manager
 * gets a dev asset's values into the stage's CDdcChunkSource. The dev hosts' implementation is C6's CBuildService
 * (Assets/Pipeline/BuildService.h, CreateBuildService); Release and a cooked-mode stage have none (the manager's
 * provider is null and every chunk is cooked).
 *
 * Main thread only. Ensure never blocks: a current BuildState entry publishes its recorded locations at once (no I/O, no
 * record parse); otherwise the build runs as scheduler steps on workers, committed by Tick on the main thread, and a later
 * Ensure answers Ready. A failed step keeps the last good output in service (decision 54); a crashed one is refused until
 * Retry or a source change.
 */
namespace frt::assets
{
enum class EEnsureResult : uint8
{
	Ready,      // every value of the asset has a published location in the stage's CDdcChunkSource
	Building,   // scheduled or running; Ensure again after a Tick
	Failed,     // the build failed or crashed (GetFailure says why): the slot is Failed with LOAD001
};


class IBuildProvider
{
public:
	virtual ~IBuildProvider () = default;

	[[nodiscard]] virtual EEnsureResult Ensure (SAssetId64 Id, ELoadPriority Priority) = 0;
	// Raises the priority of Id's queued or running build (a wait escalates what it waits for, decision 20).
	virtual void Escalate (SAssetId64 Id, ELoadPriority Priority) = 0;
	// Clears a crashed or failed step so the next Ensure builds it again (decision 54: "Retry build" in the Content Browser
	// and the Asset problems panel, the Loaded assets window's Retry, `assets build --retry`).
	virtual void Retry (SAssetId64 Id) = 0;
	// Commits finished steps, restarts NeedInputs steps and resolves DDC hits for new loads. EPumpScope::Wait commits
	// whole results unbudgeted (a PumpUntil drives it like the frame's tick, decision 52).
	virtual void Tick (EPumpScope Scope) = 0;
	// The transient build of an open document's unsaved state (decision 25): Document is the document as it was at Revision
	// (CDataDocument::TakeSnapshot), never null; outputs stay in CAssetHeap blocks published through
	// CDdcChunkSource::PublishTransient, never written to the DDC or BuildState. At most one build per document in flight
	// plus the latest pending; a result publishes only if its revision is newer than the last published one.
	virtual void RunTransient (SAssetId64 Id, std::shared_ptr<const DocumentSnapshot_D> Document, uint64 Revision) = 0;

	/**
	 * Decision 36's miss path: a DDC read of Id's values failed (a failed I/O group, a short read, a raw-hash mismatch).
	 * The provider closes the files through the dispatcher once their in-flight groups reported, deletes what of the record
	 * is damaged (CDerivedDataCache::DeleteRecordIfDamaged: whole files stay for the loads of the same key, M8 XF5) and
	 * rebuilds: Building (Failed only when the rebuild cannot be scheduled, as Ensure would answer). "Once per load" is the
	 * manager's count, not the provider's: the manager knows the load (its LoadEpoch), calls this only for the first miss
	 * of a load and fails a second miss in the same load itself (LOAD001), so the provider keeps no per-load or per-asset
	 * miss count and every call rebuilds. When DeleteRecordIfDamaged returns false - a damaged value file is held, which a
	 * Put would not replace, or the files are whole but a handle still refuses the loads' reads of one of them, so a Put
	 * would publish the same files and the next read would fail the same way - the rebuild runs Transient.
	 */
	[[nodiscard]] virtual EEnsureResult ReportReadFailure (SAssetId64 Id) = 0;

	// Why Id failed (a build's diagnostics, a crashed step's name), appended to Out; false when it did not fail.
	virtual bool GetFailure (SAssetId64 Id, FString& Out) const = 0;
	// The platform-clock time (seconds) by which Tick must run again (the build scheduler's next deadline), for
	// PumpUntil's wait timeout (decision 53); negative: none. The registry's retry deadline is the catalog's
	// (ICatalog::GetNextDeadline).
	[[nodiscard]] virtual double GetNextDeadline () const = 0;
	// Nothing queued, building or waiting to be committed.
	[[nodiscard]] virtual bool IsIdle () const = 0;

	/**
	 * Visits, once each, every id whose published locations changed since the last call without a catalog change - a
	 * transient build published (RunTransient, decision 25) or a transient dropped for the stored output - or whose
	 * published output a module reload made stale (decision 55: the game builder it was built by is registered again under
	 * another CodeStamp or version), or whose build failed where its file no longer is (a move alone is no change that the
	 * catalog lists), or to which a Rebuild gave other bytes or whose failure it ended, or whose failure is asked about again
	 * (after ReconfigureTool, or after a Retry that builds its record's Translate step again), and forgets them. The manager
	 * drains it in its full Pump after Tick and swaps each resident slot through a
	 * shadow load, as for a catalog change (decision 37); a source edit reaches the manager through ICatalog::DrainChanged
	 * instead. Main thread.
	 */
	virtual void DrainChanged (TFunctionRef<void(SAssetId64 Id)> Visit) = 0;
};
}
