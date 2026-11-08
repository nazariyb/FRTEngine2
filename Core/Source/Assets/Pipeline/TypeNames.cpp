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

namespace
{
// Decision 28's three passes over the usable types Accept takes, with no allocation: the type, or the number of types that
// have the short name (Candidates, when given, gets their names only when there are several).
reflect::TypeId MatchTypeName (FStringView Name, TFunctionRef<bool (const reflect::STypeInfo&)> Accept, bool& bOutThroughRedirect,
	std::vector<FStringView>* Candidates)
{
	bOutThroughRedirect = false;
	if (Name.IsEmpty())
	{
		return reflect::InvalidTypeId;
	}
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const uint32 count = types.GetCount();
	const auto each = [&] (auto&& Visit)
	{
		for (uint32 i = 0u; i < count; ++i)
		{
			const reflect::STypeInfo* info = types.Get(static_cast<reflect::TypeId>(i));
			if (IsUsable(info) && Accept(*info) && Visit(*info))
			{
				return info->Id;
			}
		}
		return reflect::InvalidTypeId;
	};
	// The dotted name, then a former name, under the portable fold.
	if (const reflect::TypeId found = each([&] (const reflect::STypeInfo& Info) { return EqualPortable(Info.Name, Name); });
		found != reflect::InvalidTypeId)
	{
		return found;
	}
	if (const reflect::TypeId found = each([&] (const reflect::STypeInfo& Info)
		{
			return std::any_of(Info.FormerTypeNames.begin(), Info.FormerTypeNames.end(), [&] (FStringView Former) { return EqualPortable(Former, Name); });
		});
		found != reflect::InvalidTypeId)
	{
		bOutThroughRedirect = true;
		return found;
	}
	// A short name exactly one accepted type has.
	reflect::TypeId single = reflect::InvalidTypeId;
	uint32 matches = 0u;
	(void)each([&] (const reflect::STypeInfo& Info)
	{
		if (EqualPortable(GetShortTypeName(Info.Name), Name))
		{
			single = Info.Id;
			++matches;
		}
		return false;
	});
	if (matches == 1u)
	{
		return single;
	}
	if (matches > 1u && Candidates != nullptr)
	{
		(void)each([&] (const reflect::STypeInfo& Info)
		{
			if (EqualPortable(GetShortTypeName(Info.Name), Name))
			{
				Candidates->push_back(Info.Name);
			}
			return false;
		});
		std::sort(Candidates->begin(), Candidates->end(), [] (FStringView A, FStringView B) { return A.Compare(B) < 0; });
	}
	return reflect::InvalidTypeId;
}
}

STypeNameResolution ResolveTypeName (FStringView Name, TFunctionRef<bool (const reflect::STypeInfo&)> Accept)
{
	STypeNameResolution result;
	result.Type = MatchTypeName(Name, Accept, result.bThroughRedirect, &result.Candidates);
	return result;
}

reflect::TypeId FindTypeByName (FStringView Name, TFunctionRef<bool (const reflect::STypeInfo&)> Accept, bool* bOutThroughRedirect) noexcept
{
	bool bThroughRedirect = false;
	const reflect::TypeId found = MatchTypeName(Name, Accept, bThroughRedirect, nullptr);
	if (bOutThroughRedirect != nullptr)
	{
		*bOutThroughRedirect = bThroughRedirect;
	}
	return found;
}
}
