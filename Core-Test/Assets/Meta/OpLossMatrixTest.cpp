// Orders of events around an operation of the asset writer that does not come to its end: which operation, where and how it is
// cut, what a command of git does to the files and when, what a person did meanwhile, and what comes after. No order may lose a
// content, part an asset from its meta, leave a meta alone or say something untrue.
//
// Not every order there is. Left out are:
//   - a second stop anywhere but at a few steps, and git at a look of a start or a Retry that began behind other steps;
//   - git beside a verb, beside Abandon, or beside a Retry that goes on with a killed operation, and git more than once;
//   - what a person saves when the operation was not killed, or before a pop or a switch back, and what he saves into a meta;
//   - a start or a verb where the files come back only after another start has seen that they are gone;
//   - a verb after anything but a kill, the scan of the assets behind the last start, `clean -x`, `stash -a`.
//
// Each order is a cell with a name of six words, "RenameFolder.kill7.stash-u.never.retry.nobody". Git is a model
// (OpLossMatrixGit.h) that OpLossMatrixGitTest.cpp holds against the real one; the writer is the engine's own. What fails today is
// in the table of OpLossMatrixKnown.h, and the test expects exactly that.
//
// A run plays a part of the cells, always the same one. Environment variables ask for others:
//   FRT_LOSS_MATRIX=all    plays all of them, which takes about half an hour
//   FRT_LOSS_CELL=<cells>  plays those ('*' stands for anything) and tells what happens in them
//   FRT_LOSS_FILES=1       tells with it which files are where after each event
//   FRT_LOSS_LIST=<file>   writes there what failed in each cell that was played
//   FRT_LOSS_TABLE=<file>  writes there the rows that the table would need, for the cells that were played
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include "OpLossMatrixDisk.h"
#include "OpLossMatrixGit.h"
#include "OpLossMatrixKnown.h"
#include "OpLossMatrixTree.h"
#include "Log/LogCapture.h"

#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Meta/OpSummary.h"
#include "Assets/Meta/OpUndo.h"
#include "Containers/PathGlob.h"
#include "Containers/String.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::loss;


namespace
{
// ---- the cells ----

// How the operation is cut, and when git comes. The first number of a cell is the step or the look at git that it happens at.
enum class When_E : uint8
{
	Kill,          // the process is killed after a step, and git comes before the next one starts
	KillInCopy,    // the same in the middle of a copy
	KillCopied,    // the same when all of the copy is written, and it has no name yet
	KillUnnoted,   // the same when the file of the last step has gone or come, and the journal does not say so yet
	End,           // git is at work, the process ends in order, and then git comes to its end
	Patience,      // git is at work for longer than the writer waits, and comes to its end afterwards
	LockLeft,      // git has done its work and crashed: its lock stays until a person deletes it
	Beside,        // git comes and goes between two looks of the writer
	Seen,          // the writer sees it at work once
	Late,          // git comes and goes behind the writer's look, right before a file goes
	InStart,       // killed after a step, and git comes at a look of the start that goes on with it
	InRetry,       // stopped at a step, and git comes at a look of the Retry
	RetryKilled,   // killed after a step, git comes, and the first Retry is killed after a step as well
	Count
};

constexpr FStringLiteral kWhenNames[] = {
	"kill", "killcopy", "killcopied", "killunnoted", "end", "patience", "lockleft", "beside", "seen", "late", "instart",
	"inretry",
	"retrykill"
};


enum class Git_E : uint8
{
	None,
	Clean,
	Reset,
	ResetClean,
	Checkout,
	Stash,
	StashAll,
	AddStash,
	StashStaged,
	Switch,
	Count
};

constexpr FStringLiteral kGitNames[] = {
	"nothing", "clean", "reset", "reset+clean", "checkout", "stash", "stash-u", "add+stash", "stash-staged", "switch"
};


// When what git took is asked back: by a pop, or by switching back.
enum class Back_E : uint8
{
	Never,
	Soon,    // before anything else happens
	Later,   // when the next start has said something
	Count
};

constexpr FStringLiteral kBackNames[] = { "never", "soon", "later" };


// What comes after. Then in each: the process ends in order, one more starts, and the tree is looked at.
enum class Follow_E : uint8
{
	Start,
	Retry,         // a start, and its "Retry"
	Abandon,       // a start, and its "Abandon"
	VerbRetry,     // `fix --retry`, with no start before it
	VerbAbandon,   // `fix --abandon`
	Count
};

constexpr FStringLiteral kFollowNames[] = { "start", "retry", "abandon", "verb-retry", "verb-abandon" };


// Who saved a file into a new one under its name, before git came or after it.
enum class Person_E : uint8
{
	Nobody,
	DoneBefore,   // the last file that the operation has made or moved, at its new place
	DoneAfter,
	OldBefore,   // the last one that it has moved or deleted, at its old place: a program had it open
	OldAfter,
	NextBefore,   // the next one
	NextAfter,
	Count
};

constexpr FStringLiteral kPersonNames[] = {
	"nobody", "done-before", "done-after", "old-before", "old-after", "next-before", "next-after"
};

constexpr uint8 kNoThen = 0xFFu;


struct Cell_D
{
	Operation_E Operation = Operation_E::DeleteOne;
	When_E When = When_E::Kill;
	uint8 At = 0u;
	uint8 Then = kNoThen;   // the second number, where there are two moments
	Git_E Git = Git_E::None;
	Back_E Back = Back_E::Never;
	Follow_E Follow = Follow_E::Start;
	Person_E Person = Person_E::Nobody;
};


template <typename T, size_t Count>
[[nodiscard]] FStringView GetWord (const FStringLiteral (&Words)[Count], T Value)
{
	return Words[static_cast<size_t>(Value)];
}

[[nodiscard]] FString GetName (const Cell_D& Cell)
{
	return FString::Format(
		"{}.{}{}{}.{}.{}.{}.{}", GetWord(kOperationNames, Cell.Operation), GetWord(kWhenNames, Cell.When), Cell.At,
		Cell.Then != kNoThen ? FString::Format("-{}", Cell.Then) : FString(), GetWord(kGitNames, Cell.Git),
		GetWord(kBackNames, Cell.Back), GetWord(kFollowNames, Cell.Follow), GetWord(kPersonNames, Cell.Person));
}

// Whether the process that ran the operation is killed, and git comes before anybody goes on.
[[nodiscard]] bool IsKill (When_E When)
{
	return When == When_E::Kill || When == When_E::KillInCopy || When == When_E::KillCopied
		|| When == When_E::KillUnnoted || When == When_E::RetryKilled;
}

[[nodiscard]] bool PutsAway (Git_E Git)
{
	return Git >= Git_E::Stash && Git <= Git_E::StashStaged;
}

[[nodiscard]] bool GoesBack (Git_E Git)
{
	return Git >= Git_E::Stash;
}


// ---- what has to hold ----

enum class Rule_E : uint8
{
	Lost,       // a content that is nowhere any more
	LostKept,   // the same, but git took it from a place where the operation had not been yet, and only its undo folder had it
	Apart,      // an asset that has no meta, or whose meta is somewhere else
	LoneMeta,
	Bare,        // a file of an asset without a meta, while the asset is whole at its other place
	Parted,      // apart or alone by a pop alone: by one that ends well, or since the other half is behind one that is refused
	Pop,         // `git stash pop` does not end well, and the operation had told the person to run it
	PopUntold,   // the same, and nobody had told him that files are in the stash
	Finished,    // it is said to be done, with no word of what is not as it wanted it
	Numbers,     // a number, or a file in a list, is not so
	Words,       // a sentence is not so
	Promise,     // "bring back those that are nowhere else", and they do not
	Stuck,       // a Retry that nothing stands in the way of does not get through
	Count
};

constexpr FStringLiteral kRuleNames[] = {
	"lost", "lost-kept", "apart", "lone-meta", "bare", "parted", "pop", "pop-untold", "finished", "numbers", "words",
	"promise",
	"stuck"
};


constexpr FStringLiteral kNoFile = "-";


struct Failure_T
{
	Rule_E Rule = Rule_E::Lost;
	FString File;   // git's name of what is lost, apart or alone; kNoFile where the rule is about no single one
	FString What;
};


struct Result_T
{
	bool bApplies = true;   // false: this order of events does not come about, or is another cell's
	std::vector<Failure_T> Failures;
	std::vector<FString> Events;   // in words, when somebody wants them
};


// A content that has to be somewhere: one of Any will do, since the later one was made from the earlier one.
struct Owed_T
{
	FString What;
	FString File;   // git's name of it, or of where the operation puts it
	std::vector<FString> Any;
	FString ReplacedAt;      // the operation puts another file there, which it brings from where that stays
	FString ComesTo;         // only an earlier undo folder has it, and the operation puts it there
	bool bLetGo = false;     // git or a person took it, and nobody else had it
	bool bKept = false;      // git took it from a place where the operation had not been, and its undo folder has it
	bool bMissing = false;   // at the last event
	FString MissingSince;
};


// An asset by its GUID, and where its file can be.
struct Identity_T
{
	SGuid Guid;
	std::vector<FString> Places;
	bool bDeleted = false;   // the operation is to delete it
	bool bLetGo = false;     // git parted the two where the operation had not been
	bool bNotOurs = false;   // they were apart before anybody went on, and the operation had not been at either
	bool bApart = false;     // at the last event
	FString ApartSince;
};


// What is the same for all cells of an operation.
struct Case_T
{
	const Start_T* Start = nullptr;
	std::vector<SAssetOpStep> Steps;   // as the journal has them
	std::vector<Owed_T> Owed;
	std::vector<Identity_T> Identities;
	uint32 Looks = 0u;                       // at git, in a run that nobody disturbs
	std::map<uint32, uint32> LooksOfStart;   // of the start after a kill, by the step
	std::map<uint32, uint32> LooksOfRetry;   // of the Retry, by the look at which the run was stopped
};


constexpr FStringLiteral kPersonText = "збережено людиною, нове\n";

[[nodiscard]] FStringView GetGuidText (const FString& Meta)
{
	constexpr FStringView kKey = "Guid: ";
	const auto found = Meta.View().SplitFirst(kKey);
	return found.Right.Len() >= SGuid::TextLength ? found.Right.Left(SGuid::TextLength) : FStringView();
}

[[nodiscard]] bool IsMeta (const FString& Name)
{
	return Name.EndsWith(".meta");
}

[[nodiscard]] FString GetSource (const FString& Meta)
{
	return FString(Meta.View().LeftChop(5u));
}

// What a failure can be about, without the folder that all of it is in. A row of the table has a bit for each, so they are 64 at
// most.
[[nodiscard]] const std::vector<FString>& GetFileNames ()
{
	static const std::vector<FString> kNames = []
	{
		std::vector<FString> all { FString(kNoFile) };
		const auto add = [&all] (FStringView Folder, FStringView Name)
		{
			const FString file(FStringView(GetGitName(Join(Folder, Name))).SplitFirst('/').Right);
			all.push_back(file);
			all.push_back(file + ".meta");
		};
		for (const FStringView folder : { FStringView(kFolder), FStringView(kNewFolder) })
		{
			for (const Asset_T& asset : kAssets)
			{
				add(folder, asset.Name);
			}
		}
		for (size_t asset = 0u; asset < std::size(kCopyGuids); ++asset)
		{
			add(kCopyFolder, kAssets[asset].Name);
		}
		add(kImportFolder, "Привезений 0.txt");
		add(kImportFolder, "Привезений 1.txt");
		add(kFolder, "Привезений 1.txt");
		for (size_t file = 0u; file < std::size(kBareGuids); ++file)
		{
			add(kBareFolder, FString::Format("Голий {}.txt", file));
		}
		for (const FStringView document : kDocuments)
		{
			all.emplace_back(FStringView(GetGitName(document)).SplitFirst('/').Right);
		}
		all.emplace_back("Решта.txt");
		return all;
	}();
	return kNames;
}

// Which of GetFileNames File is.
[[nodiscard]] uint8 GetFileWord (const FString& File)
{
	const std::vector<FString>& names = GetFileNames();
	const FStringView file = File.StartsWith("Content/") ? File.View().SplitFirst('/').Right : File.View();
	const auto name = std::ranges::find(names, file, &FString::View);
	EXPECT_TRUE(name != names.end()) << "the table has no word for " << File.CStr();
	return name != names.end() ? static_cast<uint8>(name - names.begin()) : uint8(0u);
}

[[nodiscard]] bool MakesFile (const SAssetOpStep& Step)
{
	return Step.Kind == EAssetOpStep::Move || Step.Kind == EAssetOpStep::WriteFile
		|| Step.Kind == EAssetOpStep::CopyFile;
}

[[nodiscard]] bool IsFileStep (const SAssetOpStep& Step)
{
	return MakesFile(Step) || Step.Kind == EAssetOpStep::Trash;
}

// Where the file of Step is once it is done: git's name of it.
[[nodiscard]] FString GetTarget (const SAssetOpStep& Step)
{
	return GetGitName(Step.ToPath.IsEmpty() ? Step.Path : Step.ToPath);
}

[[nodiscard]] FString GetText (const SAssetOpStep& Step)
{
	return FString(
		FStringView(reinterpret_cast<const char*>(Step.Bytes.data()), static_cast<uint32>(Step.Bytes.size())));
}

[[nodiscard]] FStringView GetStepWord (EAssetOpStep Kind)
{
	switch (Kind)
	{
		case EAssetOpStep::MakeFolder: return "make the folder";
		case EAssetOpStep::RemoveEmptyFolder: return "remove the folder";
		case EAssetOpStep::WriteFile: return "write";
		case EAssetOpStep::CopyFile: return "copy";
		case EAssetOpStep::Move: return "move";
		case EAssetOpStep::Trash: return "trash";
	}
	return {};
}

[[nodiscard]] std::optional<uint32> FindIn (FStringView Text, FStringView Needle)
{
	const uint32 at = Text.Find(Needle);
	return at != FStringView::NotFound ? std::optional(at) : std::nullopt;
}

// The number right before At in Text, with the word that stands between ("12 are in"); nullopt: none.
[[nodiscard]] std::optional<size_t> ReadNumberBefore (FStringView Text, uint32 At)
{
	FStringView before = Text.Left(At).TrimEnd();
	for (const FStringView word : { FStringView("is"), FStringView("are") })
	{
		if (before.EndsWith(word))
		{
			before = before.LeftChop(word.Len()).TrimEnd();
		}
	}
	uint32 begin = before.Len();
	while (begin > 0u && before[begin - 1u] >= '0' && before[begin - 1u] <= '9')
	{
		--begin;
	}
	const std::optional<uint32> number = before.RightChop(begin).ToUInt32();
	return number.has_value() ? std::optional<size_t>(*number) : std::nullopt;
}


/**
 * Plays one cell after another in a tree of its own. What a process of the engine does at a start, for a button, for a verb and
 * at its end is done here with the same calls in the same order: AssetRepairs.cpp and AssetTool's MetaCommandlets.cpp.
 */
class Player_T
{
public:
	explicit Player_T (FStringView Name)
		: Tree(Name)
	{}

