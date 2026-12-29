#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/BuildScheduler.h"
#include "Assets/BuildState.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Runtime/BuildProvider.h"
#include "Assets/Targets.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Diagnostics/Diagnostics.h"
#include "Functional/FunctionRef.h"
#include "Functional/UniqueFunction.h"


namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::assets
{
struct SToolSettings;   // Assets/Tools/ExternalTools.h
}


/**
 * The build service (AssetManager-Design §7.2-§7.4, §7.9, §7.13, §9.3; M6 decisions 3, 36, 46, 48, 54, 55; piece C6): the
 * dev hosts' IBuildProvider. It turns a registry record into its builders' outputs in the DDC and publishes where those
 * values lie into the stage's CDdcChunkSource, so the streamable manager loads them as chunks.
 *
 * One factory, CreateBuildService, for every host - CAssetStage::StartUp (K6) and AssetTool's
 * CCommandletContext::GetBuildService (the build and cook verbs) - so every host keys steps alike (V25).
 *
 * A step (one per (sub)asset, builder and value of its declared target facet; SBuildStepId) is found by asking the
 * record's importer for its builds (GetImporterBuilds) and the builder registry for the builder. Its StaticKey's KeyBlob
 * holds Builder, Version and BuildSystem (Core builders through their BuilderVersions.inl row and the source guard; a
 * module's builder its own version and, as a Discriminators field, its module's CodeStamp for the running configuration,
 * decision 55), the declared facet's part of the target only (§7.13), the builder's WriteKeySettings, the source's
 * content hash and size, the sub-asset label, and for documents (data assets and tables) the record's id64 - an import of
 * the asset itself is cooked as one - and the cook SchemaHash, DefaultsHash and LayoutHash of the record's type (and a
 * table's row type), with the former names and RuntimeIndex fields a build reads it by and those hashes leave out. Where the
 * file's meta holds a `RebuildNonce`, every step of the file has it among its Discriminators, so a new nonce builds them once
 * more, and without one the output of before is found again; a key of a file without one says nothing of nonces.
 *
 * Ensure, on the main thread:
 *   1. a BuildState entry whose StaticKey still matches - recomputed from the registry's file hash, or from the entry's
 *      source stamp when the registry's stat of the file is the one the entry was hashed at - and whose recorded inputs
 *      are verifiable without I/O publishes the recorded locations at once: no I/O, no record parse (GetCounters'
 *      StateHits; the DDC's own counters stay still);
 *   2. otherwise a scheduler step on a worker reads and hashes the source, compares BuildState again, then asks the
 *      DDC (Get: manifest, then record metadata; each value located with LocateValue) and on a miss runs the builder
 *      through an IBuildContext that records its inputs (journal B before, E after, owner only), Puts values, record
 *      and manifest, and locates what it wrote. The main thread commits in Tick: the BuildState entry with its locations
 *      (owner only; read-only runs keep it in memory), the publication, the diagnostics.
 * A GetUpstream that answers NotReady makes the builder return NeedInputs; the scheduler builds the upstream's step (key
 * "A:<id64>") and restarts, MaxBuildStepRestarts times at most, then reports a cycle. An upstream whose stored output a
 * step cannot read (its record gone or damaged behind a current BuildState entry, M8 decision 2) gets decision 36's
 * rebuild, as a failed read does, and every request that failed because of it - its own step's read, or that of a step its
 * step needs, at any depth and whenever it was made - runs once more, three times in a row at most, still with its own repair
 * when its step was decision 36's rebuild (it built nothing). So does a determinism check (its upstreams are read as a stored
 * step's are: a check from an empty DDC over a kept BuildState repairs what it reads and runs again). A step that fails for
 * its own reason runs once. A rebuild whose request ends Failed because of a step it needs is still to be made: the asset's
 * next plan makes it.
 *
 * Translate steps (M9a decision 12; §7.1, §7.2, §7.6). A record whose importer's Core row (or, in tests, the seam
 * SetTranslateRowForTest) names a TranslateBuilder has one more step: the importer's Translate, scheduler key
 * "I:<record id64>", BuildState step { record GUID, TranslateBuilder }, DDC bucket Intermediate. Its KeyBlob holds the
 * TranslateBuilder's BuilderVersions.inl row (else the seam's version; a name neither has is BUILD003,
 * FindTranslateKeyVersion), the source, and the resolved settings record of the importer's settings type (baseline-omitted,
 * enums by name: one generic writer); its context is the builders' (ReadSource, ReadInputFile and ResolvePath recorded). The
 * record's steps read its values through IBuildContext::GetIntermediate, recorded as an Upstream input
 * "I:<record id64>/<value>" by content, so the importer translates once per source change for all of them; and they key
 * without the source (§7.4: "absent for steps fed only by upstream outputs"), so a source edit that leaves the intermediate's
 * bytes as they were rebuilds none of them (early cutoff); one that reads the source anyway records it as a File input.
 * GetSubAssetRemap answers from the record's Declared edge at FieldPath "SubAssets.Remap.<label>" (M9a decision 16; Hard as
 * well only where the Remap replaces the record's own use of a material it imports, AssetImporter.cpp's
 * ApplySubAssetOverrides: a Remap of the mesh or of a material Assimp does not import is found all the same) and records a
 * "Remap" input: the label, and the target's id and asset type (the registry's, never a build of the target) or none.
 * GetSubAssetRenames answers from the record's meta as Analyze reads it (one that cannot be read just now: as the registry
 * read it) and records a "MetaSection" input: the entries of `SubAssets.Renamed` alone, so no other edit of the meta
 * rebuilds the step. GetSubAssetId answers from the registry - the id of the record's sub-asset of that label, the older
 * label's when it was renamed - and records a "SubAsset" input: the label, and that id. GetUpstream of an id that no record
 * has goes where the registry's alias index leads (a renamed sub-asset's label of now, a GUID another asset absorbed), as a
 * load does, and records an "Asset" input: that id, and the asset that answered to it or none. A Translate step of a text
 * source with CRLF line endings (VCS001: `DataTable.Csv`'s) builds in memory and hands its values on in its summary, and the
 * steps it feeds build in memory from them, so such a file still loads.
 *
 * External tools (M9c decisions 16-18, 22-24, 29; §7.12). A Translate step whose importer names an external tool
 * (GetExternalTool: Model.Blender's Blender) runs it through IBuildContext::RunTool, on its worker: the request goes to
 * CExternalTools (Assets/Tools/ExternalTools.h; the tools are process-wide, so SBuildServiceDesc names none), every path the
 * tool reports is mapped to a mount path once (its listed spelling, then CMountTable::ToMountPath; one in no mount is IMP012
 * and fails the step), a pass-through image's source is left to the Translate's resolver (a Build:Path input) and every other
 * reported input is read through ReadInputFile (a Build:File input with its stamp; a missing one an absent input), and the
 * result is re-checked: the source, the inputs (against the tool's own stats and the stats taken before sending) and the
 * identity of the process that answered against the one the key holds - a result that fails it is discarded and the step
 * planned again on its worker, and a second consecutive discard fails it ("the source kept changing while the tool ran").
 * - The step's KeyBlob holds a "Tool" record { Name, Version, Host, ScriptHash, BridgeVersion } (MakeKeyBlob): the main
 *   thread keys it with the identity CExternalTools knows, and declines the fast path while none is known; its worker then
 *   asks EnsureIdentity (one start, which the export reuses).
 * - Tool steps are admitted through their tool's admission class, at most its ProcessLimit at once (CBuildScheduler's
 *   Admission), as a builder that is not thread-safe is through the serial class, one at a time.
 * - A tool step the scheduler cancels while its request is in flight (a soft cancel) goes on to its end and commits its
 *   success; Quiesce aborts a request still in flight after its window (CExternalTools::AbortRunning), and that run commits
 *   nothing. A module barrier holds the tool requests from its Gate until it ends (the scheduler's barrier hook): a request
 *   already in flight is aborted then, and none is made meanwhile, so the barrier's drain never waits for an export. Either
 *   hard cancel aborts again until no request is counted in flight, so one that reaches the bridge after an abort - a worker
 *   stalled between RunTool's look at the gate and the bridge - is caught by the next.
 * - A request that ended two processes (a crash, retried once, decision 18) fails the step and enters it in the Crashed map for
 *   the session, its refusal naming the tool's last lines, until a Retry or a key change; BuildState does not record it, so the
 *   next start tries once more.
 * - Determinism (decision 24): a tool step's check asks for the tool's warm-up for its first build (SToolRequest::
 *   bWarmUpIfFresh: a process that has served nothing exports the source once first, in the process that answers) and runs
 *   its second in a fresh process; a change of the inputs or of the identity between the builds checks again
 *   once, then fails without BUILD002; only a difference with equal stamps and identities is BUILD002 and appends the tool's
 *   "<Name> <Version>" to ToolVerdicts.txt (CDerivedDataCache::AppendToolVerdict), as a -Ddc:Verify difference does; a tool
 *   that is not deterministic, or whose identity is listed there, writes local-only records (bDeterministic false).
 * - The label index (decision 29): each successful commit of a tool step writes the record Model.Blender's Analyze looks up
 *   (ToolLabelIndex.h: the step's Labels value and its Build:File stamps, keyed by the source's mount path and stat), before
 *   the translate-ready hook hears of it.
 * - A LabelsPending record without labels (decision 30) plans nothing yet: Ensure answers Building and asks for its Translate
 *   step at the request's priority (EnsureTranslate), and answers Failed with that step's failure once it failed - or, once
 *   that step succeeded for the file's stat and settings as the registry holds them and for its inputs as they are on disk,
 *   and nothing will analyze the record again (the hook was told, the registry is idle, and the record changed since or no
 *   hook is installed), with "its export succeeded but its labels were not found by its re-analysis" (the cross-piece
 *   review's N1: a label miss that persists). A LabelsPending record that kept the labels of an earlier export plans from
 *   them meanwhile, and fails so too once such a miss persists. A Retry of the record exports it once more.
 *
 * The Upstream rule (M9a decision 12). The main thread judges an Upstream input - GetUpstream's or GetIntermediate's -
 * current when the upstream step's own BuildState entry is current by the fast path's rule (recursively, memoised until the
 * next Tick or commit, a cycle never current) and records the input's hash for the named value; a step published so counts
 * as a state hit with every upstream step it rests on, each once per Pump (StateHits). So a warm `base:` chain or model runs
 * nothing. A step built only as another's
 * upstream (a Translate step, a `base:`) commits its BuildState entry as a requested step does (an owner's only), though it
 * counts in no step counter (Translated counts Translate runs). A File input whose hash the registry does not hold (a
 * glTF's .bin: the registry hashes no file without a record) is current on the main thread while the registry's stat of it is
 * the one the entry recorded it at (SBuildStateEntry::FileStamps), as the source is by its stamp.
 *
 * Failures (decision 54). A failed step writes nothing to the DDC; its BuildState entry records the StaticKey it failed
 * under, the inputs its builder read (an upstream no record has as an "Asset" input that holds while nothing answers) and
 * the last good Key and locations, which stay published (Ensure: Ready, GetFailure: why); with no last good output Ensure
 * answers Failed. Only a builder's failure is recorded: a step that failed because its input failed or in a cycle, a DDC
 * write or read-back failure and an in-memory step's failure are tried again at the next Ensure that plans anew. A step
 * whose B line has no E (its process crashed) is refused until Retry or until its StaticKey changes: Ensure answers Failed
 * and publishes no earlier output. Neither builds again on an unchanged key (and, for a failure, unchanged recorded
 * inputs) until Retry.
 *
 * Transient builds (decisions 25, 46): RunTransient, a builder declaring ECachePolicy::Transient, a source flagged VCS001,
 * and the rebuild after a read failure whose record could not be deleted build in memory: outputs in CAssetHeap blocks
 * published through CDdcChunkSource::PublishTransient, never written to the DDC or BuildState. An unsaved document's
 * build (RunTransient) stays in service until the registry sees its file change (a save, a revert on disk): Ensure answers
 * Ready without publishing the stored output over it, a stored step that was running when it published leaves it, and
 * the first stored (or in-memory) output after the file changed replaces it. One a module reload left undecodable (decision
 * 24: a type gone or its cook SchemaHash changed, or a table's row LayoutHash; a data asset's layout or a DefaultsHash
 * alone does not) is not served: Ensure answers Building while a transient build of it runs or waits (the dirty-documents hook's,
 * decision 25), else the stored output replaces it. A failed unsaved build says why: its own lines, the scheduler's (an
 * input that failed) and each failed input's own failure, every line logged as its warning; GetFailure answers them for an
 * id no Ensure has asked for, until a later build of the edit publishes. It is built again once the registry, a builder, a
 * tool or another asset's build changed, which may mend it; and when its file changes, the file's own build is asked for.
 * DrainChanged (BuildProvider.h) lists only what changed without a catalog change: an unsaved build published, an unsaved
 * build dropped for the output of its changed file or schema, and (decision 55) every Ready or failed asset whose step's
 * module builder is registered again under another CodeStamp or version since - its module was rebuilt and reloaded - which
 * the next Ensure plans anew; and, after a Retry of a step fed by its record's Translate step (M9a decision 12), every
 * other failed step of that record (it may have failed on the Translate step the Retry builds again), which the next Ensure
 * plans anew too - not retried itself: a failure of its own that is still current answers it again (one still building
 * when the Retry comes is not listed: it is not settled on a failure of a Translate run planned before the Retry, and the
 * load that waits on it plans anew); and in dev builds the assets that a Rebuild gave other bytes or whose failure it ended,
 * and those whose failure ReconfigureTool asks about again; and those that failed at a place which their file has left
 * since (a move alone is no change that the catalog lists). A stored output replacing another (a source, settings or
 * input change, which the manager hears from the catalog and loads itself) and the in-memory output of a VCS001 source or
 * Transient builder (the answer to the manager's own load) are not listed.
 * Every builder run is journaled (an in-memory build, a -Ddc:Verify rebuild and a determinism check's two builds too),
 * except an unsaved document's, whose key no later start builds again.
 *
 * Determinism (decision 48): -Ddc:Verify=<percent> (SBuildServiceDesc::VerifyPercent) rebuilds that share of DDC hits,
 * chosen by Key, and compares each value byte for byte (a current BuildState entry it selects counts as a hit: it skips
 * Ensure's main-thread publication and is verified on a worker); `assets build --determinism-check`
 * (EBuildCheck::Determinism) builds a step twice with the DDC bypassed; a step fed by its record's Translate step (M9a
 * decision 12) needs that step's own check too, whose importer translates twice, once per record and service, and whose
 * BUILD002 fails the checks of every step that needs it. A difference is BUILD002: logged as an error line naming the step,
 * counted, and for a check the step's result.
 *
 * What an editor asks for (dev builds; BuildServiceEditor.cpp).
 * - Rebuild builds an asset once more over the inputs of now, its record's Translate step first where it has one, and
 *   compares every value with the stored one as -Ddc:Verify does. The same bytes: nothing is written, and the entry stays.
 *   Other bytes: BUILD002, and they take the stored ones' place, for every asset that read them. A rebuild that fails leaves
 *   the stored output and its entry as they were; one that builds ends a recorded failure. A crashed step stays refused: its
 *   Retry is what allows it again.
 * - GetBuildProblems lists what fails now: the builders' failures that BuildState holds, the crashed steps, the failures that
 *   nothing records (an input that failed, a tool that is not there, a DDC write; of this run only), and the unsaved edits'.
 *   A problem stands at the asset that it is about: one that fails on an input says which, and the input says why.
 *   It runs on what the main thread knows, without a build and without I/O. A failure goes when the source, an input or an
 *   output it was built from changes, not only when the asset is built again. What the main thread cannot tell counts as
 *   unchanged; whether other settings have mended a failure only a build can tell, so listing one after its settings changed
 *   asks for that build, once and behind all others. An asset whose importer is not available has the registry's IMP010 and
 *   no second line here.
 * - ReconfigureTool gives the external tools new settings while builds wait for one of them.
 *
 * Quiesce (decision 6): gates new steps (an Ensure that needs one answers Failed, RunTransient starts none), cancels the
 * requests whose step no worker has started, whether it is queued, waits for inputs or waits in the pool, lets the requested
 * steps on workers finish and commits them (for up to 60 s, then it cancels them too, and aborts an external tool's request
 * still in flight, which commits nothing: M9c decision 18), waits until no worker holds a step any more, so every journaled
 * step has its E line, then compacts and closes BuildState.log and BuildJournal.log; after it nothing is appended. A step on a
 * worker that only a cancelled request needs is cancelled with it: its result is dropped, and it runs again at the next start
 * (a tool's step, which goes on to its end, commits).
 *
 * Threads: every member function on the pool's owner thread (the main thread), which is also where the scheduler commits.
 * The registry, the DDC, the chunk source, the dispatcher and the pool outlive the service. Not a module-release listener
 * of its own: its scheduler is one, which cancels every step at a barrier's Gate (a game builder's code included), and
 * a module's builders key by its CodeStamp, so a reload of a rebuilt module rebuilds their outputs (DrainChanged names them
 * to the manager, which reloads the resident ones). The destructor cancels everything and waits, with
 * no deadline, until no worker holds a step of the service (a cancelled builder returns at its next IsCancelled).
 */
