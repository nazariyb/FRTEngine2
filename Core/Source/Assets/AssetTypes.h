#pragma once

#include <memory>
#include <optional>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Reflect/TypeDesc.h"


namespace frt::reflect
{
struct STagKeyInfo;
struct STypeInfo;
}


/**
 * Asset types and the registry's view of reflected types (design §6.2, §5.2; M5 decision 9).
 *
 * Every registry record carries two types: its asset type (ASSETS.AssetType, an EAssetTypeIndex into
 * CAssetTypeRegistry: how the asset loads) and its reflected type (ASSETS.Type, a reflect::TypeId into
 * reflect::CTypeRegistry: what its data looks like, and so which type table holds its tags). Every Core asset type but
 * frt.DataAsset has a same-named reflected type, so the two agree for textures, models and tables; a data asset is
 * frt.DataAsset / Game.WeaponData. The two id spaces are distinct types and never mixed; neither reaches the disk
 * (snapshots and journals store names and resolve them at load).
 *
 * CAssetTypeRegistry holds §6.2's SAssetTypeInfo in fixed storage (names copied), registered on the main thread at
 * start-up (RegisterCoreAssetTypes through reflect::RegisterCoreTypes; a game's own asset types after Core's) and
 * read-only and lock-free afterwards. There is no stored short name: the short name of a dotted name is the segment after
 * its last dot (§5.8).
 *
 * The functions after the class are the registry's one way to read a reflected type as a record type: its name, its tag
 * keys (reflect::STagKeyInfo, derived by FinalizeRegistrations: searchable fields and computed tags in column order) and
 * its TagSchemaHash. They read reflect::CTypeRegistry::Get(), which is read-only between module barriers (§6.7), so any
 * thread may call them outside one.
 */
namespace frt::assets
{
// The runtime loader of an asset type (§8.5; Runtime/AssetType.h): frt.Raw's, frt.DataAsset's and frt.DataTable's from
// M6 (Assets/Types/), null for every other asset type until its milestone.
class IAssetType;

enum class EAssetRole : uint8 { Secondary, Primary };      // Primary: Alias:Name lookup, bundles, cook roots (§10)
enum class EReloadPolicy : uint8 { SwapPayload, RefinalizeDependents };

// §6.2, as a registrant writes it: copied into registry storage at registration.
struct SAssetTypeInfo
{
	FStringView Name;                             // stable: "frt.Texture", "frt.DataAsset", "frt.DataTable"
	std::span<const FStringView> FormerNames;     // old names still accepted (snapshots, journals, queries)
	FStringView Parent;                           // optional supertype for recursive type queries
	EAssetRole Role = EAssetRole::Secondary;
	FStringView PrimaryAlias;                     // "DataTable" for frt.DataTable; data types take theirs from reflection
	uint16 TypeVersion = 1u;                      // cooked layout version of hand-written payloads
	const IAssetType* Runtime = nullptr;          // loader (§8.5); null for a type nothing loads at run time yet
	EReloadPolicy Reload = EReloadPolicy::SwapPayload;
	FStringView DocumentType;                     // reflected type whose .frt documents are assets of this type; empty: none
	FStringView DocumentBuilder;                  // builder the Document importer requests for them; empty = "DataAsset"
};

// An asset type as the registry keeps it: every name a copy in registry storage, valid for the registry's lifetime.
struct SAssetTypeEntry
{
	FStringView Name;
	FStringView ShortName;                        // the segment after the last dot of Name (derived, never stored)
	std::span<const FStringView> FormerNames;
	FStringView Parent;
	EAssetRole Role = EAssetRole::Secondary;
	FStringView PrimaryAlias;
	uint16 TypeVersion = 1u;
	const IAssetType* Runtime = nullptr;
	EReloadPolicy Reload = EReloadPolicy::SwapPayload;
	FStringView DocumentType;
	FStringView DocumentBuilder;
	EAssetTypeIndex Index = EAssetTypeIndex::Invalid;
};

class FRT_CORE_API CAssetTypeRegistry
{
public:
	static constexpr uint32 MaxAssetTypes = 512u;
	static constexpr uint32 MaxNameBytes = 64u * 1024u;
	static constexpr uint32 MaxFormerNames = 1024u;

	// The process-wide instance (what RegisterCoreTypes fills). Tests of refusals and capacity build a local one.
	[[nodiscard]] static CAssetTypeRegistry& Get ();

	CAssetTypeRegistry () noexcept;
	~CAssetTypeRegistry ();
	CAssetTypeRegistry (const CAssetTypeRegistry&) = delete;
	CAssetTypeRegistry& operator= (const CAssetTypeRegistry&) = delete;

	/**
	 * Main thread, before the asset stage. Idempotent by name: a name registered already returns its index (the first
	 * registration's fields stand). Invalid when refused - an empty name or one outside the type-name grammar, a name or
	 * former name another type has, a full table - with the reason in GetLastErrorText.
	 */
	EAssetTypeIndex Register (const SAssetTypeInfo& Info);

	[[nodiscard]] uint32 GetCount () const noexcept;
	// The entry of Index; frt.Unknown's for an index this registry did not assign (Invalid included). Core's types must be
	// registered (Unknown is index 0).
	[[nodiscard]] const SAssetTypeEntry& Get (EAssetTypeIndex Index) const noexcept;
	[[nodiscard]] bool IsValid (EAssetTypeIndex Index) const noexcept;

