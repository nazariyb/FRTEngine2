#pragma once

#include <array>
#include <limits>
#include <span>
#include <vector>

#include "BuildConfig.h"
#include "Core.h"
#include "CoreTypes.h"
#include "Enum.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/DataTree.h"


/**
 * Reflection descriptors (design §6.3.1): what a reflected struct, enum, container, reference or custom value type looks
 * like, as flat constexpr tables the declaring module's image holds (FRT_REFLECT_STRUCT, Reflect/ReflectMacros.h) and
 * reflect::CTypeRegistry copies at registration (Reflect/TypeRegistry.h). Everything here is a POD aggregate built at
 * compile time: no constructor runs, nothing allocates, and an FStringLiteral member is built at the macro site (the
 * consteval rule of Enum.h's FRT_ENUM_ENTRY), never inside a forwarding call or a conditional operator (C7595 on 14.38).
 *
 * Module ABI since v8 (Engine/GameModule.h): a game image hands these to Core through SGameTypeRegistrar
 * (Engine/GameTypes.h), Core calls the function pointers they hold, and the image calls the exported accessors of
 * HDataNode and CDataTreeBuilder from its builtin custom ops. So every struct below, SComputedValue, SValidateContext with
 * SValidateLookup, the opaque handles SDataNodeRef and SUpgradeContext, and STypeRegistrar are layout-pinned by
 * Core-Test/Engine/GameModuleAbiTest.cpp: a layout edit fails to compile there until FRT_GAME_API_VERSION is bumped.
 *
 * Nothing in the registry keeps a pointer into an image: names, fields, former names and enum tables are copied, and
 * the descriptor itself is reached only through the registry's STypeInfo while its image is bound, for its function
 * pointers (§6.4: never a cached descriptor pointer).
 */


// The editor metadata of a field (display name, tooltip, ranges, UI hints, a per-field validator) is compiled where
// developer tools are: SFieldMeta exists only there. SFieldDesc::Meta exists in every configuration (null where there
// is no metadata), so the descriptors' layout is the same in all of them.
#ifndef FRT_WITH_EDITOR_DATA
#define FRT_WITH_EDITOR_DATA FRT_WITH_DEV_TOOLS
#endif


