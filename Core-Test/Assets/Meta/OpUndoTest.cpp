// The bytes an operation of the asset writer replaces or trashes, kept for its undo (Assets/Meta/OpUndo.h). First what the
// keeping rests on: a second name of a file (platform::LinkOrCopyFile) still has the old bytes after an atomic replace, a trip
// to the Recycle Bin and back and a git checkout, and loses them only to a program that writes into the file itself.
//
// Then the undo: each kind of step is undone, done again and undone again, and the tree is what it was byte for byte; an undo
// killed at any of its steps is finished by the next start, and has a redo all the same; a file that was saved since is not
// taken away with its asset, whenever it was saved; what somebody else had changed while the operation ran stays out of its
// undo, both halves of the asset; what was not kept, or was written into since, is said and nothing is written; of what is
// kept only the folders that an unfinished operation needs outlive a start.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Discovery/DiscoveryTestUtils.h"
#include "Assets/Meta/AssetWriterTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "Platform/RecycleBinTestUtils.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <random>
#include <utility>
#include <vector>

#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Meta/OpUndo.h"
#include "Containers/String.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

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
[[nodiscard]] FString ReadText (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes.has_value()
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), bytes->size()))
		: FString("(no file)");
}

[[nodiscard]] bool IsSameFile (const std::filesystem::path& One, const std::filesystem::path& Other)
{
	const std::optional<platform::SFileIdentity> identity = platform::GetFileIdentity(One);
	return identity.has_value() && identity == platform::GetFileIdentity(Other);
}

// "Core-Test --frt-test-child=write-in-place <file> <text>": writes text over the beginning of the file's own bytes, as a
// program does that saves without a temporary file.
int RunWriteInPlace (std::span<const FString> Arguments)
{
	if (Arguments.size() != 2u)
	{
		return 2;
	}
	std::fstream file(Arguments[0].ToPath(), std::ios::in | std::ios::out | std::ios::binary);
	file.write(Arguments[1].GetData(), static_cast<std::streamsize>(Arguments[1].Len()));
	file.close();
	return file ? 0 : 3;
}

const bool kbWriteInPlaceRegistered = test::RegisterChildMode("write-in-place", &RunWriteInPlace);

[[nodiscard]] int32 WriteInPlaceByAnotherProgram (const std::filesystem::path& File, FStringView Text)
{
	const std::vector<FString> arguments = {
		FString(test::ChildModeSwitch) + "write-in-place", FString::FromPath(File), FString(Text)
	};
	return test::RunProcess(platform::GetExecutablePath(), arguments).ExitCode;
}


// A file with its second name in another folder of the same volume, as an undo folder is to the content.
struct KeptFile_T
{
	explicit KeptFile_T (FStringView Name)
		: Tree("Друге ім'я")
	{
		std::random_device random;
		Stem = FString::Format("FRT Core-Test посилання {:08x}{:08x}", random(), random());
		Folder = Tree / "Вміст";
		File = Folder / FString(Stem + Name).ToPath();
		Kept = Tree / "Скасування" / FStringView("0").ToPath();
		EXPECT_TRUE(platform::MakeFolder(Folder));
		EXPECT_TRUE(platform::MakeFolder(Kept.parent_path()));
		EXPECT_TRUE(platform::WriteFileText(File, "old"));
		bool bLinked = false;
		FString error;
		EXPECT_TRUE(platform::LinkOrCopyFile(File, Kept, &error, &bLinked)) << error.CStr();
		EXPECT_TRUE(bLinked) << "the volume of %TEMP% has hard links";
		EXPECT_TRUE(IsSameFile(File, Kept));
	}

	test::discovery::CDiscoveryTree Tree;
	FString Stem;
	std::filesystem::path Folder;
	std::filesystem::path File;
	std::filesystem::path Kept;
};
}


TEST(OpUndoLinkTest, AReplacedFileLeavesItsOldBytesToTheSecondName)
{
	KeptFile_T kept(".txt");
	const std::filesystem::path temp = kept.Folder / "new.tmp";
	ASSERT_TRUE(platform::WriteFileText(temp, "new"));
	FString error;
	ASSERT_TRUE(platform::ReplaceFileAtomic(temp, kept.File, &error)) << error.CStr();
	EXPECT_EQ(ReadText(kept.File), "new");
	EXPECT_EQ(ReadText(kept.Kept), "old");
	EXPECT_FALSE(IsSameFile(kept.File, kept.Kept));

	// From now on nobody can reach the kept bytes through the file's own name, not even by writing in place.
	ASSERT_EQ(WriteInPlaceByAnotherProgram(kept.File, "NEW"), 0);
	EXPECT_EQ(ReadText(kept.File), "NEW");
	EXPECT_EQ(ReadText(kept.Kept), "old");
}

