// ScanDocumentHeader (design §3.8, §5.5 step 1; M5 decision 3): a `.frt` document is routed by its header alone, read
// from the bytes without a YAML parse. What must hold: a canonical header gives every routing fact; whatever the scanner
// cannot read exactly as ParseYaml would is refused (bTypeFirst false) or left to the full parse (bComplete false), never
// guessed; nothing after the header matters, so a body that is not YAML still has its type read; and the scanner never
// calls the parser (the parse counter stays where it was).
#include <gtest/gtest.h>

#include "DataTableFixture.h"

#include "Containers/String.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentHeader.h"

using namespace frt;
using namespace frt::reflect;


namespace
{
void ExpectNotTypeFirst (FStringView Bytes)
{
	const SDocumentHeader header = ScanDocumentHeader(Bytes);
	EXPECT_FALSE(header.bTypeFirst) << "[" << FString(Bytes).CStr() << "]";
	EXPECT_TRUE(header.Type.IsEmpty()) << "[" << FString(Bytes).CStr() << "]";
}

// The full parse agrees with the header about every fact the header gives.
void ExpectSameAsTheParse (FStringView Bytes)
{
	const SDocumentHeader header = ScanDocumentHeader(Bytes);
	ASSERT_TRUE(header.bTypeFirst) << FString(Bytes).CStr();
	CDataTree tree;
	ASSERT_TRUE(ParseYaml(Bytes, tree)) << FString(Bytes).CStr();
	EXPECT_EQ(tree.GetRoot().GetKey(0u), "$type");
	EXPECT_EQ(tree.Find("$type").AsText().value_or(FStringView()), header.Type);
	EXPECT_EQ(tree.Find("$rowType").AsText().value_or(FStringView()), header.RowType);
	EXPECT_EQ(tree.Find("$rowIdMode").AsText().value_or(FStringView()), header.RowIdMode);
	EXPECT_EQ(tree.Find("$version").AsInt64().value_or(0), static_cast<int64>(header.Version));
	EXPECT_EQ(tree.Find("$rowVersion").AsInt64().value_or(0), static_cast<int64>(header.RowVersion));
}
}


// ---- Canonical headers ----

TEST (DocumentHeaderTest, ACanonicalTableHeaderGivesEveryRoutingFact)
{
	const FStringView bytes =
		"$type: frt.DataTable\n$rowType: Game.AmmoRow\n$rowVersion: 2\n$rowIdMode: Random\n$note: \"Ammo, all of it\"\nRows: {}\n";
	const SDocumentHeader header = ScanDocumentHeader(bytes);
	EXPECT_TRUE(header.bTypeFirst);
	EXPECT_TRUE(header.bComplete);
	EXPECT_EQ(header.Type, "frt.DataTable");
	EXPECT_EQ(header.RowType, "Game.AmmoRow");
	EXPECT_EQ(header.RowVersion, 2u);
	EXPECT_EQ(header.RowIdMode, "Random");
	EXPECT_EQ(header.Version, 0u);
	// The views point into the bytes: nothing was copied.
	EXPECT_GE(header.Type.GetData(), bytes.GetData());
	EXPECT_LT(header.Type.GetData(), bytes.GetData() + bytes.Len());
	ExpectSameAsTheParse(bytes);
}

TEST (DocumentHeaderTest, ADataAssetHeaderHasItsTypeAndVersionAndNoRowFacts)
{
	const FStringView bytes = "$type: Game.WeaponData\n$version: 3\nDamage: 24\n";
	const SDocumentHeader header = ScanDocumentHeader(bytes);
	EXPECT_TRUE(header.bTypeFirst);
	EXPECT_TRUE(header.bComplete);
	EXPECT_EQ(header.Type, "Game.WeaponData");
	EXPECT_EQ(header.Version, 3u);
	EXPECT_TRUE(header.RowType.IsEmpty());
	EXPECT_EQ(header.RowVersion, 0u);
	ExpectSameAsTheParse(bytes);
	ExpectSameAsTheParse("$type: Game.WeaponData\n");
	ExpectSameAsTheParse("$type: Game.WeaponData");   // no line break at all
}

TEST (DocumentHeaderTest, TheGeneratedDataTableIsReadLikeAnyCanonicalTable)
{
	const FString table = test::MakeDataTable(50u);
	const SDocumentHeader header = ScanDocumentHeader(table.View());
	EXPECT_TRUE(header.bTypeFirst);
	EXPECT_TRUE(header.bComplete);
	EXPECT_EQ(header.Type, "frt.DataTable");
	EXPECT_EQ(header.RowType, "Game.AmmoRow");
	EXPECT_EQ(header.RowVersion, 2u);
	ExpectSameAsTheParse(table.View());
}

