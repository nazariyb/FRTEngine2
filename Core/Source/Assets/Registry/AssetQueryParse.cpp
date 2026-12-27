#include "Assets/Registry/AssetQuery.h"

#include <algorithm>
#include <iterator>
#include <span>
#include <utility>
#include <vector>

#include "Diagnostics/Diagnostics.h"
#include "Unicode/Ascii.h"


namespace frt::assets
{
// ---------------- Parse ----------------


namespace
{
[[nodiscard]] bool IsSpace (char Ch) noexcept
{
	return Ch == ' ' || Ch == '\t' || Ch == '\r' || Ch == '\n' || Ch == '\f' || Ch == '\v';
}

[[nodiscard]] bool IsKeyStart (char Ch) noexcept
{
	return (Ch >= 'A' && Ch <= 'Z') || (Ch >= 'a' && Ch <= 'z') || Ch == '_' || Ch == '$';
}

[[nodiscard]] bool IsKeyChar (char Ch) noexcept
{
	return IsKeyStart(Ch) || (Ch >= '0' && Ch <= '9') || Ch == '.';
}


/**
 * Recursive descent straight over the bytes (no token list): a term's shape depends on what follows a key (an
 * operator, `in (`, or nothing, which makes it text), so the parser looks ahead in the text itself. Every error
 * records the byte offset of the term at fault; the first error stops the parse.
 *
 *	query   := orExpr
 *	orExpr  := andExpr ( "or" andExpr )*
 *	andExpr := term+
 *	term    := "(" orExpr ")" | "-" ( labelTerm | vcsTerm ) | quoted | "rows" | key op value | key "in" "(" list ")" | word
 */
class CQueryParser
{
public:
	// With OutTerms: where each term stands, a group before what it holds.
	explicit CQueryParser (FStringView InText, std::vector<QueryTermRange_D>* OutTerms = nullptr) noexcept
		: Text(InText)
		, Terms(OutTerms)
	{}

	bool Run (SAssetQuery& Out)
	{
		Top = &Out;
		SkipSpace();
		if (AtEnd())
		{
			return true;   // a blank query restricts nothing
		}
		if (!ParseOr(Out, 0u))
		{
			return false;
		}
		SkipSpace();
		if (!AtEnd())
		{
			// ParseOr stops only at the end, at ')' or at an error.
			return Fail(Position, "')' without a matching '('");
		}
		return true;
	}

	void FillError (SDiagnostic& Out) const
	{
		Out.Severity = ESeverity::Error;
		Out.Code = 0u;
		Out.Line = 1u;
		Out.Column = ErrorPosition + 1u;
		Out.Message = ErrorMessage;
	}

private:
	enum class EOperator : uint8
	{
		Match,
		Eq,
		Ne,
		Lt,
		Le,
		Gt,
		Ge
	};

	FStringView Text;
	uint32 Position = 0u;
	SAssetQuery* Top = nullptr;
	std::vector<QueryTermRange_D>* Terms = nullptr;
	uint32 Group = kNoQueryTerm;   // the group whose terms are being read
	bool bHasOrder = false;
	bool bHasLimit = false;
	uint32 ErrorPosition = 0u;
	FString ErrorMessage;

	[[nodiscard]] bool AtEnd () const noexcept { return Position >= Text.Len(); }

	[[nodiscard]] char Peek (uint32 Ahead = 0u) const noexcept
	{
		return Position + Ahead < Text.Len() ? Text[Position + Ahead] : '\0';
	}

	bool Fail (uint32 At, FStringView Message)
	{
		ErrorPosition = At < Text.Len() ? At : Text.Len();
		ErrorMessage = FString(Message);
		return false;
	}

	void SkipSpace () noexcept
	{
		while (!AtEnd() && IsSpace(Text[Position]))
		{
			++Position;
		}
	}

	// A term ends at a space, a parenthesis or the end; inside an `in` list also at ','.
	[[nodiscard]] bool IsDelimiterAt (uint32 At, bool bInList = false) const noexcept
	{
		if (At >= Text.Len())
		{
			return true;
		}
		const char ch = Text[At];
		return IsSpace(ch) || ch == '(' || ch == ')' || (bInList && ch == ',');
	}

	// The bytes at At equal the ASCII Word, ASCII case ignored. Compared as raw bytes, never through a sub-view: At + the
	// word's length may fall inside a multi-byte character of the query.
	[[nodiscard]] bool MatchesAsciiAt (uint32 At, FStringView Word) const noexcept
	{
		if (At > Text.Len() || Word.Len() > Text.Len() - At)
		{
			return false;
		}
		const char* const bytes = Text.GetData() + At;
		for (uint32 i = 0u; i < Word.Len(); ++i)
		{
			if (ascii::ToLower(bytes[i]) != ascii::ToLower(Word[i]))
			{
				return false;
			}
		}
		return true;
	}

