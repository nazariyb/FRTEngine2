#pragma once

#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"


/**
 * The delta contract (design §5.4, §5.9): what every registry worker produces - a scan batch converted to
 * rows, a rules re-evaluation, an Analyze result - and the only way anything changes the registry store.
 * Workers build deltas with std containers and FString only (never the engine's memory pool); the owner
 * thread commits them in Sequence order.
 *
 * Semantics (CRegistryStore implements and tests them):
 *	- Removes apply first (FolderRemoves, FileRemoves, RecordRemoves, RuleFileRemoves, ProblemClears,
 *	  TombstoneRemoves), then upserts (Mounts, FolderUpserts, FileUpserts, RuleFileUpserts, RecordUpserts),
 *	  then MetaCopyRemoves and Tombstones, then Problems and MetaCopies. A delta is atomic: one revision, one change-ring entry per record touched;
 *	  readers see all of it or none of it. Every SRecordId, NameId and string offset is assigned at commit:
 *	  no delta carries one, so a worker never needs to know the store's state.
 *	- MountIds are not the store's to choose: every SMountUpsert carries the id CMountTable assigned (the
 *	  single source of truth, design MountId rule), and the store adopts it as given. Upserting a known name
 *	  with a different id, or a known id with a different name, is a contract violation: a debug assert, a
 *	  code-0 Registry problem on the mount root, and that mount upsert is ignored. So every MountId F3 hands
 *	  to the store, a snapshot writer or an export (WriteSnapshot, ExportImage, DumpText) is a CMountTable id.
 *	- Problems are lists per (Subject, Source). A producer that rescans or re-evaluates a subtree clears
 *	  its source there first (ProblemClears: every list of that source whose Subject is the MountPath or
 *	  lies below it), then sets what it found (Problems), so a problem that is no longer reported does not
 *	  survive. Which source a diagnostic goes under:
 *	    Scan     - the scan batch's PATH001-003, unlistable folders, skipped links (Subject: the file or
 *	               folder);
 *	    Rules    - RULE001 (always, also when the scan's oracle raised it) and the rules engine's other
 *	               diagnostics, Subject = the folder of the rule file. A mount root holds two rule files
 *	               (the mount's Config/Assets.yml and the content root's Assets.yml) under one Subject: the
 *	               producer sends both files' diagnostics in that one list (File tells them apart); every
 *	               CRulesEngine entry point that reports for a mount root returns both (Rules.h, LoadMountRules);
 *	    Unclaimed - RULE002 (ReportUnclaimedFiles), Subject = the folder. Its own source because it is computed
 *	               at another time than RULE001 (after Analyze and commit, once companions are known): the
 *	               producer clears and sets it only when it recomputes a folder's unclaimed files, so neither
 *	               list erases the other;
 *	    Analyze  - an importer's diagnostics for its file (Subject: the file, or file#label);
 *	    Registry - what the store itself finds at commit (REF006, PATH001 on edges, contract violations). Their
 *	               severities are fixed: a rule file's Validation: overrides do not reach them in M3;
 *	    Lifecycle - the meta lifecycle's META* and VCS00x (Assets/Meta/LifecycleTypes.h, M4), cleared and set per
 *	               subject. A rule file's Validation: can override them.
 *	- An edge with an invalid Target resolves at commit by TargetPath, through the record path index under
 *	  the portable fold (§5.2). No match: the edge is kept with EDepFlags::Unresolved against an unresolved
 *	  slot keyed by the folded path (or by the GUID for a Target id nothing has), and is rebound - reverse
 *	  edges included - in the commit that registers a matching record. So the final graph never depends on
 *	  Analyze or commit order. A hit whose spelling differs from the on-disk one keeps the edge and adds
 *	  REF006 (info, the on-disk spelling in the message). A folded key that matches two records (PATH001)
 *	  stays Unresolved and adds PATH001.
 *	- A FILES row named in any committed record's Companions has class Companion (and no record of its
 *	  own); it returns to Unclaimed when no record names it any more. Order-independent, like unresolved
 *	  edges.
 *	- A FILES row of class Meta is a `.meta` (§3.2, M4): it has no record, is never a companion and never
 *	  Unclaimed, and the view's file count leaves it out. A source row's SFileUpsert::Meta of nullopt keeps the
 *	  stored state and hash, so a stat-only refresh never turns a Paired source back into PendingMeta.
 *	- There is no move operation: a watcher Moved becomes removes plus a subtree rescan. Identity follows the meta
 *	  (M4): the rescan's record carries the meta's GUID, so a remove and an add of one GUID is a move to listeners
 *	  (SAssetChangeSet::Moved). Two records with one GUID (a copy, before the lifecycle resolves it) are kept; lookups
 *	  by id answer the one whose file comes first in CompareFileOrder (the smallest folded path), never an assert.
 *	- Identity state (§5.3, M4) is keyed by GUID and travels in the same deltas: TombstoneRemoves apply with the
 *	  removes, MetaCopyRemoves and Tombstones after RecordUpserts and MetaCopies last. METAS keeps one copy per GUID (a
 *	  later copy replaces it), TOMBSTONES one tombstone per GUID (the latest), and a record upsert of a GUID drops that
 *	  GUID's tombstone, so a removal and an add of one GUID in one delta (a move) leaves none. A Tombstone or a
 *	  MetaCopyRemove of a GUID that a live record holds once the delta's records are in is ignored (another copy of
 *	  the asset, a pass on another mount that committed first, a journal part replayed out of order): no live GUID
 *	  has a tombstone and its copy stays, whatever order commits arrive in, as the bulk adoption builds it. The store
 *	  itself never writes either: the producer that removes a file or changes a record's GUID sends them, with its
 *	  time, without asking whether another record still holds the GUID.
 *	- A record's Aliases resolve to it (the alias index, §5.2): {B, 0} makes every {B, s} resolve to {this record, s}
 *	  (a consolidated GUID, the meta's Aliases), {own GUID, s} the one sub-entry whose label's MakeLabelSubId is s and
 *	  whose SubId is another (a sub-asset renamed in the DCC keeps the old label's id, SubAssets.Renamed; a pinned row
 *	  resolves by its current key's id to its pin; a CSV row renamed through SubAssets.Renamed keeps its old key's id).
 *	  Its FormerPaths
 *	  (mount paths, the meta's) resolve path edges and FindByPath when no record has the path under the portable
 *	  fold. An edge resolved through either keeps its target and adds REF006 (info) to its record's Registry list.
 *	- Types (M5): a record's Type is a reflected TypeId (a registered struct type; anything else is frt.Unknown with a
 *	  contract violation) and its AssetType an EAssetTypeIndex (Invalid: GetDefaultAssetType of the reflected type). A
 *	  type's table is made with its first record; tag keys match the table's keys by name under the portable fold. An
 *	  upsert or sub-entry with Pending set keeps its tags, by key name, in the store's pending table (SPendingTypeTags)
 *	  instead, the entry frt.Unknown with Schemaless | StaleTags; a later upsert of the same record replaces them.
 *	- An edge with TargetName is a name target (ETargetKind::Name), one per distinct text. It resolves by the primary
 *	  directory (ResolvePrimaryName): a live name, else the one record that had the name before (FormerNames, else the id
 *	  ledger), which adds REF006 like an alias.
 *	- FormerNames are the meta's: names the record's primary id had. One equal to the current name under the portable fold
 *	  claims nothing; one that another record's meta claims too, or that a live record has, resolves to nothing or to the
 *	  live record, and its claimants get NAME003.
 *	- Bundles name edges of the record by index (SetBundleDecls). They are kept apart from the edges (SBundleRow), are
 *	  dropped and written again with the record, and are read for primary records only.
 *	- RowType is a table's (AssetType frt.DataTable), stored whether it has rows or not; one a producer leaves out is the
 *	  first row's type.
 *	- ComputedTags (M5 decision 11) apply after RecordUpserts: each writes the computed columns of a record that waits
 *	  for its main-thread step (TagsPending, not StaleTags, of the type it names) and of its rows in place, and clears
 *	  TagsPending on the record and every sub-entry; nothing else of the record changes (no re-upsert of its rows, edges
 *	  or labels). One whose record no longer waits (removed, analyzed again, another type) changes nothing.
 *	- No user callback runs inside Commit.
 *
 * Paths are mount paths (RegistryTypes.h) in on-disk spelling. Mount names are "Engine", "Project",
 * "Plugin.<Name>".
 */
