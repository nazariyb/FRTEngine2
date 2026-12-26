// Per-project build state (Assets/BuildState.h). The log: entries round-trip and the latest record
// of a step wins, KeyBlobs are stored once, and a torn tail or a record that fails its checksum is a
// miss - the step's previous record or nothing - never a hit, with later records still found;
// compaction keeps exactly the latest records; a step whose diagnostics outgrow a record keeps the
// first lines and stays findable, and a KeyBlob or inputs no record can hold are refused; the index
// load and an append stay within the design's budgets (50 ms at 100k records, 20 us; twice that
// unless FRT_PERF_STRICT=1). M6 (decision 36): entries carry their values' DDC locations and the source
// stamp, a version-1 log is started anew, and ReadEntries reads the owner's log without writing it. M8
// (decision 25): entries carry the AnalyzeStamp they were built for (format version 3, every byte of it,
// 0 too), through appends, the index load, Compact and ReadEntries, which gives each entry its KeyBlob on
// request, as ForEachStep does from one read of the file; a version-2 log (an M6 or M7 host's) is read by ReadKeys and ReadEntries with stamp 0 and
// rewritten in version 3 by its owner, its latest records kept; a step record a later revision
// lengthened is read, one without the stamp is not. M9a (decision 12): a step record's optional value names and File-input
// stamps round-trip, and a record without them ends at its stamp, as an M8 host's does, which reads with both empty. The
// journal: a step that began and never ended - its process died - is reported crashed, stays so across
// restarts, and is cleared by its end or Retry; its B line carries the StaticKey (decision 54), which a
// read-only run reads without rewriting the journal, leaving out on request the steps a live owner began
// since it started.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "BenchmarkBudget.h"
#include "Assets/BuildState.h"
#include "Assets/KeyWriter.h"
#include "Assets/RecordFrames.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Platform/Timestamp.h"

using namespace frt;
using namespace frt::assets;


namespace
{
hash::SContentHash HashOf (FStringView Text)
{
	return hash::HashContent(Text.AsBytes());
}

SBuildStepId MakeStep (uint32 Number, FStringView Builder = "Texture")
{
	return SBuildStepId {
		FString::Format("9fc0d4010bbf28b4594072e72b86{:04x}", Number), FString(Builder), FString(), "D3D12"
	};
}

// A KeyBlob as a builder writes one; Settings varies it.
std::vector<uint8> MakeKeyBlob (FStringView Builder, uint32 Settings)
{
	CKeyWriter key;
	key.WriteStr("Builder", Builder);
	key.BeginRecord("Settings");
	key.WriteU64("Quality", Settings);
	key.EndRecord();
	return key.Finish().value_or(std::vector<uint8>());
}

SBuildStateEntry MakeEntry (const SBuildStepId& Step, uint32 Settings, uint32 Version)
{
	SBuildStateEntry entry;
	entry.Step = Step;
	entry.KeyBlob = MakeKeyBlob(Step.Builder, Settings);
	entry.Inputs = {
		SDdcInput {
			"File", FString::Format("/Project/Include{}.h", Version), HashOf(FString::Format("v{}", Version)),
			100u + Version
		}
	};
	entry.Key = HashOf(FString::Format("key {} {}", Step.Asset, Version));
	entry.Status = EBuildStatus::Ok;
	// M6: the Key's values in chunk order (an inline Header in the record, an external zstd Data value) and the source's
	// stamp (decision 36).
	const FString keyText = entry.Key.ToString();
	entry.Locations = {
		SDdcValueLocation {
			FString::Format("Records/{}/{}/{}.rec", Step.Builder, keyText.View().Left(2u), keyText), 61u + Version, 76u,
			76u, EChunkCodec::None, HashOf(FString::Format("header {}", Version))
		},
		SDdcValueLocation {
			FString::Format("Values/ab/cd/{}.val", HashOf(FString::Format("data {}", Version)).ToString()), 36u, 70000u,
			300000u + Version, EChunkCodec::Zstd, HashOf(FString::Format("data {}", Version))
		},
	};
	entry.Source.Hash = HashOf(FString::Format("source {}", Version));
	entry.Source.Size = 300000u + Version;
	entry.Source.LastWriteTime = -1234567890123ll * static_cast<int64>(Version);   // a negative file time round-trips too
	for (uint32 i = 0u; i < sizeof(entry.Source.Identity.Bytes); ++i)
	{
		entry.Source.Identity.Bytes[i] = static_cast<uint8>(Version * 31u + i);
	}
	// M8 (decision 25): the record's AnalyzeStamp the step was built for, every byte of it used.
	entry.AnalyzeStamp = 0x9E3779B97F4A7C15ull * (Version + Settings * 16u);
	return entry;
}

void ExpectSameEntry (const SBuildStateEntry& Actual, const SBuildStateEntry& Expected, bool bWithKeyBlob)
{
	EXPECT_EQ(Actual.Step, Expected.Step);
	EXPECT_EQ(Actual.StaticKey, Expected.KeyBlob.empty() ? Expected.StaticKey : MakeStaticKey(Expected.KeyBlob));
	EXPECT_EQ(Actual.Inputs, Expected.Inputs);
	EXPECT_EQ(Actual.Key, Expected.Key);
	EXPECT_EQ(Actual.Status, Expected.Status);
	EXPECT_EQ(Actual.Diagnostics, Expected.Diagnostics);
	EXPECT_EQ(Actual.Locations, Expected.Locations);
	EXPECT_TRUE(Actual.Source == Expected.Source);
	EXPECT_EQ(Actual.AnalyzeStamp, Expected.AnalyzeStamp);
	if (bWithKeyBlob)
	{
		EXPECT_EQ(Actual.KeyBlob, Expected.KeyBlob);
	}
	else
	{
		EXPECT_TRUE(Actual.KeyBlob.empty());
	}
}

std::vector<uint8> ReadBytes (const std::filesystem::path& Path)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}

// A version-3 log's bytes as a version-2 host (M6, M7) writes them: each step record without its AnalyzeStamp (the last 8
// bytes of every step record this revision writes), framed again, under the version-2 header. Empty, with a failure, if
// a record does not read.
std::vector<uint8> ToVersion2 (std::span<const uint8> Bytes)
{
	if (Bytes.size() < 8u)
	{
		ADD_FAILURE() << "no header";
		return {};
	}
	std::vector<uint8> version2(Bytes.begin(), Bytes.begin() + 8);
	version2[7] = '2';
	for (size_t offset = 8u; offset < Bytes.size();)
	{
		const std::optional<record_frames::SFrame> frame = record_frames::ReadFrame(Bytes, offset);
		if (!frame || frame->Payload.size() < 8u)
		{
			ADD_FAILURE() << "no record at " << offset;
			return {};
		}
		record_frames::AppendFrame(
			version2, frame->Kind,
			frame->Kind == 1u ? frame->Payload.first(frame->Payload.size() - 8u) : frame->Payload);
		offset += frame->Size;
	}
	return version2;
}


// ---------------- The crashing child ----------------

// "Core-Test --frt-test-child=journal-crash <journal> <step>": begins the step, then dies on the spot,
// as a crashing importer would take its process down - no destructor, no atexit handler, no E line.
int RunJournalCrash (std::span<const FString> Arguments)
{
	if (Arguments.size() < 2u)
	{
		return 2;
	}
	const std::optional<SBuildStepId> step = SBuildStepId::Parse(Arguments[1]);
	CBuildJournal* journal = new CBuildJournal();   // never deleted: the process dies holding it
	if (!step || !journal->Open(Arguments[0].ToPath()) || !journal->BeginStep(*step))
	{
		return 3;
	}
	std::_Exit(7);
}

const bool bJournalCrashRegistered = test::RegisterChildMode("journal-crash", &RunJournalCrash);


class BuildStateTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Стан збірки 构建 😀 {}", platform::GetCurrentProcessId()).ToPath()
			/ FStringView(test->name()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
		LogPath = GetBuildStatePath(Dir);
		JournalPath = GetBuildJournalPath(Dir);
	}

	virtual void TearDown () override
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::remove(Dir.parent_path(), ec);
	}

	std::filesystem::path Dir;
	std::filesystem::path LogPath;
	std::filesystem::path JournalPath;
};
}


// ---------------- Step ids ----------------

