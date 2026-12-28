#include "Assets/Registry/DataView.h"

#include <algorithm>
#include <mutex>

#include "Assets/Browsing/NameOrder.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Pipeline/Importers/CsvTableImporter.h"
#include "Assets/Pipeline/TreeCache.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Diagnostics/Diagnostics.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Timestamp.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"
#include "Reflect/Upgrade.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
constexpr uint32 MaxPreviewBytes = 200u;
// Slow columns and units are taken from the types of the first rows (a page): enough for any real view, and bounded.
constexpr uint32 LayoutSampleRows = CDataView::PageRows;

[[nodiscard]] bool EqualKey (FStringView A, FStringView B) noexcept
{
	return A.Equals<ESearchCase::IgnoreCase>(B);
}

[[nodiscard]] uint32 RoundUpToPage (uint32 Rows) noexcept
{
	const uint64 pages = (static_cast<uint64>(Rows) + CDataView::PageRows - 1u) / CDataView::PageRows;
	return static_cast<uint32>((std::min)(pages * CDataView::PageRows, static_cast<uint64>(0xFFFFFFFFu)));
}

// Scope's list where Query has none, since nothing has to be asked twice then; false: both have one.
template <typename TTerm>
bool TakeList (std::vector<TTerm>& Query, std::vector<TTerm>& Scope)
{
	if (!Query.empty() && !Scope.empty())
	{
		return false;
	}
	if (Query.empty())
	{
		Query = std::move(Scope);
	}
	Scope.clear();
	return true;
}

template <typename TTerm>
void AppendList (std::vector<TTerm>& Query, std::vector<TTerm>& Scope)
{
	Query.insert(Query.end(), std::make_move_iterator(Scope.begin()), std::make_move_iterator(Scope.end()));
	Scope.clear();
}

// A value of the tree as one line: scalars as their text, `~` for null, maps and sequences in flow form, cut at
// MaxPreviewBytes. A preview for a cell, not YAML (nothing reads it back).
void AppendPreview (FString& Out, reflect::HDataNode Node, uint32 Depth)
{
	if (Out.Len() > MaxPreviewBytes)
	{
		return;
	}
	if (!Node.IsValid())
	{
		return;
	}
	if (Node.IsNull())
	{
		Out += '~';
		return;
	}
	if (Node.IsScalar() || Node.IsRaw())
	{
		Out += Node.GetText();
		return;
	}
	if (Depth >= reflect::MaxWalkDepth)
	{
		Out += "...";
		return;
	}
	const bool bMap = Node.IsMap();
	Out += bMap ? "{ " : "[ ";
	const uint32 count = Node.GetCount();
	for (uint32 i = 0u; i < count && Out.Len() <= MaxPreviewBytes; ++i)
	{
		if (i != 0u)
		{
			Out += ", ";
		}
		if (bMap)
		{
			Out += Node.GetKey(i);
			Out += ": ";
		}
		AppendPreview(Out, Node.GetValue(i), Depth + 1u);
	}
	Out += bMap ? " }" : " ]";
}

[[nodiscard]] FString MakePreview (reflect::HDataNode Node)
{
	FString text;
	AppendPreview(text, Node, 0u);
	if (text.Len() > MaxPreviewBytes)
	{
		text = FString(text.View().Left(MaxPreviewBytes));
		text += "...";
	}
	return text;
}

[[nodiscard]] bool IsDocumentPath (FStringView MountPath) noexcept
{
	return MountPath.EndsWith<ESearchCase::IgnoreCaseAscii>(".frt");
}

[[nodiscard]] bool IsZero (const hash::SContentHash& Hash) noexcept
{
	return std::all_of(std::begin(Hash.Bytes), std::end(Hash.Bytes), [] (uint8 Byte) { return Byte == 0u; });
}
}


// ---- Slow reads: the state the workers share ----


struct CDataView::SShared
{
	// Changed: the file's bytes no longer hash to the registry's content hash (edited, not rescanned yet).
	enum class EOutcome : uint8
	{
		FromCache,
		Parsed,
		Unreadable,
		Changed
	};


	struct SFinished
	{
		hash::SContentHash Hash;
		EOutcome Outcome = EOutcome::Unreadable;
		// The tree read (FromCache and Parsed), handed back whether or not the LRU kept it.
		std::shared_ptr<const reflect::CDataTree> Tree;
	};


	SShared (CDerivedDataCache* Ddc, uint64 LruBytes)
		: Cache(Ddc)
		, Lru(LruBytes)
	{}

	// A table's or a document's tree: the binary tree Analyze cached under Hash (a document's content hash, or a CSV
	// table's MakeCsvTreeKey), else, given File (documents only), the file parsed - only when its bytes still hash to
	// Hash, so the LRU never holds another content's tree under it. Any thread.
	void Read (const hash::SContentHash& Hash, const std::optional<std::filesystem::path>& File)
	{
		auto tree = std::make_shared<reflect::CDataTree>();
		EOutcome outcome = EOutcome::Unreadable;
		if (Cache.TryGet(Hash, *tree))
		{
			outcome = EOutcome::FromCache;
		}
		else if (File.has_value())
		{
			if (const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(*File);
				bytes.has_value())
			{
				if (hash::HashContent(*bytes) != Hash)
				{
					outcome = EOutcome::Changed;
				}
				else if (reflect::ParseYaml(
					FStringView(
						reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())),
					*tree))
				{
					outcome = EOutcome::Parsed;
				}
			}
		}
		std::shared_ptr<const reflect::CDataTree> read;
		if (outcome == EOutcome::FromCache || outcome == EOutcome::Parsed)
		{
			read = tree;
			Lru.Put(Hash, std::move(tree));
		}
		const std::scoped_lock lock(Mutex);
		Finished.push_back(SFinished { Hash, outcome, std::move(read) });
	}

	std::vector<SFinished> TakeFinished ()
	{
		const std::scoped_lock lock(Mutex);
		std::vector<SFinished> finished;
		finished.swap(Finished);
		return finished;
	}

	CTreeCache Cache;
	CTreeLru Lru;
	std::mutex Mutex;
	std::vector<SFinished> Finished;
};


// What a record type contributes, resolved from the type registry and dropped whenever the pool epoch moves.
struct CDataView::STypeLayout
{
	reflect::TypeId Type = reflect::InvalidTypeId;
	std::vector<FString> ComputedKeys;   // its computed tags' keys: "pending" while TagsPending
	std::vector<FString> HiddenKeys;     // its Hidden tag keys
	std::vector<FString> SlowFields;     // its serialized fields that no tag key reaches
	reflect::CDataTree Defaults;         // its C++ defaults as a tree (the bottom layer of a slow cell); empty: none
};


