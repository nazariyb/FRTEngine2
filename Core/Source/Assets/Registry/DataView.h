#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Functional/UniqueFunction.h"
#include "Hash/StableHash.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeDesc.h"


namespace frt::jobs
{
class CWorkerPool;
}


/**
 * The Data Browser's view model (design §12.2, M5 piece L5): the registry as a spreadsheet, with no asset loaded. The
 * editor's panel (Editor/Source/DataBrowserPanel) only draws what this holds; everything it shows - rows, columns,
 * cells, the counts - is decided here, so the tests read it without a window.
 *
 * Rows are the records a §5.8 query matches (`type:WeaponData`, `table:Ammo`, `rows type:AmmoRow Damage>10`): data assets
 * of a type, the rows of one table, the rows of every table of a row type, or anything else the syntax says.
 *
 * Columns, in order:
 *  - the system columns $Name, $Path, $Problems and $Referencers (QueryEngine.h);
 *  - the tag keys of the rows' types (CollectColumnKeys: CTypeTable::Keys that are not Hidden, every searchable field of a
 *    data or row type by default, computed tags included); while no row matches, the keys of the types the query names;
 *  - on request (ShowColumn), the optional columns: the rows' Hidden tag keys, read from the registry like any tag, and
 *    their types' fields that have no tag at all (NotSearchable, or a struct no tag reaches): the slow columns. Those are
 *    read from the tree Analyze put in the DDC (Pipeline/TreeCache.h) - a document's parsed tree under its content hash,
 *    else a parse of the file on a worker; a CSV table's mapped tree under MakeCsvTreeKey (CsvTableImporter.h), with no
 *    parse on a miss (only the importer maps a CSV, with the table's settings: the view asks for the table to be
 *    analyzed again, SetAnalyzeAgain, and says "?" when it cannot) - held in a bounded CTreeLru
 *    (64 MB), and shown with "slow column: N files read" instead of a silent stall. A slow cell is the field's
 *    effective value (§6.5: the C++ default < a table's `Defaults:` < the row or document, after the type's upgraders),
 *    as a one-line preview; "..." while its file is being read.
 *
 * A record whose computed tags are not in yet (ERecordFlags::TagsPending, decision 11) shows "pending" in its computed
 * columns, never a stale value.
 *
 * Per-column filters add a predicate to the parsed query (ParseColumnFilter: ">=10" on Damage is Damage>=10), keyed by
 * the column itself rather than spliced into the text, so a column spelled like a reserved query word (Type, Order,
 * Label) filters like any other. A sort is the query's order key: the query engine partial-sorts exactly the window of
 * rows fetched so far (OrderBy with a Limit). The window follows what the panel shows: it grows (at least doubling) as
 * the panel scrolls past it (RequireRows, every frame), and a run the registry's revision forces fetches only up to the
 * rows last shown. A result of 500k rows therefore costs a partial sort of the first page, and drawing it only the
 * visible rows: the panel virtualizes them.
 *
 * Re-resolution (§6.7, "inspectors drop cached field layouts"): Update runs the query again when its text, a filter, the
 * sort or the window changed, and whenever the view's revision moved (the panel polls the registry's revision, §5.9).
 * When the worker pool's epoch moved - a module barrier ran, so types may have been rebound or released - it also drops
 * every column layout, default tree, slow cell and read still in flight, and resolves them again from the registry.
 *
 * The Content Browser and the pickers show their results with this too: with fixed columns (SetFixedColumns), all of them
 * system columns, of no type. A list that is sorted by name is then in the order that a person expects
 * (Browsing/NameOrder.h), as long as the whole result has at most kMaxPeopleSorted rows; one that has more is in the query
 * engine's order from its first row to its last, since a page could not be put in order alone.
 *
 * Commits: an editor gives Update the time, and a run that only a commit asks for then waits until a quarter of a second has
 * passed since the last one, since a scan commits many times a second. The old rows stay until then, with the view that they
 * are of (GetView). A text, a column's filter or an order that does not parse or compile changes no row either: the last one
 * that was right stands in for it, within the scope and beside the others as they are now, and GetError says what is wrong.
 *
 * Threads: the owner thread (the main thread) calls everything; the view passed to Update must be the one the rows
 * are read from afterwards (CAssetRegistry::Live, valid until the next commit). File reads for slow columns run on the
 * pool's workers and touch only their own shared state (the LRU, the tree cache, the counters); without a pool they
 * run at once on the calling thread (tests and tools).
 */
