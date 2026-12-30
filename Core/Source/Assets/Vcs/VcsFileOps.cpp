#include "Assets/Vcs/VcsFileOps.h"

#include <filesystem>
#include <optional>
#include <system_error>

#include "Log/Log.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
SVcsResult CheckOutFiles (std::span<const FString> Files)
{
	FString readOnly;
	size_t count = 0u;
	for (const FString& file : Files)
	{
		const std::optional<platform::SFileStat> stat = platform::Stat(file.ToPath());
		if (stat.has_value() && stat->bReadOnly && !stat->bDirectory)
		{
			readOnly.AppendFormat("{}'{}'", count++ == 0u ? "" : ", ", unicode::ToDisplayText(file));
		}
	}
	if (count == 0u)
	{
		return {};
	}
	return { EVcsError::ReadOnly, FString::Format("{} {} read-only", readOnly, count == 1u ? "is" : "are") };
}

FString GetTrashProblem (const std::filesystem::path& File)
{
	const size_t pathLimit = platform::GetTrashPathLimit();
	if (File.native().size() > pathLimit)
	{
		return FString::Format(
			"its full path has {} characters, and the Recycle Bin takes {} at most", File.native().size(), pathLimit);
	}
	const std::optional<uint64> capacity = platform::GetTrashCapacity(File);
	if (!capacity.has_value())
	{
		return "its drive has no Recycle Bin, or it is switched off there";
	}
	const std::optional<platform::SFileStat> stat = platform::Stat(File);
	if (stat.has_value() && stat->Size > *capacity)
	{
		return FString::Format(
			"it has {} MB, and the Recycle Bin of its drive takes {} MB at most", stat->Size >> 20u, *capacity >> 20u);
	}
	return {};
}


namespace
{
// What a batch ends with where its watch says stop: the watch knows why.
[[nodiscard]] SVcsResult MakeStopped ()
{
	return { EVcsError::Busy, FString() };
}
}


SVcsResult TrashFiles (std::span<const FString> Files, VcsWatch_I* Watch)
{
	for (const FString& file : Files)
	{
		const std::filesystem::path path = file.ToPath();
		if (!platform::Stat(path).has_value())
		{
			continue;
		}
		FString problem = GetTrashProblem(path);
		platform::EFileFailure failure = platform::EFileFailure::None;
		if (FString error; problem.IsEmpty() && !platform::CanOpenForDelete(path, &error, &failure))
		{
			problem = failure == platform::EFileFailure::InUse
				? FString("another program has it open")
				: FString::Format("it may not be deleted ({})", unicode::ToDisplayText(error));
		}
		if (!problem.IsEmpty())
		{
			return {
				EVcsError::Failed,
				FString::Format("cannot move '{}' to the Recycle Bin: {}", unicode::ToDisplayText(file), problem)
			};
		}
	}
	for (size_t index = 0u; index < Files.size();)
	{
		if (Watch != nullptr && !Watch->BeforeFile(index))
		{
			return MakeStopped();
		}
		const std::filesystem::path path = Files[index].ToPath();
		FString error;
		if (!platform::Stat(path).has_value() || platform::MoveToTrash(path, &error))
		{
			if (Watch != nullptr)
			{
				Watch->AfterFile(index);
			}
			++index;
			continue;
		}
		const VcsFailure_E next = Watch != nullptr ? Watch->OnFailure(index) : VcsFailure_E::GoBack;
		if (next == VcsFailure_E::Stop)
		{
			return MakeStopped();
		}
		if (next != VcsFailure_E::TryAgain)
		{
			return {
				EVcsError::Failed,
				FString::Format("cannot move '{}' to the Recycle Bin: {}", unicode::ToDisplayText(Files[index]), error)
			};
		}
	}
	return {};
}

bool IsCaseOnlyRename (const SVcsMove& Move)
{
	const FString from = FString::FromPath(platform::NormalizePath(Move.From.ToPath()), EPathStyle::Generic);
	const FString to = FString::FromPath(platform::NormalizePath(Move.To.ToPath()), EPathStyle::Generic);
	return from != to && from.FoldCase() == to.FoldCase();
}

SVcsResult MoveFilePlain (const SVcsMove& Move)
{
	const std::filesystem::path to = Move.To.ToPath();
	std::error_code ec;
	std::filesystem::create_directories(to.parent_path(), ec);   // a failure here is the move's failure below, with its reason
	FString error;
	if (!platform::MoveFileNoReplace(Move.From.ToPath(), to, &error))
	{
		return { EVcsError::Failed, unicode::ToDisplayText(error) };
	}
	return {};
}

