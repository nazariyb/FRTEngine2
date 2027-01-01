#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Functional/UniqueFunction.h"
#include "Hash/StableHash.h"


/**
 * The one way an asset and its meta are written (design §4.6, §4.7, §12.9): one op at a time, journalled before the first
 * disk touch, through the VCS provider as one operation. A refused CheckOut fails the op before any byte is written; a Move or
 * a Delete that is refused once something has changed leaves the op in the journal (VCS002, all of them).
 *
 * One instance and one log per owner root, because a project and /Engine are separate roots. Providers are per mount, and
 * /Project and every plugin share one owner root while a plugin can be its own work tree (a submodule), so one log serves N
 * providers: Run splits each provider call by the mount of each path, and a case-only `git mv` runs in the right repository.
 * A Move whose ends have different providers is refused with VCS002.
 *
 * It makes no watcher call and is safe on a worker. ExpectWrite must be called on the watcher's owner thread, so the caller
 * does that from ForEachExpectedWrite before submitting the op. That serves verifying subscribers only: the registry
 * subscribes without verifying and sees the write as a Changed stat, so an echo costs it one folder rescan and no repair.
 * ExpectPaths, from AddOwnPaths, serves all: an op of many files is no checkout, and nobody waits until it is over.
 *
 * What Run does with an op, in order:
 * 0. Settles the journal: an unfinished op is rolled forward (Op is refused when that fails), and anything else the log
 *    holds, a finished op or a torn tail, is emptied, because Begin appends and a reader stops at a torn tail. So a host
 *    that only calls Run never loses an op to an earlier crash. When that roll-forward changed a file, Op is not run: it
 *    was planned against the disk as it was before, so it is given back stale (SAssetWriteReport::bStale) for its caller
 *    to plan again. Two ops of one ReGuid set would otherwise run in turn, the second planned narrower from a half-done
 *    first, and its bytes would replace the full remap the first one finished.
 * 1. Refuses it without the writer lock, with a path outside this owner root's mounts, or with a Move across providers.
 *    A Move whose file is missing or whose target is taken by another file is refused here too, before anything moves.
 *    So is an op that touches a path in two roles (each path is moved away or trashed, or moved to and then written at
 *    most once, or written, or copied from, by any number of copies, or a folder made or removed; folded): each step is
 *    idempotent, but a swap or chain, or a write of a file that a later step moves, would replay wrongly. A meta swap is
 *    therefore two WriteFiles, whose bytes are in hand, never Moves. A WriteFile whose frame is past the journal's limit
 *    (FitsOpJournalFrame) is refused, and so is an op with more files than its Begin frame takes (FitsOpJournal).
 *    Stale is the whole op, so that nothing is asked or logged and its caller plans again from what is there now, when a
 *    write's or a copy's target no longer holds what its planner read (its Prior, OpJournal.h, looked at under the name
 *    the file has before the op), when a moved or trashed file or a copy's source no longer has the step's hash, when a
 *    created meta's source is gone, or the folder that a file goes into and no step makes. Half an op is never run on the
 *    first try: the losers of one ReGuid set reference each other.
 *    Then everything that could stop the op halfway is asked: a file that somebody holds so that it cannot be moved,
 *    replaced or trashed now, a file the trash would not take (GetTrashProblem), a new path so long that the trash could
 *    never take the file again (platform::GetTrashPathLimit; a meta may still join a source that is there already, a file
 *    whose path is as long already may move, and an undo moves a file back wherever it was). One of them refuses the op,
 *    names the file, and leaves everything as it is.
 *    Within each run of consecutive writes, metas go before sources (a crash between them then leaves an orphan meta,
 *    which pairs, rather than a metaless source, which the lifecycle would give a new identity). A write whose target
 *    already holds its bytes, and which no earlier step moves, is dropped: a file is rewritten only when its canonical
 *    bytes change. So is a Trash of a file that is gone, a folder to make that is there and one to remove that is not.
 *    Nothing left: done, with nothing logged and no provider asked.
 * 2. CheckOut, one call per provider, of every file it writes as it is named before the op (so a meta that a Move
 *    carries and the op then rewrites is checked out at its old path) and of that file's pair (asset or meta) where the
 *    pair exists or is written too. A refusal fails the op with nothing written.
 * 3. The journal's Begin, flushed.
 * 4. The steps in order. Consecutive Moves go to the provider as one call per provider, asset and meta in one span, and
 *    consecutive Trashes as one Delete. Every step is idempotent, as OpJournal.h says, and so is the op by step 1's
 *    one-role rule, so a replay is the same code but for what a file means that already holds a copy's bytes: done on a
 *    replay, somebody else's on a first run. Right before each step its precondition is checked again: a target that
 *    changed meanwhile, a created meta whose source is gone, a moved or trashed file or a copy's source with other bytes
 *    is left as it is with a warning and reported (bStale), never written over, moved or trashed. So is a meta that goes
 *    because another one takes its identity over (a consolidation), when that one's write was left out. An asset and its
 *    meta that both still wait in one run of Moves or Trashes are left together. A create goes in with WriteFileNew and a copy
 *    with CopyFileNew, so a file that lands between the check and the write is kept too. No write creates a folder: one
 *    renamed or deleted since the plan is not brought back, but for one that the op itself had made, by a RollForward that a
 *    person asked for (below). Where a copy is left out, the meta that the op made for it
 *    goes to the trash if it still holds the op's bytes. RemoveEmptyFolder leaves a folder that holds anything without a
 *    word. A first run that left out a step so fails stale: at once, with nothing written, when no file has changed
 *    before it; else the rest of it is written and finished, and its caller plans again from what is there now, so nothing
 *    counts it as applied.
 * 5. Add, one call per provider, of the files the op created and their pairs, leaving out what step 4 skipped. A refusal is
 *    no failure: the files are right and stay, and the report says who refused what (VCS003).
 * 6. The journal's End, which empties it.
 * A step that fails before anything changed gives the op up (the log is emptied, a folder it made is removed again); one that
 * fails after leaves the op in the log, and RollForward finishes it, through the provider as well, or Abandon ends it.
 *
 * Beside a version control system: somebody may run a command of it at any time, and `git stash -u` takes away every file that
 * git does not know, also one that the op has brought to its new place since git listed them. So before each file the op looks
 * at what the provider says of its system (IVcsProvider::Look, OpWatch.h):
 * - it is at work: the op waits until it is done, on this thread, for as long as the provider gives (GetPatienceMs);
 * - it is done and the op's files are as the op left them: the op goes on without a word;
 * - it has changed them: the op stops where it is. It moves nothing back, since the files that are at their new places are
 *   not what the VCS counts on, one way or the other. The log says that it stopped so (COpJournal::Hold): no start and no
 *   later Run finishes it by itself, only RollForward and Abandon, when a person asks for them.
 * No file is lost to it: what the op had moved or copied, and the VCS took away without having it, is put back at its new
 * place from the second name that it has in the op's undo folder (OpUndo.h), and what it had written is written again. Also
 * where the VCS has put an older state of the file at its old place, which stays there.
 * The files are looked at when the op stops, and behind its last step, or the last one that
 * went back, when the VCS has written anything since a second before the first one. Another file in the place of the op's is a
 * save, where no command was seen that puts files away. A move that fails beside such a command is tried again, twice at most;
 * one that fails for any other reason goes back, as ever.
 * Later, files are put back only when a person asks: by RollForward, which then goes on, and by Abandon, and not where the op
 * had looked for its files when it stopped, since what is gone then a person has taken away. No start and no other op does it.
 * A file that the op was to trash is another matter: gone or not, it goes to the Recycle Bin. So whoever goes on with the op
 * puts it back first, from the op's undo folder, where a command has taken it before its turn came (OpWatch.h), and Abandon does
 * so too. When another file is at its place by then, that one stays, and the one of the undo folder goes to the Bin.
 *
 * Edit [31]'s TakeOwnership(Root) (the Owner.lock, then RollForward, shared by CEngine and AssetTool) is F4's, which wires
 * the hosts; since Run settles the journal itself, it is what lets a host finish an op at start-up rather than at its
 * first write, not a condition of safety.
 */
