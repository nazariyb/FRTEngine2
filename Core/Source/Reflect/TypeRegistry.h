#pragma once

#include <memory>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/StringView.h"
#include "Hash/StableHash.h"
#include "Platform/ModuleImage.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeDesc.h"


/**
 * The process-wide registry of reflected types (design §6.1, §6.3.1), the CComponentRegistry pattern
 * (ECS/ComponentRegistry.h): exported from Core so every module agrees on TypeIds, fixed storage that never touches the
 * TLSF pool (it works before the memory pool exists and after it is gone), registration idempotent by stable name, and
 * nothing kept that points into a module image: names, fields, former names and enum tables are copied at registration,
 * and a released module's entries become released-type stubs (no descriptor, so no function of the image is reachable)
 * until a module registers the name again, which rebinds the same TypeId.
 *
 * Start-up (CEngine::StartUp, and Core-Test's main): RegisterCoreTypes(), then the game module's FrtRegisterGameTypes
 * through MakeTypeRegistrar, then FinalizeRegistrations(), all on the main thread before the asset stage starts.
 * Afterwards the registry is read-only and lock-free until the next module reload's barrier (§6.7): any thread may read
 * an STypeInfo, and every name, field and side array it shows stays where it is for the registry's lifetime. Every
 * registration of a game module after start-up happens behind a worker-pool drain (CGameModule::Load runs a barrier
 * before it registers, also when it released no module).
 *
 * What a type is (STypeInfo) is the registry's own copy, never the module's descriptor: a reader reaches the image's
 * STypeDesc only through STypeInfo::Desc, only while the type is bound, and only for its function pointers (Construct,
 * upgraders, computed tags, validators, container and custom ops). Never cache Desc across a module reload (§6.4).
 *
 * Registration (Register, through a module's registrar): a type is registered with the closure of the descriptors it
 * points at (nested structs, enums, elements, computed tag results), each resolved by name first: a name already bound
 * is that entry (the first registrant wins; Debug asserts the second describes the same schema), so builtins and custom
 * types a module carries copies of resolve to Core's entries and are never the module's (M5 decision 13). Containers and
 * references have no name of their own and are named after their kind and element or target ("Array<Game.FireMode>",
 * "SoftAssetRef<frt.Texture>"). A registration is refused, with a message GetLastErrorText keeps, for a malformed descriptor,
 * a name outside the key grammar ([A-Za-z_][A-Za-z0-9_.-]* for types, [A-Za-z_][A-Za-z0-9_]* for fields, at most
 * MaxNameLength bytes), a duplicate field name, an enum entry's former name that is empty, its own name, listed twice in
 * the entry, or, in any case (the portable fold), another entry's name or former name (M6 decisions 8, Y6; a former name
 * that differs from its own entry's name only in case is allowed), a data asset field serialized as `base` (§6.4), a kind
 * M5 does not support, a Core type that declares functions (decision 17), or a full table.
 *
 * Finalize (FinalizeRegistrations) is incremental: it derives the side arrays of the types registered or rebound since
 * the last call (and of the types that embed them), never recomputing the others' - Core's side arrays are derived once.
 * Each type keeps the pool slots it took: a rebind or a re-derive reuses them while they are large enough, so any number
 * of module reloads (and Core-Test's scoped test types) uses the fixed pools no further than the largest version of
 * each type did.
 * It resolves BaseName and every reference's TargetTypeName (an unknown target, or a row reference to a type that is not
 * a TableRow, refuses the type with a message naming its field), refuses a type whose default value holds a non-null
 * TAssetRef, TSoftAssetRef, TRowRef or TSoftRowRef at any depth, naming the type and the field path (M6 decision 7, §6.4:
 * references live in documents and tables' Defaults:), checks exhaustiveness in Debug (fields and
 * FRT_TRANSIENT members tile sizeof(T); on by default for every role but Plain), and derives per type: the schema record
 * (SchemaHash dev and cook, LayoutHash, DefaultsHash, CodeStamp; Reflect/TypeHashes.cpp), the tag keys (searchable
 * field paths and computed tags, §5.2), the reference fields with their bundles, the REF009 facts, the code-type closure,
 * bWorkerConstructible, the default tag values, the cook-variant default value image (Reflect/CookedWriter.h) and the
 * defaults tree (GetDefaultsTree; a type whose tree does not cook to the image's bytes is refused, M6 decision 15). The
 * default image and tag values come from a temporary instance built and destroyed there: a type whose default
 * constructor allocates from the TLSF pool (a TArray filled by a member initializer) is finalized after the memory pool
 * exists, as CEngine::StartUp does; Core's types allocate nothing when default-constructed.
 */
