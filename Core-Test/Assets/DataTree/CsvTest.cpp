// The CSV codec (design §3.6; M5 decision 7): CSV text -> the tree shape of a `.frt` table, `Rows: { key: { column:
// cell } }`. What must hold: RFC 4180 quoting with the configured delimiter; a CSV and the equal `.frt` rows are the same
// tree content, so one GatherFromTree serves both; every cell keeps its text (decimal commas too) and points at its line
// and column; every format problem is DATA008 (an error only for a ragged row, or when nothing can be read), duplicate and
// case-only keys are ROW001, each with the field path of what it is about; nothing is guessed silently.
#include <gtest/gtest.h>

#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/Csv.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"

using namespace frt;
using namespace frt::reflect;


namespace
{
SCsvReadResult Read (FStringView Text, const SCsvReadOptions& Options = {})
{
	SCsvReadResult result;
	EXPECT_TRUE(ReadCsv(Text, Options, result)) << FString(Text).CStr();
	return result;
}

CDataTree ParseYamlText (FStringView Text)
{
	CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(ParseYaml(Text, tree, &error)) << error.Message.CStr();
	return tree;
}

// The diagnostics of one code, in report order.
std::vector<SDiagnostic> Find (const SCsvReadResult& Result, uint32 Code)
{
	std::vector<SDiagnostic> found;
	for (const SDiagnostic& diagnostic : Result.Diagnostics)
	{
		if (diagnostic.Code == Code)
		{
			found.push_back(diagnostic);
		}
	}
	return found;
}

FString Describe (const SCsvReadResult& Result)
{
	FString text;
	for (const SDiagnostic& diagnostic : Result.Diagnostics)
	{
		text.AppendFormat("{}:{} {} [{}] {}\n", diagnostic.Line, diagnostic.Column, GetSeverityName(diagnostic.Severity), diagnostic.FieldPath.View(),
			diagnostic.Message.View());
	}
	return text;
}
}


// ---- The tree ----

TEST (CsvTest, ATableBecomesTheRowsOfAFrtTableWithTheSameContent)
{
	const SCsvReadResult result = Read("Key,Damage,Penetration,Name\nRifle556,24,0.5,Rifle\nPistol9mm,18,,Pistol\n");
	EXPECT_TRUE(result.Diagnostics.empty()) << Describe(result).CStr();
	EXPECT_EQ(result.RowCount, 2u);
	ASSERT_EQ(result.Columns.size(), 4u);
	EXPECT_EQ(result.KeyColumnIndex, 0u);
	EXPECT_EQ(result.Columns[2].Name.View(), "Penetration");
	EXPECT_EQ(result.Columns[2].Line, 1u);
	EXPECT_EQ(result.Columns[2].Column, 12u);

	// The same rows written as a `.frt` table: the key column is the key, an empty cell is a default (absent).
	const CDataTree frt = ParseYamlText(
		"Rows:\n"
		"  Rifle556:\n    Damage: 24\n    Penetration: 0.5\n    Name: Rifle\n"
		"  Pistol9mm:\n    Damage: 18\n    Name: Pistol\n");
	EXPECT_TRUE(IsSameContent(result.Tree, frt));
	// Typed reads work on cells: they are plain scalars.
	EXPECT_EQ(result.Tree.Find("Rows.Rifle556.Damage").AsInt64(), std::optional<int64>(24));
	EXPECT_EQ(result.Tree.Find("Rows.Rifle556.Penetration").AsDouble(), std::optional<double>(0.5));
}

TEST (CsvTest, EveryCellAndKeyPointsAtItsLineAndColumn)
{
	const SCsvReadResult result = Read("Key,Damage,Name\nRifle,24,\"Long\nname\"\nPistol,18,P\n");
	EXPECT_TRUE(result.Diagnostics.empty()) << Describe(result).CStr();
	const HDataNode rows = result.Tree.Find("Rows");
	ASSERT_EQ(rows.GetCount(), 2u);
	EXPECT_EQ(rows.GetChild(0u).KeyLine, 2u);
	EXPECT_EQ(rows.GetChild(0u).KeyColumn, 1u);
	const HDataNode name = result.Tree.Find("Rows.Rifle.Name");
	EXPECT_EQ(name.GetLine(), 2u);
	EXPECT_EQ(name.GetColumn(), 10u);   // the opening quote
	EXPECT_EQ(name.GetText(), "Long\nname");
	// The row after a cell with a line break is counted from the right line.
	EXPECT_EQ(rows.GetChild(1u).KeyLine, 4u);
	EXPECT_EQ(result.Tree.Find("Rows.Pistol.Damage").GetLine(), 4u);
	EXPECT_EQ(result.Tree.Find("Rows.Pistol.Damage").GetColumn(), 8u);
}