	// What every cell of Operation needs to know. It refers to this player's tree.
	[[nodiscard]] Case_T Learn (Operation_E Operation)
	{
		Case_T one;
		const Start_T& start = Tree.GetStart(Operation);
		one.Start = &start;
		Result_T unused;
		Out = &unused;
		Case = &one;
		{
			// The journal has the steps in the order that they run in, without those that have nothing to do.
			BeginOperation(start);
			Tree.GetWriter().SetStopAfterStepForTest(0u);
			SAssetWriteReport report;
			(void)Tree.GetWriter().Run(Op, report);
			const std::optional<SOpJournalEntry> entry = Tree.GetWriter().GetUnfinished();
			EXPECT_TRUE(entry.has_value());
			one.Steps = entry.has_value() ? entry->Op.Steps : std::vector<SAssetOpStep>();
		}
		ListOwed(one);
		ListIdentities(Operation, one);
		one.Looks = CountLooks([&]
		{
			BeginOperation(start);
			Watch();
			SAssetWriteReport report;
			EXPECT_EQ(Tree.GetWriter().Run(Op, report).Error, EVcsError::None);
		});
		const uint32 count = static_cast<uint32>(one.Steps.size());
		for (const uint32 step : GetSomeSteps(count))
		{
			one.LooksOfStart[step] = CountLooks([&]
			{
				BeginOperation(start);
				KillAfter(step);
				Tree.MakeWriter();
				Watch();
				SAssetWriteReport report;
				(void)Tree.GetWriter().FinishByItself(report);
			});
		}
		for (const uint32 look : GetSomeSteps(one.Looks))
		{
			one.LooksOfRetry[look] = CountLooks([&]
			{
				BeginOperation(start);
				StopAtLook(look);
				Tree.MakeWriter();
				Watch();
				SAssetWriteReport report;
				(void)Tree.GetWriter().RollForward(report);
			});
		}
		Out = nullptr;
		Case = nullptr;
		return one;
	}

	// A few of Count steps: the first and the last one, and some between them.
	[[nodiscard]] static std::vector<uint32> GetSomeSteps (uint32 Count)
	{
		std::set<uint32> steps { std::min(1u, Count), Count / 4u, Count / 2u, Count * 3u / 4u, Count };
		return { steps.begin(), steps.end() };
	}

	// InCase: of the operation of InCell. bInTells: with what happens, in words.
	[[nodiscard]] Result_T Play (const Case_T& InCase, const Cell_D& InCell, bool bInTells)
	{
		Result_T result;
		Out = &result;
		Cell = InCell;
		Case = &InCase;
		bTells = bInTells;
		BeginOperation(*Case->Start);
		PlayCell();
		Tree.Provider.OnLook = nullptr;
		Tree.Provider.OnFile = nullptr;
		Out = nullptr;
		Case = nullptr;
		return result;
	}

private:
	// ---- what every cell begins with ----

	void BeginOperation (const Start_T& Start)
	{
		Op = Tree.Begin(Start);
		Owed = Case->Owed;
		Identities = Case->Identities;
		Touched.clear();
		StepsDone = 0u;
		bGivenUp = false;
		LoneByGit.clear();
		Promised.clear();
		bTold = false;
		bPopFailed = false;
		bFired = false;
		bAtWork = false;
		bWent = false;
		Looks = 0u;
		FString why;
		EXPECT_TRUE(KeepForUndo(Op, Tree.Tree.Mounts, Tree.GetUndoFolder(Op), why)) << why.CStr();
	}

	void ListOwed (Case_T& OutCase) const
	{
		const Start_T& start = *OutCase.Start;
		std::map<FString, std::vector<FString>> metas;   // by the GUID, every text that the operation knows of it
		const auto addMeta = [&metas] (const FString& Text)
		{
			std::vector<FString>& texts = metas[FString(GetGuidText(Text))];
			if (!std::ranges::contains(texts, Text))
			{
				texts.push_back(Text);
			}
		};
		for (const auto& [name, text] : start.Work)
		{
			if (IsMeta(name))
			{
				addMeta(text);
			}
		}
		for (const auto& [name, text] : start.Kept)
		{
			if (!GetGuidText(text).IsEmpty())
			{
				addMeta(text);
			}
		}
		std::map<FString, FString> written;   // by the name, of a document
		for (const SAssetOpStep& step : OutCase.Steps)
		{
			if (step.Kind == EAssetOpStep::WriteFile && step.Prior == EAssetOpPrior::Holds)
			{
				IsMeta(step.Path)
					? addMeta(GetText(step))
					: void(written.emplace(GetGitName(step.Path), GetText(step)));
			}
		}
		const auto add = [&] (FString What, const FString& Text)
		{
			for (uint32 file = 0u; file < 5u; ++file)
			{
				if (Text == LossTree_T::GetOutsideText(file))
				{
					return;   // where it was imported from it is still
				}
			}
			if (std::ranges::any_of(
				OutCase.Owed, [&] (const Owed_T& Other) { return std::ranges::contains(Other.Any, Text); }))
			{
				return;
			}
			FString file = What;
			Owed_T owed { std::move(What), std::move(file), { Text } };
			if (const FStringView guid = GetGuidText(Text); !guid.IsEmpty())
			{
				owed.Any = metas.at(FString(guid));
			}
			if (const auto later = written.find(owed.What); later != written.end())
			{
				owed.Any.push_back(later->second);
			}
			for (const SAssetOpStep& step : OutCase.Steps)
			{
				const FString target = GetTarget(step);
				if (step.Kind != EAssetOpStep::CopyFile)
				{
					continue;
				}
				const FString* const source =
					FindText(start.Kept, FString(FStringView(step.Path).SplitLast("Undo/").Right));
				const bool bFromKept = !start.Work.contains(owed.What) && source != nullptr && *source == Text;
				owed.File = bFromKept ? target : owed.File;
				if (!IsMeta(target))
				{
					owed.ReplacedAt = target == owed.What ? target : owed.ReplacedAt;
					owed.ComesTo = bFromKept ? target : owed.ComesTo;
				}
			}
			OutCase.Owed.push_back(std::move(owed));
		};
		for (const auto& [name, text] : start.Work)
		{
			add(name, text);
		}
		for (const auto& [name, text] : start.Kept)
		{
			add(FString::Format("the kept file {}", FStringView(name).SplitLast('/').Right), text);
		}
	}

	void ListIdentities (Operation_E Operation, Case_T& OutCase) const
	{
		const auto add = [&] (FStringView Guid, std::vector<FString> MountPaths)
		{
			Identity_T one { ToGuid(Guid) };
			bool bHere = false;
			for (const FString& path : MountPaths)
			{
				one.Places.push_back(GetGitName(path));
				bHere = bHere || OutCase.Start->Work.contains(one.Places.back())
					|| std::ranges::any_of(OutCase.Steps, [&] (const SAssetOpStep& Step)
				{
					return IsFileStep(Step) && GetTarget(Step) == one.Places.back();
				});
				one.bDeleted = one.bDeleted || std::ranges::any_of(OutCase.Steps, [&] (const SAssetOpStep& Step)
				{
					return Step.Kind == EAssetOpStep::Trash && Step.Path == path;
				});
			}
			if (bHere)
			{
				OutCase.Identities.push_back(std::move(one));
			}
		};
		const bool bRenames = Operation == Operation_E::RenameFolder || Operation == Operation_E::UndoRename;
		for (const Asset_T& asset : kAssets)
		{
			std::vector<FString> places { Join(kFolder, asset.Name) };
			if (bRenames)
			{
				places.push_back(Join(kNewFolder, asset.Name));
			}
			add(asset.Guid, std::move(places));
		}
		for (uint32 asset = 0u; asset < std::size(kCopyGuids); ++asset)
		{
			add(kCopyGuids[asset], { Join(kCopyFolder, kAssets[asset].Name) });
		}
		add(kImportGuids[0], { Join(kImportFolder, "Привезений 0.txt") });
		add(kImportGuids[1], { Join(kImportFolder, "Привезений 1.txt"), Join(kFolder, "Привезений 1.txt") });
	}

	// ---- moments ----

	void Watch ()
	{
		Looks = 0u;
		Tree.Provider.OnLook = [this] { ++Looks; };
	}

	template <typename TRun>
	[[nodiscard]] uint32 CountLooks (TRun&& Run)
	{
		Run();
		Tree.Provider.OnLook = nullptr;
		return Looks;
	}

	void KillAfter (uint32 Step)
	{
		SAssetWriteReport report;
		Tree.GetWriter().SetStopAfterStepForTest(Step);
		(void)Tree.GetWriter().Run(Op, report);
		Touch(Step);
	}