namespace frt::assets
{
// "Engine", "Project", "Plugin.X"; idempotent; Id from CMountTable.
struct SMountUpsert
{
	FString Name;
	bool bCaseSensitive = false;
	MountId Id = InvalidMountId;
};


// A missing parent is created.
struct SFolderUpsert
{
	FString MountPath;
};


/**
 * A FILES row's meta columns (§5.2): State, and Hash = Xxh3_64 of the meta's raw bytes (MetaFile.h HashMetaBytes; 0 for
 * none). A source row holds its meta's (Paired, PendingMeta, Broken from a scan; the lifecycle's other states), a Meta
 * row (EFileClass::Meta) its own pairing (Paired, Orphan or Broken).
 */
struct SFileMetaState
{
	EMetaState State = EMetaState::PendingMeta;
	uint64 Hash = 0;
	bool operator== (const SFileMetaState&) const = default;
};


struct SFileUpsert
{
	FString MountPath;
	uint64 Size = 0;
	int64 MTime = 0;
	platform::SFileIdentity Identity;
	std::optional<hash::SContentHash> ContentHash;   // nullopt: keep the stored hash (identity-only refresh); zero: changed, not hashed
	EFileClass Class = EFileClass::Unclaimed;
	std::optional<SFileMetaState> Meta;   // nullopt: keep the stored values (as ContentHash's nullopt); a new row starts PendingMeta
};


// Empty folder = the mount's Config/Assets.yml.
struct SRuleFileUpsert
{
	FString MountName;
	FString FolderMountPath;
	uint64 RulesHash = 0;
};


// A key of the record type's table; MultiValue keys repeat.
struct STagDecl
{
	FString Key;
	STagValue Value;
};


// A tag key of a type table as a snapshot stores it: name, type, flags (TYPETABLES, SPendingType::Keys).
struct SImageTagKey
{
	FString Name;
	ETagType Type = ETagType::None;
	ETagFlags Flags = ETagFlags::None;
	bool operator== (const SImageTagKey&) const = default;
};


/**
 * A reflected type name this process does not know, with the TagSchemaHash its tags were gathered under (M5, §5.3): only
 * a snapshot's or a journal's decode sets it, for a record or sub-entry gathered by a process with another module. The
 * store keeps such an entry frt.Unknown with Schemaless | StaleTags (added by the store: the entry's Flags are as stored)
 * and its Tags as given, by key name, until CRegistryStore::RefreshTypeTables finds the name registered with the same
 * TagSchemaHash and binds them (no re-gather). Keys: the type table's keys in column order when the source carried them
 * (a snapshot's TYPETABLES; a journal does not), written back verbatim by ExportImage so that a process with the type
 * reads the table it would have written; null when unknown. Two are the same pending type by name and hash.
 */
struct SPendingType
{
	FString Name;
	uint64 TagSchemaHash = 0u;
	std::shared_ptr<const std::vector<SImageTagKey>> Keys;

