// The one undo history of the asset commands (Assets/Meta/CommandHistory.h) with edits of documents and with file operations in
// it, and the queue behind it, over a project whose documents are open (OpenDocuments_T). Invariants:
// - undo takes the command that was submitted last, running or not, and whatever its kind;
// - a step that cannot be taken back any more leaves with its reason, the second time where it wrote nothing; one that somebody
//   only blocks stays;
// - no edit is lost: a document with changes blocks a command about its file, or is saved first; while its file waits in the
//   queue it takes no edit; a save writes what was there when it was asked for.
// Seen failing: an undo that takes the newest command that has ended; a stale entry that stays; an edit that a document takes
// while its file moves; a save that takes the newest edit along.
#include <gtest/gtest.h>

#include <algorithm>
#include <utility>
#include <vector>

#include "Assets/Editing/OpenDocumentsTestUtils.h"
#include "TestProcess.h"

#include "Assets/Meta/CommandHistory.h"
#include "Assets/Meta/MetaPaths.h"
#include "Containers/String.h"


#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;
using frt::test::documents::OpenDocuments_T;


namespace
{
constexpr FStringView kBow = "/Project/Зброя/Лук.frt";
constexpr FStringView kSword = "/Project/Зброя/Меч.frt";


SAssetCommand MakeFileCommand (AssetCommandKind_E Kind, FStringView From, FStringView To = {})
{
	SAssetCommand command;
	command.Kind = Kind;
	command.Items.push_back(AssetCommandItem_D { .From = FString(From), .To = FString(To) });
	return command;
}


AssetCommandOutcome_D Do (OpenDocuments_T& World, SAssetCommand Command)
{
	const AssetCommandOutcome_D outcome = World.Commands->WaitFor(World.Commands->Submit(std::move(Command)));
	EXPECT_EQ(outcome.State, AssetCommandState_E::Applied) << outcome.Text.CStr();
	return outcome;
}


// Frames until Ticket stands in the queue of the operations, behind the one that keeps it busy.
void WaitUntilItIsQueued (OpenDocuments_T& World, uint64 Ticket)
{
	const auto isQueued = [&]
	{
		World.BeginFrame();
		World.Pool.PumpCompletions();
		World.Registry->Pump();
		return World.Registry->GetRepairs()->CountOps() == 2u;
	};
	EXPECT_TRUE(test::WaitUntil(isQueued, std::chrono::seconds(60))) << World.Commands->GetStatus().Text.CStr();
	EXPECT_NE(World.Commands->GetOutcome(Ticket).State, AssetCommandState_E::Applied);
}


HistoryEntry_D MakeEntry (uint64 Ticket)
{
	HistoryEntry_D entry;
	entry.Ticket = Ticket;
	entry.Text = FString::Format("Step {}", Ticket);
	return entry;
}
}


TEST(CommandHistoryTest, TheOldestEntryGoesWhenThereAreTooMany)
{
	CommandHistory_T history;
	for (uint64 ticket = 1u; ticket <= kMaxHistoryEntries + 2u; ++ticket)
	{
		history.Add(MakeEntry(ticket));
	}
	const std::vector<uint64> done = history.GetDone();
	ASSERT_EQ(done.size(), kMaxHistoryEntries);
	EXPECT_EQ(done.front(), 3u);
	EXPECT_EQ(done.back(), kMaxHistoryEntries + 2u);
	EXPECT_EQ(history.Find(2u), nullptr);
}

TEST(CommandHistoryTest, EditsOfTwoDocumentsAndAMoveAreUndoneInTheOrderTheyWereMade)
{
	OpenDocuments_T world("Порядок", { "Лук", "Меч" });
	world.SetDamage(0u, "24");
	(void)world.Commands->WaitFor(world.Save({ 0u }));
	const AssetCommandOutcome_D moved =
		Do(world, MakeFileCommand(AssetCommandKind_E::Move, kBow, "/Project/Нове/Арбалет.frt"));
	EXPECT_EQ(moved.Assets, std::vector<SAssetId> { world.Ids[0] });
	EXPECT_EQ(world.Get(0u).GetMountPath(), "/Project/Нове/Арбалет.frt") << "its document follows";
	world.SetDamage(1u, "25");
	world.SetDamage(0u, "26");

	const auto undo = [&world] (FStringView Name)
	{
		EXPECT_EQ(world.Commands->DescribeUndo(), Name);
		const AssetCommandOutcome_D outcome = world.Commands->WaitFor(world.Commands->Undo());
		EXPECT_EQ(outcome.State, AssetCommandState_E::Applied) << outcome.Text.CStr();
		EXPECT_EQ(outcome.Text, FString::Format("Undid: {}.", Name));
	};
	undo("Set Damage in Арбалет.frt");
	EXPECT_EQ(world.GetDamage(0u), "24");
	undo("Set Damage in Меч.frt");
	EXPECT_EQ(world.GetDamage(1u), "10");
	undo("Move Лук.frt to Нове as Арбалет.frt");
	EXPECT_EQ(world.Get(0u).GetMountPath(), kBow);
	EXPECT_EQ(world.GetDamageOnDisk(0u), "24") << "the save is no step";
	undo("Set Damage in Лук.frt");
	EXPECT_EQ(world.GetDamage(0u), "10") << "the document kept its own steps through both moves";
	EXPECT_EQ(world.Commands->Undo(), 0u);
	for (uint32 step = 0u; step < 4u; ++step)
	{
		const AssetCommandOutcome_D again = world.Commands->WaitFor(world.Commands->Redo());
		EXPECT_EQ(again.State, AssetCommandState_E::Applied) << again.Text.CStr();
	}
	EXPECT_EQ(world.Commands->Redo(), 0u);
	EXPECT_EQ(world.Get(0u).GetMountPath(), "/Project/Нове/Арбалет.frt");
	EXPECT_EQ(world.GetDamage(0u), "26");
	EXPECT_EQ(world.GetDamage(1u), "25");
}

