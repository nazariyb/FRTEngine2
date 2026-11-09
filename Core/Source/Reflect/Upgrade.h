#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/TypeDesc.h"


/**
 * Source-schema evolution on the tree (design §6.6): a document is brought to its type's current version by the type's
 * upgraders, run on the document's working copy (CDataTreeEdit) before anything typed reads it, and its renamed names
 * (FormerTypeNames in `$type`/`$rowType`, FormerNames of fields at any depth) are resolved to the current ones.
 *
 * RunUpgraders is pure and worker-safe: it reads the type registry (read-only after registration) and the bound
 * descriptors' upgrader functions, edits only the tree it is given, and writes nothing else (no registry, no file).
 * Whoever writes the upgraded tree back is a document writer (decision 15: `resave`), never the read path.
 *
 * - A data asset (any type but frt.DataTable): `$type` names Type or one of its FormerTypeNames (then rewritten to the
 *   current name, bThroughRedirect). `$version` (absent: 1) is upgraded to the type's Version by its upgraders, in
 *   order: step From turns a From tree into From + 1; a version with no step of its own needs no change. `$version` is
 *   then the type's Version (EmitDocument leaves out a `$version` of 1).
 * - A data table (Type is core_types::Get().DataTable, recognised by its TypeId): the row type is `$rowType` (rewritten to
 *   the current name when it is a FormerTypeName), `$rowVersion` is upgraded the same way, and the row type's upgraders run
 *   on `Defaults:` and on every row of `Rows:`, each as the object an upgrader receives. A `$rowType` that is missing or
 *   unknown leaves the document alone (TYPE001 is the gatherer's). The run goes version by version over the whole
 *   document: step v on `Defaults:`, then on each row there when step v starts (by node id, so a step that adds, removes
 *   or renames rows shifts nothing), then step v + 1; every step sees the document at one version.
 * - A version above the type's (written by a newer build) runs no upgrader and renames nothing: TYPE005, a warning, and
 *   bNewerVersion (decision 27); the gatherer reads the fields that match.
 * - Then FormerNames: a key that is a field's former name is renamed to the field's name, at any depth the descriptors
 *   reach (nested structs, array items, string-map and keyed-array values, optionals), unless the current name is there
 *   too (then the old key stays, an unknown key). Any rename sets bThroughRedirect.
 *
 * An upgrader that returns false stops the run: the result is !bOk with its reports, plus an Error saying it failed
 * unless it reported an Error itself (a warning does not count), and the tree is left as that upgrader left it. Diagnostics carry Subject = Options.Subject and a FieldPath ("Rows.Rifle556",
 * plus what an upgrader reported below it).
 */
namespace frt::reflect
{
class CTypeRegistry;

struct SUpgradeOptions
{
	CTypeRegistry* Registry = nullptr;         // null: CTypeRegistry::Get()
	FStringView Subject;                      // the document's mount path, for diagnostics
};

struct SUpgradeResult
{
	bool bOk = true;                // false: an upgrader failed, or `$version`/`$rowVersion` is not a positive integer
	bool bUpgraded = false;         // at least one upgrader ran (LoadedThroughRedirect, §6.6)
	bool bNewerVersion = false;     // TYPE005: written by a newer build, nothing ran
	bool bThroughRedirect = false;  // a FormerTypeName or a FormerName was read
	uint32 FromVersion = 1u;        // the document's version (of its rows, for a table)
	uint32 ToVersion = 1u;          // after the run
	std::vector<SDiagnostic> Diagnostics;
};

/**
 * Upgrades the document in Tree (its root map) of type Type (the document type: a data asset's reflected type, or
 * frt.DataTable). An unbound or unknown Type, or an empty tree, does nothing.
 */
FRT_CORE_API SUpgradeResult RunUpgraders (TypeId Type, CDataTreeEdit& Tree, const SUpgradeOptions& Options = {});

/**
 * Whether RunUpgraders would change or report anything for the document at Root (a parsed or cached tree) of type Type,
 * read-only and without a working copy: a `$version`/`$rowVersion` other than the type's Version (below: upgraders and the
 * new version; above: TYPE005) or one that is no positive integer, a FormerTypeName in `$type`/`$rowType`, or a key that
 * is a field's FormerName (with the current name absent) anywhere the descriptors reach. False: the tree is read as it is
 * (RunUpgraders would leave it byte-identical and report nothing), so the common read skips copying it into a
 * CDataTreeEdit. Pure and worker-safe, like RunUpgraders.
 */
[[nodiscard]] FRT_CORE_API bool NeedsUpgraders (TypeId Type, HDataNode Root, const SUpgradeOptions& Options = {});

namespace detail
{
// What SUpgradeContext::Impl points at while one upgrader runs (Reflect/DataNodeRef.cpp reads it).
struct SUpgradeRun
{
	CDataTreeEdit* Tree = nullptr;
	uint32 Document = 0u;            // the document's root node
	uint32 FromVersion = 0u;
	uint32 TypeVersion = 0u;
	FStringView FieldPrefix;         // "Rows.Rifle556", "Defaults", "" for a data asset
	FStringView Subject;
	std::vector<SDiagnostic>* Diagnostics = nullptr;
	bool bReportedError = false;   // the upgrader reported an Error (its failure is then said)
};
}
}