	bool operator== (const SPendingType& Other) const noexcept
	{
		return Name == Other.Name && TagSchemaHash == Other.TagSchemaHash;
	}
};


struct SSubEntryDecl
{
	FString Label;
	uint64 SubId = 0;
	reflect::TypeId Type = reflect::InvalidTypeId;   // reflected (a row's row type); Invalid: frt.Unknown
	ERecordFlags Flags {};
	std::vector<STagDecl> Tags;
	SPendingType Pending;   // empty Name: none
};


[[nodiscard]] FRT_CORE_API uint64 MakeRowId (FStringView Key) noexcept;   // RegistryTables.h: MakeSubId("row:" + Key)

// The id a sub-entry's label gives it when nothing pins or renames it (§4.3): a table row's (its label is its key, which
// holds no ':', §3.6) MakeRowId(key), an imported sub-asset's ("kind:name") MakeSubId(label).
[[nodiscard]] inline uint64 MakeLabelSubId (FStringView Label) noexcept
{
	return Label.Contains(':') ? MakeSubId(Label) : MakeRowId(Label);
}

// The aliases a record's sub-entries imply (§5.2 alias index): {Guid, MakeLabelSubId(label)} of each sub-entry whose
// SubId is another id - an imported sub-asset that keeps another label's id (SubAssets.Renamed), a pinned row (its `$id`
// pin: the id of its current key resolves to the pin, M5) and a CSV row renamed through SubAssets.Renamed (its old key's
// id). Every producer of a record (an Analyze, a re-evaluation from the view) appends them before the meta's own Aliases.
inline void AppendRenamedSubAliases (const SGuid& Guid, std::span<const SSubEntryDecl> Subs, std::vector<SAssetId>& Out)
{
	for (const SSubEntryDecl& sub : Subs)
	{
		const uint64 labelId = MakeLabelSubId(sub.Label);
		if (sub.SubId != 0u && sub.SubId != labelId)
		{
			Out.push_back(SAssetId { Guid, labelId });
		}
	}
}


struct SEdgeDecl
{
	uint64 FromSub = 0;   // 0 = the record; else one of its SubIds
	SAssetId Target;      // valid: by id (canonical, then alias index); invalid: by TargetPath
	FString TargetPath;   // mount path, relative URIs already resolved against the source's folder, '..' collapsed; "#label" allowed
	EDepFlags Flags {};
	FString FieldPath;
	reflect::TypeId ExpectedType = reflect::InvalidTypeId;   // M5: the reflected type the field's reference names (REF003)
	// M5: a name target (ETargetKind::Name) instead of Target and TargetPath: a primary id "Alias:Name" or a row
	// "DataTable:T#Row" as the source wrote it. Stored and persisted unresolved; name resolution is I5's.
	FString TargetName;
};


/**
 * The result of the main-thread step of computed tags for a record Analyze committed TagsPending (M5 decision 11): the
 * computed tags of the record (a data asset) or of its rows (a table), written in place. Every computed key of the
 * record's type, and of the row type for each row named, is written from Tags (a key Tags does not name becomes absent);
 * a tag naming a key that is not computed is a contract violation, dropped. Rows name their sub-entry by SubId, in the
 * record's row order as a rule (matched in order first, else by id); a SubId the record lacks is skipped. A record that
 * waits no more is left as it is: the step's result was for a record state that is gone.
 *
 * bReplayed: decoded from a journal (Journal.cpp sets it, never a producer). TagsPending is journaled StaleTags (it is
 * never persisted), so a replayed record waits StaleTags instead; the replay clears that, provided the types the item
 * names still have the TagSchemaHash it was journaled under (otherwise the decoder drops the item and the record stays
 * StaleTags, to be analyzed again).
 */
struct SComputedTagRow
{
	uint64 SubId = 0u;
	std::vector<STagDecl> Tags;
};


struct SComputedTagsSet
{
	FString FileMountPath;
	reflect::TypeId Type = reflect::InvalidTypeId;      // the record's reflected type the step ran for
	reflect::TypeId RowType = reflect::InvalidTypeId;   // a table's row type (Invalid: the record's own tags)
	std::vector<STagDecl> Tags;                         // the record's computed tags (RowType Invalid)
	std::vector<SComputedTagRow> Rows;                  // each row's (RowType valid)
	bool bReplayed = false;
};


// A bundle member of a record (§10.3): the target of the record's edge Edge (an index into SRecordUpsert::Edges)
// is in bundle Bundle, declared by the field at FieldPath.
struct SBundleDecl
{
	FString Bundle;   // the spelling of the type's first declaration (GetDeclaredBundles)
	FString FieldPath;
	uint32 Edge = 0u;
};


// Whether a bundle holds an edge with these flags: declared in one, and followed by the cook. Only such an edge gives a
// member (SetBundleDecls); a member that names another one is damage or a producer's mistake, wherever it is read.
[[nodiscard]] constexpr bool IsBundleEdge (EDepFlags Flags) noexcept
{
	return HasAnyFlags(Flags, EDepFlags::Bundle) && !HasAnyFlags(Flags, EDepFlags::EditorOnly);
}


struct SRecordUpsert   // replaces the whole record of FileMountPath: tags, labels, sub-entries, edges, companions
{
	FString FileMountPath;
	SGuid Guid;   // the meta's; MakeProvisionalGuid(FileMountPath) only for a file with none yet
	// The reflected type (ASSETS.Type: which type table holds the tags; Invalid: frt.Unknown) and the asset type
	// (ASSETS.AssetType; Invalid: GetDefaultAssetType(Type), the same-named asset type for every Core type).
	reflect::TypeId Type = reflect::InvalidTypeId;
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
	FString Importer;   // the store interns importer names into its own u16 table
	ERecordFlags Flags {};
	ECookRule CookRule = ECookRule::Auto;
	uint16 Chunk = 0;
	std::vector<FString> RuleLabels;
	std::vector<FString> AuthoredLabels;   // the meta's Labels (LABELS without the rule flag), beside RuleLabels
	FString PrimaryName;                   // empty unless ERecordFlags::Primary
	EImportStatus ImportStatus = EImportStatus::NotAnalyzed;
	uint64 AnalyzeStamp = 0;
	std::vector<STagDecl> Tags;
	std::vector<SSubEntryDecl> SubEntries;
	std::vector<SEdgeDecl> Edges;
	std::vector<FString> Companions;                    // mount paths this record's importer reads besides the file (glTF .bin)
	std::vector<SAssetId> Aliases;                      // ids that resolve to this record: {B,0} consolidated, {own GUID,XXH3(new label)} renamed sub-asset
	std::vector<FString> FormerPaths;                   // the meta's: mount paths path lookups and path edges still resolve through
	SPendingType Pending;                               // M5: the record's reflected type name this process lacks (see SPendingType)
	reflect::TypeId RowType = reflect::InvalidTypeId;   // a table's row type; Invalid for any other record
	FString PendingRowType;                             // a decode's: the name of a row type this process lacks (RowType Invalid)
	std::vector<FString> FormerNames;                   // the meta's: names Alias:Name lookups still find the record by
	std::vector<SBundleDecl> Bundles;                   // SetBundleDecls
};


/**
 * METAS (§5.3): the raw bytes of a meta's last Ok parse, verified by Hash (MetaFile.h HashMetaBytes, the source row's
 * MetaHash) and restored byte for byte by the lifecycle. SourcePath is the source's mount path, which decides the
 * snapshot file and journal the copy goes to.
 */
struct SMetaCopy
{
	SGuid Guid;
	uint64 Hash = 0u;
	std::vector<uint8> Bytes;
	FString SourcePath;
};


/**
 * TOMBSTONES (§4.6, §5.3): what is left of a removed asset with a meta-given identity, for the lifecycle's grace period,
 * its orphan pairing and dangling-reference reports. RemovedFileTime: 100 ns ticks since 1601 (SFileStat's unit), the
 * producer's clock. Pruned at snapshot write after 30 days.
 */
struct STombstone
{
	SGuid Guid;
	FString LastPath;
	hash::SContentHash Hash;
	platform::SFileIdentity Identity;
	int64 RemovedFileTime = 0;
};


// Values are stored: append only.
enum class EProblemSource : uint8
{
	Scan,
	Rules,
	Analyze,
	Registry,
	Unclaimed,
	Lifecycle,
	Build   // the build service's, for as long as a step fails: listed beside the registry's, never in it and never stored
};


// Replaces that pair's list; empty clears.
struct SProblemsSet
{
	FString Subject;
	EProblemSource Source = EProblemSource::Scan;
	std::vector<SDiagnostic> Diagnostics;
};


// Clears every list of Source whose Subject equals MountPath or continues it with '/' or '#' (byte-exact).
struct SProblemsClear
{
	FString MountPath;
	EProblemSource Source = EProblemSource::Scan;
};


/**
 * The redirects of one owner root's id ledger (Meta/IdLedger.h, §4.6, decision 16; M5): Retired resolves to Canonical
 * through the alias index when Retired is no live id and no record's own redirect (a meta's or a table's) has it: a live
 * redirect wins. Of several entries with one Retired the last (by Canonical) whose record, sub-asset or row is there
 * counts, whatever the order of the commits; with none such, an alias of Retired's whole GUID gives the sub-entry of the
 * same id, and only without one does the id lead to what is gone. A vanished row id the ledger holds as a Canonical is REF002
 * even with no referrer; Names are its former primary names (SIdLedgerName). Root names the root by its main mount
 * ("Engine", "Project"). A set replaces that root's
 * previous one, and an empty one drops it (no ledger, or Safety.IdLedger off). Applied after the record upserts; never
 * journaled (CAssetRegistry reads the file again at every start).
 */
struct SIdLedgerAlias
{
	SAssetId Retired;
	SAssetId Canonical;
	bool operator== (const SIdLedgerAlias&) const = default;
};


// A former primary name the ledger keeps ("Alias:Name", its asset): a claim like one of the asset's own FormerNames, once
// the meta lists it no more; of an asset that was made into another one, a claim of that one. It counts only while the asset
// has that alias.
struct SIdLedgerName
{
	FString Alias;
	FString Name;
	SGuid Asset;
	bool operator== (const SIdLedgerName&) const = default;
};


struct SIdLedgerSet
{
	FString Root;
	std::vector<SIdLedgerAlias> Aliases;
	std::vector<SIdLedgerName> Names;
};


// SRegistryDelta::ValidatedAtRevision of a delta read back from a journal whose validators looked things up before some
// earlier commit of the process that journaled it. A replay gives such a delta its view (ValidatedIn, AdoptSnapshots), but for
// one older than the snapshot under the journal, or of a process that had other mounts: the store then counts every target of the
// records the delta brings as changed since, those of records that passed too.
inline constexpr uint64 ValidatedBeforeAnEarlierCommit = ~uint64(0);

class CRegistryView;


struct SRegistryDelta
{
	uint64 Sequence = 0;
	std::vector<SMountUpsert> Mounts;
	std::vector<FString> FolderRemoves;   // subtree: folders, files, records, rule files, problems at or below
	std::vector<FString> FileRemoves;     // removes the file's record too
	std::vector<FString> RecordRemoves;
	std::vector<SRuleFileUpsert> RuleFileRemoves;
	std::vector<SProblemsClear> ProblemClears;   // after the other removes, before every upsert
	std::vector<SFolderUpsert> FolderUpserts;
	std::vector<SFileUpsert> FileUpserts;
	std::vector<SRuleFileUpsert> RuleFileUpserts;
	std::vector<SRecordUpsert> RecordUpserts;
	std::vector<SProblemsSet> Problems;
	std::vector<SMetaCopy> MetaCopies;   // replace that GUID's copy
	std::vector<SGuid> MetaCopyRemoves;
	std::vector<STombstone> Tombstones;   // replace that GUID's tombstone
	std::vector<SGuid> TombstoneRemoves;
	std::vector<SIdLedgerSet> IdLedgers;          // M5: replace that root's ledger redirects (after the record upserts)
	std::vector<SComputedTagsSet> ComputedTags;   // M5: the main-thread step's results (after the record upserts)
	/**
	 * M5: the revision of the view the delta's validators looked things up in (an Analyze job's, or a main-thread step's
	 * as it began); 0: none, or unknown. A record the delta brings with a DATA007 is validated again when a record its
	 * references resolve to was added or changed after that revision (the store marks it StaleTags; see
	 * SRegistryCommitStats::RevalidateFiles). Journaled (format 6), and ReadJournal turns it into
	 * ValidatedBeforeAnEarlierCommit when another commit of its process came between that view and the delta's own
	 * revision, else 0: a replaying store's revisions are not the journal's.
	 */
	uint64 ValidatedAtRevision = 0;
	/**
	 * That view itself, where the producer has it (CAssetRegistry's jobs and steps do, and a replay makes it again): a record
	 * the delta brings is validated again when one of its references leads to something else now than in this view, whether its
	 * validators failed or passed. Null: the view before this commit, unless ValidatedAtRevision is older. In memory only,
	 * never journaled.
	 */
	std::shared_ptr<const CRegistryView> ValidatedIn;
	/**
	 * The unsaved state of open documents (ERecordFlags::Unsaved), not what any file holds: the commit appends nothing to the
	 * registry's journal, leaves the snapshot and LastCommitTimestamp as they are and rescans no referrer. In memory only, never
	 * journaled.
	 */
	bool bOverlay = false;

