#include "Assets/Registry/TypeNames.h"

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
struct SNameMatch
{
	reflect::TypeId Type = reflect::InvalidTypeId;
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
	bool bThroughRedirect = false;
};


// Decision 28's passes over the reflected types the scope and Accept take (bound ones first, then released stubs when the
// scope admits them, each in TypeId order; the dotted and former steps over the bound types before either over a stub) and, when the scope says so, the asset types, with no allocation unless
// Candidates is given: the type, or nothing (Candidates, when given, gets the names only when several have the short name).
SNameMatch MatchTypeName (
	FStringView Name,
	TFunctionRef<bool(const reflect::STypeInfo&)> Accept,
	const STypeNameScope& Scope,
	std::vector<FStringView>* Candidates)
{
	SNameMatch match;
	if (Name.IsEmpty())
	{
		return match;
	}
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const uint32 count = types.GetCount();
	// Visits the reflected types of one kind (bound, or released stubs) that HasName and Accept take, in TypeId order, until
	// Visit returns true: that type, else none. Accept comes after HasName: it is the caller's, behind a call, and few types
	// have the name.
	const auto eachOf = [&] (bool bBound, auto&& HasName, auto&& Visit)
	{
		for (uint32 i = 0u; i < count; ++i)
		{
			const reflect::STypeInfo* info = types.Get(static_cast<reflect::TypeId>(i));
			if (info != nullptr && info->bBound == bBound && !info->bRefused && info->bFinalized
				&& !info->Name.IsEmpty() && HasName(*info) && Accept(*info) && Visit(*info))
			{
				return info->Id;
			}
		}
		return reflect::InvalidTypeId;
	};
	const auto takeFirst = [] (const reflect::STypeInfo&) { return true; };
	const CAssetTypeRegistry* assetTypes = Scope.bAssetTypes ? &CAssetTypeRegistry::Get() : nullptr;
	const uint32 assetTypeCount = assetTypes != nullptr ? assetTypes->GetCount() : 0u;

	// The dotted name, then a former name, under the portable fold: the type registry first, the bound types' two steps
	// before the stubs' (CTypeRegistry::Find's order), so a stub left by an older registration of a name never hides the
	// live type renamed from it.
	const auto dotted = [&] (const reflect::STypeInfo& Info) { return EqualPortable(Info.Name, Name); };
	const auto former = [&] (const reflect::STypeInfo& Info)
	{
		return std::any_of(
			Info.FormerTypeNames.begin(), Info.FormerTypeNames.end(),
			[&] (FStringView Former) { return EqualPortable(Former, Name); });
	};
	for (const bool bBound : { true, false })
	{
		if (!bBound && !Scope.bReleasedStubs)
		{
			break;
		}
		match.Type = eachOf(bBound, dotted, takeFirst);
		if (match.Type != reflect::InvalidTypeId)
		{
			return match;
		}
		match.Type = eachOf(bBound, former, takeFirst);
		if (match.Type != reflect::InvalidTypeId)
		{
			match.bThroughRedirect = true;
			return match;
		}
	}
	// Then an asset type's name or former name (frt.DataAsset is no reflected type).
	for (uint32 a = 0u; a < assetTypeCount; ++a)
	{
		const SAssetTypeEntry& entry = assetTypes->Get(static_cast<EAssetTypeIndex>(a));
		const bool bFormer = !EqualPortable(entry.Name, Name)
			&& std::any_of(
				entry.FormerNames.begin(), entry.FormerNames.end(),
				[&] (FStringView Former) { return EqualPortable(Former, Name); });
		if (bFormer || EqualPortable(entry.Name, Name))
		{
			match.AssetType = static_cast<EAssetTypeIndex>(a);
			match.bThroughRedirect = bFormer;
			return match;
		}
	}

	// A short name exactly one name has, across both registries; one name in both (frt.Texture) is one, and the reflected
	// type answers for it.
	FStringView first;
	reflect::TypeId firstType = reflect::InvalidTypeId;
	EAssetTypeIndex firstAsset = EAssetTypeIndex::Invalid;
	bool bSeveral = false;
	const auto note = [&] (FStringView Full)
	{
		if (first.IsEmpty())
		{
			first = Full;
			return true;
		}
		bSeveral = bSeveral || !EqualPortable(first, Full);
		return false;
	};
	// Every reflected type the scope admits that has the short name: the bound ones, then the released stubs.
	const auto eachShort = [&] (auto&& Visit)
	{
		const auto hasShort = [&] (const reflect::STypeInfo& Info)
		{
			return EqualPortable(GetShortTypeName(Info.Name), Name);
		};
		const auto visitAll = [&] (const reflect::STypeInfo& Info)
		{
			Visit(Info);
			return false;
		};
		(void)eachOf(true, hasShort, visitAll);
		if (Scope.bReleasedStubs)
		{
			(void)eachOf(false, hasShort, visitAll);
		}
	};
	eachShort([&] (const reflect::STypeInfo& Info)
	{
		if (note(Info.Name))
		{
			firstType = Info.Id;
		}
	});
	for (uint32 a = 0u; a < assetTypeCount; ++a)
	{
		const SAssetTypeEntry& entry = assetTypes->Get(static_cast<EAssetTypeIndex>(a));
		if (EqualPortable(entry.ShortName, Name) && note(entry.Name))
		{
			firstAsset = static_cast<EAssetTypeIndex>(a);
		}
	}
	if (!bSeveral)
	{
		match.Type = firstType;
		match.AssetType = firstAsset;
		return match;
	}
	if (Candidates != nullptr)
	{
		const auto add = [&] (FStringView Full)
		{
			if (std::none_of(
				Candidates->begin(), Candidates->end(), [&] (FStringView Known) { return EqualPortable(Known, Full); }))
			{
				Candidates->push_back(Full);
			}
		};
		eachShort([&] (const reflect::STypeInfo& Info) { add(Info.Name); });
		for (uint32 a = 0u; a < assetTypeCount; ++a)
		{
			const SAssetTypeEntry& entry = assetTypes->Get(static_cast<EAssetTypeIndex>(a));
			if (EqualPortable(entry.ShortName, Name))
			{
				add(entry.Name);
			}
		}
		std::sort(
			Candidates->begin(), Candidates->end(), [] (FStringView A, FStringView B) { return A.Compare(B) < 0; });
	}
	return match;
}
}


STypeNameResolution ResolveTypeName (
	FStringView Name,
	TFunctionRef<bool(const reflect::STypeInfo&)> Accept,
	const STypeNameScope& Scope)
{
	STypeNameResolution result;
	const SNameMatch match = MatchTypeName(Name, Accept, Scope, &result.Candidates);
	result.Type = match.Type;
	result.AssetType = match.AssetType;
	result.bThroughRedirect = match.bThroughRedirect;
	return result;
}

reflect::TypeId FindTypeByName (
	FStringView Name,
	TFunctionRef<bool(const reflect::STypeInfo&)> Accept,
	bool* bOutThroughRedirect) noexcept
{
	const SNameMatch match = MatchTypeName(Name, Accept, STypeNameScope {}, nullptr);
	if (bOutThroughRedirect != nullptr)
	{
		*bOutThroughRedirect = match.bThroughRedirect;
	}
	return match.Type;
}
}
