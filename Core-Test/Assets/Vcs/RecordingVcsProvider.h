#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "Assets/Vcs/VcsProvider.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"


namespace frt::test
{
/**
 * The fake every command is tested against (design §15 I26): it records each call as one entry, so a test can say that an
 * asset and its meta went through in the same CheckOut, Add, Move or Delete, and it refuses on demand, so a test can say
 * that nothing was written after a refusal. It spawns nothing and needs no repository. Move and Delete do what they say on
 * the disk, since a writer goes on to rely on it; the others touch nothing. CheckOut refuses a read-only file with ReadOnly
 * naming it, as both real providers do (VcsFileOps.h's CheckOutFiles), so a test sees the refusal a host would; a test of
 * something else can turn that off (SetRefuseReadOnly). A test can make a file land while a CheckOut waits, as a sync
 * does during a p4 edit (SetDuringNextCheckOut), or change one right behind a Move (SetAfterNextMove) or while a Delete runs,
 * a refused one too (SetDuringNextDelete). Delete deletes, or, given a folder (SetTrashFolder), moves the file there
 * as a Recycle Bin would, so that a test can say that nothing was lost and never fills the user's own. A frame's peeks get
 * no answer while a test says so (SetUnknown), as from git on a drive that stands still. Safe from a worker.
 */
class CRecordingVcsProvider final : public assets::IVcsProvider
{
public:
	struct SCall
	{
		FString Name;                 // "CheckOut", "Add", "Move", "Delete", "GetCommittedFacts", "StatusOf"
		std::vector<FString> Files;   // Move: From, To, From, To...
	};


	virtual bool Detect (const FString&) override { return true; }

	virtual bool IsBusy () const override
	{
		const std::lock_guard lock(Mutex);
		++WaitingAsks;
		return bBusy;
	}

	virtual bool IsRewritingTree () const override
	{
		const std::lock_guard lock(Mutex);
		++WaitingAsks;
		return bRewriting;
	}

	[[nodiscard]] virtual std::optional<bool> PeekBusy (assets::VcsMoment_T /*NotBefore*/ = {}) const override
	{
		const std::lock_guard lock(Mutex);
		return bUnknown ? std::nullopt : std::optional(bBusy);
	}

	[[nodiscard]] virtual std::optional<bool> PeekRewritingTree (assets::VcsMoment_T /*NotBefore*/ = {}) const override
	{
		const std::lock_guard lock(Mutex);
		return bUnknown ? std::nullopt : std::optional(bRewriting);
	}

	virtual assets::SVcsResult CheckOut (std::span<const FString> Files) override
	{
		std::function<void()> during;
		{
			const std::lock_guard lock(Mutex);
			during = std::move(DuringNextCheckOut);
			DuringNextCheckOut = nullptr;
		}
		if (during)
		{
			during();
		}
		assets::SVcsResult result = Record("CheckOut", Files);
		if (result.Error != assets::EVcsError::None || !bRefuseReadOnly)
		{
			return result;
		}
		FString readOnly;
		for (const FString& file : Files)
		{
			const std::optional<platform::SFileStat> stat = platform::Stat(file.ToPath());
			if (stat.has_value() && stat->bReadOnly && !stat->bDirectory)
			{
				readOnly.AppendFormat("{}'{}'", readOnly.IsEmpty() ? "" : ", ", file);
			}
		}
		if (!readOnly.IsEmpty())
		{
			return { assets::EVcsError::ReadOnly, FString::Format("read-only: {}", readOnly) };
		}
		return result;
	}

	virtual assets::SVcsResult Add (std::span<const FString> Files) override { return Record("Add", Files); }

	virtual assets::SVcsResult Move (std::span<const assets::SVcsMove> Moves) override
	{
		std::vector<FString> files;
		for (const assets::SVcsMove& move : Moves)
		{
			files.push_back(move.From);
			files.push_back(move.To);
		}
		assets::SVcsResult result = Record("Move", files);
		if (result.Error != assets::EVcsError::None)
		{
			return result;
		}
		for (const assets::SVcsMove& move : Moves)
		{
			std::error_code ec;
			std::filesystem::create_directories(move.To.ToPath().parent_path(), ec);
			FString error;
			if (move.From != move.To && !platform::MoveFileNoReplace(move.From.ToPath(), move.To.ToPath(), &error))
			{
				return { assets::EVcsError::Failed, error };
			}
		}
		std::function<void()> after;
		{
			const std::lock_guard lock(Mutex);
			after = std::move(AfterNextMove);
			AfterNextMove = nullptr;
		}
		if (after)
		{
			after();
		}
		return {};
	}

