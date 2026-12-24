#pragma once

#include "CoreTypes.h"
#include "Containers/String.h"
#include "Reflect/DataTree.h"


/**
 * The legacy line formats as CDataTrees (design §5.5: the legacy readers feed the same tree the schema-free scan
 * and, later, the tree cache walk). A v1 `.frtmat.yml`, a `.frtinputmap` and a `.frtinputaction` are not YAML -
 * the input files repeat `action:` and `bind:` - so they are read line by line with text::TryParseKeyValue, the
 * reader the runtime's own readers use (CInputActionMap::LoadFromFile, LoadInputActionDefinition; for a v1
 * material, the legacy text serializer's Read, deleted in M7), and built with CDataTreeBuilder. Ports, not calls:
 * the runtime's readers fill TArray-based structs, which workers must not touch. Every node keeps its line and its
 * byte column. The input files' own readers are in LegacyInputReader.h, over the lines this one reads. Internal to the
 * importers.
 */
namespace frt::assets::importers
{
// One `key: value` line: views into the text, its 1-based line, and byte columns (0 when a part is empty).
struct SLegacyLine
{
	FStringView Key;
	FStringView Value;
	uint32 Line = 0u;
	uint32 KeyColumn = 0u;
	uint32 ValueColumn = 0u;
	reflect::EScalarStyle Style = reflect::EScalarStyle::Plain;
};

// TryParseKeyValue over the line LineNumber, with positions; false for what the runtime skips, and for an empty key.
[[nodiscard]] bool ReadLegacyLine (FStringView Line, uint32 LineNumber, SLegacyLine& Out);

// Value as an entry of the map Builder has open, under Key, at its own place in the file.
void AddLegacyEntry (reflect::CDataTreeBuilder& Builder, FStringView Key, const SLegacyLine& Value);

/**
 * A flat map of the text's `key: value` (or `key = value`) lines, as the legacy runtime read a v1 material and the
 * runtime reads an input action: a key that repeats keeps its last value (the runtime overwrites), at that line;
 * lines without a separator, comments and empty keys are skipped. Values are TryParseKeyValue's (trimmed, one pair
 * of quotes removed - the style says which), not comment-stripped: names and paths are taken as written.
 */
[[nodiscard]] reflect::CDataTree ReadKeyValueTree (FStringView Text);
}