	// Word (ASCII case ignored) at At, as a whole term.
	[[nodiscard]] bool IsWordAt (uint32 At, FStringView Word) const noexcept
	{
		return MatchesAsciiAt(At, Word) && IsDelimiterAt(At + Word.Len());
	}

	[[nodiscard]] uint32 Column (uint32 Offset) const noexcept { return Offset + 1u; }


	// What an AND list held: filters, and whole-query options (rows, order:, limit:), which go to the top query.
	struct STermCounts
	{
		uint32 Filters = 0u;
		uint32 Options = 0u;
	};


	// Every `or` branch needs a filter of its own: an empty branch or one of options only would match everything.
	// A query of options only ("order:Name", "rows") is fine.
	bool ParseOr (SAssetQuery& Into, uint32 Depth)
	{
		std::vector<SAssetQuery> branches(1u);
		const uint32 firstStart = Position;
		STermCounts first;
		if (!ParseAnd(branches.back(), Depth, 0u, first))
		{
			return false;
		}
		if (first.Filters == 0u && first.Options == 0u)
		{
			if (Depth == 0u && Peek() == ')')
			{
				return Fail(Position, "')' without a matching '('");
			}
			return Fail(Position, IsWordAt(Position, "or") ? "expected a term before 'or'" : "expected a term");
		}
		while (IsWordAt(Position, "or"))
		{
			if (first.Filters == 0u)
			{
				return Fail(
					firstStart, "expected a term before 'or' (rows, order: and limit: apply to the whole query)");
			}
			const uint32 orPosition = Position;
			Position += 2u;
			SkipSpace();
			branches.emplace_back();
			STermCounts counts;
			if (!ParseAnd(branches.back(), Depth, static_cast<uint32>(branches.size()) - 1u, counts))
			{
				return false;
			}
			if (counts.Filters == 0u)
			{
				return Fail(
					counts.Options != 0u ? orPosition : Position,
					counts.Options != 0u
						? "expected a term after 'or' (rows, order: and limit: apply to the whole query)"
						: "expected a term after 'or'");
			}
		}
		if (branches.size() == 1u)
		{
			Merge(Into, std::move(branches.front()));
		}
		else
		{
			Into.AnyOf(std::move(branches));
		}
		return true;
	}

	// Terms until the end, a ')' or an `or`. Alternative: how many `or` came before them on this level.
	bool ParseAnd (SAssetQuery& Into, uint32 Depth, uint32 Alternative, STermCounts& OutCounts)
	{
		for (;;)
		{
			SkipSpace();
			if (AtEnd() || Peek() == ')' || IsWordAt(Position, "or"))
			{
				return true;
			}
			bool bOption = false;
			const uint32 outer = Group;
			const uint32 begin = Position;
			uint32 term = kNoQueryTerm;
			if (Terms != nullptr)
			{
				term = static_cast<uint32>(Terms->size());
				Terms->push_back({ .Begin = begin, .Parent = outer, .Alternative = Alternative });
				Group = term;
			}
			if (!ParseTerm(Into, Depth, bOption))
			{
				return false;
			}
			if (Terms != nullptr)
			{
				(*Terms)[term].End = Position;
				(*Terms)[term].bOption = bOption;
				Group = outer;
			}
			++(bOption ? OutCounts.Options : OutCounts.Filters);
		}
	}

	static void Merge (SAssetQuery& Into, SAssetQuery&& From)
	{
		const auto append = [] (auto& Destination, auto& Source)
		{
			Destination.insert(
				Destination.end(), std::make_move_iterator(Source.begin()), std::make_move_iterator(Source.end()));
		};
		append(Into.Types, From.Types);
		append(Into.Folders, From.Folders);
		append(Into.Labels, From.Labels);
		append(Into.Guids, From.Guids);
		append(Into.Tables, From.Tables);
		append(Into.Predicates, From.Predicates);
		append(Into.AnyOfGroups, From.AnyOfGroups);
		append(Into.TextTerms, From.TextTerms);
		append(Into.Graph, From.Graph);
		append(Into.SystemPredicates, From.SystemPredicates);
	}

