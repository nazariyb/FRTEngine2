#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Meta/AssetCommands.h"
#include "Containers/String.h"
#include "Reflect/DataTree.h"
#include "Reflect/ReflectedAccess.h"
#include "Reflect/TypeRegistry.h"


/**
 * The editor's open data documents (design §12.3; M6 decisions 25, 44 and 45; piece J6): CDataDocument by asset id, the
 * command queue the frame applies, the dirty list, and the document accessor the inspector draws through.
 *
 * - Open documents by their main asset's id (a table's rows share its document). Open reads a document once and keeps it
 *   until Close; a dirty one is kept until it is saved, reverted or closed with bDiscard.
 * - The command queue: the inspector's edits (CDocumentAccess::RequestEdit wraps each SReflectedEdit into an
 *   SAssetCommand) and its Save, Revert, Undo and Redo requests wait here until ApplyPending, which the editor calls at
 *   the start of a frame (CEditor::ApplyCommands), so nothing changes a tree while a panel draws from it. Each outcome is
 *   the document's status line (CDataDocument::GetStatus).
 * - With a runner of the asset commands (SetCommands) an edit and a save that a panel asks for here are commands like any
 *   other: they go to it, get their place in the history of all commands, and come back as requests of the queue. A set
 *   without one applies the edits itself and saves nothing, since nobody writes a file there.
 * - The dirty list (GetDirtyDocuments): what K6's transient builds and the module barrier re-run (decision 25).
 *
 * Threads: the main thread; only a first check-out's VCS calls run on the host's pool (ApplyPending, ShutDown). Documents
 * live in unique_ptrs: a pointer to one stays valid until it is closed.
 */
namespace frt::assets
{
// What became of one request to a document, for whoever made it (CDocumentSet::FollowLastRequest).
struct DocumentRequest_D
{
	bool bEnded = false;   // the document took it or refused it, or was closed before its turn came
	bool bRefused = false;
	FString Reason;                       // of the refusal
	std::optional<DocumentSave_D> Save;   // RequestBeginSave's, when it was not refused
};


// Who runs what is asked of the open documents (AssetCommands_T). Main thread, inside the set's own calls: it may ask the set
// for more, and may not close a document.
class DocumentCommands_I
{
public:
	virtual ~DocumentCommands_I () = default;
	virtual void Submit (SAssetCommand Command) = 0;
	// The steps on the document's own stacks are not the history's any more: it was reverted or closed.
	virtual void OnStepsDropped (const SAssetId& Document) = 0;
};


class FRT_CORE_API CDocumentSet
{
public:
	explicit CDocumentSet (IDataDocumentHost* InHost = nullptr) noexcept;
	~CDocumentSet ();
	CDocumentSet (const CDocumentSet&) = delete;
	CDocumentSet& operator= (const CDocumentSet&) = delete;

	void SetHost (IDataDocumentHost* InHost) noexcept { Host = InHost; }
	[[nodiscard]] IDataDocumentHost* GetHost () const noexcept { return Host; }
	// Null: nobody runs commands here (any more). It outlives the set, or is taken away before it goes.
	void SetCommands (DocumentCommands_I* InCommands) noexcept { Commands = InCommands; }

	// The open document of Id's main asset, opened from MountPath first when it is not; null, with OutProblem, when it
	// cannot be opened (CDataDocument::Open).
	CDataDocument* Open (const SAssetId& Id, FStringView MountPath, SDiagnostic* OutProblem = nullptr);
	// The open document of Id's main asset (any SubId), or null.
	[[nodiscard]] CDataDocument* Find (const SAssetId& Id) const noexcept;
	// Closes it; a dirty one only with bDiscard. False when it stays open (dirty) or was not open.
	bool Close (const SAssetId& Id, bool bDiscard = false);
	// Closes every clean document (a reload of the project's view, a module barrier that left a type unbound is not one).
	void CloseClean ();
	[[nodiscard]] uint32 GetCount () const noexcept { return static_cast<uint32>(Documents.size()); }
	[[nodiscard]] std::vector<CDataDocument*> GetDocuments () const;
	// The documents with unsaved edits, by id.
	[[nodiscard]] std::vector<CDataDocument*> GetDirtyDocuments () const;
	// A command moved the document's file to NewMountPath: it stays open, with its edits and its steps.
	void FollowFile (const SAssetId& Document, FStringView NewMountPath);