TEST(BuildStepIdTest, TextFormIsOneTokenAndRoundTrips)
{
	const SBuildStepId plain { "9fc0d4010bbf28b4594072e72b8655ab", "Texture", "", "D3D12" };
	EXPECT_EQ(plain.ToString(), "9fc0d4010bbf28b4594072e72b8655ab|Texture||D3D12");
	EXPECT_EQ(SBuildStepId::Parse(plain.ToString()), plain);

	const SBuildStepId odd { "id", "Translate:Model.Gltf", "mesh:Body 01|%x", "Win64\tD3D12 Ш" };
	const FString text = odd.ToString();
	EXPECT_EQ(text, "id|Translate:Model.Gltf|mesh:Body%2001%7C%25x|Win64%09D3D12%20Ш");
	EXPECT_FALSE(text.Contains(' '));
	EXPECT_EQ(SBuildStepId::Parse(text), odd);

	EXPECT_FALSE(SBuildStepId::Parse("a|b|c").has_value());
	EXPECT_FALSE(SBuildStepId::Parse("a|b|c|d|e").has_value());
	EXPECT_FALSE(SBuildStepId::Parse("a|b|c|%G0").has_value());
	EXPECT_FALSE(SBuildStepId::Parse("a|b|c|%2").has_value());
	EXPECT_FALSE(SBuildStepId::Parse("a b|b|c|d").has_value());
	EXPECT_EQ(SBuildStepId::Parse("|||"), SBuildStepId());

	EXPECT_EQ(ParseBuildStatus(GetBuildStatusName(EBuildStatus::Crashed)), EBuildStatus::Crashed);
	EXPECT_EQ(ParseBuildStatus("Ok"), EBuildStatus::Ok);
	EXPECT_FALSE(ParseBuildStatus("ok").has_value());
}


// ---------------- The build state log ----------------

TEST_F(BuildStateTest, EntriesRoundTripAndTheLatestRecordWins)
{
	FString error;
	CBuildStateLog log;
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	EXPECT_TRUE(std::filesystem::exists(LogPath));

	SBuildStateEntry first = MakeEntry(MakeStep(1u), 1u, 1u);
	first.Diagnostics = { "warning: the alpha channel is unused", "info: 3 mips" };
	SBuildStateEntry second = MakeEntry(MakeStep(2u, "DataTable"), 2u, 1u);
	second.Status = EBuildStatus::Failed;
	second.Inputs.clear();
	second.Locations.clear();   // a failed step that never built has no last good output
	second.Source = SBuildSourceStamp {};
	ASSERT_TRUE(log.Append(first, &error)) << error.CStr();
	ASSERT_TRUE(log.Append(second, &error)) << error.CStr();

	ExpectSameEntry(log.Find(MakeStep(1u)).value_or(SBuildStateEntry()), first, false);
	ExpectSameEntry(log.Find(MakeStep(1u), EBuildStateRead::WithKeyBlob).value_or(SBuildStateEntry()), first, true);
	ExpectSameEntry(log.Find(MakeStep(2u, "DataTable")).value_or(SBuildStateEntry()), second, false);
	EXPECT_FALSE(log.Find(MakeStep(3u)).has_value());
	EXPECT_FALSE(log.Find(MakeStep(1u, "DataTable")).has_value());   // another builder, another step

	// A newer build of step 1 replaces it, here and after a reopen.
	SBuildStateEntry newer = MakeEntry(MakeStep(1u), 3u, 2u);
	ASSERT_TRUE(log.Append(newer, &error)) << error.CStr();
	ExpectSameEntry(log.Find(MakeStep(1u), EBuildStateRead::WithKeyBlob).value_or(SBuildStateEntry()), newer, true);
	log.Close();

	CBuildStateLog reopened;
	ASSERT_TRUE(reopened.Open(LogPath, &error)) << error.CStr();
	ExpectSameEntry(
		reopened.Find(MakeStep(1u), EBuildStateRead::WithKeyBlob).value_or(SBuildStateEntry()), newer, true);
	ExpectSameEntry(reopened.Find(MakeStep(2u, "DataTable")).value_or(SBuildStateEntry()), second, false);
	EXPECT_EQ(reopened.FindKeyBlob(MakeStaticKey(first.KeyBlob)), first.KeyBlob);   // older blobs stay until Compact

	std::vector<SBuildStepId> visited;
	reopened.ForEachStep([&visited] (const SBuildStateEntry& Entry) { visited.push_back(Entry.Step); });
	EXPECT_EQ(visited.size(), 2u);
	std::vector<hash::SContentHash> expectedKeys = { newer.Key, second.Key };
	std::sort(expectedKeys.begin(), expectedKeys.end());
	EXPECT_EQ(reopened.CollectKeys(), expectedKeys);

	// ForEachStep decodes the latest records, and on request the KeyBlobs they name (M8 decision 25: the build service's
	// owner keeps them), from one read of the file: the read that loads the index, or one of its own once it is loaded.
	const auto expectSteps = [&] (CBuildStateLog& Log, EBuildStateRead Read)
	{
		std::vector<SBuildStateEntry> entries;
		Log.ForEachStep([&entries] (const SBuildStateEntry& Entry) { entries.push_back(Entry); }, Read);
		ASSERT_EQ(entries.size(), 2u);
		ExpectSameEntry(entries[0], newer, Read == EBuildStateRead::WithKeyBlob);
		ExpectSameEntry(entries[1], second, Read == EBuildStateRead::WithKeyBlob);
	};
	{
		CBuildStateLog fresh;
		ASSERT_TRUE(fresh.Open(LogPath, &error)) << error.CStr();
		expectSteps(fresh, EBuildStateRead::WithKeyBlob);
		expectSteps(fresh, EBuildStateRead::WithKeyBlob);
		expectSteps(fresh, EBuildStateRead::WithoutKeyBlob);
	}

	const SBuildStateLogStats stats = reopened.GetStats();
	EXPECT_EQ(stats.Steps, 2u);
	EXPECT_EQ(stats.KeyBlobs, 3u);
	EXPECT_EQ(stats.Records, 6u);
	EXPECT_EQ(stats.BadRanges, 0u);
	EXPECT_GT(stats.DeadBytes, 0u);
	EXPECT_EQ(stats.FileBytes, std::filesystem::file_size(LogPath));
}

TEST_F(BuildStateTest, KeyBlobsAreStoredOncePerDistinctBlob)
{
	FString error;
	CBuildStateLog log;
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	ASSERT_TRUE(log.Append(MakeEntry(MakeStep(1u), 7u, 1u), &error)) << error.CStr();
	const uint64 afterFirst = std::filesystem::file_size(LogPath);
	ASSERT_TRUE(log.Append(MakeEntry(MakeStep(2u), 7u, 1u), &error)) << error.CStr();
	const uint64 afterSecond = std::filesystem::file_size(LogPath);
	ASSERT_TRUE(log.Append(MakeEntry(MakeStep(3u), 8u, 1u), &error)) << error.CStr();
	const uint64 afterThird = std::filesystem::file_size(LogPath);

	// The second entry shares the first one's blob: only its step record was written.
	EXPECT_LT(afterSecond - afterFirst, afterThird - afterSecond);
	EXPECT_EQ(log.GetStats().KeyBlobs, 2u);
	EXPECT_EQ(
		log.Find(MakeStep(2u), EBuildStateRead::WithKeyBlob).value_or(SBuildStateEntry()).KeyBlob,
		MakeKeyBlob("Texture", 7u));

	// An entry without a blob keeps its StaticKey as given.
	SBuildStateEntry bare = MakeEntry(MakeStep(4u), 9u, 1u);
	bare.KeyBlob.clear();
	bare.StaticKey = HashOf("given");
	ASSERT_TRUE(log.Append(bare, &error)) << error.CStr();
	const std::optional<SBuildStateEntry> found = log.Find(MakeStep(4u), EBuildStateRead::WithKeyBlob);
	ASSERT_TRUE(found.has_value());
	EXPECT_EQ(found->StaticKey, HashOf("given"));
	EXPECT_TRUE(found->KeyBlob.empty());
}

