#pragma once

#include <algorithm>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetTypes.h"
#include "Assets/ByteStream.h"
#include "Assets/Registry/PagedColumn.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"


namespace frt::reflect
{
struct SReferenceInfo;   // Reflect/TypeRegistry.h
struct STypeInfo;
}

/**
 * The registry's tables as they are stored (design §5.2), for code inside Core/Source/Assets/Registry: the
 * query engine, snapshots and journals read a view through GetTables() instead of growing the view's
 * public API, and never edit the store's files. Everything here is const access to one immutable view;
 * only CRegistryStore writes, on the owner thread, through the same structures.
 *
 * Row numbers are stable for the life of a store: a removed row is tombstoned (FILES/ASSETS: File or
 * Folder = InvalidRow; FOLDERS/RULEFILES: Mount = InvalidMountId; SUBENTRY: Owner = InvalidRow; type
 * tables: the Dead bit) and new rows append. The exception is CRegistryStore::CompactTables, which
 * renumbers SUBENTRY and type-table rows (and rebuilds the label, companion, Multi and STRINGS pools) in
 * a revision of its own. An SRecordId's Value is an ASSETS row, or SubEntryBit | a SUBENTRY row.
 *
 * Indices are CPagedHashIndex tables of row numbers keyed by in-memory hashes; the caller compares the
 * candidates it is handed against the columns (the Find* helpers below do). They are never persisted:
 * AdoptImage rebuilds them.
 */
namespace frt::assets
{
class CRegistryView;

inline constexpr uint32 InvalidRow = ~0u;
inline constexpr uint32 SubEntryBit = 1u << 31u;
inline constexpr uint16 InvalidImporter = 0xFFFFu;


// ---------------- Hashes and comparisons (in memory only) ----------------

/**
 * ASCII fast paths. The caseless hashes of Containers/ (SStringHashIgnoreCase, SPathHash) stream each code point's
 * key, byte by byte, into 256-byte chunks; up to 256 bytes that is exactly hash::HashBytes of the keys' bytes. For
 * an ASCII text the keys are its bytes with the letters lowered (the portable fold) or raised (NTFS's upcase), so
 * lowering or raising into a buffer and hashing it gives the same value at a fraction of the cost - paths are
 * hashed at every file, record and target the store adds. Anything else takes the general functors.
 */
namespace registry_detail
{
inline constexpr uint32 FastCaseBytes = 256u;

// Writes Text with its ASCII letters lowered to Out (Text.Len() bytes); returns the OR of every byte, so a result
// with bit 7 set means Text holds a non-ASCII byte (and Out is not its fold).
inline uint8 LowerAscii (FStringView Text, char* Out) noexcept
{
	const char* data = Text.GetData();
	uint8 bits = 0u;
	for (uint32 i = 0u, count = Text.Len(); i < count; ++i)
	{
		const uint8 c = static_cast<uint8>(data[i]);
		bits |= c;
		Out[i] = static_cast<char>(c + (static_cast<uint8>(c - uint8('A')) < 26u ? 32u : 0u));
	}
	return bits;
}

// The same with the letters raised.
inline uint8 UpperAscii (FStringView Text, char* Out) noexcept
{
	const char* data = Text.GetData();
	uint8 bits = 0u;
	for (uint32 i = 0u, count = Text.Len(); i < count; ++i)
	{
		const uint8 c = static_cast<uint8>(data[i]);
		bits |= c;
		Out[i] = static_cast<char>(c - (static_cast<uint8>(c - uint8('a')) < 26u ? 32u : 0u));
	}
	return bits;
}

// Equal ASCII texts under a case rule (ASCII letters equal in either case), or nullopt when either holds a
// non-ASCII byte before a difference is found.
inline std::optional<bool> EqualAsciiIgnoreCase (FStringView A, FStringView B) noexcept
{
	if (A.Len() != B.Len())
	{
		return std::nullopt;   // folding changes byte lengths (U+212A is 3 bytes, its fold 'k' one)
	}
	const char* a = A.GetData();
	const char* b = B.GetData();
	for (uint32 i = 0u, count = A.Len(); i < count; ++i)
	{
		const uint8 x = static_cast<uint8>(a[i]);
		const uint8 y = static_cast<uint8>(b[i]);
		if (((x | y) & 0x80u) != 0u)
		{
			return std::nullopt;
		}
		if (x != y && (x | 0x20u) != (y | 0x20u))
		{
			return false;
		}
		if (x != y && static_cast<uint8>((x | 0x20u) - uint8('a')) >= 26u)
		{
			return false;   // differ only in bit 5 but are not letters ('@' and '`')
		}
	}
	return true;
}
}

// The portable fold (§5.2): lookups, Path edges, companions, PATH001. Equal to SStringHashIgnoreCase.
[[nodiscard]] inline uint64 HashPortable (FStringView Text) noexcept
{
	if (Text.Len() <= registry_detail::FastCaseBytes)
	{
		char folded[registry_detail::FastCaseBytes];
		if ((registry_detail::LowerAscii(Text, folded) & 0x80u) == 0u)
		{
			return hash::HashBytes(folded, Text.Len());
		}
	}
	return SStringHashIgnoreCase {}(Text);
}
[[nodiscard]] inline bool EqualPortable (FStringView A, FStringView B) noexcept
{
	const std::optional<bool> ascii = registry_detail::EqualAsciiIgnoreCase(A, B);
	return ascii.has_value() ? *ascii : SStringEqualIgnoreCase {}(A, B);
}
[[nodiscard]] inline uint64 HashExact (FStringView Text) noexcept { return SStringHash {}(Text); }

// The mount root's file-system rule (§5.2 "File-system entries follow the volume"): NTFS's upcase table on a
// case-insensitive mount (TPathMap's rule, equal to SPathHash), byte-exact on a case-sensitive one.
[[nodiscard]] inline uint64 HashMountRule (FStringView Path, bool bCaseSensitive) noexcept
{
	if (bCaseSensitive)
	{
		return SStringHash {}(Path);
	}
	if (Path.Len() <= registry_detail::FastCaseBytes)
	{
		char upper[registry_detail::FastCaseBytes];
		if ((registry_detail::UpperAscii(Path, upper) & 0x80u) == 0u)
		{
			return hash::HashBytes(upper, Path.Len());
		}
	}
	return SPathHash {}(Path);
}
[[nodiscard]] inline bool EqualMountRule (FStringView A, FStringView B, bool bCaseSensitive) noexcept
{
	if (bCaseSensitive)
	{
		return A == B;
	}
	const std::optional<bool> ascii = registry_detail::EqualAsciiIgnoreCase(A, B);
	return ascii.has_value() ? *ascii : SPathEqual {}(A, B);
}

// Folds Text (FString::FoldCase) into Buffer when it is ASCII and fits (returns the view of it), else into Heap.
[[nodiscard]] inline FStringView FoldPortable (FStringView Text, char (&Buffer)[registry_detail::FastCaseBytes], FString& Heap)
{
	if (Text.Len() <= registry_detail::FastCaseBytes && (registry_detail::LowerAscii(Text, Buffer) & 0x80u) == 0u)
	{
		return FStringView(Buffer, Text.Len());
	}
	Heap = FString(Text).FoldCase();
	return Heap.View();
}

[[nodiscard]] inline uint64 HashGuid (const SGuid& Guid) noexcept
{
	uint64 low = 0u;
	uint64 high = 0u;
	std::memcpy(&low, Guid.Bytes, 8u);
	std::memcpy(&high, Guid.Bytes + 8u, 8u);
	return MixRegistryKey(low ^ (high * 0x9E3779B97F4A7C15ull));
}

// The alias index's key of an alias id (SRegistryIndices::Aliases): a whole GUID ({B, 0}, a consolidated asset) by its
// GUID, an id with a SubId (a renamed sub-asset's, a pinned row's) by GUID and SubId, so that looking up one id of a
// table with thousands of pinned rows probes for that id alone, not for every alias of the GUID.
[[nodiscard]] inline uint64 HashAliasKey (const SAssetId& Id) noexcept
{
	return Id.SubId == 0u ? HashGuid(Id.Guid) : HashGuid(Id.Guid) ^ MixRegistryKey(Id.SubId);
}


// ---------------- Pools ----------------

/**
 * NAMES (§5.2): interned UTF-8 names - path segments, labels, tag keys, importer and type names, Name tag
 * values - each with its folded shadow (FString::FoldCase) for caseless search. Interning is byte-exact.
 */
class CNamePool
{
public:
	[[nodiscard]] uint32 Size () const noexcept { return Pool.Size(); }
	[[nodiscard]] FStringView Get (uint32 Id) const noexcept { return Pool.Get(Id); }
	[[nodiscard]] FStringView GetFolded (uint32 Id) const noexcept { return Pool.Resolve(Folded[Id]); }

	[[nodiscard]] std::optional<uint32> Find (FStringView Name) const
	{
		return FindHashed(Name, HashExact(Name));
	}

	uint32 Intern (FStringView Name, uint64 Epoch)
	{
		const uint64 hash = HashExact(Name);
		if (const std::optional<uint32> existing = FindHashed(Name, hash))
		{
			return *existing;
		}
		return Add(Name, hash, Epoch);
	}

	// InternBulk over a snapshot's NAMES table.
	void InternAll (std::span<const FString> Names, std::vector<uint32>& OutIds, uint64 Epoch)
	{
		std::vector<FStringView> views(Names.size());
		for (size_t i = 0u; i < Names.size(); ++i)
		{
			views[i] = Names[i].View();
		}
		InternBulk(views, OutIds, Epoch);
	}

	/**
	 * Interns many names at once (a load): OutIds[i] is Names[i]'s id; names may repeat. The index is sized once
	 * and the lookups run in the order of the names' home slots, so the probes walk the index front to back
	 * instead of missing the cache each; the new names are added in the order given - a load lays them out as
	 * the records list them, which keeps later scans over them sequential - and listed in the index at the end,
	 * again in slot order. The views must stay valid until it returns.
	 */
	void InternBulk (std::span<const FStringView> Names, std::vector<uint32>& OutIds, uint64 Epoch)
	{
		const uint32 count = static_cast<uint32>(Names.size());
		OutIds.assign(count, InvalidId);
		if (count == 0u)
		{
			return;
		}
		Index.Reserve(Size() + count, Epoch);
		std::vector<uint64> hashes(count);
		std::vector<std::pair<uint64, uint32>> order(count);   // (hash, index) in home-slot order
		for (uint32 i = 0u; i < count; ++i)
		{
			hashes[i] = HashExact(Names[i]);
			order[i] = { hashes[i], i };
		}
		{
			std::vector<std::pair<uint64, uint32>> scratch;
			RadixSortByKey(order, scratch, [this] (const std::pair<uint64, uint32>& Entry) { return static_cast<uint64>(Index.GetHomeSlot(Entry.first)); });
		}
		// A name the index lacks takes, as its representative, the first entry of its spelling within its home
		// slot's group (a repeat always shares the slot).
		std::vector<uint32> representative(count, InvalidId);
		uint32 group = 0u;
		for (uint32 k = 0u; k < count; ++k)
		{
			const auto [hash, index] = order[k];
			if (k > 0u && Index.GetHomeSlot(hash) != Index.GetHomeSlot(order[k - 1u].first))
			{
				group = k;
			}
			if (const std::optional<uint32> existing = FindHashed(Names[index], hash))
			{
				OutIds[index] = *existing;
				continue;
			}
			for (uint32 j = group; j < k; ++j)
			{
				const uint32 other = order[j].second;
				if (order[j].first == hash && OutIds[other] == InvalidId && representative[other] == InvalidId && Names[other] == Names[index])
				{
					representative[index] = other;
					break;
				}
			}
		}
		std::vector<std::pair<uint64, uint32>> added;
		for (uint32 i = 0u; i < count; ++i)
		{
			if (OutIds[i] == InvalidId && representative[i] == InvalidId)
			{
				OutIds[i] = AddUnlisted(Names[i], Epoch);
				added.emplace_back(hashes[i], OutIds[i]);
			}
		}
		for (uint32 i = 0u; i < count; ++i)
		{
			if (representative[i] != InvalidId)
			{
				OutIds[i] = OutIds[representative[i]];
			}
		}
		Index.InsertBulk(added, Epoch);
	}

