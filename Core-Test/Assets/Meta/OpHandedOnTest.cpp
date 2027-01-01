// What an operation that was interrupted, retried or abandoned throws away: nothing that a person had (OpUndo.h). First one
// order of events a test, then all of them: whatever git does to the tree between the end of a process and the word of a
// person, each file's bytes are somewhere at the end, and each asset has its meta.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "AssetWriterTestUtils.h"
#include "FileCommandsTestUtils.h"
#include "Log/LogCapture.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Meta/OpSummary.h"
#include "Assets/Meta/OpUndo.h"
#include "Assets/Meta/ProblemList.h"
#include "Assets/MountPaths.h"
#include "Assets/RecordFrames.h"
#include "Assets/Vcs/NoneVcsProvider.h"
#include "Containers/String.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"

using namespace frt;
using namespace frt::assets;
using frt::test::meta::CopyStep;
using frt::test::meta::CWriterTree;
using frt::test::meta::FileStep;
using frt::test::meta::HashOf;
using frt::test::meta::MakeMetaText;
using frt::test::meta::MakeOp;
using frt::test::meta::PathStep;
using frt::test::meta::RewriteStep;
using frt::test::meta::WriteStep;


namespace
{
constexpr uint32 kAssets = 2u;
constexpr FStringLiteral kAlias = "; колишня назва";   // what a rename adds to a meta
constexpr FStringLiteral kOnly = "єдина";

// The path of each file below Root, and what it holds.
std::map<std::filesystem::path, FString> ReadAll (const std::filesystem::path& Root)
{
	std::map<std::filesystem::path, FString> files;
	std::error_code ec;
	for (const auto& entry : std::filesystem::recursive_directory_iterator(Root, ec))
	{
		if (!entry.is_directory(ec))
		{
			files.emplace(entry.path(), platform::ReadFileText(entry.path()).value_or(FString()));
		}
	}
	return files;
}

// Whether git leaves the file alone, as the .gitignore of every project tells it to: the engine's own while it writes.
bool IsTemporary (const std::filesystem::path& File)
{
	const FString name = FString::FromPath(File.filename());
	return name.StartsWith('.') && name.EndsWith(".tmp");
}


/**
 * The files of a folder in a repository of git's, as far as an operation meets it: what the last commit has, and what a stash
 * has. A test runs the commands, always between two processes of the writer. Nothing goes to the Recycle Bin: a folder of the
 * test's own stands in for it.
 */
class Repository_T final : public IVcsProvider
{
public:
	virtual bool Detect (const FString&) override { return true; }
	virtual bool IsBusy () const override { return false; }
	virtual SVcsResult CheckOut (std::span<const FString>) override { return {}; }
	virtual SVcsResult Add (std::span<const FString>) override { return {}; }
	virtual SVcsResult GetCommittedFacts (std::span<const FString>, std::vector<bool>&) override { return {}; }
	virtual SVcsResult GetStaged (std::vector<FString>&) override { return {}; }
	virtual FStringView GetName () const override { return "Git"; }

	virtual SVcsResult StatusOf (std::span<const FString> Files, std::vector<SVcsStatus>& Out) override
	{
		Out.clear();
		for (const FString& file : Files)
		{
			const auto committed = Committed.find(file.ToPath());
			const bool bAsCommitted = committed != Committed.end() && ReadText(committed->first) == committed->second;
			Out.push_back({
				committed == Committed.end() ? EVcsState::Untracked
					: bAsCommitted ? EVcsState::Clean
					: EVcsState::Modified
			});
		}
		return {};
	}

	virtual SVcsResult Move (std::span<const SVcsMove> Moves) override { return Plain.Move(Moves); }

	virtual SVcsResult MoveWatched (std::span<const SVcsMove> Moves, VcsWatch_I& Watch) override
	{
		return Plain.MoveWatched(Moves, Watch);
	}

	virtual SVcsResult Delete (std::span<const FString> Files) override
	{
		if (DeletesBefore != 0u && --DeletesBefore == 0u)
		{
			Command();
		}
		for (const FString& file : Files)
		{
			if (bBinRefuses)
			{
				return { EVcsError::Failed, FString::Format("the test's bin does not take '{}'", file) };
			}
			const std::filesystem::path place = Bin / FString::Format("{}", Binned++).ToPath();
			if (platform::Stat(file.ToPath()).has_value() && !platform::MoveFileNoReplace(file.ToPath(), place))
			{
				return { EVcsError::Failed, "it cannot be moved" };
			}
		}
		return {};
	}

	virtual SVcsResult DeleteWatched (std::span<const FString> Files, VcsWatch_I& Watch) override
	{
		for (size_t file = 0u; file < Files.size(); ++file)
		{
			if (!Watch.BeforeFile(file))
			{
				return { EVcsError::Busy, FString() };
			}
			if (SVcsResult result = Delete(Files.subspan(file, 1u)); result.Error != EVcsError::None)
			{
				return result;
			}
			Watch.AfterFile(file);
		}
		return {};
	}

	virtual VcsLook_D Look () const override
	{
		if (LooksBefore != 0u && --LooksBefore == 0u)
		{
			Command();
		}
		return { Activity, Stamp, 3'600'000u };
	}

	virtual uint32 GetPatienceMs () const override { return 60u; }

	virtual SVcsResult FindPutAway (
		std::span<const VcsMissing_D> Files,
		std::chrono::system_clock::time_point,
		std::vector<bool>& Out,
		const std::function<bool()>&) override
	{
		Out.clear();
		for (const VcsMissing_D& file : Files)
		{
			const auto stashed = Stash.find(file.File.ToPath());
			Out.push_back(
				stashed != Stash.end()
				&& (file.LastName.IsEmpty() || ReadText(file.LastName.ToPath()) == stashed->second));
		}
		return {};
	}

	// ---- Commands ----

	void Commit ()
	{
		Committed = ReadAll(Root);
		++Stamp;
	}

	void Clean ()
	{
		for (const auto& [path, text] : ReadAll(Root))
		{
			if (!Committed.contains(path) && !IsTemporary(path))
			{
				EXPECT_TRUE(platform::RemoveFile(path));
			}
		}
		RemoveEmptyFolders();   // and it writes nothing of its own
	}

	void Reset ()
	{
		for (const auto& [path, text] : Committed)
		{
			EXPECT_TRUE(platform::MakeFolder(path.parent_path()));
			platform::RemoveFile(path);
			EXPECT_TRUE(platform::WriteFileText(path, text));
		}
		++Stamp;
	}

	void StashAll ()
	{
		const std::map<std::filesystem::path, FString> tree = ReadAll(Root);
		for (const auto& [path, text] : tree)
		{
			const auto committed = Committed.find(path);
			if ((committed == Committed.end() || committed->second != text) && !IsTemporary(path))
			{
				Stash.emplace(path, text);
			}
		}
		for (const auto& [path, text] : Committed)
		{
			if (!tree.contains(path))
			{
				StashedDeletions.insert(path);
			}
		}
		Reset();
		Clean();
	}

	[[nodiscard]] bool HasStash () const { return !Stash.empty() || !StashedDeletions.empty(); }

	// False with nothing changed, as git does it: a file is in the way.
	[[nodiscard]] bool Pop ()
	{
		for (const auto& [path, text] : Stash)
		{
			const auto committed = Committed.find(path);
			const bool bAsCommitted = committed != Committed.end() && ReadText(path) == committed->second;
			if (platform::Stat(path).has_value() && !bAsCommitted)
			{
				return false;
			}
		}
		for (const auto& [path, text] : Stash)
		{
			EXPECT_TRUE(platform::MakeFolder(path.parent_path()));
			platform::RemoveFile(path);
			EXPECT_TRUE(platform::WriteFileText(path, text));
		}
		for (const std::filesystem::path& path : StashedDeletions)
		{
			platform::RemoveFile(path);
		}
		RemoveEmptyFolders();
		Stash.clear();
		StashedDeletions.clear();
		++Stamp;
		return true;
	}

	void Forget ()
	{
		Committed.clear();
		Stash.clear();
		StashedDeletions.clear();
		bBinRefuses = false;
		Activity = VcsActivity_E::Quiet;
		LooksBefore = 0u;
		DeletesBefore = 0u;
	}

	[[nodiscard]] static FString ReadText (const std::filesystem::path& Path)
	{
		return platform::ReadFileText(Path).value_or(FString());
	}

	std::filesystem::path Root;   // of the files
	std::filesystem::path Bin;
	std::map<std::filesystem::path, FString> Committed;
	std::map<std::filesystem::path, FString> Stash;
	std::set<std::filesystem::path> StashedDeletions;
	bool bBinRefuses = false;
	VcsActivity_E Activity = VcsActivity_E::Quiet;
	std::function<void()> Command;     // beside a writer that is at work
	mutable uint32 LooksBefore = 0u;   // the look at which it comes, counted from 1; 0: none does, or it has come
	uint32 DeletesBefore = 0u;         // the same for a file that is about to go to the Bin, later than any look

private:
	void RemoveEmptyFolders () const
	{
		std::vector<std::filesystem::path> folders;
		std::error_code ec;
		for (const auto& entry : std::filesystem::recursive_directory_iterator(Root, ec))
		{
			if (entry.is_directory(ec))
			{
				folders.push_back(entry.path());
			}
		}
		for (size_t index = folders.size(); index-- > 0u;)
		{
			(void)platform::RemoveEmptyFolder(folders[index]);
		}
	}

	CNoneVcsProvider Plain;
	uint64 Stamp = 1u;
	uint32 Binned = 0u;
};


// kAssets pictures with their metas in /Project/Rock, a writer over the repository, and the ways in which an operation of it
// ends.
class OpHandedOnTest_T : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		// The names of the parameterised ones have a '/' in them.
		static uint32 gCount = 0u;
		Tree = std::make_unique<CWriterTree>(FString::Format("Передане {}", ++gCount));
		Git.Root = Tree->Tree.ProjectContent();
		Git.Bin = Tree->Tree.Root / "Кошик";
		ASSERT_TRUE(platform::MakeFolder(Git.Bin));
		SetBack();
	}

	// Nothing but the files as they are before the operation, and a new process.
	void SetBack ()
	{
		Tree->Writer.reset();
		for (const std::filesystem::path& folder : { Git.Root, Git.Bin, Tree->Tree.ProjectDir() / "Local" })
		{
			FString error;
			ASSERT_TRUE(platform::RemoveTree(folder, &error)) << error.CStr();
		}
		ASSERT_TRUE(platform::MakeFolder(Git.Root) && platform::MakeFolder(Git.Bin));
		ASSERT_TRUE(platform::MakeFolder(Tree->Abs("/Project/Rock")));
		Git.Forget();
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			Tree->Write(GetFile("Rock", asset), GetPicture(asset));
			Tree->Write(GetMeta("Rock", asset), GetSettings(asset));
		}
		Restart();
	}

	void Restart () { Tree->Writer = Tree->MakeWriter(true, &Git); }

	[[nodiscard]] static FString GetFile (FStringView Folder, uint32 Asset)
	{
		return FString::Format("/Project/{}/{}.png", Folder, Asset);
	}

	[[nodiscard]] static FString GetMeta (FStringView Folder, uint32 Asset) { return GetFile(Folder, Asset) + ".meta"; }
	[[nodiscard]] static FString GetPicture (uint32 Asset) { return FString::Format("картинка {}", Asset); }
	[[nodiscard]] static FString GetSettings (uint32 Asset) { return FString::Format("guid: {}; мітка", Asset); }
	[[nodiscard]] static FString GetOldPicture (uint32 Asset) { return FString::Format("старша {}", Asset); }
	[[nodiscard]] static FString GetOldSettings (uint32 Asset) { return FString::Format("guid: {}", Asset); }

	[[nodiscard]] static SAssetOp MakeDeletion ()
	{
		std::vector<SAssetOpStep> steps;
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			steps.push_back(FileStep(EAssetOpStep::Trash, GetFile("Rock", asset), GetPicture(asset)));
			steps.push_back(FileStep(EAssetOpStep::Trash, GetMeta("Rock", asset), GetSettings(asset)));
		}
		steps.push_back(PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Rock"));
		return MakeOp(std::move(steps));
	}

	// Into /Project/RockX; the metas remember the old path.
	[[nodiscard]] static SAssetOp MakeRename ()
	{
		std::vector<SAssetOpStep> steps { PathStep(EAssetOpStep::MakeFolder, "/Project/RockX") };
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			steps.push_back(
				FileStep(EAssetOpStep::Move, GetFile("Rock", asset), GetPicture(asset), GetFile("RockX", asset)));
			steps.push_back(
				FileStep(EAssetOpStep::Move, GetMeta("Rock", asset), GetSettings(asset), GetMeta("RockX", asset)));
		}
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			steps.push_back(RewriteStep(
				GetMeta("RockX", asset), FString::Format("{}{}", GetSettings(asset), FStringView(kAlias)),
				GetSettings(asset)));
		}
		steps.push_back(PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Rock"));
		return MakeOp(std::move(steps));
	}

	static constexpr uint32 kFirstCopy = 1u + kAssets;   // of MakeDuplicates: behind the folder and the metas

	// Into /Project/RockX as well, whose metas have an identity of their own.
	[[nodiscard]] static SAssetOp MakeDuplicates ()
	{
		std::vector<SAssetOpStep> steps { PathStep(EAssetOpStep::MakeFolder, "/Project/RockX") };
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			steps.push_back(CopyStep(GetFile("Rock", asset), GetFile("RockX", asset), GetPicture(asset)));
			steps.push_back(WriteStep(GetMeta("RockX", asset), FString::Format("guid: нова {}", asset)));
		}
		return MakeOp(std::move(steps));
	}

	[[nodiscard]] std::filesystem::path GetFolder (const SAssetOp& Op) const
	{
		return GetUndoFolder(Tree->Tree.ProjectDir(), Op.Id);
	}

	// An older state of each file is in the last commit, and what it holds now nobody has committed.
	void CommitOlder ()
	{
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			Tree->Write(GetFile("Rock", asset), GetOldPicture(asset));
			Tree->Write(GetMeta("Rock", asset), GetOldSettings(asset));
		}
		Git.Commit();
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			platform::RemoveFile(Tree->Abs(GetFile("Rock", asset)));
			platform::RemoveFile(Tree->Abs(GetMeta("Rock", asset)));
			Tree->Write(GetFile("Rock", asset), GetPicture(asset));
			Tree->Write(GetMeta("Rock", asset), GetSettings(asset));
		}
	}

	// The process of Op ends before its step Step, counted as the journal has them.
	void EndBefore (const SAssetOp& Op, uint32 Step)
	{
		FString why;
		ASSERT_TRUE(KeepForUndo(Op, Tree->Mounts, GetFolder(Op), why)) << why.CStr();
		Tree->Writer->SetStopAfterStepForTest(Step);
		SAssetWriteReport report;
		(void)Tree->Writer->Run(Op, report);
		Restart();
	}

	// The process of Op ends in its step Step, a copy: half of the file is in the temporary one, or, with bWhole, all of it.
	void EndInCopy (const SAssetOp& Op, uint32 Step, bool bWhole)
	{
		FString why;
		ASSERT_TRUE(KeepForUndo(Op, Tree->Mounts, GetFolder(Op), why)) << why.CStr();
		Tree->Writer->SetStopInCopyForTest(Step, {}, bWhole);
		SAssetWriteReport report;
		(void)Tree->Writer->Run(Op, report);
		ASSERT_TRUE(report.bLeftUnfinished);
		ASSERT_TRUE(HasTemporary());
		Restart();
	}

	[[nodiscard]] bool HasTemporary () const
	{
		return std::ranges::any_of(ReadAll(Git.Root), [] (const auto& File) { return IsTemporary(File.first); });
	}

	// Op as a whole, and the operation that takes it back.
	[[nodiscard]] SAssetOp RunAndInvert (const SAssetOp& Op)
	{
		FString why;
		EXPECT_TRUE(KeepForUndo(Op, Tree->Mounts, GetFolder(Op), why)) << why.CStr();
		const SAssetCommandResult ran = RunAssetOp(*Tree->Writer, Op, true);
		EXPECT_TRUE(ran.IsOk());
		std::optional<SAssetOp> inverse = MakeInverseOp(Op, ran.Report, GetFolder(Op), why);
		EXPECT_TRUE(inverse.has_value()) << why.CStr();
		return std::move(inverse).value_or(SAssetOp());
	}

	// As the editor does it: what the journal holds, then the folders that nobody needs any more. False: a person is asked.
	bool Start ()
	{
		Restart();
		SAssetWriteReport started;
		const bool bOver = Tree->Writer->FinishByItself(started, &Error);
		EmptyUndoFolders(Tree->Tree.ProjectDir(), Tree->Writer->GetUnfinished());
		return bOver;
	}

	bool Retry () { return Tree->Writer->RollForward(Report, &Error); }

	bool Abandon ()
	{
		SOpJournalEntry left;
		return Tree->Writer->Abandon(left, Report, &Error);
	}

	// Of whoever has nothing to go on with.
	void CloseEditor () const { EmptyUndoFolders(Tree->Tree.ProjectDir(), Tree->Writer->GetUnfinished()); }

	// Every text that is in the tree, a commit, a stash, the Bin or a folder that is kept for an undo.
	[[nodiscard]] std::vector<FString> FindTexts () const
	{
		std::vector<FString> texts;
		for (const std::map<std::filesystem::path, FString>& files : {
			ReadAll(Git.Root), ReadAll(Git.Bin), Git.Committed, Git.Stash,
			ReadAll(Tree->Tree.ProjectDir() / "Local/Assets/Undo")
		})
		{
			for (const auto& [path, text] : files)
			{
				texts.push_back(text);
			}
		}
		return texts;
	}

	[[nodiscard]] bool IsInBin (FStringView Text) const
	{
		return std::ranges::any_of(ReadAll(Git.Bin), [&] (const auto& File) { return File.second == Text; });
	}

	// The files of the tree that stand without the other half of their asset, by their paths.
	[[nodiscard]] std::set<FString> FindApart () const
	{
		std::set<FString> apart;
		for (const auto& [path, text] : ReadAll(Git.Root))
		{
			const FString name = FString::FromPath(path.lexically_relative(Git.Root), EPathStyle::Generic);
			const std::optional<FStringView> source = GetMetaSource(name);
			const FString other = source.has_value() ? FString(*source) : name + ".meta";
			if (!platform::Stat(Git.Root / other.ToPath()).has_value())
			{
				apart.insert(name);
			}
		}
		return apart;
	}

	// Of an asset that has been at Former and was called Names.
	[[nodiscard]] static FString MakeNamedMeta (
		const SGuid& Guid,
		std::vector<FString> Former,
		std::vector<FString> Names)
	{
		SAssetMeta meta;
		meta.Guid = Guid;
		meta.FormerPaths = std::move(Former);
		meta.FormerNames = std::move(Names);
		FString text;
		EXPECT_TRUE(EmitMeta(meta, text));
		return text;
	}

	// How many files of /Project/<Folder> hold what they held before the operation.
	[[nodiscard]] uint32 CountAsBefore (FStringView Folder) const
	{
		uint32 count = 0u;
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			count += Tree->Read(GetFile(Folder, asset)) == GetPicture(asset) ? 1u : 0u;
			count += Tree->Read(GetMeta(Folder, asset)) == GetSettings(asset) ? 1u : 0u;
		}
		return count;
	}

	[[nodiscard]] uint32 CountInBin () const
	{
		uint32 count = 0u;
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			count += IsInBin(GetPicture(asset)) ? 1u : 0u;
			count += IsInBin(GetSettings(asset)) ? 1u : 0u;
		}
		return count;
	}

	// A file in the undo folder of Op that is nowhere else, and is said to be so (OpUndo.cpp has the form of the note).
	void LeaveOnlyCopy (const SAssetOp& Op) const
	{
		ASSERT_TRUE(platform::MakeFolder(GetFolder(Op)));
		ASSERT_TRUE(platform::WriteFileText(GetFolder(Op) / "77", kOnly));
		const FString place = FString::FromPath(
			Tree->Abs("/Project/Rock/була.png").lexically_relative(Tree->Tree.ProjectDir()), EPathStyle::Generic);
		ASSERT_TRUE(platform::WriteFileText(
			GetFolder(Op) / "only-here.txt", FString::Format("Ці файли є тільки тут.\n77\t{}\n", place)));
	}

	// What each file held before the operation is somewhere yet, a meta also with what a rename has added to it.
	void ExpectAllHeld () const
	{
		const std::vector<FString> texts = FindTexts();
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			for (const FString& text : { GetPicture(asset), GetSettings(asset) })
			{
				EXPECT_TRUE(std::ranges::any_of(texts, [&] (const FString& Text) { return Text.StartsWith(text); }))
					<< "lost: " << text.CStr();
			}
		}
	}

	std::unique_ptr<CWriterTree> Tree;
	Repository_T Git;
	SAssetWriteReport Report;
	FString Error;
};


