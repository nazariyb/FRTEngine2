#pragma once

#include <optional>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * The name of a primary asset, "Weapon:AssaultRifle" (design §10.2): an alias, which its type declares once
 * (meta::Primary("Weapon"), or SAssetTypeInfo::PrimaryAlias), and a name, which is the file's stem. It is for code,
 * config, console commands and designers; saves and network messages hold an SAssetId64, which a rename does not change.
 *
 * The alias is held as an index into one process-wide table that registration fills. The table only grows: an index is
 * never reused and an interned name never moves, so an id parsed before a game module's reload still means the same alias.
 */
namespace frt::assets
{
/**
 * The index of Alias, interned when no alias equal to it under the portable fold is there yet (the first spelling stays
 * the one shown). ~0u for an empty alias, and for a new one when the table is full (asserts). Main thread: asset type and
 * reflected type registration call it.
 */
FRT_CORE_API uint32 InternPrimaryAlias (FStringView Alias);
// The index of an interned alias, compared under the portable fold; nullopt for one no type has registered. Any thread, no lock.
[[nodiscard]] FRT_CORE_API std::optional<uint32> FindPrimaryAlias (FStringView Alias) noexcept;
// The alias as it was first interned, valid for the process's life; empty for an index that was never given. Any thread, no lock.
[[nodiscard]] FRT_CORE_API FStringView GetPrimaryAliasName (uint32 AliasId) noexcept;


struct FRT_CORE_API SPrimaryAssetId
{
	uint32 AliasId = ~0u;   // an index into the process-wide alias table; never reused
	FString Name;           // the asset's name as it was written; lookups and == fold it

	/**
	 * "Alias:Name": the alias ends at the first ':' and everything after it is the name (a file stem may hold '#'; a row
	 * reference, "Alias:Name#Row", is not a primary asset's name). nullopt when no type has registered the alias, and for
	 * an empty name. Whether an asset of that name exists is the catalog's to say (CAssetManager::Resolve).
	 */
	[[nodiscard]] static std::optional<SPrimaryAssetId> Parse (FStringView Text);
	// Appends "Alias:Name", what Parse reads back to an equal id; nothing for an id that is not valid.
	void AppendText (FString& Out) const;
	// An interned alias and a name that is not empty.
	[[nodiscard]] bool IsValid () const noexcept;
	// The same alias, and names equal under the portable fold.
	[[nodiscard]] bool operator== (const SPrimaryAssetId& Other) const noexcept;
};


static_assert(sizeof(SPrimaryAssetId) == 32u);
}
