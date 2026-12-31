#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/LifecycleTypes.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/ReferenceCandidates.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolLocate.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Functional/FunctionRef.h"


/**
 * What the editor's Asset problems panel shows and offers (design §12.8), in Core so that Core-Test checks it; the editor only
 * draws it.
 *
 * One list: RunValidation's (Validation.h), the very function `validate` prints, over every mount of the registry (what
 * `validate` and `validate --engine` list together), on a worker, again only when the revision moved and at most once a
 * second. Each problem gets its asset (the file it is about: a meta's source, a sub-entry's file) and that asset's type, so
 * the list can be filtered by text, severity, type and folder and grouped by asset. Beside it, and never in it, stand the lines
 * that `validate` does not know: what fails to build now, what the last cook left out, and the operations that did not end.
 *
 * Fix-its are not stored on a diagnostic: GetProblemFixIts asks for them, each as the SAssetCommand that does it, a command
 * line for a person, or a message:
 *
 *   META001   create its meta; on /Engine in a process that does not own /Engine, the `FRT.bat assets fix --engine` text
 *   META003   give the copy a new GUID (every copy of that GUID is re-GUIDed as one set)
 *   META004   keep A, alias B (one per GUID the broken meta held)
 *   META006   rename the meta to its source's case
 *   META008   a lost meta: restore the verified copy, or create it again with its GUID, and restore from the VCS (its command,
 *             shown and copied, never run); a meta swap's old source: relink the orphan that matches, or give it a new GUID (no
 *             VCS restore: it would bring back a second meta with a GUID another meta holds)
 *   META009   relink the orphan meta to the file it matches (a suggestion, never automatic)
 *   VCS002    retry the repair the VCS refused
 *   VCS003    add the half that is not tracked (CheckOut), and the provider's add command, shown and copied; absent under None
 *   VCS004    a message only: `git lfs pull` fetches the content
 *   REF001    use one of the assets that the reference may have meant, or clear the field
 *   REF002    pin the row that took the lost id's place (`$id` written into that row of the `.frt` table), when the registry's
 *             problem names one (FindRowPinFix), else clear the field; for a CSV table, whose rows take no pin, confirm the
 *             rename
 *   REF005    confirm the rename; for a model's image that lives in a file of its own, use the file
 *   REF006    write the reference anew, with the id and the path of today, also one that had only a path; in code, FRT_ASSET
 *             with its GUID, as for REF010. One by a name is for the person who picks it
 *   TYPE003   drop the field, or copy the line that lets the code read it (meta::FormerNames)
 *   NAME003   drop a former name that nothing uses
 *   PATH001, PATH002   a name that every platform takes and that is free
 *   IMP010    choose the tool's program, once for all files that need it
 *   BUILD001 and others of the build   build it again, also after a crash
 *   an operation that did not end   retry or abandon it
 *
 * A command is disabled, with the reason, in a mount this process does not write: a read-only editor, a guest, `/Engine`
 * outside engine-owner mode.
 */
namespace frt::config
{
class CConfig;
}


namespace frt::assets
{
struct AssetCommandOutcome_D;

class AssetCommands_T;
class CAssetRegistry;
class CAssetRepairs;
class CDocumentSet;
class CMountTable;
class CodeUses_T;
class CRegistryView;
class CRulesEngine;
class VcsStatusTable_T;

// The file Subject is about: a meta's source, a sub-entry's file ("<file>#<label>"), else Subject itself (a file, a folder,
// a mount root).
[[nodiscard]] FRT_CORE_API FStringView GetProblemAsset (FStringView Subject) noexcept;


enum class ProblemOrigin_E : uint8
{
	Validation,   // validate lists it too
	Build,        // the build service: it goes when the build succeeds
	Cook,         // the report of the last cook
	Operation     // an operation of the journal that did not end
};


#if FRT_WITH_DEV_TOOLS
// A reference that leads nowhere (REF001, REF002, REF005), or not straight to its target (REF006): what it names, and what
// it may have meant.
struct BrokenReference_D
{
	SAssetId Missing;         // the id that it names; invalid: it names a path or a name
	FString Text;             // that path or name, as the document has it
	FString Label;            // the sub-asset's label or the row's key, as the document has it; empty: it has none
	FString File;             // REF002, REF005: the mount path of the file that is there, without what is looked for in it
	bool bRequired = false;   // its field takes no null
	bool bFileGone = false;   // REF005: the label is there, and what is gone is the image file beside the model that it stands for
	// REF001, and REF005 for a model's image in a file of its own: the likeliest first, never the asset that refers. REF006 of
	// a path: what it leads to.
	std::vector<ReferenceCandidate_D> Candidates;

