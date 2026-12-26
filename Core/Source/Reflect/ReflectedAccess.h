#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Functional/FunctionRef.h"
#include "Reflect/DataTree.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeDesc.h"


/**
 * Reading and editing a reflected value through field paths (design §12, §12.3; M6 decisions 44 and 45; piece F6): the
 * one surface DrawReflectedObject (Core/Source/UI) draws from, whatever holds the value.
 * - SReflectedEdit is the only edit-op vocabulary (Set, Reset, AddKey, RemoveKey, MoveItem). assets::SAssetCommand
 *   carries one (Assets/Meta/AssetCommands.h); CDataDocument::Apply takes it and returns its inverse as another; M11's
 *   commands extend the same record, never with a second vocabulary.
 * - IReflectedAccess: the value's TypeId; the fields of any struct value in it, in descriptor order (a base's first),
 *   each with its presence (the override marker: the source holds the key itself) and its effective value (§6.5: the
 *   source's layers merged, MergeLayers - the C++ default, a table's `Defaults:`, the own keys); any value by field path
 *   as a tree node; whether it can be edited; RequestEdit.
 * - M6 has two implementations: the document accessor over a CDataDocument (piece J6; editable, built on
 *   CTreeLayersAccess) and CTypedInstanceAccess below (a typed instance at an address and its TypeId, read-only: the
 *   Loaded assets window's payloads).
 *
 * Field paths are the walkers' and SDiagnostic::FieldPath's spelling: segments separated by '.', a struct field by its
 * serialized name, a keyed array's or string map's entry by its key, a plain array's element by its decimal index, an
 * optional transparent ("FireModes.Burst.Rate", "Ammo.1", "Parts.$00000000000000a1.Current"). A key holding '.' cannot be
 * named, as in every FieldPath. A field's former name names the field, as every reader takes it: an accessor reads,
 * tests presence and enumerates through it, ForEachField's paths spell current names (CanonicalReflectedPath gives that
 * spelling for any path, for an undo record kept across a rename), and a source's own keys that still say a former name
 * (a document not resaved since the rename) count as present, the current name winning when both are there. `$`-keys of
 * a struct's map ($version, $id, $note) are the document's, never a field: enumeration skips them and a path through one
 * names nothing ([G7]: they may stand at any depth and stay untouched).
 *
 * Threads: an accessor belongs to the thread that made it (the main thread for the inspector and the Loaded assets
 * window). The nodes it hands out live until its next edit (a document accessor) or for its lifetime (CTypedInstanceAccess).
 */
namespace frt::reflect
{
class CTypeRegistry;
struct SFieldInfo;

// The one edit-op vocabulary (M6 decision 44).
enum class EReflectedEditOp : uint8
{
	Set,         // FieldPath's value becomes Value: an own key, an override even when it equals the inherited value (§6.5)
	Reset,       // FieldPath's own key is deleted, so the value falls back to the layers below ("reset deletes the key")
	AddKey,      // a new entry named by FieldPath's last segment: a keyed array's or string map's key, or a plain array's
				 // index to insert at (its count appends), holding Value (empty: the element type's C++ default)
	RemoveKey,   // the entry FieldPath names goes: an own entry is deleted, an inherited one is tombstoned (`~`)
	MoveItem,    // a plain array's element (FieldPath's last segment its index) moves to index ToIndex
};


/**
 * One edit of a reflected value. Value is a tree whose root is the value (Set, AddKey; empty otherwise); a document
 * accessor records the inverse as another SReflectedEdit (Set of the old value, Reset, RemoveKey of an added entry, ...).
 * Copyable, comparable: the undo stack keeps them.
 */
struct SReflectedEdit
{
	EReflectedEditOp Op = EReflectedEditOp::Set;
	FString FieldPath;
	CDataTree Value;
	uint32 ToIndex = 0u;

	[[nodiscard]] bool operator== (const SReflectedEdit&) const = default;
};


// One field of a struct value as an accessor shows it (IReflectedAccess::ForEachField).
struct SReflectedField
{
	const SFieldInfo* Field = nullptr;   // the registry's copy: name, TypeId, flags (SFieldMeta: the bound descriptor's)
	FString Path;                        // its field path from the value's root, in current names
	HDataNode Value;                     // its effective value; invalid when nothing gives one (and for bKeyField)
	bool bPresent = false;               // the override marker: the source holds the key itself
	bool bKeyField = false;              // a keyed array element's key field: its value is the entry's key, Path's last segment
};


class FRT_CORE_API IReflectedAccess
{
public:
	virtual ~IReflectedAccess () = default;

