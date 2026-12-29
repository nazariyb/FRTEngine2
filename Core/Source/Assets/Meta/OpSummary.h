#pragma once

#include "Core.h"
#include "Assets/Meta/OpJournal.h"
#include "Containers/String.h"


/**
 * What a planned operation does, in the words of a person who has only the journal of it: the command that it came from is not
 * known there. A move or a deletion of one asset, of a folder, or of several things from one folder names them; of anything
 * else it says the operation's own verb.
 */
namespace frt::assets
{
// For the middle of a sentence: "the move of /Project/Bulk to /Project/Stock (400 files)".
[[nodiscard]] FRT_CORE_API FString DescribeOp (const SAssetOp& Op);

// As the undo history names a command: "Rename Bulk to Stock (400 files)".
[[nodiscard]] FRT_CORE_API FString DescribeOpAsCommand (const SAssetOp& Op);

// For a line of its own: "The move of /Project/Bulk to /Project/Stock (400 files) is not finished: <Why>. ...", with the ways
// on that a person has, in the editor and by the verbs.
[[nodiscard]] FRT_CORE_API FString DescribeWaitingOp (const SAssetOp& Op, FStringView Why);
}