	// Room in the index for Count more names (a bulk load).
	void Reserve (uint32 Count, uint64 Epoch)
	{
		Index.Reserve(Size() + Count, Epoch);
	}

	[[nodiscard]] uint64 GetResidentBytes () const noexcept
	{
		return Pool.GetResidentBytes() + Folded.GetResidentBytes() + Index.GetResidentBytes();
	}

private:
	[[nodiscard]] std::optional<uint32> FindHashed (FStringView Name, uint64 Hash) const
	{
		std::optional<uint32> found;
		Index.ForEach(Hash, [&] (uint32 Id)
		{
			if (Pool.Get(Id) == Name)
			{
				found = Id;
				return false;
			}
			return true;
		});
		return found;
	}

	uint32 Add (FStringView Name, uint64 Hash, uint64 Epoch)
	{
		const uint32 id = AddUnlisted(Name, Epoch);
		Index.Insert(Hash, id, Epoch);
		return id;
	}

	// The name and its folded shadow, not yet in the index.
	uint32 AddUnlisted (FStringView Name, uint64 Epoch)
	{
		const uint32 id = Pool.Add(Name, Epoch);
		char buffer[registry_detail::FastCaseBytes];
		FString heap;
		const FStringView folded = FoldPortable(Name, buffer, heap);
		Folded.Append(folded == Name ? Pool.GetRef(id) : Pool.Store(folded), Epoch);
		return id;
	}

	static constexpr uint32 InvalidId = ~0u;

public:

private:
	CStringPool Pool;
	CPagedColumn<CStringPool::SRef> Folded;
	CPagedHashIndex Index;
};

/**
 * STRINGS (§5.2): free-text tag values (DisplayName), each with its folded shadow; not interned.
 */
class CTextPool
{
public:
	[[nodiscard]] uint32 Size () const noexcept { return Pool.Size(); }
	[[nodiscard]] FStringView Get (uint32 Id) const noexcept { return Pool.Get(Id); }
	[[nodiscard]] FStringView GetFolded (uint32 Id) const noexcept { return Pool.Resolve(Folded[Id]); }

	uint32 Add (FStringView Text, uint64 Epoch)
	{
		const uint32 id = Pool.Add(Text, Epoch);
		char buffer[registry_detail::FastCaseBytes];
		FString heap;
		Folded.Append(Pool.Store(FoldPortable(Text, buffer, heap)), Epoch);
		return id;
	}

	[[nodiscard]] uint64 GetResidentBytes () const noexcept { return Pool.GetResidentBytes() + Folded.GetResidentBytes(); }

private:
	CStringPool Pool;
	CPagedColumn<CStringPool::SRef> Folded;
};


// ---------------- Tables (§5.2) ----------------

// A mount, indexed by its MountId (CMountTable's). Name empty: no mount has that id.
struct SMountRow
{
	FString Name;                       // "Engine", "Project", "Plugin.X"
	MountId Id = InvalidMountId;
	bool bCaseSensitive = false;        // the mount root's volume rule for the FILES and FOLDERS path indices
	uint32 RootFolder = InvalidRow;     // the FOLDERS row of "/<Name>"
	uint32 ConfigRuleFile = InvalidRow; // the RULEFILES row of the mount's Config/Assets.yml
};

/**
 * FILES. Folder = InvalidRow: a removed row. Path is the full mount path in on-disk spelling (PATHS).
 *
 * A meta shares its source's bytes (§5.2; UE derives a package's .uexp/.ubulk paths from its one stored path the same
 * way). Every row that is no meta stores its path, and its folded shadow, with the tail ".meta" (CStringPool tails), so
 * a Meta row whose path is exactly a live row's path + ".meta" - every meta the lifecycle keeps, as it writes them -
 * names those bytes extended (CStringPool::Extend): Path and FoldedPath cost a ref each, and LeafName is
 * SharedMetaLeafBit | the source's row, nothing interned (GetFileLeafName). Its Path is still a whole PATHS string, so
 * every reader sees an ordinary path. The source row may be removed later; its bytes, like all of PATHS, stay. Any
 * other meta (an orphan stored before its source, a case that differs) stores its own path and name.
 */
inline constexpr uint32 SharedMetaLeafBit = 1u << 31u;
inline constexpr FStringLiteral SharedMetaTail = ".meta";   // MetaPaths.h MetaFileSuffix, byte for byte

struct SFilesTable
{
	CPagedColumn<uint32> Folder;
	CPagedColumn<uint32> LeafName;                        // NAMES, or SharedMetaLeafBit | the source's row
	CPagedColumn<uint32> Path;                            // PATHS
	CPagedColumn<CStringPool::SRef> FoldedPath;           // Path's folded shadow (FString::FoldCase) in PATHS' bytes
	CPagedColumn<MountId> Mount;
	CPagedColumn<uint64> Size;
	CPagedColumn<int64> MTime;
	CPagedColumn<platform::SFileIdentity> Identity;       // 24 B, as platform::Stat reports it
	CPagedColumn<hash::SContentHash> ContentHash;         // zero = not hashed
	CPagedColumn<uint64> MetaHash;
	CPagedColumn<EFileClass> Class;                       // effective: Companion while a record names the file
	CPagedColumn<EFileClass> BaseClass;                   // as the last SFileUpsert gave it
	CPagedColumn<EMetaState> MetaState;
	CPagedColumn<uint32> Record;                          // ASSETS row or InvalidRow
	// The order of the live files by folded path, then path bytes (the queries' result order, §5.6 step 5), as
	// increasing numbers with gaps (CompareFileOrder): a file added between two others takes a number between
	// theirs, so a commit renumbers nothing unless a gap runs out or it adds many files at once.
	CPagedColumn<uint32> PathRank;
};

// FOLDERS, pre-order numbered per mount: a folder's subtree is the folders whose PreorderBegin lies in
// [PreorderBegin, PreorderEnd) of the same mount. Mount = InvalidMountId: a removed row.
struct SFoldersTable
{
	CPagedColumn<uint32> Parent;                          // InvalidRow for a mount root
	CPagedColumn<uint32> Name;                            // NAMES (a mount root: the mount name)
	CPagedColumn<uint32> PreorderBegin;
	CPagedColumn<uint32> PreorderEnd;
	CPagedColumn<uint32> RuleFile;                        // RULEFILES row of its Assets.yml, InvalidRow = none
	CPagedColumn<uint32> Path;                            // PATHS
	CPagedColumn<MountId> Mount;
};

// RULEFILES. Folder = InvalidRow: the mount's Config/Assets.yml. Mount = InvalidMountId: a removed row.
struct SRuleFilesTable
{
	CPagedColumn<MountId> Mount;
	CPagedColumn<uint32> Folder;
	CPagedColumn<uint64> RulesHash;
};

// ASSETS. File = InvalidRow: a removed record. Flags hold the producer's flags plus HasProblems, which the
// store derives from the problem lists.
struct SAssetsTable
{
	CPagedColumn<SGuid> Guid;
	CPagedColumn<uint64> AssetId64;
	CPagedColumn<uint32> File;
	CPagedColumn<reflect::TypeId> Type;                   // reflected (what its data looks like; its type table)
	CPagedColumn<EAssetTypeIndex> AssetType;              // how it loads (CAssetTypeRegistry)
	CPagedColumn<uint16> Importer;                        // index into SRegistryTables::Importers
	CPagedColumn<ERecordFlags> Flags;
	CPagedColumn<ECookRule> CookRule;
	CPagedColumn<uint16> Chunk;
	CPagedColumn<uint32> PrimaryName;                     // NAMES, InvalidRow = none
	CPagedColumn<SPoolRange> Labels;                      // in SRegistryTables::Labels
	CPagedColumn<uint32> FirstSub;
	CPagedColumn<uint32> NumSubs;
	CPagedColumn<uint32> TypeRow;                         // row in Types[Type] (Type: reflected)
	CPagedColumn<EImportStatus> ImportStatus;
	CPagedColumn<uint16> Problems;                        // diagnostics of the record's subjects (clamped)
	CPagedColumn<uint64> AnalyzeStamp;
	CPagedColumn<uint32> Name;                            // NAMES: the stem ($Name)
	CPagedColumn<uint64> ChangedRevision;                 // the revision that last changed the record
	CPagedColumn<SPoolRange> Companions;                  // in SRegistryTables::Companions (PATHS ids)
	CPagedColumn<SPoolRange> BaseEdges;                   // the record's slice of SGraphTables::BaseEdges
	CPagedBitmap BaseEdgesMasked;                         // the slice is superseded (or the record removed)
	CPagedColumn<SPoolRange> OverflowEdges;               // the record's edges since the last compaction
	CPagedColumn<uint32> Redirect;                        // SRedirectsTable row (the lists few records have), InvalidRow = none
	// A table's row type (what its rows are, also when it has none), InvalidTypeId for any other record and while this
	// process lacks the type (SPendingTypeTags::RowTypes).
	CPagedColumn<reflect::TypeId> RowType;
};

// SUBENTRY. Owner = InvalidRow: a removed row. A record's sub-entries are FirstSub .. FirstSub + NumSubs.
struct SSubEntryTable
{
	CPagedColumn<uint32> Owner;                           // ASSETS row
	CPagedColumn<uint64> SubId;
	CPagedColumn<uint32> Key;                             // NAMES: the label or row key
	CPagedColumn<reflect::TypeId> Type;
	CPagedColumn<ERecordFlags> Flags;
	CPagedColumn<uint32> TypeRow;
	CPagedColumn<uint64> AssetId64;
	// The sub-entry's place among its record's sub-entries by folded label, then label bytes (0 first): with
	// SFilesTable::PathRank, the result order of a query needs no string compare.
	CPagedColumn<uint32> LabelRank;
};


// ---------------- Identity (§5.2 alias index and paths, §5.3 METAS and TOMBSTONES; M4) ----------------

/**
 * One alias of a record (RegistryDelta.h SRecordUpsert::Aliases), found through SRegistryIndices::Aliases by the
 * GUID of Id. Id.SubId 0: every {Id.Guid, s} resolves to {the record's GUID, s} (TargetSub unused); else Id resolves
 * to the record's sub-entry of SubId TargetSub (a renamed sub-asset). Record InvalidRow: dropped with its list.
 */
struct SAliasEntry
{
	SAssetId Id;
	uint32 Record = InvalidRow;
	uint64 TargetSub = 0u;
};

/**
 * One bundle member of a record (§10.3; SRecordUpsert::Bundles): its reference field Field, declared in bundle
 * Bundle, names Target. One row per distinct (bundle, target) of a record, in the order of its edges; bundle names compare
 * under the portable fold and keep the spelling of the type's first declaration (GetDeclaredBundles). The edge itself says
 * only that some bundle holds it (EDepFlags::Bundle), so SEdgeRow and every graph query stay as they are.
 */
struct SBundleRow
{
	uint32 Bundle = InvalidRow;         // NAMES
	uint32 Target = InvalidRow;         // TARGETS row (never renumbered)
	uint32 Field = InvalidRow;          // NAMES: the field path

