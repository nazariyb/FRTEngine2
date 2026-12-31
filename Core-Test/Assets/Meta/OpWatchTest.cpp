// An operation of the asset writer while a command of the version control system rewrites the same tree (AssetWriter.h,
// "Beside a version control system"), one order of events a test: a provider that a test tells what its system does and when.
// OpBesideGitTest.cpp has the same with the real git, which does what it does.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "AssetWriterTestUtils.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Meta/OpUndo.h"
#include "Assets/Vcs/NoneVcsProvider.h"
#include "Containers/String.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"

#include <Windows.h>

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
constexpr uint32 kFiles = 8u;

FString GetText (uint32 File)
{
	return FString::Format("вміст {}", File);
}

FString GetOlderText (uint32 File)
{
	return FString::Format("старе {}", File);
}

FString GetPath (FStringView Folder, uint32 File)
{
	return FString::Format("/Project/{}/{}.txt", Folder, File);
}


// A file that another program has open: it can be read, unless Share says otherwise, but neither moved nor deleted. With text:
// written into, and closed.
class HeldFile_T
{
public:
	explicit HeldFile_T (
		const std::filesystem::path& Path,
		std::optional<FStringView> Text = std::nullopt,
		DWORD Share = FILE_SHARE_READ)
	{
		// A virus scanner can have a file that was just written open for a moment, and refuses whoever shares less than that.
		const auto last = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (true)
		{
			Handle = CreateFileW(
				Path.c_str(), Text.has_value() ? GENERIC_WRITE : GENERIC_READ, Share, nullptr,
				Text.has_value() ? TRUNCATE_EXISTING : OPEN_EXISTING, 0u, nullptr);
			if (Handle != INVALID_HANDLE_VALUE || GetLastError() != ERROR_SHARING_VIOLATION
				|| std::chrono::steady_clock::now() >= last)
			{
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		EXPECT_NE(Handle, INVALID_HANDLE_VALUE);
		DWORD written = 0u;
		if (Text.has_value())
		{
			EXPECT_TRUE(WriteFile(Handle, Text->AsBytes().data(), Text->Len(), &written, nullptr));
		}
	}

	~HeldFile_T () { CloseHandle(Handle); }

	HeldFile_T (const HeldFile_T&) = delete;
	HeldFile_T& operator= (const HeldFile_T&) = delete;

private:
	HANDLE Handle = INVALID_HANDLE_VALUE;
};


/**
 * Moves files as a mount without version control does, and has besides a system whose commands a test plays: Begin and End
 * are a command's first and last write, OnFile is called between the files of a batch, OnLook at every look, on whichever
 * thread that is (the writer's). A command that takes files away says with PutAway which of them it has.
 */
class PlayedProvider_T final : public IVcsProvider
{
public:
	virtual bool Detect (const FString&) override { return true; }
	virtual bool IsBusy () const override { return false; }

	virtual SVcsResult CheckOut (std::span<const FString>) override
	{
		if (OnCheckOut)
		{
			OnCheckOut();
		}
		return {};
	}

	virtual SVcsResult Add (std::span<const FString>) override { return {}; }
	virtual SVcsResult GetCommittedFacts (std::span<const FString>, std::vector<bool>&) override { return {}; }

	virtual SVcsResult StatusOf (std::span<const FString> Files, std::vector<SVcsStatus>& Out) override
	{
		Out.clear();
		for (const FString& file : Files)
		{
			Out.push_back({ Committed.contains(file) ? EVcsState::Clean : EVcsState::Modified });
		}
		return {};
	}

	virtual SVcsResult GetStaged (std::vector<FString>&) override { return {}; }
	virtual FStringView GetName () const override { return "Git"; }

	virtual SVcsResult Move (std::span<const SVcsMove> Moves) override { return Plain.Move(Moves); }

	// Into a folder of the test's, never the Recycle Bin.
	virtual SVcsResult Delete (std::span<const FString> Files) override
	{
		for (const FString& file : Files)
		{
			const std::filesystem::path to = Bin / FString::Format("{}", ++Binned).ToPath();
			if (!platform::MoveFileNoReplace(file.ToPath(), to))
			{
				return { EVcsError::Failed, "the test's bin does not take it" };
			}
		}
		return {};
	}

	virtual SVcsResult MoveWatched (std::span<const SVcsMove> Moves, VcsWatch_I& Watch) override
	{
		Between_T between(*this, Watch);
		return Plain.MoveWatched(Moves, between);
	}

	virtual SVcsResult DeleteWatched (std::span<const FString> Files, VcsWatch_I& Watch) override
	{
		Between_T between(*this, Watch);
		for (size_t file = 0u; file < Files.size(); ++file)
		{
			if (!between.BeforeFile(file))
			{
				return { EVcsError::Busy, FString() };
			}
			if (SVcsResult result = Delete(Files.subspan(file, 1u)); result.Error != EVcsError::None)
			{
				return result;
			}
			between.AfterFile(file);
		}
		return {};
	}

	virtual VcsLook_D Look () const override
	{
		if (std::function<void()> look = std::exchange(OnLook, nullptr); look)
		{
			look();
			OnLook = OnLook ? std::move(OnLook) : std::move(look);   // it may have set another one
		}
		if (PollEveryMs != 0u && Activity != VcsActivity_E::Rewriting)
		{
			const bool bLocked = Activity == VcsActivity_E::Locked;
			if (Clock_T::now() - WrittenAt >= std::chrono::milliseconds(bLocked ? 10u : PollEveryMs))
			{
				Write(bLocked ? VcsActivity_E::Quiet : VcsActivity_E::Locked);
			}
		}
		const auto quiet = std::chrono::duration_cast<std::chrono::milliseconds>(Clock_T::now() - WrittenAt);
		return { Activity, Stamp, static_cast<uint32>(quiet.count()) };
	}

	virtual uint32 GetPatienceMs () const override { return PatienceMs; }

	virtual FString FindLockFile () const override
	{
		return Activity == VcsActivity_E::Locked ? FString("P:/x/.git/index.lock") : FString();
	}

	virtual SVcsResult FindPutAway (
		std::span<const VcsMissing_D> Files,
		std::chrono::system_clock::time_point,
		std::vector<bool>& Out,
		const std::function<bool()>& ShouldStop) override
	{
		if (OnAsk)
		{
			OnAsk(ShouldStop);
		}
		if (OnFiles)
		{
			OnFiles(Files);
		}
		Out.clear();
		for (const VcsMissing_D& file : Files)
		{
			Out.push_back(PutAway.contains(file.File));
		}
		return {};
	}

	void Write (VcsActivity_E Now) const
	{
		++Stamp;
		WrittenAt = Clock_T::now();
		Activity = Now;
	}

	// A command that is seen for a number of looks, and does its work by the last one.
	void Play (VcsActivity_E As, uint32 Looks, std::function<void()> Work) const
	{
		Write(As);
		OnLook = [this, Looks, work = std::move(Work), seen = 0u] () mutable
		{
			if (seen++ == Looks)
			{
				work();
				Write(VcsActivity_E::Quiet);
			}
		};
	}

	using Clock_T = std::chrono::steady_clock;

	std::filesystem::path Bin;
	std::function<void(size_t)> OnFile;                                   // before the file with this number in its batch
	std::function<void(size_t)> OnReady;                                  // the same, once the writer has looked and lets it go
	std::function<void(const std::function<bool()>& ShouldStop)> OnAsk;   // when somebody asks what was put away
	std::function<void(std::span<const VcsMissing_D>)> OnFiles;           // the same, with the files that he asks about
	std::function<void()> OnCheckOut;
	std::set<FString> PutAway;     // absolute
	std::set<FString> Committed;   // the same, of files that are as the last commit has them
	uint32 PatienceMs = 20000u;
	// Not 0: beside all that a program asks the system for its status again and again, so often after the last answer.
	uint32 PollEveryMs = 0u;

	mutable std::function<void()> OnLook;
	mutable VcsActivity_E Activity = VcsActivity_E::Quiet;
	mutable uint64 Stamp = 1u;
	mutable Clock_T::time_point WrittenAt = Clock_T::now() - std::chrono::hours(1);

private:
	class Between_T final : public VcsWatch_I
	{
	public:
		Between_T (PlayedProvider_T& InProvider, VcsWatch_I& InWatch)
			: Provider(InProvider)
			, Watch(InWatch)
		{}

		virtual bool BeforeFile (size_t File) override
		{
			if (Provider.OnFile)
			{
				Provider.OnFile(File);
			}
			const bool bGo = Watch.BeforeFile(File);
			if (bGo && Provider.OnReady)
			{
				Provider.OnReady(File);
			}
			return bGo;
		}

		virtual void AfterFile (size_t File) override { Watch.AfterFile(File); }
		virtual VcsFailure_E OnFailure (size_t File) override { return Watch.OnFailure(File); }
		virtual void AfterBack (size_t File) override { Watch.AfterBack(File); }

	private:
		PlayedProvider_T& Provider;
		VcsWatch_I& Watch;
	};


	CNoneVcsProvider Plain;
	uint32 Binned = 0u;
};


// kFiles files in /Project/Bulk, a writer with the provider, and what every test asks of the end.
class OpWatchTest_T : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		const FString name = FString(::testing::UnitTest::GetInstance()->current_test_info()->name());
		Tree = std::make_unique<CWriterTree>(FString::Format("Поруч {}", name));
		Provider.Bin = Tree->Tree.ProjectDir() / "Кошик";
		ASSERT_TRUE(platform::MakeFolder(Provider.Bin));
		ASSERT_TRUE(platform::MakeFolder(Tree->Abs("/Project/Bulk")));
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			Tree->Write(GetPath("Bulk", file), GetText(file));
		}
		Tree->Writer = Tree->MakeWriter(true, &Provider);
	}

	[[nodiscard]] static SAssetOp MakeMoves ()
	{
		std::vector<SAssetOpStep> steps;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			steps.push_back(FileStep(EAssetOpStep::Move, GetPath("Bulk", file), GetText(file), GetPath("BulkA", file)));
		}
		return MakeOp(std::move(steps));
	}

	void Take (FStringView Folder, uint32 File, bool bPutsAway)
	{
		const std::filesystem::path path = Tree->Abs(GetPath(Folder, File));
		if (bPutsAway && platform::Stat(path).has_value())
		{
			Provider.PutAway.insert(FString::FromPath(path));
		}
		platform::RemoveFile(path);
	}

	// What `git stash -u` does that listed the files when the first Listed ones were at their new places: it stores what it
	// listed, and takes away what is there by then.
	void Stash (uint32 Listed)
	{
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			Take("BulkA", file, file < Listed);
			Take("Bulk", file, true);
		}
	}

	// What the VCS does that has an older state of the file: it is at the old place now, and nothing is at the new one.
	void PutOlderBack (uint32 File)
	{
		Take("BulkA", File, false);
		platform::RemoveFile(Tree->Abs(GetPath("Bulk", File)));
		Tree->Write(GetPath("Bulk", File), GetOlderText(File));
		Provider.Committed.insert(FString::FromPath(Tree->Abs(GetPath("Bulk", File))));
	}

	// "N" for a file at its new place with its bytes, "O" at its old one, "-" nowhere, "2" at both.
	[[nodiscard]] FString Where () const
	{
		FString out;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			const bool bOld = Tree->Read(GetPath("Bulk", file)) == GetText(file);
			const bool bNew = Tree->Read(GetPath("BulkA", file)) == GetText(file);
			out += bOld && bNew ? FStringView("2")
				: bNew ? FStringView("N")
				: bOld ? FStringView("O")
				: FStringView("-");
		}
		return out;
	}

	SVcsResult Run (const SAssetOp& Op) { return Tree->Writer->Run(Op, Report); }

	// All files at their old place, and a system that has written nothing for long.
	void SetBack ()
	{
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			Take("BulkA", file, false);
			Tree->Write(GetPath("Bulk", file), GetText(file));
		}
		Provider.OnFile = nullptr;
		Provider.OnReady = nullptr;
		Provider.OnLook = nullptr;
		Provider.OnAsk = nullptr;
		Provider.OnFiles = nullptr;
		Provider.OnCheckOut = nullptr;
		Provider.PutAway.clear();
		Provider.Committed.clear();
		Provider.Write(VcsActivity_E::Quiet);
		Provider.WrittenAt = PlayedProvider_T::Clock_T::now() - std::chrono::hours(1);
	}

	// Moves the files, whose seventh another program opens when its turn comes: what has moved goes back.
	SVcsResult RunWithTheSeventhHeld ()
	{
		std::optional<HeldFile_T> held;
		Provider.OnFile = [&] (size_t File)
		{
			if (File == 6u && !held.has_value())
			{
				held.emplace(Tree->Abs(GetPath("Bulk", 6u)));
			}
		};
		const SVcsResult result = Run(MakeMoves());
		Provider.OnFile = nullptr;
		return result;
	}

	[[nodiscard]] std::filesystem::path GetFolder (const SAssetOp& Op) const
	{
		return GetUndoFolder(Tree->Tree.ProjectDir(), Op.Id);
	}

	// An import of two files into a folder that was there, with a file of its own and a changed one, and a last step.
	[[nodiscard]] static SAssetOp MakeImport ()
	{
		return MakeOp({
			WriteStep(GetPath("Склад", 0u) + ".meta", "мета 0"), WriteStep(GetPath("Склад", 1u) + ".meta", "мета 1"),
			CopyStep(GetPath("Bulk", 0u), GetPath("Склад", 0u), GetText(0u)),
			CopyStep(GetPath("Bulk", 1u), GetPath("Склад", 1u), GetText(1u)),
			WriteStep("/Project/Склад/n.txt", "новий"),
			RewriteStep("/Project/Склад/a.txt", "нове", "старе"), WriteStep("/Project/z.txt", "останній")
		});
	}

	static constexpr uint32 kImported = 6u;   // the steps of MakeImport before its last one

	// The folder as it is before the import, all files at their old place, and a new process.
	void PrepareImport ()
	{
		SetBack();
		platform::RemoveTree(Tree->Abs("/Project/Склад"));
		platform::RemoveFile(Tree->Abs("/Project/z.txt"));
		EXPECT_TRUE(platform::MakeFolder(Tree->Abs("/Project/Склад")));
		Tree->Write("/Project/Склад/a.txt", "старе");
		Tree->Writer = Tree->MakeWriter(true, &Provider);
	}

	// How many of the files that the import makes in the folder are there as it made them.
	[[nodiscard]] uint32 CountImported () const
	{
		uint32 count = 0u;
		for (uint32 file = 0u; file < 2u; ++file)
		{
			count += Tree->Read(GetPath("Склад", file)) == GetText(file) ? 1u : 0u;
			count += Tree->Read(GetPath("Склад", file) + ".meta") == FString::Format("мета {}", file) ? 1u : 0u;
		}
		count += Tree->Read("/Project/Склад/n.txt") == "новий" ? 1u : 0u;
		return count + (Tree->Read("/Project/Склад/a.txt") == "нове" ? 1u : 0u);
	}

	std::unique_ptr<CWriterTree> Tree;
	PlayedProvider_T Provider;
	SAssetWriteReport Report;
};


// An asset with its meta, which a move takes along and writes anew afterwards, as a rename that leaves an alias does.
class OpWatchPairTest_T : public OpWatchTest_T
{
protected:
	static constexpr FStringLiteral kFile = "/Project/Bulk/Бочка.png";
	static constexpr FStringLiteral kMeta = "/Project/Bulk/Бочка.png.meta";
	static constexpr FStringLiteral kNewFile = "/Project/BulkA/Діжка.png";
	static constexpr FStringLiteral kNewMeta = "/Project/BulkA/Діжка.png.meta";
	static constexpr FStringLiteral kPicture = "картинка";
	static constexpr FStringLiteral kOldText = "guid: 1";
	static constexpr FStringLiteral kNewText = "guid: 1, aliases";

	// Both at their old place, and a new process.
	void SetPairBack ()
	{
		for (const FStringView path :
			{ FStringView(kFile), FStringView(kMeta), FStringView(kNewFile), FStringView(kNewMeta) })
		{
			platform::RemoveFile(Tree->Abs(path));
		}
		SetBack();
		Tree->Write(kFile, kPicture);
		Tree->Write(kMeta, kOldText);
		Tree->Writer = Tree->MakeWriter(true, &Provider);
	}

	[[nodiscard]] static SAssetOp MakePairMove ()
	{
		return MakeOp({
			FileStep(EAssetOpStep::Move, kFile, kPicture, kNewFile),
			FileStep(EAssetOpStep::Move, kMeta, kOldText, kNewMeta),
			RewriteStep(kNewMeta, kNewText, kOldText)
		});
	}

	// The process of Op ends before its step Step.
	void EndBefore (const SAssetOp& Op, uint32 Step)
	{
		Tree->Writer->SetStopAfterStepForTest(Step);
		EXPECT_NE(Run(Op).Error, EVcsError::None);
		Tree->Writer = Tree->MakeWriter(true, &Provider);
	}

	void Finish (bool bRetry, SAssetWriteReport& OutReport)
	{
		SOpJournalEntry left;
		FString error;
		EXPECT_TRUE(
			bRetry ? Tree->Writer->RollForward(OutReport, &error) : Tree->Writer->Abandon(left, OutReport, &error))
			<< error.CStr();
		EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
	}
};
}


TEST_F(OpWatchTest_T, ALockThatChangesNothingIsWaitedForWithoutAWord)
{
	bool bGone = false;
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 3u && !bGone)
		{
			Provider.Play(VcsActivity_E::Locked, 4u, [&] { bGone = true; });
		}
		else if (File == 4u)
		{
			EXPECT_TRUE(bGone) << "a file was moved while the lock was there";
		}
	};
	const SVcsResult result = Run(MakeMoves());
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_TRUE(bGone);
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
	EXPECT_FALSE(Report.bAsksPerson);
	EXPECT_EQ(Report.StepsRun, kFiles);
	EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
}