namespace frt::assets
{
class CDerivedDataCache;
class CMountTable;
class CRegistryView;
struct VcsSnapshot_D;

// How many rows of a result are put in the order of the names as people read them (CDataView, SetFixedColumns).
inline constexpr uint32 kMaxPeopleSorted = 4096u;


enum class EDataColumnKind : uint8
{
	System,   // $Name, $Path, $Problems, $Referencers
	Tag,      // a tag key of the rows' types
	Hidden,   // a Hidden tag key, shown on request
	Slow,     // a field with no tag, read from the document's tree on request
};


struct SDataColumn
{
	FString Key;   // "$Name", "Damage", "Notes"
	EDataColumnKind Kind = EDataColumnKind::Tag;
	FString Unit;   // a tag key's unit ("m"), for the header

	// Sorting and filtering go through the query engine: the system and tag columns (Hidden ones too).
	[[nodiscard]] bool IsQueryable () const noexcept { return Kind != EDataColumnKind::Slow; }
};


struct SDataColumnFilter
{
	FString Column;
	FString Text;   // as typed: ">=10", "Fire", "in (a, b)"

	bool operator== (const SDataColumnFilter&) const = default;
};


// What a saved view keeps (Local/Editor/DataViews.yml, written only on an explicit Save, never in a scripted run).
struct SDataViewSettings
{
	FString Name;
	FString Query;
	std::vector<FString> Columns;   // the optional columns shown
	std::vector<SDataColumnFilter> Filters;
	FString SortColumn;   // empty: the query's own order
	bool bDescending = false;

	bool operator== (const SDataViewSettings&) const = default;
};


struct SDataViewStats
{
	uint32 Runs = 0u;                 // query runs since construction
	uint32 LayoutResolves = 0u;       // pool epochs seen: the column layout resolved again from the registry
	double QueryMilliseconds = 0.0;   // the last run: compile, run, columns
	uint32 SlowFilesRead = 0u;        // files whose trees the slow columns read since the query last changed
	uint32 SlowFromCache = 0u;        // of those, binary trees from the DDC (no parse)
	uint32 SlowParsed = 0u;           // of those, parsed from the file's text
	uint32 SlowUnreadable = 0u;       // files that could not be read or parsed
	uint32 SlowInFlight = 0u;         // reads queued or running now
};


/**
 * Makes Query match what both match. Scope says which records are looked at (SAssetQuery::Records) unless Query names others,
 * and Query has the order and the limit.
 */
FRT_CORE_API void RestrictQuery (SAssetQuery& Query, const SAssetQuery& Scope);


class FRT_CORE_API CDataView
{
public:
	using RowFilter_T = std::function<bool(const CRegistryView& View, SRecordId Record)>;

	// The rows a run fetches at least, and the step the window grows by.
	static constexpr uint32 PageRows = 1024u;
	// The system columns every view starts with.
	static constexpr FStringLiteral SystemColumns[] = { "$Name", "$Path", "$Problems", "$Referencers" };
	// A slow cell whose file is still being read.
	static constexpr FStringLiteral LoadingText = "...";
	// A computed column of a record whose computed tags are not in yet (TagsPending).
	static constexpr FStringLiteral PendingText = "pending";

	/**
	 * Ddc: the DDC whose Intermediate bucket holds Analyze's binary trees (null: every slow read parses the file). Pool:
	 * where slow reads run (null: at once, on the calling thread); its epoch is the type epoch Update watches (§6.7).
	 * Both outlive this view model's reads (the engine drains its pool before it closes its DDC).
	 */
	explicit CDataView (
		CDerivedDataCache* Ddc = nullptr,
		jobs::CWorkerPool* Pool = nullptr,
		uint64 TreeCacheBytes = 64ull * 1024u * 1024u);
	~CDataView ();
	CDataView (const CDataView&) = delete;
	CDataView& operator= (const CDataView&) = delete;

