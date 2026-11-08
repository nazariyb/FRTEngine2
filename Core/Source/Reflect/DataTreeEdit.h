#pragma once

#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeDesc.h"


/**
 * The one way to change a tree (design §6.4, §6.6; M5 decision 26). CDataTree is immutable once built (DataTree.h), so
 * whatever edits a document - an upgrader, the three M5 document writers (EmitDocument's re-texting, `resave`, the dedupe
 * rewrite, the REF002 pin fix-it), M6's CDataDocument - makes a CDataTreeEdit from it, edits that, and calls Finish for a
 * CDataTree again.
 *
 * - Worker-safe: std containers and FString only (the CRT heap), never TLSF. One thread uses one CDataTreeEdit, reads
 *   included (a map of more than 8 entries builds its key index on its first lookup).
 * - Node ids: every node has a uint32 id that stays valid across edits of other nodes. An id is never reused: a node that
 *   is removed, or replaced (its key given another value), is gone together with everything below it (tombstoned), and
 *   every call with a gone id answers as with an invalid one (IsValid false, the empty answer, false, InvalidNode).
 *   Rename keeps the value's node.
 * - Positions: a node copied from the source tree keeps its line and column, and so does its key; a node made by an edit
 *   has none (0). Re-texting a scalar in place (SetScalarText) keeps its position, since it is the same value written
 *   differently. Finish passes every position on, so diagnostics on a finished tree still point into the source file.
 * - Order: a map keeps its entries in order; Set* on an existing key replaces the value in the key's place, a new key is
 *   appended; SetEntryOrder permutes them. Rules are the builder's: keys are unique (Rename refuses an existing key; Set
 *   replaces).
 * - Cost: finding a key in a map of more than 8 entries goes through a hash index (as CDataTree's does), so merging or
 *   diffing two maps of n keys key by key is linear in n, not quadratic.
 * - Aliasing: every FStringView argument may point into this tree (a key or a text read from it), and a source node may be
 *   in this tree (SetSubtree, AppendSubtree), even the target map itself or one of its ancestors: a call copies what it
 *   reads before it changes anything.
 * - Lifetime of views: the views GetKey and GetText return are valid until the next edit.
 *
 * Module code reaches a CDataTreeEdit only through reflect::SDataNodeRef (TypeDesc.h), whose functions are Core exports
 * (Reflect/DataNodeRef.cpp); this class is not module ABI.
 */
namespace frt::reflect
{
class FRT_CORE_API CDataTreeEdit
{
public:
	static constexpr uint32 InvalidNode = 0xFFFFFFFFu;

	// Empty: no root.
	CDataTreeEdit () noexcept;
	// A working copy of Source (empty when Source is), every node and key at its source position.
	explicit CDataTreeEdit (const CDataTree& Source);
	~CDataTreeEdit ();
	CDataTreeEdit (const CDataTreeEdit& Other);
	CDataTreeEdit (CDataTreeEdit&& Other) noexcept;
	CDataTreeEdit& operator= (const CDataTreeEdit& Other);
	CDataTreeEdit& operator= (CDataTreeEdit&& Other) noexcept;

	// Replaces everything with a copy of Source. Every id given out before is gone.
	void Reset (const CDataTree& Source);
	// Replaces everything with an empty block map as the root, and returns the root. Every id given out before is gone.
	uint32 ResetToMap ();

	[[nodiscard]] bool IsEmpty () const noexcept;
	// The root's id; InvalidNode when empty.
	[[nodiscard]] uint32 GetRoot () const noexcept;
	// The handle a module's upgrader receives (SDataNodeRef) for Node of this tree.
	[[nodiscard]] SDataNodeRef Ref (uint32 Node) noexcept;
	// How many ids were ever given out (live and gone): an upper bound of every id.
	[[nodiscard]] uint32 GetIdCount () const noexcept;

