#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/LifecycleTypes.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Meta/Safety.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Functional/FunctionRef.h"
#include "Platform/FileLock.h"


namespace frt::jobs
{
class CWorkerPool;
}


/**
 * The path from the lifecycle's proposals to the writer (design §4.7, §12.9), named once so that the live editor, the
 * verbs and the problems panel do not each rebuild the fact gathering and the planning:
 *
 *   view + memory -> SLifecycleFacts, one per mount -> one RunLifecycle per mount (fetching what it asks for on a worker,
 *     then again) -> States and Problems as one delta -> each repair planned into an SAssetOp, except that all ReGuid
 *     actions of one result are planned into one SAssetOp (LifecycleTypes.h says why) -> CAssetWriter::Run on a worker, one
 *     op at a time per owner root -> a rescan of the touched folders
 *
 * It runs after a pass has committed, never during one, because it reads the committed view: companions are known only
 * then. A refused repair stays a proposal and is not retried until an event on that path or an explicit fix, so a
 * read-only file cannot spin. Everything else is level-triggered: an echo's scan sees the bytes the registry already
 * holds and proposes nothing.
 *
 * Where each fact comes from (Lifecycle.h's contract, edit [28]): stat, class and content hash from the source's FILES
 * row (a hash the lifecycle asks for is computed on the worker, kept in memory per stat and committed into the row);
 * RecordGuid from the record, unless the row is PendingMeta (a provisional id); bMetaOnDisk and the meta's spelling from
 * the Meta row the scan paired with the source (CRegistryView::FindMetaOfSource: under the portable fold on every mount,
 * a case-sensitive one too), and a second fold-equal meta beside it as an orphan; the GUID of an orphan or broken meta read
 * from its file on the worker (few, and nothing of them is stored); LiveGuids from every meta but one beside a file the
 * rules exclude (not an asset, so no member of a duplicate group); VerifiedCopies from METAS whose hash is the source's
 * MetaHash; tombstones from the view; bWritable from the mounts this process writes and the read-only attribute of the
 * file and its meta; every Ms (LastEventMs, MetaGoneMs, FirstSeenMs) from the time of the first Tick after the pass that
 * touched the path (never persisted: a restart counts from then, and an untracked time means the delay is over; of the
 * initial scan only the paths whose time decides something are kept);
 * bLfsPointer from the first bytes of a file under 1024 bytes, read only when it is hashed; Committed from the provider,
 * asked only when a run sets bNeedCommitted. Besides the lifecycle's own problems a run reports VCS001 for a meta whose
 * bytes hold CRLF, VCS002 for a repair the VCS refused and VCS003 for a meta created here that StatusOf calls untracked
 * beside a tracked source (without a status table, SetStatusTable), all under EProblemSource::Lifecycle with the rule files'
 * Validation: overrides applied.
 */
