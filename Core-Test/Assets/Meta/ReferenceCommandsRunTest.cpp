// The commands that change what refers to what, as AssetCommands_T runs them, whichever dialog, menu or verb asked. Invariants:
// - each is one entry of the one history: undone, done again and undone once more, every byte is as it was each time, and nothing
//   is left for the lifecycle to repair;
// - a file that somebody saves between the plan and the run is taken as it is then, and never written over or trashed as it was;
// - each ends whole after a stop at any of its steps, by "Retry" or by the next start;
// - one that ended with a part of it done says why and what is done, and can be given again once that is taken back;
// - what is open and not saved is saved first, or stops the command, where the command would write its file or take away an id
//   that it may say;
// - while a source file cannot be read, nothing that it may name goes;
// - the status line says what was done, what was left, and nothing where nothing was done;
// - any row of them leads every reference where it should, and is undone whole (seeded; FRT_RANDOM_REFERENCES sets the rounds).
#include <gtest/gtest.h>

#include "BuildConfig.h"
#include "TestCommon.h"
#include "TestProcess.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <atomic>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <io.h>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <share.h>
#include <sys/stat.h>
#include <thread>
#include <utility>
#include <vector>

#include "ReferenceCommandsTestUtils.h"

#include "Assets/FileWatcherService.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Registry/RegistryView.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::references;


namespace
{
[[nodiscard]] CAssetWriter& WriterOf (ReferenceWorld_T& World)
{
	return *World.Repairs().GetWriterOf(ProjectMountId);
}

SAssetCommand MakeRetry ()
{
	return MakeCommand(AssetCommandKind_E::RetryOperation, { MakeItem({}, {}, "/Project") });
}

SAssetCommand MakeMove (std::initializer_list<FStringView> Guids, FStringView Folder)
{
	SAssetCommand command = MakeCommand(AssetCommandKind_E::Move, {});
	for (const FStringView guid : Guids)
	{
		command.Items.push_back(MakeItem(IdOf(guid), {}, {}, P(FString::Format("{}/{}.frt", Folder, guid.Left(1u)))));
	}
	return command;
}

SAssetCommand MakeDelete (std::initializer_list<FStringView> Guids)
{
	SAssetCommand command = MakeCommand(AssetCommandKind_E::Delete, {});
	for (const FStringView guid : Guids)
	{
		command.Items.push_back(MakeItem(IdOf(guid)));
	}
	return command;
}

// The plan of Command as whoever shows it gets it from the runner.
AssetCommandPlan_D ShowPlan (ReferenceWorld_T& World, const SAssetCommand& Command)
{
	const uint64 ticket = World.Commands->RequestPlan(Command);
	(void)World.Commands->WaitFor(ticket);
	const AssetCommandPlan_D* const plan = World.Commands->GetPlan(ticket);
	EXPECT_NE(plan, nullptr);
	return plan != nullptr ? *plan : AssetCommandPlan_D {};
}

// Somebody saves the file with one line more, which means nothing to a command.
void SaveMore (const ReferenceWorld_T& World, FStringView Relative)
{
	EXPECT_TRUE(platform::WriteFileText(
		World.Abs(Relative),
		World.Read(Relative) + (Relative.EndsWith(".meta") ? "Labels:\n  - Збережено\n" : "$note: Збережено\n")));
}

// Files with each GUID that a meta of them has written as that meta's path: a new file's is another one in each run.
Files_T NameIdentities (const Files_T& Files)
{
	Files_T named = Files;
	for (const auto& [path, text] : Files)
	{
		const SStringSplit split = text.View().SplitFirst("Guid: ");
		if (path.EndsWith(".meta") && split.bFound)
		{
			for (auto& [other, bytes] : named)
			{
				bytes = bytes.Replace(split.Right.Left(32u), FString::Format("<{}>", path));
			}
		}
	}
	return named;
}
}


// The texts are those of the status line and of the Edit menu.
TEST(ReferenceCommandsTest, EachIsUndoneAndDoneAgainByteForByteAndLeavesNothingToRepair)
{
	for (const Case_D& test : MakeCases())
	{
		SCOPED_TRACE(test.Name);
		ReferenceWorld_T world(FString::Format("Туди й назад {}", test.Name));
		test.Write(world);
		world.Open();
		const Files_T before = world.Capture();
		const AssetCommandOutcome_D outcome = world.Run(test.Command);
		EXPECT_EQ(outcome.Text, test.Done);
		EXPECT_EQ(world.Commands->DescribeUndo(), test.Text);
		EXPECT_NE(world.ChangesSince(before), "");
		world.ExpectQuiet();
		world.Undo();
		EXPECT_EQ(world.ChangesSince(before), "");
		world.ExpectQuiet();
		EXPECT_EQ(world.Commands->DescribeUndo(), "");
		EXPECT_EQ(world.Commands->DescribeRedo(), test.Text);
	}
}

// Each file that a command writes or trashes, saved once more after the plan: all ends as if it had been saved before it.
TEST(ReferenceCommandsTest, AFileSavedBetweenThePlanAndTheRunIsTakenAsItIsThen)
{
	const auto save = [] (const ReferenceWorld_T& World, const FString& Relative)
	{
		const FString more = Relative.EndsWith(".meta") ? "Labels:\n  - Збережено\n"
			: Relative.EndsWith(".frt") ? "$note: Збережено\n"
			: "\n";
		EXPECT_TRUE(platform::WriteFileText(World.Abs(Relative), World.Read(Relative) + more));
	};
	uint32 saves = 0u;
	for (const Case_D& test : MakeCases())
	{
		std::vector<FString> files;
		{
			ReferenceWorld_T world(FString::Format("План {}", test.Name));
			test.Write(world);
			world.Open();
			for (const SAssetOpStep& step : world.Plan(test.Command).Op.Steps)
			{
				const FString relative(step.Path.View().RightChop(FStringView("/Project/").Len()));
				if (world.Exists(relative))
				{
					files.push_back(relative);
				}
			}
		}
		for (const FString& file : files)
		{
			SCOPED_TRACE(FString::Format("{}: {}", test.Name, file).CStr());
			ReferenceWorld_T early(FString::Format("Перед {} {}", test.Name, saves));
			test.Write(early);
			save(early, file);
			early.Open();
			const Files_T before = early.Capture();
			(void)early.Run(test.Command);

			ReferenceWorld_T late(FString::Format("Після {} {}", test.Name, saves));
			test.Write(late);
			late.Open();
			bool bSaved = false;
			WriterOf(late).SetBeforeRunForTest([&] (const SAssetOp&)
			{
				save(late, file);
				bSaved = true;
			});
			(void)late.Run(test.Command);
			EXPECT_TRUE(bSaved);
			EXPECT_EQ(DescribeChanges(NameIdentities(early.Capture()), NameIdentities(late.Capture())), "");
			late.Undo();
			EXPECT_EQ(late.ChangesSince(before), "") << "what was saved comes back";
			++saves;
		}
	}
	EXPECT_GE(saves, 10u);
}

TEST(ReferenceCommandsTest, AStopAtAnyStepEndsWholeAndIsUndoneWhole)
{
	for (const Case_D& test : MakeCases())
	{
		Files_T whole;
		size_t steps = 0u;
		{
			ReferenceWorld_T world(FString::Format("Ціле {}", test.Name));
			test.Write(world);
			world.Open();
			steps = world.Plan(test.Command).Op.Steps.size();
			(void)world.Run(test.Command);
			whole = NameIdentities(world.Capture());
		}
		ASSERT_GT(steps, 0u);
		for (uint32 stop = 0u; stop <= steps; ++stop)
		{
			for (const bool bRestart : { false, true })
			{
				SCOPED_TRACE(
					FString::Format("{} stopped after step {}{}", test.Name, stop, bRestart ? ", and a new start" : "")
						.CStr());
				ReferenceWorld_T world(FString::Format("Стоп {} {}", test.Name, stop));
				test.Write(world);
				world.Open();
				const Files_T before = world.Capture();
				WriterOf(world).SetStopAfterStepForTest(stop);
				(void)world.Run(test.Command, AssetCommandState_E::NotApplied);
				ASSERT_EQ(world.Repairs().GetUnfinishedOps().size(), 1u);
				if (bRestart)
				{
					world.Close();
					world.Open();
					EXPECT_EQ(DescribeChanges(whole, NameIdentities(world.Capture())), "");
					continue;
				}
				WriterOf(world).SetStopAfterStepForTest(~0u);
				(void)world.Run(MakeRetry());
				EXPECT_EQ(DescribeChanges(whole, NameIdentities(world.Capture())), "");
				world.Undo();
				EXPECT_EQ(world.ChangesSince(before), "") << "the command is undone, not the retry";
			}
		}
	}
}