namespace frt::reflect
{
class CDataTreeEdit;
struct STypeDesc;
struct SValidateContext;

/**
 * A reflected type's runtime index: like ComponentId, assigned at registration and never serialized (files, snapshots
 * and journals store type names and remap them at load, §5.3).
 */
using TypeId = uint16;
inline constexpr TypeId InvalidTypeId = 0xFFFFu;

// The layout of the descriptor structs below. Registration refuses, in every configuration, a descriptor whose
// LayoutVersion differs (CTypeRegistry::RegisterDescriptor): it guards a descriptor layout change within one ABI
// version (the KeyField amendment 0e26536 kept FRT_GAME_API_VERSION 8), which the ABI check cannot see.
inline constexpr uint32 ReflectLayoutVersion = 2u;

/**
 * What a value is. The text, cooked and registry forms of each kind are §6.3.3's table. Never persisted as a number:
 * the schema lock writes the names (the reflection below).
 */
enum class EKind : uint8
{
	Bool, Int8, Int16, Int32, Int64, UInt8, UInt16, UInt32, UInt64, Float, Double,
	String,                   // FString, UTF-8
	Enum, Flags,              // FRT_DECLARE_ENUM_REFLECTION / FRT_DECLARE_FLAG_ENUM, written by name
	Struct,                   // nested reflected struct, by value
	Array,                    // TArray<T>; with meta::Keyed a keyed set (§6.3.3)
	StringMap,                // TStringMap<T>, keys written sorted
	Optional,                 // std::optional<T>
	AssetRef, SoftAssetRef,   // TAssetRef<T>, TSoftAssetRef<T> (Assets/AssetRef.h)
	RowRef, SoftRowRef,       // TRowRef<TRow>, TSoftRowRef<TRow>
	Custom,                   // SCustomOps: SColor, Vector2f/3f/4f, Quaternion, STransform, SGuid
	// Reserved by the gameplay addendum (M5 brief [G2], [G3]) so they are v8 ABI; CTypeRegistry refuses a field of
	// any of them in M5. EntityRef: a reference to an entity of a world or prefab document. GameplayTag: one name of
	// the gameplay tag dictionary; GameplayTagContainer: a set of them, written as a sorted sequence of names. Both
	// resolve to process-local indices at load and are never persisted as indices.
	EntityRef,
	GameplayTag, GameplayTagContainer
};

inline constexpr uint32 KindCount = static_cast<uint32>(EKind::GameplayTagContainer) + 1u;

// DataAsset: may be a .frt document's $type (§6.2). TableRow: the rows of a frt.DataTable ($rowType). ImporterSettings:
// an importer's settings in a .meta or a rule file (§3.5.2, §7.5). Component: an ECS component (reserved by the
// gameplay addendum [G1], unused in M5): exhaustive like DataAsset and TableRow, its fields searchable only with
// meta::Searchable, and never a document's $type (TYPE001, wrong role).
enum class ETypeRole : uint8
{
	Plain,
	DataAsset,
	TableRow,
	ImporterSettings,
	Component
};

/**
 * Per-field attributes (meta::...). On STypeDesc::Flags, the type-level ones (Flow: the struct is written in flow style
 * wherever it appears; CookRowTags, which only a type has). AnalyzeRelevant and TagAsName are the M5 additions to §6.3.1's list.
 */
enum class EFieldFlags : uint32
{
	None = 0,
	Transient       = 1u << 0,  // declared so the exhaustiveness check accounts for it; never serialized or shown
	EditorOnly      = 1u << 1,  // stripped from the cooked stream and the cook SchemaHash
	Searchable      = 1u << 2,  // a typed registry tag (§5.2); the default for DataAsset/TableRow fields
	NotSearchable   = 1u << 3,  // opt-out for large strings and blobs in DataAsset/TableRow types
	CookTag         = 1u << 4,  // the tag ships in the cooked registry (§5.10; implies Searchable)
	RuntimeIndex    = 1u << 5,  // table rows: cooked secondary index inside the table (§8.13)
	Required        = 1u << 6,  // refs set, strings non-empty, arrays non-empty
	Unique          = 1u << 7,  // table rows: value unique within the table
	Deprecated      = 1u << 8,  // read, never written; the validator lists users
	Instanceable    = 1u << 9,  // nested struct overrides per sub-field instead of replace-whole
	Flow            = 1u << 10, // written in YAML flow style
	DisplayOrder    = 1u << 11, // table rows: designer order for grids
	NoCook          = 1u << 12, // reference not followed by the cook (UE "Untracked")
	AnalyzeRelevant = 1u << 13, // importer settings: the value enters the AnalyzeHash (a change re-analyzes the file)
	TagAsName       = 1u << 14, // an FString field (or TArray<FString>, MultiValue) gathers as ETagType::Name, interned
	CookRowTags     = 1u << 15, // on a TableRow type: its CookTag columns ship in the cooked registry, for runtime row queries
};

[[nodiscard]] constexpr EFieldFlags operator| (EFieldFlags A, EFieldFlags B) noexcept
{
	return static_cast<EFieldFlags>(static_cast<uint32>(A) | static_cast<uint32>(B));
}

[[nodiscard]] constexpr EFieldFlags operator& (EFieldFlags A, EFieldFlags B) noexcept
{
	return static_cast<EFieldFlags>(static_cast<uint32>(A) & static_cast<uint32>(B));
}

[[nodiscard]] constexpr EFieldFlags operator~ (EFieldFlags A) noexcept
{
	return static_cast<EFieldFlags>(~static_cast<uint32>(A));
}

constexpr EFieldFlags& operator|= (EFieldFlags& A, EFieldFlags B) noexcept
{
	return A = A | B;
}

// Any bit of Mask set in Flags (false for an empty Mask).
[[nodiscard]] constexpr bool HasAnyFlags (EFieldFlags Flags, EFieldFlags Mask) noexcept
{
	return static_cast<uint32>(Flags & Mask) != 0u;
}

// How an inspector edits a field (meta::Ui).
enum class EUiHint : uint8
{
	Default,
	Color,
	Radians,
	Multiline,
	Slider,
	AssetThumbnail
};

// SFieldMeta's "no bound": a range end that is NaN is not checked.
inline constexpr double NoLimit = std::numeric_limits<double>::quiet_NaN();


/**
 * A computed tag's result, or a custom value's tag (SCustomOps::GetTag), as it crosses from a module's function into
 * Core: Bits holds bool (0/1), integers (two's complement), float and double (IEEE bits of the double), enums (the
 * value) and asset references (the target's SAssetId64, as the registry's AssetRef tags hold it); FString results go in
 * Text. A row reference (16 bytes: table and row id) does not fit Bits, so RowRef and SoftRowRef are not a computed
 * tag's or a custom value's tag result type in M5 (meta::ComputedTag static_asserts it); a later version may define
 * their encoding without changing this layout. The registry converts it to its own assets::STagValue
 * (Registry/RegistryTypes.h), which is not module ABI.
 */
struct SComputedValue
{
	uint64 Bits = 0u;
	FString Text;
};


#if FRT_WITH_EDITOR_DATA
// Editor metadata of a field: everything an inspector, a validator's layer 1 and the JSON Schema writer read that a
// cooked game never needs.
struct SFieldMeta
{
	FStringLiteral DisplayName, Tooltip, Category, Unit;
	double Min = NoLimit, Max = NoLimit, UiMin = NoLimit, UiMax = NoLimit, Step = 0.0;
	EUiHint Ui = EUiHint::Default;                                          // Color, Radians, Multiline, Slider, AssetThumbnail
	std::span<const FStringLiteral> AllowedTypes;                           // narrows TAssetRef<SItemData> to some derived types
	bool (*Validate)(const void* Value, SValidateContext& Ctx) = nullptr;   // meta::Validate on the field
};
#else
struct SFieldMeta;
#endif


/**
 * One serialized member. Type points at a descriptor in the same image or at a header-inline builtin (every image has
 * an identical copy of those), never across a DLL boundary: the address of dllimport data is not a constant expression.
 */
struct SFieldDesc
{
	FStringLiteral Name;               // serialized name: explicit (meta::Name), default = member name
	const STypeDesc* Type = nullptr;   // same-image or header-inline builtin descriptor only
	uint32 Offset = 0u;
	EFieldFlags Flags = EFieldFlags::None;
	FStringLiteral Bundle;   // meta::Bundle; empty = inherit the parent field's bundle
	std::span<const FStringLiteral> FormerNames;
	const SFieldMeta* Meta = nullptr;   // null when FRT_WITH_EDITOR_DATA == 0 or the field has none
	// meta::Keyed("Name"): the array is a keyed set (§6.3.3), written as a map keyed by that string field of its element.
	// In every configuration, not in SFieldMeta: the key decides the text and cooked forms and the schema hashes.
	FStringLiteral KeyField;
};


// ---- Upgraders (§6.6): pure functions on the document's tree, run before anything typed reads it ----


/**
 * A node of a document being upgraded or written: the working copy (CDataTreeEdit, Reflect/DataTreeEdit.h) and a node
 * id that stays valid across edits of other nodes. An upgrader receives the object it upgrades (a data asset's root, a
 * table row) and edits it in place through these functions; the tree's own class is not ABI, so this handle is all a
 * module sees of it. Get* read a key of this map (Default when absent or not of that type, by HDataNode's strict
 * rules); Set* create or replace a key of this map, keeping its position when it exists; Find takes a '.'-separated
 * path as HDataNode::Find does. Every call on an invalid handle is a no-op returning the empty answer or false.
 *
 * Aliasing. Every FStringView and SDataNodeRef argument may refer into this same tree (a key or a text read from it, one
 * of its nodes): a call copies what it reads before it changes anything, so Obj.SetString("New", Obj.GetString("Old",
 * "")) and Obj.Rename("a", Obj.GetValue(0).GetText()) are well defined. SetSubtree copies Source's subtree first, then
 * replaces Key's value, so Source may be that value itself, a node below it (Obj.SetSubtree("a", Obj.Find("a.b")) hoists
 * b into a), or this node or one of its ancestors (the copy is of the tree as it was before the call).
 *
 * Lifetime. The views GetKey, GetText and GetString return are valid until the next edit of the tree. A handle stays
 * valid across edits of other nodes, and Rename keeps the value's node. A node that is removed (Remove, RemoveAt), or
 * replaced (its key given another value by Set*, AddMap, AddSequence or SetSubtree), is gone together with every node
 * below it: CDataTreeEdit never reuses a node id, so a handle to a gone node answers every call as an invalid handle
 * does (IsValid false) and never reaches another node. A handle is not used after its CDataTreeEdit finished or died.
 *
 * Implemented in Core (Reflect/DataNodeRef.cpp), so a module calls them through Core's exports.
 */
struct SDataNodeRef
{
	CDataTreeEdit* Tree = nullptr;
	uint32 Node = 0u;

