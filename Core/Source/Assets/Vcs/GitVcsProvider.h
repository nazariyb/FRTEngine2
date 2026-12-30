#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <thread>
#include <vector>

#include "Assets/Vcs/VcsProvider.h"
#include "Platform/Process.h"


/**
 * Git (design §12.9), run as `git.exe` found on PATH alone, one blocking process per call that needs it. FRT is not a git
 * client: it never commits, syncs or reverts, and stages exactly one kind of change, a case-only rename of a tracked file,
 * which `core.ignorecase=true` would otherwise hide. New files are left for the user to stage.
 *
 * Every git command runs from the mount root (while that does not exist, from the nearest folder above it), so a mount in a
 * submodule or a worktree talks to its own repository, and never compares a path git prints with one FRT holds: a path is
 * the mount-relative name plus the mount's prefix below the top level, which git itself reports, so a subst or mapped drive
 * or a junction in the path cannot make them disagree. Each command lists the whole mount once (`ls-tree`, `status`) and the
 * batch is looked up in the result, so no command line ever grows with the batch. A repository committed inside the mount
 * (a submodule under Content/) is its own: git lists its gitlink and never a file below it, so committed facts and status
 * of those files are asked of a provider of that repository, made on first use, and its locks make this one busy.
 *
 * IsBusy, IsRewritingTree and the path getters only stat or read what Detect resolved: they spawn nothing. But a stat waits
 * with the whole volume while that stands still, for a second and more, so a frame asks PeekBusy and PeekRewritingTree: a
 * thread of this provider's own looks, for the nested ones too, and starts with the first peek. Every other call that asks
 * git blocks on a process, so it belongs on a worker. All are thread-safe after Detect, which happens once, before the
 * provider is shared.
 */
namespace frt::assets
{
class FRT_CORE_API CGitVcsProvider final : public IVcsProvider
{
public:
	// True when MountRoot is in a work tree. False leaves this provider unusable (the caller falls back to None), and warns
	// once if a `.git` is there all the same: no git on PATH, or git refusing it (dubious ownership), quoting git's reason.
	// A mount root that does not exist yet is in the repository of the nearest folder above it, and git runs from there
	// until the root appears.
	// Under a pre-commit hook (FRT_HOOK_TOPLEVEL set), only the provider of the committing repository keeps the hook's
	// GIT_INDEX_FILE; every other one's git runs without it, and its GetStaged lists nothing: that repository's staged
	// files are not in this commit, and its own commit's hook checks them.
	virtual bool Detect (const FString& MountRoot) override;
	virtual bool IsBusy () const override;
	virtual bool IsRewritingTree () const override;
	[[nodiscard]] virtual std::optional<bool> PeekBusy (VcsMoment_T NotBefore = {}) const override;
	[[nodiscard]] virtual std::optional<bool> PeekRewritingTree (VcsMoment_T NotBefore = {}) const override;
	virtual SVcsResult CheckOut (std::span<const FString> Files) override;

	virtual SVcsResult Add (std::span<const FString> Files) override
	{
		(void)Files;
		return {};
	}

	virtual SVcsResult Move (std::span<const SVcsMove> Moves) override;
	virtual SVcsResult Delete (std::span<const FString> Files) override;
	virtual SVcsResult MoveWatched (std::span<const SVcsMove> Moves, VcsWatch_I& Watch) override;
	virtual SVcsResult DeleteWatched (std::span<const FString> Files, VcsWatch_I& Watch) override;
	// The stamp is the write time of the git dir: every command that writes makes, renames or deletes a file right in it. A
	// commit that waits for its message is Quiet, as it is for IsRewritingTree.
	[[nodiscard]] virtual VcsLook_D Look () const override;
	virtual void PrepareLook (std::span<const FString> Files) override;
	[[nodiscard]] virtual FString FindLockFile () const override;
	[[nodiscard]] virtual uint32 GetPatienceMs () const override { return LockWarningMs; }
	// In a stash made since: among what it holds of the files that git did not know, or, unless they are new, of the changes to
	// those that it knew. The bytes are compared by the ids that git gives them, as they are or as git would store them. What
	// cannot be compared within kCompareMs is not put away.
	virtual SVcsResult FindPutAway (
		std::span<const VcsMissing_D> Files,
		std::chrono::system_clock::time_point Since,
		std::vector<bool>& Out,
		const std::function<bool()>& ShouldStop = {}) override;
	// In HEAD, under the portable fold, so a file renamed in another case outside git still counts. An unborn HEAD
	// (`FRT.bat new` commits nothing) means nothing is committed, not an error.
	virtual SVcsResult GetCommittedFacts (std::span<const FString> Files, std::vector<bool>& OutCommitted) override;
	// A file git ignores is Untracked: it will not travel with the commit, which is what a status is asked for. A file git
	// does not list and that is not on disk is Untracked too.
	virtual SVcsResult StatusOf (std::span<const FString> Files, std::vector<SVcsStatus>& Out) override;
	virtual SVcsResult GetStaged (std::vector<FString>& OutFiles) override;
	[[nodiscard]] virtual FStringView GetName () const override { return "Git"; }
	[[nodiscard]] virtual FString GetRestoreCommand (const FString& File) const override;
	[[nodiscard]] virtual FString GetAddCommand (const FString& File) const override;