namespace frt::reflect
{
// Who registers: the module's image (released together, §6.7), the build of its code, its name for messages.
struct SRegisterContext
{
	platform::SModuleImage Image;
	platform::SCodeStamp CodeStamp;
	FStringView ModuleName;
};

/**
 * A type's schema record (§6.3.1, §6.6): what decides whether its records re-gather and its payloads rebuild. BLAKE3-160
 * each. CodeStamp is the registering module's build mixed in only for types whose code closure declares functions
 * (upgraders, computed tags, validators); zero for every other type, and for every Core type (Core types declare no
 * functions in M5).
 */
struct SSchemaRecord
{
	hash::SContentHash SchemaHashDev;
	hash::SContentHash SchemaHashCook;
	hash::SContentHash LayoutHash;
	hash::SContentHash DefaultsHash;
	hash::SContentHash CodeStamp;
	// What gathering reads from the type's closure besides its tag keys and defaults (hashes::ComputeGatherHash): part of
	// the record, so a module reload that changes only a former name, a flag or a Range reports the type changed and the
	// registry compares its TagSchemaHash, which includes this.
	hash::SContentHash GatherHash;

	[[nodiscard]] bool operator== (const SSchemaRecord&) const = default;
};

// One value of a reflected enum, copied: its name and the names it had (FRT_ENUM_FORMER_NAMES, M6 decision 8), which the
// enum text readers accept through FindEnumEntry (Reflect/TreeWalkers.h) and no writer writes.
struct SEnumEntryInfo
{
	FStringView Name;
	int64 Value = 0;
	std::span<const FStringView> FormerNames;
};

/**
 * A field as the registry keeps it, one per descriptor field and in the same order (STypeInfo::Desc->Fields[i] is the
 * same field while bound): copied names, resolved TypeId. A FRT_TRANSIENT member has Type InvalidTypeId and the
 * Transient flag; only its extent is known.
 */
struct SFieldInfo
{
	FStringView Name;
	TypeId Type = InvalidTypeId;
	uint32 Offset = 0u;
	uint32 Size = 0u;
	EFieldFlags Flags = EFieldFlags::None;
	FStringView Bundle;
	std::span<const FStringView> FormerNames;
	FStringView KeyField;                   // meta::Keyed: the key field of a keyed array's element (every configuration)
};

// A computed tag as the registry keeps it (meta::ComputedTag); Desc->ComputedTags[i] holds its function while bound.
struct SComputedTagInfo
{
	FStringView Key;
	TypeId Result = InvalidTypeId;
	EFieldFlags Flags = EFieldFlags::None;
	FStringView Unit;
};

// A FieldPath entry that steps into the struct's base (at offset 0) instead of naming a field.
inline constexpr uint16 FieldPathBaseStep = 0xFFFFu;

/**
 * One tag key of a struct type's table (§5.2 tag sources), in column order: the searchable field paths depth first in
 * descriptor order (a base's fields first), then the computed tags. FieldPath walks from the record type down, one
 * field index per level into that level's struct (an array's, optional's or nested struct's element type; containers
 * add no entry), FieldPathBaseStep for a step into the base; a computed
 * tag has no path and ComputedTag set. The default value is the field's in the default instance, when it has one a
 * scalar tag can hold (none under an array, an empty optional or for a row reference).
 */
struct STagKeyInfo
{
	FStringView Name;                       // "Damage", "FireModes.Name", "DPS"
	assets::ETagType Type = assets::ETagType::None;
	assets::ETagFlags Flags = assets::ETagFlags::None;   // MultiValue, CookTag, EditorOnly
	TypeId ValueType = InvalidTypeId;       // the leaf's type: the enum of an Enum tag, a custom type, a tag's result
	FStringView Unit;                       // a field's meta::Unit is editor data (empty without it); a computed tag's is not
	std::span<const uint16> FieldPath;
	int32 ComputedTag = -1;
	bool bHasDefault = false;
	uint64 DefaultBits = 0u;                // STagValue's Bits encoding
	FStringView DefaultText;                // String and Name tags
};

// A reference field reachable from a struct type (§6.3.1 "reference-field indices"), with its effective bundle.
struct SReferenceInfo
{
	FStringView Path;                       // "Icon", "FireModes.Tracer"
	EKind Kind = EKind::AssetRef;
	TypeId Target = InvalidTypeId;
	FStringView Bundle;                     // meta::Bundle of the field or the nearest enclosing field that has one
	EFieldFlags Flags = EFieldFlags::None;  // the field's, with EditorOnly and NoCook of enclosing fields
	std::span<const uint16> FieldPath;
	bool bMulti = false;                    // under an array, string map or optional
};

/**
 * A registered type as the registry keeps it: every name a copy in registry storage, every type it names resolved to a
 * TypeId. Desc is the registering image's descriptor, for its function pointers only, and only while bound (null for a
 * released type's stub and a refused type): never cache it across a module reload (§6.4). The side arrays are derived
 * by Finalize (bFinalized) and survive a release, so records of a released type keep their columns.
 */
struct STypeInfo
{
	FStringView Name;
	TypeId Id = InvalidTypeId;
	EKind Kind = EKind::Struct;
	ETypeRole Role = ETypeRole::Plain;
	uint32 Version = 1u;
	uint32 Size = 0u;
	uint32 Alignment = 0u;
	EFieldFlags Flags = EFieldFlags::None;  // type-level (Flow, CookRowTags)
	FStringView PrimaryAlias;
	FStringView Module;                     // the registering module's name ("Core" for Core's types)
	TypeId Base = InvalidTypeId;
	TypeId Element = InvalidTypeId;         // Array, StringMap, Optional
	TypeId Target = InvalidTypeId;          // references
	std::span<const SFieldInfo> Fields;
	std::span<const FStringView> FormerTypeNames;
	std::span<const uint32> UpgradeVersions;           // FromVersion of each upgrader, in order
	std::span<const SEnumEntryInfo> EnumEntries;       // Enum, Flags: declaration order
	uint8 EnumUnderlyingSize = 0u;
	bool bEnumSigned = false;
	std::span<const SComputedTagInfo> ComputedTags;

