#include "Reflect/Csv.h"

#include <unordered_map>
#include <unordered_set>

#include "Assets/AssetDiagnosticCodes.h"


namespace frt::reflect
{
namespace
{
constexpr FStringLiteral ByteOrderMark = "\xEF\xBB\xBF";
// The delimiters a CSV file usually has: a header that none of the configured one splits but one of these would is a
// delimiter mismatch.
constexpr char UsualDelimiters[] = { ',', ';', '\t', '|' };


struct SCell
{
	FString Text;
	uint32 Line = 0u;
	uint32 Column = 0u;
	bool bQuoted = false;

	[[nodiscard]] bool IsEmptyUnquoted () const noexcept { return Text.IsEmpty() && !bQuoted; }
};


[[nodiscard]] bool IsDigit (char Ch) noexcept
{
	return Ch >= '0' && Ch <= '9';
}

[[nodiscard]] bool IsAllDigits (FStringView Text) noexcept
{
	if (Text.IsEmpty())
	{
		return false;
	}
	for (const char ch : Text)
	{
		if (!IsDigit(ch))
		{
			return false;
		}
	}
	return true;
}

// [-+]?digits?(Separator digits?)?([eE][-+]?digits)? with at least one mantissa digit: a decimal number in one convention.
// Where its separator is, through OutSeparator (npos-like Len() when there is none).
[[nodiscard]] bool HasNumberSyntax (FStringView Text, char Separator, uint32& OutSeparator) noexcept
{
	const uint32 length = Text.Len();
	uint32 i = 0u;
	if (i < length && (Text[i] == '-' || Text[i] == '+'))
	{
		++i;
	}
	uint32 digits = 0u;
	while (i < length && IsDigit(Text[i]))
	{
		++i;
		++digits;
	}
	OutSeparator = length;
	if (i < length && Text[i] == Separator)
	{
		OutSeparator = i;
		++i;
		while (i < length && IsDigit(Text[i]))
		{
			++i;
			++digits;
		}
	}
	if (digits == 0u)
	{
		return false;
	}
	if (i < length && (Text[i] == 'e' || Text[i] == 'E'))
	{
		++i;
		if (i < length && (Text[i] == '-' || Text[i] == '+'))
		{
			++i;
		}
		const uint32 exponent = i;
		while (i < length && IsDigit(Text[i]))
		{
			++i;
		}
		if (i == exponent)
		{
			return false;
		}
	}
	return i == length;
}

// Excel's way of showing a long number: one digit, maybe a fraction, then E+ and the exponent (1.23457E+11).
[[nodiscard]] bool IsExcelScientific (FStringView Text) noexcept
{
	const uint32 length = Text.Len();
	if (length < 4u || !IsDigit(Text[0]))
	{
		return false;
	}
	uint32 i = 1u;
	if (Text[i] == '.')
	{
		++i;
		const uint32 fraction = i;
		while (i < length && IsDigit(Text[i]))
		{
			++i;
		}
		if (i == fraction)
		{
			return false;
		}
	}
	if (i + 2u > length || (Text[i] != 'E' && Text[i] != 'e') || Text[i + 1u] != '+')
	{
		return false;
	}
	i += 2u;
	const uint32 exponent = i;
	while (i < length && IsDigit(Text[i]))
	{
		++i;
	}
	return i > exponent && i == length;
}


// Splits text into records of cells, RFC 4180 with one delimiter, reporting what is malformed as it goes.
class CRecordReader
{
public:
	CRecordReader (FStringView InText, char InDelimiter, std::vector<SDiagnostic>& InDiagnostics) noexcept
		: Text(InText)
		, Delimiter(InDelimiter)
		, Diagnostics(InDiagnostics)
	{}

