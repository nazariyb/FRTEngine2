#pragma once

#include <memory>
#include <optional>
#include <vector>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"
#include "Reflect/TypeDesc.h"
#include "UI/Assets/ReferenceCell.h"
#include "UI/ReflectedObjectWidgets.h"


namespace frt
{
class CEngine;
}


namespace frt::assets
{
struct SelectionEntry_D;
class AssetSelection_T;
class CDataView;
class CRegistryView;
}


namespace frt::editor
{
enum class EEditorCommand : uint8;
struct EditorContext_H;


// What the inspector shows: a data asset, or one row of a table, named as the registry names it.
struct SInspectorTarget
{
	assets::SAssetId Id;                             // a row's has its SubId
	FString MountPath;                               // the document's file
	FString RowKey;                                  // a row's key; empty for a data asset
	reflect::TypeId Type = reflect::InvalidTypeId;   // the value's type (a row's row type)
	bool bCsv = false;                               // a row of a CSV table: shown read-only

	[[nodiscard]] bool IsValid () const noexcept { return Id.IsValid(); }
	// The record's mount path ("<file>#<row>" for a row).
	[[nodiscard]] FString GetRecordPath () const;
};


/**
 * Asking the inspector to show something, from the panels that select (the Data Browser's row, the Asset problems panel's
 * "Go to"), which hold no reference to it. The request waits until the inspector's next Draw, which makes it the editor's
 * selection (AssetSelection_T); the inspector shows that, and opens, a frame later. A record the registry has (InspectRecord)
 * or a mount path ("<file>" or "<file>#<row>", InspectPath) that the inspector resolves through the registry when it draws,
 * waiting while the registry's initial scan runs; one that names no data asset or table row is ignored (a later request
 * replaces one still waiting). Main thread.
 */
void InspectRecord (const assets::CRegistryView& View, assets::SRecordId Record);
void InspectPath (FStringView MountPath);
// Whether the inspector shows Id now (the Data Browser marks that row selected).
[[nodiscard]] bool IsInspected (const assets::SAssetId& Id) noexcept;
// The target a record names, when it is a data asset or a row of a table. This alone decides what the inspector takes: whoever
// wants to know, or opens something else for the rest, asks here.
[[nodiscard]] std::optional<SInspectorTarget> MakeInspectorTarget (
	const assets::CRegistryView& View,
	assets::SRecordId Record);


/**
 * How the editor's documents reach the disk (assets::IDataDocumentHost): through the registry's mounts and the writer of a
 * path's owner root (CAssetRepairs::GetWriterOf). Nothing writes in a read-only run (-Assets:ReadOnly=1 and every
 * scripted run but the smoke test's scratch copy) or a guest, which the reason says; while the lifecycle's own op runs
 * on a worker the writer is busy and a save waits for the next frame. A save's expected write goes to the file watcher.
 * A document's first check-out runs on the engine's worker pool.
 */
class CEditorDocumentHost final : public assets::IDataDocumentHost
{
public:
	explicit CEditorDocumentHost (CEngine& InEngine) noexcept
		: Engine(InEngine)
	{}

	[[nodiscard]] virtual const assets::CMountTable* GetMounts () override;
	[[nodiscard]] virtual assets::SDocumentWriteAccess GetWriteAccess (FStringView MountPath) override;
	[[nodiscard]] virtual jobs::CWorkerPool* GetWorkerPool () override;
	virtual void BeforeWrite (const assets::SAssetOp& Op) override;
	virtual void AfterWrite (const assets::SAssetOp& Op) override;

private:
	CEngine& Engine;
};


/**
 * Typed text as a reference (ui::IReferenceTextResolver) through the registry's live view: a mount path with an optional
 * `#label` (FindByPath), `Alias:Name` and `DataTable:T#Row` (FindPrimaryText); the record must be of the field's target
 * type (or derive from it), a row for a row reference. Describe shows a target's current path. The cell is the editor's
 * (ui::DrawReferenceCell). Every panel that draws references makes one for the drawing of a frame, over its context.
 */
class CRegistryReferenceResolver final : public ui::IReferenceTextResolver
{
public:
	// Object: whose fields it is for, where one is drawn in the place of another (ui::ReferenceCellHost_H).
	explicit CRegistryReferenceResolver (const EditorContext_H& Context, FStringView Object = {});