// Of two files that a command writes, somebody saves the second one while the first is written.
TEST(ReferenceCommandsTest, ACommandThatDidAPartSaysWhyAndCanBeGivenAgainOnceItIsTakenBack)
{
	struct Part_D
	{
		const char* Verb;
		const char* Done;   // the first file and how many more
		const char* Kept;   // how many assets more were left as they are
		std::function<void(const ReferenceWorld_T&)> Write;
		SAssetCommand Command;
	};
	std::vector<Part_D> parts;
	parts.push_back({
		"consolidate", "'Нова.png.meta' and 2 more files", " (and 1 more)",
		[] (const ReferenceWorld_T& World)
		{
			WritePictures(World);
			World.WritePng("Арт/Шоста.png", kGuidF, 60u);
			World.WritePng("Арт/Сьома.png", kOlderGuid, 70u);
		},
		MakeCommand(
			AssetCommandKind_E::Consolidate,
			{ MakeItem(IdOf(kGuidB), IdOf(kGuidA)), MakeItem(IdOf(kGuidF), IdOf(kOlderGuid)) })
	});
	parts.push_back({
		"prune-aliases", "'Нова.png.meta'", "",
		[] (const ReferenceWorld_T& World)
		{
			World.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
			World.WritePng("Арт/Стара.png", kGuidB, 10u, FString::Format("Aliases:\n  - {}\n", kOlderGuid));
		},
		MakeCommand(
			AssetCommandKind_E::PruneAliases,
			{ MakeItem(IdOf(kGuidA), {}, kOldGuid), MakeItem(IdOf(kGuidB), {}, kOlderGuid) })
	});
	parts.push_back({
		"confirm-rename", "'Ціни.csv.meta'", "",
		[] (const ReferenceWorld_T& World)
		{
			World.WriteCsv(
				"Дані/Ціни.csv", kGuidA, "Name,Damage\nArbalest,3\n",
				"SubAssets:\n  Renamed:\n    \"row:Crossbow\": \"row:Bow\"\n");
			World.WriteGun("Зброя/Меч.frt", kGuidD, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Crossbow")));
		},
		MakeConfirm(kGuidA, "row:Crossbow", "row:Arbalest")
	});
	for (const Part_D& part : parts)
	{
		SCOPED_TRACE(part.Verb);
		ReferenceWorld_T world(FString::Format("Частина {}", part.Verb));
		part.Write(world);
		world.Open();
		FString later;
		for (const SAssetOpStep& step : world.Plan(part.Command).Op.Steps)
		{
			later = step.Kind == EAssetOpStep::WriteFile ? step.Path : later;
		}
		ASSERT_FALSE(later.IsEmpty());
		const FString relative(later.View().RightChop(FStringView("/Project/").Len()));
		const Files_T before = world.Capture();
		world.Vcs.SetDuringNextCheckOut([&] { SaveMore(world, relative); });
		const AssetCommandOutcome_D outcome = world.Run(part.Command, AssetCommandState_E::NotApplied);
		ASSERT_FALSE(outcome.Problems.empty());
		EXPECT_EQ(
			outcome.Problems.front().Message,
			FString::Format(
				"'{}' was not run as planned: '{}' was left as it is: it changed, or is gone, since it was planned{}; the "
				"rest of the operation is done",
				part.Verb, later, part.Kept));
		EXPECT_TRUE(outcome.Text.EndsWith(FString::Format(
			". A part of it is done ({}): undo takes it back, and then the command can be given again", part.Done)))
			<< outcome.Text.CStr();
		EXPECT_NE(world.ChangesSince(before), FString::Format("changed {}", relative)) << "a part of it is done";

		(void)world.End(world.Commands->Undo());
		EXPECT_EQ(world.ChangesSince(before), FString::Format("changed {}", relative));
		(void)world.Run(part.Command);
		world.ExpectQuiet();
	}
}

// A verb of the command line has no undo that it could speak of.
TEST(ReferenceCommandsTest, AVerbThatDidAPartSaysOnlyWhatIsDone)
{
	ReferenceWorld_T world("Частина дієслова");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.WritePng("Арт/Стара.png", kGuidB, 10u, FString::Format("Aliases:\n  - {}\n", kOlderGuid));
	world.Open();
	world.Commands.reset();
	world.Documents->ShutDown();
	world.Documents.reset();
	world.StartCommands();
	world.Vcs.SetDuringNextCheckOut([&] { SaveMore(world, "Арт/Стара.png.meta"); });
	const AssetCommandOutcome_D outcome = world.Run(
		MakeCommand(
			AssetCommandKind_E::PruneAliases,
			{ MakeItem(IdOf(kGuidA), {}, kOldGuid), MakeItem(IdOf(kGuidB), {}, kOlderGuid) }),
		AssetCommandState_E::NotApplied);
	EXPECT_TRUE(outcome.Text.EndsWith(". A part of it is done ('Нова.png.meta')")) << outcome.Text.CStr();
}

// A host that closes drops what waits. A command that goes on with its rest, after somebody saved one of its files, is none of
// that, nor an undo between two of its operations: half of either would stay for good, and no history would take it back.
// (Fails when all that the queue holds is dropped, whatever is done already.)
TEST(ReferenceCommandsTest, WhatIsHalfDoneIsNotDroppedWhenTheHostCloses)
{
	ReferenceWorld_T world("Закриття");
	world.WritePng("Арт/Стара.png", kGuidB, 10u);
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Icon: {}\n", RefTo(kGuidB)));
	world.WriteGun("Зброя/Меч.frt", kGuidE, FString::Format("Icon: {}\n", RefTo(kGuidB)));
	world.Open();
	const SAssetCommand replace = MakeReplace(IdOf(kGuidB), IdOf(kGuidA));
	FString later;
	for (const SAssetOpStep& step : world.Plan(replace).Op.Steps)
	{
		later = step.Kind == EAssetOpStep::WriteFile
			? FString(step.Path.View().RightChop(FStringView("/Project/").Len()))
			: later;
	}
	const Files_T before = world.Capture();
	std::atomic<bool> bBegun = false;
	// The host goes on with its frames, and drops what waits once the first operation writes.
	const auto close = [&world, &bBegun]
	{
		const uint64 deadline = platform::MakeDeadline(60.0);
		while (!bBegun || world.Commands->IsWriting())
		{
			ASSERT_LT(platform::ReadTimestamp(), deadline);
			(void)world.Pool.PumpCompletions();
			world.Registry->Pump();
			world.Commands->Pump();
			if (bBegun)
			{
				world.Commands->DropWaiting();
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	};
	world.Vcs.SetDuringNextCheckOut([&]
	{
		SaveMore(world, later);
		bBegun = true;
	});
	const uint64 replaced = world.Commands->Submit(replace);
	const uint64 waits = world.Commands->Submit(MakeConsolidate(kGuidB, kGuidA));
	close();
	EXPECT_EQ(world.Commands->GetOutcome(replaced).State, AssetCommandState_E::Applied);
	for (const char* gun : { "Зброя/Лук.frt", "Зброя/Меч.frt" })
	{
		EXPECT_TRUE(world.Read(gun).Contains(kGuidA)) << world.Read(gun).CStr();
	}
	EXPECT_EQ(world.Commands->GetOutcome(waits).State, AssetCommandState_E::Refused);
	EXPECT_TRUE(world.Commands->GetOutcome(waits).Text.EndsWith(": the project is closing"))
		<< world.Commands->GetOutcome(waits).Text.CStr();

	bBegun = false;
	world.Vcs.SetDuringNextCheckOut([&bBegun] { bBegun = true; });
	const uint64 undone = world.Commands->Undo();
	close();
	EXPECT_EQ(world.Commands->GetOutcome(undone).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.ChangesSince(before), FString::Format("changed {}", later));
}

// ---------------- What is open and not saved ----------------

// The plan reads files, and an edit that is not saved may say the old id. So it is saved first, and then the id is needed.
TEST(ReferenceCommandsTest, AnAliasStaysWhileAnUnsavedDocumentMaySayIt)
{
	ReferenceWorld_T world("Не збережено");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.WriteGun("Зброя/Лук.frt", kGuidD, {});
	world.Open();
	const Files_T before = world.Capture();
	world.Edit("Зброя/Лук.frt", "Icon", RefTo(kOldGuid));
	const AssetCommandOutcome_D refused = world.Run(MakePrune(kGuidA), AssetCommandState_E::Refused);
	EXPECT_EQ(DescribeProblems(refused.Problems), "it has unsaved changes: save them first, or revert them");
	EXPECT_EQ(world.ChangesSince(before), "");

	SAssetCommand command = MakePrune(kGuidA);
	command.Options.bSaveDirty = true;
	const AssetCommandOutcome_D saved = world.Run(command);
	EXPECT_EQ(world.ChangesSince(before), "changed Зброя/Лук.frt") << "the alias is still there";
	EXPECT_TRUE(saved.Text.StartsWith("Removed nothing. Note: ")) << saved.Text.CStr();
	EXPECT_EQ(
		DescribeProblems(saved.Problems),
		"0a000000000040008000000000000007 stays in '/Project/Арт/Нова.png.meta': '/Project/Зброя/Лук.frt' still has it.");
	world.WriteGun("Зброя/Лук.frt", kGuidD, {});
	world.Scan();
	(void)world.Run(MakePrune(kGuidA));
	EXPECT_TRUE(world.ReadMeta("Арт/Нова.png").Aliases.empty()) << "nobody says it any more";
}

// The other asset has to have each part that is referred to, and the edit is in no file yet. A part can be named in many ways,
// so every unsaved document is asked, whatever it says.
TEST(ReferenceCommandsTest, AnAssetWithPartsStaysWhileAnUnsavedDocumentMaySayOne)
{
	ReferenceWorld_T world("Не збережено частину");
	world.WriteModel("Арт/Один.gltf", kGuidB, { "Дуб", "Кришка" });
	world.WriteModel("Арт/Новий.gltf", kGuidA, { "Дуб" });
	world.WriteGun("Зброя/Лук.frt", kGuidD, {});
	world.WriteGun("Зброя/Спис.frt", kGuidE, {});
	world.Open();
	const Files_T before = world.Capture();
	SAssetCommand command = MakeConsolidate(kGuidB, kGuidA);
	world.Edit("Зброя/Спис.frt", "Next", RefTo(kGuidD));
	EXPECT_EQ(Join(ShowPlan(world, command).DirtyDocuments), "/Project/Зброя/Спис.frt");
	(void)world.End(world.Commands->Undo());
	world.Edit("Зброя/Лук.frt", "Look", RefTo(kGuidB, {}, ", sub: \"material:Кришка\""));
	EXPECT_EQ(Join(ShowPlan(world, command).DirtyDocuments), "/Project/Зброя/Лук.frt") << "a dialog offers to save it";
	const AssetCommandOutcome_D refused = world.Run(command, AssetCommandState_E::Refused);
	EXPECT_EQ(DescribeProblems(refused.Problems), "it has unsaved changes: save them first, or revert them");
	EXPECT_EQ(world.ChangesSince(before), "");

	command.Options.bSaveDirty = true;
	const AssetCommandOutcome_D saved = world.Run(command, AssetCommandState_E::Refused);
	EXPECT_EQ(
		DescribeProblems(saved.Problems),
		"'/Project/Арт/Новий.gltf' has nothing for 'material:Кришка' ('/Project/Зброя/Лук.frt' refers to it)");
	EXPECT_EQ(world.ChangesSince(before), "changed Зброя/Лук.frt");
}

// A picture has no parts: only who refers to it is asked, by its GUID, by one that it took over, or by its path.
TEST(ReferenceCommandsTest, AnAssetWithoutPartsAsksOnlyTheUnsavedDocumentsThatReferToIt)
{
	for (const auto& [value, bAsks] : {
		std::pair(RefTo(kGuidB), true), std::pair(RefTo(kOldGuid), true), std::pair(RefTo(kGuidA), false),
		std::pair(FString("/Project/Арт/Стара.png"), true), std::pair(FString("/Project/Арт/Давня.png"), true),
		std::pair(FString("/Project/Арт/Нова.png"), false)
	})
	{
		SCOPED_TRACE(value.CStr());
		ReferenceWorld_T world("Не збережено картинку");
		world.WritePng(
			"Арт/Стара.png", kGuidB, 10u,
			FString::Format("Aliases:\n  - {}\nFormerPaths:\n  - /Project/Арт/Давня.png\n", kOldGuid));
		world.WritePng("Арт/Нова.png", kGuidA, 90u);
		world.WriteGun("Зброя/Лук.frt", kGuidD, {});
		world.Open();
		world.Edit("Зброя/Лук.frt", "Icon", value);
		const SAssetCommand command = MakeConsolidate(kGuidB, kGuidA);
		EXPECT_EQ(Join(ShowPlan(world, command).DirtyDocuments), bAsks ? "/Project/Зброя/Лук.frt" : "");
		const AssetCommandOutcome_D outcome =
			world.Run(command, bAsks ? AssetCommandState_E::Refused : AssetCommandState_E::Applied);
		EXPECT_EQ(
			DescribeProblems(outcome.Problems), bAsks ? "it has unsaved changes: save them first, or revert them" : "");
	}
}

TEST(ReferenceCommandsTest, AnUnsavedReferrerIsSavedAndThenRewritten)
{
	ReferenceWorld_T world("Правка");
	WritePictures(world);
	world.Open();
	world.Edit("Зброя/Лук.frt", "Next", RefTo(kGuidE));
	const Files_T before = world.Capture();
	SAssetCommand command = MakeReplace(IdOf(kGuidB), IdOf(kGuidA), true);
	const AssetCommandOutcome_D refused = world.Run(command, AssetCommandState_E::Refused);
	EXPECT_EQ(DescribeProblems(refused.Problems), "it has unsaved changes: save them first, or revert them");
	EXPECT_EQ(world.ChangesSince(before), "");

	command.Options.bSaveDirty = true;
	(void)world.Run(command);
	EXPECT_EQ(
		world.Read("Зброя/Лук.frt"),
		FString::Format(
			"$type: RefPlan.Gun\nIcon: {}\nNext: {}\n", RefTo(kGuidA, "/Project/Арт/Нова.png"), RefTo(kGuidE)));
	const CDataDocument* const document = world.Documents->Find(IdOf(kGuidC));
	ASSERT_NE(document, nullptr);
	EXPECT_FALSE(document->IsDirty());
	world.Undo();
	EXPECT_TRUE(world.Read("Зброя/Лук.frt").Contains(RefTo(kGuidB, "/Project/Арт/Стара.png")));
	EXPECT_TRUE(world.Read("Зброя/Лук.frt").Contains(RefTo(kGuidE))) << "the edit was saved, and is not what is undone";
}

// The save before a command stops halfway, so that the command is not done. Once that save is finished or given up nothing
// stands between "Undo" and the step before.
TEST(ReferenceCommandsTest, ASaveThatStoppedHalfwayBlocksTheUndoOnlyUntilItsEnd)
{
	for (const bool bRetry : { true, false })
	{
		SCOPED_TRACE(bRetry ? "retried" : "abandoned");
		ReferenceWorld_T world(FString::Format("Збереження {}", bRetry ? 1u : 2u));
		WritePictures(world);
		world.Open();
		world.Edit("Зброя/Лук.frt", "Next", RefTo(kGuidE));
		const FString edit = world.Commands->DescribeUndo();
		SAssetCommand command = MakeMove({ kGuidC }, "Інше");
		command.Options.bSaveDirty = true;
		WriterOf(world).SetStopAfterStepForTest(1u);
		(void)world.Run(command, AssetCommandState_E::NotApplied);
		ASSERT_EQ(world.Repairs().GetUnfinishedOps().size(), 1u);
		(void)world.Run(
			bRetry ? MakeRetry() : MakeCommand(AssetCommandKind_E::AbandonOperation, { MakeItem({}, {}, "/Project") }));
		ASSERT_TRUE(world.Repairs().GetUnfinishedOps().empty());
		EXPECT_EQ(world.Commands->DescribeUndo(), edit);
		(void)world.End(world.Commands->Undo());
		EXPECT_EQ(world.Commands->DescribeRedo(), edit);
		EXPECT_TRUE(world.Exists("Зброя/Лук.frt"));
	}
}

// The first of two saves stops halfway, the second one's operation finishes it, and the first is told of twice.
TEST(ReferenceCommandsTest, ACommandThatWasGivenUpForASaveIsNotDoneAfterwards)
{
	ReferenceWorld_T world("Двоє збережень");
	WritePictures(world);
	world.Open();
	world.Edit("Зброя/Лук.frt", "Next", RefTo(kGuidE));
	world.Edit("Зброя/Спис.frt", "Next", RefTo(kGuidE));
	WriterOf(world).SetStopAfterStepForTest(1u);   // once
	SAssetCommand command = MakeMove({ kGuidC, kGuidD }, "Інше");
	command.Options.bSaveDirty = true;
	(void)world.Run(command, AssetCommandState_E::NotApplied);
	EXPECT_TRUE(world.Repairs().GetUnfinishedOps().empty());
	EXPECT_TRUE(world.Exists("Зброя/Лук.frt") && world.Exists("Зброя/Спис.frt")) << "nothing was moved";
	EXPECT_FALSE(world.Exists("Інше/c.frt") || world.Exists("Інше/d.frt"));
	EXPECT_TRUE(world.Read("Зброя/Лук.frt").Contains(RefTo(kGuidE)));
	EXPECT_TRUE(world.Read("Зброя/Спис.frt").Contains(RefTo(kGuidE)));
}


// ---------------- What the code says ----------------

// Another program holds a source file. What it names nobody knows, so that nothing goes that it may name.
TEST(ReferenceCommandsTest, WhileASourceFileCannotBeReadNothingIsTakenAway)
{
	ReferenceWorld_T world("Зайнятий код");
	WritePictures(world);
	world.WriteCode("Гра.cpp", "1");
	world.Open();
	const Files_T before = world.Capture();
	int held = -1;
	const std::filesystem::path source = world.Tree.Tree.ProjectDir() / "Source" / FStringView("Гра.cpp").ToPath();
	ASSERT_TRUE(test::WaitUntil([&]
	{
		return _wsopen_s(&held, source.c_str(), _O_RDONLY | _O_BINARY, _SH_DENYRW, _S_IREAD) == 0;
	})) << "somebody else has it open";
	world.StartCommands();
	EXPECT_EQ(world.Code->GetUnread().size(), 1u);
	for (const SAssetCommand& command : { MakeConsolidate(kGuidB, kGuidA), MakePrune(kGuidB) })
	{
		const FString why = "the source code has not been read yet: it may still name what would go";
		const uint64 ticket = world.Commands->RequestPlan(command);
		(void)world.Commands->WaitFor(ticket);
		EXPECT_EQ(DescribeRefusals(*world.Commands->GetPlan(ticket)), why);
		EXPECT_EQ(DescribeProblems(world.Run(command, AssetCommandState_E::Refused).Problems), why);
	}
	EXPECT_EQ(world.ChangesSince(before), "");
	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA), true));   // takes nothing away
	world.Undo();
	_close(held);
	ASSERT_TRUE(test::WaitUntil([&]
	{
		world.Code->Pump();
		return world.Code->GetUnread().empty();
	}));
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
}