	// A node that exists: false for a default handle and for a removed or replaced node.
	[[nodiscard]] FRT_CORE_API bool IsValid () const noexcept;

	[[nodiscard]] FRT_CORE_API EDataNodeKind GetKind () const noexcept;
	[[nodiscard]] FRT_CORE_API SDataNodeRef Find (FStringView Path) const noexcept;
	[[nodiscard]] FRT_CORE_API bool Has (FStringView Key) const noexcept;

	// A map's entries or a sequence's items, in order.
	[[nodiscard]] FRT_CORE_API uint32 GetCount () const noexcept;
	// Empty for a sequence. Valid until the next edit of the tree.
	[[nodiscard]] FRT_CORE_API FStringView GetKey (uint32 Index) const noexcept;
	[[nodiscard]] FRT_CORE_API SDataNodeRef GetValue (uint32 Index) const noexcept;
	// This node's scalar text; empty for anything else. Valid until the next edit of the tree.
	[[nodiscard]] FRT_CORE_API FStringView GetText () const noexcept;

	[[nodiscard]] FRT_CORE_API bool GetBool (FStringView Key, bool Default) const;
	[[nodiscard]] FRT_CORE_API int64 GetInt64 (FStringView Key, int64 Default) const;
	[[nodiscard]] FRT_CORE_API double GetDouble (FStringView Key, double Default) const;
	// Valid until the next edit of the tree.
	[[nodiscard]] FRT_CORE_API FStringView GetString (FStringView Key, FStringView Default) const;

