// What a person reads of an operation that did not simply go well: in the line of the commands, in its details, and in the
// Asset problems panel. In plain words, with numbers, with mount paths and no path of the disk, and with what to do now.
#include <gtest/gtest.h>

#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "Assets/Vcs/RecordingVcsProvider.h"
#include "FileCommandsTestUtils.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/ProblemList.h"
#include "Platform/FileSystem.h"
#include "Platform/Timestamp.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;
using namespace frt::test::files;
using frt::test::meta::CopyStep;
using frt::test::meta::FileStep;
using frt::test::meta::MakeMetaText;
using frt::test::meta::MakeOp;
using frt::test::meta::PathStep;
using frt::test::meta::WriteStep;


namespace
{
constexpr FStringView kFrom = "/Project/Зброя";   // three assets and their metas
constexpr FStringView kTo = "/Project/Каміння";

// The Moves that the provider was given, one file each: where it was and where it went.
std::vector<test::CRecordingVcsProvider::SCall> GetMoves (const FileWorld_T& World)
{
	std::vector<test::CRecordingVcsProvider::SCall> moves = World.Tree.Vcs.GetCalls();
	std::erase_if(moves, [] (const test::CRecordingVcsProvider::SCall& Call) { return Call.Name != "Move"; });
	return moves;
}

uint32 CountFilesIn (const FileWorld_T& World, FStringView Folder)
{
	uint32 count = 0u;
	for (const auto& [path, bytes] : World.Capture())
	{
		count += path.View().StartsWith(Folder) && !path.View().EndsWith('/') ? 1u : 0u;
	}
	return count;
}

// An editor that ended while it renamed the folder: three files have moved.
void LeaveARenameUnfinished (FileWorld_T& World)
{
	std::vector<SAssetOpStep> steps { PathStep(EAssetOpStep::MakeFolder, kTo) };
	for (const auto& [path, bytes] : World.Capture())
	{
		if (path.View().StartsWith(kFrom) && !path.View().EndsWith('/'))
		{
			steps.push_back(FileStep(
				EAssetOpStep::Move, path, bytes, FString::Format("{}{}", kTo, path.View().RightChop(kFrom.Len()))));
		}
	}
	steps.push_back(PathStep(EAssetOpStep::RemoveEmptyFolder, kFrom));
	const std::unique_ptr<CAssetWriter> writer = World.Tree.MakeWriter(true, &World.Tree.Vcs);
	writer->SetStopAfterStepForTest(4u);
	SAssetWriteReport report;
	EXPECT_NE(writer->Run(MakeOp(std::move(steps)), report).Error, EVcsError::None);
	EXPECT_TRUE(report.bLeftUnfinished);
	EXPECT_EQ(CountFilesIn(World, kTo), 3u);
}

// A command of the version control system that has taken away the file that moved first, when the fourth is about to go.
void TakeTheFirstAway (FileWorld_T& World)
{
	World.Tree.Vcs.ClearCalls();
	World.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 1u, 60000u });
	World.Tree.Vcs.SetBetweenMoves([&World] (size_t File)
	{
		if (File == 3u)
		{
			platform::RemoveFile(GetMoves(World).front().Files[1].ToPath());
			World.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 2u, 60000u });
		}
	});
}
}


TEST(OpMessagesTest, WhatTheVersionControlSystemStoppedSaysWhereTheFilesAreAndWhatToDo)
{
	FileWorld_T world("Слова");
	world.WriteProject();
	world.Open();
	TakeTheFirstAway(world);
	const AssetCommandOutcome_D outcome = world.Run(MakeCommand(AssetCommandKind_E::Move, { OfPath(kFrom, kTo) }));
	world.Tree.Vcs.SetBetweenMoves(nullptr);
	EXPECT_EQ(outcome.State, AssetCommandState_E::NotApplied);
	EXPECT_EQ(
		outcome.Text,
		"Recording changed files while they were being moved. 3 of 6 files are in Каміння, 1 that Recording had removed was "
		"put back. \"Retry\" in the Asset problems panel goes on with what is there now, \"Abandon\" ends it where it "
		"stands and puts back files that got lost on the way");
	EXPECT_EQ(world.Commands->GetStatus().Text, outcome.Text);
	EXPECT_EQ(CountFilesIn(world, kTo), 3u);
	EXPECT_EQ(CountFilesIn(world, kFrom), 3u);

	ASSERT_EQ(outcome.Problems.size(), 2u) << FileWorld_T::Describe(outcome).CStr();
	EXPECT_TRUE(outcome.Problems[1].Subject.View().StartsWith(kTo)) << outcome.Problems[1].Subject.CStr();
	EXPECT_EQ(outcome.Problems[1].Message, "it had been removed, and was put back");

	const std::vector<SProblemEntry> lines = ListUnfinishedOperations(*world.Registry->GetRepairs());
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_EQ(
		lines[0].Problem.Message,
		"Recording changed files of a move. The move of /Project/Зброя to /Project/Каміння (6 files) is not finished: "
		"Recording changed files while they were being moved. \"Retry\" goes on with what is there now, \"Abandon\" ends it "
		"where it stands and puts back files that got lost on the way");

	SAssetCommand retry = MakeCommand(AssetCommandKind_E::RetryOperation, { OfPath(lines[0].Problem.Subject) });
	const AssetCommandOutcome_D retried = world.Run(std::move(retry));
	EXPECT_EQ(retried.State, AssetCommandState_E::Applied) << FileWorld_T::Describe(retried).CStr();
	EXPECT_EQ(CountFilesIn(world, kTo), 6u);
	EXPECT_EQ(CountFilesIn(world, kFrom), 0u);
	EXPECT_TRUE(ListUnfinishedOperations(*world.Registry->GetRepairs()).empty());
}

