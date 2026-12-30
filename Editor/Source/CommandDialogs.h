#pragma once

#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "CoreTypes.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"

#include "DialogQueue.h"


namespace frt::assets
{
class CRegistryView;
}


/**
 * The dialogs of the commands, apart from how they are drawn (DialogQueue_T) and from the editor (EditorDialogs_T): a command
 * and its plan make a dialog, and what the user made of the dialog makes the command that is submitted. Main thread only.
 */
namespace frt::editor
{
// What the dialog of a CSV import shows of the difference that its plan found (AssetCommandPlan_D::Csv).
struct CsvPreview_D
{
	uint32 New = 0u;
	uint32 Changed = 0u;
	uint32 Missing = 0u;   // rows of the table that the file does not have
	DialogTable_D Table;

	[[nodiscard]] bool operator== (const CsvPreview_D&) const = default;
};


// Whether a person has something to know or to decide before the command runs. Also when the plan refuses it: it is planned
// again as it is submitted, and may be refused no more then. Otherwise it is submitted at once, and when it is refused the
// line about the commands says why.
[[nodiscard]] bool AsksSomething (
	const assets::SAssetCommand& Command,
	const assets::AssetCommandPlan_D& Plan,
	const assets::CRegistryView& View);
// Csv: of an ImportCsv.
[[nodiscard]] EditorDialog_D MakeCommandDialog (
	const assets::SAssetCommand& Command,
	const assets::AssetCommandPlan_D& Plan,
	const assets::CRegistryView& View,
	const CsvPreview_D& Csv = {});
// After each change: the notes and the buttons that depend on what is ticked, chosen and picked.
void UpdateCommandDialog (
	const assets::SAssetCommand& Command,
	const assets::AssetCommandPlan_D& Plan,
	EditorDialog_D& Dialog);
/**
 * What the dialog says of the command that its plan depends on, into Command: the name of a duplicated folder, what takes an
 * asset's place, how a CSV file is read. True when that is something else than before: it has to be planned again.
 */
bool ReadPlannedInput (const EditorDialog_D& Dialog, assets::SAssetCommand& Command);
// What the user made of Old, into the same dialog over a newer plan: by the names of the lines, the buttons not at all. What
// was picked is looked up again in View.
void KeepChanges (const EditorDialog_D& Old, const assets::CRegistryView& View, EditorDialog_D& Dialog);
// The command that the button submits, with the ticks, names and choices in its items and options; nullopt: Cancel.
[[nodiscard]] std::optional<assets::SAssetCommand> MakeAnsweredCommand (
	const assets::SAssetCommand& Command,
	const EditorDialog_D& Dialog,
	uint32 Button);


// Where the plans come from and where the commands go: AssetCommands_T, or what a test has in its place.
struct CommandDialogsHost_H
{
	std::function<uint64(assets::SAssetCommand Command)> RequestPlan;
	std::function<const assets::AssetCommandPlan_D*(uint64 Ticket)> GetPlan;
	std::function<assets::AssetCommandState_E(uint64 Ticket)> GetState;
	std::function<void(assets::SAssetCommand Command)> Submit;
	// Changes whenever one of the open documents that the command names does; null: they never do.
	std::function<uint64(const assets::SAssetCommand& Command)> GetDocumentStamp;
	std::function<CsvPreview_D(const assets::CsvDiff_D& Diff)> DescribeCsv;   // null: the dialog has no counts and no table
	const assets::CRegistryView* View = nullptr;                              // null: no registry, and what waits is given up
	double Seconds = 0.0;                                                     // now, on a clock of the caller's
};


/**
 * Takes the commands that may ask something, one after another: each is planned, its dialog asked when its plan asks for one,
 * and submitted. An answer that takes more along than was planned is planned once more, and only unsaved files and what refuses
 * it are shown then. A plan that asks nothing is made again when the project has moved on since (kMaxReplans times). While a dialog is open its plan is made again whenever the registry, a document that the command names, or
 * what the user chose changes, and its buttons are grey meanwhile; for the registry alone only so often that they are free
 * most of the time. It names the files of the command that are others by then than those that were asked about.
 */
class CommandDialogs_T
{
public:
	void Open (assets::SAssetCommand Command);
	// Every frame, before the queue is drawn.
	void Update (const CommandDialogsHost_H& Host, DialogQueue_T& Queue);
	[[nodiscard]] bool IsWorking () const noexcept { return !Commands.empty(); }

	void Clear ()
	{
		Commands.clear();
		Preparing.Clear();
		Cancelled.Clear();
	}

	// "Preparing: Delete 1 asset: Rock.png", for the line of the commands: what was asked for a moment ago, while no dialog says
	// it. Empty: nothing is prepared, or not for long enough to be worth a word.
	[[nodiscard]] const FString& GetPreparing () const noexcept { return Preparing; }
	// "Not renamed: cancelled", once, for the same line: somebody gave up a command before there was anything to ask, so he did
	// not see a question that says what became of it. Empty: nobody did.
	[[nodiscard]] FString TakeCancelled () { return std::exchange(Cancelled, {}); }

private:
	// A file that a command is about, as the registry had it when the command was asked for.
	struct AskedFile_D
	{
		hash::SContentHash ContentHash;
		uint64 MetaHash = 0u;
		uint64 Size = 0u;
		int64 MTime = 0;
	};


	using AskedFiles_T = std::map<FString, AskedFile_D>;   // by mount path


	struct Command_D
	{
		assets::SAssetCommand Command;     // as it is planned
		assets::AssetCommandPlan_D Plan;   // the last one that was made
		uint64 Ticket = 0u;                // of the one that is being made; 0: none
		uint64 Dialog = 0u;                // its number in the queue; 0: not asked yet
		uint64 Revision = 0u;              // of the registry that it was planned over
		uint64 DocumentStamp = 0u;
		uint32 Replans = 0u;   // how often its plan was too old before a dialog was asked
		double Asked = 0.0;    // when the first plan was asked for
		double Rests = 0.0;    // until then no plan is made again for a change of the registry alone
		bool bPlanned = false;
		bool bWaits = false;       // the dialog only says that the plan is being made
		bool bStale = false;       // the user chose something that it has to be planned with
		bool bConfirmed = false;   // it is an answer already, planned once more
		std::optional<assets::SAssetCommand> Answered;
		bool bAnswered = false;
		AskedFiles_T AskedFiles;   // the files of its items, those of a folder too
		FString Changes;           // the note that names those of them that are others by now; empty: none is
	};


	[[nodiscard]] static AskedFiles_T ReadAskedFiles (
		const assets::CRegistryView& View,
		const assets::SAssetCommand& Command);
	[[nodiscard]] static FString DescribeChanges (const AskedFiles_T& Asked, const AskedFiles_T& Now);
	static void RequestPlan (const CommandDialogsHost_H& Host, Command_D& Command);
	// Whether Command is done with.
	bool TakePlan (const CommandDialogsHost_H& Host, DialogQueue_T& Queue, Command_D& Command);
	void Ask (DialogQueue_T& Queue, Command_D& Command, EditorDialog_D Dialog);

	std::deque<Command_D> Commands;   // the first is worked on
	FString Preparing;
	FString Cancelled;
};
}