	// The batch as a whole, unless a test wants to do something between its files (SetBetweenMoves).
	virtual assets::SVcsResult MoveWatched (std::span<const assets::SVcsMove> Moves, assets::VcsWatch_I& Watch) override
	{
		std::function<void(size_t)> between;
		{
			const std::lock_guard lock(Mutex);
			between = BetweenMoves;
		}
		if (!between)
		{
			return IVcsProvider::MoveWatched(Moves, Watch);
		}
		for (size_t file = 0u; file < Moves.size(); ++file)
		{
			between(file);
			if (!Watch.BeforeFile(file))
			{
				return { assets::EVcsError::Busy, FString() };
			}
			if (assets::SVcsResult result = Move(Moves.subspan(file, 1u)); result.Error != assets::EVcsError::None)
			{
				return result;
			}
			Watch.AfterFile(file);
		}
		return {};
	}

	virtual uint32 GetPatienceMs () const override { return PatienceMs; }

	virtual assets::VcsLook_D Look () const override
	{
		std::function<void()> during;
		{
			const std::lock_guard lock(Mutex);
			during = DuringLook;
		}
		if (during)
		{
			during();
		}
		const std::lock_guard lock(Mutex);
		return Looks;
	}

	virtual FString FindLockFile () const override
	{
		const std::lock_guard lock(Mutex);
		return LockFile;
	}

	virtual assets::SVcsResult FindPutAway (
		std::span<const assets::VcsMissing_D> Files,
		std::chrono::system_clock::time_point,
		std::vector<bool>& Out,
		const std::function<bool()>&) override
	{
		const std::lock_guard lock(Mutex);
		Out.clear();
		for (const assets::VcsMissing_D& file : Files)
		{
			Out.push_back(PutAway.contains(file.File));
		}
		return {};
	}

	virtual assets::SVcsResult Delete (std::span<const FString> Files) override
	{
		std::function<void()> during;
		{
			const std::lock_guard lock(Mutex);
			during = std::move(DuringNextDelete);
			DuringNextDelete = nullptr;
		}
		if (during)
		{
			during();
		}
		assets::SVcsResult result = Record("Delete", Files);
		if (result.Error == assets::EVcsError::None)
		{
			const std::lock_guard lock(Mutex);
			for (const FString& file : Files)
			{
				if (!TrashFolder.empty() && platform::Stat(file.ToPath()).has_value())
				{
					const std::filesystem::path trashed = TrashFolder / FString::Format("{}", TrashedCount++).ToPath();
					FString error;
					if (!platform::MoveFileNoReplace(file.ToPath(), trashed, &error))
					{
						return { assets::EVcsError::Failed, error };
					}
					continue;
				}
				std::error_code ec;
				std::filesystem::remove(file.ToPath(), ec);
			}
		}
		return result;
	}

	virtual assets::SVcsResult GetCommittedFacts (
		std::span<const FString> Files,
		std::vector<bool>& OutCommitted) override
	{
		assets::SVcsResult result = Record("GetCommittedFacts", Files);
		const std::lock_guard lock(Mutex);
		OutCommitted.clear();
		for (const FString& file : Files)
		{
			OutCommitted.push_back(Committed.contains(file));
		}
		return result;
	}

	virtual assets::SVcsResult StatusOf (std::span<const FString> Files, std::vector<assets::SVcsStatus>& Out) override
	{
		assets::SVcsResult result = Record("StatusOf", Files);
		const std::lock_guard lock(Mutex);
		Out.clear();
		for (const FString& file : Files)
		{
			const auto found = Statuses.find(file);
			Out.push_back(found != Statuses.end() ? found->second : assets::SVcsStatus {});
		}
		return result;
	}

	virtual assets::SVcsResult GetStaged (std::vector<FString>& OutFiles) override
	{
		const std::lock_guard lock(Mutex);
		OutFiles = Staged;
		return {};
	}

	[[nodiscard]] virtual FStringView GetName () const override { return "Recording"; }

	// The next and every later call named Name fails with Error; EVcsError::None takes the refusal back.
	void Refuse (FStringView Name, assets::EVcsError Error, FStringView Message = "refused by the test")
	{
		const std::lock_guard lock(Mutex);
		Refusals.insert_or_assign(FString(Name), assets::SVcsResult { Error, FString(Message) });
	}

	void SetBusy (bool bInBusy, bool bInRewriting = false)
	{
		const std::lock_guard lock(Mutex);
		bBusy = bInBusy;
		bRewriting = bInRewriting;
	}

	// True: no peek knows what the provider does; IsBusy and IsRewritingTree say it still.
	void SetUnknown (bool bInUnknown)
	{
		const std::lock_guard lock(Mutex);
		bUnknown = bInUnknown;
	}

	// How often IsBusy and IsRewritingTree were asked, which may wait for the drive.
	[[nodiscard]] uint32 CountWaitingAsks () const
	{
		const std::lock_guard lock(Mutex);
		return WaitingAsks;
	}

