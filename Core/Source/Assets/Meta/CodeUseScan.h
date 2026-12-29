#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"


/**
 * Reading what C++ source names of the assets: the uses of FRT_ASSET (Assets/AssetRefConst.h) in a text, and in the files
 * of a folder. What they name in the registry, and the table a live host keeps, is CodeUses.h's. Nothing here knows the
 * registry, and any thread may call it. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
// What a use names its asset by, as the run time takes it: a GUID of zeros is none, so such a use has its path alone.
enum class CodeUseForm_E : uint8
{
	GuidAndPath,
	PathOnly
};


// One use of FRT_ASSET.
struct CodeUse_D
{
	FString File;         // absolute, with '/': no mount holds source files
	uint32 Line = 0u;     // of the macro's name, from 1
	uint32 Column = 0u;   // the same, in bytes, from 1
	// The bytes of the file between the macro's parentheses, [Begin, End): what a fix rewrites, and nothing beside it.
	uint32 Begin = 0u;
	uint32 End = 0u;
	CodeUseForm_E Form = CodeUseForm_E::GuidAndPath;
	SGuid Guid;          // as written; invalid with PathOnly
	FString Path;        // as written
	SAssetId Resolved;   // what it names in the registry now; invalid: nothing

	[[nodiscard]] bool operator== (const CodeUse_D&) const = default;
};


/**
 * The uses of FRT_ASSET in Text, in their order, without File and Resolved. It reads tokens, not C++:
 *
 * - what stands in a comment, a string or a raw string is no use, and neither is the macro's own #define; an argument list
 *   may go over several lines and have comments in it. A "\" at a line's end joins it with the next, but a macro's name that
 *   goes over two lines so is not found;
 * - no preprocessor runs: a use in an `#if 0`, or in the body of another macro, is found like any other;
 * - an argument is one string literal, raw or not, or several side by side, which C++ joins, with its escapes read (\u041A).
 *   A list the compiler refuses (a GUID that is not 32 hex digits, a path without its '/', a text that ends inside it) is no
 *   use, one with a control character in it (\n), which no path has, is none either, and neither is one with anything else in
 *   it, such as the name of an array or the parameter of a macro: those are not found;
 * - the null reference, a GUID of zeros with an empty path, names nothing on purpose and is no use.
 */
[[nodiscard]] FRT_CORE_API std::vector<CodeUse_D> ScanCodeUses (FStringView Text);

/**
 * Arguments (the text between the parentheses of a use) changed so that the macro names Guid, with Path as its hint. Only
 * the literals that say something else are written anew: comments, blanks, line ends and a literal that is right stay
 * byte for byte. Several side by side become one, and of what is between them only a comment stays. nullopt when Arguments
 * is no use's, or Path cannot stand in one (a line end, a NUL).
 */
[[nodiscard]] FRT_CORE_API std::optional<FString> PinCodeArguments (
	FStringView Arguments,
	const SGuid& Guid,
	FStringView Path);


// A source file as it was read.
struct CodeFile_D
{
	uint64 Size = 0u;
	int64 LastWriteTime = 0;   // SFileStat's
	platform::SFileIdentity Identity;
	hash::SContentHash Hash;   // hash::HashContent of its bytes
	std::vector<CodeUse_D> Uses;

	[[nodiscard]] bool operator== (const CodeFile_D&) const = default;
};


struct CodeScan_D
{
	std::map<FString, CodeFile_D> Files;   // by CodeUse_D::File
	// Files and folders that could not be read, or kept changing while they were, and files in UTF-16 with the macro's name in
	// them, which the scan reads no use from. A file that Before had is in Files too, as it was then.
	std::vector<FString> Unread;
};


// A file name that belongs to a C++ source file.
[[nodiscard]] FRT_CORE_API bool IsCodeFileName (FStringView Name) noexcept;

/**
 * Every C++ file at or below Folders. No link is followed, to a folder or to a file, as in a mount: what is behind one is
 * scanned where it is, if it is below a folder too. A file that Before has is not read again while its size and time are the
 * same and no other file took its place: files of one checkout often share those two. One that changes while it is read is
 * read again, a few times. A folder that is not there holds nothing, and a file that goes while its folder is read is none.
 * On a pool's worker a cancelled task ends early, with a scan that is good for nothing.
 */
[[nodiscard]] FRT_CORE_API CodeScan_D ScanCodeFiles (
	std::span<const std::filesystem::path> Folders,
	const CodeScan_D* Before = nullptr);
}
#endif
