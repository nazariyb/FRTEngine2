// An operation of the asset writer beside a command of the real git in the same work tree (AssetWriter.h, "Beside a version
// control system"): whatever moment `git stash -u` begins at, each of 200 files that nobody has committed is, by its bytes, in
// the tree or in the stash, once, and `git stash pop` gives back what the stash holds. Skipped without git on PATH.
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "AssetWriterTestUtils.h"
#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Vcs/GitTestUtils.h"

#include "Assets/Meta/AssetWriter.h"
#include "Assets/Vcs/GitVcsProvider.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;
using frt::test::meta::CopyStep;
using frt::test::meta::CWriterTree;
using frt::test::meta::FileStep;
using frt::test::meta::MakeMetaText;
using frt::test::meta::MakeOp;
using frt::test::meta::PathStep;
using frt::test::meta::RewriteStep;
using frt::test::meta::WriteStep;


namespace
{
constexpr uint32 kFiles = 200u;

FString GetText (uint32 File)
{
	return FString::Format("вміст {}\n", File);
}

FString GetName (uint32 File)
{
	return FString::Format("Файл {:03}.txt", File);
}


// A project in a repository of its own with one commit, and kFiles files in /Project/Bulk that git does not know.
class RepositoryTree_T
{
public:
	RepositoryTree_T (const std::filesystem::path& InGit, FStringView Name)
		: Git(InGit)
		, Tree(Name)
	{
		EXPECT_EQ(Run({ "init", "-q" }).ExitCode, 0);
		EXPECT_TRUE(platform::WriteFileText(Tree.Tree.ProjectDir() / ".gitignore", "Local/\n"));
		Tree.Write("/Project/Знайомий.txt", "відомий\n");
		EXPECT_EQ(Run({ "add", "--all" }).ExitCode, 0);
		EXPECT_EQ(Run({ "commit", "-q", "-m", "Base" }).ExitCode, 0);
		std::error_code ec;
		std::filesystem::create_directories(Tree.Abs("/Project/Bulk"), ec);
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			Tree.Write(GetPath("Bulk", file), GetText(file));
		}
		EXPECT_TRUE(Provider.Detect(FString::FromPath(Tree.Tree.ProjectContent())));
		Tree.Writer = Tree.MakeWriter(true, &Provider);
	}

	test::SProcessResult Run (std::vector<FString> Arguments) const
	{
		return test::RunGit(Git, Tree.Tree.ProjectDir(), std::move(Arguments));
	}

	[[nodiscard]] static FString GetPath (FStringView Folder, uint32 File)
	{
		return FString::Format("/Project/{}/{}", Folder, GetName(File));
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

	// How often the bytes of each file are in the tree, at the old place or the new one.
	[[nodiscard]] std::array<uint32, kFiles> CountInTree () const
	{
		std::array<uint32, kFiles> counts {};
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			for (const FStringView folder : { "Bulk", "BulkA" })
			{
				counts[file] += Tree.Read(GetPath(folder, file)) == GetText(file) ? 1u : 0u;
			}
		}
		return counts;
	}

	// Of those files that the newest stash holds, by their names: 0 where there is no stash.
	[[nodiscard]] std::array<uint32, kFiles> CountInStash () const
	{
		std::array<uint32, kFiles> counts {};
		const FString names = Run({ "ls-tree", "-r", "--name-only", "stash^3" }).Output;
		for (const FStringView name : names.View().Split('\n', EStringSplit::SkipEmpty))
		{
			for (uint32 file = 0u; file < kFiles; ++file)
			{
				counts[file] += name.TrimEnd().EndsWith(GetName(file)) ? 1u : 0u;
			}
		}
		return counts;
	}

	std::filesystem::path Git;
	CWriterTree Tree;
	CGitVcsProvider Provider;
};


class OpBesideGitTest_T : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		Git = platform::FindOnPath("git");
		if (Git.empty())
		{
			GTEST_SKIP() << "no git.exe on PATH";
		}
	}

	std::filesystem::path Git;
};


// A program that asks git for the status of Repository again and again, without a pause, for as long as this lives.
class Asking_T
{
public:
	explicit Asking_T (const RepositoryTree_T& Repository)
		: Thread([this, &Repository] (std::stop_token Stop)
		{
			while (!Stop.stop_requested())
			{
				(void)Repository.Run({ "status", "--porcelain" });
				++Asked;
			}
		})
	{
		(void)test::WaitUntil([this] { return Asked.load() > 0u; });
	}

private:
	std::atomic<uint32> Asked = 0u;
	std::jthread Thread;
};


