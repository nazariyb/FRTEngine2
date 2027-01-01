#include "Assets/Meta/AssetCommandRunner.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <list>
#include <map>
#include <set>
#include <span>
#include <thread>
#include <tuple>
#include <unordered_set>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Meta/AssetCommandPlanners.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/CommandHistory.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpSummary.h"
#include "Assets/Meta/OpUndo.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"
#include "Unicode/DisplayText.h"


#if FRT_WITH_DEV_TOOLS
/**
 * One row of tickets, in the order in which the commands were submitted, and what each waits for:
 *
 * - An undo or a redo waits until every command before it has begun, and until the one that it is about has ended. Nothing
 *   that was submitted after it begins before it has ended.
 * - What writes files gives its operations to the queue of CAssetRepairs in that order. It is held back there until those
 *   before it have given theirs: a save has to wait for an edit's first check-out, a command with bSaveDirty for its plan.
 * - An edit of an open document waits for no operation: a person goes on while a folder is imported. One of a document that a
 *   command is about to move, delete or write is refused with the command's name, since its file would change under it.
 * - What needs the files as the commands before it leave them, and is no operation itself (a rebuild, a check-out), waits
 *   until those have ended.
 *
 * The history has a command's entry from Submit on, pending. What an undo is about is settled when it is asked for: the last
 * entry then, whether or not its command has ended, and never the one before it.
 */
namespace frt::assets
{
namespace
{
constexpr FStringView kClosing = "the project is closing";
constexpr FStringView kUnsaved = "it has unsaved changes: save them first, or revert them";
// How somebody goes on with an operation that cannot.
constexpr FStringView kWayOut = "\"Retry\" or \"Abandon\" in the Asset problems panel";
constexpr FStringView kWaysOn =
	"\"Retry\" in the Asset problems panel goes on with what is there now, \"Abandon\" ends it where it stands and puts back "
	"files that got lost on the way";
// How many rebuilds a command has the build service know of at a time.
constexpr size_t kMaxRebuildsAtOnce = 32u;
// How long a plan waits for the files that the registry still reads: whoever asked sees nothing before it is made.
constexpr double kMaxPlanWaitSeconds = 1.0;
// How long a refusal stands at least that goes by itself: somebody has to read why nothing happened.
constexpr double kMinPassingSeconds = 2.0;
constexpr double kPassingPollSeconds = 0.25;
// How long after an answer about the files that other programs hold a worker asks again.
constexpr double kHeldPollSeconds = 1.0;
// How long an operation writes .meta files before its first file, or behind its last, before the line says so.
constexpr double kMetasUntoldSeconds = 1.0;
// How long an operation gets no further while the version control system changes files beside it, before that one is taken to
// keep it. A program that only shows the state of a repository has the lock for less.
constexpr double kStandstillSeconds = 1.0;


// What a worker does for a ticket. bFinished is set when its work is gone, run or dropped (a module barrier's drain), by the
// guard that the work holds.
struct Job_T
{
	std::atomic<bool> bRan = false;
	std::atomic<bool> bFinished = false;
};


struct FinishGuard_T
{
	explicit FinishGuard_T (std::shared_ptr<Job_T> InJob)
		: Job(std::move(InJob))
	{}

	FinishGuard_T (FinishGuard_T&& Other) noexcept = default;
	FinishGuard_T& operator= (FinishGuard_T&&) = delete;

	~FinishGuard_T ()
	{
		if (Job != nullptr)
		{
			Job->bFinished.store(true, std::memory_order_release);
		}
	}

	std::shared_ptr<Job_T> Job;
};


// A command on its way through its planner, for whoever asked for the plan, and to know which documents to save first.
struct PlanJob_T : Job_T
{
	SAssetCommand Command;
	std::shared_ptr<const CRegistryView> View;   // keeps what Context points at
	PlanContext_H Context;
	CodeReading_D Code;
	FString NoWriter;   // why nothing is planned: nobody here writes what the command is about
	AssetCommandPlan_D Plan;
};


// A command whose operation the queue makes. Its worker writes Plan and Made, each time that it is planned; the main thread
// reads them when the operation starts and when it is done.
struct FileJob_T
{
	SAssetCommand Command;
	PlanContext_H Context;   // the view and the writer are the queue's
	CodeReading_D Code;
	AssetCommandPlan_D Plan;
	std::vector<SAssetId> Made;   // what it makes or moves
	std::vector<FString> MadeFolders;
	bool bNothing = false;   // everything was as it is to be: no file is written
};


// One document of a save, until its operation has ended.
struct SaveJob_T
{
	SAssetId Document;
	FString MountPath;   // it follows the file: the main thread changes it while no worker reads it
	DocumentSave_D Save;
	hash::SContentHash Prior;   // what the file holds when the operations before it are done
};


// Whether a command of the kind takes ids or names out of the project, which somebody may still say who was not looked at.
[[nodiscard]] constexpr bool TakesIdsAway (AssetCommandKind_E Kind)
{
	return Kind == AssetCommandKind_E::Consolidate || Kind == AssetCommandKind_E::PruneAliases;
}


// A file and its meta, for the version control system.
struct FilePair_D
{
	FString MountPath;
	FString File;   // absolute
	FString Meta;   // empty: there is none
	IVcsProvider* Provider = nullptr;
};


struct CheckOutJob_T : Job_T
{
	std::vector<FilePair_D> Files;
	std::vector<SDiagnostic> Problems;
};


// An undo or a redo. The operations of its entry outlive its ticket when one of them stops halfway.
struct MoveJob_T
{
	uint64 Entry = 0u;
	bool bRedo = false;
	FString Text;                 // the entry's
	std::vector<SAssetOp> Left;   // in the order to run them
	std::vector<SAssetOp> Back;   // what turns round those that ran, in the order to run them
};


// A document that a command is about, and what the command asked of it.
struct DocumentPart_D
{
	SAssetId Id;
	FString Path;   // to name it when it is closed
	std::vector<std::shared_ptr<const DocumentRequest_D>> Requests;
	bool bDropped = false;   // its steps are gone: it was reverted or closed after them
};


// What a step of an operation is told by when the operation is told of a second time, with other steps before it.
using StepKey_D = std::tuple<EAssetOpStep, FString, FString>;


// An operation that stopped halfway, until somebody finishes it or ends it.
struct StoppedOp_D
{
	std::set<StepKey_D> Followed;   // done, and the open documents know it
	std::vector<StepKey_D> Left;
};


struct Rebuild_D
{
	SAssetId Asset;
	uint64 Ticket = 0u;   // the build service's; 0: not asked yet
};


enum class Stage_E : uint8
{
	Waiting,    // for its turn
	Planning,   // on a worker, before it can go on
	Saving,     // its documents are giving their text
	UnderWay,   // the documents, the queue or a worker have all of it
	Ended
};


// A refusal for nothing but a state that ends without anybody's doing here. Then it is about nothing any more, and goes.
struct Passing_D
{
	uint64 Ticket = 0u;
	size_t Problems = 0u;                       // of the ticket that are of this kind
	FString Why;                                // as the status line and a document have it
	MountId Mount = InvalidMountId;             // its version control system was changing the files
	std::vector<std::filesystem::path> Files;   // that another program had open
	bool bFilesFree = false;                    // a worker found that none has any more
	uint64 StaysUntil = 0u;                     // a deadline
};


// Asks whether the files of refusals are free. On a worker: a file that is held is waited for a second, and a drive may take
// longer to say anything at all.
struct HeldJob_T : Job_T
{
	std::vector<Passing_D> Refusals;
};


// As a command asks for them: whoever writes a file may let others delete it, but what it holds cannot be known meanwhile.
[[nodiscard]] bool AreFree (const std::vector<std::filesystem::path>& Files)
{
	return std::ranges::all_of(Files, [] (const std::filesystem::path& File)
	{
		return !platform::Stat(File).has_value()
			|| (platform::CanOpenForDelete(File)
				&& platform::ProbeOpenSharingReadOnly(File) != platform::EFileFailure::InUse);
	});
}


// "another program has '...' open", as the writer and HashStepFiles say it of the asset at Problem.Subject or of its meta. The
// mount path of the file; empty: Problem says something else.
[[nodiscard]] FString FindHeldFile (const SDiagnostic& Problem)
{
	for (const FStringView extension : { FStringView(), FStringView(MetaFileSuffix) })
	{
		const FString path = Problem.Subject + extension;
		if (!Problem.Subject.IsEmpty()
			&& Problem.Message == FString::Format("another program has '{}' open", unicode::ToDisplayText(path)))
		{
			return path;
		}
	}
	return {};
}


struct Ticket_T
{
	uint64 Number = 0u;
	bool bPlan = false;   // RequestPlan's, not Submit's
	Stage_E Stage = Stage_E::Waiting;
	SAssetCommand Command;
	FString Text;   // "Move 3 assets"; of an undo what it undoes
	AssetCommandOutcome_D Outcome;

	std::shared_ptr<PlanJob_T> Planned;
	std::shared_ptr<const AssetCommandPlan_D> Plan;   // a plan's, once it is made
	uint64 PlanDeadline = 0u;                         // a plan's: it is made then, whatever the registry still reads

	// What it is about on disk, as the registry spells it: a folder stands for all below it.
	std::vector<FString> Paths;
	std::unordered_set<FString> Files;   // folded: single files, of an undo that may have thousands
	std::vector<FString> Targets;        // those that it may write, for the root and the mount
	std::vector<SGuid> Guids;
	MountId Mount = InvalidMountId;
	std::unordered_set<FString> Written;   // by the operation that runs
	std::set<MountId> WrittenMounts;       // where those are; of one that is retried or ended all that it may write

	std::vector<DocumentPart_D> Documents;
	std::shared_ptr<CheckOutJob_T> CheckOut;
	std::vector<Rebuild_D> Rebuilds;
	uint32 RebuildMilliseconds = 0u;
	uint32 RebuiltAlike = 0u;   // with the bytes of the stored output
	uint32 RebuiltOther = 0u;   // with other bytes
	uint32 RebuiltFresh = 0u;   // where there was no output to compare with
	std::shared_ptr<MoveJob_T> Move;

