// Whether the model of git that OpLossMatrixTest.cpp plays with (OpLossMatrixGit.h) does what git does: each of its commands beside
// the real one, on the trees that an operation leaves where it is cut. After every command the files, the index, the stash and
// the answers that the asset writer gets from its provider have to be the same. By itself the test plays every other sequence on
// a tree, FRT_LOSS_MATRIX=all plays each on each.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "OpLossMatrixGit.h"
#include "OpLossMatrixTree.h"
#include "TestProcess.h"
#include "Assets/Discovery/DiscoveryTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"

#include "Assets/Vcs/GitVcsProvider.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::loss;


namespace
{
// Beside the commands, what a person or the writer does to the files between two of them.
enum class Act_E : uint8
{
	Clean,
	Reset,
	Checkout,
	Add,
	Stash,
	StashAll,
	StashStaged,
	Switch,
	SwitchBack,
	Pop,
	PutBack,      // a file that the command before took away is there again
	Save,         // another text in a file that git knows
	SaveStashed   // the same in one that the newest stash has a change of
};

constexpr FStringLiteral kActNames[] = {
	"clean -fd", "reset --hard", "checkout .", "add -A", "stash", "stash -u", "stash --staged", "switch",
	"switch back", "stash pop", "(a file put back)", "(a file saved)", "(a file saved that is stashed)"
};

const std::vector<Act_E> kSequences[] = {
	{ Act_E::Clean },
	{ Act_E::Reset },
	{ Act_E::Reset, Act_E::Clean },
	{ Act_E::Checkout, Act_E::Checkout },
	{ Act_E::Stash, Act_E::Pop },
	{ Act_E::StashAll, Act_E::Pop },
	{ Act_E::Add, Act_E::Stash, Act_E::Pop },
	{ Act_E::StashStaged, Act_E::Pop },
	{ Act_E::Add, Act_E::StashStaged, Act_E::Pop },
	{ Act_E::Switch, Act_E::SwitchBack },
	{ Act_E::StashAll, Act_E::PutBack, Act_E::Pop },
	{ Act_E::StashAll, Act_E::Save, Act_E::Pop },
	{ Act_E::Add, Act_E::Stash, Act_E::PutBack, Act_E::Pop },
	{ Act_E::Stash, Act_E::Save, Act_E::Pop },
	{ Act_E::Save, Act_E::Switch, Act_E::SwitchBack },
	{ Act_E::Add, Act_E::Switch, Act_E::SwitchBack },
	{ Act_E::Stash, Act_E::SaveStashed, Act_E::Pop },
	{ Act_E::StashAll, Act_E::SaveStashed, Act_E::Pop },
};


// A start that is cut after so many steps, or in the copy that is the next one, when all of the file is written.
struct Cut_D
{
	Operation_E Operation;
	uint32 Steps;
	bool bInCopy = false;
};


constexpr Cut_D kCuts[] = {
	{ Operation_E::RenameFolder, 0u }, { Operation_E::RenameFolder, 6u }, { Operation_E::RenameFolder, 16u },
	{ Operation_E::DeleteFolder, 5u }, { Operation_E::UndoRename, 8u }, { Operation_E::Duplicate, 7u },
	{ Operation_E::ImportOver, 3u }, { Operation_E::UndoDeletion, 6u }, { Operation_E::WriteInPlace, 5u },
	{ Operation_E::Duplicate, 4u, true }, { Operation_E::Duplicate, 6u, true }
};


// What there is to compare after a command.
struct Seen_T
{
	Files_T Files;
	std::set<FString> Folders;
	std::set<FString> Kept;   // the files that are still the very ones from before the command
	Files_T Index;
	std::vector<std::pair<Files_T, Files_T>> Stashes;   // the files that git knew, and those it did not
	bool bWell = false;
	bool bSeenByLook = false;
	std::vector<EVcsState> States;
	std::vector<bool> PutAway;
};


void SeeFiles (const std::filesystem::path& Root, const WorkTree_T& Before, Seen_T& Out)
{
	const WorkTree_T now = ReadWorkTree(Root);
	Out.Files = GetTexts(now);
	Out.Folders = now.Folders;
	for (const auto& [name, file] : now.Files)
	{
		if (const auto before = Before.Files.find(name);
			before != Before.Files.end() && before->second.Stat.Identity == file.Stat.Identity)
		{
			Out.Kept.insert(name);
		}
	}
}

[[nodiscard]] FString Describe (const Files_T& Files)
{
	FString text;
	for (const auto& [name, content] : Files)
	{
		text.AppendFormat("\n    {} = {}", name, content.Replace("\n", " | "));
	}
	return text;
}


/**
 * The real git in a throwaway repository of its own, below the test's folder. What the user has a repository of is nowhere near:
 * the folder is asked about before anything is changed.
 */
class RealGit_T
{
public:
	RealGit_T (const std::filesystem::path& InGit, FStringView Name, const Start_T& Start)
		: Git(InGit)
		, Tree(Name)
		, Root(Tree.ProjectDir())
	{
		std::error_code ec;
		std::filesystem::create_directories(Tree.ProjectContent(), ec);
		EXPECT_EQ(Run({ "init", "-q", "-b", "main" }).ExitCode, 0);
		const FString top = Run({ "rev-parse", "--show-toplevel" }).Output;
		bOwn = std::filesystem::equivalent(FString(top.View().TrimEnd()).ToPath(), Root, ec);
		EXPECT_TRUE(bOwn) << top.CStr();
		if (!bOwn)
		{
			return;
		}
		AddTexts({ &Start.Head, &Start.Other, &Start.Index, &Start.Work });
		const FString head = Commit(MakeTree(Start.Head), {}, ModelGit_T::GetNow());
		const FString other = Commit(MakeTree(Start.Other), { head }, ModelGit_T::GetNow());
		const FString index = MakeTree(Start.Index);
		EXPECT_EQ(Run({ "update-ref", "refs/heads/main", head }).ExitCode, 0);
		EXPECT_EQ(Run({ "update-ref", "refs/heads/other", other }).ExitCode, 0);
		const int64 hourAgo = ModelGit_T::GetNow() - 3600;
		const FString tree = MakeTree(Start.Head);
		Older =
			Commit(tree, { head, Commit(tree, { head }, hourAgo), Commit(MakeTree(Start.Work), {}, hourAgo) }, hourAgo);
		EXPECT_EQ(Run({ "stash", "store", "-m", "older", Older }).ExitCode, 0);
		EXPECT_EQ(Run({ "read-tree", index }).ExitCode, 0);
		for (const FStringView file : kStateFiles)
		{
			const std::filesystem::path place = Root / ".git" / file.ToPath();
			State[FString(file)] = platform::ReadFileBytes(place).value_or(std::vector<uint8>());
		}
		EXPECT_TRUE(Provider.Detect(FString::FromPath(Tree.ProjectContent())));
	}

