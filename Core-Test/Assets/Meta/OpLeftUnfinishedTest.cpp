// An operation that an earlier run left unfinished, and what becomes of it at the next start (CAssetWriter::FinishByItself):
// it is finished where the tree is as that run left it, or was only worked in since, and it waits for a person where somebody
// has put the tree back, by `git reset --hard` or by hand. And how such an operation is named to a person (OpSummary.h).
#include <gtest/gtest.h>

#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "AssetWriterTestUtils.h"
#include "TestCommon.h"

#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Meta/OpSummary.h"
#include "Containers/String.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"

using namespace frt;
using namespace frt::assets;
using frt::test::meta::CopyStep;
using frt::test::meta::CWriterTree;
using frt::test::meta::FileStep;
using frt::test::meta::MakeOp;
using frt::test::meta::PathStep;
using frt::test::meta::RewriteStep;
using frt::test::meta::WriteStep;


namespace
{
constexpr uint32 kFiles = 6u;

FString GetText (uint32 File)
{
	return FString::Format("вміст {}", File);
}

FString GetPath (FStringView Folder, uint32 File)
{
	return FString::Format("/Project/{}/{}.txt", Folder, File);
}


class OpLeftUnfinishedTest_T : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			Tree.Write(GetPath("Каміння", file), GetText(file));
		}
	}

	// The move of the whole folder, as the editor plans it.
	[[nodiscard]] static SAssetOp MakeMove ()
	{
		std::vector<SAssetOpStep> steps = { PathStep(EAssetOpStep::MakeFolder, "/Project/Склад") };
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			steps.push_back(
				FileStep(EAssetOpStep::Move, GetPath("Каміння", file), GetText(file), GetPath("Склад", file)));
		}
		steps.push_back(PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Каміння"));
		return MakeOp(std::move(steps));
	}

	// Op as a killed process leaves it, with its first Steps steps done.
	void LeaveUnfinished (const SAssetOp& Op, size_t Steps)
	{
		const std::unique_ptr<CAssetWriter> killed = Tree.MakeWriter();
		killed->SetStopAfterStepForTest(Steps);
		SAssetWriteReport report;
		(void)killed->Run(Op, report);
		ASSERT_TRUE(killed->GetUnfinished().has_value());
	}

	void MoveFile (FStringView From, FStringView To) const
	{
		(void)platform::MakeFolder(Tree.Abs(To).parent_path());
		ASSERT_TRUE(platform::MoveFileNoReplace(Tree.Abs(From), Tree.Abs(To))) << FString(From).CStr();
	}

	[[nodiscard]] uint32 CountIn (FStringView Folder) const
	{
		uint32 count = 0u;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			count += Tree.Exists(GetPath(Folder, file)) ? 1u : 0u;
		}
		return count;
	}

	// The next start finds the op waiting for a person, for the reason Why, and touches nothing.
	void ExpectWaits (FStringView Why)
	{
		SAssetWriteReport report;
		FString error;
		uint32 begun = 0u;
		EXPECT_FALSE(Tree.Writer->FinishByItself(report, &error, ~0u, [&begun] (const SAssetOp&) { ++begun; }));
		EXPECT_EQ(error, Why);
		EXPECT_EQ(report.WhyUnfinished, Why);
		EXPECT_TRUE(report.bAsksPerson);
		EXPECT_TRUE(report.bLeftUnfinished);
		EXPECT_FALSE(report.bChangedDisk);
		EXPECT_EQ(begun, 0u);
		EXPECT_TRUE(Tree.Writer->GetUnfinished().has_value());
		SAssetOp op;
		EXPECT_EQ(Tree.MakeWriter(false)->GetWhyItWaits(&op), Why) << "a reader without the lock says the same";
		EXPECT_EQ(op.Steps.size(), Tree.Writer->GetUnfinished()->Op.Steps.size());
	}

	void ExpectFinishes ()
	{
		EXPECT_EQ(Tree.Writer->GetWhyItWaits(), "");
		SAssetWriteReport report;
		FString error;
		uint32 begun = 0u;
		EXPECT_TRUE(Tree.Writer->FinishByItself(report, &error, ~0u, [&begun] (const SAssetOp&) { ++begun; }))
			<< error.CStr();
		EXPECT_EQ(begun, 1u);
		EXPECT_FALSE(Tree.Writer->GetUnfinished().has_value());
	}

	CWriterTree Tree { "Недороблене" };
};
}