	bool ParseTerm (SAssetQuery& Into, uint32 Depth, bool& bOutOption)
	{
		const uint32 start = Position;
		const char ch = Peek();
		if (ch == '(')
		{
			if (Depth + 1u > MaxGroupDepth)
			{
				return Fail(start, FString::Format("parentheses nested deeper than {}", MaxGroupDepth));
			}
			++Position;
			SkipSpace();
			if (Peek() == ')')
			{
				return Fail(start, "empty parentheses");
			}
			if (AtEnd())
			{
				return Fail(start, "'(' without a matching ')'");
			}
			if (!ParseOr(Into, Depth + 1u))
			{
				return false;
			}
			SkipSpace();
			if (Peek() != ')')
			{
				return Fail(start, "'(' without a matching ')'");
			}
			++Position;
			return true;
		}
		if (ch == '"' || ch == '\'')
		{
			FString phrase;
			if (!ParseQuoted(phrase) || !ExpectDelimiter(false))
			{
				return false;
			}
			if (phrase.IsEmpty())
			{
				return Fail(start, "an empty quoted phrase");
			}
			Into.TextTerms.push_back({ std::move(phrase), Column(start) });
			return true;
		}
		if (ch == '-')
		{
			return ParseNegated(Into);
		}
		if (IsWordAt(start, "rows"))
		{
			if (Depth != 0u)
			{
				return Fail(start, "rows applies to the whole query: move it out of the parentheses");
			}
			Position += 4u;
			Top->Records = ERecordScope::Rows;
			bOutOption = true;
			return true;
		}

		// key op value, key in (...), or a text word.
		uint32 keyEnd = start;
		if (IsKeyStart(ch))
		{
			while (keyEnd < Text.Len() && IsKeyChar(Text[keyEnd]))
			{
				++keyEnd;
			}
			EOperator op = EOperator::Match;
			uint32 opLength = 0u;
			if (ReadOperator(keyEnd, op, opLength))
			{
				const FStringView key = Text.Mid(start, keyEnd - start);
				Position = keyEnd + opLength;
				return ParseKeyedTerm(Into, key, op, start, keyEnd, Depth, bOutOption);
			}
			if (IsDelimiterAt(keyEnd) && IsInListAhead(keyEnd))
			{
				return ParseIn(Into, Text.Mid(start, keyEnd - start), start);
			}
		}
		uint32 wordEnd = start;
		while (!IsDelimiterAt(wordEnd))
		{
			++wordEnd;
		}
		Into.TextTerms.push_back({ FString(Text.Mid(start, wordEnd - start)), Column(start) });
		Position = wordEnd;
		return true;
	}

	[[nodiscard]] bool ReadOperator (uint32 At, EOperator& OutOp, uint32& OutLength) const noexcept
	{
		const char first = At < Text.Len() ? Text[At] : '\0';
		const char second = At + 1u < Text.Len() ? Text[At + 1u] : '\0';
		switch (first)
		{
			case ':':
				OutOp = EOperator::Match;
				OutLength = 1u;
				return true;
			case '=':
				OutOp = EOperator::Eq;
				OutLength = 1u;
				return true;
			case '!':
				if (second == '=')
				{
					OutOp = EOperator::Ne;
					OutLength = 2u;
					return true;
				}
				return false;
			case '<':
				OutOp = second == '=' ? EOperator::Le : EOperator::Lt;
				OutLength = second == '=' ? 2u : 1u;
				return true;
			case '>':
				OutOp = second == '=' ? EOperator::Ge : EOperator::Gt;
				OutLength = second == '=' ? 2u : 1u;
				return true;
			default: return false;
		}
	}

	[[nodiscard]] static FStringLiteral GetOperatorText (EOperator Op) noexcept
	{
		switch (Op)
		{
			case EOperator::Match: return ":";
			case EOperator::Eq: return "=";
			case EOperator::Ne: return "!=";
			case EOperator::Lt: return "<";
			case EOperator::Le: return "<=";
			case EOperator::Gt: return ">";
			case EOperator::Ge: return ">=";
		}
		return "?";
	}

	[[nodiscard]] static ECompare ToCompare (EOperator Op) noexcept
	{
		switch (Op)
		{
			case EOperator::Match: return ECompare::Match;
			case EOperator::Eq: return ECompare::Eq;
			case EOperator::Ne: return ECompare::Ne;
			case EOperator::Lt: return ECompare::Lt;
			case EOperator::Le: return ECompare::Le;
			case EOperator::Gt: return ECompare::Gt;
			case EOperator::Ge: return ECompare::Ge;
		}
		return ECompare::Eq;
	}

	// After a key that ends at a delimiter: spaces, "in", optional spaces, "(".
	[[nodiscard]] bool IsInListAhead (uint32 KeyEnd) const noexcept
	{
		uint32 at = KeyEnd;
		if (at >= Text.Len() || !IsSpace(Text[at]))
		{
			return false;
		}
		while (at < Text.Len() && IsSpace(Text[at]))
		{
			++at;
		}
		if (!MatchesAsciiAt(at, "in"))
		{
			return false;
		}
		at += 2u;
		while (at < Text.Len() && IsSpace(Text[at]))
		{
			++at;
		}
		return at < Text.Len() && Text[at] == '(';
	}