// The files of a RepositoryTree_T with a meta each: an operation that takes them to /Project/BulkA or makes them there, and what
// has to be true of them and of the stash behind it.
class PairsBesideGitTest_T : public OpBesideGitTest_T
{
protected:
	virtual void SetUp () override
	{
		OpBesideGitTest_T::SetUp();
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			Guids.push_back(SGuid::NewRandom());
		}
	}

	[[nodiscard]] static FString GetMeta (FStringView Folder, uint32 File)
	{
		return RepositoryTree_T::GetPath(Folder, File) + ".meta";
	}

	[[nodiscard]] FString GetFirstText (uint32 File) const { return MakeMetaText(Guids[File]); }

	// What the operation leaves in the meta: longer than anything before it.
	[[nodiscard]] FString GetLastText (uint32 File) const
	{
		return MakeMetaText(
			Guids[File], { RepositoryTree_T::GetPath("Bulk", File), FString::Format("/Project/Давніше/{}", File) });
	}

	// Of assets whose metas hold what GetBefore says.
	[[nodiscard]] SAssetOp MakeRename (const std::function<FString(uint32)>& GetBefore) const
	{
		std::vector<SAssetOpStep> steps;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			steps.push_back(FileStep(
				EAssetOpStep::Move, RepositoryTree_T::GetPath("Bulk", file), GetText(file),
				RepositoryTree_T::GetPath("BulkA", file)));
			steps.push_back(
				FileStep(EAssetOpStep::Move, GetMeta("Bulk", file), GetBefore(file), GetMeta("BulkA", file)));
		}
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			steps.push_back(RewriteStep(GetMeta("BulkA", file), GetLastText(file), GetBefore(file)));
		}
		return MakeOp(std::move(steps));
	}

	void WriteMetas (const RepositoryTree_T& Repository, const std::function<FString(uint32)>& GetBefore) const
	{
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			Repository.Tree.Write(GetMeta("Bulk", file), GetBefore(file));
		}
	}

	// `git add --all`, as often as it takes: it gives up where a file goes between its two looks. Then the stash.
	static void StashStaged (const RepositoryTree_T& Repository, std::vector<FString> Arguments)
	{
		for (uint32 time = 0u; time < 10u && Repository.Run({ "add", "--all" }).ExitCode != 0; ++time)
		{}
		Arguments.insert(Arguments.begin(), { "stash", "push", "-q" });
		(void)Repository.Run(std::move(Arguments));
	}

	// The files, by their paths in the repository, that the newest stash gives back.
	[[nodiscard]] static std::vector<FString> ListInStash (const RepositoryTree_T& Repository)
	{
		const FString names =
			Repository.Run({ "diff-tree", "-r", "--no-renames", "--name-only", "--diff-filter=AM", "stash^1", "stash" })
				.Output
			+ Repository.Run({ "ls-tree", "-r", "--name-only", "stash^3" }).Output;
		std::vector<FString> files;
		for (const FStringView name : names.View().Split('\n', EStringSplit::SkipEmpty | EStringSplit::Trim))
		{
			files.push_back(FString(name));
		}
		return files;
	}

	[[nodiscard]] static uint32 CountLoneMetas (const CWriterTree& Tree)
	{
		uint32 count = 0u;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			for (const FStringView folder : { "Bulk", "BulkA" })
			{
				count += Tree.Exists(GetMeta(folder, file)) && !Tree.Exists(RepositoryTree_T::GetPath(folder, file))
					? 1u
					: 0u;
			}
		}
		return count;
	}

	// Behind an operation that a stash came beside, or after: git takes back what it has, a person who asks for the rest gets it,
	// and every asset is there then as the operation wanted it. Returns how many files the stash had.
	size_t ExpectWhole (const RepositoryTree_T& Repository) const
	{
		const CWriterTree& tree = Repository.Tree;
		const std::vector<FString> stashed = ListInStash(Repository);
		uint32 twice = 0u;
		for (const FString& file : stashed)
		{
			twice += platform::Stat(tree.Tree.ProjectDir() / file.ToPath()).has_value() ? 1u : 0u;
		}
		EXPECT_EQ(twice, 0u) << "in the tree and in the stash";
		EXPECT_EQ(CountLoneMetas(tree), 0u);
		if (!stashed.empty())
		{
			const test::SProcessResult popped = Repository.Run({ "stash", "pop", "-q" });
			EXPECT_EQ(popped.ExitCode, 0) << popped.Errors.CStr();
		}
		SAssetWriteReport retried;
		FString error;
		EXPECT_TRUE(tree.Writer->RollForward(retried, &error)) << error.CStr();
		uint32 whole = 0u;
		uint32 left = 0u;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			const std::optional<SAssetMeta> meta = tree.ReadMeta(GetMeta("BulkA", file));
			whole += tree.Read(RepositoryTree_T::GetPath("BulkA", file)) == GetText(file) && meta.has_value()
					&& meta->Guid == Guids[file] && tree.Read(GetMeta("BulkA", file)) == GetLastText(file)
				? 1u
				: 0u;
			left += tree.Exists(GetMeta("Bulk", file)) ? 1u : 0u;
		}
		EXPECT_EQ(whole, kFiles);
		EXPECT_EQ(left, 0u);
		return stashed.size();
	}

	std::vector<SGuid> Guids;
};
}


