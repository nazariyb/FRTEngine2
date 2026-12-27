// Where the terms of a query stand in its text (QueryTermRange_D, a side list of SAssetQuery::Parse) and what is left when some
// are cut out (CutQueryTerms): what a query bar draws as chips and takes away. A range holds all of its term, quotes,
// parentheses and an order's direction included, and not a byte more; without a term the text still parses and says what the
// other terms said, whatever groups, `or`, quotes and options stand around it. The last test cuts random terms out of random
// queries and compares what the parser then finds with the terms that should be left.
#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <random>
#include <vector>

#include "Assets/Registry/AssetQuery.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"

using namespace frt;
using namespace frt::assets;


namespace
{
[[nodiscard]] std::vector<QueryTermRange_D> TermsOf (FStringView Text)
{
	std::vector<QueryTermRange_D> terms;
	SDiagnostic error;
	EXPECT_TRUE(SAssetQuery::Parse(Text, &error, terms).has_value())
		<< FString(Text).CStr() << " -> " << error.Column << ": " << error.Message.CStr();
	return terms;
}

[[nodiscard]] FString TextOf (FStringView Text, const QueryTermRange_D& Term)
{
	return FString(Text.Mid(Term.Begin, Term.End - Term.Begin));
}

// "0:type:Texture | 1:(a or b) > 0:a > 1:b": each term behind its alternative, `>` for each group it is in, `*` for an option.
[[nodiscard]] FString Describe (FStringView Text)
{
	const std::vector<QueryTermRange_D> terms = TermsOf(Text);
	FString all;
	for (const QueryTermRange_D& term : terms)
	{
		all += all.IsEmpty() ? "" : " | ";
		for (uint32 parent = term.Parent; parent != kNoQueryTerm; parent = terms[parent].Parent)
		{
			all += '>';
		}
		all += FString::Format("{}{}:{}", term.bOption ? "*" : "", term.Alternative, TextOf(Text, term));
	}
	return all;
}

[[nodiscard]] FString Cut (FStringView Text, uint32 Index)
{
	const std::vector<QueryTermRange_D> terms = TermsOf(Text);
	EXPECT_LT(Index, terms.size()) << FString(Text).CStr();
	return Index < terms.size() ? CutQueryTerm(Text, terms, Index) : FString();
}

[[nodiscard]] FString Lower (FStringView Text)
{
	const std::optional<SAssetQuery> query = SAssetQuery::Parse(Text);
	EXPECT_TRUE(query.has_value()) << FString(Text).CStr();
	return query.has_value() ? query->Describe() : FString("<error>");
}
}


TEST(QueryTermsTest, ARangeHoldsAllOfItsTermAndNoMore)
{
	EXPECT_EQ(Describe(""), "");
	EXPECT_EQ(Describe("  rifle  "), "0:rifle");
	EXPECT_EQ(
		Describe("type:Texture  \"assault rifle\" -label:'Boss Fight' ref:~X"),
		"0:type:Texture | 0:\"assault rifle\" | 0:-label:'Boss Fight' | 0:ref:~X");
	EXPECT_EQ(Describe("Width in ( 1, \"a b\" ) Height>=2"), "0:Width in ( 1, \"a b\" ) | 0:Height>=2");
	// An order's direction is the order's, and a word behind something else is a text.
	EXPECT_EQ(Describe("order:Name  desc x"), "*0:order:Name  desc | 0:x");
	EXPECT_EQ(Describe("order:Name x desc"), "*0:order:Name | 0:x | 0:desc");
	EXPECT_EQ(Describe("rows limit:5"), "*0:rows | *0:limit:5");
	// Bytes, not characters.
	EXPECT_EQ(Describe("камінь vcs:modified 漢字"), "0:камінь | 0:vcs:modified | 0:漢字");
	EXPECT_EQ(TermsOf("камінь x")[1].Begin, 13u);
	// What a group holds comes behind it, with alternatives of its own.
	EXPECT_EQ(Describe("a or (b (c or d)) or e"), "0:a | 1:(b (c or d)) | >0:b | >0:(c or d) | >>0:c | >>1:d | 2:e");
	EXPECT_EQ(Describe("a(b)c"), "0:a | 0:(b) | >0:b | 0:c");

	// Nothing half done when the text does not parse.
	std::vector<QueryTermRange_D> terms(3u);
	EXPECT_FALSE(SAssetQuery::Parse("a (b or", nullptr, terms).has_value());
	EXPECT_TRUE(terms.empty());
}