enum class Way_E : uint8
{
	Run,   // nothing has interrupted it before
	Start,
	Retry,
	Abandon
};
}


// ---- A deletion ----

// Nobody has committed the files: `git clean -fd` takes those that the deletion had not come to.
TEST_F(OpHandedOnTest_T, WhatACleanTakesFromAnInterruptedDeletionGoesToTheBinToo)
{
	for (const Way_E way : { Way_E::Start, Way_E::Retry })
	{
		for (const uint32 step : { 0u, 1u, 2u })
		{
			SCOPED_TRACE(FString::Format("way {}, step {}", static_cast<int>(way), step).CStr());
			SetBack();
			EndBefore(MakeDeletion(), step);
			Git.Clean();
			EXPECT_EQ(CountInBin(), step);
			EXPECT_TRUE(way == Way_E::Start ? Start() : Retry()) << Error.CStr();
			EXPECT_EQ(CountInBin(), 2u * kAssets) << "a person can take them out of the Bin";
			EXPECT_TRUE(ReadAll(Git.Root).empty());
			EXPECT_FALSE(platform::Stat(Tree->Abs("/Project/Rock")).has_value());
			CloseEditor();
			EXPECT_EQ(CountInBin(), 2u * kAssets);
			EXPECT_TRUE(ReadAll(Tree->Tree.ProjectDir() / "Local/Assets/Undo").empty()) << "all of it was handed on";
		}
	}
}

// The same while the deletion is at its steps, or a start or "Retry" goes on with it: `git clean -fd`, or `git reset --hard` over
// files that have changed since the last commit. Whoever counts a file as deleted has to have it in the Bin.
TEST_F(OpHandedOnTest_T, WhatACommandTakesFromADeletionThatIsAtWorkGoesToTheBinToo)
{
	for (const bool bReset : { false, true })
	{
		for (const Way_E way : { Way_E::Run, Way_E::Start, Way_E::Retry })
		{
			uint32 came = 0u;
			for (uint32 look = 1u; came + 1u == look; ++look)
			{
				SCOPED_TRACE(FString::Format("{} at look {}, way {}", bReset, look, static_cast<int>(way)).CStr());
				SetBack();
				if (bReset)
				{
					CommitOlder();
				}
				const SAssetOp op = MakeDeletion();
				if (way != Way_E::Run)
				{
					EndBefore(op, 1u);
				}
				Git.Command = [&]
				{
					++came;
					bReset ? Git.Reset() : Git.Clean();
				};
				Git.LooksBefore = look;
				if (way == Way_E::Run)
				{
					FString why;
					ASSERT_TRUE(KeepForUndo(op, Tree->Mounts, GetFolder(op), why)) << why.CStr();
					if (Tree->Writer->Run(op, Report).Error != EVcsError::None
						&& !Tree->Writer->GetUnfinished().has_value())
					{
						EXPECT_EQ(CountInBin(), 0u) << "it came first, and nothing was deleted";
						Git.LooksBefore = 0u;
						CloseEditor();
						ExpectAllHeld();
						continue;
					}
				}
				else
				{
					(void)(way == Way_E::Start ? Start() : Retry());
				}
				Git.LooksBefore = 0u;
				if (Tree->Writer->GetUnfinished().has_value())
				{
					EXPECT_TRUE(Retry()) << Error.CStr();
				}
				CloseEditor();
				EXPECT_EQ(CountInBin(), 2u * kAssets);
			}
			EXPECT_GE(came, way == Way_E::Run ? 2u * kAssets : 2u * kAssets - 1u) << "it came before each of the files";
		}
	}
}

// An asset that is in the Bin already gets its meta there: nobody wants one alone.
TEST_F(OpHandedOnTest_T, WhoAbandonsADeletionGetsBackWhatACleanTook)
{
	for (const uint32 step : { 0u, 1u, 2u, 3u })
	{
		SCOPED_TRACE(step);
		SetBack();
		EndBefore(MakeDeletion(), step);
		Git.Clean();
		EXPECT_TRUE(Abandon()) << Error.CStr();
		const uint32 deleted = (step + 1u) / 2u * 2u;
		EXPECT_EQ(CountAsBefore("Rock"), 2u * kAssets - deleted);
		EXPECT_EQ(Report.PutBack.size(), 2u * kAssets - deleted);
		EXPECT_TRUE(Report.Binned.empty()) << "that would say that they had changed";
		EXPECT_EQ(CountInBin(), deleted);
		CloseEditor();
		EXPECT_TRUE(ReadAll(Tree->Tree.ProjectDir() / "Local/Assets/Undo").empty());
	}
}

TEST_F(OpHandedOnTest_T, WhatTheBinRefusesStaysAtItsPlaceAndIsNamed)
{
	EndBefore(MakeDeletion(), 1u);
	Git.Clean();
	Git.bBinRefuses = true;
	EXPECT_FALSE(Retry());
	EXPECT_NE(Error.Find("/Project/Rock/0.png.meta"), FStringView::NotFound) << Error.CStr();
	EXPECT_EQ(CountAsBefore("Rock"), 2u * kAssets - 1u);
	EXPECT_TRUE(Tree->Writer->GetUnfinished().has_value());
	Git.bBinRefuses = false;
	EXPECT_TRUE(Retry()) << Error.CStr();
	EXPECT_EQ(CountInBin(), 2u * kAssets);
}

// A stash that has them gives them back after the operation, so nobody goes on before they are out of it.
TEST_F(OpHandedOnTest_T, ADeletionWaitsForTheStashThatHasItsFiles)
{
	for (const Way_E way : { Way_E::Start, Way_E::Retry })
	{
		SCOPED_TRACE(static_cast<int>(way));
		SetBack();
		EndBefore(MakeDeletion(), 1u);
		Git.StashAll();
		EXPECT_FALSE(way == Way_E::Start ? Start() : Retry());
		EXPECT_NE(Error.Find("in Git's stash"), FStringView::NotFound) << Error.CStr();
		EXPECT_EQ(CountInBin(), 1u);
		if (way == Way_E::Retry)
		{
			EXPECT_EQ(Error, "3 of 4 files are in Git's stash: take them out first (git stash pop), then retry");
		}
		ASSERT_TRUE(Git.Pop());
		EXPECT_TRUE(Retry()) << Error.CStr();
		EXPECT_EQ(CountInBin(), 2u * kAssets);
	}
	SetBack();
	EndBefore(MakeDeletion(), 1u);
	Git.StashAll();
	EXPECT_TRUE(Abandon()) << Error.CStr();
	EXPECT_EQ(Report.PutAway.size(), 3u);
	EXPECT_TRUE(Report.PutBack.empty());
	EXPECT_TRUE(Git.Pop());
	EXPECT_EQ(CountAsBefore("Rock"), 3u);
}

// `git reset --hard` writes the committed files, also those that are in the Bin already, in place of the changed ones: of a file
// that the deletion had not come to, the changed bytes are in its undo folder alone.
TEST_F(OpHandedOnTest_T, FilesThatAreBackAsTheyWereCommittedAreNotDeletedAndTheChangesGoToTheBin)
{
	for (const Way_E way : { Way_E::Retry, Way_E::Abandon })
	{
		SCOPED_TRACE(static_cast<int>(way));
		SetBack();
		CommitOlder();
		EndBefore(MakeDeletion(), 1u);
		Git.Reset();
		EXPECT_FALSE(Start()) << "one of them is back that it had deleted";
		EXPECT_EQ(CountInBin(), 1u);
		EXPECT_TRUE(way == Way_E::Retry ? Retry() : Abandon()) << Error.CStr();
		EXPECT_EQ(CountInBin(), 2u * kAssets) << "a person's changes, which nobody has committed";
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			EXPECT_EQ(Tree->Read(GetFile("Rock", asset)), GetOldPicture(asset));
			EXPECT_EQ(Tree->Read(GetMeta("Rock", asset)), GetOldSettings(asset));
		}
		CloseEditor();
		EXPECT_TRUE(ReadAll(Tree->Tree.ProjectDir() / "Local/Assets/Undo").empty());
	}
}

// The files were committed as they are: `git reset --hard` brings those back that are in the Bin already.
TEST_F(OpHandedOnTest_T, FilesThatSomebodyBroughtBackAreNotDeletedASecondTimeUnasked)
{
	Git.Commit();
	EndBefore(MakeDeletion(), 2u);
	Git.Reset();
	EXPECT_FALSE(Start());
	EXPECT_EQ(CountAsBefore("Rock"), 2u * kAssets);
	EXPECT_TRUE(Abandon()) << Error.CStr();
	EXPECT_EQ(CountAsBefore("Rock"), 2u * kAssets);
}

// The pictures were committed and their metas were not: `git checkout .` brings back the pictures alone, and each would get
// another GUID than the one that all others know it by.
TEST_F(OpHandedOnTest_T, AnAssetThatIsBackGetsItsMetaOutOfTheUndoFolder)
{
	Git.Commit();
	std::erase_if(Git.Committed, [] (const auto& File) { return File.first.extension() == ".meta"; });
	EndBefore(MakeDeletion(), 2u * kAssets);
	Git.Reset();
	EXPECT_FALSE(Start());
	EXPECT_EQ(Error, "the files that it had deleted are back");
	EXPECT_TRUE(Abandon()) << Error.CStr();
	EXPECT_EQ(CountAsBefore("Rock"), 2u * kAssets);
	EXPECT_EQ(Report.PutBack.size(), kAssets);
}

