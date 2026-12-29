#include "Assets/Meta/CodeUseScan.h"


#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Unicode/Unicode.h"


namespace frt::assets
{
namespace
{
constexpr FStringLiteral kMacroName = "FRT_ASSET";

[[nodiscard]] constexpr bool IsDigit (char Ch) noexcept
{
	return Ch >= '0' && Ch <= '9';
}

[[nodiscard]] constexpr bool IsIdentifierStart (char Ch) noexcept
{
	return (Ch >= 'a' && Ch <= 'z') || (Ch >= 'A' && Ch <= 'Z') || Ch == '_' || Ch == '$'
		|| static_cast<uint8>(Ch) >= 0x80u;
}

[[nodiscard]] constexpr bool IsIdentifierPart (char Ch) noexcept
{
	return IsIdentifierStart(Ch) || IsDigit(Ch);
}


// The tokens of C++ as far as a use of the macro needs them. At is always at the beginning of one, or of a blank.
class CodeLexer_T
{
public:
	explicit CodeLexer_T (FStringView InText)
		: Text(InText)
	{}

	[[nodiscard]] bool IsAtEnd () const noexcept { return At >= Text.Len(); }

	// The byte Offset further on; 0 past the end.
	[[nodiscard]] char Peek (uint32 Offset = 0u) const noexcept
	{
		return Offset < Text.Len() - At ? Text.GetData()[At + Offset] : '\0';
	}

	// A line end that is none to C++, "\" and the line end, Offset further on: its length, else 0.
	[[nodiscard]] uint32 GetSpliceLength (uint32 Offset = 0u) const noexcept
	{
		if (Peek(Offset) != '\\')
		{
			return 0u;
		}
		return Peek(Offset + 1u) == '\n' ? 2u : Peek(Offset + 1u) == '\r' && Peek(Offset + 2u) == '\n' ? 3u : 0u;
	}

	// The offset of what C++ sees at Offset: behind the splices there.
	[[nodiscard]] uint32 PassSplices (uint32 Offset) const noexcept
	{
		while (const uint32 splice = GetSpliceLength(Offset))
		{
			Offset += splice;
		}
		return Offset;
	}

	// Blanks, line ends and comments. False when Text ends inside a comment.
	bool SkipTrivia ()
	{
		while (!IsAtEnd())
		{
			const char ch = Peek();
			if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f')
			{
				++At;
			}
			else if (const uint32 splice = GetSpliceLength(); splice > 0u)
			{
				At += splice;
			}
			else if (const uint32 second = PassSplices(1u); ch == '/' && Peek(second) == '/')
			{
				At += second + 1u;
				SkipLineComment();
			}
			else if (ch == '/' && Peek(second) == '*')
			{
				At += second + 1u;
				if (!SkipBlockComment())
				{
					return false;
				}
			}
			else
			{
				break;
			}
		}
		return true;
	}

	// The identifier here; empty when there is none. One that goes on behind a splice has that in it: it is one name, and no
	// other that it begins or ends with.
	FStringView ReadIdentifier ()
	{
		const uint32 begin = At;
		if (!IsAtEnd() && IsIdentifierStart(Peek()))
		{
			for (uint32 next = 0u; IsIdentifierPart(Peek(next)); next = PassSplices(0u))
			{
				At += next + 1u;
			}
		}
		return Text.Mid(begin, At - begin);
	}

	// A number as the preprocessor sees it: 0x1'000, 1.5e-3f. Its ' begins no character.
	void SkipNumber ()
	{
		while (!IsAtEnd())
		{
			const char ch = Peek();
			if ((ch == 'e' || ch == 'E' || ch == 'p' || ch == 'P') && (Peek(1u) == '+' || Peek(1u) == '-'))
			{
				At += 2u;
			}
			else if (IsIdentifierPart(ch) || ch == '.' || (ch == '\'' && IsIdentifierPart(Peek(1u))))
			{
				++At;
			}
			else
			{
				return;
			}
		}
	}

	/**
	 * The literal at the quote here, " or ', without a prefix. Its value goes to OutValue, if given. False when it has none
	 * here: it ends with its line (At is there then), or has an escape that ReadEscape refuses.
	 */
	bool ReadQuoted (FString* OutValue = nullptr)
	{
		const char quote = Peek();
		bool bPlain = true;
		++At;
		while (!IsAtEnd())
		{
			const char ch = Peek();
			if (ch == quote)
			{
				++At;
				return bPlain;
			}
			if (ch == '\n')
			{
				return false;
			}
			if (const uint32 splice = GetSpliceLength(); splice > 0u)
			{
				At += splice;
				continue;
			}
			++At;
			if (ch == '\\')
			{
				if (OutValue != nullptr)
				{
					bPlain &= ReadEscape(*OutValue);
				}
				else if (!IsAtEnd())
				{
					++At;   // it may be the quote; any other escape goes on like text
				}
			}
			else if (OutValue != nullptr)
			{
				*OutValue += ch;
			}
		}
		return false;
	}