	uint32 OpsLeft = 0u;
	std::vector<uint64> OpTickets;
	std::set<uint64> EndedOps;           // those of them that were told of
	std::vector<bool> FileSteps;         // of the operation that runs: which of its steps are a file that a person counts
	std::vector<bool> FirstMetaSteps;    // which, before the first of those, write a .meta
	std::vector<bool> MetaSteps;         // and which behind the last of them
	uint64 TellsMetasFrom = 0u;          // a timestamp, once it writes such .meta files; 0: it does not
	std::optional<uint32> StepsBefore;   // what the writer counts until it begins this one: the steps of the one before
	uint32 FilesBefore = 0u;             // of the operations before it
	bool bPartDone = false;              // a part of the operation is written, and the rest is being planned again
	bool bGivenUp = false;               // an operation of it was planned over changing files, or stopped halfway
	bool bAsksPerson = false;            // it stopped because of the version control system: its first problem says it all
	std::vector<SAssetOp> Inverses;
	Passing_D Passing;
	FString Remark;           // said after its success
	FString Done;             // said of its success in place of Text: which operation it has finished or ended
	bool bWarns = false;      // the success has left files that are not as they should be
	bool bHasEntry = false;   // in the history
};


[[nodiscard]] bool HasEnded (AssetCommandState_E State) noexcept
{
	return State != AssetCommandState_E::Queued && State != AssetCommandState_E::Running;
}


// What a kind of command needs before it can start, and who does it.
enum class Way_E : uint8
{
	Edit,   // the open documents
	Rows,   // the open table, after a plan
	Save,
	File,       // an operation that the queue makes
	Repair,     // several of them
	Journal,    // RetryOperation, AbandonOperation
	CheckOut,   // CheckOut, EditSource
	Build,      // Rebuild, RetryBuild
	Code
};


[[nodiscard]] Way_E GetWay (AssetCommandKind_E Kind)
{
	switch (Kind)
	{
		case AssetCommandKind_E::Edit: return Way_E::Edit;
		case AssetCommandKind_E::AddRow:
		case AssetCommandKind_E::RenameRow:
		case AssetCommandKind_E::DuplicateRows:
		case AssetCommandKind_E::DeleteRows:
		case AssetCommandKind_E::ImportCsv: return Way_E::Rows;
		case AssetCommandKind_E::Save: return Way_E::Save;
		case AssetCommandKind_E::SetMeta:
		case AssetCommandKind_E::Create:
		case AssetCommandKind_E::Import:
		case AssetCommandKind_E::NewFolder:
		case AssetCommandKind_E::Move:
		case AssetCommandKind_E::Duplicate:
		case AssetCommandKind_E::Delete:
		case AssetCommandKind_E::Consolidate:
		case AssetCommandKind_E::ReplaceReferences:
		case AssetCommandKind_E::RefreshReferences:
		case AssetCommandKind_E::PruneAliases:
		case AssetCommandKind_E::ExtractMaterials:
		case AssetCommandKind_E::ConfirmRename:
		case AssetCommandKind_E::ConvertTable: return Way_E::File;
		case AssetCommandKind_E::Repair: return Way_E::Repair;
		case AssetCommandKind_E::RetryOperation:
		case AssetCommandKind_E::AbandonOperation: return Way_E::Journal;
		case AssetCommandKind_E::CheckOut:
		case AssetCommandKind_E::EditSource: return Way_E::CheckOut;
		case AssetCommandKind_E::Rebuild:
		case AssetCommandKind_E::RetryBuild: return Way_E::Build;
		case AssetCommandKind_E::PinCodeUse: return Way_E::Code;
	}
	return Way_E::File;
}

// Its undo is one entry of the history.
[[nodiscard]] bool HasUndo (AssetCommandKind_E Kind)
{
	const Way_E way = GetWay(Kind);
	return way == Way_E::Edit || way == Way_E::Rows || way == Way_E::File;
}

// Whether a second plan of it, made when a part of the first one is written, is about the rest of the same. A move would find
// its asset at the new place, and an import its files there as somebody else's.
[[nodiscard]] bool CanGoOn (AssetCommandKind_E Kind) noexcept
{
	switch (Kind)
	{
		case AssetCommandKind_E::SetMeta:
		case AssetCommandKind_E::Repair:
		case AssetCommandKind_E::ReplaceReferences:
		case AssetCommandKind_E::RefreshReferences: return true;
		default: return false;
	}
}

// Whether a second plan of it refuses what the first one did: the asset is in the trash, the alias gone, the new name taken. A
// person takes that part back and gives the command again.
[[nodiscard]] bool RefusesItsPart (AssetCommandKind_E Kind) noexcept
{
	return Kind == AssetCommandKind_E::Consolidate || Kind == AssetCommandKind_E::PruneAliases
		|| Kind == AssetCommandKind_E::ConfirmRename;
}

// Whether the operations of its queue are what the ticket waits for.
[[nodiscard]] bool WritesFiles (const Ticket_T& Ticket)
{
	if (Ticket.Move != nullptr)
	{
		return false;
	}
	const Way_E way = GetWay(Ticket.Command.Kind);
	return way == Way_E::Save || way == Way_E::File || way == Way_E::Repair || way == Way_E::Journal;
}


// ---------------- Words ----------------


struct Words_D
{
	FStringView Do;   // how DescribeAssetCommand begins
	FStringView Doing;
	FStringView Done;
	FStringView Not;
};


constexpr Words_D kWords[] = {
	{ "Set", "Setting", "Set", "Not set" },
	{ "Reset", "Resetting", "Reset", "Not reset" },
	{ "Add", "Adding", "Added", "Not added" },
	{ "Remove", "Removing", "Removed", "Not removed" },
	{ "Move", "Moving", "Moved", "Not moved" },
	{ "Rename", "Renaming", "Renamed", "Not renamed" },
	{ "Duplicate", "Duplicating", "Duplicated", "Not duplicated" },
	{ "Delete", "Deleting", "Deleted", "Not deleted" },
	{ "Create", "Creating", "Created", "Not created" },
	{ "Import", "Importing", "Imported", "Not imported" },
	{ "Save", "Saving", "Saved", "Not saved" },
	// Before "Replace", which it begins with too.
	{ "Replace and delete", "Replacing and deleting", "Replaced and deleted", "Not replaced" },
	{ "Replace", "Replacing", "Replaced", "Not replaced" },
	{ "Refresh", "Refreshing", "Refreshed", "Not refreshed" },
	{ "Extract", "Extracting", "Extracted", "Not extracted" },
	{ "Confirm", "Confirming", "Confirmed", "Not confirmed" },
	{ "Convert", "Converting", "Converted", "Not converted" },
	{ "Repair", "Repairing", "Repaired", "Not repaired" },
	{ "Finish", "Finishing", "Finished", "Not finished" },
	{ "End", "Ending", "Ended", "Not ended" },
	{ "Pin", "Pinning", "Pinned", "Not pinned" },
	{ "Rebuild", "Rebuilding", "Rebuilt", "Not rebuilt" },
	{ "Build", "Building", "Building", "Not built" },
	{ "Open", "Opening", "Opened", "Not opened" },
	{ "Check out", "Checking out", "Checked out", "Not checked out" },
};


[[nodiscard]] const Words_D* FindWords (FStringView Text)
{
	const auto found = std::ranges::find_if(kWords, [Text] (const Words_D& Words)
	{
		return Text.StartsWith(Words.Do) && (Text.Len() == Words.Do.Len() || Text[Words.Do.Len()] == ' ');
	});
	return found != std::end(kWords) ? found : nullptr;
}

// "Move 3 assets" with its first word turned: "Moving 3 assets", "Moved 3 assets".
[[nodiscard]] FString Conjugate (FStringView Text, FStringView Words_D::* Form)
{
	const Words_D* const words = FindWords(Text);
	return words != nullptr ? FString::Format("{}{}", words->*Form, Text.RightChop(words->Do.Len())) : FString(Text);
}

// "Weapons.frt", as a person reads it.
[[nodiscard]] FString GetFileName (FStringView MountPath)
{
	return unicode::ToDisplayText(GetMountPathLeaf(MountPath));
}

// A problem in one line: what it is about, and what is wrong with it. Many a message names the file already.
[[nodiscard]] FString DescribeProblem (const SDiagnostic& Problem)
{
	const FString name = Problem.Subject.IsEmpty() ? FString() : GetFileName(Problem.Subject);
	return name.IsEmpty() || Problem.Message.Contains(name)
		? Problem.Message
		: FString::Format("{}: {}", name, Problem.Message);
}

// "3,000"
[[nodiscard]] FString GroupDigits (uint32 Count)
{
	FString text = FString::Format("{}", Count);
	for (uint32 at = text.Len(); at > 3u;)
	{
		at -= 3u;
		text = FString::Format("{},{}", text.View().Left(at), text.View().RightChop(at));
	}
	return text;
}

[[nodiscard]] SDiagnostic MakeRefusal (FStringView MountPath, FString Message)
{
	SDiagnostic problem;
	problem.Severity = ESeverity::Error;
	problem.Subject = FString(MountPath);
	problem.Message = std::move(Message);
	return problem;
}


// ---------------- Plans ----------------

// The files that Step writes, moves or takes away. A copy leaves its source as it is.
void ForEachWritten (const SAssetOpStep& Step, TFunctionRef<void(const FString& MountPath)> Visit)
{
	if (Step.Kind != EAssetOpStep::CopyFile)
	{
		Visit(Step.Path);
	}
	if (!Step.ToPath.IsEmpty())
	{
		Visit(Step.ToPath);
	}
}

[[nodiscard]] StepKey_D MakeKey (const SAssetOpStep& Step)
{
	return { Step.Kind, Step.Path, Step.ToPath };
}

[[nodiscard]] bool RunPlanner (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	switch (Command.Kind)
	{
		case AssetCommandKind_E::SetMeta: return PlanSetMeta(Context, Command, Out);
		case AssetCommandKind_E::Save: return PlanSave(Context, Command, Out);
		case AssetCommandKind_E::Create: return PlanCreate(Context, Command, Out);
		case AssetCommandKind_E::Import: return PlanImport(Context, Command, Out);
		case AssetCommandKind_E::NewFolder: return PlanNewFolder(Context, Command, Out);
		case AssetCommandKind_E::Move: return PlanMove(Context, Command, Out);
		case AssetCommandKind_E::Duplicate: return PlanDuplicate(Context, Command, Out);
		case AssetCommandKind_E::Delete: return PlanDelete(Context, Command, Out);
		case AssetCommandKind_E::Repair: return PlanRepair(Context, Command, Out);
		case AssetCommandKind_E::Consolidate: return PlanConsolidate(Context, Command, Out);
		case AssetCommandKind_E::ReplaceReferences: return PlanReplaceReferences(Context, Command, Out);
		case AssetCommandKind_E::RefreshReferences: return PlanRefreshReferences(Context, Command, Out);
		case AssetCommandKind_E::PruneAliases: return PlanPruneAliases(Context, Command, Out);
		case AssetCommandKind_E::ExtractMaterials: return PlanExtractMaterials(Context, Command, Out);
		case AssetCommandKind_E::ConfirmRename: return PlanConfirmRename(Context, Command, Out);
		case AssetCommandKind_E::AddRow: return PlanAddRow(Context, Command, Out);
		case AssetCommandKind_E::RenameRow: return PlanRenameRow(Context, Command, Out);
		case AssetCommandKind_E::DuplicateRows: return PlanDuplicateRows(Context, Command, Out);
		case AssetCommandKind_E::DeleteRows: return PlanDeleteRows(Context, Command, Out);
		case AssetCommandKind_E::ImportCsv: return PlanImportCsv(Context, Command, Out);
		case AssetCommandKind_E::ConvertTable: return PlanConvertTable(Context, Command, Out);

		// Nothing to show before they run.
		case AssetCommandKind_E::Edit:
		case AssetCommandKind_E::RetryOperation:
		case AssetCommandKind_E::AbandonOperation:
		case AssetCommandKind_E::PinCodeUse:
		case AssetCommandKind_E::Rebuild:
		case AssetCommandKind_E::RetryBuild:
		case AssetCommandKind_E::EditSource:
		case AssetCommandKind_E::CheckOut: return true;
	}
	Out.Refusals.push_back(
		MakeRefusal({}, FString::Format("command kind {}: not built yet", static_cast<uint32>(Command.Kind))));
	return false;
}

// On a worker. False: the command cannot run as it is, and Out has no step.
bool MakePlan (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	if (!RunPlanner(Context, Command, Out) || !Out.Refusals.empty())
	{
		// Whatever the planner left behind on its way to a no.
		Out.Op = {};
		Out.Edits.clear();
		return false;
	}
	std::unordered_set<FString> written;
	for (const SAssetOpStep& step : Out.Op.Steps)
	{
		ForEachWritten(step, [&written] (const FString& MountPath) { written.insert(MountPath); });
	}
	if (!Out.Op.Steps.empty())
	{
		written.insert(Context.DirtySpeakers.begin(), Context.DirtySpeakers.end());
	}
	for (const FString& document : Context.DirtyDocuments)
	{
		if (written.contains(document) && std::ranges::find(Out.DirtyDocuments, document) == Out.DirtyDocuments.end())
		{
			Out.DirtyDocuments.push_back(document);
		}
	}
	return true;
}

// What Op makes and moves, for the selection: the assets that keep their identity, then the new ones. bImport: a copy over
// the file of an asset that stays is one of them.
[[nodiscard]] std::vector<SAssetId> FindMade (const SAssetOp& Op, const CRegistryView& View, bool bImport)
{
	std::vector<SAssetId> made;
	std::set<SGuid> known;
	const auto add = [&] (const SGuid& Guid)
	{
		if (Guid.IsValid() && known.insert(Guid).second)
		{
			made.push_back(SAssetId { Guid, 0u });
		}
	};
	for (const SAssetOpStep& step : Op.Steps)
	{
		const bool bMoves = step.Kind == EAssetOpStep::Move;
		if (!bMoves && !(bImport && step.Kind == EAssetOpStep::CopyFile))
		{
			continue;
		}
		const std::optional<SRecordId> record = View.FindByPath(bMoves ? step.Path : step.ToPath);
		SAssetData data;
		if (record.has_value() && View.GetRecord(*record, data) && data.MountPath == (bMoves ? step.Path : step.ToPath))
		{
			add(data.Id.Guid);
		}
	}
	for (const SGuid& guid : Op.PlannedGuids)
	{
		add(guid);
	}
	return made;
}

[[nodiscard]] bool IsInAnyOf (std::span<const FString> Folders, FStringView Path)
{
	return std::ranges::any_of(
		Folders, [Path] (const FString& Folder) { return IsMountPathAtOrBelow(Path, Folder, false); });
}

// The folders that Op makes, without those in them.
[[nodiscard]] std::vector<FString> FindMadeFolders (const SAssetOp& Op)
{
	std::vector<FString> made;
	for (const SAssetOpStep& step : Op.Steps)
	{
		if (step.Kind == EAssetOpStep::MakeFolder && !IsInAnyOf(made, step.Path))
		{
			made.push_back(step.Path);
		}
	}
	return made;
}

/**
 * What takes ids or names away asks the source files as they are now, and not the table: a file that was saved a moment ago may
 * name what would go. One that cannot be read may, too, and then nothing goes. On a worker, with the view in Context.
 */
void ReadCodeNow (const SAssetCommand& Command, const CodeReading_D& Code, PlanContext_H& Context)
{
	if (TakesIdsAway(Command.Kind))
	{
		Context.CodeUses = ReadCodeUses(Code, *Context.View);
	}
}

// The Make of a command's operation.
bool MakeFileOp (
	FileJob_T& Job,
	const CAssetWriter& Writer,
	const CRegistryView& View,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems)
{
	Job.Context.View = &View;
	Job.Context.Mounts = Writer.GetMounts();
	Job.Context.Writer = &Writer;
	Job.Plan = {};
	ReadCodeNow(Job.Command, Job.Code, Job.Context);
	bool bPlanned = MakePlan(Job.Context, Job.Command, Job.Plan);
	// An id that leaves a meta, or goes with it, has to be in the id ledger first: a ledger that cannot be written stops the
	// command.
	if (bPlanned && !Job.Plan.Op.Steps.empty() && TakesIdsAway(Job.Command.Kind))
	{
		bPlanned = KeepRetiredIds(Job.Context, Job.Command, Job.Plan.Refusals);
	}
	Job.Context.View = nullptr;
	Job.Context.Writer = nullptr;
	if (!bPlanned)
	{
		OutProblems = Job.Plan.Refusals;
		const auto waits = [&Job] (const PlanChoice_D& Choice)
		{
			// Of an import the files whose places are free wait for nobody.
			return Choice.bSelected
				&& (Job.Command.Kind != AssetCommandKind_E::Import || !Choice.Refusal.IsEmpty()
					|| (!Choice.Candidates.empty()
						&& std::ranges::any_of(Job.Command.Items, [&Choice] (const AssetCommandItem_D& Item)
			{
				return Item.From == Choice.Subject && Item.OnTaken == OnTaken_E::Ask;
			})));
		};
		// A line that cannot be done stands in the way more than one that only waits for its answer.
		const std::vector<PlanChoice_D>& choices = Job.Plan.Choices;
		auto line = std::ranges::find_if(
			choices, [&waits] (const PlanChoice_D& Choice) { return waits(Choice) && !Choice.Refusal.IsEmpty(); });
		line = line == choices.end() ? std::ranges::find_if(choices, waits) : line;
		if (OutProblems.empty() && line != choices.end())
		{
			const FString subject = unicode::ToDisplayText(line->Subject);
			// The refusal of an import names its file.
			OutProblems.push_back(MakeRefusal(
				{},
				line->Refusal.IsEmpty() ? FString::Format("nobody has said yet what is to become of '{}'", subject)
					: Job.Command.Kind == AssetCommandKind_E::Import ? line->Refusal
					: FString::Format("'{}': {}", subject, line->Refusal)));
		}
		if (OutProblems.empty())
		{
			OutProblems.push_back(MakeRefusal({}, "it cannot be done as it is"));
		}
		return false;
	}
	OutOp = std::move(Job.Plan.Op);
	Job.bNothing = OutOp.Steps.empty();
	Job.Made = FindMade(OutOp, View, Job.Command.Kind == AssetCommandKind_E::Import);
	Job.MadeFolders = FindMadeFolders(OutOp);
	return HashStepFiles(OutOp, *Writer.GetMounts(), &View, OutProblems);
}

// What an operation leaves of the files that it writes: what each holds, or, not valid, that it is gone.
[[nodiscard]] std::map<FString, hash::SContentHash> FindResults (const SAssetOp& Op)
{
	std::map<FString, hash::SContentHash> results;
	for (const SAssetOpStep& step : Op.Steps)
	{
		switch (step.Kind)
		{
			case EAssetOpStep::WriteFile:
				results[step.Path] = hash::HashContent(std::span<const uint8>(step.Bytes));
				break;
			case EAssetOpStep::CopyFile: results[step.ToPath] = step.Hash; break;
			case EAssetOpStep::Move:
				results[step.Path] = {};
				results[step.ToPath] = step.Hash;
				break;
			case EAssetOpStep::Trash: results[step.Path] = {}; break;
			case EAssetOpStep::MakeFolder:
			case EAssetOpStep::RemoveEmptyFolder: break;
		}
	}
	return results;
}

/**
 * The Check of a redo that takes ids away: Again, which is what the command did the first time, has to be what it would do
 * now. By now somebody may say an id that nobody said then.
 */
bool CheckRedo (
	FileJob_T& Job,
	const SAssetOp& Again,
	const CAssetWriter& Writer,
	const CRegistryView& View,
	std::vector<SDiagnostic>& OutProblems)
{
	SAssetOp now;
	if (!MakeFileOp(Job, Writer, View, now, OutProblems))
	{
		return false;
	}
	if (FindResults(now) != FindResults(Again))
	{
		OutProblems.push_back(MakeRefusal({}, "it would do something else by now: run the command again instead"));
		return false;
	}
	return true;
}

// Checks out Files, and adds the half of a pair that the version control system does not have. On a worker.
void CheckOutFiles (CheckOutJob_T& Job)
{
	std::map<IVcsProvider*, std::vector<const FilePair_D*>> byProvider;
	for (const FilePair_D& pair : Job.Files)
	{
		byProvider[pair.Provider].push_back(&pair);
	}
	for (const auto& [provider, pairs] : byProvider)
	{
		std::vector<FString> files;
		for (const FilePair_D* pair : pairs)
		{
			files.push_back(pair->File);
			if (!pair->Meta.IsEmpty())
			{
				files.push_back(pair->Meta);
			}
		}
		const auto refuse = [&] (const SVcsResult& Result)
		{
			if (Result.Error != EVcsError::None)
			{
				FString message = Result.Message;
				for (const FilePair_D* pair : pairs)
				{
					// The meta's path begins with it.
					message =
						message.Replace(unicode::ToDisplayText(pair->File), unicode::ToDisplayText(pair->MountPath));
				}
				Job.Problems.push_back(
					MakeRefusal(pairs.size() == 1u ? pairs.front()->MountPath : FString(), std::move(message)));
			}
			return Result.Error != EVcsError::None;
		};
		std::vector<SVcsStatus> status;
		if (refuse(provider->CheckOut(files)) || refuse(provider->StatusOf(files, status))
			|| status.size() != files.size())
		{
			continue;
		}
		std::vector<FString> untracked;
		size_t next = 0u;
		for (const FilePair_D* pair : pairs)
		{
			const bool bFile = status[next++].State != EVcsState::Untracked;
			if (pair->Meta.IsEmpty())
			{
				continue;
			}
			const bool bMeta = status[next++].State != EVcsState::Untracked;
			if (bFile != bMeta)
			{
				untracked.push_back(bFile ? pair->Meta : pair->File);
			}
		}
		if (!untracked.empty())
		{
			(void)refuse(provider->Add(untracked));
		}
	}
}
}


struct AssetCommands_T::Impl_T final : DocumentCommands_I
{
	explicit Impl_T (const AssetCommandsDesc_D& InDesc)
		: Desc(InDesc)
		, CancelGroup(InDesc.WorkerPool->CreateCancelGroup())
	{
		if (Desc.Documents != nullptr)
		{
			Desc.Documents->SetCommands(this);
		}
		FString finished;
		for (const FString& one : Desc.Repairs != nullptr ? Desc.Repairs->GetFinishedAtStart() : std::vector<FString>())
		{
			finished.AppendFormat("{}{}", finished.IsEmpty() ? "" : "; ", one);
		}
		if (!finished.IsEmpty())
		{
			Status.Text = FString::Format("Finished what was interrupted: {}.", finished);
			Status.bOfStart = true;
			Status.bWarns = !Desc.Repairs->GetLeftAtStart().empty();
		}
		else if (Desc.Repairs != nullptr && !Desc.Repairs->GetLeftAtStart().empty())
		{
			// Nothing was finished, and undo folders of earlier operations have files that are nowhere else.
			const std::vector<SDiagnostic>& left = Desc.Repairs->GetLeftAtStart();
			Status.Text = FString::Format(
				"{}{}.", left.front().Message,
				left.size() == 1u ? FString()
					: left.size() == 2u ? FString(". Another folder stays too")
					: FString::Format(". {} other folders stay too", left.size() - 1u));
			Status.bOfStart = true;
			Status.bWarns = true;
		}
	}

	void CheckOwnerThread () const { frt_assert(bQuiesced || Desc.WorkerPool->IsOwnerThread()); }

	// ---- Tickets ----

	[[nodiscard]] Ticket_T* Find (uint64 Number)
	{
		const auto found = std::ranges::find(Tickets, Number, &Ticket_T::Number);
		return found != Tickets.end() ? &*found : nullptr;
	}

	// The ticket that still waits for something, for the answers that may come after its end.
	[[nodiscard]] Ticket_T* FindOpen (uint64 Number)
	{
		Ticket_T* const ticket = Find(Number);
		return ticket != nullptr && ticket->Stage != Stage_E::Ended ? ticket : nullptr;
	}

	Ticket_T& AddTicket (bool bPlan, SAssetCommand Command)
	{
		// The oldest that has ended goes. One that has not is never forgotten, however many came after it.
		while (Tickets.size() >= kMaxOutcomes)
		{
			const auto oldest = std::ranges::find(Tickets, Stage_E::Ended, &Ticket_T::Stage);
			if (oldest == Tickets.end())
			{
				break;
			}
			Tickets.erase(oldest);
		}
		Ticket_T& ticket = Tickets.emplace_back();
		ticket.Number = ++LastTicket;
		ticket.bPlan = bPlan;
		ticket.Command = std::move(Command);
		if (bQuiesced)
		{
			GiveUp(ticket);
		}
		return ticket;
	}

	static void AddProblem (Ticket_T& Ticket, FStringView MountPath, FStringView Message)
	{
		Ticket.Outcome.Problems.push_back(MakeRefusal(MountPath, FString(Message)));
	}

	// Mount's version control system is changing the files, which Message says.
	static void AddHeld (Ticket_T& Ticket, MountId Mount, FStringView MountPath, FStringView Message)
	{
		AddProblem(Ticket, MountPath, Message);
		NoteHeld(Ticket, Mount, Message);
	}

	static void NoteHeld (Ticket_T& Ticket, MountId Mount, FStringView Message)
	{
		Ticket.Passing.Mount = Mount;
		Ticket.Passing.Why = FString(Message);
		++Ticket.Passing.Problems;
	}

	// Holder, a command before Ticket, has what is at MountPath. The line tells of Holder until that has ended, and of this
	// after it: there is nothing to wait for.
	static void AddHeldBy (Ticket_T& Ticket, const Ticket_T& Holder, FStringView MountPath)
	{
		Ticket.Passing.Why = DescribeHolder(Holder);
		++Ticket.Passing.Problems;
		AddProblem(Ticket, MountPath, Ticket.Passing.Why);
	}

	// Ticket names every file that it is about, for its words, for IsTouched and for the mount that it writes.
	void Describe (Ticket_T& Ticket) const
	{
		const std::shared_ptr<const CRegistryView> view = Desc.Registry->Acquire();
		SAssetCommand named = Ticket.Command;
		const bool bFromDisk = named.Kind == AssetCommandKind_E::Import || named.Kind == AssetCommandKind_E::ImportCsv;
		// Here From is no name of the asset: it is a file that refers to it, or the alias that goes.
		const bool bOtherFrom =
			named.Kind == AssetCommandKind_E::ReplaceReferences || named.Kind == AssetCommandKind_E::PruneAliases;
		// They write the asset's meta, whatever they name of it.
		const bool bWritesMeta = named.Kind == AssetCommandKind_E::PruneAliases
			|| named.Kind == AssetCommandKind_E::ExtractMaterials || named.Kind == AssetCommandKind_E::ConfirmRename;
		for (AssetCommandItem_D& item : named.Items)
		{
			SAssetData data;
			SAssetData owner;
			const std::optional<SRecordId> record =
				view != nullptr && item.Asset.IsValid() ? view->Find(item.Asset) : std::nullopt;
			if (record.has_value() && view->GetRecord(*record, data) && view->GetRecord(view->GetOwner(*record), owner))
			{
				Ticket.Guids.push_back(owner.Id.Guid);
				Ticket.Paths.push_back(owner.MountPath);
				if (item.From.IsEmpty() && !bOtherFrom)
				{
					item.From = item.Asset.SubId != 0u ? data.Name : owner.MountPath;
				}
				if (bWritesMeta)
				{
					Ticket.Targets.push_back(owner.MountPath);
				}
			}
			else if (item.Asset.IsValid())
			{
				Ticket.Guids.push_back(item.Asset.Guid);
			}
			else if (!bFromDisk && IsWellFormedMountPath(item.From))
			{
				Ticket.Paths.push_back(item.From);
			}
			if (IsWellFormedMountPath(item.To))
			{
				Ticket.Paths.push_back(item.To);
			}
			// A copy changes nothing of what it copies.
			const bool bCopies = named.Kind == AssetCommandKind_E::Duplicate && !item.To.IsEmpty();
			if (!bCopies && IsWellFormedMountPath(item.From))
			{
				Ticket.Targets.push_back(item.From);
			}
			if (IsWellFormedMountPath(item.To))
			{
				Ticket.Targets.push_back(item.To);
			}
		}
		for (const SLifecycleAction& action : named.Repairs)
		{
			Ticket.Paths.push_back(action.Path);
			Ticket.Targets.push_back(action.Path);
		}
		if (named.Kind == AssetCommandKind_E::ReplaceReferences && view != nullptr)
		{
			Ticket.Targets = FindReferrer(*view, Ticket.Command);
		}
		Ticket.Text = DescribeAssetCommand(named);
		Ticket.Mount = FindMount(Ticket.Targets.empty() ? FStringView("/Project") : Ticket.Targets.front().View());
	}

	// What a replacement writes is what refers to the asset, which may lie in another root than the asset: the first file that
	// the command names. Else the first that the registry has, of those that this process can write before the others, and of
	// those the project's before the engine's. The plan names those that lie elsewhere.
	[[nodiscard]] std::vector<FString> FindReferrer (const CRegistryView& View, const SAssetCommand& Command) const
	{
		std::vector<FString> files;
		const auto rank = [this] (const FString& File)
		{
			const SMount* const mount = FindMountOf(File);
			const bool bWritten =
				mount != nullptr && Desc.Repairs != nullptr && Desc.Repairs->GetWriterOf(mount->Id) != nullptr;
			const SMount* const project = Desc.Registry->GetMounts().Find("Project");
			const bool bProject = mount != nullptr && project != nullptr && mount->OwnerRoot == project->OwnerRoot;
			return std::tuple(!bWritten, !bProject, File.View());
		};
		for (const AssetCommandItem_D& item : Command.Items)
		{
			if (FindMountOf(item.From) != nullptr)
			{
				return { item.From };   // of a table one line, too
			}
			const auto add = [&] (const SDependencyView& Edge)
			{
				SAssetData data;
				// What the asset's own file says of it as a whole is not replaced.
				if (View.GetRecord(View.GetOwner(Edge.From), data)
					&& (!item.Asset.IsMainAsset() || data.Id.Guid != item.Asset.Guid))
				{
					files.push_back(data.MountPath);
				}
			};
			if (const std::optional<SRecordId> record = View.Find(item.Asset))
			{
				View.ForEachReferencer(*record, {}, {}, add);
			}
			else
			{
				View.ForEachRecord([&] (SRecordId Record)
				{
					View.ForEachDependency(Record, {}, {}, [&] (const SDependencyView& Edge)
					{
						if (Edge.bGuidTarget && Edge.TargetId.Guid == item.Asset.Guid)
						{
							add(Edge);
						}
					});
				});
			}
		}
		const auto first = std::ranges::min_element(files, {}, rank);
		return first != files.end() ? std::vector<FString> { *first } : std::vector<FString>();
	}