	// False: CheckOut takes a read-only file as a VCS that opens it for edit would (and leaves its attribute alone).
	void SetRefuseReadOnly (bool bRefuse)
	{
		const std::lock_guard lock(Mutex);
		bRefuseReadOnly = bRefuse;
	}

	// Where Delete moves each file from now on, by the count of those before it: a folder that is there, on the same volume.
	void SetTrashFolder (std::filesystem::path Folder)
	{
		const std::lock_guard lock(Mutex);
		TrashFolder = std::move(Folder);
	}

	// Runs once, inside the next CheckOut, outside the provider's lock.
	void SetDuringNextCheckOut (std::function<void()> During)
	{
		const std::lock_guard lock(Mutex);
		DuringNextCheckOut = std::move(During);
	}

	// Runs once, when the next Move has done its work, outside the provider's lock.
	void SetAfterNextMove (std::function<void()> After)
	{
		const std::lock_guard lock(Mutex);
		AfterNextMove = std::move(After);
	}

	// Runs in every Look, on whichever thread that is, outside the provider's lock. The asset writer looks before each step.
	void SetDuringLook (std::function<void()> During)
	{
		const std::lock_guard lock(Mutex);
		DuringLook = std::move(During);
	}

	// Runs before each file of every Move that is watched, with the file's place in its batch, outside the provider's lock.
	void SetBetweenMoves (std::function<void(size_t)> Between)
	{
		const std::lock_guard lock(Mutex);
		BetweenMoves = std::move(Between);
	}

	// How long an operation waits for a command that does not end. Before the provider is used.
	void SetPatienceMs (uint32 Ms) { PatienceMs = Ms; }

	// What Look says from now on.
	void SetLook (assets::VcsLook_D Look)
	{
		const std::lock_guard lock(Mutex);
		Looks = Look;
	}

	// The file whose name a person is told while Look says Locked.
	void SetLockFile (const FString& File)
	{
		const std::lock_guard lock(Mutex);
		LockFile = File;
	}

	// The files that its stash holds from now on.
	void SetPutAway (std::span<const FString> Files)
	{
		const std::lock_guard lock(Mutex);
		PutAway.clear();
		PutAway.insert(Files.begin(), Files.end());
	}

	// Runs once, inside the next Delete, before it does or refuses anything, outside the provider's lock.
	void SetDuringNextDelete (std::function<void()> During)
	{
		const std::lock_guard lock(Mutex);
		DuringNextDelete = std::move(During);
	}

	void SetCommitted (std::span<const FString> Files)
	{
		const std::lock_guard lock(Mutex);
		Committed.clear();
		Committed.insert(Files.begin(), Files.end());
	}

	void SetStatus (const FString& File, assets::SVcsStatus Status)
	{
		const std::lock_guard lock(Mutex);
		Statuses.insert_or_assign(File, std::move(Status));
	}

	void SetStaged (std::vector<FString> Files)
	{
		const std::lock_guard lock(Mutex);
		Staged = std::move(Files);
	}

	[[nodiscard]] std::vector<SCall> GetCalls () const
	{
		const std::lock_guard lock(Mutex);
		return Calls;
	}

	// The calls that write: what "asset and meta in one call" and "nothing after a refusal" are about.
	[[nodiscard]] std::vector<SCall> GetWriteCalls () const
	{
		std::vector<SCall> writes;
		for (SCall& call : GetCalls())
		{
			if (call.Name == "CheckOut" || call.Name == "Add" || call.Name == "Move" || call.Name == "Delete")
			{
				writes.push_back(std::move(call));
			}
		}
		return writes;
	}

	void ClearCalls ()
	{
		const std::lock_guard lock(Mutex);
		Calls.clear();
	}

private:
	assets::SVcsResult Record (FStringView Name, std::span<const FString> Files)
	{
		const std::lock_guard lock(Mutex);
		Calls.push_back(SCall { FString(Name), std::vector<FString>(Files.begin(), Files.end()) });
		const auto refusal = Refusals.find(Name);
		return refusal != Refusals.end() ? refusal->second : assets::SVcsResult {};
	}

	mutable std::mutex Mutex;
	std::vector<SCall> Calls;
	TStringMap<assets::SVcsResult> Refusals;
	FStringSet Committed;
	FStringSet PutAway;
	TStringMap<assets::SVcsStatus> Statuses;
	std::vector<FString> Staged;
	std::function<void()> DuringNextCheckOut;
	std::function<void()> AfterNextMove;
	std::function<void(size_t)> BetweenMoves;
	std::function<void()> DuringLook;
	assets::VcsLook_D Looks;
	FString LockFile;
	uint32 PatienceMs = 30000u;
	std::function<void()> DuringNextDelete;
	std::filesystem::path TrashFolder;
	uint32 TrashedCount = 0u;
	mutable uint32 WaitingAsks = 0u;
	bool bBusy = false;
	bool bRewriting = false;
	bool bUnknown = false;
	bool bRefuseReadOnly = true;
};
}
