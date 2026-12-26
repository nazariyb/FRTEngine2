#pragma once

#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Reflect/DataTree.h"


namespace frt
{
struct SDiagnostic;
}


/**
 * CDataTree -> canonical YAML bytes (design §3.7, §15 I17): how every file FRT writes itself looks (`.frt` documents,
 * `.meta` files, the lock and migration files). Determinism and small diffs are format properties: two people who save
 * the same data get the same bytes, so a three-way merge works and a re-save without a change touches nothing.
 *
 * Why FRT writes the bytes itself rather than ordering what yaml-cpp emits (I17 first said "yaml-cpp emits", revised at
 * M4): yaml-cpp's emitter decides quoting by the value, formats floats its own way, indents sequences differently and
 * rewrites some text (YamlString.h), and none of that is ours to fix. yaml-cpp stays the parser: every result is read back
 * through ParseYaml and refused if it would not say the same thing, which is what makes "the emitter writes the bytes"
 * safe. This file includes no yaml-cpp and needs no IsYamlStorable.
 *
 * What the bytes are, for any tree:
 * - **Keys of a map**, at any depth: `$type`, `$version`, `$rowType`, `$rowVersion`, `$rowIdMode`, `$id`, `$note`, then any
 *   other `$`-key in the order the tree has them, or by key bytes with bSortKeys (a map keyed by `$`-ids; a map's `$`-keys
 *   always come first in it); then the rule's KeyOrder (a
 *   type's declared order, §3.2); then the rest in the order the tree has them, or all of the rest by key bytes with
 *   bSortKeys (table rows, keyed arrays and string maps: parallel additions merge). A reference (a map below the root
 *   holding `$asset`; the root is the document, whatever it holds) instead leads with `$asset`, `sub`, `row`, `id`,
 *   `path`. A rule's bKeyOrderOnly drops either lead: a meta's order is §3.2's alone.
 * - **Style:** block, two spaces per level, sequence items indented under their key, one key per line. Flow, `{ a: 1 }`
 *   and `[ a, b ]`, for references and what a rule's bFlow names (the policy flag a struct's `meta::Flow` becomes:
 *   EmitDocument's policy has one rule per flow field path), and always for what is below a flow node and for an empty
 *   map or sequence (`{}`, `[]`). The style the tree came in is ignored.
 * - **Scalars are never re-texted** (M5 decision 14): a plain scalar that says a typed value (`true`, `false`, an integer of
 *   any size or spelling, a float, `.inf`, `.nan`) is written plain with exactly its text, so `Gamma: 2.20`, `+5` and `007`
 *   keep their bytes. A scalar with a descriptor has its one spelling (std::to_chars' shortest round trip, decimal
 *   integers, enum names) before it gets here: EmitDocument re-texts those on a CDataTreeEdit through the typed
 *   AppendCanonicalNumber overloads below, the one place numbers are canonicalised; a meta's Settings never are. A null
 *   is `null`. The text of `$type`, `$rowType`, `$rowIdMode`, `$id`, `$note`, `$asset` and of a reference's own keys is
 *   never a number: one that spells a number or a boolean is quoted, so an id stays its digits. A reference's other keys
 *   are data like any.
 * - **Strings** (an enum's reflected name is one by the time it reaches a tree) are plain unless YAML (1.2 or 1.1) would
 *   type them (`yes`, `null`, `0x10`, `1e5`), they start with an indicator or a space, or end with a space, or hold `:`
 *   or `#` (so `"mesh:Body"`, always), a control character, a line break, or in flow a `,` `?` `[` `]` `{` `}`. Quoted
 *   means double-quoted on one line: no block scalars, no folding. Text that was quoted and needs none loses its quotes;
 *   a plain `yes`, which the strict typed reads take as text anyway, gains them. Keys follow the same rule.
 * - LF, a final newline, no BOM, no comments (authors who annotate use `$note`). An empty tree is no bytes at all.
 *
 * Refusal: invalid UTF-8 in a key or a scalar, a Raw node (nothing says its text fits where it would land), or any text
 * that would not read back through ParseYaml as the same data, for instance a key past yaml-cpp's limit of 1024 bytes. A
 * refused tree writes nothing, and the reason names the node's position in its source tree.
 *
 * Plain data on the caller's stack, std containers and FString only: safe on a worker.
 */
namespace frt::reflect
{
/**
 * What the shared rules cannot know about one map or sequence of a document. Path is its place from the root, map keys
 * separated by '.', with "*" for any key or any sequence item: "" is the root, "FireModes" the value of that key,
 * "FireModes.*" each of its values. A key that itself holds a '.' is reached with "*". The first rule that matches wins.
 */
struct SEmitRule
{
	FStringView Path;                           // "Rows", "Rows.*.Recoil", "Entities.*.Components.*": a rule names a path at any depth
	std::span<const FStringLiteral> KeyOrder;   // a map: these keys come first, in this order
	bool bFlow = false;                         // written in flow style, and everything below it
	bool bSortKeys = false;                     // a map: the keys KeyOrder leaves are sorted by bytes (ordinal)
	bool bKeyOrderOnly = false;                 // a map: no lead keys, for a format whose own order starts it (a meta, §3.2)
};


struct SEmitPolicy
{
	std::span<const SEmitRule> Rules;
	// Read the output back and refuse it unless it says the same. Off only for a caller about to compare the output with
	// bytes that have just been parsed into this tree (is this file canonical?), where equal bytes already prove it.
	bool bVerifyRoundTrip = true;
};


/**
 * Tree's canonical bytes into Out (replacing it). False with Out empty when the tree is refused; OutError then has
 * Severity Error, the Line and Column of the node in Tree's source (0 when it has none) and the Message. The caller fills
 * Code, File and Subject, as with ParseYaml.
 */
[[nodiscard]] FRT_CORE_API bool EmitCanonical (
	const CDataTree& Tree,
	const SEmitPolicy& Policy,
	FString& Out,
	SDiagnostic* OutError = nullptr);

// A number's canonical text: the shortest form std::to_chars finds that reads back as the same value at this precision
// (0.1f is "0.1", not the float's exact 0.100000001...), and ".inf", "-.inf", ".nan". For a builder of a tree from typed
// data: a float field's text must come from its own precision, since widening it to double first would print the noise.
FRT_CORE_API void AppendCanonicalNumber (FString& Out, double Value) noexcept;
FRT_CORE_API void AppendCanonicalNumber (FString& Out, float Value) noexcept;
// An integer field's canonical text: decimal, a '-' for a negative value, no '+', no leading zeros. One overload per
// width a descriptor holds (smaller integers promote to int32); a bool is no number and has no overload.
FRT_CORE_API void AppendCanonicalNumber (FString& Out, int64 Value) noexcept;
FRT_CORE_API void AppendCanonicalNumber (FString& Out, uint64 Value) noexcept;
FRT_CORE_API void AppendCanonicalNumber (FString& Out, int32 Value) noexcept;
FRT_CORE_API void AppendCanonicalNumber (FString& Out, uint32 Value) noexcept;
void AppendCanonicalNumber (FString& Out, bool Value) = delete;
}