namespace frt::assets
{
class CFileWatcherService;
class CMountTable;
class CRegistryView;
class CRulesEngine;
struct SRegistryDelta;


/**
 * SAssetRegistryDesc::Lifecycle: null means no lifecycle at all (metas are read when present, a metaless file keeps its
 * provisional id, no META problems, nothing written). bRepairs false reports only (--ci, guests, read-only hosts); true
 * applies repairs on the owner.
 *
 * A mount with no provider here, or a null one, is None, with no process spawned, but only once the mount's provider is
 * settled: a duplicate resolved before detection would go by smallest path instead of committed facts and re-GUID the wrong
 * file. A tool host passes complete pointers. A live host detects on a worker (CVcsProviderSet::DetectAsync), so it sets
 * bProvidersPending and calls CAssetRepairs::SetProvider for each mount it did not list, null for None; every run holds
 * (bVcsHold) until the last call.
 *
 * bLive: the registry ticks the repairs from its Pump with the wall clock (GetLifecycleNowMs), as the editor does. Off
 * (tool hosts, and tests that pass their own clock to Tick or Settle), only RunNow, WaitForOps and explicit ticks act.
 */
struct SLifecycleDesc
{
	std::vector<std::pair<MountId, IVcsProvider*>> Providers;
	SAssetEditorSettings Settings;
	FString ProjectSalt;   // SProjectDescriptor::GetAssetSalt(), for GetMountAssetSalt; unused by an Engine-owner run
	// A guest's (EOwnerRole::Guest, bRepairs false): the process that owns its mounts (SOwnership::Owner). A META001 there
	// names it, since that process creates the meta (§5.9). Empty otherwise.
	FString Owner;
	// Why this process writes nothing at all, for whoever sits in front of it: "another editor has the project open (Editor,
	// process 1234). Restart this one when it is closed". And what else keeps it from /Engine. Empty: nothing, or nobody says.
	FString WhyReadOnly;
	FString WhyEngineReadOnly;
	bool bRepairs = false;
	bool bProvidersPending = false;
	bool bLive = false;
};


/**
 * What RunNow may apply. RunLifecycle proposes everything it sees, so each verb names its own Kinds, and an action of
 * another kind is reported as a repair this run cannot make (its problem, with the action as its fix-it): `migrate metas`
 * and `new-meta` take CreateMeta alone; `fix` and `validate --fix` take CreateMeta, RestoreMeta, FixMetaCase and ReGuid,
 * never MoveMeta (a relink) or KeepAliasB. With AutoResolveDuplicates off RunLifecycle makes a duplicate a fix-it rather
 * than a repair, so that ReGuid never reaches `fix`.
 */
struct SRepairOptions
{
	std::vector<FString> Paths;            // mount paths; empty: every mount the run owns
	std::vector<ELifecycleAction> Kinds;   // empty: every kind RunLifecycle proposes
	bool bCommand = true;
	bool bDryRun = false;
	// `validate --quick`: no content is hashed for this run, so no new file is paired or created by content; what is an
	// error in every outcome is still reported (Lifecycle.h).
	bool bNoHashing = false;
};


struct SRepairReport
{
	std::vector<SLifecycleAction> Planned;
	uint32 Applied = 0u;
	uint32 Refused = 0u;
	// Of Planned, the actions whose op ran, and those whose op was refused or failed (ERepairOutcome::Refused): each as its op
	// carried it. An action in neither is NotRun (GetRepairOutcome).
	std::vector<SLifecycleAction> AppliedActions;
	std::vector<SLifecycleAction> RefusedActions;
	std::vector<SLifecycleAction> VcsRefusedActions;   // of RefusedActions, RunNow's: the VCS refused the op (VCS002)
	std::vector<SLifecycleAction> HalfwayActions;      // of RefusedActions, RunNow's: the next op finishes its op
	std::vector<SDiagnostic> Problems;
};


// What became of one of a report's Planned actions, so that a verb prints a repair only as what it was.
enum class ERepairOutcome : uint8
{
	// Neither of the two: a dry run, a held run, a reader's, an op planned for a writer since rebuilt, and a stale op.
	NotRun,
	Applied,   // its op ran
	Refused,   // its op was refused (VCS002) or failed, perhaps with a part written: it stays a proposal
};

// Action's outcome in Report, by kind, path and destination.
[[nodiscard]] FRT_CORE_API ERepairOutcome GetRepairOutcome (
	const SRepairReport& Report,
	const SLifecycleAction& Action);

// Why RunNow's Report has Action as Refused, in a few words: "VCS002", or what became of its op. What stopped the op is among
// the Problems.
[[nodiscard]] FRT_CORE_API FStringView DescribeRefusal (const SRepairReport& Report, const SLifecycleAction& Action);


// What the runtime holds now (Core-Test; the Stats panel may show it).
struct SAssetRepairsStats
{
	uint64 Runs = 0u;            // lifecycle runs whose result was committed
	uint32 TrackedEvents = 0u;   // paths whose event time is kept (the delays' clocks)
	// Moves whenever what GetFixIts or GetProvider answer may have changed, which the registry's revision does not show: a
	// run's fix-its replaced, an op's outcome, a fix asked for, a provider settled. The problems panel lists again then.
	uint64 Changes = 0u;
	uint64 ActionsRead = 0u;   // by GetFixIts, those included that it read to find the others by their asset
};


// ---------------- The queue of operations ----------------

// What became of an operation that was queued (CAssetRepairs::SubmitOp).
enum class AssetOpState_E : uint8
{
	Applied,   // done; Report.Results say of each step whether it ran
	// Its plan or its start was refused, or its run failed before it changed a file, and Problems say why. A part may be
	// written all the same: by an earlier run (Inverses), or by an undo that had stopped halfway, was asked for again and
	// stopped again: that one is still in the journal, and Inverses are empty.
	Refused,
	NotApplied,   // a file was not as planned, each time that it was planned: some of it is written where Inverses say so
	Unfinished,   // it stopped halfway and is left in the journal. Its end is told once more, when somebody finishes it
	Abandoned     // it was ended where it stood (SubmitAbandon)
};


struct AssetOpOutcome_D
{
	uint64 Ticket = 0u;
	AssetOpState_E State = AssetOpState_E::Refused;
	// The op as it ran last, and what its writer said. Empty where it was never made.
	SAssetOp Op;
	SAssetWriteReport Report;
	// Beside Applied: files that are written and not added to the VCS (VCS003), and, where the op was finished after it had
	// stopped, each file that it left as somebody had made it since.
	std::vector<SDiagnostic> Problems;
	/**
	 * What takes back all that was written, in the order to run it. Not empty also where an op that is NotApplied or Refused
	 * had written a part: a file that changed while an op ran is left as it is, and the op is planned again for the rest, or
	 * ends there (AssetOpRequest_D::OnPart).
	 */
	std::vector<SAssetOp> Inverses;
	FString WhyNoInverse;   // something was written that nothing takes back
	bool bIsOver = false;   // Refused, and so it will be each time: another file has the identity that it would bring back
	// Refused, and for nothing else than that the VCS of this mount is changing the files now (GetRewriteRefusal).
	MountId HeldMount = InvalidMountId;
	uint32 Replans = 0u;   // how often it was planned again, a finished op of somebody else's before it not counted
};


/**
 * An op for the queue. Make plans it on the worker, over the writer and the committed view; it lists, stats and hashes files
 * there, and is called again when the plan went stale. Or Op is the op itself: an undo or a redo (MakeInverseOp), which is
 * never planned again, and is refused when it would bring back a meta whose GUID another file has by now. Either is refused
 * when a Move or a Trash of it does not say what its file holds (HashStepFiles): it would take along what somebody saved since.
 *
 * OnStart and OnDone run on the owner thread, inside the registry's pump or WaitForOps, and may submit; they may not wait.
 */
struct AssetOpRequest_D
{
	MountId Mount = InvalidMountId;   // any mount of the owner root that the op writes
	// False: OutProblems say why, and nothing runs. An op without a step is Applied with nothing done.
	std::function<bool(
		const CAssetWriter& Writer,
		const CRegistryView& View,
		SAssetOp& OutOp,
		std::vector<SDiagnostic>& OutProblems)> Make;
	SAssetOp Op;
	// For Op, on the worker as Make: false, with the reasons, refuses it. What was right when Op was made need not be any more.
	std::function<bool(const CAssetWriter& Writer, const CRegistryView& View, std::vector<SDiagnostic>& OutProblems)>
		Check;
	// Right before the op starts: false, with the reasons, refuses it (a document that was edited while the op waited).
	std::function<bool(const SAssetOp& Op, std::vector<SDiagnostic>& OutProblems)> OnStart;
	/**
	 * A run wrote a part of the op and left a file that was not as planned; Part has its steps and its report, which no later
	 * outcome has. True: Make is asked again, and plans the rest. False: that was all, and the op ends NotApplied, for a
	 * command whose plan over the files as they are now would do something else. Null: planned again. Not asked when it
	 * ends in any case.
	 */
	std::function<bool(const AssetOpOutcome_D& Part)> OnPart;
	// Once, and once more after Unfinished.
	std::function<void(const AssetOpOutcome_D& Outcome)> OnDone;
	uint32 MaxReplans = 0u;     // how often Make is asked again
	bool bKeepForUndo = true;   // false: nothing is kept, and Inverses stay empty
	bool bNext = false;         // before the ops that wait: the next op of the same undo, submitted by the OnDone of the last
};


// An op that a journal holds and that could not be finished: one line of the problems panel, with Retry and Abandon.
struct UnfinishedOp_D
{
	MountId Mount = InvalidMountId;   // of its owner root
	FString Root;                     // that root's mount path, "/Project"
	// SubmitRetry's and SubmitAbandon's. Invalid where the log cannot be read: a newer engine's, which stays, or a damaged one,
	// which only SubmitAbandon ends.
	SGuid Id;
	// Empty where the log cannot be read; Why has the reason. An op that waits for a person (CAssetWriter::GetWhyItWaits)
	// has none either, since Why says all of it then, the sentence for a narrow row first (DescribeWaitingOpInPanel).
	FString Verb;
	FString Why;
	uint64 Ticket = 0u;   // SubmitOp's; 0: a repair, or an earlier process's

