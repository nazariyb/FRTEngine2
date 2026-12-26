#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Reflect/TypeDesc.h"


/**
 * The Document importer (design §5.5, §6.2, §7.11; M5 piece H5): Analyze of a `.frt` document - a data asset, a data
 * table, a material, an input map or action - by its reflected type.
 *
 * 1. Read the file whole, hashing it in the same pass (ReadWholeFileHashed).
 * 2. Route it by its header (Reflect/DocumentHeader.h, decision 3), before any YAML parse: `$type` names the document's
 *    reflected type (or one of its FormerTypeNames); an asset type that names it as DocumentType is the record's asset
 *    type (frt.DataTable for tables, frt.Material for materials, frt.InputActionMap and frt.InputAction), else a
 *    registered type of role DataAsset is a data asset (frt.DataAsset); anything else is TYPE001 (RouteDocument). A
 *    document whose type the Types filter excludes is registered with no parse at all (the registry flags it
 *    TypeExcluded). A header the scanner cannot read whole (`$type` not first, a BOM, quotes) routes from the full parse
 *    instead; `$type` not first is TYPE004 (the gatherer's).
 * 3. The tree: the binary tree cache (SAnalyzeContext::TreeCache, keyed by the content hash), else ParseYaml and a Put.
 * 4. The type's upgraders on a working copy when the tree needs them (NeedsUpgraders; a version above the type's is
 *    TYPE005 and runs none), then GatherFromTree (Pipeline/Gather.h): tags, edges, rows, layer-1 validation, computed
 *    tags and layer 2 on a worker-constructible type. A type that is not keeps the tree for the registry's main-thread
 *    step (SAnalyzeResult::DeferredTree). A material's root `base:` is gathering's one Build | Declared edge (M7
 *    decision 14); Analyze declares nothing else (decision 13). An input map's binding texts are parsed here (DATA007).
 * 5. A document of an unregistered type, or a table of an unregistered row type, gets the schema-free scan (§5.5 step 4:
 *    `$asset` edges flagged Schemaless, generic rows) and the record flags Schemaless | StaleTags, so the next scan of its
 *    folder (one follows a module load that registers types) analyzes it again.
 *
 * The record of a type that is Primary (a meta::Primary data asset; a table, primary with alias DataTable) has
 * ERecordFlags::Primary and PrimaryName = the file's stem (§10.2). LoadedThroughRedirect: a FormerTypeName, a field's
 * FormerName or an upgrader was read. Safe on workers; reads nothing but the file, the type registry and the context.
 *
 * Its builds (M7 decision 21: Core's importers name their own): the routed asset type's DocumentBuilder - DataAsset for a
 * data asset, an input map or an input action (an empty DocumentBuilder means DataAsset too), DataTable for a table,
 * Material for a material; none for a document no asset type took (TYPE001).
 */
namespace frt::assets
{
// Where one Document Analyze spent its time (SAnalyzeContext::Timings): milliseconds, added to; the D7 benchmark prints it.
struct SDocumentTimings
{
	double ReadHash = 0.0;
	double Header = 0.0;
	double CacheGet = 0.0;
	double Parse = 0.0;
	double CachePut = 0.0;
	double Upgrade = 0.0;
	double Gather = 0.0;
	uint32 Analyzed = 0u;
	uint32 Parsed = 0u;
	uint32 CacheHits = 0u;
};


/**
 * Where a document's `$type` and `$rowType` route it (§6.2's dispatch table; decisions 4 and 9, gameplay addendum [G1]).
 * Problem empty: routed, Type the document type (a data asset's struct, or frt.DataTable), RowType the table's row type,
 * AssetType the record's asset type. Otherwise Problem is TYPE001's message about ProblemField ("$type" or "$rowType"):
 * a missing or unknown name (bUnknownName: a module that registers it later may route it), a registered type of a role
 * other than DataAsset that no asset type names as DocumentType (a row type, a nested struct, a component, importer
 * settings), a `$rowType` that is missing, unknown or no TableRow.
 * Type and AssetType are still set when `$type` routed and only `$rowType` failed (the record is a table whose rows are
 * gathered schema-free). bThroughRedirect: a name was a FormerTypeName.
 */
struct SDocumentRoute
{
	reflect::TypeId Type = reflect::InvalidTypeId;
	reflect::TypeId RowType = reflect::InvalidTypeId;
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
	bool bThroughRedirect = false;
	bool bUnknownName = false;
	FString Problem;
	FStringLiteral ProblemField = "$type";

	[[nodiscard]] bool IsRouted () const noexcept { return Problem.IsEmpty(); }
};


[[nodiscard]] FRT_CORE_API SDocumentRoute RouteDocument (FStringView TypeName, FStringView RowTypeName);

// The most a `.frt` document is read for (a 50k-row table is about 8 MB).
inline constexpr uint64 MaxDocumentBytes = 256ull * 1024u * 1024u;


namespace importers
{
[[nodiscard]] const IAssetImporter& GetDocumentImporter () noexcept;
}
}