	/**
	 * The raw string at the quote here, whose prefix is read: "delimiter(...)delimiter". False when it does not end; At is
	 * at the end of Text then, or behind the quote if none begins here.
	 */
	bool ReadRaw (FString* OutValue = nullptr)
	{
		static constexpr uint32 kMaxDelimiter = 16u;
		++At;
		uint32 length = 0u;
		while (length <= kMaxDelimiter && IsDelimiterPart(Peek(length)))
		{
			++length;
		}
		if (length > kMaxDelimiter || Peek(length) != '(')
		{
			return false;
		}
		const FString end = FString::Format("){}\"", Text.Mid(At, length));
		const uint32 begin = At + length + 1u;
		const uint32 found = Text.Find(end, begin);
		if (found == FStringView::NotFound)
		{
			At = Text.Len();
			return false;
		}
		if (OutValue != nullptr)
		{
			*OutValue += Text.Mid(begin, found - begin);
		}
		At = found + end.Len();
		return true;
	}

	// Behind the "//".
	void SkipLineComment ()
	{
		while (!IsAtEnd() && Peek() != '\n')
		{
			const uint32 splice = GetSpliceLength();
			At += splice > 0u ? splice : 1u;
		}
	}

	FStringView Text;
	uint32 At = 0u;

private:
	// Behind the "/*". False when Text ends inside the comment.
	bool SkipBlockComment ()
	{
		for (;;)
		{
			const uint32 star = Text.Find('*', At);
			if (star == FStringView::NotFound)
			{
				At = Text.Len();
				return false;
			}
			At = star + 1u;
			if (const uint32 next = PassSplices(0u); Peek(next) == '/')
			{
				At += next + 1u;
				return true;
			}
		}
	}

	// The escape whose '\' is read. False, with At somewhere in it, for one that is none or that stands for a control character.
	bool ReadEscape (FString& OutValue)
	{
		const char kind = Peek();
		if (kind == '\\' || kind == '"' || kind == '\'' || kind == '?')
		{
			OutValue += kind;
			++At;
			return true;
		}
		uint32 value = 0u;
		if (kind == 'u' || kind == 'U')
		{
			++At;
			const uint32 count = kind == 'u' ? 4u : 8u;
			if (ReadDigits(16u, count, value) < count || value < 0x20u || !unicode::IsScalarValue(value))
			{
				return false;
			}
			OutValue.AppendCodePoint(value);
			return true;
		}
		At += kind == 'x' ? 1u : 0u;
		const uint32 digits = kind == 'x' ? ReadDigits(16u, FStringView::NotFound, value) : ReadDigits(8u, 3u, value);
		if (digits == 0u || value < 0x20u || value > 0xFFu)
		{
			return false;
		}
		OutValue += static_cast<char>(value);
		return true;
	}

	// At most MaxDigits digits to Base; how many there are. A value past 32 bits stays there.
	uint32 ReadDigits (uint32 Base, uint32 MaxDigits, uint32& OutValue)
	{
		uint32 count = 0u;
		for (; count < MaxDigits; ++count, ++At)
		{
			const char ch = Peek();
			const uint32 digit = IsDigit(ch) ? static_cast<uint32>(ch - '0')
				: ch >= 'a' && ch <= 'f' ? static_cast<uint32>(ch - 'a' + 10)
				: ch >= 'A' && ch <= 'F' ? static_cast<uint32>(ch - 'A' + 10)
				: Base;
			if (digit >= Base)
			{
				break;
			}
			OutValue = OutValue > (UINT32_MAX - digit) / Base ? UINT32_MAX : OutValue * Base + digit;
		}
		return count;
	}