// But not one that the stash has: `git stash pop` would find a file in its way.
TEST_F(OpHandedOnTest_T, AMetaThatIsInTheStashIsNotPutBackBesideItsAsset)
{
	CommitOlder();
	const SAssetOp op = MakeDeletion();
	FString why;
	ASSERT_TRUE(KeepForUndo(op, Tree->Mounts, GetFolder(op), why)) << why.CStr();
	Git.Command = [this] { Git.StashAll(); };
	Git.DeletesBefore = 2u;   // the first meta: what goes to the Bin then is the committed one
	EXPECT_NE(Tree->Writer->Run(op, Report).Error, EVcsError::None);
	EXPECT_EQ(Tree->Read(GetFile("Rock", 0u)), GetOldPicture(0u));
	EXPECT_FALSE(Tree->Exists(GetMeta("Rock", 0u)));
	EXPECT_TRUE(Abandon()) << Error.CStr();
	EXPECT_FALSE(Tree->Exists(GetMeta("Rock", 0u)));
	EXPECT_TRUE(Git.Pop()) << "a file is in its way";
	EXPECT_EQ(Tree->Read(GetMeta("Rock", 0u)), GetSettings(0u));
}

// "Of 4 files 2 are deleted": not those that a command has brought back since.
TEST_F(OpHandedOnTest_T, FilesThatAreBackAreNotCountedAsDeleted)
{
	Git.Commit();
	for (const FString& file : { GetFile("Rock", 1u), GetMeta("Rock", 1u) })
	{
		Git.Committed.erase(Tree->Abs(file));
	}
	EndBefore(MakeDeletion(), 2u);
	Git.StashAll();
	EXPECT_FALSE(Start());
	EXPECT_EQ(Error, "the files that it had deleted are back. 0 of 4 files are deleted, 2 are in Git's stash");
}

// ---- A copy that was whole and had no name yet ----

// Its temporary file is one that git leaves alone. The original is gone, or an older state of it is there: then nobody else has
// what was copied, and it gets the place that it was made for.
TEST_F(OpHandedOnTest_T, TheLastCopyOfAFileGetsItsPlace)
{
	for (const bool bReset : { false, true })
	{
		for (const Way_E way : { Way_E::Start, Way_E::Retry, Way_E::Abandon })
		{
			for (uint32 asset = 0u; asset < kAssets; ++asset)
			{
				SCOPED_TRACE(FString::Format("{}, way {}, asset {}", bReset, static_cast<int>(way), asset).CStr());
				SetBack();
				if (bReset)
				{
					CommitOlder();
				}
				EndInCopy(MakeDuplicates(), kFirstCopy + asset, true);
				if (bReset)
				{
					Git.Reset();
				}
				Git.Clean();
				ASSERT_TRUE(HasTemporary());
				if (way == Way_E::Start)
				{
					EXPECT_FALSE(Start()) << "the metas are gone, so a person is asked";
					EXPECT_TRUE(HasTemporary());
				}
				EXPECT_TRUE(way == Way_E::Abandon ? Abandon() : Retry()) << Error.CStr();
				EXPECT_EQ(Tree->Read(GetFile("RockX", asset)), GetPicture(asset));
				EXPECT_FALSE(HasTemporary());
				EXPECT_TRUE(FindApart().empty()) << FindApart().begin()->CStr();
				CloseEditor();
				EXPECT_TRUE(ReadAll(Tree->Tree.ProjectDir() / "Local/Assets/Undo").empty())
					<< "each file is in the tree";
			}
		}
	}
}

// Then it is not the last one, and comes back with `git stash pop`: whoever goes on waits for that.
TEST_F(OpHandedOnTest_T, ACopyWhoseOriginalIsInTheStashIsNobodysLast)
{
	for (const Way_E way : { Way_E::Start, Way_E::Retry, Way_E::Abandon })
	{
		SCOPED_TRACE(static_cast<int>(way));
		SetBack();
		EndInCopy(MakeDuplicates(), kFirstCopy, true);
		Git.StashAll();
		ASSERT_TRUE(HasTemporary());
		if (way != Way_E::Abandon)
		{
			EXPECT_FALSE(way == Way_E::Start ? Start() : Retry());
			EXPECT_TRUE(Error.Contains("in Git's stash")) << Error.CStr();
			EXPECT_EQ(ReadAll(Git.Root).size(), 1u) << "the temporary file";
			EXPECT_TRUE(Git.Pop());
			EXPECT_TRUE(Retry()) << Error.CStr();
			EXPECT_EQ(ReadAll(Git.Root).size(), 4u * kAssets);
			EXPECT_FALSE(HasTemporary());
			continue;
		}
		EXPECT_TRUE(Abandon()) << Error.CStr();
		EXPECT_TRUE(ReadAll(Git.Root).empty());
		EXPECT_TRUE(Report.Kept.empty());
		CloseEditor();
		EXPECT_TRUE(ReadAll(Tree->Tree.ProjectDir() / "Local/Assets/Undo").empty());
		EXPECT_TRUE(Git.Pop());
		EXPECT_EQ(CountAsBefore("Rock"), 2u * kAssets);
	}
}

// Somebody's file is at its place, or the one that it was to replace: it stays, and the copy is kept as every other file that is
// nowhere else, until somebody brings it where it belongs.
TEST_F(OpHandedOnTest_T, TheLastCopyOfAFileIsKeptWhereItsPlaceIsTaken)
{
	const std::filesystem::path outside = Tree->Tree.Root / "Зовні.png";
	for (const bool bReplaces : { false, true })
	{
		for (const Way_E way : { Way_E::Start, Way_E::Retry, Way_E::Abandon })
		{
			SCOPED_TRACE(FString::Format("{}, way {}", bReplaces, static_cast<int>(way)).CStr());
			SetBack();
			ASSERT_TRUE(platform::WriteFileText(outside, "привезена"));
			const FString place = GetFile(bReplaces ? "Rock" : "RockX", 0u);
			const FString copied = bReplaces ? FString("привезена") : GetPicture(0u);
			const SAssetOp op = bReplaces
				? MakeOp({ CopyStep(FString::FromPath(outside), place, copied, GetPicture(0u).View()) })
				: MakeDuplicates();
			EndInCopy(op, bReplaces ? 0u : kFirstCopy, true);
			if (bReplaces)
			{
				platform::RemoveFile(Tree->Abs(place));
			}
			else
			{
				Git.Clean();
			}
			ASSERT_TRUE(platform::RemoveFile(outside));
			Tree->Write(place, "чужа");
			if (way == Way_E::Start && !bReplaces)
			{
				EXPECT_FALSE(Start()) << "the metas are gone, so a person is asked";
			}
			EXPECT_TRUE(way == Way_E::Abandon ? Abandon() : way == Way_E::Start && bReplaces ? Start() : Retry())
				<< Error.CStr();
			EXPECT_EQ(Tree->Read(place), "чужа");
			EXPECT_FALSE(HasTemporary());
			if (way != Way_E::Start)
			{
				EXPECT_TRUE(std::ranges::any_of(Report.Kept, [&] (const KeptFile_D& File)
				{
					return File.Path == place
						&& Repository_T::ReadText(Tree->Tree.ProjectDir() / File.File.ToPath()) == copied;
				})) << "it is said where it is";
				// Whoever reads "as it was before" would copy it over the good file.
				const FString folder =
					FString::FromPath(GetFolder(op).lexically_relative(Tree->Tree.ProjectDir()), EPathStyle::Generic);
				const FString told = DescribeLeft(Report);
				// Beside it, of a copy that replaces, the file that somebody has put his own over.
				EXPECT_TRUE(told.Contains(FString::Format(
					"{} nowhere but in '{}'", bReplaces ? "2 files are" : "1 file that was to be copied is", folder)))
					<< told.CStr();
				EXPECT_TRUE(std::ranges::any_of(ListLeft(Report), [&] (const LeftFile_D& File)
				{
					return File.Path == place
						&& File.Why.StartsWith(FString::Format(
							"The file that was to be copied to '{}' is nowhere but in '{}/", place, folder));
				})) << told.CStr();
			}
			CloseEditor();
			(void)Start();
			CloseEditor();
			EXPECT_TRUE(std::ranges::contains(FindTexts(), copied));
			EXPECT_TRUE(
				Repository_T::ReadText(GetFolder(op) / "only-here.txt")
					.Contains(FString::Format("\tContent{}\n", place.View().RightChop(FStringView("/Project").Len()))));
		}
	}
}

// An import brings a file from outside of the project, and a copy may replace one: whoever goes on has the bytes, and whoever gives
// it up keeps the file of before.
TEST_F(OpHandedOnTest_T, TheLastCopyOfAFileFromElsewhereIsNotLost)
{
	const std::filesystem::path outside = Tree->Tree.Root / "Зовні.png";
	for (const bool bReplaces : { false, true })
	{
		for (const Way_E way : { Way_E::Start, Way_E::Retry, Way_E::Abandon })
		{
			SCOPED_TRACE(FString::Format("{}, way {}", bReplaces, static_cast<int>(way)).CStr());
			SetBack();
			ASSERT_TRUE(platform::WriteFileText(outside, "привезена"));
			const FString place = bReplaces ? GetFile("Rock", 0u) : FString("/Project/Rock/нова.png");
			EndInCopy(
				MakeOp({
					CopyStep(
						FString::FromPath(outside), place, "привезена",
						bReplaces ? std::make_optional(GetPicture(0u).View()) : std::nullopt)
				}),
				0u, true);
			ASSERT_TRUE(platform::RemoveFile(outside));
			EXPECT_TRUE(way == Way_E::Start ? Start() : way == Way_E::Retry ? Retry() : Abandon()) << Error.CStr();
			EXPECT_FALSE(HasTemporary());
			const bool bKeeps = bReplaces && way == Way_E::Abandon;
			EXPECT_EQ(Tree->Read(place), bKeeps ? GetPicture(0u) : FString("привезена"));
			EXPECT_EQ(DescribeLeft(Report).Contains("1 file that was to be copied is nowhere but in '"), bKeeps)
				<< DescribeLeft(Report).CStr();
			EXPECT_FALSE(DescribeLeft(Report).Contains("as it was before")) << "that one is at its place";
			CloseEditor();
			EXPECT_TRUE(std::ranges::contains(FindTexts(), FString("привезена")));
		}
	}
}

// What is not whole is nobody's file, and one whose original is there as it was is copied anew or not at all.
TEST_F(OpHandedOnTest_T, ACopyThatIsNotTheLastOneIsNotKept)
{
	for (const bool bWhole : { false, true })
	{
		for (const Way_E way : { Way_E::Retry, Way_E::Abandon })
		{
			SCOPED_TRACE(FString::Format("{}, way {}", bWhole, static_cast<int>(way)).CStr());
			SetBack();
			EndInCopy(MakeDuplicates(), kFirstCopy, bWhole);
			if (!bWhole)
			{
				Git.Clean();
			}
			EXPECT_TRUE(way == Way_E::Retry ? Retry() : Abandon()) << Error.CStr();
			EXPECT_FALSE(HasTemporary());
			EXPECT_EQ(Tree->Exists(GetFile("RockX", 0u)), bWhole && way == Way_E::Retry);
			EXPECT_TRUE(Report.Kept.empty());
			CloseEditor();
			EXPECT_TRUE(ReadAll(Tree->Tree.ProjectDir() / "Local/Assets/Undo").empty());
		}
	}
}

// The command comes while somebody goes on with the operation or gives it up: the original was there when he began, or the copy has
// only just got its place. Whoever looks once and waits then has not seen what it takes.
TEST_F(OpHandedOnTest_T, TheLastCopyOfAFileOutlivesACommandBesideWhoeverEndsIt)
{
	for (const bool bReset : { false, true })
	{
		for (const bool bGone : { false, true })
		{
			for (const Way_E way : { Way_E::Start, Way_E::Retry, Way_E::Abandon })
			{
				uint32 came = 0u;
				for (uint32 look = 1u; came + 1u == look; ++look)
				{
					SCOPED_TRACE(
						FString::Format("{}, {}, way {}, look {}", bReset, bGone, static_cast<int>(way), look).CStr());
					SetBack();
					if (bReset)
					{
						CommitOlder();
					}
					EndInCopy(MakeDuplicates(), kFirstCopy + kAssets - 1u, true);
					const auto take = [&]
					{
						if (bReset)
						{
							Git.Reset();
						}
						Git.Clean();
					};
					if (bGone)
					{
						take();
					}
					Git.Command = [&]
					{
						++came;
						take();
					};
					Git.LooksBefore = look;
					(void)(way == Way_E::Start ? Start() : way == Way_E::Retry ? Retry() : Abandon());
					Git.LooksBefore = 0u;
					if (Tree->Writer->GetUnfinished().has_value())
					{
						EXPECT_TRUE(way == Way_E::Abandon ? Abandon() : Retry()) << Error.CStr();
					}
					CloseEditor();
					EXPECT_FALSE(HasTemporary());
					for (uint32 asset = 0u; asset < kAssets; ++asset)
					{
						EXPECT_TRUE(std::ranges::contains(FindTexts(), GetPicture(asset)))
							<< "lost: " << GetPicture(asset).CStr();
					}
				}
				EXPECT_GE(came, way == Way_E::Start && bGone ? 1u : 2u) << "such a start only asks a person";
			}
		}
	}
}

// The file that it was to replace is held by another program for too long, and its source goes meanwhile. Nobody goes on with an
// operation that has done nothing, so nobody would ever look at its temporary file again.
TEST_F(OpHandedOnTest_T, WhoGivesUpBeforeTheFirstFileKeepsTheLastCopyOfIt)
{
	const std::filesystem::path outside = Tree->Tree.Root / "Зовні.png";
	const FString place = GetFile("Rock", 0u);
	for (const auto& [bGoes, bRefuses] : { std::pair(false, false), std::pair(true, false), std::pair(true, true) })
	{
		SCOPED_TRACE(FString::Format("{}, {}", bGoes, bRefuses).CStr());
		SetBack();
		ASSERT_TRUE(platform::WriteFileText(outside, "привезена"));
		const SAssetOp op = MakeOp({ CopyStep(FString::FromPath(outside), place, "привезена", GetPicture(0u).View()) });
		FString why;
		ASSERT_TRUE(KeepForUndo(op, Tree->Mounts, GetFolder(op), why)) << why.CStr();
		std::ifstream holder;
		std::atomic<bool> bDone = false;
		std::thread takes;
		Git.Command = [&]
		{
			if (bRefuses)
			{
				EXPECT_TRUE(platform::RemoveTree(GetFolder(op)));
				EXPECT_TRUE(platform::WriteFileText(GetFolder(op), "на місці теки"));
			}
			holder.open(Tree->Abs(place), std::ios::binary);
			takes = std::thread([&]
			{
				const std::filesystem::path temp = GetCopyTempPath(Tree->Abs(place), op.Id, 0u);
				while (!bDone && Repository_T::ReadText(temp) != "привезена")
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				if (bGoes)
				{
					(void)platform::RemoveFile(outside);
				}
			});
		};
		Git.LooksBefore = 1u;
		const SAssetCommandResult result = RunAssetOp(*Tree->Writer, op);
		bDone = true;
		ASSERT_TRUE(takes.joinable());
		takes.join();
		holder.close();
		EXPECT_FALSE(result.IsOk());
		EXPECT_EQ(Tree->Read(place), GetPicture(0u));
		if (bRefuses)
		{
			// Then the operation waits with it, as one that has begun.
			EXPECT_TRUE(HasTemporary());
			EXPECT_TRUE(Tree->Writer->GetUnfinished().has_value());
			EXPECT_TRUE(result.Report.WhyUnfinished.Contains("may be all that is left of"))
				<< result.Report.WhyUnfinished.CStr();
			EXPECT_TRUE(platform::RemoveFile(GetFolder(op)));
			EXPECT_TRUE(Retry()) << Error.CStr();
			EXPECT_FALSE(HasTemporary());
			EXPECT_EQ(Tree->Read(place), "привезена");
			continue;
		}
		EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
		EXPECT_FALSE(HasTemporary());
		CloseEditor();
		ASSERT_EQ(result.Report.Kept.size(), bGoes ? 1u : 0u);
		if (bGoes)
		{
			const KeptFile_D& kept = result.Report.Kept.front();
			EXPECT_EQ(kept.Path, place);
			EXPECT_EQ(Repository_T::ReadText(Tree->Tree.ProjectDir() / kept.File.ToPath()), "привезена");
			EXPECT_TRUE(std::ranges::any_of(
				result.Problems, [&] (const SDiagnostic& Problem) { return Problem.Message.Contains(kept.File); }))
				<< "it is said where it is";
		}
		else
		{
			EXPECT_FALSE(platform::Stat(GetFolder(op)).has_value());
		}
	}
}