TEST (DocumentHeaderTest, CommentsBlankLinesTrailingCommentsAndCrlfAreSkipped)
{
	const FStringView bytes =
		"# Content/Data/Ammo.frt\r\n\r\n   \r\n  # indented comment\r\n"
		"$type: frt.DataTable   # the document type\r\n"
		"# between\r\n"
		"$rowType:   Game.AmmoRow\r\n"
		"\r\n"
		"$rowVersion: 7 # comment\r\n"
		"Rows: {}\r\n";
	const SDocumentHeader header = ScanDocumentHeader(bytes);
	EXPECT_TRUE(header.bTypeFirst);
	EXPECT_TRUE(header.bComplete);
	EXPECT_EQ(header.Type, "frt.DataTable");
	EXPECT_EQ(header.RowType, "Game.AmmoRow");
	EXPECT_EQ(header.RowVersion, 7u);
	ExpectSameAsTheParse(bytes);
}

TEST (DocumentHeaderTest, RoutingKeysAreReadInAnyOrderWhileTheyLeadTheFile)
{
	const FStringView bytes = "$type: frt.DataTable\n$rowVersion: 4\n$rowType: Game.Row\n$version: 2\nRows: {}\n";
	const SDocumentHeader header = ScanDocumentHeader(bytes);
	EXPECT_TRUE(header.bComplete);
	EXPECT_EQ(header.Version, 2u);
	EXPECT_EQ(header.RowVersion, 4u);
	EXPECT_EQ(header.RowType, "Game.Row");
	ExpectSameAsTheParse(bytes);
}

TEST (DocumentHeaderTest, OtherDollarKeysAreSteppedOverSinceARoutingKeyMayFollowThem)
{
	// $note, $id or a later $prefab may stand between $type and a routing key; a header that stopped there would claim a
	// complete set of facts without the $rowType or $version the file has.
	static constexpr FStringLiteral Read[] = {
		"$type: frt.DataTable\n$note: x\n$rowType: Game.Row\nRows: {}\n",
		"$type: frt.DataTable\n$note: Ammo, all of it # c\n$rowType: Game.Row\n",
		"$type: frt.DataTable\n$note: \"See: the \\\"rifle\\\" row\"\n$rowVersion: 3\n",
		"$type: frt.DataTable\n$note: 'it''s here'  # c\n$rowType: Game.Row\n",
		"$type: Game.Data\n$prefab: X\n$version: 2\n",
		"$type: Game.Data\n$id:\n$version: 2\n",
		"$type: Game.Data\n$versionNote: 2\n$version: 3\n",   // a key that only starts like a routing key is another key
		"$type: Game.Data\n$note: \"\"\n# c\n\n$version: 5\n$note2: y\nDamage: 1\n",
	};
	for (const FStringLiteral bytes : Read)
	{
		EXPECT_TRUE(ScanDocumentHeader(bytes).bComplete) << bytes.GetData();
		ExpectSameAsTheParse(bytes);
	}
	EXPECT_EQ(ScanDocumentHeader(Read[0]).RowType, "Game.Row");
	EXPECT_EQ(ScanDocumentHeader(Read[2]).RowVersion, 3u);
	EXPECT_EQ(ScanDocumentHeader(Read[4]).Version, 2u);
	EXPECT_EQ(ScanDocumentHeader(Read[6]).Version, 3u);

	// One whose value the scanner cannot step over might hide a routing key after it: the full parse decides.
	static constexpr FStringLiteral Unreadable[] = {
		"$type: frt.DataTable\n$note: \"two\n  lines\"\n$rowType: Game.Row\n",
		"$type: frt.DataTable\n$note: [ a, b ]\n$rowType: Game.Row\n",
		"$type: frt.DataTable\n$note: |\n  text\n$rowType: Game.Row\n",
		"$type: frt.DataTable\n$note: a\n  b\n$rowType: Game.Row\n",
		"$type: frt.DataTable\n$prefab:\n  Base: X\n$rowType: Game.Row\n",
		"$type: frt.DataTable\n$note: &a x\n$rowType: Game.Row\n",
		"$type: frt.DataTable\n$note:\tx\n$rowType: Game.Row\n",
		"$type: frt.DataTable\n$note: \"x\"y\n$rowType: Game.Row\n",
		"$type: frt.DataTable\n$note x\n",
	};
	for (const FStringLiteral bytes : Unreadable)
	{
		const SDocumentHeader header = ScanDocumentHeader(bytes);
		EXPECT_TRUE(header.bTypeFirst) << bytes.GetData();
		EXPECT_FALSE(header.bComplete) << bytes.GetData();
	}
}

