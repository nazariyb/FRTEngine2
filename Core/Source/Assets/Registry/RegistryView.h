#pragma once

#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Functional/FunctionRef.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"


/**
 * An immutable snapshot of the asset registry at one revision (design §5.7, §5.9): every read lives here,
 * so one view gives consistent answers across calls. CRegistryStore publishes a new view after every
 * commit; the owner thread reads the live one, other threads acquire the last published one and keep it as
 * long as they like - pages are shared copy-on-write, so a view never changes and holding one never blocks
 * a commit.
 *
 * An SRecordId carries the revision of the view that produced it; every other view rejects it (the
 * accessors return false or nothing), so an id never silently names another record after a later commit.
 * Code that keeps a record across frames keeps its SAssetId (or path) and re-resolves it.
 *
 * Paths are mount paths (RegistryTypes.h); a sub-entry's path is its file's path, '#', and its label.
 * Lookups by path compare under the portable fold (§5.2); the FILES and FOLDERS accessors that say so use
 * the mount's file-system rule. Nothing here touches the disk or the engine's memory pool.
 *
 * Queries (§5.7): Compile, Run and RunText are declared here and implemented by the query engine
 * (Registry/QueryEngine.cpp, which documents their semantics; include QueryEngine.h for SCompiledQuery and
 * SQueryStats). FindPrimary/FindRow and the typed GetTag (defined below) are M5's; not here yet: ICatalog (M6). G3 and H3
 * read the tables through GetTables (RegistryTables.h).
 */
