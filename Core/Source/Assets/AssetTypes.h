#pragma once

#include <memory>
#include <optional>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Platform/ModuleImage.h"
#include "Reflect/TypeDesc.h"


namespace frt::reflect
{
struct SRegisterContext;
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
 * start-up (RegisterCoreAssetTypes through reflect::RegisterCoreTypes) and read-only and lock-free afterwards, but for a
 * game module's own asset types (M9a decision 8): module-owned registrations (RegisterModuleType, through the registrar
 * MakeModuleAssetTypeRegistrar builds), made while the module loads - before the asset stage, or after a module barrier
 * while the stage is gated - and released at its barrier (ReleaseModule), each keeping its index across reloads by name.
 * There is no stored short name: the short name of a dotted name is the segment after its last dot (§5.8).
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
// The registrar member SGameTypeRegistrar::AssetTypes (Engine/GameTypes.h): MakeModuleAssetTypeRegistrar's result.
struct SAssetTypeRegistrar;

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
	                                              // (IsDataAssetKind)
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

	/**
	 * A game module's asset type (M9a decision 8), owned by the module Module names (its image, for ReleaseModule, its
	 * build, to tell its loads apart, and its name, for messages): main thread, while the module registers its types -
	 * before the asset stage, or after its barrier, the stage gated - so no worker reads the table meanwhile. Info's
	 * strings are copied (a name equal to the one stored is not copied again). Info.Runtime->GetPool() is called once.
	 *
	 * Its index is kept across module reloads by name: when Info's name or one of its former names meets (under the
	 * portable fold) a released module type - its name, another case of it, or one of its former names - that index is
	 * rebound to Info: its loader, role, version and strings, the registration's names replacing the stored ones as a
	 * cold start would give them. So a reload of the same name rebinds, and so does a type renamed with its old name among
	 * its FormerNames (the rename mechanism, as reflected types' FormerTypeNames keep their TypeId), renamed back to a
	 * former name, or renamed in another case; a type renamed with no such link is a new index, the old one staying
	 * released. A type its own module (by name or image) registered in another load (another image, or another build at
	 * the same image) that no release reached since rebinds the same way (a reload on a host without the release
	 * listener: the old object went with its image); the same object of the same load again returns its index. Refused
	 * (Invalid, one warning naming the module, the type and why, the reason in GetLastErrorText) when the name is not a
	 * type name; Info.Runtime is null (a game type loads through its own decoder, in every configuration); GetPool()
	 * answers a pool (decision 7: a game type's slots are CpuData, GPU pools are not module ABI); the same load (image and
	 * build) registered another object under the name (the first stands); the name or a former name is a Core type's
	 * (named), another module's bound type's, or one the same load registered; the names meet two types (one
	 * registration takes one index); or the table is full.
	 */
	EAssetTypeIndex RegisterModuleType (const SAssetTypeInfo& Info, const reflect::SRegisterContext& Module);
	/**
	 * The module-release barrier's step (§6.7 step 7, the core release listener's ReleaseModule phase; after the
	 * streamable manager's ReleaseImage unloaded the payloads of these types with Image's code mapped): every module type
	 * of Image (IsOfImage) is released - its Runtime the engine-owned Unbound sentinel type, whose placeholder is the slot
	 * table's Unbound sentinel and which decodes nothing - keeping its index, names and former names until a module
	 * registers it again (by a name it answers to: RegisterModuleType). An empty image releases nothing (a barrier that
	 * unloads no code). Main thread.
	 */
	void ReleaseModule (const platform::SModuleImage& Image);

	[[nodiscard]] uint32 GetCount () const noexcept;
	// The entry of Index; frt.Unknown's for an index this registry did not assign (Invalid included). Core's types must be
	// registered (Unknown is index 0).
	[[nodiscard]] const SAssetTypeEntry& Get (EAssetTypeIndex Index) const noexcept;
	[[nodiscard]] bool IsValid (EAssetTypeIndex Index) const noexcept;
	// Index names a type with a loader of its own now: a Core type, or a module type its module has not released (or has
	// registered again since). False for a released module type and an index this registry did not assign.
	[[nodiscard]] bool IsBound (EAssetTypeIndex Index) const noexcept;
	// Index is a bound module type of Image's module: registered from Image, or its Runtime lies in Image (false for an
	// empty image) - ReleaseModule's rule, which the streamable manager's ReleaseImage step applies to slots first.
	[[nodiscard]] bool IsOfImage (EAssetTypeIndex Index, const platform::SModuleImage& Image) const noexcept;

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

/**
 * The accepting registrar member SGameTypeRegistrar::AssetTypes (Engine/GameTypes.h) for the module Context names (M9a
 * decision 8): Add(Type) registers Type->GetInfo() into CAssetTypeRegistry::Get() with RegisterModuleType, the module
 * Context's, and returns whether it was accepted; a null Type, or one whose GetInfo().Runtime is not the object offered,
 * is refused with one warning. Context is kept by address until the module's registration returns. The body ABI v10's
 * MakeAssetTypeRegistrar (Engine/GameModule.cpp) calls; until then it is called by tests only.
 */
[[nodiscard]] FRT_CORE_API SAssetTypeRegistrar MakeModuleAssetTypeRegistrar (const reflect::SRegisterContext& Context);
SAssetTypeRegistrar MakeModuleAssetTypeRegistrar (const reflect::SRegisterContext&& Context) = delete;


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
/**
 * Whether assets of this type are documents that the DataAsset builder builds, and so are loaded, keyed, cooked and named
 * as data assets are: frt.DataAsset, and every asset type that names a DocumentType and leaves DocumentBuilder empty (or
 * names "DataAsset"). frt.DataTable and frt.Material have builders of their own; a type without a DocumentType has no
 * documents. False for an index the registry did not assign. The index is the process-wide registry's; who holds a
 * registry of its own (a streamable manager may be given one) asks by the entry.
 */
[[nodiscard]] FRT_CORE_API bool IsDataAssetKind (EAssetTypeIndex AssetType) noexcept;
[[nodiscard]] FRT_CORE_API bool IsDataAssetKind (const SAssetTypeEntry& Entry) noexcept;
/**
 * Whether records of this reflected type exist only inside other files, as imported sub-assets: frt.Mesh, and every type
 * that no asset type of Core's has as its own (a module's types among them). A query of assets that names such a type
 * brings its sub-assets in; one that names a file's type (frt.Texture, frt.Material) does not. A package asks this too, so
 * it reads the type alone: Core-Test holds the answer against the importer table's main types.
 */
[[nodiscard]] FRT_CORE_API bool IsSubAssetOnlyType (reflect::TypeId Type) noexcept;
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