TEST_F(OpWatchTest_T, FilesThatWereTakenAwayStopTheOperationWhereItIs)
{
	// The command listed the files when three were moved, and the fourth went while it stored them.
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 4u)
		{
			Provider.Play(VcsActivity_E::Rewriting, 5u, [&] { Stash(3u); });
		}
	};
	const SAssetOp op = MakeMoves();
	const SVcsResult result = Run(op);
	EXPECT_NE(result.Error, EVcsError::None);
	EXPECT_STREQ(Where().CStr(), "---N----") << "the fourth is back, and what the command has stays with it";
	EXPECT_TRUE(Report.bLeftUnfinished);
	EXPECT_TRUE(Report.bAsksPerson);
	EXPECT_FALSE(Report.bRefusedByVcs);
	EXPECT_EQ(Report.StepsRun, 4u);
	EXPECT_EQ(
		Report.WhyUnfinished,
		"Git changed files while they were being moved. 1 of 8 files is in BulkA, 1 that Git had removed was put back, 7 are "
		"in Git's stash");
	EXPECT_EQ(Report.PutBack, std::vector<FString> { "/Project/BulkA/3.txt" });
	ASSERT_EQ(Report.PutAway.size(), 7u);
	EXPECT_TRUE(std::ranges::contains(Report.PutAway, FString("/Project/BulkA/0.txt")));
	EXPECT_TRUE(std::ranges::contains(Report.PutAway, FString("/Project/Bulk/7.txt"))) << "it had not moved yet";
	EXPECT_TRUE(Report.Gone.empty());

	// Nobody but a person goes on with it: no start, and no later operation.
	Provider.OnFile = nullptr;
	std::unique_ptr<CAssetWriter> restarted = Tree->MakeWriter(true, &Provider);
	SAssetWriteReport started;
	FString error;
	EXPECT_FALSE(restarted->FinishByItself(started, &error));
	EXPECT_TRUE(started.bAsksPerson);
	EXPECT_NE(error.Find("Git changed files"), FStringView::NotFound) << error.CStr();
	SAssetWriteReport later;
	EXPECT_NE(restarted->Run(MakeOp({ WriteStep("/Project/n.txt", "n") }), later).Error, EVcsError::None);
	EXPECT_TRUE(later.bAsksPerson);
	EXPECT_FALSE(Tree->Exists("/Project/n.txt"));
	EXPECT_STREQ(Where().CStr(), "---N----");

	// The command gives back what it had, each file where it was then: the person goes on.
	for (uint32 file = 0u; file < kFiles; ++file)
	{
		if (file != 3u)
		{
			Tree->Write(GetPath(file < 3u ? "BulkA" : "Bulk", file), GetText(file));
		}
	}
	SAssetWriteReport retried;
	EXPECT_TRUE(restarted->RollForward(retried, &error)) << error.CStr();
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
	EXPECT_FALSE(restarted->GetUnfinished().has_value());
}

TEST_F(OpWatchTest_T, AFileThatIsGoneAfterTheLastMoveIsPutBackAndTheOperationEnds)
{
	// The command listed the files before the operation, and takes away what has come since, once the last file has moved.
	Provider.WrittenAt = PlayedProvider_T::Clock_T::now();
	bool bPlayed = false;
	Provider.OnLook = [&]
	{
		if (!bPlayed && Where() == "NNNNNNNN")
		{
			bPlayed = true;
			Provider.Play(VcsActivity_E::Rewriting, 3u, [&] { Take("BulkA", 2u, false), Take("BulkA", 7u, false); });
		}
	};
	const SVcsResult result = Run(MakeMoves());
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_TRUE(bPlayed);
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
	EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
}

TEST_F(OpWatchTest_T, FilesBackAtTheirOldPlaceStayThere)
{
	// `git reset --hard`, a switch of branches.
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 5u)
		{
			Provider.Play(VcsActivity_E::Locked, 2u, [&]
			{
				for (uint32 file = 0u; file < 4u; ++file)
				{
					Take("BulkA", file, false);
					Tree->Write(GetPath("Bulk", file), GetText(file));
				}
			});
		}
	};
	const SAssetOp op = MakeMoves();
	EXPECT_NE(Run(op).Error, EVcsError::None);
	EXPECT_STREQ(Where().CStr(), "OOOONOOO") << "neither is anything moved back, nor is one there twice";
	EXPECT_TRUE(Report.bAsksPerson);

	SOpJournalEntry left;
	SAssetWriteReport abandoned;
	FString error;
	ASSERT_TRUE(Tree->Writer->Abandon(left, abandoned, &error)) << error.CStr();
	EXPECT_STREQ(Where().CStr(), "OOOONOOO");
	EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
}

TEST_F(OpWatchTest_T, WhatIsPutBackIsLookedForAgainWhileTheCommandGoesOn)
{
	uint32 taken = 0u;
	Provider.OnFile = [&] (size_t File)
	{
		if (File != 2u || taken > 0u)
		{
			return;
		}
		Provider.Write(VcsActivity_E::Rewriting);
		Provider.OnLook = [&, looks = 0u] () mutable
		{
			if (++looks > 3u && taken < 3u && Tree->Exists(GetPath("BulkA", 0u)))
			{
				++taken;
				Take("BulkA", 0u, false);
				Provider.Write(VcsActivity_E::Quiet);
			}
		};
	};
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	EXPECT_EQ(taken, 3u);
	EXPECT_STREQ(Where().CStr(), "NNOOOOOO");
}

TEST_F(OpWatchTest_T, ALockThatNobodyTakesAwayEndsTheWait)
{
	Provider.PatienceMs = 60u;
	Provider.Write(VcsActivity_E::Locked);
	const SAssetOp op = MakeMoves();
	const SVcsResult result = Run(op);
	EXPECT_NE(result.Message.Find("Git is changing files"), FStringView::NotFound) << result.Message.CStr();
	EXPECT_STREQ(Where().CStr(), "OOOOOOOO");
	EXPECT_FALSE(Report.bLeftUnfinished) << "nothing was changed: it is given up";
	EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());

	// With a part of it done it waits for a person.
	Provider.Write(VcsActivity_E::Quiet);
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 6u)
		{
			Provider.Write(VcsActivity_E::Locked);
		}
	};
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	EXPECT_STREQ(Where().CStr(), "NNNNNNOO");
	EXPECT_TRUE(Report.bAsksPerson);
	EXPECT_TRUE(Tree->Writer->GetUnfinished().has_value());

	// Retry while it is there still: the same again.
	SAssetWriteReport retried;
	EXPECT_FALSE(Tree->Writer->RollForward(retried));
	EXPECT_TRUE(retried.bAsksPerson);
	Provider.OnFile = nullptr;
	Provider.PatienceMs = 20000u;
	Provider.Write(VcsActivity_E::Quiet);
	EXPECT_TRUE(Tree->Writer->RollForward(retried));
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
}

TEST_F(OpWatchTest_T, WhatWasTakenAwayAfterTheWaitComesBackWhateverAPersonDecides)
{
	Provider.PatienceMs = 1500u;
	for (const bool bRetry : { false, true })
	{
		SCOPED_TRACE(bRetry);
		Provider.WrittenAt = PlayedProvider_T::Clock_T::now() - std::chrono::hours(1);
		Provider.OnFile = [&] (size_t File)
		{
			if (File == 6u)
			{
				Provider.Write(VcsActivity_E::Rewriting);   // it goes on for longer than anybody waits
			}
		};
		const SAssetOp op = MakeMoves();
		EXPECT_NE(Run(op).Error, EVcsError::None);
		ASSERT_STREQ(Where().CStr(), "NNNNNNOO");
		Provider.OnFile = nullptr;
		Take("BulkA", 4u, false);
		Provider.Write(VcsActivity_E::Quiet);
		ASSERT_STREQ(Where().CStr(), "NNNN-NOO");

		SOpJournalEntry left;
		SAssetWriteReport ended;
		FString error;
		EXPECT_TRUE(bRetry ? Tree->Writer->RollForward(ended, &error) : Tree->Writer->Abandon(left, ended, &error))
			<< error.CStr();
		EXPECT_STREQ(Where().CStr(), bRetry ? "NNNNNNNN" : "NNNNNNOO");
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			Take("BulkA", file, false);
			Tree->Write(GetPath("Bulk", file), GetText(file));
		}
	}
}

// The files are known, and were changed since the last commit. A `git stash` that has listed them when they had moved puts the
// committed ones at their old places and takes the others away: the changes are nowhere but in the undo folder.
TEST_F(OpWatchTest_T, ChangesComeBackThoughAnOlderStateIsAtTheOldPlace)
{
	enum class End_E : uint8
	{
		Killed,
		Closed,    // while the operation waited for the command
		GivenUp,   // the command took too long
		Count
	};
	for (uint8 end = 0u; end < static_cast<uint8>(End_E::Count); ++end)
	{
		for (const bool bRetry : { false, true })
		{
			SCOPED_TRACE(FString::Format("end {}, retry {}", end, bRetry).CStr());
			SetBack();
			std::atomic<bool> bCloses = false;
			Provider.PatienceMs = static_cast<End_E>(end) == End_E::GivenUp ? 60u : 20000u;
			Tree->Writer = Tree->MakeWriter(true, &Provider, nullptr, &bCloses);
			if (static_cast<End_E>(end) == End_E::Killed)
			{
				Tree->Writer->SetStopAfterStepForTest(4u);
			}
			else
			{
				Provider.OnFile = [&] (size_t File)
				{
					if (File == 4u)
					{
						Provider.Write(VcsActivity_E::Rewriting);
						bCloses = static_cast<End_E>(end) == End_E::Closed;
					}
				};
			}
			EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
			ASSERT_STREQ(Where().CStr(), "NNNNOOOO");
			for (const uint32 file : { 0u, 1u, 2u })
			{
				PutOlderBack(file);
			}
			Provider.OnFile = nullptr;
			Provider.PatienceMs = 20000u;
			Provider.Write(VcsActivity_E::Quiet);
			Tree->Writer = Tree->MakeWriter(true, &Provider);
			if (static_cast<End_E>(end) != End_E::GivenUp)   // it says what it saw
			{
				EXPECT_EQ(
					Tree->Writer->GetWhyItWaits(),
					"files that it had moved are gone, with other versions at their old place, and \"Retry\" and "
					"\"Abandon\" both bring back those that are nowhere else");
			}

			SOpJournalEntry left;
			SAssetWriteReport ended;
			FString error;
			EXPECT_TRUE(bRetry ? Tree->Writer->RollForward(ended, &error) : Tree->Writer->Abandon(left, ended, &error))
				<< error.CStr();
			EXPECT_STREQ(Where().CStr(), bRetry ? "NNNNNNNN" : "NNNNOOOO");
			for (const uint32 file : { 0u, 1u, 2u })
			{
				EXPECT_EQ(Tree->Read(GetPath("Bulk", file)), GetOlderText(file)) << "never over a file that is there";
			}
			EXPECT_EQ(ended.PutBack.size(), bRetry ? 0u : 3u);
			EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
		}
	}
}

// Without the note of the move only the VCS can tell an older state that it has put there from what somebody has saved.
TEST_F(OpWatchTest_T, WhatWasSavedAfterACrashIsNotTakenForAnOlderState)
{
	for (const bool bCommitted : { false, true })
	{
		for (const bool bRetry : { false, true })
		{
			SCOPED_TRACE(FString::Format("committed {}, retry {}", bCommitted, bRetry).CStr());
			SetBack();
			Tree->Writer = Tree->MakeWriter(true, &Provider);
			Tree->Writer->SetStopAfterStepForTest(4u);
			const SAssetOp op = MakeMoves();
			EXPECT_NE(Run(op).Error, EVcsError::None);
			ASSERT_STREQ(Where().CStr(), "NNNNOOOO");
			Tree->Writer = Tree->MakeWriter(true, &Provider);
			// The process ended when the fifth had its second name.
			ASSERT_TRUE(platform::LinkOrCopyFile(Tree->Abs(GetPath("Bulk", 4u)), GetFolder(op) / "second-4", nullptr));
			PutOlderBack(4u);
			if (!bCommitted)
			{
				Provider.Committed.clear();
			}
			SOpJournalEntry left;
			SAssetWriteReport ended;
			FString error;
			EXPECT_TRUE(bRetry ? Tree->Writer->RollForward(ended, &error) : Tree->Writer->Abandon(left, ended, &error))
				<< error.CStr();
			EXPECT_EQ(Tree->Read(GetPath("Bulk", 4u)), GetOlderText(4u));
			EXPECT_EQ(Tree->Exists(GetPath("BulkA", 4u)), bCommitted);
			EXPECT_STREQ(
				Where().CStr(),
				bRetry ? (bCommitted ? "NNNNNNNN" : "NNNN-NNN") : (bCommitted ? "NNNNNOOO" : "NNNN-OOO"));
		}
	}
}

// The same with a file that was on its way back: its old place is taken now, so it gets the new one.
TEST_F(OpWatchTest_T, AFileOnItsWayBackWhoseOldPlaceIsTakenIsNotLost)
{
	for (const bool bWaits : { true, false })
	{
		SCOPED_TRACE(bWaits);
		SetBack();
		Provider.PatienceMs = bWaits ? 20000u : 60u;
		uint32 seen = 0u;
		Provider.OnReady = [&] (size_t File)
		{
			if (File == 4u && ++seen == 2u)   // 5 is back, 4 follows
			{
				if (bWaits)
				{
					PutOlderBack(5u);
				}
				Provider.Play(VcsActivity_E::Rewriting, bWaits ? 2u : ~0u, [] {});
			}
		};
		EXPECT_NE(RunWithTheSeventhHeld().Error, EVcsError::None);
		EXPECT_EQ(seen, 2u);
		EXPECT_TRUE(Report.bAsksPerson);
		if (!bWaits)
		{
			PutOlderBack(5u);   // when nobody looks any more
			Provider.OnLook = nullptr;
			Provider.Write(VcsActivity_E::Quiet);
		}
		SOpJournalEntry left;
		SAssetWriteReport ended;
		FString error;
		Provider.PatienceMs = 20000u;
		EXPECT_TRUE(Tree->Writer->Abandon(left, ended, &error)) << error.CStr();
		EXPECT_EQ(Tree->Read(GetPath("BulkA", 5u)), GetText(5u));
		EXPECT_EQ(Tree->Read(GetPath("Bulk", 5u)), GetOlderText(5u));
	}
}

TEST_F(OpWatchTest_T, WhatSomebodyTakesAwayFromAnOperationThatWaitsStaysAway)
{
	for (const bool bRetry : { false, true })
	{
		SCOPED_TRACE(bRetry);
		Provider.OnFile = [&] (size_t File)
		{
			if (File == 4u)
			{
				Provider.Play(VcsActivity_E::Rewriting, 5u, [&] { Stash(3u); });
			}
		};
		EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
		ASSERT_STREQ(Where().CStr(), "---N----");
		Provider.OnFile = nullptr;

		// The person has been told, and tidies up. Nothing else that is written in the root brings the file back, nor does
		// the end of the operation.
		Take("BulkA", 3u, false);
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		CAssetWriter& restarted = *Tree->Writer;
		SAssetWriteReport later;
		EXPECT_NE(restarted.Run(MakeOp({ WriteStep("/Project/n.txt", "n") }), later).Error, EVcsError::None);
		EXPECT_STREQ(Where().CStr(), "--------");
		SOpJournalEntry left;
		FString error;
		Provider.PutAway.clear();   // the stash is dropped
		EXPECT_TRUE(bRetry ? restarted.RollForward(later, &error) : restarted.Abandon(left, later, &error))
			<< error.CStr();
		EXPECT_STREQ(Where().CStr(), "--------");

		for (uint32 file = 0u; file < kFiles; ++file)
		{
			Tree->Write(GetPath("Bulk", file), GetText(file));
		}
	}
}

TEST_F(OpWatchTest_T, WhatARetryHasMovedIsLookedForAgainWhenItsProcessEnds)
{
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 4u)
		{
			Provider.Play(VcsActivity_E::Rewriting, 5u, [&] { Stash(3u); });
		}
	};
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	Provider.OnFile = nullptr;
	for (uint32 file = 0u; file < kFiles; ++file)
	{
		if (file != 3u)
		{
			Tree->Write(GetPath(file < 3u ? "BulkA" : "Bulk", file), GetText(file));
		}
	}
	Provider.PutAway.clear();

	// A command took the sixth away, and the process that had moved it ended before it could look.
	Tree->Writer->SetStopAfterStepForTest(6u, [&] { Take("BulkA", 5u, false); });
	SAssetWriteReport retried;
	FString error;
	EXPECT_FALSE(Tree->Writer->RollForward(retried, &error));
	ASSERT_STREQ(Where().CStr(), "NNNNN-OO");
	std::unique_ptr<CAssetWriter> restarted = Tree->MakeWriter(true, &Provider);
	SAssetWriteReport started;
	EXPECT_FALSE(restarted->FinishByItself(started, &error));
	EXPECT_TRUE(started.bAsksPerson);
	EXPECT_STREQ(Where().CStr(), "NNNNN-OO") << "a start changes nothing";
	SOpJournalEntry left;
	EXPECT_TRUE(restarted->Abandon(left, started, &error)) << error.CStr();
	EXPECT_STREQ(Where().CStr(), "NNNNNNOO");
}

