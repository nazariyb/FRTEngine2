// The runner of the asset commands (Assets/Meta/AssetCommandRunner.h). Invariants:
// - a plan, of whatever kind, writes nothing: every file of the engine and the project has the bytes and the time it had;
// - a command that nothing can plan or run is refused with its kind's name and "not built yet", also one of a kind that this
//   build does not know, and the status line says so in red until it is dismissed;
// - plans and commands draw their tickets from one row, the last kMaxOutcomes are remembered, and an older one or a number
//   that never was one is Forgotten;
// - a plan is null while it is made; one that a module barrier dropped before it ran is made again; Quiesce drops what no
//   worker has begun as NotApplied, and nothing is planned after it;
// - an Edit and a Save are requests to the open documents: nothing changes before the frame begins, all of their documents take
//   part or none, and a save that one file refuses writes the others and names it with the reason; without items a Save is
//   about every document with changes, and no other;
// - each ends with what became of its own requests, whatever the documents were asked behind them, and a refusal stays in the
//   status line until a later command ends; WaitFor waits for all that they wait for, a first check-out included;
// - Undo and Redo go over one history, whatever is selected, and take the edit that still waits before those that were made.
// A small tree with a texture, a table and a document, through a real registry with a lifecycle of its own.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

#include "../Rules/RulesTestUtils.h"
#include "Assets/Editing/OpenDocumentsTestUtils.h"
#include "TestProcess.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "TestCommon.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/MetaPaths.h"
#include "BuildConfig.h"
#include "Jobs/WorkerPool.h"
#include "Platform/Platform.h"


#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;


namespace
{
constexpr FStringLiteral kNotesGuid = "7a1d7a3b9c0f42d68e1a2b3c4d5e6f71";
constexpr FStringLiteral kTableGuid = "7a2d7a3b9c0f42d68e1a2b3c4d5e6f72";
constexpr FStringLiteral kOtherGuid = "7a3d7a3b9c0f42d68e1a2b3c4d5e6f73";

SAssetId MakeId (FStringView Guid)
{
	return SAssetId { SGuid::Parse(Guid).value_or(SGuid {}), 0u };
}

FString MakeMeta (FStringView Guid)
{
	return FString::Format("FormatVersion: 1\nGuid: {}\n", Guid);
}


struct FileState_D
{
	std::vector<uint8> Bytes;
	std::filesystem::file_time_type Time;

	[[nodiscard]] bool operator== (const FileState_D&) const = default;
};


class RunnerWorld_T
{
public:
	explicit RunnerWorld_T (FStringView Name, uint32 Threads = 2u)
		: Tree(Name)
		, Pool(MakePoolDesc(Threads))
	{
		Tree.WriteProjectContent("Дані/Нотатки.yml", "text: перша\n");
		Tree.WriteProjectContent("Дані/Нотатки.yml.meta", MakeMeta(kNotesGuid));
		Tree.WriteProjectContent("Дані/Здобич.csv", "Name,Gold\nAxe,9\n");
		Tree.WriteProjectContent("Дані/Здобич.csv.meta", MakeMeta(kTableGuid));
		Tree.WriteProjectContent("Інше/Другі.yml", "text: друга\n");
		Tree.WriteProjectContent("Інше/Другі.yml.meta", MakeMeta(kOtherGuid));
		Lifecycle.Providers = { { ProjectMountId, &Vcs } };
		Lifecycle.ProjectSalt = "Runner";
		Lifecycle.bRepairs = true;
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
		desc.Pool = &Pool;
		desc.bWriter = true;
		desc.bLoadSnapshots = false;
		desc.bSnapshotAtShutDown = false;
		desc.Lifecycle = &Lifecycle;
		Registry = std::make_unique<CAssetRegistry>(desc);
		Registry->Start();
		// The registry's own files (its journal, Rules.cache) are written behind the scan: they are on disk when the pool rests.
		bOpened = Registry->WaitForInitialScan(60.0)
			&& Registry->GetRepairs()->Settle(GetLifecycleNowMs(), 30.0)
			&& Registry->Flush(60.0)
			&& Pool.PumpUntil([this] { return Pool.IsIdle(); }, 60.0);
		AssetCommandsDesc_D commands;
		commands.Registry = Registry.get();
		commands.WorkerPool = &Pool;
		commands.Repairs = Registry->GetRepairs();
		Commands = std::make_unique<AssetCommands_T>(commands);
	}

	~RunnerWorld_T ()
	{
		Commands.reset();
		Registry->ShutDown();
	}