	[[nodiscard]] const SMount* FindMountOf (FStringView MountPath) const
	{
		return Desc.Registry->GetMounts().Find(GetMountNameOf(MountPath));
	}

	[[nodiscard]] MountId FindMount (FStringView MountPath) const
	{
		const SMount* const mount = FindMountOf(MountPath);
		return mount != nullptr ? mount->Id : MountId { 0 };   // the engine's, which every process has
	}

	// Why Ticket cannot even begin: what a person can be told at once.
	void CheckFiles (Ticket_T& Ticket) const
	{
		if (Desc.Repairs == nullptr)
		{
			AddProblem(Ticket, {}, "this process writes no files");
			return;
		}
		const SMount* const first = Ticket.Targets.empty() ? nullptr : FindMountOf(Ticket.Targets.front());
		const AssetCommandKind_E kind = Ticket.Command.Kind;
		// Each file of a save and each repair is an operation of its own. What refers to an asset may lie in another root than
		// the asset, and only the plan knows it.
		const bool bInOneRoot = kind != AssetCommandKind_E::Save && kind != AssetCommandKind_E::Repair
			&& kind != AssetCommandKind_E::Consolidate && kind != AssetCommandKind_E::ReplaceReferences;
		for (const FString& path : Ticket.Targets)
		{
			const SMount* const mount = FindMountOf(path);
			if (mount == nullptr)
			{
				AddProblem(Ticket, path, FString::Format("'{}' is in no mount", unicode::ToDisplayText(path)));
				return;
			}
			// Where it is not known yet, the queue finds out before the operation starts.
			const FString refusal = Desc.Repairs->GetRewriteRefusal(mount->Id).value_or(FString());
			if (!refusal.IsEmpty())
			{
				AddHeld(Ticket, mount->Id, {}, refusal);
				return;
			}
			if (!bInOneRoot || mount->OwnerRoot == first->OwnerRoot)
			{
				continue;
			}
			const auto lies = [&path] (const AssetCommandItem_D& Item) { return Item.To == path; };
			const bool bLeaves = kind == AssetCommandKind_E::Move && std::ranges::any_of(Ticket.Command.Items, lies);
			AddProblem(
				Ticket, {},
				bLeaves
					? DescribeForeignMove(first->GetRootMountPath(), mount->GetRootMountPath())
					: FString("These files are in engine and project: do it in two steps"));
			return;
		}
	}

	/**
	 * Why nothing is checked out, opened or written in the source code now: a version control system is changing the files, and
	 * would find them in its way. Asked when the command comes and again when it starts, as the queue does for an operation.
	 */
	void CheckRewrites (Ticket_T& Ticket) const
	{
		MountId mount = InvalidMountId;
		// Not known when the command comes: it is when the command starts (CanStart).
		const FString refusal = GetRewriteRefusal(Ticket, mount).value_or(FString());
		if (!refusal.IsEmpty())
		{
			AddHeld(Ticket, mount, {}, refusal);
		}
	}

	// CheckRewrites' reason, of OutMount. Empty: there is none. nullopt: it is not known yet, and Ticket waits for that.
	[[nodiscard]] std::optional<FString> GetRewriteRefusal (const Ticket_T& Ticket, MountId& OutMount) const
	{
		const Way_E way = GetWay(Ticket.Command.Kind);
		std::optional<FString> refusal = FString();
		if (Desc.Repairs == nullptr || (way != Way_E::CheckOut && way != Way_E::Code))
		{
			return refusal;
		}
		for (const SMount& mount : Desc.Registry->GetMounts().GetMounts())
		{
			// The places in the code come from a scan of all of it.
			const bool bConcerned = way == Way_E::Code
				|| std::ranges::any_of(Ticket.Paths, [&] (const FString& Path) { return FindMountOf(Path) == &mount; });
			std::optional<FString> one = bConcerned ? Desc.Repairs->GetRewriteRefusal(mount.Id) : FString();
			if (one.has_value() && !one->IsEmpty())
			{
				OutMount = mount.Id;
				return one;
			}
			if (!one.has_value())
			{
				refusal.reset();
			}
		}
		return refusal;
	}

	// The unsaved documents among the files that a command takes along or replaces. The operation asks again when it starts.
	void CheckUnsaved (Ticket_T& Ticket) const
	{
		const AssetCommandKind_E kind = Ticket.Command.Kind;
		const bool bAsks = kind == AssetCommandKind_E::Move || kind == AssetCommandKind_E::Delete;
		if (!bAsks || Ticket.Command.Options.bSaveDirty || Desc.Documents == nullptr)
		{
			return;
		}
		for (const CDataDocument* document : Desc.Documents->GetDocuments())
		{
			if (IsUnsaved(*document) && IsAbout(Ticket, document->GetId(), document->GetMountPath())
				&& !IsBeingSaved(document->GetId()))
			{
				AddProblem(Ticket, document->GetMountPath(), kUnsaved);
			}
		}
	}

	[[nodiscard]] bool IsUnsaved (const CDataDocument& Document) const
	{
		return Document.IsDirty() || Desc.Documents->HasPendingEdit(Document.GetId());
	}

	// A save of it was submitted, and has not ended.
	[[nodiscard]] bool IsBeingSaved (const SAssetId& Document) const
	{
		return std::ranges::any_of(Tickets, [&Document] (const Ticket_T& Ticket)
		{
			return !Ticket.bPlan && Ticket.Stage != Stage_E::Ended && Ticket.Command.Kind == AssetCommandKind_E::Save
				&& (Ticket.Command.Items.empty()
					|| std::ranges::find(Ticket.Guids, Document.Guid) != Ticket.Guids.end());
		});
	}

	// Asset or MountPath is one of the things that Ticket names, or lies below one.
	[[nodiscard]] static bool IsAbout (const Ticket_T& Ticket, const SAssetId& Asset, FStringView MountPath)
	{
		if (Asset.IsValid() && std::ranges::find(Ticket.Guids, Asset.Guid) != Ticket.Guids.end())
		{
			return true;
		}
		return !MountPath.IsEmpty()
			&& (Ticket.Written.contains(FString(MountPath))
				|| (!Ticket.Files.empty() && Ticket.Files.contains(FString(MountPath).FoldCase()))
				|| std::ranges::any_of(
					Ticket.Paths,
					[MountPath] (const FString& Path) { return IsMountPathAtOrBelow(MountPath, Path, true); }));
	}

	// The command, or the undo of one, that is to move, delete or write a file: the first of the tickets before Before; null:
	// none.
	[[nodiscard]] const Ticket_T* FindHolder (const SAssetId& Asset, FStringView MountPath, uint64 Before = ~0ull) const
	{
		const auto holds = [&] (const Ticket_T& Ticket)
		{
			if (Ticket.bPlan || Ticket.Stage == Stage_E::Ended || Ticket.Number >= Before)
			{
				return false;
			}
			const Way_E way = GetWay(Ticket.Command.Kind);
			const bool bHolds = Ticket.Move != nullptr || way == Way_E::File || way == Way_E::Repair;
			return bHolds && IsAbout(Ticket, Asset, MountPath);
		};
		const auto found = std::ranges::find_if(Tickets, holds);
		return found != Tickets.end() ? &*found : nullptr;
	}

	// ---- The order ----

	uint64 TakeCommand (SAssetCommand Command)
	{
		Ticket_T& ticket = AddTicket(false, std::move(Command));
		if (bQuiesced)
		{
			return ticket.Number;
		}
		const AssetCommandKind_E kind = ticket.Command.Kind;
		const Way_E way = GetWay(kind);
		if (!enum_::IsValid(kind))
		{
			AddProblem(ticket, {}, FString::Format("command kind {}: not built yet", static_cast<uint32>(kind)));
		}
		else if (way == Way_E::Edit)
		{
			DescribeEdit(ticket);
		}
		else
		{
			if (kind == AssetCommandKind_E::Save && ticket.Command.Items.empty())
			{
				AddUnsaved(ticket.Command);
			}
			Describe(ticket);
			if (ticket.Command.Items.empty() && ticket.Command.Repairs.empty() && kind != AssetCommandKind_E::Save)
			{
				AddProblem(ticket, {}, "it names no asset");
			}
			else if (way == Way_E::File || way == Way_E::Repair
				|| (way == Way_E::Save && !ticket.Command.Items.empty()))
			{
				CheckFiles(ticket);
				CheckUnsaved(ticket);
			}
			CheckRewrites(ticket);
		}
		if (!ticket.Outcome.Problems.empty())
		{
			End(ticket);
			return ticket.Number;
		}
		// One of a file's path is among them too, which nobody has as a folder.
		for (const AssetCommandItem_D& item : ticket.Command.Items)
		{
			if (kind == AssetCommandKind_E::Move && !item.Asset.IsValid())
			{
				ticket.Outcome.Moved.push_back({ item.From, item.To });
			}
		}
		if (HasUndo(kind))
		{
			HistoryEntry_D entry;
			entry.Ticket = ticket.Number;
			entry.Text = ticket.Text;
			entry.bPending = true;
			entry.Moved = ticket.Outcome.Moved;
			entry.SelectionBefore = TakeSelection();
			ticket.bHasEntry = true;
			History.Add(std::move(entry));
		}
		StartWaiting();
		return ticket.Number;
	}

	virtual void Submit (SAssetCommand Command) override { (void)TakeCommand(std::move(Command)); }


	// What the tickets before the one that is looked at leave it to wait for.
	struct Before_D
	{
		bool bMove = false;       // an undo or a redo that has not ended
		bool bWaiting = false;    // a command that has not begun
		bool bRows = false;       // a plan that changes an open table
		bool bUnsent = false;     // a command that has operations to submit yet
		bool bFiles = false;      // one whose operations have not ended
		bool bCheckOut = false;   // a check-out, whose files somebody opens next


		void Add (const Ticket_T& Ticket)
		{
			const Way_E way = GetWay(Ticket.Command.Kind);
			bWaiting = bWaiting || Ticket.Stage == Stage_E::Waiting;
			bMove = bMove || Ticket.Move != nullptr;
			if (Ticket.Move != nullptr)
			{
				return;
			}
			bRows = bRows || way == Way_E::Rows;
			bCheckOut = bCheckOut || way == Way_E::CheckOut;
			if (WritesFiles(Ticket))
			{
				bFiles = true;
				bUnsent = bUnsent || Ticket.Stage != Stage_E::UnderWay;
			}
		}
	};


	[[nodiscard]] bool CanStart (const Ticket_T& Ticket, const Before_D& Before) const
	{
		if (Ticket.Move != nullptr)
		{
			const HistoryEntry_D* const entry = History.Find(Ticket.Move->Entry);
			return !Before.bMove && !Before.bWaiting && !Before.bUnsent && !Before.bRows
				&& (entry == nullptr || !entry->bPending);
		}
		if (Before.bMove)
		{
			return false;
		}
		switch (GetWay(Ticket.Command.Kind))
		{
			case Way_E::Edit:
			case Way_E::Save: return !Before.bRows;
			case Way_E::Rows:
			{
				// The plan is made over the table as it is once the edits before it are in it.
				return !Before.bRows && CanPlan() && !std::ranges::any_of(Ticket.Guids, [this] (const SGuid& Guid)
				{
					return Desc.Documents != nullptr && Desc.Documents->HasPending(SAssetId { Guid, 0u });
				});
			}
			case Way_E::File:
			case Way_E::Repair:
			case Way_E::Journal:
			{
				// The queue makes a plan when its turn has come. The one that says what to save first is made here, over what the
				// operations before it leave.
				const bool bNeedsPlan = Ticket.Command.Options.bSaveDirty;
				return !Before.bUnsent && !Before.bCheckOut
					&& (!bNeedsPlan || (!Before.bFiles && CanPlan() && !WaitsForCommit(Ticket)));
			}
			case Way_E::CheckOut:
			case Way_E::Code:
			{
				return !Before.bFiles && !Before.bCheckOut && !Before.bRows && CanPlan() && !WaitsForVcs(Ticket);
			}
			case Way_E::Build: return !Before.bFiles && !Before.bCheckOut && !Before.bRows;
		}
		return true;
	}

	// It is not known yet whether the VCS is changing the files that Ticket is about.
	[[nodiscard]] bool WaitsForVcs (const Ticket_T& Ticket) const
	{
		MountId mount = InvalidMountId;
		return Ticket.Stage == Stage_E::Waiting && !GetRewriteRefusal(Ticket, mount).has_value();
	}

	// The plan that says what Ticket saves first would not know yet what the operations before it wrote.
	[[nodiscard]] bool WaitsForCommit (const Ticket_T& Ticket) const
	{
		return Ticket.Stage == Stage_E::Waiting && GetWay(Ticket.Command.Kind) == Way_E::File
			&& Ticket.Command.Options.bSaveDirty && Desc.Repairs != nullptr && !Desc.Repairs->HasRegistryCaughtUp();
	}

	// Starts what can start, in order. True: something did.
	bool StartWaiting ()
	{
		bool bMoved = false;
		Before_D before;
		for (Ticket_T& ticket : Tickets)
		{
			if (ticket.Stage == Stage_E::Ended)
			{
				continue;
			}
			if (ticket.bPlan)
			{
				if (ticket.Stage == Stage_E::Waiting && CanPlan() && !WaitsForRegistry(ticket))
				{
					bMoved = true;
					StartPlan(ticket);
				}
				continue;
			}
			if (ticket.Stage == Stage_E::Waiting && CanStart(ticket, before))
			{
				bMoved = true;
				Begin(ticket);
			}
			if (ticket.Stage == Stage_E::Saving && !before.bUnsent && !before.bCheckOut)
			{
				bMoved = SendSaves(ticket) || bMoved;
			}
			if (ticket.Stage != Stage_E::Ended)
			{
				before.Add(ticket);
			}
		}
		return bMoved;
	}

	void Begin (Ticket_T& Ticket)
	{
		if (Ticket.Move != nullptr)
		{
			BeginMove(Ticket);
			return;
		}
		CheckRewrites(Ticket);
		if (!Ticket.Outcome.Problems.empty())
		{
			End(Ticket);
			return;
		}
		switch (GetWay(Ticket.Command.Kind))
		{
			case Way_E::Edit: BeginEdit(Ticket); return;
			case Way_E::Rows: StartPlan(Ticket); return;
			case Way_E::Save:
			{
				std::vector<SAssetId> documents;
				for (const AssetCommandItem_D& item : Ticket.Command.Items)
				{
					documents.push_back(item.Asset);
				}
				BeginSaves(Ticket, documents);
				return;
			}
			case Way_E::File:
				if (Ticket.Command.Options.bSaveDirty)
				{
					StartPlan(Ticket);
					return;
				}
				SendFileOp(Ticket);
				return;
			case Way_E::Repair: SendRepairs(Ticket); return;
			case Way_E::Journal: SendJournalOp(Ticket); return;
			case Way_E::CheckOut: BeginCheckOut(Ticket); return;
			case Way_E::Build: BeginBuilds(Ticket); return;
			case Way_E::Code: PinCode(Ticket); return;
		}
	}

	// ---- Plans ----

	// The writers are made anew once every version control provider has settled: until then a worker must not read one.
	[[nodiscard]] bool CanPlan () const { return Desc.Repairs == nullptr || Desc.Repairs->AreProvidersSettled(); }

	/**
	 * A plan about files says who uses them, and a file that was written a moment ago has a record before what it names is
	 * known again. An operation waits for that in its queue; a plan that somebody asked for waits here, for a while: during a
	 * big import the registry reads for long what has nothing to do with it, and who shows a plan asks again when it moves on.
	 */
	[[nodiscard]] bool WaitsForRegistry (const Ticket_T& Ticket) const
	{
		if (!Ticket.bPlan || Ticket.Stage != Stage_E::Waiting || GetWay(Ticket.Command.Kind) != Way_E::File)
		{
			return false;
		}
		switch (Desc.Registry->GetScanState())
		{
			case EScanState::LoadingSnapshots:
			case EScanState::Scanning: return true;
			case EScanState::Ready: return !Desc.Registry->IsIdle() && platform::ReadTimestamp() < Ticket.PlanDeadline;
			case EScanState::NotStarted:
			case EScanState::ShutDown: break;
		}
		return false;
	}

	void StartPlan (Ticket_T& Ticket)
	{
		Ticket.Stage = Stage_E::Planning;
		auto job = std::make_shared<PlanJob_T>();
		job->Command = Ticket.Command;
		job->View = Desc.Registry->Acquire();
		job->Context = MakeContext(Ticket.Command);
		job->Code = Desc.CodeUses != nullptr ? Desc.CodeUses->GetReading() : CodeReading_D {};
		job->Context.View = job->View.get();
		job->Context.Writer = Desc.Repairs != nullptr ? Desc.Repairs->GetWriterOf(Ticket.Mount) : nullptr;
		if (job->Context.Writer == nullptr && GetWay(Ticket.Command.Kind) == Way_E::File)
		{
			job->NoWriter = DescribeNoWriter(Ticket);
		}
		Ticket.Planned = job;
		Desc.WorkerPool->Submit(
			jobs::EWorkPriority::High, CancelGroup, [guard = FinishGuard_T(job), planned = job.get()] ()
		{
			if (planned->View == nullptr)
			{
				planned->Plan.Refusals.push_back(MakeRefusal({}, "the assets are still being read"));
			}
			else if (!planned->NoWriter.IsEmpty())
			{
				planned->Plan.Refusals.push_back(MakeRefusal({}, planned->NoWriter));
			}
			else
			{
				ReadCodeNow(planned->Command, planned->Code, planned->Context);
				(void)MakePlan(planned->Context, planned->Command, planned->Plan);
			}
			planned->bRan.store(true, std::memory_order_release);
		});
	}

	// Why no plan is made where nothing is written, and what can be done with the files there all the same.
	[[nodiscard]] FString DescribeNoWriter (const Ticket_T& Ticket) const
	{
		if (Desc.Repairs == nullptr)
		{
			return "this process writes no files";
		}
		const SMount* const mount = Desc.Registry->GetMounts().Find(Ticket.Mount);
		const SMount* const project = Desc.Registry->GetMounts().Find("Project");
		const bool bProjectIsWritten =
			project != nullptr && project != mount && Desc.Repairs->GetWriterOf(project->Id) != nullptr;
		if (Ticket.Command.Kind == AssetCommandKind_E::Move && mount != nullptr)
		{
			for (const AssetCommandItem_D& item : Ticket.Command.Items)
			{
				const SMount* const to = FindMountOf(item.To);
				if (to != nullptr && to->OwnerRoot != mount->OwnerRoot)
				{
					return DescribeForeignMove(mount->GetRootMountPath(), to->GetRootMountPath());
				}
			}
		}
		FString reason = Desc.Repairs->GetNoWriterReason(Ticket.Mount);
		if (Ticket.Command.Kind == AssetCommandKind_E::Duplicate && bProjectIsWritten)
		{
			reason += ". A copy can go to /Project";
		}
		return reason;
	}

	[[nodiscard]] static FString DescribeForeignMove (FStringView From, FStringView To)
	{
		return FString::Format("an asset cannot be moved from {} to {}: duplicate it there", From, To);
	}