namespace frt::assets
{
class CMountTable;
class CNoneVcsProvider;
class OwnPaths_T;


class OpWatch_T;
struct WatchedStep_D;


struct SAssetWriterDesc
{
	const CMountTable* Mounts = nullptr;
	std::filesystem::path OwnerRoot;
	std::vector<std::pair<MountId, IVcsProvider*>> Providers;   // as SLifecycleDesc's; absent or null: None
	bool bHoldsLock = false;                                    // false: every op is refused
	// Set: once it is true, no op waits for a command of its VCS any more, nor for the VCS to tell what it has put away. One
	// that would have to stays in the journal as it is, for the next start to go on with.
	const std::atomic<bool>* bEndsWaits = nullptr;
};


// What became of one step.
enum class AssetStepResult_E : uint8
{
	NotRun,   // the op ended before it
	Ran,
	AlreadySo,   // nothing to do: its bytes were there, the file was moved, copied or gone already
	// Left as it was, with a warning (SAssetWriteReport::Changed). Not in Changed: a folder that still holds something.
	Skipped
};


struct RolledOp_D;


// The files of an op, metas too, that are not as it wanted them, by what is on the disk. A new meta whose file is missing goes
// with it, and is not counted.
struct AssetOpRest_D
{
	size_t Missing = 0u;   // neither at the old place nor at the new one
	size_t InStash = 0u;   // the same, and the VCS has them put away
	size_t AtBoth = 0u;    // of those that the op moves
	size_t NotMoved = 0u;
	size_t NotDeleted = 0u;
	size_t NotWritten = 0u;   // there, with other bytes