	// Every file below the engine's and the project's directories, the registry's own among them.
	[[nodiscard]] std::map<std::filesystem::path, FileState_D> Capture () const
	{
		std::map<std::filesystem::path, FileState_D> files;
		std::error_code ec;
		for (const auto& entry : std::filesystem::recursive_directory_iterator(Tree.Tree.Root, ec))
		{
			if (entry.is_regular_file(ec))
			{
				FileState_D& state = files[entry.path()];
				state.Bytes = platform::ReadFileBytes(entry.path()).value_or(std::vector<uint8> {});
				// Asked of the file: a directory's entry lags behind for one that is open, as the registry's journal is.
				state.Time = std::filesystem::last_write_time(entry.path(), ec);
			}
			else
			{
				files[entry.path()] = {};
			}
		}
		EXPECT_FALSE(ec) << ec.message();
		return files;
	}

	// A command of Kind with an item that says as much as any kind asks for.
	[[nodiscard]] SAssetCommand MakeCommand (AssetCommandKind_E Kind) const
	{
		SAssetCommand command;
		command.Kind = Kind;
		AssetCommandItem_D& item = command.Items.emplace_back();
		item.Asset = MakeId(kNotesGuid);
		item.With = MakeId(kOtherGuid);
		switch (Kind)
		{
			case AssetCommandKind_E::Create:
			case AssetCommandKind_E::NewFolder:
				item.Asset = {};
				item.To = "/Project/Дані/Нове.frt";
				command.Options.DocumentType = "frt.Material";
				break;
			case AssetCommandKind_E::Import:
				item.Asset = {};
				item.From = FString::FromPath(Tree.ProjectRules());
				item.To = "/Project/Дані/Нотатки.yml";
				item.OnTaken = OnTaken_E::ReplaceContents;
				break;
			case AssetCommandKind_E::Move:
			case AssetCommandKind_E::Duplicate: item.To = "/Project/Інше/Нотатки.yml"; break;
			case AssetCommandKind_E::AddRow:
			case AssetCommandKind_E::RenameRow:
			case AssetCommandKind_E::DuplicateRows:
			case AssetCommandKind_E::DeleteRows:
			case AssetCommandKind_E::ImportCsv:
			case AssetCommandKind_E::ConvertTable:
				item.Asset = MakeId(kTableGuid);
				item.To = "Bow";
				break;
			case AssetCommandKind_E::Repair:
			{
				command.Items.clear();
				SLifecycleAction& action = command.Repairs.emplace_back();
				action.Kind = ELifecycleAction::ReGuid;
				action.Path = "/Project/Дані/Нотатки.yml";
				break;
			}
			case AssetCommandKind_E::RetryOperation:
			case AssetCommandKind_E::AbandonOperation:
				item = {};
				item.From = "/Project";
				break;
			default: break;
		}
		return command;
	}

	test::rules::CRulesTree Tree;
	test::CRecordingVcsProvider Vcs;
	jobs::CWorkerPool Pool;
	SLifecycleDesc Lifecycle;
	std::unique_ptr<CAssetRegistry> Registry;
	std::unique_ptr<AssetCommands_T> Commands;
	bool bOpened = false;

private:
	static jobs::SWorkerPoolDesc MakePoolDesc (uint32 Threads)
	{
		jobs::SWorkerPoolDesc desc;
		desc.ThreadCount = Threads;
		desc.Name = "Command Runner Test";
		return desc;
	}
};


// Fails with the path of whatever Files holds now that Before did not, or not so.
void ExpectSameFiles (
	const std::map<std::filesystem::path, FileState_D>& Before,
	const std::map<std::filesystem::path, FileState_D>& Files)
{
	for (const auto& [path, state] : Before)
	{
		const auto found = Files.find(path);
		EXPECT_TRUE(found != Files.end()) << "gone: " << FString::FromPath(path).CStr();
		EXPECT_TRUE(found == Files.end() || found->second == state) << "changed: " << FString::FromPath(path).CStr();
	}
	for (const auto& [path, state] : Files)
	{
		EXPECT_TRUE(Before.contains(path)) << "new: " << FString::FromPath(path).CStr();
	}
}


// Holds the pool's one worker, so that nothing submitted meanwhile begins, until it is released or cancelled.
class BusyWorker_T
{
public:
	explicit BusyWorker_T (jobs::CWorkerPool& Pool)
	{
		(void)Pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [state = State] ()
		{
			state->bRunning.store(true);
			while (!state->bReleased.load() && !jobs::CWorkerPool::IsCancelled())
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});
		while (!State->bRunning.load())
		{
			std::this_thread::yield();
		}
	}

	~BusyWorker_T () { Release(); }

	void Release () const { State->bReleased.store(true); }

private:
	struct State_T
	{
		std::atomic<bool> bRunning = false;
		std::atomic<bool> bReleased = false;
	};


	std::shared_ptr<State_T> State = std::make_shared<State_T>();
};


// The kinds that nothing plans or runs yet. A kind leaves the list with the piece of code that does.
constexpr AssetCommandKind_E kNotBuilt[] = {
	AssetCommandKind_E::AddRow,
	AssetCommandKind_E::RenameRow,
	AssetCommandKind_E::DuplicateRows,
	AssetCommandKind_E::DeleteRows,
	AssetCommandKind_E::ImportCsv,
	AssetCommandKind_E::ConvertTable
};
}


