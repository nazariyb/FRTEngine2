// The operation journal (Assets/Meta/OpJournal.h, design §4.6): an op logged with Begin reads back exactly, steps, meta
// bytes, hashes, planned GUIDs and the files to add included, until End empties the log; a log torn anywhere before its
// last step frame, or damaged in a frame, holds no unfinished op, because its writer had not touched the disk yet; a
// finished op is nothing to do; frames of another op are never taken for this one's; a missing log is empty. Each
// write's precondition (Prior, PriorHash) reads back too, and the logs of earlier builds still do: one without them (payload
// format 1), its writes Unchecked, and one from before there were folder steps (2). A log of a newer format is an error that
// names the newer engine, and stays; a Begin frame that a reader would not take is refused before it is written.
#include <gtest/gtest.h>

#include <filesystem>
#include <system_error>
#include <vector>

#include "Assets/ByteStream.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/MountPaths.h"
#include "Assets/RecordFrames.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;


namespace
{
SOpJournalEntry MakeEntry ()
{
	SOpJournalEntry entry;
	entry.Op.Id = SGuid::NewRandom();
	entry.Op.Verb = "move";
	entry.Op.PlannedGuids = { SGuid::NewRandom(), SGuid::NewRandom() };

	SAssetOpStep move;
	move.Kind = EAssetOpStep::Move;
	move.Path = "/Project/Камінь 石.png";
	move.ToPath = "/Project/Нове/Камінь 石.png";
	SAssetOpStep write;
	write.Kind = EAssetOpStep::WriteFile;
	write.Path = "/Project/Нове/Камінь 石.png.meta";
	const FStringView meta = "FormatVersion: 1\nGuid: 5d1e7a3b9c0f42d68e1a2b3c4d5e6f70\n";
	write.Bytes.assign(meta.AsBytes().begin(), meta.AsBytes().end());
	write.Hash = hash::HashContent(write.Bytes);
	write.Prior = EAssetOpPrior::Holds;
	write.PriorHash =
		hash::HashContent(FStringView("FormatVersion: 1\nGuid: 3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b\n").AsBytes());
	SAssetOpStep copy;
	copy.Kind = EAssetOpStep::CopyFile;
	copy.Path = "/Project/a.png";
	copy.ToPath = "/Plugin.X/b.png";
	copy.Hash = hash::HashContent(FStringView("a").AsBytes());
	SAssetOpStep trash;
	trash.Kind = EAssetOpStep::Trash;
	trash.Path = "/Project/old.png";
	trash.Hash = hash::HashContent(FStringView("old").AsBytes());
	SAssetOpStep folder;
	folder.Kind = EAssetOpStep::MakeFolder;
	folder.Path = "/Project/Нове";
	SAssetOpStep emptied;
	emptied.Kind = EAssetOpStep::RemoveEmptyFolder;
	emptied.Path = "/Project/Старе";
	SAssetOpStep replace = copy;
	replace.Path = "C:\\Ззовні\\c.png";
	replace.ToPath = "/Project/c.png";
	replace.Prior = EAssetOpPrior::Holds;
	replace.PriorHash = hash::HashContent(FStringView("c").AsBytes());
	entry.Op.Steps = { folder, move, write, copy, replace, trash, emptied };
	entry.AddFiles = { "/Plugin.X/b.png", "/Plugin.X/b.png.meta" };
	return entry;
}

void ExpectSameEntry (const SOpJournalEntry& Actual, const SOpJournalEntry& Expected)
{
	EXPECT_EQ(Actual.Op.Id, Expected.Op.Id);
	EXPECT_EQ(Actual.Op.Verb, Expected.Op.Verb);
	EXPECT_EQ(Actual.Op.PlannedGuids, Expected.Op.PlannedGuids);
	EXPECT_EQ(Actual.AddFiles, Expected.AddFiles);
	ASSERT_EQ(Actual.Op.Steps.size(), Expected.Op.Steps.size());
	for (size_t i = 0u; i < Expected.Op.Steps.size(); ++i)
	{
		EXPECT_EQ(Actual.Op.Steps[i].Kind, Expected.Op.Steps[i].Kind) << i;
		EXPECT_EQ(Actual.Op.Steps[i].Path, Expected.Op.Steps[i].Path) << i;
		EXPECT_EQ(Actual.Op.Steps[i].ToPath, Expected.Op.Steps[i].ToPath) << i;
		EXPECT_EQ(Actual.Op.Steps[i].Bytes, Expected.Op.Steps[i].Bytes) << i;
		EXPECT_EQ(Actual.Op.Steps[i].Hash, Expected.Op.Steps[i].Hash) << i;
		EXPECT_EQ(Actual.Op.Steps[i].Prior, Expected.Op.Steps[i].Prior) << i;
		EXPECT_EQ(Actual.Op.Steps[i].PriorHash, Expected.Op.Steps[i].PriorHash) << i;
	}
}


class OpJournalTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Журнал 日志 {}", platform::GetCurrentProcessId()).ToPath()
			/ FStringView(test->name()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::create_directories(Dir, ec);
		File = GetOpJournalPath(Dir);
	}

