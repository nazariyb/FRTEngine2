#include "Assets/BundleNames.h"

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
struct SDeclaredBundles
{
	std::vector<FString> Names;
	// The registration Names was made from: this hash covers the bundle of every field the type reaches (reflect::hashes::
	// ComputeGatherHash), so a type registered again with other bundles never answers from this entry.
	hash::SContentHash GatherHash;
};


struct SBundleCache
{
	std::mutex Mutex;
	std::unordered_map<reflect::TypeId, SDeclaredBundles> Types;
};


SBundleCache& GetCache ()
{
	static SBundleCache cache;
	return cache;
}
}


std::span<const FString> GetDeclaredBundles (reflect::TypeId Type)
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	if (info == nullptr || info->bRefused || !info->bHasBundles)
	{
		return {};
	}
	SBundleCache& cache = GetCache();
	const std::lock_guard lock(cache.Mutex);
	SDeclaredBundles& entry = cache.Types[Type];
	if (entry.Names.empty() || !(entry.GatherHash == info->Schema.GatherHash))
	{
		entry.Names.clear();
		const SStringEqualIgnoreCase equal;
		for (const reflect::SReferenceInfo& reference : info->References)
		{
			const bool bKnown = reference.Bundle.IsEmpty()
				|| std::any_of(entry.Names.begin(), entry.Names.end(),
					[&] (const FString& Name) { return equal(Name.View(), reference.Bundle); });
			if (!bKnown)
			{
				entry.Names.emplace_back(reference.Bundle);
			}
		}
		entry.GatherHash = info->Schema.GatherHash;
	}
	return entry.Names;
}
}
