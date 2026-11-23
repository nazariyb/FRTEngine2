#include "Assets/Manager/AssetManager.h"

#include <cstring>
#include <unordered_set>

#include "Asserts.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/RawType.h"
#include "BuildConfig.h"
#include "Log/Log.h"


// CAssetManager (AssetManager.h; M6 decisions 4, 5, 50, 52; piece K6): the front door over the stage's catalog and
// streamable manager. It keeps no index: a GUID constant is its id, every text resolves through ICatalog.
namespace frt::assets
{
struct CAssetManager::SImpl
{
	SAssetManagerDesc Desc;
	// The (GUID, path hint) pairs checked (dev builds, decision 5): each once while the manager lives.
	mutable std::unordered_set<FString> CheckedHints;

	[[nodiscard]] const ICatalog& Catalog () const noexcept { return *Desc.Catalog; }

	/**
	 * Decision 5: a GUID constant's path hint is checked once, in dev builds, once the catalog knows every path (its
	 * initial scan complete): a hint that resolves to nothing or to another asset logs one `[assets]` line. A hint is only
	 * a hint - the GUID wins either way, and REF010 (the source scanner's, M11) is not this.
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
		log::Warning(log::Assets, "FRT_ASSET(\"{}\", \"{}\"): the path hint is stale - {}", Ref.Guid.ToString(), Ref.Path,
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
};


CAssetManager::CAssetManager (const SAssetManagerDesc& Desc)
	: Impl(std::make_unique<SImpl>())
{
	frt_assert(Desc.Catalog != nullptr && Desc.Streamable != nullptr);
	Impl->Desc = Desc;
}

CAssetManager::~CAssetManager () = default;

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
	if (table == nullptr || !table->IsLive(slot) || !detail::IsReady(slot) || table->GetAssetType(slot) != EAssetTypeIndex::Raw)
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
	if (Ref.Path.IsEmpty())
	{
		return {};
	}
	if (const std::optional<SAssetId64> id = Impl->Catalog().ResolvePath(Ref.Path))
	{
		return manager.LoadNowSlot(*id, Where);
	}
	// A path the catalog does not hold yet: one request by path (decision 52), which waits Queued for the initial scan to
	// commit it - or fails once as unknown after the scan - as CLoadSet::Preload's path-only constants do.
	CStreamableManager::SImpl& impl = CStreamableManager::SImpl::Of(manager);
	frt_assert(impl.IsMainThread());
	++impl.Totals.LoadNowTotal;
	impl.AccountSyncLoad(Where);
	SRequestEntry entry;
	entry.Path = Ref.Path;
	CStreamableHandle handle = impl.MakeRequest(std::span<const SRequestEntry>(&entry, 1u), ELoadPriority::High, Where.file_name(), Where.line(), 0u);
	(void)handle.WaitUntilComplete();
	return handle.GetSlot(0u);
}

HAsset CAssetManager::LoadNowSlot (FStringView Text, std::source_location Where)
{
	const std::optional<SAssetId64> id = Resolve(Text);
	return id.has_value() ? Impl->Desc.Streamable->LoadNowSlot(*id, Where) : HAsset {};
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
	return Impl->Desc.Streamable->IsIdle() && (Impl->Desc.IsPipelineIdle == nullptr || Impl->Desc.IsPipelineIdle(Impl->Desc.PipelineUser));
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
