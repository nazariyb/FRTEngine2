#include "Assets/AssetDiagnosticCodes.h"

#include <charconv>


namespace frt::assets
{
namespace
{
constexpr FStringLiteral PinHead = " [pin: ";

[[nodiscard]] bool IsHex (FStringView Text) noexcept
{
	for (uint32 i = 0u; i < Text.Len(); ++i)
	{
		const char c = Text.GetData()[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
		{
			return false;
		}
	}
	return true;
}

// The last occurrence of Needle in Text, or NotFound.
[[nodiscard]] uint32 FindLast (FStringView Text, FStringView Needle) noexcept
{
	uint32 last = FStringView::NotFound;
	for (uint32 at = Text.Find(Needle); at != FStringView::NotFound; at = Text.Find(Needle, at + 1u))
	{
		last = at;
	}
	return last;
}
}


void AppendRowPinText (FString& Message, FStringView Table, FStringView Row, uint64 Pin)
{
	Message.AppendFormat("{}{}#{} ${:016x}]", PinHead, Table, Row, Pin);
}

std::optional<SRowPinText> ParseRowPinText (FStringView Message) noexcept
{
	const FStringView head = PinHead;
	const uint32 begin = FindLast(Message, head);
	if (begin == FStringView::NotFound || !Message.EndsWith(']'))
	{
		return std::nullopt;
	}
	const FStringView inner = Message.Mid(begin + head.Len(), Message.Len() - begin - head.Len() - 1u);
	const uint32 space = FindLast(inner, " $");
	if (space == FStringView::NotFound)
	{
		return std::nullopt;
	}
	const FStringView rowText = inner.Left(space);
	const FStringView hex = inner.RightChop(space + 2u);
	const uint32 hash = FindLast(rowText, "#");
	SRowPinText text;
	if (hash == FStringView::NotFound || hash == 0u || hash + 1u == rowText.Len() || hex.Len() != 16u || !IsHex(hex)
		|| std::from_chars(hex.GetData(), hex.GetData() + hex.Len(), text.Pin, 16).ec != std::errc() || text.Pin == 0u)
	{
		return std::nullopt;
	}
	text.Table = rowText.Left(hash);
	text.Row = rowText.RightChop(hash + 1u);
	return text;
}
}
