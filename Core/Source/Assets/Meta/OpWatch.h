#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "CoreTypes.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Meta/OpUndo.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Containers/StringMap.h"
#include "Platform/FileSystem.h"


/**
 * An operation of the asset writer beside a command of the version control system in the same tree. Internal to
 * AssetWriter.cpp, which says there what the operation does with it.
 *
 * `git stash -u` lists the files that git does not know, stores them, and then takes away every such file that is in the tree
 * by then. One that the operation has moved in the meantime is not stored under its old name, was not listed under its new
 * one, and is taken away all the same. A `git reset --hard` or a switch of branches puts files back at the places that they
 * were moved from. So the watch knows how the operation left each of its files, and looks at them again whenever the provider
 * says that something was written: before each file, and once more behind the last one.
 *
 * Every file that moves has a second name in the operation's undo folder before it does, where the file system has second
 * names (OpUndo.h). One that is gone, is not back at its old place and is not put away by the VCS either gets its
 * place back from there. It is back when its last bytes are: a VCS that knows the file puts an older state of it at the old
 * place. That one stays, and the file comes to its new place. An asset and its meta have their second names together, before
 * the first of the two moves: an asset that comes back without its meta is another one to all that refer to it.
 *
 * A file that the operation was to trash and had not come to is in the undo folder from the beginning (KeepForUndo). Where a
 * command has taken it, or has put another state of it at its place, it is Untrashed_D: it goes to the Recycle Bin like the
 * others when the operation goes on, and gets its place back when it ends.
 */
namespace frt::assets
{
// A step of the operation, with its files resolved.
struct WatchedStep_D
{
	const SAssetOpStep* Step = nullptr;
	std::filesystem::path From;   // Path, absolute
	std::filesystem::path To;     // ToPath, absolute; empty: the step has none
	IVcsProvider* Provider = nullptr;
	bool bCaseOnly = false;   // of a Move: its two names are one file on a disk that takes them for one
};


enum class WatchStop_E : uint8
{
	No,
	Changed,    // the VCS has put files away, or others in the place of the operation's
	Waited,     // it was at work for longer than anybody waits
	Cancelled   // this process ends
};


/**
 * For how long a VCS that is asked again and again has been at rest. After a second no command that was there before can still
 * take away files that it has not listed: such a one shows by then that it puts files away, and that begins the time anew. A
 * lock that comes and goes meanwhile is no reason to wait longer, or a `git status` every second would keep everybody waiting
 * for good: its command has begun later, and if it is one that takes files away it finds each of them where it stays.
 * A drive that answers nobody for a while holds up the command as well. So the time from one question to the next counts for
 * 50 ms at most, and what the VCS itself says of the time before only where it said so at once, less all that the drive stood.
 */
class Rest_T
{
public:
	explicit Rest_T (const IVcsProvider& InProvider);

	[[nodiscard]] VcsLook_D Look ();
	// The time before counts no more, but for what the VCS says of it.
	void Restart ();

	// By the last look.
	[[nodiscard]] bool IsEnough () const noexcept { return bEnough; }
	[[nodiscard]] bool WasAtOnce () const noexcept { return bAtOnce; }
	// For a second no command was seen to put files away, though a lock may be there all the time.
	[[nodiscard]] bool HasRested () const noexcept;

private:
	const IVcsProvider* Provider;
	uint64 AskedAtMs;
	uint64 RestMs = 0u;
	uint64 StoodMs = 0u;
	bool bAtOnce = false;
	bool bEnough = false;
};


// A file that a Trash step has not deleted, by the notes of the journal, and that is nowhere but in the undo folder.
struct Untrashed_D
{
	size_t Step = 0u;
	std::filesystem::path Name;   // of the kept file
	bool bTaken = false;          // its place is not free
};


// A meta that was apart from its asset when the operation came to its end (OpWatch_T::MatchMetas).
struct MatchedMeta_D
{
	size_t Step = 0u;       // that was about it
	FString Path;           // its mount path
	bool bBinned = false;   // else it was gone, and is beside its asset again
};


// What the second names of files begin with in an undo folder: the number of the step follows.
inline constexpr FStringLiteral kSecondPrefix = "second-";

// False as well when one of them cannot be read.
[[nodiscard]] bool HaveSameBytes (const std::filesystem::path& One, const std::filesystem::path& Other);

// Whether the meta Other says all that Kept, a meta that an undo folder has, says of the same asset. Other may well know of more
// places where the asset has been, and that it was where it is, or was called what it is called, says nothing. A comment in Kept is
// one that Other lacks.
[[nodiscard]] bool SaysNoMoreThan (const std::filesystem::path& Kept, const std::filesystem::path& Other);

// Whether the step only writes a new meta: the lifecycle makes one that gets lost again, or its source went with it.
[[nodiscard]] bool MakesNewMeta (const SAssetOpStep& Step);

// The second name of the file of the operation's step Step.
[[nodiscard]] std::filesystem::path GetSecondNamePath (const std::filesystem::path& UndoFolder, size_t Step);


class OpWatch_T
{
public:
	// Set: called of a step that is done, and of a Move that is undone again.
	std::function<void(size_t Step, bool bDone)> OnStep;