	test::SProcessResult Run (const std::vector<FString>& Arguments) const
	{
		// Another thread's git ends, and takes the folder with it that this one's output was about to go to: that git has not
		// begun, and is started once more.
		test::SProcessResult result;
		for (uint32 turn = 0u; turn < 100u; ++turn)
		{
			result = test::RunGit(Git, Root, Arguments);
			if (result.ExitCode != -1 || !result.Errors.StartsWith("cannot create the child's standard handles"))
			{
				break;
			}
		}
		return result;
	}

	// Everything as Start has it, with the files of Work. What the repository remembers of that is in these few files.
	void Begin (const Start_T& Work)
	{
		LossTree_T::PutTree(Root, Work);
		for (const FStringView file : kStateFiles)
		{
			const std::filesystem::path place = Root / ".git" / file.ToPath();
			EXPECT_TRUE(platform::WriteFileBytes(place, State[FString(file)]));
		}
		(void)Run({ "update-index", "-q", "--refresh" });   // it says which files are not as they were
	}

	[[nodiscard]] test::SProcessResult Do (Act_E Act) const
	{
		const std::vector<FString> arguments[] = {
			{ "clean", "-fdq" }, { "reset", "-q", "--hard" }, { "checkout", "-q", "." }, { "add", "-A" },
			{ "stash", "push", "-q" }, { "stash", "push", "-q", "-u" }, { "stash", "push", "-q", "--staged" },
			{ "switch", "-q", "other" }, { "switch", "-q", "main" }, { "stash", "pop", "-q" }
		};
		return Run(arguments[static_cast<size_t>(Act)]);
	}