TEST(AssetCommandRunnerTest, APlanOfAnyKindWritesNothing)
{
	RunnerWorld_T world("План");
	ASSERT_TRUE(world.bOpened);
	const std::map<std::filesystem::path, FileState_D> before = world.Capture();
	ASSERT_GE(before.size(), 6u);
	for (const auto& [kind, name] : enum_::TEnumTraits<AssetCommandKind_E>::Entries)
	{
		SCOPED_TRACE(FString(name).CStr());
		const uint64 ticket = world.Commands->RequestPlan(world.MakeCommand(kind));
		EXPECT_EQ(world.Commands->GetPlan(ticket), nullptr) << "it is made on a worker, never at once";
		EXPECT_EQ(world.Commands->GetOutcome(ticket).State, AssetCommandState_E::Queued);
		const AssetCommandOutcome_D outcome = world.Commands->WaitFor(ticket);
		const AssetCommandPlan_D* const plan = world.Commands->GetPlan(ticket);
		ASSERT_NE(plan, nullptr);
		EXPECT_EQ(outcome.State, plan->Refusals.empty() ? AssetCommandState_E::Applied : AssetCommandState_E::Refused);
		EXPECT_EQ(outcome.Problems, plan->Refusals);
	}
	ExpectSameFiles(before, world.Capture());
	EXPECT_EQ(world.Commands->GetStatus(), AssetCommandStatus_D {}) << "a plan is no command";
}

TEST(AssetCommandRunnerTest, AKindThatNothingPlansOrRunsIsRefusedByName)
{
	RunnerWorld_T world("Відмова");
	ASSERT_TRUE(world.bOpened);
	const std::map<std::filesystem::path, FileState_D> before = world.Capture();
	const auto expectRefusal = [&world] (SAssetCommand Command, FStringView Text)
	{
		const uint64 ticket = world.Commands->Submit(std::move(Command));
		EXPECT_EQ(world.Commands->GetStatus().Ticket, ticket);
		const AssetCommandOutcome_D outcome = world.Commands->WaitFor(ticket);
		EXPECT_EQ(outcome.State, AssetCommandState_E::Refused);
		ASSERT_EQ(outcome.Problems.size(), 1u);
		EXPECT_EQ(outcome.Problems.front().Severity, ESeverity::Error);
		EXPECT_EQ(outcome.Problems.front().Message, Text);
		EXPECT_EQ(world.Commands->GetPlan(ticket), nullptr) << "a command's ticket has no plan to show";
		EXPECT_TRUE(outcome.Text.EndsWith(Text)) << outcome.Text.CStr();
		EXPECT_EQ(world.Commands->GetStatus(), (AssetCommandStatus_D { ticket, outcome.Text, true, false }));
		world.Commands->DismissStatus();
		EXPECT_EQ(world.Commands->GetStatus(), AssetCommandStatus_D {});
	};
	for (const AssetCommandKind_E kind : kNotBuilt)
	{
		SCOPED_TRACE(FString(enum_::ToString(kind)).CStr());
		expectRefusal(world.MakeCommand(kind), FString::Format("{}: not built yet", enum_::ToString(kind)));
	}
	// One that a newer build may have.
	expectRefusal(world.MakeCommand(static_cast<AssetCommandKind_E>(200u)), "command kind 200: not built yet");
	ExpectSameFiles(before, world.Capture());
	EXPECT_TRUE(world.Commands->DescribeUndo().IsEmpty());
	EXPECT_EQ(world.Commands->Undo(), 0u);
}

TEST(AssetCommandRunnerTest, TheLastTicketsAreRememberedAndOlderOnesForgotten)
{
	RunnerWorld_T world("Квитки");
	ASSERT_TRUE(world.bOpened);
	const SAssetCommand command = world.MakeCommand(static_cast<AssetCommandKind_E>(200u));
	EXPECT_EQ(world.Commands->GetOutcome(1u).State, AssetCommandState_E::Forgotten) << "never given";
	std::vector<uint64> tickets;
	for (uint32 index = 0u; index <= kMaxOutcomes; ++index)
	{
		tickets.push_back(index % 2u == 0u ? world.Commands->RequestPlan(command) : world.Commands->Submit(command));
		ASSERT_EQ(world.Commands->WaitFor(tickets.back()).State, AssetCommandState_E::Refused);
		ASSERT_TRUE(index == 0u || tickets[index] > tickets[index - 1u]);
	}
	EXPECT_EQ(world.Commands->GetOutcome(tickets.front()).State, AssetCommandState_E::Forgotten);
	EXPECT_EQ(world.Commands->GetPlan(tickets.front()), nullptr);
	EXPECT_EQ(world.Commands->GetOutcome(tickets[1u]).State, AssetCommandState_E::Refused) << "the oldest of the last";
	EXPECT_NE(world.Commands->GetPlan(tickets[2u]), nullptr);
}

