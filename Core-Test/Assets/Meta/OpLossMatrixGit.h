#pragma once

// Git as a model, for OpLossMatrixTest.cpp: the commits of two branches, the index and the stash in memory, and commands that
// do to the files of a folder what git's do, in microseconds. OpLossMatrixGitTest.cpp plays each of them beside the real git.
// The files are small texts, each version with one of its own, so a content is its text.

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "Assets/Meta/OpWatch.h"
#include "Assets/Vcs/NoneVcsProvider.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Containers/String.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"


namespace frt::test::loss
{
// By the name that git gives a file, from the top level: what it holds.
using Files_T = std::map<FString, FString>;


struct WorkFile_T
{
	FString Text;
	platform::SFileStat Stat;
};


// What git sees of a folder: neither its own files nor those below Local, which the repository ignores. Those that it ignores by
// their name are here (IsIgnored).
struct WorkTree_T
{
	std::map<FString, WorkFile_T> Files;
	std::set<FString> Folders;
};


// What the repository's .gitignore names beside Local: the files that the engine writes a copy into, ".*.tmp".
[[nodiscard]] inline bool IsIgnored (const FString& Name)
{
	const FStringView file = Name.View().Contains('/') ? Name.View().SplitLast('/').Right : Name.View();
	return file.StartsWith('.') && file.EndsWith(".tmp");
}

[[nodiscard]] inline FString ReadText (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes.has_value()
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
		: FString();
}

inline void ReadWorkFolder (const std::filesystem::path& Folder, const FString& Name, WorkTree_T& Out)
{
	platform::EnumerateDirectory(Folder, [&] (const platform::SDirectoryEntry& Entry)
	{
		if (Name.IsEmpty() && (Entry.Name == ".git" || Entry.Name == "Local"))
		{
			return;
		}
		FString name = Name.IsEmpty() ? FString(Entry.Name) : FString::Format("{}/{}", Name, Entry.Name);
		const std::filesystem::path path = Folder / Entry.Name.ToPath();
		if (Entry.Stat.bDirectory)
		{
			ReadWorkFolder(path, name, Out);
			Out.Folders.insert(std::move(name));
			return;
		}
		// The listing may be behind a file that has just been written.
		const std::optional<platform::SFileStat> stat = platform::Stat(path);
		Out.Files.emplace(std::move(name), WorkFile_T { ReadText(path), stat.value_or(Entry.Stat) });
	});
}

[[nodiscard]] inline WorkTree_T ReadWorkTree (const std::filesystem::path& Root)
{
	WorkTree_T tree;
	ReadWorkFolder(Root, FString(), tree);
	return tree;
}

[[nodiscard]] inline Files_T GetTexts (const WorkTree_T& Tree)
{
	Files_T texts;
	for (const auto& [name, file] : Tree.Files)
	{
		texts.emplace(name, file.Text);
	}
	return texts;
}

[[nodiscard]] inline const FString* FindText (const Files_T& Files, const FString& Name)
{
	const auto found = Files.find(Name);
	return found != Files.end() ? &found->second : nullptr;
}


enum class GitCommand_E : uint8
{
	Clean,      // clean -fd
	Reset,      // reset --hard
	Checkout,   // checkout .
	Add,        // add -A
	Stash,
	StashAll,      // stash -u
	StashStaged,   // stash --staged
	Switch,        // to the other branch
	SwitchBack,
	Pop   // stash pop
};


struct Stash_T
{
	Files_T Head;
	Files_T Index;
	Files_T Work;   // what git knows of, as it was in the folder
	Files_T Untracked;
	int64 Time = 0;   // of the commit, in seconds
};


/**
 * The repository. Every command says whether git would end well. A file that a command writes is a new file under its name, and
 * one whose time and size are those that the index has is left alone, as git does it.
 */
class ModelGit_T
{
public:
	explicit ModelGit_T (std::filesystem::path InRoot)
		: Root(std::move(InRoot))
	{}