	[[nodiscard]] bool operator== (const AssetOpRest_D&) const = default;
};


// A file as it was before an op, or one that the op was to copy, that only an undo folder has by now.
struct KeptFile_D
{
	FString Path;           // where it was, or was to come, a mount path. Empty: nobody knows
	FString File;           // where it is, from the root whose folder it is
	bool bNewer = false;    // as somebody has saved it since the op began
	bool bCopied = false;   // what was to be copied to Path, which may have another file still
};


// What one Run, RollForward or Abandon did, beside its result: what a caller turns into VCS002, VCS003 and its counters, and
// what MakeInverseOp (OpUndo.h) turns into the op's undo.
struct SAssetWriteReport
{
	bool bRefusedByVcs = false;     // a provider refused a call (VCS002); with bChangedDisk false nothing was written
	bool bChangedDisk = false;      // a step changed a file
	bool bLeftUnfinished = false;   // the op stays in the journal, for RollForward
	// Nothing finishes the op that the journal holds by itself: a person has to say whether it goes on or ends.
	bool bAsksPerson = false;
	bool bStoppedByVcs = false;   // its VCS got in its way: the message of the result says that, and where the files are
	uint32 WaitedMs = 0u;         // for commands of the VCS
	// Planned against files that have changed since: plan it again from what is there now. bChangedDisk says whether other
	// steps wrote; a step that was skipped, on a first run or a replay, left its file as it was.
	bool bStale = false;
	uint32 StepsRun = 0u;
	uint32 StepsSkipped = 0u;                   // already done (a replay), bytes unchanged, or stale
	std::vector<FString> Changed;               // the mount paths that made it stale: not as planned, so left as they were
	std::vector<FString> Whys;                  // for each of Changed a sentence that names it and says why
	std::vector<FString> RolledForward;         // Run: the mount paths of the earlier op that it finished first
	std::shared_ptr<const RolledOp_D> Rolled;   // Run: that op and what its roll-forward did, whether or not it changed a file
	// One for each step of the op, in its order: of Run the op it was given, of RollForward and Abandon the one in the log.
	std::vector<AssetStepResult_E> Results;
	std::vector<FString> ReadOnly;   // the files that nothing may write, for which the check-out was refused
	// Of an op that stopped because of its VCS, the mount paths of the files that the VCS had taken away meanwhile: those that
	// were put back, those that it has, and those that are gone.
	std::vector<FString> PutBack;
	std::vector<FString> Joined;   // of PutBack: Abandon has put them beside their assets, and they were not gone
	std::vector<FString> PutAway;
	std::vector<FString> Gone;
	// Of RollForward, FinishByItself and Abandon: the files that the op was to trash and at whose place another one was by then.
	// That one stays, and what the op had found there is in the Recycle Bin.
	std::vector<FString> Binned;
	std::vector<FString> LoneMetas;   // in the Recycle Bin, since the asset of each is gone
	std::vector<KeptFile_D> Kept;     // what is nowhere but in an undo folder, and stays there
	// Of Abandon: the assets that will stand apart from their metas once the VCS gives back what it has put away. Whoever takes
	// that out first has none: Abandon joins the two halves where the asset is.
	size_t Apart = 0u;
	AssetOpRest_D Rest;   // of RollForward and Abandon, once the op is over
	// Why the op that the log holds is not finished: this one (bLeftUnfinished), or, where Run was given another, the earlier
	// one that it was to finish first. In its own words, without the name of either.
	FString WhyUnfinished;
	FString AddRefusal;              // the op is done, but a provider did not add these files to its VCS, and why (VCS003)
	std::vector<FString> NotAdded;   // their mount paths
};


struct RolledOp_D
{
	SOpJournalEntry Entry;   // as it was logged: without the steps that Begin found done, and in the order that they ran in
	SAssetWriteReport Report;
};


class FRT_CORE_API CAssetWriter
{
public:
	explicit CAssetWriter (SAssetWriterDesc Desc);
	~CAssetWriter ();