	// As a process leaves it that ends between a change of the disk and the note of it. Only then a copy gets its second name.
	void ForgetLastNote (uint32 Step)
	{
		EXPECT_TRUE(COpJournal(Tree.GetWriter().GetJournalPath()).Note(Op.Id, Step - 1u, false));
		if (Case->Steps[Step - 1u].Kind == EAssetOpStep::CopyFile)
		{
			platform::RemoveFile(Tree.GetUndoFolder(Op) / FString::Format("second-{}", Step - 1u).ToPath());
		}
	}

	// Git is at work at a look, for longer than anybody waits, and has done nothing in the end.
	void StopAtLook (uint32 Look)
	{
		Looks = 0u;
		Tree.Provider.OnLook = [this, Look]
		{
			if (++Looks == Look)
			{
				Touch(Tree.GetWriter().GetStepsDone());
				Tree.Provider.Activity = VcsActivity_E::Locked;
				Tree.Provider.PatienceMs = 1u;
			}
		};
		SAssetWriteReport report;
		(void)Tree.GetWriter().Run(Op, report);
		Tree.Provider.OnLook = nullptr;
		Tree.Provider.Activity = VcsActivity_E::Quiet;
		Tree.Provider.PatienceMs = 30000u;
	}

	// The first Count steps are done: the operation has been where their files are and were.
	void Touch (uint32 Count)
	{
		StepsDone = std::max<size_t>(StepsDone, Count);
		for (uint32 index = 0u; index < std::min<size_t>(Count, Case->Steps.size()); ++index)
		{
			const SAssetOpStep& step = Case->Steps[index];
			if (IsFileStep(step))
			{
				Touched.insert(GetTarget(step));
				if (step.Kind == EAssetOpStep::Move)
				{
					Touched.insert(GetGitName(step.Path));
				}
			}
		}
	}

	// Lets git come at look At of whoever looks from now on.
	void Arm (When_E When, uint32 At)
	{
		Looks = 0u;
		bFired = false;
		const auto fire = [this]
		{
			bFired = true;
			Touch(Tree.GetWriter().GetStepsDone());
		};
		const VcsActivity_E at = PutsAway(Cell.Git) ? VcsActivity_E::Rewriting : VcsActivity_E::Locked;
		Tree.Provider.OnLook = [this, When, At, fire, at]
		{
			++Looks;
			if (bAtWork)
			{
				Tree.Provider.Activity = VcsActivity_E::Quiet;
				bAtWork = false;
				DoGit();
			}
			if (Looks != At || bFired || When == When_E::Late)
			{
				return;
			}
			fire();
			switch (When)
			{
				case When_E::End:
					Tree.Provider.Activity = at;
					Tree.bEnding = true;
					break;
				case When_E::Patience:
					Tree.Provider.Activity = at;
					Tree.Provider.PatienceMs = 1u;
					break;
				case When_E::LockLeft:
					DoGit();
					Tree.Provider.Activity = VcsActivity_E::Locked;
					Tree.Provider.PatienceMs = 1u;
					break;
				case When_E::Seen:
					Tree.Provider.Activity = at;
					bAtWork = true;
					break;
				default: DoGit(); break;
			}
		};
		if (When == When_E::Late)
		{
			Tree.Provider.OnFile = [this, At, fire]
			{
				if (Looks == At && !bFired)
				{
					fire();
					DoGit();
				}
			};
		}
	}

	void Disarm ()
	{
		Tree.Provider.OnLook = nullptr;
		Tree.Provider.OnFile = nullptr;
		Tree.Provider.Activity = VcsActivity_E::Quiet;
		Tree.Provider.PatienceMs = 30000u;
		Tree.bEnding = false;
		if (std::exchange(bAtWork, false))
		{
			DoGit();   // the writer has looked for the last time, and goes no more by what it saw then
		}
	}

	// ---- the order of events ----

	void PlayCell ()
	{
		const uint32 count = static_cast<uint32>(Case->Steps.size());
		bool bSameProcess = false;   // the one that ran the operation goes on
		switch (Cell.When)
		{
			case When_E::Kill:
			case When_E::KillInCopy:
			case When_E::KillCopied:
			case When_E::KillUnnoted:
			case When_E::RetryKilled:
			{
				if (Cell.When == When_E::KillUnnoted && (Cell.At == 0u || !IsFileStep(Case->Steps[Cell.At - 1u])))
				{
					Out->bApplies = false;
					return;
				}
				const bool bCopied = Cell.When == When_E::KillCopied;
				if (Cell.When == When_E::KillInCopy || bCopied)
				{
					if (Cell.At >= count || Case->Steps[Cell.At].Kind != EAssetOpStep::CopyFile)
					{
						Out->bApplies = false;
						return;
					}
					Tree.GetWriter().SetStopInCopyForTest(Cell.At, {}, bCopied);
					SAssetWriteReport report;
					(void)Tree.GetWriter().Run(Op, report);
					Touch(Cell.At);
				}
				else
				{
					KillAfter(Cell.At);
				}
				Tell([&]
				{
					return FString::Format(
						"the process is killed after step {} of {}{}; done last: {}; next: {}", Cell.At, count,
						bCopied ? ", when the next one has written its file and not named it"
							: Cell.When == When_E::KillInCopy ? ", in the middle of the next one"
							: Cell.When == When_E::KillUnnoted ? ", which the journal does not say yet"
							: "",
						DescribeStep(Cell.At - 1u), DescribeStep(Cell.At));
				});
				Tree.MakeWriter();
				if (Cell.When == When_E::KillUnnoted)
				{
					ForgetLastNote(Cell.At);
				}
				if (!Save(false))
				{
					return;
				}
				if (!DoGit())
				{
					Out->bApplies = false;   // as the cell without git
					return;
				}
				if (!Save(true))
				{
					return;
				}
				break;
			}
			case When_E::InStart:
				KillAfter(Cell.At);
				Tell([&] { return FString::Format("the process is killed after step {} of {}", Cell.At, count); });
				Tree.MakeWriter();
				Arm(Cell.Git == Git_E::Clean ? When_E::Beside : When_E::Seen, Cell.Then);
				(void)StartAgain();
				Disarm();
				bSameProcess = true;
				break;
			case When_E::InRetry:
				StopAtLook(Cell.At);
				Tell([&]
				{
					return FString::Format("the operation stops at look {}, beside a git that does nothing", Cell.At);
				});
				if (!IsUnfinished())
				{
					Out->bApplies = false;
					return;
				}
				Tree.MakeWriter();
				Arm(Cell.Git == Git_E::Clean ? When_E::Beside : When_E::Seen, Cell.Then);
				(void)RetryOnce(false);
				Disarm();
				bSameProcess = true;
				break;
			default:
				Arm(Cell.When, Cell.At);
				RunOperation();
				Disarm();
				if (bFired && (Cell.When == When_E::End || Cell.When == When_E::Patience))
				{
					if (Cell.When == When_E::End)
					{
						EndProcess();
					}
					DoGit();
				}
				bSameProcess = Cell.When != When_E::End;
				Tree.MakeWriter();
				break;
		}
		if (!IsKill(Cell.When) && !bFired)
		{
			Out->bApplies = false;
			return;
		}
		if (Cell.Back == Back_E::Soon && !GoBack())
		{
			Out->bApplies = false;
			return;
		}
		GoOn(bSameProcess);
	}

	void GoOn (bool bSameProcess)
	{
		const bool bVerb = Cell.Follow == Follow_E::VerbRetry || Cell.Follow == Follow_E::VerbAbandon;
		const bool bAbandons = Cell.Follow == Follow_E::Abandon || Cell.Follow == Follow_E::VerbAbandon;
		if (Cell.When == When_E::RetryKilled)
		{
			if (!bVerb)
			{
				(void)StartAgain();
			}
			if (!IsUnfinished())
			{
				Out->bApplies = false;
				return;
			}
			Tree.GetWriter().SetStopAfterStepForTest(Cell.Then);
			SAssetWriteReport report;
			FString error;
			if (Tree.GetWriter().RollForward(report, &error) || !error.StartsWith("stopped by a test"))
			{
				Out->bApplies = false;
				return;
			}
			Tell([&] { return FString::Format("a Retry is killed after step {}", Cell.Then); });
			Tree.MakeWriter();
		}
		if (Cell.Follow == Follow_E::Start)
		{
			if (bSameProcess)
			{
				EndProcess();
			}
			(void)StartAgain();
		}
		else
		{
			if (!bSameProcess && !bVerb)
			{
				(void)StartAgain();
			}
			if (!IsUnfinished())
			{
				Out->bApplies = false;   // as the cell that only starts
				return;
			}
			if (Cell.Back == Back_E::Later && !GoBack())
			{
				Out->bApplies = false;
				return;
			}
			bAbandons ? Abandon(bVerb) : Retry(bVerb);
		}
		EndProcess();
		(void)StartAgain();
		Judge();
	}

	[[nodiscard]] FString DescribeStep (size_t Index) const
	{
		if (Index >= Case->Steps.size())
		{
			return "nothing";
		}
		const SAssetOpStep& step = Case->Steps[Index];
		return FString::Format(
			"{} '{}'{}{}", GetStepWord(step.Kind), GetTarget(step),
			step.Kind == EAssetOpStep::Move ? " from its old place" : "",
			step.Prior == EAssetOpPrior::Holds ? " (over what is there)" : "");
	}

	// ---- git ----

	[[nodiscard]] std::span<const Stash_T> GetNewStashes () const
	{
		const std::vector<Stash_T>& all = Tree.Git.Stashes;
		return { all.data(), all.size() - (all.empty() || all.back().Time > ModelGit_T::GetNow() - 1800 ? 0u : 1u) };
	}

	// Whether a pop would bring a file of that name, of which nothing else is in the stash.
	[[nodiscard]] bool IsInStash (const FString& Name) const
	{
		return std::ranges::any_of(GetNewStashes(), [&] (const Stash_T& Stash)
		{
			const FString* const work = FindText(Stash.Work, Name);
			const FString* const head = FindText(Stash.Head, Name);
			return Stash.Untracked.contains(Name) || (work != nullptr && (head == nullptr || *head != *work));
		});
	}

	[[nodiscard]] static bool HoldsText (const Files_T& Files, const FString& Text)
	{
		return std::ranges::any_of(Files, [&] (const auto& File) { return File.second == Text; });
	}

	[[nodiscard]] bool IsTextInStash (const FString& Text) const
	{
		return std::ranges::any_of(GetNewStashes(), [&] (const Stash_T& Stash)
		{
			return HoldsText(Stash.Work, Text) || HoldsText(Stash.Untracked, Text) || HoldsText(Stash.Index, Text);
		});
	}

	// Whether a file that the engine was writing a copy into has Text: git leaves it, so nobody but the engine can lose it.
	[[nodiscard]] static bool HoldsIgnored (const WorkTree_T& Files, const FString& Text)
	{
		return std::ranges::any_of(
			Files.Files, [&] (const auto& File) { return IsIgnored(File.first) && File.second.Text == Text; });
	}

