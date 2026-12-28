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


// Files with the same name (albedo.png in every folder) or with the same bytes (a placeholder): one of more candidates than the
// first is no hint, and more files than the second are not even asked whether they fit: that would be for each reference.
inline constexpr uint32 kMaxAlikeCandidates = 8u;
inline constexpr uint32 kMaxAlikeFiles = 100u;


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
 *   their hash, found by the reference's GUID or by the path), or that have its file name; by path within one reason. Bytes or a
 *   name that more than kMaxAlikeCandidates of them have, or more than kMaxAlikeFiles files whether they fit or not, give none.
 *   For a sub-asset or a row, the file must have one of that id or label, and that one is the candidate.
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
 * what comes and what goes. One thread.
 */
class ReferenceCandidateLists_T
{
public:
	void Make (const SRegistryTables& Tables);
	// How often Make walked the tables since the last call.
	[[nodiscard]] uint32 TakeWalks () noexcept { return std::exchange(Walks, 0u); }

	// A record that came, and one that goes, while the tables still have it; for another content of its file the one before the
	// change and the other after it. Tombstones likewise, by their paths. Nothing while the lists are not made.
	void NoteRecord (const SRegistryTables& Tables, uint32 Row);
	void ForgetRecord (const SRegistryTables& Tables, uint32 Row);
	void NoteTombstone (const SRegistryTables& Tables, uint32 Row);
	void ForgetTombstone (const SRegistryTables& Tables, uint32 Row);
	// The TOMBSTONES rows are others now.
	void Clear () noexcept;

	// How many records' files have a name (its HashPortable), or bytes (the first 8 of their hash). 0 while the lists are not made.
	[[nodiscard]] size_t CountFilesOfName (uint64 NameHash) const { return ByFileName.Count(NameHash); }
	[[nodiscard]] size_t CountFilesOfContent (uint64 ContentBits) const { return ByContent.Count(ContentBits); }

private:
	friend class ReferenceCandidateFinder_T;


	// The rows with a key, each once and ascending. Many may have the same key, so nothing walks them all to add, count or
	// remove one (a multimap's equal_range does): a row that goes keeps its place, marked, until half of them are gone.
	class List_T
	{
	public:
		void Add (uint64 Key, uint32 Row);
		void Remove (uint64 Key, uint32 Row);
		[[nodiscard]] size_t Count (uint64 Key) const;
		void Clear () noexcept { Entries.clear(); }

		// Visit says whether to go on.
		template <typename TVisit>
		void ForEach (uint64 Key, TVisit&& Visit) const
		{
			if (const auto it = Entries.find(Key); it != Entries.end())
			{
				for (const uint32 row : it->second.Rows)
				{
					if ((row & kGoneBit) == 0u && !Visit(row))
					{
						return;
					}
				}
			}
		}

	private:
		static constexpr uint32 kGoneBit = 0x80000000u;   // no table has so many rows (SubEntryBit)


		struct Entry_D
		{
			std::vector<uint32> Rows;
			size_t Gone = 0u;
		};


		// Where Row is or would be.
		[[nodiscard]] static std::vector<uint32>::iterator Locate (Entry_D& Entry, uint32 Row);

		std::unordered_map<uint64, Entry_D> Entries;
	};


	void AddRecord (const SRegistryTables& Tables, uint32 Row);
	void AddTombstone (const SRegistryTables& Tables, uint32 Row);

	List_T ByFileName;         // HashPortable of a record's file name -> ASSETS row
	List_T ByContent;          // the first 8 bytes of a record's file's hash -> ASSETS row
	List_T TombstonesByPath;   // HashPortable of LastPath -> TOMBSTONES row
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