TEST (DocumentHeaderTest, TheHeaderEndsAtTheFirstLineThatIsNoDollarKey)
{
	// The canonical emitter writes every `$`-key before the fields; a routing key written after a field is not looked for,
	// and a caller about to call it missing confirms that with the full parse.
	const SDocumentHeader afterField = ScanDocumentHeader("$type: Game.Data\nDamage: 3\n$version: 2\n");
	EXPECT_TRUE(afterField.bComplete);
	EXPECT_EQ(afterField.Version, 0u);
}

TEST (DocumentHeaderTest, ALoneCarriageReturnIsTrustedNowhere)
{
	// yaml-cpp ends a comment at a CR that no LF follows, so a key after it is a key, not part of the comment...
	CDataTree tree;
	ASSERT_TRUE(ParseYaml("# c\rB: 2\n", tree));
	EXPECT_EQ(tree.Find("B").GetText(), "2");
	// ...while its column count and a plain scalar run on past it, so the same bytes after a key fail to parse. The
	// scanner cannot say what the parser makes of such a line: nothing with a lone CR in it is trusted, on the $type
	// line, before it or after it.
	EXPECT_FALSE(ParseYaml("A: 1 # c\rB: 2\n", tree));
	const SDocumentHeader header = ScanDocumentHeader("$type: Game.Data\n# c\r$version: 3\nDamage: 1\n");
	EXPECT_TRUE(header.bTypeFirst);
	EXPECT_EQ(header.Type, "Game.Data");
	EXPECT_FALSE(header.bComplete);

	static constexpr FStringLiteral NotTypeFirst[] = {
		"$type: Game.Data # c\r$version: 3\nDamage: 1\n",
		"# c\r$version: 9\n$type: Game.Data\n",
		"\r$type: Game.Data\n",
		"$type: Game.Data\r",
		"$type: Game.Data\r$version: 3\n",
	};
	for (const FStringLiteral bytes : NotTypeFirst)
	{
		ExpectNotTypeFirst(bytes);
	}
	static constexpr FStringLiteral Incomplete[] = {
		"$type: frt.DataTable\n$rowType: Game.Row # c\r$rowVersion: 2\n",
		"$type: frt.DataTable\n$note: x # c\r$rowType: Game.Row\n",
		"$type: frt.DataTable\nRows: {} # c\r$rowType: Game.Row\n",
		"$type: frt.DataTable\n\r\r\n$rowType: Game.Row\n",
	};
	for (const FStringLiteral bytes : Incomplete)
	{
		const SDocumentHeader incomplete = ScanDocumentHeader(bytes);
		EXPECT_TRUE(incomplete.bTypeFirst) << bytes.GetData();
		EXPECT_FALSE(incomplete.bComplete) << bytes.GetData();
	}
	// A CRLF is one line break, as before.
	EXPECT_TRUE(ScanDocumentHeader("$type: frt.DataTable\r\n# c\r\n$rowType: Game.Row\r\n").bComplete);
}


// ---- The verification item: routing reads only the header ----

TEST (DocumentHeaderTest, TheTypeIsReadWhenTheBytesAfterTheFirstLineAreNotYaml)
{
	const uint64 parsesBefore = GetYamlParseCount();
	static constexpr FStringLiteral Bodies[] = {
		"]]] {{{ not: [yaml\n\t\x01\x02 : : :\n",
		"- a\nb: c\n  : ]\n",
		"\xFF\xFE\x00garbage",
		"unclosed: \"quote\n",
		"...\n---\n%TAG\n",
	};
	for (const FStringLiteral body : Bodies)
	{
		const FString bytes = FString::Format("$type: Game.WeaponData\n{}", FStringView(body));
		const SDocumentHeader header = ScanDocumentHeader(bytes.View());
		EXPECT_TRUE(header.bTypeFirst) << body.GetData();
		EXPECT_EQ(header.Type, "Game.WeaponData") << body.GetData();
		EXPECT_TRUE(header.bComplete) << body.GetData();
	}
	// And a whole table's header, with a body cut off mid-row.
	const FString table = test::MakeDataTable(20u);
	const FString truncated = FString::Format("{}{}", table.View().Left(table.Len() / 2u), FStringView("\n  {{{ ]] : :"));
	const SDocumentHeader header = ScanDocumentHeader(truncated.View());
	EXPECT_EQ(header.Type, "frt.DataTable");
	EXPECT_EQ(header.RowType, "Game.AmmoRow");
	EXPECT_EQ(header.RowVersion, 2u);
	// None of it parsed anything.
	EXPECT_EQ(GetYamlParseCount(), parsesBefore);
}


// ---- What falls back to a full parse ----