namespace frt::assets
{
struct SAssetQuery;       // AssetQuery.h
struct SCompiledQuery;    // QueryEngine.h
struct SQueryStats;       // QueryEngine.h

// A record copied out of a view; owns its strings.
struct SAssetData
{
	SRecordId Record;
	SAssetId Id;
	SAssetId64 Id64;
	reflect::TypeId Type = reflect::InvalidTypeId;           // reflected (a row: its row type)
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;    // a sub-entry: its type's GetDefaultAssetType (frt.Mesh)
	ERecordFlags Flags {};
	FString MountPath;                  // "#label" suffix for sub-entries
	FString Name;                       // the file's stem, or the sub-entry's label
	uint64 Revision = 0u;               // the registry revision at which this record last changed
};

/**
 * One edge as a reader sees it. From is the record that declares it (the sub-entry for FromSub != 0 when
 * that sub-entry exists). To is the record it resolves to (the sub-entry named by TargetSub when there is
 * one, else the file's record), invalid while Flags has Unresolved - also when the target is ambiguous
 * under the portable fold (bAmbiguous, PATH001), and invalid for an edge to a companion file (bCompanion: a
 * glTF's buffer, a FILES row with no record), which is satisfied and so carries no Unresolved - `is:broken-ref`
 * and the unresolved counts skip it. The views point into the view's pools.
 */
struct SDependencyView
{
	SRecordId From;
	SRecordId To;
	uint64 FromSub = 0u;
	uint64 TargetSub = 0u;
	EDepFlags Flags {};                 // as declared, plus Unresolved when neither resolved nor a companion
	FStringView TargetPath;             // the path the source wrote ("#label" included); a Guid target's hint; a Name target's name
	SAssetId TargetId;                  // a Guid target's id; a resolved Path target's record id and TargetSub
	FStringView FieldPath;
	bool bAmbiguous = false;
	bool bCompanion = false;            // the target is a companion file (no record, To invalid, not Unresolved)
	bool bGuidTarget = false;           // declared by id (TargetId as declared), else by TargetPath
	bool bRedirected = false;           // resolved through an alias, a former path, name or row key (REF006, is:redirected; M4)
	bool bNameTarget = false;           // M5: declared by name (TargetPath holds it; ETargetKind::Name)
	reflect::TypeId ExpectedType = reflect::InvalidTypeId;   // M5: the type the field's reference names
};

// A bundle member of a primary record (§10.3, CRegistryView::ForEachBundleMember). The views point into the view's pools.
struct SBundleMemberView
{
	FStringView Bundle;
	FStringView FieldPath;
	SRecordId To;                       // what it names now (a row: the row's sub-entry, or its table once the row is gone);
	                                    // invalid while it names no record, or a sub-asset its file does not have
	SAssetId TargetId;                  // the id it was declared by, or its record's for a path that resolves; else invalid
	FStringView TargetPath;             // the path or name the source wrote; an id's hint
};

// A METAS entry (M4). Its bytes are compressed with others' (RegistryTables.h SMetaBlock): ReadMetaCopyBytes reads them.
struct SMetaCopyView
{
	SGuid Guid;
	uint64 Hash = 0u;
	uint32 Size = 0u;                   // of the bytes
	FStringView SourcePath;
	uint32 Row = ~0u;                   // the METAS row in its view
};

// A TOMBSTONES entry (M4).
struct STombstoneView
{
	SGuid Guid;
	FStringView LastPath;
	hash::SContentHash Hash;
	platform::SFileIdentity Identity;
	int64 RemovedFileTime = 0;
};

struct SMountInfo
{
	FStringView Name;
	MountId Id = InvalidMountId;
	bool bCaseSensitive = false;
	uint32 RootFolder = InvalidRow;
};

struct SFileData
{
	FStringView MountPath;              // on-disk spelling
	MountId Mount = InvalidMountId;
	uint64 Size = 0u;
	int64 MTime = 0;
	platform::SFileIdentity Identity;
	hash::SContentHash ContentHash;     // zero: not hashed
	uint64 MetaHash = 0u;
	EFileClass Class = EFileClass::Unclaimed;
	EMetaState MetaState = EMetaState::PendingMeta;
	SRecordId Record;                   // invalid when the file has no record
	uint32 Folder = InvalidRow;
};

struct SFolderData
{
	FStringView MountPath;
	MountId Mount = InvalidMountId;
	uint32 Parent = InvalidRow;
	uint32 PreorderBegin = 0u;          // the subtree: folders of the mount with PreorderBegin in [Begin, End)
	uint32 PreorderEnd = 0u;
	uint32 RuleFile = InvalidRow;
};

struct SRuleFileData
{
	MountId Mount = InvalidMountId;
	uint32 Folder = InvalidRow;         // InvalidRow: the mount's Config/Assets.yml
	FStringView FolderMountPath;        // empty for the mount's Config/Assets.yml
	uint64 RulesHash = 0u;
};

enum class EDumpFlags : uint8
{
	None = 0,
	NoFolders = 1 << 0,                 // leave out the folder list
	NoProblems = 1 << 1,                // leave out diagnostics
};

[[nodiscard]] constexpr EDumpFlags operator| (EDumpFlags A, EDumpFlags B) noexcept
{
	return static_cast<EDumpFlags>(static_cast<uint8>(A) | static_cast<uint8>(B));
}

[[nodiscard]] constexpr bool HasDumpFlag (EDumpFlags Flags, EDumpFlags Flag) noexcept
{
	return (static_cast<uint8>(Flags) & static_cast<uint8>(Flag)) != 0u;
}


class FRT_CORE_API CRegistryView final
{
public:
	CRegistryView ();
	CRegistryView (const CRegistryView&);
	CRegistryView& operator= (const CRegistryView&);
	~CRegistryView ();

	[[nodiscard]] uint64 GetRevision () const noexcept;
	// Whether the record is in this view and was produced by it (its revision is this view's).
	[[nodiscard]] bool IsValid (SRecordId Record) const noexcept;

