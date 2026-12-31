#pragma once

#include <filesystem>
#include <optional>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Meta/OpJournal.h"
#include "Containers/String.h"


/**
 * The undo of a file command (design §12.6): the inverse of the op it ran, which is an op like any other and goes through the
 * asset writer (AssetWriter.h). A written file gets its earlier bytes back, a created or copied one goes to the trash, a
 * moved one goes back, a trashed one is copied back. Its own inverse is the redo.
 *
 * An undo never takes later work away. Each of its steps says what the file must hold: what the op left there. A file that
 * was saved since makes the whole undo stale, and nothing is written.
 *
 * The earlier bytes are kept in <owner root>/Local/Assets/Undo/<op id>/, one file for each step that replaces or trashes one,
 * named by the step's number. A kept file is a second name of the old one where the file system has that
 * (platform::LinkOrCopyFile): it costs no space, and the engine never writes into a file but puts another in its place, so
 * the old bytes stay under the second name. A program that does write in place changes them, which the hash in the undo's
 * step finds out. A step that copies from a kept file names it by its place in the owner root (GetKeptFilePath), so an undo
 * that was left unfinished is finished also where the project folder has been moved to since.
 *
 * Every file that an op moves has a second name there as well, `second-<step>`, before it moves, an asset and its meta both
 * before the first of the two does, and a copy has one once it is made: a command of the version control system that runs
 * beside the op may take such a file away without having it, and then it gets its place back from there (OpWatch.h). Only
 * under a provider that tells of its system, git's, and where the file system has second names: a file is never copied for
 * it, and one that cannot have one moves all the same.
 * What that changes:
 * - A move makes a folder here too. Its undo reads nothing from it.
 * - The file is one, whatever its names: a program that writes into it in place writes under both.
 * - A file that is deleted later keeps its space on the disk until the folder goes, as one that is kept for an undo does.
 * - A file that the op has written has none. What it has written over another file is there under such a name while the VCS is
 *   asked whether it has these bytes.
 * - No kept file has such a name (IsKeptFile), so no op copies from it, and KeepForUndo, which empties the folder of an op
 *   that is about to begin, refuses nothing for its sake.
 *
 * The folder of an op that the journal holds unfinished stays, that of an op which nobody can undo goes at its end
 * (RunAssetOp), and all others go when the owner of the root starts or ends (CAssetRepairs), since the history of commands
 * ends with the process.
 */
namespace frt::assets
{
class CMountTable;
class CRegistryView;
struct SAssetWriteReport;

// Where the op Id of the root's writer keeps what it replaces and trashes, and the second names of what it moves.
[[nodiscard]] FRT_CORE_API std::filesystem::path GetUndoFolder (
	const std::filesystem::path& OwnerRoot,
	const SGuid& Id);

// The kept file that the CopyFile Copy reads, which it names "Local/Assets/Undo/<op id>/<step>": in the owner root of the
// mount that it copies to. nullopt for a copy of any other file, and where ToPath is in no mount.
[[nodiscard]] FRT_CORE_API std::optional<std::filesystem::path> GetKeptFilePath (
	const SAssetOpStep& Copy,
	const CMountTable& Mounts);

// Whether Path, a CopyFile's, names a kept file so.
[[nodiscard]] FRT_CORE_API bool IsKeptFile (FStringView Path);

// Fills UndoFolder, before Op starts, with the files as they are that Op replaces or trashes; for an op without one it makes
// no folder. False with the reason when one cannot be kept (a copy does not fit on the volume), or when Op deletes more files
// than the journal takes for the undo that makes them again (FitsOpJournal): Op is not to run then, and the folder is gone
// again. On a worker: where the file system has no second names it copies.
FRT_CORE_API bool KeepForUndo (
	const SAssetOp& Op,
	const CMountTable& Mounts,
	const std::filesystem::path& UndoFolder,
	FString& OutWhy);

/**
 * The op that takes Finished back, of which Report says what each step did (CAssetWriter::Run's report of that same op): only
 * steps that ran have an inverse, and none of an asset of which the op left the file or the meta as somebody else had made
 * it: the two stay together. A folder that the op was to remove is made again also where somebody else was faster, and those
 * above it with it: git takes a folder away with its last file. In the writer's order, not mirrored: folders made, files
 * moved back, their earlier bytes written where they are back, trashed files copied back, new files trashed, folders removed.
 * nullopt with the reason when the op is not finished, changed nothing, or something it replaced was not kept. Reads a kept
 * file only when Finished does not say what its trashed file held.
 */
[[nodiscard]] FRT_CORE_API std::optional<SAssetOp> MakeInverseOp (
	const SAssetOp& Finished,
	const SAssetWriteReport& Report,
	const std::filesystem::path& UndoFolder,
	FString& OutWhy);

// The mount path of a file that has taken the identity which Op would bring back meanwhile: a meta that Op copies to where
// none is has the GUID of an asset that View knows at another path (a file restored by hand under a new name). Empty: none. A
// meta that comes back alone, as it was, takes nothing: its asset lay somewhere else already.
[[nodiscard]] FRT_CORE_API FString FindTakenIdentity (
	const SAssetOp& Op,
	const CMountTable& Mounts,
	const CRegistryView& View);

// Whether what Undo, the undo of a deletion, would copy back lies in the Recycle Bin still. The kept file and the one in the Bin
// are one file: it has a name more than those in the undo folders of its root, and that one is not its old place. False where
// that cannot be told (a file system without second names), where a provider deletes for good, and when Undo is of no
// deletion. Of many files some are asked about, so it does for the owner thread after a refusal.
[[nodiscard]] FRT_CORE_API bool IsTrashedInBin (const SAssetOp& Undo, const CMountTable& Mounts);

// Removes the folders of operations that are kept in OwnerRoot, but not those that the unfinished operation of its journal
// needs: its own, and the ones it copies from. Nothing else that somebody put there, and nothing behind a link. Only for the
// holder of the root's writer lock, whose history of commands is not begun or is over.
FRT_CORE_API void EmptyUndoFolders (
	const std::filesystem::path& OwnerRoot,
	const std::optional<SOpJournalEntry>& Unfinished);
}