TEST(OpUndoLinkTest, ATripToTheRecycleBinAndBackLeavesTheSecondNameItsBytes)
{
	KeptFile_T kept(".txt");
	FString error;
	ASSERT_TRUE(platform::MoveToTrash(kept.File, &error)) << error.CStr();
	EXPECT_FALSE(platform::Stat(kept.File).has_value());
	EXPECT_EQ(ReadText(kept.Kept), "old");

	ASSERT_EQ(test::RestoreFromRecycleBin(kept.Stem, kept.Folder), 1u);
	EXPECT_EQ(ReadText(kept.File), "old");
	EXPECT_EQ(ReadText(kept.Kept), "old");
	// Restored by hand it is one file with two names again: what is written into it is written into the kept bytes.
	EXPECT_TRUE(IsSameFile(kept.File, kept.Kept));
	EXPECT_EQ(test::PurgeFromRecycleBin(kept.Stem, kept.Folder), 0u) << "nothing of it is left in the Bin";
}

TEST(OpUndoLinkTest, AGitCheckoutLeavesTheOldBytesToTheSecondName)
{
	const std::filesystem::path git = platform::FindOnPath("git");
	if (git.empty())
	{
		GTEST_SKIP() << "git is not on PATH";
	}
	KeptFile_T kept(".txt");
	const auto run = [&] (std::vector<FString> Arguments)
	{
		const test::SProcessResult result = test::RunGit(git, kept.Folder, std::move(Arguments));
		EXPECT_EQ(result.ExitCode, 0) << result.Errors.CStr();
	};
	run({ "init", "-q", "-b", "main" });
	run({ "add", "-A" });
	run({ "commit", "-q", "-m", "old" });
	ASSERT_TRUE(platform::WriteFileAtomic(kept.File, FStringView("newer"), false));
	run({ "commit", "-q", "-a", "-m", "newer" });
	run({ "checkout", "-q", "HEAD~1", "--", "." });
	ASSERT_EQ(ReadText(kept.File), "old");

	// The second name belongs to the file of the first commit again; git puts another file in its place.
	std::filesystem::remove(kept.Kept);
	ASSERT_TRUE(platform::LinkOrCopyFile(kept.File, kept.Kept));
	run({ "checkout", "-q", "HEAD", "--", "." });
	run({ "checkout", "-q", "main", "--", "." });
	EXPECT_EQ(ReadText(kept.File), "newer");
	EXPECT_EQ(ReadText(kept.Kept), "old");
}

TEST(OpUndoLinkTest, AWriteInPlaceTakesTheOldBytesFromTheSecondNameToo)
{
	KeptFile_T kept(".txt");
	ASSERT_EQ(WriteInPlaceByAnotherProgram(kept.File, "NEW"), 0);
	EXPECT_EQ(ReadText(kept.File), "NEW");
	EXPECT_EQ(ReadText(kept.Kept), "NEW") << "the one way to lose them: an undo compares the kept file's hash first";
}

// More names than a file can have (NTFS: 1024): what would be the next one is a copy.
TEST(OpUndoLinkTest, AFileThatTakesNoMoreNamesIsCopied)
{
	KeptFile_T kept(".txt");
	bool bLinked = true;
	FString error;
	std::filesystem::path last;
	for (uint32 name = 0u; name < 1100u && bLinked; ++name)
	{
		last = kept.Kept.parent_path() / FString::Format("n{}", name).ToPath();
		ASSERT_TRUE(platform::LinkOrCopyFile(kept.File, last, &error, &bLinked)) << error.CStr();
	}
	EXPECT_FALSE(bLinked);
	EXPECT_EQ(ReadText(last), "old");
	EXPECT_FALSE(IsSameFile(kept.File, last));
	ASSERT_EQ(WriteInPlaceByAnotherProgram(kept.File, "NEW"), 0);
	EXPECT_EQ(ReadText(last), "old");

	// Neither a link nor a copy lands on a file that is there.
	EXPECT_FALSE(platform::LinkOrCopyFile(kept.File, last, &error));
	EXPECT_EQ(ReadText(last), "old");
}


// ---------------- The undo of an operation ----------------


