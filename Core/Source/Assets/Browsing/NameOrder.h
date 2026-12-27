#pragma once

#include "Core.h"
#include "Containers/String.h"
#include "Containers/StringView.h"


namespace frt::assets
{
/**
 * What a name is compared by, byte by byte, in the order that a person expects of a list: case does not count, a run of
 * digits is a number (Rock2 before Rock10), and the letters that Unicode keeps outside of the Cyrillic alphabet stand where
 * a Ukrainian looks for them: ґ after г, є after е, і and ї after и.
 *
 * It is for lists that people read, and no name: names that differ only in case or in leading zeros have the same key, and
 * whoever sorts by it keeps the order that they came in. The query engine has an order of its own.
 */
[[nodiscard]] FRT_CORE_API FString MakeDisplayKey (FStringView Name);
}
