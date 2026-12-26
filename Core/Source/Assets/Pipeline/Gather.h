#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeDesc.h"


/**
 * Gathering (design §5.5 step 3): the typed half of a `.frt` document's or a CSV table's Analyze. From the parsed tree
 * and the document's reflected type it appends what the registry records, into the same SAnalyzeResult the importer
 * fills and GatherSchemaFree appends to (there is no second result type):
 * - the type's default tag values, then a tag per searchable field path (nested paths, multi-value arrays, keyed-array
 *   keys, TagAsName fields as Name tags);
 * - an edge per reference field, with its field path and flags (Declared, Hard or soft, Row, Bundle, EditorOnly) and
 *   SEdgeDecl::ExpectedType;
 * - for a table (Type is frt.DataTable), one sub-entry per row in the row type's table: key, effective RowId (the
 *   `$id` pin, else MakeSubId("row:" + key)), PinnedId, row tags with `Defaults:` applied;
 * - TYPE003/TYPE004/ROW001, a value its field cannot hold (DATA009) and layer-1/layer-2 validation problems (DATA001-004,
 *   DATA007) as diagnostics;
 * - bThroughRedirect and bComputedTagsDeferred (decision 11).
 *
 * Type is the document's reflected type; RowType the table's row type, InvalidTypeId for a data asset. Safe on workers:
 * it reads the tree and CTypeRegistry's STypeInfo only, and builds a temporary typed instance only for a
 * bWorkerConstructible type's computed tags and validators.
 *
 * Stage-0 declaration; the implementation is piece H5's (Assets/Pipeline/Gather.cpp).
 */
namespace frt::assets
{
FRT_CORE_API void GatherFromTree (
	reflect::TypeId Type,
	reflect::TypeId RowType,
	const reflect::CDataTree& Tree,
	const SAnalyzeInput& In,
	SAnalyzeResult& Out);

/**
 * The typed half of one record or row (decision 11), written once for both of its callers so that they give one
 * document the same tags and problems: GatherFromTree on the worker for a bWorkerConstructible type, and the registry's
 * main-thread step (AssetRegistry.cpp) for every other type. It builds a temporary instance of Type, reads the effective
 * value of Layers onto it (bottom to top; ReadEffective adds the C++ defaults layer, and what it cannot read the
 * untyped walk reported already), appends its computed tags to Tags and its meta::Validate problems (DATA007, field
 * paths after FieldPrefix: "Rows.Rifle556") to Diagnostics, with registry lookups through Lookup (null: none), then
 * destroys the instance. The caller decides where it runs: a worker only for a bWorkerConstructible type.
 */
FRT_CORE_API void GatherTypedObject (
	reflect::TypeId Type,
	std::span<const reflect::HDataNode> Layers,
	const SAnalyzeInput& In,
	const reflect::SValidateLookup* Lookup,
	FStringView FieldPrefix,
	std::vector<STagDecl>& Tags,
	std::vector<SDiagnostic>& Diagnostics);
}