// "Cannot be read" sends a person to look for a fault of the file or of the drive. Windows knows that it is open elsewhere,
// also of one that everybody may read (as most programs open a picture), and the reason is said once, without its number.
TEST(OpMessagesTest, AFileThatAnotherProgramHoldsIsNotOneThatCannotBeRead)
{
	for (const auto& [bSaved, shares] : { std::pair(true, 0u), std::pair(false, 0u), std::pair(false, 1u) })
	{
		SCOPED_TRACE(bSaved ? "saved since the registry read it" : "as the registry read it");
		SCOPED_TRACE(shares != 0u ? "others may read it" : "nobody may read it");
		FileWorld_T world("Тримає");
		world.WriteProject();
		world.Open();
		const Files_D before = world.Capture();
		const std::filesystem::path held = world.Tree.Abs("/Project/Зброя/Bow.frt");
		if (bSaved)
		{
			std::filesystem::last_write_time(held, std::filesystem::last_write_time(held) + std::chrono::seconds(2));
		}
		const HANDLE other =
			CreateFileW(held.c_str(), GENERIC_READ, shares, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		ASSERT_NE(other, INVALID_HANDLE_VALUE);
		const AssetCommandOutcome_D moved =
			world.Run(MakeCommand(AssetCommandKind_E::Move, { OfAsset(3u, "/Project/Зброя/Лук-2.frt") }));
		const AssetCommandOutcome_D deleted = world.Run(MakeCommand(AssetCommandKind_E::Delete, { OfAsset(3u) }));
		CloseHandle(other);
		EXPECT_EQ(moved.Text, "Not renamed: another program has '/Project/Зброя/Bow.frt' open");
		EXPECT_EQ(deleted.Text, "Not deleted: another program has '/Project/Зброя/Bow.frt' open");
		EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
	}
}

// Nobody has refused anything: the line names the file and says how it is.
TEST(OpMessagesTest, AReadOnlyFileIsNamedAsOne)
{
	for (const char* const path : { "/Project/Дерево.png", "/Project/Дерево.png.meta" })
	{
		SCOPED_TRACE(path);
		FileWorld_T world("Лише читання");
		world.WriteProject();
		world.Open();
		const Files_D before = world.Capture();
		const std::filesystem::path file = world.Tree.Abs(path);
		constexpr std::filesystem::perms write = std::filesystem::perms::owner_write
			| std::filesystem::perms::group_write | std::filesystem::perms::others_write;
		std::filesystem::permissions(file, write, std::filesystem::perm_options::remove);
		const AssetCommandOutcome_D moved =
			world.Run(MakeCommand(AssetCommandKind_E::Move, { OfAsset(1u, "/Project/Кора.png") }));
		ASSERT_TRUE(platform::Stat(file).has_value()) << FileWorld_T::Describe(moved).CStr();
		std::filesystem::permissions(file, write, std::filesystem::perm_options::add);

		const FString why = FString::Format("'{}' is read-only", GetMountPathLeaf(FStringView(path)));
		EXPECT_EQ(moved.Text, FString::Format("Not renamed: {}", why));
		ASSERT_EQ(moved.Problems.size(), 1u) << FileWorld_T::Describe(moved).CStr();
		EXPECT_EQ(moved.Problems[0].Subject, path);
		EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
	}
}

// The line is red for as long as what it says is true, and long enough to be read.
TEST(OpMessagesTest, ARefusalGoesByItselfWhenGitHasDoneWhatItNames)
{
	FileWorld_T world("Минуще");
	world.WriteProject();
	world.Open();
	const auto isSaid = [&world]
	{
		world.Commands->Pump();
		return world.Commands->GetStatus().bRefused;
	};
	const SAssetCommand rename = MakeCommand(AssetCommandKind_E::Move, { OfAsset(1u, "/Project/Кора.png") });
	world.Tree.Vcs.SetBusy(true, true);
	const AssetCommandOutcome_D outcome = world.Run(rename);
	EXPECT_EQ(outcome.State, AssetCommandState_E::Refused);
	EXPECT_EQ(outcome.Text, "Not renamed: Recording is changing the files right now: try again when it is done");
	EXPECT_FALSE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(3))) << "it is true still";
	world.Tree.Vcs.SetBusy(false, false);
	EXPECT_TRUE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(10)));
	EXPECT_EQ(world.Commands->GetStatus(), AssetCommandStatus_D {});

	// Over before anybody can have read it.
	world.Tree.Vcs.SetBusy(true, true);
	(void)world.Run(rename);
	world.Tree.Vcs.SetBusy(false, false);
	EXPECT_FALSE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(1)));
	EXPECT_TRUE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(10)));

	// One that begins when the command is planned already.
	const uint64 late = world.Commands->Submit(rename);
	EXPECT_TRUE(test::WaitUntil([&]
	{
		world.Pool.PumpCompletions();
		world.Commands->Pump();
		return world.Registry->GetRepairs()->CountOps() != 0u;
	}, std::chrono::seconds(10)));
	world.Tree.Vcs.SetBusy(true, true);
	EXPECT_EQ(world.Commands->WaitFor(late).State, AssetCommandState_E::Refused);
	EXPECT_FALSE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(3))) << "it is true still";
	world.Tree.Vcs.SetBusy(false, false);
	EXPECT_TRUE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(10)));

	// One that no waiting mends.
	const AssetCommandOutcome_D taken =
		world.Run(MakeCommand(AssetCommandKind_E::Move, { OfAsset(3u, "/Project/Зброя/Rifle.frt") }));
	EXPECT_NE(taken.State, AssetCommandState_E::Applied);
	EXPECT_FALSE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(3))) << taken.Text.CStr();
}

// A file that another program has open is free again when that one closes it: nobody has to dismiss what was said of it. It is
// asked for by a worker, since a drive may take its time to say so.
TEST(OpMessagesTest, ARefusalGoesByItselfWhenTheFileThatItNamesIsFree)
{
	FileWorld_T world("Тримає, доки не закриє");
	world.WriteProject();
	world.Open();
	double longest = 0.0;
	const auto isSaid = [&]
	{
		const uint64 before = platform::ReadTimestamp();
		world.Commands->Pump();
		longest = std::max(longest, platform::TimestampToSeconds(platform::ReadTimestamp() - before));
		return world.Commands->GetStatus().bRefused;
	};
	const auto hold = [&world] (FStringView Path)
	{
		const HANDLE other = CreateFileW(
			world.Tree.Abs(Path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
			nullptr);
		EXPECT_NE(other, INVALID_HANDLE_VALUE);
		return other;
	};
	const SAssetCommand rename = MakeCommand(AssetCommandKind_E::Move, { OfAsset(1u, "/Project/Кора.png") });
	HANDLE other = hold("/Project/Дерево.png");
	EXPECT_EQ(world.Run(rename).Text, "Not renamed: another program has '/Project/Дерево.png' open");
	EXPECT_FALSE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(4))) << "it is true still";
	CloseHandle(other);
	EXPECT_TRUE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(15)));
	EXPECT_EQ(world.Commands->GetStatus(), AssetCommandStatus_D {});
	EXPECT_LT(longest, 0.5) << "no frame waits for the file";

	// Free before anybody can have read it.
	other = hold("/Project/Дерево.png");
	(void)world.Run(rename);
	CloseHandle(other);
	EXPECT_FALSE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(1)));
	EXPECT_TRUE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(15)));

	// Of two files the operation names the first, and the other is no matter to what was said.
	other = hold("/Project/Зброя/Лук.frt");
	const AssetCommandOutcome_D folder = world.Run(MakeCommand(AssetCommandKind_E::Delete, { OfPath(kFrom) }));
	EXPECT_EQ(folder.Text, "Not deleted: another program has '/Project/Зброя/Лук.frt' open");
	// The next command that ends has the line, whoever still holds the first one's file.
	(void)world.Do(MakeCommand(AssetCommandKind_E::NewFolder, { { .To = "/Project/Нова" } }));
	EXPECT_FALSE(world.Commands->GetStatus().bRefused);
	CloseHandle(other);
	EXPECT_FALSE(test::WaitUntil(
		[&] { return world.Commands->GetStatus().Text.IsEmpty() || isSaid(); }, std::chrono::seconds(4)))
		<< world.Commands->GetStatus().Text.CStr();

	// The process ends while it is being asked.
	other = hold("/Project/Дерево.png");
	(void)world.Run(rename);
	EXPECT_FALSE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::milliseconds(2500)));
	world.Close();
	CloseHandle(other);
}