	// The folder has Work by now. InHead is checked out and committed, InOther is the other branch.
	void Begin (Files_T InHead, Files_T InOther, const Files_T& InIndex)
	{
		Branches[0] = std::move(InHead);
		Branches[1] = std::move(InOther);
		Branch = 0u;
		Stashes.clear();
		SetIndex(InIndex);
	}

	bool Run (GitCommand_E Command)
	{
		// Which file has which text, once for a command.
		Work = ReadWorkTree(Root);
		std::erase_if(Work.Files, [] (const auto& File) { return IsIgnored(File.first); });
		switch (Command)
		{
			case GitCommand_E::Clean: return Clean();
			case GitCommand_E::Reset: return Reset();
			case GitCommand_E::Checkout: return Checkout();
			case GitCommand_E::Add: return Add();
			case GitCommand_E::Stash: return Stash(false);
			case GitCommand_E::StashAll: return Stash(true);
			case GitCommand_E::StashStaged: return StashStaged();
			case GitCommand_E::Switch: return Switch(1u);
			case GitCommand_E::SwitchBack: return Switch(0u);
			case GitCommand_E::Pop: return Pop();
		}
		return false;
	}

	[[nodiscard]] const Files_T& GetHead () const { return Branches[Branch]; }
	[[nodiscard]] const Files_T& GetBranch (uint32 Which) const { return Branches[Which]; }
	[[nodiscard]] uint32 GetBranchIndex () const { return Branch; }
	[[nodiscard]] const std::filesystem::path& GetRoot () const { return Root; }

	[[nodiscard]] Files_T GetIndex () const
	{
		Files_T texts;
		for (const auto& [name, entry] : Index)
		{
			texts.emplace(name, entry.Text);
		}
		return texts;
	}

	[[nodiscard]] assets::EVcsState GetState (const FString& Name) const
	{
		using enum assets::EVcsState;
		const auto entry = Index.find(Name);
		const FString* const head = FindText(GetHead(), Name);
		const bool bThere = platform::Stat(GetPath(Name)).has_value();
		if (entry == Index.end())
		{
			return head != nullptr && !bThere ? Deleted : Untracked;
		}
		if (!bThere)
		{
			return Deleted;
		}
		if (head == nullptr)
		{
			return Added;
		}
		return *head == entry->second.Text && ReadText(GetPath(Name)) == entry->second.Text ? Clean : Modified;
	}

	[[nodiscard]] std::filesystem::path GetPath (const FString& Name) const { return Root / Name.ToPath(); }

	// Of an absolute path.
	[[nodiscard]] FString GetName (const FString& Path) const
	{
		return FString::FromPath(Path.ToPath().lexically_relative(Root), EPathStyle::Generic);
	}

	[[nodiscard]] static int64 GetNow ()
	{
		return std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()).time_since_epoch().count();
	}

	std::vector<Stash_T> Stashes;   // the newest first

private:
	struct Entry_T
	{
		FString Text;
		int64 Time = 0;   // of the file that git had seen with it
	};


	void SetIndex (const Files_T& Files)
	{
		Work = ReadWorkTree(Root);
		Index.clear();
		for (const auto& [name, text] : Files)
		{
			Index.emplace(name, Entry_T { text });
		}
		Refresh();
	}

	[[nodiscard]] const WorkFile_T* FindWork (const FString& Name) const
	{
		const auto found = Work.Files.find(Name);
		return found != Work.Files.end() ? &found->second : nullptr;
	}

	// What `git status` does to the index: a file with the text that it has is known by its time from then on.
	void Refresh ()
	{
		for (auto& [name, entry] : Index)
		{
			if (const WorkFile_T* const file = FindWork(name); file != nullptr && file->Text == entry.Text)
			{
				entry.Time = file->Stat.LastWriteTime;
			}
		}
	}