TEST(AssetCommandRunnerTest, AnEndedTicketIsForgottenBeforeOneThatStillWaits)
{
	RunnerWorld_T world("Черга", 1u);
	ASSERT_TRUE(world.bOpened);
	const SAssetCommand command = world.MakeCommand(static_cast<AssetCommandKind_E>(200u));
	const uint64 ended = world.Commands->RequestPlan(command);
	ASSERT_EQ(world.Commands->WaitFor(ended).State, AssetCommandState_E::Refused);
	const BusyWorker_T busy(world.Pool);
	const uint64 waiting = world.Commands->RequestPlan(command);
	for (uint32 index = 0u; index < kMaxOutcomes; ++index)
	{
		(void)world.Commands->RequestPlan(command);
	}
	EXPECT_EQ(world.Commands->GetOutcome(ended).State, AssetCommandState_E::Forgotten);
	EXPECT_EQ(world.Commands->GetOutcome(waiting).State, AssetCommandState_E::Queued);
	busy.Release();
	EXPECT_EQ(world.Commands->WaitFor(waiting).State, AssetCommandState_E::Refused);
}

TEST(AssetCommandRunnerTest, APlanThatAModuleBarrierDroppedIsMadeAgain)
{
	RunnerWorld_T world("Бар'єр", 1u);
	ASSERT_TRUE(world.bOpened);
	const SAssetCommand command = world.MakeCommand(static_cast<AssetCommandKind_E>(200u));
	uint64 ticket = 0u;
	{
		const BusyWorker_T busy(world.Pool);
		ticket = world.Commands->RequestPlan(command);
		world.Pool.CancelAllAndDrain();
	}
	EXPECT_EQ(world.Commands->GetPlan(ticket), nullptr);
	EXPECT_EQ(world.Commands->WaitFor(ticket).State, AssetCommandState_E::Refused);
	EXPECT_NE(world.Commands->GetPlan(ticket), nullptr);
}

TEST(AssetCommandRunnerTest, QuiesceDropsWhatWaitsAndNothingIsPlannedAfterIt)
{
	RunnerWorld_T world("Кінець", 1u);
	ASSERT_TRUE(world.bOpened);
	const SAssetCommand command = world.MakeCommand(AssetCommandKind_E::AddRow);
	{
		const BusyWorker_T busy(world.Pool);
		const uint64 waiting = world.Commands->Submit(command);
		world.Commands->Quiesce();
		const AssetCommandOutcome_D outcome = world.Commands->GetOutcome(waiting);
		EXPECT_EQ(outcome.State, AssetCommandState_E::NotApplied);
		EXPECT_EQ(world.Commands->GetStatus(), (AssetCommandStatus_D { waiting, outcome.Text, true, false }));
	}
	const uint64 late = world.Commands->Submit(command);
	EXPECT_EQ(world.Commands->GetOutcome(late).State, AssetCommandState_E::NotApplied);
	EXPECT_EQ(world.Commands->GetStatus().Ticket, late);
	EXPECT_TRUE(world.Commands->GetStatus().bRefused);
	const uint64 latePlan = world.Commands->RequestPlan(command);
	EXPECT_EQ(world.Commands->GetOutcome(latePlan).State, AssetCommandState_E::NotApplied);
	EXPECT_EQ(world.Commands->GetPlan(latePlan), nullptr);
}

TEST(AssetCommandRunnerTest, AnEditAndItsSaveWaitForTheFrameAndArrive)
{
	test::documents::OpenDocuments_T world("Правка", { "Лук" });
	const uint64 edit = world.Commands->Submit(world.MakeEdit(world.Ids[0], "Damage", "24"));
	EXPECT_EQ(world.Commands->GetOutcome(edit).State, AssetCommandState_E::Running);
	EXPECT_EQ(world.GetDamage(0u), "10") << "a panel may still draw from it";
	world.BeginFrame();
	EXPECT_EQ(world.GetDamage(0u), "24");
	world.BeginFrame();
	EXPECT_EQ(world.Commands->GetOutcome(edit).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.Commands->GetStatus(), AssetCommandStatus_D {}) << "an edit is seen where it was made";

	const uint64 save = world.Save({ 0u });
	EXPECT_EQ(world.Commands->GetStatus(), (AssetCommandStatus_D { save, "Saving Лук.frt", false, false }));
	EXPECT_EQ(world.GetDamageOnDisk(0u), "10");
	EXPECT_EQ(world.Commands->WaitFor(save).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.GetDamageOnDisk(0u), "24");
	EXPECT_FALSE(world.Get(0u).IsDirty());
	EXPECT_EQ(world.Commands->GetStatus(), (AssetCommandStatus_D { save, "Saved Лук.frt.", false, false }));
	const AssetCommandOutcome_D outcome = world.Commands->GetOutcome(save);
	EXPECT_EQ(outcome.FilesDone, 1u);
	EXPECT_EQ(outcome.FilesTotal, 1u);
}