	virtual void TearDown () override
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::remove(Dir.parent_path(), ec);
	}

	SOpJournalContents ReadBack () const
	{
		SOpJournalContents contents;
		FString error;
		EXPECT_TRUE(ReadOpJournal(File, contents, &error)) << error.CStr();
		return contents;
	}

	void WriteLog (std::span<const uint8> Bytes) const { ASSERT_TRUE(platform::WriteFileBytes(File, Bytes)); }

	std::filesystem::path Dir;
	std::filesystem::path File;
};
}


TEST_F(OpJournalTest, AMissingLogIsEmpty)
{
	const SOpJournalContents contents = ReadBack();
	EXPECT_TRUE(contents.bEmpty);
	EXPECT_FALSE(contents.bDroppedTail);
	EXPECT_FALSE(contents.Unfinished.has_value());
}

TEST_F(OpJournalTest, AnOpReadsBackExactlyUntilEndEmptiesTheLog)
{
	const SOpJournalEntry entry = MakeEntry();
	COpJournal journal(File);
	FString error;
	ASSERT_TRUE(journal.Begin(entry, &error)) << error.CStr();

	SOpJournalContents contents = ReadBack();
	EXPECT_FALSE(contents.bEmpty);
	EXPECT_FALSE(contents.bDroppedTail);
	ASSERT_TRUE(contents.Unfinished.has_value());
	ExpectSameEntry(*contents.Unfinished, entry);

	ASSERT_TRUE(journal.End(entry.Op.Id, &error)) << error.CStr();
	std::error_code ec;
	EXPECT_FALSE(std::filesystem::exists(File, ec)) << "End empties the log";
	contents = ReadBack();
	EXPECT_TRUE(contents.bEmpty);
	EXPECT_FALSE(contents.Unfinished.has_value());

	// The next op starts a new log.
	ASSERT_TRUE(journal.Begin(entry, &error)) << error.CStr();
	ASSERT_TRUE(ReadBack().Unfinished.has_value());
	ASSERT_TRUE(journal.Clear(&error)) << error.CStr();
	EXPECT_TRUE(ReadBack().bEmpty);
}

// The writer flushes Begin and every step frame before it touches the disk, so a log cut anywhere short of that has no
// op to finish: the op is dropped with its tail.
TEST_F(OpJournalTest, ALogTornBeforeItsLastStepHoldsNoUnfinishedOp)
{
	const std::vector<uint8> bytes = EncodeOpJournalBegin(MakeEntry());
	const size_t stride = bytes.size() / 23u + 1u;   // about two dozen cuts, every frame included
	for (size_t cut = 1u; cut < bytes.size(); cut += stride)
	{
		WriteLog(std::span<const uint8>(bytes).first(cut));
		const SOpJournalContents contents = ReadBack();
		EXPECT_FALSE(contents.Unfinished.has_value()) << cut;
		EXPECT_TRUE(contents.bDroppedTail) << cut;
	}
	WriteLog(bytes);
	EXPECT_TRUE(ReadBack().Unfinished.has_value());
}

TEST_F(OpJournalTest, ADamagedFrameEndsTheReading)
{
	std::vector<uint8> bytes = EncodeOpJournalBegin(MakeEntry());
	bytes[bytes.size() - 12u] ^= 0x5Au;   // inside the last step frame
	WriteLog(bytes);
	const SOpJournalContents contents = ReadBack();
	EXPECT_FALSE(contents.Unfinished.has_value());
	EXPECT_TRUE(contents.bDroppedTail);
}