	FRT_CORE_API bool SetBool (FStringView Key, bool Value) const;
	FRT_CORE_API bool SetInt64 (FStringView Key, int64 Value) const;
	FRT_CORE_API bool SetDouble (FStringView Key, double Value) const;
	FRT_CORE_API bool SetString (FStringView Key, FStringView Value) const;
	FRT_CORE_API bool SetNull (FStringView Key) const;
	// Key's value replaced by a copy of Source's subtree (Source may be in the same tree): re-keying and moving.
	FRT_CORE_API bool SetSubtree (FStringView Key, SDataNodeRef Source) const;
	FRT_CORE_API bool Remove (FStringView Key) const;
	// The entry keeps its value and position under NewKey; false when NewKey exists or Key does not.
	FRT_CORE_API bool Rename (FStringView Key, FStringView NewKey) const;
	// A new empty map or sequence under Key (replacing its value), or appended to this sequence.
	FRT_CORE_API SDataNodeRef AddMap (FStringView Key) const;
	FRT_CORE_API SDataNodeRef AddSequence (FStringView Key) const;
	FRT_CORE_API SDataNodeRef AppendMap () const;
	FRT_CORE_API bool AppendString (FStringView Value) const;
	FRT_CORE_API bool RemoveAt (uint32 Index) const;
};


/**
 * What an upgrader may ask of the run it is part of: which version it upgrades from, the type's current version, the
 * whole document (a row's upgrader may read the table's Defaults), and a way to report a problem with its field path.
 * Opaque: Impl is Core's (Reflect/Upgrade.cpp).
 */
struct SUpgradeContext
{
	void* Impl = nullptr;