	// ---- Records (§5.7) ----
	[[nodiscard]] EExists Exists (const SAssetId& Id) const;                    // Yes or No (a view is complete)
	// Canonical, then the alias index (§5.2: a consolidated GUID, a renamed sub-asset's new label); bOutRedirected says
	// the hit came through an alias (is:redirected, REF006).
	[[nodiscard]] std::optional<SRecordId> Find (const SAssetId& Id, bool* bOutRedirected = nullptr) const;
	[[nodiscard]] std::optional<SRecordId> Find (SAssetId64 Id) const;
	// Portable fold (§5.2); "path#label" names a sub-entry (its id, its label, then the label under the fold). A path
	// no record has may be a record's former path (FormerPaths, M4). A folded path that matches two records (PATH001)
	// fails: nullopt, and OutError says so. OutNotice: REF006 (info) when the hit came through a former path, a spelling
	// of the path or of the label other than the file's, or the key a table's row had before a rename; cleared otherwise.
	[[nodiscard]] std::optional<SRecordId> FindByPath (FStringView MountPath, SDiagnostic* OutError = nullptr, SDiagnostic* OutNotice = nullptr) const;
	/**
	 * The primary directory (§10.1-§10.2, decision 18; M5): the asset record named Alias:Name - its alias the asset
	 * type's PrimaryAlias (`DataTable`, `InputMap`) or its reflected type's (`meta::Primary("Weapon")`), its name the
	 * producer's PrimaryName or else the file's stem (GetPrimaryName) - with both compared under the portable fold. When no
	 * record has the name, the one record that had it before (its FormerNames, the id ledger): ResolvePrimaryName's rule.
	 * nullopt for none, for a duplicate name (NAME001: neither resolves by name until one is renamed) and for a former name
	 * that several records claim (NAME003).
	 */
	[[nodiscard]] std::optional<SRecordId> FindPrimary (FStringView Alias, FStringView Name) const;
	// The same; OutNotice: REF006 (info) when the hit came through a former name, cleared otherwise.
	[[nodiscard]] std::optional<SRecordId> FindPrimary (FStringView Alias, FStringView Name, SDiagnostic* OutNotice) const;
	// "Alias:Name" (FindPrimary) or "Alias:Name#Row" (FindPrimary, then FindRowRedirected), the §4.4 text forms.
	[[nodiscard]] std::optional<SRecordId> FindPrimaryText (FStringView Text) const;
	/**
	 * A row of a table record (a sub-entry whose label holds no ':', §3.6): by its key, byte for byte (another case is
	 * another key), as FindTableRow matches it - or by its RowId (its SubId: the `$id` pin, else MakeRowId(key)). Table:
	 * the table's id (canonical, then the alias index) or its record of this view.
	 */
	[[nodiscard]] std::optional<SRecordId> FindRow (const SAssetId& Table, FStringView RowKey) const;
	[[nodiscard]] std::optional<SRecordId> FindRow (const SAssetId& Table, uint64 RowId) const;
	[[nodiscard]] std::optional<SRecordId> FindRow (SRecordId Table, FStringView RowKey) const;
	[[nodiscard]] std::optional<SRecordId> FindRow (SRecordId Table, uint64 RowId) const;
	// FindRow by key, and when no row has the key the row that had it before its rename (its `$id` pin is the key's id;
	// bOutRedirected): the rule a row key resolves by everywhere (FindTableRowRedirected).
	[[nodiscard]] std::optional<SRecordId> FindRowRedirected (SRecordId Table, FStringView RowKey, bool* bOutRedirected = nullptr) const;
	/**
	 * How many records (assets or sub-entries) reference a table row (§5.2's per-table RowId -> referrer count): each
	 * record or sub-entry with a resolved live edge to the row - a Row edge, or a name target "DataTable:T#Row" - counts
	 * once. Row: the row's sub-entry; or the table and a RowId, which also counts referrers of a row that is gone.
	 */
	[[nodiscard]] uint32 GetRowReferrerCount (SRecordId Row) const noexcept;
	[[nodiscard]] uint32 GetRowReferrerCount (SRecordId Table, uint64 RowId) const noexcept;
	bool GetRecord (SRecordId Record, SAssetData& Out) const;
	// A table's row type, whether or not it has rows; InvalidTypeId for any other record and for a type this process lacks.
	[[nodiscard]] reflect::TypeId GetRowType (SRecordId Table) const noexcept;
	// The record's sub-entries (an asset record's), in the order its producer declared them.
	void ForEachSubEntry (SRecordId Record, TFunctionRef<void (SRecordId)> Visit) const;
	// The asset record a sub-entry belongs to (the record itself for an asset record).
	[[nodiscard]] SRecordId GetOwner (SRecordId Record) const noexcept;

