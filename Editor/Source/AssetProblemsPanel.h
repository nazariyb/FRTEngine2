#pragma once

#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "CoreTypes.h"
#include "ButtonLines.h"
#include "Assets/Meta/ProblemList.h"
#include "Containers/String.h"


namespace frt
{
class CEngine;
}


namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::editor
{
enum class EEditorCommand : uint8;
struct EditorContext_H;


/**
 * The Asset problems panel (design §12.8): every problem that `validate` lists, over every mount of the editor's registry, and
 * beside them what fails to build now, what the last cook left out and the operations that did not end. Filtered by plain
 * text, severity, type and the browser's folder, and grouped by asset, or by the cause where one fix helps many files. Each
 * line has "Go to" and its fix-its (Assets/Meta/ProblemList.h), each a command (SAssetCommand): one that asks nothing is
 * submitted at once, and its line says "fixing..." until the problem goes or the refusal stands under it (ProblemFixes_T).
 *
 * The list is RunValidation's, the very function the verb prints (ListAssetProblems), run on a worker over a view the
 * registry handed out, with the panel's options (MakeProblemListOptions): when the panel first draws, again when something
 * that it was made from moved while it shows (at most once a second), and whenever something asks (RequestRefresh, or a fix
 * that waits for a list without its problem, shown or not). It polls the revisions: no subscription. The same worker reads the
 * last cook's report and finds the external tools; no file is asked for while a line is drawn. What fails to build is asked
 * for a few times a second while the panel shows (BuildProblems_T).
 */
class CAssetProblemsPanel
{
public:
	static constexpr const char* Name = "Asset problems";
	static constexpr double MinRefreshSeconds = 1.0;
	static constexpr uint64 NeverRan = ~0ull;

	~CAssetProblemsPanel ();

	// Every frame, beside the other panels (a docked window left out for a frame gives up its dock node).
	void Draw (const EditorContext_H& Context);
	// A command given while the panel has the focus (EditorPanels_T::Execute); one that is not the panel's does nothing.
	void Execute (EEditorCommand Command, const EditorContext_H& Context);
	// Whether it had the keyboard's focus when it was last drawn.
	[[nodiscard]] bool HasFocus () const noexcept { return bFocused; }
	// The list again at the next Draw, shown or not (scripted runs).
	void RequestRefresh () { bRefreshRequested = true; }
	// Pumps the pool until the list in flight, if any, has arrived and is taken (the smoke test).
	void WaitForRefresh ();
	// A new list now, on a worker as always, waited for, and made again until it is of the registry's current revision (the
	// smoke test: the pump may commit while it waits).
	void RefreshNow (const EditorContext_H& Context);
	// "Go to": the data asset, the row or the table that Entry is about opens at its field (EditorPanels_T::OpenAsset). What
	// has no panel of its own, such as a texture or a folder, the browser shows. A file that is no asset, such as source code,
	// opens with the program the system has for it.
	void GoTo (const EditorContext_H& Context, const assets::SProblemEntry& Entry);
	// Whether what Entry is about has a panel of its own, in which "Go to" opens it.
	[[nodiscard]] static bool HasPanel (const assets::CRegistryView& View, const assets::SProblemEntry& Entry);
	// What "Set location..." does with the program that was chosen (SetBlenderLocation); false: it was refused, and the panel
	// says why.
	bool SetToolLocation (const EditorContext_H& Context, const std::filesystem::path& Exe);
	// Before the registry shuts down: cancels a job not started yet and waits for a running one, which reads the registry's
	// mounts, rules and providers.
	void ShutDown ();

	// What `validate` lists.
	[[nodiscard]] const std::vector<assets::SProblemEntry>& GetEntries () const { return Entries; }
	// Those that the filter leaves of the list and of the lines beside it.
	[[nodiscard]] const std::vector<assets::SProblemGroup>& GetGroups () const { return Groups; }
	// The revision of the view the list was made from (NeverRan before the first).
	[[nodiscard]] uint64 GetShownRevision () const { return RanAt; }
	[[nodiscard]] bool IsRefreshing () const { return Job != nullptr; }
	// Rows (group headers and entries) the clipper drew in the last frame the panel showed (the smoke test).
	[[nodiscard]] uint32 GetRowsDrawn () const { return RowsDrawn; }
	[[nodiscard]] const assets::SProblemFilter& GetFilter () const { return Filter; }
	void SetFilter (const assets::SProblemFilter& NewFilter);

	bool bOpen = true;

private:
	struct SJob
	{
		std::atomic<bool> bRan = false;        // the work ran to its end: what it made is complete
		std::atomic<bool> bFinished = false;   // its callable is gone (run, or dropped by a drain)
		std::vector<assets::SProblemEntry> Entries;
		assets::LastCook_D Cook;
		std::vector<assets::ToolLine_D> Tools;
		assets::ProblemListInputs_D Inputs;
		uint64 MadeMs = 0u;   // GetLifecycleNowMs when its view was taken
	};


	// Sets bFinished when the work callable dies, run or dropped.
	struct SFinishGuard
	{
		std::shared_ptr<SJob> Job;

		SFinishGuard (std::shared_ptr<SJob> InJob)
			: Job(std::move(InJob))
		{}

		SFinishGuard (SFinishGuard&& Other) noexcept = default;
		SFinishGuard& operator= (SFinishGuard&&) = delete;

		~SFinishGuard ()
		{
			if (Job)
			{
				Job->bFinished.store(true, std::memory_order_release);
			}
		}
	};


	struct SRow
	{
		uint32 Group = 0u;
		int32 Entry = -1;        // -1: the group's header
		bool bOutcome = false;   // the line under Entry's: what became of its fix
		uint32 Buttons = 0u;     // not 0: the first, second... line of buttons under that of Entry or of the header
	};


	// The file dialog's answer, which may come after the panel is gone.
	struct FileAnswer_T
	{
		std::filesystem::path Picked;   // empty: none
		std::atomic<bool> bDone = false;
	};


	[[nodiscard]] assets::ProblemListInputs_D GetInputs (const EditorContext_H& Context) const;
	[[nodiscard]] assets::SProblemFixContext MakeFixContext (const EditorContext_H& Context) const;
	[[nodiscard]] const assets::SProblemEntry& GetLine (uint32 Index) const;
	// The line with the focus of the keys keeps it when the lists change: what it was, and where that is now.
	[[nodiscard]] std::optional<assets::SProblemEntry> GetCurrent () const;
	void FindCurrent (const std::optional<assets::SProblemEntry>& Was);
	void StartRefresh (const EditorContext_H& Context, bool bUrgent);
	// Starts a list when one is due (see the class comment).
	void MaybeRefresh (const EditorContext_H& Context, bool bShown);
	// Has a worker look at the time of the last cook and at the records of the migrations now and then: a cook in a terminal, or
	// a pull that brings such a record alone, moves nothing else that the panel sees.
	void WatchCooks (const assets::CAssetRegistry& Registry);
	// Takes a finished job's list; false while it runs.
	bool TakeJob ();
	// The lines beside the list, where what they say is known on the main thread.
	void UpdateLines (const EditorContext_H& Context);
	void UpdateFixes (const EditorContext_H& Context);
	void Rebuild ();
	[[nodiscard]] bool IsOpen (const assets::SProblemGroup& Group) const;
	void RebuildRows ();
	// A row for each line of buttons under the last row, whose id is Id; Kept gets how many they are.
	void AddButtonRows (const FString& Id, std::map<FString, uint32>& Kept);
	// The line Id was found to need Count lines of buttons under it: the rows are made anew where they have another number.
	void SetButtonRows (const FString& Id, uint32 Count);
	void DrawFilters (const EditorContext_H& Context);
	void DrawButtons (const EditorContext_H& Context);
	void DrawTools (const EditorContext_H& Context);
	void DrawRows (const EditorContext_H& Context);
	void DrawHeader (const EditorContext_H& Context, const assets::SProblemGroup& Group);
	// Where the buttons of a line go: of a header the choice of the tool, of an entry its fix-its and then "Go to".
	[[nodiscard]] ButtonLines_D PlaceHeaderButtons (const EditorContext_H& Context, const assets::SProblemGroup& Group);
	[[nodiscard]] ButtonLines_D PlaceEntryButtons (const EditorContext_H& Context, uint32 Index);
	// Those of them that stand on Line (ButtonLines_D::Lines), behind the last item.
	void DrawHeaderButtons (
		const EditorContext_H& Context,
		const assets::SProblemGroup& Group,
		const ButtonLines_D& Placed,
		uint32 Line);
	void DrawEntryButtons (const EditorContext_H& Context, uint32 Index, const ButtonLines_D& Placed, uint32 Line);
	void DrawEntry (const EditorContext_H& Context, uint32 Index);
	void DrawOutcome (const assets::ProblemFix_D& Fix);
	// Width: the most that its button may take (ButtonLines_D::ButtonWidth).
	void DrawFixIt (const EditorContext_H& Context, uint32 Index, const assets::SProblemFixIt& Fix, float Width);
	[[nodiscard]] bool IsEnabled (const EditorContext_H& Context, const assets::SProblemFixIt& Fix) const;
	void PressFixIt (const EditorContext_H& Context, uint32 Index, const assets::SProblemFixIt& Fix);
	[[nodiscard]] const std::vector<assets::SProblemFixIt>& GetFixIts (const EditorContext_H& Context, uint32 Index);
	void FixAllSafe (const EditorContext_H& Context);
	void ChooseTool (const EditorContext_H& Context, FStringView Tool);
	void TakeChosenTool (const EditorContext_H& Context);
	void OpenFile (const EditorContext_H& Context, const SDiagnostic& Problem);
	static void ShowInBrowser (const EditorContext_H& Context, const assets::SProblemEntry& Entry);
	void Copy (FStringView Text);
	void CopyLine (const assets::SProblemEntry& Entry);
	void Post (FString Text, bool bError);
	void DrawStatus ();

	std::vector<assets::SProblemEntry> Entries;
	std::vector<assets::SProblemEntry> Lines;                                // beside the list; their indices follow on
	std::vector<assets::SProblemEntry> CookLines;                            // those of Lines that the worker made
	std::vector<std::optional<std::vector<assets::SProblemFixIt>>> FixIts;   // per entry and line, asked when first drawn
	std::vector<assets::SProblemGroup> Groups;
	std::vector<SRow> Rows;
	std::map<FString, uint32> ButtonRows;   // of a header or an entry in Rows, by its id: its lines of buttons, where it has any
	std::vector<FString> Types;
	std::vector<assets::ToolLine_D> Tools;
	std::map<FString, bool> Opened;   // whether the user opened or closed a group, by asset or cause; any other is as at first
	assets::SProblemFilter Filter;
	assets::SValidationCounts Counts;
	assets::ProblemFixes_T Fixes;
	std::vector<assets::ProblemFix_D> ShownFixes;   // as Rows has them
	assets::BuildProblems_T BuildProblems;
	std::vector<assets::SProblemEntry> Operations;
	std::shared_ptr<SJob> Job;
	std::shared_ptr<FileAnswer_T> ToolAnswer;   // null: no dialog is open
	jobs::CWorkerPool* Pool = nullptr;          // the job's, for ShutDown
	uint64 CancelGroup = 0u;                    // the panel's jobs, cancelled by ShutDown
	assets::ProblemListInputs_D Inputs;         // the list's
	uint64 RanAt = NeverRan;
	uint64 FixItsChanges = NeverRan;   // SAssetRepairsStats::Changes that FixIts and SafeCount were asked at
	uint32 SafeCount = 0u;             // what "Fix all safe" would do
	bool bSafeCounted = false;
	uint32 RowsDrawn = 0u;
	int32 Current = -1;            // the entry or line that has the focus of the keys
	int32 CurrentRow = -1;         // Current's place in Rows; -1: it is in none
	int32 RowsMoved = 0;           // by how many rows CurrentRow moved when Rows were made anew, until they are drawn
	ImVec2 RowsSeen;               // where the part of Rows that showed last began and ended, in pixels
	double RefreshedAt = -1.0e9;   // when the last job started, in seconds
	// FindLastCookTime's answer and FindMigrationsState's, which a worker puts here, and when they were last asked for, in
	// seconds.
	std::shared_ptr<std::atomic<int64>> CookSeen = std::make_shared<std::atomic<int64>>(0);
	std::shared_ptr<std::atomic<uint64>> MigrationsSeen = std::make_shared<std::atomic<uint64>>(0u);
	double CooksWatchedAt = -1.0e9;
	int64 LastCookTime = 0;   // the list's; 0: none
	FString LastCookTarget;
	FString Status;             // what the panel itself did last
	double StatusSince = 0.0;   // in seconds
	bool bStatusIsError = false;
	bool bInFolder = false;   // only what is in the browser's folder
	bool bRefreshRequested = false;
	bool bLinesDirty = false;
	bool bRowsDirty = true;
	bool bFocusFilter = false;
	bool bFocused = false;
	bool bLineFocused = false;     // Current had the keyboard when it was last drawn, and none of its buttons
	bool bButtonPressed = false;   // by a key, in the last frame
	bool bVisible = false;         // it showed in the last frame
};
}