// A source file was saved a moment ago. What it says now is read before an id goes, also one of a command that waits already.
TEST(ReferenceCommandsTest, WhatWasSavedInTheCodeIsReadBeforeAnIdGoes)
{
	const auto save = [] (ReferenceWorld_T& World)
	{
		World.WriteCode("Гра.cpp", FString::Format("FRT_ASSET(\"{}\", \"/Project/Арт/Нова.png\")", kOldGuid));
		SFileChange change;
		change.Kind = EFileChange::Modified;
		change.Path = World.Tree.Tree.ProjectDir() / "Source" / FStringView("Гра.cpp").ToPath();
		World.Code->OnSourcesChanged(std::span(&change, 1u));
	};
	const auto open = [] (ReferenceWorld_T& World)
	{
		World.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
		World.WriteGun("Зброя/Лук.frt", kGuidD, FString::Format("Icon: {}\n", RefTo(kGuidA, "/Project/Арт/Давня.png")));
		World.WriteCode("Гра.cpp", "1");
		World.Open();
	};
	{
		ReferenceWorld_T world("Щойно код");
		open(world);
		save(world);
		const AssetCommandOutcome_D outcome = world.Run(MakePrune(kGuidA, kOldGuid), AssetCommandState_E::Refused);
		EXPECT_EQ(
			world.Shorten(DescribeProblems(outcome.Problems)),
			FString::Format("{} is still needed: 'Source/Гра.cpp:3' has it", kOldGuid));
	}
	{
		ReferenceWorld_T world("Щойно код 2");
		open(world);
		save(world);
		const uint64 plan = world.Commands->RequestPlan(MakePrune(kGuidA));
		(void)world.Commands->WaitFor(plan);
		ASSERT_NE(world.Commands->GetPlan(plan), nullptr);
		EXPECT_TRUE(Join(world.Commands->GetPlan(plan)->Notes).Contains("still has it"))
			<< DescribePlan(*world.Commands->GetPlan(plan)).CStr();
	}
	{
		ReferenceWorld_T world("Щойно код 3");
		open(world);
		const uint64 first = world.Commands->Submit(MakeRefresh());
		const uint64 second = world.Commands->Submit(MakePrune(kGuidA, kOldGuid));
		save(world);
		(void)world.End(first);
		(void)world.End(second, AssetCommandState_E::Refused);
		EXPECT_EQ(world.ReadMeta("Арт/Нова.png").Aliases.size(), 1u);
	}
}