// The registry knows a moved file by its old bytes for a while after the document at its new place was edited and saved: it is
// no version that somebody else wrote. (The hash that the documents had been compared with goes with the move.)
TEST(CommandHistoryTest, ASaveRightAfterAMoveIsNotTakenForAnotherVersion)
{
	OpenDocuments_T world("Наздогнати", { "Лук" });
	const hash::SContentHash old = world.Get(0u).GetDiskHash();
	const auto asBefore = [&old] (FStringView) { return old; };
	EXPECT_EQ(world.Documents.ReconcileWithDisk(asBefore), 0u);
	Do(world, MakeFileCommand(AssetCommandKind_E::Move, kBow, "/Project/Нове/Лук.frt"));
	EXPECT_EQ(world.Documents.ReconcileWithDisk([] (FStringView) { return hash::SContentHash {}; }), 0u)
		<< "nor that there is a file";
	world.SetDamage(0u, "24");
	EXPECT_EQ(world.Commands->WaitFor(world.Save({ 0u })).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.Documents.ReconcileWithDisk(asBefore), 0u) << "the registry has not seen the save yet";
	world.BeginFrame();
	EXPECT_EQ(world.GetDamage(0u), "24");
	EXPECT_EQ(world.Commands->DescribeUndo(), "Set Damage in Лук.frt");
	EXPECT_EQ(world.Commands->WaitFor(world.Commands->Undo()).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.GetDamage(0u), "10");
}

// Nor is a save right after the document was opened, before anything had been compared. (Fails when an opened document does not
// say which bytes it has read.)
TEST(CommandHistoryTest, ASaveRightAfterOpeningIsNotTakenForAnotherVersion)
{
	OpenDocuments_T world("Щойно", { "Лук" });
	const hash::SContentHash old = world.Get(0u).GetDiskHash();
	world.SetDamage(0u, "24");
	EXPECT_EQ(world.Commands->WaitFor(world.Save({ 0u })).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.Documents.ReconcileWithDisk([&old] (FStringView) { return old; }), 0u);
	world.BeginFrame();
	EXPECT_EQ(world.GetDamage(0u), "24");
	EXPECT_EQ(world.Commands->DescribeUndo(), "Set Damage in Лук.frt");
}

TEST(CommandHistoryTest, UndoDuringAnImportUndoesTheImportAndNothingBeforeIt)
{
	OpenDocuments_T world("Під час", { "Лук" });
	world.SetDamage(0u, "24");
	const std::filesystem::path outside = world.Tree.Tree / "Ззовні.frt";
	ASSERT_TRUE(platform::WriteFileText(outside, "$type: DocumentsTest.Weapon\nDamage: 7\n"));
	world.bBusy = true;
	const uint64 import = world.Commands->Submit(
		MakeFileCommand(AssetCommandKind_E::Import, FString::FromPath(outside), "/Project/Зброя/Спис.frt"));
	WaitUntilItIsQueued(world, import);
	EXPECT_EQ(world.Commands->DescribeUndo(), "Import Ззовні.frt");
	const uint64 undo = world.Commands->Undo();
	ASSERT_NE(undo, 0u);
	world.bBusy = false;
	EXPECT_EQ(world.Commands->WaitFor(undo).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.Commands->GetOutcome(import).State, AssetCommandState_E::Applied) << "in its turn, and then undone";
	EXPECT_FALSE(world.Tree.Exists("/Project/Зброя/Спис.frt"));
	EXPECT_FALSE(world.Tree.Exists("/Project/Зброя/Спис.frt.meta"));
	EXPECT_EQ(world.GetDamage(0u), "24") << "the edit before it stays";
	EXPECT_EQ(world.Commands->DescribeUndo(), "Set Damage in Лук.frt");
	EXPECT_EQ(world.Commands->DescribeRedo(), "Import Ззовні.frt");
}

// What was undone while an older command still ran can be done again when that one has ended. (Fails when each command that
// ends forgets all that was undone.)
TEST(CommandHistoryTest, TheEndOfAnOlderCommandLeavesWhatWasUndoneMeanwhile)
{
	OpenDocuments_T world("Старіша", { "Лук", "Меч" });
	world.SetDamage(1u, "20");   // its first edit, for which it needs the writer
	const std::filesystem::path outside = world.Tree.Tree / "Ззовні.frt";
	ASSERT_TRUE(platform::WriteFileText(outside, "$type: DocumentsTest.Weapon\nDamage: 7\n"));
	world.bBusy = true;
	const uint64 import = world.Commands->Submit(
		MakeFileCommand(AssetCommandKind_E::Import, FString::FromPath(outside), "/Project/Зброя/Спис.frt"));
	WaitUntilItIsQueued(world, import);
	world.SetDamage(1u, "25");
	EXPECT_EQ(world.Commands->WaitFor(world.Commands->Undo()).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.GetDamage(1u), "20");
	world.bBusy = false;
	EXPECT_EQ(world.Commands->WaitFor(import).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.Commands->DescribeRedo(), "Set Damage in Меч.frt");
	EXPECT_EQ(world.Commands->WaitFor(world.Commands->Redo()).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.GetDamage(1u), "25");
	EXPECT_EQ(world.Commands->DescribeUndo(), "Set Damage in Меч.frt");
}