// ---- The rule ----

// Somebody has written another text over the file before the operation could: it is left as it is, and what the file held when
// the operation began is in its undo folder alone.
TEST_F(OpHandedOnTest_T, AnUndoFolderWithTheOnlyCopyOfAFileStays)
{
	for (const Way_E way : { Way_E::Start, Way_E::Retry, Way_E::Abandon })
	{
		SCOPED_TRACE(static_cast<int>(way));
		SetBack();
		const SAssetOp op = MakeOp({
			WriteStep("/Project/n.txt", "нове"),
			RewriteStep(GetMeta("Rock", 0u), "guid: 0; інша", GetSettings(0u)),
		});
		EndBefore(op, 0u);
		platform::RemoveFile(Tree->Abs(GetMeta("Rock", 0u)));
		Tree->Write(GetMeta("Rock", 0u), "guid: 0; чужа");
		EXPECT_TRUE(way == Way_E::Start ? Start() : way == Way_E::Retry ? Retry() : Abandon()) << Error.CStr();
		EXPECT_EQ(Tree->Read(GetMeta("Rock", 0u)), "guid: 0; чужа");
		CloseEditor();
		(void)Start();
		CloseEditor();
		EXPECT_EQ(Repository_T::ReadText(GetFolder(op) / "1"), GetSettings(0u));

		// Once the bytes are where they were, nothing keeps the folder.
		platform::RemoveFile(Tree->Abs(GetMeta("Rock", 0u)));
		Tree->Write(GetMeta("Rock", 0u), GetSettings(0u));
		CloseEditor();
		EXPECT_FALSE(platform::Stat(GetFolder(op)).has_value());
	}
}

// What was copied is where it was, whatever becomes of the copy.
TEST_F(OpHandedOnTest_T, ACopyThatSomebodyHasSavedOverLosesNothing)
{
	for (const Way_E way : { Way_E::Start, Way_E::Retry, Way_E::Abandon })
	{
		SCOPED_TRACE(static_cast<int>(way));
		SetBack();
		const SAssetOp op = MakeDuplicates();
		EndBefore(op, kFirstCopy + kAssets);
		platform::RemoveFile(Tree->Abs(GetFile("RockX", 0u)));
		Tree->Write(GetFile("RockX", 0u), "чужа");
		EXPECT_TRUE(way == Way_E::Start ? Start() : way == Way_E::Retry ? Retry() : Abandon()) << Error.CStr();
		EXPECT_TRUE(Report.Kept.empty()) << Report.Kept.front().Path.CStr();
		EXPECT_FALSE(platform::Stat(GetFolder(op) / "only-here.txt").has_value());
		EXPECT_EQ(Tree->Read(GetFile("RockX", 0u)), "чужа");
		CloseEditor();
		EXPECT_FALSE(platform::Stat(GetFolder(op)).has_value());
	}
}