	virtual bool Resolve (
		FStringView Text,
		reflect::TypeId Target,
		bool bRow,
		assets::SArchiveRef& Out,
		FString& OutError) const override;
	[[nodiscard]] virtual FString Describe (const assets::SArchiveRef& Ref) const override;
	[[nodiscard]] virtual bool DrawCell (const ui::ReferenceCell_D& Cell, assets::SArchiveRef& Out) const override;

private:
	CEngine& Engine;
	ui::ReferenceCellHost_H Host;
};


/**
 * The inspector (design §12.3, M6 piece J6): the data asset, or the one row of a `.frt` table, chosen in the Data Browser
 * (or opened by the Asset problems panel's "Go to"), drawn by DrawReflectedObject through the document accessor
 * (assets::CDocumentAccess). Its header says the value's `$type` (read-only), its path, whether it has unsaved edits (*)
 * and why it is read-only, with Save, Revert, Undo and Redo; the status line says what the last of them did. It shows what the
 * editor's selection has in focus (AssetSelection_T), and keeps what it shows when that is nothing it can show. A row of a
 * CSV table is read-only, saying so, and shows its record's values (editing CSV is M11). Save, Undo and Redo are the
 * editor's commands, the same as in its menu and by key (AssetCommands_T); Revert is a request to the document, which asks
 * first where something would be lost. All of it applies at the next frame's start (CDocumentSet::ApplyPending). Every open document whose file changed on disk, shown or not, is read again when it has
 * no unsaved edits and says so when it has (CDocumentSet::ReconcileWithDisk, at each registry revision). The record's
 * problems are shown under their fields. Closed until opened from the View menu or by a selection.
 */
class CInspectorPanel
{
public:
	static constexpr const char* Name = "Inspector";

	CInspectorPanel (CEngine& InEngine) noexcept;
	~CInspectorPanel ();
	CInspectorPanel (const CInspectorPanel&) = delete;
	CInspectorPanel& operator= (const CInspectorPanel&) = delete;

	// Before the registry and the DDC go (CEditor::ShutDown): the CSV row's queued slow reads are dropped.
	void ShutDown ();
	// Every frame (also when closed: it takes requests then, and returns).
	void Draw (const EditorContext_H& Context);
	// A command given while the panel has the focus (EditorPanels_T::Execute); one that is not the panel's does nothing.
	void Execute (EEditorCommand Command, const EditorContext_H& Context);
	// Whether it had the keyboard's focus when it was last drawn.
	[[nodiscard]] bool HasFocus () const noexcept { return bFocused; }
	// Selects the entry, its path within the asset included, and opens for it at the next Draw, as InspectRecord does; one that
	// the inspector cannot show does nothing.
	void Open (const assets::SelectionEntry_D& Entry);
	void Open (const SInspectorTarget& NewTarget);
	[[nodiscard]] const SInspectorTarget& GetTarget () const noexcept { return Target; }
	// The accessor the panel draws through (null with no document): the smoke steps read and edit through it.
	[[nodiscard]] assets::CDocumentAccess* GetAccess () noexcept { return Access.has_value() ? &*Access : nullptr; }
	// Why the target has no document (it could not be opened), empty otherwise.
	[[nodiscard]] const FString& GetOpenError () const noexcept { return OpenError; }

	bool bOpen = false;

private:
	void TakeRequests (assets::AssetSelection_T& Selection);
	// Takes what the selection has in focus since the last frame, and opens the panel when it was asked for.
	void FollowSelection (const assets::AssetSelection_T& Selection);
	void SetTarget (const SInspectorTarget& NewTarget);
	void Sync (assets::CDocumentSet& Documents);
	// Reads again every clean open document whose file changed on disk, and flags a dirty one (see the .cpp).
	void ReconcileDocuments (assets::CDocumentSet& Documents);
	void RefreshProblems ();
	void DrawHeader (const EditorContext_H& Context, assets::CDataDocument& Document);
	void Revert (const EditorContext_H& Context, const assets::CDataDocument& Document);
	void DrawCsvRow ();
	void CloseCsvView ();

	CEngine& Engine;
	SInspectorTarget Target;
	std::optional<SInspectorTarget> Asked;        // selected on request: the panel opens when the selection has it
	uint64 SelectionRevision = 0u;                // the selection's, as FollowSelection last saw it
	std::unique_ptr<assets::CDataView> CsvView;   // a CSV row's cells, as the Data Browser formats them
	bool bTargetChanged = false;
	std::optional<assets::CDocumentAccess> Access;
	FString OpenError;
	uint64 OpenErrorRevision = 0u;   // the registry's, as it was then
	std::vector<SDiagnostic> Problems;
	uint64 ProblemsRevision = ~0ull;
	uint64 ReconciledRevision = ~0ull;        // the registry revision ReconcileDocuments last ran at
	uint32 ReconciledCount = 0u;              // how many documents were open then
	uint64 ReconciledDocumentRevision = 0u;   // the newest document revision then
	bool bFocusNextDraw = false;
	bool bWasVisible = false;
	bool bFocused = false;
};
}