// What was taken back was right when it was done. By now somebody says the id again, and to do it once more would lose that.
TEST(ReferenceCommandsTest, WhatTakesAnIdAwayIsAskedAgainWhenItIsDoneAgain)
{
	ReferenceWorld_T world("Ще раз");
	world.WritePng("Арт/Нова.png", kGuidA, 90u, FString::Format("Aliases:\n  - {}\n  - {}\n", kOldGuid, kOlderGuid));
	world.WriteGun("Зброя/Лук.frt", kGuidD, {});
	world.Open();
	(void)world.Run(MakePrune(kGuidA));
	const Files_T pruned = world.Capture();
	(void)world.End(world.Commands->Undo());
	world.WriteGun("Зброя/Лук.frt", kGuidD, FString::Format("Icon: {}\n", RefTo(kOldGuid)));
	world.Scan();
	const Files_T before = world.Capture();
	const AssetCommandOutcome_D refused = world.End(world.Commands->Redo(), AssetCommandState_E::Refused);
	EXPECT_EQ(DescribeProblems(refused.Problems), "it would do something else by now: run the command again instead");
	EXPECT_EQ(world.ChangesSince(before), "");
	EXPECT_EQ(world.Commands->DescribeRedo(), "Remove the aliases") << "when nobody says it any more, it can be done";
	world.WriteGun("Зброя/Лук.frt", kGuidD, {});
	world.Scan();
	(void)world.End(world.Commands->Redo());
	EXPECT_EQ(world.ChangesSince(pruned), "");
}