// Whoever gives up the undo of a rename leaves metas that say where their assets have been. What they said before the rename is
// nothing that a person had written: only what differs in anything else, or what is of another asset, is the last of its kind.
TEST_F(OpHandedOnTest_T, AMetaThatDiffersOnlyInWhereItWasIsNotTheLastOfItsKind)
{
	enum class Differs_E : uint8
	{
		OnlyInPlace,
		InASetting,
		InAComment,
		InItsGuid,
		InAnEarlierPlace,
		InAnEarlierName
	};


	for (const Differs_E differs : {
		Differs_E::OnlyInPlace, Differs_E::InASetting, Differs_E::InAComment,
		Differs_E::InItsGuid, Differs_E::InAnEarlierPlace, Differs_E::InAnEarlierName
	})
	{
		for (const uint32 step : { 1u, 3u, 5u })
		{
			SCOPED_TRACE(FString::Format("{}, step {}", static_cast<int>(differs), step).CStr());
			SetBack();
			const bool bComment = differs == Differs_E::InAComment;
			std::vector<SAssetOpStep> steps { PathStep(EAssetOpStep::MakeFolder, "/Project/RockX") };
			std::vector<SAssetOpStep> written;
			for (uint32 asset = 0u; asset < kAssets; ++asset)
			{
				const SGuid guid = SGuid::NewRandom();
				std::vector<FString> former;
				std::vector<FString> names;
				if (differs == Differs_E::InAnEarlierName)
				{
					names.emplace_back("Раніша");
				}
				if (differs == Differs_E::InAnEarlierPlace)
				{
					former.emplace_back(FString::Format("/Project/Раніше/{}.png", asset));
				}
				const FString before = MakeNamedMeta(guid, former, names) + (bComment ? "# нотатка\n" : "");
				former.push_back(GetFile("Rock", asset));
				platform::RemoveFile(Tree->Abs(GetMeta("Rock", asset)));
				Tree->Write(GetMeta("Rock", asset), before);
				steps.push_back(
					FileStep(EAssetOpStep::Move, GetFile("Rock", asset), GetPicture(asset), GetFile("RockX", asset)));
				steps.push_back(FileStep(EAssetOpStep::Move, GetMeta("Rock", asset), before, GetMeta("RockX", asset)));
				written.push_back(RewriteStep(
					GetMeta("RockX", asset), MakeNamedMeta(guid, std::move(former), std::move(names)), before));
			}
			steps.insert(steps.end(), written.begin(), written.end());
			steps.push_back(PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Rock"));
			const SAssetOp op = MakeOp(std::move(steps));
			EndBefore(RunAndInvert(op), step);
			if (differs != Differs_E::OnlyInPlace && !bComment)
			{
				const FString meta = GetMeta(Tree->Exists(GetMeta("Rock", 1u)) ? "Rock" : "RockX", 1u);
				SMetaParseResult parsed;
				ParseMeta(Tree->Read(meta), parsed);
				const FString now = differs == Differs_E::InItsGuid ? MakeMetaText(SGuid::NewRandom())
					: differs == Differs_E::InAnEarlierPlace || differs == Differs_E::InAnEarlierName
						? MakeMetaText(parsed.Meta.Guid)
					: Tree->Read(meta) + "Labels:\n  - Моя\n";
				platform::RemoveFile(Tree->Abs(meta));
				Tree->Write(meta, now);
			}
			EXPECT_TRUE(Abandon()) << Error.CStr();
			CloseEditor();
			if (differs == Differs_E::OnlyInPlace)
			{
				EXPECT_TRUE(Report.Kept.empty()) << Report.Kept.front().Path.CStr();
				EXPECT_TRUE(ReadAll(Tree->Tree.ProjectDir() / "Local/Assets/Undo").empty());
				continue;
			}
			// As it was before the rename, and where somebody has saved another one since, also as the rename had left it.
			const FString folder = FString::FromPath(GetFolder(op).filename());
			const auto kept = std::ranges::find_if(Report.Kept, [&] (const KeptFile_D& File)
			{
				return File.Path == GetMeta("Rock", 1u) && File.File.Contains(folder);
			});
			ASSERT_NE(kept, Report.Kept.end());
			EXPECT_EQ(Report.Kept.size(), 2u);
			EXPECT_EQ(
				std::ranges::any_of(
					Report.Kept, [] (const KeptFile_D& File) { return File.Path.EndsWith("/0.png.meta"); }),
				bComment);
			EXPECT_TRUE(platform::Stat(GetFolder(op)).has_value());

			// The note of an earlier engine names all of them, and each start asks again.
			const FString place = "Content/Rock/1.png.meta";
			platform::RemoveFile(Tree->Abs(GetMeta("Rock", 1u)));
			ASSERT_TRUE(platform::MakeFolder(Tree->Abs("/Project/Rock")));
			SMetaParseResult parsed;
			ParseMeta(Repository_T::ReadText(Tree->Tree.ProjectDir() / kept->File.ToPath()), parsed);
			parsed.Meta.FormerPaths = { FString("/Project/Інде/1.png") };
			parsed.Meta.FormerNames.clear();
			FString other;
			ASSERT_TRUE(EmitMeta(parsed.Meta, other));
			Tree->Write(GetMeta("Rock", 1u), other);
			ASSERT_TRUE(platform::WriteFileText(
				GetFolder(op) / "only-here.txt",
				FString::Format(
					"Ці файли є тільки тут.\n{}\t{}\n", FString::FromPath(kept->File.ToPath().filename()), place)));
			CloseEditor();
			EXPECT_EQ(
				platform::Stat(GetFolder(op)).has_value(),
				bComment || differs == Differs_E::InAnEarlierPlace || differs == Differs_E::InAnEarlierName);
		}
	}
}

// An asset that is called as its file remembers the old name too. Git has put it back under that name while the undo of the rename
// ran: that it was called what it is called now says nothing.
TEST_F(OpHandedOnTest_T, AMetaThatKnowsTheNameOfNowAsAFormerOneIsNotTheLastOfItsKind)
{
	for (const bool bEarlier : { false, true })
	{
		for (const uint32 step : { 1u, 3u, 5u, 6u })
		{
			SCOPED_TRACE(FString::Format("{}, step {}", bEarlier, step).CStr());
			SetBack();
			std::vector<SAssetOpStep> steps { PathStep(EAssetOpStep::MakeFolder, "/Project/RockX") };
			std::vector<SAssetOpStep> written;
			for (uint32 asset = 0u; asset < kAssets; ++asset)
			{
				const SGuid guid = SGuid::NewRandom();
				const FString file = FString::Format("/Project/Rock/Камінь{}.png", asset);
				const FString renamed = FString::Format("/Project/RockX/Брила{}.png", asset);
				const FString before = MakeMetaText(guid);
				platform::RemoveFile(Tree->Abs(GetFile("Rock", asset)));
				platform::RemoveFile(Tree->Abs(GetMeta("Rock", asset)));
				Tree->Write(file, GetPicture(asset));
				Tree->Write(file + ".meta", before);
				std::vector<FString> names { FString::Format("КАМІНЬ{}", asset) };   // its case is nobody's
				if (bEarlier)
				{
					names.emplace_back("Раніша");
				}
				steps.push_back(FileStep(EAssetOpStep::Move, file, GetPicture(asset), renamed));
				steps.push_back(FileStep(EAssetOpStep::Move, file + ".meta", before, renamed + ".meta"));
				written.push_back(
					RewriteStep(renamed + ".meta", MakeNamedMeta(guid, { file }, std::move(names)), before));
			}
			Git.Commit();
			steps.insert(steps.end(), written.begin(), written.end());
			steps.push_back(PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Rock"));
			EndBefore(RunAndInvert(MakeOp(std::move(steps))), step);
			Git.Reset();
			Git.Clean();
			EXPECT_TRUE(Abandon()) << Error.CStr();
			CloseEditor();
			EXPECT_EQ(ReadAll(Git.Root), Git.Committed);
			EXPECT_EQ(Report.Kept.empty(), !bEarlier);
			EXPECT_EQ(ReadAll(Tree->Tree.ProjectDir() / "Local/Assets/Undo").empty(), !bEarlier);
		}
	}
}

// Most programs save into a new file. One that writes into the file itself writes into what the undo folder keeps as well, which
// is the same one: then that is what the person has saved last, and it is of the step whose number it has.
TEST_F(OpHandedOnTest_T, AFileThatWasSavedInPlaceIsNamedWhereItBelongs)
{
	for (const Way_E way : { Way_E::Retry, Way_E::Abandon })
	{
		SCOPED_TRACE(static_cast<int>(way));
		SetBack();
		const SAssetOp op = MakeDeletion();
		EndBefore(op, 1u);
		const FString file = GetFile("Rock", 1u);
		{
			std::ofstream saved(Tree->Abs(file), std::ios::binary | std::ios::trunc);
			saved << FStringView(kOnly).GetData();
		}
		ASSERT_EQ(Repository_T::ReadText(GetFolder(op) / "2"), kOnly) << "the two names are of one file";
		Git.Clean();
		EXPECT_TRUE(way == Way_E::Retry ? Retry() : Abandon()) << Error.CStr();
		EXPECT_EQ(Repository_T::ReadText(GetFolder(op) / "2"), kOnly);
		ASSERT_EQ(Report.Kept.size(), 1u);
		EXPECT_EQ(Report.Kept.front().Path, file);
		const FString folder =
			FString::FromPath(GetFolder(op).lexically_relative(Tree->Tree.ProjectDir()), EPathStyle::Generic);
		EXPECT_TRUE(DescribeLeft(Report).Contains(
			FString::Format("1 file as it was saved last is nowhere but in '{}'", folder)))
			<< DescribeLeft(Report).CStr();
		const std::vector<LeftFile_D> left = ListLeft(Report);
		EXPECT_TRUE(std::ranges::contains(
			left, FString::Format("'{}' as it was saved last is nowhere but in '{}/2'", file, folder),
			&LeftFile_D::Why));
		EXPECT_TRUE(Repository_T::ReadText(GetFolder(op) / "only-here.txt").Contains("2\tContent/Rock/1.png\n"));
	}
}

// A start names it first: a person looks for his picture, and not for the settings beside it.
TEST_F(OpHandedOnTest_T, AFolderThatStaysNamesAFileBeforeAMetaAndCountsBoth)
{
	const std::filesystem::path root = Tree->Tree.ProjectDir();
	const std::filesystem::path folder = GetFolder(MakeDeletion());
	const FString name = FString::FromPath(folder.lexically_relative(root), EPathStyle::Generic);
	const auto describe = [&] (std::span<const FStringView> Files)
	{
		FString note = "Ці файли є тільки тут.\n";
		EXPECT_TRUE(platform::MakeFolder(folder));
		for (size_t file = 0u; file < Files.size(); ++file)
		{
			EXPECT_TRUE(platform::WriteFileText(folder / FString::Format("{}", file).ToPath(), kOnly));
			note.AppendFormat("{}\tContent/{}\n", file, Files[file]);
		}
		EXPECT_TRUE(platform::WriteFileText(folder / "only-here.txt", note));
		FString why;
		EXPECT_FALSE(RemoveUndoFolder(root, folder, &why));
		EXPECT_TRUE(platform::RemoveTree(folder));
		return why;
	};
	const FStringView one[] = { "a.png.meta" };
	EXPECT_EQ(describe(one), FString::Format("'{}' stays: it has the only copy of 'Content/a.png.meta'", name));
	const FStringView files[] = { "a.png", "б.png", "c.png" };
	EXPECT_EQ(describe(files), FString::Format("'{}' stays: it has the only copy of 'Content/a.png' and 2 more", name));
	const FStringView both[] = { "a.png.meta", "б.png", "b.png.meta", "c.png" };
	EXPECT_EQ(
		describe(both),
		FString::Format(
			"'{}' stays: it has the only copy of 'Content/б.png' and 3 more, 2 files and 2 .metas in all", name));
	const FStringView pair[] = { "a.png.meta", "б.png" };
	EXPECT_EQ(
		describe(pair),
		FString::Format(
			"'{}' stays: it has the only copy of 'Content/б.png' and 1 more, 1 file and 1 .meta in all", name));
}

// The writer puts the metas first, and the undo folder is numbered as the steps were given: nobody can tell then which file it was.
TEST_F(OpHandedOnTest_T, AFileThatWasSavedInPlaceIsNotNamedAsAnother)
{
	std::vector<SAssetOpStep> steps;
	for (uint32 asset = 0u; asset < 2u; ++asset)
	{
		steps.push_back(RewriteStep(GetFile("Rock", asset), "new", GetPicture(asset)));
		steps.push_back(RewriteStep(GetMeta("Rock", asset), "guid: new", GetSettings(asset)));
	}
	const SAssetOp op = MakeOp(std::move(steps));
	EndBefore(op, 1u);
	for (uint32 asset = 0u; asset < 2u; ++asset)
	{
		std::ofstream saved(Tree->Abs(GetFile("Rock", asset)), std::ios::binary | std::ios::trunc);
		saved << FString::Format("{}{}", FStringView(kOnly), asset).CStr();
	}
	Git.Clean();
	EXPECT_TRUE(Abandon()) << Error.CStr();
	for (const uint32 asset : { 0u, 1u })
	{
		const FString name = FString::Format("{}", 2u * asset);
		EXPECT_EQ(
			Repository_T::ReadText(GetFolder(op) / name.ToPath()), FString::Format("{}{}", FStringView(kOnly), asset));
		EXPECT_TRUE(Repository_T::ReadText(GetFolder(op) / "only-here.txt").Contains(FString::Format("\n{}\t\n", name)))
			<< Repository_T::ReadText(GetFolder(op) / "only-here.txt").CStr();
	}
	EXPECT_FALSE(DescribeLeft(Report).Contains("saved last")) << DescribeLeft(Report).CStr();
}

// Nobody is asked of an operation that gave up before its first file, nor of one that came to its end beside a command: what
// was taken meanwhile is in its folder alone. Also without an undo, where the folder has only the second names.
TEST_F(OpHandedOnTest_T, WhatACommandTakesFromAnOperationThatEndsByItselfStaysInItsFolder)
{
	for (const bool bReset : { false, true })
	{
		for (const bool bKeeps : { true, false })
		{
			uint32 came = 0u;
			uint32 ended = 0u;
			for (uint32 look = 1u; came + 1u == look; ++look)
			{
				SCOPED_TRACE(FString::Format("{} at look {}, {}", bReset, look, bKeeps).CStr());
				SetBack();
				if (bReset)
				{
					CommitOlder();
				}
				const SAssetOp op = MakeRename();
				FString why;
				ASSERT_TRUE(!bKeeps || KeepForUndo(op, Tree->Mounts, GetFolder(op), why)) << why.CStr();
				std::set<FString> held;   // what the command has thrown away before the operation kept it is git's to answer for
				Git.Command = [&]
				{
					++came;
					bReset ? Git.Reset() : Git.Clean();
					const std::vector<FString> texts = FindTexts();
					held.insert(texts.begin(), texts.end());
				};
				Git.LooksBefore = look;
				const SAssetCommandResult result = RunAssetOp(*Tree->Writer, op, bKeeps);
				Git.LooksBefore = 0u;
				if (Tree->Writer->GetUnfinished().has_value())
				{
					continue;
				}
				++ended;
				CloseEditor();
				const std::vector<FString> texts = FindTexts();
				for (uint32 asset = 0u; asset < kAssets; ++asset)
				{
					for (const FString& text : { GetPicture(asset), GetSettings(asset) })
					{
						const auto has = [&text] (const FString& Text) { return Text.StartsWith(text); };
						EXPECT_TRUE(!std::ranges::any_of(held, has) || std::ranges::any_of(texts, has))
							<< "lost: " << text.CStr() << "; " << result.Vcs.Message.CStr();
					}
				}
			}
			EXPECT_GE(ended, 1u);
		}
	}
}

// A second Ctrl+Z begins the same undo anew. Its folder may be there yet, for what the first one has left in it.
TEST_F(OpHandedOnTest_T, AnUndoThatIsAskedForAgainDoesNotEmptyItsFolder)
{
	const SAssetOp op = MakeRename();
	FString why;
	ASSERT_TRUE(KeepForUndo(op, Tree->Mounts, GetFolder(op), why)) << why.CStr();
	LeaveOnlyCopy(op);
	ASSERT_TRUE(KeepForUndo(op, Tree->Mounts, GetFolder(op), why)) << why.CStr();
	EXPECT_TRUE(RunAssetOp(*Tree->Writer, op, true).IsOk());
	CloseEditor();
	EXPECT_TRUE(std::ranges::contains(FindTexts(), FString(kOnly)));
	EXPECT_FALSE(platform::Stat(GetFolder(op)).has_value()) << "the second one has handed on what it had";
}

// The folder of the operation that is taken back may have been left with something of its own.
TEST_F(OpHandedOnTest_T, AnUndoThatEndsLeavesWhatIsNotedInTheFolderThatItCopiesFrom)
{
	for (const Way_E way : { Way_E::Start, Way_E::Retry, Way_E::Abandon })
	{
		SCOPED_TRACE(static_cast<int>(way));
		SetBack();
		const SAssetOp op = MakeRename();
		const SAssetOp undo = RunAndInvert(op);
		LeaveOnlyCopy(op);
		EndBefore(undo, 2u);
		EXPECT_TRUE(way == Way_E::Start ? Start() : way == Way_E::Retry ? Retry() : Abandon()) << Error.CStr();
		CloseEditor();
		EXPECT_TRUE(std::ranges::contains(FindTexts(), FString(kOnly)));
	}
}

// One that ended in order has done what it was asked to, and goes with the editor as ever.
TEST_F(OpHandedOnTest_T, TheUndoFolderOfAnOperationThatEndedGoesWithTheEditor)
{
	for (const bool bRename : { true, false })
	{
		SetBack();
		const SAssetOp op = bRename ? MakeRename() : MakeDeletion();
		FString why;
		ASSERT_TRUE(KeepForUndo(op, Tree->Mounts, GetFolder(op), why)) << why.CStr();
		EXPECT_TRUE(RunAssetOp(*Tree->Writer, op, true).IsOk());
		EXPECT_TRUE(platform::Stat(GetFolder(op)).has_value());
		CloseEditor();
		EXPECT_FALSE(platform::Stat(GetFolder(op)).has_value());

		// So has one that a start or a person has brought to its end.
		for (const bool bStart : { true, false })
		{
			SetBack();
			const SAssetOp next = bRename ? MakeRename() : MakeDeletion();
			EndBefore(next, 2u);
			EXPECT_TRUE(bStart ? Start() : Retry()) << Error.CStr();
			CloseEditor();
			EXPECT_FALSE(platform::Stat(GetFolder(next)).has_value());
		}
	}
}

// ---- An undo ----

// The undo gives a file its second name only shortly before it moves. The first operation's folder has one of every file.
TEST_F(OpHandedOnTest_T, AnUndoFindsWhatIsGoneInTheFolderOfTheOperationThatItTakesBack)
{
	for (const Way_E way : { Way_E::Retry, Way_E::Abandon })
	{
		for (const uint32 step : { 1u, 2u, 3u, 5u })
		{
			SCOPED_TRACE(FString::Format("way {}, step {}", static_cast<int>(way), step).CStr());
			SetBack();
			const SAssetOp op = MakeRename();
			const SAssetOp undo = RunAndInvert(op);
			EndBefore(undo, step);
			for (uint32 file = 0u; file < 16u; ++file)   // a longer undo has not come to most of its files
			{
				platform::RemoveFile(GetFolder(undo) / FString::Format("second-{}", file).ToPath());
			}
			Git.Clean();
			EXPECT_TRUE(ReadAll(Git.Root).empty());
			EXPECT_FALSE(Start());
			EXPECT_TRUE(way == Way_E::Retry ? Retry() : Abandon()) << Error.CStr();
			EXPECT_TRUE(Report.Gone.empty()) << Report.Gone.front().CStr();
			if (way == Way_E::Retry)
			{
				EXPECT_EQ(CountAsBefore("Rock"), 2u * kAssets);
			}
			for (uint32 asset = 0u; asset < kAssets; ++asset)
			{
				const FStringView folder = Tree->Exists(GetFile("Rock", asset)) ? "Rock" : "RockX";
				EXPECT_EQ(Tree->Read(GetFile(folder, asset)), GetPicture(asset));
				EXPECT_TRUE(Tree->Read(GetMeta(folder, asset)).StartsWith(GetSettings(asset)))
					<< Tree->Read(GetMeta(folder, asset)).CStr();
			}
			CloseEditor();
			// An undo that has ended has brought the metas back as they were before the rename. One that was given up has not, and
			// then they are in the first operation's folder alone.
			EXPECT_EQ(platform::Stat(GetFolder(op)).has_value(), way == Way_E::Abandon);
			EXPECT_FALSE(platform::Stat(GetFolder(undo)).has_value());
			const std::vector<FString> texts = FindTexts();
			for (uint32 asset = 0u; asset < kAssets; ++asset)
			{
				EXPECT_TRUE(std::ranges::contains(texts, GetSettings(asset)));
			}
		}
	}
}

// It waited for a command for as long as it may, and ends before its first file. All is in the tree at that moment, if not under
// the names that the first operation's folder has too: a program has saved each file again. The command takes it later.
TEST_F(OpHandedOnTest_T, WhatACommandTakesBehindAnUndoThatGaveUpStaysInTheFolderThatItCopiesFrom)
{
	for (const bool bTakes : { true, false })
	{
		SCOPED_TRACE(bTakes ? "the command takes the files" : "the command leaves the files");
		SetBack();
		std::vector<SAssetOpStep> steps { PathStep(EAssetOpStep::MakeFolder, "/Project/RockX") };
		std::vector<SAssetOpStep> written;
		std::vector<std::pair<FString, FString>> files;
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			const SGuid guid = SGuid::NewRandom();
			const FString before = MakeMetaText(guid);
			platform::RemoveFile(Tree->Abs(GetMeta("Rock", asset)));
			Tree->Write(GetMeta("Rock", asset), before);
			steps.push_back(
				FileStep(EAssetOpStep::Move, GetFile("Rock", asset), GetPicture(asset), GetFile("RockX", asset)));
			steps.push_back(FileStep(EAssetOpStep::Move, GetMeta("Rock", asset), before, GetMeta("RockX", asset)));
			files.emplace_back(GetFile("RockX", asset), GetPicture(asset));
			files.emplace_back(GetMeta("RockX", asset), MakeMetaText(guid, { GetFile("Rock", asset) }));
			written.push_back(RewriteStep(files.back().first, files.back().second, before));
		}
		steps.insert(steps.end(), written.begin(), written.end());
		const SAssetOp op = MakeOp(std::move(steps));
		const SAssetOp undo = RunAndInvert(op);
		for (const auto& [name, text] : files)
		{
			platform::RemoveFile(Tree->Abs(name));
			Tree->Write(name, text);
		}
		FString why;
		ASSERT_TRUE(KeepForUndo(undo, Tree->Mounts, GetFolder(undo), why)) << why.CStr();
		Git.Activity = VcsActivity_E::Rewriting;
		const SAssetCommandResult result = RunAssetOp(*Tree->Writer, undo, true);
		EXPECT_FALSE(result.IsOk());
		EXPECT_TRUE(result.Report.Kept.empty()) << "nothing is gone yet";
		ASSERT_FALSE(Tree->Writer->GetUnfinished().has_value());
		if (bTakes)
		{
			Git.Clean();
			ASSERT_TRUE(ReadAll(Git.Root).empty());
		}
		Git.Activity = VcsActivity_E::Quiet;
		CloseEditor();
		const std::vector<FString> texts = FindTexts();
		for (const auto& [name, text] : files)
		{
			EXPECT_TRUE(std::ranges::contains(texts, text)) << "lost: " << name.CStr();
		}
		EXPECT_EQ(platform::Stat(GetFolder(op)).has_value(), bTakes);
		EXPECT_EQ(platform::Stat(GetFolder(undo)).has_value(), bTakes);
	}
}

// What the operation had replaced is in its folder alone, and the undo was to bring it back. A command has put another state of
// the file there, which stays.
TEST_F(OpHandedOnTest_T, WhatAnUndoCouldNotBringBackStaysInTheFolderThatItCopiesFrom)
{
	for (const bool bStash : { false, true })
	{
		for (const Way_E way : { Way_E::Start, Way_E::Retry, Way_E::Abandon })
		{
			SCOPED_TRACE(FString::Format("{}, way {}", bStash ? "stash" : "reset", static_cast<int>(way)).CStr());
			SetBack();
			CommitOlder();
			std::vector<SAssetOpStep> steps;
			for (uint32 asset = 0u; asset < kAssets; ++asset)
			{
				steps.push_back(
					RewriteStep(GetFile("Rock", asset), FString::Format("привезена {}", asset), GetPicture(asset)));
			}
			const SAssetOp op = MakeOp(std::move(steps));
			EndBefore(RunAndInvert(op), 0u);
			bStash ? Git.StashAll() : Git.Reset();
			(void)(way == Way_E::Start ? Start() : way == Way_E::Retry ? Retry() : Abandon());
			CloseEditor();
			EXPECT_TRUE(platform::Stat(GetFolder(op)).has_value());
			const std::vector<FString> texts = FindTexts();
			for (uint32 asset = 0u; asset < kAssets; ++asset)
			{
				EXPECT_EQ(Tree->Read(GetFile("Rock", asset)), GetOldPicture(asset));
				EXPECT_TRUE(std::ranges::contains(texts, GetPicture(asset)));
			}
		}
	}
}

// ---- An asset and its meta ----

// The process ended between the two. Nothing is missing, and one half is at each place.
TEST_F(OpHandedOnTest_T, WhoAbandonsAMoveFindsEachAssetBesideItsMeta)
{
	for (const uint32 step : { 1u, 2u, 3u, 4u, 5u })
	{
		SCOPED_TRACE(step);
		SetBack();
		EndBefore(MakeRename(), step);
		const uint32 moved = CountAsBefore("RockX");
		EXPECT_TRUE(Abandon()) << Error.CStr();
		EXPECT_EQ(CountAsBefore("RockX"), moved + moved % 2u);
		EXPECT_EQ(CountAsBefore("Rock"), 2u * kAssets - moved - moved % 2u);
		EXPECT_EQ(Report.PutBack.size(), moved % 2u);
	}
	// The other way round: somebody has put the picture back, and not the meta.
	SetBack();
	EndBefore(MakeRename(), 3u);
	ASSERT_TRUE(platform::MoveFileNoReplace(Tree->Abs(GetFile("RockX", 0u)), Tree->Abs(GetFile("Rock", 0u))));
	EXPECT_TRUE(Abandon()) << Error.CStr();
	EXPECT_EQ(CountAsBefore("Rock"), 2u * kAssets);
	EXPECT_EQ(Report.PutBack, std::vector<FString> { GetMeta("Rock", 0u) });
}

// What a stash has comes back where it stood, so the halves cannot be joined before. How many that will be is said, for whoever
// can take the files out first.
TEST_F(OpHandedOnTest_T, WhoAbandonsAMoveBesideAStashIsToldHowManyAssetsWillStandApart)
{
	for (const uint32 step : { 1u, 2u, 3u, 4u, 5u })
	{
		SCOPED_TRACE(step);
		SetBack();
		EndBefore(MakeRename(), step);
		const uint32 moved = CountAsBefore("RockX");
		Git.StashAll();
		EXPECT_FALSE(Start()) << "the files are neither moved nor lost";
		EXPECT_NE(Error.Find("in Git's stash"), FStringView::NotFound) << Error.CStr();
		EXPECT_FALSE(Retry());
		EXPECT_TRUE(Abandon()) << Error.CStr();
		EXPECT_EQ(Report.Apart, moved % 2u);
		EXPECT_TRUE(Git.Pop()) << "a file is in the way of the stash";
		EXPECT_EQ(CountAsBefore("RockX"), moved);

		SetBack();
		EndBefore(MakeRename(), step);
		Git.StashAll();
		EXPECT_TRUE(Git.Pop());
		EXPECT_TRUE(Abandon()) << Error.CStr();
		EXPECT_EQ(Report.Apart, 0u);
		EXPECT_EQ(CountAsBefore("RockX"), moved + moved % 2u);
	}
}

// Another file is where the meta would go: nobody writes over it.
TEST_F(OpHandedOnTest_T, AMetaDoesNotFollowItsAssetOverAnotherFile)
{
	SetBack();
	EndBefore(MakeRename(), 2u);
	ASSERT_TRUE(Tree->Exists(GetFile("RockX", 0u)) && Tree->Exists(GetMeta("Rock", 0u)));
	Tree->Write(GetMeta("RockX", 0u), "guid: чужа");
	EXPECT_TRUE(Abandon()) << Error.CStr();
	EXPECT_EQ(Tree->Read(GetMeta("RockX", 0u)), "guid: чужа");
	EXPECT_EQ(Tree->Read(GetMeta("Rock", 0u)), GetSettings(0u));
}

// A copy that was never made has nothing for a meta to go with.
TEST_F(OpHandedOnTest_T, NewMetasComeBackOnlyWithTheirAssets)
{
	for (const uint32 step : { 1u, 2u, 3u, 4u, 5u })
	{
		SCOPED_TRACE(step);
		SetBack();
		Git.Commit();
		EndBefore(MakeDuplicates(), step);
		std::set<uint32> made;
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			if (Tree->Exists(GetFile("RockX", asset)))
			{
				made.insert(asset);
			}
		}
		Git.Clean();
		EXPECT_TRUE(Abandon()) << Error.CStr();
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			SCOPED_TRACE(asset);
			EXPECT_EQ(Tree->Exists(GetFile("RockX", asset)), made.contains(asset));
			EXPECT_EQ(Tree->Exists(GetMeta("RockX", asset)), made.contains(asset));
		}
	}
}