	// At an opening quote ('"' or '\''): the text up to the matching quote, with \", \' and \\ unescaped (any other
	// backslash is kept as written).
	bool ParseQuoted (FString& Out)
	{
		const uint32 start = Position;
		const char quote = Text[Position++];
		Out.Clear();
		while (!AtEnd())
		{
			const char ch = Text[Position];
			if (ch == quote)
			{
				++Position;
				return true;
			}
			if (ch == '\\' && Position + 1u < Text.Len()
				&& (Text[Position + 1u] == '"' || Text[Position + 1u] == '\'' || Text[Position + 1u] == '\\'))
			{
				Out += Text[Position + 1u];
				Position += 2u;
				continue;
			}
			Out += ch;
			++Position;
		}
		return Fail(start, "the quote is not closed");
	}

	bool ExpectDelimiter (bool bInList)
	{
		if (!IsDelimiterAt(Position, bInList))
		{
			return Fail(
				Position,
				bInList
					? "expected ',', ')' or a space after the closing quote"
					: "expected a space after the closing quote");
		}
		return true;
	}

	// A value after an operator (or in a list): quoted, or bare up to a delimiter. Empty is an error at OpPosition.
	bool ParseValue (FString& Out, bool& bOutQuoted, bool bInList, uint32 ErrorAt, FStringView What)
	{
		bOutQuoted = false;
		if (Peek() == '"' || Peek() == '\'')
		{
			bOutQuoted = true;
			return ParseQuoted(Out) && ExpectDelimiter(bInList);
		}
		const uint32 start = Position;
		while (!IsDelimiterAt(Position, bInList))
		{
			++Position;
		}
		if (Position == start)
		{
			return Fail(ErrorAt, FString::Format("expected {}", What));
		}
		Out = FString(Text.Mid(start, Position - start));
		return true;
	}

	// A value that names something (a type, label, table, target, order key): as ParseValue, and a quoted empty text
	// ("" or '') is an error at its opening quote, since no name is empty.
	bool ParseName (FString& Out, bool& bOutQuoted, uint32 ErrorAt, FStringView What)
	{
		const uint32 start = Position;
		if (!ParseValue(Out, bOutQuoted, false, ErrorAt, What))
		{
			return false;
		}
		if (Out.IsEmpty())
		{
			return Fail(start, FString::Format("expected {}, not an empty quoted text", What));
		}
		return true;
	}

	bool ParseNegated (SAssetQuery& Into)
	{
		const uint32 start = Position;
		const uint32 keyStart = start + 1u;
		uint32 keyEnd = keyStart;
		while (keyEnd < Text.Len() && IsKeyChar(Text[keyEnd]))
		{
			++keyEnd;
		}
		EOperator op = EOperator::Match;
		uint32 opLength = 0u;
		const bool bLabel = keyEnd - keyStart == 5u && MatchesAsciiAt(keyStart, "label");
		const bool bVcs = keyEnd - keyStart == 3u && MatchesAsciiAt(keyStart, "vcs");
		if ((!bLabel && !bVcs) || !ReadOperator(keyEnd, op, opLength)
			|| (op != EOperator::Match && op != EOperator::Eq))
		{
			return Fail(
				start,
				"only label: and vcs: terms can be negated (-label:Name, -vcs:clean); quote a text that starts with '-'");
		}
		Position = keyEnd + opLength;
		if (bVcs)
		{
			return ParseVcs(Into, ECompare::Ne, start, keyEnd, "a state after '-vcs:'");
		}
		FString label;
		bool bQuoted = false;
		if (!ParseName(label, bQuoted, keyEnd, "a label after '-label:'"))
		{
			return false;
		}
		Into.Labels.push_back({ std::move(label), true, Column(start) });
		return true;
	}

	// Another spelling of a comparison with $Vcs; which states there are, the compile knows.
	bool ParseVcs (SAssetQuery& Into, ECompare Op, uint32 Start, uint32 OpPosition, FStringView What)
	{
		FString state;
		bool bQuoted = false;
		if (!ParseName(state, bQuoted, OpPosition, What))
		{
			return false;
		}
		SQueryPredicate predicate;
		predicate.Key = "$Vcs";
		predicate.Op = Op;
		predicate.Values.push_back(STagValue::FromLiteral(state.View(), bQuoted));
		predicate.Column = Column(Start);
		Into.Predicates.push_back(std::move(predicate));
		return true;
	}