	// Derived by Finalize.
	SSchemaRecord Schema;
	// The record before the last Finalize that derived this type (all zero for a type derived once): after a module
	// reload, the types of the reloaded module whose Schema differs from it are SModuleLoadInfo::ChangedTypes. A
	// registration that rebinds a released type keeps its old Schema until Finalize, which moves it here.
	SSchemaRecord PreviousSchema;
	std::span<const STagKeyInfo> TagKeys;
	std::span<const SReferenceInfo> References;
	std::span<const TypeId> CodeTypeClosure;  // the types whose code a payload runs: itself, base, nested, containers, custom
	std::span<const uint8> DefaultImage;      // cook-variant default value image (a struct's; empty for other kinds)
	// XXH3 of the editor-data rules of the type's own fields that gathering checks (meta::Range's Min and Max, meta::
	// AllowedTypes), each keyed by its field's serialized name (FRT_TRANSIENT members have none); 0 for a type with none
	// and in a build without editor data. Copied out of the
	// descriptor while bound, so a released type's stub keeps it (hashes::ComputeGatherHash reads it).
	uint64 EditorRulesHash = 0u;

	bool bBound = false;
	bool bCore = false;
	bool bRefused = false;                  // registration or finalize failed (GetLastErrorText said why); never bound
	bool bFinalized = false;
	bool bHasRefs = false;
	bool bHasBundles = false;
	bool bHasFunctions = false;             // its code closure declares upgraders, computed tags or validators
	bool bWorkerConstructible = false;      // nothing in its closure uses TLSF (no TArray, no owning transient)
	bool bHardRefInRow = false;             // REF009: a TableRow type reaches a hard reference
	bool bHardRowRefInPrimary = false;      // REF009: a Primary type reaches a hard row reference
	const STypeDesc* Desc = nullptr;
};

// Find's answer: the type, and whether Name was one of its FormerTypeNames (the record is LoadedThroughRedirect).
struct STypeLookup
{
	TypeId Type = InvalidTypeId;
	bool bThroughRedirect = false;
};

class FRT_CORE_API CTypeRegistry
{
public:
	static constexpr uint32 MaxTypes = 2048u;
	static constexpr uint32 MaxFields = 32768u;
	static constexpr uint32 MaxEnumEntries = 4096u;
	static constexpr uint32 MaxNameLength = 95u;

