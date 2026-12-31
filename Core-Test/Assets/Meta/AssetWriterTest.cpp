// The asset writer (Assets/Meta/AssetWriter.h, design §4.6, §4.7, §12.9), against the recording provider: nothing
// without the writer lock; an asset and its meta in the same CheckOut, Move, Delete and Add; metas written before
// sources; bytes that would not change are not rewritten and ask nobody; a refused CheckOut (ReadOnly, LockedByOther,
// Busy) or Move writes, moves and logs nothing; a read-only file under None is refused and keeps its attribute; a Move
// across two providers and a path outside the owner root are refused; a refused Add after the writes ends the op all the
// same and is told of, and a process without the lock never rolls one forward; a torn log is emptied before the next op is
// logged, and a newer engine's log is left as it is; an op in which a path plays two roles (a swap, a write then a move of
// it, a copy of a file that it moves) and a write or an op past the journal's frame limit are refused; the expected writes
// are the bytes in hand and those of a copy. Copies: every row of the design's table, on a first run and on a replay; folders
// that an op makes and removes; moves and deletes of a file that was saved since; every crash point of an op with all of
// them, the middle of a copy included. What would stop an op halfway (a file that somebody holds, one the Recycle Bin does
// not take) refuses it before its first write. F1: a write is checked against what its planner
// read (its Prior) right before it happens, on the first run and on a replay: a whole op whose file changed since its
// plan is given back stale with nothing written or asked, a meta whose source is gone is not created and no folder is
// made for it (an orphan meta is still rewritten), a replay keeps a meta that arrived after the crash and never adds
// it, a create keeps a meta that lands between plan and write (and the op that left it fails stale), a case-sensitive
// mount pairs a meta by the fold and takes no folder for a file, and an op planned before Run finished an earlier one
// is given back to be planned again. An asset whose GUID another meta was to take over stays when that meta was left as it
// is, on the first run and on a replay; a write keeps what the program that held its file saved; a refused op whose journal
// somebody holds never runs later.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Meta/AssetWriterTestUtils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Meta/OpUndo.h"
#include "Assets/RecordFrames.h"
#include "Assets/Vcs/NoneVcsProvider.h"
#include "Containers/String.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Module.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

#include <Windows.h>
#include <Psapi.h>

using namespace frt;
using namespace frt::assets;
using frt::test::CRecordingVcsProvider;
using frt::test::meta::CopyStep;
using frt::test::meta::CWriterTree;
using frt::test::meta::FileStep;
using frt::test::meta::HashOf;
using frt::test::meta::MakeMetaText;
using frt::test::meta::MakeOp;
using frt::test::meta::PathStep;
using frt::test::meta::RewriteStep;
using frt::test::meta::WriteStep;


namespace
{
std::vector<FString> Sorted (std::vector<FString> Files)
{
	std::sort(Files.begin(), Files.end(), [] (const FString& A, const FString& B)
	{
		return std::ranges::lexicographical_compare(A.View().AsBytes(), B.View().AsBytes());
	});
	return Files;
}

void SetReadOnly (const std::filesystem::path& File, bool bReadOnly)
{
	const std::filesystem::perms write = std::filesystem::perms::owner_write | std::filesystem::perms::group_write
		| std::filesystem::perms::others_write;
	std::filesystem::permissions(
		File, write, bReadOnly ? std::filesystem::perm_options::remove : std::filesystem::perm_options::add);
}
}


TEST(AssetWriterTest, NothingIsWrittenWithoutTheWriterLock)
{
	CWriterTree tree("Без замка");
	tree.Write("/Project/Камінь.png", "png");
	const std::unique_ptr<CAssetWriter> writer = tree.MakeWriter(false);
	SAssetWriteReport report;
	const SVcsResult result =
		writer->Run(MakeOp({ WriteStep("/Project/Камінь.png.meta", MakeMetaText(SGuid::NewRandom())) }), report);
	EXPECT_NE(result.Error, EVcsError::None);
	EXPECT_FALSE(report.bChangedDisk);
	EXPECT_FALSE(tree.Exists("/Project/Камінь.png.meta"));
	EXPECT_TRUE(tree.Vcs.GetCalls().empty());
	std::error_code ec;
	EXPECT_FALSE(std::filesystem::exists(writer->GetJournalPath(), ec));
}

TEST(AssetWriterTest, AnAssetAndItsMetaGoThroughEveryCallTogetherMetaFirst)
{
	CWriterTree tree("Пара");
	const SGuid guid = SGuid::NewRandom();
	// Planned source first: the writer puts the meta first.
	const SAssetOp op =
		MakeOp({ WriteStep("/Project/Б.png", "png bytes"), WriteStep("/Project/Б.png.meta", MakeMetaText(guid)) });

	tree.Writer->SetStopAfterStepForTest(1u);
	SAssetWriteReport report;
	EXPECT_NE(tree.Writer->Run(op, report).Error, EVcsError::None);
	EXPECT_TRUE(report.bLeftUnfinished);
	EXPECT_TRUE(tree.Exists("/Project/Б.png.meta")) << "the meta is written first";
	EXPECT_FALSE(tree.Exists("/Project/Б.png"));

	// Finish it, then look at the calls the whole op made.
	ASSERT_TRUE(tree.Writer->RollForward());
	EXPECT_EQ(tree.Read("/Project/Б.png"), "png bytes");
	EXPECT_EQ(tree.ReadMeta("/Project/Б.png.meta").value_or(SAssetMeta()).Guid, guid);
	EXPECT_FALSE(tree.JournalExists());

	const std::vector<FString> pair = Sorted({ tree.VcsPath("/Project/Б.png"), tree.VcsPath("/Project/Б.png.meta") });
	std::vector<CRecordingVcsProvider::SCall> writes = tree.Vcs.GetWriteCalls();
	ASSERT_EQ(writes.size(), 3u) << "CheckOut by Run, CheckOut again by the roll-forward, Add";
	EXPECT_EQ(writes[0].Name, "CheckOut");
	EXPECT_EQ(Sorted(writes[0].Files), pair);
	EXPECT_EQ(writes[2].Name, "Add");
	EXPECT_EQ(Sorted(writes[2].Files), pair);
}

TEST(AssetWriterTest, BytesThatWouldNotChangeAreNotRewritten)
{
	CWriterTree tree("Без змін");
	const FString meta = MakeMetaText(SGuid::NewRandom());
	tree.Write("/Project/a.png", "png");
	tree.Write("/Project/a.png.meta", meta);
	const platform::SFileStat before = platform::Stat(tree.Abs("/Project/a.png.meta")).value();

	SAssetWriteReport report;
	EXPECT_EQ(tree.Writer->Run(MakeOp({ WriteStep("/Project/a.png.meta", meta) }), report).Error, EVcsError::None);
	EXPECT_EQ(report.StepsSkipped, 1u);
	EXPECT_FALSE(report.bChangedDisk);
	EXPECT_TRUE(tree.Vcs.GetCalls().empty()) << "no check-out for a write that does not happen";
	EXPECT_FALSE(tree.JournalExists());
	EXPECT_EQ(platform::Stat(tree.Abs("/Project/a.png.meta")).value().Identity, before.Identity);
}

