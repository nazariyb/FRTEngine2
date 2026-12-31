// What stands between the wish to close the editor and its end (Editor/Source/EditorClosing.h). Invariants:
// - nothing unsaved: it ends at once, and says so once;
// - somebody to ask: one question names every document with changes, also one that has not taken its edit yet, all of them
//   ticked; Cancel changes nothing, and the next wish asks anew;
// - it ends only when what was ticked is saved: what was not is lost, and said before; a save that is refused brings the
//   question back with the reason beside its file and the ways out of it, and so does an edit that was made while it waited,
//   also in a file whose changes were given up, but not one that waited already when they were;
// - nobody to ask: it ends, and the log names what is lost;
// - it waits for the command at work. Told not to, it drops what has not begun, waits for the operation that is writing and for
//   nothing else, and draws its frames meanwhile.
#include <gtest/gtest.h>

#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <thread>

#include "TestCommon.h"
#include "Assets/Editing/OpenDocumentsTestUtils.h"
#include "Log/LogCapture.h"
#include "Platform/Timestamp.h"

#include "EditorClosing.h"

using namespace frt;
using namespace frt::assets;
using editor::ClosingKind_E;


namespace
{
// The places of the question's buttons.
constexpr uint32 kSave = 0u;
constexpr uint32 kDiscard = 1u;
constexpr uint32 kCancel = 2u;


// The question that waits for its answer.
struct Question_D
{
	editor::EditorDialog_D Dialog;
	editor::DialogQueue_T::Answer_T OnAnswer;
	editor::DialogQueue_T::Change_T OnChanged;
};


class ClosingWorld_T
{
public:
	explicit ClosingWorld_T (FStringView Name)
		: World(Name, { "Лук", "Меч", "Спис" })
		, Closing(World.Documents, [this] (
			editor::EditorDialog_D Dialog,
			editor::DialogQueue_T::Answer_T OnAnswer,
			editor::DialogQueue_T::Change_T OnChanged)
		{
			++Asked;
			Question = Question_D { std::move(Dialog), std::move(OnAnswer), std::move(OnChanged) };
			Question->OnChanged(Question->Dialog);
		})
	{}

	// Unticks the line of a weapon.
	void Untick (uint32 Index)
	{
		const auto line =
			std::ranges::find(Question->Dialog.Lines, World.Get(Index).GetMountPath(), &PlanChoice_D::Subject);
		ASSERT_NE(line, Question->Dialog.Lines.end());
		line->bSelected = false;
		Question->OnChanged(Question->Dialog);
	}

	void Press (uint32 Button)
	{
		const Question_D answered = std::move(*Question);
		Question.reset();
		answered.OnAnswer(answered.Dialog, Button);
	}

	// Frames until it says what to do, or Count of them.
	[[nodiscard]] ClosingKind_E Run (uint32 Count = 10u)
	{
		for (uint32 frame = 0u; frame < Count; ++frame)
		{
			World.BeginFrame();
			if (const ClosingKind_E kind = Closing.Update(World.Commands.get()); kind != ClosingKind_E::None)
			{
				return kind;
			}
		}
		return ClosingKind_E::None;
	}

