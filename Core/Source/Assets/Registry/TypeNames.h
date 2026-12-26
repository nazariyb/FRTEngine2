#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Reflect/TypeDesc.h"


namespace frt::reflect
{
struct STypeInfo;
}


/**
 * The asset pipeline's two ways to find a reflected type by name, each written once.
 *
 * - FindBoundType: a name written in data (a document's `$type` or `$rowType`, a CSV table's RowType setting) is the
 *   type's own name or one of its FormerTypeNames, byte for byte (CTypeRegistry::Find), and names a bound, finalized
 *   type that registration did not refuse; null otherwise (an unknown name, a released module's stub). The Document and
 *   CSV importers route by it, and the `.frt` writers read through the importer's routing (RouteDocument), never by a
 *   lookup of their own.
 * - ResolveTypeName: a name a person types follows M5 decision 28 (§5.8): the dotted name under the portable fold, then
 *   a FormerTypeName under the fold, then - with STypeNameScope::bAssetTypes - an asset type's name or former name under
 *   the fold, then a short name (the segment after the last dot) when exactly one name has it under the fold, across
 *   both registries when asset types count (frt.Texture's reflected and asset types are one name, and the reflected
 *   type answers); several are listed as Candidates (full names, sorted). Only finalized, unrefused reflected types that
 *   Accept takes count, and only bound ones unless the scope admits released stubs; then the dotted and the former step
 *   run over the bound types before either runs over a stub (CTypeRegistry::Find's order: a stub left by an older
 *   registration never hides the live type renamed from its name), the short-name step counts both, and each goes in
 *   TypeId order. Every caller resolves through it: `resave --type` and `--drop-unknown`
 *   (ResolveDocumentTypeName: bound struct types), a rule file's type (FindRuleType: bound record types, through
 *   FindTypeByName) and the queries' `type:`, `t:` and `$Type` (QueryValues.cpp: record types the view can
 *   query, released stubs with a table included, and asset types), so a name means the same type in each wherever their
 *   scopes overlap.
 */
namespace frt::assets
{
[[nodiscard]] FRT_CORE_API const reflect::STypeInfo* FindBoundType (
	FStringView Name,
	bool* bOutThroughRedirect = nullptr) noexcept;


// What ResolveTypeName looks at besides the bound, finalized, unrefused reflected types its Accept takes.
struct STypeNameScope
{
	bool bReleasedStubs = false;   // also a released module's stub (finalized, unrefused, unbound) that Accept takes
	bool bAssetTypes = false;      // also CAssetTypeRegistry's names, after the reflected ones (the query's `type:`)
};


struct STypeNameResolution
{
	reflect::TypeId Type = reflect::InvalidTypeId;
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;   // the name is an asset type's (bAssetTypes only; Type is invalid)
	bool bThroughRedirect = false;                          // a FormerTypeName (or an asset type's former name) matched
	std::vector<FStringView> Candidates;                    // several names have the short name (full names, sorted); empty otherwise
};


[[nodiscard]] FRT_CORE_API STypeNameResolution ResolveTypeName (
	FStringView Name,
	TFunctionRef<bool(const reflect::STypeInfo&)> Accept,
	const STypeNameScope& Scope = {});

// ResolveTypeName's rule over the bound reflected types without the candidates (InvalidTypeId for none and for several),
// allocation-free: for callers that resolve per record (Rules' MatchesTypeRef, through FindRuleType).
[[nodiscard]] FRT_CORE_API reflect::TypeId FindTypeByName (
	FStringView Name,
	TFunctionRef<bool(const reflect::STypeInfo&)> Accept,
	bool* bOutThroughRedirect = nullptr) noexcept;
}