// Whoever writes a file and lets others delete it, as many programs do by default, does not stand in the way of a move itself, but
// nobody can read what the file holds meanwhile. (Fails when the file counts for free as soon as it could be deleted.)
TEST(OpMessagesTest, ARefusalStaysWhileTheFileThatItNamesIsBeingWritten)
{
	FileWorld_T world("Пише");
	world.WriteProject();
	world.Open();
	const auto isSaid = [&world]
	{
		world.Commands->Pump();
		return world.Commands->GetStatus().bRefused;
	};
	const HANDLE other = CreateFileW(
		world.Tree.Abs("/Project/Дерево.png").c_str(), GENERIC_READ | GENERIC_WRITE,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(other, INVALID_HANDLE_VALUE);
	OVERLAPPED begin = {};
	EXPECT_TRUE(LockFileEx(other, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0u, MAXDWORD, 0u, &begin));
	const AssetCommandOutcome_D outcome =
		world.Run(MakeCommand(AssetCommandKind_E::Move, { OfAsset(1u, "/Project/Кора.png") }));
	EXPECT_EQ(outcome.Text, "Not renamed: another program has '/Project/Дерево.png' open");
	EXPECT_FALSE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(5))) << "it is true still";
	CloseHandle(other);
	EXPECT_TRUE(test::WaitUntil([&] { return !isSaid(); }, std::chrono::seconds(15)));
}

// Before its first file an operation looks at all of them, and that takes a while for thousands: the line says so, and does not
// begin with what the operation before it had done.
TEST(OpMessagesTest, UntilTheFirstStepTheLineSaysThatTheFilesAreChecked)
{
	FileWorld_T world("Перевіряє");
	world.WriteProject();
	world.Open();
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfPath(kFrom, kTo) }));
	std::atomic<bool> bAsked = false;
	std::atomic<bool> bGo = false;
	world.Tree.Vcs.SetDuringNextCheckOut([&]
	{
		bAsked = true;
		EXPECT_TRUE(test::WaitUntil([&] { return bGo.load(); }, std::chrono::seconds(30)));
	});
	const uint64 ticket = world.Commands->Submit(MakeCommand(AssetCommandKind_E::Move, { OfPath(kTo, kFrom) }));
	EXPECT_TRUE(test::WaitUntil([&]
	{
		world.Pool.PumpCompletions();
		world.Registry->Pump();
		world.Commands->Pump();
		return bAsked.load();
	}, std::chrono::seconds(20)));
	EXPECT_EQ(world.Commands->GetOutcome(ticket).State, AssetCommandState_E::Running);
	EXPECT_EQ(world.Commands->GetStatus().Text, "Renaming Каміння to Зброя: checking 3 files");
	EXPECT_EQ(world.Commands->GetOutcome(ticket).FilesDone, 0u);
	bGo = true;
	EXPECT_EQ(world.Commands->WaitFor(ticket).State, AssetCommandState_E::Applied);
}

// An undo looks at its files too before the writer has it, and does not show the numbers of what it takes back meanwhile.
TEST(OpMessagesTest, AnUndoBeginsWithNumbersOfItsOwn)
{
	FileWorld_T world("Повертає");
	world.WriteProject();
	world.Open();
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfPath(kFrom, kTo) }));
	const uint64 ticket = world.Commands->Undo();
	FString first;
	EXPECT_TRUE(test::WaitUntil([&]
	{
		// Both threads of the pool stand here while the line is read, so the operation that has just begun waits behind them.
		std::atomic<int32> standing = 0;
		std::atomic<int32> gone = 0;
		std::atomic<bool> bGo = false;
		for (int32 thread = 0; thread < 2; ++thread)
		{
			world.Pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [&]
			{
				++standing;
				EXPECT_TRUE(test::WaitUntil([&] { return bGo.load(); }, std::chrono::seconds(30)));
				++gone;
			});
		}
		EXPECT_TRUE(test::WaitUntil([&] { return standing == 2; }, std::chrono::seconds(30)));
		world.Pool.PumpCompletions();
		world.Registry->Pump();
		world.Commands->Pump();
		if (world.Commands->GetOutcome(ticket).State == AssetCommandState_E::Running)
		{
			first = world.Commands->GetStatus().Text;
		}
		bGo = true;
		EXPECT_TRUE(test::WaitUntil([&] { return gone == 2; }, std::chrono::seconds(30)));
		return !first.IsEmpty();
	}, std::chrono::seconds(20)));
	EXPECT_EQ(first, "Undoing: Rename Зброя to Каміння: checking 3 files");
	EXPECT_EQ(world.Commands->WaitFor(ticket).State, AssetCommandState_E::Applied);
}

// A folder of thousands of files takes a while, and the line counts each of them.
TEST(OpMessagesTest, EachFileIsCountedAsItIsMoved)
{
	FileWorld_T world("Рахує");
	world.WriteProject();
	world.Open();
	std::atomic<int32> begun = -1;   // the file that is about to move, and the last one that this thread has read the line for
	std::atomic<int32> read = -1;
	world.Tree.Vcs.SetBetweenMoves([&] (size_t File)
	{
		begun = static_cast<int32>(File);
		EXPECT_TRUE(test::WaitUntil([&] { return read == begun; }, std::chrono::seconds(30)));
	});
	const uint64 ticket = world.Commands->Submit(MakeCommand(AssetCommandKind_E::Move, { OfPath(kFrom, kTo) }));
	std::vector<FString> lines;
	EXPECT_TRUE(test::WaitUntil([&]
	{
		world.Pool.PumpCompletions();
		world.Registry->Pump();
		world.Commands->Pump();
		if (const int32 file = begun; file != read)
		{
			lines.push_back(world.Commands->GetStatus().Text);
			read = file;
		}
		return lines.size() == 6u;
	}, std::chrono::seconds(60)));
	EXPECT_EQ(world.Commands->WaitFor(ticket).State, AssetCommandState_E::Applied);
	world.Tree.Vcs.SetBetweenMoves(nullptr);
	ASSERT_EQ(lines.size(), 6u);
	EXPECT_EQ(lines[0], "Renaming Зброя to Каміння: 0 of 3");
	EXPECT_EQ(lines[2], "Renaming Зброя to Каміння: 1 of 3");
	EXPECT_EQ(lines[4], "Renaming Зброя to Каміння: 2 of 3");
}