	// False: that changed nothing.
	bool DoGit ()
	{
		if (Cell.Git == Git_E::None)
		{
			return true;
		}
		const uint32 branch = Tree.Git.GetBranchIndex();
		const WorkTree_T before = ReadWorkTree(Tree.Git.GetRoot());
		const auto run = [this] (GitCommand_E Command) { return Tree.Provider.Run(Command); };
		bool bWell = true;
		switch (Cell.Git)
		{
			case Git_E::Clean: bWell = run(GitCommand_E::Clean); break;
			case Git_E::Reset: bWell = run(GitCommand_E::Reset); break;
			case Git_E::ResetClean: bWell = run(GitCommand_E::Reset) && run(GitCommand_E::Clean); break;
			case Git_E::Checkout: bWell = run(GitCommand_E::Checkout); break;
			case Git_E::Stash: bWell = run(GitCommand_E::Stash); break;
			case Git_E::StashAll: bWell = run(GitCommand_E::StashAll); break;
			case Git_E::AddStash: bWell = run(GitCommand_E::Add) && run(GitCommand_E::Stash); break;
			case Git_E::StashStaged: bWell = run(GitCommand_E::StashStaged); break;
			case Git_E::Switch: bWell = run(GitCommand_E::Switch); break;
			default: break;
		}
		bWent = bWell && (!PutsAway(Cell.Git) || !GetNewStashes().empty());
		const WorkTree_T after = ReadWorkTree(Tree.Git.GetRoot());
		std::optional<Files_T> kept;
		const auto isKept = [&] (const FString& Text)
		{
			kept = kept.has_value() ? std::move(kept) : GetTexts(ReadWorkTree(Tree.UndoRoot));
			return HoldsText(*kept, Text);
		};
		for (const auto& [name, file] : before.Files)
		{
			const auto now = after.Files.find(name);
			// What a person has saved behind the operation's back it cannot have a second name of.
			const bool bOwn = file.Text == kPersonText;
			if ((now != after.Files.end() && now->second.Text == file.Text) || (Touched.contains(name) && !bOwn)
				|| IsTextInStash(file.Text) || HoldsIgnored(after, file.Text))
			{
				continue;
			}
			for (Owed_T& owed : Owed)
			{
				if (std::ranges::contains(owed.Any, file.Text))
				{
					(isKept(file.Text) ? owed.bKept : owed.bLetGo) = true;
				}
			}
		}
		for (Identity_T& identity : Identities)
		{
			for (const FString& place : identity.Places)
			{
				const auto meta = before.Files.find(place + ".meta");
				if (IsWhole(before, identity) && before.Files.contains(place) && !IsWhole(after, identity)
					&& !Touched.contains(place) && !Touched.contains(place + ".meta") && meta != before.Files.end()
					&& !isKept(meta->second.Text))
				{
					identity.bLetGo = true;
				}
			}
			identity.bNotOurs = !IsWhole(after, identity)
				&& std::ranges::none_of(identity.Places, [this] (const FString& Place)
			{
				return Touched.contains(Place) || Touched.contains(Place + ".meta");
			});
		}
		for (const auto& [name, file] : after.Files)
		{
			const FString source = IsMeta(name) ? GetSource(name) : FString();
			if (!source.IsEmpty() && !after.Files.contains(source) && !Touched.contains(source)
				&& (before.Files.contains(source) || !Touched.contains(name)))
			{
				LoneByGit.insert(FString(GetGuidText(file.Text)));
			}
		}
		Tell([&]
		{
			return FString::Format("git: {}{}", GetWord(kGitNames, Cell.Git), bWell ? "" : ", which does not end well");
		});
		return !GetNewStashes().empty() || branch != Tree.Git.GetBranchIndex() || GetTexts(before) != GetTexts(after)
			|| before.Folders != after.Folders;
	}

	// What git took comes back. False: there is nothing to ask for.
	bool GoBack ()
	{
		if (!bWent)
		{
			return false;
		}
		if (Cell.Git == Git_E::Switch)
		{
			const bool bWell = Tree.Provider.Run(GitCommand_E::SwitchBack);
			Tell([&] { return FString::Format("git: switch back{}", bWell ? "" : ", which is refused"); });
			return true;
		}
		(void)Pop();
		return true;
	}

	// The person takes everything out of the stash.
	bool Pop ()
	{
		const bool bWell = Tree.Provider.Run(GitCommand_E::Pop);
		Tell([&] { return FString::Format("git: stash pop{}", bWell ? "" : ", which does not end well"); });
		if (!bWell && bTold && !bPopFailed && !IsStashOfOwn())
		{
			bPopFailed = true;
			Fail(Rule_E::Pop, "the person was told to take the files out of the stash, and the pop does not end well");
		}
		return bWell;
	}

	// Whether a file that a person has saved is in the way of what git has put away, or is another one than that: then it is his
	// to say which of them he wants.
	[[nodiscard]] bool IsStashOfOwn () const
	{
		return PutsAway(Cell.Git)
			&& (Cell.Person == Person_E::DoneBefore || static_cast<uint32>(Cell.Person) % 2u == 0u)
			&& Cell.Person != Person_E::Nobody;
	}

	// ---- a person ----

	// False: there is no such file, or nothing that a program could save it into.
	bool Save (bool bAfter)
	{
		if (Cell.Person == Person_E::Nobody || (static_cast<uint32>(Cell.Person) % 2u == 0u) != bAfter)
		{
			return true;
		}
		const std::vector<SAssetOpStep>& steps = Case->Steps;
		FString place;
		const auto isAsset = [] (const SAssetOpStep& Step) { return IsFileStep(Step) && !IsMeta(GetTarget(Step)); };
		const uint32 at = std::min<uint32>(Cell.At, static_cast<uint32>(steps.size()));
		if (Cell.Person == Person_E::NextBefore || Cell.Person == Person_E::NextAfter)
		{
			const auto next = std::find_if(steps.begin() + at, steps.end(), isAsset);
			if (next != steps.end() && !(next->Kind == EAssetOpStep::CopyFile && next->Prior == EAssetOpPrior::Absent))
			{
				place = GetGitName(next->Kind == EAssetOpStep::CopyFile ? next->ToPath : next->Path);
			}
		}
		else
		{
			const bool bOld = Cell.Person == Person_E::OldBefore || Cell.Person == Person_E::OldAfter;
			for (uint32 index = 0u; index < at; ++index)
			{
				const SAssetOpStep& step = steps[index];
				if (isAsset(step)
					&& (bOld
						? !(step.Kind == EAssetOpStep::WriteFile || step.Kind == EAssetOpStep::CopyFile)
						: MakesFile(step)))
				{
					place = bOld ? GetGitName(step.Path) : GetTarget(step);
				}
			}
		}
		const std::filesystem::path path = Tree.Git.GetPath(place);
		if (place.IsEmpty() || !platform::Stat(path.parent_path()).has_value())
		{
			Out->bApplies = false;
			return false;
		}
		const FString replaced = ReadText(path);
		for (Owed_T& owed : Owed)
		{
			owed.bLetGo = owed.bLetGo || (!replaced.IsEmpty() && std::ranges::contains(owed.Any, replaced));
		}
		platform::RemoveFile(path);
		EXPECT_TRUE(platform::WriteFileText(path, kPersonText));
		Owed.push_back({ "what the person saved", place, { FString(kPersonText) } });
		Tell([&] { return FString::Format("a person saves '{}' anew", place); });
		return true;
	}

	// ---- the engine ----

	[[nodiscard]] bool IsUnfinished () const { return Tree.GetWriter().GetUnfinished().has_value(); }

	void EmptyFolders () { EmptyUndoFolders(Tree.Tree.Tree.ProjectDir(), Tree.GetWriter().GetUnfinished()); }

	// What a verb does with it once the operation is over, as MetaCommandlets.cpp has it.
	void EmptyFolderOfVerb ()
	{
		(void)RemoveUndoFolder(Tree.Tree.Tree.ProjectDir(), Tree.GetUndoFolder(Op));
		Tell([] { return FString("the verb empties the undo folder"); });
	}

	void EndProcess ()
	{
		EmptyFolders();
		Tell([] { return FString("the process ends in order"); });
		Tree.MakeWriter();
	}

	// The operation itself, from a command of the editor.
	void RunOperation ()
	{
		SAssetWriteReport report;
		const SVcsResult result = Tree.GetWriter().Run(Op, report);
		Tell([&]
		{
			return FString::Format(
				"the operation runs: {}", result.Error == EVcsError::None ? FString("done") : result.Message);
		});
		if (result.Error == EVcsError::None)
		{
			CheckFinished(report, ListLeft(report).empty(), "the operation is done");
		}
		else if (report.bLeftUnfinished && report.bAsksPerson)
		{
			StepsDone = std::max<size_t>(StepsDone, Tree.GetWriter().GetStepsDone());
			CheckLists(report);
			CheckWaiting(report.WhyUnfinished, false);
		}
		bGivenUp = result.Error != EVcsError::None && !report.bLeftUnfinished;
	}

	bool StartAgain ()
	{
		bool bDone = true;
		// Whoever takes the root's lock first, and then the repairs with a writer of their own.
		for (uint32 turn = 0u; turn < 2u; ++turn)
		{
			SAssetWriteReport report;
			FString error;
			if (!IsUnfinished())
			{
				break;
			}
			SOpJournalContents contents;
			(void)ReadOpJournal(Tree.GetWriter().GetJournalPath(), contents);
			bDone = Tree.GetWriter().FinishByItself(report, &error, CAssetWriter::kStartWaitMs);
			if (turn == 0u || bDone)
			{
				Tell([&]
				{
					return FString::Format(
						"a start: {}",
						!bDone ? error
							: ListLeft(report).empty() ? FString("finished")
							: FString::Format("finished, {}", DescribeLeft(report)));
				});
			}
			if (bDone)
			{
				CheckFinished(report, ListLeft(report).empty(), "a start says that it has finished it");
				break;
			}
			if (turn == 0u && report.bAsksPerson)
			{
				CheckWaiting(error, !contents.Held.IsEmpty());
			}
			Tree.MakeWriter();
		}
		EmptyFolders();
		return bDone;
	}

	[[nodiscard]] bool RetryOnce (bool bVerb)
	{
		SAssetWriteReport report;
		FString error;
		const bool bDone = Tree.GetWriter().RollForward(report, &error);
		Tell([&]
		{
			return FString::Format(
				"Retry{}: {}", bVerb ? " by the verb" : "",
				!bDone
					? error
					: FString::Format(
						"finished; {}; {}", ListLeft(report).empty() ? FString("nothing left") : DescribeLeft(report),
						DescribeRest(report.Rest)));
		});
		if (bDone)
		{
			CheckFinished(
				report, ListLeft(report).empty() && (bVerb || report.Rest == AssetOpRest_D()),
				bVerb ? "`fix --retry` says that it has finished it" : "Retry says that it has finished it");
			CheckRest(report);
			CheckPromise();
			if (bVerb)
			{
				EmptyFolderOfVerb();
			}
			return true;
		}
		if (report.bAsksPerson)
		{
			StepsDone = std::max<size_t>(StepsDone, Tree.GetWriter().GetStepsDone());
			CheckLists(report);
			CheckWaiting(error, false);
		}
		return false;
	}

	void Retry (bool bVerb)
	{
		for (uint32 turn = 0u; turn < 3u; ++turn)
		{
			Tree.MakeWriter();
			if (RetryOnce(bVerb))
			{
				return;
			}
			if (GetNewStashes().empty() || !bTold)
			{
				break;
			}
			if (!Pop())
			{
				return;
			}
		}
		Fail(Rule_E::Stuck, "Retry does not get through");
	}

	void Abandon (bool bVerb)
	{
		Tree.MakeWriter();
		SOpJournalEntry left;
		SAssetWriteReport report;
		FString error;
		const bool bDone = Tree.GetWriter().Abandon(left, report, &error);
		Tell([&]
		{
			return FString::Format(
				"Abandon{}: {}", bVerb ? " by the verb" : "",
				!bDone
					? error
					: FString::Format("ended; {} put back; {}", report.PutBack.size(), DescribeRest(report.Rest)));
		});
		if (!bDone)
		{
			Fail(Rule_E::Stuck, FString::Format("Abandon is refused: {}", error));
			return;
		}
		CheckLists(report);
		CheckRest(report);
		CheckPromise();
		if (bVerb)
		{
			EmptyFolderOfVerb();
		}
	}

	// ---- what is said ----

	[[nodiscard]] bool IsThere (const FString& Name) const
	{
		const std::optional<platform::SFileStat> stat = platform::Stat(Tree.Git.GetPath(Name));
		return stat.has_value() && !stat->bDirectory;
	}

	[[nodiscard]] bool HoldsWritten (const SAssetOpStep& Step) const
	{
		const FString text = ReadText(Tree.Git.GetPath(GetTarget(Step)));
		return text == kPersonText || hash::HashContent(text.View().AsBytes()) == Step.Hash
			|| (Step.Kind == EAssetOpStep::WriteFile && text == GetText(Step));
	}