	// The type of the value at the root ("" path): a struct.
	[[nodiscard]] virtual TypeId GetType () const = 0;
	// The fields of the struct value at Path ("" for the root; a nested struct, a keyed array's entry, a struct element),
	// in descriptor order with a base's first, FRT_TRANSIENT members left out. False, visiting nothing, when Path names no
	// struct value.
	virtual bool ForEachField (FStringView Path, TFunctionRef<void(const SReflectedField&)> Visit) const = 0;
	// The effective value at Path as a tree node (the root for ""); invalid when Path names nothing.
	[[nodiscard]] virtual HDataNode Read (FStringView Path) const = 0;
	// Whether the source holds Path's key itself (the override marker); false for the root and for a path naming nothing.
	[[nodiscard]] virtual bool IsPresent (FStringView Path) const = 0;
	[[nodiscard]] virtual bool IsReadOnly () const = 0;
	// Applies Edit; false, changing nothing, when the accessor is read-only or the edit does not apply.
	virtual bool RequestEdit (const SReflectedEdit& Edit) = 0;
};


// What a field path names in a type (ResolveReflectedPath).
struct SReflectedPath
{
	TypeId Type = InvalidTypeId;         // the value's type there (an optional's own type when the path ends on one)
	const SFieldInfo* Field = nullptr;   // the struct field the last segment named; null for the root and for an entry
	FStringView KeyField;                // a keyed array's element: its key field (the entry's key is the last segment)
	bool bValid = false;
};


// Field path -> what it names in Type, by the rules above, through the registry's STypeInfo alone (any thread).
[[nodiscard]] FRT_CORE_API SReflectedPath ResolveReflectedPath (
	const CTypeRegistry& Registry,
	TypeId Type,
	FStringView Path) noexcept;
// Path with every struct segment spelled by its field's current name (a former name replaced; entries and indices as
// given) into Out, the key a tree written by today's writers holds it under; false, Out empty, when Path names nothing.
FRT_CORE_API bool CanonicalReflectedPath (const CTypeRegistry& Registry, TypeId Type, FStringView Path, FString& Out);


/**
 * IReflectedAccess over two trees of one value: Own, the source's own keys (presence), and Effective, the merged value
 * (reads). The document accessor (J6) and CTypedInstanceAccess derive from it and keep the trees alive; SetTrees points
 * it at new ones after an edit. Read-only until a derived class says otherwise.
 *
 * Neither copyable nor movable: Own and Effective point into trees the derived object holds (an HDataNode is its tree's
 * address and an index), so a copy or a move would keep reading the source object's trees after it is gone. Hold an
 * accessor in place (std::optional::emplace, TUniquePtr). A derived class that wants copies writes them itself, through
 * the protected constructor and SetTrees over its own trees.
 */
class FRT_CORE_API CTreeLayersAccess : public IReflectedAccess
{
public:
	CTreeLayersAccess (const CTreeLayersAccess&) = delete;
	CTreeLayersAccess (CTreeLayersAccess&&) = delete;
	CTreeLayersAccess& operator= (const CTreeLayersAccess&) = delete;
	CTreeLayersAccess& operator= (CTreeLayersAccess&&) = delete;

	[[nodiscard]] virtual TypeId GetType () const override { return Type; }
	virtual bool ForEachField (FStringView Path, TFunctionRef<void(const SReflectedField&)> Visit) const override;
	[[nodiscard]] virtual HDataNode Read (FStringView Path) const override;
	[[nodiscard]] virtual bool IsPresent (FStringView Path) const override;
	[[nodiscard]] virtual bool IsReadOnly () const override { return true; }
	virtual bool RequestEdit (const SReflectedEdit& /*Edit*/) override { return false; }

protected:
	CTreeLayersAccess (TypeId InType, const SWalkOptions& InOptions) noexcept;
	void SetTrees (HDataNode InOwn, HDataNode InEffective) noexcept;
	[[nodiscard]] const SWalkOptions& GetOptions () const noexcept { return Options; }

private:
	// The node at Path below Root, or invalid (a `$` segment at a struct level names nothing).
	[[nodiscard]] HDataNode Find (HDataNode Root, FStringView Path) const;

	TypeId Type = InvalidTypeId;
	SWalkOptions Options;
	HDataNode Own;
	HDataNode Effective;
};


/**
 * A typed instance (Object, of struct Type) read-only (M6 decisions 12 and 45; [G6]): written to a full tree once, on the
 * constructing thread (the main thread: WriteTree reads the instance, TArrays and all), and read from that tree, so every
 * value it shows is what ReadTyped reads back into the same type. Presence is "differs from the type's C++ default"
 * (MakeOverrides of the defaults tree, CTypeRegistry::GetDefaultsTree, and the instance's tree): the override marker
 * a payload can have. References become text through Options.References; one it does not know is null and reported
 * (GetReport). Object need not outlive the accessor. Not copyable or movable (CTreeLayersAccess): the Loaded assets window
 * keeps one per selection in place, emplacing a new one when the selection changes.
 */
class FRT_CORE_API CTypedInstanceAccess final : public CTreeLayersAccess
{
public:
	CTypedInstanceAccess (TypeId InType, const void* Object, const SWalkOptions& InOptions = {});

	// What writing the instance reported (a reference with no text form, an enum value no entry names).
	[[nodiscard]] const SWalkReport& GetReport () const noexcept { return Report; }

private:
	CDataTree Full;
	CDataTree Overrides;
	SWalkReport Report;
};
}