// What stood in the way of an undo may be gone the next time it is asked for: the undo is there once more, and not a third
// time. (Fails when the entry leaves with the first refusal, and when it stays with the second.)
TEST(CommandHistoryTest, AnUndoThatWroteNothingIsThereOnceMore)
{
	for (const bool bCleared : { true, false })
	{
		SCOPED_TRACE(bCleared);
		OpenDocuments_T world("Ще раз", { "Лук", "Меч" });
		world.SetDamage(1u, "25");
		Do(world, MakeFileCommand(AssetCommandKind_E::Delete, kBow));
		const FString other = "$type: DocumentsTest.Weapon\nDamage: 99\n";
		world.Tree.Write(kBow, other);
		const AssetCommandOutcome_D first = world.Commands->WaitFor(world.Commands->Undo());
		EXPECT_EQ(first.State, AssetCommandState_E::NotApplied);
		EXPECT_TRUE(first.Text.StartsWith("Not undone: ")) << first.Text.CStr();
		EXPECT_TRUE(
			first.Text.EndsWith("; nothing was written. Undo tries it again. The deleted files are in the Recycle Bin"))
			<< first.Text.CStr();
		EXPECT_EQ(world.Commands->DescribeUndo(), "Delete Лук.frt") << "it can be asked for again";
		EXPECT_EQ(world.Tree.Read(kBow), other);
		if (bCleared)
		{
			std::error_code ec;
			std::filesystem::remove(world.Tree.Abs(kBow), ec);
			const AssetCommandOutcome_D second = world.Commands->WaitFor(world.Commands->Undo());
			EXPECT_EQ(second.State, AssetCommandState_E::Applied) << second.Text.CStr();
			EXPECT_TRUE(world.Tree.Read(kBow).Contains("Damage: 10"));
			EXPECT_EQ(world.Commands->DescribeRedo(), "Delete Лук.frt");

			// Its redo is a new thing to be refused, and has its second time too.
			world.Tree.Write(kBow, other);
			const AssetCommandOutcome_D redo = world.Commands->WaitFor(world.Commands->Redo());
			EXPECT_TRUE(redo.Text.EndsWith("; nothing was written. Redo tries it again")) << redo.Text.CStr();
			EXPECT_EQ(world.Commands->DescribeRedo(), "Delete Лук.frt");
			continue;
		}
		const AssetCommandOutcome_D second = world.Commands->WaitFor(world.Commands->Undo());
		EXPECT_EQ(second.State, AssetCommandState_E::NotApplied);
		EXPECT_TRUE(second.Text.EndsWith(
			"; nothing was written. It is out of the history now. The deleted files are in the Recycle Bin"))
			<< second.Text.CStr();
		EXPECT_EQ(world.Commands->DescribeUndo(), "Set Damage in Меч.frt") << "nothing behind it is blocked for good";
		EXPECT_EQ(world.Commands->DescribeRedo(), "");
	}
}

// Held by git or a lock it has not been tried: that is no refusal of its own, however often it is asked for. (Fails when every
// refusal counts.)
TEST(CommandHistoryTest, AnUndoThatIsOnlyHeldStaysAsOftenAsItIsHeld)
{
	OpenDocuments_T world("Тримають", { "Лук" });
	Do(world, MakeFileCommand(AssetCommandKind_E::Move, kBow, "/Project/Зброя/Арбалет.frt"));
	world.Tree.Vcs.SetBusy(true, true);
	for (uint32 attempt = 0u; attempt < 3u; ++attempt)
	{
		const AssetCommandOutcome_D held = world.Commands->WaitFor(world.Commands->Undo());
		EXPECT_EQ(held.State, AssetCommandState_E::Refused) << held.Text.CStr();
		EXPECT_FALSE(held.Text.Contains("history")) << held.Text.CStr();
		EXPECT_EQ(world.Commands->DescribeUndo(), "Rename Лук.frt to Арбалет.frt");
	}
	world.Tree.Vcs.SetBusy(false);
	const AssetCommandOutcome_D undone = world.Commands->WaitFor(world.Commands->Undo());
	EXPECT_EQ(undone.State, AssetCommandState_E::Applied) << undone.Text.CStr();
	EXPECT_TRUE(world.Tree.Exists(kBow));
}

// Where the deleted files are is said only while they are there: not once somebody has emptied the Recycle Bin, though the
// undo has the files still, nor when they were moved in the same session, which gives them one more name in the undo folder.
TEST(CommandHistoryTest, TheRecycleBinIsNamedOnlyWhileTheFilesAreInIt)
{
	for (const bool bEmptied : { false, true })
	{
		SCOPED_TRACE(bEmptied);
		OpenDocuments_T world("Кошик", { "Лук" });
		const FString moved = "/Project/Зброя/Арбалет.frt";
		Do(world, MakeFileCommand(AssetCommandKind_E::Move, kBow, moved));
		Do(world, MakeFileCommand(AssetCommandKind_E::Delete, moved));
		if (bEmptied)
		{
			std::error_code ec;
			for (const auto& entry : std::filesystem::directory_iterator(world.Tree.Tree / "Кошик", ec))
			{
				std::filesystem::remove(entry.path(), ec);
			}
		}
		world.Tree.Write(moved, "$type: DocumentsTest.Weapon\nDamage: 99\n");
		const AssetCommandOutcome_D refused = world.Commands->WaitFor(world.Commands->Undo());
		EXPECT_EQ(refused.State, AssetCommandState_E::NotApplied) << refused.Text.CStr();
		EXPECT_EQ(refused.Text.Contains("The deleted files are in the Recycle Bin"), !bEmptied) << refused.Text.CStr();
	}
}