	// Journal: the log that has the operation; empty for one that only begins now.
	// LongestWaitMs: where nobody may wait for as long as a provider would (IVcsProvider::GetPatienceMs), for all waits together.
	// bEndsWaits, set: from any thread, no wait goes on once it is true.
	OpWatch_T (
		std::vector<WatchedStep_D> InSteps,
		std::filesystem::path InUndoFolder,
		const std::filesystem::path& Journal,
		const std::atomic<bool>* bInEndsWaits = nullptr,
		uint32 InLongestWaitMs = ~0u);

	OpWatch_T (const OpWatch_T&) = delete;
	OpWatch_T& operator= (const OpWatch_T&) = delete;

	// What an earlier run of the operation had moved, copied or written, and is nowhere any more: puts it back where it was, if
	// the VCS does not have it and there is something to make it from. Done, by step, is what the journal has. Waits until the
	// VCS is at rest. Not empty: why one of them is still gone.
	[[nodiscard]] FString PutBackOfEarlierRun (const std::vector<bool>& Done);
	// The same for an operation that ends where it stands: afterwards its undo folder may go. Done, by step, is what the journal
	// has: a Move that is not done gets its old place, and what the operation has copied and written comes back too. bLooked:
	// nothing was missing when it stopped, so what is by now stays so, unless a command is putting files away at this moment.
	// The lists of steps name what came back and what stays missing.
	// Not empty as well when such a command does not come to an end. A lock that stays is none: a git that crashed leaves one.
	[[nodiscard]] FString PutBackAtEnd (const std::vector<bool>& Done, bool bLooked);
	// Of an operation that stands still, by what the journal has of it (Done): fills the lists of the steps whose file is at none
	// of its places, GetPutAway() where the VCS has it, and GetGone(). LongestMs: how long the VCS has for its answer. AddTakenBack
	// is in it, and what a deletion has not come to is in GetPutAway() too where the VCS has it.
	void FindLost (const std::vector<bool>& Done, uint32 LongestMs = ~0u);
	// Before the steps of an operation that goes on, and at the end of one that does not (bEnds): each file that it was to trash
	// and that is nowhere but in the undo folder gets its place back, so that its step can delete it like the others. One whose
	// place is taken goes to the Recycle Bin from here (GetBinned). One that the VCS has is left alone (GetPutAway), and an
	// operation that goes on leaves them all alone then; it is asked about the files that such an operation was to move as well.
	// What cannot be done with a file is said in the log, and the file stays where it is. Not empty: nothing was done, and why.
	[[nodiscard]] FString PutBackUntrashed (const std::vector<bool>& Done, bool bEnds);
	// Behind the last step: the same for each file that was gone or was another one when its step wanted to delete it. All of
	// them go to the Recycle Bin. Left, by step: true for one that is not asked for.
	void TrashUntaken (std::vector<bool> Left);
	// Behind all else that brings files back or deletes them. A meta that is at the one place of a Move while its asset is at the
	// other one goes to it (GetJoined). Where the asset of a meta that the operation is about is there and
	// the meta is nowhere, the meta comes back; where the asset is nowhere, or whole at its other place, a meta that the operation
	// had put there, or whose asset it has taken away, goes to the Recycle Bin. Neither where the VCS has the other half put away.
	// bEnds: of an operation that is abandoned, or that gives up with nothing done. Done: as the journal has it.
	void MatchMetas (const std::vector<bool>& Done, bool bEnds);
	// Of an operation that is over: counts GetApart().
	void CountApart ();
	// What MatchMetas has done.
	[[nodiscard]] const std::vector<MatchedMeta_D>& GetMatched () const noexcept { return Matched; }
	// Removes the folders that PutBackUntrashed has made, where nothing is in them.
	void RemoveMadeFolders ();
	// The files of the undo folder that are nowhere else, now that the operation is over: neither at a place that a step gives or
	// has given them, nor with the VCS, and no step has replaced or deleted them. The same of those files in the folders that the
	// operation copies from which its steps are about. By folder, each of which has an entry. bMayGo: also those that are at
	// such a place (OnlyCopy_D::bThere), since a command is at work.
	[[nodiscard]] std::vector<std::pair<std::filesystem::path, std::vector<OnlyCopy_D>>> FindOnlyCopies (
		const std::vector<bool>& Done,
		bool bMayGo);
	// Whether a VCS of the operation's files is at work at this moment, or has a lock.
	[[nodiscard]] bool IsVcsAtWork () const;
	// Looks at the files as they are, and gives a second name to those that an earlier run has moved or, by Done, has copied.
	// Before the first step. Done: of a replay, by step, what the journal has.
	void Begin (bool bReplay, const std::vector<bool>& Done);
	// Whether the operation may go on with Step, a Move with its second name. Waits while the VCS is at work; false once the
	// operation has to stop.
	[[nodiscard]] bool Before (size_t Step);
	// File has all that the copy Step is to make, nobody else has it, and it is about to get its place: its second name comes
	// first, so that it is brought back like every other copy when a command takes it from there.
	void NameBeforeItsPlace (size_t Step, const std::filesystem::path& File);
	// Step was done: its files are as it leaves them.
	void After (size_t Step);
	// The file of the Move Step is at its old place again.
	void AfterBack (size_t Step);
	[[nodiscard]] const std::filesystem::path& GetUndoFolder () const noexcept { return UndoFolder; }
	// Whether anything was another way than the operation had left it, or the VCS has written something, at any look. If not, no
	// file of the operation's is anywhere but where its steps have brought it.
	[[nodiscard]] bool WasDisturbed () const noexcept { return bDisturbed; }
	// Whether a Move is at its old place again: then Finish() is asked behind the last one that went back, too.
	[[nodiscard]] bool HasGoneBack () const { return std::ranges::any_of(States, &State_D::bBack); }
	// Step's file could not be moved or deleted.
	[[nodiscard]] VcsFailure_E OnFailure (size_t Step);
	// What Step has made is taken away again by the operation itself.
	void Forget (size_t Step) { States[Step] = State_D(); }
	// Behind the last step: when the VCS has written anything since shortly before the first one, waits until no command that
	// began before that step can take files away any more, a second or so, and puts back what is gone. False when files are not
	// as the operation left them all the same.
	[[nodiscard]] bool Finish ();