	// Nothing to apply (Sequence aside).
	[[nodiscard]] bool IsEmpty () const noexcept
	{
		return Mounts.empty() && FolderRemoves.empty() && FileRemoves.empty() && RecordRemoves.empty()
			&& RuleFileRemoves.empty() && ProblemClears.empty() && FolderUpserts.empty() && FileUpserts.empty()
			&& RuleFileUpserts.empty() && RecordUpserts.empty() && Problems.empty() && MetaCopies.empty()
			&& MetaCopyRemoves.empty() && Tombstones.empty() && TombstoneRemoves.empty() && IdLedgers.empty()
			&& ComputedTags.empty();
	}
};
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::EProblemSource,
	FRT_ENUM_ENTRY(frt::assets::EProblemSource, Scan),
	FRT_ENUM_ENTRY(frt::assets::EProblemSource, Rules),
	FRT_ENUM_ENTRY(frt::assets::EProblemSource, Analyze),
	FRT_ENUM_ENTRY(frt::assets::EProblemSource, Registry),
	FRT_ENUM_ENTRY(frt::assets::EProblemSource, Unclaimed),
	FRT_ENUM_ENTRY(frt::assets::EProblemSource, Lifecycle),
	FRT_ENUM_ENTRY(frt::assets::EProblemSource, Build));