TEST_F(OpBesideGitTest_T, AProgramThatAsksForTheStatusAllTheTimeStopsNothing)
{
	RepositoryTree_T repository(Git, "Питає");
	const Asking_T asking(repository);
	SAssetWriteReport report;
	const auto began = std::chrono::steady_clock::now();
	const SVcsResult result = repository.Tree.Writer->Run(RepositoryTree_T::MakeMoves(), report);
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_EQ(report.StepsRun, kFiles);
	EXPECT_FALSE(repository.Tree.Writer->GetUnfinished().has_value());
	EXPECT_LT(std::chrono::steady_clock::now() - began, std::chrono::seconds(25)) << "it waits for no patience to end";
}

TEST_F(OpBesideGitTest_T, AStashBesideAMoveLosesNoFile)
{
	// The stash begins when the move is at this file; the first of all: before it, right behind the stash's first lock, where
	// git lists the files that it will take.
	const std::pair<uint32, bool> cases[] = {
		{ 0u, false }, { 1u, false }, { 60u, false }, { kFiles - 1u, false }, { 60u, true }, { kFiles - 1u, true }
	};
	for (const auto& [moment, bAsks] : cases)
	{
		SCOPED_TRACE(
			FString::Format("{}{}", moment, bAsks ? ", beside a program that asks for the status" : "").CStr());
		RepositoryTree_T repository(Git, FString::Format("Поруч {}{}", moment, bAsks ? " питає" : ""));
		const CWriterTree& tree = repository.Tree;
		std::optional<Asking_T> asking;
		if (bAsks)
		{
			asking.emplace(repository);
		}
		std::atomic<bool> bStashing = false;
		std::jthread stash([&, moment = moment]
		{
			const std::filesystem::path first = tree.Abs(RepositoryTree_T::GetPath("BulkA", moment));
			if (moment > 0u)
			{
				(void)test::WaitUntil([&] { return platform::Stat(first).has_value(); });
			}
			bStashing = true;
			// It may give up, when a file goes between git's look at it and its read: then nothing is taken away.
			(void)repository.Run({ "stash", "push", "-q", "-u" });
		});
		if (moment == 0u)
		{
			const std::filesystem::path lock = repository.Provider.GetGitDir() / "index.lock";
			(void)test::WaitUntil([&] { return bStashing.load() && platform::Stat(lock).has_value(); });
			(void)test::WaitUntil([&] { return !platform::Stat(lock).has_value(); });
		}
		SAssetWriteReport report;
		(void)tree.Writer->Run(RepositoryTree_T::MakeMoves(), report);
		stash.join();
		asking.reset();

		const std::array<uint32, kFiles> inTree = repository.CountInTree();
		const std::array<uint32, kFiles> inStash = repository.CountInStash();
		uint32 lost = 0u;
		uint32 twice = 0u;
		uint32 stashed = 0u;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			lost += inTree[file] + inStash[file] == 0u ? 1u : 0u;
			twice += inTree[file] + inStash[file] > 1u ? 1u : 0u;
			stashed += inStash[file];
		}
		EXPECT_EQ(lost, 0u) << "of " << kFiles << ", " << stashed << " are in the stash";
		EXPECT_EQ(twice, 0u);
		if (stashed > 0u)
		{
			const test::SProcessResult popped = repository.Run({ "stash", "pop", "-q" });
			EXPECT_EQ(popped.ExitCode, 0) << popped.Errors.CStr();
		}
		uint32 missing = 0u;
		for (const uint32 count : repository.CountInTree())
		{
			missing += count != 1u ? 1u : 0u;
		}
		EXPECT_EQ(missing, 0u) << "after the pop";

		// With all of them there again, a person who asks for the rest gets it.
		EXPECT_EQ(report.bLeftUnfinished, report.bAsksPerson);
		SAssetWriteReport retried;
		FString error;
		EXPECT_TRUE(tree.Writer->RollForward(retried, &error)) << error.CStr();
		uint32 atNewPlace = 0u;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			atNewPlace += tree.Exists(RepositoryTree_T::GetPath("BulkA", file)) ? 1u : 0u;
		}
		EXPECT_EQ(atNewPlace, report.bLeftUnfinished || report.StepsRun == kFiles ? kFiles : 0u);
		RecordProperty(FString::Format("stashed{}{}", moment, bAsks ? "a" : "").CStr(), static_cast<int>(stashed));
	}
}