	/**
	 * The open documents against what the registry hashes their files as now (RegistryHash: the content hash of the file at
	 * a mount path, zero when it has none): a document whose file the registry hashes differently from the bytes the
	 * document last read or saved (GetDiskHash) changed on disk, a pull or another tool. A clean one reads it again (a
	 * queued Revert, so coming back to it never shows the old bytes); a dirty one says so in its status (its Save is refused
	 * as stale; Revert takes the new bytes) and reads it again once its edits are undone. Each registry hash is acted on
	 * once per document, so a registry that has not yet seen a save of ours (the hash it had before, seen already) changes
	 * nothing. Does nothing while requests wait
	 * (a queued Revert is about to change what a document last read), and leaves out a document that is being saved: the
	 * registry may see its new bytes before it knows that they are its own. What a revert that failed left in the status goes
	 * when the file has the document's own bytes again. Returns how many documents it found changed.
	 * The editor calls it at each registry revision.
	 */
	uint32 ReconcileWithDisk (TFunctionRef<hash::SContentHash(FStringView MountPath)> RegistryHash);

	// What a panel asks for, a command where commands are run (SetCommands): an edit; without them it joins the queue below. And
	// a save; without them it is refused.
	void Enqueue (SAssetCommand Command);
	void RequestSave (const SAssetId& Document);

	// ---- The command queue (applied by ApplyPending, at frame start) ----
	void RequestEdit (SAssetCommand Command);
	// A step of the document's own stack. The runner follows it (FollowLastRequest) and keeps its history; one that nobody
	// follows takes the document's steps out of the history.
	void RequestUndo (const SAssetId& Document);
	void RequestRedo (const SAssetId& Document);
	// What a save is to write, taken when the edits before it are in the document (CDataDocument::BeginSave).
	void RequestBeginSave (const SAssetId& Document);
	// Waits until no save of the document is under way.
	void RequestRevert (const SAssetId& Document);
	/**
	 * The request that was made last, which says what becomes of it. A document's status line cannot: it says what became of
	 * the last one that anybody made.
	 */
	[[nodiscard]] std::shared_ptr<const DocumentRequest_D> FollowLastRequest ();
	[[nodiscard]] bool HasPending () const noexcept { return !Pending.empty(); }
	// Whether something waits for this document (any SubId of it).
	[[nodiscard]] bool HasPending (const SAssetId& Document) const noexcept;
	// Whether what waits for it may leave it with unsaved edits: an edit, an undo or a redo.
	[[nodiscard]] bool HasPendingEdit (const SAssetId& Document) const noexcept;
	// The number of the last edit, undo or redo that was asked of it, each a new one, applied or not; 0: none since it was
	// opened.
	[[nodiscard]] uint64 GetLastEdit (const SAssetId& Document) const noexcept;
	// Whether its first check-out is on a worker, or its answer waits for the next ApplyPending: that call goes on with the edit.
	[[nodiscard]] bool IsCheckingOut (const SAssetId& Document) const noexcept;
	/**
	 * Applies the queue in order: each edit through CDataDocument::Execute, each request through Undo, Redo, BeginSave or
	 * Revert, its outcome the document's status line. A revert while a save is under way stays queued for the next call, and
	 * so does everything after it for that document. With a host pool (IDataDocumentHost::GetWorkerPool), a document's
	 * first edit that applies starts its check-out on a worker (the VCS's calls spawn processes) and waits in the queue,
	 * with everything after it for that document, until a later call finds the answer; an edit that does not apply asks
	 * nothing. Returns how many were applied.
	 */
	uint32 ApplyPending ();
	/**
	 * Ends a drag (AssetCommandOptions_D::Interaction) that got no edit since the frame before: its widget is gone and sent no
	 * command that ends it, since its panel was closed or shows another asset. The editor calls it after ApplyPending in
	 * every frame that begins without an active ImGui item.
	 */
	void EndLostInteraction ();
	// Before the pool and the VCS providers go (CEditor::ShutDown): a check-out not started is dropped, a running one waited
	// for (pumping the pool, PumpUntil). The destructor touches no pool.
	void ShutDown ();

private:
	enum class ERequest : uint8
	{
		Edit,
		Undo,
		Redo,
		BeginSave,
		Revert
	};


	struct SRequest
	{
		ERequest Kind = ERequest::Edit;
		SAssetId Document;                             // the main asset's id
		SAssetCommand Command;                         // Edit only
		std::shared_ptr<DocumentRequest_D> Followed;   // null: nobody asks what becomes of it
	};


	// Per open document, what ReconcileWithDisk last saw: the registry's hash, and whether it only flagged the document
	// (dirty) for it, so that the document reads the file once its edits are undone.
	struct SReconciled
	{
		hash::SContentHash Hash;
		bool bFlagged = false;
	};


