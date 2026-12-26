#include "Assets/Catalog/DevCatalogView.h"

#include <optional>
#include <vector>

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/CatalogQuery.h"
#include "Assets/Catalog/CatalogViewBuilder.h"
#include "Assets/Cook/CookMembers.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Targets.h"
#include "Hash/StableHash.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
struct CDevCatalogView::SImpl
{
	explicit SImpl (const CAssetRegistry& InRegistry) noexcept
		: Registry(InRegistry)
	{}

	const CAssetRegistry& Registry;
	SCatalogViewData Data;
	SCookedKeys Keys;
	std::optional<CStoredCookRules> CookRules;   // null until the first build
	uint64 Revision = 0u;                        // the registry's that Data is of
	uint64 RuleFiles = 0u;
	uint32 TypeGeneration = 0u;   // the type registry's: a type may register with no commit
	bool bScanComplete = false;
	uint32 WholeBuilds = 0u;

	// Every rule file the registry evaluated its records with, and what each says.
	[[nodiscard]] static uint64 HashRuleFiles (const CRegistryView& View)
	{
		FString text;
		View.ForEachRuleFile([&] (uint32 Row)
		{
			SRuleFileData file;
			if (View.GetRuleFile(Row, file))
			{
				text.AppendFormat(
					"{}\x1F{}\x1F{:016x}\n", static_cast<uint32>(file.Mount), file.FolderMountPath, file.RulesHash);
			}
		});
		return hash::Xxh3_64(text.View());
	}

	void Update ()
	{
		const CRegistryView& view = Registry.Live();
		const uint32 typeGeneration = reflect::CTypeRegistry::Get().GetGeneration();
		if (CookRules && Revision == view.GetRevision() && TypeGeneration == typeGeneration
			&& bScanComplete == Registry.IsInitialScanComplete())
		{
			return;
		}
		const uint64 ruleFiles = HashRuleFiles(view);
		SCookedKeys keys = MakeCookedKeys(Registry.GetRules().GetCookedTags());
		std::vector<SAssetId64> changed;
		const bool bWhole = !CookRules || bScanComplete != Registry.IsInitialScanComplete() || ruleFiles != RuleFiles
			|| keys != Keys
			|| !Registry.ForEachChangeSince(
				Revision, [&] (const SRecordChange& Change) { changed.push_back(MakeAssetId64(Change.Id)); });
		if (bWhole)
		{
			CookRules.reset();
			CookRules.emplace(Registry.GetRules(), GetCurrentTarget());
			Keys = std::move(keys);
			CCookMembers members(view, *CookRules, false);
			BuildCatalogView(view, members, Keys, Data);
			++WholeBuilds;
		}
		else
		{
			CookRules->TakeEditedMetas(view, changed);
			CCookMembers members(view, *CookRules, false);
			UpdateCatalogView(view, members, Keys, changed, Data);
		}
		Revision = view.GetRevision();
		RuleFiles = ruleFiles;
		TypeGeneration = typeGeneration;
		bScanComplete = Registry.IsInitialScanComplete();
	}
};


CDevCatalogView::CDevCatalogView (const CAssetRegistry& Registry)
	: Impl(std::make_unique<SImpl>(Registry))
{}

CDevCatalogView::~CDevCatalogView () = default;

const SCatalogView* CDevCatalogView::GetView () const
{
	Impl->Update();
	return &Impl->Data.View;
}

bool CDevCatalogView::IsShipped (SRecordId Record) const
{
	const CRegistryView& view = Impl->Registry.Live();
	SAssetData data;
	if (!view.GetRecord(Record, data))
	{
		return false;
	}
	const SCatalogView& shipped = *GetView();
	const SCatalogTable* table = FindCatalogTypeTable(shipped, data.Type);
	if (table != nullptr && FindCatalogRow(*table, data.Id64.Value))
	{
		return true;
	}
	// A table's row ships with its table.
	SAssetData owner;
	return Record.IsSubEntry() && !data.Name.Contains(':') && view.GetRecord(view.GetOwner(Record), owner)
		&& FindCatalogRowTable(shipped, owner.Id64) != nullptr;
}

bool CDevCatalogView::HasPathLookup () const
{
	return Impl->Registry.GetRules().IsPathLookupCooked();
}

SDevCatalogViewCounters CDevCatalogView::GetCounters () const noexcept
{
	return {
		Impl->Data.TypeTablesBuilt, Impl->Data.RowTablesBuilt, Impl->WholeBuilds,
		Impl->CookRules ? Impl->CookRules->GetResolvedCount() : 0u
	};
}
}