// Git has an older state of each file, from `git add`, under the name that the file had: that is not the file. Whatever moment
// the stash begins at, the last bytes of each are in the tree or in the stash.
TEST_F(OpBesideGitTest_T, AStashBesideAMoveLosesNoBytesOfAFileThatWasAddedAndChanged)
{
	for (const uint32 moment : { 0u, 1u, 40u, 120u, kFiles - 1u })
	{
		SCOPED_TRACE(moment);
		RepositoryTree_T repository(Git, FString::Format("Змінені {}", moment));
		const CWriterTree& tree = repository.Tree;
		ASSERT_EQ(repository.Run({ "add", "--all" }).ExitCode, 0);
		std::vector<SAssetOpStep> steps;
		std::vector<FString> hashes { "hash-object", "--" };
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			const FString path = RepositoryTree_T::GetPath("Bulk", file);
			const FString text = FString::Format("другий {}\n", file);
			tree.Write(path, text);
			hashes.push_back(FString::FromPath(tree.Abs(path)));
			steps.push_back(FileStep(EAssetOpStep::Move, path, text, RepositoryTree_T::GetPath("BulkA", file)));
		}
		const FString listed = repository.Run(hashes).Output;
		std::vector<FString> ids;
		for (const FStringView id : listed.View().Split('\n', EStringSplit::SkipEmpty | EStringSplit::Trim))
		{
			ids.push_back(FString(id));
		}
		ASSERT_EQ(ids.size(), kFiles);

		std::atomic<bool> bStashing = false;
		std::jthread stash([&]
		{
			if (moment > 0u)
			{
				const std::filesystem::path first = tree.Abs(RepositoryTree_T::GetPath("BulkA", moment));
				(void)test::WaitUntil([&] { return platform::Stat(first).has_value(); });
			}
			bStashing = true;
			(void)repository.Run({ "stash", "push", "-q", "-u" });
		});
		if (moment == 0u)
		{
			const std::filesystem::path lock = repository.Provider.GetGitDir() / "index.lock";
			(void)test::WaitUntil([&] { return bStashing.load() && platform::Stat(lock).has_value(); });
			(void)test::WaitUntil([&] { return !platform::Stat(lock).has_value(); });
		}
		SAssetWriteReport report;
		(void)tree.Writer->Run(MakeOp(std::move(steps)), report);
		stash.join();

		const FString inStash =
			repository.Run({ "ls-tree", "-r", "stash" }).Output + repository.Run({ "ls-tree", "-r", "stash^3" }).Output;
		uint32 lost = 0u;
		uint32 onlyInStash = 0u;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			bool bInTree = false;
			for (const FStringView folder : { "Bulk", "BulkA" })
			{
				bInTree = bInTree
					|| tree.Read(RepositoryTree_T::GetPath(folder, file)) == FString::Format("другий {}\n", file);
			}
			const bool bInStash = inStash.Contains(ids[file]);
			lost += !bInTree && !bInStash ? 1u : 0u;
			onlyInStash += !bInTree && bInStash ? 1u : 0u;
		}
		EXPECT_EQ(lost, 0u) << "of " << kFiles << ", " << onlyInStash << " are in the stash; put back "
			<< report.PutBack.size() << ", told as put away " << report.PutAway.size();
	}
}