namespace
{
// Every file of the project's content with its text, and every folder with none, in the order of their names.
using TreeText_D = std::vector<std::pair<FString, std::optional<FString>>>;

[[nodiscard]] TreeText_D ReadTree (const CWriterTree& Tree)
{
	TreeText_D all;
	const std::filesystem::path root = Tree.Tree.ProjectContent();
	for (const std::filesystem::directory_entry& entry : std::filesystem::recursive_directory_iterator(root))
	{
		all.emplace_back(
			FString::FromPath(entry.path().lexically_relative(root), EPathStyle::Generic),
			entry.is_directory() ? std::nullopt : std::optional<FString>(ReadText(entry.path())));
	}
	std::ranges::sort(all, [] (const auto& A, const auto& B)
	{
		return std::ranges::lexicographical_compare(A.first.View().AsBytes(), B.first.View().AsBytes());
	});
	return all;
}


struct Ran_D
{
	SAssetOp Op;
	SAssetWriteReport Report;
	SVcsResult Result;
	std::optional<SAssetOp> Inverse;
	FString Why;
};


[[nodiscard]] std::filesystem::path GetKeptFolder (const CWriterTree& Tree, const SAssetOp& Op)
{
	return GetUndoFolder(Tree.Tree.ProjectDir(), Op.Id);
}

// As the queue runs one: kept, run, and turned round.
[[nodiscard]] Ran_D RunKept (CWriterTree& Tree, const SAssetOp& Op)
{
	Ran_D ran;
	ran.Op = Op;
	EXPECT_TRUE(KeepForUndo(Op, Tree.Mounts, GetKeptFolder(Tree, Op), ran.Why)) << ran.Why.CStr();
	ran.Result = Tree.Writer->Run(Op, ran.Report);
	if (ran.Report.bChangedDisk && !ran.Report.bLeftUnfinished)
	{
		ran.Inverse = MakeInverseOp(Op, ran.Report, GetKeptFolder(Tree, Op), ran.Why);
	}
	return ran;
}


struct UndoCase_D
{
	const char* Name;
	std::function<void(const CWriterTree&)> Prepare;
	std::function<SAssetOp(const CWriterTree&)> Make;
};


SAssetOp MakeMoveWithRewrittenMeta ()
{
	return MakeOp({
		PathStep(EAssetOpStep::MakeFolder, "/Project/Нова"),
		FileStep(EAssetOpStep::Move, "/Project/Стара/a.png", "a", "/Project/Нова/b.png"),
		FileStep(EAssetOpStep::Move, "/Project/Стара/a.png.meta", "meta of a", "/Project/Нова/b.png.meta"),
		RewriteStep("/Project/Нова/b.png.meta", "meta of b", "meta of a"),
		PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Стара")
	});
}

void WriteOldPair (const CWriterTree& Tree)
{
	Tree.Write("/Project/Стара/a.png", "a");
	Tree.Write("/Project/Стара/a.png.meta", "meta of a");
}

[[nodiscard]] std::vector<UndoCase_D> GetUndoCases ()
{
	return {
		{
			"a file written", [] (const CWriterTree&) {},
			[] (const CWriterTree&) { return MakeOp({ WriteStep("/Project/a.txt", "a") }); }
		},
		{
			"a file rewritten", [] (const CWriterTree& Tree) { Tree.Write("/Project/a.txt", "old"); },
			[] (const CWriterTree&) { return MakeOp({ RewriteStep("/Project/a.txt", "new", "old") }); }
		},
		{
			"a file copied, with its meta", &WriteOldPair,
			[] (const CWriterTree&)
			{
				return MakeOp({
					CopyStep("/Project/Стара/a.png", "/Project/копія.png", "a"),
					WriteStep("/Project/копія.png.meta", "meta of the copy")
				});
			}
		},
		{
			"a file's contents replaced",
			[] (const CWriterTree& Tree)
			{
				WriteOldPair(Tree);
				Tree.Write("/Project/b.png", "b");
			},
			[] (const CWriterTree&)
			{
				return MakeOp({ CopyStep("/Project/Стара/a.png", "/Project/b.png", "a", "b") });
			}
		},
		{
			"an asset deleted, and its folder", &WriteOldPair,
			[] (const CWriterTree&)
			{
				return MakeOp({
					FileStep(EAssetOpStep::Trash, "/Project/Стара/a.png", "a"),
					FileStep(EAssetOpStep::Trash, "/Project/Стара/a.png.meta", "meta of a"),
					PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Стара")
				});
			}
		},
		{
			"an asset deleted whose hash nobody gave", &WriteOldPair,
			[] (const CWriterTree&)
			{
				return MakeOp({
					PathStep(EAssetOpStep::Trash, "/Project/Стара/a.png"),
					PathStep(EAssetOpStep::Trash, "/Project/Стара/a.png.meta")
				});
			}
		},
		{
			"an asset moved, its meta rewritten", &WriteOldPair,
			[] (const CWriterTree&) { return MakeMoveWithRewrittenMeta(); }
		},
		{
			"a rename in the case only", &WriteOldPair,
			[] (const CWriterTree&)
			{
				return MakeOp({
					FileStep(EAssetOpStep::Move, "/Project/Стара/a.png", "a", "/Project/Стара/A.png"),
					FileStep(EAssetOpStep::Move, "/Project/Стара/a.png.meta", "meta of a", "/Project/Стара/A.png.meta")
				});
			}
		},
		{
			"folders made", [] (const CWriterTree&) {},
			[] (const CWriterTree&)
			{
				return MakeOp({
					PathStep(EAssetOpStep::MakeFolder, "/Project/Одна"), PathStep(EAssetOpStep::MakeFolder, "/Project/Одна/Дві")
				});
			}
		},
		{
			"folders removed",
			[] (const CWriterTree& Tree) { EXPECT_TRUE(platform::MakeFolder(Tree.Abs("/Project/Одна/Дві"))); },
			[] (const CWriterTree&)
			{
				return MakeOp({
					PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Одна/Дві"),
					PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Одна")
				});
			}
		}
	};
}
}


