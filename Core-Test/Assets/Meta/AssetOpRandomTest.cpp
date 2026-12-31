// Random file commands through the asset writer and their undos (Assets/Meta/AssetWriter.h, OpUndo.h, design §4.6, §12.6),
// against a model of the rules in memory: a map of paths to texts, and what each step of an operation does to it, written down
// a second time and as plainly as the design says it. A tree of forty files takes commands of every kind (new, imported,
// duplicated, moved, replaced, saved and deleted assets, whole folders), and each may meet what goes wrong in real life: files
// saved, made and deleted by somebody else between the plan and the run, or in the middle of the run; a process killed after
// any step, or with half of a copy written, and killed again while the next one finishes it; an operation that is finished by
// the process that left it. Undo and redo run through all of that too.
//
// After every round: the tree is what the model says; no text is lost (it is in the tree, in the trash, or kept for an undo);
// what somebody else wrote since the plan is where they wrote it; a file or a meta that lost its other half is named in the
// report; an undo of an operation that ran as planned gives back exactly the tree before it.
//
// Reading does not find a wrong order of such events, this does. Every seed is a tree of its own; every run of the tests plays
// the same ones. FRT_RANDOM_OPS=<count> or <first seed>:<count>[:<rounds>] plays others, and prints a line now and then.
#include <gtest/gtest.h>

#include "Assets/Meta/AssetWriterTestUtils.h"
#include "Log/LogCapture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <thread>
#include <vector>

#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Meta/OpUndo.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;
using frt::test::meta::CWriterTree;


namespace
{
constexpr FStringLiteral kTheirText = "their own";   // what each text that somebody else writes begins with

using Texts_D = std::map<FString, FString, SStringLess>;   // by mount path
using FNames = std::set<FString, SStringLess>;


// A tree as the rules say it is.
struct Tree_D
{
	Texts_D Files;
	FNames Folders;

	[[nodiscard]] bool operator== (const Tree_D&) const = default;