TEST_F(OpWatchTest_T, AnOperationThatNobodyGoesOnWithKeepsTheLastNameOfAFile)
{
	// The command does not come to rest: ending the operation would let go of the only name that is left of the file.
	Provider.PatienceMs = 60u;
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 6u)
		{
			Provider.Write(VcsActivity_E::Rewriting);
		}
	};
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	Take("BulkA", 1u, false);
	SOpJournalEntry left;
	SAssetWriteReport ended;
	FString error;
	EXPECT_FALSE(Tree->Writer->Abandon(left, ended, &error));
	EXPECT_EQ(error, "Git is still changing files: try again when it is done");
	EXPECT_TRUE(Tree->Writer->GetUnfinished().has_value());
}

TEST_F(OpWatchTest_T, AMoveThatFailsWhileACommandRunsIsTriedAgain)
{
	for (const bool bCommand : { true, false })
	{
		SCOPED_TRACE(bCommand);
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		std::optional<HeldFile_T> held;
		bool bHeld = false;
		Provider.OnReady = [&] (size_t File)
		{
			if (File != 3u || bHeld)
			{
				return;
			}
			bHeld = true;
			held.emplace(Tree->Abs(GetPath("Bulk", 3u)));
			if (bCommand)
			{
				Provider.Play(VcsActivity_E::Locked, 3u, [&] { held.reset(); });
			}
		};
		const SVcsResult result = Run(MakeMoves());
		held.reset();
		EXPECT_TRUE(bHeld);
		EXPECT_EQ(result.Error == EVcsError::None, bCommand) << result.Message.CStr();
		EXPECT_STREQ(Where().CStr(), bCommand ? "NNNNNNNN" : "OOOOOOOO") << "without a command all of it goes back";
		EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			Take("BulkA", file, false);
			Tree->Write(GetPath("Bulk", file), GetText(file));
		}
		Provider.WrittenAt = PlayedProvider_T::Clock_T::now() - std::chrono::hours(1);
	}
}

// Nor does a file that somebody has deleted since keep a retry from it.
TEST_F(OpWatchTest_T, AWriteThatFailsWhileACommandRunsIsTriedAgainByARetryToo)
{
	Tree->Write("/Project/n.txt", "old");
	SAssetOp op = MakeMoves();
	op.Steps.push_back(RewriteStep("/Project/n.txt", "new", "old"));
	Tree->Writer->SetStopAfterStepForTest(0u);
	EXPECT_NE(Run(op).Error, EVcsError::None);
	Take("Bulk", 0u, false);
	std::optional<HeldFile_T> held;
	Provider.OnLook = [&, looks = 0u] () mutable
	{
		if (Where() != "-NNNNNNN")
		{
			return;
		}
		++looks;
		if (looks == 1u)
		{
			held.emplace(Tree->Abs("/Project/n.txt"));   // right before it is written
		}
		else if (looks == 2u)
		{
			Provider.Play(VcsActivity_E::Locked, 3u, [&] { held.reset(); });
		}
	};
	SAssetWriteReport retried;
	FString error;
	EXPECT_TRUE(Tree->Writer->RollForward(retried, &error)) << error.CStr();
	EXPECT_FALSE(held.has_value());
	held.reset();
	EXPECT_EQ(retried.Changed, (std::vector<FString> { "/Project/Bulk/0.txt" }));
	EXPECT_EQ(Tree->Read("/Project/n.txt"), "new");
	EXPECT_STREQ(Where().CStr(), "-NNNNNNN");
}

TEST_F(OpWatchTest_T, ABatchThatGoesBackStopsWhereACommandHasChangedFiles)
{
	std::optional<HeldFile_T> held;
	Provider.OnReady = [&] (size_t File)
	{
		if (File == 6u && !held.has_value())
		{
			held.emplace(Tree->Abs(GetPath("Bulk", 6u)));
		}
		else if (File == 4u && held.has_value())
		{
			// On the way back: 5 is at its old place, and 4 is to follow. The command takes it, and has it.
			Take("BulkA", 1u, true);
			Provider.Write(VcsActivity_E::Quiet);
		}
	};
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	held.reset();
	EXPECT_STREQ(Where().CStr(), "N-NNOOOO");
	EXPECT_TRUE(Report.bAsksPerson);
}

TEST_F(OpWatchTest_T, AProgramThatSavesAFileMeanwhileIsNoCommand)
{
	bool bPlayed = false;
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 4u && !bPlayed)
		{
			bPlayed = true;
			HeldFile_T(Tree->Abs(GetPath("BulkA", 1u)), "збережено");   // in place: it is the same file
			Provider.Play(VcsActivity_E::Locked, 2u, [] {});
		}
	};
	const SVcsResult result = Run(MakeMoves());
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_STREQ(Tree->Read(GetPath("BulkA", 1u)).CStr(), "збережено");
	EXPECT_STREQ(Where().CStr(), "N-NNNNNN");
}

TEST_F(OpWatchTest_T, ADeletionStopsWhereACommandHasTakenTheRest)
{
	std::vector<SAssetOpStep> steps;
	for (uint32 file = 0u; file < kFiles; ++file)
	{
		steps.push_back(FileStep(EAssetOpStep::Trash, GetPath("Bulk", file), GetText(file)));
	}
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 3u && Provider.PutAway.empty())
		{
			Provider.Play(VcsActivity_E::Rewriting, 2u, [&] { Stash(0u); });
		}
	};
	const SAssetOp op = MakeOp(std::move(steps));
	EXPECT_NE(Run(op).Error, EVcsError::None);
	EXPECT_TRUE(Report.bAsksPerson);
	EXPECT_EQ(Report.StepsRun, 3u) << "three are in the bin, the others with the command";
	EXPECT_EQ(Provider.PutAway.size(), kFiles - 3u);
	EXPECT_FALSE(platform::Stat(GetFolder(op)).has_value()) << "nothing moves, so nothing needs a second name";
}