// The same of somebody who has not saved it yet: only a file says what the check of the plan reads.
TEST(ReferenceCommandsTest, WhatTakesAnIdAwayIsNotDoneAgainWhileAnUnsavedDocumentMaySayIt)
{
	ReferenceWorld_T world("Ще раз не збережено");
	world.WritePng("Арт/Стара.png", kGuidB, 10u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteGun("Зброя/Лук.frt", kGuidD, {});
	for (const SAssetCommand& command : { MakePrune(kGuidB), MakeConsolidate(kGuidB, kGuidA) })
	{
		SCOPED_TRACE(FString::Format("command {}", static_cast<uint32>(command.Kind)).CStr());
		world.Close();
		world.Open();
		(void)world.Run(command);
		(void)world.End(world.Commands->Undo());
		// By way of the document, so that the history has nothing new and can still go on.
		SDiagnostic problem;
		CDataDocument* const document = world.Documents->Open(IdOf(kGuidD), P("Зброя/Лук.frt"), &problem);
		ASSERT_NE(document, nullptr) << problem.Message.CStr();
		SAssetCommand edit;
		edit.Target = IdOf(kGuidD);
		edit.Edit.FieldPath = "Icon";
		FString error;
		ASSERT_TRUE(reflect::ParseYaml(RefTo(kOldGuid), edit.Edit.Value));
		ASSERT_TRUE(document->Execute(edit, &error)) << error.CStr();
		ASSERT_TRUE(document->IsDirty());
		const Files_T before = world.Capture();
		const AssetCommandOutcome_D refused = world.End(world.Commands->Redo(), AssetCommandState_E::Refused);
		EXPECT_EQ(DescribeProblems(refused.Problems), "it has unsaved changes: save them first, or revert them");
		EXPECT_EQ(world.ChangesSince(before), "");
	}
}

// The same of a whole asset: somebody refers by now to a row of it that the other one does not have.
TEST(ReferenceCommandsTest, AnAssetGoesAgainOnlyWhenTheOtherStillHasAllThatIsAskedOfIt)
{
	ReferenceWorld_T world("Ще раз2");
	world.WriteTable("Дані/Набої.frt", kGuidA, "  Pistol: {}\n  Rifle: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidB, "  Pistol: {}\n");
	world.WriteGun("Зброя/Лук.frt", kGuidD, {});
	world.Open();
	(void)world.Run(MakeConsolidate(kGuidA, kGuidB));
	(void)world.End(world.Commands->Undo());
	world.WriteGun("Зброя/Лук.frt", kGuidD, FString::Format("Ammo: {}\n", RefTo(kGuidA, {}, ", row: Rifle")));
	world.Scan();
	const Files_T before = world.Capture();
	const AssetCommandOutcome_D refused = world.End(world.Commands->Redo(), AssetCommandState_E::Refused);
	EXPECT_EQ(
		DescribeProblems(refused.Problems),
		"'/Project/Дані/Інші.frt' has nothing for 'Rifle' ('/Project/Зброя/Лук.frt' refers to it)");
	EXPECT_EQ(world.ChangesSince(before), "");
}


// ---------------- What is said ----------------

TEST(ReferenceCommandsTest, TheOutcomeNamesWhatWasLeftOnceAndNothingWhereNothingWasDone)
{
	ReferenceWorld_T world("Слова");
	world.WriteModel("Арт/Один.gltf", kGuidB, { "Дуб" });
	world.WriteModel("Арт/Новий.gltf", kGuidA, { "Дуб" });
	world.WriteGun("Зброя/Лук.frt", kGuidD, {});
	world.Open();
	const AssetCommandOutcome_D nothing = world.Run(MakeRefresh());
	EXPECT_EQ(nothing.Text, "Refreshed nothing.");
	EXPECT_TRUE(nothing.Problems.empty());
	EXPECT_EQ(world.Commands->Undo(), 0u) << "what did nothing is nothing to undo";

	const AssetCommandOutcome_D done = world.Run(MakeConsolidate(kGuidB, kGuidA));
	EXPECT_EQ(done.Text, "Replaced and deleted Один.gltf. Note: '/Project/Арт/Од.bin' stays where it is.");
	EXPECT_EQ(DescribeProblems(done.Problems), "'/Project/Арт/Од.bin' stays where it is");
}

// The button of the dialog is "Replace and delete": whatever is said of the command afterwards says so too.
TEST(ReferenceCommandsTest, AnAssetThatIsReplacedAndDeletedIsNamedByTheButtonThatDidIt)
{
	ReferenceWorld_T world("Слова кнопки");
	WritePictures(world);
	world.WritePng("Арт/Шоста.png", kGuidF, 60u);
	world.Open();
	EXPECT_EQ(
		world.Run(MakeConsolidate(kGuidB, kGuidB), AssetCommandState_E::Refused).Text,
		"Not replaced: '/Project/Арт/Стара.png' cannot take its own place");

	const uint64 ticket = world.Commands->Submit(MakeCommand(
		AssetCommandKind_E::Consolidate,
		{ MakeItem(IdOf(kGuidB), IdOf(kGuidA)), MakeItem(IdOf(kGuidF), IdOf(kGuidA)) }));
	EXPECT_EQ(world.Commands->GetStatus().Text, "Replacing and deleting 2 assets");
	EXPECT_EQ(world.End(ticket).Text, "Replaced and deleted 2 assets.");
	EXPECT_EQ(world.Commands->DescribeUndo(), "Replace and delete 2 assets");
	const uint64 undo = world.Commands->Undo();
	EXPECT_EQ(world.Commands->GetStatus().Text, "Undoing: Replace and delete 2 assets");
	EXPECT_EQ(world.End(undo).Text, "Undid: Replace and delete 2 assets.");
	EXPECT_EQ(world.End(world.Commands->Redo()).Text, "Redid: Replace and delete 2 assets.");
}

// The registry knows the material as one of the model, and the meta has the model use a file for it already.
TEST(ReferenceCommandsTest, ACommandThatHadNothingToDoSaysSo)
{
	ReferenceWorld_T world("Нічого");
	WriteExtracted(world);
	world.WritePng("Арт/Нова.png", kGuidF, 90u, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	world.WriteGun("Зброя/Лук.frt", kOlderGuid, FString::Format("Icon: {}\n", RefTo(kOldGuid)));
	world.Open();
	const Files_T before = world.Capture();
	const SAssetCommand extract =
		MakeCommand(AssetCommandKind_E::ExtractMaterials, { MakeItem(IdOf(kGuidD, "material:Дерево")) });
	EXPECT_EQ(world.Run(extract).Text, "Extracted nothing.");
	EXPECT_TRUE(world.Run(MakePrune(kGuidF)).Text.StartsWith("Removed nothing. Note: "));
	EXPECT_EQ(world.ChangesSince(before), "");
	EXPECT_EQ(world.Commands->Undo(), 0u);
}

// Those that can be done wait for a word too, and stand before it.
TEST(ReferenceCommandsTest, ARefusalNamesTheLineThatCannotBeDone)
{
	ReferenceWorld_T world("Відмова");
	WritePictures(world);
	world.Open();
	const Files_T before = world.Capture();
	const SAssetCommand command = MakeReplace(IdOf(kGuidB), IdOf(kGuidA));
	EXPECT_EQ(
		DescribeProblems(world.Run(command, AssetCommandState_E::Refused).Problems),
		"'/Project/Зброя/Меч.frt': it names it by its path, not by a reference: pick it there");
	EXPECT_EQ(world.ChangesSince(before), "");
}


// ---------------- The id ledger ----------------

// The runner's other commands change what an asset is found by as well: a primary asset's file name is one.
TEST(IdLedgerCommandsTest, TheOldNameOfARenamedPrimaryAssetIsInTheLedger)
{
	ReferenceWorld_T world("Нова назва");
	world.WriteGun("Зброя/Лук.frt", kGuidA, {});
	world.WriteGun("Зброя/Меч.frt", kGuidB, "Next: \"PlanGun:Лук\"\n");
	world.Open(true);
	world.Settle(60000u);
	const Files_T before = world.Capture();
	(void)world.Run(
		MakeCommand(AssetCommandKind_E::Move, { MakeItem(IdOf(kGuidA), {}, {}, "/Project/Зброя/Дуга.frt") }));
	world.Settle(60000u);
	EXPECT_TRUE(HasLine(world, {}, IdOf(kGuidA), "PlanGun:Лук"));
	EXPECT_EQ(world.CountProblems(Meta010), 0u);
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Next: /Project/Зброя/Дуга.frt (old)");
	world.Undo();
	world.Settle(60000u);
	EXPECT_EQ(world.ChangesSince(before), "");
	EXPECT_TRUE(HasLine(world, {}, IdOf(kGuidA), "PlanGun:Лук")) << "an undo takes nothing out of the ledger";
	EXPECT_EQ(world.CountProblems(Meta010), 0u);
}

// "Лук.frt Icon -> Нова.png" of each use that finds something after the deletion.
[[nodiscard]] FString DescribeLeads (const AssetCommandPlan_D& Plan)
{
	std::vector<FString> lines;
	for (const AssetUse_D& use : Plan.Uses)
	{
		if (!use.LeadsTo.IsEmpty())
		{
			lines.push_back(FString::Format(
				"{}{} -> {}", GetMountPathLeaf(use.UserPath),
				use.Kind == AssetUseKind_E::Code ? FString() : FString::Format(" {}", use.Where),
				GetMountPathLeaf(use.LeadsTo)));
		}
	}
	return Join(lines);
}

// An undo takes nothing out of the ledger, which goes on leading what was consolidated to the asset that took it over. While
// the asset is there again nobody follows that line, and once it is deleted everybody does who refers by its GUID or its name.
TEST(IdLedgerCommandsTest, ADeletionSaysWhereTheLedgerLeadsWhoeverRefersToTheAsset)
{
	for (const bool bLedger : { true, false })
	{
		SCOPED_TRACE(bLedger ? "with an id ledger" : "without one");
		ReferenceWorld_T world("Куди веде");
		WritePictures(world);
		world.WriteCode("Гра.cpp", FString::Format("FRT_ASSET(\"{}\", \"/Project/Арт/Стара.png\")", kGuidB));
		world.Open(bLedger);
		world.Settle(60000u);
		(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
		world.Settle(60000u);
		world.Undo();
		world.Settle(60000u);
		EXPECT_EQ(HasLine(world, IdOf(kGuidB), IdOf(kGuidA)), bLedger);
		const AssetCommandPlan_D plan = ShowPlan(world, MakeDelete({ kGuidB }));
		EXPECT_EQ(
			Join(plan.Notes),
			bLedger
				? "3 references lead to '/Project/Арт/Нова.png' from then on: the id ledger says that it took the "
					"place of what goes"
				: "");
		EXPECT_EQ(plan.Uses.size(), 5u) << DescribePlan(plan).CStr();
		EXPECT_EQ(
			DescribeLeads(plan),
			bLedger ? "Лук.frt Icon -> Нова.png | Спис.frt Icon -> Нова.png | Гра.cpp -> Нова.png" : "");
		EXPECT_EQ(Join(ShowPlan(world, MakeDelete({ kGuidA, kGuidB })).Notes), "") << "that one goes too";

		(void)world.Run(MakeDelete({ kGuidB }));
		world.Close();   // nothing watches the files here, so only the next run reads the ledger
		world.Open(bLedger);
		const FString icon = bLedger ? "Icon: /Project/Арт/Нова.png (old)" : "Icon: nothing";
		EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), icon);
		EXPECT_EQ(world.EdgesOf("Зброя/Спис.frt"), icon);
		EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Icon: nothing | More.0: nothing") << "a path is in no ledger";
	}
}

// The same of a primary asset, whose name the ledger has too, and of a part, which the other asset may not have.
TEST(IdLedgerCommandsTest, ADeletionSaysWhereANameAndAPartLead)
{
	ReferenceWorld_T world("Куди веде назва");
	world.WriteGun("Зброя/Лук.frt", kGuidB, {});
	world.WriteGun("Зброя/Арбалет.frt", kGuidA, {});
	world.WriteGun("Зброя/Меч.frt", kGuidC, "Next: \"PlanGun:Лук\"\n");
	world.WriteTable("Дані/Набої.frt", kGuidD, "  Pistol: {}\n  Rifle: {}\n");
	world.WriteTable("Дані/Інші.frt", kGuidE, "  Pistol: {}\n");
	world.Open(true);
	world.Settle(60000u);
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	(void)world.Run(MakeConsolidate(kGuidD, kGuidE));
	world.Settle(60000u);
	(void)world.End(world.Commands->Undo());
	(void)world.End(world.Commands->Undo());
	world.WriteGun(
		"Зброя/Спис.frt", kGuidF,
		FString::Format("Ammo: {}\nNext: {}\n", RefTo(kGuidD, {}, ", row: Pistol"), RefTo(kGuidB)));
	world.WriteGun("Зброя/Сокира.frt", kOldGuid, FString::Format("Ammo: {}\n", RefTo(kGuidD, {}, ", row: Rifle")));
	world.Scan();
	world.Settle(60000u);
	const AssetCommandPlan_D plan = ShowPlan(world, MakeDelete({ kGuidB, kGuidD }));
	EXPECT_EQ(
		Join(plan.Notes),
		"1 reference leads to '/Project/Дані/Інші.frt' from then on: the id ledger says that it took the place of what "
		"goes | 2 references lead to '/Project/Зброя/Арбалет.frt' from then on: the id ledger says that it took the place "
		"of what goes");
	EXPECT_EQ(plan.Uses.size(), 4u) << DescribePlan(plan).CStr();
	EXPECT_EQ(
		DescribeLeads(plan), "Меч.frt Next -> Арбалет.frt | Спис.frt Ammo -> Інші.frt | Спис.frt Next -> Арбалет.frt");
	// A name that two assets took over, as after a merge of two ledgers, finds neither.
	const FString ledger = platform::ReadFileText(world.GetLedger()).value_or(FString());
	ASSERT_TRUE(platform::WriteFileText(
		world.GetLedger(),
		FString::Format("{}  - {{ Retired: \"PlanGun:Лук\", Canonical: {}, Kind: FormerName }}\n", ledger, kGuidC)));
	EXPECT_EQ(
		DescribeLeads(ShowPlan(world, MakeDelete({ kGuidB, kGuidD }))),
		"Спис.frt Ammo -> Інші.frt | Спис.frt Next -> Арбалет.frt");
	ASSERT_TRUE(platform::WriteFileText(world.GetLedger(), ledger));
	(void)world.Run(MakeDelete({ kGuidB, kGuidD }));
	world.Close();
	world.Open(true);
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Next: /Project/Зброя/Арбалет.frt (old)");
	EXPECT_EQ(
		world.EdgesOf("Зброя/Спис.frt"),
		"Ammo: /Project/Дані/Інші.frt#Pistol (old) | Next: /Project/Зброя/Арбалет.frt (old)");
	EXPECT_FALSE(world.EdgesOf("Зброя/Сокира.frt").Contains("Інші.frt#")) << world.EdgesOf("Зброя/Сокира.frt").CStr();
}

// What a meta says its asset was called, or where it was, wins over the ledger, and holds without one: whoever says the name or
// the path of an asset that came to it later finds the earlier one again once that is deleted.
TEST(IdLedgerCommandsTest, ADeletionSaysWhichAssetHadTheNameOrThePathBefore)
{
	for (const bool bLedger : { true, false })
	{
		SCOPED_TRACE(bLedger ? "with an id ledger" : "without one");
		ReferenceWorld_T world("Чия назва");
		const auto formerly = [] (FStringView Path)
		{
			return FString::Format(
				"FormerPaths:\n  - {}\nFormerNames:\n  - {}\n", Path, GetMountPathLeaf(Path).SplitFirst('.').Left);
		};
		world.WriteGun("Зброя/Лук.frt", kGuidB, {});
		world.WriteGun("Зброя/Арбалет.frt", kGuidA, {});
		world.WriteGun("Зброя/Меч.frt", kGuidC, "Next: \"PlanGun:Лук\"\n");
		world.WriteGun(
			"Зброя/Спис.frt", kGuidF,
			"Ammo: \"DataTable:Набої#Pistol\"\nNext: /Project/Зброя/Лук.frt\nMore:\n  - \"/Project/Дані/Набої.frt#Pistol\"\n");
		world.WriteTable("Дані/Набої.frt", kOldGuid, "  Pistol: {}\n");
		world.Open(bLedger);
		world.Settle(60000u);
		(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
		world.Settle(60000u);
		(void)world.End(world.Commands->Undo());
		world.WriteGun("Зброя/Сокира.frt", kGuidD, {}, formerly("/Project/Зброя/Лук.frt"));
		world.WriteTable("Дані/Старі.frt", kOlderGuid, "  Pistol: {}\n", formerly("/Project/Дані/Набої.frt"));
		world.Scan();
		const AssetCommandPlan_D plan = ShowPlan(world, MakeDelete({ kGuidB, kOldGuid }));
		EXPECT_EQ(
			DescribeLeads(plan),
			"Меч.frt Next -> Сокира.frt | Спис.frt Ammo -> Старі.frt | Спис.frt More.0 -> Старі.frt | "
			"Спис.frt Next -> Сокира.frt");
		EXPECT_EQ(
			Join(plan.Notes),
			"2 references lead to '/Project/Дані/Старі.frt' from then on: it had that name, or was at that path, before | "
			"2 references lead to '/Project/Зброя/Сокира.frt' from then on: it had that name, or was at that path, before");
		EXPECT_EQ(
			DescribeLeads(ShowPlan(world, MakeDelete({ kGuidB, kGuidD }))),
			bLedger ? "Меч.frt Next -> Арбалет.frt" : "")
			<< "that one goes too";

		// A name that two of them had finds neither, whatever the ledger says; a path finds the first.
		world.WriteGun("Зброя/Кинджал.frt", kGuidE, {}, formerly("/Project/Зброя/Лук.frt"));
		world.Scan();
		EXPECT_EQ(DescribeLeads(ShowPlan(world, MakeDelete({ kGuidB }))), "Спис.frt Next -> Кинджал.frt");
		(void)world.Run(MakeDelete({ kGuidB, kOldGuid }));
		EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Next: nothing");
		EXPECT_EQ(
			world.EdgesOf("Зброя/Спис.frt"),
			"Ammo: /Project/Дані/Старі.frt#Pistol (old) | More.0: /Project/Дані/Старі.frt#Pistol (old) | "
			"Next: /Project/Зброя/Кинджал.frt (old)");
		(void)world.Run(MakeDelete({ kGuidE }));
		EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Next: /Project/Зброя/Сокира.frt (old)");
		world.Close();
		world.Open(bLedger);
		EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Next: /Project/Зброя/Сокира.frt (old)");
	}
}

// After an undo the ledger still has the name of the asset that had taken it over, and the meta says whose it is.
TEST(IdLedgerCommandsTest, AfterAnUndoAFormerNameLeadsHomeAgainAndSoItDoesInTheNextRun)
{
	ReferenceWorld_T world("Назва вдома");
	world.WriteGun("Зброя/Лук.frt", kGuidB, {}, "FormerNames:\n  - Дуга\n");
	world.WriteGun("Зброя/Арбалет.frt", kGuidA, {});
	world.Open(true);
	world.Settle(60000u);
	(void)world.Run(MakeConsolidate(kGuidB, kGuidA));
	world.Settle(60000u);
	const auto find = [&world] { return world.Where(world.View().FindPrimary("PlanGun", "Дуга")); };
	EXPECT_EQ(find(), "/Project/Зброя/Арбалет.frt");
	ASSERT_TRUE(HasLine(world, {}, IdOf(kGuidA), "PlanGun:Дуга"));
	world.Undo();
	world.Settle(60000u);
	EXPECT_EQ(find(), "/Project/Зброя/Лук.frt");
	EXPECT_EQ(world.CountProblems(Name003), 0u);
	world.Close();
	world.Open(true);
	world.Settle(60000u);
	EXPECT_EQ(find(), "/Project/Зброя/Лук.frt");
	EXPECT_EQ(world.CountProblems(Name003), 0u);
}


// ---------------- Where the files are ----------------

// In a process that writes the engine's files too, a command goes to the files that it writes: to an engine asset's own meta, and
// to the project's referrers of one.
TEST(ReferenceCommandsTest, ACommandIsRunWhereTheFilesAreThatItWrites)
{
	ReferenceWorld_T world("Рушій");
	const auto writeEngine = [&world] (FStringView Relative, FStringView Text, FStringView Guid, FStringView MetaRest)
	{
		world.Tree.WriteEngineContent(Relative, Text);
		world.Tree.WriteEngineContent(
			GetMetaPath(Relative), FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, MetaRest));
	};
	const auto readEngine = [&world] (FStringView Relative)
	{
		return platform::ReadFileText(world.Tree.Tree.EngineContent() / Relative.ToPath()).value_or(FString());
	};
	world.WritePng("Арт/Своя.png", kGuidA, 90u);
	writeEngine("Рушій.png", world.Read("Арт/Своя.png"), kGuidB, FString::Format("Aliases:\n  - {}\n", kOldGuid));
	writeEngine("Ціни.csv", "Name,Damage\nCrossbow,3\n", kGuidC, "Settings:\n  RowType: RefPlan.AmmoRow\n");
	world.Tree.WriteEngineRules("FormatVersion: 1\nRules:\n  - { Match: \"**/*.csv\", Importer: DataTable.Csv }\n");
	world.WriteGun(
		"Зброя/Лук.frt", kGuidD,
		FString::Format("Icon: {}\nAmmo: {}\n", RefTo(kGuidB), RefTo(kGuidC, {}, ", row: Bow")));
	world.bOwnsEngine = true;
	world.Open();
	const Files_T before = world.Capture();
	const FString picture = readEngine("Рушій.png.meta");
	const FString prices = readEngine("Ціни.csv.meta");

	EXPECT_EQ(
		world.Run(MakePrune(kGuidB)).Text,
		"Removed the aliases. Note: Only this project was looked at: another one may still say the old ids of an engine asset.");
	EXPECT_FALSE(readEngine("Рушій.png.meta").Contains(kOldGuid));
	world.Undo();
	EXPECT_EQ(readEngine("Рушій.png.meta"), picture);

	(void)world.Run(MakeConfirm(kGuidC, "row:Bow", "row:Crossbow"));
	EXPECT_TRUE(readEngine("Ціни.csv.meta").Contains("\"row:Crossbow\": \"row:Bow\""));
	world.Undo();
	EXPECT_EQ(readEngine("Ціни.csv.meta"), prices);

	(void)world.Run(MakeReplace(IdOf(kGuidB), IdOf(kGuidA)));
	EXPECT_TRUE(world.EdgesOf("Зброя/Лук.frt").Contains("Icon: /Project/Арт/Своя.png"))
		<< world.EdgesOf("Зброя/Лук.frt").CStr();
	world.Undo();
	EXPECT_EQ(world.ChangesSince(before), "");
	EXPECT_EQ(readEngine("Рушій.png.meta"), picture);
}


// Which root a replacement is run in is decided by who refers to the asset, not by the asset: by files that this process writes
// before others, and by the project's before the engine's.
TEST(ReferenceCommandsTest, AReplacementIsRunWhereTheReferrersCanBeWritten)
{
	for (const bool bOwnsEngine : { false, true })
	{
		SCOPED_TRACE(bOwnsEngine ? "this process writes the engine's files" : "it does not");
		ReferenceWorld_T world("Рушій2");
		world.WriteModel("Арт/Свій.gltf", kGuidA, { "Дуб" });
		world.WritePng("Арт/Своя.png", kGuidB, 90u);
		for (const FStringView file : { "Свій.gltf", "Св.bin" })
		{
			std::error_code ec;
			std::filesystem::copy_file(
				world.Abs(FString::Format("Арт/{}", file)), world.Tree.Tree.EngineContent() / file.ToPath(), ec);
			ASSERT_FALSE(ec) << ec.message();
		}
		world.Tree.WriteEngineContent("Свій.gltf.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", kGuidC));
		world.Tree.WriteEngineContent("Рушій.png", world.Read("Арт/Своя.png"));
		world.Tree.WriteEngineContent("Рушій.png.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", kGuidD));
		world.Tree.WriteEngineContent("Приклад.frt", FString::Format("$type: RefPlan.Gun\nIcon: {}\n", RefTo(kGuidD)));
		world.Tree.WriteEngineContent("Приклад.frt.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", kGuidE));
		world.WriteGun(
			"Зброя/Лук.frt", kGuidF,
			FString::Format("Icon: {}\nLook: {}\n", RefTo(kGuidD), RefTo(kGuidC, {}, ", sub: \"material:Дуб\"")));
		world.bOwnsEngine = bOwnsEngine;
		world.Open();
		const Files_T before = world.Capture();
		(void)world.Run(MakeReplace(IdOf(kGuidC), IdOf(kGuidA)));
		EXPECT_TRUE(world.EdgesOf("Зброя/Лук.frt").Contains("Look: /Project/Арт/Свій.gltf#material:Дуб"))
			<< world.EdgesOf("Зброя/Лук.frt").CStr();
		world.Undo();

		const AssetCommandOutcome_D refused =
			world.Run(MakeReplace(IdOf(kGuidD), IdOf(kGuidB)), AssetCommandState_E::Refused);
		EXPECT_EQ(
			DescribeProblems(refused.Problems), "'/Engine/Приклад.frt': it is in Engine, which is not written here");
		(void)world.Run(MakeReplace(IdOf(kGuidD), IdOf(kGuidB), true));
		EXPECT_TRUE(world.EdgesOf("Зброя/Лук.frt").Contains("Icon: /Project/Арт/Своя.png"))
			<< world.EdgesOf("Зброя/Лук.frt").CStr();
		world.Undo();
		EXPECT_EQ(world.ChangesSince(before), "");
	}
}


