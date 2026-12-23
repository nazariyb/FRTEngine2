#include "Assets/Manager/AssetManager.h"

#include "Asserts.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Runtime/SlotTable.h"
#include "Log/Log.h"


// CAssetManager's directory and metadata calls (AssetManager.h; design §10.2, §10.6, §10.7): primary names, which are the
// catalog's, and runtime queries and tag reads over ICatalog::GetView, which are not built yet.
namespace frt::assets
{
namespace
{
void AssertMainThread ()
{
	frt_assert(CSlotTable::GetCurrent() == nullptr || CSlotTable::GetCurrent()->IsMainThread());
}
}


std::optional<SAssetId64> CAssetManager::Resolve (const SPrimaryAssetId& Id) const
{
	AssertMainThread();
	return Id.IsValid() ? GetCatalog().ResolvePrimary(GetPrimaryAliasName(Id.AliasId), Id.Name) : std::nullopt;
}

void CAssetManager::GetPrimaryAssetIds (FStringView Alias, std::vector<SPrimaryAssetId>& Out) const
{
	AssertMainThread();
	Out.clear();
	const std::optional<uint32> alias = FindPrimaryAlias(Alias);
	if (!alias.has_value())
	{
		return;
	}
	GetCatalog().ForEachPrimary(Alias, [&] (FStringView Name, SAssetId64)
	{
		Out.push_back(SPrimaryAssetId { *alias, FString(Name) });
	});
}

uint32 CAssetManager::Query (const SAssetQuery& Query, std::vector<SAssetId64>& Out, SDiagnostic* /*OutError*/) const
{
	AssertMainThread();
	Out.clear();
	log::Error(log::Assets, "Query({}): runtime queries are not built yet", Query.Describe());
	return 0u;
}

uint32 CAssetManager::QueryRows (const SAssetQuery& Query, std::vector<SRowKey>& Out, SDiagnostic* /*OutError*/) const
{
	AssertMainThread();
	Out.clear();
	log::Error(log::Assets, "QueryRows({}): runtime queries are not built yet", Query.Describe());
	return 0u;
}

bool CAssetManager::GetTagValue (SAssetId64 Id, FStringView TypeName, FStringView Key, STagValue& /*Out*/) const
{
	AssertMainThread();
	log::Error(log::Assets, "GetTag({:016x}, {}.{}): runtime tag reads are not built yet", Id.Value, TypeName, Key);
	return false;
}
}