TEST(QueryTermsTest, CuttingATermLeavesTheOthersAsTheyAreWritten)
{
	const struct
	{
		FStringView Text;
		uint32 Term;
		FStringView Left;
	} cases[] = {
		{ "a", 0u, "" },
		{ "  a  ", 0u, "" },
		{ "x Width>=5  y", 1u, "x y" },
		{ "x  y   z", 0u, "y   z" },   // blanks elsewhere stay
		{ "\"assault rifle\" type:Texture", 0u, "type:Texture" },
		{ "a -label:\"Boss (or) Fight\" b", 1u, "a b" },
		{ "x Rarity in (Rare, \"Very (rare)\") y", 1u, "x y" },
		{ "a(b)c", 1u, "a c" },
		{ "rifle order:Name desc limit:5", 1u, "rifle limit:5" },
		{ "rifle order:Name desc limit:5", 0u, "order:Name desc limit:5" },
		// The `or` goes with an alternative that has nothing left.
		{ "a or b or c", 0u, "b or c" },
		{ "a or b or c", 1u, "a or c" },
		{ "a or b or c", 2u, "a or b" },
		{ "a b or c", 0u, "b or c" },
		{ "a or b order:Name or c", 1u, "a order:Name or c" },
		{ "order:Name a or b", 1u, "order:Name b" },
		// And a group that has.
		{ "x (a or b) y", 2u, "x (b) y" },
		{ "x (a or b) y", 3u, "x (a) y" },
		{ "x (a or b) y", 1u, "x y" },
		{ "x (a) y", 2u, "x y" },
		{ "x ((a)) or y", 3u, "x or y" },
		{ "((a)) or y", 2u, "y" },
		{ "( a  or  \"b)\" )", 1u, "(\"b)\" )" },
		{ "(a)(b)(c)", 2u, "(a) (c)" },
		{ "камінь (漢字 or \"пісок\") ґ", 2u, "камінь (\"пісок\") ґ" },
		// A word that would become a part of the term before it stays the text it was.
		{ "order:Name x desc", 1u, "order:Name \"desc\"" },
		{ "order:Name (x) ASC", 1u, "order:Name \"ASC\"" },
		{ "order:Name desc x asc", 1u, "order:Name desc \"asc\"" },
		// A key that is called so keeps its list: the order says its own direction instead.
		{ "order:$Name x Desc in (\"a\", \"b\")", 1u, "order:$Name asc Desc in (\"a\", \"b\")" },
		{ "order:Name x asc in(1)", 1u, "order:Name asc asc in(1)" },
		{ "order:\"a b\" x desc  in (1)", 1u, "order:\"a b\" asc desc  in (1)" },
		{ "order:desc x Desc in (1)", 1u, "order:desc asc Desc in (1)" },
		{ "order:Name desc x Desc in (1)", 1u, "order:Name desc Desc in (1)" },
		{ "order:Name  ASC x Asc in (1)", 1u, "order:Name  ASC Asc in (1)" },
		{ "Width \"x\" in (1)", 1u, "Width \"in\" (1)" },
		{ "Width (x) in (1)", 1u, "Width \"in\" (1)" },
		{ "Width In x (1)", 2u, "Width \"In\" (1)" },
		{ "Width in x y", 2u, "Width in y" },
	};
	for (const auto& one : cases)
	{
		const FString left = Cut(one.Text, one.Term);
		EXPECT_EQ(left, one.Left) << FString(one.Text).CStr() << ", term " << one.Term;
		(void)Lower(left);   // it parses
	}
}