TEST(OpUndoTest, EachKindOfStepIsUndoneAndDoneAgain)
{
	for (const UndoCase_D& entry : GetUndoCases())
	{
		SCOPED_TRACE(entry.Name);
		CWriterTree tree("Туди й назад");
		entry.Prepare(tree);
		const TreeText_D before = ReadTree(tree);
		Ran_D ran = RunKept(tree, entry.Make(tree));
		ASSERT_EQ(ran.Result.Error, EVcsError::None) << ran.Result.Message.CStr();
		const TreeText_D after = ReadTree(tree);
		EXPECT_NE(after, before);
		for (const TreeText_D* expected : { &before, &after, &before, &after })
		{
			ASSERT_TRUE(ran.Inverse.has_value()) << ran.Why.CStr();
			EXPECT_EQ(ran.Inverse->Verb, expected == &before ? "undo test" : "test");
			EXPECT_NE(ran.Inverse->Id, ran.Op.Id);
			ran = RunKept(tree, SAssetOp(*ran.Inverse));
			ASSERT_EQ(ran.Result.Error, EVcsError::None) << ran.Result.Message.CStr();
			EXPECT_FALSE(ran.Report.bStale);
			EXPECT_EQ(ReadTree(tree), *expected);
		}
	}
}

// Git takes a folder away with the last file that it takes out of it, and those above it that are empty then, before the op
// comes to do so. The undo makes them again for the files that it brings back. (Fails when only what the op did itself is taken
// back: every file of it is refused then, since its folder is gone.)
TEST(OpUndoTest, FoldersThatSomebodyElseTookAwayFirstAreMadeAgain)
{
	for (const bool bMove : { false, true })
	{
		SCOPED_TRACE(bMove ? "a move" : "a deletion");
		CWriterTree tree("Тека пішла раніше");
		ASSERT_TRUE(platform::MakeFolder(tree.Abs("/Project/Верх/Стара")));
		tree.Write("/Project/Верх/Стара/a.png", "a");
		tree.Write("/Project/Верх/Стара/a.png.meta", "meta of a");
		const auto takeAll = [&tree]
		{
			std::error_code ec;
			std::filesystem::remove_all(tree.Abs("/Project/Верх"), ec);
			EXPECT_FALSE(ec) << ec.message();
		};
		tree.Vcs.SetAfterNextMove(takeAll);
		tree.Vcs.SetDuringNextDelete(takeAll);
		const TreeText_D before = ReadTree(tree);
		Ran_D ran = RunKept(tree, MakeOp(
			bMove
				? std::vector<SAssetOpStep> {
					PathStep(EAssetOpStep::MakeFolder, "/Project/Нова"),
					FileStep(EAssetOpStep::Move, "/Project/Верх/Стара/a.png", "a", "/Project/Нова/a.png"),
					FileStep(EAssetOpStep::Move, "/Project/Верх/Стара/a.png.meta", "meta of a", "/Project/Нова/a.png.meta"),
					PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Верх/Стара")
				}
				: std::vector<SAssetOpStep> {
					FileStep(EAssetOpStep::Trash, "/Project/Верх/Стара/a.png", "a"),
					FileStep(EAssetOpStep::Trash, "/Project/Верх/Стара/a.png.meta", "meta of a"),
					PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Верх/Стара")
				}));
		ASSERT_EQ(ran.Result.Error, EVcsError::None) << ran.Result.Message.CStr();
		ASSERT_EQ(ran.Report.Results.back(), AssetStepResult_E::AlreadySo) << "somebody else was faster";
		tree.Vcs.SetAfterNextMove({});
		tree.Vcs.SetDuringNextDelete({});
		const TreeText_D after = ReadTree(tree);
		for (const TreeText_D* expected : { &before, &after, &before })
		{
			ASSERT_TRUE(ran.Inverse.has_value()) << ran.Why.CStr();
			ran = RunKept(tree, SAssetOp(*ran.Inverse));
			ASSERT_EQ(ran.Result.Error, EVcsError::None) << ran.Result.Message.CStr();
			EXPECT_EQ(ReadTree(tree), *expected);
		}
	}
}

// An op that found all of its folders gone did nothing, and has nothing to take back.
TEST(OpUndoTest, AnOpThatOnlyFoundItsFoldersGoneHasNoUndo)
{
	CWriterTree tree("Нічого не зроблено");
	const SAssetOp op = MakeOp({ PathStep(EAssetOpStep::RemoveEmptyFolder, "/Project/Одна") });
	SAssetWriteReport report;
	ASSERT_EQ(tree.Writer->Run(op, report).Error, EVcsError::None);
	FString why;
	EXPECT_FALSE(MakeInverseOp(op, report, GetKeptFolder(tree, op), why).has_value());
	EXPECT_EQ(why, "the operation 'test' changed nothing");
}

