#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/DataTree.h"


/**
 * The one CSV codec (design §3.6; M5 decision 7): a CSV data table's text -> the same tree shape a `.frt` table has,
 * `Rows: { <key>: { <column>: <cell> } }`, so `DataTable.Csv`'s Analyze (M5), its Translate (M6) and the export and
 * merge of M11 share one reader and gather through the one GatherFromTree. Mapping columns to the row type's fields is
 * the importer's (it needs the type); the writer half arrives with M11, in this file.
 *
 * The format is RFC 4180 with the delimiter and the decimal separator of the file's settings (`frt.CsvTableSettings`):
 * the first record is the header, one cell per column name; every other record is a row. A cell is either unquoted (its
 * bytes up to the next delimiter or line break) or quoted (`"` ... `"`, with `""` for one quote; it may hold delimiters and
 * line breaks). Records end at LF, CRLF or a lone CR. An empty line, and a record whose cells are all empty (Excel writes
 * `,,,` for an empty row), is skipped.
 *
 * The tree: the key column's cell is the row's key; every other column is a key of the row's map, in header order. A
 * cell is a Plain scalar of its text (CSV quoting says nothing about type: `"5"` is the number 5 as much as 5 is), except
 * a quoted cell that would read as null (`""`, `"~"`, `"null"`), which is a DoubleQuoted scalar, an explicit empty or
 * literal text. An unquoted empty cell is left out of its row: a missing value means "default", like a missing column.
 * Cell texts are kept byte for byte, decimal commas included; ReadCsvNumber gives a number cell its YAML spelling for a
 * field the importer knows is a number. Each scalar and key carries its cell's line and column (from 1, the column in
 * bytes, a quoted cell's at its opening quote), so a diagnostic about a field points into the CSV.
 *
 * Diagnostics (Severity, Code, Line, Column, FieldPath and Message; the caller fills Subject and File):
 * - DATA008, the file's format: a UTF-8 byte order mark (warning; skipped); a header with no configured delimiter that
 *   another usual one would split (`,` `;` tab `|`, warning); a column whose cells use the other decimal separator (warning,
 *   once per column); a quote inside an unquoted cell, text after a closing quote, or a quoted cell open at the end of the
 *   text (warning); a row with more or fewer cells than the header (**error**, the row still read: missing cells are
 *   defaults, extra ones dropped); Excel's mangling of the key column: scientific notation (`1.23457E+11`) or numeric keys
 *   that lost the leading zeros other keys still have (warning); an empty or repeated column name (warning, the column
 *   dropped); invalid settings, no header, or no column of the configured key name (error, no rows: ReadCsv fails).
 * - ROW001 (error): a row without a key (skipped), a key that repeats an earlier row's (the later row skipped), or one
 *   that differs from an earlier key only in case (both kept; the importer's gather reports nothing more about it).
 * FieldPath is `Rows.<key>.<column>` for a cell, `Rows.<key>` for a row, and the column's name for a header problem.
 *
 * Plain data, std containers and FString only: safe on a worker. Never throws.
 */
namespace frt::reflect
{
struct SCsvReadOptions
{
	char Delimiter = ',';
	char DecimalSeparator = '.';   // '.' or ','
	FStringView KeyColumn;         // the key column's name in the header; empty: the first column
};

// One column of the header, in file order.
struct SCsvColumn
{
	FString Name;
	uint32 Line = 0u;
	uint32 Column = 0u;
};

struct SCsvReadResult
{
	CDataTree Tree;                       // `Rows: { ... }`; empty when ReadCsv failed
	std::vector<SCsvColumn> Columns;      // every column the rows' maps may hold, the key column included, in file order
	uint32 KeyColumnIndex = 0u;           // into Columns
	uint32 RowCount = 0u;                 // rows in Tree
	std::vector<SDiagnostic> Diagnostics;
};

/**
 * Reads Text into Out (replacing it). False when nothing can be read as a table (invalid options, no header, no key
 * column); then Out.Tree is empty and Out.Diagnostics says why. True otherwise, however many rows had problems.
 */
FRT_CORE_API bool ReadCsv (FStringView Text, const SCsvReadOptions& Options, SCsvReadResult& Out);

/**
 * A cell that holds a number written with DecimalSeparator, in the spelling the tree's typed reads take: `1,5` with ','
 * is `1.5`, `-2` stays `-2`, `1,5e3` is `1.5e3`. False (OutText untouched) when the cell is no decimal number in that
 * convention: `[-+]?digits(<separator>digits)?([eE][-+]?digits)?`, or `[-+]?<separator>digits...`.
 */
[[nodiscard]] FRT_CORE_API bool ReadCsvNumber (FStringView Cell, char DecimalSeparator, FString& OutText);
}