	[[nodiscard]] static bool IsDelimiterPart (char Ch) noexcept
	{
		return Ch > ' ' && Ch != '(' && Ch != ')' && Ch != '\\' && Ch != '"';
	}
};


[[nodiscard]] bool IsRawPrefix (FStringView Identifier) noexcept
{
	return Identifier == "R" || Identifier == "u8R" || Identifier == "uR" || Identifier == "UR" || Identifier == "LR";
}


// The bytes of a literal, [Begin, End), from its quote or prefix to its last quote.
struct CodeSpan_D
{
	uint32 Begin = 0u;
	uint32 End = 0u;
};


// An argument: its value and the literals side by side that say it, at least one.
struct CodeLiteral_D
{
	FString Value;
	std::vector<CodeSpan_D> Pieces;
};


// The literal at Lexer, with those that stand behind it; nullopt when there is none that can be read.
[[nodiscard]] std::optional<CodeLiteral_D> ReadLiteral (CodeLexer_T& Lexer)
{
	CodeLiteral_D literal;
	for (;;)
	{
		const uint32 begin = Lexer.At;
		if (Lexer.Peek() == 'R' && Lexer.Peek(1u) == '"')
		{
			++Lexer.At;
			if (!Lexer.ReadRaw(&literal.Value))
			{
				return std::nullopt;
			}
		}
		else if (Lexer.Peek() != '"' || !Lexer.ReadQuoted(&literal.Value))
		{
			return std::nullopt;
		}
		literal.Pieces.push_back(CodeSpan_D { begin, Lexer.At });
		if (!Lexer.SkipTrivia())
		{
			return std::nullopt;
		}
		if (Lexer.Peek() != '"' && Lexer.Peek() != 'R')
		{
			return literal;
		}
	}
}


struct CodeArguments_D
{
	std::optional<CodeLiteral_D> Guid;
	CodeLiteral_D Path;
	SGuid ParsedGuid;
};


/**
 * The arguments at Lexer up to the parenthesis that ends them, or to the end of the text when bToEnd; Lexer is there then.
 * nullopt for what is no use (ScanCodeUses).
 */
[[nodiscard]] std::optional<CodeArguments_D> ReadArguments (CodeLexer_T& Lexer, bool bToEnd)
{
	CodeArguments_D arguments;
	if (!Lexer.SkipTrivia())
	{
		return std::nullopt;
	}
	std::optional<CodeLiteral_D> first = ReadLiteral(Lexer);
	if (!first.has_value())
	{
		return std::nullopt;
	}
	if (Lexer.Peek() == ',')
	{
		++Lexer.At;
		std::optional<CodeLiteral_D> second;
		if (Lexer.SkipTrivia())
		{
			second = ReadLiteral(Lexer);
		}
		const std::optional<SGuid> guid =
			first->Value.Len() == SGuid::TextLength ? SGuid::Parse(first->Value) : std::nullopt;
		if (!second.has_value() || !guid.has_value())
		{
			return std::nullopt;
		}
		arguments.ParsedGuid = *guid;
		arguments.Guid = std::move(first);
		first = std::move(second);
	}
	if (bToEnd ? !Lexer.IsAtEnd() : Lexer.Peek() != ')')
	{
		return std::nullopt;
	}
	// AssetRefConst.h's rule: a path begins with '/', and only a hint may be empty.
	if (first->Value.IsEmpty() ? !arguments.ParsedGuid.IsValid() : !first->Value.StartsWith('/'))
	{
		return std::nullopt;
	}
	arguments.Path = std::move(*first);
	return arguments;
}

// "Text", its quotes and backslashes escaped.
[[nodiscard]] FString MakeLiteral (FStringView Text)
{
	FString literal = "\"";
	for (const char ch : Text)
	{
		if (ch == '"' || ch == '\\')
		{
			literal += '\\';
		}
		literal += ch;
	}
	literal += '"';
	return literal;
}

/**
 * Appends to Out the bytes of Arguments from Copied on, up to Old, and one literal of New in the place of its pieces. A gap
 * between two pieces goes with them, unless it has a comment in it. Copied is behind the last one then.
 */
void ReplaceLiteral (FStringView Arguments, const CodeLiteral_D& Old, FStringView New, uint32& Copied, FString& Out)
{
	Out += Arguments.Mid(Copied, Old.Pieces.front().Begin - Copied);
	Out += MakeLiteral(New);
	Copied = Old.Pieces.front().End;
	for (size_t i = 1u; i < Old.Pieces.size(); ++i)
	{
		// Blanks, line ends and splices beside comments: nothing else there has a '/'.
		if (const FStringView gap = Arguments.Mid(Copied, Old.Pieces[i].Begin - Copied); gap.Contains('/'))
		{
			Out += gap;
		}
		Copied = Old.Pieces[i].End;
	}
}

// What a literal can hold and say so in one line.
[[nodiscard]] bool FitsLiteral (FStringView Text) noexcept
{
	return std::none_of(Text.begin(), Text.end(), [] (char Ch) { return static_cast<uint8>(Ch) < 0x20u; });
}


// Whether Text is UTF-16, which compilers read behind its byte order mark, and has the macro's name in it.
[[nodiscard]] bool NamesMacroInUtf16 (FStringView Text)
{
	const bool bLittle = Text.StartsWith("\xFF\xFE");
	if (!bLittle && !Text.StartsWith("\xFE\xFF"))
	{
		return false;
	}
	FString name;
	for (const char ch : kMacroName.View())
	{
		name += bLittle ? ch : '\0';
		name += bLittle ? '\0' : ch;
	}
	return Text.Contains(name);
}


constexpr FStringLiteral kCodeExtensions[] = {
	".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp", ".c", ".cc", ".cpp", ".cxx", ".cppm", ".ixx"
};

constexpr uint64 kMaxFileBytes = 256ull << 20u;   // no source file, whatever its name says
// How often a file that changes while it is read is read, and how long to wait in between.
constexpr uint32 kMaxReads = 5u;
constexpr std::chrono::milliseconds kReadPause { 20 };


class CodeFolderScan_T
{
public:
	explicit CodeFolderScan_T (const CodeScan_D* InBefore)
		: Before(InBefore)
	{}