void RestrictQuery (SAssetQuery& Query, const SAssetQuery& Scope)
{
	SAssetQuery rest = Scope;
	if (Query.Records == ERecordScope::Assets)
	{
		Query.Records = rest.Records;
	}
	// The entries of one of these lists are alternatives, so two lists are not one.
	bool bWhole = TakeList(Query.Types, rest.Types);
	bWhole = TakeList(Query.Folders, rest.Folders) && bWhole;
	bWhole = TakeList(Query.Guids, rest.Guids) && bWhole;
	bWhole = TakeList(Query.Tables, rest.Tables) && bWhole;
	// The entries of these hold all together.
	AppendList(Query.Labels, rest.Labels);
	AppendList(Query.Predicates, rest.Predicates);
	AppendList(Query.AnyOfGroups, rest.AnyOfGroups);
	AppendList(Query.TextTerms, rest.TextTerms);
	AppendList(Query.Graph, rest.Graph);
	AppendList(Query.SystemPredicates, rest.SystemPredicates);
	if (!bWhole)
	{
		Query.AnyOf({ std::move(rest) });
	}
}

// ---- CDataView ----

CDataView::CDataView (CDerivedDataCache* Ddc, jobs::CWorkerPool* InPool, uint64 TreeCacheBytes)
	: Shown(std::make_unique<CRegistryView>())
	, Pool(InPool)
	, Shared(std::make_shared<SShared>(Ddc, TreeCacheBytes))
{
	if (Pool != nullptr)
	{
		CancelGroup = Pool->CreateCancelGroup();
	}
}

CDataView::~CDataView ()
{
	CancelReads();
}

void CDataView::CancelReads ()
{
	if (Pool != nullptr)
	{
		Pool->Cancel(CancelGroup);
	}
	InFlight.clear();
}

void CDataView::SetQuery (FStringView Text)
{
	if (Query.View() != Text)
	{
		Query = FString(Text);
		bDirty = true;
		bSlowCountsDirty = true;
		bResetWindow = true;
		Wanted = 0u;
	}
}

void CDataView::SetColumnFilter (FStringView Column, FStringView Text)
{
	const auto found = std::find_if(
		Filters.begin(), Filters.end(),
		[&] (const SDataColumnFilter& Filter) { return EqualKey(Filter.Column.View(), Column); });
	const FStringView text = Text.TrimStartAndEnd();
	if (text.IsEmpty())
	{
		if (found != Filters.end())
		{
			Filters.erase(found);
			bDirty = true;
		}
		return;
	}
	if (found == Filters.end())
	{
		Filters.push_back(SDataColumnFilter { FString(Column), FString(text) });
	}
	else if (found->Text.View() != text)
	{
		found->Text = FString(text);
	}
	else
	{
		return;
	}
	bDirty = true;
	bResetWindow = true;
	Wanted = 0u;
}

FStringView CDataView::GetColumnFilter (FStringView Column) const noexcept
{
	for (const SDataColumnFilter& filter : Filters)
	{
		if (EqualKey(filter.Column.View(), Column))
		{
			return filter.Text.View();
		}
	}
	return {};
}

void CDataView::SetSort (FStringView Column, bool bDescending)
{
	if (SortColumn.View() != Column || bSortDescending != bDescending)
	{
		SortColumn = FString(Column);
		bSortDescending = bDescending;
		bDirty = true;
		bResetWindow = true;
		Wanted = 0u;
	}
}

void CDataView::ShowColumn (FStringView Key, bool bShow)
{
	const auto found = std::find_if(
		ShownOptional.begin(), ShownOptional.end(), [&] (const FString& Shown) { return EqualKey(Shown.View(), Key); });
	if (bShow && found == ShownOptional.end())
	{
		ShownOptional.emplace_back(Key);
		bDirty = true;
	}
	else if (!bShow && found != ShownOptional.end())
	{
		ShownOptional.erase(found);
		bDirty = true;
	}
}

bool CDataView::IsColumnShown (FStringView Key) const noexcept
{
	return std::any_of(
		ShownOptional.begin(), ShownOptional.end(), [&] (const FString& Shown) { return EqualKey(Shown.View(), Key); });
}

void CDataView::SetFixedColumns (std::vector<FString> Keys)
{
	if (FixedColumns != Keys)
	{
		FixedColumns = std::move(Keys);
		bDirty = true;
		bResetWindow = true;
	}
}

void CDataView::SetScope (SAssetQuery NewScope)
{
	if (Scope && Scope->Records == NewScope.Records && Scope->Describe() == NewScope.Describe())
	{
		return;
	}
	Scope = std::move(NewScope);
	bDirty = true;
	bResetWindow = true;
	Wanted = 0u;
}

void CDataView::SetFilter (RowFilter_T NewFilter)
{
	Filter = std::move(NewFilter);
	bDirty = true;
}

void CDataView::SetVcsStatus (std::shared_ptr<const VcsSnapshot_D> Snapshot)
{
	if (Vcs != Snapshot)
	{
		Vcs = std::move(Snapshot);
		bDirty = bDirty || bUsesVcs;
	}
}

SDataViewSettings CDataView::GetSettings () const
{
	SDataViewSettings settings;
	settings.Query = Query;
	settings.Columns = ShownOptional;
	settings.Filters = Filters;
	settings.SortColumn = SortColumn;
	settings.bDescending = bSortDescending;
	return settings;
}

void CDataView::ApplySettings (const SDataViewSettings& Settings)
{
	SetQuery(Settings.Query);
	Filters = Settings.Filters;
	ShownOptional = Settings.Columns;
	SortColumn = Settings.SortColumn;
	bSortDescending = Settings.bDescending;
	bDirty = true;
	bResetWindow = true;
	Wanted = 0u;
}

FString CDataView::QuoteQueryValue (FStringView Value)
{
	bool bQuote = Value.IsEmpty();
	for (const char ch : Value)
	{
		if (ch == ' ' || ch == '\t' || ch == '(' || ch == ')' || ch == '"' || ch == '\'' || ch == ',' || ch == '\\')
		{
			bQuote = true;
			break;
		}
	}
	if (!bQuote)
	{
		return FString(Value);
	}
	FString quoted("\"");
	for (const char ch : Value)
	{
		if (ch == '"' || ch == '\\')
		{
			quoted += '\\';
		}
		quoted += ch;
	}
	quoted += '"';
	return quoted;
}

std::optional<FString> CDataView::MakeFilterPredicate (FStringView Column, FStringView Text)
{
	const FStringView text = Text.TrimStartAndEnd();
	if (text.IsEmpty() || Column.IsEmpty())
	{
		return std::nullopt;
	}
	// The longest operator first: "<=" before "<".
	static constexpr FStringLiteral Operators[] = { "!=", "<=", ">=", "=", "<", ">", ":" };
	for (const FStringLiteral op : Operators)
	{
		const FStringView opView(op);
		if (text.StartsWith(opView))
		{
			const FStringView value = text.RightChop(opView.Len()).TrimStartAndEnd();
			if (value.IsEmpty())
			{
				return std::nullopt;
			}
			// A value the user quoted stays as typed; anything else is quoted when it must be.
			const bool bQuoted = value.StartsWith('"') || value.StartsWith('\'');
			return FString(Column) + opView + (bQuoted ? FString(value) : QuoteQueryValue(value));
		}
	}
	if (text.StartsWith<ESearchCase::IgnoreCaseAscii>("in ") || text.StartsWith<ESearchCase::IgnoreCaseAscii>("in("))
	{
		return FString(Column) + " in " + FString(text.RightChop(2u).TrimStartAndEnd());
	}
	return FString(Column) + ":" + QuoteQueryValue(text);
}