TEST (CsvTest, QuotedCellsHoldDelimitersQuotesAndLineBreaksAndSayNothingAboutType)
{
	const SCsvReadResult result = Read("Key,A,B,C,D\nR,\"x, y\",\"say \"\"hi\"\"\",\"5\",\"a\r\nb\"\n");
	EXPECT_TRUE(result.Diagnostics.empty()) << Describe(result).CStr();
	EXPECT_EQ(result.Tree.Find("Rows.R.A").GetText(), "x, y");
	EXPECT_EQ(result.Tree.Find("Rows.R.B").GetText(), "say \"hi\"");
	// Quoting is CSV's escape, not a type: "5" is the number 5.
	EXPECT_EQ(result.Tree.Find("Rows.R.C").GetScalarStyle(), EScalarStyle::Plain);
	EXPECT_EQ(result.Tree.Find("Rows.R.C").AsInt64(), std::optional<int64>(5));
	EXPECT_EQ(result.Tree.Find("Rows.R.D").GetText(), "a\r\nb");
}

TEST (CsvTest, AnEmptyCellIsADefaultAndAQuotedEmptyOrNullCellIsExplicitText)
{
	const SCsvReadResult result = Read("Key,A,B,C,D,E\nR,,\"\",\"null\",null,\"~\"\n");
	EXPECT_TRUE(result.Diagnostics.empty()) << Describe(result).CStr();
	const HDataNode row = result.Tree.Find("Rows.R");
	EXPECT_FALSE(row.FindChild("A").IsValid());
	EXPECT_EQ(row.FindChild("B").GetScalarStyle(), EScalarStyle::DoubleQuoted);
	EXPECT_EQ(row.FindChild("B").AsText().value_or(FStringView("?")), "");
	EXPECT_FALSE(row.FindChild("B").IsNull());
	EXPECT_EQ(row.FindChild("C").GetScalarStyle(), EScalarStyle::DoubleQuoted);
	EXPECT_FALSE(row.FindChild("C").IsNull());
	EXPECT_TRUE(row.FindChild("D").IsNull());   // unquoted, it is YAML's null like in a `.frt`
	EXPECT_EQ(row.FindChild("E").GetScalarStyle(), EScalarStyle::DoubleQuoted);
}

TEST (CsvTest, TheKeyColumnSettingPicksAnyColumnAndTheOthersKeepHeaderOrder)
{
	const SCsvReadResult result = Read("Damage,Id,Name\n24,Rifle,R\n18,Pistol,P\n", { .KeyColumn = "Id" });
	EXPECT_TRUE(result.Diagnostics.empty()) << Describe(result).CStr();
	EXPECT_EQ(result.KeyColumnIndex, 1u);
	const HDataNode rifle = result.Tree.Find("Rows.Rifle");
	ASSERT_EQ(rifle.GetCount(), 2u);
	EXPECT_EQ(rifle.GetKey(0u), "Damage");
	EXPECT_EQ(rifle.GetKey(1u), "Name");
}

TEST (CsvTest, ASemicolonFileWithDecimalCommasKeepsItsCellsAndReadsItsNumbers)
{
	const SCsvReadResult result = Read("Key;Scale;Note\nA;1,5;a, b\nB;-2;x\n", { .Delimiter = ';', .DecimalSeparator = ',' });
	EXPECT_TRUE(result.Diagnostics.empty()) << Describe(result).CStr();
	EXPECT_EQ(result.Tree.Find("Rows.A.Scale").GetText(), "1,5");
	EXPECT_EQ(result.Tree.Find("Rows.A.Note").GetText(), "a, b");

	FString number;
	EXPECT_TRUE(ReadCsvNumber("1,5", ',', number));
	EXPECT_EQ(number.View(), "1.5");
	EXPECT_TRUE(ReadCsvNumber("-2", ',', number));
	EXPECT_EQ(number.View(), "-2");
	EXPECT_TRUE(ReadCsvNumber("1,5e3", ',', number));
	EXPECT_EQ(number.View(), "1.5e3");
	EXPECT_TRUE(ReadCsvNumber(",5", ',', number));
	EXPECT_EQ(number.View(), ".5");
	EXPECT_TRUE(ReadCsvNumber("2.25", '.', number));
	EXPECT_EQ(number.View(), "2.25");
	number = FString("untouched");
	EXPECT_FALSE(ReadCsvNumber("1.5", ',', number));
	EXPECT_FALSE(ReadCsvNumber("1,5", '.', number));
	EXPECT_FALSE(ReadCsvNumber("a, b", ',', number));
	EXPECT_FALSE(ReadCsvNumber("1e", '.', number));
	EXPECT_FALSE(ReadCsvNumber("", '.', number));
	EXPECT_FALSE(ReadCsvNumber(",", ',', number));
	EXPECT_EQ(number.View(), "untouched");
}