	/**
	 * Who analyzes a file again when its tree went missing from the DDC (the editor: CAssetRegistry::RequestAnalyze;
	 * true when it will). Only a CSV table needs it: its slow cells come from the mapped tree its Analyze put in the DDC,
	 * and nothing else maps a CSV. When that tree is not there (trimmed by `assets ddc gc`, a tree-cache version bump, a
	 * row type whose fields changed, a table analyzed with no DDC), the view asks once per table and record revision,
	 * shows "..." until the registry commits the table again, then reads once more. Unset, or in a view with no DDC, such
	 * a cell says "?".
	 */
	void SetAnalyzeAgain (TUniqueFunction<bool(FStringView MountPath)> Request);

	// ---- What to show ----
	void SetQuery (FStringView Text);
	[[nodiscard]] const FString& GetQuery () const noexcept { return Query; }
	// Empty Text removes the column's filter.
	void SetColumnFilter (FStringView Column, FStringView Text);
	[[nodiscard]] FStringView GetColumnFilter (FStringView Column) const noexcept;
	[[nodiscard]] const std::vector<SDataColumnFilter>& GetColumnFilters () const noexcept { return Filters; }
	// Empty Column: the query's own order (its order: term, else the engine's path order).
	void SetSort (FStringView Column, bool bDescending);
	[[nodiscard]] const FString& GetSortColumn () const noexcept { return SortColumn; }
	[[nodiscard]] bool IsSortDescending () const noexcept { return bSortDescending; }
	// An optional column (GetOptionalColumns) shown or not; shown ones follow the tag columns in the order asked.
	void ShowColumn (FStringView Key, bool bShow);
	[[nodiscard]] bool IsColumnShown (FStringView Key) const noexcept;

	// These system columns ("$Name", "$Folder", "$Size") and no others, whatever the rows are. Empty: the columns of the class
	// comment.
	void SetFixedColumns (std::vector<FString> Keys);
	/**
	 * What every row has to match beside the query and the filters, such as the type that a picker is for: no text of a user's
	 * takes it away (RestrictQuery). A query without a term gives them all. The one that is set already changes nothing.
	 */
	void SetScope (SAssetQuery NewScope);
	// The last word on each row that was found; null: none. It is for the few rows that a query cannot tell apart: the count of
	// a long result is right only when all of it was fetched. A limit counts what the filter leaves.
	void SetFilter (RowFilter_T NewFilter);
	/**
	 * The status in version control that $Vcs and vcs: read (VcsStatusTable_T::GetSnapshot), handed in before every Update.
	 * Null: nothing is known. Another one runs the query again when that asks for it, and changes the $Vcs cells at once.
	 */
	void SetVcsStatus (std::shared_ptr<const VcsSnapshot_D> Snapshot);

	[[nodiscard]] SDataViewSettings GetSettings () const;
	void ApplySettings (const SDataViewSettings& Settings);

	/**
	 * A column filter as predicate text: a leading operator (= != < <= > >= :) applies to the column ("Damage" ">=10" ->
	 * "Damage>=10"), "in (a, b)" is set membership, anything else a match (':': a prefix for text, equality otherwise),
	 * quoted when it holds a space, a parenthesis or a quote. nullopt for a blank filter. This is the text form, for
	 * showing and copying: a column spelled like a reserved query word (type, order, label, ...) does not parse back as a
	 * predicate, so the view runs ParseColumnFilter's instead.
	 */
	[[nodiscard]] static std::optional<FString> MakeFilterPredicate (FStringView Column, FStringView Text);
	/**
	 * A column filter as the predicate the view adds to its parsed query: the filter (as MakeFilterPredicate takes it)
	 * parsed under a placeholder key, then keyed by Column, whatever its spelling. nullopt for a blank filter (OutError
	 * empty) and for a filter that is not exactly one comparison (OutError says why: "in (a, b) x" adds a text term).
	 */
	[[nodiscard]] static std::optional<SQueryPredicate> ParseColumnFilter (
		FStringView Column,
		FStringView Text,
		FString* OutError = nullptr);
	// A value as the query syntax takes it: bare when it can be, else double-quoted with \" and \\ escaped.
	[[nodiscard]] static FString QuoteQueryValue (FStringView Value);