	bool operator== (const SBundleRow&) const noexcept = default;
};

// The lists that few records have (SAssetsTable::Redirect): the aliases, former paths and former names a record is still
// found by, and its bundle members. One 4-byte column per record instead of four ranges, so a record
// with none of them costs nothing. A replaced list leaves the old one behind (never read again; CompactTables drops it).
struct SRedirectsTable
{
	CPagedColumn<SPoolRange> Aliases;                     // in SRegistryTables::AliasEntries
	CPagedColumn<SPoolRange> FormerPaths;                 // in SRegistryTables::FormerPaths (PATHS ids)
	CPagedColumn<SPoolRange> FormerNames;                 // in SRegistryTables::FormerNames (NAMES ids)
	CPagedColumn<SPoolRange> Bundles;                     // in SRegistryTables::Bundles
};

/**
 * METAS bytes (§5.3), in blocks. A copy is read only to restore a lost meta or to re-evaluate a file without its disk,
 * so the bytes are kept compressed: copies lie end to end in blocks of about MetaBlockBytes, each a zstd frame of its
 * own (about a fifth of the raw bytes for the metas FRT writes), and a reader decompresses the block it needs
 * (ReadMetaCopyBytes). Copies arrive in the last block, which is open: raw, filled by the store in place (no view reads
 * past the copies it knows, as in CStringPool) and compressed into a block of its own once full, at the commit that
 * fills it. A snapshot keeps the blocks as they are (UE's editor bulk data keeps a payload's offset, size and hash
 * resident and its bytes in the package the same way, there read from the file). Serial: a number no other block of
 * the process has, for the readers' caches.
 */
inline constexpr uint32 MetaBlockBytes = 64u * 1024u;

struct SMetaBlock
{
	std::unique_ptr<uint8[]> Data;   // the frame, or the open block's raw bytes (Capacity of them)
	uint32 Size = 0u;                // a compressed block's frame bytes
	uint32 RawSize = 0u;             // what a compressed block decompresses to; the open block's capacity
	uint64 Serial = 0u;
	bool bCompressed = false;
};

// Where a copy's bytes are: Size bytes at Offset of the raw bytes of block Block (SRegistryTables::MetaBlocks).
struct SMetaBytesRef
{
	uint32 Block = InvalidRow;
	uint32 Offset = 0u;
	uint32 Size = 0u;
};

// METAS: one row per GUID, the meta's raw bytes in a block. Guid invalid: a removed row.
struct SMetaCopiesTable
{
	CPagedColumn<SGuid> Guid;
	CPagedColumn<uint64> Hash;                            // Xxh3_64 of the bytes (HashMetaBytes)
	CPagedColumn<SMetaBytesRef> Bytes;
	CPagedColumn<uint32> SourcePath;                      // PATHS
};

// TOMBSTONES: one row per GUID (the latest). Guid invalid: a removed row.
struct STombstonesTable
{
	CPagedColumn<SGuid> Guid;
	CPagedColumn<uint32> LastPath;                        // PATHS
	CPagedColumn<hash::SContentHash> Hash;
	CPagedColumn<platform::SFileIdentity> Identity;
	CPagedColumn<int64> RemovedFileTime;
};


// ---------------- Dependency graph (§5.2 DEPS) ----------------

/**
 * Edges point at a TARGETS row, never at a record: a target is what the source named - a mount path
 * (optionally with "#label") or an SAssetId - and is resolved to a record by the store, at every commit
 * that changes the records its key can match. So an unresolved edge is kept and rebound in place, and the
 * graph never depends on Analyze or commit order. The edge's target record and TargetSub are the target
 * row's (Resolved, TargetSub); its effective flags carry Unresolved unless the target is Resolved or Companion.
 * Companion: a Path target that names no record but a live FILES row of class Companion (a glTF's .bin under
 * §5.2's companion rule): the file the source needs is there, so the edge is not broken, yet there is no
 * record to point at (Resolved stays InvalidRow). It is re-resolved whenever that path's companion state
 * changes, in either commit order, like every other target.
 */
// Name (M5): a primary id ("Weapon:Rifle") or a row ("DataTable:Ammo#Rifle556") as written (Text); stays Unresolved until
// name resolution (piece I5) resolves it.
enum class ETargetKind : uint8 { Path, Guid, Name };
enum class ETargetState : uint8 { Unresolved, Resolved, Ambiguous, Companion };   // Ambiguous: PATH001, two records match

struct STargetRow
{
	SGuid Guid;                         // Guid targets
	// Guid targets: the id's SubId as declared (the target's key; GetResolvedSub gives what an alias maps it to); Path
	// targets, once resolved: the SubId of the sub-entry the label names (FindSubAssetRow, FindTableRow: a renamed one keeps
	// its old label's), or the id the label gives while the file has none of that label.
	uint64 TargetSub = 0u;
	uint32 Text = InvalidRow;           // PATHS: the path as the source wrote it ("#label" included); a Guid target's hint
	uint32 Resolved = InvalidRow;       // ASSETS row
	uint32 FilePartLength = 0u;         // Path targets, resolved: bytes of Text naming the file (the label follows a '#')
	ETargetKind Kind = ETargetKind::Path;
	ETargetState State = ETargetState::Unresolved;
	bool bSpellingDiffers = false;      // resolved under the fold with a spelling other than the file's (REF006)
	bool bRedirected = false;           // resolved through an alias, a former path, name or row key (REF006, is:redirected)
};

// A record keeps one edge per distinct (FromSub, Target, Flags) (§5.2 "one edge per distinct (target, sub,
// flags)"): a repeat with another FieldPath (two material slots naming one texture) is dropped and the
// first FieldPath stays, so each source counts once among a target's referencers.
// FromSub names the declaring sub-entry by its position among the record's sub-entries (+1; 0 = the record): a
// record's edges are rewritten whenever its sub-entries are, and compaction keeps their order, so the position
// stays right, in 4 bytes instead of an 8-byte SubId (16 bytes an edge instead of 24). GetEdgeFromSubId gives the
// SubId back.
struct SEdgeRow
{
	uint32 FromSub = 0u;                // 0 = the record; else 1 + the sub-entry's index from the record's FirstSub
	uint32 Target = InvalidRow;         // TARGETS row
	uint32 FieldPath = InvalidRow;      // NAMES
	EDepFlags Flags {};                 // as declared, without Unresolved
	reflect::TypeId ExpectedType = reflect::InvalidTypeId;   // M5: the type the field's reference names (in the padding)

	bool operator== (const SEdgeRow&) const noexcept = default;
};
// The edge table is a line of §5.11's resident memory: ExpectedType lives in what was padding, and must stay there.
static_assert(sizeof(SEdgeRow) == 16u, "SEdgeRow is 16 bytes: a wider EDepFlags or TypeId grows every edge");

// A reverse entry: Source is the ASSETS row whose edge Edge (OverflowEdgeBit | an OverflowEdges index, else a
// BaseEdges index) names the target. It is live while that edge is still one of Source's live edges.
inline constexpr uint32 OverflowEdgeBit = 1u << 31u;
struct SReverseEdge
{
	uint32 Source = InvalidRow;
	uint32 Edge = InvalidRow;
};

// An entry of a target's overflow list: the reverse entry and the next older entry of the same target. (The base
// CSR's entries need no link: 8 bytes an edge instead of 12.)
struct SOverflowReverseEdge
{
	uint32 Source = InvalidRow;
	uint32 Edge = InvalidRow;
	uint32 Next = InvalidRow;
};

/**
 * The persisted CSR (BaseEdges, sliced per record by SAssetsTable::BaseEdges; BaseReverseEdges, sliced per
 * target by BaseReverse) plus per-record overflow lists for edges added since the last compaction. A record
 * upsert masks its base slice and appends its new edges; a removed edge is never edited, only masked. The
 * reverse side grows one overflow entry per new edge, linked per target; entries of masked edges stay until
 * a compaction rebuilds both CSRs (never per edit).
 */
struct SGraphTables
{
	CPagedColumn<SEdgeRow> BaseEdges;
	CPagedColumn<SEdgeRow> OverflowEdges;
	CPagedColumn<STargetRow> Targets;
	CPagedColumn<SPoolRange> BaseReverse;                 // per target row
	CPagedColumn<SReverseEdge> BaseReverseEdges;
	CPagedColumn<uint32> OverflowReverseHead;             // per target row: newest entry, InvalidRow = none
	CPagedColumn<SOverflowReverseEdge> OverflowReverseEdges;
	CPagedHashIndex TargetsByKey;                         // Path: HashExact(Text); Guid: HashGuid ^ MixRegistryKey(TargetSub)
	CPagedHashIndex TargetsByResolved;                    // MixRegistryKey(ASSETS row) -> target rows resolved to it
	uint32 LiveEdges = 0u;
	uint32 GarbageEdges = 0u;                             // masked base and superseded overflow edges
};


// ---------------- Type tables (§5.2) ----------------

// A tag key as the registry stores it: every name interned (NAMES).
struct STagKeyDesc
{
	uint32 NameId = InvalidRow;
	ETagType Type = ETagType::None;
	ETagFlags Flags = ETagFlags::None;
	uint32 EnumTable = InvalidRow;
	uint32 UnitNameId = InvalidRow;
};

// ---------------- Per-configuration CodeStamps (M6 decision 9; §5.3 TYPETABLES, §6.3.1 CodeStamp) ----------------

/**
 * The build configurations of one checkout that share its snapshot, each with a compile-time id (stored in TYPETABLES
 * and journals: never renumbered). Release builds have no registry (None).
 */
enum class EStampConfiguration : uint8
{
	None = 0,
	Debug = 1,
	Development = 2,
	DebugHeadless = 3,
	DevelopmentHeadless = 4,
};
inline constexpr uint32 StampConfigurationCount = 4u;

// This build's configuration (FRT_BUILD_DEBUG / FRT_BUILD_DEVELOPMENT, FRT_HEADLESS).
#if FRT_BUILD_DEBUG && defined(FRT_HEADLESS)
inline constexpr EStampConfiguration BuildStampConfiguration = EStampConfiguration::DebugHeadless;
#elif FRT_BUILD_DEBUG
inline constexpr EStampConfiguration BuildStampConfiguration = EStampConfiguration::Debug;
#elif FRT_BUILD_DEVELOPMENT && defined(FRT_HEADLESS)
inline constexpr EStampConfiguration BuildStampConfiguration = EStampConfiguration::DevelopmentHeadless;
#elif FRT_BUILD_DEVELOPMENT
inline constexpr EStampConfiguration BuildStampConfiguration = EStampConfiguration::Development;
#else
inline constexpr EStampConfiguration BuildStampConfiguration = EStampConfiguration::None;
#endif

/**
 * Whether a record of Type holds anything its type's fields decide: a tag key's value, or a reference's edge with its
 * expected type and bundle. A type with neither has nothing a change of its schema would gather anew. A type with
 * references alone (none of its fields is searchable) has a type table without keys, whose TagSchemaHash tells the next
 * start whether what its records hold is what its fields declare now.
 */
[[nodiscard]] FRT_CORE_API bool HasGatheredFields (reflect::TypeId Type) noexcept;

/**
 * A type table's (configuration id, CodeStamp) pairs, at most one per configuration (decision 9): the build of the
 * type's module each configuration last gathered the table's tags with. TagSchemaHash mixes no CodeStamp ("frt.TagSchema.v7"),
 * so a table is current for the running configuration when its TagSchemaHash is the type's and that configuration's
 * recorded stamp equals the type's stamp now (IsTypeStampCurrent); otherwise its records are gathered again once and
 * only that configuration's pair changes. Configurations of one checkout are taken to build the same sources, so a
 * source change re-gathers once per configuration as each rebuilds, and switching between the Debug editor and the
 * Development AssetTool re-gathers nothing. An absent pair reads as the zero stamp, which is every stamp of a type
 * without functions: such a type never re-gathers on a stamp. Absent slots hold zero bytes, so == compares contents.
 */
struct STypeStamps
{
	hash::SContentHash Stamps[StampConfigurationCount] = {};
	uint8 Present = 0u;   // bit (id - 1) per configuration that has a pair