	// All of a planner's context but the view and the writer, which the queue gives as they are at an operation's turn.
	[[nodiscard]] PlanContext_H MakeContext (const SAssetCommand& Command) const
	{
		PlanContext_H context;
		context.Mounts = &Desc.Registry->GetMounts();
		context.Rules = &Desc.Registry->GetRules();
		if (Desc.CodeUses != nullptr && !TakesIdsAway(Command.Kind))   // else ReadCodeNow has them
		{
			context.CodeUses = Desc.CodeUses->GetSnapshot();
		}
		if (Desc.Documents == nullptr)
		{
			return context;
		}
		const std::shared_ptr<const CRegistryView> view = Desc.Registry->Acquire();
		for (const CDataDocument* document : Desc.Documents->GetDocuments())
		{
			if (IsUnsaved(*document))
			{
				context.DirtyDocuments.push_back(document->GetMountPath());
				if (MaySayWhatGoes(*view, Command, document->GetTree()))
				{
					context.DirtySpeakers.push_back(document->GetMountPath());
				}
			}
		}
		if (!Command.Items.empty())
		{
			// The rows of one command lie in one table.
			const CDataDocument* const document = Desc.Documents->Find(Command.Items.front().Asset);
			if (document != nullptr && document->IsTable())
			{
				context.Document = document->TakeSnapshot();
			}
		}
		return context;
	}

	// A plan is made: for whoever asked for it, or for a command that goes on with it.
	void TakePlan (Ticket_T& Ticket)
	{
		const std::shared_ptr<PlanJob_T> job = std::move(Ticket.Planned);
		if (!job->bRan.load(std::memory_order_acquire))
		{
			Ticket.Stage = Stage_E::Waiting;   // dropped by a drain before it ran
			return;
		}
		AssetCommandPlan_D& plan = job->Plan;
		Ticket.Outcome.Problems = plan.Refusals;
		if (Ticket.bPlan)
		{
			Ticket.Stage = Stage_E::Ended;
			Ticket.Outcome.Text = plan.Refusals.empty() ? FString() : plan.Refusals.front().Message;
			Ticket.Outcome.State = plan.Refusals.empty() ? AssetCommandState_E::Applied : AssetCommandState_E::Refused;
			Ticket.Plan = std::make_shared<const AssetCommandPlan_D>(std::move(plan));
			return;
		}
		if (!plan.Refusals.empty())
		{
			End(Ticket);
			return;
		}
		if (!plan.Edits.empty())
		{
			RequestEdits(Ticket, plan.Edits);
			return;
		}
		if (Ticket.Command.Options.bSaveDirty && !plan.DirtyDocuments.empty())
		{
			std::vector<SAssetId> documents;
			for (const CDataDocument* document : Desc.Documents->GetDocuments())
			{
				if (std::ranges::find(plan.DirtyDocuments, document->GetMountPath()) != plan.DirtyDocuments.end())
				{
					documents.push_back(document->GetId());
				}
			}
			BeginSaves(Ticket, documents);
			return;
		}
		if (GetWay(Ticket.Command.Kind) == Way_E::Rows && plan.Op.Steps.empty() && plan.Choices.empty())
		{
			Finish(Ticket);
			return;
		}
		SendFileOp(Ticket);
	}

	// ---- Edits of open documents ----

	void DescribeEdit (Ticket_T& Ticket)
	{
		FString text = DescribeAssetCommand(Ticket.Command);
		const std::vector<SAssetId> targets = GetEditTargets(Ticket.Command);
		const CDataDocument* const document =
			targets.size() == 1u && Desc.Documents != nullptr ? Desc.Documents->Find(targets.front()) : nullptr;
		Ticket.Text = document != nullptr ? FString::Format("{} in {}", text, GetFileName(document->GetMountPath()))
			: targets.size() > 1u ? FString::Format("{} in {} assets", text, targets.size())
			: std::move(text);
	}

	[[nodiscard]] static std::vector<SAssetId> GetEditTargets (const SAssetCommand& Command)
	{
		std::vector<SAssetId> targets;
		for (const AssetCommandItem_D& item : Command.Items)
		{
			targets.push_back(item.Asset);
		}
		if (targets.empty())
		{
			targets.push_back(Command.Target);
		}
		return targets;
	}

	void BeginEdit (Ticket_T& Ticket)
	{
		const SAssetCommand& command = Ticket.Command;
		if (command.Options.bEndsInteraction && command.Edit.FieldPath.IsEmpty() && command.Edit.Value.IsEmpty())
		{
			Finish(Ticket);   // it only ends a drag
			return;
		}
		std::vector<std::pair<SAssetId, reflect::SReflectedEdit>> edits;
		for (const SAssetId& target : GetEditTargets(command))
		{
			edits.emplace_back(target, command.Edit);
		}
		RequestEdits(Ticket, edits);
	}

	// Edits as requests to their documents. One that a document refuses at once keeps all of them from being made; one that
	// can only be refused when its turn comes, behind others, is told of then, and those made by then stay.
	void RequestEdits (Ticket_T& Ticket, const std::vector<std::pair<SAssetId, reflect::SReflectedEdit>>& Edits)
	{
		std::vector<SAssetCommand> commands;
		std::set<SGuid> asked;
		for (const auto& [target, edit] : Edits)
		{
			SAssetCommand& command = commands.emplace_back();
			command.Target = target;
			command.Edit = edit;
			command.Options = Ticket.Command.Options;
			CDataDocument* const document = Desc.Documents != nullptr ? Desc.Documents->Find(target) : nullptr;
			if (document == nullptr)
			{
				AddProblem(Ticket, {}, "its document is not open here");
				continue;
			}
			FString error;
			if (const Ticket_T* const holder = FindHolder(document->GetId(), document->GetMountPath(), Ticket.Number))
			{
				AddHeldBy(Ticket, *holder, document->GetMountPath());
			}
			// Behind a request that waits, and behind an earlier edit of this command, only the document can say it.
			else if (asked.insert(target.Guid).second && !Desc.Documents->HasPending(target)
				&& !document->CanApply(command, &error))
			{
				AddProblem(Ticket, document->GetMountPath(), error);
			}
		}
		if (!Ticket.Outcome.Problems.empty())
		{
			End(Ticket);
			return;
		}
		Ticket.Stage = Stage_E::UnderWay;
		Ticket.Outcome.State = AssetCommandState_E::Running;
		for (SAssetCommand& command : commands)
		{
			const CDataDocument& document = *Desc.Documents->Find(command.Target);
			Desc.Documents->RequestEdit(std::move(command));
			AddRequest(Ticket, document);
		}
	}

	[[nodiscard]] static FString DescribeHolder (const Ticket_T& Holder)
	{
		return FString::Format("it takes no change until '{}' is done", Holder.Text);
	}

	// The request that was made last is Ticket's. Each is a part of its own, in the order in which they were made.
	void AddRequest (Ticket_T& Ticket, const CDataDocument& Document) const
	{
		Ticket.Documents.push_back(
			{ Document.GetId(), Document.GetMountPath(), { Desc.Documents->FollowLastRequest() } });
	}

	// True: every request of Ticket has ended.
	[[nodiscard]] static bool HaveDocumentsEnded (const Ticket_T& Ticket)
	{
		return std::ranges::all_of(
			Ticket.Documents,
			[] (const DocumentPart_D& Part) { return std::ranges::all_of(Part.Requests, &DocumentRequest_D::bEnded); });
	}

	// ---- Saves ----

	void AddUnsaved (SAssetCommand& Save) const
	{
		if (Desc.Documents == nullptr)
		{
			return;
		}
		for (const CDataDocument* document : Desc.Documents->GetDocuments())
		{
			const SAssetId& id = document->GetId();
			const bool bEditWaits = std::ranges::any_of(Tickets, [&id] (const Ticket_T& Ticket)
			{
				if (Ticket.bPlan || Ticket.Stage != Stage_E::Waiting || GetWay(Ticket.Command.Kind) != Way_E::Edit)
				{
					return false;
				}
				const std::vector<SAssetId> targets = GetEditTargets(Ticket.Command);
				return std::ranges::find(targets, id.Guid, &SAssetId::Guid) != targets.end();
			});
			if (IsUnsaved(*document) || bEditWaits)
			{
				Save.Items.push_back({ .Asset = id });
			}
		}
	}

	// Asks the documents for their texts, all of them or, where one is not open, none. What a document gives is as the edits
	// before this command leave it.
	void BeginSaves (Ticket_T& Ticket, const std::vector<SAssetId>& Documents)
	{
		std::vector<CDataDocument*> documents;
		for (const SAssetId& id : Documents)
		{
			CDataDocument* const document = Desc.Documents != nullptr ? Desc.Documents->Find(id) : nullptr;
			if (document == nullptr)
			{
				AddProblem(Ticket, {}, "its document is not open here");
			}
			else if (std::ranges::find(documents, document) == documents.end())
			{
				documents.push_back(document);
			}
		}
		if (!Ticket.Outcome.Problems.empty())
		{
			End(Ticket);
			return;
		}
		if (documents.empty() && Ticket.Command.Kind == AssetCommandKind_E::Save)
		{
			Ticket.Text = "Nothing to save";
			Finish(Ticket);
			return;
		}
		Ticket.Stage = Stage_E::Saving;
		if (Ticket.Command.Kind == AssetCommandKind_E::Save)
		{
			Ticket.Outcome.FilesTotal = static_cast<uint32>(documents.size());
		}
		for (CDataDocument* document : documents)
		{
			if (Desc.Documents->HasPending(document->GetId()))
			{
				Desc.Documents->RequestBeginSave(document->GetId());
				AddRequest(Ticket, *document);
				continue;
			}
			auto taken = std::make_shared<DocumentRequest_D>();
			DocumentSave_D save;
			taken->bEnded = true;
			taken->bRefused = !document->BeginSave(save, &taken->Reason);
			taken->Save = std::move(save);
			if (taken->bRefused)
			{
				document->SetStatus(taken->Reason, true);
			}
			Ticket.Documents.push_back({ document->GetId(), document->GetMountPath(), { std::move(taken) } });
		}
	}

	// Submits the saves of Ticket once every document has given its text, and what the ticket is about after them. True: it
	// went on.
	bool SendSaves (Ticket_T& Ticket)
	{
		if (!HaveDocumentsEnded(Ticket))
		{
			return false;
		}
		Ticket.Stage = Stage_E::UnderWay;
		std::vector<std::shared_ptr<SaveJob_T>> saves;
		for (const DocumentPart_D& part : Ticket.Documents)
		{
			const DocumentRequest_D& request = *part.Requests.front();
			const CDataDocument* const document = Desc.Documents->Find(part.Id);
			if (request.bRefused || !request.Save.has_value() || document == nullptr)
			{
				AddProblem(Ticket, part.Path, request.bRefused ? request.Reason.View() : "its document was closed");
				continue;
			}
			auto save = std::make_shared<SaveJob_T>();
			save->Document = part.Id;
			save->MountPath = document->GetMountPath();
			save->Save = *request.Save;
			save->Prior = document->GetDiskHash();
			saves.push_back(std::move(save));
		}
		Ticket.Documents.clear();
		// Of a save of several files the others are written all the same.
		for (std::shared_ptr<SaveJob_T>& save : saves)
		{
			if (Desc.Repairs == nullptr)
			{
				Desc.Documents->Find(save->Document)->EndSave(save->Save, false);
				continue;
			}
			AssetOpRequest_D request;
			request.Mount = FindMount(save->MountPath);
			request.bKeepForUndo = false;   // the document has its own steps
			request.Make =
				[save] (const CAssetWriter&, const CRegistryView&, SAssetOp& OutOp, std::vector<SDiagnostic>&)
			{
				OutOp = MakeSaveOp(save->MountPath, save->Save, save->Prior);
				return true;
			};
			request.OnStart = [this, number = Ticket.Number] (const SAssetOp& Op, std::vector<SDiagnostic>&)
			{
				OnOpStart(number, Op);
				return true;
			};
			request.OnDone =
				[this, alive = std::weak_ptr(Alive), number = Ticket.Number, save] (const AssetOpOutcome_D& Outcome)
			{
				if (!alive.expired())
				{
					OnSaved(number, *save, Outcome);
				}
			};
			SavesUnderWay.push_back(save);
			SubmitOp(Ticket, std::move(request));
		}
		if (Ticket.Command.Kind == AssetCommandKind_E::Save)
		{
			if (Ticket.OpsLeft == 0u)
			{
				End(Ticket);
			}
			return true;
		}
		SendFileOp(Ticket);
		return true;
	}

	void OnSaved (uint64 Number, const SaveJob_T& Save, const AssetOpOutcome_D& Outcome)
	{
		std::erase_if(
			SavesUnderWay, [&Save] (const std::shared_ptr<SaveJob_T>& Other) { return Other.get() == &Save; });
		const bool bWritten = Outcome.State == AssetOpState_E::Applied;
		if (bWritten)
		{
			for (const std::shared_ptr<SaveJob_T>& later : SavesUnderWay)
			{
				if (later->Document == Save.Document)
				{
					later->Prior = hash::HashContent(Save.Save.Text.View().AsBytes());
				}
			}
		}
		FString why;
		if (Outcome.State == AssetOpState_E::NotApplied)
		{
			why = "changed on disk since it was read: Revert takes that version (your edits go)";
		}
		else if (!bWritten)
		{
			why = Outcome.Problems.empty() ? FString("the write failed") : Outcome.Problems.front().Message;
		}
		if (CDataDocument* const document = Desc.Documents->Find(Save.Document))
		{
			document->EndSave(Save.Save, bWritten);
			document->SetStatus(bWritten ? FString("Saved") : FString::Format("Not saved: {}", why), !bWritten);
		}
		AskForStatus();
		Ticket_T* const ticket = FindOpen(Number);
		if (ticket == nullptr)
		{
			OnLateEnd(Number, Outcome);   // a save before a command, which stopped halfway and ended the command
			return;
		}
		if (Outcome.HeldMount != InvalidMountId)
		{
			AddHeld(*ticket, Outcome.HeldMount, Save.MountPath, why);
		}
		else if (!bWritten)
		{
			AddProblem(*ticket, Save.MountPath, why);
			ticket->bGivenUp = ticket->bGivenUp || Outcome.State == AssetOpState_E::Unfinished;
		}
		else
		{
			AddWarnings(*ticket, Outcome);
			ticket->Outcome.FilesDone += ticket->Command.Kind == AssetCommandKind_E::Save ? 1u : 0u;
		}
		EndOp(*ticket, Outcome);
	}

	// ---- Operations ----

	using OnDone_T = std::function<void(const AssetOpOutcome_D& Outcome)>;

	void SubmitOp (Ticket_T& Ticket, AssetOpRequest_D Request)
	{
		SubmitOp(Ticket, std::move(Request.OnDone), [&] (OnDone_T OnDone)
		{
			Request.OnDone = std::move(OnDone);
			return Desc.Repairs->SubmitOp(std::move(Request));
		});
	}

	// Submit hands the queue one operation of Ticket, with who is told of its end, and says its number.
	void SubmitOp (Ticket_T& Ticket, OnDone_T OnDone, TFunctionRef<uint64(OnDone_T OnDone)> Submit)
	{
		const auto told = std::make_shared<const OnDone_T>(std::move(OnDone));
		const uint64 op = Submit([this, alive = std::weak_ptr(Alive), told] (const AssetOpOutcome_D& Outcome)
		{
			if (!alive.expired())
			{
				OpenOps.erase(Outcome.Ticket);
				(*told)(Outcome);
			}
		});
		OpenOps.emplace(op, told);
		++Ticket.OpsLeft;
		Ticket.OpTickets.push_back(op);
	}

	// Whether a command stands between two of its operations, or between the parts of one: what it has done must not stay alone.
	[[nodiscard]] bool IsHalfDone () const
	{
		return std::ranges::any_of(Tickets, [] (const Ticket_T& Ticket)
		{
			const bool bMoved = Ticket.Move != nullptr && !Ticket.Move->Back.empty();
			return Ticket.OpsLeft != 0u && (bMoved || Ticket.bPartDone);
		});
	}

	void DropWaiting ()
	{
		if (Desc.Repairs != nullptr && !IsHalfDone())
		{
			Desc.Repairs->DropOps();
			const uint64 running = Desc.Repairs->GetRunningOp().Ticket;
			std::vector<std::pair<uint64, std::shared_ptr<const OnDone_T>>> dropped(OpenOps.begin(), OpenOps.end());
			std::erase_if(dropped, [running] (const auto& Op) { return Op.first == running; });
			for (const auto& [op, onDone] : dropped)
			{
				OpenOps.erase(op);
				AssetOpOutcome_D outcome;
				outcome.Ticket = op;
				outcome.Problems = { MakeRefusal({}, FString(kClosing)) };
				(*onDone)(outcome);
			}
		}
		for (Ticket_T& ticket : Tickets)
		{
			if (IsTold(ticket) && ticket.Stage == Stage_E::Waiting)
			{
				AddProblem(ticket, {}, kClosing);
				End(ticket);
			}
		}
	}

	// Whether the version control system changes files where the operation Number writes. nullopt: it is not known yet.
	[[nodiscard]] std::optional<bool> IsVcsAtWorkFor (uint64 Number) const
	{
		const auto ticket = std::ranges::find_if(
			Tickets,
			[Number] (const Ticket_T& One) { return std::ranges::find(One.OpTickets, Number) != One.OpTickets.end(); });
		std::optional<bool> bAtWork = false;
		for (const SMount& mount : Desc.Registry->GetMounts().GetMounts())
		{
			if (ticket != Tickets.end() && !ticket->WrittenMounts.contains(mount.Id))
			{
				continue;
			}
			const std::optional<FString> refusal = Desc.Repairs->GetRewriteRefusal(mount.Id);
			if (refusal.has_value() && !refusal->IsEmpty())
			{
				return true;
			}
			if (!refusal.has_value())
			{
				bAtWork.reset();
			}
		}
		return bAtWork;
	}

	[[nodiscard]] bool IsWriting ()
	{
		const RunningOp_D running = Desc.Repairs != nullptr ? Desc.Repairs->GetRunningOp() : RunningOp_D {};
		if (running.Ticket == 0u)
		{
			return IsHalfDone();
		}
		// It counts no step either while it looks at its files before the first one, or copies a large one.
		const std::optional<bool> bVcsAtWork = IsVcsAtWorkFor(running.Ticket);
		const std::pair progress(running.Ticket, running.StepsDone);
		if (std::exchange(LastProgress, progress) != progress || !bVcsAtWork.value_or(true))
		{
			StandsFrom = platform::MakeDeadline(kStandstillSeconds);
		}
		return !bVcsAtWork.value_or(false) || platform::ReadTimestamp() < StandsFrom;
	}

	// One of Ticket's operations has ended. The last ends it. One that stopped halfway is told of twice, the second time by a
	// later one of the ticket that finishes it first and is not through itself.
	void EndOp (Ticket_T& Ticket, const AssetOpOutcome_D& Outcome)
	{
		if (!Ticket.EndedOps.insert(Outcome.Ticket).second)
		{
			return;
		}
		Ticket.FilesBefore += static_cast<uint32>(std::ranges::count(Ticket.FileSteps, true));
		Ticket.FileSteps.clear();
		Ticket.Written.clear();
		Ticket.bPartDone = false;
		if (--Ticket.OpsLeft == 0u && HaveDocumentsEnded(Ticket))
		{
			Finish(Ticket);
		}
	}