std::optional<SQueryPredicate> CDataView::ParseColumnFilter (FStringView Column, FStringView Text, FString* OutError)
{
	if (OutError != nullptr)
	{
		OutError->Clear();
	}
	// Parsed under a key no column is reserved as, then keyed by the column: "Type", "Order" or "Label" stay columns.
	static constexpr FStringLiteral Placeholder = "_column";
	const std::optional<FString> text = MakeFilterPredicate(Placeholder, Text);
	if (!text.has_value() || Column.IsEmpty())
	{
		return std::nullopt;
	}
	SDiagnostic error;
	std::optional<SAssetQuery> parsed = SAssetQuery::Parse(text->View(), &error);
	if (!parsed.has_value())
	{
		if (OutError != nullptr)
		{
			*OutError = error.Message;
		}
		return std::nullopt;
	}
	SAssetQuery rest = *parsed;
	rest.Predicates.clear();
	if (parsed->Predicates.size() != 1u || !rest.IsUnrestricted() || rest.Records != SAssetQuery().Records
		|| rest.Order.has_value() || rest.LimitCount != 0u || rest.OffsetCount != 0u)
	{
		if (OutError != nullptr)
		{
			*OutError = "a filter is one comparison (>=10, Fire, in (a, b)): quote a value with spaces";
		}
		return std::nullopt;
	}
	SQueryPredicate predicate = std::move(parsed->Predicates[0]);
	predicate.Key = FString(Column);
	predicate.Column = 0u;
	return predicate;
}

void CDataView::RequireRows (uint32 End) noexcept
{
	Wanted = (std::max)(Wanted, End);
}

uint32 CDataView::GetRowCount () const noexcept
{
	return UserLimit != 0u ? (std::min)(Matched, UserLimit) : Matched;
}

SRecordId CDataView::GetRecord (uint32 Row) const noexcept
{
	return Row < Records.size() ? Records[Row] : SRecordId {};
}

std::optional<uint32> CDataView::FindColumn (FStringView Key) const noexcept
{
	for (uint32 i = 0u; i < Columns.size(); ++i)
	{
		if (EqualKey(Columns[i].Key.View(), Key))
		{
			return i;
		}
	}
	return std::nullopt;
}

SDataViewStats CDataView::GetStats () const noexcept
{
	SDataViewStats stats = Stats;
	stats.SlowInFlight = static_cast<uint32>(InFlight.size());
	return stats;
}

void CDataView::DropLayouts ()
{
	Layouts.clear();
	SlowCells.clear();
	NoUpgrade.clear();
	LastUpgraded.reset();
	LastUpgradedHash = {};
	Columns.clear();
	OptionalColumns.clear();
	// Reads of an older epoch were dropped with it, or will report into a view that asks again: forget them all.
	InFlight.clear();
	Ready.clear();
	Unreadable.clear();
	Changed.clear();
	CsvMisses.clear();
}

void CDataView::SetAnalyzeAgain (TUniqueFunction<bool(FStringView MountPath)> Request)
{
	AnalyzeAgain = std::move(Request);
}

void CDataView::DropRows ()
{
	Records = {};
	*Shown = CRegistryView();
	Ran.reset();
	LastGood.reset();
	Matched = 0u;
	Refused = 0u;
	UserLimit = 0u;
	SlowCells.clear();
	RanAt = NeverRan;
	RanAtSeconds.reset();
	bDirty = true;
	bResetWindow = true;
}

const CRegistryView& CDataView::GetView () const noexcept
{
	return *Shown;
}

bool CDataView::Update (const CRegistryView& View, const CMountTable* InMounts)
{
	return UpdateAt(View, InMounts, std::nullopt);
}

bool CDataView::Update (const CRegistryView& View, const CMountTable* InMounts, double Seconds)
{
	return UpdateAt(View, InMounts, Seconds);
}

bool CDataView::UpdateAt (const CRegistryView& View, const CMountTable* InMounts, std::optional<double> Seconds)
{
	Mounts = InMounts;
	PumpReads();
	// What the panel showed since the last Update (it asks every frame it draws).
	const uint32 wanted = Wanted;
	Wanted = 0u;
	const uint64 epoch = Pool != nullptr ? Pool->GetEpoch() : 0u;
	bool bRun = bDirty || RanAt == NeverRan;
	if (epoch != RanEpoch)
	{
		// §6.7: a module barrier ran, so a type may have been rebound, released or reshaped; nothing resolved from the
		// type registry before it is kept.
		DropLayouts();
		RanEpoch = epoch;
		++Stats.LayoutResolves;
		bRun = true;
	}
	const CRegistryView* from = &View;
	if (!bRun && View.GetRevision() != RanAt)
	{
		// Time that went backwards is another clock's: it holds nothing up.
		const bool bWait =
			Seconds && RanAtSeconds && *Seconds >= *RanAtSeconds && *Seconds - *RanAtSeconds < kSecondsBetweenRuns;
		bRun = !bWait;
		from = bWait ? Shown.get() : from;
	}
	if (bRun)
	{
		// A new query, filter or order starts at the first page; any other run fetches what was last shown (plus half a
		// page), never the most it ever showed.
		Window = bResetWindow ? PageRows : (std::max)(PageRows, RoundUpToPage(wanted + PageRows / 2u));
		bResetWindow = false;
		RanAtSeconds = Seconds;
	}
	else if (wanted > Records.size() && Records.size() < GetRowCount())
	{
		// Scrolled past the window: at least double it, so a deep scroll costs a few runs rather than one per page.
		const uint32 doubled =
			static_cast<uint32>((std::min)(static_cast<uint64>(Window) * 2u, static_cast<uint64>(0xFFFFFFFFu)));
		Window = (std::max)(RoundUpToPage(wanted + PageRows / 2u), doubled);
		bRun = true;
	}
	if (!bRun)
	{
		return false;
	}
	Run(*from);
	return true;
}

void CDataView::FetchAll ()
{
	if (Records.size() < GetRowCount())
	{
		Window = (std::max)(Window, RoundUpToPage(Matched + Refused));
		Run(*Shown);
	}
}