// A copy writes the metas before the first of its files.
TEST(OpMessagesTest, WhatGoesBeforeTheFirstFileIsNamedWhenItTakesLong)
{
	FileWorld_T world("Копіює метадані");
	world.WriteProject();
	world.Open();
	const std::thread::id self = std::this_thread::get_id();
	std::atomic<bool> bGo = false;
	const auto countMetas = [&world]
	{
		uint32 count = 0u;
		for (const FStringView name : { "Bow_1.frt.meta", "Rifle_1.frt.meta", "Лук_1.frt.meta" })
		{
			count += world.Tree.Exists(FString::Format("{}/{}", kTo, name)) ? 1u : 0u;
		}
		return count;
	};
	world.Tree.Vcs.SetDuringLook([&]
	{
		if (std::this_thread::get_id() != self && countMetas() == 1u)
		{
			EXPECT_TRUE(test::WaitUntil([&] { return bGo.load(); }, std::chrono::seconds(30)));
		}
	});
	const uint64 ticket = world.Commands->Submit(MakeCommand(AssetCommandKind_E::Duplicate, { OfPath(kFrom, kTo) }));
	EXPECT_TRUE(test::WaitUntil([&]
	{
		world.Pool.PumpCompletions();
		world.Registry->Pump();
		world.Commands->Pump();
		return world.Commands->GetStatus().Text.Contains("writing");
	}, std::chrono::seconds(20)));
	EXPECT_EQ(world.Commands->GetStatus().Text, "Duplicating Зброя: 0 of 3, writing .meta files: 1 of 3");
	bGo = true;
	EXPECT_EQ(world.Commands->WaitFor(ticket).State, AssetCommandState_E::Applied);
	world.Tree.Vcs.SetDuringLook(nullptr);
}

// Behind the last of them it writes their metas, each on the disk before the next one: as many files again, and as long.
TEST(OpMessagesTest, WhatFollowsTheLastFileIsNamedWhenItTakesLong)
{
	FileWorld_T world("Метадані");
	world.WriteProject();
	world.Open();
	const std::thread::id self = std::this_thread::get_id();
	std::atomic<uint32> begun = 0u;   // the looks behind the last move, and those that this thread has let go
	std::atomic<uint32> gone = 0u;
	world.Tree.Vcs.SetBetweenMoves([] (size_t) {});   // so that GetMoves has each file
	world.Tree.Vcs.SetDuringLook([&]
	{
		if (std::this_thread::get_id() != self && GetMoves(world).size() == 6u)
		{
			const uint32 look = ++begun;
			EXPECT_TRUE(test::WaitUntil([&] { return gone >= look; }, std::chrono::seconds(30)));
		}
	});
	const uint64 ticket = world.Commands->Submit(MakeCommand(AssetCommandKind_E::Move, { OfPath(kFrom, kTo) }));
	const auto readUntil = [&] (auto&& IsOver)
	{
		EXPECT_TRUE(test::WaitUntil([&]
		{
			world.Pool.PumpCompletions();
			world.Registry->Pump();
			world.Commands->Pump();
			return IsOver();
		}, std::chrono::seconds(20)));
		return world.Commands->GetStatus().Text;
	};
	EXPECT_EQ(readUntil([&] { return begun == 1u; }), "Renaming Зброя to Каміння: 3 of 3")
		<< "a moment is not worth a word";
	const FStringView metas = "writing";
	EXPECT_EQ(
		readUntil([&] { return world.Commands->GetStatus().Text.Find(metas) != FStringView::NotFound; }),
		"Renaming Зброя to Каміння: 3 of 3, writing .meta files: 0 of 3");
	gone = 1u;
	EXPECT_EQ(readUntil([&] { return begun == 2u; }), "Renaming Зброя to Каміння: 3 of 3, writing .meta files: 1 of 3");
	gone = 1000u;
	EXPECT_EQ(world.Commands->WaitFor(ticket).State, AssetCommandState_E::Applied);
	world.Tree.Vcs.SetDuringLook(nullptr);
	world.Tree.Vcs.SetBetweenMoves(nullptr);
	EXPECT_EQ(world.Commands->GetStatus().Text, "Renamed Зброя to Каміння.");
}

TEST(OpMessagesTest, WhatAStartFinishedIsSaidUntilTheNextCommandEnds)
{
	for (const bool bByClaim : { false, true })
	{
		SCOPED_TRACE(bByClaim ? "the host's claim finished it" : "the registry's start finished it");
		FileWorld_T world(bByClaim ? "Початок хоста" : "Початок");
		world.WriteProject();
		LeaveARenameUnfinished(world);
		if (bByClaim)
		{
			const std::pair<MountId, IVcsProvider*> provider { ProjectMountId, &world.Tree.Vcs };
			const SOwnership claimed =
				TakeOwnership(world.Tree.Tree.ProjectDir(), world.Tree.Mounts, { &provider, 1u });
			ASSERT_TRUE(claimed.bRolledForward) << claimed.Error.CStr();
		}
		world.Open();
		const AssetCommandStatus_D status = world.Commands->GetStatus();
		EXPECT_EQ(status.Text, "Finished what was interrupted: Rename Зброя to Каміння (6 files).");
		EXPECT_TRUE(status.bOfStart);
		EXPECT_FALSE(status.bRefused);
		EXPECT_FALSE(status.bCanUndo);
		EXPECT_EQ(status.Ticket, 0u);
		EXPECT_EQ(CountFilesIn(world, kTo), 6u);

		(void)world.Do(MakeCommand(AssetCommandKind_E::NewFolder, { { .To = "/Project/Нова" } }));
		EXPECT_FALSE(world.Commands->GetStatus().bOfStart);
		EXPECT_EQ(world.Commands->GetStatus().Text.Find("interrupted"), FStringView::NotFound);

		// The next start has nothing to tell.
		world.Close();
		world.Open();
		EXPECT_EQ(world.Commands->GetStatus(), AssetCommandStatus_D {});
	}
}

// The host's claim and the start of the repairs both try, one after the other, and nothing is on the screen until then.
TEST(OpMessagesTest, AStartWaitsForGitOnceAndNotTwice)
{
	FileWorld_T world("Чекає");
	world.WriteProject();
	LeaveARenameUnfinished(world);
	world.Tree.Vcs.SetLook({ VcsActivity_E::Locked, 5u, 0u });
	{
		const std::pair<MountId, IVcsProvider*> provider { ProjectMountId, &world.Tree.Vcs };
		const SOwnership claimed = TakeOwnership(world.Tree.Tree.ProjectDir(), world.Tree.Mounts, { &provider, 1u });
		EXPECT_FALSE(claimed.bRolledForward);
		EXPECT_TRUE(claimed.bUnfinished);
	}
	const auto began = std::chrono::steady_clock::now();
	world.Open();
	EXPECT_LT(std::chrono::steady_clock::now() - began, std::chrono::milliseconds(2500));
	EXPECT_EQ(CountFilesIn(world, kTo), 3u);
	world.Close();

	// The next start of a registry in this process has its time again.
	world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 6u, 500u });
	world.Open();
	EXPECT_EQ(CountFilesIn(world, kTo), 6u);
	EXPECT_TRUE(world.Commands->GetStatus().bOfStart) << "it waits for the rest of a second and finishes the rename";
}