	// A meta that is made for a file which is not there goes with it.
	[[nodiscard]] bool IsMetaOfMissing (const SAssetOpStep& Step) const
	{
		const FString target = GetTarget(Step);
		return Step.Kind != EAssetOpStep::Move && IsMeta(target) && !IsThere(GetSource(target));
	}

	void CheckFinished (const SAssetWriteReport& Report, bool bNoWord, FStringView Who)
	{
		Promised.clear();
		if (!bNoWord || Report.bStale)
		{
			return;   // new metas that a command took are planned again, and nobody is told of them
		}
		for (const SAssetOpStep& step : Case->Steps)
		{
			const FString target = GetTarget(step);
			FString why;
			switch (step.Kind)
			{
				case EAssetOpStep::Move:
					// A new file that a person has made under the old name is no word of the operation's.
					why = !IsThere(target) ? "is not at its new place"
						: IsThere(GetGitName(step.Path))
							&& ReadText(Tree.Git.GetPath(GetGitName(step.Path))) != kPersonText
							? "is still at its old place"
						: "";
					break;
				case EAssetOpStep::Trash:
					why = IsThere(target) ? "is still there" : IsInStash(target) ? "comes back with a pop" : "";
					break;
				case EAssetOpStep::WriteFile:
				case EAssetOpStep::CopyFile:
					why = !IsThere(target) ? (IsMetaOfMissing(step) ? "" : "is not there")
						: !HoldsWritten(step) ? "does not hold what was written"
						: "";
					break;
				case EAssetOpStep::MakeFolder:
				case EAssetOpStep::RemoveEmptyFolder: break;
			}
			if (!why.IsEmpty())
			{
				Fail(Rule_E::Finished, FString::Format("{}, but '{}' {}", Who, target, why));
				return;
			}
		}
	}

	// The numbers of a Retry or of an Abandon against what is on the disk and in the stash.
	void CheckRest (const SAssetWriteReport& Report)
	{
		AssetOpRest_D rest;
		size_t saved = 0u;
		size_t others = 0u;   // files in the stash that have the name of one that the operation has not come to
		std::set<FString> moved;
		for (const SAssetOpStep& step : Case->Steps)
		{
			const FString target = GetTarget(step);
			const bool bThere = IsThere(target);
			if (step.Kind == EAssetOpStep::Trash)
			{
				rest.NotDeleted += bThere ? 1u : 0u;
			}
			else if (step.Kind == EAssetOpStep::Move)
			{
				const FString from = GetGitName(step.Path);
				const bool bOld = IsThere(from);
				moved.insert(target);
				const bool bStash = IsInStash(target) || IsInStash(from);
				rest.InStash += !bThere && !bOld && bStash ? 1u : 0u;
				rest.Missing += !bThere && !bOld && !bStash ? 1u : 0u;
				rest.AtBoth += bThere && bOld ? 1u : 0u;
				rest.NotMoved += !bThere && bOld ? 1u : 0u;
			}
			else if (MakesFile(step) && !bThere)
			{
				if (!moved.contains(target) && !IsMetaOfMissing(step))
				{
					++(IsInStash(target) ? rest.InStash : rest.Missing);
					others += IsInStash(target) && !IsDone(step) ? 1u : 0u;
				}
			}
			else if (MakesFile(step))
			{
				rest.NotWritten += !HoldsWritten(step) ? 1u : 0u;
				saved += ReadText(Tree.Git.GetPath(target)) == kPersonText ? 1u : 0u;
			}
		}
		AssetOpRest_D said = Report.Rest;
		// What a person has saved over a written file may be called either way.
		if (said.NotWritten > rest.NotWritten && said.NotWritten <= rest.NotWritten + saved)
		{
			said.NotWritten = rest.NotWritten;
		}
		if (said.InStash < rest.InStash && said.InStash + others >= rest.InStash
			&& said.InStash + said.Missing == rest.InStash + rest.Missing)
		{
			said.InStash = rest.InStash;
			said.Missing = rest.Missing;
		}
		if (said != rest && !IsStashOfOwn())
		{
			Fail(
				Rule_E::Numbers,
				FString::Format("it says '{}', and it is '{}'", DescribeRest(said), DescribeRest(rest)));
		}
	}

	// Where the file of a mount path can be: the names of both ends of the step that it is of.
	[[nodiscard]] std::vector<FString> GetPlaces (const FString& MountPath) const
	{
		for (const SAssetOpStep& step : Case->Steps)
		{
			if (step.Kind == EAssetOpStep::Move && (step.Path == MountPath || step.ToPath == MountPath))
			{
				return { GetGitName(step.Path), GetGitName(step.ToPath) };
			}
		}
		return { GetGitName(MountPath) };
	}

	void CheckLists (const SAssetWriteReport& Report)
	{
		const auto isThere = [this] (const FString& Place) { return IsThere(Place); };
		const auto isInStash = [this] (const FString& Place) { return IsInStash(Place); };
		// Git may have put another version there.
		const auto isLast = [this] (const FString& Place)
		{
			const FString* const text = FindText(Case->Start->Work, Place);
			return text != nullptr && ReadText(Tree.Git.GetPath(Place)) == *text;
		};
		for (const FString& file : Report.PutBack)
		{
			if (std::ranges::none_of(GetPlaces(file), isThere))
			{
				Fail(Rule_E::Numbers, FString::Format("'{}' was put back, it says, and is nowhere", file));
			}
		}
		for (const FString& file : Report.PutAway)
		{
			if (std::ranges::none_of(GetPlaces(file), isInStash))
			{
				Fail(Rule_E::Numbers, FString::Format("'{}' is in the stash, it says, and is not", file));
			}
		}
		for (const FString& file : Report.Gone)
		{
			const std::vector<FString> places = GetPlaces(file);
			if (std::ranges::any_of(places, isLast) || std::ranges::any_of(places, isInStash))
			{
				Fail(Rule_E::Numbers, FString::Format("'{}' is gone, it says, and is not", file));
			}
		}
	}

	// Whether a run has come past Step, which is one of the case's.
	[[nodiscard]] bool IsDone (const SAssetOpStep& Step) const
	{
		return static_cast<size_t>(&Step - Case->Steps.data()) < StepsDone;
	}

	// What the operation waits for a person with. bOld: the journal had that text before, and keeps it until the person decides.
	void CheckWaiting (const FString& Why, bool bOld)
	{
		const FStringView why = Why;
		bTold = bTold || why.Contains("in Git's stash");
		if (bOld)
		{
			return;
		}
		if (const std::optional<uint32> at = FindIn(why, "in Git's stash"); at.has_value() && !IsStashOfOwn())
		{
			// Surely: files that it had moved or made, and that are nowhere else. At most: also those that it has not come
			// to, or that git has put another version of at one of their places.
			std::set<FString> surely;
			std::set<FString> atMost;
			for (const SAssetOpStep& step : Case->Steps)
			{
				const bool bMove = step.Kind == EAssetOpStep::Move;
				const FString target = GetTarget(step);
				const FString from = GetGitName(step.Path);
				if (!IsFileStep(step) || !(IsInStash(target) || (bMove && IsInStash(from))))
				{
					continue;
				}
				const bool bThere = IsThere(target);
				const bool bNowhere = !bThere && !(bMove && IsThere(from));
				if (bNowhere && MakesFile(step) && (bMove || IsDone(step)))
				{
					surely.insert(target);
				}
				// Whatever is at the place of a file that was to go, the stash may have the one from before.
				if (step.Kind == EAssetOpStep::Trash || bMove || !HoldsWritten(step))
				{
					atMost.insert(target);
				}
			}
			FStringView before = why.Left(*at);
			// "3 of 8 files are in Git's stash" and "..., 3 are in Git's stash".
			if (const std::optional<uint32> of = FindIn(before, " of "); of.has_value() && !before.Contains(','))
			{
				before = before.Left(*of);
			}
			if (const std::optional<size_t> said = ReadNumberBefore(before, before.Len());
				said.has_value() && (*said > atMost.size() || *said < surely.size()))
			{
				Fail(
					Rule_E::Numbers,
					FString::Format(
						"{} to {} files are in the stash, and it says '{}'", surely.size(), atMost.size(), Why));
			}
		}
		if (const std::optional<uint32> of = FindIn(why, " of "); of.has_value() && !why.Contains("git stash pop"))
		{
			const bool bMoves = why.RightChop(*of).SplitFirst(',').Left.Contains(" in ") || why.Contains(" moved");
			const bool bDeletes = why.RightChop(*of).SplitFirst(',').Left.EndsWith("deleted");
			size_t done = 0u;
			for (const SAssetOpStep& step : Case->Steps)
			{
				if (bMoves ? step.Kind == EAssetOpStep::Move
					: bDeletes ? step.Kind == EAssetOpStep::Trash
					: IsFileStep(step))
				{
					const bool bThere = IsThere(GetTarget(step));
					done += (step.Kind == EAssetOpStep::Trash ? !bThere
						: step.Kind == EAssetOpStep::Move ? bThere
						: bThere && HoldsWritten(step))
						? 1u
						: 0u;
				}
			}
			if (const std::optional<size_t> said = ReadNumberBefore(why, *of); said.has_value() && *said > done)
			{
				Fail(
					Rule_E::Numbers,
					FString::Format("only {} files are as it wants them, and it says '{}'", done, Why));
			}
		}
		const auto any = [this] (auto&& Is) { return std::ranges::any_of(Case->Steps, Is); };
		const auto isLater = [] (const SAssetOpStep& Step)
		{
			return Step.Kind != EAssetOpStep::Trash && IsFileStep(Step);
		};
		const struct
		{
			FStringView Text;
			bool bTrue;
		} sentences[] = {
			{
				"while they were being deleted",
				any([this] (const SAssetOpStep& Step) { return Step.Kind == EAssetOpStep::Trash && IsDone(Step); })
			},
			{
				"files that it had moved are gone",
				any([this] (const SAssetOpStep& Step)
				{
					return Step.Kind == EAssetOpStep::Move && !IsThere(GetTarget(Step));
				})
			},
			{
				"the files that it had moved are back",
				any([this] (const SAssetOpStep& Step)
				{
					return Step.Kind == EAssetOpStep::Move && IsDone(Step) && IsThere(GetGitName(Step.Path));
				})
			},
			{
				"files that it had written are gone",
				any([&] (const SAssetOpStep& Step)
				{
					return isLater(Step) && IsDone(Step) && !IsThere(GetTarget(Step));
				})
			},
			{
				"the files that it had written are as they were",
				any([&] (const SAssetOpStep& Step)
				{
					return isLater(Step) && IsDone(Step) && IsThere(GetTarget(Step)) && !HoldsWritten(Step);
				})
			},
			{
				"the files that it had deleted are back",
				any([this] (const SAssetOpStep& Step)
				{
					return Step.Kind == EAssetOpStep::Trash && IsDone(Step) && IsThere(GetTarget(Step));
				})
			},
		};
		for (const auto& [text, bTrue] : sentences)
		{
			if (why.Contains(text) && !bTrue)
			{
				Fail(Rule_E::Words, FString::Format("it says '{}', and that is not so", Why));
			}
		}
		if (why.Contains("both bring back"))
		{
			Promised.clear();
			for (const SAssetOpStep& step : Case->Steps)
			{
				const FString target = GetTarget(step);
				if (MakesFile(step) && IsDone(step) && !IsThere(target) && !IsInStash(target)
					&& !(
						step.Kind == EAssetOpStep::Move
						&& (IsThere(GetGitName(step.Path)) || IsInStash(GetGitName(step.Path)))))
				{
					Promised.insert(target);
				}
			}
		}
	}

	void CheckPromise ()
	{
		for (const FString& target : Promised)
		{
			bool bBack = IsThere(target) || IsInStash(target);
			for (const SAssetOpStep& step : Case->Steps)
			{
				bBack = bBack
					|| (step.Kind == EAssetOpStep::Move && GetTarget(step) == target && IsThere(GetGitName(step.Path)));
			}
			if (!bBack)
			{
				Fail(Rule_E::Promise, FString::Format("'{}' was to come back, and did not", target));
				break;
			}
		}
		Promised.clear();
	}