	[[nodiscard]] WatchStop_E GetStop () const noexcept { return Stopped; }
	// This process ends or the time was up, before all files were looked at or before the VCS has said which of the missing ones
	// it has: nothing was put back, and the lists of steps say nothing.
	[[nodiscard]] bool WasCutShort () const noexcept { return bCutShort; }
	// Nobody waits for anything any more.
	[[nodiscard]] bool IsEnding () const;
	// Files were compared by their bytes, which may take long.
	[[nodiscard]] bool HasCompared () const noexcept { return bCompared; }
	// The lifecycle makes what gets lost again.
	[[nodiscard]] bool IsOfNewMetasOnly () const noexcept { return bMetasOnly; }
	[[nodiscard]] uint32 GetWaitedMs () const noexcept { return static_cast<uint32>(WaitedMs); }
	[[nodiscard]] bool IsDone (size_t Step) const { return States[Step].bDone; }
	// Whether the VCS of Step's file tells of its commands. Where it does not, nobody but a person takes files away.
	[[nodiscard]] bool IsWatched (size_t Step) const;
	// The provider that has the files of Step.
	[[nodiscard]] const IVcsProvider* GetProvider (size_t Step) const { return Steps[Step].Provider; }
	// The provider whose tree it is about, once stopped.
	[[nodiscard]] const IVcsProvider* GetStoppedBy () const noexcept { return StoppedBy; }
	// Its lock file, when that stayed for longer than anybody waits: one that a command which crashed may have left.
	[[nodiscard]] const FString& GetLockFile () const noexcept { return LockFile; }
	// Once stopped: every file that the operation has done was looked for behind the last write of the only VCS that it is
	// about, and is there or with the VCS. What goes later goes because somebody wants it.
	[[nodiscard]] bool HasLooked () const noexcept { return bLooked; }
	// Once stopped: a file that the operation had moved or made may be nowhere but in the undo folder.
	[[nodiscard]] bool MayMissFiles () const;