	[[nodiscard]] bool operator== (const UnfinishedOp_D&) const = default;
};


struct RunningOp_D
{
	uint64 Ticket = 0u;   // 0: none runs
	uint32 StepsDone = 0u;
	uint32 Steps = 0u;
};


// Mount paths of files and folders that operations wrote, for the registry to read them again.
struct TouchedFiles_D
{
	std::vector<FString> Came;   // there, or there before too: scanned first
	std::vector<FString> Left;   // gone from there, to another folder or altogether

	[[nodiscard]] bool IsEmpty () const noexcept { return Came.empty() && Left.empty(); }
};


/**
 * What CAssetRepairs needs of the registry that owns it (CAssetRegistry implements it in AssetRegistry.cpp). Owner thread,
 * every member.
 */
class IAssetRepairsHost
{
public:
	virtual ~IAssetRepairsHost () = default;
	[[nodiscard]] virtual const CRegistryView& GetLiveView () const = 0;
	[[nodiscard]] virtual std::shared_ptr<const CRegistryView> AcquireView () const = 0;
	// The initial scan is complete and nothing is queued, scanning, analyzing, retrying or buffered: repairs act on the
	// final tree only then (§4.7 "a quiet, idle tick").
	[[nodiscard]] virtual bool IsQuiet () const = 0;
	// Commits Delta at once (only while quiet: nothing queued can be older than it).
	virtual void CommitNow (SRegistryDelta&& Delta) = 0;
	// Queues a scan of the folder that each path is in, as watcher events do.
	virtual void RequestRescan (const TouchedFiles_D& Files) = 0;
	// Scans them and waits until they are committed (CAssetRegistry::ScanPathsSynchronous).
	virtual bool ScanNow (const TouchedFiles_D& Files) = 0;
	// The registry's own pump loop (completions, commits, retries) until Done; false on the timeout (negative: none).
	virtual bool WaitUntil (TFunctionRef<bool()> Done, double TimeoutSeconds) = 0;
	// SAssetRegistryCounters::RepairsApplied / RepairsRefused.
	virtual void CountRepairs (uint32 Applied, uint32 Refused) = 0;
};


struct SAssetRepairsDesc
{
	const SLifecycleDesc* Lifecycle = nullptr;   // not null; kept
	const CMountTable* Mounts = nullptr;
	const CRulesEngine* Rules = nullptr;
	jobs::CWorkerPool* Pool = nullptr;
	CFileWatcherService* Watcher = nullptr;   // null or disabled: no ExpectWrite, no busy query
	IAssetRepairsHost* Host = nullptr;
	// The mounts of OwnerRoot (Project owner: /Project and its plugins; Engine owner: /Engine), which this process writes when
	// bWriter. Empty, or bWriter false: a reader, which reports and writes nothing (a guest's problems there name
	// SLifecycleDesc::Owner).
	std::vector<MountId> OwnedMounts;
	std::filesystem::path OwnerRoot;
	bool bWriter = false;   // the host holds OwnerRoot's Owner.lock
	// Engine-owner mode of a Project-owner writer (SAssetRegistryDesc::bEngineMetasWritable): the host holds the engine
	// root's Owner.lock too, so EngineMounts (/Engine) are repaired through a second CAssetWriter on EngineRoot, with its
	// own OpJournal.log. Nothing else of them is written. Empty, or bWriter false: none.
	std::filesystem::path EngineRoot;
	std::vector<MountId> EngineMounts;
};


/**
 * Owned by CAssetRegistry when SAssetRegistryDesc::Lifecycle is set. Every member runs on the owner thread, because
 * CFileWatcherService::ExpectWrite must and provider spawns and flushed writes must not: fact gathering, the lifecycle
 * runs, the hashing, the planning and the writes run on a worker, one job at a time.
 *
 * Live (Tick): a run starts when a pass touched something, a delay ran out (WakeAtMs) or a VCS hold ended, and only while
 * the registry is quiet. Its result is committed when it arrives if the registry is still quiet at the revision the run
 * read; otherwise it is dropped and run again, so a result never lands on a tree it did not see. The repairs of one result
 * are one proposal set: their ops run in one worker job, after IsBusy is asked once more and the expected writes are
 * registered with the watcher. While the provider of a mount it repairs IsBusy, and for VcsSettleMs after (WaitForVcs),
 * until the providers are settled, and while the watcher holds events back (a burst, an overflow), runs report without
 * repairing; IsBusy is polled every 100 ms only while that hold keeps something pending.
 *
 * What a person asks for joins one queue (SubmitOp, SubmitRetry, SubmitAbandon) and runs before the lifecycle's own runs, one
 * at a time, in the order submitted. It does not wait for a quiet registry, only for the end of the initial scan, for
 * settled providers, for the job in flight, and for the commit of the paths that the op before it touched, which its plan
 * would read; what else changed under it, its preconditions find. While the VCS rewrites the tree it is refused. What it
 * replaces and trashes is kept first (OpUndo.h) and forgotten when this object starts and ends.
 *
 * RunNow is for tool hosts only and blocks until it has applied.
 */
class FRT_CORE_API CAssetRepairs
{
public:
	explicit CAssetRepairs (SAssetRepairsDesc Desc);
	~CAssetRepairs ();
	CAssetRepairs (const CAssetRepairs&) = delete;
	CAssetRepairs& operator= (const CAssetRepairs&) = delete;

