#pragma once

#include <span>
#include <unordered_map>
#include <utility>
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
	AtPath,       // another asset at the path that the reference names: perhaps the same file, whose .meta was lost or made anew
	FormerPath,   // it was at that path once
	Content,      // it holds the bytes of the file that is gone
	FileName      // it has the same file name in another folder
};


// One of more files with the same name is no hint, and to look at them all for each of many references takes long.
inline constexpr uint32 kMaxFileNameCandidates = 8u;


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
 *   their hash, found by the reference's GUID or by the path), or that have its file name; by path within one reason. A name that
 *   more than kMaxFileNameCandidates of them have (albedo.png in every folder) names none. For a sub-asset or a row, the file
 *   must have one of that id or label, and that one is the candidate.
 * - Never the asset that the reference leads to as it is.
 *
 * Reference may have no GUID (a reference by path): Path then holds the label too, as the source wrote it, or Sub or Row does.
 */
[[nodiscard]] FRT_CORE_API std::vector<ReferenceCandidate_D> FindReferenceCandidates (
	const CRegistryView& View,
	const SArchiveRef& Reference,
	reflect::TypeId Type);


/**
 * What candidates are looked for by: the records by their files' names and by their files' bytes, and the tombstones by the paths
 * that the files had. The first search makes them, over every record and tombstone; from then on whoever writes the tables notes
 * what comes. What goes stays in them, for a search asks the tables about all that it finds here. One thread.
 */
class ReferenceCandidateLists_T
{
public:
	void Make (const SRegistryTables& Tables);
	// How often Make walked the tables since the last call.
	[[nodiscard]] uint32 TakeWalks () noexcept { return std::exchange(Walks, 0u); }

	// A record that came, or another content of its file; a tombstone that came or names another path. Nothing while the lists are
	// not made; a list grown to twice what it had when it was made, by things long gone, is made anew by the next search.
	void NoteRecord (const SRegistryTables& Tables, uint32 Row);
	void NoteTombstone (const SRegistryTables& Tables, uint32 Row);
	// The TOMBSTONES rows are others now.
	void Clear () noexcept;

private:
	friend class ReferenceCandidateFinder_T;


	// The rows with a key, each once and ascending. Many may have the same key, so nothing here walks them all: a multimap's
	// equal_range does.
	class List_T
	{
	public:
		void Add (uint64 Key, uint32 Row);
		[[nodiscard]] std::span<const uint32> Find (uint64 Key) const;
		[[nodiscard]] size_t GetSize () const noexcept { return Size; }
		void Clear () noexcept;

	private:
		std::unordered_map<uint64, std::vector<uint32>> Rows;
		size_t Size = 0u;
	};


	void AddRecord (const SRegistryTables& Tables, uint32 Row);
	void AddTombstone (const SRegistryTables& Tables, uint32 Row);
	void Add (List_T& List, uint64 Key, uint32 Row);

	[[nodiscard]] size_t GetSize () const noexcept
	{
		return ByFileName.GetSize() + ByContent.GetSize() + TombstonesByPath.GetSize();
	}

	List_T ByFileName;         // HashPortable of a record's file name -> ASSETS row
	List_T ByContent;          // the first 8 bytes of a record's file's hash -> ASSETS row
	List_T TombstonesByPath;   // HashPortable of LastPath -> TOMBSTONES row
	size_t MaxEntries = 0u;
	uint32 Walks = 0u;
	bool bMade = false;
};


// FindReferenceCandidates for many references over one view, which stays as it is for the life of this object, as do the lists.
class ReferenceCandidateFinder_T
{
public:
	// What was looked for: a file by the path it had, and its bytes (not valid: not known).
	struct Trace_D
	{
		FString Path;
		hash::SContentHash Content;
	};


	ReferenceCandidateFinder_T (const CRegistryView& InView, ReferenceCandidateLists_T& InLists) noexcept;

	// OutTraces, unless it is null, gets every file that was looked for: a candidate that comes later has the name or the bytes of
	// one of them, or had its path.
	[[nodiscard]] std::vector<ReferenceCandidate_D> Find (
		const SArchiveRef& Reference,
		reflect::TypeId Type,
		std::vector<Trace_D>* OutTraces = nullptr);

private:
	const CRegistryView& View;
	const SRegistryTables& Tables;
	ReferenceCandidateLists_T& Lists;
};
}
#endif