// What a crash tears off is the end. A frame that does not read with whole ones behind it was logged and damaged since: the op
// may be half done, so it is neither run nor thrown away.
TEST_F(OpJournalTest, ADamagedFrameWithWholeOnesBehindItIsAnErrorAndNoTornTail)
{
	const SOpJournalEntry entry = MakeEntry();
	const std::vector<uint8> whole = EncodeOpJournalBegin(entry);
	std::vector<size_t> frames;   // where each begins
	for (size_t offset = 0u; offset < whole.size();)
	{
		const std::optional<record_frames::SFrame> frame = record_frames::ReadFrame(whole, offset);
		ASSERT_TRUE(frame.has_value());
		frames.push_back(offset);
		offset += frame->Size;
	}
	ASSERT_EQ(frames.size(), entry.Op.Steps.size() + 1u);
	for (size_t damaged = 0u; damaged < frames.size(); ++damaged)
	{
		SCOPED_TRACE(damaged);
		std::vector<uint8> bytes = whole;
		bytes[frames[damaged] + record_frames::FrameHeaderBytes + 3u] ^= 0x20u;
		WriteLog(bytes);
		SOpJournalContents contents;
		FString error;
		if (damaged + 1u == frames.size())
		{
			EXPECT_TRUE(ReadOpJournal(File, contents, &error)) << error.CStr();
			EXPECT_TRUE(contents.bDroppedTail) << "no different from a torn one";
			continue;
		}
		EXPECT_FALSE(ReadOpJournal(File, contents, &error));
		EXPECT_FALSE(contents.Unfinished.has_value());
		EXPECT_FALSE(contents.bEmpty);
		EXPECT_TRUE(error.Contains("damaged")) << error.CStr();
		EXPECT_EQ(error.Contains("'move'"), damaged != 0u) << "the frame that names it reads: " << error.CStr();
	}
}

TEST_F(OpJournalTest, AFinishedOpIsNothingToDoAndALaterOpIsReadAfterIt)
{
	const SOpJournalEntry first = MakeEntry();
	std::vector<uint8> bytes = EncodeOpJournalBegin(first);
	const std::vector<uint8> end = EncodeOpJournalEnd(first.Op.Id);
	bytes.insert(bytes.end(), end.begin(), end.end());
	WriteLog(bytes);
	SOpJournalContents contents = ReadBack();
	EXPECT_FALSE(contents.bEmpty);
	EXPECT_FALSE(contents.bDroppedTail);
	EXPECT_FALSE(contents.Unfinished.has_value());

	const SOpJournalEntry second = MakeEntry();
	const std::vector<uint8> next = EncodeOpJournalBegin(second);
	bytes.insert(bytes.end(), next.begin(), next.end());
	WriteLog(bytes);
	contents = ReadBack();
	ASSERT_TRUE(contents.Unfinished.has_value());
	EXPECT_EQ(contents.Unfinished->Op.Id, second.Op.Id);
}

