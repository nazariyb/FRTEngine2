#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTree.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeDesc.h"


/**
 * The one writer of `.frt` documents (design §3.7, §3.8, §4.4; M5 decisions 14 and 15): every document FRT writes -
 * `assets resave`, the dedupe `$asset` rewrite, the REF002 pin fix-it, and from M6 the editor's Save - is a tree edited
 * through CDataTreeEdit and turned into bytes here, through the canonical emitter (Reflect/CanonicalEmitter.h) with the
 * policy the document's type gives. No archive writes a document.
 *
 * What EmitDocument adds to the emitter's shared rules (one walk over a CDataTreeEdit of the tree, then EmitCanonical):
 * - `$`-keys first in the emitter's fixed order (`$type`, `$version`, `$rowType`, `$rowVersion`, `$rowIdMode`, `$id`,
 *   `$note`, then any other `$`-key) in every map at any depth ([G5]); `$version` and `$rowVersion` only when above 1;
 *   a mapping keyed by `$`-ids sorted by key wherever it is, a field's or an unknown key's ([G4], [G5]);
 * - a struct's fields in descriptor order (a base's first), then unknown keys verbatim in their original order (TYPE003 is
 *   the gatherer's; a former name the current name stands beside is one); a table's root as `Defaults`, `Rows`; rows,
 *   keyed arrays, string maps and untyped mappings keyed by `$`-ids sorted by key (ordinal), so parallel additions merge.
 *   The order is put on the working copy while the document is walked, at every depth it nests (up to MaxWalkDepth), so
 *   a struct that reaches itself is as canonical at its tenth level as at its first;
 * - flow style for structs and fields marked meta::Flow, custom values (`[r, g, b, a]`), flags lists and references,
 *   through one emitter rule per flow position that occurs, keys of rows and per-key containers and sequence items as '*';
 * - scalars with a descriptor re-texted canonically on the working copy (the one place numbers are canonicalised,
 *   decision 14): numbers by AppendCanonicalNumber at the field's own width, booleans true/false, custom values through
 *   their ops; a scalar its field cannot read is left as written. Scalars without a descriptor (unknown keys, `$note`)
 *   and every reference's bytes are left exactly as read (decision 15).
 * frt.DataTable is recognised by its TypeId (core_types::Get().DataTable); its row type is `$rowType`'s (FormerTypeNames
 * resolved).
 */
namespace frt::reflect
{
/**
 * The emitter policy of one document type: owns the rule paths and key orders the SEmitPolicy's spans point at. The key
 * orders are the bound descriptors' field names (the module image's .rdata), so a policy lives no longer than the call
 * that made it: never across a module reload. Movable, not copyable.
 */
class FRT_CORE_API CEmitPolicy
{
public:
	// One rule as the policy owns it: SEmitRule's fields with the path's storage.
	struct SRule
	{
		FString Path;
		std::vector<FStringLiteral> KeyOrder;
		bool bFlow = false;
		bool bSortKeys = false;
	};

	CEmitPolicy () = default;
	// Rules in match order (the first that matches a path wins).
	explicit CEmitPolicy (std::vector<SRule> InRules);
	CEmitPolicy (CEmitPolicy&&) noexcept = default;
	CEmitPolicy& operator= (CEmitPolicy&&) noexcept = default;
	CEmitPolicy (const CEmitPolicy&) = delete;
	CEmitPolicy& operator= (const CEmitPolicy&) = delete;

	[[nodiscard]] const SEmitPolicy& Get () const noexcept { return Policy; }
	[[nodiscard]] std::span<const SEmitRule> GetRules () const noexcept { return Rules; }

private:
	std::vector<SRule> Specs;
	std::vector<SEmitRule> Rules;
	SEmitPolicy Policy;
};

/**
 * The emitter rules EmitDocument uses for Document (of type Type: a data asset's type, or frt.DataTable with its rows'
 * `$rowType`): one bFlow rule per flow position the document holds. The order is not a rule: EmitDocument puts it on its
 * working copy, so emitting Document as it is with this policy alone is not canonical. An unknown or unbound type, or a
 * root that is no map, gives no rules.
 */
[[nodiscard]] FRT_CORE_API CEmitPolicy MakeEmitPolicy (const CDataTree& Document, TypeId Type, const SWalkOptions& Options = {});

/**
 * Tree (a `.frt` document) of type Type as canonical bytes into Out. False, with Out empty and OutError filled (as
 * EmitCanonical fills it), when the emitter refuses the tree or its root is no map.
 */
[[nodiscard]] FRT_CORE_API bool EmitDocument (const CDataTree& Tree, TypeId Type, FString& Out, SDiagnostic* OutError = nullptr,
	const SWalkOptions& Options = {});
}
