#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Enum.h"
#include "Assets/AssetId.h"
#include "Assets/Browsing/FolderSteps.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/OpJournal.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/ReflectedAccess.h"


/**
 * Planning and running the asset commands (design §12's head, §12.6): one runner, one queue and one list of tickets for
 * panels, menus, keys, dialogs, the smoke test and AssetTool's verbs. Dev builds only.
 *
 * - A plan (RequestPlan, GetPlan) is made on a worker over an acquired registry view and writes nothing: it lists and stats
 *   files. It reads and hashes the metas and documents that the command would write (SAssetOpStep::PriorHash), but it neither
 *   hashes nor copies what would be moved, copied or deleted: that is hashed when the operation runs (HashStepFiles). It is
 *   what a dialog and `--dry-run` show.
 * - Submit plans the command again and never trusts a plan that somebody was shown. Everything that writes files, a save
 *   included, is an operation in the queue of the owner root's CAssetRepairs, the one worker that writes under a content
 *   folder, in the order submitted; edits of open documents apply on the main thread at frame start, through CDocumentSet.
 *   What changed since the plan is found by the operation's own preconditions: it is planned again, at most kMaxReplans
 *   times, and is NotApplied then.
 * - Undo and Redo go over one history for the project and the session (CommandHistory.h), whichever panel has the focus.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::assets
{
class AssetSelection_T;   // Assets/Browsing/AssetSelection.h
class CAssetRegistry;
class CAssetRepairs;
class CBuildService;
class CDocumentSet;
class CodeUses_T;         // Assets/Meta/CodeUses.h
class VcsStatusTable_T;   // Assets/Vcs/VcsStatusTable.h
struct CsvDiff_D;         // Assets/Meta/CsvMerge.h

// How many tickets are remembered, plans and commands together: GetOutcome answers Forgotten for an older one.
inline constexpr uint32 kMaxOutcomes = 256u;
// How often a command whose files changed since its plan is planned again before it is given up; an undo never is.
inline constexpr uint32 kMaxReplans = 2u;
// Above this many assets a move asks first, and a value dragged over them is applied at its release only.
inline constexpr uint32 kLargeEditAssets = 20u;

enum class AssetUseKind_E : uint8
{
	Reference,   // of the asset by its id, in a document or a meta
	Path,        // of the file by its path: a glTF's URI, a build input
	Row,         // of a row
	Code         // by the source code (CodeUses.h)
};


// Who uses what a command touches: one line of a dialog's list.
struct AssetUse_D
{
	SAssetId User;      // invalid for code
	FString UserPath;   // the user's mount path (a row's with "#<key>"); of code, the file as CodeUse_D names it
	FString Where;      // the field path; of code, "<line>:<column>"
	AssetUseKind_E Kind = AssetUseKind_E::Reference;
	FString LeadsTo;        // Delete: the mount path of the asset that it finds then; empty: nothing
	bool bFormer = false;   // LeadsTo: as that asset's meta says that it had the name or the path before, not by the id ledger

	[[nodiscard]] bool operator== (const AssetUse_D&) const = default;
};


// One line of a plan that the user can tick or change. What it is about, by kind, stands at AssetCommandPlan_D.
struct PlanChoice_D
{
	FString Subject;                   // a file, label or referrer
	FString Proposed;                  // the name or path it gets
	std::vector<FString> Candidates;   // what it may be instead (ConfirmRename), or what is in its way (Import)
	FString Refusal;                   // why this line cannot be done; empty: it can
	uint32 Uses = 0u;
	bool bSelected = true;

	[[nodiscard]] bool operator== (const PlanChoice_D&) const = default;
};


/**
 * What a command would do, and what a person should know before it does: a dialog and `--dry-run` show it. Nothing is written.
 *
 * The steps stand in Op (files) or in Edits (open documents), never in both. Choices, by kind, in the order of the command's
 * items where it names them:
 *
 *   Import             Subject: the file on disk. Proposed: the mount path it gets, a free one. Candidates: empty when every
 *                      name is free; else its own place, where it goes when it replaces what is there, also when only a file
 *                      that comes with it finds its name taken, or a meta lies there without its file: the Notes name those
 *                      while nobody has decided. Uses: how many files come with it. Refusal: a URI that leaves the folder, a
 *                      broken meta
 *   Duplicate          of a folder, one line per primary asset whose name would exist twice. Subject: that name. Proposed: the
 *                      next free one
 *   ReplaceReferences  Subject: a referrer's mount path, of a cell and of code with the line (`/Project/Data/Prices.csv:14`).
 *                      Refusal: a CSV table, a glTF, code
 *   ExtractMaterials   Subject: the label. Proposed: the mount path of its new file; of one that is remapped already its
 *                      target, with a Refusal that says so
 *   ConfirmRename      Subject: the label that is gone. Candidates: the new labels of its kind that nothing refers to.
 *                      Proposed: the only one of them, else empty
 *
 * Whoever shows the plan writes a line back into the item it stands for: an unticked line's item goes, a changed Proposed is
 * the item's To, a referrer the item's From.
 */