	// ---- what is there in the end ----

	[[nodiscard]] static bool IsWhole (const WorkTree_T& Now, const Identity_T& Identity)
	{
		return std::ranges::any_of(Identity.Places, [&] (const FString& Place)
		{
			const auto meta = Now.Files.find(Place + ".meta");
			return meta != Now.Files.end() && Now.Files.contains(Place)
				&& GetGuidText(meta->second.Text) == Identity.Guid.ToString();
		});
	}

	// Which contents are nowhere, and which assets are not whole: at every event when somebody wants to know since when.
	void Look (const FString& Event)
	{
		WorkTree_T now = ReadWorkTree(Tree.Git.GetRoot());
		if (!IsUnfinished())
		{
			// Nobody finds a file of the engine's own once its operation is over.
			std::erase_if(now.Files, [] (const auto& File) { return IsIgnored(File.first); });
		}
		std::set<FString> texts;
		const auto add = [&texts] (const Files_T& Files)
		{
			for (const auto& [name, text] : Files)
			{
				texts.insert(text);
			}
		};
		add(GetTexts(now));
		add(GetTexts(ReadWorkTree(Tree.Provider.Bin)));
		add(GetTexts(ReadWorkTree(Tree.UndoRoot)));
		add(Tree.Git.GetBranch(0u));
		add(Tree.Git.GetBranch(1u));
		if (Cell.Operation == Operation_E::UndoDeletion)
		{
			add(Case->Start->Kept);   // the deletion had sent them to the Recycle Bin
		}
		for (const Stash_T& stash : GetNewStashes())
		{
			add(stash.Work);
			add(stash.Index);
			add(stash.Untracked);
		}
		for (Owed_T& owed : Owed)
		{
			const bool bMissing =
				std::ranges::none_of(owed.Any, [&] (const FString& Text) { return texts.contains(Text); });
			owed.MissingSince = bMissing && !owed.bMissing ? Event : owed.MissingSince;
			owed.bMissing = bMissing;
		}
		for (Identity_T& identity : Identities)
		{
			const bool bApart = !IsWhole(now, identity);
			identity.ApartSince = bApart && !identity.bApart ? Event : identity.ApartSince;
			identity.bApart = bApart;
		}
	}

	// Whether the copy that the operation makes at Name is there: then what was there before went as it was wanted.
	[[nodiscard]] bool HasNewFile (const FString& Name) const
	{
		return std::ranges::any_of(Case->Steps, [&] (const SAssetOpStep& Step)
		{
			return Step.Kind == EAssetOpStep::CopyFile && GetTarget(Step) == Name && HoldsWritten(Step);
		});
	}

	// When the pairs are looked at: with what the stash has still to come, or with nothing to come any more.
	enum class Moment_E : uint8
	{
		BeforePop,
		AfterPop,
		AfterRefusal
	};

	// Before: as it was before the pop.
	void JudgePairs (Moment_E Moment, const WorkTree_T& Before)
	{
		const bool bAbandoned = bGivenUp || Cell.Follow == Follow_E::Abandon || Cell.Follow == Follow_E::VerbAbandon;
		const WorkTree_T now = ReadWorkTree(Tree.Git.GetRoot());
		const auto isToCome = [this, Moment] (const FString& Place)
		{
			return Moment == Moment_E::BeforePop && (IsInStash(Place) || IsInStash(Place + ".meta"));
		};
		const auto fail = [this, Moment] (Rule_E Rule, bool bByPop, FString What, const FString& File)
		{
			const bool bKnown = std::ranges::any_of(
				Out->Failures, [&] (const Failure_T& Failure) { return Failure.Rule == Rule && Failure.File == File; });
			if (!bKnown)
			{
				What += Moment == Moment_E::AfterRefusal ? FStringView(", and the pop is refused")
					: bByPop ? FStringView(", since the pop")
					: FStringView();
				Fail(bByPop || Moment == Moment_E::AfterRefusal ? Rule_E::Parted : Rule, std::move(What), File);
			}
		};
		// A branch has it like that, without a meta: git has brought back what was there.
		const auto isAsCommitted = [this] (const FString& Place, const FString& Text)
		{
			const auto hasIt = [&] (const Files_T& Branch)
			{
				const auto file = Branch.find(Place);
				return file != Branch.end() && file->second == Text && !Branch.contains(Place + ".meta");
			};
			return hasIt(Tree.Git.GetBranch(0u)) || hasIt(Tree.Git.GetBranch(1u));
		};
		for (const Identity_T& identity : Identities)
		{
			if (identity.bLetGo || (identity.bNotOurs && bAbandoned))
			{
				continue;
			}
			const bool bWhole = IsWhole(now, identity);
			for (const FString& place : identity.Places)
			{
				const auto file = now.Files.find(place);
				if (file == now.Files.end())
				{
					continue;
				}
				if (bWhole)
				{
					// What a person has saved under a name that the operation has left is a new file of his.
					if (!now.Files.contains(place + ".meta") && file->second.Text != kPersonText && !isToCome(place)
						&& !isAsCommitted(place, file->second.Text))
					{
						Fail(Rule_E::Bare, FString::Format("'{}' has no meta, and is whole elsewhere", place), place);
					}
					continue;
				}
				if ((identity.bDeleted && file->second.Text == kPersonText)
					|| std::ranges::any_of(identity.Places, isToCome))
				{
					continue;
				}
				const auto meta = std::ranges::find_if(now.Files, [&] (const auto& File)
				{
					return IsMeta(File.first) && GetGuidText(File.second.Text) == identity.Guid.ToString();
				});
				fail(
					Rule_E::Apart, Moment == Moment_E::AfterPop && IsWhole(Before, identity),
					FString::Format(
						"'{}' {}{}", place,
						meta != now.Files.end()
							? FString::Format("has its meta at '{}'", meta->first)
							: FString("has no meta"),
						identity.ApartSince.IsEmpty()
							? FString()
							: FString::Format(", since: {}", identity.ApartSince)),
					place);
				break;
			}
		}
		for (const auto& [name, file] : now.Files)
		{
			if (IsMeta(name) && !now.Files.contains(GetSource(name))
				&& !LoneByGit.contains(FString(GetGuidText(file.Text)))
				&& !(Moment == Moment_E::BeforePop && IsInStash(GetSource(name))))
			{
				const bool bWasWhole = Before.Files.contains(name) && Before.Files.contains(GetSource(name));
				fail(
					Rule_E::LoneMeta, Moment == Moment_E::AfterPop && bWasWhole,
					FString::Format("'{}' has no asset", name), name);
			}
		}
	}

	void Judge ()
	{
		Look("the last start");
		const bool bAbandoned = bGivenUp || Cell.Follow == Follow_E::Abandon || Cell.Follow == Follow_E::VerbAbandon;
		for (const Owed_T& owed : Owed)
		{
			const bool bAsWanted = HasNewFile(owed.ReplacedAt)
				|| (bAbandoned && !owed.ComesTo.IsEmpty() && !Touched.contains(owed.ComesTo));
			if (owed.bMissing && !owed.bLetGo && !bAsWanted)
			{
				Fail(
					owed.bKept ? Rule_E::LostKept : Rule_E::Lost,
					FString::Format("{} is nowhere, since: {}", owed.What, owed.MissingSince), owed.File);
			}
		}
		const bool bOver = !IsUnfinished();
		const WorkTree_T before = ReadWorkTree(Tree.Git.GetRoot());
		if (bOver)
		{
			JudgePairs(Moment_E::BeforePop, before);
		}
		if (GetNewStashes().empty())
		{
			return;
		}
		const bool bWell = !bPopFailed && Pop();
		if (!bWell && IsStashOfOwn())
		{
			return;   // what the person has saved is in the way, and he can put it aside
		}
		if (!bWell && !bPopFailed)
		{
			Fail(Rule_E::PopUntold, "the pop does not end well, and nobody had said that files are in the stash");
		}
		if (bOver)
		{
			JudgePairs(bWell ? Moment_E::AfterPop : Moment_E::AfterRefusal, before);
		}
	}

	template <typename TMake>
	void Tell (TMake&& Make)
	{
		if (bTells)
		{
			FString event = Make();
			Look(event);
			if (bListsFiles)
			{
				const auto list = [&] (FStringView Title, const WorkTree_T& Files)
				{
					event.AppendFormat("\n       {}:", Title);
					for (const auto& [name, file] : Files.Files)
					{
						event.AppendFormat("\n         {} = {}", name, file.Text.Replace("\n", " "));
					}
				};
				list("the project", ReadWorkTree(Tree.Git.GetRoot()));
				list("the undo folders", ReadWorkTree(Tree.UndoRoot));
				list("the bin", ReadWorkTree(Tree.Provider.Bin));
			}
			Out->Events.push_back(event);
		}
	}

	// Once for each rule and file: the first one tells it.
	void Fail (Rule_E Rule, FString What, FString File = FString(kNoFile))
	{
		if (std::ranges::none_of(
			Out->Failures, [&] (const Failure_T& Failure) { return Failure.Rule == Rule && Failure.File == File; }))
		{
			Out->Failures.push_back({ Rule, std::move(File), std::move(What) });
		}
	}

