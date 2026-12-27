#pragma once

#include <unordered_map>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"
#include "Reflect/TypeDesc.h"


/**
 * What a reference that leads to nothing may have meant. One function, so that the message of REF001, the picker's "Locate"
 * and the fix-its all offer the same. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CRegistryView;
struct SArchiveRef;
struct SRegistryTables;


// Why an asset is a candidate, the likeliest reason first.
enum class ReferenceCandidateReason_E : uint8
{
	OwnFile,      // the file that the named image entry of a model stands for
	FormerPath,   // it is at the path that the reference names, or was once
	Content,      // it holds the bytes of the file that is gone
	FileName      // it has the same file name in another folder
};


struct ReferenceCandidate_D
{
	SAssetId Asset;
	FString Path;   // its mount path, a sub-asset's or row's with "#<label>"
	ReferenceCandidateReason_E Reason = ReferenceCandidateReason_E::FileName;

	[[nodiscard]] bool operator== (const ReferenceCandidate_D&) const = default;
};


/**
 * The assets that Reference may mean, the likeliest first, each once and with its best reason; empty: none. Type is what the
 * place that refers takes (its assets and those of derived types are candidates); reflect::InvalidTypeId takes any. A pure
 * function of the view, on any thread.
 *
 * - An image entry of a model whose image lives in its own file: that file alone.
 * - Else the assets that are at the path the reference names or were once, that hold the bytes the file had (its tombstone keeps
 *   their hash, found by the reference's GUID or by the path), or that have its file name; by path within one reason. For a
 *   sub-asset or a row, the file must have one of that id or label, and that one is the candidate.
 * - Never the asset that the reference leads to as it is.
 *
 * Reference may have no GUID (a reference by path): Path then holds the label too, as the source wrote it, or Sub or Row does.
 */
[[nodiscard]] FRT_CORE_API std::vector<ReferenceCandidate_D> FindReferenceCandidates (
	const CRegistryView& View,
	const SArchiveRef& Reference,
	reflect::TypeId Type);


/**
 * FindReferenceCandidates for many references over one view: the lists it searches are made at the first one that needs them. The
 * view stays as it is for the life of this object. One thread.
 */
class ReferenceCandidateFinder_T
{
public:
	// What was looked for: a file by the path it had, and its bytes (not valid: not known).
	struct Trace_D
	{
		FString Path;
		hash::SContentHash Content;
	};


	explicit ReferenceCandidateFinder_T (const CRegistryView& InView) noexcept;

	// OutTraces, unless it is null, gets every file that was looked for: a candidate that comes later has the name or the bytes of
	// one of them, or had its path.
	[[nodiscard]] std::vector<ReferenceCandidate_D> Find (
		const SArchiveRef& Reference,
		reflect::TypeId Type,
		std::vector<Trace_D>* OutTraces = nullptr);

private:
	void MakeLists ();

	const CRegistryView& View;
	const SRegistryTables& Tables;
	bool bListed = false;
	std::unordered_multimap<uint64, uint32> ByFileName;         // HashPortable of a record's file name -> ASSETS row
	std::unordered_multimap<uint64, uint32> ByContent;          // the first 8 bytes of a record's file's hash -> ASSETS row
	std::unordered_multimap<uint64, uint32> TombstonesByPath;   // HashPortable of LastPath -> TOMBSTONES row
};
}
#endif