std::vector<SAssetId> CDataView::FindShown (std::span<const SAssetId> Assets)
{
	std::vector<SAssetId> shown;
	if (!Ran || Assets.empty())
	{
		return shown;
	}
	if (UserLimit != 0u && UserLimit < Matched)
	{
		FetchAll();
		const auto hash = [] (const SAssetId& Asset) { return static_cast<size_t>(MakeAssetId64(Asset).Value); };
		const std::unordered_set<SAssetId, decltype(hash)> asked(Assets.begin(), Assets.end());
		for (const SRecordId record : Records)
		{
			SAssetData data;
			if (Shown->GetRecord(record, data) && asked.contains(data.Id))
			{
				shown.push_back(data.Id);
			}
		}
		return shown;
	}
	SAssetQuery query = *Ran;
	SAssetQuery named;
	named.Records = query.Records;
	named.Guids.assign(Assets.begin(), Assets.end());
	RestrictQuery(query, named);
	query.Order.reset();
	query.LimitCount = 0u;
	SCompiledQuery compiled;
	std::vector<SRecordId> records;
	if (CompileQuery(*Shown, query, Vcs, compiled))
	{
		(void)Shown->Run(compiled, records);
	}
	for (const SRecordId record : records)
	{
		SAssetData data;
		if ((!Filter || Filter(*Shown, record)) && Shown->GetRecord(record, data))
		{
			shown.push_back(data.Id);
		}
	}
	return shown;
}

std::optional<SAssetQuery> CDataView::MakeQuery (const SDataViewSettings& Asked, SDiagnostic& OutError) const
{
	std::optional<SAssetQuery> query = SAssetQuery::Parse(Asked.Query, &OutError);
	if (!query)
	{
		return std::nullopt;
	}
	// Each filter is a predicate keyed by its column (whatever its spelling), ANDed with the query's own.
	for (const SDataColumnFilter& filter : Asked.Filters)
	{
		FString why;
		if (std::optional<SQueryPredicate> predicate =
			ParseColumnFilter(filter.Column.View(), filter.Text.View(), &why))
		{
			query->Predicates.push_back(std::move(*predicate));
		}
		else if (!why.IsEmpty())
		{
			OutError = SDiagnostic {};
			OutError.Message = FString::Format("the filter of {}: {}", filter.Column, why);
			return std::nullopt;
		}
	}
	if (Scope)
	{
		RestrictQuery(*query, *Scope);
	}
	if (!Asked.SortColumn.IsEmpty())
	{
		query->Order = SQueryOrder { Asked.SortColumn, !Asked.bDescending, 0u };
	}
	return query;
}

void CDataView::Fetch (const CRegistryView& View, const SCompiledQuery& Compiled, bool bByName, bool bDescending)
{
	Matched = View.Run(Compiled, Records);
	// By the size of the whole result: one whose rest is fetched later must not change its order.
	const bool bPeopleOrder = bByName && Matched <= kMaxPeopleSorted && Records.size() == Matched;
	Refused = 0u;
	if (Filter)
	{
		Refused = static_cast<uint32>(std::erase_if(Records, [&] (SRecordId Record) { return !Filter(View, Record); }));
		Matched -= Refused;
	}
	if (bPeopleOrder)
	{
		std::vector<std::pair<FString, SRecordId>> named;
		named.reserve(Records.size());
		for (const SRecordId record : Records)
		{
			SAssetData data;
			named.emplace_back(View.GetRecord(record, data) ? MakeDisplayKey(data.Name) : FString(), record);
		}
		std::ranges::stable_sort(named, [bDescending] (const auto& A, const auto& B)
		{
			return bDescending ? B.first < A.first : A.first < B.first;
		});
		std::ranges::transform(named, Records.begin(), [] (const auto& Named) { return Named.second; });
	}
	if (UserLimit != 0u && Records.size() > UserLimit)
	{
		Records.resize(UserLimit);
	}
}

void CDataView::Run (const CRegistryView& View)
{
	const uint64 start = platform::ReadTimestamp();
	bDirty = false;
	RanAt = View.GetRevision();
	++Stats.Runs;
	if (bSlowCountsDirty)
	{
		bSlowCountsDirty = false;
		Stats.SlowFilesRead = 0u;
		Stats.SlowFromCache = 0u;
		Stats.SlowParsed = 0u;
		Stats.SlowUnreadable = 0u;
	}
	Records.clear();
	Notes.clear();
	Error.Clear();
	ErrorColumn = 0u;
	Matched = 0u;
	Refused = 0u;
	UserLimit = 0u;
	SlowCells.clear();
	NoUpgrade.clear();
	// A file that changed on disk has been rescanned by now, or is asked for again once.
	Changed.clear();
	Window = (std::max)(Window, PageRows);

	SDiagnostic error;
	SCompiledQuery compiled;
	bool bByName = false;
	const auto compile = [&] (const SDataViewSettings& Asked, SDiagnostic& OutError)
	{
		std::optional<SAssetQuery> made = MakeQuery(Asked, OutError);
		if (!made)
		{
			return made;
		}
		const uint32 limit = made->LimitCount;
		bByName = !FixedColumns.empty() && made->Order && EqualKey(made->Order->Key.View(), "$Name");
		// The engine partial-sorts exactly the window (OrderBy with a Limit): the rows fetched so far. A result that may be
		// put in people's order has to be there as a whole.
		const uint32 window = bByName ? (std::max)(Window, kMaxPeopleSorted) : Window;
		// It knows neither that order nor the filter: which rows the user's limit leaves is seen behind them (Fetch).
		const bool bCuts = limit != 0u && !bByName && !Filter;
		made->LimitCount = bCuts ? (std::min)(limit, window) : window;
		const bool bCompiled = CompileQuery(View, *made, Vcs, compiled, &OutError);
		made->LimitCount = limit;
		return bCompiled ? made : std::nullopt;
	};
	SDataViewSettings asked = GetSettings();
	std::optional<SAssetQuery> query = compile(asked, error);
	if (!query)
	{
		ErrorColumn = error.Column;
		Error = error.Column > 0u ? FString::Format("column {}: {}", error.Column, error.Message) : error.Message;
	}
	// As few of the three parts as it takes are the ones that were right last: each bit of old is one of them. It may be that
	// none will do, when what they named is gone too.
	constexpr uint32 kOldText = 1u;
	constexpr uint32 kOldFilters = 2u;
	constexpr uint32 kOldOrder = 4u;
	for (uint32 old = kOldText; !query && LastGood && old <= (kOldText | kOldFilters | kOldOrder); ++old)
	{
		asked = GetSettings();
		if ((old & kOldText) != 0u)
		{
			asked.Query = LastGood->Query;
		}
		if ((old & kOldFilters) != 0u)
		{
			asked.Filters = LastGood->Filters;
		}
		if ((old & kOldOrder) != 0u)
		{
			asked.SortColumn = LastGood->SortColumn;
			asked.bDescending = LastGood->bDescending;
		}
		SDiagnostic unsaid;
		query = compile(asked, unsaid);
	}
	if (query)
	{
		LastGood = std::move(asked);
	}
	Ran = query;
	bUsesVcs = query.has_value() && UsesVcsStatus(compiled);
	if (&View != Shown.get())
	{
		*Shown = View;
	}
	if (!query)
	{
		// The columns stay as they were, so a filter that broke the query can be edited where it was typed.
		if (Columns.empty())
		{
			ResolveColumns(View, nullptr);
		}
		Stats.QueryMilliseconds = platform::TimestampToSeconds(platform::ReadTimestamp() - start) * 1000.0;
		return;
	}
	UserLimit = query->LimitCount;
	for (const SDiagnostic& note : compiled.Notes)
	{
		Notes.push_back(note.Message);
	}
	Fetch(View, compiled, bByName, bByName && !query->Order->bAscending);
	ResolveColumns(View, &*query);
	Stats.QueryMilliseconds = platform::TimestampToSeconds(platform::ReadTimestamp() - start) * 1000.0;
}