	[[nodiscard]] FRT_CORE_API uint32 GetFromVersion () const noexcept;
	[[nodiscard]] FRT_CORE_API uint32 GetTypeVersion () const noexcept;
	[[nodiscard]] FRT_CORE_API SDataNodeRef GetDocument () const noexcept;
	FRT_CORE_API void Report (ESeverity Severity, FStringView FieldPath, FStringView Message) const;
};


// meta::Upgrade(From, &Fn): turns a FromVersion tree into FromVersion + 1. False: the document cannot be upgraded (the
// upgrader reported why).
struct SUpgradeStep
{
	uint32 FromVersion = 0u;
	bool (*Upgrade)(SUpgradeContext& Ctx, SDataNodeRef Object) = nullptr;
};


// ---- Computed tags, enums, containers, custom value types ----


/**
 * meta::ComputedTag<&Fn>("Key", attrs...): a registry tag computed from a typed instance (the temporary one gathering
 * builds, design decision 11). Result is the header-inline builtin descriptor of Fn's return type (bool, an integer, a
 * float, an enum, FString or an asset reference; never a row reference, SComputedValue), so the tag's column exists once
 * the type is finalized. Compute fills Out and returns false when the object has no value for it (the tag is then
 * absent).
 */
struct SComputedTagDesc
{
	FStringLiteral Key;
	const STypeDesc* Result = nullptr;
	bool (*Compute)(const void* Object, SComputedValue& Out) = nullptr;
	EFieldFlags Flags = EFieldFlags::None;   // CookTag, EditorOnly, TagAsName
	FStringLiteral Unit;
};


// One value of a reflected enum, bridged from TEnumTraits<E>::Entries (Enum.h). Value: the enumerator's value,
// sign-extended from a signed underlying type. FormerNames (module ABI v9, M6 decision 8): names the entry had, which
// every enum text reader accepts as a redirect while writers write Name; declared next to the enum through one attribute
// of the enum macro family (piece F6), and empty for every declaration without it, so an aggregate { Name, Value } still
// compiles unchanged.
struct SEnumEntry
{
	FStringLiteral Name;
	int64 Value = 0;
	std::span<const FStringLiteral> FormerNames;
};


struct SEnumDesc
{
	std::span<const SEnumEntry> Entries;   // declaration order
	uint8 UnderlyingSize = 0u;             // bytes
	bool bSigned = false;
	bool bFlags = false;   // FRT_DECLARE_FLAG_ENUM: written as a list of names
};


/**
 * Element access for TArray<T>, TStringMap<T> and std::optional<T>, instantiated in the image that uses the container
 * (so they leave with it). The generic walkers (Reflect/TreeWalkers.h) read and write the elements through the element
 * descriptor; a container needs nothing else. GetElement/GetMutableElement: an array's Index-th element, an optional's
 * value (Index 0, while engaged); null for a string map. ForEach visits every element: an array's or an optional's in
 * order, with Key empty; a string map's in the byte order of its keys (the op sorts them, in memory that is not TLSF's),
 * never in the map's own order, so whatever hashes, cooks or gathers a map in visit order gets the same result from two
 * equal maps however they were filled. Find: a string map's element for Key, else null.
 * Add: a default-constructed element, appended to an array, emplaced in an optional (replacing its value), or inserted
 * under Key in a string map (the existing one when Key is present). Reserve: arrays only (null otherwise).
 */
struct SContainerOps
{
	uint32 (*GetCount)(const void* Container) = nullptr;
	const void* (*GetElement)(const void* Container, uint32 Index) = nullptr;
	void* (*GetMutableElement)(void* Container, uint32 Index) = nullptr;
	void (*ForEach)(
		const void* Container,
		void* User,
		void (*Visit)(void* User, FStringView Key, const void* Element)) = nullptr;
	const void* (*Find)(const void* Container, FStringView Key) = nullptr;
	void (*Clear)(void* Container) = nullptr;
	void (*Reserve)(void* Container, uint32 Count) = nullptr;
	void* (*Add)(void* Container, FStringView Key) = nullptr;
};


/**
 * A custom value type (SColor, vectors, Quaternion, STransform, SGuid): its own text, cooked and tag forms. Never over an
 * archive: the text form reads through HDataNode and writes through CDataTreeBuilder (both exported, accessor-only), the
 * cooked form reads a byte span and appends to a byte vector.
 * - ReadTree: Value from Node (§6.3.3: a flow sequence for the builtins); false with *OutMessage set (when OutMessage is
 *   not null) when the node does not hold one. The caller makes the diagnostic, with its code, subject and position, so
 *   SDiagnostic is not module ABI.
 * - WriteTree: Value as one node at the builder's current position.
 * - ReadCooked: Value from the front of Bytes; the bytes read, 0 when they are malformed. WriteCooked appends.
 * - Equals: the same value (overrides are written only where a value differs from its baseline, §6.5).
 * - TagResult, GetTag: the builtin descriptor of the tag's value and the value; TagResult null: no tag (hidden). Never a
 *   row reference (SComputedValue).
 */
struct SCustomOps
{
	bool (*ReadTree)(HDataNode Node, void* Value, FString* OutMessage) = nullptr;
	bool (*WriteTree)(const void* Value, CDataTreeBuilder& Out) = nullptr;
	uint32 (*ReadCooked)(std::span<const uint8> Bytes, void* Value) = nullptr;
	void (*WriteCooked)(const void* Value, std::vector<uint8>& Out) = nullptr;
	bool (*Equals)(const void* A, const void* B) = nullptr;
	const STypeDesc* TagResult = nullptr;
	bool (*GetTag)(const void* Value, SComputedValue& Out) = nullptr;
};


/**
 * A reflected type. Builtins (bool, integers, floats, FString, enums, containers, references, custom value types) are
 * header-inline constexpr descriptors; structs come from FRT_REFLECT_STRUCT in exactly one .cpp of their image.
 * References name their target BY NAME (TargetTypeName, "frt.Texture"), and so does a base (BaseName), resolved at
 * registration: no descriptor address crosses a module boundary.
 */
struct STypeDesc
{
	uint32 LayoutVersion = ReflectLayoutVersion;   // refused at registration when it differs (every configuration)
	FStringLiteral Name;                           // "Game.WeaponData": namespaced, never a C++ spelling
	EKind Kind = EKind::Struct;
	ETypeRole Role = ETypeRole::Plain;
	FStringLiteral PrimaryAlias;   // meta::Primary("Weapon"); empty = not primary
	uint32 Size = 0u, Alignment = 0u, Version = 1u;
	EFieldFlags Flags = EFieldFlags::None;   // type-level attributes (Flow)
	FStringLiteral BaseName;                 // single, non-virtual base, by stable name
	std::span<const SFieldDesc> Fields;
	std::span<const SUpgradeStep> Upgrades;
	std::span<const FStringLiteral> FormerTypeNames;
	void (*Construct)(void*) = nullptr;
	void (*Destruct)(void*) = nullptr;
	void (*Copy)(void*, const void*) = nullptr;
	const STypeDesc* Element = nullptr;                                            // Array/StringMap/Optional: element type (same image or builtin)
	FStringLiteral TargetTypeName;                                                 // AssetRef/SoftAssetRef/RowRef/SoftRowRef: target type BY NAME
	const SContainerOps* Container = nullptr;                                      // instantiated in the image that uses the container
	const SEnumDesc* Enum = nullptr;                                               // from TEnumTraits<E>::Entries; interned at registration
	const SCustomOps* Custom = nullptr;                                            // tree read/write, cooked read/write, tag value
	std::span<const SComputedTagDesc> ComputedTags;                                // meta::ComputedTag
	bool (*ValidateObject)(const void* Object, SValidateContext& Ctx) = nullptr;   // meta::Validate on the type
	const SFieldMeta* Meta = nullptr;                                              // type-level editor metadata (DisplayName, Tooltip, Category)
};


// ---- Validation (§6.8 layers 1-2) ----


/**
 * Read-only registry lookups a layer-2 validator may make (§6.8: "the Ammo row's Caliber matches this weapon's"), as a
 * table of functions so no registry class becomes module ABI. Context is the registry view the gather runs under.
 * - FindPrimary: the asset named Alias:Name (case-insensitive per alias).
 * - FindRow: the row of Table with Key (when Key is not empty), else the one whose RowId is RowId.
 * - GetTag: a tag of an asset (RowId 0) or of one of its rows.
 * Each returns false when there is no such thing.
 */
struct SValidateLookup
{
	void* Context = nullptr;
	bool (*FindPrimary)(void* Context, FStringView Alias, FStringView Name, assets::SAssetId64* OutAsset) = nullptr;
	bool (*FindRow)(void* Context, assets::SAssetId64 Table, FStringView Key, uint64 RowId, uint64* OutRowId) = nullptr;
	bool (*GetTag)(
		void* Context,
		assets::SAssetId64 Asset,
		uint64 RowId,
		FStringView Key,
		SComputedValue* OutValue) = nullptr;
};


/**
 * What a validator (meta::Validate on a field or a type) reports: it returns false and says why here. Core fills
 * FieldPath with the field's path before the call (a validator may make it more precise), Severity with Error and Code
 * with 0 (reported as DATA007 unless the validator sets a code of its own). Lookup is null where no registry exists
 * (unit tests, a validator run outside gathering).
 */
struct SValidateContext
{
	ESeverity Severity = ESeverity::Error;
	uint32 Code = 0u;
	FString FieldPath;
	FString Message;
	const SValidateLookup* Lookup = nullptr;
};


// ---- Registration ----


/**
 * How a module registers its types without importing a Core symbol (FRT_REGISTER_TYPES(Registrar.Types, T...)): Core
 * hands it this pair (MakeTypeRegistrar, Reflect/TypeRegistry.h) inside SGameTypeRegistrar (Engine/GameTypes.h).
 * Register returns false when the type was refused (the registry says why).
 */
struct STypeRegistrar
{
	void* Context = nullptr;
	bool (*Register)(void* Context, const STypeDesc* Type) = nullptr;
};


// A C++ type's reflected name and descriptor: specialized by FRT_DECLARE_TYPE (Reflect/ReflectMacros.h), the one naming
// macro for reflected structs, reflected enums and runtime payload types used as reference targets.
template <typename T>
struct TTypeTraits;


// ---- Built-in kind conversions (§6.6) ----


namespace detail
{
[[nodiscard]] constexpr bool IsIntegerKind (EKind Kind) noexcept
{
	return Kind >= EKind::Int8 && Kind <= EKind::UInt64;
}

// A kind whose descriptor holds an element type (STypeDesc::Element): TArray, TStringMap, std::optional.
[[nodiscard]] constexpr bool IsContainerKind (EKind Kind) noexcept
{
	return Kind == EKind::Array || Kind == EKind::StringMap || Kind == EKind::Optional;
}

[[nodiscard]] constexpr uint32 GetIntegerKindBytes (EKind Kind) noexcept
{
	switch (Kind)
	{
		case EKind::Int8:
		case EKind::UInt8: return 1u;
		case EKind::Int16:
		case EKind::UInt16: return 2u;
		case EKind::Int32:
		case EKind::UInt32: return 4u;
		case EKind::Int64:
		case EKind::UInt64: return 8u;
		default: return 0u;
	}
}

[[nodiscard]] constexpr bool IsBuiltinConversionRule (EKind From, EKind To) noexcept
{
	if (From == To)
	{
		return true;
	}
	// Between integers of different widths, either way: the value is range-checked when it is read.
	if (IsIntegerKind(From) && IsIntegerKind(To))
	{
		return GetIntegerKindBytes(From) != GetIntegerKindBytes(To);
	}
	if (IsIntegerKind(From) && (To == EKind::Float || To == EKind::Double))
	{
		return true;
	}
	if ((From == EKind::Float && To == EKind::Double) || (From == EKind::Double && To == EKind::Float))
	{
		return true;
	}
	if ((From == EKind::Enum && To == EKind::String) || (From == EKind::String && To == EKind::Enum))
	{
		return true;
	}
	// 0 and 1 only.
	return (From == EKind::Bool && IsIntegerKind(To)) || (IsIntegerKind(From) && To == EKind::Bool);
}

[[nodiscard]] constexpr std::array<std::array<bool, KindCount>, KindCount> MakeBuiltinConversions () noexcept
{
	std::array<std::array<bool, KindCount>, KindCount> table {};
	for (uint32 from = 0u; from < KindCount; ++from)
	{
		for (uint32 to = 0u; to < KindCount; ++to)
		{
			table[from][to] = IsBuiltinConversionRule(static_cast<EKind>(from), static_cast<EKind>(to));
		}
	}
	return table;
}
}


/**
 * Which kind changes a document survives without an upgrader (§6.6 "Change kind"), [From][To]: a value written as From
 * reads as To. Integer to integer of another width (either way, range-checked on read), integer to float or double,
 * float to double and back, enum to string and back, bool to integer and back (0 and 1). Nothing else: an int32 field
 * that becomes a struct needs an upgrader, and the schema lock (TYPE002) reports such a change without a version bump.
 * The same kind is no change (true).
 */
inline constexpr std::array<std::array<bool, KindCount>, KindCount> BuiltinConversions =
	detail::MakeBuiltinConversions();

[[nodiscard]] constexpr bool IsBuiltinConversion (EKind From, EKind To) noexcept
{
	return static_cast<uint32>(From) < KindCount && static_cast<uint32>(To) < KindCount
		&& BuiltinConversions[static_cast<uint32>(From)][static_cast<uint32>(To)];
}
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::reflect::EKind,
	FRT_ENUM_ENTRY(frt::reflect::EKind, Bool),
	FRT_ENUM_ENTRY(frt::reflect::EKind, Int8),
	FRT_ENUM_ENTRY(frt::reflect::EKind, Int16),
	FRT_ENUM_ENTRY(frt::reflect::EKind, Int32),
	FRT_ENUM_ENTRY(frt::reflect::EKind, Int64),
	FRT_ENUM_ENTRY(frt::reflect::EKind, UInt8),
	FRT_ENUM_ENTRY(frt::reflect::EKind, UInt16),
	FRT_ENUM_ENTRY(frt::reflect::EKind, UInt32),
	FRT_ENUM_ENTRY(frt::reflect::EKind, UInt64),
	FRT_ENUM_ENTRY(frt::reflect::EKind, Float),
	FRT_ENUM_ENTRY(frt::reflect::EKind, Double),
	FRT_ENUM_ENTRY(frt::reflect::EKind, String),
	FRT_ENUM_ENTRY(frt::reflect::EKind, Enum),
	FRT_ENUM_ENTRY(frt::reflect::EKind, Flags),
	FRT_ENUM_ENTRY(frt::reflect::EKind, Struct),
	FRT_ENUM_ENTRY(frt::reflect::EKind, Array),
	FRT_ENUM_ENTRY(frt::reflect::EKind, StringMap),
	FRT_ENUM_ENTRY(frt::reflect::EKind, Optional),
	FRT_ENUM_ENTRY(frt::reflect::EKind, AssetRef),
	FRT_ENUM_ENTRY(frt::reflect::EKind, SoftAssetRef),
	FRT_ENUM_ENTRY(frt::reflect::EKind, RowRef),
	FRT_ENUM_ENTRY(frt::reflect::EKind, SoftRowRef),
	FRT_ENUM_ENTRY(frt::reflect::EKind, Custom),
	FRT_ENUM_ENTRY(frt::reflect::EKind, EntityRef),
	FRT_ENUM_ENTRY(frt::reflect::EKind, GameplayTag),
	FRT_ENUM_ENTRY(frt::reflect::EKind, GameplayTagContainer));