	// A tag of the record's type table, by key name (the portable fold). A MultiValue key yields its first
	// value here; ForEachTagValue yields all.
	bool GetTag (SRecordId Record, FStringView TagName, STagValue& Out) const;
	/**
	 * The reflected field's tag (§5.7, M5; defined below): the field the member pointer names, its value converted to M.
	 * The record type is TRecord when given (`GetTag<SWeapon>(Record, &SWeapon::Price, Out)`), else the member's class
	 * (AssetQuery.h's typed_query). False when the record (or sub-entry) is not of the record type or a type derived
	 * from it, has no value for the field, or holds a value of another kind.
	 */
	template <typename TRecord = void, typename B, typename M>
		requires typed_query::CTagReadable<M> && typed_query::CRecordOf<TRecord, B>
	bool GetTag (SRecordId Record, M B::* Field, M& Out) const;
	// Whether the record's (or sub-entry's) reflected type is the type of that name or reaches it through its bases.
	[[nodiscard]] bool IsOfType (SRecordId Record, FStringView TypeName) const noexcept;
	void ForEachTagValue (SRecordId Record, FStringView TagName, TFunctionRef<void (const STagValue&)> Visit) const;
	// Every present tag, in the type's key order (MultiValue keys once per value).
	void ForEachTag (SRecordId Record, TFunctionRef<void (FStringView Key, const STagValue&)> Visit) const;
	// Labels in stored order; bRule: from Assets.yml, else authored (.meta, M4).
	void ForEachLabel (SRecordId Record, TFunctionRef<void (FStringView Label, bool bRule)> Visit) const;
	// The mount paths the record's importer reads besides its file (an asset record's).
	void ForEachCompanion (SRecordId Record, TFunctionRef<void (FStringView MountPath)> Visit) const;
	// The importer that analyzed the record, "" for none.
	[[nodiscard]] FStringView GetImporterName (SRecordId Record) const noexcept;
	// An asset record's aliases (the ids that resolve to it, RegistryDelta.h) and former paths, as stored.
	void ForEachAlias (SRecordId Record, TFunctionRef<void (const SAssetId& Alias)> Visit) const;
	void ForEachFormerPath (SRecordId Record, TFunctionRef<void (FStringView MountPath)> Visit) const;
	/**
	 * Every id the alias index redirects now, one call per entry: the records' aliases (ForEachAlias) and the id ledgers'
	 * (SRegistryDelta::IdLedgers: only while Safety.IdLedger is on), of which an id has one entry at most and none that a
	 * record's alias has. Find says what each resolves to, if anything: a ledger may lead to a row that is gone. An id that
	 * several records list comes once for each.
	 */
	void ForEachRetiredId (TFunctionRef<void (const SAssetId& Id)> Visit) const;
	/**
	 * The names a primary asset had before (SFormerNameTable): its meta's FormerNames first, then those only the id ledger
	 * keeps (while Safety.IdLedger is on), each once and none equal to its current name under the fold; bResolves: whether
	 * Alias:Name finds this record by it now (ResolvePrimaryName). Nothing for a record without a primary alias.
	 */
	void ForEachFormerName (SRecordId Record, TFunctionRef<void (FStringView Name, EFormerNameSource Source, bool bResolves)> Visit) const;
	/**
	 * The bundle members of a primary record (§10.3), in the order of its edges: the declaring field, its bundle in the
	 * spelling of the type's first declaration, and what it names, resolved as its edge is. One per distinct (bundle,
	 * target); a table's members are its rows'. Members of members are not followed.
	 */
	void ForEachBundleMember (SRecordId Record, TFunctionRef<void (const SBundleMemberView&)> Visit) const;

	// ---- Identity state (§5.3 METAS, TOMBSTONES; M4) ----
	// The last Ok meta bytes kept for a GUID, verified against Hash; SourcePath points into the view's pools.
	[[nodiscard]] std::optional<SMetaCopyView> FindMetaCopy (const SGuid& Guid) const noexcept;
	void ForEachMetaCopy (TFunctionRef<void (const SMetaCopyView&)> Visit) const;
	/**
	 * The bytes of a copy of this view (FindMetaCopy, ForEachMetaCopy), checked against its Hash. Its block is
	 * decompressed (about 50 us; a thread reading copies of one block in a row decompresses it once, and copies lie in
	 * blocks in the order they arrived, which is mostly row order and scan order). False, Out empty: they are not what
	 * the copy claims (a damaged snapshot), which a caller treats as no copy.
	 */
	bool ReadMetaCopyBytes (const SMetaCopyView& Copy, std::vector<uint8>& Out) const;
	[[nodiscard]] std::optional<STombstoneView> FindTombstone (const SGuid& Guid) const noexcept;
	void ForEachTombstone (TFunctionRef<void (const STombstoneView&)> Visit) const;
	[[nodiscard]] uint32 GetMetaCopyCount () const noexcept;
	[[nodiscard]] uint32 GetTombstoneCount () const noexcept;