TEST(QueryTermsTest, SeveralTermsAreCutAtOnce)
{
	// A chip that stands for a whole alternative takes all of its terms.
	const FStringView text = "a type:Texture or b or c d";
	const std::vector<QueryTermRange_D> terms = TermsOf(text);
	const uint32 first[] = { 0u, 1u };
	EXPECT_EQ(CutQueryTerms(text, terms, first), "b or c d");
	const uint32 last[] = { 4u, 3u };   // in any order
	EXPECT_EQ(CutQueryTerms(text, terms, last), "a type:Texture or b");
	const uint32 all[] = { 0u, 1u, 2u, 3u, 4u };
	EXPECT_EQ(CutQueryTerms(text, terms, all), "");
	EXPECT_EQ(CutQueryTerms(text, terms, {}), text);
	const FStringView list = "Width x in y (1)";
	const uint32 between[] = { 1u, 3u };
	EXPECT_EQ(CutQueryTerms(list, TermsOf(list), between), "Width \"in\" (1)");
	const FStringView group = "x (a b or c) y";
	const uint32 members[] = { 2u, 3u, 4u };
	EXPECT_EQ(CutQueryTerms(group, TermsOf(group), members), "x y");
}


namespace
{
// A term as a parse of the shortened text must find it again.
struct Expected_D
{
	FString Text;   // a group's is "("
	uint32 Parent = kNoQueryTerm;
	uint32 Alternative = 0u;   // of a filter, among those that are left
	bool bOption = false;

	[[nodiscard]] bool operator== (const Expected_D&) const = default;
};


[[nodiscard]] FString Unquote (FString Text)
{
	for (const FStringView word : { FStringView("in"), FStringView("asc"), FStringView("desc") })
	{
		if (Text == FString::Format("\"{}\"", word))
		{
			return FString(word);
		}
	}
	return Text;
}

// The terms without those that bCut marks, their parents and alternatives counted anew.
[[nodiscard]] std::vector<Expected_D> Expect (
	FStringView Text,
	std::span<const QueryTermRange_D> Terms,
	std::vector<bool> bCut)
{
	const uint32 count = static_cast<uint32>(Terms.size());
	for (uint32 i = 0u; i < count; ++i)
	{
		bCut[i] = bCut[i] || (Terms[i].Parent != kNoQueryTerm && bCut[Terms[i].Parent]);
	}
	for (uint32 i = count; i-- > 0u;)
	{
		if (Text[Terms[i].Begin] == '(')
		{
			bool bAny = false;
			for (uint32 k = i + 1u; k < count; ++k)
			{
				bAny = bAny || (Terms[k].Parent == i && !bCut[k]);
			}
			bCut[i] = !bAny;
		}
	}
	std::vector<uint32> index(count, kNoQueryTerm);
	std::vector<Expected_D> left;
	for (uint32 i = 0u; i < count; ++i)
	{
		if (bCut[i])
		{
			continue;
		}
		index[i] = static_cast<uint32>(left.size());
		Expected_D& one = left.emplace_back();
		one.Text = Text[Terms[i].Begin] == '(' ? FString("(") : Unquote(TextOf(Text, Terms[i]));
		if (one.Text.StartsWith("order:") && one.Text.EndsWith(" asc"))
		{
			one.Text.LeftChopInline(4u);   // said or not, it is the same order
		}
		one.Parent = Terms[i].Parent != kNoQueryTerm ? index[Terms[i].Parent] : kNoQueryTerm;
		one.bOption = Terms[i].bOption;
		if (one.bOption)
		{
			continue;   // the whole query's, wherever it stands
		}
		std::vector<uint32> before;
		for (uint32 k = 0u; k < i; ++k)
		{
			if (!bCut[k] && !Terms[k].bOption && Terms[k].Parent == Terms[i].Parent
				&& Terms[k].Alternative < Terms[i].Alternative)
			{
				before.push_back(Terms[k].Alternative);
			}
		}
		one.Alternative = static_cast<uint32>(std::unique(before.begin(), before.end()) - before.begin());
	}
	return left;
}
}