	// What Detect resolved, absolute. The git dir is this work tree's own: a worktree's or a submodule's, not the common one.
	[[nodiscard]] const std::filesystem::path& GetTopLevel () const { return TopLevel; }
	[[nodiscard]] const std::filesystem::path& GetGitDir () const { return GitDir; }
	[[nodiscard]] const std::filesystem::path& GetCommonDir () const { return CommonDir; }

	// A crash during a git command leaves index.lock behind, and every hold would then last for ever without a word. Held
	// this long without a break logs one warning naming the file. It never deletes it: only a person knows no git is running.
	static constexpr uint32 StaleLockWarningMs = 30000u;
	void SetStaleLockWarningMsForTest (uint32 Ms) { LockWarningMs = Ms; }

	// What a peek learned is good for this long from when it came.
	static constexpr uint32 kPeekGoodMs = 250u;
	// Longer than any command here takes on a healthy repository; a hung git must not hold a worker for good.
	static constexpr uint32 kTimeoutMs = 120000u;
	static constexpr uint32 kCompareMs = 20000u;
	// Runs on the peeks' thread before each look of it, as a drive that does not answer would.
	void SetBeforePeekForTest (std::function<void()> Before);

private:
	// Which of the two locks git holds: none, one that rewrites the tree, or index.lock kept by a commit that waits for its
	// message (CheckLocks says how it tells); or that a `git stash` goes on. Stats only, and a listing of the git dir when
	// something was written there. Warns once of a lock held too long.
	enum class ELockHeld : uint8
	{
		None,
		Rewriting,
		CommitMessage,
		Stash
	};

	[[nodiscard]] ELockHeld CheckLocks () const;
	// The index of its own that a `git stash` works on, while the stash goes on, though git deletes the file before it takes
	// the untracked files out of the tree; empty when there is none. One that a killed stash left is none after a while.
	[[nodiscard]] std::filesystem::path FindStash () const;
	// The mount root, or while it does not exist the nearest folder above it that did at Detect (git cannot start in a folder
	// that is not there). RunGit runs there; RunGitIn where it is told.
	[[nodiscard]] std::filesystem::path GetWorkingDir () const;
	// ShouldStop: git ends once it says so (the pool cancels the task that asks, and a module barrier waits for it). For
	// reading alone.
	[[nodiscard]] platform::SToolProcessResult RunGit (
		std::vector<FString> Arguments,
		const std::function<bool()>& ShouldStop = {}) const;
	[[nodiscard]] platform::SToolProcessResult RunGitIn (
		const std::filesystem::path& WorkingDir,
		std::vector<FString> Arguments,
		const std::function<bool()>& ShouldStop = {},
		uint32 TimeoutMs = kTimeoutMs) const;
	// A case-only rename of a file below a gitlink is the submodule's to make: git here does not know the file.
	[[nodiscard]] SVcsResult MoveOne (const SVcsMove& Move);


	// A file whose name a stash has, and what it holds there.
	struct Candidate_D
	{
		size_t File = 0u;           // among those that were asked for
		FString Name;               // as git names it
		std::vector<FString> Ids;   // of the blobs, one for each stash
	};


