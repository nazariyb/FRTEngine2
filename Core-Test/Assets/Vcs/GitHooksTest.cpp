// The pre-commit hook and its switch, self-tested on a scratch repository (design §13.3, §15 I24), run the way git runs
// it: a good commit goes through with a new source left to `validate --staged`; every check reports in one failed
// commit, with each of its messages, so no check hides another; the hook only asks git and AssetTool when it should
// (BUILD003 only in an engine checkout and only for staged engine sources, and a missing AssetTool is a message, not a
// refusal), and tells the tool which repository is committing; with the engine's AssetTool, check 6 refuses a meta that
// does not parse, as `git commit -a` is about to commit it. The hook is LF whatever core.autocrlf says, or bash could
// not read its first line. `FRT.bat setup --hooks` sets core.hooksPath and nothing else, `=off` clears it, relative for
// an engine inside the clone, and neither touches another tool's; FRT's hooks pass on to the clone's own (and to Git
// LFS), which it would silence, and setup names those that run, warns of those that will not, and tells an LFS clone
// not to force LFS's hooks over FRT's. A staged C++ file is laid out (Tools/Lint/Style.py, here a stand-in) before the
// builders' sources are hashed. A failing commit costs a bash and a few git processes, so one commit asserts many
// messages. Skipped without git on PATH.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Vcs/GitTestUtils.h"

#include <filesystem>
#include <memory>
#include <set>
#include <system_error>
#include <vector>

#include "EnginePaths.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;


