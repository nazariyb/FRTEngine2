#pragma once

#include <span>

#include "Core.h"
#include "Containers/String.h"


namespace frt
{
struct SDiagnostic;
}


/**
 * The JSON Schema of every `.frt` document (design §6.8, §3.8, M5 brief G5): one draft-07 document, `frt.schema.json`,
 * written from the reflected types, so an IDE checks and completes `.frt` files against the code (FRT.bat setup
 * associates `*.frt` with YAML and with this schema). The engine's copy covers Core's types and is committed as
 * `Schemas/frt.schema.json`; a project's covers Core's and the game module's types and is generated into
 * `<project>/Local/Schemas/frt.schema.json` (`FRT.bat assets schemas`, and the owner editor after a module load that
 * changed a SchemaHash). `.meta` files and `Assets.yml` are not covered: their reflected readers validate them.
 *
 * What it says:
 * - The root is an object that requires `$type`, whose `enum` lists every document type name with its FormerTypeNames,
 *   sorted, and declares `$version`, `$note` and `$rowIdMode`; its `allOf` holds one `if`/`then` branch per name (a
 *   former name gets a branch of its own) whose `then` is the `$ref` of that type's `$defs` entry. A document type is a
 *   bound struct of role DataAsset, one that an asset type names as its DocumentType (SAssetTypeInfo), or frt.DataTable
 *   (recognised by the TypeId core_types::DataTableName resolves to).
 *   An `allOf` with no branch is left out (draft-07 wants one schema at least).
 * - frt.DataTable's entry requires `$rowType` (an `enum` of every TableRow type's name and former names), declares
 *   `$rowVersion`, `Defaults` and `Rows` (row keys through `propertyNames.pattern`, §3.6), and discriminates again on
 *   `$rowType`: `Defaults` and every value under `Rows` validate against the row type, and a row may be null (a row
 *   with nothing to override).
 * - `$defs` hold every struct a document reaches (document, row, base and nested types, flattened: a type's base chain's
 *   fields come first in its own entry), every enum and custom value type they use, a `<Struct>@row` twin of every
 *   struct a table row holds as a meta::Instanceable field (below), plus `$assetRef` and `$rowRef`, sorted by name; no
 *   type name starts with '$' or holds '@', so none collides with a type's entry. A struct's properties are its
 *   serialized fields in descriptor order, then its fields' former names (each with the field's schema, a
 *   `deprecationMessage` and a description naming the new name); a TableRow type also declares `$id`
 *   (`^\$[0-9a-f]{16}$`) and `$note`. Every object says `additionalProperties: true`, because unknown keys are legal
 *   (§6.6), and no map restricts its keys except `Rows`, so `$`-keys may appear at any depth (`$id` on a nested map,
 *   later `$prefab`, `$instance`, `$entity`): a keyed array's or string map's object, whose other keys are entries,
 *   exempts them through `patternProperties` (a `$` key in §4.3's native id form is an entry keyed by id, and stays one).
 * - Kinds: booleans, integers (with the range of the 8- and 16-bit and the unsigned kinds), numbers, strings; an enum
 *   by its names, then its entries' former names (FRT_ENUM_FORMER_NAMES, M6 decision 8), as `$type` lists
 *   FormerTypeNames; a flag enum as an array of those names; a nested struct by `$ref`; an array as an array, or with
 *   meta::Keyed as an object keyed by the key field; a string map as an object; std::optional as its value or null; an
 *   asset or row reference by `$ref` to `$assetRef`/`$rowRef` (each also null); the custom value types by their text
 *   form (frt.Color, frt.Vector2f, frt.Vector3f, frt.Transform, frt.Guid; any other custom type accepts anything).
 * - Editor data (read from the bound descriptor's SFieldMeta): meta::Range
 *   becomes `minimum` and `maximum` (on the leaf value below a container), meta::Tooltip a `description` (a `$ref` with
 *   one is wrapped as `allOf: [{ $ref }]`, since draft-07 ignores a `$ref`'s siblings), meta::Required a
 *   `minLength`/`minItems` of 1 on a string or plain array, meta::Deprecated a `deprecationMessage`. A build without
 *   editor data (FRT_WITH_EDITOR_DATA 0, Release) refuses to write the schema, so the committed file and `assets schemas
 *   --check` never depend on which build ran.
 * - Null is accepted where the text form allows a tombstone or an empty value (§6.5): every field of a TableRow type
 *   (`Burst: ~` under `Rows` and `Defaults`), every sub-field of a meta::Instanceable struct field of a row, at any depth
 *   of Instanceable fields (its `@row` twin; the row overrides it per sub-field), keyed-array and string-map entries,
 *   std::optional values, references.
 *
 * Deterministic bytes: names sorted by bytes, descriptor order for properties, two-space indentation, every non-empty
 * object and array over several lines, LF, a final newline, no BOM. Main thread (it reads the type registry).
 */
namespace frt::reflect
{
class CTypeRegistry;


struct SJsonSchemaOptions
{
	// The modules whose types the schema covers, by registering module name ("Core", the game module's): the engine's
	// file is { "Core" }, a project's { "Core", <its module> }. Empty: every bound type.
	std::span<const FStringView> Modules;
	FStringView Title = "FRT documents";
};


/**
 * The schema of Registry's bound types of Options.Modules into Out (replacing it). False with Out empty when it cannot
 * be written (a build without editor data, a name that is not UTF-8, a field type the registry does not know), with
 * OutError's Message set.
 */
[[nodiscard]] FRT_CORE_API bool WriteJsonSchema (
	const CTypeRegistry& Registry,
	const SJsonSchemaOptions& Options,
	FString& Out,
	SDiagnostic* OutError = nullptr);
}