TEST (CsvTest, LineEndingsBlankLinesAndEmptyRowsAreNotRows)
{
	const SCsvReadResult result = Read("\n\nKey,A\r\nR1,1\r\n\r\n,\rR2,2\n,,\nR3,3");
	EXPECT_TRUE(Find(result, assets::Row001).empty()) << Describe(result).CStr();
	EXPECT_EQ(result.RowCount, 3u);
	EXPECT_EQ(result.Tree.Find("Rows.R3.A").GetText(), "3");
	EXPECT_EQ(result.Tree.Find("Rows.R2.A").GetLine(), 7u);
	// `,,` is an empty row with one cell too many: ragged, still nothing to read.
	const std::vector<SDiagnostic> format = Find(result, assets::Data008);
	EXPECT_TRUE(format.empty()) << Describe(result).CStr();
}

TEST (CsvTest, TheTreeEmitsAsATableDocumentWouldAndReadsBack)
{
	const SCsvReadResult result = Read("Key,Damage,Name\nb,2,\"x: y\"\na,1,plain\n");
	const SEmitRule rules[] = { { .Path = "Rows", .bSortKeys = true } };
	FString out;
	SDiagnostic error;
	ASSERT_TRUE(EmitCanonical(result.Tree, { .Rules = rules }, out, &error)) << error.Message.CStr();
	EXPECT_EQ(out.View(), "Rows:\n  a:\n    Damage: 1\n    Name: plain\n  b:\n    Damage: 2\n    Name: \"x: y\"\n");
}


// ---- DATA008: the file's format ----

TEST (CsvTest, AByteOrderMarkIsAWarningAndIsSkipped)
{
	const SCsvReadResult result = Read("\xEF\xBB\xBFKey,A\nR,1\n");
	const std::vector<SDiagnostic> found = Find(result, assets::Data008);
	ASSERT_EQ(found.size(), 1u) << Describe(result).CStr();
	EXPECT_EQ(found[0].Severity, ESeverity::Warning);
	EXPECT_EQ(found[0].Line, 1u);
	EXPECT_EQ(result.Columns[0].Name.View(), "Key");
	EXPECT_EQ(result.Columns[0].Column, 1u);
	EXPECT_EQ(result.Tree.Find("Rows.R.A").GetText(), "1");
}

TEST (CsvTest, AHeaderAnotherDelimiterWouldSplitIsADelimiterMismatch)
{
	const SCsvReadResult result = Read("Key;A;B\nR;1;2\n");
	const std::vector<SDiagnostic> found = Find(result, assets::Data008);
	ASSERT_EQ(found.size(), 1u) << Describe(result).CStr();
	EXPECT_EQ(found[0].Severity, ESeverity::Warning);
	EXPECT_TRUE(found[0].Message.View().Contains(FStringView("';'"))) << found[0].Message.CStr();
	// A tab-separated file read as commas, and one read with the right delimiter.
	EXPECT_EQ(Find(Read("Key\tA\nR\t1\n"), assets::Data008).size(), 1u);
	EXPECT_TRUE(Read("Key\tA\nR\t1\n", { .Delimiter = '\t' }).Diagnostics.empty());
	// One column and nothing else to split it: a valid one-column table.
	EXPECT_TRUE(Read("Key\nR\n").Diagnostics.empty());
}

