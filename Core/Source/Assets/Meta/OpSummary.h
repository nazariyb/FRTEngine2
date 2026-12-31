#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/OpJournal.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"


/**
 * What a planned operation does, in the words of a person who has only the journal of it: the command that it came from is not
 * known there. A move or a deletion of one asset, of a folder, or of several things from one folder names them; of anything
 * else it says the operation's own verb.
 */
namespace frt::assets
{
// For the middle of a sentence: "the move of /Project/Bulk to /Project/Stock (400 files)".
[[nodiscard]] FRT_CORE_API FString DescribeOp (const SAssetOp& Op);

// As the undo history names a command: "Rename Bulk to Stock (400 files)", "Import 200 files into Bulk".
[[nodiscard]] FRT_CORE_API FString DescribeOpAsCommand (const SAssetOp& Op);

// What a start says while it finishes Op, which an earlier run left: "Finishing what was interrupted: Rename Bulk to Stock
// (400 files), 120 of 400". Journal is what Op's log holds by now, which has Op no longer once all of it is done.
[[nodiscard]] FRT_CORE_API FString DescribeFinishing (const SAssetOp& Op, const SOpJournalContents& Journal);

// For a line of its own: "The move of /Project/Bulk to /Project/Stock (400 files) is not finished: <Why>. ...", with the ways
// on that a person has, in the editor and by the verbs.
[[nodiscard]] FRT_CORE_API FString DescribeWaitingOp (const SAssetOp& Op, FStringView Why);
// The same for the Asset problems panel, whose buttons need no introduction. Its first sentence, "Git changed files of a move",
// is all that a row of a narrow panel has room for.
[[nodiscard]] FRT_CORE_API FString DescribeWaitingOpInPanel (const SAssetOp& Op, FStringView Why);


// What became of the files of an op that its VCS has stopped; metas are files too.
struct VcsStop_D
{
	FString Vcs;              // "Git"
	bool bChanged = false;    // it changed files of the op; else it was at work for longer than anybody waits
	std::vector<bool> Done;   // by step: its work is there now
	size_t PutBack = 0u;      // files that the VCS had taken away and that the op has put back
	size_t PutAway = 0u;      // that the VCS has
	size_t Gone = 0u;         // that nobody has
	FString LockFile;         // of the VCS, when it is the one that stays: a command that crashed may have left it
	FString Reason;           // not empty: it was not the VCS that stopped the op, but this
};


// Why Op waits then: "Git changed files while they were being moved. 149 of 400 files are in RockX, 5 that Git had removed were
// put back".
[[nodiscard]] FRT_CORE_API FString DescribeStoppedOp (const SAssetOp& Op, const VcsStop_D& Stop);
// The same for the journal, which is read for as long as the op waits, while files come and go: without a number. "... When it
// was looked at last, files of it were in Git's stash".
[[nodiscard]] FRT_CORE_API FString DescribeHeldOp (const SAssetOp& Op, const VcsStop_D& Stop);
// "Git is changing files, and has not come to an end. If no git is running, delete '<LockFile>'".
[[nodiscard]] FRT_CORE_API FString DescribeStillChanging (FStringView Vcs, const FString& LockFile);
// Why nobody goes on with Op while its VCS has the files of Steps put away: "150 of 400 files are in Git's stash: take them out
// first (git stash pop), then retry".
[[nodiscard]] FRT_CORE_API FString DescribeStashedOp (
	const SAssetOp& Op,
	FStringView Vcs,
	const std::vector<size_t>& Steps);
// What to do before all else about an op that waits for Why, with a space behind it. Empty: nothing.
[[nodiscard]] FRT_CORE_API FStringView GetStashAdvice (FStringView Why);
// "3 files were left as they are".
[[nodiscard]] FRT_CORE_API FString DescribeLeftFiles (size_t Files);
// What a person has to know of the files of an op that is over, in one line: how many were left as they are, how many are nowhere
// but in an undo folder, and where that is, and how many metas went with their files. Empty: nothing.
[[nodiscard]] FRT_CORE_API FString DescribeLeft (const SAssetWriteReport& Report);


struct LeftFile_D
{
	FString Path;   // its mount path. Empty: nobody knows
	FString Why;    // a sentence that names it
};


// The same, file by file.
[[nodiscard]] FRT_CORE_API std::vector<LeftFile_D> ListLeft (const SAssetWriteReport& Report);
// "3 files are missing, 2 were not moved". Empty: every file is as the op wanted it.
[[nodiscard]] FRT_CORE_API FString DescribeRest (const AssetOpRest_D& Rest);
// "12 files that were gone were put back". Joined: how many of them were not gone, but apart from their asset.
[[nodiscard]] FRT_CORE_API FString DescribePutBack (size_t Files, size_t Joined = 0u);
// "3 files that had changed are in the Recycle Bin as they were before": the others that are at their places now stay there.
[[nodiscard]] FRT_CORE_API FString DescribeBinned (size_t Files);
// "After "git stash pop", 2 assets will stand apart from their .meta: ...", of an op that was abandoned.
[[nodiscard]] FRT_CORE_API FString DescribeApart (size_t Assets);
// Of how many assets Files are, an asset and its meta counted as one.
[[nodiscard]] FRT_CORE_API size_t CountAssets (std::span<const FString> Files);
// What to tell whoever gave the command of an op that waits for a person (bAsksPerson): why, what the two ways on are, and
// each file that the VCS took away, by its mount path.
[[nodiscard]] FRT_CORE_API std::vector<SDiagnostic> ListStoppedOp (const SAssetWriteReport& Report);
}
