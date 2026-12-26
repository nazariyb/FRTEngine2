// The label index (Assets/Tools/ToolLabelIndex.h; M9c decisions 28 and 29), over a DDC of its own in a directory with a
// non-ASCII name (never the machine's). Invariants:
// - a record written under a key reads back equal - the Labels bytes and every Build:File stamp, a non-ASCII mount path
//   included - and an empty record does too;
// - each part of the key moves it: the importer's AnalyzeVersion, the Translate row's version (and a local-only row's
//   discriminator), the script's hash, the settings' AnalyzeHash, the source's mount path (labels-1: a moved or renamed source;
//   a spelling that differs only in case is the same key), identity, size and last write time; a lookup under any other key
//   misses;
// - with no store (a DDC that is not open) every lookup misses and a write fails;
// - the record is local-only: bDeterministic false, builder "frt.tool-labels", bucket Intermediate;
// - a value that does not parse is a miss - every prefix of a value, a wrong magic, a stamp count the bytes do not hold -
//   and so is a record file cut short on disk (the DDC's own checksum).
// Seen failing: the codec's count check removed (the miscounted value read as a record with fewer stamps), the record written
// deterministic (the bDeterministic case), the file identity left out of the key (the identity case read a hit), the mount
// path left out of the key as at 290572ee (the moved source's key was the base's, a hit).
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <system_error>
#include <vector>

#include "TestCommon.h"

#include "Assets/BuildState.h"
#include "Assets/BuilderGuard.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Pipeline/TreeCache.h"
#include "Assets/Tools/ToolLabelIndex.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// The key's parts, each set to a value of its own.
struct SKeyParts
{
	SGuid AnalyzeVersion =
		SGuid { { 0x9f, 0x5b, 0xf4, 0x86, 0xb3, 0x21, 0x42, 0xf5, 0xa4, 0xdc, 0xad, 0x1e, 0xa4, 0x8e, 0x83, 0x40 } };
	SBuilderKeyVersion TranslateVersion;
	hash::SContentHash ScriptHash = hash::HashContent(FStringView("frt_export.py").AsBytes());
	uint64 AnalyzeHash = 0x1234567890ABCDEFull;
	FString FileMountPath = FString("/Project/Моделі/Корабель.blend");
	platform::SFileIdentity Identity;
	uint64 Size = 123456u;
	int64 LastWriteTime = 133800000000000000ll;

	SKeyParts ()
	{
		TranslateVersion.Version = SGuid {
			{ 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x47, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x01 }
		};
		for (uint32 i = 0u; i < sizeof(Identity.Bytes); ++i)
		{
			Identity.Bytes[i] = static_cast<uint8>(i + 1u);
		}
	}

	[[nodiscard]] hash::SContentHash Key () const
	{
		return MakeToolLabelKey(
			AnalyzeVersion, TranslateVersion, ScriptHash, AnalyzeHash, FileMountPath.View(), Identity, Size,
			LastWriteTime);
	}
};


SToolLabelRecord MakeRecord ()
{
	SToolLabelRecord record;
	const FStringView labels = "{\"label\":\"mesh:Корпус\"}\n{\"label\":\"material:Hull\"}\n";
	record.Labels.assign(labels.AsBytes().begin(), labels.AsBytes().end());
	SBuildFileStamp library;
	library.Name = "/Project/Моделі/Бібліотека.blend";
	library.Size = 4096u;
	library.LastWriteTime = 133800000000000001ll;
	library.Identity.Bytes[0] = 7u;
	library.Identity.Bytes[23] = 9u;
	SBuildFileStamp image;
	image.Name = "/Project/Textures/Wood.png";
	image.Size = 77u;
	image.LastWriteTime = -5;
	record.Inputs = { library, image };
	return record;
}
}


class ToolLabelIndexTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Мітки 标签 {}", platform::GetCurrentProcessId()).ToPath()
			/ FStringView(test->name()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
		FString error;
		ASSERT_TRUE(Ddc.Open(Dir / FStringView("Сховище DDC").ToPath(), &error)) << error.CStr();
	}

	virtual void TearDown () override
	{
		Ddc.Close();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::remove(Dir.parent_path(), ec);
	}

	std::filesystem::path Dir;
	CDerivedDataCache Ddc;
};


TEST_F(ToolLabelIndexTest, ARecordReadsBackAsItWasWritten)
{
	const SKeyParts parts;
	const SToolLabelRecord record = MakeRecord();
	FString error;
	ASSERT_TRUE(WriteToolLabels(Ddc, parts.Key(), record, &error)) << error.CStr();
	SToolLabelRecord read;
	ASSERT_TRUE(ReadToolLabels(Ddc, parts.Key(), read));
	EXPECT_EQ(read, record);
	ASSERT_EQ(read.Inputs.size(), 2u);
	EXPECT_EQ(read.Inputs[0].Name.View(), FStringView("/Project/Моделі/Бібліотека.blend"));
	EXPECT_EQ(read.Inputs[1].LastWriteTime, -5);

	// An empty record (no labels, no inputs) is a record too.
	SKeyParts other;
	other.Size = 1u;
	ASSERT_TRUE(WriteToolLabels(Ddc, other.Key(), SToolLabelRecord {}));
	ASSERT_TRUE(ReadToolLabels(Ddc, other.Key(), read));
	EXPECT_EQ(read, SToolLabelRecord {});
}

TEST_F(ToolLabelIndexTest, EveryPartOfTheKeyMovesIt)
{
	const SKeyParts base;
	ASSERT_TRUE(WriteToolLabels(Ddc, base.Key(), MakeRecord()));
	std::vector<SKeyParts> changed(11u, base);
	changed[0].AnalyzeVersion.Bytes[0] ^= 1u;
	changed[1].TranslateVersion.Version.Bytes[15] ^= 1u;
	changed[2].TranslateVersion.bLocalOnly = true;
	changed[2].TranslateVersion.LocalDiscriminator = "0123456789abcdef";
	changed[3].ScriptHash = hash::HashContent(FStringView("frt_export.py, edited").AsBytes());
	changed[4].AnalyzeHash ^= 1u;
	changed[5].Identity.Bytes[12] ^= 1u;
	changed[6].Size += 1u;
	changed[7].LastWriteTime += 1;
	changed[8].Identity = platform::SFileIdentity {};
	changed[9].FileMountPath = FString("/Project/Інше/Корабель.blend");   // moved: its relative references resolve elsewhere
	changed[10].FileMountPath = FString("/Project/Моделі/Човен.blend");   // renamed
	std::vector<hash::SContentHash> keys { base.Key() };
	for (size_t i = 0u; i < changed.size(); ++i)
	{
		SCOPED_TRACE(i);
		const hash::SContentHash key = changed[i].Key();
		EXPECT_EQ(std::count(keys.begin(), keys.end(), key), 0);
		keys.push_back(key);
		SToolLabelRecord read;
		EXPECT_FALSE(ReadToolLabels(Ddc, key, read))
			<< "a changed stat, path, settings hash, script hash or row version misses";
		EXPECT_TRUE(read.Labels.empty() && read.Inputs.empty()) << "a miss leaves Out empty";
	}
	EXPECT_EQ(base.Key(), SKeyParts().Key()) << "the same parts: the same key";
	SKeyParts respelled = base;
	respelled.FileMountPath = FString("/project/МОДЕЛІ/корабель.BLEND");
	EXPECT_EQ(respelled.Key(), base.Key()) << "the path is case-folded: one file's two spellings are one key";
}