namespace
{
constexpr FStringLiteral GuidA = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr FStringLiteral GuidB = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
constexpr FStringLiteral GuidC = "cccccccccccccccccccccccccccccccc";

[[nodiscard]] FString MetaText (FStringView Guid)
{
	return FString::Format("FormatVersion: 1\nGuid: {}\n", Guid);
}

// The engine's Tools/GitHooks, every file of it (the hooks source their sibling `chain`), into To, and beside them a
// stand-in for the script check 7 runs on staged C++ files, Tools/Lint/Style.py: it notes its arguments in arguments.txt
// and ends with the code exit.txt holds, 0 without one. The script itself installs its tools from the network on its first
// use, which no test may; Tools/Lint/StyleTest.py tests it.
void CopyHooks (const std::filesystem::path& To)
{
	std::error_code ec;
	std::filesystem::create_directories(To, ec);
	std::filesystem::copy(
		paths::GetEngineDir() / "Tools" / "GitHooks", To, std::filesystem::copy_options::overwrite_existing, ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	ASSERT_TRUE(platform::WriteFileText(
		To.parent_path() / "Lint" / "Style.py",
		"import pathlib, sys\n"
		"here = pathlib.Path(__file__).parent\n"
		"with open(here / 'arguments.txt', 'a', newline='') as file:\n"
		"\tfile.write(' '.join(sys.argv[1:]) + '\\n')\n"
		"code = here / 'exit.txt'\n"
		"sys.exit(int(code.read_text()) if code.exists() else 0)\n"));
}

std::filesystem::path gGit;
std::filesystem::path gDir;
std::filesystem::path gRepo;
FString gBase;
std::unique_ptr<test::CScopedEnvironment> gUserData;


class GitHooksTest : public ::testing::Test
{
protected:
	static void SetUpTestSuite ()
	{
		gGit = platform::FindOnPath("git");
		if (gGit.empty())
		{
			return;
		}
		gDir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Гачки 钩子 {}", platform::GetCurrentProcessId()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(gDir, ec);
		// The AssetTool a hook starts, and premake, read per-user data (the registry of engines, the DDC): the suite's own.
		gUserData =
			std::make_unique<test::CScopedEnvironment>("FRT_USER_DATA_DIR", FString::FromPath(gDir / "UserData"));
		gRepo = gDir / FStringView("Сховище").ToPath();
		std::filesystem::create_directories(gRepo / "Content", ec);
		ASSERT_EQ(test::RunGit(gGit, gRepo, { "init", "-q" }).ExitCode, 0);
		Write("Content/Base.png", "base\n");
		Write("Content/Base.png.meta", MetaText(GuidA));
		Write("Content/Гра.png", "base\n");
		Write("Content/Гра.png.meta", MetaText(GuidB));
		Write("README.md", "readme\n");
		ASSERT_EQ(test::RunGit(gGit, gRepo, { "add", "--all" }).ExitCode, 0);
		ASSERT_EQ(test::RunGit(gGit, gRepo, { "commit", "-q", "-m", "Base" }).ExitCode, 0);
		gBase = test::RunGit(gGit, gRepo, { "rev-parse", "HEAD" }).Output.TrimEnd();

		// A copy of the hook outside any engine, so that nothing finds an AssetTool beside it.
		const std::filesystem::path hooks = gDir / "Hooks" / "Tools" / "GitHooks";
		CopyHooks(hooks);
		ASSERT_EQ(
			test::RunGit(gGit, gRepo, { "config", "core.hooksPath", FString::FromPath(hooks, EPathStyle::Generic) })
				.ExitCode,
			0);
	}

	static void TearDownTestSuite ()
	{
		gUserData.reset();
		if (!gDir.empty())
		{
			std::error_code ec;
			for (const std::filesystem::directory_entry& entry :
				std::filesystem::recursive_directory_iterator(gDir, ec))
			{
				std::error_code ignored;
				std::filesystem::permissions(
					entry.path(), std::filesystem::perms::owner_write, std::filesystem::perm_options::add, ignored);
			}
			std::filesystem::remove_all(gDir, ec);
		}
	}

	virtual void SetUp () override
	{
		if (gGit.empty())
		{
			GTEST_SKIP() << "no git.exe on PATH";
		}
		ASSERT_EQ(RunGit({ "reset", "-q", "--hard", gBase }).ExitCode, 0);
		ASSERT_EQ(RunGit({ "clean", "-qfd" }).ExitCode, 0);
	}

	static test::SProcessResult RunGit (std::vector<FString> Arguments)
	{
		return test::RunGit(gGit, gRepo, std::move(Arguments));
	}

	static void Write (FStringView Relative, FStringView Text = "x\n")
	{
		std::error_code ec;
		std::filesystem::create_directories((gRepo / Relative.ToPath()).parent_path(), ec);
		ASSERT_TRUE(platform::WriteFileText(gRepo / Relative.ToPath(), Text)) << FString(Relative).CStr();
	}

	static void Stage (std::vector<FString> Files)
	{
		Files.insert(Files.begin(), { "add", "--" });
		const test::SProcessResult added = RunGit(std::move(Files));
		ASSERT_EQ(added.ExitCode, 0) << added.Errors.CStr();
	}

	// An index entry with no file behind it: the only way to stage a name this file system would not allow.
	static void StageName (FStringView Name)
	{
		const FString blob = RunGit({ "rev-parse", "HEAD:README.md" }).Output.TrimEnd();
		const test::SProcessResult added = RunGit({
			"-c", "core.protectNTFS=false", "update-index", "--add", "--cacheinfo",
			FString::Format("100644,{},{}", blob, Name)
		});
		ASSERT_EQ(added.ExitCode, 0) << added.Errors.CStr();
	}

	static test::SProcessResult Commit (std::vector<FString> Options = {})
	{
		Options.insert(Options.end(), { "commit", "-q", "-m", "A test's commit" });
		return RunGit(std::move(Options));
	}
};
}


TEST_F(GitHooksTest, TheHooksAreLfWhateverCoreAutocrlfSays)
{
	for (const FStringView name : {
		"pre-commit", "pre-push", "post-checkout", "post-commit", "post-merge", "prepare-commit-msg", "commit-msg",
		"pre-merge-commit", "pre-rebase", "post-rewrite", "chain"
	})
	{
		SCOPED_TRACE(FString(name).CStr());
		const FString text =
			platform::ReadFileText(paths::GetEngineDir() / "Tools" / "GitHooks" / name.ToPath(), ETextFileEncoding::Raw)
				.value_or(FString());
		ASSERT_FALSE(text.IsEmpty());
		EXPECT_EQ(text.StartsWith("#!/usr/bin/env bash\n"), name != "chain") << "chain is sourced, never run";
		EXPECT_FALSE(text.Contains('\r')) << "bash cannot read a first line that ends in a CR";
	}
}

// core.hooksPath makes git run the hooks of FRT's folder and no other, so each passes on to the clone's own (Git LFS's,
// the person's): a pre-commit of the clone still runs once FRT's checks passed, and refuses the commit; a commit-msg
// (Gerrit's Change-Id) still edits the message, and a post-rewrite still hears of an amend; a pre-push still runs, with
// git's arguments and its list of refs; and a clone that uses Git LFS without hook files of its own (installed after
// setup --hooks, when they had nowhere to go) still uploads its objects on a push, while Git LFS, which writes the
// hooks it misses into core.hooksPath, finds FRT's there and writes nothing into the engine's folder.
TEST_F(GitHooksTest, TheClonesOwnHooksAndGitLfsStillRun)
{
	const std::filesystem::path own = gRepo / ".git" / "hooks";
	std::error_code ec;
	std::filesystem::create_directories(own, ec);
	// However the test ends, so that no later test runs them.
	const struct SRemoveOwnHooks
	{
		std::filesystem::path Own;
		~SRemoveOwnHooks ()
		{
			std::error_code ignored;
			for (const char* name : { "pre-commit", "pre-push", "commit-msg", "post-rewrite" })
			{
				std::filesystem::remove(Own / name, ignored);
			}
		}
	} removeOwnHooks { own };
	const std::filesystem::path marker = gDir / "Marker.txt";
	std::filesystem::remove(marker, ec);
	const FString markerName = FString::FromPath(marker, EPathStyle::Generic);
	ASSERT_TRUE(platform::WriteFileText(
		own / "pre-commit", FString::Format("#!/bin/sh\necho pre-commit >> \"{}\"\nexit 0\n", markerName)));
	Write("Docs/Page.md");
	Stage({ "Docs/Page.md" });
	const test::SProcessResult passed = Commit();
	EXPECT_EQ(passed.ExitCode, 0) << passed.Output.CStr() << passed.Errors.CStr();
	EXPECT_EQ(platform::ReadFileText(marker).value_or(FString()), "pre-commit\n");

	ASSERT_TRUE(platform::WriteFileText(own / "pre-commit", "#!/bin/sh\necho the clone says no >&2\nexit 1\n"));
	Write("Docs/Other.md");
	Stage({ "Docs/Other.md" });
	const test::SProcessResult refused = Commit();
	EXPECT_EQ(refused.ExitCode, 1) << refused.Output.CStr() << refused.Errors.CStr();
	EXPECT_TRUE(refused.Errors.Contains("the clone says no")) << refused.Errors.CStr();
	std::filesystem::remove(own / "pre-commit", ec);

	ASSERT_TRUE(platform::WriteFileText(
		own / "commit-msg", "#!/bin/sh\nprintf '\\nChange-Id: I0123456789abcdef\\n' >> \"$1\"\n"));
	ASSERT_TRUE(platform::WriteFileText(
		own / "post-rewrite", FString::Format("#!/bin/sh\necho \"post-rewrite $1\" >> \"{}\"\n", markerName)));
	std::filesystem::remove(marker, ec);
	const test::SProcessResult messaged = Commit();
	EXPECT_EQ(messaged.ExitCode, 0) << messaged.Output.CStr() << messaged.Errors.CStr();
	EXPECT_TRUE(RunGit({ "log", "-1", "--format=%B" }).Output.Contains("Change-Id: I0123456789abcdef"))
		<< "the clone's commit-msg ran";
	const test::SProcessResult amended = RunGit({ "commit", "-q", "--amend", "-m", "Amended" });
	EXPECT_EQ(amended.ExitCode, 0) << amended.Output.CStr() << amended.Errors.CStr();
	EXPECT_EQ(platform::ReadFileText(marker).value_or(FString()), "post-rewrite amend\n");
	std::filesystem::remove(own / "commit-msg", ec);
	std::filesystem::remove(own / "post-rewrite", ec);

	const std::filesystem::path remote = gDir / FStringView("Віддалене.git").ToPath();
	std::filesystem::remove_all(remote, ec);
	ASSERT_EQ(test::RunGit(gGit, gDir, { "init", "-q", "--bare", FString::FromPath(remote) }).ExitCode, 0);
	ASSERT_TRUE(platform::WriteFileText(
		own / "pre-push",
		FString::Format("#!/bin/sh\necho \"pre-push $1\" >> \"{}\"\ncat >> \"{}\"\n", markerName, markerName)));
	const test::SProcessResult pushed = RunGit({ "push", "-q", FString::FromPath(remote), "HEAD:refs/heads/main" });
	EXPECT_EQ(pushed.ExitCode, 0) << pushed.Output.CStr() << pushed.Errors.CStr();
	const FString pushedMarker = platform::ReadFileText(marker).value_or(FString());
	EXPECT_TRUE(pushedMarker.Contains("pre-push ")) << pushedMarker.CStr();
	EXPECT_TRUE(pushedMarker.Contains("refs/heads/main"))
		<< "the refs reach the clone's hook on its stdin: " << pushedMarker.CStr();
	std::filesystem::remove(own / "pre-push", ec);

	// Git LFS's filter in this clone's config, and no hook file of its own.
	if (!test::RunGit(gGit, gRepo, { "lfs", "version" }).Output.StartsWith("git-lfs/"))
	{
		GTEST_SKIP() << "no git-lfs";
	}
	const std::filesystem::path lfs = gDir / "Lfs";
	const std::filesystem::path lfsRemote = gDir / "Lfs remote.git";
	std::filesystem::remove_all(lfs, ec);
	std::filesystem::remove_all(lfsRemote, ec);
	std::filesystem::create_directories(lfs, ec);
	ASSERT_EQ(test::RunGit(gGit, lfs, { "init", "-q" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(gGit, gDir, { "init", "-q", "--bare", FString::FromPath(lfsRemote) }).ExitCode, 0);
	const test::SProcessResult installed = test::RunGit(gGit, lfs, { "lfs", "install", "--local", "--skip-repo" });
	ASSERT_EQ(installed.ExitCode, 0) << installed.Output.CStr() << installed.Errors.CStr();
	ASSERT_EQ(
		test::RunGit(
			gGit, lfs,
			{
				"config", "core.hooksPath",
				FString::FromPath(gDir / "Hooks" / "Tools" / "GitHooks", EPathStyle::Generic)
			}).ExitCode,
		0);
	ASSERT_TRUE(platform::WriteFileText(lfs / ".gitattributes", "*.bin filter=lfs diff=lfs merge=lfs -text\n"));
	ASSERT_TRUE(platform::WriteFileText(lfs / "Big.bin", "large binary content\n"));
	ASSERT_EQ(test::RunGit(gGit, lfs, { "add", "--all" }).ExitCode, 0);
	const test::SProcessResult lfsCommit = test::RunGit(gGit, lfs, { "commit", "-q", "-m", "LFS" });
	ASSERT_EQ(lfsCommit.ExitCode, 0) << lfsCommit.Output.CStr() << lfsCommit.Errors.CStr();
	// A file:// remote, which Git LFS serves itself (its standalone transfer), and no locking API to ask.
	ASSERT_EQ(
		test::RunGit(
			gGit, lfs, { "remote", "add", "origin", "file:///" + FString::FromPath(lfsRemote, EPathStyle::Generic) })
			.ExitCode,
		0);
	ASSERT_EQ(test::RunGit(gGit, lfs, { "config", "lfs.locksverify", "false" }).ExitCode, 0);
	const test::SProcessResult lfsPush = test::RunGit(gGit, lfs, { "push", "-q", "origin", "HEAD:refs/heads/main" });
	EXPECT_EQ(lfsPush.ExitCode, 0) << lfsPush.Output.CStr() << lfsPush.Errors.CStr();
	EXPECT_TRUE(std::filesystem::exists(lfsRemote / "lfs" / "objects"))
		<< "the push carried its LFS objects: " << lfsPush.Output.CStr() << lfsPush.Errors.CStr();
	// Git LFS writes the hooks it misses into core.hooksPath when it runs (here as the filter of `git add`): in the engine's
	// tracked Tools/GitHooks, that would leave the engine's checkout changed. FRT's are all there, so it writes none.
	std::set<FString> copied;
	for (const std::filesystem::directory_entry& entry :
		std::filesystem::directory_iterator(gDir / "Hooks" / "Tools" / "GitHooks"))
	{
		const FString name = FString::FromPath(entry.path().filename());
		copied.insert(name);
		EXPECT_EQ(
			platform::ReadFileText(entry.path(), ETextFileEncoding::Raw).value_or(FString()),
			platform::ReadFileText(paths::GetEngineDir() / "Tools" / "GitHooks" / name.ToPath(), ETextFileEncoding::Raw)
				.value_or(FString("not the engine's")))
			<< name.CStr();
	}
	std::set<FString> engines;
	for (const std::filesystem::directory_entry& entry :
		std::filesystem::directory_iterator(paths::GetEngineDir() / "Tools" / "GitHooks"))
	{
		engines.insert(FString::FromPath(entry.path().filename()));
	}
	EXPECT_EQ(copied, engines);
}

TEST_F(GitHooksTest, AGoodCommitGoesThroughAndEveryPairMovesTogether)
{
	// A pair; a new source without a meta, which only validate --staged can judge (it knows companions); a renamed pair; a
	// deleted pair; a non-ASCII pair; a meta edited, its source tracked; files that are not content at all.
	Write("Content/New.png");
	Write("Content/New.png.meta", MetaText(GuidC));
	Write("Content/Model.bin");
	ASSERT_EQ(RunGit({ "mv", "--", "Content/Base.png", "Content/Renamed.png" }).ExitCode, 0);
	ASSERT_EQ(RunGit({ "mv", "--", "Content/Base.png.meta", "Content/Renamed.png.meta" }).ExitCode, 0);
	ASSERT_EQ(RunGit({ "rm", "-q", "--", "Content/Гра.png", "Content/Гра.png.meta" }).ExitCode, 0);
	Write("Source/Notes.txt");
	Write("Source/Not content.meta", "no Guid here\n");
	Stage({
		"Content/New.png", "Content/New.png.meta", "Content/Model.bin", "Source/Notes.txt", "Source/Not content.meta"
	});

	const test::SProcessResult commit = Commit();
	EXPECT_EQ(commit.ExitCode, 0) << commit.Output.CStr() << commit.Errors.CStr();
	EXPECT_EQ(commit.Errors, "") << "nothing to say: not a project, so check 6 is not FRT's to run";
}

TEST_F(GitHooksTest, EveryCheckReportsInOneRefusedCommit)
{
	// 1. A meta with no source, and a source deleted without its meta.
	Write("Content/Orphan.png.meta", MetaText("dddddddddddddddddddddddddddddddd"));
	ASSERT_EQ(RunGit({ "rm", "-q", "--cached", "--", "Content/Гра.png" }).ExitCode, 0);
	// 2. A copy of a tracked meta.
	Write("Content/Copy.png");
	Write("Content/Copy.png.meta", MetaText(GuidA));
	// 3. Two lines, none, a dashed one, conflict markers.
	Write("Content/Two.png");
	Write("Content/Two.png.meta", "Guid: eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee\nGuid: ffffffffffffffffffffffffffffffff\n");
	Write("Content/None.png");
	Write("Content/None.png.meta", "FormatVersion: 1\n");
	Write("Content/Dashed.png");
	Write("Content/Dashed.png.meta", "Guid: 11111111-1111-1111-1111-111111111111\n");
	Write("Content/Marked.png");
	Write("Content/Marked.png.meta", "<<<<<<< HEAD\nGuid: 22222222222222222222222222222222\n=======\n>>>>>>> other\n");
	Stage({
		"Content/Orphan.png.meta", "Content/Copy.png", "Content/Copy.png.meta", "Content/Two.png",
		"Content/Two.png.meta", "Content/None.png", "Content/None.png.meta", "Content/Dashed.png",
		"Content/Dashed.png.meta", "Content/Marked.png", "Content/Marked.png.meta"
	});
	// 4. Collisions in the index, also non-ASCII, also of a folder, and illegal names; and one between index and disk, which
	// core.ignorecase=true lets through: the disk says Disk.PNG, the index disk.png.
	StageName("Content/README.md");
	StageName("Content/readme.MD");
	StageName("Content/ЯЩИК.bin");
	StageName("Content/ящик.bin");
	StageName("Content/Folder/a.bin");
	StageName("Content/FOLDER/b.bin");
	StageName("Content/Bad?Name.bin");
	StageName("Content/Trailing.");
	StageName("Content/AUX.bin");
	Write("Content/disk.png");
	Stage({ "Content/disk.png" });
	std::filesystem::rename(gRepo / "Content" / "disk.png", gRepo / "Content" / "Disk.PNG");

	const test::SProcessResult commit = Commit({ "-c", "core.protectNTFS=false" });
	EXPECT_EQ(commit.ExitCode, 1) << commit.Output.CStr() << commit.Errors.CStr();
	const FString all = commit.Output + commit.Errors;
	for (const FStringView expected : {
		FStringView("META002 Content/Orphan.png.meta: staged without its source"),
		FStringView("META002 Content/Гра.png: staged for delete or rename"),
		FStringView("META003 aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa is in more than one meta"),
		FStringView("Content/Base.png.meta"),
		FStringView("Content/Copy.png.meta"),
		FStringView("META004 Content/Two.png.meta: it has 2 Guid: lines"),
		FStringView("META004 Content/None.png.meta: it has 0 Guid: lines"),
		FStringView("META004 Content/Dashed.png.meta: its Guid: line is not 32"),
		FStringView("META004 Content/Marked.png.meta: it holds conflict markers"),
		FStringView("differ only in case"),
		FStringView("ЯЩИК"),
		FStringView("Content/FOLDER"),
		FStringView("PATH002 Content/Bad?Name.bin"),
		FStringView("PATH002 Content/Trailing."),
		FStringView("PATH002 Content/AUX.bin"),
		FStringView("the index has \"Content/disk.png\", the disk \"Content/Disk.PNG\""),
		FStringView("commit refused"),
	})
	{
		EXPECT_TRUE(all.Contains(expected)) << FString(expected).CStr() << " not in:\n" << all.CStr();
	}
	EXPECT_EQ(RunGit({ "rev-parse", "HEAD" }).Output.TrimEnd(), gBase) << "nothing was committed";
}

// A sparse, blobless partial clone whose remote is gone (offline): a tracked meta outside the cone has no blob here, and git
// grep dies trying to fetch it. Check 3 reads only the staged metas, whose blobs always are here, so a good staged meta is
// not called broken; check 2, which has to read every meta, says it could not and refuses, never passes as if there were no
// duplicates.
TEST_F(GitHooksTest, AMetaAPartialCloneCannotReadIsSaidAndBreaksNoOtherCheck)
{
	// Outside the cone, in a folder git sorts before Content/.
	Write("Aside/Content/Far.png");
	Write("Aside/Content/Far.png.meta", MetaText("abababababababababababababababab"));
	Stage({ "Aside/Content/Far.png", "Aside/Content/Far.png.meta" });
	ASSERT_EQ(RunGit({ "commit", "-q", "--no-verify", "-m", "Far" }).ExitCode, 0);
	const std::filesystem::path remote = gDir / "Remote.git";
	const std::filesystem::path partial = gDir / FStringView("Частковий").ToPath();
	std::error_code ec;
	std::filesystem::remove_all(remote, ec);
	std::filesystem::remove_all(partial, ec);
	ASSERT_EQ(
		test::RunGit(gGit, gDir, { "clone", "-q", "--bare", FString::FromPath(gRepo), FString::FromPath(remote) })
			.ExitCode,
		0);
	ASSERT_EQ(test::RunGit(gGit, remote, { "config", "uploadpack.allowFilter", "true" }).ExitCode, 0);
	const test::SProcessResult cloned = test::RunGit(
		gGit, gDir,
		{
			"clone", "-q", "--no-local", "--filter=blob:none", "--sparse", FString::FromPath(remote),
			FString::FromPath(partial)
		});
	ASSERT_EQ(cloned.ExitCode, 0) << cloned.Errors.CStr();
	ASSERT_EQ(test::RunGit(gGit, partial, { "sparse-checkout", "set", "Content" }).ExitCode, 0);
	std::filesystem::rename(remote, gDir / "Remote gone.git", ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();

	ASSERT_TRUE(platform::WriteFileText(partial / "Content" / "Near.png", "x\n"));
	ASSERT_TRUE(platform::WriteFileText(partial / "Content" / "Near.png.meta", MetaText(GuidC)));
	ASSERT_EQ(test::RunGit(gGit, partial, { "add", "--", "Content/Near.png", "Content/Near.png.meta" }).ExitCode, 0);
	const FString hooks = FString::FromPath(gDir / "Hooks" / "Tools" / "GitHooks", EPathStyle::Generic);
	const test::SProcessResult commit =
		test::RunGit(gGit, partial, { "-c", "core.hooksPath=" + hooks, "commit", "-q", "-m", "Near" });
	const FString all = commit.Output + commit.Errors;
	EXPECT_EQ(commit.ExitCode, 1) << all.CStr();
	EXPECT_TRUE(all.Contains("META003 not checked: git grep could not read every meta")) << all.CStr();
	EXPECT_FALSE(all.Contains("META004")) << all.CStr();
}

// META003 is a rule of one owner root, a project's or an engine's: a template an engine holds and a project made from it
// share GUIDs (FRT.bat new copies metas byte for byte), and so does a submodule, which git grep reads under the common
// submodule.recurse=true unless told not to. Two metas with one GUID in one root are still refused.
TEST_F(GitHooksTest, DuplicateGuidsCountOnlyWithinOneProjectOrEngine)
{
	Write("Templates/Demo/Demo.frtproject", "[Project]\nName=Demo\n");
	Write("Templates/Demo/Content/Base.png");
	Write("Templates/Demo/Content/Base.png.meta", MetaText(GuidA));
	Write("Templates/Demo/Plugins/Pack/Content/Other.png");
	Write("Templates/Demo/Plugins/Pack/Content/Other.png.meta", MetaText(GuidB));
	Stage({
		"Templates/Demo/Demo.frtproject", "Templates/Demo/Content/Base.png", "Templates/Demo/Content/Base.png.meta",
		"Templates/Demo/Plugins/Pack/Content/Other.png", "Templates/Demo/Plugins/Pack/Content/Other.png.meta"
	});
	// A submodule whose meta has the GUID of Content/Base.png.meta.
	const std::filesystem::path source = gDir / FStringView("Підмодуль").ToPath();
	std::error_code ec;
	std::filesystem::remove_all(source, ec);
	std::filesystem::create_directories(source / "Content", ec);
	ASSERT_EQ(test::RunGit(gGit, source, { "init", "-q" }).ExitCode, 0);
	ASSERT_TRUE(platform::WriteFileText(source / "Content" / "Base.png", "base\n"));
	ASSERT_TRUE(platform::WriteFileText(source / "Content" / "Base.png.meta", MetaText(GuidA)));
	ASSERT_EQ(test::RunGit(gGit, source, { "add", "--all" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(gGit, source, { "commit", "-q", "-m", "Sub" }).ExitCode, 0);
	const test::SProcessResult added =
		RunGit({ "-c", "protocol.file.allow=always", "submodule", "add", "-q", FString::FromPath(source), "Sub" });
	ASSERT_EQ(added.ExitCode, 0) << added.Errors.CStr();

	const test::SProcessResult apart = Commit({ "-c", "submodule.recurse=true" });
	EXPECT_EQ(apart.ExitCode, 0) << apart.Output.CStr() << apart.Errors.CStr();
	EXPECT_FALSE((apart.Output + apart.Errors).Contains("META003")) << apart.Output.CStr() << apart.Errors.CStr();

	// A copy within the template, and one within its plugin: the template's root, refused.
	Write("Templates/Demo/Plugins/Pack/Content/Copy.png.meta", MetaText(GuidA));
	Write("Templates/Demo/Plugins/Pack/Content/Copy.png");
	Stage({ "Templates/Demo/Plugins/Pack/Content/Copy.png", "Templates/Demo/Plugins/Pack/Content/Copy.png.meta" });
	const test::SProcessResult together = Commit({ "-c", "submodule.recurse=true" });
	const FString all = together.Output + together.Errors;
	EXPECT_EQ(together.ExitCode, 1) << all.CStr();
	EXPECT_TRUE(
		all.Contains("META003 aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa is in more than one meta under Templates/Demo/:"))
		<< all.CStr();
	EXPECT_TRUE(all.Contains("Templates/Demo/Content/Base.png.meta")) << all.CStr();
	EXPECT_TRUE(all.Contains("Templates/Demo/Plugins/Pack/Content/Copy.png.meta")) << all.CStr();
	EXPECT_FALSE(all.Contains("\n    Content/Base.png.meta")) << all.CStr();
	EXPECT_FALSE(all.Contains("Sub/Content")) << all.CStr();
	// A reset leaves a submodule's folder behind, and clean -fd a repository.
	std::filesystem::remove_all(gRepo / "Sub", ec);
}

TEST_F(GitHooksTest, BuildersAreCheckedOnlyInAnEngineCheckoutAndOnlyForEngineSources)
{
	// A check-builders that fails, not yet in an engine checkout.
	Write("FRT.bat", "@echo BUILD003 Test.Stub\r\n@exit /b 1\r\n");
	Write("Core/Source/Assets/Elsewhere.txt");
	Stage({ "Core/Source/Assets/Elsewhere.txt" });
	const test::SProcessResult elsewhere = Commit();
	EXPECT_EQ(elsewhere.ExitCode, 0) << elsewhere.Output.CStr() << elsewhere.Errors.CStr();

	// An engine checkout, whose AssetTool is not built.
	Write("Engine.frtengine", "[Engine]\nName=Scratch\n");
	Write("Docs/Page.md");
	Stage({ "Docs/Page.md" });
	const test::SProcessResult other = Commit();
	EXPECT_EQ(other.ExitCode, 0) << other.Output.CStr() << other.Errors.CStr();
	EXPECT_TRUE((other.Output + other.Errors).Contains("quick validate skipped: AssetTool is not built"))
		<< other.Output.CStr();

	// The one builder there is has no source under Core/Source/Assets; this is one of them.
	Write("Core/Source/Graphics/Render/RHI/ShaderCompiler.cpp");
	Stage({ "Core/Source/Graphics/Render/RHI/ShaderCompiler.cpp" });
	const test::SProcessResult builder = Commit();
	EXPECT_EQ(builder.ExitCode, 1) << builder.Output.CStr() << builder.Errors.CStr();
	EXPECT_TRUE((builder.Output + builder.Errors).Contains("BUILD003 Test.Stub"))
		<< builder.Output.CStr() << builder.Errors.CStr();
	ASSERT_EQ(RunGit({ "reset", "-q" }).ExitCode, 0);

	Write("Core/Source/Assets/Code.cpp");
	Stage({ "Core/Source/Assets/Code.cpp" });
	const test::SProcessResult assets = Commit();
	EXPECT_EQ(assets.ExitCode, 1) << assets.Output.CStr() << assets.Errors.CStr();
	EXPECT_TRUE((assets.Output + assets.Errors).Contains("BUILD003 Test.Stub"))
		<< assets.Output.CStr() << assets.Errors.CStr();
	ASSERT_EQ(RunGit({ "reset", "-q" }).ExitCode, 0);

	// The Texture builder's decoder is third-party code (ThirdParty/Stb/stb_image.h): a ThirdParty path staged alone.
	Write("ThirdParty/Stb/stb_image.h");
	Stage({ "ThirdParty/Stb/stb_image.h" });
	const test::SProcessResult thirdParty = Commit();
	EXPECT_EQ(thirdParty.ExitCode, 1) << thirdParty.Output.CStr() << thirdParty.Errors.CStr();
	EXPECT_TRUE((thirdParty.Output + thirdParty.Errors).Contains("BUILD003 Test.Stub"))
		<< thirdParty.Output.CStr() << thirdParty.Errors.CStr();
}

// Check 7 runs Tools/Lint/Style.py --staged --fix once when a C++ file is staged and not otherwise, and its refusal is the
// commit's. It runs before check 5: what it lays out in a builder's source changes the hash check-builders compares, so the
// other order would commit a source that is no longer the one recorded with its builder's version.
TEST_F(GitHooksTest, StagedCppFilesAreLaidOutBeforeTheBuildersAreChecked)
{
	if (platform::FindOnPath("py").empty() && platform::FindOnPath("python3").empty()
		&& platform::FindOnPath("python").empty())
	{
		GTEST_SKIP() << "no Python on PATH";
	}
	const std::filesystem::path lint = gDir / "Hooks" / "Tools" / "Lint";
	const std::filesystem::path arguments = lint / "arguments.txt";
	std::error_code ec;
	std::filesystem::remove(arguments, ec);

	Write("Docs/Page.md");
	Stage({ "Docs/Page.md" });
	const test::SProcessResult page = Commit();
	EXPECT_EQ(page.ExitCode, 0) << page.Output.CStr() << page.Errors.CStr();
	EXPECT_FALSE(std::filesystem::exists(arguments, ec)) << "no C++ file is staged";

	Write("Source/Code.CPP");
	Stage({ "Source/Code.CPP" });
	const test::SProcessResult code = Commit();
	EXPECT_EQ(code.ExitCode, 0) << code.Output.CStr() << code.Errors.CStr();
	EXPECT_EQ(platform::ReadFileText(arguments).value_or(FString()), "--staged --fix\n");

	// An engine checkout whose check-builders says whether the style script ran before it. The path is relative: cmd.exe
	// reads a batch file in its own code page.
	std::filesystem::remove(arguments, ec);
	Write("Engine.frtengine", "[Engine]\nName=Scratch\n");
	Write(
		"FRT.bat",
		"@if exist ..\\Hooks\\Tools\\Lint\\arguments.txt (echo laid out first) else (echo not laid out yet)\r\n@exit /b 1\r\n");
	Write("Core/Source/Assets/Code.cpp");
	Stage({ "Core/Source/Assets/Code.cpp" });
	const test::SProcessResult builders = Commit();
	EXPECT_EQ(builders.ExitCode, 1) << builders.Output.CStr() << builders.Errors.CStr();
	EXPECT_TRUE((builders.Output + builders.Errors).Contains("laid out first"))
		<< builders.Output.CStr() << builders.Errors.CStr();
	ASSERT_EQ(RunGit({ "reset", "-q" }).ExitCode, 0);

	Write("Source/Refused.h");
	Stage({ "Source/Refused.h" });
	ASSERT_TRUE(platform::WriteFileText(lint / "exit.txt", "1"));
	const test::SProcessResult refused = Commit();
	std::filesystem::remove(lint / "exit.txt", ec);
	EXPECT_EQ(refused.ExitCode, 1) << refused.Output.CStr() << refused.Errors.CStr();
	EXPECT_TRUE(refused.Errors.Contains("commit refused")) << refused.Errors.CStr();
}

// The hook starts check-builders for what is staged under Core/Source or ThirdParty, so a builder with a source elsewhere
// would go unchecked.
TEST(GitHookTriggerTest, EveryBuildersSourcesAreWhereTheHookLooks)
{
	const FStringView rows[] = {
#define FRT_BUILDER(Name, Version, Hash, Sources) Sources,
#include "Assets/BuilderVersions.inl"
#undef FRT_BUILDER
	};
	for (const FStringView row : rows)
	{
		for (const FStringView sources : row.Split(';', EStringSplit::SkipEmpty))
		{
			EXPECT_TRUE(sources.StartsWith("Core/Source/") || sources.StartsWith("ThirdParty/"))
				<< FString(sources).CStr();
		}
	}
}

// What the hook gives its tool, seen by a stand-in for AssetTool beside a copy of the hook: a script, which bash runs whatever
// its name. It refuses, because the hook shows a tool's words only then.
TEST_F(GitHooksTest, TheToolIsToldWhatToValidateAndWhichRepositoryIsCommitting)
{
	const std::filesystem::path stub = gDir / "Stub";
	const std::filesystem::path binaries = stub / "Binaries" / "Win64";
	const std::filesystem::path hooks = stub / "Tools" / "GitHooks";
	std::error_code ec;
	std::filesystem::create_directories(binaries, ec);
	CopyHooks(hooks);
	ASSERT_TRUE(platform::WriteFileText(
		binaries / "AssetTool-Development-Default.exe",
		"#!/usr/bin/env bash\n"
		"printf '%s' \"$FRT_HOOK_TOPLEVEL\" > \"${0%/*}/toplevel.txt\"\n"
		"printf 'index=%s\\n' \"$GIT_INDEX_FILE\"\n"
		"printf 'gitdir=[%s]\\n' \"$GIT_DIR\"\n"
		"printf 'arg=%s\\n' \"$@\"\n"
		"exit 1\n"));
	const auto commit = [&]
	{
		const test::SProcessResult run =
			Commit({ "-c", "core.hooksPath=" + FString::FromPath(hooks, EPathStyle::Generic) });
		EXPECT_EQ(run.ExitCode, 1) << run.Output.CStr() << run.Errors.CStr();
		return run.Output + run.Errors;
	};

	// A project in a folder of its repository, and another: found in the index, as the hook has no other way to know.
	Write("Ігри/Гра/Game.frtproject", "[Project]\nName=Game\n");
	Write("Other/Other.frtproject", "[Project]\nName=Other\n");
	Stage({ "Ігри/Гра/Game.frtproject", "Other/Other.frtproject" });
	FString all = commit();
	EXPECT_TRUE(all.Contains("arg=--project=Ігри/Гра/Game.frtproject\n")) << all.CStr();
	EXPECT_TRUE(all.Contains("arg=--project=Other/Other.frtproject\n")) << all.CStr();
	EXPECT_TRUE(all.Contains("arg=--staged\n")) << all.CStr();
	EXPECT_TRUE(all.Contains("index=.git/index\n")) << all.CStr();
	EXPECT_TRUE(all.Contains("gitdir=[]\n")) << all.CStr();
	const FString topLevel = platform::ReadFileText(binaries / "toplevel.txt").value_or(FString());
	EXPECT_EQ(platform::GetFileIdentity(topLevel.ToPath()), platform::GetFileIdentity(gRepo)) << topLevel.CStr();

	// One at the top is the project, whatever else the index holds.
	Write("Game.frtproject", "[Project]\nName=Top\n");
	all = commit();
	EXPECT_TRUE(all.Contains("arg=--project=./Game.frtproject\n")) << all.CStr();
	EXPECT_FALSE(all.Contains("arg=--project=Other")) << all.CStr();
	std::filesystem::remove(gRepo / "Game.frtproject");

	// An engine checkout validates its content, and each project it holds (a template) that has a staged path below its
	// folder: its content is committed here too. A commit that stages nothing below a template starts no tool for it.
	ASSERT_EQ(RunGit({ "reset", "-q" }).ExitCode, 0);
	Write("Engine.frtengine", "[Engine]\nName=Scratch\n");
	Write("Templates/Demo/Demo.frtproject", "[Project]\nName=Demo\n");
	Write("Templates/Blank/Blank.frtproject", "[Project]\nName=Blank\n");
	Stage({ "Templates/Demo/Demo.frtproject", "Templates/Blank/Blank.frtproject" });
	ASSERT_EQ(RunGit({ "commit", "-q", "--no-verify", "-m", "Templates" }).ExitCode, 0);
	Write("Docs/Page.md");
	Stage({ "Docs/Page.md" });
	all = commit();
	EXPECT_TRUE(all.Contains("arg=--engine\n")) << all.CStr();
	EXPECT_FALSE(all.Contains("arg=--project")) << all.CStr();

	Write("Templates/Demo/Content/New.png");
	Stage({ "Templates/Demo/Content/New.png" });
	all = commit();
	EXPECT_TRUE(all.Contains("arg=--engine\n")) << all.CStr();
	EXPECT_TRUE(all.Contains("arg=--project=Templates/Demo/Demo.frtproject\n")) << all.CStr();
	EXPECT_FALSE(all.Contains("arg=--project=Templates/Blank")) << all.CStr();
}

// The engine's own hook with the engine's own AssetTool: check 6 refuses a meta that checks 1-5 let through, one whose Guid
// line is valid but which does not parse (META004), and it sees what `git commit -a` is about to commit, a working-tree
// change nobody staged, through the GIT_INDEX_FILE git hands the hook. A usage error of a tool that knows the verb refuses
// too; only a tool built before the verb existed is skipped (B4 left that open). The hook names the Development AssetTool;
// a copy of it runs beside a stand-in for that name which runs the AssetTool of this very build, which the build made with
// Core-Test, so a Debug run never tests a stale Development tool.
TEST_F(GitHooksTest, AModifiedMetaThatDoesNotParseIsRefusedThroughTheToolsQuickValidate)
{
	const FString stem = FString::FromPath(platform::GetExecutablePath().stem());
	const FStringView configuration =
		stem.View().RightChop(stem.StartsWith("Core-Test") ? FStringView("Core-Test").Len() : stem.Len());
	const std::filesystem::path tool =
		platform::GetExecutablePath().parent_path() / ("AssetTool" + FString(configuration) + ".exe").ToPath();
	if (!std::filesystem::exists(tool))
	{
		GTEST_SKIP() << "this build's AssetTool is not built";
	}
	const std::filesystem::path engine = gDir / "Engine";
	const std::filesystem::path engineHooks = engine / "Tools" / "GitHooks";
	const std::filesystem::path binaries = engine / "Binaries" / "Win64";
	std::error_code ec;
	std::filesystem::create_directories(binaries, ec);
	CopyHooks(engineHooks);
	ASSERT_TRUE(platform::WriteFileText(
		binaries / "AssetTool-Development-Default.exe",
		FString::Format("#!/usr/bin/env bash\nexec \"{}\" \"$@\"\n", FString::FromPath(tool, EPathStyle::Generic))));

	Write(
		"Game.frtproject",
		FString::Format(
			"[Project]\nName=Game\nEngine={}\n", FString::FromPath(paths::GetEngineDir(), EPathStyle::Generic)));
	Write("Content/Гра.png.meta", MetaText(GuidB) + "Labels: [ unclosed\n");

	const FString hooks = FString::FromPath(engineHooks, EPathStyle::Generic);
	const test::SProcessResult commit =
		RunGit({ "-c", "core.hooksPath=" + hooks, "commit", "-a", "-q", "-m", "A test's commit" });
	const FString all = commit.Output + commit.Errors;
	EXPECT_EQ(commit.ExitCode, 1) << all.CStr();
	EXPECT_TRUE(all.Contains("META004")) << all.CStr();
	EXPECT_TRUE(all.Contains("/Project/Гра.png.meta")) << all.CStr();
	EXPECT_FALSE(all.Contains("quick validate skipped")) << all.CStr();
	EXPECT_EQ(RunGit({ "rev-parse", "HEAD" }).Output.TrimEnd(), gBase) << "nothing was committed";
}

TEST_F(GitHooksTest, SetupHooksSetsCoreHooksPathAndNothingElse)
{
	// A scratch engine inside a project, as FRT.bat runs it. No Engine.frtengine yet: if --hooks fell through to the rest of
	// setup, it would fail.
	const std::filesystem::path premake =
		paths::GetEngineDir() / "ThirdParty" / "premake-5.0.0-beta2-windows" / "premake5.exe";
	const std::filesystem::path embedded = gDir / FStringView("Вбудований проєкт").ToPath();
	const std::filesystem::path engine = embedded / "Engine";
	std::error_code ec;
	std::filesystem::create_directories(engine, ec);
	std::filesystem::copy_file(
		paths::GetEngineDir() / "premake5.lua", engine / "premake5.lua",
		std::filesystem::copy_options::overwrite_existing, ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	std::filesystem::copy(
		paths::GetEngineDir() / "Premake", engine / "Premake",
		std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	ASSERT_EQ(test::RunGit(gGit, engine, { "init", "-q" }).ExitCode, 0);

	const auto setup = [&] (std::vector<FString> Options)
	{
		Options.insert(Options.begin(), { "--file=" + FString::FromPath(engine / "premake5.lua"), "setup" });
		return test::RunProcess(premake, Options, engine);
	};
	const auto hooksPath = [&] (const std::filesystem::path& Clone = {})
	{
		return test::RunGit(gGit, Clone.empty() ? engine : Clone, { "config", "--local", "--get", "core.hooksPath" })
			.Output.TrimEnd();
	};

	// Another tool's hooks (husky, a team's folder): git runs one folder's, so setup neither replaces nor removes them.
	ASSERT_EQ(test::RunGit(gGit, engine, { "config", "--local", "core.hooksPath", ".husky" }).ExitCode, 0);
	const test::SProcessResult foreign = setup({ "--hooks" });
	EXPECT_NE(foreign.ExitCode, 0) << foreign.Output.CStr() << foreign.Errors.CStr();
	EXPECT_TRUE((foreign.Output + foreign.Errors).Contains(".husky")) << foreign.Output.CStr() << foreign.Errors.CStr();
	EXPECT_EQ(hooksPath(), ".husky");
	const test::SProcessResult foreignOff = setup({ "--hooks=off" });
	EXPECT_EQ(foreignOff.ExitCode, 0) << foreignOff.Output.CStr() << foreignOff.Errors.CStr();
	EXPECT_TRUE(foreignOff.Output.Contains("left as it is")) << foreignOff.Output.CStr();
	EXPECT_EQ(hooksPath(), ".husky");
	ASSERT_EQ(test::RunGit(gGit, engine, { "config", "--local", "--unset", "core.hooksPath" }).ExitCode, 0);

	// The clone's own hooks FRT's pass on are named, and so is one they do not, which stops running.
	CopyHooks(engine / "Tools" / "GitHooks");
	for (const char* name : { "pre-push", "commit-msg", "reference-transaction" })
	{
		ASSERT_TRUE(platform::WriteFileText(engine / ".git" / "hooks" / name, "#!/bin/sh\nexit 0\n"));
	}
	// A clone that uses Git LFS is told that a later git lfs install's "Hook already exists" is expected, and not to
	// force it.
	ASSERT_TRUE(platform::WriteFileText(engine / ".gitattributes", "*.bin filter=lfs diff=lfs merge=lfs -text\n"));
	ASSERT_EQ(test::RunGit(gGit, engine, { "add", ".gitattributes" }).ExitCode, 0);
	ASSERT_EQ(
		test::RunGit(gGit, engine, { "config", "--local", "filter.lfs.process", "git-lfs filter-process" }).ExitCode,
		0);
	const test::SProcessResult on = setup({ "--hooks" });
	EXPECT_EQ(on.ExitCode, 0) << on.Output.CStr() << on.Errors.CStr();
	EXPECT_EQ(hooksPath(), "Tools/GitHooks") << on.Output.CStr();
	EXPECT_TRUE(on.Output.Contains("run this clone's own as well: commit-msg, pre-push.")) << on.Output.CStr();
	EXPECT_TRUE(on.Output.Contains("do not pass on to this clone's own reference-transaction: it does not run"))
		<< on.Output.CStr();
	EXPECT_TRUE(on.Output.Contains("never run 'git lfs update --force'")) << on.Output.CStr();
	// FRT's own, set again: replaced, not refused.
	EXPECT_EQ(setup({ "--hooks" }).ExitCode, 0);
	EXPECT_FALSE(std::filesystem::exists(engine / "FRTEngine2.sln")) << "--hooks generates nothing";

	const test::SProcessResult off = setup({ "--hooks=off" });
	EXPECT_EQ(off.ExitCode, 0) << off.Output.CStr() << off.Errors.CStr();
	EXPECT_EQ(hooksPath(), "");
	EXPECT_EQ(setup({ "--hooks=off" }).ExitCode, 0) << "already off is fine";

	const test::SProcessResult wrong = setup({ "--hooks=maybe" });
	EXPECT_NE(wrong.ExitCode, 0);
	EXPECT_EQ(hooksPath(), "");

	// A project's clone. An engine inside it is named relatively, so the clone can move; a shared one has only its absolute path.
	ASSERT_TRUE(platform::WriteFileText(engine / "Engine.frtengine", "[Engine]\nName=Scratch\nVersion=1\n"));
	ASSERT_TRUE(platform::WriteFileText(embedded / "Game.frtproject", "[Project]\nName=Game\nEngine=Engine\n"));
	ASSERT_EQ(test::RunGit(gGit, embedded, { "init", "-q" }).ExitCode, 0);
	const test::SProcessResult inside =
		setup({ "--hooks", "--project=" + FString::FromPath(embedded / "Game.frtproject") });
	EXPECT_EQ(inside.ExitCode, 0) << inside.Output.CStr() << inside.Errors.CStr();
	EXPECT_EQ(hooksPath(embedded), "Engine/Tools/GitHooks") << inside.Output.CStr();

	const std::filesystem::path shared = gDir / FStringView("Спільний проєкт").ToPath();
	std::filesystem::create_directories(shared, ec);
	const FString engineName = FString::Format("../{}/Engine", FString::FromPath(embedded.filename()));
	ASSERT_TRUE(platform::WriteFileText(
		shared / "Other.frtproject", FString::Format("[Project]\nName=Other\nEngine={}\n", engineName)));
	ASSERT_EQ(test::RunGit(gGit, shared, { "init", "-q" }).ExitCode, 0);
	const test::SProcessResult outside =
		setup({ "--hooks", "--project=" + FString::FromPath(shared / "Other.frtproject") });
	EXPECT_EQ(outside.ExitCode, 0) << outside.Output.CStr() << outside.Errors.CStr();
	EXPECT_TRUE(std::filesystem::path(hooksPath(shared).ToPath()).is_absolute()) << hooksPath(shared).CStr();
	EXPECT_TRUE(hooksPath(shared).EndsWith("Engine/Tools/GitHooks")) << hooksPath(shared).CStr();

	// A project in a folder of its repository: git reads the value from the top of the work tree.
	const std::filesystem::path outer = gDir / FStringView("Зовнішнє сховище").ToPath();
	const std::filesystem::path below = outer / FStringView("Гра").ToPath();
	std::filesystem::create_directories(below, ec);
	std::filesystem::rename(engine, below / "Engine", ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	ASSERT_TRUE(platform::WriteFileText(below / "Game.frtproject", "[Project]\nName=Game\nEngine=Engine\n"));
	ASSERT_EQ(test::RunGit(gGit, outer, { "init", "-q" }).ExitCode, 0);
	const std::vector<FString> folderOptions = {
		"--file=" + FString::FromPath(below / "Engine" / "premake5.lua"), "setup", "--hooks",
		"--project=" + FString::FromPath(below / "Game.frtproject")
	};
	const test::SProcessResult folder = test::RunProcess(premake, folderOptions, below / "Engine");
	EXPECT_EQ(folder.ExitCode, 0) << folder.Output.CStr() << folder.Errors.CStr();
	EXPECT_EQ(hooksPath(below), "Гра/Engine/Tools/GitHooks") << folder.Output.CStr();

	// The same project with an engine on another drive, which no relative path reaches: this engine, from the temporary folder.
	const std::filesystem::path realEngine = paths::GetEngineDir();
	if (realEngine.root_name() != gDir.root_name())
	{
		const std::filesystem::path other = outer / FStringView("Інша гра").ToPath();
		std::filesystem::create_directories(other, ec);
		ASSERT_TRUE(platform::WriteFileText(
			other / "Other.frtproject",
			FString::Format("[Project]\nName=Other\nEngine={}\n", FString::FromPath(realEngine, EPathStyle::Generic))));
		const std::vector<FString> driveOptions = {
			"--file=" + FString::FromPath(realEngine / "premake5.lua"), "setup", "--hooks",
			"--project=" + FString::FromPath(other / "Other.frtproject")
		};
		// This runs the real engine's setup from the real engine: whatever goes wrong, the developer's own clone keeps its
		// core.hooksPath (setup falls back to the engine's clone when no project resolves).
		const test::SProcessResult realBefore =
			test::RunGit(gGit, realEngine, { "config", "--local", "--get", "core.hooksPath" });
		const test::SProcessResult drive = test::RunProcess(premake, driveOptions, realEngine);
		const test::SProcessResult realAfter =
			test::RunGit(gGit, realEngine, { "config", "--local", "--get", "core.hooksPath" });
		EXPECT_EQ(realAfter.Output, realBefore.Output) << "the real engine's clone was changed";
		if (realAfter.Output != realBefore.Output)
		{
			(void)(realBefore.ExitCode == 0
				? test::RunGit(gGit, realEngine, { "config", "--local", "core.hooksPath", realBefore.Output.TrimEnd() })
				: test::RunGit(gGit, realEngine, { "config", "--local", "--unset", "core.hooksPath" }));
		}
		EXPECT_EQ(drive.ExitCode, 0) << drive.Output.CStr() << drive.Errors.CStr();
		EXPECT_TRUE(drive.Output.Contains(FString::FromPath(other.filename())))
			<< "set for the project's clone: " << drive.Output.CStr();
		EXPECT_EQ(
			platform::GetFileIdentity(hooksPath(other).ToPath()),
			platform::GetFileIdentity(realEngine / "Tools" / "GitHooks"))
			<< hooksPath(other).CStr();
	}
}
