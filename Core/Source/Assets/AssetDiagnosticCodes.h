#pragma once

#include <optional>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"


/**
 * The asset system's diagnostic codes (design §13.4), as packed constants for SDiagnostic::Code. One place
 * spells each code, so a typo is a compile error instead of a code nobody groups by. Codes arrive with the
 * milestone that first reports them (Docs/Assets.md has the table, with each code's severity and source). The
 * registry's (M3):
 *	PATH001  two files or folders of one mount equal under the portable fold (error)
 *	PATH002  a name illegal on a supported platform, or not valid UTF-8 (error)
 *	PATH003  a mount-relative path longer than 180 UTF-8 bytes (warning)
 *	RULE001  a rule file error, with file and line (error)
 *	RULE002  an unclaimed file not listed in Scan.Quiet (warning)
 *	REF006   a reference resolved through an alias, a former path or a path whose case differs from the file's (info)
 *	REF007   a legacy path reference in data (info)
 * The meta lifecycle's, `validate`'s and the migration gate's (M4; MIG002's reporter: `.frtmat.yml` strays from M7,
 * Meta/Validation.cpp; `_mat<N>` from M9a):
 *	META001  an included file without a meta after the creation delay
 *	META002  an orphan meta: its source is gone
 *	META003  a duplicate GUID
 *	META004  a broken meta: a parse error, conflict markers, two Guid: lines
 *	META005  a meta that is not canonical (it would be rewritten)
 *	META006  a meta whose case differs from its source's
 *	META007  an excluded file that still has a meta
 *	META008  a meta missing and not restorable from a verified copy
 *	META009  an orphan meta that matches a new file by content, outside the move window (a relink suggestion)
 *	VCS001   CRLF in a hashed FRT text file
 *	VCS002   the VCS refused a write; its operation wrote nothing, unless the message says otherwise
 *	VCS003   an asset and its meta tracked differently ("generated locally: commit it")
 *	VCS004   a Git LFS pointer file where a source is expected
 *	MIG001   project content format behind the engine: Schemas/Migrations.yml misses a step (or ahead: a newer engine's)
 *	MIG002   a leftover legacy pattern
 * Reflection, data assets and tables (M5; reported by the Document and CSV importers' gathering, the registry's commit,
 * `validate` and the schema-lock check as the pieces that report each land; Docs/Assets.md says which):
 *	TYPE001  a missing or unknown `$type`, a registered type of a role other than DataAsset that no asset type names as
 *	         DocumentType, or a `$rowType` that is missing, unknown or not of role TableRow; the data is preserved (error)
 *	TYPE002  the schema lock does not match the code: a serialized name gone without a FormerName or upgrader, a kind
 *	         changed outside the built-in conversions without a version bump, a former name reused (error)
 *	TYPE003  unknown fields in a data file, preserved and written back (warning)
 *	TYPE004  `$type` is not the first key: not canonical, the next save moves it first (warning)
 *	TYPE005  a `$version` or `$rowVersion` above the registered type's: written by a newer build, gathered by the fields
 *	         that match and never rewritten (warning)
 *	DATA001  a `Required` field is empty: a reference unset, a string or an array empty (error)
 *	DATA002  a value outside its `Range` (error)
 *	DATA003  a `Unique` row field repeated within its table (error)
 *	DATA004  an enum value that names no enumerator (error)
 *	DATA005  a reference to a type its field's `AllowedTypes` does not list (error)
 *	DATA006  a CSV column that cannot hold its field (an array or keyed array: use a `.frt` table) (error)
 *	DATA007  a `meta::Validate` function failed (the validator's severity; error by default), or an input binding cannot be
 *	         read (error) or has an option its kind ignores (warning)
 *	DATA008  a CSV format problem: BOM, delimiter or decimal mismatch, quoting, Excel mangling (warning; error for a
 *	         ragged row)
 *	DATA009  a value its field cannot hold: text in a number or bool field, a number past the field's width, a malformed
 *	         reference map or a reference text of the wrong form, a struct, string map, keyed array or row that is not a
 *	         map, an array that is not a sequence, a custom value its type cannot read; the field keeps its default and
 *	         the text is preserved (error)
 *	ROW001   a row key's format, a case-only duplicate key, a RowId collision, a key whose id equals another row's pin
 *	         (error)
 *	REF002   a dangling row reference, with a "did `Rifle` become `Rifle556`?" candidate (warning; error at cook)
 *	REF003   a reference whose target's type is not the one its field expects (error)
 *	REF004   a hard reference cycle (error)
 *	REF009   a hard reference in a TableRow type, or a hard TRowRef in a Primary type, with its closure size (warning)
 *	NAME001  two primary assets with one `Alias:Name`; neither resolves by name (error)
 *	META010  the id ledger (`Schemas/Ids.lock.yml`, `Safety.IdLedger`) is behind the live row pins and aliases; `assets
 *	         fix` appends the missing entries (warning)
 * The runtime loader's, the cook's and the cross-asset validators' (M6 decision 31; reported as the pieces that report
 * each land, Docs/Assets.md says which):
 *	LOAD001  a load failed and its placeholder was published: a failed build or decode, a type gone after a reload, an
 *	         unknown id once the initial scan is complete, a typed handle of the wrong type (error, logged once)
 *	LOAD002  a synchronous load outside a loading phase (warning; error with SyncLoadPolicy=Fail)
 *	LOAD003  an asset not in the package: a cooked catalog does not hold the id, or a loose chunk failed to read (error)
 *	LOAD004  a decoder met a reference the catalog did not list (an import index outside the cooked import table) (error)
 *	LOAD005  a loose cook's (or the Base pak's) cooked registry does not match the executable: an unknown type name, a
 *	         TypeVersion, SchemaHash, DefaultsHash or LayoutHash mismatch, a bad section hash, CookId or Target (fatal)
 *	COOK001  a cooked asset references an uncooked or `Never` asset, with the instigator chain (error)
 *	COOK002  an SAssetId64 or path-hash collision in the cook (error)
 *	DATA010  a cross-asset validator (IDataValidator) failed, naming the validator (the validator's severity)
 * The build service's (M6; spelled here from M7, where the Material builder and the cook report it):
 *	BUILD001 a build step failed or crashed: the builder's reason or the scheduler's (a cycle, an input with no build
 *	         step); the cook reports every failed build step of a cooked asset with the step's failure text (error)
 * The DCC importers' (M9c decision 39; design §7.12, §13.4):
 *	IMP010   an importer unavailable on this machine: the external tool it needs is missing, too old, or could not start
 *	         (Model.Blender without Blender); the file stays registered ImporterUnavailable, is never built and never
 *	         dropped, and its sub-assets resolve to the Failed placeholder with the text (DescribeToolUnavailable) (warning
 *	         in Analyze; error for a cook-set member)
 *	IMP011   a layered texture without a usable flattened image: a .psd saved without "Maximize Compatibility" or whose
 *	         composite the reader cannot take, a .kra or .ora without its mergedimage.png (error; Analyze and Build)
 *	IMP012   a DCC source uses an input outside every mount (a .blend that links C:\Users\<name>\Desktop\wood.png); the
 *	         fix-its, as text: pack it into the .blend (File > External Data > Pack Resources), or move the file into a
 *	         mount (error; Build)
 * Primary assets and runtime queries (design §10):
 *	NAME003  a primary asset's former name that resolves to nothing: two assets claim it, or a live asset has it as its
 *	         name (warning); in `validate` also one that no reference in data uses (info)
 *	RULE003  a primary asset outside the Directories that PrimaryAssetTypes lists for its type (warning; `validate`)
 *	COOK004  a runtime query names something a package does not have: a field without meta::CookTag, rows of a type
 *	         without meta::CookRowTags, an editor scope such as $Folder; the query does not compile, in dev as in a
 *	         package (error, where it is compiled)
 * What the editor's work on references, names and builds reports (each where Docs/Assets.md says, as the check that finds it
 * lands):
 *	REF001   a declared reference that resolves to nothing, with where it last was and the first candidate (warning)
 *	REF005   a reference to a sub-asset whose label its asset no longer has, or to an image of a model that lives in its own
 *	         file (error)
 *	REF008   an FRT_ASSET in the source code that names no asset (warning; error at cook)
 *	REF010   an FRT_ASSET with a path alone, which a package without the path table cannot find (warning; error at cook)
 *	NAME002  a name that `Validation.Naming` does not allow (warning)
 *	BUILD002 two builds of one step with one key gave different bytes (error)
 */