void CDataView::ResolveColumns (const CRegistryView& View, const SAssetQuery* Parsed)
{
	Columns.clear();
	OptionalColumns.clear();
	if (!FixedColumns.empty())
	{
		for (const FString& key : FixedColumns)
		{
			Columns.push_back(SDataColumn { key, EDataColumnKind::System, {} });
		}
		return;
	}
	for (const FStringLiteral system : SystemColumns)
	{
		Columns.push_back(SDataColumn { FString(system), EDataColumnKind::System, {} });
	}

	// The types of the first rows, each with its first record (for units), in the order the rows name them.
	std::vector<std::pair<reflect::TypeId, SRecordId>> types;
	const size_t sample = (std::min)(Records.size(), static_cast<size_t>(LayoutSampleRows));
	for (size_t i = 0u; i < sample; ++i)
	{
		SAssetData data;
		if (View.GetRecord(Records[i], data)
			&& std::none_of(types.begin(), types.end(), [&] (const auto& Known) { return Known.first == data.Type; }))
		{
			types.emplace_back(data.Type, Records[i]);
		}
	}
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();

	std::vector<FString> keys;
	CollectColumnKeys(View, std::span<const SRecordId>(Records.data(), sample), keys);
	if (keys.empty() && Records.empty() && Parsed != nullptr)
	{
		// Nothing matched: the columns of the types the query names, from their registered tag keys.
		for (const SQueryType& term : Parsed->Types)
		{
			const reflect::STypeLookup lookup = registry.Find(term.Name.View());
			const reflect::STypeInfo* info =
				lookup.Type != reflect::InvalidTypeId ? registry.Get(lookup.Type) : nullptr;
			if (info == nullptr)
			{
				continue;
			}
			types.emplace_back(info->Id, SRecordId {});
			for (const reflect::STagKeyInfo& key : info->TagKeys)
			{
				if (!HasAnyFlags(key.Flags, ETagFlags::Hidden)
					&& std::none_of(
						keys.begin(), keys.end(),
						[&] (const FString& Known) { return EqualKey(Known.View(), key.Name); }))
				{
					keys.emplace_back(key.Name);
				}
			}
		}
	}
	for (FString& key : keys)
	{
		SDataColumn column { std::move(key), EDataColumnKind::Tag, {} };
		for (const auto& [type, record] : types)
		{
			if (record.IsValid())
			{
				const SColumnFormat format = GetColumnFormat(View, record, column.Key.View());
				if (!format.Unit.IsEmpty())
				{
					column.Unit = FString(format.Unit);
					break;
				}
			}
			else if (const reflect::STypeInfo* info = registry.Get(type))
			{
				const auto found = std::find_if(
					info->TagKeys.begin(), info->TagKeys.end(),
					[&] (const reflect::STagKeyInfo& Key) { return EqualKey(Key.Name, column.Key.View()); });
				if (found != info->TagKeys.end() && !found->Unit.IsEmpty())
				{
					column.Unit = FString(found->Unit);
					break;
				}
			}
		}
		Columns.push_back(std::move(column));
	}

	// The optional columns: Hidden tag keys, then fields with no tag (slow), type by type.
	const auto addOptional = [this] (FStringView Key, EDataColumnKind Kind)
	{
		const bool bKnown = std::any_of(
			OptionalColumns.begin(), OptionalColumns.end(),
			[&] (const SDataColumn& Known) { return EqualKey(Known.Key.View(), Key); })
			|| std::any_of(Columns.begin(), Columns.end(),
				[&] (const SDataColumn& Known) { return EqualKey(Known.Key.View(), Key); });
		if (!bKnown)
		{
			OptionalColumns.push_back(SDataColumn { FString(Key), Kind, {} });
		}
	};
	for (const auto& [type, record] : types)
	{
		if (const STypeLayout* layout = GetLayout(type))
		{
			for (const FString& key : layout->HiddenKeys)
			{
				addOptional(key.View(), EDataColumnKind::Hidden);
			}
			for (const FString& field : layout->SlowFields)
			{
				addOptional(field.View(), EDataColumnKind::Slow);
			}
		}
	}
	// Shown optional columns follow the tag columns, in the order they were asked for; one this result lacks is kept
	// asked for (a saved view) and simply not shown.
	for (const FString& shown : ShownOptional)
	{
		const auto found = std::find_if(
			OptionalColumns.begin(), OptionalColumns.end(),
			[&] (const SDataColumn& Column) { return EqualKey(Column.Key.View(), shown.View()); });
		if (found != OptionalColumns.end())
		{
			Columns.push_back(*found);
		}
	}
}

const CDataView::STypeLayout* CDataView::GetLayout (reflect::TypeId Type)
{
	if (Type == reflect::InvalidTypeId)
	{
		return nullptr;
	}
	if (const auto found = Layouts.find(Type); found != Layouts.end())
	{
		return found->second.get();
	}
	auto layout = std::make_unique<STypeLayout>();
	layout->Type = Type;
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const reflect::STypeInfo* info = registry.Get(Type);
	if (info != nullptr && info->Kind == reflect::EKind::Struct)
	{
		// Only documents have trees to read a field from: data assets and table rows.
		const bool bDocumentData =
			info->Role == reflect::ETypeRole::DataAsset || info->Role == reflect::ETypeRole::TableRow;
		for (const reflect::SComputedTagInfo& computed : info->ComputedTags)
		{
			layout->ComputedKeys.emplace_back(computed.Key);
		}
		for (const reflect::STagKeyInfo& key : info->TagKeys)
		{
			if (HasAnyFlags(key.Flags, ETagFlags::Hidden))
			{
				layout->HiddenKeys.emplace_back(key.Name);
			}
		}
		// The serialized fields no tag key reaches (neither the field nor a path below it), bases first.
		std::vector<const reflect::STypeInfo*> chain;
		for (const reflect::STypeInfo* level = info; level != nullptr && chain.size() < reflect::MaxWalkDepth;
			level = level->Base != reflect::InvalidTypeId ? registry.Get(level->Base) : nullptr)
		{
			chain.push_back(level);
		}
		for (auto level = chain.rbegin(); bDocumentData && level != chain.rend(); ++level)
		{
			for (const reflect::SFieldInfo& field : (*level)->Fields)
			{
				if (HasAnyFlags(field.Flags, reflect::EFieldFlags::Transient))
				{
					continue;
				}
				const bool bTagged = std::any_of(
					info->TagKeys.begin(), info->TagKeys.end(), [&] (const reflect::STagKeyInfo& Key)
				{
					return Key.Name == field.Name
						|| (Key.Name.StartsWith(field.Name) && Key.Name.Len() > field.Name.Len()
							&& Key.Name[field.Name.Len()] == '.');
				});
				if (!bTagged)
				{
					layout->SlowFields.emplace_back(field.Name);
				}
			}
		}
		// The bottom layer of a slow cell: the C++ defaults (main thread; the default instance is made lazily).
		if (!layout->SlowFields.empty() && info->bBound)
		{
			reflect::CDataTree defaults;
			if (reflect::WriteDefaultsTree(Type, defaults))
			{
				layout->Defaults = std::move(defaults);
			}
		}
	}
	const STypeLayout* result = layout.get();
	Layouts.emplace(Type, std::move(layout));
	return result;
}