// The files are committed and were changed since. A stash puts the committed ones back at their old places, so a file that it
// has not listed looks as if it were back. The editor closes meanwhile, or not, and a person ends the operation or goes on.
TEST_F(OpBesideGitTest_T, AStashBesideAMoveLosesNoChangesToCommittedFiles)
{
	uint32 atRisk = 0u;
	for (const auto& [moment, bCloses, bRetry] : {
		std::tuple(1u, true, false), std::tuple(40u, true, false), std::tuple(40u, true, true),
		std::tuple(120u, true, false), std::tuple(120u, false, false)
	})
	{
		SCOPED_TRACE(FString::Format("{}, closes {}, retry {}", moment, bCloses, bRetry).CStr());
		RepositoryTree_T repository(
			Git, FString::Format("Зміни {}{}{}", moment, bCloses ? "з" : "", bRetry ? "р" : ""));
		const CWriterTree& tree = repository.Tree;
		ASSERT_EQ(repository.Run({ "add", "--all" }).ExitCode, 0);
		ASSERT_EQ(repository.Run({ "commit", "-q", "-m", "Files" }).ExitCode, 0);
		const auto getText = [] (uint32 File) { return FString::Format("незбережене в git {}\n", File); };
		std::vector<SAssetOpStep> steps;
		std::vector<FString> hashes { "hash-object", "--" };
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			const FString path = RepositoryTree_T::GetPath("Bulk", file);
			tree.Write(path, getText(file));
			hashes.push_back(FString::FromPath(tree.Abs(path)));
			steps.push_back(
				FileStep(EAssetOpStep::Move, path, getText(file), RepositoryTree_T::GetPath("BulkA", file)));
		}
		const FString listed = repository.Run(hashes).Output;
		std::vector<FString> ids;
		for (const FStringView id : listed.View().Split('\n', EStringSplit::SkipEmpty | EStringSplit::Trim))
		{
			ids.push_back(FString(id));
		}
		ASSERT_EQ(ids.size(), kFiles);

		std::atomic<bool> bEndsWaits = false;
		const std::unique_ptr<CAssetWriter> writer =
			repository.Tree.MakeWriter(true, &repository.Provider, nullptr, &bEndsWaits);
		std::jthread stash([&, moment = moment, bCloses = bCloses]
		{
			const std::filesystem::path first = tree.Abs(RepositoryTree_T::GetPath("BulkA", moment));
			(void)test::WaitUntil([&] { return platform::Stat(first).has_value(); });
			std::jthread close;
			if (bCloses)
			{
				close = std::jthread([&]
				{
					(void)test::WaitUntil([&] { return repository.Provider.IsRewritingTree(); });
					bEndsWaits = true;
				});
			}
			(void)repository.Run({ "stash", "push", "-q", "-u" });
		});
		SAssetWriteReport report;
		(void)writer->Run(MakeOp(std::move(steps)), report);
		stash.join();

		const auto count = [&]
		{
			const FString inStash = repository.Run({ "ls-tree", "-r", "stash" }).Output
				+ repository.Run({ "ls-tree", "-r", "stash^3" }).Output;
			uint32 lost = 0u;
			for (uint32 file = 0u; file < kFiles; ++file)
			{
				bool bThere = inStash.Contains(ids[file]);
				for (const FStringView folder : { "Bulk", "BulkA" })
				{
					bThere = bThere || tree.Read(RepositoryTree_T::GetPath(folder, file)) == getText(file);
				}
				lost += bThere ? 0u : 1u;
			}
			return lost;
		};
		if (!report.bLeftUnfinished)
		{
			EXPECT_EQ(count(), 0u);
			continue;
		}
		atRisk += count();
		// The next editor.
		SAssetWriteReport ended;
		SOpJournalEntry left;
		FString error;
		if (bRetry && !tree.Writer->RollForward(ended, &error))
		{
			EXPECT_TRUE(error.Contains("Git's stash")) << error.CStr();
		}
		if (tree.Writer->GetUnfinished().has_value())
		{
			EXPECT_TRUE(tree.Writer->Abandon(left, ended, &error)) << error.CStr();
		}
		EXPECT_EQ(count(), 0u) << "put back " << ended.PutBack.size() << ", in the stash " << ended.PutAway.size();
	}
	RecordProperty("atRisk", static_cast<int>(atRisk));
}

// Whoever stages new files before he stashes, as GitHub Desktop does, has them in the stash itself and not beside it, where
// `git stash -u` puts what git does not know. The metas are being written when it begins; the committed ones had changes.
TEST_F(PairsBesideGitTest_T, AStashOfStagedFilesBesideARenameHasThemAll)
{
	struct Case_D
	{
		uint32 Moment;        // the meta that is written when it begins
		FStringView Option;   // of `git stash push`
		bool bCommitted;
	};
	size_t inStash = 0u;
	for (const auto& [moment, option, bCommitted] : {
		Case_D { 5u, "", false }, Case_D { 120u, "", false }, Case_D { 60u, "-u", false }, Case_D { 60u, "", true }
	})
	{
		SCOPED_TRACE(FString::Format("{} '{}', committed {}", moment, option, bCommitted).CStr());
		RepositoryTree_T repository(Git, FString::Format("Пари {}{}{}", moment, option, bCommitted ? " є" : ""));
		const CWriterTree& tree = repository.Tree;
		std::function<FString(uint32)> getBefore = [this] (uint32 File) { return GetFirstText(File); };
		WriteMetas(repository, getBefore);
		if (bCommitted)
		{
			ASSERT_EQ(repository.Run({ "add", "--all" }).ExitCode, 0);
			ASSERT_EQ(repository.Run({ "commit", "-q", "-m", "Files" }).ExitCode, 0);
			getBefore = [this] (uint32 File) { return MakeMetaText(Guids[File], { "/Project/Давніше" }); };
			WriteMetas(repository, getBefore);
		}
		std::jthread stash([&, moment = moment, option = option]
		{
			const std::filesystem::path first = tree.Abs(GetMeta("BulkA", moment));
			(void)test::WaitUntil([&]
			{
				const std::optional<platform::SFileStat> stat = platform::Stat(first);
				return stat.has_value() && stat->Size == GetLastText(moment).Len();
			});
			StashStaged(
				repository, option.IsEmpty() ? std::vector<FString>() : std::vector<FString> { FString(option) });
		});
		SAssetWriteReport report;
		(void)tree.Writer->Run(MakeRename(getBefore), report);
		stash.join();
		inStash += ExpectWhole(repository);
	}
	EXPECT_GT(inStash, 0u) << "no stash came in time";
}