	void See (const WorkTree_T& Before, uint64 StampBefore, Seen_T& Out)
	{
		SeeFiles(Root, Before, Out);
		Out.bSeenByLook = Provider.Look().Stamp != StampBefore;
		Out.Index = ReadList(Run({ "ls-files", "-s", "-z" }).Output, 1u);
		// "<before> <commit> <who> <when>\t<words>", the newest last.
		std::vector<FString> commits;
		const FString log = platform::ReadFileText(Root / ".git" / "logs" / "refs" / "stash").value_or(FString());
		for (const FStringView line : log.View().Split('\n', EStringSplit::SkipEmpty))
		{
			commits.insert(commits.begin(), FString(line.SplitFirst(' ').Right.SplitFirst(' ').Left));
		}
		for (const FString& commit : commits)
		{
			Out.Stashes.push_back(commit != Older ? ReadStash(commit) : std::pair<Files_T, Files_T>());
		}
	}

	std::filesystem::path Git;
	test::discovery::CDiscoveryTree Tree;
	std::filesystem::path Root;
	CGitVcsProvider Provider;
	bool bOwn = false;

private:
	// The texts get into the repository from files, which it ignores.
	void AddTexts (std::initializer_list<const Files_T*> All)
	{
		std::vector<FString> arguments { "hash-object", "-w", "--no-filters", "--" };
		std::set<FString> texts;
		for (const Files_T* const files : All)
		{
			for (const auto& [name, text] : *files)
			{
				texts.insert(text);
			}
		}
		texts.insert("збережено людиною\n");
		uint32 count = 0u;
		for (const FString& text : texts)
		{
			const FString place = FString::Format("Local/{}", ++count);
			EXPECT_TRUE(platform::WriteFileText(Root / place.ToPath(), text));
			arguments.push_back(place);
		}
		const FString listed = Run(arguments).Output;
		auto text = texts.begin();
		for (const FStringView id : listed.View().Split('\n', EStringSplit::SkipEmpty | EStringSplit::Trim))
		{
			Ids.emplace(*text, FString(id));
			Texts.emplace(FString(id), *text++);
		}
		EXPECT_EQ(Texts.size(), texts.size());
	}

	[[nodiscard]] FString MakeTree (const Files_T& Files) const
	{
		std::vector<FString> arguments { "update-index", "--add" };
		for (const auto& [name, text] : Files)
		{
			arguments.push_back("--cacheinfo");
			arguments.push_back(FString::Format("100644,{},{}", Ids.at(text), name));
		}
		EXPECT_EQ(Run({ "read-tree", "--empty" }).ExitCode, 0);
		EXPECT_EQ(Run(arguments).ExitCode, 0);
		return FString(Run({ "write-tree" }).Output.View().TrimEnd());
	}

	[[nodiscard]] FString Commit (const FString& TreeId, const std::vector<FString>& Parents, int64 Time) const
	{
		FString text = FString::Format("tree {}\n", TreeId);
		for (const FString& parent : Parents)
		{
			text.AppendFormat("parent {}\n", parent);
		}
		text.AppendFormat("author FRT Test <frt-test@example.invalid> {} +0000\n", Time);
		text.AppendFormat("committer FRT Test <frt-test@example.invalid> {} +0000\n\nof a test\n", Time);
		EXPECT_TRUE(platform::WriteFileText(Root / "Local" / "commit", text));
		return FString(Run({ "hash-object", "-t", "commit", "-w", "Local/commit" }).Output.View().TrimEnd());
	}