void CDataView::PumpReads ()
{
	for (SShared::SFinished& finished : Shared->TakeFinished())
	{
		InFlight.erase(finished.Hash);
		switch (finished.Outcome)
		{
			case SShared::EOutcome::FromCache:
				++Stats.SlowFilesRead;
				++Stats.SlowFromCache;
				break;
			case SShared::EOutcome::Parsed:
				++Stats.SlowFilesRead;
				++Stats.SlowParsed;
				break;
			case SShared::EOutcome::Unreadable:
				++Stats.SlowUnreadable;
				Unreadable.insert(finished.Hash);
				break;
			case SShared::EOutcome::Changed: Changed.insert(finished.Hash); break;
		}
		if (finished.Tree != nullptr)
		{
			// Held until used, whatever the LRU kept: a tree over its capacity is not read again every frame.
			std::erase_if(Ready, [&] (const auto& Entry) { return Entry.first == finished.Hash; });
			if (Ready.size() >= MaxReadyTrees)
			{
				Ready.erase(Ready.begin());
			}
			Ready.emplace_back(finished.Hash, std::move(finished.Tree));
		}
	}
}

std::shared_ptr<const reflect::CDataTree> CDataView::FindReady (const hash::SContentHash& Hash) const
{
	for (const auto& [hash, tree] : Ready)
	{
		if (hash == Hash)
		{
			return tree;
		}
	}
	return nullptr;
}

std::shared_ptr<const reflect::CDataTree> CDataView::FindDocumentTree (
	const hash::SContentHash& Hash,
	FStringView MountPath,
	bool bParseOnMiss)
{
	if (std::shared_ptr<const reflect::CDataTree> tree = Shared->Lru.Find(Hash))
	{
		return tree;
	}
	PumpReads();
	if (std::shared_ptr<const reflect::CDataTree> tree = FindReady(Hash))
	{
		return tree;
	}
	if (std::shared_ptr<const reflect::CDataTree> tree = Shared->Lru.Find(Hash))
	{
		return tree;
	}
	if (InFlight.contains(Hash) || Unreadable.contains(Hash) || Changed.contains(Hash))
	{
		return nullptr;
	}
	std::optional<std::filesystem::path> path =
		bParseOnMiss && Mounts != nullptr ? Mounts->FromMountPath(MountPath) : std::nullopt;
	if (Pool == nullptr)
	{
		Shared->Read(Hash, path);
		PumpReads();
		return FindReady(Hash);
	}
	InFlight.insert(Hash);
	// The work holds the shared state, never this view model: it may finish after the panel is gone.
	const uint64 submitted = Pool->Submit(
		jobs::EWorkPriority::Normal, CancelGroup,
		[shared = Shared, hash = Hash, path = std::move(path)] { shared->Read(hash, path); });
	if (submitted == 0u)
	{
		InFlight.erase(Hash);
	}
	return nullptr;
}

FString CDataView::FormatSlowCell (const CRegistryView& View, SRecordId Record, const SDataColumn& Column)
{
	SAssetData data;
	if (!View.GetRecord(Record, data))
	{
		return {};
	}
	const STypeLayout* layout = GetLayout(data.Type);
	if (layout == nullptr
		|| std::none_of(
			layout->SlowFields.begin(), layout->SlowFields.end(),
			[&] (const FString& Field) { return EqualKey(Field.View(), Column.Key.View()); }))
	{
		return {};
	}
	const SRecordId owner = View.GetOwner(Record);
	SAssetData ownerData;
	SFileData file;
	if (!View.GetRecord(owner, ownerData))
	{
		return {};
	}
	const std::optional<uint32> fileRow = View.FindFileExact(ownerData.MountPath.View());
	if (!fileRow.has_value() || !View.GetFile(*fileRow, file) || IsZero(file.ContentHash))
	{
		return {};
	}
	// One way to read: a tree from the tree cache by its key. A `.frt` document's is its content hash (parsed from the
	// file on a miss); a CSV table's is MakeCsvTreeKey of the record's stamp and the row's type, the mapped tree the
	// DataTable.Csv importer put there (only the importer, with the table's settings, maps a CSV: a miss asks for the
	// table to be analyzed again, which puts the tree there, and reads once more after that commit).
	const bool bDocument = IsDocumentPath(ownerData.MountPath.View());
	hash::SContentHash hash = file.ContentHash;
	if (!bDocument)
	{
		const std::optional<SStoredFile> stored = FindStoredFile(View, ownerData.MountPath.View());
		const reflect::STypeInfo* rowType = reflect::CTypeRegistry::Get().Get(data.Type);
		if (!Record.IsSubEntry() || !stored.has_value()
			|| stored->Importer != importers::GetCsvTableImporter().GetInfo().Name.View() || rowType == nullptr
			|| !rowType->bBound)
		{
			return {};
		}
		hash = MakeCsvTreeKey(file.ContentHash, stored->AnalyzeStamp, rowType->Schema.SchemaHashDev);
	}
	std::shared_ptr<const reflect::CDataTree> tree = FindDocumentTree(hash, ownerData.MountPath.View(), bDocument);
	if (tree == nullptr && !bDocument && Unreadable.contains(hash))
	{
		auto [miss, bFirst] = CsvMisses.try_emplace(hash);
		if (bFirst)
		{
			miss->second.Revision = ownerData.Revision;
			miss->second.bAwaiting =
				AnalyzeAgain && Shared->Cache.HasStore() && AnalyzeAgain(ownerData.MountPath.View());
		}
		else if (miss->second.Revision != ownerData.Revision)
		{
			// The table was analyzed again since (asked for or not): its tree may be there now.
			miss->second.Revision = ownerData.Revision;
			miss->second.bAwaiting = false;
			Unreadable.erase(hash);
			tree = FindDocumentTree(hash, ownerData.MountPath.View(), false);
		}
		if (tree == nullptr && miss->second.bAwaiting)
		{
			return FString(LoadingText);
		}
	}
	if (tree == nullptr)
	{
		return Unreadable.contains(hash) ? FString("?") : FString(LoadingText);
	}

	// The document as its type's upgraders leave it (most need none; one upgraded document is kept, which serves every
	// row of a table).
	if (!NoUpgrade.contains(hash))
	{
		if (LastUpgraded != nullptr && LastUpgradedHash == hash)
		{
			tree = LastUpgraded;
		}
		else if (const reflect::SUpgradeOptions options { nullptr, ownerData.MountPath.View() };
			reflect::NeedsUpgraders(ownerData.Type, tree->GetRoot(), options))
		{
			reflect::CDataTreeEdit edit(*tree);
			(void)reflect::RunUpgraders(ownerData.Type, edit, options);
			LastUpgraded = std::make_shared<const reflect::CDataTree>(edit.Finish());
			LastUpgradedHash = hash;
			tree = LastUpgraded;
		}
		else
		{
			NoUpgrade.insert(hash);
		}
	}

	// The effective value (§6.5): the C++ defaults < the table's Defaults: < the row; or < the document.
	const reflect::HDataNode root = tree->GetRoot();
	std::vector<reflect::HDataNode> layers;
	if (layout->Defaults.GetRoot().IsValid())
	{
		layers.push_back(layout->Defaults.GetRoot());
	}
	if (Record.IsSubEntry())
	{
		layers.push_back(root.FindChild("Defaults"));
		layers.push_back(root.FindChild("Rows").FindChild(data.Name.View()));
	}
	else
	{
		layers.push_back(root);
	}
	const reflect::CDataTree merged = reflect::MergeLayers(data.Type, layers);
	reflect::HDataNode value;
	const reflect::HDataNode mergedRoot = merged.GetRoot();
	for (uint32 i = 0u; i < mergedRoot.GetCount(); ++i)
	{
		if (EqualKey(mergedRoot.GetKey(i), Column.Key.View()))
		{
			value = mergedRoot.GetValue(i);
			break;
		}
	}
	return MakePreview(value);
}