	// The registry's start, before its first scan commits: an operation the writer's journal holds unfinished is rolled
	// forward through the providers known now (TakeOwnership did it already when the host called it). What was kept for the
	// undos of an earlier process goes, but for what an operation needs that is unfinished still.
	void Start ();
	// The registry's initial scan is complete: the first run covers every row not Paired (a warm start too).
	void OnInitialScanComplete ();
	// Leaves the watcher's busy query unset, drops what is queued and forgets what is kept for undos, once the job in flight
	// has ended, which waits for no command of a VCS any more. Before the registry's own shut-down waits. No OnDone is
	// called any more.
	void ShutDown ();

	// A live host's detection finishing (SLifecycleDesc::bProvidersPending); Provider is null for None. Or another one than the
	// mount has: what is written from then on goes through it, and what is under way ends with the one it began with, which
	// lives until then (AreProvidersSettled).
	void SetProvider (MountId Mount, IVcsProvider* Provider);
	// Live: after a pass has committed, never during one. Dirty: the mount paths it touched. bInitial (a pass of the initial
	// scan): only the paths whose arrival time a run needs are kept, not every Paired file of the tree.
	void OnPassCommitted (std::span<const FString> Dirty, bool bInitial = false);
	// A pass read changed rule files, or re-evaluated a mount (its rules changed): Safety switches and Validation severities
	// may differ, though no file did, so the lifecycle runs again.
	void OnRulesChanged ();
	// Live: acts once the last result's WakeAtMs has passed, or when the VCS hold (polled while anything is pending) has
	// ended. A test passes its own clock.
	void Tick (uint64 NowMs);
	// Ticks at NowMs and waits until nothing more is due at that time: no run or op in flight, the rescans committed, no run
	// asked for. For tests and tool hosts that drive the live path with their own clock. False on the timeout.
	bool Settle (uint64 NowMs, double TimeoutSeconds = 30.0);
	// AssetTool verbs: synchronous, with no delays.
	[[nodiscard]] SRepairReport RunNow (const SRepairOptions& Options);
	// Whoever runs repairs as an op of the queue says how many it was to make, once it has ended: they are counted with those of
	// the lifecycle's own runs (SAssetRegistryCounters::RepairsApplied, RepairsRefused).
	void CountRepairs (const AssetOpOutcome_D& Outcome, uint32 Repairs);
	// Fix-its are not stored on a diagnostic: the panel and `validate --fix` ask here. What applies one is an op of the queue
	// (GroupRepairs, SubmitOp): the Repair command, or ApplyRepairs (MetaVerbs.h) in a tool host. Besides the lifecycle's own,
	// a REF002 offers its row pin (PinRow) when FindRowPinFix reads one from it against the live view and the table is a `.frt`
	// document (a CSV row keeps its id through the meta's SubAssets.Renamed, which a person writes).
	[[nodiscard]] std::vector<SLifecycleAction> GetFixIts (const SDiagnostic& Problem) const;