TEST_F(PairsBesideGitTest_T, AStashOfStagedFilesBesideAnImportHasThemAll)
{
	size_t inStash = 0u;
	for (const uint32 moment : { 5u, 120u })
	{
		SCOPED_TRACE(moment);
		RepositoryTree_T repository(Git, FString::Format("Ввіз {}", moment));
		const CWriterTree& tree = repository.Tree;
		const std::filesystem::path sources = tree.Tree.Root / "Джерела";
		ASSERT_TRUE(platform::MakeFolder(sources));
		std::vector<SAssetOpStep> steps = { PathStep(EAssetOpStep::MakeFolder, "/Project/BulkA") };
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			const std::filesystem::path source = sources / GetName(file).ToPath();
			ASSERT_TRUE(platform::WriteFileText(source, GetText(file)));
			steps.push_back(WriteStep(GetMeta("BulkA", file), GetLastText(file)));
			steps.push_back(
				CopyStep(FString::FromPath(source), RepositoryTree_T::GetPath("BulkA", file), GetText(file)));
		}
		std::jthread stash([&]
		{
			const std::filesystem::path first = tree.Abs(RepositoryTree_T::GetPath("BulkA", moment));
			(void)test::WaitUntil([&] { return platform::Stat(first).has_value(); });
			StashStaged(repository, {});
		});
		SAssetWriteReport report;
		(void)tree.Writer->Run(MakeOp(std::move(steps)), report);
		stash.join();
		inStash += ExpectWhole(repository);
	}
	EXPECT_GT(inStash, 0u) << "no stash came in time";
}

// The process of the operation has ended before the stash came.
TEST_F(PairsBesideGitTest_T, StagedFilesOfAnInterruptedRenameStayInTheStash)
{
	struct Case_D
	{
		FStringView Option;   // of `git stash push`
		bool bRetry;
	};
	for (const auto& [option, bRetry] :
		{ Case_D { "", true }, Case_D { "", false }, Case_D { "-u", false }, Case_D { "--staged", true } })
	{
		SCOPED_TRACE(FString::Format("'{}', retry {}", option, bRetry).CStr());
		RepositoryTree_T repository(Git, FString::Format("Перерване{} {}", option, bRetry ? 1 : 0));
		CWriterTree& tree = repository.Tree;
		const auto getBefore = [this] (uint32 File) { return GetFirstText(File); };
		WriteMetas(repository, getBefore);
		tree.Writer->SetStopAfterStepForTest(2u * kFiles + kFiles / 2u);
		SAssetWriteReport report;
		(void)tree.Writer->Run(MakeRename(getBefore), report);
		ASSERT_TRUE(report.bLeftUnfinished);
		tree.Writer = tree.MakeWriter(true, &repository.Provider);
		StashStaged(repository, option.IsEmpty() ? std::vector<FString>() : std::vector<FString> { FString(option) });
		ASSERT_EQ(ListInStash(repository).size(), 2u * kFiles);

		SAssetWriteReport ended;
		SOpJournalEntry left;
		FString error;
		if (bRetry)
		{
			EXPECT_FALSE(tree.Writer->RollForward(ended, &error));
			EXPECT_EQ(
				error,
				FString::Format(
					"{} of {} files are in Git's stash: take them out first (git stash pop), then retry", 2u * kFiles,
					2u * kFiles));
			EXPECT_EQ(ExpectWhole(repository), 2u * kFiles);
			continue;
		}
		EXPECT_TRUE(tree.Writer->Abandon(left, ended, &error)) << error.CStr();
		EXPECT_TRUE(ended.PutBack.empty()) << ended.PutBack.size() << ", the first " << ended.PutBack.front().CStr();
		EXPECT_EQ(ended.PutAway.size(), 2u * kFiles);
		EXPECT_EQ(CountLoneMetas(tree), 0u);
		const test::SProcessResult popped = repository.Run({ "stash", "pop", "-q" });
		EXPECT_EQ(popped.ExitCode, 0) << popped.Errors.CStr();
		uint32 whole = 0u;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			whole += tree.Read(RepositoryTree_T::GetPath("BulkA", file)) == GetText(file)
					&& tree.Read(GetMeta("BulkA", file))
						== (file < kFiles / 2u ? GetLastText(file) : GetFirstText(file))
				? 1u
				: 0u;
		}
		EXPECT_EQ(whole, kFiles);
	}
}