SVcsResult RunMoves (
	std::span<const SVcsMove> Moves,
	TFunctionRef<SVcsResult(const SVcsMove&)> MoveOne,
	VcsWatch_I* Watch)
{
	for (const SVcsMove& move : Moves)
	{
		if (move.From == move.To)
		{
			continue;
		}
		const std::optional<platform::SFileStat> from = platform::Stat(move.From.ToPath());
		if (!from.has_value())
		{
			return {
				EVcsError::Failed,
				FString::Format("cannot move '{}': it does not exist", unicode::ToDisplayText(move.From))
			};
		}
		// The same file in another spelling is a case-only rename, not an occupied target.
		const std::optional<platform::SFileStat> to = platform::Stat(move.To.ToPath());
		if (to.has_value() && !(to->Identity == from->Identity))
		{
			return {
				EVcsError::Failed,
				FString::Format(
					"cannot move '{}': '{}' exists", unicode::ToDisplayText(move.From), unicode::ToDisplayText(move.To))
			};
		}
	}

	for (size_t moved = 0u; moved < Moves.size();)
	{
		if (Watch != nullptr && !Watch->BeforeFile(moved))
		{
			return MakeStopped();
		}
		SVcsResult result;
		if (Moves[moved].From != Moves[moved].To)
		{
			result = MoveOne(Moves[moved]);
		}
		if (result.Error == EVcsError::None)
		{
			if (Watch != nullptr)
			{
				Watch->AfterFile(moved);
			}
			++moved;
			continue;
		}
		const VcsFailure_E next = Watch != nullptr ? Watch->OnFailure(moved) : VcsFailure_E::GoBack;
		if (next == VcsFailure_E::TryAgain)
		{
			continue;
		}
		if (next == VcsFailure_E::Stop)
		{
			return MakeStopped();
		}
		for (size_t undo = moved; undo-- > 0u;)
		{
			if (Moves[undo].From == Moves[undo].To)
			{
				continue;
			}
			if (Watch != nullptr && !Watch->BeforeFile(undo))
			{
				return MakeStopped();
			}
			const SVcsResult back = MoveOne(SVcsMove { Moves[undo].To, Moves[undo].From });
			if (back.Error == EVcsError::None)
			{
				if (Watch != nullptr)
				{
					Watch->AfterBack(undo);
				}
			}
			else
			{
				log::Error(
					log::Assets, "A move failed, and '{}' could not go back to '{}': {}",
					unicode::ToDisplayText(Moves[undo].To), unicode::ToDisplayText(Moves[undo].From), back.Message);
				result.Message.AppendFormat(
					"; '{}' stays at '{}'", unicode::ToDisplayText(Moves[undo].From),
					unicode::ToDisplayText(Moves[undo].To));
			}
		}
		return result;
	}
	return {};
}

bool AddToSharedFile (
	const std::filesystem::path& File,
	IVcsProvider* Provider,
	TFunctionRef<std::optional<FString>(FString& OutError)> Make,
	FString& OutError)
{
	constexpr uint32 kMaxTries = 8u;   // a program that writes the file all the while ends it
	bool bCheckedOut = Provider == nullptr;
	for (uint32 tries = 1u;; ++tries)
	{
		std::optional<platform::SFileStat> seen = platform::Stat(File);
		if (seen.has_value() && !bCheckedOut)
		{
			const FString files[] = { FString::FromPath(File) };
			SVcsResult checkedOut = Provider->CheckOut(files);
			if (checkedOut.Error != EVcsError::None)
			{
				OutError = std::move(checkedOut.Message);
				return false;
			}
			bCheckedOut = true;
			seen = platform::Stat(File);
		}
		const std::optional<FString> text = Make(OutError);
		if (!text.has_value())
		{
			return OutError.IsEmpty();
		}
		bool bChanged = false;
		bool bWritten = false;
		FString why;
		if (seen.has_value())
		{
			bWritten = platform::WriteFileIfUnchanged(File, text->View().AsBytes(), *seen, &why, &bChanged);
		}
		else
		{
			platform::MakeFolder(File.parent_path());   // where it cannot be made, the write says so
			bWritten = platform::WriteFileNew(File, text->View().AsBytes(), &why, &bChanged);
		}
		if (bWritten)
		{
			return true;
		}
		if (!bChanged || tries == kMaxTries)
		{
			OutError = FString::Format("cannot write {}: {}", unicode::ToDisplayText(FString::FromPath(File)), why);
			return false;
		}
	}
}
}