	// A first check-out on a worker: the worker writes Outcome and bRan; bFinished is set when its work is gone, run or
	// dropped (a module barrier's drain), by the guard the work holds.
	struct SCheckOutJob
	{
		CDataDocument::SCheckOutOutcome Outcome;
		std::atomic<bool> bRan = false;
		std::atomic<bool> bFinished = false;
	};


	enum class ECheckOutWait : uint8
	{
		Ready,
		Hold,
		Refused
	};

	void AddRequest (ERequest Kind, const SAssetId& Document, SAssetCommand Command = {});
	static void EndRequest (const SRequest& Request, bool bRefused, FStringView Reason);
	void DropSteps (const SAssetId& Document) const;

	// The check-out an edit of Document waits for: Ready (checked out now), Hold (asked, or the writer busy: keep the
	// request), Refused (the edit does not apply, or the document is read-only now: OutError says why).
	ECheckOutWait StepCheckOut (
		jobs::CWorkerPool& Pool,
		CDataDocument& Document,
		const SAssetCommand& Command,
		FString& OutError);

	IDataDocumentHost* Host = nullptr;
	DocumentCommands_I* Commands = nullptr;
	std::map<SGuid, std::unique_ptr<CDataDocument>> Documents;
	std::vector<SRequest> Pending;
	std::map<SGuid, uint64> LastEdits;   // by document
	uint64 EditCount = 0u;               // of all documents
	std::map<SGuid, SReconciled> ReconciledHashes;
	std::map<SGuid, FString> FailedReverts;                     // by document: what the last revert, which failed, left in the status
	std::map<SGuid, std::shared_ptr<SCheckOutJob>> CheckOuts;   // by document
	jobs::CWorkerPool* CheckOutPool = nullptr;                  // the pool CheckOutGroup belongs to
	uint64 CheckOutGroup = 0u;
};


/**
 * The document accessor (M6 decisions 12 and 45; [G6]): IReflectedAccess over one target of an open document - a data
 * asset's root, or one row of a `.frt` table - for DrawReflectedObject. Reads are the document's: presence is the own
 * key (the override marker), values are effective (MergeLayers of the C++ defaults tree, a table's `Defaults:` and the
 * own value; a field a whole value leaves out reads as ReadEffective reads it, FindLeftOutDefault: the enclosing C++
 * default's value, or inside a container's entry or an optional's value the element type's default). It follows the
 * document: each read rebuilds the trees when the document's revision or the type's schema
 * moved since (an edit applied, a revert, a module barrier that rebound the type), so a node it hands out is valid until
 * the next edit is applied (frame start) or the type is rebound. A path whose last segment is `$note` reads the own
 * map's comment there. RequestEdit never changes anything at once: it wraps the edit into an SAssetCommand for the set's
 * queue (false when the document is read-only, closed or not of this target), which the frame applies.
 *
 * Neither copyable nor movable (CTreeLayersAccess): the inspector emplaces a new one when its target changes.
 */
class FRT_CORE_API CDocumentAccess final : public reflect::CTreeLayersAccess
{
public:
	// Target: a data asset (SubId 0) or a row (its SubId) of a document Set holds open.
	CDocumentAccess (CDocumentSet& InSet, const SAssetId& InTarget, reflect::TypeId ObjectType);

	virtual bool ForEachField (
		FStringView Path,
		TFunctionRef<void(const reflect::SReflectedField&)> Visit) const override;
	[[nodiscard]] virtual reflect::HDataNode Read (FStringView Path) const override;
	[[nodiscard]] virtual bool IsPresent (FStringView Path) const override;
	[[nodiscard]] virtual bool IsReadOnly () const override;
	virtual bool RequestEdit (const reflect::SReflectedEdit& Edit) override;

	[[nodiscard]] const SAssetId& GetTarget () const noexcept { return Target; }
	// The document, while it is open.
	[[nodiscard]] CDataDocument* GetDocument () const noexcept { return Set->Find(Target); }

private:
	// Rebuilds the trees when the document or its type moved (see the class comment); false when nothing can be read.
	bool EnsureCurrent () const;

	CDocumentSet* Set = nullptr;
	SAssetId Target;
	reflect::TypeId ObjectType = reflect::InvalidTypeId;
	mutable const CDataDocument* BuiltFor = nullptr;
	// Revisions never repeat across documents, so a document closed and opened again, even at the old one's address, is
	// never taken for the one these trees were built from.
	mutable uint64 BuiltRevision = 0u;
	mutable reflect::SSchemaRecord BuiltSchema;
	mutable bool bBuiltBound = false;
	mutable reflect::CDataTree Effective;
	mutable reflect::HDataNode Own;
};
}
