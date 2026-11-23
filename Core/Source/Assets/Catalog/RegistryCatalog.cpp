#include "Assets/Catalog/RegistryCatalog.h"

#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Asserts.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Functional/MulticastDelegate.h"
#include "Platform/Timestamp.h"
#include "Reflect/TypeRegistry.h"


// CRegistryCatalog (RegistryCatalog.h): the registry's live view read as an ICatalog.
namespace frt::assets
{
namespace
{
[[nodiscard]] double NowSeconds () noexcept
{
	return platform::TimestampToSeconds(platform::ReadTimestamp());
}
}

struct CRegistryCatalog::SImpl
{
	CAssetRegistry& Registry;
	SDelegateHandle Subscription;

	// Alias id64 -> canonical id64, built from the view at AliasRevision (ResolveAlias's misses).
	mutable std::unordered_map<uint64, uint64> Aliases;
	mutable uint64 AliasRevision = ~0ull;

	// DrainChanged's ids, each once, in the order the change sets named them.
	std::vector<uint64> Changed;
	std::unordered_set<uint64> ChangedSet;
	bool bRefreshAll = false;

	explicit SImpl (CAssetRegistry& InRegistry)
		: Registry(InRegistry)
	{}

	[[nodiscard]] const CRegistryView& View () const noexcept { return Registry.Live(); }

	[[nodiscard]] SAssetId64 IdOf (SRecordId Record) const
	{
		SAssetData data;
		return Record.IsValid() && View().GetRecord(Record, data) ? data.Id64 : SAssetId64 {};
	}

	void Note (uint64 Id)
	{
		if (Id != 0u && ChangedSet.insert(Id).second)
		{
			Changed.push_back(Id);
		}
	}

	// A changed asset record and its sub-entries (a removed record's sub-entries are gone with it: its own id only).
	void NoteRecord (const SAssetId& Id)
	{
		Note(MakeAssetId64(Id).Value);
		const CRegistryView& view = View();
		if (const std::optional<SRecordId> record = view.Find(Id); record && !record->IsSubEntry())
		{
			view.ForEachSubEntry(*record, [&] (SRecordId Sub) { Note(IdOf(Sub).Value); });
		}
	}

	void OnChanged (const SAssetChangeSet& Set)
	{
		bRefreshAll = bRefreshAll || Set.bRefreshAll;
		for (const std::vector<SAssetChange>* list : { &Set.Added, &Set.Modified, &Set.Moved, &Set.Removed })
		{
			for (const SAssetChange& change : *list)
			{
				NoteRecord(change.Id);
			}
		}
	}