	bool ParseIn (SAssetQuery& Into, FStringView Key, uint32 Start)
	{
		if (IsReservedKey(Key))
		{
			return Fail(Start, FString::Format("{}: does not take 'in'", Key));
		}
		// Past "<key> in": IsInListAhead checked the shape.
		Position = Start + Key.Len();
		SkipSpace();
		Position += 2u;   // "in"
		SkipSpace();
		const uint32 open = Position;
		++Position;   // "("
		SQueryPredicate predicate;
		predicate.Key = FString(Key);
		predicate.Op = ECompare::In;
		predicate.Column = Column(Start);
		for (;;)
		{
			SkipSpace();
			if (AtEnd())
			{
				return Fail(open, "'(' without a matching ')'");
			}
			if (Peek() == ')' && predicate.Values.empty())
			{
				return Fail(open, "an empty 'in' list");
			}
			FString value;
			bool bQuoted = false;
			if (!ParseValue(value, bQuoted, true, Position, "a value in the 'in' list"))
			{
				return false;
			}
			predicate.Values.push_back(STagValue::FromLiteral(value.View(), bQuoted));
			SkipSpace();
			if (Peek() == ',')
			{
				++Position;
				continue;
			}
			if (Peek() == ')')
			{
				++Position;
				break;
			}
			if (AtEnd())
			{
				return Fail(open, "'(' without a matching ')'");
			}
			return Fail(Position, "expected ',' or ')' in the 'in' list");
		}
		Into.Predicates.push_back(std::move(predicate));
		return true;
	}

	[[nodiscard]] static bool IsReservedKey (FStringView Key) noexcept
	{
		static constexpr FStringLiteral Reserved[] = {
			"type", "t", "dir", "label", "table", "ref", "dep", "is", "vcs", "order", "limit"
		};
		for (const FStringLiteral word : Reserved)
		{
			if (Key.Equals<ESearchCase::IgnoreCaseAscii>(word))
			{
				return true;
			}
		}
		return false;
	}

	bool RequireOperator (EOperator Op, bool bAllowEq, FStringView Key, uint32 OpPosition)
	{
		if (Op == EOperator::Match || (bAllowEq && Op == EOperator::Eq))
		{
			return true;
		}
		return Fail(
			OpPosition,
			bAllowEq
				? FString::Format("{} takes ':' or '=', not '{}'", Key, GetOperatorText(Op))
				: FString::Format("{} takes ':', not '{}'", Key, GetOperatorText(Op)));
	}