	// ---- Running ----
	/**
	 * Runs the query again when anything it depends on changed (see the class comment): True when it ran. Mounts turns a
	 * document's mount path into its file for slow reads (null: slow cells read only binary trees from the DDC).
	 */
	bool Update (const CRegistryView& View, const CMountTable* Mounts = nullptr);
	// The same, at the time Seconds (since anything, such as ImGui::GetTime()): a run that only a commit asks for waits until
	// kSecondsBetweenRuns have passed since the last one.
	bool Update (const CRegistryView& View, const CMountTable* Mounts, double Seconds);
	static constexpr double kSecondsBetweenRuns = 0.25;
	/**
	 * The rows up to End are shown (the panel's visible end, every frame it draws): the next Update fetches a larger window
	 * if it has fewer, and sizes a run the revision forces by it. Update consumes it, so a frame that asks for nothing is
	 * sized as the first page.
	 */
	void RequireRows (uint32 End) noexcept;
	// Every row of the result at once, as Ctrl+A and a range to a far row need them, in GetView(). It keeps the rows that are there in their places.
	void FetchAll ();

	// Lets go of the rows and of the view that they are of, until the next Update: for a list that nobody sees any more.
	void DropRows ();

	// ---- Results (of the last run, against the view it ran on) ----
	[[nodiscard]] uint64 GetShownRevision () const noexcept { return RanAt; }
	// The view that the rows are of: an older one than Update was given while a run waits. An empty one before the first run.
	[[nodiscard]] const CRegistryView& GetView () const noexcept;
	static constexpr uint64 NeverRan = ~0ull;
	[[nodiscard]] const FString& GetError () const noexcept { return Error; }   // "" when the query ran
	[[nodiscard]] uint32 GetErrorColumn () const noexcept { return ErrorColumn; }
	// The text that the rows are of: GetQuery, or the last one that was right.
	[[nodiscard]] const FString& GetShownQuery () const noexcept { return LastGood ? LastGood->Query : Query; }
	[[nodiscard]] const std::vector<FString>& GetNotes () const noexcept { return Notes; }
	// How many records matched (before the window and any limit:N), and how many rows the panel may show.
	[[nodiscard]] uint32 GetMatched () const noexcept { return Matched; }
	[[nodiscard]] uint32 GetRowCount () const noexcept;
	// The rows fetched so far (a prefix of GetRowCount, in result order).
	[[nodiscard]] uint32 GetFetchedCount () const noexcept { return static_cast<uint32>(Records.size()); }
	[[nodiscard]] SRecordId GetRecord (uint32 Row) const noexcept;
	// Those of Assets that are among the rows, fetched or not, in no order: which of the selected ones a list shows. Of a result
	// that a limit cuts it fetches every row, since only their order tells which ones are left.
	[[nodiscard]] std::vector<SAssetId> FindShown (std::span<const SAssetId> Assets);
	[[nodiscard]] const std::vector<SDataColumn>& GetColumns () const noexcept { return Columns; }
	[[nodiscard]] const std::vector<SDataColumn>& GetOptionalColumns () const noexcept { return OptionalColumns; }
	[[nodiscard]] std::optional<uint32> FindColumn (FStringView Key) const noexcept;
	/**
	 * A cell as the panel shows it: every value of the column joined with ", " (enum names, units, a reference as its
	 * target's name), "pending" for a computed column of a TagsPending record, a slow column's preview or "..." while its
	 * file is read (queued now). Empty for a row out of the fetched window or a column the record's type lacks.
	 */
	[[nodiscard]] FString FormatCell (const CRegistryView& View, uint32 Row, uint32 Column);
	// The same, in GetView().
	[[nodiscard]] FString FormatCell (uint32 Row, uint32 Column);
	// The flags of a row's record (TagsPending, StaleTags, Schemaless: the panel marks such rows).
	[[nodiscard]] ERecordFlags GetRowFlags (const CRegistryView& View, uint32 Row) const;