	// ---- Dependencies (§5.2, §5.7) ----
	// An asset record's dependencies are every edge of its file (FromSub tells the declaring sub-entry); a
	// sub-entry's are the edges it declares. Require: every bit must be set; Exclude: none may be.
	void ForEachDependency (SRecordId Record, EDepFlags Require, EDepFlags Exclude,
		TFunctionRef<void (const SDependencyView&)> Visit) const;
	// Edges that resolve to the record (an asset record: with any TargetSub; a sub-entry: with its SubId).
	// Unordered: sort when the order matters.
	void ForEachReferencer (SRecordId Record, EDepFlags Require, EDepFlags Exclude,
		TFunctionRef<void (const SDependencyView&)> Visit) const;
	/**
	 * The traversals walk files: an asset record stands for its whole file, so a file's dependencies are all
	 * of its edges (any FromSub) and it is reached by every edge that resolves to it (any TargetSub), and
	 * reaching one record of a file reaches every record of it. Hence T is in GetClosure(R) exactly when R is
	 * in GetReferencerClosure(T), and WhyReferenced(R, T) agrees with both.
	 *
	 * GetClosure: every record reachable from Roots over resolved edges with any bit of Follow (every edge
	 * when Follow is empty) - the roots first, then each reached file's asset record and sub-entries, files
	 * in breadth-first order. GetReferencerClosure: the same over referencers (transitive referencers).
	 */
	void GetClosure (std::span<const SRecordId> Roots, EDepFlags Follow, std::vector<SRecordId>& Out) const;
	void GetReferencerClosure (std::span<const SRecordId> Roots, EDepFlags Follow, std::vector<SRecordId>& Out) const;
	// A chain with the fewest edges from From's file to To's file; false when To is not reachable. Records of
	// one file give true with an empty chain. Memory grows with the files visited, not with the view.
	bool WhyReferenced (SRecordId From, SRecordId To, std::vector<SDependencyView>& OutChain) const;

	// ---- Diagnostics ----
	// The record's problems: every source's list for its path (an asset record: also its sub-entries' paths).
	void ForEachDiagnostic (SRecordId Record, TFunctionRef<void (const SDiagnostic&)> Visit) const;
	// Every source's list for one subject (a file, folder or "file#label").
	void ForEachDiagnosticAt (FStringView Subject, TFunctionRef<void (EProblemSource, const SDiagnostic&)> Visit) const;
	// Every stored diagnostic.
	void ForEachProblem (TFunctionRef<void (FStringView Subject, EProblemSource, const SDiagnostic&)> Visit) const;

	// ---- Mounts, files, folders, rule files ----
	[[nodiscard]] std::vector<SMountInfo> GetMounts () const;
	[[nodiscard]] std::optional<SMountInfo> FindMount (FStringView Name) const;
	// Byte-exact (what a scan's Unchanged test compares against: ClassifyKnown, ScanTypes.h).
	[[nodiscard]] std::optional<uint32> FindFileExact (FStringView MountPath) const noexcept;
	// The file the OS means: exact, else the single row equal under the mount's file-system rule.
	[[nodiscard]] std::optional<uint32> FindFile (FStringView MountPath) const noexcept;
	/**
	 * The pairing a scan makes (MountScanner's PairMetas, ConvertBatch), under the portable fold on every mount, so that the
	 * lifecycle and validate see the pair the record was made from even on a case-sensitive mount ("Rock.png.META" beside
	 * "Rock.png"). FindMetaOfSource: the Meta row of the source at SourceMountPath, its meta path byte-exact, else the
	 * first row in byte order equal to it under the fold whose own source spelling names no other file. FindSourceOfMeta:
	 * the file row (any class but Meta) a Meta row's source path names, byte-exact, else the first equal under the fold.
	 */
	[[nodiscard]] std::optional<uint32> FindMetaOfSource (FStringView SourceMountPath) const;
	[[nodiscard]] std::optional<uint32> FindSourceOfMeta (FStringView MetaMountPath) const;
	bool GetFile (uint32 FileRow, SFileData& Out) const noexcept;
	[[nodiscard]] std::optional<uint32> FindFolder (FStringView MountPath) const noexcept;
	bool GetFolder (uint32 FolderRow, SFolderData& Out) const noexcept;
	// FolderMountPath empty: the mount's Config/Assets.yml.
	[[nodiscard]] std::optional<uint32> FindRuleFile (FStringView MountName, FStringView FolderMountPath) const noexcept;
	bool GetRuleFile (uint32 RuleFileRow, SRuleFileData& Out) const noexcept;
	void ForEachFile (TFunctionRef<void (uint32 FileRow)> Visit) const;
	// The files at or below a folder (by its pre-order interval).
	void ForEachFileUnder (uint32 FolderRow, TFunctionRef<void (uint32 FileRow)> Visit) const;
	void ForEachFolder (TFunctionRef<void (uint32 FolderRow)> Visit) const;
	void ForEachRuleFile (TFunctionRef<void (uint32 RuleFileRow)> Visit) const;
	void ForEachRecord (TFunctionRef<void (SRecordId)> Visit) const;   // asset records, by row