TEST_F(OpLeftUnfinishedTest_T, AStartFinishesWhatNobodyHasTouched)
{
	LeaveUnfinished(MakeMove(), 4u);
	EXPECT_EQ(CountIn("Склад"), 3u);
	ExpectFinishes();
	EXPECT_EQ(CountIn("Склад"), kFiles);
	EXPECT_EQ(CountIn("Каміння"), 0u);
}

// `git reset --hard && git clean -fd`, or `git switch`, after a crash: the person wants his tree as it was.
TEST_F(OpLeftUnfinishedTest_T, FilesThatAreBackAtTheirOldPlaceAreNotMovedAgain)
{
	LeaveUnfinished(MakeMove(), 4u);
	for (uint32 file = 0u; file < 3u; ++file)
	{
		MoveFile(GetPath("Склад", file), GetPath("Каміння", file));
	}
	ExpectWaits("the files that it had moved are back at their old place");
	EXPECT_EQ(CountIn("Каміння"), kFiles);

	// Neither does an operation that finds it: that one is refused, with the reason.
	SAssetWriteReport report;
	const SVcsResult result = Tree.Writer->Run(MakeOp({ WriteStep("/Project/нове.txt", "x") }), report);
	EXPECT_NE(result.Error, EVcsError::None);
	EXPECT_EQ(
		result.Message,
		"the move of /Project/Каміння to /Project/Склад (6 files) has to be finished or abandoned first: the files that it had "
		"moved are back at their old place");
	EXPECT_EQ(CountIn("Каміння"), kFiles);

	// Who is asked and says so gets the rest.
	SAssetWriteReport retried;
	EXPECT_TRUE(Tree.Writer->RollForward(retried));
	EXPECT_EQ(CountIn("Склад"), kFiles);
}

TEST_F(OpLeftUnfinishedTest_T, FilesThatWereCopiedBackAreNotMovedAgain)
{
	LeaveUnfinished(MakeMove(), 4u);
	Tree.Write(GetPath("Каміння", 1u), GetText(1u));   // the new file of `git clean` would go; `git checkout -- .` leaves it
	ExpectWaits("the files that it had moved are back at their old place");
}

TEST_F(OpLeftUnfinishedTest_T, FilesThatAreGoneFromTheirNewPlaceStopAStart)
{
	LeaveUnfinished(MakeMove(), 4u);
	// The second names of the files go too: they are not there where a file system has none.
	std::error_code ec;
	std::filesystem::remove_all(Tree.Tree.ProjectDir() / "Local" / "Assets" / "Undo", ec);
	ASSERT_TRUE(platform::RemoveFile(Tree.Abs(GetPath("Склад", 0u))));
	ExpectWaits("files that it had moved are gone");
	EXPECT_EQ(CountIn("Каміння"), 3u);
}

// Work in the files is no putting back.
TEST_F(OpLeftUnfinishedTest_T, FilesThatWereSavedSinceStopNothing)
{
	LeaveUnfinished(MakeMove(), 4u);
	Tree.Write(GetPath("Склад", 0u), "збережено");
	Tree.Write(GetPath("Каміння", 1u), "інший файл із тим іменем");
	ExpectFinishes();
	EXPECT_EQ(Tree.Read(GetPath("Склад", 0u)), "збережено");
	EXPECT_EQ(Tree.Read(GetPath("Каміння", 1u)), "інший файл із тим іменем");
	EXPECT_EQ(CountIn("Склад"), kFiles);
}

TEST_F(OpLeftUnfinishedTest_T, DeletedFilesThatAreBackAreNotDeletedAgain)
{
	std::vector<SAssetOpStep> steps;
	for (uint32 file = 0u; file < kFiles; ++file)
	{
		steps.push_back(FileStep(EAssetOpStep::Trash, GetPath("Каміння", file), GetText(file)));
	}
	LeaveUnfinished(MakeOp(std::move(steps)), 3u);
	EXPECT_EQ(CountIn("Каміння"), 3u);
	for (uint32 file = 0u; file < 3u; ++file)
	{
		Tree.Write(GetPath("Каміння", file), GetText(file));
	}
	ExpectWaits("the files that it had deleted are back");
	EXPECT_EQ(CountIn("Каміння"), kFiles);
}

