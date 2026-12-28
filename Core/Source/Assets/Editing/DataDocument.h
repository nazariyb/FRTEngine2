#pragma once

#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Meta/AssetCommands.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/TypeDesc.h"


/**
 * An open data document (design §12.3, §9.3's document part; M6 decisions 25 and 44; piece J6): one `.frt` data asset or
 * `.frt` table as the editor edits it, between the file it was read from and the file Save writes.
 *
 * - Opened from the file once (ReadDocumentForWrite: the bytes read stably, parsed, routed by `$type`/`$rowType`), then
 *   brought to its type's current version and names (RunUpgraders), so every own key says a field's current name. A
 *   document a newer build wrote (TYPE005), one whose upgrade failed, or one EmitDocument cannot write opens read-only,
 *   saying why (ReadOnlyReason) and with the problem in GetProblems; so does every document of a process that writes
 *   nothing there (the host's GetWriteAccess: -Assets:ReadOnly=1, a scripted run outside a scratch copy, a guest).
 * - Apply(command) edits the working copy (a CDataTreeEdit, the one way to change a tree) and returns the inverse: the
 *   subtree the edit changed as it was before, at MakeOverrides' granularity (below), so undo, redo and an edit are one
 *   path. Execute, Undo and Redo keep the per-document stacks. Every change takes a new Revision from one counter of the
 *   process, so a revision never goes back and never repeats, not even for a document closed and opened again (a transient
 *   build publishes only a newer one, decision 25, K6); IsDirty compares the canonical bytes with the ones last read or saved.
 * - The first edit that applies checks the file out through the mount's VCS provider (the writer's FindProvider), after
 *   the change is made on the working copy and before it is kept (an edit that does not apply asks the VCS nothing): a
 *   refusal makes the document read-only, naming the owner the provider reports (StatusOf). Busy refuses that edit only.
 *   The VCS's calls spawn processes, so the editor's CDocumentSet runs them on a worker (PrepareCheckOut, RunCheckOut,
 *   FinishCheckOut) while the edit waits in its queue; Apply runs them at once only where no pool is given.
 * - A document does not write its file. BeginSave gives the canonical bytes (EmitDocument), MakeSaveOp the operation that
 *   writes them, with the bytes last read as its step's precondition, so a file changed meanwhile is never overwritten (the
 *   save fails stale: Revert takes the new version), and EndSave takes what became of it. The runner of the asset commands
 *   (Meta/AssetCommandRunner.h) puts the operation into the one queue of all that write; meanwhile the document can be
 *   edited, and one that was stays dirty. The meta is never written. Revert reads the file again and drops both stacks.
 * - A document follows its file when a command moves it (FollowFile), and keeps its edits and both stacks.
 *
 * The granularity. An edit's FieldPath is canonicalised (CanonicalReflectedPath: a former name, e.g. in an undo record kept
 * across a rename, names its field). Its unit root is the first prefix whose value merges whole (GetMergeUnit: a nested
 * struct that is not Instanceable, a plain array, a reference, a keyed entry's struct, a scalar); above it the own keys
 * are per field or per key. Set or add or remove at or above the unit root writes that own key; below it, inside a whole
 * value, the own value at the unit root becomes the effective value (the layers merged) with the change, reduced to what
 * differs from the default its left-out fields read as when it is a struct (MakeOverrides against FindWholeValueDefaults:
 * the enclosing C++ default's value, or a keyed entry's, map entry's, list item's or optional's element type's), since a
 * whole value replaces what the layers below gave. RemoveKey of an inherited keyed entry or string-map entry writes a tombstone (`~`), of an own one deletes it.
 * Reset deletes the own key, so the value falls back to the layers below (a table's `Defaults:`, the C++ default). The
 * inverse names the shallowest prefix whose own key the edit created, else the unit root, and holds its old own subtree
 * (Set) or nothing (Reset), so an edit and its undo leave the emitted bytes as they were.
 *
 * `$note` (a struct map's comment) is edited by a FieldPath whose last segment is `$note` (Set with a scalar, Reset), on the
 * object's own map or a nested own map; other `$`-keys are never touched, at any depth ([G5], [G7]: a nested `$version`
 * stays as written), and unknown keys stay where they are.
 *
 * Threads: the main thread (the editor applies commands at frame start), except RunCheckOut (any thread). Not copyable.
 */
namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::assets
{
class CAssetWriter;
class CMountTable;
class DocumentSnapshot_D;


// Who writes a document's file in this process (IDataDocumentHost::GetWriteAccess).
struct SDocumentWriteAccess
{
	CAssetWriter* Writer = nullptr;   // the owner root's writer; null: nothing is written at that path, Reason says why
	FString Reason;
	bool bBusy = false;   // a writer whose own op is in flight (the lifecycle's): try again at the next frame
};


/**
 * What a document needs from its process: the mount table its paths resolve in, and the writer of a path's owner root
 * (the editor: the registry's CAssetRepairs::GetWriterOf, null for a read-only run or a guest; a test: its own writer).
 * Asked when needed, never kept: the editor's writer is rebuilt when a VCS provider settles. Main thread.
 */
class IDataDocumentHost
{
public:
	virtual ~IDataDocumentHost () = default;
	[[nodiscard]] virtual const CMountTable* GetMounts () = 0;
	[[nodiscard]] virtual SDocumentWriteAccess GetWriteAccess (FStringView MountPath) = 0;
	// Where CDocumentSet runs a document's first check-out (the VCS calls spawn processes, which never run on the owner
	// thread: VcsProvider.h). Null: at once, on the calling thread (a tool host, a test).
	[[nodiscard]] virtual jobs::CWorkerPool* GetWorkerPool () { return nullptr; }
	// Not asked any more: the queue that runs a save tells the file watcher and the registry itself (CAssetRepairs).
	virtual void BeforeWrite (const SAssetOp& /*Op*/) {}
	virtual void AfterWrite (const SAssetOp& /*Op*/) {}
};


// What a save writes: a document as it was at one moment (CDataDocument::BeginSave).
struct DocumentSave_D
{
	FString Text;           // the canonical bytes
	uint64 Revision = 0u;   // the document's then
};


// The operation that writes Save to the file at MountPath, which must hold the bytes of Prior until then.
[[nodiscard]] FRT_CORE_API SAssetOp MakeSaveOp (
	FStringView MountPath,
	const DocumentSave_D& Save,
	const hash::SContentHash& Prior);


/**
 * What a field reads as when a whole value holding it leaves it out (ReadEffective's rule, which the document's edits
 * inside a whole value and the accessor's reads share): what ReadTyped leaves there, the C++ default it read the value
 * onto. Along struct fields that is the enclosing default's nested value. But ReadTyped clears a container and constructs
 * each element afresh, and constructs an optional's value afresh when it fills it, so from a list item, a keyed or
 * string-map entry, or an optional's value on, it is that element type's own defaults tree (as the cook takes it,
 * ElementDefault in TreeWalkers.cpp). CanonicalPath is from ObjectType's root (CanonicalReflectedPath). Invalid where no
 * default is known (a path that names nothing, a scalar item). Any thread (CTypeRegistry::GetDefaultsTree).
 */
[[nodiscard]] FRT_CORE_API reflect::HDataNode FindLeftOutDefault (
	reflect::TypeId ObjectType,
	FStringView CanonicalPath);
// The defaults a struct value written whole at CanonicalPath takes what it leaves out from: FindLeftOutDefault there, or
// the struct's own defaults tree when the path ends on an optional (its value is constructed afresh) or finds no map.
// Invalid for a value that is no struct.
[[nodiscard]] FRT_CORE_API reflect::HDataNode FindWholeValueDefaults (
	reflect::TypeId ObjectType,
	FStringView CanonicalPath);


class FRT_CORE_API CDataDocument
{
public:
	/**
	 * The document of the main asset Id (SubId 0) at MountPath, read and upgraded; null, with OutProblem, when the file
	 * cannot be read or parsed, or its `$type`/`$rowType` names no type this build has (TYPE001: nothing to draw it by).
	 * Host may be null (a read-only document, "no host").
	 */
	[[nodiscard]] static std::unique_ptr<CDataDocument> Open (
		IDataDocumentHost* Host,
		const SAssetId& Id,
		FStringView MountPath,
		SDiagnostic* OutProblem = nullptr);

	~CDataDocument ();
	CDataDocument (const CDataDocument&) = delete;
	CDataDocument& operator= (const CDataDocument&) = delete;

	[[nodiscard]] const SAssetId& GetId () const noexcept { return Id; }
	[[nodiscard]] const FString& GetMountPath () const noexcept { return MountPath; }
	// The document's type: a data asset's, or frt.DataTable.
	[[nodiscard]] reflect::TypeId GetType () const noexcept { return Type; }
	// A table's row type; InvalidTypeId for a data asset.
	[[nodiscard]] reflect::TypeId GetRowType () const noexcept { return RowType; }
	[[nodiscard]] bool IsTable () const noexcept { return RowType != reflect::InvalidTypeId; }
	// The type an edit of Target's value walks (the data asset's, or the row type).
	[[nodiscard]] reflect::TypeId GetObjectType () const noexcept { return IsTable() ? RowType : Type; }

	// The working copy as a tree (what EmitDocument writes and a transient build reads); valid until the next change.
	[[nodiscard]] const reflect::CDataTree& GetTree () const noexcept { return Finished; }
	// The same, unchanged by later edits and safe to read on any thread: what a worker gets.
	[[nodiscard]] std::shared_ptr<const DocumentSnapshot_D> TakeSnapshot () const;
	// New at every change (Open, Apply, Undo, Redo, Revert), from one counter of the process: it never goes back, and no two
	// documents ever share one (a document closed and opened again starts above the closed one's).
	[[nodiscard]] uint64 GetRevision () const noexcept { return Revision; }
	// The canonical bytes differ from the ones last read or saved.
	[[nodiscard]] bool IsDirty () const noexcept { return bDirty; }
	[[nodiscard]] bool IsReadOnly () const noexcept { return bReadOnly; }
	[[nodiscard]] const FString& GetReadOnlyReason () const noexcept { return ReadOnlyReason; }
	// What opening it found (TYPE005, an upgrader's reports), then the record's problems the host set.
	[[nodiscard]] const std::vector<SDiagnostic>& GetProblems () const noexcept { return Problems; }
	void SetRecordProblems (std::vector<SDiagnostic> InProblems);
	// The hash of the bytes last read or saved: the file as this document last saw it.
	[[nodiscard]] const hash::SContentHash& GetDiskHash () const noexcept { return DiskHash; }

	// A table's row key whose id (its `$id` pin, else MakeRowId(key)) is RowId; empty when no row has it.
	[[nodiscard]] FString FindRowKey (uint64 RowId) const;
	// The row's id as the registry gives it.
	[[nodiscard]] uint64 GetRowId (FStringView RowKey) const;
	// The row keys in document order.
	[[nodiscard]] std::vector<FString> GetRowKeys () const;
	// Target's own node (the data asset's root, the row's value) and its layers in merge order (the C++ defaults tree, a
	// table's `Defaults:`, the own node); invalid when Target names nothing here.
	[[nodiscard]] reflect::HDataNode GetOwnNode (const SAssetId& Target) const;
	[[nodiscard]] std::vector<reflect::HDataNode> GetLayers (const SAssetId& Target) const;

	/**
	 * Applies Command and returns its inverse (Target unchanged); nullopt, with OutError and nothing changed, when the
	 * document is read-only, the check-out was refused, Target is not this document's (or no row of it), the path names
	 * nothing, or the op does not apply there (a key that exists, an index out of range, a Reset of a key the source does
	 * not hold, a RemoveKey of an entry no layer has).
	 */
	[[nodiscard]] std::optional<SAssetCommand> Apply (const SAssetCommand& Command, FString* OutError = nullptr);
	// Apply, the inverse onto the undo stack, the redo stack emptied.
	bool Execute (const SAssetCommand& Command, FString* OutError = nullptr);
	bool Undo (FString* OutError = nullptr);
	bool Redo (FString* OutError = nullptr);
	[[nodiscard]] bool CanUndo () const noexcept { return !UndoStack.empty(); }
	[[nodiscard]] bool CanRedo () const noexcept { return !RedoStack.empty(); }
	[[nodiscard]] std::span<const SAssetCommand> GetUndoStack () const noexcept { return UndoStack; }
	[[nodiscard]] std::span<const SAssetCommand> GetRedoStack () const noexcept { return RedoStack; }
	// Whether Command would apply now; changes nothing and asks the VCS nothing.
	[[nodiscard]] bool CanApply (const SAssetCommand& Command, FString* OutError = nullptr);


	/**
	 * The first check-out in three steps, so CDocumentSet can run the VCS's part on a worker (the calls spawn processes,
	 * VcsProvider.h) while the edit that needs it waits in its queue; Apply runs the three at once when it is not done.
	 * PrepareCheckOut (main thread) says what to ask whom; RunCheckOut (any thread) asks it - CheckOut, and StatusOf for the
	 * owner when that is refused - touching no document; FinishCheckOut (main thread) takes the answer as Apply would.
	 */
	struct SCheckOutTask
	{
		IVcsProvider* Provider = nullptr;   // the mount's provider (the writer's FindProvider); outlives the task
		FString File;                       // absolute
	};


	struct SCheckOutOutcome
	{
		SVcsResult Result;
		FString Owner;   // who holds it, when refused and the provider says
	};


	enum class ECheckOutStep : uint8
	{
		Done,      // checked out already: nothing to ask
		Run,       // ask what the task says
		Busy,      // the writer is busy (the lifecycle's op): try again at the next frame
		Refused,   // read-only (now, or already): OutError says why
	};

	// No check-out yet, and nothing that makes the document read-only.
	[[nodiscard]] bool NeedsCheckOut () const noexcept { return !bReadOnly && !bCheckedOut; }
	[[nodiscard]] ECheckOutStep PrepareCheckOut (SCheckOutTask& OutTask, FString* OutError);
	[[nodiscard]] static SCheckOutOutcome RunCheckOut (const SCheckOutTask& Task);
	// True when the file is checked out now; false with OutError when refused (read-only now, naming the owner) or when the
	// VCS was busy (that edit only).
	bool FinishCheckOut (const SCheckOutOutcome& Outcome, FString* OutError);

	// The canonical bytes a save would write (EmitDocument of GetTree with the document's type).
	[[nodiscard]] bool Emit (FString& Out, SDiagnostic* OutError = nullptr) const;
	/**
	 * Takes what a save is to write, as the document is now (see the class comment). False with OutError: read-only, not to be
	 * written canonically, or too large for one journalled step. True: a save is under way until EndSave, which every
	 * BeginSave that gave true is to be followed by, in the same order. Several may be under way at once.
	 */
	[[nodiscard]] bool BeginSave (DocumentSave_D& Out, FString* OutError = nullptr);
	// bWritten: the file holds Save's bytes now, and the document is dirty only if it was edited since they were taken. It may
	// come after an EndSave that said no: an op that stopped halfway was finished. Nothing when the file was read again since.
	void EndSave (const DocumentSave_D& Save, bool bWritten);
	[[nodiscard]] bool IsSaving () const noexcept { return !SavesUnderWay.empty(); }
	// Its file has moved to NewMountPath, with the bytes that it had.
	void FollowFile (FStringView NewMountPath);
	// Reads the file again (a document whose file changed, or edits to drop); both stacks are emptied. It also asks again
	// whether the document may be written: read-only from a refused check-out ends (the next edit asks the VCS again), while
	// what the file (TYPE005, a failed upgrade) or the process (GetWriteAccess) says stays. False, with OutError and the
	// document as it was, when the file cannot be read or parsed.
	bool Revert (FString* OutError = nullptr);

	// The last thing a save, a revert or a queued command said about this document (the inspector's status line).
	[[nodiscard]] const FString& GetStatus () const noexcept { return Status; }
	[[nodiscard]] bool IsStatusError () const noexcept { return bStatusIsError; }
	void SetStatus (FString Text, bool bError);

private:
	CDataDocument () = default;

	struct SOpPlan;

	// Reads the file into the working copy (Open and Revert).
	bool Load (SDiagnostic* OutProblem);
	// Apply's change of the working copy (Tree) and its inverse; nullopt, with Tree as Finished, when it does not apply.
	// Neither checks the file out nor finishes the tree.
	[[nodiscard]] std::optional<SAssetCommand> ChangeWorkingCopy (const SAssetCommand& Command, FString* OutError);
	void Refinish ();
	bool CheckOutForEdit (FString* OutError);
	void MakeReadOnly (FString Reason);

	IDataDocumentHost* Host = nullptr;
	SAssetId Id;
	FString MountPath;
	reflect::TypeId Type = reflect::InvalidTypeId;
	reflect::TypeId RowType = reflect::InvalidTypeId;
	reflect::CDataTreeEdit Tree;
	reflect::CDataTree Finished;
	FString SavedText;             // EmitDocument's bytes when last read or saved: IsDirty compares with them
	hash::SContentHash DiskHash;   // hash::HashContent of the file's bytes when last read or saved
	uint64 Revision = 0u;
	uint64 ReadRevision = 0u;   // when the file was read last (Open, Revert)
	bool bDirty = false;
	bool bReadOnly = false;
	bool bCheckedOut = false;
	std::vector<uint64> SavesUnderWay;   // the revision that each writes
	FString ReadOnlyReason;
	std::vector<SDiagnostic> OpenProblems;
	std::vector<SDiagnostic> Problems;
	std::vector<SAssetCommand> UndoStack;
	std::vector<SAssetCommand> RedoStack;
	FString Status;
	bool bStatusIsError = false;
};
}