	// The configuration's stamp; zero when it has none (or the id is no configuration's).
	[[nodiscard]] hash::SContentHash Get (EStampConfiguration Configuration) const noexcept
	{
		const uint32 slot = static_cast<uint32>(Configuration) - 1u;
		return slot < StampConfigurationCount && (Present & (1u << slot)) != 0u ? Stamps[slot] : hash::SContentHash {};
	}

	// The configuration's pair set to Stamp; a zero stamp removes it. An id that names no configuration changes nothing.
	void Set (EStampConfiguration Configuration, const hash::SContentHash& Stamp) noexcept
	{
		const uint32 slot = static_cast<uint32>(Configuration) - 1u;
		if (slot >= StampConfigurationCount)
		{
			return;
		}
		if (Stamp.IsValid())
		{
			Stamps[slot] = Stamp;
			Present = static_cast<uint8>(Present | (1u << slot));
		}
		else
		{
			Stamps[slot] = hash::SContentHash {};
			Present = static_cast<uint8>(Present & ~(1u << slot));
		}
	}

	// Other's pairs for the configurations this has none of.
	void MergeAbsent (const STypeStamps& Other) noexcept
	{
		for (uint32 slot = 0u; slot < StampConfigurationCount; ++slot)
		{
			if ((Present & (1u << slot)) == 0u && (Other.Present & (1u << slot)) != 0u)
			{
				Stamps[slot] = Other.Stamps[slot];
				Present = static_cast<uint8>(Present | (1u << slot));
			}
		}
	}

	[[nodiscard]] bool IsEmpty () const noexcept { return Present == 0u; }
	[[nodiscard]] uint32 Count () const noexcept
	{
		uint32 count = 0u;
		for (uint32 slot = 0u; slot < StampConfigurationCount; ++slot)
		{
			count += (Present >> slot) & 1u;
		}
		return count;
	}
	[[nodiscard]] bool operator== (const STypeStamps& Other) const noexcept
	{
		if (Present != Other.Present)
		{
			return false;
		}
		for (uint32 slot = 0u; slot < StampConfigurationCount; ++slot)
		{
			if (!(Stamps[slot] == Other.Stamps[slot]))
			{
				return false;
			}
		}
		return true;
	}
};

// The pairs as TYPETABLES (layout 5) and the journal's type names (format 7) store them: a count byte, then per pair in
// configuration order the configuration id byte and the 20 stamp bytes.
inline void AppendTypeStamps (std::vector<uint8>& Out, const STypeStamps& Stamps)
{
	Out.push_back(static_cast<uint8>(Stamps.Count()));
	for (uint32 slot = 0u; slot < StampConfigurationCount; ++slot)
	{
		if ((Stamps.Present & (1u << slot)) != 0u)
		{
			Out.push_back(static_cast<uint8>(slot + 1u));
			Out.insert(Out.end(), Stamps.Stamps[slot].Bytes, Stamps.Stamps[slot].Bytes + hash::SContentHash::Size);
		}
	}
}

// False when the bytes run out. A pair of an id that names no configuration is read and not kept.
inline bool ReadTypeStamps (binary::CByteReader& Reader, STypeStamps& Out)
{
	Out = STypeStamps {};
	uint8 count = 0u;
	if (!Reader.ReadU8(count))
	{
		return false;
	}
	for (uint32 i = 0u; i < count; ++i)
	{
		uint8 id = 0u;
		hash::SContentHash stamp;
		if (!Reader.ReadU8(id) || !Reader.ReadHash(stamp))
		{
			return false;
		}
		Out.Set(static_cast<EStampConfiguration>(id), stamp);
	}
	return true;
}

// The configuration the registry records and checks stamps for: this build's, unless a test chose another
// (SetCodeStampOverridesForTest). Any thread.
[[nodiscard]] FRT_CORE_API EStampConfiguration GetStampConfiguration () noexcept;
/**
 * The type's CodeStamp as decision 9 compares it: its schema record's (the registering module's build for a type whose
 * code closure declares functions - upgraders, computed tags, meta::Validate - zero for every other type and every Core
 * type), unless a test gave the type, or its module, another one. Zero for a type that is not a record type. Any thread
 * that may read the type registry.
 */
[[nodiscard]] FRT_CORE_API hash::SContentHash GetTypeCodeStamp (reflect::TypeId Type) noexcept;
// Recorded's stamp for the running configuration (absent: zero) equals the type's now.
[[nodiscard]] FRT_CORE_API bool IsTypeStampCurrent (const STypeStamps& Recorded, reflect::TypeId Type) noexcept;
// Recorded with the running configuration's pair set to the type's stamp now (removed when that is zero), the others kept.
[[nodiscard]] FRT_CORE_API STypeStamps StampForThisConfiguration (STypeStamps Recorded, reflect::TypeId Type) noexcept;

/**
 * Core-Test only (decision 9's tests, M5 note 21): process-wide, read by every snapshot decode, journal replay and store of
 * the process, so a test sets it while no registry or snapshot load runs (a child process, as a start of another
 * configuration would be). Configuration: the configuration to stamp for (None: this build's). ModuleStamp, when valid:
 * the stamp of every type whose own is valid (another build of its module). TypeStamps: the named types' stamps
 * whatever they declare (a Core type given functions); a zero stamp there removes the type's.
 */
struct SCodeStampTestOverrides
{
	EStampConfiguration Configuration = EStampConfiguration::None;
	hash::SContentHash ModuleStamp;
	std::vector<std::pair<FString, hash::SContentHash>> TypeStamps;
};
FRT_CORE_API void SetCodeStampOverridesForTest (const SCodeStampTestOverrides& Overrides);
FRT_CORE_API void ClearCodeStampOverridesForTest ();

// One key's column: Values (int64 | double bits | bool | NameId | STRINGS id | AssetId64 | row key), Present
// (absent = no value, never zero), MultiValue keys' per-row lists in Multi. MultiRanges and Multi hold rows
// only for a MultiValue key (another key's are empty: Size() 0); Values holds such a row's first item.
struct STagColumn
{
	CPagedColumn<uint64> Values;
	CPagedBitmap PresentBits;
	CPagedColumn<SPoolRange> MultiRanges;
	CPagedPool<uint64> Multi;
};

/**
 * The rows of every record of one type (an asset or a sub-entry), one column per tag key. Records[r] is the
 * row's SRecordId value (a view stamps its revision); Dead marks tombstoned rows, which queries skip.
 */
class CTypeTable
{
public:
	reflect::TypeId Type = reflect::InvalidTypeId;   // reflected; Invalid: no table was made for this index yet
	uint64 TagSchemaHash = 0u;                       // ComputeTagSchemaHash(Type) when the keys were taken (AssetTypes.h)
	// Each configuration's CodeStamp its tags were gathered under (decision 9): the running one's set when the table is
	// made, the others' carried from the table it replaces, the snapshot it was adopted from or the pending type it binds.
	STypeStamps Stamps;
	bool bBound = true;                              // false from its module's ReleaseTypes until the type is bound again
	CPagedColumn<uint32> Records;
	CPagedBitmap Dead;
	std::vector<STagKeyDesc> Keys;
	std::vector<STagColumn> Columns;      // Columns[k] belongs to Keys[k]
	uint32 LiveRows = 0u;
};

/**
 * The records the store holds for reflected types this process does not know (RegistryDelta.h SPendingType): each
 * type's name and TagSchemaHash, and per record (asset id64 of the record or of the sub-entry) its tags by key name,
 * until RefreshTypeTables binds them. Replaced whole when it changes (rare: snapshots and journals of another module).
 *
 * The store marks a pending entry's row Schemaless | StaleTags, and its record's row StaleTags while a sub-entry is
 * pending. Those marks are the store's own and go when the entry binds; the same flags an entry was stored with (a
 * record a snapshot holds StaleTags: deferred computed tags, a dropped table) are its producer's and stay. Added keeps
 * what the store added, per row, so that binding and ExportImage take away exactly that.
 */
struct SPendingTypeTags
{
	struct SEntry
	{
		uint32 Type = 0u;                                // index into Types
		bool bSubEntry = false;
		std::vector<STagDecl> Tags;
	};
	std::vector<SPendingType> Types;
	// By Types index (may be shorter: none): the (configuration id, CodeStamp) pairs the type's snapshot table carried
	// (decision 9), checked when the type binds and written back by ExportImage. A journal's pending names carry none.
	std::vector<STypeStamps> Stamps;
	std::unordered_map<uint64, SEntry> Entries;          // by AssetId64
	// By AssetId64 of a record or sub-entry row: the flags (Schemaless, StaleTags) the store added because the row or,
	// for a record, one of its sub-entries is pending, that the row's producer did not set. Absent: none.
	std::unordered_map<uint64, ERecordFlags> Added;
	// By AssetId64 of a table record: the name of its row type (SRecordUpsert::PendingRowType) while this process lacks it.
	// It needs no schema hash: the column says only which type the rows are of.
	std::unordered_map<uint64, FString> RowTypes;