	// FindPutAway, but for what a stop leaves in Out.
	[[nodiscard]] SVcsResult FindInStashes (
		std::span<const VcsMissing_D> Files,
		std::chrono::system_clock::time_point Since,
		std::vector<bool>& Out,
		const std::function<bool()>& ShouldStop);
	// Sets those of Out whose LastName has the bytes of one of the ids.
	void CompareWithStash (
		std::span<const VcsMissing_D> Files,
		std::vector<Candidate_D> Candidates,
		std::vector<bool>& Out,
		const std::function<bool()>& ShouldStop) const;
	// The gitlinks (mode 160000) the index holds below the working directory, as git names ("/"-ended). Whatever the
	// submodule's ignore setting or state: `git status` leaves out a clean one, and one .gitmodules or
	// diff.ignoreSubmodules tells it to ignore, whose files must still be asked of their own repository. Empty when git
	// cannot say.
	[[nodiscard]] std::vector<FString> ListIndexGitlinks (const std::function<bool()>& ShouldStop = {}) const;
	// The deepest of Gitlinks that File (absolute) is below; null when none.
	[[nodiscard]] const FString* FindGitlinkOf (const FString& File, std::span<const FString> Gitlinks) const;
	// The name below the top level git would print for File; empty when File is not under this mount.
	[[nodiscard]] FString MakeGitName (const FString& File) const;
	// `git mv` needs names relative to where it runs; false when a file is not under this mount.
	[[nodiscard]] bool MakeMountRelative (const FString& File, FString& Out) const;
	// The provider of the repository committed at Gitlink (its git name, "/"-ended), made on first use; null, after one
	// warning, when it is not checked out.
	[[nodiscard]] CGitVcsProvider* FindNested (const FString& Gitlink);
	// Takes from InOutOwn the files below one of Gitlinks and asks each one's provider about them, Ask(provider, indices).
	template <typename TAsk>
	[[nodiscard]] SVcsResult AskNested (
		std::span<const FString> Files,
		std::span<const FString> Gitlinks,
		std::vector<size_t>& InOutOwn,
		TAsk&& Ask);


	struct SNested
	{
		FString Gitlink;
		std::unique_ptr<CGitVcsProvider> Provider;   // null: not checked out
	};


	mutable std::mutex NestedMutex;   // IsBusy reads Nested on the owner thread while a worker may add to it
	std::vector<SNested> Nested;

	std::filesystem::path Git;   // empty until Detect succeeds
	std::filesystem::path MountRoot;
	std::filesystem::path TopLevel;
	std::filesystem::path GitDir;
	std::filesystem::path CommonDir;
	FString Prefix;                                 // the mount below the top level: "" or "Content/"
	FString MissingTail;                            // the part of the prefix that did not exist at Detect, "/"-ended; "" when it all did
	std::filesystem::path WorkingDirWhileMissing;   // the folder above it that did; empty when the mount root existed
	std::vector<std::filesystem::path> OtherBusyFiles;
	std::filesystem::path IndexLock;
	std::filesystem::path HeadLock;
	std::filesystem::path CommitMessage;           // COMMIT_EDITMSG
	std::vector<FString> UnsetEnvironment;         // GIT_INDEX_FILE when a hook gave it for another repository (Detect)
	bool bAnotherRepositoryIsCommitting = false;   // and then GetStaged lists nothing
	uint32 LockWarningMs = StaleLockWarningMs;
	mutable std::atomic<uint64> LockHeldSinceMs = 0u;   // 0: not held at the last look
	mutable std::atomic<bool> bLockWarned = false;


	// Of a file `index.stash.<process>`, or of its `.lock`.
	struct StashFile_D
	{
		std::filesystem::path File;
		uint32 ProcessId = 0u;
		uint64 WrittenMs = 0u;
	};


	mutable std::mutex StashMutex;   // of what FindStash remembers
	mutable std::vector<StashFile_D> StashFiles;
	mutable int64 StashListedAt = 0;   // the git dir's write time that they were listed at; 0: list again
	mutable StashFile_D Stash;         // the last one whose process was seen alive
	mutable uint64 StashSeenMs = 0u;


	struct Seen_D
	{
		bool bBusy = false;
		bool bRewriting = false;
	};


	struct Peeks_T
	{
		std::mutex Mutex;
		std::condition_variable_any Changed;
		bool bWanted = false;   // until the look that was asked for has ended
		std::optional<Seen_D> Last;
		VcsMoment_T BeganAt;   // the look that Last is of
		VcsMoment_T CameAt;
		std::optional<VcsMoment_T> OwedSince;   // the last peek got no answer
		std::function<void()> BeforeForTest;
		std::jthread Thread;
	};


	[[nodiscard]] std::optional<Seen_D> Peek (VcsMoment_T NotBefore) const;
	void RunPeeks (const std::stop_token& Stop) const;

	mutable Peeks_T Peeks;   // the last member: its thread ends before what it reads goes
};
}