	// Frames beside an operation that goes on, until Done or for so long. None: it said nothing in that time.
	template <typename TDone>
	[[nodiscard]] ClosingKind_E RunBeside (double Seconds, TDone Done)
	{
		const uint64 deadline = platform::MakeDeadline(Seconds);
		while (!Done() && platform::ReadTimestamp() < deadline)
		{
			(void)World.Pool.PumpCompletions();
			World.Registry->Pump();
			World.Commands->Pump();
			(void)World.Documents.ApplyPending();
			if (const ClosingKind_E kind = Closing.Update(World.Commands.get()); kind != ClosingKind_E::None)
			{
				return kind;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return ClosingKind_E::None;
	}

	[[nodiscard]] ClosingKind_E RunBeside (double Seconds)
	{
		return RunBeside(Seconds, [] { return false; });
	}

	test::documents::OpenDocuments_T World;
	std::optional<Question_D> Question;
	uint32 Asked = 0u;
	editor::EditorClosing_T Closing;
};


// The next save stands still in the middle of its write until it is let go.
class HeldWrite_T
{
public:
	explicit HeldWrite_T (ClosingWorld_T& InWorld)
		: World(InWorld)
	{
		World.World.Tree.Vcs.SetDuringNextCheckOut([held = Held]
		{
			held->bBegun.store(true);
			while (!held->bReleased.load())
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});
	}

	~HeldWrite_T () { Release(); }

	void WaitUntilItWrites ()
	{
		(void)World.RunBeside(60.0, [this] { return Held->bBegun.load(); });
		ASSERT_TRUE(Held->bBegun.load());
	}

	void Release () { Held->bReleased.store(true); }

private:
	struct Held_T
	{
		std::atomic<bool> bBegun = false;
		std::atomic<bool> bReleased = false;
	};


	ClosingWorld_T& World;
	std::shared_ptr<Held_T> Held = std::make_shared<Held_T>();
};
}


TEST(EditorClosingTest, WithNothingUnsavedItEndsAtOnceAndSaysSoOnce)
{
	ClosingWorld_T world("Кінець без змін");
	EXPECT_EQ(world.Run(), ClosingKind_E::None) << "nobody wants to close it";
	world.Closing.Request(ClosingKind_E::SwitchProject, true);
	EXPECT_EQ(world.Run(1u), ClosingKind_E::SwitchProject);
	EXPECT_EQ(world.Asked, 0u);
	EXPECT_EQ(world.Run(), ClosingKind_E::None);
}

TEST(EditorClosingTest, OneQuestionNamesWhatIsUnsavedAndCancelChangesNothing)
{
	ClosingWorld_T world("Запитання");
	world.World.SetDamage(0u, "24");
	// Typed last: its document has not taken it yet.
	(void)world.World.Commands->Submit(world.World.MakeEdit(world.World.Ids[2], "Damage", "26"));
	world.Closing.Request(ClosingKind_E::Exit, true);
	EXPECT_EQ(world.Closing.Update(world.World.Commands.get()), ClosingKind_E::None);
	ASSERT_TRUE(world.Question.has_value());
	const editor::EditorDialog_D dialog = world.Question->Dialog;
	EXPECT_EQ(dialog.Title, "Save changes before closing?");
	ASSERT_EQ(dialog.Lines.size(), 2u);
	EXPECT_EQ(dialog.Lines[0].Subject, "/Project/Зброя/Лук.frt");
	EXPECT_EQ(dialog.Lines[1].Subject, "/Project/Зброя/Спис.frt");
	EXPECT_TRUE(dialog.Lines[0].bSelected && dialog.Lines[1].bSelected && dialog.bTicks);
	EXPECT_TRUE(dialog.Notes.empty());
	ASSERT_EQ(dialog.Buttons.size(), 3u);
	EXPECT_EQ(dialog.Buttons[kSave].Label, "Save and close");
	EXPECT_EQ(dialog.Buttons[kDiscard].Label, "Discard all and close");
	EXPECT_EQ(dialog.Buttons[kCancel].Label, "Cancel");

	// The window's cross again, and Switch Project: one question is enough.
	world.Closing.Request(ClosingKind_E::SwitchProject, true);
	EXPECT_EQ(world.Run(), ClosingKind_E::None);
	EXPECT_EQ(world.Asked, 1u);
	world.Press(kCancel);
	EXPECT_EQ(world.Run(), ClosingKind_E::None);
	EXPECT_EQ(world.World.Documents.GetDirtyDocuments().size(), 2u);
	EXPECT_EQ(world.World.GetDamageOnDisk(0u), "10");

	world.Closing.Request(ClosingKind_E::Exit, true);
	EXPECT_EQ(world.Run(), ClosingKind_E::None);
	EXPECT_EQ(world.Asked, 2u) << "a question that was answered with no is asked again";
}

TEST(EditorClosingTest, ItSavesWhatIsTickedThenEndsAndLosesOnlyWhatIsNot)
{
	ClosingWorld_T world("Збереження");
	for (uint32 index = 0u; index < 3u; ++index)
	{
		world.World.SetDamage(index, "24");
	}
	world.Closing.Request(ClosingKind_E::Exit, true);
	EXPECT_EQ(world.Run(1u), ClosingKind_E::None);
	ASSERT_TRUE(world.Question.has_value());
	ASSERT_NO_FATAL_FAILURE(world.Untick(1u));
	EXPECT_EQ(world.Question->Dialog.Notes, (std::vector<FString> { "Changes in 1 file will be lost." }));
	ASSERT_NO_FATAL_FAILURE(world.Untick(2u));
	EXPECT_EQ(world.Question->Dialog.Notes, (std::vector<FString> { "Changes in 2 files will be lost." }));
	world.Press(kSave);
	// The writer has something else to do: the editor waits for it.
	world.World.bBusy = true;
	EXPECT_EQ(world.Run(), ClosingKind_E::None);
	EXPECT_EQ(world.World.GetDamageOnDisk(0u), "10");
	world.World.bBusy = false;
	EXPECT_EQ(world.Run(), ClosingKind_E::Exit);
	EXPECT_EQ(world.World.GetDamageOnDisk(0u), "24");
	EXPECT_EQ(world.World.GetDamageOnDisk(1u), "10");
	EXPECT_EQ(world.World.GetDamageOnDisk(2u), "10");
	EXPECT_EQ(world.Asked, 1u);
}

TEST(EditorClosingTest, DiscardAllEndsAndWritesNothing)
{
	ClosingWorld_T world("Без збереження");
	world.World.SetDamage(0u, "24");
	world.Closing.Request(ClosingKind_E::Exit, true);
	EXPECT_EQ(world.Run(1u), ClosingKind_E::None);
	ASSERT_TRUE(world.Question.has_value());
	EXPECT_TRUE(world.Question->Dialog.Buttons[kDiscard].bDiscards);
	world.Press(kDiscard);
	EXPECT_EQ(world.Run(), ClosingKind_E::Exit);
	EXPECT_EQ(world.World.GetDamageOnDisk(0u), "10");
}

TEST(EditorClosingTest, ARefusedSaveBringsTheQuestionBackWithItsReason)
{
	ClosingWorld_T world("Відмова у збереженні");
	for (uint32 index = 0u; index < 3u; ++index)
	{
		world.World.SetDamage(index, "24");
	}
	world.World.ChangeOnDisk(0u, "99");
	world.Closing.Request(ClosingKind_E::SwitchProject, true);
	EXPECT_EQ(world.Run(1u), ClosingKind_E::None);
	ASSERT_TRUE(world.Question.has_value());
	ASSERT_NO_FATAL_FAILURE(world.Untick(2u));
	world.Press(kSave);
	EXPECT_EQ(world.Run(), ClosingKind_E::None) << "a file that is not saved keeps the editor open";
	ASSERT_TRUE(world.Question.has_value());
	const std::vector<PlanChoice_D> lines = world.Question->Dialog.Lines;
	ASSERT_EQ(lines.size(), 2u) << "the one that is saved is gone from the list";
	EXPECT_EQ(lines[0].Subject, "/Project/Зброя/Лук.frt");
	EXPECT_FALSE(lines[0].Refusal.IsEmpty());
	EXPECT_TRUE(lines[0].bSelected);
	EXPECT_EQ(lines[1].Subject, "/Project/Зброя/Спис.frt");
	EXPECT_TRUE(lines[1].Refusal.IsEmpty());
	EXPECT_FALSE(lines[1].bSelected) << "what nobody wanted is not wanted now either";
	EXPECT_EQ(world.World.GetDamageOnDisk(0u), "99");
	EXPECT_EQ(world.World.GetDamageOnDisk(1u), "24");
	// To save it again would be refused again.
	constexpr FStringView kWaysOut =
		"1 file was not saved. Untick it to close without its changes, or cancel and use Revert in the Inspector.";
	EXPECT_EQ(
		world.Question->Dialog.Notes, (std::vector<FString> { FString(kWaysOut), "Changes in 1 file will be lost." }));

	ASSERT_NO_FATAL_FAILURE(world.Untick(0u));
	EXPECT_EQ(world.Question->Dialog.Notes, (std::vector<FString> { "Changes in 2 files will be lost." }));
	world.Press(kSave);
	EXPECT_EQ(world.Run(), ClosingKind_E::SwitchProject) << "nothing is ticked: nothing is left to save";
}

TEST(EditorClosingTest, WhatIsEditedWhileItWaitsIsAskedAboutToo)
{
	ClosingWorld_T world("Правка наприкінці");
	world.World.SetDamage(0u, "24");
	world.Closing.Request(ClosingKind_E::Exit, true);
	EXPECT_EQ(world.Run(1u), ClosingKind_E::None);
	ASSERT_TRUE(world.Question.has_value());
	world.Press(kDiscard);
	world.World.bBusy = true;
	(void)world.World.Save({ 1u });
	EXPECT_EQ(world.Run(), ClosingKind_E::None);
	EXPECT_TRUE(world.Closing.IsFinishing());
	world.World.bBusy = false;
	world.World.SetDamage(1u, "25");
	EXPECT_EQ(world.Run(), ClosingKind_E::None);
	EXPECT_EQ(world.Asked, 2u);
	ASSERT_TRUE(world.Question.has_value());
	ASSERT_EQ(world.Question->Dialog.Lines.size(), 2u);
	EXPECT_FALSE(world.Question->Dialog.Lines[0].bSelected);
	EXPECT_TRUE(world.Question->Dialog.Lines[1].bSelected);
	world.Press(kSave);
	EXPECT_EQ(world.Run(), ClosingKind_E::Exit);
	EXPECT_EQ(world.World.GetDamageOnDisk(0u), "10");
	EXPECT_EQ(world.World.GetDamageOnDisk(1u), "25");
}

TEST(EditorClosingTest, WhatIsEditedAfterItWasGivenUpIsAskedAboutAgain)
{
	ClosingWorld_T world("Правка відпущеного");
	world.World.SetDamage(0u, "24");
	world.World.SetDamage(1u, "25");
	world.Closing.Request(ClosingKind_E::Exit, true);
	EXPECT_EQ(world.Run(1u), ClosingKind_E::None);
	ASSERT_TRUE(world.Question.has_value());
	ASSERT_NO_FATAL_FAILURE(world.Untick(1u));
	world.World.bBusy = true;
	world.Press(kSave);
	EXPECT_EQ(world.Run(), ClosingKind_E::None);
	world.World.SetDamage(1u, "26");
	world.World.bBusy = false;
	EXPECT_EQ(world.Run(), ClosingKind_E::None) << "25 was given up, not 26";
	EXPECT_EQ(world.Asked, 2u);
	ASSERT_TRUE(world.Question.has_value());
	ASSERT_EQ(world.Question->Dialog.Lines.size(), 1u);
	EXPECT_TRUE(world.Question->Dialog.Lines[0].bSelected);
	world.Press(kSave);
	EXPECT_EQ(world.Run(), ClosingKind_E::Exit);
	EXPECT_EQ(world.World.GetDamageOnDisk(1u), "26");
}

TEST(EditorClosingTest, AnEditThatWaitsWhenItsFileIsGivenUpGoesWithItAndNotOneAfterIt)
{
	for (const bool bGoesOn : { false, true })
	{
		SCOPED_TRACE(bGoesOn);
		ClosingWorld_T world(bGoesOn ? "Правка після відмови" : "Правка в черзі");
		world.World.bCheckOutOnPool = true;
		world.World.SetDamage(1u, "25");
		world.World.bBusy = true;
		// The first edit of its document: it waits until the file can be checked out.
		(void)world.World.Commands->Submit(world.World.MakeEdit(world.World.Ids[0], "Damage", "24"));
		world.Closing.Request(ClosingKind_E::Exit, true);
		EXPECT_EQ(world.Run(), ClosingKind_E::None);
		ASSERT_TRUE(world.Question.has_value());
		ASSERT_EQ(world.Question->Dialog.Lines.size(), 2u)
			<< "one is not in its document yet, and would be lost all the same";
		ASSERT_NO_FATAL_FAILURE(world.Untick(0u));
		world.Press(kSave);
		EXPECT_EQ(world.Run(), ClosingKind_E::None);
		if (bGoesOn)
		{
			(void)world.World.Commands->Submit(world.World.MakeEdit(world.World.Ids[0], "Damage", "26"));
		}
		world.World.bBusy = false;
		world.World.BeginFrame();
		EXPECT_TRUE(world.World.Pool.PumpUntil([&world] { return world.World.Pool.IsIdle(); }, 60.0));
		world.World.BeginFrame();
		EXPECT_EQ(world.World.GetDamage(0u), bGoesOn ? "26" : "24") << "it has arrived meanwhile";
		EXPECT_EQ(world.Run(), bGoesOn ? ClosingKind_E::None : ClosingKind_E::Exit);
		EXPECT_EQ(world.Asked, bGoesOn ? 2u : 1u) << "24 was given up before";
		EXPECT_EQ(world.World.GetDamageOnDisk(0u), "10");
		EXPECT_EQ(world.World.GetDamageOnDisk(1u), "25");
	}
}

TEST(EditorClosingTest, WithNobodyToAskItEndsAndTheLogNamesWhatIsLost)
{
	ClosingWorld_T world("Сценарій");
	world.World.SetDamage(1u, "24");
	world.Closing.Request(ClosingKind_E::Exit, false);
	std::vector<FString> lines;
	{
		const test::CLogCapture capture;
		EXPECT_EQ(world.Run(1u), ClosingKind_E::Exit);
		lines = capture.GetLines();
	}
	EXPECT_EQ(world.Asked, 0u);
	EXPECT_EQ(
		lines, (std::vector<FString> { "[editor] closing without the unsaved changes in /Project/Зброя/Меч.frt\n" }));
	EXPECT_EQ(world.World.GetDamageOnDisk(1u), "10");
}

TEST(EditorClosingTest, WithNobodyToAskASaveAtWorkIsWaitedForAndNotCalledLost)
{
	ClosingWorld_T world("Сценарій зі збереженням");
	world.World.SetDamage(0u, "24");
	world.World.bBusy = true;
	(void)world.World.Save({ 0u });
	world.Closing.Request(ClosingKind_E::Exit, false);
	const test::CLogCapture capture;
	EXPECT_EQ(world.Run(), ClosingKind_E::None);
	world.World.bBusy = false;
	EXPECT_EQ(world.Run(), ClosingKind_E::Exit);
	EXPECT_EQ(world.World.GetDamageOnDisk(0u), "24");
	EXPECT_TRUE(capture.GetLines().empty());
}

TEST(EditorClosingTest, ItWaitsForTheCommandAtWorkUnlessItIsToldNotTo)
{
	ClosingWorld_T world("Черга");
	world.World.bBusy = true;
	(void)world.World.Save({ 0u });
	world.Closing.Request(ClosingKind_E::Exit, false);
	EXPECT_EQ(world.Run(), ClosingKind_E::None);
	EXPECT_TRUE(world.Closing.IsFinishing());
	world.Closing.CloseNow();
	EXPECT_EQ(world.Run(1u), ClosingKind_E::Exit) << "nothing is written, so there is nothing to wait for";
	EXPECT_FALSE(world.Closing.IsFinishing());

	(void)world.World.Save({ 0u });
	world.Closing.Request(ClosingKind_E::Exit, false);
	EXPECT_EQ(world.Run(), ClosingKind_E::None) << "the next time it waits again";
	world.World.bBusy = false;
	EXPECT_EQ(world.Run(), ClosingKind_E::Exit);
}

// The end waits for the operation that writes in any case. Whoever waits there without a frame has a dead window, and Windows
// offers to end the program in the middle of its write. (Fails when "Close now" ends the editor while an operation writes.)
TEST(EditorClosingTest, CloseNowGoesOnWithItsFramesUntilTheOperationThatWritesHasEnded)
{
	ClosingWorld_T world("Зараз же");
	world.World.SetDamage(0u, "24");
	world.World.SetDamage(1u, "25");
	HeldWrite_T held(world);
	const uint64 written = world.World.Save({ 0u });
	const uint64 waits = world.World.Save({ 1u });
	held.WaitUntilItWrites();
	world.Closing.Request(ClosingKind_E::Exit, false);
	EXPECT_EQ(world.RunBeside(0.1), ClosingKind_E::None);
	world.Closing.CloseNow();
	EXPECT_EQ(world.RunBeside(0.5), ClosingKind_E::None);
	EXPECT_TRUE(world.Closing.IsFinishing());
	EXPECT_EQ(world.World.Commands->GetOutcome(written).State, AssetCommandState_E::Running);
	EXPECT_EQ(world.World.Commands->GetStatus().Ticket, written) << "the line goes on telling of it";
	const AssetCommandOutcome_D dropped = world.World.Commands->GetOutcome(waits);
	EXPECT_EQ(dropped.State, AssetCommandState_E::Refused);
	EXPECT_EQ(dropped.Text, "Not saved: Меч.frt: the project is closing");
	EXPECT_TRUE(world.World.Get(1u).IsDirty() && !world.World.Get(1u).IsSaving());

	held.Release();
	EXPECT_EQ(world.RunBeside(60.0), ClosingKind_E::Exit);
	EXPECT_EQ(world.World.GetDamageOnDisk(0u), "24");
	EXPECT_EQ(world.World.GetDamageOnDisk(1u), "10") << "it had not begun";
}

// What was dropped is unsaved again, and is asked about at once; whoever cancels then goes on working.
TEST(EditorClosingTest, WhatCloseNowDroppedIsAskedAboutAndCancelGoesOn)
{
	ClosingWorld_T world("Передумав");
	world.World.SetDamage(0u, "24");
	world.World.SetDamage(1u, "25");
	HeldWrite_T held(world);
	const uint64 written = world.World.Save({ 0u });
	(void)world.World.Save({ 1u });
	held.WaitUntilItWrites();
	// Both have changes until they are written, and a person has said that these may be lost.
	world.Closing.Request(ClosingKind_E::Exit, true);
	(void)world.RunBeside(0.1);
	ASSERT_TRUE(world.Question.has_value());
	world.Press(kDiscard);
	EXPECT_EQ(world.RunBeside(0.1), ClosingKind_E::None);
	world.Closing.CloseNow();
	EXPECT_EQ(world.RunBeside(0.1), ClosingKind_E::None);
	(void)world.World.Commands->Submit(world.World.MakeEdit(world.World.Ids[1], "Damage", "26"));
	(void)world.RunBeside(0.1);
	ASSERT_TRUE(world.Question.has_value()) << "an edit after the answer";
	world.Press(kCancel);
	EXPECT_FALSE(world.Closing.IsFinishing());
	held.Release();
	EXPECT_EQ(world.World.Commands->WaitFor(written).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.World.Commands->WaitFor(world.World.Save({ 1u })).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.World.GetDamageOnDisk(1u), "26");
	EXPECT_EQ(world.World.Commands->CountCommands(), 0u);
}

// An operation that waits for git keeps nobody: how long that takes is git's, and the next start goes on with it.
TEST(EditorClosingTest, CloseNowDoesNotWaitForAnOperationThatGitHolds)
{
	ClosingWorld_T world("Поруч із git");
	world.World.SetDamage(0u, "24");
	HeldWrite_T held(world);
	(void)world.World.Save({ 0u });
	held.WaitUntilItWrites();
	world.World.Tree.Vcs.SetBusy(true, true);
	world.Closing.Request(ClosingKind_E::Exit, false);
	EXPECT_EQ(world.RunBeside(0.1), ClosingKind_E::None);
	world.Closing.CloseNow();
	EXPECT_EQ(world.RunBeside(60.0), ClosingKind_E::Exit);
	world.World.Tree.Vcs.SetBusy(false, false);
}

// One that counts no step for a while, since it looks at its files first or copies a large one, is not one that git holds: a
// program that shows the state of a repository takes the lock for a moment, and a checkout in the engine's repository has
// nothing to do with a project's file. (Fails when a lock in one frame, or one anywhere, is enough: the window is dead for the
// rest of the write.)
TEST(EditorClosingTest, CloseNowGoesOnWhenGitIsBusyForAMomentOrInAnotherRepository)
{
	test::CRecordingVcsProvider engine;
	ClosingWorld_T world("Мить git");
	world.World.Registry->GetRepairs()->SetProvider(EngineMountId, &engine);
	world.World.SetDamage(0u, "24");
	HeldWrite_T held(world);
	(void)world.World.Save({ 0u });
	held.WaitUntilItWrites();
	world.Closing.Request(ClosingKind_E::Exit, false);
	world.Closing.CloseNow();
	EXPECT_EQ(world.RunBeside(1.5), ClosingKind_E::None) << "nothing is counted, and no git is there";

	world.World.Tree.Vcs.SetBusy(true, true);
	EXPECT_EQ(world.RunBeside(0.2), ClosingKind_E::None) << "for a moment";
	world.World.Tree.Vcs.SetBusy(false, false);
	engine.SetBusy(true, true);
	EXPECT_EQ(world.RunBeside(1.5), ClosingKind_E::None) << "in the engine's repository";
	engine.SetBusy(false, false);
	EXPECT_TRUE(world.Closing.IsFinishing());

	held.Release();
	EXPECT_EQ(world.RunBeside(60.0), ClosingKind_E::Exit);
	EXPECT_EQ(world.World.GetDamageOnDisk(0u), "24");
}
#endif