	[[nodiscard]] bool IsEmpty () const noexcept { return Entries.empty() && RowTypes.empty(); }
};

// The flags the store added to a row (record or sub-entry, by AssetId64) for pending types (SPendingTypeTags::Added).
[[nodiscard]] inline ERecordFlags GetPendingAddedFlags (const SPendingTypeTags* Pending, uint64 Id64) noexcept
{
	if (Pending == nullptr)
	{
		return ERecordFlags {};
	}
	const auto it = Pending->Added.find(Id64);
	return it != Pending->Added.end() ? it->second : ERecordFlags {};
}


// ---------------- Primary names and row referrers (§5.2, §10.2; M5) ----------------

/**
 * The per-commit primary directory (§10.1's core, decision 18): one entry per live record that has a primary alias - its
 * asset type's PrimaryAlias (frt.DataTable "DataTable", frt.InputActionMap "InputMap"), else its reflected type's
 * (meta::Primary("Weapon")) - and its name (GetPrimaryNameId: the producer's PrimaryName, else the record's stem $Name,
 * §10.2). Found through SRegistryIndices::PrimaryByName by HashPrimaryKey of the two under the portable fold, so
 * `Weapon:rifle` finds `Weapon:Rifle`; two live entries equal under the fold are a duplicate (NAME001), and neither
 * resolves by name. Record InvalidRow: a removed entry (its record went or lost its alias; garbage, few). The names the
 * records had before are beside it, in SFormerNameTable.
 */
struct SPrimaryTable
{
	CPagedColumn<uint32> Record;                          // ASSETS row, InvalidRow = removed
	CPagedColumn<uint32> Alias;                           // NAMES
	CPagedColumn<uint32> Name;                            // NAMES
	uint32 Live = 0u;
};

/**
 * The former primary names (§10.2): one entry per live record with a primary alias and distinct name it had before - from
 * its meta's FormerNames, or from the id ledger (SIdLedgerName) for a name the meta no longer lists - except a name equal
 * to its current one under the portable fold, which is no other name. The entries are claims, found like the current names
 * (FormerNamesByName, HashPrimaryKey); ResolvePrimaryName alone decides which claim holds. Record InvalidRow: a removed
 * entry (garbage, few).
 */
enum class EFormerNameSource : uint8 { Meta, Ledger };
struct SFormerNameTable
{
	CPagedColumn<uint32> Record;                          // ASSETS row, InvalidRow = removed
	CPagedColumn<uint32> Alias;                           // NAMES: the record's alias (a former name is one of that alias)
	CPagedColumn<uint32> Name;                            // NAMES
	CPagedColumn<EFormerNameSource> Source;
	uint32 Live = 0u;
};

/**
 * Per table row, how many records reference it (§5.2 "RowId -> referrer count", for "used by 3" and the delete dialog):
 * the distinct (referencing record or sub-entry, table row) pairs among the resolved live edges that name a row (Row
 * edges, and name targets "DataTable:T#Row"). Entries are keyed by the table's ASSETS row and the RowId (SubId), so
 * they survive CompactTables; an entry whose count fell to 0 stays (its row may come back) until a load rebuilds them.
 */
struct SRowReferrerTable
{
	CPagedColumn<uint32> Table;                           // ASSETS row of the table record
	CPagedColumn<uint64> RowId;                           // the row's SubId
	CPagedColumn<uint32> Count;
};

[[nodiscard]] inline uint64 HashPrimaryKey (FStringView Alias, FStringView Name) noexcept
{
	return MixRegistryKey(HashPortable(Alias) * 0x9E3779B97F4A7C15ull ^ HashPortable(Name));
}

[[nodiscard]] inline uint64 HashRowKey (uint32 TableRow, uint64 RowId) noexcept
{
	return MixRegistryKey(RowId ^ (static_cast<uint64>(TableRow) * 0xC2B2AE3D27D4EB4Full));
}


// ---------------- Problems ----------------

using FProblemList = std::shared_ptr<const std::vector<SDiagnostic>>;
inline constexpr uint32 ProblemSourceCount = 6u;   // EProblemSource
static_assert(ProblemSourceCount == static_cast<uint32>(EProblemSource::Lifecycle) + 1u, "a list per EProblemSource");

// Per (subject, source) lists (RegistryDelta.h). A subject row is never removed; its lists empty instead.
struct SProblemTables
{
	CPagedColumn<uint32> Subject;                          // PATHS
	CPagedColumn<FProblemList> Lists[ProblemSourceCount];  // null = empty
	CPagedHashIndex BySubject;                             // HashExact(subject)
};


// ---------------- Indices ----------------

struct SRegistryIndices
{
	CPagedHashIndex FilesByPath;              // FILES, the mount's rule (HashMountRule); equal rows coexist
	CPagedHashIndex FilesByPortablePath;      // FILES, HashPortable (companions, PATH001 checks)
	CPagedHashIndex FoldersByPath;            // FOLDERS, the mount's rule
	CPagedHashIndex FoldersByPortablePath;    // FOLDERS, HashPortable (queries' dir:)
	CPagedHashIndex RecordsByPortablePath;    // ASSETS, HashPortable of the file path; several records per key
	CPagedHashIndex RecordsByGuid { 4u };     // ASSETS, HashGuid; at most half full: Find(SAssetId) visits every match
	CPagedHashIndex RecordsById64;            // ASSETS and SUBENTRY: AssetId64 -> SRecordId value
	CPagedHashIndex Aliases;                  // HashAliasKey(alias id) -> SRegistryTables::AliasEntries index (§5.2, M4)
	CPagedHashIndex RecordsByFormerPath;      // ASSETS, HashPortable of each former path; several records per key
	CPagedHashIndex MetaCopiesByGuid;         // METAS rows, HashGuid
	CPagedHashIndex TombstonesByGuid;         // TOMBSTONES rows, HashGuid
	CPagedHashIndex PrimaryByName;            // SPrimaryTable rows, HashPrimaryKey(alias, name) (M5)
	CPagedHashIndex PrimaryByRecord;          // SPrimaryTable rows, MixRegistryKey(ASSETS row) (M5)
	CPagedHashIndex FormerNamesByName;        // SFormerNameTable rows, HashPrimaryKey(alias, former name)
	CPagedHashIndex FormerNamesByRecord;      // SFormerNameTable rows, MixRegistryKey(ASSETS row)
	CPagedHashIndex RowReferrersByRow;        // SRowReferrerTable rows, HashRowKey(table row, RowId) (M5)
	// SUBENTRY rows whose key does not give their RowId (IsUnderivedRow: a `$id` pin, a CSV row renamed through the
	// meta's SubAssets.Renamed), HashRowKey(owner's ASSETS row, MakeRowId(key)): FindTableRow finds any row by its key
	// in two probes (the derived RowId, then this) with no scan of the table (M5). Few entries: rows are derived.
	CPagedHashIndex UnderivedRowsByKey;
};

// A sub-entry that is a table row (its label holds no ':', §3.6) whose RowId is not MakeRowId(label): it goes into
// SRegistryIndices::UnderivedRowsByKey. Defined in RegistryView.cpp.
[[nodiscard]] FRT_CORE_API bool IsUnderivedRow (FStringView Label, uint64 SubId) noexcept;


// ---------------- The view's tables ----------------

struct SRegistryTables
{
	uint64 Revision = 0u;
	std::shared_ptr<const std::vector<SMountRow>> Mounts;        // indexed by MountId
	std::shared_ptr<const std::vector<FString>> Importers;       // the importer-name table (ASSETS::Importer)

	CNamePool Names;
	CTextPool Strings;
	CStringPool Paths;                                           // file, folder, target, subject and companion paths

	SFilesTable Files;
	SFoldersTable Folders;
	SRuleFilesTable RuleFiles;
	SAssetsTable Assets;
	SSubEntryTable SubEntries;
	CPagedPool<uint32> Labels;                                   // NameId | RuleLabelBit
	CPagedPool<uint32> Companions;                               // PATHS ids
	SGraphTables Graph;
	std::vector<CTypeTable> Types;                               // indexed by reflected TypeId; grown on first use
	std::shared_ptr<const SPendingTypeTags> Pending;             // null: none
	SProblemTables Problems;
	CPagedColumn<SAliasEntry> AliasEntries;
	CPagedPool<uint32> FormerPaths;                              // PATHS ids
	CPagedPool<uint32> FormerNames;                              // NAMES ids, as the metas list them
	CPagedPool<SBundleRow> Bundles;
	SRedirectsTable Redirects;
	SMetaCopiesTable MetaCopies;
	// METAS bytes (raw, not UTF-8 checked): compressed blocks, the last one open while MetaOpenFill < its RawSize.
	std::vector<std::shared_ptr<const SMetaBlock>> MetaBlocks;
	uint32 MetaOpenFill = 0u;                                    // bytes of the open block in use (this view's)
	uint64 MetaRawBytes = 0u;                                    // raw bytes of every copy in a block, dead ones too
	STombstonesTable Tombstones;
	SPrimaryTable Primaries;                                     // derived per commit and at load, never persisted (M5)
	SFormerNameTable FormerPrimaries;                            // derived per commit and at load, never persisted
	SRowReferrerTable RowReferrers;                              // derived per commit and at load, never persisted (M5)
	SRegistryIndices Indices;