// What the row says that "Retry" and "Abandon" both bring back is what the test above finds there.
TEST_F(OpHandedOnTest_T, NobodyPromisesAMetaThatDoesNotComeBack)
{
	std::set<bool> seen;
	for (const uint32 step : { 2u, 3u, 4u, 5u })
	{
		SCOPED_TRACE(step);
		SetBack();
		Git.Commit();
		SAssetOp op = MakeDuplicates();
		std::swap(op.Steps[1], op.Steps[2]);   // a meta first, as the commands write them
		EndBefore(op, step);
		bool bLone = false;
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			bLone |= Tree->Exists(GetMeta("RockX", asset)) && !Tree->Exists(GetFile("RockX", asset));
		}
		Git.Clean();
		EXPECT_FALSE(Start());
		constexpr FStringView kGone = "files that it had written are gone";
		EXPECT_TRUE(Error.View().StartsWith(kGone)) << Error.CStr();
		EXPECT_EQ(Error == kGone, bLone) << Error.CStr();
		seen.insert(bLone);
	}
	EXPECT_EQ(seen.size(), 2u) << "one of the two never came about";

	// Metas that were written over, as "Use its settings" does it, whose files a command has taken with them.
	for (const bool bFilesStay : { false, true })
	{
		SCOPED_TRACE(bFilesStay);
		SetBack();
		std::vector<SAssetOpStep> steps;
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			steps.push_back(RewriteStep(
				GetMeta("Rock", asset), FString::Format("{}{}", GetSettings(asset), FStringView(kAlias)),
				GetSettings(asset)));
		}
		EndBefore(MakeOp(std::move(steps)), 1u);
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			platform::RemoveFile(Tree->Abs(GetMeta("Rock", asset)));
			if (!bFilesStay)
			{
				platform::RemoveFile(Tree->Abs(GetFile("Rock", asset)));
			}
		}
		EXPECT_FALSE(Start());
		EXPECT_EQ(Error == "files that it had written are gone", !bFilesStay) << Error.CStr();
		EXPECT_TRUE(Abandon()) << Error.CStr();
		EXPECT_EQ(Tree->Exists(GetMeta("Rock", 0u)), bFilesStay);
	}
}

TEST_F(OpHandedOnTest_T, MetasOfADeletionThatIsTakenBackComeBackOnlyWithTheirAssets)
{
	for (const uint32 step : { 1u, 2u, 3u, 4u })
	{
		SCOPED_TRACE(step);
		SetBack();
		EndBefore(RunAndInvert(MakeDeletion()), step);
		Git.Clean();
		EXPECT_TRUE(Abandon()) << Error.CStr();
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			EXPECT_EQ(Tree->Exists(GetFile("Rock", asset)), Tree->Exists(GetMeta("Rock", asset))) << asset;
		}
		CloseEditor();
		EXPECT_EQ(CountInBin(), 2u * kAssets);
	}
}

// `git reset --hard; git clean -fd` with older metas in the commit: what the rename wrote is newer than what is at the old
// place, and has no asset at the new one.
TEST_F(OpHandedOnTest_T, AMetaIsNotPutBackAtTheNewPlaceWhileItsAssetIsAtTheOldOne)
{
	for (uint32 asset = 0u; asset < kAssets; ++asset)
	{
		platform::RemoveFile(Tree->Abs(GetMeta("Rock", asset)));
		Tree->Write(GetMeta("Rock", asset), GetOldSettings(asset));
	}
	Git.Commit();
	for (uint32 asset = 0u; asset < kAssets; ++asset)
	{
		platform::RemoveFile(Tree->Abs(GetMeta("Rock", asset)));
		Tree->Write(GetMeta("Rock", asset), GetSettings(asset));
	}
	const SAssetOp op = MakeRename();
	EndBefore(op, 7u);
	Git.Reset();
	Git.Clean();
	EXPECT_TRUE(Abandon()) << Error.CStr();
	for (uint32 asset = 0u; asset < kAssets; ++asset)
	{
		EXPECT_FALSE(Tree->Exists(GetMeta("RockX", asset)));
		EXPECT_EQ(Tree->Read(GetFile("Rock", asset)), GetPicture(asset));
		EXPECT_EQ(Tree->Read(GetMeta("Rock", asset)), GetOldSettings(asset));
	}
	CloseEditor();
	const std::vector<FString> texts = FindTexts();
	for (uint32 asset = 0u; asset < kAssets; ++asset)
	{
		EXPECT_TRUE(std::ranges::contains(texts, GetSettings(asset))) << "the settings that nobody had committed";
	}
}

// ---- All of them ----


namespace
{
enum class State_E : uint8
{
	New,         // nobody has committed the files
	Committed,   // as they are
	Changed      // and changed since
};


enum class Verb_E : uint8
{
	Delete,
	Rename,
	Duplicate,
	UndoOfDelete,
	UndoOfRename
};


enum class Event_E : uint8
{
	None,
	Clean,
	Reset,
	ResetAndClean,
	Stash
};


constexpr const char* kVerbNames[] = { "Delete", "Rename", "Duplicate", "UndoOfDelete", "UndoOfRename" };
constexpr const char* kStateNames[] = { "New", "Committed", "Changed" };
constexpr const char* kEventNames[] = { "None", "Clean", "Reset", "ResetAndClean", "Stash" };


class OpHandedOnEventsTest_T
	: public OpHandedOnTest_T
	, public ::testing::WithParamInterface<std::tuple<Verb_E, State_E, Event_E>>
{
protected:
	void Prepare (State_E State)
	{
		SetBack();
		Report = SAssetWriteReport();
		if (State == State_E::Changed)
		{
			WriteAnew(&GetOldPicture, &GetOldSettings);
		}
		if (State != State_E::New)
		{
			Git.Commit();
		}
		if (State == State_E::Changed)
		{
			WriteAnew(&GetPicture, &GetSettings);
		}
	}

	void WriteAnew (FString (*Picture)(uint32), FString (*Settings)(uint32)) const
	{
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			platform::RemoveFile(Tree->Abs(GetFile("Rock", asset)));
			platform::RemoveFile(Tree->Abs(GetMeta("Rock", asset)));
			Tree->Write(GetFile("Rock", asset), Picture(asset));
			Tree->Write(GetMeta("Rock", asset), Settings(asset));
		}
	}

	[[nodiscard]] SAssetOp Make (Verb_E Verb)
	{
		switch (Verb)
		{
			case Verb_E::Delete: return MakeDeletion();
			case Verb_E::Rename: return MakeRename();
			case Verb_E::Duplicate: return MakeDuplicates();
			case Verb_E::UndoOfDelete: return RunAndInvert(MakeDeletion());
			case Verb_E::UndoOfRename: return RunAndInvert(MakeRename());
		}
		return {};
	}

	void Play (Event_E Event)
	{
		if (Event == Event_E::Reset || Event == Event_E::ResetAndClean)
		{
			Git.Reset();
		}
		if (Event == Event_E::Clean || Event == Event_E::ResetAndClean)
		{
			Git.Clean();
		}
		if (Event == Event_E::Stash)
		{
			Git.StashAll();
		}
	}

	// Which of the files' bytes from before the operation are anywhere at all.
	[[nodiscard]] std::set<FString> FindHeld () const
	{
		const std::vector<FString> texts = FindTexts();
		std::set<FString> held;
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			for (const FString& text : { GetPicture(asset), GetSettings(asset) })
			{
				if (std::ranges::any_of(texts, [&] (const FString& Text) { return Text.StartsWith(text); }))
				{
					held.insert(text);
				}
			}
		}
		return held;
	}

	// File: FindApart's.
	[[nodiscard]] bool IsWholeInTheOtherFolder (const FString& File) const
	{
		const FString name(GetMetaSource(File).value_or(File));
		const bool bMoved = name.View().StartsWith("RockX/");
		const FString other =
			FString::Format("/Project/{}/{}", bMoved ? "Rock" : "RockX", name.RightChop(bMoved ? 6u : 5u));
		return Tree->Exists(other) && Tree->Exists(other + ".meta");
	}

	// Each meta has the identity of the picture beside it.
	void ExpectIdentities (bool bCopies) const
	{
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			for (const FStringView folder : { "Rock", "RockX" })
			{
				if (Tree->Exists(GetMeta(folder, asset)))
				{
					const FString wanted =
						bCopies && folder == "RockX" ? FString::Format("guid: нова {}", asset) : GetOldSettings(asset);
					EXPECT_TRUE(Tree->Read(GetMeta(folder, asset)).StartsWith(wanted))
						<< GetMeta(folder, asset).CStr() << ": " << Tree->Read(GetMeta(folder, asset)).CStr();
				}
			}
		}
	}
};
}


TEST_P(OpHandedOnEventsTest_T, NothingIsLostAndEachAssetKeepsItsMeta)
{
	const auto [verb, state, event] = GetParam();
	const auto countSteps = [&]
	{
		Prepare(state);
		return static_cast<uint32>(Make(verb).Steps.size());
	};
	const uint32 steps = countSteps();
	for (uint32 step = 0u; step <= steps; ++step)
	{
		for (const bool bStart : { true, false })
		{
			for (const bool bRetry : { true, false })
			{
				Prepare(state);
				EndBefore(Make(verb), step);
				if (!Tree->Writer->GetUnfinished().has_value())
				{
					continue;   // fewer steps than planned, and all of them done
				}
				const std::set<FString> apartInStash = event == Event_E::Stash ? FindApart() : std::set<FString>();
				Play(event);
				const std::set<FString> held = FindHeld();
				FString story = FString::Format(
					"before step {}, {}{}", step, bStart ? "start, " : "", bRetry ? "retry" : "abandon");
				if (!bStart || !Start())
				{
					bool bOver = bRetry ? Retry() : Abandon();
					if (!bOver && Git.HasStash())
					{
						story.AppendFormat(", refused: '{}'", Error);
						EXPECT_NE(Error.Find("git stash pop"), FStringView::NotFound) << story.CStr();
						EXPECT_TRUE(Git.Pop()) << story.CStr();
						bOver = bRetry ? Retry() : Abandon();
					}
					EXPECT_TRUE(bOver) << story.CStr() << ": " << Error.CStr();
				}
				else
				{
					story += ", which finished it";
				}
				SCOPED_TRACE(story.CStr());
				EXPECT_FALSE(Tree->Writer->GetUnfinished().has_value());
				const bool bEndedBesideStash = Git.HasStash();
				if (bEndedBesideStash)
				{
					EXPECT_TRUE(Git.Pop()) << "a file is in the way of the stash";
				}
				CloseEditor();
				const std::set<FString> apart = FindApart();
				const bool bMoves = verb == Verb_E::Rename || verb == Verb_E::UndoOfRename;
				if (bEndedBesideStash && bMoves && !bRetry)
				{
					EXPECT_EQ(apart.size(), 2u * Report.Apart);
				}
				const std::set<FString> heldAfter = FindHeld();
				for (const FString& text : held)
				{
					EXPECT_TRUE(heldAfter.contains(text)) << "lost: " << text.CStr();
				}
				for (const FString& file : apart)
				{
					// What the stash took comes back as it stood. And where git has put back the committed files of an asset that
					// had moved, or a half of it, the asset is whole there.
					if ((bEndedBesideStash && apartInStash.contains(file)) || (bMoves && IsWholeInTheOtherFolder(file)))
					{
						continue;
					}
					ADD_FAILURE() << "apart: " << file.CStr();
				}
				ExpectIdentities(verb == Verb_E::Duplicate);
			}
		}
	}
}