TEST(QueryTermsTest, RandomCutsLeaveExactlyTheOtherTerms)
{
	static constexpr const char* kWords[] = {
		"a", "Width", "in", "asc", "desc", "\"or\"", "\"a (b\"", "'x y'", "type:Texture", "-label:\"B )\"",
		"Width in (1, 2)",
		"Name in(\"a b\" , c)", "Width>=5", "ref:~\"/Project/A b\"", "vcs:modified", "-vcs:clean", "камінь",
		"order:Name",
		"order:\"a b\" desc", "limit:3", "rows", "x:y", "$Vcs in (clean modified)", "Desc in (1, 2)", "asc in(3)",
	};
	std::mt19937 random(20261227u);
	uint32 cuts = 0u;
	uint32 quoted = 0u;
	uint32 directed = 0u;
	for (uint32 iteration = 0u; iteration < 40000u; ++iteration)
	{
		FString text;
		uint32 open = 0u;
		const uint32 count = 1u + random() % 9u;
		for (uint32 i = 0u; i < count; ++i)
		{
			const uint32 kind = random() % 8u;
			if (kind == 0u)
			{
				text += '(';
				++open;
			}
			text += kWords[random() % std::size(kWords)];
			if (kind == 1u && open != 0u)
			{
				text += ')';
				--open;
			}
			text += random() % 4u == 0u ? "  " : " ";
			if (kind == 2u && i + 1u < count)
			{
				text += "or ";
			}
		}
		for (; open != 0u; --open)
		{
			text += ')';
		}
		std::vector<QueryTermRange_D> terms;
		if (!SAssetQuery::Parse(text, nullptr, terms).has_value())
		{
			continue;   // an option in a group or given twice
		}
		std::vector<bool> bCut(terms.size(), false);
		std::vector<uint32> indices;
		for (uint32 i = 0u; i < 1u + random() % 2u; ++i)
		{
			indices.push_back(random() % static_cast<uint32>(terms.size()));
			bCut[indices.back()] = true;
		}
		const FString left = CutQueryTerms(text, terms, indices);
		std::vector<QueryTermRange_D> after;
		SDiagnostic error;
		ASSERT_TRUE(SAssetQuery::Parse(left, &error, after).has_value())
			<< text.CStr() << "\n-> " << left.CStr() << "\n"
			<< error.Column << ": " << error.Message.CStr();
		const std::vector<Expected_D> expected = Expect(text, terms, bCut);
		const std::vector<Expected_D> found = Expect(left, after, std::vector<bool>(after.size(), false));
		ASSERT_EQ(found.size(), expected.size()) << text.CStr() << "\n-> " << left.CStr();
		for (size_t i = 0u; i < expected.size(); ++i)
		{
			ASSERT_TRUE(found[i] == expected[i]) << text.CStr() << "\n-> " << left.CStr() << "\nterm " << i << ": "
				<< found[i].Text.CStr() << " for " << expected[i].Text.CStr();
		}
		++cuts;
		quoted += left.Contains("\"in\"") || left.Contains("\"desc\"") || left.Contains("\"asc\"") ? 1u : 0u;
		directed += left.Contains(" asc Desc in") || left.Contains(" asc asc in(") ? 1u : 0u;
	}
	EXPECT_GT(cuts, 10000u);
	EXPECT_GT(quoted, 20u) << "the words that need quotes hardly came up";
	EXPECT_GT(directed, 5u) << "the keys that are called like a direction hardly came up";
}