	void OnOpStart (uint64 Number, const SAssetOp& Op)
	{
		Ticket_T* const ticket = FindOpen(Number);
		if (ticket == nullptr)
		{
			return;
		}
		ticket->Outcome.State = AssetCommandState_E::Running;
		ticket->Written.clear();
		ticket->WrittenMounts.clear();
		ticket->FileSteps.clear();
		ticket->FirstMetaSteps.assign(Op.Steps.size(), false);
		ticket->MetaSteps.assign(Op.Steps.size(), false);
		ticket->TellsMetasFrom = 0u;
		// The operation's own mount: an undo has none, and a save may write anywhere.
		const CAssetWriter* writer = nullptr;
		if (!Op.Steps.empty())
		{
			const SAssetOpStep& step = Op.Steps.front();
			writer = Desc.Repairs->GetWriterOf(FindMount(step.ToPath.IsEmpty() ? step.Path : step.ToPath));
		}
		const uint32 before =
			writer != nullptr ? std::min(writer->GetStepsDone(), static_cast<uint32>(Op.Steps.size())) : 0u;
		ticket->StepsBefore = before != 0u ? std::optional(before) : std::nullopt;
		bool bHasFile = false;
		for (const SAssetOpStep& step : Op.Steps)
		{
			ForEachWritten(step, [this, ticket] (const FString& MountPath)
			{
				ticket->Written.insert(MountPath);
				ticket->WrittenMounts.insert(FindMount(MountPath));
			});
			const bool bFolder = step.Kind == EAssetOpStep::MakeFolder || step.Kind == EAssetOpStep::RemoveEmptyFolder;
			const bool bMeta = GetMetaSource(step.ToPath.IsEmpty() ? step.Path : step.ToPath).has_value();
			if (!bFolder && !bMeta)
			{
				if (!std::exchange(bHasFile, true))
				{
					ticket->FirstMetaSteps = ticket->MetaSteps;
				}
				std::ranges::fill(ticket->MetaSteps, false);
			}
			ticket->MetaSteps[ticket->FileSteps.size()] =
				bMeta && (step.Kind == EAssetOpStep::WriteFile || step.Kind == EAssetOpStep::CopyFile);
			ticket->FileSteps.push_back(!bFolder && !bMeta);
		}
		if (ticket->Command.Kind != AssetCommandKind_E::Save || ticket->Move != nullptr)
		{
			ticket->Outcome.FilesTotal =
				ticket->FilesBefore + static_cast<uint32>(std::ranges::count(ticket->FileSteps, true));
		}
	}

	// The command that Move does again and that asks for it whether it may, as long as no part of it is done: a plan would be
	// about the rest. Else null.
	[[nodiscard]] const SAssetCommand* FindDoneAgain (const MoveJob_T& Move) const
	{
		const HistoryEntry_D* const entry = History.Find(Move.Entry);
		return Move.bRedo && Move.Back.empty() && entry != nullptr ? entry->Command.get() : nullptr;
	}

	// Right before Op starts: nobody's edits may be lost with the files that it writes, and what it takes away may be in them.
	bool OnCommandStart (uint64 Number, const SAssetOp& Op, std::vector<SDiagnostic>& OutProblems)
	{
		Ticket_T* const ticket = FindOpen(Number);
		if (ticket != nullptr && ticket->Command.Options.bSaveDirty && !ticket->Outcome.Problems.empty())
		{
			OutProblems = std::move(ticket->Outcome.Problems);   // a save before it was refused
			ticket->Outcome.Problems.clear();
			return false;
		}
		std::unordered_set<FString> written;
		for (const SAssetOpStep& step : Op.Steps)
		{
			ForEachWritten(step, [&written] (const FString& MountPath) { written.insert(MountPath); });
		}
		if (Desc.Documents != nullptr)
		{
			const SAssetCommand* const command = Op.Steps.empty() || ticket == nullptr ? nullptr
				: ticket->Move != nullptr ? FindDoneAgain(*ticket->Move)
				: &ticket->Command;
			const std::shared_ptr<const CRegistryView> view = Desc.Registry->Acquire();
			for (const CDataDocument* document : Desc.Documents->GetDocuments())
			{
				if (IsUnsaved(*document)
					&& (written.contains(document->GetMountPath())
						|| (command != nullptr && MaySayWhatGoes(*view, *command, document->GetTree()))))
				{
					OutProblems.push_back(MakeRefusal(document->GetMountPath(), FString(kUnsaved)));
				}
			}
		}
		if (!OutProblems.empty())
		{
			return false;
		}
		OnOpStart(Number, Op);
		return true;
	}

	[[nodiscard]] AssetOpRequest_D MakeRequest (const Ticket_T& Ticket)
	{
		AssetOpRequest_D request;
		request.Mount = Ticket.Mount;
		request.OnStart = [this, number = Ticket.Number] (const SAssetOp& Op, std::vector<SDiagnostic>& OutProblems)
		{
			return OnCommandStart(number, Op, OutProblems);
		};
		return request;
	}

	[[nodiscard]] FileJob_T MakeFileJob (const SAssetCommand& Command) const
	{
		FileJob_T job;
		job.Command = Command;
		job.Context = MakeContext(Command);
		job.Context.DirtyDocuments.clear();   // when it starts, they are asked
		job.Context.DirtySpeakers.clear();
		job.Code = Desc.CodeUses != nullptr ? Desc.CodeUses->GetReading() : CodeReading_D {};
		return job;
	}

	void SendFileOp (Ticket_T& Ticket)
	{
		Ticket.Stage = Stage_E::UnderWay;
		auto job = std::make_shared<FileJob_T>(MakeFileJob(Ticket.Command));
		AssetOpRequest_D request = MakeRequest(Ticket);
		request.MaxReplans = kMaxReplans;
		request.Make = [job] (
			const CAssetWriter& Writer,
			const CRegistryView& View,
			SAssetOp& OutOp,
			std::vector<SDiagnostic>& OutProblems)
		{
			return MakeFileOp(*job, Writer, View, OutOp, OutProblems);
		};
		request.OnPart = MakeOnPart(Ticket);
		request.OnDone =
			[this, alive = std::weak_ptr(Alive), number = Ticket.Number, job] (const AssetOpOutcome_D& Outcome)
		{
			if (!alive.expired())
			{
				OnFileOp(number, *job, Outcome);
			}
		};
		SubmitOp(Ticket, std::move(request));
	}

	// The documents follow each part of an operation as it is written, and the rest is planned if there is one. The last part,
	// and all of one that ends there, is OnDone's.
	[[nodiscard]] std::function<bool(const AssetOpOutcome_D& Part)> MakeOnPart (const Ticket_T& Ticket)
	{
		return [this, alive = std::weak_ptr(Alive), number = Ticket.Number,
			bGoesOn = CanGoOn(Ticket.Command.Kind)] (const AssetOpOutcome_D& Part)
		{
			if (bGoesOn && !alive.expired())
			{
				FollowOp(Part);
				if (Ticket_T* const ticket = FindOpen(number))
				{
					ticket->bPartDone = true;
				}
			}
			return bGoesOn;
		};
	}

	[[nodiscard]] static bool IsAboutFiles (const SAssetOpStep& Step)
	{
		return Step.Kind != EAssetOpStep::MakeFolder && Step.Kind != EAssetOpStep::RemoveEmptyFolder;
	}

	// The files that Outcome wrote, moved or took away, by their first paths.
	[[nodiscard]] static std::vector<FString> FindDoneFiles (const AssetOpOutcome_D& Outcome)
	{
		std::vector<FString> done;
		for (size_t i = 0u; i < std::min(Outcome.Op.Steps.size(), Outcome.Report.Results.size()); ++i)
		{
			if (Outcome.Report.Results[i] == AssetStepResult_E::Ran && IsAboutFiles(Outcome.Op.Steps[i]))
			{
				done.push_back(Outcome.Op.Steps[i].Path);
			}
		}
		return done;
	}

	// Whether Outcome wrote files, moved them or took them away, and its inverses only have to do with folders: somebody else
	// had changed each of those files, and an asset that is not as the operation left it stays where it is.
	[[nodiscard]] static bool IsPastUndo (const AssetOpOutcome_D& Outcome)
	{
		return !FindDoneFiles(Outcome).empty()
			&& std::ranges::none_of(
				Outcome.Inverses, [] (const SAssetOp& Op) { return std::ranges::any_of(Op.Steps, IsAboutFiles); });
	}

	// Of a command that does not go on where it stopped: "('A.png.meta' and 2 more files): undo takes it back".
	[[nodiscard]] FString DescribePart (const AssetOpOutcome_D& Outcome) const
	{
		const std::vector<FString> done = FindDoneFiles(Outcome);
		const FString files = done.empty() ? FString()
			: done.size() == 1u ? FString::Format(" ('{}')", GetFileName(done.front()))
			: FString::Format(
				" ('{}' and {} more file{})", GetFileName(done.front()), done.size() - 1u,
				done.size() == 2u ? "" : "s");
		return FString::Format(
			". A part of it is done{}{}", files,
			Desc.Documents != nullptr ? ": undo takes it back, and then the command can be given again" : "");
	}

	// What an operation did that was not done to its end: undo takes it back, if anything does.
	void TellPart (Ticket_T& Ticket, const FileJob_T& Job, const AssetOpOutcome_D& Outcome) const
	{
		if (Outcome.State == AssetOpState_E::Unfinished || (Outcome.Inverses.empty() && Outcome.WhyNoInverse.IsEmpty()))
		{
			return;
		}
		Ticket.bGivenUp = true;
		if (Ticket.Command.Kind == AssetCommandKind_E::Move)
		{
			Ticket.Outcome.Assets = Job.Made;
		}
		if (IsPastUndo(Outcome))
		{
			Ticket.Inverses.clear();
		}
		Ticket.Remark = !Ticket.Inverses.empty() && RefusesItsPart(Ticket.Command.Kind) ? DescribePart(Outcome)
			: !Ticket.Inverses.empty()
				? FString(
					Desc.Documents != nullptr
						? ". A part of it is done: undo takes back what nobody else has changed"
						: ". A part of it is done")
			: FString::Format(
				". A part of it is done, and cannot be undone: {}",
				!Outcome.WhyNoInverse.IsEmpty()
					? Outcome.WhyNoInverse.View()
					: FStringView("somebody has changed its files"));
	}

	void OnFileOp (uint64 Number, FileJob_T& Job, const AssetOpOutcome_D& Outcome)
	{
		FollowOp(Outcome);
		Ticket_T* const ticket = FindOpen(Number);
		if (ticket == nullptr)
		{
			OnLateEnd(Number, Outcome);
			return;
		}
		ticket->Inverses = Outcome.Inverses;
		if (Outcome.State != AssetOpState_E::Applied)
		{
			AddProblems(*ticket, Outcome);
			TellPart(*ticket, Job, Outcome);
			EndOp(*ticket, Outcome);
			return;
		}
		AddWarnings(*ticket, Outcome);
		ticket->Outcome.Assets = Job.Made;
		ticket->Outcome.Folders = Job.MadeFolders;
		if (!Outcome.WhyNoInverse.IsEmpty())
		{
			ticket->Remark = FString::Format(" It cannot be undone: {}.", Outcome.WhyNoInverse);
		}
		if (!Job.Plan.LeftOut.empty())
		{
			ticket->Text = Job.Plan.TextWithoutThem;
			ticket->Outcome.LeftOut = Job.Plan.LeftOut;
			std::erase_if(
				ticket->Outcome.Moved,
				[ticket] (const FolderStep_D& Step) { return IsLeftOut(ticket->Outcome, Step.From); });
		}
		if (ticket->Command.Kind == AssetCommandKind_E::Import)
		{
			TellWhatStayed(*ticket, Job.Plan.Choices);
		}
		else if (const Words_D* const words = FindWords(ticket->Text); Job.bNothing && words != nullptr)
		{
			ticket->Text = FString::Format("{} nothing", words->Do);   // "Refresh nothing"
		}
		TellNotes(*ticket, Job.Plan);
		EndOp(*ticket, Outcome);
	}

	[[nodiscard]] static bool IsLeftOut (const AssetCommandOutcome_D& Outcome, FStringView Path)
	{
		return std::ranges::any_of(
			Outcome.LeftOut, [Path] (const FString& Left) { return Left.FoldCase() == FString(Path).FoldCase(); });
	}

	// What the plan had to say beside the name of the command: whoever was asked nothing hears it now.
	static void TellNotes (Ticket_T& Ticket, const AssetCommandPlan_D& Plan)
	{
		std::vector<FString> notes = Plan.Notes;
		const AssetCommandKind_E kind = Ticket.Command.Kind;
		if (kind == AssetCommandKind_E::Duplicate || kind == AssetCommandKind_E::Consolidate)
		{
			for (const FString& path : Plan.LeftBehind)
			{
				const FString instead = DescribeInstead(Plan, path);
				notes.push_back(FString::Format(
					"'{}' {}", unicode::ToDisplayText(path),
					kind == AssetCommandKind_E::Consolidate
						? FString("stays where it is")
						: FString::Format(
							"is not copied along, and the copy {}",
							instead.IsEmpty() ? FStringView("looks for it beside itself") : instead.View())));
			}
		}
		if (notes.empty())
		{
			return;
		}
		FStringView first = notes.front();
		first = first.EndsWith(".") ? first.LeftChop(1u) : first;   // a note may be a whole sentence
		Ticket.Remark += notes.size() > 1u
			? FString::Format(" Note: {} (and {} more).", first, notes.size() - 1u)
			: FString::Format(" Note: {}.", first);
		for (FString& note : notes)
		{
			SDiagnostic problem = MakeRefusal({}, std::move(note));
			problem.Severity = ESeverity::Warning;
			Ticket.Outcome.Problems.push_back(std::move(problem));
		}
	}

	// An import goes on without the lines that were refused or left out: it is called by the others, and says which.
	static void TellWhatStayed (Ticket_T& Ticket, std::span<const PlanChoice_D> Choices)
	{
		SAssetCommand done;
		done.Kind = Ticket.Command.Kind;
		uint32 refused = 0u;
		for (const PlanChoice_D& choice : Choices)
		{
			if (!choice.Refusal.IsEmpty())
			{
				SDiagnostic problem = MakeRefusal(choice.Proposed, choice.Refusal);
				problem.Severity = ESeverity::Warning;
				Ticket.Outcome.Problems.push_back(std::move(problem));
				Ticket.Outcome.LeftOut.push_back(choice.Subject);
				if (refused++ == 0u)
				{
					Ticket.Remark += FString::Format(" Not imported: {}", choice.Refusal);
				}
			}
			else if (choice.bSelected)
			{
				done.Items.push_back(AssetCommandItem_D { .From = choice.Subject, .To = choice.Proposed });
			}
		}
		if (refused != 0u)
		{
			Ticket.Remark += refused > 1u ? FString::Format(" (and {} more).", refused - 1u) : FString(".");
		}
		if (done.Items.size() != Choices.size())
		{
			Ticket.Text = done.Items.empty() ? FString("Import nothing") : DescribeAssetCommand(done);
		}
	}

	void SendRepairs (Ticket_T& Ticket)
	{
		Ticket.Stage = Stage_E::UnderWay;
		for (std::vector<SLifecycleAction>& group : Desc.Repairs->GroupRepairs(Ticket.Command.Repairs))
		{
			AssetOpRequest_D request = MakeRequest(Ticket);
			request.Mount = FindMount(group.front().Path);
			request.MaxReplans = kMaxReplans;
			request.bKeepForUndo = false;
			const auto planned = std::make_shared<std::vector<SLifecycleAction>>();
			const auto lost = std::make_shared<std::vector<FString>>();   // files that lose their `#` comments
			request.Make = [actions = std::move(group), planned, lost] (
				const CAssetWriter& Writer,
				const CRegistryView& View,
				SAssetOp& OutOp,
				std::vector<SDiagnostic>& OutProblems)
			{
				if (!PlanRepairs(Writer, View, actions, OutOp, OutProblems, planned.get()))
				{
					return false;
				}
				*lost = FindLostComments(*Writer.GetMounts(), OutOp);
				return HashStepFiles(OutOp, *Writer.GetMounts(), &View, OutProblems);
			};
			request.OnPart = MakeOnPart(Ticket);
			request.OnDone = [this, alive = std::weak_ptr(Alive), number = Ticket.Number, planned,
				lost] (const AssetOpOutcome_D& Outcome)
			{
				if (alive.expired())
				{
					return;
				}
				FollowOp(Outcome);
				Desc.Repairs->CountRepairs(Outcome, static_cast<uint32>(planned->size()));
				if (Ticket_T* const ticket = FindOpen(number))
				{
					if (Outcome.State != AssetOpState_E::Applied)
					{
						AddProblems(*ticket, Outcome);
					}
					else
					{
						AddWarnings(*ticket, Outcome);
						if (!lost->empty())
						{
							TellNotes(*ticket, { .Notes = { DescribeLostComments(*lost) } });
						}
					}
					EndOp(*ticket, Outcome);
				}
			};
			SubmitOp(Ticket, std::move(request));
		}
		if (Ticket.OpsLeft == 0u)
		{
			Finish(Ticket);
		}
	}

	void SendJournalOp (Ticket_T& Ticket)
	{
		Ticket.Stage = Stage_E::UnderWay;
		const bool bRetry = Ticket.Command.Kind == AssetCommandKind_E::RetryOperation;
		const std::vector<UnfinishedOp_D> unfinished =
			Desc.Repairs != nullptr ? Desc.Repairs->GetUnfinishedOps() : std::vector<UnfinishedOp_D>();
		for (const AssetCommandItem_D& item : Ticket.Command.Items)
		{
			const auto op = std::ranges::find(unfinished, item.From, &UnfinishedOp_D::Root);
			if (op == unfinished.end())
			{
				AddProblem(Ticket, {}, FString::Format("no operation is unfinished in {}", item.From));
				continue;
			}
			if (bRetry && !CheckRest(Ticket, op->Id))
			{
				continue;
			}
			// The one who submitted it is told of its end first, and his documents follow then. Nobody knows an earlier process's.
			auto done = [this, alive = std::weak_ptr(Alive), number = Ticket.Number,
				bFollows = op->Ticket == 0u] (const AssetOpOutcome_D& Outcome)
			{
				if (alive.expired())
				{
					return;
				}
				if (bFollows)
				{
					FollowOp(Outcome);
				}
				Ticket_T* const ticket = FindOpen(number);
				if (ticket == nullptr)
				{
					return;
				}
				if (Outcome.State != AssetOpState_E::Applied && Outcome.State != AssetOpState_E::Abandoned)
				{
					AddProblems(*ticket, Outcome);
				}
				else
				{
					AddWarnings(*ticket, Outcome);
					const bool bFinished = Outcome.State == AssetOpState_E::Applied;
					if (!Outcome.Op.Steps.empty())   // else the log that held it was damaged
					{
						ticket->Done.AppendFormat(
							"{}{}: {}", ticket->Done.IsEmpty() ? "" : "; ", bFinished ? "Finished" : "Ended",
							DescribeOpAsCommand(Outcome.Op));
					}
					FString rest = DescribeRest(Outcome.Report.Rest);
					SAssetWriteReport left = Outcome.Report;
					if (!rest.IsEmpty() || !bFinished)
					{
						left.Whys.clear();   // the numbers have them
					}
					if (const FString also = DescribeLeft(left); !also.IsEmpty())
					{
						rest.AppendFormat("{}{}", rest.IsEmpty() ? "" : ". ", also);
					}
					if (!rest.IsEmpty())
					{
						ticket->bWarns = true;
						ticket->Remark += FString::Format(" {}.", rest);
					}
					if (Outcome.State == AssetOpState_E::Abandoned && !Outcome.Report.PutBack.empty())
					{
						ticket->Remark += FString::Format(
							" {}.", DescribePutBack(Outcome.Report.PutBack.size(), Outcome.Report.Joined.size()));
					}
					if (Outcome.Report.Apart != 0u)
					{
						ticket->bWarns = true;
						ticket->Remark += FString::Format(" {}.", DescribeApart(Outcome.Report.Apart));
					}
					if (!Outcome.Report.Binned.empty())
					{
						ticket->Remark += FString::Format(" {}.", DescribeBinned(Outcome.Report.Binned.size()));
					}
				}
				AskForStatus();
				EndOp(*ticket, Outcome);
			};
			SubmitOp(Ticket, std::move(done), [&] (OnDone_T OnDone)
			{
				return bRetry
					? Desc.Repairs->SubmitRetry(op->Mount, op->Id, std::move(OnDone))
					: Desc.Repairs->SubmitAbandon(op->Mount, op->Id, std::move(OnDone));
			});
			const SMount* const root = Desc.Registry->GetMounts().Find(op->Mount);
			for (const SMount& mount : Desc.Registry->GetMounts().GetMounts())
			{
				if (root != nullptr && mount.OwnerRoot == root->OwnerRoot)
				{
					Ticket.WrittenMounts.insert(mount.Id);
				}
			}
		}
		if (Ticket.OpsLeft == 0u)
		{
			End(Ticket);
		}
	}