	[[nodiscard]] bool operator== (const BrokenReference_D&) const = default;
};
#endif


struct SProblemEntry
{
	SDiagnostic Problem;
	FString Asset;          // GetProblemAsset(Problem.Subject)
	FString Type;           // the $Type of Asset's record; empty when Asset has none (an orphan meta, a folder, a root)
	bool bFolder = false;   // Asset is a folder or a mount root of the view
	ProblemOrigin_E Origin = ProblemOrigin_E::Validation;
	SAssetId Id;   // of Asset's record
	// The value of a `.frt` document that Problem.FieldPath is in: the asset's or a row's, and the path from it (a table's own
	// `Defaults.<field>` from the document's root). Not valid: it is in none, or in one of two rows and nobody says in which.
	SAssetId Source;
	FString Field;
	// One cause of the problems of many files, "Model.Blender is not available": they make one group. Empty: its asset's.
	FString Cause;
	FString Tool;   // the external tool that is missing ("Blender"); empty: none
#if FRT_WITH_DEV_TOOLS
	BrokenReference_D Reference;
	std::optional<MovedOrphan_D> Moved;   // META002: where the asset of the lone meta is now
#endif
};


// What Entry's line says: the problem's message, and the label that the document gives where the registry knows only its id.
[[nodiscard]] FRT_CORE_API FString GetProblemText (const SProblemEntry& Entry);

/**
 * The panel's options: every mount of Registry, the rule files' Validation: severities, what the source code names, which of
 * its files stay unreadable and which pairs are half tracked, as CodeUses and StatusTable know it now, and each mount's
 * provider as the lifecycle uses it (none without a lifecycle, so no VCS is asked), which is asked only where there is no
 * table. Without CodeUses code is not checked. The smoke test validates with the same options and compares. Owner thread; the
 * options point into Registry, which must outlive their use, and hold what they took of the two tables.
 */
[[nodiscard]] FRT_CORE_API SValidateOptions MakeProblemListOptions (
	CAssetRegistry& Registry,
	const CodeUses_T* CodeUses,
	const VcsStatusTable_T* StatusTable);


/**
 * What a list depends on that changes while the editor runs, as numbers that grow. A list is due when they are not what the
 * shown one was made at: a commit made in a terminal changes no file, and moves the status in version control alone.
 */
struct ProblemListInputs_D
{
	uint64 Registry = 0u;         // its revision
	uint64 Repairs = 0u;          // SAssetRepairsStats::Changes: the lifecycle's fix-its and providers
	uint64 Code = 0u;             // CodeUses_T's revision
	uint64 VersionControl = 0u;   // VcsStatusTable_T's
	uint64 Tools = 0u;            // CExternalTools::GetGeneration
	int64 LastCook = 0;           // FindLastCookTime
	uint64 Migrations = 0u;       // FindMigrationsState

	[[nodiscard]] bool operator== (const ProblemListInputs_D&) const = default;
};


// As they are now, of what MakeProblemListOptions gets; LastCook and Migrations are for the caller to look at, for they are
// asked of the disk. Owner thread.
[[nodiscard]] FRT_CORE_API ProblemListInputs_D GetProblemListInputs (
	CAssetRegistry& Registry,
	const CodeUses_T* CodeUses,
	const VcsStatusTable_T* StatusTable);

// Which records of the migrations there are (GetMigrationsPath) in the repositories of Mounts, as a number that is another one
// once a record was written, replaced or taken away. RunValidation reads them, and no scan does. Asks the disk: on a worker.
[[nodiscard]] FRT_CORE_API uint64 FindMigrationsState (const CMountTable& Mounts);

// RunValidation over View with Options, each problem with its asset and type, in RunValidation's order. Without the files that
// only wait for an unfinished operation: its own line stands for them all (ListUnfinishedOperations). The lone metas that it
// left (Options.WaitingRoots) have one Cause. Reads files and asks the providers: on a worker.
[[nodiscard]] FRT_CORE_API std::vector<SProblemEntry> ListAssetProblems (
	const CRegistryView& View,
	const SValidateOptions& Options);


struct SProblemFilter
{
	bool bErrors = true;
	bool bWarnings = true;
	bool bInfos = true;
	FString Code;     // a code or the start of one ("META", "meta00", "VCS003"), in any case; empty: any code, none included
	FString Type;     // a $Type ("Texture"), under the portable fold; empty: any
	FString Folder;   // a folder's mount path: the problems of assets at or below it, under the portable fold; empty: all
	// Plain text, in any case, in what the line says, its field, the code, the asset's path or the file that it names; empty: any.
	FString Text;