TEST_F(OpLeftUnfinishedTest_T, WrittenFilesThatAreAsBeforeAreNotWrittenAgain)
{
	Tree.Write("/Project/a.txt", "старе");
	Tree.Write("/Project/b.txt", "старе");
	const SAssetOp op = MakeOp({
		RewriteStep("/Project/a.txt", "нове", "старе"), WriteStep("/Project/c.txt", "нове"),
		RewriteStep("/Project/b.txt", "нове", "старе")
	});
	LeaveUnfinished(op, 2u);
	Tree.Write("/Project/a.txt", "старе");
	ExpectWaits("the files that it had written are as they were before");
	EXPECT_EQ(Tree.Read("/Project/a.txt"), "старе");
	EXPECT_EQ(Tree.Read("/Project/b.txt"), "старе");
	// The files were compared for that: the journal has the reason from then on.
	Tree.Write("/Project/a.txt", "нове");
	ExpectWaits("the files that it had written are as they were before");
}

TEST_F(OpLeftUnfinishedTest_T, WrittenFilesThatAreGoneStopAStartUntilTheyAreBack)
{
	LeaveUnfinished(MakeOp({ WriteStep("/Project/c.txt", "нове"), WriteStep("/Project/d.txt", "нове") }), 1u);
	ASSERT_TRUE(platform::RemoveFile(Tree.Abs("/Project/c.txt")));
	ExpectWaits("files that it had written are gone");   // and nothing beside this tree could bring them back
	Tree.Write("/Project/c.txt", "нове");
	ExpectFinishes();
	EXPECT_EQ(Tree.Read("/Project/d.txt"), "нове");
}

// An engine that notes nothing has left it, or a power cut took the notes: it is finished, as ever.
TEST_F(OpLeftUnfinishedTest_T, AnOperationWithoutNotesIsFinishedAsBefore)
{
	SOpJournalEntry entry;
	entry.Op = MakeMove();
	const std::vector<uint8> bytes = EncodeOpJournalBegin(entry);
	ASSERT_TRUE(platform::MakeFolder(Tree.Writer->GetJournalPath().parent_path()));
	ASSERT_TRUE(platform::WriteFileBytes(Tree.Writer->GetJournalPath(), bytes));
	ASSERT_TRUE(Tree.Writer->GetUnfinished().has_value());
	MoveFile(GetPath("Каміння", 0u), GetPath("Склад", 0u));
	MoveFile(GetPath("Склад", 0u), GetPath("Каміння", 0u));
	ExpectFinishes();
	EXPECT_EQ(CountIn("Склад"), kFiles);
}

// The host that takes the lock says what it finishes before it does, and what waits, with the ways on.
TEST_F(OpLeftUnfinishedTest_T, TheClaimSaysWhatItFinishesAndWhatWaits)
{
	const auto claim = [this] (std::vector<FString>& OutFinishing)
	{
		return TakeOwnership(
			Tree.Tree.ProjectDir(), Tree.Mounts, std::span<const std::pair<MountId, IVcsProvider*>>(),
			[&] (const SAssetOp& Op)
		{
			EXPECT_EQ(CountIn("Склад"), 3u) << "before the first step";
			OutFinishing.push_back(DescribeOp(Op));
		});
	};
	LeaveUnfinished(MakeMove(), 4u);
	std::vector<FString> finishing;
	{
		const SOwnership ownership = claim(finishing);
		EXPECT_TRUE(ownership.bRolledForward);
		EXPECT_EQ(ownership.Waits, "");
	}
	ASSERT_EQ(finishing.size(), 1u);
	EXPECT_EQ(finishing[0], "the move of /Project/Каміння to /Project/Склад (6 files)");

	MoveFile(GetPath("Склад", 0u), GetPath("Каміння", 0u));
	const SAssetOp again = MakeOp({
		FileStep(EAssetOpStep::Move, GetPath("Каміння", 0u), GetText(0u), GetPath("Склад", 0u)),
		FileStep(EAssetOpStep::Move, GetPath("Склад", 1u), GetText(1u), GetPath("Каміння", 1u))
	});
	LeaveUnfinished(again, 1u);
	MoveFile(GetPath("Склад", 0u), GetPath("Каміння", 0u));
	const SOwnership ownership = claim(finishing);
	EXPECT_EQ(finishing.size(), 1u);
	EXPECT_FALSE(ownership.bRolledForward);
	EXPECT_TRUE(ownership.bUnfinished);
	EXPECT_EQ(
		ownership.Waits,
		"The move of 2 assets in /Project to /Project (2 files) is not finished: the files that it had moved are back at "
		"their old place. \"Retry\" in the Asset problems panel, or \"assets fix --retry\", goes on with what is there now; "
		"\"Abandon\", or \"assets fix --abandon\", ends it where it stands and puts back files that got lost on the way");
}