	// What is left of the operation Op, which stopped halfway, takes away nobody's edits. False: Ticket has the documents.
	bool CheckRest (Ticket_T& Ticket, const SGuid& Op) const
	{
		const auto stopped = Stopped.find(Op);
		if (stopped == Stopped.end() || Desc.Documents == nullptr)
		{
			return true;
		}
		bool bFree = true;
		for (const CDataDocument* document : Desc.Documents->GetDocuments())
		{
			const FString& path = document->GetMountPath();
			const bool bWritten = std::ranges::any_of(stopped->second.Left, [&path] (const StepKey_D& Step)
			{
				const auto& [kind, from, to] = Step;
				return kind == EAssetOpStep::CopyFile
					? to == path
					: (kind == EAssetOpStep::WriteFile || kind == EAssetOpStep::Trash) && from == path;
			});
			if (bWritten && IsUnsaved(*document))
			{
				AddProblem(Ticket, path, kUnsaved);
				bFree = false;
			}
		}
		return bFree;
	}

	// A file that another program has open: when it is closed there, nothing is left to say.
	void NoteHeldFile (Ticket_T& Ticket, const SDiagnostic& Problem) const
	{
		const FString path = FindHeldFile(Problem);
		const SMount* const mount = !path.IsEmpty() ? FindMountOf(path) : nullptr;
		FStringView mountName;
		FStringView relative;
		const std::optional<std::filesystem::path> file =
			mount != nullptr && SplitMountPath(path, mountName, relative) ? mount->ToAbsolute(relative) : std::nullopt;
		if (!file.has_value())
		{
			return;
		}
		Ticket.Passing.Files.push_back(*file);
		Ticket.Passing.Why = Problem.Message;
		++Ticket.Passing.Problems;
	}

	// Why an operation of Ticket did not run, or not to its end.
	void AddProblems (Ticket_T& Ticket, const AssetOpOutcome_D& Outcome) const
	{
		Ticket.bGivenUp = Ticket.bGivenUp || Outcome.State != AssetOpState_E::Refused;
		std::vector<SDiagnostic>& problems = Ticket.Outcome.Problems;
		const bool bHasError = std::ranges::any_of(Outcome.Problems, IsError);
		Ticket.bAsksPerson = Outcome.State == AssetOpState_E::Unfinished && Outcome.Report.bAsksPerson;
		for (const SDiagnostic& problem : Outcome.Problems)
		{
			if (Ticket.bAsksPerson && problem.Severity == ESeverity::Info)
			{
				continue;   // the ways on, with those of a console: the remark has them for an editor
			}
			// A file that somebody saved meanwhile is no error to the writer, but the command has not done its work.
			problems.push_back(problem);
			problems.back().Severity = bHasError ? problem.Severity : ESeverity::Error;
			if (Outcome.State == AssetOpState_E::Refused && IsError(problems.back()))
			{
				NoteHeldFile(Ticket, problem);
			}
		}
		if (Outcome.HeldMount != InvalidMountId)
		{
			NoteHeld(Ticket, Outcome.HeldMount, Outcome.Problems.front().Message);
		}
		if (Outcome.Problems.empty())
		{
			AddProblem(
				Ticket, {}, Outcome.WhyNoInverse.IsEmpty() ? FString("it could not be done") : Outcome.WhyNoInverse);
		}
		if (Outcome.State == AssetOpState_E::NotApplied && Outcome.Replans != 0u)
		{
			problems.back().Message += FString::Format(" (planned again {} times)", Outcome.Replans);
		}
		if (Outcome.State == AssetOpState_E::Unfinished)
		{
			Ticket.Remark = Ticket.bAsksPerson
				? FString::Format(". {}{}", GetStashAdvice(Outcome.Report.WhyUnfinished), kWaysOn)
				: FString::Format(". It stopped halfway: choose {}", kWayOut);
		}
	}

	// What an operation that is done says beside it: a file that the version control system did not take, or one that was
	// left as somebody had made it.
	static void AddWarnings (Ticket_T& Ticket, const AssetOpOutcome_D& Outcome)
	{
		for (const SDiagnostic& problem : Outcome.Problems)
		{
			Ticket.Outcome.Problems.push_back(problem);
			Ticket.Outcome.Problems.back().Severity = std::min(problem.Severity, ESeverity::Warning);
		}
	}

	// The command behind Number stopped halfway, and somebody has finished that or ended it where it stood.
	void OnLateEnd (uint64 Number, const AssetOpOutcome_D& Outcome)
	{
		const HistoryEntry_D* const known = History.Find(Number);
		if (known == nullptr)
		{
			return;
		}
		if (Outcome.State != AssetOpState_E::Applied || Outcome.Inverses.empty())
		{
			History.Remove(Number);
			return;
		}
		HistoryEntry_D entry = *known;
		entry.Ops = Outcome.Inverses;
		History.Complete(std::move(entry));
	}

	/**
	 * The open documents of the files that an operation moved, wrote or took away. One that stopped halfway is told of again at
	 * its end, and what the documents followed then is not followed twice: since then they may have been edited. Edits that are
	 * not saved stay in any case, in a document that is not read again, or stays open without its file.
	 */
	void FollowOp (const AssetOpOutcome_D& Outcome)
	{
		AskForStatus();
		if (Desc.Documents == nullptr || Outcome.Report.Results.empty())
		{
			return;
		}
		StoppedOp_D known;
		if (auto stopped = Stopped.extract(Outcome.Op.Id); !stopped.empty())
		{
			known = std::move(stopped.mapped());
			known.Left.clear();
		}
		std::map<FString, SAssetId> open;
		for (const CDataDocument* document : Desc.Documents->GetDocuments())
		{
			open.emplace(document->GetMountPath(), document->GetId());
		}
		const std::vector<SAssetOpStep>& steps = Outcome.Op.Steps;
		for (size_t i = 0u; i < steps.size() && i < Outcome.Report.Results.size(); ++i)
		{
			const SAssetOpStep& step = steps[i];
			const AssetStepResult_E result = Outcome.Report.Results[i];
			const bool bRan = result == AssetStepResult_E::Ran;
			const bool bSo = bRan || result == AssetStepResult_E::AlreadySo;
			if (!bSo)
			{
				known.Left.push_back(MakeKey(step));
				continue;
			}
			if (!known.Followed.insert(MakeKey(step)).second)
			{
				continue;
			}
			const bool bCopy = step.Kind == EAssetOpStep::CopyFile;
			const auto found = open.find(bCopy ? step.ToPath : step.Path);
			if (step.Kind == EAssetOpStep::Move)
			{
				for (const std::shared_ptr<SaveJob_T>& save : SavesUnderWay)
				{
					save->MountPath = save->MountPath == step.Path ? step.ToPath : save->MountPath;
				}
			}
			if (found == open.end())
			{
				continue;
			}
			const SAssetId id = found->second;
			const bool bUnsaved = IsUnsaved(*Desc.Documents->Find(id));
			if (step.Kind == EAssetOpStep::Move)
			{
				Desc.Documents->FollowFile(id, step.ToPath);
				open.erase(found);
				open.emplace(step.ToPath, id);
			}
			else if (step.Kind == EAssetOpStep::Trash && !bUnsaved)
			{
				open.erase(found);
				(void)Desc.Documents->Close(id, true);
			}
			else if ((step.Kind == EAssetOpStep::WriteFile || bCopy) && bRan && !bUnsaved)
			{
				Desc.Documents->RequestRevert(id);
			}
		}
		if (Outcome.State == AssetOpState_E::Unfinished)
		{
			Stopped.emplace(Outcome.Op.Id, std::move(known));
		}
	}

	void AskForStatus () const
	{
		if (Desc.StatusTable != nullptr)
		{
			Desc.StatusTable->Request();
		}
	}

	// ---- Undo and redo ----


	// What waits to be undone and done again once the tickets that are under way have ended well: the numbers of the entries.
	struct Sides_D
	{
		std::vector<uint64> Done;
		std::vector<uint64> Undone;
	};


	[[nodiscard]] Sides_D GetSides () const
	{
		Sides_D sides { History.GetDone(), History.GetUndone() };
		for (const Ticket_T& ticket : Tickets)
		{
			if (ticket.bPlan || ticket.Stage == Stage_E::Ended)
			{
				continue;
			}
			if (ticket.Move == nullptr)
			{
				if (ticket.bHasEntry)
				{
					std::erase_if(sides.Undone, [&ticket] (uint64 Entry) { return Entry < ticket.Number; });
				}
				continue;
			}
			const uint64 entry = ticket.Move->Entry;
			if (ticket.Move->bRedo)
			{
				std::erase(sides.Undone, entry);
				sides.Done.insert(std::ranges::upper_bound(sides.Done, entry), entry);
			}
			else
			{
				std::erase(sides.Done, entry);
				sides.Undone.push_back(entry);
			}
		}
		return sides;
	}

	// What Undo, or Redo, would take; null: nothing.
	[[nodiscard]] const HistoryEntry_D* FindNext (bool bRedo) const
	{
		const Sides_D sides = GetSides();
		const std::vector<uint64>& side = bRedo ? sides.Undone : sides.Done;
		return side.empty() ? nullptr : History.Find(side.back());
	}

	uint64 MoveInHistory (bool bRedo)
	{
		const HistoryEntry_D* const entry = !bQuiesced ? FindNext(bRedo) : nullptr;
		if (entry == nullptr)
		{
			return 0u;
		}
		auto move = std::make_shared<MoveJob_T>();
		move->Entry = entry->Ticket;
		move->bRedo = bRedo;
		move->Text = entry->Text;
		Ticket_T& ticket = AddTicket(false, {});
		ticket.Text = entry->Text;
		ticket.Move = std::move(move);
		ticket.Outcome.Moved = entry->Moved;
		if (!bRedo)
		{
			std::ranges::reverse(ticket.Outcome.Moved);
			for (FolderStep_D& step : ticket.Outcome.Moved)
			{
				std::swap(step.From, step.To);
			}
		}
		for (const SAssetOp& op : entry->Ops)
		{
			for (const SAssetOpStep& step : op.Steps)
			{
				const bool bFolder =
					step.Kind == EAssetOpStep::MakeFolder || step.Kind == EAssetOpStep::RemoveEmptyFolder;
				ForEachWritten(step, [&ticket, bFolder] (const FString& MountPath)
				{
					if (bFolder)
					{
						ticket.Paths.push_back(MountPath);
					}
					else
					{
						ticket.Files.insert(MountPath.FoldCase());
					}
				});
			}
		}
		StartWaiting();
		return ticket.Number;
	}

	void BeginMove (Ticket_T& Ticket)
	{
		MoveJob_T& move = *Ticket.Move;
		const HistoryEntry_D* const entry = History.Find(move.Entry);
		if (entry == nullptr || History.IsDone(move.Entry) == move.bRedo)
		{
			// Its command was refused after all, or its document was reverted. A refusal that is told already stays.
			Ticket.Stage = Stage_E::Ended;
			Ticket.Outcome.State = AssetCommandState_E::Refused;
			Ticket.Outcome.Text =
				FString::Format("Nothing to {}: '{}' was not done", move.bRedo ? "redo" : "undo", move.Text);
			AddProblem(Ticket, {}, Ticket.Outcome.Text);
			if (!Status.bRefused || Status.Ticket != move.Entry)
			{
				Status = { Ticket.Number, Ticket.Outcome.Text, false, false };
			}
			return;
		}
		if (entry->bUnfinished)
		{
			AddProblem(Ticket, {}, FString::Format("it stopped halfway: choose {} first", kWayOut));
			End(Ticket);
			return;
		}
		if (const auto halfway = Halfway.find(move.Entry); halfway != Halfway.end())
		{
			if (halfway->second->bRedo != move.bRedo)
			{
				// What was done of it goes the other way first.
				move.Left = halfway->second->Back;
				move.Back = halfway->second->Left;
			}
			else
			{
				move.Left = halfway->second->Left;
				move.Back = halfway->second->Back;
			}
			Halfway.erase(halfway);
		}
		else
		{
			move.Left = entry->Ops;
		}
		if (!CheckSteps(Ticket, *entry))
		{
			End(Ticket);
			return;
		}
		Ticket.Stage = Stage_E::UnderWay;
		SendMove(Ticket);
	}

	// Whether every document of Entry can go back, or on, now.
	bool CheckSteps (Ticket_T& Ticket, const HistoryEntry_D& Entry) const
	{
		for (const SAssetId& id : Entry.Documents)
		{
			const CDataDocument* const document = Desc.Documents != nullptr ? Desc.Documents->Find(id) : nullptr;
			if (document == nullptr)
			{
				continue;   // it is told when its turn comes
			}
			if (document->IsReadOnly())
			{
				AddProblem(
					Ticket, document->GetMountPath(), FString::Format("read-only: {}", document->GetReadOnlyReason()));
				return false;
			}
			if (const Ticket_T* const holder = FindHolder(id, document->GetMountPath(), Ticket.Number))
			{
				AddHeldBy(Ticket, *holder, document->GetMountPath());
				return false;
			}
		}
		return true;
	}

	// The next operation of an undo or a redo, or, after the last, the steps of its documents.
	void SendMove (Ticket_T& Ticket)
	{
		const std::shared_ptr<MoveJob_T> move = Ticket.Move;
		if (!move->Left.empty())
		{
			const SAssetOp& op = move->Left.front();
			AssetOpRequest_D request = MakeRequest(Ticket);
			const SAssetOpStep& step = op.Steps.front();
			request.Mount = FindMount(step.ToPath.IsEmpty() ? step.Path : step.ToPath);
			request.Op = op;
			if (const SAssetCommand* const command = FindDoneAgain(*move))
			{
				auto job = std::make_shared<FileJob_T>(MakeFileJob(*command));
				request.Check = [job,
					op] (const CAssetWriter& Writer, const CRegistryView& View, std::vector<SDiagnostic>& OutProblems)
				{
					return CheckRedo(*job, op, Writer, View, OutProblems);
				};
			}
			request.OnDone =
				[this, alive = std::weak_ptr(Alive), number = Ticket.Number, move] (const AssetOpOutcome_D& Outcome)
			{
				if (!alive.expired())
				{
					OnMoveOp(number, move, Outcome);
				}
			};
			if (Desc.Repairs == nullptr)
			{
				AddProblem(Ticket, {}, "this process writes no files");
				End(Ticket);
				return;
			}
			SubmitOp(Ticket, std::move(request));
			return;
		}
		std::vector<SAssetId> steps = History.Find(move->Entry)->Documents;
		if (!move->bRedo)
		{
			std::ranges::reverse(steps);
		}
		for (const SAssetId& id : steps)
		{
			const CDataDocument* const document = Desc.Documents != nullptr ? Desc.Documents->Find(id) : nullptr;
			if (document == nullptr)
			{
				continue;
			}
			move->bRedo ? Desc.Documents->RequestRedo(id) : Desc.Documents->RequestUndo(id);
			AddRequest(Ticket, *document);
		}
		Ticket.Outcome.State = AssetCommandState_E::Running;
		if (Ticket.Documents.empty())
		{
			FinishMove(Ticket);
		}
	}

	void OnMoveOp (uint64 Number, const std::shared_ptr<MoveJob_T>& Move, const AssetOpOutcome_D& Outcome)
	{
		FollowOp(Outcome);
		Ticket_T* const ticket = FindOpen(Number);
		if (ticket != nullptr)
		{
			--ticket->OpsLeft;
			ticket->FilesBefore += static_cast<uint32>(std::ranges::count(ticket->FileSteps, true));
			ticket->FileSteps.clear();
			ticket->Written.clear();
		}
		Move->Back.insert(Move->Back.begin(), Outcome.Inverses.begin(), Outcome.Inverses.end());
		if (Outcome.State == AssetOpState_E::Applied)
		{
			Move->Left.erase(Move->Left.begin());
			if (ticket != nullptr)
			{
				AddWarnings(*ticket, Outcome);
				SendMove(*ticket);
				return;
			}
			// It had stopped halfway, and somebody has finished it.
			const HistoryEntry_D* const entry = History.Find(Move->Entry);
			if (entry == nullptr)
			{
				return;
			}
			if (Move->Left.empty() && entry->Documents.empty())
			{
				TurnRound(*Move);
				return;
			}
			History.SetUnfinished(Move->Entry, false);
			Halfway[Move->Entry] = Move;
			return;
		}
		if (Outcome.State == AssetOpState_E::Unfinished)
		{
			History.SetUnfinished(Move->Entry, true);
		}
		else if (Outcome.State == AssetOpState_E::Refused && !Outcome.bIsOver)
		{
			if (!Move->Back.empty())
			{
				Halfway[Move->Entry] = Move;
			}
		}
		else
		{
			// Its files are not as it left them any more. Where nothing was written, somebody may take what is in the way out of
			// it and ask once more; after that it goes, or nothing behind it could ever be undone.
			const HistoryEntry_D* const entry = History.Find(Move->Entry);
			const bool bStays = Outcome.State == AssetOpState_E::NotApplied && Move->Back.empty()
				&& !Outcome.Report.bChangedDisk && entry != nullptr && RefusedOnce.insert(Move->Entry).second;
			if (ticket != nullptr)
			{
				ticket->Remark = bStays ? FString::Format(". {} tries it again", Move->bRedo ? "Redo" : "Undo")
					: Move->Back.empty() ? FString(". It is out of the history now")
					: FString(". The rest is done, and it is out of the history now");
				if (!Move->bRedo && Move->Back.empty() && entry != nullptr && AreTrashedFilesInBin(*entry))
				{
					ticket->Remark += ". The deleted files are in the Recycle Bin";
				}
			}
			if (!bStays)
			{
				RefusedOnce.erase(Move->Entry);
				History.Remove(Move->Entry);
			}
		}
		if (ticket != nullptr)
		{
			AddProblems(*ticket, Outcome);
			End(*ticket);
		}
	}

	[[nodiscard]] bool AreTrashedFilesInBin (const HistoryEntry_D& Entry) const
	{
		return std::ranges::any_of(
			Entry.Ops, [this] (const SAssetOp& Op) { return IsTrashedInBin(Op, Desc.Registry->GetMounts()); });
	}

	// The entry goes over to the other side.
	void TurnRound (MoveJob_T& Move)
	{
		RefusedOnce.erase(Move.Entry);
		if (Move.bRedo)
		{
			History.MarkRedone(Move.Entry, std::move(Move.Back));
		}
		else
		{
			History.MarkUndone(Move.Entry, std::move(Move.Back));
		}
		const HistoryEntry_D* const entry = History.Find(Move.Entry);
		if (entry != nullptr && entry->Ops.empty() && entry->Documents.empty())
		{
			History.Remove(Move.Entry);   // nothing would turn it round once more
		}
	}

	// Every operation and every document of an undo or a redo is through.
	void FinishMove (Ticket_T& Ticket)
	{
		MoveJob_T& move = *Ticket.Move;
		for (const DocumentPart_D& part : Ticket.Documents)
		{
			const DocumentRequest_D& request = *part.Requests.front();
			if (request.bRefused)
			{
				// Its stack does not fit the history any more: an older entry would take another's step.
				AddProblem(Ticket, part.Path, request.Reason);
				History.DropDocument(part.Id);
			}
		}
		if (const HistoryEntry_D* const entry = History.Find(move.Entry))
		{
			const auto selection = move.bRedo ? entry->SelectionAfter : entry->SelectionBefore;
			if (selection != nullptr)
			{
				for (const SelectionEntry_D& selected : *selection)
				{
					if (selected.Asset.IsValid())
					{
						Ticket.Outcome.Assets.push_back(selected.Asset);
					}
					else
					{
						Ticket.Outcome.Folders.push_back(selected.Path);
					}
				}
				if (Desc.Selection != nullptr)
				{
					Desc.Selection->Select(*selection, ~0u);
				}
			}
			TurnRound(move);
		}
		End(Ticket);
	}

	// What is selected now, the one with the focus last; the same object while nothing changes.
	[[nodiscard]] std::shared_ptr<const std::vector<SelectionEntry_D>> TakeSelection ()
	{
		if (Desc.Selection == nullptr)
		{
			return nullptr;
		}
		if (Selected == nullptr || SelectedRevision != Desc.Selection->GetRevision())
		{
			std::vector<SelectionEntry_D> entries = Desc.Selection->GetEntries();
			if (const SelectionEntry_D* const focused = Desc.Selection->GetFocused())
			{
				const auto place = std::ranges::find(entries, *focused);
				std::rotate(place, place + 1, entries.end());
			}
			Selected = std::make_shared<const std::vector<SelectionEntry_D>>(std::move(entries));
			SelectedRevision = Desc.Selection->GetRevision();
		}
		return Selected;
	}