// The undo of each of those ops stops after any of its steps, and the next start finishes it. What both runs did together has
// a redo.
TEST(OpUndoTest, EveryCrashPointOfAnUndoRollsForwardAndTheWholeIsDoneAgain)
{
	for (const UndoCase_D& entry : GetUndoCases())
	{
		size_t steps = 1u;
		for (uint32 stop = 0u; stop <= steps; ++stop)
		{
			SCOPED_TRACE(FString::Format("{}, stopped after {}", entry.Name, stop).CStr());
			CWriterTree tree("Збій скасування");
			entry.Prepare(tree);
			const TreeText_D before = ReadTree(tree);
			const Ran_D ran = RunKept(tree, entry.Make(tree));
			const TreeText_D after = ReadTree(tree);
			ASSERT_TRUE(ran.Inverse.has_value()) << ran.Why.CStr();
			const SAssetOp& undo = *ran.Inverse;
			steps = undo.Steps.size();

			tree.Writer->SetStopAfterStepForTest(stop);
			Ran_D undone = RunKept(tree, undo);
			EXPECT_TRUE(undone.Report.bLeftUnfinished);
			const std::unique_ptr<CAssetWriter> restarted = tree.MakeWriter();
			RolledOp_D rolled;
			rolled.Entry = restarted->GetUnfinished().value_or(SOpJournalEntry());
			FString error;
			ASSERT_TRUE(restarted->RollForward(rolled.Report, &error)) << error.CStr();
			EXPECT_FALSE(rolled.Report.bStale);
			EXPECT_EQ(ReadTree(tree), before);

			AddRolledForward(undo, rolled, undone.Report);
			undone.Inverse = MakeInverseOp(undo, undone.Report, GetKeptFolder(tree, undo), undone.Why);
			ASSERT_TRUE(undone.Inverse.has_value()) << undone.Why.CStr();
			EXPECT_EQ(RunKept(tree, *undone.Inverse).Result.Error, EVcsError::None);
			EXPECT_EQ(ReadTree(tree), after);
		}
	}
}

TEST(OpUndoTest, TheUndoOfACreateIsRefusedOnceTheFileWasSavedAgain)
{
	for (const bool bBeforeTheRun : { true, false })
	{
		SCOPED_TRACE(bBeforeTheRun);
		CWriterTree tree("Збережено після створення");
		const Ran_D ran = RunKept(
			tree, MakeOp({ WriteStep("/Project/a.txt", "new"), WriteStep("/Project/a.txt.meta", "meta of a") }));
		ASSERT_TRUE(ran.Inverse.has_value()) << ran.Why.CStr();
		tree.Vcs.ClearCalls();
		if (bBeforeTheRun)
		{
			tree.Write("/Project/a.txt", "an hour of work");
		}
		else
		{
			tree.Writer->SetBeforeRunForTest([&tree] (const SAssetOp&)
			{
				tree.Write("/Project/a.txt", "an hour of work");
			});
		}
		const Ran_D undone = RunKept(tree, *ran.Inverse);
		EXPECT_NE(undone.Result.Error, EVcsError::None);
		EXPECT_TRUE(undone.Result.Message.Contains("/Project/a.txt")) << undone.Result.Message.CStr();
		EXPECT_TRUE(undone.Report.bStale);
		EXPECT_FALSE(undone.Report.bChangedDisk);
		EXPECT_EQ(undone.Report.Changed, std::vector<FString> { "/Project/a.txt" });
		EXPECT_EQ(tree.Read("/Project/a.txt"), "an hour of work");
		EXPECT_EQ(tree.Read("/Project/a.txt.meta"), "meta of a");
		EXPECT_TRUE(tree.Vcs.GetCalls().empty());
		EXPECT_FALSE(tree.JournalExists());
	}
}

// Saved while the undo already runs: what it did stays done, the saved file stays with its meta, and the undo tells of both.
TEST(OpUndoTest, AFileSavedWhileTheUndoRunsStaysWithItsMeta)
{
	CWriterTree tree("Збережено під час");
	tree.Write("/Project/b.txt", "old");
	const Ran_D ran = RunKept(
		tree,
		MakeOp({
			RewriteStep("/Project/b.txt", "new", "old"), WriteStep("/Project/a.txt", "a"),
			WriteStep("/Project/a.txt.meta", "meta of a")
		}));
	ASSERT_TRUE(ran.Inverse.has_value()) << ran.Why.CStr();
	tree.Vcs.SetDuringNextCheckOut([&tree] { tree.Write("/Project/a.txt", "an hour of work"); });
	const Ran_D undone = RunKept(tree, *ran.Inverse);
	EXPECT_TRUE(undone.Report.bStale);
	EXPECT_EQ(tree.Read("/Project/b.txt"), "old");
	EXPECT_EQ(tree.Read("/Project/a.txt"), "an hour of work");
	EXPECT_EQ(tree.Read("/Project/a.txt.meta"), "meta of a");
	// What it did can be done again, and that has nothing to do with the saved asset.
	ASSERT_TRUE(undone.Inverse.has_value()) << undone.Why.CStr();
	EXPECT_EQ(undone.Inverse->Steps.size(), 1u);
	EXPECT_EQ(RunKept(tree, *undone.Inverse).Result.Error, EVcsError::None);
	EXPECT_EQ(tree.Read("/Project/b.txt"), "new");
}