TEST(AssetCommandRunnerTest, ASaveWithoutItemsIsForEveryDocumentWithChangesAndNoOther)
{
	test::documents::OpenDocuments_T world("Усе", { "Лук", "Меч", "Спис" });
	const uint64 nothing = world.Save({});
	EXPECT_EQ(world.Commands->GetOutcome(nothing).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.Commands->GetStatus().Text, "Nothing to save.");
	world.SetDamage(0u, "24");
	// Not in its document yet, and saved all the same.
	(void)world.Commands->Submit(world.MakeEdit(world.Ids[2], "Damage", "26"));
	const auto unchanged = std::filesystem::last_write_time(world.Tree.Abs(world.Get(1u).GetMountPath()));
	const uint64 save = world.Save({});
	EXPECT_EQ(world.Commands->GetStatus().Text, "Saving 2 files");
	EXPECT_EQ(world.Commands->WaitFor(save).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.Commands->GetStatus().Text, "Saved 2 files.");
	EXPECT_EQ(world.GetDamageOnDisk(0u), "24");
	EXPECT_EQ(world.GetDamageOnDisk(2u), "26");
	EXPECT_EQ(std::filesystem::last_write_time(world.Tree.Abs(world.Get(1u).GetMountPath())), unchanged);
	EXPECT_TRUE(world.Documents.GetDirtyDocuments().empty());
}

TEST(AssetCommandRunnerTest, WhatCanBeUndoneIsNamedAsItWasDone)
{
	using enum reflect::EReflectedEditOp;
	test::documents::OpenDocuments_T world("Назви", { "Лук" });
	const auto expectNames =
		[&world] (reflect::EReflectedEditOp Op, FStringView Path, FStringView Value, FStringView Name)
	{
		SCOPED_TRACE(FString(Name).CStr());
		SAssetCommand edit = world.MakeEdit(world.Ids[0], Path, Value);
		edit.Edit.Op = Op;
		ASSERT_EQ(world.Commands->WaitFor(world.Commands->Submit(edit)).State, AssetCommandState_E::Applied);
		EXPECT_EQ(world.Commands->DescribeUndo(), Name);
		(void)world.Commands->WaitFor(world.Commands->Undo());
		EXPECT_EQ(world.Commands->DescribeRedo(), Name);
		(void)world.Commands->WaitFor(world.Commands->Redo());
		EXPECT_EQ(world.Commands->DescribeUndo(), Name);
	};
	expectNames(Set, "Range", "3", "Set Range in Лук.frt");
	expectNames(Set, "Range", "4", "Set Range in Лук.frt");
	expectNames(Reset, "Range", "~", "Reset Range in Лук.frt");
	// A plain list is one value, and its inverse sets the whole of it. The name is still the command's.
	expectNames(AddKey, "Levels.0", "8", "Add Levels.0 in Лук.frt");
}

TEST(AssetCommandRunnerTest, UndoAndRedoGoOverOneHistoryWhateverIsSelected)
{
	test::documents::OpenDocuments_T world("Назад", { "Лук", "Меч" });
	EXPECT_TRUE(world.Commands->DescribeUndo().IsEmpty());
	EXPECT_EQ(world.Commands->Undo(), 0u);
	world.SetDamage(0u, "24");
	world.SetDamage(1u, "25");
	world.SetDamage(0u, "26");
	EXPECT_EQ(world.Commands->DescribeUndo(), "Set Damage in Лук.frt");
	EXPECT_TRUE(world.Commands->DescribeRedo().IsEmpty());
	world.Selection.Select({});
	(void)world.Selection.ApplyPending();

	const auto expectAfter = [&world] (uint64 Ticket, FStringView Bow, FStringView Sword, FStringView Status)
	{
		EXPECT_EQ(world.Commands->WaitFor(Ticket).State, AssetCommandState_E::Applied);
		EXPECT_EQ(world.GetDamage(0u), Bow);
		EXPECT_EQ(world.GetDamage(1u), Sword);
		EXPECT_EQ(world.Commands->GetStatus().Text, Status);
	};
	const uint64 undo = world.Commands->Undo();
	EXPECT_EQ(world.GetDamage(0u), "26") << "at the next frame's start";
	expectAfter(undo, "24", "25", "Undid: Set Damage in Лук.frt.");
	EXPECT_EQ(world.Commands->DescribeUndo(), "Set Damage in Меч.frt");
	expectAfter(world.Commands->Undo(), "24", "10", "Undid: Set Damage in Меч.frt.");
	expectAfter(world.Commands->Undo(), "10", "10", "Undid: Set Damage in Лук.frt.");
	EXPECT_TRUE(world.Commands->DescribeUndo().IsEmpty());
	EXPECT_EQ(world.Commands->Undo(), 0u);

	expectAfter(world.Commands->Redo(), "24", "10", "Redid: Set Damage in Лук.frt.");
	expectAfter(world.Commands->Redo(), "24", "25", "Redid: Set Damage in Меч.frt.");
	EXPECT_EQ(world.Commands->DescribeRedo(), "Set Damage in Лук.frt");
	world.SetDamage(1u, "30");
	EXPECT_EQ(world.Commands->Redo(), 0u) << "a new command ends what could be done again";
}

