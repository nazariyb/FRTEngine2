#include "Assets/Manager/AssetManager.h"

#include <cstring>
#include <unordered_set>
#include <vector>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/RawType.h"
#include "BuildConfig.h"
#include "Diagnostics/Diagnostics.h"
#include "Log/Log.h"


// CAssetManager (AssetManager.h; M6 decisions 4, 5, 50, 52; piece K6): the front door over the stage's catalog and
// streamable manager. It keeps no index: a GUID constant is its id, every text resolves through ICatalog.
namespace frt::assets
{
struct CAssetManager::SImpl
{
	SAssetManagerDesc Desc;
	// This manager, null once it is gone: a query's request asks it when it resolves, which may be later.
	std::shared_ptr<const CAssetManager*> Self;
	// The (GUID, path hint) pairs checked (dev builds, decision 5): each once while the manager lives.
	mutable std::unordered_set<FString> CheckedHints;

	[[nodiscard]] const ICatalog& Catalog () const noexcept { return *Desc.Catalog; }

	/**
	 * Decision 5: a GUID constant's path hint is checked once, in dev builds, once the catalog knows every path (its
	 * initial scan complete): a hint that resolves to nothing or to another asset logs one `[assets]` line. A hint is only
	 * a hint - the GUID wins either way, and REF006 and REF010 (the source scanner's, Meta/CodeUses.h) are
	 * not this.
	 */
	void CheckHint (const SAssetRefConst& Ref, SAssetId64 Id) const
	{
#if FRT_WITH_DEV_TOOLS
		if (Ref.Path.IsEmpty() || !Catalog().IsInitialScanComplete()
			|| !CheckedHints.insert(FString::Format("{}{}", Ref.Guid.ToString(), Ref.Path)).second)
		{
			return;
		}
		const std::optional<SAssetId64> byPath = Catalog().ResolvePath(Ref.Path);
		const SAssetId64 canonical = Catalog().ResolveAlias(Id);
		if (byPath.has_value() && (*byPath == Id || *byPath == canonical))
		{
			return;
		}
		FString actual;
		if (canonical.IsValid())
		{
			Catalog().GetDebugName(canonical, actual);
		}
		log::Warning(
			log::Assets, "FRT_ASSET(\"{}\", \"{}\"): the path hint is stale - {}", Ref.Guid.ToString(), Ref.Path,
			canonical.IsValid() ? FString::Format("the asset is {}", actual) : FString("no asset has that GUID"));
#else
		(void)Ref;
		(void)Id;
#endif
	}

	// The id of a constant: a GUID's with no lookup (its hint checked), a path's through the catalog's path index.
	[[nodiscard]] std::optional<SAssetId64> Resolve (const SAssetRefConst& Ref) const
	{
		if (Ref.HasGuid())
		{
			const SAssetId64 id = GetIdOf(Ref);
			CheckHint(Ref, id);
			return id;
		}
		if (Ref.Path.IsEmpty())
		{
			return std::nullopt;
		}
		return Catalog().ResolvePath(Ref.Path);
	}

	/**
	 * LoadNow of a mount path (an optional "#label"), from a path-only constant or text: the id when the catalog holds the
	 * path, else one request by path (decision 52), which waits Queued for the initial scan to commit it - or fails once as
	 * unknown after the scan (LOAD001, LOAD003 over a cooked catalog), as CLoadSet::Preload's path-only constants do.
	 */
	HAsset LoadNowByPath (FStringView Path, std::source_location Where)
	{
		CStreamableManager& manager = *Desc.Streamable;
		if (const std::optional<SAssetId64> id = Catalog().ResolvePath(Path))
		{
			return manager.LoadNowSlot(*id, Where);
		}
		CStreamableManager::SImpl& impl = CStreamableManager::SImpl::Of(manager);
		frt_assert(impl.IsMainThread());
		++impl.Totals.LoadNowTotal;
		impl.AccountSyncLoad(Where);
		SRequestEntry entry;
		entry.Path = Path;
		CStreamableHandle handle = impl.MakeRequest(
			std::span<const SRequestEntry>(&entry, 1u), ELoadPriority::High, Where.file_name(), Where.line(), 0u);
		const std::pair<uint32, uint32> request = CStreamableManager::SImpl::KeyOf(handle);
		(void)impl.WaitForRequests(std::span<const std::pair<uint32, uint32>>(&request, 1u), -1.0);   // counted above
		return handle.GetSlot(0u);
	}

	// The names LoadNow was asked for that named nothing once the catalog knew every name: each said once.
	std::unordered_set<FString> UnknownNames;

	void ReportUnknownName (FStringView Text)
	{
		if (!UnknownNames.insert(FString(Text)).second)
		{
			return;
		}
		// LOAD001 in dev (a build provider), LOAD003 over a cooked catalog, as for an unknown id (decision 52, §13.4).
		const bool bDev = CStreamableManager::SImpl::Of(*Desc.Streamable).Provider != nullptr;
		log::Error(
			log::Assets, "{} LoadNow(\"{}\"): the name names no asset the catalog holds",
			FormatDiagnosticCode(bDev ? Load001 : Load003), Text);
	}