	CAssetWriter (const CAssetWriter&) = delete;
	CAssetWriter& operator= (const CAssetWriter&) = delete;

	// An op still unfinished in the log is rolled forward first; when that fails, Op is refused, and when that changed a
	// file, Op is given back stale (bStale, RolledForward) without being run. Whatever else the log holds is emptied before
	// Begin; a log that cannot be read or emptied refuses Op.
	[[nodiscard]] SVcsResult Run (const SAssetOp& Op);
	[[nodiscard]] SVcsResult Run (const SAssetOp& Op, SAssetWriteReport& OutReport);
	// Finishes an op the log holds unfinished, through the provider as well, and empties a log that holds nothing unfinished.
	// False when one could not be finished (it stays in the log, and OutError says why, as WhyUnfinished does), or without the
	// writer lock: a read-only process or a guest reports an unfinished journal and never rolls it forward. A step whose file
	// is gone by now (deleted meanwhile) is skipped with a warning: no replay can bring it back, and the lifecycle reconciles
	// what is on disk. False as well, with nothing changed, while the VCS has files of the op put away (OutReport.PutAway): what
	// a stash holds would be left out, and come back at its old place afterwards. Skipped is also a WriteFile whose target no longer holds its Prior, or a created meta's whose source is gone
	// (bStale): a meta a pull or a teammate put there after the crash is theirs. The op is finished all the same.
	bool RollForward (FString* OutError = nullptr);
	bool RollForward (SAssetWriteReport& OutReport, FString* OutError = nullptr);
	/**
	 * RollForward for whoever was not asked to: a start, and a Run that finds an earlier op. False, with nothing changed, for an
	 * op that a person has to decide about (bAsksPerson): one that stopped because of its VCS, and one of which a step is
	 * undone that the log has as done, since then somebody has put the tree back, by `git reset --hard` for one, and to go on
	 * would undo what he did. The log of an engine that notes no steps says nothing of that, and neither does one that lost its
	 * last notes in a power cut: such an op is finished. OnBegin: called right before the first step.
	 * LongestWaitMs: how long commands of the VCS are waited for at most, all in all.
	 */
	bool FinishByItself (
		SAssetWriteReport& OutReport,
		FString* OutError = nullptr,
		uint32 LongestWaitMs = ~0u,
		const std::function<void(const SAssetOp&)>& OnBegin = {});
	// Why the op that the log holds waits for a person: empty for one that a start finishes, and where there is none. Reads
	// only, so also without the lock.
	[[nodiscard]] FString GetWhyItWaits (SAssetOp* OutOp = nullptr) const;
	// As long as a start waits, which may be on the main thread.
	static constexpr uint32 kStartWaitMs = 3000u;