TEST(OpSummaryTest, AnOperationIsNamedByWhatAPersonKnows)
{
	const auto move = [] (FStringView From, FStringView To) { return FileStep(EAssetOpStep::Move, From, "x", To); };
	const auto trash = [] (FStringView Path) { return FileStep(EAssetOpStep::Trash, Path, "x"); };
	const auto gone = [] (FStringView Path) { return PathStep(EAssetOpStep::RemoveEmptyFolder, Path); };
	const struct
	{
		std::vector<SAssetOpStep> Steps;
		FStringView Said;
		FStringView Command;
	} cases[] = {
		{
			{
				move("/Project/Rock.png", "/Project/Stone.png"),
				move("/Project/Rock.png.meta", "/Project/Stone.png.meta")
			},
			"the move of /Project/Rock.png to /Project/Stone.png (2 files)", "Rename Rock.png to Stone.png (2 files)"
		},
		{
			{ move("/Project/A/Rock.png", "/Project/B/Rock.png") },
			"the move of /Project/A/Rock.png to /Project/B/Rock.png (1 file)", "Move Rock.png to B (1 file)"
		},
		{
			{
				move("/Project/A/x.png", "/Project/B/x.png"), move("/Project/A/In/y.png", "/Project/B/In/y.png"),
				gone("/Project/A/In"), gone("/Project/A")
			},
			"the move of /Project/A to /Project/B (2 files)", "Rename A to B (2 files)"
		},
		{
			{ move("/Project/A/In/y.png", "/Project/B/In/y.png"), gone("/Project/A/In"), gone("/Project/A") },
			"the move of /Project/A to /Project/B (1 file)", "Rename A to B (1 file)"
		},
		{
			{ move("/Project/A/x.png", "/Project/B/x.png"), move("/Project/A/y.png", "/Project/B/y.png") },
			"the move of 2 assets in /Project/A to /Project/B (2 files)", "Move 2 assets to B (2 files)"
		},
		{
			{ trash("/Project/A/x.png"), trash("/Project/A/x.png.meta") },
			"the deletion of /Project/A/x.png (2 files)", "Delete x.png (2 files)"
		},
		{
			{ trash("/Project/A/x.png"), trash("/Project/A/In/y.png"), gone("/Project/A/In"), gone("/Project/A") },
			"the deletion of /Project/A (2 files)", "Delete A (2 files)"
		},
		{
			{ WriteStep("/Project/x.frt", "x"), WriteStep("/Project/x.frt.meta", "x") },
			"the operation \"test\" (2 files)", "Test (2 files)"
		},
	};
	for (const auto& one : cases)
	{
		const SAssetOp op = MakeOp(one.Steps);
		EXPECT_EQ(DescribeOp(op), one.Said);
		EXPECT_EQ(DescribeOpAsCommand(op), one.Command);
	}
}

TEST(OpSummaryTest, WhatIsNotAsAnOperationWantedItIsSaidInNumbers)
{
	EXPECT_EQ(DescribeRest({}), "");
	EXPECT_EQ(DescribeRest({ .Missing = 1u }), "1 file is missing");
	EXPECT_EQ(
		DescribeRest({ 3u, 1u, 2u, 251u, 4u, 1u }),
		"3 files are missing, 1 is in the stash, 2 are both at their old place and at their new one, 251 were not moved, 4 "
		"were not deleted, 1 was not written");
}