// An op that stopped for something that a person has to look at first: the log says so until the op ends, whatever else is
// written behind it, and a note that does not read costs nothing but itself.
TEST_F(OpJournalTest, AHeldOpKeepsItsReasonUntilItEnds)
{
	const SOpJournalEntry entry = MakeEntry();
	FString error;
	{
		COpJournal journal(File);
		ASSERT_TRUE(journal.Begin(entry, &error)) << error.CStr();
		EXPECT_TRUE(ReadBack().Held.IsEmpty());
		ASSERT_TRUE(journal.Hold(entry.Op.Id, "Git змінив файли", true, &error)) << error.CStr();
	}
	SOpJournalContents contents = ReadBack();
	ASSERT_TRUE(contents.Unfinished.has_value());
	ExpectSameEntry(*contents.Unfinished, entry);
	EXPECT_EQ(contents.Held, "Git змінив файли");
	EXPECT_TRUE(contents.bLooked);
	EXPECT_FALSE(contents.bDroppedTail);

	// By the next process too, which has not begun it.
	{
		COpJournal journal(File);
		ASSERT_TRUE(journal.Hold(entry.Op.Id, "ще раз", false, &error)) << error.CStr();
	}
	EXPECT_EQ(ReadBack().Held, "ще раз") << "the last one counts";
	EXPECT_FALSE(ReadBack().bLooked);

	std::vector<uint8> bytes = platform::ReadFileBytes(File).value_or(std::vector<uint8>());
	ASSERT_GT(bytes.size(), 8u);

	// The note of another op, whole as it is, says nothing about this one.
	const SOpJournalEntry other = MakeEntry();
	const std::vector<uint8> begun = EncodeOpJournalBegin(other);
	WriteLog(begun);
	{
		COpJournal journal(File);
		ASSERT_TRUE(journal.Hold(other.Op.Id, "чужа", true, &error)) << error.CStr();
	}
	const std::vector<uint8> held = platform::ReadFileBytes(File).value_or(std::vector<uint8>());
	ASSERT_GT(held.size(), begun.size());
	std::vector<uint8> foreign = bytes;
	foreign.insert(foreign.end(), held.begin() + static_cast<ptrdiff_t>(begun.size()), held.end());
	WriteLog(foreign);
	EXPECT_EQ(ReadBack().Held, "ще раз");

	bytes[bytes.size() - 6u] ^= 0x20u;   // of the second note
	WriteLog(bytes);
	contents = ReadBack();
	ASSERT_TRUE(contents.Unfinished.has_value());
	EXPECT_EQ(contents.Held, "Git змінив файли");
	EXPECT_TRUE(contents.bDroppedTail);

	// Damaged, with a whole one behind it: the op is whole all the same, and no damaged log.
	const std::vector<uint8> end = EncodeOpJournalEnd(entry.Op.Id);
	bytes.insert(bytes.end(), end.begin(), end.end());
	WriteLog(bytes);
	contents = ReadBack();
	EXPECT_FALSE(contents.bDamaged);
	EXPECT_FALSE(contents.Unfinished.has_value());
	EXPECT_TRUE(contents.Held.IsEmpty());

	// The next op of the same log is not held by what the one before it said.
	const std::vector<uint8> next = EncodeOpJournalBegin(MakeEntry());
	bytes.insert(bytes.end(), next.begin(), next.end());
	WriteLog(bytes);
	contents = ReadBack();
	EXPECT_TRUE(contents.Unfinished.has_value());
	EXPECT_TRUE(contents.Held.IsEmpty());
}

// Which steps were done, also by a process that ended without a word; one that went back again is not.
TEST_F(OpJournalTest, ADoneStepIsNotedUntilItIsUndone)
{
	const SOpJournalEntry entry = MakeEntry();
	FString error;
	COpJournal journal(File);
	ASSERT_TRUE(journal.Begin(entry, &error)) << error.CStr();
	EXPECT_TRUE(ReadBack().Done.empty()) << "nothing is said of any step";
	for (const size_t step : { size_t(1), size_t(0), size_t(3), size_t(6) })
	{
		ASSERT_TRUE(journal.Note(entry.Op.Id, step, true, &error)) << error.CStr();
	}
	ASSERT_TRUE(journal.Note(entry.Op.Id, 3u, false, &error)) << error.CStr();
	const std::vector<bool> done = { true, true, false, false, false, false, true };
	SOpJournalContents contents = ReadBack();
	ASSERT_TRUE(contents.Unfinished.has_value());
	ExpectSameEntry(*contents.Unfinished, entry);
	EXPECT_EQ(contents.Done, done);
	EXPECT_FALSE(contents.bDroppedTail);

	// Beside the reason that it stopped for, in either order.
	ASSERT_TRUE(journal.Hold(entry.Op.Id, "чому", true, &error)) << error.CStr();
	ASSERT_TRUE(journal.Note(entry.Op.Id, 3u, true, &error)) << error.CStr();
	contents = ReadBack();
	EXPECT_EQ(contents.Held, "чому");
	EXPECT_TRUE(contents.Done.at(3u));

	// A step that the op does not have, or a note of another op: the log ends there, and what it said before holds.
	ASSERT_TRUE(journal.Note(entry.Op.Id, entry.Op.Steps.size(), true, &error)) << error.CStr();
	contents = ReadBack();
	ASSERT_TRUE(contents.Unfinished.has_value());
	EXPECT_EQ(contents.Done.size(), entry.Op.Steps.size());
	EXPECT_TRUE(contents.bDroppedTail);
}