TEST_F(OpWatchTest_T, NewFilesThatACommandTakesAwayAreMadeAgain)
{
	// A duplicate: a folder, the copy, and a file whose bytes the operation brings along.
	Provider.WrittenAt = PlayedProvider_T::Clock_T::now();
	bool bPlayed = false;
	Provider.OnLook = [&]
	{
		if (!bPlayed && Tree->Exists("/Project/Copies/0.txt"))   // the last of the three
		{
			bPlayed = true;
			Provider.Play(
				VcsActivity_E::Rewriting, 2u, [&] { EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/Copies"))); });
		}
	};
	const SAssetOp op = MakeOp({
		PathStep(EAssetOpStep::MakeFolder, "/Project/Copies"),
		CopyStep(GetPath("Bulk", 0u), "/Project/Copies/0.txt", GetText(0u)),
		WriteStep("/Project/Copies/0.txt.meta", "мета")
	});
	const SVcsResult result = Run(op);
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_TRUE(bPlayed);
	EXPECT_STREQ(Tree->Read("/Project/Copies/0.txt").CStr(), GetText(0u).CStr());
	EXPECT_STREQ(Tree->Read("/Project/Copies/0.txt.meta").CStr(), "мета");
	EXPECT_EQ(Where().View(), FStringView("OOOOOOOO"));
}

TEST_F(OpWatchTest_T, AFilePutInThePlaceOfALostOneIsNotWrittenOver)
{
	Provider.WrittenAt = PlayedProvider_T::Clock_T::now();
	bool bPlayed = false;
	Provider.OnLook = [&]
	{
		if (!bPlayed && Where() == "NNNNNNNN")
		{
			bPlayed = true;
			Provider.Play(VcsActivity_E::Rewriting, 2u, [&]
			{
				Take("BulkA", 2u, false);
				Tree->Write(GetPath("BulkA", 2u), "чужий");
			});
		}
	};
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	EXPECT_STREQ(Tree->Read(GetPath("BulkA", 2u)).CStr(), "чужий");
	EXPECT_TRUE(Report.bAsksPerson);
}

TEST_F(OpWatchTest_T, AMoveThatFailsNamesTheFileAsAPersonKnowsIt)
{
	const HeldFile_T held(Tree->Abs(GetPath("Bulk", 5u)));
	const SVcsResult result = Run(MakeMoves());
	EXPECT_NE(result.Error, EVcsError::None);
	EXPECT_NE(result.Message.Find("'/Project/Bulk/5.txt'"), FStringView::NotFound) << result.Message.CStr();
	EXPECT_EQ(result.Message.Find(FString::FromPath(Tree->Tree.ProjectDir())), FStringView::NotFound)
		<< result.Message.CStr();
	EXPECT_STREQ(Where().CStr(), "OOOOOOOO");
}

TEST_F(OpWatchTest_T, SecondNamesGoWithTheUndoOfTheOperation)
{
	const SAssetOp op = MakeMoves();
	std::optional<platform::SFileIdentity> second;
	Provider.OnReady = [&] (size_t File)
	{
		if (File == 5u)
		{
			second = platform::GetFileIdentity(GetFolder(op) / "second-5");
			EXPECT_TRUE(second.has_value()) << "before the file moves";
			EXPECT_FALSE(platform::Stat(GetFolder(op) / "second-6").has_value())
				<< "and not all of them in front of the first";
		}
	};
	const SAssetCommandResult kept = RunAssetOp(*Tree->Writer, op, true);
	EXPECT_TRUE(kept.IsOk());
	EXPECT_TRUE(second == platform::GetFileIdentity(Tree->Abs(GetPath("BulkA", 5u)))) << "a name, no copy";
	EXPECT_TRUE(platform::Stat(GetFolder(op) / "second-5").has_value());
	FString why;
	const std::optional<SAssetOp> undo = MakeInverseOp(op, kept.Report, GetFolder(op), why);
	ASSERT_TRUE(undo.has_value()) << why.CStr();
	EmptyUndoFolders(Tree->Tree.ProjectDir(), std::nullopt);
	EXPECT_FALSE(platform::Stat(GetFolder(op)).has_value());

	// The undo of a move needs none of them; and one that nobody undoes leaves nothing behind.
	Provider.OnReady = nullptr;
	EXPECT_TRUE(RunAssetOp(*Tree->Writer, *undo).IsOk());
	EXPECT_STREQ(Where().CStr(), "OOOOOOOO");
	EXPECT_FALSE(platform::Stat(GetFolder(*undo)).has_value());

	// A provider that tells nothing of its system gets no second names: they could not be put to use.
	Provider.Stamp = 0u;
	const SAssetOp plain = MakeMoves();
	EXPECT_TRUE(RunAssetOp(*Tree->Writer, plain, true).IsOk());
	EXPECT_FALSE(platform::Stat(GetFolder(plain)).has_value());
}

// A code editor may ask git for its status every second, and each time git takes its lock for a moment.
TEST_F(OpWatchTest_T, AStatusEverySecondStopsNothing)
{
	Provider.PollEveryMs = 700u;
	Provider.PatienceMs = 4000u;
	const PlayedProvider_T::Clock_T::time_point began = PlayedProvider_T::Clock_T::now();
	const SVcsResult moved = Run(MakeMoves());
	EXPECT_EQ(moved.Error, EVcsError::None) << moved.Message.CStr();
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
	const SVcsResult saved = Run(MakeOp({ WriteStep("/Project/n.txt", "n") }));
	EXPECT_EQ(saved.Error, EVcsError::None) << saved.Message.CStr();
	EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
	EXPECT_LT(PlayedProvider_T::Clock_T::now() - began, std::chrono::milliseconds(3500)) << "about a second for each";
}

// New files get their metas one operation each, thousands of them at times, and whatever a person does waits behind them.
TEST_F(OpWatchTest_T, AStatusEverySecondDoesNotHoldUpNewMetas)
{
	Provider.PollEveryMs = 300u;
	const PlayedProvider_T::Clock_T::time_point began = PlayedProvider_T::Clock_T::now();
	for (uint32 file = 0u; file < kFiles; ++file)
	{
		const SVcsResult made = Run(MakeOp({ WriteStep(GetPath("Bulk", file) + ".meta", "$version: 1\n") }));
		EXPECT_EQ(made.Error, EVcsError::None) << made.Message.CStr();
		EXPECT_TRUE(Tree->Exists(GetPath("Bulk", file) + ".meta"));
	}
	EXPECT_LT(PlayedProvider_T::Clock_T::now() - began, std::chrono::milliseconds(2000)) << "not a second for each";
}

// Nobody makes a new document again, whether its meta comes with it or not.
TEST_F(OpWatchTest_T, ANewDocumentThatACommandTakesIsPutBack)
{
	for (const bool bWithMeta : { false, true })
	{
		SCOPED_TRACE(bWithMeta);
		const FString file = FString::Format("/Project/new{}.txt", bWithMeta ? 1 : 0);
		std::vector<SAssetOpStep> steps { WriteStep(file, "a document") };
		if (bWithMeta)
		{
			steps.push_back(WriteStep(file + ".meta", "$version: 1\n"));
		}
		const FString last = steps.back().Path;
		std::optional<PlayedProvider_T::Clock_T::time_point> written;
		bool bTaken = false;
		Provider.OnLook = [&]
		{
			if (!written.has_value() && Tree->Exists(last))
			{
				written = PlayedProvider_T::Clock_T::now();
				Provider.Write(VcsActivity_E::Quiet);
			}
			else if (written.has_value() && !bTaken
				&& PlayedProvider_T::Clock_T::now() - *written >= std::chrono::milliseconds(300))
			{
				bTaken = true;
				EXPECT_TRUE(platform::RemoveFile(Tree->Abs(file)));
			}
		};
		(void)Run(MakeOp(std::move(steps)));
		EXPECT_TRUE(bTaken) << "the operation ended before the command could show itself";
		EXPECT_TRUE(Tree->Exists(file));
		Provider.OnLook = nullptr;
	}
}

TEST_F(OpWatchTest_T, WhatIsLostBesideAStatusEverySecondIsPutBack)
{
	Provider.PollEveryMs = 700u;
	Provider.PatienceMs = 4000u;
	bool bTaken = false;
	Provider.OnLook = [&]
	{
		if (!bTaken && Where() == "NNNNNNNN")
		{
			bTaken = true;
			Take("BulkA", 2u, false);
		}
	};
	const SVcsResult result = Run(MakeMoves());
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_TRUE(bTaken);
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");

	for (const bool bRetry : { false, true })
	{
		SCOPED_TRACE(bRetry);
		SetBack();
		Provider.OnFile = [&] (size_t File)
		{
			if (File == 5u)
			{
				Take("BulkA", 1u, false);
				Provider.Write(VcsActivity_E::Locked);
			}
		};
		const SVcsResult stopped = Run(MakeMoves());
		Provider.OnFile = nullptr;
		EXPECT_NE(stopped.Message.Find("Git changed files"), FStringView::NotFound) << stopped.Message.CStr();
		EXPECT_STREQ(Where().CStr(), "NNNNNOOO");
		EXPECT_EQ(Report.PutBack, std::vector<FString> { "/Project/BulkA/1.txt" });
		SOpJournalEntry left;
		SAssetWriteReport ended;
		FString error;
		EXPECT_TRUE(bRetry ? Tree->Writer->RollForward(ended, &error) : Tree->Writer->Abandon(left, ended, &error))
			<< error.CStr();
		EXPECT_STREQ(Where().CStr(), bRetry ? "NNNNNNNN" : "NNNNNOOO");
	}
}

// Every file is where it goes, and the lock is one that a git which crashed has left: nobody has to decide anything.
TEST_F(OpWatchTest_T, ALockThatStaysBehindTheLastFileKeepsNothingUnfinished)
{
	Provider.PatienceMs = 1500u;
	for (const bool bLoses : { false, true })
	{
		SCOPED_TRACE(bLoses);
		SetBack();
		bool bLocked = false;
		Provider.OnLook = [&]
		{
			if (!bLocked && Where() == "NNNNNNNN")
			{
				bLocked = true;
				Provider.Write(VcsActivity_E::Locked);
				if (bLoses)
				{
					Take("BulkA", 2u, false);
				}
			}
		};
		const SVcsResult result = Run(MakeMoves());
		EXPECT_TRUE(bLocked);
		EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
		EXPECT_EQ(result.Error != EVcsError::None, bLoses) << result.Message.CStr();
		EXPECT_EQ(Tree->Writer->GetUnfinished().has_value(), bLoses) << "with a file lost it is not over";
		if (bLoses)
		{
			EXPECT_EQ(Report.PutBack, std::vector<FString> { "/Project/BulkA/2.txt" });
			Provider.OnLook = nullptr;
			Provider.Write(VcsActivity_E::Quiet);
			EXPECT_TRUE(Tree->Writer->RollForward());
		}
	}
}

// A start may be on the main thread: it has its time once, not anew for each lock that it meets.
TEST_F(OpWatchTest_T, AStartHasOneTimeForAllThatItWaitsFor)
{
	Tree->Writer->SetStopAfterStepForTest(1u);
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	Provider.OnFile = [&] (size_t)
	{
		Provider.Write(VcsActivity_E::Locked);
		Provider.OnLook = [&]
		{
			if (PlayedProvider_T::Clock_T::now() - Provider.WrittenAt >= std::chrono::milliseconds(100))
			{
				Provider.Write(VcsActivity_E::Quiet);
				Provider.OnLook = [] {};
			}
		};
	};
	std::unique_ptr<CAssetWriter> restarted = Tree->MakeWriter(true, &Provider);
	SAssetWriteReport started;
	EXPECT_FALSE(restarted->FinishByItself(started, nullptr, 300u));
	EXPECT_FALSE(started.bAsksPerson) << "the next operation finishes it";
	EXPECT_EQ(started.WhyUnfinished.Contains("delete"), false) << "too soon to tell: " << started.WhyUnfinished.CStr();
	EXPECT_TRUE(Tree->Exists(GetPath("BulkA", 1u)));
	EXPECT_TRUE(Tree->Exists(GetPath("Bulk", 5u))) << Where().CStr();
	Provider.OnFile = nullptr;
	Provider.OnLook = nullptr;
	Provider.Write(VcsActivity_E::Quiet);
	EXPECT_TRUE(restarted->FinishByItself(started));
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
}

// `git clean -fd` after a crash, or the new folder renamed in the Explorer: the person wants them away.
TEST_F(OpWatchTest_T, WhatAPersonRemovedAfterACrashComesBackOnlyWhenAsked)
{
	for (const bool bNotes : { true, false })
	{
		for (const bool bRetry : { false, true })
		{
			SCOPED_TRACE(FString::Format("notes {}, retry {}", bNotes, bRetry).CStr());
			SetBack();
			Tree->Writer = Tree->MakeWriter(true, &Provider);
			Tree->Writer->SetStopAfterStepForTest(4u);
			EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
			ASSERT_STREQ(Where().CStr(), "NNNNOOOO");
			const std::optional<SOpJournalEntry> entry = Tree->Writer->GetUnfinished();
			ASSERT_TRUE(entry.has_value());
			const std::filesystem::path journal = Tree->Writer->GetJournalPath();
			Tree->Writer = Tree->MakeWriter(true, &Provider);
			if (!bNotes)   // a power cut took them
			{
				ASSERT_TRUE(platform::WriteFileBytes(journal, EncodeOpJournalBegin(*entry)));
			}
			for (uint32 file = 0u; file < 4u; ++file)
			{
				Take("BulkA", file, false);
			}

			const FStringView why =
				"files that it had moved are gone, and \"Retry\" and \"Abandon\" both bring back those that are nowhere else";
			SAssetWriteReport started;
			FString error;
			EXPECT_EQ(Tree->Writer->GetWhyItWaits(), why);
			EXPECT_FALSE(Tree->Writer->FinishByItself(started, &error));
			EXPECT_TRUE(started.bAsksPerson);
			EXPECT_EQ(error, why);
			SAssetWriteReport later;
			EXPECT_NE(Tree->Writer->Run(MakeOp({ WriteStep("/Project/n.txt", "n") }), later).Error, EVcsError::None);
			EXPECT_STREQ(Where().CStr(), "----OOOO") << "neither a start nor a later operation brings them back";

			SOpJournalEntry left;
			EXPECT_TRUE(
				bRetry ? Tree->Writer->RollForward(started, &error) : Tree->Writer->Abandon(left, started, &error))
				<< error.CStr();
			EXPECT_STREQ(Where().CStr(), bRetry ? "NNNNNNNN" : "NNNNOOOO");
			EXPECT_EQ(started.PutBack.size(), bRetry ? 0u : 4u);
			EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
		}
	}
}

// The same for what an operation has copied and written. The sources may be gone by then, or be other ones.
TEST_F(OpWatchTest_T, WhatAnInterruptedImportHadMadeComesBackWhenAPersonDecides)
{
	enum class Source_E : uint8
	{
		There,
		Gone,
		Saved
	};
	for (const bool bRetry : { true, false })
	{
		for (const bool bFolderToo : { true, false })
		{
			for (const Source_E source : { Source_E::There, Source_E::Gone, Source_E::Saved })
			{
				SCOPED_TRACE(
					FString::Format("retry {}, folder too {}, source {}", bRetry, bFolderToo, static_cast<int>(source))
						.CStr());
				PrepareImport();
				Tree->Writer->SetStopAfterStepForTest(kImported);
				EXPECT_NE(Run(MakeImport()).Error, EVcsError::None);
				ASSERT_EQ(CountImported(), kImported);
				Tree->Writer = Tree->MakeWriter(true, &Provider);
				EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/Склад")));
				if (!bFolderToo)
				{
					EXPECT_TRUE(platform::MakeFolder(Tree->Abs("/Project/Склад")));
				}
				for (uint32 file = 0u; file < 2u && source != Source_E::There; ++file)
				{
					EXPECT_TRUE(platform::RemoveFile(Tree->Abs(GetPath("Bulk", file))));
					if (source == Source_E::Saved)
					{
						Tree->Write(GetPath("Bulk", file), "збережено");
					}
				}

				SAssetWriteReport started;
				FString error;
				EXPECT_FALSE(Tree->Writer->FinishByItself(started, &error));
				EXPECT_EQ(
					error,
					"files that it had written are gone, and \"Retry\" and \"Abandon\" both bring back those that are "
					"nowhere else");
				EXPECT_EQ(Tree->MakeWriter(false)->GetWhyItWaits(), error);
				EXPECT_EQ(CountImported(), 0u) << "a start brings nothing back";

				SOpJournalEntry left;
				EXPECT_TRUE(
					bRetry ? Tree->Writer->RollForward(started, &error) : Tree->Writer->Abandon(left, started, &error))
					<< error.CStr();
				EXPECT_EQ(CountImported(), kImported);
				EXPECT_EQ(Tree->Exists("/Project/z.txt"), bRetry);
				EXPECT_TRUE(started.Whys.empty()) << started.Whys.front().CStr();
				EXPECT_FALSE(started.bStale);
				EXPECT_EQ(started.PutBack.size(), bRetry ? 0u : kImported);
				EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
			}
		}
	}
}

// A copy that nothing is left of is named, and its meta does not come back alone.
TEST_F(OpWatchTest_T, AMetaDoesNotComeBackWithoutItsCopy)
{
	for (const bool bSource : { true, false })
	{
		SCOPED_TRACE(bSource);
		PrepareImport();
		Tree->Writer->SetStopAfterStepForTest(kImported);
		const SAssetOp op = MakeImport();
		EXPECT_NE(Run(op).Error, EVcsError::None);
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		EXPECT_TRUE(platform::RemoveFile(GetFolder(op) / "second-3"));
		EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/Склад")));
		if (!bSource)
		{
			EXPECT_TRUE(platform::RemoveFile(Tree->Abs(GetPath("Bulk", 1u))));
		}
		SAssetWriteReport retried;
		FString error;
		EXPECT_TRUE(Tree->Writer->RollForward(retried, &error)) << error.CStr();
		EXPECT_EQ(CountImported(), bSource ? kImported : kImported - 2u);
		EXPECT_EQ(Tree->Exists(GetPath("Склад", 1u)), bSource);
		EXPECT_EQ(Tree->Exists(GetPath("Склад", 1u) + ".meta"), bSource);
		EXPECT_EQ(
			std::ranges::contains(
				retried.Whys,
				"'/Project/Склад/1.txt' was left as it is: '/Project/Bulk/1.txt', which was to be copied, is gone or was "
				"saved since"),
			!bSource);
	}
}

// Its second name is the same file, and has what somebody has written into it since: no reason to take its meta away.
TEST_F(OpWatchTest_T, ACopyThatWasWrittenIntoSinceComesBackAsItWas)
{
	PrepareImport();
	Tree->Writer->SetStopAfterStepForTest(kImported);
	EXPECT_NE(Run(MakeImport()).Error, EVcsError::None);
	Tree->Writer = Tree->MakeWriter(true, &Provider);
	HeldFile_T(Tree->Abs(GetPath("Склад", 1u)), "збережено");
	EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/Склад")));
	SAssetWriteReport retried;
	FString error;
	EXPECT_TRUE(Tree->Writer->RollForward(retried, &error)) << error.CStr();
	EXPECT_EQ(Tree->Read(GetPath("Склад", 1u)), "збережено");
	EXPECT_EQ(Tree->Read(GetPath("Склад", 1u) + ".meta"), "мета 1");
	EXPECT_EQ(CountImported(), kImported - 1u);
	EXPECT_TRUE(retried.Whys.empty()) << retried.Whys.front().CStr();
}

// A picture that somebody has painted over since is the asset that the operation has made, and its meta stays: when a start
// finishes the operation, and when a retry that had brought it back was cut and nothing is missing any more.
TEST_F(OpWatchTest_T, ACopyThatWasSavedSinceKeepsItsMeta)
{
	struct Case_D
	{
		bool bGone;      // and brought back by a retry that ends early
		bool bNewFile;   // saved by putting another file in its place
	};
	for (const auto& [bGone, bNewFile] : { Case_D { false, false }, Case_D { false, true }, Case_D { true, false } })
	{
		SCOPED_TRACE(FString::Format("gone {}, new file {}", bGone, bNewFile).CStr());
		PrepareImport();
		Tree->Writer->SetStopAfterStepForTest(kImported);
		EXPECT_NE(Run(MakeImport()).Error, EVcsError::None);
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		const std::filesystem::path file = Tree->Abs(GetPath("Склад", 1u));
		if (bNewFile)
		{
			EXPECT_TRUE(platform::RemoveFile(file));
			Tree->Write(GetPath("Склад", 1u), "збережено");
		}
		else
		{
			HeldFile_T(file, "збережено");
		}
		SAssetWriteReport finished;
		FString error;
		if (bGone)
		{
			EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/Склад")));
			Tree->Writer->SetStopAfterStepForTest(1u);
			EXPECT_FALSE(Tree->Writer->RollForward(finished));
			ASSERT_EQ(Tree->Read(GetPath("Склад", 1u)), "збережено");
			Tree->Writer = Tree->MakeWriter(true, &Provider);
		}
		EXPECT_TRUE(
			bGone ? Tree->Writer->RollForward(finished, &error) : Tree->Writer->FinishByItself(finished, &error))
			<< error.CStr();
		EXPECT_EQ(Tree->Read(GetPath("Склад", 1u)), "збережено");
		EXPECT_EQ(Tree->Read(GetPath("Склад", 1u) + ".meta"), "мета 1");
		EXPECT_EQ(CountImported(), kImported - 1u);
		EXPECT_TRUE(Tree->Exists("/Project/z.txt"));
		EXPECT_TRUE(finished.Whys.empty()) << finished.Whys.front().CStr();
	}
}

// `git reset --hard` puts the file back that a copy had replaced. The copy is nowhere but under its second name when its source is
// gone.
TEST_F(OpWatchTest_T, ACopyThatHadReplacedAFileIsMadeAgainFromItsSecondName)
{
	for (const bool bSource : { true, false })
	{
		SCOPED_TRACE(bSource);
		PrepareImport();
		Tree->Writer->SetStopAfterStepForTest(1u);
		EXPECT_NE(
			Run(MakeOp({
				CopyStep(GetPath("Bulk", 0u), "/Project/Склад/a.txt", GetText(0u), "старе"),
				WriteStep("/Project/z.txt", "останній")
			})).Error,
			EVcsError::None);
		ASSERT_EQ(Tree->Read("/Project/Склад/a.txt"), GetText(0u));
		EXPECT_TRUE(platform::RemoveFile(Tree->Abs("/Project/Склад/a.txt")));
		Tree->Write("/Project/Склад/a.txt", "старе");
		if (!bSource)
		{
			EXPECT_TRUE(platform::RemoveFile(Tree->Abs(GetPath("Bulk", 0u))));
		}
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		SAssetWriteReport finished;
		FString error;
		EXPECT_FALSE(Tree->Writer->FinishByItself(finished, &error));
		EXPECT_EQ(error, "the files that it had written are as they were before");
		EXPECT_TRUE(Tree->Writer->RollForward(finished, &error)) << error.CStr();
		EXPECT_EQ(Tree->Read("/Project/Склад/a.txt"), GetText(0u));
		EXPECT_TRUE(Tree->Exists("/Project/z.txt"));
		EXPECT_TRUE(finished.Whys.empty()) << finished.Whys.front().CStr();
	}
}

// Of files that git knows, `git stash` puts the committed ones where the operation had changed or moved them. Whoever did the
// steps anew would stand in the way of `git stash pop`.
TEST_F(OpWatchTest_T, ARetryIsRefusedWhileTheStashHasWhatIsBackAsItWas)
{
	for (const bool bMoves : { true, false })
	{
		for (const bool bCheckOut : { false, true })
		{
			SCOPED_TRACE(FString::Format("moves {}, while files are checked out {}", bMoves, bCheckOut).CStr());
			PrepareImport();
			SAssetOp op = MakeMoves();
			if (!bMoves)
			{
				op.Steps.clear();
				for (uint32 file = 0u; file < kFiles; ++file)
				{
					op.Steps.push_back(RewriteStep(GetPath("Bulk", file), "нове", GetText(file)));
				}
			}
			op.Steps.push_back(WriteStep("/Project/z.txt", "останній"));
			Tree->Writer->SetStopAfterStepForTest(4u);
			EXPECT_NE(Run(op).Error, EVcsError::None);
			Tree->Writer = Tree->MakeWriter(true, &Provider);
			const FStringView folder = bMoves ? "BulkA" : "Bulk";
			std::vector<FString> taken;
			const auto stash = [&]
			{
				for (uint32 file = 0u; file < 4u && Provider.PutAway.size() < 4u; ++file)
				{
					taken.push_back(GetPath(folder, file));
					Take(folder, file, true);
					Tree->Write(GetPath("Bulk", file), GetText(file));
				}
			};
			SAssetWriteReport report;
			FString error;
			if (bCheckOut)
			{
				Provider.OnCheckOut = stash;
			}
			else
			{
				stash();
				EXPECT_FALSE(Tree->Writer->FinishByItself(report, &error));
				EXPECT_EQ(
					error,
					bMoves
						? "the files that it had moved are back at their old place. 0 of 8 files are in BulkA, 4 are in Git's "
							"stash"
						: "the files that it had written are as they were before. 0 of 9 files are written, 4 are in Git's "
							"stash");
			}
			EXPECT_FALSE(Tree->Writer->RollForward(report, &error));
			Provider.OnCheckOut = nullptr;
			EXPECT_EQ(
				error,
				FString::Format(
					"4 of {} files are in Git's stash: take them out first (git stash pop), then retry",
					bMoves ? 8u : 9u));
			EXPECT_TRUE(report.bAsksPerson);
			EXPECT_EQ(report.PutAway, taken);
			EXPECT_FALSE(Tree->Exists("/Project/z.txt"));
			for (uint32 file = 0u; file < 4u; ++file)
			{
				EXPECT_EQ(Tree->Read(GetPath("Bulk", file)), GetText(file)) << "nothing was done anew";
				Take("Bulk", file, false);   // popped
				Tree->Write(GetPath(folder, file), bMoves ? GetText(file) : FString("нове"));
			}
			Provider.PutAway.clear();
			EXPECT_TRUE(Tree->Writer->RollForward(report, &error)) << error.CStr();
			for (uint32 file = 0u; file < kFiles; ++file)
			{
				EXPECT_EQ(Tree->Read(GetPath(folder, file)), bMoves ? GetText(file) : FString("нове"));
			}
			EXPECT_TRUE(Tree->Exists("/Project/z.txt"));
			EXPECT_TRUE(report.Whys.empty()) << report.Whys.front().CStr();
		}
	}
}

// The same command beside the operation: what it says of the files has to be true, for whoever reads it decides by it.
TEST_F(OpWatchTest_T, AnOperationThatStopsSaysThatTheStashHasWhatIsBackAsItWas)
{
	PrepareImport();
	Provider.OnLook = [&]
	{
		if (Provider.PutAway.empty() && Tree->Read("/Project/Склад/a.txt") == "нове")
		{
			const std::filesystem::path file = Tree->Abs("/Project/Склад/a.txt");
			Provider.PutAway.insert(FString::FromPath(file));
			Provider.Play(VcsActivity_E::Rewriting, 2u, [this, file]
			{
				EXPECT_TRUE(platform::RemoveFile(file));
				Tree->Write("/Project/Склад/a.txt", "старе");
			});
		}
	};
	EXPECT_NE(Run(MakeImport()).Error, EVcsError::None);
	Provider.OnLook = nullptr;
	EXPECT_EQ(
		Report.WhyUnfinished,
		"Git changed files while they were being written. 5 of 7 files are written, 1 is in Git's stash");
	EXPECT_EQ(Report.PutAway, std::vector<FString> { FString("/Project/Склад/a.txt") });
}

// A copy has no second name on a disk that gives none. Then the last one of it is what somebody ends the operation without.
TEST_F(OpWatchTest_T, NobodyIsPromisedACopyThatHasNoSecondName)
{
	for (const bool bNames : { true, false })
	{
		SCOPED_TRACE(bNames);
		PrepareImport();
		Tree->Writer->SetStopAfterStepForTest(kImported);
		const SAssetOp op = MakeImport();
		EXPECT_NE(Run(op).Error, EVcsError::None);
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		if (!bNames)
		{
			EXPECT_TRUE(platform::RemoveFile(GetFolder(op) / "second-3"));
		}
		EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/Склад")));
		SAssetWriteReport started;
		FString error;
		EXPECT_FALSE(Tree->Writer->FinishByItself(started, &error));
		EXPECT_EQ(
			error,
			bNames
				? "files that it had written are gone, and \"Retry\" and \"Abandon\" both bring back those that are nowhere "
					"else"
				: "files that it had written are gone");
		SOpJournalEntry left;
		EXPECT_TRUE(Tree->Writer->Abandon(left, started, &error)) << error.CStr();
		EXPECT_EQ(Tree->Exists(GetPath("Склад", 1u)), bNames);
	}
}

// Of what the operation has made where nothing was, any state that the stash has is a later one: its name is enough. Of what it
// has replaced the stash may have the file from before, so its last bytes are written for the VCS to compare. Never into a file
// that has that name already.
TEST_F(OpWatchTest_T, OnlyWhatWasReplacedIsAskedForByWhatWasWritten)
{
	PrepareImport();
	Tree->Writer->SetStopAfterStepForTest(kImported);
	const SAssetOp op = MakeImport();
	EXPECT_NE(Run(op).Error, EVcsError::None);
	Tree->Writer = Tree->MakeWriter(true, &Provider);
	EXPECT_TRUE(platform::RemoveFile(GetFolder(op) / "second-3"));
	EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/Склад")));
	Tree->Write("/Project/чужий.txt", "чужий");
	const std::filesystem::path name = GetFolder(op) / "second-5";
	ASSERT_TRUE(platform::LinkOrCopyFile(Tree->Abs("/Project/чужий.txt"), name));
	const FString replaced = FString::FromPath(Tree->Abs("/Project/Склад/a.txt"));
	uint32 byBytes = 0u;
	Provider.OnFiles = [&] (std::span<const VcsMissing_D> Files)
	{
		for (const VcsMissing_D& file : Files)
		{
			SCOPED_TRACE(file.File.CStr());
			if (file.File != replaced)
			{
				EXPECT_FALSE(file.bNew);
				EXPECT_EQ(file.LastName.IsEmpty(), !file.File.EndsWith("0.txt"));
				continue;
			}
			EXPECT_EQ(file.bNew, file.LastName.IsEmpty());
			if (!file.LastName.IsEmpty())
			{
				++byBytes;
				EXPECT_EQ(platform::ReadFileText(file.LastName.ToPath()).value_or(FString()), "нове");
			}
		}
	};
	SOpJournalEntry left;
	SAssetWriteReport ended;
	FString error;
	EXPECT_TRUE(Tree->Writer->Abandon(left, ended, &error)) << error.CStr();
	EXPECT_GE(byBytes, 1u);
	EXPECT_EQ(Tree->Read("/Project/Склад/a.txt"), "нове");
	EXPECT_EQ(Tree->Read("/Project/Склад/n.txt"), "новий");
	EXPECT_EQ(Tree->Read("/Project/чужий.txt"), "чужий");
	EXPECT_FALSE(platform::Stat(name).has_value());
	EXPECT_FALSE(Tree->Exists(GetPath("Склад", 1u))) << "nobody has the second copy any more";
	EXPECT_FALSE(Tree->Exists(GetPath("Склад", 1u) + ".meta")) << "and its meta does not come back alone";
}

// No process ended: nobody waited any longer for the command, which had listed the files before they came. Or it has them, and
// then nothing comes back before a person has decided about the stash.
TEST_F(OpWatchTest_T, AStashThatOutlastsAnImportTakesNothingOfItForGood)
{
	for (const bool bHas : { false, true })
	{
		SCOPED_TRACE(bHas);
		PrepareImport();
		Provider.PatienceMs = 60u;
		Provider.OnLook = [&]
		{
			if (CountImported() == kImported && Provider.Activity == VcsActivity_E::Quiet)
			{
				Provider.Write(VcsActivity_E::Rewriting);
			}
		};
		EXPECT_NE(Run(MakeImport()).Error, EVcsError::None);
		EXPECT_TRUE(Report.bAsksPerson);
		EXPECT_TRUE(Report.WhyUnfinished.StartsWith("Git is changing files, and has not come to an end"))
			<< Report.WhyUnfinished.CStr();
		ASSERT_EQ(CountImported(), kImported);
		const std::filesystem::path folder = Tree->Abs("/Project/Склад");
		for (const FStringView name : { "0.txt", "0.txt.meta", "1.txt", "1.txt.meta", "n.txt", "a.txt" })
		{
			if (bHas)
			{
				Provider.PutAway.insert(FString::FromPath(folder / name.ToPath()));
			}
		}
		EXPECT_TRUE(platform::RemoveTree(folder));
		EXPECT_TRUE(platform::RemoveFile(Tree->Abs(GetPath("Bulk", 0u))));
		EXPECT_TRUE(platform::RemoveFile(Tree->Abs(GetPath("Bulk", 1u))));
		Provider.OnLook = nullptr;
		Provider.PatienceMs = 20000u;
		Provider.Write(VcsActivity_E::Quiet);
		SAssetWriteReport retried;
		FString error;
		if (bHas)
		{
			EXPECT_FALSE(Tree->Writer->RollForward(retried, &error));
			EXPECT_EQ(error, "6 of 7 files are in Git's stash: take them out first (git stash pop), then retry");
			EXPECT_EQ(CountImported(), 0u);
			Provider.PutAway.clear();   // dropped, and the person asks for the files all the same
		}
		EXPECT_TRUE(Tree->Writer->RollForward(retried, &error)) << error.CStr();
		EXPECT_EQ(CountImported(), kImported);
		EXPECT_TRUE(Tree->Exists("/Project/z.txt"));
		EXPECT_TRUE(retried.Whys.empty()) << retried.Whys.front().CStr();
	}
}

// A retry that has brought files back is an operation like any other: what a command does to them then is seen.
TEST_F(OpWatchTest_T, WhatARetryHasBroughtBackIsLookedAfterLikeTheRest)
{
	for (const bool bHas : { false, true })
	{
		SCOPED_TRACE(bHas);
		PrepareImport();
		Tree->Writer->SetStopAfterStepForTest(kImported);
		EXPECT_NE(Run(MakeImport()).Error, EVcsError::None);
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/Склад")));
		if (!bHas)
		{
			EXPECT_TRUE(platform::RemoveFile(Tree->Abs(GetPath("Bulk", 1u))));
		}
		bool bTaken = false;
		Provider.OnLook = [&]
		{
			if (!bTaken && Tree->Writer->GetStepsDone() != 0u)   // of the first meta: the files that it takes are still to come
			{
				bTaken = true;
				Provider.Play(VcsActivity_E::Rewriting, 2u, [&]
				{
					for (const FString& path : { GetPath("Склад", 1u), GetPath("Склад", 1u) + ".meta" })
					{
						EXPECT_TRUE(platform::RemoveFile(Tree->Abs(path)));
						if (bHas)
						{
							Provider.PutAway.insert(FString::FromPath(Tree->Abs(path)));
						}
					}
				});
			}
		};
		SAssetWriteReport retried;
		EXPECT_FALSE(Tree->Writer->RollForward(retried));
		Provider.OnLook = nullptr;
		EXPECT_TRUE(bTaken);
		EXPECT_EQ(
			retried.WhyUnfinished,
			bHas
				? "Git changed files while they were being written. 4 of 7 files are written, 6 that Git had removed were put "
					"back, 2 are in Git's stash"
				: "Git changed files while they were being written. 6 of 7 files are written, 6 that Git had removed were put "
					"back");
		EXPECT_EQ(CountImported(), bHas ? kImported - 2u : kImported) << "no file is there and in the stash";
		if (bHas)
		{
			Provider.PutAway.clear();   // popped
			Tree->Write(GetPath("Склад", 1u), GetText(1u));
			Tree->Write(GetPath("Склад", 1u) + ".meta", "мета 1");
		}
		FString error;
		EXPECT_TRUE(Tree->Writer->RollForward(retried, &error)) << error.CStr();
		EXPECT_EQ(CountImported(), kImported);
		EXPECT_TRUE(Tree->Exists("/Project/z.txt"));
	}
}

// `git clean -fd` takes the folders that are empty now. The operation had made one of them, and there is nothing to bring back.
TEST_F(OpWatchTest_T, AFolderThatTheOperationHadMadeIsMadeAgainWithTheOneThatItWasIn)
{
	for (const bool bAsked : { true, false })
	{
		SCOPED_TRACE(bAsked);
		SetBack();
		platform::RemoveTree(Tree->Abs("/Project/Ряд"));
		ASSERT_TRUE(platform::MakeFolder(Tree->Abs("/Project/Ряд")));
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		Tree->Writer->SetStopAfterStepForTest(1u);
		EXPECT_NE(
			Run(MakeOp({
				PathStep(EAssetOpStep::MakeFolder, "/Project/Ряд/Нова"),
				CopyStep(GetPath("Bulk", 0u), "/Project/Ряд/Нова/0.txt", GetText(0u))
			})).Error,
			EVcsError::None);
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/Ряд")));
		SAssetWriteReport finished;
		FString error;
		EXPECT_TRUE(
			bAsked ? Tree->Writer->RollForward(finished, &error) : Tree->Writer->FinishByItself(finished, &error))
			<< error.CStr();
		EXPECT_EQ(Tree->Read("/Project/Ряд/Нова/0.txt"), bAsked ? GetText(0u) : FString())
			<< "a start cannot tell the command from a person who wants the folder no more";
		EXPECT_EQ(finished.Whys.empty(), bAsked);
	}
}

// A file on its way back is in no list of a command that looked at its old place before and at its new one after.
TEST_F(OpWatchTest_T, AFileOnItsWayBackThatACommandTakesGetsItsOldPlace)
{
	for (const bool bWaits : { true, false })
	{
		SCOPED_TRACE(bWaits);
		SetBack();
		Provider.PatienceMs = bWaits ? 20000u : 60u;
		uint32 seen = 0u;
		Provider.OnReady = [&] (size_t File)
		{
			if (File == 4u && ++seen == 2u)   // 5 is back, 4 follows
			{
				if (bWaits)
				{
					Take("Bulk", 5u, false);
				}
				Provider.Write(bWaits ? VcsActivity_E::Quiet : VcsActivity_E::Rewriting);
			}
		};
		EXPECT_NE(RunWithTheSeventhHeld().Error, EVcsError::None);
		EXPECT_EQ(seen, 2u);
		EXPECT_TRUE(Report.bAsksPerson);
		EXPECT_STREQ(Where().CStr(), "NNNNOOOO");
		if (bWaits)
		{
			EXPECT_EQ(Report.PutBack, std::vector<FString> { "/Project/Bulk/5.txt" });
		}
		else
		{
			Take("Bulk", 5u, false);   // the command goes on when nobody looks any more
			Provider.Write(VcsActivity_E::Quiet);
		}
		SOpJournalEntry left;
		SAssetWriteReport ended;
		FString error;
		Provider.PatienceMs = 20000u;
		EXPECT_TRUE(Tree->Writer->Abandon(left, ended, &error)) << error.CStr();
		EXPECT_STREQ(Where().CStr(), "NNNNOOOO");
	}
}

TEST_F(OpWatchTest_T, WhatWentBackIsLookedForOnceMore)
{
	for (const bool bHas : { false, true })
	{
		SCOPED_TRACE(bHas);
		SetBack();
		bool bPlayed = false;
		bool bMoved = false;
		Provider.WrittenAt = PlayedProvider_T::Clock_T::now();
		Provider.OnLook = [&]
		{
			bMoved = bMoved || Where() == "NNNNNNOO";
			if (bMoved && !bPlayed && Where() == "OOOOOOOO")
			{
				bPlayed = true;
				Provider.Play(VcsActivity_E::Rewriting, 2u, [&] { Take("Bulk", 3u, bHas); });
			}
		};
		const SVcsResult result = RunWithTheSeventhHeld();
		EXPECT_NE(result.Error, EVcsError::None);
		EXPECT_TRUE(bPlayed);
		EXPECT_STREQ(Where().CStr(), bHas ? "OOO-OOOO" : "OOOOOOOO");
		EXPECT_EQ(result.Message.Find("Git changed files") != FStringView::NotFound, bHas) << result.Message.CStr();
		EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value()) << "nothing of it is left to finish";
	}
}

// The command goes on for longer than anybody waits: the move is not given up with its undo folder.
TEST_F(OpWatchTest_T, WhatWentBackHasItsSecondNameForAsLongAsACommandIsAtWork)
{
	bool bMoved = false;
	Provider.WrittenAt = PlayedProvider_T::Clock_T::now();
	Provider.OnLook = [&]
	{
		bMoved = bMoved || Where() == "NNNNNNOO";
		if (bMoved && Where() == "OOOOOOOO" && Provider.Activity == VcsActivity_E::Quiet)
		{
			Provider.PatienceMs = 60u;
			Provider.Write(VcsActivity_E::Rewriting);
		}
	};
	EXPECT_NE(RunWithTheSeventhHeld().Error, EVcsError::None);
	EXPECT_STREQ(Where().CStr(), "OOOOOOOO");
	EXPECT_TRUE(Report.bAsksPerson);
	Take("Bulk", 3u, false);
	Provider.OnLook = nullptr;
	Provider.PatienceMs = 20000u;
	Provider.Write(VcsActivity_E::Quiet);
	SOpJournalEntry left;
	SAssetWriteReport ended;
	FString error;
	EXPECT_TRUE(Tree->Writer->Abandon(left, ended, &error)) << error.CStr();
	EXPECT_STREQ(Where().CStr(), "OOOOOOOO");
}

// A stash takes the files away when nothing is seen of it any more, and it may have been at work for long before.
TEST_F(OpWatchTest_T, WhatACommandTakesBehindItsLastWriteIsPutBack)
{
	for (const bool bWhilePuttingBack : { false, true })
	{
		SCOPED_TRACE(bWhilePuttingBack);
		SetBack();
		enum class Phase_E : uint8
		{
			Moves,
			Lost,
			Works,
			Ended,
			Taken
		};
		Phase_E phase = Phase_E::Moves;
		PlayedProvider_T::Clock_T::time_point since;
		const auto go = [&] (Phase_E Next)
		{
			phase = Next;
			since = PlayedProvider_T::Clock_T::now();
		};
		const auto isAfter = [&] (uint32 Ms)
		{
			return PlayedProvider_T::Clock_T::now() - since >= std::chrono::milliseconds(Ms);
		};
		Provider.OnLook = [&]
		{
			if (phase == Phase_E::Moves && bWhilePuttingBack && Where() == "NNNNNNNN")
			{
				go(Phase_E::Lost);
				Take("BulkA", 1u, false);
				Provider.Write(VcsActivity_E::Quiet);
			}
			else if ((phase == Phase_E::Moves || phase == Phase_E::Lost) && Where() == "NNNNNNNN")
			{
				go(Phase_E::Works);
				Provider.Write(VcsActivity_E::Rewriting);
			}
			else if (phase == Phase_E::Works && isAfter(1200u))
			{
				go(Phase_E::Ended);
				Provider.Write(VcsActivity_E::Quiet);
			}
			else if (phase == Phase_E::Ended && isAfter(300u))
			{
				go(Phase_E::Taken);
				Take("BulkA", 2u, false);
			}
		};
		const SVcsResult result = Run(MakeMoves());
		EXPECT_EQ(phase, Phase_E::Taken) << "it was waited for";
		EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
		EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
	}
}

// Beside a lock that stays nobody knows whether the command is over: what it takes later is looked for all the same.
TEST_F(OpWatchTest_T, WhatIsTakenBesideALockThatStaysIsLookedForWhenAPersonDecides)
{
	Provider.PatienceMs = 1500u;
	bool bLocked = false;
	Provider.OnLook = [&]
	{
		if (!bLocked && Where() == "NNNNNNNN")
		{
			bLocked = true;
			Provider.Write(VcsActivity_E::Locked);
			Take("BulkA", 2u, false);
			Tree->Write(GetPath("Bulk", 2u), GetText(2u));
		}
	};
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	EXPECT_STREQ(Where().CStr(), "NNONNNNN");
	EXPECT_TRUE(Report.bAsksPerson);
	Take("BulkA", 5u, false);
	Provider.OnLook = nullptr;
	Provider.Write(VcsActivity_E::Quiet);
	SOpJournalEntry left;
	SAssetWriteReport ended;
	FString error;
	EXPECT_TRUE(Tree->Writer->Abandon(left, ended, &error)) << error.CStr();
	EXPECT_STREQ(Where().CStr(), "NNONNNNN");
}

// A git that crashed leaves its lock, and no wait ends then: only a person can tell, and has to know which file it is.
TEST_F(OpWatchTest_T, ALockThatStaysIsNamedToWhoeverWaits)
{
	constexpr FStringView kSaid = ". If no git is running, delete 'P:/x/.git/index.lock'";
	Provider.PatienceMs = 60u;
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 4u)
		{
			Provider.Write(VcsActivity_E::Locked);
		}
	};
	const SVcsResult stopped = Run(MakeMoves());
	Provider.OnFile = nullptr;
	EXPECT_TRUE(stopped.Message.EndsWith(kSaid)) << stopped.Message.CStr();
	EXPECT_TRUE(Tree->Writer->GetWhyItWaits().EndsWith(kSaid)) << Tree->Writer->GetWhyItWaits().CStr();

	// Nor does a retry get further, whatever it waits for first.
	for (const bool bGone : { false, true })
	{
		if (bGone)
		{
			Take("BulkA", 1u, false);
		}
		SAssetWriteReport retried;
		FString error;
		EXPECT_FALSE(Tree->Writer->RollForward(retried, &error));
		EXPECT_TRUE(error.StartsWith("Git is changing files, and has not come to an end")) << error.CStr();
		EXPECT_TRUE(error.Contains(kSaid)) << error.CStr();
	}

	Provider.Write(VcsActivity_E::Quiet);
	Provider.PatienceMs = 20000u;
	SAssetWriteReport retried;
	FString error;
	EXPECT_TRUE(Tree->Writer->RollForward(retried, &error)) << error.CStr();
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
}