	bool ParseKeyedTerm (
		SAssetQuery& Into,
		FStringView Key,
		EOperator Op,
		uint32 Start,
		uint32 OpPosition,
		uint32 Depth,
		bool& bOutOption)
	{
		const auto is = [Key] (FStringView Word) { return Key.Equals<ESearchCase::IgnoreCaseAscii>(Word); };
		FString value;
		bool bQuoted = false;

		if (is("type") || is("t"))
		{
			if (!RequireOperator(Op, true, "type", OpPosition) || !ParseName(value, bQuoted, OpPosition, "a type name"))
			{
				return false;
			}
			Into.Types.push_back({ std::move(value), Op == EOperator::Match, Column(Start) });
			return true;
		}
		if (is("dir"))
		{
			if (!RequireOperator(Op, true, "dir", OpPosition)
				|| !ParseValue(value, bQuoted, false, OpPosition, "a folder's mount path"))
			{
				return false;
			}
			// "/Project/Data/" names the same folder as "/Project/Data".
			while (value.Len() > 2u && value.EndsWith('/'))
			{
				value.LeftChopInline(1u);
			}
			if (!IsWellFormedMountPath(value.View()))
			{
				return Fail(OpPosition + 1u, "dir: takes a folder's mount path, such as /Project/Data");
			}
			Into.Folders.push_back({ std::move(value), Op == EOperator::Match, Column(Start) });
			return true;
		}
		if (is("label"))
		{
			if (!RequireOperator(Op, true, "label", OpPosition) || !ParseName(value, bQuoted, OpPosition, "a label"))
			{
				return false;
			}
			Into.Labels.push_back({ std::move(value), false, Column(Start) });
			return true;
		}
		if (is("table"))
		{
			if (!RequireOperator(Op, true, "table", OpPosition) || !ParseName(value, bQuoted, OpPosition, "a table"))
			{
				return false;
			}
			Into.Tables.push_back({ SAssetId {}, std::move(value), Column(Start) });
			Top->Records = ERecordScope::Rows;
			return true;
		}
		if (is("ref") || is("dep"))
		{
			if (!RequireOperator(Op, false, is("ref") ? "ref" : "dep", OpPosition))
			{
				return false;
			}
			const bool bTransitive = Peek() == '~';
			if (bTransitive)
			{
				++Position;
			}
			if (!ParseName(value, bQuoted, OpPosition, "a target (a mount path or a name)"))
			{
				return false;
			}
			SQueryGraph graph;
			graph.Direction = is("ref") ? EQueryGraphDirection::References : EQueryGraphDirection::ReferencedBy;
			graph.TargetText = std::move(value);
			graph.bTransitive = bTransitive;
			graph.Column = Column(Start);
			Into.Graph.push_back(std::move(graph));
			return true;
		}
		if (is("is"))
		{
			if (!RequireOperator(Op, false, "is", OpPosition)
				|| !ParseValue(value, bQuoted, false, OpPosition, "a predicate after 'is:'"))
			{
				return false;
			}
			const std::optional<ESystemPredicate> predicate = FindSystemPredicate(value.View());
			if (!predicate)
			{
				FString names;
				for (uint32 i = 0u; i < SystemPredicateCount; ++i)
				{
					names += i == 0u ? "" : ", ";
					names += GetSystemPredicateName(static_cast<ESystemPredicate>(i));
				}
				return Fail(OpPosition + 1u, FString::Format("unknown predicate is:{} (known: {})", value, names));
			}
			Into.SystemPredicates.push_back({ *predicate, Column(Start) });
			return true;
		}
		if (is("vcs"))
		{
			return RequireOperator(Op, true, "vcs", OpPosition)
				&& ParseVcs(Into, ECompare::Eq, Start, OpPosition, "a state after 'vcs:'");
		}
		if (is("order"))
		{
			if (Depth != 0u)
			{
				return Fail(Start, "order: applies to the whole query: move it out of the parentheses");
			}
			if (bHasOrder)
			{
				return Fail(Start, "order: is given twice");
			}
			if (!RequireOperator(Op, false, "order", OpPosition)
				|| !ParseName(value, bQuoted, OpPosition, "a key to order by"))
			{
				return false;
			}
			bool bAscending = true;
			const uint32 afterKey = Position;
			SkipSpace();
			if (IsWordAt(Position, "desc"))
			{
				bAscending = false;
				Position += 4u;
			}
			else if (IsWordAt(Position, "asc"))
			{
				Position += 3u;
			}
			else
			{
				Position = afterKey;
			}
			Top->Order = SQueryOrder { std::move(value), bAscending, Column(Start) };
			bHasOrder = true;
			bOutOption = true;
			return true;
		}
		if (is("limit"))
		{
			if (Depth != 0u)
			{
				return Fail(Start, "limit: applies to the whole query: move it out of the parentheses");
			}
			if (bHasLimit)
			{
				return Fail(Start, "limit: is given twice");
			}
			if (!RequireOperator(Op, false, "limit", OpPosition)
				|| !ParseValue(value, bQuoted, false, OpPosition, "a number after 'limit:'"))
			{
				return false;
			}
			const bool bDigits =
				std::all_of(value.View().begin(), value.View().end(), [] (char Ch) { return Ch >= '0' && Ch <= '9'; });
			const std::optional<uint32> count = bDigits ? value.View().ToUInt32() : std::nullopt;
			if (bQuoted || !count || *count == 0u)
			{
				return Fail(OpPosition + 1u, "limit: takes a whole number from 1 to 4294967295");
			}
			Top->LimitCount = *count;
			bHasLimit = true;
			bOutOption = true;
			return true;
		}

		// A tag comparison.
		if (!ParseValue(value, bQuoted, false, OpPosition, FString::Format("a value after '{}'", GetOperatorText(Op))))
		{
			return false;
		}
		SQueryPredicate predicate;
		predicate.Key = FString(Key);
		predicate.Op = ToCompare(Op);
		predicate.Values.push_back(STagValue::FromLiteral(value.View(), bQuoted));
		predicate.Column = Column(Start);
		Into.Predicates.push_back(std::move(predicate));
		return true;
	}
};
}


std::optional<SAssetQuery> SAssetQuery::Parse (FStringView Text, SDiagnostic* OutError)
{
	SAssetQuery query;
	CQueryParser parser(Text);
	if (!parser.Run(query))
	{
		if (OutError != nullptr)
		{
			parser.FillError(*OutError);
		}
		return std::nullopt;
	}
	return query;
}

std::optional<SAssetQuery> SAssetQuery::Parse (
	FStringView Text,
	SDiagnostic* OutError,
	std::vector<QueryTermRange_D>& OutTerms)
{
	OutTerms.clear();
	SAssetQuery query;
	CQueryParser parser(Text, &OutTerms);
	if (!parser.Run(query))
	{
		OutTerms.clear();
		if (OutError != nullptr)
		{
			parser.FillError(*OutError);
		}
		return std::nullopt;
	}
	return query;
}


// ---------------- Cutting terms out ----------------


namespace
{
struct ByteRange_D
{
	uint32 Begin = 0u;
	uint32 End = 0u;
};


/**
 * Takes terms out of a text that parsed, with the `or` that has nothing left on one of its sides. What stays is copied as it
 * is written, but for the blanks at a cut, and for a word that would be read as a part of the term it now stands behind: that
 * one gets quotes, or the `asc` before it that its order: leaves out.
 */
class QueryCutter_T
{
public:
	QueryCutter_T (FStringView InText, std::span<const QueryTermRange_D> InTerms, std::span<const uint32> InCut)
		: Text(InText)
		, Terms(InTerms)
		, bCut(InTerms.size(), false)
	{
		for (const uint32 index : InCut)
		{
			frt_assert(index < Terms.size());
			if (index < Terms.size())
			{
				bCut[index] = true;
			}
		}
	}