	// ---- Pivots (§12.2) ----
	// The record a reference cell names (its first value that resolves), or nothing.
	[[nodiscard]] std::optional<SRecordId> FindReferenceTarget (
		const CRegistryView& View,
		uint32 Row,
		uint32 Column) const;
	// A query that lists exactly Record: a row by its table and key, an asset by its exact type and path.
	[[nodiscard]] static FString MakeOpenQuery (const CRegistryView& View, SRecordId Record);
	// The records that reference Record ("ref:/Project/Data/Ammo.frt#Rifle556").
	[[nodiscard]] static FString MakeReferencersQuery (const CRegistryView& View, SRecordId Record);

	[[nodiscard]] SDataViewStats GetStats () const noexcept;
	// Queued slow reads are dropped (the panel's ShutDown); running ones finish on their own state.
	void CancelReads ();

private:
	struct SShared;       // the slow reads' state, shared with the workers
	struct STypeLayout;   // per record type: computed keys, slow fields, the C++ defaults as a tree

	// Trees that finished reads handed back, kept until used even when the LRU did not hold them (a tree over its whole
	// capacity, or one evicted by reads that finished at the same time): the most recent few.
	static constexpr uint32 MaxReadyTrees = 4u;
	// Formatted slow cells kept per run; past this many the memo starts again (the trees are in the LRU).
	static constexpr uint32 MaxSlowCells = 1u << 14u;

	bool UpdateAt (const CRegistryView& View, const CMountTable* InMounts, std::optional<double> Seconds);
	void Run (const CRegistryView& View);
	// What is asked, within the scope; nullopt: OutError says why.
	[[nodiscard]] std::optional<SAssetQuery> MakeQuery (const SDataViewSettings& Asked, SDiagnostic& OutError) const;
	// The rows of a compiled query, into Records.
	void Fetch (const CRegistryView& View, const struct SCompiledQuery& Compiled, bool bByName, bool bDescending);
	void ResolveColumns (const CRegistryView& View, const struct SAssetQuery* Parsed);
	void DropLayouts ();
	const STypeLayout* GetLayout (reflect::TypeId Type);
	FString FormatSlowCell (const CRegistryView& View, SRecordId Record, const SDataColumn& Column);
	// The tree cached under Hash, or null while it is read (or when it cannot be). bParseOnMiss: a document, whose file
	// MountPath names, is parsed when the DDC has no tree for it; a CSV table is not.
	std::shared_ptr<const reflect::CDataTree> FindDocumentTree (
		const hash::SContentHash& Hash,
		FStringView MountPath,
		bool bParseOnMiss);
	[[nodiscard]] std::shared_ptr<const reflect::CDataTree> FindReady (const hash::SContentHash& Hash) const;
	void PumpReads ();

	FString Query;
	std::vector<SDataColumnFilter> Filters;
	FString SortColumn;
	bool bSortDescending = false;
	std::vector<FString> ShownOptional;   // in the order asked
	std::vector<FString> FixedColumns;
	std::optional<SAssetQuery> Scope;
	RowFilter_T Filter;
	std::shared_ptr<const VcsSnapshot_D> Vcs;