	// Steps by what became of their files, as the last look found them.
	[[nodiscard]] const std::vector<size_t>& GetPutBack () const noexcept { return PutBack; }
	// Behind PutBackAtEnd, of those: the metas that were not gone, but apart from their asset.
	[[nodiscard]] const std::vector<size_t>& GetJoined () const noexcept { return Joined; }
	[[nodiscard]] const std::vector<size_t>& GetPutAway () const noexcept { return PutAway; }
	[[nodiscard]] const std::vector<size_t>& GetGone () const noexcept { return Gone; }
	// Behind PutBackAtEnd: how many assets will stand apart from their meta once the VCS gives back what it has put away.
	[[nodiscard]] size_t GetApart () const noexcept { return Apart; }
	// Trash steps whose file went to the Recycle Bin out of the undo folder, since its place was not free.
	[[nodiscard]] const std::vector<size_t>& GetBinned () const noexcept { return Binned; }
	// Whether the VCS has put away File, which had the bytes of the file LastName. WasCutShort(): it had no time to say.
	[[nodiscard]] bool IsPutAway (
		IVcsProvider& Provider,
		const std::filesystem::path& File,
		const std::filesystem::path& LastName);
	// Adds to GetPutAway() the steps that were done and whose file is as it was before them, or at its old place again, because
	// the VCS has put away what they had made.
	void AddTakenBack ();
	// The steps whose work is there now.
	[[nodiscard]] std::vector<bool> FindDone () const;
	// Adds to the two the steps that were not done yet and whose file is not there any more.
	void AddTakenSources (std::vector<size_t>& InOutPutAway, std::vector<size_t>& InOutGone);

private:
	// Of the file at the old place of a Move, whether it has the last bytes of the one that went: asked again and again.
	struct Compared_D
	{
		platform::SFileStat From;
		std::optional<platform::SFileStat> Name;
		bool bSame = false;
	};


	struct State_D
	{
		std::optional<platform::SFileStat> Source;   // of a file that is still to go
		std::optional<platform::SFileStat> Target;   // of one that the step has made or moved
		bool bDone = false;
		bool bBack = false;          // of a Move: it was done, and the file is at its old place again
		bool bNoted = false;         // an earlier run had done it
		bool bReplaced = false;      // of a Move: MarkReplaced
		bool bWrittenOver = false;   // the file that a Move brought is by now what a later step made of it
		bool bStays = false;         // a missing file that nobody puts back
		bool bOther = false;         // of a Trash: when its turn came the file was gone, or was not the one of the beginning
		uint32 Retries = 0u;         // after a failure beside a command
		std::optional<Compared_D> Compared;
	};


	// Where the file belongs that a step had written and that is gone.
	enum class Place_E : uint8
	{
		New,      // where the step had made it
		Old,      // where the file was before it moved, and as it was then
		Nowhere   // it is there already, or would be a meta without its asset
	};


	struct Seen_D
	{
		explicit Seen_D (IVcsProvider* InProvider)
			: Provider(InProvider)
			, Rest(*InProvider)
		{}

		IVcsProvider* Provider;
		Rest_T Rest;
		uint64 Stamp = 0u;
		bool bAtRest = false;     // nothing was written for a second before the operation, nor since
		uint64 NextLookMs = 0u;   // a look at all the files that took long is not made again at once
	};