	/**
	 * Ends the op that the log holds unfinished where it stands: the log is emptied, no step is run or undone, and the temporary
	 * file of a copy that was not finished goes. For an op that nothing can finish (a refused provider, a file that somebody
	 * keeps open), when a person says so. Its undo folder may go afterwards, so a file that the op had moved or made, or was to
	 * trash, and that is nowhere any more, is put back first where the op had it, once the VCS is at rest: not one that is gone
	 * since the op had looked for all of them, and never over another file. A meta that is at the one end of its move while its
	 * asset is at the other one goes to its asset, and counts as put back. OutReport names those that came back (PutBack), and
	 * those that are missing and stay so (PutAway, Gone). OutLeft is that op, and OutReport.Results say of each step whether the
	 * disk is as it leaves it (AlreadySo) or not (NotRun). A log that is damaged in the middle (SOpJournalContents) is emptied
	 * too: OutLeft has no Id then, and nobody can say what was left. False without the writer lock, when the log cannot be read
	 * or emptied, when it holds nothing unfinished, while a command of the VCS goes on putting files away, and when a file could
	 * not be put back.
	 */
	bool Abandon (SOpJournalEntry& OutLeft, SAssetWriteReport& OutReport, FString* OutError = nullptr);

	// The op the log holds unfinished, if any. With OutError, also why there is none to be told: a log that cannot be read, a
	// newer engine's, or one that is damaged.
	[[nodiscard]] std::optional<SOpJournalEntry> GetUnfinished (FString* OutError = nullptr) const;

	[[nodiscard]] const CMountTable* GetMounts () const noexcept { return Desc.Mounts; }
	[[nodiscard]] const std::filesystem::path& GetOwnerRoot () const noexcept { return Desc.OwnerRoot; }
	[[nodiscard]] bool HoldsLock () const noexcept { return Desc.bHoldsLock; }
	[[nodiscard]] const std::filesystem::path& GetJournalPath () const noexcept { return Journal.GetPath(); }
	// The provider of the mount that holds MountPath (None when it has none); nullptr when MountPath is in no mount of this
	// owner root.
	[[nodiscard]] IVcsProvider* FindProvider (FStringView MountPath) const;

	// How many steps of the op that runs are through. From any thread: a long copy is told of while it goes on.
	[[nodiscard]] uint32 GetStepsDone () const noexcept { return StepsDone.load(std::memory_order_relaxed); }

	/**
	 * Kill-mid-command tests (design §16.2 M4): the next Run or RollForward stops once Steps steps are through, with the
	 * journal's Begin on disk and no End, as a crash there would leave it. Steps may cut a run of Moves that would be one
	 * provider call, as a crash between two renames does. Steps equal to the op's step count stops before Add and End.
	 * OnStop, when given, runs at that point instead of returning (a child process blocks there to be killed); without it
	 * Run returns Failed. ~0u turns it off.
	 */
	void SetStopAfterStepForTest (uint32 Steps, TUniqueFunction<void()> OnStop = {});
	// The same in the middle of the copy that is step Step of the logged op: half of its bytes are in its temporary file, or,
	// with bWhole, all of them, and it has no name yet.
	void SetStopInCopyForTest (uint32 Step, TUniqueFunction<void()> OnStop = {}, bool bWhole = false);
	// The next Run calls OnRun once, after it settled the journal and before it looks at the op: what a sync does to the
	// disk between an op's plan and its run.
	void SetBeforeRunForTest (TUniqueFunction<void(const SAssetOp&)> OnRun);

private:
	struct SPlan;

	SAssetWriterDesc Desc;
	std::filesystem::path NormalizedOwnerRoot;
	std::unique_ptr<CNoneVcsProvider> NoneProvider;
	COpJournal Journal;
	std::atomic<uint32> StepsDone = 0u;
	SGuid AskedStashFor;   // the logged op whose files were looked for in the VCS's stash already
	uint32 StopAfterStep = ~0u;
	uint32 StopInCopy = ~0u;
	bool bStopsWhole = false;
	TUniqueFunction<void()> OnStopForTest;
	TUniqueFunction<void(const SAssetOp&)> OnRunForTest;