TEST(CommandHistoryTest, AStaleEntryLeavesWithItsReasonAndALockedOneStays)
{
	OpenDocuments_T world("Застаріле", { "Лук", "Меч" });
	world.SetDamage(1u, "25");
	Do(world, MakeFileCommand(AssetCommandKind_E::Move, kBow, "/Project/Зброя/Арбалет.frt"));

	world.Tree.Vcs.Refuse("Move", EVcsError::LockedByOther, "locked by Олена");
	const AssetCommandOutcome_D locked = world.Commands->WaitFor(world.Commands->Undo());
	EXPECT_EQ(locked.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(locked.Text.StartsWith("Not undone: ") && locked.Text.Contains("Олена")) << locked.Text.CStr();
	EXPECT_EQ(world.Commands->DescribeUndo(), "Rename Лук.frt to Арбалет.frt") << "it can be asked again";
	world.Tree.Vcs.Refuse("Move", EVcsError::None);

	// Somebody writes the moved file: to take it back would move work that nobody has seen here.
	world.Tree.Write("/Project/Зброя/Арбалет.frt", "$type: DocumentsTest.Weapon\nDamage: 99\n");
	for (uint32 attempt = 0u; attempt < 2u; ++attempt)
	{
		EXPECT_EQ(world.Commands->DescribeUndo(), "Rename Лук.frt to Арбалет.frt");
		const AssetCommandOutcome_D stale = world.Commands->WaitFor(world.Commands->Undo());
		EXPECT_NE(stale.State, AssetCommandState_E::Applied);
		EXPECT_TRUE(stale.Text.StartsWith("Not undone: ")) << stale.Text.CStr();
		EXPECT_FALSE(stale.Text.Contains("Recycle Bin")) << stale.Text.CStr();
	}
	EXPECT_TRUE(world.Tree.Exists("/Project/Зброя/Арбалет.frt"));
	EXPECT_FALSE(world.Tree.Exists(kBow));
	EXPECT_EQ(world.Commands->DescribeUndo(), "Set Damage in Меч.frt");
	EXPECT_EQ(world.Commands->DescribeRedo(), "");
}

// A document that is reverted right behind an edit of it has no step of that edit: undo takes the command before. (Fails when
// an edit that still waits for its end gets its entry whatever became of the document's steps.)
TEST(CommandHistoryTest, AnEditThatWasRevertedInTheSameFrameIsNoStep)
{
	OpenDocuments_T world("Повернуто", { "Лук", "Меч" });
	world.SetDamage(1u, "25");
	const uint64 edit = world.Commands->Submit(world.MakeEdit(world.Ids[0], "Damage", "24"));
	world.Documents.RequestRevert(world.Ids[0]);
	EXPECT_EQ(world.Commands->WaitFor(edit).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.GetDamage(0u), "10");
	EXPECT_EQ(world.Commands->DescribeUndo(), "Set Damage in Меч.frt");
	EXPECT_EQ(world.Commands->WaitFor(world.Commands->Undo()).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.GetDamage(1u), "10");
	EXPECT_EQ(world.Commands->DescribeUndo(), "");
}

// Somebody writes a file of a command while it runs, after others of its files were changed: what is done of it is told, the
// documents and the history know it, and nothing of it is done twice. What somebody has written stays as he left it, and what
// lies beside it with it: undo takes the rest back, and where there is no rest nothing is offered. (Fails when the operation is
// planned again: the second plan finds the asset at its new place, and the first one's report is gone.)
TEST(CommandHistoryTest, ACommandOfWhichAPartIsDoneSaysSoAndIsUndone)
{
	for (const bool bTwo : { true, false })
	{
		SCOPED_TRACE(bTwo);
		OpenDocuments_T world("Наполовину", { "Лук", "Меч" });
		const FString bow = "/Project/Нове/Лук.frt";
		const FString sword = "/Project/Нове/Меч.frt";
		world.Tree.Vcs.SetAfterNextMove([&]
		{
			world.Tree.Write(GetMetaPath(bow), world.Tree.Read(GetMetaPath(bow)) + "# saved a moment ago\n");
		});
		SAssetCommand move = MakeFileCommand(AssetCommandKind_E::Move, kBow, bow);
		if (bTwo)
		{
			move.Items.push_back(AssetCommandItem_D { .From = FString(kSword), .To = sword });
		}
		const AssetCommandOutcome_D outcome = world.Commands->WaitFor(world.Commands->Submit(move));
		EXPECT_EQ(outcome.State, AssetCommandState_E::NotApplied) << outcome.Text.CStr();
		EXPECT_TRUE(outcome.Text.Contains("A part of it is done")) << outcome.Text.CStr();
		EXPECT_EQ(outcome.Text.Contains("cannot be undone"), !bTwo) << outcome.Text.CStr();
		EXPECT_EQ(outcome.Assets.size(), bTwo ? 2u : 1u);
		EXPECT_TRUE(world.Tree.Exists(bow));
		EXPECT_EQ(world.Get(0u).GetMountPath(), bow) << "its document follows the file";
		EXPECT_EQ(world.Commands->DescribeUndo().IsEmpty(), !bTwo);
		if (!bTwo)
		{
			continue;
		}
		EXPECT_EQ(world.Get(1u).GetMountPath(), sword);
		const AssetCommandOutcome_D undone = world.Commands->WaitFor(world.Commands->Undo());
		EXPECT_EQ(undone.State, AssetCommandState_E::Applied) << undone.Text.CStr();
		EXPECT_TRUE(world.Tree.Exists(kSword));
		EXPECT_EQ(world.Get(1u).GetMountPath(), kSword);
		EXPECT_TRUE(world.Tree.Exists(bow));
		EXPECT_TRUE(world.Tree.Read(GetMetaPath(bow)).Contains("saved a moment ago"));
		EXPECT_EQ(world.Get(0u).GetMountPath(), bow);
	}
}

TEST(CommandHistoryTest, ADocumentWithChangesBlocksACommandAboutItsFileAndFollowsItOnceItIsSaved)
{
	OpenDocuments_T world("Незбережене", { "Лук", "Меч" });
	world.SetDamage(0u, "24");
	SAssetCommand move = MakeFileCommand(AssetCommandKind_E::Move, kBow, "/Project/Нове/Лук.frt");
	const uint64 plan = world.Commands->RequestPlan(move);
	(void)world.Commands->WaitFor(plan);
	ASSERT_NE(world.Commands->GetPlan(plan), nullptr);
	EXPECT_EQ(world.Commands->GetPlan(plan)->DirtyDocuments, std::vector<FString> { FString(kBow) });

	const AssetCommandOutcome_D blocked = world.Commands->WaitFor(world.Commands->Submit(move));
	EXPECT_EQ(blocked.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(blocked.Text.Contains("unsaved changes")) << blocked.Text.CStr();
	EXPECT_TRUE(world.Tree.Exists(kBow));
	EXPECT_TRUE(world.Get(0u).IsDirty());

	move.Options.bSaveDirty = true;
	Do(world, move);
	EXPECT_EQ(world.Get(0u).GetMountPath(), "/Project/Нове/Лук.frt");
	EXPECT_FALSE(world.Get(0u).IsDirty());
	EXPECT_EQ(world.GetDamageOnDisk(0u), "24");

	// Of nobody's business to a command about another file.
	world.SetDamage(1u, "25");
	Do(world, MakeFileCommand(AssetCommandKind_E::Move, "/Project/Нове/Лук.frt", kBow));
	EXPECT_TRUE(world.Get(1u).IsDirty());
}

// A command that saves documents first is planned over what the command before it makes, as every other is. (Fails when it is
// planned while that one still runs: its file is not there yet.)
TEST(CommandHistoryTest, ACommandThatSavesFirstIsPlannedAfterTheOneBeforeIt)
{
	OpenDocuments_T world("Одна за одною", { "Лук" });
	const uint64 one = world.Commands->Submit(MakeFileCommand(AssetCommandKind_E::Move, kBow, "/Project/Нове/Лук.frt"));
	SAssetCommand further = MakeFileCommand(AssetCommandKind_E::Move, "/Project/Нове/Лук.frt", "/Project/Далі/Лук.frt");
	further.Options.bSaveDirty = true;
	const AssetCommandOutcome_D outcome = world.Commands->WaitFor(world.Commands->Submit(further));
	EXPECT_EQ(world.Commands->GetOutcome(one).State, AssetCommandState_E::Applied);
	EXPECT_EQ(outcome.State, AssetCommandState_E::Applied) << outcome.Text.CStr();
	EXPECT_EQ(world.Get(0u).GetMountPath(), "/Project/Далі/Лук.frt");
}

TEST(CommandHistoryTest, AnEditTypedWhileItsFileWaitsInTheQueueIsRefusedAndNotLost)
{
	OpenDocuments_T world("Набране", { "Лук", "Меч" });
	world.SetDamage(1u, "20");   // its first edit, for which it needs the writer
	world.bBusy = true;
	const uint64 one = world.Commands->Submit(MakeFileCommand(AssetCommandKind_E::Move, kBow, "/Project/Нове/Лук.frt"));
	WaitUntilItIsQueued(world, one);
	const AssetCommandOutcome_D typed =
		world.Commands->WaitFor(world.Commands->Submit(world.MakeEdit(world.Ids[0], "Damage", "24")));
	EXPECT_EQ(typed.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(typed.Text.Contains("it takes no change until 'Move Лук.frt to Нове' is done")) << typed.Text.CStr();
	EXPECT_EQ(world.GetDamage(0u), "10") << "what is typed is still in the widget";
	world.SetDamage(1u, "25");
	world.bBusy = false;
	EXPECT_EQ(world.Commands->WaitFor(one).State, AssetCommandState_E::Applied);
	world.SetDamage(0u, "24");
	EXPECT_EQ(world.Get(0u).GetMountPath(), "/Project/Нове/Лук.frt");
}

TEST(CommandHistoryTest, WhatHoldsAnEditIsSaidOnlyUntilItHasEnded)
{
	OpenDocuments_T world("Доки триває", { "Лук", "Меч" });
	world.SetDamage(1u, "20");
	world.bBusy = true;
	const uint64 one = world.Commands->Submit(MakeFileCommand(AssetCommandKind_E::Move, kBow, "/Project/Нове/Лук.frt"));
	WaitUntilItIsQueued(world, one);
	(void)world.Commands->WaitFor(world.Commands->Submit(world.MakeEdit(world.Ids[0], "Damage", "24")));
	const auto isSaid = [&world]
	{
		world.Commands->Pump();
		return world.Commands->GetStatus().Text.Contains("it takes no change until");
	};
	world.bBusy = false;
	const AssetCommandOutcome_D done = world.Commands->WaitFor(one);
	EXPECT_EQ(done.State, AssetCommandState_E::Applied);
	EXPECT_TRUE(isSaid()) << "nobody can have read it yet";
	EXPECT_TRUE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(10)));
	EXPECT_FALSE(done.Text.IsEmpty());
	EXPECT_EQ(world.Commands->GetStatus().Text, done.Text) << "nobody has been told of it yet";
}

TEST(CommandHistoryTest, ASaveWaitsForItsTurnAndAnEditMadeMeanwhileKeepsTheDocumentDirty)
{
	OpenDocuments_T world("Черга", { "Лук" });
	world.SetDamage(0u, "24");
	const std::filesystem::path outside = world.Tree.Tree / "Ззовні.frt";
	ASSERT_TRUE(platform::WriteFileText(outside, "$type: DocumentsTest.Weapon\nDamage: 7\n"));
	world.bBusy = true;
	const uint64 import = world.Commands->Submit(
		MakeFileCommand(AssetCommandKind_E::Import, FString::FromPath(outside), "/Project/Зброя/Спис.frt"));
	const uint64 save = world.Save({ 0u });
	world.SetDamage(0u, "25");
	EXPECT_EQ(world.Commands->GetOutcome(save).State, AssetCommandState_E::Queued);
	EXPECT_EQ(world.GetDamageOnDisk(0u), "10");
	EXPECT_GE(world.Commands->CountCommands(), 2u);
	world.bBusy = false;
	EXPECT_EQ(world.Commands->WaitFor(save).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.Commands->GetOutcome(import).State, AssetCommandState_E::Applied) << "it was asked for first";
	EXPECT_EQ(world.GetDamageOnDisk(0u), "24");
	EXPECT_EQ(world.GetDamage(0u), "25");
	EXPECT_TRUE(world.Get(0u).IsDirty());
	EXPECT_EQ(world.Commands->CountCommands(), 0u);
}

TEST(CommandHistoryTest, ADeletedAssetsDocumentClosesAndARewrittenOneIsReadAgainWithoutItsSteps)
{
	OpenDocuments_T world("Закриті", { "Лук", "Меч" });
	world.SetDamage(1u, "25");
	world.SetDamage(0u, "24");
	(void)world.Commands->WaitFor(world.Save({}));
	world.Select(1u);
	Do(world, MakeFileCommand(AssetCommandKind_E::Delete, kSword));
	EXPECT_EQ(world.Documents.Find(world.Ids[1]), nullptr);
	EXPECT_EQ(world.Commands->DescribeUndo(), "Delete Меч.frt");
	const AssetCommandOutcome_D back = world.Commands->WaitFor(world.Commands->Undo());
	EXPECT_EQ(back.State, AssetCommandState_E::Applied) << back.Text.CStr();
	EXPECT_EQ(back.Assets, std::vector<SAssetId> { world.Ids[1] }) << "it is selected again";
	EXPECT_TRUE(world.Tree.Read(kSword).Contains("Damage: 25"));
	EXPECT_EQ(world.Commands->DescribeUndo(), "Set Damage in Лук.frt") << "the closed document's steps went with it";

	const std::filesystem::path outside = world.Tree.Tree / "Ззовні.frt";
	ASSERT_TRUE(platform::WriteFileText(outside, "$type: DocumentsTest.Weapon\nDamage: 7\n"));
	SAssetCommand replace = MakeFileCommand(AssetCommandKind_E::Import, FString::FromPath(outside), kBow);
	replace.Items.front().OnTaken = OnTaken_E::ReplaceContents;
	Do(world, replace);
	EXPECT_EQ(world.GetDamage(0u), "7") << "the document has what the file has";
	EXPECT_FALSE(world.Get(0u).IsDirty());
	EXPECT_EQ(world.Commands->WaitFor(world.Commands->Undo()).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.GetDamage(0u), "24");
	EXPECT_EQ(world.Commands->DescribeUndo(), "") << "its own steps were steps of another content";
}

TEST(CommandHistoryTest, UndoAndRedoBringTheSelectionBack)
{
	OpenDocuments_T world("Виділення", { "Лук", "Меч" });
	world.Select(1u);
	Do(world, MakeFileCommand(AssetCommandKind_E::Move, kBow, "/Project/Нове/Лук.frt"));
	world.Select(0u);
	const auto getSelected = [&world]
	{
		(void)world.Selection.ApplyPending();
		const auto& entries = world.Selection.GetEntries();
		return entries.empty() ? SAssetId {} : entries.back().Asset;
	};
	EXPECT_EQ(world.Commands->WaitFor(world.Commands->Undo()).State, AssetCommandState_E::Applied);
	EXPECT_EQ(getSelected(), world.Ids[1]) << "what was selected before the command";
}

TEST(CommandHistoryTest, EditSourceChecksOutAndOpensOnlyWhatItMay)
{
	OpenDocuments_T world("Джерело", { "Лук" });
	world.Tree.Vcs.ClearCalls();
	SAssetCommand open = MakeFileCommand(AssetCommandKind_E::EditSource, {});
	open.Items.front().Asset = world.Ids[0];
	Do(world, open);
	ASSERT_EQ(world.Tree.Vcs.GetWriteCalls().size(), 1u);
	EXPECT_EQ(world.Tree.Vcs.GetWriteCalls().front().Name, "CheckOut");
	EXPECT_EQ(world.OpenedFiles, std::vector<FString> { "Лук.frt" });
	EXPECT_EQ(world.Commands->DescribeUndo(), "") << "nothing of the project's has changed";

	world.Tree.Vcs.Refuse("CheckOut", EVcsError::LockedByOther, "locked by Олена");
	const AssetCommandOutcome_D locked = world.Commands->WaitFor(world.Commands->Submit(open));
	EXPECT_EQ(locked.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(locked.Text.Contains("locked by Олена")) << locked.Text.CStr();
	EXPECT_EQ(world.OpenedFiles.size(), 1u);
}

// An operation that stopped in the middle stands in the journal: nothing is undone over it. Finished, it is the command that
// it was meant to be; ended where it stood, it is out of the history, which could not take it back.
TEST(CommandHistoryTest, ACommandThatStoppedHalfwayIsFinishedOrEndedByACommandToo)
{
	for (const bool bRetry : { true, false })
	{
		SCOPED_TRACE(bRetry);
		OpenDocuments_T world("Посередині", { "Лук", "Меч" });
		world.SetDamage(1u, "25");
		CAssetRepairs& repairs = *world.Registry->GetRepairs();
		repairs.GetWriter()->SetStopAfterStepForTest(2u);
		const AssetCommandOutcome_D stopped = world.Commands->WaitFor(
			world.Commands->Submit(MakeFileCommand(AssetCommandKind_E::Move, kBow, "/Project/Нове/Лук.frt")));
		repairs.GetWriter()->SetStopAfterStepForTest(~0u);
		EXPECT_EQ(stopped.State, AssetCommandState_E::NotApplied);
		EXPECT_TRUE(stopped.Text.Contains("\"Retry\" or \"Abandon\" in the Asset problems panel"))
			<< stopped.Text.CStr();
		const std::vector<UnfinishedOp_D> unfinished = repairs.GetUnfinishedOps();
		ASSERT_EQ(unfinished.size(), 1u);
		EXPECT_EQ(world.Commands->DescribeUndo(), "Move Лук.frt to Нове");
		const AssetCommandOutcome_D undo = world.Commands->WaitFor(world.Commands->Undo());
		EXPECT_EQ(undo.State, AssetCommandState_E::Refused);
		EXPECT_TRUE(undo.Text.Contains("it stopped halfway")) << undo.Text.CStr();

		const AssetCommandKind_E kind =
			bRetry ? AssetCommandKind_E::RetryOperation : AssetCommandKind_E::AbandonOperation;
		Do(world, MakeFileCommand(kind, unfinished.front().Root));
		EXPECT_TRUE(repairs.GetUnfinishedOps().empty());
		if (bRetry)
		{
			EXPECT_TRUE(world.Tree.Exists("/Project/Нове/Лук.frt.meta"));
			EXPECT_EQ(world.Get(0u).GetMountPath(), "/Project/Нове/Лук.frt") << "its document follows then, too";
			EXPECT_EQ(world.Commands->DescribeUndo(), "Move Лук.frt to Нове");
			EXPECT_EQ(world.Commands->WaitFor(world.Commands->Undo()).State, AssetCommandState_E::Applied);
			EXPECT_TRUE(world.Tree.Exists(kBow));
			EXPECT_EQ(world.Get(0u).GetMountPath(), kBow);
		}
		EXPECT_EQ(world.Commands->DescribeUndo(), "Set Damage in Меч.frt");
	}
}

// While an undo waits or runs, the files that it takes back are held, in whatever case somebody writes their paths, and no
// others; so is what lies in a folder that it takes away. (Fails when the files of an undo are left out of what it holds.)
TEST(CommandHistoryTest, AnUndoHoldsTheFilesThatItTakesBackAndNoOthers)
{
	OpenDocuments_T world("Тримає", { "Лук", "Меч" });
	Do(world, MakeFileCommand(AssetCommandKind_E::Move, kBow, "/Project/Нове/Лук.frt"));
	const uint64 undo = world.Commands->Undo();
	ASSERT_NE(undo, 0u);
	const auto isHeld = [&world] (FStringView MountPath) { return world.Commands->IsTouched({}, MountPath); };
	EXPECT_TRUE(isHeld("/Project/Нове/Лук.frt"));
	EXPECT_TRUE(isHeld("/project/нове/ЛУК.frt"));
	EXPECT_TRUE(isHeld("/Project/Нове/Лук.frt.meta"));
	EXPECT_TRUE(isHeld(kBow));
	EXPECT_TRUE(isHeld("/Project/Нове")) << "it goes with the last file in it";
	EXPECT_TRUE(isHeld("/Project/Нове/Інше.frt"));
	EXPECT_FALSE(isHeld(kSword));
	EXPECT_FALSE(isHeld("/Project/Зброя"));
	EXPECT_EQ(world.Commands->WaitFor(undo).State, AssetCommandState_E::Applied);
	EXPECT_FALSE(isHeld(kBow));
}

// What was edited after an operation had stopped halfway belongs to whoever typed it, and stays when the operation is finished:
// by hand, which asks for a save where a file is still to be written, or by the next command, which finishes it on its way.
// (Fails when the documents follow a second time what they had followed, and when they are read again in spite of edits.)
TEST(CommandHistoryTest, EditsMadeSinceAnOperationStoppedStayWhoeverFinishesIt)
{
	for (const bool bRetry : { true, false })
	{
		SCOPED_TRACE(bRetry);
		OpenDocuments_T world("Відтоді", { "Лук", "Меч" });
		SAssetCommand import;
		import.Kind = AssetCommandKind_E::Import;
		for (const FStringView path : { kBow, kSword })
		{
			const std::filesystem::path outside = world.Tree.Tree.Root / FString(GetMountPathLeaf(path)).ToPath();
			ASSERT_TRUE(platform::WriteFileText(outside, "$type: DocumentsTest.Weapon\nDamage: 7\n"));
			import.Items.push_back(AssetCommandItem_D {
				.From = FString::FromPath(outside), .To = FString(path), .OnTaken = OnTaken_E::ReplaceContents
			});
		}
		CAssetRepairs& repairs = *world.Registry->GetRepairs();
		repairs.GetWriter()->SetStopAfterStepForTest(1u);
		const AssetCommandOutcome_D stopped = world.Commands->WaitFor(world.Commands->Submit(import));
		repairs.GetWriter()->SetStopAfterStepForTest(~0u);
		EXPECT_EQ(stopped.State, AssetCommandState_E::NotApplied) << stopped.Text.CStr();
		const std::vector<UnfinishedOp_D> unfinished = repairs.GetUnfinishedOps();
		ASSERT_EQ(unfinished.size(), 1u);
		world.BeginFrame();
		ASSERT_EQ(world.GetDamage(0u), "7") << "the first file is written, and its document read again";
		ASSERT_EQ(world.GetDamageOnDisk(1u), "10");

		world.SetDamage(0u, "30");
		world.SetDamage(1u, "31");
		if (bRetry)
		{
			const SAssetCommand retry = MakeFileCommand(AssetCommandKind_E::RetryOperation, unfinished.front().Root);
			const AssetCommandOutcome_D refused = world.Commands->WaitFor(world.Commands->Submit(retry));
			EXPECT_EQ(refused.State, AssetCommandState_E::Refused);
			EXPECT_TRUE(refused.Text.Contains("unsaved changes")) << refused.Text.CStr();
			EXPECT_EQ(world.GetDamageOnDisk(1u), "10");
			EXPECT_EQ(world.Commands->WaitFor(world.Commands->Undo()).State, AssetCommandState_E::Applied);
			Do(world, retry);
		}
		else
		{
			Do(world, MakeFileCommand(AssetCommandKind_E::NewFolder, {}, "/Project/Нове"));
		}
		world.BeginFrame();
		EXPECT_TRUE(repairs.GetUnfinishedOps().empty());
		EXPECT_EQ(world.GetDamageOnDisk(1u), "7");
		EXPECT_EQ(world.GetDamage(1u), bRetry ? "7" : "31");
		EXPECT_EQ(world.Get(1u).IsDirty(), !bRetry);
		EXPECT_EQ(world.GetDamage(0u), "30") << "its file was done with before the edit";
		EXPECT_TRUE(world.Get(0u).IsDirty());
	}
}

TEST(CommandHistoryTest, ADocumentWithEditsStaysOpenWhenItsFileIsDeletedAfterAll)
{
	OpenDocuments_T world("Усе ж", { "Лук", "Меч" });
	SAssetCommand remove = MakeFileCommand(AssetCommandKind_E::Delete, kBow);
	remove.Items.push_back(AssetCommandItem_D { .From = FString(kSword) });
	CAssetRepairs& repairs = *world.Registry->GetRepairs();
	repairs.GetWriter()->SetStopAfterStepForTest(2u);
	const AssetCommandOutcome_D stopped = world.Commands->WaitFor(world.Commands->Submit(remove));
	repairs.GetWriter()->SetStopAfterStepForTest(~0u);
	EXPECT_EQ(stopped.State, AssetCommandState_E::NotApplied) << stopped.Text.CStr();
	ASSERT_EQ(repairs.GetUnfinishedOps().size(), 1u);
	EXPECT_EQ(world.Documents.Find(world.Ids[0]), nullptr) << "its file is gone";
	ASSERT_NE(world.Documents.Find(world.Ids[1]), nullptr);
	world.SetDamage(1u, "31");
	Do(world, MakeFileCommand(AssetCommandKind_E::NewFolder, {}, "/Project/Нове"));
	world.BeginFrame();
	EXPECT_FALSE(world.Tree.Exists(kSword));
	ASSERT_NE(world.Documents.Find(world.Ids[1]), nullptr) << "what was typed is nowhere else";
	EXPECT_EQ(world.GetDamage(1u), "31");
	EXPECT_TRUE(world.Get(1u).IsDirty());
}

TEST(CommandHistoryTest, ARepairIsACommandWithoutAnEntry)
{
	OpenDocuments_T world("Полагодити", { "Лук" });
	SAssetCommand repair;
	repair.Kind = AssetCommandKind_E::Repair;
	SLifecycleAction& action = repair.Repairs.emplace_back();
	action.Kind = ELifecycleAction::ReGuid;
	action.Path = GetMetaPath(kBow);
	action.Guid = SGuid::NewRandom();
	action.Remap = { { world.Ids[0].Guid, action.Guid } };
	Do(world, repair);
	const std::optional<SAssetMeta> meta = world.Tree.ReadMeta(GetMetaPath(kBow));
	ASSERT_TRUE(meta.has_value());
	EXPECT_EQ(meta->Guid, action.Guid);
	EXPECT_EQ(world.Commands->DescribeUndo(), "");
}
#endif
