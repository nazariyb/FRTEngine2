#pragma once

#include <filesystem>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

#include "CoreTypes.h"
#include "Containers/String.h"
#include "Assets/Registry/DataView.h"


namespace frt
{
class CEngine;
}


namespace frt::editor
{
enum class EEditorCommand : uint8;
struct EditorContext_H;


/**
 * The Data Browser (design §12.2, M5 piece L5): the registry as a spreadsheet, read-only, with nothing loaded. It only
 * draws its view model (assets::CDataView, Assets/Registry/DataView.h), which decides the rows, columns and cells:
 *  - rows: what the query bar's §5.8 query matches - data assets of a type (`type:WeaponData`), the rows of one table
 *    (`table:Ammo`), the rows of every table of a row type (`rows type:AmmoRow Level>10 order:XP desc`);
 *  - columns: $Name, $Path, $Problems, $Referencers and the rows' tag keys; the Columns menu adds Hidden tag keys and
 *    the slow columns (fields with no tag, read from the documents' cached trees, "slow column: N files read");
 *  - a filter row under the headers appends a predicate per column; clicking a header sorts by it, which partial-sorts
 *    the rows fetched so far (the window grows as the list scrolls; rows are virtualized, so a 500k-row result costs
 *    its visible rows - the status line shows the table's draw time);
 *  - pivots: a reference cell opens its target, and a row's context menu opens its referencers (`ref:...`);
 *  - saved views (query, optional columns, filters, sort) in <project>/Local/Editor/DataViews.yml, written only by an
 *    explicit Save, never in a scripted run.
 * No inline edit: the selection is the inspector's target (InspectorPanel.h, M6), where a data asset or a `.frt` table's
 * row is edited (a CSV table's rows read-only). No CSV export until M11.
 *
 * It polls like the Assets panel (§5.9): the view runs again when its query, filters or sort change, and when the
 * registry's revision or the worker pool's epoch moved while the panel is visible. It is closed until opened from the
 * View menu.
 */
class CDataBrowserPanel
{
public:
	static constexpr const char* Name = "Data Browser";

	// Every frame (also when closed: it returns at once). The engine's registry, DDC and pool.
	void Draw (CEngine& Engine);
	// A command given while the panel has the focus (EditorPanels_T::Execute); one that is not the panel's does nothing.
	void Execute (EEditorCommand Command, const EditorContext_H& Context);
	// Whether it had the keyboard's focus when it was last drawn.
	[[nodiscard]] bool HasFocus () const noexcept { return bFocused; }
	// The pool's queued reads dropped; before the engine's registry and pool go.
	void ShutDown ();

	// The query, as if typed: it runs at the next Draw while the panel is open, or at RefreshNow.
	void SetQuery (FStringView Text);
	// Runs the view now, open or not (scripted runs): false without a registry whose initial scan is complete.
	bool RefreshNow (CEngine& Engine);
	[[nodiscard]] assets::CDataView* GetView () noexcept { return View.get(); }
	// The table drew this many rows in the last frame it was visible.
	[[nodiscard]] uint32 GetDrawnRows () const noexcept { return DrawnRows; }

	// Where saved views live: <project>/Local/Editor/DataViews.yml (<engine>/Local without a project).
	[[nodiscard]] static std::filesystem::path GetSavedViewsPath ();

	bool bOpen = false;

private:
	assets::CDataView& EnsureView (CEngine& Engine);
	void DrawToolbar (CEngine& Engine);
	void DrawTable (CEngine& Engine);
	// The view's sort and the table's, reconciled after the table's headers (the view's wins unless a header was clicked).
	void SyncSort (uint64 Signature, std::span<const assets::SDataColumn> Columns);
	void LoadSavedViews ();
	bool SaveView (CEngine& Engine);

	std::unique_ptr<assets::CDataView> View;
	FString QueryText;                                 // the query bar's text
	std::unordered_map<FString, FString> FilterText;   // the filter row's text, by column key
	std::vector<assets::SDataViewSettings> SavedViews;
	bool bSavedViewsLoaded = false;
	FString SaveName;
	FString SaveMessage;
	uint32 DrawnRows = 0u;
	double DrawMilliseconds = 0.0;   // the table's last draw
	uint64 DrawnSignature = 0u;      // the column set the table was last drawn with
	FString SyncedSortColumn;        // the sort the view and the table last agreed on
	bool bSyncedDescending = false;
	bool bFocused = false;
};
}