TEST (CsvTest, TheOtherDecimalSeparatorIsReportedOncePerColumn)
{
	const SCsvReadResult result = Read("Key;Scale;Speed;Name\nA;1,5;2,5;v1.2\nB;2,5;3;x\n", { .Delimiter = ';' });
	const std::vector<SDiagnostic> found = Find(result, assets::Data008);
	ASSERT_EQ(found.size(), 2u) << Describe(result).CStr();
	EXPECT_EQ(found[0].FieldPath.View(), "Rows.A.Scale");
	EXPECT_EQ(found[0].Severity, ESeverity::Warning);
	EXPECT_EQ(found[1].FieldPath.View(), "Rows.A.Speed");
	// A file of decimal commas that holds a decimal point.
	const SCsvReadResult commas = Read("Key;Scale\nA;1.5\n", { .Delimiter = ';', .DecimalSeparator = ',' });
	ASSERT_EQ(Find(commas, assets::Data008).size(), 1u) << Describe(commas).CStr();
	EXPECT_EQ(Find(commas, assets::Data008)[0].FieldPath.View(), "Rows.A.Scale");
}

TEST (CsvTest, BadQuotingIsAWarningAndTheTextIsKept)
{
	const SCsvReadResult inside = Read("Key,A\nR,ab\"c\n");
	ASSERT_EQ(Find(inside, assets::Data008).size(), 1u) << Describe(inside).CStr();
	EXPECT_EQ(Find(inside, assets::Data008)[0].Severity, ESeverity::Warning);
	EXPECT_EQ(Find(inside, assets::Data008)[0].Line, 2u);
	EXPECT_EQ(Find(inside, assets::Data008)[0].Column, 5u);
	EXPECT_EQ(inside.Tree.Find("Rows.R.A").GetText(), "ab\"c");

	const SCsvReadResult after = Read("Key,A\nR,\"ab\"cd,\n");
	ASSERT_GE(Find(after, assets::Data008).size(), 1u) << Describe(after).CStr();
	EXPECT_EQ(after.Tree.Find("Rows.R.A").GetText(), "abcd");

	const SCsvReadResult open = Read("Key,A\nR,\"never closed\nS,2\n");
	const std::vector<SDiagnostic> found = Find(open, assets::Data008);
	ASSERT_EQ(found.size(), 1u) << Describe(open).CStr();
	EXPECT_EQ(found[0].Severity, ESeverity::Warning);
	EXPECT_EQ(found[0].Line, 2u);
	EXPECT_EQ(found[0].Column, 3u);
	EXPECT_EQ(open.Tree.Find("Rows.R.A").GetText(), "never closed\nS,2\n");
	EXPECT_EQ(open.RowCount, 1u);
}

TEST (CsvTest, ARaggedRowIsAnErrorAndStillReadsWhatItHas)
{
	const SCsvReadResult result = Read("Key,A,B\nShort,1\nLong,1,2,3\nFine,1,2\n");
	const std::vector<SDiagnostic> found = Find(result, assets::Data008);
	ASSERT_EQ(found.size(), 2u) << Describe(result).CStr();
	EXPECT_EQ(found[0].Severity, ESeverity::Error);
	EXPECT_EQ(found[0].Line, 2u);
	EXPECT_EQ(found[0].FieldPath.View(), "Rows.Short");
	EXPECT_EQ(found[1].Severity, ESeverity::Error);
	EXPECT_EQ(found[1].FieldPath.View(), "Rows.Long");
	EXPECT_EQ(result.RowCount, 3u);
	EXPECT_EQ(result.Tree.Find("Rows.Short").GetCount(), 1u);
	EXPECT_EQ(result.Tree.Find("Rows.Long").GetCount(), 2u);
}

TEST (CsvTest, ExcelsManglingOfTheKeyColumnIsReported)
{
	const SCsvReadResult scientific = Read("Id,A\n1.23457E+11,1\nItem,2\n");
	const std::vector<SDiagnostic> found = Find(scientific, assets::Data008);
	ASSERT_EQ(found.size(), 1u) << Describe(scientific).CStr();
	EXPECT_EQ(found[0].Severity, ESeverity::Warning);
	EXPECT_EQ(found[0].FieldPath.View(), "Rows.1.23457E+11");

	// 007 and 010 kept their zeros, 8 and 9 lost them; 100 has the width and is fine.
	const SCsvReadResult zeros = Read("Id,A\n007,1\n8,2\n9,3\n010,4\n100,5\n");
	const std::vector<SDiagnostic> lost = Find(zeros, assets::Data008);
	ASSERT_EQ(lost.size(), 2u) << Describe(zeros).CStr();
	EXPECT_EQ(lost[0].FieldPath.View(), "Rows.8");
	EXPECT_EQ(lost[1].FieldPath.View(), "Rows.9");
	EXPECT_EQ(lost[0].Line, 3u);
	// Plain counting numbers with no zero-padded key say nothing.
	EXPECT_TRUE(Read("Id,A\n1,1\n10,2\n100,3\n").Diagnostics.empty());
	// A scientific value outside the key column is a number like any.
	EXPECT_TRUE(Read("Id,A\nR,1.5E+11\n").Diagnostics.empty());
}