	// The next record; false at the end of the text.
	bool Next (std::vector<SCell>& Cells, uint32& OutLine)
	{
		Cells.clear();
		if (Position >= Text.Len())
		{
			return false;
		}
		OutLine = Line;
		for (;;)
		{
			SCell& cell = Cells.emplace_back();
			cell.Line = Line;
			cell.Column = Position - LineStart + 1u;
			if (Position < Text.Len() && Text[Position] == '"')
			{
				ReadQuoted(cell);
			}
			else
			{
				ReadUnquoted(cell);
			}
			if (Position < Text.Len() && Text[Position] == Delimiter)
			{
				++Position;
				continue;
			}
			ConsumeLineBreak();
			return true;
		}
	}

private:
	FStringView Text;
	char Delimiter;
	std::vector<SDiagnostic>& Diagnostics;
	uint32 Position = 0u;
	uint32 Line = 1u;
	uint32 LineStart = 0u;

	[[nodiscard]] bool IsLineBreak (char Ch) const noexcept { return Ch == '\n' || Ch == '\r'; }

	void Warn (uint32 AtLine, uint32 AtColumn, FString Message)
	{
		Diagnostics.push_back({
			.Severity = ESeverity::Warning,
			.Code = assets::Data008,
			.Line = AtLine,
			.Column = AtColumn,
			.Message = std::move(Message)
		});
	}

	// At a line break or the end: past it, counting the line.
	void ConsumeLineBreak () noexcept
	{
		if (Position >= Text.Len())
		{
			return;
		}
		if (Text[Position] == '\r' && Position + 1u < Text.Len() && Text[Position + 1u] == '\n')
		{
			++Position;
		}
		++Position;
		++Line;
		LineStart = Position;
	}

	void ReadUnquoted (SCell& Cell)
	{
		const uint32 start = Position;
		bool bReported = false;
		while (Position < Text.Len() && Text[Position] != Delimiter && !IsLineBreak(Text[Position]))
		{
			if (Text[Position] == '"' && !bReported)
			{
				bReported = true;
				Warn(
					Line, Position - LineStart + 1u,
					FString(
						"a quote inside an unquoted cell; a cell that holds a quote is quoted, with the quote doubled"));
			}
			++Position;
		}
		Cell.Text = FString(FStringView(Text.GetData() + start, Position - start));
	}