	// The capacities of one registry: the process-wide one has the defaults; capacity tests build a small local one.
	struct SLimits
	{
		uint32 MaxTypes = CTypeRegistry::MaxTypes;
		uint32 MaxFields = CTypeRegistry::MaxFields;
		uint32 MaxEnumEntries = CTypeRegistry::MaxEnumEntries;
		uint32 MaxNameBytes = 1u << 21u;
		uint32 MaxTagKeys = 32768u;
		uint32 MaxReferences = 16384u;
		uint32 MaxPathEntries = 1u << 17u;
		uint32 MaxClosureEntries = 1u << 16u;
		uint32 MaxDefaultImageBytes = 1u << 21u;
		uint32 MaxNameListEntries = 16384u;  // former names (types', fields', enum entries'), upgrade versions, computed tags
		uint32 MaxModules = 64u;
	};

	// The process-wide instance. Capacity and refusal tests build a local one instead.
	[[nodiscard]] static CTypeRegistry& Get ();

	CTypeRegistry () noexcept;
	explicit CTypeRegistry (const SLimits& Limits) noexcept;
	~CTypeRegistry ();
	CTypeRegistry (const CTypeRegistry&) = delete;
	CTypeRegistry& operator= (const CTypeRegistry&) = delete;

	// Main thread. Idempotent by name; registers the same-image closure of Desc. InvalidTypeId when refused (the
	// message says why, GetLastErrorText keeps it). One exception to the id being final at once: a type that took back
	// the TypeId of a released type renamed from it moves to a new id at the next Finalize when that renamed type's own
	// name registered too (un-renaming loses to the exact name, §6.1), and the renamed type takes the id back.
	TypeId Register (const STypeDesc& Desc, const SRegisterContext& Context);
	// Main thread: Core's own types (RegisterCoreTypes): no module image (never released), module "Core", and no
	// functions (decision 17: refused, and asserted).
	TypeId RegisterCore (const STypeDesc& Desc);
	// Main thread: derives the side arrays of the types registered or rebound since the last call.
	void Finalize ();

	// By name (byte for byte) and FormerTypeNames: a bound type of that name, else a bound type renamed from it, else the
	// released stub of that name, else a released type renamed from it.
	[[nodiscard]] STypeLookup Find (FStringView Name) const noexcept;
	// Null for an id this registry never assigned.
	[[nodiscard]] const STypeInfo* Get (TypeId Type) const noexcept;
	[[nodiscard]] bool IsBound (TypeId Type) const noexcept;
	[[nodiscard]] uint32 GetCount () const noexcept;
	// Moves with every Finalize and every ReleaseModule: what was derived from the types is current while it is the same.
	[[nodiscard]] uint32 GetGeneration () const noexcept;
	// Main thread, lazily constructed (CRT memory, aligned); null for an unbound type or one that cannot be constructed.
	// Destroyed when its module is released.
	[[nodiscard]] const void* GetDefaultInstance (TypeId Type);
	// The type's C++ default value as a full tree (WriteDefaultValueTree of the default instance: every serialized field,
	// meta::Deprecated ones included; every reference null, as M6 decision 7 requires), derived at finalize from the same
	// temporary instance as the default image, so that any thread reads it with no instance: the asset pipeline's gatherer
	// takes what a document leaves out from it (Assets/Pipeline/Gather.cpp), and WriteCookedFromTree on a builder's worker
	// (M6 decision 15). Finalize refuses a type whose tree would not cook to the instance's bytes in either variant (the
	// default image's in Cook; Dev's, which keeps EditorOnly fields, alongside). Kept, like the side arrays, until the type
	// is finalized again. Invalid for a type that is no finalized struct.
	[[nodiscard]] HDataNode GetDefaultsTree (TypeId Type) const noexcept;