// ---------------- Any row of commands ----------------


namespace
{
// How many rounds: a few in every run, more by the environment.
[[nodiscard]] uint32 GetRounds ()
{
	const std::optional<FString> text = platform::GetEnvironmentValue("FRT_RANDOM_REFERENCES");
	return text.has_value() ? text->TryParse<uint32>().value_or(1u) : 12u;
}


/**
 * Pictures, guns that refer to them, and what each reference has to find, whatever is done to them: a consolidation leads all of
 * one picture's references to another, a replacement too, and nothing else changes where one leads.
 */
class Model_T
{
public:
	explicit Model_T (uint32 Seed)
		: Random(Seed)
	{}

	[[nodiscard]] uint32 Roll (size_t Count) { return static_cast<uint32>(Random() % static_cast<uint32>(Count)); }

	[[nodiscard]] static FString MakeGuid (char Kind, size_t Index)
	{
		return FString::Format("{}{:07x}000040008000000000000000", Kind, Index + 1u);
	}

	void Write (const ReferenceWorld_T& World)
	{
		for (size_t index = 0u; index < 6u; ++index)
		{
			const FString guid = MakeGuid('a', index);
			World.WritePng(FString::Format("Арт/П{}.png", index), guid, static_cast<uint8>(index * 20u));
			Pictures.push_back(guid);
		}
		for (size_t index = 0u; index < 5u; ++index)
		{
			FString fields = FString::Format(
				"Look: {}\nAmmo: {}\nMore:\n",
				RefTo(kGuidC, {}, FString::Format(", sub: \"material:М{}\"", index % kPartCount)),
				RefTo(kGuidD, {}, FString::Format(", row: Old{}", index % kPartCount)));
			std::vector<FString>& wanted = Guns.emplace_back();
			for (uint32 entry = 0u; entry < 3u; ++entry)
			{
				const size_t picture = Roll(Pictures.size());
				const bool bHint = Roll(2u) == 0u;
				fields += FString::Format(
					"  - {}\n",
					RefTo(Pictures[picture], bHint ? FString::Format("/Project/Арт/П{}.png", picture) : FString()));
				wanted.push_back(Pictures[picture]);
			}
			World.WriteGun(FString::Format("Зброя/З{}.frt", index), MakeGuid('b', index), fields);
		}
		World.WriteModel("Арт/Модель.gltf", kGuidC, { "М0", "М1", "М2" });
		World.WriteCsv("Дані/Ряд.csv", kGuidD, "Name,Damage\nNew0,1\nNew1,2\nNew2,3\n");
	}