TEST_F(OpWatchTest_T, AFileThatStaysHeldEndsTheMoveWhateverIsWrittenMeanwhile)
{
	uint32 tries = 0u;
	std::optional<HeldFile_T> held;
	Provider.OnReady = [&] (size_t File)
	{
		if (File != 3u)
		{
			return;
		}
		if (++tries == 1u)
		{
			held.emplace(Tree->Abs(GetPath("Bulk", 3u)));
		}
		else if (tries == 8u)
		{
			held.reset();   // it would go on for ever
		}
		Provider.Write(VcsActivity_E::Quiet);
	};
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	held.reset();
	EXPECT_EQ(tries, 3u);
	EXPECT_STREQ(Where().CStr(), "OOOOOOOO");
	EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
}

// Most programs save into a new file and give it the name of the old one.
TEST_F(OpWatchTest_T, AProgramThatSavesAFileAnewMeanwhileIsNoCommand)
{
	bool bPlayed = false;
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 4u && !bPlayed)
		{
			bPlayed = true;
			EXPECT_TRUE(platform::WriteFileAtomic(Tree->Abs(GetPath("BulkA", 1u)), FStringView("збережено")));
			EXPECT_TRUE(platform::WriteFileAtomic(Tree->Abs(GetPath("Bulk", 6u)), FStringView("і це")));
			Provider.Play(VcsActivity_E::Locked, 2u, [] {});
		}
	};
	const SAssetOp op = MakeMoves();
	const SVcsResult result = Run(op);
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_TRUE(bPlayed);
	EXPECT_STREQ(Tree->Read(GetPath("BulkA", 1u)).CStr(), "збережено");
	EXPECT_STREQ(Tree->Read(GetPath("BulkA", 6u)).CStr(), "і це");
	EXPECT_STREQ(Where().CStr(), "N-NNNN-N");
	for (const uint32 file : { 1u, 6u })
	{
		EXPECT_TRUE(
			platform::GetFileIdentity(GetFolder(op) / FString::Format("second-{}", file).ToPath())
			== platform::GetFileIdentity(Tree->Abs(GetPath("BulkA", file))))
			<< "what would be put back is what was saved";
	}
}

