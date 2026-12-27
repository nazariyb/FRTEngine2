#pragma once

#include <atomic>
#include <memory>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"


/**
 * The registry's single writer (design §5.2, §5.9): it applies SRegistryDelta batches on its owner thread
 * and publishes an immutable CRegistryView after each one. CAssetRegistry (F3) wraps it with scanning,
 * Analyze and the watcher; AssetTool and tests use it directly.
 *
 * Threading. Commit, Live, AdoptImage, CompactGraph and ForEachChangeSince belong to the owner thread (the
 * thread of the first Commit or AdoptImage after construction or ReleaseOwner; checked in builds with
 * assertions). Acquire may be called from any thread at any time. Views are published through std::atomic<std::shared_ptr<const CRegistryView>>;
 * on MSVC its load is not lock-free - an internal spin bit is held while the reference count is raised - and
 * that is the accepted meaning of "Acquire never blocks": it never waits for a commit or for another
 * reader's work. (The deprecated std::atomic_load free functions are not used.) A commit copies only the
 * pages it touches; a reader holding an older view keeps it, unchanged, for as long as it likes.
 *
 * A delta is atomic: one revision, one change-ring entry per record touched, and readers see all of it or
 * none of it. RegistryDelta.h states the semantics; the parts the store decides itself:
 *	- A delta item that breaks the contract (a malformed path, an unknown mount, a tag key the type does
 *	  not declare, a duplicate SubId) is skipped and reported as a code-0 Registry problem - on the record's
 *	  path for record items, else on the item's path - and logged; the rest of the delta applies. A mount
 *	  upsert that contradicts a known mount is reported on that mount's root.
 *	- Removing a file or a record also clears its Analyze and Registry problems (its path and "path#..."),
 *	  since nothing would ever clear them otherwise; Scan and Rules problems stay with their producers.
 *	- A record upsert for a file the store does not know creates the FILES row (class Asset).
 *	- A file named in some record's Companions has class Companion whatever its record; the store never
 *	  deletes a record because of it (F3 sends none for companions). A path edge that matches no record but
 *	  a live FILES row of class Companion (a glTF's buffer) is satisfied by the file: its target is
 *	  ETargetState::Companion, the edge carries no Unresolved and has no record (SDependencyView::bCompanion),
 *	  and it is rebound like an unresolved edge whenever the path's companion state changes.
 *	- The Registry problems of a record are its edges' REF006 / PATH001 plus the contract problems of its
 *	  last upsert, recomputed whenever a target it names changes resolution.
 *
 * No user callback runs inside Commit; the change ring is read afterwards (ForEachChangeSince).
 */
namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::assets
{
// What happened to an asset record (its sub-entries, tags and edges are part of it). A record whose GUID changed in
// place (its file's meta appeared or was edited) is a Removed of the old id and an Added of the new one, one revision.
enum class ERecordChange : uint8
{
	Added,
	Removed,
	Modified
};


struct SRecordChange
{
	uint64 Revision = 0u;
	ERecordChange Kind = ERecordChange::Modified;
	SAssetId Id;
	FString MountPath;
};


struct SRegistryCommitStats
{
	double Milliseconds = 0.0;   // the last Commit, AdoptImage or compaction, publication included
	uint32 RecordsChanged = 0u;
	// The files (as spelled on disk) whose class the companion rule switched in the last Commit: named by a record
	// for the first time (now Companion), or by none any more (back to their own class). What RULE002 of their
	// folders depends on besides the folders' own files; empty after AdoptImage and a compaction.
	std::vector<FString> CompanionClassChanges;
	bool bCompactedGraph = false;
	bool bCompactedTables = false;
	bool bReplayedImage = false;   // AdoptImage replayed the image as a delta instead of taking it in bulk
	// The last Commit's or type commit's derived work (M5): the targets it resolved again (a touched primary name's name
	// targets, a touched path's or GUID's candidates) and the records whose row references it collected again. A
	// value-only re-upsert of a table its name targets point into resolves none of them and collects nothing.
	uint32 TargetsResolved = 0u;
	uint32 RowReferenceRecords = 0u;
	// The records whose Registry problems it computed again, and the references it looked up in two views for the validators
	// of the records it brought: for that re-upsert the table alone, and none.
	uint32 RecordsChecked = 0u;
	uint32 ReferencesCompared = 0u;
	// How often it walked every record for the assets that a REF001 may name (dev builds): when the first such reference needs
	// them, and not again as files change.
	uint32 CandidateWalks = 0u;
	// The files whose records the last Commit flagged StaleTags because a validator's DATA007 may be stale (M5): what
	// the record's references name came, went or changed after the view its validators looked in. Their folders are
	// scanned again (CAssetRegistry), which analyzes them.
	std::vector<FString> RevalidateFiles;
};


// What CRegistryStore::RefreshTypeTables did: the types whose tables it dropped, the pending entries it bound, and the
// files whose records it flagged StaleTags (to be analyzed again).
struct SStoreTypeRefresh
{
	std::vector<reflect::TypeId> Dropped;
	uint32 Bound = 0u;
	std::vector<FString> StaleFiles;
};


class FRT_CORE_API CRegistryStore
{
public:
	static constexpr uint32 ChangeRingCapacity = 64u * 1024u;

	CRegistryStore ();
	~CRegistryStore ();
	CRegistryStore (const CRegistryStore&) = delete;
	CRegistryStore& operator= (const CRegistryStore&) = delete;

	// Applies the delta whole, bumps the revision by one and publishes a new view. Owner thread.
	void Commit (SRegistryDelta&& Delta);

	// The current state. Owner thread only; valid until the next Commit.
	[[nodiscard]] const CRegistryView& Live () const noexcept;
	// The last published view (Live as of the last commit). Any thread.
	[[nodiscard]] std::shared_ptr<const CRegistryView> Acquire () const noexcept;

	[[nodiscard]] uint64 GetRevision () const noexcept;

	/**
	 * The initial scan of this process is over (CAssetRegistry): what no record names now is missing, and not only not read
	 * yet. Before, the store reports no reference that leads nowhere (REF001), none whose sub-asset its file does not declare
	 * any more or that names an image of a model which lives in its own file (REF005), and no path that uses a row's former key
	 * (REF006), so a start shows none that the next second takes back; a dangling row of a table that is there (REF002) is told
	 * at once. The call finds them all, with one revision when there are any and none otherwise; from then on every commit and
	 * every adopted image has them. It stays so for the life of the store, and no image keeps it. Owner thread.
	 */
	void CompleteInitialScan ();
	[[nodiscard]] bool IsInitialScanComplete () const noexcept { return bInitialScanComplete; }

	/**
	 * Hands the writer side to another thread: the next Commit, AdoptImage or compaction pins the thread that
	 * makes it. For the start-up load on a worker (§5.4 step 2): the owner thread creates the store, a worker
	 * runs ReadSnapshots and AdoptSnapshots on it (becoming its owner) and calls ReleaseOwner, and the job's
	 * completion hands the store back to the owner thread, which commits from then on - so the load costs the
	 * owner thread nothing. Only the current owner (or, before any write, anyone) calls it, and nothing touches
	 * the writer side until the hand-over is ordered by something like a job completion. Readers may Acquire
	 * throughout: they see the empty view until the adoption publishes.
	 */
	void ReleaseOwner () noexcept;

	// Every record change with a revision above Revision, oldest first. False when the bounded ring has
	// dropped some of them (64k entries): refresh everything instead. Owner thread.
	bool ForEachChangeSince (uint64 Revision, TFunctionRef<void(const SRecordChange&)> Visit) const;
	/**
	 * The companions (§5.2: a FILES row a record's Companions names, with no record of its own - a glTF's buffer) whose row
	 * a commit with a revision above Revision added, removed or gave another stat or hash, by their mount paths as spelled
	 * on disk, oldest first, once per commit. They are kept in a bounded history of their own (ChangeRingCapacity entries,
	 * its own drop mark), apart from the record ring, so companion traffic - a checkout that rewrites many buffers - never
	 * pushes a record change out of it: false when the history dropped some of the window, or after an adopted image. Such
	 * a commit changes no record - its owners are not analyzed again - but what their builds read (§7.6's declared
	 * companion), so a reader that follows the owners' loads (the dev catalog, decision 37's feed) maps each path to them
	 * itself. Costs the window's entries. Owner thread.
	 */
	bool ForEachCompanionChangeSince (uint64 Revision, TFunctionRef<void(FStringView MountPath)> Visit) const;

	/**
	 * Commits an image (a snapshot's tables, RegistryTables.h) as one delta over the current state - on an
	 * empty store, a load - rebuilding every index and re-resolving every target, then compacts the graph,
	 * sets the revision to Revision and publishes. A fresh store takes the image in bulk (its tables filled
	 * straight from the vectors, the CSR built once); a store that holds anything already, or an image with
	 * an item the delta contract rejects, gets the image replayed as a delta, with the same result. Images of different mounts can be adopted one after the
	 * other (Engine.snapshot, then AssetRegistry.snapshot). The change ring reports nothing for an image:
	 * readers refresh everything (ForEachChangeSince returns false for older revisions). A reflected type name this
	 * process does not know leaves its records frt.Unknown with Schemaless | StaleTags and their tags pending (an image
	 * with any goes to the replay; MakeImageDelta). Aliases,
	 * former paths, meta copies and tombstones (M4) are applied as a delta of the image would (a tombstone of a
	 * GUID a record holds is dropped). Owner thread.
	 *
	 * Pool: the bulk path rebuilds independent tables and indices on it at once (RegistryParallel.h: the
	 * calling thread takes part and never waits for a busy worker, so the call may run on one of Pool's own
	 * workers, the start-up load's case); null runs everything on the calling thread. Either gives the same
	 * store.
	 */
	void AdoptImage (SRegistryImage&& Image, uint64 Revision, jobs::CWorkerPool* Pool = nullptr);

	/**
	 * Compaction (§5.2 "Mutation strategy"). Edits leave garbage behind: masked and superseded edges, dead
	 * SUBENTRY and type-table rows (a record whose sub-entries changed), replaced label, companion and
	 * MultiValue lists, replaced alias and former-path lists, dead METAS and TOMBSTONES rows and the bytes of
	 * replaced or removed meta copies (M4). Commit never compacts, so an interactive commit's main-thread time stays one edit's:
	 * the owner (F3) asks NeedsCompaction at idle and inside PumpUntil and calls Compact then.
	 *	- NeedsCompaction: the graph has at least 64k garbage edges and a quarter as many as live ones, or the
	 *	  record tables have at least 4096 dead rows and a quarter of their rows dead, or at least 16k garbage
	 *	  pool items and a quarter of the pools, or METAS at least 1 MiB of garbage bytes and a quarter of its bytes.
	 *	- Compact: compacts what NeedsCompaction names and publishes; nothing when nothing is due.
	 *	- CompactGraph: rebuilds the forward and reverse CSR from the live edges. No row number changes, so it
	 *	  publishes without a new revision.
	 *	- CompactTables: rebuilds SUBENTRY (each live record's sub-entries in declared order, records by row),
	 *	  every type table without dead rows, the label, companion, Multi and STRINGS pools, the AssetId64
	 *	  index, and the identity state: the alias and former-path lists (the alias index rebuilt), METAS (a
	 *	  block KeepsMetaBlock keeps stays, the live copies of the others are packed into new blocks) and
	 *	  TOMBSTONES (their GUID indices rebuilt). Sub-entry and type-table row numbers change, so it publishes a new revision (SRecordIds of an
	 *	  older view fail their check) with no change-ring entry: no record's content changed. FILES, FOLDERS
	 *	  and ASSETS rows of removed items are not reclaimed (they are skipped by every scan); a restart, which
	 *	  adopts a snapshot of the live rows, drops them.
	 * Readers holding older views keep the columns they have. All four belong to the owner thread.
	 */
	[[nodiscard]] bool NeedsCompaction () const noexcept;
	void Compact ();
	void CompactGraph ();
	void CompactTables ();

	[[nodiscard]] const SRegistryCommitStats& GetLastCommitStats () const noexcept { return LastStats; }

	// ---- Types after a module load (M5; §5.2 TagSchemaHash, §6.7) ----

	/**
	 * Compares the tables of Types (only those: an empty span compares none) with the type registry now: a table whose
	 * TagSchemaHash differs from its type's (a key, a default, an enum's values changed), or whose recorded CodeStamp for
	 * the running configuration is not its type's now (decision 9: for a type with functions, the module's build changed;
	 * RegistryTables.h STypeStamps), is dropped and made again from the type's keys, keeping the other configurations'
	 * stamps; its records and sub-entries keep a row with no tags and are flagged StaleTags, so the next pass of their
	 * files analyzes them again (Analyze-only, nothing else of the record changes). Then binds what is pending
	 * (SPendingTypeTags): an entry whose type name now resolves with the hash and this configuration's stamp it was
	 * gathered under moves to that type's table with its tags (the table taking the pending type's other stamps), with no
	 * Analyze; with another hash or stamp it is dropped and its record stays StaleTags. A record bound through one of its type's FormerTypeNames, and, over
	 * every table whatever Types holds, the records of a type a reload renamed in this process (its TypeId rebound
	 * through FormerTypeNames) and the owners of its sub-entries, are flagged LoadedThroughRedirect, as a snapshot's or a
	 * journal's decode flags them. One revision when anything changed (a table dropped, a pending name resolved, a type
	 * renamed), none otherwise. Owner thread.
	 */
	SStoreTypeRefresh RefreshTypeTables (std::span<const reflect::TypeId> Types);
	// RefreshTypeTables over every type the store has a table of (a store loaded while the type registry changed).
	SStoreTypeRefresh RefreshAllTypeTables ();
	// The records of Types (a type its module did not register again) flagged StaleTags, tags and edges kept until a
	// pass analyzes them; returns their files. One revision. Owner thread.
	std::vector<FString> MarkTypesStale (std::span<const reflect::TypeId> Types);
	// The tables of Types bound or unbound (§6.7: ReleaseTypes unbinds the image's), seen from the next publish on.
	void SetTypeTablesBound (std::span<const reflect::TypeId> Types, bool bBound);
	[[nodiscard]] bool IsTypeTableBound (reflect::TypeId Type) const noexcept;
	// How many times RefreshTypeTables dropped the type's table since construction (the re-gather count of a type).
	[[nodiscard]] uint32 GetTypeTableDrops (reflect::TypeId Type) const noexcept;
	// Pending entries (records and sub-entries whose type this process lacks) the store holds.
	[[nodiscard]] uint32 GetPendingCount () const noexcept;

	// What the store keeps resident (§5.11's budget): the live view's tables (CRegistryView::GetMemoryStats)
	// plus the writer's own state - folder lists, target and companion maps, problem subjects - and the
	// change ring. Owner thread.
	[[nodiscard]] SRegistryMemoryStats GetMemoryStats () const;

private:
	struct SRingEntry;
	struct SWriterState;
	class CWriter;
	friend class CWriter;

	void CheckOwnerThread ();
	SStoreTypeRefresh RefreshTypes (std::span<const reflect::TypeId> Types, bool bAll);
	void Publish ();
	[[nodiscard]] bool IsEmpty () const noexcept;
	[[nodiscard]] bool GraphNeedsCompaction () const noexcept;
	[[nodiscard]] bool RecordTablesNeedCompaction () const noexcept;
	void RunCompaction (bool bGraph, bool bTables);
	void CompactGraphTables ();
	void InstallGraphTables (std::span<const SEdgeRow> Edges, std::span<const SPoolRange> Ranges);
	void CompactRecordTables ();
	void InitTables ();
	void ResetToEmpty ();
	void FinishTypeCommit (CWriter& TypeWriter);
	void CollectAdoptedStamps (const SRegistryImage& Image);

	CRegistryView LiveView;
	std::unique_ptr<SWriterState> Writer;
	std::atomic<std::shared_ptr<const CRegistryView>> Published;
	uint64 Epoch = 1u;
	uint64 OwnerThread = 0u;
	bool bInitialScanComplete = false;
	SRegistryCommitStats LastStats;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::ERecordChange,
	FRT_ENUM_ENTRY(frt::assets::ERecordChange, Added),
	FRT_ENUM_ENTRY(frt::assets::ERecordChange, Removed),
	FRT_ENUM_ENTRY(frt::assets::ERecordChange, Modified));