TEST_F(OpJournalTest, FramesOfAnotherOpAreNeverTakenForThisOnes)
{
	const SOpJournalEntry a = MakeEntry();
	const SOpJournalEntry b = MakeEntry();

	// A's Begin frame alone, then B's whole log: B's step frames do not complete A, and B's Begin starts over.
	SOpJournalEntry aWithoutSteps = a;
	aWithoutSteps.Op.Steps.clear();
	std::vector<uint8> bytes = EncodeOpJournalBegin(a);
	bytes.resize(EncodeOpJournalBegin(aWithoutSteps).size());   // the Begin frame differs only in its step count
	std::vector<uint8> bSteps = EncodeOpJournalBegin(b);
	const size_t bBegin = EncodeOpJournalBegin([&]
	{
		SOpJournalEntry e = b;
		e.Op.Steps.clear();
		return e;
	}()).size();
	bytes.insert(bytes.end(), bSteps.begin() + static_cast<ptrdiff_t>(bBegin), bSteps.end());
	WriteLog(bytes);
	SOpJournalContents contents = ReadBack();
	EXPECT_FALSE(contents.Unfinished.has_value());
	EXPECT_TRUE(contents.bDroppedTail);

	// An End of another op does not finish this one.
	bytes = EncodeOpJournalBegin(a);
	const std::vector<uint8> end = EncodeOpJournalEnd(b.Op.Id);
	bytes.insert(bytes.end(), end.begin(), end.end());
	WriteLog(bytes);
	contents = ReadBack();
	ASSERT_TRUE(contents.Unfinished.has_value());
	EXPECT_EQ(contents.Unfinished->Op.Id, a.Op.Id);
	EXPECT_TRUE(contents.bDroppedTail);
}

// An op an earlier build left unfinished is finished by this one: its steps read back with no precondition to check.
TEST_F(OpJournalTest, ALogWrittenBeforePreconditionsReadsBackWithItsWritesUnchecked)
{
	const SGuid id = SGuid::NewRandom();
	const FStringView meta = "FormatVersion: 1\nGuid: 5d1e7a3b9c0f42d68e1a2b3c4d5e6f70\n";
	std::vector<uint8> begin = { 1u };
	binary::AppendRaw(begin, std::span<const uint8>(id.Bytes, SGuid::Size));
	binary::AppendText(begin, "create-meta");
	binary::AppendVarint(begin, 0u);
	binary::AppendVarint(begin, 1u);
	binary::AppendText(begin, "/Project/a.png.meta");
	binary::AppendVarint(begin, 1u);
	std::vector<uint8> step = { 1u };
	binary::AppendRaw(step, std::span<const uint8>(id.Bytes, SGuid::Size));
	binary::AppendVarint(step, 0u);
	step.push_back(static_cast<uint8>(EAssetOpStep::WriteFile));
	binary::AppendText(step, "/Project/a.png.meta");
	binary::AppendText(step, "");
	binary::AppendSized(step, meta.AsBytes());
	binary::AppendHash(step, hash::HashContent(meta.AsBytes()));
	std::vector<uint8> bytes;
	record_frames::AppendFrame(bytes, 'B', begin);
	record_frames::AppendFrame(bytes, 'S', step);
	WriteLog(bytes);

	const SOpJournalContents contents = ReadBack();
	ASSERT_TRUE(contents.Unfinished.has_value());
	EXPECT_FALSE(contents.bDroppedTail);
	ASSERT_EQ(contents.Unfinished->Op.Steps.size(), 1u);
	EXPECT_EQ(contents.Unfinished->Op.Steps[0].Prior, EAssetOpPrior::Unchecked);
	EXPECT_EQ(contents.Unfinished->Op.Steps[0].Path, "/Project/a.png.meta");
	EXPECT_EQ(contents.Unfinished->AddFiles, std::vector<FString> { "/Project/a.png.meta" });
}