// `git checkout -- .`: a new file in the place of the one that the operation has written, with what that one had replaced.
TEST_F(OpWatchTest_T, ACommandThatTakesAWriteBackIsNoSaving)
{
	Tree->Write("/Project/a.txt", "старе");
	Tree->Write("/Project/b.txt", "старе");
	bool bPlayed = false;
	Provider.OnLook = [&]
	{
		if (!bPlayed && Tree->Read("/Project/a.txt") == "нове")
		{
			bPlayed = true;
			EXPECT_TRUE(platform::WriteFileAtomic(Tree->Abs("/Project/a.txt"), FStringView("старе")));
			Provider.Write(VcsActivity_E::Quiet);
		}
	};
	EXPECT_NE(
		Run(MakeOp({ RewriteStep("/Project/a.txt", "нове", "старе"), RewriteStep("/Project/b.txt", "нове", "старе") }))
			.Error,
		EVcsError::None);
	EXPECT_TRUE(bPlayed);
	EXPECT_TRUE(Report.bAsksPerson);
	EXPECT_STREQ(Tree->Read("/Project/b.txt").CStr(), "старе");
}

TEST_F(OpWatchTest_T, AFolderThatWasMadeForNothingLeavesNothingToDecide)
{
	SAssetOp op = MakeMoves();
	op.Steps.insert(op.Steps.begin(), PathStep(EAssetOpStep::MakeFolder, "/Project/BulkA"));
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 0u && Provider.PutAway.empty())
		{
			EXPECT_TRUE(platform::Stat(Tree->Abs("/Project/BulkA")).has_value());
			Provider.Play(VcsActivity_E::Rewriting, 2u, [&] { Stash(0u); });
		}
	};
	const SVcsResult result = Run(op);
	EXPECT_NE(result.Message.Find("Git changed files"), FStringView::NotFound) << result.Message.CStr();
	EXPECT_EQ(Provider.PutAway.size(), kFiles);
	EXPECT_FALSE(Report.bLeftUnfinished);
	EXPECT_FALSE(Report.bAsksPerson);
	EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
	EXPECT_FALSE(platform::Stat(Tree->Abs("/Project/BulkA")).has_value());
}

// The editor closes while a move that failed goes back, beside a command that has just taken one of its files.
TEST_F(OpWatchTest_T, AProcessThatEndsKeepsTheLastNameOfAFileOnItsWayBack)
{
	const SAssetOp op = MakeMoves();
	std::optional<HeldFile_T> held;
	SAssetCommandResult left;
	bool bMoved = false;
	bool bTaken = false;
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 6u && !held.has_value())
		{
			held.emplace(Tree->Abs(GetPath("Bulk", 6u)));
		}
	};
	{
		jobs::CWorkerPool pool;
		const uint64 group = pool.CreateCancelGroup();
		Provider.OnLook = [&]
		{
			bMoved = bMoved || Where() == "NNNNNNOO";
			if (bMoved && !bTaken && Where() == "OOOOOOOO")
			{
				bTaken = true;
				Take("Bulk", 3u, false);
				Provider.Write(VcsActivity_E::Rewriting);
				pool.Cancel(group);
			}
		};
		(void)pool.Submit(jobs::EWorkPriority::Normal, group, [&] { left = RunAssetOp(*Tree->Writer, op); });
		EXPECT_TRUE(test::WaitUntil([&]
		{
			pool.PumpCompletions();
			return pool.IsIdle();
		}));
	}
	EXPECT_TRUE(bTaken);
	EXPECT_STREQ(Where().CStr(), "OOO-OOOO");
	EXPECT_TRUE(left.Report.bLeftUnfinished) << "given up, it would take its undo folder with it, and the file";
	held.reset();
	Provider.OnFile = nullptr;
	Provider.OnLook = nullptr;
	Provider.Write(VcsActivity_E::Quiet);
	FString error;
	EXPECT_TRUE(Tree->Writer->RollForward(&error)) << error.CStr();
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
}

// To compare files with a stash takes a while. Nobody waits for that who closes the editor, and what was not compared is
// neither put back, since the stash may have it, nor told as gone: the next start looks again.
TEST_F(OpWatchTest_T, WhoClosesTheEditorDoesNotWaitForTheStashToBeCompared)
{
	enum class Asked_E : uint8
	{
		ByTheRun,
		ByAbandon,
		ByRetry,
		Count
	};
	for (uint8 asked = 0u; asked < static_cast<uint8>(Asked_E::Count); ++asked)
	{
		SCOPED_TRACE(asked);
		SetBack();
		std::atomic<bool> bCloses = false;
		Tree->Writer = Tree->MakeWriter(true, &Provider, nullptr, &bCloses);
		std::chrono::milliseconds waited(0);
		uint32 questions = 0u;
		const auto compare = [&] (const std::function<bool()>& ShouldStop)
		{
			++questions;
			bCloses = true;
			const auto began = PlayedProvider_T::Clock_T::now();
			(void)test::WaitUntil([&] { return ShouldStop && ShouldStop(); }, std::chrono::seconds(3));
			waited += std::chrono::duration_cast<std::chrono::milliseconds>(PlayedProvider_T::Clock_T::now() - began);
		};
		const auto take = [&]
		{
			Take("BulkA", 1u, false);
			Take("BulkA", 2u, false);
		};
		SOpJournalEntry left;
		FString error;
		if (static_cast<Asked_E>(asked) == Asked_E::ByTheRun)
		{
			Provider.OnAsk = compare;
			Provider.OnFile = [&] (size_t File)
			{
				if (File == 4u)
				{
					Provider.Play(VcsActivity_E::Rewriting, 5u, take);
				}
			};
			EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
			EXPECT_TRUE(Report.bLeftUnfinished);
			EXPECT_FALSE(Report.bAsksPerson) << "nobody knows yet what there is to decide";
		}
		else
		{
			Tree->Writer->SetStopAfterStepForTest(4u);
			EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
			Tree->Writer = Tree->MakeWriter(true, &Provider, nullptr, &bCloses);
			take();
			Provider.OnAsk = compare;
			EXPECT_FALSE(
				static_cast<Asked_E>(asked) == Asked_E::ByRetry
					? Tree->Writer->RollForward(Report, &error)
					: Tree->Writer->Abandon(left, Report, &error));
			EXPECT_EQ(error, "this process ends");
		}
		EXPECT_EQ(questions, 1u);
		EXPECT_LT(waited, std::chrono::milliseconds(500));
		EXPECT_STREQ(Where().CStr(), "N--NOOOO");
		ASSERT_TRUE(Tree->Writer->GetUnfinished().has_value());

		Provider.OnAsk = nullptr;
		Provider.OnFile = nullptr;
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		EXPECT_EQ(
			Tree->Writer->GetWhyItWaits(),
			"files that it had moved are gone, and \"Retry\" and \"Abandon\" both bring back those that are nowhere else");
		SAssetWriteReport ended;
		EXPECT_TRUE(Tree->Writer->Abandon(left, ended, &error)) << error.CStr();
		EXPECT_STREQ(Where().CStr(), "NNNNOOOO");
	}
}

// A command that is at work when a person ends the operation has listed the files already, and takes them away later.
TEST_F(OpWatchTest_T, TheEndOfAnOperationWaitsForACommandThatIsAtWork)
{
	for (const bool bStopped : { false, true })
	{
		SCOPED_TRACE(bStopped ? "it had stopped for the command" : "its process had ended");
		SetBack();
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		if (bStopped)
		{
			Provider.PatienceMs = 60u;
			Provider.OnFile = [&] (size_t File)
			{
				if (File == 4u)
				{
					Provider.Write(VcsActivity_E::Rewriting);
				}
			};
		}
		else
		{
			Tree->Writer->SetStopAfterStepForTest(4u);
		}
		EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
		ASSERT_STREQ(Where().CStr(), "NNNNOOOO");
		Provider.OnFile = nullptr;
		Provider.PatienceMs = 20000u;

		bool bTaken = false;
		const auto take = [&]
		{
			if (!std::exchange(bTaken, true))
			{
				Take("BulkA", 2u, false);
			}
		};
		Provider.Play(VcsActivity_E::Rewriting, 3u, take);
		SOpJournalEntry left;
		SAssetWriteReport ended;
		FString error;
		EXPECT_TRUE(Tree->Writer->Abandon(left, ended, &error)) << error.CStr();
		take();   // whether anybody waits for it or not
		EXPECT_STREQ(Where().CStr(), "NNNNOOOO");
		EXPECT_EQ(ended.PutBack, std::vector<FString> { "/Project/BulkA/2.txt" });
		EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
	}
}

// Everything was looked for when the operation stopped. A command that comes then has its own list of what is there.
TEST_F(OpWatchTest_T, WhatACommandTakesWhileAnOperationEndsIsLookedForAlsoWhereAllWasFoundBefore)
{
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 4u)
		{
			Provider.Play(VcsActivity_E::Rewriting, 5u, [&] { Stash(3u); });
		}
	};
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	ASSERT_STREQ(Where().CStr(), "---N----");
	Provider.OnFile = nullptr;
	Provider.Play(VcsActivity_E::Rewriting, 3u, [&] { Take("BulkA", 3u, false); });
	SOpJournalEntry left;
	SAssetWriteReport ended;
	FString error;
	EXPECT_TRUE(Tree->Writer->Abandon(left, ended, &error)) << error.CStr();
	Provider.OnLook = nullptr;
	EXPECT_STREQ(Where().CStr(), "---N----");
	EXPECT_EQ(ended.PutBack, std::vector<FString> { "/Project/BulkA/3.txt" });
	EXPECT_EQ(ended.PutAway.size(), 7u);
}

TEST_F(OpWatchTest_T, AnOperationDoesNotEndWhileACommandGoesOn)
{
	Tree->Writer->SetStopAfterStepForTest(4u);
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	Provider.PatienceMs = 60u;
	Provider.Write(VcsActivity_E::Rewriting);
	SOpJournalEntry left;
	SAssetWriteReport ended;
	FString error;
	EXPECT_FALSE(Tree->Writer->Abandon(left, ended, &error));
	EXPECT_EQ(error, "Git is still changing files: try again when it is done");
	EXPECT_TRUE(Tree->Writer->GetUnfinished().has_value());

	// A lock may be one that a git which crashed has left, and nobody could end the operation as long as it stays.
	Provider.Write(VcsActivity_E::Locked);
	EXPECT_TRUE(Tree->Writer->Abandon(left, ended, &error)) << error.CStr();
	EXPECT_STREQ(Where().CStr(), "NNNNOOOO");
	EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
}

// The files of an operation whose process ended are gone, and nobody has said so yet: no matter what they are.
TEST_F(OpWatchTest_T, AnAbandonedOperationPutsBackWhatItHadMadeToo)
{
	Tree->Write("/Project/a.txt", "старе");
	Tree->Writer->SetStopAfterStepForTest(5u);
	EXPECT_NE(
		Run(MakeOp({
			PathStep(EAssetOpStep::MakeFolder, "/Project/Copies"),
			CopyStep(GetPath("Bulk", 0u), "/Project/Copies/0.txt", GetText(0u)),
			WriteStep("/Project/Copies/0.txt.meta", "мета"), WriteStep("/Project/n.txt", "новий"),
			RewriteStep("/Project/a.txt", "нове", "старе"), WriteStep("/Project/z.txt", "ніколи")
		})).Error,
		EVcsError::None);
	EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/Copies")));
	EXPECT_TRUE(platform::RemoveFile(Tree->Abs("/Project/n.txt")));
	Tree->Write("/Project/a.txt", "чуже");
	SOpJournalEntry left;
	SAssetWriteReport ended;
	FString error;
	EXPECT_TRUE(Tree->Writer->Abandon(left, ended, &error)) << error.CStr();
	EXPECT_STREQ(Tree->Read("/Project/Copies/0.txt").CStr(), GetText(0u).CStr());
	EXPECT_STREQ(Tree->Read("/Project/Copies/0.txt.meta").CStr(), "мета");
	EXPECT_STREQ(Tree->Read("/Project/n.txt").CStr(), "новий");
	EXPECT_STREQ(Tree->Read("/Project/a.txt").CStr(), "чуже") << "never over a file that is there";
	EXPECT_FALSE(Tree->Exists("/Project/z.txt")) << "it had not come to that one";
	EXPECT_EQ(ended.PutBack.size(), 3u);
}

// Behind its last write a stash takes the files away without a further sign.
TEST_F(OpWatchTest_T, WhatIsGoneBehindTheLastFileIsSeenThoughNothingWasWritten)
{
	bool bTaken = false;
	Provider.OnLook = [&]
	{
		if (!bTaken && Where() == "NNNNNNNN")
		{
			bTaken = true;
			Take("BulkA", 3u, false);
		}
	};
	const SVcsResult result = Run(MakeMoves());
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_TRUE(bTaken);
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
}

// The drive answers nobody for a second and more: neither did the command get on in that time.
TEST_F(OpWatchTest_T, AnAnswerThatTookLongIsNoRest)
{
	Provider.WrittenAt = PlayedProvider_T::Clock_T::now();   // the command lists the files
	std::optional<PlayedProvider_T::Clock_T::time_point> answered;
	bool bTaken = false;
	Provider.OnLook = [&]
	{
		if (!answered.has_value() && Where() == "NNNNNNNN")
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1300));
			answered = PlayedProvider_T::Clock_T::now();
		}
		else if (answered.has_value() && !bTaken
			&& PlayedProvider_T::Clock_T::now() - *answered >= std::chrono::milliseconds(300))
		{
			Provider.Play(VcsActivity_E::Rewriting, 2u, [&]
			{
				bTaken = true;
				Take("BulkA", 2u, false);
			});
		}
	};
	const SVcsResult result = Run(MakeMoves());
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_TRUE(bTaken) << "the operation ended before the command could show itself";
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
}

TEST_F(OpWatchTest_T, AFirstAnswerThatTookLongKeepsNobodyWaiting)
{
	bool bAnswered = false;
	Provider.OnLook = [&]
	{
		if (!std::exchange(bAnswered, true))
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(120));
		}
	};
	const PlayedProvider_T::Clock_T::time_point began = PlayedProvider_T::Clock_T::now();
	EXPECT_EQ(Run(MakeMoves()).Error, EVcsError::None);
	EXPECT_LT(PlayedProvider_T::Clock_T::now() - began, std::chrono::milliseconds(900)) << "git was quiet for an hour";
}

// The lifecycle makes new metas again as soon as it can: that is nothing to ask a person about.
TEST_F(OpWatchTest_T, NewMetasThatACommandTakesLeaveNothingToDecide)
{
	for (const bool bReplay : { false, true })
	{
		SCOPED_TRACE(bReplay);
		std::vector<SAssetOpStep> steps;
		for (uint32 file = 0u; file < 4u; ++file)
		{
			steps.push_back(WriteStep(GetPath("Bulk", bReplay ? file + 4u : file) + ".meta", "$version: 1\n"));
		}
		const FString first = steps.front().Path;
		const FString second = steps[1u].Path;
		const SAssetOp op = MakeOp(std::move(steps));
		if (bReplay)
		{
			Tree->Writer->SetStopAfterStepForTest(1u);
			EXPECT_NE(Run(op).Error, EVcsError::None);
			Tree->Writer = Tree->MakeWriter(true, &Provider);
		}
		bool bTaken = false;
		Provider.OnLook = [&]
		{
			if (!bTaken && Tree->Exists(bReplay ? second : first))
			{
				bTaken = true;
				Provider.Play(
					VcsActivity_E::Rewriting, 2u,
					[&, first, second] { EXPECT_TRUE(platform::RemoveFile(Tree->Abs(bReplay ? second : first))); });
			}
		};
		if (bReplay)
		{
			FString error;
			EXPECT_TRUE(Tree->Writer->RollForward(Report, &error)) << error.CStr();
		}
		else
		{
			EXPECT_NE(Run(op).Error, EVcsError::None);
		}
		EXPECT_TRUE(bTaken);
		EXPECT_TRUE(Report.bStale) << "it is planned again from what is there now";
		EXPECT_FALSE(Report.bLeftUnfinished);
		EXPECT_FALSE(Report.bAsksPerson);
		EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
		Provider.OnLook = nullptr;
		Provider.Write(VcsActivity_E::Quiet);
		Provider.WrittenAt = PlayedProvider_T::Clock_T::now() - std::chrono::hours(1);
		EXPECT_EQ(
			Run(MakeOp({ WriteStep(FString::Format("/Project/n{}.txt", bReplay ? 1 : 0), "n") })).Error,
			EVcsError::None);
	}
}