FString CDataView::FormatCell (const CRegistryView& View, uint32 Row, uint32 ColumnIndex)
{
	if (Row >= Records.size() || ColumnIndex >= Columns.size() || !View.IsValid(Records[Row]))
	{
		return {};
	}
	const SRecordId record = Records[Row];
	const SDataColumn& column = Columns[ColumnIndex];
	switch (column.Kind)
	{
		case EDataColumnKind::System:
		{
			const FString text = FormatColumnValues(View, record, column.Key.View(), Vcs.get());
			return column.Key.View().Equals("$Name") || column.Key.View().Equals("$Path")
					|| column.Key.View().Equals("$Folder")
				? unicode::ToDisplayText(text.View())
				: text;
		}
		case EDataColumnKind::Slow:
		{
			const uint64 key = (static_cast<uint64>(Row) << 16u) | ColumnIndex;
			if (const auto found = SlowCells.find(key); found != SlowCells.end())
			{
				return found->second;
			}
			FString text = FormatSlowCell(View, record, column);
			if (text.View() != LoadingText)
			{
				if (SlowCells.size() >= MaxSlowCells)
				{
					SlowCells.clear();
				}
				SlowCells.emplace(key, text);
			}
			return text;
		}
		case EDataColumnKind::Tag:
		case EDataColumnKind::Hidden: break;
	}

	SAssetData data;
	if (View.GetRecord(record, data) && HasAnyFlags(data.Flags, ERecordFlags::TagsPending))
	{
		if (const STypeLayout* layout = GetLayout(data.Type);
			layout != nullptr
			&& std::any_of(layout->ComputedKeys.begin(), layout->ComputedKeys.end(),
				[&] (const FString& Key) { return EqualKey(Key.View(), column.Key.View()); }))
		{
			return FString(PendingText);   // decision 11: absent until the main-thread step, never a stale value
		}
	}
	FString text;
	bool bFirst = true;
	const SColumnFormat format = GetColumnFormat(View, record, column.Key.View());
	ForEachColumnValue(View, record, column.Key.View(), [&] (const STagValue& Value)
	{
		if (!bFirst)
		{
			text += ", ";
		}
		bFirst = false;
		if (Value.Type == ETagType::AssetRef || Value.Type == ETagType::RowRef)
		{
			// A reference as its target's name ("Table#Row" for a row), which the pivot opens; the id when it names
			// nothing here.
			SAssetData target;
			SAssetData table;
			const std::optional<SRecordId> found = View.Find(SAssetId64 { Value.Bits });
			if (found.has_value() && View.GetRecord(*found, target))
			{
				if (found->IsSubEntry() && View.GetRecord(View.GetOwner(*found), table))
				{
					text += unicode::ToDisplayText(table.Name.View());
					text += '#';
				}
				text += unicode::ToDisplayText(target.Name.View());
				return;
			}
		}
		text += FormatColumnValue(Value, format);
	});
	return text;
}

FString CDataView::FormatCell (uint32 Row, uint32 ColumnIndex)
{
	return FormatCell(*Shown, Row, ColumnIndex);
}

ERecordFlags CDataView::GetRowFlags (const CRegistryView& View, uint32 Row) const
{
	SAssetData data;
	return Row < Records.size() && View.GetRecord(Records[Row], data) ? data.Flags : ERecordFlags::None;
}

std::optional<SRecordId> CDataView::FindReferenceTarget (
	const CRegistryView& View,
	uint32 Row,
	uint32 ColumnIndex) const
{
	if (Row >= Records.size() || ColumnIndex >= Columns.size() || !View.IsValid(Records[Row]))
	{
		return std::nullopt;
	}
	std::optional<SRecordId> target;
	ForEachColumnValue(View, Records[Row], Columns[ColumnIndex].Key.View(), [&] (const STagValue& Value)
	{
		if (!target.has_value() && (Value.Type == ETagType::AssetRef || Value.Type == ETagType::RowRef))
		{
			target = View.Find(SAssetId64 { Value.Bits });
		}
	});
	return target;
}

FString CDataView::MakeOpenQuery (const CRegistryView& View, SRecordId Record)
{
	SAssetData data;
	if (!View.GetRecord(Record, data))
	{
		return {};
	}
	// A row (its label holds no ':', §3.6; an imported sub-asset's does): its table and key.
	SAssetData owner;
	if (Record.IsSubEntry() && !data.Name.View().Contains(':') && View.GetRecord(View.GetOwner(Record), owner))
	{
		return FString::Format(
			"table:{} $Name={}", QuoteQueryValue(owner.MountPath.View()), QuoteQueryValue(data.Name.View()));
	}
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(data.Type);
	const FString path = QuoteQueryValue(data.MountPath.View());
	return info != nullptr
		? FString::Format("type={} $Path={}", QuoteQueryValue(info->Name), path)
		: FString::Format("$Path={}", path);
}

FString CDataView::MakeReferencersQuery (const CRegistryView& View, SRecordId Record)
{
	SAssetData data;
	return View.GetRecord(Record, data) ? FString("ref:") + QuoteQueryValue(data.MountPath.View()) : FString();
}


// ---- Saved views ----