	uint32 LiveMetaCopies = 0u;
	uint32 LiveTombstones = 0u;
	uint32 LiveFiles = 0u;
	uint32 LiveMetaFiles = 0u;                                   // of LiveFiles, rows of class Meta (BaseClass): not in GetFileCount
	uint32 LiveFolders = 0u;
	uint32 LiveRuleFiles = 0u;
	uint32 LiveRecords = 0u;
	uint32 LiveSubEntries = 0u;
	// Items of Labels, Companions, the type tables' Multi pools, STRINGS, AliasEntries, FormerPaths, FormerNames, Bundles
	// and the REDIRECTS rows that no live row uses any more (replaced lists, dead rows' values): what
	// CRegistryStore::CompactTables reclaims, with dead METAS and TOMBSTONES rows and the MetaBytes of replaced or
	// removed copies.
	uint32 GarbagePoolItems = 0u;
	uint64 GarbageMetaBytes = 0u;
};

inline constexpr uint32 RuleLabelBit = 1u << 31u;   // SRegistryTables::Labels: a rule label (Assets.yml), else authored

// The tables of a view (a free function so the view's public API stays §5.7's).
[[nodiscard]] FRT_CORE_API const SRegistryTables& GetTables (const CRegistryView& View) noexcept;

// The pending tags (SPendingTypeTags) of the record or sub-entry whose AssetId64 is Id64; null when it has none.
[[nodiscard]] inline const SPendingTypeTags::SEntry* FindPendingTags (const SRegistryTables& Tables, uint64 Id64) noexcept
{
	if (Tables.Pending == nullptr)
	{
		return nullptr;
	}
	const auto it = Tables.Pending->Entries.find(Id64);
	return it != Tables.Pending->Entries.end() ? &it->second : nullptr;
}

// The name of a table record's row type while this process lacks it (SPendingTypeTags::RowTypes); empty for none.
[[nodiscard]] inline FStringView FindPendingRowType (const SRegistryTables& Tables, uint64 Id64) noexcept
{
	if (Tables.Pending == nullptr)
	{
		return {};
	}
	const auto it = Tables.Pending->RowTypes.find(Id64);
	return it != Tables.Pending->RowTypes.end() ? it->second.View() : FStringView();
}

// The type table of a reflected type; null while the store has made none for it (no record of that type yet).
[[nodiscard]] inline const CTypeTable* FindTypeTable (const SRegistryTables& Tables, reflect::TypeId Type) noexcept
{
	return Type < Tables.Types.size() && Tables.Types[Type].Type == Type ? &Tables.Types[Type] : nullptr;
}

// The order SFilesTable::PathRank keeps: folded path bytes, then path bytes, then the row (two live files never
// share a path; the row only makes the order total). < 0, 0, > 0.
[[nodiscard]] inline int32 CompareFileOrder (const SRegistryTables& Tables, uint32 A, uint32 B) noexcept;

// A live FILES row's mount path folded (FString::FoldCase), for caseless substring search over whole paths
// ("Textures/T_Rock" crosses a '/') without folding per query. Paths never change, so neither does this.
[[nodiscard]] inline FStringView GetFoldedFilePath (const SRegistryTables& Tables, uint32 FileRow) noexcept
{
	return Tables.Paths.Resolve(Tables.Files.FoldedPath[FileRow]);
}

// A FILES row's leaf name: its NAMES entry, or for a meta sharing its source's bytes the last segment of its path.
[[nodiscard]] inline FStringView GetFileLeafName (const SRegistryTables& Tables, uint32 FileRow) noexcept
{
	const uint32 name = Tables.Files.LeafName[FileRow];
	return (name & SharedMetaLeafBit) == 0u ? Tables.Names.Get(name) : GetMountPathLeaf(Tables.Paths.Get(Tables.Files.Path[FileRow]));
}

// The source row a meta's FILES row shares its bytes with (SFilesTable), else InvalidRow. The row may have been removed.
[[nodiscard]] inline uint32 GetSharedMetaSource (const SRegistryTables& Tables, uint32 FileRow) noexcept
{
	const uint32 name = Tables.Files.LeafName[FileRow];
	return (name & SharedMetaLeafBit) != 0u ? name & ~SharedMetaLeafBit : InvalidRow;
}

inline int32 CompareFileOrder (const SRegistryTables& Tables, uint32 A, uint32 B) noexcept
{
	int32 compared = GetFoldedFilePath(Tables, A).Compare(GetFoldedFilePath(Tables, B));
	if (compared == 0)
	{
		compared = Tables.Paths.Get(Tables.Files.Path[A]).Compare(Tables.Paths.Get(Tables.Files.Path[B]));
	}
	return compared != 0 ? compared : (A < B ? -1 : (A > B ? 1 : 0));
}

/**
 * Of two live asset rows with one GUID (a copy of a file and its meta, until the lifecycle gives the copy its own), the
 * one every lookup by id answers (§4.8: the would-be winner, when committed facts are unknown): the one whose file
 * comes first in CompareFileOrder, the smallest folded path. Current InvalidRow: none chosen yet.
 */
[[nodiscard]] inline bool IsPreferredGuidRow (const SRegistryTables& Tables, uint32 Candidate, uint32 Current) noexcept
{
	return Current == InvalidRow || CompareFileOrder(Tables, Tables.Assets.File[Candidate], Tables.Assets.File[Current]) < 0;
}

// The order SSubEntryTable::LabelRank keeps among one record's sub-entries: folded label bytes, label bytes, row.
[[nodiscard]] inline bool LessSubEntryLabel (const SRegistryTables& Tables, uint32 A, uint32 B) noexcept
{
	const uint32 keyA = Tables.SubEntries.Key[A];
	const uint32 keyB = Tables.SubEntries.Key[B];
	if (keyA != keyB)
	{
		const int32 folded = Tables.Names.GetFolded(keyA).Compare(Tables.Names.GetFolded(keyB));
		if (folded != 0)
		{
			return folded < 0;
		}
		const int32 raw = Tables.Names.Get(keyA).Compare(Tables.Names.Get(keyB));
		if (raw != 0)
		{
			return raw < 0;
		}
	}
	return A < B;
}




// ---------------- Lookups over the tables (no allocation) ----------------

// The mount with that name (exact bytes), or null.
[[nodiscard]] FRT_CORE_API const SMountRow* FindMountRow (const SRegistryTables& Tables, FStringView Name) noexcept;
// The mount a mount path names (its first segment), or null.
[[nodiscard]] FRT_CORE_API const SMountRow* FindMountRowForPath (const SRegistryTables& Tables, FStringView MountPath) noexcept;

// The FILES row spelled exactly so (byte-exact), or InvalidRow.
[[nodiscard]] FRT_CORE_API uint32 FindFileRowExact (const SRegistryTables& Tables, FStringView MountPath) noexcept;
// The FILES row the OS means: byte-exact first, else the single row equal under the mount's rule; InvalidRow
// when none or several (a case-sensitive directory inside a case-insensitive mount holds both spellings).
[[nodiscard]] FRT_CORE_API uint32 FindFileRow (const SRegistryTables& Tables, FStringView MountPath) noexcept;
// The same for FOLDERS (a mount root included).
[[nodiscard]] FRT_CORE_API uint32 FindFolderRowExact (const SRegistryTables& Tables, FStringView MountPath) noexcept;
[[nodiscard]] FRT_CORE_API uint32 FindFolderRow (const SRegistryTables& Tables, FStringView MountPath) noexcept;
// Folders equal to MountPath under the portable fold (queries' dir:); returns how many, the first in OutRow.
FRT_CORE_API uint32 FindFolderRowsPortable (const SRegistryTables& Tables, FStringView MountPath, uint32& OutRow) noexcept;

// Live records whose file path equals FileMountPath under the portable fold: how many there are, and the
// one with the lowest row in OutRow (InvalidRow when none).
FRT_CORE_API uint32 FindRecordRowsPortable (const SRegistryTables& Tables, FStringView FileMountPath, uint32& OutRow) noexcept;
// The same with HashPortable(FileMountPath) given.
FRT_CORE_API uint32 FindRecordRowsPortableHashed (const SRegistryTables& Tables, FStringView FileMountPath, uint64 PortableHash, uint32& OutRow) noexcept;
// The SRecordId value with that AssetId64 (asset or sub-entry), or InvalidRow.
[[nodiscard]] FRT_CORE_API uint32 FindRecordValueById64 (const SRegistryTables& Tables, uint64 AssetId64) noexcept;
// The sub-entry row of an ASSETS row with that SubId, or InvalidRow.
[[nodiscard]] FRT_CORE_API uint32 FindSubEntryRow (const SRegistryTables& Tables, uint32 AssetRow, uint64 SubId) noexcept;
// The sub-entry row of the imported sub-asset that Label (one with a ':') names in an ASSETS row: the one with the label's id
// (a renamed sub-asset keeps its old label's), else the one of that very label, else the single one equal to it under the
// portable fold. InvalidRow when there is none, or when several differ only in case. The one rule of "path#label", for a
// lookup (CRegistryView::FindByPath) and for an edge's target alike; a table row's key has its own (FindTableRow).
[[nodiscard]] uint32 FindSubAssetRow (const SRegistryTables& Tables, uint32 AssetRow, FStringView Label) noexcept;
// Whether the sub-entry that Label led to has that label in another spelling (REF006, as for a file's path); false where
// Label is the one it had before a rename.
[[nodiscard]] inline bool IsLabelRespelled (const SRegistryTables& Tables, uint32 SubRow, FStringView Label) noexcept
{
	const FStringView key = Tables.Names.Get(Tables.SubEntries.Key[SubRow]);
	return key != Label && EqualPortable(key, Label);
}

// A row's field path without its "Rows.<key>" or "Defaults" head (bRowSource: the path of a row's or a table default's
// field, in its row type); any other path as it is.
[[nodiscard]] FRT_CORE_API FStringView StripRowFieldHead (FStringView FieldPath, bool bRowSource) noexcept;
// The same for the path of a row whose key is known: a key may hold dots ("Rows.Cal.50.Icon" is the field Icon of the row
// "Cal.50"), which the path alone does not tell. A path under another key is read as above, by its first dot.
[[nodiscard]] FRT_CORE_API FStringView StripRowFieldHead (FStringView FieldPath, bool bRowSource, FStringView RowKey) noexcept;
/**
 * The reference field of Type that a field path names (StripRowFieldHead's for a row), read as the gatherer writes one: the
 * fields in order, an array's index or a keyed array's or a map's key after the container it is in, to the reference or to
 * an element of it ("Decals.0"). A key is never taken for a field: "Parts.Icon.Mesh" is the field Parts.Mesh under the key
 * "Icon". A key may hold dots; where a path can then be read in two ways ("Parts.A.Skin.Icon": Parts.Skin.Icon under "A", or
 * Parts.Icon under "A.Skin"), the reading with the fewest characters in keys counts. A path no reference spells whole - of a
 * struct inside itself, whose walk stops where it repeats, or one written without its indices - is matched by its field
 * names alone, whatever stands between them. Null when none matches.
 */
[[nodiscard]] FRT_CORE_API const reflect::SReferenceInfo* FindReferenceField (const reflect::STypeInfo& Type, FStringView FieldPath);
/**
 * The type an edge's reference field names (SReferenceInfo::Target), from the field path the edge records and the type
 * that declares it (the record's type, or a row's row type with bRowSource): what the gatherer sets SEdgeDecl::
 * ExpectedType to. InvalidTypeId when the type is not bound or no reference field matches. The decodes call it for a
 * declared edge whose stored expected type this process cannot name (a snapshot or journal written where the type was
 * missing), and binding a pending record does for its edges, so REF003 and DATA005 see the type again.
 */
[[nodiscard]] FRT_CORE_API reflect::TypeId FindReferenceTarget (reflect::TypeId SourceType, FStringView FieldPath, bool bRowSource);
// The same for the path of a row whose key is known (StripRowFieldHead).
[[nodiscard]] FRT_CORE_API reflect::TypeId FindReferenceTarget (reflect::TypeId SourceType, FStringView FieldPath, bool bRowSource, FStringView RowKey);
// FindReferenceTarget for each declared edge of a decoded record that holds no expected type (its row's type for an edge
// from a sub-entry): what a snapshot's or a journal's decode calls once a record's types resolve.
FRT_CORE_API void RestoreExpectedTypes (SRecordUpsert& Record);
/**
 * A gathered record's bundle members (SRecordUpsert::Bundles) from its edges: each edge a bundle holds
 * (EDepFlags::Bundle, not of an EditorOnly field) with the bundle its reference field declares (SReferenceInfo::Bundle,
 * inherited by nested fields), in the spelling of the type's first declaration (GetDeclaredBundles). An edge from a table's
 * row reads the row type. The edge alone keeps no name: SEdgeDecl and SAnalyzeResult are pinned layouts, and the field path
 * gives the name back. A type that is not primary gets its rows too, though nothing reads them (GetBundleRows): no hash
 * gathers a record again when its type becomes primary, so they must be there already.
 */
FRT_CORE_API void SetBundleDecls (SRecordUpsert& Record);

// The subject row of a problem subject, or InvalidRow.
[[nodiscard]] FRT_CORE_API uint32 FindProblemSubject (const SRegistryTables& Tables, FStringView Subject) noexcept;

// Live records with FileMountPath among their FormerPaths (portable fold): how many, and in OutRow the one whose file
// comes first in CompareFileOrder (InvalidRow when none). PortableHash: HashPortable(FileMountPath).
FRT_CORE_API uint32 FindRecordRowsByFormerPath (const SRegistryTables& Tables, FStringView FileMountPath, uint64 PortableHash, uint32& OutRow) noexcept;
/**
 * The alias index (§5.2): the record an alias names for Id, and the SubId it resolves to. An alias of exactly Id (a
 * renamed sub-asset, or a consolidated main asset) first, else one of {Id.Guid, 0} (a consolidated GUID: OutSub =
 * Id.SubId). Several records claiming one alias: the one whose file comes first in CompareFileOrder. The id ledger's
 * entry for an id is in the index only while no record claims that id (SIdLedgerAlias). False: none.
 */
FRT_CORE_API bool ResolveAlias (const SRegistryTables& Tables, const SAssetId& Id, uint32& OutRow, uint64& OutSub) noexcept;
/**
 * What a reference by Id leads to, as FindRecordValueById64 gives it (InvalidRow: nothing). The record that has the GUID now, the
 * preferred one of several, answers for its entries alone, the renamed ones by an alias of theirs too; only when none has it do
 * the aliases lead to another record. The one rule for the validators' lookups (validation::MakeViewLookup) and for whether what
 * they saw still holds (CRegistryStore), beside ResolveTarget, which also says how a target resolved.
 */
[[nodiscard]] inline uint32 FindReferencedValue (const SRegistryTables& Tables, const SAssetId& Id) noexcept
{
	uint32 holder = InvalidRow;
	Tables.Indices.RecordsByGuid.ForEach(HashGuid(Id.Guid), [&] (uint32 Row)
	{
		if (Tables.Assets.File[Row] != InvalidRow && Tables.Assets.Guid[Row] == Id.Guid && IsPreferredGuidRow(Tables, Row, holder))
		{
			holder = Row;
		}
		return true;
	});
	uint32 entry = Id.SubId != 0u && holder != InvalidRow ? FindSubEntryRow(Tables, holder, Id.SubId) : InvalidRow;
	uint32 aliased = InvalidRow;
	uint64 aliasedSub = 0u;
	if ((Id.SubId != 0u ? entry : holder) == InvalidRow && ResolveAlias(Tables, Id, aliased, aliasedSub) && (holder == InvalidRow || holder == aliased))
	{
		holder = aliased;
		entry = Id.SubId != 0u ? FindSubEntryRow(Tables, aliased, aliasedSub) : InvalidRow;
	}
	return Id.SubId == 0u ? holder : entry != InvalidRow ? SubEntryBit | entry : InvalidRow;
}
// The SubId a resolved target names in its record: TargetSub, or for a Guid target resolved through an alias the SubId
// the alias maps it to (ResolveAlias, so what a lookup by the id finds), under the record's own GUID or a former one.
[[nodiscard]] FRT_CORE_API uint64 GetResolvedSub (const SRegistryTables& Tables, const STargetRow& Target) noexcept;
// The METAS and TOMBSTONES row of a GUID, or InvalidRow.
[[nodiscard]] FRT_CORE_API uint32 FindMetaCopyRow (const SRegistryTables& Tables, const SGuid& Guid) noexcept;

/**
 * METAS blocks (SMetaBlock). ReadMetaBytes copies the Ref.Size bytes of a copy into Out, decompressing its block (about
 * 50 us); each thread keeps the last block it decompressed, so reading the copies of one block in a row costs one. False
 * (Out cleared) when Ref lies outside its block or the block does not decompress. ReadMetaBlock gives a block's raw
 * bytes (OpenFill of them for the open block). MakeMetaBlock compresses raw bytes into a block of its own.
 */
FRT_CORE_API bool ReadMetaBytes (const SRegistryTables& Tables, const SMetaBytesRef& Ref, std::vector<uint8>& Out);
FRT_CORE_API bool ReadMetaBlock (const SMetaBlock& Block, uint32 OpenFill, std::vector<uint8>& Out);
[[nodiscard]] FRT_CORE_API std::shared_ptr<const SMetaBlock> MakeMetaBlock (std::span<const uint8> Raw);
// A block made from a frame as a snapshot holds it (its bytes copied), with a serial of its own.
[[nodiscard]] FRT_CORE_API std::shared_ptr<const SMetaBlock> MakeMetaBlockFromFrame (std::span<const uint8> Frame, uint32 RawSize);
// An open block of Capacity raw bytes (the store fills it).
[[nodiscard]] FRT_CORE_API std::shared_ptr<const SMetaBlock> MakeOpenMetaBlock (uint32 Capacity);
// Whether a table compaction or a snapshot write keeps a block as it is, rather than packing its live copies anew: a
// compressed block of at least half a block whose live copies hold more than three quarters of its bytes. Strictly
// more, so the garbage kept blocks leave stays under a quarter of METAS and never makes the next compaction due alone.
[[nodiscard]] inline bool KeepsMetaBlock (const SMetaBlock& Block, uint64 LiveBytes) noexcept
{
	return Block.bCompressed && Block.RawSize >= MetaBlockBytes / 2u && LiveBytes * 4u > static_cast<uint64>(Block.RawSize) * 3u;
}

// The bytes a block keeps resident (§5.11): its frame, or the open block's capacity.
[[nodiscard]] inline uint64 GetMetaBlockResidentBytes (const SMetaBlock& Block) noexcept
{
	return sizeof(SMetaBlock) + (Block.bCompressed ? Block.Size : Block.RawSize);
}
[[nodiscard]] FRT_CORE_API uint32 FindTombstoneRow (const SRegistryTables& Tables, const SGuid& Guid) noexcept;

/**
 * Primary names and rows (§10.2, decision 18; M5). SplitPrimaryText splits "Alias:Name" or "Alias:Name#Row" (the text
 * form of SPrimaryAssetId and of a row reference, §4.4): the alias ends at the first ':', a row key follows the last '#'
 * (row keys hold neither, §3.6); false when there is no ':' or a part is empty. GetPrimaryAlias: the alias a record of
 * those types is addressed by - the asset type's PrimaryAlias, else the reflected type's - empty for none.
 */
[[nodiscard]] FRT_CORE_API bool SplitPrimaryText (FStringView Text, FStringView& OutAlias, FStringView& OutName, FStringView& OutRow) noexcept;
[[nodiscard]] FRT_CORE_API FStringView GetPrimaryAlias (EAssetTypeIndex AssetType, reflect::TypeId Type) noexcept;
// Live SPrimaryTable entries named Alias:Name under the portable fold: how many, and in OutRow the ASSETS row of the one
// with the lowest entry row (InvalidRow when none). More than one is a NAME001 duplicate: no lookup resolves it.
FRT_CORE_API uint32 FindPrimaryRows (const SRegistryTables& Tables, FStringView Alias, FStringView Name, uint32& OutRow) noexcept;
// The live SPrimaryTable row of an ASSETS row, or InvalidRow.
[[nodiscard]] FRT_CORE_API uint32 FindPrimaryEntry (const SRegistryTables& Tables, uint32 AssetRow) noexcept;
// What a primary asset is called (NAMES): the name its producer stored, else its file's stem (§10.2). The one place that
// says so: the store's directory, the view and the cook ask it (GetPrimaryName in RegistryRecords.h gives the text).
[[nodiscard]] inline uint32 GetPrimaryNameId (const SRegistryTables& Tables, uint32 AssetRow) noexcept
{
	const uint32 stored = Tables.Assets.PrimaryName[AssetRow];
	return stored != InvalidRow ? stored : Tables.Assets.Name[AssetRow];
}

/**
 * The record Alias:Name names (§10.2), over the whole registry, shipped or not: what every lookup by primary name asks -
 * the catalog, the text references (ResolveTarget) and the cook, so that a package never finds a name dev refuses.
 *
 * - A record whose current name it is, when exactly one has it. Two or more are NAME001 duplicates: nothing.
 * - Else the one record that had the name before (SFormerNameTable), whatever its cook rule: bFormer, a redirect (REF006).
 *   Two or more records claiming it: nothing (NAME003). One step, no chain: the former name's record is the answer, and
 *   its own current name is never looked up again as anybody's former one.
 */
struct SPrimaryNameMatch
{
	uint32 Row = InvalidRow;            // the ASSETS row it names; InvalidRow: none
	uint32 LiveCount = 0u;              // records whose current name it is
	uint32 FormerCount = 0u;            // records that had it before
	bool bFormer = false;               // Row holds it as a former name
	EFormerNameSource Source = EFormerNameSource::Meta;   // bFormer: where that claim comes from
};
// "its meta's FormerNames" or "the id ledger", for the messages.
[[nodiscard]] inline FStringView DescribeFormerNameSource (EFormerNameSource Source) noexcept
{
	return Source == EFormerNameSource::Meta ? FStringView("its meta's FormerNames") : FStringView("the id ledger");
}
[[nodiscard]] FRT_CORE_API SPrimaryNameMatch ResolvePrimaryName (const SRegistryTables& Tables, FStringView Alias, FStringView Name) noexcept;
// The SUBENTRY row of a table record's row by its key, byte for byte (row keys are case-sensitive, §3.6): by its derived
// RowId, else through UnderivedRowsByKey (a pinned or renamed row); InvalidRow for none, and for a key holding ':' (an
// imported sub-asset's label, never a row's). Two hash probes at most, whatever the table's size.
[[nodiscard]] FRT_CORE_API uint32 FindTableRow (const SRegistryTables& Tables, uint32 TableRow, FStringView Key) noexcept;
// The rule a row's key resolves by everywhere (the catalog, text references, CDataTable::FindByKey): FindTableRow's row, else
// the row whose RowId is the key's own id, MakeRowId(Key) - a renamed row's pin keeps the id of the key it had
// (bOutRedirected). A row that has the key now always wins over one that had it.
[[nodiscard]] FRT_CORE_API uint32 FindTableRowRedirected (const SRegistryTables& Tables, uint32 TableRow, FStringView Key, bool& bOutRedirected) noexcept;
// The bundle members of a live record in SRegistryTables::Bundles: none unless it is a primary asset (§10.3).
[[nodiscard]] FRT_CORE_API SPoolRange GetBundleRows (const SRegistryTables& Tables, uint32 AssetRow) noexcept;
// SRowReferrerTable's count for (table, RowId); 0 for none.
[[nodiscard]] FRT_CORE_API uint32 GetRowReferrerCount (const SRegistryTables& Tables, uint32 TableRow, uint64 RowId) noexcept;
// The SubId of a table row's key when no pin overrides it: MakeSubId("row:" + Key) (§4.3).
[[nodiscard]] FRT_CORE_API uint64 MakeRowId (FStringView Key) noexcept;

// The SUBENTRY row an edge of the ASSETS row AssetRow comes from, or InvalidRow for the record itself.
[[nodiscard]] inline uint32 GetEdgeSourceSub (const SRegistryTables& Tables, uint32 AssetRow, const SEdgeRow& Edge) noexcept
{
	return Edge.FromSub != 0u ? Tables.Assets.FirstSub[AssetRow] + Edge.FromSub - 1u : InvalidRow;
}

// The SubId of that sub-entry (SEdgeDecl::FromSub), 0 for the record.
[[nodiscard]] inline uint64 GetEdgeFromSubId (const SRegistryTables& Tables, uint32 AssetRow, const SEdgeRow& Edge) noexcept
{
	const uint32 sub = GetEdgeSourceSub(Tables, AssetRow, Edge);
	return sub != InvalidRow ? Tables.SubEntries.SubId[sub] : 0u;
}

// True when the edge Edge (OverflowEdgeBit | index, or a base index) is still one of Source's live edges.
[[nodiscard]] FRT_CORE_API bool IsEdgeLive (const SRegistryTables& Tables, uint32 Source, uint32 Edge) noexcept;
[[nodiscard]] FRT_CORE_API const SEdgeRow& GetEdgeRow (const SRegistryTables& Tables, uint32 Edge) noexcept;

// Visit(uint32 EdgeRef) for every live edge of an ASSETS row, in declaration order (EdgeRef as in IsEdgeLive).
template <typename TVisit>
void ForEachLiveEdge (const SRegistryTables& Tables, uint32 AssetRow, TVisit&& Visit)
{
	const SAssetsTable& assets = Tables.Assets;
	if (!assets.BaseEdgesMasked.Test(AssetRow))
	{
		const SPoolRange base = assets.BaseEdges[AssetRow];
		for (uint32 i = 0u; i < base.Count; ++i)
		{
			Visit(base.Begin + i);
		}
	}
	const SPoolRange overflow = assets.OverflowEdges[AssetRow];
	for (uint32 i = 0u; i < overflow.Count; ++i)
	{
		Visit(OverflowEdgeBit | (overflow.Begin + i));
	}
}

// Visit(const SReverseEdge&) for every live reverse entry of a TARGETS row.
template <typename TVisit>
void ForEachLiveReverseEdge (const SRegistryTables& Tables, uint32 TargetRow, TVisit&& Visit)
{
	const SGraphTables& graph = Tables.Graph;
	if (TargetRow < graph.BaseReverse.Size())
	{
		const SPoolRange range = graph.BaseReverse[TargetRow];
		for (uint32 i = 0u; i < range.Count; ++i)
		{
			const SReverseEdge& entry = graph.BaseReverseEdges[range.Begin + i];
			if (IsEdgeLive(Tables, entry.Source, entry.Edge))
			{
				Visit(entry);
			}
		}
	}
	for (uint32 node = graph.OverflowReverseHead[TargetRow]; node != InvalidRow; node = graph.OverflowReverseEdges[node].Next)
	{
		const SOverflowReverseEdge& entry = graph.OverflowReverseEdges[node];
		if (IsEdgeLive(Tables, entry.Source, entry.Edge))
		{
			Visit(SReverseEdge { entry.Source, entry.Edge });
		}
	}
}


// ---------------- Memory ----------------

// Resident bytes of a view (every page, pool and index it keeps alive), per table (§5.11).
struct SRegistryMemoryStats
{
	uint64 Files = 0u;
	uint64 Folders = 0u;
	uint64 RuleFiles = 0u;
	uint64 Assets = 0u;
	uint64 SubEntries = 0u;
	uint64 TypeTables = 0u;
	uint64 Graph = 0u;
	uint64 Names = 0u;
	uint64 Strings = 0u;          // STRINGS and the path pool
	uint64 Labels = 0u;           // labels and companions
	uint64 Problems = 0u;
	uint64 Identity = 0u;         // aliases, former paths and names, bundle members, METAS, TOMBSTONES (M4)
	uint64 Indices = 0u;
	uint64 Writer = 0u;           // CRegistryStore::GetMemoryStats only: the writer's lists and maps
	uint64 ChangeRing = 0u;       // CRegistryStore::GetMemoryStats only
	uint64 Total = 0u;
};

[[nodiscard]] FRT_CORE_API SRegistryMemoryStats ComputeMemoryStats (const SRegistryTables& Tables);


// ---------------- Images (snapshots, AdoptImage / ExportImage) ----------------

/**
 * Every table of a set of mounts as plain vectors, with its own string pools and name tables, so a
 * snapshot writer serializes it and a loader rebuilds a store from it (CRegistryStore::AdoptImage) without
 * knowing the paged layout. Indices into Names / Strings are image-local; ~0u is none. Mount, type and
 * importer references go through the image's own tables by name, so ids of another process never leak in.
 *
 *  - Folders: every folder of the image's mounts, each mount's root included (Parent ~0u, Name = the mount
 *    name). A parent precedes its children.
 *  - Files: Class is the base class (what the scan said); the store derives Companion again. A meta of a file of the
 *    image names it as MetaSource instead of carrying its own name.
 *  - Records: Flags without HasProblems (derived again). Type indexes TypeNames; Importer indexes
 *    ImporterNames (~0 none). Ranges index Labels, SubEntries, Tags, Edges and Companions.
 *  - Edges: a Path target keeps the path the source wrote; a Guid target keeps its id - unless it resolved
 *    to a record outside the image's mounts, which is exported by that record's mount path (§5.3).
 */
struct SImageMount
{
	FString Name;
	MountId Id = InvalidMountId;      // the id AdoptImage gives the mount (the loader remaps it by name first)
	bool bCaseSensitive = false;
};

struct SImageFolder
{
	uint16 Mount = 0u;                // index into SRegistryImage::Mounts
	uint32 Parent = ~0u;              // index into Folders; ~0u for a mount root
	uint32 Name = ~0u;                // Names
};

struct SImageFile
{
	uint32 Folder = ~0u;
	uint32 LeafName = ~0u;            // Names; ~0u with MetaSource
	// A meta whose path is exactly that file's path + ".meta" (an earlier file of the image, in the same folder, no meta
	// itself): its name is derived, and a loading store shares the source's bytes (SFilesTable). ~0u: LeafName names it.
	uint32 MetaSource = ~0u;
	uint64 Size = 0u;
	int64 MTime = 0;
	platform::SFileIdentity Identity;
	hash::SContentHash ContentHash;
	uint64 MetaHash = 0u;
	EFileClass Class = EFileClass::Unclaimed;
	EMetaState MetaState = EMetaState::PendingMeta;
};

struct SImageRuleFile
{
	uint16 Mount = 0u;
	uint32 Folder = ~0u;              // ~0u: the mount's Config/Assets.yml
	uint64 RulesHash = 0u;
};

struct SImageTag
{
	uint32 Key = ~0u;                 // Names
	ETagType Type = ETagType::None;
	uint64 Bits = 0u;
	uint32 Text = ~0u;                // Name: Names; String: Strings
};

struct SImageSubEntry
{
	uint32 Label = ~0u;               // Names
	uint64 SubId = 0u;
	uint16 Type = 0u;                 // TypeNames
	ERecordFlags Flags {};
	SPoolRange Tags;
};

struct SImageEdge
{
	uint64 FromSub = 0u;
	SAssetId Target;                  // valid: a Guid target
	uint32 TargetPath = ~0u;          // Strings: a Path target's text, a Guid target's hint, or a Name target's name
	EDepFlags Flags {};
	uint32 FieldPath = ~0u;           // Names
	uint16 ExpectedType = 0xFFFFu;    // TypeNames (M5), 0xFFFF: none
	bool bNameTarget = false;         // M5: TargetPath is a name target (ETargetKind::Name)
};

struct SImageRecord
{
	uint32 File = ~0u;
	SGuid Guid;
	uint16 Type = 0u;                 // TypeNames: the reflected type's name
	uint16 AssetType = 0u;            // TypeNames: the asset type's name (M5; one name table for both, as cooked RECORDS)
	uint16 Importer = 0xFFFFu;        // ImporterNames
	ERecordFlags Flags {};
	ECookRule CookRule = ECookRule::Auto;
	uint16 Chunk = 0u;
	uint32 PrimaryName = ~0u;         // Names
	EImportStatus ImportStatus = EImportStatus::NotAnalyzed;
	uint64 AnalyzeStamp = 0u;
	SPoolRange Labels;                // into Labels: Names ids | RuleLabelBit
	SPoolRange SubEntries;
	SPoolRange Tags;
	SPoolRange Edges;
	SPoolRange Companions;            // into Companions: Strings ids
	SPoolRange Aliases;               // into Aliases (M4)
	SPoolRange FormerPaths;           // into FormerPaths: Strings ids (M4)
	SPoolRange FormerNames;           // into FormerNames: Names ids
	SPoolRange Bundles;               // into Bundles
	uint16 RowType = 0xFFFFu;         // TypeNames: a table's row type; 0xFFFF: none
};

// A bundle member of its record (SBundleRow): the target of the record's edge Edge.
struct SImageBundle
{
	uint32 Bundle = ~0u;              // Names
	uint32 FieldPath = ~0u;           // Names
	uint32 Edge = ~0u;                // index within the record's Edges
};

// A copy's bytes are Size bytes at Offset of the raw bytes of a block of SRegistryImage::MetaBlocks, or (Block ~0u, the
// store's open block or an image made by hand) Bytes. Its source path is an image file's path or a string.
struct SImageMetaCopy
{
	SGuid Guid;
	uint64 Hash = 0u;
	std::vector<uint8> Bytes;         // Block ~0u only
	uint32 SourcePath = ~0u;          // Strings, when SourceFile is ~0u
	uint32 SourceFile = ~0u;          // Files: the file whose path is the source path
	uint32 Block = ~0u;
	uint32 Offset = 0u;
	uint32 Size = 0u;
};

struct SImageTombstone
{
	SGuid Guid;
	uint32 LastPath = ~0u;            // Strings
	hash::SContentHash Hash;
	platform::SFileIdentity Identity;
	int64 RemovedFileTime = 0;
};

struct SImageProblems
{
	uint32 Subject = ~0u;             // Strings
	EProblemSource Source = EProblemSource::Scan;
	std::vector<SDiagnostic> Diagnostics;
};

/**
 * The tag schema of a type of the image that the loading process may not know (M5): the TagSchemaHash its tags were
 * gathered under and its keys in column order. A snapshot's decode fills it for every type table whose type this
 * process lacks; ExportImage for the pending types of the store (SPendingTypeTags), so a process without a module writes
 * their tables back as it read them. Empty Keys and hash 0: the type is this process's (its registry entry says).
 * Stamps (decision 9), for every type with a table, pending or not: the table's (configuration id, CodeStamp) pairs -
 * ExportImage's from the store's tables, which the snapshot writes; a decode's as the file stored them, for a table it
 * took and for one it dropped alike, so the store keeps the other configurations' pairs (CRegistryStore::AdoptImage).
 */
struct SImageTypeSchema
{
	uint64 TagSchemaHash = 0u;
	std::vector<SImageTagKey> Keys;
	STypeStamps Stamps;
	bool bPending = false;
};

struct SRegistryImage
{
	std::vector<SImageMount> Mounts;
	std::vector<FString> Names;
	std::vector<FString> Strings;
	std::vector<FString> TypeNames;       // stable names, reflected and asset types alike ("frt.Texture", "frt.DataAsset")
	std::vector<SImageTypeSchema> TypeSchemas;   // by TypeNames index, may be shorter: the pending types' schemas (M5)
	std::vector<FString> ImporterNames;
	std::vector<SImageFolder> Folders;
	std::vector<SImageFile> Files;
	std::vector<SImageRuleFile> RuleFiles;
	std::vector<SImageRecord> Records;
	std::vector<uint32> Labels;
	std::vector<SImageSubEntry> SubEntries;
	std::vector<SImageTag> Tags;
	std::vector<SImageEdge> Edges;
	std::vector<uint32> Companions;
	std::vector<SImageProblems> Problems;
	std::vector<SAssetId> Aliases;
	std::vector<uint32> FormerPaths;      // Strings ids
	std::vector<uint32> FormerNames;      // Names ids
	std::vector<SImageBundle> Bundles;
	std::vector<SImageMetaCopy> Metas;    // of the image's mounts (by source path)
	std::vector<std::shared_ptr<const SMetaBlock>> MetaBlocks;   // compressed blocks only, shared with the store
	std::vector<SImageTombstone> Tombstones;
};

/**
 * The delta that recreates an image's contents (what CRegistryStore::AdoptImage commits). Type names resolve at load:
 * a record's Type in reflect::CTypeRegistry (FormerTypeNames honoured), its AssetType in CAssetTypeRegistry. A reflected
 * name this process lacks makes the record (or sub-entry) frt.Unknown with Schemaless | StaleTags and its tags kept as
 * pending (SRecordUpsert::Pending, with TypeSchemas' hash), bound when the type registers; a table's row type it lacks is
 * kept by name the same way (PendingRowType); an asset-type name it lacks is frt.Unknown. Out-of-range indices drop the
 * item they appear in.
 */
[[nodiscard]] FRT_CORE_API SRegistryDelta MakeImageDelta (SRegistryImage&& Image);

/**
 * An image's type names as this process resolves them (one name table for both columns, §5.3 TYPES): Reflected[i] is
 * the record type TypeNames[i] names in reflect::CTypeRegistry (FormerTypeNames honoured), -1 when this process lacks it;
 * ThroughRedirect[i] is 1 when that name is one of the type's FormerTypeNames (the type was renamed since the image was
 * written: a record of it, or a record owning a sub-entry of it, decodes LoadedThroughRedirect, as an Analyze through the
 * old name flags it; the sub-entry itself does not, as the gatherer flags no row);
 * Asset[i] the asset type it names in CAssetTypeRegistry (by its exact name), frt.Unknown when it lacks it.
 */
struct SImageTypes
{
	std::vector<int32> Reflected;
	std::vector<uint8> ThroughRedirect;
	std::vector<EAssetTypeIndex> Asset;
};
[[nodiscard]] FRT_CORE_API SImageTypes ResolveImageTypes (const SRegistryImage& Image);
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::ETargetState,
	FRT_ENUM_ENTRY(frt::assets::ETargetState, Unresolved),
	FRT_ENUM_ENTRY(frt::assets::ETargetState, Resolved),
	FRT_ENUM_ENTRY(frt::assets::ETargetState, Ambiguous),
	FRT_ENUM_ENTRY(frt::assets::ETargetState, Companion));
