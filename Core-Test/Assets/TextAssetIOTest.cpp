// GetTextAssetVersionFromText is the cheap probe that picks a text asset's reader (the legacy material reader's, the
// legacy importer's, the Material builder's and the data document's dispatch): a version line the reader itself accepts
// must pass the probe too, or no reader takes the file and it is not read at all. Its callers read a file once and decode
// it as platform::ReadFileText's Detect decodes it (platform::DecodeTextFile over the stored bytes), so a version still
// reads through a byte order mark and UTF-16. Since D7 no probe opens a file itself: every case here is a file's bytes,
// decoded the callers' way in memory.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <optional>

#include "Assets/TextAssetIO.h"
#include "Containers/String.h"
#include "Platform/Platform.h"

using namespace frt;


namespace
{
// The file a Windows tool writes as "Unicode" (UTF-16LE after a BOM), for ASCII text.
FString MakeUtf16LeFile (FStringView Ascii)
{
	FString bytes("\xFF\xFE");
	for (const char ch : Ascii)
	{
		bytes.AppendChar(ch);
		bytes.AppendChar('\0');
	}
	return bytes;
}

// A file's stored bytes, decoded as the probe's callers decode them, probed.
int32 VersionOf (FStringView Bytes)
{
	const std::optional<FString> text = platform::DecodeTextFile(FString(Bytes));
	EXPECT_TRUE(text.has_value()) << FString::Escape(Bytes).CStr();
	return text ? assets::text::GetTextAssetVersionFromText(*text) : -1;
}
}


TEST(TextAssetVersion, VersionIsTheFirstKeysValue)
{
	EXPECT_EQ(VersionOf("version: 3\nname: Brick\n"), 3);
	EXPECT_EQ(VersionOf("# a comment line first\n\nversion: 2\n"), 2);
	EXPECT_EQ(VersionOf("version = 1\r\nname = Brick\r\n"), 1);
	EXPECT_EQ(VersionOf("name: Brick\nversion: 3\n"), 0) << "a file that does not open with its version has none";
	EXPECT_EQ(VersionOf(""), 0);
}

TEST(TextAssetVersion, VersionReadsThroughAByteOrderMarkOnceDecoded)
{
	EXPECT_EQ(VersionOf("\xEF\xBB\xBF" "version: 3\n"), 3);
	EXPECT_EQ(VersionOf(MakeUtf16LeFile("version: 1\nname: Brick\n")), 1);
	EXPECT_EQ(assets::text::GetTextAssetVersionFromText("\xEF\xBB\xBF" "version: 3\n"), 0)
		<< "text not decoded the callers' way keeps the BOM in its first key";
}

TEST(TextAssetVersion, VersionIgnoresATrailingYamlComment)
{
	// yaml-cpp reads each of these as 3: a comment is a '#' after whitespace.
	EXPECT_EQ(VersionOf("version: 3  # bumped for v3\n"), 3);
	EXPECT_EQ(VersionOf("version: 3\t# after a tab\n"), 3);
	EXPECT_EQ(VersionOf("version: \"3\" # quoted\n"), 3);
}

TEST(TextAssetVersion, MalformedVersionIsNone)
{
	// Strict, unlike the strtol it replaced: a number's prefix is not taken for the number.
	EXPECT_EQ(VersionOf("version: 3x\n"), 0);
	EXPECT_EQ(VersionOf("version: 3#x\n"), 0) << "no whitespace before '#': part of the value, as in YAML";
	EXPECT_EQ(VersionOf("version: # none\n"), 0);
	EXPECT_EQ(VersionOf("version:\n"), 0);
}

TEST(TextAssetValue, TrailingYamlCommentIsStripped)
{
	using assets::text::StripTrailingComment;
	EXPECT_EQ(StripTrailingComment("0.25  # glossy"), "0.25");
	EXPECT_EQ(StripTrailingComment("yes\t# after a tab"), "yes");
	EXPECT_EQ(StripTrailingComment("\"0.5\" # quoted"), "0.5");
	EXPECT_EQ(StripTrailingComment("back"), "back");
	EXPECT_EQ(StripTrailingComment("#FF8000  # orange"), "#FF8000") << "a '#' that starts the value is the value's";
	EXPECT_EQ(StripTrailingComment("3#x"), "3#x") << "no whitespace before '#': part of the value, as in YAML";
}