	// "<mode> [<type>] <id> ...\t<name>\0"
	[[nodiscard]] Files_T ReadList (const FString& Listed, uint32 IdAt) const
	{
		Files_T files;
		for (const FStringView entry : Listed.View().Split('\0', EStringSplit::SkipEmpty))
		{
			const auto name = entry.SplitFirst('\t');
			std::vector<FStringView> words;
			for (const FStringView word : name.Left.Split(' ', EStringSplit::SkipEmpty))
			{
				words.push_back(word);
			}
			const auto text = Texts.find(FString(words.size() > IdAt ? words[IdAt] : FStringView()));
			files.emplace(FString(name.Right), text != Texts.end() ? text->second : FString("?"));
		}
		return files;
	}

	// The files that git knew, and those that it did not.
	[[nodiscard]] const std::pair<Files_T, Files_T>& ReadStash (const FString& Commit)
	{
		const auto found = Read.find(Commit);
		if (found != Read.end())
		{
			return found->second;
		}
		const auto list = [&] (FString Tree)
		{
			return ReadList(Run({ "ls-tree", "-r", "-z", "--full-tree", std::move(Tree) }).Output, 2u);
		};
		return Read.emplace(Commit, std::pair(list(Commit), list(Commit + "^3"))).first->second;
	}

	std::map<FString, FString> Ids;     // by the text
	std::map<FString, FString> Texts;   // by the id
	FString Older;                      // the id of a commit
	std::map<FString, std::vector<uint8>> State;
	std::map<FString, std::pair<Files_T, Files_T>> Read;   // stashes, by their commits
	static constexpr FStringLiteral kStateFiles[] = { "HEAD", "index", "refs/stash", "logs/refs/stash" };
};


void SeeModel (LossTree_T& Model, const WorkTree_T& Before, uint64 StampBefore, Seen_T& Out)
{
	SeeFiles(Model.Git.GetRoot(), Before, Out);
	Out.bSeenByLook = Model.Provider.Stamp != StampBefore;
	Out.Index = Model.Git.GetIndex();
	for (const Stash_T& stash : Model.Git.Stashes)
	{
		const bool bOlder = stash.Time < ModelGit_T::GetNow() - 1800;
		Out.Stashes.emplace_back(bOlder ? Files_T() : stash.Work, bOlder ? Files_T() : stash.Untracked);
	}
}

// What the writer asks for each of Names: its state, and whether it is put away, by its name alone and by the bytes of Texts, for a
// file that was there before and for a new one.
void Ask (
	IVcsProvider& Provider,
	const std::filesystem::path& Root,
	const Files_T& Names,
	const std::filesystem::path& Texts,
	bool bStates,
	bool bPutAway,
	Seen_T& Out)
{
	std::vector<FString> files;
	std::vector<VcsMissing_D> asked;
	uint32 count = 0u;
	for (const auto& [name, text] : Names)
	{
		const FString file = FString::FromPath(Root / name.ToPath());
		const std::filesystem::path other = Texts / FString::Format("{}", ++count).ToPath();
		files.push_back(file);
		asked.push_back({ file });
		asked.push_back({ file, FString::FromPath(other) });
		asked.push_back({ file, FString(), true });
	}
	if (bStates)
	{
		std::vector<SVcsStatus> states;
		EXPECT_EQ(Provider.StatusOf(files, states).Error, EVcsError::None);
		for (const SVcsStatus& state : states)
		{
			Out.States.push_back(state.State);
		}
	}
	if (bPutAway)
	{
		const auto since = std::chrono::system_clock::now() - std::chrono::minutes(10);
		EXPECT_EQ(Provider.FindPutAway(asked, since, Out.PutAway, {}).Error, EVcsError::None);
	}
}

// A file that git knows, and that the newest stash has a change of; empty: it has none.
[[nodiscard]] FString FindStashed (const ModelGit_T& Git)
{
	const Files_T index = Git.GetIndex();
	const Stash_T& stash = Git.Stashes.front();
	const auto found = std::ranges::find_if(stash.Work, [&] (const auto& File)
	{
		const FString* const head = FindText(stash.Head, File.first);
		return index.contains(File.first) && head != nullptr && *head != File.second;
	});
	return found != stash.Work.end() ? found->first : FString();
}

// The first file that Before has and Now does not.
[[nodiscard]] const std::pair<const FString, WorkFile_T>* FindGone (const WorkTree_T& Before, const Files_T& Now)
{
	const auto gone = std::ranges::find_if(Before.Files, [&] (const auto& File) { return !Now.contains(File.first); });
	return gone != Before.Files.end() ? &*gone : nullptr;
}


class OpLossMatrixGitTest_T : public ::testing::Test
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