TEST(AssetWriterTest, ARefusedCheckOutWritesNothing)
{
	for (const EVcsError refusal : { EVcsError::ReadOnly, EVcsError::LockedByOther, EVcsError::Busy })
	{
		CWriterTree tree("Відмова");
		tree.Write("/Project/a.png", "png");
		tree.Write("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom()));
		const FString before = tree.Read("/Project/a.png.meta");
		tree.Vcs.Refuse("CheckOut", refusal);

		SAssetWriteReport report;
		const SVcsResult result = tree.Writer->Run(
			MakeOp({
				PathStep(EAssetOpStep::Move, "/Project/a.png", "/Project/b.png"),
				PathStep(EAssetOpStep::Move, "/Project/a.png.meta", "/Project/b.png.meta"),
				RewriteStep("/Project/b.png.meta", MakeMetaText(SGuid::NewRandom()), before)
			}),
			report);
		EXPECT_EQ(result.Error, refusal) << static_cast<int>(refusal);
		EXPECT_TRUE(report.bRefusedByVcs);
		EXPECT_FALSE(report.bChangedDisk);
		EXPECT_EQ(tree.Read("/Project/a.png.meta"), before);
		EXPECT_TRUE(tree.Exists("/Project/a.png"));
		EXPECT_FALSE(tree.Exists("/Project/b.png"));
		EXPECT_FALSE(tree.JournalExists());
		const std::vector<CRecordingVcsProvider::SCall> writes = tree.Vcs.GetWriteCalls();
		ASSERT_EQ(writes.size(), 1u) << "nothing after the refusal";
		EXPECT_EQ(
			Sorted(writes[0].Files), Sorted({ tree.VcsPath("/Project/a.png"), tree.VcsPath("/Project/a.png.meta") }))
			<< "the meta is checked out under its old name, with its source";
	}
}

TEST(AssetWriterTest, AReadOnlyFileUnderNoneIsRefusedAndKeepsItsAttribute)
{
	CWriterTree tree("Лише читання");
	tree.Write("/Project/a.png", "png");
	tree.Write("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom()));
	const FString before = tree.Read("/Project/a.png.meta");
	SetReadOnly(tree.Abs("/Project/a.png.meta"), true);

	const std::unique_ptr<CAssetWriter> writer = tree.MakeNoneWriter();
	SAssetWriteReport report;
	const SVcsResult result =
		writer->Run(MakeOp({ RewriteStep("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom()), before) }), report);
	EXPECT_EQ(result.Error, EVcsError::ReadOnly);
	EXPECT_TRUE(report.bRefusedByVcs);
	EXPECT_EQ(tree.Read("/Project/a.png.meta"), before);
	EXPECT_TRUE(platform::Stat(tree.Abs("/Project/a.png.meta")).value().bReadOnly);
	SetReadOnly(tree.Abs("/Project/a.png.meta"), false);
}

TEST(AssetWriterTest, ARefusedMoveMovesAndRewritesNothing)
{
	CWriterTree tree("Відмова руху");
	tree.Write("/Project/a.png", "png");
	tree.Write("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom()));
	const FString before = tree.Read("/Project/a.png.meta");
	tree.Vcs.Refuse("Move", EVcsError::Busy);

	SAssetWriteReport report;
	const SVcsResult result = tree.Writer->Run(
		MakeOp({
			PathStep(EAssetOpStep::Move, "/Project/a.png", "/Project/b.png"),
			PathStep(EAssetOpStep::Move, "/Project/a.png.meta", "/Project/b.png.meta"),
			RewriteStep("/Project/b.png.meta", MakeMetaText(SGuid::NewRandom()), before)
		}),
		report);
	EXPECT_EQ(result.Error, EVcsError::Busy);
	EXPECT_TRUE(report.bRefusedByVcs);
	EXPECT_FALSE(report.bChangedDisk);
	EXPECT_FALSE(report.bLeftUnfinished);
	EXPECT_EQ(tree.Read("/Project/a.png.meta"), before);
	EXPECT_FALSE(tree.Exists("/Project/b.png"));
	EXPECT_FALSE(tree.Exists("/Project/b.png.meta"));
	EXPECT_FALSE(tree.JournalExists()) << "an op that changed nothing is given up";

	const std::vector<CRecordingVcsProvider::SCall> writes = tree.Vcs.GetWriteCalls();
	ASSERT_EQ(writes.size(), 2u);
	EXPECT_EQ(writes[1].Name, "Move");
	EXPECT_EQ(
		writes[1].Files,
		(std::vector<FString> {
			tree.VcsPath("/Project/a.png"), tree.VcsPath("/Project/b.png"), tree.VcsPath("/Project/a.png.meta"),
			tree.VcsPath("/Project/b.png.meta")
		}))
		<< "asset and meta in one call";
}

TEST(AssetWriterTest, AMoveAcrossProvidersAndAPathOutsideTheRootAreRefused)
{
	CWriterTree tree("Два сховища", true);
	CRecordingVcsProvider pluginVcs;
	const std::unique_ptr<CAssetWriter> writer = tree.MakeWriter(true, nullptr, &pluginVcs);
	tree.Write("/Project/a.png", "png");
	const FString plugin = FString::Format("/Plugin.{}/a.png", FStringView(test::meta::PluginName));

	SAssetWriteReport report;
	EXPECT_NE(
		writer->Run(MakeOp({ PathStep(EAssetOpStep::Move, "/Project/a.png", plugin) }), report).Error, EVcsError::None);
	EXPECT_TRUE(report.bRefusedByVcs) << "VCS002: two repositories cannot move one file";
	EXPECT_TRUE(tree.Exists("/Project/a.png"));
	EXPECT_EQ(writer->FindProvider(plugin), &pluginVcs);
	EXPECT_EQ(writer->FindProvider("/Project/a.png"), &tree.Vcs);

	tree.Write("/Engine/x.png", "png");
	EXPECT_EQ(writer->FindProvider("/Engine/x.png"), nullptr) << "/Engine has its own owner root";
	EXPECT_NE(
		writer->Run(MakeOp({ WriteStep("/Engine/x.png.meta", MakeMetaText(SGuid::NewRandom())) }), report).Error,
		EVcsError::None);
	EXPECT_FALSE(tree.Exists("/Engine/x.png.meta"));
	EXPECT_TRUE(tree.Vcs.GetCalls().empty());
	EXPECT_TRUE(pluginVcs.GetCalls().empty());
}

// Add comes after the writes, so a refusal there cannot unwrite them, and trying again would not either: the op is done, and
// its caller tells which files are not in the VCS yet.
TEST(AssetWriterTest, ARefusedAddEndsTheOpAndSaysWhichFilesWereNotAdded)
{
	CWriterTree tree("Додати");
	tree.Write("/Project/a.png", "png");
	const SGuid guid = SGuid::NewRandom();
	tree.Vcs.Refuse("Add", EVcsError::Offline, "the server is away");
	SAssetWriteReport report;
	EXPECT_EQ(
		tree.Writer->Run(MakeOp({ WriteStep("/Project/a.png.meta", MakeMetaText(guid)) }), report).Error,
		EVcsError::None);
	EXPECT_FALSE(report.bRefusedByVcs);
	EXPECT_TRUE(report.bChangedDisk);
	EXPECT_FALSE(report.bLeftUnfinished);
	EXPECT_EQ(report.AddRefusal, "the server is away");
	EXPECT_EQ(report.NotAdded, (std::vector<FString> { "/Project/a.png.meta", "/Project/a.png" }));
	EXPECT_EQ(report.Results, std::vector<AssetStepResult_E> { AssetStepResult_E::Ran });
	EXPECT_FALSE(tree.JournalExists());
	EXPECT_EQ(tree.ReadMeta("/Project/a.png.meta").value_or(SAssetMeta()).Guid, guid);

	// The next op runs: the refused one is not in its way.
	tree.Vcs.Refuse("Add", EVcsError::None);
	EXPECT_EQ(tree.Writer->Run(MakeOp({ WriteStep("/Project/b.txt", "b") }), report).Error, EVcsError::None);
	EXPECT_TRUE(report.AddRefusal.IsEmpty());
	EXPECT_TRUE(report.Rolled == nullptr);
}

// Only the holder of the writer lock finishes what a crash left, and its replay adds the files that the op made.
TEST(AssetWriterTest, OnlyTheLockHolderRollsForwardAndItAddsWhatTheOpMade)
{
	CWriterTree tree("Довершити");
	tree.Write("/Project/a.png", "png");
	const SGuid guid = SGuid::NewRandom();
	tree.Writer->SetStopAfterStepForTest(1u);
	EXPECT_NE(
		tree.Writer->Run(MakeOp({ WriteStep("/Project/a.png.meta", MakeMetaText(guid)) })).Error, EVcsError::None);
	ASSERT_TRUE(tree.Writer->GetUnfinished().has_value());
	EXPECT_EQ(
		tree.Writer->GetUnfinished()->AddFiles, (std::vector<FString> { "/Project/a.png.meta", "/Project/a.png" }));

	FString error;
	EXPECT_FALSE(tree.MakeWriter(false)->RollForward(&error)) << "a process without the lock reports, never finishes";
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_TRUE(tree.JournalExists());

	tree.Vcs.ClearCalls();
	ASSERT_TRUE(tree.Writer->RollForward(&error)) << error.CStr();
	EXPECT_FALSE(tree.JournalExists());
	const std::vector<CRecordingVcsProvider::SCall> writes = tree.Vcs.GetWriteCalls();
	ASSERT_EQ(writes.size(), 2u);
	EXPECT_EQ(writes[0].Name, "CheckOut");
	EXPECT_EQ(writes[1].Name, "Add");
	EXPECT_EQ(Sorted(writes[1].Files), Sorted({ tree.VcsPath("/Project/a.png"), tree.VcsPath("/Project/a.png.meta") }));
	EXPECT_EQ(tree.ReadMeta("/Project/a.png.meta").value_or(SAssetMeta()).Guid, guid);
}

// The op Run is given was planned against the disk before that roll-forward: it is given back stale, never run on top.
TEST(AssetWriterTest, RunFinishesAnUnfinishedOpBeforeItsOwnAndGivesItsOwnBackToBePlannedAgain)
{
	CWriterTree tree("Спершу старе");
	tree.Write("/Project/a.png", "png");
	tree.Write("/Project/b.png", "png");
	tree.Writer->SetStopAfterStepForTest(0u);
	EXPECT_NE(
		tree.Writer->Run(MakeOp({ WriteStep("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom())) })).Error,
		EVcsError::None);
	EXPECT_FALSE(tree.Exists("/Project/a.png.meta"));
	ASSERT_TRUE(tree.Writer->GetUnfinished().has_value());

	const SAssetOp op = MakeOp({ WriteStep("/Project/b.png.meta", MakeMetaText(SGuid::NewRandom())) });
	SAssetWriteReport report;
	EXPECT_NE(tree.Writer->Run(op, report).Error, EVcsError::None);
	EXPECT_TRUE(report.bStale);
	EXPECT_FALSE(report.bRefusedByVcs);
	EXPECT_FALSE(report.bChangedDisk) << "this op wrote nothing";
	EXPECT_EQ(report.RolledForward, std::vector<FString> { "/Project/a.png.meta" }) << "what the caller rescans";
	ASSERT_TRUE(report.Rolled != nullptr) << "and whose op it was, for its undo";
	EXPECT_EQ(report.Rolled->Entry.Op.Steps.front().Path, "/Project/a.png.meta");
	EXPECT_EQ(report.Rolled->Report.Results, std::vector<AssetStepResult_E> { AssetStepResult_E::Ran });
	EXPECT_TRUE(tree.Exists("/Project/a.png.meta"));
	EXPECT_FALSE(tree.Exists("/Project/b.png.meta"));
	EXPECT_FALSE(tree.JournalExists());

	EXPECT_EQ(tree.Writer->Run(op, report).Error, EVcsError::None) << "planned again, it runs";
	EXPECT_TRUE(tree.Exists("/Project/b.png.meta"));
}

// Begin appends, and a reader stops at a torn tail, so an op logged after one would be invisible to roll-forward: Run empties
// whatever the log holds that is not an unfinished op before it logs its own.
TEST(AssetWriterTest, ATornLogIsEmptiedBeforeTheNextOpIsLogged)
{
	CWriterTree tree("Рваний журнал");
	tree.Write("/Project/a.png", "png");
	tree.Write("/Project/b.png", "png");
	SOpJournalEntry torn;
	torn.Op = MakeOp({ WriteStep("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom())) });
	std::vector<uint8> bytes = EncodeOpJournalBegin(torn);
	bytes.resize(bytes.size() - 5u);   // a crash during that Begin's append
	std::error_code ec;
	std::filesystem::create_directories(tree.Writer->GetJournalPath().parent_path(), ec);
	ASSERT_TRUE(platform::WriteFileBytes(tree.Writer->GetJournalPath(), bytes));
	ASSERT_FALSE(tree.Writer->GetUnfinished().has_value());

	const SAssetOp op = MakeOp({ WriteStep("/Project/b.png.meta", MakeMetaText(SGuid::NewRandom())) });
	tree.Writer->SetStopAfterStepForTest(0u);
	EXPECT_NE(tree.Writer->Run(op).Error, EVcsError::None);
	const std::optional<SOpJournalEntry> unfinished = tree.Writer->GetUnfinished();
	ASSERT_TRUE(unfinished.has_value()) << "the new op is logged where a reader finds it";
	EXPECT_EQ(unfinished->Op.Id, op.Id);

	ASSERT_TRUE(tree.Writer->RollForward());
	EXPECT_TRUE(tree.Exists("/Project/b.png.meta"));
	EXPECT_FALSE(tree.Exists("/Project/a.png.meta")) << "the torn op had changed nothing and is dropped";
	EXPECT_FALSE(tree.JournalExists());
}

// Each step replays idempotently; the op does only when no path comes back in a second role. A swap or a chain, a write
// followed by a move of that file, two writes of one file (in any case), and a copy of a file that the op moves, writes or
// makes are refused before anything is asked or written, and so is a write past the journal's frame limit.
TEST(AssetWriterTest, AnOpThatAReplayCouldNotRedoIsRefused)
{
	CWriterTree tree("Двічі");
	tree.Write("/Project/x.png", "x");
	tree.Write("/Project/y.png", "y");
	const std::vector<SAssetOp> refused = {
		MakeOp({
			PathStep(EAssetOpStep::Move, "/Project/x.png", "/Project/t.png"),
			PathStep(EAssetOpStep::Move, "/Project/y.png", "/Project/x.png"),
			PathStep(EAssetOpStep::Move, "/Project/t.png", "/Project/y.png")
		}),
		MakeOp({
			WriteStep("/Project/x.png.meta", MakeMetaText(SGuid::NewRandom())),
			PathStep(EAssetOpStep::Move, "/Project/x.png.meta", "/Project/q.png.meta")
		}),
		MakeOp({
			WriteStep("/Project/x.png.meta", MakeMetaText(SGuid::NewRandom())),
			WriteStep("/Project/X.png.meta", MakeMetaText(SGuid::NewRandom()))
		}),
		MakeOp({
			PathStep(EAssetOpStep::Move, "/Project/x.png", "/Project/t.png"),
			PathStep(EAssetOpStep::Trash, "/Project/T.png")
		}),
		MakeOp({
			FileStep(EAssetOpStep::Move, "/Project/x.png", "x", "/Project/t.png"),
			CopyStep("/Project/x.png", "/Project/c.png", "x")
		}),
		MakeOp({
			CopyStep("/Project/x.png", "/Project/c.png", "x"),
			FileStep(EAssetOpStep::Move, "/Project/x.png", "x", "/Project/t.png")
		}),
		MakeOp({
			CopyStep("/Project/x.png", "/Project/c.png", "x"), CopyStep("/Project/c.png", "/Project/t.png", "x")
		}),
		MakeOp({
			CopyStep("/Project/x.png", "/Project/c.png", "x"), CopyStep("/Project/y.png", "/Project/C.png", "y")
		}),
		// The source by its absolute path is the same file.
		MakeOp({
			CopyStep(FString::FromPath(tree.Abs("/Project/x.png")), "/Project/c.png", "x"),
			FileStep(EAssetOpStep::Trash, "/Project/x.png", "x")
		}),
		MakeOp({
			PathStep(EAssetOpStep::MakeFolder, "/Project/c.png"), CopyStep("/Project/x.png", "/Project/c.png", "x")
		}),
		MakeOp({
			SAssetOpStep {
				EAssetOpStep::WriteFile, "/Project/x.png.meta", FString(),
				std::vector<uint8>(record_frames::MaxPayloadBytes, uint8('a')), hash::SContentHash()
			}
		}),
	};
	for (size_t index = 0u; index < refused.size(); ++index)
	{
		SAssetWriteReport report;
		EXPECT_NE(tree.Writer->Run(refused[index], report).Error, EVcsError::None) << index;
		EXPECT_FALSE(report.bChangedDisk) << index;
		EXPECT_FALSE(report.bStale) << index << ": the next plan would be the same";
	}
	EXPECT_EQ(tree.Read("/Project/x.png"), "x");
	EXPECT_EQ(tree.Read("/Project/y.png"), "y");
	EXPECT_FALSE(tree.Exists("/Project/t.png"));
	EXPECT_FALSE(tree.Exists("/Project/c.png"));
	EXPECT_FALSE(tree.Exists("/Project/x.png.meta"));
	EXPECT_TRUE(tree.Vcs.GetCalls().empty());
	EXPECT_FALSE(tree.JournalExists());

	// A case-only rename, then the rewrite of its meta under the new spelling, is one file in each role.
	const FString meta = MakeMetaText(SGuid::NewRandom());
	tree.Write("/Project/x.png.meta", meta);
	EXPECT_EQ(
		tree.Writer->Run(MakeOp({
			PathStep(EAssetOpStep::Move, "/Project/x.png", "/Project/X.png"),
			PathStep(EAssetOpStep::Move, "/Project/x.png.meta", "/Project/X.png.meta"),
			RewriteStep("/Project/X.png.meta", MakeMetaText(SGuid::NewRandom(), { "/Project/old.png" }), meta)
		})).Error,
		EVcsError::None);
	EXPECT_TRUE(tree.IsSpelled("/Project/X.png"));
	EXPECT_TRUE(tree.IsSpelled("/Project/X.png.meta"));
	EXPECT_EQ(
		tree.ReadMeta("/Project/X.png.meta").value_or(SAssetMeta()).FormerPaths,
		std::vector<FString> { "/Project/old.png" });
}

TEST(AssetWriterTest, TheExpectedWritesAreTheBytesInHandAndThoseOfACopy)
{
	CWriterTree tree("Очікувані записи");
	tree.Write("/Project/b.png", "bytes of b");
	const std::filesystem::path outside = tree.Tree / "Ззовні.png";
	ASSERT_TRUE(platform::WriteFileText(outside, "from outside"));
	const FString meta = MakeMetaText(SGuid::NewRandom());
	const SAssetOp op = MakeOp({
		PathStep(EAssetOpStep::Move, "/Project/a.png", "/Project/b.png"),
		PathStep(EAssetOpStep::Move, "/Project/a.png.meta", "/Project/b.png.meta"),
		WriteStep("/Project/b.png.meta", meta), CopyStep("/Project/b.png", "/Project/c.png", "bytes of b"),
		CopyStep(FString::FromPath(outside), "/Project/e.png", "from outside"),
		CopyStep("/Project/none.png", "/Project/f.png", "gone"), PathStep(EAssetOpStep::Trash, "/Project/d.png")
	});
	struct Write_D
	{
		FString Path;
		hash::SContentHash Hash;
		uint64 Size = 0u;

		[[nodiscard]] bool operator== (const Write_D&) const = default;
	};


	std::vector<Write_D> visited;
	const auto visit = [&visited] (FStringView Path, const hash::SContentHash& Hash, uint64 Size)
	{
		visited.push_back({ FString(Path), Hash, Size });
	};
	ForEachExpectedWrite(op, visit, &tree.Mounts);
	const std::vector<Write_D> expected = {
		{ "/Project/b.png.meta", HashOf(meta), meta.Len() }, { "/Project/c.png", HashOf("bytes of b"), 10u },
		{ "/Project/e.png", HashOf("from outside"), 12u }
	};
	EXPECT_EQ(visited, expected);

	visited.clear();
	ForEachExpectedWrite(op, visit);
	EXPECT_EQ(visited, (std::vector<Write_D> { expected[0], expected[2] })) << "no mounts to find /Project/b.png with";
}

// What an op does to the tree beside its writes is announced too, and not what it only reads.
TEST(AssetWriterTest, TheOwnPathsAreAllThatAnOpMovesCopiesAndTakesAway)
{
	const CWriterTree tree("Власні шляхи");
	const SAssetOp op = MakeOp({
		PathStep(EAssetOpStep::MakeFolder, "/Project/Нова"),
		PathStep(EAssetOpStep::Move, "/Project/Стара/a.png", "/Project/Нова/b.png"),
		PathStep(EAssetOpStep::Move, "/Project/g.png", "/Project/Без кроку/g.png"),
		CopyStep("/Project/c.png", "/Project/d.png", "copy"), PathStep(EAssetOpStep::Trash, "/Project/e.png"),
		PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Стара"), WriteStep("/Project/f.png.meta", "written")
	});
	OwnPaths_T own;
	AddOwnPaths(op, tree.Mounts, own);
	const auto isOwn = [&own] (const std::filesystem::path& Path)
	{
		return own.Contains(
			MakePathKey(FString::FromPath(platform::NormalizePath(Path), EPathStyle::Generic)),
			FString::FromPath(Path.filename()));
	};
	for (const FStringView path : {
		"/Project/Нова", "/Project/Без кроку", "/Project/Стара/a.png", "/Project/Нова/b.png", "/Project/d.png",
		"/Project/D.png", "/Project/e.png",
		"/Project/Стара"
	})
	{
		EXPECT_TRUE(isOwn(tree.Abs(path))) << FString(path).CStr();
	}
	EXPECT_TRUE(isOwn(GetCopyTempPath(tree.Abs("/Project/d.png"), op.Id, 17u)));
	EXPECT_FALSE(isOwn(GetCopyTempPath(tree.Abs("/Project/d.png"), SGuid::NewRandom(), 2u))) << "another program's";
	EXPECT_FALSE(isOwn(tree.Abs("/Project/c.png"))) << "it is only read";
	EXPECT_FALSE(isOwn(tree.Abs("/Project/Стара/інше.png")));
	EXPECT_FALSE(isOwn(tree.Abs("/Project/f.png.meta"))) << "ForEachExpectedWrite names it";
}

// ---------------- F1: preconditions ----------------

// The losers of one ReGuid set reference each other, so half a set is never written on the first try: one file that is
// no longer what was planned gives the whole op back, before anything is asked or logged.
TEST(AssetWriterTest, AFirstRunGivesBackAWholeOpWhoseFileChangedSinceItWasPlanned)
{
	CWriterTree tree("Застарілий план");
	tree.Write("/Project/a.png", "png");
	tree.Write("/Project/b.png", "png");
	const FString a = MakeMetaText(SGuid::NewRandom());
	const FString b = MakeMetaText(SGuid::NewRandom());
	tree.Write("/Project/a.png.meta", a);
	tree.Write("/Project/b.png.meta", b);
	const SAssetOp op = MakeOp({
		RewriteStep("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom()), a),
		RewriteStep("/Project/b.png.meta", MakeMetaText(SGuid::NewRandom()), b)
	});
	const FString pulled = MakeMetaText(SGuid::NewRandom());
	tree.Write("/Project/b.png.meta", pulled);   // a pull, after the plan

	SAssetWriteReport report;
	EXPECT_NE(tree.Writer->Run(op, report).Error, EVcsError::None);
	EXPECT_TRUE(report.bStale);
	EXPECT_FALSE(report.bRefusedByVcs);
	EXPECT_FALSE(report.bChangedDisk);
	EXPECT_EQ(report.Changed, std::vector<FString> { "/Project/b.png.meta" });
	EXPECT_EQ(tree.Read("/Project/a.png.meta"), a) << "not half the set";
	EXPECT_EQ(tree.Read("/Project/b.png.meta"), pulled);
	EXPECT_TRUE(tree.Vcs.GetCalls().empty());
	EXPECT_FALSE(tree.JournalExists());

	// A create whose meta exists by now (in another spelling too), and a meta whose source has gone with its folder.
	tree.Write("/Project/c.png", "png");
	tree.Write("/Project/C.PNG.META", MakeMetaText(SGuid::NewRandom()));
	EXPECT_NE(
		tree.Writer->Run(MakeOp({ WriteStep("/Project/c.png.meta", MakeMetaText(SGuid::NewRandom())) }), report).Error,
		EVcsError::None);
	EXPECT_TRUE(report.bStale);
	EXPECT_TRUE(tree.IsSpelled("/Project/C.PNG.META"));
	EXPECT_NE(
		tree.Writer->Run(MakeOp({ WriteStep("/Project/Gone/d.png.meta", MakeMetaText(SGuid::NewRandom())) }), report)
			.Error,
		EVcsError::None);
	EXPECT_TRUE(report.bStale);
	std::error_code ec;
	EXPECT_FALSE(std::filesystem::exists(tree.Abs("/Project/Gone"), ec)) << "no folder is made for a meta";
	EXPECT_TRUE(tree.Vcs.GetCalls().empty());
}

// A crash after Begin, then a pull of the meta the dead process was about to create: the replay keeps the pulled bytes,
// does not add them, and closes the op.
TEST(AssetWriterTest, AReplayKeepsAMetaThatArrivedAfterTheCrashAndNeverAddsIt)
{
	CWriterTree tree("Після збою");
	tree.Write("/Project/a.png", "png");
	tree.Writer->SetStopAfterStepForTest(0u);
	EXPECT_NE(
		tree.Writer->Run(MakeOp({ WriteStep("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom())) })).Error,
		EVcsError::None);
	ASSERT_TRUE(tree.Writer->GetUnfinished().has_value());
	const FString pulled = MakeMetaText(SGuid::NewRandom());
	tree.Write("/Project/a.png.meta", pulled);

	tree.Vcs.ClearCalls();
	SAssetWriteReport report;
	FString error;
	ASSERT_TRUE(tree.Writer->RollForward(report, &error)) << error.CStr();
	EXPECT_TRUE(report.bStale);
	EXPECT_FALSE(report.bChangedDisk);
	EXPECT_EQ(report.Changed, std::vector<FString> { "/Project/a.png.meta" });
	EXPECT_EQ(tree.Read("/Project/a.png.meta"), pulled);
	EXPECT_FALSE(tree.JournalExists()) << "the op is finished";
	for (const CRecordingVcsProvider::SCall& call : tree.Vcs.GetWriteCalls())
	{
		EXPECT_NE(call.Name, "Add") << "a meta this op did not write is not its to add";
	}

	// A rewrite whose file changed after the crash is left as it is too, and one whose file is gone is not brought back.
	const FString before = MakeMetaText(SGuid::NewRandom());
	tree.Write("/Project/a.png.meta", before);
	tree.Write("/Project/b.png", "png");
	tree.Write("/Project/b.png.meta", before);
	tree.Writer->SetStopAfterStepForTest(0u);
	EXPECT_NE(
		tree.Writer->Run(MakeOp({
			RewriteStep("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom()), before),
			RewriteStep("/Project/b.png.meta", MakeMetaText(SGuid::NewRandom()), before)
		})).Error,
		EVcsError::None);
	const FString edited = MakeMetaText(SGuid::NewRandom());
	tree.Write("/Project/a.png.meta", edited);
	std::error_code ec;
	std::filesystem::remove(tree.Abs("/Project/b.png.meta"), ec);
	ASSERT_TRUE(tree.Writer->RollForward(report, &error)) << error.CStr();
	EXPECT_EQ(tree.Read("/Project/a.png.meta"), edited);
	EXPECT_FALSE(tree.Exists("/Project/b.png.meta"));
	EXPECT_EQ(report.StepsRun, 0u);
}

// What a sync does between an op's plan and its run: the meta it delivers is kept, and the op is given back.
TEST(AssetWriterTest, AMetaThatArrivesBetweenThePlanAndTheRunIsKept)
{
	CWriterTree tree("Між планом і записом");
	tree.Write("/Project/a.png", "png");
	const FString delivered = MakeMetaText(SGuid::NewRandom());
	tree.Writer->SetBeforeRunForTest([&] (const SAssetOp&) { tree.Write("/Project/a.png.meta", delivered); });
	SAssetWriteReport report;
	EXPECT_NE(
		tree.Writer->Run(MakeOp({ WriteStep("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom())) }), report).Error,
		EVcsError::None);
	EXPECT_TRUE(report.bStale);
	EXPECT_EQ(tree.Read("/Project/a.png.meta"), delivered);
	EXPECT_TRUE(tree.Vcs.GetCalls().empty());
	EXPECT_FALSE(tree.JournalExists());
}

// A folder where a create's meta goes did not arrive since the plan, and the next plan would read the same: the op is
// refused, never given back stale to be planned again and again.
TEST(AssetWriterTest, AFolderWhereACreatesFileGoesIsRefusedAndNotGivenBackStale)
{
	CWriterTree tree("Тека на місці мета");
	tree.Write("/Project/a.png", "png");
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::create_directory(tree.Abs("/Project/a.png.meta"), ec));
	SAssetWriteReport report;
	const SAssetOp op = MakeOp({ WriteStep("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom())) });
	EXPECT_NE(tree.Writer->Run(op, report).Error, EVcsError::None);
	EXPECT_FALSE(report.bStale);
	EXPECT_FALSE(report.bChangedDisk);
	EXPECT_TRUE(std::filesystem::is_directory(tree.Abs("/Project/a.png.meta")));
	EXPECT_TRUE(tree.Vcs.GetCalls().empty());
	EXPECT_FALSE(tree.JournalExists());
}

// A meta that lands after the op's check, while a CheckOut waits (a sync during a p4 edit), is left as it is, and the
// op, finished with the rest written, fails stale: its caller plans again and counts nothing of it as applied.
TEST(AssetWriterTest, AMetaThatLandsWhileTheOpRunsIsKeptAndTheOpFailsStale)
{
	CWriterTree tree("Під час запису");
	tree.Write("/Project/a.png", "png");
	tree.Write("/Project/b.png", "png");
	const FString delivered = MakeMetaText(SGuid::NewRandom());
	tree.Vcs.SetDuringNextCheckOut([&] { tree.Write("/Project/b.png.meta", delivered); });
	SAssetWriteReport report;
	const SVcsResult result = tree.Writer->Run(
		MakeOp({
			WriteStep("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom())),
			WriteStep("/Project/b.png.meta", MakeMetaText(SGuid::NewRandom()))
		}),
		report);
	EXPECT_NE(result.Error, EVcsError::None) << "not run as planned";
	EXPECT_TRUE(result.Message.Contains("another file is there now")) << result.Message.CStr();
	EXPECT_TRUE(result.Message.EndsWith("the rest of the operation is done")) << result.Message.CStr();
	EXPECT_TRUE(report.bStale);
	EXPECT_TRUE(report.bChangedDisk);
	EXPECT_FALSE(report.bLeftUnfinished);
	EXPECT_EQ(report.Changed, std::vector<FString> { "/Project/b.png.meta" });
	EXPECT_EQ(tree.Read("/Project/b.png.meta"), delivered);
	EXPECT_TRUE(tree.Exists("/Project/a.png.meta"));
	EXPECT_FALSE(tree.JournalExists()) << "the op is finished";
	for (const CRecordingVcsProvider::SCall& call : tree.Vcs.GetWriteCalls())
	{
		EXPECT_FALSE(
			call.Name == "Add"
			&& std::count(call.Files.begin(), call.Files.end(), tree.VcsPath("/Project/b.png.meta")) != 0)
			<< "a meta this op did not write is not its to add";
	}
}

// Before the first change it is as with every other step: nothing of the op is done, and all of it is given back.
TEST(AssetWriterTest, AMetaThatLandsBeforeTheFirstWriteGivesTheWholeOpBack)
{
	CWriterTree tree("Перед першим записом");
	tree.Write("/Project/a.png", "png");
	tree.Write("/Project/b.png", "png");
	const FString delivered = MakeMetaText(SGuid::NewRandom());
	tree.Vcs.SetDuringNextCheckOut([&] { tree.Write("/Project/a.png.meta", delivered); });
	SAssetWriteReport report;
	const SVcsResult result = tree.Writer->Run(
		MakeOp({
			WriteStep("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom())),
			WriteStep("/Project/b.png.meta", MakeMetaText(SGuid::NewRandom()))
		}),
		report);
	EXPECT_NE(result.Error, EVcsError::None);
	EXPECT_TRUE(result.Message.EndsWith("nothing was written")) << result.Message.CStr();
	EXPECT_TRUE(report.bStale);
	EXPECT_FALSE(report.bChangedDisk);
	EXPECT_FALSE(report.bLeftUnfinished);
	EXPECT_EQ(
		report.Results, (std::vector<AssetStepResult_E> { AssetStepResult_E::Skipped, AssetStepResult_E::NotRun }));
	EXPECT_EQ(tree.Read("/Project/a.png.meta"), delivered);
	EXPECT_FALSE(tree.Exists("/Project/b.png.meta"));
	EXPECT_FALSE(tree.JournalExists());
}


namespace
{
// "Стара.png" and its meta go, and the meta of "Нова.png" takes over its identity, which is written first: a consolidation.
struct Takeover_T
{
	explicit Takeover_T (FStringView Name)
		: Tree(Name)
	{
		Tree.Write("/Project/Стара.png", "стара");
		Tree.Write("/Project/Стара.png.meta", OldMeta);
		Tree.Write("/Project/Нова.png", "нова");
		Tree.Write("/Project/Нова.png.meta", MakeTaker({}, {}));
	}

	// The taker's meta with these other GUIDs and labels.
	[[nodiscard]] FString MakeTaker (std::vector<SGuid> Aliases, std::vector<FString> Labels) const
	{
		SAssetMeta meta;
		meta.Guid = New;
		meta.Aliases = std::move(Aliases);
		meta.Labels = std::move(Labels);
		FString text;
		EXPECT_TRUE(EmitMeta(meta, text));
		return text;
	}

	[[nodiscard]] std::vector<SAssetOpStep> MakeSteps () const
	{
		return {
			RewriteStep("/Project/Нова.png.meta", MakeTaker({ Old }, {}), MakeTaker({}, {})),
			FileStep(EAssetOpStep::Trash, "/Project/Стара.png", "стара"),
			FileStep(EAssetOpStep::Trash, "/Project/Стара.png.meta", OldMeta)
		};
	}

	[[nodiscard]] bool IsOldThere () const
	{
		return Tree.Read("/Project/Стара.png") == "стара" && Tree.Read("/Project/Стара.png.meta") == OldMeta;
	}

	CWriterTree Tree;
	SGuid Old = SGuid::NewRandom();
	SGuid New = SGuid::NewRandom();
	FString OldMeta = MakeMetaText(Old);
};
}


// Somebody saves the taker's meta while the check-out waits: nothing has the GUID of the one that was to go, so it stays.
TEST(AssetWriterTest, AnAssetStaysWhenItsTakersMetaChangedBeforeTheFirstWrite)
{
	Takeover_T world("Ніхто не перейняв");
	const FString saved = world.MakeTaker({}, { "збережено" });
	world.Tree.Vcs.SetDuringNextCheckOut([&] { world.Tree.Write("/Project/Нова.png.meta", saved); });
	SAssetWriteReport report;
	const SVcsResult result = world.Tree.Writer->Run(MakeOp(world.MakeSteps()), report);
	EXPECT_NE(result.Error, EVcsError::None);
	EXPECT_TRUE(world.IsOldThere());
	EXPECT_EQ(world.Tree.Read("/Project/Нова.png.meta"), saved);
	EXPECT_TRUE(report.bStale);
	EXPECT_FALSE(report.bChangedDisk) << "all of it is given back";
	EXPECT_FALSE(world.Tree.JournalExists());
}

// The same once a part of the op is done: what depends on the write that was left out is left as well, with its reason, and
// everything else goes on.
TEST(AssetWriterTest, AnAssetWhoseIdentityNobodyTookOverIsNotTrashed)
{
	Takeover_T world("Не перейняв посередині");
	const SGuid third = SGuid::NewRandom();
	const FString thirdMeta = MakeMetaText(third);
	SAssetMeta other;
	other.Guid = SGuid::NewRandom();
	const FString otherMeta = MakeMetaText(other.Guid);
	world.Tree.Write("/Project/Інша.png", "інша");
	world.Tree.Write("/Project/Інша.png.meta", otherMeta);
	world.Tree.Write("/Project/Третя.png", "третя");
	world.Tree.Write("/Project/Третя.png.meta", thirdMeta);
	// The other pair of the same command, whose taker nobody touches.
	other.Aliases = { third };
	FString otherTaken;
	ASSERT_TRUE(EmitMeta(other, otherTaken));
	std::vector<SAssetOpStep> steps = world.MakeSteps();
	steps.insert(steps.begin(), RewriteStep("/Project/Інша.png.meta", otherTaken, otherMeta));
	steps.push_back(FileStep(EAssetOpStep::Trash, "/Project/Третя.png", "третя"));
	steps.push_back(FileStep(EAssetOpStep::Trash, "/Project/Третя.png.meta", thirdMeta));

	const FString saved = world.MakeTaker({}, { "збережено" });
	world.Tree.Vcs.SetDuringNextCheckOut([&] { world.Tree.Write("/Project/Нова.png.meta", saved); });
	SAssetWriteReport report;
	const SVcsResult result = world.Tree.Writer->Run(MakeOp(steps), report);
	EXPECT_NE(result.Error, EVcsError::None);
	EXPECT_TRUE(world.IsOldThere());
	EXPECT_EQ(world.Tree.Read("/Project/Нова.png.meta"), saved);
	EXPECT_EQ(world.Tree.Read("/Project/Інша.png.meta"), otherTaken);
	EXPECT_FALSE(world.Tree.Exists("/Project/Третя.png"));
	EXPECT_FALSE(world.Tree.Exists("/Project/Третя.png.meta"));
	EXPECT_TRUE(report.bStale);
	EXPECT_TRUE(report.bChangedDisk);
	EXPECT_FALSE(world.Tree.JournalExists());
	using enum AssetStepResult_E;
	EXPECT_EQ(report.Results, (std::vector<AssetStepResult_E> { Ran, Skipped, Skipped, Skipped, Ran, Ran }));
	ASSERT_EQ(report.Whys.size(), 3u);
	const FString whys = FString::Format("{}\n{}", report.Whys[1], report.Whys[2]);
	EXPECT_TRUE(whys.Contains(
		"'/Project/Стара.png.meta' was left as it is: '/Project/Нова.png.meta' did not take its identity over"))
		<< whys.CStr();
	EXPECT_TRUE(whys.Contains("'/Project/Стара.png' was left as it is: it stays with '/Project/Стара.png.meta'"))
		<< whys.CStr();
}

// After a crash too, where a pull has changed the taker's meta since. One that says the GUID now, from whomever, is enough.
TEST(AssetWriterTest, ARollForwardTrashesNothingWhoseIdentityNobodyTookOver)
{
	for (const bool bHasIt : { false, true })
	{
		SCOPED_TRACE(bHasIt ? "the pulled meta has the GUID" : "nobody has the GUID");
		Takeover_T world("Після збою");
		world.Tree.Writer->SetStopAfterStepForTest(0u);
		SAssetWriteReport report;
		(void)world.Tree.Writer->Run(MakeOp(world.MakeSteps()), report);
		ASSERT_TRUE(world.Tree.JournalExists());
		const FString pulled =
			world.MakeTaker(bHasIt ? std::vector<SGuid> { world.Old } : std::vector<SGuid>(), { "отримано" });
		world.Tree.Write("/Project/Нова.png.meta", pulled);
		SAssetWriteReport rolled;
		FString error;
		EXPECT_TRUE(world.Tree.MakeWriter()->RollForward(rolled, &error)) << error.CStr();
		EXPECT_EQ(world.Tree.Read("/Project/Нова.png.meta"), pulled);
		EXPECT_EQ(world.IsOldThere(), !bHasIt);
		EXPECT_EQ(world.Tree.Exists("/Project/Стара.png.meta"), !bHasIt);
		EXPECT_EQ(rolled.Whys.size(), bHasIt ? 1u : 3u);
		EXPECT_FALSE(world.Tree.JournalExists());
	}
}


namespace
{
// Op, run as the queue runs one that can be undone, and its inverse.
[[nodiscard]] SAssetOp RunAndTurnRound (CWriterTree& Tree, const SAssetOp& Op)
{
	const std::filesystem::path folder = GetUndoFolder(Tree.Tree.ProjectDir(), Op.Id);
	FString why;
	EXPECT_TRUE(KeepForUndo(Op, Tree.Mounts, folder, why)) << why.CStr();
	SAssetWriteReport report;
	const SVcsResult result = Tree.Writer->Run(Op, report);
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	std::optional<SAssetOp> inverse = MakeInverseOp(Op, report, folder, why);
	EXPECT_TRUE(inverse.has_value()) << why.CStr();
	return std::move(inverse).value_or(SAssetOp {});
}
}


// Done again, the write that takes the identity over is a copy of what was kept, which is left out for more reasons: the
// taker's meta was changed since, or the kept file is gone, and then nobody can say whose identity it had.
TEST(AssetWriterTest, ARedoTrashesNothingWhoseIdentityNobodyTookOver)
{
	enum class Since_E : uint8
	{
		Changed,
		ChangedAndHasIt,
		KeptIsGone
	};
	using enum Since_E;
	for (const Since_E since : { Changed, ChangedAndHasIt, KeptIsGone })
	{
		SCOPED_TRACE(static_cast<int>(since));
		Takeover_T world("Повтор після збою");
		const SAssetOp undo = RunAndTurnRound(world.Tree, MakeOp(world.MakeSteps()));
		const SAssetOp redo = RunAndTurnRound(world.Tree, undo);
		ASSERT_EQ(redo.Steps.size(), 3u);
		ASSERT_EQ(redo.Steps[0].Kind, EAssetOpStep::CopyFile);
		ASSERT_TRUE(world.IsOldThere());
		world.Tree.Writer->SetStopAfterStepForTest(0u);
		SAssetWriteReport report;
		(void)world.Tree.Writer->Run(redo, report);
		ASSERT_TRUE(world.Tree.JournalExists());
		const FString before = world.Tree.Read("/Project/Нова.png.meta");
		const FString now = since == KeptIsGone
			? before
			: world.MakeTaker(
				since == ChangedAndHasIt ? std::vector<SGuid> { world.Old } : std::vector<SGuid>(), { "отримано" });
		world.Tree.Write("/Project/Нова.png.meta", now);
		if (since == KeptIsGone)
		{
			ASSERT_TRUE(platform::RemoveTree(GetUndoFolder(world.Tree.Tree.ProjectDir(), undo.Id)));
		}
		SAssetWriteReport rolled;
		FString error;
		EXPECT_TRUE(world.Tree.MakeWriter()->RollForward(rolled, &error)) << error.CStr();
		EXPECT_EQ(world.Tree.Read("/Project/Нова.png.meta"), now);
		EXPECT_EQ(world.IsOldThere(), since != ChangedAndHasIt);
		EXPECT_EQ(world.Tree.Exists("/Project/Стара.png.meta"), since != ChangedAndHasIt);
		EXPECT_FALSE(world.Tree.JournalExists());
	}
}

// Without a crash too, once a part of the redo is done.
TEST(AssetWriterTest, AnAssetWhoseIdentityNobodyTookOverIsNotTrashedByARedo)
{
	Takeover_T world("Повтор посередині");
	SAssetMeta other;
	other.Guid = SGuid::NewRandom();
	const FString otherMeta = MakeMetaText(other.Guid);
	const SGuid third = SGuid::NewRandom();
	const FString thirdMeta = MakeMetaText(third);
	other.Aliases = { third };
	FString otherTaken;
	ASSERT_TRUE(EmitMeta(other, otherTaken));
	world.Tree.Write("/Project/Інша.png", "інша");
	world.Tree.Write("/Project/Інша.png.meta", otherMeta);
	world.Tree.Write("/Project/Третя.png", "третя");
	world.Tree.Write("/Project/Третя.png.meta", thirdMeta);
	std::vector<SAssetOpStep> steps = world.MakeSteps();
	steps.insert(steps.begin(), RewriteStep("/Project/Інша.png.meta", otherTaken, otherMeta));
	steps.push_back(FileStep(EAssetOpStep::Trash, "/Project/Третя.png", "третя"));
	steps.push_back(FileStep(EAssetOpStep::Trash, "/Project/Третя.png.meta", thirdMeta));
	const SAssetOp redo = RunAndTurnRound(world.Tree, RunAndTurnRound(world.Tree, MakeOp(steps)));

	const FString saved = world.MakeTaker({}, { "збережено" });
	world.Tree.Vcs.SetDuringNextCheckOut([&] { world.Tree.Write("/Project/Нова.png.meta", saved); });
	SAssetWriteReport report;
	EXPECT_NE(world.Tree.Writer->Run(redo, report).Error, EVcsError::None);
	EXPECT_TRUE(report.bStale);
	EXPECT_TRUE(world.IsOldThere());
	EXPECT_EQ(world.Tree.Read("/Project/Нова.png.meta"), saved);
	EXPECT_EQ(world.Tree.Read("/Project/Інша.png.meta"), otherTaken);
	EXPECT_FALSE(world.Tree.Exists("/Project/Третя.png"));
	EXPECT_FALSE(world.Tree.Exists("/Project/Третя.png.meta"));
	EXPECT_FALSE(world.Tree.JournalExists());
}

// A rewrite matched its prior bytes, which prove the meta is there: its source is never looked for. An orphan meta's
// rewrite (resave --metas, a broken orphan's KeepAlias) is written, where only a create of one would pair with nothing.
TEST(AssetWriterTest, ARewriteOfAnOrphanMetaIsWrittenThoughItHasNoSource)
{
	CWriterTree tree("Сирота");
	const FString before = MakeMetaText(SGuid::NewRandom());
	tree.Write("/Project/Gone.png.meta", before);
	const FString after = MakeMetaText(SGuid::NewRandom(), { "/Project/old.png" });
	SAssetWriteReport report;
	const SVcsResult result =
		tree.Writer->Run(MakeOp({ RewriteStep("/Project/Gone.png.meta", after, before) }), report);
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_FALSE(report.bStale);
	EXPECT_EQ(tree.Read("/Project/Gone.png.meta"), after);
}

// On a case-sensitive mount a meta the scan pairs by the fold ("rock.PNG.meta" beside "Rock.png") is rewritten, a
// folder in another spelling of a create's meta is no file (as the planner, which skips folders, sees it), and a file
// in another spelling still stops the create.
TEST(AssetWriterTest, OnACaseSensitiveMountTheFoldPairsAMetaAndAFolderIsNoFile)
{
	CWriterTree tree("Регістр літер");
	if (!test::discovery::MakeCaseSensitive(tree.Tree.ProjectContent()))
	{
		GTEST_SKIP() << "the per-directory case-sensitive attribute cannot be set here";
	}
	tree.Mounts = test::meta::ResolveMounts(
		tree.Tree.EngineDir(), tree.Tree.EngineContent(), tree.Tree.EngineConfig(), tree.Tree.ProjectDir());
	tree.Writer = tree.MakeWriter();
	ASSERT_TRUE(tree.Mounts.Find("Project")->Volume.bCaseSensitive);

	tree.Write("/Project/Rock.png", "png");
	const FString before = MakeMetaText(SGuid::NewRandom());
	tree.Write("/Project/rock.PNG.meta", before);
	const FString after = MakeMetaText(SGuid::NewRandom(), { "/Project/old.png" });
	SAssetWriteReport report;
	SVcsResult result = tree.Writer->Run(MakeOp({ RewriteStep("/Project/rock.PNG.meta", after, before) }), report);
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_FALSE(report.bStale);
	EXPECT_EQ(tree.Read("/Project/rock.PNG.meta"), after);

	tree.Write("/Project/a.png", "png");
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::create_directory(tree.Abs("/Project/a.png.META"), ec));
	result = tree.Writer->Run(MakeOp({ WriteStep("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom())) }), report);
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_FALSE(report.bStale) << "a folder in another spelling is never stale on every pass";
	EXPECT_TRUE(tree.IsSpelled("/Project/a.png.meta"));

	tree.Write("/Project/b.png", "png");
	tree.Write("/Project/b.PNG.META", MakeMetaText(SGuid::NewRandom()));
	EXPECT_NE(
		tree.Writer->Run(MakeOp({ WriteStep("/Project/b.png.meta", MakeMetaText(SGuid::NewRandom())) }), report).Error,
		EVcsError::None);
	EXPECT_TRUE(report.bStale);
	EXPECT_FALSE(tree.IsSpelled("/Project/b.png.meta"));
}

// A log of an earlier engine does not say what a write found. Where the file that it was to write over did not come, because
// somebody else's is there, the write is not made over that one.
TEST(AssetWriterTest, AnUncheckedWriteFollowsTheMoveOfItsFile)
{
	for (const bool bTheirs : { true, false })
	{
		SCOPED_TRACE(bTheirs);
		CWriterTree tree("Старий журнал");
		tree.Write("/Project/a.png.meta", "old");
		if (bTheirs)
		{
			tree.Write("/Project/b.png.meta", "theirs");
		}
		SOpJournalEntry entry;
		entry.Op = MakeOp({
			PathStep(EAssetOpStep::Move, "/Project/a.png.meta", "/Project/b.png.meta"),
			WriteStep("/Project/b.png.meta", "new")
		});
		entry.Op.Steps[1].Prior = EAssetOpPrior::Unchecked;
		{
			COpJournal journal(tree.Writer->GetJournalPath());
			FString error;
			ASSERT_TRUE(journal.Begin(entry, &error)) << error.CStr();
		}
		SAssetWriteReport report;
		ASSERT_TRUE(tree.Writer->RollForward(report));
		EXPECT_EQ(tree.Read("/Project/b.png.meta"), bTheirs ? "theirs" : "new");
		EXPECT_EQ(tree.Exists("/Project/a.png.meta"), bTheirs);
		EXPECT_EQ(
			report.Results,
			std::vector<AssetStepResult_E>(2u, bTheirs ? AssetStepResult_E::Skipped : AssetStepResult_E::Ran));
	}
}

TEST(AssetWriterTest, AnOpWithoutAPreconditionIsRefusedOnItsFirstRun)
{
	CWriterTree tree("Без умови");
	tree.Write("/Project/a.png", "png");
	SAssetOpStep step = WriteStep("/Project/a.png.meta", MakeMetaText(SGuid::NewRandom()));
	step.Prior = EAssetOpPrior::Unchecked;
	SAssetWriteReport report;
	EXPECT_NE(tree.Writer->Run(MakeOp({ step }), report).Error, EVcsError::None);
	EXPECT_FALSE(report.bChangedDisk);
	EXPECT_FALSE(tree.Exists("/Project/a.png.meta"));
}


// ---------------- Copies, folders, and files that were saved since ----------------


namespace
{
// One row of the design's table (§4.6): what a copy finds at its target and at its source, and what comes of it.
struct CopyRow_D
{
	const char* Name;
	bool bReplaces = false;         // Prior Holds "old", else Absent
	const char* Target = nullptr;   // what is there by now; nullptr: nothing
	const char* Source = "new";
	bool bRuns = false;   // on a first run; else the op is stale and the target stays as it is
	AssetStepResult_E Replayed = AssetStepResult_E::Skipped;
};


constexpr CopyRow_D kCopyRows[] = {
	{ "nothing there", false, nullptr, "new", true, AssetStepResult_E::Ran },
	{ "the copy's bytes there", false, "new", "new", false, AssetStepResult_E::AlreadySo },
	{ "another file there", false, "other", "new", false, AssetStepResult_E::Skipped },
	{ "the bytes to replace", true, "old", "new", true, AssetStepResult_E::Ran },
	{ "replaced already", true, "new", "new", false, AssetStepResult_E::AlreadySo },
	{ "saved since", true, "other", "new", false, AssetStepResult_E::Skipped },
	{ "the file to replace gone", true, nullptr, "new", false, AssetStepResult_E::Skipped },
	{ "the source gone", false, nullptr, nullptr, false, AssetStepResult_E::Skipped },
	{ "the source saved since", false, nullptr, "newer", false, AssetStepResult_E::Skipped },
	{ "the source gone, a file to replace", true, "old", nullptr, false, AssetStepResult_E::Skipped }
};


void SetFile (const CWriterTree& Tree, FStringView Path, const char* Text)
{
	if (Text != nullptr)
	{
		Tree.Write(Path, Text);
	}
	else
	{
		platform::RemoveFile(Tree.Abs(Path));
	}
}

// A create's meta comes with its copy; a replaced asset keeps its own.
SAssetOp MakeCopyOp (const CopyRow_D& Row, const FString& Meta)
{
	if (Row.bReplaces)
	{
		return MakeOp({ CopyStep("/Project/from.png", "/Project/to.png", "new", "old") });
	}
	return MakeOp({
		CopyStep("/Project/from.png", "/Project/to.png", "new"), WriteStep("/Project/to.png.meta", Meta)
	});
}

void PrepareCopy (const CWriterTree& Tree, const CopyRow_D& Row)
{
	Tree.Write("/Project/from.png", "new");
	if (Row.bReplaces)
	{
		Tree.Write("/Project/to.png", "old");
		Tree.Write("/Project/to.png.meta", "its own meta");
	}
}

[[nodiscard]] bool HasTemporaryFile (const std::filesystem::path& Folder)
{
	bool bFound = false;
	platform::EnumerateDirectory(Folder, [&bFound] (const platform::SDirectoryEntry& Entry)
	{
		bFound = bFound || Entry.Name.EndsWith(".tmp");
		return true;
	});
	return bFound;
}
}


// The file changed before the run (0), or after the op was checked, while a provider was asked (1).
TEST(AssetWriterTest, AFirstRunMakesACopyOnlyOfWhatWasPlannedAndOverWhatWasPlanned)
{
	for (const uint32 moment : { 0u, 1u })
	{
		for (const CopyRow_D& row : kCopyRows)
		{
			SCOPED_TRACE(FString::Format("{}, moment {}", row.Name, moment).CStr());
			CWriterTree tree("Копія, перший раз");
			PrepareCopy(tree, row);
			const FString meta = MakeMetaText(SGuid::NewRandom());
			const SAssetOp op = MakeCopyOp(row, meta);
			const auto change = [&tree, &row]
			{
				SetFile(tree, "/Project/to.png", row.Target);
				SetFile(tree, "/Project/from.png", row.Source);
			};
			if (moment == 0u)
			{
				change();
			}
			else
			{
				tree.Vcs.SetDuringNextCheckOut(change);
			}
			SAssetWriteReport report;
			const SVcsResult result = tree.Writer->Run(op, report);
			EXPECT_EQ(result.Error == EVcsError::None, row.bRuns) << result.Message.CStr();
			EXPECT_EQ(report.bStale, !row.bRuns);
			if (row.bRuns)
			{
				EXPECT_EQ(tree.Read("/Project/to.png"), "new");
				EXPECT_EQ(tree.Read("/Project/to.png.meta"), row.bReplaces ? FString("its own meta") : meta);
			}
			else
			{
				EXPECT_EQ(tree.Exists("/Project/to.png"), row.Target != nullptr);
				EXPECT_EQ(tree.Read("/Project/to.png"), row.Target != nullptr ? row.Target : "");
				EXPECT_EQ(tree.Exists("/Project/to.png.meta"), row.bReplaces)
					<< "a meta that was written for a copy that did not come is taken away again";
				for (const CRecordingVcsProvider::SCall& call : tree.Vcs.GetWriteCalls())
				{
					EXPECT_NE(call.Name, "Add");
				}
			}
			EXPECT_FALSE(HasTemporaryFile(tree.Tree.ProjectContent()));
			EXPECT_FALSE(tree.JournalExists());
		}
	}
}

// An undo of a move with a rewrite puts the older content over a file that it has moved back. Its process ends in that copy, and
// somebody deletes the file.
TEST(AssetWriterTest, AReplayOfACopyWhoseFileIsGoneLeavesNoHalfOfIt)
{
	CWriterTree tree("Пів копії");
	tree.Write("/Project/a.txt", "new");
	tree.Write("/Project/old.txt", "old");
	const SAssetOp op = MakeOp({
		PathStep(EAssetOpStep::Move, "/Project/a.txt", "/Project/b.txt"),
		CopyStep("/Project/old.txt", "/Project/b.txt", "old", "new")
	});
	tree.Writer->SetStopInCopyForTest(1u);
	EXPECT_NE(tree.Writer->Run(op).Error, EVcsError::None);
	ASSERT_TRUE(HasTemporaryFile(tree.Tree.ProjectContent()));
	ASSERT_TRUE(platform::RemoveFile(tree.Abs("/Project/b.txt")));
	SAssetWriteReport report;
	FString error;
	EXPECT_TRUE(tree.MakeWriter()->RollForward(report, &error)) << error.CStr();
	EXPECT_FALSE(HasTemporaryFile(tree.Tree.ProjectContent()));
}

TEST(AssetWriterTest, AReplayOfACopyFinishesOrKeepsWhatTheTableSays)
{
	for (const CopyRow_D& row : kCopyRows)
	{
		SCOPED_TRACE(row.Name);
		CWriterTree tree("Копія, повтор");
		PrepareCopy(tree, row);
		const FString meta = MakeMetaText(SGuid::NewRandom());
		const SAssetOp op = MakeCopyOp(row, meta);
		// The meta goes first, so the crash is between the two.
		tree.Writer->SetStopAfterStepForTest(row.bReplaces ? 0u : 1u);
		EXPECT_NE(tree.Writer->Run(op).Error, EVcsError::None);
		SetFile(tree, "/Project/to.png", row.Target);
		SetFile(tree, "/Project/from.png", row.Source);

		tree.Vcs.ClearCalls();
		SAssetWriteReport report;
		FString error;
		ASSERT_TRUE(tree.MakeWriter()->RollForward(report, &error)) << error.CStr();
		EXPECT_EQ(report.Results.back(), row.Replayed);
		const bool bKept = row.Replayed == AssetStepResult_E::Skipped;
		EXPECT_EQ(report.bStale, bKept);
		EXPECT_EQ(tree.Read("/Project/to.png"), bKept ? (row.Target != nullptr ? row.Target : "") : "new");
		EXPECT_EQ(tree.Exists("/Project/to.png"), !bKept || row.Target != nullptr);
		EXPECT_EQ(tree.Exists("/Project/to.png.meta"), row.bReplaces || !bKept);
		if (bKept && !row.bReplaces)
		{
			EXPECT_EQ(Sorted(report.Changed), Sorted({ "/Project/to.png", "/Project/to.png.meta" }));
			EXPECT_EQ(report.Results.front(), AssetStepResult_E::Skipped);
		}
		std::vector<FString> added;
		for (const CRecordingVcsProvider::SCall& call : tree.Vcs.GetWriteCalls())
		{
			added.insert(added.end(), call.Name == "Add" ? call.Files.begin() : call.Files.end(), call.Files.end());
		}
		EXPECT_EQ(
			Sorted(added),
			bKept || row.bReplaces
				? std::vector<FString>()
				: Sorted({ tree.VcsPath("/Project/to.png"), tree.VcsPath("/Project/to.png.meta") }));
		EXPECT_FALSE(HasTemporaryFile(tree.Tree.ProjectContent()));
		EXPECT_FALSE(tree.JournalExists());
	}
}

// A meta that somebody wrote over the op's own is not the op's to take away.
TEST(AssetWriterTest, AMetaThatWasWrittenOverStaysWhenItsCopyIsLeftOut)
{
	CWriterTree tree("Чужа мета");
	tree.Write("/Project/from.png", "new");
	tree.Writer->SetStopAfterStepForTest(1u);
	EXPECT_NE(tree.Writer->Run(MakeCopyOp(kCopyRows[0], "the op's")).Error, EVcsError::None);
	EXPECT_EQ(tree.Read("/Project/to.png.meta"), "the op's");
	tree.Write("/Project/to.png", "other");
	tree.Write("/Project/to.png.meta", "theirs");
	ASSERT_TRUE(tree.MakeWriter()->RollForward());
	EXPECT_EQ(tree.Read("/Project/to.png"), "other");
	EXPECT_EQ(tree.Read("/Project/to.png.meta"), "theirs");
}

// A file that was saved since the plan is neither moved nor thrown away, and its meta stays with it.
TEST(AssetWriterTest, AFileSavedSinceThePlanIsNotMovedOrTrashed)
{
	const auto prepare = [] (const CWriterTree& Tree)
	{
		for (const FStringView name : { "a", "b" })
		{
			Tree.Write(FString::Format("/Project/{}.png", name), name);
			Tree.Write(FString::Format("/Project/{}.png.meta", name), FString::Format("meta of {}", name));
		}
	};
	const SAssetOp move = MakeOp({
		FileStep(EAssetOpStep::Move, "/Project/a.png", "a", "/Project/c.png"),
		FileStep(EAssetOpStep::Move, "/Project/a.png.meta", "meta of a", "/Project/c.png.meta"),
		FileStep(EAssetOpStep::Move, "/Project/b.png", "b", "/Project/d.png"),
		FileStep(EAssetOpStep::Move, "/Project/b.png.meta", "meta of b", "/Project/d.png.meta")
	});
	const SAssetOp trash = MakeOp({
		FileStep(EAssetOpStep::Trash, "/Project/a.png", "a"),
		FileStep(EAssetOpStep::Trash, "/Project/a.png.meta", "meta of a"),
		FileStep(EAssetOpStep::Trash, "/Project/b.png", "b"),
		FileStep(EAssetOpStep::Trash, "/Project/b.png.meta", "meta of b")
	});
	for (const SAssetOp* op : { &move, &trash })
	{
		SCOPED_TRACE(op == &move ? "move" : "trash");
		{
			CWriterTree tree("Збережено, перший раз");
			prepare(tree);
			tree.Write("/Project/b.png", "saved since");
			SAssetWriteReport report;
			EXPECT_NE(tree.Writer->Run(*op, report).Error, EVcsError::None);
			EXPECT_TRUE(report.bStale);
			EXPECT_FALSE(report.bChangedDisk);
			EXPECT_EQ(report.Changed, std::vector<FString> { "/Project/b.png" });
			EXPECT_TRUE(tree.Exists("/Project/a.png")) << "not half the op";
			EXPECT_TRUE(tree.Vcs.GetCalls().empty());
		}
		CWriterTree tree("Збережено, повтор");
		prepare(tree);
		tree.Writer->SetStopAfterStepForTest(0u);
		EXPECT_NE(tree.Writer->Run(*op).Error, EVcsError::None);
		tree.Write("/Project/b.png", "saved since");
		SAssetWriteReport report;
		ASSERT_TRUE(tree.MakeWriter()->RollForward(report));
		EXPECT_TRUE(report.bStale);
		EXPECT_EQ(Sorted(report.Changed), Sorted({ "/Project/b.png", "/Project/b.png.meta" }));
		EXPECT_EQ(
			report.Results,
			(std::vector<AssetStepResult_E> {
				AssetStepResult_E::Ran, AssetStepResult_E::Ran, AssetStepResult_E::Skipped, AssetStepResult_E::Skipped
			}));
		EXPECT_FALSE(tree.Exists("/Project/a.png"));
		EXPECT_EQ(tree.Read("/Project/b.png"), "saved since");
		EXPECT_EQ(tree.Read("/Project/b.png.meta"), "meta of b") << "the two stay together";
		EXPECT_FALSE(tree.Exists("/Project/d.png.meta"));
	}
}

// The two halves of an asset are told by the fold, as the registry pairs them: "B.PNG.META" is b.png's.
TEST(AssetWriterTest, AMetaInAnotherCaseStaysWithItsFileToo)
{
	const SAssetOp move = MakeOp({
		FileStep(EAssetOpStep::Move, "/Project/b.png", "b", "/Project/d.png"),
		FileStep(EAssetOpStep::Move, "/Project/B.PNG.META", "meta of b", "/Project/d.png.meta")
	});
	const SAssetOp trash = MakeOp({
		FileStep(EAssetOpStep::Trash, "/Project/b.png", "b"),
		FileStep(EAssetOpStep::Trash, "/Project/B.PNG.META", "meta of b")
	});
	for (const SAssetOp* op : { &move, &trash })
	{
		SCOPED_TRACE(op == &move ? "move" : "trash");
		CWriterTree tree("Інший регістр");
		tree.Write("/Project/b.png", "b");
		tree.Write("/Project/B.PNG.META", "meta of b");
		tree.Writer->SetStopAfterStepForTest(0u);
		EXPECT_NE(tree.Writer->Run(*op).Error, EVcsError::None);
		tree.Write("/Project/b.png", "saved since");
		SAssetWriteReport report;
		ASSERT_TRUE(tree.MakeWriter()->RollForward(report));
		EXPECT_EQ(report.Results, std::vector<AssetStepResult_E>(2u, AssetStepResult_E::Skipped));
		EXPECT_EQ(tree.Read("/Project/b.png"), "saved since");
		EXPECT_TRUE(tree.IsSpelled("/Project/B.PNG.META"));
		EXPECT_FALSE(tree.Exists("/Project/d.png.meta"));
	}
}

// Between the check and the first step somebody deletes a meta and writes another one where it was to go. That is no move of
// the op's, so its source stays too, and an undo has nothing to take apart.
TEST(AssetWriterTest, AFirstRunTakesNobodyElsesFileForTheOneItWasToMove)
{
	CWriterTree tree("Чужа на місці");
	tree.Write("/Project/a.png", "a");
	tree.Write("/Project/a.png.meta", "meta");
	const SAssetOp op = MakeOp({
		FileStep(EAssetOpStep::Move, "/Project/a.png", "a", "/Project/b.png"),
		FileStep(EAssetOpStep::Move, "/Project/a.png.meta", "meta", "/Project/b.png.meta"),
		RewriteStep("/Project/b.png.meta", "meta with a former path", "meta")
	});
	tree.Vcs.SetDuringNextCheckOut([&tree]
	{
		platform::RemoveFile(tree.Abs("/Project/a.png.meta"));
		tree.Write("/Project/b.png.meta", "theirs");
	});
	SAssetWriteReport report;
	EXPECT_NE(tree.Writer->Run(op, report).Error, EVcsError::None);
	EXPECT_TRUE(report.bStale);
	EXPECT_FALSE(report.bChangedDisk);
	EXPECT_EQ(tree.Read("/Project/a.png"), "a");
	EXPECT_FALSE(tree.Exists("/Project/b.png"));
	EXPECT_EQ(tree.Read("/Project/b.png.meta"), "theirs");
	EXPECT_FALSE(tree.JournalExists());
}

// After a crash somebody makes a new file under the old name of one that has moved: the move is done, and the new file is
// theirs.
TEST(AssetWriterTest, AReplayTellsAMovedFileFromANewOneUnderItsOldName)
{
	CWriterTree tree("Нова під старим іменем");
	tree.Write("/Project/a.png", "a");
	tree.Write("/Project/a.png.meta", "meta of a");
	tree.Writer->SetStopAfterStepForTest(3u);
	EXPECT_NE(
		tree.Writer->Run(MakeOp({
			FileStep(EAssetOpStep::Move, "/Project/a.png", "a", "/Project/c.png"),
			FileStep(EAssetOpStep::Move, "/Project/a.png.meta", "meta of a", "/Project/c.png.meta"),
			RewriteStep("/Project/c.png.meta", "meta of c", "meta of a"), WriteStep("/Project/z.txt", "z")
		})).Error,
		EVcsError::None);
	tree.Write("/Project/a.png", "new");
	tree.Write("/Project/a.png.meta", "new meta");
	SAssetWriteReport report;
	ASSERT_TRUE(tree.MakeWriter()->RollForward(report));
	EXPECT_FALSE(report.bStale);
	EXPECT_EQ(
		report.Results,
		(std::vector<AssetStepResult_E> {
			AssetStepResult_E::AlreadySo, AssetStepResult_E::AlreadySo, AssetStepResult_E::AlreadySo,
			AssetStepResult_E::Ran
		}));
	EXPECT_EQ(tree.Read("/Project/a.png"), "new");
	EXPECT_EQ(tree.Read("/Project/c.png"), "a");
	EXPECT_EQ(tree.Read("/Project/c.png.meta"), "meta of c");
}

TEST(AssetWriterTest, AnOpMakesItsFoldersAndRemovesOnlyThoseItEmptied)
{
	CWriterTree tree("Теки");
	tree.Write("/Project/Стара/a.png", "a");
	tree.Write("/Project/Повна/b.png", "b");
	tree.Write("/Project/Повна/c.png", "c");
	ASSERT_TRUE(platform::MakeFolder(tree.Abs("/Project/Є")));
	SAssetWriteReport report;
	const SAssetOp op = MakeOp({
		PathStep(EAssetOpStep::MakeFolder, "/Project/Нова"), PathStep(EAssetOpStep::MakeFolder, "/Project/Нова/Глибше"),
		PathStep(EAssetOpStep::MakeFolder, "/Project/Є"),
		FileStep(EAssetOpStep::Move, "/Project/Стара/a.png", "a", "/Project/Нова/Глибше/a.png"),
		FileStep(EAssetOpStep::Move, "/Project/Повна/b.png", "b", "/Project/Нова/b.png"),
		PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Стара"),
		PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Повна"),
		PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Нема")
	});
	const SVcsResult result = tree.Writer->Run(op, report);
	ASSERT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_EQ(
		report.Results,
		(std::vector<AssetStepResult_E> {
			AssetStepResult_E::Ran, AssetStepResult_E::Ran, AssetStepResult_E::AlreadySo, AssetStepResult_E::Ran,
			AssetStepResult_E::Ran, AssetStepResult_E::Ran, AssetStepResult_E::Skipped, AssetStepResult_E::AlreadySo
		}));
	EXPECT_FALSE(report.bStale) << "a folder that still holds something is nothing to tell of";
	EXPECT_EQ(tree.Read("/Project/Нова/Глибше/a.png"), "a");
	EXPECT_FALSE(platform::Stat(tree.Abs("/Project/Стара")).has_value());
	EXPECT_EQ(tree.Read("/Project/Повна/c.png"), "c");

	// An op that is given up takes the folders it made with it.
	tree.Vcs.Refuse("Move", EVcsError::LockedByOther);
	EXPECT_NE(
		tree.Writer->Run(
			MakeOp({
				PathStep(EAssetOpStep::MakeFolder, "/Project/Ще"),
				PathStep(EAssetOpStep::MakeFolder, "/Project/Ще/Одна"),
				FileStep(EAssetOpStep::Move, "/Project/Нова/b.png", "b", "/Project/Ще/Одна/b.png")
			}),
			report).Error,
		EVcsError::None);
	EXPECT_FALSE(report.bLeftUnfinished);
	EXPECT_FALSE(tree.JournalExists());
	EXPECT_FALSE(platform::Stat(tree.Abs("/Project/Ще")).has_value());
}

// Whoever holds a file so that it cannot be moved, replaced or deleted stops the op before its first write, not in the middle.
TEST(AssetWriterTest, AFileHeldOpenElsewhereRefusesTheOpBeforeItsFirstWrite)
{
	CWriterTree tree("Зайнятий");
	for (const FStringView name : { "a", "held" })
	{
		tree.Write(FString::Format("/Project/{}.png", name), name);
	}
	std::ifstream holder(tree.Abs("/Project/held.png"));   // shares reading and writing, not deleting
	ASSERT_TRUE(holder.is_open());
	const std::vector<SAssetOp> ops = {
		MakeOp({
			FileStep(EAssetOpStep::Move, "/Project/a.png", "a", "/Project/c.png"),
			FileStep(EAssetOpStep::Move, "/Project/held.png", "held", "/Project/d.png")
		}),
		MakeOp({
			FileStep(EAssetOpStep::Trash, "/Project/a.png", "a"),
			FileStep(EAssetOpStep::Trash, "/Project/held.png", "held")
		}),
		MakeOp({
			RewriteStep("/Project/a.png", "saved", "a"), RewriteStep("/Project/held.png", "saved", "held")
		}),
		MakeOp({
			PathStep(EAssetOpStep::MakeFolder, "/Project/Нова"), CopyStep("/Project/a.png", "/Project/Нова/a.png", "a"),
			CopyStep("/Project/a.png", "/Project/held.png", "a", "held")
		})
	};
	for (size_t index = 0u; index < ops.size(); ++index)
	{
		SAssetWriteReport report;
		const SVcsResult result = tree.Writer->Run(ops[index], report);
		EXPECT_NE(result.Error, EVcsError::None) << index;
		EXPECT_EQ(result.Message, "another program has '/Project/held.png' open") << index;
		EXPECT_FALSE(report.bStale) << index;
		EXPECT_FALSE(report.bChangedDisk) << index;
	}
	EXPECT_EQ(tree.Read("/Project/a.png"), "a");
	EXPECT_FALSE(tree.Exists("/Project/c.png"));
	EXPECT_FALSE(platform::Stat(tree.Abs("/Project/Нова")).has_value());
	EXPECT_TRUE(tree.Vcs.GetCalls().empty()) << "not even a check-out";
	EXPECT_FALSE(tree.JournalExists());

	holder.close();
	EXPECT_EQ(tree.Writer->Run(ops[0]).Error, EVcsError::None);
}

// What the program that holds the file saves while the write waits for it is kept, also when it says what the op says. One that
// lets go of it as it was does not stop the write.
TEST(AssetWriterTest, AWriteKeepsWhatIsSavedWhileItWaitsForTheFile)
{
	for (const char* const saved : { "saved since", "new", "" })
	{
		SCOPED_TRACE(saved);
		CWriterTree tree("Чекає на файл");
		tree.Write("/Project/a.txt", "old");
		HANDLE holder = INVALID_HANDLE_VALUE;
		std::thread saves;
		tree.Vcs.SetDuringNextCheckOut([&]
		{
			// Shares reading and writing, not deleting: a rename over the file waits until it is let go.
			holder = CreateFileW(
				tree.Abs("/Project/a.txt").c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			saves = std::thread([&holder, saved]
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(300));
				DWORD written = 0u;
				if (*saved != '\0')
				{
					(void)WriteFile(holder, saved, static_cast<DWORD>(std::strlen(saved)), &written, nullptr);
				}
				CloseHandle(holder);
			});
		});
		SAssetWriteReport report;
		const SVcsResult result = tree.Writer->Run(MakeOp({ RewriteStep("/Project/a.txt", "new", "old") }), report);
		if (saves.joinable())
		{
			saves.join();
		}
		ASSERT_NE(holder, INVALID_HANDLE_VALUE);
		const bool bTheirs = FStringView(saved) == "saved since";
		EXPECT_EQ(tree.Read("/Project/a.txt"), bTheirs ? "saved since" : "new");
		EXPECT_EQ(result.Error == EVcsError::None, !bTheirs) << result.Message.CStr();
		EXPECT_EQ(report.bStale, bTheirs);
		EXPECT_FALSE(report.bLeftUnfinished);
		EXPECT_FALSE(tree.JournalExists());
		EXPECT_EQ(
			report.Results,
			std::vector<AssetStepResult_E> {
				bTheirs ? AssetStepResult_E::Skipped
					: *saved != '\0' ? AssetStepResult_E::AlreadySo
					: AssetStepResult_E::Ran
			});
	}
}

// A file that nobody can read just now has not changed: the write is refused, and not given back as if somebody had saved the
// file, for which a person would be told to take that version. After a crash it waits in the journal until it can be read.
TEST(AssetWriterTest, AFileThatCannotBeReadIsNotTakenForAChangedOne)
{
	const auto hold = [] (const CWriterTree& Tree)
	{
		const HANDLE holder = CreateFileW(
			Tree.Abs("/Project/a.txt").c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
			nullptr);
		EXPECT_NE(holder, INVALID_HANDLE_VALUE);
		return holder;
	};
	for (const bool bDuringTheRun : { false, true })
	{
		SCOPED_TRACE(bDuringTheRun ? "held during the check-out" : "held before");
		CWriterTree tree("Не читається");
		tree.Write("/Project/a.txt", "old");
		HANDLE holder = INVALID_HANDLE_VALUE;
		if (bDuringTheRun)
		{
			tree.Vcs.SetDuringNextCheckOut([&] { holder = hold(tree); });
		}
		else
		{
			holder = hold(tree);
		}
		SAssetWriteReport report;
		const SVcsResult result = tree.Writer->Run(MakeOp({ RewriteStep("/Project/a.txt", "new", "old") }), report);
		CloseHandle(holder);
		EXPECT_NE(result.Error, EVcsError::None);
		EXPECT_EQ(result.Message, "cannot write '/Project/a.txt': another program has it open");
		EXPECT_FALSE(report.bStale);
		EXPECT_FALSE(report.bChangedDisk);
		EXPECT_FALSE(report.bLeftUnfinished);
		EXPECT_FALSE(tree.JournalExists());
		EXPECT_EQ(tree.Read("/Project/a.txt"), "old");
	}

	CWriterTree tree("Не читається після збою");
	tree.Write("/Project/a.txt", "old");
	tree.Writer->SetStopAfterStepForTest(0u);
	(void)tree.Writer->Run(MakeOp({ RewriteStep("/Project/a.txt", "new", "old") }));
	const HANDLE holder = hold(tree);
	SAssetWriteReport report;
	EXPECT_FALSE(tree.MakeWriter()->RollForward(report));
	CloseHandle(holder);
	EXPECT_TRUE(report.bLeftUnfinished);
	EXPECT_TRUE(tree.JournalExists());
	EXPECT_TRUE(tree.MakeWriter()->RollForward(report));
	EXPECT_EQ(tree.Read("/Project/a.txt"), "new");
}

// An op that ended with nothing done never runs later. Whoever reads its journal just then, without sharing its deletion, is
// waited for; if that takes too long, the op is unfinished, and says so, for somebody to end it.
TEST(AssetWriterTest, ARefusedOpNeverRunsLaterThoughSomebodyHoldsItsJournal)
{
	for (const bool bLetsGo : { true, false })
	{
		SCOPED_TRACE(bLetsGo ? "for a moment" : "for long");
		CWriterTree tree("Хтось читає журнал");
		tree.Write("/Project/a.png", "a");
		HANDLE holder = INVALID_HANDLE_VALUE;
		std::thread reads;
		tree.Vcs.SetDuringNextDelete([&]
		{
			holder = CreateFileW(
				tree.Writer->GetJournalPath().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
				OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (bLetsGo)
			{
				reads = std::thread([&holder]
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(200));
					CloseHandle(holder);
				});
			}
		});
		tree.Vcs.Refuse("Delete", EVcsError::LockedByOther);
		SAssetWriteReport report;
		const SVcsResult result =
			tree.Writer->Run(MakeOp({ FileStep(EAssetOpStep::Trash, "/Project/a.png", "a") }), report);
		if (reads.joinable())
		{
			reads.join();
		}
		ASSERT_NE(holder, INVALID_HANDLE_VALUE);
		EXPECT_EQ(result.Error, EVcsError::LockedByOther);
		EXPECT_FALSE(report.bChangedDisk);
		EXPECT_EQ(report.bLeftUnfinished, !bLetsGo);
		EXPECT_EQ(report.WhyUnfinished.Contains("cannot empty the operation journal"), !bLetsGo)
			<< report.WhyUnfinished.CStr();
		EXPECT_EQ(tree.JournalExists(), !bLetsGo);
		if (!bLetsGo)
		{
			CloseHandle(holder);
			SOpJournalEntry left;
			SAssetWriteReport ended;
			FString error;
			EXPECT_TRUE(tree.Writer->Abandon(left, ended, &error)) << error.CStr();
		}
		tree.Vcs.Refuse("Delete", EVcsError::None);
		EXPECT_EQ(tree.Writer->Run(MakeOp({ WriteStep("/Project/b.txt", "b") })).Error, EVcsError::None);
		EXPECT_TRUE(tree.Exists("/Project/a.png")) << "nobody asked for it a second time";
	}
}

// A verb has no "Retry" and no "Abandon": what it prints says that the refused op is still to run, and why.
TEST(AssetWriterTest, ARefusalSaysWhenTheOpIsLeftInTheJournalAllTheSame)
{
	CWriterTree tree("Відмова з журналом");
	tree.Write("/Project/a.png", "a");
	HANDLE holder = INVALID_HANDLE_VALUE;
	tree.Vcs.SetDuringNextDelete([&]
	{
		holder = CreateFileW(
			tree.Writer->GetJournalPath().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	});
	tree.Vcs.Refuse("Delete", EVcsError::LockedByOther);
	const SAssetOp op = MakeOp({ FileStep(EAssetOpStep::Trash, "/Project/a.png", "a") });
	const SAssetCommandResult left = RunAssetOp(*tree.Writer, op);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);
	CloseHandle(holder);
	ASSERT_TRUE(left.Report.bLeftUnfinished);
	ASSERT_EQ(left.Problems.size(), 1u);
	const FString& message = left.Problems.front().Message;
	EXPECT_TRUE(message.Contains(left.Report.WhyUnfinished)) << message.CStr();
	EXPECT_TRUE(message.EndsWith("; the operation is left for start-up to finish")) << message.CStr();

	SOpJournalEntry entry;
	SAssetWriteReport ended;
	ASSERT_TRUE(tree.Writer->Abandon(entry, ended));
	tree.Vcs.Refuse("Delete", EVcsError::LockedByOther);
	const SAssetCommandResult refused = RunAssetOp(*tree.Writer, op);
	ASSERT_EQ(refused.Problems.size(), 1u);
	EXPECT_TRUE(refused.Problems.front().Message.EndsWith("; nothing was written"))
		<< refused.Problems.front().Message.CStr();

	// Nobody refused this one: its second file is read by a program that shares no deletion, so that no rename replaces it.
	tree.Write("/Project/b.txt", "old");
	tree.Vcs.SetDuringNextCheckOut([&]
	{
		holder = CreateFileW(
			tree.Abs("/Project/b.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL, nullptr);
	});
	const SAssetCommandResult half = RunAssetOp(
		*tree.Writer, MakeOp({ WriteStep("/Project/c.txt", "new"), RewriteStep("/Project/b.txt", "new", "old") }));
	CloseHandle(holder);
	ASSERT_TRUE(half.Report.bLeftUnfinished);
	ASSERT_TRUE(half.Report.bChangedDisk);
	ASSERT_EQ(half.Problems.size(), 1u);
	EXPECT_TRUE(
		half.Problems.front().Message.EndsWith("; a part of it is done, and the rest is left for start-up to finish"))
		<< half.Problems.front().Message.CStr();
}

// A write may be told as failed and its bytes be there all the same: a rename that could not be flushed, or, as here, a program
// that held the file and saved the same. Then the disk has changed: the op is not given up but stays in the journal, and
// what a replay finds there is done. The log is an earlier engine's: a write that says what it found looks at the file again.
TEST(AssetWriterTest, AWriteThatFailedButIsThereLeavesTheOpUnfinished)
{
	CWriterTree tree("Є, хоч і не вийшло");
	tree.Write("/Project/a.txt", "old");
	SOpJournalEntry entry;
	entry.Op = MakeOp({ WriteStep("/Project/a.txt", "new") });
	entry.Op.Steps[0].Prior = EAssetOpPrior::Unchecked;
	{
		COpJournal journal(tree.Writer->GetJournalPath());
		FString error;
		ASSERT_TRUE(journal.Begin(entry, &error)) << error.CStr();
	}
	HANDLE holder = INVALID_HANDLE_VALUE;
	std::thread writes;
	tree.Vcs.SetDuringNextCheckOut([&]
	{
		// Shares reading and writing, not deleting: a rename over the file waits for it, and gives up.
		holder = CreateFileW(
			tree.Abs("/Project/a.txt").c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		writes = std::thread([&holder]
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
			DWORD written = 0u;
			(void)WriteFile(holder, "new", 3u, &written, nullptr);
		});
	});
	SAssetWriteReport report;
	const bool bFinished = tree.Writer->RollForward(report);
	ASSERT_TRUE(writes.joinable());
	writes.join();
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);
	CloseHandle(holder);
	EXPECT_FALSE(bFinished);
	EXPECT_EQ(tree.Read("/Project/a.txt"), "new");
	EXPECT_TRUE(report.bChangedDisk);
	EXPECT_TRUE(report.bLeftUnfinished);
	EXPECT_EQ(report.Results, std::vector<AssetStepResult_E> { AssetStepResult_E::Ran });
	EXPECT_TRUE(tree.JournalExists());

	SAssetWriteReport rolled;
	ASSERT_TRUE(tree.MakeWriter()->RollForward(rolled));
	EXPECT_EQ(rolled.Results, std::vector<AssetStepResult_E> { AssetStepResult_E::AlreadySo });
}

// A file that nobody could delete again is never made, and the refusal has both numbers. A meta joins the file that is there.
TEST(AssetWriterTest, APathLongerThanTheTrashTakesRefusesTheOpBeforeItsFirstWrite)
{
	CWriterTree tree("Довгий");
	tree.Write("/Project/a.png", "a");
	const size_t limit = platform::GetTrashPathLimit();
	const size_t folder = tree.Abs("/Project/x").native().size() - 1u;
	const auto nameOfLength = [&] (size_t Length)
	{
		return FString::Format("/Project/{}.png", FString::Repeat("n", static_cast<uint32>(Length - folder - 4u)));
	};
	const FString longest = nameOfLength(limit);
	const FString tooLong = nameOfLength(limit + 1u);
	ASSERT_EQ(tree.Abs(tooLong).native().size(), limit + 1u);

	const std::vector<SAssetOp> ops = {
		MakeOp({ WriteStep("/Project/b.txt", "b"), WriteStep(tooLong, "x") }),
		MakeOp({ WriteStep("/Project/b.txt", "b"), CopyStep("/Project/a.png", tooLong, "a") }),
		MakeOp({ FileStep(EAssetOpStep::Move, "/Project/a.png", "a", tooLong) }),
		// The file itself would fit, the meta that comes with it not.
		MakeOp({ WriteStep(GetMetaPath(longest), "meta"), CopyStep("/Project/a.png", longest, "a") })
	};
	for (size_t index = 0u; index < ops.size(); ++index)
	{
		SAssetWriteReport report;
		const SVcsResult result = tree.Writer->Run(ops[index], report);
		EXPECT_NE(result.Error, EVcsError::None) << index;
		EXPECT_TRUE(result.Message.Contains(FString::Format("{}", limit))) << index << ": " << result.Message.CStr();
		EXPECT_EQ(result.Message.StartsWith("cannot move"), index == 2u) << result.Message.CStr();
		EXPECT_FALSE(report.bChangedDisk) << index;
	}
	EXPECT_FALSE(tree.Exists("/Project/b.txt"));
	EXPECT_TRUE(tree.Exists("/Project/a.png"));
	EXPECT_TRUE(tree.Vcs.GetCalls().empty());

	SVcsResult result = tree.Writer->Run(MakeOp({ CopyStep("/Project/a.png", longest, "a") }));
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	result = tree.Writer->Run(MakeOp({ WriteStep(GetMetaPath(longest), "meta") }));
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	// None's delete asks the same before it takes anything.
	const FString files[] = { tree.VcsPath("/Project/a.png"), tree.VcsPath(GetMetaPath(longest)) };
	CNoneVcsProvider none;
	result = none.Delete(files);
	EXPECT_NE(result.Error, EVcsError::None);
	EXPECT_TRUE(result.Message.Contains(FString::Format("{}", limit))) << result.Message.CStr();
	EXPECT_TRUE(tree.Exists("/Project/a.png")) << "all of the batch or nothing";
	// What is past the limit already may move, and so come nearer to it.
	const FString deeper = nameOfLength(limit + 20u);
	ASSERT_TRUE(platform::WriteFileAtomic(tree.Abs(deeper), FStringView("deep").AsBytes()));
	result = tree.Writer->Run(MakeOp({ FileStep(EAssetOpStep::Move, deeper, "deep", tooLong) }));
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_EQ(tree.Read(tooLong), "deep");
	platform::RemoveFile(tree.Abs(tooLong));
	platform::RemoveFile(tree.Abs(GetMetaPath(longest)));
}

// The journal's first frame names what the op plans and adds: one that does not fit is refused before anybody is asked.
TEST(AssetWriterTest, AnOpWithTooManyFilesForTheJournalIsRefused)
{
	CWriterTree tree("Забагато");
	SAssetOp op = MakeOp({ WriteStep("/Project/a.txt", "a") });
	op.PlannedGuids.resize(record_frames::MaxPayloadBytes / SGuid::Size);
	SAssetWriteReport report;
	const SVcsResult result = tree.Writer->Run(op, report);
	EXPECT_NE(result.Error, EVcsError::None);
	EXPECT_TRUE(result.Message.Contains("too many files for one operation: do it in parts")) << result.Message.CStr();
	EXPECT_FALSE(tree.Exists("/Project/a.txt"));
	EXPECT_TRUE(tree.Vcs.GetCalls().empty());
	EXPECT_FALSE(tree.JournalExists());
}

// A log in a format this engine does not know is a newer engine's unfinished work, not a torn tail: nothing is run over it.
TEST(AssetWriterTest, ANewerEnginesLogStaysAndRefusesTheNextOp)
{
	CWriterTree tree("Новіший журнал");
	SOpJournalEntry entry;
	entry.Op = MakeOp({ WriteStep("/Project/a.txt", "a") });
	const std::vector<uint8> known = EncodeOpJournalBegin(entry);
	std::vector<uint8> payload = { 200u };
	payload.resize(40u, uint8(1u));
	std::vector<uint8> bytes;
	record_frames::AppendFrame(bytes, 'B', payload);
	std::error_code ec;
	std::filesystem::create_directories(tree.Writer->GetJournalPath().parent_path(), ec);
	ASSERT_TRUE(platform::WriteFileBytes(tree.Writer->GetJournalPath(), bytes));

	const SVcsResult result = tree.Writer->Run(MakeOp({ WriteStep("/Project/b.txt", "b") }));
	EXPECT_NE(result.Error, EVcsError::None);
	EXPECT_TRUE(result.Message.Contains("newer engine")) << result.Message.CStr();
	EXPECT_FALSE(tree.Exists("/Project/b.txt"));
	FString error;
	EXPECT_FALSE(tree.Writer->RollForward(&error));
	EXPECT_TRUE(error.Contains("newer engine")) << error.CStr();
	error.Clear();
	EXPECT_FALSE(tree.Writer->GetUnfinished(&error).has_value());
	EXPECT_TRUE(error.Contains("newer engine")) << error.CStr();
	SOpJournalEntry left;
	SAssetWriteReport report;
	EXPECT_FALSE(tree.Writer->Abandon(left, report, &error)) << "nor can it be given up here";
	EXPECT_EQ(platform::ReadFileBytes(tree.Writer->GetJournalPath()), bytes);
}

// Abandon ends the op where it stands: the log is empty, no file changes, and what is done and what is not is told.
TEST(AssetWriterTest, AnAbandonedOpLeavesTheFilesAsTheyAreAndTellsWhatWasLeft)
{
	CWriterTree tree("Покинутий");
	tree.Write("/Project/a.png", "a");
	tree.Write("/Project/b.png", "b");
	const SAssetOp op = MakeOp({
		PathStep(EAssetOpStep::MakeFolder, "/Project/Нова"),
		FileStep(EAssetOpStep::Move, "/Project/a.png", "a", "/Project/Нова/a.png"),
		CopyStep("/Project/b.png", "/Project/Нова/b.png", "b"), FileStep(EAssetOpStep::Trash, "/Project/b.png.old", "x")
	});
	tree.Write("/Project/b.png.old", "x");
	tree.Writer->SetStopInCopyForTest(2u);
	EXPECT_NE(tree.Writer->Run(op).Error, EVcsError::None);
	EXPECT_TRUE(HasTemporaryFile(tree.Abs("/Project/Нова")));

	SOpJournalEntry left;
	SAssetWriteReport report;
	FString error;
	EXPECT_FALSE(tree.MakeWriter(false)->Abandon(left, report, &error)) << "only the lock holder ends it";
	ASSERT_TRUE(tree.MakeWriter()->Abandon(left, report, &error)) << error.CStr();
	EXPECT_EQ(left.Op.Id, op.Id);
	EXPECT_EQ(
		report.Results,
		(std::vector<AssetStepResult_E> {
			AssetStepResult_E::AlreadySo, AssetStepResult_E::AlreadySo, AssetStepResult_E::NotRun,
			AssetStepResult_E::NotRun
		}));
	EXPECT_FALSE(tree.JournalExists());
	EXPECT_FALSE(HasTemporaryFile(tree.Abs("/Project/Нова"))) << "half of a copy is no file of anybody's";
	EXPECT_EQ(tree.Read("/Project/Нова/a.png"), "a");
	EXPECT_FALSE(tree.Exists("/Project/Нова/b.png"));
	EXPECT_EQ(tree.Read("/Project/b.png.old"), "x");
	EXPECT_FALSE(tree.Writer->Abandon(left, report, &error)) << "nothing is unfinished";
	EXPECT_EQ(tree.Writer->Run(MakeOp({ WriteStep("/Project/c.txt", "c") })).Error, EVcsError::None);
}


// A process that ends in the middle of a write leaves a file ".<name>.<process>-<number>.tmp", which no version control system
// shows: with it no folder is empty.
TEST(AssetWriterTest, WhatAnEndedProcessLeftHalfWrittenGoesWithItsOperation)
{
	constexpr uint32 kEnded = 0xFFFFFFF0u;   // no process has it
	ASSERT_FALSE(platform::IsProcessAlive(kEnded));
	const FString own = FString::FromNumber(platform::GetCurrentProcessId());
	const FString ended = FString::FromNumber(kEnded);
	const FString longName = "Дуже довга назва, що не вміщається в назву незавершеного файлу цілком, бо та коротша.frt";
	const std::filesystem::path longPath = longName.ToPath();
	const FString kept = FString::FromPath(std::filesystem::path(longPath.native().substr(0u, 64u)));
	for (const bool bRetry : { true, false })
	{
		SCOPED_TRACE(bRetry ? "retried" : "abandoned");
		CWriterTree tree(bRetry ? "Далі" : "Кинуто");
		tree.Write("/Project/Стара/a.frt", "a");
		tree.Write("/Project/Стара/a.frt.meta", "meta");
		const SAssetOp op = MakeOp({
			PathStep(EAssetOpStep::MakeFolder, "/Project/Ззовні"), PathStep(EAssetOpStep::MakeFolder, "/Project/Нова"),
			PathStep(EAssetOpStep::MakeFolder, "/Project/Порожня"),
			FileStep(EAssetOpStep::Move, "/Project/Стара/a.frt", "a", "/Project/Нова/a.frt"),
			FileStep(EAssetOpStep::Move, "/Project/Стара/a.frt.meta", "meta", "/Project/Нова/a.frt.meta"),
			RewriteStep("/Project/Нова/a.frt.meta", "new", "meta"), WriteStep("/Project/Ззовні/" + longName, "long"),
			PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Стара")
		});
		tree.Writer->SetStopAfterStepForTest(5u);
		SAssetWriteReport first;
		const SVcsResult stopped = tree.Writer->Run(op, first);
		ASSERT_NE(stopped.Error, EVcsError::None);
		ASSERT_TRUE(first.bLeftUnfinished) << stopped.Message.CStr();

		const FString gone[] = {
			"/Project/Нова/.a.frt.meta." + ended + "-40.tmp", "/Project/Нова/.a.frt.meta." + ended + "-0.tmp",
			"/Project/Ззовні/." + kept + "." + ended + "-7.tmp"
		};
		for (const FString& file : gone)
		{
			tree.Write(file, "half");
		}
		// Of a process that is there; of another file; of no process; of a user.
		const FString stay[] = {
			"/Project/Нова/.a.frt.meta." + own + "-40.tmp", "/Project/Нова/.b.frt.meta." + ended + "-40.tmp",
			"/Project/Нова/.a.frt.meta." + ended + "-+4.tmp", "/Project/Нова/.a.frt.meta." + ended + ".tmp",
			"/Project/Нова/.a.frt.meta.4x-40.tmp", "/Project/Нова/a.frt.meta." + ended + "-40.tmp",
			"/Project/Нова/.a.frt.meta." + ended + "-40.tmp.txt"
		};
		for (const FString& file : stay)
		{
			tree.Write(file, "somebody's");
		}

		SAssetWriteReport report;
		SOpJournalEntry left;
		FString error;
		const std::unique_ptr<CAssetWriter> next = tree.MakeWriter();
		ASSERT_TRUE(bRetry ? next->RollForward(report, &error) : next->Abandon(left, report, &error)) << error.CStr();
		for (const FString& file : gone)
		{
			EXPECT_FALSE(tree.Exists(file)) << file.CStr();
		}
		for (const FString& file : stay)
		{
			EXPECT_TRUE(tree.Exists(file)) << file.CStr();
		}
		EXPECT_EQ(platform::Stat(tree.Abs("/Project/Ззовні")).has_value(), bRetry) << "made for a file that never came";
		EXPECT_TRUE(platform::Stat(tree.Abs("/Project/Порожня")).has_value()) << "asked for itself";
		EXPECT_EQ(platform::Stat(tree.Abs("/Project/Стара")).has_value(), !bRetry);
	}
}

// A folder that was there before the op is somebody's, though the op names it and it is empty.
TEST(AssetWriterTest, AnAbandonedOpLeavesTheFoldersThatItHasFound)
{
	CWriterTree tree("Чужа тека");
	std::error_code ec;
	std::filesystem::create_directories(tree.Abs("/Project/Чужа"), ec);
	ASSERT_FALSE(ec) << ec.message();
	tree.Writer->SetStopAfterStepForTest(2u);
	SAssetWriteReport first;
	const SVcsResult stopped = tree.Writer->Run(
		MakeOp({
			PathStep(EAssetOpStep::MakeFolder, "/Project/Чужа"),
			PathStep(EAssetOpStep::MakeFolder, "/Project/Чужа/Нова"),
			PathStep(EAssetOpStep::MakeFolder, "/Project/Чужа/Нова/Далі"),
			WriteStep("/Project/Чужа/Нова/Далі/a.txt", "a")
		}),
		first);
	ASSERT_TRUE(first.bLeftUnfinished) << stopped.Message.CStr();
	ASSERT_TRUE(platform::Stat(tree.Abs("/Project/Чужа/Нова")).has_value());
	ASSERT_FALSE(tree.Exists("/Project/Чужа/Нова/Далі/a.txt"));
	SAssetWriteReport report;
	SOpJournalEntry left;
	ASSERT_TRUE(tree.MakeWriter()->Abandon(left, report));
	EXPECT_FALSE(platform::Stat(tree.Abs("/Project/Чужа/Нова")).has_value()) << "made for a file that never came";
	EXPECT_TRUE(platform::Stat(tree.Abs("/Project/Чужа")).has_value());
}

// The number of a process is given again after it has ended.
TEST(AssetWriterTest, WhatAnEarlierProcessOfTheSameNumberLeftHalfWrittenGoesToo)
{
	CWriterTree tree("Той самий номер");
	tree.Writer->SetStopAfterStepForTest(2u);
	SAssetWriteReport first;
	const SVcsResult stopped = tree.Writer->Run(
		MakeOp({
			PathStep(EAssetOpStep::MakeFolder, "/Project/Нова"), WriteStep("/Project/b.txt", "b"),
			WriteStep("/Project/Нова/a.frt", "a")
		}),
		first);
	ASSERT_TRUE(first.bLeftUnfinished) << stopped.Message.CStr();
	const FString file = FString::Format("/Project/Нова/.a.frt.{}-3.tmp", platform::GetCurrentProcessId());
	tree.Write(file, "half");
	std::filesystem::last_write_time(
		tree.Abs(file), std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 30));
	SAssetWriteReport report;
	SOpJournalEntry left;
	ASSERT_TRUE(tree.MakeWriter()->Abandon(left, report));
	EXPECT_FALSE(platform::Stat(tree.Abs("/Project/Нова")).has_value());
}


namespace
{
// A function and no lambda: MSVC 14.38 gave a const integer that a lambda with this body initialized the value 0.
[[nodiscard]] uint64 GetCommittedBytes ()
{
	PROCESS_MEMORY_COUNTERS counters {};
	counters.cb = sizeof(counters);
	EXPECT_TRUE(K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)));
	return counters.PagefileUsage;
}
}


TEST(AssetWriterTest, ALargeCopyHoldsOnlyALittleOfItInMemory)
{
	CWriterTree tree("Велика копія");
	constexpr size_t kBytes = 256u * 1024u * 1024u;
	const std::filesystem::path source = tree.Tree / "велика.bin";
	hash::SContentHash hash;
	{
		std::vector<uint8> bytes(kBytes);
		for (size_t index = 0u; index < bytes.size(); index += 64u)
		{
			bytes[index] = static_cast<uint8>(index * 2654435761u >> 24u);
		}
		hash = hash::HashContent(bytes);
		ASSERT_TRUE(platform::WriteFileBytes(source, bytes));
	}
	const uint64 before = GetCommittedBytes();
	ASSERT_GT(before, 0u);
	std::atomic<bool> bDone = false;
	std::atomic<uint64> most = 0u;
	std::thread watcher([&]
	{
		while (!bDone)
		{
			most = std::max(most.load(), GetCommittedBytes());
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	});
	SAssetOpStep copy = CopyStep(FString::FromPath(source), "/Project/велика.bin", "");
	copy.Hash = hash;
	const SVcsResult result = tree.Writer->Run(MakeOp({ copy }));
	bDone = true;
	watcher.join();
	ASSERT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_EQ(std::filesystem::file_size(tree.Abs("/Project/велика.bin")), kBytes);
	EXPECT_LT(most.load(), before + 64u * 1024u * 1024u);
}


// ---------------- Every crash point of an op with copies ----------------


namespace
{
const FStringView kOutsideText = "from outside the project";

// Two copies into a new folder, one from outside, with their metas; a replaced file; an old folder emptied into the trash.
SAssetOp MakeEverythingOp (const std::filesystem::path& Outside)
{
	return MakeOp({
		PathStep(EAssetOpStep::MakeFolder, "/Project/Нова 新"),
		PathStep(EAssetOpStep::MakeFolder, "/Project/Нова 新/Глибше"),
		CopyStep("/Project/a.png", "/Project/Нова 新/Глибше/a копія.png", "a"),
		WriteStep("/Project/Нова 新/Глибше/a копія.png.meta", "meta of the copy"),
		CopyStep(FString::FromPath(Outside), "/Project/Нова 新/ззовні.png", kOutsideText),
		WriteStep("/Project/Нова 新/ззовні.png.meta", "meta of the import"),
		CopyStep(FString::FromPath(Outside), "/Project/b.png", kOutsideText, "b"),
		FileStep(EAssetOpStep::Trash, "/Project/Стара/c.png", "c"),
		FileStep(EAssetOpStep::Trash, "/Project/Стара/c.png.meta", "meta of c"),
		PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Стара")
	});
}

void PrepareEverything (const CWriterTree& Tree)
{
	Tree.Write("/Project/a.png", "a");
	Tree.Write("/Project/b.png", "b");
	Tree.Write("/Project/Стара/c.png", "c");
	Tree.Write("/Project/Стара/c.png.meta", "meta of c");
}

void ExpectEverythingDone (const CWriterTree& Tree)
{
	EXPECT_EQ(Tree.Read("/Project/a.png"), "a");
	EXPECT_EQ(Tree.Read("/Project/Нова 新/Глибше/a копія.png"), "a");
	EXPECT_EQ(Tree.Read("/Project/Нова 新/Глибше/a копія.png.meta"), "meta of the copy");
	EXPECT_EQ(Tree.Read("/Project/Нова 新/ззовні.png"), kOutsideText);
	EXPECT_EQ(Tree.Read("/Project/Нова 新/ззовні.png.meta"), "meta of the import");
	EXPECT_EQ(Tree.Read("/Project/b.png"), kOutsideText);
	EXPECT_FALSE(platform::Stat(Tree.Abs("/Project/Стара")).has_value());
	EXPECT_FALSE(HasTemporaryFile(Tree.Tree.ProjectContent()));
	EXPECT_FALSE(HasTemporaryFile(Tree.Abs("/Project/Нова 新")));
	EXPECT_FALSE(HasTemporaryFile(Tree.Abs("/Project/Нова 新/Глибше")));
	EXPECT_FALSE(Tree.JournalExists());
}

// "Core-Test --frt-test-child=asset-copy-kill <engine dir> <engine content> <engine config> <project dir> <file outside>
// <step>": runs the operation and stops in the middle of that copy, says so, and waits there to be killed.
int RunAssetCopyKill (std::span<const FString> Arguments)
{
	if (Arguments.size() < 6u)
	{
		return 2;
	}
	const CMountTable mounts = test::meta::ResolveMounts(
		Arguments[0].ToPath(), Arguments[1].ToPath(), Arguments[2].ToPath(), Arguments[3].ToPath());
	CRecordingVcsProvider vcs;
	SAssetWriterDesc desc;
	desc.Mounts = &mounts;
	desc.OwnerRoot = Arguments[3].ToPath();
	desc.Providers = { { ProjectMountId, &vcs } };
	desc.bHoldsLock = true;
	CAssetWriter writer(std::move(desc));
	writer.SetStopInCopyForTest(Arguments[5].ToUInt32().value_or(0u), []
	{
		std::fputs("stopped\n", stdout);
		std::fflush(stdout);
		for (;;)
		{
			std::this_thread::sleep_for(std::chrono::seconds(1));
		}
	});
	(void)writer.Run(MakeEverythingOp(Arguments[4].ToPath()));
	std::fputs("returned\n", stdout);
	return 3;
}

const bool kbAssetCopyKillRegistered = test::RegisterChildMode("asset-copy-kill", &RunAssetCopyKill);
}


TEST(AssetWriterTest, EveryCrashPointOfAnOperationWithCopiesRollsForward)
{
	// Where it stops: after a step, in the middle of a copy, or while the undo's files are kept.
	enum class Stop_E : uint8
	{
		AfterStep,
		InCopy,
		WhileKeeping
	};


	std::vector<std::pair<Stop_E, uint32>> stops;
	size_t stepCount = 0u;
	{
		CWriterTree probe("Кроки з копіями");
		const std::filesystem::path outside = probe.Tree / "Ззовні 外.png";
		ASSERT_TRUE(platform::WriteFileText(outside, kOutsideText));
		PrepareEverything(probe);
		probe.Writer->SetStopAfterStepForTest(0u);
		EXPECT_NE(probe.Writer->Run(MakeEverythingOp(outside)).Error, EVcsError::None);
		const std::vector<SAssetOpStep> logged = probe.Writer->GetUnfinished().value_or(SOpJournalEntry()).Op.Steps;
		stepCount = logged.size();
		ASSERT_EQ(stepCount, 10u);
		for (uint32 step = 0u; step <= stepCount; ++step)
		{
			stops.emplace_back(Stop_E::AfterStep, step);   // the last one is before Add
			if (step < stepCount && logged[step].Kind == EAssetOpStep::CopyFile)
			{
				stops.emplace_back(Stop_E::InCopy, step);
			}
		}
		for (uint32 kept = 0u; kept <= 3u; ++kept)
		{
			stops.emplace_back(Stop_E::WhileKeeping, kept);
		}
	}

	for (const auto& [stop, at] : stops)
	{
		SCOPED_TRACE(FString::Format("stop {} at {}", static_cast<uint32>(stop), at).CStr());
		CWriterTree tree("Збій із копіями");
		const std::filesystem::path outside = tree.Tree / "Ззовні 外.png";
		ASSERT_TRUE(platform::WriteFileText(outside, kOutsideText));
		PrepareEverything(tree);
		const SAssetOp op = MakeEverythingOp(outside);
		const std::filesystem::path undoFolder = GetUndoFolder(tree.Tree.ProjectDir(), op.Id);
		FString why;
		FString error;
		if (stop == Stop_E::WhileKeeping)
		{
			// Some of the files have their second name, and nothing is logged: nothing was begun.
			ASSERT_TRUE(platform::MakeFolder(undoFolder));
			const FStringView files[] = { "/Project/b.png", "/Project/Стара/c.png", "/Project/Стара/c.png.meta" };
			for (uint32 index = 0u; index < at; ++index)
			{
				ASSERT_TRUE(platform::LinkOrCopyFile(
					tree.Abs(files[index]), undoFolder / FString::Format("{}", 6u + index).ToPath()));
			}
			const std::unique_ptr<CAssetWriter> restarted = tree.MakeWriter();
			SAssetWriteReport report;
			ASSERT_TRUE(restarted->RollForward(report, &error)) << error.CStr();
			EXPECT_EQ(report.StepsRun, 0u);
			EmptyUndoFolders(tree.Tree.ProjectDir(), restarted->GetUnfinished());
			EXPECT_FALSE(platform::Stat(undoFolder).has_value());
			EXPECT_EQ(tree.Read("/Project/b.png"), "b");
			EXPECT_EQ(tree.Read("/Project/Стара/c.png.meta"), "meta of c");
			ASSERT_TRUE(KeepForUndo(op, tree.Mounts, undoFolder, why)) << why.CStr();
			EXPECT_EQ(restarted->Run(op).Error, EVcsError::None);
			ExpectEverythingDone(tree);
			continue;
		}

		ASSERT_TRUE(KeepForUndo(op, tree.Mounts, undoFolder, why)) << why.CStr();
		if (stop == Stop_E::InCopy)
		{
			tree.Writer->SetStopInCopyForTest(at);
		}
		else
		{
			tree.Writer->SetStopAfterStepForTest(at);
		}
		SAssetWriteReport stopped;
		EXPECT_NE(tree.Writer->Run(op, stopped).Error, EVcsError::None);
		EXPECT_TRUE(stopped.bLeftUnfinished);
		if (stop == Stop_E::InCopy)
		{
			EXPECT_TRUE(
				HasTemporaryFile(tree.Tree.ProjectContent()) || HasTemporaryFile(tree.Abs("/Project/Нова 新"))
				|| HasTemporaryFile(tree.Abs("/Project/Нова 新/Глибше")));
		}

		// A new process: a new writer over the same log. Its replay adds what the op made, whoever made it.
		tree.Vcs.ClearCalls();
		ASSERT_TRUE(tree.MakeWriter()->RollForward(&error)) << error.CStr();
		ExpectEverythingDone(tree);
		const std::vector<CRecordingVcsProvider::SCall> writes = tree.Vcs.GetWriteCalls();
		ASSERT_FALSE(writes.empty());
		EXPECT_EQ(writes.back().Name, "Add");
		EXPECT_EQ(writes.back().Files.size(), 4u);
	}
}

TEST(AssetWriterTest, AProcessKilledInTheMiddleOfACopyRollsForward)
{
	CWriterTree tree("Вбитий у копії");
	const std::filesystem::path outside = tree.Tree / "Ззовні 外.png";
	ASSERT_TRUE(platform::WriteFileText(outside, kOutsideText));
	PrepareEverything(tree);
	const std::vector<FString> arguments = {
		FString(test::ChildModeSwitch) + "asset-copy-kill", FString::FromPath(tree.Tree.EngineDir()),
		FString::FromPath(tree.Tree.EngineContent()), FString::FromPath(tree.Tree.EngineConfig()),
		FString::FromPath(tree.Tree.ProjectDir()), FString::FromPath(outside), "5"
	};
	test::CTestProcess child;
	FString error;
	ASSERT_TRUE(child.Start(platform::GetExecutablePath(), arguments, false, {}, &error)) << error.CStr();
	ASSERT_TRUE(test::WaitUntil([&child] { return child.ReadOutput().Contains("stopped") || !child.IsRunning(); }))
		<< child.ReadErrors().CStr();
	ASSERT_TRUE(child.ReadOutput().Contains("stopped")) << child.ReadOutput().CStr() << child.ReadErrors().CStr();
	child.Kill();
	child.Wait();

	ASSERT_TRUE(tree.Writer->GetUnfinished().has_value()) << "the killed process left its op in the journal";
	ASSERT_TRUE(tree.Writer->RollForward(&error)) << error.CStr();
	ExpectEverythingDone(tree);
}