	[[nodiscard]] FString Run ()
	{
		// By level: the last entry is the text's own.
		std::vector<std::vector<uint32>> members(Terms.size() + 1u);
		for (uint32 i = 0u; i < Terms.size(); ++i)
		{
			members[Terms[i].Parent < Terms.size() ? Terms[i].Parent : Terms.size()].push_back(i);
		}
		// A group stands before what it holds, so from the end on the inner ones are decided first.
		for (size_t i = Terms.size(); i-- > 0u;)
		{
			bCut[i] = bCut[i]
				|| (!members[i].empty()
					&& std::all_of(
						members[i].begin(), members[i].end(), [this] (uint32 Member) { return bCut[Member]; }));
		}
		CutLevel(members, static_cast<uint32>(Terms.size()));
		std::sort(
			Cuts.begin(), Cuts.end(), [] (const ByteRange_D& A, const ByteRange_D& B) { return A.Begin < B.Begin; });

		uint32 from = 0u;
		for (const ByteRange_D& cut : Cuts)
		{
			Append(from, cut.Begin, from != 0u, true);
			from = cut.End;
		}
		Append(from, Text.Len(), !Cuts.empty(), false);
		return std::move(Out);
	}

private:
	void CutLevel (const std::vector<std::vector<uint32>>& Members, uint32 Level)
	{
		const std::vector<uint32>& members = Members[Level];
		bool bAnyBefore = false;   // an alternative that keeps a filter
		for (size_t first = 0u; first < members.size();)
		{
			const uint32 alternative = Terms[members[first]].Alternative;
			size_t end = first;
			bool bKept = false;
			for (; end < members.size() && Terms[members[end]].Alternative == alternative; ++end)
			{
				const uint32 index = members[end];
				if (bCut[index])
				{
					Cuts.push_back({ Terms[index].Begin, Terms[index].End });
					continue;
				}
				bKept = bKept || !Terms[index].bOption;
				if (!Members[index].empty())
				{
					CutLevel(Members, index);
				}
			}
			if (first != 0u && !(bAnyBefore && bKept))
			{
				const uint32 word = SkipSpaces(Terms[members[first - 1u]].End);
				Cuts.push_back({ word, word + 2u });   // "or"
			}
			bAnyBefore = bAnyBefore || bKept;
			first = end;
		}
	}

	[[nodiscard]] uint32 SkipSpaces (uint32 At) const noexcept
	{
		while (At < Text.Len() && IsSpace(Text[At]))
		{
			++At;
		}
		return At;
	}

	[[nodiscard]] uint32 SkipSpacesBack (uint32 At) const noexcept
	{
		while (At > 0u && IsSpace(Text[At - 1u]))
		{
			--At;
		}
		return At;
	}

	// The bytes of the text from Begin to End, without the blanks at a side where something was cut.
	void Append (uint32 Begin, uint32 End, bool bCutBefore, bool bCutBehind)
	{
		if (bCutBefore)
		{
			Begin = SkipSpaces(Begin);
		}
		if (bCutBehind)
		{
			End = SkipSpacesBack(End);
		}
		if (Begin >= End)
		{
			return;
		}
		if (Out.IsEmpty())
		{
			Out += Text.Mid(Begin, End - Begin);
			LastEnd = End;
			return;
		}
		if (Text[LastEnd - 1u] != '(' && Text[Begin] != ')')
		{
			QuoteListWordBefore(Begin);
			const uint32 word = GetMisreadWord(Begin);
			Out += NeedsDirection(Begin) ? " asc " : " ";
			if (word != 0u)
			{
				Out += '"';
				Out += Text.Mid(Begin, word);
				Out += '"';
				Begin += word;
			}
		}
		Out += Text.Mid(Begin, End - Begin);
		LastEnd = End;
	}

	// How many bytes at the end of In belong to one bare word.
	[[nodiscard]] static uint32 GetLastWordOf (FStringView In) noexcept
	{
		uint32 begin = In.Len();
		while (begin > 0u && IsKeyChar(In[begin - 1u]))
		{
			--begin;
		}
		return In.Len() - begin;
	}