namespace
{
constexpr uint32 SavedViewsFormatVersion = 1u;

void AddText (reflect::CDataTreeBuilder& Builder, FStringView Key, FStringView Text)
{
	Builder.Key(Key, 0u, 0u);
	Builder.Scalar(Text, reflect::EScalarStyle::DoubleQuoted, 0u, 0u);
}

[[nodiscard]] std::optional<FString> ReadText (reflect::HDataNode Map, FStringView Key)
{
	const reflect::HDataNode node = Map.FindChild(Key);
	if (!node.IsValid())
	{
		return FString();
	}
	const std::optional<FStringView> text = node.AsText();
	return text.has_value() ? std::optional<FString>(FString(*text)) : std::nullopt;
}
}


FString EmitSavedViews (std::span<const SDataViewSettings> Views)
{
	reflect::CDataTreeBuilder builder;
	builder.BeginMap(0u, 0u);
	builder.Key("FormatVersion", 0u, 0u);
	FString version;
	version.AppendNumber(SavedViewsFormatVersion);
	builder.Scalar(version.View(), reflect::EScalarStyle::Plain, 0u, 0u);
	builder.Key("Views", 0u, 0u);
	builder.BeginMap(0u, 0u);
	for (const SDataViewSettings& view : Views)
	{
		builder.Key(view.Name.View(), 0u, 0u);
		builder.BeginMap(0u, 0u);
		AddText(builder, "Query", view.Query.View());
		if (!view.Columns.empty())
		{
			builder.Key("Columns", 0u, 0u);
			builder.BeginSequence(0u, 0u);
			for (const FString& column : view.Columns)
			{
				builder.Scalar(column.View(), reflect::EScalarStyle::DoubleQuoted, 0u, 0u);
			}
			builder.End();
		}
		if (!view.Filters.empty())
		{
			builder.Key("Filters", 0u, 0u);
			builder.BeginMap(0u, 0u);
			for (const SDataColumnFilter& filter : view.Filters)
			{
				AddText(builder, filter.Column.View(), filter.Text.View());
			}
			builder.End();
		}
		if (!view.SortColumn.IsEmpty())
		{
			AddText(builder, "Sort", view.SortColumn.View());
			builder.Key("Descending", 0u, 0u);
			builder.Scalar(
				view.bDescending ? FStringView("true") : FStringView("false"), reflect::EScalarStyle::Plain, 0u, 0u);
		}
		builder.End();
	}
	builder.End();
	builder.End();
	reflect::CDataTree tree;
	FString text;
	static constexpr FStringLiteral ViewKeys[] = { "Query", "Columns", "Filters", "Sort", "Descending" };
	static constexpr FStringLiteral RootKeys[] = { "FormatVersion", "Views" };
	const reflect::SEmitRule rules[] = {
		{ "", RootKeys },
		{ "Views", {}, false, true },
		{ "Views.*", ViewKeys },
		{ "Views.*.Columns", {}, true },
		{ "Views.*.Filters", {}, false, true },
	};
	if (!builder.Finish(tree) || !reflect::EmitCanonical(tree, reflect::SEmitPolicy { rules }, text))
	{
		return {};
	}
	return text;
}

bool ParseSavedViews (FStringView Text, std::vector<SDataViewSettings>& Out, FString* OutError)
{
	Out.clear();
	const auto fail = [&] (FStringView Message)
	{
		Out.clear();
		if (OutError != nullptr)
		{
			*OutError = FString(Message);
		}
		return false;
	};
	if (Text.TrimStartAndEnd().IsEmpty())
	{
		return true;
	}
	reflect::CDataTree tree;
	SDiagnostic error;
	if (!reflect::ParseYaml(Text, tree, &error))
	{
		return fail(FString::Format("line {}: {}", error.Line, error.Message).View());
	}
	const reflect::HDataNode root = tree.GetRoot();
	const std::optional<int64> version = root.FindChild("FormatVersion").AsInt64();
	if (!root.IsMap() || version != static_cast<int64>(SavedViewsFormatVersion))
	{
		return fail("not a saved-views file of FormatVersion 1");
	}
	const reflect::HDataNode views = root.FindChild("Views");
	if (views.IsValid() && !views.IsNull() && !views.IsMap())
	{
		return fail("Views is not a map");
	}
	for (uint32 i = 0u; views.IsMap() && i < views.GetCount(); ++i)
	{
		const reflect::HDataNode node = views.GetValue(i);
		if (!node.IsMap())
		{
			return fail(FString::Format("view {} is not a map", views.GetKey(i)).View());
		}
		SDataViewSettings view;
		view.Name = FString(views.GetKey(i));
		const std::optional<FString> query = ReadText(node, "Query");
		const std::optional<FString> sort = ReadText(node, "Sort");
		if (!query || !sort)
		{
			return fail(FString::Format("view {}: Query and Sort are text", view.Name).View());
		}
		view.Query = *query;
		view.SortColumn = *sort;
		if (const reflect::HDataNode descending = node.FindChild("Descending"); descending.IsValid())
		{
			const std::optional<bool> value = descending.AsBool();
			if (!value)
			{
				return fail(FString::Format("view {}: Descending is true or false", view.Name).View());
			}
			view.bDescending = *value;
		}
		const reflect::HDataNode columns = node.FindChild("Columns");
		for (uint32 c = 0u; columns.IsSequence() && c < columns.GetCount(); ++c)
		{
			const std::optional<FStringView> column = columns.GetValue(c).AsText();
			if (!column)
			{
				return fail(FString::Format("view {}: a column is not text", view.Name).View());
			}
			view.Columns.emplace_back(*column);
		}
		const reflect::HDataNode filters = node.FindChild("Filters");
		for (uint32 f = 0u; filters.IsMap() && f < filters.GetCount(); ++f)
		{
			const std::optional<FStringView> filter = filters.GetValue(f).AsText();
			if (!filter)
			{
				return fail(FString::Format("view {}: a filter is not text", view.Name).View());
			}
			view.Filters.push_back(SDataColumnFilter { FString(filters.GetKey(f)), FString(*filter) });
		}
		Out.push_back(std::move(view));
	}
	return true;
}

bool UpsertSavedView (
	FStringView FileText,
	const SDataViewSettings& View,
	FString& OutText,
	std::vector<SDataViewSettings>& OutViews,
	FString* OutError)
{
	OutText.Clear();
	FString error;
	if (!ParseSavedViews(FileText, OutViews, &error))
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format("the saved views are not readable ({}): fix or remove the file first", error);
		}
		return false;
	}
	const auto found = std::find_if(
		OutViews.begin(), OutViews.end(),
		[&] (const SDataViewSettings& Saved) { return Saved.Name.View() == View.Name.View(); });
	if (found != OutViews.end())
	{
		*found = View;
	}
	else
	{
		OutViews.push_back(View);
	}
	OutText = EmitSavedViews(OutViews);
	if (OutText.IsEmpty())
	{
		if (OutError != nullptr)
		{
			*OutError = "the saved views could not be emitted";
		}
		return false;
	}
	return true;
}
}