	void Visit (const std::filesystem::path& Folder)
	{
		struct Child_D
		{
			std::filesystem::path Path;
			platform::SFileStat Stat;
		};


		std::vector<std::filesystem::path> folders;
		std::vector<Child_D> files;
		const bool bListed = platform::EnumerateDirectory(Folder, [&] (const platform::SDirectoryEntry& Entry)
		{
			if (Entry.bNameSurrogate)
			{
				return;
			}
			if (Entry.Stat.bDirectory)
			{
				folders.push_back(Folder / Entry.Name.ToPath());
			}
			else if (IsCodeFileName(Entry.Name))
			{
				files.push_back(Child_D { Folder / Entry.Name.ToPath(), Entry.Stat });
			}
		});
		if (!bListed && platform::Stat(Folder).has_value())
		{
			Scan.Unread.push_back(FString::FromPath(Folder, EPathStyle::Generic));
			KeepBelow(Scan.Unread.back());
		}
		for (const Child_D& file : files)
		{
			if (jobs::CWorkerPool::IsCancelled())
			{
				return;
			}
			ReadCode(file.Path, file.Stat);
		}
		for (const std::filesystem::path& folder : folders)
		{
			Visit(folder);
		}
	}

	CodeScan_D Scan;

private:
	void ReadCode (const std::filesystem::path& Path, platform::SFileStat Stat)
	{
		FString name = FString::FromPath(Path, EPathStyle::Generic);
		const CodeFile_D* const known = Find(name);
		if (known != nullptr && known->Size == Stat.Size && known->LastWriteTime == Stat.LastWriteTime
			&& known->Identity == Stat.Identity)
		{
			Scan.Files.emplace(std::move(name), *known);
			return;
		}
		for (uint32 read = 0u; read < kMaxReads && Stat.Size <= kMaxFileBytes; ++read)
		{
			if (read > 0u)
			{
				std::this_thread::sleep_for(kReadPause);
			}
			// The time is read before the bytes: if they are of a later version, the next scan reads the file again.
			FString text;
			const platform::EStableRead result = platform::ReadFileChunksStable(
				Path, [&text] (std::span<const uint8> Bytes)
			{
				text += FStringView(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size()));
			});
			if (result == platform::EStableRead::Stable)
			{
				if (NamesMacroInUtf16(text))
				{
					break;
				}
				CodeFile_D file {
					Stat.Size, Stat.LastWriteTime, Stat.Identity, hash::HashContent(text.View().AsBytes()), {}
				};
				file.Uses = ScanCodeUses(text);
				for (CodeUse_D& use : file.Uses)
				{
					use.File = name;
				}
				Scan.Files.emplace(std::move(name), std::move(file));
				return;
			}
			// A failure may pass too: a file that is being deleted is refused, and gone a moment later.
			const std::optional<platform::SFileStat> now = platform::Stat(Path);
			if (!now.has_value())
			{
				return;   // gone since it was listed
			}
			Stat = *now;
		}
		if (known != nullptr)
		{
			Scan.Files.emplace(name, *known);
		}
		Scan.Unread.push_back(std::move(name));
	}

	[[nodiscard]] const CodeFile_D* Find (const FString& Name) const
	{
		if (Before == nullptr)
		{
			return nullptr;
		}
		const auto found = Before->Files.find(Name);
		return found != Before->Files.end() ? &found->second : nullptr;
	}