	virtual void OnStepsDropped (const SAssetId& Document) override
	{
		History.DropDocument(Document);
		// The entry of a command that has not ended lists its steps only then. What it asked for and is not done yet comes
		// after this, and stays.
		for (Ticket_T& ticket : Tickets)
		{
			for (DocumentPart_D& part : ticket.Documents)
			{
				part.bDropped = part.bDropped
					|| (part.Id.Guid == Document.Guid
						&& std::ranges::all_of(part.Requests, &DocumentRequest_D::bEnded));
			}
		}
	}

	// ---- What is no operation ----

	void BeginCheckOut (Ticket_T& Ticket)
	{
		const std::shared_ptr<const CRegistryView> view = Desc.Registry->Acquire();
		auto job = std::make_shared<CheckOutJob_T>();
		for (const FString& path : Ticket.Paths)
		{
			const std::optional<std::filesystem::path> file = Desc.Registry->GetMounts().FromMountPath(path);
			CAssetWriter* const writer = Desc.Repairs != nullptr ? Desc.Repairs->GetWriterOf(FindMount(path)) : nullptr;
			if (!file.has_value() || !platform::Stat(*file).has_value())
			{
				AddProblem(Ticket, path, "its file is not there");
			}
			else if (writer == nullptr)
			{
				AddProblem(Ticket, path, "this process does not write it");
			}
			else if (Ticket.Command.Kind == AssetCommandKind_E::EditSource && platform::IsShellRunnable(*file))
			{
				AddProblem(Ticket, path, "it is a program, and would be started, not opened");
			}
			else
			{
				FilePair_D& pair = job->Files.emplace_back();
				pair.MountPath = path;
				pair.File = FString::FromPath(*file);
				pair.Provider = writer->FindProvider(path);
				const std::optional<std::filesystem::path> meta =
					Desc.Registry->GetMounts().FromMountPath(GetMetaPath(path));
				if (meta.has_value() && platform::Stat(*meta).has_value())
				{
					pair.Meta = FString::FromPath(*meta);
				}
			}
		}
		if (Ticket.Paths.empty())
		{
			AddProblem(Ticket, {}, "it is not among the assets any more");
		}
		if (!Ticket.Outcome.Problems.empty())
		{
			End(Ticket);
			return;
		}
		Ticket.Stage = Stage_E::UnderWay;
		Ticket.Outcome.State = AssetCommandState_E::Running;
		Ticket.CheckOut = job;
		Desc.WorkerPool->Submit(
			jobs::EWorkPriority::High, CancelGroup, [guard = FinishGuard_T(job), checkOut = job.get()] ()
		{
			CheckOutFiles(*checkOut);
			checkOut->bRan.store(true, std::memory_order_release);
		});
	}

	void TakeCheckOut (Ticket_T& Ticket)
	{
		const std::shared_ptr<CheckOutJob_T> job = std::move(Ticket.CheckOut);
		if (!job->bRan.load(std::memory_order_acquire))
		{
			Ticket.Stage = Stage_E::Waiting;   // dropped by a drain before it ran
			return;
		}
		Ticket.Outcome.Problems = std::move(job->Problems);
		AskForStatus();
		if (Ticket.Command.Kind == AssetCommandKind_E::EditSource && Ticket.Outcome.Problems.empty())
		{
			for (const FilePair_D& pair : job->Files)
			{
				const std::filesystem::path file = pair.File.ToPath();
				const platform::EShellOpen opened = Desc.OpenFile
					? Desc.OpenFile(file) ? platform::EShellOpen::Done : platform::EShellOpen::Failed
					: platform::OpenWithShell(file);
				if (opened != platform::EShellOpen::Done)
				{
					AddProblem(
						Ticket, pair.MountPath,
						opened == platform::EShellOpen::NoProgram ? "no program is set to open its kind"
							: opened == platform::EShellOpen::NotFound ? "its file is not there"
							: "it could not be opened");
				}
			}
		}
		End(Ticket);
	}

	void BeginBuilds (Ticket_T& Ticket)
	{
		if (Desc.BuildService == nullptr)
		{
			AddProblem(Ticket, {}, "nothing is built here");
			End(Ticket);
			return;
		}
		const bool bRetry = Ticket.Command.Kind == AssetCommandKind_E::RetryBuild;
		for (const AssetCommandItem_D& item : Ticket.Command.Items)
		{
			if (bRetry)
			{
				// It only allows a build that crashed or failed again, and nobody may ask for that asset: it is built here.
				Desc.BuildService->Retry(MakeAssetId64(item.Asset));
			}
			Ticket.Rebuilds.push_back({ item.Asset, 0u });
		}
		Ticket.Stage = Stage_E::UnderWay;
		Ticket.Outcome.State = AssetCommandState_E::Running;
		Ticket.Outcome.FilesTotal = static_cast<uint32>(Ticket.Rebuilds.size());
		PumpBuilds(Ticket);
	}

	// Asks for the next rebuilds, and takes the results of those that are done. True: one was.
	bool PumpBuilds (Ticket_T& Ticket)
	{
		const size_t before = Ticket.Rebuilds.size();
		std::erase_if(Ticket.Rebuilds, [&] (const Rebuild_D& Rebuild)
		{
			const RebuildResult_D result =
				Rebuild.Ticket != 0u ? Desc.BuildService->GetRebuildResult(Rebuild.Ticket) : RebuildResult_D {};
			if (result.bUnknown)
			{
				SAssetData data;
				const CRegistryView& view = Desc.Registry->Live();
				if (const std::optional<SRecordId> record = view.Find(Rebuild.Asset); record.has_value())
				{
					(void)view.GetRecord(*record, data);
				}
				++Ticket.Outcome.FilesDone;
				AddProblem(Ticket, data.MountPath, "nobody knows any more what came of its build: try again");
				return true;
			}
			if (!result.bDone)
			{
				return false;
			}
			++Ticket.Outcome.FilesDone;
			Ticket.RebuildMilliseconds += result.Milliseconds;
			bool bFailed = false;
			bool bOther = false;
			for (SDiagnostic problem : result.Problems)
			{
				if (problem.Code == kBuild002)
				{
					bOther = true;
					problem.Severity = ESeverity::Warning;   // of the builder: the asset has its new output
				}
				bFailed = bFailed || IsError(problem);
				Ticket.Outcome.Problems.push_back(std::move(problem));
			}
			if (!bFailed)
			{
				++(bOther ? Ticket.RebuiltOther : result.bIdentical ? Ticket.RebuiltAlike : Ticket.RebuiltFresh);
			}
			return true;
		});
		const bool bMoved = Ticket.Rebuilds.size() != before;
		for (size_t i = 0u; i < Ticket.Rebuilds.size() && i < kMaxRebuildsAtOnce;)
		{
			Rebuild_D& rebuild = Ticket.Rebuilds[i];
			if (rebuild.Ticket == 0u)
			{
				rebuild.Ticket = Desc.BuildService->Rebuild(MakeAssetId64(rebuild.Asset));
			}
			if (rebuild.Ticket == 0u)
			{
				AddProblem(Ticket, {}, "it is not among the assets any more");
				Ticket.Rebuilds.erase(Ticket.Rebuilds.begin() + static_cast<ptrdiff_t>(i));
				continue;
			}
			++i;
		}
		if (Ticket.Rebuilds.empty())
		{
			// What failed had no output to compare the new one with.
			Ticket.Remark = Ticket.Command.Kind == AssetCommandKind_E::Rebuild ? DescribeRebuilds(Ticket) : FString();
			End(Ticket);
			return true;
		}
		return bMoved;
	}

	// What the new outputs are beside the stored ones. A build that failed has none, and is told of by its problem.
	[[nodiscard]] static FString DescribeRebuilds (const Ticket_T& Ticket)
	{
		const uint32 built = Ticket.RebuiltAlike + Ticket.RebuiltOther + Ticket.RebuiltFresh;
		if (built != Ticket.Outcome.FilesTotal)
		{
			return built != 0u
				? FString::Format(". {} of {} are rebuilt", built, Ticket.Outcome.FilesTotal)
				: FString();
		}
		FString text;
		const auto add = [&] (uint32 Count, FStringView One, FStringView Several)
		{
			if (Count != 0u)
			{
				text += text.IsEmpty() ? ": " : ", ";
				text += built == 1u ? FString(One) : FString::Format("{} {}", Count, Several);
			}
		};
		add(Ticket.RebuiltAlike, "identical", "identical");
		add(Ticket.RebuiltOther, "not the same bytes as before, stored", "not the same bytes as before, stored");
		add(Ticket.RebuiltFresh, "there was nothing to compare with", "with nothing to compare with");
		return FString::Format("{}, {} ms", text, Ticket.RebuildMilliseconds);
	}

	void PinCode (Ticket_T& Ticket)
	{
		const std::shared_ptr<const CRegistryView> view = Desc.Registry->Acquire();
		if (Desc.CodeUses == nullptr || view == nullptr)
		{
			AddProblem(Ticket, {}, "the source code is not read here");
			End(Ticket);
			return;
		}
		CodePinResult_D result = PinCodeUses(*Desc.CodeUses, *view, Ticket.Command.Items);
		Ticket.Outcome.Problems = std::move(result.Refused);
		if (!result.Notice.IsEmpty())
		{
			Ticket.Remark = FString::Format(". {}", result.Notice);
		}
		End(Ticket);
	}

	// ---- The end of a ticket ----

	// What Ticket moved or made, for its redo. A folder is one thing, whatever is in it.
	[[nodiscard]] static std::vector<SelectionEntry_D> FindSelectionAfter (const Ticket_T& Ticket)
	{
		const std::vector<AssetCommandItem_D>& items = Ticket.Command.Items;
		std::vector<SelectionEntry_D> after;
		if (Ticket.Command.Kind == AssetCommandKind_E::Move)
		{
			for (const AssetCommandItem_D& item : items)
			{
				after.push_back(
					item.Asset.IsValid()
						? SelectionEntry_D { item.Asset, {} }
						: SelectionEntry_D { {}, IsLeftOut(Ticket.Outcome, item.From) ? item.From : item.To });
			}
			return after;
		}
		for (const FString& folder : Ticket.Outcome.Folders)
		{
			after.push_back({ {}, folder });
		}
		if (Ticket.Command.Kind != AssetCommandKind_E::Duplicate
			|| std::ranges::any_of(items, [] (const AssetCommandItem_D& Item) { return Item.Asset.IsValid(); }))
		{
			for (const SAssetId& asset : Ticket.Outcome.Assets)
			{
				after.push_back({ asset, {} });
			}
		}
		return after;
	}

	// Every operation and every document of Ticket is through: the documents have their say, and the history gets its entry.
	void Finish (Ticket_T& Ticket)
	{
		if (Ticket.Move != nullptr)
		{
			FinishMove(Ticket);
			return;
		}
		HistoryEntry_D entry;
		for (const DocumentPart_D& part : Ticket.Documents)
		{
			const DocumentRequest_D& request = *part.Requests.front();
			if (request.bRefused)
			{
				AddProblem(Ticket, part.Path, request.Reason);
			}
			else if (!part.bDropped)
			{
				entry.Documents.push_back(part.Id);
			}
		}
		const HistoryEntry_D* const pending = Ticket.bHasEntry ? History.Find(Ticket.Number) : nullptr;
		if (pending != nullptr)
		{
			entry.Ticket = Ticket.Number;
			entry.Text = Ticket.Text;
			entry.Ops = std::move(Ticket.Inverses);
			entry.Moved = Ticket.Outcome.Moved;
			entry.Command =
				TakesIdsAway(Ticket.Command.Kind) ? std::make_shared<const SAssetCommand>(Ticket.Command) : nullptr;
			entry.SelectionBefore = pending->SelectionBefore;
			entry.SelectionAfter = pending->SelectionBefore;
			if (!Ticket.Outcome.Assets.empty() || !Ticket.Outcome.Folders.empty())
			{
				entry.SelectionAfter =
					std::make_shared<const std::vector<SelectionEntry_D>>(FindSelectionAfter(Ticket));
			}
			const bool bUnfinished = IsUnfinished(Ticket);
			if (!entry.Documents.empty() || !entry.Ops.empty() || bUnfinished)
			{
				History.Complete(std::move(entry));
				History.SetUnfinished(Ticket.Number, bUnfinished);
				Ticket.bHasEntry = false;
			}
		}
		End(Ticket);
	}

	// An operation of Ticket stands in the journal, stopped halfway.
	[[nodiscard]] bool IsUnfinished (const Ticket_T& Ticket) const
	{
		if (Desc.Repairs == nullptr || Ticket.OpTickets.empty())
		{
			return false;
		}
		const std::vector<UnfinishedOp_D> unfinished = Desc.Repairs->GetUnfinishedOps();
		return std::ranges::any_of(unfinished, [&Ticket] (const UnfinishedOp_D& Op)
		{
			return Op.Ticket != 0u && std::ranges::find(Ticket.OpTickets, Op.Ticket) != Ticket.OpTickets.end();
		});
	}

	[[nodiscard]] static bool IsError (const SDiagnostic& Problem) { return Problem.Severity == ESeverity::Error; }

	// An asset and its meta are one; an error about no file counts by itself.
	[[nodiscard]] static size_t CountAssetsWithErrors (const std::vector<SDiagnostic>& Problems)
	{
		std::vector<FString> files;
		size_t others = 0u;
		for (const SDiagnostic& problem : Problems)
		{
			if (IsError(problem) && !problem.Subject.IsEmpty())
			{
				files.push_back(problem.Subject);
			}
			else if (IsError(problem))
			{
				++others;
			}
		}
		return CountAssets(files) + others;
	}

	// Says what became of Ticket, by its problems.
	void End (Ticket_T& Ticket)
	{
		if (Ticket.bHasEntry)
		{
			History.Remove(Ticket.Number);   // it did nothing
			Ticket.bHasEntry = false;
		}
		Ticket.Stage = Stage_E::Ended;
		Ticket.Written.clear();
		AssetCommandOutcome_D& outcome = Ticket.Outcome;
		std::ranges::stable_partition(outcome.Problems, IsError);
		const auto errors = static_cast<size_t>(std::ranges::count_if(outcome.Problems, IsError));
		if (errors == 0u)
		{
			outcome.State = AssetCommandState_E::Applied;
			outcome.FilesDone = outcome.FilesTotal;
			outcome.Text = DescribeSuccess(Ticket);
			// Whoever asked for this had not seen a refusal that came after it.
			const bool bUnseen = Status.bRefused && Ticket.Number <= LastTicketAtRefusal;
			if (bUnseen && !outcome.Text.IsEmpty())
			{
				Unseen = { Ticket.Number, outcome.Text, false, false, false, Ticket.bWarns };
				NextPassingPoll = 0u;   // it may have been waited for
			}
			else if (!bUnseen && (!outcome.Text.IsEmpty() || Status.bRefused))
			{
				Status = {
					outcome.Text.IsEmpty() ? 0u : Ticket.Number, outcome.Text, false, false, false, Ticket.bWarns
				};
			}
			return;
		}
		outcome.State = Ticket.bGivenUp ? AssetCommandState_E::NotApplied : AssetCommandState_E::Refused;
		outcome.Text = Ticket.bAsksPerson
			? outcome.Problems.front().Message
			: FString::Format("{}: {}", DescribeFailure(Ticket), DescribeProblem(outcome.Problems.front()));
		if (Ticket.Command.Kind == AssetCommandKind_E::Save && outcome.FilesTotal > 1u)
		{
			outcome.Text += FString::Format(" ({} of {} files)", errors, outcome.FilesTotal);
		}
		else if (const size_t assets = CountAssetsWithErrors(outcome.Problems); assets > 1u)
		{
			outcome.Text += FString::Format(" (and {} more)", assets - 1u);
		}
		outcome.Text += Ticket.Remark;
		if (Ticket.Command.Kind == AssetCommandKind_E::Save && Ticket.Move == nullptr && outcome.FilesTotal == 0u)
		{
			TellDocuments(Ticket);
		}
		SayRefused(Ticket);
		if (Ticket.Passing.Problems == errors)
		{
			Ticket.Passing.Ticket = Ticket.Number;
			Ticket.Passing.StaysUntil = platform::MakeDeadline(kMinPassingSeconds);
			Passing.push_back(Ticket.Passing);
		}
	}

	// Whether the line or a document still says it.
	[[nodiscard]] bool IsShown (const Passing_D& Refusal) const
	{
		if (Status.bRefused && Status.Ticket == Refusal.Ticket)
		{
			return true;
		}
		return Desc.Documents != nullptr
			&& std::ranges::any_of(
				Desc.Documents->GetDocuments(),
				[&Refusal] (const CDataDocument* Document) { return Document->GetStatus().Contains(Refusal.Why); });
	}

	// A worker asks for the files of what is shown: once a second at most, and never for two answers at a time.
	void AskForHeldFiles (uint64 Now)
	{
		if (HeldAsk != nullptr)
		{
			if (!HeldAsk->bFinished.load(std::memory_order_acquire))
			{
				return;
			}
			for (Passing_D& refusal : Passing)
			{
				const auto asked = std::ranges::find(HeldAsk->Refusals, refusal.Ticket, &Passing_D::Ticket);
				refusal.bFilesFree = refusal.bFilesFree || (asked != HeldAsk->Refusals.end() && asked->bFilesFree);
			}
			HeldAsk.reset();
			NextHeldAsk = platform::MakeDeadline(kHeldPollSeconds);
		}
		auto job = std::make_shared<HeldJob_T>();
		if (Now >= NextHeldAsk)
		{
			std::ranges::copy_if(Passing, std::back_inserter(job->Refusals), [Now] (const Passing_D& Refusal)
			{
				return !Refusal.Files.empty() && !Refusal.bFilesFree && Now >= Refusal.StaysUntil;
			});
		}
		if (job->Refusals.empty())
		{
			return;
		}
		HeldAsk = job;
		Desc.WorkerPool->Submit(
			jobs::EWorkPriority::Normal, CancelGroup, [guard = FinishGuard_T(job), asked = job.get()] ()
		{
			for (Passing_D& refusal : asked->Refusals)
			{
				refusal.bFilesFree = AreFree(refusal.Files);
			}
		});
	}

	// nullopt: it is not known yet.
	[[nodiscard]] std::optional<bool> IsOver (const Passing_D& Refusal) const
	{
		if (!Refusal.Files.empty() && !Refusal.bFilesFree)
		{
			return false;   // or nobody knows yet, and AskForHeldFiles hears of it in its own time
		}
		if (Refusal.Mount == InvalidMountId)
		{
			return true;
		}
		const std::optional<FString> refusal = Desc.Repairs->GetRewriteRefusal(Refusal.Mount);
		return refusal.has_value() ? std::optional(refusal->IsEmpty()) : std::nullopt;
	}

	// Takes the refusals away whose reason has gone, from the line and from the documents that say the same.
	void ForgetPassed ()
	{
		const uint64 now = platform::ReadTimestamp();
		if (Passing.empty() || now < NextPassingPoll)
		{
			return;
		}
		NextPassingPoll = platform::MakeDeadline(kPassingPollSeconds);
		std::erase_if(
			Passing, [this] (const Passing_D& Refusal) { return !Refusal.Files.empty() && !IsShown(Refusal); });
		AskForHeldFiles(now);
		std::erase_if(Passing, [&] (const Passing_D& Refusal)
		{
			const std::optional<bool> over = now < Refusal.StaysUntil ? false : IsOver(Refusal);
			if (!over.has_value())
			{
				NextPassingPoll = now;   // the answer is there with the next frame, and too old by the next poll
			}
			if (!over.value_or(false))
			{
				return false;
			}
			if (Status.bRefused && Status.Ticket == Refusal.Ticket)
			{
				Status = std::exchange(Unseen, {});
			}
			if (Desc.Documents != nullptr)
			{
				for (CDataDocument* document : Desc.Documents->GetDocuments())
				{
					if (document->GetStatus().Contains(Refusal.Why))
					{
						document->SetStatus({}, false);
					}
				}
			}
			return true;
		});
	}