	// The same of Out, before Behind.
	[[nodiscard]] uint32 GetLastWord (uint32 Behind) const noexcept { return GetLastWordOf(Out.View().Left(Behind)); }

	// The word before Behind in Out is a key if `in (` follows it. Yes for the `desc` of an order: too, which does no harm.
	[[nodiscard]] bool EndsWithKey (uint32 Behind) const noexcept
	{
		const uint32 length = GetLastWord(Behind);
		const uint32 begin = Behind - length;
		return length != 0u && IsKeyStart(Out[begin])
			&& (begin == 0u || IsSpace(Out[begin - 1u]) || Out[begin - 1u] == '(' || Out[begin - 1u] == ')');
	}

	// `Width in x (1)` without x is no list: the `in` that was copied last gets quotes.
	void QuoteListWordBefore (uint32 Next)
	{
		const uint32 word = GetLastWord(Out.Len());
		uint32 before = Out.Len() - word;
		if (Text[Next] != '(' || !Out.View().Right(word).Equals<ESearchCase::IgnoreCaseAscii>("in") || before == 0u
			|| !IsSpace(Out[before - 1u]))
		{
			return;
		}
		while (before > 0u && IsSpace(Out[before - 1u]))
		{
			--before;
		}
		if (EndsWithKey(before))
		{
			const FString in(Out.View().Right(word));
			Out.LeftChopInline(word);
			Out += FString::Format("\"{}\"", in);
		}
	}

	[[nodiscard]] FStringView GetWordAt (uint32 At) const noexcept
	{
		uint32 end = At;
		while (end < Text.Len() && !IsSpace(Text[end]) && Text[end] != '(' && Text[end] != ')')
		{
			++end;
		}
		return Text.Mid(At, end - At);
	}

	[[nodiscard]] static bool IsDirection (FStringView Word) noexcept
	{
		return Word.Equals<ESearchCase::IgnoreCaseAscii>("asc") || Word.Equals<ESearchCase::IgnoreCaseAscii>("desc");
	}

	// The order: that was copied last; null when that was something else.
	[[nodiscard]] const QueryTermRange_D* FindOrderBefore () const
	{
		const auto last = std::find_if(Terms.begin(), Terms.end(), [this] (const QueryTermRange_D& Term)
		{
			return Term.bOption && Term.End == LastEnd && ascii::ToLower(Text[Term.Begin]) == 'o';
		});
		return last != Terms.end() ? &*last : nullptr;
	}

	// Whether Word at Next is the key of a list: `Desc in (1)`.
	[[nodiscard]] bool IsListKey (uint32 Next, FStringView Word) const
	{
		return std::any_of(
			Terms.begin(), Terms.end(),
			[Next, Word] (const QueryTermRange_D& Term) { return Term.Begin == Next && Term.End > Next + Word.Len(); });
	}

	// The length of the word at Next if what was copied last would take it: `order:Name x desc` and `Width "x" in (1)` without x.
	[[nodiscard]] uint32 GetMisreadWord (uint32 Next) const
	{
		const FStringView word = GetWordAt(Next);
		if (IsDirection(word))
		{
			return FindOrderBefore() != nullptr && !IsListKey(Next, word) ? word.Len() : 0u;
		}
		const uint32 behind = SkipSpaces(Next + word.Len());
		return word.Equals<ESearchCase::IgnoreCaseAscii>("in") && behind < Text.Len() && Text[behind] == '('
				&& EndsWithKey(Out.Len())
			? word.Len()
			: 0u;
	}

	// `order:Name x Desc in (1)` without x: a key takes no quotes, so the order that was copied last says its direction.
	[[nodiscard]] bool NeedsDirection (uint32 Next) const
	{
		const FStringView word = GetWordAt(Next);
		if (!IsDirection(word) || !IsListKey(Next, word))
		{
			return false;
		}
		const QueryTermRange_D* const order = FindOrderBefore();
		if (order == nullptr)
		{
			return false;
		}
		// A direction stands behind a blank, and a key that has one inside ends with a quote.
		const FStringView text = Text.Mid(order->Begin, order->End - order->Begin);
		const uint32 last = GetLastWordOf(text);
		return last == text.Len() || !IsSpace(text[text.Len() - last - 1u]) || !IsDirection(text.Right(last));
	}

	FStringView Text;
	std::span<const QueryTermRange_D> Terms;
	std::vector<bool> bCut;
	std::vector<ByteRange_D> Cuts;
	FString Out;
	uint32 LastEnd = 0u;   // where in the text the last piece that was copied ends
};
}


FString CutQueryTerms (FStringView Text, std::span<const QueryTermRange_D> Terms, std::span<const uint32> Cut)
{
	return QueryCutter_T(Text, Terms, Cut).Run();
}
}