	// FILES rows that are no meta: a `.meta` has a row of class Meta (M4) that no count, `files` field or dump line shows.
	[[nodiscard]] uint32 GetFileCount () const noexcept;
	// FILES rows of class Meta.
	[[nodiscard]] uint32 GetMetaFileCount () const noexcept;
	[[nodiscard]] uint32 GetFolderCount () const noexcept;
	[[nodiscard]] uint32 GetRecordCount () const noexcept;
	[[nodiscard]] uint32 GetSubEntryCount () const noexcept;

	// ---- Text dump (§5.3) ----
	/**
	 * One section per mount (by MountId): folders, rule files and files sorted by mount path under the
	 * portable fold, then bytes. Per file: class, size and - when it has a record - importer, type, flags,
	 * cook rule, chunk, a table's row type, labels, AnalyzeStamp and import status, then its sub-entries (by label), tags (by
	 * key name; doubles in shortest round-trip form), edges (by target path, TargetSub, flags, field path; "redirected"
	 * when resolved through an alias, a former path, name or row key; a bundle member's bundle names), aliases, former paths
	 * and former names (only a record that has any, M4) and companions; then the mount's diagnostics by (code, subject,
	 * message). Meta copies and tombstones never. Never mtime, identity, hashes, revisions, record ids, page layout, the
	 * volume's case rule or absolute paths: equal content dumps identically, fresh or warm, on any machine. A
	 * diagnostic's message is printed only for coded diagnostics (code 0 messages may hold absolute paths). Paths and
	 * subjects are shown with ToDisplayText (a WTF-8 surrogate as U+FFFD), so the dump is UTF-8 text; the stored
	 * spellings stay as they are.
	 *
	 * Mounts: the mounts to dump (every mount when empty, then also the problems of no mount, "unmounted"); the
	 * golden dumps of the engine and of a template each take their own mounts, so an engine edit never touches a
	 * template's golden file.
	 */
	void DumpText (FString& Out, EDumpFlags Flags = EDumpFlags::None, std::span<const MountId> Mounts = {}) const;
	/**
	 * The same content as JSON lines (Text/JsonWriter.h), in DumpText's order: one object per mount, rule file,
	 * folder, file, record (its labels, tags, sub-entries, edges and companions as arrays), a record's redirects (only
	 * when it has any) and problem, each with a "kind" field ("mount", "rules", "folder", "file", "record",
	 * "redirects", "problem"). A "rules" line names its file by
	 * "folder" and "level" as Rules.cache does (the mount root and "Mount" for a mount's Config/Assets.yml), never by
	 * a file name: the view knows no disk layout. Paths are the stored spellings (the
	 * JSON writer escapes an unpaired surrogate). Emit gets each line without a line break.
	 */
	void DumpJson (TFunctionRef<void (FStringView Line)> Emit, EDumpFlags Flags = EDumpFlags::None, std::span<const MountId> Mounts = {}) const;