// A file that somebody made his own while the op ran is no part of its undo, and neither is the other half of its asset.
TEST(OpUndoTest, AnAssetThatSomebodyElseChangedIsLeftOutWhole)
{
	CWriterTree tree("Чужа половина");
	for (const FStringView name : { "a", "b" })
	{
		tree.Write(FString::Format("/Project/{}.png", name), name);
		tree.Write(FString::Format("/Project/{}.png.meta", name), FString::Format("meta of {}", name));
	}
	const SAssetOp op = MakeOp({
		RewriteStep("/Project/a.png.meta", "new meta of a", "meta of a"),
		RewriteStep("/Project/b.png.meta", "new meta of b", "meta of b"), RewriteStep("/Project/a.png", "new a", "a"),
		RewriteStep("/Project/b.png", "new b", "b")
	});
	tree.Vcs.SetDuringNextCheckOut([&tree] { tree.Write("/Project/b.png", "theirs"); });
	Ran_D ran = RunKept(tree, op);
	EXPECT_TRUE(ran.Report.bStale);
	EXPECT_TRUE(ran.Report.bChangedDisk);
	EXPECT_EQ(tree.Read("/Project/b.png"), "theirs");
	ASSERT_TRUE(ran.Inverse.has_value()) << ran.Why.CStr();
	for (const SAssetOpStep& step : ran.Inverse->Steps)
	{
		EXPECT_TRUE(step.ToPath.StartsWith("/Project/a.png")) << step.ToPath.CStr();
	}
	EXPECT_EQ(ran.Inverse->Steps.size(), 2u);

	// Nothing but that asset: no undo, and the reason names it.
	CWriterTree alone("Лише чужа");
	alone.Write("/Project/b.png", "b");
	alone.Write("/Project/b.png.meta", "meta of b");
	alone.Vcs.SetDuringNextCheckOut([&alone] { alone.Write("/Project/b.png", "theirs"); });
	ran = RunKept(
		alone,
		MakeOp({
			RewriteStep("/Project/b.png.meta", "new meta of b", "meta of b"),
			RewriteStep("/Project/b.png", "new b", "b")
		}));
	EXPECT_FALSE(ran.Inverse.has_value());
	EXPECT_TRUE(ran.Why.Contains("/Project/b.png")) << ran.Why.CStr();
}

TEST(OpUndoTest, WhatWasNotKeptOrWasWrittenIntoSinceIsNotBroughtBack)
{
	CWriterTree tree("Не збережено");
	tree.Write("/Project/a.txt", "old");
	const SAssetOp op = MakeOp({ RewriteStep("/Project/a.txt", "new", "old") });
	const std::filesystem::path folder = GetKeptFolder(tree, op);
	Ran_D ran = RunKept(tree, op);
	ASSERT_TRUE(ran.Inverse.has_value()) << ran.Why.CStr();

	// A program wrote into the old file while it still had two names: the kept bytes are not the old ones any more.
	std::filesystem::path kept;
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder))
	{
		kept = entry.path();
	}
	ASSERT_FALSE(kept.empty());
	ASSERT_EQ(WriteInPlaceByAnotherProgram(kept, "OLD"), 0);
	Ran_D undone = RunKept(tree, *ran.Inverse);
	EXPECT_NE(undone.Result.Error, EVcsError::None);
	EXPECT_FALSE(undone.Report.bChangedDisk);
	EXPECT_EQ(tree.Read("/Project/a.txt"), "new");

	platform::RemoveFile(kept);
	EXPECT_FALSE(MakeInverseOp(op, ran.Report, folder, ran.Why).has_value());
	EXPECT_TRUE(ran.Why.Contains("/Project/a.txt")) << ran.Why.CStr();

	// Where nothing can be kept, the op is not to run: said beforehand, with the file and the reason.
	const std::filesystem::path blocked = tree.Tree / "файл";
	ASSERT_TRUE(platform::WriteFileText(blocked, "no folder"));
	EXPECT_FALSE(
		KeepForUndo(MakeOp({ RewriteStep("/Project/a.txt", "newer", "new") }), tree.Mounts, blocked / "undo", ran.Why));
	EXPECT_TRUE(ran.Why.Contains("/Project/a.txt")) << ran.Why.CStr();
	// An op that takes nothing away needs no folder at all.
	EXPECT_TRUE(KeepForUndo(MakeOp({ WriteStep("/Project/c.txt", "c") }), tree.Mounts, blocked / "undo", ran.Why));
}