	[[nodiscard]] std::vector<FString> ListPlaces (const IVcsProvider& Provider) const;
	[[nodiscard]] Seen_D* FindSeen (size_t Step);
	[[nodiscard]] bool Settle (Seen_D& Seen, bool bAtEnd);
	// A moment, unless this process ends or it has been too long since BeganMs.
	[[nodiscard]] WatchStop_E WaitABit (const Seen_D& Seen, uint64 BeganMs);
	[[nodiscard]] WatchStop_E WaitForRest (Seen_D& Seen, uint64 BeganMs);
	// Behind a wait that came to no end: the lock file of Seen's VCS. Empty while anything but a lock was in the way.
	// A start has no time to see whether a lock stays, and goes by how long it has been there.
	[[nodiscard]] FString FindLeftLock (const Seen_D& Seen) const;
	// bPutsAway: a command was seen that puts files away. Without, another file in the place of the op's is somebody's save.
	[[nodiscard]] bool HasChanged (const Seen_D& Seen, bool bPutsAway);
	[[nodiscard]] bool TakeAsSaved (size_t Step);
	void PutBackLost (Seen_D& Seen, uint64 BeganMs, bool bAtRest);
	// Whether Step moves the other one of an asset and its meta, which has moved already, and has not moved yet.
	[[nodiscard]] bool WaitsBesideMoved (size_t Step) const;
	// The file of the Move Step, which is gone, is to come back to where the other one of its asset is, or comes back to.
	void JoinPair (size_t Step);
	void JoinHalves ();
	void MarkWrittenOver (size_t Step);
	void TakeNotes (const std::vector<bool>& Done);
	[[nodiscard]] FString BringBackAtRest (bool bEnds);
	// Sets bReplaced of the Moves that have no file at the new place, and another state of it than the one that moved at the old
	// one: a VCS that knows the file has put its own there, and the last bytes may be nowhere else.
	void MarkReplaced (IVcsProvider& Provider);
	[[nodiscard]] bool HasLastBytesAtOldPlace (size_t Step, const platform::SFileStat& From);
	// The steps whose file is not where the operation, or an earlier run of it, may have left it.
	[[nodiscard]] std::vector<size_t> FindMissing ();
	[[nodiscard]] bool HasLastBytes (size_t Step) const;
	[[nodiscard]] Place_E FindPlace (size_t Step);
	// Whether the asset of the meta that Step has made, where none was before, is there, comes back, or is with the VCS.
	[[nodiscard]] bool HasItsAsset (size_t Step) const;
	[[nodiscard]] bool IsLeftToItsSteps (size_t Step);
	// The Move that brought the file which the WriteFile or the CopyFile Step has written over; kNoStep: none.
	[[nodiscard]] size_t FindMoveUnder (size_t Step) const;
	// Where the file of the Move or the CopyFile Step is yet: its second name, in this operation's folder or in one that it
	// copies from; else what the undo keeps of a file that is written after it has moved, unless its asset would have the one of
	// its two files without the other. Empty: nowhere.
	[[nodiscard]] std::filesystem::path FindLastName (size_t Step) const;
	// Of the Move Step, whose file is at neither place: the name that it has in the folder of an operation that this one undoes.
	[[nodiscard]] std::filesystem::path FindLentName (size_t Step) const;
	[[nodiscard]] std::filesystem::path FindKeptFile (const hash::SContentHash& Hash) const;
	// The files that the undo keeps, by their bytes.
	[[nodiscard]] const std::vector<std::pair<hash::SContentHash, std::filesystem::path>>& GetKept () const;
	// Of a kept file whose bytes no step knows: the step that it was kept for; kNoStep: nobody can tell.
	[[nodiscard]] size_t FindStepOfSaved (const std::filesystem::path& File) const;
	[[nodiscard]] std::filesystem::path WriteForQuestion (size_t Step) const;
	[[nodiscard]] std::vector<Untrashed_D> FindUntrashed (const std::vector<bool>& Done) const;
	// Takes those out of InOutFiles that the VCS has put away, into PutAway.
	void AskForUntrashed (std::vector<Untrashed_D>& InOutFiles);
	// The same of the Moves that nobody has noted and whose file is not at its old place.
	void AskForSources (const std::vector<bool>& Done);
	// To the Recycle Bin, each under its own name.
	void TrashKept (std::span<const Untrashed_D> Files);
	// Makes the file Place, the meta that the step Step is about, from what the operation has of it. False: it has nothing.
	// bEnds: as it was before a step that has not run.
	[[nodiscard]] bool MakeMeta (
		size_t Step,
		const std::filesystem::path& Place,
		const std::vector<bool>& Done,
		bool bEnds);
	[[nodiscard]] bool MakeFolderFor (const std::filesystem::path& File, FString* OutError);
	// The folders of other operations that this one copies from.
	[[nodiscard]] std::vector<std::filesystem::path> FindKeepers () const;
	// Whether what File, a kept file with the bytes Hash, holds is where the step Step has it, or was replaced or deleted by it.
	// OutPlace: where it is then, if it is in the tree.
	[[nodiscard]] bool IsHandedOn (
		size_t Step,
		const std::filesystem::path& File,
		const hash::SContentHash& Hash,
		const std::vector<bool>& Done,
		std::filesystem::path& OutPlace) const;
	// Behind the Trash Step: whether a command has taken the file away after the last look, so that it never came to the Bin.
	[[nodiscard]] bool WasTakenFirst (size_t Step);
	// Those of Lost, which are in order, whose file the VCS has put away.
	[[nodiscard]] std::vector<size_t> FindPutAway (const std::vector<size_t>& Lost);
	// Sets bCutShort when this process ends meanwhile, or the time is up.
	[[nodiscard]] SVcsResult AskPutAway (
		IVcsProvider& Provider,
		const std::vector<VcsMissing_D>& Files,
		std::vector<bool>& Out);
	// How many of them have their place again.
	[[nodiscard]] size_t BringBack (const std::vector<size_t>& Lost);
	// Place: where to, when it is neither of its own places.
	[[nodiscard]] bool GiveBack (size_t Step, const std::filesystem::path* Place = nullptr);
	void GiveSecondName (size_t Step);
	// False: it stays, and the file of now gets no second name.
	[[nodiscard]] bool PutSecondNameAside (size_t Step) const;
	[[nodiscard]] bool CanGiveSecondNames ();
	[[nodiscard]] const std::filesystem::path& GetTarget (size_t Step) const;