struct AssetCommandPlan_D
{
	std::vector<SDiagnostic> Refusals;   // not empty: it cannot be done, and Submit refuses with them
	std::vector<AssetUse_D> Uses;        // who uses what the command touches
	std::vector<FString> LeftBehind;     // mount paths: used by path by what moves or is copied, and not coming along
	// Those of LeftBehind whose name another file has where it is looked for then, with that file's mount path: it is used. It is
	// there already, or goes there by the same command.
	std::map<FString, FString> Instead;
	std::vector<FString> GoAlong;          // where something breaks by that: what bMoveTogether would take along
	FString WhyNotTogether;                // where something breaks by that: bMoveTogether would be refused, and why
	std::vector<FString> DirtyDocuments;   // mount paths: open with unsaved changes, and to be saved first
	std::vector<FString> Notes;            // sentences: what the command does beside what its name says
	std::vector<FString> LeftOut;          // mount paths: items that it goes on without; a note says why
	FString TextWithoutThem;               // with LeftOut: what DescribeAssetCommand says of the other items
	std::vector<PlanChoice_D> Choices;
	std::shared_ptr<const CsvDiff_D> Csv;   // ImportCsv
	SAssetOp Op;                            // files: what would run; its steps are the file list, without hashes
	// Open documents: the edits by target, one group and one entry of the history.
	std::vector<std::pair<SAssetId, reflect::SReflectedEdit>> Edits;
};


// What the Notes of a deletion say of the uses that find another asset then (AssetUse_D::LeadsTo): a sentence for each asset.
[[nodiscard]] FRT_CORE_API std::vector<FString> DescribeLedgerLeads (std::span<const AssetUse_D> Uses);

// "uses the 'Rock.png' that is there already", or "that goes there too", of what is copied or moved without Path, one of
// LeftBehind; empty: no file is.
[[nodiscard]] FRT_CORE_API FString DescribeInstead (const AssetCommandPlan_D& Plan, const FString& Path);


enum class AssetCommandState_E : uint8
{
	Queued,
	Running,
	Applied,      // done; of a plan: made, and nothing refuses the command (a line may still wait for a decision)
	Refused,      // an error stopped it, and Problems say why; others of its files may be written (a save's Text says so)
	NotApplied,   // given up: what it was planned over changed each time, or an operation could not be finished
	Forgotten     // more than kMaxOutcomes tickets ago, or never a ticket
};


struct AssetCommandOutcome_D
{
	AssetCommandState_E State = AssetCommandState_E::Queued;
	FString Text;   // one line, as the status line shows it: "Moved 3 assets."
	uint32 FilesDone = 0u;
	uint32 FilesTotal = 0u;
	std::vector<SDiagnostic> Problems;
	// Items of the command that it was done without, and Problems say why: mount paths, of an import the files outside.
	std::vector<FString> LeftOut;
	std::vector<SAssetId> Assets;   // what was made or moved: selected afterwards
	std::vector<FString> Folders;   // that were made, without those in them; one is selected with all that is in it
	// The folders that it moves, an undo and a redo too: known before it begins, and true once it is Applied. Whoever names a
	// folder by its path follows them.
	std::vector<FolderStep_D> Moved;
};


// The one line that says what the commands do now, the same in every panel.
struct AssetCommandStatus_D
{
	uint64 Ticket = 0u;   // the command that Text is about; 0: there is nothing to say, but for bOfStart
	FString Text;
	// Drawn red, until DismissStatus or the next command's end. One that names a state that passes, as a version control system
	// that is changing the files, goes when that has ended.
	bool bRefused = false;
	bool bCanUndo = false;   // it is the history's last entry
	// Of no command (Ticket is 0): the start finished what an earlier process had begun. It stays until DismissStatus, or until
	// there is something to say of a command. With bWarns, GetOutcome(0) has the files that it left as they are.
	bool bOfStart = false;
	// Drawn as a warning: the command is done, and Text says what is not as it should be.
	bool bWarns = false;

	[[nodiscard]] bool operator== (const AssetCommandStatus_D&) const = default;
};


/**
 * What the runner works with. Registry and WorkerPool are required, and all of it must outlive the runner, or its Quiesce.
 * What is null is not there in this process, and a command that needs it is refused with the reason.
 */