namespace frt::assets
{
class CAssetHeap;
class CAssetRegistry;
class CDdcChunkSource;
class CIoDispatcher;
struct SBuilderKeyVersion;


struct SBuildServiceDesc
{
	CDerivedDataCache* Ddc = nullptr;           // open; required
	const CAssetRegistry* Registry = nullptr;   // the records, files, mounts and rules; required
	jobs::CWorkerPool* Pool = nullptr;          // required; its owner thread is the service's
	CDdcChunkSource* ChunkSource = nullptr;     // where the locations of Ready assets are published; null: none (a tool)
	CIoDispatcher* Dispatcher = nullptr;        // closes a failed read's files (decision 36); null in tools
	CAssetHeap* Heap = nullptr;                 // transient outputs and scratch; null: CAssetHeap::Get()
	// The owner root whose Local/Assets/BuildState.log and BuildJournal.log hold the steps (the project's, or the engine's
	// for an engine-owner run); empty: nothing is read or written, every entry lives in memory.
	std::filesystem::path StateRoot;
	// The process holds StateRoot's Owner.lock: only then are the logs appended (decision 36). Otherwise the logs are read
	// once and every addition stays in memory (read-only, guest and scripted runs).
	bool bWriter = false;
	ETarget Target = GetCurrentTarget();
	float VerifyPercent = 0.0f;   // -Ddc:Verify=<percent>
	uint32 MaxInFlight = 0u;      // steps on workers at once; 0: the pool's thread count
	std::optional<jobs::ECommitOrder> CommitOrder;
};


// Whether a step builds normally or checks itself (`assets build --determinism-check`).
enum class EBuildCheck : uint8
{
	None,
	Determinism,   // built twice with the DDC bypassed and compared; writes nothing
};


struct SBuildServiceCounters
{
	uint64 Steps = 0u;             // scheduler steps run to their end (restarts not counted)
	uint64 Builds = 0u;            // builder runs (a determinism check counts two)
	uint64 StateHits = 0u;         // current BuildState entries published without a step (Ensure on the main thread)
	uint64 WorkerStateHits = 0u;   // ... found current by a step (the source had to be hashed first)
	uint64 DdcHits = 0u;
	uint64 Restarts = 0u;   // steps that returned NeedInputs
	uint64 Misses = 0u;     // ReportReadFailure calls and upstream repairs (decision 36; M8 decision 2)
	uint64 TransientBuilds = 0u;
	uint64 Failed = 0u;   // steps that failed (a crashed step's refusal included)
	uint64 CrashedRefusals = 0u;
	uint64 VerifyChecks = 0u;       // DDC hits rebuilt by -Ddc:Verify, and the steps of a Rebuild that compared
	uint64 VerifyMismatches = 0u;   // ... that differed (BUILD002)
	uint64 DeterminismChecks = 0u;
	uint64 DeterminismMismatches = 0u;   // BUILD002
	uint64 StateAppends = 0u;            // BuildState.log records written
	uint64 JournalAppends = 0u;          // BuildJournal.log lines written
	uint64 Publications = 0u;            // CDdcChunkSource::Publish and PublishTransient calls
	// M9a (decision 12): importer Translate runs (a -Ddc:Verify rebuild of one and a determinism check's two included), not in
	// Builds. A Translate step the main thread finds current runs none and counts in StateHits - as every upstream step does
	// that a step published from the main thread rests on, once per Pump; one its own step finds current on a worker runs none
	// and, like any step built only as another's upstream, counts in no step counter (Steps, Builds and the worker's hits
	// count requested steps). A Translate step's determinism check counts in DeterminismChecks (and DeterminismMismatches).
	uint64 Translated = 0u;
};


// A failed or crashed step, as `assets status` lists it (decision 54).
struct SBuildStepProblem
{
	SBuildStepId Step;
	EBuildStatus Status = EBuildStatus::Failed;   // Failed or Crashed
	std::vector<FString> Diagnostics;
};


#if FRT_WITH_DEV_TOOLS
// What a Rebuild found (CBuildService::GetRebuildResult). Neither identical nor a problem: there was nothing to compare
// with - the asset had failed before, or its inputs changed since it was built - and the new output is stored.
struct RebuildResult_D
{
	bool bDone = false;        // false: it runs still, or the ticket is not known
	bool bUnknown = false;     // no Rebuild has the ticket, or its result is forgotten: it will never be done
	bool bIdentical = false;   // the new bytes are the stored ones, of every step it built
	// In the builders, without the waits. The importer's Translate is included, once for all the Rebuilds that shared it.
	uint32 Milliseconds = 0u;
	std::vector<SDiagnostic> Problems;   // BUILD002 for bytes that differ, or what made the build fail; the errors first
};


// Where the build of an unsaved document stands.
enum class TransientState_E : uint8
{
	None,       // none was asked for, or the document's file changed since
	Building,   // runs or waits
	Published,
	Failed
};


struct TransientStatus_D
{
	TransientState_E State = TransientState_E::None;
	uint64 Revision = 0u;                // the newest one given to RunTransient, which State is about
	std::vector<SDiagnostic> Problems;   // Failed: why, the errors first; what an input of it says has that input as subject
};
#endif


class FRT_CORE_API CBuildService final : public IBuildProvider
{
public:
	virtual ~CBuildService () override;
	CBuildService (const CBuildService&) = delete;
	CBuildService& operator= (const CBuildService&) = delete;