	void RebuildAliases () const
	{
		const CRegistryView& view = View();
		AliasRevision = view.GetRevision();
		Aliases.clear();
		view.ForEachRecord([&] (SRecordId Record)
		{
			view.ForEachAlias(Record, [&] (const SAssetId& Alias)
			{
				// The view's own alias lookup picks the record (and sub-entry) the alias resolves to now.
				const std::optional<SRecordId> target = view.Find(Alias);
				const SAssetId64 canonical = target ? IdOf(*target) : SAssetId64 {};
				if (!canonical.IsValid())
				{
					return;
				}
				Aliases.emplace(MakeAssetId64(Alias).Value, canonical.Value);
				if (Alias.SubId != 0u || target->IsSubEntry())
				{
					return;
				}
				// A whole-GUID alias (a consolidated asset): {Alias.Guid, s} is the record's sub-entry s.
				view.ForEachSubEntry(*target, [&] (SRecordId Sub)
				{
					SAssetData sub;
					if (view.GetRecord(Sub, sub))
					{
						Aliases.emplace(MakeAssetId64(SAssetId { Alias.Guid, sub.Id.SubId }).Value, sub.Id64.Value);
					}
				});
			});
		});
	}
};


CRegistryCatalog::CRegistryCatalog (CAssetRegistry& Registry)
	: Impl(std::make_unique<SImpl>(Registry))
{
	Impl->Subscription = Registry.OnAssetsChanged().Add([impl = Impl.get()] (const SAssetChangeSet& Set) { impl->OnChanged(Set); });
}

CRegistryCatalog::~CRegistryCatalog ()
{
	(void)Impl->Registry.OnAssetsChanged().Remove(Impl->Subscription);
}

SAssetId64 CRegistryCatalog::ResolveAlias (SAssetId64 Id) const
{
	if (!Id.IsValid())
	{
		return {};
	}
	const CRegistryView& view = Impl->View();
	if (view.Find(Id).has_value())
	{
		return Id;   // canonical
	}
	if (Impl->AliasRevision != view.GetRevision())
	{
		Impl->RebuildAliases();
	}
	const auto it = Impl->Aliases.find(Id.Value);
	return it != Impl->Aliases.end() ? SAssetId64 { it->second } : SAssetId64 {};
}

std::optional<SCatalogEntry> CRegistryCatalog::Find (SAssetId64 Id) const
{
	const CRegistryView& view = Impl->View();
	const std::optional<SRecordId> record = view.Find(Id);
	SAssetData data;
	if (!record || !view.GetRecord(*record, data))
	{
		return std::nullopt;
	}
	SCatalogEntry entry;
	entry.AssetType = data.AssetType;
	entry.Type = data.Type;
	entry.Index = record->Value;
	if (data.AssetType == EAssetTypeIndex::DataTable && !record->IsSubEntry())
	{
		// The first row's type, as the build service keys a table (an empty table has none).
		view.ForEachSubEntry(*record, [&] (SRecordId Sub)
		{
			SAssetData sub;
			if (entry.RowType == reflect::InvalidTypeId && view.GetRecord(Sub, sub))
			{
				entry.RowType = sub.Type;
			}
		});
	}
	return entry;
}

void CRegistryCatalog::ForEachHardDependency (SAssetId64 Id, TFunctionRef<void (SAssetId64 Target, bool bRow)> Visit) const
{
	const CRegistryView& view = Impl->View();
	const std::optional<SRecordId> record = view.Find(Id);
	if (!record)
	{
		return;
	}
	std::vector<uint64> visited;
	view.ForEachDependency(*record, EDepFlags::Hard, EDepFlags::EditorOnly | EDepFlags::Build, [&] (const SDependencyView& Edge)
	{
		if (!Edge.To.IsValid())
		{
			return;   // unresolved, ambiguous or a companion: nothing to load
		}
		const bool bRow = (Edge.Flags & EDepFlags::Row) == EDepFlags::Row;
		const SRecordId target = bRow ? view.GetOwner(Edge.To) : Edge.To;
		const SAssetId64 targetId = Impl->IdOf(target);
		if (!targetId.IsValid() || targetId == Id || std::find(visited.begin(), visited.end(), targetId.Value) != visited.end())
		{
			return;
		}
		visited.push_back(targetId.Value);
		Visit(targetId, bRow);
	});
}

std::optional<SAssetId64> CRegistryCatalog::ResolvePath (FStringView MountPath) const
{
	const std::optional<SRecordId> record = Impl->View().FindByPath(MountPath);
	const SAssetId64 id = record ? Impl->IdOf(*record) : SAssetId64 {};
	return id.IsValid() ? std::optional<SAssetId64>(id) : std::nullopt;
}

std::optional<SAssetId64> CRegistryCatalog::ResolvePrimary (FStringView Alias, FStringView Name) const
{
	const std::optional<SRecordId> record = Impl->View().FindPrimary(Alias, Name);
	const SAssetId64 id = record ? Impl->IdOf(*record) : SAssetId64 {};
	return id.IsValid() ? std::optional<SAssetId64>(id) : std::nullopt;
}

std::optional<SAssetId64> CRegistryCatalog::ResolveRow (SAssetId64 Table, FStringView RowKey) const
{
	const CRegistryView& view = Impl->View();
	const std::optional<SRecordId> table = view.Find(ResolveAlias(Table));
	const std::optional<SRecordId> row = table ? view.FindRow(*table, RowKey) : std::nullopt;
	const SAssetId64 id = row ? Impl->IdOf(*row) : SAssetId64 {};
	return id.IsValid() ? std::optional<SAssetId64>(id) : std::nullopt;
}

void CRegistryCatalog::GetDebugName (SAssetId64 Id, FString& Out) const
{
	const CRegistryView& view = Impl->View();
	const std::optional<SRecordId> record = view.Find(Id);
	SAssetData data;
	if (!record || !view.GetRecord(*record, data))
	{
		Out += FString::Format("{:016x}", Id.Value);
		return;
	}
	// Data the way people name it ("Blank.SceneData:BlankScene", "DataTable:BlankShapes"), files by their mount path.
	if (data.AssetType == EAssetTypeIndex::DataTable && !record->IsSubEntry())
	{
		Out += FString::Format("DataTable:{}", data.Name);
		return;
	}
	if (data.AssetType == EAssetTypeIndex::DataAsset && data.Type != reflect::InvalidTypeId)
	{
		if (const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(data.Type))
		{
			Out += FString::Format("{}:{}", info->Name, data.Name);
			return;
		}
	}
	Out += data.MountPath;
}

bool CRegistryCatalog::IsInitialScanComplete () const
{
	// After Quiesce the scan state never moves (AssetRegistry.h): what still waits for it would wait for good.
	return Impl->Registry.IsInitialScanComplete() || Impl->Registry.IsQuiesced();
}

void CRegistryCatalog::Tick (EPumpScope Scope)
{
	if (Scope == EPumpScope::Wait)
	{
		Impl->Registry.PumpUnbounded();
	}
	else
	{
		Impl->Registry.Pump();
	}
}

double CRegistryCatalog::GetNextDeadline () const
{
	const double seconds = Impl->Registry.GetSecondsToNextPump();
	return seconds < 0.0 ? -1.0 : NowSeconds() + seconds;
}

void CRegistryCatalog::DrainChanged (TFunctionRef<void (SAssetId64 Id)> Visit)
{
	if (Impl->bRefreshAll)
	{
		// The ring could not list the changes: every record may have changed.
		Impl->bRefreshAll = false;
		const CRegistryView& view = Impl->View();
		view.ForEachRecord([&] (SRecordId Record)
		{
			Impl->Note(Impl->IdOf(Record).Value);
			view.ForEachSubEntry(Record, [&] (SRecordId Sub) { Impl->Note(Impl->IdOf(Sub).Value); });
		});
	}
	std::vector<uint64> changed;
	changed.swap(Impl->Changed);
	Impl->ChangedSet.clear();
	for (const uint64 id : changed)
	{
		Visit(SAssetId64 { id });
	}
}

CAssetRegistry& CRegistryCatalog::GetRegistry () const noexcept
{
	return Impl->Registry;
}
}