// A git that crashed has left its lock. After a restart the row is all that says which file that is.
TEST(OpMessagesTest, ARowBesideALockThatStaysNamesItAfterARestartToo)
{
	FileWorld_T world("Замок");
	world.WriteProject();
	LeaveARenameUnfinished(world);
	world.Tree.Vcs.SetLook({ VcsActivity_E::Locked, 5u, 60000u });
	world.Tree.Vcs.SetLockFile("P:/x/.git/index.lock");
	world.Open();
	const std::vector<SProblemEntry> lines = ListUnfinishedOperations(*world.Registry->GetRepairs());
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_EQ(
		lines[0].Problem.Message,
		"Recording got in the way of a move. The move of /Project/Зброя to /Project/Каміння (6 files) is not finished: "
		"Recording is changing files, and has not come to an end. If no git is running, delete 'P:/x/.git/index.lock'. "
		"\"Retry\" goes on with what is there now, \"Abandon\" ends it where it stands and puts back files that got lost "
		"on the way");
}

// Nobody has refused anything then, and a deletion writes no files.
TEST(OpMessagesTest, ADeletionThatIsOvertakenBeforeItsFirstFileSaysSo)
{
	FileWorld_T world("Випередили");
	world.WriteProject();
	world.Open();
	world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 1u, 60000u });
	world.Tree.Vcs.Refuse("Delete", EVcsError::Failed, "cannot find the file specified");
	world.Tree.Vcs.SetDuringNextDelete([&world]
	{
		platform::RemoveFile(world.Tree.Abs("/Project/Дерево.png"));
		platform::RemoveFile(world.Tree.Abs("/Project/Дерево.png.meta"));
	});
	const AssetCommandOutcome_D outcome =
		world.Run(MakeCommand(AssetCommandKind_E::Delete, { OfPath("/Project/Дерево.png") }));
	EXPECT_EQ(outcome.State, AssetCommandState_E::Refused);
	EXPECT_EQ(
		outcome.Text,
		"Not deleted: Дерево.png: Recording changed files while they were being deleted: nothing was deleted; 2 files are "
		"gone");
	EXPECT_TRUE(ListUnfinishedOperations(*world.Registry->GetRepairs()).empty());
}

// An asset and its meta are two files and one thing to a person.
TEST(OpMessagesTest, AssetsAreCountedWhereOneIsNamed)
{
	FileWorld_T world("Лік");
	world.WriteProject();
	world.Open();
	(void)world.Run(MakeCommand(AssetCommandKind_E::Delete, { OfPath(kFrom) }));
	const std::filesystem::path undo = world.Tree.Tree.ProjectDir() / "Local/Assets/Undo";
	std::error_code ec;
	for (const auto& entry : std::filesystem::recursive_directory_iterator(undo, ec))
	{
		if (entry.is_regular_file(ec))
		{
			platform::RemoveFile(entry.path());
		}
	}
	const AssetCommandOutcome_D refused = world.Commands->WaitFor(world.Commands->Undo());
	EXPECT_NE(refused.State, AssetCommandState_E::Applied);
	EXPECT_TRUE(refused.Text.Contains(" (and 2 more)")) << refused.Text.CStr();
	EXPECT_EQ(refused.Text.Find("more"), refused.Text.View().Find("more)")) << refused.Text.CStr();
}

// Then nothing waits for anybody, and what stopped it is all that there is to say.
TEST(OpMessagesTest, ACommandStoppedBeforeItsFirstFileSaysOnlyWhatStoppedIt)
{
	FileWorld_T world("Рано");
	world.WriteProject();
	world.Open();
	world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 1u, 60000u });
	world.Tree.Vcs.SetBetweenMoves([&world] (size_t)
	{
		platform::RemoveFile(world.Tree.Abs("/Project/Дерево.png"));
		world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 2u, 60000u });
	});
	const AssetCommandOutcome_D outcome = world.Run(
		MakeCommand(AssetCommandKind_E::Move, { OfPath("/Project/Дерево.png", "/Project/Модель/Дерево.png") }));
	EXPECT_EQ(outcome.State, AssetCommandState_E::Refused);
	EXPECT_EQ(
		outcome.Text,
		"Not moved: Дерево.png: Recording changed files while they were being moved. 0 of 2 files are moved, 1 is gone");
	EXPECT_TRUE(ListUnfinishedOperations(*world.Registry->GetRepairs()).empty());
}

// A file that comes while an operation waits gets its meta once that is over, and nothing says any more that it cannot.
TEST(OpMessagesTest, WhatAnOperationThatWaitsHeldUpIsDoneWhenItIsOver)
{
	for (const AssetCommandKind_E kind : { AssetCommandKind_E::AbandonOperation, AssetCommandKind_E::RetryOperation })
	{
		SCOPED_TRACE(static_cast<int>(kind));
		FileWorld_T world(kind == AssetCommandKind_E::AbandonOperation ? "Кинуто" : "Далі");
		world.WriteProject();
		world.Open();
		TakeTheFirstAway(world);
		(void)world.Run(MakeCommand(AssetCommandKind_E::Move, { OfPath(kFrom, kTo) }));
		world.Tree.Vcs.SetBetweenMoves(nullptr);
		const std::filesystem::path meta = world.Tree.Abs("/Project/Нова.png.meta");
		world.Tree.Write("/Project/Нова.png", MakePngText(7u));
		const auto isHeldUp = [&world]
		{
			return std::ranges::any_of(
				world.GetProblems(),
				[] (const FString& Problem) { return Problem.Contains("has to be finished or abandoned first"); });
		};
		const FString come[] = { FString("/Project/Нова.png") };
		ASSERT_TRUE(world.Registry->ScanPathsSynchronous(come, 60.0));
		world.Settle();
		world.Settle();   // what was refused in one run is said by the next
		EXPECT_TRUE(isHeldUp());
		EXPECT_FALSE(platform::Stat(meta).has_value());

		// The list has one row for it all: the operation's own, which names who waits.
		const std::shared_ptr<const CRegistryView> view = world.Registry->Acquire();
		const auto list = [&world, &view]
		{
			return ListAssetProblems(*view, MakeProblemListOptions(*world.Registry, nullptr, nullptr));
		};
		EXPECT_TRUE(std::ranges::none_of(
			list(), [] (const SProblemEntry& Entry) { return Entry.Problem.Subject.Contains("Нова.png"); }));
		const CAssetRepairs& repairs = *world.Registry->GetRepairs();
		const std::vector<SProblemEntry> operations = ListUnfinishedOperations(repairs, view.get());
		const std::vector<SProblemEntry> plain = ListUnfinishedOperations(repairs);
		ASSERT_EQ(operations.size(), 1u);
		ASSERT_EQ(plain.size(), 1u);
		EXPECT_EQ(
			operations[0].Problem.Message,
			plain[0].Problem.Message
				+ ". 2 files get their .meta or their repair when it is over: Rifle.frt, Нова.png");
		const AssetCommandOutcome_D second =
			world.Run(MakeCommand(AssetCommandKind_E::Move, { OfPath("/Project/Дерево.png", "/Project/Дуб.png") }));
		EXPECT_TRUE(second.Text.View().StartsWith(
			"Not renamed: Дерево.png: the move of /Project/Зброя to /Project/Каміння (6 files) has to be finished or "
			"abandoned first: "))
			<< second.Text.CStr();

		EXPECT_EQ(world.Run(MakeCommand(kind, { OfPath("/Project") })).State, AssetCommandState_E::Applied);
		world.Settle();
		world.Settle();
		EXPECT_TRUE(platform::Stat(meta).has_value());
		EXPECT_FALSE(isHeldUp());
	}
}