TEST (CsvTest, AnEmptyOrRepeatedColumnNameIsDroppedWithAWarning)
{
	const SCsvReadResult result = Read("Key,,A,A\nR,x,1,2\n");
	const std::vector<SDiagnostic> found = Find(result, assets::Data008);
	ASSERT_EQ(found.size(), 2u) << Describe(result).CStr();
	EXPECT_EQ(found[0].Column, 5u);
	EXPECT_EQ(found[1].FieldPath.View(), "A");
	ASSERT_EQ(result.Columns.size(), 2u);
	const HDataNode row = result.Tree.Find("Rows.R");
	ASSERT_EQ(row.GetCount(), 1u);
	EXPECT_EQ(row.FindChild("A").GetText(), "1");
}

TEST (CsvTest, NothingIsReadWithoutAHeaderAKeyColumnOrValidSettings)
{
	const auto expectFailure = [] (FStringView Text, const SCsvReadOptions& Options)
	{
		SCsvReadResult result;
		EXPECT_FALSE(ReadCsv(Text, Options, result)) << FString(Text).CStr();
		EXPECT_TRUE(result.Tree.IsEmpty());
		EXPECT_EQ(result.RowCount, 0u);
		ASSERT_FALSE(result.Diagnostics.empty());
		EXPECT_EQ(result.Diagnostics.back().Code, assets::Data008);
		EXPECT_EQ(result.Diagnostics.back().Severity, ESeverity::Error);
	};
	expectFailure("", {});
	expectFailure("\n\n,,\n", {});
	expectFailure("Key,A\nR,1\n", { .KeyColumn = "Id" });
	expectFailure(",A\nR,1\n", {});
	expectFailure("Key,A\n", { .Delimiter = '"' });
	expectFailure("Key,A\n", { .Delimiter = '\n' });
	expectFailure("Key,A\n", { .DecimalSeparator = ';' });
	expectFailure("Key,A\n", { .Delimiter = ',', .DecimalSeparator = ',' });
	// A header alone is a table without rows.
	const SCsvReadResult empty = Read("Key,A\n");
	EXPECT_EQ(empty.RowCount, 0u);
	EXPECT_EQ(empty.Tree.Find("Rows").GetCount(), 0u);
	EXPECT_TRUE(empty.Tree.Find("Rows").IsMap());
}


// ---- ROW001: keys ----

TEST (CsvTest, ARepeatedKeyIsAnErrorAndTheLaterRowIsNotRead)
{
	const SCsvReadResult result = Read("Key,A\nR,1\nR,2\n");
	const std::vector<SDiagnostic> found = Find(result, assets::Row001);
	ASSERT_EQ(found.size(), 1u) << Describe(result).CStr();
	EXPECT_EQ(found[0].Severity, ESeverity::Error);
	EXPECT_EQ(found[0].Line, 3u);
	EXPECT_EQ(found[0].FieldPath.View(), "Rows.R");
	EXPECT_EQ(result.RowCount, 1u);
	EXPECT_EQ(result.Tree.Find("Rows.R.A").GetText(), "1");
}

TEST (CsvTest, KeysThatDifferOnlyInCaseAreAnErrorAndBothAreKept)
{
	const SCsvReadResult result = Read("Key,A\nRifle,1\nrifle,2\nЗброя,3\nзброя,4\n");
	const std::vector<SDiagnostic> found = Find(result, assets::Row001);
	ASSERT_EQ(found.size(), 2u) << Describe(result).CStr();
	EXPECT_EQ(found[0].FieldPath.View(), "Rows.rifle");
	EXPECT_EQ(found[0].Severity, ESeverity::Error);
	EXPECT_EQ(found[1].FieldPath.View(), "Rows.зброя");
	EXPECT_EQ(result.RowCount, 4u);
}

TEST (CsvTest, ARowWithoutAKeyIsAnErrorAndIsNotRead)
{
	const SCsvReadResult result = Read("Key,A\n,1\nR,2\n");
	const std::vector<SDiagnostic> found = Find(result, assets::Row001);
	ASSERT_EQ(found.size(), 1u) << Describe(result).CStr();
	EXPECT_EQ(found[0].Line, 2u);
	EXPECT_EQ(result.RowCount, 1u);
}
