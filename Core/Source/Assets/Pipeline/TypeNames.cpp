#include "Assets/Pipeline/TypeNames.h"

#include <algorithm>

#include "Assets/AssetTypes.h"
#include "Assets/Registry/RegistryTables.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
[[nodiscard]] bool IsUsable (const reflect::STypeInfo* Info) noexcept
{
	return Info != nullptr && Info->bBound && !Info->bRefused && Info->bFinalized && !Info->Name.IsEmpty();
}
}

const reflect::STypeInfo* FindBoundType (FStringView Name, bool* bOutThroughRedirect) noexcept
{
	if (Name.IsEmpty())
	{
		return nullptr;
	}
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const reflect::STypeLookup lookup = types.Find(Name);
	const reflect::STypeInfo* info = types.Get(lookup.Type);
	if (!IsUsable(info))
	{
		return nullptr;
	}
	if (bOutThroughRedirect != nullptr)
	{
		*bOutThroughRedirect = lookup.bThroughRedirect;
	}
	return info;
}

STypeNameResolution ResolveTypeName (FStringView Name, TFunctionRef<bool (const reflect::STypeInfo&)> Accept)
{
	STypeNameResolution result;
	if (Name.IsEmpty())
	{
		return result;
	}
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const uint32 count = types.GetCount();
	std::vector<const reflect::STypeInfo*> accepted;
	accepted.reserve(count);
	for (uint32 i = 0u; i < count; ++i)
	{
		const reflect::STypeInfo* info = types.Get(static_cast<reflect::TypeId>(i));
		if (IsUsable(info) && Accept(*info))
		{
			accepted.push_back(info);
		}
	}
	// The dotted name, then a former name, under the portable fold.
	for (const reflect::STypeInfo* info : accepted)
	{
		if (EqualPortable(info->Name, Name))
		{
			result.Type = info->Id;
			return result;
		}
	}
	for (const reflect::STypeInfo* info : accepted)
	{
		if (std::any_of(info->FormerTypeNames.begin(), info->FormerTypeNames.end(), [&] (FStringView Former) { return EqualPortable(Former, Name); }))
		{
			result.Type = info->Id;
			result.bThroughRedirect = true;
			return result;
		}
	}
	// A short name exactly one accepted type has.
	std::vector<const reflect::STypeInfo*> shortMatches;
	for (const reflect::STypeInfo* info : accepted)
	{
		if (EqualPortable(GetShortTypeName(info->Name), Name))
		{
			shortMatches.push_back(info);
		}
	}
	if (shortMatches.size() == 1u)
	{
		result.Type = shortMatches.front()->Id;
		return result;
	}
	for (const reflect::STypeInfo* info : shortMatches)
	{
		result.Candidates.push_back(info->Name);
	}
	std::sort(result.Candidates.begin(), result.Candidates.end(), [] (FStringView A, FStringView B) { return A.Compare(B) < 0; });
	return result;
}
}