	[[nodiscard]] bool IsAsKnown (const FString& Name, const Entry_T& Entry) const
	{
		const WorkFile_T* const file = FindWork(Name);
		return file != nullptr && file->Stat.LastWriteTime == Entry.Time && file->Text.Len() == Entry.Text.Len();
	}

	void Write (const FString& Name, const FString& Text)
	{
		const std::filesystem::path path = GetPath(Name);
		platform::RemoveFile(path);
		platform::WriteFileBytes(path, Text.View().AsBytes());
		const std::optional<platform::SFileStat> stat = platform::Stat(path);
		Work.Files.insert_or_assign(Name, WorkFile_T { Text, stat.value_or(platform::SFileStat()) });
	}

	// With the folders that are empty then, also where the file was gone already.
	void Remove (const FString& Name)
	{
		Work.Files.erase(Name);
		const std::filesystem::path path = GetPath(Name);
		platform::RemoveFile(path);
		for (std::filesystem::path folder = path.parent_path(); folder != Root; folder = folder.parent_path())
		{
			std::error_code ec;
			if (!std::filesystem::remove(folder, ec))
			{
				return;
			}
		}
	}

	void WriteEntry (const FString& Name, const FString& Text)
	{
		Write(Name, Text);
		Index.insert_or_assign(Name, Entry_T { Text, Work.Files.at(Name).Stat.LastWriteTime });
	}

	bool Clean ()
	{
		std::vector<FString> gone;
		for (const auto& [name, file] : Work.Files)
		{
			if (!Index.contains(name))
			{
				gone.push_back(name);
			}
		}
		for (const FString& name : gone)
		{
			platform::RemoveFile(GetPath(name));
			Work.Files.erase(name);
		}
		// A folder in which git knows a file stays, also when that is gone. The inner ones come later in the set.
		for (auto folder = Work.Folders.rbegin(); folder != Work.Folders.rend(); ++folder)
		{
			const FString prefix = *folder + "/";
			const auto known = Index.lower_bound(prefix);
			if (known == Index.end() || !known->first.StartsWith(prefix))
			{
				std::error_code ec;
				std::filesystem::remove(GetPath(*folder), ec);
			}
		}
		return true;
	}

	bool Reset ()
	{
		const Files_T& head = GetHead();
		std::vector<FString> gone;
		for (const auto& [name, entry] : Index)
		{
			if (!head.contains(name))
			{
				gone.push_back(name);
			}
		}
		for (const FString& name : gone)
		{
			Remove(name);
			Index.erase(name);
		}
		for (const auto& [name, text] : head)
		{
			const auto entry = Index.find(name);
			if (entry == Index.end() || entry->second.Text != text || !IsAsKnown(name, entry->second))
			{
				WriteEntry(name, text);
			}
		}
		return true;
	}

	bool Checkout ()
	{
		std::vector<std::pair<FString, FString>> written;
		for (const auto& [name, entry] : Index)
		{
			if (!IsAsKnown(name, entry))
			{
				written.emplace_back(name, entry.Text);
			}
		}
		for (const auto& [name, text] : written)
		{
			WriteEntry(name, text);
		}
		return true;
	}

	bool Add ()
	{
		Index.clear();
		for (const auto& [name, file] : Work.Files)
		{
			Index.emplace(name, Entry_T { file.Text, file.Stat.LastWriteTime });
		}
		return true;
	}

	// What a stash has of the files that git knows. One that is gone is gone there too, but for a file that was only told of: git
	// compares the folder with the last commit, finds it in neither, and leaves what the index has.
	[[nodiscard]] Files_T GetKnownWork () const
	{
		Files_T known;
		for (const auto& [name, entry] : Index)
		{
			const WorkFile_T* const file = FindWork(name);
			if (file != nullptr || !GetHead().contains(name))
			{
				known.emplace(name, file != nullptr ? file->Text : entry.Text);
			}
		}
		return known;
	}