	[[nodiscard]] std::filesystem::path GetSecondName (size_t Step) const
	{
		return GetSecondNamePath(UndoFolder, Step);
	}

	static constexpr size_t kNoStep = ~size_t(0u);

	std::vector<WatchedStep_D> Steps;
	std::vector<State_D> States;       // beside Steps
	std::vector<size_t> Pairs;         // beside Steps: of the Move of an asset or its meta, the Move of the other one
	std::vector<size_t> Overwriters;   // beside Steps: of a Move, the first step that writes over what it has brought
	// What the undo keeps, by its bytes: it is numbered as the steps were given, and the writer may have put them in another
	// order. Not read yet: none.
	mutable std::optional<std::vector<std::pair<hash::SContentHash, std::filesystem::path>>> Kept;
	mutable std::optional<std::map<size_t, std::filesystem::path>> Lent;   // FindLentName's, by step. Not looked for yet: none
	// The kept files by the files that they are other names of, and all names. Not asked for yet: none.
	std::optional<std::unordered_map<platform::SFileIdentity, std::filesystem::path, KeptNames_T::IdentityHash_T>>
		KeptLinks;
	std::optional<KeptNames_T> KeptNames;
	std::vector<Seen_D> Providers;
	TStringMapIgnoreCase<size_t> MovedBy;   // by a Move's ToPath: its step
	std::filesystem::path UndoFolder;
	std::chrono::system_clock::time_point Since;   // the operation's beginning: an older stash has nothing of it
	bool bMetasOnly = false;                       // nothing is lost with what it writes
	const std::atomic<bool>* bEndsWaits = nullptr;
	uint32 LongestWaitMs = ~0u;
	uint64 WaitedMs = 0u;
	uint64 AnswerUntilMs = ~uint64(0u);     // by the clock: to compare the files, and for the VCS to say what it has put away
	std::optional<bool> bCanLink;           // not asked yet: none
	platform::SFileIdentity UndoIdentity;   // of a file in UndoFolder: only its volume has a second name there
	WatchStop_E Stopped = WatchStop_E::No;
	const IVcsProvider* StoppedBy = nullptr;
	FString LockFile;
	FString WhyNotBack;         // of the first file that BringBack could not give its place
	bool bCameToRest = false;   // when what was lost was put back: nothing takes it again
	bool bLooked = false;
	bool bDisturbed = false;
	mutable bool bCompared = false;   // the search for a last name compares files as well
	mutable bool bCutShort = false;
	// The operation is abandoned, and whatever it was to trash and had not is at its place again, or the VCS has it.
	bool bUntrashedBack = false;
	std::vector<size_t> PutBack;
	std::vector<size_t> PutAway;
	std::vector<size_t> Gone;
	std::vector<size_t> Binned;
	std::vector<size_t> Joined;
	std::vector<MatchedMeta_D> Matched;
	size_t Apart = 0u;
	std::vector<std::filesystem::path> MadeFolders;   // each after those above it
};
}
