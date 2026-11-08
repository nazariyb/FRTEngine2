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
 * a string map is a mapping; an optional is its value (absent or null: empty); enums are their names, flags a sequence of
 * names; references are §4.4's `{ $asset, sub?, path }` and `{ $asset, row, id?, path }` (Reflect/DataTreeArchive.h's
 * reader and writer), converted to the typed form with MakeAssetId64 (a row reference's table is the asset's main id,
 * its RowId the `id` pin or the hash of "row:" + key); custom values through their SCustomOps.
 *
 * The effective-value rule (§6.5) is one function, MergeLayers, tree to tree over an ordered stack of layers (M5: the C++
 * defaults, the table's `Defaults:`, the row), and its inverse is MakeOverrides in the same file. Which unit a value
 * merges by is GetMergeUnit's one switch: a whole value (scalars, plain arrays, non-Instanceable structs, references),
 * per field (a document or row root, an Instanceable struct, a struct of role Component), or per key (a keyed array, a
 * string map, an untyped mapping whose keys are `$`-ids). A null value in a layer above the first (`Burst: ~`) is a
 * tombstone: it removes what the layers below gave that key, so the value falls back to the C++ default.
 *
 * Threads: ReadTyped, MergeLayers, MakeOverrides, ApplyFormerNames, the conversions and ReadCooked are pure (they read
 * the registry, read-only after registration, and touch only the caller's data), so a worker may run them on types whose
 * instances it may construct (bWorkerConstructible: no TLSF). WriteTree with a baseline, WriteDefaultsTree and
 * WriteCookedFromTree read default instances (CTypeRegistry::GetDefaultInstance: lazy, main thread) and run on the main
 * thread in M5.
 */
namespace frt::reflect
{
class CTypeRegistry;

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
	CTypeRegistry* Registry = nullptr;          // null: CTypeRegistry::Get()
	IWalkerContext* Context = nullptr;          // [G2]: passed down to every kind's ops; null in M5
	const IReferenceText* References = nullptr; // WriteTree: typed references to text
	FStringView Subject;                        // the document's mount path, for diagnostics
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
 * Reads Node (a value of type Type) onto the instance at Object, which the caller constructed (normally default): a key
 * absent from a map leaves its field as it is (so a struct read onto a default instance takes the C++ default for what
 * the tree leaves out), a present container is cleared and refilled, a null leaves a scalar as it is and empties an
 * optional or a reference. Unknown keys and `$`-keys are skipped (TYPE003 is the gatherer's); a field's FormerNames are
 * read (bThroughRedirect) unless its name is there too. Scalars convert by the built-in table (TypeDesc.h,
 * IsBuiltinConversion; ReadScalarAs below). A value that cannot be read is an Error diagnostic naming its field path, and
 * the field keeps its value; the result is false when any error was reported.
 */
FRT_CORE_API bool ReadTyped (TypeId Type, HDataNode Node, void* Object, const SWalkOptions& Options = {},
	SWalkReport* Report = nullptr);

/**
 * The effective value (§6.5) onto Object: MergeLayers(Type, Layers), then ReadTyped. Object is the C++-default instance,
 * so the stack needs no C++ defaults layer of its own: [`Defaults:`, row] for a table row, [document] for a data asset.
 */
FRT_CORE_API bool ReadEffective (TypeId Type, std::span<const HDataNode> Layers, void* Object,
	const SWalkOptions& Options = {}, SWalkReport* Report = nullptr);


// ---- Typed -> tree ----

/**
 * The instance at Object as a tree into Out. Without a Baseline, every field (a full tree: an empty optional is left out,
 * a null reference is `null`). With one (an instance of the same type: the default instance, a table's effective
 * `Defaults:`), only the overrides against it: exactly MakeOverrides(WriteTree(Baseline), WriteTree(Object)), keys the
 * object lacks as `~` tombstones. Numbers are written in their canonical text (AppendCanonicalNumber of the field's own
 * width), strings as text, enums by name. A reference needs Options.References to become text; one that cannot, and
 * that the result needs, is an error and written as null. False when any error was reported.
 */
FRT_CORE_API bool WriteTree (TypeId Type, const void* Object, const void* Baseline, CDataTree& Out,
	const SWalkOptions& Options = {}, SWalkReport* Report = nullptr);

// WriteTree of Type's default instance with no baseline: the "C++ defaults" layer of a merge stack, in tree form.
// Main thread (GetDefaultInstance). False for a type with no default instance.
FRT_CORE_API bool WriteDefaultsTree (TypeId Type, CDataTree& Out, const SWalkOptions& Options = {},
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
// bKeyed: the field is a meta::Keyed array (its key field known: editor data). An unknown type merges Whole.
[[nodiscard]] FRT_CORE_API EMergeUnit GetMergeUnit (TypeId ValueType, EFieldFlags FieldFlags, bool bKeyed,
	const SWalkOptions& Options = {}) noexcept;

// An untyped mapping whose keys are all `$`-ids ($ + 16 lowercase hex digits; at least one): merged per key, emitted
// sorted by key ([G4], [G5]).
[[nodiscard]] FRT_CORE_API bool IsDollarIdKey (FStringView Key) noexcept;

/**
 * Layers[0] < Layers[1] < ... merged into one tree of type Type (a struct: its root merges per field). Each key of an
 * upper layer: a null removes the key (tombstone); a value whose unit is PerField or PerKey merges into the lower map key
 * by key; anything else replaces the lower value whole. A field's FormerNames are resolved to its name on the way, so
 * layers written under different names merge. Invalid or non-map layers are skipped. The result's root is a map.
 */
[[nodiscard]] FRT_CORE_API CDataTree MergeLayers (TypeId Type, std::span<const HDataNode> Layers,
	const SWalkOptions& Options = {});

/**
 * MergeLayers' inverse: the overrides-only tree that, merged over Baseline (an effective tree), gives Edited (an
 * effective tree): a key Edited adds or changes (whole, or recursively for PerField/PerKey units), and `~` for a key
 * Baseline has and Edited does not (a null in Edited counts as absent). For any trees,
 * MergeLayers(Type, {Baseline, MakeOverrides(Type, Baseline, Edited)}) says what Edited says, nulls counting as absent.
 * Values compare by content: scalars by text (and, outside string fields, by being plain or not), maps as key sets.
 */
[[nodiscard]] FRT_CORE_API CDataTree MakeOverrides (TypeId Type, HDataNode Baseline, HDataNode Edited,
	const SWalkOptions& Options = {});

/**
 * Renames, in the map Node of Tree (a value of type Type) and at every depth the descriptors reach, each key that is a
 * field's FormerName to the field's name, unless the name is already there. True when anything was renamed.
 */
FRT_CORE_API bool ApplyFormerNames (TypeId Type, CDataTreeEdit& Tree, uint32 Node, const SWalkOptions& Options = {});


// ---- Tree -> cooked, cooked -> typed ----

/**
 * Where tree -> cooked sends what M6's builder owns: the import index the stream stores for a reference (Flags as the
 * typed writer gives them: Hard, Row, Bundle on a soft reference only, EditorOnly), and the bounds of every array of at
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
 * effective tree Node of type Type, appended to Out. A field the tree leaves out takes its value from the default
 * instance (a nested struct's from the enclosing default, a new element's from its type's), so the bytes equal those of
 * ReadTyped onto a default instance followed by cooked::WriteValue. A keyed array is written in its keys' byte order. A
 * null reference is NullImportIndex without a sink call. Main thread (GetDefaultInstance). False (Out holding a partial
 * stream) when the tree holds a value its field cannot take.
 */
FRT_CORE_API bool WriteCookedFromTree (TypeId Type, HDataNode Node, SCookSink& Sink, std::vector<uint8>& Out,
	cooked::EVariant Variant = cooked::EVariant::Cook, const SWalkOptions& Options = {}, SWalkReport* Report = nullptr);

/**
 * Reads a value of type Type from the front of Bytes onto the constructed instance at Object (containers cleared and
 * refilled). Imports maps a reference's import index to its target (NullImportIndex: null). The bytes read; 0 when they
 * are malformed (short, an import index out of range, a custom value its ops refuse), Object then partly read.
 */
FRT_CORE_API uint32 ReadCooked (TypeId Type, std::span<const uint8> Bytes, void* Object,
	std::span<const assets::SAssetId64> Imports, cooked::EVariant Variant = cooked::EVariant::Cook,
	const SWalkOptions& Options = {});


// ---- Built-in kind conversions (Reflect/KindConversion.cpp; §6.6, TypeDesc.h's table) ----

// What a node says by its text alone (a tree knows no kinds): the source kind of a conversion.
enum class EScalarSense : uint8
{
	Absent,     // an invalid handle or a null
	Bool,       // plain true / false
	Integer,    // a plain decimal integer, any size (the kind Int64 in the conversion table, any width)
	Number,     // a plain number in decimal or exponent form, .inf, .nan (the kind Double)
	Text,       // quoted or block text, or plain words (the kind String)
	Collection, // a map, a sequence or a raw subtree: no scalar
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