	// ---- Queries (§5.6-§5.8; the query engine, QueryEngine.h, says what they mean) ----
	/**
	 * Compiles Query against this view. False on the first term that does not resolve, with OutError filled (one
	 * positioned diagnostic, §5.7's SQueryDiagnostics reduced to its first error; Out left empty); true otherwise,
	 * with Out ready for Run on this view and its notes in Out.Notes.
	 */
	bool Compile (const SAssetQuery& Query, SCompiledQuery& Out, SDiagnostic* OutError = nullptr) const;
	/**
	 * Runs a compiled query: Out receives the records of the page [Offset, Offset + Limit) in result order (the whole
	 * result without a Limit). Returns how many records matched before Offset and Limit. A query compiled against
	 * another revision or store (or not compiled) returns 0 with an empty Out and OutStats->bWrongView set.
	 */
	uint32 Run (const SCompiledQuery& Query, std::vector<SRecordId>& Out, SQueryStats* OutStats = nullptr) const;
	/**
	 * Parse (§5.8), compile and run in one call - the search box, `FRT.bat assets query`. nullopt on a parse or
	 * compile error (OutError positioned in Text); else the match count as Run returns it. OutNotes receives the
	 * compile notes ("is:unsaved matches nothing until its milestone"); it is cleared first.
	 */
	std::optional<uint32> RunText (FStringView Text, std::vector<SRecordId>& Out, SDiagnostic* OutError = nullptr,
		SQueryStats* OutStats = nullptr, std::vector<SDiagnostic>* OutNotes = nullptr) const;

	// ---- Images and memory ----
	// Every table of the given mounts (all mounts when empty), for snapshots (RegistryTables.h).
	[[nodiscard]] SRegistryImage ExportImage (std::span<const MountId> Mounts) const;
	[[nodiscard]] SRegistryMemoryStats GetMemoryStats () const;

private:
	friend class CRegistryStore;
	struct SDumpBuilder;   // RegistryDump.cpp
	friend FRT_CORE_API const SRegistryTables& GetTables (const CRegistryView& View) noexcept;

	[[nodiscard]] SRecordId MakeRecordId (uint32 Value) const noexcept { return SRecordId { Value, static_cast<uint32>(Tables.Revision) }; }
	[[nodiscard]] std::optional<SRecordId> FindCanonical (const SAssetId& Id) const;
	[[nodiscard]] std::optional<SRecordId> FindInRecord (uint32 Row, std::optional<FStringView> Label, bool& bOutFormerKey) const;
	[[nodiscard]] SDependencyView MakeDependencyView (uint32 Source, uint32 EdgeRef) const;
	void ReadTarget (const STargetRow& Target, SDependencyView& Out) const;
	[[nodiscard]] std::vector<uint32> GetRootRows (std::span<const SRecordId> Roots) const;
	void ListFiles (std::span<const SRecordId> Roots, std::span<const uint32> Rows, std::vector<SRecordId>& Out) const;

	SRegistryTables Tables;
};
template <typename TRecord, typename B, typename M>
	requires typed_query::CTagReadable<M> && typed_query::CRecordOf<TRecord, B>
bool CRegistryView::GetTag (SRecordId Record, M B::* Field, M& Out) const
{
	using TType = typed_query::TRecordOf<TRecord, B>;
	if (!IsOfType(Record, reflect::TTypeTraits<TType>::Name))
	{
		return false;   // another type's key of the same name is not this field
	}
	const FString key = typed_query::GetFieldKey(static_cast<M TType::*>(Field));
	STagValue value;
	if (!GetTag(Record, key.View(), value))
	{
		return false;
	}
	if constexpr (std::same_as<M, bool>)
	{
		if (value.Type != ETagType::Bool)
		{
			return false;
		}
		Out = value.AsBool();
	}
	else if constexpr (typed_query::CTagNumber<M>)
	{
		if (value.Type == ETagType::Int64)
		{
			Out = static_cast<M>(value.AsInt64());
		}
		else if (value.Type == ETagType::Double)
		{
			Out = static_cast<M>(value.AsDouble());
		}
		else
		{
			return false;
		}
	}
	else if constexpr (std::is_enum_v<M>)
	{
		if (value.Type != ETagType::Enum)
		{
			return false;
		}
		Out = static_cast<M>(static_cast<std::underlying_type_t<M>>(value.Bits));
	}
	else if constexpr (std::same_as<M, FString>)
	{
		if (value.Type != ETagType::Name && value.Type != ETagType::String)
		{
			return false;
		}
		Out = value.Text;
	}
	else
	{
		if (value.Type != ETagType::AssetRef)
		{
			return false;
		}
		Out.Id = SAssetId64 { value.Bits };
	}
	return true;
}
}