	// Queues Request; its ticket, never 0 but while this object shuts down. Nothing is refused here: OnDone tells it. An op
	// (Op) that stands unfinished in the journal by its turn is finished, not begun anew, as SubmitRetry does it: what takes
	// it back is told to the one who submitted it first, and Refused says that it is unfinished still.
	uint64 SubmitOp (AssetOpRequest_D Request);
	/**
	 * Finishes, or ends where it stands, the op Id that the journal of Mount's owner root holds unfinished: Mount and Id as
	 * GetUnfinishedOps gives them. In its turn, and by then the ops before it may have finished that one and left another
	 * there, which the person who asked has not seen. The outcome is that op's: Applied, Unfinished still, Abandoned with a
	 * line for each step that was not done, or Refused when the journal does not hold it any more, or when a VCS rewrites the
	 * tree while Retry is to write there. The one who submitted the op is told first, by its own OnDone.
	 */
	uint64 SubmitRetry (MountId Mount, const SGuid& Id, std::function<void(const AssetOpOutcome_D& Outcome)> OnDone);
	uint64 SubmitAbandon (MountId Mount, const SGuid& Id, std::function<void(const AssetOpOutcome_D& Outcome)> OnDone);
	[[nodiscard]] std::vector<UnfinishedOp_D> GetUnfinishedOps () const;
	// What Start, and before it the claim of the owner roots (TakeOwnership), finished for a process that had been interrupted:
	// "Rename Bulk to BulkA (400 files)". For the host to tell somebody, who has no other way to see that his files moved.
	[[nodiscard]] const std::vector<FString>& GetFinishedAtStart () const noexcept;
	// What of that is not as it was meant to be: a warning for each file that was left as it is, by its mount path.
	[[nodiscard]] const std::vector<SDiagnostic>& GetLeftAtStart () const noexcept;
	// Why nobody may write Mount now: its VCS is changing the files. Empty: it is not. nullopt: it is not known yet, and that
	// refuses nothing: ask again with the next frame. Asked again right before an op starts, which waits for the answer.
	[[nodiscard]] std::optional<FString> GetRewriteRefusal (MountId Mount) const;
	// The registry has what the last op wrote, or has taken too long to say so: what is planned now is planned over it.
	[[nodiscard]] bool HasRegistryCaughtUp () const;
	// What is queued and what runs.
	[[nodiscard]] uint32 CountOps () const noexcept;
	[[nodiscard]] RunningOp_D GetRunningOp () const noexcept;
	// Drops the ops that have not begun to write, without a word to their OnDone.
	void DropOps ();
	// DropOps, and waits for the op that runs, which waits for no command of its VCS any more: it stays in the journal then,
	// and the next start goes on with it. Before the host goes.
	void EndOps ();
	// Starts what can start. Tick does it in a live host; one that does not tick calls it, or waits.
	void PumpOps ();
	// Pumps the registry until no op is left. False on the timeout (negative: none), or when nothing here can start them: the
	// initial scan is not complete, or a provider is still sought.
	bool WaitForOps (double TimeoutSeconds = -1.0);
	// The same, but until bDone, which is asked in each round and may submit.
	bool WaitForOps (TFunctionRef<bool()> Done, double TimeoutSeconds);
	/**
	 * Actions as the ops that apply them, each group one op of PlanRepairs. An action that belongs to a set (the ReGuids of one
	 * batch, a repair refused together with others) brings the others with it; that they were refused before is forgotten, and
	 * the lifecycle looks again once the ops have run.
	 */
	[[nodiscard]] std::vector<std::vector<SLifecycleAction>> GroupRepairs (std::span<const SLifecycleAction> Actions);