FRT_DECLARE_ENUM_REFLECTION(
	frt::reflect::ETypeRole,
	FRT_ENUM_ENTRY(frt::reflect::ETypeRole, Plain),
	FRT_ENUM_ENTRY(frt::reflect::ETypeRole, DataAsset),
	FRT_ENUM_ENTRY(frt::reflect::ETypeRole, TableRow),
	FRT_ENUM_ENTRY(frt::reflect::ETypeRole, ImporterSettings),
	FRT_ENUM_ENTRY(frt::reflect::ETypeRole, Component));

// One entry per bit (no None): a combination prints bit by bit.
FRT_DECLARE_ENUM_REFLECTION(
	frt::reflect::EFieldFlags,
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, Transient),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, EditorOnly),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, Searchable),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, NotSearchable),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, CookTag),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, RuntimeIndex),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, Required),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, Unique),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, Deprecated),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, Instanceable),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, Flow),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, DisplayOrder),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, NoCook),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, AnalyzeRelevant),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, TagAsName),
	FRT_ENUM_ENTRY(frt::reflect::EFieldFlags, CookRowTags));

FRT_DECLARE_ENUM_REFLECTION(
	frt::reflect::EUiHint,
	FRT_ENUM_ENTRY(frt::reflect::EUiHint, Default),
	FRT_ENUM_ENTRY(frt::reflect::EUiHint, Color),
	FRT_ENUM_ENTRY(frt::reflect::EUiHint, Radians),
	FRT_ENUM_ENTRY(frt::reflect::EUiHint, Multiline),
	FRT_ENUM_ENTRY(frt::reflect::EUiHint, Slider),
	FRT_ENUM_ENTRY(frt::reflect::EUiHint, AssetThumbnail));