// The journal has no more of a command than its verb and its steps.
TEST(OpSummaryTest, AnOperationThatMakesFilesIsNamedAsItsCommand)
{
	const auto copy = [] (FStringView To) { return CopyStep("/Project/x.png", To, "x"); };
	const auto meta = [] (FStringView Path) { return WriteStep(Path, "x"); };
	const struct
	{
		FStringView Verb;
		std::vector<SAssetOpStep> Steps;
		FStringView Command;
	} cases[] = {
		{
			"import",
			{
				meta("/Project/Bulk/1.png.meta"), meta("/Project/Bulk/In/2.png.meta"), copy("/Project/Bulk/1.png"),
				copy("/Project/Bulk/In/2.png")
			},
			"Import 2 files into Bulk"
		},
		{
			"import", { meta("/Project/Bulk/1.png.meta"), copy("/Project/Bulk/1.png") }, "Import 1.png into Bulk"
		},
		{ "duplicate", { copy("/Project/A/1.png"), copy("/Project/A/2.png") }, "Duplicate 2 files" },
		{ "create", { meta("/Project/A/1.frt.meta"), WriteStep("/Project/A/1.frt", "x") }, "Create 1.frt" },
		{ "import", { meta("/Project/Bulk/1.png.meta") }, "Import (1 file)" },
		{ "replace-references", { WriteStep("/Project/A/1.frt", "x") }, "Replace references (1 file)" },
	};
	for (const auto& one : cases)
	{
		SAssetOp op = MakeOp(one.Steps);
		op.Verb = FString(one.Verb);
		EXPECT_EQ(DescribeOpAsCommand(op), one.Command);
	}
}

TEST(OpSummaryTest, AStartSaysHowManyFilesOfAnInterruptedOperationAreDone)
{
	SAssetOp op = MakeOp({
		PathStep(EAssetOpStep::MakeFolder, "/Project/B"),
		FileStep(EAssetOpStep::Move, "/Project/A/1.png", "x", "/Project/B/1.png"),
		FileStep(EAssetOpStep::Move, "/Project/A/2.png", "x", "/Project/B/2.png")
	});
	op.Id = SGuid::NewRandom();
	const auto say = [&] (std::vector<bool> Done, const SGuid& Id)
	{
		SOpJournalContents journal;
		journal.Unfinished.emplace().Op.Id = Id;
		journal.Done = std::move(Done);
		return DescribeFinishing(op, journal);
	};
	EXPECT_EQ(say({}, op.Id), "Finishing what was interrupted: Move 2 assets to B (2 files), 0 of 2");
	EXPECT_EQ(
		say({ true, false, true }, op.Id), "Finishing what was interrupted: Move 2 assets to B (2 files), 1 of 2");
	// Then its log is empty, or has the next one.
	EXPECT_EQ(DescribeFinishing(op, {}), "Finishing what was interrupted: Move 2 assets to B (2 files), 2 of 2");
	EXPECT_EQ(
		say({ true, false, false }, SGuid::NewRandom()),
		"Finishing what was interrupted: Move 2 assets to B (2 files), 2 of 2");
}