	// A run or an op is in flight on a worker.
	[[nodiscard]] bool IsWorking () const noexcept;
	// The writer of the owner root (null for a reader): Core-Test's crash points.
	[[nodiscard]] CAssetWriter* GetWriter () noexcept;
	// The writer that repairs Mount: the owner root's, the engine root's in engine-owner mode, null where nothing is written.
	[[nodiscard]] CAssetWriter* GetWriterOf (MountId Mount) noexcept;
	// Why GetWriterOf(Mount) is null, as the outcome of an op there says it.
	[[nodiscard]] FString GetNoWriterReason (MountId Mount) const;
	// The reason alone, as the host gave it (SLifecycleDesc::WhyReadOnly); empty: it gave none.
	[[nodiscard]] const FString& GetReadOnlyReason (MountId Mount) const noexcept;
	// Every mount's provider is known. From then on the writers are not made anew, and a worker may read one until this object
	// goes; before, GetWriterOf's answer holds for the caller's own call only.
	[[nodiscard]] bool AreProvidersSettled () const noexcept;
	// The provider a mount uses now (null: None, or not settled yet). `status` and the Stats panel name it per mount.
	[[nodiscard]] IVcsProvider* GetProvider (MountId Mount) const noexcept;
	/**
	 * A table beside the registry knows the status of every file (VcsStatusTable_T) from here on; empty: no longer. While it
	 * does, nobody here asks a provider for the status of what the lifecycle made, and VCS003 is the table's alone to say:
	 * OnWritten is called when repairs wrote files, which the watcher does not tell of, since they were expected.
	 */
	void SetStatusTable (std::function<void()> OnWritten);
	[[nodiscard]] SAssetRepairsStats GetStats () const noexcept;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};


// The lifecycle's clock: wall-clock milliseconds since the Unix epoch (LifecycleTypes.h's units).
[[nodiscard]] FRT_CORE_API uint64 GetLifecycleNowMs () noexcept;

/**
 * Plans Actions into one op: a single action, or every ReGuid of one result together (LifecycleTypes.h says why). With
 * DerivedAutoGuids off an action's Guid is invalid: a ReGuid gets SGuid::NewRandom, and every stand-in in every Remap of
 * the set (the derived value each action's first pair names) is replaced by what was minted for it; a CreateMeta gets its
 * random GUID from PlanCreateMeta. Reads what it must (the metas a ReGuid rewrites, the METAS copy a restore writes, the
 * folder listings), so it runs on a worker. False, with the reasons in OutProblems, when nothing could be planned.
 *
 *   CreateMeta    PlanCreateMeta (never over an existing meta in any spelling)
 *   RestoreMeta   WriteFile of the verified METAS copy, byte for byte, where no meta exists
 *   MoveMeta      Move of the orphan meta onto the new source's meta path (a relink): its bytes stay as they are
 *   FixMetaCase   Move of the meta to its source's spelling (a case-only rename: `git mv` for a tracked meta)
 *   ReGuid        WriteFile of each loser's meta with its new GUID and without Aliases, FormerPaths or FormerNames (the
 *                 winner keeps the redirects), the map applied to every `$asset` under SubAssets (Remap), emitted
 *                 canonically; another loser's alias maps to that loser's new GUID; a loser that is a `.frt` document is
 *                 rewritten with the same map (PlanDocumentGuidRemap). Left out: a loser whose meta no longer parses, one
 *                 whose winner cannot be read or does not hold the GUID, and what was copied together with either
 *   KeepAliasB    WriteFile of the broken meta as the METAS copy of the kept GUID (or a minimal meta without one), with
 *                 the other GUIDs in its Aliases
 *   PinRow        WriteFile of the `.frt` table with `$id` in the row (PlanRowPin, DocumentWriters.h): REF002's fix-it
 *
 * OutLeftOut: of ReGuids, why each was left out (empty: the op holds it); those reasons are then not in OutProblems.
 */
[[nodiscard]] FRT_CORE_API bool PlanRepairOp (
	const CAssetWriter& Writer,
	const CRegistryView& View,
	std::span<const SLifecycleAction> Actions,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems,
	std::vector<FString>* OutLeftOut = nullptr);

// PlanRepairOp for one group of GroupRepairs, in which there may also be several row pins of one table. OutPlanned, when
// given: those of Actions that the op holds; why another one is left out is in OutProblems.
[[nodiscard]] FRT_CORE_API bool PlanRepairs (
	const CAssetWriter& Writer,
	const CRegistryView& View,
	std::span<const SLifecycleAction> Actions,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems,
	std::vector<SLifecycleAction>* OutPlanned = nullptr);

/**
 * Gives each step of Op that moves, trashes or copies a file the hash of that file, and each that writes over one the hash of
 * what it replaces, where they have none yet: the registry's while the file still has the size and time that it was hashed
 * at, else of the bytes, which are read. View may be null. On a worker. False, with the reasons, when a file cannot be read.
 */
[[nodiscard]] FRT_CORE_API bool HashStepFiles (
	SAssetOp& Op,
	const CMountTable& Mounts,
	const CRegistryView* View,
	std::vector<SDiagnostic>& OutProblems);

// Applies Map (old GUID -> new GUID) to the `$asset` of every reference under a meta's SubAssets. True when anything
// changed. A loser's Aliases are dropped, not mapped (PlanRepairOp). A loser that is a `.frt` document gets the same map
// through PlanDocumentGuidRemap (DocumentWriters.h), which rewrites every `$asset` at any depth, a material's `base:`
// included. Both go through the one rewriter of references, RewriteReferences (ReferenceRewriter.h).
FRT_CORE_API bool ApplyGuidRemap (SAssetMeta& Meta, std::span<const std::pair<SGuid, SGuid>> Map);


/**
 * Edit [31]'s TakeOwnership, shared by CEngine and AssetTool: the owner root's Owner.lock, then the roll-forward of an
 * operation its journal holds unfinished, through Providers (the mounts of Root; absent or null: None), before a registry
 * exists and so before its first scan. A process that does not get the lock rolls nothing forward: a reader or a guest
 * reports an unfinished journal instead (bUnfinished). So is one that cannot be read, a newer engine's above all.
 */
struct SOwnership
{
	std::optional<platform::CExclusiveFileLock> Lock;
	FString Owner;                 // who holds it, when another process does (SLockOwner::Describe)
	FString Error;                 // any other failure: of the lock, or of the roll-forward
	bool bRolledForward = false;   // an unfinished operation was finished
	bool bUnfinished = false;      // one is left in the journal (not owned, or the roll-forward failed)
	// Not empty: a person has to decide about that one, so no start finishes it (CAssetWriter::FinishByItself). What it is,
	// why, and the ways on, in a line (DescribeWaitingOp).
	FString Waits;
};


// OnFinishing: called with an unfinished operation right before it is finished.
[[nodiscard]] FRT_CORE_API SOwnership TakeOwnership (
	const std::filesystem::path& Root,
	const CMountTable& Mounts,
	std::span<const std::pair<MountId, IVcsProvider*>> Providers,
	const std::function<void(const SAssetOp&)>& OnFinishing = {});

// The providers of a roll-forward, asked for only when one is due: detecting them spawns git once per mount, which a process
// that does not hold the lock, or holds it over a finished journal, never needs (edit [55]). Called at most once per root,
// on the claiming thread; what it returns must outlive the claim.
using FRollForwardProviders = std::function<std::span<const std::pair<MountId, IVcsProvider*>>()>;

// TakeOwnership with the providers detected only once the lock is held and the journal holds an unfinished operation.
[[nodiscard]] FRT_CORE_API SOwnership TakeOwnership (
	const std::filesystem::path& Root,
	const CMountTable& Mounts,
	const FRollForwardProviders& DetectProviders,
	const std::function<void(const SAssetOp&)>& OnFinishing = {});

/**
 * How a host stands to the mounts it opens (design §4.7, §5.9), decided once at start-up, before a registry exists: the
 * one decision CEngine and AssetTool share, so the editor and the tool cannot differ in who writes.
 *
 * The lock is always on (§4.8). A process that is read-only by request (--ci, -Assets:ReadOnly=1, every scripted run but
 * the smoke test's file edits on a scratch copy (Engine/Automation.h), a host that writes nothing such as the runtime) never
 * asks for it and always runs. Any other takes the owner root's
 * Owner.lock; while another process holds it, the second writer exits naming the holder (the M3 deviation, an editor that
 * stayed open without writing, is over), unless the opened project's `Safety.GuestProcesses` (the engine's for an --engine
 * run: the switch governs a process, so it is read from that one file and never per mount) lets it run as a read-only
 * guest. A guest writes no meta, snapshot, journal or BuildState, and reports what an owner would repair, naming the owner.
 *
 * Engine-owner mode (§4.7) for a Project-owner writer: `/Engine` is this process's too when the project lies inside the
 * engine checkout (Templates/*) or with -Assets:EngineWritable=1 (IsEngineOwnerMode); then <engine>/Local/Assets/Owner.lock
 * is taken best-effort. Not getting it is no reason to exit: `/Engine` stays read-only for this process and the project
 * still opens (the host logs one line). Only the project's own lock makes a second writer exit. With the engine's lock the
 * host sets SAssetRegistryDesc::bEngineMetasWritable, which allows meta repairs in `/Engine` through a second CAssetWriter
 * and nothing more: Engine.snapshot and its journal stay the `--engine` runs' alone. AssetTool never asks for both: a run
 * acts on its own mount set, `/Project` and its plugins, or `/Engine` with --engine.
 */
enum class EOwnerRole : uint8
{
	ReadOnly,   // read-only by request: the lock was never asked for
	Writer,     // holds the owner root's Owner.lock
	Guest,      // another process holds it, and Safety.GuestProcesses lets this one run read-only
	Refused,    // another process holds it: a second writer exits, naming it (Root.Owner)
	Failed,     // the lock could not be taken for another reason (Root.Error): the host's own failure, not an owner
};


struct SAssetOwnershipRequest
{
	// The owner root: the project's directory, or the engine checkout for an Engine-owner run (--engine).
	std::filesystem::path Root;
	// Where Safety.GuestProcesses is read, only when another process holds the lock: the opened project's
	// Config/Assets.yml, the engine's Core/Config/Assets.yml for --engine. Missing or malformed: the default (off).
	std::filesystem::path RulesFile;
	bool bReadOnly = false;
	// Engine-owner mode of a Project-owner host (IsEngineOwnerMode): the engine checkout, whose Owner.lock a Writer then
	// takes best-effort. Empty, or equal to Root: none.
	std::filesystem::path EngineRoot;
	// Each root this process takes has an unfinished operation of its OpJournal.log rolled forward (TakeOwnership) when
	// Mounts is given, through Providers (absent or null: None). Null: the lock alone, and the registry's lifecycle rolls
	// it forward at its Start; an unfinished operation is still reported.
	const CMountTable* Mounts = nullptr;
	std::span<const std::pair<MountId, IVcsProvider*>> Providers;
	// Set: the providers are detected only for a roll-forward that is due, once this process holds that root's lock
	// (FRollForwardProviders), and Providers is not read. A host that will not own the root, a refused second writer or a
	// guest, spawns no git for it.
	FRollForwardProviders DetectProviders;
	std::function<void(const SAssetOp&)> OnFinishing;   // TakeOwnership's: a host that a person reads says what it does
};


struct SAssetOwnership
{
	EOwnerRole Role = EOwnerRole::ReadOnly;
	SOwnership Root;     // Lock: Writer only. Owner: Guest and Refused. bUnfinished: an operation waits in the root's journal
						 // (every role: a process that does not hold the lock reports it and rolls nothing forward)
	SOwnership Engine;   // engine-owner mode: Lock when /Engine is this process's too, else Owner or Error says why not