TEST (DocumentHeaderTest, AFirstKeyThatIsNotAPlainTypeIsRefused)
{
	static constexpr FStringLiteral Cases[] = {
		"\xEF\xBB\xBF$type: Game.Data\n",          // a byte order mark
		"\"$type\": Game.Data\n",                  // a quoted key
		"$type: \"Game.Data\"\n",                  // a quoted value
		"$type: 'Game.Data'\n",
		"{ $type: Game.Data }\n",                  // a flow map
		"$type: &a Game.Data\n",                   // an anchor
		"$type: !t Game.Data\n",                   // a tag
		"--- \n$type: Game.Data\n",                // a document marker
		"%YAML 1.2\n---\n$type: Game.Data\n",      // a directive
		"  $type: Game.Data\n",                    // an indented root
		"$type:\tGame.Data\n",                     // a tab
		"$type :Game.Data\n",
		"$type : Game.Data\n",
		"$type:Game.Data\n",                       // one plain scalar, no key
		"$type:\n",                                // a null
		"$type: \n",
		"$type: ~\n",
		"$type: null\n",
		"$type: 12\n",                             // a number is no name
		"$type: Game Data\n",                      // a plain scalar with a space
		"$type: Game.Data#x\n",                    // '#' without a space is part of the value
		"$type: Game:Data\n",
		"$type: [ Game.Data ]\n",
		"$type: |\n  Game.Data\n",                 // a block scalar
		"$type: Game\n  .Data\n",                  // a multi-line plain scalar
		"$type: Game\n\n  Data\n",
		"Damage: 3\n$type: Game.Data\n",           // $type not first: TYPE004 after the full parse
		"$version: 2\n$type: Game.Data\n",
		"",
		"# only a comment\n",
		"\n\n",
		"\t$type: Game.Data\n",
	};
	for (const FStringLiteral bytes : Cases)
	{
		ExpectNotTypeFirst(bytes);
	}
}

TEST (DocumentHeaderTest, ARoutingKeyTheScannerCannotReadLeavesItToTheFullParse)
{
	static constexpr FStringLiteral Cases[] = {
		"$type: frt.DataTable\n$rowType: \"Game.Row\"\n",
		"$type: frt.DataTable\n$rowType: [ Game.Row ]\n",
		"$type: frt.DataTable\n$rowType:\n  Game.Row\n",
		"$type: frt.DataTable\n$rowType: Game.Row\n  .Rest\n",
		"$type: frt.DataTable\n$rowType: Game Row\n",
		"$type: frt.DataTable\n$rowType: null\n",
		"$type: Game.Data\n$version: two\n",
		"$type: Game.Data\n$version: -2\n",
		"$type: Game.Data\n$version: +2\n",
		"$type: Game.Data\n$version: 2.0\n",
		"$type: Game.Data\n$version: 4294967296\n",
		"$type: Game.Data\n$version: 0\n",               // 0 means "none" in the header: the parse reports it
		"$type: frt.DataTable\n$rowVersion: 00\n",
		"$type: Game.Data\n$version: 2\n$version: 3\n",   // a duplicate: the parse reports it
		"$type: Game.Data\n$version : 2\n",
		"$type: Game.Data\n\"$version\": 2\n",
		"$type: Game.Data\n'$rowType': X\n",
	};
	for (const FStringLiteral bytes : Cases)
	{
		const SDocumentHeader header = ScanDocumentHeader(bytes);
		EXPECT_TRUE(header.bTypeFirst) << bytes.GetData();
		EXPECT_FALSE(header.Type.IsEmpty()) << bytes.GetData();
		EXPECT_FALSE(header.bComplete) << bytes.GetData();
	}
	// The largest version that fits is read.
	const SDocumentHeader largest = ScanDocumentHeader("$type: Game.Data\n$version: 4294967295\n");
	EXPECT_TRUE(largest.bComplete);
	EXPECT_EQ(largest.Version, 4294967295u);
}

TEST (DocumentHeaderTest, NamesAreTheReflectedNameAlphabet)
{
	static constexpr FStringLiteral Names[] = { "frt.DataTable", "Game.AmmoRow", "_Private", "a", "A-b.c_9", "Null", "true" };
	for (const FStringLiteral name : Names)
	{
		EXPECT_TRUE(IsHeaderName(name)) << name.GetData();
		ExpectSameAsTheParse(FString::Format("$type: {}\n", FStringView(name)).View());
	}
	static constexpr FStringLiteral NotNames[] = { "", "null", "9Game", ".Game", "-Game", "Game Data", "Game:Data", "Гра", "Game/Data", "~" };
	for (const FStringLiteral name : NotNames)
	{
		EXPECT_FALSE(IsHeaderName(name)) << name.GetData();
	}
}