INSTANTIATE_TEST_SUITE_P(
	Events,
	OpHandedOnEventsTest_T,
	::testing::Combine(
		::testing::Values(
			Verb_E::Delete,
			Verb_E::Rename,
			Verb_E::Duplicate,
			Verb_E::UndoOfDelete,
			Verb_E::UndoOfRename),
		::testing::Values(State_E::New, State_E::Committed, State_E::Changed),
		::testing::Values(Event_E::None, Event_E::Clean, Event_E::Reset, Event_E::ResetAndClean, Event_E::Stash)),
	[] (const ::testing::TestParamInfo<OpHandedOnEventsTest_T::ParamType>& Info)
{
	return (::testing::Message() << kVerbNames[static_cast<size_t>(std::get<0>(Info.param))] << "_"
		<< kStateNames[static_cast<size_t>(std::get<1>(Info.param))] << "_"
		<< kEventNames[static_cast<size_t>(std::get<2>(Info.param))]).GetString();
});


// ---- An asset and its meta ----

// Somebody deletes a meta that a rename has not come to, or has moved already: the operation that ends puts it beside its file,
// as it is at that place.
TEST_F(OpHandedOnTest_T, AnAssetGetsItsMetaWhereTheOperationLeavesIt)
{
	for (const Way_E way : { Way_E::Start, Way_E::Retry, Way_E::Abandon })
	{
		for (const uint32 step : { 1u, 3u })
		{
			SCOPED_TRACE(FString::Format("way {}, step {}", static_cast<int>(way), step).CStr());
			SetBack();
			EndBefore(MakeRename(), step);
			const uint32 asset = kAssets - 1u;
			ASSERT_TRUE(platform::RemoveFile(Tree->Abs(GetMeta("Rock", asset))));
			EXPECT_TRUE(way == Way_E::Start ? Start() : way == Way_E::Retry ? Retry() : Abandon()) << Error.CStr();
			const bool bMoved = way != Way_E::Abandon;
			EXPECT_EQ(Tree->Read(GetFile(bMoved ? "RockX" : "Rock", asset)), GetPicture(asset));
			EXPECT_EQ(
				Tree->Read(GetMeta(bMoved ? "RockX" : "Rock", asset)),
				bMoved ? FString::Format("{}{}", GetSettings(asset), FStringView(kAlias)) : GetSettings(asset));
			EXPECT_FALSE(Tree->Exists(GetMeta(bMoved ? "Rock" : "RockX", asset)));
			if (way == Way_E::Retry)
			{
				EXPECT_TRUE(Report.Changed.empty()) << "it is not left as it was";
				EXPECT_EQ(std::ranges::count(Report.Results, AssetStepResult_E::Skipped), 0);
			}
			if (way == Way_E::Abandon)
			{
				EXPECT_TRUE(std::ranges::contains(Report.PutBack, GetMeta("Rock", asset)));
				EXPECT_FALSE(std::ranges::contains(Report.Gone, GetMeta("Rock", asset)));
			}
			CloseEditor();
			EXPECT_TRUE(ReadAll(Tree->Tree.ProjectDir() / "Local/Assets/Undo").empty());
		}
	}
}

// The same beside an operation that is at work: whoever finds the meta gone at its turn leaves it, and it comes at the end.
TEST_F(OpHandedOnTest_T, AnAssetGetsItsMetaThatWasDeletedBesideTheOperation)
{
	for (const Way_E way : { Way_E::Run, Way_E::Start, Way_E::Retry, Way_E::Abandon })
	{
		uint32 came = 0u;
		for (uint32 look = 1u; came + 1u == look; ++look)
		{
			SCOPED_TRACE(FString::Format("way {}, look {}", static_cast<int>(way), look).CStr());
			SetBack();
			const SAssetOp op = MakeRename();
			if (way != Way_E::Run)
			{
				EndBefore(op, 1u);
			}
			const uint32 asset = kAssets - 1u;
			Git.Command = [&]
			{
				++came;
				platform::RemoveFile(Tree->Abs(GetMeta("Rock", asset)));
				platform::RemoveFile(Tree->Abs(GetMeta("RockX", asset)));
			};
			Git.LooksBefore = look;
			FString why;
			if (way == Way_E::Run)
			{
				ASSERT_TRUE(KeepForUndo(op, Tree->Mounts, GetFolder(op), why)) << why.CStr();
				if (Tree->Writer->Run(op, Report).Error != EVcsError::None && !Report.bChangedDisk
					&& !Tree->Writer->GetUnfinished().has_value())
				{
					// It has written nothing, but for the meta of a file that it had moved there and back.
					const bool bBack = std::ranges::contains(Report.PutBack, GetMeta("Rock", asset));
					EXPECT_EQ(CountAsBefore("Rock"), 2u * kAssets - (bBack ? 0u : 1u));
					continue;
				}
			}
			else
			{
				(void)(way == Way_E::Start ? Start() : way == Way_E::Retry ? Retry() : Abandon());
			}
			Git.LooksBefore = 0u;
			if (Tree->Writer->GetUnfinished().has_value())
			{
				EXPECT_TRUE(Retry()) << Error.CStr();
			}
			const std::set<FString> apart = FindApart();
			EXPECT_TRUE(apart.empty()) << apart.begin()->CStr();
		}
	}
}

// An undo that was to make a file and its meta again has not come to them, and a command has brought back the file alone. Whoever
// abandons the undo gets nothing written, and one that gives itself up writes nothing either.
TEST_F(OpHandedOnTest_T, AMetaThatWasNotMadeYetIsNotMadeForSomebodysFile)
{
	for (const bool bMade : { false, true })
	{
		SCOPED_TRACE(bMade);
		SetBack();
		EndBefore(RunAndInvert(MakeDeletion()), bMade ? 1u + 2u * kAssets : 1u);   // the folder comes first
		if (bMade)
		{
			ASSERT_TRUE(platform::RemoveFile(Tree->Abs(GetMeta("Rock", 0u))));
		}
		else
		{
			Tree->Write(GetFile("Rock", 0u), GetPicture(0u));
		}
		EXPECT_TRUE(Abandon()) << Error.CStr();
		EXPECT_EQ(Tree->Read(GetFile("Rock", 0u)), GetPicture(0u));
		EXPECT_EQ(Tree->Exists(GetMeta("Rock", 0u)), bMade);
	}
}

// The undo of a move has brought the first file back to where git knows it, and a command takes its meta from the other place. The
// file goes back to that one, and the meta with it.
TEST_F(OpHandedOnTest_T, WhoGivesUpWithTheFirstFileBringsBackItsMetaToo)
{
	uint32 came = 0u;
	uint32 whole = 0u;
	for (uint32 look = 1u; came + 1u == look; ++look)
	{
		SCOPED_TRACE(look);
		SetBack();
		Git.Commit();
		const SAssetOp undo = RunAndInvert(MakeRename());
		FString why;
		ASSERT_TRUE(KeepForUndo(undo, Tree->Mounts, GetFolder(undo), why)) << why.CStr();
		Git.Command = [&]
		{
			++came;
			Git.Clean();
		};
		Git.LooksBefore = look;
		const SAssetCommandResult result = RunAssetOp(*Tree->Writer, undo, true);
		Git.LooksBefore = 0u;
		if (Tree->Writer->GetUnfinished().has_value() || !Tree->Exists(GetFile("RockX", 0u)))
		{
			continue;
		}
		whole += std::ranges::contains(result.Report.PutBack, GetMeta("RockX", 0u)) ? 1u : 0u;
		EXPECT_TRUE(Tree->Exists(GetMeta("RockX", 0u))) << result.Vcs.Message.CStr();
		EXPECT_FALSE(std::ranges::contains(result.Report.Gone, GetMeta("RockX", 0u)));
	}
	EXPECT_GE(whole, 1u);
}

// Somebody has made a file where a moved one had been, and the moved one lost its meta. That is not the meta of both.
TEST_F(OpHandedOnTest_T, AFileAtTheOldPlaceOfAMovedAssetDoesNotGetItsMeta)
{
	for (const Way_E way : { Way_E::Retry, Way_E::Abandon })
	{
		SCOPED_TRACE(static_cast<int>(way));
		SetBack();
		EndBefore(MakeRename(), 1u + 3u * kAssets);
		ASSERT_TRUE(platform::MakeFolder(Tree->Abs("/Project/Rock")));
		Tree->Write(GetFile("Rock", 0u), "чужа");
		ASSERT_TRUE(platform::RemoveFile(Tree->Abs(GetMeta("RockX", 0u))));
		Tree->Writer = Tree->MakeWriter();   // beside a VCS that changes no files nobody looks for lost ones on the way
		EXPECT_TRUE(way == Way_E::Retry ? Retry() : Abandon()) << Error.CStr();
		EXPECT_EQ(Tree->Read(GetFile("Rock", 0u)), "чужа");
		EXPECT_FALSE(Tree->Exists(GetMeta("Rock", 0u)));
		EXPECT_TRUE(Tree->Read(GetMeta("RockX", 0u)).StartsWith(GetSettings(0u)));
	}
}

// The meta is written before its file, and moves after it. Whoever ends such an operation has nothing for the meta to go with.
TEST_F(OpHandedOnTest_T, AMetaWhoseAssetIsNowhereGoesToTheBin)
{
	{
		SCOPED_TRACE("a copy that has not come");
		EndBefore(MakeDuplicates(), 1u + kAssets);
		ASSERT_TRUE(Tree->Exists(GetMeta("RockX", 0u)) && !Tree->Exists(GetFile("RockX", 0u)));
		EXPECT_TRUE(Abandon()) << Error.CStr();
		EXPECT_FALSE(Tree->Exists(GetMeta("RockX", 0u)));
		EXPECT_TRUE(IsInBin("guid: нова 0"));
		EXPECT_EQ(Report.LoneMetas, (std::vector<FString> { GetMeta("RockX", 0u), GetMeta("RockX", 1u) }));
		EXPECT_TRUE(Report.PutBack.empty());
		EXPECT_EQ(DescribeLeft(Report), "2 .meta files are in the Recycle Bin, because their files are gone");
	}
	for (const Way_E way : { Way_E::Start, Way_E::Retry })
	{
		SCOPED_TRACE(FString::Format("a file that was deleted beside the move, way {}", static_cast<int>(way)).CStr());
		SetBack();
		EndBefore(MakeRename(), 1u);
		ASSERT_TRUE(platform::RemoveFile(Tree->Abs(GetFile("Rock", 0u))));
		(void)(way == Way_E::Start ? Start() : Retry());
		CloseEditor();
		EXPECT_FALSE(Tree->Exists(GetFile("RockX", 0u)));
		EXPECT_TRUE(FindApart().empty()) << "no meta stands alone";
		EXPECT_TRUE(std::ranges::contains(FindTexts(), GetSettings(0u))) << "nor are the settings gone";
	}
}

// A process that ends between a step and the note of it leaves a journal that knows one step less.
TEST_F(OpHandedOnTest_T, AMetaGoesWithItsAssetWhenTheNoteOfTheLastStepIsLost)
{
	const auto endUnnoted = [&] (const SAssetOp& Op, uint32 Step)
	{
		EndBefore(Op, Step);
		ASSERT_TRUE(COpJournal(Tree->Writer->GetJournalPath()).Note(Op.Id, Step - 1u, false));
	};
	{
		SCOPED_TRACE("an asset that was deleted");
		endUnnoted(MakeDeletion(), 1u);
		ASSERT_TRUE(!Tree->Exists(GetFile("Rock", 0u)) && Tree->Exists(GetMeta("Rock", 0u)));
		EXPECT_TRUE(Abandon()) << Error.CStr();
		EXPECT_FALSE(Tree->Exists(GetMeta("Rock", 0u)));
		EXPECT_TRUE(IsInBin(GetPicture(0u)) && IsInBin(GetSettings(0u)));
		EXPECT_EQ(Report.LoneMetas, std::vector<FString> { GetMeta("Rock", 0u) });
		EXPECT_TRUE(Tree->Exists(GetFile("Rock", 1u)) && Tree->Exists(GetMeta("Rock", 1u)));
	}
	{
		SCOPED_TRACE("a meta that was written before its file");
		SetBack();
		endUnnoted(MakeDuplicates(), 2u);
		ASSERT_TRUE(Tree->Exists(GetMeta("RockX", 0u)) && !Tree->Exists(GetFile("RockX", 0u)));
		EXPECT_TRUE(Abandon()) << Error.CStr();
		EXPECT_FALSE(Tree->Exists(GetMeta("RockX", 0u)));
		EXPECT_EQ(Report.LoneMetas, std::vector<FString> { GetMeta("RockX", 0u) });
	}
}

// Of a meta that somebody has saved since, and of one whose file the stash has, nobody can say that it is left over.
TEST_F(OpHandedOnTest_T, AMetaThatSomebodyNeedsYetStaysWhereItIs)
{
	{
		SCOPED_TRACE("saved since");
		EndBefore(MakeDuplicates(), 1u + kAssets);
		Tree->Write(GetMeta("RockX", 0u), "guid: нова 0; їхні налаштування");
		EXPECT_TRUE(Abandon()) << Error.CStr();
		EXPECT_EQ(Tree->Read(GetMeta("RockX", 0u)), "guid: нова 0; їхні налаштування");
		EXPECT_EQ(Report.LoneMetas, std::vector<FString> { GetMeta("RockX", 1u) });
	}
	{
		SCOPED_TRACE("its file is in the stash");
		SetBack();
		EndBefore(MakeDuplicates(), 2u + kAssets);
		const std::filesystem::path file = Tree->Abs(GetFile("RockX", 0u));
		ASSERT_TRUE(platform::Stat(file).has_value());
		Git.Stash.emplace(file, GetPicture(0u));
		ASSERT_TRUE(platform::RemoveFile(file));
		EXPECT_TRUE(Abandon()) << Error.CStr();
		EXPECT_EQ(Tree->Read(GetMeta("RockX", 0u)), "guid: нова 0");
		EXPECT_EQ(Report.LoneMetas, std::vector<FString> { GetMeta("RockX", 1u) });
		EXPECT_TRUE(Git.Pop());
		EXPECT_TRUE(FindApart().empty());
	}
}

// ---- What a person hears of it ----

