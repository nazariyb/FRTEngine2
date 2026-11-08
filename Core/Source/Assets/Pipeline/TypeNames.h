#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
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
 * - ResolveTypeName: a name a person types (`resave --type`, `--drop-unknown`, a rule file's type) follows M5 decision
 *   28: the dotted name under the portable fold, then a FormerTypeName under the fold, then a short name (the segment
 *   after the last dot) when exactly one accepted type has it under the fold; several are listed as Candidates (full
 *   names, sorted). Only bound, finalized, unrefused types that Accept takes count. The query engine's `type:` (STORE's
 *   QueryEngine.cpp) adds the asset-type registry's names to the same rule and reports a positioned error, so it keeps
 *   its own loop.
 */
namespace frt::assets
{
[[nodiscard]] FRT_CORE_API const reflect::STypeInfo* FindBoundType (FStringView Name, bool* bOutThroughRedirect = nullptr) noexcept;

struct STypeNameResolution
{
	reflect::TypeId Type = reflect::InvalidTypeId;
	bool bThroughRedirect = false;           // a FormerTypeName matched
	std::vector<FStringView> Candidates;     // several types have the short name (full names, sorted); empty otherwise
};

[[nodiscard]] FRT_CORE_API STypeNameResolution ResolveTypeName (FStringView Name, TFunctionRef<bool (const reflect::STypeInfo&)> Accept);

// ResolveTypeName's rule without the candidates (InvalidTypeId for none and for several), allocation-free: for callers
// that resolve per record (Rules' MatchesTypeRef, through FindRuleType).
[[nodiscard]] FRT_CORE_API reflect::TypeId FindTypeByName (FStringView Name, TFunctionRef<bool (const reflect::STypeInfo&)> Accept,
	bool* bOutThroughRedirect = nullptr) noexcept;
}