	void ReadQuoted (SCell& Cell)
	{
		Cell.bQuoted = true;
		++Position;   // the opening quote
		uint32 runStart = Position;
		for (;;)
		{
			if (Position >= Text.Len())
			{
				Cell.Text.Append(FStringView(Text.GetData() + runStart, Position - runStart));
				Warn(
					Cell.Line, Cell.Column,
					FString("a quoted cell is still open at the end of the file; its closing quote is missing"));
				return;
			}
			const char ch = Text[Position];
			if (ch == '"')
			{
				Cell.Text.Append(FStringView(Text.GetData() + runStart, Position - runStart));
				if (Position + 1u < Text.Len() && Text[Position + 1u] == '"')
				{
					Cell.Text.AppendChar('"');
					Position += 2u;
					runStart = Position;
					continue;
				}
				++Position;   // the closing quote
				break;
			}
			if (ch == '\r' || ch == '\n')
			{
				// A line break inside the cell is the cell's: kept as written, and counted for the positions after it.
				if (ch == '\r' && Position + 1u < Text.Len() && Text[Position + 1u] == '\n')
				{
					++Position;
				}
				++Position;
				++Line;
				LineStart = Position;
				continue;
			}
			++Position;
		}

		// Text between the closing quote and the delimiter: kept, as spreadsheets read it.
		const uint32 trailing = Position;
		while (Position < Text.Len() && Text[Position] != Delimiter && !IsLineBreak(Text[Position]))
		{
			++Position;
		}
		if (Position > trailing)
		{
			Cell.Text.Append(FStringView(Text.GetData() + trailing, Position - trailing));
			Warn(
				Line, trailing - LineStart + 1u,
				FString("text after a quoted cell's closing quote; a cell is quoted as a whole"));
		}
	}
};


[[nodiscard]] FString MakeRowPath (FStringView Key)
{
	return FString::Format("Rows.{}", Key);
}

[[nodiscard]] FString MakeCellPath (FStringView Key, FStringView Column)
{
	return FString::Format("Rows.{}.{}", Key, Column);
}

[[nodiscard]] FStringLiteral DescribeDelimiter (char Ch) noexcept
{
	switch (Ch)
	{
		case ',': return "','";
		case ';': return "';'";
		case '\t': return "a tab";
		case '|': return "'|'";
		default: return "the configured delimiter";
	}
}

bool Fail (SCsvReadResult& Out, FString Message, uint32 Line = 0u, uint32 Column = 0u, FString FieldPath = {})
{
	Out.Tree = CDataTree();
	Out.RowCount = 0u;
	Out.Diagnostics.push_back({
		.Severity = ESeverity::Error,
		.Code = assets::Data008,
		.Line = Line,
		.Column = Column,
		.FieldPath = std::move(FieldPath),
		.Message = std::move(Message)
	});
	return false;
}
}


bool ReadCsv (FStringView Text, const SCsvReadOptions& Options, SCsvReadResult& Out)
{
	Out = SCsvReadResult();
	const char delimiter = Options.Delimiter;
	if (delimiter == '"' || delimiter == '\r' || delimiter == '\n' || delimiter == '\0')
	{
		return Fail(Out, FString("the Delimiter setting cannot be a quote, a line break or empty"));
	}
	if (Options.DecimalSeparator != '.' && Options.DecimalSeparator != ',')
	{
		return Fail(Out, FString("the DecimalSeparator setting is '.' or ','"));
	}
	if (delimiter == Options.DecimalSeparator)
	{
		return Fail(
			Out,
			FString::Format(
				"the Delimiter and the DecimalSeparator are both '{}'; a file with decimal commas is delimited by ';'",
				delimiter));
	}

	FStringView text = Text;
	if (text.StartsWith(ByteOrderMark))
	{
		text = text.RightChop(3u);
		Out.Diagnostics.push_back({
			.Severity = ESeverity::Warning,
			.Code = assets::Data008,
			.Line = 1u,
			.Column = 1u,
			.Message = FString("the file starts with a byte order mark; FRT's text files are UTF-8 without one")
		});
	}

	CRecordReader reader(text, delimiter, Out.Diagnostics);
	std::vector<SCell> cells;
	uint32 recordLine = 0u;
	const auto isBlank = [&cells] ()
	{
		for (const SCell& cell : cells)
		{
			if (!cell.IsEmptyUnquoted())
			{
				return false;
			}
		}
		return true;
	};

	// The header: the first record that is not blank.
	bool bHeader = false;
	while (reader.Next(cells, recordLine))
	{
		if (!isBlank())
		{
			bHeader = true;
			break;
		}
	}
	if (!bHeader)
	{
		return Fail(Out, FString("the file has no header row: the first line names the columns"));
	}
	if (cells.size() == 1u)
	{
		for (const char usual : UsualDelimiters)
		{
			if (usual != delimiter && cells[0].Text.View().Contains(usual))
			{
				Out.Diagnostics.push_back({
					.Severity = ESeverity::Warning,
					.Code = assets::Data008,
					.Line = cells[0].Line,
					.Column = cells[0].Column,
					.FieldPath = cells[0].Text,
					.Message = FString::Format(
						"the header has one column; it looks delimited by {}, but the file's Delimiter is {}",
						DescribeDelimiter(usual), DescribeDelimiter(delimiter))
				});
				break;
			}
		}
	}

	// Header cell index -> index into Out.Columns, or -1 for a dropped column.
	const uint32 headerCount = static_cast<uint32>(cells.size());
	std::vector<int32> columnOfCell(headerCount, -1);
	std::unordered_set<FString, SStringHash, SStringEqual> columnNames;
	for (uint32 i = 0u; i < headerCount; ++i)
	{
		const SCell& cell = cells[i];
		if (cell.Text.IsEmpty())
		{
			Out.Diagnostics.push_back({
				.Severity = ESeverity::Warning,
				.Code = assets::Data008,
				.Line = cell.Line,
				.Column = cell.Column,
				.Message = FString::Format("column {} of the header has no name; its cells are not read", i + 1u)
			});
			continue;
		}
		if (!columnNames.insert(cell.Text).second)
		{
			Out.Diagnostics.push_back({
				.Severity = ESeverity::Warning,
				.Code = assets::Data008,
				.Line = cell.Line,
				.Column = cell.Column,
				.FieldPath = cell.Text,
				.Message = FString::Format(
					"the column {} repeats an earlier one; its cells are not read", cell.Text.View())
			});
			continue;
		}
		Out.Columns.push_back({ cell.Text, cell.Line, cell.Column });
		columnOfCell[i] = static_cast<int32>(Out.Columns.size() - 1u);
	}

	uint32 keyCell = headerCount;
	if (Options.KeyColumn.IsEmpty())
	{
		if (columnOfCell[0] < 0)
		{
			return Fail(Out, FString("the key column, the first one, has no name"), cells[0].Line, cells[0].Column);
		}
		keyCell = 0u;
	}
	else
	{
		for (uint32 i = 0u; i < headerCount; ++i)
		{
			if (columnOfCell[i] >= 0
				&& Out.Columns[static_cast<uint32>(columnOfCell[i])].Name.View() == Options.KeyColumn)
			{
				keyCell = i;
				break;
			}
		}
		if (keyCell == headerCount)
		{
			return Fail(
				Out, FString::Format("the header has no column {}, the KeyColumn setting", Options.KeyColumn),
				recordLine, 1u);
		}
	}
	Out.KeyColumnIndex = static_cast<uint32>(columnOfCell[keyCell]);

	CDataTreeBuilder builder;
	builder.BeginMap(1u, 1u);
	builder.Key("Rows", 1u, 1u);
	builder.BeginMap(1u, 1u);

	std::unordered_set<FString, SStringHash, SStringEqual> keys;
	std::unordered_map<FString, FString, SStringHashIgnoreCase, SStringEqualIgnoreCase> foldedKeys;
	std::vector<bool> decimalReported(Out.Columns.size(), false);
	struct SDigitKey
	{
		FString Key;
		uint32 Line = 0u;
		uint32 Column = 0u;
	};
	std::vector<SDigitKey> digitKeys;
	const char otherSeparator = Options.DecimalSeparator == '.' ? ',' : '.';

	while (reader.Next(cells, recordLine))
	{
		if (isBlank())
		{
			continue;
		}
		const SCell* const key = keyCell < cells.size() ? &cells[keyCell] : nullptr;
		const FStringView keyText = key != nullptr ? key->Text.View() : FStringView();
		if (cells.size() != headerCount)
		{
			Out.Diagnostics.push_back({
				.Severity = ESeverity::Error,
				.Code = assets::Data008,
				.Line = recordLine,
				.Column = 1u,
				.FieldPath = keyText.IsEmpty() ? FString() : MakeRowPath(keyText),
				.Message = FString::Format(
					"the row has {} cells and the header {} columns{}", cells.size(), headerCount,
					cells.size() < headerCount
						? "; the missing cells are defaults"
						: "; the cells past the last column are not read")
			});
		}
		if (keyText.IsEmpty())
		{
			Out.Diagnostics.push_back({
				.Severity = ESeverity::Error,
				.Code = assets::Row001,
				.Line = recordLine,
				.Column = key != nullptr ? key->Column : 1u,
				.Message = FString("a row without a key; it is not read")
			});
			continue;
		}
		if (keys.contains(keyText))
		{
			Out.Diagnostics.push_back({
				.Severity = ESeverity::Error,
				.Code = assets::Row001,
				.Line = key->Line,
				.Column = key->Column,
				.FieldPath = MakeRowPath(keyText),
				.Message = FString::Format("the key {} repeats an earlier row's; this row is not read", keyText)
			});
			continue;
		}
		const auto folded = foldedKeys.find(keyText);
		if (folded != foldedKeys.end())
		{
			Out.Diagnostics.push_back({
				.Severity = ESeverity::Error,
				.Code = assets::Row001,
				.Line = key->Line,
				.Column = key->Column,
				.FieldPath = MakeRowPath(keyText),
				.Message = FString::Format(
					"the key {} differs from the key {} only in case; keys are case-sensitive and must differ in more",
					keyText, folded->second.View())
			});
		}
		else
		{
			foldedKeys.emplace(key->Text, key->Text);
		}
		keys.insert(key->Text);

		if (IsExcelScientific(keyText))
		{
			Out.Diagnostics.push_back({
				.Severity = ESeverity::Warning,
				.Code = assets::Data008,
				.Line = key->Line,
				.Column = key->Column,
				.FieldPath = MakeRowPath(keyText),
				.Message = FString::Format(
					"the key {} is in Excel's scientific notation; the number's digits past the 15th are lost (format the column as text)",
					keyText)
			});
		}
		if (IsAllDigits(keyText))
		{
			digitKeys.push_back({ key->Text, key->Line, key->Column });
		}

		builder.Key(keyText, key->Line, key->Column);
		builder.BeginMap(key->Line, key->Column);
		const uint32 count =
			static_cast<uint32>(cells.size()) < headerCount ? static_cast<uint32>(cells.size()) : headerCount;
		for (uint32 i = 0u; i < count; ++i)
		{
			const SCell& cell = cells[i];
			if (i == keyCell || columnOfCell[i] < 0 || cell.IsEmptyUnquoted())
			{
				continue;
			}
			const uint32 column = static_cast<uint32>(columnOfCell[i]);
			const FStringView name = Out.Columns[column].Name.View();
			uint32 separator = 0u;
			if (!decimalReported[column] && HasNumberSyntax(cell.Text.View(), otherSeparator, separator)
				&& separator < cell.Text.Len())
			{
				decimalReported[column] = true;
				Out.Diagnostics.push_back({
					.Severity = ESeverity::Warning,
					.Code = assets::Data008,
					.Line = cell.Line,
					.Column = cell.Column,
					.FieldPath = MakeCellPath(keyText, name),
					.Message = FString::Format(
						"the cell {} has a '{}' where the file's DecimalSeparator is '{}'", cell.Text.View(),
						otherSeparator, Options.DecimalSeparator)
				});
			}
			const FStringView value = cell.Text.View();
			const bool bExplicitText = cell.bQuoted && (value.IsEmpty() || value == "~" || value == "null");
			builder.Key(name, cell.Line, cell.Column);
			builder.Scalar(
				value, bExplicitText ? EScalarStyle::DoubleQuoted : EScalarStyle::Plain, cell.Line, cell.Column);
		}
		builder.End();
		++Out.RowCount;
	}
	builder.End();
	builder.End();

	// Excel drops leading zeros from numbers: when some numeric keys still have them, a shorter numeric key lost its own.
	uint32 paddedWidth = 0u;
	for (const SDigitKey& digitKey : digitKeys)
	{
		if (digitKey.Key.Len() > 1u && digitKey.Key.View()[0] == '0' && digitKey.Key.Len() > paddedWidth)
		{
			paddedWidth = digitKey.Key.Len();
		}
	}
	for (const SDigitKey& digitKey : digitKeys)
	{
		if (digitKey.Key.Len() < paddedWidth)
		{
			Out.Diagnostics.push_back({
				.Severity = ESeverity::Warning,
				.Code = assets::Data008,
				.Line = digitKey.Line,
				.Column = digitKey.Column,
				.FieldPath = MakeRowPath(digitKey.Key.View()),
				.Message = FString::Format(
					"the key {} looks like a number Excel stripped of its leading zeros: other keys have {} digits (format the column as text)",
					digitKey.Key.View(), paddedWidth)
			});
		}
	}

	SDiagnostic error;
	if (!builder.Finish(Out.Tree, &error))
	{
		return Fail(
			Out, FString::Format("the table could not be built: {}", error.Message.View()), error.Line, error.Column);
	}
	return true;
}

bool ReadCsvNumber (FStringView Cell, char DecimalSeparator, FString& OutText)
{
	uint32 separator = 0u;
	if (!HasNumberSyntax(Cell, DecimalSeparator, separator))
	{
		return false;
	}
	OutText = FString(Cell);
	if (separator < Cell.Len() && DecimalSeparator != '.')
	{
		OutText.GetData()[separator] = '.';
	}
	return true;
}
}
