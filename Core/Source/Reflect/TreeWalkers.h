#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Archive.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRef.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/TypeDesc.h"


/**
 * The generic walkers between a reflected type's four forms (design §6.3.3, §6.5; M5 brief E5): the tree a `.frt`
 * document parses into, a typed instance at a caller's address, the cooked byte stream, and back. Every walker reads the
 * registry's copy of the type (STypeInfo, Reflect/TypeRegistry.h) and reaches a module's code only through the bound
 * descriptor's container and custom ops, never through a cached descriptor pointer (§6.4).
 *
 * Text forms (§6.3.3): structs are maps (keys starting with `$` - `$id`, `$note` - are the document's, never a field's,
 * and are skipped); a meta::Keyed array is a mapping keyed by its key field (the key is not repeated in the element);
 * a string map is a mapping; an optional is its value (null: empty); enums are their names, flags a sequence of
 * names; references are §4.4's `{ $asset, sub?, path }` and `{ $asset, row, id?, path }` (Reflect/DataTreeArchive.h's
 * reader and writer), converted to the typed form with MakeAssetId64 (a row reference's table is the asset's main id,
 * its RowId the `id` pin or the hash of "row:" + key); custom values through their SCustomOps.
 *
 * The effective-value rule (§6.5) is one function, MergeLayers, tree to tree over an ordered stack of layers (M5: the C++
 * defaults, the table's `Defaults:`, the row), and its inverse is MakeOverrides in the same file. Which unit a value
 * merges by is GetMergeUnit's one switch: a whole value (scalars, plain arrays, non-Instanceable structs, references),
 * per field (a document or row root, an Instanceable struct, a struct of role Component), or per key (a keyed array, a
 * string map, an untyped mapping whose keys are `$`-ids). ReadEffective and WriteCookedFromTree put the C++ defaults
 * layer under the caller's layers themselves, so every path gives one effective value.
 *
 * The one null rule, on every path (ReadTyped, MergeLayers, MakeOverrides, WriteTree, WriteCookedFromTree): a null
 * (`~`) is the empty value of a field of an optional or a reference kind, an override like any other value (`Icon: ~`
 * clears a default icon; `Charge: ~` empties a default charge). Everywhere else it is a tombstone: a null map entry of
 * a keyed array, a string map or a `$`-id mapping (`Burst: ~`), a null unknown key, and a null on a field of any other
 * kind remove what the layers below gave that key, so the value falls back to the C++ default (and an entry the C++
 * default has is gone). A tombstone with nothing below it is nothing: a typed read skips the entry, a cook leaves it out.
 *
 * Threads: ReadTyped, ReadEffective (its C++ defaults layer comes from the caller's default instance), MergeLayers,
 * MakeOverrides, ApplyFormerNames, the conversions and ReadCooked are pure (they read the registry, read-only after
 * registration, and touch only the caller's data), so a worker may run them on types whose instances it may construct
 * (bWorkerConstructible: no TLSF). WriteCookedFromTree is worker-safe for every type (M6 decision 15: builders run on
 * workers and never create a typed instance): its C++ defaults come from CTypeRegistry::GetDefaultsTree (any thread),
 * never from the lazy main-thread default instance, and it reads only STypeInfo, trees and CookedWriter's per-kind
 * encoders (a custom value type's ops through a default-constructed temporary of it, which allocates nothing). WriteTree
 * without a baseline and WriteDefaultValueTree only read the instance they are given. WriteTree with a baseline and
 * WriteDefaultsTree read default instances (CTypeRegistry::GetDefaultInstance: lazy, main thread) and run on the main
 * thread.
 */
