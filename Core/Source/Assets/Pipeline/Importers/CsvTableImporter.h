#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"
#include "Reflect/Csv.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeDesc.h"


/**
 * The DataTable.Csv importer (design §3.6, §5.5, §7.11; M5 decision 7, piece J5): Analyze of a CSV data table by its row
 * type. CSV is generic, so the importer claims no extension: a `.csv` file is a table only where a rule (`Importer:
 * DataTable.Csv`) or its meta (`Importer: DataTable.Csv`) says so. Its settings type is frt.CsvTableSettings: Delimiter,
 * DecimalSeparator, KeyColumn (empty: the first column) and RowType, all four Analyze-relevant, so editing one in the
 * meta or a rule re-analyzes exactly the files it applies to.
 *
 * 1. Read the file whole, hashing it in the same pass (ReadWholeFileHashed). A UTF-16 file is transcoded with a DATA008
 *    warning; anything else is read as it is stored, so the codec sees (and warns about) a UTF-8 byte order mark; text
 *    that is not UTF-8 is a DATA008 error and no rows. A Delimiter or DecimalSeparator the codec cannot read with, and a
 *    KeyColumn the header lacks, are DATA008 errors at their setting (FieldPath Settings.<field>), in the file that sets
 *    it: the meta at the key's line when the meta holds it (or the resolver's provenance when it kept one); else the
 *    CSV stays named and the message says that a rule or the default sets it. A RowType problem (step 2) is placed so.
 * 2. The row type: RowType must name a registered type of role TableRow (or one of its FormerTypeNames: the record is
 *    LoadedThroughRedirect), else TYPE001 at Settings.RowType and the rows are gathered schema-free (Schemaless;
 *    StaleTags too for a name no module registered yet: the folder's next scan analyzes the file again. The registry's
 *    module-load rescan, AppendWaitingDocuments, takes Document records only so far, so a module load alone does not.) A table whose type frt.DataTable the Types filter excludes is registered without being read further.
 * 3. The one CSV codec (Reflect/Csv.h) reads the text into the `.frt` table shape, `Rows: { key: { column: cell } }`, with
 *    its DATA008 and ROW001 problems at their cells' lines and columns.
 * 4. Columns map to the row type's fields by serialized name (MapCsvColumns): a field's name or one of its FormerNames,
 *    a dotted column (`Recoil.Pitch`) for a field of a nested struct, at any depth; the mapped tree spells each field by
 *    its current name. A second column of a field already mapped (by another spelling) is TYPE003. A column whose field a cell cannot
 *    hold - an array, a keyed array, a string map, a struct without a field named, a flag set, a custom value - is
 *    DATA006 (use a `.frt` table); a column that names no field is TYPE003. Each is reported once, at its header cell,
 *    and its cells are not read. A missing column, and an empty cell, mean "default".
 * 5. GatherFromTree (Pipeline/Gather.h) over the mapped tree, exactly as for an equal `.frt` table: the same RowIds
 *    (MakeSubId("row:" + key); CSV has no `$id`, so a renamed row keeps its id through the meta's SubAssets.Renamed,
 *    `"row:NewKey": "row:OldKey"`), tags, edges and row problems. Number cells are given their YAML spelling for the
 *    file's DecimalSeparator (ReadCsvNumber), a bool cell's TRUE/False its lower case; enum cells hold names; reference
 *    cells hold one of §4.4's three string forms: a mount path (a Path edge), `Alias:Name` or `DataTable:T#Row` (name
 *    edges the registry resolves).
 *
 * 6. The mapped tree goes into the tree cache (SAnalyzeContext::TreeCache, the DDC's Intermediate bucket) under
 *    MakeCsvTreeKey, never under the content hash alone (that key holds a `.frt` document's parsed YAML), so the Data
 *    Browser's slow columns read a CSV table's rows from a cached tree, the one way they read any table's.
 *
 * Translate (M6 piece H6, §7.1, §7.11), the record's cached Translate step (CsvTranslateBuilderName; DDC bucket
 * Intermediate, IBuildContext::GetIntermediate): the same steps 1, 3 and 4 over the step's recorded source (IBuildContext::
 * ReadSource) and settings, with the row type taken through IBuildContext::GetType (a recorded Schema input: a field of it
 * renamed or added translates the table again, since headers bind to fields here), give the mapped tree in a table
 * document's shape, `{ $type: frt.DataTable, $rowType: <RowType>, Rows: { ... } }` (TranslateCsvTable), which the DataTable
 * builder cooks exactly as an equal `.frt` table; Translate itself writes it as one value, "Intermediate", the tree's
 * binary form (CDataTree::Serialize), which keeps each cell's line and column, so the builder's problems still name the
 * CSV's cells. All four settings key the step and none keys the table's. It reads nothing but the step's source, settings
 * and the type registry, and reports through the context; any error of the codec fails it, ROW001 included (a
 * row without a key or with a repeated key is not in the tree, so the DataTable builder, which checks every key it gets,
 * could not see it). No `.meta` is read: a settings problem is reported at its setting's field path.
 *
 * Tables are primary with alias DataTable: the record has ERecordFlags::Primary and PrimaryName = the file's stem
 * (`Ammo.table.csv` is DataTable:Ammo). Safe on workers; reads nothing but the file, the type registry and the context,
 * except on step 1's settings errors, which read the file's `.meta` to place the problem when the resolver kept no
 * provenance (a scan resolves without it, explain with it). That location is not part of what decides re-analysis: an
 * edit of the meta that moves the key's line without changing a setting leaves the stored problem at the old line until
 * the file is analyzed again, and explain names the deciding rule file where a scan names the meta or the CSV.
 */