// What takes its own change back takes nothing of anybody else's.
TEST(AssetCommandRunnerTest, UndoIfLastTakesNoCommandThatCameAfterIt)
{
	test::documents::OpenDocuments_T world("Лише останнє", { "Лук", "Меч" });
	const uint64 first = world.Commands->Submit(world.MakeEdit(world.Ids[0], "Damage", "24"));
	ASSERT_EQ(world.Commands->WaitFor(first).State, AssetCommandState_E::Applied);
	const uint64 second = world.Commands->Submit(world.MakeEdit(world.Ids[1], "Damage", "25"));
	ASSERT_EQ(world.Commands->WaitFor(second).State, AssetCommandState_E::Applied);

	EXPECT_EQ(world.Commands->UndoIfLast(first), 0u);
	EXPECT_FALSE(world.Documents.HasPending());
	EXPECT_EQ(world.Commands->WaitFor(world.Commands->UndoIfLast(second)).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.GetDamage(0u), "24");
	EXPECT_EQ(world.GetDamage(1u), "10");
	EXPECT_EQ(world.Commands->UndoIfLast(second), 0u) << "it is taken back already";
	EXPECT_EQ(world.Commands->WaitFor(world.Commands->UndoIfLast(first)).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.GetDamage(0u), "10");
	EXPECT_EQ(world.Commands->UndoIfLast(first), 0u) << "nothing is left";
}

TEST(AssetCommandRunnerTest, UndoTakesTheEditThatStillWaitsFirst)
{
	test::documents::OpenDocuments_T world("Черга правок", { "Лук", "Меч" });
	world.SetDamage(0u, "24");
	(void)world.Commands->Submit(world.MakeEdit(world.Ids[1], "Damage", "30"));
	const uint64 undo = world.Commands->Undo();
	ASSERT_NE(undo, 0u);
	EXPECT_EQ(world.Commands->WaitFor(undo).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.GetDamage(0u), "24") << "the edit before it stays";
	EXPECT_EQ(world.GetDamage(1u), "10");
	EXPECT_EQ(world.Commands->WaitFor(world.Commands->Redo()).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.GetDamage(1u), "30") << "it was made before it was undone";
}

