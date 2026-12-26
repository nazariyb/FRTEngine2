#pragma once

#include "Assets/Registry/RegistryTables.h"
#include "Hash/StableHash.h"
#include "Platform/ModuleImage.h"


namespace frt::assets::code_stamp_test
{
/**
 * Decision 9's test overrides (RegistryTables.h SetCodeStampOverridesForTest) for the length of a scope: the configuration the
 * registry stamps for and the stamps of a module's types, as a start of another configuration, or of another build of
 * the module, would have them. Process-wide: set only while no registry runs or loads in the process (the destructor
 * clears them). A child process, or a store-level test that drives every store itself.
 */
class CScopedCodeStamps
{
public:
	explicit CScopedCodeStamps (
		EStampConfiguration Configuration,
		const hash::SContentHash& ModuleStamp = {},
		std::vector<std::pair<FString, hash::SContentHash>> TypeStamps = {})
	{
		Set(Configuration, ModuleStamp, std::move(TypeStamps));
	}

	~CScopedCodeStamps () { ClearCodeStampOverridesForTest(); }

	CScopedCodeStamps (const CScopedCodeStamps&) = delete;
	CScopedCodeStamps& operator= (const CScopedCodeStamps&) = delete;

	void Set (
		EStampConfiguration Configuration,
		const hash::SContentHash& ModuleStamp = {},
		std::vector<std::pair<FString, hash::SContentHash>> TypeStamps = {})
	{
		SCodeStampTestOverrides overrides;
		overrides.Configuration = Configuration;
		overrides.ModuleStamp = ModuleStamp;
		overrides.TypeStamps = std::move(TypeStamps);
		SetCodeStampOverridesForTest(overrides);
	}
};


// A stamp no build has, from a seed (never zero).
inline hash::SContentHash MakeTestStamp (uint8 Seed)
{
	hash::SContentHash stamp;
	for (uint32 i = 0u; i < hash::SContentHash::Size; ++i)
	{
		stamp.Bytes[i] = static_cast<uint8>(Seed + 31u * i + 1u);
	}
	return stamp;
}

// The same as a module's code stamp (a CScopedTestTypes's).
inline platform::SCodeStamp MakeTestCodeStamp (uint8 Seed)
{
	const hash::SContentHash stamp = MakeTestStamp(Seed);
	platform::SCodeStamp code;
	static_assert(sizeof(code.Bytes) == hash::SContentHash::Size);
	for (uint32 i = 0u; i < hash::SContentHash::Size; ++i)
	{
		code.Bytes[i] = stamp.Bytes[i];
	}
	return code;
}
}