	// MountPath's absolute path and provider, when it names something in a mount of this owner root.
	[[nodiscard]] bool Resolve (
		FStringView MountPath,
		std::filesystem::path& OutAbsolute,
		IVcsProvider*& OutProvider) const;
	// The file a copy reads: in any mount, one that is kept for an undo (OpUndo.h), or any other by its absolute path. OutKey
	// is its name for the one-role rule.
	[[nodiscard]] bool ResolveCopySource (
		const SAssetOpStep& Copy,
		std::filesystem::path& OutAbsolute,
		FString& OutKey) const;
	[[nodiscard]] SVcsResult Prepare (const SAssetOp& Op, bool bReplay, SPlan& Out, SAssetWriteReport& Report) const;
	[[nodiscard]] SVcsResult CheckNothingStops (const SPlan& Plan, FStringView Verb) const;
	[[nodiscard]] SVcsResult CheckOutPlanned (const SPlan& Plan, SAssetWriteReport& Report);
	// RollForward (bAsked) and FinishByItself.
	bool FinishLogged (
		bool bAsked,
		uint32 LongestWaitMs,
		const std::function<void(const SAssetOp&)>& OnBegin,
		SAssetWriteReport& OutReport,
		FString* OutError);
	[[nodiscard]] FString DescribeUndone (
		const SAssetOp& Op,
		const std::vector<bool>& Done,
		bool* bOutCompared = nullptr) const;
	// Of an op that waits for a person because of Why, which DescribeUndone has said: once, whether the VCS has files of it put
	// away. Then the log keeps that as the reason, with numbers. It keeps Why where files were compared for the reason
	// (bCompared: by DescribeUndone), which may be gigabytes: no later start does that again, and the op waits also when
	// somebody has put them back since. Not when this process ends meanwhile. Returns the reason.
	[[nodiscard]] FString LookInStash (
		const SAssetOp& Op,
		const std::vector<bool>& Done,
		FString Why,
		bool bCompared,
		uint32 LongestWaitMs,
		SAssetWriteReport& OutReport);
	[[nodiscard]] SVcsResult Execute (SPlan& Plan, bool bReplay, SAssetWriteReport& Report, uint32 LongestWaitMs = ~0u);
	[[nodiscard]] SVcsResult StopForVcs (SPlan& Plan, bool bReplay, bool bMayWait, SAssetWriteReport& Report);
	// For a watch that looks for the files of a logged op.
	[[nodiscard]] std::vector<WatchedStep_D> ListWatched (const SAssetOp& Op) const;
	// After a run that a person had asked for: the op waits on, for Reason. Empty: the VCS has files of it put away. bLooked:
	// SOpJournalContents.
	void HoldAgain (
		const SAssetOp& Op,
		const FString& Reason,
		bool bLooked,
		uint32 LongestWaitMs,
		SAssetWriteReport& OutReport);
	// Fills OutReport.Rest, for an op that is over; OutReport.Results are its.
	void CountRest (const SAssetOp& Op, SAssetWriteReport& OutReport) const;
	// Of an unfinished op that is not gone on with: puts back what it had moved and the VCS took away without having it.
	// Contents.Done: as the log has it, by step, and the copies that got their place here. Not empty: why a file of it is still
	// gone.
	[[nodiscard]] FString PutBackAtEnd (SOpJournalContents& Contents, SAssetWriteReport& OutReport);
	// Of the copy Step: where its temporary file has all that was to be copied and nobody else has it, neither the original nor
	// the VCS, it becomes the copy (bOutPlaced). Where the place is not free it goes to the undo folder, like any other file that
	// is nowhere else. Not empty: it stays where it is, and why. Before anything writes into it or deletes it.
	// bMayPlace: false for an op that leaves the tree as it was.
	[[nodiscard]] FString TakeWholeCopy (
		OpWatch_T& Watch,
		const SAssetOp& Op,
		size_t Step,
		bool& bOutPlaced,
		bool bMayPlace = true) const;
	// The same of each copy of a logged op, before the first step of whoever goes on with it or gives it up. A copy that got its
	// place is done from then on. bLast: nobody goes on with the op, and the temporary files that nobody needs go.
	[[nodiscard]] FString TakeWholeCopies (
		OpWatch_T& Watch,
		const SAssetOp& Op,
		std::vector<bool>& InOutDone,
		bool bLast = false);
	// The same of an op that ends with nothing done: no copy gets its place, and no temporary file is left.
	[[nodiscard]] FString KeepWholeCopies (const SAssetOp& Op) const;
	[[nodiscard]] bool KeepWholeCopy (
		const SAssetOp& Op,
		size_t Step,
		const std::filesystem::path& Copy,
		FString* OutError) const;
	// Before the log forgets an op: says in the undo folders that it needed which files are nowhere else, so that whoever empties
	// them leaves those (NoteOnlyCopies). Done: as the log has it. bMayGo: OpWatch_T::FindOnlyCopies.
	[[nodiscard]] bool NoteWhatIsLeft (
		OpWatch_T& Watch,
		const std::vector<bool>& Done,
		bool bMayGo,
		SAssetWriteReport& OutReport,
		FString* OutError) const;
	// The same for Op, which does not begin or has changed nothing: a command may have taken files away since they were kept.
	void NoteOfGivenUp (const SAssetOp& Op, SAssetWriteReport& OutReport) const;
	[[nodiscard]] SVcsResult ExecuteMovesOrTrashes (
		SPlan& Plan,
		size_t Begin,
		size_t End,
		bool bReplay,
		SAssetWriteReport& Report);
	[[nodiscard]] static bool IsMoveDone (SPlan& Plan, size_t Index);
	[[nodiscard]] static bool IsLeftByItsMove (const SPlan& Plan, const FString& Path, const SAssetWriteReport& Report);
	[[nodiscard]] static FString GetUntakenReason (const SPlan& Plan, size_t Index, const SAssetWriteReport& Report);
	static void SetRanIfThere (
		SPlan& Plan,
		size_t Index,
		bool bWritten,
		const std::filesystem::path& Target,
		SAssetWriteReport& Report);
	[[nodiscard]] SVcsResult ExecuteWrite (SPlan& Plan, size_t Index, bool bReplay, SAssetWriteReport& Report);
	[[nodiscard]] SVcsResult ExecuteCopy (SPlan& Plan, size_t Index, bool bReplay, SAssetWriteReport& Report);
	[[nodiscard]] SVcsResult ExecuteFolder (SPlan& Plan, size_t Index, bool bReplay, SAssetWriteReport& Report);
	void AddCreated (const SPlan& Plan, SAssetWriteReport& Report);
	void TrashMetaOfSkippedCopy (SPlan& Plan, size_t Index, SAssetWriteReport& Report);
	[[nodiscard]] SVcsResult StopForTest (SAssetWriteReport& Report);
	[[nodiscard]] bool IsCaseSensitive (FStringView MountPath) const;
	[[nodiscard]] FString GetStaleReason (
		const SAssetOpStep& Step,
		const std::filesystem::path& Target,
		const std::optional<std::filesystem::path>& Source) const;
};


// The files of Op whose new content is known beforehand, to register with CFileWatcherService::ExpectWrite: what is written,
// and what is copied where the source's size can be told (Mounts finds a source inside a mount and one kept for an undo;
// without them only an absolute one is looked at). A Move has none: whoever watches its target sees a new file.
FRT_CORE_API void ForEachExpectedWrite (
	const SAssetOp& Op,
	TFunctionRef<void(FStringView MountPath, const hash::SContentHash& Hash, uint64 Size)> Visit,
	const CMountTable* Mounts = nullptr);

// The other paths that a run of Op changes, for CFileWatcherService::ExpectPaths: both ends of a move, what goes to the trash,
// what is copied and the temporary file that it goes through, the folders that are made and removed.
FRT_CORE_API void AddOwnPaths (const SAssetOp& Op, const CMountTable& Mounts, OwnPaths_T& OutPaths);

// Makes Report, of the Run that left Op unfinished, the report of the whole op, once a roll-forward has finished it. A step
// that the replay found done, and that the first run did not get to tell of, is the op's own work.
FRT_CORE_API void AddRolledForward (const SAssetOp& Op, const RolledOp_D& Rolled, SAssetWriteReport& InOutReport);

// The file into which step Step of the logged op Id copies before it takes Target's place: beside it, with a name that no
// scan takes for a source.
[[nodiscard]] FRT_CORE_API std::filesystem::path GetCopyTempPath (
	const std::filesystem::path& Target,
	const SGuid& Id,
	size_t Step);
}
