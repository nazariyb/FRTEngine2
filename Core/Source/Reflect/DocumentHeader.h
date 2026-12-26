#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * The header of a `.frt` document, read from its bytes without a YAML parse (design §3.8, §5.5 step 1; M5 decision 3).
 *
 * The canonical emitter writes `$type` first and the other routing keys right after it (§3.7: `$type`, `$version`,
 * `$rowType`, `$rowVersion`, `$rowIdMode`, then `$note`), so the Document importer decides from the first lines alone which
 * asset type a file is, which reflected type and row type it holds, whether the `Types` filter excludes it and whether it
 * is TYPE001 - and a `Types`-excluded document is registered without being parsed at all. Hashing still reads the whole
 * file; the parse is what the header saves.
 *
 * The scanner is strict: it accepts only what it can read exactly as ParseYaml would, and says so (bTypeFirst false) for
 * anything else, so the caller falls back to a full parse instead of trusting a guess. Rules, in order:
 * - A CR that no LF follows (a lone CR) is trusted nowhere: yaml-cpp ends a comment at it, so a key may follow it on what
 *   the scanner sees as one line, but runs a plain scalar on past it. A lone CR on the `$type` line or before it gives
 *   bTypeFirst false; one on a later line of the header gives bComplete false.
 * - Leading lines that are empty, all spaces, or a comment (spaces, then `#`) are skipped.
 * - The first other line must be exactly `$type:`, one or more spaces, a **name**, then optional spaces, an optional
 *   comment (one or more spaces, then `#` and anything), and the line end (LF, CRLF or the end of the text). A name is a
 *   plain scalar of the reflected-name alphabet: `[A-Za-z_][A-Za-z0-9_.-]*`, and not `null` (YAML's null). A byte order
 *   mark, an indented root, quotes, a flow map, an anchor, a tag, a directive, `---`, a tab, an empty value, `$type` that is
 *   not the first key, or a value YAML would read as more than that line (the next content line indented: a multi-line
 *   plain scalar) all give bTypeFirst false.
 * - Then, while the next content line (comment and empty lines skipped) is a routing key - `$version`, `$rowType`,
 *   `$rowVersion` or `$rowIdMode` at the start of its line - it is read the same way: `$rowType` and `$rowIdMode` hold a
 *   name, `$version` and `$rowVersion` decimal digits that fit a uint32, other than 0. Another top-level `$`-key (`$note`,
 *   `$id`, a later `$prefab`) is stepped over while its value is null, a plain scalar or a quoted scalar that closes on its
 *   line, with no indented line below it, since a routing key may follow it; one with any other value (flow, block,
 *   anchor, multi-line) ends the scan with bComplete false. The first line that is no `$`-key (a field, the end of the
 *   text, or bytes that are not YAML at all) ends the header with bComplete true: the canonical emitter writes every
 *   `$`-key before the fields. A routing key written after a field is not seen - such a file is not canonical, and a
 *   caller about to report a fact as missing (TYPE001's missing `$rowType`) confirms it with the full parse first.
 * - A routing key that holds anything else (quoted, a flow or block value, a number with a sign, 0 or past uint32, a
 *   name outside the alphabet, a second occurrence, a multi-line value) ends the scan with bComplete false: Type is still
 *   the document's, but the caller takes the other facts from a full parse.
 *
 * Nothing after the header is looked at, so a file whose body is not YAML still has its type read (the full parse reports
 * the body). Never allocates: the views point into Bytes, which must outlive them. Safe on any thread.
 */
namespace frt::reflect
{
struct SDocumentHeader
{
	FStringView Type;          // `$type`'s name; empty unless bTypeFirst
	FStringView RowType;       // `$rowType`'s name; empty when the header has none
	FStringView RowIdMode;     // `$rowIdMode`'s name; empty when the header has none (the default, Derived)
	uint32 Version = 0u;       // `$version`, never 0 when read; 0 when the header has none (the type's version 1 applies)
	uint32 RowVersion = 0u;    // `$rowVersion`; 0 when the header has none
	bool bTypeFirst = false;   // the first key is a plain `$type: <name>`; false: the caller full-parses
	bool bComplete = false;    // with bTypeFirst: every routing key the header holds was read; false: a full parse decides them
};


[[nodiscard]] FRT_CORE_API SDocumentHeader ScanDocumentHeader (FStringView Bytes) noexcept;

// A reflected name as the header scanner reads one: `[A-Za-z_][A-Za-z0-9_.-]*`, and not `null`.
[[nodiscard]] FRT_CORE_API bool IsHeaderName (FStringView Text) noexcept;
}