	[[nodiscard]] bool IsWriter () const noexcept { return Role == EOwnerRole::Writer; }
	// SAssetRegistryDesc::bEngineMetasWritable.
	[[nodiscard]] bool OwnsEngine () const noexcept { return Engine.Lock.has_value(); }
};


[[nodiscard]] FRT_CORE_API SAssetOwnership ClaimAssetOwnership (const SAssetOwnershipRequest& Request);

// Root's OpJournal.log holds an operation a previous run left unfinished, or cannot be read (one file read; no lock
// asked). A claim with SAssetOwnershipRequest::DetectProviders asks for the providers only then, once it holds the lock
// (CEngine, AssetTool).
[[nodiscard]] FRT_CORE_API bool HasUnfinishedOperation (const std::filesystem::path& Root);

// Engine-owner mode (§4.7) of a host with a project: the project's directory lies inside the engine checkout
// (Templates/*: the engine developer's own projects), or the host asked with -Assets:EngineWritable=1. An engine used as a
// submodule or shared checkout by an external project stays read-only for it.
[[nodiscard]] FRT_CORE_API bool IsEngineOwnerMode (
	const std::filesystem::path& EngineRoot,
	const std::filesystem::path& ProjectRoot,
	bool bEngineWritable);

// Whether a Project-owner host in engine-owner mode claims the engine's Owner.lock beside its project's
// (SAssetOwnershipRequest::EngineRoot): only for a registry whose lifecycle repairs (Lifecycle->bRepairs). Without one,
// bEngineMetasWritable does nothing, and the lock would only keep every writing --engine run out (exit 4) while the editor
// is open. CEngine's writer passes a repairing lifecycle, so for it the two always go together.
[[nodiscard]] FRT_CORE_API bool ClaimsEngineOwnership (bool bEngineOwnerMode, const SLifecycleDesc* Lifecycle) noexcept;

// The lines a host reports at start-up (edit [15]) for each root of a claim whose OpJournal.log holds an unfinished
// operation, the project's or --engine's root and, in engine-owner mode, the engine's: one this process does not own waits
// for its owner (named when known); one that a person has to decide about says that; one it owns whose roll-forward failed
// names the error; one it owns that nothing has rolled forward yet (SAssetOwnershipRequest::Mounts null) waits for the
// lifecycle, unless bLifecycleRollsForward says the host's registry starts a repairing lifecycle, which finishes it at its
// Start (CAssetRepairs::Start). Empty: nothing waits.
[[nodiscard]] FRT_CORE_API std::vector<FString> DescribeUnfinishedOperations (
	const SAssetOwnershipRequest& Request,
	const SAssetOwnership& Ownership,
	bool bLifecycleRollsForward);

// Safety.BuilderSourceGuard of the rule file a host's process is governed by (the opened project's Config/Assets.yml,
// the engine's Core/Config/Assets.yml for --engine or with no project; ReadSafetyOfRuleFile, so missing or malformed is
// the default, on), handed to SetBuilderSourceGuardEnabled (edits [6], [64]). Called once at host start-up, before any
// builder keys a step; returns every switch of the file.
FRT_CORE_API SSafetySwitches ApplySafetyOfRuleFile (const std::filesystem::path& RulesFile);
}