struct AssetCommandsDesc_D
{
	CAssetRegistry* Registry = nullptr;
	jobs::CWorkerPool* WorkerPool = nullptr;
	CAssetRepairs* Repairs = nullptr;          // whose queue the operations join, and whose writers they are; null: read-only
	CDocumentSet* Documents = nullptr;         // the editor's open documents
	CodeUses_T* CodeUses = nullptr;            // what the source code names
	VcsStatusTable_T* StatusTable = nullptr;   // asked again after a command wrote
	CBuildService* BuildService = nullptr;     // Rebuild, RetryBuild
	AssetSelection_T* Selection = nullptr;     // kept with an entry of the history, and restored with it
	// EditSource: opens File with the program that the system has for it, false when it could not. Empty: the platform's own
	// way (platform::OpenWithShell). A test and a scripted run give theirs, since neither may start a program.
	std::function<bool(const std::filesystem::path& File)> OpenFile;
};


/**
 * Main thread only, every function (asserted). A ticket is never 0 and never given twice; plans and commands draw them from
 * one row. GetOutcome and WaitFor take a plan's ticket too: Queued or Running until the plan is there.
 */
class FRT_CORE_API AssetCommands_T
{
public:
	explicit AssetCommands_T (const AssetCommandsDesc_D& Desc);
	~AssetCommands_T ();
	AssetCommands_T (const AssetCommands_T&) = delete;
	AssetCommands_T& operator= (const AssetCommands_T&) = delete;

	// Has Command planned, always on a worker; the ticket. A kind that needs no plan gets an empty one.
	uint64 RequestPlan (SAssetCommand Command);
	// Null while it is being made, and for a ticket that is no plan's or was forgotten. The pointer holds until the next call
	// that is not const.
	[[nodiscard]] const AssetCommandPlan_D* GetPlan (uint64 Ticket) const;
	// Queues Command, planned again; the ticket.
	uint64 Submit (SAssetCommand Command);
	// Of the last kMaxOutcomes tickets.
	[[nodiscard]] AssetCommandOutcome_D GetOutcome (uint64 Ticket) const;
	// While a command runs or waits, the status is that of the first of them.
	[[nodiscard]] AssetCommandStatus_D GetStatus () const;
	// Takes the red line away, wherever it is drawn.
	void DismissStatus ();
	/**
	 * A queued or running command names Asset, its document or a folder above MountPath: it is drawn dimmed, and takes no
	 * command and no edit. Either may be left out (an invalid id, an empty path).
	 */
	[[nodiscard]] bool IsTouched (const SAssetId& Asset, FStringView MountPath) const;
	// How many commands wait or run, undos and redos among them: a host that closes waits until there is none.
	[[nodiscard]] uint32 CountCommands () const;
	// Takes what the workers finished and starts what can start. The stage calls it once a frame, in its own Pump.
	void Pump ();
	// Pumps until Ticket has ended (a command) or is made (a plan). For tools and tests: the editor never waits.
	AssetCommandOutcome_D WaitFor (uint64 Ticket);
	// What Undo would undo, "Move 3 assets"; empty: nothing.
	[[nodiscard]] FString DescribeUndo () const;
	[[nodiscard]] FString DescribeRedo () const;
	// Undoes the history's last entry. One whose command still waits or runs is undone when that has ended, never the entry
	// before it. The ticket; 0: there is nothing to undo.
	uint64 Undo ();
	// The same, but only when that entry is the command of Ticket; 0: another one came after it, or it is not there.
	uint64 UndoIfLast (uint64 Ticket);
	uint64 Redo ();
	/**
	 * For a host that closes and waits no longer than it has to: what has not begun to write is dropped, each command with the
	 * reason, and its documents are unsaved again. The operation that writes goes on, and so does a command that has done one
	 * part and not the next. The host goes on pumping while IsWriting: Quiesce would wait for it without a frame.
	 */
	void DropWaiting ();
	// Whether an operation is changing files. Not one that waits for the version control system, for as long as that takes:
	// Quiesce ends that wait, and the next start goes on with the operation. That one counts as waiting which gets no further
	// for a second in which the system changes files in a repository that it writes to.
	[[nodiscard]] bool IsWriting ();
	/**
	 * Before the registry, the worker pool and the providers go: drops the commands that wait (NotApplied), waits for the
	 * one that runs and takes nothing more. The destructor calls it.
	 */
	void Quiesce ();

private:
	struct Impl_T;
	std::unique_ptr<Impl_T> Impl;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::AssetCommandState_E,
	FRT_ENUM_ENTRY(frt::assets::AssetCommandState_E, Queued),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandState_E, Running),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandState_E, Applied),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandState_E, Refused),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandState_E, NotApplied),
	FRT_ENUM_ENTRY(frt::assets::AssetCommandState_E, Forgotten));
#endif
