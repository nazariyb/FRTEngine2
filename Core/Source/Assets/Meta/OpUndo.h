#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Meta/OpJournal.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Platform/FileSystem.h"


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
 * But no folder goes while it has the only copy of a file that its operation did not hand on. An operation that ends in order
 * hands on all that it kept: what it trashed is in the Recycle Bin, what it moved at its new place, and what it replaced it
 * was asked to. One that was interrupted, and that a replay or CAssetWriter::Abandon has ended, may have left a file as
 * somebody else had made it, or a command of the version control system had taken it. So the writer says at such an end which
 * files of the folder are nowhere else (NoteOnlyCopies), and whoever wants the folder gone asks for it with RemoveUndoFolder.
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
// no folder. What an earlier attempt of Op has left there goes, or, where it is nowhere else, to a folder of another name.
// False with the reason when one cannot be kept (a copy does not fit on the volume), or when Op deletes more files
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


/**
 * The names that files have in the undo folders of one root. A file with a name besides these is in the tree or in the Recycle
 * Bin. One without is nowhere else. Where the file system has no second names a kept file is a copy, and is taken for the only
 * one.
 */
class KeptNames_T
{
public:
	// UndoDir: the folder that has the undo folders in it, which are read once.
	explicit KeptNames_T (const std::filesystem::path& UndoDir);

	// File: a name in one of them. False also where that cannot be told.
	[[nodiscard]] bool HasNameElsewhere (const std::filesystem::path& File) const;
	// The files of UndoFolder that are nowhere else: first those that an undo copies from, in the order of their steps.
	[[nodiscard]] std::vector<std::filesystem::path> FindOnlyCopies (const std::filesystem::path& UndoFolder) const;

	// All files of UndoFolder that an operation has kept or given a second name, in the same order.
	[[nodiscard]] static std::vector<std::filesystem::path> FindAll (const std::filesystem::path& UndoFolder);


	struct IdentityHash_T
	{
		[[nodiscard]] size_t operator() (const platform::SFileIdentity& Identity) const noexcept
		{
			return static_cast<size_t>(Identity.GetHash());
		}
	};


private:
	std::unordered_map<platform::SFileIdentity, uintmax_t, IdentityHash_T> Names;   // how many each file has
};


// A file of an undo folder that is nowhere else.
struct OnlyCopy_D
{
	std::filesystem::path File;
	std::vector<std::filesystem::path> Places;   // where it belongs, absolute. Empty: nobody knows
	bool bThere = false;                         // it is at one of them yet, and a command that is at work may take it
	FString Path;                                // the mount path of the place where a person looks for it. Empty: nobody knows
	bool bNewer = false;                         // somebody has saved it since the operation began
	bool bCopied = false;                        // it is what the operation was to copy to Path, and never was there before
};


// Says in UndoFolder, one of OwnerRoot's, which of its files are nowhere else, now that its operation is over: the folder stays
// for them. bAdds: beside what is said there already; else in place of it, and Files empty takes it back. False with the reason
// when that cannot be written.
[[nodiscard]] bool NoteOnlyCopies (
	const std::filesystem::path& OwnerRoot,
	const std::filesystem::path& UndoFolder,
	std::span<const OnlyCopy_D> Files,
	bool bAdds = false,
	FString* OutError = nullptr);

// The same for all undo folders of OwnerRoot, whose operations nobody knows any more: each file of them that is nowhere else.
[[nodiscard]] bool NoteAllOnlyCopies (const std::filesystem::path& OwnerRoot, FString* OutError = nullptr);


// An undo folder that stays, since it has files that are nowhere else, told of by one of them.
struct KeptFolder_D
{
	std::filesystem::path Folder;
	std::filesystem::path Place;   // where that file belongs, absolute. Empty: nobody knows
	FString Why;                   // a sentence that names the folder and the file, and says how many there are
};


// Removes UndoFolder, one of OwnerRoot's, once nobody wants to undo its operation. It stays while a file that it was said to
// have alone (NoteOnlyCopies) is neither where it belongs nor in the Recycle Bin: false then, and a line in the log names the
// file, as OutWhy does.
FRT_CORE_API bool RemoveUndoFolder (
	const std::filesystem::path& OwnerRoot,
	const std::filesystem::path& UndoFolder,
	FString* OutWhy = nullptr);

// RemoveUndoFolder for the folders of operations that are kept in OwnerRoot, but not for those that the unfinished operation of
// its journal needs: its own, and the ones it copies from. Nothing else that somebody put there goes, and nothing behind a link.
// Only for the holder of the root's writer lock, whose history of commands is not begun or is over. Returns those that stay.
FRT_CORE_API std::vector<KeptFolder_D> EmptyUndoFolders (
	const std::filesystem::path& OwnerRoot,
	const std::optional<SOpJournalEntry>& Unfinished);

// The folders that would stay then. Changes nothing, and needs no lock.
[[nodiscard]] FRT_CORE_API std::vector<KeptFolder_D> FindKeptFolders (
	const std::filesystem::path& OwnerRoot,
	const std::optional<SOpJournalEntry>& Unfinished);

// The row that tells a person of Folder, one of OwnerRoot's: a warning about the file that it is told of by.
[[nodiscard]] FRT_CORE_API SDiagnostic MakeKeptFolderProblem (
	const KeptFolder_D& Folder,
	const std::filesystem::path& OwnerRoot,
	const CMountTable& Mounts);
}
