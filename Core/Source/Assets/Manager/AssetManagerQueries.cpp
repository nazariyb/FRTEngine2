#include "Assets/Manager/AssetManager.h"

#include <unordered_set>

#include "Asserts.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Catalog/CatalogQuery.h"
#include "Assets/Runtime/SlotTable.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"
#include "Log/Log.h"
#include "Reflect/TypeRegistry.h"


// CAssetManager's directory and metadata calls (AssetManager.h; design §10.2, §10.6, §10.7): primary names, which are the
// catalog's, and runtime queries and tag reads, which are CatalogQuery's over ICatalog::GetView.
namespace frt::assets
{
namespace
{
void AssertMainThread ()
{
	frt_assert(CSlotTable::GetCurrent() == nullptr || CSlotTable::GetCurrent()->IsMainThread());
}

/**
 * Logs a message the first time it comes up: a query runs every frame, and its mistake is one line. Main thread. The set is
 * bounded, since a message may name what a game made up at run time (an id, a player's text); past the bound new messages
 * are dropped after one last line.
 */
void LogErrorOnce (FStringView Message)
{
	constexpr size_t MaxMessages = 1024u;
	static std::unordered_set<uint64> logged;   // hashes
	if (logged.size() > MaxMessages || !logged.insert(hash::Xxh3_64(Message)).second)
	{
		return;
	}
	log::Error(log::Assets, "{}", Message);
	if (logged.size() > MaxMessages)
	{
		log::Error(log::Assets, "{} different runtime query errors: further ones are not logged", MaxMessages);
	}
}

void Report (FStringView Call, const SDiagnostic& Error, SDiagnostic* OutError)
{
	const FString code = Error.Code != 0u ? FString::Format(" {}", FormatDiagnosticCode(Error.Code)) : FString();
	LogErrorOnce(FString::Format("{}:{} {}", Call, code, Error.Message));
	if (OutError != nullptr)
	{
		*OutError = Error;
	}
}

/**
 * Whether the package keeps its paths (Cook.PathLookup), so that a query may name an asset by one. The catalog knows: in dev
 * from the project's rule file, in a package from what was cooked. It has no question for it yet, so this says the default.
 */
[[nodiscard]] bool HasPathLookup (const ICatalog& /*Catalog*/) noexcept
{
	return true;
}

// The catalog's view, with one line while the registry's first scan still runs: the answer is over what is known so far.
[[nodiscard]] const SCatalogView& GetQueryView (const ICatalog& Catalog)
{
	static bool bLoggedEarly = false;
	if (!bLoggedEarly && !Catalog.IsInitialScanComplete())
	{
		bLoggedEarly = true;
		log::Warning(log::Assets, "a runtime query ran before the initial scan was complete: it sees the assets known so far");
	}
	return *Catalog.GetView();
}

template <typename TOut>
uint32 RunQuery (FStringView Call, const ICatalog& Catalog, const SAssetQuery& Query, std::vector<TOut>& Out, SDiagnostic* OutError)
{
	AssertMainThread();
	Out.clear();
	SDiagnostic error;
	if (!RunCatalogQuery(GetQueryView(Catalog), Catalog, Query, Out, error, HasPathLookup(Catalog)))
	{
		Report(Call, error, OutError);
		return 0u;
	}
	if (OutError != nullptr)
	{
		*OutError = SDiagnostic {};
	}
	return static_cast<uint32>(Out.size());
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

uint32 CAssetManager::Query (const SAssetQuery& Query, std::vector<SAssetId64>& Out, SDiagnostic* OutError) const
{
	return RunQuery("Query", GetCatalog(), Query, Out, OutError);
}

uint32 CAssetManager::QueryRows (const SAssetQuery& Query, std::vector<SRowKey>& Out, SDiagnostic* OutError) const
{
	return RunQuery("QueryRows", GetCatalog(), Query, Out, OutError);
}

bool CAssetManager::GetTagValue (SAssetId64 Id, FStringView TypeName, FStringView Key, STagValue& Out) const
{
	AssertMainThread();
	SDiagnostic error;
	if (ReadCatalogTag(GetQueryView(GetCatalog()), GetCatalog(), Id, reflect::CTypeRegistry::Get().Find(TypeName).Type, Key, Out, error))
	{
		return true;
	}
	if (error.Code != 0u)
	{
		Report("GetTag", error, nullptr);
	}
	return false;
}
}