namespace frt::reflect
{
class CTypeRegistry;
struct SEnumEntryInfo;
struct SFieldInfo;
struct STypeInfo;

/**
 * The null rule's one test ([G7]: GP1a extends it with EntityRef): whether `~` on a field of this type is the field's
 * value, the empty value of an optional or a reference, rather than a tombstone. Every walker, MergeLayers and the
 * asset pipeline's gatherer (Assets/Pipeline/Gather.cpp) ask it, so the rule has no copy. False for null.
 */
[[nodiscard]] FRT_CORE_API bool IsNullValueKind (const STypeInfo* Info) noexcept;
// The reference kinds: TAssetRef, TSoftAssetRef, TRowRef, TSoftRowRef.
[[nodiscard]] FRT_CORE_API bool IsReferenceKind (EKind Kind) noexcept;

// How deep every walker follows a value (nested structs, containers): what lies deeper is an error (readers) or is left
// as written (EmitDocument).
inline constexpr uint32 MaxWalkDepth = 64u;

/**
 * A struct's serialized field by its key in text (§6.6), the one lookup every walker and EmitDocument use: the exact name
 * first, through the struct and its bases, then the fields' FormerNames (*bFormer true). Transient fields have no key.
 * Null when nothing has the key or Type is no registered struct. A former key the current name stands beside in the same
 * map is an unknown key; callers check that (the current name wins).
 */
[[nodiscard]] FRT_CORE_API const SFieldInfo* FindSerializedField (
	const CTypeRegistry& Registry,
	TypeId Type,
	FStringView Key,
	bool* bFormer = nullptr) noexcept;

/**
 * An enum's or flags' entry by its text (§6.6, M6 decision 8), the one lookup every enum text reader uses (ReadTyped and
 * WriteCookedFromTree, gathering's tags and DATA004, CSV cells through gathering, ApplyFormerNames, the query's enum
 * comparison): an entry's name byte for byte first, then the entries' FormerNames (*bFormer true: the reader sets the
 * redirect bit, and a writer writes the entry's Name). Null when no entry has the text.
 */
[[nodiscard]] FRT_CORE_API const SEnumEntryInfo* FindEnumEntry (
	const STypeInfo& Enum,
	FStringView Text,
	bool* bFormer = nullptr) noexcept;


/**
 * Reserved by the gameplay addendum ([G2]): what a kind's ops may call while a tree<->typed walk runs (an entity
 * reference resolving against the world being read, gameplay tags against their dictionary). Every walker takes one
 * (SWalkOptions::Context, null by default) and passes it down through nested structs and containers unchanged. M5 passes
 * null and nothing calls it; the gameplay milestone gives it its functions.
 */
class IWalkerContext
{
public:
	virtual ~IWalkerContext () = default;
};


/**
 * How typed references become text (WriteTree): the typed form holds only SAssetId64 hashes, so the GUID, the label or
 * row key and the path hint come from whoever knows them (the asset registry; a test's fake). False: unknown (WriteTree
 * then reports the field).
 */
class IReferenceText
{
public:
	virtual ~IReferenceText () = default;
	virtual bool AssetToText (assets::SAssetId64 Id, assets::SArchiveRef& Out) const = 0;
	virtual bool RowToText (const assets::SRowKey& Row, assets::SArchiveRef& Out) const = 0;
};


struct SWalkOptions
{
	CTypeRegistry* Registry = nullptr;            // null: CTypeRegistry::Get()
	IWalkerContext* Context = nullptr;            // [G2]: passed down to every kind's ops; null in M5
	const IReferenceText* References = nullptr;   // WriteTree: typed references to text
	FStringView Subject;                          // the document's mount path, for diagnostics
};


// What a walk found: problems with their FieldPath ("FireModes.Burst.RoundsPerMinute") and position, and whether a
// FormerName was read (the record is LoadedThroughRedirect).
struct SWalkReport
{
	std::vector<SDiagnostic> Diagnostics;
	bool bThroughRedirect = false;

