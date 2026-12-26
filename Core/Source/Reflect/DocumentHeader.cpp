#include "Reflect/DocumentHeader.h"

#include <limits>
#include <optional>


namespace frt::reflect
{
namespace
{
/**
 * One line of the text, without its line break (LF, or the CR of a CRLF). bLoneCr: it holds a CR that no LF follows.
 * yaml-cpp is not consistent about such a CR: a comment ends at it (Exp::Break), so what follows is read as the next key,
 * while a plain scalar or the column count runs on past it, and the parse fails or reads something else. The scanner
 * cannot say what the parser makes of such a line, so it trusts none.
 */
struct SLine
{
	FStringView Text;
	uint32 Next = 0u;   // where the line after it starts
	bool bLoneCr = false;
};


[[nodiscard]] SLine ReadLine (FStringView Bytes, uint32 Start) noexcept
{
	const uint32 length = Bytes.Len();
	uint32 end = Start;
	bool bLoneCr = false;
	while (end < length && Bytes[end] != '\n')
	{
		bLoneCr |= Bytes[end] == '\r' && (end + 1u == length || Bytes[end + 1u] != '\n');
		++end;
	}
	const uint32 next = end < length ? end + 1u : end;
	if (end < length && end > Start && Bytes[end - 1u] == '\r')
	{
		--end;
	}
	return { FStringView(Bytes.GetData() + Start, end - Start), next, bLoneCr };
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

// The first line from Start on that YAML reads, or the first with a lone CR (a comment line's included: the parser may
// read a key after it); an empty view at the end of the text.
[[nodiscard]] SLine NextContentLine (FStringView Bytes, uint32 Start) noexcept
{
	uint32 position = Start;
	while (position < Bytes.Len())
	{
		const SLine line = ReadLine(Bytes, position);
		if (line.bLoneCr || !IsBlankOrComment(line.Text))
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
		if (Line.StartsWith(name) && Line.Len() > name.Len()
			&& (Line[name.Len()] == ':' || Line[name.Len()] == ' ' || Line[name.Len()] == '\t'))
		{
			OutKey = name;
			return key.Kind;
		}
	}
	return ERoutingKey::None;
}

// Past a quoted scalar that starts at Line[Start] and closes on this line; nullopt when it does not close here (a quoted
// scalar may go on over the next lines, and what follows is then part of it).
[[nodiscard]] std::optional<uint32> SkipQuoted (FStringView Line, uint32 Start) noexcept
{
	const char quote = Line[Start];
	for (uint32 i = Start + 1u; i < Line.Len(); ++i)
	{
		if (quote == '"' && Line[i] == '\\')
		{
			++i;   // an escape: the next byte is never the closing quote
		}
		else if (Line[i] == quote)
		{
			if (quote == '\'' && i + 1u < Line.Len() && Line[i + 1u] == '\'')
			{
				++i;   // '' is a quote inside single quotes
				continue;
			}
			return i + 1u;
		}
	}
	return std::nullopt;
}

/**
 * Whether Line is a top-level `$`-key that is no routing key (`$note`, `$id`, later `$prefab`) and whose value the scanner
 * can step over: `$`, a name, ':', then nothing or a comment (a null, or a block below, which the caller's indentation
 * check refuses), or one space or more and a plain scalar, or a single- or double-quoted scalar that closes on this line,
 * then only spaces or a comment. A flow collection, a block scalar, an anchor, an alias, a tag or a tab is no value the
 * scanner reads, and a routing key could hide behind it.
 */
[[nodiscard]] bool IsSkippableKey (FStringView Line) noexcept
{
	if (!Line.StartsWith('$'))
	{
		return false;
	}
	uint32 position = 1u;
	const uint32 length = Line.Len();
	while (position < length && IsNameChar(Line[position]))
	{
		++position;
	}
	if (position == 1u || position == length || Line[position] != ':')
	{
		return false;
	}
	++position;
	if (position == length)
	{
		return true;
	}
	if (Line[position] != ' ')
	{
		return false;   // `$key:x` is one plain scalar, `$key:\tx` a tab the scanner does not read
	}
	while (position < length && Line[position] == ' ')
	{
		++position;
	}
	if (position == length || Line[position] == '#')
	{
		return true;
	}
	switch (Line[position])
	{
		case '"':
		case '\'':
		{
			const std::optional<uint32> end = SkipQuoted(Line, position);
			if (!end)
			{
				return false;
			}
			position = *end;
			while (position < length && Line[position] == ' ')
			{
				++position;
			}
			return position == length || (Line[position] == '#' && Line[position - 1u] == ' ');
		}
		case '[':
		case '{':
		case '|':
		case '>':
		case '&':
		case '*':
		case '!':
		case '%':
		case '@':
		case '`':
		case '\t': return false;
		default: return true;   // a plain scalar: it ends at the line end or at a comment, and nothing in it starts another key
	}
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
	if (line.bLoneCr || !type || !IsHeaderName(*type))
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
		if (line.bLoneCr || line.Text.StartsWith('"') || line.Text.StartsWith('\''))
		{
			header.bComplete = false;   // a lone CR, or a quoted key that may be a routing key the scanner does not read
			return header;
		}
		FStringView key;
		const ERoutingKey kind = FindRoutingKey(line.Text, key);
		const SLine next = NextContentLine(Bytes, line.Next);
		if (kind == ERoutingKey::None)
		{
			if (!line.Text.StartsWith('$'))
			{
				return header;   // a field, or bytes that are no key: the routing keys came before it
			}
			// Another `$`-key: a routing key may still follow it, so it is stepped over when its value is readable.
			if (!IsSkippableKey(line.Text) || IsIndented(next.Text))
			{
				header.bComplete = false;
				return header;
			}
			line = next;
			continue;
		}
		const std::optional<FStringView> value = ReadPlainValue(line.Text, key);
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
				// 0 stands for "no such key" in the header, and no version is 0: the full parse reports it.
				const std::optional<uint32> version = ReadVersion(*value);
				if (!version || *version == 0u)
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
			case ERoutingKey::None: break;
		}
		line = next;
	}
	return header;
}
}
