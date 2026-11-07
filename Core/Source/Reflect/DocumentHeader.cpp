#include "Reflect/DocumentHeader.h"

#include <limits>
#include <optional>


namespace frt::reflect
{
namespace
{
// One line of the text, without its line break (LF, or the CR of a CRLF).
struct SLine
{
	FStringView Text;
	uint32 Next = 0u;   // where the line after it starts
};

[[nodiscard]] SLine ReadLine (FStringView Bytes, uint32 Start) noexcept
{
	const uint32 length = Bytes.Len();
	uint32 end = Start;
	while (end < length && Bytes[end] != '\n')
	{
		++end;
	}
	const uint32 next = end < length ? end + 1u : end;
	if (end < length && end > Start && Bytes[end - 1u] == '\r')
	{
		--end;
	}
	return { FStringView(Bytes.GetData() + Start, end - Start), next };
}

// Spaces only, or spaces and then a comment: nothing YAML reads.
[[nodiscard]] bool IsBlankOrComment (FStringView Line) noexcept
{
	for (const char ch : Line)
	{
		if (ch == '#')
		{
			return true;
		}
		if (ch != ' ')
		{
			return false;
		}
	}
	return true;
}

// The first line from Start on that YAML reads; an empty view at the end of the text.
[[nodiscard]] SLine NextContentLine (FStringView Bytes, uint32 Start) noexcept
{
	uint32 position = Start;
	while (position < Bytes.Len())
	{
		const SLine line = ReadLine(Bytes, position);
		if (!IsBlankOrComment(line.Text))
		{
			return line;
		}
		position = line.Next;
	}
	return { FStringView(), Bytes.Len() };
}

[[nodiscard]] bool IsNameStart (char Ch) noexcept
{
	return (Ch >= 'A' && Ch <= 'Z') || (Ch >= 'a' && Ch <= 'z') || Ch == '_';
}

[[nodiscard]] bool IsNameChar (char Ch) noexcept
{
	return IsNameStart(Ch) || (Ch >= '0' && Ch <= '9') || Ch == '.' || Ch == '-';
}

// The value of `Key: value` when Line is that key at the start of the line with a one-line plain value and nothing but
// spaces or a comment after it; nullopt otherwise (including an empty value, which YAML reads as null or as the start of
// a block below).
[[nodiscard]] std::optional<FStringView> ReadPlainValue (FStringView Line, FStringView Key) noexcept
{
	if (!Line.StartsWith(Key) || Line.Len() <= Key.Len() || Line[Key.Len()] != ':')
	{
		return std::nullopt;
	}
	uint32 position = Key.Len() + 1u;
	const uint32 length = Line.Len();
	if (position == length || Line[position] != ' ')
	{
		return std::nullopt;   // `$type:` alone, or `$type:x` (one plain scalar, no key at all)
	}
	while (position < length && Line[position] == ' ')
	{
		++position;
	}
	const uint32 valueStart = position;
	while (position < length && Line[position] != ' ')
	{
		++position;
	}
	if (position == valueStart)
	{
		return std::nullopt;
	}
	const FStringView value(Line.GetData() + valueStart, position - valueStart);
	while (position < length && Line[position] == ' ')
	{
		++position;
	}
	if (position < length && Line[position] != '#')
	{
		return std::nullopt;   // `$type: A B` is the plain scalar "A B", or something after the value that is no comment
	}
	return value;
}

// Decimal digits that fit a uint32, as AsInt64 would read them.
[[nodiscard]] std::optional<uint32> ReadVersion (FStringView Text) noexcept
{
	if (Text.IsEmpty())
	{
		return std::nullopt;
	}
	uint64 value = 0u;
	for (const char ch : Text)
	{
		if (ch < '0' || ch > '9')
		{
			return std::nullopt;
		}
		value = value * 10u + static_cast<uint64>(ch - '0');
		if (value > std::numeric_limits<uint32>::max())
		{
			return std::nullopt;
		}
	}
	return static_cast<uint32>(value);
}

// A line that YAML would read as part of the value above it, or as the value of a key whose own line held none.
[[nodiscard]] bool IsIndented (FStringView Line) noexcept
{
	return !Line.IsEmpty() && (Line[0] == ' ' || Line[0] == '\t');
}

enum class ERoutingKey : uint8
{
	None,
	Version,
	RowType,
	RowVersion,
	RowIdMode,
};

constexpr FStringLiteral VersionKey = "$version";
constexpr FStringLiteral RowTypeKey = "$rowType";
constexpr FStringLiteral RowVersionKey = "$rowVersion";
constexpr FStringLiteral RowIdModeKey = "$rowIdMode";

// Which routing key starts Line, by its name followed by ':' or by a space (`$version : 2` is that key too, in a spelling
// the scanner does not read).
[[nodiscard]] ERoutingKey FindRoutingKey (FStringView Line, FStringView& OutKey) noexcept
{
	static constexpr struct
	{
		FStringLiteral Key;
		ERoutingKey Kind;
	} Keys[] = {
		{ VersionKey, ERoutingKey::Version },
		{ RowTypeKey, ERoutingKey::RowType },
		{ RowVersionKey, ERoutingKey::RowVersion },
		{ RowIdModeKey, ERoutingKey::RowIdMode },
	};
	for (const auto& key : Keys)
	{
		const FStringView name(key.Key);
		if (Line.StartsWith(name) && Line.Len() > name.Len() && (Line[name.Len()] == ':' || Line[name.Len()] == ' ' || Line[name.Len()] == '\t'))
		{
			OutKey = name;
			return key.Kind;
		}
	}
	return ERoutingKey::None;
}
}


bool IsHeaderName (FStringView Text) noexcept
{
	if (Text.IsEmpty() || !IsNameStart(Text[0]) || Text == "null")
	{
		return false;
	}
	for (const char ch : Text)
	{
		if (!IsNameChar(ch))
		{
			return false;
		}
	}
	return true;
}

SDocumentHeader ScanDocumentHeader (FStringView Bytes) noexcept
{
	SDocumentHeader header;
	SLine line = NextContentLine(Bytes, 0u);
	const std::optional<FStringView> type = ReadPlainValue(line.Text, "$type");
	if (!type || !IsHeaderName(*type))
	{
		return header;
	}
	line = NextContentLine(Bytes, line.Next);
	if (IsIndented(line.Text))
	{
		return header;   // the value goes on below: YAML reads more than this line
	}
	header.Type = *type;
	header.bTypeFirst = true;
	header.bComplete = true;

	bool bSeen[5] = {};
	while (!line.Text.IsEmpty())
	{
		if (line.Text.StartsWith('"') || line.Text.StartsWith('\''))
		{
			header.bComplete = false;   // a quoted key may be a routing key the scanner does not read
			return header;
		}
		FStringView key;
		const ERoutingKey kind = FindRoutingKey(line.Text, key);
		if (kind == ERoutingKey::None)
		{
			return header;
		}
		const std::optional<FStringView> value = ReadPlainValue(line.Text, key);
		const SLine next = NextContentLine(Bytes, line.Next);
		bool& bKindSeen = bSeen[static_cast<uint32>(kind)];
		if (!value || bKindSeen || IsIndented(next.Text))
		{
			header.bComplete = false;
			return header;
		}
		bKindSeen = true;
		switch (kind)
		{
		case ERoutingKey::Version:
		case ERoutingKey::RowVersion:
		{
			const std::optional<uint32> version = ReadVersion(*value);
			if (!version)
			{
				header.bComplete = false;
				return header;
			}
			(kind == ERoutingKey::Version ? header.Version : header.RowVersion) = *version;
			break;
		}
		case ERoutingKey::RowType:
		case ERoutingKey::RowIdMode:
			if (!IsHeaderName(*value))
			{
				header.bComplete = false;
				return header;
			}
			(kind == ERoutingKey::RowType ? header.RowType : header.RowIdMode) = *value;
			break;
		case ERoutingKey::None:
			break;
		}
		line = next;
	}
	return header;
}
}