// The log's bytes are a format other processes and older builds read: a log of two steps (one with a
// KeyBlob and diagnostics, one without a blob) has exactly these bytes. Recorded before the record frames
// moved to Assets/RecordFrames.h (shared with the registry journal), so the move provably changed nothing.
TEST_F(BuildStateTest, ALogOfKnownStepsHasKnownBytes)
{
	FString error;
	CBuildStateLog log;
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	SBuildStateEntry first = MakeEntry(MakeStep(1u), 1u, 1u);
	first.Diagnostics = { "warning: the alpha channel is unused" };
	SBuildStateEntry second = MakeEntry(MakeStep(2u, "DataTable"), 2u, 2u);
	second.KeyBlob.clear();
	second.StaticKey = HashOf("given");
	second.Status = EBuildStatus::Failed;
	ASSERT_TRUE(log.Append(first, &error)) << error.CStr();
	ASSERT_TRUE(log.Append(second, &error)) << error.CStr();
	log.Close();

	// Format version 3 (M8, decision 25): each step record ends with its two locations, its source stamp (M6) and its
	// AnalyzeStamp (MakeEntry): version 2's 900 bytes, the header's version character changed and 8 bytes more per step.
	const std::vector<uint8> bytes = ReadBytes(LogPath);
	EXPECT_EQ(bytes.size(), 916u);
	EXPECT_EQ(hash::Xxh3_64(bytes), 0xCDB2678B6B9DA982ull);

	// Nothing else moved: without the stamps (each step record framed again) and under the version-2 header, these are
	// exactly version 2's known bytes.
	const std::vector<uint8> version2 = ToVersion2(bytes);
	EXPECT_EQ(version2.size(), 900u);
	EXPECT_EQ(hash::Xxh3_64(version2), 0x4AE32339FD4DE508ull);
}

// A crash in the middle of an append leaves a torn last record: the reader skips it (the step falls
// back to its previous record), and records appended after it are found.
TEST_F(BuildStateTest, ATornTailIsIgnoredAndLaterAppendsAreFound)
{
	FString error;
	const SBuildStateEntry v1 = MakeEntry(MakeStep(1u), 1u, 1u);
	const SBuildStateEntry v2 = MakeEntry(MakeStep(1u), 1u, 2u);
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
		ASSERT_TRUE(log.Append(v1, &error)) << error.CStr();
		ASSERT_TRUE(log.Append(v2, &error)) << error.CStr();
	}
	std::vector<uint8> bytes = ReadBytes(LogPath);
	bytes.resize(bytes.size() - 5u);
	ASSERT_TRUE(platform::WriteFileBytes(LogPath, bytes));

	CBuildStateLog log;
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	ExpectSameEntry(log.Find(MakeStep(1u)).value_or(SBuildStateEntry()), v1, false);
	EXPECT_EQ(log.GetStats().BadRanges, 1u);

	const SBuildStateEntry other = MakeEntry(MakeStep(2u), 2u, 1u);
	ASSERT_TRUE(log.Append(other, &error)) << error.CStr();
	log.Close();

	CBuildStateLog reopened;
	ASSERT_TRUE(reopened.Open(LogPath, &error)) << error.CStr();
	ExpectSameEntry(reopened.Find(MakeStep(1u)).value_or(SBuildStateEntry()), v1, false);
	ExpectSameEntry(
		reopened.Find(MakeStep(2u), EBuildStateRead::WithKeyBlob).value_or(SBuildStateEntry()), other, true);

	// The only record of a step torn away: a miss.
	bytes = ReadBytes(LogPath);
	reopened.Close();
	bytes.resize(bytes.size() - 1u);
	ASSERT_TRUE(platform::WriteFileBytes(LogPath, bytes));
	ASSERT_TRUE(reopened.Open(LogPath, &error)) << error.CStr();
	EXPECT_FALSE(reopened.Find(MakeStep(2u)).has_value());
	ExpectSameEntry(reopened.Find(MakeStep(1u)).value_or(SBuildStateEntry()), v1, false);
}

TEST_F(BuildStateTest, ARecordThatFailsItsChecksumIsSkipped)
{
	FString error;
	std::vector<SBuildStateEntry> entries;
	std::vector<uint64> ends;
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
		for (uint32 i = 1u; i <= 3u; ++i)
		{
			entries.push_back(MakeEntry(MakeStep(i), 1u, i));
			ASSERT_TRUE(log.Append(entries.back(), &error)) << error.CStr();
			ends.push_back(std::filesystem::file_size(LogPath));
		}
	}
	// A flipped bit in the middle of the second step's record: it may not be read, and it may not hide
	// the record after it.
	std::vector<uint8> bytes = ReadBytes(LogPath);
	bytes[static_cast<size_t>((ends[0] + ends[1]) / 2u)] ^= 0x20u;
	ASSERT_TRUE(platform::WriteFileBytes(LogPath, bytes));

	CBuildStateLog log;
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	ExpectSameEntry(log.Find(MakeStep(1u)).value_or(SBuildStateEntry()), entries[0], false);
	EXPECT_FALSE(log.Find(MakeStep(2u)).has_value());
	ExpectSameEntry(log.Find(MakeStep(3u)).value_or(SBuildStateEntry()), entries[2], false);
	EXPECT_EQ(log.GetStats().BadRanges, 1u);

	// A record of zeros where a power loss left the end of the file unwritten.
	log.Close();
	bytes = ReadBytes(LogPath);
	std::fill(bytes.begin() + static_cast<ptrdiff_t>(ends[1]), bytes.end(), uint8(0u));
	ASSERT_TRUE(platform::WriteFileBytes(LogPath, bytes));
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	EXPECT_FALSE(log.Find(MakeStep(3u)).has_value());
	ExpectSameEntry(log.Find(MakeStep(1u)).value_or(SBuildStateEntry()), entries[0], false);
}

TEST_F(BuildStateTest, CompactKeepsOnlyTheLatestRecordOfEachStep)
{
	FString error;
	CBuildStateLog log;
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	std::vector<SBuildStateEntry> latest;
	for (uint32 step = 1u; step <= 20u; ++step)
	{
		for (uint32 version = 1u; version <= 5u; ++version)
		{
			SBuildStateEntry entry = MakeEntry(MakeStep(step), version, version);   // a new blob per version
			ASSERT_TRUE(log.Append(entry, &error)) << error.CStr();
			if (version == 5u)
			{
				latest.push_back(std::move(entry));
			}
		}
	}
	// Garbage at the end too, as a torn append would leave.
	{
		platform::CAppendFile garbage;
		ASSERT_TRUE(garbage.Open(LogPath));
		const uint8 junk[] = { 0xFEu, 0x42u, 0x53u, 0xA7u, 0xFFu, 0xFFu, 0x00u };
		ASSERT_TRUE(garbage.Append(junk));
	}
	log.Close();
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	const uint64 before = std::filesystem::file_size(LogPath);
	const SBuildStateLogStats statsBefore = log.GetStats();
	EXPECT_EQ(statsBefore.Records, 100u + 5u);   // step records, and the 5 distinct blobs
	EXPECT_EQ(statsBefore.BadRanges, 1u);

	ASSERT_TRUE(log.Compact(&error)) << error.CStr();
	const uint64 after = std::filesystem::file_size(LogPath);
	EXPECT_LT(after, before / 3u);
	EXPECT_EQ(before - after, statsBefore.DeadBytes);
	const SBuildStateLogStats statsAfter = log.GetStats();
	EXPECT_EQ(statsAfter.Steps, 20u);
	EXPECT_EQ(statsAfter.KeyBlobs, 1u);   // every latest entry has settings 5
	EXPECT_EQ(statsAfter.DeadBytes, 0u);
	EXPECT_EQ(statsAfter.BadRanges, 0u);
	for (const SBuildStateEntry& entry : latest)
	{
		ExpectSameEntry(log.Find(entry.Step, EBuildStateRead::WithKeyBlob).value_or(SBuildStateEntry()), entry, true);
	}

	// Appends go on after the compacted records, and everything survives a reopen.
	const SBuildStateEntry more = MakeEntry(MakeStep(99u), 6u, 1u);
	ASSERT_TRUE(log.Append(more, &error)) << error.CStr();
	log.Close();
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	ExpectSameEntry(log.Find(MakeStep(99u), EBuildStateRead::WithKeyBlob).value_or(SBuildStateEntry()), more, true);
	ExpectSameEntry(log.Find(MakeStep(7u)).value_or(SBuildStateEntry()), latest[6], false);
	EXPECT_EQ(log.GetStats().Steps, 21u);
}

TEST_F(BuildStateTest, AFileOfAnotherKindIsStartedAnew)
{
	ASSERT_TRUE(platform::WriteFileText(LogPath, "not a build state log at all"));
	FString error;
	CBuildStateLog log;
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	EXPECT_EQ(std::filesystem::file_size(LogPath), 8u);
	EXPECT_FALSE(log.Find(MakeStep(1u)).has_value());
	ASSERT_TRUE(log.Append(MakeEntry(MakeStep(1u), 1u, 1u), &error)) << error.CStr();
	EXPECT_TRUE(log.Find(MakeStep(1u)).has_value());
}

