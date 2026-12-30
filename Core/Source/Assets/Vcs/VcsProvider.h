#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Enum.h"
#include "Containers/String.h"


/**
 * What FRT needs from a version-control system (design §12.9), and nothing more: FRT is not a VCS client. It needs writes
 * the VCS accepts (Perforce keeps unopened files read-only), an asset and its `.meta` kept together in every add, move and
 * delete, and to know when the VCS is rewriting the tree so automatic repairs wait. Used by the editor and AssetTool only,
 * never by the runtime or a package.
 *
 * `--ci` and guests make only read calls (IsBusy, IsRewritingTree, GetCommittedFacts, StatusOf, GetStaged), never CheckOut,
 * Add, Move or Delete. The pre-commit hook's `validate --staged --ci` does not wait on IsBusy either, because `git commit -a`
 * holds index.lock while the hook runs.
 *
 * Reader verbs that need no VCS pass no provider and run no Detect, and every call that spawns a process runs on a worker:
 * only IsBusy and IsRewritingTree, which are stats, run on the owner thread.
 */
namespace frt::assets
{
enum class EVcsError : uint8
{
	None,
	Busy,
	ReadOnly,
	LockedByOther,
	NotLatest,
	Offline,
	Failed
};


// The message names files and owners.
struct SVcsResult
{
	EVcsError Error = EVcsError::None;
	FString Message;
};


enum class EVcsState : uint8
{
	Untracked,
	Clean,
	Modified,
	Added,
	Deleted,
	Conflicted,
	OpenedByOther,
	LockedByOther,
	OutOfDate
};


// Owner: who holds the lock or the open file.
struct SVcsStatus
{
	EVcsState State = EVcsState::Untracked;
	FString Owner;
};


struct SVcsMove
{
	FString From;
	FString To;
};


using VcsMoment_T = std::chrono::steady_clock::time_point;


// What a command of the VCS that somebody runs beside us does to the tree, as far as its own files tell.
enum class VcsActivity_E : uint8
{
	Quiet,
	Locked,     // any command, for a moment as a rule: one that only looks at the files too
	Rewriting   // one that puts files away and brings others: it goes on until nothing is seen of it any more
};


struct VcsLook_D
{
	VcsActivity_E Activity = VcsActivity_E::Quiet;
	uint64 Stamp = 0u;      // another one whenever a command has written anything. 0: this VCS tells nothing of its commands
	uint32 QuietMs = ~0u;   // how long ago that was
};


// A file that is not where somebody left it (IVcsProvider::FindPutAway).
struct VcsMissing_D
{
	FString File;        // where it was, absolute
	FString LastName;    // absolute: another name that it has still, so that its bytes can be compared. Empty: it has none
	bool bNew = false;   // it was made while the VCS was at work, so a file of that name that the VCS knew already is another one
};


enum class VcsFailure_E : uint8
{
	GoBack,   // as a batch that nobody watches: what moved already moves back
	TryAgain,
	Stop   // what is done stays, and the call ends with Busy
};


/**
 * Whoever wants to look at the tree before each file of a batch, and to know of each file at once (IVcsProvider::MoveWatched).
 * A file is named by its place in the batch.
 */
class VcsWatch_I
{
public:
	virtual ~VcsWatch_I () = default;
	virtual bool BeforeFile (size_t File) = 0;   // false: the batch stops here, what is done stays, and the call ends with Busy
	virtual void AfterFile (size_t File) = 0;    // it is moved or deleted
	virtual VcsFailure_E OnFailure (size_t File) = 0;
	virtual void AfterBack (size_t File) = 0;   // it was moved, and is at its old place again
};


class IVcsProvider   // one instance per mount; every call takes a batch of absolute paths
{
public:
	virtual ~IVcsProvider () = default;
	virtual bool Detect (const FString& MountRoot) = 0;                 // claims the mount, once at start-up
	virtual bool IsBusy () const = 0;                                   // the VCS is rewriting the tree right now
	virtual SVcsResult CheckOut (std::span<const FString> Files) = 0;   // writable and opened for edit
	virtual SVcsResult Add (std::span<const FString> Files) = 0;
	virtual SVcsResult Move (std::span<const SVcsMove> Moves) = 0;   // case-only renames included
	virtual SVcsResult Delete (std::span<const FString> Files) = 0;
	virtual SVcsResult GetCommittedFacts (std::span<const FString> Files, std::vector<bool>& OutCommitted) = 0;
	virtual SVcsResult StatusOf (std::span<const FString> Files, std::vector<SVcsStatus>& Out) = 0;
	// validate --staged (added at M4). OutFiles: absolute paths, like every other call here, and only those under this
	// provider's mount, whatever form the VCS prints them in (git: relative to a top level that can sit above the mount).
	// None: empty. Git under a pre-commit hook of another repository: empty, since nothing staged here is in that commit.
	virtual SVcsResult GetStaged (std::vector<FString>& OutFiles) = 0;
	// The file watcher's hold (added at M4), narrower than IsBusy so that an open merge holds repairs but never hot reload.
	// Git: index.lock, HEAD.lock or a stash that goes on, and not an index.lock a commit keeps while it waits for its message.
	virtual bool IsRewritingTree () const { return IsBusy(); }

	// The same two for the thread that draws the frames, which must not wait for the drive: nullopt while it is not known,
	// and then it is soon. Whoever holds something back takes that for busy and asks again; nothing is refused for it.
	// NotBefore: what was seen earlier is no answer, for whoever asks once more to learn what has happened since.
	[[nodiscard]] virtual std::optional<bool> PeekBusy (VcsMoment_T /*NotBefore*/ = {}) const { return IsBusy(); }