// Whoever ends an operation has no other way to learn what became of its files.
TEST(OpMessagesTest, AnEndedOperationSaysWhatBecameOfItsFiles)
{
	for (const bool bLooked : { false, true })
	{
		SCOPED_TRACE(bLooked ? "deleted since it had looked for all of them" : "gone when its process had ended");
		FileWorld_T world(bLooked ? "Видалено" : "Зникло");
		world.WriteProject();
		if (bLooked)
		{
			world.Open();
			TakeTheFirstAway(world);
			(void)world.Run(MakeCommand(AssetCommandKind_E::Move, { OfPath(kFrom, kTo) }));
			world.Tree.Vcs.SetBetweenMoves(nullptr);
		}
		else
		{
			world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 1u, 60000u });
			LeaveARenameUnfinished(world);
		}
		const std::filesystem::path taken = GetMoves(world).front().Files[1].ToPath();
		const FString name = FString::FromPath(taken.filename());
		ASSERT_TRUE(platform::RemoveFile(taken));
		if (!bLooked)
		{
			world.Open();
		}
		const AssetCommandOutcome_D ended =
			world.Run(MakeCommand(AssetCommandKind_E::AbandonOperation, { OfPath("/Project") }));
		EXPECT_EQ(ended.State, AssetCommandState_E::Applied) << FileWorld_T::Describe(ended).CStr();
		FString folder;
		platform::EnumerateDirectory(
			world.Tree.Tree.ProjectDir() / "Local/Assets/Undo", [&folder] (const platform::SDirectoryEntry& Entry)
		{
			folder = FString::Format("Local/Assets/Undo/{}", Entry.Name);
			return true;
		});
		EXPECT_EQ(
			ended.Text,
			bLooked
				? FString::Format(
					"Ended: Rename Зброя to Каміння (6 files). 2 files are missing, 2 were not moved, 1 was not written. 1 file as "
					"it was before is nowhere but in '{}', 1 .meta is in the Recycle Bin, because its file is gone. 1 file was put "
					"back.",
					folder)
				: FString("Ended: Rename Зброя to Каміння (6 files). 2 files were not moved. 2 files were put back."))
			<< "one that was gone, and a meta that is beside its file again";
		const auto tells = [&ended] (FStringView Text)
		{
			return std::ranges::any_of(
				ended.Problems, [&Text] (const SDiagnostic& One) { return One.Message.Contains(Text); });
		};
		EXPECT_EQ(tells("as it was before is nowhere but in 'Local/Assets/Undo/"), bLooked)
			<< FileWorld_T::Describe(ended).CStr();
		EXPECT_EQ(tells(".meta' is in the Recycle Bin, because its file is gone"), bLooked)
			<< FileWorld_T::Describe(ended).CStr();
		EXPECT_EQ(platform::Stat(taken).has_value(), !bLooked);
		const FString gone = FString::Format("'{}/{}' is gone", kTo, name);
		EXPECT_EQ(std::ranges::count(ended.Problems, gone, &SDiagnostic::Message), bLooked ? 1 : 0)
			<< FileWorld_T::Describe(ended).CStr();
		EXPECT_FALSE(std::ranges::any_of(ended.Problems, [&name] (const SDiagnostic& Problem)
		{
			return Problem.Message.Contains(FString::Format("{}' was not moved", name));
		})) << FileWorld_T::Describe(ended).CStr();
	}
}