	// A save that did not even begin: each of its documents says so, as it does of one that failed.
	void TellDocuments (const Ticket_T& Ticket) const
	{
		for (const AssetCommandItem_D& item : Ticket.Command.Items)
		{
			CDataDocument* const document = Desc.Documents != nullptr ? Desc.Documents->Find(item.Asset) : nullptr;
			if (document != nullptr)
			{
				document->SetStatus(Ticket.Outcome.Text, true);
			}
		}
	}

	// "Moved 3 assets."; empty: the status line has nothing to say, as of an edit, which shows where it was made.
	[[nodiscard]] static FString DescribeSuccess (const Ticket_T& Ticket)
	{
		if (Ticket.Move != nullptr)
		{
			return FString::Format("{}: {}.", Ticket.Move->bRedo ? "Redid" : "Undid", Ticket.Text);
		}
		if (Ticket.Command.Kind == AssetCommandKind_E::Edit)
		{
			return {};
		}
		FString text = Ticket.Done.IsEmpty() ? Conjugate(Ticket.Text, &Words_D::Done) : Ticket.Done;
		if (Ticket.Remark.IsEmpty() || !Ticket.Remark.EndsWith("."))
		{
			text += Ticket.Remark;
			return text + ".";
		}
		return text + (Ticket.Remark.StartsWith(".") ? "" : ".") + Ticket.Remark;
	}

	[[nodiscard]] static FString DescribeFailure (const Ticket_T& Ticket)
	{
		if (Ticket.Move != nullptr)
		{
			return Ticket.Move->bRedo ? "Not redone" : "Not undone";
		}
		const Words_D* const words = FindWords(Ticket.Text);
		return words != nullptr && Ticket.Command.Kind != AssetCommandKind_E::Edit
			? FString(words->Not)
			: FString("Not applied");
	}

	void SayRefused (const Ticket_T& Ticket)
	{
		Status = { Ticket.Number, Ticket.Outcome.Text, true, false };
		Unseen = {};
		LastTicketAtRefusal = LastTicket;
	}

	void GiveUp (Ticket_T& Ticket)
	{
		Ticket.Stage = Stage_E::Ended;
		Ticket.Outcome.State = AssetCommandState_E::NotApplied;
		Ticket.Outcome.Text = FString::Format("Not applied: {}", kClosing);
		if (!Ticket.bPlan)
		{
			SayRefused(Ticket);
		}
	}

	// ---- What a person sees ----

	[[nodiscard]] bool IsAtWork (const Ticket_T& Ticket) const
	{
		return !Ticket.bPlan && Ticket.Stage != Stage_E::Ended;
	}

	// An edit is not told of: it is over within a frame or two, and stands where it was made.
	[[nodiscard]] bool IsTold (const Ticket_T& Ticket) const
	{
		return IsAtWork(Ticket) && (Ticket.Move != nullptr || Ticket.Command.Kind != AssetCommandKind_E::Edit);
	}

	[[nodiscard]] uint32 CountFilesDone (const Ticket_T& Ticket) const
	{
		const std::optional<uint32> done = CountDone(Ticket, Ticket.FileSteps);
		return done.has_value() ? Ticket.FilesBefore + *done : Ticket.Outcome.FilesDone;
	}

	// Of the steps that Which names, those that are done of the operation that runs for Ticket. Empty: none runs.
	[[nodiscard]] std::optional<uint32> CountDone (const Ticket_T& Ticket, const std::vector<bool>& Which) const
	{
		if (Desc.Repairs == nullptr || Ticket.FileSteps.empty())
		{
			return std::nullopt;
		}
		const RunningOp_D running = Desc.Repairs->GetRunningOp();
		if (std::ranges::find(Ticket.OpTickets, running.Ticket) == Ticket.OpTickets.end())
		{
			return std::nullopt;
		}
		const size_t steps =
			running.StepsDone != Ticket.StepsBefore ? std::min<size_t>(running.StepsDone, Which.size()) : 0u;
		return static_cast<uint32>(std::count(Which.begin(), Which.begin() + static_cast<ptrdiff_t>(steps), true));
	}

	// The .meta files that the operation of Ticket writes now: those before its first file, as a copy has them, or those behind
	// its last. Null: a file of it is done, and another is not.
	[[nodiscard]] const std::vector<bool>* FindMetaSteps (const Ticket_T& Ticket) const
	{
		const std::optional<uint32> files = CountDone(Ticket, Ticket.FileSteps);
		if (!files.has_value())
		{
			return nullptr;
		}
		if (*files == static_cast<uint32>(std::ranges::count(Ticket.FileSteps, true)))
		{
			return &Ticket.MetaSteps;
		}
		return *files == 0u && CountDone(Ticket, Ticket.FirstMetaSteps).value_or(0u) != 0u
			? &Ticket.FirstMetaSteps
			: nullptr;
	}

	// How far the operation of Ticket is. Thousands of .meta files take as long as the files do, and the count of those stands
	// still meanwhile.
	void NoteSteps (Ticket_T& Ticket) const
	{
		if (Ticket.StepsBefore.has_value() && Desc.Repairs != nullptr)
		{
			const RunningOp_D running = Desc.Repairs->GetRunningOp();
			if (running.StepsDone != Ticket.StepsBefore && running.Ticket != 0u
				&& std::ranges::find(Ticket.OpTickets, running.Ticket) != Ticket.OpTickets.end())
			{
				Ticket.StepsBefore.reset();
			}
		}
		const std::vector<bool>* const metas = FindMetaSteps(Ticket);
		if (metas == nullptr || std::ranges::find(*metas, true) == metas->end())
		{
			Ticket.TellsMetasFrom = 0u;
		}
		else if (Ticket.TellsMetasFrom == 0u)
		{
			Ticket.TellsMetasFrom = platform::MakeDeadline(kMetasUntoldSeconds);
		}
	}

	[[nodiscard]] FString DescribeMetas (const Ticket_T& Ticket) const
	{
		if (Ticket.TellsMetasFrom == 0u || platform::ReadTimestamp() < Ticket.TellsMetasFrom)
		{
			return {};
		}
		const std::vector<bool>* const metas = FindMetaSteps(Ticket);
		return metas != nullptr
			? FString::Format(
				", writing .meta files: {} of {}", GroupDigits(CountDone(Ticket, *metas).value_or(0u)),
				GroupDigits(static_cast<uint32>(std::ranges::count(*metas, true))))
			: FString();
	}

	// "0 of 3,000". Before its first step an operation looks at every file that it is about.
	[[nodiscard]] FString DescribeProgress (const Ticket_T& Ticket) const
	{
		const std::vector<bool> any(Ticket.FileSteps.size(), true);
		return Ticket.FilesBefore == 0u && CountDone(Ticket, any) == 0u
			? FString::Format("checking {} files", GroupDigits(Ticket.Outcome.FilesTotal))
			: FString::Format(
				"{} of {}{}", GroupDigits(CountFilesDone(Ticket)), GroupDigits(Ticket.Outcome.FilesTotal),
				DescribeMetas(Ticket));
	}

	[[nodiscard]] AssetCommandStatus_D GetStatus () const
	{
		const auto isTold = [this] (const Ticket_T& Ticket) { return IsTold(Ticket); };
		const auto head = std::ranges::find_if(Tickets, isTold);
		if (head == Tickets.end())
		{
			AssetCommandStatus_D status = Status;
			const HistoryEntry_D* const last = FindNext(false);
			status.bCanUndo = !status.bRefused && last != nullptr && last->Ticket == status.Ticket;
			return status;
		}
		AssetCommandStatus_D status;
		status.Ticket = head->Number;
		const auto waiting = static_cast<uint32>(std::ranges::count_if(Tickets, isTold)) - 1u;
		if (head->Move != nullptr)
		{
			status.Text = FString::Format("{}: {}", head->Move->bRedo ? "Redoing" : "Undoing", head->Text);
		}
		else if ((WritesFiles(*head) || head->Stage == Stage_E::Waiting) && !CanPlan())
		{
			status.Text = FString::Format("Waiting for Git: {}", head->Text);
		}
		else
		{
			status.Text = Conjugate(head->Text, &Words_D::Doing);
		}
		if (head->Outcome.State == AssetCommandState_E::Running && head->Outcome.FilesTotal > 1u)
		{
			status.Text += FString::Format(": {}", DescribeProgress(*head));
		}
		if (waiting != 0u)
		{
			status.Text += FString::Format(" ({} more waiting)", waiting);
		}
		return status;
	}

	// ---- The pump ----

	// Takes what the workers and the documents finished, and starts what can start. True: something went on, and the pool may
	// have new work.
	bool Pump ()
	{
		if (bQuiesced)
		{
			return false;
		}
		if (Desc.Repairs != nullptr)
		{
			Desc.Repairs->PumpOps();
		}
		ForgetPassed();
		bool bMoved = false;
		for (Ticket_T& ticket : Tickets)
		{
			if (ticket.Stage == Stage_E::Ended)
			{
				continue;
			}
			NoteSteps(ticket);
			if (ticket.Planned != nullptr && ticket.Planned->bFinished.load(std::memory_order_acquire))
			{
				bMoved = true;
				TakePlan(ticket);
			}
			else if (ticket.CheckOut != nullptr && ticket.CheckOut->bFinished.load(std::memory_order_acquire))
			{
				bMoved = true;
				TakeCheckOut(ticket);
			}
			else if (!ticket.Rebuilds.empty())
			{
				bMoved = PumpBuilds(ticket) || bMoved;
			}
			else if (ticket.Stage == Stage_E::UnderWay && !ticket.Documents.empty() && ticket.OpsLeft == 0u
				&& HaveDocumentsEnded(ticket))
			{
				bMoved = true;
				Finish(ticket);
			}
		}
		return StartWaiting() || bMoved;
	}

	void Quiesce ()
	{
		if (bQuiesced)
		{
			return;
		}
		CheckOwnerThread();
		if (Desc.Repairs != nullptr)
		{
			Desc.Repairs->EndOps();   // the one that runs is told of, and its documents follow
		}
		bQuiesced = true;
		Alive.reset();
		(void)Desc.WorkerPool->Cancel(CancelGroup);
		// What no worker has begun is dropped already (its guard says finished); what one makes is waited for.
		(void)Desc.WorkerPool->PumpUntil([this]
		{
			return std::ranges::all_of(Tickets, [] (const Ticket_T& Ticket)
			{
				return (Ticket.Planned == nullptr || Ticket.Planned->bFinished.load(std::memory_order_acquire))
					&& (Ticket.CheckOut == nullptr || Ticket.CheckOut->bFinished.load(std::memory_order_acquire));
			}) && (HeldAsk == nullptr || HeldAsk->bFinished.load(std::memory_order_acquire));
		});
		for (const std::shared_ptr<SaveJob_T>& save : SavesUnderWay)
		{
			if (CDataDocument* const document = Desc.Documents->Find(save->Document))
			{
				document->EndSave(save->Save, false);
			}
		}
		SavesUnderWay.clear();
		for (Ticket_T& ticket : Tickets)
		{
			if (ticket.Stage != Stage_E::Ended)
			{
				GiveUp(ticket);
			}
		}
		History.Clear();
		if (Desc.Documents != nullptr)
		{
			Desc.Documents->SetCommands(nullptr);
		}
	}

	// Whether something is under way that ends without this thread's doing.
	[[nodiscard]] bool HasOps () const { return Desc.Repairs != nullptr && Desc.Repairs->CountOps() != 0u; }

	AssetCommandsDesc_D Desc;
	uint64 CancelGroup = 0u;
	std::list<Ticket_T> Tickets;   // by number, the newest last; one that is open stays where it is
	uint64 LastTicket = 0u;
	CommandHistory_T History;
	std::map<uint64, std::shared_ptr<MoveJob_T>> Halfway;   // by entry: undone, or done again, only in part
	std::set<uint64> RefusedOnce;                           // entries whose last undo or redo wrote nothing, since a file was not as it had left it
	std::map<SGuid, StoppedOp_D> Stopped;
	std::vector<std::shared_ptr<SaveJob_T>> SavesUnderWay;       // in the order of the queue
	std::map<uint64, std::shared_ptr<const OnDone_T>> OpenOps;   // of ours in the queue, by number, with who is told of the end
	std::pair<uint64, uint32> LastProgress;                      // IsWriting's: of which operation how many steps were done
	uint64 StandsFrom = 0u;                                      // a timestamp: from then on the VCS is taken to keep that one
	std::shared_ptr<const std::vector<SelectionEntry_D>> Selected;
	uint64 SelectedRevision = 0u;
	AssetCommandStatus_D Status;       // of the last ticket that said something, for when none is at work
	uint64 LastTicketAtRefusal = 0u;   // LastTicket when Status became one
	AssetCommandStatus_D Unseen;       // what went well behind one, for when it goes by itself
	std::vector<Passing_D> Passing;
	uint64 NextPassingPoll = 0u;                             // a timestamp
	std::shared_ptr<HeldJob_T> HeldAsk;                      // under way, or its answer is not taken yet
	uint64 NextHeldAsk = 0u;                                 // a timestamp
	std::shared_ptr<int> Alive = std::make_shared<int>(0);   // what the queue still holds of ours asks it
	bool bQuiesced = false;                                  // from then on nothing of Desc is touched
};


AssetCommands_T::AssetCommands_T (const AssetCommandsDesc_D& Desc)
	: Impl(std::make_unique<Impl_T>(Desc))
{
	Impl->CheckOwnerThread();
}

AssetCommands_T::~AssetCommands_T ()
{
	Impl->Quiesce();
}

uint64 AssetCommands_T::RequestPlan (SAssetCommand Command)
{
	Impl->CheckOwnerThread();
	Ticket_T& ticket = Impl->AddTicket(true, std::move(Command));
	if (ticket.Stage != Stage_E::Ended)
	{
		Impl->Describe(ticket);
		ticket.PlanDeadline = platform::MakeDeadline(kMaxPlanWaitSeconds);
		(void)Impl->StartWaiting();
	}
	return ticket.Number;
}

const AssetCommandPlan_D* AssetCommands_T::GetPlan (uint64 Ticket) const
{
	Impl->CheckOwnerThread();
	const Ticket_T* const ticket = Impl->Find(Ticket);
	return ticket != nullptr ? ticket->Plan.get() : nullptr;
}

uint64 AssetCommands_T::Submit (SAssetCommand Command)
{
	Impl->CheckOwnerThread();
	return Impl->TakeCommand(std::move(Command));
}

AssetCommandOutcome_D AssetCommands_T::GetOutcome (uint64 Ticket) const
{
	Impl->CheckOwnerThread();
	const Ticket_T* const ticket = Impl->Find(Ticket);
	AssetCommandOutcome_D outcome;
	if (ticket == nullptr)
	{
		outcome.State = AssetCommandState_E::Forgotten;
		if (Ticket == 0u && Impl->Desc.Repairs != nullptr)
		{
			outcome.Problems = Impl->Desc.Repairs->GetLeftAtStart();   // of the start's line, which has no command
		}
		return outcome;
	}
	outcome = ticket->Outcome;
	if (ticket->Stage != Stage_E::Ended)
	{
		outcome.FilesDone = Impl->CountFilesDone(*ticket);
	}
	return outcome;
}

AssetCommandStatus_D AssetCommands_T::GetStatus () const
{
	Impl->CheckOwnerThread();
	return Impl->GetStatus();
}

void AssetCommands_T::DismissStatus ()
{
	Impl->CheckOwnerThread();
	Impl->Status = {};
}

bool AssetCommands_T::IsTouched (const SAssetId& Asset, FStringView MountPath) const
{
	Impl->CheckOwnerThread();
	return Impl->FindHolder(Asset, MountPath) != nullptr;
}

uint32 AssetCommands_T::CountCommands () const
{
	Impl->CheckOwnerThread();
	return static_cast<uint32>(
		std::ranges::count_if(Impl->Tickets, [this] (const Ticket_T& Ticket) { return Impl->IsAtWork(Ticket); }));
}

void AssetCommands_T::Pump ()
{
	Impl->CheckOwnerThread();
	(void)Impl->Pump();
}

AssetCommandOutcome_D AssetCommands_T::WaitFor (uint64 Ticket)
{
	Impl->CheckOwnerThread();
	bool bMoved = false;
	const auto done = [this, Ticket, &bMoved]
	{
		if (Impl->Desc.Documents != nullptr && Impl->Desc.Documents->HasPending())
		{
			bMoved = Impl->Desc.Documents->ApplyPending() != 0u;   // no frame begins meanwhile
		}
		bMoved = Impl->Pump() || bMoved;
		const Ticket_T* const ticket = Impl->Find(Ticket);
		return ticket == nullptr || ticket->Stage == Stage_E::Ended;
	};
	const auto isCheckingOut = [this]
	{
		return Impl->Desc.Documents != nullptr
			&& std::ranges::any_of(Impl->Desc.Documents->GetDocuments(), [this] (const CDataDocument* Document)
		{
			return Impl->Desc.Documents->IsCheckingOut(Document->GetId());
		});
	};
	for (;;)
	{
		bMoved = false;
		if (Impl->HasOps())
		{
			// The registry has to commit what one operation wrote before the next is planned.
			if (Impl->Desc.Repairs->WaitForOps(done, -1.0))
			{
				break;
			}
			if (Impl->HasOps() && !bMoved)
			{
				break;   // nothing here can start them
			}
			continue;
		}
		const Ticket_T* const waiting = Impl->Find(Ticket);
		if (waiting != nullptr && Impl->WaitsForRegistry(*waiting))
		{
			(void)Impl->Desc.Registry->WaitForInitialScan();
			(void)Impl->Desc.Registry->WaitUntilSettled();
			if (Impl->WaitsForRegistry(*waiting))
			{
				break;   // its commits are paused: nothing here can end that
			}
			continue;
		}
		if (waiting != nullptr && Impl->WaitsForCommit(*waiting))
		{
			(void)Impl->Desc.Registry->WaitUntilSettled();
			continue;
		}
		if (waiting != nullptr && Impl->WaitsForVcs(*waiting))
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));   // no worker's end tells of the answer
			continue;
		}
		if (waiting != nullptr && !waiting->Rebuilds.empty())
		{
			// What a worker built is committed where the service is pumped, as in every frame of a host.
			if (Impl->Desc.BuildService->PumpUntil(done) || !bMoved)
			{
				break;
			}
			continue;
		}
		// The pool gives up when it was idle before it asked; what it was handed since is one more reason to wait.
		if (Impl->Desc.WorkerPool->PumpUntil(done) || (!bMoved && !isCheckingOut() && !Impl->HasOps()))
		{
			break;
		}
	}
	return GetOutcome(Ticket);
}

FString AssetCommands_T::DescribeUndo () const
{
	Impl->CheckOwnerThread();
	const HistoryEntry_D* const entry = Impl->FindNext(false);
	return entry != nullptr ? entry->Text : FString();
}

FString AssetCommands_T::DescribeRedo () const
{
	Impl->CheckOwnerThread();
	const HistoryEntry_D* const entry = Impl->FindNext(true);
	return entry != nullptr ? entry->Text : FString();
}

uint64 AssetCommands_T::Undo ()
{
	Impl->CheckOwnerThread();
	return Impl->MoveInHistory(false);
}

uint64 AssetCommands_T::UndoIfLast (uint64 Ticket)
{
	Impl->CheckOwnerThread();
	const HistoryEntry_D* const last = Impl->FindNext(false);
	return last != nullptr && last->Ticket == Ticket ? Impl->MoveInHistory(false) : 0u;
}

uint64 AssetCommands_T::Redo ()
{
	Impl->CheckOwnerThread();
	return Impl->MoveInHistory(true);
}

void AssetCommands_T::DropWaiting ()
{
	Impl->CheckOwnerThread();
	Impl->DropWaiting();
}

bool AssetCommands_T::IsWriting ()
{
	Impl->CheckOwnerThread();
	return Impl->IsWriting();
}

void AssetCommands_T::Quiesce ()
{
	Impl->Quiesce();
}
}
#endif