	LossTree_T Tree;
	const Case_T* Case = nullptr;
	Cell_D Cell;
	SAssetOp Op;
	std::vector<Owed_T> Owed;
	std::vector<Identity_T> Identities;
	std::set<FString> Touched;     // git's names of the files that the operation has moved, made or deleted, at both ends
	std::set<FString> LoneByGit;   // the GUIDs of metas whose asset git took from where the operation had not been
	std::set<FString> Promised;    // files that "Retry" and "Abandon" were to bring back
	Result_T* Out = nullptr;
	size_t StepsDone = 0u;   // the most that a run has done
	uint32 Looks = 0u;
	bool bFired = false;
	bool bAtWork = false;   // git was seen, and has not changed a file yet
	bool bWent = false;     // git took something, or went to the other branch
	bool bTold = false;     // to take files out of the stash
	bool bPopFailed = false;
	bool bGivenUp = false;   // the operation has ended before it changed anything
	bool bTells = false;
	const bool bListsFiles = platform::GetEnvironmentValue("FRT_LOSS_FILES").has_value();   // with every event
};


// ---- which cells there are ----

// Cases: by the operation.
[[nodiscard]] std::vector<Cell_D> Enumerate (const std::vector<Case_T>& Cases)
{
	std::vector<Cell_D> cells;
	const auto addFollows = [&cells] (Cell_D Cell, bool bVerbs)
	{
		for (uint32 git = 0u; git < static_cast<uint32>(Git_E::Count); ++git)
		{
			Cell.Git = static_cast<Git_E>(git);
			const bool bUnseen = Cell.When == When_E::End || Cell.When == When_E::Patience
				|| Cell.When == When_E::LockLeft || Cell.When == When_E::Seen;
			if ((Cell.Git == Git_E::Clean && bUnseen)
				|| (Cell.Git == Git_E::None && (!IsKill(Cell.When) || Cell.When == When_E::RetryKilled)
					&& Cell.When != When_E::End && Cell.When != When_E::Patience))
			{
				continue;   // `clean` leaves nothing to see, and with no git at all there is no moment for it
			}
			for (uint32 back = 0u; back < static_cast<uint32>(Back_E::Count); ++back)
			{
				Cell.Back = static_cast<Back_E>(back);
				if (Cell.Back != Back_E::Never && !GoesBack(Cell.Git))
				{
					continue;
				}
				for (uint32 follow = 0u; follow < static_cast<uint32>(Follow_E::Count); ++follow)
				{
					Cell.Follow = static_cast<Follow_E>(follow);
					const bool bVerb = Cell.Follow == Follow_E::VerbRetry || Cell.Follow == Follow_E::VerbAbandon;
					if ((bVerb && !bVerbs) || (Cell.Back == Back_E::Later && (bVerb || Cell.Follow == Follow_E::Start)))
					{
						continue;
					}
					cells.push_back(Cell);
				}
			}
		}
	};
	for (size_t operation = 0u; operation < Cases.size(); ++operation)
	{
		const Case_T& one = Cases[operation];
		Cell_D cell;
		cell.Operation = static_cast<Operation_E>(operation);
		const uint32 count = static_cast<uint32>(one.Steps.size());
		for (uint32 step = 0u; step <= count; ++step)
		{
			cell.At = static_cast<uint8>(step);
			cell.When = When_E::Kill;
			addFollows(cell, true);
			if (step < count && one.Steps[step].Kind == EAssetOpStep::CopyFile)
			{
				for (const When_E when : { When_E::KillInCopy, When_E::KillCopied })
				{
					cell.When = when;
					addFollows(cell, true);
				}
			}
			if (step > 0u && IsFileStep(one.Steps[step - 1u]))
			{
				cell.When = When_E::KillUnnoted;
				addFollows(cell, true);
			}
			cell.When = When_E::Kill;
			for (uint32 person = 1u; person < static_cast<uint32>(Person_E::Count); ++person)
			{
				const size_t begin = cells.size();
				cell.Person = static_cast<Person_E>(person);
				addFollows(cell, true);
				std::erase_if(cells, [&, at = size_t(0)] (const Cell_D& Cell) mutable
				{
					return at++ >= begin && Cell.Back != Back_E::Never;
				});
			}
			cell.Person = Person_E::Nobody;
			cell.When = When_E::RetryKilled;
			for (const uint32 then : Player_T::GetSomeSteps(count))
			{
				cell.Then = static_cast<uint8>(then);
				addFollows(cell, true);
			}
			cell.Then = kNoThen;
		}
		for (const When_E when :
			{ When_E::End, When_E::Patience, When_E::LockLeft, When_E::Beside, When_E::Seen, When_E::Late })
		{
			cell.When = when;
			for (uint32 look = 1u; look <= one.Looks; ++look)
			{
				cell.At = static_cast<uint8>(look);
				addFollows(cell, false);
			}
		}
		for (const auto& [when, looks] :
			{ std::pair(When_E::InStart, &one.LooksOfStart), std::pair(When_E::InRetry, &one.LooksOfRetry) })
		{
			cell.When = when;
			for (const auto& [at, count_] : *looks)
			{
				for (uint32 look = 1u; look <= count_; ++look)
				{
					cell.At = static_cast<uint8>(at);
					cell.Then = static_cast<uint8>(look);
					addFollows(cell, false);
				}
			}
			cell.Then = kNoThen;
		}
	}
	return cells;
}


// ---- what is known to fail ----

// The words of a cell as numbers: the operation, how it is cut and at which two numbers, git, when that is asked back, what
// follows, and who saved a file. Behind those of a failure, which of GetFileNames it is about: what else is lost in a cell that
// fails already is another failure.
constexpr size_t kWords = 9u;
constexpr size_t kFileWord = 8u;
constexpr uint8 kNoNumber = 63u;   // in place of the second number, where there is one alone

using Words_T = std::array<uint8, kWords>;
// Cells that are all combinations of some values of each word, as bits.
using CellSet_T = std::array<uint64, kWords>;

[[nodiscard]] Words_T GetWords (const Cell_D& Cell, uint8 File = 0u)
{
	return {
		static_cast<uint8>(Cell.Operation),
		static_cast<uint8>(Cell.When),
		Cell.At,
		Cell.Then != kNoThen ? Cell.Then : kNoNumber,
		static_cast<uint8>(Cell.Git),
		static_cast<uint8>(Cell.Back),
		static_cast<uint8>(Cell.Follow),
		static_cast<uint8>(Cell.Person),
		File
	};
}

// The words that Word can be; none: it is a number.
[[nodiscard]] const std::vector<FStringView>& GetNames (size_t Word)
{
	static const std::array<std::vector<FStringView>, kWords> kNames = []
	{
		std::array<std::vector<FStringView>, kWords> all;
		all[0].assign(std::begin(kOperationNames), std::end(kOperationNames));
		all[1].assign(std::begin(kWhenNames), std::end(kWhenNames));
		all[4].assign(std::begin(kGitNames), std::end(kGitNames));
		all[5].assign(std::begin(kBackNames), std::end(kBackNames));
		all[6].assign(std::begin(kFollowNames), std::end(kFollowNames));
		all[7].assign(std::begin(kPersonNames), std::end(kPersonNames));
		all[kFileWord].assign(GetFileNames().begin(), GetFileNames().end());
		return all;
	}();
	return kNames[Word];
}

// Of a cell alone, whatever the failure is about: with Count 8.
[[nodiscard]] bool IsIn (const Words_T& Words, const CellSet_T& Set, size_t Count = kWords)
{
	for (size_t word = 0u; word < Count; ++word)
	{
		if ((Set[word] >> Words[word] & 1u) == 0u)
		{
			return false;
		}
	}
	return true;
}

// "RenameFolder,UndoRename kill 0-3,7 - stash,stash-u never * nobody Камені/Без мети.txt"; nullopt: Text has another word.
[[nodiscard]] std::optional<CellSet_T> ReadCells (FStringView Text)
{
	CellSet_T set {};
	for (size_t word = 0u; word < kWords; ++word)
	{
		// The names of files, which are last, have spaces.
		const auto rest = Text.SplitFirst(' ');
		FStringView values = word != kFileWord ? rest.Left : Text;
		Text = word != kFileWord ? rest.Right : FStringView();
		const std::vector<FStringView>& names = GetNames(word);
		if (values.IsEmpty())
		{
			return std::nullopt;
		}
		if (values == "*" && word != kFileWord)
		{
			set[word] = ~uint64(0u);
			continue;
		}
		while (!values.IsEmpty())
		{
			const auto more = values.SplitFirst(',');
			values = more.Right;
			if (names.empty() && more.Left == "-")
			{
				set[word] |= uint64(1u) << kNoNumber;
				continue;
			}
			if (names.empty())
			{
				const auto range = more.Left.SplitFirst('-');
				const std::optional<uint32> first = range.Left.ToUInt32();
				const std::optional<uint32> last = range.Right.IsEmpty() ? first : range.Right.ToUInt32();
				if (!first.has_value() || !last.has_value() || *last >= kNoNumber)
				{
					return std::nullopt;
				}
				for (uint32 value = *first; value <= *last; ++value)
				{
					set[word] |= uint64(1u) << value;
				}
				continue;
			}
			const auto name = std::ranges::find(names, more.Left);
			if (name == names.end())
			{
				return std::nullopt;
			}
			set[word] |= uint64(1u) << (name - names.begin());
		}
	}
	return Text.IsEmpty() ? std::optional(set) : std::nullopt;
}

[[nodiscard]] FString DescribeCells (const CellSet_T& Set)
{
	FString text;
	for (size_t word = 0u; word < kWords; ++word)
	{
		FString values;
		const auto add = [&values] (FStringView Value)
		{
			values.AppendFormat("{}{}", values.IsEmpty() ? "" : ",", Value);
		};
		const std::vector<FStringView>& names = GetNames(word);
		for (uint32 value = 0u; value < 64u && Set[word] != ~uint64(0u); ++value)
		{
			const auto has = [&] (uint32 Value) { return (Set[word] >> Value & 1u) != 0u; };
			if (!has(value))
			{
				continue;
			}
			if (value == kNoNumber || !names.empty())
			{
				add(value == kNoNumber ? FStringView("-") : names[value]);
				continue;
			}
			uint32 last = value;
			while (last + 1u < kNoNumber && has(last + 1u))
			{
				++last;
			}
			add(last == value ? FString::Format("{}", value) : FString::Format("{}-{}", value, last));
			value = last;
		}
		text.AppendFormat("{}{}", word == 0u ? "" : " ", values.IsEmpty() ? FString("*") : values);
	}
	return text;
}


struct KnownRow_T
{
	FStringView Finding;
	Rule_E Rule = Rule_E::Lost;
	CellSet_T Cells {};
};


[[nodiscard]] std::vector<KnownRow_T> ReadKnown ()
{
	EXPECT_LE(GetFileNames().size(), size_t(64u));
	std::vector<KnownRow_T> rows;
	for (const Known_D& known : kKnown)
	{
		const auto rule =
			std::ranges::find(kRuleNames, known.Rule, [] (const FStringLiteral& Name) { return FStringView(Name); });
		const std::optional<CellSet_T> cells = ReadCells(known.Cells);
		if (rule == std::end(kRuleNames) || !cells.has_value())
		{
			ADD_FAILURE() << "a row of the table that nobody can read: " << FString(known.Rule).CStr() << ", "
				<< FString(known.Cells).CStr();
			continue;
		}
		rows.push_back({ known.Finding, static_cast<Rule_E>(rule - std::begin(kRuleNames)), *cells });
	}
	return rows;
}

[[nodiscard]] const KnownRow_T* FindKnown (const std::vector<KnownRow_T>& Rows, Rule_E Rule, const Words_T& Words)
{
	const auto row =
		std::ranges::find_if(Rows, [&] (const KnownRow_T& Row) { return Row.Rule == Rule && IsIn(Words, Row.Cells); });
	return row != Rows.end() ? &*row : nullptr;
}


// Few sets that hold every one of Failing, and none of what the other Played would be with a file of Failing.
[[nodiscard]] std::vector<CellSet_T> Cover (const std::vector<Words_T>& Played, const std::set<Words_T>& Failing)
{
	CellSet_T values {};
	std::set<uint8> files;
	for (const Words_T& failure : Failing)
	{
		files.insert(failure[kFileWord]);
	}
	std::vector<Words_T> others;
	for (Words_T cell : Played)
	{
		for (const uint8 file : files)
		{
			cell[kFileWord] = file;
			for (size_t word = 0u; word < kWords; ++word)
			{
				values[word] |= uint64(1u) << cell[word];
			}
			if (!Failing.contains(cell))
			{
				others.push_back(cell);
			}
		}
	}
	// Which word grows first makes other sets: the one that holds the most of what is left is taken.
	constexpr uint8 kOrders[][8] = {
		{ 1, 4, 6, 5, 7, 2, 3, 8 },
		{ 8, 1, 4, 6, 5, 7, 2, 3 },
		{ 2, 3, 1, 4, 6, 5, 7, 8 },
		{ 8, 2, 3, 6, 5, 4, 7, 1 },
		{ 6, 5, 4, 7, 2, 3, 8, 1 },
		{ 2, 3, 6, 5, 4, 7, 8, 1 },
		{ 4, 6, 5, 7, 2, 3, 8, 1 },
		{ 8, 4, 6, 5, 7, 2, 3, 1 }
	};
	std::vector<CellSet_T> sets;
	std::set<Words_T> left = Failing;
	while (!left.empty())
	{
		CellSet_T best {};
		size_t most = 0u;
		for (const auto& order : kOrders)
		{
			CellSet_T set {};
			for (size_t word = 0u; word < kWords; ++word)
			{
				set[word] = uint64(1u) << (*left.begin())[word];
			}
			for (const uint8 word : order)
			{
				CellSet_T any = set;
				any[word] = ~uint64(0u);
				uint64 taken = 0u;
				for (const Words_T& other : others)
				{
					taken |= IsIn(other, any) ? uint64(1u) << other[word] : 0u;
				}
				const uint64 free = values[word] & ~taken;
				set[word] = free == values[word] && word != kFileWord ? ~uint64(0u) : free;
			}
			const size_t count = std::ranges::count_if(left, [&] (const Words_T& Cell) { return IsIn(Cell, set); });
			if (count > most)
			{
				most = count;
				best = set;
			}
		}
		sets.push_back(best);
		std::erase_if(left, [&] (const Words_T& Cell) { return IsIn(Cell, best); });
	}
	return sets;
}

// The rows of the table as they would have to be, each with the finding that it has in the table of today.
[[nodiscard]] FString WriteKnown (
	const std::vector<KnownRow_T>& Rows,
	const std::vector<Cell_D>& Cells,
	const std::vector<Result_T>& Results)
{
	std::map<uint8, std::vector<Words_T>> played;   // by the operation
	std::map<std::pair<FString, Rule_E>, std::map<uint8, std::set<Words_T>>> failing;
	for (size_t index = 0u; index < Cells.size(); ++index)
	{
		if (!Results[index].bApplies)
		{
			continue;
		}
		const Words_T words = GetWords(Cells[index]);
		played[words[0]].push_back(words);
		for (const Failure_T& failure : Results[index].Failures)
		{
			const Words_T one = GetWords(Cells[index], GetFileWord(failure.File));
			const KnownRow_T* const row = FindKnown(Rows, failure.Rule, one);
			failing[{ row != nullptr ? FString(row->Finding) : FString("new"), failure.Rule }][words[0]].insert(one);
		}
	}
	FString text;
	for (const auto& [finding, groups] : failing)
	{
		std::map<CellSet_T, uint64> sets;   // the operations of each: two that differ in them alone are one
		for (const auto& [operation, cells] : groups)
		{
			for (CellSet_T set : Cover(played[operation], cells))
			{
				const uint64 value = std::exchange(set[0], 0u);
				sets[set] |= value;
			}
		}
		for (const auto& [others, operations] : sets)
		{
			CellSet_T set = others;
			set[0] = operations;
			text.AppendFormat(
				"\t{{ \"{}\", \"{}\", \"{}\" }},\n", finding.first, GetWord(kRuleNames, finding.second),
				DescribeCells(set));
		}
	}
	return text;
}


// A line for each failure, and one with "-" for a cell that has none: its name, the rule, the file, what is wrong and what
// happened.
[[nodiscard]] FString ListResults (const std::vector<Cell_D>& Cells, const std::vector<Result_T>& Results)
{
	FString text;
	for (size_t index = 0u; index < Cells.size(); ++index)
	{
		if (!Results[index].bApplies)
		{
			continue;
		}
		const FString name = GetName(Cells[index]);
		const FString events = FString::Join(Results[index].Events, " | ");
		for (const Failure_T& failure : Results[index].Failures)
		{
			text.AppendFormat(
				"{}\t{}\t{}\t{}\t{}\n", name, GetWord(kRuleNames, failure.Rule), failure.File, failure.What, events);
		}
		if (Results[index].Failures.empty())
		{
			text.AppendFormat("{}\t-\t\t\t{}\n", name, events);
		}
	}
	return text;
}


// ---- playing them ----

/**
 * The part that is played when nobody asks for more: every so-and-so-many-th cell, so that each word meets each other one, and
 * the first and the last cell of each row of the table.
 */
[[nodiscard]] std::vector<Cell_D> ChooseCells (const std::vector<Cell_D>& All, const std::vector<KnownRow_T>& Rows)
{
	constexpr size_t kEvery = 101u;
	constexpr size_t kNone = ~size_t(0u);
	std::vector<size_t> last(Rows.size(), kNone);   // of each row: cells before it may not come about
	std::set<size_t> chosen;
	for (size_t index = 0u; index < All.size(); ++index)
	{
		const Words_T words = GetWords(All[index]);
		for (size_t row = 0u; row < Rows.size(); ++row)
		{
			if (IsIn(words, Rows[row].Cells, kFileWord))
			{
				if (last[row] == kNone)
				{
					chosen.insert(index);
				}
				last[row] = index;
			}
		}
		if (index % kEvery == 0u)
		{
			chosen.insert(index);
		}
	}
	chosen.insert(last.begin(), last.end());
	chosen.erase(kNone);
	std::vector<Cell_D> cells;
	for (const size_t index : chosen)
	{
		cells.push_back(All[index]);
	}
	return cells;
}
}