// Git knows all the files, and puts the committed ones back: at the old place of a moved one, and in the place of a written one. The
// stash has what the operation had made of them, and gives it back only where nobody has made it anew.
TEST_F(PairsBesideGitTest_T, AStashOfCommittedFilesIsTakenOutBeforeARetry)
{
	for (const bool bMoves : { true, false })
	{
		SCOPED_TRACE(bMoves ? "moved" : "written");
		RepositoryTree_T repository(Git, FString::Format("Відомі {}", bMoves));
		CWriterTree& tree = repository.Tree;
		const auto getBefore = [this] (uint32 File) { return GetFirstText(File); };
		WriteMetas(repository, getBefore);
		ASSERT_EQ(repository.Run({ "add", "--all" }).ExitCode, 0);
		ASSERT_EQ(repository.Run({ "commit", "-q", "-m", "Files" }).ExitCode, 0);
		SAssetOp op = MakeRename(getBefore);
		if (!bMoves)
		{
			op.Steps.clear();
			for (uint32 file = 0u; file < kFiles; ++file)
			{
				op.Steps.push_back(RewriteStep(GetMeta("Bulk", file), GetLastText(file), getBefore(file)));
			}
		}
		const uint32 done = bMoves ? 2u * kFiles : kFiles / 2u;
		const uint32 all = bMoves ? 2u * kFiles : kFiles;
		tree.Writer->SetStopAfterStepForTest(done);
		SAssetWriteReport report;
		(void)tree.Writer->Run(op, report);
		ASSERT_TRUE(report.bLeftUnfinished);
		tree.Writer = tree.MakeWriter(true, &repository.Provider);
		if (bMoves)
		{
			StashStaged(repository, {});
		}
		else
		{
			ASSERT_EQ(repository.Run({ "stash", "push", "-q" }).ExitCode, 0);
		}
		ASSERT_EQ(ListInStash(repository).size(), done);

		FString error;
		EXPECT_FALSE(tree.Writer->RollForward(report, &error));
		EXPECT_EQ(
			error,
			FString::Format(
				"{} of {} files are in Git's stash: take them out first (git stash pop), then retry", done, all));
		const test::SProcessResult popped = repository.Run({ "stash", "pop", "-q" });
		EXPECT_EQ(popped.ExitCode, 0) << popped.Errors.CStr();
		EXPECT_TRUE(tree.Writer->RollForward(report, &error)) << error.CStr();
		uint32 whole = 0u;
		for (uint32 file = 0u; file < kFiles; ++file)
		{
			const FStringView folder = bMoves ? "BulkA" : "Bulk";
			whole += tree.Read(GetMeta(folder, file)) == GetLastText(file)
					&& tree.Read(RepositoryTree_T::GetPath(folder, file)) == GetText(file)
				? 1u
				: 0u;
		}
		EXPECT_EQ(whole, kFiles);
	}
}

// Somebody has worked on what an interrupted operation had written, and stashes it as GitHub Desktop does.
TEST_F(PairsBesideGitTest_T, WhatWasSavedSinceStaysInAStashOfStagedFiles)
{
	for (const bool bRetry : { true, false })
	{
		SCOPED_TRACE(bRetry);
		RepositoryTree_T repository(Git, FString::Format("Збережене {}", bRetry));
		CWriterTree& tree = repository.Tree;
		const FString files[] = {
			"/Project/Нове.txt", "/Project/Нове.txt.meta", RepositoryTree_T::GetPath("Bulk", 0u)
		};
		tree.Writer->SetStopAfterStepForTest(3u);
		SAssetWriteReport report;
		(void)tree.Writer->Run(
			MakeOp({
				WriteStep(files[1], GetFirstText(0u)), WriteStep(files[0], "один"),
				RewriteStep(files[2], "два", GetText(0u)), WriteStep("/Project/Останнє.txt", "три")
			}),
			report);
		ASSERT_TRUE(report.bLeftUnfinished);
		tree.Writer = tree.MakeWriter(true, &repository.Provider);
		tree.Write(files[0], "один, і ще");
		tree.Write(files[1], GetLastText(0u));
		tree.Write(files[2], "два, і ще");
		StashStaged(repository, {});
		ASSERT_FALSE(tree.Exists(files[0]));

		SOpJournalEntry left;
		FString error;
		if (bRetry)
		{
			EXPECT_FALSE(tree.Writer->RollForward(report, &error));
			EXPECT_EQ(error, "3 of 4 files are in Git's stash: take them out first (git stash pop), then retry");
		}
		else
		{
			EXPECT_TRUE(tree.Writer->Abandon(left, report, &error)) << error.CStr();
			EXPECT_EQ(report.PutAway.size(), 3u);
		}
		const test::SProcessResult popped = repository.Run({ "stash", "pop", "-q" });
		EXPECT_EQ(popped.ExitCode, 0) << popped.Errors.CStr();
		if (bRetry)
		{
			EXPECT_TRUE(tree.Writer->RollForward(report, &error)) << error.CStr();
			EXPECT_TRUE(tree.Exists("/Project/Останнє.txt"));
		}
		EXPECT_EQ(tree.Read(files[0]), "один, і ще");
		EXPECT_EQ(tree.Read(files[1]), GetLastText(0u));
		EXPECT_EQ(tree.Read(files[2]), "два, і ще");
	}
}