	bool Stash (bool bUntracked)
	{
		Refresh();
		Stash_T entry { GetHead(), GetIndex(), GetKnownWork() };
		for (const auto& [name, file] : Work.Files)
		{
			if (bUntracked && !Index.contains(name))
			{
				entry.Untracked.emplace(name, file.Text);
			}
		}
		if (entry.Index == entry.Head && entry.Work == entry.Index && entry.Untracked.empty())
		{
			return true;   // "No local changes to save"
		}
		entry.Time = GetNow();
		Stashes.insert(Stashes.begin(), std::move(entry));
		if (bUntracked)
		{
			(void)Clean();
		}
		return Reset();
	}

	// What is in the index goes; the files get it taken away as by a patch, all of them or none.
	bool StashStaged ()
	{
		Refresh();
		const Files_T& head = GetHead();
		Stash_T entry { head, GetIndex(), GetIndex() };
		if (entry.Index == head)
		{
			return entry.Index == GetKnownWork();   // "No local changes to save", or "No staged changes"
		}
		entry.Time = GetNow();
		const Files_T index = entry.Index;
		Stashes.insert(Stashes.begin(), std::move(entry));
		std::vector<std::pair<FString, const FString*>> changes;   // to what
		const auto add = [&] (const FString& Name)
		{
			const FString* const staged = FindText(index, Name);
			const FString* const old = FindText(head, Name);
			if ((staged != nullptr) == (old != nullptr) && (staged == nullptr || *staged == *old))
			{
				return true;
			}
			changes.emplace_back(Name, old);
			const WorkFile_T* const file = FindWork(Name);
			return staged != nullptr ? file != nullptr && file->Text == *staged : file == nullptr;
		};
		bool bFits = true;
		for (const auto& [name, text] : index)
		{
			bFits = add(name) && bFits;
		}
		for (const auto& [name, text] : head)
		{
			bFits = (index.contains(name) || add(name)) && bFits;
		}
		if (!bFits)
		{
			return false;   // "Cannot remove worktree changes": the entry stays, the index and the files too
		}
		for (const auto& [name, old] : changes)
		{
			old != nullptr ? Write(name, *old) : Remove(name);
		}
		Index.clear();
		for (const auto& [name, text] : head)
		{
			Index.emplace(name, Entry_T { text });
		}
		Refresh();
		return true;
	}

	// Of a file that a command is about to replace or to take away: whether nothing of a person's would be lost.
	[[nodiscard]] bool IsUnchanged (const FString& Name, const Entry_T& Entry) const
	{
		const WorkFile_T* const file = FindWork(Name);
		return file == nullptr || file->Text == Entry.Text;
	}

	// The files from one tree to another one. False, with nothing done, where a change of a person's is in the way.
	bool Change (const Files_T& From, const Files_T& To, bool bKeepsIndex)
	{
		Refresh();
		std::vector<std::pair<FString, const FString*>> changes;
		std::set<FString> names;
		for (const Files_T* const files : { &From, &To })
		{
			for (const auto& [name, text] : *files)
			{
				names.insert(name);
			}
		}
		for (const FString& name : names)
		{
			const FString* const from = FindText(From, name);
			const FString* const to = FindText(To, name);
			if ((from != nullptr) == (to != nullptr) && (from == nullptr || *from == *to))
			{
				continue;
			}
			const auto entry = Index.find(name);
			if (entry == Index.end())
			{
				if (to == nullptr)
				{
					continue;
				}
				if (from != nullptr || FindWork(name) != nullptr)
				{
					return false;
				}
			}
			else if (to != nullptr && entry->second.Text == *to)
			{
				continue;
			}
			else if (from == nullptr || entry->second.Text != *from || !IsUnchanged(name, entry->second))
			{
				return false;
			}
			changes.emplace_back(name, to);
		}
		const std::map<FString, Entry_T> before = Index;
		for (const auto& [name, to] : changes)
		{
			if (to != nullptr)
			{
				WriteEntry(name, *to);
			}
			else
			{
				Remove(name);
				Index.erase(name);
			}
			if (const auto known = before.find(name); bKeepsIndex && known != before.end())
			{
				Index.insert_or_assign(name, known->second);
			}
		}
		return true;
	}