	// ---- Reading (every call on a gone or unknown id answers as HDataNode does for an invalid handle) ----
	[[nodiscard]] bool IsValid (uint32 Node) const noexcept;
	[[nodiscard]] EDataNodeKind GetKind (uint32 Node) const noexcept;
	// HDataNode::IsNull's rule: a Null node, or a Plain scalar spelling null ("", "~", "null").
	[[nodiscard]] bool IsNull (uint32 Node) const noexcept;
	[[nodiscard]] EScalarStyle GetScalarStyle (uint32 Node) const noexcept;
	[[nodiscard]] ECollectionStyle GetCollectionStyle (uint32 Node) const noexcept;
	// A scalar's or Raw node's text. Valid until the next edit.
	[[nodiscard]] FStringView GetText (uint32 Node) const noexcept;
	[[nodiscard]] uint32 GetLine (uint32 Node) const noexcept;
	[[nodiscard]] uint32 GetColumn (uint32 Node) const noexcept;

	// A map's entries or a sequence's items, in order.
	[[nodiscard]] uint32 GetCount (uint32 Node) const noexcept;
	// Empty for a sequence. Valid until the next edit.
	[[nodiscard]] FStringView GetKey (uint32 Node, uint32 Index) const noexcept;
	[[nodiscard]] uint32 GetValue (uint32 Node, uint32 Index) const noexcept;
	// The value of Map's Key (byte for byte), InvalidNode when absent or Map is no map.
	[[nodiscard]] uint32 FindChild (uint32 Map, FStringView Key) const noexcept;
	// The entry index of Key in Map.
	[[nodiscard]] std::optional<uint32> FindKeyIndex (uint32 Map, FStringView Key) const noexcept;
	// HDataNode::Find's '.'-separated path (a decimal segment indexes a sequence) below Node.
	[[nodiscard]] uint32 Find (uint32 Node, FStringView Path) const noexcept;

	// HDataNode's strict typed reads of a scalar node (the same rules: they read through a one-node CDataTree).
	[[nodiscard]] std::optional<bool> AsBool (uint32 Node, SDiagnostic* OutError = nullptr) const;
	[[nodiscard]] std::optional<int64> AsInt64 (uint32 Node, SDiagnostic* OutError = nullptr) const;
	[[nodiscard]] std::optional<double> AsDouble (uint32 Node, SDiagnostic* OutError = nullptr) const;

	// ---- Editing a key of a map (InvalidNode or false when Map is no live map) ----
	// Key's value set (created, or replaced in place); the new value's id.
	uint32 SetScalar (uint32 Map, FStringView Key, FStringView Text, EScalarStyle Style = EScalarStyle::Plain);
	uint32 SetNull (uint32 Map, FStringView Key);
	uint32 SetMap (uint32 Map, FStringView Key, ECollectionStyle Style = ECollectionStyle::Block);
	uint32 SetSequence (uint32 Map, FStringView Key, ECollectionStyle Style = ECollectionStyle::Block);
	// A copy of Source's subtree (positions kept); an invalid Source fails.
	uint32 SetSubtree (uint32 Map, FStringView Key, HDataNode Source);
	// A copy of this tree's SourceNode subtree as it is before the call (it may be Map itself, an ancestor or the value
	// being replaced).
	uint32 SetSubtree (uint32 Map, FStringView Key, uint32 SourceNode);
	bool Remove (uint32 Map, FStringView Key);
	// The entry keeps its value (the same node) and its place under NewKey; false when NewKey exists or Key does not.
	bool Rename (uint32 Map, FStringView Key, FStringView NewKey);

	// ---- Appending to a sequence ----
	uint32 AppendScalar (uint32 Sequence, FStringView Text, EScalarStyle Style = EScalarStyle::Plain);
	uint32 AppendNull (uint32 Sequence);
	uint32 AppendMap (uint32 Sequence, ECollectionStyle Style = ECollectionStyle::Block);
	uint32 AppendSequence (uint32 Sequence, ECollectionStyle Style = ECollectionStyle::Block);
	uint32 AppendSubtree (uint32 Sequence, HDataNode Source);
	uint32 AppendSubtree (uint32 Sequence, uint32 SourceNode);