	[[nodiscard]] FRT_CORE_API bool HasErrors () const noexcept;
};


// ---- Tree -> typed ----

/**
 * Reads Node (a value of type Type) as written onto the instance at Object, which the caller constructed: a key absent
 * from a map leaves its field as it is (so a struct read onto a default instance takes the C++ default for what the tree
 * leaves out), a present container is cleared and refilled with what the tree holds (no merge with what the instance
 * had: that is ReadEffective's), and nulls follow the null rule above (a scalar or struct stays as it is, an optional
 * or a reference is emptied, a null keyed-array or string-map entry is skipped). Unknown keys and `$`-keys are skipped
 * (TYPE003 is the gatherer's); a field's FormerNames are read (bThroughRedirect) unless its name is there too. Scalars
 * convert by the built-in table (TypeDesc.h, IsBuiltinConversion; ReadScalarAs below). A value that cannot be read is an
 * Error diagnostic naming its field path, and the field keeps its value; the result is false when any error was reported.
 * A document's typed value is ReadEffective's: ReadTyped is the primitive under it and WriteTree's full-tree inverse.
 */
FRT_CORE_API bool ReadTyped (
	TypeId Type,
	HDataNode Node,
	void* Object,
	const SWalkOptions& Options = {},
	SWalkReport* Report = nullptr);

/**
 * The effective value (§6.5) onto Object, which must hold the C++ defaults (a default-constructed instance; the caller
 * constructs it, so a worker may read a bWorkerConstructible type): MergeLayers over [the C++ defaults layer taken from
 * Object, Layers...], then ReadTyped. Layers: [`Defaults:`, row] for a table row, [document] for a data asset (after
 * RunUpgraders). So a keyed array or string map whose C++ default has entries merges with them per key, a struct field
 * the layers leave out keeps its C++ default, and the report's bThroughRedirect says whether a FormerName was read in any
 * layer. When only one layer holds anything this is ReadTyped of that layer (the merge is the identity there).
 */
FRT_CORE_API bool ReadEffective (
	TypeId Type,
	std::span<const HDataNode> Layers,
	void* Object,
	const SWalkOptions& Options = {},
	SWalkReport* Report = nullptr);


// ---- Typed -> tree ----

/**
 * The instance at Object as a tree into Out. Without a Baseline, every field (a full tree: an empty optional and a null
 * reference are `null`) except a meta::Deprecated one (read, never written), which ReadTyped reads back onto any instance as the same value. With one (an instance of the
 * same type: the default instance, a table's effective `Defaults:`), only the overrides against it: exactly
 * MakeOverrides(WriteTree(Baseline), WriteTree(Object)), keys and entries the object lacks as `~` tombstones; read back
 * with ReadEffective(Type, {overrides}) onto a default instance when Baseline is the default instance, or with the
 * baseline's own layers under the overrides. Numbers are written in their canonical text (AppendCanonicalNumber of the
 * field's own width), strings as text, enums by name. A reference needs Options.References to become text; one that
 * cannot, and that the result needs, is an error and written as null. False when any error was reported.
 */
FRT_CORE_API bool WriteTree (
	TypeId Type,
	const void* Object,
	const void* Baseline,
	CDataTree& Out,
	const SWalkOptions& Options = {},
	SWalkReport* Report = nullptr);

// WriteTree of Type's default instance with no baseline: every C++ default in tree form (a full tree; ReadEffective and
// WriteCookedFromTree make their own C++ defaults layer, so a caller of theirs never passes this). Main thread
// (GetDefaultInstance). False for a type with no default instance.
FRT_CORE_API bool WriteDefaultsTree (
	TypeId Type,
	CDataTree& Out,
	const SWalkOptions& Options = {},
	SWalkReport* Report = nullptr);

// The registry's defaults tree of an instance (CTypeRegistry::GetDefaultsTree, derived at finalize): WriteTree without a
// baseline plus every meta::Deprecated field, so it holds every serialized field's value and WriteCookedFromTree, which
// takes the C++ defaults from it (M6 decision 15), writes what the typed writer writes. Reads only the instance.
FRT_CORE_API bool WriteDefaultValueTree (
	TypeId Type,
	const void* Object,
	CDataTree& Out,
	const SWalkOptions& Options = {},
	SWalkReport* Report = nullptr);


// ---- The one merge rule ([G4], §6.5) ----

/**
 * The unit a value merges by, from its kind and role and the field's flags: one switch, which the gameplay milestone
 * extends with a set unit for GameplayTagContainer (a layer's names add, `~Name` removes) without a second merge path.
 */
enum class EMergeUnit : uint8
{
	Whole,      // the upper layer's value replaces the lower one's
	PerField,   // a struct map: each field merges by its own unit
	PerKey,     // a mapping keyed by data: each key's value merges by its element's unit
};

// The unit of a value of type ValueType held by a field with FieldFlags (EFieldFlags::None for a container's element);
// bKeyed: the field is a meta::Keyed array (SFieldInfo::KeyField, every configuration). An unknown type merges Whole.
[[nodiscard]] FRT_CORE_API EMergeUnit GetMergeUnit (
	TypeId ValueType,
	EFieldFlags FieldFlags,
	bool bKeyed,
	const SWalkOptions& Options = {}) noexcept;

// A `$`-id: `$` and 16 lowercase hex digits.
[[nodiscard]] FRT_CORE_API bool IsDollarIdKey (FStringView Key) noexcept;
// An untyped mapping whose keys are all `$`-ids (at least one): merged per key (MergeLayers, MakeOverrides) and emitted
// sorted by key (EmitDocument) ([G4], [G5]). The one test both use, so a later `$`-key kind (`$prefab`, `$entity`)
// changes both at once.
[[nodiscard]] FRT_CORE_API bool IsDollarIdMap (HDataNode Node) noexcept;

/**
 * Layers[0] < Layers[1] < ... merged into one tree of type Type (a struct: its root merges per field), exactly the layers
 * given (ReadEffective and WriteCookedFromTree add the C++ defaults layer under them). Each key of an upper layer, by the
 * null rule above: a null on an optional or reference field is that field's empty value and replaces the lower one; any
 * other null removes the key (tombstone); a value whose unit is PerField or PerKey merges into the lower map key by key;
 * anything else replaces the lower value whole. A field's FormerNames are resolved to its name on the way, so layers
 * written under different names merge. Invalid or non-map layers are skipped. The result's root is a map.
 */
[[nodiscard]] FRT_CORE_API CDataTree MergeLayers (
	TypeId Type,
	std::span<const HDataNode> Layers,
	const SWalkOptions& Options = {});

/**
 * MergeLayers' inverse: the overrides-only tree that, merged over Baseline (an effective tree), gives Edited (an
 * effective tree): a key Edited adds or changes (whole, or recursively for PerField/PerKey units), and `~` for a key
 * Baseline has and Edited does not; never a key of a meta::Deprecated field (read, never written), whatever Edited
 * holds there. A null in Edited is absent, except on an optional or reference field, where it is
 * the empty value and is written when Baseline's value is not null already. For full trees (WriteTree's: every field
 * present), MergeLayers(Type, {Baseline, MakeOverrides(Type, Baseline, Edited)}) says what Edited says outside
 * Deprecated fields, tombstones counting as absent. Values compare by content: scalars by text (and, outside string fields, by being plain or not),
 * maps as key sets.
 */
[[nodiscard]] FRT_CORE_API CDataTree MakeOverrides (
	TypeId Type,
	HDataNode Baseline,
	HDataNode Edited,
	const SWalkOptions& Options = {});

/**
 * Renames, in the map Node of Tree (a value of type Type) and at every depth the descriptors reach, each key that is a
 * field's FormerName to the field's name, unless the name is already there, and each enum value (a scalar, or a name in a
 * flags sequence) that is an entry's FormerName to the entry's name (FindEnumEntry; M6 decision 8). True when anything
 * was renamed. RunUpgraders calls it, so `assets resave --redirected` writes current names.
 */
FRT_CORE_API bool ApplyFormerNames (TypeId Type, CDataTreeEdit& Tree, uint32 Node, const SWalkOptions& Options = {});


// ---- Tree -> cooked, cooked -> typed ----


/**
 * Where tree -> cooked sends what M6's builder owns: the import index the stream stores for a reference (Flags as the
 * typed writer and gathering give them, cooked::GetReferenceDepFlags: Hard for a hard reference, Row, Bundle on a soft
 * reference only, EditorOnly under an EditorOnly or NoCook field, which the cook does not follow), and the bounds of every array of at
 * least BulkMinCount elements (0: none), whose elements M6 may move to a bulk block (§6.3.3). M5's tests use a
 * recording fake.
 */
struct SCookSink
{
	virtual ~SCookSink () = default;
	virtual uint32 ImportIndex (assets::SAssetId64 Target, assets::EDepFlags Flags) = 0;
	virtual void BeginBulk (uint32 /*ElementCount*/) {}
	virtual void EndBulk () {}