	// Every other sequence, or all of them, on what the operation of a cut leaves when it is cut there. Which ones changes from cut
	// to cut, so each is played on several. Returns how many commands were played.
	uint32 Play (LossTree_T& Model, uint32 Cut, bool bAll) const
	{
		const Cut_D& from = kCuts[Cut];
		Start_T start = Model.GetStart(from.Operation);
		const SAssetOp op = Model.Begin(start);
		SAssetWriteReport report;
		from.bInCopy
			? Model.GetWriter().SetStopInCopyForTest(from.Steps, {}, true)
			: Model.GetWriter().SetStopAfterStepForTest(from.Steps);
		(void)Model.GetWriter().Run(op, report);
		const WorkTree_T cut = ReadWorkTree(Model.Git.GetRoot());
		EXPECT_EQ(
			std::ranges::any_of(cut.Files, [] (const auto& File) { return IsIgnored(File.first); }), from.bInCopy);
		start.Work = GetTexts(cut);
		start.Folders.assign(cut.Folders.begin(), cut.Folders.end());

		// Every name that is or was, with the text that is asked for: the last one that it had.
		Files_T names = Model.GetStart(from.Operation).Work;
		for (const auto& [name, text] : start.Work)
		{
			names.insert_or_assign(name, text);
		}
		names.erase(".gitignore");                                                       // outside the mount, so the provider knows nothing of it
		std::erase_if(names, [] (const auto& File) { return IsIgnored(File.first); });   // nobody asks for the engine's own
		const std::filesystem::path texts = Model.Outside / "Тексти";
		uint32 count = 0u;
		for (const auto& [name, text] : names)
		{
			EXPECT_TRUE(platform::WriteFileText(texts / FString::Format("{}", ++count).ToPath(), text));
		}

		uint32 played = 0u;
		RealGit_T real(Git, FString::Format("Справжній {}", Cut), start);
		for (size_t sequence = bAll ? 0u : Cut % 2u; real.bOwn && sequence < std::size(kSequences);
			sequence += bAll ? 1u : 2u)
		{
			(void)Model.Begin(start);
			Files_T& older = Model.Git.Stashes.back().Untracked;   // a pop without a stash before it takes that
			older = start.Work;
			std::erase_if(older, [] (const auto& File) { return IsIgnored(File.first); });
			real.Begin(start);
			const WorkTree_T first = ReadWorkTree(Model.Git.GetRoot());
			bool bInTheWay = false;   // of what the next pop brings
			FString done = FString::Format(
				"{}, cut after {}{}:", kOperationNames[static_cast<uint32>(from.Operation)], from.Steps,
				from.bInCopy ? " in the copy" : "");
			for (const Act_E act : kSequences[sequence])
			{
				done.AppendFormat(" {}", kActNames[static_cast<size_t>(act)]);
				SCOPED_TRACE(done.CStr());
				const WorkTree_T beforeModel = ReadWorkTree(Model.Git.GetRoot());
				const WorkTree_T beforeReal = ReadWorkTree(real.Root);
				if (act >= Act_E::PutBack)
				{
					const auto* const gone = FindGone(first, GetTexts(beforeModel));
					const Files_T index = Model.Git.GetIndex();
					const bool bSaves = act != Act_E::PutBack;
					const FString name = act == Act_E::SaveStashed ? FindStashed(Model.Git)
						: bSaves ? index.rbegin()->first
						: gone != nullptr ? gone->first
						: FString();
					const FString text = bSaves ? FString("збережено людиною\n")
						: gone != nullptr ? gone->second.Text
						: FString();
					bInTheWay = bInTheWay || (act == Act_E::SaveStashed && !name.IsEmpty());
					for (const std::filesystem::path& root : { Model.Git.GetRoot(), real.Root })
					{
						EXPECT_TRUE(name.IsEmpty() || platform::WriteFileText(root / name.ToPath(), text));
					}
					continue;
				}
				const uint64 stamp = real.Provider.Look().Stamp;
				const uint64 stampOfModel = Model.Provider.Stamp;
				// The questions cost most of the time: each once behind every kind of a stash, and at the end.
				const bool bLast = act == kSequences[sequence].back();
				const bool bStash = kSequences[sequence].back() == Act_E::Pop && !bLast && sequence < 9u;
				Seen_T one;
				Seen_T other;
				one.bWell = Model.Provider.Run(static_cast<GitCommand_E>(act));
				const test::SProcessResult said = real.Do(act);
				other.bWell = said.ExitCode == 0;
				SeeModel(Model, beforeModel, stampOfModel, one);
				real.See(beforeReal, stamp, other);
				Ask(Model.Provider, Model.Git.GetRoot(), names, texts, bLast, bStash, one);
				Ask(real.Provider, real.Root, names, texts, bLast, bStash, other);
				EXPECT_EQ(one.bWell, other.bWell) << said.ExitCode << ": " << said.Errors.CStr();
				if (act == Act_E::Pop && bInTheWay)
				{
					EXPECT_FALSE(other.bWell);
					++Refused;
				}
				EXPECT_EQ(one.bSeenByLook, other.bSeenByLook);
				EXPECT_TRUE(one.Files == other.Files)
					<< "the model has" << Describe(one.Files).CStr() << "\n  git has" << Describe(other.Files).CStr();
				EXPECT_TRUE(one.Folders == other.Folders);
				EXPECT_TRUE(one.Kept == other.Kept) << one.Kept.size() << " and " << other.Kept.size();
				EXPECT_TRUE(one.Index == other.Index)
					<< "the model has" << Describe(one.Index).CStr() << "\n  git has" << Describe(other.Index).CStr();
				EXPECT_EQ(one.Stashes.size(), other.Stashes.size());
				for (size_t stash = 0u; stash < std::min(one.Stashes.size(), other.Stashes.size()); ++stash)
				{
					EXPECT_TRUE(one.Stashes[stash] == other.Stashes[stash])
						<< "stash " << stash << ": the model has" << Describe(one.Stashes[stash].first).CStr()
						<< "\n   and not known" << Describe(one.Stashes[stash].second).CStr() << "\n  git has"
						<< Describe(other.Stashes[stash].first).CStr() << "\n   and not known"
						<< Describe(other.Stashes[stash].second).CStr();
				}
				EXPECT_TRUE(one.States == other.States);
				EXPECT_EQ(one.PutAway, other.PutAway);
				++played;
				if (HasFailure())
				{
					return played;
				}
			}
		}
		return played;
	}