// M6 bumped the format to version 2 (locations and the source stamp, decision 36): a version-1 log - what a pre-M6 test
// or tool left - is rebuildable state of another revision, started anew without a warning, and none of its records is
// ever read.
TEST_F(BuildStateTest, ALogOfVersionOneIsStartedAnewAndNoneOfItsRecordsIsRead)
{
	FString error;
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
		ASSERT_TRUE(log.Append(MakeEntry(MakeStep(1u), 1u, 1u), &error)) << error.CStr();
	}
	// The same records under the version-1 header.
	std::vector<uint8> bytes = ReadBytes(LogPath);
	ASSERT_GT(bytes.size(), 8u);
	ASSERT_EQ(bytes[7], '3');
	bytes[7] = '1';
	ASSERT_TRUE(platform::WriteFileBytes(LogPath, bytes));

	EXPECT_FALSE(CBuildStateLog::ReadKeys(LogPath, &error).has_value()) << "a reader takes no other version's records";
	EXPECT_FALSE(CBuildStateLog::ReadEntries(LogPath, [] (const SBuildStateEntry&) { ADD_FAILURE() << "visited"; }));
	CBuildStateLog log;
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	EXPECT_EQ(std::filesystem::file_size(LogPath), 8u);
	EXPECT_FALSE(log.Find(MakeStep(1u)).has_value());
	const std::vector<uint8> header = ReadBytes(LogPath);
	EXPECT_EQ(FStringView(reinterpret_cast<const char*>(header.data()), header.size()), FStringView("FRTBSLG3"));
}

// M8 bumped the format to version 3 (the AnalyzeStamp, decision 25: a version-2 reader refuses any byte after the source
// stamp, so the stamp could not ride along), and still reads an M6 or M7 host's version-2 log: ReadKeys gives the keys of
// its latest records (ddc gc keeps their values), ReadEntries those entries with AnalyzeStamp 0, neither writing it; a
// record under the version-2 header that goes on past its source stamp is none, as version 2's own readers took it. The
// owner's Open rewrites the log in version 3 with each step's latest record and the blobs those name - byte for byte the
// log a version-3 host compacts those entries, stamp 0, to - so only the steps whose fast path needs the stamp go to a
// worker on the first start after M8.
TEST_F(BuildStateTest, AVersionTwoLogIsReadWithoutStampsAndItsOwnerRewritesItInVersionThree)
{
	FString error;
	const SBuildStateEntry first = MakeEntry(MakeStep(1u), 1u, 1u);
	const SBuildStateEntry superseded = MakeEntry(MakeStep(2u), 2u, 1u);
	const SBuildStateEntry second = MakeEntry(MakeStep(2u), 3u, 2u);
	const SBuildStateEntry third = MakeEntry(MakeStep(3u), 1u, 3u);   // first's KeyBlob
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
		for (const SBuildStateEntry* entry : { &first, &superseded, &second, &third })
		{
			ASSERT_TRUE(log.Append(*entry, &error)) << error.CStr();
		}
	}
	const std::vector<uint8> version3 = ReadBytes(LogPath);
	const std::vector<uint8> version2 = ToVersion2(version3);
	ASSERT_FALSE(version2.empty());
	std::vector<SBuildStateEntry> expected = { first, second, third };
	for (SBuildStateEntry& entry : expected)
	{
		entry.AnalyzeStamp = 0u;   // unknown: version 2 has no stamp
	}

	// Version-3 step records under the version-2 header: a header this revision reads, no record of it.
	std::vector<uint8> mislabelled = version3;
	mislabelled[7] = '2';
	ASSERT_TRUE(platform::WriteFileBytes(LogPath, mislabelled));
	const std::optional<std::vector<hash::SContentHash>> none = CBuildStateLog::ReadKeys(LogPath, &error);
	ASSERT_TRUE(none.has_value()) << error.CStr();
	EXPECT_TRUE(none->empty()) << "a version-2 step record ends at its source stamp";
	EXPECT_TRUE(
		CBuildStateLog::ReadEntries(LogPath, [] (const SBuildStateEntry&) { ADD_FAILURE() << "visited"; }, &error))
		<< error.CStr();

	// Read-only readers of the version-2 log: its latest records, with no stamp.
	ASSERT_TRUE(platform::WriteFileBytes(LogPath, version2));
	const std::optional<std::vector<hash::SContentHash>> keys = CBuildStateLog::ReadKeys(LogPath, &error);
	ASSERT_TRUE(keys.has_value()) << error.CStr();
	std::vector<hash::SContentHash> expectedKeys = { first.Key, second.Key, third.Key };
	std::sort(expectedKeys.begin(), expectedKeys.end());
	EXPECT_EQ(*keys, expectedKeys) << "ddc gc keeps what a version-2 log names";
	for (const EBuildStateRead read : { EBuildStateRead::WithoutKeyBlob, EBuildStateRead::WithKeyBlob })
	{
		SCOPED_TRACE(read == EBuildStateRead::WithKeyBlob ? "with KeyBlobs" : "without KeyBlobs");
		std::vector<SBuildStateEntry> entries;
		ASSERT_TRUE(CBuildStateLog::ReadEntries(
			LogPath, [&entries] (const SBuildStateEntry& Entry) { entries.push_back(Entry); }, &error, read))
			<< error.CStr();
		ASSERT_EQ(entries.size(), expected.size());
		for (size_t i = 0u; i < entries.size(); ++i)
		{
			ExpectSameEntry(entries[i], expected[i], read == EBuildStateRead::WithKeyBlob);
		}
	}
	EXPECT_EQ(ReadBytes(LogPath), version2) << "read, never written";

	// Its owner: the log rewritten in version 3, each step's latest record kept with stamp 0, its blob with it.
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
		for (const SBuildStateEntry& entry : expected)
		{
			ExpectSameEntry(
				log.Find(entry.Step, EBuildStateRead::WithKeyBlob).value_or(SBuildStateEntry()), entry, true);
		}
		const SBuildStateLogStats stats = log.GetStats();
		EXPECT_EQ(stats.Steps, 3u);
		EXPECT_EQ(stats.KeyBlobs, 2u) << "first's and third's are one blob; the superseded record's is gone";
		EXPECT_EQ(stats.BadRanges, 0u);
		EXPECT_EQ(stats.DeadBytes, 0u);
	}
	const std::vector<uint8> rewritten = ReadBytes(LogPath);
	ASSERT_GT(rewritten.size(), 8u);
	EXPECT_EQ(FStringView(reinterpret_cast<const char*>(rewritten.data()), 8u), FStringView("FRTBSLG3"));
	const std::filesystem::path otherPath = Dir / "Other.log";
	{
		CBuildStateLog other;
		ASSERT_TRUE(other.Open(otherPath, &error)) << error.CStr();
		for (const SBuildStateEntry& entry : expected)
		{
			ASSERT_TRUE(other.Append(entry, &error)) << error.CStr();
		}
		ASSERT_TRUE(other.Compact(&error)) << error.CStr();
	}
	EXPECT_EQ(rewritten, ReadBytes(otherPath)) << "version 3's bytes of those entries";
}

