#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <set>
#include <vector>

#include "CoreTypes.h"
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
 * The Asset problems panel (design §12.8, M4's H4; edits [14], [18], [33]): every problem `validate` would list, over every
 * mount of the editor's registry, filterable by severity, code, type and folder and grouped by asset. Each entry has "Go to"
 * (the browser shows its asset, and the inspector opens it when it is a data asset or a table row, M6), "Open" (the file it names, and its line and
 * column to copy) and the fix-its M4 has (Assets/Meta/ProblemList.h): the lifecycle's actions, applied through
 * CAssetRepairs::ApplyFix and disabled where this process writes nothing, and the commands a person runs elsewhere, shown
 * and copied, never run.
 *
 * The list is RunValidation's, the very function the verb prints (ListAssetProblems), run on a worker over a view the
 * registry handed out, with the panel's options (MakeProblemListOptions: the lifecycle's providers, so no VCS is asked where
 * no lifecycle runs): when the panel first draws, again when the revision or the lifecycle's fix-its and providers
 * (SAssetRepairsStats::Changes) moved while it shows (at most once a second), and whenever something asks (RequestRefresh,
 * or an applied fix waiting for a list without its problem, shown or not). A fix applied in the live editor only queues
 * (AssetRepairs.h): the lifecycle says when it ran and whether it was refused (GetFixResult), and the lists that follow
 * whether its problem went. It polls the revision as the Assets panel does: no subscription.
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
	// "Go to": the browser shows Entry's asset or folder and comes to the front (EditorPanels_T::ShowInBrowser); the inspector
	// opens the problem's subject at its next draw when it is a data asset or a table row (InspectPath).
	void GoTo (const EditorContext_H& Context, const assets::SProblemEntry& Entry);
	// Before the registry shuts down: cancels a job not started yet and waits for a running one, which reads the registry's
	// mounts, rules and providers.
	void ShutDown ();

	[[nodiscard]] const std::vector<assets::SProblemEntry>& GetEntries () const { return Entries; }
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
		std::atomic<bool> bRan = false;        // the work ran to its end: Entries are complete
		std::atomic<bool> bFinished = false;   // its callable is gone (run, or dropped by a drain)
		std::vector<assets::SProblemEntry> Entries;
		uint64 Revision = 0u;
		uint64 Changes = 0u;   // SAssetRepairsStats::Changes when its view was taken
		uint64 MadeMs = 0u;    // GetLifecycleNowMs then
		double Milliseconds = 0.0;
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
		int32 Entry = -1;   // -1: the group's header
	};


	void StartRefresh (const EditorContext_H& Context, bool bUrgent);
	// Starts a list when one is due (see the class comment).
	void MaybeRefresh (const EditorContext_H& Context, bool bVisible);
	// Takes a finished job's list; false while it runs.
	bool TakeJob ();
	void Rebuild ();
	void ResolvePendingFixes (CEngine& Engine);
	void DrawFilters ();
	void DrawEntry (const EditorContext_H& Context, uint32 Index);
	void ApplyFix (CEngine& Engine, uint32 Index, const assets::SProblemFixIt& Fix);
	void Post (FString Text, bool bError);

	std::vector<assets::SProblemEntry> Entries;
	std::vector<std::optional<std::vector<assets::SProblemFixIt>>> FixIts;   // per entry, asked when first drawn
	std::vector<assets::SProblemGroup> Groups;
	std::vector<SRow> Rows;
	std::vector<FString> Types;
	std::set<FString> Collapsed;   // assets whose group is folded
	assets::SProblemFilter Filter;
	assets::SValidationCounts Counts;
	std::shared_ptr<SJob> Job;
	jobs::CWorkerPool* Pool = nullptr;   // the job's, for ShutDown
	uint64 CancelGroup = 0u;             // the panel's jobs, cancelled by ShutDown
	uint64 RanAt = NeverRan;
	uint64 ListChanges = 0u;        // the list's SAssetRepairsStats::Changes
	uint64 ListMs = 0u;             // when the list's view was taken (GetLifecycleNowMs)
	uint64 FixItsChanges = ~0ull;   // the Changes FixIts were asked at
	uint32 RowsDrawn = 0u;
	double RefreshedAt = -1.0e9;   // ImGui time of the last start
	double Milliseconds = 0.0;
	bool bRefreshRequested = false;
	bool bRowsDirty = true;
	std::vector<assets::SPendingFix> Pending;
	FString Status;
	bool bStatusIsError = false;
	bool bFocused = false;
};
}