	/**
	 * For people (queries, rules, verbs): the dotted name under the portable fold, then a former name likewise, then a
	 * short name (the segment after the last dot) that names exactly one type. nullopt when nothing or more than one
	 * type matches.
	 */
	[[nodiscard]] std::optional<EAssetTypeIndex> Find (FStringView Name) const noexcept;
	// For stored names (snapshots, journals, images): the name byte for byte, then a former name byte for byte. nullopt:
	// this process has no such asset type.
	[[nodiscard]] std::optional<EAssetTypeIndex> FindExact (FStringView Name) const noexcept;
	/**
	 * The asset type whose DocumentType names the reflected type Type, by its name or one of its FormerTypeNames (the
	 * Document importer's dispatch, §6.2): frt.DataTable for frt.DataTable. nullopt: no asset type declares Type as its
	 * document type (a type of role DataAsset is then a frt.DataAsset).
	 */
	[[nodiscard]] std::optional<EAssetTypeIndex> FindByDocumentType (reflect::TypeId Type) const noexcept;

	// The last refusal's message ("" when none).
	[[nodiscard]] FStringView GetLastErrorText () const noexcept;

	struct SStorage;

private:
	std::unique_ptr<SStorage> Storage;
};

/**
 * Registers Core's asset types into Registry (design §6.2, decision 9), in EAssetTypeIndex order and asserting each
 * index: frt.Unknown, frt.Raw, frt.Texture, frt.Model, frt.Mesh, frt.Material, frt.InputActionMap (primary, alias
 * InputMap), frt.InputAction (0-7, M3's numbers), then frt.DataAsset and frt.DataTable (primary, alias DataTable,
 * DocumentType frt.DataTable). Idempotent (a second call registers nothing new). Called at the end of
 * reflect::RegisterCoreTypes with CAssetTypeRegistry::Get().
 */
FRT_CORE_API void RegisterCoreAssetTypes (CAssetTypeRegistry& Registry);


// ---------------- Reflected types as record types (§5.2) ----------------

// The reflected type's name ("frt.Texture", "Game.WeaponData"); empty for an id the type registry never assigned.
[[nodiscard]] FRT_CORE_API FStringView GetTypeName (reflect::TypeId Type) noexcept;
/**
 * A type a record can have: a registered struct type that registration did not refuse, bound or a released module's
 * stub (whose records keep their tags, §6.7). Builtins, enums, containers and references are not record types.
 */
[[nodiscard]] FRT_CORE_API bool IsRecordType (reflect::TypeId Type) noexcept;
// A record type a module (or Core) has registered now, not a released module's stub: what a stored name binds to.
[[nodiscard]] FRT_CORE_API bool IsBoundRecordType (reflect::TypeId Type) noexcept;
// Its tag keys in column order (STypeInfo::TagKeys); empty for a type that is not a record type.
[[nodiscard]] FRT_CORE_API std::span<const reflect::STagKeyInfo> GetTagKeys (reflect::TypeId Type) noexcept;
// The index of the key in GetTagKeys(Type) under the portable fold; nullopt when the type has no such key.
[[nodiscard]] FRT_CORE_API std::optional<uint32> FindTagKey (reflect::TypeId Type, FStringView KeyName) noexcept;
/**
 * The TagSchemaHash of a type's table (§5.2, §5.3; snapshots store it per type table): XXH3 of, per tag key in column
 * order, its name, ETagType, ETagFlags, unit and, for an Enum key, its enum's (name, value) table; then what the type's
 * DefaultsHash covers except type names - its default value image and the version and upgrader versions of each type of
 * its code closure - so a rename through FormerTypeNames keeps the table; then the schema record's GatherHash (v6: per
 * struct of the closure, its fields' names, type shapes (element kinds, enum entries, reference targets), gather-relevant
 * flags, bundles, key fields and former names, and with
 * editor data meta::Range and meta::AllowedTypes, whatever else gathering reads, so changing any of them gathers the
 * type's records again; a snapshot written by a build without editor data is gathered again by one with it). No CodeStamp
 * (M6 decision 9, frt.TagSchema.v7): a type whose code closure declares functions (upgraders, computed tags, validators)
 * keeps each configuration's stamp beside the hash in its type table (Registry/RegistryTables.h STypeStamps), so a
 * rebuilt module re-gathers only those types, once per configuration. No TypeId
 * enters it, and no type name but a reference field's target (by its first former type name when it has one, so a rename
 * through FormerTypeNames keeps the table) and a custom field's type, so it is the same in every process with the same
 * type set. 0 for a type that is not a
 * record type.
 */
[[nodiscard]] FRT_CORE_API uint64 ComputeTagSchemaHash (reflect::TypeId Type) noexcept;
// The reflected type of an asset type's own name (frt.Texture's frt.Texture); InvalidTypeId for frt.DataAsset and any
// asset type without one.
[[nodiscard]] FRT_CORE_API reflect::TypeId GetReflectedTypeOf (EAssetTypeIndex AssetType) noexcept;
/**
 * The asset type a record of reflected type Type has when its producer names none (SRecordUpsert::AssetType Invalid):
 * the asset type that declares Type as its DocumentType, else the asset type of the same name, else frt.DataAsset for a
 * type of role DataAsset, else frt.Unknown.
 */
[[nodiscard]] FRT_CORE_API EAssetTypeIndex GetDefaultAssetType (reflect::TypeId Type) noexcept;
// The segment after the last dot ("frt.Texture" -> "Texture"; "Texture" -> itself).
[[nodiscard]] FRT_CORE_API FStringView GetShortTypeName (FStringView Name) noexcept;
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::EAssetRole,
	FRT_ENUM_ENTRY(frt::assets::EAssetRole, Secondary),
	FRT_ENUM_ENTRY(frt::assets::EAssetRole, Primary));

FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::EReloadPolicy,
	FRT_ENUM_ENTRY(frt::assets::EReloadPolicy, SwapPayload),
	FRT_ENUM_ENTRY(frt::assets::EReloadPolicy, RefinalizeDependents));