// "Finished the operation in /Project." says neither which one that was nor that a part of its files is not there.
TEST(OpMessagesTest, WhoeverEndsAnOperationReadsWhichOneItWasAndWhatIsNotAsItWanted)
{
	enum class Kind_E
	{
		Import,         // and somebody deletes a file that it had copied
		ImportOfGone,   // the same, with that file's source
		Rename,         // and a command puts a file back that had moved, beside the moved one
		Delete          // and a command puts a file back that had been deleted
	};
	const struct
	{
		Kind_E Kind;
		FStringView Ended;   // a warning
		FStringView Finished;
		bool bWarns;   // of Finished
	} cases[] = {
		{
			Kind_E::Import,
			"Ended: Import 3 files into Bulk. 3 files are missing. 3 .meta files are in the Recycle Bin, because their files are "
			"gone.",
			"Finished: Import 3 files into Bulk.",
			false
		},
		{
			Kind_E::ImportOfGone,
			"Ended: Import 3 files into Bulk. 3 files are missing. 3 .meta files are in the Recycle Bin, because their files are "
			"gone.",
			"Finished: Import 3 files into Bulk. 1 file is missing.", true
		},
		{
			Kind_E::Rename,
			"Ended: Rename Зброя to Каміння (6 files). 1 file is both at its old place and at its new one, 2 were not moved. "
			"1 file was put back.",
			"Finished: Rename Зброя to Каміння (6 files). 1 file is both at its old place and at its new one.", true
		},
		{
			Kind_E::Delete, "Ended: Delete 3 assets (6 files). 5 files were not deleted.",
			"Finished: Delete 3 assets (6 files).", false
		},
	};
	for (const auto& one : cases)
	{
		for (const bool bRetry : { false, true })
		{
			SCOPED_TRACE(FString::Format("case {}, retry {}", static_cast<int>(one.Kind), bRetry).CStr());
			FileWorld_T world(FString::Format("Скінчено {} {}", static_cast<int>(one.Kind), bRetry));
			world.WriteProject();
			std::vector<SAssetOpStep> steps;
			std::vector<FString> sources;
			if (one.Kind == Kind_E::Rename)
			{
				LeaveARenameUnfinished(world);
				const std::filesystem::path moved = GetMoves(world).front().Files[1].ToPath();
				ASSERT_TRUE(platform::MakeFolder(world.Tree.Abs(kFrom)));
				ASSERT_TRUE(platform::WriteFileAtomic(
					world.Tree.Abs(kFrom) / moved.filename(), platform::ReadFileText(moved).value_or(FString())));
			}
			else if (one.Kind == Kind_E::Delete)
			{
				for (const auto& [path, bytes] : world.Capture())
				{
					if (path.View().StartsWith(kFrom) && !path.View().EndsWith('/'))
					{
						steps.push_back(FileStep(EAssetOpStep::Trash, path, bytes));
					}
				}
			}
			else
			{
				steps.push_back(PathStep(EAssetOpStep::MakeFolder, "/Project/Bulk"));
				for (uint8 file = 0u; file < 3u; ++file)
				{
					const FString to = FString::Format("/Project/Bulk/{}.png", file);
					const FString text = MakePngText(static_cast<uint8>(30u + file));
					sources.push_back(world.WriteOutside(FString::Format("{}.png", file), text));
					steps.push_back(WriteStep(GetMetaPath(to), MakeMetaText(SGuid::NewRandom())));
					steps.push_back(CopyStep(sources.back(), to, text));
				}
			}
			if (!steps.empty())
			{
				// The folder, the three metas and one file of an import; two files of a deletion.
				SAssetOp op = MakeOp(std::move(steps));
				op.Verb = one.Kind == Kind_E::Delete ? "delete" : "import";
				const FString first = op.Steps.front().Path;
				const FString bytes = one.Kind == Kind_E::Delete ? world.Tree.Read(first) : FString();
				const std::unique_ptr<CAssetWriter> writer = world.Tree.MakeWriter(true, &world.Tree.Vcs);
				writer->SetStopAfterStepForTest(one.Kind == Kind_E::Delete ? 2u : 5u);
				SAssetWriteReport report;
				EXPECT_NE(writer->Run(op, report).Error, EVcsError::None);
				ASSERT_TRUE(report.bLeftUnfinished);
				if (one.Kind == Kind_E::Delete)
				{
					world.Tree.Write(first, bytes);
				}
				else
				{
					ASSERT_TRUE(platform::RemoveFile(world.Tree.Abs("/Project/Bulk/0.png")));
				}
				if (one.Kind == Kind_E::ImportOfGone)
				{
					ASSERT_TRUE(platform::RemoveFile(sources.front().ToPath()));
				}
			}
			world.Open();
			ASSERT_EQ(ListUnfinishedOperations(*world.Registry->GetRepairs()).size(), 1u) << "it waits for a person";
			const AssetCommandOutcome_D outcome = world.Run(MakeCommand(
				bRetry ? AssetCommandKind_E::RetryOperation : AssetCommandKind_E::AbandonOperation,
				{ OfPath("/Project") }));
			EXPECT_EQ(outcome.State, AssetCommandState_E::Applied) << FileWorld_T::Describe(outcome).CStr();
			EXPECT_EQ(outcome.Text, bRetry ? one.Finished : one.Ended);
			const AssetCommandStatus_D status = world.Commands->GetStatus();
			EXPECT_EQ(status.Text, outcome.Text);
			EXPECT_EQ(status.bWarns, !bRetry || one.bWarns);
			EXPECT_FALSE(status.bRefused);
		}
	}
}

// What a stash holds would be left out by a retry, and come back beside the moved files with the next pop.
TEST(OpMessagesTest, WhoRetriesIsSentToTheStashFirstAndToldWhatWasLeft)
{
	FileWorld_T world("Схованка");
	world.WriteProject();
	world.Open();
	TakeTheFirstAway(world);
	FString taken;
	FString bytes;
	world.Tree.Vcs.SetBetweenMoves([&] (size_t File)
	{
		if (File == 3u)
		{
			taken = GetMoves(world).front().Files[1];
			bytes = platform::ReadFileText(taken.ToPath()).value_or(FString());
			platform::RemoveFile(taken.ToPath());
			world.Tree.Vcs.SetPutAway({ &taken, 1u });
			world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 2u, 60000u });
		}
	});
	const AssetCommandOutcome_D moved = world.Run(MakeCommand(AssetCommandKind_E::Move, { OfPath(kFrom, kTo) }));
	world.Tree.Vcs.SetBetweenMoves(nullptr);
	EXPECT_EQ(
		moved.Text,
		"Recording changed files while they were being moved. 2 of 6 files are in Каміння, 1 is in Recording's stash. Take "
		"the files out of the stash first (git stash pop). \"Retry\" in the Asset problems panel goes on with what is there "
		"now, \"Abandon\" ends it where it stands and puts back files that got lost on the way");
	const std::vector<SProblemEntry> lines = ListUnfinishedOperations(*world.Registry->GetRepairs());
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_TRUE(lines[0].Problem.Message.Contains(
		"Recording changed files while they were being moved. When it was looked at last, files of it were in Recording's "
		"stash. Take the files out of the stash first (git stash pop). \"Retry\" looks again and goes on"))
		<< lines[0].Problem.Message.CStr();

	const AssetCommandOutcome_D refused =
		world.Run(MakeCommand(AssetCommandKind_E::RetryOperation, { OfPath("/Project") }));
	EXPECT_EQ(refused.State, AssetCommandState_E::NotApplied);
	EXPECT_EQ(
		refused.Text,
		"1 of 6 files is in Recording's stash: take it out first (git stash pop), then retry. \"Retry\" in the Asset "
		"problems panel goes on with what is there now, \"Abandon\" ends it where it stands and puts back files that got "
		"lost on the way");
	EXPECT_EQ(CountFilesIn(world, kTo), 2u);
	EXPECT_EQ(CountFilesIn(world, kFrom), 3u);

	// It is out again, and meanwhile somebody has deleted a file that had not moved yet.
	ASSERT_TRUE(platform::WriteFileAtomic(taken.ToPath(), bytes));
	world.Tree.Vcs.SetPutAway({});
	FString deleted;
	for (const auto& [path, content] : world.Capture())
	{
		if (path.View().StartsWith(kFrom) && !path.View().EndsWith('/'))
		{
			deleted = path;
		}
	}
	ASSERT_TRUE(platform::RemoveFile(world.Tree.Abs(deleted)));
	const AssetCommandOutcome_D retried =
		world.Run(MakeCommand(AssetCommandKind_E::RetryOperation, { OfPath("/Project") }));
	EXPECT_EQ(retried.State, AssetCommandState_E::Applied) << FileWorld_T::Describe(retried).CStr();
	// It was a meta, whose file is there: that has it again, and nothing is left to tell.
	EXPECT_TRUE(deleted.EndsWith(".meta")) << deleted.CStr();
	EXPECT_EQ(retried.Text, "Finished: Rename Зброя to Каміння (6 files).");
	EXPECT_TRUE(retried.Problems.empty()) << FileWorld_T::Describe(retried).CStr();
	EXPECT_EQ(CountFilesIn(world, kTo), 6u);
}