	[[nodiscard]] FRT_CORE_API bool Matches (const SProblemEntry& Entry) const;
};


// The entries that match the filter and that one asset or one cause has, in the list's order.
struct SProblemGroup
{
	FString Asset;   // empty: of a cause
	FString Type;
	FString Cause;   // empty: of an asset
	ESeverity Worst = ESeverity::Info;
	bool bOperation = false;       // one of the entries is an operation that did not end
	std::vector<uint32> Entries;   // indices into the list, and on into the lines beside it
	uint32 Files = 0u;             // that the entries are of
};


// The matching entries grouped by asset or cause. First the groups with an operation that did not end, since nothing else is
// written before it is settled; then those with an error, then a warning, then the rest. Among equals those of an asset, by
// its path (portable fold, then bytes), before those of a cause. More: the lines that stand beside the list.
[[nodiscard]] FRT_CORE_API std::vector<SProblemGroup> GroupProblems (
	std::span<const SProblemEntry> Entries,
	const SProblemFilter& Filter,
	std::span<const SProblemEntry> More = {});

// The matching entries of each severity, whatever Filter's three severities say.
[[nodiscard]] FRT_CORE_API SValidationCounts CountProblems (
	std::span<const SProblemEntry> Entries,
	const SProblemFilter& Filter,
	std::span<const SProblemEntry> More = {});

// The distinct types of Entries and More, sorted (the type filter's choices).
[[nodiscard]] FRT_CORE_API std::vector<FString> GetProblemTypes (
	std::span<const SProblemEntry> Entries,
	std::span<const SProblemEntry> More = {});

// "Open file at line": the file Problem names (File, relative to the owner root of its subject's mount), else its asset on
// disk; nullopt when neither is a path of a mount.
[[nodiscard]] FRT_CORE_API std::optional<std::filesystem::path> GetProblemFilePath (
	const SDiagnostic& Problem,
	const CMountTable& Mounts);

enum class EProblemFixKind : uint8
{
	Apply,   // Command, submitted
	Ask,     // Command, which a person confirms or completes in a dialog
	Copy,    // a command for a person to run elsewhere: Text, shown and copied
	Note,    // a message only: Text
	Locate   // the program of the external tool Tool, chosen in a file dialog (SetBlenderLocation)
};


struct SProblemFixIt
{
	EProblemFixKind Kind = EProblemFixKind::Note;
	FString Label;           // the button's text
	FString Text;            // Copy: the command; Note: the message; else what it does
	SAssetCommand Command;   // Apply, Ask
	FString Tool;            // Locate
	FString Disabled;        // Apply, Ask, Locate: why this process cannot run it (empty: it can)
	// An edit: what its field held when the list was made, an id or a text (neither: no matter what). It is refused where the
	// field holds something else by now.
	SAssetId HeldId;
	FString HeldText;
};


struct SProblemFixContext
{
	const CMountTable* Mounts = nullptr;    // required
	CAssetRepairs* Repairs = nullptr;       // null: no lifecycle runs here, so nothing to apply and no provider to ask
	const CRegistryView* View = nullptr;    // the live view: what the commands name; null: only the lifecycle's own
	const CodeUses_T* CodeUses = nullptr;   // null: nothing for a problem in code
	const CRulesEngine* Rules = nullptr;    // GetSafeFixes: the folders' Safety switches
	FString WhyReader;                      // why this process writes nothing at all; empty: it writes, or nobody says
};


// What an entry of the list offers here (see the header comment), the likeliest first. Owner thread: it asks Repairs.
[[nodiscard]] FRT_CORE_API std::vector<SProblemFixIt> GetProblemFixIts (
	const SProblemEntry& Entry,
	const SProblemFixContext& Context);
// The same for a problem without its entry: nothing that needs its BrokenReference_D.
[[nodiscard]] FRT_CORE_API std::vector<SProblemFixIt> GetProblemFixIts (
	const SDiagnostic& Problem,
	const SProblemFixContext& Context);

// "Fix all safe": what `validate --fix` would apply to Entries' problems (SafeFixKinds), each once, in the list's order. An
// AssetCommandKind_E::Repair with all of them is one command. OutRepaired: those entries that one of them is for. Owner
// thread.
[[nodiscard]] FRT_CORE_API std::vector<SLifecycleAction> GetSafeFixes (
	std::span<const SProblemEntry> Entries,
	const SProblemFixContext& Context,
	std::vector<const SProblemEntry*>* OutRepaired = nullptr);


#if FRT_WITH_DEV_TOOLS
// ---------------- The lines that validate does not know ----------------

// What fails to build now (CBuildService::GetBuildProblems), but for what Listed has already: the same problem; that a file is
// gone which the asset needs (GetMissingCompanion), for that line names the whole path and is there without a build; or that the
// document has merge conflicts, for that line has their place, and no second build is of any use before they are resolved. Any
// thread.
[[nodiscard]] FRT_CORE_API std::vector<SProblemEntry> ListBuildProblems (
	const CRegistryView& View,
	std::span<const SDiagnostic> Problems,
	std::span<const SProblemEntry> Listed);

inline constexpr uint64 kBuildProblemsIntervalMs = 250u;


/**
 * What fails to build, as the editor last heard it. CBuildService::GetBuildProblems judges every failed build anew after each
 * build and each commit, so a panel that asked in every frame would do that work in every frame of a bulk import: it is asked
 * once per kBuildProblemsIntervalMs, and only while somebody needs the answer. Main thread only.
 */
class FRT_CORE_API BuildProblems_T
{
public:
	using List_T = std::shared_ptr<const std::vector<SDiagnostic>>;   // null: nothing fails