class OpLossMatrixTest_T : public ::testing::Test
{
protected:
	// All cells, in the order of their words. Each operation is run once and undisturbed, to know its steps and its looks at git.
	void Learn ()
	{
		for (uint32 operation = 0u; operation < kOperations; ++operation)
		{
			Cases.push_back(Teacher.Learn(static_cast<Operation_E>(operation)));
		}
		All = Enumerate(Cases);
	}

	[[nodiscard]] std::vector<Result_T> Play (const std::vector<Cell_D>& Cells, bool bTells)
	{
		std::vector<Result_T> results(Cells.size());
		std::atomic<size_t> next = 0u;
		std::vector<Turn_T> turns(std::clamp(std::thread::hardware_concurrency() / 2u, 1u, 12u));
		std::jthread guard([&turns, &Cells] (const std::stop_token& Stop) { Guard(turns, Cells, Stop); });
		{
			std::vector<std::jthread> threads;
			for (size_t thread = 0u; thread < turns.size(); ++thread)
			{
				threads.emplace_back([&, thread]
				{
					Player_T player(FString::Format("Матриця {}", thread + 1u));
					for (size_t index = next++; index < Cells.size(); index = next++)
					{
						turns[thread].Begin(index);
						results[index] =
							player.Play(Cases[static_cast<size_t>(Cells[index].Operation)], Cells[index], bTells);
						turns[thread].End();
					}
				});
			}
		}
		return results;
	}

	const test::CLogCapture Quiet;   // the writer tells the log of everything that this test makes happen
	const LazyDisk_T Lazy;
	Player_T Teacher { "Матриця 0" };
	std::vector<Case_T> Cases;   // by the operation
	std::vector<Cell_D> All;

private:
	// What a thread is at.
	struct Turn_T
	{
		std::atomic<size_t> Cell = kNone;
		std::atomic<int64> BeganMs = 0;

		static constexpr size_t kNone = ~size_t(0u);

		void Begin (size_t InCell)
		{
			BeganMs = GetNowMs();
			Cell = InCell;
		}

		void End () { Cell = kNone; }
	};


	[[nodiscard]] static int64 GetNowMs ()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	// A cell that waits for ever can only be ended with the process: it says which one that was.
	static void Guard (const std::vector<Turn_T>& Turns, const std::vector<Cell_D>& Cells, const std::stop_token& Stop)
	{
		constexpr int64 kLongestMs = FRT_BUILD_DEBUG ? 600000 : 120000;
		while (!Stop.stop_requested())
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			for (const Turn_T& turn : Turns)
			{
				if (const size_t cell = turn.Cell; cell != Turn_T::kNone && GetNowMs() - turn.BeganMs > kLongestMs)
				{
					std::printf("The cell %s does not come to an end.\n", GetName(Cells[cell]).CStr());
					std::fflush(stdout);
					std::_Exit(1);
				}
			}
		}
	}
};


TEST_F(OpLossMatrixTest_T, NoOrderOfEventsLosesAnything)
{
	const auto began = std::chrono::steady_clock::now();
	Learn();
	const std::vector<KnownRow_T> rows = ReadKnown();
	const std::optional<FString> asked = platform::GetEnvironmentValue("FRT_LOSS_CELL");
	const std::optional<CPathGlob> glob = asked.has_value() ? CPathGlob::Compile(*asked) : std::nullopt;
	const bool bAll = platform::GetEnvironmentValue("FRT_LOSS_MATRIX") == "all";
	std::vector<Cell_D> cells = glob.has_value() || bAll ? All : ChooseCells(All, rows);
	std::erase_if(cells, [&] (const Cell_D& Cell) { return glob.has_value() && !glob->Matches(GetName(Cell)); });
	ASSERT_FALSE(cells.empty()) << "no cell has that name";
	const std::vector<Result_T> results = Play(cells, glob.has_value());

	size_t played = 0u;
	size_t known = 0u;
	std::vector<bool> fails(rows.size(), false);
	std::vector<Cell_D> wrong;   // told of once more, with what happens in them
	std::map<FString, FString> notes;
	for (size_t index = 0u; index < cells.size(); ++index)
	{
		if (!results[index].bApplies)
		{
			continue;
		}
		++played;
		const Words_T words = GetWords(cells[index]);
		FString note;
		std::array<uint64, static_cast<size_t>(Rule_E::Count)> failing {};   // by the rule, the files
		for (const Failure_T& failure : results[index].Failures)
		{
			const uint8 file = GetFileWord(failure.File);
			failing[static_cast<size_t>(failure.Rule)] |= uint64(1u) << file;
			if (FindKnown(rows, failure.Rule, GetWords(cells[index], file)) == nullptr)
			{
				note.AppendFormat(
					"\n  not in the table, \"{}\" of {}: {}", GetWord(kRuleNames, failure.Rule),
					GetNames(kFileWord)[file], failure.What);
			}
		}
		for (size_t row = 0u; row < rows.size(); ++row)
		{
			if (!IsIn(words, rows[row].Cells, kFileWord))
			{
				continue;
			}
			const uint64 files = rows[row].Cells[kFileWord];
			const uint64 still = files & failing[static_cast<size_t>(rows[row].Rule)];
			fails[row] = fails[row] || still != 0u;
			for (size_t file = 0u; file < GetNames(kFileWord).size(); ++file)
			{
				if (((files & ~still) >> file & 1u) != 0u)
				{
					note.AppendFormat(
						"\n  does not fail any more, \"{}\" of {}, and the table has it: {}, \"{}\"", kKnown[row].Rule,
						GetNames(kFileWord)[file], rows[row].Finding, kKnown[row].Cells);
				}
			}
		}
		known += note.IsEmpty() && !results[index].Failures.empty() ? 1u : 0u;
		if (!note.IsEmpty())
		{
			wrong.push_back(cells[index]);
			notes.emplace(GetName(cells[index]), std::move(note));
		}
	}
	// Once more, one by one, for what happens in them.
	constexpr size_t kMostTold = 20u;
	const std::vector<Cell_D> told(wrong.begin(), wrong.begin() + std::min(wrong.size(), kMostTold));
	const std::vector<Result_T> again = Play(told, true);
	for (size_t index = 0u; index < told.size(); ++index)
	{
		FString events;
		for (const FString& event : again[index].Events)
		{
			events.AppendFormat("\n    {}", event);
		}
		const FString name = GetName(told[index]);
		ADD_FAILURE() << name.CStr() << notes.at(name).CStr() << "\n  what happens:" << events.CStr();
	}
	if (wrong.size() > told.size())
	{
		ADD_FAILURE() << wrong.size() - told.size() << " more cells are another way than the table has them";
	}
	for (size_t row = 0u; row < rows.size() && bAll; ++row)
	{
		EXPECT_TRUE(fails[row]) << "no cell fails that the table has under " << FString(kKnown[row].Finding).CStr()
			<< ", " << FString(kKnown[row].Cells).CStr();
	}
	if (glob.has_value())
	{
		for (size_t index = 0u; index < std::min(cells.size(), kMostTold); ++index)
		{
			std::printf(
				"%s%s\n", GetName(cells[index]).CStr(),
				results[index].bApplies ? "" : ": this order does not come about");
			for (const FString& event : results[index].Events)
			{
				std::printf("    %s\n", event.CStr());
			}
			for (const Failure_T& failure : results[index].Failures)
			{
				std::printf(
					"  fails, \"%s\" of %s: %s\n", FString(GetWord(kRuleNames, failure.Rule)).CStr(),
					failure.File.CStr(), failure.What.CStr());
			}
		}
	}
	if (const std::optional<FString> list = platform::GetEnvironmentValue("FRT_LOSS_LIST"); list.has_value())
	{
		EXPECT_TRUE(platform::WriteFileText(list->ToPath(), ListResults(cells, results)));
	}
	if (const std::optional<FString> table = platform::GetEnvironmentValue("FRT_LOSS_TABLE"); table.has_value())
	{
		EXPECT_TRUE(platform::WriteFileText(table->ToPath(), WriteKnown(rows, cells, results)));
	}
	const auto took = std::chrono::steady_clock::now() - began;
	std::printf(
		"%zu of %zu cells played (%zu do not come about), %zu fail as the table has it, %zu are another way than that, in %lld ms\n",
		played, All.size(), cells.size() - played, known, wrong.size(),
		static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(took).count()));
}