// Nor when the process had ended before the command, or a person, took them. The rest is made as it was planned.
TEST_F(OpWatchTest_T, NewMetasThatAreGoneAfterACrashAskNobody)
{
	for (const uint32 stop : { 1u, 2u })
	{
		for (const bool bFileToo : { false, true })
		{
			SCOPED_TRACE(FString::Format("stop {}, file too {}", stop, bFileToo).CStr());
			SetBack();
			const SGuid guids[] = { SGuid::NewRandom(), SGuid::NewRandom() };
			const FString metas[] = { GetPath("Bulk", 0u) + ".meta", GetPath("Bulk", 1u) + ".meta" };
			platform::RemoveFile(Tree->Abs(metas[0]));
			platform::RemoveFile(Tree->Abs(metas[1]));
			Tree->Writer = Tree->MakeWriter(true, &Provider);
			Tree->Writer->SetStopAfterStepForTest(stop);
			EXPECT_NE(
				Run(MakeOp({
					WriteStep(metas[0], test::meta::MakeMetaText(guids[0])),
					WriteStep(metas[1], test::meta::MakeMetaText(guids[1]))
				})).Error,
				EVcsError::None);
			Tree->Writer = Tree->MakeWriter(true, &Provider);
			EXPECT_TRUE(platform::RemoveFile(Tree->Abs(metas[0])));
			if (bFileToo)
			{
				EXPECT_TRUE(platform::RemoveFile(Tree->Abs(GetPath("Bulk", 0u))));
			}
			EXPECT_EQ(Tree->Writer->GetWhyItWaits(), "");
			SAssetWriteReport started;
			FString error;
			EXPECT_TRUE(Tree->Writer->FinishByItself(started, &error)) << error.CStr();
			EXPECT_FALSE(started.bAsksPerson);
			EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
			const std::optional<SAssetMeta> first = Tree->ReadMeta(metas[0]);
			const std::optional<SAssetMeta> second = Tree->ReadMeta(metas[1]);
			EXPECT_EQ(first.has_value(), !bFileToo) << "a meta without its file is nobody's";
			EXPECT_TRUE(bFileToo || (first.has_value() && first->Guid == guids[0]));
			EXPECT_TRUE(second.has_value() && second->Guid == guids[1]);
		}
	}
}

// Nobody saw what the command did: the editor was closed, or its process had ended. The start is the first to look.
TEST_F(OpWatchTest_T, AStartSaysThatFilesAreInTheStash)
{
	std::atomic<bool> bCloses = false;
	Tree->Writer = Tree->MakeWriter(true, &Provider, nullptr, &bCloses);
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 4u)
		{
			Provider.Write(VcsActivity_E::Rewriting);
			bCloses = true;
		}
	};
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	Stash(3u);
	Provider.OnFile = nullptr;
	Provider.Write(VcsActivity_E::Quiet);
	ASSERT_STREQ(Where().CStr(), "--------");

	uint32 questions = 0u;
	Provider.OnAsk = [&questions] (const std::function<bool()>&) { ++questions; };
	Tree->Writer = Tree->MakeWriter(true, &Provider);
	SAssetWriteReport started;
	FString error;
	EXPECT_FALSE(Tree->Writer->FinishByItself(started, &error));
	const FStringView why =
		"files that it had moved are gone. 0 of 8 files are in BulkA, 7 are in Git's stash, 1 is gone";
	EXPECT_TRUE(started.bAsksPerson);
	EXPECT_EQ(error, why);
	EXPECT_EQ(
		Tree->Writer->GetWhyItWaits(),
		"files that it had moved are gone. When it was looked at last, files of it were in Git's stash, and others were gone")
		<< "numbers grow old";
	EXPECT_EQ(questions, 1u);

	// Popped: then the person decides.
	Provider.PutAway.clear();
	for (const uint32 file : { 0u, 1u, 2u, 4u, 5u, 6u, 7u })
	{
		Tree->Write(GetPath(file < 3u ? "BulkA" : "Bulk", file), GetText(file));
	}
	EXPECT_TRUE(Tree->Writer->RollForward(started, &error)) << error.CStr();
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
}

// Without a stash the reason is what the files say, and that is over once a person has put them where they were.
TEST_F(OpWatchTest_T, AStartAsksForTheStashOnlyOnce)
{
	Tree->Writer->SetStopAfterStepForTest(4u);
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	Take("BulkA", 1u, false);
	uint32 questions = 0u;
	Tree->Writer = Tree->MakeWriter(true, &Provider);
	// A start shows nothing meanwhile. An answer that takes longer is left to whoever asks next.
	Provider.OnAsk = [] (const std::function<bool()>& ShouldStop)
	{
		(void)test::WaitUntil(ShouldStop, std::chrono::seconds(3));
	};
	SAssetWriteReport hurried;
	const auto began = PlayedProvider_T::Clock_T::now();
	EXPECT_FALSE(Tree->Writer->FinishByItself(hurried, nullptr, 100u));
	EXPECT_LT(PlayedProvider_T::Clock_T::now() - began, std::chrono::seconds(2));
	EXPECT_GE(hurried.WaitedMs, 99u);   // two clocks in whole milliseconds
	Provider.OnAsk = [&questions] (const std::function<bool()>&) { ++questions; };
	for (uint32 time = 0u; time < 3u; ++time)
	{
		SAssetWriteReport started;
		EXPECT_FALSE(Tree->Writer->FinishByItself(started));
		EXPECT_TRUE(started.WhyUnfinished.View().StartsWith("files that it had moved are gone, and \"Retry\""));
	}
	EXPECT_EQ(questions, 1u);
	Tree->Write(GetPath("BulkA", 1u), GetText(1u));
	SAssetWriteReport started;
	EXPECT_TRUE(Tree->Writer->FinishByItself(started));
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
}

// The files that are back at their old place are compared with what had moved, which may be gigabytes, on the main thread.
TEST_F(OpWatchTest_T, OnlyTheFirstStartComparesTheFilesOfAnUnfinishedMove)
{
	for (const bool bOlder : { false, true })
	{
		SCOPED_TRACE(bOlder);
		SetBack();
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		Tree->Writer->SetStopAfterStepForTest(4u);
		EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
		for (uint32 file = 0u; file < 4u; ++file)
		{
			Take("BulkA", file, false);
			Tree->Write(GetPath("Bulk", file), bOlder ? GetOlderText(file) : GetText(file));
		}
		const FStringView why = bOlder
			? "files that it had moved are gone, with other versions at their old place, and \"Retry\" and \"Abandon\" both "
				"bring back those that are nowhere else"
			: "the files that it had moved are back at their old place";
		uint32 questions = 0u;
		Provider.OnAsk = [&questions] (const std::function<bool()>&) { ++questions; };
		{
			std::vector<std::unique_ptr<HeldFile_T>> held;
			for (uint32 start = 0u; start < 3u; ++start)
			{
				SCOPED_TRACE(start);
				Tree->Writer = Tree->MakeWriter(true, &Provider);
				SAssetWriteReport started;
				FString error;
				EXPECT_FALSE(Tree->Writer->FinishByItself(started, &error));
				EXPECT_EQ(error, why);
				EXPECT_TRUE(started.bAsksPerson);
				EXPECT_EQ(Tree->MakeWriter(false)->GetWhyItWaits(), why);
				for (uint32 file = 0u; file < 4u && start == 0u; ++file)   // from now on nobody can read them
				{
					held.push_back(std::make_unique<HeldFile_T>(Tree->Abs(GetPath("Bulk", file)), std::nullopt, 0u));
				}
			}
		}
		EXPECT_EQ(questions, 1u);
		SAssetWriteReport retried;
		FString error;
		EXPECT_TRUE(Tree->Writer->RollForward(retried, &error)) << error.CStr();
		EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
	}
}

// A start waits for a moment only. It says what it knows by then, and keeps it; whoever retries hears of the stash.
TEST_F(OpWatchTest_T, AStartWhoseTimeIsUpKeepsItsReasonWithoutNumbers)
{
	for (const bool bCloses : { false, true })
	{
		SCOPED_TRACE(bCloses);
		SetBack();
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		Tree->Writer->SetStopAfterStepForTest(4u);
		EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
		for (uint32 file = 0u; file < 4u; ++file)
		{
			Take("BulkA", file, true);
			Tree->Write(GetPath("Bulk", file), GetOlderText(file));
		}
		uint32 questions = 0u;
		Provider.OnAsk = [&questions] (const std::function<bool()>&) { ++questions; };
		std::atomic<bool> bEndsWaits = bCloses;
		Tree->Writer = Tree->MakeWriter(true, &Provider, nullptr, &bEndsWaits);
		const FStringView why =
			"files that it had moved are gone, with other versions at their old place, and \"Retry\" and \"Abandon\" both "
			"bring back those that are nowhere else";
		SAssetWriteReport started;
		FString error;
		EXPECT_FALSE(Tree->Writer->FinishByItself(started, &error, bCloses ? ~0u : 0u));
		EXPECT_EQ(error, why);
		EXPECT_EQ(questions, 0u) << "it had no time to look at the files";

		Tree->Writer = Tree->MakeWriter(true, &Provider);
		EXPECT_FALSE(Tree->Writer->FinishByItself(started, &error));
		EXPECT_EQ(
			error,
			bCloses
				? "files that it had moved are gone, with other versions at their old place. 0 of 8 files are in BulkA, 4 are "
					"in Git's stash"
				: why);
		EXPECT_EQ(questions, bCloses ? 1u : 0u) << "a process that ends keeps nothing";
		EXPECT_FALSE(Tree->Writer->RollForward(started, &error));
		EXPECT_EQ(error, "4 of 8 files are in Git's stash: take them out first (git stash pop), then retry");
		SOpJournalEntry left;
		EXPECT_TRUE(Tree->Writer->Abandon(left, started, &error)) << error.CStr();
	}
}

// Which of the files the stash has is asked once more for the reason that the journal keeps. Git may take long to answer that.
TEST_F(OpWatchTest_T, AStartThatFindsFilesInTheStashAsksAgainWithinItsTime)
{
	std::vector<SAssetOpStep> steps;
	for (uint32 file = 0u; file < kFiles; ++file)
	{
		steps.push_back(FileStep(EAssetOpStep::Trash, GetPath("Bulk", file), GetText(file)));
	}
	const SAssetOp op = MakeOp(std::move(steps));
	FString why;
	ASSERT_TRUE(KeepForUndo(op, Tree->Mounts, GetUndoFolder(Tree->Tree.ProjectDir(), op.Id), why)) << why.CStr();
	Tree->Writer->SetStopAfterStepForTest(4u);
	EXPECT_NE(Run(op).Error, EVcsError::None);
	Take("Bulk", 6u, true);
	uint32 questions = 0u;
	uint32 endless = 0u;
	Provider.OnAsk = [&questions, &endless] (const std::function<bool()>& ShouldStop)
	{
		if (++questions == 1u)
		{
			return;
		}
		const auto began = std::chrono::steady_clock::now();
		while (!ShouldStop() && endless == 0u)
		{
			endless += std::chrono::steady_clock::now() - began > std::chrono::seconds(10) ? 1u : 0u;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	};
	Tree->Writer = Tree->MakeWriter(true, &Provider);
	SAssetWriteReport started;
	FString error;
	EXPECT_FALSE(Tree->Writer->FinishByItself(started, &error, 1000u));
	EXPECT_EQ(error, "1 of 8 files is in Git's stash: take it out first (git stash pop), then retry");
	EXPECT_TRUE(started.bAsksPerson);
	EXPECT_EQ(questions, 2u);
	EXPECT_EQ(endless, 0u) << "a start has no time for that";
}

// To ask for a file that the operation had written over another one, its bytes are written for git to read, which takes a while
// for thousands.
TEST_F(OpWatchTest_T, AStartWhoseTimeIsUpWritesNothingForItsQuestion)
{
	PrepareImport();
	Tree->Writer->SetStopAfterStepForTest(kImported);
	EXPECT_NE(Run(MakeImport()).Error, EVcsError::None);
	EXPECT_TRUE(platform::RemoveFile(Tree->Abs("/Project/Склад/a.txt")));
	Tree->Writer = Tree->MakeWriter(true, &Provider);
	uint32 questions = 0u;
	Provider.OnAsk = [&questions] (const std::function<bool()>&) { ++questions; };
	for (const uint32 longest : { 0u, ~0u })
	{
		SCOPED_TRACE(longest);
		SAssetWriteReport started;
		FString error;
		EXPECT_FALSE(Tree->Writer->FinishByItself(started, &error, longest));
		EXPECT_EQ(
			error,
			"files that it had written are gone, and \"Retry\" and \"Abandon\" both bring back those that are nowhere else");
		EXPECT_EQ(questions, longest == 0u ? 0u : 1u);
	}
}

// What the stash holds would be left out of a move that goes on, and come back at its old place afterwards.
TEST_F(OpWatchTest_T, ARetryIsRefusedWhileTheStashHoldsFilesOfTheMove)
{
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 4u)
		{
			Provider.Play(VcsActivity_E::Rewriting, 5u, [&] { Stash(3u); });
		}
	};
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	ASSERT_STREQ(Where().CStr(), "---N----");
	Provider.OnFile = nullptr;
	Tree->Writer = Tree->MakeWriter(true, &Provider);
	SAssetWriteReport retried;
	FString error;
	EXPECT_FALSE(Tree->Writer->RollForward(retried, &error));
	EXPECT_EQ(error, "7 of 8 files are in Git's stash: take them out first (git stash pop), then retry");
	EXPECT_TRUE(retried.bLeftUnfinished);
	EXPECT_TRUE(retried.bAsksPerson);
	EXPECT_STREQ(Where().CStr(), "---N----");

	// The person has taken out what he wanted, and dropped the stash with the rest.
	Provider.PutAway.clear();
	for (const uint32 file : { 0u, 1u, 2u })
	{
		Tree->Write(GetPath("BulkA", file), GetText(file));
	}
	for (const uint32 file : { 4u, 7u })
	{
		Tree->Write(GetPath("Bulk", file), GetText(file));
	}
	EXPECT_TRUE(Tree->Writer->RollForward(retried, &error)) << error.CStr();
	EXPECT_STREQ(Where().CStr(), "NNNNN--N");
	EXPECT_EQ(retried.Changed, (std::vector<FString> { "/Project/Bulk/5.txt", "/Project/Bulk/6.txt" }));
	ASSERT_EQ(retried.Whys.size(), 2u);
	EXPECT_EQ(retried.Whys[0], "'/Project/Bulk/5.txt' was left as it is: it is gone");
}

// A retry looks twice, and asks for the files that it writes in between.
TEST_F(OpWatchTest_T, ARetryIsRefusedWhenAStashComesBetweenItsTwoLooks)
{
	for (const bool bCheckOut : { true, false })
	{
		SCOPED_TRACE(bCheckOut ? "while the files are checked out" : "right before the second look");
		SetBack();
		platform::RemoveFile(Tree->Abs("/Project/n.txt"));
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		Tree->Writer->SetStopAfterStepForTest(4u);
		SAssetOp op = MakeMoves();
		op.Steps.push_back(WriteStep("/Project/n.txt", "n"));
		EXPECT_NE(Run(op).Error, EVcsError::None);
		Tree->Writer = Tree->MakeWriter(true, &Provider);
		uint32 questions = 0u;
		if (bCheckOut)
		{
			Provider.OnCheckOut = [&] { Stash(kFiles); };
		}
		else
		{
			Take("BulkA", 1u, false);
			Provider.OnAsk = [&] (const std::function<bool()>&)
			{
				if (++questions == 2u)
				{
					Stash(kFiles);
					Provider.PutAway.insert(FString::FromPath(Tree->Abs(GetPath("BulkA", 1u))));
				}
			};
		}
		SAssetWriteReport retried;
		FString error;
		EXPECT_FALSE(Tree->Writer->RollForward(retried, &error));
		Provider.OnAsk = nullptr;
		Provider.OnCheckOut = nullptr;
		EXPECT_EQ(
			error,
			bCheckOut
				? "8 of 8 files are in Git's stash: take them out first (git stash pop), then retry"
				: "1 of 8 files is in Git's stash: take it out first (git stash pop), then retry");
		EXPECT_TRUE(retried.bLeftUnfinished);
		EXPECT_TRUE(retried.bAsksPerson);
		std::vector<FString> stashed;
		for (uint32 file = bCheckOut ? 0u : 1u; file < (bCheckOut ? kFiles : 2u); ++file)
		{
			stashed.push_back(GetPath(file < 4u ? "BulkA" : "Bulk", file));
		}
		EXPECT_EQ(retried.PutAway, stashed) << "where the stash has them";
		EXPECT_STREQ(Where().CStr(), "--------");
		EXPECT_FALSE(Tree->Exists("/Project/n.txt"));
		EXPECT_EQ(
			Tree->Writer->GetWhyItWaits(),
			"Git changed files while they were being moved. When it was looked at last, files of it were in Git's stash");

		Provider.PutAway.clear();   // popped
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			Tree->Write(GetPath(file < 4u ? "BulkA" : "Bulk", file), GetText(file));
		}
		EXPECT_TRUE(Tree->Writer->RollForward(retried, &error)) << error.CStr();
		EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
		EXPECT_TRUE(Tree->Exists("/Project/n.txt"));
	}
}

