#include "Assets/Pipeline/Importers/LegacyTextReader.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "Assets/TextAssetIO.h"
#include "Containers/StringMap.h"


namespace frt::assets::importers
{
namespace
{
using reflect::CDataTreeBuilder;
using reflect::EScalarStyle;

uint32 ColumnOf (FStringView Line, FStringView Part) noexcept
{
	const char* begin = Line.GetData();
	const char* part = Part.GetData();
	if (Part.IsEmpty() || part < begin || part > begin + Line.Len())
	{
		return 0u;
	}
	return static_cast<uint32>(part - begin) + 1u;
}
}


bool ReadLegacyLine (FStringView Line, uint32 LineNumber, SLegacyLine& Out)
{
	FStringView key;
	FStringView value;
	if (!text::TryParseKeyValue(Line, &key, &value) || key.IsEmpty())
	{
		return false;
	}
	Out.Key = key;
	Out.Value = value;
	Out.Line = LineNumber;
	Out.KeyColumn = ColumnOf(Line, key);
	Out.ValueColumn = ColumnOf(Line, value);
	Out.Style = EScalarStyle::Plain;
	// TryParseKeyValue removed one pair of quotes when the byte before the value is one.
	if (Out.ValueColumn > 1u)
	{
		const char before = Line[Out.ValueColumn - 2u];
		Out.Style = before == '"' ? EScalarStyle::DoubleQuoted
			: before == '\'' ? EScalarStyle::SingleQuoted
			: EScalarStyle::Plain;
	}
	return true;
}

void AddLegacyEntry (CDataTreeBuilder& Builder, FStringView Key, const SLegacyLine& Value)
{
	Builder.Key(Key, Value.Line, Value.KeyColumn);
	Builder.Scalar(Value.Value, Value.Style, Value.Line, Value.ValueColumn != 0u ? Value.ValueColumn : Value.KeyColumn);
}

reflect::CDataTree ReadKeyValueTree (FStringView Text)
{
	// A repeated key keeps its last line, in that line's place: the earlier entry is marked dead (Line 0) rather
	// than erased, so a file of many keys stays linear.
	std::vector<SLegacyLine> entries;
	TStringMap<size_t> lastIndex;
	uint32 lineNumber = 0u;
	for (const FStringView line : Text.Lines())
	{
		SLegacyLine value;
		if (!ReadLegacyLine(line, ++lineNumber, value))
		{
			continue;
		}
		const auto [it, bInserted] = lastIndex.try_emplace(FString(value.Key), entries.size());
		if (!bInserted)
		{
			entries[it->second].Line = 0u;
			it->second = entries.size();
		}
		entries.push_back(value);
	}

	CDataTreeBuilder builder;
	const auto first =
		std::find_if(entries.begin(), entries.end(), [] (const SLegacyLine& Entry) { return Entry.Line != 0u; });
	builder.BeginMap(first == entries.end() ? 1u : first->Line, 1u);
	for (const SLegacyLine& entry : entries)
	{
		if (entry.Line != 0u)
		{
			AddLegacyEntry(builder, entry.Key, entry);
		}
	}
	builder.End();
	reflect::CDataTree tree;
	return builder.Finish(tree) ? std::move(tree) : reflect::CDataTree();
}
}