// A file goes back to where it was, however long that path is: the asset is whole there again, and nowhere else.
TEST(OpUndoTest, AFileMovedAwayFromALongPathGoesBack)
{
	// The file fits and the meta beside it does not; neither of them does.
	const size_t limit = platform::GetTrashPathLimit();
	for (const size_t length : { limit - 2u, limit + 20u })
	{
		SCOPED_TRACE(length);
		CWriterTree tree("Довге повернення");
		const size_t folder = tree.Abs("/Project/x").native().size() - 1u;
		const FString name = FString::Repeat("n", static_cast<uint32>(length - folder - 4u));
		const FString from = FString::Format("/Project/{}.png", name);
		const FString fromMeta = GetMetaPath(from);
		ASSERT_TRUE(platform::WriteFileAtomic(tree.Abs(from), FStringView("a").AsBytes()));
		ASSERT_TRUE(platform::WriteFileAtomic(tree.Abs(fromMeta), FStringView("meta of a").AsBytes()));
		Ran_D ran = RunKept(
			tree,
			MakeOp({
				FileStep(EAssetOpStep::Move, from, "a", "/Project/b.png"),
				FileStep(EAssetOpStep::Move, fromMeta, "meta of a", "/Project/b.png.meta")
			}));
		for (const bool bBack : { true, false, true })
		{
			ASSERT_TRUE(ran.Inverse.has_value()) << ran.Why.CStr() << ran.Result.Message.CStr();
			ran = RunKept(tree, *ran.Inverse);
			EXPECT_EQ(ran.Result.Error, EVcsError::None) << ran.Result.Message.CStr();
			EXPECT_EQ(tree.Read(bBack ? from : FString("/Project/b.png")), "a");
			EXPECT_EQ(tree.Read(bBack ? fromMeta : FString("/Project/b.png.meta")), "meta of a");
			EXPECT_EQ(tree.Exists("/Project/b.png"), !bBack);
		}
	}
}

// A copy found somebody else's file at its target, and its meta was made there in another case: the two are one asset, and it
// is that file's now.
TEST(OpUndoTest, AMetaInAnotherCaseStaysOutOfTheUndoWithItsFile)
{
	const CWriterTree tree("Інший регістр");
	const SAssetOp op = MakeOp({
		CopyStep("/Project/a.png", "/Project/b.png", "a"), WriteStep("/Project/B.PNG.META", "meta")
	});
	SAssetWriteReport report;
	report.bChangedDisk = true;
	report.Results = { AssetStepResult_E::Skipped, AssetStepResult_E::Ran };
	FString why;
	EXPECT_FALSE(MakeInverseOp(op, report, GetKeptFolder(tree, op), why).has_value());
	EXPECT_TRUE(why.Contains("/Project/b.png")) << why.CStr();
}