	bool Switch (uint32 To)
	{
		if (To == Branch || !Change(GetHead(), Branches[To], false))
		{
			return To == Branch;
		}
		Branch = To;
		return true;
	}

	bool Pop ()
	{
		if (Stashes.empty())
		{
			return false;
		}
		const Stash_T entry = Stashes.front();
		// A file that is new stays in the index, a change of one that git knows does not.
		const bool bKnown = Change(entry.Head, entry.Work, true);
		bool bWhole = bKnown;
		for (const auto& [name, text] : entry.Untracked)
		{
			if (FindWork(name) != nullptr)
			{
				bWhole = false;   // "already exists, no checkout", and on with the next one
			}
			else
			{
				Write(name, text);
			}
		}
		if (bWhole)
		{
			Stashes.erase(Stashes.begin());
		}
		return bWhole;
	}

	std::filesystem::path Root;
	Files_T Branches[2];
	uint32 Branch = 0u;
	std::map<FString, Entry_T> Index;
	WorkTree_T Work;   // while a command runs
};


/**
 * A mount's provider over the model. A test plays commands beside an operation: OnLook is called at every look of the writer,
 * OnFile right before a file moves or is deleted, when the writer has looked already.
 */
class ModelProvider_T final : public assets::IVcsProvider
{
public:
	ModelProvider_T (ModelGit_T& InGit, std::filesystem::path InBin)
		: Git(InGit)
		, Bin(std::move(InBin))
	{}

	virtual bool Detect (const FString&) override { return true; }
	virtual bool IsBusy () const override { return Activity != assets::VcsActivity_E::Quiet; }
	virtual assets::SVcsResult CheckOut (std::span<const FString>) override { return {}; }
	virtual assets::SVcsResult Add (std::span<const FString>) override { return {}; }

	virtual assets::SVcsResult GetCommittedFacts (std::span<const FString> Files, std::vector<bool>& Out) override
	{
		Out.clear();
		for (const FString& file : Files)
		{
			Out.push_back(Git.GetHead().contains(Git.GetName(file)));
		}
		return {};
	}

	virtual assets::SVcsResult StatusOf (std::span<const FString> Files, std::vector<assets::SVcsStatus>& Out) override
	{
		Out.clear();
		for (const FString& file : Files)
		{
			Out.push_back({ Git.GetState(Git.GetName(file)) });
		}
		return {};
	}

	virtual assets::SVcsResult GetStaged (std::vector<FString>&) override { return {}; }
	virtual FStringView GetName () const override { return "Git"; }

	virtual assets::SVcsResult Move (std::span<const assets::SVcsMove> Moves) override { return Plain.Move(Moves); }

	// Into a folder of the test's, never the Recycle Bin.
	virtual assets::SVcsResult Delete (std::span<const FString> Files) override
	{
		for (const FString& file : Files)
		{
			const std::filesystem::path to = Bin / FString::Format("{}", ++Binned).ToPath();
			if (platform::Stat(file.ToPath()).has_value() && !platform::MoveFileNoReplace(file.ToPath(), to))
			{
				return { assets::EVcsError::Failed, "the test's bin does not take it" };
			}
		}
		return {};
	}

	virtual assets::SVcsResult MoveWatched (std::span<const assets::SVcsMove> Moves, assets::VcsWatch_I& Watch) override
	{
		Between_T between(*this, Watch);
		return Plain.MoveWatched(Moves, between);
	}

	virtual assets::SVcsResult DeleteWatched (std::span<const FString> Files, assets::VcsWatch_I& Watch) override
	{
		Between_T between(*this, Watch);
		for (size_t file = 0u; file < Files.size(); ++file)
		{
			if (!between.BeforeFile(file))
			{
				return { assets::EVcsError::Busy, FString() };
			}
			if (assets::SVcsResult result = Delete(Files.subspan(file, 1u)); result.Error != assets::EVcsError::None)
			{
				return result;
			}
			between.AfterFile(file);
		}
		return {};
	}