// Such an operation has no undo folder that would say when it began, and an older stash has nothing of it.
TEST_F(OpBesideGitTest_T, AStashBehindAnInterruptedOperationThatOnlyWroteIsFound)
{
	constexpr std::chrono::milliseconds kLater(3100);   // git tells whole seconds, and two are granted to it
	for (const bool bOlder : { false, true })
	{
		for (const bool bRetry : { true, false })
		{
			SCOPED_TRACE(FString::Format("older {}, retry {}", bOlder, bRetry).CStr());
			RepositoryTree_T repository(Git, FString::Format("Записи {}{}", bOlder, bRetry));
			CWriterTree& tree = repository.Tree;
			const FStringView files[] = { "/Project/Нове.txt", "/Project/Ще одне.txt" };
			if (bOlder)
			{
				tree.Write(files[0], "давніше");
				ASSERT_EQ(repository.Run({ "stash", "push", "-q", "-u" }).ExitCode, 0);
				std::this_thread::sleep_for(kLater);
			}
			tree.Writer->SetStopAfterStepForTest(1u);
			SAssetWriteReport report;
			(void)tree.Writer->Run(MakeOp({ WriteStep(files[0], "один"), WriteStep(files[1], "два") }), report);
			ASSERT_TRUE(report.bLeftUnfinished);
			tree.Writer = tree.MakeWriter(true, &repository.Provider);
			if (bOlder)
			{
				ASSERT_TRUE(platform::RemoveFile(tree.Abs(files[0])));
			}
			else
			{
				ASSERT_EQ(repository.Run({ "stash", "push", "-q", "-u" }).ExitCode, 0);
				ASSERT_FALSE(tree.Exists(files[0]));
				std::this_thread::sleep_for(kLater);
			}
			SAssetWriteReport ended;
			SOpJournalEntry left;
			FString error;
			if (bRetry)
			{
				EXPECT_EQ(tree.Writer->RollForward(ended, &error), bOlder);
				EXPECT_EQ(
					error,
					bOlder ? "" : "1 of 2 files is in Git's stash: take it out first (git stash pop), then retry");
			}
			else
			{
				EXPECT_TRUE(tree.Writer->Abandon(left, ended, &error)) << error.CStr();
				EXPECT_EQ(ended.PutAway.size(), bOlder ? 0u : 1u);
			}
			EXPECT_EQ(tree.Read(files[0]), bOlder ? "один" : "");
			if (!bOlder)
			{
				const test::SProcessResult popped = repository.Run({ "stash", "pop", "-q" });
				EXPECT_EQ(popped.ExitCode, 0) << popped.Errors.CStr();
				EXPECT_EQ(tree.Read(files[0]), "один");
			}
		}
	}
}

// Nobody has asked for the state of the submodule yet, so its git is not known when the move begins.
TEST_F(OpBesideGitTest_T, ACommandInASubmoduleIsWaitedForFromTheFirstFileOn)
{
	RepositoryTree_T repository(Git, "Підмодуль");
	const CWriterTree& tree = repository.Tree;
	const std::filesystem::path source = tree.Tree.Root / "Джерело";
	ASSERT_TRUE(platform::MakeFolder(source));
	ASSERT_EQ(test::RunGit(Git, source, { "init", "-q" }).ExitCode, 0);
	ASSERT_TRUE(platform::WriteFileText(source / "Rock.png", "rock\n"));
	ASSERT_EQ(test::RunGit(Git, source, { "add", "--all" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(Git, source, { "commit", "-q", "-m", "Pack" }).ExitCode, 0);
	const test::SProcessResult added = repository.Run({
		"-c", "protocol.file.allow=always", "submodule", "add", "-q", FString::FromPath(source), "Content/Пакет"
	});
	ASSERT_EQ(added.ExitCode, 0) << added.Errors.CStr();
	std::vector<SAssetOpStep> steps;
	for (uint32 file = 0u; file < 4u; ++file)
	{
		const FString path = FString::Format("/Project/Пакет/{}.txt", file);
		tree.Write(path, GetText(file));
		steps.push_back(
			FileStep(EAssetOpStep::Move, path, GetText(file), FString::Format("/Project/Пакет/Тека/{}.txt", file)));
	}
	CGitVcsProvider inPack;
	ASSERT_TRUE(inPack.Detect(FString::FromPath(tree.Abs("/Project/Пакет"))));

	test::CTestProcess stash;
	FString error;
	ASSERT_TRUE(stash.Start(Git, std::vector<FString> { "cat-file", "--batch" }, true, source, &error)) << error.CStr();
	const std::filesystem::path index =
		inPack.GetGitDir() / FString::Format("index.stash.{}", stash.GetProcessId()).ToPath();
	ASSERT_TRUE(platform::WriteFileText(index, ""));
	std::atomic<bool> bMovedMeanwhile = false;
	std::jthread ends([&]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1500));
		bMovedMeanwhile = tree.Exists("/Project/Пакет/Тека/0.txt");
		platform::RemoveFile(index);
		stash.Kill();
		(void)stash.Wait();
	});
	const SVcsResult result = tree.Writer->Run(MakeOp(std::move(steps)));
	ends.join();
	EXPECT_EQ(result.Error, EVcsError::None) << result.Message.CStr();
	EXPECT_FALSE(bMovedMeanwhile);
	EXPECT_TRUE(tree.Exists("/Project/Пакет/Тека/3.txt"));
}