TEST(OpSummaryTest, WhereTheFilesOfAStoppedOperationAreIsSaidInNumbers)
{
	std::vector<SAssetOpStep> moves { PathStep(EAssetOpStep::MakeFolder, "/Project/B") };
	std::vector<SAssetOpStep> trashes;
	for (const FStringView name : { "1", "2", "3", "4" })
	{
		const FString from = FString::Format("/Project/A/{}.png", name);
		moves.push_back(FileStep(EAssetOpStep::Move, from, "x", FString::Format("/Project/B/{}.png", name)));
		trashes.push_back(FileStep(EAssetOpStep::Trash, from, "x"));
	}
	moves.push_back(PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/A"));
	const SAssetOp move = MakeOp(moves);
	const SAssetOp rename = MakeOp({
		FileStep(EAssetOpStep::Move, "/Project/Rock.png", "x", "/Project/Stone.png"),
		FileStep(EAssetOpStep::Move, "/Project/Rock.png.meta", "x", "/Project/Stone.png.meta")
	});
	const SAssetOp trash = MakeOp(trashes);
	const SAssetOp write = MakeOp({ WriteStep("/Project/x.frt", "x"), WriteStep("/Project/x.frt.meta", "x") });
	const struct
	{
		const SAssetOp& Op;
		VcsStop_D Stop;
		FStringView Said;
	} cases[] = {
		{
			move,
			{ "Git", true, { true, true, true, true, false, false }, 2u, 0u, 0u },
			"Git changed files while they were being moved. 3 of 4 files are in B, 2 that Git had removed were put back"
		},
		{
			move,
			{ "Git", true, { true, true, false, false, false, false }, 1u, 2u, 1u },
			"Git changed files while they were being moved. 1 of 4 files is in B, 1 that Git had removed was put back, 2 are "
			"in Git's stash, 1 is gone"
		},
		{
			move,
			{ "Git", true, { true, false, false, false, false, false }, 0u, 0u, 3u },
			"Git changed files while they were being moved. 0 of 4 files are in B, 3 are gone"
		},
		{
			rename,
			{ "Git", true, { true, false }, 0u, 0u, 0u },
			"Git changed files while they were being moved. 1 of 2 files is moved"
		},
		{
			trash,
			{ "Git", true, { true, true, false, false }, 0u, 1u, 0u },
			"Git changed files while they were being deleted. 2 of 4 files are deleted, 1 is in Git's stash"
		},
		{
			write,
			{ "Git", true, { true, false }, 0u, 0u, 0u },
			"Git changed files while they were being written. 1 of 2 files is written"
		},
		{
			move,
			{ "Git", false, { true, true, false, false, false, false }, 0u, 0u, 0u },
			"Git is changing files, and has not come to an end. 1 of 4 files is in B"
		},
		{ move, { "Git", false, {}, 0u, 0u, 0u }, "Git is changing files, and has not come to an end" },
		{
			trash,
			{ "Git", true, {}, 0u, 0u, 0u },
			"Git changed files while they were being deleted: nothing was deleted"
		},
		{
			trash,
			{ "Git", true, {}, 0u, 3u, 1u },
			"Git changed files while they were being deleted: nothing was deleted; 3 files are in Git's stash; 1 file is gone"
		},
		{
			move,
			{ "Git", false, { true, true, false, false, false, false }, 0u, 0u, 0u, "P:/x/.git/index.lock" },
			"Git is changing files, and has not come to an end. 1 of 4 files is in B. If no git is running, delete "
			"'P:/x/.git/index.lock'"
		},
		{
			move,
			{ "Git", false, {}, 0u, 0u, 0u, "P:/x/.git/index.lock" },
			"Git is changing files, and has not come to an end. If no git is running, delete 'P:/x/.git/index.lock'"
		},
		{
			move,
			{
				"",
				false,
				{ true, true, true, false, false, false },
				0u,
				0u,
				2u,
				{},
				"cannot move '/Project/A/3.png': X"
			},
			"cannot move '/Project/A/3.png': X. 2 of 4 files are in B, 2 are gone"
		},
	};
	for (const auto& one : cases)
	{
		EXPECT_EQ(DescribeStoppedOp(one.Op, one.Stop), one.Said);
	}

	// The journal is read for as long as the operation waits, and git goes on meanwhile.
	EXPECT_EQ(
		DescribeHeldOp(move, { "Git", true, { true, true, false, false, false, false }, 1u, 2u, 1u }),
		"Git changed files while they were being moved. When it was looked at last, files of it were in Git's stash, and "
		"others were gone");
	EXPECT_EQ(
		DescribeHeldOp(move, { "Git", true, { true, false, false, false, false, false }, 0u, 0u, 3u }),
		"Git changed files while they were being moved. When it was looked at last, files of it were gone");
	EXPECT_EQ(
		DescribeHeldOp(
			move, { "Git", false, { true, true, false, false, false, false }, 0u, 0u, 0u, "P:/x/.git/index.lock" }),
		"Git is changing files, and has not come to an end. If no git is running, delete 'P:/x/.git/index.lock'");

	// Beside "Retry" and "Abandon" the panel has room for so many characters at the width that it opens with.
	constexpr uint32 kRoom = 29u;
	const std::pair<FString, FStringView> rows[] = {
		{ DescribeStoppedOp(move, cases[0].Stop), "Git changed files of a move" },
		{ DescribeStoppedOp(move, cases[6].Stop), "Git got in the way of a move" },
		{ "the files that it had moved are back at their old place", "Files of a move are back" },
		{ "files that it had moved are gone", "Files of a move are gone" },
		{ DescribeStoppedOp(move, std::end(cases)[-1].Stop), "A move could not go on" },
	};
	for (const auto& [why, row] : rows)
	{
		const FString text = DescribeWaitingOpInPanel(move, why);
		EXPECT_EQ(text.View().SplitFirst(". ").Left, row);
		EXPECT_LE(row.Len(), kRoom);
		EXPECT_TRUE(text.View().Contains(why)) << text.CStr();
	}
}