	// ---- IBuildProvider (BuildProvider.h) ----
	[[nodiscard]] virtual EEnsureResult Ensure (SAssetId64 Id, ELoadPriority Priority) override;
	virtual void Escalate (SAssetId64 Id, ELoadPriority Priority) override;
	virtual void Retry (SAssetId64 Id) override;
	virtual void Tick (EPumpScope Scope) override;
	virtual void RunTransient (
		SAssetId64 Id,
		std::shared_ptr<const DocumentSnapshot_D> Document,
		uint64 Revision) override;
	[[nodiscard]] virtual EEnsureResult ReportReadFailure (SAssetId64 Id) override;
	virtual bool GetFailure (SAssetId64 Id, FString& Out) const override;
	[[nodiscard]] virtual double GetNextDeadline () const override;
	[[nodiscard]] virtual bool IsIdle () const override;
	virtual void DrainChanged (TFunctionRef<void(SAssetId64 Id)> Visit) override;

	// ---- Tools and tests: build priorities directly (no load priority to convert) ----
	[[nodiscard]] EEnsureResult Ensure (SAssetId64 Id, EBuildPriority Priority, EBuildCheck Check = EBuildCheck::None);
	void Escalate (SAssetId64 Id, EBuildPriority Priority);
	// The scheduler's PumpUntil (it pumps the pool's completions and ticks) until Done() holds (true), TimeoutSeconds runs
	// out (negative: none), or no request is open any more and no cancelled run still drains (false). The tools' wait; a
	// host's waits are the streamable manager's PumpUntil.
	bool PumpUntil (TFunctionRef<bool()> Done, double TimeoutSeconds = -1.0);
	// Ensure, then PumpUntil the answer is no longer Building: Ready or Failed.
	[[nodiscard]] EEnsureResult EnsureNow (
		SAssetId64 Id,
		EBuildPriority Priority = EBuildPriority::Escalated,
		EBuildCheck Check = EBuildCheck::None,
		double TimeoutSeconds = -1.0);