// M8 (decision 25): every entry carries the AnalyzeStamp it was built for - all 64 bits, and 0 (unknown) as 0 - through
// an append, the index load of a reopen, Compact and ReadEntries, which on request gives each entry its KeyBlob from the
// same read (the build service's fast path for a settings-bearing step keys with it). From version 3 a step record may
// grow at its end: one that a later revision lengthened is read with every field this revision knows and kept whole by
// Compact, while one cut short of its stamp is no record of this version (a miss).
TEST_F(BuildStateTest, TheAnalyzeStampRoundTripsAndAStepRecordMayGrowAtItsEnd)
{
	FString error;
	SBuildStateEntry zero = MakeEntry(MakeStep(1u), 1u, 1u);
	zero.AnalyzeStamp = 0u;
	SBuildStateEntry high = MakeEntry(MakeStep(2u), 2u, 1u);
	high.AnalyzeStamp = ~0ull;
	SBuildStateEntry mixed = MakeEntry(MakeStep(3u), 3u, 1u);
	mixed.AnalyzeStamp = 0x0102030405060708ull;
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
		for (const SBuildStateEntry* entry : { &zero, &high, &mixed })
		{
			ASSERT_TRUE(log.Append(*entry, &error)) << error.CStr();
		}
		ExpectSameEntry(log.Find(MakeStep(3u), EBuildStateRead::WithKeyBlob).value_or(SBuildStateEntry()), mixed, true);
	}
	const auto expectAll = [&] (CBuildStateLog& Log)
	{
		ExpectSameEntry(Log.Find(MakeStep(1u)).value_or(SBuildStateEntry()), zero, false);
		ExpectSameEntry(Log.Find(MakeStep(2u)).value_or(SBuildStateEntry()), high, false);
		ExpectSameEntry(Log.Find(MakeStep(3u), EBuildStateRead::WithKeyBlob).value_or(SBuildStateEntry()), mixed, true);
	};
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
		ASSERT_TRUE(log.LoadIndex(&error)) << error.CStr();
		expectAll(log);
		ASSERT_TRUE(log.Compact(&error)) << error.CStr();
		expectAll(log);
	}
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
		expectAll(log);
	}
	std::vector<SBuildStateEntry> read;
	ASSERT_TRUE(CBuildStateLog::ReadEntries(
		LogPath, [&read] (const SBuildStateEntry& Entry) { read.push_back(Entry); }, &error))
		<< error.CStr();
	ASSERT_EQ(read.size(), 3u);
	ExpectSameEntry(read[0], zero, false);
	ExpectSameEntry(read[1], high, false);
	ExpectSameEntry(read[2], mixed, false);
	read.clear();
	ASSERT_TRUE(CBuildStateLog::ReadEntries(
		LogPath, [&read] (const SBuildStateEntry& Entry) { read.push_back(Entry); }, &error,
		EBuildStateRead::WithKeyBlob))
		<< error.CStr();
	ASSERT_EQ(read.size(), 3u);
	ExpectSameEntry(read[0], zero, true);
	ExpectSameEntry(read[1], high, true);
	ExpectSameEntry(read[2], mixed, true);

	// The last step record (mixed's) as a later revision would write it, with a field after the stamp, and then cut short
	// of the stamp's last byte, each framed and checksummed as a writer frames it.
	const std::vector<uint8> bytes = ReadBytes(LogPath);
	size_t lastStep = 0u;
	for (size_t offset = 8u; offset < bytes.size();)
	{
		const std::optional<record_frames::SFrame> frame = record_frames::ReadFrame(bytes, offset);
		ASSERT_TRUE(frame.has_value()) << "at " << offset;
		if (frame->Kind == 1u)
		{
			lastStep = offset;
		}
		offset += frame->Size;
	}
	const std::optional<record_frames::SFrame> last = record_frames::ReadFrame(bytes, lastStep);
	ASSERT_TRUE(last.has_value());
	const std::vector<uint8> payload(last->Payload.begin(), last->Payload.end());
	const auto rewrite = [&] (std::span<const uint8> Payload)
	{
		std::vector<uint8> out(bytes.begin(), bytes.begin() + static_cast<ptrdiff_t>(lastStep));
		record_frames::AppendFrame(out, 1u, Payload);
		ASSERT_TRUE(platform::WriteFileBytes(LogPath, out));
	};

	std::vector<uint8> longer = payload;
	const uint8 later[] = { 0x05u, 'l', 'a', 't', 'e', 'r' };
	longer.insert(longer.end(), std::begin(later), std::end(later));
	rewrite(longer);
	const std::vector<uint8> lengthened = ReadBytes(LogPath);   // a compacted log, the last record lengthened
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
		ExpectSameEntry(log.Find(MakeStep(3u), EBuildStateRead::WithKeyBlob).value_or(SBuildStateEntry()), mixed, true);
		EXPECT_EQ(log.GetStats().BadRanges, 0u);
		ASSERT_TRUE(log.Compact(&error)) << error.CStr();
	}
	EXPECT_EQ(ReadBytes(LogPath), lengthened)
		<< "Compact copies each latest record whole: the later revision's field stays";

	const std::vector<uint8> shorter(payload.begin(), payload.end() - 1);
	rewrite(shorter);
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
		EXPECT_FALSE(log.Find(MakeStep(3u)).has_value()) << "a version-3 step record without its stamp is not read";
		ExpectSameEntry(log.Find(MakeStep(2u)).value_or(SBuildStateEntry()), high, false);
	}
}

// M9a (decision 12): a step record's optional lists after its AnalyzeStamp - its values' names (a Translate step's) and the
// stats its File inputs were hashed at - round-trip through appends, the index load, Compact and ReadEntries; a record
// whose lists are both empty ends at its stamp as an M8 host wrote it (so an M8 host's records and this revision's for
// every other step are the same bytes), and an M8 host's record reads with both lists empty. (Seen failing with the
// fields' encoding removed: the lists read back empty.)
TEST_F(BuildStateTest, ValueNamesAndFileStampsRoundTripAndARecordWithoutThemEndsAtItsStamp)
{
	FString error;
	SBuildStateEntry plain = MakeEntry(MakeStep(1u), 1u, 1u);
	SBuildStateEntry translate = MakeEntry(MakeStep(2u, "Translate:Model.Gltf"), 2u, 1u);
	translate.ValueNames = { FString("Header"), FString("Дані 数据") };
	SBuildFileStamp stamp;
	stamp.Name = "/Project/Моделі/Корабель.bin";
	stamp.Size = 123456789012ull;
	stamp.LastWriteTime = -9876543210ll;   // a negative file time round-trips too
	for (uint32 i = 0u; i < sizeof(stamp.Identity.Bytes); ++i)
	{
		stamp.Identity.Bytes[i] = static_cast<uint8>(0xA0u + i);
	}
	translate.FileStamps = { stamp, SBuildFileStamp { FString("/Project/b.bin"), 0u, 0, {} } };
	const auto expectBoth = [&] (const SBuildStateEntry& Plain, const SBuildStateEntry& Translate)
	{
		ExpectSameEntry(Plain, plain, false);
		EXPECT_TRUE(Plain.ValueNames.empty());
		EXPECT_TRUE(Plain.FileStamps.empty());
		ExpectSameEntry(Translate, translate, false);
		EXPECT_EQ(Translate.ValueNames, translate.ValueNames);
		EXPECT_TRUE(Translate.FileStamps == translate.FileStamps);
	};
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
		ASSERT_TRUE(log.Append(plain, &error)) << error.CStr();
		ASSERT_TRUE(log.Append(translate, &error)) << error.CStr();
		expectBoth(
			log.Find(MakeStep(1u)).value_or(SBuildStateEntry()),
			log.Find(MakeStep(2u, "Translate:Model.Gltf")).value_or(SBuildStateEntry()));
	}
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
		ASSERT_TRUE(log.LoadIndex(&error)) << error.CStr();
		expectBoth(
			log.Find(MakeStep(1u)).value_or(SBuildStateEntry()),
			log.Find(MakeStep(2u, "Translate:Model.Gltf")).value_or(SBuildStateEntry()));
		ASSERT_TRUE(log.Compact(&error)) << error.CStr();
		expectBoth(
			log.Find(MakeStep(1u)).value_or(SBuildStateEntry()),
			log.Find(MakeStep(2u, "Translate:Model.Gltf")).value_or(SBuildStateEntry()));
	}
	std::vector<SBuildStateEntry> read;
	ASSERT_TRUE(CBuildStateLog::ReadEntries(
		LogPath, [&read] (const SBuildStateEntry& Entry) { read.push_back(Entry); }, &error))
		<< error.CStr();
	ASSERT_EQ(read.size(), 2u);
	expectBoth(read[0], read[1]);

	// The plain step's record ends with its stamp's 8 bytes; the Translate step's goes on with its lists. Cut back to its
	// stamp, as an M8 host writes the record, it reads with both lists empty and every other field as it was.
	const std::vector<uint8> bytes = ReadBytes(LogPath);
	std::vector<std::pair<size_t, std::vector<uint8>>> steps;
	for (size_t offset = 8u; offset < bytes.size();)
	{
		const std::optional<record_frames::SFrame> frame = record_frames::ReadFrame(bytes, offset);
		ASSERT_TRUE(frame.has_value()) << "at " << offset;
		if (frame->Kind == 1u)
		{
			steps.emplace_back(offset, std::vector<uint8>(frame->Payload.begin(), frame->Payload.end()));
		}
		offset += frame->Size;
	}
	ASSERT_EQ(steps.size(), 2u);
	const auto endsWithStamp = [] (std::span<const uint8> Payload, uint64 Stamp)
	{
		uint64 last = 0u;
		for (uint32 i = 0u; i < 8u; ++i)
		{
			last |= static_cast<uint64>(Payload[Payload.size() - 8u + i]) << (8u * i);
		}
		return last == Stamp;
	};
	EXPECT_TRUE(endsWithStamp(steps[0].second, plain.AnalyzeStamp)) << "no list written for a step without them";
	EXPECT_FALSE(endsWithStamp(steps[1].second, translate.AnalyzeStamp));
	std::vector<uint8> stampOnly;
	for (size_t size = 8u; size <= steps[1].second.size(); ++size)
	{
		if (endsWithStamp(std::span<const uint8>(steps[1].second).first(size), translate.AnalyzeStamp))
		{
			stampOnly.assign(steps[1].second.begin(), steps[1].second.begin() + static_cast<ptrdiff_t>(size));
			break;
		}
	}
	ASSERT_FALSE(stampOnly.empty());
	std::vector<uint8> out(bytes.begin(), bytes.begin() + static_cast<ptrdiff_t>(steps[1].first));
	record_frames::AppendFrame(out, 1u, stampOnly);
	ASSERT_TRUE(platform::WriteFileBytes(LogPath, out));
	CBuildStateLog log;
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	const SBuildStateEntry cut = log.Find(MakeStep(2u, "Translate:Model.Gltf")).value_or(SBuildStateEntry());
	ExpectSameEntry(cut, translate, false);
	EXPECT_TRUE(cut.ValueNames.empty() && cut.FileStamps.empty()) << "an M8 host's record: no lists";
}

