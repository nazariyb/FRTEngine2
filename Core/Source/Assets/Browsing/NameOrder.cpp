#include "Assets/Browsing/NameOrder.h"

#include <algorithm>


namespace frt::assets
{
namespace
{
// Behind a letter, they put it after every name that goes on from that letter: "еж" before "єдність". No name has them.
constexpr char32_t kAfterLetter = 0x10FFFEu;
constexpr char32_t kAfterThatLetter = 0x10FFFFu;
// A number starts with how many digits it has, as one character that grows with the count.
constexpr char32_t kDigitCountBase = 0x100u;
constexpr uint32 kMaxDigitCount = 0x3FFu;

constexpr bool IsDigit (char Ch) noexcept
{
	return Ch >= '0' && Ch <= '9';
}


// A letter that is sorted right after another one, and by which character.
struct LetterPlace_D
{
	char32_t Letter;
	char32_t Before;
	char32_t Mark;
};


constexpr LetterPlace_D kLetterPlaces[] = {
	{ 0x0491u, 0x0433u, kAfterThatLetter },   // ґ after г
	{ 0x0451u, 0x0435u, kAfterLetter },       // ё after е
	{ 0x0454u, 0x0435u, kAfterThatLetter },   // є after ё
	{ 0x0456u, 0x0438u, kAfterLetter },       // і after и
	{ 0x0457u, 0x0438u, kAfterThatLetter },   // ї after і
};
}


FString MakeDisplayKey (FStringView Name)
{
	const FString folded = FString(Name).FoldCase();
	const FStringView text = folded;
	FString key;
	uint32 at = 0u;
	while (at < text.Len())
	{
		if (IsDigit(text[at]))
		{
			// A digit first, so that a number keeps the place that digits have among the other characters.
			while (at + 1u < text.Len() && text[at] == '0' && IsDigit(text[at + 1u]))
			{
				++at;
			}
			const uint32 begin = at;
			while (at < text.Len() && IsDigit(text[at]))
			{
				++at;
			}
			key += '0';
			key.AppendCodePoint(kDigitCountBase + std::min(at - begin, kMaxDigitCount));
			key.Append(text.Mid(begin, at - begin));
			continue;
		}
		const unicode::SDecodedCodePoint unit = unicode::DecodeUtf8(text.GetData() + at, text.Len() - at);
		at += unit.Length;
		const auto place = std::ranges::find(kLetterPlaces, unit.CodePoint, &LetterPlace_D::Letter);
		if (place == std::end(kLetterPlaces))
		{
			key.AppendCodePoint(unit.CodePoint);
			continue;
		}
		key.AppendCodePoint(place->Before);
		key.AppendCodePoint(place->Mark);
	}
	return key;
}
}