	// ---- Hosts: a record's Translate step on its own (M9c decisions 29 and 30) ----

	/**
	 * The Translate step of the record Record alone (scheduler key "I:<record id64>", planned as every need of it is, by the
	 * Translate-only plan), at Priority: Building while it runs (a request still open is escalated), then Ready or Failed as
	 * it ended, until the registry or the builder registry moves on - as of the oldest plan the run rests on (one it joined
	 * may be older than its own) - or a Retry of the record's steps (or of the LabelsPending record itself) asks again.
	 * Nothing else is built. Failed at once for a record whose importer has no Translate step, for an id that is no asset
	 * record, and after Quiesce (which cancels a request still queued); Building while the registry's initial scan does not
	 * know the id yet. Always through a step, never the main thread's fast path: a step that finds its entry current on its
	 * worker still commits it, so the commit's work (the translate-ready hook, the label index's write) happens. The hosts'
	 * pending-label resolver (CPendingLabels) and MakePlan's escalation of a LabelsPending record call it; called while the
	 * scheduler resolves a step (MakePlan for a need), it calls nothing of the scheduler and answers Building (or what it
	 * settled on), and the request is made at the next commit point outside the resolve. Main thread.
	 */
	[[nodiscard]] EEnsureResult EnsureTranslate (SAssetId64 Record, EBuildPriority Priority);
	/**
	 * Hook runs each time a Translate step whose importer names an ExternalTool (GetExternalTool) commits, with its record
	 * and Ready (it succeeded, a state hit on its worker included) or Failed - never for a cancelled run (but one that ran to
	 * its end and succeeded, which commits: M9c decision 18) or a determinism check - on the main thread, inside whatever pump
	 * committed it (a Tick, a blocking wait, an Ensure), after the commit's
	 * BuildState entry is recorded. It may call the registry and this service (but SetTranslateReadyHook); a commit made while
	 * the scheduler resolves a step runs it at the next commit point outside that. Null removes it. Main thread.
	 */
	void SetTranslateReadyHook (TUniqueFunction<void(SAssetId64 Record, EEnsureResult Result)> Hook);
	/**
	 * What the pending-label resolver (CPendingLabels) tells and asks of the record a persistent label miss is judged by (the
	 * cross-piece review's N1; the XF3 review's label lens 1). IsLabelExportStale: whether the last Translate commit of the
	 * asset record Record that wrote the label index is no longer the export of the file and its inputs as they are - the
	 * file's stat or the record's AnalyzeStamp moved, an input it read was saved or removed since, or one it found missing
	 * was created - so a re-analysis that missed its labels asks for its export again instead of being a miss that
	 * persists; false when none is recorded (a Retry or ForgetLabelExport dropped it, or no commit wrote the index) or it is
	 * still current. Stats the export's inputs. ForgetLabelExport: the record committed with its labels (no LabelsPending),
	 * so that export is no longer what its plans are judged by: a later pending state at the same stat waits for a later
	 * export. Main thread.
	 */
	[[nodiscard]] bool IsLabelExportStale (SAssetId64 Record) const;
	void ForgetLabelExport (SAssetId64 Record);
	/**
	 * The version of the external tool whose export Record's Translate result was built from, as BuildState last recorded it
	 * (M9c decision 41, [32]): the "Version" field of the "Tool" record (MakeKeyBlob, decision 23) in the KeyBlob of the
	 * record's Translate step { record GUID, TranslateBuilder } - this run's commit, or the log's entry the service read at
	 * its start. nullopt for a record the registry does not hold or a sub-entry, one whose importer names no external tool
	 * or has no Translate step, a step never recorded, or a recorded KeyBlob without a Tool record. The cook's
	 * CookReport.json reads it for each cooked main asset of a tool importer (Cooker.cpp). Main thread.
	 */
	[[nodiscard]] std::optional<FString> GetTranslateToolVersion (SAssetId64 Record) const;