// What git had done is long over then, and the person has to do something else.
TEST(OpMessagesTest, ARetryThatFailsForAnotherReasonSaysThatOneFromThenOn)
{
	FileWorld_T world("Інша причина");
	world.WriteProject();
	world.Open();
	TakeTheFirstAway(world);
	(void)world.Run(MakeCommand(AssetCommandKind_E::Move, { OfPath(kFrom, kTo) }));
	world.Tree.Vcs.SetBetweenMoves(nullptr);
	FString open;
	for (const auto& [path, bytes] : world.Capture())
	{
		if (path.View().StartsWith(kFrom) && !path.View().EndsWith('/'))
		{
			open = path;
		}
	}
	const HANDLE holder = CreateFileW(
		world.Tree.Abs(open).c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);
	const AssetCommandOutcome_D retried =
		world.Run(MakeCommand(AssetCommandKind_E::RetryOperation, { OfPath("/Project") }));
	CloseHandle(holder);
	EXPECT_EQ(retried.State, AssetCommandState_E::NotApplied);
	const FString why = FString::Format("another program has '{}' open", open);
	EXPECT_EQ(
		retried.Text,
		why + ". 3 of 6 files are in Каміння. \"Retry\" in the Asset problems panel goes on with what is there now, \"Abandon\" ends it where it "
			"stands and puts back files that got lost on the way");
	std::vector<SProblemEntry> lines = ListUnfinishedOperations(*world.Registry->GetRepairs());
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_EQ(
		lines[0].Problem.Message,
		FString::Format(
			"A move could not go on. The move of /Project/Зброя to /Project/Каміння (6 files) is not finished: {}. \"Retry\" "
			"goes on with what is there now, \"Abandon\" ends it where it stands and puts back files that got lost on the "
			"way",
			why));
	EXPECT_EQ(
		world.Run(MakeCommand(AssetCommandKind_E::RetryOperation, { OfPath("/Project") })).State,
		AssetCommandState_E::Applied);
	EXPECT_EQ(CountFilesIn(world, kTo), 6u);
	lines = ListUnfinishedOperations(*world.Registry->GetRepairs());
	EXPECT_TRUE(lines.empty());
}

TEST(OpMessagesTest, ARetryThatIsStoppedAgainSaysTheSame)
{
	FileWorld_T world("Знову");
	world.WriteProject();
	world.Open();
	TakeTheFirstAway(world);
	(void)world.Run(MakeCommand(AssetCommandKind_E::Move, { OfPath(kFrom, kTo) }));
	world.Tree.Vcs.ClearCalls();
	world.Tree.Vcs.SetBetweenMoves([&world] (size_t File)
	{
		if (File == 1u)
		{
			platform::RemoveFile(GetMoves(world).front().Files[1].ToPath());
			world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 3u, 60000u });
		}
	});
	const AssetCommandOutcome_D retried =
		world.Run(MakeCommand(AssetCommandKind_E::RetryOperation, { OfPath("/Project") }));
	EXPECT_EQ(retried.State, AssetCommandState_E::NotApplied);
	EXPECT_EQ(
		retried.Text,
		"Recording changed files while they were being moved. 4 of 6 files are in Каміння, 1 that Recording had removed was "
		"put back. \"Retry\" in the Asset problems panel goes on with what is there now, \"Abandon\" ends it where it "
		"stands and puts back files that got lost on the way");
}

// Whoever closes the editor has waited for git before it, or does not want to.
TEST(OpMessagesTest, ClosingTheEditorDoesNotWaitForGit)
{
	FileWorld_T world("Зачиняють");
	world.WriteProject();
	world.Open();
	std::atomic<bool> bWaits = false;
	world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 1u, 60000u });
	world.Tree.Vcs.SetBetweenMoves([&] (size_t File)
	{
		if (File == 3u)
		{
			world.Tree.Vcs.SetLook({ VcsActivity_E::Rewriting, 2u, 0u });
			bWaits = true;
		}
	});
	const uint64 ticket = world.Commands->Submit(MakeCommand(AssetCommandKind_E::Move, { OfPath(kFrom, kTo) }));
	EXPECT_TRUE(test::WaitUntil([&]
	{
		world.Pool.PumpCompletions();
		world.Registry->Pump();
		world.Commands->Pump();
		return bWaits.load();
	}, std::chrono::seconds(30)));
	const auto began = std::chrono::steady_clock::now();
	world.Commands->Quiesce();
	EXPECT_LT(std::chrono::steady_clock::now() - began, std::chrono::seconds(FRT_BUILD_DEBUG ? 4 : 1));
	EXPECT_EQ(world.Commands->GetOutcome(ticket).State, AssetCommandState_E::NotApplied);
	world.Close();
	EXPECT_EQ(CountFilesIn(world, kTo), 3u);

	// It was interrupted, no more: nobody has to decide anything.
	world.Tree.Vcs.SetBetweenMoves(nullptr);
	world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 3u, 60000u });
	world.Open();
	EXPECT_EQ(CountFilesIn(world, kTo), 6u);
	EXPECT_EQ(world.Commands->GetStatus().Text, "Finished what was interrupted: Rename Зброя to Каміння (6 files).");
}

// The editor was gone when the stash took the files. The row says from the start on where they are.
TEST(OpMessagesTest, AStartNamesTheStashThatTookTheFiles)
{
	FileWorld_T world("Після стешу");
	world.WriteProject();
	world.Open();
	LeaveARenameUnfinished(world);
	world.Close();
	std::vector<FString> taken;
	for (const auto& [path, bytes] : world.Capture())
	{
		if (path.View().StartsWith(kTo) && !path.View().EndsWith('/'))
		{
			taken.push_back(FString::FromPath(world.Tree.Abs(path)));
			platform::RemoveFile(world.Tree.Abs(path));
		}
	}
	ASSERT_EQ(taken.size(), 3u);
	world.Tree.Vcs.SetPutAway(taken);
	world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 7u, 60000u });
	world.Open();
	const std::vector<SProblemEntry> lines = ListUnfinishedOperations(*world.Registry->GetRepairs());
	ASSERT_EQ(lines.size(), 1u);
	EXPECT_EQ(
		lines[0].Problem.Message,
		"Files of a move are gone. The move of /Project/Зброя to /Project/Каміння (6 files) is not finished: files that it "
		"had moved are gone. When it was looked at last, files of it were in Recording's stash. Take the files out of the "
		"stash first (git stash pop). \"Retry\" looks again and goes on with what is there now, \"Abandon\" ends it where it "
		"stands and puts back files that got lost on the way");
}
#endif