	// A command, and what it does to the wanted ends of the references.
	[[nodiscard]] SAssetCommand MakeStepCommand ()
	{
		const uint32 kind = Roll(8u);
		const uint32 part = Roll(kPartCount);
		if (kind == 6u)
		{
			Extracted.insert(part);
			return MakeCommand(
				AssetCommandKind_E::ExtractMaterials,
				{ MakeItem(IdOf(kGuidC, FString::Format("material:М{}", part))) });
		}
		if (kind == 7u && Confirmed.insert(part).second)
		{
			return MakeConfirm(kGuidD, FString::Format("row:Old{}", part), FString::Format("row:New{}", part));
		}
		const size_t one = Roll(Pictures.size());
		const size_t other = (one + 1u + Roll(Pictures.size() - 1u)) % Pictures.size();
		if (kind < 4u && Pictures.size() > 2u)
		{
			const FString gone = Pictures[one];
			const FString taker = Pictures[other];
			for (std::vector<FString>& gun : Guns)
			{
				std::ranges::replace(gun, gone, taker);
			}
			if (kind < 2u)
			{
				Pictures.erase(Pictures.begin() + static_cast<ptrdiff_t>(one));
				return MakeConsolidate(gone, taker);
			}
			return MakeReplace(IdOf(gone), IdOf(taker));
		}
		return kind == 4u ? MakePrune(Pictures[one]) : MakeRefresh("/Project", Roll(2u) == 0u);
	}