	// The module-release barrier's ReleaseTypes/ReleaseModule work for Image (§6.7): default instances destroyed, every
	// type the module registered (the closure included) a released-type stub, its side arrays kept. A type belongs to
	// the module whose context registered it, or whose descriptor lies inside Image. A type of Image that a bound type of
	// another module still uses (a container or reference both name, a struct both define: the first registrant owned
	// it) is rebound at once with that module's copy of its descriptor, under the same TypeId, and finalized.
	void ReleaseModule (const platform::SModuleImage& Image);
	// Whether ReleaseModule(Image) would release Type: a bound, non-Core type that Image's module registered or whose
	// descriptor lies inside Image. False for an empty image. For the barrier's listeners that must find the image's types
	// before ReleaseModule runs (the streamable manager's ReleaseImage phase, §6.7 step 5), with the same rule.
	[[nodiscard]] bool IsOfImage (TypeId Type, const platform::SModuleImage& Image) const noexcept;
	// The barrier's Verify phase (Debug; any build that calls it): asserts that no entry - descriptor, every copied
	// name, default instance, side array - keeps a pointer into Image. True when nothing was found.
	bool VerifyReleased (const platform::SModuleImage& Image) const;

	// The last refusal's message ("" when none), and how many there were.
	[[nodiscard]] FStringView GetLastErrorText () const noexcept;
	[[nodiscard]] uint32 GetErrorCount () const noexcept;

	// Core-Test only: makes Type's descriptor pointer Address, so VerifyReleased's death test has a pointer into an image
	// to find. Never called by engine code.
	void PlantPointerForTest (TypeId Type, const void* Address);

	struct SStorage;

private:
	TypeId RegisterDescriptor (const STypeDesc& Desc, uint32 Module, uint32 Depth);
	uint32 FindOrAddModule (const SRegisterContext& Context, bool bCore);