namespace frt::assets
{
inline constexpr uint32 Path001 = DiagnosticCode("PATH001");
inline constexpr uint32 Path002 = DiagnosticCode("PATH002");
inline constexpr uint32 Path003 = DiagnosticCode("PATH003");
inline constexpr uint32 Rule001 = DiagnosticCode("RULE001");
inline constexpr uint32 Rule002 = DiagnosticCode("RULE002");
inline constexpr uint32 Ref006 = DiagnosticCode("REF006");
inline constexpr uint32 Ref007 = DiagnosticCode("REF007");
inline constexpr uint32 Meta001 = DiagnosticCode("META001");
inline constexpr uint32 Meta002 = DiagnosticCode("META002");
inline constexpr uint32 Meta003 = DiagnosticCode("META003");
inline constexpr uint32 Meta004 = DiagnosticCode("META004");
inline constexpr uint32 Meta005 = DiagnosticCode("META005");
inline constexpr uint32 Meta006 = DiagnosticCode("META006");
inline constexpr uint32 Meta007 = DiagnosticCode("META007");
inline constexpr uint32 Meta008 = DiagnosticCode("META008");
inline constexpr uint32 Meta009 = DiagnosticCode("META009");
inline constexpr uint32 Vcs001 = DiagnosticCode("VCS001");
inline constexpr uint32 Vcs002 = DiagnosticCode("VCS002");
inline constexpr uint32 Vcs003 = DiagnosticCode("VCS003");
inline constexpr uint32 Vcs004 = DiagnosticCode("VCS004");
inline constexpr uint32 Mig001 = DiagnosticCode("MIG001");
inline constexpr uint32 Mig002 = DiagnosticCode("MIG002");
inline constexpr uint32 Type001 = DiagnosticCode("TYPE001");
inline constexpr uint32 Type002 = DiagnosticCode("TYPE002");
inline constexpr uint32 Type003 = DiagnosticCode("TYPE003");
inline constexpr uint32 Type004 = DiagnosticCode("TYPE004");
inline constexpr uint32 Type005 = DiagnosticCode("TYPE005");
inline constexpr uint32 Data001 = DiagnosticCode("DATA001");
inline constexpr uint32 Data002 = DiagnosticCode("DATA002");
inline constexpr uint32 Data003 = DiagnosticCode("DATA003");
inline constexpr uint32 Data004 = DiagnosticCode("DATA004");
inline constexpr uint32 Data005 = DiagnosticCode("DATA005");
inline constexpr uint32 Data006 = DiagnosticCode("DATA006");
inline constexpr uint32 Data007 = DiagnosticCode("DATA007");
inline constexpr uint32 Data008 = DiagnosticCode("DATA008");
inline constexpr uint32 Data009 = DiagnosticCode("DATA009");
inline constexpr uint32 Row001 = DiagnosticCode("ROW001");
inline constexpr uint32 Ref002 = DiagnosticCode("REF002");
inline constexpr uint32 Ref003 = DiagnosticCode("REF003");
inline constexpr uint32 Ref004 = DiagnosticCode("REF004");
inline constexpr uint32 Ref009 = DiagnosticCode("REF009");
inline constexpr uint32 Name001 = DiagnosticCode("NAME001");
inline constexpr uint32 Meta010 = DiagnosticCode("META010");
inline constexpr uint32 Load001 = DiagnosticCode("LOAD001");
inline constexpr uint32 Load002 = DiagnosticCode("LOAD002");
inline constexpr uint32 Load003 = DiagnosticCode("LOAD003");
inline constexpr uint32 Load004 = DiagnosticCode("LOAD004");
inline constexpr uint32 Load005 = DiagnosticCode("LOAD005");
inline constexpr uint32 Cook001 = DiagnosticCode("COOK001");
inline constexpr uint32 Cook002 = DiagnosticCode("COOK002");
inline constexpr uint32 Data010 = DiagnosticCode("DATA010");
inline constexpr uint32 Build001 = DiagnosticCode("BUILD001");
inline constexpr uint32 Imp010 = DiagnosticCode("IMP010");
inline constexpr uint32 Imp011 = DiagnosticCode("IMP011");
inline constexpr uint32 Imp012 = DiagnosticCode("IMP012");
inline constexpr uint32 Name003 = DiagnosticCode("NAME003");
inline constexpr uint32 Rule003 = DiagnosticCode("RULE003");
inline constexpr uint32 Cook004 = DiagnosticCode("COOK004");
inline constexpr uint32 kRef001 = DiagnosticCode("REF001");
inline constexpr uint32 kRef005 = DiagnosticCode("REF005");
inline constexpr uint32 kRef008 = DiagnosticCode("REF008");
inline constexpr uint32 kRef010 = DiagnosticCode("REF010");
inline constexpr uint32 kName002 = DiagnosticCode("NAME002");
inline constexpr uint32 kBuild002 = DiagnosticCode("BUILD002");


/**
 * REF002's pin fix-it as text (design §4.3, decision 15): SDiagnostic carries no fix-it payload (Diagnostics.h, edit
 * [33]), and the candidate key comes from the rows a table lost in the same change, which only the registry's writer
 * keeps (in memory), so the registry's commit writes it at the end of the problem's message as " [pin: <table>#<row>
 * $<16 hex>]" and the reader (FindRowPinFix, Meta/IdLedger.h) parses it back. This pair is the format's one definition:
 * AppendRowPinText writes it, ParseRowPinText reads the last one in a message that ends with it (Table: everything
 * before the row's '#'; Pin nonzero). Nobody else spells it.
 */
struct SRowPinText
{
	FStringView Table;   // the table's mount path
	FStringView Row;     // the row key that takes the pin
	uint64 Pin = 0u;
};


FRT_CORE_API void AppendRowPinText (FString& Message, FStringView Table, FStringView Row, uint64 Pin);
[[nodiscard]] FRT_CORE_API std::optional<SRowPinText> ParseRowPinText (FStringView Message) noexcept;
}