	uint32 BulkMinCount = 0u;
};


/**
 * The cooked bytes (§6.3.3; the per-kind encoders of Reflect/CookedWriter.h, the same ones the typed writer uses) of the
 * effective value of Layers (ReadEffective's layers: [`Defaults:`, row] for a row, [document] for a data asset) of type
 * Type, appended to Out. The layers are merged over the C++ defaults layer exactly as ReadEffective merges them, and a
 * field the merged tree leaves out takes its value from the C++ default in tree form (CTypeRegistry::GetDefaultsTree: a
 * nested struct's from the enclosing default's, a new element's from its type's), so the bytes equal those of
 * ReadEffective onto a default instance followed by cooked::WriteValue (the registry checks each type's default at
 * finalize). A keyed array is written in its keys' byte order. A null reference is NullImportIndex without a sink call.
 * Any thread, any type (M6 decision 15; a builder's worker). False (Out holding a partial stream) when a layer holds a
 * value its field cannot take, or a struct type has no defaults tree (not finalized, refused, not constructible).
 */
FRT_CORE_API bool WriteCookedFromTree (
	TypeId Type,
	std::span<const HDataNode> Layers,
	SCookSink& Sink,
	std::vector<uint8>& Out,
	cooked::EVariant Variant = cooked::EVariant::Cook,
	const SWalkOptions& Options = {},
	SWalkReport* Report = nullptr);


namespace detail
{
// WriteCookedFromTree with Type's defaults tree given (Defaults: the struct's C++ default in tree form, invalid for any
// other kind): the registry's finalize check cooks a type's defaults tree before GetDefaultsTree answers for it.
FRT_CORE_API bool WriteCookedFromDefaults (
	TypeId Type,
	HDataNode Defaults,
	std::span<const HDataNode> Layers,
	SCookSink& Sink,
	std::vector<uint8>& Out,
	cooked::EVariant Variant,
	const SWalkOptions& Options = {},
	SWalkReport* Report = nullptr);
}


/**
 * Reads a value of type Type from the front of Bytes onto the constructed instance at Object (containers cleared and
 * refilled). Imports maps a reference's import index to its target (NullImportIndex: null). The bytes read; 0 when they
 * are malformed (short, an import index out of range, a custom value its ops refuse), Object then partly read.
 */
FRT_CORE_API uint32 ReadCooked (
	TypeId Type,
	std::span<const uint8> Bytes,
	void* Object,
	std::span<const assets::SAssetId64> Imports,
	cooked::EVariant Variant = cooked::EVariant::Cook,
	const SWalkOptions& Options = {});

/**
 * WriteCookedFromTree's inverse, cooked -> tree (M7 decision 13; Reflect/CookedTreeReader.cpp, piece B7): the value of type
 * Type at the front of Bytes as a full tree into Out (replaced) - every serialized field the stream holds, in descriptor
 * order, as WriteTree would write it without a baseline - with each reference a `{ $asset, sub? }` map of its entry in
 * Imports (the cooked import table as authored, SCookedImport's GUID and sub-id; a zero GUID is the asset itself; no path
 * hint, which is not cooked) and a null reference null. It reads only STypeInfo and the per-kind decoders and creates no
 * typed instance, so it runs on any thread for any type (the Material builder reads a `base:` output with it; `dump asset`
 * and the gameplay design's EntityChunk prefabs reuse it). The bytes read; 0 when they are malformed (short, an import
 * index outside Imports, a value its kind refuses), Out then empty.
 */
FRT_CORE_API uint32 ReadCookedTree (
	TypeId Type,
	std::span<const uint8> Bytes,
	std::span<const assets::SAssetId> Imports,
	CDataTree& Out,
	cooked::EVariant Variant = cooked::EVariant::Cook,
	const SWalkOptions& Options = {});


// ---- Built-in kind conversions (Reflect/KindConversion.cpp; §6.6, TypeDesc.h's table) ----

// What a node says by its text alone (a tree knows no kinds): the source kind of a conversion.
enum class EScalarSense : uint8
{
	Absent,       // an invalid handle or a null
	Bool,         // plain true / false
	Integer,      // a plain decimal integer, any size (the kind Int64 in the conversion table, any width)
	Number,       // a plain number in decimal or exponent form, .inf, .nan (the kind Double)
	Text,         // quoted or block text, or plain words (the kind String)
	Collection,   // a map, a sequence or a raw subtree: no scalar
};

[[nodiscard]] FRT_CORE_API EScalarSense InferScalarKind (HDataNode Node) noexcept;

/**
 * Node read as a value of the scalar kind To (bool, an integer, float or double), by the built-in conversions only:
 * integer to an integer of any width (range-checked), bool to integer and integer 0/1 to bool, integer to float or double,
 * double to float (a float straight from its text, never through double); anything else (2.5 into an integer, text into a
 * number) is false with *OutMessage saying why. OutBits: bool 0/1, integers two's complement, a float's 32 IEEE bits, a
 * double's 64.
 */
[[nodiscard]] FRT_CORE_API bool ReadScalarAs (HDataNode Node, EKind To, uint64& OutBits, FString* OutMessage = nullptr);

// The canonical text of the scalar kind Kind holding Bits (as ReadScalarAs gives them): true/false, decimal integers,
// shortest round-trip floats at the field's own precision.
FRT_CORE_API void AppendScalarText (FString& Out, EKind Kind, uint64 Bits);
}