TEST(AssetCommandRunnerTest, WhatADocumentRefusesIsRefusedAsAWholeAndNamed)
{
	test::documents::OpenDocuments_T world("Відмови", { "Лук", "Меч" });
	SAssetCommand edit = world.MakeEdit(world.Ids[0], "Нема", "24");
	const AssetCommandOutcome_D unknown = world.Commands->GetOutcome(world.Commands->Submit(edit));
	EXPECT_EQ(unknown.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(unknown.Text.View().StartsWith("Not applied: Лук.frt: ")) << unknown.Text.CStr();
	EXPECT_TRUE(world.Commands->GetStatus().bRefused);
	EXPECT_FALSE(world.Documents.HasPending());

	// One of two is not open: the other is not changed either.
	SAssetCommand both = world.MakeEdit(world.Ids[0], "Damage", "24");
	SAssetId closed;
	closed.Guid.Bytes[0] = 1u;
	both.Items = { { .Asset = world.Ids[0] }, { .Asset = closed } };
	EXPECT_EQ(world.Commands->GetOutcome(world.Commands->Submit(both)).State, AssetCommandState_E::Refused);
	EXPECT_FALSE(world.Documents.HasPending());

	// The next command that ends takes the red line away.
	world.SetDamage(0u, "24");
	EXPECT_EQ(world.Commands->GetStatus(), AssetCommandStatus_D {});
}

// An edit of several assets of which one is read-only changes none of them. (Fails when only the edit of one asset is tried
// before it is asked for: the first has it then, and the command says that it was refused.)
TEST(AssetCommandRunnerTest, AnEditThatOneOfSeveralAssetsCannotTakeChangesNone)
{
	test::documents::OpenDocuments_T world("Кілька", { "Лук", "Меч" });
	world.SetDamage(0u, "24");
	world.ReadOnlyReason = "locked by Олена";
	const AssetCommandOutcome_D locked =
		world.Commands->WaitFor(world.Commands->Submit(world.MakeEdit(world.Ids[1], "Damage", "25")));
	EXPECT_EQ(locked.State, AssetCommandState_E::Refused);
	ASSERT_TRUE(world.Get(1u).IsReadOnly());

	SAssetCommand both = world.MakeEdit({}, "Damage", "30");
	both.Items = { { .Asset = world.Ids[0] }, { .Asset = world.Ids[1] } };
	const AssetCommandOutcome_D outcome = world.Commands->WaitFor(world.Commands->Submit(both));
	EXPECT_EQ(outcome.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(outcome.Text.Contains("Меч.frt") && outcome.Text.Contains("Олена")) << outcome.Text.CStr();
	EXPECT_EQ(world.GetDamage(0u), "24");
	EXPECT_EQ(world.Commands->DescribeUndo(), "Set Damage in Лук.frt");
}

TEST(AssetCommandRunnerTest, ASaveThatOneFileRefusesWritesTheOthersAndSaysWhich)
{
	test::documents::OpenDocuments_T world("Чужі зміни", { "Лук", "Меч" });
	world.SetDamage(0u, "24");
	world.SetDamage(1u, "25");
	world.ChangeOnDisk(0u, "99");
	const AssetCommandOutcome_D outcome = world.Commands->WaitFor(world.Save({}));
	EXPECT_EQ(outcome.State, AssetCommandState_E::Refused);
	ASSERT_EQ(outcome.Problems.size(), 1u);
	EXPECT_EQ(outcome.Problems.front().Subject, "/Project/Зброя/Лук.frt");
	const FString reason = outcome.Problems.front().Message;
	EXPECT_FALSE(reason.IsEmpty());
	EXPECT_EQ(outcome.Text, FString::Format("Not saved: Лук.frt: {} (1 of 2 files)", reason));
	EXPECT_EQ(outcome.FilesDone, 1u);
	EXPECT_EQ(world.GetDamageOnDisk(0u), "99");
	EXPECT_EQ(world.GetDamageOnDisk(1u), "25");
	EXPECT_TRUE(world.Get(0u).IsDirty());
	EXPECT_EQ(
		world.Commands->GetStatus(),
		(AssetCommandStatus_D { world.Commands->GetStatus().Ticket, outcome.Text, true, false }));

	// The first of several, and how many there are.
	world.SetDamage(1u, "26");
	world.ChangeOnDisk(1u, "98");
	const AssetCommandOutcome_D both = world.Commands->WaitFor(world.Save({}));
	ASSERT_EQ(both.Problems.size(), 2u);
	EXPECT_EQ(both.Text, FString::Format("Not saved: Лук.frt: {} (2 of 2 files)", both.Problems.front().Message));

	const AssetCommandOutcome_D alone = world.Commands->WaitFor(world.Save({ 0u }));
	EXPECT_EQ(alone.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(alone.Text.View().StartsWith("Not saved: Лук.frt: ")) << alone.Text.CStr();
}

TEST(AssetCommandRunnerTest, EachCommandEndsWithWhatBecameOfItsOwnRequest)
{
	test::documents::OpenDocuments_T world("Свій наслідок", { "Лук", "Меч", "Спис" });
	world.SetDamage(0u, "24");
	world.ChangeOnDisk(0u, "99");
	world.bBusy = true;
	const uint64 stale = world.Save({ 0u });
	world.BeginFrame();
	const uint64 edit = world.Commands->Submit(world.MakeEdit(world.Ids[0], "Damage", "25"));
	world.bBusy = false;
	EXPECT_EQ(world.Commands->WaitFor(edit).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.Commands->GetOutcome(stale).State, AssetCommandState_E::Queued) << "an edit waits for no save";
	const AssetCommandOutcome_D refused = world.Commands->WaitFor(stale);
	EXPECT_EQ(refused.State, AssetCommandState_E::Refused) << "the edit behind it went well, the save did not";
	EXPECT_TRUE(refused.Text.View().StartsWith("Not saved: Лук.frt: ")) << refused.Text.CStr();
	EXPECT_EQ(refused.FilesDone, 0u);
	EXPECT_EQ(world.Commands->GetStatus(), (AssetCommandStatus_D { stale, refused.Text, true, false }))
		<< "nobody has seen the refusal yet: a command from before it does not take it away";

	world.SetDamage(1u, "24");
	const uint64 save = world.Save({ 1u });
	// Behind a request that waits, only the document can refuse it.
	const uint64 unknown = world.Commands->Submit(world.MakeEdit(world.Ids[1], "Нема", "1"));
	EXPECT_EQ(world.Commands->WaitFor(save).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.Commands->WaitFor(unknown).State, AssetCommandState_E::Refused);
	EXPECT_EQ(world.GetDamageOnDisk(1u), "24");

	// What a save writes was taken when it was asked for: the document is not needed any more.
	const FString path = world.Get(1u).GetMountPath();
	world.SetDamage(1u, "25");
	world.bBusy = true;
	const uint64 closed = world.Save({ 1u });
	EXPECT_TRUE(world.Documents.Close(world.Ids[1], true));
	world.bBusy = false;
	EXPECT_EQ(world.Commands->WaitFor(closed).State, AssetCommandState_E::Applied);
	EXPECT_TRUE(world.Tree.Read(path).View().Contains("Damage: 25"));

	// Closed before it could give it.
	world.bCheckOutOnPool = true;
	world.bBusy = true;
	(void)world.Commands->Submit(world.MakeEdit(world.Ids[2], "Damage", "24"));
	const uint64 never = world.Save({ 2u });
	EXPECT_TRUE(world.Documents.Close(world.Ids[2], true));
	world.bBusy = false;
	const AssetCommandOutcome_D gone = world.Commands->WaitFor(never);
	EXPECT_EQ(gone.State, AssetCommandState_E::Refused);
	EXPECT_EQ(gone.Text, "Not saved: Спис.frt: its document was closed");
}

TEST(AssetCommandRunnerTest, WaitForWaitsForTheCheckOutToo)
{
	test::documents::OpenDocuments_T world("Перша правка", { "Лук", "Меч" });
	world.bCheckOutOnPool = true;
	EXPECT_EQ(
		world.Commands->WaitFor(world.Commands->Submit(world.MakeEdit(world.Ids[0], "Damage", "24"))).State,
		AssetCommandState_E::Applied);
	EXPECT_EQ(world.GetDamage(0u), "24");
	world.Tree.Vcs.Refuse("CheckOut", EVcsError::LockedByOther, "locked in another workspace");
	const AssetCommandOutcome_D refused =
		world.Commands->WaitFor(world.Commands->Submit(world.MakeEdit(world.Ids[1], "Damage", "24")));
	EXPECT_EQ(refused.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(refused.Text.View().Contains("locked in another workspace")) << refused.Text.CStr();
}

TEST(AssetCommandRunnerTest, ASaveThatWaitsForTheWriterIsGivenUpAtTheEnd)
{
	test::documents::OpenDocuments_T world("Зайнято", { "Лук" });
	world.SetDamage(0u, "24");
	world.bBusy = true;
	const uint64 save = world.Save({ 0u });
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		world.BeginFrame();
		EXPECT_EQ(world.Commands->GetOutcome(save).State, AssetCommandState_E::Queued);
	}
	// The end waits for the operation that runs.
	std::thread later([&world]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		world.bBusy = false;
	});
	world.Commands->Quiesce();
	later.join();
	EXPECT_EQ(world.Commands->GetOutcome(save).State, AssetCommandState_E::NotApplied);
	EXPECT_EQ(world.GetDamageOnDisk(0u), "10");
}

// It writes a file that the tools of the assets do not own, so no undo of theirs takes it back, and the line says so.
TEST(AssetCommandRunnerTest, APinnedUseInTheCodeIsWrittenAndIsNoStep)
{
	test::documents::OpenDocuments_T world("Код", { "Лук" });
	const std::filesystem::path source = world.Tree.Tree.ProjectDir() / "Source" / "Гра.cpp";
	test::rules::WriteFile(source, "FRT_ASSET(\"/Project/Зброя/Лук.frt\");\n");
	SAssetCommand pin;
	pin.Kind = AssetCommandKind_E::PinCodeUse;
	pin.Items.push_back(AssetCommandItem_D {
		.Asset = world.Ids[0], .From = FString::Format("{}:1:1", FString::FromPath(source, EPathStyle::Generic))
	});
	const AssetCommandOutcome_D blind = world.Commands->WaitFor(world.Commands->Submit(pin));
	EXPECT_EQ(blind.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(blind.Text.Contains("the source code is not read here")) << blind.Text.CStr();

	CodeUses_T uses(*world.Registry, world.Pool);
	ASSERT_TRUE(test::WaitUntil([&]
	{
		world.Pool.PumpCompletions();
		world.Registry->Pump();
		uses.Pump();
		return uses.GetSnapshot() != nullptr;
	}, std::chrono::seconds(60)));
	AssetCommandsDesc_D desc;
	desc.Registry = world.Registry.get();
	desc.WorkerPool = &world.Pool;
	desc.Repairs = world.Registry->GetRepairs();
	desc.CodeUses = &uses;
	AssetCommands_T commands(desc);
	const AssetCommandOutcome_D outcome = commands.WaitFor(commands.Submit(pin));
	EXPECT_EQ(outcome.State, AssetCommandState_E::Applied) << outcome.Text.CStr();
	EXPECT_TRUE(outcome.Text.EndsWith("Гра.cpp written: undo it in your code editor.")) << outcome.Text.CStr();
	EXPECT_EQ(
		platform::ReadFileText(source, ETextFileEncoding::Raw).value_or(FString()),
		FString::Format("FRT_ASSET(\"{}\", \"/Project/Зброя/Лук.frt\");\n", world.Ids[0].Guid.ToString()));
	EXPECT_EQ(commands.DescribeUndo(), "");
}
#endif