// The file has somebody's own text by now, and what it held before is in the undo folder alone.
TEST_F(OpHandedOnTest_T, WhatOnlyTheUndoFolderHasIsNamedHoweverTheOperationEnds)
{
	for (const Way_E way : { Way_E::Run, Way_E::Retry, Way_E::Abandon })
	{
		SCOPED_TRACE(static_cast<int>(way));
		SetBack();
		const FString meta = GetMeta("Rock", 0u);
		const SAssetOp op =
			MakeOp({ WriteStep("/Project/n.txt", "нове"), RewriteStep(meta, "guid: 0; інша", GetSettings(0u)) });
		const auto save = [&]
		{
			platform::RemoveFile(Tree->Abs(meta));
			Tree->Write(meta, "guid: 0; чужа");
		};
		if (way == Way_E::Run)
		{
			// It is planned, its files are kept, and then the meta changes: the command gives up before its first file.
			FString why;
			ASSERT_TRUE(KeepForUndo(op, Tree->Mounts, GetFolder(op), why)) << why.CStr();
			save();
			EXPECT_NE(Tree->Writer->Run(op, Report).Error, EVcsError::None);
			EXPECT_FALSE(Report.bLeftUnfinished);
		}
		else
		{
			EndBefore(op, 0u);
			save();
			EXPECT_TRUE(way == Way_E::Retry ? Retry() : Abandon()) << Error.CStr();
		}
		ASSERT_EQ(Report.Kept.size(), 1u);
		EXPECT_EQ(Report.Kept.front().Path, meta);
		EXPECT_EQ(Repository_T::ReadText(Tree->Tree.ProjectDir() / Report.Kept.front().File.ToPath()), GetSettings(0u));
		const FString folder =
			FString::FromPath(GetFolder(op).lexically_relative(Tree->Tree.ProjectDir()), EPathStyle::Generic);
		EXPECT_TRUE(
			DescribeLeft(Report).EndsWith(FString::Format("1 file as it was before is nowhere but in '{}'", folder)))
			<< DescribeLeft(Report).CStr();
		const std::vector<LeftFile_D> left = ListLeft(Report);
		ASSERT_FALSE(left.empty());
		EXPECT_EQ(left.back().Path, meta);
		EXPECT_EQ(
			left.back().Why,
			FString::Format("'{}' as it was before is nowhere but in '{}'", meta, Report.Kept.front().File));
	}
}

// A verb without the editor says it as well, among its problems.
TEST_F(OpHandedOnTest_T, AVerbNamesWhatOnlyTheUndoFolderHas)
{
	const FString meta = GetMeta("Rock", 0u);
	uint32 named = 0u;
	uint32 came = 0u;
	for (uint32 look = 1u; came + 1u == look; ++look)
	{
		SCOPED_TRACE(look);
		SetBack();
		const SAssetOp op = MakeRename();
		Git.Command = [&]
		{
			++came;
			Git.Clean();
		};
		Git.LooksBefore = look;
		const SAssetCommandResult result = RunAssetOp(*Tree->Writer, op, true);
		Git.LooksBefore = 0u;
		if (Tree->Writer->GetUnfinished().has_value())
		{
			continue;
		}
		CloseEditor();
		const size_t kept = ReadAll(Tree->Tree.ProjectDir() / "Local/Assets/Undo").size();
		const auto told = std::ranges::count_if(result.Problems, [] (const SDiagnostic& Problem)
		{
			return Problem.Message.Contains(" as it was before is nowhere but in 'Local/Assets/Undo/");
		});
		EXPECT_EQ(told != 0, kept != 0u) << result.Vcs.Message.CStr();
		named += told != 0 ? 1u : 0u;
	}
	EXPECT_GE(named, 1u);
}

// What a folder said of its files outlives the operation whose log nobody can read, and gets more beside it.
TEST_F(OpHandedOnTest_T, ADamagedJournalAddsToWhatAnUndoFolderSays)
{
	const SAssetOp op = MakeRename();
	LeaveOnlyCopy(op);
	ASSERT_TRUE(platform::WriteFileText(GetFolder(op) / "78", "друга"));
	SOpJournalEntry entry;
	entry.Op = op;
	std::vector<uint8> bytes = EncodeOpJournalBegin(entry);
	const std::optional<record_frames::SFrame> begin = record_frames::ReadFrame(bytes, 0u);
	ASSERT_TRUE(begin.has_value());
	bytes[begin->Size + record_frames::FrameHeaderBytes + 3u] ^= 0x20u;   // the first step; the others are whole
	ASSERT_TRUE(platform::MakeFolder(Tree->Writer->GetJournalPath().parent_path()));
	ASSERT_TRUE(platform::WriteFileBytes(Tree->Writer->GetJournalPath(), bytes));
	EXPECT_TRUE(Abandon()) << Error.CStr();
	const FString note = Repository_T::ReadText(GetFolder(op) / "only-here.txt");
	EXPECT_TRUE(note.Contains("77\tContent/Rock/була.png")) << note.CStr();
	EXPECT_TRUE(note.Contains("78")) << note.CStr();
	CloseEditor();
	EXPECT_TRUE(std::ranges::contains(FindTexts(), FString(kOnly)));
}

// ---- What a person reads of it ----

#if FRT_WITH_DEV_TOOLS
namespace
{
using frt::test::files::Files_D;
using frt::test::files::FileWorld_T;
using frt::test::files::MakeCommand;
using frt::test::files::OfPath;

constexpr FStringView kWeapons = "/Project/Зброя";   // three assets and their metas

// The deletion of the folder, as the editor plans it, whose process ended before the step Step.
void LeaveADeletionUnfinished (FileWorld_T& World, uint32 Step)
{
	std::vector<SAssetOpStep> steps;
	for (const auto& [path, bytes] : World.Capture())
	{
		if (path.View().StartsWith(kWeapons) && !path.View().EndsWith('/'))
		{
			steps.push_back(FileStep(EAssetOpStep::Trash, path, bytes));
		}
	}
	steps.push_back(PathStep(EAssetOpStep::RemoveEmptyFolder, kWeapons));
	const SAssetOp op = MakeOp(std::move(steps));
	const std::unique_ptr<CAssetWriter> writer = World.Tree.MakeWriter(true, &World.Tree.Vcs);
	FString why;
	ASSERT_TRUE(KeepForUndo(op, World.Tree.Mounts, GetUndoFolder(writer->GetOwnerRoot(), op.Id), why)) << why.CStr();
	writer->SetStopAfterStepForTest(Step);
	SAssetWriteReport report;
	EXPECT_NE(writer->Run(op, report).Error, EVcsError::None);
	EXPECT_TRUE(report.bLeftUnfinished);
}
}


// `git stash` in the middle of a move, "Abandon", `git stash pop`: one asset is at the new place then and its meta at the old one.
// Whoever abandons is told so before. After the pop the settings are still there and the list of problems names both halves, but
// the file has a meta of its own by then.
TEST(OpHandedOnMessagesTest, WhoAbandonsBesideAStashIsToldThatAnAssetWillStandApart)
{
	FileWorld_T world("Половинки");
	world.WriteProject();
	world.Open();
	const Files_D before = world.Capture();
	Files_D stashed;
	world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 1u, 60000u });
	world.Tree.Vcs.SetBetweenMoves([&] (size_t File)
	{
		if (File != 3u)
		{
			return;
		}
		std::vector<FString> places;
		for (const auto& [path, bytes] : world.Capture())
		{
			if ((path.View().StartsWith(kWeapons) || path.View().StartsWith("/Project/Каміння"))
				&& !path.View().EndsWith('/'))
			{
				stashed.emplace(path, bytes);
				places.push_back(FString::FromPath(world.Tree.Abs(path)));
				platform::RemoveFile(world.Tree.Abs(path));
			}
		}
		world.Tree.Vcs.SetPutAway(places);
		world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 2u, 60000u });
	});
	(void)world.Run(MakeCommand(AssetCommandKind_E::Move, { OfPath(kWeapons, "/Project/Каміння") }));
	world.Tree.Vcs.SetBetweenMoves(nullptr);
	ASSERT_EQ(stashed.size(), 6u);
	const AssetCommandOutcome_D ended =
		world.Run(MakeCommand(AssetCommandKind_E::AbandonOperation, { OfPath("/Project") }));
	EXPECT_EQ(ended.State, AssetCommandState_E::Applied) << FileWorld_T::Describe(ended).CStr();
	EXPECT_TRUE(ended.Text.EndsWith(
		" After \"git stash pop\", 1 asset will stand apart from its .meta: taking the files out first and then "
		"abandoning would have joined them."))
		<< ended.Text.CStr();
	EXPECT_TRUE(world.Commands->GetStatus().bWarns);

	for (const auto& [path, bytes] : stashed)
	{
		const std::filesystem::path file = world.Tree.Abs(path);
		ASSERT_TRUE(platform::MakeFolder(file.parent_path()) && platform::WriteFileText(file, bytes));
	}
	world.Tree.Vcs.SetPutAway({});
	world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 3u, 60000u });
	const FString all[] = { FString("/Project") };
	ASSERT_TRUE(world.Registry->ScanPathsSynchronous(all, 60.0));
	world.Settle();
	world.Settle();
	const FString oldMeta = FString(kWeapons) + "/Rifle.frt.meta";
	EXPECT_EQ(world.Tree.Read(oldMeta), before.at(oldMeta));
	EXPECT_TRUE(world.Tree.Exists("/Project/Каміння/Rifle.frt.meta"));
	const std::vector<FString> problems = world.GetProblems(ESeverity::Info);
	for (const FStringView part : {
		FStringView("The meta is kept, never deleted automatically"),
		FStringView("did it become '/Project/Каміння/Rifle.frt'?")
	})
	{
		EXPECT_TRUE(std::ranges::any_of(problems, [part] (const FString& Problem) { return Problem.Contains(part); }))
			<< FString(part).CStr();
	}
}

// A start that leaves a file as it is says so as a warning, and which ones when somebody asks.
TEST(OpHandedOnMessagesTest, AStartThatLeftFilesWarnsAndNamesThem)
{
	FileWorld_T world("Старт з попередженням");
	world.WriteProject();
	LeaveADeletionUnfinished(world, 1u);
	world.Tree.Write("/Project/Зброя/Rifle.frt", "$type: FilesTest.Weapon\nDamage: 7\n");
	world.Open();
	const AssetCommandStatus_D status = world.Commands->GetStatus();
	EXPECT_TRUE(status.Text.StartsWith("Finished what was interrupted: ")) << status.Text.CStr();
	EXPECT_TRUE(status.bOfStart);
	EXPECT_TRUE(status.bWarns) << status.Text.CStr();
	const AssetCommandOutcome_D& outcome = world.Commands->GetOutcome(status.Ticket);
	ASSERT_EQ(outcome.Problems.size(), 2u) << FileWorld_T::Describe(outcome).CStr() << ", the file and its meta";
	EXPECT_EQ(outcome.Problems[0].Subject, "/Project/Зброя/Rifle.frt");
	EXPECT_EQ(world.Tree.Read("/Project/Зброя/Rifle.frt"), "$type: FilesTest.Weapon\nDamage: 7\n");
}

// An editor that is closed tells nobody what its undo folders still have, and neither does one that had no time to. So each start
// says it, until the files are where they belong.
TEST(OpHandedOnMessagesTest, EveryStartNamesTheFolderThatStays)
{
	FileWorld_T world("Тека лишається");
	world.WriteProject();
	const std::filesystem::path root = world.Tree.Tree.ProjectDir();
	const std::filesystem::path folder = GetUndoFolder(root, SGuid::NewRandom());
	const FString name = FString::FromPath(folder.lexically_relative(root), EPathStyle::Generic);
	ASSERT_TRUE(platform::MakeFolder(folder));
	ASSERT_TRUE(platform::WriteFileText(folder / "0", "guid: 0"));
	ASSERT_TRUE(platform::WriteFileText(folder / "1", "картинка"));
	ASSERT_TRUE(platform::WriteFileText(
		folder / "only-here.txt",
		"These files are nowhere else.\n0\tContent/Зброя/Старий.png.meta\n1\tContent/Зброя/Старий.png\n"));
	for (uint32 start = 0u; start < 3u; ++start)
	{
		SCOPED_TRACE(start);
		world.Open();
		const std::vector<SDiagnostic>& left = world.Registry->GetRepairs()->GetLeftAtStart();
		ASSERT_EQ(left.size(), 1u);
		EXPECT_EQ(left[0].Severity, ESeverity::Warning);
		EXPECT_EQ(left[0].Subject, "/Project/Зброя/Старий.png");
		EXPECT_EQ(left[0].File, name);
		EXPECT_EQ(
			left[0].Message,
			FString::Format(
				"'{}' stays: it has the only copy of 'Content/Зброя/Старий.png' and 1 more, 1 file and 1 .meta in all",
				name));
		EXPECT_TRUE(world.Registry->GetRepairs()->GetFinishedAtStart().empty());
		const AssetCommandStatus_D status = world.Commands->GetStatus();
		EXPECT_EQ(status.Text, left[0].Message + ".");
		EXPECT_TRUE(status.bOfStart);
		EXPECT_TRUE(status.bWarns);
		EXPECT_EQ(world.Commands->GetOutcome(status.Ticket).Problems.size(), 1u);
		world.Close();
	}
	world.Tree.Write("/Project/Зброя/Старий.png", "картинка");
	world.Tree.Write("/Project/Зброя/Старий.png.meta", "guid: 0");
	world.Open();
	EXPECT_TRUE(world.Registry->GetRepairs()->GetLeftAtStart().empty());
	EXPECT_FALSE(platform::Stat(folder).has_value());
}

// Whoever closes the editor while it ends an operation has no list to look at any more: the log has it, also when the operation
// was over while the closing window was still drawn.
TEST(OpHandedOnMessagesTest, ClosingTheEditorLogsWhatWentIntoTheRecycleBin)
{
	for (const bool bOverBefore : { false, true })
	{
		SCOPED_TRACE(bOverBefore ? "the operation is over before the editor ends" : "the editor ends first");
		FileWorld_T world(bOverBefore ? "Кошик перед закриттям" : "Кошик при закритті");
		world.WriteProject();
		LeaveADeletionUnfinished(world, 1u);
		world.Tree.Vcs.SetLook({ VcsActivity_E::Rewriting, 1u, 0u });
		world.Open();
		CAssetRepairs& repairs = *world.Registry->GetRepairs();
		const std::vector<UnfinishedOp_D> lines = repairs.GetUnfinishedOps();
		ASSERT_EQ(lines.size(), 1u) << "git is at work: a start does not finish it";
		// As `git reset --hard` does: another file is there, and not the same one with other bytes.
		std::filesystem::remove(world.Tree.Abs("/Project/Зброя/Лук.frt"));
		world.Tree.Write("/Project/Зброя/Лук.frt", "$type: FilesTest.Weapon\nDamage: 7\n");
		world.Tree.Vcs.SetLook({ VcsActivity_E::Quiet, 2u, 60000u });
		(void)repairs.SubmitAbandon(lines[0].Mount, lines[0].Id, [] (const AssetOpOutcome_D&) {});
		repairs.Tick(world.Now);
		ASSERT_TRUE(repairs.IsWorking());
		const std::filesystem::path journal = GetOpJournalPath(world.Tree.Tree.ProjectDir());
		ASSERT_TRUE(test::WaitUntil([&] { return !platform::Stat(journal).has_value(); }, std::chrono::seconds(30)));
		std::vector<FString> said;
		{
			test::CLogCapture log;
			if (bOverBefore)
			{
				world.Settle(0u);
				EXPECT_TRUE(repairs.GetUnfinishedOps().empty());
			}
			world.Close();
			for (const test::CLogCapture::SEntry& entry : log.GetEntries())
			{
				if (entry.Text.Contains("in the Recycle Bin"))
				{
					said.push_back(entry.Text);
				}
			}
		}
		ASSERT_EQ(said.size(), 1u);
		EXPECT_EQ(
			said[0],
			"The deletion of /Project/Зброя (6 files): 1 file that had changed is in the Recycle Bin as it was before.");
	}
}
#endif