	[[nodiscard]] const FString* Find (FStringView Path) const
	{
		const auto found = Files.find(Path);
		return found != Files.end() ? &found->second : nullptr;
	}
};


[[nodiscard]] hash::SContentHash HashOf (FStringView Text)
{
	return hash::HashContent(Text.AsBytes());
}

// What somebody else does to a file, which Windows may refuse for some seconds on end while a scanner has the file open. The
// writer under test has patience of its own, and what it cannot do is a finding; this only plays the other one.
[[nodiscard]] bool Insist (TFunctionRef<bool()> Do)
{
	const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (!Do())
	{
		if (std::chrono::steady_clock::now() > end)
		{
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return true;
}

[[nodiscard]] FString GetFolder (FStringView Path)
{
	return FString(Path.Left(Path.FindLast('/')));
}

[[nodiscard]] FString GetPair (FStringView Path)
{
	const std::optional<FStringView> source = GetMetaSource(Path);
	return source.has_value() ? FString(*source) : GetMetaPath(Path);
}

[[nodiscard]] bool IsWrite (const SAssetOpStep& Step)
{
	return Step.Kind == EAssetOpStep::WriteFile || Step.Kind == EAssetOpStep::CopyFile;
}

[[nodiscard]] const FString& GetTarget (const SAssetOpStep& Step)
{
	return Step.Kind == EAssetOpStep::CopyFile ? Step.ToPath : Step.Path;
}

[[nodiscard]] FString GetText (const SAssetOpStep& Step)
{
	return FString(FStringView(reinterpret_cast<const char*>(Step.Bytes.data()), Step.Bytes.size()));
}

[[nodiscard]] FString GetKey (const SAssetOpStep& Step)
{
	return FString::Format("{} {} -> {}", enum_::ToString(Step.Kind), Step.Path, Step.ToPath);
}


/**
 * What an operation does to a tree, step by step, as the design has it (§4.6): the same table for a first run and a replay but
 * for a copy whose target holds its bytes already, or that the log has as done. Texts by hash say what a copy brings: no two texts are alike.
 */
class Rules_T
{
public:
	explicit Rules_T (const std::map<hash::SContentHash, FString>& Texts)
		: Texts(Texts)
	{}


	struct Outcome_D
	{
		bool bAborted = false;   // a first run that could not make its first change: nothing is done
		bool bChanged = false;
		bool bLeft = false;   // a step was left out
		// A move made the folder it goes into, which somebody had removed: the inverse does not know of it and leaves it there.
		bool bFolderCameBack = false;
		std::map<FString, AssetStepResult_E, SStringLess> Results;
		FNames Named;   // the files of the steps that were left out
	};


	// Whether every step of Op finds what it was planned with. Spoiled: files kept for undos that somebody has written into.
	[[nodiscard]] static bool IsAsPlanned (const Tree_D& Tree, const SAssetOp& Op, const FNames& Spoiled)
	{
		std::map<FString, FString, SStringLess> movedFrom;
		FNames folders = Tree.Folders;
		FNames written;
		for (const SAssetOpStep& step : Op.Steps)
		{
			if (IsWrite(step))
			{
				written.insert(GetTarget(step));
			}
		}
		for (const SAssetOpStep& step : Op.Steps)
		{
			switch (step.Kind)
			{
				case EAssetOpStep::WriteFile:
				case EAssetOpStep::CopyFile:
				{
					const FString& target = GetTarget(step);
					const auto moved = movedFrom.find(target);
					const FString* held = Tree.Find(moved != movedFrom.end() ? moved->second : target);
					if (step.Kind == EAssetOpStep::WriteFile && moved == movedFrom.end() && held != nullptr
						&& *held == GetText(step))
					{
						continue;
					}
					if (Spoiled.contains(step.Path))
					{
						return false;
					}
					if (step.Kind == EAssetOpStep::CopyFile && step.Path.StartsWith("/Project/"))
					{
						const FString* source = Tree.Find(step.Path);
						if (source == nullptr || HashOf(*source) != step.Hash)
						{
							return false;
						}
					}
					if (step.Prior == EAssetOpPrior::Holds)
					{
						if (held == nullptr || HashOf(*held) != step.PriorHash)
						{
							return false;
						}
						continue;
					}
					if (held != nullptr || !folders.contains(GetFolder(target)))
					{
						return false;
					}
					const std::optional<FStringView> source = GetMetaSource(target);
					if (step.Kind == EAssetOpStep::WriteFile && source.has_value() && !written.contains(*source)
						&& Tree.Find(*source) == nullptr)
					{
						return false;
					}
					break;
				}
				case EAssetOpStep::Move:
				{
					const FString* from = Tree.Find(step.Path);
					if (from == nullptr || HashOf(*from) != step.Hash || Tree.Find(step.ToPath) != nullptr
						|| IsBelowAFile(Tree, step.ToPath))
					{
						return false;
					}
					movedFrom.emplace(step.ToPath, step.Path);
					folders.insert(GetFolder(step.ToPath));
					break;
				}
				case EAssetOpStep::Trash:
				{
					const FString* held = Tree.Find(step.Path);
					if (held != nullptr && HashOf(*held) != step.Hash)
					{
						return false;
					}
					break;
				}
				case EAssetOpStep::MakeFolder:
					if (Tree.Folders.contains(step.Path))
					{
						continue;
					}
					if (Tree.Find(step.Path) != nullptr || !folders.contains(GetFolder(step.Path)))
					{
						return false;
					}
					folders.insert(step.Path);
					break;
				case EAssetOpStep::RemoveEmptyFolder: break;
			}
		}
		return true;
	}

	// The steps [Begin, End) of a logged operation. Noted: by their keys, those that the log has as done.
	[[nodiscard]] Outcome_D Apply (
		Tree_D& Tree,
		const std::vector<SAssetOpStep>& Steps,
		size_t Begin,
		size_t End,
		bool bReplay,
		const FNames& Noted = {}) const
	{
		const Tree_D before = Tree;
		Outcome_D out;
		for (size_t index = Begin; index < End && !out.bAborted;)
		{
			const SAssetOpStep& step = Steps[index];
			if (step.Kind == EAssetOpStep::Move || step.Kind == EAssetOpStep::Trash)
			{
				size_t last = index;
				while (last < End && Steps[last].Kind == step.Kind)
				{
					++last;
				}
				MoveOrTrash(Tree, Steps, { Steps.data() + index, last - index }, bReplay, out);
				index = last;
				continue;
			}
			One(Tree, Steps, index, bReplay, Noted, out);
			++index;
		}
		if (out.bAborted)
		{
			Tree = before;
		}
		return out;
	}

	// Whether a file has the name of one of the folders that Path lies in.
	[[nodiscard]] static bool IsBelowAFile (const Tree_D& Tree, FStringView Path)
	{
		for (FString folder = GetFolder(Path); !folder.IsEmpty(); folder = GetFolder(folder))
		{
			if (Tree.Find(folder) != nullptr)
			{
				return true;
			}
		}
		return false;
	}

	static void AddFolder (Tree_D& Tree, FStringView Path)
	{
		for (FString folder(Path); folder.Len() > 1u; folder = GetFolder(folder))
		{
			Tree.Folders.insert(folder);
		}
	}

	[[nodiscard]] static bool IsEmptyFolder (const Tree_D& Tree, FStringView Folder)
	{
		const FString below = FString::Format("{}/", Folder);
		const auto isBelow = [&below] (FStringView Path) { return Path.StartsWith(below); };
		return std::ranges::none_of(Tree.Files, [&] (const auto& File) { return isBelow(File.first); })
			&& std::ranges::none_of(Tree.Folders, isBelow);
	}

private:
	static void Leave (Outcome_D& Out, const SAssetOpStep& Step, const FString& Path)
	{
		Out.Results[GetKey(Step)] = AssetStepResult_E::Skipped;
		Out.Named.insert(Path);
		Out.bLeft = true;
	}

	static void Done (Outcome_D& Out, const SAssetOpStep& Step, bool bAlready)
	{
		Out.Results[GetKey(Step)] = bAlready ? AssetStepResult_E::AlreadySo : AssetStepResult_E::Ran;
		Out.bChanged = Out.bChanged || (!bAlready && Step.Kind != EAssetOpStep::MakeFolder);
	}

	void One (
		Tree_D& Tree,
		const std::vector<SAssetOpStep>& Steps,
		size_t Index,
		bool bReplay,
		const FNames& Noted,
		Outcome_D& Out) const
	{
		const SAssetOpStep& step = Steps[Index];
		const FString& target = GetTarget(step);
		const FString* held = Tree.Find(target);
		if (step.Kind == EAssetOpStep::MakeFolder)
		{
			const bool bThere = Tree.Folders.contains(target);
			if (!bThere && (held != nullptr || !Tree.Folders.contains(GetFolder(target))))
			{
				Leave(Out, step, target);
				Out.bAborted = !bReplay && !Out.bChanged;
				return;
			}
			Tree.Folders.insert(target);
			Done(Out, step, bThere);
			return;
		}
		if (step.Kind == EAssetOpStep::RemoveEmptyFolder)
		{
			if (!Tree.Folders.contains(target))
			{
				Done(Out, step, true);
			}
			else if (IsEmptyFolder(Tree, target))
			{
				Tree.Folders.erase(target);
				Done(Out, step, false);
			}
			else
			{
				Out.Results[GetKey(step)] = AssetStepResult_E::Skipped;
			}
			return;
		}

		const bool bCopy = step.Kind == EAssetOpStep::CopyFile;
		const FString text = bCopy ? Texts.at(step.Hash) : GetText(step);
		if (held != nullptr && *held == text && (bReplay || !bCopy))
		{
			Done(Out, step, true);
			return;
		}
		if (bReplay && bCopy && held != nullptr && Noted.contains(GetKey(step))
			&& !(step.Prior == EAssetOpPrior::Holds && HashOf(*held) == step.PriorHash))
		{
			Done(Out, step, true);   // somebody has saved the copy since
			return;
		}
		bool bAsPlanned = step.Prior == EAssetOpPrior::Holds
			? held != nullptr && HashOf(*held) == step.PriorHash
			: held == nullptr && Tree.Folders.contains(GetFolder(target));
		if (bCopy && step.Path.StartsWith("/Project/"))
		{
			const FString* source = Tree.Find(step.Path);
			bAsPlanned = bAsPlanned && source != nullptr && *source == text;
		}
		else if (!bCopy && step.Prior == EAssetOpPrior::Absent)
		{
			const std::optional<FStringView> source = GetMetaSource(target);
			const bool bBrought = source.has_value()
				&& std::ranges::any_of(
					Steps, [&] (const SAssetOpStep& Other) { return IsWrite(Other) && GetTarget(Other) == *source; });
			bAsPlanned = bAsPlanned && (!source.has_value() || bBrought || Tree.Find(*source) != nullptr);
		}
		if (bAsPlanned)
		{
			Tree.Files[target] = text;
			Done(Out, step, false);
			return;
		}
		if (bReplay && held == nullptr && std::ranges::any_of(Steps, [&] (const SAssetOpStep& Other)
			{
				return Other.Kind == EAssetOpStep::Move && Other.ToPath == target
					&& Out.Results[GetKey(Other)] == AssetStepResult_E::Skipped;
			}))
		{
			Out.Results[GetKey(step)] = AssetStepResult_E::Skipped;   // the Move has named it
		}
		else
		{
			Leave(Out, step, target);
		}
		if (!bReplay && !Out.bChanged)
		{
			Out.bAborted = true;
			return;
		}
		if (!bCopy)
		{
			return;
		}
		const FString meta = GetMetaPath(target);
		for (const SAssetOpStep& other : Steps)
		{
			const FString* heldMeta = Tree.Find(meta);
			if (IsWrite(other) && GetTarget(other) == meta && other.Prior == EAssetOpPrior::Absent
				&& heldMeta != nullptr
				&& *heldMeta == (other.Kind == EAssetOpStep::CopyFile ? Texts.at(other.Hash) : GetText(other)))
			{
				Tree.Files.erase(meta);
				Out.Results[GetKey(other)] = AssetStepResult_E::Skipped;
				Out.Named.insert(meta);
			}
		}
	}

	// Whether the file at the end of Move is the operation's, as it was moved or as a later step left it.
	[[nodiscard]] bool IsOwn (FStringView Text, const SAssetOpStep& Move, const std::vector<SAssetOpStep>& Steps) const
	{
		return HashOf(Text) == Move.Hash || std::ranges::any_of(Steps, [&] (const SAssetOpStep& Other)
		{
			return IsWrite(Other) && GetTarget(Other) == Move.ToPath
				&& Text == (Other.Kind == EAssetOpStep::CopyFile ? Texts.at(Other.Hash) : GetText(Other));
		});
	}

	void MoveOrTrash (
		Tree_D& Tree,
		const std::vector<SAssetOpStep>& Steps,
		std::span<const SAssetOpStep> Run,
		bool bReplay,
		Outcome_D& Out) const
	{
		const bool bMove = Run.front().Kind == EAssetOpStep::Move;
		std::map<FString, bool, SStringLess> stays;   // of those there is something to do for: whether it is left
		for (const SAssetOpStep& step : Run)
		{
			const FString* from = Tree.Find(step.Path);
			const FString* to = bMove ? Tree.Find(step.ToPath) : nullptr;
			if (from == nullptr
				? !bMove || (bReplay && to != nullptr)
				: bReplay && to != nullptr && HashOf(*from) != step.Hash && IsOwn(*to, step, Steps))
			{
				Done(Out, step, true);
			}
			else if (from == nullptr && bReplay)
			{
				Leave(Out, step, step.Path);   // somebody deleted it
			}
			else if (from == nullptr)
			{
				stays[step.Path] = true;
			}
			else
			{
				stays[step.Path] =
					HashOf(*from) != step.Hash || to != nullptr || (bMove && IsBelowAFile(Tree, step.ToPath));
			}
		}
		const std::map<FString, bool, SStringLess> alone = stays;
		for (const SAssetOpStep& step : Run)
		{
			const auto pair = alone.find(GetPair(step.Path));
			if (const auto own = stays.find(step.Path); own != stays.end() && pair != alone.end() && pair->second)
			{
				own->second = true;
			}
		}
		for (const SAssetOpStep& step : Run)
		{
			const auto own = stays.find(step.Path);
			if (own != stays.end() && own->second)
			{
				Leave(Out, step, step.Path);
				Out.bAborted = Out.bAborted || (!bReplay && !Out.bChanged);
			}
		}
		if (Out.bAborted)
		{
			return;
		}
		for (const SAssetOpStep& step : Run)
		{
			const auto own = stays.find(step.Path);
			if (own == stays.end() || own->second)
			{
				continue;
			}
			if (bMove)
			{
				Out.bFolderCameBack = Out.bFolderCameBack || !Tree.Folders.contains(GetFolder(step.ToPath));
				AddFolder(Tree, GetFolder(step.ToPath));
				Tree.Files[step.ToPath] = Tree.Files.at(step.Path);
			}
			Tree.Files.erase(step.Path);
			Done(Out, step, false);
		}
	}

	const std::map<hash::SContentHash, FString>& Texts;
};


// What the writer logs of Op when it runs as planned: metas before sources within each run of writes, and no step whose work
// is done.
[[nodiscard]] std::vector<SAssetOpStep> GetLoggedSteps (const Tree_D& Tree, const SAssetOp& Op)
{
	std::vector<SAssetOpStep> steps = Op.Steps;
	for (auto begin = steps.begin(); begin != steps.end();)
	{
		const auto end = std::find_if_not(begin, steps.end(), IsWrite);
		std::stable_partition(
			begin, end, [] (const SAssetOpStep& Step) { return GetMetaSource(GetTarget(Step)).has_value(); });
		begin = end == steps.end() ? end : end + 1;
	}
	std::erase_if(steps, [&Tree] (const SAssetOpStep& Step)
	{
		const FString* held = Tree.Find(Step.Path);
		switch (Step.Kind)
		{
			case EAssetOpStep::WriteFile: return held != nullptr && *held == GetText(Step);
			case EAssetOpStep::Trash: return held == nullptr;
			case EAssetOpStep::MakeFolder: return Tree.Folders.contains(Step.Path);
			case EAssetOpStep::RemoveEmptyFolder: return !Tree.Folders.contains(Step.Path);
			default: return false;
		}
	});
	return steps;
}


struct History_D
{
	SAssetOp Op;
	SAssetWriteReport Report;
	Tree_D Before;
	Tree_D After;
	bool bExact = false;   // it ran as planned, with nobody in between
};


/**
 * One seed: a tree on the disk, its model, and the commands. Says what went wrong in the text that Play returns, empty when
 * nothing did, since many seeds are played at once and gtest's own checks are for one thread.
 */
class Player_T
{
public:
	explicit Player_T (uint32 Seed)
		: Random(Seed)
		, Tree(FString::Format("Навмання {}", Seed))
		, Rules(Texts)
	{}

	[[nodiscard]] FString Play (uint32 Rounds)
	{
		Trash = Tree.Tree / "Кошик";
		Import = Tree.Tree / "Ззовні 外";
		std::error_code ec;
		std::filesystem::create_directories(Trash, ec);
		std::filesystem::create_directories(Import, ec);
		if (Pick(4u) != 0u)
		{
			bHasTrash = true;
			Tree.Vcs.SetTrashFolder(Trash);   // else a delete is for good, and only what is kept for an undo is left
		}
		Model.Folders.insert("/Project");
		for (uint32 folder = 0u; folder < 4u; ++folder)
		{
			const FString path = FString::Format("/Project/Тека {}", folder);
			Model.Folders.insert(path);
			std::filesystem::create_directories(Tree.Abs(path), ec);
			for (uint32 file = 0u; file < 5u; ++file)
			{
				OutsideWrite(FString::Format("{}/f{}.png", path, file));
				OutsideWrite(FString::Format("{}/f{}.png.meta", path, file));
			}
		}
		Alive.clear();
		for (const auto& [path, text] : Model.Files)
		{
			Alive.insert(text);
		}
		Check();
		for (Round = 0u; Round < Rounds && Failure.IsEmpty(); ++Round)
		{
			PlayRound();
		}
		if (Failure.IsEmpty())
		{
			return {};
		}
		FString told = FString::Format("round {}: {}\n", Round, Failure);
		for (const FString& line : Story)
		{
			told.AppendFormat("  {}\n", line);
		}
		return told;
	}

	uint32 Undone = 0u;
	uint32 UndoneExactly = 0u;
	uint32 Stale = 0u;
	uint32 Killed = 0u;

private:
	enum class Trouble_E : uint8
	{
		None,
		BeforeTheRun,   // somebody edits files between the plan and the run
		WhileItRuns,    // and between its check and its first step
		Kill,           // after some of the steps; a new process finishes it, perhaps after more edits
		KillInACopy,
		KillTwice,        // and once more while it is finished
		LeftAndFinished   // the process that left it finishes it: its undo goes on
	};


	[[nodiscard]] uint32 Pick (uint32 Count) { return static_cast<uint32>(Random() % std::max(Count, 1u)); }

	void Fail (FString Text)
	{
		if (Failure.IsEmpty())
		{
			Failure = std::move(Text);
		}
	}

	void Tell (FString Line) { Story.push_back(std::move(Line)); }

	// A file that an undo brought back without its meta, because it had none, may have got one from somebody else since. The next
	// redo does not know of that meta: it takes the file alone, and it is the registry that tells of the orphan (META002).
	void FindMetasUnknownTo (const SAssetOp& Op)
	{
		for (const SAssetOpStep& step : Op.Steps)
		{
			const FString meta = GetMetaPath(step.Path);
			const FString* held = Model.Find(meta);
			if (step.Kind == EAssetOpStep::Trash && !GetMetaSource(step.Path).has_value() && held != nullptr
				&& held->StartsWith(kTheirText)
				&& std::ranges::none_of(Op.Steps, [&meta] (const SAssetOpStep& Other) { return Other.Path == meta; }))
			{
				UnknownMetas.insert(meta);
			}
		}
	}

	[[nodiscard]] FString MakeText (FStringView What)
	{
		FString text = FString::Format("{} {}", What, ++LastText);
		Texts.emplace(HashOf(text), text);
		return text;
	}

	// ---- somebody else ----

	// In place, as most programs write, or with a new file over the old one, as careful ones do. Neither waits for the disk.
	void OutsideWrite (const FString& Path)
	{
		const FString text = MakeText(kTheirText);
		if (const FString* held = Model.Find(Path))
		{
			Alive.erase(*held);
		}
		else
		{
			TheirNew.insert(Path);
		}
		const std::filesystem::path file = Tree.Abs(Path);
		const std::filesystem::path beside = Tree.Tree / "їхній.tmp";
		const bool bInPlace = Pick(2u) == 0u;
		if (bInPlace)
		{
			SpoilKept(file);
		}
		bool bWritten = Insist([&] { return platform::WriteFileText(bInPlace ? file : beside, text); });
		if (bWritten && !bInPlace)
		{
			bWritten = Insist([&]
			{
				std::error_code ec;
				std::filesystem::rename(beside, file, ec);
				return !ec;
			});
		}
		if (!bWritten)
		{
			Fail(FString::Format("the test cannot write '{}'", Path));
		}
		Model.Files[Path] = text;
		Alive.insert(text);
		Theirs[Path] = text;
	}

	// A write into File in place goes into each name that it has: what is kept of it for an undo is not its old bytes any more.
	void SpoilKept (const std::filesystem::path& File)
	{
		const std::optional<platform::SFileIdentity> identity = platform::GetFileIdentity(File);
		const std::filesystem::path undo = Tree.Tree.ProjectDir() / "Local" / "Assets" / "Undo";
		platform::EnumerateDirectory(undo, [&] (const platform::SDirectoryEntry& Folder)
		{
			const std::filesystem::path folder = undo / Folder.Name.ToPath();
			platform::EnumerateDirectory(folder, [&] (const platform::SDirectoryEntry& Entry)
			{
				const std::filesystem::path kept = folder / Entry.Name.ToPath();
				if (identity.has_value() && platform::GetFileIdentity(kept) == identity)
				{
					// As a step names it.
					Spoiled.insert(FString::Format("Local/Assets/Undo/{}/{}", Folder.Name, Entry.Name));
				}
				return true;
			});
			return true;
		});
	}

	void OutsideDelete (const FString& Path)
	{
		const auto found = Model.Files.find(Path);
		if (found == Model.Files.end())
		{
			return;
		}
		if (!Insist([&] { return platform::RemoveFile(Tree.Abs(Path)); }))
		{
			Fail(FString::Format("the test cannot delete '{}'", Path));
		}
		Alive.erase(found->second);
		Theirs.erase(Path);
		TheirDeletes.insert(Path);
		Model.Files.erase(found);
	}

	void OutsideDeleteFolder (const FString& Folder)
	{
		const FString below = FString::Format("{}/", Folder);
		std::vector<FString> files;
		for (const auto& [path, text] : Model.Files)
		{
			if (path.StartsWith(below))
			{
				files.push_back(path);
			}
		}
		for (const FString& path : files)
		{
			OutsideDelete(path);
		}
		std::erase_if(Model.Folders, [&] (const FString& Path) { return Path == Folder || Path.StartsWith(below); });
		if (!Insist([&] { return platform::RemoveTree(Tree.Abs(Folder)); }))
		{
			Fail(FString::Format("the test cannot delete the folder '{}'", Folder));
		}
	}

	// One to three edits, most of them at paths that Op is about: that is where the trouble is.
	void Edit (const SAssetOp& Op)
	{
		for (uint32 count = 1u + Pick(3u); count > 0u; --count)
		{
			FString path;
			if (!Op.Steps.empty() && Pick(5u) != 0u)
			{
				const SAssetOpStep& step = Op.Steps[Pick(static_cast<uint32>(Op.Steps.size()))];
				path = !step.ToPath.IsEmpty() && Pick(2u) == 0u ? step.ToPath : step.Path;
				path = Pick(6u) == 0u && path.StartsWith("/Project/") ? GetPair(path) : path;
			}
			else
			{
				path = AnyFile();
			}
			if (path.StartsWith("/Project/") && Pick(12u) == 0u && Model.Folders.contains(GetFolder(path))
				&& GetFolder(path) != "/Project")
			{
				Tell(FString::Format("somebody deletes the folder {}", GetFolder(path)));
				OutsideDeleteFolder(GetFolder(path));
				continue;
			}
			if (!path.StartsWith("/Project/") || Model.Folders.contains(path)
				|| !Model.Folders.contains(GetFolder(path)))
			{
				continue;
			}
			if (Pick(3u) == 0u)
			{
				Tell(FString::Format("somebody deletes {}", path));
				OutsideDelete(path);
			}
			else
			{
				Tell(FString::Format("somebody writes {}", path));
				OutsideWrite(path);
			}
		}
	}

	// ---- plans ----

	[[nodiscard]] FString AnyFile ()
	{
		if (Model.Files.empty())
		{
			return FString("/Project/none.png");
		}
		return std::next(Model.Files.begin(), Pick(static_cast<uint32>(Model.Files.size())))->first;
	}

	// Sources that have a meta, Count of them at most, from one folder when bOneFolder.
	[[nodiscard]] std::vector<FString> PickAssets (uint32 Count, bool bOneFolder = false)
	{
		std::vector<FString> assets;
		for (const auto& [path, text] : Model.Files)
		{
			if (!GetMetaSource(path).has_value() && Model.Files.contains(GetMetaPath(path)))
			{
				assets.push_back(path);
			}
		}
		std::shuffle(assets.begin(), assets.end(), Random);
		if (bOneFolder && !assets.empty())
		{
			const FString folder = GetFolder(assets.front());
			std::erase_if(assets, [&folder] (const FString& Path) { return GetFolder(Path) != folder; });
		}
		assets.resize(std::min<size_t>(assets.size(), Count));
		return assets;
	}

	// A folder that is there, or a new one with its steps in Op.
	[[nodiscard]] FString PickFolder (SAssetOp& Op)
	{
		if (Pick(3u) != 0u)
		{
			return *std::next(Model.Folders.begin(), Pick(static_cast<uint32>(Model.Folders.size())));
		}
		FString path = *std::next(Model.Folders.begin(), Pick(static_cast<uint32>(Model.Folders.size())));
		for (uint32 level = 0u; level < 1u + Pick(2u); ++level)
		{
			path = FString::Format("{}/нова {}", path, ++LastName);
			SAssetOpStep step;
			step.Kind = EAssetOpStep::MakeFolder;
			step.Path = path;
			Op.Steps.push_back(std::move(step));
		}
		return path;
	}

	[[nodiscard]] FString NewName (FStringView Folder)
	{
		// Now and then a name that was there before, so that paths come back.
		const uint32 name = Pick(3u) == 0u ? Pick(LastName + 1u) : ++LastName;
		FString path = FString::Format("{}/n{}.png", Folder, name);
		while (Model.Files.contains(path) || Model.Files.contains(GetMetaPath(path)) || Planned.contains(path))
		{
			path = FString::Format("{}/n{}.png", Folder, ++LastName);
		}
		Planned.insert(path);
		return path;
	}

	[[nodiscard]] SAssetOpStep MakeWrite (const FString& Path, const FString& Text)
	{
		SAssetOpStep step;
		step.Kind = EAssetOpStep::WriteFile;
		step.Path = Path;
		step.Bytes.assign(Text.View().AsBytes().begin(), Text.View().AsBytes().end());
		if (const FString* held = Model.Find(Path))
		{
			step.Prior = EAssetOpPrior::Holds;
			step.PriorHash = HashOf(*held);
		}
		return step;
	}

	[[nodiscard]] SAssetOpStep MakeCopy (const FString& From, const hash::SContentHash& Hash, const FString& To)
	{
		SAssetOpStep step;
		step.Kind = EAssetOpStep::CopyFile;
		step.Path = From;
		step.ToPath = To;
		step.Hash = Hash;
		if (const FString* held = Model.Find(To))
		{
			step.Prior = EAssetOpPrior::Holds;
			step.PriorHash = HashOf(*held);
		}
		return step;
	}

	[[nodiscard]] SAssetOpStep MakeTakeAway (EAssetOpStep Kind, const FString& Path, const FString& To = FString())
	{
		SAssetOpStep step;
		step.Kind = Kind;
		step.Path = Path;
		step.ToPath = To;
		step.Hash = HashOf(Model.Files.at(Path));
		return step;
	}

	[[nodiscard]] SAssetOpStep MakeImport (const FString& To)
	{
		const FString text = MakeText("imported");
		const std::filesystem::path file = Import / FString::Format("{}.png", LastText).ToPath();
		if (!Insist([&] { return platform::WriteFileText(file, text); }))
		{
			Fail("the test cannot write a file to import");
		}
		return MakeCopy(FString::FromPath(file), HashOf(text), To);
	}

	[[nodiscard]] SAssetOp Plan ()
	{
		SAssetOp op;
		op.Id = SGuid::NewRandom();
		Planned.clear();
		FNames left;   // folders that files leave
		switch (Pick(8u))
		{
			case 0u:
			{
				op.Verb = "create";
				const FString path = NewName(PickFolder(op));
				op.Steps.push_back(MakeWrite(path, MakeText("created")));
				op.Steps.push_back(MakeWrite(GetMetaPath(path), MakeText("meta")));
				break;
			}
			case 1u:
			{
				op.Verb = "import";
				const FString folder = PickFolder(op);
				for (uint32 count = 1u + Pick(3u); count > 0u; --count)
				{
					const FString path = NewName(folder);
					op.Steps.push_back(MakeWrite(GetMetaPath(path), MakeText("meta")));
					op.Steps.push_back(MakeImport(path));
				}
				break;
			}
			case 2u:
			{
				op.Verb = "duplicate";
				const std::vector<FString> assets = PickAssets(1u + Pick(4u));
				const FString folder = PickFolder(op);
				for (const FString& asset : assets)
				{
					const FString path = NewName(folder);
					op.Steps.push_back(MakeWrite(GetMetaPath(path), MakeText("meta")));
					op.Steps.push_back(MakeCopy(asset, HashOf(Model.Files.at(asset)), path));
				}
				break;
			}
			case 3u:
			case 4u:
			{
				op.Verb = "move";
				const bool bFolder = Pick(3u) == 0u;
				const std::vector<FString> assets = PickAssets(bFolder ? 100u : 1u + Pick(4u), bFolder);
				const FString folder = PickFolder(op);
				std::vector<SAssetOpStep> metas;
				for (const FString& asset : assets)
				{
					const FString path = NewName(folder);
					left.insert(GetFolder(asset));
					op.Steps.push_back(MakeTakeAway(EAssetOpStep::Move, asset, path));
					op.Steps.push_back(MakeTakeAway(EAssetOpStep::Move, GetMetaPath(asset), GetMetaPath(path)));
					if (Pick(2u) == 0u)
					{
						SAssetOpStep meta = MakeWrite(GetMetaPath(path), MakeText("meta with a former path"));
						meta.Prior = EAssetOpPrior::Holds;
						meta.PriorHash = HashOf(Model.Files.at(GetMetaPath(asset)));
						metas.push_back(std::move(meta));
					}
				}
				op.Steps.insert(op.Steps.end(), metas.begin(), metas.end());
				break;
			}
			case 5u:
			{
				op.Verb = "replace";
				for (const FString& asset : PickAssets(1u + Pick(2u)))
				{
					op.Steps.push_back(MakeImport(asset));
				}
				break;
			}
			case 6u:
			{
				op.Verb = "save";
				for (const FString& asset : PickAssets(1u + Pick(3u)))
				{
					op.Steps.push_back(MakeWrite(asset, MakeText("saved")));
					if (Pick(2u) == 0u)
					{
						op.Steps.push_back(MakeWrite(GetMetaPath(asset), MakeText("meta")));
					}
				}
				break;
			}
			default:
			{
				op.Verb = "delete";
				const bool bFolder = Pick(3u) == 0u;
				for (const FString& asset : PickAssets(bFolder ? 100u : 1u + Pick(4u), bFolder))
				{
					left.insert(GetFolder(asset));
					op.Steps.push_back(MakeTakeAway(EAssetOpStep::Trash, asset));
					op.Steps.push_back(MakeTakeAway(EAssetOpStep::Trash, GetMetaPath(asset)));
				}
				break;
			}
		}
		for (const FString& folder : left)
		{
			if (folder != "/Project" && !op.Steps.empty())
			{
				SAssetOpStep step;
				step.Kind = EAssetOpStep::RemoveEmptyFolder;
				step.Path = folder;
				if (std::ranges::none_of(
					op.Steps, [&folder] (const SAssetOpStep& Other) { return Other.Path == folder; }))
				{
					op.Steps.push_back(std::move(step));
				}
			}
		}
		return op;
	}

	// ---- a round ----

	void PlayRound ()
	{
		Theirs.clear();
		const uint32 kind = Pick(3u);
		if (kind == 1u && !Done.empty())
		{
			PlayBack(Done, ToRedo, "undo");
		}
		else if (kind == 2u && !ToRedo.empty())
		{
			PlayBack(ToRedo, Done, "redo");
		}
		else
		{
			const SAssetOp op = Plan();
			if (!op.Steps.empty() && Failure.IsEmpty())
			{
				ToRedo.clear();
				Run(op, Done);
			}
		}
		Check();
	}

	void PlayBack (std::vector<History_D>& From, std::vector<History_D>& To, FStringView What)
	{
		const History_D entry = std::move(From.back());
		From.pop_back();
		FString why;
		const std::optional<SAssetOp> inverse =
			MakeInverseOp(entry.Op, entry.Report, GetUndoFolder(Tree.Tree.ProjectDir(), entry.Op.Id), why);
		if (!inverse.has_value())
		{
			// Only where somebody else was at every asset of it.
			if (std::ranges::find(entry.Report.Results, AssetStepResult_E::Skipped) == entry.Report.Results.end()
				|| why.IsEmpty())
			{
				Fail(FString::Format("no {} of '{}': {}", What, entry.Op.Verb, why));
			}
			return;
		}
		const bool bExact = entry.bExact && Model == entry.After;
		Run(*inverse, To);
		++Undone;
		if (bExact && !To.empty() && To.back().Op.Id == inverse->Id && To.back().bExact)
		{
			++UndoneExactly;
			if (Model != entry.Before)
			{
				Fail(FString::Format("the {} of '{}' does not give back the tree before it", What, entry.Op.Verb));
			}
		}
	}

	void Run (const SAssetOp& Op, std::vector<History_D>& History)
	{
		Tell(FString::Format("{}:", Op.Verb));
		for (const SAssetOpStep& step : Op.Steps)
		{
			Tell(FString::Format("    {}", GetKey(step)));
		}
		Before = Model;
		FindMetasUnknownTo(Op);
		FString why;
		const std::filesystem::path undoFolder = GetUndoFolder(Tree.Tree.ProjectDir(), Op.Id);

		constexpr Trouble_E kTroubles[] = {
			Trouble_E::None, Trouble_E::None, Trouble_E::None, Trouble_E::BeforeTheRun, Trouble_E::WhileItRuns,
			Trouble_E::Kill, Trouble_E::KillInACopy, Trouble_E::KillTwice, Trouble_E::LeftAndFinished
		};
		const Trouble_E trouble = kTroubles[Pick(static_cast<uint32>(std::size(kTroubles)))];
		if (trouble == Trouble_E::BeforeTheRun)
		{
			Edit(Op);
		}
		if (!KeepForUndo(Op, Tree.Mounts, undoFolder, why))
		{
			Fail(FString::Format("nothing is kept for an undo: {}", why));
			return;
		}
		const bool bAsPlanned = Rules.IsAsPlanned(Model, Op, Spoiled);
		const std::vector<SAssetOpStep> logged = GetLoggedSteps(Model, Op);
		uint32 stopAt = ~0u;
		if (trouble == Trouble_E::Kill || trouble == Trouble_E::KillTwice || trouble == Trouble_E::LeftAndFinished)
		{
			stopAt = Pick(static_cast<uint32>(logged.size()) + 1u);
			Tree.Writer->SetStopAfterStepForTest(stopAt);
			Tell(FString::Format("stopped after {} of {} steps", stopAt, logged.size()));
		}
		else if (trouble == Trouble_E::KillInACopy)
		{
			std::vector<uint32> copies;
			for (uint32 index = 0u; index < logged.size(); ++index)
			{
				if (logged[index].Kind == EAssetOpStep::CopyFile)
				{
					copies.push_back(index);
				}
			}
			if (!copies.empty())
			{
				stopAt = copies[Pick(static_cast<uint32>(copies.size()))];
				Tree.Writer->SetStopInCopyForTest(stopAt);
				Tell(FString::Format("stopped in the copy of step {}", stopAt));
			}
		}
		bool bEditedMeanwhile = false;
		if (trouble == Trouble_E::WhileItRuns)
		{
			Tree.Vcs.SetDuringNextCheckOut([this, &Op, &bEditedMeanwhile]
			{
				bEditedMeanwhile = true;
				Tell("while it runs:");
				Edit(Op);
			});
		}

		SAssetWriteReport report;
		const SVcsResult result = Tree.Writer->Run(Op, report);
		Tree.Vcs.SetDuringNextCheckOut({});
		if (!bAsPlanned || logged.empty())
		{
			// Not a step of it: what it was planned from is not there any more. (Or there was nothing to do.)
			Tree.Writer->SetStopAfterStepForTest(~0u);
			Tree.Writer->SetStopInCopyForTest(~0u);
			++Stale;
			if (bAsPlanned == report.bStale || report.bChangedDisk || (result.Error == EVcsError::None) != bAsPlanned)
			{
				Fail(FString::Format(
					"an operation whose files changed since its plan has to be given back stale, and says: {}",
					result.Message));
			}
			return;
		}

		if (stopAt == ~0u)
		{
			const Rules_T::Outcome_D outcome = Rules.Apply(Model, logged, 0u, logged.size(), false);
			if (outcome.bLeft != report.bStale || outcome.bChanged && outcome.bAborted
				|| (result.Error == EVcsError::None) == outcome.bLeft)
			{
				Fail(FString::Format(
					"the run is {} and says so: {}", outcome.bLeft ? "not what was planned" : "as planned",
					result.Message));
			}
			CompareResults(Op, report, outcome, !outcome.bAborted);
			if (!outcome.bAborted && outcome.bChanged)
			{
				const bool bExact = !outcome.bLeft && !outcome.bFolderCameBack && !bEditedMeanwhile
					&& trouble != Trouble_E::BeforeTheRun;
				History.push_back(History_D { Op, report, Before, Model, bExact });
			}
			TakeReport(report, outcome);
			return;
		}

		// Left in the journal, as a killed process leaves it.
		++Killed;
		Rules_T::Outcome_D first = Rules.Apply(Model, logged, 0u, stopAt, false);
		FNames noted;
		const auto note = [&noted] (const Rules_T::Outcome_D& Outcome)
		{
			for (const auto& [step, became] : Outcome.Results)
			{
				if (became == AssetStepResult_E::Ran || became == AssetStepResult_E::AlreadySo)
				{
					noted.insert(step);
				}
			}
		};
		note(first);
		const std::optional<SOpJournalEntry> unfinished = Tree.Writer->GetUnfinished();
		if (first.bLeft || result.Error == EVcsError::None || !report.bLeftUnfinished || !unfinished.has_value()
			|| !std::ranges::equal(
				unfinished->Op.Steps, logged,
				[] (const SAssetOpStep& One, const SAssetOpStep& Other) { return GetKey(One) == GetKey(Other); }))
		{
			Fail(FString::Format("the journal does not hold the operation that was stopped: {}", result.Message));
			return;
		}
		const bool bSameProcess = trouble == Trouble_E::LeftAndFinished;
		if (!bSameProcess)
		{
			Tree.Writer = Tree.MakeWriter();
			Done.clear();
			ToRedo.clear();
		}
		std::vector<FString> made;
		FNames binned;
		const bool bEdits = Pick(2u) == 0u;
		if (bEdits)
		{
			Edit(Op);
		}
		if (trouble == Trouble_E::KillTwice)
		{
			const uint32 again = Pick(static_cast<uint32>(logged.size()) + 1u);
			Tell(FString::Format("stopped again after {} steps", again));
			Tree.Writer->SetStopAfterStepForTest(again);
			std::vector<FString> stay;
			PutBackKept(logged, noted, undoFolder, binned, stay);
			SAssetWriteReport half;
			if (Tree.Writer->RollForward(half) || !half.bLeftUnfinished)
			{
				Fail("a roll-forward that was stopped has not left the operation in the journal");
			}
			const Rules_T::Outcome_D outcome = Rules.Apply(Model, logged, 0u, again, true, noted);
			note(outcome);
			TakeReport(half, outcome);
			Tree.Writer = Tree.MakeWriter();
			if (Pick(2u) == 0u)
			{
				Edit(Op);
			}
		}
		PutBackKept(logged, noted, undoFolder, binned, made);
		SAssetWriteReport replay;
		FString error;
		if (!Tree.Writer->RollForward(replay, &error))
		{
			Fail(FString::Format("the operation cannot be finished: {}", error));
			return;
		}
		Rules_T::Outcome_D outcome = Rules.Apply(Model, logged, 0u, logged.size(), true, noted);
		note(outcome);
		const bool bMatched = MatchMetas(logged, noted, undoFolder, outcome);
		for (const FString& folder : std::views::reverse(made))
		{
			if (Rules_T::IsEmptyFolder(Model, folder))
			{
				Model.Folders.erase(folder);
			}
		}
		for (size_t index = 0u; index < logged.size(); ++index)
		{
			const auto expected = outcome.Results.find(GetKey(logged[index]));
			if (expected == outcome.Results.end() || replay.Results[index] != expected->second)
			{
				Fail(FString::Format(
					"the replay of {} says {}, and the rules {}", GetKey(logged[index]),
					static_cast<uint32>(replay.Results[index]),
					expected != outcome.Results.end() ? static_cast<uint32>(expected->second) : ~0u));
			}
		}
		TakeReport(replay, outcome);
		if (bSameProcess)
		{
			AddRolledForward(Op, RolledOp_D { *unfinished, replay }, report);
			if (std::ranges::find(report.Results, AssetStepResult_E::Ran) != report.Results.end())
			{
				const bool bExact = !bEdits && !first.bFolderCameBack && !outcome.bFolderCameBack && !bMatched;
				History.push_back(History_D { Op, report, Before, Model, bExact });
			}
			return;
		}
		EmptyUndoFolders(Tree.Tree.ProjectDir(), Tree.Writer->GetUnfinished());
		// What was replaced or deleted before the restart has no undo any more.
		Alive.clear();
		for (const auto& [path, text] : Model.Files)
		{
			Alive.insert(text);
		}
	}

	// What a replay does first: a file that the operation had not come to delete and that somebody has deleted meanwhile is put
	// back from what was kept of it, so that it goes to the trash like the others. Where another file is in its place, what was
	// kept goes to the trash, and that is done then (InOutBinned). OutMade: the folders that this makes.
	void PutBackKept (
		const std::vector<SAssetOpStep>& Logged,
		const FNames& Noted,
		const std::filesystem::path& UndoFolder,
		FNames& InOutBinned,
		std::vector<FString>& OutMade)
	{
		FNames kept;
		AddTextsIn(UndoFolder, kept);
		for (const SAssetOpStep& step : Logged)
		{
			const auto text = Texts.find(step.Hash);
			if (step.Kind != EAssetOpStep::Trash || Noted.contains(GetKey(step)) || InOutBinned.contains(step.Path)
				|| text == Texts.end() || !kept.contains(text->second) || Rules_T::IsBelowAFile(Model, step.Path))
			{
				continue;
			}
			if (const FString* const there = Model.Find(step.Path); there != nullptr)
			{
				if (HashOf(*there) != step.Hash)
				{
					InOutBinned.insert(step.Path);
				}
				continue;
			}
			std::vector<FString> made;
			for (FString folder = GetFolder(step.Path); !Model.Folders.contains(folder); folder = GetFolder(folder))
			{
				made.push_back(folder);
			}
			OutMade.insert(OutMade.end(), made.rbegin(), made.rend());
			Rules_T::AddFolder(Model, GetFolder(step.Path));
			Model.Files[step.Path] = text->second;
		}
	}

	// What a replay does last. Where an asset stands without its meta, the meta comes: from the other place of a move, else as the
	// operation has written it or as it was kept. And where the asset is at neither place, or whole at the other one, a meta that
	// the operation has put there or left behind goes to the trash. False: there was nothing to do.
	bool MatchMetas (
		const std::vector<SAssetOpStep>& Logged,
		const FNames& Noted,
		const std::filesystem::path& UndoFolder,
		Rules_T::Outcome_D& InOutcome)
	{
		struct Place_D
		{
			FString Other;
			std::vector<const SAssetOpStep*> Metas;
			bool bAsset = false;    // a step is about the asset
			bool bTarget = false;   // a move comes there
			bool bTaken = false;    // the operation has taken the asset away
			bool bMayGo = false;    // it has taken the asset away, or has put the meta there
			bool bOthers = false;   // it has not made the file that it wanted to make there
		};

		std::map<FString, Place_D, SStringLess> places;   // by the asset's path
		const auto isDone = [&Noted] (const SAssetOpStep& Step) { return Noted.contains(GetKey(Step)); };
		for (const SAssetOpStep& step : Logged)
		{
			if (step.Kind == EAssetOpStep::MakeFolder || step.Kind == EAssetOpStep::RemoveEmptyFolder)
			{
				continue;
			}
			const bool bMove = step.Kind == EAssetOpStep::Move;
			const FString& target = bMove ? step.ToPath : GetTarget(step);
			const bool bMeta = GetMetaSource(target).has_value();
			const auto getAsset = [bMeta] (const FString& Path) { return bMeta ? GetPair(Path) : Path; };
			Place_D& place = places[getAsset(target)];
			(bMeta ? place.bMayGo : place.bOthers) |= bMeta
				? step.Kind != EAssetOpStep::Trash && isDone(step)
				: IsWrite(step) && step.Prior == EAssetOpPrior::Absent
					&& !isDone(step) && (step.Kind == EAssetOpStep::WriteFile || !step.Path.Contains("Assets/Undo/"));
			place.bAsset = place.bAsset || !bMeta;
			if (bMeta)
			{
				place.Metas.push_back(&step);
			}
			if (!bMeta && step.Kind == EAssetOpStep::Trash && isDone(step))
			{
				place.bMayGo = true;
			}
			if (bMove)
			{
				place.bTarget = true;
				place.Other = getAsset(step.Path);
				Place_D& from = places[getAsset(step.Path)];
				from.Other = getAsset(step.ToPath);
				from.bAsset = from.bAsset || !bMeta;
				from.bTaken = from.bTaken || (!bMeta && isDone(step));
				from.bMayGo = from.bMayGo || from.bTaken;
				if (bMeta)
				{
					from.Metas.push_back(&step);
				}
			}
		}

		bool bAny = false;
		const auto forget = [&InOutcome] (const SAssetOpStep& Step)
		{
			InOutcome.Results[GetKey(Step)] = AssetStepResult_E::Ran;
			InOutcome.Named.erase(Step.Path);
			InOutcome.Named.erase(Step.ToPath);
		};
		for (const SAssetOpStep& step : Logged)
		{
			if (step.Kind != EAssetOpStep::Move || !GetMetaSource(step.Path).has_value())
			{
				continue;
			}
			const bool bNew = Model.Files.contains(GetPair(step.ToPath));
			const FString& from = bNew ? step.Path : step.ToPath;
			const FString& to = bNew ? step.ToPath : step.Path;
			if (bNew != Model.Files.contains(GetPair(step.Path)) && Model.Files.contains(from)
				&& !Model.Files.contains(to))
			{
				Model.Files[to] = Model.Files.at(from);
				Model.Files.erase(from);
				if (auto theirs = Theirs.extract(from); !theirs.empty())
				{
					theirs.key() = to;
					Theirs.insert(std::move(theirs));
				}
				bAny = true;
				if (bNew)
				{
					forget(step);
				}
			}
		}
		FNames kept;
		AddTextsIn(UndoFolder, kept);
		const auto isKnownMeta = [this] (const FString& Path, const Place_D& Place)
		{
			const FString& text = Model.Files.at(Path);
			return std::ranges::any_of(Place.Metas, [&text] (const SAssetOpStep* Step)
			{
				return HashOf(text) == Step->Hash || HashOf(text) == Step->PriorHash
					|| (Step->Kind == EAssetOpStep::WriteFile && text == GetText(*Step));
			});
		};
		for (const auto& [asset, place] : places)
		{
			const FString meta = GetMetaPath(asset);
			const bool bAsset = Model.Files.contains(asset);
			if (place.Metas.empty() || bAsset == Model.Files.contains(meta))
			{
				continue;
			}
			const bool bOtherAsset = !place.Other.IsEmpty() && Model.Files.contains(place.Other);
			const bool bOtherMeta = !place.Other.IsEmpty() && Model.Files.contains(GetMetaPath(place.Other));
			if (!bAsset)
			{
				const bool bGoes = isKnownMeta(meta, place)
					&& (bOtherAsset
						? bOtherMeta && isKnownMeta(GetMetaPath(place.Other), places.at(place.Other))
						: place.bMayGo);
				if (bGoes)
				{
					if (!bHasTrash)
					{
						Alive.erase(Model.Files.at(meta));
					}
					Model.Files.erase(meta);
					InOutcome.Results[GetKey(*place.Metas.back())] = AssetStepResult_E::Skipped;
					bAny = true;
				}
				continue;
			}
			// Files at both places: one of them is the asset, and the other one is somebody's.
			const bool bIsOther = bOtherAsset && (place.bTarget ? !places.at(place.Other).bTaken : place.bTaken);
			if (bOtherMeta || bIsOther || place.bOthers || !(place.bAsset || place.bMayGo))
			{
				continue;
			}
			for (const SAssetOpStep* const step : std::views::reverse(place.Metas))
			{
				const auto text = Texts.find(step->Hash);
				if (step->Kind != EAssetOpStep::WriteFile && !step->Path.StartsWith("Local/")
					&& (text == Texts.end() || !kept.contains(text->second)))
				{
					continue;
				}
				Model.Files[meta] = step->Kind == EAssetOpStep::WriteFile ? GetText(*step) : text->second;
				bAny = true;
				if (step->Kind == EAssetOpStep::Trash)
				{
					InOutcome.Results[GetKey(*step)] = AssetStepResult_E::Skipped;
					break;
				}
				// A copy stays left: whoever takes this back leaves the file as it is, and its meta with it.
				for (const SAssetOpStep* const other : place.Metas)
				{
					if ((other == step && step->Kind == EAssetOpStep::WriteFile)
						|| (other->Kind == EAssetOpStep::Move && other->ToPath == meta))
					{
						forget(*other);
					}
				}
				break;
			}
		}
		return bAny;
	}

	void CompareResults (
		const SAssetOp& Op,
		const SAssetWriteReport& Report,
		const Rules_T::Outcome_D& Outcome,
		bool bRan)
	{
		for (size_t index = 0u; index < Op.Steps.size() && bRan; ++index)
		{
			const auto expected = Outcome.Results.find(GetKey(Op.Steps[index]));
			const AssetStepResult_E wanted =
				expected != Outcome.Results.end() ? expected->second : AssetStepResult_E::AlreadySo;
			if (Report.Results[index] != wanted)
			{
				Fail(FString::Format(
					"the report of {} says {}, and the rules {}", GetKey(Op.Steps[index]),
					static_cast<uint32>(Report.Results[index]), static_cast<uint32>(wanted)));
			}
		}
	}

	// What the rules left out and what the report names are the same files.
	void TakeReport (const SAssetWriteReport& Report, const Rules_T::Outcome_D& Outcome)
	{
		const FNames named(Report.Changed.begin(), Report.Changed.end());
		if (Outcome.bAborted
			? named.empty() || !std::ranges::includes(Outcome.Named, named, SStringLess())
			: named != Outcome.Named)
		{
			const auto list = [] (const FNames& Names)
			{
				FString text;
				for (const FString& name : Names)
				{
					text.AppendFormat("{}{}", text.IsEmpty() ? "" : ", ", name);
				}
				return text;
			};
			Fail(FString::Format(
				"the report names other files ({}) than those that the rules left alone ({})", list(named),
				list(Outcome.Named)));
		}
		Reported.insert(named.begin(), named.end());
	}

	// ---- after a round ----

	[[nodiscard]] Tree_D ReadTree () const
	{
		Tree_D tree;
		tree.Folders.insert("/Project");
		std::vector<FString> folders { "/Project" };
		while (!folders.empty())
		{
			const FString folder = std::move(folders.back());
			folders.pop_back();
			const std::filesystem::path path = folder == "/Project" ? Tree.Tree.ProjectContent() : Tree.Abs(folder);
			platform::EnumerateDirectory(path, [&] (const platform::SDirectoryEntry& Entry)
			{
				const FString entry = FString::Format("{}/{}", folder, Entry.Name);
				if (Entry.Stat.bDirectory)
				{
					tree.Folders.insert(entry);
					folders.push_back(entry);
				}
				else
				{
					tree.Files[entry] = Tree.Read(entry);
				}
				return true;
			});
		}
		return tree;
	}

	static void AddTextsIn (const std::filesystem::path& Folder, FNames& Out)
	{
		platform::EnumerateDirectory(Folder, [&] (const platform::SDirectoryEntry& Entry)
		{
			const std::filesystem::path path = Folder / Entry.Name.ToPath();
			if (Entry.Stat.bDirectory)
			{
				AddTextsIn(path, Out);
			}
			else
			{
				const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(path);
				Out.insert(FString(FStringView(reinterpret_cast<const char*>(bytes->data()), bytes->size())));
			}
			return true;
		});
	}

	void Check ()
	{
		if (!Failure.IsEmpty())
		{
			return;
		}
		const Tree_D tree = ReadTree();
		for (const auto& [path, text] : Model.Files)
		{
			const FString* held = tree.Find(path);
			if (held == nullptr || *held != text)
			{
				Fail(FString::Format(
					"'{}' should hold '{}' and holds '{}'", path, text, held != nullptr ? *held : FString("nothing")));
			}
		}
		for (const auto& [path, text] : tree.Files)
		{
			if (Model.Find(path) == nullptr)
			{
				Fail(FString::Format("'{}' should not be there and holds '{}'", path, text));
			}
		}
		if (tree.Folders != Model.Folders)
		{
			Fail("the folders are not those that the model has");
		}
		for (const auto& [path, text] : Theirs)
		{
			const FString* held = tree.Find(path);
			if (held == nullptr || *held != text)
			{
				Fail(FString::Format("what somebody wrote to '{}' since the plan is not there", path));
			}
		}
		if (Tree.JournalExists())
		{
			Fail("the journal is not empty");
		}

		// Nothing is lost: what is not in the tree is in the trash, or kept for an undo.
		FNames there;
		for (const auto& [path, text] : tree.Files)
		{
			there.insert(text);
			Alive.insert(text);
		}
		AddTextsIn(Trash, there);
		AddTextsIn(Tree.Tree.ProjectDir() / "Local" / "Assets" / "Undo", there);
		for (const FString& text : Alive)
		{
			if (!there.contains(text))
			{
				Fail(FString::Format("'{}' is lost", text));
			}
		}

		// A half of a pair that an operation left alone is one it told of.
		for (const auto& [path, text] : tree.Files)
		{
			const FString pair = GetPair(path);
			if (tree.Find(pair) == nullptr && Before.Find(path) != nullptr && Before.Find(pair) != nullptr
				&& !TheirDeletes.contains(pair) && !TheirNew.contains(path) && !UnknownMetas.contains(path)
				&& !Reported.contains(path) && !Reported.contains(pair))
			{
				Fail(FString::Format("'{}' lost its other half, and nobody says so", path));
			}
		}
		Reported.clear();
		TheirDeletes.clear();
		TheirNew.clear();
		UnknownMetas.clear();
		Before = Model;
	}

	std::mt19937 Random;
	CWriterTree Tree;
	std::filesystem::path Trash;
	bool bHasTrash = false;
	std::filesystem::path Import;
	Tree_D Model;
	Tree_D Before;   // as the operation found it
	std::map<hash::SContentHash, FString> Texts;
	Rules_T Rules;
	std::vector<History_D> Done;
	std::vector<History_D> ToRedo;
	FNames Alive;     // texts that nobody but an operation took away
	Texts_D Theirs;   // what somebody else wrote in this round, by path
	FNames TheirDeletes;
	FNames TheirNew;       // of Theirs, where no file was
	FNames UnknownMetas;   // FindMetasUnknownTo
	FNames Spoiled;        // files kept for undos that somebody has written into since
	FNames Reported;       // files that the reports of this round name
	FNames Planned;        // new paths of the plan being made
	std::vector<FString> Story;
	FString Failure;
	uint32 LastText = 0u;
	uint32 LastName = 0u;
	uint32 Round = 0u;
};


struct Totals_T
{
	std::atomic<uint32> Undone = 0u;
	std::atomic<uint32> UndoneExactly = 0u;
	std::atomic<uint32> Stale = 0u;
	std::atomic<uint32> Killed = 0u;
};
}


TEST(AssetOpRandomTest, AnySequenceOfCommandsKillsEditsAndUndosLeavesTheTreeThatTheRulesSay)
{
	uint32 first = 1u;
	uint32 count = 500u;
	uint32 rounds = 12u;
	const std::optional<FString> text = platform::GetEnvironmentValue("FRT_RANDOM_OPS");
	if (text.has_value())
	{
		std::vector<uint32> numbers;
		for (const FStringView number : text->Split(':'))
		{
			const std::optional<uint32> value = number.TryParse<uint32>();
			ASSERT_TRUE(value.has_value() && numbers.size() < 3u)
				<< "FRT_RANDOM_OPS is <count> or <first seed>:<count>[:<rounds>], not " << *text;
			numbers.push_back(*value);
		}
		first = numbers.size() > 1u ? numbers[0] : first;
		count = numbers.size() > 1u ? numbers[1] : numbers[0];
		rounds = numbers.size() > 2u ? numbers[2] : rounds;
	}

	const test::CLogCapture quiet;   // every step left as it is says so
	Totals_T totals;
	std::atomic<uint32> next = 0u;
	std::mutex mutex;
	std::vector<FString> failures;
	std::vector<std::thread> threads;
	for (uint32 thread = 0u; thread < std::clamp(std::thread::hardware_concurrency() / 2u, 1u, 16u); ++thread)
	{
		threads.emplace_back([&]
		{
			for (uint32 index = next++; index < count; index = next++)
			{
				{
					const std::lock_guard lock(mutex);
					if (failures.size() >= 3u)
					{
						return;
					}
				}
				const uint32 seed = first + index;
				Player_T player(seed);
				const FString failure = player.Play(rounds);
				totals.Undone += player.Undone;
				totals.UndoneExactly += player.UndoneExactly;
				totals.Stale += player.Stale;
				totals.Killed += player.Killed;
				const std::lock_guard lock(mutex);
				if (!failure.IsEmpty())
				{
					failures.push_back(
						FString::Format("seed {} (FRT_RANDOM_OPS={}:1:{}), {}", seed, seed, rounds, failure));
				}
				if (text.has_value() && (index + 1u) % 1000u == 0u)
				{
					std::printf("[random ops] %u seeds, %zu failed\n", index + 1u, failures.size());
					std::fflush(stdout);
				}
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	for (const FString& failure : failures)
	{
		ADD_FAILURE() << failure.CStr();
	}
	if (count >= 100u)
	{
		// The commands meet everything they are here for.
		EXPECT_GT(totals.Undone, count);
		EXPECT_GT(totals.UndoneExactly, count / 4u);
		EXPECT_GT(totals.Stale, count / 4u);
		EXPECT_GT(totals.Killed, count);
	}
	std::printf(
		"[random ops] %u seeds of %u rounds: %u undone (%u of them exactly), %u stale, %u killed\n", count, rounds,
		totals.Undone.load(), totals.UndoneExactly.load(), totals.Stale.load(), totals.Killed.load());
}