	// ---- Exit (decision 6) ----
	void Quiesce ();
	[[nodiscard]] bool IsQuiesced () const noexcept;

	// ---- State ----
	// The locations published for Id (in chunk order), nullopt when none; a transient output reports none.
	[[nodiscard]] std::optional<std::vector<SDdcValueLocation>> GetLocations (SAssetId64 Id) const;
	// Whether Id builds for the service's target: false for a record whose importer is unavailable or names no build for
	// it (a table's row), and for one whose builder needs an RHI the target lacks (a texture for Win64-Headless, M8
	// decision 22; §11.1's target exclusion, which the cooker applies too), none of which is ever built; true otherwise,
	// a missing builder included (that one fails).
	[[nodiscard]] bool HasBuild (SAssetId64 Id);
	// The step Ensure resolved Id to, nullopt before that.
	[[nodiscard]] std::optional<SBuildStepId> FindStep (SAssetId64 Id) const;
	// Failed and crashed steps (assets status' builds section), in step order.
	[[nodiscard]] std::vector<SBuildStepProblem> GetProblems () const;
	[[nodiscard]] SBuildServiceCounters GetCounters () const;
	void ResetCounters ();
	[[nodiscard]] ETarget GetTarget () const noexcept;
	[[nodiscard]] bool IsWriter () const noexcept;
	[[nodiscard]] CDerivedDataCache& GetDdc () const noexcept;

