#pragma once

#include <span>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Catalog/CatalogView.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/TypeDesc.h"


/**
 * What a package's runtime queries read, made from a registry view (AssetManager-Design §10.6). BuildCatalogView is the only
 * maker of an SCatalogView's content: the cook writes its result into the package, a dev host keeps it in memory, so what a
 * query finds in dev and in a package is one function's answer.
 *
 * Which records are in it is CCookMembers' answer (the Member and the Unavailable ones), which keys is SCookedKeys'. A view is
 * made of settled records alone: one whose computed tags are still pending is an error naming its path, and its row holds
 * what is known.
 *
 * Any thread that may read the registry view; the type registry must not change meanwhile.
 */
namespace frt::assets
{
class CCookMembers;
class CRegistryView;
struct SCookedTagsList;

struct SCookedKey
{
	FString Name;
	ETagType Type = ETagType::None;
	bool bMultiValue = false;

	bool operator== (const SCookedKey&) const = default;
};

/**
 * The keys that ship, by type: the executable's own - a field or a computed tag with meta::CookTag, of a row type only with
 * meta::CookRowTags - and those Cook.CookedTags lists, which a derived type has from its base as it has the key itself.
 */
struct SCookedKeys
{
	struct SType
	{
		std::vector<SCookedKey> Keys;       // in the type's key order
		bool bLabels = false;               // $Labels is listed
		bool bBound = false;                // a record type of this process
		bool bPrimary = false;              // its assets have primary names ($PrimaryName)
		bool bRowTags = false;              // a row type with meta::CookRowTags: its tables have columns, if only $Name's

		[[nodiscard]] bool IsEmpty () const noexcept { return Keys.empty() && !bLabels; }
		bool operator== (const SType&) const = default;
	};

	std::vector<SType> Types;               // by TypeId

	bool operator== (const SCookedKeys&) const = default;
};

// Listed: the rule files' (CRulesEngine::GetCookedTags).
[[nodiscard]] FRT_CORE_API SCookedKeys MakeCookedKeys (std::span<const SCookedTagsList> Listed);

struct SCatalogColumnData
{
	FString Name;
	ETagType Type = ETagType::None;
	bool bMultiValue = false;
	std::vector<uint64> Cells;
	std::vector<uint64> Present;
	std::vector<uint32> Ranges;
	std::vector<uint64> Pool;
};

struct SCatalogTableData
{
	reflect::TypeId Type = reflect::InvalidTypeId;
	SAssetId64 Owner;
	bool bRowColumns = false;
	std::vector<uint64> Ids;
	std::vector<uint64> SubAssets;
	std::vector<uint64> Files;              // type tables: the id of the asset whose file holds the row's (not in the view)
	std::vector<SCatalogColumnData> Columns;
	std::vector<SCatalogKeyId> KeyIds;
};

// A view and the memory it points into. May be moved, not copied.
struct SCatalogViewData
{
	// A record of File that is not in the view as it should be.
	struct SError
	{
		SAssetId64 File;
		SDiagnostic Diagnostic;
	};

	SCatalogViewData () = default;
	SCatalogViewData (SCatalogViewData&&) noexcept = default;
	SCatalogViewData& operator= (SCatalogViewData&&) noexcept = default;

	std::vector<SCatalogTableData> Types;   // by type name
	std::vector<SCatalogTableData> Rows;    // by Owner
	std::vector<char> Strings;
	std::vector<SError> Errors;             // by subject, then message; empty: every record was settled
	SCatalogView View;                      // into the above; Revision counts the builds that made a table: types change one with no commit

	// The tables made so far, whole and by UpdateCatalogView.
	uint32 TypeTablesBuilt = 0u;
	uint32 RowTablesBuilt = 0u;

	// What UpdateCatalogView needs of the build before it.
	struct SInterned { uint64 Hash = 0u; uint32 Offset = 0u; };
	std::vector<SInterned> Interned;        // open addressing by Hash; Offset ~0u: free
	uint32 InternedCount = 0u;
	size_t WholeStringBytes = 0u;           // Strings' size after the last whole build
	std::vector<std::pair<uint64, uint64>> Aliases;   // ascending: an alias's id, the id it stands for

	// View's own arrays.
	std::vector<std::vector<SCatalogColumn>> ViewColumns;
	std::vector<SCatalogTable> ViewTypes;
	std::vector<SCatalogTable> ViewRows;
};

FRT_CORE_API void BuildCatalogView (const CRegistryView& View, CCookMembers& Members, const SCookedKeys& Keys, SCatalogViewData& Out);

/**
 * Brings InOut, built with the same Keys, target and rule files, to View: only the tables of the types that a changed file has
 * or had an asset of are made again, and the row tables of the changed files. ChangedFiles: the ids of the files' records that
 * were added, changed or removed since (CAssetRegistry::ForEachChangeSince). A change of aliases, and strings mostly of
 * tables that are gone, build everything again.
 */
FRT_CORE_API void UpdateCatalogView (const CRegistryView& View, CCookMembers& Members, const SCookedKeys& Keys, std::span<const SAssetId64> ChangedFiles,
	SCatalogViewData& InOut);
}