	bool bUsesVcs = false;          // the last run did
	bool bDirty = true;             // query, filters, sort or shown columns changed
	bool bResetWindow = true;       // query, filters or sort changed: the next run fetches the first page
	bool bSlowCountsDirty = true;   // the query changed: the slow counts start again
	uint64 RanAt = NeverRan;
	uint64 RanEpoch = ~0ull;
	std::optional<double> RanAtSeconds;          // of the last run, where it was said
	std::unique_ptr<CRegistryView> Shown;        // what Records are of
	std::optional<SAssetQuery> Ran;              // the query that Records are of, with its own limit
	std::optional<SDataViewSettings> LastGood;   // the text, the filters and the order that were right last
	uint32 Window = PageRows;                    // rows asked of the engine
	uint32 Wanted = 0u;                          // RequireRows since the last Update
	uint32 UserLimit = 0u;                       // the query's own limit:N (0: none)
	uint32 Matched = 0u;
	uint32 Refused = 0u;   // of the fetched ones, by the filter
	std::vector<SRecordId> Records;
	std::vector<SDataColumn> Columns;
	std::vector<SDataColumn> OptionalColumns;
	FString Error;
	uint32 ErrorColumn = 0u;
	std::vector<FString> Notes;
	SDataViewStats Stats;

	std::unordered_map<reflect::TypeId, std::unique_ptr<STypeLayout>> Layouts;
	std::unordered_map<uint64, FString> SlowCells;   // (row << 16) | column, for this run (at most MaxSlowCells)
	// Documents this run found needing no upgrader, and the one document last upgraded (the rows of a table share it).
	std::unordered_set<hash::SContentHash, hash::SContentHashHasher> NoUpgrade;
	hash::SContentHash LastUpgradedHash;
	std::shared_ptr<const reflect::CDataTree> LastUpgraded;
	const CMountTable* Mounts = nullptr;
	jobs::CWorkerPool* Pool = nullptr;
	uint64 CancelGroup = 0u;
	std::shared_ptr<SShared> Shared;
	// Reads in flight, by content hash (DropLayouts forgets them all when the pool epoch moves).
	std::unordered_set<hash::SContentHash, hash::SContentHashHasher> InFlight;
	std::vector<std::pair<hash::SContentHash, std::shared_ptr<const reflect::CDataTree>>> Ready;   // oldest first
	std::unordered_set<hash::SContentHash, hash::SContentHashHasher> Unreadable;
	// Files whose bytes no longer hash to what the registry holds (changed on disk, not rescanned yet): not read again
	// before the next run, which the rescan's commit brings.
	std::unordered_set<hash::SContentHash, hash::SContentHashHasher> Changed;


	// CSV tables' trees the DDC did not have (SetAnalyzeAgain), by tree key: the table record's revision when last read,
	// and whether a new Analyze was asked for since.
	struct SCsvMiss
	{
		uint64 Revision = 0u;
		bool bAwaiting = false;
	};


	std::unordered_map<hash::SContentHash, SCsvMiss, hash::SContentHashHasher> CsvMisses;
	TUniqueFunction<bool(FStringView MountPath)> AnalyzeAgain;
};


// Saved views as Local/Editor/DataViews.yml holds them: canonical YAML (FormatVersion 1, Views by name, sorted).
[[nodiscard]] FRT_CORE_API FString EmitSavedViews (std::span<const SDataViewSettings> Views);
// False (OutError says why, Out empty) for text that is not such a file. An empty text is no views.
FRT_CORE_API bool ParseSavedViews (FStringView Text, std::vector<SDataViewSettings>& Out, FString* OutError = nullptr);
/**
 * Saving one view: FileText (the file as it is on disk now, "" when there is none) parsed, View added or put in place of
 * the view of its name, and the whole file emitted into OutText; OutViews is what it holds. False (nothing to write,
 * OutError says why) when FileText is not a saved-views file: a save never drops views it could not read.
 */
FRT_CORE_API bool UpsertSavedView (
	FStringView FileText,
	const SDataViewSettings& View,
	FString& OutText,
	std::vector<SDataViewSettings>& OutViews,
	FString* OutError = nullptr);
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::EDataColumnKind,
	FRT_ENUM_ENTRY(frt::assets::EDataColumnKind, System),
	FRT_ENUM_ENTRY(frt::assets::EDataColumnKind, Tag),
	FRT_ENUM_ENTRY(frt::assets::EDataColumnKind, Hidden),
	FRT_ENUM_ENTRY(frt::assets::EDataColumnKind, Slow));
