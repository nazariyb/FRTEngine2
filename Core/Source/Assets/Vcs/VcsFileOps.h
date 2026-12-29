#pragma once

#include <filesystem>
#include <optional>
#include <span>

#include "Core.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Containers/String.h"
#include "CoreTypes.h"
#include "Functional/FunctionRef.h"


/**
 * What the None and Git providers do alike (design §12.9 table): neither is told about a check-out or a delete, so both
 * come down to the file system. Private to the providers; later providers (Perforce) go through their VCS instead. Only
 * AddToSharedFile is for whoever writes through a provider.
 */
namespace frt::assets
{
// Refuses the batch with ReadOnly, naming every read-only file, and never clears the attribute: a read-only file is a
// VCS's way of saying "not opened" or a person's of saying "leave it". A file that does not exist yet is fine.
[[nodiscard]] SVcsResult CheckOutFiles (std::span<const FString> Files);

// Why the Recycle Bin would not take File, an absolute path: its volume has none (a network share, a memory stick, switched
// off), or the path or the file is larger than it takes. One sentence with both numbers; empty: nothing speaks against it.
[[nodiscard]] FString GetTrashProblem (const std::filesystem::path& File);

// To the Recycle Bin, so a delete stays recoverable. A file already gone is done. Every file is asked about first: one that
// somebody holds or the Bin would not take refuses the batch and leaves all of them. One that fails after all ends it. Watch,
// when given, as RunMoves has it.
[[nodiscard]] SVcsResult TrashFiles (std::span<const FString> Files, VcsWatch_I* Watch = nullptr);

// From and To name one file under the portable fold, in different spellings (§4.6).
[[nodiscard]] bool IsCaseOnlyRename (const SVcsMove& Move);

// A rename that never lands on another file, creating To's folder if needed.
[[nodiscard]] SVcsResult MoveFilePlain (const SVcsMove& Move);

/**
 * Moves the batch as one: an asset and its meta end up both moved or both where they were. Everything MoveOne would refuse
 * for a reason visible up front (a missing source, an occupied target) refuses before anything moves; if MoveOne fails
 * anyway, what moved already moves back, last first, through MoveOne. Bytes-identical From and To do nothing.
 *
 * Watch, when given, is asked before each file, on the way back too, and told after each. Where it says stop, what has moved
 * stays where it is by then and the result is Busy.
 */
[[nodiscard]] SVcsResult RunMoves (
	std::span<const SVcsMove> Moves,
	TFunctionRef<SVcsResult(const SVcsMove&)> MoveOne,
	VcsWatch_I* Watch = nullptr);

/**
 * Writes File, an absolute path, that others add to as well, and that lies outside every mount, so that no operation of the
 * asset writer does it: the id ledger, the record of the migrations. A file that is there is checked out first (Provider null:
 * None), which may take seconds and bring in what others added. So Make reads it only then, and gives the whole new text; it is
 * written over nothing but what Make has read, and Make is asked again when somebody was faster. Make gives nothing where
 * there is nothing to write, or says why it cannot. Missing folders are made. False with OutError.
 */
[[nodiscard]] FRT_CORE_API bool AddToSharedFile (
	const std::filesystem::path& File,
	IVcsProvider* Provider,
	TFunctionRef<std::optional<FString>(FString& OutError)> Make,
	FString& OutError);
}