	// Once a frame. bNeeded: the lines show, or a fix waits for them (ProblemFixes_T::IsAwaitingLines). True: another list.
	bool Update (bool bNeeded, uint64 NowMs, TFunctionRef<List_T()> Ask);
	[[nodiscard]] const List_T& Get () const noexcept { return List; }
	// When it was asked last (GetLifecycleNowMs); 0: never.
	[[nodiscard]] uint64 GetAskedMs () const noexcept { return AskedMs; }
	void Reset () noexcept;

private:
	List_T List;
	uint64 AskedMs = 0u;
};


struct LastCook_D
{
	int64 Time = 0;                       // FindLastCookTime; 0: there is none that can be read
	FString Target;                       // "Win64-D3D12"
	std::vector<SProblemEntry> Entries;   // infos: what it left out, by the reason
};


// When the newest report under LocalFolder/Cooked (CookReport.json, of any target) was written, in seconds since 1970 (UTC);
// 0: there is none. Reads folders: on a worker.
[[nodiscard]] FRT_CORE_API int64 FindLastCookTime (const std::filesystem::path& LocalFolder);
// What that report says. Reads files: on a worker.
[[nodiscard]] FRT_CORE_API LastCook_D ReadLastCook (
	const CRegistryView& View,
	const std::filesystem::path& LocalFolder);

// An entry for each operation that Repairs could not finish (GetUnfinishedOps), with the files of View whose repairs have to
// wait for it (null: they are not named). Owner thread.
[[nodiscard]] FRT_CORE_API std::vector<SProblemEntry> ListUnfinishedOperations (
	const CAssetRepairs& Repairs,
	const CRegistryView* View = nullptr);


// ---------------- External tools ----------------


// The line about an external tool that files of the mounts are read with.
struct ToolLine_D
{
	FString Tool;   // "Blender"
	FString Text;   // "Blender 5.2, C:/Blender/blender.exe", or why it is not there
	bool bAvailable = false;