// ReadEntries, for a read-only or guest run (M6): every step's latest record with its locations and source stamp, in
// step order, read while the owner holds the log and appends, and nothing written; a missing or foreign file is refused
// and left as it is.
TEST_F(BuildStateTest, ReadEntriesGivesTheLatestRecordsWithoutWritingTheLog)
{
	FString error;
	CBuildStateLog owner;
	ASSERT_TRUE(owner.Open(LogPath, &error)) << error.CStr();
	const SBuildStateEntry first = MakeEntry(MakeStep(2u), 1u, 1u);
	const SBuildStateEntry second = MakeEntry(MakeStep(1u), 2u, 2u);
	const SBuildStateEntry newer = MakeEntry(MakeStep(2u), 3u, 3u);
	ASSERT_TRUE(owner.Append(first, &error)) << error.CStr();
	ASSERT_TRUE(owner.Append(second, &error)) << error.CStr();
	ASSERT_TRUE(owner.Append(newer, &error)) << error.CStr();
	const std::optional<platform::SFileStat> before = platform::Stat(LogPath);
	ASSERT_TRUE(before.has_value());

	std::vector<SBuildStateEntry> read;
	ASSERT_TRUE(CBuildStateLog::ReadEntries(
		LogPath, [&read] (const SBuildStateEntry& Entry) { read.push_back(Entry); }, &error))
		<< error.CStr();
	ASSERT_EQ(read.size(), 2u);
	ExpectSameEntry(read[0], second, false);   // step order: ...0001 before ...0002
	ExpectSameEntry(read[1], newer, false);
	const std::optional<platform::SFileStat> after = platform::Stat(LogPath);
	ASSERT_TRUE(after.has_value());
	EXPECT_EQ(after->Size, before->Size);
	EXPECT_EQ(after->LastWriteTime, before->LastWriteTime);
	owner.Close();

	const std::filesystem::path missing = GetBuildStatePath(Dir / "Elsewhere");
	EXPECT_FALSE(CBuildStateLog::ReadEntries(missing, [] (const SBuildStateEntry&) { ADD_FAILURE() << "visited"; }));
	EXPECT_FALSE(platform::Stat(missing.parent_path()).has_value());
	const std::filesystem::path foreign = Dir / "Foreign.log";
	ASSERT_TRUE(platform::WriteFileText(foreign, "not a build state log at all"));
	error.Clear();
	EXPECT_FALSE(
		CBuildStateLog::ReadEntries(foreign, [] (const SBuildStateEntry&) { ADD_FAILURE() << "visited"; }, &error));
	EXPECT_TRUE(error.Contains("not a build state log")) << error.CStr();
	EXPECT_EQ(platform::ReadFileText(foreign), FString("not a build state log at all"));
}

// ReadKeys, for ddc gc reading the logs of other projects: the keys CollectKeys gives, read while the
// owner still holds its log open and appends to it, and nothing written - a missing file stays missing and
// a foreign one stays as it is, where Open would start both anew.
TEST_F(BuildStateTest, ReadKeysReadsAnotherProcesssLogWithoutWritingIt)
{
	FString error;
	CBuildStateLog owner;
	ASSERT_TRUE(owner.Open(LogPath, &error)) << error.CStr();
	const SBuildStateEntry first = MakeEntry(MakeStep(1u), 1u, 1u);
	const SBuildStateEntry second = MakeEntry(MakeStep(2u), 2u, 1u);
	const SBuildStateEntry newer = MakeEntry(MakeStep(1u), 3u, 2u);
	ASSERT_TRUE(owner.Append(first, &error)) << error.CStr();
	ASSERT_TRUE(owner.Append(second, &error)) << error.CStr();
	ASSERT_TRUE(owner.Append(newer, &error)) << error.CStr();

	const std::optional<platform::SFileStat> before = platform::Stat(LogPath);
	ASSERT_TRUE(before.has_value());
	const std::optional<std::vector<hash::SContentHash>> keys = CBuildStateLog::ReadKeys(LogPath, &error);
	ASSERT_TRUE(keys.has_value()) << error.CStr();
	EXPECT_EQ(*keys, owner.CollectKeys());   // the latest record of each step: newer's key, not first's
	EXPECT_EQ(keys->size(), 2u);
	EXPECT_EQ(std::count(keys->begin(), keys->end(), first.Key), 0);
	const std::optional<platform::SFileStat> after = platform::Stat(LogPath);
	ASSERT_TRUE(after.has_value());
	EXPECT_EQ(after->Size, before->Size);
	EXPECT_EQ(after->LastWriteTime, before->LastWriteTime);
	// The owner goes on appending: nothing of the read is in its way.
	ASSERT_TRUE(owner.Append(MakeEntry(MakeStep(3u), 4u, 1u), &error)) << error.CStr();
	EXPECT_EQ(CBuildStateLog::ReadKeys(LogPath)->size(), 3u);
	owner.Close();

	const std::filesystem::path missing = GetBuildStatePath(Dir / "Elsewhere");
	EXPECT_FALSE(CBuildStateLog::ReadKeys(missing, &error).has_value());
	EXPECT_FALSE(platform::Stat(missing).has_value());
	EXPECT_FALSE(platform::Stat(missing.parent_path()).has_value());

	const std::filesystem::path foreign = Dir / "Foreign.log";
	ASSERT_TRUE(platform::WriteFileText(foreign, "not a build state log at all"));
	error.Clear();
	EXPECT_FALSE(CBuildStateLog::ReadKeys(foreign, &error).has_value());
	EXPECT_TRUE(error.Contains("not a build state log")) << error.CStr();
	EXPECT_EQ(platform::ReadFileText(foreign), FString("not a build state log at all"));
}