	[[nodiscard]] virtual std::optional<bool> PeekRewritingTree (VcsMoment_T /*NotBefore*/ = {}) const
	{
		return IsRewritingTree();
	}

	// For an operation that goes on while somebody runs a command of the VCS. Stats, as IsRewritingTree.
	[[nodiscard]] virtual VcsLook_D Look () const { return {}; }

	// Before the first Look of an operation on Files: from then on it sees the commands in every repository that has one of
	// them. On a worker: it may ask the VCS.
	virtual void PrepareLook (std::span<const FString> Files) { (void)Files; }

	// The file that a command of the VCS keeps while it is at work and that stands in the way of others, where one is there now:
	// a command that crashed has left it, and only a person can tell. Empty: none.
	[[nodiscard]] virtual FString FindLockFile () const { return {}; }

	// How long a command of the VCS is waited for before that is given up.
	[[nodiscard]] virtual uint32 GetPatienceMs () const { return 30000u; }

	// Which of Files the VCS has put away since then and can bring back (Git: into a stash). One that has a LastName counts
	// only when the VCS has the very bytes that are there. On a worker: it asks the VCS. Once ShouldStop says so, which is
	// asked on this thread, it comes back at once with an error, and Out has none of them.
	virtual SVcsResult FindPutAway (
		std::span<const VcsMissing_D> Files,
		std::chrono::system_clock::time_point Since,
		std::vector<bool>& Out,
		const std::function<bool()>& ShouldStop = {})
	{
		(void)Since;
		(void)ShouldStop;
		Out.assign(Files.size(), false);
		return {};
	}

	// Move and Delete with somebody who is asked before each file. A provider that does not know better asks before the first
	// one and tells of all when they are done.
	virtual SVcsResult MoveWatched (std::span<const SVcsMove> Moves, VcsWatch_I& Watch)
	{
		return RunWatched(Moves.size(), Watch, [&] { return Move(Moves); });
	}

	virtual SVcsResult DeleteWatched (std::span<const FString> Files, VcsWatch_I& Watch)
	{
		return RunWatched(Files.size(), Watch, [&] { return Delete(Files); });
	}

	// Added at M4, for what a person is shown, so that no caller downcasts or hard-codes one VCS's text. The name is what
	// `status` and the Stats panel print per mount: "None", "Git". The commands are never run, only shown and copied, since
	// FRT neither reverts nor stages: restoring File from the VCS (Git: `git checkout -- <file>`) and adding File to it (Git:
	// `git add <file>`, VCS003's hint). Empty: this provider has no such command, so the fix-it is absent, as under None.
	[[nodiscard]] virtual FStringView GetName () const = 0;

	[[nodiscard]] virtual FString GetRestoreCommand (const FString& File) const
	{
		(void)File;
		return {};
	}

	[[nodiscard]] virtual FString GetAddCommand (const FString& File) const
	{
		(void)File;
		return {};
	}

private:
	template <typename TBatch>
	static SVcsResult RunWatched (size_t Count, VcsWatch_I& Watch, TBatch&& Batch)
	{
		if (Count == 0u || !Watch.BeforeFile(0u))
		{
			return { Count == 0u ? EVcsError::None : EVcsError::Busy, FString() };
		}
		SVcsResult result = Batch();
		for (size_t file = 0u; result.Error == EVcsError::None && file < Count; ++file)
		{
			Watch.AfterFile(file);
		}
		return result;
	}
};


/**
 * The provider of one mount. Setting is [AssetsEditor] VcsProvider: "None", "Git", or "Auto", which tries each provider's
 * Detect and falls back to None. Spawns a process when it detects: call it on a worker. The object exists only once that
 * has returned, so a live host hands it over with CAssetRepairs::SetProvider (SLifecycleDesc::bProvidersPending).
 */
[[nodiscard]] FRT_CORE_API std::unique_ptr<IVcsProvider> MakeVcsProvider (
	FStringView Setting,
	const FString& MountRoot);
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::EVcsError,
	FRT_ENUM_ENTRY(frt::assets::EVcsError, None),
	FRT_ENUM_ENTRY(frt::assets::EVcsError, Busy),
	FRT_ENUM_ENTRY(frt::assets::EVcsError, ReadOnly),
	FRT_ENUM_ENTRY(frt::assets::EVcsError, LockedByOther),
	FRT_ENUM_ENTRY(frt::assets::EVcsError, NotLatest),
	FRT_ENUM_ENTRY(frt::assets::EVcsError, Offline),
	FRT_ENUM_ENTRY(frt::assets::EVcsError, Failed));

FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::EVcsState,
	FRT_ENUM_ENTRY(frt::assets::EVcsState, Untracked),
	FRT_ENUM_ENTRY(frt::assets::EVcsState, Clean),
	FRT_ENUM_ENTRY(frt::assets::EVcsState, Modified),
	FRT_ENUM_ENTRY(frt::assets::EVcsState, Added),
	FRT_ENUM_ENTRY(frt::assets::EVcsState, Deleted),
	FRT_ENUM_ENTRY(frt::assets::EVcsState, Conflicted),
	FRT_ENUM_ENTRY(frt::assets::EVcsState, OpenedByOther),
	FRT_ENUM_ENTRY(frt::assets::EVcsState, LockedByOther),
	FRT_ENUM_ENTRY(frt::assets::EVcsState, OutOfDate));