	[[nodiscard]] bool operator== (const ToolLine_D&) const = default;
};


// One for each tool that View has a file for. It may look for the program, and never starts it: on a worker.
[[nodiscard]] FRT_CORE_API std::vector<ToolLine_D> ListUsedTools (const CRegistryView& View);

/**
 * Makes Exe the Blender of this project: `[Tools] BlenderExe=` of Local/UserSettings.ini, and at once for this process through
 * Reconfigure (CBuildService::ReconfigureTool), which gets Settings with that one changed. Exe is judged first, and a refusal
 * changes nothing: it must be there, say a version that is not older than the oldest that is taken, and have Blender's glTF
 * exporter beside it. The reason; empty: done. Main thread.
 */
[[nodiscard]] FRT_CORE_API FString SetBlenderLocation (
	const std::filesystem::path& Exe,
	const SToolSettings& Settings,
	config::CConfig& Config,
	TFunctionRef<void(const SToolSettings& NewSettings)> Reconfigure,
	FToolVersionQuery GetVersion);


// ---------------- Fix-its at work ----------------

inline constexpr uint64 kFixOutcomeTimeoutMs = 30000u;


enum class ProblemFixState_E : uint8
{
	Fixing,       // the command waits or runs, or no list was made since it ended
	Unsaved,      // the open document has the change, and it is not saved: the problem goes when it is
	Refused,      // an error stopped it; others of the files that it is about may be written
	NotApplied,   // given up
	NoChange      // it was applied, and a list made long after it still has the problem
};


// A fix-it that was pressed, at the problem that it was offered for.
struct ProblemFix_D
{
	uint32 Code = 0u;   // the problem: its code, subject, field and text (rows that one table lost differ in that alone)
	FString Subject;
	FString FieldPath;
	FString Message;
	ProblemOrigin_E Origin = ProblemOrigin_E::Validation;
	FString Label;   // of the fix-it
	ProblemFixState_E State = ProblemFixState_E::Fixing;
	FString Text;                                   // the reason, with every state but Fixing (and while UndoTicket's runs)
	uint64 Ticket = 0u;                             // AssetCommands_T::Submit's
	uint64 SaveTicket = 0u;                         // of the save that follows an edit; 0: none
	uint64 UndoTicket = 0u;                         // of what takes the edit back after a save that was refused; 0: none
	SAssetId Document;                              // that an edit is of
	FString DocumentPath;                           // its mount path
	uint64 EditNumber = 0u;                         // the edit's: CDocumentSet::GetLastEdit
	bool bLeftUnsaved = false;                      // the document has unsaved changes besides
	std::shared_ptr<const SProblemFixIt> Waiting;   // the edit, until it is its turn; null: its command was submitted
	uint64 DoneMs = 0u;                             // when the command was first seen to have been applied; 0: not yet

	[[nodiscard]] bool operator== (const ProblemFix_D&) const = default;
};


/**
 * The fix-its that were pressed, from there to the first list without their problem: the line of the problem says "fixing...",
 * then it goes, or the reason stands there until the problem goes or another fix-it of it is pressed. The runner says what
 * became of the command (AssetCommands_T::GetOutcome); whether the problem went only a list says that was made after it.
 *
 * Main thread only.
 */
class FRT_CORE_API ProblemFixes_T
{
public:
	/**
	 * Submits Fix's command (EProblemFixKind::Apply) for the entries that it was offered for. An edit opens the document if it is
	 * not open, and is saved at once unless the document has unsaved changes besides: those are the user's to save. It waits
	 * until nothing else is asked of the document and the fix before it is saved, so that each knows which changes are its own.
	 * It is refused where its field has another value by now than the list has: a person may have chosen that one. So it is where
	 * View, the live one, has the problem no longer, or not the asset that the field was to name. An edit that
	 * could not be saved is taken back, so that nothing of it goes with a later save, unless somebody edits the document too.
	 */
	void Start (
		const SProblemFixIt& Fix,
		std::span<const SProblemEntry* const> Entries,
		AssetCommands_T& Commands,
		CDocumentSet* Documents,
		const CRegistryView& View);
	// Once a frame. More: the lines beside the list, as they were at MoreMs (GetLifecycleNowMs, as NowMs).
	void Update (
		AssetCommands_T& Commands,
		CDocumentSet* Documents,
		const CRegistryView& View,
		std::span<const SProblemEntry> More,
		uint64 MoreMs,
		uint64 NowMs);
	// Once for each new list, made from a view that was acquired at ListMs.
	void TakeList (std::span<const SProblemEntry> Entries, uint64 ListMs);
	// Null: no fix-it of it was pressed, or it is over.
	[[nodiscard]] const ProblemFix_D* Find (const SDiagnostic& Problem) const noexcept;
	// A command has ended, and only a new list says what it did.
	[[nodiscard]] bool IsAwaitingList () const noexcept;
	// The same for a problem of the lines beside the list.
	[[nodiscard]] bool IsAwaitingLines () const noexcept;
	[[nodiscard]] const std::vector<ProblemFix_D>& GetAll () const noexcept { return Fixes; }

private:
	// Submits the edits whose turn it is.
	void SubmitEdits (AssetCommands_T& Commands, CDocumentSet& Documents, const CRegistryView& View);
	// The save of Fix's edit was refused, or taking the edit back was: Outcome says why.
	static void EndUnsaved (
		ProblemFix_D& Fix,
		const AssetCommandOutcome_D& Outcome,
		AssetCommands_T& Commands,
		const CDocumentSet* Documents);
	// What lines that were made at LinesMs say about the fixes of what they list.
	void CheckLines (std::span<const SProblemEntry> Lines, uint64 LinesMs, bool bList);

	std::vector<ProblemFix_D> Fixes;   // by their problems: a list of thousands looks each line up
};
#endif
}