	/**
	 * Core-Test: Hook runs on the worker inside IBuildContext::ReadSource of every step - inside the builder's Build, after
	 * the journal's B line - with the step; null removes it. Owner thread, while no step runs.
	 */
	void SetReadSourceHookForTest (void (*Hook)(const SBuildStepId& Step));
#if FRT_WITH_DEV_TOOLS
	// ---- What the editor asks for (dev only). Owner thread ----

	/**
	 * Builds Id's outputs once more on a worker, after its record's Translate step where it has one, and compares the bytes
	 * with the stored ones as -Ddc:Verify=100 does; other bytes are BUILD002, and they take the stored ones' place. The record's
	 * other sub-assets are not built. While the Translate step of one Rebuild runs or waits, others of the same record share it,
	 * unless what it reads has changed since (or, for a step without a current output, anything in the registry); one that is
	 * asked for later runs it anew. The ticket, whose result says why when nothing can be built; 0: the registry has no Id,
	 * or the service has quiesced.
	 */
	uint64 Rebuild (SAssetId64 Id);
	// A result stays until it was read here once it was done, then as one of the newest 64. Of those that nobody reads the
	// newest 1024 stay.
	[[nodiscard]] RebuildResult_D GetRebuildResult (uint64 Ticket) const;
	// Of the newest revision given to RunTransient, never of the stored output behind it. The problems have the severities
	// their builder gave them (GetBuildProblems: the folder's).
	[[nodiscard]] TransientStatus_D GetTransientStatus (SAssetId64 Id) const;
	/**
	 * What every failed build says, stored and unsaved ones, for as long as it fails (EProblemSource::Build): each with its
	 * asset as the subject and the severity that the folder's `Validation:` gives its code. For a worker to read; null: none. A
	 * new list only when something in it changed, and the same answer at once while nothing it reads has. After a build or a
	 * commit it judges every failed build anew: to be asked a few times a second, not in every frame (BuildProblems_T).
	 */
	[[nodiscard]] std::shared_ptr<const std::vector<SDiagnostic>> GetBuildProblems () const;
	/**
	 * New settings for the external tools while builds may wait for Tool: takes back the requests of it that no worker has
	 * started, gives the settings to CExternalTools::Reconfigure and lets the availability check plan them anew at their next
	 * Ensure. The exports that had failed are asked for again at once. A step that runs goes on with the tool that its key
	 * names, and is asked for again if it fails. A name that no tool has: the settings alone.
	 */
	void ReconfigureTool (FStringView Tool, const SToolSettings& Settings);