	// The value of a map entry or a sequence item, by index, replaced by a copy of Source (the old value gone; a map entry
	// keeps its key). The new value's id.
	uint32 SetSubtreeAt (uint32 Node, uint32 Index, HDataNode Source);

	// A map entry or a sequence item removed by index (its value gone).
	bool RemoveAt (uint32 Node, uint32 Index);
	// Every entry or item removed (their values gone); the node itself stays.
	bool Clear (uint32 Node);
	// A map's entries or a sequence's items permuted: entry i becomes the one at Order[i] before the call (Order holds every
	// index once; false, and nothing changes, otherwise). Keys, values and their ids and positions stay.
	bool SetEntryOrder (uint32 Node, std::span<const uint32> Order);

	// ---- A node in place (same id) ----
	// A scalar's text and style replaced (keeps its id and position): EmitDocument's canonical re-texting.
	bool SetScalarText (uint32 Node, FStringView Text, EScalarStyle Style);
	bool SetCollectionStyle (uint32 Node, ECollectionStyle Style);

	/**
	 * The edited tree into Out (replacing it). False (Out empty, OutError filled) only if the builder refuses it, which
	 * the edit rules above make impossible short of nesting deeper than CDataTreeBuilder::DefaultMaxDepth.
	 */
	bool Finish (CDataTree& Out, SDiagnostic* OutError = nullptr) const;
	// The same; an empty tree when refused.
	[[nodiscard]] CDataTree Finish () const;
	// Node's subtree alone as a tree (positions kept): what SetSubtree copies from this tree.
	bool FinishSubtree (uint32 Node, CDataTree& Out, SDiagnostic* OutError = nullptr) const;

private:
	struct SEntry
	{
		FString Key;               // empty in a sequence
		uint32 KeyLine = 0u;
		uint32 KeyColumn = 0u;
		uint32 Value = InvalidNode;
	};

	struct SNode
	{
		EDataNodeKind Kind = EDataNodeKind::Null;
		uint8 Style = 0u;          // EScalarStyle or ECollectionStyle
		bool bAlive = true;
		uint32 Line = 0u;
		uint32 Column = 0u;
		FString Text;              // Scalar, Raw
		std::vector<SEntry> Children;   // Map entries, Sequence items
		// A map of more than IndexMinEntries entries: key hash -> entry index, built by the first lookup that needs it and
		// dropped by any edit that moves entries (RemoveAt, Clear, SetEntryOrder); appends and renames keep it current.
		mutable std::unordered_multimap<size_t, uint32> KeyIndex;
		mutable bool bIndexed = false;
	};

	static constexpr uint32 IndexMinEntries = 8u;

	[[nodiscard]] const SNode* Live (uint32 Node) const noexcept;
	[[nodiscard]] SNode* LiveMap (uint32 Node) noexcept;
	[[nodiscard]] SNode* LiveSequence (uint32 Node) noexcept;
	uint32 AddNode (EDataNodeKind Kind, uint8 Style, uint32 Line, uint32 Column);
	uint32 Import (HDataNode Source);
	void Kill (uint32 Node) noexcept;
	static void DropIndex (const SNode& Map) noexcept;
	[[nodiscard]] static size_t HashKey (FStringView Key) noexcept;
	// Places Value under Key in Map: replaces (and kills) an existing value in its place, or appends.
	uint32 PlaceInMap (uint32 Map, FStringView Key, uint32 Value);
	uint32 PlaceInSequence (uint32 Sequence, uint32 Value);
	bool Emit (uint32 Node, CDataTreeBuilder& Builder) const;
	[[nodiscard]] std::optional<CDataTree> ScalarTree (uint32 Node) const;

	std::vector<SNode> Nodes;
	uint32 Root = InvalidNode;
};
}