	std::unique_ptr<SStorage> Storage;
};

// Registers Core's types: builtins, custom value types, frt.DataTable, the import-facts types, then the asset types
// (assets::RegisterCoreAssetTypes). Main thread, once, before any module registers; needs no memory pool.
FRT_CORE_API void RegisterCoreTypes ();

// The registrar a module's FrtRegisterGameTypes receives (SGameTypeRegistrar::Types): Register calls
// CTypeRegistry::Get().Register(Type, Context). The registrar keeps Context by address, so Context must outlive the
// registrar's use; a temporary cannot bind (the rvalue overload is deleted).
[[nodiscard]] FRT_CORE_API STypeRegistrar MakeTypeRegistrar (const SRegisterContext& Context);
STypeRegistrar MakeTypeRegistrar (const SRegisterContext&& Context) = delete;

// CTypeRegistry::Get().Finalize(), then core_types resolved by name. Main thread; needs no memory pool (fixed storage
// only, like registration: Core-Test's main calls it before any pool exists). Default instances stay lazy
// (GetDefaultInstance), so nothing TLSF-backed is kept here.
FRT_CORE_API void FinalizeRegistrations ();

/**
 * The TypeIds of the reflected types Core's own code writes into records (the import-facts types, frt.DataTable),
 * resolved by name at FinalizeRegistrations: never assumed equal to the asset-type indices (EAssetTypeIndex). Main
 * thread writes it once; read-only afterwards. InvalidTypeId before FinalizeRegistrations.
 */
struct SCoreTypeIds
{
	TypeId Unknown = InvalidTypeId;
	TypeId Raw = InvalidTypeId;
	TypeId Texture = InvalidTypeId;
	TypeId Model = InvalidTypeId;
	TypeId Mesh = InvalidTypeId;
	TypeId Material = InvalidTypeId;
	TypeId InputActionMap = InvalidTypeId;
	TypeId InputAction = InvalidTypeId;
	TypeId DataTable = InvalidTypeId;
};

namespace core_types
{
[[nodiscard]] FRT_CORE_API const SCoreTypeIds& Get () noexcept;

// frt.DataTable's stable name: the Document importer, GatherFromTree, EmitDocument and the JSON Schema writer recognise
// the table document type by the TypeId this name resolves to (core_types::Get().DataTable).
inline constexpr FStringLiteral DataTableName = "frt.DataTable";
}

/**
 * The schema record's hashes (design §6.3.1; Reflect/TypeHashes.cpp), over the registry's copy of a type, never its
 * descriptor. Each is BLAKE3-160 in derive-key mode under its own context ("FRT reflect schema v1", ...), so the bytes
 * below are frozen by a golden test (Core-Test/Reflect/TypeHashTest.cpp) and changing them is a format change.
 * - SchemaHash (dev and cook): names, kinds, versions, element and target names, enum entries and the base's schema,
 *   closed over nested types (a type met again below itself contributes its name only) and each keyed array's
 *   key field; the cook variant leaves out EditorOnly fields. No offsets: the cooked stream is descriptor-ordered. None
 *   of the hashes depends on the build configuration.
 * - LayoutHash: the dev SchemaHash's walk plus each type's size and alignment and each field's offset and size,
 *   FRT_TRANSIENT members included (in-place rows, §8.13).
 * - DefaultsHash: the type's cook-variant default value image (STypeInfo::DefaultImage) and the version and upgrader
 *   versions of every type in its code closure.
 * - GatherHash: what gathering (Assets/Pipeline/Gather.cpp) reads from the structs of the type's code closure besides
 *   the tag keys and defaults: per serialized field its name, its type's shape (the kind; through an array, string map
 *   or optional the element's shape; an enum's or flags' entries, names, values and former names, which DATA004 checks
 *   (writer "FRT reflect gather v3" since the former names, M6 decision 8); a reference's
 *   target, which REF003 checks, by its first former type name if it has one, else its name (a rename through
 *   FormerTypeNames keeps it); a custom type's name; for a struct the kind alone, since the closure covers its
 *   fields, so renaming a nested struct through FormerTypeNames changes nothing), its gather-relevant flags (EditorOnly,
 *   Searchable, NotSearchable, Required, Unique, Instanceable, NoCook, TagAsName; and RuntimeIndex, which gathering does
 *   not read: a cooked table lists that field's values, so a module reload must find the type changed; an FRT_TRANSIENT
 *   member has no entry), its bundle, key field and former names; per struct STypeInfo::EditorRulesHash
 *   (meta::Range, meta::AllowedTypes); and a byte saying whether the build has editor data. Unlike the others it depends
 *   on the build configuration, by design: it is compared only within one build (a module reload) and through the
 *   registry's TagSchemaHash (a snapshot of this build's), never with a cooked runtime.
 * The record's CodeStamp is the registering module's (when the type has functions), copied, not hashed.
 */
namespace hashes
{
[[nodiscard]] FRT_CORE_API hash::SContentHash ComputeSchemaHash (const CTypeRegistry& Registry, TypeId Type, bool bCook);
[[nodiscard]] FRT_CORE_API hash::SContentHash ComputeLayoutHash (const CTypeRegistry& Registry, TypeId Type);
[[nodiscard]] FRT_CORE_API hash::SContentHash ComputeDefaultsHash (const CTypeRegistry& Registry, TypeId Type);
[[nodiscard]] FRT_CORE_API hash::SContentHash ComputeGatherHash (const CTypeRegistry& Registry, TypeId Type);
}
}