	// ---- Core-Test ----

	// Core-Test (dev only, as every M9c test seam): Quiesce's window for the running steps and tool requests to finish,
	// Seconds instead of 60, so a test of its hard cancel (M9c decision 18) does not wait a minute. Owner thread, before
	// Quiesce.
	void SetQuiesceWindowForTest (double Seconds);
	// Core-Test (dev only): how long a hard cancel (Quiesce's, a module barrier's) aborts the tool requests still counted in
	// flight before its error says so - Seconds instead of 5; it goes on aborting until none is either way - so a test of a
	// request that reaches the bridge late does not wait 5 s. Owner thread, while no barrier or Quiesce runs.
	void SetToolAbortWarningForTest (double Seconds);
#endif

	struct SImpl;

private:
	friend FRT_CORE_API std::unique_ptr<CBuildService> CreateBuildService (
		const SBuildServiceDesc& Desc,
		FString* OutError);
	explicit CBuildService (std::unique_ptr<SImpl> InImpl);

	std::unique_ptr<SImpl> Impl;
};


/**
 * The bytes of one stored value (CBuildService::GetLocations, CDerivedDataCache::LocateValue), read from Ddc and checked
 * against their hash: what an editor's worker reads of an output - a base material's Header, a thumbnail's source - without
 * the rest of its record. nullopt when its file is gone, too short or damaged. Reads a file: not on the main thread. Any
 * thread.
 */
[[nodiscard]] FRT_CORE_API std::optional<std::vector<uint8>> ReadStoredValue (
	const CDerivedDataCache& Ddc,
	const SDdcValueLocation& Location);

/**
 * The build service over Desc (see the class comment): its scheduler made, and - when Desc names a StateRoot - BuildState
 * and the crash journal read once (an owner opens both for appending; anyone else reads them without writing). Null, with
 * the reason, when a required member is missing or the DDC is not open. Owner thread.
 */
[[nodiscard]] FRT_CORE_API std::unique_ptr<CBuildService> CreateBuildService (
	const SBuildServiceDesc& Desc,
	FString* OutError = nullptr);

/**
 * The failed and crashed steps of the owner root Root, read from its BuildState.log and BuildJournal.log without opening
 * either for writing: `assets status`' builds section in a process that runs no build service. Empty when neither exists.
 */
[[nodiscard]] FRT_CORE_API std::vector<SBuildStepProblem> ReadBuildStepProblems (const std::filesystem::path& Root);

/**
 * The version a Translate step named TranslateBuilder keys with (M9a decision 12): its Assets/BuilderVersions.inl row's,
 * through the builders' own lookup (GetBuilderKeyVersion: the source guard included); else, in dev builds, the test seam's
 * (FindTranslateRowForTest); false for a name neither has, with OutError the BUILD003 error its step fails with. Any thread.
 */
[[nodiscard]] FRT_CORE_API bool FindTranslateKeyVersion (
	FStringView TranslateBuilder,
	SBuilderKeyVersion& Out,
	FString* OutError = nullptr);
}