// The files that an undo brings back are its new ones, which the journal's first frame names: more of them than it holds could
// be deleted and never undone, so the delete is refused.
TEST(OpUndoTest, AnOpWhoseUndoTheJournalCouldNotTakeIsRefused)
{
	const CWriterTree tree("Забагато");
	std::vector<SAssetOpStep> steps;
	const FString folder = FString::Repeat("n", 200u);
	for (uint32 index = 0u; index < 25'000u; ++index)
	{
		steps.push_back(FileStep(
			EAssetOpStep::Trash, FString::Format("/Project/{}/{}/{}/{}/{}.png", folder, folder, folder, folder, index),
			"x"));
	}
	const SAssetOp op = MakeOp(std::move(steps));
	FString why;
	EXPECT_FALSE(KeepForUndo(op, tree.Mounts, GetKeptFolder(tree, op), why));
	EXPECT_TRUE(why.Contains("too many files for one operation")) << why.CStr();
}

TEST(OpUndoTest, OnlyWhatAnUnfinishedOperationNeedsOutlivesAStart)
{
	CWriterTree tree("Потрібне");
	tree.Write("/Project/a.txt", "old");
	tree.Write("/Project/b.txt", "b");
	const Ran_D other = RunKept(tree, MakeOp({ FileStep(EAssetOpStep::Trash, "/Project/b.txt", "b") }));
	const Ran_D ran = RunKept(tree, MakeOp({ RewriteStep("/Project/a.txt", "new", "old") }));
	ASSERT_TRUE(ran.Inverse.has_value()) << ran.Why.CStr();
	// The undo is killed before its first step: it copies from the first op's folder, and its own redo needs its own.
	tree.Writer->SetStopAfterStepForTest(0u);
	const Ran_D undone = RunKept(tree, *ran.Inverse);
	EXPECT_TRUE(undone.Report.bLeftUnfinished);
	const auto isKept = [&tree] (const SAssetOp& Op) { return platform::Stat(GetKeptFolder(tree, Op)).has_value(); };
	ASSERT_TRUE(isKept(other.Op) && isKept(ran.Op) && isKept(undone.Op));

	const std::unique_ptr<CAssetWriter> restarted = tree.MakeWriter();
	EmptyUndoFolders(tree.Tree.ProjectDir(), restarted->GetUnfinished());
	EXPECT_FALSE(isKept(other.Op));
	EXPECT_TRUE(isKept(ran.Op));
	EXPECT_TRUE(isKept(undone.Op));
	FString error;
	ASSERT_TRUE(restarted->RollForward(&error)) << error.CStr();
	EXPECT_EQ(tree.Read("/Project/a.txt"), "old");
	EmptyUndoFolders(tree.Tree.ProjectDir(), restarted->GetUnfinished());
	EXPECT_FALSE(isKept(ran.Op));
	EXPECT_FALSE(isKept(undone.Op));
}

// What an undo copies from is named by its place in the owner root, not in the file system: a project folder that was moved
// or renamed before the next start finishes the undo where it is now.
TEST(OpUndoTest, AnUndoLeftUnfinishedIsFinishedWhereTheProjectWasMovedTo)
{
	CWriterTree tree("Переїзд");
	tree.Write("/Project/a.txt", "old");
	const Ran_D ran = RunKept(tree, MakeOp({ RewriteStep("/Project/a.txt", "new", "old") }));
	ASSERT_TRUE(ran.Inverse.has_value()) << ran.Why.CStr();
	tree.Writer->SetStopAfterStepForTest(0u);
	ASSERT_TRUE(RunKept(tree, *ran.Inverse).Report.bLeftUnfinished);
	tree.Writer.reset();   // the process ends, and lets go of the journal

	const std::filesystem::path project = tree.Tree / "Проєкт, нове місце";
	FString error;
	ASSERT_TRUE(platform::MoveFolderNoReplace(tree.Tree.ProjectDir(), project, &error)) << error.CStr();
	const CMountTable mounts =
		test::meta::ResolveMounts(tree.Tree.EngineDir(), tree.Tree.EngineContent(), tree.Tree.EngineConfig(), project);
	SAssetWriterDesc desc;
	desc.Mounts = &mounts;
	desc.OwnerRoot = project;
	desc.bHoldsLock = true;
	CAssetWriter writer(std::move(desc));
	EmptyUndoFolders(project, writer.GetUnfinished());
	EXPECT_TRUE(platform::Stat(GetUndoFolder(project, ran.Op.Id)).has_value()) << "the undo copies from it";
	SAssetWriteReport report;
	ASSERT_TRUE(writer.RollForward(report, &error)) << error.CStr();
	EXPECT_FALSE(report.bStale);
	EXPECT_EQ(ReadText(project / "Content" / "a.txt"), "old");
}

// The folder of what is kept is emptied without asking, so nothing goes that is not the engine's own: not through a link that
// somebody put there, and not a file or folder that is named by no operation.
TEST(OpUndoTest, OnlyTheFoldersOfOperationsAreEmptied)
{
	CWriterTree tree("Чужа тека");
	const std::filesystem::path undo = GetUndoFolder(tree.Tree.ProjectDir(), SGuid::NewRandom()).parent_path();
	const std::filesystem::path theirs = tree.Tree / "Чуже";
	const std::filesystem::path theirsById = theirs / SGuid::NewRandom().ToString().ToPath();
	ASSERT_TRUE(platform::MakeFolder(theirsById));
	ASSERT_TRUE(platform::WriteFileText(theirsById / "0", "theirs"));
	ASSERT_TRUE(platform::WriteFileText(theirs / "a.txt", "theirs"));
	ASSERT_TRUE(platform::MakeFolder(undo.parent_path()));
	ASSERT_TRUE(test::discovery::MakeJunction(undo, theirs));
	EmptyUndoFolders(tree.Tree.ProjectDir(), std::nullopt);
	EXPECT_EQ(ReadText(theirsById / "0"), "theirs");
	EXPECT_EQ(ReadText(theirs / "a.txt"), "theirs");

	ASSERT_NE(RemoveDirectoryW(undo.c_str()), 0);
	const std::filesystem::path kept = undo / SGuid::NewRandom().ToString().ToPath();
	const std::filesystem::path link = undo / SGuid::NewRandom().ToString().ToPath();
	ASSERT_TRUE(platform::MakeFolder(kept));
	ASSERT_TRUE(platform::WriteFileText(kept / "0", "kept"));
	ASSERT_TRUE(platform::MakeFolder(undo / "Нотатки"));
	ASSERT_TRUE(platform::WriteFileText(undo / "a.txt", "mine"));
	ASSERT_TRUE(test::discovery::MakeJunction(link, theirs));
	EmptyUndoFolders(tree.Tree.ProjectDir(), std::nullopt);
	EXPECT_FALSE(platform::Stat(kept).has_value());
	EXPECT_TRUE(platform::Stat(undo / "Нотатки").has_value());
	EXPECT_EQ(ReadText(undo / "a.txt"), "mine");
	EXPECT_EQ(ReadText(theirs / "a.txt"), "theirs");
}