// A reader takes a record past 16 MiB for garbage, so Append never writes one: a step whose
// diagnostics run past it keeps its first lines and a note of how many went - and stays a hit, here
// and after a reopen - while a KeyBlob or discovered inputs that large are refused with nothing
// written, the step's earlier record still found.
TEST_F(BuildStateTest, AStepTooLargeForARecordKeepsItsFirstDiagnosticsOrIsRefused)
{
	FString error;
	CBuildStateLog log;
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();

	SBuildStateEntry chatty = MakeEntry(MakeStep(1u), 1u, 1u);
	const FString megabyte = FString::Repeat("x", 1024u * 1024u);
	chatty.Diagnostics.assign(20u, megabyte);   // 20 MiB of log
	chatty.Diagnostics[0] = "error: the first line says what went wrong";
	ASSERT_TRUE(log.Append(chatty, &error)) << error.CStr();

	const auto expectFirstLines = [&] (const std::optional<SBuildStateEntry>& Found)
	{
		ASSERT_TRUE(Found.has_value());
		EXPECT_EQ(Found->Key, chatty.Key);
		ASSERT_GE(Found->Diagnostics.size(), 3u);
		EXPECT_LT(Found->Diagnostics.size(), chatty.Diagnostics.size());
		EXPECT_EQ(Found->Diagnostics.front(), chatty.Diagnostics.front());
		for (size_t i = 1u; i + 1u < Found->Diagnostics.size(); ++i)
		{
			EXPECT_EQ(Found->Diagnostics[i].Len(), megabyte.Len()) << "line " << i;
		}
		const size_t leftOut = chatty.Diagnostics.size() - (Found->Diagnostics.size() - 1u);
		EXPECT_TRUE(
			Found->Diagnostics.back().StartsWith(FString::Format("... {} more diagnostic lines left out", leftOut)))
			<< Found->Diagnostics.back().CStr();
	};
	expectFirstLines(log.Find(MakeStep(1u)));
	log.Close();
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	expectFirstLines(log.Find(MakeStep(1u)));
	EXPECT_EQ(log.GetStats().BadRanges, 0u);

	// A KeyBlob no record can hold: refused, nothing written, the step's last record still the one found.
	const SBuildStateEntry before = MakeEntry(MakeStep(2u), 2u, 1u);
	ASSERT_TRUE(log.Append(before, &error)) << error.CStr();
	const uint64 size = std::filesystem::file_size(LogPath);
	SBuildStateEntry hugeBlob = MakeEntry(MakeStep(2u), 2u, 2u);
	hugeBlob.KeyBlob.assign(17u * 1024u * 1024u, uint8(0x5Au));
	error.Clear();
	EXPECT_FALSE(log.Append(hugeBlob, &error));
	EXPECT_TRUE(error.Contains("KeyBlob")) << error.CStr();

	// Discovered inputs no record can hold: refused the same way.
	SBuildStateEntry manyInputs = MakeEntry(MakeStep(2u), 2u, 3u);
	for (uint32 i = 0u; i < 17u; ++i)
	{
		manyInputs.Inputs.push_back(
			SDdcInput { "File", FString::Format("/Project/{}/", i) + megabyte, HashOf("input"), 1u });
	}
	error.Clear();
	EXPECT_FALSE(log.Append(manyInputs, &error));
	EXPECT_TRUE(error.Contains("discovered inputs")) << error.CStr();

	EXPECT_EQ(std::filesystem::file_size(LogPath), size);
	ExpectSameEntry(log.Find(MakeStep(2u)).value_or(SBuildStateEntry()), before, false);
	log.Close();
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	ExpectSameEntry(log.Find(MakeStep(2u)).value_or(SBuildStateEntry()), before, false);
	EXPECT_EQ(log.GetStats().BadRanges, 0u);
}

// The design's budgets (§7.4): the index of 100k steps loads in at most 50 ms, an append takes at
// most 20 us. Timings mean something in optimized builds only; Debug runs a smaller log and checks
// correctness alone. The measurements are always recorded (RecordProperty). `FRT.bat verify` runs this
// inside the whole suite, on whatever else the machine is doing, where a load of 36 ms has been seen
// against some 20 ms alone: so the test fails on a clear regression - twice a budget - and holds the
// exact budgets only with FRT_PERF_STRICT=1 (run it alone on a quiet machine); FRT_PERF_JUDGE=0 judges neither
// (BenchmarkBudget.h).
TEST_F(BuildStateTest, IndexLoadAndAppendStayWithinTheirBudgets)
{
	constexpr bool bOptimized = !FRT_BUILD_DEBUG;
	const bool bStrict = bench::IsPerfStrict();
	const double slack = bStrict ? 1.0 : 2.0;
	const uint32 count = bOptimized ? 100'000u : 20'000u;

	// Ten shared KeyBlobs, as steps of one builder and preset share theirs.
	std::vector<std::vector<uint8>> blobs;
	for (uint32 i = 0u; i < 10u; ++i)
	{
		blobs.push_back(MakeKeyBlob("Texture", i));
	}
	std::vector<SBuildStateEntry> entries(count);
	for (uint32 i = 0u; i < count; ++i)
	{
		SBuildStateEntry& entry = entries[i];
		entry.Step = SBuildStepId { FString::Format("{:032x}", i * 2654435761u), "Texture", FString(), "D3D12" };
		entry.KeyBlob = blobs[i % blobs.size()];
		entry.Inputs = {
			SDdcInput {
				"File", FString::Format("/Project/Textures/T_{}.png", i), HashOf(FString::Format("{}", i)), i
			}
		};
		entry.Key = HashOf(FString::Format("key {}", i));
	}

	FString error;
	CBuildStateLog log;
	ASSERT_TRUE(log.Open(LogPath, &error)) << error.CStr();
	ASSERT_TRUE(log.LoadIndex(&error)) << error.CStr();
	const uint64 start = platform::ReadTimestamp();
	for (const SBuildStateEntry& entry : entries)
	{
		ASSERT_TRUE(log.Append(entry, &error)) << error.CStr();
	}
	const double appendUs = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start) * 1000.0 / count;
	log.Close();

	// The best of three loads: the first may pay for reading the file into the OS cache.
	double loadMs = 1e9;
	for (uint32 attempt = 0u; attempt < 3u; ++attempt)
	{
		CBuildStateLog reopened;
		ASSERT_TRUE(reopened.Open(LogPath, &error)) << error.CStr();
		ASSERT_TRUE(reopened.LoadIndex(&error)) << error.CStr();
		const SBuildStateLogStats stats = reopened.GetStats();
		EXPECT_EQ(stats.Steps, count);
		EXPECT_EQ(stats.KeyBlobs, 10u);
		loadMs = (std::min)(loadMs, stats.IndexLoadMs);
		if (attempt == 0u)
		{
			ExpectSameEntry(
				reopened.Find(entries[count / 2u].Step, EBuildStateRead::WithKeyBlob).value_or(SBuildStateEntry()),
				entries[count / 2u], true);
		}
	}
	RecordProperty("Records", static_cast<int>(count));
	RecordProperty("AppendMicroseconds", FString::Format("{:.2f}", appendUs).CStr());
	RecordProperty("IndexLoadMilliseconds", FString::Format("{:.2f}", loadMs).CStr());
	RecordProperty("FileBytes", static_cast<int>(std::filesystem::file_size(LogPath)));
	if constexpr (bOptimized)
	{
		if (bench::IsPerfJudged())
		{
			EXPECT_LE(appendUs, 20.0 * slack) << (bStrict ? "the budget" : "twice the budget");
			EXPECT_LE(loadMs, 50.0 * slack) << (bStrict ? "the budget" : "twice the budget");
		}
	}
}


// ---------------- The journal ----------------

TEST_F(BuildStateTest, AStepThatBeganAndNeverEndedIsReportedCrashed)
{
	FString error;
	{
		CBuildJournal journal;
		ASSERT_TRUE(journal.Open(JournalPath, &error)) << error.CStr();
		EXPECT_TRUE(journal.GetCrashedSteps().empty());
		ASSERT_TRUE(journal.BeginStep(MakeStep(1u), &error)) << error.CStr();
		ASSERT_TRUE(journal.EndStep(MakeStep(1u), EBuildStatus::Ok, &error)) << error.CStr();
		ASSERT_TRUE(journal.BeginStep(MakeStep(2u), &error)) << error.CStr();
		ASSERT_TRUE(journal.EndStep(MakeStep(2u), EBuildStatus::Failed, &error)) << error.CStr();
		ASSERT_TRUE(journal.BeginStep(MakeStep(3u), &error)) << error.CStr();
		// ... and the process dies here: no E for step 3.
	}
	const FString text = platform::ReadFileText(JournalPath).value_or("");
	EXPECT_TRUE(text.StartsWith(FString("B ") + MakeStep(1u).ToString() + " ")) << text.CStr();
	EXPECT_TRUE(text.Contains(FString("E ") + MakeStep(2u).ToString() + " Failed\n")) << text.CStr();

	CBuildJournal journal;
	ASSERT_TRUE(journal.Open(JournalPath, &error)) << error.CStr();
	EXPECT_EQ(journal.GetCrashedSteps(), std::vector<SBuildStepId> { MakeStep(3u) });
	EXPECT_TRUE(journal.IsCrashed(MakeStep(3u)));
	EXPECT_FALSE(journal.IsCrashed(MakeStep(1u)));

	// The journal now holds only step 3's B line: it never grows past the steps in flight.
	const FString kept = platform::ReadFileText(JournalPath).value_or("");
	EXPECT_TRUE(kept.StartsWith(FString("B ") + MakeStep(3u).ToString() + " ")) << kept.CStr();
	EXPECT_EQ(kept.Lines().Collect<std::vector<FStringView>>().size(), 1u) << kept.CStr();
}