	std::filesystem::path Git;
	mutable std::atomic<uint32> Refused = 0u;   // pops, since a file that they would write was saved
};
}


TEST_F(OpLossMatrixGitTest_T, TheModelDoesWhatGitDoes)
{
	const auto began = std::chrono::steady_clock::now();
	// Whatever becomes of a test's own repository: no git of this process looks for one further up.
	const test::CScopedEnvironment ceiling(
		"GIT_CEILING_DIRECTORIES", FString::FromPath(std::filesystem::temp_directory_path(), EPathStyle::Generic));
	const bool bAll = platform::GetEnvironmentValue("FRT_LOSS_MATRIX") == "all";
	std::atomic<uint32> next = 0u;
	std::atomic<uint32> played = 0u;
	{
		std::vector<std::jthread> threads;
		for (uint32 thread = 0u; thread < std::min(12u, std::max(1u, std::thread::hardware_concurrency() / 2u));
			++thread)
		{
			threads.emplace_back([&, thread]
			{
				LossTree_T model(FString::Format("Модель {}", thread));
				for (uint32 cut = next++; cut < std::size(kCuts); cut = next++)
				{
					played += Play(model, cut, bAll);
				}
			});
		}
	}
	const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
	EXPECT_NE(Refused.load(), 0u);
	RecordProperty("commands", static_cast<int>(played.load()));
	std::printf("%u commands beside the real git in %lld ms\n", played.load(), static_cast<long long>(took.count()));
}