TEST_F(ToolLabelIndexTest, WithNoStoreEveryLookupMissesAndAWriteFails)
{
	const SKeyParts parts;
	ASSERT_TRUE(WriteToolLabels(Ddc, parts.Key(), MakeRecord()));
	CDerivedDataCache closed;
	SToolLabelRecord read;
	EXPECT_FALSE(ReadToolLabels(closed, parts.Key(), read));
	FString error;
	EXPECT_FALSE(WriteToolLabels(closed, parts.Key(), MakeRecord(), &error));
	EXPECT_FALSE(error.IsEmpty());
}

TEST_F(ToolLabelIndexTest, TheRecordIsLocalOnlyInTheIntermediateBucket)
{
	const SKeyParts parts;
	ASSERT_TRUE(WriteToolLabels(Ddc, parts.Key(), MakeRecord()));
	const std::optional<SDdcRecord> record = Ddc.GetRecord(CTreeCache::Bucket, parts.Key());
	ASSERT_TRUE(record.has_value());
	EXPECT_FALSE(record->bDeterministic) << "machine-local by construction: its key holds a file identity";
	EXPECT_EQ(record->Builder.View(), FStringView(ToolLabelsBuilderName));
	ASSERT_EQ(record->Values.size(), 1u);
	EXPECT_EQ(record->Values[0].Name.View(), FStringView(ToolLabelsValueName));
	EXPECT_EQ(record->Values[0].Bytes, EncodeToolLabelRecord(MakeRecord()));
	EXPECT_TRUE(std::filesystem::exists(Ddc.GetRecordPath("Intermediate", parts.Key())));
}

TEST_F(ToolLabelIndexTest, AValueThatDoesNotParseIsAMiss)
{
	const SToolLabelRecord record = MakeRecord();
	const std::vector<uint8> value = EncodeToolLabelRecord(record);
	SToolLabelRecord read;
	ASSERT_TRUE(DecodeToolLabelRecord(value, read));
	EXPECT_EQ(read, record);
	// Every prefix: cut anywhere, the trailer is gone or names bytes it does not hold.
	for (size_t size = 0u; size < value.size(); ++size)
	{
		EXPECT_FALSE(DecodeToolLabelRecord(std::span<const uint8>(value.data(), size), read)) << size;
	}
	// A wrong magic, and a stamp count one too many or too few for the stamps' bytes.
	std::vector<uint8> magic = value;
	magic.back() ^= 1u;
	EXPECT_FALSE(DecodeToolLabelRecord(magic, read));
	for (const int32 delta : { 1, -1 })
	{
		std::vector<uint8> count = value;
		count[count.size() - 8u] = static_cast<uint8>(count[count.size() - 8u] + delta);
		EXPECT_FALSE(DecodeToolLabelRecord(count, read)) << delta;
	}

	// Such a value stored under the key is a miss through the index too.
	const SKeyParts parts;
	SDdcRecord stored;
	stored.Builder = FString(ToolLabelsBuilderName);
	stored.bDeterministic = false;
	SDdcValue& bad = stored.Values.emplace_back();
	bad.Name = FString(ToolLabelsValueName);
	bad.Bytes.assign(value.begin(), value.end() - 1);
	ASSERT_TRUE(Ddc.PutRecord(CTreeCache::Bucket, parts.Key(), stored));
	EXPECT_FALSE(ReadToolLabels(Ddc, parts.Key(), read));
}

TEST_F(ToolLabelIndexTest, ARecordFileCutShortOnDiskIsAMiss)
{
	const SKeyParts parts;
	ASSERT_TRUE(WriteToolLabels(Ddc, parts.Key(), MakeRecord()));
	const std::filesystem::path file = Ddc.GetRecordPath(CTreeCache::Bucket, parts.Key());
	std::vector<uint8> bytes = platform::ReadFileBytesUncached(file).value_or(std::vector<uint8> {});
	ASSERT_GT(bytes.size(), 16u);
	bytes.resize(bytes.size() / 2u);
	ASSERT_TRUE(platform::WriteFileBytes(file, bytes));
	SToolLabelRecord read;
	EXPECT_FALSE(ReadToolLabels(Ddc, parts.Key(), read));
}