	// At rest a command is long over, so nobody waits for more of that.
	virtual assets::VcsLook_D Look () const override
	{
		if (OnLook)
		{
			OnLook();
		}
		constexpr uint32 kLongAgoMs = 3600u * 1000u;
		return { Activity, Stamp, Activity == assets::VcsActivity_E::Quiet ? kLongAgoMs : 0u };
	}

	virtual uint32 GetPatienceMs () const override { return PatienceMs; }

	virtual FString FindLockFile () const override
	{
		return Activity == assets::VcsActivity_E::Locked
			? FString::FromPath(Git.GetRoot() / ".git" / "index.lock")
			: FString();
	}

	// As CGitVcsProvider::FindInStashes: what git did not know is in a tree of its own, and of what it knew only a file that
	// differs from the commit counts. One that has another name still, only with the bytes that it has there.
	virtual assets::SVcsResult FindPutAway (
		std::span<const assets::VcsMissing_D> Files,
		std::chrono::system_clock::time_point Since,
		std::vector<bool>& Out,
		const std::function<bool()>& ShouldStop) override
	{
		Out.assign(Files.size(), false);
		const int64 since = std::chrono::floor<std::chrono::seconds>(Since).time_since_epoch().count();
		for (size_t file = 0u; file < Files.size(); ++file)
		{
			const FString name = Git.GetName(Files[file].File);
			auto counts = [&, text = std::optional<FString>()] (const FString* Text) mutable
			{
				if (Text == nullptr || Files[file].LastName.IsEmpty())
				{
					return Text != nullptr;
				}
				text = text.has_value() ? std::move(text) : ReadText(Files[file].LastName.ToPath());
				return *text == *Text;
			};
			for (const Stash_T& stash : Git.Stashes)
			{
				const FString* const known = FindText(stash.Work, name);
				const FString* const before = FindText(stash.Head, name);
				const bool bChanged = known != nullptr && (before == nullptr || *before != *known);
				Out[file] = Out[file]
					|| (stash.Time >= since
						&& (counts(FindText(stash.Untracked, name))
							|| (!Files[file].bNew && counts(bChanged ? known : nullptr))));
			}
		}
		if (ShouldStop && ShouldStop())
		{
			Out.assign(Files.size(), false);
			return { assets::EVcsError::Failed, "nobody waits for the answer any more" };
		}
		return {};
	}

	// A command: `clean` writes nothing of its own, and nobody can see it.
	bool Run (GitCommand_E Command)
	{
		Stamp += Command != GitCommand_E::Clean ? 1u : 0u;
		return Git.Run(Command);
	}

	ModelGit_T& Git;
	std::filesystem::path Bin;
	uint32 Binned = 0u;
	std::function<void()> OnLook;
	std::function<void()> OnFile;
	assets::VcsActivity_E Activity = assets::VcsActivity_E::Quiet;
	uint64 Stamp = 1u;
	uint32 PatienceMs = 30000u;

private:
	class Between_T final : public assets::VcsWatch_I
	{
	public:
		Between_T (ModelProvider_T& InOwner, assets::VcsWatch_I& InWatch)
			: Owner(InOwner)
			, Watch(InWatch)
		{}

		virtual bool BeforeFile (size_t File) override
		{
			const bool bGoes = Watch.BeforeFile(File);
			if (bGoes && Owner.OnFile)
			{
				Owner.OnFile();
			}
			return bGoes;
		}

		virtual void AfterFile (size_t File) override { Watch.AfterFile(File); }
		virtual assets::VcsFailure_E OnFailure (size_t File) override { return Watch.OnFailure(File); }
		virtual void AfterBack (size_t File) override { Watch.AfterBack(File); }

	private:
		ModelProvider_T& Owner;
		assets::VcsWatch_I& Watch;
	};


	assets::CNoneVcsProvider Plain;
};
}