namespace
{
// The log of one operation as a build wrote it whose payload format was Format (2: today's fields, and four kinds of step).
std::vector<uint8> EncodeAsFormat (const SOpJournalEntry& Entry, uint8 Format)
{
	std::vector<uint8> begin = { Format };
	binary::AppendRaw(begin, std::span<const uint8>(Entry.Op.Id.Bytes, SGuid::Size));
	binary::AppendText(begin, Entry.Op.Verb);
	binary::AppendVarint(begin, 0u);
	binary::AppendVarint(begin, 0u);
	binary::AppendVarint(begin, Entry.Op.Steps.size());
	std::vector<uint8> bytes;
	record_frames::AppendFrame(bytes, 'B', begin);
	for (size_t index = 0u; index < Entry.Op.Steps.size(); ++index)
	{
		const SAssetOpStep& step = Entry.Op.Steps[index];
		std::vector<uint8> payload = { Format };
		binary::AppendRaw(payload, std::span<const uint8>(Entry.Op.Id.Bytes, SGuid::Size));
		binary::AppendVarint(payload, index);
		payload.push_back(static_cast<uint8>(step.Kind));
		binary::AppendText(payload, step.Path);
		binary::AppendText(payload, step.ToPath);
		binary::AppendSized(payload, step.Bytes);
		binary::AppendHash(payload, step.Hash);
		payload.push_back(static_cast<uint8>(step.Prior));
		binary::AppendHash(payload, step.PriorHash);
		record_frames::AppendFrame(bytes, 'S', payload);
	}
	return bytes;
}
}


TEST_F(OpJournalTest, ALogOfTheFormatBeforeFolderStepsReadsBack)
{
	SOpJournalEntry entry = MakeEntry();
	entry.Op.PlannedGuids.clear();
	entry.AddFiles.clear();
	std::erase_if(entry.Op.Steps, [] (const SAssetOpStep& Step) { return Step.Kind > EAssetOpStep::Trash; });
	WriteLog(EncodeAsFormat(entry, 2u));
	const SOpJournalContents contents = ReadBack();
	ASSERT_TRUE(contents.Unfinished.has_value());
	EXPECT_FALSE(contents.bDroppedTail);
	ExpectSameEntry(*contents.Unfinished, entry);

	// That format had no folder steps: a log that says so is damaged, not read halfway.
	WriteLog(EncodeAsFormat(MakeEntry(), 2u));
	EXPECT_FALSE(ReadBack().Unfinished.has_value());
	EXPECT_TRUE(ReadBack().bDroppedTail);
}

// A whole frame of an unknown format is no torn tail: a newer engine has an operation unfinished there, which would be lost if
// this one took the log for empty.
TEST_F(OpJournalTest, ALogOfANewerFormatIsAnErrorAndStays)
{
	const std::vector<uint8> bytes = EncodeAsFormat(MakeEntry(), 4u);
	WriteLog(bytes);
	SOpJournalContents contents;
	FString error;
	EXPECT_FALSE(ReadOpJournal(File, contents, &error));
	EXPECT_TRUE(error.Contains("newer engine")) << error.CStr();
	EXPECT_FALSE(contents.Unfinished.has_value());
	EXPECT_EQ(platform::ReadFileBytes(File), bytes);

	// Torn, it was never begun, whatever its format is.
	WriteLog(std::span<const uint8>(bytes).first(20u));
	EXPECT_TRUE(ReadBack().bDroppedTail);
}

TEST_F(OpJournalTest, AnOpWhoseFirstFrameNoReaderWouldTakeIsNotBegun)
{
	SOpJournalEntry entry = MakeEntry();
	EXPECT_TRUE(FitsOpJournal(entry));
	entry.Op.PlannedGuids.resize(record_frames::MaxPayloadBytes / SGuid::Size);
	EXPECT_FALSE(FitsOpJournal(entry));
	entry.Op.PlannedGuids.clear();
	entry.AddFiles.assign(record_frames::MaxPayloadBytes / 256u, FString::Repeat("п", 128u));
	EXPECT_FALSE(FitsOpJournal(entry)) << "the names' lengths count too";
	COpJournal journal(File);
	FString error;
	EXPECT_FALSE(journal.Begin(entry, &error));
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_TRUE(ReadBack().bEmpty);
}