// Git renames a file that it knows in the case only by a command of its own. What another one wrote meanwhile looks the same.
TEST_F(OpWatchTest_T, ARenameInTheCaseAloneHidesNoCommand)
{
	Tree->Write("/Project/Знак.txt", "знак");
	SAssetOp op = MakeMoves();
	op.Steps.push_back(FileStep(EAssetOpStep::Move, "/Project/Знак.txt", "знак", "/Project/знак.txt"));
	std::optional<PlayedProvider_T::Clock_T::time_point> written;
	Provider.OnReady = [&] (size_t)
	{
		if (!written.has_value() && Where() == "NNNNNNNN")
		{
			Provider.Write(VcsActivity_E::Quiet);
			written = PlayedProvider_T::Clock_T::now();
		}
	};
	bool bTaken = false;
	Provider.OnLook = [&]
	{
		if (written.has_value() && !bTaken
			&& PlayedProvider_T::Clock_T::now() - *written >= std::chrono::milliseconds(300))
		{
			Provider.Play(VcsActivity_E::Rewriting, 2u, [&]
			{
				bTaken = true;
				Take("BulkA", 2u, false);
			});
		}
	};
	const SVcsResult result = Run(op);
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_TRUE(bTaken) << "the operation ended before the command could show itself";
	EXPECT_STREQ(Where().CStr(), "NNNNNNNN");
}

// A retry that a person asked for and that does not get through for a reason of its own: that is what the row has to say, and
// what the person had deleted meanwhile stays deleted.
TEST_F(OpWatchTest_T, ARetryThatFailsSaysWhyAndForgetsNothingThatWasLookedAt)
{
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 4u)
		{
			Provider.Play(VcsActivity_E::Locked, 2u, [&] { Take("BulkA", 1u, false); });
		}
	};
	EXPECT_NE(Run(MakeMoves()).Error, EVcsError::None);
	ASSERT_STREQ(Where().CStr(), "NNNNOOOO");
	Provider.OnFile = nullptr;
	Take("BulkA", 0u, false);
	{
		const HeldFile_T held(Tree->Abs(GetPath("Bulk", 6u)));
		SAssetWriteReport retried;
		EXPECT_FALSE(Tree->Writer->RollForward(retried));
	}
	EXPECT_STREQ(Where().CStr(), "-NNNOOOO");
	const FString why = Tree->Writer->GetWhyItWaits();
	EXPECT_TRUE(why.Contains("'/Project/Bulk/6.txt'")) << why.CStr();
	EXPECT_TRUE(why.EndsWith(". When it was looked at last, files of it were gone")) << why.CStr();
	EXPECT_FALSE(why.Contains("Git changed files")) << why.CStr();
	SOpJournalEntry left;
	SAssetWriteReport ended;
	FString error;
	EXPECT_TRUE(Tree->Writer->Abandon(left, ended, &error)) << error.CStr();
	EXPECT_STREQ(Where().CStr(), "-NNNOOOO");
}

// Then the person has to get at the last name of the file himself.
TEST_F(OpWatchTest_T, AFileThatCannotBePutBackIsNamedWithTheReasonAndItsLastName)
{
	Tree->Writer->SetStopAfterStepForTest(4u);
	const SAssetOp op = MakeMoves();
	EXPECT_NE(Run(op).Error, EVcsError::None);
	EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/BulkA")));
	Tree->Write("/Project/BulkA", "тека стала файлом");
	SOpJournalEntry left;
	SAssetWriteReport ended;
	FString error;
	EXPECT_FALSE(Tree->Writer->Abandon(left, ended, &error));
	EXPECT_TRUE(error.StartsWith(
		"'/Project/BulkA/0.txt' is gone, and could not be put back: Cannot create '/Project/BulkA/0.txt': "))
		<< error.CStr();
	EXPECT_TRUE(error.EndsWith(FString::Format(
		". Its content is in Local/Assets/Undo/{}/second-0", FString::FromPath(GetFolder(op).filename()))))
		<< error.CStr();
	EXPECT_TRUE(Tree->Writer->GetUnfinished().has_value());
}

// `git reset --hard` and `git clean -fd` after a crash between the two. An asset without its meta gets a new identity.
TEST_F(OpWatchPairTest_T, AFileComesBackWithItsMetaThoughTheProcessEndedBetweenTheTwo)
{
	for (const bool bRetry : { true, false })
	{
		for (const bool bKeptOnly : { false, true })
		{
			SCOPED_TRACE(FString::Format("retry {}, kept only {}", bRetry, bKeptOnly).CStr());
			SetPairBack();
			const SAssetOp op = MakePairMove();
			FString why;
			ASSERT_TRUE(!bKeptOnly || KeepForUndo(op, Tree->Mounts, GetFolder(op), why)) << why.CStr();
			EndBefore(op, 1u);
			ASSERT_TRUE(Tree->Exists(kNewFile) && Tree->Exists(kMeta));
			if (bKeptOnly)   // what the undo keeps is all that is left of the meta
			{
				platform::RemoveFile(GetFolder(op) / "second-1");
			}
			platform::RemoveFile(Tree->Abs(kNewFile));
			platform::RemoveFile(Tree->Abs(kMeta));

			SAssetWriteReport ended;
			Finish(bRetry, ended);
			EXPECT_EQ(Tree->Read(kNewFile), kPicture);
			EXPECT_EQ(Tree->Read(kNewMeta), bRetry ? kNewText : kOldText);
			EXPECT_FALSE(Tree->Exists(kFile));
			EXPECT_FALSE(Tree->Exists(kMeta));
			EXPECT_TRUE(ended.Gone.empty());
			EXPECT_EQ(ended.PutBack.size(), bRetry ? 0u : 2u);
		}
	}
}

TEST_F(OpWatchPairTest_T, AMetaWhoseFileIsNowhereStaysAway)
{
	for (const bool bRetry : { true, false })
	{
		SCOPED_TRACE(bRetry);
		SetPairBack();
		const SAssetOp op = MakePairMove();
		FString why;
		ASSERT_TRUE(KeepForUndo(op, Tree->Mounts, GetFolder(op), why)) << why.CStr();
		EndBefore(op, 1u);
		platform::RemoveFile(GetFolder(op) / "second-0");
		platform::RemoveFile(GetFolder(op) / "second-1");
		platform::RemoveFile(Tree->Abs(kNewFile));
		platform::RemoveFile(Tree->Abs(kMeta));
		SAssetWriteReport ended;
		Finish(bRetry, ended);
		EXPECT_FALSE(Tree->Exists(kNewFile));
		EXPECT_FALSE(Tree->Exists(kMeta));
		EXPECT_FALSE(Tree->Exists(kNewMeta));
	}
}

// Git had committed the one and not the other: a reset puts the file back at its old place, and a clean takes the meta.
TEST_F(OpWatchPairTest_T, AMetaComesBackToWhereItsFileIs)
{
	for (const bool bRetry : { true, false })
	{
		SCOPED_TRACE(bRetry);
		SetPairBack();
		EndBefore(MakePairMove(), 2u);
		ASSERT_TRUE(Tree->Exists(kNewFile) && Tree->Exists(kNewMeta));
		platform::RemoveFile(Tree->Abs(kNewFile));
		platform::RemoveFile(Tree->Abs(kNewMeta));
		Tree->Write(kFile, kPicture);
		SAssetWriteReport ended;
		Finish(bRetry, ended);
		EXPECT_EQ(Tree->Read(bRetry ? kNewFile : kFile), kPicture);
		EXPECT_EQ(Tree->Read(bRetry ? kNewMeta : kMeta), bRetry ? kNewText : kOldText);
		EXPECT_FALSE(Tree->Exists(bRetry ? kFile : kNewFile));
		EXPECT_FALSE(Tree->Exists(bRetry ? kMeta : kNewMeta));
	}
}

// `git reset --hard` and `git clean -fd` when all was done: both files are at their old place again, as they were. What was
// written over the moved meta has no file to go with.
TEST_F(OpWatchPairTest_T, WhatWasWrittenOverAMovedMetaDoesNotComeBackWithoutItsFile)
{
	for (const bool bMetaToo : { true, false })
	{
		SCOPED_TRACE(bMetaToo ? "both are committed" : "the file alone is");
		SetPairBack();
		EndBefore(MakePairMove(), 3u);
		ASSERT_EQ(Tree->Read(kNewMeta), kNewText);
		EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/BulkA")));
		Tree->Write(kFile, kPicture);
		if (bMetaToo)
		{
			Tree->Write(kMeta, kOldText);
		}
		SAssetWriteReport ended;
		Finish(false, ended);
		EXPECT_EQ(Tree->Read(kFile), kPicture);
		EXPECT_EQ(Tree->Read(kMeta), kOldText);
		EXPECT_FALSE(Tree->Exists(kNewMeta));
		EXPECT_FALSE(platform::Stat(Tree->Abs("/Project/BulkA")).has_value());
		EXPECT_EQ(ended.PutBack, bMetaToo ? std::vector<FString>() : std::vector<FString> { FString(kMeta) });
		EXPECT_TRUE(ended.Gone.empty());
	}
}

// A stash that holds them under their new names gives them back there, so a retry may not go on with the committed ones.
TEST_F(OpWatchPairTest_T, ARetryWaitsForTheStashThoughTheCommittedFilesAreBack)
{
	SetPairBack();
	EndBefore(MakePairMove(), 3u);
	for (const FStringView path : { FStringView(kNewFile), FStringView(kNewMeta) })
	{
		Provider.PutAway.insert(FString::FromPath(Tree->Abs(path)));
		platform::RemoveFile(Tree->Abs(path));
	}
	Tree->Write(kFile, kPicture);
	Tree->Write(kMeta, kOldText);
	SAssetWriteReport retried;
	FString error;
	EXPECT_FALSE(Tree->Writer->RollForward(retried, &error));
	EXPECT_TRUE(error.Contains("Git's stash")) << error.CStr();
	SAssetWriteReport ended;
	Finish(false, ended);
	EXPECT_FALSE(Tree->Exists(kNewMeta)) << "the stash could not bring it back";
	EXPECT_EQ(ended.PutAway, std::vector<FString> { FString(kNewMeta) });
}

// A retry of an operation that was done to the end but for its last word, with both files back at their old place: it moves them
// anew, and a command takes the meta away before it is written.
TEST_F(OpWatchPairTest_T, AMetaThatACommandTakesFromARetryComesBackToo)
{
	SetPairBack();
	EndBefore(MakePairMove(), 3u);
	ASSERT_EQ(Tree->Read(kNewMeta), kNewText);
	EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/BulkA")));
	Tree->Write(kFile, kPicture);
	Tree->Write(kMeta, kOldText);
	bool bTaken = false;
	Provider.OnLook = [&]
	{
		if (!bTaken && Tree->Exists(kNewMeta) && Tree->Read(kNewMeta) == kOldText)
		{
			bTaken = true;
			Provider.Play(
				VcsActivity_E::Rewriting, 2u, [&] { EXPECT_TRUE(platform::RemoveFile(Tree->Abs(kNewMeta))); });
		}
	};
	SAssetWriteReport retried;
	EXPECT_FALSE(Tree->Writer->RollForward(retried));
	Provider.OnLook = nullptr;
	EXPECT_TRUE(bTaken);
	EXPECT_EQ(retried.PutBack, std::vector<FString> { FString(kNewMeta) });
	EXPECT_EQ(Tree->Read(kNewMeta), kOldText);
	Finish(true, retried);
	EXPECT_EQ(Tree->Read(kNewFile), kPicture);
	EXPECT_EQ(Tree->Read(kNewMeta), kNewText);
	EXPECT_FALSE(Tree->Exists(kFile));
	EXPECT_FALSE(Tree->Exists(kMeta));
}

// A command put the meta back at its old place, and left the asset at the new one.
TEST_F(OpWatchPairTest_T, AMetaThatIsBackWithoutItsAssetIsMovedAndWrittenAgain)
{
	SetPairBack();
	EndBefore(MakePairMove(), 3u);
	EXPECT_TRUE(platform::RemoveFile(Tree->Abs(kNewMeta)));
	Tree->Write(kMeta, kOldText);
	SAssetWriteReport retried;
	FString error;
	EXPECT_TRUE(Tree->Writer->RollForward(retried, &error)) << error.CStr();
	EXPECT_TRUE(retried.Whys.empty()) << retried.Whys.front().CStr();
	EXPECT_EQ(Tree->Read(kNewFile), kPicture);
	EXPECT_EQ(Tree->Read(kNewMeta), kNewText);
	EXPECT_FALSE(Tree->Exists(kMeta));
}

// Import settings that nobody had committed, and the meta at the old place has not got them. A meta alone at the new place would
// be nobody's: they stay in the undo folder, which does not go then.
TEST_F(OpWatchPairTest_T, TheSettingsOfAMetaThatGitPutBackAsItWasBeforeStayInTheUndoFolder)
{
	SetPairBack();
	const SAssetOp op = MakePairMove();
	EndBefore(op, 3u);
	EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/BulkA")));
	Tree->Write(kFile, kPicture);
	Tree->Write(kMeta, "guid: 1, before");
	SAssetWriteReport ended;
	Finish(false, ended);
	EXPECT_EQ(Tree->Read(kMeta), "guid: 1, before");
	EXPECT_FALSE(Tree->Exists(kNewMeta));
	FString stays;
	EXPECT_FALSE(RemoveUndoFolder(Tree->Tree.ProjectDir(), GetFolder(op), &stays));
	EXPECT_TRUE(stays.Contains("has the only copy of 'Content/Bulk/Бочка.png.meta'")) << stays.CStr();
	EXPECT_EQ(platform::ReadFileText(GetFolder(op) / "second-1").value_or(FString()), kOldText);
}

// The file was changed and its meta is new to the VCS, which has the older file at the old place now: the two stay together.
TEST_F(OpWatchPairTest_T, AChangedFileComesBackWithItsMeta)
{
	for (const bool bRetry : { true, false })
	{
		for (const uint32 step : { 1u, 2u, 3u })
		{
			SCOPED_TRACE(FString::Format("retry {}, step {}", bRetry, step).CStr());
			SetPairBack();
			EndBefore(MakePairMove(), step);
			EXPECT_TRUE(platform::RemoveTree(Tree->Abs("/Project/BulkA")));
			platform::RemoveFile(Tree->Abs(kMeta));
			Tree->Write(kFile, "старша");
			SAssetWriteReport ended;
			Finish(bRetry, ended);
			EXPECT_EQ(Tree->Read(kFile), "старша");
			EXPECT_EQ(Tree->Read(kNewFile), kPicture);
			EXPECT_EQ(Tree->Read(kNewMeta), bRetry || step == 3u ? kNewText : kOldText);
			EXPECT_FALSE(Tree->Exists(kMeta));
		}
	}
}

// The same beside a running editor: the command comes when the file has moved and its meta has not.
TEST_F(OpWatchPairTest_T, AMetaThatACommandTakesFromBesideItsFileComesBackToo)
{
	for (const bool bRetry : { true, false })
	{
		SCOPED_TRACE(bRetry);
		SetPairBack();
		bool bTaken = false;
		Provider.OnFile = [&] (size_t File)
		{
			if (File == 1u && !bTaken)
			{
				Provider.Play(VcsActivity_E::Rewriting, 2u, [&]
				{
					bTaken = true;
					platform::RemoveFile(Tree->Abs(kNewFile));
					platform::RemoveFile(Tree->Abs(kMeta));
				});
			}
		};
		EXPECT_NE(Run(MakePairMove()).Error, EVcsError::None);
		Provider.OnFile = nullptr;
		ASSERT_TRUE(bTaken);
		EXPECT_EQ(Tree->Read(kNewFile), kPicture);
		EXPECT_EQ(Tree->Read(kMeta), kOldText) << "it had not moved yet";
		EXPECT_EQ(
			Report.WhyUnfinished,
			"Git changed files while they were being moved. 1 of 2 files is moved, 2 that Git had removed were put back");
		EXPECT_TRUE(Report.Gone.empty());
		SAssetWriteReport ended;
		Finish(bRetry, ended);
		EXPECT_EQ(Tree->Read(kNewFile), kPicture);
		EXPECT_EQ(Tree->Read(kNewMeta), bRetry ? kNewText : kOldText) << "beside its file, whichever way it ends";
		EXPECT_FALSE(Tree->Exists(kMeta));
	}
}

// Many a program saves into a new file that takes the old one's name.
TEST_F(OpWatchPairTest_T, AMetaThatIsSavedBetweenTheTwoMovesComesBackAsItWasSaved)
{
	SetPairBack();
	bool bSaved = false;
	Provider.OnFile = [&] (size_t File)
	{
		if (File == 1u && !bSaved)
		{
			bSaved = true;
			platform::RemoveFile(Tree->Abs(kMeta));
			Tree->Write(kMeta, "guid: 1, tags");
		}
	};
	const SAssetOp op = MakeOp({
		PathStep(EAssetOpStep::Move, kFile, kNewFile), PathStep(EAssetOpStep::Move, kMeta, kNewMeta),
		WriteStep("/Project/n.txt", "n")
	});
	EndBefore(op, 2u);
	Provider.OnFile = nullptr;
	ASSERT_TRUE(bSaved);
	ASSERT_TRUE(Tree->Exists(kNewMeta));
	platform::RemoveFile(Tree->Abs(kNewFile));
	platform::RemoveFile(Tree->Abs(kNewMeta));
	SAssetWriteReport ended;
	Finish(true, ended);
	EXPECT_EQ(Tree->Read(kNewFile), kPicture);
	EXPECT_EQ(Tree->Read(kNewMeta), "guid: 1, tags");
}
