#pragma once

#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Reflect/TypeDesc.h"


/**
 * The bundles a type declares (design §10.3): the names meta::Bundle gives its soft reference fields, by which a request
 * for a primary asset asks for part of what the asset references ("UI" for the inventory, "World" for the spawned weapon).
 */
namespace frt::assets
{
/**
 * Every bundle name of the soft reference fields that Type reaches, its bases' included, in declaration order, depth
 * first: a field's own meta::Bundle, else that of the nearest enclosing field that has one (a nested struct, an array, a
 * string map or an optional passes its field's name down). Names equal under the portable fold are one bundle, shown as
 * the first declaration spells it. Empty for a type that declares none, for one the type registry refused and for an id it
 * never assigned; a released module's type keeps its names.
 *
 * What a type declares, not what an asset has: a declared bundle may have no members. Any thread. The names are cached for
 * each registration of the type, so the span is valid until the type is registered again (a module reload's barrier).
 */
[[nodiscard]] FRT_CORE_API std::span<const FString> GetDeclaredBundles (reflect::TypeId Type);
}