	void ExpectHolds (const ReferenceWorld_T& World) const
	{
		for (size_t index = 0u; index < Guns.size(); ++index)
		{
			// The text itself, since the registry knows one place of several that lead to the same.
			const FString text = World.Read(FString::Format("Зброя/З{}.frt", index));
			std::vector<FString> found;
			for (const FStringView part : text.Split("$asset: "))
			{
				if (const std::optional<SGuid> guid = SGuid::Parse(part.Left(32u)))
				{
					found.push_back(World.Where(SAssetId { *guid, 0u }));
				}
			}
			std::vector<FString> wanted { "/Project/Арт/Модель.gltf", "/Project/Дані/Ряд.csv" };
			for (const FString& picture : Guns[index])
			{
				wanted.push_back(World.Where(IdOf(picture)));
			}
			ASSERT_EQ(Join(found), Join(wanted)) << "gun " << index;
			ASSERT_FALSE(Join(wanted).Contains("nothing"));
		}
		ASSERT_EQ(World.CountProblems(kRef001), 0u);
		for (uint32 part = 0u; part < kPartCount; ++part)
		{
			const FString material = FString::Format("material:М{}", part);
			ASSERT_EQ(World.Where(IdOf(kGuidC, material)), FString::Format("/Project/Арт/Модель.gltf#{}", material));
			ASSERT_EQ(World.Exists(FString::Format("Арт/Модель_М{}.frt", part)), Extracted.contains(part));
			ASSERT_EQ(
				World.Where(IdOf(kGuidD, FString::Format("row:Old{}", part))),
				Confirmed.contains(part) ? FString::Format("/Project/Дані/Ряд.csv#New{}", part) : FString("nothing"));
		}
	}

	static constexpr uint32 kPartCount = 3u;   // the model's materials, and the table's rows

	std::mt19937 Random;
	std::set<uint32> Extracted;
	std::set<uint32> Confirmed;
	std::vector<FString> Pictures;            // that are there
	std::vector<std::vector<FString>> Guns;   // the picture that each of a gun's references has to find
};
}


TEST(ReferenceCommandsTest, AnyRowOfCommandsLeadsEveryReferenceWhereItShouldAndIsUndoneWhole)
{
	uint32 stopped = 0u;
	for (uint32 seed = 1u; seed <= GetRounds(); ++seed)
	{
		SCOPED_TRACE(FString::Format("seed {}", seed).CStr());
		Model_T model(seed);
		ReferenceWorld_T world(FString::Format("Випадок {}", seed));
		model.Write(world);
		world.Open();
		model.ExpectHolds(world);
		std::vector<Files_T> states { world.Capture() };
		for (uint32 step = 0u; step < 8u; ++step)
		{
			SCOPED_TRACE(FString::Format("step {}", step).CStr());
			const SAssetCommand command = model.MakeStepCommand();
			// Now and then the PC goes off in the middle, and what was begun is finished afterwards.
			WriterOf(world).SetStopAfterStepForTest(model.Roll(3u) == 0u ? model.Roll(4u) : ~0u);
			const AssetCommandOutcome_D outcome = world.Run(command, std::nullopt);
			WriterOf(world).SetStopAfterStepForTest(~0u);
			if (!world.Repairs().GetUnfinishedOps().empty())
			{
				(void)world.Run(MakeRetry());
				++stopped;
			}
			else
			{
				ASSERT_EQ(outcome.State, AssetCommandState_E::Applied)
					<< outcome.Text.CStr() << " / " << DescribeProblems(outcome.Problems).CStr();
			}
			model.ExpectHolds(world);
			if (HasFatalFailure())
			{
				return;
			}
			if (!world.ChangesSince(states.back()).IsEmpty())
			{
				states.push_back(world.Capture());
			}
		}
		while (states.size() > 1u)
		{
			states.pop_back();
			world.Undo();
			ASSERT_EQ(world.ChangesSince(states.back()), "");
		}
		EXPECT_EQ(world.Commands->DescribeUndo(), "") << "what changed nothing is nothing to undo";
	}
	EXPECT_GT(stopped, 0u);
}
#endif