namespace frt::assets
{
/**
 * What MapCsvColumns made of a CSV's columns for RowType: the mapped tree (`Rows: { key: { field: value } }`, nested maps
 * for dotted columns, every scalar at its cell's line and column) and the problems of the columns (TYPE003, DATA006;
 * Subject and File left to the caller). bThroughRedirect: a column named its field by a FormerName (the record is
 * LoadedThroughRedirect, as a `.frt` table read through one is).
 */
struct SCsvMapping
{
	reflect::CDataTree Tree;
	std::vector<SDiagnostic> Diagnostics;
	bool bThroughRedirect = false;
};


/**
 * Maps Csv (ReadCsv's result) to the fields of RowType (a bound TableRow type) as step 4 above says, writing number cells
 * with DecimalSeparator ('.' or ',') as YAML numbers. False only when the tree cannot be built (OutError says why).
 */
[[nodiscard]] FRT_CORE_API bool MapCsvColumns (
	const reflect::SCsvReadResult& Csv,
	reflect::TypeId RowType,
	char DecimalSeparator,
	SCsvMapping& Out,
	SDiagnostic* OutError = nullptr);

/**
 * The tree-cache key of a CSV table's mapped tree: what the tree depends on besides the file's bytes (ContentHash) - the
 * record's AnalyzeStamp (the importer's version and the four Analyze-relevant settings: MakeAnalyzeStamp) and the row
 * type's schema (SSchemaRecord::SchemaHashDev: its fields and their former names are what the columns map to). XXH3_64
 * of the three under seeds 0, 1 and 2 fills the 20 bytes. The importer puts the tree under it at Analyze; the Data
 * Browser (CDataView) reads a CSV row's slow cells by it, from the record's stamp and the row's type.
 */
[[nodiscard]] FRT_CORE_API hash::SContentHash MakeCsvTreeKey (
	const hash::SContentHash& ContentHash,
	uint64 AnalyzeStamp,
	const hash::SContentHash& RowSchemaHash) noexcept;

// The Assets/BuilderVersions.inl row whose version keys the Translate step (ImporterTable's TranslateBuilder column).
inline constexpr FStringLiteral CsvTranslateBuilderName = "Translate:DataTable.Csv";

// The most a CSV table is read for (a 50k-row table is a few MB).
inline constexpr uint64 MaxCsvTableBytes = 256ull * 1024u * 1024u;

class IBuildContext;
struct SBuildOutputs;

/**
 * DataTable.Csv's Translate as a tree (see above): the step's CSV source read with Settings (frt.CsvTableSettings, resolved
 * for the file) and mapped to its RowType, into Out as a table document. False after an error was reported through
 * Context: text that is no UTF-8, a Delimiter or DecimalSeparator the codec cannot read with, no header or key column, any
 * error the codec reports (a row without a key, a repeated or case-only key: ROW001; a ragged row: DATA008), a RowType that
 * names no bound row type. A builder source (the Translate:DataTable.Csv row of Assets/BuilderVersions.inl); any thread.
 */
[[nodiscard]] FRT_CORE_API bool TranslateCsvTable (
	IBuildContext& Context,
	const SResolvedSettings& Settings,
	reflect::CDataTree& Out);


namespace importers
{
[[nodiscard]] const IAssetImporter& GetCsvTableImporter () noexcept;
}
}