TEST_F(BuildStateTest, ACrashedStepStaysCrashedUntilRetriedOrEnded)
{
	FString error;
	{
		CBuildJournal journal;
		ASSERT_TRUE(journal.Open(JournalPath, &error)) << error.CStr();
		ASSERT_TRUE(journal.BeginStep(MakeStep(1u), &error));
		ASSERT_TRUE(journal.BeginStep(MakeStep(2u), &error));
	}
	for (uint32 restart = 0u; restart < 2u; ++restart)
	{
		CBuildJournal journal;
		ASSERT_TRUE(journal.Open(JournalPath, &error)) << error.CStr();
		EXPECT_EQ(journal.GetCrashedSteps(), (std::vector<SBuildStepId> { MakeStep(1u), MakeStep(2u) }))
			<< "restart " << restart;
	}
	{
		CBuildJournal journal;
		ASSERT_TRUE(journal.Open(JournalPath, &error)) << error.CStr();
		ASSERT_TRUE(journal.Retry(MakeStep(1u), &error)) << error.CStr();
		EXPECT_FALSE(journal.IsCrashed(MakeStep(1u)));
		EXPECT_TRUE(journal.IsCrashed(MakeStep(2u)));
	}
	{
		CBuildJournal journal;
		ASSERT_TRUE(journal.Open(JournalPath, &error)) << error.CStr();
		EXPECT_EQ(journal.GetCrashedSteps(), std::vector<SBuildStepId> { MakeStep(2u) });
		// Its source changed and it built to its end: no longer crashed either.
		ASSERT_TRUE(journal.BeginStep(MakeStep(2u), &error));
		ASSERT_TRUE(journal.EndStep(MakeStep(2u), EBuildStatus::Ok, &error));
		EXPECT_FALSE(journal.IsCrashed(MakeStep(2u)));
	}
	CBuildJournal journal;
	ASSERT_TRUE(journal.Open(JournalPath, &error)) << error.CStr();
	EXPECT_TRUE(journal.GetCrashedSteps().empty());
	EXPECT_EQ(std::filesystem::file_size(JournalPath), 0u);
}

TEST_F(BuildStateTest, ATornJournalLineIsIgnored)
{
	const FString step1 = MakeStep(1u).ToString();
	const FString step2 = MakeStep(2u).ToString();
	// Step 1 began; step 2's B line was cut by the crash in the middle of its write; junk lines too.
	ASSERT_TRUE(platform::WriteFileText(
		JournalPath,
		FString::Format("B {} 2026-10-24T10:00:00Z\nX junk\nE\nB not|a step\nB {} 2026-10", step1, step2)));
	FString error;
	CBuildJournal journal;
	ASSERT_TRUE(journal.Open(JournalPath, &error)) << error.CStr();
	EXPECT_EQ(journal.GetCrashedSteps(), std::vector<SBuildStepId> { MakeStep(1u) });
}

// M6 (decision 54): a B line carries the StaticKey its step began under, so the build service refuses a crashed step
// only while its key is unchanged; a B line without one (an older journal's) is crashed with no key. ReadCrashedSteps,
// for a read-only run, finds the same steps and keys and writes nothing - Open would rewrite the file.
TEST_F(BuildStateTest, ABeginLineCarriesItsStaticKeyAndReadCrashedStepsWritesNothing)
{
	const hash::SContentHash key = HashOf("the static key");
	FString error;
	{
		CBuildJournal journal;
		ASSERT_TRUE(journal.Open(JournalPath, &error)) << error.CStr();
		ASSERT_TRUE(journal.BeginStep(MakeStep(1u), &error, &key)) << error.CStr();
		ASSERT_TRUE(journal.BeginStep(MakeStep(2u), &error)) << error.CStr();
		ASSERT_TRUE(journal.BeginStep(MakeStep(3u), &error, &key)) << error.CStr();
		ASSERT_TRUE(journal.EndStep(MakeStep(3u), EBuildStatus::Ok, &error)) << error.CStr();
	}
	const FString text = platform::ReadFileText(JournalPath).value_or("");
	EXPECT_TRUE(text.Contains(FString(" ") + key.ToString() + "\n")) << text.CStr();
	const std::optional<platform::SFileStat> before = platform::Stat(JournalPath);
	ASSERT_TRUE(before.has_value());

	const std::vector<SCrashedBuildStep> read = CBuildJournal::ReadCrashedSteps(JournalPath);
	ASSERT_EQ(read.size(), 2u);
	EXPECT_EQ(read[0].Step, MakeStep(1u));
	EXPECT_EQ(read[0].StaticKey, std::optional<hash::SContentHash>(key));
	EXPECT_EQ(read[1].Step, MakeStep(2u));
	EXPECT_FALSE(read[1].StaticKey.has_value());
	EXPECT_EQ(platform::ReadFileText(JournalPath).value_or(""), text) << "a read-only read rewrites nothing";
	EXPECT_EQ(platform::Stat(JournalPath)->LastWriteTime, before->LastWriteTime);
	EXPECT_TRUE(CBuildJournal::ReadCrashedSteps(Dir / "Missing.log").empty());

	CBuildJournal journal;
	ASSERT_TRUE(journal.Open(JournalPath, &error)) << error.CStr();
	const std::vector<SCrashedBuildStep> opened = journal.GetCrashedStepKeys();
	ASSERT_EQ(opened.size(), 2u);
	EXPECT_EQ(opened[0].StaticKey, std::optional<hash::SContentHash>(key));
	EXPECT_FALSE(opened[1].StaticKey.has_value());
	ASSERT_TRUE(journal.Retry(MakeStep(1u), &error)) << error.CStr();
	const std::vector<SCrashedBuildStep> retried = journal.GetCrashedStepKeys();
	ASSERT_EQ(retried.size(), 1u);
	EXPECT_EQ(retried[0].Step, MakeStep(2u));
	EXPECT_FALSE(retried[0].StaticKey.has_value());
}

// A reader beside a live owner passes the owner's start: a step whose B line is at or after it may still be inside the
// owner's builder and is left out, while an older one is crashed, and so is one whose line has no time to tell by.
TEST_F(BuildStateTest, ReadCrashedStepsLeavesOutTheStepsBegunAtOrAfterAGivenTime)
{
	ASSERT_TRUE(platform::WriteFileText(
		JournalPath,
		FString::Format(
			"B {} 2026-10-24T09:59:59Z\nB {} 2026-10-24T10:00:00Z\n"
			"B {} 2026-10-24T10:00:01Z\nB {}\nB {} not-a-time\n",
			MakeStep(1u).ToString(), MakeStep(2u).ToString(), MakeStep(3u).ToString(), MakeStep(4u).ToString(),
			MakeStep(5u).ToString())));
	const auto read = [this] (FStringView BegunBefore)
	{
		std::vector<SBuildStepId> steps;
		for (const SCrashedBuildStep& crashed : CBuildJournal::ReadCrashedSteps(JournalPath, BegunBefore))
		{
			steps.push_back(crashed.Step);
		}
		return steps;
	};
	EXPECT_EQ(
		read({}), (std::vector<SBuildStepId> { MakeStep(1u), MakeStep(2u), MakeStep(3u), MakeStep(4u), MakeStep(5u) }));
	EXPECT_EQ(read("2026-10-24T10:00:00Z"), (std::vector<SBuildStepId> { MakeStep(1u), MakeStep(4u), MakeStep(5u) }));
	EXPECT_EQ(read("2020-01-01T00:00:00Z"), (std::vector<SBuildStepId> { MakeStep(4u), MakeStep(5u) }));
}

// The real thing: a process that begins a step and dies without a chance to clean up.
TEST_F(BuildStateTest, AProcessThatDiesInAStepLeavesItCrashed)
{
	const SBuildStepId step { "9fc0d4010bbf28b4594072e72b8655ab", "Translate:Model.Gltf", "mesh:Body 01", "" };
	const std::vector<FString> arguments = {
		FString(test::ChildModeSwitch) + "journal-crash", FString::FromPath(JournalPath), step.ToString()
	};
	const test::SProcessResult child = test::RunProcess(platform::GetExecutablePath(), arguments);
	ASSERT_EQ(child.ExitCode, 7) << child.Errors.CStr();

	FString error;
	CBuildJournal journal;
	ASSERT_TRUE(journal.Open(JournalPath, &error)) << error.CStr();
	EXPECT_EQ(journal.GetCrashedSteps(), std::vector<SBuildStepId> { step });
}