	// One request for primary assets and bundles of theirs; the streamable manager reads the bundles when it resolves the request.
	CStreamableHandle LoadRoots (
		std::vector<SRequestRoot> Roots,
		std::initializer_list<FStringView> Bundles,
		ELoadPriority Priority,
		const std::source_location& Where)
	{
		SRequestPart part;
		part.Roots = std::move(Roots);
		part.Bundles =
			CStreamableManager::SImpl::CopyBundleNames(std::span<const FStringView>(Bundles.begin(), Bundles.size()));
		return CStreamableManager::SImpl::Of(*Desc.Streamable)
			.MakeBundleRequest(std::move(part), false, Priority, Where.file_name(), Where.line());
	}
};


CAssetManager::CAssetManager (const SAssetManagerDesc& Desc)
	: Impl(std::make_unique<SImpl>())
{
	frt_assert(Desc.Catalog != nullptr && Desc.Streamable != nullptr);
	Impl->Desc = Desc;
	Impl->Self = std::make_shared<const CAssetManager*>(this);
}

CAssetManager::~CAssetManager ()
{
	*Impl->Self = nullptr;
}

std::optional<SAssetId64> CAssetManager::Resolve (SAssetRefConst Ref) const
{
	return Impl->Resolve(Ref);
}

std::optional<SAssetId64> CAssetManager::Resolve (FStringView Text) const
{
	// The three text forms of §4.4: a mount path with an optional "#label" (the catalog takes "path#key"), "Alias:Name",
	// and "DataTable:Name#Row" - a primary name, then a row of that table.
	if (Text.IsEmpty())
	{
		return std::nullopt;
	}
	const ICatalog& catalog = Impl->Catalog();
	if (Text.StartsWith('/'))
	{
		return catalog.ResolvePath(Text);
	}
	const SStringSplit alias = Text.SplitFirst(':');
	if (!alias || alias.Left.IsEmpty() || alias.Right.IsEmpty())
	{
		return std::nullopt;
	}
	const SStringSplit row = alias.Right.SplitFirst('#');
	if (!row)
	{
		return catalog.ResolvePrimary(alias.Left, alias.Right);
	}
	if (row.Left.IsEmpty() || row.Right.IsEmpty())
	{
		return std::nullopt;
	}
	const std::optional<SAssetId64> table = catalog.ResolvePrimary(alias.Left, row.Left);
	return table.has_value() ? catalog.ResolveRow(*table, row.Right) : std::nullopt;
}

bool CAssetManager::ReadRaw (SAssetRefConst Ref, std::vector<uint8>& Out, std::source_location Where)
{
	Out.clear();
	const HAsset slot = LoadNowSlot(Ref, Where);
	const CSlotTable* table = CSlotTable::GetCurrent();
	if (table == nullptr || !table->IsLive(slot) || !detail::IsReady(slot)
		|| table->GetAssetType(slot) != EAssetTypeIndex::Raw)
	{
		return false;
	}
	// LoadNow holds the slot until the next full Pump, which drops it to the soft cache: the bytes are copied now, so the
	// caller holds no reference and a reload of the asset never moves memory it uses.
	const auto* payload = static_cast<const SRawPayload*>(detail::GetPayload(slot));
	if (payload == nullptr)
	{
		return false;
	}
	Out.assign(payload->Bytes.begin(), payload->Bytes.end());
	return true;
}

HAsset CAssetManager::LoadNowSlot (SAssetRefConst Ref, std::source_location Where)
{
	CStreamableManager& manager = *Impl->Desc.Streamable;
	if (Ref.HasGuid())
	{
		const SAssetId64 id = GetIdOf(Ref);
		Impl->CheckHint(Ref, id);
		return manager.LoadNowSlot(id, Where);
	}
	return Ref.Path.IsEmpty() ? HAsset {} : Impl->LoadNowByPath(Ref.Path, Where);
}

HAsset CAssetManager::LoadNowSlot (FStringView Text, std::source_location Where)
{
	// Decision 52 for text: a LoadNow never fails for timing. A mount path waits for its own record (a request by path).
	if (Text.StartsWith('/'))
	{
		return Impl->LoadNowByPath(Text, Where);
	}
	// "Alias:Name" and "DataTable:Name#Row" have no request form, and the catalog knows names only once its initial scan is
	// complete: the wait is for the scan (a Wait-scope round commits the registry's deltas whole, as LoadNow's own wait).
	CStreamableManager& manager = *Impl->Desc.Streamable;
	if (!manager.IsInitialScanComplete())
	{
		(void)manager.PumpUntil([&] { return manager.IsInitialScanComplete(); }, -1.0, EPumpScope::Wait);
	}
	if (const std::optional<SAssetId64> id = Resolve(Text))
	{
		return manager.LoadNowSlot(*id, Where);
	}
	if (manager.IsInitialScanComplete())
	{
		Impl->ReportUnknownName(Text);
	}
	return {};
}

HAsset CAssetManager::TryGetSlot (SAssetRefConst Ref) const
{
	const std::optional<SAssetId64> id = Impl->Resolve(Ref);
	if (!id.has_value())
	{
		return {};
	}
	// The slot table maps canonical ids (decision 22): a consolidated GUID's constant finds its asset's slot.
	const SAssetId64 canonical = Impl->Catalog().ResolveAlias(*id);
	return detail::FindResident(canonical.IsValid() ? canonical : *id);
}

HAsset CAssetManager::TryGetSlot (const SPrimaryAssetId& Id) const
{
	const std::optional<SAssetId64> id = Resolve(Id);   // a name resolves to a canonical id
	return id.has_value() ? detail::FindResident(*id) : HAsset {};
}

CStreamableHandle CAssetManager::LoadPrimary (
	const SPrimaryAssetId& Id,
	std::initializer_list<FStringView> Bundles,
	ELoadPriority Priority,
	std::source_location Where)
{
	return Impl->LoadRoots({ SRequestRoot { SAssetId64 {}, Id } }, Bundles, Priority, Where);
}

CStreamableHandle CAssetManager::LoadPrimary (
	SAssetId64 Id,
	std::initializer_list<FStringView> Bundles,
	ELoadPriority Priority,
	std::source_location Where)
{
	return Impl->LoadRoots({ SRequestRoot { Id, {} } }, Bundles, Priority, Where);
}

CStreamableHandle CAssetManager::LoadPrimaries (
	std::span<const SAssetId64> Ids,
	std::initializer_list<FStringView> Bundles,
	ELoadPriority Priority,
	std::source_location Where)
{
	std::vector<SRequestRoot> roots;
	roots.reserve(Ids.size());
	for (const SAssetId64 id : Ids)
	{
		roots.push_back(SRequestRoot { id, {} });
	}
	return Impl->LoadRoots(std::move(roots), Bundles, Priority, Where);
}

CStreamableHandle CAssetManager::LoadByQuery (
	const SAssetQuery& Query,
	ELoadPriority Priority,
	std::source_location Where)
{
	SRequestPart part;
	part.Query = std::make_shared<FRequestQuery>([self = Impl->Self, query = Query] (std::vector<SAssetId64>& Out)
	{
		const CAssetManager* const manager = *self;
		if (manager == nullptr)
		{
			log::Error(log::Assets, "LoadByQuery({}): the asset manager it was asked of is gone", query.Describe());
			return false;
		}
		SDiagnostic error;
		(void)manager->Query(query, Out, &error);   // which logs why a query does not compile
		return error.Code == 0u && error.Message.IsEmpty();
	});
	return CStreamableManager::SImpl::Of(*Impl->Desc.Streamable)
		.MakeBundleRequest(std::move(part), true, Priority, Where.file_name(), Where.line());
}

CStreamableHandle CAssetManager::LoadRows (
	std::span<const SRowKey> Rows,
	ELoadPriority Priority,
	std::source_location Where)
{
	// A row lives in its table: a plain request for the tables.
	std::vector<SAssetId64> tables;
	std::unordered_set<uint64> seen;
	for (const SRowKey& row : Rows)
	{
		if (!row.IsNull() && seen.insert(row.Table.Value).second)
		{
			tables.push_back(row.Table);
		}
	}
	return Impl->Desc.Streamable->Request(tables, Priority, Where);
}

void CAssetManager::ChangeBundles (
	CStreamableHandle& Request,
	std::initializer_list<FStringView> Add,
	std::initializer_list<FStringView> Remove)
{
	const char* const why = CStreamableManager::SImpl::Of(*Impl->Desc.Streamable).ChangeRequestBundles(
		Request, std::span<const FStringView>(Add.begin(), Add.size()),
		std::span<const FStringView>(Remove.begin(), Remove.size()));
	if (why != nullptr)
	{
		const FStringView place = Request.GetDebugName();
		log::Error(
			log::Assets, "ChangeBundles{}{}: {}, so nothing changes", place.IsEmpty() ? "" : " of the request from ",
			place, why);
	}
}

CStreamableManager& CAssetManager::GetStreamableManager ()
{
	return *Impl->Desc.Streamable;
}

const ICatalog& CAssetManager::GetCatalog () const
{
	return *Impl->Desc.Catalog;
}

bool CAssetManager::IsIdle () const
{
	// §8.10: the manager has nothing queued, building, reading, decoding, unpublished or reloading, and - in dev - the
	// registry's initial scan is done (or the registry is quiesced) and the watcher has told everything.
	return Impl->Desc.Streamable->IsIdle()
		&& (Impl->Desc.IsPipelineIdle == nullptr || Impl->Desc.IsPipelineIdle(Impl->Desc.PipelineUser));
}

void CAssetManager::DumpLoaded (FString& Out) const
{
	Impl->Desc.Streamable->DumpLoaded(Out);
}

void CAssetManager::ExplainResidency (SAssetId64 Id, FString& Out) const
{
	Impl->Desc.Streamable->ExplainResidency(Id, Out);
}
}