	// What Before has of a folder that cannot be listed now.
	void KeepBelow (const FString& Folder)
	{
		if (Before == nullptr)
		{
			return;
		}
		const FString head = Folder + "/";
		for (auto file = Before->Files.lower_bound(head);
			file != Before->Files.end() && file->first.StartsWith(head.View()); ++file)
		{
			Scan.Files.insert(*file);
		}
	}

	const CodeScan_D* Before;
};
}


std::vector<CodeUse_D> ScanCodeUses (FStringView Text)
{
	std::vector<CodeUse_D> uses;
	if (Text.Find(kMacroName) == FStringView::NotFound)
	{
		return uses;
	}
	CodeLexer_T lexer(Text);
	// The line that At was in when a use was last found.
	uint32 line = 1u;
	uint32 lineBegin = 0u;
	uint32 counted = 0u;
	while (lexer.SkipTrivia() && !lexer.IsAtEnd())
	{
		const char ch = lexer.Peek();
		if (ch == '"' || ch == '\'')
		{
			(void)lexer.ReadQuoted();
			continue;
		}
		if (IsDigit(ch) || (ch == '.' && IsDigit(lexer.Peek(1u))))
		{
			lexer.SkipNumber();
			continue;
		}
		if (ch == '#')
		{
			// What a #define defines is no use of it.
			++lexer.At;
			if (lexer.SkipTrivia() && lexer.ReadIdentifier() == "define" && lexer.SkipTrivia())
			{
				(void)lexer.ReadIdentifier();
			}
			continue;
		}
		const uint32 begin = lexer.At;
		const FStringView identifier = lexer.ReadIdentifier();
		if (identifier.IsEmpty())
		{
			++lexer.At;
			continue;
		}
		if (lexer.Peek() == '"' && IsRawPrefix(identifier))
		{
			(void)lexer.ReadRaw();
			continue;
		}
		if (identifier != kMacroName.View())
		{
			continue;
		}
		CodeLexer_T inside = lexer;
		if (!inside.SkipTrivia() || inside.Peek() != '(')
		{
			continue;
		}
		CodeUse_D use;
		use.Begin = ++inside.At;
		std::optional<CodeArguments_D> arguments = ReadArguments(inside, false);
		if (!arguments.has_value())
		{
			continue;
		}
		use.End = inside.At;
		for (; counted < begin; ++counted)
		{
			if (Text.GetData()[counted] == '\n')
			{
				++line;
				lineBegin = counted + 1u;
			}
		}
		use.Line = line;
		use.Column = begin - lineBegin + 1u;
		use.Form = arguments->ParsedGuid.IsValid() ? CodeUseForm_E::GuidAndPath : CodeUseForm_E::PathOnly;
		use.Guid = arguments->ParsedGuid;
		use.Path = std::move(arguments->Path.Value);
		uses.push_back(std::move(use));
		lexer = inside;
	}
	return uses;
}

std::optional<FString> PinCodeArguments (FStringView Arguments, const SGuid& Guid, FStringView Path)
{
	CodeLexer_T lexer(Arguments);
	const std::optional<CodeArguments_D> old = ReadArguments(lexer, true);
	if (!old.has_value() || !Guid.IsValid() || !Path.StartsWith('/') || !FitsLiteral(Path))
	{
		return std::nullopt;
	}
	FString pinned;
	uint32 copied = 0u;
	if (!old->Guid.has_value())
	{
		copied = old->Path.Pieces.front().Begin;
		pinned = Arguments.Left(copied);
		pinned += MakeLiteral(Guid.ToString());
		pinned += ", ";
	}
	else if (old->ParsedGuid != Guid)
	{
		ReplaceLiteral(Arguments, *old->Guid, Guid.ToString(), copied, pinned);
	}
	if (old->Path.Value != Path)
	{
		ReplaceLiteral(Arguments, old->Path, Path, copied, pinned);
	}
	pinned += Arguments.Mid(copied);
	return pinned;
}

bool IsCodeFileName (FStringView Name) noexcept
{
	return std::any_of(
		std::begin(kCodeExtensions), std::end(kCodeExtensions),
		[Name] (const FStringLiteral& Extension) { return Name.EndsWith<ESearchCase::IgnoreCase>(Extension); });
}

CodeScan_D ScanCodeFiles (std::span<const std::filesystem::path> Folders, const CodeScan_D* Before)
{
	CodeFolderScan_T scan(Before);
	for (const std::filesystem::path& folder : Folders)
	{
		scan.Visit(platform::NormalizePath(folder));
	}
	return std::move(scan.Scan);
}
}
#endif
