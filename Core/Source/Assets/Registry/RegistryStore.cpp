#include "Assets/Registry/RegistryStore.h"

#include <algorithm>
#include <atomic>
#include <compare>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "Assets/Archive.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Pipeline/DataValidation.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/LegacyInputReader.h"
#include "Assets/Registry/ReferenceCandidates.h"
#include "Assets/Registry/RegistryParallel.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Containers/StringMap.h"
#include "Log/Log.h"
#include "Platform/Thread.h"
#include "Platform/Timestamp.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
// ---------------- Per-configuration CodeStamps (decision 9; RegistryTables.h) ----------------


namespace
{
// The test overrides (SetCodeStampOverridesForTest): a process without them reads only GStampOverridesSet.
std::atomic<bool> GStampOverridesSet = false;
std::mutex GStampOverridesMutex;
SCodeStampTestOverrides GStampOverrides;
}


EStampConfiguration GetStampConfiguration () noexcept
{
	if (GStampOverridesSet.load(std::memory_order_acquire))
	{
		const std::lock_guard lock(GStampOverridesMutex);
		if (GStampOverrides.Configuration != EStampConfiguration::None)
		{
			return GStampOverrides.Configuration;
		}
	}
	return BuildStampConfiguration;
}

hash::SContentHash GetTypeCodeStamp (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	if (info == nullptr || !IsRecordType(Type))
	{
		return hash::SContentHash {};
	}
	hash::SContentHash stamp = info->Schema.CodeStamp;
	if (GStampOverridesSet.load(std::memory_order_acquire))
	{
		const std::lock_guard lock(GStampOverridesMutex);
		if (GStampOverrides.ModuleStamp.IsValid() && stamp.IsValid())
		{
			stamp = GStampOverrides.ModuleStamp;
		}
		for (const auto& [name, typeStamp] : GStampOverrides.TypeStamps)
		{
			if (name.View() == info->Name)
			{
				stamp = typeStamp;
			}
		}
	}
	return stamp;
}

bool IsTypeStampCurrent (const STypeStamps& Recorded, reflect::TypeId Type) noexcept
{
	return Recorded.Get(GetStampConfiguration()) == GetTypeCodeStamp(Type);
}

STypeStamps StampForThisConfiguration (STypeStamps Recorded, reflect::TypeId Type) noexcept
{
	Recorded.Set(GetStampConfiguration(), GetTypeCodeStamp(Type));
	return Recorded;
}

void SetCodeStampOverridesForTest (const SCodeStampTestOverrides& Overrides)
{
	const std::lock_guard lock(GStampOverridesMutex);
	GStampOverrides = Overrides;
	GStampOverridesSet.store(true, std::memory_order_release);
}

void ClearCodeStampOverridesForTest ()
{
	const std::lock_guard lock(GStampOverridesMutex);
	GStampOverrides = SCodeStampTestOverrides {};
	GStampOverridesSet.store(false, std::memory_order_release);
}


// One change-ring entry: SRecordChange without its FString (the path is a PATHS id, which never changes and
// is never reused), so 64k entries take 2 MB; ForEachChangeSince spells the path out.
struct CRegistryStore::SRingEntry
{
	uint64 Revision = 0u;
	SGuid Guid;
	uint32 Path = InvalidRow;
	ERecordChange Kind = ERecordChange::Modified;
	bool bProblemsAlone = false;   // Modified: nothing but its problem count
};


namespace
{
// One entry of the companions' change history (ForEachCompanionChangeSince): a companion's FILES row (no record, no GUID)
// whose presence, stat or hash a commit changed, by its PATHS id. Kept apart from the record ring, with its own bound, so a
// checkout that rewrites many buffers drops no record change (the catalog's and DATA007's windows stay listable).
struct SCompanionChange
{
	uint64 Revision = 0u;
	uint32 Path = InvalidRow;
};


// The epoch of the writer's own hash indices: they are never published, so their pages are never frozen.
constexpr uint64 WriterEpoch = 0u;

// Bytes of replaced or removed meta copies that make a table compaction due (with a quarter of METAS's raw bytes).
constexpr uint64 MetaBytesGarbageThreshold = 1024u * 1024u;


// A companion path (portable fold) and how many committed records name it.
struct SCompanionRef
{
	uint32 Path = InvalidRow;   // PATHS: the spelling that first named it
	uint32 Count = 0u;
};


/**
 * METAS at a table compaction: kept blocks (KeepsMetaBlock) stay as they are, renumbered; the live copies of every
 * other block (sparse or small ones, and the open one) are packed anew, in row order, into compressed blocks of up to
 * MetaBlockBytes. Refs: the live rows' new places, in row order.
 */
struct SMetaRepack
{
	std::vector<std::shared_ptr<const SMetaBlock>> Blocks;
	std::vector<SMetaBytesRef> Refs;
	uint64 RawBytes = 0u;
	uint64 GarbageBytes = 0u;   // of the kept blocks
};


SMetaRepack RepackMetaCopies (const SRegistryTables& Tables)
{
	const SMetaCopiesTable& copies = Tables.MetaCopies;
	std::vector<uint64> live(Tables.MetaBlocks.size(), 0u);
	for (uint32 row = 0u; row < copies.Guid.Size(); ++row)
	{
		const SMetaBytesRef& ref = copies.Bytes[row];
		if (copies.Guid[row].IsValid() && ref.Block < live.size())
		{
			live[ref.Block] += ref.Size;
		}
	}
	SMetaRepack repack;
	std::vector<uint32> keptAs(Tables.MetaBlocks.size(), InvalidRow);
	for (uint32 block = 0u; block < Tables.MetaBlocks.size(); ++block)
	{
		if (KeepsMetaBlock(*Tables.MetaBlocks[block], live[block]))
		{
			keptAs[block] = static_cast<uint32>(repack.Blocks.size());
			repack.Blocks.push_back(Tables.MetaBlocks[block]);
			repack.RawBytes += Tables.MetaBlocks[block]->RawSize;
			repack.GarbageBytes += Tables.MetaBlocks[block]->RawSize - live[block];
		}
	}
	std::vector<uint8> pending;
	std::vector<uint8> bytes;
	const auto flush = [&]
	{
		if (!pending.empty())
		{
			repack.Blocks.push_back(MakeMetaBlock(pending));
			repack.RawBytes += pending.size();
			pending.clear();
		}
	};
	repack.Refs.reserve(Tables.LiveMetaCopies);
	for (uint32 row = 0u; row < copies.Guid.Size(); ++row)
	{
		if (!copies.Guid[row].IsValid())
		{
			continue;
		}
		const SMetaBytesRef& ref = copies.Bytes[row];
		if (ref.Block < keptAs.size() && keptAs[ref.Block] != InvalidRow)
		{
			repack.Refs.push_back(SMetaBytesRef { keptAs[ref.Block], ref.Offset, ref.Size });
			continue;
		}
		ReadMetaBytes(Tables, ref, bytes);   // never fails for bytes the store wrote; a short read packs what it read
		if (!pending.empty() && pending.size() + bytes.size() > MetaBlockBytes)
		{
			flush();
		}
		repack.Refs.push_back(SMetaBytesRef {
			static_cast<uint32>(repack.Blocks.size()), static_cast<uint32>(pending.size()),
			static_cast<uint32>(bytes.size())
		});
		pending.insert(pending.end(), bytes.begin(), bytes.end());
	}
	flush();
	return repack;
}
}


/**
 * What only the writer needs: lists the readers never look at, so they stay outside the views (nothing here is
 * copied when a view is published). Its hash indices are CPagedHashIndex tables at WriterEpoch, keyed like the
 * view's (in-memory hashes, rows compared by the caller), never std node containers: they cost a slot of 8 bytes
 * per entry instead of a node, a bucket and, for strings, a copy of the key. AdoptImage rebuilds all of it.
 */
struct CRegistryStore::SWriterState
{
	std::vector<std::vector<uint32>> FolderChildren;   // per FOLDERS row: children by (fold, bytes) of name
	std::vector<std::vector<uint32>> FolderFiles;      // per FOLDERS row: its FILES rows, unordered
	std::vector<uint32> FileSlot;                      // per FILES row: its index in FolderFiles[folder]
	std::vector<uint32> FileOrder;                     // the live FILES rows by PathRank (CompareFileOrder)

	// Path targets by the portable hash (HashPortable) of every file path they could name (the whole text,
	// and the text before each '#'): the targets to re-resolve when a record of that path comes or goes. A
	// hash collision only re-resolves a target that stays as it was; no path is kept twice.
	CPagedHashIndex PathTargetCandidates;
	// Guid targets by GUID (HashGuid).
	CPagedHashIndex GuidTargets;
	// Name targets (M5) by HashPrimaryKey of the primary they name ("DataTable:Ammo#Rifle556" by DataTable:Ammo): the
	// targets to re-resolve when a record of that Alias:Name comes, goes, or is upserted (its rows may have changed).
	CPagedHashIndex NameTargetsByKey;


	// What each record adds to SRowReferrerTable (M5): its distinct (FromSub, table row, RowId) row references as of the
	// last commit that looked at it, so the next one takes away exactly that. Only records with any are listed.
	struct SRowReference
	{
		uint32 FromSub = 0u;
		uint32 Table = InvalidRow;
		uint64 RowId = 0u;
		auto operator<=> (const SRowReference&) const noexcept = default;
	};


	std::unordered_map<uint32, std::vector<SRowReference>> RowReferences;
	// The records with many edges (a table's rows, EdgeHashMinEdges or more) and the hash of the edge declarations their
	// live edges were last written or matched from (HashEdgeDecls), when every declaration became an edge: a re-upsert
	// that keeps the record's sub-entries in place and declares the same edges compares one hash instead of every edge
	// (MatchesLiveEdges). Dropped with the record's edges; a bulk adoption starts without any (the first re-upsert compares).
	std::unordered_map<uint32, uint64> EdgeDeclHashes;
	std::vector<uint8> EdgeHashScratch;
	std::unordered_map<reflect::TypeId, uint32> TypeTableDrops;   // RefreshTypeTables' drops per type (GetTypeTableDrops)
	// During AdoptImage only (decision 9): the image's (configuration id, CodeStamp) pairs per type this process has (a
	// table the snapshot took or dropped alike), which the tables made for the image carry; and per pending type (name and
	// TagSchemaHash) the pairs its table carried, which SetPending gives a pending type the store does not hold yet.
	std::unordered_map<reflect::TypeId, STypeStamps> AdoptedStamps;
	std::vector<std::pair<SPendingType, STypeStamps>> AdoptedPendingStamps;
	// The name each type table's type had when the table was made or last refreshed (FindRenamedTypeTables): a module
	// reload that renames a type keeps its TypeId (FormerTypeNames), and its records are then LoadedThroughRedirect.
	std::unordered_map<reflect::TypeId, FString> TypeTableNames;
	// How many committed records name each companion path (portable fold): CompanionRefs, found by HashPortable
	// of the path in CompanionRefsByFold.
	std::vector<SCompanionRef> CompanionRefs;
	CPagedHashIndex CompanionRefsByFold;
	// The PATHS id of every companion path ever named (HashExact of its bytes), so a re-upsert adds no path again.
	CPagedHashIndex CompanionPathIds;
	// Problem subjects in byte order: the subjects at or below a path are one range ('#' and '/' follow it).
	std::map<FString, uint32, SStringLess> SubjectsByText;


	// The id ledgers' redirects (M5, SRegistryDelta::IdLedgers): per root as given, and Ledger, their union, each
	// Retired -> Canonical pair once, sorted by the two ids as a ledger's file is. One Retired id may have several Canonical
	// ids, which then lie side by side (a §4.6 chain, a row key that two rows had one after the other). Each entry with the
	// record its Canonical GUID names now (InvalidRow while no live record has that GUID) and the AliasEntries row it holds in
	// the alias index - there, or where an asset that was consolidated away itself leads on to (FollowId): one entry of a Retired
	// id at most, and none while a live record's own REDIRECTS hold that id
	// (BindLedgerGroup; the ledger copies the live aliases, so most of its entries need none). Outside every record's
	// REDIRECTS, so no snapshot holds them: CAssetRegistry reads the files at every start. An id that no ledger names may
	// need a place in the index too (AddPassingEntries): it stands here with no Canonical id. LedgerByRecord indexes the
	// entries by Record, LedgerByRetiredGuid the bound ones (an alias index entry) by HashGuid(Retired.Guid),
	// LedgerByCanonicalGuid all of them by HashGuid(Canonical.Guid), and LedgerRetiredIds holds every Retired id.
	struct SLedgerLists
	{
		std::vector<SIdLedgerAlias> Aliases;
		std::vector<SIdLedgerName> Names;
		bool operator== (const SLedgerLists&) const = default;
	};


	std::map<FString, SLedgerLists, SStringLess> LedgerByRoot;


	struct SLedgerAlias
	{
		SIdLedgerAlias Alias;
		uint32 Record = InvalidRow;
		uint32 Entry = InvalidRow;
	};


	std::vector<SLedgerAlias> Ledger;
	std::unordered_multimap<uint32, uint32> LedgerByRecord;
	std::unordered_multimap<uint64, uint32> LedgerByRetiredGuid;
	std::unordered_multimap<uint64, uint32> LedgerByCanonicalGuid;
	std::set<SAssetId> LedgerRetiredIds;


	// The former primary names the ledgers keep (SIdLedgerName), each once, in root order, with the record its asset is now, or
	// was made into (InvalidRow for none), and the entries by that record: UpdateFormerNames puts them beside the record's own.
	struct SLedgerName
	{
		SIdLedgerName Name;
		uint32 Record = InvalidRow;
	};


	std::vector<SLedgerName> LedgerNames;
	std::unordered_multimap<uint32, uint32> LedgerNamesByRecord;


	// The rows a referenced table record lost (M5, REF002's "did `Rifle` become `Rifle556`?"), and the sub-assets that any other
	// one lost (REF005 names them): (ASSETS row, SubId) -> the
	// key that row had and the keys that appeared in the same change (one list per change, shared by every row it lost).
	// Dropped when the id comes back or the record goes; in memory only, so after a restart a dangling reference names no
	// candidate.
	struct SVanishedRow
	{
		FString Key;
		std::shared_ptr<const std::vector<FString>> Appeared;
	};


	std::map<std::pair<uint32, uint64>, SVanishedRow> VanishedRows;
	// The GRAPH targets whose references report REF001, each with the keys of the assets that it may have meant (MakeFilePathKey,
	// MakeFileNameKey, MakeContentKey), and by each key its targets: the message names the likeliest asset, so a commit that
	// changes which one that is has those references say it again (MarkMissingReferencesDirty). A target that leads somewhere
	// again goes when it is met.
	std::unordered_map<uint32, std::vector<uint64>> MissingTargets;
	std::set<std::pair<uint64, uint32>> MissingByKey;   // in order: thousands may have the same key (albedo.png)
	// The GRAPH targets by a primary name that lead to nothing and are not reported yet, because the module whose types give such
	// names may be the one that is missing (AwaitsTypes). Those that lead somewhere again go with the next module that is loaded.
	std::unordered_set<uint32> HeldNames;
	uint32 MissingTypeGeneration = 0u;   // the types that all these were judged by (CTypeRegistry::GetGeneration)
#if FRT_WITH_DEV_TOOLS
	ReferenceCandidateLists_T CandidateLists;   // where those assets are found, from the first such target on
#endif
	// REF004 (M5): each record in a hard reference cycle, with its cycle's records (sorted). REF009: the records that report a
	// hard reference in a row type or a hard row reference in a primary type, with what their diagnostic says (the edge's
	// kind and field, the hard closure counted at the last change), whose closure is counted again when hard edges change.
	std::unordered_map<uint32, std::shared_ptr<const std::vector<uint32>>> CycleOf;


	struct SRef009
	{
		bool bRowEdge = false;
		FString FieldPath;
		uint32 Closure = 0u;
	};


	std::unordered_map<uint32, SRef009> Ref009Records;
	// REF003 and DATA005 (M5): the hash of each target type's base chain when a check last read it. A module reload that
	// gives a type another base keeps its TypeId, so the commit compares these and recomputes the referrers of its records.
	std::unordered_map<reflect::TypeId, uint64> CheckedTypeChains;
	// By GRAPH target: the newest revision whose commit resolved it again. A commit asks every target that one of its changes
	// may reach, a row of the record it names included, so a target nobody asked since a revision leads where it led then
	// (MarkStaleValidations). Nothing is known of the revisions before TargetsAskedFrom (an adopted image's targets).
	std::vector<uint64> TargetAskedAt;
	uint64 TargetsAskedFrom = 0u;
	// Scratch of the hard edge searches (REF004's cycles, REF009's closures): per ASSETS row, valid where Stamp equals the
	// search's generation, so a search allocates and clears nothing per commit.
	std::vector<uint32> SearchStamp;
	std::vector<uint32> SearchIndex;
	std::vector<uint32> SearchLow;
	std::vector<uint8> SearchOnStack;
	std::vector<uint32> SearchTargets;
	uint32 SearchGeneration = 0u;

	// The change ring.
	std::vector<SRingEntry> Ring;
	uint32 RingHead = 0u;      // the oldest entry once the ring is full
	uint64 DroppedUpTo = 0u;   // the newest revision whose changes were dropped
	// The companions' change history (ForEachCompanionChangeSince): a ring of its own, as long as the record ring, so
	// companion rows never push a record change out of it.
	std::vector<SCompanionChange> CompanionRing;
	uint32 CompanionRingHead = 0u;      // the oldest entry once the ring is full
	uint64 CompanionDroppedUpTo = 0u;   // the newest revision whose companion changes were dropped
};


namespace
{
constexpr uint32 SourceIndex (EProblemSource Source) noexcept
{
	return static_cast<uint32>(Source);
}

SDiagnostic MakeRegistryDiagnostic (ESeverity Severity, uint32 Code, FStringView Subject, FString Message)
{
	SDiagnostic diagnostic;
	diagnostic.Severity = Severity;
	diagnostic.Code = Code;
	diagnostic.Subject = FString(Subject);
	diagnostic.Message = std::move(Message);
	return diagnostic;
}

// What a missing reference may have meant is looked for by path, by file name and by bytes (FindReferenceCandidates): a file's
// keys for each, of which two files' may be the same by chance (a reference more is looked at then). NameHash and ContentBits:
// what the lists of candidates have the files by.
uint64 MakeFilePathKey (FStringView MountPath) noexcept
{
	return MixRegistryKey(HashPortable(MountPath));
}

uint64 HashFileName (FStringView MountPath) noexcept
{
	return HashPortable(GetMountPathLeaf(MountPath));
}

uint64 MakeFileNameKey (uint64 NameHash) noexcept
{
	return MixRegistryKey(NameHash);
}

uint64 GetContentBits (const hash::SContentHash& Content) noexcept
{
	uint64 bits = 0u;
	std::memcpy(&bits, Content.Bytes, sizeof(bits));
	return bits;
}

uint64 MakeContentKey (uint64 ContentBits) noexcept
{
	return MixRegistryKey(~ContentBits);
}

bool HasRelativePart (FStringView MountPath) noexcept
{
	FStringView mountName;
	FStringView relative;
	return SplitMountPath(MountPath, mountName, relative) && !relative.IsEmpty();
}

// Visit(uint32 Split) for the byte offsets of the '#' characters that may end a target's file part, rightmost
// first (the whole text is tried before them); Visit returns false to stop.
template <typename TVisit>
void ForEachLabelSplit (FStringView Text, TVisit&& Visit)
{
	const char* data = Text.GetData();
	for (uint32 i = Text.Len(); i > 1u; --i)
	{
		if (data[i - 1u] == '#' && !Visit(i - 1u))
		{
			return;
		}
	}
}


/**
 * A record keeps one edge per distinct (FromSub, Target, Flags): Keep(i) is false for an edge that repeats an
 * earlier one. Short lists compare pairwise; long ones (a table's rows, one edge each) go through a hash set, so
 * a 50k-row table is not quadratic.
 */
class CEdgeDeduplicator
{
public:
	// Whether Edge is new among the edges seen since the last Reset (and remembers it).
	bool Add (const SEdgeRow& Edge, std::span<const SEdgeRow> Kept)
	{
		if (Kept.size() < 32u)
		{
			for (const SEdgeRow& other : Kept)
			{
				if (other.FromSub == Edge.FromSub && other.Target == Edge.Target && other.Flags == Edge.Flags)
				{
					return false;
				}
			}
			return true;
		}
		if (Kept.size() == 32u && Seen.GetCount() == 0u)
		{
			for (uint32 i = 0u; i < Kept.size(); ++i)
			{
				Seen.Insert(Hash(Kept[i]), i, WriterEpoch);
			}
		}
		bool bRepeated = false;
		const uint64 hash = Hash(Edge);
		Seen.ForEach(hash, [&] (uint32 Index)
		{
			const SEdgeRow& other = Kept[Index];
			bRepeated = other.FromSub == Edge.FromSub && other.Target == Edge.Target && other.Flags == Edge.Flags;
			return !bRepeated;
		});
		if (!bRepeated)
		{
			Seen.Insert(hash, static_cast<uint32>(Kept.size()), WriterEpoch);
		}
		return !bRepeated;
	}

	void Reset () noexcept
	{
		if (Seen.GetCount() != 0u)
		{
			Seen.Clear();
		}
	}

private:
	static uint64 Hash (const SEdgeRow& Edge) noexcept
	{
		return MixRegistryKey(
			Edge.FromSub ^ (static_cast<uint64>(Edge.Target) << 16u)
			^ (static_cast<uint64>(Edge.Flags) * 0x9E3779B97F4A7C15ull));
	}

	CPagedHashIndex Seen;
};


/**
 * A record's bundle members as SBundleRow: one per distinct (bundle, target), the first one's field kept. Bundle names
 * compare under the portable fold, and a bundle keeps the spelling of its first member. A record has few bundles; a table
 * may have thousands of members.
 */
class CBundleRowSet
{
public:
	explicit CBundleRowSet (const CNamePool& InNames) noexcept
		: Names(InNames)
	{}

	void Add (SBundleRow Row, std::vector<SBundleRow>& Rows)
	{
		const auto found = std::find_if(Bundles.begin(), Bundles.end(), [&] (uint32 Bundle)
		{
			return Bundle == Row.Bundle || EqualPortable(Names.Get(Bundle), Names.Get(Row.Bundle));
		});
		if (found != Bundles.end())
		{
			Row.Bundle = *found;
		}
		else
		{
			Bundles.push_back(Row.Bundle);
		}
		if (Seen.insert((static_cast<uint64>(Row.Bundle) << 32u) | Row.Target).second)
		{
			Rows.push_back(Row);
		}
	}

private:
	const CNamePool& Names;
	std::vector<uint32> Bundles;
	std::unordered_set<uint64> Seen;
};
}


/**
 * One commit's worth of writing: the delta's items applied to the live tables in contract order, then the
 * derived state (targets, Registry problems, problem counts, folder intervals, change entries). Every write
 * goes through the store's current epoch, so pages a published view shares are cloned first.
 */
class CRegistryStore::CWriter
{
public:
	CWriter (CRegistryStore& InStore, uint64 InRevision)
		: Store(InStore)
		, T(InStore.LiveView.Tables)
		, W(*InStore.Writer)
		, Epoch(InStore.Epoch)
		, Revision(InRevision)
	{}

	void Apply (SRegistryDelta& Delta)
	{
		ValidatedAtRevision = Delta.ValidatedAtRevision;
		ValidatedIn = Delta.ValidatedIn;
		KeepLabelsOfPendingResults(Delta);
		for (const FString& path : Delta.FolderRemoves)
		{
			RemoveFolderPath(path);
		}
		for (const FString& path : Delta.FileRemoves)
		{
			const uint32 row = FindFileRowExact(T, path);
			if (row != InvalidRow)
			{
				RemoveFile(row);
			}
		}
		for (const FString& path : Delta.RecordRemoves)
		{
			const uint32 file = FindFileRowExact(T, path);
			if (file != InvalidRow && T.Files.Record[file] != InvalidRow)
			{
				RemoveRecord(T.Files.Record[file]);
			}
		}
		for (const SRuleFileUpsert& ruleFile : Delta.RuleFileRemoves)
		{
			RemoveRuleFile(ruleFile);
		}
		for (const SProblemsClear& clear : Delta.ProblemClears)
		{
			ClearProblems(clear.MountPath, 1u << SourceIndex(clear.Source), true);
		}
		for (const SGuid& guid : Delta.TombstoneRemoves)
		{
			RemoveTombstone(guid);
		}

		for (const SMountUpsert& mount : Delta.Mounts)
		{
			UpsertMount(mount);
		}
		for (const SFolderUpsert& folder : Delta.FolderUpserts)
		{
			UpsertFolder(folder.MountPath);
		}
		// Sources before metas, so that a meta and its source new in one delta share their bytes (SFilesTable).
		for (const SFileUpsert& file : Delta.FileUpserts)
		{
			if (file.Class != EFileClass::Meta)
			{
				UpsertFile(file);
			}
		}
		for (const SFileUpsert& file : Delta.FileUpserts)
		{
			if (file.Class == EFileClass::Meta)
			{
				UpsertFile(file);
			}
		}
		for (const SRuleFileUpsert& ruleFile : Delta.RuleFileUpserts)
		{
			UpsertRuleFile(ruleFile);
		}
		for (SRecordUpsert& record : Delta.RecordUpserts)
		{
			UpsertRecord(record);
		}
		for (const SComputedTagsSet& computed : Delta.ComputedTags)
		{
			ApplyComputedTags(computed);
		}
		// A GUID's tombstone and the removal of its copy apply only when no live record holds the GUID once the
		// records are in (a GUID changed in place has lost it by then): the identity state then depends on what is
		// live, never on the order commits of two passes (or two journals' parts) arrive in, and is what the bulk
		// adoption builds from the same records.
		for (const SGuid& guid : Delta.MetaCopyRemoves)
		{
			if (!IsGuidLive(guid))
			{
				RemoveMetaCopy(guid);
			}
		}
		for (const STombstone& tombstone : Delta.Tombstones)
		{
			if (!IsGuidLive(tombstone.Guid))
			{
				UpsertTombstone(tombstone);
			}
		}
		for (SProblemsSet& problems : Delta.Problems)
		{
			SetProblems(problems.Subject, problems.Source, std::move(problems.Diagnostics));
		}
		for (const SMetaCopy& copy : Delta.MetaCopies)
		{
			UpsertMetaCopy(copy);
		}
		for (SIdLedgerSet& ledger : Delta.IdLedgers)
		{
			SetIdLedger(ledger);
		}

		Finish();
	}

	// The asset rows changed by this commit and how (for the change ring and the stats).
	std::vector<SRingEntry> TakeChanges ()
	{
		std::vector<SRingEntry> changes;
		std::vector<uint32> rows;
		rows.reserve(Touched.size());
		for (const auto& [row, touch] : Touched)
		{
			rows.push_back(row);
		}
		std::sort(rows.begin(), rows.end());
		for (const uint32 row : rows)
		{
			const STouch& touch = Touched[row];
			const bool bLive = T.Assets.File[row] != InvalidRow;
			SRingEntry change;
			change.Revision = Revision;
			if (touch.bExistedBefore && bLive && T.Assets.Guid[row] != touch.GuidBefore)
			{
				// Its id changed in place (a meta appeared for a file with a provisional id, a GUID edited by hand, two
				// metas swapped): to a listener the old id went and the new one came, never a Modified of an id it
				// never saw added.
				change.Kind = ERecordChange::Removed;
				change.Guid = touch.GuidBefore;
				change.Path = T.Files.Path[T.Assets.File[row]];
				changes.push_back(change);
				change.Kind = ERecordChange::Added;
			}
			else if (touch.bExistedBefore && bLive)
			{
				change.Kind = ERecordChange::Modified;
				change.bProblemsAlone = touch.bProblemsAlone;
			}
			else if (!touch.bExistedBefore && bLive)
			{
				change.Kind = ERecordChange::Added;
			}
			else if (touch.bExistedBefore && !bLive)
			{
				change.Kind = ERecordChange::Removed;
			}
			else
			{
				continue;
			}
			if (bLive)
			{
				change.Guid = T.Assets.Guid[row];
				change.Path = T.Files.Path[T.Assets.File[row]];
			}
			else
			{
				change.Guid = touch.GuidBefore;   // the id a listener knew, also when this commit re-GUIDed it first
				change.Path = touch.RemovedPath;
			}
			changes.push_back(change);
		}
		return changes;
	}

private:
	/**
	 * M9c decision 30's keep-labels rule. A tool-backed record's Analyze that found no label index entry for the file's stat
	 * (an upsert flagged LabelsPending with no sub-entries of its own) does not know the file's labels: the record keeps its
	 * current sub-entries - their rows, types, flags and tags, their renamed-label aliases - the edges they declare, the
	 * record's own edges to them (an importer's AddOwnSubAssetEdge: a model's hard dependencies on its meshes and materials,
	 * which pin them when it loads) and their Analyze problems, while the upsert's own record-level parts (its type, tags,
	 * flags, its other edges and companions, the file's own problems) replace the old ones. So a re-save never takes the
	 * labels of a model in use away: what references its sub-assets keeps resolving, and the model keeps loading with them,
	 * until the re-analysis after the export replaces them; vanished labels then follow the usual rules. Only a first import
	 * has none.
	 * - **Which record.** The one at the file's path when it is this asset - its GUID (the upsert's, else the path's
	 *   provisional one) and its importer - so another asset placed at the path (a file replaced by one with another meta)
	 *   inherits nothing. Else, for a move inside one pass (the file and its meta moved, also to where another asset was, and
	 *   the file saved too: the new file's delta removes the old path, AssetRegistry's pairing), the record of the upsert's GUID
	 *   at the path this delta removes - never a copy that shares the GUID and stays; then the kept edges that name a sub-asset
	 *   of the old path by path, and the kept problems' subjects, are spelled at the new path.
	 * Run before anything of the delta applies, against the state the delta changes (a replayed journal gets the same answer:
	 * its deltas apply in order over the same state).
	 */
	void KeepLabelsOfPendingResults (SRegistryDelta& Delta)
	{
		for (SRecordUpsert& upsert : Delta.RecordUpserts)
		{
			if (!HasAnyFlags(upsert.Flags, ERecordFlags::LabelsPending) || !upsert.SubEntries.empty())
			{
				continue;
			}
			const uint32 file = FindFileRowExact(T, upsert.FileMountPath);
			uint32 row = file != InvalidRow ? T.Files.Record[file] : InvalidRow;
			const bool bByGuid = upsert.Guid.IsValid() && (row == InvalidRow || T.Assets.Guid[row] != upsert.Guid);
			if (bByGuid)
			{
				const std::optional<SRecordId> moved = Store.LiveView.Find(MakeAssetId64(SAssetId { upsert.Guid, 0u }));
				row = moved.has_value() && !moved->IsSubEntry() ? moved->Value : InvalidRow;
			}
			if (row == InvalidRow || T.Assets.File[row] == InvalidRow || T.Assets.NumSubs[row] == 0u)
			{
				continue;
			}
			SRecordUpsert current =
				MakeRecordUpsertFromView(Store.LiveView, SRecordId { row, static_cast<uint32>(T.Revision) });
			const SGuid guid = upsert.Guid.IsValid() ? upsert.Guid : MakeProvisionalGuid(upsert.FileMountPath);
			if (current.Guid != guid || current.Importer != upsert.Importer)
			{
				continue;   // another asset, or another importer's record: a first import
			}
			if (bByGuid
				&& std::find(Delta.FileRemoves.begin(), Delta.FileRemoves.end(), current.FileMountPath)
					== Delta.FileRemoves.end())
			{
				continue;   // the GUID's record stays where it is (a copy with its meta): not a move
			}
			// "<from>#<label>" spelled at the new path (a move); FromPrefix's length when Path names a sub-asset of the old path.
			const FStringView from = current.FileMountPath.View();
			const bool bMoved = from != upsert.FileMountPath.View();
			const auto subLabelOf = [from] (FStringView Path) -> std::optional<FStringView>
			{
				if (Path.Len() <= from.Len() || Path[from.Len()] != '#'
					|| !Path.Left(from.Len()).Equals<ESearchCase::IgnoreCase>(from))
				{
					return std::nullopt;
				}
				return Path.RightChop(from.Len() + 1u);
			};
			const auto relocate = [&] (FString& Path)
			{
				if (const std::optional<FStringView> label = bMoved ? subLabelOf(Path.View()) : std::nullopt)
				{
					Path = FString::Format("{}#{}", upsert.FileMountPath, *label);
				}
			};
			upsert.SubEntries = std::move(current.SubEntries);
			for (SEdgeDecl& edge : current.Edges)
			{
				const bool bByPath = !edge.Target.IsValid() && edge.TargetName.IsEmpty();
				const std::optional<FStringView> ownLabel =
					edge.FromSub == 0u && bByPath ? subLabelOf(edge.TargetPath.View()) : std::nullopt;
				// By the label of now, or by the older one whose id the sub-asset keeps: a use is spelled with that where the
				// label of now is another sub-asset's id (a chain of renames).
				const auto isOwn = [&ownLabel] (const SSubEntryDecl& Sub)
				{
					return Sub.Label.View() == *ownLabel || Sub.SubId == MakeSubId(*ownLabel);
				};
				const bool bOwnUse =
					ownLabel.has_value() && std::any_of(upsert.SubEntries.begin(), upsert.SubEntries.end(), isOwn);
				if (edge.FromSub == 0u && !bOwnUse)
				{
					continue;   // the record's other edges are the new result's
				}
				if (bByPath)
				{
					relocate(edge.TargetPath);
				}
				const bool bDeclared = std::any_of(
					upsert.Edges.begin(), upsert.Edges.end(), [&edge] (const SEdgeDecl& Edge)
				{
					return Edge.FromSub == edge.FromSub && Edge.Target == edge.Target
						&& Edge.TargetPath == edge.TargetPath && Edge.TargetName == edge.TargetName
						&& Edge.FieldPath == edge.FieldPath;
				});
				if (!bDeclared)
				{
					upsert.Edges.push_back(std::move(edge));
				}
			}
			AppendRenamedSubAliases(guid, upsert.SubEntries, upsert.Aliases);
			// The sub-entries' Analyze problems ("<file>#<label>"), set again - at the new path after a move - after the delta's
			// clear of the file's Analyze problems, unless the delta sets that subject itself.
			const FString prefix = FString::Format("{}#", from);
			const uint32 analyze = SourceIndex(EProblemSource::Analyze);
			for (auto it = W.SubjectsByText.lower_bound(prefix);
				it != W.SubjectsByText.end() && it->first.View().StartsWith(prefix.View()); ++it)
			{
				const FProblemList& list = T.Problems.Lists[analyze][it->second];
				FString subject = it->first;
				relocate(subject);
				const bool bSetByDelta = std::any_of(
					Delta.Problems.begin(), Delta.Problems.end(), [&] (const SProblemsSet& Set)
				{
					return Set.Source == EProblemSource::Analyze && Set.Subject == subject;
				});
				if (list != nullptr && !list->empty() && !bSetByDelta)
				{
					Delta.Problems.push_back(SProblemsSet { std::move(subject), EProblemSource::Analyze, *list });
				}
			}
		}
	}


	struct STouch
	{
		bool bExistedBefore = false;
		bool bProblemsAlone = false;       // nothing but its problem count changed
		SGuid GuidBefore;                  // the row's GUID before this commit (bExistedBefore)
		uint32 RemovedPath = InvalidRow;   // PATHS
	};


	// ---------------- Problems ----------------

	void Violation (FStringView Subject, FString Message)
	{
		log::Warning(log::Assets, "registry: {}: {}", Subject, Message);
		std::vector<SDiagnostic>& list = PendingViolations[FString(Subject)];
		list.push_back(MakeRegistryDiagnostic(ESeverity::Error, 0u, Subject, std::move(Message)));
	}

	uint32 GetOrAddSubject (FStringView Subject)
	{
		const uint32 existing = FindProblemSubject(T, Subject);
		if (existing != InvalidRow)
		{
			return existing;
		}
		SProblemTables& problems = T.Problems;
		const uint32 row = problems.Subject.Append(T.Paths.Add(Subject, Epoch), Epoch);
		for (CPagedColumn<FProblemList>& lists : problems.Lists)
		{
			lists.Grow(row + 1u, Epoch);
		}
		problems.BySubject.Insert(HashExact(Subject), row, Epoch);
		W.SubjectsByText.emplace(FString(Subject), row);
		return row;
	}

	void SetProblems (FStringView Subject, EProblemSource Source, std::vector<SDiagnostic>&& Diagnostics)
	{
		const uint32 source = SourceIndex(Source);
		if (source >= ProblemSourceCount)
		{
			return;
		}
		if (Diagnostics.empty())
		{
			const uint32 row = FindProblemSubject(T, Subject);
			if (row != InvalidRow && T.Problems.Lists[source][row] != nullptr)
			{
				T.Problems.Lists[source].Set(row, nullptr, Epoch);
				DirtySubjects.insert(row);
			}
			return;
		}
		const uint32 row = GetOrAddSubject(Subject);
		const FProblemList& current = T.Problems.Lists[source][row];
		if (current != nullptr && *current == Diagnostics)
		{
			return;
		}
		T.Problems.Lists[source].Set(
			row, std::make_shared<const std::vector<SDiagnostic>>(std::move(Diagnostics)), Epoch);
		DirtySubjects.insert(row);
	}

	// Clears the sources in SourceMask for Subject and "Subject#...", and with bSubtree "Subject/..." too.
	void ClearProblems (FStringView Subject, uint32 SourceMask, bool bSubtree)
	{
		SProblemTables& problems = T.Problems;
		for (auto it = W.SubjectsByText.lower_bound(Subject);
			it != W.SubjectsByText.end() && it->first.View().StartsWith(Subject); ++it)
		{
			const FStringView subject = it->first.View();
			const uint32 row = it->second;
			if (subject.Len() != Subject.Len())
			{
				const char next = subject[Subject.Len()];
				if (next != '#' && !(bSubtree && next == '/'))
				{
					continue;
				}
			}
			for (uint32 source = 0u; source < ProblemSourceCount; ++source)
			{
				if ((SourceMask & (1u << source)) != 0u && problems.Lists[source][row] != nullptr)
				{
					problems.Lists[source].Set(row, nullptr, Epoch);
					DirtySubjects.insert(row);
				}
			}
		}
	}

	// ---------------- Mounts ----------------

	const SMountRow* GetMount (FStringView MountPath, FStringView ItemPath)
	{
		const SMountRow* mount = FindMountRowForPath(T, MountPath);
		if (mount == nullptr)
		{
			Violation(ItemPath, FString::Format("'{}' is in no known mount", MountPath));
		}
		return mount;
	}

	void UpsertMount (const SMountUpsert& Upsert)
	{
		const FString root = JoinMountPath(Upsert.Name, FStringView());
		if (Upsert.Name.IsEmpty() || Upsert.Name.View().Contains('/') || Upsert.Id == InvalidMountId)
		{
			Violation(
				root, FString::Format("mount upsert '{}' with id {} is malformed: ignored", Upsert.Name, Upsert.Id));
			return;
		}
		const std::vector<SMountRow>& mounts = *T.Mounts;
		const SMountRow* byName = FindMountRow(T, Upsert.Name);
		if (byName != nullptr)
		{
			if (byName->Id != Upsert.Id)
			{
				Violation(
					root,
					FString::Format(
						"mount {} has id {}; an upsert with id {} contradicts it: ignored", Upsert.Name, byName->Id,
						Upsert.Id));
			}
			else if (byName->bCaseSensitive != Upsert.bCaseSensitive)
			{
				SetMountCaseRule(Upsert.Id, Upsert.bCaseSensitive);
			}
			return;
		}
		if (Upsert.Id < mounts.size() && !mounts[Upsert.Id].Name.IsEmpty())
		{
			const FString other = JoinMountPath(mounts[Upsert.Id].Name, FStringView());
			Violation(
				other,
				FString::Format(
					"mount id {} belongs to {}; an upsert of {} with that id contradicts it: ignored", Upsert.Id, other,
					root));
			return;
		}

		std::vector<SMountRow> updated = mounts;
		if (updated.size() <= Upsert.Id)
		{
			updated.resize(Upsert.Id + 1u);
		}
		SMountRow& row = updated[Upsert.Id];
		row.Name = Upsert.Name;
		row.Id = Upsert.Id;
		row.bCaseSensitive = Upsert.bCaseSensitive;
		T.Mounts = std::make_shared<const std::vector<SMountRow>>(std::move(updated));
		const uint32 rootFolder = CreateFolderRow(InvalidRow, root, Upsert.Id, Upsert.Name);
		UpdateMount(Upsert.Id, [&] (SMountRow& Mount) { Mount.RootFolder = rootFolder; });
	}

	// The mount root's volume changed its case rule since the mount was registered (a snapshot's mounts are
	// adopted first, then CMountTable's upserts arrive): the FILES and FOLDERS path indices of its rows are
	// rebuilt under the new rule, so FindFile and FindFolder answer for the volume as it is now.
	void SetMountCaseRule (MountId Id, bool bCaseSensitive)
	{
		const FString name = (*T.Mounts)[Id].Name;
		log::Info(
			log::Assets, "registry: mount {} is now case-{}: its path indices are rebuilt", name,
			bCaseSensitive ? "sensitive" : "insensitive");
		const uint32 fileRows = T.Files.Folder.Size();
		for (uint32 row = 0u; row < fileRows; ++row)
		{
			if (T.Files.Folder[row] != InvalidRow && T.Files.Mount[row] == Id)
			{
				const FStringView path = T.Paths.Get(T.Files.Path[row]);
				T.Indices.FilesByPath.Erase(HashMountRule(path, !bCaseSensitive), row, Epoch);
				T.Indices.FilesByPath.Insert(HashMountRule(path, bCaseSensitive), row, Epoch);
			}
		}
		const uint32 folderRows = T.Folders.Mount.Size();
		for (uint32 row = 0u; row < folderRows; ++row)
		{
			if (T.Folders.Mount[row] == Id)
			{
				const FStringView path = T.Paths.Get(T.Folders.Path[row]);
				T.Indices.FoldersByPath.Erase(HashMountRule(path, !bCaseSensitive), row, Epoch);
				T.Indices.FoldersByPath.Insert(HashMountRule(path, bCaseSensitive), row, Epoch);
			}
		}
		UpdateMount(Id, [&] (SMountRow& Mount) { Mount.bCaseSensitive = bCaseSensitive; });
	}

	template <typename TEdit>
	void UpdateMount (MountId Id, TEdit&& Edit)
	{
		std::vector<SMountRow> updated = *T.Mounts;
		Edit(updated[Id]);
		T.Mounts = std::make_shared<const std::vector<SMountRow>>(std::move(updated));
	}

	void MarkIntervalsDirty (MountId Mount)
	{
		if (DirtyIntervals.size() <= Mount)
		{
			DirtyIntervals.resize(Mount + 1u, 0u);
		}
		DirtyIntervals[Mount] = 1u;
	}

	// ---------------- Folders ----------------

	bool LessChildName (uint32 A, uint32 B) const
	{
		return LessPortableThenBytes(T.Names.Get(T.Folders.Name[A]), T.Names.Get(T.Folders.Name[B]));
	}

	uint32 CreateFolderRow (uint32 Parent, FStringView Path, MountId Mount, FStringView Name)
	{
		SFoldersTable& folders = T.Folders;
		const uint32 row = folders.Parent.Append(Parent, Epoch);
		folders.Name.Append(T.Names.Intern(Name, Epoch), Epoch);
		folders.PreorderBegin.Append(0u, Epoch);
		folders.PreorderEnd.Append(0u, Epoch);
		folders.RuleFile.Append(InvalidRow, Epoch);
		folders.Path.Append(T.Paths.Add(Path, Epoch), Epoch);
		folders.Mount.Append(Mount, Epoch);
		const bool bCaseSensitive = (*T.Mounts)[Mount].bCaseSensitive;
		T.Indices.FoldersByPath.Insert(HashMountRule(Path, bCaseSensitive), row, Epoch);
		T.Indices.FoldersByPortablePath.Insert(HashPortable(Path), row, Epoch);
		W.FolderChildren.resize(row + 1u);
		W.FolderFiles.resize(row + 1u);
		if (Parent != InvalidRow)
		{
			std::vector<uint32>& children = W.FolderChildren[Parent];
			children.insert(
				std::lower_bound(
					children.begin(), children.end(), row, [&] (uint32 A, uint32 B) { return LessChildName(A, B); }),
				row);
		}
		++T.LiveFolders;
		MarkIntervalsDirty(Mount);
		return row;
	}

	// The folder of that exact spelling, created with its missing parents. InvalidRow for a malformed path.
	// Iterative (deep trees must not exhaust the stack): up to the nearest folder that exists, then down.
	uint32 EnsureFolder (FStringView Path, const SMountRow& Mount)
	{
		std::vector<FStringView> missing;
		uint32 parent = InvalidRow;
		for (FStringView current = Path;;)
		{
			const uint32 existing = FindFolderRowExact(T, current);
			if (existing != InvalidRow)
			{
				parent = existing;
				break;
			}
			const FStringView up = GetMountPathParent(current);
			if (up.IsEmpty())
			{
				parent = Mount.RootFolder;
				break;
			}
			missing.push_back(current);
			current = up;
		}
		for (auto it = missing.rbegin(); it != missing.rend() && parent != InvalidRow; ++it)
		{
			parent = CreateFolderRow(parent, *it, Mount.Id, GetMountPathLeaf(*it));
		}
		return parent;
	}

	void UpsertFolder (FStringView Path)
	{
		if (!IsWellFormedMountPath(Path))
		{
			Violation(Path, FString::Format("folder path '{}' is not a well-formed mount path", Path));
			return;
		}
		if (const SMountRow* mount = GetMount(Path, Path))
		{
			EnsureFolder(Path, *mount);
		}
	}

	void RemoveFolderPath (FStringView Path)
	{
		const uint32 row = FindFolderRowExact(T, Path);
		if (row != InvalidRow)
		{
			RemoveFolderSubtree(row);
		}
		ClearProblems(Path, (1u << ProblemSourceCount) - 1u, true);
	}

	// Children before their parent, with an explicit stack (deep trees must not exhaust the thread's).
	void RemoveFolderSubtree (uint32 Root)
	{
		std::vector<std::pair<uint32, bool>> stack { { Root, false } };
		while (!stack.empty())
		{
			const auto [row, bExpanded] = stack.back();
			if (!bExpanded)
			{
				stack.back().second = true;
				for (const uint32 child : W.FolderChildren[row])
				{
					stack.emplace_back(child, false);
				}
				continue;
			}
			stack.pop_back();
			RemoveFolderRow(row);
		}
	}

	// One folder whose children are gone: its files, its rule file, its index entries and its parent's link.
	void RemoveFolderRow (uint32 Row)
	{
		std::vector<uint32>& files = W.FolderFiles[Row];
		while (!files.empty())
		{
			const size_t before = files.size();
			RemoveFile(files.back());
			if (files.size() == before)
			{
				files.pop_back();   // never happens: a listed file is live and removing it unlists it
			}
		}
		SFoldersTable& folders = T.Folders;
		if (folders.RuleFile[Row] != InvalidRow)
		{
			RemoveRuleFileRow(folders.RuleFile[Row]);
		}
		const MountId mount = folders.Mount[Row];
		MarkIntervalsDirty(mount);
		const uint32 parent = folders.Parent[Row];
		if (parent == InvalidRow)
		{
			return;   // a mount root stays (empty)
		}
		std::vector<uint32>& siblings = W.FolderChildren[parent];
		siblings.erase(std::find(siblings.begin(), siblings.end(), Row));
		const FStringView path = T.Paths.Get(folders.Path[Row]);
		T.Indices.FoldersByPath.Erase(HashMountRule(path, (*T.Mounts)[mount].bCaseSensitive), Row, Epoch);
		T.Indices.FoldersByPortablePath.Erase(HashPortable(path), Row, Epoch);
		folders.Mount.Set(Row, InvalidMountId, Epoch);
		--T.LiveFolders;
	}

	// Pre-order numbering of one mount's folders, siblings by (fold, bytes); writes only changed values.
	void RecomputeIntervals (MountId Mount)
	{
		if (Mount >= T.Mounts->size() || (*T.Mounts)[Mount].RootFolder == InvalidRow)
		{
			return;
		}
		struct SFrame
		{
			uint32 Folder;
			uint32 NextChild;
		};
		std::vector<SFrame> stack;
		uint32 counter = 0u;
		const uint32 root = (*T.Mounts)[Mount].RootFolder;
		T.Folders.PreorderBegin.SetIfChanged(root, counter++, Epoch);
		stack.push_back({ root, 0u });
		while (!stack.empty())
		{
			SFrame& frame = stack.back();
			const std::vector<uint32>& children = W.FolderChildren[frame.Folder];
			if (frame.NextChild < children.size())
			{
				const uint32 child = children[frame.NextChild++];
				T.Folders.PreorderBegin.SetIfChanged(child, counter++, Epoch);
				stack.push_back({ child, 0u });
			}
			else
			{
				T.Folders.PreorderEnd.SetIfChanged(frame.Folder, counter, Epoch);
				stack.pop_back();
			}
		}
	}

	// ---------------- Rule files ----------------

	void UpsertRuleFile (const SRuleFileUpsert& Upsert)
	{
		const SMountRow* mount = FindMountRow(T, Upsert.MountName);
		const FString subject =
			Upsert.FolderMountPath.IsEmpty() ? JoinMountPath(Upsert.MountName, FStringView()) : Upsert.FolderMountPath;
		if (mount == nullptr)
		{
			Violation(subject, FString::Format("rule file of unknown mount '{}'", Upsert.MountName));
			return;
		}
		SRuleFilesTable& ruleFiles = T.RuleFiles;
		if (Upsert.FolderMountPath.IsEmpty())
		{
			if (mount->ConfigRuleFile != InvalidRow)
			{
				ruleFiles.RulesHash.SetIfChanged(mount->ConfigRuleFile, Upsert.RulesHash, Epoch);
				return;
			}
			const uint32 row = AppendRuleFileRow(mount->Id, InvalidRow, Upsert.RulesHash);
			UpdateMount(mount->Id, [&] (SMountRow& Mount) { Mount.ConfigRuleFile = row; });
			return;
		}
		const SMountRow* pathMount = FindMountRowForPath(T, Upsert.FolderMountPath);
		if (!IsWellFormedMountPath(Upsert.FolderMountPath) || pathMount != mount)
		{
			Violation(
				subject,
				FString::Format(
					"rule file folder '{}' is not a folder of mount {}", Upsert.FolderMountPath, Upsert.MountName));
			return;
		}
		const uint32 folder = EnsureFolder(Upsert.FolderMountPath, *mount);
		if (folder == InvalidRow)
		{
			return;
		}
		const uint32 existing = T.Folders.RuleFile[folder];
		if (existing != InvalidRow)
		{
			ruleFiles.RulesHash.SetIfChanged(existing, Upsert.RulesHash, Epoch);
			return;
		}
		T.Folders.RuleFile.Set(folder, AppendRuleFileRow(mount->Id, folder, Upsert.RulesHash), Epoch);
	}

	uint32 AppendRuleFileRow (MountId Mount, uint32 Folder, uint64 RulesHash)
	{
		SRuleFilesTable& ruleFiles = T.RuleFiles;
		const uint32 row = ruleFiles.Mount.Append(Mount, Epoch);
		ruleFiles.Folder.Append(Folder, Epoch);
		ruleFiles.RulesHash.Append(RulesHash, Epoch);
		++T.LiveRuleFiles;
		return row;
	}

	void RemoveRuleFile (const SRuleFileUpsert& Remove)
	{
		const SMountRow* mount = FindMountRow(T, Remove.MountName);
		if (mount == nullptr)
		{
			return;
		}
		if (Remove.FolderMountPath.IsEmpty())
		{
			if (mount->ConfigRuleFile != InvalidRow)
			{
				RemoveRuleFileRow(mount->ConfigRuleFile);
			}
			return;
		}
		const uint32 folder = FindFolderRowExact(T, Remove.FolderMountPath);
		if (folder != InvalidRow && T.Folders.RuleFile[folder] != InvalidRow)
		{
			RemoveRuleFileRow(T.Folders.RuleFile[folder]);
		}
	}

	void RemoveRuleFileRow (uint32 Row)
	{
		SRuleFilesTable& ruleFiles = T.RuleFiles;
		const MountId mount = ruleFiles.Mount[Row];
		if (mount == InvalidMountId)
		{
			return;
		}
		const uint32 folder = ruleFiles.Folder[Row];
		if (folder == InvalidRow)
		{
			UpdateMount(mount, [] (SMountRow& Mount) { Mount.ConfigRuleFile = InvalidRow; });
		}
		else
		{
			T.Folders.RuleFile.Set(folder, InvalidRow, Epoch);
		}
		ruleFiles.Mount.Set(Row, InvalidMountId, Epoch);
		--T.LiveRuleFiles;
	}

	// ---------------- Files ----------------

	// The CompanionRefs entry of Path (portable fold), or InvalidRow.
	uint32 FindCompanionRef (FStringView Path, uint64 PortableHash) const
	{
		uint32 found = InvalidRow;
		W.CompanionRefsByFold.ForEach(PortableHash, [&] (uint32 Index)
		{
			if (EqualPortable(T.Paths.Get(W.CompanionRefs[Index].Path), Path))
			{
				found = Index;
				return false;
			}
			return true;
		});
		return found;
	}

	[[nodiscard]] bool IsNamedCompanion (FStringView Path, uint64 PortableHash) const
	{
		if (W.CompanionRefs.empty())
		{
			return false;
		}
		const uint32 ref = FindCompanionRef(Path, PortableHash);
		return ref != InvalidRow && W.CompanionRefs[ref].Count > 0u;
	}

	// A meta (EFileClass::Meta) is never a companion, whatever a record names.
	EFileClass EffectiveClass (FStringView Path, EFileClass BaseClass, uint64 PortableHash) const
	{
		return BaseClass != EFileClass::Meta && IsNamedCompanion(Path, PortableHash)
			? EFileClass::Companion
			: BaseClass;
	}

	EFileClass EffectiveClass (FStringView Path, EFileClass BaseClass) const
	{
		return W.CompanionRefs.empty() || BaseClass == EFileClass::Meta
			? BaseClass
			: EffectiveClass(Path, BaseClass, HashPortable(Path));
	}

	// The FILES row of that exact spelling, created (with its folders) as Class when missing. InvalidRow on a violation.
	uint32 EnsureFile (FStringView Path, FStringView ItemPath, bool& bOutCreated, EFileClass Class = EFileClass::Asset)
	{
		bOutCreated = false;
		if (!IsWellFormedMountPath(Path) || !HasRelativePart(Path))
		{
			Violation(ItemPath, FString::Format("file path '{}' is not a well-formed mount path of a file", Path));
			return InvalidRow;
		}
		const uint32 existing = FindFileRowExact(T, Path);
		if (existing != InvalidRow)
		{
			return existing;
		}
		const SMountRow* mount = GetMount(Path, ItemPath);
		if (mount == nullptr)
		{
			return InvalidRow;
		}
		const uint32 folder = EnsureFolder(GetMountPathParent(Path), *mount);
		if (folder == InvalidRow)
		{
			return InvalidRow;
		}
		bOutCreated = true;
		SNewFile file;
		file.Class = Class;
		file.MetaSource = Class == EFileClass::Meta ? FindSharedMetaSource(Path) : InvalidRow;
		if (file.MetaSource == InvalidRow)
		{
			file.LeafName = T.Names.Intern(GetMountPathLeaf(Path), Epoch);
		}
		return CreateFileRow(folder, Path, *mount, file);
	}

	// The live row whose path + ".meta" is MetaPath byte for byte, which is no meta (its bytes carry the tail), or
	// InvalidRow: a meta created now shares its bytes (SFilesTable).
	uint32 FindSharedMetaSource (FStringView MetaPath) const noexcept
	{
		if (!MetaPath.EndsWith(FStringView(SharedMetaTail)) || MetaPath.Len() <= SharedMetaTail.Len())
		{
			return InvalidRow;
		}
		const uint32 source = FindFileRowExact(T, MetaPath.LeftChop(SharedMetaTail.Len()));
		return source != InvalidRow && T.Files.BaseClass[source] != EFileClass::Meta ? source : InvalidRow;
	}


	// What CreateFileRow writes into a new FILES row (an upsert's file starts as class Asset with no stats until
	// the upsert says otherwise), and the hashes it shares with its caller.
	struct SNewFile
	{
		uint32 PathId = InvalidRow;       // PATHS (with the tail unless Class is Meta); InvalidRow: CreateFileRow adds the path
		uint32 LeafName = InvalidRow;     // NAMES; unused with MetaSource
		uint32 MetaSource = InvalidRow;   // a meta's: the row whose bytes it shares (FindSharedMetaSource), PathId unused
		uint64 MountRuleHash = 0u;        // HashMountRule of the path; 0: CreateFileRow computes it
		uint64 PortableHash = 0u;         // out: HashPortable of the path
		uint64 Size = 0u;
		int64 MTime = 0;
		platform::SFileIdentity Identity;
		hash::SContentHash ContentHash;
		uint64 MetaHash = 0u;
		EFileClass Class = EFileClass::Asset;
		EMetaState MetaState = EMetaState::PendingMeta;
		bool bIndexLater = false;   // the caller lists the row in the path indices (bulk adoption)
	};


	// A new FILES row in Folder, listed in the path indices. Path: with MetaSource, the view of its shared bytes.
	uint32 CreateFileRow (uint32 Folder, FStringView Path, const SMountRow& Mount, SNewFile& File)
	{
		SFilesTable& files = T.Files;
		const uint32 row = files.Folder.Append(Folder, Epoch);
		char buffer[registry_detail::FastCaseBytes];
		FString heap;
		const FStringView folded = FoldPortable(Path, buffer, heap);
		File.PortableHash = folded.GetData() == buffer ? hash::HashBytes(buffer, folded.Len()) : HashPortable(Path);
		if (File.MetaSource != InvalidRow)
		{
			const uint32 tail = SharedMetaTail.Len();
			files.LeafName.Append(SharedMetaLeafBit | File.MetaSource, Epoch);
			files.Path.Append(
				T.Paths.AddRef(CStringPool::Extend(T.Paths.GetRef(files.Path[File.MetaSource]), tail), Epoch), Epoch);
			files.FoldedPath.Append(CStringPool::Extend(files.FoldedPath[File.MetaSource], tail), Epoch);
		}
		else
		{
			// A row that is no meta keeps the tail after its path and folded path, for the meta that may share them.
			const FStringView tail = File.Class != EFileClass::Meta ? FStringView(SharedMetaTail) : FStringView();
			files.LeafName.Append(File.LeafName, Epoch);
			const uint32 pathId = File.PathId != InvalidRow ? File.PathId : T.Paths.AddWithTail(Path, tail, Epoch);
			files.Path.Append(pathId, Epoch);
			files.FoldedPath.Append(
				folded == Path ? T.Paths.GetRef(pathId) : T.Paths.StoreWithTail(folded, tail), Epoch);
		}
		files.Mount.Append(Mount.Id, Epoch);
		files.Size.Append(File.Size, Epoch);
		files.MTime.Append(File.MTime, Epoch);
		files.Identity.Append(File.Identity, Epoch);
		files.ContentHash.Append(File.ContentHash, Epoch);
		files.MetaHash.Append(File.MetaHash, Epoch);
		const EFileClass fileClass = EffectiveClass(Path, File.Class, File.PortableHash);
		files.Class.Append(fileClass, Epoch);
		if (fileClass == EFileClass::Companion && !bBulk)
		{
			TouchedRecordPaths.insert(FString(Path));   // edges to the path now find a companion
		}
		files.BaseClass.Append(File.Class, Epoch);
		files.MetaState.Append(File.MetaState, Epoch);
		files.Record.Append(InvalidRow, Epoch);
		files.PathRank.Append(0u, Epoch);   // UpdateFileOrder ranks it at the end of the commit
		NewFiles.push_back(row);
		if (!File.bIndexLater)
		{
			T.Indices.FilesByPath.Insert(
				File.MountRuleHash != 0u ? File.MountRuleHash : HashMountRule(Path, Mount.bCaseSensitive), row, Epoch);
			T.Indices.FilesByPortablePath.Insert(File.PortableHash, row, Epoch);
		}
		W.FileSlot.resize(row + 1u);
		W.FileSlot[row] = static_cast<uint32>(W.FolderFiles[Folder].size());
		W.FolderFiles[Folder].push_back(row);
		++T.LiveFiles;
		T.LiveMetaFiles += File.Class == EFileClass::Meta ? 1u : 0u;
		return row;
	}

	void UpsertFile (const SFileUpsert& Upsert)
	{
		bool bCreated = false;
		const uint32 row = EnsureFile(Upsert.MountPath, Upsert.MountPath, bCreated, Upsert.Class);
		if (row == InvalidRow)
		{
			return;
		}
		SFilesTable& files = T.Files;
		if (files.BaseClass[row] == EFileClass::Meta && Upsert.Class != EFileClass::Meta)
		{
			// No meta any more (only a producer that contradicts the scanner's rule does this): a row that is no meta
			// carries the tail and a name of its own, and a meta created later may share its bytes.
			const FStringView path = T.Paths.Get(files.Path[row]);
			const uint32 pathId = T.Paths.AddWithTail(path, SharedMetaTail, Epoch);
			char buffer[registry_detail::FastCaseBytes];
			FString heap;
			const FStringView folded = FoldPortable(path, buffer, heap);
			files.FoldedPath.Set(
				row, folded == path ? T.Paths.GetRef(pathId) : T.Paths.StoreWithTail(folded, SharedMetaTail), Epoch);
			files.Path.Set(row, pathId, Epoch);
			if ((files.LeafName[row] & SharedMetaLeafBit) != 0u)
			{
				files.LeafName.Set(row, T.Names.Intern(GetMountPathLeaf(path), Epoch), Epoch);
			}
		}
		// What a companion's owners' builds read (§7.6's declared companion): a new row, or another stat or hash.
		const bool bStatChanged = bCreated || files.Size[row] != Upsert.Size || files.MTime[row] != Upsert.MTime
			|| !(files.Identity[row] == Upsert.Identity)
			|| (Upsert.ContentHash.has_value() && !(files.ContentHash[row] == *Upsert.ContentHash));
		files.Size.SetIfChanged(row, Upsert.Size, Epoch);
		files.MTime.SetIfChanged(row, Upsert.MTime, Epoch);
		files.Identity.SetIfChanged(row, Upsert.Identity, Epoch);
		if (Upsert.ContentHash.has_value() && !(files.ContentHash[row] == *Upsert.ContentHash))
		{
			NoteCandidateContent(files.ContentHash[row]);
			NoteCandidateContent(*Upsert.ContentHash);
#if FRT_WITH_DEV_TOOLS
			if (files.Record[row] != InvalidRow)
			{
				W.CandidateLists.ForgetRecord(T, files.Record[row]);
			}
#endif
			files.ContentHash.Set(row, *Upsert.ContentHash, Epoch);
#if FRT_WITH_DEV_TOOLS
			if (files.Record[row] != InvalidRow)
			{
				W.CandidateLists.NoteRecord(T, files.Record[row]);
			}
#endif
		}
		if (Upsert.Meta.has_value())
		{
			files.MetaHash.SetIfChanged(row, Upsert.Meta->Hash, Epoch);
			files.MetaState.SetIfChanged(row, Upsert.Meta->State, Epoch);
		}
		if ((files.BaseClass[row] == EFileClass::Meta) != (Upsert.Class == EFileClass::Meta))
		{
			T.LiveMetaFiles = Upsert.Class == EFileClass::Meta ? T.LiveMetaFiles + 1u : T.LiveMetaFiles - 1u;
		}
		files.BaseClass.SetIfChanged(row, Upsert.Class, Epoch);
		files.Class.SetIfChanged(row, EffectiveClass(Upsert.MountPath, Upsert.Class), Epoch);
		if (bStatChanged && files.Class[row] == EFileClass::Companion)
		{
			NoteCompanionFile(row);   // rewritten, or there again
		}
	}

	// A companion's FILES row whose presence or stat this commit changed: its path goes into the change ring apart from the
	// records (ForEachCompanionChangeSince). No record changed - its owners were not analyzed again - but what their builds
	// read did, so the dev catalog lists their loaded records (decision 37's feed, §7.6).
	void NoteCompanionFile (uint32 Row)
	{
		if (!bBulk)
		{
			CompanionFileChanges.push_back(T.Files.Path[Row]);
		}
	}

	void RemoveFile (uint32 Row)
	{
		SFilesTable& files = T.Files;
		if (files.Folder[Row] == InvalidRow)
		{
			return;
		}
		if (files.Record[Row] != InvalidRow)
		{
			RemoveRecord(files.Record[Row]);
		}
		const FStringView path = T.Paths.Get(files.Path[Row]);
		if (files.Class[Row] == EFileClass::Companion)
		{
			TouchedRecordPaths.insert(FString(path));   // edges to the companion become Unresolved
			NoteCompanionFile(Row);                     // gone
		}
		const MountId mount = files.Mount[Row];
		T.Indices.FilesByPath.Erase(HashMountRule(path, (*T.Mounts)[mount].bCaseSensitive), Row, Epoch);
		T.Indices.FilesByPortablePath.Erase(HashPortable(path), Row, Epoch);
		std::vector<uint32>& siblings = W.FolderFiles[files.Folder[Row]];
		const uint32 slot = W.FileSlot[Row];
		siblings[slot] = siblings.back();
		W.FileSlot[siblings[slot]] = slot;
		siblings.pop_back();
		files.Folder.Set(Row, InvalidRow, Epoch);
		--T.LiveFiles;
		T.LiveMetaFiles -= files.BaseClass[Row] == EFileClass::Meta ? 1u : 0u;
		bFilesRemoved = true;
		ClearProblems(
			path, (1u << SourceIndex(EProblemSource::Analyze)) | (1u << SourceIndex(EProblemSource::Registry)), false);
	}

	// Called when a path starts or stops being named as a companion: its FILES rows change class, and the
	// targets naming it are re-resolved (ETargetState::Companion), whichever comes first, file or record.
	void UpdateCompanionClass (FStringView Path, uint64 PortableHash, bool bCompanion)
	{
		if (!bBulk)
		{
			TouchedRecordPaths.insert(FString(Path));   // bulk adoption resolves every target at the end
		}
		T.Indices.FilesByPortablePath.ForEach(PortableHash, [&] (uint32 Row)
		{
			if (T.Files.Folder[Row] != InvalidRow && EqualPortable(T.Paths.Get(T.Files.Path[Row]), Path))
			{
				const EFileClass baseClass = T.Files.BaseClass[Row];
				const EFileClass fileClass =
					bCompanion && baseClass != EFileClass::Meta ? EFileClass::Companion : baseClass;
				if (!bBulk && T.Files.Class[Row] != fileClass)
				{
					CompanionClassChanges.emplace_back(T.Paths.Get(T.Files.Path[Row]));
				}
				T.Files.Class.SetIfChanged(Row, fileClass, Epoch);
			}
			return true;
		});
	}

	// PathId: the PATHS id of Path.
	void AddCompanionRef (FStringView Path, uint32 PathId)
	{
		const uint64 hash = HashPortable(Path);
		uint32 ref = FindCompanionRef(Path, hash);
		if (ref == InvalidRow)
		{
			ref = static_cast<uint32>(W.CompanionRefs.size());
			W.CompanionRefs.push_back(SCompanionRef { PathId, 0u });
			W.CompanionRefsByFold.Insert(hash, ref, WriterEpoch);
		}
		if (++W.CompanionRefs[ref].Count == 1u)
		{
			UpdateCompanionClass(Path, hash, true);
		}
	}

	// An entry whose count drops to zero stays (with count 0) for the next record that names the path.
	void ReleaseCompanionRef (FStringView Path)
	{
		const uint64 hash = HashPortable(Path);
		const uint32 ref = FindCompanionRef(Path, hash);
		if (ref != InvalidRow && W.CompanionRefs[ref].Count > 0u && --W.CompanionRefs[ref].Count == 0u)
		{
			UpdateCompanionClass(Path, hash, false);
		}
	}

	// The PATHS id of a companion spelling, added the first time it is named.
	uint32 GetCompanionPathId (FStringView Path)
	{
		const uint64 hash = HashExact(Path);
		uint32 found = InvalidRow;
		W.CompanionPathIds.ForEach(hash, [&] (uint32 Id)
		{
			if (T.Paths.Get(Id) == Path)
			{
				found = Id;
				return false;
			}
			return true;
		});
		if (found == InvalidRow)
		{
			found = T.Paths.Add(Path, Epoch);
			W.CompanionPathIds.Insert(hash, found, WriterEpoch);
		}
		return found;
	}

	// ---------------- Type tables ----------------

	// The table of a reflected type, made on first use with the type's keys (§5.2: one table per type with records).
	CTypeTable& EnsureTypeTable (reflect::TypeId Type)
	{
		if (Type >= T.Types.size())
		{
			T.Types.resize(static_cast<size_t>(Type) + 1u);
		}
		CTypeTable& table = T.Types[Type];
		if (table.Type != Type)
		{
			InitTypeTable(table, Type);
		}
		return table;
	}

	/**
	 * A table's keys taken from the type registry now (no rows): what a new table and a dropped one start from. Its stamps
	 * (decision 9): Carried's (the dropped table's), then the adopted image's for the configurations those lack, with the
	 * running configuration's pair set to the type's stamp now.
	 */
	void InitTypeTable (CTypeTable& Table, reflect::TypeId Type, const STypeStamps& Carried = STypeStamps {})
	{
		STypeStamps stamps = Carried;
		if (const auto adopted = W.AdoptedStamps.find(Type); adopted != W.AdoptedStamps.end())
		{
			stamps.MergeAbsent(adopted->second);
		}
		Table = CTypeTable {};
		Table.Type = Type;
		W.TypeTableNames.insert_or_assign(Type, FString(GetTypeName(Type)));
		Table.TagSchemaHash = ComputeTagSchemaHash(Type);
		Table.Stamps = StampForThisConfiguration(stamps, Type);
		Table.bBound = reflect::CTypeRegistry::Get().IsBound(Type);
		for (const reflect::STagKeyInfo& key : GetTagKeys(Type))
		{
			STagKeyDesc desc;
			desc.NameId = T.Names.Intern(key.Name, Epoch);
			desc.Type = key.Type;
			desc.Flags = key.Flags;
			desc.UnitNameId = key.Unit.IsEmpty() ? InvalidRow : T.Names.Intern(key.Unit, Epoch);
			Table.Keys.push_back(desc);
		}
		Table.Columns.resize(Table.Keys.size());
	}

	// The index of the table's key named KeyName under the portable fold, -1 when it has none.
	int32 FindTableKey (const CTypeTable& Table, FStringView KeyName) const noexcept
	{
		for (uint32 key = 0u; key < Table.Keys.size(); ++key)
		{
			if (EqualPortable(T.Names.Get(Table.Keys[key].NameId), KeyName))
			{
				return static_cast<int32>(key);
			}
		}
		return -1;
	}

	uint32 AddTypeRow (reflect::TypeId Type, uint32 RecordValue)
	{
		CTypeTable& table = EnsureTypeTable(Type);
		const uint32 row = table.Records.Append(RecordValue, Epoch);
		table.Dead.Grow(row + 1u, Epoch);
		for (uint32 key = 0u; key < table.Columns.size(); ++key)
		{
			STagColumn& column = table.Columns[key];
			column.Values.Grow(row + 1u, Epoch);
			column.PresentBits.Grow(row + 1u, Epoch);
			if (HasAnyFlags(table.Keys[key].Flags, ETagFlags::MultiValue))
			{
				column.MultiRanges.Grow(row + 1u, Epoch);
			}
		}
		++table.LiveRows;
		return row;
	}

	// Tombstones a type row; its MultiValue lists and STRINGS entries become garbage (CompactRecordTables).
	void KillTypeRow (reflect::TypeId Type, uint32 Row)
	{
		CTypeTable& table = T.Types[Type];
		if (table.Dead.Test(Row))
		{
			return;
		}
		table.Dead.Set(Row, true, Epoch);
		--table.LiveRows;
		for (uint32 key = 0u; key < table.Keys.size(); ++key)
		{
			if (table.Columns[key].PresentBits.Test(Row))
			{
				T.GarbagePoolItems += CountPoolItems(table.Keys[key], table.Columns[key], Row);
			}
		}
	}

	// The pool items a present value of a row holds: its MultiValue list and the STRINGS entries it names.
	static uint32 CountPoolItems (const STagKeyDesc& Desc, const STagColumn& Column, uint32 Row) noexcept
	{
		const bool bString = Desc.Type == ETagType::String;
		if (HasAnyFlags(Desc.Flags, ETagFlags::MultiValue))
		{
			const uint32 count = Column.MultiRanges[Row].Count;
			return bString ? count * 2u : count;
		}
		return bString ? 1u : 0u;
	}

	// The bits a value is stored as: a Name interned, a String in STRINGS, else Value.Bits. Old: the bits the
	// row holds for the key; a String with the same text keeps its STRINGS entry.
	uint64 EncodeTag (ETagType Type, const STagValue& Value, const uint64* Old)
	{
		if (Type == ETagType::Name)
		{
			return T.Names.Intern(Value.Text, Epoch);
		}
		if (Type == ETagType::String)
		{
			if (Old != nullptr && T.Strings.Get(static_cast<uint32>(*Old)) == Value.Text.View())
			{
				return *Old;
			}
			return T.Strings.Add(Value.Text, Epoch);
		}
		return Value.Bits;
	}

	/**
	 * Writes every key of a type row from Tags; a key Tags does not name becomes absent. Row may be a reused
	 * row that holds the record's previous tags: values, MultiValue lists and STRINGS entries that did not
	 * change stay as they are, so re-upserting the same tags writes nothing and leaves no garbage. OnlyKeys (one
	 * entry per key of the table, 1: written): only those keys are written, the others keep what the row holds, and
	 * a tag naming another key is dropped (logged; ApplyComputedTags writes the computed keys alone this way).
	 */
	void WriteTags (
		reflect::TypeId Type,
		uint32 Row,
		const std::vector<STagDecl>& Tags,
		FStringView Subject,
		const std::vector<uint8>* OnlyKeys = nullptr)
	{
		CTypeTable& table = EnsureTypeTable(Type);
		const FStringView typeName = GetTypeName(Type);
		const uint32 keyCount = static_cast<uint32>(table.Keys.size());
		// The per-key lists are the writer's scratch, kept across rows (a table's thousands of rows allocate them once).
		if (TagValueScratch.size() < keyCount)
		{
			TagValueScratch.resize(keyCount);
		}
		std::vector<std::vector<const STagValue*>>& values = TagValueScratch;
		for (uint32 key = 0u; key < keyCount; ++key)
		{
			values[key].clear();
		}
		// Producers emit tags in column order (MultiValue keys repeat), so the key after the last match, or the last
		// match itself, is tried before the scan: a row costs O(tags) compares instead of O(tags x keys).
		uint32 hint = 0u;
		for (const STagDecl& tag : Tags)
		{
			int32 found = -1;
			for (const uint32 candidate : { hint, hint + 1u })
			{
				// The producer's spelling is the key's as a rule: a byte compare before the portable fold.
				const FStringView name =
					candidate < keyCount ? T.Names.Get(table.Keys[candidate].NameId) : FStringView();
				if (candidate < keyCount && (name == tag.Key.View() || EqualPortable(name, tag.Key)))
				{
					found = static_cast<int32>(candidate);
					break;
				}
			}
			if (found < 0)
			{
				found = FindTableKey(table, tag.Key);
			}
			if (found >= 0)
			{
				hint = static_cast<uint32>(found);
			}
			if (found < 0)
			{
				Violation(Subject, FString::Format("tag '{}' is not a key of {}: dropped", tag.Key, typeName));
				continue;
			}
			const std::optional<uint32> key = static_cast<uint32>(found);
			if (OnlyKeys != nullptr && (*OnlyKeys)[*key] == 0u)
			{
				log::Warning(
					log::Assets, "registry: {}: tag '{}' of {} is not a computed tag: dropped", Subject, tag.Key,
					typeName);
				continue;
			}
			const STagKeyDesc& desc = table.Keys[*key];
			if (tag.Value.Type != desc.Type)
			{
				Violation(
					Subject,
					FString::Format(
						"tag '{}' of {} is {}, not {}: dropped", tag.Key, typeName, enum_::ToString(tag.Value.Type),
						enum_::ToString(desc.Type)));
				continue;
			}
			if (!HasAnyFlags(desc.Flags, ETagFlags::MultiValue) && !values[*key].empty())
			{
				Violation(
					Subject,
					FString::Format(
						"tag '{}' of {} is not MultiValue and repeats: the first value is kept", tag.Key, typeName));
				continue;
			}
			values[*key].push_back(&tag.Value);
		}
		for (uint32 key = 0u; key < keyCount; ++key)
		{
			if (OnlyKeys != nullptr && (*OnlyKeys)[key] == 0u)
			{
				continue;
			}
			const STagKeyDesc& desc = table.Keys[key];
			STagColumn& column = table.Columns[key];
			const bool bWasPresent = column.PresentBits.Test(Row);
			const std::vector<const STagValue*>& list = values[key];
			if (list.empty())
			{
				if (bWasPresent)
				{
					T.GarbagePoolItems += CountPoolItems(desc, column, Row);
					column.PresentBits.Set(Row, false, Epoch);
					if (HasAnyFlags(desc.Flags, ETagFlags::MultiValue))
					{
						column.MultiRanges.SetIfChanged(Row, SPoolRange {}, Epoch);
					}
				}
				continue;
			}
			if (!HasAnyFlags(desc.Flags, ETagFlags::MultiValue))
			{
				const uint64 old = column.Values[Row];
				const uint64 bits = EncodeTag(desc.Type, *list[0], bWasPresent ? &old : nullptr);
				if (bWasPresent && desc.Type == ETagType::String && bits != old)
				{
					++T.GarbagePoolItems;
				}
				column.Values.SetIfChanged(Row, bits, Epoch);
				column.PresentBits.Set(Row, true, Epoch);
				continue;
			}
			// A MultiValue list: kept when every item is the same, else appended anew.
			const SPoolRange oldRange = bWasPresent ? column.MultiRanges[Row] : SPoolRange {};
			std::vector<uint64>& items = MultiItemScratch;
			items.clear();
			bool bSame = oldRange.Count == list.size();
			for (uint32 i = 0u; i < list.size(); ++i)
			{
				const uint64 oldItem = bSame ? column.Multi[oldRange.Begin + i] : 0u;
				items.push_back(EncodeTag(desc.Type, *list[i], bSame ? &oldItem : nullptr));
				bSame = bSame && items.back() == oldItem;
			}
			if (!bSame)
			{
				if (bWasPresent)
				{
					T.GarbagePoolItems += CountPoolItems(desc, column, Row);
				}
				const uint32 begin = column.Multi.Append(items, Epoch);
				column.MultiRanges.Set(Row, SPoolRange { begin, static_cast<uint32>(items.size()) }, Epoch);
			}
			column.Values.SetIfChanged(Row, items[0], Epoch);
			column.PresentBits.Set(Row, true, Epoch);
		}
	}

	// ---------------- Reference tags of the text forms (M5) ----------------

	/**
	 * The gatherer writes an AssetRef or RowRef tag only for a reference in the `$asset` map form, which carries its id; a
	 * mount path, `Alias:Name` or `DataTable:T#Row` - every reference cell of a CSV table among them - yields a Path or
	 * Name edge alone, which the store resolves. So the store writes the id such an edge resolves to into the tag of the
	 * edge's field, as the map form would have it: MakeAssetId64 of the target record and of the sub-entry the edge names
	 * (a row's RowId, also of a row the table lacks, as `{ $asset, row }` writes it). An unresolved edge leaves the tag
	 * absent. The key is the one the edge's field path names (FindReferenceField: the reference field's path) in its
	 * source's type, the record's or its row's row type, when it is a single-valued AssetRef or RowRef key; a reference
	 * inside an array (a MultiValue key) keeps what the gatherer wrote. Written for every record a commit upserts (its
	 * tags were written anew), every record a target of which resolved anew or changed its GUID in place
	 * (MarkReferenceTagsOfRenamedIds), and every record BindPending moves to its type (WriteReferenceTagsOfChanged); the
	 * bulk adoption derives them for every adopted record (FinishAdoption), so an image's tags never outlive what its
	 * edges resolve to here.
	 */
	int32 FindReferenceTagKey (reflect::TypeId Type, FStringView Path)
	{
		TStringMap<int32>& cache = ReferenceTagKeys[Type];
		if (const auto found = cache.find(Path); found != cache.end())
		{
			return found->second;
		}
		const int32 key = ComputeReferenceTagKey(Type, Path);
		cache.emplace(FString(Path), key);
		return key;
	}

	// FindReferenceTagKey's answer, uncached (reads only: the bulk adoption calls it from its chunks).
	int32 ComputeReferenceTagKey (reflect::TypeId Type, FStringView Path) const
	{
		const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
		const CTypeTable* table = FindTypeTable(T, Type);
		if (info == nullptr || !info->bBound || table == nullptr || Path.IsEmpty())
		{
			return -1;
		}
		const reflect::SReferenceInfo* reference = FindReferenceField(*info, Path);
		const int32 found = reference != nullptr ? FindTableKey(*table, reference->Path) : -1;
		if (found < 0)
		{
			return -1;
		}
		const STagKeyDesc& desc = table->Keys[static_cast<uint32>(found)];
		const bool bReference = desc.Type == ETagType::AssetRef || desc.Type == ETagType::RowRef;
		return bReference && !HasAnyFlags(desc.Flags, ETagFlags::MultiValue) ? found : -1;
	}

	/**
	 * The reference tags the text-form edges of the live record Row give (see FindReferenceTagKey): Visit(Type, Key,
	 * TypeRow, Bits) once per key that edges name, Bits nullopt when the tag is absent. FindKey(Type, Path) names the key,
	 * Path being the field's in Type (StripRowFieldHead). A key one edge names takes what that edge resolves to (nullopt:
	 * unresolved). A key several
	 * edges name (a single-valued field written twice: no importer of the engine does it, a test's delta may) holds a value
	 * only when every one of them resolves to the same id, else none, so the answer never depends on the order the edges
	 * are stored in: a commit's replay and an image's bulk adoption, which store them in different orders, agree (M7: the
	 * keys frt.Material's texture fields gave legacy materials' Build|Path edges made the order visible). Keys are visited
	 * in (Type, Key, TypeRow) order: they are gathered, sorted and folded, so a table whose rows each name a key costs
	 * O(n log n), never a search per edge. Reads only.
	 */
	template <typename TFindKey, typename TVisit>
	void ForEachReferenceTag (uint32 Row, TFindKey&& FindKey, TVisit&& Visit) const
	{
		const SAssetsTable& assets = T.Assets;
		if (assets.File[Row] == InvalidRow)
		{
			return;
		}
		struct SKeyTag
		{
			reflect::TypeId Type = reflect::InvalidTypeId;
			uint32 Key = 0u;
			uint32 TypeRow = 0u;
			std::optional<uint64> Bits;
		};
		// A record's keyed edges, one entry per edge: on the stack for an ordinary record, all of them in a vector once there
		// are more than eight (a table's rows, one key each). Sorted and folded per key below.
		constexpr uint32 InlineKeys = 8u;
		SKeyTag inlineKeys[InlineKeys];
		uint32 inlineCount = 0u;
		std::vector<SKeyTag> moreKeys;
		const auto merge = [&] (reflect::TypeId Type, uint32 Key, uint32 TypeRow, std::optional<uint64> Bits)
		{
			if (moreKeys.empty() && inlineCount < InlineKeys)
			{
				inlineKeys[inlineCount++] = SKeyTag { Type, Key, TypeRow, Bits };
				return;
			}
			if (moreKeys.empty())
			{
				moreKeys.assign(inlineKeys, inlineKeys + inlineCount);
			}
			moreKeys.push_back(SKeyTag { Type, Key, TypeRow, Bits });
		};
		ForEachLiveEdge(T, Row, [&] (uint32 EdgeRef)
		{
			const SEdgeRow& edge = GetEdgeRow(T, EdgeRef);
			const STargetRow& target = T.Graph.Targets[edge.Target];
			if (edge.FieldPath == InvalidRow || target.Kind == ETargetKind::Guid)
			{
				return;   // the map form's tag came with the record
			}
			reflect::TypeId type = assets.Type[Row];
			uint32 typeRow = assets.TypeRow[Row];
			FStringView rowKey;
			if (edge.FromSub != 0u)
			{
				if (edge.FromSub > assets.NumSubs[Row])
				{
					return;
				}
				const uint32 sub = assets.FirstSub[Row] + edge.FromSub - 1u;
				type = T.SubEntries.Type[sub];
				typeRow = T.SubEntries.TypeRow[sub];
				rowKey = T.Names.Get(T.SubEntries.Key[sub]);
			}
			if (type == reflect::InvalidTypeId || typeRow == InvalidRow)
			{
				return;
			}
			const int32 key = FindKey(type, StripRowFieldHead(T.Names.Get(edge.FieldPath), edge.FromSub != 0u, rowKey));
			if (key < 0)
			{
				return;
			}
			std::optional<uint64> bits;
			if (target.State == ETargetState::Resolved && target.Resolved != InvalidRow)
			{
				bits = MakeAssetId64(SAssetId { assets.Guid[target.Resolved], GetResolvedSub(T, target) }).Value;
			}
			merge(type, static_cast<uint32>(key), typeRow, bits);
		});
		SKeyTag* const begin = moreKeys.empty() ? inlineKeys : moreKeys.data();
		SKeyTag* const end = moreKeys.empty() ? inlineKeys + inlineCount : moreKeys.data() + moreKeys.size();
		const auto sameKey = [] (const SKeyTag& A, const SKeyTag& B)
		{
			return A.Type == B.Type && A.Key == B.Key && A.TypeRow == B.TypeRow;
		};
		std::sort(begin, end, [] (const SKeyTag& A, const SKeyTag& B)
		{
			return A.Type != B.Type ? A.Type < B.Type : A.Key != B.Key ? A.Key < B.Key : A.TypeRow < B.TypeRow;
		});
		for (const SKeyTag* run = begin; run != end;)
		{
			// One key's edges: a value only when all of them hold the same one (an unresolved edge holds none).
			std::optional<uint64> bits = run->Bits;
			const SKeyTag* next = run + 1;
			for (; next != end && sameKey(*next, *run); ++next)
			{
				if (next->Bits != bits)
				{
					bits = std::nullopt;
				}
			}
			Visit(run->Type, run->Key, run->TypeRow, bits);
			run = next;
		}
	}

	// Whether the tag column of Type's Key holds Bits at TypeRow (nullopt: absent).
	bool HoldsReferenceTag (reflect::TypeId Type, uint32 Key, uint32 TypeRow, std::optional<uint64> Bits) const
	{
		const STagColumn& column = T.Types[Type].Columns[Key];
		const bool bPresent = column.PresentBits.Test(TypeRow);
		return Bits.has_value() ? bPresent && column.Values[TypeRow] == *Bits : !bPresent;
	}

	void WriteReferenceTag (reflect::TypeId Type, uint32 Key, uint32 TypeRow, std::optional<uint64> Bits)
	{
		STagColumn& column = T.Types[Type].Columns[Key];
		if (Bits.has_value())
		{
			column.Values.SetIfChanged(TypeRow, *Bits, Epoch);
			if (!column.PresentBits.Test(TypeRow))
			{
				column.PresentBits.Set(TypeRow, true, Epoch);
			}
		}
		else if (column.PresentBits.Test(TypeRow))
		{
			column.PresentBits.Set(TypeRow, false, Epoch);
		}
	}

	void WriteReferenceTags (uint32 Row)
	{
		ForEachReferenceTag(
			Row, [&] (reflect::TypeId Type, FStringView Path) { return FindReferenceTagKey(Type, Path); },
			[&] (reflect::TypeId Type, uint32 Key, uint32 TypeRow, std::optional<uint64> Bits)
		{
			WriteReferenceTag(Type, Key, TypeRow, Bits);
		});
	}

	void WriteReferenceTagsOfChanged ()
	{
		std::vector<uint32> rows(ReferenceTagRecords.begin(), ReferenceTagRecords.end());
		std::sort(rows.begin(), rows.end());
		for (const uint32 row : rows)
		{
			WriteReferenceTags(row);
		}
		ReferenceTagRecords.clear();
	}

	// ---------------- Records ----------------

	void Touch (uint32 AssetRow, bool bExistedBefore, bool bProblemsAlone = false)
	{
		const auto [it, bInserted] = Touched.try_emplace(AssetRow);
		it->second.bProblemsAlone = bProblemsAlone && (bInserted || it->second.bProblemsAlone);
		if (bInserted)
		{
			it->second.bExistedBefore = bExistedBefore;
			if (bExistedBefore)
			{
				it->second.GuidBefore = T.Assets.Guid[AssetRow];   // every caller touches a row before it sets its GUID
			}
		}
	}

	void MarkDirty (uint32 AssetRow) { DirtyRecords.insert(AssetRow); }

	uint16 InternImporter (FStringView Name)
	{
		if (Name.IsEmpty())
		{
			return InvalidImporter;
		}
		const std::vector<FString>& importers = *T.Importers;
		for (uint32 i = 0u; i < importers.size(); ++i)
		{
			if (importers[i] == Name)
			{
				return static_cast<uint16>(i);
			}
		}
		const uint16 index = static_cast<uint16>(importers.size());
		std::vector<FString> updated = importers;
		updated.push_back(FString(Name));
		T.Importers = std::make_shared<const std::vector<FString>>(std::move(updated));   // frees `importers`
		return index;
	}

	uint32 AppendAssetRow ()
	{
		SAssetsTable& assets = T.Assets;
		const uint32 row = assets.Guid.Append(SGuid {}, Epoch);
		assets.AssetId64.Append(0u, Epoch);
		assets.File.Append(InvalidRow, Epoch);
		assets.Type.Append(reflect::core_types::Get().Unknown, Epoch);
		assets.AssetType.Append(EAssetTypeIndex::Unknown, Epoch);
		assets.Importer.Append(InvalidImporter, Epoch);
		assets.Flags.Append(ERecordFlags::None, Epoch);
		assets.CookRule.Append(ECookRule::Auto, Epoch);
		assets.Chunk.Append(0u, Epoch);
		assets.PrimaryName.Append(InvalidRow, Epoch);
		assets.Labels.Append(SPoolRange {}, Epoch);
		assets.FirstSub.Append(0u, Epoch);
		assets.NumSubs.Append(0u, Epoch);
		assets.TypeRow.Append(InvalidRow, Epoch);
		assets.ImportStatus.Append(EImportStatus::NotAnalyzed, Epoch);
		assets.Problems.Append(0u, Epoch);
		assets.AnalyzeStamp.Append(0u, Epoch);
		assets.Name.Append(InvalidRow, Epoch);
		assets.ChangedRevision.Append(0u, Epoch);
		assets.Companions.Append(SPoolRange {}, Epoch);
		assets.BaseEdges.Append(SPoolRange {}, Epoch);
		assets.BaseEdgesMasked.Grow(row + 1u, Epoch);
		assets.OverflowEdges.Append(SPoolRange {}, Epoch);
		assets.Redirect.Append(InvalidRow, Epoch);
		assets.RowType.Append(reflect::InvalidTypeId, Epoch);
		return row;
	}

	// Drops what an upsert replaces: edges and index entries; the type row and the sub-entries unless the caller
	// reuses them (labels and companions are compared and replaced by SetLabels and SetCompanions).
	void ReleaseRecordContents (uint32 Row, bool bKeepTypeRow, bool bKeepSubEntries)
	{
		SAssetsTable& assets = T.Assets;
		if (!bKeepTypeRow && assets.TypeRow[Row] != InvalidRow)
		{
			KillTypeRow(assets.Type[Row], assets.TypeRow[Row]);
		}
		if (!bKeepSubEntries)
		{
			SSubEntryTable& subs = T.SubEntries;
			const uint32 firstSub = assets.FirstSub[Row];
			for (uint32 i = 0u; i < assets.NumSubs[Row]; ++i)
			{
				const uint32 sub = firstSub + i;
				if (subs.Owner[sub] == InvalidRow)
				{
					continue;
				}
				KillTypeRow(subs.Type[sub], subs.TypeRow[sub]);
				ErasePending(subs.AssetId64[sub]);
				T.Indices.RecordsById64.Erase(MixRegistryKey(subs.AssetId64[sub]), SubEntryBit | sub, Epoch);
				EraseUnderivedRow(Row, sub);
				subs.Owner.Set(sub, InvalidRow, Epoch);
				--T.LiveSubEntries;
			}
			assets.NumSubs.SetIfChanged(Row, 0u, Epoch);
		}

		ErasePending(assets.AssetId64[Row]);
		T.Indices.RecordsById64.Erase(MixRegistryKey(assets.AssetId64[Row]), Row, Epoch);
		T.Indices.RecordsByGuid.Erase(HashGuid(assets.Guid[Row]), Row, Epoch);
		TouchedGuids.insert(HashGuid(assets.Guid[Row]));
	}

	void RemoveRecord (uint32 Row)
	{
		SAssetsTable& assets = T.Assets;
		const uint32 file = assets.File[Row];
		if (file == InvalidRow)
		{
			return;
		}
		Touch(Row, true);
		const FStringView path = T.Paths.Get(T.Files.Path[file]);
		STouch& touch = Touched[Row];
		touch.RemovedPath = T.Files.Path[file];
		NoteCandidateContent(T.Files.ContentHash[file]);
#if FRT_WITH_DEV_TOOLS
		W.CandidateLists.ForgetRecord(T, Row);
#endif
		ReleaseRecordContents(Row, false, false);
		DropEdges(Row);
		DropRedirects(Row);
		SetLabels(Row, {});
		SetCompanions(Row, {}, path);
		T.Indices.RecordsByPortablePath.Erase(HashPortable(path), Row, Epoch);
		TouchedRecordPaths.insert(FString(path));
		T.Files.Record.Set(file, InvalidRow, Epoch);
		assets.File.Set(Row, InvalidRow, Epoch);
		assets.TypeRow.Set(Row, InvalidRow, Epoch);
		--T.LiveRecords;
		UpdatePrimary(Row, true);
		ClearProblems(
			path, (1u << SourceIndex(EProblemSource::Analyze)) | (1u << SourceIndex(EProblemSource::Registry)), false);
		W.VanishedRows.erase(W.VanishedRows.lower_bound({ Row, 0u }), W.VanishedRows.lower_bound({ Row + 1u, 0u }));
		W.Ref009Records.erase(Row);
		bHardGraphChanged = true;   // its hard edges went, and the targets that named it resolve anew
	}

	void UpsertRecord (SRecordUpsert& Upsert)
	{
		const FStringView path = Upsert.FileMountPath;
		bool bCreatedFile = false;
		const uint32 file = EnsureFile(path, path, bCreatedFile);
		if (file == InvalidRow)
		{
			return;
		}
		SAssetsTable& assets = T.Assets;
		const bool bPending = !Upsert.Pending.Name.IsEmpty();
		reflect::TypeId type = bPending ? reflect::InvalidTypeId : Upsert.Type;
		if (type != reflect::InvalidTypeId && !IsRecordType(type))
		{
			Violation(path, FString::Format("record type {} is not a registered struct type: frt.Unknown", type));
			type = reflect::InvalidTypeId;
		}
		if (type == reflect::InvalidTypeId)
		{
			type = reflect::core_types::Get().Unknown;
		}
		EAssetTypeIndex assetType = Upsert.AssetType;
		if (assetType == EAssetTypeIndex::Invalid)
		{
			assetType = bPending ? EAssetTypeIndex::Unknown : GetDefaultAssetType(type);
		}
		else if (!CAssetTypeRegistry::Get().IsValid(assetType))
		{
			Violation(
				path, FString::Format("asset type {} is not registered: frt.Unknown", static_cast<uint32>(assetType)));
			assetType = EAssetTypeIndex::Unknown;
		}

		uint32 row = T.Files.Record[file];
		const bool bExisted = row != InvalidRow;
		const std::vector<SSubPlan> subPlan = PlanSubEntries(Upsert.SubEntries, path, row);
		bool bKeepTypeRow = false;
		bool bKeepSubEntries = false;
		std::vector<std::pair<uint64, FString>> subsBefore;   // a referenced record's sub-entries before their list is rewritten
		bool bTracksSubs = false;
		if (bExisted)
		{
			// The same type and the same sub-entries (SubIds and types, in order) reuse their rows in place:
			// a re-upsert of an unchanged structure (a rules edit, a re-analyzed file) appends nothing.
			bKeepTypeRow = assets.Type[row] == type && assets.TypeRow[row] != InvalidRow;
			bKeepSubEntries = CanReuseSubEntries(row, subPlan);
			if (!bKeepSubEntries)
			{
				PresenceChanged.insert(row);   // its sub-entries may have come or gone
			}
			bTracksSubs = !bKeepSubEntries && TracksSubEntryChanges(row);
			if (bTracksSubs)
			{
				CollectSubEntries(row, subsBefore);
			}
			ReleaseRecordContents(row, bKeepTypeRow, bKeepSubEntries);
		}
		else
		{
			row = AppendAssetRow();
			PresenceChanged.insert(row);
			++T.LiveRecords;
			T.Indices.RecordsByPortablePath.Insert(HashPortable(path), row, Epoch);
			TouchedRecordPaths.insert(FString(path));
		}
		Touch(row, bExisted);
		MarkDirty(row);
		RecordsWithViolations.insert(row);
		ValidatedRecords.push_back(row);
		ReferenceTagRecords.insert(row);   // its tags were written anew: the text forms' reference tags too

		const SGuid guid = Upsert.Guid.IsValid() ? Upsert.Guid : MakeProvisionalGuid(path);
		const uint64 id64 = MakeAssetId64(SAssetId { guid, 0u }).Value;
		assets.Guid.SetIfChanged(row, guid, Epoch);
		assets.AssetId64.SetIfChanged(row, id64, Epoch);
		assets.File.SetIfChanged(row, file, Epoch);
		T.Files.Record.SetIfChanged(file, row, Epoch);
#if FRT_WITH_DEV_TOOLS
		W.CandidateLists.NoteRecord(T, row);
#endif
		T.Indices.RecordsByGuid.Insert(HashGuid(guid), row, Epoch);
		T.Indices.RecordsById64.Insert(MixRegistryKey(id64), row, Epoch);
		TouchedGuids.insert(HashGuid(guid));
		RemoveTombstone(guid);   // a GUID registered again is no longer a removed asset's

		if (!bKeepTypeRow)
		{
			if (bExisted && assets.Type[row] != type)
			{
				MarkReferrersDirty(row);   // REF003 and DATA005 compare their targets' types
				NoteModelsOfImage(row);
			}
			assets.Type.Set(row, type, Epoch);
			assets.TypeRow.Set(row, AddTypeRow(type, row), Epoch);
		}
		assets.AssetType.SetIfChanged(row, assetType, Epoch);
		assets.Importer.SetIfChanged(row, InternImporter(Upsert.Importer), Epoch);
		// A pending record is Schemaless | StaleTags, and a record with a pending sub-entry StaleTags, by the store's own
		// marks (SPendingTypeTags::Added): binding takes away what the store added and keeps what the producer set.
		const ERecordFlags producerFlags = Upsert.Flags & ~ERecordFlags::HasProblems;
		const bool bSubPending = std::any_of(
			Upsert.SubEntries.begin(), Upsert.SubEntries.end(),
			[] (const SSubEntryDecl& Decl) { return !Decl.Pending.Name.IsEmpty(); });
		const ERecordFlags pendingFlags = bPending ? (ERecordFlags::Schemaless | ERecordFlags::StaleTags)
			: bSubPending ? ERecordFlags::StaleTags
			: ERecordFlags {};
		const ERecordFlags addedFlags = pendingFlags & ~producerFlags;
		const bool bKnewLabels = bExisted && KnowsLabels(row);
		const bool bLabelsWerePending = bExisted && HasAnyFlags(assets.Flags[row], ERecordFlags::LabelsPending);
		assets.Flags.SetIfChanged(
			row, producerFlags | addedFlags | (assets.Flags[row] & ERecordFlags::HasProblems), Epoch);
		assets.CookRule.SetIfChanged(row, Upsert.CookRule, Epoch);
		assets.Chunk.SetIfChanged(row, Upsert.Chunk, Epoch);
		assets.PrimaryName.SetIfChanged(
			row, Upsert.PrimaryName.IsEmpty() ? InvalidRow : T.Names.Intern(Upsert.PrimaryName, Epoch), Epoch);
		assets.ImportStatus.SetIfChanged(row, Upsert.ImportStatus, Epoch);
		if (bExisted && KnowsLabels(row) != bKnewLabels)
		{
			MarkReferrersDirty(row);   // REF005 is silent while the file's labels are not known
		}
		if (bExisted && HasAnyFlags(producerFlags, ERecordFlags::LabelsPending) != bLabelsWerePending)
		{
			EntriesChanged[row] = true;
		}
		assets.AnalyzeStamp.SetIfChanged(row, Upsert.AnalyzeStamp, Epoch);
		assets.Name.SetIfChanged(row, T.Names.Intern(GetAssetStem(GetMountPathLeaf(path)), Epoch), Epoch);
		assets.ChangedRevision.SetIfChanged(row, Revision, Epoch);

		// Authored labels (the meta's) first, then the rule labels, each list in its producer's order.
		std::vector<uint32> labels;
		labels.reserve(Upsert.AuthoredLabels.size() + Upsert.RuleLabels.size());
		for (const FString& label : Upsert.AuthoredLabels)
		{
			labels.push_back(T.Names.Intern(label, Epoch));
		}
		for (const FString& label : Upsert.RuleLabels)
		{
			labels.push_back(T.Names.Intern(label, Epoch) | RuleLabelBit);
		}
		SetLabels(row, labels);

		if (bPending)
		{
			WriteTags(type, assets.TypeRow[row], {}, path);
			SetPending(id64, false, Upsert.Pending, Upsert.Tags);
		}
		else
		{
			WriteTags(type, assets.TypeRow[row], Upsert.Tags, path);
			ErasePending(id64);
		}
		SetPendingAdded(id64, addedFlags);
		SetRowType(row, id64, assetType, Upsert, path);
		const bool bRowsChanged = WriteSubEntries(row, guid, subPlan, path, bKeepSubEntries);
		WriteEdges(row, Upsert.Edges, path, bKeepSubEntries);
		SetCompanions(row, Upsert.Companions, path);
		SetRedirects(
			row, guid,
			SRecordLists { Upsert.Aliases, Upsert.FormerPaths, Upsert.FormerNames, MakeBundleRows(row, Upsert, path) },
			path);
		UpdatePrimary(row, bRowsChanged);
		if (bExisted && bRowsChanged)
		{
			NoteSubEntryChanges(row, bTracksSubs ? &subsBefore : nullptr);
		}
	}

	/**
	 * A table's row type (SAssetsTable::RowType), or by name while this process lacks it (SPendingTypeTags::RowTypes; the
	 * caller erased the record's entry). A producer that gives neither - a table built by hand - has its first row's type;
	 * any other record has none.
	 */
	void SetRowType (uint32 Row, uint64 Id64, EAssetTypeIndex AssetType, const SRecordUpsert& Upsert, FStringView Path)
	{
		const bool bTable = AssetType == EAssetTypeIndex::DataTable;
		reflect::TypeId rowType = bTable ? Upsert.RowType : reflect::InvalidTypeId;
		FStringView pending = bTable ? Upsert.PendingRowType.View() : FStringView();
		if (bTable && rowType == reflect::InvalidTypeId && pending.IsEmpty() && !Upsert.SubEntries.empty())
		{
			const SSubEntryDecl& first = Upsert.SubEntries.front();
			pending = first.Pending.Name;
			rowType = pending.IsEmpty() && IsRecordType(first.Type) ? first.Type : reflect::InvalidTypeId;
		}
		if (rowType != reflect::InvalidTypeId && !IsRecordType(rowType))
		{
			Violation(Path, FString::Format("row type {} is not a registered struct type: dropped", rowType));
			rowType = reflect::InvalidTypeId;
		}
		T.Assets.RowType.SetIfChanged(Row, rowType, Epoch);
		if (rowType == reflect::InvalidTypeId && !pending.IsEmpty())
		{
			EditPending().RowTypes[Id64] = FString(pending);
		}
	}

	/**
	 * An upsert's bundle members as rows, after WriteEdges made the targets of its edges: one per distinct (bundle, target),
	 * a bundle's name in the spelling its first member gives it. A member whose edge was dropped is left out with it, and one
	 * that names an edge no bundle holds is refused: the readers of the store's rows find each member's edge again.
	 */
	std::vector<SBundleRow> MakeBundleRows (uint32 Row, const SRecordUpsert& Upsert, FStringView Path)
	{
		std::vector<SBundleRow> rows;
		if (Upsert.Bundles.empty())
		{
			return rows;   // most records: nothing is allocated for them
		}
		std::unordered_set<uint32> held;   // the targets of the edges that were kept and that a bundle holds
		ForEachLiveEdge(T, Row, [&] (uint32 EdgeRef)
		{
			const SEdgeRow& edge = GetEdgeRow(T, EdgeRef);
			if (IsBundleEdge(edge.Flags))
			{
				held.insert(edge.Target);
			}
		});
		CBundleRowSet unique(T.Names);
		for (const SBundleDecl& bundle : Upsert.Bundles)
		{
			if (bundle.Edge >= Upsert.Edges.size() || bundle.Bundle.IsEmpty())
			{
				Violation(
					Path,
					FString::Format(
						"a member of bundle '{}' names edge {} of {}: dropped", bundle.Bundle, bundle.Edge,
						Upsert.Edges.size()));
				continue;
			}
			const SEdgeDecl& edge = Upsert.Edges[bundle.Edge];
			if (!IsBundleEdge(edge.Flags))
			{
				Violation(
					Path,
					FString::Format(
						"a member of bundle '{}' names edge {} ('{}'), which no bundle holds: dropped", bundle.Bundle,
						bundle.Edge, edge.FieldPath));
				continue;
			}
			SBundleRow row;
			row.Target =
				!edge.TargetName.IsEmpty() ? FindNameTarget(edge.TargetName) : FindTarget(edge.Target, edge.TargetPath);
			if (row.Target == InvalidRow || !held.contains(row.Target))
			{
				continue;
			}
			row.Bundle = T.Names.Intern(bundle.Bundle, Epoch);
			row.Field = bundle.FieldPath.IsEmpty() ? InvalidRow : T.Names.Intern(bundle.FieldPath, Epoch);
			unique.Add(row, rows);
		}
		return rows;
	}

	// ---------------- The main-thread step's computed tags (M5 decision 11, RegistryDelta.h SComputedTagsSet) ----------------

	// Which keys of Type's table hold computed tags (1), matched by name to the type registry's keys; once per commit.
	const std::vector<uint8>& GetComputedKeys (reflect::TypeId Type)
	{
		const auto [it, bNew] = ComputedKeyMasks.try_emplace(Type);
		if (bNew)
		{
			const CTypeTable& table = EnsureTypeTable(Type);
			it->second.assign(table.Keys.size(), 0u);
			for (const reflect::STagKeyInfo& key : GetTagKeys(Type))
			{
				const int32 index = key.ComputedTag >= 0 ? FindTableKey(table, key.Name) : -1;
				if (index >= 0)
				{
					it->second[static_cast<uint32>(index)] = 1u;
				}
			}
		}
		return it->second;
	}

	/**
	 * The computed columns of a record that waits for its main-thread step, and of its rows, written in place, and its
	 * TagsPending cleared (with the StaleTags a journal stored it as, for a replayed item): the record's other columns, its
	 * sub-entry rows, edges, labels and indices stay as they are, so a 5k-row table's follow-up writes one column per row
	 * instead of upserting every row again. A record that no longer waits is left alone, and so is one a snapshot lost part
	 * of (AnalyzeStamp 0, Snapshot.h): the journal's copy of the result would call it complete, and nothing would gather
	 * its edges again while its file stays the same.
	 */
	void ApplyComputedTags (const SComputedTagsSet& Set)
	{
		const FStringView path = Set.FileMountPath;
		const uint32 file = FindFileRowExact(T, path);
		const uint32 row = file != InvalidRow ? T.Files.Record[file] : InvalidRow;
		if (row == InvalidRow || T.Assets.File[row] == InvalidRow || T.Assets.Type[row] != Set.Type
			|| T.Assets.TypeRow[row] == InvalidRow)
		{
			return;
		}
		const ERecordFlags flags = T.Assets.Flags[row];
		const bool bWaits = Set.bReplayed
			? HasAnyFlags(flags, ERecordFlags::StaleTags) && T.Assets.AnalyzeStamp[row] != 0u
				&& !HasAnyFlags(GetPendingAddedFlags(T.Pending.get(), T.Assets.AssetId64[row]), ERecordFlags::StaleTags)
			: HasAnyFlags(flags, ERecordFlags::TagsPending) && !HasAnyFlags(flags, ERecordFlags::StaleTags);
		if (!bWaits)
		{
			return;
		}
		Touch(row, true);
		ValidatedRecords.push_back(row);   // the step ran the validators too: their DATA007 comes with this delta's problems
		const ERecordFlags cleared =
			Set.bReplayed ? (ERecordFlags::TagsPending | ERecordFlags::StaleTags) : ERecordFlags::TagsPending;
		if (Set.RowType == reflect::InvalidTypeId)
		{
			WriteTags(Set.Type, T.Assets.TypeRow[row], Set.Tags, path, &GetComputedKeys(Set.Type));
		}
		else if (IsRecordType(Set.RowType))
		{
			const std::vector<uint8>& computed = GetComputedKeys(Set.RowType);
			SSubEntryTable& subs = T.SubEntries;
			const uint32 first = T.Assets.FirstSub[row];
			const uint32 count = T.Assets.NumSubs[row];
			uint32 next = 0u;   // the rows come in the record's order: each is tried at the position after the last first
			for (const SComputedTagRow& computedRow : Set.Rows)
			{
				const uint32 sub = next < count && subs.SubId[first + next] == computedRow.SubId
					? first + next
					: FindSubEntryRow(T, row, computedRow.SubId);
				if (sub == InvalidRow || subs.Owner[sub] != row || subs.Type[sub] != Set.RowType)
				{
					continue;
				}
				next = sub - first + 1u;
				WriteTags(Set.RowType, subs.TypeRow[sub], computedRow.Tags, path, &computed);
			}
		}
		for (uint32 i = 0u; i < T.Assets.NumSubs[row]; ++i)
		{
			const uint32 sub = T.Assets.FirstSub[row] + i;
			T.SubEntries.Flags.SetIfChanged(sub, T.SubEntries.Flags[sub] & ~cleared, Epoch);
		}
		T.Assets.Flags.SetIfChanged(row, flags & ~cleared, Epoch);
	}

	// ---------------- Sub-entries that come, go or change (M5, REF002) ----------------

	// Whether a record's sub-entries are compared when their list is rewritten: something resolved names the record (a
	// reference, a name target), or the id ledger holds one of its ids, or it lost rows before. A table nothing references
	// costs nothing.
	bool TracksSubEntryChanges (uint32 Row) const
	{
		bool bReferenced = false;
		T.Graph.TargetsByResolved.ForEach(MixRegistryKey(Row), [&] (uint32)
		{
			bReferenced = true;
			return false;
		});
		if (bReferenced)
		{
			return true;
		}
		const auto vanished = W.VanishedRows.lower_bound({ Row, 0u });
		if (vanished != W.VanishedRows.end() && vanished->first.first == Row)
		{
			return true;
		}
		return W.LedgerByRecord.contains(Row);
	}

	// A record's sub-entries: SubId and label (a row's key).
	void CollectSubEntries (uint32 Row, std::vector<std::pair<uint64, FString>>& Out) const
	{
		for (uint32 i = 0u; i < T.Assets.NumSubs[Row]; ++i)
		{
			const uint32 sub = T.Assets.FirstSub[Row] + i;
			Out.emplace_back(T.SubEntries.SubId[sub], FString(T.Names.Get(T.SubEntries.Key[sub])));
		}
	}

	/**
	 * After the sub-entries of a record that was there changed (WriteSubEntries): one came, went, or has another type or label
	 * now, in place (the same row and id) too. What names one of them, or one the record lacks, looks again, by whatever
	 * reference and through whichever path or name of the record:
	 * - a path's label resolves again, and an id under a GUID the record had before;
	 * - the referencing record recomputes its Registry problems: REF002, REF003 and DATA005 judge the entry and REF006 quotes its
	 *   label, and all of that may change while the target says the same (the id a label gives is the one its sub-asset has
	 *   once it is there);
	 * - when one came or went, validators look again too (MarkStaleValidations).
	 * Before: the sub-entries before their list was rewritten; null when it was not, or when nothing asks (TracksSubEntryChanges).
	 * Each id lost is remembered with its label, a row's with the keys that appeared in the same change (REF002's candidates, §4.3
	 * "a vanished id and a new key in the same change"), and each that came back is forgotten.
	 */
	void NoteSubEntryChanges (uint32 Row, const std::vector<std::pair<uint64, FString>>* Before)
	{
		std::unordered_set<uint64> vanished;   // the lost entries' ids and the ids their labels give
		bool bCameOrWent = false;
		if (Before != nullptr)
		{
			std::vector<std::pair<uint64, FString>> after;
			CollectSubEntries(Row, after);
			std::unordered_set<uint64> before;
			for (const auto& [id, label] : *Before)
			{
				before.insert(id);
			}
			std::unordered_set<uint64> now;
			std::vector<FString> appearedKeys;
			for (const auto& [id, label] : after)
			{
				now.insert(id);
				if (!before.contains(id))
				{
					bCameOrWent = true;
					if (!label.View().Contains(':'))
					{
						appearedKeys.push_back(label);
					}
				}
				W.VanishedRows.erase({ Row, id });
			}
			// One list for the change, whatever number of rows it lost (a table re-keyed whole loses them all).
			const auto appeared = std::make_shared<const std::vector<FString>>(std::move(appearedKeys));
			for (const auto& [id, label] : *Before)
			{
				if (now.contains(id))
				{
					continue;
				}
				bCameOrWent = true;
				vanished.insert(id);
				if (const uint64 labelId = MakeLabelSubId(label); !before.contains(labelId))
				{
					vanished.insert(labelId);   // else another entry has it as its own, there or gone as that one is
				}
				W.VanishedRows[{ Row, id }] = SWriterState::SVanishedRow { label, appeared };
			}
			if (bCameOrWent)
			{
				EntriesChanged.try_emplace(Row, false);
			}
		}
		T.Graph.TargetsByResolved.ForEach(MixRegistryKey(Row), [&] (uint32 Target)
		{
			const STargetRow& target = T.Graph.Targets[Target];
			if (target.Resolved != Row || target.TargetSub == 0u)
			{
				return true;
			}
			// The ids lost are the record's own. The same SubId under another GUID (a consolidated one, a line of the id ledger) is
			// not one of them: that reference lost an entry when the one its alias led to went.
			const bool bOwnId = target.Kind != ETargetKind::Guid || target.Guid == T.Assets.Guid[Row];
			if (target.Kind == ETargetKind::Path || !bOwnId)
			{
				TargetsToResolve.insert(Target);   // the record's own GUID queues the others
			}
			const bool bLost = !vanished.empty()
				&& (bOwnId
					? vanished.contains(target.TargetSub) || vanished.contains(GetResolvedSub(T, target))
					: vanished.contains(GetSubBefore(target)));
			ForEachLiveReverseEdge(T, Target, [&] (const SReverseEdge& Entry)
			{
				MarkDirty(Entry.Source);
				if (bCameOrWent)
				{
					RevalidateCandidates.insert(Entry.Source);   // its DATA007 may be stale
				}
				if (bLost)
				{
					AddLostReference(Entry.Source, GetEdgeRow(T, Entry.Edge).FromSub);
				}
			});
			return true;
		});
	}

	// The records whose resolved references name the record Row or one of its sub-entries: their REF002, REF003 or DATA005 may
	// change though their targets resolve as before.
	void MarkReferrersDirty (uint32 Row)
	{
		T.Graph.TargetsByResolved.ForEach(MixRegistryKey(Row), [&] (uint32 Target)
		{
			if (T.Graph.Targets[Target].Resolved == Row)
			{
				ForEachLiveReverseEdge(T, Target, [&] (const SReverseEdge& Entry) { MarkDirty(Entry.Source); });
			}
			return true;
		});
	}

	// The models whose image entries stand for the file of the record Row (FindImageFileTarget), which takes another type: whether
	// such an entry is a candidate for a missing reference goes by that.
	void NoteModelsOfImage (uint32 Row)
	{
		if (W.MissingTargets.empty())
		{
			return;
		}
		T.Graph.TargetsByResolved.ForEach(MixRegistryKey(Row), [&] (uint32 Target)
		{
			if (T.Graph.Targets[Target].Resolved == Row)
			{
				ForEachLiveReverseEdge(T, Target, [&] (const SReverseEdge& Entry)
				{
					if (HasAllFlags(GetEdgeRow(T, Entry.Edge).Flags, EDepFlags::Build | EDepFlags::Path))
					{
						CandidateModels.insert(Entry.Source);
					}
				});
			}
			return true;
		});
	}

	// A reference of the record Row (from its sub-entry FromSub, 0: the record) lost the record or row it resolved to
	// (MarkStaleValidations' removal case).
	void AddLostReference (uint32 Row, uint32 FromSub) { LostReferences.insert((uint64(Row) << 32u) | FromSub); }

	// Whether the source of a reference (the record Row, or its sub-entry FromSub) runs layer-2 validators or computed tags
	// on a typed instance (validation::NeedsTypedInstance): what it looked up may have passed and fail now.
	bool RunsValidators (uint32 Row, uint32 FromSub) const
	{
		if (T.Assets.File[Row] == InvalidRow)
		{
			return false;
		}
		const reflect::TypeId type = FromSub == 0u ? T.Assets.Type[Row]
			: FromSub <= T.Assets.NumSubs[Row] ? T.SubEntries.Type[T.Assets.FirstSub[Row] + FromSub - 1u]
			: reflect::InvalidTypeId;
		return type != reflect::InvalidTypeId && validation::NeedsTypedInstance(type);
	}

	// ---------------- Identity: aliases, former paths, METAS, TOMBSTONES (M4) ----------------

	// The record's sub-entries whose SubId is not the id their label gives (MakeLabelSubId): a renamed sub-asset, a pinned
	// or renamed row. Label id -> SubId, appended to Out; few per record, so a record's aliases resolve without a walk of
	// a 5k-row table per alias.
	void CollectUnderivedSubs (uint32 Row, std::vector<std::pair<uint64, uint64>>& Out) const
	{
		const SAssetsTable& assets = T.Assets;
		for (uint32 i = 0u; i < assets.NumSubs[Row]; ++i)
		{
			const uint32 sub = assets.FirstSub[Row] + i;
			const uint64 subId = T.SubEntries.SubId[sub];
			const uint64 labelId = MakeLabelSubId(T.Names.Get(T.SubEntries.Key[sub]));
			if (subId != labelId)
			{
				Out.emplace_back(labelId, subId);
			}
		}
	}

	// Called before an entry of the alias index comes or goes: the targets of its GUID resolve again, and for an id with a SubId
	// the sub-entry it led to before this commit is kept (AliasSubsBefore).
	void TouchAlias (const SAssetId& Id)
	{
		TouchedGuids.insert(HashGuid(Id.Guid));
		TouchedAliasGuids.insert(HashGuid(Id.Guid));
		if (Id.SubId != 0u && !AliasSubsBefore.contains(Id))
		{
			uint32 row = InvalidRow;
			uint64 sub = 0u;
			AliasSubsBefore.emplace(Id, ResolveAlias(T, Id, row, sub) ? sub : Id.SubId);
		}
	}

	// Takes a record's aliases and former paths out of the indices; the targets they could name re-resolve. The lists - the
	// former names and the bundle members too, which UpdateFormerNames and the edges' targets index - stay behind as garbage
	// (few records have any).
	void DropRedirects (uint32 Row)
	{
		const uint32 redirect = T.Assets.Redirect[Row];
		if (redirect == InvalidRow)
		{
			return;
		}
		const SPoolRange aliases = T.Redirects.Aliases[redirect];
		for (uint32 i = aliases.Begin; i < aliases.Begin + aliases.Count; ++i)
		{
			const SAssetId id = T.AliasEntries[i].Id;
			TouchAlias(id);
			T.Indices.Aliases.Erase(HashAliasKey(id), i, Epoch);
		}
		const SPoolRange former = T.Redirects.FormerPaths[redirect];
		for (uint32 i = former.Begin; i < former.Begin + former.Count; ++i)
		{
			const FStringView formerPath = T.Paths.Get(T.FormerPaths[i]);
			T.Indices.RecordsByFormerPath.Erase(HashPortable(formerPath), Row, Epoch);
			TouchedRecordPaths.insert(FString(formerPath));
		}
		T.GarbagePoolItems += aliases.Count + former.Count + T.Redirects.FormerNames[redirect].Count
			+ T.Redirects.Bundles[redirect].Count + 1u;   // the lists and the REDIRECTS row
		T.Assets.Redirect.Set(Row, InvalidRow, Epoch);
	}


	// The lists few records have (SRedirectsTable), as a producer gives them; the bundle members as rows (MakeBundleRows).
	struct SRecordLists
	{
		std::span<const SAssetId> Aliases;
		std::span<const FString> FormerPaths;
		std::span<const FString> FormerNames;
		const std::vector<SBundleRow>& Bundles;
	};


	/**
	 * A record's alias index entries, former paths, former names and bundle members (RegistryDelta.h). An alias of the
	 * record's own GUID names one of its sub-entries by its label's id (MakeLabelSubId) and resolves to that sub-entry's
	 * SubId; one that names no sub-entry, or one whose sub-entry has that very id, needs no entry. Former paths equal to the
	 * record's path, or to one listed before them under the portable fold, are left out; so is a former name listed before
	 * (one equal to the current name stays in the list: the name may change back without the meta). Lists equal to the
	 * stored ones change nothing.
	 */
	void SetRedirects (uint32 Row, const SGuid& Guid, const SRecordLists& Lists, FStringView Path)
	{
		const std::span<const SAssetId> Aliases = Lists.Aliases;
		std::vector<SAliasEntry> entries;
		std::vector<std::pair<uint64, uint64>> underived;
		bool bUnderived = false;
		for (const SAssetId& alias : Aliases)
		{
			if (!alias.IsValid())
			{
				Violation(Path, "an alias with no GUID: dropped");
				continue;
			}
			SAliasEntry entry { alias, Row, 0u };
			if (alias.Guid == Guid)
			{
				if (!bUnderived)
				{
					CollectUnderivedSubs(Row, underived);
					std::sort(underived.begin(), underived.end());
					bUnderived = true;
				}
				const auto found =
					std::lower_bound(underived.begin(), underived.end(), std::pair<uint64, uint64>(alias.SubId, 0u));
				entry.TargetSub =
					alias.SubId != 0u && found != underived.end() && found->first == alias.SubId ? found->second : 0u;
				if (entry.TargetSub == 0u || entry.TargetSub == alias.SubId)
				{
					continue;   // its own id, or a label the record does not have (any more)
				}
			}
			else if (alias.SubId != 0u)
			{
				Violation(
					Path,
					FString::Format(
						"alias {{{}, {:016x}}} names a sub-asset of another asset: dropped", alias.Guid.ToString(),
						alias.SubId));
				continue;
			}
			if (std::none_of(
				entries.begin(), entries.end(), [&] (const SAliasEntry& Other) { return Other.Id == alias; }))
			{
				entries.push_back(entry);
			}
		}
		std::vector<FStringView> formerPaths;
		for (const FString& formerPath : Lists.FormerPaths)
		{
			if (!IsWellFormedMountPath(formerPath) || !HasRelativePart(formerPath))
			{
				Violation(Path, FString::Format("former path '{}' is not a mount path of a file: dropped", formerPath));
				continue;
			}
			if (!EqualPortable(formerPath, Path)
				&& std::none_of(
					formerPaths.begin(), formerPaths.end(),
					[&] (FStringView Other) { return EqualPortable(Other, formerPath); }))
			{
				formerPaths.push_back(formerPath.View());
			}
		}
		std::vector<uint32> formerNames;
		for (const FString& formerName : Lists.FormerNames)
		{
			if (formerName.IsEmpty())
			{
				Violation(Path, "an empty former name: dropped");
				continue;
			}
			if (std::none_of(
				formerNames.begin(), formerNames.end(),
				[&] (uint32 Other) { return EqualPortable(T.Names.Get(Other), formerName); }))
			{
				formerNames.push_back(T.Names.Intern(formerName, Epoch));
			}
		}
		const std::vector<SBundleRow>& bundles = Lists.Bundles;

		const uint32 current = T.Assets.Redirect[Row];
		if (current != InvalidRow)
		{
			const SPoolRange aliases = T.Redirects.Aliases[current];
			const SPoolRange former = T.Redirects.FormerPaths[current];
			const SPoolRange names = T.Redirects.FormerNames[current];
			const SPoolRange members = T.Redirects.Bundles[current];
			bool bSame = aliases.Count == entries.size() && former.Count == formerPaths.size()
				&& names.Count == formerNames.size() && members.Count == bundles.size();
			for (uint32 i = 0u; bSame && i < entries.size(); ++i)
			{
				const SAliasEntry& stored = T.AliasEntries[aliases.Begin + i];
				bSame = stored.Id == entries[i].Id && stored.TargetSub == entries[i].TargetSub;
			}
			for (uint32 i = 0u; bSame && i < formerPaths.size(); ++i)
			{
				bSame = T.Paths.Get(T.FormerPaths[former.Begin + i]) == formerPaths[i];
			}
			for (uint32 i = 0u; bSame && i < formerNames.size(); ++i)
			{
				bSame = T.FormerNames[names.Begin + i] == formerNames[i];
			}
			for (uint32 i = 0u; bSame && i < bundles.size(); ++i)
			{
				bSame = T.Bundles[members.Begin + i] == bundles[i];
			}
			if (bSame)
			{
				return;
			}
		}
		const bool bEmpty = entries.empty() && formerPaths.empty() && formerNames.empty() && bundles.empty();
		if (current == InvalidRow && bEmpty)
		{
			return;
		}
		DropRedirects(Row);
		if (bEmpty)
		{
			return;
		}
		const uint32 aliasBegin = T.AliasEntries.Size();
		for (const SAliasEntry& entry : entries)
		{
			TouchAlias(entry.Id);
			const uint32 index = T.AliasEntries.Append(entry, Epoch);
			T.Indices.Aliases.Insert(HashAliasKey(entry.Id), index, Epoch);
		}
		std::vector<uint32> pathIds;
		pathIds.reserve(formerPaths.size());
		for (const FStringView formerPath : formerPaths)
		{
			pathIds.push_back(T.Paths.Add(formerPath, Epoch));
			T.Indices.RecordsByFormerPath.Insert(HashPortable(formerPath), Row, Epoch);
			TouchedRecordPaths.insert(FString(formerPath));
		}
		const uint32 pathBegin = pathIds.empty() ? 0u : T.FormerPaths.Append(pathIds, Epoch);
		const uint32 redirect = T.Redirects.Aliases.Append(
			SPoolRange { entries.empty() ? 0u : aliasBegin, static_cast<uint32>(entries.size()) }, Epoch);
		T.Redirects.FormerPaths.Append(SPoolRange { pathBegin, static_cast<uint32>(pathIds.size()) }, Epoch);
		const uint32 nameBegin = formerNames.empty() ? 0u : T.FormerNames.Append(formerNames, Epoch);
		T.Redirects.FormerNames.Append(SPoolRange { nameBegin, static_cast<uint32>(formerNames.size()) }, Epoch);
		const uint32 bundleBegin = bundles.empty() ? 0u : T.Bundles.Append(bundles, Epoch);
		T.Redirects.Bundles.Append(SPoolRange { bundleBegin, static_cast<uint32>(bundles.size()) }, Epoch);
		T.Assets.Redirect.Set(Row, redirect, Epoch);
	}

	// ---------------- The id ledger's redirects (M5, §4.6) ----------------

	// The preferred live record of a GUID (a copy's twin aside), InvalidRow for none.
	uint32 FindGuidRecord (const SGuid& Guid) const
	{
		uint32 preferred = InvalidRow;
		T.Indices.RecordsByGuid.ForEach(HashGuid(Guid), [&] (uint32 Row)
		{
			if (T.Assets.File[Row] != InvalidRow && T.Assets.Guid[Row] == Guid && IsPreferredGuidRow(T, Row, preferred))
			{
				preferred = Row;
			}
			return true;
		});
		return preferred;
	}

	void SetIdLedger (SIdLedgerSet& Set)
	{
		SWriterState::SLedgerLists lists { std::move(Set.Aliases), std::move(Set.Names) };
		const bool bEmpty = lists.Aliases.empty() && lists.Names.empty();
		const auto found = W.LedgerByRoot.find(Set.Root);
		if (found == W.LedgerByRoot.end() ? bEmpty : found->second == lists)
		{
			return;
		}
		if (bEmpty)
		{
			W.LedgerByRoot.erase(found);
		}
		else
		{
			W.LedgerByRoot[Set.Root] = std::move(lists);
		}
		bLedgerChanged = true;
	}

	static void EraseIndexed (std::unordered_multimap<uint32, uint32>& Map, uint32 Key, uint32 Index)
	{
		const auto [begin, end] = Map.equal_range(Key);
		for (auto it = begin; it != end; ++it)
		{
			if (it->second == Index)
			{
				Map.erase(it);
				return;
			}
		}
	}

	static void EraseIndexed (std::unordered_multimap<uint64, uint32>& Map, uint64 Key, uint32 Index)
	{
		const auto [begin, end] = Map.equal_range(Key);
		for (auto it = begin; it != end; ++it)
		{
			if (it->second == Index)
			{
				Map.erase(it);
				return;
			}
		}
	}

	// Takes ledger entry Index out of the alias index; the targets of its Retired GUID resolve again.
	void DropLedgerEntry (uint32 Index)
	{
		SWriterState::SLedgerAlias& alias = W.Ledger[Index];
		if (alias.Entry == InvalidRow)
		{
			return;
		}
		TouchAlias(alias.Alias.Retired);
		T.Indices.Aliases.Erase(HashAliasKey(alias.Alias.Retired), alias.Entry, Epoch);
		T.AliasEntries.Set(alias.Entry, SAliasEntry {}, Epoch);   // matches nothing (no record); compaction drops it
		++T.GarbagePoolItems;
		EraseIndexed(W.LedgerByRetiredGuid, HashGuid(alias.Alias.Retired.Guid), Index);
		alias.Entry = InvalidRow;
	}

	// Puts ledger entry Index at Record (InvalidRow: at none); what it holds in the alias index is BindLedgerGroup's. The table it was
	// at recomputes its REF002: it stays when another file of its GUID answers for the GUID now.
	void SetLedgerRecord (uint32 Index, uint32 Record)
	{
		SWriterState::SLedgerAlias& alias = W.Ledger[Index];
		if (alias.Record == Record)
		{
			return;
		}
		MarkLedgerTable(alias);
		if (alias.Record != InvalidRow)
		{
			EraseIndexed(W.LedgerByRecord, alias.Record, Index);
		}
		alias.Record = Record;
		if (Record != InvalidRow)
		{
			W.LedgerByRecord.emplace(Record, Index);
		}
	}

	// The live record whose own REDIRECTS (its meta's Aliases, its pinned and renamed rows and sub-assets) hold Id, the preferred one
	// of several; InvalidRow for none.
	[[nodiscard]] uint32 FindLiveRedirect (const SAssetId& Id) const
	{
		uint32 found = InvalidRow;
		T.Indices.Aliases.ForEach(HashAliasKey(Id), [&] (uint32 Index)
		{
			const SAliasEntry& entry = T.AliasEntries[Index];
			const bool bId = entry.Id == Id && entry.Record != InvalidRow && T.Assets.File[entry.Record] != InvalidRow;
			const uint32 redirect = bId ? T.Assets.Redirect[entry.Record] : InvalidRow;
			if (redirect != InvalidRow)
			{
				const SPoolRange range = T.Redirects.Aliases[redirect];   // a ledger's entry lies outside it
				const bool bLive = Index >= range.Begin && Index < range.Begin + range.Count;
				found = bLive && IsPreferredGuidRow(T, entry.Record, found) ? entry.Record : found;
			}
			return true;
		});
		return found;
	}


	// Where an id leads (FollowId): a record, and the SubId there. bThere: the record has that entry, or the id is the record's.
	struct FollowedId_D
	{
		uint32 Record = InvalidRow;
		uint64 Sub = 0u;
		bool bThere = false;
	};


	static constexpr uint32 kMaxAliasSteps = 32u;      // §5.2
	static constexpr uint32 kMaxAliasVisits = 4096u;   // of one walk: lines that lead in many circles at once end there


	// One walk along the ledger's lines (FollowId).
	struct AliasWalk_D
	{
		std::vector<SAssetId> Via;   // the ids from the first to the one that is followed now
		// Where an id leads that was followed before, that many steps from the first: two lines may come to one asset. Not kept of an
		// id whose answer a circle through Via had a part in.
		std::map<std::pair<SAssetId, size_t>, FollowedId_D> Known;
		uint32 Visits = 0u;
		bool bCircle = false;
	};


	/**
	 * Where Id leads by the files as they are and the ledgers' lines. A GUID that a live record has ends the walk. One that no
	 * record has is an asset's that was consolidated into another or that is gone, and the walk goes on: to the record whose meta
	 * lists the GUID; else by the last of its lines that leads to something, else the last that leads to a record at all
	 * (ChooseLedgerLine); else, and also in place of such a line that leads to nothing there, an entry's id goes with its asset
	 * (FollowWithAsset). At most kMaxAliasSteps from one id to the next, and a circle leads nowhere. That an entry's asset as a
	 * whole is asked is no step. It reads the ledger and the live redirects, never what the index says of a ledger's line, so the
	 * order in which the groups are bound changes nothing.
	 */
	[[nodiscard]] FollowedId_D FollowId (const SAssetId& Id, AliasWalk_D& Walk) const
	{
		if (const uint32 holder = FindGuidRecord(Id.Guid); holder != InvalidRow)
		{
			return FollowedId_D {
				holder, Id.SubId, Id.SubId == 0u || FindSubEntryRow(T, holder, Id.SubId) != InvalidRow
			};
		}
		if (std::find(Walk.Via.begin(), Walk.Via.end(), Id) != Walk.Via.end())
		{
			Walk.bCircle = true;
			return {};
		}
		const std::pair step(Id, Walk.Via.size());
		if (const auto known = Walk.Known.find(step); known != Walk.Known.end())
		{
			return known->second;
		}
		if (Walk.Via.size() >= kMaxAliasSteps || Walk.Visits >= kMaxAliasVisits)
		{
			return {};
		}
		++Walk.Visits;
		const bool bCircleBefore = std::exchange(Walk.bCircle, false);
		Walk.Via.push_back(Id);
		FollowedId_D lead;
		if (Id.SubId == 0u)
		{
			lead = FollowGuid(Id.Guid, Walk);
		}
		else
		{
			const auto [first, end] = FindLedgerGroup(Id);
			(void)ChooseLedgerLine(first, end, Walk, lead);
			if (!lead.bThere)
			{
				const FollowedId_D there = FollowWithAsset(Id, Walk);
				lead = there.Record != InvalidRow ? there : lead;
			}
		}
		Walk.Via.pop_back();
		if (!Walk.bCircle)
		{
			Walk.Known.emplace(step, lead);
		}
		Walk.bCircle = Walk.bCircle || bCircleBefore;
		return lead;
	}

	// Where the asset Guid, which no record has, leads as a whole. Walk.Via ends with its id, or with that of an entry of it.
	[[nodiscard]] FollowedId_D FollowGuid (const SGuid& Guid, AliasWalk_D& Walk) const
	{
		const SAssetId id { Guid, 0u };
		FollowedId_D lead;
		if (const uint32 record = FindLiveRedirect(id); record != InvalidRow)
		{
			lead = FollowedId_D { record, 0u, true };
		}
		else
		{
			const auto [first, end] = FindLedgerGroup(id);
			(void)ChooseLedgerLine(first, end, Walk, lead);
		}
		return lead;
	}

	/**
	 * Where the entry Id of an asset that no record has leads by what became of the asset as a whole (§4.6, {B, *} -> {A, *}): it is
	 * the entry of the same SubId of the asset that this one was made into. If that is gone too, the walk goes on from there, for a
	 * line may say what became of the entry in it. Walk.Via ends with Id.
	 */
	[[nodiscard]] FollowedId_D FollowWithAsset (const SAssetId& Id, AliasWalk_D& Walk) const
	{
		const SAssetId whole { Id.Guid, 0u };
		if (const uint32 record = FindLiveRedirect(whole); record != InvalidRow)
		{
			return FollowedId_D { record, Id.SubId, FindSubEntryRow(T, record, Id.SubId) != InvalidRow };
		}
		const auto [first, end] = FindLedgerGroup(whole);
		FollowedId_D lead;
		const uint32 line = ChooseLedgerLine(first, end, Walk, lead);
		return line != InvalidRow
			? FollowId(SAssetId { W.Ledger[line].Alias.Canonical.Guid, Id.SubId }, Walk)
			: FollowedId_D {};
	}

	// The lines of Retired: [first, second) of W.Ledger, which is sorted by it.
	[[nodiscard]] std::pair<uint32, uint32> FindLedgerGroup (const SAssetId& Retired) const
	{
		const auto group = std::ranges::equal_range(
			W.Ledger, Retired, {}, [] (const SWriterState::SLedgerAlias& Alias) { return Alias.Alias.Retired; });
		const uint32 first = static_cast<uint32>(group.begin() - W.Ledger.begin());
		return { first, first + static_cast<uint32>(group.size()) };
	}

	// The line of [First, End), all of one Retired id, that answers for it, and where it leads; InvalidRow when none leads to a
	// record. The last one that leads to something there, the later line of a ledger's file, else the last one with a record.
	[[nodiscard]] uint32 ChooseLedgerLine (uint32 First, uint32 End, AliasWalk_D& Walk, FollowedId_D& OutLead) const
	{
		uint32 chosen = InvalidRow;
		for (uint32 i = First; i < End; ++i)
		{
			if (!W.Ledger[i].Alias.Canonical.IsValid())
			{
				continue;   // no line of a ledger (AddPassingEntries)
			}
			const FollowedId_D line = FollowId(W.Ledger[i].Alias.Canonical, Walk);
			if (line.Record != InvalidRow && (line.bThere || !OutLead.bThere))
			{
				OutLead = line;
				chosen = i;
			}
		}
		return chosen;
	}

	/**
	 * The ledger entries [First, End), all those of one Retired id: each at the record that its Canonical GUID names now, and one
	 * of them at most in the alias index, with where its Canonical id leads (FollowId: an asset that was consolidated away itself
	 * leads on). None while a live redirect holds the id: what the project's files say now wins over
	 * its history. Else the last one that leads to something there, the later line of a ledger's file. With none such, where the
	 * entry went with its asset (FollowWithAsset): what leads nowhere decides nothing. An alias of the whole Retired GUID says that
	 * already, unless a line made it another entry on the way. Else the last one that leads to a record: a reference by the id is a
	 * dangling one of that record's.
	 * It reads nothing but the tables, so the order of the commits, a compaction and an adopted image change no answer; and it
	 * runs whenever a record that one of these ids may lead to changes (SyncLedger), so an alias pruned from a meta hands its id to
	 * the ledger in the same commit.
	 */
	void BindLedgerGroup (uint32 First, uint32 End)
	{
		const SAssetId retired = W.Ledger[First].Alias.Retired;
		for (uint32 i = First; i < End; ++i)
		{
			SetLedgerRecord(i, FindGuidRecord(W.Ledger[i].Alias.Canonical.Guid));
		}
		uint32 chosen = InvalidRow;
		FollowedId_D lead;
		if (FindLiveRedirect(retired) == InvalidRow)
		{
			AliasWalk_D walk { .Via = { retired } };
			chosen = ChooseLedgerLine(First, End, walk, lead);
			// The ids of a live record are its own (ResolveTarget), whatever its asset became before.
			if (!lead.bThere && retired.SubId != 0u && FindGuidRecord(retired.Guid) == InvalidRow)
			{
				if (const FollowedId_D there = FollowWithAsset(retired, walk); there.Record != InvalidRow)
				{
					const bool bByWhole = there.Sub == retired.SubId   // as ResolveAlias has it
						&& there.Record == FollowGuid(retired.Guid, walk).Record;
					chosen = bByWhole ? InvalidRow : First;
					lead = there;
				}
			}
		}
		for (uint32 i = First; i < End; ++i)
		{
			const uint32 bound = W.Ledger[i].Entry;
			if (i != chosen
				|| (bound != InvalidRow
					&& (T.AliasEntries[bound].Record != lead.Record || T.AliasEntries[bound].TargetSub != lead.Sub)))
			{
				DropLedgerEntry(i);
			}
		}
		if (chosen == InvalidRow || W.Ledger[chosen].Entry != InvalidRow)
		{
			return;
		}
		TouchAlias(retired);
		W.Ledger[chosen].Entry = T.AliasEntries.Append(SAliasEntry { retired, lead.Record, lead.Sub }, Epoch);
		T.Indices.Aliases.Insert(HashAliasKey(retired), W.Ledger[chosen].Entry, Epoch);
		W.LedgerByRetiredGuid.emplace(HashGuid(retired.Guid), chosen);
	}

	// Visits the entries of each Retired id: [First, End) of W.Ledger, which is sorted by it.
	void ForEachLedgerGroup (TFunctionRef<void(uint32 First, uint32 End)> Visit) const
	{
		const uint32 count = static_cast<uint32>(W.Ledger.size());
		for (uint32 first = 0u, end = 0u; first < count; first = end)
		{
			for (end = first + 1u; end < count && W.Ledger[end].Alias.Retired == W.Ledger[first].Alias.Retired; ++end)
			{}
			Visit(first, end);
		}
	}

	// The table a ledger entry's Canonical row id lives in recomputes its REF002 (a vanished id the ledger holds).
	void MarkLedgerTable (const SWriterState::SLedgerAlias& Alias)
	{
		if (Alias.Record != InvalidRow && Alias.Alias.Canonical.SubId != 0u)
		{
			MarkDirty(Alias.Record);
		}
	}

	// Puts ledger name Index at the record that its asset is now, else at the one that this was made into (FollowGuid), as a
	// reference by the asset's id goes there too; and both records' former names after it.
	void BindLedgerName (uint32 Index)
	{
		SWriterState::SLedgerName& name = W.LedgerNames[Index];
		const uint32 before = name.Record;
		uint32 now = FindGuidRecord(name.Name.Asset);
		if (now == InvalidRow)
		{
			AliasWalk_D walk { .Via = { SAssetId { name.Name.Asset, 0u } } };
			now = FollowGuid(name.Name.Asset, walk).Record;
		}
		if (before == now)
		{
			return;
		}
		if (before != InvalidRow)
		{
			EraseIndexed(W.LedgerNamesByRecord, before, Index);
		}
		name.Record = now;
		if (now != InvalidRow)
		{
			W.LedgerNamesByRecord.emplace(now, Index);
		}
		for (const uint32 record : { before, now })
		{
			if (record != InvalidRow)
			{
				UpdateFormerNames(record, false);
			}
		}
	}

	// The ledger's former names anew (every (alias, name, asset) once), after its lines: they say what an asset was made into.
	void RebuildLedgerNames ()
	{
		std::vector<uint32> bound;
		for (const SWriterState::SLedgerName& name : W.LedgerNames)
		{
			if (name.Record != InvalidRow)
			{
				bound.push_back(name.Record);
			}
		}
		W.LedgerNames.clear();
		W.LedgerNamesByRecord.clear();
		TStringMap<std::vector<uint32>> byName;   // the entries kept so far: a ledger may hold every name a project ever had
		for (const auto& [root, lists] : W.LedgerByRoot)
		{
			for (const SIdLedgerName& name : lists.Names)
			{
				if (!name.Asset.IsValid() || name.Alias.IsEmpty() || name.Name.IsEmpty())
				{
					continue;
				}
				std::vector<uint32>& same = byName[name.Name];
				if (std::none_of(
					same.begin(), same.end(), [&] (uint32 Other) { return W.LedgerNames[Other].Name == name; }))
				{
					same.push_back(static_cast<uint32>(W.LedgerNames.size()));
					W.LedgerNames.push_back(SWriterState::SLedgerName { name });
				}
			}
		}
		for (uint32 i = 0u; i < W.LedgerNames.size(); ++i)
		{
			BindLedgerName(i);
		}
		for (const uint32 record : bound)
		{
			UpdateFormerNames(record, false);   // a record whose last ledger name went
		}
	}

	// The ids the ledger answers for in the alias index, each with the record and the SubId it leads to.
	[[nodiscard]] std::map<SAssetId, std::pair<uint32, uint64>> GetLedgerAnswers () const
	{
		std::map<SAssetId, std::pair<uint32, uint64>> answers;
		for (const SWriterState::SLedgerAlias& alias : W.Ledger)
		{
			if (alias.Entry != InvalidRow)
			{
				const SAliasEntry& entry = T.AliasEntries[alias.Entry];
				answers.emplace(alias.Alias.Retired, std::pair(entry.Record, entry.TargetSub));
			}
		}
		return answers;
	}

	/**
	 * HashGuid of every GUID under which an id of the ledger may lead elsewhere after this commit: those this commit touched, those
	 * that the meta of a touched record lists (which entries the record has decides what an id under such a GUID leads to), and,
	 * step by step, those of the lines that lead to one of them.
	 */
	[[nodiscard]] std::unordered_set<uint64> CollectReachedLedgerGuids () const
	{
		std::vector<uint64> next(TouchedGuids.begin(), TouchedGuids.end());
		for (const auto& [row, touch] : Touched)
		{
			const uint32 redirect = T.Assets.File[row] != InvalidRow ? T.Assets.Redirect[row] : InvalidRow;
			const SPoolRange aliases = redirect != InvalidRow ? T.Redirects.Aliases[redirect] : SPoolRange {};
			for (uint32 i = aliases.Begin; i < aliases.Begin + aliases.Count; ++i)
			{
				next.push_back(HashGuid(T.AliasEntries[i].Id.Guid));
			}
		}
		std::unordered_set<uint64> reached;
		while (!next.empty())
		{
			const uint64 guid = next.back();
			next.pop_back();
			if (!reached.insert(guid).second)
			{
				continue;
			}
			const auto [begin, end] = W.LedgerByCanonicalGuid.equal_range(guid);
			for (auto it = begin; it != end; ++it)
			{
				next.push_back(HashGuid(W.Ledger[it->second].Alias.Retired.Guid));
			}
		}
		return reached;
	}

	/**
	 * A line without a Canonical id for each id of an entry that no line names and that yet does not keep its SubId on the way: A was
	 * made into B as a whole, B is gone too, and a line says what became of B's entry. Only an index entry of its own tells a lookup
	 * (BindLedgerGroup), and the catalog and the cook, which ask ForEachRetiredId.
	 */
	static void AddPassingEntries (std::set<std::pair<SAssetId, SAssetId>>& Pairs)
	{
		std::unordered_multimap<uint64, SGuid> madeInto;   // HashGuid of an asset -> the assets that were made into it
		for (const auto& [retired, canonical] : Pairs)
		{
			if (retired.SubId == 0u)
			{
				madeInto.emplace(HashGuid(canonical.Guid), retired.Guid);
			}
		}
		if (madeInto.empty())
		{
			return;
		}
		std::set<SAssetId> passing;
		std::vector<SGuid> next;
		for (const auto& [retired, canonical] : Pairs)
		{
			if (retired.SubId == 0u)
			{
				continue;
			}
			next.push_back(retired.Guid);
			while (!next.empty())
			{
				const auto [begin, end] = madeInto.equal_range(HashGuid(next.back()));
				next.pop_back();
				for (auto it = begin; it != end; ++it)
				{
					const SAssetId entry { it->second, retired.SubId };
					const auto line = Pairs.lower_bound({ entry, SAssetId {} });
					if ((line == Pairs.end() || line->first != entry) && passing.insert(entry).second)
					{
						next.push_back(entry.Guid);
					}
				}
			}
		}
		for (const SAssetId& entry : passing)
		{
			Pairs.emplace(entry, SAssetId {});
		}
	}

	/**
	 * Finish's first step: the ledger's alias index entries and former names follow the ledger (a new set rebuilds them all),
	 * the records of their assets' GUIDs (one upserted or removed in this commit moves its entries) and the live redirects of
	 * their retired ids and of the names' assets, so an id the ledger retired resolves through the alias index (§5.2), and a
	 * former name through the former-name table (§10.2), in either commit order.
	 */
	void SyncLedger ()
	{
		if (bLedgerChanged)
		{
			bLedgerChanged = false;
			// The rebuild takes every entry out and puts it back: only the ids that lead elsewhere after it count as touched.
			std::unordered_set<uint64> touched = TouchedAliasGuids;
			const std::map<SAssetId, std::pair<uint32, uint64>> before = GetLedgerAnswers();
			for (uint32 i = 0u; i < W.Ledger.size(); ++i)
			{
				MarkLedgerTable(W.Ledger[i]);
				DropLedgerEntry(i);
			}
			W.Ledger.clear();
			W.LedgerByRecord.clear();
			W.LedgerByRetiredGuid.clear();
			W.LedgerByCanonicalGuid.clear();
			W.LedgerRetiredIds.clear();
			// Every pair once: B -> A and B -> C both stay (A consolidated into C after B into A), and one resolves (BindLedgerGroup).
			std::set<std::pair<SAssetId, SAssetId>> pairs;
			for (const auto& [root, lists] : W.LedgerByRoot)
			{
				for (const SIdLedgerAlias& alias : lists.Aliases)
				{
					if (alias.Retired.IsValid() && alias.Canonical.IsValid() && alias.Retired != alias.Canonical)
					{
						pairs.emplace(alias.Retired, alias.Canonical);
					}
				}
			}
			AddPassingEntries(pairs);
			W.Ledger.reserve(pairs.size());
			for (const auto& [retired, canonical] : pairs)
			{
				if (canonical.IsValid())
				{
					W.LedgerByCanonicalGuid.emplace(HashGuid(canonical.Guid), static_cast<uint32>(W.Ledger.size()));
					W.LedgerRetiredIds.insert(retired);
				}
				W.Ledger.push_back(SWriterState::SLedgerAlias { SIdLedgerAlias { retired, canonical } });
			}
			ForEachLedgerGroup([this] (uint32 First, uint32 End) { BindLedgerGroup(First, End); });
			for (const SWriterState::SLedgerAlias& alias : W.Ledger)
			{
				MarkLedgerTable(alias);
			}
			const std::map<SAssetId, std::pair<uint32, uint64>> after = GetLedgerAnswers();
			for (const auto& [these, others] : { std::pair(&before, &after), std::pair(&after, &before) })
			{
				for (const auto& [retired, answer] : *these)
				{
					const auto other = others->find(retired);
					if (other == others->end() || other->second != answer)
					{
						touched.insert(HashGuid(retired.Guid));
					}
				}
			}
			TouchedAliasGuids = std::move(touched);
			RebuildLedgerNames();
			return;
		}
		if ((W.Ledger.empty() && W.LedgerNames.empty()) || TouchedGuids.empty())
		{
			return;
		}
		// A live redirect that came or went touches its alias's GUID, a record its own.
		const std::unordered_set<uint64> reached = CollectReachedLedgerGuids();
		ForEachLedgerGroup([this, &reached] (uint32 First, uint32 End)
		{
			bool bReached = reached.contains(HashGuid(W.Ledger[First].Alias.Retired.Guid));
			bool bCanonical = false;
			for (uint32 i = First; i < End && !bCanonical; ++i)
			{
				const uint64 canonical = HashGuid(W.Ledger[i].Alias.Canonical.Guid);
				bReached = bReached || reached.contains(canonical);
				bCanonical = TouchedGuids.contains(canonical);
			}
			if (bReached)
			{
				BindLedgerGroup(First, End);
			}
			for (uint32 i = First; i < End && bCanonical; ++i)
			{
				MarkLedgerTable(W.Ledger[i]);
			}
		});
		for (uint32 i = 0u; i < W.LedgerNames.size(); ++i)
		{
			if (reached.contains(HashGuid(W.LedgerNames[i].Name.Asset)))
			{
				BindLedgerName(i);
			}
		}
	}

public:
	// After CompactRecordTables (which rebuilds ALIASES from the records' REDIRECTS alone): the ledger's entries again.
	void RebindLedgerAfterCompaction ()
	{
		W.LedgerByRecord.clear();
		W.LedgerByRetiredGuid.clear();
		for (SWriterState::SLedgerAlias& alias : W.Ledger)
		{
			alias.Entry = InvalidRow;
			alias.Record = InvalidRow;
		}
		ForEachLedgerGroup([this] (uint32 First, uint32 End) { BindLedgerGroup(First, End); });
	}

private:
	void UpsertTombstone (const STombstone& Tombstone)
	{
		if (!Tombstone.Guid.IsValid() || !IsWellFormedMountPath(Tombstone.LastPath)
			|| !HasRelativePart(Tombstone.LastPath))
		{
			Violation(
				Tombstone.LastPath.IsEmpty() ? FStringView("/") : Tombstone.LastPath.View(),
				FString::Format(
					"tombstone {{{}}} of '{}' is malformed: ignored", Tombstone.Guid.ToString(), Tombstone.LastPath));
			return;
		}
		STombstonesTable& tombstones = T.Tombstones;
		const uint32 path = T.Paths.Add(Tombstone.LastPath, Epoch);
		uint32 row = FindTombstoneRow(T, Tombstone.Guid);
		NoteCandidateTombstone(Tombstone.Guid, Tombstone.LastPath);
		if (row != InvalidRow && tombstones.LastPath[row] != path)
		{
			NoteCandidateTombstone(Tombstone.Guid, T.Paths.Get(tombstones.LastPath[row]));
		}
		if (row == InvalidRow)
		{
			row = tombstones.Guid.Append(Tombstone.Guid, Epoch);
			tombstones.LastPath.Append(path, Epoch);
			tombstones.Hash.Append(Tombstone.Hash, Epoch);
			tombstones.Identity.Append(Tombstone.Identity, Epoch);
			tombstones.RemovedFileTime.Append(Tombstone.RemovedFileTime, Epoch);
			T.Indices.TombstonesByGuid.Insert(HashGuid(Tombstone.Guid), row, Epoch);
			++T.LiveTombstones;
		}
		else
		{
#if FRT_WITH_DEV_TOOLS
			W.CandidateLists.ForgetTombstone(T, row);
#endif
			tombstones.LastPath.Set(row, path, Epoch);
			tombstones.Hash.Set(row, Tombstone.Hash, Epoch);
			tombstones.Identity.Set(row, Tombstone.Identity, Epoch);
			tombstones.RemovedFileTime.Set(row, Tombstone.RemovedFileTime, Epoch);
		}
#if FRT_WITH_DEV_TOOLS
		W.CandidateLists.NoteTombstone(T, row);
#endif
	}

	// A live record holds Guid (its own; an alias does not count).
	bool IsGuidLive (const SGuid& Guid) const
	{
		bool bLive = false;
		T.Indices.RecordsByGuid.ForEach(HashGuid(Guid), [&] (uint32 Row)
		{
			bLive = T.Assets.File[Row] != InvalidRow && T.Assets.Guid[Row] == Guid;
			return !bLive;
		});
		return bLive;
	}

	void RemoveTombstone (const SGuid& Guid)
	{
		if (T.LiveTombstones == 0u)
		{
			return;
		}
		const uint32 row = FindTombstoneRow(T, Guid);
		if (row != InvalidRow)
		{
			NoteCandidateTombstone(Guid, T.Paths.Get(T.Tombstones.LastPath[row]));
#if FRT_WITH_DEV_TOOLS
			W.CandidateLists.ForgetTombstone(T, row);
#endif
			T.Indices.TombstonesByGuid.Erase(HashGuid(Guid), row, Epoch);
			T.Tombstones.Guid.Set(row, SGuid {}, Epoch);
			--T.LiveTombstones;
		}
	}

	// A copy whose bytes do not hash to its Hash is never kept (METAS is verified against MetaHash, §5.3).
	void UpsertMetaCopy (const SMetaCopy& Copy)
	{
		if (!Copy.Guid.IsValid() || !IsWellFormedMountPath(Copy.SourcePath) || !HasRelativePart(Copy.SourcePath))
		{
			Violation(
				Copy.SourcePath.IsEmpty() ? FStringView("/") : Copy.SourcePath.View(),
				FString::Format(
					"meta copy {{{}}} of '{}' is malformed: ignored", Copy.Guid.ToString(), Copy.SourcePath));
			return;
		}
		if (hash::Xxh3_64(std::span<const uint8>(Copy.Bytes)) != Copy.Hash)
		{
			Violation(
				Copy.SourcePath,
				FString::Format(
					"meta copy {{{}}}: its bytes do not hash to {:016x}: ignored", Copy.Guid.ToString(), Copy.Hash));
			return;
		}
		SMetaCopiesTable& copies = T.MetaCopies;
		const uint32 row = FindMetaCopyRow(T, Copy.Guid);
		if (row != InvalidRow && copies.Hash[row] == Copy.Hash
			&& T.Paths.Get(copies.SourcePath[row]) == Copy.SourcePath.View())
		{
			return;
		}
		const uint32 path = FindSourcePathId(Copy.SourcePath);
		SetMetaCopy(row, Copy.Guid, Copy.Hash, StoreMetaBytes(std::span<const uint8>(Copy.Bytes)), path);
	}

	// Row InvalidRow: a new row of that GUID; else the row's copy is replaced (its bytes become garbage).
	void SetMetaCopy (uint32 Row, const SGuid& Guid, uint64 Hash, const SMetaBytesRef& Bytes, uint32 SourcePath)
	{
		SMetaCopiesTable& copies = T.MetaCopies;
		if (Row == InvalidRow)
		{
			Row = copies.Guid.Append(Guid, Epoch);
			copies.Hash.Append(Hash, Epoch);
			copies.Bytes.Append(Bytes, Epoch);
			copies.SourcePath.Append(SourcePath, Epoch);
			T.Indices.MetaCopiesByGuid.Insert(HashGuid(Guid), Row, Epoch);
			++T.LiveMetaCopies;
			return;
		}
		T.GarbageMetaBytes += copies.Bytes[Row].Size;
		copies.Hash.Set(Row, Hash, Epoch);
		copies.Bytes.Set(Row, Bytes, Epoch);
		copies.SourcePath.Set(Row, SourcePath, Epoch);
	}

	/**
	 * A copy's bytes appended to the open block (RegistryTables.h SMetaBlock), which is compressed first when they do
	 * not fit: a commit compresses about one 64 KiB block per 650 new copies (a fraction of a millisecond each), and a
	 * view reads the raw bytes of the open one in place. Copies longer than a block get an open block of their own.
	 */
	SMetaBytesRef StoreMetaBytes (std::span<const uint8> Bytes)
	{
		const uint32 size = static_cast<uint32>(Bytes.size());
		const bool bOpen = !T.MetaBlocks.empty() && !T.MetaBlocks.back()->bCompressed;
		if (!bOpen || T.MetaOpenFill + size > T.MetaBlocks.back()->RawSize)
		{
			SealOpenMetaBlock();
			T.MetaBlocks.push_back(MakeOpenMetaBlock((std::max)(size, MetaBlockBytes)));
			T.MetaOpenFill = 0u;
		}
		const SMetaBlock& open = *T.MetaBlocks.back();
		const SMetaBytesRef ref { static_cast<uint32>(T.MetaBlocks.size() - 1u), T.MetaOpenFill, size };
		if (size > 0u)
		{
			std::memcpy(open.Data.get() + T.MetaOpenFill, Bytes.data(), size);   // past every byte a published view reads
		}
		T.MetaOpenFill += size;
		T.MetaRawBytes += size;
		return ref;
	}

	// The open block, if any, compressed into a block of its own at the same index: no copy's ref changes, and views
	// published before keep the raw one.
	void SealOpenMetaBlock ()
	{
		if (T.MetaBlocks.empty() || T.MetaBlocks.back()->bCompressed)
		{
			return;
		}
		const SMetaBlock& open = *T.MetaBlocks.back();
		T.MetaBlocks.back() = MakeMetaBlock(std::span<const uint8>(open.Data.get(), T.MetaOpenFill));
		T.MetaOpenFill = 0u;
	}

	void RemoveMetaCopy (const SGuid& Guid)
	{
		if (T.LiveMetaCopies == 0u)
		{
			return;
		}
		const uint32 row = FindMetaCopyRow(T, Guid);
		if (row != InvalidRow)
		{
			T.Indices.MetaCopiesByGuid.Erase(HashGuid(Guid), row, Epoch);
			T.MetaCopies.Guid.Set(row, SGuid {}, Epoch);
			T.GarbageMetaBytes += T.MetaCopies.Bytes[row].Size;
			--T.LiveMetaCopies;
		}
	}

	// A record's label list: kept when it is the same, else appended anew (the old one is garbage).
	void SetLabels (uint32 Row, const std::vector<uint32>& Labels)
	{
		SAssetsTable& assets = T.Assets;
		const SPoolRange old = assets.Labels[Row];
		bool bSame = old.Count == Labels.size();
		for (uint32 i = 0u; bSame && i < Labels.size(); ++i)
		{
			bSame = T.Labels[old.Begin + i] == Labels[i];
		}
		if (bSame)
		{
			return;
		}
		T.GarbagePoolItems += old.Count;
		assets.Labels.SetIfChanged(
			Row,
			SPoolRange { Labels.empty() ? 0u : T.Labels.Append(Labels, Epoch), static_cast<uint32>(Labels.size()) },
			Epoch);
	}

	// A record's companions: each path interned once (CompanionPathIds), the list kept when it is the same.
	// New references are counted before old ones are released, so a path in both never changes class.
	void SetCompanions (uint32 Row, const std::vector<FString>& Companions, FStringView Path)
	{
		std::vector<uint32> ids;
		ids.reserve(Companions.size());
		for (const FString& companion : Companions)
		{
			if (!IsWellFormedMountPath(companion) || !HasRelativePart(companion))
			{
				Violation(
					Path,
					FString::Format("companion '{}' is not a well-formed mount path of a file: dropped", companion));
				continue;
			}
			ids.push_back(GetCompanionPathId(companion));
		}
		SAssetsTable& assets = T.Assets;
		const SPoolRange old = assets.Companions[Row];
		bool bSame = old.Count == ids.size();
		for (uint32 i = 0u; bSame && i < ids.size(); ++i)
		{
			bSame = T.Companions[old.Begin + i] == ids[i];
		}
		if (bSame)
		{
			return;
		}
		for (const uint32 id : ids)
		{
			AddCompanionRef(T.Paths.Get(id), id);
		}
		for (uint32 i = 0u; i < old.Count; ++i)
		{
			ReleaseCompanionRef(T.Paths.Get(T.Companions[old.Begin + i]));
		}
		T.GarbagePoolItems += old.Count;
		assets.Companions.SetIfChanged(
			Row, SPoolRange { ids.empty() ? 0u : T.Companions.Append(ids, Epoch), static_cast<uint32>(ids.size()) },
			Epoch);
	}


	// The sub-entries an upsert declares, checked (a repeated SubId is dropped, an unknown type becomes
	// frt.Unknown; both reported) before the store decides whether the record's rows can be reused.
	struct SSubPlan
	{
		const SSubEntryDecl* Decl = nullptr;
		uint64 SubId = 0u;
		reflect::TypeId Type = 0u;
	};


	std::vector<SSubPlan> PlanSubEntries (const std::vector<SSubEntryDecl>& Decls, FStringView Path, uint32 ExistingRow)
	{
		std::vector<SSubPlan> plan;
		plan.reserve(Decls.size());
		// Repeated SubIds are rare: when the record's live sub-entries have the same SubIds in the same order (a re-upsert
		// of an unchanged structure) there are none, since a record's are distinct; else a sorted copy finds whether there
		// are any (a 5k-row table pays a sort, not 5k set nodes), and only then does a set tell the repeats from their first
		// occurrences.
		std::vector<uint64> subIdsInOrder;
		subIdsInOrder.reserve(Decls.size());
		for (const SSubEntryDecl& decl : Decls)
		{
			subIdsInOrder.push_back(decl.SubId != 0u ? decl.SubId : MakeLabelSubId(decl.Label));
		}
		bool bSameAsLive = ExistingRow != InvalidRow && T.Assets.NumSubs[ExistingRow] == Decls.size();
		for (uint32 i = 0u; bSameAsLive && i < Decls.size(); ++i)
		{
			const uint32 sub = T.Assets.FirstSub[ExistingRow] + i;
			bSameAsLive = T.SubEntries.Owner[sub] == ExistingRow && T.SubEntries.SubId[sub] == subIdsInOrder[i];
		}
		bool bRepeats = false;
		if (!bSameAsLive)
		{
			std::vector<uint64> sorted = subIdsInOrder;
			std::sort(sorted.begin(), sorted.end());
			bRepeats = std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end();
		}
		std::unordered_set<uint64> subIds;
		for (size_t index = 0u; index < Decls.size(); ++index)
		{
			const SSubEntryDecl& decl = Decls[index];
			const uint64 subId = subIdsInOrder[index];
			if (bRepeats && !subIds.insert(subId).second)
			{
				Violation(
					Path,
					FString::Format(
						"sub-entry '{}' repeats SubId {:016x} of another sub-entry: dropped", decl.Label, subId));
				continue;
			}
			reflect::TypeId type = decl.Pending.Name.IsEmpty() ? decl.Type : reflect::InvalidTypeId;
			if (type != reflect::InvalidTypeId && !IsRecordType(type))
			{
				Violation(
					Path,
					FString::Format(
						"sub-entry '{}' has type {}, not a registered struct type: frt.Unknown", decl.Label, type));
				type = reflect::InvalidTypeId;
			}
			if (type == reflect::InvalidTypeId)
			{
				type = reflect::core_types::Get().Unknown;
			}
			plan.push_back(SSubPlan { &decl, subId, type });
		}
		return plan;
	}

	// The record's sub-entry rows can take the plan in place: the same SubIds with the same types, in order.
	bool CanReuseSubEntries (uint32 Row, const std::vector<SSubPlan>& Plan) const
	{
		const SSubEntryTable& subs = T.SubEntries;
		if (T.Assets.NumSubs[Row] != Plan.size())
		{
			return false;
		}
		const uint32 first = T.Assets.FirstSub[Row];
		for (uint32 i = 0u; i < Plan.size(); ++i)
		{
			const uint32 sub = first + i;
			if (subs.Owner[sub] != Row || subs.SubId[sub] != Plan[i].SubId || subs.Type[sub] != Plan[i].Type)
			{
				return false;
			}
		}
		return true;
	}

	// The flags a pending sub-entry gets from the store (Schemaless | StaleTags) that its producer did not set.
	[[nodiscard]] static ERecordFlags GetSubEntryAddedFlags (const SSubEntryDecl& Decl) noexcept
	{
		const ERecordFlags flags = Decl.Flags & ~ERecordFlags::HasProblems;
		return Decl.Pending.Name.IsEmpty()
			? ERecordFlags {}
			: ((ERecordFlags::Schemaless | ERecordFlags::StaleTags) & ~flags);
	}

	[[nodiscard]] static ERecordFlags GetSubEntryFlags (const SSubEntryDecl& Decl) noexcept
	{
		return (Decl.Flags & ~ERecordFlags::HasProblems) | GetSubEntryAddedFlags(Decl);
	}

	void WriteSubEntryTags (reflect::TypeId Type, uint32 Sub, const SSubEntryDecl& Decl, FStringView Path)
	{
		const uint64 id64 = T.SubEntries.AssetId64[Sub];
		if (Decl.Pending.Name.IsEmpty())
		{
			WriteTags(Type, T.SubEntries.TypeRow[Sub], Decl.Tags, Path);
			ErasePending(id64);
		}
		else
		{
			WriteTags(Type, T.SubEntries.TypeRow[Sub], {}, Path);
			SetPending(id64, true, Decl.Pending, Decl.Tags);
			SetPendingAdded(id64, GetSubEntryAddedFlags(Decl));
		}
	}

	// ---------------- Pending types (RegistryDelta.h SPendingType) ----------------

	// This commit's own copy of the pending table (older views keep theirs), made on first change.
	SPendingTypeTags& EditPending ()
	{
		if (PendingDraft == nullptr)
		{
			std::shared_ptr<SPendingTypeTags> copy = T.Pending != nullptr
				? std::make_shared<SPendingTypeTags>(*T.Pending)
				: std::make_shared<SPendingTypeTags>();
			PendingDraft = copy.get();
			T.Pending = std::move(copy);
		}
		return *PendingDraft;
	}

	void SetPending (uint64 Id64, bool bSubEntry, const SPendingType& Type, const std::vector<STagDecl>& Tags)
	{
		SPendingTypeTags& pending = EditPending();
		uint32 index = 0u;
		while (index < pending.Types.size() && pending.Types[index] != Type)
		{
			++index;
		}
		if (index == pending.Types.size())
		{
			pending.Types.push_back(Type);
			// The pairs its snapshot table carried, when an image brings it (AdoptImage); none from a journal.
			for (const auto& [adopted, stamps] : W.AdoptedPendingStamps)
			{
				if (adopted == Type && !stamps.IsEmpty())
				{
					pending.Stamps.resize(pending.Types.size());
					pending.Stamps[index] = stamps;
					break;
				}
			}
		}
		else if (pending.Types[index].Keys == nullptr && Type.Keys != nullptr)
		{
			pending.Types[index].Keys = Type.Keys;   // the same type from a source that carried its keys
		}
		pending.Entries[Id64] = SPendingTypeTags::SEntry { index, bSubEntry, Tags };
	}

	// A row no longer pending: its entry and the store's marks go (its flags are its producer's from now on).
	void ErasePending (uint64 Id64)
	{
		if (T.Pending != nullptr
			&& (T.Pending->Entries.contains(Id64) || T.Pending->Added.contains(Id64)
				|| T.Pending->RowTypes.contains(Id64)))
		{
			SPendingTypeTags& pending = EditPending();
			pending.Entries.erase(Id64);
			pending.Added.erase(Id64);
			pending.RowTypes.erase(Id64);
		}
	}

	// The flags the store added to a row for pending types (none: forgotten); no copy of the table when nothing changes.
	void SetPendingAdded (uint64 Id64, ERecordFlags Added)
	{
		if (GetPendingAddedFlags(T.Pending.get(), Id64) == Added)
		{
			return;
		}
		if (Added == ERecordFlags {})
		{
			EditPending().Added.erase(Id64);
		}
		else
		{
			EditPending().Added[Id64] = Added;
		}
	}

	// UnderivedRowsByKey (RegistryTables.h) for a sub-entry of the ASSETS row Owner, by its label and SubId now.
	void InsertUnderivedRow (uint32 Owner, uint32 Sub)
	{
		const FStringView label = T.Names.Get(T.SubEntries.Key[Sub]);
		if (IsUnderivedRow(label, T.SubEntries.SubId[Sub]))
		{
			T.Indices.UnderivedRowsByKey.Insert(HashRowKey(Owner, MakeRowId(label)), Sub, Epoch);
		}
	}

	void EraseUnderivedRow (uint32 Owner, uint32 Sub)
	{
		const FStringView label = T.Names.Get(T.SubEntries.Key[Sub]);
		if (IsUnderivedRow(label, T.SubEntries.SubId[Sub]))
		{
			T.Indices.UnderivedRowsByKey.Erase(HashRowKey(Owner, MakeRowId(label)), Sub, Epoch);
		}
	}

	/**
	 * The record's sub-entry rows: reused in place (bReuse, CanReuseSubEntries) or appended. True when the row keys may
	 * differ from what they were - appended rows, or a reused row whose label changed - so a name target "Alias:Name#Row"
	 * into this record has to look again (UpdatePrimary), and when a row's id is a pin's now or is one no more, which the
	 * notices of its redirects say (DescribeRedirect); false for a re-upsert that kept every label.
	 */
	bool WriteSubEntries (
		uint32 Row,
		const SGuid& Guid,
		const std::vector<SSubPlan>& Plan,
		FStringView Path,
		bool bReuse)
	{
		SAssetsTable& assets = T.Assets;
		SSubEntryTable& subs = T.SubEntries;
		if (bReuse)
		{
			bool bLabelsChanged = false;
			bool bPinsChanged = false;
			const uint32 first = assets.FirstSub[Row];
			for (uint32 i = 0u; i < Plan.size(); ++i)
			{
				const uint32 sub = first + i;
				const SSubEntryDecl& decl = *Plan[i].Decl;
				// The label it had, as a rule: compared before it is hashed and interned again.
				const uint32 key =
					T.Names.Get(subs.Key[sub]) == decl.Label.View() ? subs.Key[sub] : T.Names.Intern(decl.Label, Epoch);
				if (subs.Key[sub] != key)
				{
					bLabelsChanged = true;
					EraseUnderivedRow(Row, sub);
					subs.Key.Set(sub, key, Epoch);
					InsertUnderivedRow(Row, sub);
				}
				const ERecordFlags flags = GetSubEntryFlags(decl);
				bPinsChanged = bPinsChanged
					|| HasAnyFlags(flags, ERecordFlags::PinnedId)
						!= HasAnyFlags(subs.Flags[sub], ERecordFlags::PinnedId);
				subs.Flags.SetIfChanged(sub, flags, Epoch);
				const uint64 id64 = MakeAssetId64(SAssetId { Guid, Plan[i].SubId }).Value;
				if (subs.AssetId64[sub] != id64)
				{
					T.Indices.RecordsById64.Erase(MixRegistryKey(subs.AssetId64[sub]), SubEntryBit | sub, Epoch);
					T.Indices.RecordsById64.Insert(MixRegistryKey(id64), SubEntryBit | sub, Epoch);
					subs.AssetId64.Set(sub, id64, Epoch);
				}
				WriteSubEntryTags(Plan[i].Type, sub, decl, Path);
			}
			if (bLabelsChanged)
			{
				RankSubEntries(Row);
			}
			return bLabelsChanged || bPinsChanged;
		}
		const uint32 first = subs.Owner.Size();
		for (const SSubPlan& plan : Plan)
		{
			const SSubEntryDecl& decl = *plan.Decl;
			const uint32 sub = subs.Owner.Append(Row, Epoch);
			subs.SubId.Append(plan.SubId, Epoch);
			subs.Key.Append(T.Names.Intern(decl.Label, Epoch), Epoch);
			subs.Type.Append(plan.Type, Epoch);
			subs.Flags.Append(GetSubEntryFlags(decl), Epoch);
			subs.TypeRow.Append(AddTypeRow(plan.Type, SubEntryBit | sub), Epoch);
			const uint64 id64 = MakeAssetId64(SAssetId { Guid, plan.SubId }).Value;
			subs.AssetId64.Append(id64, Epoch);
			subs.LabelRank.Append(0u, Epoch);
			T.Indices.RecordsById64.Insert(MixRegistryKey(id64), SubEntryBit | sub, Epoch);
			InsertUnderivedRow(Row, sub);
			++T.LiveSubEntries;
			WriteSubEntryTags(plan.Type, sub, decl, Path);
		}
		assets.FirstSub.SetIfChanged(Row, Plan.empty() ? 0u : first, Epoch);
		assets.NumSubs.SetIfChanged(Row, static_cast<uint32>(Plan.size()), Epoch);
		RankSubEntries(Row);
		return true;
	}

	/**
	 * LabelRank of a record's sub-entries: their order by LessSubEntryLabel. Long lists sort by the first eight bytes
	 * of the folded label as one integer (a table's rows: "row_12" and "row_120" differ there), comparing labels only
	 * where those bytes tie.
	 */
	void RankSubEntries (uint32 Row)
	{
		const uint32 count = T.Assets.NumSubs[Row];
		if (count == 0u)
		{
			return;
		}
		const uint32 first = T.Assets.FirstSub[Row];
		SubOrder.clear();
		for (uint32 i = 0u; i < count; ++i)
		{
			const FStringView folded = T.Names.GetFolded(T.SubEntries.Key[first + i]);
			uint64 prefix = 0u;
			for (uint32 b = 0u; b < 8u; ++b)
			{
				prefix = (prefix << 8u) | (b < folded.Len() ? static_cast<uint8>(folded.GetData()[b]) : 0u);
			}
			SubOrder.emplace_back(prefix, first + i);
		}
		std::sort(
			SubOrder.begin(), SubOrder.end(),
			[&] (const std::pair<uint64, uint32>& A, const std::pair<uint64, uint32>& B)
		{
			return A.first != B.first ? A.first < B.first : LessSubEntryLabel(T, A.second, B.second);
		});
		for (uint32 i = 0u; i < count; ++i)
		{
			T.SubEntries.LabelRank.SetIfChanged(SubOrder[i].second, i, Epoch);
		}
	}

	// ---------------- File order (SFilesTable::PathRank) ----------------

	static constexpr uint64 RankLimit = 0xFFFFFFFFull;   // ranks lie strictly between 0 and RankLimit

	// Ranks FileOrder afresh, evenly spaced over the first two thirds of the range (later files sort last often).
	// Sorts Order (FILES rows) by CompareFileOrder: a list of a few sorted runs (an image merged from several
	// snapshot files, in whatever order they came) is merged run by run, in O(rows) comparisons a run; anything
	// else is sorted.
	void OrderFiles (std::vector<uint32>& Order) const
	{
		const auto less = [&] (uint32 A, uint32 B) { return CompareFileOrder(T, A, B) < 0; };
		std::vector<size_t> runs;   // where each run after the first begins
		for (size_t i = 1u; i < Order.size(); ++i)
		{
			if (less(Order[i], Order[i - 1u]))
			{
				runs.push_back(i);
			}
		}
		if (runs.empty())
		{
			return;
		}
		if (runs.size() > 15u)
		{
			std::sort(Order.begin(), Order.end(), less);
			return;
		}
		runs.push_back(Order.size());
		for (size_t r = 0u; r + 1u < runs.size(); ++r)
		{
			std::inplace_merge(
				Order.begin(), Order.begin() + static_cast<ptrdiff_t>(runs[r]),
				Order.begin() + static_cast<ptrdiff_t>(runs[r + 1u]), less);
		}
	}

	void RenumberFiles ()
	{
		const std::vector<uint32>& order = W.FileOrder;
		const uint64 spacing = (std::max)(uint64(1u), RankLimit / (order.size() + order.size() / 2u + 2u));
		for (size_t i = 0u; i < order.size(); ++i)
		{
			T.Files.PathRank.SetIfChanged(order[i], static_cast<uint32>((i + 1u) * spacing), Epoch);
		}
	}

	/**
	 * Keeps FileOrder and PathRank in step with the commit's files: removed ones leave the order (their ranks stay
	 * with their dead rows); added ones are sorted, each found from the previous one's place (a binary search over
	 * what remains), and the order rebuilt in one pass; a run of new files between two old ones takes ranks evenly
	 * spread over the gap between theirs. Only when some gap is too narrow is everything renumbered.
	 */
	void UpdateFileOrder ()
	{
		std::vector<uint32>& order = W.FileOrder;
		const auto isDead = [&] (uint32 Row) { return T.Files.Folder[Row] == InvalidRow; };
		if (bFilesRemoved)
		{
			std::erase_if(order, isDead);
		}
		std::erase_if(NewFiles, isDead);
		if (NewFiles.empty())
		{
			return;
		}
		const auto less = [&] (uint32 A, uint32 B) { return CompareFileOrder(T, A, B) < 0; };
		std::sort(NewFiles.begin(), NewFiles.end(), less);
		std::vector<uint32> merged;
		merged.reserve(order.size() + NewFiles.size());
		std::vector<uint32> added;   // positions of the new files in merged
		added.reserve(NewFiles.size());
		auto from = order.begin();
		for (const uint32 row : NewFiles)
		{
			const auto at = std::lower_bound(from, order.end(), row, less);
			merged.insert(merged.end(), from, at);
			added.push_back(static_cast<uint32>(merged.size()));
			merged.push_back(row);
			from = at;
		}
		merged.insert(merged.end(), from, order.end());
		order.swap(merged);

		// Ranks for each run of new files from the gap its old neighbours leave.
		for (size_t first = 0u; first < added.size();)
		{
			size_t last = first;
			while (last + 1u < added.size() && added[last + 1u] == added[last] + 1u)
			{
				++last;
			}
			const uint32 before = added[first];
			const uint32 after = added[last] + 1u;
			const uint64 low = before > 0u ? T.Files.PathRank[order[before - 1u]] : 0u;
			const uint64 high = after < order.size() ? T.Files.PathRank[order[after]] : RankLimit;
			const uint64 run = last - first + 1u;
			if (high <= low || high - low <= run)
			{
				RenumberFiles();
				break;
			}
			for (uint64 i = 0u; i < run; ++i)
			{
				T.Files.PathRank.Set(
					order[before + i], static_cast<uint32>(low + (high - low) * (i + 1u) / (run + 1u)), Epoch);
			}
			first = last + 1u;
		}
		NewFiles.clear();
	}

	// ---------------- Edges and targets ----------------

	// SEdgeRow::FromSub for a declared FromSub SubId (Positions: the record's (SubId, position) pairs, sorted): 0 for
	// the record, InvalidRow for a SubId the record does not declare.
	static uint32 FindSubPosition (const std::vector<std::pair<uint64, uint32>>& Positions, uint64 SubId) noexcept
	{
		if (SubId == 0u)
		{
			return 0u;
		}
		const auto found = std::lower_bound(Positions.begin(), Positions.end(), std::pair<uint64, uint32>(SubId, 0u));
		return found != Positions.end() && found->first == SubId ? found->second : InvalidRow;
	}

	// A target by id when Target is valid, else by the path TargetPath (a Guid target keeps TargetPath as
	// its hint).
	uint32 FindTarget (const SAssetId& Target, FStringView TargetPath) const
	{
		uint32 found = InvalidRow;
		if (Target.IsValid())
		{
			const uint64 hash = HashGuid(Target.Guid) ^ MixRegistryKey(Target.SubId);
			T.Graph.TargetsByKey.ForEach(hash, [&] (uint32 Row)
			{
				const STargetRow& target = T.Graph.Targets[Row];
				if (target.Kind == ETargetKind::Guid && target.Guid == Target.Guid && target.TargetSub == Target.SubId)
				{
					found = Row;
					return false;
				}
				return true;
			});
			return found;
		}
		T.Graph.TargetsByKey.ForEach(HashExact(TargetPath), [&] (uint32 Row)
		{
			const STargetRow& target = T.Graph.Targets[Row];
			if (target.Kind == ETargetKind::Path && T.Paths.Get(target.Text) == TargetPath)
			{
				found = Row;
				return false;
			}
			return true;
		});
		return found;
	}

	// Whether a path target names something a target can resolve to: a mount path below a mount's root.
	static bool IsTargetPath (FStringView TargetPath) noexcept
	{
		FStringView mountName;
		FStringView relative;
		return SplitMountPath(TargetPath, mountName, relative) && !relative.IsEmpty();
	}

	uint32 GetOrCreateTarget (const SAssetId& Id, FStringView TargetPath, FStringView Path)
	{
		if (!Id.IsValid() && !IsTargetPath(TargetPath))
		{
			Violation(Path, FString::Format("edge target '{}' is neither an id nor a mount path: dropped", TargetPath));
			return InvalidRow;
		}
		const uint32 existing = FindTarget(Id, TargetPath);
		if (existing != InvalidRow)
		{
			return existing;
		}
		SGraphTables& graph = T.Graph;
		STargetRow target;
		if (Id.IsValid())
		{
			target.Kind = ETargetKind::Guid;
			target.Guid = Id.Guid;
			target.TargetSub = Id.SubId;
			target.Text = TargetPath.IsEmpty() ? InvalidRow : T.Paths.Add(TargetPath, Epoch);
		}
		else
		{
			target.Kind = ETargetKind::Path;
			// Most references spell a file's path exactly: share its PATHS entry.
			const uint32 file = FindFileRowExact(T, TargetPath);
			target.Text = file != InvalidRow ? T.Files.Path[file] : T.Paths.Add(TargetPath, Epoch);
		}
		const uint32 row = graph.Targets.Append(target, Epoch);
		NewTargets.insert(row);
		graph.OverflowReverseHead.Append(InvalidRow, Epoch);
		if (target.Kind == ETargetKind::Guid)
		{
			graph.TargetsByKey.Insert(HashGuid(target.Guid) ^ MixRegistryKey(target.TargetSub), row, Epoch);
			W.GuidTargets.Insert(HashGuid(target.Guid), row, WriterEpoch);
		}
		else
		{
			const FStringView text = TargetPath;
			graph.TargetsByKey.Insert(HashExact(text), row, Epoch);
			W.PathTargetCandidates.Insert(HashPortable(text), row, WriterEpoch);
			ForEachLabelSplit(text, [&] (uint32 Split)
			{
				W.PathTargetCandidates.Insert(HashPortable(text.Left(Split)), row, WriterEpoch);
				return true;
			});
		}
		TargetsToResolve.insert(row);
		return row;
	}

	/**
	 * A name target (ETargetKind::Name, M5): a primary id ("Weapon:Rifle") or a row ("DataTable:Ammo#Rifle556") kept as
	 * written, one target per distinct text. It resolves through the primary directory and the table's rows
	 * (ResolveTarget), and is listed in NameTargetsByKey under the primary it names, so a commit that adds, removes or
	 * upserts a record of that Alias:Name re-resolves it. A text that is no "Alias:Name[#Row]" stays Unresolved.
	 */
	uint32 FindNameTarget (FStringView Name) const
	{
		uint32 found = InvalidRow;
		T.Graph.TargetsByKey.ForEach(HashExact(Name) ^ NameTargetSalt, [&] (uint32 Row)
		{
			const STargetRow& target = T.Graph.Targets[Row];
			if (target.Kind == ETargetKind::Name && T.Paths.Get(target.Text) == Name)
			{
				found = Row;
				return false;
			}
			return true;
		});
		return found;
	}

	uint32 GetOrCreateNameTarget (FStringView Name, FStringView Path)
	{
		if (Name.IsEmpty() || Name.StartsWith('/'))
		{
			Violation(Path, FString::Format("name target '{}' is empty or a path: dropped", Name));
			return InvalidRow;
		}
		if (const uint32 found = FindNameTarget(Name); found != InvalidRow)
		{
			return found;
		}
		STargetRow target;
		target.Kind = ETargetKind::Name;
		target.Text = T.Paths.Add(Name, Epoch);
		const uint32 row = T.Graph.Targets.Append(target, Epoch);
		NewTargets.insert(row);
		T.Graph.OverflowReverseHead.Append(InvalidRow, Epoch);
		T.Graph.TargetsByKey.Insert(HashExact(Name) ^ NameTargetSalt, row, Epoch);
		FStringView alias;
		FStringView primary;
		FStringView rowKey;
		if (SplitPrimaryText(Name, alias, primary, rowKey))
		{
			W.NameTargetsByKey.Insert(HashPrimaryKey(alias, primary), row, WriterEpoch);
		}
		TargetsToResolve.insert(row);
		return row;
	}

	// ---------------- Primary names (§10.2, decision 18; M5) ----------------

	// Remembers that the records named like a primary entry changed: its name targets re-resolve, and its duplicates' NAME001
	// and its former claimants' NAME003 are recomputed at Finish.
	void TouchPrimaryKey (uint32 Entry)
	{
		TouchedPrimaryKeys.insert(
			HashPrimaryKey(T.Names.Get(T.Primaries.Alias[Entry]), T.Names.Get(T.Primaries.Name[Entry])));
	}

	uint32 AddPrimaryEntry (uint32 Row, uint32 AliasId, uint32 NameId)
	{
		SPrimaryTable& primaries = T.Primaries;
		const uint32 entry = primaries.Record.Append(Row, Epoch);
		primaries.Alias.Append(AliasId, Epoch);
		primaries.Name.Append(NameId, Epoch);
		++primaries.Live;
		T.Indices.PrimaryByName.Insert(HashPrimaryKey(T.Names.Get(AliasId), T.Names.Get(NameId)), entry, Epoch);
		T.Indices.PrimaryByRecord.Insert(MixRegistryKey(Row), entry, Epoch);
		return entry;
	}

	/**
	 * A record's place in the primary directory after its upsert or removal: its alias (GetPrimaryAlias of its asset and
	 * reflected types) and name (GetPrimaryNameId), or no entry; then its former names' (UpdateFormerNames). A key is
	 * touched (its name targets re-resolve, its NAME001 is recomputed) only when the directory changes under it - the
	 * entry added, removed, renamed or given another alias - or when bRowsChanged says the record's row keys may differ
	 * (WriteSubEntries), which a target "Alias:Name#Row" must see. A value-only re-upsert (a table with one row's Damage
	 * edited) touches nothing, so its commit does not re-resolve every name target into it.
	 */
	void UpdatePrimary (uint32 Row, bool bRowsChanged)
	{
		const bool bNameChanged = UpdateCurrentName(Row, bRowsChanged);
		UpdateFormerNames(Row, bRowsChanged || bNameChanged);
	}

	// Returns whether the record's entry changed: came, went, or has another name or alias.
	bool UpdateCurrentName (uint32 Row, bool bRowsChanged)
	{
		SPrimaryTable& primaries = T.Primaries;
		uint32 aliasId = InvalidRow;
		uint32 nameId = InvalidRow;
		if (T.Assets.File[Row] != InvalidRow)
		{
			const FStringView alias = GetPrimaryAlias(T.Assets.AssetType[Row], T.Assets.Type[Row]);
			if (!alias.IsEmpty())
			{
				aliasId = T.Names.Intern(alias, Epoch);
				nameId = GetPrimaryNameId(T, Row);
			}
		}
		const uint32 entry = FindPrimaryEntry(T, Row);
		if (entry != InvalidRow)
		{
			if (primaries.Alias[entry] == aliasId && primaries.Name[entry] == nameId)
			{
				if (bRowsChanged)
				{
					TouchPrimaryKey(entry);
				}
				return false;
			}
			TouchPrimaryKey(entry);
			PresenceChanged.insert(Row);
			T.Indices.PrimaryByName.Erase(
				HashPrimaryKey(T.Names.Get(primaries.Alias[entry]), T.Names.Get(primaries.Name[entry])), entry, Epoch);
			T.Indices.PrimaryByRecord.Erase(MixRegistryKey(Row), entry, Epoch);
			primaries.Record.Set(entry, InvalidRow, Epoch);
			--primaries.Live;
		}
		if (aliasId != InvalidRow && nameId != InvalidRow)
		{
			TouchPrimaryKey(AddPrimaryEntry(Row, aliasId, nameId));
			PresenceChanged.insert(Row);
			return true;
		}
		return entry != InvalidRow;
	}

	/**
	 * A record's claims in SFormerNameTable after its current name was filed (UpdateCurrentName), its meta's list set
	 * (SetRedirects) or the ledger's names bound (BindLedgerName): its meta's former names, then the ledger's for the same
	 * alias that the meta does not list, none of them its current name. A key whose claims change - or any of them when what they
	 * lead to does (bTargetChanged: the row keys, for "Alias:FormerName#Row", or the current name, which the notice of a use
	 * quotes) - is touched as a current name's is. While no record has a former name, a record that has none costs one test.
	 */
	void UpdateFormerNames (uint32 Row, bool bTargetChanged)
	{
		SFormerNameTable& former = T.FormerPrimaries;
		const uint32 redirect = T.Assets.Redirect[Row];
		const SPoolRange metaNames = redirect != InvalidRow ? T.Redirects.FormerNames[redirect] : SPoolRange {};
		if (former.Live == 0u && metaNames.Count == 0u && W.LedgerNamesByRecord.empty())
		{
			return;
		}
		struct SClaim
		{
			uint32 Alias;
			uint32 Name;
			EFormerNameSource Source;
		};
		std::vector<SClaim> claims;
		const uint32 current = FindPrimaryEntry(T, Row);
		if (current != InvalidRow)
		{
			const uint32 alias = T.Primaries.Alias[current];
			const FStringView name = T.Names.Get(T.Primaries.Name[current]);
			const auto claim = [&] (uint32 NameId, EFormerNameSource Source)
			{
				const FStringView text = T.Names.Get(NameId);
				if (!EqualPortable(text, name)
					&& std::none_of(
						claims.begin(), claims.end(),
						[&] (const SClaim& Other) { return EqualPortable(T.Names.Get(Other.Name), text); }))
				{
					claims.push_back(SClaim { alias, NameId, Source });
				}
			};
			for (uint32 i = metaNames.Begin; i < metaNames.Begin + metaNames.Count; ++i)
			{
				claim(T.FormerNames[i], EFormerNameSource::Meta);
			}
			if (!W.LedgerNamesByRecord.empty())
			{
				std::vector<uint32> kept;
				const auto [begin, end] = W.LedgerNamesByRecord.equal_range(Row);
				for (auto it = begin; it != end; ++it)
				{
					kept.push_back(it->second);
				}
				std::sort(kept.begin(), kept.end());
				for (const uint32 index : kept)
				{
					const SIdLedgerName& ledger = W.LedgerNames[index].Name;
					if (EqualPortable(ledger.Alias, T.Names.Get(alias)))
					{
						claim(T.Names.Intern(ledger.Name, Epoch), EFormerNameSource::Ledger);
					}
				}
			}
		}
		std::vector<uint32> entries;
		if (former.Live != 0u)
		{
			T.Indices.FormerNamesByRecord.ForEach(MixRegistryKey(Row), [&] (uint32 Entry)
			{
				if (former.Record[Entry] == Row)
				{
					entries.push_back(Entry);
				}
				return true;
			});
			std::sort(entries.begin(), entries.end());
		}
		const auto keyOf = [&] (uint32 Alias, uint32 Name)
		{
			return HashPrimaryKey(T.Names.Get(Alias), T.Names.Get(Name));
		};
		bool bSame = entries.size() == claims.size();
		for (size_t i = 0u; bSame && i < entries.size(); ++i)
		{
			bSame = former.Alias[entries[i]] == claims[i].Alias && former.Name[entries[i]] == claims[i].Name
				&& former.Source[entries[i]] == claims[i].Source;
		}
		if (bSame && !bTargetChanged)
		{
			return;
		}
		for (const uint32 entry : entries)
		{
			TouchedPrimaryKeys.insert(keyOf(former.Alias[entry], former.Name[entry]));
		}
		if (bSame)
		{
			return;
		}
		for (const uint32 entry : entries)
		{
			T.Indices.FormerNamesByName.Erase(keyOf(former.Alias[entry], former.Name[entry]), entry, Epoch);
			T.Indices.FormerNamesByRecord.Erase(MixRegistryKey(Row), entry, Epoch);
			former.Record.Set(entry, InvalidRow, Epoch);
			--former.Live;
		}
		for (const SClaim& claim : claims)
		{
			const uint32 entry = former.Record.Append(Row, Epoch);
			former.Alias.Append(claim.Alias, Epoch);
			former.Name.Append(claim.Name, Epoch);
			former.Source.Append(claim.Source, Epoch);
			++former.Live;
			const uint64 key = keyOf(claim.Alias, claim.Name);
			T.Indices.FormerNamesByName.Insert(key, entry, Epoch);
			T.Indices.FormerNamesByRecord.Insert(MixRegistryKey(Row), entry, Epoch);
			TouchedPrimaryKeys.insert(key);
		}
		if (T.Assets.File[Row] != InvalidRow)
		{
			MarkDirty(Row);   // its NAME003, also for a claim that went
		}
	}

	// "a", "a, b", "a, b, c, ..." of Paths, in byte order.
	static FString ListPaths (std::vector<FStringView>& Paths)
	{
		std::sort(Paths.begin(), Paths.end(), [] (FStringView A, FStringView B) { return A.Compare(B) < 0; });
		FString list;
		for (size_t i = 0u; i < Paths.size() && i < 3u; ++i)
		{
			list += i == 0u ? "" : ", ";
			list += Paths[i];
		}
		if (Paths.size() > 3u)
		{
			list += ", ...";
		}
		return list;
	}

	/**
	 * NAME003 (§10.2) for each former name in a record's meta that finds nothing or finds another asset: one that a live
	 * asset has as its name now, or that another asset's meta claims too. A name only the id ledger keeps reports nothing: no
	 * meta that claims it is kept from it, and nobody can edit it away.
	 */
	void AppendFormerNameProblems (uint32 Row, FStringView Path, std::vector<SDiagnostic>& Out) const
	{
		const SFormerNameTable& former = T.FormerPrimaries;
		if (former.Live == 0u)
		{
			return;
		}
		std::vector<uint32> entries;
		T.Indices.FormerNamesByRecord.ForEach(MixRegistryKey(Row), [&] (uint32 Entry)
		{
			if (former.Record[Entry] == Row && former.Source[Entry] == EFormerNameSource::Meta)
			{
				entries.push_back(Entry);
			}
			return true;
		});
		std::sort(entries.begin(), entries.end());
		for (const uint32 entry : entries)
		{
			const FStringView alias = T.Names.Get(former.Alias[entry]);
			const FStringView name = T.Names.Get(former.Name[entry]);
			const SPrimaryNameMatch match = ResolvePrimaryName(T, alias, name);
			if (match.bFormer && match.Row == Row)
			{
				continue;
			}
			std::vector<FStringView> others;
			const auto collect = [&] (const CPagedHashIndex& Index, const auto& Table, auto&& Counts)
			{
				Index.ForEach(HashPrimaryKey(alias, name), [&] (uint32 Other)
				{
					const uint32 record = Table.Record[Other];
					if (record != InvalidRow && record != Row && Counts(Other)
						&& EqualPortable(T.Names.Get(Table.Name[Other]), name)
						&& EqualPortable(T.Names.Get(Table.Alias[Other]), alias))
					{
						others.push_back(GetRecordPath(record));
					}
					return true;
				});
			};
			if (match.LiveCount != 0u)
			{
				collect(T.Indices.PrimaryByName, T.Primaries, [] (uint32) { return true; });
			}
			else
			{
				collect(
					T.Indices.FormerNamesByName, former,
					[&former] (uint32 Other) { return former.Source[Other] == EFormerNameSource::Meta; });
			}
			const FString list = ListPaths(others);
			SDiagnostic diagnostic = MakeRegistryDiagnostic(
				ESeverity::Warning, Name003, Path,
				match.LiveCount != 0u
					? FString::Format(
						"former name '{}:{}' is the name of {} now: it finds that asset, never this one", alias, name,
						list)
					: FString::Format(
						"former name '{}:{}' is also a former name of {}: it finds none of them until one drops it",
						alias, name, list));
			diagnostic.FieldPath = FString::Format("FormerNames[{}]", name);
			Out.push_back(std::move(diagnostic));
		}
	}

	// The version 1 input file of the two when the other is the document beside it that took its place (`migrate documents`), else
	// empty: a branch made before the migration brings the old file back.
	[[nodiscard]] static FStringView FindReplacedInputFile (FStringView A, FStringView B)
	{
		for (const auto& [old, document] : { std::pair(A, B), std::pair(B, A) })
		{
			const uint32 extension = importers::IsLegacyInputMapPath(old) ? importers::LegacyInputMapExtension.Len()
				: importers::IsLegacyInputActionPath(old) ? importers::LegacyInputActionExtension.Len()
				: 0u;
			if (extension != 0u && EqualPortable(FString::Format("{}.frt", old.LeftChop(extension)), document))
			{
				return old;
			}
		}
		return {};
	}

	// NAME001 (§10.2, §13.4) for a record whose Alias:Name another live record has too, else nothing.
	std::optional<SDiagnostic> MakeDuplicateNameProblem (uint32 Row, FStringView Path) const
	{
		const uint32 entry = FindPrimaryEntry(T, Row);
		if (entry == InvalidRow)
		{
			return std::nullopt;
		}
		const FStringView alias = T.Names.Get(T.Primaries.Alias[entry]);
		const FStringView name = T.Names.Get(T.Primaries.Name[entry]);
		std::vector<FStringView> others;
		T.Indices.PrimaryByName.ForEach(HashPrimaryKey(alias, name), [&] (uint32 Other)
		{
			const uint32 record = T.Primaries.Record[Other];
			if (Other != entry && record != InvalidRow && EqualPortable(T.Names.Get(T.Primaries.Name[Other]), name)
				&& EqualPortable(T.Names.Get(T.Primaries.Alias[Other]), alias))
			{
				others.push_back(T.Paths.Get(T.Files.Path[T.Assets.File[record]]));
			}
			return true;
		});
		if (others.empty())
		{
			return std::nullopt;
		}
		// A rename helps against no file that should not be there: MIG002's advice for it (Meta/Validation.cpp, CheckLegacyInput).
		const FStringView replaced = others.size() == 1u ? FindReplacedInputFile(Path, others.front()) : FStringView();
		const FString until = replaced.IsEmpty()
			? FString("until one is renamed")
			: FString::Format(
				"while the legacy input file {} is there, whose place the document beside it took: carry over what a branch changed in it, "
				"if anything, and delete it with its .meta",
				replaced);
		const FString list = ListPaths(others);
		return MakeRegistryDiagnostic(
			ESeverity::Error, Name001, Path,
			FString::Format(
				"primary name '{}:{}' is also the name of {} ({}): neither resolves by name {}", alias, name,
				others.size() == 1u ? FString("another asset") : FString::Format("{} other assets", others.size()),
				list, until));
	}

	// ---------------- Row referrers (§5.2; M5) ----------------

	void AdjustRowReferrers (uint32 TableRow, uint64 RowId, int32 Delta)
	{
		SRowReferrerTable& referrers = T.RowReferrers;
		const uint64 key = HashRowKey(TableRow, RowId);
		uint32 found = InvalidRow;
		T.Indices.RowReferrersByRow.ForEach(key, [&] (uint32 Entry)
		{
			if (referrers.Table[Entry] == TableRow && referrers.RowId[Entry] == RowId)
			{
				found = Entry;
				return false;
			}
			return true;
		});
		if (found == InvalidRow)
		{
			if (Delta <= 0)
			{
				return;
			}
			found = referrers.Table.Append(TableRow, Epoch);
			referrers.RowId.Append(RowId, Epoch);
			referrers.Count.Append(0u, Epoch);
			T.Indices.RowReferrersByRow.Insert(key, found, Epoch);
		}
		const int64 count = static_cast<int64>(referrers.Count[found]) + Delta;
		referrers.Count.Set(found, count > 0 ? static_cast<uint32>(count) : 0u, Epoch);
	}

	// The row references a record's live edges make now (distinct, sorted): resolved targets naming a table row
	// (GetResolvedSub != 0) through a Row edge or a name target.
	void CollectRowReferences (uint32 Row, std::vector<SWriterState::SRowReference>& Out) const
	{
		Out.clear();
		if (T.Assets.File[Row] == InvalidRow)
		{
			return;
		}
		ForEachLiveEdge(T, Row, [&] (uint32 EdgeRef)
		{
			const SEdgeRow& edge = GetEdgeRow(T, EdgeRef);
			const STargetRow& target = T.Graph.Targets[edge.Target];
			if (target.State != ETargetState::Resolved || target.Resolved == InvalidRow
				|| (!HasAnyFlags(edge.Flags, EDepFlags::Row) && target.Kind != ETargetKind::Name))
			{
				return;
			}
			const uint64 rowId = GetResolvedSub(T, target);
			if (rowId != 0u)
			{
				Out.push_back(SWriterState::SRowReference { edge.FromSub, target.Resolved, rowId });
			}
		});
		std::sort(Out.begin(), Out.end());
		Out.erase(std::unique(Out.begin(), Out.end()), Out.end());
	}

	// Brings SRowReferrerTable up to date with a record's row references (its edges or their targets changed).
	void UpdateRowReferrers (uint32 Row)
	{
		CollectRowReferences(Row, RowReferenceScratch);
		const auto old = W.RowReferences.find(Row);
		if (old == W.RowReferences.end())
		{
			if (RowReferenceScratch.empty())
			{
				return;
			}
			for (const SWriterState::SRowReference& reference : RowReferenceScratch)
			{
				AdjustRowReferrers(reference.Table, reference.RowId, 1);
			}
			W.RowReferences.emplace(Row, RowReferenceScratch);
			return;
		}
		if (old->second == RowReferenceScratch)
		{
			return;
		}
		// Both lists are sorted: one merge walk takes away what went and adds what came.
		const std::vector<SWriterState::SRowReference>& before = old->second;
		size_t i = 0u;
		size_t j = 0u;
		while (i < before.size() || j < RowReferenceScratch.size())
		{
			if (j == RowReferenceScratch.size() || (i < before.size() && before[i] < RowReferenceScratch[j]))
			{
				AdjustRowReferrers(before[i].Table, before[i].RowId, -1);
				++i;
			}
			else if (i == before.size() || RowReferenceScratch[j] < before[i])
			{
				AdjustRowReferrers(RowReferenceScratch[j].Table, RowReferenceScratch[j].RowId, 1);
				++j;
			}
			else
			{
				++i;
				++j;
			}
		}
		if (RowReferenceScratch.empty())
		{
			W.RowReferences.erase(old);
		}
		else
		{
			old->second = RowReferenceScratch;
		}
	}

	static constexpr uint64 NameTargetSalt = 0x6E616D6574617267ull;   // "nametarg": a name never shares a path target's key

	// Masks a record's base slice and drops its overflow list: every edge it had becomes garbage (and its row references
	// are collected again at Finish).
	void DropEdges (uint32 Row)
	{
		SAssetsTable& assets = T.Assets;
		SGraphTables& graph = T.Graph;
		RowRefsDirty.insert(Row);
		W.EdgeDeclHashes.erase(Row);
		if (!assets.BaseEdgesMasked.Test(Row))
		{
			const uint32 count = assets.BaseEdges[Row].Count;
			graph.GarbageEdges += count;
			graph.LiveEdges -= count;
			assets.BaseEdgesMasked.Set(Row, true, Epoch);
		}
		const uint32 overflow = assets.OverflowEdges[Row].Count;
		graph.GarbageEdges += overflow;
		graph.LiveEdges -= overflow;
		assets.OverflowEdges.SetIfChanged(Row, SPoolRange {}, Epoch);
	}

	/**
	 * Whether Decls are exactly the record's live edges, in order, compared by what they name (the text of a path or name
	 * target, a Guid target's id, the field path's text, flags, expected type, the declaring sub-entry) without looking
	 * anything up or interning anything: the case of a re-analyzed table whose thousands of rows kept their references.
	 * Any difference - also a repeat or an item the full path would drop - answers false, and the full path decides.
	 */
	bool MatchesLiveEdges (
		uint32 Row,
		const std::vector<SEdgeDecl>& Decls,
		const std::vector<std::pair<uint64, uint32>>& SubPositions) const
	{
		uint32 index = 0u;
		bool bSame = true;
		ForEachLiveEdge(T, Row, [&] (uint32 EdgeRef)
		{
			if (!bSame || index >= Decls.size())
			{
				bSame = false;
				return;
			}
			const SEdgeDecl& decl = Decls[index++];
			const SEdgeRow& edge = GetEdgeRow(T, EdgeRef);
			const STargetRow& target = T.Graph.Targets[edge.Target];
			const reflect::TypeId expected =
				IsRecordType(decl.ExpectedType) ? decl.ExpectedType : reflect::InvalidTypeId;
			bSame = edge.Flags == (decl.Flags & ~EDepFlags::Unresolved) && edge.ExpectedType == expected
				&& edge.FromSub == FindSubPosition(SubPositions, decl.FromSub)
				&& (edge.FieldPath == InvalidRow
					? decl.FieldPath.IsEmpty()
					: T.Names.Get(edge.FieldPath) == decl.FieldPath.View());
			if (!bSame)
			{
				return;
			}
			if (!decl.TargetName.IsEmpty())
			{
				bSame = target.Kind == ETargetKind::Name && T.Paths.Get(target.Text) == decl.TargetName.View();
			}
			else if (decl.Target.IsValid())
			{
				bSame = target.Kind == ETargetKind::Guid && target.Guid == decl.Target.Guid
					&& target.TargetSub == decl.Target.SubId;
			}
			else
			{
				bSame = target.Kind == ETargetKind::Path && target.Text != InvalidRow
					&& T.Paths.Get(target.Text) == decl.TargetPath.View();
			}
		});
		return bSame && index == Decls.size();
	}

	// A record of this many edges or more remembers the hash of its edge declarations (SWriterState::EdgeDeclHashes).
	static constexpr size_t EdgeHashMinEdges = 256u;

	/**
	 * XXH3 of everything WriteEdges makes an edge from, in order: each declaration's FromSub, target (id, path text, name
	 * text), flags (Unresolved aside), expected type as the edge would hold it (a type no longer registered is none) and
	 * field path. Equal hashes of a record whose sub-entries stayed in place mean the edges WriteEdges would write are its
	 * live ones: targets are found by their text or id, and target rows are never reused.
	 */
	uint64 HashEdgeDecls (const std::vector<SEdgeDecl>& Decls)
	{
		// One fixed record per declaration, its texts by their own XXH3 (seeded apart), then XXH3 of the records.
		struct SDeclRecord
		{
			uint64 FromSub = 0u;
			SGuid Guid;
			uint64 TargetSub = 0u;
			uint32 Flags = 0u;
			uint32 Expected = 0u;
			uint64 TargetPath = 0u;
			uint64 FieldPath = 0u;
			uint64 TargetName = 0u;
		};
		static_assert(sizeof(SDeclRecord) == 64u, "no padding: every byte hashed is set");
		std::vector<uint8>& bytes = W.EdgeHashScratch;
		bytes.resize(Decls.size() * sizeof(SDeclRecord));
		uint8* out = bytes.data();
		for (const SEdgeDecl& decl : Decls)
		{
			SDeclRecord record;
			record.FromSub = decl.FromSub;
			record.Guid = decl.Target.Guid;
			record.TargetSub = decl.Target.SubId;
			record.Flags = static_cast<uint32>(decl.Flags & ~EDepFlags::Unresolved);
			record.Expected = IsRecordType(decl.ExpectedType) ? decl.ExpectedType : reflect::InvalidTypeId;
			record.TargetPath = hash::Xxh3_64(decl.TargetPath.View(), 1u);
			record.FieldPath = hash::Xxh3_64(decl.FieldPath.View(), 2u);
			record.TargetName = hash::Xxh3_64(decl.TargetName.View(), 3u);
			std::memcpy(out, &record, sizeof(record));
			out += sizeof(record);
		}
		return hash::Xxh3_64(std::span<const uint8>(bytes));
	}

	/**
	 * A record's edges: kept where they are when the list is the same as its live edges (a re-upsert of an unchanged
	 * file leaves no garbage and no reverse entry), else the old ones are dropped and the new ones appended to an
	 * overflow list. bSubEntriesKept: the record's sub-entries stayed in place (their positions, which edges name), so a
	 * record with many edges may compare its declarations' hash with the one its live edges came from.
	 */
	void WriteEdges (uint32 Row, const std::vector<SEdgeDecl>& Decls, FStringView Path, bool bSubEntriesKept)
	{
		SAssetsTable& assets = T.Assets;
		SGraphTables& graph = T.Graph;
		uint64 declHash = 0u;
		const bool bHashed = Decls.size() >= EdgeHashMinEdges;
		if (bHashed)
		{
			declHash = HashEdgeDecls(Decls);
			const auto known = W.EdgeDeclHashes.find(Row);
			if (bSubEntriesKept && known != W.EdgeDeclHashes.end() && known->second == declHash)
			{
				return;   // the declarations its live edges came from: nothing compared edge by edge
			}
		}
		const auto remember = [&] (size_t EdgeCount)
		{
			if (bHashed && EdgeCount == Decls.size())
			{
				W.EdgeDeclHashes.insert_or_assign(Row, declHash);   // every declaration became an edge (none dropped)
			}
			else
			{
				W.EdgeDeclHashes.erase(Row);
			}
		};
		// The record's sub-entries by SubId: an edge names its sub-entry by position (SEdgeRow::FromSub).
		std::vector<std::pair<uint64, uint32>> subPositions;
		subPositions.reserve(assets.NumSubs[Row]);
		for (uint32 i = 0u; i < assets.NumSubs[Row]; ++i)
		{
			subPositions.emplace_back(T.SubEntries.SubId[assets.FirstSub[Row] + i], i + 1u);
		}
		std::sort(subPositions.begin(), subPositions.end());
		if (MatchesLiveEdges(Row, Decls, subPositions))
		{
			remember(Decls.size());
			return;   // a re-analyzed record with the edges it had: no target looked up, no name interned
		}
		EdgesChanged.insert(Row);
		if (!bHardGraphChanged)
		{
			bHardGraphChanged = std::any_of(
				Decls.begin(), Decls.end(), [] (const SEdgeDecl& Decl) { return IsHardEdgeFlags(Decl.Flags); });
			ForEachLiveEdge(T, Row, [&] (uint32 EdgeRef)
			{
				bHardGraphChanged = bHardGraphChanged || IsHardEdgeFlags(GetEdgeRow(T, EdgeRef).Flags);
			});
		}
		std::vector<SEdgeRow> edges;
		edges.reserve(Decls.size());
		CEdgeDeduplicator unique;
		for (const SEdgeDecl& decl : Decls)
		{
			const uint32 fromSub = FindSubPosition(subPositions, decl.FromSub);
			if (fromSub == InvalidRow)
			{
				Violation(
					Path,
					FString::Format(
						"edge to '{}' comes from SubId {:016x}, which the record does not declare: dropped",
						decl.TargetPath, decl.FromSub));
				continue;
			}
			const uint32 target = !decl.TargetName.IsEmpty()
				? GetOrCreateNameTarget(decl.TargetName, Path)
				: GetOrCreateTarget(decl.Target, decl.TargetPath, Path);
			if (target == InvalidRow)
			{
				continue;
			}
			SEdgeRow edge;
			edge.FromSub = fromSub;
			edge.Target = target;
			edge.FieldPath = decl.FieldPath.IsEmpty() ? InvalidRow : T.Names.Intern(decl.FieldPath, Epoch);
			edge.Flags = decl.Flags & ~EDepFlags::Unresolved;
			edge.ExpectedType = IsRecordType(decl.ExpectedType) ? decl.ExpectedType : reflect::InvalidTypeId;
			if (unique.Add(edge, edges))
			{
				edges.push_back(edge);
			}
		}
		bool bSame = true;
		uint32 liveCount = 0u;
		ForEachLiveEdge(T, Row, [&] (uint32 EdgeRef)
		{
			bSame = bSame && liveCount < edges.size() && GetEdgeRow(T, EdgeRef) == edges[liveCount];
			++liveCount;
		});
		if (bSame && liveCount == edges.size())
		{
			remember(edges.size());
			return;
		}
		DropEdges(Row);
		const uint32 begin = graph.OverflowEdges.Size();
		for (const SEdgeRow& edge : edges)
		{
			const uint32 index = graph.OverflowEdges.Append(edge, Epoch);
			SOverflowReverseEdge reverse;
			reverse.Source = Row;
			reverse.Edge = OverflowEdgeBit | index;
			reverse.Next = graph.OverflowReverseHead[edge.Target];
			graph.OverflowReverseHead.Set(edge.Target, graph.OverflowReverseEdges.Append(reverse, Epoch), Epoch);
		}
		assets.OverflowEdges.SetIfChanged(
			Row, SPoolRange { edges.empty() ? 0u : begin, static_cast<uint32>(edges.size()) }, Epoch);
		graph.LiveEdges += static_cast<uint32>(edges.size());
		remember(edges.size());
	}

	// WholeHash: HashPortable of a Path target's whole text when the caller has it, else 0.
	STargetRow ResolveTarget (const STargetRow& Current, uint64 WholeHash = 0u) const
	{
		STargetRow result = Current;
		result.State = ETargetState::Unresolved;
		result.Resolved = InvalidRow;
		result.bSpellingDiffers = false;
		result.bRedirected = false;
		result.FilePartLength = 0u;
		if (Current.Kind == ETargetKind::Name)
		{
			// The primary asset of that name now or, for none, before (ResolvePrimaryName; a duplicate name resolves nowhere:
			// NAME001), then the table's row by its key, else the pinned row whose pin is that key's id - the key it had
			// before a rename (§4.3, FindTableRowRedirected). A former name or key is a redirect (REF006); a row the
			// table lacks leaves the target Unresolved (a dangling row reference, REF002).
			result.TargetSub = 0u;
			FStringView alias;
			FStringView name;
			FStringView rowKey;
			if (!SplitPrimaryText(T.Paths.Get(Current.Text), alias, name, rowKey))
			{
				return result;
			}
			const SPrimaryNameMatch primary = ResolvePrimaryName(T, alias, name);
			if (primary.Row == InvalidRow)
			{
				return result;
			}
			bool bFormerKey = false;
			if (!rowKey.IsEmpty())
			{
				const uint32 sub = FindTableRowRedirected(T, primary.Row, rowKey, bFormerKey);
				if (sub == InvalidRow)
				{
					return result;
				}
				result.TargetSub = T.SubEntries.SubId[sub];
			}
			result.State = ETargetState::Resolved;
			result.Resolved = primary.Row;
			result.bRedirected = primary.bFormer || bFormerKey;
			return result;
		}
		if (Current.Kind == ETargetKind::Guid)
		{
			// Two records with one GUID (a copy, until the lifecycle re-GUIDs it): the preferred one, never ambiguous.
			uint32 preferred = InvalidRow;
			T.Indices.RecordsByGuid.ForEach(HashGuid(Current.Guid), [&] (uint32 Row)
			{
				if (T.Assets.File[Row] != InvalidRow && T.Assets.Guid[Row] == Current.Guid
					&& IsPreferredGuidRow(T, Row, preferred))
				{
					preferred = Row;
				}
				return true;
			});
			uint32 aliased = InvalidRow;
			uint64 aliasedSub = 0u;
			if (preferred != InvalidRow)
			{
				result.State = ETargetState::Resolved;
				result.Resolved = preferred;
				// An id of the record that no sub-entry has may be a renamed sub-asset's new label's id (the alias index).
				result.bRedirected = Current.TargetSub != 0u
					&& FindSubEntryRow(T, preferred, Current.TargetSub) == InvalidRow
					&& ResolveAlias(T, SAssetId { Current.Guid, Current.TargetSub }, aliased, aliasedSub)
					&& aliased == preferred;
			}
			else if (ResolveAlias(T, SAssetId { Current.Guid, Current.TargetSub }, aliased, aliasedSub))
			{
				result.State = ETargetState::Resolved;
				result.Resolved = aliased;
				result.bRedirected = true;   // a consolidated GUID (the meta's Aliases)
			}
			return result;
		}

		const FStringView text = T.Paths.Get(Current.Text);
		bool bDone = false;
		bool bFormer = false;   // the second round: the records' FormerPaths
		const auto trySplit = [&] (uint32 Split)
		{
			const FStringView filePart = text.Left(Split);
			uint32 first = InvalidRow;
			const uint64 hash = Split == text.Len() && WholeHash != 0u ? WholeHash : HashPortable(filePart);
			const uint32 matches = bFormer
				? FindRecordRowsByFormerPath(T, filePart, hash, first)
				: FindRecordRowsPortableHashed(T, filePart, hash, first);
			if (matches == 0u)
			{
				return true;
			}
			result.FilePartLength = Split;
			bDone = true;
			if (matches > 1u && !bFormer)
			{
				result.State = ETargetState::Ambiguous;
				return false;
			}
			result.State = ETargetState::Resolved;
			result.Resolved = first;
			bool bLabelRespelled = false;
			bool bFormerKey = false;
			result.TargetSub =
				Split < text.Len() ? FindLabelSub(first, text.RightChop(Split + 1u), bLabelRespelled, bFormerKey) : 0u;
			result.bSpellingDiffers =
				!bFormer && (bLabelRespelled || T.Paths.Get(T.Files.Path[T.Assets.File[first]]) != filePart);
			result.bRedirected = bFormer || bFormerKey;
			return false;
		};
		// Every spelling of a current path first, then the former paths (a file now at an old path takes it over).
		for (const bool bFormerPaths : { false, true })
		{
			bFormer = bFormerPaths;
			if (bFormer && T.Indices.RecordsByFormerPath.GetCount() == 0u)
			{
				break;
			}
			if (trySplit(text.Len()))
			{
				ForEachLabelSplit(text, trySplit);
			}
			if (bDone)
			{
				return result;
			}
		}
		result.TargetSub = 0u;
		if (IsCompanionFile(text))
		{
			result.State = ETargetState::Companion;
		}
		return result;
	}

	/**
	 * The SubId of the sub-entry a path edge's label names (§4.4, one rule with FindRow and "DataTable:T#Row"): a row's key
	 * (no ':') through FindTableRowRedirected, byte for byte, pinned and renamed rows included, else the row that had the key
	 * before (bOutFormerKey), whose id is the key's; an
	 * imported sub-asset's label through FindSubAssetRow, as FindByPath resolves it (bOutRespelled: in another spelling than
	 * the file's, IsLabelRespelled). MakeLabelSubId of the label when no sub-entry is meant by it: the id a file that gets
	 * one of that label gives it.
	 */
	uint64 FindLabelSub (uint32 Row, FStringView Label, bool& bOutRespelled, bool& bOutFormerKey) const
	{
		bOutRespelled = false;
		bOutFormerKey = false;
		if (!Label.Contains(':'))
		{
			const uint32 row = FindTableRowRedirected(T, Row, Label, bOutFormerKey);
			return row != InvalidRow ? T.SubEntries.SubId[row] : MakeRowId(Label);
		}
		const uint32 sub = FindSubAssetRow(T, Row, Label);
		if (sub == InvalidRow)
		{
			return MakeSubId(Label);
		}
		bOutRespelled = IsLabelRespelled(T, sub, Label);
		return T.SubEntries.SubId[sub];
	}

	// Whether a live FILES row of that path (portable fold) is a companion: an edge to it needs the file, which
	// has no record of its own (§5.2).
	bool IsCompanionFile (FStringView Path) const
	{
		bool bCompanion = false;
		T.Indices.FilesByPortablePath.ForEach(HashPortable(Path), [&] (uint32 Row)
		{
			bCompanion = T.Files.Folder[Row] != InvalidRow && T.Files.Class[Row] == EFileClass::Companion
				&& EqualPortable(T.Paths.Get(T.Files.Path[Row]), Path);
			return !bCompanion;
		});
		return bCompanion;
	}

	// The sub-entry that the resolved target Before led to before this commit: the one kept for an id whose alias came or went
	// since (TouchAlias), else where its alias leads still.
	[[nodiscard]] uint64 GetSubBefore (const STargetRow& Before) const
	{
		if (Before.Kind == ETargetKind::Guid)
		{
			const auto kept = AliasSubsBefore.find(SAssetId { Before.Guid, Before.TargetSub });
			if (kept != AliasSubsBefore.end())
			{
				return kept->second;
			}
		}
		return GetResolvedSub(T, Before);
	}

	void ApplyTargetResolution (uint32 Row)
	{
		SGraphTables& graph = T.Graph;
		++TargetsResolved;
		const STargetRow current = graph.Targets[Row];
		const STargetRow resolved = ResolveTarget(current);
		const bool bSame = resolved.State == current.State && resolved.Resolved == current.Resolved
			&& resolved.TargetSub == current.TargetSub && resolved.bSpellingDiffers == current.bSpellingDiffers
			&& resolved.bRedirected == current.bRedirected && resolved.FilePartLength == current.FilePartLength;
		// A redirect to the same record that leads to another sub-entry of it now, by another alias or because the id is a sub-entry's
		// own again: the target says the same (it holds the id as declared), and what reads GetResolvedSub does not. A target that was
		// no redirect is not compared: the row of its id that went is NoteSubEntryChanges' to find, and where there was none nothing
		// is lost (every reference by an id of the ledger's alone, when a start reads the ledger after the snapshot).
		const bool bOtherSub = current.bRedirected && current.State == ETargetState::Resolved
			&& resolved.State == ETargetState::Resolved && resolved.Resolved == current.Resolved
			&& GetSubBefore(current) != GetResolvedSub(T, resolved);
		if (bSame && !bOtherSub)
		{
			// The target says the same. What the entry it leads to is called, or whether it is there, is NoteSubEntryChanges' to
			// follow; what a redirect goes through (DescribeRedirect) may be another thing now: the id ledger, once a meta lists
			// the alias or the former name no more. An upsert queues every Guid target of its record, so for those only an
			// alias of the GUID that came or went counts. A name that leads nowhere is queued when the asset of that name or its
			// rows changed, and whether that is a REF002, of which table and with which candidate, is asked there (CheckReference).
			if (resolved.bRedirected
				? resolved.Kind != ETargetKind::Guid || TouchedAliasGuids.contains(HashGuid(resolved.Guid))
				: resolved.Kind == ETargetKind::Name && resolved.State == ETargetState::Unresolved)
			{
				ForEachLiveReverseEdge(T, Row, [&] (const SReverseEdge& Entry) { MarkDirty(Entry.Source); });
			}
			return;
		}
		if (current.Resolved != InvalidRow)
		{
			graph.TargetsByResolved.Erase(MixRegistryKey(current.Resolved), Row, Epoch);
		}
		if (resolved.Resolved != InvalidRow)
		{
			graph.TargetsByResolved.Insert(MixRegistryKey(resolved.Resolved), Row, Epoch);
		}
		graph.Targets.Set(Row, resolved, Epoch);
		// What it named went or moved: it resolved before, and now to something else or nothing. For another sub-entry of the same
		// record, the one it led to is still there (renamed, say): one that went is NoteSubEntryChanges' to find, and where
		// there was none (a label the file did not have yet) nothing is lost. A record that took another GUID in place, and that an
		// alias of the old one still leads to, keeps no entry under the ids of before, though their SubIds may be its new ones.
		const bool bOtherGuid = resolved.Kind == ETargetKind::Guid && !current.bRedirected && resolved.bRedirected
			&& resolved.Resolved == current.Resolved && T.Assets.Guid[resolved.Resolved] != resolved.Guid;
		const auto leadsElsewhere = [&] ()
		{
			const SLead before = FindLead(*Store.Acquire(), current, FStringView());
			return !before.File.IsEmpty() && !(before == FindLead(Store.LiveView, resolved, FStringView()));
		};
		const bool bLost = bOtherSub || (bOtherGuid && leadsElsewhere())
			|| (current.Resolved != InvalidRow && current.State == ETargetState::Resolved
				&& (resolved.State != ETargetState::Resolved || resolved.Resolved != current.Resolved
					|| (resolved.TargetSub != current.TargetSub
						&& FindSubEntryRow(T, current.Resolved, current.TargetSub) != InvalidRow)));
		ForEachLiveReverseEdge(T, Row, [&] (const SReverseEdge& Entry)
		{
			if (!Touched.contains(Entry.Source))
			{
				Touch(Entry.Source, true);
			}
			MarkDirty(Entry.Source);
			EdgesChanged.insert(Entry.Source);
			RowRefsDirty.insert(Entry.Source);
			ReferenceTagRecords.insert(Entry.Source);
			if (!NewTargets.contains(Row))
			{
				RevalidateCandidates.insert(Entry.Source);   // what it names came, went or moved: its DATA007 may be stale
				if (bLost)
				{
					AddLostReference(Entry.Source, GetEdgeRow(T, Entry.Edge).FromSub);   // a passing validator may fail now
				}
			}
			bHardGraphChanged = bHardGraphChanged || IsHardEdgeFlags(GetEdgeRow(T, Entry.Edge).Flags);
		});
	}

	// ---------------- Bulk adoption of an image by an empty store ----------------

public:
	/**
	 * AdoptImage's fast path: an image adopted by an empty store fills the tables straight from its vectors instead
	 * of a delta built from the image and replayed item by item. Everything the image names by index is resolved
	 * through dense tables over its indices, never by string: names interned once (InternAll), file paths written
	 * into PATHS from their folder's path and their leaf, each distinct target path made a target once (the image
	 * deduplicates its strings), companions found by string index; edges go straight into the base CSR (built once,
	 * as a compaction does) and every target is resolved once at the end, with Registry problems computed only for
	 * the records whose edges carry REF006 or PATH001. The result is the replay's (the tests compare dumps and
	 * answers). The checks the replay makes as it applies items are made here as each item is written; an item the
	 * replay would not apply as it is - a bad index, a malformed path, a tag key the type lacks or of another type,
	 * a repeated SubId, an edge from an undeclared sub-entry, two records or two rows for one file - makes it return
	 * false with only this empty store written (the image unchanged): the caller empties the store and replays the
	 * image, which reports what it skips.
	 *
	 * Pool (may be null): what does not depend on each other runs at once (RunTasks) - the file order, the FILES
	 * indices and the stems; the CSR, the record indices and the target keys; the targets' resolution in chunks.
	 * Each task writes tables no other task of its group touches, so the store is the one a single thread builds.
	 * The records themselves are written by one thread: they append to shared pools (PATHS, targets, labels,
	 * companions, tag lists) in record order.
	 */
	bool AdoptIntoFreshStore (SRegistryImage& Image, jobs::CWorkerPool* Pool)
	{
		bBulk = true;
		AdoptPool = Pool;
		const auto nameAt = [&] (uint32 Index)
		{
			return Index < Image.Names.size() ? Image.Names[Index].View() : FStringView();
		};
		const auto textAt = [&] (uint32 Index)
		{
			return Index < Image.Strings.size() ? Image.Strings[Index].View() : FStringView();
		};

		// Mounts: distinct names and ids, each name a path segment.
		for (uint32 i = 0u; i < Image.Mounts.size(); ++i)
		{
			const SImageMount& mount = Image.Mounts[i];
			if (!IsPathSegment(mount.Name) || mount.Id == InvalidMountId)
			{
				return false;
			}
			for (uint32 j = 0u; j < i; ++j)
			{
				if (Image.Mounts[j].Name == mount.Name || Image.Mounts[j].Id == mount.Id)
				{
					return false;
				}
			}
		}
		for (const SImageMount& mount : Image.Mounts)
		{
			UpsertMount(SMountUpsert { mount.Name, mount.bCaseSensitive, mount.Id });
		}

		std::vector<uint32> nameIds;
		T.Names.Reserve(static_cast<uint32>(Image.Names.size() + Image.Records.size()), Epoch);   // and the stems below: one rehash
		T.Names.InternAll(Image.Names, nameIds, Epoch);
		const uint32 emptyName = T.Names.Intern(FStringView(), Epoch);
		const auto nameIdOf = [&] (uint32 Index) { return Index < nameIds.size() ? nameIds[Index] : emptyName; };

		// Folders, parents first: a root is its mount's root row.
		std::vector<FString> folderPaths;
		std::vector<uint32> folderOrder;
		std::vector<uint16> folderMounts;   // image mount index of each folder's path
		if (!PlanFolders(Image, folderPaths, folderOrder, folderMounts))
		{
			return false;
		}
		const uint32 folderCount = static_cast<uint32>(Image.Folders.size());
		std::vector<uint32> folderRows(folderCount, InvalidRow);
		for (const uint32 folder : folderOrder)
		{
			const SImageFolder& image = Image.Folders[folder];
			const SMountRow& mount = (*T.Mounts)[Image.Mounts[folderMounts[folder]].Id];
			if (image.Parent == ~0u)
			{
				folderRows[folder] = mount.RootFolder;
				continue;
			}
			if (FindFolderRowExact(T, folderPaths[folder]) != InvalidRow)
			{
				return false;   // two image folders of one path: the replay makes them one
			}
			folderRows[folder] =
				CreateFolderRow(folderRows[image.Parent], folderPaths[folder], mount.Id, nameAt(image.Name));
		}

		// Files, each path written into PATHS once, from its folder's path and its leaf.
		const uint32 fileCount = static_cast<uint32>(Image.Files.size());
		const uint32 recordCount = static_cast<uint32>(Image.Records.size());
		std::vector<uint32> fileRows(fileCount, InvalidRow);
		std::vector<uint64> portableHashes(fileCount, 0u);
		// The hash indices are filled once everything of a kind is known (InsertBulk: in slot order, not a cache
		// miss each), as soon as anything later reads them.
		std::vector<std::pair<uint64, uint32>> byPath;
		std::vector<std::pair<uint64, uint32>> byPortablePath;
		byPath.reserve(fileCount);
		byPortablePath.reserve(fileCount);
		for (uint32 i = 0u; i < fileCount; ++i)
		{
			const SImageFile& image = Image.Files[i];
			if (image.Folder >= folderCount)
			{
				return false;
			}
			const SMountRow& mount = (*T.Mounts)[Image.Mounts[folderMounts[image.Folder]].Id];
			SNewFile file;
			FStringView path;
			if (image.MetaSource != ~0u)
			{
				// A meta of an earlier file: its path is that file's bytes extended (SFilesTable), nothing stored.
				if (image.MetaSource >= i || image.Class != EFileClass::Meta
					|| Image.Files[image.MetaSource].Class == EFileClass::Meta
					|| Image.Files[image.MetaSource].Folder != image.Folder)
				{
					return false;
				}
				file.MetaSource = fileRows[image.MetaSource];
				path = T.Paths.Resolve(
					CStringPool::Extend(T.Paths.GetRef(T.Files.Path[file.MetaSource]), SharedMetaTail.Len()));
			}
			else
			{
				const FStringView leaf = nameAt(image.LeafName);
				if (!IsPathSegment(leaf))
				{
					return false;
				}
				const FStringView tail = image.Class != EFileClass::Meta ? FStringView(SharedMetaTail) : FStringView();
				file.PathId = T.Paths.AddJoinedWithTail(folderPaths[image.Folder], leaf, tail, Epoch);
				path = T.Paths.Get(file.PathId);
				file.LeafName = nameIdOf(image.LeafName);
			}
			file.MountRuleHash = HashMountRule(path, mount.bCaseSensitive);
			file.bIndexLater = true;
			file.Size = image.Size;
			file.MTime = image.MTime;
			file.Identity = image.Identity;
			file.ContentHash = image.ContentHash;
			file.MetaHash = image.MetaHash;
			file.Class = image.Class;
			file.MetaState = image.MetaState;
			fileRows[i] = CreateFileRow(folderRows[image.Folder], path, mount, file);
			portableHashes[i] = file.PortableHash;
			byPath.emplace_back(file.MountRuleHash, fileRows[i]);
			byPortablePath.emplace_back(file.PortableHash, fileRows[i]);
		}
		// Then, at once (nothing here writes PATHS or a FILES column another task reads):
		//	- the file order. An image written from a store lists its files in it (ExportImage), so checking each
		//	  neighbour is all it takes; an image merged from several files (ReadSnapshots appends each file's
		//	  files after the previous one's) is a few sorted runs, merged (OrderFiles). Neighbours of one spelling
		//	  are two rows of one path, which the replay makes one;
		//	- the two FILES path indices;
		//	- the records' stems ($Name), in chunks; a record whose file index is bad stops below.
		bool bDistinctPaths = true;
		std::vector<FStringView> stems(recordCount);
		{
			const auto orderFiles = [&]
			{
				W.FileOrder = fileRows;
				OrderFiles(W.FileOrder);
				for (size_t i = 1u; i < W.FileOrder.size(); ++i)
				{
					if (T.Paths.Get(T.Files.Path[W.FileOrder[i - 1u]]) == T.Paths.Get(T.Files.Path[W.FileOrder[i]]))
					{
						bDistinctPaths = false;
						return;
					}
				}
				RenumberFiles();
				NewFiles.clear();
			};
			const auto indexByPath = [&] { T.Indices.FilesByPath.InsertBulk(byPath, Epoch); };
			const auto indexByPortablePath = [&] { T.Indices.FilesByPortablePath.InsertBulk(byPortablePath, Epoch); };
			const auto findStems = [&]
			{
				const std::vector<SChunkRange> chunks = SplitIntoChunks(Pool, recordCount, 4096u);
				RunChunks(Pool, chunks, [&] (uint32, uint32 Begin, uint32 End)
				{
					for (uint32 r = Begin; r < End; ++r)
					{
						const uint32 file = Image.Records[r].File;
						stems[r] = file < fileCount
							? GetAssetStem(GetMountPathLeaf(T.Paths.Get(T.Files.Path[fileRows[file]])))
							: FStringView();
					}
				});
			};
			const TFunctionRef<void()> tasks[] = { findStems, orderFiles, indexByPath, indexByPortablePath };
			RunTasks(Pool, tasks);
		}
		if (!bDistinctPaths)
		{
			return false;
		}
		std::vector<uint32> stemIds;
		std::vector<std::pair<uint64, uint32>> recordsByPortablePath;
		std::vector<std::pair<uint64, uint32>> recordsByGuid;
		std::vector<std::pair<uint64, uint32>> recordsById64;
		recordsByPortablePath.reserve(recordCount);
		recordsByGuid.reserve(recordCount);
		recordsById64.reserve(recordCount + Image.SubEntries.size());

		// Types by name, as MakeImageDelta resolves them (ResolveImageTypes); each type table sized for its rows at once. A
		// reflected name this process lacks keeps its records' tags as pending, which only the replay does.
		const SImageTypes resolved = ResolveImageTypes(Image);
		const std::vector<int32>& typeOf = resolved.Reflected;
		// One pass over the records and one over the sub-entries: each names a type this process has (else the replay),
		// and the rows of each image type are counted for the type tables' sizes below.
		std::vector<uint32> rowsOfIndex(typeOf.size(), 0u);
		for (const SImageRecord& record : Image.Records)
		{
			if (record.Type >= typeOf.size() || typeOf[record.Type] < 0)
			{
				return false;
			}
			++rowsOfIndex[record.Type];
			if (record.RowType != 0xFFFFu && (record.RowType >= typeOf.size() || typeOf[record.RowType] < 0))
			{
				return false;   // kept by name (SPendingTypeTags::RowTypes)
			}
		}
		for (const SImageSubEntry& sub : Image.SubEntries)
		{
			if (sub.Type >= typeOf.size() || typeOf[sub.Type] < 0)
			{
				return false;
			}
			++rowsOfIndex[sub.Type];
		}
		const auto typeIdOf = [&] (uint16 Index) -> reflect::TypeId
		{
			return static_cast<reflect::TypeId>(typeOf[Index]);
		};
		// Tables only for the types a record or sub-entry has, as the replay makes them: a name the image holds for an
		// asset type or an edge's ExpectedType alone (frt.Texture in an image with no texture) gets none.
		for (uint32 index = 0u; index < typeOf.size(); ++index)
		{
			if (rowsOfIndex[index] != 0u)
			{
				EnsureTypeTable(typeIdOf(static_cast<uint16>(index)));
			}
		}
		// The type tables and SUBENTRY are sized from Image.SubEntries as a whole, and the records hand those rows out
		// as they walk their ranges: that holds only when the ranges lie back to back and cover every entry, as
		// every image a store exports or a snapshot decodes does. An entry no record names (the replay ignores it)
		// or two records naming one entry (the replay gives it to both) sends the image to the replay.
		{
			uint64 nextSub = 0u;
			for (const SImageRecord& record : Image.Records)
			{
				const SPoolRange range = ClampRange(record.SubEntries, Image.SubEntries.size());
				if (range.Count > 0u && range.Begin != nextSub)
				{
					return false;
				}
				nextSub += range.Count;
			}
			if (nextSub != Image.SubEntries.size())
			{
				return false;
			}
		}
		{
			std::vector<uint32> rowsPerType(T.Types.size(), 0u);
			for (uint32 index = 0u; index < typeOf.size(); ++index)
			{
				if (rowsOfIndex[index] != 0u)
				{
					rowsPerType[typeIdOf(static_cast<uint16>(index))] += rowsOfIndex[index];
				}
			}
			// The stems interned (InternBulk: NAMES only) while the tables grow (no NAMES).
			const auto internStems = [&] { T.Names.InternBulk(stems, stemIds, Epoch); };
			const auto growTables = [&]
			{
				GrowTypeTables(rowsPerType);
				GrowAssetRows(recordCount);
				GrowSubEntryRows(static_cast<uint32>(Image.SubEntries.size()));
			};
			const TFunctionRef<void()> tasks[] = { growTables, internStems };
			RunTasks(Pool, tasks);
		}

		// Records, their sub-entries, tags, edges and companions.
		SAssetsTable& assets = T.Assets;
		SSubEntryTable& subs = T.SubEntries;
		std::vector<uint8> hasRecord(fileCount, 0u);
		std::vector<uint16> importerIds(Image.ImporterNames.size(), InvalidImporter);
		std::vector<uint32> pathTargets(Image.Strings.size(), InvalidRow);      // image string -> its path target
		std::vector<uint32> companionPaths(Image.Strings.size(), InvalidRow);   // image string -> its PATHS id
		std::vector<SEdgeRow> edges;
		edges.reserve(Image.Edges.size());
		std::vector<SPoolRange> edgeRanges;
		edgeRanges.reserve(recordCount);
		std::vector<uint32> labels;
		std::vector<uint32> companions;
		std::vector<uint64> subIds;
		std::vector<std::pair<uint64, uint32>> subPositions;
		std::vector<uint32> bundleTargets;                                   // the TARGETS row of each of a record's image edges
		std::vector<std::pair<uint32, std::vector<SBundleRow>>> bundlesOf;   // (record, its bundle members), records ascending
		CEdgeDeduplicator unique;
		SImageKeys keys(T.Types.size());
		for (uint32 r = 0u; r < recordCount; ++r)
		{
			const SImageRecord& image = Image.Records[r];
			if (image.File >= fileCount || hasRecord[image.File] != 0u || image.Type >= Image.TypeNames.size())
			{
				return false;
			}
			hasRecord[image.File] = 1u;
			const uint32 file = fileRows[image.File];
			const FStringView path = T.Paths.Get(T.Files.Path[file]);
			const uint32 row = r;
			++T.LiveRecords;
			recordsByPortablePath.emplace_back(portableHashes[image.File], row);
			const SGuid guid = image.Guid.IsValid() ? image.Guid : MakeProvisionalGuid(path);
			const uint64 id64 = MakeAssetId64(SAssetId { guid, 0u }).Value;
			assets.Guid.Set(row, guid, Epoch);
			assets.AssetId64.Set(row, id64, Epoch);
			assets.File.Set(row, file, Epoch);
			T.Files.Record.Set(file, row, Epoch);
			recordsByGuid.emplace_back(HashGuid(guid), row);
			recordsById64.emplace_back(MixRegistryKey(id64), row);

			const reflect::TypeId type = typeIdOf(image.Type);
			const bool bTyped = typeOf[image.Type] >= 0;
			ERecordFlags flags = image.Flags & ~ERecordFlags::HasProblems;
			if (!bTyped)
			{
				flags |= ERecordFlags::Schemaless | ERecordFlags::StaleTags;
			}
			// A type renamed since the image was written (MakeImageDelta's rule): the record of that type, or owning a
			// sub-entry of it, decodes LoadedThroughRedirect; the sub-entry itself does not (an Analyze flags no row).
			const auto redirectOf = [&resolved] (uint16 Index)
			{
				return Index < resolved.ThroughRedirect.size() && resolved.ThroughRedirect[Index] != 0u
					? ERecordFlags::LoadedThroughRedirect
					: ERecordFlags::None;
			};
			flags |= redirectOf(image.Type);
			flags |= image.RowType != 0xFFFFu ? redirectOf(image.RowType) : ERecordFlags::None;
			const SPoolRange subRange = ClampRange(image.SubEntries, Image.SubEntries.size());
			for (uint32 i = subRange.Begin; i < subRange.Begin + subRange.Count; ++i)
			{
				if (Image.SubEntries[i].Type >= Image.TypeNames.size())
				{
					return false;
				}
				if (typeOf[Image.SubEntries[i].Type] < 0)
				{
					flags |= ERecordFlags::StaleTags;
				}
				flags |= redirectOf(Image.SubEntries[i].Type);
			}
			uint16 importer = InvalidImporter;
			if (image.Importer < importerIds.size())
			{
				if (importerIds[image.Importer] == InvalidImporter)
				{
					importerIds[image.Importer] = InternImporter(Image.ImporterNames[image.Importer]);
				}
				importer = importerIds[image.Importer];
			}
			assets.Type.Set(row, type, Epoch);
			assets.TypeRow.Set(row, TakeTypeRow(type, row), Epoch);
			assets.AssetType.Set(
				row,
				image.AssetType < resolved.Asset.size() ? resolved.Asset[image.AssetType] : EAssetTypeIndex::Unknown,
				Epoch);
			assets.Importer.Set(row, importer, Epoch);
			assets.Flags.Set(row, flags, Epoch);
			assets.CookRule.Set(row, image.CookRule, Epoch);
			assets.Chunk.Set(row, image.Chunk, Epoch);
			const FStringView primaryName = nameAt(image.PrimaryName);
			assets.PrimaryName.Set(row, primaryName.IsEmpty() ? InvalidRow : nameIds[image.PrimaryName], Epoch);
			assets.ImportStatus.Set(row, image.ImportStatus, Epoch);
			assets.AnalyzeStamp.Set(row, image.AnalyzeStamp, Epoch);
			assets.Name.Set(row, stemIds[r], Epoch);
			assets.ChangedRevision.Set(row, Revision, Epoch);
			assets.Redirect.Set(row, InvalidRow, Epoch);

			labels.clear();
			const SPoolRange labelRange = ClampRange(image.Labels, Image.Labels.size());
			for (uint32 i = labelRange.Begin; i < labelRange.Begin + labelRange.Count; ++i)
			{
				labels.push_back(nameIdOf(Image.Labels[i] & ~RuleLabelBit) | (Image.Labels[i] & RuleLabelBit));
			}
			if (!labels.empty())
			{
				assets.Labels.Set(
					row, SPoolRange { T.Labels.Append(labels, Epoch), static_cast<uint32>(labels.size()) }, Epoch);
			}
			if (bTyped && !WriteImageTags(type, assets.TypeRow[row], Image, image.Tags, nameIdOf, keys))
			{
				return false;
			}

			// Sub-entries, each SubId once.
			subIds.clear();
			const uint32 firstSub = T.LiveSubEntries;
			for (uint32 i = subRange.Begin; i < subRange.Begin + subRange.Count; ++i)
			{
				const SImageSubEntry& entry = Image.SubEntries[i];
				const reflect::TypeId subType = typeIdOf(entry.Type);
				const bool bSubTyped = typeOf[entry.Type] >= 0;
				ERecordFlags subFlags = entry.Flags & ~ERecordFlags::HasProblems;
				if (!bSubTyped)
				{
					subFlags |= ERecordFlags::Schemaless | ERecordFlags::StaleTags;
				}
				const uint64 subId = entry.SubId != 0u ? entry.SubId : MakeLabelSubId(nameAt(entry.Label));
				subIds.push_back(subId);
				const uint32 sub = T.LiveSubEntries++;
				subs.Owner.Set(sub, row, Epoch);
				subs.SubId.Set(sub, subId, Epoch);
				subs.Key.Set(sub, nameIdOf(entry.Label), Epoch);
				subs.Type.Set(sub, subType, Epoch);
				subs.Flags.Set(sub, subFlags, Epoch);
				subs.TypeRow.Set(sub, TakeTypeRow(subType, SubEntryBit | sub), Epoch);
				const uint64 subId64 = MakeAssetId64(SAssetId { guid, subId }).Value;
				subs.AssetId64.Set(sub, subId64, Epoch);
				recordsById64.emplace_back(MixRegistryKey(subId64), SubEntryBit | sub);
				if (bSubTyped && !WriteImageTags(subType, subs.TypeRow[sub], Image, entry.Tags, nameIdOf, keys))
				{
					return false;
				}
			}
			subPositions.clear();
			for (uint32 i = 0u; i < subIds.size(); ++i)
			{
				subPositions.emplace_back(subIds[i], i + 1u);
			}
			std::sort(subPositions.begin(), subPositions.end());
			if (std::adjacent_find(
				subPositions.begin(), subPositions.end(),
				[] (const auto& A, const auto& B) { return A.first == B.first; }) != subPositions.end())
			{
				return false;   // a repeated SubId: the replay drops the second one
			}
			assets.FirstSub.Set(row, subRange.Count > 0u ? firstSub : 0u, Epoch);
			assets.NumSubs.Set(row, subRange.Count, Epoch);
			RankSubEntries(row);
			// A table whose image names no row type has its first row's (SetRowType).
			const bool bTable = assets.AssetType[row] == EAssetTypeIndex::DataTable;
			const bool bFirstRowType = image.RowType == 0xFFFFu && subRange.Count > 0u;
			assets.RowType.Set(
				row,
				!bTable ? reflect::InvalidTypeId
					: image.RowType != 0xFFFFu ? typeIdOf(image.RowType)
					: bFirstRowType ? subs.Type[firstSub]
					: reflect::InvalidTypeId,
				Epoch);

			// Edges straight into the base CSR, one per distinct (FromSub, target, flags).
			const uint32 edgeBegin = static_cast<uint32>(edges.size());
			unique.Reset();
			const SPoolRange edgeRange = ClampRange(image.Edges, Image.Edges.size());
			for (uint32 i = edgeRange.Begin; i < edgeRange.Begin + edgeRange.Count; ++i)
			{
				const SImageEdge& edge = Image.Edges[i];
				SEdgeRow edgeRow;
				edgeRow.FromSub = FindSubPosition(subPositions, edge.FromSub);
				if (edgeRow.FromSub == InvalidRow)
				{
					return false;
				}
				if (edge.bNameTarget)
				{
					edgeRow.Target = GetOrCreateNameTarget(textAt(edge.TargetPath), path);
					if (edgeRow.Target == InvalidRow)
					{
						return false;
					}
				}
				else if (edge.Target.IsValid())
				{
					edgeRow.Target = GetOrCreateTarget(edge.Target, textAt(edge.TargetPath), path);
				}
				else
				{
					const FStringView targetPath = textAt(edge.TargetPath);
					if (edge.TargetPath == ~0u || !IsTargetPath(targetPath))
					{
						return false;
					}
					uint32& target = pathTargets[edge.TargetPath];
					if (target == InvalidRow)
					{
						target = CreatePathTarget(targetPath);
					}
					edgeRow.Target = target;
				}
				const FStringView fieldPath = nameAt(edge.FieldPath);
				edgeRow.FieldPath = fieldPath.IsEmpty() ? InvalidRow : nameIds[edge.FieldPath];
				edgeRow.Flags = edge.Flags & ~EDepFlags::Unresolved;
				edgeRow.ExpectedType =
					edge.ExpectedType < resolved.Reflected.size() && resolved.Reflected[edge.ExpectedType] >= 0
						? static_cast<reflect::TypeId>(resolved.Reflected[edge.ExpectedType])
						: reflect::InvalidTypeId;
				if (edgeRow.ExpectedType == reflect::InvalidTypeId && HasAnyFlags(edgeRow.Flags, EDepFlags::Declared)
					&& !fieldPath.IsEmpty())
				{
					// Written where the expected type was missing (stored as none): the field's reference names it here.
					const bool bRow = edgeRow.FromSub != 0u;
					const reflect::TypeId source = bRow ? subs.Type[firstSub + edgeRow.FromSub - 1u] : assets.Type[row];
					edgeRow.ExpectedType = FindReferenceTarget(
						source, fieldPath, bRow,
						bRow ? T.Names.Get(subs.Key[firstSub + edgeRow.FromSub - 1u]) : FStringView());
				}
				const std::span<const SEdgeRow> kept(edges.data() + edgeBegin, edges.size() - edgeBegin);
				if (unique.Add(edgeRow, kept))
				{
					edges.push_back(edgeRow);
				}
				if (image.Bundles.Count != 0u)
				{
					bundleTargets.push_back(IsBundleEdge(edgeRow.Flags) ? edgeRow.Target : InvalidRow);
				}
			}
			if (image.Bundles.Count != 0u)
			{
				// The members name the image's edges by index: their targets, before an edge the store would drop shifts
				// them.
				const SPoolRange bundleRange = ClampRange(image.Bundles, Image.Bundles.size());
				std::vector<SBundleRow>& rows = bundlesOf.emplace_back(r, std::vector<SBundleRow>()).second;
				CBundleRowSet uniqueBundles(T.Names);
				for (uint32 i = bundleRange.Begin; i < bundleRange.Begin + bundleRange.Count; ++i)
				{
					const SImageBundle& bundle = Image.Bundles[i];
					if (bundle.Edge >= bundleTargets.size() || bundleTargets[bundle.Edge] == InvalidRow
						|| nameAt(bundle.Bundle).IsEmpty())
					{
						return false;   // the replay reports it
					}
					const bool bField = !nameAt(bundle.FieldPath).IsEmpty();
					uniqueBundles.Add(
						SBundleRow {
							nameIds[bundle.Bundle], bundleTargets[bundle.Edge],
							bField ? nameIds[bundle.FieldPath] : InvalidRow
						},
						rows);
				}
				bundleTargets.clear();
			}
			edgeRanges.push_back(SPoolRange { edgeBegin, static_cast<uint32>(edges.size()) - edgeBegin });

			// Companions, each path interned once.
			companions.clear();
			const SPoolRange companionRange = ClampRange(image.Companions, Image.Companions.size());
			for (uint32 i = companionRange.Begin; i < companionRange.Begin + companionRange.Count; ++i)
			{
				const uint32 text = Image.Companions[i];
				const FStringView companion = textAt(text);
				if (!IsWellFormedMountPath(companion) || !HasRelativePart(companion))
				{
					return false;
				}
				uint32& pathId = companionPaths[text];
				if (pathId == InvalidRow)
				{
					pathId = GetCompanionPathId(companion);
				}
				companions.push_back(pathId);
				AddCompanionRef(companion, pathId);
			}
			if (!companions.empty())
			{
				assets.Companions.Set(
					row, SPoolRange { T.Companions.Append(companions, Epoch), static_cast<uint32>(companions.size()) },
					Epoch);
			}
		}
		// The CSR, the record indices and the targets' keys, at once (each writes its own tables; all read the
		// records and targets written above).
		bool bDistinctTargets = true;
		{
			const auto graph = [&] { Store.InstallGraphTables(edges, edgeRanges); };
			const auto byId64 = [&] { T.Indices.RecordsById64.InsertBulk(recordsById64, Epoch); };
			const auto byRecordPath = [&] { T.Indices.RecordsByPortablePath.InsertBulk(recordsByPortablePath, Epoch); };
			const auto byGuid = [&] { T.Indices.RecordsByGuid.InsertBulk(recordsByGuid, Epoch); };
			const auto targetKeys = [&] { bDistinctTargets = ListPathTargets(); };
			const auto candidates = [&] { W.PathTargetCandidates.InsertBulk(TargetCandidates, WriterEpoch); };
			// The rows whose key is not their RowId (few): their side index, hashing every row's key once.
			const auto underived = [&]
			{
				std::vector<std::pair<uint64, uint32>> rows;
				for (uint32 sub = 0u; sub < T.LiveSubEntries; ++sub)
				{
					const FStringView label = T.Names.Get(subs.Key[sub]);
					if (IsUnderivedRow(label, subs.SubId[sub]))
					{
						rows.emplace_back(HashRowKey(subs.Owner[sub], MakeRowId(label)), sub);
					}
				}
				T.Indices.UnderivedRowsByKey.InsertBulk(rows, Epoch);
			};
			const TFunctionRef<void()> tasks[] = {
				graph, byId64, byRecordPath, byGuid, targetKeys, candidates, underived
			};
			RunTasks(Pool, tasks);
		}
		if (!bDistinctTargets)
		{
			return false;
		}
		AdoptPrimaries(recordCount);

		// Rule files and problems as the replay applies them (they are few, and may report violations).
		for (const SImageRuleFile& ruleFile : Image.RuleFiles)
		{
			if (ruleFile.Mount >= Image.Mounts.size())
			{
				continue;
			}
			SRuleFileUpsert upsert;
			upsert.MountName = Image.Mounts[ruleFile.Mount].Name;
			upsert.RulesHash = ruleFile.RulesHash;
			if (ruleFile.Folder != ~0u)
			{
				if (ruleFile.Folder >= folderPaths.size() || folderPaths[ruleFile.Folder].IsEmpty())
				{
					continue;
				}
				upsert.FolderMountPath = folderPaths[ruleFile.Folder];
			}
			UpsertRuleFile(upsert);
		}
		for (SImageProblems& problems : Image.Problems)
		{
			if (problems.Subject < Image.Strings.size())
			{
				SetProblems(Image.Strings[problems.Subject], problems.Source, std::move(problems.Diagnostics));
			}
		}

		// Aliases, former paths and names, bundle members (few records have any; before the targets resolve), then TOMBSTONES
		// and METAS as the replay applies them: a tombstone of a GUID a record holds goes (the record's upsert clears it).
		std::vector<SAssetId> aliases;
		std::vector<FString> formerPaths;
		std::vector<FString> formerNames;
		const std::vector<SBundleRow> noBundles;
		size_t nextBundles = 0u;
		for (uint32 r = 0u; r < recordCount; ++r)
		{
			const SImageRecord& image = Image.Records[r];
			const SPoolRange aliasRange = ClampRange(image.Aliases, Image.Aliases.size());
			const SPoolRange formerRange = ClampRange(image.FormerPaths, Image.FormerPaths.size());
			const SPoolRange nameRange = ClampRange(image.FormerNames, Image.FormerNames.size());
			const bool bBundles = nextBundles < bundlesOf.size() && bundlesOf[nextBundles].first == r;
			if (aliasRange.Count == 0u && formerRange.Count == 0u && nameRange.Count == 0u && !bBundles)
			{
				continue;
			}
			aliases.assign(
				Image.Aliases.begin() + aliasRange.Begin, Image.Aliases.begin() + aliasRange.Begin + aliasRange.Count);
			formerPaths.clear();
			for (uint32 i = formerRange.Begin; i < formerRange.Begin + formerRange.Count; ++i)
			{
				formerPaths.emplace_back(textAt(Image.FormerPaths[i]));
			}
			formerNames.clear();
			for (uint32 i = nameRange.Begin; i < nameRange.Begin + nameRange.Count; ++i)
			{
				formerNames.emplace_back(nameAt(Image.FormerNames[i]));
			}
			SetRedirects(
				r, assets.Guid[r],
				SRecordLists {
					aliases, formerPaths, formerNames, bBundles ? bundlesOf[nextBundles].second : noBundles
				},
				T.Paths.Get(T.Files.Path[assets.File[r]]));
			nextBundles += bBundles ? 1u : 0u;
			UpdateFormerNames(r, false);
		}
		T.Indices.TombstonesByGuid.Reserve(static_cast<uint32>(Image.Tombstones.size()), Epoch);
		for (const SImageTombstone& image : Image.Tombstones)
		{
			bool bLive = false;
			T.Indices.RecordsByGuid.ForEach(HashGuid(image.Guid), [&] (uint32 Row)
			{
				bLive = T.Assets.Guid[Row] == image.Guid;
				return !bLive;
			});
			if (!bLive)
			{
				UpsertTombstone(STombstone {
					image.Guid, FString(textAt(image.LastPath)), image.Hash, image.Identity, image.RemovedFileTime
				});
			}
		}
		AdoptMetaCopies(Image, fileRows, textAt);
		FinishAdoption();
		return true;
	}

	/**
	 * METAS in bulk: the image's blocks join the store's as they are (shared, never decompressed: the snapshot's
	 * loader checked every copy against its hash), each copy takes its source file's PATHS id (SourceFile) and goes
	 * into the GUID index; a copy in no block goes through UpsertMetaCopy (checked, into the open block). A later
	 * copy of a GUID replaces an earlier one, as in a delta. The bytes of the image's blocks that no copy uses are
	 * garbage (a block of another mount's copies, or of copies replaced before the image was written).
	 */
	template <typename TTextAt>
	void AdoptMetaCopies (SRegistryImage& Image, const std::vector<uint32>& FileRows, TTextAt&& TextAt)
	{
		SealOpenMetaBlock();
		const uint32 blockBase = static_cast<uint32>(T.MetaBlocks.size());
		uint64 imageRawBytes = 0u;
		for (const std::shared_ptr<const SMetaBlock>& block : Image.MetaBlocks)
		{
			imageRawBytes += block->RawSize;
			T.MetaBlocks.push_back(block);
		}
		T.MetaRawBytes += imageRawBytes;
		T.GarbageMetaBytes += imageRawBytes;   // less each copy's bytes below
		// The copies of the image's files in its blocks: their columns first, then the GUID index in home-slot order (as
		// CPagedHashIndex::InsertBulk: the probes walk the table front to back), where a GUID met twice keeps its later
		// copy, as a delta would. The rest (a copy in no block, or named by its path) goes one by one.
		SMetaCopiesTable& copies = T.MetaCopies;
		CPagedHashIndex& index = T.Indices.MetaCopiesByGuid;
		index.Reserve(T.LiveMetaCopies + static_cast<uint32>(Image.Metas.size()), Epoch);
		std::vector<std::pair<uint64, uint32>> entries;   // (HashGuid, row)
		entries.reserve(Image.Metas.size());
		std::vector<uint32> others;
		for (uint32 i = 0u; i < Image.Metas.size(); ++i)
		{
			const SImageMetaCopy& image = Image.Metas[i];
			const bool bFile = image.SourceFile < FileRows.size() && FileRows[image.SourceFile] != InvalidRow;
			const bool bBlock = image.Block < Image.MetaBlocks.size()
				&& static_cast<uint64>(image.Offset) + image.Size <= Image.MetaBlocks[image.Block]->RawSize;
			if (!bFile || !bBlock || !image.Guid.IsValid())
			{
				others.push_back(i);
				continue;
			}
			const uint32 row = copies.Guid.Append(image.Guid, Epoch);
			copies.Hash.Append(image.Hash, Epoch);
			copies.Bytes.Append(SMetaBytesRef { blockBase + image.Block, image.Offset, image.Size }, Epoch);
			copies.SourcePath.Append(T.Files.Path[FileRows[image.SourceFile]], Epoch);
			T.GarbageMetaBytes -= image.Size;
			++T.LiveMetaCopies;
			entries.emplace_back(HashGuid(image.Guid), row);
		}
		{
			std::vector<std::pair<uint64, uint32>> scratch;
			RadixSortByKey(entries, scratch, [&] (const std::pair<uint64, uint32>& Entry)
			{
				return static_cast<uint64>(index.GetHomeSlot(Entry.first));
			});
		}
		const auto drop = [&] (uint32 Row)
		{
			copies.Guid.Set(Row, SGuid {}, Epoch);
			T.GarbageMetaBytes += copies.Bytes[Row].Size;
			--T.LiveMetaCopies;
		};
		for (const auto& [hash, row] : entries)
		{
			uint32 existing = InvalidRow;
			index.ForEach(hash, [&] (uint32 Row)
			{
				existing = copies.Guid[Row] == copies.Guid[row] ? Row : InvalidRow;
				return existing == InvalidRow;
			});
			if (existing != InvalidRow && existing > row)
			{
				drop(row);
				continue;
			}
			if (existing != InvalidRow)
			{
				index.Erase(hash, existing, Epoch);
				drop(existing);
			}
			index.Insert(hash, row, Epoch);
		}
		for (const uint32 i : others)
		{
			SImageMetaCopy& image = Image.Metas[i];
			const bool bFile = image.SourceFile < FileRows.size() && FileRows[image.SourceFile] != InvalidRow;
			const bool bBlock = image.Block < Image.MetaBlocks.size()
				&& static_cast<uint64>(image.Offset) + image.Size <= Image.MetaBlocks[image.Block]->RawSize;
			const FString sourcePath = bFile
				? FString(T.Paths.Get(T.Files.Path[FileRows[image.SourceFile]]))
				: FString(TextAt(image.SourcePath));
			if (image.Block == ~0u)
			{
				UpsertMetaCopy(SMetaCopy { image.Guid, image.Hash, std::move(image.Bytes), sourcePath });
			}
			else if (bBlock && image.Guid.IsValid() && IsWellFormedMountPath(sourcePath) && HasRelativePart(sourcePath))
			{
				T.GarbageMetaBytes -= image.Size;
				SetMetaCopy(
					FindMetaCopyRow(T, image.Guid), image.Guid, image.Hash,
					SMetaBytesRef { blockBase + image.Block, image.Offset, image.Size }, FindSourcePathId(sourcePath));
			}
			else
			{
				Violation(
					sourcePath.IsEmpty() ? FStringView("/") : sourcePath.View(),
					FString::Format(
						"meta copy {{{}}} of '{}' is malformed: ignored", image.Guid.ToString(), sourcePath));
			}
		}
	}

	// The PATHS id of a source path: its file's, else a new one.
	uint32 FindSourcePathId (FStringView Path)
	{
		const uint32 file = FindFileRowExact(T, Path);
		return file != InvalidRow ? T.Files.Path[file] : T.Paths.Add(Path, Epoch);
	}

private:
	// The image's tag keys per type: (image name index, key index) pairs, searched linearly (a type has a few keys;
	// a snapshot's key names are the same few indices throughout).
	struct SImageKeys
	{
		explicit SImageKeys (size_t TypeCount)
			: ByType(TypeCount)
		{}

		std::vector<std::vector<std::pair<uint32, int32>>> ByType;
	};


	static SPoolRange ClampRange (SPoolRange Range, size_t Size) noexcept
	{
		const uint64 begin = (std::min)(static_cast<uint64>(Range.Begin), static_cast<uint64>(Size));
		const uint64 end = (std::min)(static_cast<uint64>(Range.Begin) + Range.Count, static_cast<uint64>(Size));
		return SPoolRange { static_cast<uint32>(begin), static_cast<uint32>(end - begin) };
	}

	static bool IsPathSegment (FStringView Name) noexcept
	{
		return !Name.IsEmpty() && !Name.Contains('/') && Name != "." && Name != "..";
	}

	// Folder paths, iteratively (up a parent chain to a resolved folder or a root, then down), each folder after its
	// parent in OutOrder; OutMounts: the image mount of each folder's root. False for a parent out of range, a cycle,
	// a root that does not name its mount or a name that is no path segment.
	static bool PlanFolders (
		const SRegistryImage& Image,
		std::vector<FString>& OutPaths,
		std::vector<uint32>& OutOrder,
		std::vector<uint16>& OutMounts)
	{
		const auto nameAt = [&] (uint32 Index)
		{
			return Index < Image.Names.size() ? Image.Names[Index].View() : FStringView();
		};
		const uint32 folderCount = static_cast<uint32>(Image.Folders.size());
		OutPaths.assign(folderCount, FString());
		OutMounts.assign(folderCount, uint16(0u));
		OutOrder.reserve(folderCount);
		std::vector<uint8> state(folderCount, 0u);   // 0 unknown, 1 on the current chain, 2 resolved
		std::vector<uint32> chain;
		for (uint32 i = 0u; i < folderCount; ++i)
		{
			chain.clear();
			uint32 current = i;
			while (current < folderCount && state[current] == 0u)
			{
				state[current] = 1u;
				chain.push_back(current);
				if (Image.Folders[current].Parent == ~0u)
				{
					break;
				}
				current = Image.Folders[current].Parent;
			}
			if (chain.empty())
			{
				continue;   // resolved before
			}
			const bool bRootOnTop = Image.Folders[chain.back()].Parent == ~0u;
			if (!bRootOnTop && (current >= folderCount || state[current] != 2u))
			{
				return false;   // a parent out of range, or a cycle
			}
			FStringView base = bRootOnTop ? FStringView() : OutPaths[current].View();
			uint16 mount = bRootOnTop ? uint16(0u) : OutMounts[current];
			for (auto it = chain.rbegin(); it != chain.rend(); ++it)
			{
				const SImageFolder& folder = Image.Folders[*it];
				const FStringView name = nameAt(folder.Name);
				if (folder.Parent == ~0u)
				{
					if (folder.Mount >= Image.Mounts.size() || Image.Mounts[folder.Mount].Name.View() != name)
					{
						return false;   // a root that does not name its mount
					}
					OutPaths[*it] = JoinMountPath(name, FStringView());
					mount = folder.Mount;
				}
				else
				{
					if (!IsPathSegment(name))
					{
						return false;
					}
					OutPaths[*it] = MakeChildMountPath(base, name);
				}
				OutMounts[*it] = mount;
				state[*it] = 2u;
				base = OutPaths[*it];
				OutOrder.push_back(*it);
			}
		}
		return true;
	}

	// Sizes each type table for RowsPerType more rows at once; TakeTypeRow hands them out in order.
	void GrowTypeTables (const std::vector<uint32>& RowsPerType)
	{
		TypeCursor.assign(T.Types.size(), 0u);
		for (uint32 type = 0u; type < T.Types.size(); ++type)
		{
			CTypeTable& table = T.Types[type];
			TypeCursor[type] = table.Records.Size();
			if (RowsPerType[type] == 0u)
			{
				continue;
			}
			const uint32 size = table.Records.Size() + RowsPerType[type];
			table.Records.Grow(size, Epoch);
			table.Dead.Grow(size, Epoch);
			for (uint32 key = 0u; key < table.Columns.size(); ++key)
			{
				STagColumn& column = table.Columns[key];
				column.Values.Grow(size, Epoch);
				column.PresentBits.Grow(size, Epoch);
				if (HasAnyFlags(table.Keys[key].Flags, ETagFlags::MultiValue))
				{
					column.MultiRanges.Grow(size, Epoch);
				}
			}
		}
	}

	uint32 TakeTypeRow (reflect::TypeId Type, uint32 RecordValue)
	{
		CTypeTable& table = T.Types[Type];
		const uint32 row = TypeCursor[Type]++;
		frt_assert(row < table.Records.Size());   // GrowTypeTables counted every row handed out
		table.Records.Set(row, RecordValue, Epoch);
		++table.LiveRows;
		return row;
	}

	// Count more ASSETS rows with AppendAssetRow's values, written in place by the bulk path.
	void GrowAssetRows (uint32 Count)
	{
		SAssetsTable& assets = T.Assets;
		const uint32 size = assets.Guid.Size() + Count;
		assets.Guid.Grow(size, Epoch);
		assets.AssetId64.Grow(size, Epoch);
		assets.File.Grow(size, Epoch);
		assets.Type.Grow(size, Epoch);
		assets.AssetType.Grow(size, Epoch);
		assets.Importer.Grow(size, Epoch);
		assets.Flags.Grow(size, Epoch);
		assets.CookRule.Grow(size, Epoch);
		assets.Chunk.Grow(size, Epoch);
		assets.PrimaryName.Grow(size, Epoch);
		assets.Labels.Grow(size, Epoch);
		assets.FirstSub.Grow(size, Epoch);
		assets.NumSubs.Grow(size, Epoch);
		assets.TypeRow.Grow(size, Epoch);
		assets.ImportStatus.Grow(size, Epoch);
		assets.Problems.Grow(size, Epoch);
		assets.AnalyzeStamp.Grow(size, Epoch);
		assets.Name.Grow(size, Epoch);
		assets.ChangedRevision.Grow(size, Epoch);
		assets.Companions.Grow(size, Epoch);
		assets.BaseEdges.Grow(size, Epoch);
		assets.BaseEdgesMasked.Grow(size, Epoch);
		assets.OverflowEdges.Grow(size, Epoch);
		assets.Redirect.Grow(size, Epoch);   // each record sets its own (InvalidRow, or SetRedirects')
		assets.RowType.Grow(size, Epoch);    // too (InvalidTypeId, or a table's)
	}

	void GrowSubEntryRows (uint32 Count)
	{
		SSubEntryTable& subs = T.SubEntries;
		const uint32 size = subs.Owner.Size() + Count;
		subs.Owner.Grow(size, Epoch);
		subs.SubId.Grow(size, Epoch);
		subs.Key.Grow(size, Epoch);
		subs.Type.Grow(size, Epoch);
		subs.Flags.Grow(size, Epoch);
		subs.TypeRow.Grow(size, Epoch);
		subs.AssetId64.Grow(size, Epoch);
		subs.LabelRank.Grow(size, Epoch);
	}

	// The path target of an image string met for the first time. Its TargetsByKey entry waits in TargetKeys for one
	// InsertBulk (ListPathTargets), which also finds two strings of one path - an image written by ExportImage
	// never has them; any other image then goes to the replay.
	uint32 CreatePathTarget (FStringView TargetPath)
	{
		SGraphTables& graph = T.Graph;
		const uint64 exact = HashExact(TargetPath);
		STargetRow target;
		target.Kind = ETargetKind::Path;
		const uint32 file = FindFileRowExact(T, TargetPath);   // most references spell a file's path exactly
		target.Text = file != InvalidRow ? T.Files.Path[file] : T.Paths.Add(TargetPath, Epoch);
		const uint32 row = graph.Targets.Append(target, Epoch);
		graph.OverflowReverseHead.Append(InvalidRow, Epoch);
		TargetKeys.emplace_back(exact, row);
		const uint64 portable = HashPortable(TargetPath);
		TargetCandidates.emplace_back(portable, row);
		ForEachLabelSplit(TargetPath, [&] (uint32 Split)
		{
			TargetCandidates.emplace_back(HashPortable(TargetPath.Left(Split)), row);
			return true;
		});
		TargetPortableHashes.resize(row + 1u, 0u);
		TargetPortableHashes[row] = portable;
		return row;
	}

	// TargetsByKey for the path targets the image made; false when two of them spell one path.
	bool ListPathTargets ()
	{
		std::vector<std::pair<uint64, uint32>> scratch;
		RadixSortByKey(TargetKeys, scratch, [] (const std::pair<uint64, uint32>& Entry) { return Entry.first; });
		for (size_t i = 1u; i < TargetKeys.size(); ++i)
		{
			if (TargetKeys[i].first == TargetKeys[i - 1u].first
				&& T.Paths.Get(T.Graph.Targets[TargetKeys[i].second].Text)
					== T.Paths.Get(T.Graph.Targets[TargetKeys[i - 1u].second].Text))
			{
				return false;
			}
		}
		T.Graph.TargetsByKey.InsertBulk(TargetKeys, Epoch);
		return true;
	}

	// The key index of an image tag key for Type, or -1.
	int32 FindImageKey (SImageKeys& Keys, const SRegistryImage& Image, reflect::TypeId Type, uint32 Name) const
	{
		std::vector<std::pair<uint32, int32>>& known = Keys.ByType[Type];
		for (const auto& [name, key] : known)
		{
			if (name == Name)
			{
				return key;
			}
		}
		int32 key = -1;
		if (Name < Image.Names.size())
		{
			key = FindTableKey(T.Types[Type], Image.Names[Name]);
		}
		known.emplace_back(Name, key);
		return key;
	}

	/**
	 * A fresh type row's tags from the image. False for a tag the replay would drop (a key the type lacks, a value
	 * of another type, a single-valued key repeated).
	 */
	template <typename TNameId>
	bool WriteImageTags (
		reflect::TypeId Type,
		uint32 Row,
		const SRegistryImage& Image,
		SPoolRange Range,
		TNameId&& NameIdOf,
		SImageKeys& Keys)
	{
		CTypeTable& table = T.Types[Type];
		const SPoolRange range = ClampRange(Range, Image.Tags.size());
		uint64 seen = 0u;   // single-valued keys met so far (a type has fewer than 64 keys)
		bool bMulti = false;
		for (uint32 i = range.Begin; i < range.Begin + range.Count; ++i)
		{
			const SImageTag& tag = Image.Tags[i];
			const int32 key = FindImageKey(Keys, Image, Type, tag.Key);
			if (key < 0 || key >= 64 || tag.Type != table.Keys[key].Type)
			{
				return false;
			}
			const STagKeyDesc& desc = table.Keys[key];
			if (HasAnyFlags(desc.Flags, ETagFlags::MultiValue))
			{
				bMulti = true;
				continue;
			}
			if ((seen & (uint64(1) << key)) != 0u)
			{
				return false;
			}
			seen |= uint64(1) << key;
			STagColumn& column = table.Columns[key];
			column.Values.Set(Row, EncodeImageTag(desc.Type, tag, Image, NameIdOf), Epoch);
			column.PresentBits.Set(Row, true, Epoch);
		}
		if (!bMulti)
		{
			return true;
		}
		// MultiValue keys: each key's values in tag order, as one list.
		std::vector<uint64> items;
		for (uint32 key = 0u; key < table.Keys.size(); ++key)
		{
			const STagKeyDesc& desc = table.Keys[key];
			if (!HasAnyFlags(desc.Flags, ETagFlags::MultiValue))
			{
				continue;
			}
			items.clear();
			for (uint32 i = range.Begin; i < range.Begin + range.Count; ++i)
			{
				const SImageTag& tag = Image.Tags[i];
				if (FindImageKey(Keys, Image, Type, tag.Key) == static_cast<int32>(key))
				{
					items.push_back(EncodeImageTag(desc.Type, tag, Image, NameIdOf));
				}
			}
			if (!items.empty())
			{
				STagColumn& column = table.Columns[key];
				const uint32 begin = column.Multi.Append(items, Epoch);
				column.MultiRanges.Set(Row, SPoolRange { begin, static_cast<uint32>(items.size()) }, Epoch);
				column.Values.Set(Row, items[0], Epoch);
				column.PresentBits.Set(Row, true, Epoch);
			}
		}
		return true;
	}

	template <typename TNameId>
	uint64 EncodeImageTag (ETagType Type, const SImageTag& Tag, const SRegistryImage& Image, TNameId&& NameIdOf)
	{
		if (Type == ETagType::Name)
		{
			return NameIdOf(Tag.Text);
		}
		if (Type == ETagType::String)
		{
			return T.Strings.Add(
				Tag.Text < Image.Strings.size() ? Image.Strings[Tag.Text].View() : FStringView(), Epoch);
		}
		return Tag.Bits;
	}

	/**
	 * The primary directory of the adopted records (UpdatePrimary's entries, in record order), before FinishAdoption
	 * resolves the name targets that read it. Aliases are looked up once per asset type and reflected type.
	 */
	void AdoptPrimaries (uint32 RecordCount)
	{
		SPrimaryTable& primaries = T.Primaries;
		const SAssetsTable& assets = T.Assets;
		constexpr uint32 NotLooked = ~0u - 1u;
		std::vector<uint32> aliasOfAsset(CAssetTypeRegistry::Get().GetCount(), NotLooked);
		std::vector<uint32> aliasOfType(reflect::CTypeRegistry::Get().GetCount(), NotLooked);
		std::vector<std::pair<uint64, uint32>> byName;
		std::vector<std::pair<uint64, uint32>> byRecord;
		for (uint32 row = 0u; row < RecordCount; ++row)
		{
			if (assets.File[row] == InvalidRow)
			{
				continue;
			}
			const EAssetTypeIndex assetType = assets.AssetType[row];
			const reflect::TypeId type = assets.Type[row];
			uint32 aliasId = InvalidRow;
			const uint32 assetIndex = static_cast<uint32>(assetType);
			if (assetIndex < aliasOfAsset.size())
			{
				if (aliasOfAsset[assetIndex] == NotLooked)
				{
					const FStringView alias = CAssetTypeRegistry::Get().Get(assetType).PrimaryAlias;
					aliasOfAsset[assetIndex] = alias.IsEmpty() ? InvalidRow : T.Names.Intern(alias, Epoch);
				}
				aliasId = aliasOfAsset[assetIndex];
			}
			if (aliasId == InvalidRow && type < aliasOfType.size())
			{
				if (aliasOfType[type] == NotLooked)
				{
					const FStringView alias = GetPrimaryAlias(EAssetTypeIndex::Invalid, type);
					aliasOfType[type] = alias.IsEmpty() ? InvalidRow : T.Names.Intern(alias, Epoch);
				}
				aliasId = aliasOfType[type];
			}
			if (aliasId == InvalidRow)
			{
				continue;
			}
			const uint32 nameId = GetPrimaryNameId(T, row);
			if (nameId == InvalidRow)
			{
				continue;
			}
			const uint32 entry = primaries.Record.Append(row, Epoch);
			primaries.Alias.Append(aliasId, Epoch);
			primaries.Name.Append(nameId, Epoch);
			++primaries.Live;
			byName.emplace_back(HashPrimaryKey(T.Names.Get(aliasId), T.Names.Get(nameId)), entry);
			byRecord.emplace_back(MixRegistryKey(row), entry);
		}
		T.Indices.PrimaryByName.InsertBulk(byName, Epoch);
		T.Indices.PrimaryByRecord.InsertBulk(byRecord, Epoch);
	}

	/**
	 * SRowReferrerTable of an adopted store, from the resolved targets that name a row (few): each one's live reverse
	 * entries are its referencing records, counted once per (record, FromSub) as UpdateRowReferrers counts them.
	 */
	void AdoptRowReferrers ()
	{
		std::vector<std::pair<uint32, SWriterState::SRowReference>> references;
		const uint32 targetRows = T.Graph.Targets.Size();
		for (uint32 target = 0u; target < targetRows; ++target)
		{
			const STargetRow& row = T.Graph.Targets[target];
			if (row.State != ETargetState::Resolved || row.Resolved == InvalidRow)
			{
				continue;
			}
			const uint64 rowId = GetResolvedSub(T, row);
			if (rowId == 0u)
			{
				continue;
			}
			ForEachLiveReverseEdge(T, target, [&] (const SReverseEdge& Entry)
			{
				const SEdgeRow& edge = GetEdgeRow(T, Entry.Edge);
				if (HasAnyFlags(edge.Flags, EDepFlags::Row) || row.Kind == ETargetKind::Name)
				{
					references.emplace_back(
						Entry.Source, SWriterState::SRowReference { edge.FromSub, row.Resolved, rowId });
				}
			});
		}
		std::sort(references.begin(), references.end());
		references.erase(std::unique(references.begin(), references.end()), references.end());
		for (const auto& [source, reference] : references)
		{
			W.RowReferences[source].push_back(reference);
			AdjustRowReferrers(reference.Table, reference.RowId, 1);
		}
	}

	// Finish for AdoptIntoFreshStore: every target resolved once (the CSR is built: the reverse entries name their
	// sources), then Registry problems for the records whose edges carry REF006 or PATH001, problem counts,
	// intervals.
	void FinishAdoption ()
	{
		// Every target resolved, in chunks of whole pages of the targets column (ResolveTarget only reads; each
		// chunk writes its own rows), the chunks' lists joined in target order.
		const uint32 targetRows = T.Graph.Targets.Size();
		const std::vector<SChunkRange> chunks =
			SplitIntoChunks(AdoptPool, targetRows, RegistryPageRows, RegistryPageRows);
		std::vector<std::vector<uint32>> chunkSources(chunks.size());
		std::vector<std::vector<std::pair<uint64, uint32>>> chunkResolved(chunks.size());
		RunChunks(AdoptPool, chunks, [&] (uint32 Chunk, uint32 Begin, uint32 End)
		{
			std::vector<uint32>& sources = chunkSources[Chunk];
			std::vector<std::pair<uint64, uint32>>& byResolved = chunkResolved[Chunk];
			byResolved.reserve(End - Begin);
			for (uint32 target = Begin; target < End; ++target)
			{
				const STargetRow current = T.Graph.Targets[target];
				const uint64 portable = target < TargetPortableHashes.size() ? TargetPortableHashes[target] : 0u;
				const STargetRow resolved = current.Kind == ETargetKind::Path && portable != 0u
					? ResolveTarget(current, portable)
					: ResolveTarget(current);
				if (resolved.Resolved != InvalidRow)
				{
					byResolved.emplace_back(MixRegistryKey(resolved.Resolved), target);
				}
				T.Graph.Targets.Set(target, resolved, Epoch);
				if (resolved.State == ETargetState::Ambiguous
					|| (resolved.State == ETargetState::Resolved
						&& (resolved.bSpellingDiffers || resolved.bRedirected)))
				{
					ForEachLiveReverseEdge(
						T, target, [&] (const SReverseEdge& Entry) { sources.push_back(Entry.Source); });
				}
			}
		});
		std::vector<uint32> sources;
		std::vector<std::pair<uint64, uint32>> byResolved;
		byResolved.reserve(targetRows);
		for (uint32 c = 0u; c < chunks.size(); ++c)
		{
			sources.insert(sources.end(), chunkSources[c].begin(), chunkSources[c].end());
			byResolved.insert(byResolved.end(), chunkResolved[c].begin(), chunkResolved[c].end());
		}
		T.Graph.TargetsByResolved.InsertBulk(byResolved, Epoch);
		AdoptRowReferrers();
		// NAME001 of the adopted primary names that another record has too.
		for (uint32 entry = 0u; entry < T.Primaries.Record.Size(); ++entry)
		{
			uint32 first = InvalidRow;
			const uint32 record = T.Primaries.Record[entry];
			if (record != InvalidRow
				&& FindPrimaryRows(
					T, T.Names.Get(T.Primaries.Alias[entry]), T.Names.Get(T.Primaries.Name[entry]), first) > 1u)
			{
				sources.push_back(record);
			}
		}
		// NAME003 of the adopted former names (the few that claim nothing for their record; the check itself decides).
		for (uint32 entry = 0u; entry < T.FormerPrimaries.Record.Size(); ++entry)
		{
			if (T.FormerPrimaries.Record[entry] != InvalidRow)
			{
				sources.push_back(T.FormerPrimaries.Record[entry]);
			}
		}
		// M5's checks (Registry problems are never stored in an image): the records whose edges they read - typed and row
		// references (REF002, REF003, DATA005), REF009's hard references, and once the initial scan is over the declared ones that
		// lead nowhere (REF001, REF005) - compute their Registry problems; every record with
		// a resolved hard edge seeds the cycle search (REF004), whose members alone compute theirs again.
		const uint32 assetRows = T.Assets.File.Size();
		const std::vector<SChunkRange> recordChunks =
			SplitIntoChunks(AdoptPool, assetRows, RegistryPageRows, RegistryPageRows);
		std::vector<std::vector<uint32>> chunkChecks(recordChunks.size());
		std::vector<std::vector<uint32>> chunkHard(recordChunks.size());
		struct SReferenceTagWrite
		{
			reflect::TypeId Type;
			uint32 Key;
			uint32 TypeRow;
			std::optional<uint64> Bits;
		};
		std::vector<std::vector<SReferenceTagWrite>> chunkTags(recordChunks.size());
		RunChunks(AdoptPool, recordChunks, [&] (uint32 Chunk, uint32 Begin, uint32 End)
		{
			std::unordered_map<reflect::TypeId, TStringMap<int32>> keyCache;   // by the path in the type: ComputeReferenceTagKey
			for (uint32 row = Begin; row < End; ++row)
			{
				if (T.Assets.File[row] == InvalidRow)
				{
					continue;
				}
				const reflect::STypeInfo* type = reflect::CTypeRegistry::Get().Get(T.Assets.Type[row]);
				const bool bHardRowRefInPrimary = type != nullptr && type->bHardRowRefInPrimary;
				bool bCheck = false;
				bool bHard = false;
				// The text forms' reference tags as a commit derives them: an image holds what its store had, which for a
				// record that waited pending there is the gatherer's tags alone, and a target the image's store resolved may
				// not resolve here (another set of snapshot files). Only the tags that differ are written, after the chunks.
				ForEachReferenceTag(row, [&] (reflect::TypeId Type, FStringView Path)
				{
					TStringMap<int32>& keys = keyCache[Type];
					const auto found = keys.find(Path);
					return found != keys.end()
						? found->second
						: keys.emplace(FString(Path), ComputeReferenceTagKey(Type, Path)).first->second;
				}, [&] (reflect::TypeId Type, uint32 Key, uint32 TypeRow, std::optional<uint64> Bits)
				{
					if (!HoldsReferenceTag(Type, Key, TypeRow, Bits))
					{
						chunkTags[Chunk].push_back(SReferenceTagWrite { Type, Key, TypeRow, Bits });
					}
				});
				ForEachLiveEdge(T, row, [&] (uint32 EdgeRef)
				{
					const SEdgeRow& edge = GetEdgeRow(T, EdgeRef);
					const STargetRow& target = T.Graph.Targets[edge.Target];
					bCheck = bCheck || edge.ExpectedType != reflect::InvalidTypeId
						|| HasAnyFlags(edge.Flags, EDepFlags::Row) || target.Kind == ETargetKind::Name
						|| MayBeMissing(edge, target);
					if (HasAnyFlags(edge.Flags, EDepFlags::Hard) && !HasAnyFlags(edge.Flags, EDepFlags::Build))
					{
						bHard = bHard || (target.State == ETargetState::Resolved && target.Resolved != row);
						bCheck = bCheck || IsRef009Edge(row, edge, bHardRowRefInPrimary);
					}
				});
				if (bCheck)
				{
					chunkChecks[Chunk].push_back(row);
				}
				if (bHard)
				{
					chunkHard[Chunk].push_back(row);
				}
			}
		});
		for (uint32 chunk = 0u; chunk < recordChunks.size(); ++chunk)
		{
			sources.insert(sources.end(), chunkChecks[chunk].begin(), chunkChecks[chunk].end());
			HardSeeds.insert(chunkHard[chunk].begin(), chunkHard[chunk].end());
			for (const SReferenceTagWrite& write : chunkTags[chunk])
			{
				WriteReferenceTag(write.Type, write.Key, write.TypeRow, write.Bits);
			}
		}
		std::sort(sources.begin(), sources.end());
		sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
		for (const uint32 source : sources)
		{
			RecomputeRegistryProblems(source);
		}
		RecomputeHardEdgeProblems(sources);
		for (auto& [subject, diagnostics] : PendingViolations)
		{
			SetProblems(subject, EProblemSource::Registry, std::move(diagnostics));
		}
		std::unordered_set<uint32> counted;
		for (const uint32 subject : DirtySubjects)
		{
			const uint32 record = FindRecordOfSubject(T.Paths.Get(T.Problems.Subject[subject]));
			if (record != InvalidRow)
			{
				counted.insert(record);
			}
		}
		for (const uint32 row : counted)
		{
			RecomputeProblemCount(row);
		}
		for (MountId mount = 0u; mount < DirtyIntervals.size(); ++mount)
		{
			if (DirtyIntervals[mount] != 0u)
			{
				RecomputeIntervals(mount);
			}
		}
	}

	std::vector<uint32> NewFiles;                              // FILES rows this commit added (UpdateFileOrder ranks them)
	bool bFilesRemoved = false;                                // this commit removed a FILES row
	std::vector<std::pair<uint64, uint32>> SubOrder;           // RankSubEntries' scratch
	bool bBulk = false;                                        // AdoptIntoFreshStore: targets resolve at the end, all at once
	jobs::CWorkerPool* AdoptPool = nullptr;                    // AdoptIntoFreshStore's pool (may be null)
	std::vector<uint32> TypeCursor;                            // per type: the next row GrowTypeTables made
	std::vector<uint64> TargetPortableHashes;                  // per target row: HashPortable of its whole text (bulk)
	std::vector<std::pair<uint64, uint32>> TargetCandidates;   // bulk: PathTargetCandidates' entries, inserted at once
	std::vector<std::pair<uint64, uint32>> TargetKeys;         // bulk: the path targets' TargetsByKey entries

	// ---------------- Derived state ----------------

	// The entry a resolved target names, for messages: the file, or "file#label" for a sub-entry.
	FString DescribeResolvedEntry (const STargetRow& Target, FStringView OnDisk) const
	{
		const uint64 sub = GetResolvedSub(T, Target);
		const uint32 subRow = sub != 0u ? FindSubEntryRow(T, Target.Resolved, sub) : InvalidRow;
		return subRow != InvalidRow
			? FString::Format("{}#{}", OnDisk, T.Names.Get(T.SubEntries.Key[subRow]))
			: FString(OnDisk);
	}

	// The label of a resolved path target; empty when it names the file alone.
	[[nodiscard]] FStringView GetTargetLabel (const STargetRow& Target) const
	{
		const FStringView text = T.Paths.Get(Target.Text);
		return Target.FilePartLength < text.Len() ? text.RightChop(Target.FilePartLength + 1u) : FStringView();
	}


	// How a redirected path target got where it leads: by a former path of the file, by a former key of the row, or by both. The key
	// is told once the initial scan is over (CompleteInitialScan).
	struct PathRedirect_D
	{
		bool bPath = false;
		bool bKey = false;
	};


	[[nodiscard]] PathRedirect_D GetPathRedirect (const STargetRow& Target) const
	{
		PathRedirect_D redirect;
		redirect.bPath =
			!EqualPortable(T.Paths.Get(Target.Text).Left(Target.FilePartLength), GetRecordPath(Target.Resolved));
		if (Store.bInitialScanComplete)
		{
			(void)FindTableRowRedirected(T, Target.Resolved, GetTargetLabel(Target), redirect.bKey);
		}
		return redirect;
	}

	// What a redirected target resolved through (REF006): a former path; a former primary name; an entry of the id ledger, of this
	// very id or of a former GUID as a whole; a consolidated GUID; and for a name, a path's label, or an id of the record's own GUID,
	// a row's `$id`
	// pin (a name or path target's old key, or the id of a pinned row's current key) or a renamed sub-asset or CSV row
	// (SubAssets.Renamed).
	// A pin of the row that a ledger's entry or a former GUID leads to is not what led there.
	FString DescribeRedirect (const STargetRow& Target) const
	{
		if (Target.Kind == ETargetKind::Path)
		{
			if (const PathRedirect_D through = GetPathRedirect(Target); through.bPath)
			{
				return FString("its former path (FormerPaths)") + (through.bKey ? " and a former key of the row" : "");
			}
		}
		if (Target.Kind == ETargetKind::Name)
		{
			FStringView alias;
			FStringView name;
			FStringView rowKey;
			(void)SplitPrimaryText(T.Paths.Get(Target.Text), alias, name, rowKey);
			const SPrimaryNameMatch match = ResolvePrimaryName(T, alias, name);
			bool bFormerKey = false;
			if (match.Row != InvalidRow && !rowKey.IsEmpty())
			{
				(void)FindTableRowRedirected(T, match.Row, rowKey, bFormerKey);
			}
			if (match.bFormer)
			{
				return FString::Format(
					"a former name of '{}:{}' ({}){}", alias, T.Names.Get(GetPrimaryNameId(T, match.Row)),
					DescribeFormerNameSource(match.Source), bFormerKey ? " and the row's $id pin" : "");
			}
		}
		if (Target.Kind == ETargetKind::Guid)
		{
			// An entry is in the alias index only while no live redirect holds its id (BindLedgerGroup).
			const bool bFormerGuid = T.Assets.Guid[Target.Resolved] != Target.Guid;
			const auto [begin, end] = W.LedgerByRetiredGuid.equal_range(HashGuid(Target.Guid));
			for (auto it = begin; it != end; ++it)
			{
				const SWriterState::SLedgerAlias& alias = W.Ledger[it->second];
				if (alias.Entry != InvalidRow && alias.Alias.Retired.Guid == Target.Guid
					&& (alias.Alias.Retired.SubId == Target.TargetSub
						|| (bFormerGuid && alias.Alias.Retired.SubId == 0u)))
				{
					return "the id ledger (Schemas/Ids.lock.yml)";
				}
			}
			if (bFormerGuid)
			{
				return "a consolidated GUID (Aliases)";
			}
		}
		const uint64 sub = GetResolvedSub(T, Target);
		const uint32 subRow = sub != 0u ? FindSubEntryRow(T, Target.Resolved, sub) : InvalidRow;
		if (subRow != InvalidRow && HasAnyFlags(T.SubEntries.Flags[subRow], ERecordFlags::PinnedId))
		{
			return "the row's $id pin (a renamed row keeps its old id)";
		}
		return "a renamed sub-asset or row (SubAssets.Renamed)";
	}

	// A record's Registry list: the contract problems of its last upsert (fresh ones when it was upserted in
	// this commit, else the stored ones) plus those of its edges: REF006 and PATH001, and CheckReference's.
	void RecomputeRegistryProblems (uint32 Row)
	{
		if (T.Assets.File[Row] == InvalidRow)
		{
			return;
		}
		const FStringView path = T.Paths.Get(T.Files.Path[T.Assets.File[Row]]);
		std::vector<SDiagnostic> diagnostics;
		if (RecordsWithViolations.contains(Row))
		{
			const auto found = PendingViolations.find(path);
			if (found != PendingViolations.end())
			{
				diagnostics = std::move(found->second);
				PendingViolations.erase(found);
			}
		}
		else
		{
			const uint32 subject = FindProblemSubject(T, path);
			const uint32 source = SourceIndex(EProblemSource::Registry);
			if (subject != InvalidRow && T.Problems.Lists[source][subject] != nullptr)
			{
				for (const SDiagnostic& diagnostic : *T.Problems.Lists[source][subject])
				{
					if (!IsRecomputedRegistryCode(diagnostic.Code))
					{
						diagnostics.push_back(diagnostic);
					}
				}
			}
		}
		if (std::optional<SDiagnostic> duplicate = MakeDuplicateNameProblem(Row, path))
		{
			diagnostics.push_back(std::move(*duplicate));
		}
		std::unordered_set<uint32> reported;
		bool bHardEdges = false;
		const SEdgeRow* ref009Edge = nullptr;
		const reflect::STypeInfo* recordType = reflect::CTypeRegistry::Get().Get(T.Assets.Type[Row]);
		const bool bHardRowRefInPrimary = recordType != nullptr && recordType->bHardRowRefInPrimary;
		ForEachLiveEdge(T, Row, [&] (uint32 EdgeRef)
		{
			const SEdgeRow& edge = GetEdgeRow(T, EdgeRef);
			const STargetRow& target = T.Graph.Targets[edge.Target];
			// Hard edges (REF004's cycles, REF009) and typed or row references (REF002, REF003, DATA005): two flag tests for
			// the plain edges of a table's thousands of rows.
			if (HasAnyFlags(edge.Flags, EDepFlags::Hard) && !HasAnyFlags(edge.Flags, EDepFlags::Build))
			{
				bHardEdges = bHardEdges || (target.State == ETargetState::Resolved && target.Resolved != Row);
				if (ref009Edge == nullptr && IsRef009Edge(Row, edge, bHardRowRefInPrimary))
				{
					ref009Edge = &edge;
				}
			}
			if (edge.ExpectedType != reflect::InvalidTypeId || HasAnyFlags(edge.Flags, EDepFlags::Row)
				|| target.Kind == ETargetKind::Name || MayBeMissing(edge, target))
			{
				CheckReference(Row, path, edge, target, diagnostics);
			}
			// Only a target that reports anything needs the set (a table's thousands of plain edges skip it).
			PathRedirect_D through;
			if (target.State == ETargetState::Resolved && target.bRedirected && target.Kind == ETargetKind::Path)
			{
				through = GetPathRedirect(target);
			}
			const bool bRedirected =
				target.bRedirected && (target.Kind != ETargetKind::Path || through.bPath || through.bKey);
			const bool bReports = target.State == ETargetState::Ambiguous
				|| (target.State == ETargetState::Resolved && (target.bSpellingDiffers || bRedirected));
			if (!bReports || !reported.insert(edge.Target).second)
			{
				return;
			}
			const FStringView text = target.Text != InvalidRow ? T.Paths.Get(target.Text) : FStringView();
			if (target.State == ETargetState::Ambiguous)
			{
				SDiagnostic diagnostic = MakeRegistryDiagnostic(
					ESeverity::Error, Path001, path,
					FString::Format(
						"reference '{}' matches several files that differ only in case: it stays unresolved", text));
				diagnostic.FieldPath = edge.FieldPath != InvalidRow ? FString(T.Names.Get(edge.FieldPath)) : FString();
				diagnostics.push_back(std::move(diagnostic));
			}
			else if (target.State == ETargetState::Resolved && target.bSpellingDiffers)
			{
				const FStringView onDisk = T.Paths.Get(T.Files.Path[T.Assets.File[target.Resolved]]);
				SDiagnostic diagnostic = MakeRegistryDiagnostic(
					ESeverity::Info, Ref006, path,
					FString::Format(
						"reference '{}' resolves to '{}', which is spelled differently on disk", text,
						DescribeResolvedEntry(target, onDisk)));
				diagnostic.FieldPath = edge.FieldPath != InvalidRow ? FString(T.Names.Get(edge.FieldPath)) : FString();
				diagnostics.push_back(std::move(diagnostic));
			}
			else if (target.State == ETargetState::Resolved && bRedirected)
			{
				const FStringView onDisk = T.Paths.Get(T.Files.Path[T.Assets.File[target.Resolved]]);
				const FString named = target.Kind == ETargetKind::Path && !through.bKey
					? FString(text.Left(target.FilePartLength))
					: DescribeTarget(target);
				SDiagnostic diagnostic = MakeRegistryDiagnostic(
					ESeverity::Info, Ref006, path,
					FString::Format(
						"reference '{}' resolves to '{}' through {}", named, DescribeResolvedEntry(target, onDisk),
						DescribeRedirect(target)));
				diagnostic.FieldPath = edge.FieldPath != InvalidRow ? FString(T.Names.Get(edge.FieldPath)) : FString();
				diagnostics.push_back(std::move(diagnostic));
			}
		});
		if (bHardEdges && EdgesChanged.contains(Row))
		{
			HardSeeds.insert(Row);   // only edges that changed, or whose targets resolved anew, can make or break a cycle
		}
		AppendFormerNameProblems(Row, path, diagnostics);
		AppendCycleProblem(Row, path, diagnostics);
		if (ref009Edge != nullptr)
		{
			SWriterState::SRef009 ref009 {
				ref009Edge->FromSub != 0u, GetEdgeFieldPath(*ref009Edge), CountHardClosure(Row)
			};
			diagnostics.push_back(MakeRef009Problem(path, ref009));
			W.Ref009Records[Row] = std::move(ref009);
		}
		else
		{
			W.Ref009Records.erase(Row);
		}
		AppendLedgerProblems(Row, path, diagnostics);
		SetProblems(path, EProblemSource::Registry, std::move(diagnostics));
	}

	// ---------------- Reference checks at commit (REF001 to REF005, REF009, DATA005) ----------------

	// What the reference wrote: the path or name, or the id.
	[[nodiscard]] FString DescribeTarget (const STargetRow& Target) const
	{
		return Target.Kind != ETargetKind::Guid
			? FString(T.Paths.Get(Target.Text))
			: FString::Format(
				"{{{}}}{}", Target.Guid.ToString(),
				Target.TargetSub != 0u ? FString::Format("#{:016x}", Target.TargetSub) : FString());
	}

	// Whether REF001 and REF005 are asked of a reference at all: one that a field, a script or a tool declares. What an importer
	// reads by path (Build | Path) it reports itself, and what a schema-free file seems to name is a guess.
	[[nodiscard]] static bool IsDeclaredReference (const SEdgeRow& Edge) noexcept
	{
		return HasAnyFlags(Edge.Flags, EDepFlags::Declared)
			&& !HasAllFlags(Edge.Flags, EDepFlags::Build | EDepFlags::Path);
	}

	// Whether REF001 or REF005 may be due (CheckReference decides), by the two rows alone: a table's thousands of edges are asked.
	[[nodiscard]] bool MayBeMissing (const SEdgeRow& Edge, const STargetRow& Target) const noexcept
	{
		return Store.bInitialScanComplete && IsDeclaredReference(Edge)
			&& (Target.State == ETargetState::Unresolved
				|| (Target.State == ETargetState::Resolved && Target.TargetSub != 0u));
	}

	// Whether the labels of a record's file are known: it was analyzed, by an importer that is there and that read them.
	[[nodiscard]] bool KnowsLabels (uint32 Row) const
	{
		return T.Assets.ImportStatus[Row] == EImportStatus::Analyzed
			&& !HasAnyFlags(T.Assets.Flags[Row], ERecordFlags::LabelsPending);
	}

	/**
	 * REF001 (§4.4, warning): a declared reference that leads to nothing, with where it last was - its tombstone's place, and the
	 * path it carries as a hint, which may be from before a move - and the likeliest of what it may have meant
	 * (FindReferenceCandidates, dev builds; a primary name gives nothing to look for, but may be that of several assets). A
	 * companion has no record and is no such thing: it is there (ETargetState::Companion).
	 */
	void AppendMissingReference (
		uint32 Row,
		FStringView Path,
		const SEdgeRow& Edge,
		const STargetRow& Target,
		std::vector<SDiagnostic>& Out)
	{
		if (!MayBeMissing(Edge, Target))
		{
			return;
		}
		if (AwaitsTypes(Target))
		{
			W.HeldNames.insert(Edge.Target);
			return;
		}
		FString message = FString::Format("reference '{}' resolves to nothing", DescribeTarget(Target));
		if (Target.Kind == ETargetKind::Name)
		{
			AppendNameClaims(T.Paths.Get(Target.Text), message);
		}
		const FStringView hint =
			Target.Kind == ETargetKind::Guid && Target.Text != InvalidRow ? T.Paths.Get(Target.Text) : FStringView();
		const uint32 tombstone = Target.Kind == ETargetKind::Guid ? FindTombstoneRow(T, Target.Guid) : InvalidRow;
		const FStringView last =
			tombstone != InvalidRow ? T.Paths.Get(T.Tombstones.LastPath[tombstone]) : FStringView();
		if (!last.IsEmpty())
		{
			message.AppendFormat("; it was last at '{}'", last);
			if (!hint.IsEmpty() && !EqualPortable(hint, last))
			{
				message.AppendFormat(" (the reference says '{}')", hint);
			}
		}
		else if (!hint.IsEmpty())
		{
			message.AppendFormat("; the reference says it was at '{}'", hint);
		}
		const FStringView place = !last.IsEmpty() ? last : hint;
#if FRT_WITH_DEV_TOOLS
		if (Target.Kind != ETargetKind::Name)
		{
			SArchiveRef reference;
			reference.Id = SAssetId { Target.Guid, Target.TargetSub };
			reference.Path = FString(Target.Kind == ETargetKind::Path ? T.Paths.Get(Target.Text) : hint);
			std::vector<ReferenceCandidateFinder_T::Trace_D> traces;
			const std::vector<ReferenceCandidate_D> candidates =
				ReferenceCandidateFinder_T(Store.LiveView, W.CandidateLists)
					.Find(reference, Edge.ExpectedType, &traces);
			// Not the asset that refers: it may well have the file name of what it derives from.
			const auto candidate = std::find_if(
				candidates.begin(), candidates.end(),
				[&] (const ReferenceCandidate_D& Candidate) { return Candidate.Asset.Guid != T.Assets.Guid[Row]; });
			if (candidate != candidates.end())
			{
				// Another asset where the one that is missing was is seldom what became of it: the file has another id than it had.
				const bool bAtPath = candidate->Reason == ReferenceCandidateReason_E::AtPath;
				message += !bAtPath ? FString::Format(": did it become '{}'?", candidate->Path)
					: EqualPortable(candidate->Path, place)
						? FString(": another asset is there now (was its .meta lost or made anew?)")
					: FString::Format(
						": another asset is at '{}' now (was its .meta lost or made anew?)", candidate->Path);
			}
			RememberMissingTarget(Edge.Target, traces);
		}
#else
		(void)Row;
#endif
		SDiagnostic diagnostic = MakeRegistryDiagnostic(ESeverity::Warning, kRef001, Path, std::move(message));
		diagnostic.FieldPath = GetEdgeFieldPath(Edge);
		Out.push_back(std::move(diagnostic));
	}

	// Whether assets with the alias of a name target may be there whose type is not known: no type that is there gives it, and the
	// types of some records are missing (SPendingTypeTags), because their module is not loaded or does not build. Which assets have
	// its names cannot be told then, and a REF001 per reference would send the user after files that are all right.
	[[nodiscard]] bool AwaitsTypes (const STargetRow& Target) const
	{
		FStringView alias;
		FStringView name;
		FStringView rowKey;
		if (Target.Kind != ETargetKind::Name || !HasPendingTypes()
			|| !SplitPrimaryText(T.Paths.Get(Target.Text), alias, name, rowKey))
		{
			return false;
		}
		const CAssetTypeRegistry& assetTypes = CAssetTypeRegistry::Get();
		for (uint32 i = 0u; i < assetTypes.GetCount(); ++i)
		{
			if (EqualPortable(assetTypes.Get(static_cast<EAssetTypeIndex>(i)).PrimaryAlias, alias))
			{
				return false;
			}
		}
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		for (uint32 i = 0u; i < types.GetCount(); ++i)
		{
			const reflect::STypeInfo* info = types.Get(static_cast<reflect::TypeId>(i));
			if (info != nullptr && info->bBound && EqualPortable(info->PrimaryAlias, alias))
			{
				return false;
			}
		}
		return true;
	}

	[[nodiscard]] bool HasPendingTypes () const { return T.Pending != nullptr && !T.Pending->IsEmpty(); }

	// How many assets have the name of a target that resolves to nothing, when that is why (NAME001), or had it before (NAME003).
	void AppendNameClaims (FStringView Text, FString& OutMessage) const
	{
		FStringView alias;
		FStringView name;
		FStringView rowKey;
		if (!SplitPrimaryText(Text, alias, name, rowKey))
		{
			return;
		}
		const SPrimaryNameMatch match = ResolvePrimaryName(T, alias, name);
		if (match.LiveCount > 1u)
		{
			OutMessage.AppendFormat(": {} assets are named '{}:{}' (NAME001)", match.LiveCount, alias, name);
		}
		else if (match.LiveCount == 0u && match.FormerCount > 1u)
		{
			OutMessage.AppendFormat(
				": {} assets had the name '{}:{}' before (NAME003)", match.FormerCount, alias, name);
		}
	}

#if FRT_WITH_DEV_TOOLS
	// Under which keys a candidate for the target's REF001 would come (MarkMissingReferencesDirty).
	void RememberMissingTarget (uint32 Target, const std::vector<ReferenceCandidateFinder_T::Trace_D>& Traces)
	{
		std::vector<uint64> keys;
		for (const ReferenceCandidateFinder_T::Trace_D& trace : Traces)
		{
			keys.push_back(MakeFilePathKey(trace.Path));
			keys.push_back(MakeFileNameKey(HashFileName(trace.Path)));
			if (trace.Content.IsValid())
			{
				keys.push_back(MakeContentKey(GetContentBits(trace.Content)));
			}
		}
		std::sort(keys.begin(), keys.end());
		keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
		if (const auto known = W.MissingTargets.find(Target); known != W.MissingTargets.end())
		{
			if (known->second == keys)
			{
				return;
			}
			ForgetMissingTarget(Target);
		}
		for (const uint64 key : keys)
		{
			W.MissingByKey.emplace(key, Target);
		}
		W.MissingTargets.emplace(Target, std::move(keys));
	}

	void ForgetMissingTarget (uint32 Target)
	{
		const auto known = W.MissingTargets.find(Target);
		if (known == W.MissingTargets.end())
		{
			return;
		}
		for (const uint64 key : known->second)
		{
			W.MissingByKey.erase({ key, Target });
		}
		W.MissingTargets.erase(known);
	}
#endif

	/**
	 * The references with a REF001 that may say something else after this commit compute their Registry problems again. In every
	 * build one by an id whose tombstone came, went or names another place; in dev builds, which name a candidate, also one whose
	 * candidates may be others: an asset came, went, moved, took another type or other sub-assets, or gives up or takes a former
	 * path, a file has other bytes, or a tombstone came or went. Found by the file names and the bytes those have.
	 * All of them once a module was loaded or unloaded, for a type may derive from another one now (AreMissingReferencesOfOldTypes),
	 * and the names that waited for one, these also when no record's type is missing any more.
	 */
	void MarkMissingReferencesDirty ()
	{
		std::vector<uint32> targets;
		for (const uint64 guid : CandidateGuids)
		{
			W.GuidTargets.ForEach(guid, [&] (uint32 Target)
			{
				targets.push_back(Target);
				return true;
			});
		}
#if FRT_WITH_DEV_TOOLS
		if (!W.MissingTargets.empty())
		{
			CollectTargetsOfCandidates(targets);
		}
#endif
		const bool bOldTypes = AreMissingReferencesOfOldTypes();
		if (bOldTypes)
		{
			for (const auto& [target, keys] : W.MissingTargets)
			{
				targets.push_back(target);
			}
		}
		if (bOldTypes || !HasPendingTypes())
		{
			targets.insert(targets.end(), W.HeldNames.begin(), W.HeldNames.end());
			W.HeldNames.clear();   // one that has to wait still comes back (AppendMissingReference)
		}
		W.MissingTypeGeneration = reflect::CTypeRegistry::Get().GetGeneration();
		std::sort(targets.begin(), targets.end());
		targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
		for (const uint32 target : targets)
		{
			bool bMissing = false;
			if (T.Graph.Targets[target].State == ETargetState::Unresolved)
			{
				ForEachLiveReverseEdge(T, target, [&] (const SReverseEdge& Entry)
				{
					bMissing = true;
					MarkDirty(Entry.Source);
				});
			}
#if FRT_WITH_DEV_TOOLS
			if (!bMissing)
			{
				ForgetMissingTarget(target);
			}
#endif
		}
	}

#if FRT_WITH_DEV_TOOLS
	/**
	 * MarkMissingReferencesDirty's targets whose candidates may be others now: the references to a path where a file came, went,
	 * changed or was once, and those that look for the name or for the bytes of such a file. Not the latter where more files have
	 * the name or the bytes than are looked at, before this commit as well as after it: none of them is a candidate then, and a
	 * project that takes in thousands of albedo.png, a few in each commit, would judge every reference to one again each time.
	 */
	void CollectTargetsOfCandidates (std::vector<uint32>& OutTargets)
	{
		const auto noteFile = [&] (FStringView Path)
		{
			CandidateKeys.insert(MakeFilePathKey(Path));
			++CandidateNames[HashFileName(Path)];
		};
		const auto noteRecord = [&] (uint32 Row)
		{
			const uint32 file = T.Assets.File[Row];
			if (file == InvalidRow)
			{
				return;
			}
			noteFile(T.Paths.Get(T.Files.Path[file]));
			NoteCandidateContent(T.Files.ContentHash[file]);
			const uint32 redirect = T.Assets.Redirect[Row];
			const SPoolRange former = redirect != InvalidRow ? T.Redirects.FormerPaths[redirect] : SPoolRange {};
			for (uint32 i = former.Begin; i < former.Begin + former.Count; ++i)
			{
				CandidateKeys.insert(MakeFilePathKey(T.Paths.Get(T.FormerPaths[i])));
			}
		};
		for (const FString& path : TouchedRecordPaths)
		{
			noteFile(path);
		}
		for (const auto& [row, touch] : Touched)
		{
			noteRecord(row);
		}
		for (const uint32 model : CandidateModels)
		{
			noteRecord(model);
		}
		// Each file that came or went was counted once at least, so there were no fewer before than now without those.
		for (const auto& [name, changes] : CandidateNames)
		{
			if (W.CandidateLists.CountFilesOfName(name) <= size_t(kMaxAlikeFiles) + changes)
			{
				CandidateKeys.insert(MakeFileNameKey(name));
			}
		}
		for (const auto& [content, changes] : CandidateContents)
		{
			if (W.CandidateLists.CountFilesOfContent(content) <= size_t(kMaxAlikeFiles) + changes)
			{
				CandidateKeys.insert(MakeContentKey(content));
			}
		}
		for (const uint64 key : CandidateKeys)
		{
			for (auto it = W.MissingByKey.lower_bound({ key, 0u }); it != W.MissingByKey.end() && it->first == key;
				++it)
			{
				OutTargets.push_back(it->second);
			}
		}
	}
#endif

	void NoteCandidateContent (const hash::SContentHash& Content)
	{
		if (!W.MissingTargets.empty() && Content.IsValid())
		{
			++CandidateContents[GetContentBits(Content)];
		}
	}

	void NoteCandidateTombstone (const SGuid& Guid, FStringView LastPath)
	{
		CandidateGuids.insert(HashGuid(Guid));
		if (!W.MissingTargets.empty())
		{
			CandidateKeys.insert(MakeFilePathKey(LastPath));   // a reference by that path finds its bytes through it
		}
	}

	/**
	 * REF005 (§4.4, error): the asset is there, and the sub-asset that a declared reference names is not among those of its file -
	 * or it is an image of a glTF that lives in a file of its own: the entry has no build, and that file is what to refer to.
	 * Silent while the file's labels are not known (KnowsLabels), and for a model's references to its own images, which its
	 * importer makes. Entry: the SUBENTRY row, or InvalidRow. Whether it reported anything.
	 */
	[[nodiscard]] bool AppendLostSubAsset (
		uint32 Row,
		FStringView Path,
		const SEdgeRow& Edge,
		const STargetRow& Target,
		uint32 Entry,
		std::vector<SDiagnostic>& Out) const
	{
		if (!MayBeMissing(Edge, Target) || !KnowsLabels(Target.Resolved))
		{
			return false;
		}
		const FStringView targetPath = GetRecordPath(Target.Resolved);
		FString message;
		if (Entry == InvalidRow)
		{
			// The label as the reference spells it, else the one that the sub-asset had, if this process saw it go (VanishedRows). An
			// edge by id holds no label, though its document says one beside the id.
			const uint64 sub = GetResolvedSub(T, Target);
			const auto vanished = W.VanishedRows.find({ Target.Resolved, sub });
			const FStringView label = Target.Kind == ETargetKind::Path ? GetTargetLabel(Target)
				: vanished != W.VanishedRows.end() ? vanished->second.Key.View()
				: FStringView();
			message = !label.IsEmpty()
				? FString::Format(
					"'{}' has no sub-asset '{}' (its label was renamed or removed in the source, or it never had one)",
					targetPath, label)
				: FString::Format(
					"'{}' has no sub-asset of the label that the reference gives (its `sub`; id ${:016x}): it was renamed or removed "
					"in the source, or it never had one",
					targetPath, sub);
		}
		else
		{
			const uint32 file = Target.Resolved != Row ? FindImageFileTarget(T, Entry) : InvalidRow;
			if (file == InvalidRow)
			{
				return false;
			}
			const STargetRow& image = T.Graph.Targets[file];
			message = FString::Format(
				"'{}#{}' refers to an image of the model that lives in its own file", targetPath,
				T.Names.Get(T.SubEntries.Key[Entry]));
			if (image.State == ETargetState::Resolved)
			{
				message.AppendFormat(": use '{}'", GetRecordPath(image.Resolved));
			}
			else
			{
				message.AppendFormat(
					", '{}', which {}", T.Paths.Get(image.Text),
					image.State == ETargetState::Companion ? FStringView("no importer takes")
						: image.State == ETargetState::Ambiguous ? FStringView("several files answer to")
						: FStringView("is missing"));
			}
		}
		SDiagnostic diagnostic = MakeRegistryDiagnostic(ESeverity::Error, kRef005, Path, std::move(message));
		diagnostic.FieldPath = GetEdgeFieldPath(Edge);
		Out.push_back(std::move(diagnostic));
		return true;
	}

	// The codes RecomputeRegistryProblems derives from the edges and the ledger, so a stored list drops them and they are
	// computed again; every other code in a Registry list is a contract problem of the record's last upsert.
	[[nodiscard]] static bool IsRecomputedRegistryCode (uint32 Code) noexcept
	{
		return Code == Path001 || Code == Ref006 || Code == Name001 || Code == Name003 || Code == kRef001
			|| Code == Ref002 || Code == Ref003 || Code == Ref004 || Code == kRef005 || Code == Ref009
			|| Code == Data005;
	}

	[[nodiscard]] FString GetEdgeFieldPath (const SEdgeRow& Edge) const
	{
		return Edge.FieldPath != InvalidRow ? FString(T.Names.Get(Edge.FieldPath)) : FString();
	}

	[[nodiscard]] FStringView GetRecordPath (uint32 Row) const { return T.Paths.Get(T.Files.Path[T.Assets.File[Row]]); }

	// Whether Type is Wanted or reaches it through its bases (derived types are accepted where a base is expected).
	[[nodiscard]] static bool IsTypeOrDerived (reflect::TypeId Type, reflect::TypeId Wanted) noexcept
	{
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		for (uint32 depth = 0u; Type != reflect::InvalidTypeId && depth < 64u; ++depth)
		{
			if (Type == Wanted)
			{
				return true;
			}
			const reflect::STypeInfo* info = types.Get(Type);
			Type = info != nullptr ? info->Base : reflect::InvalidTypeId;
		}
		return false;
	}

	// A type's base chain as one value (its bases' TypeIds in order, and whether each is bound): REF003's and DATA005's
	// answers for a target of that type stay while it stays.
	[[nodiscard]] static uint64 HashTypeChain (reflect::TypeId Type) noexcept
	{
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		uint64 hash = 0x9e3779b97f4a7c15ull;
		for (uint32 depth = 0u; Type != reflect::InvalidTypeId && depth < 64u; ++depth)
		{
			const reflect::STypeInfo* info = types.Get(Type);
			hash =
				MixRegistryKey(hash ^ (static_cast<uint64>(Type) << 1u) ^ (info != nullptr && info->bBound ? 1u : 0u));
			Type = info != nullptr ? info->Base : reflect::InvalidTypeId;
		}
		return hash;
	}

	/**
	 * Finish's step for REF003 and DATA005: a target type whose base chain changed since a check read it (a module reload
	 * gave it another base, or released or bound it again, under the same TypeId) has the referrers of every record of
	 * that type, or with a row of that type, recompute their Registry problems.
	 */
	void RecheckChangedTypeChains ()
	{
		std::vector<reflect::TypeId> changed;
		for (auto& [type, hash] : W.CheckedTypeChains)
		{
			const uint64 now = HashTypeChain(type);
			if (now != hash)
			{
				hash = now;
				changed.push_back(type);
			}
		}
		if (changed.empty())
		{
			return;
		}
		std::vector<uint32> records;
		for (const reflect::TypeId type : changed)
		{
			if (type >= T.Types.size() || T.Types[type].Type != type)
			{
				continue;
			}
			const CTypeTable& table = T.Types[type];
			for (uint32 row = 0u; row < table.Records.Size(); ++row)
			{
				if (table.Dead.Test(row))
				{
					continue;
				}
				const uint32 value = table.Records[row];
				const uint32 asset = (value & SubEntryBit) != 0u ? T.SubEntries.Owner[value & ~SubEntryBit] : value;
				if (asset != InvalidRow && asset < T.Assets.File.Size() && T.Assets.File[asset] != InvalidRow)
				{
					records.push_back(asset);
				}
			}
		}
		std::sort(records.begin(), records.end());
		records.erase(std::unique(records.begin(), records.end()), records.end());
		for (const uint32 record : records)
		{
			MarkReferrersDirty(record);
		}
	}

	[[nodiscard]] static FStringView GetTypeName (reflect::TypeId Type) noexcept
	{
		const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
		return info != nullptr ? info->Name : FStringView("?");
	}

	/**
	 * REF002 (§4.3; warning while editing): a row reference names a row id its table does not have. The key is the one the
	 * reference wrote (a name target), else the one the vanished row had (VanishedRows), else the id. When exactly one key
	 * appeared in the change that lost the row, the message asks "did `Rifle` become `Rifle556`?" and ends with the pin
	 * fix-it as data, AppendRowPinText's " [pin: <table>#<key> $<16 hex>]" (AssetDiagnosticCodes.h), which FindRowPinFix
	 * (Meta/IdLedger.h) reads back through ParseRowPinText.
	 */
	[[nodiscard]] SDiagnostic MakeDanglingRowProblem (
		FStringView Subject,
		uint32 Table,
		uint64 RowId,
		FStringView Key,
		FString FieldPath,
		bool bLedger) const
	{
		const FStringView tablePath = GetRecordPath(Table);
		const auto vanished = W.VanishedRows.find({ Table, RowId });
		FString key = !Key.IsEmpty() ? FString(Key)
			: vanished != W.VanishedRows.end() ? vanished->second.Key
			: FString::Format("${:016x}", RowId);
		// At most MaxRowCandidates are named (a table re-keyed whole has thousands): "exactly one" needs only two to say no.
		std::vector<FStringView> candidates;
		bool bMoreCandidates = false;
		if (vanished != W.VanishedRows.end() && vanished->second.Appeared != nullptr)
		{
			for (const FString& appeared : *vanished->second.Appeared)
			{
				const uint32 sub = FindTableRow(T, Table, appeared.View());
				if (sub != InvalidRow && !HasAnyFlags(T.SubEntries.Flags[sub], ERecordFlags::PinnedId)
					&& T.SubEntries.SubId[sub] != RowId)
				{
					if (candidates.size() == MaxRowCandidates)
					{
						bMoreCandidates = true;
						break;
					}
					candidates.push_back(appeared.View());
				}
			}
		}
		FString message = bLedger
			? FString::Format(
				"row id ${:016x} ({}#{}), which the id ledger holds, is no row of the table any more", RowId,
				tablePath, key)
			: FString::Format("dangling row reference {}#{}", tablePath, key);
		if (candidates.size() == 1u)
		{
			message.AppendFormat(": did '{}' become '{}'? A $id pin keeps the old id", key, candidates[0]);
			AppendRowPinText(message, tablePath, candidates[0], RowId);
		}
		else if (!candidates.empty())
		{
			message += ": did it become one of ";
			for (uint32 i = 0u; i < candidates.size(); ++i)
			{
				message.AppendFormat("{}'{}'", i == 0u ? "" : ", ", candidates[i]);
			}
			message += bMoreCandidates ? ", or another key that appeared with it?" : "?";
		}
		SDiagnostic diagnostic = MakeRegistryDiagnostic(ESeverity::Warning, Ref002, Subject, std::move(message));
		diagnostic.FieldPath = std::move(FieldPath);
		return diagnostic;
	}

	/**
	 * The checks of one reference: REF001 for one that leads to nothing (AppendMissingReference); REF002 for a row its table lacks
	 * (a name target "DataTable:T#Row" whose
	 * table resolves, or an id whose table is there without that row); REF005 for a sub-asset its file lacks
	 * (AppendLostSubAsset); REF003 (error) for a target whose reflected type is
	 * neither the field's expected type nor derived from it (a row's row type for a row reference; a record of an unknown
	 * type, schema-free, is not judged); DATA005 (error, editor data) for a target the field's meta::AllowedTypes does
	 * not name.
	 */
	void CheckReference (
		uint32 Row,
		FStringView Path,
		const SEdgeRow& Edge,
		const STargetRow& Target,
		std::vector<SDiagnostic>& Out)
	{
		if (Target.Kind == ETargetKind::Name && Target.State == ETargetState::Unresolved)
		{
			FStringView alias;
			FStringView name;
			FStringView rowKey;
			const uint32 table = SplitPrimaryText(T.Paths.Get(Target.Text), alias, name, rowKey) && !rowKey.IsEmpty()
				? ResolvePrimaryName(T, alias, name).Row
				: InvalidRow;
			if (table != InvalidRow)
			{
				Out.push_back(
					MakeDanglingRowProblem(Path, table, MakeRowId(rowKey), rowKey, GetEdgeFieldPath(Edge), false));
				return;
			}
		}
		if (Target.State == ETargetState::Unresolved)
		{
			AppendMissingReference(Row, Path, Edge, Target, Out);
			return;
		}
		if (Target.State != ETargetState::Resolved || T.Assets.File[Target.Resolved] == InvalidRow)
		{
			return;
		}
		const uint64 sub = GetResolvedSub(T, Target);
		uint32 entry = InvalidRow;
		if (sub != 0u)
		{
			entry = FindSubEntryRow(T, Target.Resolved, sub);
			if (entry == InvalidRow)
			{
				if (HasAnyFlags(Edge.Flags, EDepFlags::Row))
				{
					Out.push_back(MakeDanglingRowProblem(
						Path, Target.Resolved, sub, FStringView(), GetEdgeFieldPath(Edge), false));
				}
				else
				{
					(void)AppendLostSubAsset(Row, Path, Edge, Target, entry, Out);
				}
				return;
			}
			if (AppendLostSubAsset(Row, Path, Edge, Target, entry, Out))
			{
				return;   // what kind of asset the entry would be is no question any more
			}
		}
		if (Edge.ExpectedType == reflect::InvalidTypeId)
		{
			return;
		}
		const reflect::TypeId actual = entry != InvalidRow ? T.SubEntries.Type[entry] : T.Assets.Type[Target.Resolved];
		const ERecordFlags flags =
			(entry != InvalidRow ? T.SubEntries.Flags[entry] : ERecordFlags::None) | T.Assets.Flags[Target.Resolved];
		if (actual == reflect::core_types::Get().Unknown || HasAnyFlags(flags, ERecordFlags::Schemaless))
		{
			return;   // a schema-free record: its type is not known here
		}
		W.CheckedTypeChains.try_emplace(actual, HashTypeChain(actual));
		if (!reflect::CTypeRegistry::Get().IsBound(actual))
		{
			return;   // a released stub (its module unloaded): its bases are not known until it is bound again
		}
		const FStringView targetPath = GetRecordPath(Target.Resolved);
		const FString named = entry != InvalidRow
			? FString::Format("{}#{}", targetPath, T.Names.Get(T.SubEntries.Key[entry]))
			: FString(targetPath);
		if (!IsTypeOrDerived(actual, Edge.ExpectedType))
		{
			SDiagnostic diagnostic = MakeRegistryDiagnostic(
				ESeverity::Error, Ref003, Path,
				FString::Format(
					"the reference wants a {}, and '{}' is a {}", GetTypeName(Edge.ExpectedType), named,
					GetTypeName(actual)));
			diagnostic.FieldPath = GetEdgeFieldPath(Edge);
			Out.push_back(std::move(diagnostic));
			return;
		}
#if FRT_WITH_EDITOR_DATA
		if (Edge.FieldPath == InvalidRow)
		{
			return;
		}
		const uint32 source = GetEdgeSourceSub(T, Row, Edge);
		const reflect::TypeId sourceType = source != InvalidRow ? T.SubEntries.Type[source] : T.Assets.Type[Row];
		const FStringView rowKey = source != InvalidRow ? T.Names.Get(T.SubEntries.Key[source]) : FStringView();
		const std::vector<reflect::TypeId>& allowed =
			FindAllowedTypes(sourceType, StripRowFieldHead(T.Names.Get(Edge.FieldPath), source != InvalidRow, rowKey));
		if (allowed.empty()
			|| std::any_of(
				allowed.begin(), allowed.end(), [&] (reflect::TypeId Type) { return IsTypeOrDerived(actual, Type); }))
		{
			return;
		}
		FString names;
		for (const reflect::TypeId type : allowed)
		{
			names.AppendFormat("{}{}", names.IsEmpty() ? "" : ", ", GetTypeName(type));
		}
		SDiagnostic diagnostic = MakeRegistryDiagnostic(
			ESeverity::Error, Data005, Path,
			FString::Format(
				"'{}' is a {}, which the field's AllowedTypes ({}) does not name", named, GetTypeName(actual), names));
		diagnostic.FieldPath = GetEdgeFieldPath(Edge);
		Out.push_back(std::move(diagnostic));
#else
		(void)Row;
#endif
	}

#if FRT_WITH_EDITOR_DATA
	/**
	 * DATA005's list: the meta::AllowedTypes of the reference field that FieldPath, an edge's path in SourceType
	 * (StripRowFieldHead's for a row), names (FindReferenceField), resolved to TypeIds; empty for none. Cached per commit by
	 * source type and path, so the rows of a table share their entries.
	 */
	const std::vector<reflect::TypeId>& FindAllowedTypes (reflect::TypeId SourceType, FStringView FieldPath)
	{
		TStringMap<std::vector<reflect::TypeId>>& cache = AllowedTypesCache[SourceType];
		const auto found = cache.find(FieldPath);
		if (found != cache.end())
		{
			return found->second;
		}
		return cache.emplace(FString(FieldPath), ComputeAllowedTypes(SourceType, FieldPath)).first->second;
	}

	static std::vector<reflect::TypeId> ComputeAllowedTypes (reflect::TypeId SourceType, FStringView FieldPath)
	{
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		const reflect::STypeInfo* info = types.Get(SourceType);
		if (info == nullptr || info->References.empty() || FieldPath.IsEmpty())
		{
			return {};
		}
		if (const reflect::SReferenceInfo* match = FindReferenceField(*info, FieldPath); match != nullptr)
		{
			const reflect::SReferenceInfo& reference = *match;
			// The field's owner struct, through the FieldPath (base steps, containers' element types).
			const reflect::STypeInfo* owner = info;
			for (size_t i = 0u; owner != nullptr && i < reference.FieldPath.size(); ++i)
			{
				const uint16 step = reference.FieldPath[i];
				if (step == reflect::FieldPathBaseStep)
				{
					owner = types.Get(owner->Base);
					continue;
				}
				if (step >= owner->Fields.size())
				{
					break;
				}
				if (i + 1u == reference.FieldPath.size())
				{
					std::vector<reflect::TypeId> allowed;
					const reflect::SFieldMeta* meta =
						owner->bBound && owner->Desc != nullptr && step < owner->Desc->Fields.size()
							? owner->Desc->Fields[step].Meta
							: nullptr;
					if (meta != nullptr)
					{
						for (const FStringLiteral name : meta->AllowedTypes)
						{
							const reflect::STypeLookup found = types.Find(FStringView(name));
							if (found.Type != reflect::InvalidTypeId)
							{
								allowed.push_back(found.Type);
							}
						}
					}
					return allowed;
				}
				const reflect::STypeInfo* next = types.Get(owner->Fields[step].Type);
				for (uint32 depth = 0u; next != nullptr && reflect::detail::IsContainerKind(next->Kind) && depth < 8u;
					++depth)
				{
					next = types.Get(next->Element);
				}
				owner = next;
			}
			return {};
		}
		return {};
	}
#endif

	// A hard edge as REF004 and REF009 count one: Hard, and not a build-time dependency.
	[[nodiscard]] static bool IsHardEdgeFlags (EDepFlags Flags) noexcept
	{
		return HasAnyFlags(Flags, EDepFlags::Hard) && !HasAnyFlags(Flags, EDepFlags::Build);
	}

	// The live hard edges of a record that resolve to another record: Visit(target ASSETS row, edge).
	template <typename TVisit>
	void ForEachHardTarget (uint32 Row, TVisit&& Visit) const
	{
		ForEachLiveEdge(T, Row, [&] (uint32 EdgeRef)
		{
			const SEdgeRow& edge = GetEdgeRow(T, EdgeRef);
			if (!HasAnyFlags(edge.Flags, EDepFlags::Hard) || HasAnyFlags(edge.Flags, EDepFlags::Build))
			{
				return;
			}
			const STargetRow& target = T.Graph.Targets[edge.Target];
			if (target.State == ETargetState::Resolved && target.Resolved != Row
				&& T.Assets.File[target.Resolved] != InvalidRow)
			{
				Visit(target.Resolved, edge);
			}
		});
	}

	// REF009's edges: a hard reference from a row whose row type reaches a hard reference, or a hard row reference of a
	// record whose primary type reaches one (the type facts A5 records).
	[[nodiscard]] bool IsRef009Edge (uint32 Row, const SEdgeRow& Edge, bool bHardRowRefInPrimary) const
	{
		if (Edge.FromSub == 0u)
		{
			return bHardRowRefInPrimary && HasAnyFlags(Edge.Flags, EDepFlags::Row);
		}
		const uint32 sub = GetEdgeSourceSub(T, Row, Edge);
		const reflect::STypeInfo* rowType =
			sub != InvalidRow ? reflect::CTypeRegistry::Get().Get(T.SubEntries.Type[sub]) : nullptr;
		return rowType != nullptr && rowType->bHardRefInRow;
	}

	// A new generation of the search scratch (SWriterState::Search*), sized to the ASSETS rows.
	uint32 BeginSearch ()
	{
		const size_t rows = T.Assets.File.Size();
		if (W.SearchStamp.size() < rows)
		{
			W.SearchStamp.resize(rows, 0u);
			W.SearchIndex.resize(rows, 0u);
			W.SearchLow.resize(rows, 0u);
			W.SearchOnStack.resize(rows, uint8(0));
		}
		if (++W.SearchGeneration == 0u)
		{
			std::fill(W.SearchStamp.begin(), W.SearchStamp.end(), 0u);
			W.SearchGeneration = 1u;
		}
		return W.SearchGeneration;
	}

	// How many records a record's hard references reach, itself aside (its hard closure through the graph).
	[[nodiscard]] uint32 CountHardClosure (uint32 Row)
	{
		const uint32 generation = BeginSearch();
		std::vector<uint32>& queue = W.SearchTargets;
		queue.clear();
		queue.push_back(Row);
		W.SearchStamp[Row] = generation;
		uint32 seen = 0u;
		while (!queue.empty() && seen <= MaxClosureCount)
		{
			const uint32 next = queue.back();
			queue.pop_back();
			ForEachHardTarget(next, [&] (uint32 Target, const SEdgeRow&)
			{
				if (W.SearchStamp[Target] != generation)
				{
					W.SearchStamp[Target] = generation;
					++seen;
					queue.push_back(Target);
				}
			});
		}
		queue.clear();
		return seen;
	}

	static constexpr uint32 MaxClosureCount = 1000000u;
	static constexpr uint32 MaxRowCandidates = 8u;   // REF002 names at most this many keys that appeared

	// REF009 (warning, §13.4): a hard reference in a row type, or a hard row reference in a primary type, with the record's
	// hard closure size.
	[[nodiscard]] SDiagnostic MakeRef009Problem (FStringView Path, const SWriterState::SRef009& Info) const
	{
		SDiagnostic diagnostic = MakeRegistryDiagnostic(
			ESeverity::Warning, Ref009, Path,
			Info.bRowEdge
				? FString::Format(
					"a table row holds a hard reference: loading the table loads its whole hard closure ({} assets); make the "
					"row's reference soft (TSoftAssetRef, TSoftRowRef)",
					Info.Closure)
				: FString::Format(
					"a primary asset holds a hard row reference: loading it loads the whole table and its hard closure ({} assets); "
					"make the reference soft (TSoftRowRef)",
					Info.Closure));
		diagnostic.FieldPath = Info.FieldPath;
		return diagnostic;
	}

	/**
	 * A REF009 record that did not change itself, after hard edges changed elsewhere: its closure counted again and, when the
	 * count moved, its stored REF009 replaced in place. Its other problems are not derived again (a table's thousands of
	 * row edges are not checked for an unrelated save). True when the list changed.
	 */
	bool RefreshRef009 (uint32 Row)
	{
		const auto found = W.Ref009Records.find(Row);
		if (found == W.Ref009Records.end() || T.Assets.File[Row] == InvalidRow)
		{
			return false;
		}
		const uint32 closure = CountHardClosure(Row);
		if (closure == found->second.Closure)
		{
			return false;
		}
		found->second.Closure = closure;
		const FStringView path = GetRecordPath(Row);
		const uint32 subject = FindProblemSubject(T, path);
		const uint32 source = SourceIndex(EProblemSource::Registry);
		std::vector<SDiagnostic> diagnostics;
		if (subject != InvalidRow && T.Problems.Lists[source][subject] != nullptr)
		{
			diagnostics = *T.Problems.Lists[source][subject];
		}
		const auto stale = std::find_if(
			diagnostics.begin(), diagnostics.end(),
			[] (const SDiagnostic& Diagnostic) { return Diagnostic.Code == Ref009; });
		if (stale != diagnostics.end())
		{
			*stale = MakeRef009Problem(path, found->second);
		}
		else
		{
			diagnostics.push_back(MakeRef009Problem(path, found->second));
		}
		SetProblems(path, EProblemSource::Registry, std::move(diagnostics));
		return true;
	}

	// REF004 (error): the record is in a hard reference cycle (CycleOf): the cycle's live records by path (a record removed
	// in this commit is left out until UpdateHardCycles runs; fewer than two left is no cycle), and the field of its first
	// hard edge into the cycle.
	void AppendCycleProblem (uint32 Row, FStringView Path, std::vector<SDiagnostic>& Out) const
	{
		const auto found = W.CycleOf.find(Row);
		if (found == W.CycleOf.end())
		{
			return;
		}
		const std::vector<uint32>& cycle = *found->second;
		std::vector<FStringView> paths;
		for (const uint32 member : cycle)
		{
			if (T.Assets.File[member] != InvalidRow)
			{
				paths.push_back(GetRecordPath(member));
			}
		}
		if (paths.size() < 2u)
		{
			return;
		}
		std::sort(paths.begin(), paths.end());
		FString members;
		for (uint32 i = 0u; i < paths.size() && i < 8u; ++i)
		{
			members.AppendFormat("{}{}", i == 0u ? "" : ", ", paths[i]);
		}
		if (paths.size() > 8u)
		{
			members.AppendFormat(" and {} more", paths.size() - 8u);
		}
		FString fieldPath;
		ForEachHardTarget(Row, [&] (uint32 Target, const SEdgeRow& Edge)
		{
			if (fieldPath.IsEmpty() && std::binary_search(cycle.begin(), cycle.end(), Target))
			{
				fieldPath = GetEdgeFieldPath(Edge);
			}
		});
		SDiagnostic diagnostic = MakeRegistryDiagnostic(
			ESeverity::Error, Ref004, Path,
			FString::Format(
				"hard reference cycle among {}: each waits for the next to be ready; make one of the references soft",
				members));
		diagnostic.FieldPath = std::move(fieldPath);
		Out.push_back(std::move(diagnostic));
	}

	// REF002 of the ledger (§4.3): a row id of this table the id ledger holds as a Canonical id that no row has now, even with
	// no referrer; the row the entry's Retired id names, when it is one of this table's, is the candidate.
	// A Canonical id that is itself a Retired id of the ledger (a pin dropped by a tool that appended "the pin's id -> the
	// current key's id", M11's rename-row) resolves through that entry and is no REF002.
	void AppendLedgerProblems (uint32 Row, FStringView Path, std::vector<SDiagnostic>& Out)
	{
		const auto [begin, end] = W.LedgerByRecord.equal_range(Row);
		if (begin == end || T.Assets.AssetType[Row] != EAssetTypeIndex::DataTable)   // a model's lost sub-asset is no row, and takes no pin
		{
			return;
		}
		std::vector<uint32> entries;
		for (auto it = begin; it != end; ++it)
		{
			entries.push_back(it->second);
		}
		std::sort(entries.begin(), entries.end());
		std::set<uint64> reported;
		for (const uint32 index : entries)
		{
			const SWriterState::SLedgerAlias& alias = W.Ledger[index];
			const SAssetId& canonical = alias.Alias.Canonical;
			if (alias.Record != Row || canonical.SubId == 0u || FindSubEntryRow(T, Row, canonical.SubId) != InvalidRow
				|| W.LedgerRetiredIds.contains(canonical) || !reported.insert(canonical.SubId).second)
			{
				continue;
			}
			SDiagnostic diagnostic =
				MakeDanglingRowProblem(Path, Row, canonical.SubId, FStringView(), FString("Rows"), true);
			const SAssetId& retired = alias.Alias.Retired;
			const uint32 candidate = retired.Guid == canonical.Guid && retired.SubId != 0u
				? FindSubEntryRow(T, Row, retired.SubId)
				: InvalidRow;
			if (candidate != InvalidRow && !ParseRowPinText(diagnostic.Message.View()).has_value()
				&& !HasAnyFlags(T.SubEntries.Flags[candidate], ERecordFlags::PinnedId))
			{
				const FStringView key = T.Names.Get(T.SubEntries.Key[candidate]);
				diagnostic.Message.AppendFormat(": did it become '{}'? A $id pin keeps the old id", key);
				AppendRowPinText(diagnostic.Message, Path, key, canonical.SubId);
			}
			Out.push_back(std::move(diagnostic));
		}
	}

	/**
	 * REF004 after the commit's Registry problems: Tarjan's strongly connected components over the hard edges reachable
	 * from the records found with hard edges (HardSeeds) and every record in a cycle before; a component of two or more
	 * records is a cycle. Returns the live records whose cycle changed (joined, left, or another set of records) and every
	 * member of a cycle one of whose records changed (a member renamed or moved: the others' messages name it), which
	 * compute their Registry problems again. A record outside every reachable component keeps no CycleOf entry. The
	 * search's per-record state is the writer's generation-stamped scratch, its targets one shared stack of ranges.
	 */
	std::vector<uint32> UpdateHardCycles ()
	{
		bool bAnyMemberDirty = false;
		for (const auto& [row, cycle] : W.CycleOf)
		{
			bAnyMemberDirty = bAnyMemberDirty || DirtyRecords.contains(row) || T.Assets.File[row] == InvalidRow;
		}
		if (HardSeeds.empty() && !bAnyMemberDirty)
		{
			return {};
		}
		std::vector<uint32> seeds(HardSeeds.begin(), HardSeeds.end());
		for (const auto& [row, cycle] : W.CycleOf)
		{
			if (T.Assets.File[row] != InvalidRow)
			{
				seeds.push_back(row);
			}
		}
		std::sort(seeds.begin(), seeds.end());
		seeds.erase(std::unique(seeds.begin(), seeds.end()), seeds.end());

		const uint32 generation = BeginSearch();
		std::vector<uint32>& targets = W.SearchTargets;
		targets.clear();
		std::vector<uint32> stack;
		std::unordered_map<uint32, std::shared_ptr<const std::vector<uint32>>> cycles;
		uint32 counter = 0u;
		struct SFrame
		{
			uint32 Row = InvalidRow;
			uint32 Begin = 0u;
			uint32 End = 0u;
			uint32 Cursor = 0u;
		};
		std::vector<SFrame> frames;
		const auto visited = [&] (uint32 Row) { return W.SearchStamp[Row] == generation; };
		// A record without hard targets is a component of its own at once: no frame, never on the stack (most targets of a
		// hard edge - textures, materials - have none).
		const auto push = [&] (uint32 Row)
		{
			const uint32 begin = static_cast<uint32>(targets.size());
			ForEachHardTarget(Row, [&] (uint32 Target, const SEdgeRow&) { targets.push_back(Target); });
			W.SearchStamp[Row] = generation;
			W.SearchIndex[Row] = W.SearchLow[Row] = ++counter;
			W.SearchOnStack[Row] = uint8(0);
			if (targets.size() == begin)
			{
				return;
			}
			W.SearchOnStack[Row] = uint8(1);
			stack.push_back(Row);
			std::sort(targets.begin() + begin, targets.end());
			targets.erase(std::unique(targets.begin() + begin, targets.end()), targets.end());
			frames.push_back(SFrame { Row, begin, static_cast<uint32>(targets.size()), begin });
		};
		for (const uint32 seed : seeds)
		{
			if (visited(seed))
			{
				continue;
			}
			push(seed);
			while (!frames.empty())
			{
				SFrame& frame = frames.back();
				if (frame.Cursor < frame.End)
				{
					const uint32 next = targets[frame.Cursor++];
					const uint32 row = frame.Row;
					if (!visited(next))
					{
						push(next);   // may grow frames and targets: frame is not used after it
					}
					else if (W.SearchOnStack[next] != 0u)
					{
						W.SearchLow[row] = (std::min)(W.SearchLow[row], W.SearchIndex[next]);
					}
					continue;
				}
				const uint32 row = frame.Row;
				targets.resize(frame.Begin);   // the frames above it are gone: its range is the stack's top
				frames.pop_back();
				if (!frames.empty())
				{
					const uint32 parent = frames.back().Row;
					W.SearchLow[parent] = (std::min)(W.SearchLow[parent], W.SearchLow[row]);
				}
				if (W.SearchLow[row] != W.SearchIndex[row])
				{
					continue;
				}
				std::vector<uint32> component;
				uint32 member = InvalidRow;
				do
				{
					member = stack.back();
					stack.pop_back();
					W.SearchOnStack[member] = uint8(0);
					component.push_back(member);
				}
				while (member != row);
				if (component.size() >= 2u)
				{
					std::sort(component.begin(), component.end());
					const auto shared = std::make_shared<const std::vector<uint32>>(std::move(component));
					for (const uint32 r : *shared)
					{
						cycles[r] = shared;
					}
				}
			}
		}
		targets.clear();

		std::vector<uint32> changed;
		for (const auto& [row, cycle] : W.CycleOf)
		{
			const auto now = cycles.find(row);
			if (T.Assets.File[row] != InvalidRow && (now == cycles.end() || *now->second != *cycle))
			{
				changed.push_back(row);
			}
		}
		for (const auto& [row, cycle] : cycles)
		{
			if (!W.CycleOf.contains(row))
			{
				changed.push_back(row);
			}
			else if (DirtyRecords.contains(row))
			{
				changed.insert(changed.end(), cycle->begin(), cycle->end());
			}
		}
		W.CycleOf = std::move(cycles);
		std::sort(changed.begin(), changed.end());
		changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
		return changed;
	}

	/**
	 * What hard edges changed in this commit decide beyond the records that changed: the records whose hard reference cycle
	 * changed (REF004) compute their Registry problems again, and, when any hard edge changed (bHardGraphChanged), every
	 * other record that reports REF009 counts its closure again and patches that one problem (RefreshRef009; few records
	 * report it). Dirty (sorted) gets them, for the problem counts.
	 */
	void RecomputeHardEdgeProblems (std::vector<uint32>& Dirty)
	{
		std::vector<uint32> again = UpdateHardCycles();
		HardSeeds.clear();
		std::sort(again.begin(), again.end());
		again.erase(std::unique(again.begin(), again.end()), again.end());
		for (const uint32 row : again)
		{
			RecomputeRegistryProblems(row);
		}
		HardSeeds.clear();
		if (bHardGraphChanged)
		{
			bHardGraphChanged = false;
			std::vector<uint32> ref009(W.Ref009Records.size());
			std::transform(
				W.Ref009Records.begin(), W.Ref009Records.end(), ref009.begin(),
				[] (const auto& Entry) { return Entry.first; });
			std::sort(ref009.begin(), ref009.end());
			for (const uint32 row : ref009)
			{
				if (!std::binary_search(Dirty.begin(), Dirty.end(), row)
					&& !std::binary_search(again.begin(), again.end(), row) && RefreshRef009(row))
				{
					again.insert(std::upper_bound(again.begin(), again.end(), row), row);
				}
			}
		}
		std::vector<uint32> merged;
		std::set_union(Dirty.begin(), Dirty.end(), again.begin(), again.end(), std::back_inserter(merged));
		Dirty = std::move(merged);
	}

	// The asset record a problem subject belongs to (its file, or "file#label"), InvalidRow for none.
	uint32 FindRecordOfSubject (FStringView Subject) const
	{
		uint32 file = FindFileRowExact(T, Subject);
		if (file == InvalidRow)
		{
			ForEachLabelSplit(Subject, [&] (uint32 Split)
			{
				file = FindFileRowExact(T, Subject.Left(Split));
				return file == InvalidRow;
			});
		}
		return file != InvalidRow ? T.Files.Record[file] : InvalidRow;
	}

	uint32 CountSubjectProblems (FStringView Subject) const
	{
		const uint32 subject = FindProblemSubject(T, Subject);
		if (subject == InvalidRow)
		{
			return 0u;
		}
		uint32 count = 0u;
		for (const CPagedColumn<FProblemList>& lists : T.Problems.Lists)
		{
			if (lists[subject] != nullptr)
			{
				count += static_cast<uint32>(lists[subject]->size());
			}
		}
		return count;
	}

	void RecomputeProblemCount (uint32 Row)
	{
		SAssetsTable& assets = T.Assets;
		if (assets.File[Row] == InvalidRow)
		{
			return;
		}
		const FStringView path = T.Paths.Get(T.Files.Path[assets.File[Row]]);
		uint32 count = CountSubjectProblems(path);
		// A sub-entry's problems are those of "path#label": only when some subject below the path exists at all (a
		// 5k-row table has none, as a rule) is each sub-entry's subject spelled out and looked up.
		FString below(path);
		below += '#';
		const auto firstBelow = W.SubjectsByText.lower_bound(below);
		const bool bSubjectsBelow =
			firstBelow != W.SubjectsByText.end() && firstBelow->first.View().StartsWith(below.View());
		for (uint32 i = 0u; bSubjectsBelow && i < assets.NumSubs[Row]; ++i)
		{
			const uint32 sub = assets.FirstSub[Row] + i;
			FString subject(path);
			subject += '#';
			subject += T.Names.Get(T.SubEntries.Key[sub]);
			count += CountSubjectProblems(subject);
		}
		const uint16 problems = static_cast<uint16>(count < 0xFFFFu ? count : 0xFFFFu);
		const ERecordFlags flags = assets.Flags[Row];
		const ERecordFlags updated =
			count > 0u ? (flags | ERecordFlags::HasProblems) : (flags & ~ERecordFlags::HasProblems);
		if (assets.Problems[Row] != problems || flags != updated)
		{
			// $Problems and is:problem changed, so the record changed (a change-ring entry, ChangedRevision),
			// also when the delta only set or cleared a problem list.
			assets.Problems.Set(Row, problems, Epoch);
			assets.Flags.Set(Row, updated, Epoch);
			Touch(Row, true, true);
		}
	}

	// The name targets of the primary names this commit touched, and every live record with such a name, now or before
	// (NAME001 is recomputed for duplicates and for the record a duplicate left alone, NAME003 for the claimants).
	void ResolveTouchedPrimaryKeys ()
	{
		for (const uint64 key : TouchedPrimaryKeys)
		{
			W.NameTargetsByKey.ForEach(key, [&] (uint32 Target)
			{
				TargetsToResolve.insert(Target);
				return true;
			});
			T.Indices.PrimaryByName.ForEach(key, [&] (uint32 Entry)
			{
				if (T.Primaries.Record[Entry] != InvalidRow)
				{
					MarkDirty(T.Primaries.Record[Entry]);
				}
				return true;
			});
			if (T.FormerPrimaries.Live != 0u)
			{
				T.Indices.FormerNamesByName.ForEach(key, [&] (uint32 Entry)
				{
					if (T.FormerPrimaries.Record[Entry] != InvalidRow)
					{
						MarkDirty(T.FormerPrimaries.Record[Entry]);
					}
					return true;
				});
			}
		}
		TouchedPrimaryKeys.clear();
	}

	// Whether the live record Row has a DATA007 among its Analyze problems: a validator (layer 2) failed when it was
	// analyzed, or when its main-thread step ran.
	bool HasValidatorFailure (uint32 Row) const
	{
		if (T.Assets.File[Row] == InvalidRow)
		{
			return false;
		}
		const uint32 subject = FindProblemSubject(T, T.Paths.Get(T.Files.Path[T.Assets.File[Row]]));
		if (subject == InvalidRow)
		{
			return false;
		}
		const FProblemList& list = T.Problems.Lists[SourceIndex(EProblemSource::Analyze)][subject];
		return list != nullptr
			&& std::any_of(
				list->begin(), list->end(), [] (const SDiagnostic& Diagnostic) { return Diagnostic.Code == Data007; });
	}

	// HashGuid of every record the change ring lists after Since (the commits before this one), but for those of which only the
	// problems changed: no validator sees them, and a store that replays the journal before its initial scan is over does not have
	// all of them. False when the ring has dropped some records.
	bool CollectChangesSince (uint64 Since, std::unordered_set<uint64>& Out) const
	{
		if (Since < W.DroppedUpTo)
		{
			return false;
		}
		const uint32 count = static_cast<uint32>(W.Ring.size());
		for (uint32 i = count; i > 0u; --i)   // newest first: the entries after Since are few
		{
			const SRingEntry& entry = W.Ring[(W.RingHead + i - 1u) % count];
			if (entry.Revision <= Since)
			{
				break;
			}
			if (!entry.bProblemsAlone)
			{
				Out.insert(HashGuid(entry.Guid));
			}
		}
		return true;
	}

	// The view this delta's validators looked in; null when it is not known: a replayed delta whose view was older than the
	// snapshot under the journal or had other mounts, or one that gives an older revision alone. A delta that names none brings
	// what was so in the commit before this one.
	[[nodiscard]] std::shared_ptr<const CRegistryView> GetValidatedView () const
	{
		if (ValidatedIn != nullptr)
		{
			return ValidatedIn;
		}
		const bool bLast = ValidatedAtRevision == 0u
			|| (ValidatedAtRevision != ValidatedBeforeAnEarlierCommit && ValidatedAtRevision + 1u >= Revision);
		return bLast ? Store.Acquire() : nullptr;
	}


	// What a reference leads to in a view, as a validator's lookup finds it: the file and the entry of it (0: the record).
	struct SLead
	{
		FStringView File;
		uint64 Sub = 0u;
		bool operator== (const SLead& Other) const noexcept { return Sub == Other.Sub && File == Other.File; }
	};


	// Nothing: an empty SLead.
	[[nodiscard]] static SLead FindLead (const CRegistryView& View, const STargetRow& Target, FStringView Text)
	{
		const SRegistryTables& tables = GetTables(View);
		const uint32 value = Target.Kind == ETargetKind::Guid
			? FindReferencedValue(tables, SAssetId { Target.Guid, Target.TargetSub })
			: (Target.Kind == ETargetKind::Path ? View.FindByPath(Text) : View.FindPrimaryText(Text))
				.value_or(SRecordId {})
				.Value;
		if (value == InvalidRow)
		{
			return {};
		}
		const bool bEntry = (value & SubEntryBit) != 0u;
		const uint32 record = bEntry ? tables.SubEntries.Owner[value & ~SubEntryBit] : value;
		return SLead {
			tables.Paths.Get(tables.Files.Path[tables.Assets.File[record]]),
			bEntry ? tables.SubEntries.SubId[value & ~SubEntryBit] : 0u
		};
	}

	// Whether a commit after revision Since, this one included, may have changed what Target leads to.
	[[nodiscard]] bool WasAskedSince (uint32 Target, uint64 Since) const
	{
		return Since < W.TargetsAskedFrom || (Target < W.TargetAskedAt.size() && W.TargetAskedAt[Target] > Since);
	}

	/**
	 * Whether a reference of the live record Row, from a source that runs validators, leads to something else than in Before.
	 * One that led nowhere there counts when the record failed alone: what a validator passed without is not looked for again, or
	 * every record that a scan reads before what it names would be analyzed twice. Only the references that a commit since
	 * Before asked are compared, so a table of thousands of rows costs what changed under it, not its size.
	 * Before null (GetValidatedView): whether it has such a reference at all, since nothing tells what each led to.
	 */
	[[nodiscard]] bool LeadsElsewhere (uint32 Row, const CRegistryView* Before)
	{
		const bool bFailed = HasValidatorFailure(Row);
		bool bElsewhere = false;
		ForEachLiveEdge(T, Row, [&] (uint32 EdgeRef)
		{
			const SEdgeRow& edge = GetEdgeRow(T, EdgeRef);
			if (bElsewhere || (Before != nullptr && !WasAskedSince(edge.Target, Before->GetRevision()))
				|| !RunsValidators(Row, edge.FromSub))
			{
				return;
			}
			if (Before == nullptr)
			{
				bElsewhere = true;
				return;
			}
			++ReferencesCompared;
			const STargetRow& target = T.Graph.Targets[edge.Target];
			const FStringView text = target.Text != InvalidRow ? T.Paths.Get(target.Text) : FStringView();
			const SLead before = FindLead(*Before, target, text);
			bElsewhere = (bFailed || !before.File.IsEmpty()) && !(FindLead(Store.LiveView, target, text) == before);
		});
		return bElsewhere;
	}

	/**
	 * Lists, among the records that this commit changes, those with a reference to a sub-asset or row that came or went. What it
	 * leads to is part of what its record says, and a loader walks the closure of a listed record alone, while the target may say
	 * the same (the id a label gives is the one its sub-asset has once it is there) and no problem of the record change. A
	 * reference to one that is not there counts too when its file began or ceased to wait for its labels: who loads the record
	 * waits for them, or no longer does.
	 */
	void TouchReferrersOfChangedEntries ()
	{
		if (EntriesChanged.empty())
		{
			return;
		}
		const std::shared_ptr<const CRegistryView> before = Store.Acquire();
		for (const auto& [row, bWaitChanged] : EntriesChanged)
		{
			T.Graph.TargetsByResolved.ForEach(MixRegistryKey(row), [&] (uint32 Target)
			{
				const STargetRow& target = T.Graph.Targets[Target];
				if (target.Resolved != row || target.TargetSub == 0u)
				{
					return true;
				}
				const FStringView text = target.Text != InvalidRow ? T.Paths.Get(target.Text) : FStringView();
				const SLead now = FindLead(Store.LiveView, target, text);
				if (now == FindLead(*before, target, text) && !(bWaitChanged && now.Sub == 0u))
				{
					return true;
				}
				ForEachLiveReverseEdge(T, Target, [&] (const SReverseEdge& Entry) { Touch(Entry.Source, true); });
				return true;
			});
		}
	}

	/**
	 * Validators' DATA007 against what changed since they looked (open item 14). A worker validates against the view its
	 * Analyze was submitted with, and a main-thread step against Live() as it began, so a record's DATA007 may name a
	 * primary or a row that a later commit adds, and a removal may make a passing lookup fail. The records found here -
	 * through the reverse reference index and their own edges, never a scan - are flagged StaleTags (their folder's next
	 * scan analyzes them again, also after a restart: the flag is persisted) and listed in RevalidateFiles:
	 * - a committed record whose reference resolved anew in this commit (what it names came, went or moved) or names a row or
	 *   sub-asset of a record whose own came or went (RevalidateCandidates); one that this delta brings is judged by the view
	 *   its validators had, below: what came and went since then is nothing they missed;
	 * - a record this delta brings (upserted, or given its step's computed tags) whose references resolve to a record
	 *   this commit added, re-rowed or re-named (PresenceChanged), or to one the change ring lists after the delta's
	 *   ValidatedAtRevision (a commit its validators did not see; a ring that dropped those revisions counts every target).
	 * In those cases only a record with a DATA007 among its Analyze problems is flagged (a validator's own code is not told
	 * from the gatherer's). A validator that passed is reached too, when its source - the record's type, or its row's row
	 * type - runs validators on a typed instance; a lookup no reference of the record names is not followed:
	 * - LostReferences: a reference the record had before this commit, whose record, row or sub-asset went or moved (its target
	 *   resolved to something else or nothing, its id led to one row through an alias and leads to another now, or what it
	 *   names left its table or file);
	 * - a record this delta brings, by its references as they are now (LeadsElsewhere): one that leads to something else than in
	 *   the view its validators looked in, whatever came, went, moved or was renamed in between, flags it, passed or failed
	 *   (passed: when it led to something there).
	 *   Asked of a record whose references this commit wrote or reached as in the cases above, and of every one when that view
	 *   is not the one before this commit; any other's lead where they led.
	 * A replay does the same: AdoptSnapshots gives each delta the view its validators had, as the replay makes it again. One
	 * whose view was older than the snapshot or had other mounts (ValidatedBeforeAnEarlierCommit, no view) counts every target as
	 * changed: a full write and a crash around one Analyze, or a plugin that came or went, cost another one, never a stale DATA007
	 * or a stale pass.
	 * The flags settle: a record analyzed again sees its targets as they are, its own commit re-rows and re-names nothing it
	 * references, and the ring holds no change of them after its new view.
	 */
	void MarkStaleValidations ()
	{
		std::vector<uint32> stale;
		const std::unordered_set<uint32> brought(ValidatedRecords.begin(), ValidatedRecords.end());
		std::unordered_set<uint32> broughtReached;   // perhaps by a reference it has no more: its present ones are asked below
		for (const uint32 row : RevalidateCandidates)
		{
			if (brought.contains(row))
			{
				broughtReached.insert(row);
			}
			else if (HasValidatorFailure(row))
			{
				stale.push_back(row);
			}
		}
		for (const uint64 lost : LostReferences)
		{
			const uint32 row = static_cast<uint32>(lost >> 32u);
			if (brought.contains(row))
			{
				broughtReached.insert(row);
			}
			else if (RunsValidators(row, static_cast<uint32>(lost & 0xFFFFFFFFu)))
			{
				stale.push_back(row);   // a validator that passed may fail now that what it found is gone
			}
		}
		const std::shared_ptr<const CRegistryView> before = GetValidatedView();
		const bool bOlderView = before == nullptr || before->GetRevision() + 1u < Revision;
		std::unordered_set<uint64> changedSince;
		bool bRingRead = false;
		bool bRingDropped = false;
		for (const uint32 row : brought)
		{
			if ((bOlderView || EdgesChanged.contains(row) || broughtReached.contains(row))
				&& LeadsElsewhere(row, before.get()))
			{
				stale.push_back(row);
				continue;
			}
			if (!HasValidatorFailure(row))
			{
				continue;
			}
			bool bStale = false;
			ForEachLiveEdge(T, row, [&] (uint32 EdgeRef)
			{
				const STargetRow& target = T.Graph.Targets[GetEdgeRow(T, EdgeRef).Target];
				if (bStale || target.Resolved == InvalidRow)
				{
					return;
				}
				if (PresenceChanged.contains(target.Resolved))
				{
					bStale = true;
					return;
				}
				if (ValidatedAtRevision == ValidatedBeforeAnEarlierCommit)
				{
					bStale = true;   // replayed: some commit of its process came between, which this store cannot name
					return;
				}
				if (ValidatedAtRevision == 0u || ValidatedAtRevision + 1u >= Revision)
				{
					return;   // no commit came between the validators' view and this one
				}
				if (!bRingRead)
				{
					bRingRead = true;
					bRingDropped = !CollectChangesSince(ValidatedAtRevision, changedSince);
				}
				bStale = bRingDropped || changedSince.contains(HashGuid(T.Assets.Guid[target.Resolved]));
			});
			if (bStale)
			{
				stale.push_back(row);
			}
		}
		std::sort(stale.begin(), stale.end());
		stale.erase(std::unique(stale.begin(), stale.end()), stale.end());
		for (const uint32 row : stale)
		{
			const ERecordFlags flags = T.Assets.Flags[row];
			if (HasAnyFlags(flags, ERecordFlags::StaleTags))
			{
				continue;
			}
			T.Assets.Flags.Set(row, flags | ERecordFlags::StaleTags, Epoch);
			Touch(row, true);
			RevalidateFiles.push_back(FString(T.Paths.Get(T.Files.Path[T.Assets.File[row]])));
		}
	}

	/**
	 * SRowReferrerTable for the records whose row references may have changed (RowRefsDirty): their edges were rewritten
	 * or dropped (a removed record too), or a target they reference resolved anew. A re-upsert whose edges took
	 * MatchesLiveEdges' path and whose targets stayed put - the 5k-row table with one value edited - walks none of them.
	 */
	void UpdateRowReferrersOfChanged ()
	{
		std::vector<uint32> rows(RowRefsDirty.begin(), RowRefsDirty.end());
		std::sort(rows.begin(), rows.end());
		for (const uint32 row : rows)
		{
			UpdateRowReferrers(row);
		}
		RowReferenceRecords += static_cast<uint32>(rows.size());
		RowRefsDirty.clear();
	}

	void Finish ()
	{
		SyncLedger();
		RecheckChangedTypeChains();
		// Targets whose candidate records changed, and the new ones.
		for (const FString& path : TouchedRecordPaths)
		{
			W.PathTargetCandidates.ForEach(HashPortable(path), [&] (uint32 Target)
			{
				TargetsToResolve.insert(Target);
				return true;
			});
		}
		for (const uint64 guidHash : TouchedGuids)
		{
			W.GuidTargets.ForEach(guidHash, [&] (uint32 Target)
			{
				TargetsToResolve.insert(Target);
				return true;
			});
		}
		MarkReferenceTagsOfRenamedIds();
		FinishDerivedState(true);
	}

	/**
	 * The records whose text-form reference tags hold the id of a record whose GUID this commit changed in place (a meta
	 * appeared for a file with a provisional id, a GUID edited by hand, two metas swapped): their path and name targets
	 * still resolve to the same row, so no resolution changes and ApplyTargetResolution queues nothing, yet the tag holds
	 * MakeAssetId64 of the old GUID. They write their reference tags again (WriteReferenceTagsOfChanged) and are touched,
	 * so their ChangedRevision moves with the tag.
	 */
	void MarkReferenceTagsOfRenamedIds ()
	{
		std::vector<uint32> renamed;
		for (const auto& [row, touch] : Touched)
		{
			if (touch.bExistedBefore && T.Assets.File[row] != InvalidRow && T.Assets.Guid[row] != touch.GuidBefore)
			{
				renamed.push_back(row);
			}
		}
		std::sort(renamed.begin(), renamed.end());
		for (const uint32 row : renamed)
		{
			T.Graph.TargetsByResolved.ForEach(MixRegistryKey(row), [&] (uint32 Target)
			{
				const STargetRow& target = T.Graph.Targets[Target];
				if (target.Resolved == row && target.Kind != ETargetKind::Guid)
				{
					ForEachLiveReverseEdge(T, Target, [&] (const SReverseEdge& Entry)
					{
						if (!Touched.contains(Entry.Source))
						{
							Touch(Entry.Source, true);
						}
						ReferenceTagRecords.insert(Entry.Source);
					});
				}
				return true;
			});
		}
	}

	/**
	 * What every commit owes the derived state once its records are written (Finish, and FinishTypeNames for a type
	 * commit): the name targets of the touched primary names and every other queued target resolved again; the Registry
	 * problems of the records whose edges or targets changed (NAME001 among them); the row referrer counts; the problem
	 * counts of the touched records and of the records whose subjects changed; ChangedRevision. bRecordCommit: a
	 * delta's commit, which also files the contract problems of items without a record and recomputes the folder
	 * intervals and the file order (a type commit changes neither).
	 */
	void FinishDerivedState (bool bRecordCommit)
	{
		ResolveTouchedPrimaryKeys();
		std::vector<uint32> targets(TargetsToResolve.begin(), TargetsToResolve.end());
		std::sort(targets.begin(), targets.end());
		W.TargetAskedAt.resize(T.Graph.Targets.Size(), 0u);
		for (const uint32 target : targets)
		{
			ApplyTargetResolution(target);
			W.TargetAskedAt[target] = Revision;
		}
		TargetsToResolve.clear();
		TouchReferrersOfChangedEntries();
		WriteReferenceTagsOfChanged();
		if (Store.bInitialScanComplete)
		{
			MarkMissingReferencesDirty();
			std::vector<uint32> models;
			for (const uint32 row : EdgesChanged)
			{
				if (T.Assets.File[row] != InvalidRow && T.Assets.AssetType[row] == EAssetTypeIndex::Model)
				{
					models.push_back(row);
				}
			}
			for (const uint32 row : models)
			{
				MarkReferrersDirty(row);   // REF005 names the file of an image that lives outside the model
			}
		}

		// Registry problems of every record whose edges or targets changed.
		std::vector<uint32> dirty(DirtyRecords.begin(), DirtyRecords.end());
		std::sort(dirty.begin(), dirty.end());
		RecordsChecked += static_cast<uint32>(dirty.size());
		for (const uint32 row : dirty)
		{
			RecomputeRegistryProblems(row);
		}
		RecomputeHardEdgeProblems(dirty);
		UpdateRowReferrersOfChanged();
		if (bRecordCommit)
		{
			MarkStaleValidations();
		}
		RevalidateCandidates.clear();
		LostReferences.clear();
		if (bRecordCommit)
		{
			// Contract problems of items that have no record (a malformed file upsert, a rule file, a mount): they
			// replace that subject's Registry list.
			for (auto& [subject, diagnostics] : PendingViolations)
			{
				SetProblems(subject, EProblemSource::Registry, std::move(diagnostics));
			}
		}

		// Problem counts and HasProblems of the records whose subjects changed.
		std::unordered_set<uint32> counted(dirty.begin(), dirty.end());
		for (const auto& [row, touch] : Touched)
		{
			counted.insert(row);
		}
		for (const uint32 subject : DirtySubjects)
		{
			const uint32 record = FindRecordOfSubject(T.Paths.Get(T.Problems.Subject[subject]));
			if (record != InvalidRow)
			{
				counted.insert(record);
			}
		}
		for (const uint32 row : counted)
		{
			RecomputeProblemCount(row);
		}

		if (bRecordCommit)
		{
			for (MountId mount = 0u; mount < DirtyIntervals.size(); ++mount)
			{
				if (DirtyIntervals[mount] != 0u)
				{
					RecomputeIntervals(mount);
				}
			}
			UpdateFileOrder();
		}

		for (const auto& [row, touch] : Touched)
		{
			if (T.Assets.File[row] != InvalidRow)
			{
				T.Assets.ChangedRevision.SetIfChanged(row, Revision, Epoch);
			}
		}
	}

public:
	// Whether there are REF001s, or names that wait for a type, from before the last load or unload of a module (RefreshTypes makes a
	// commit for them).
	[[nodiscard]] bool AreMissingReferencesOfOldTypes () const
	{
		return Store.bInitialScanComplete && (!W.MissingTargets.empty() || !W.HeldNames.empty())
			&& W.MissingTypeGeneration != reflect::CTypeRegistry::Get().GetGeneration();
	}

	// CompleteInitialScan's commit: every record with a reference that was not reported until now computes its Registry problems.
	// False, with nothing written, when there is none.
	[[nodiscard]] bool ReportHeldReferences ()
	{
		for (uint32 row = 0u; row < T.Graph.Targets.Size(); ++row)
		{
			const STargetRow& target = T.Graph.Targets[row];
			// By a former key perhaps (GetPathRedirect), which is said of every path, an importer's own too.
			const bool bRedirectedPath =
				target.State == ETargetState::Resolved && target.Kind == ETargetKind::Path && target.bRedirected;
			bool bHeld = target.State == ETargetState::Unresolved || bRedirectedPath;
			if (target.State == ETargetState::Resolved && !bHeld && target.TargetSub != 0u)
			{
				const uint32 entry = FindSubEntryRow(T, target.Resolved, GetResolvedSub(T, target));
				bHeld = entry == InvalidRow || FindImageFileTarget(T, entry) != InvalidRow;
			}
			if (bHeld)
			{
				ForEachLiveReverseEdge(T, row, [&] (const SReverseEdge& Entry)
				{
					if (bRedirectedPath || IsDeclaredReference(GetEdgeRow(T, Entry.Edge)))
					{
						MarkDirty(Entry.Source);
					}
				});
			}
		}
		if (DirtyRecords.empty())
		{
			return false;
		}
		FinishDerivedState(false);
		return true;
	}

	// ---------------- Types after a module load (M5, §5.2, §6.7) ----------------
	// The types with a table whose bound type now has another name, of which the name the table was made under is one of
	// its FormerTypeNames: a module reload in this process renamed it and rebound its TypeId.
	[[nodiscard]] std::vector<reflect::TypeId> FindRenamedTypeTables () const
	{
		std::vector<reflect::TypeId> renamed;
		for (const auto& [type, name] : W.TypeTableNames)
		{
			const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(type);
			if (FindTypeTable(T, type) == nullptr || info == nullptr || !info->bBound || info->Name == name.View())
			{
				continue;
			}
			if (std::any_of(
				info->FormerTypeNames.begin(), info->FormerTypeNames.end(),
				[&name] (FStringView Former) { return Former == name.View(); }))
			{
				renamed.push_back(type);
			}
		}
		std::sort(renamed.begin(), renamed.end());
		return renamed;
	}

	/**
	 * The records of the renamed Types, and the records owning a sub-entry of one, flagged LoadedThroughRedirect (§5.2,
	 * amendment A): what a snapshot's or a journal's decode sets for a record whose stored type name is a FormerTypeName,
	 * and an Analyze through the old name. The sub-entry itself is not flagged, as the gatherer flags no row. The tables'
	 * names become the types' names now.
	 */
	void MarkRenamedTypes (std::span<const reflect::TypeId> Types)
	{
		if (Types.empty())
		{
			return;
		}
		const std::vector<uint8> renamed = MakeTypeSet(Types);
		const auto contains = [&] (reflect::TypeId Type) { return Type < renamed.size() && renamed[Type] != 0u; };
		std::unordered_set<uint32> owners;
		for (uint32 row = 0u; row < T.Assets.File.Size(); ++row)
		{
			if (T.Assets.File[row] != InvalidRow && contains(T.Assets.Type[row]))
			{
				owners.insert(row);
			}
		}
		for (uint32 sub = 0u; sub < T.SubEntries.Owner.Size(); ++sub)
		{
			if (T.SubEntries.Owner[sub] != InvalidRow && contains(T.SubEntries.Type[sub]))
			{
				owners.insert(T.SubEntries.Owner[sub]);
			}
		}
		std::vector<uint32> rows(owners.begin(), owners.end());
		std::sort(rows.begin(), rows.end());
		for (const uint32 row : rows)
		{
			Touch(row, true);
			T.Assets.Flags.SetIfChanged(row, T.Assets.Flags[row] | ERecordFlags::LoadedThroughRedirect, Epoch);
			T.Assets.ChangedRevision.SetIfChanged(row, Revision, Epoch);
		}
		for (const reflect::TypeId type : Types)
		{
			W.TypeTableNames.insert_or_assign(type, FString(GetTypeName(type)));
		}
	}

	/**
	 * The live records the primary directory does not hold as their types have it now: filed under another alias, filed
	 * though their type is primary no more, or not filed though it is. A module reload may change a type's alias and nothing
	 * else, which changes no TagSchemaHash (a record gathers nothing from it) and no schema, so no list of types names it:
	 * every record is compared, one pass over the directory and one over the records.
	 */
	[[nodiscard]] std::vector<uint32> FindRealiasedRecords () const
	{
		std::vector<uint32> filed(T.Assets.File.Size(), InvalidRow);   // by ASSETS row: the alias it is filed under
		for (uint32 entry = 0u; entry < T.Primaries.Record.Size(); ++entry)
		{
			if (T.Primaries.Record[entry] != InvalidRow)
			{
				filed[T.Primaries.Record[entry]] = T.Primaries.Alias[entry];
			}
		}
		std::vector<uint32> rows;
		std::unordered_map<uint64, FStringView> aliasOf;   // (asset type, type) -> GetPrimaryAlias
		for (uint32 row = 0u; row < T.Assets.File.Size(); ++row)
		{
			if (T.Assets.File[row] == InvalidRow)
			{
				continue;
			}
			const uint64 key = (static_cast<uint64>(T.Assets.AssetType[row]) << 32u) | T.Assets.Type[row];
			const auto [it, bNew] = aliasOf.try_emplace(key);
			if (bNew)
			{
				it->second = GetPrimaryAlias(T.Assets.AssetType[row], T.Assets.Type[row]);
			}
			const FStringView alias = it->second;
			const bool bFiled = filed[row] != InvalidRow;
			if (bFiled ? T.Names.Get(filed[row]) != alias : !alias.IsEmpty() && GetPrimaryNameId(T, row) != InvalidRow)
			{
				rows.push_back(row);
			}
		}
		return rows;
	}

	// Files the records of FindRealiasedRecords anew, their former names with them; FinishTypeNames follows the keys.
	void RefileRecords (std::span<const uint32> Rows)
	{
		for (const uint32 row : Rows)
		{
			Touch(row, true);
			UpdatePrimary(row, false);
			T.Assets.ChangedRevision.SetIfChanged(row, Revision, Epoch);
		}
	}

	// The types among Types (every type with a table when bAll) whose table's TagSchemaHash is not its type's now, or
	// whose running configuration's recorded stamp is not the type's stamp now (decision 9).
	[[nodiscard]] std::vector<reflect::TypeId> FindChangedTypeTables (
		std::span<const reflect::TypeId> Types,
		bool bAll) const
	{
		std::vector<reflect::TypeId> changed;
		const auto check = [&] (reflect::TypeId Type)
		{
			const CTypeTable* table = FindTypeTable(T, Type);
			if (table != nullptr && IsRecordType(Type)
				&& (table->TagSchemaHash != ComputeTagSchemaHash(Type) || !IsTypeStampCurrent(table->Stamps, Type)))
			{
				changed.push_back(Type);
			}
		};
		if (bAll)
		{
			for (uint32 type = 0u; type < T.Types.size(); ++type)
			{
				check(static_cast<reflect::TypeId>(type));
			}
		}
		else
		{
			for (const reflect::TypeId type : Types)
			{
				check(type);
			}
		}
		return changed;
	}

	/**
	 * Drops each type's table and makes it again from the type's keys now: every live record and sub-entry of the type
	 * takes a row in the new table with no tags and is flagged StaleTags (a sub-entry's record too), so the next pass of
	 * its file analyzes it again. The new table keeps the other configurations' stamps (decision 9). Appends the files of
	 * the records it flagged to OutFiles.
	 */
	void DropTypeTables (std::span<const reflect::TypeId> Types, std::vector<FString>& OutFiles)
	{
		if (Types.empty())
		{
			return;
		}
		const std::vector<uint8> dropped = MakeTypeSet(Types);
		for (const reflect::TypeId type : Types)
		{
			CTypeTable& table = EnsureTypeTable(type);
			const uint32 garbage = CountTableGarbage(table);
			T.GarbagePoolItems += garbage;
			const STypeStamps carried = table.Stamps;
			InitTypeTable(table, type, carried);
			++W.TypeTableDrops[type];
		}
		// One pass over ASSETS and one over SUBENTRY for all the dropped types, rows in order (each table's rows too).
		std::unordered_set<uint32> owners;
		for (uint32 row = 0u; row < T.Assets.File.Size(); ++row)
		{
			const reflect::TypeId type = T.Assets.Type[row];
			if (T.Assets.File[row] != InvalidRow && type < dropped.size() && dropped[type] != 0u)
			{
				T.Assets.TypeRow.Set(row, AddTypeRow(type, row), Epoch);
				owners.insert(row);
			}
		}
		for (uint32 sub = 0u; sub < T.SubEntries.Owner.Size(); ++sub)
		{
			const reflect::TypeId type = T.SubEntries.Type[sub];
			if (T.SubEntries.Owner[sub] != InvalidRow && type < dropped.size() && dropped[type] != 0u)
			{
				T.SubEntries.TypeRow.Set(sub, AddTypeRow(type, SubEntryBit | sub), Epoch);
				T.SubEntries.Flags.Set(sub, T.SubEntries.Flags[sub] | ERecordFlags::StaleTags, Epoch);
				owners.insert(T.SubEntries.Owner[sub]);
			}
		}
		FlagStale(owners, OutFiles);
	}

	// The records of Types (and of their sub-entries of Types) flagged StaleTags; their files appended to OutFiles.
	void MarkTypesStale (std::span<const reflect::TypeId> Types, std::vector<FString>& OutFiles)
	{
		const std::vector<uint8> types = MakeTypeSet(Types);
		const auto contains = [&] (reflect::TypeId Type) { return Type < types.size() && types[Type] != 0u; };
		std::unordered_set<uint32> owners;
		for (uint32 row = 0u; row < T.Assets.File.Size(); ++row)
		{
			if (T.Assets.File[row] != InvalidRow && contains(T.Assets.Type[row]))
			{
				owners.insert(row);
			}
		}
		for (uint32 sub = 0u; sub < T.SubEntries.Owner.Size(); ++sub)
		{
			if (T.SubEntries.Owner[sub] != InvalidRow && contains(T.SubEntries.Type[sub]))
			{
				T.SubEntries.Flags.SetIfChanged(sub, T.SubEntries.Flags[sub] | ERecordFlags::StaleTags, Epoch);
				owners.insert(T.SubEntries.Owner[sub]);
			}
		}
		FlagStale(owners, OutFiles);
	}

	// The pairs of the pending type at Index (none when the table holds none for it).
	[[nodiscard]] static STypeStamps GetPendingStamps (const SPendingTypeTags& Pending, uint32 Index) noexcept
	{
		return Index < Pending.Stamps.size() ? Pending.Stamps[Index] : STypeStamps {};
	}

	// A bitmap of TypeIds (1 = in Types), sized to the largest.
	[[nodiscard]] static std::vector<uint8> MakeTypeSet (std::span<const reflect::TypeId> Types)
	{
		std::vector<uint8> set;
		for (const reflect::TypeId type : Types)
		{
			if (type >= set.size())
			{
				set.resize(static_cast<size_t>(type) + 1u, 0u);
			}
			set[type] = 1u;
		}
		return set;
	}

	/**
	 * The pending types' resolution, once each (index into SPendingTypeTags::Types): -1 while the name is unknown (or a
	 * stub), -2 when it resolves with another TagSchemaHash or, for the running configuration, another recorded stamp than
	 * the type's now (decision 9; a pending type without pairs, a journal's, records none), else the TypeId. A type that
	 * gathers nothing from its fields (HasGatheredFields) has no stamp to compare, and its snapshot wrote no table for it: its
	 * entry's hash is unknown (0), and it binds. With a hash that is not the type's, the entry was gathered while the type
	 * had such a field.
	 */
	[[nodiscard]] std::vector<int32> ResolvePendingTypes (std::vector<uint8>* OutThroughRedirect = nullptr) const
	{
		std::vector<int32> typeOf;
		if (T.Pending == nullptr)
		{
			return typeOf;
		}
		const SPendingTypeTags& pending = *T.Pending;
		typeOf.assign(pending.Types.size(), -1);
		if (OutThroughRedirect != nullptr)
		{
			OutThroughRedirect->assign(pending.Types.size(), 0u);
		}
		for (uint32 i = 0u; i < pending.Types.size(); ++i)
		{
			const reflect::STypeLookup found = reflect::CTypeRegistry::Get().Find(pending.Types[i].Name);
			const reflect::TypeId type = found.Type;
			if (IsBoundRecordType(type))
			{
				const uint64 stored = pending.Types[i].TagSchemaHash;
				const bool bSame = HasGatheredFields(type)
					? ComputeTagSchemaHash(type) == stored && IsTypeStampCurrent(GetPendingStamps(pending, i), type)
					: stored == 0u || ComputeTagSchemaHash(type) == stored;
				typeOf[i] = bSame ? static_cast<int32>(type) : -2;
				if (OutThroughRedirect != nullptr)
				{
					(*OutThroughRedirect)[i] = found.bThroughRedirect ? 1u : 0u;   // the stored name is a FormerTypeName
				}
			}
		}
		return typeOf;
	}

	// Whether some pending entry's type name resolves now (BindPending would change something).
	[[nodiscard]] bool HasResolvablePending () const
	{
		if (T.Pending == nullptr || T.Pending->IsEmpty())
		{
			return false;
		}
		for (const auto& [id64, name] : T.Pending->RowTypes)
		{
			if (IsBoundRecordType(reflect::CTypeRegistry::Get().Find(name).Type))
			{
				return true;
			}
		}
		const std::vector<int32> typeOf = ResolvePendingTypes();
		for (const auto& [id64, entry] : T.Pending->Entries)
		{
			if (typeOf[entry.Type] != -1)
			{
				return true;
			}
		}
		return false;
	}

	/**
	 * Binds the pending entries (SPendingTypeTags) whose type name now resolves to a record type with the TagSchemaHash
	 * they were gathered under: the record or sub-entry moves to that type's table with its tags and loses the flags the
	 * store added for it (Added); its record loses the store's StaleTags once nothing of it is pending. Flags the entry
	 * was stored with stay, and a record left StaleTags that way has its file appended to OutStale (to be analyzed). An
	 * entry whose name resolves with another hash is dropped and its record stays StaleTags, its file appended to
	 * OutStale; a name still unknown stays pending. Returns how many entries were bound. The row types kept by name are
	 * bound first (BindRowTypes), uncounted.
	 */
	uint32 BindPending (std::vector<FString>& OutStale)
	{
		if (T.Pending == nullptr || T.Pending->IsEmpty())
		{
			return 0u;
		}
		BindRowTypes();
		std::vector<uint8> throughRedirect;
		const std::vector<int32> typeOf = ResolvePendingTypes(&throughRedirect);
		std::vector<std::pair<uint64, SPendingTypeTags::SEntry>> entries;
		for (const auto& [id64, entry] : T.Pending->Entries)
		{
			if (typeOf[entry.Type] != -1)
			{
				entries.emplace_back(id64, entry);
			}
		}
		std::sort(entries.begin(), entries.end(), [] (const auto& A, const auto& B) { return A.first < B.first; });
		uint32 bound = 0u;
		std::unordered_set<uint32> owners;
		std::unordered_set<uint32> staleOwners;
		std::unordered_set<uint32> boundOwners;   // a record or a sub-entry of it moved to its type
		for (const auto& [id64, entry] : entries)
		{
			const ERecordFlags added = GetPendingAddedFlags(T.Pending.get(), id64);
			EditPending().Entries.erase(id64);
			const uint32 value = FindRecordValueById64(T, id64);
			if (value == InvalidRow)
			{
				EditPending().Added.erase(id64);
				continue;
			}
			const bool bSub = (value & SubEntryBit) != 0u;
			const uint32 owner = bSub ? T.SubEntries.Owner[value & ~SubEntryBit] : value;
			owners.insert(owner);
			if (typeOf[entry.Type] < 0)
			{
				// Another schema: the row stays frt.Unknown, Schemaless | StaleTags for real now (it is gathered again).
				EditPending().Added.erase(id64);
				staleOwners.insert(owner);
				continue;
			}
			const reflect::TypeId type = static_cast<reflect::TypeId>(typeOf[entry.Type]);
			const FStringView path = T.Paths.Get(T.Files.Path[T.Assets.File[owner]]);
			if (bSub)
			{
				const uint32 sub = value & ~SubEntryBit;
				KillTypeRow(T.SubEntries.Type[sub], T.SubEntries.TypeRow[sub]);
				T.SubEntries.Type.Set(sub, type, Epoch);
				T.SubEntries.TypeRow.Set(sub, AddTypeRow(type, SubEntryBit | sub), Epoch);
				WriteTags(type, T.SubEntries.TypeRow[sub], entry.Tags, path);
				T.SubEntries.Flags.Set(sub, T.SubEntries.Flags[sub] & ~added, Epoch);
				EditPending().Added.erase(id64);
			}
			else
			{
				KillTypeRow(T.Assets.Type[owner], T.Assets.TypeRow[owner]);
				T.Assets.Type.Set(owner, type, Epoch);
				T.Assets.TypeRow.Set(owner, AddTypeRow(type, owner), Epoch);
				WriteTags(type, T.Assets.TypeRow[owner], entry.Tags, path);
				// It has a schema now; the store's StaleTags waits for its pending sub-entries (below).
				T.Assets.Flags.Set(owner, T.Assets.Flags[owner] & ~(added & ERecordFlags::Schemaless), Epoch);
				SetPendingAdded(id64, added & ~ERecordFlags::Schemaless);
				UpdatePrimary(owner, false);   // its reflected type may give it a primary alias
			}
			boundOwners.insert(owner);
			// The type's table carries the other configurations' stamps the pending type's table had (decision 9).
			EnsureTypeTable(type).Stamps.MergeAbsent(GetPendingStamps(*T.Pending, entry.Type));
			if (throughRedirect[entry.Type] != 0u)
			{
				// Bound through a FormerTypeName (the type was renamed since its tags were gathered): the record is read
				// through a redirect, as a decode with the type registered flags it - the owner of a sub-entry, never the row.
				T.Assets.Flags.Set(owner, T.Assets.Flags[owner] | ERecordFlags::LoadedThroughRedirect, Epoch);
			}
			++bound;
		}
		for (const uint32 owner : owners)
		{
			Touch(owner, true);
			T.Assets.ChangedRevision.SetIfChanged(owner, Revision, Epoch);
			const uint64 ownerId = T.Assets.AssetId64[owner];
			bool bStillPending = FindPendingTags(T, ownerId) != nullptr;
			for (uint32 i = 0u; i < T.Assets.NumSubs[owner] && !bStillPending; ++i)
			{
				bStillPending = FindPendingTags(T, T.SubEntries.AssetId64[T.Assets.FirstSub[owner] + i]) != nullptr;
			}
			if (bStillPending)
			{
				continue;
			}
			T.Assets.Flags.Set(owner, T.Assets.Flags[owner] & ~GetPendingAddedFlags(T.Pending.get(), ownerId), Epoch);
			SetPendingAdded(ownerId, ERecordFlags {});
			if (HasAnyFlags(T.Assets.Flags[owner], ERecordFlags::StaleTags))
			{
				staleOwners.insert(owner);   // stored StaleTags (its producer's): it is analyzed like any stale record
			}
		}
		FlagStale(staleOwners, OutStale);
		std::vector<uint32> rebound(boundOwners.begin(), boundOwners.end());
		std::sort(rebound.begin(), rebound.end());
		for (const uint32 owner : rebound)
		{
			RestoreExpectedTypes(owner);
			// Its type changed from frt.Unknown: its own references (REF003, DATA005, REF009) and its referrers', which compare
			// their targets' types, are checked again (FinishTypeNames).
			MarkDirty(owner);
			MarkReferrersDirty(owner);
			NoteModelsOfImage(owner);
			// Its tags are the pending entry's, as gathered: the text forms' reference tags, which the store derives and no
			// gatherer writes, are written for its type now (FinishTypeNames' WriteReferenceTagsOfChanged).
			ReferenceTagRecords.insert(owner);
		}
		return bound;
	}

	// The tables whose row type's name resolves now (SPendingTypeTags::RowTypes) get it; one bound through a former type name
	// is read through a redirect, as a decode with the type registered flags it.
	void BindRowTypes ()
	{
		std::vector<std::pair<uint64, reflect::STypeLookup>> bound;
		for (const auto& [id64, name] : T.Pending->RowTypes)
		{
			if (const reflect::STypeLookup found = reflect::CTypeRegistry::Get().Find(name);
				IsBoundRecordType(found.Type))
			{
				bound.emplace_back(id64, found);
			}
		}
		std::sort(bound.begin(), bound.end(), [] (const auto& A, const auto& B) { return A.first < B.first; });
		for (const auto& [id64, found] : bound)
		{
			EditPending().RowTypes.erase(id64);
			const uint32 row = FindRecordValueById64(T, id64);
			if (row == InvalidRow || (row & SubEntryBit) != 0u)
			{
				continue;
			}
			Touch(row, true);
			T.Assets.RowType.Set(row, found.Type, Epoch);
			T.Assets.Flags.SetIfChanged(
				row,
				T.Assets.Flags[row]
					| (found.bThroughRedirect ? ERecordFlags::LoadedThroughRedirect : ERecordFlags::None),
				Epoch);
			T.Assets.ChangedRevision.SetIfChanged(row, Revision, Epoch);
		}
	}

	/**
	 * The expected types of a record's declared edges that hold none, from the reference fields their field paths name in
	 * the record's type or their row's row type (FindReferenceTarget, what the gatherer set): a record decoded while its
	 * type was missing lost them (a snapshot or journal stores them by type name, and the edge cannot hold a name it cannot
	 * resolve), and binding the record brings them back without an Analyze.
	 */
	void RestoreExpectedTypes (uint32 Row)
	{
		bool bChanged = false;
		ForEachLiveEdge(T, Row, [&] (uint32 EdgeRef)
		{
			const SEdgeRow& edge = GetEdgeRow(T, EdgeRef);
			if (edge.ExpectedType != reflect::InvalidTypeId || edge.FieldPath == InvalidRow
				|| !HasAnyFlags(edge.Flags, EDepFlags::Declared))
			{
				return;
			}
			const bool bRow = edge.FromSub != 0u && edge.FromSub <= T.Assets.NumSubs[Row];
			const reflect::TypeId source =
				bRow ? T.SubEntries.Type[T.Assets.FirstSub[Row] + edge.FromSub - 1u] : T.Assets.Type[Row];
			const FStringView rowKey =
				bRow ? T.Names.Get(T.SubEntries.Key[T.Assets.FirstSub[Row] + edge.FromSub - 1u]) : FStringView();
			const reflect::TypeId expected = FindReferenceTarget(source, T.Names.Get(edge.FieldPath), bRow, rowKey);
			if (expected == reflect::InvalidTypeId)
			{
				return;
			}
			SEdgeRow updated = edge;
			updated.ExpectedType = expected;
			if ((EdgeRef & OverflowEdgeBit) != 0u)
			{
				T.Graph.OverflowEdges.Set(EdgeRef & ~OverflowEdgeBit, updated, Epoch);
			}
			else
			{
				T.Graph.BaseEdges.Set(EdgeRef, updated, Epoch);
			}
			bChanged = true;
		});
		if (bChanged)
		{
			W.EdgeDeclHashes.erase(Row);   // its edges are no longer exactly what its last declarations made
			EdgesChanged.insert(Row);
		}
	}

	/**
	 * What a type commit (RefreshTypeTables) owes the derived state when BindPending moved records to their types: the
	 * primary names that changed re-resolve their name targets and NAME001, and the records whose targets changed
	 * recompute their Registry problems, row references and problem counts (Finish's later steps, for these records); and the
	 * references that lead to nothing are judged by the types of now (MarkMissingReferencesDirty).
	 */
	void FinishTypeNames ()
	{
		if (TouchedPrimaryKeys.empty() && DirtyRecords.empty() && !AreMissingReferencesOfOldTypes())
		{
			return;
		}
		FinishDerivedState(false);
	}

	// Marks the tables of Types bound or not (§6.7 ReleaseTypes), without a revision.
	void SetTypeTablesBound (std::span<const reflect::TypeId> Types, bool bBound)
	{
		for (const reflect::TypeId type : Types)
		{
			if (type < T.Types.size() && T.Types[type].Type == type)
			{
				T.Types[type].bBound = bBound;
			}
		}
	}

private:
	// The pool items a table's live rows hold (its MultiValue lists and STRINGS entries), garbage once it is dropped.
	static uint32 CountTableGarbage (const CTypeTable& Table) noexcept
	{
		uint32 items = 0u;
		for (uint32 row = 0u; row < Table.Records.Size(); ++row)
		{
			if (Table.Dead.Test(row))
			{
				continue;
			}
			for (uint32 key = 0u; key < Table.Keys.size(); ++key)
			{
				if (Table.Columns[key].PresentBits.Test(row))
				{
					items += CountPoolItems(Table.Keys[key], Table.Columns[key], row);
				}
			}
		}
		return items;
	}

	// The records flagged StaleTags and touched (a Modified in the change ring); their files appended to OutFiles.
	void FlagStale (const std::unordered_set<uint32>& Owners, std::vector<FString>& OutFiles)
	{
		std::vector<uint32> rows(Owners.begin(), Owners.end());
		std::sort(rows.begin(), rows.end());
		for (const uint32 row : rows)
		{
			Touch(row, true);
			// Stale for its own sake now: a pending sub-entry binding later must not take this StaleTags away.
			const uint64 id64 = T.Assets.AssetId64[row];
			SetPendingAdded(id64, GetPendingAddedFlags(T.Pending.get(), id64) & ~ERecordFlags::StaleTags);
			T.Assets.Flags.SetIfChanged(row, T.Assets.Flags[row] | ERecordFlags::StaleTags, Epoch);
			T.Assets.ChangedRevision.SetIfChanged(row, Revision, Epoch);
			OutFiles.push_back(FString(T.Paths.Get(T.Files.Path[T.Assets.File[row]])));
		}
	}

	CRegistryStore& Store;
	SRegistryTables& T;
	SWriterState& W;
	const uint64 Epoch;
	const uint64 Revision;
	SPendingTypeTags* PendingDraft = nullptr;   // EditPending's copy, owned by T.Pending

	std::unordered_map<uint32, STouch> Touched;
	std::unordered_set<uint32> DirtyRecords;
	std::unordered_set<uint32> RecordsWithViolations;
	std::unordered_set<uint32> DirtySubjects;
	std::unordered_set<uint32> TargetsToResolve;
	std::unordered_set<uint64> TouchedGuids;
	std::unordered_set<uint64> TouchedAliasGuids;    // HashGuid of the ids whose alias index entries came or went (TouchAlias)
	std::map<SAssetId, uint64> AliasSubsBefore;      // an id with a SubId whose alias index entry came or went -> the SubId it led to before (TouchAlias)
	std::unordered_set<uint64> TouchedPrimaryKeys;   // HashPrimaryKey of every primary name whose directory entries or rows changed
	std::unordered_set<uint32> RowRefsDirty;         // ASSETS rows whose row references UpdateRowReferrersOfChanged collects again
	// DATA007 against what changed since (MarkStaleValidations): the delta's SRegistryDelta::ValidatedAtRevision, the
	// records it brings (upserted, or given their computed tags), the records whose references resolved anew or name a row or
	// sub-asset where one came or went, the targets this commit made, and the records it added, re-rowed or re-named.
	uint64 ValidatedAtRevision = 0u;
	std::vector<uint32> ValidatedRecords;
	std::shared_ptr<const CRegistryView> ValidatedIn;   // SRegistryDelta::ValidatedIn
	std::unordered_set<uint32> RevalidateCandidates;
	std::unordered_set<uint64> LostReferences;   // (source row << 32) | FromSub of references whose target went or moved
	std::unordered_set<uint32> NewTargets;
	std::unordered_set<uint32> PresenceChanged;
	// The records of which a sub-entry came or went, or whose labels began or ceased to be pending (true):
	// TouchReferrersOfChangedEntries.
	std::unordered_map<uint32, bool> EntriesChanged;
	// The text forms' reference tags (WriteReferenceTags): the records to write them for, and each source type's key
	// by its field path without a row head (-1: none).
	std::unordered_set<uint32> ReferenceTagRecords;
	std::unordered_map<reflect::TypeId, TStringMap<int32>> ReferenceTagKeys;
	bool bLedgerChanged = false;               // a delta's IdLedgers changed W.LedgerByRoot (SyncLedger)
	std::unordered_set<uint32> EdgesChanged;   // records whose edges this commit rewrote, or whose targets resolved anew
	std::unordered_set<uint32> HardSeeds;      // of those, the ones RecomputeRegistryProblems found with resolved hard edges (REF004)
	// DATA005: source type -> the field path without its row head (StripRowHead) -> AllowedTypes.
	std::unordered_map<reflect::TypeId, TStringMap<std::vector<reflect::TypeId>>> AllowedTypesCache;
	bool bHardGraphChanged = false;   // a hard edge was written, dropped or resolved anew (REF009's closures)
	std::vector<SWriterState::SRowReference> RowReferenceScratch;
	std::vector<std::vector<const STagValue*>> TagValueScratch;                 // WriteTags' per-key lists
	std::unordered_map<reflect::TypeId, std::vector<uint8>> ComputedKeyMasks;   // GetComputedKeys
	std::vector<uint64> MultiItemScratch;                                       // WriteTags' MultiValue items
	FStringSetIgnoreCase TouchedRecordPaths;
	// REF001's candidates (MarkMissingReferencesDirty): the keys of the files and HashGuid of the tombstones that this commit changed,
	// how often it did so to a file of each name (HashFileName) and with each content (GetContentBits), and NoteModelsOfImage's.
	std::unordered_set<uint64> CandidateKeys;
	std::unordered_map<uint64, uint32> CandidateNames;
	std::unordered_map<uint64, uint32> CandidateContents;
	std::unordered_set<uint32> CandidateModels;
	std::unordered_set<uint64> CandidateGuids;
	TStringMap<std::vector<SDiagnostic>> PendingViolations;
	std::vector<uint8> DirtyIntervals;

public:
	// SRegistryCommitStats::CompanionClassChanges (UpdateCompanionClass collects them).
	std::vector<FString> CompanionClassChanges;
	// The PATHS ids of the companions' FILES rows this commit added, removed or gave another stat (NoteCompanionFile).
	std::vector<uint32> CompanionFileChanges;
	// SRegistryCommitStats::TargetsResolved, RowReferenceRecords, RecordsChecked and ReferencesCompared.
	uint32 TargetsResolved = 0u;
	uint32 RowReferenceRecords = 0u;
	uint32 RecordsChecked = 0u;
	uint32 ReferencesCompared = 0u;
	// SRegistryCommitStats::RevalidateFiles (MarkStaleValidations).
	std::vector<FString> RevalidateFiles;
};


// ---------------- CRegistryStore ----------------

CRegistryStore::CRegistryStore ()
	: Writer(std::make_unique<SWriterState>())
{
	InitTables();
	Publish();
}

CRegistryStore::~CRegistryStore () = default;

// The tables of an empty store: no mounts, importers or type tables (a type's table is made with its first record).
void CRegistryStore::InitTables ()
{
	SRegistryTables& tables = LiveView.Tables;
	tables.Mounts = std::make_shared<const std::vector<SMountRow>>();
	tables.Importers = std::make_shared<const std::vector<FString>>();
}

// Back to an empty store before anything was published from it (a bulk adoption that stopped part way).
void CRegistryStore::ResetToEmpty ()
{
	LiveView.Tables = SRegistryTables {};
	InitTables();
	*Writer = SWriterState {};
}

void CRegistryStore::CheckOwnerThread ()
{
	const uint64 thread = platform::GetCurrentThreadId();
	if (OwnerThread == 0u)
	{
		OwnerThread = thread;
	}
	frt_assert(OwnerThread == thread);
}

void CRegistryStore::ReleaseOwner () noexcept
{
	frt_assert(OwnerThread == 0u || OwnerThread == platform::GetCurrentThreadId());
	OwnerThread = 0u;
}

void CRegistryStore::Publish ()
{
	Published.store(std::make_shared<const CRegistryView>(LiveView), std::memory_order_release);
	++Epoch;   // every page the published view holds is frozen now
}

const CRegistryView& CRegistryStore::Live () const noexcept
{
	return LiveView;
}

std::shared_ptr<const CRegistryView> CRegistryStore::Acquire () const noexcept
{
	return Published.load(std::memory_order_acquire);
}

uint64 CRegistryStore::GetRevision () const noexcept
{
	return LiveView.Tables.Revision;
}

void CRegistryStore::Commit (SRegistryDelta&& Delta)
{
	CheckOwnerThread();
	const uint64 start = platform::ReadTimestamp();
	SRegistryTables& tables = LiveView.Tables;
	tables.Revision += 1u;

	CWriter writer(*this, tables.Revision);
	writer.Apply(Delta);
	std::vector<SRingEntry> changes = writer.TakeChanges();

	LastStats = SRegistryCommitStats {};
	LastStats.RecordsChanged = static_cast<uint32>(changes.size());
	LastStats.CompanionClassChanges = std::move(writer.CompanionClassChanges);
	LastStats.TargetsResolved = writer.TargetsResolved;
	LastStats.RowReferenceRecords = writer.RowReferenceRecords;
	LastStats.RecordsChecked = writer.RecordsChecked;
	LastStats.ReferencesCompared = writer.ReferencesCompared;
#if FRT_WITH_DEV_TOOLS
	LastStats.CandidateWalks = Writer->CandidateLists.TakeWalks();
#endif
	LastStats.RevalidateFiles = std::move(writer.RevalidateFiles);
	SWriterState& state = *Writer;
	for (const SRingEntry& change : changes)
	{
		if (state.Ring.size() < ChangeRingCapacity)
		{
			if (state.Ring.size() == state.Ring.capacity())
			{
				// Doubling from 1024 ends at exactly ChangeRingCapacity (a power of two), never past it.
				state.Ring.reserve(
					(std::min)((std::max)(state.Ring.capacity() * 2u, size_t(1024u)), size_t(ChangeRingCapacity)));
			}
			state.Ring.push_back(change);
		}
		else
		{
			state.DroppedUpTo = (std::max)(state.DroppedUpTo, state.Ring[state.RingHead].Revision);
			state.Ring[state.RingHead] = change;
			state.RingHead = (state.RingHead + 1u) % ChangeRingCapacity;
		}
	}
	// The companions' FILES rows, each path once (in PATHS id order: within one commit no order is a change's), into their
	// own history, so ForEachCompanionChangeSince lists them and no record change is pushed out for them.
	std::vector<uint32>& companions = writer.CompanionFileChanges;
	std::sort(companions.begin(), companions.end());
	companions.erase(std::unique(companions.begin(), companions.end()), companions.end());
	for (const uint32 path : companions)
	{
		const SCompanionChange change { tables.Revision, path };
		if (state.CompanionRing.size() < ChangeRingCapacity)
		{
			if (state.CompanionRing.size() == state.CompanionRing.capacity())
			{
				state.CompanionRing.reserve((std::min)(
					(std::max)(state.CompanionRing.capacity() * 2u, size_t(1024u)), size_t(ChangeRingCapacity)));
			}
			state.CompanionRing.push_back(change);
		}
		else
		{
			state.CompanionDroppedUpTo =
				(std::max)(state.CompanionDroppedUpTo, state.CompanionRing[state.CompanionRingHead].Revision);
			state.CompanionRing[state.CompanionRingHead] = change;
			state.CompanionRingHead = (state.CompanionRingHead + 1u) % ChangeRingCapacity;
		}
	}

	Publish();   // never a compaction here: NeedsCompaction / Compact, at the owner's idle time
	LastStats.Milliseconds = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
}

// ---------------- Types (M5) ----------------

SStoreTypeRefresh CRegistryStore::RefreshAllTypeTables ()
{
	return RefreshTypes({}, true);
}

SStoreTypeRefresh CRegistryStore::RefreshTypeTables (std::span<const reflect::TypeId> Types)
{
	return RefreshTypes(Types, false);
}

SStoreTypeRefresh CRegistryStore::RefreshTypes (std::span<const reflect::TypeId> Types, bool bAll)
{
	CheckOwnerThread();
	SStoreTypeRefresh result;
	SRegistryTables& tables = LiveView.Tables;
	bool bBindable = false;
	bool bOldReferences = false;
	std::vector<reflect::TypeId> renamed;
	std::vector<uint32> realiased;
	{
		const CWriter probe(*this, tables.Revision);
		result.Dropped = probe.FindChangedTypeTables(Types, bAll);
		bBindable = probe.HasResolvablePending();   // pending entries whose names are still unknown change nothing
		renamed = probe.FindRenamedTypeTables();    // every table: a rename alone changes no TagSchemaHash
		realiased = probe.FindRealiasedRecords();   // every record: neither does another primary alias
		bOldReferences = probe.AreMissingReferencesOfOldTypes();
	}
	if (result.Dropped.empty() && !bBindable && renamed.empty() && realiased.empty() && !bOldReferences)
	{
		return result;
	}
	tables.Revision += 1u;
	CWriter writer(*this, tables.Revision);
	writer.MarkRenamedTypes(renamed);
	writer.RefileRecords(realiased);
	writer.DropTypeTables(result.Dropped, result.StaleFiles);
	result.Bound = writer.BindPending(result.StaleFiles);
	writer.FinishTypeNames();
	FinishTypeCommit(writer);
	return result;
}

std::vector<FString> CRegistryStore::MarkTypesStale (std::span<const reflect::TypeId> Types)
{
	CheckOwnerThread();
	std::vector<FString> files;
	if (Types.empty())
	{
		return files;
	}
	SRegistryTables& tables = LiveView.Tables;
	tables.Revision += 1u;
	CWriter writer(*this, tables.Revision);
	writer.MarkTypesStale(Types, files);
	FinishTypeCommit(writer);
	return files;
}

void CRegistryStore::CompleteInitialScan ()
{
	CheckOwnerThread();
	if (bInitialScanComplete)
	{
		return;
	}
	bInitialScanComplete = true;
	SRegistryTables& tables = LiveView.Tables;
	CWriter writer(*this, tables.Revision + 1u);
	if (writer.ReportHeldReferences())
	{
		tables.Revision += 1u;
		FinishTypeCommit(writer);
	}
}

void CRegistryStore::SetTypeTablesBound (std::span<const reflect::TypeId> Types, bool bBound)
{
	CheckOwnerThread();
	CWriter writer(*this, LiveView.Tables.Revision);
	writer.SetTypeTablesBound(Types, bBound);
}

bool CRegistryStore::IsTypeTableBound (reflect::TypeId Type) const noexcept
{
	const CTypeTable* table = FindTypeTable(LiveView.Tables, Type);
	return table != nullptr && table->bBound;
}

uint32 CRegistryStore::GetTypeTableDrops (reflect::TypeId Type) const noexcept
{
	const auto it = Writer->TypeTableDrops.find(Type);
	return it != Writer->TypeTableDrops.end() ? it->second : 0u;
}

uint32 CRegistryStore::GetPendingCount () const noexcept
{
	const SRegistryTables& tables = LiveView.Tables;
	return tables.Pending != nullptr ? static_cast<uint32>(tables.Pending->Entries.size()) : 0u;
}

// The commit of a type operation, or of CompleteInitialScan: its record changes into the change ring, then one publish (as Commit
// does).
void CRegistryStore::FinishTypeCommit (CWriter& TypeWriter)
{
	LastStats = SRegistryCommitStats {};
	const std::vector<SRingEntry> changes = TypeWriter.TakeChanges();
	LastStats.RecordsChanged = static_cast<uint32>(changes.size());
	LastStats.TargetsResolved = TypeWriter.TargetsResolved;
	LastStats.RowReferenceRecords = TypeWriter.RowReferenceRecords;
	LastStats.RecordsChecked = TypeWriter.RecordsChecked;
#if FRT_WITH_DEV_TOOLS
	LastStats.CandidateWalks = Writer->CandidateLists.TakeWalks();
#endif
	SWriterState& state = *Writer;
	for (const SRingEntry& change : changes)
	{
		if (state.Ring.size() < ChangeRingCapacity)
		{
			state.Ring.push_back(change);
		}
		else
		{
			state.DroppedUpTo = (std::max)(state.DroppedUpTo, state.Ring[state.RingHead].Revision);
			state.Ring[state.RingHead] = change;
			state.RingHead = (state.RingHead + 1u) % ChangeRingCapacity;
		}
	}
	Publish();
}

bool CRegistryStore::ForEachChangeSince (uint64 Revision, TFunctionRef<void(const SRecordChange&)> Visit) const
{
	const SWriterState& state = *Writer;
	if (Revision < state.DroppedUpTo)
	{
		return false;
	}
	const uint32 count = static_cast<uint32>(state.Ring.size());
	SRecordChange change;
	for (uint32 i = 0u; i < count; ++i)
	{
		const SRingEntry& entry = state.Ring[(state.RingHead + i) % count];
		if (entry.Revision > Revision)
		{
			change.Revision = entry.Revision;
			change.Kind = entry.Kind;
			change.Id = SAssetId { entry.Guid, 0u };
			change.MountPath = FString(LiveView.Tables.Paths.Get(entry.Path));
			Visit(change);
		}
	}
	return true;
}

bool CRegistryStore::ForEachCompanionChangeSince (
	uint64 Revision,
	TFunctionRef<void(FStringView MountPath)> Visit) const
{
	const SWriterState& state = *Writer;
	if (Revision < state.CompanionDroppedUpTo)
	{
		return false;
	}
	// The history holds revisions in order from its head: the entries after Revision are its newest, found from the end,
	// so this costs the window's entries, not the history's.
	const uint32 count = static_cast<uint32>(state.CompanionRing.size());
	uint32 first = count;
	while (first > 0u && state.CompanionRing[(state.CompanionRingHead + first - 1u) % count].Revision > Revision)
	{
		--first;
	}
	for (uint32 i = first; i < count; ++i)
	{
		Visit(LiveView.Tables.Paths.Get(state.CompanionRing[(state.CompanionRingHead + i) % count].Path));
	}
	return true;
}


namespace
{
// Approximate heap bytes of the writer's std containers (MSVC's layouts: a hash map's nodes carry two
// links and its bucket table two pointers per bucket; a tree node three links and two flags; every block
// some 16 bytes of allocator overhead), FString keys' own blocks included.
constexpr uint64 BlockOverhead = 16u;

uint64 GetHeapBytes (const FString& Text) noexcept
{
	return Text.IsHeapAllocated() ? Text.GetCapacity() + 1u + BlockOverhead : 0u;
}

template <typename TMap>
uint64 GetTreeMapBytes (const TMap& Map)
{
	uint64 bytes = 0u;
	for (const auto& entry : Map)
	{
		bytes += 3u * sizeof(void*) + 2u + sizeof(entry) + BlockOverhead + GetHeapBytes(entry.first);
	}
	return bytes;
}

uint64 GetListsBytes (const std::vector<std::vector<uint32>>& Lists)
{
	uint64 bytes = Lists.capacity() * sizeof(std::vector<uint32>);
	for (const std::vector<uint32>& list : Lists)
	{
		bytes += list.capacity() == 0u ? 0u : list.capacity() * sizeof(uint32) + BlockOverhead;
	}
	return bytes;
}
}


SRegistryMemoryStats CRegistryStore::GetMemoryStats () const
{
	SRegistryMemoryStats stats = ComputeMemoryStats(LiveView.Tables);
	const SWriterState& state = *Writer;
	stats.Writer = GetListsBytes(state.FolderChildren) + GetListsBytes(state.FolderFiles)
		+ state.FileSlot.capacity() * sizeof(uint32) + state.PathTargetCandidates.GetResidentBytes()
		+ state.GuidTargets.GetResidentBytes() + state.CompanionRefs.capacity() * sizeof(SCompanionRef)
		+ state.CompanionRefsByFold.GetResidentBytes() + state.CompanionPathIds.GetResidentBytes()
		+ GetTreeMapBytes(state.SubjectsByText) + state.NameTargetsByKey.GetResidentBytes()
		+ state.EdgeDeclHashes.size() * 40u + state.EdgeHashScratch.capacity();   // a node and a bucket each
	for (const auto& [row, references] : state.RowReferences)
	{
		stats.Writer += 48u + references.capacity() * sizeof(SWriterState::SRowReference);   // a node, a bucket, the list
	}
	stats.ChangeRing =
		state.Ring.capacity() * sizeof(SRingEntry) + state.CompanionRing.capacity() * sizeof(SCompanionChange);
	stats.Total += stats.Writer + stats.ChangeRing;
	return stats;
}

void CRegistryStore::AdoptImage (SRegistryImage&& Image, uint64 Revision, jobs::CWorkerPool* Pool)
{
	CheckOwnerThread();
	const uint64 start = platform::ReadTimestamp();
	// The image's stamps (decision 9), for the tables and pending types its adoption makes; gone when it returns.
	CollectAdoptedStamps(Image);
	struct SForgetAdoptedStamps
	{
		SWriterState& State;
		~SForgetAdoptedStamps ()
		{
			State.AdoptedStamps.clear();
			State.AdoptedPendingStamps.clear();
		}
	} forget { *Writer };
	if (IsEmpty())
	{
		bool bAdopted = false;
		{
			CWriter writer(*this, Revision);
			bAdopted = writer.AdoptIntoFreshStore(Image, Pool);
		}
		SRegistryTables& tables = LiveView.Tables;
		if (bAdopted)
		{
			tables.Revision = Revision;
			Writer->TargetsAskedFrom = Revision;
			LastStats = SRegistryCommitStats {};
			LastStats.RecordsChanged = tables.LiveRecords;
			LastStats.bCompactedGraph = true;
			Writer->DroppedUpTo = (std::max)(Writer->DroppedUpTo, Revision);   // readers refresh everything
			Writer->CompanionDroppedUpTo = (std::max)(Writer->CompanionDroppedUpTo, Revision);
			Publish();
			LastStats.Milliseconds = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
			return;
		}
		ResetToEmpty();                // the image holds an item the bulk path does not take: the replay applies and reports it
		CollectAdoptedStamps(Image);   // ResetToEmpty cleared the writer state
	}
	SRegistryTables& tables = LiveView.Tables;
	// A store that held tables already: they keep their pairs and take the image's for the configurations they lack.
	for (const auto& [type, stamps] : Writer->AdoptedStamps)
	{
		if (type < tables.Types.size() && tables.Types[type].Type == type)
		{
			tables.Types[type].Stamps.MergeAbsent(stamps);
		}
	}
	SRegistryDelta delta = MakeImageDelta(std::move(Image));
	tables.Revision = Revision;
	Writer->TargetsAskedFrom = Revision;
	const bool bReplayed = true;
	tables.Indices.FilesByPath.Reserve(tables.LiveFiles + static_cast<uint32>(delta.FileUpserts.size()), Epoch);
	tables.Indices.FilesByPortablePath.Reserve(tables.LiveFiles + static_cast<uint32>(delta.FileUpserts.size()), Epoch);
	tables.Indices.RecordsByPortablePath.Reserve(
		tables.LiveRecords + static_cast<uint32>(delta.RecordUpserts.size()), Epoch);
	tables.Indices.RecordsByGuid.Reserve(tables.LiveRecords + static_cast<uint32>(delta.RecordUpserts.size()), Epoch);

	CWriter writer(*this, Revision);
	writer.Apply(delta);
	LastStats = SRegistryCommitStats {};
	LastStats.bReplayedImage = bReplayed;
	LastStats.RecordsChanged = static_cast<uint32>(writer.TakeChanges().size());
	Writer->DroppedUpTo = (std::max)(Writer->DroppedUpTo, Revision);   // readers refresh everything
	Writer->CompanionDroppedUpTo = (std::max)(Writer->CompanionDroppedUpTo, Revision);

	CompactGraphTables();
	LastStats.bCompactedGraph = true;
	Publish();
	LastStats.Milliseconds = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
}

/**
 * The image's (configuration id, CodeStamp) pairs (SImageTypeSchema::Stamps, decision 9), resolved as MakeImageDelta
 * resolves its names (ResolveImageTypes): per type this process has, for the tables the adoption makes; per name it
 * lacks (with the TagSchemaHash), for the pending types. Two images' tables of one type merge (the first pair per
 * configuration wins; the running configuration's is set from the type when its table is made anyway).
 */
void CRegistryStore::CollectAdoptedStamps (const SRegistryImage& Image)
{
	SWriterState& state = *Writer;
	state.AdoptedStamps.clear();
	state.AdoptedPendingStamps.clear();
	const size_t count = (std::min)(Image.TypeSchemas.size(), Image.TypeNames.size());
	if (std::none_of(
		Image.TypeSchemas.begin(), Image.TypeSchemas.begin() + static_cast<ptrdiff_t>(count),
		[] (const SImageTypeSchema& Schema) { return !Schema.Stamps.IsEmpty(); }))
	{
		return;   // no type with functions: nothing to resolve
	}
	const SImageTypes resolved = ResolveImageTypes(Image);
	for (size_t t = 0u; t < count; ++t)
	{
		const SImageTypeSchema& schema = Image.TypeSchemas[t];
		if (schema.Stamps.IsEmpty())
		{
			continue;
		}
		if (t < resolved.Reflected.size() && resolved.Reflected[t] >= 0)
		{
			state.AdoptedStamps[static_cast<reflect::TypeId>(resolved.Reflected[t])].MergeAbsent(schema.Stamps);
		}
		else if (schema.bPending)
		{
			state.AdoptedPendingStamps.emplace_back(
				SPendingType { Image.TypeNames[t], schema.TagSchemaHash, nullptr }, schema.Stamps);
		}
	}
}

// Nothing committed or adopted yet (only the type tables' key names in NAMES).
bool CRegistryStore::IsEmpty () const noexcept
{
	const SRegistryTables& tables = LiveView.Tables;
	return tables.Mounts->empty() && tables.Folders.Mount.Size() == 0u && tables.Files.Folder.Size() == 0u
		&& tables.Assets.File.Size() == 0u && tables.Graph.Targets.Size() == 0u && tables.Problems.Subject.Size() == 0u
		&& tables.RuleFiles.Mount.Size() == 0u && tables.SubEntries.Owner.Size() == 0u && tables.Revision == 0u;
}

bool CRegistryStore::GraphNeedsCompaction () const noexcept
{
	const SGraphTables& graph = LiveView.Tables.Graph;
	return graph.GarbageEdges >= 65536u && graph.GarbageEdges >= graph.LiveEdges / 4u;
}

bool CRegistryStore::RecordTablesNeedCompaction () const noexcept
{
	const SRegistryTables& tables = LiveView.Tables;
	uint64 rows = tables.SubEntries.Owner.Size();
	uint64 deadRows = rows - tables.LiveSubEntries;
	uint64 poolItems = static_cast<uint64>(tables.Labels.Size()) + tables.Companions.Size() + tables.Strings.Size();
	for (const CTypeTable& table : tables.Types)
	{
		rows += table.Records.Size();
		deadRows += table.Records.Size() - table.LiveRows;
		for (const STagColumn& column : table.Columns)
		{
			poolItems += column.Multi.Size();
		}
	}
	// Identity state (M4): dead METAS and TOMBSTONES rows, replaced alias and former-path lists, replaced copies' bytes.
	rows += tables.MetaCopies.Guid.Size() + tables.Tombstones.Guid.Size();
	deadRows += (tables.MetaCopies.Guid.Size() - tables.LiveMetaCopies)
		+ (tables.Tombstones.Guid.Size() - tables.LiveTombstones);
	poolItems += static_cast<uint64>(tables.AliasEntries.Size()) + tables.FormerPaths.Size()
		+ tables.Redirects.Aliases.Size() + tables.FormerNames.Size() + tables.Bundles.Size();
	const uint64 garbage = tables.GarbagePoolItems;
	return (deadRows >= 4096u && deadRows * 4u >= rows) || (garbage >= 16384u && garbage * 4u >= poolItems)
		|| (tables.GarbageMetaBytes >= MetaBytesGarbageThreshold
			&& tables.GarbageMetaBytes * 4u >= tables.MetaRawBytes);
}

bool CRegistryStore::NeedsCompaction () const noexcept
{
	return GraphNeedsCompaction() || RecordTablesNeedCompaction();
}

void CRegistryStore::Compact ()
{
	CheckOwnerThread();
	const bool bGraph = GraphNeedsCompaction();
	const bool bTables = RecordTablesNeedCompaction();
	if (bGraph || bTables)
	{
		RunCompaction(bGraph, bTables);
	}
}

void CRegistryStore::CompactGraph ()
{
	CheckOwnerThread();
	RunCompaction(true, false);
}

void CRegistryStore::CompactTables ()
{
	CheckOwnerThread();
	RunCompaction(false, true);
}

void CRegistryStore::RunCompaction (bool bGraph, bool bTables)
{
	const uint64 start = platform::ReadTimestamp();
	LastStats = SRegistryCommitStats {};
	if (bTables)
	{
		LiveView.Tables.Revision += 1u;   // sub-entry and type-table rows are renumbered
		CompactRecordTables();
		CWriter(*this, LiveView.Tables.Revision).RebindLedgerAfterCompaction();
		LastStats.bCompactedTables = true;
	}
	if (bGraph)
	{
		CompactGraphTables();
		LastStats.bCompactedGraph = true;
	}
	Publish();
	LastStats.Milliseconds = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
}

/**
 * Rebuilds SUBENTRY, the type tables, the label, companion, Multi and STRINGS pools and the AssetId64 index
 * from the live rows, then remaps FirstSub and TypeRow; and the identity state (M4): ALIASES, FORMERPATHS, the former
 * names, the bundle members and REDIRECTS with the alias index (Redirect remapped), METAS with its bytes and TOMBSTONES,
 * each with its GUID index. New columns are built (as CompactGraphTables does), so views that hold the old ones keep
 * them; Names and Paths stay (NAMES is interned, PATHS ids are stable).
 */
void CRegistryStore::CompactRecordTables ()
{
	SRegistryTables& tables = LiveView.Tables;
	SAssetsTable& assets = tables.Assets;
	const uint64 epoch = Epoch;
	const uint32 assetRows = assets.File.Size();

	// SUBENTRY: each live record's sub-entries in declared order, records by row.
	const SSubEntryTable& oldSubs = tables.SubEntries;
	SSubEntryTable subs;
	std::vector<uint32> subMap(oldSubs.Owner.Size(), InvalidRow);
	for (uint32 row = 0u; row < assetRows; ++row)
	{
		const uint32 count = assets.File[row] != InvalidRow ? assets.NumSubs[row] : 0u;
		const uint32 first = subs.Owner.Size();
		for (uint32 i = 0u; i < count; ++i)
		{
			const uint32 old = assets.FirstSub[row] + i;
			subMap[old] = subs.Owner.Append(row, epoch);
			subs.SubId.Append(oldSubs.SubId[old], epoch);
			subs.Key.Append(oldSubs.Key[old], epoch);
			subs.Type.Append(oldSubs.Type[old], epoch);
			subs.Flags.Append(oldSubs.Flags[old], epoch);
			subs.TypeRow.Append(oldSubs.TypeRow[old], epoch);   // remapped below
			subs.AssetId64.Append(oldSubs.AssetId64[old], epoch);
			subs.LabelRank.Append(oldSubs.LabelRank[old], epoch);
		}
		assets.FirstSub.SetIfChanged(row, count > 0u ? first : 0u, epoch);
	}

	// Type tables without dead rows; STRINGS rebuilt from the values that remain.
	CTextPool strings;
	std::vector<CTypeTable> types;
	types.reserve(tables.Types.size());
	std::vector<std::vector<uint32>> rowMaps(tables.Types.size());
	for (uint32 type = 0u; type < tables.Types.size(); ++type)
	{
		const CTypeTable& old = tables.Types[type];
		CTypeTable table;
		table.Type = old.Type;
		table.TagSchemaHash = old.TagSchemaHash;
		table.Stamps = old.Stamps;
		table.bBound = old.bBound;
		table.Keys = old.Keys;
		table.Columns.resize(old.Columns.size());
		std::vector<uint32>& rowMap = rowMaps[type];
		rowMap.assign(old.Records.Size(), InvalidRow);
		for (uint32 oldRow = 0u; oldRow < old.Records.Size(); ++oldRow)
		{
			const uint32 record = old.Records[oldRow];
			const bool bSub = (record & SubEntryBit) != 0u;
			if (old.Dead.Test(oldRow) || (bSub && subMap[record & ~SubEntryBit] == InvalidRow))
			{
				continue;
			}
			const uint32 row =
				table.Records.Append(bSub ? (SubEntryBit | subMap[record & ~SubEntryBit]) : record, epoch);
			rowMap[oldRow] = row;
			table.Dead.Grow(row + 1u, epoch);
			for (uint32 key = 0u; key < old.Columns.size(); ++key)
			{
				const STagColumn& from = old.Columns[key];
				STagColumn& to = table.Columns[key];
				const STagKeyDesc& desc = old.Keys[key];
				to.Values.Grow(row + 1u, epoch);
				to.PresentBits.Grow(row + 1u, epoch);
				if (HasAnyFlags(desc.Flags, ETagFlags::MultiValue))
				{
					to.MultiRanges.Grow(row + 1u, epoch);
				}
				if (!from.PresentBits.Test(oldRow))
				{
					continue;
				}
				const auto remap = [&] (uint64 Bits) -> uint64
				{
					return desc.Type == ETagType::String
						? strings.Add(tables.Strings.Get(static_cast<uint32>(Bits)), epoch)
						: Bits;
				};
				to.PresentBits.Set(row, true, epoch);
				if (HasAnyFlags(desc.Flags, ETagFlags::MultiValue))
				{
					const SPoolRange range = from.MultiRanges[oldRow];
					std::vector<uint64> items(range.Count);
					for (uint32 i = 0u; i < range.Count; ++i)
					{
						items[i] = remap(from.Multi[range.Begin + i]);
					}
					to.MultiRanges.Set(
						row, SPoolRange { items.empty() ? 0u : to.Multi.Append(items, epoch), range.Count }, epoch);
					to.Values.Set(row, items.empty() ? 0u : items[0], epoch);
				}
				else
				{
					to.Values.Set(row, remap(from.Values[oldRow]), epoch);
				}
			}
		}
		table.LiveRows = table.Records.Size();
		types.push_back(std::move(table));
	}
	for (uint32 row = 0u; row < assetRows; ++row)
	{
		if (assets.File[row] != InvalidRow && assets.TypeRow[row] != InvalidRow)
		{
			assets.TypeRow.SetIfChanged(row, rowMaps[assets.Type[row]][assets.TypeRow[row]], epoch);
		}
	}
	for (uint32 sub = 0u; sub < subs.Owner.Size(); ++sub)
	{
		subs.TypeRow.Set(sub, rowMaps[subs.Type[sub]][subs.TypeRow[sub]], epoch);
	}

	// Labels and companions: the live records' lists, in row order.
	CPagedPool<uint32> labels;
	CPagedPool<uint32> companions;
	std::vector<uint32> items;
	const auto repack =
		[&] (CPagedColumn<SPoolRange>& Ranges, const CPagedPool<uint32>& From, CPagedPool<uint32>& To, uint32 Row)
	{
		const SPoolRange range = assets.File[Row] != InvalidRow ? Ranges[Row] : SPoolRange {};
		items.resize(range.Count);
		for (uint32 i = 0u; i < range.Count; ++i)
		{
			items[i] = From[range.Begin + i];
		}
		Ranges.SetIfChanged(Row, SPoolRange { items.empty() ? 0u : To.Append(items, epoch), range.Count }, epoch);
	};
	for (uint32 row = 0u; row < assetRows; ++row)
	{
		repack(assets.Labels, tables.Labels, labels, row);
		repack(assets.Companions, tables.Companions, companions, row);
	}

	// The AssetId64 index names SUBENTRY rows: rebuilt.
	CPagedHashIndex byId64;
	byId64.Reserve(tables.LiveRecords + subs.Owner.Size(), epoch);
	for (uint32 row = 0u; row < assetRows; ++row)
	{
		if (assets.File[row] != InvalidRow)
		{
			byId64.Insert(MixRegistryKey(assets.AssetId64[row]), row, epoch);
		}
	}
	// So does the side index of rows whose key is not their RowId.
	CPagedHashIndex underivedRows;
	for (uint32 sub = 0u; sub < subs.Owner.Size(); ++sub)
	{
		byId64.Insert(MixRegistryKey(subs.AssetId64[sub]), SubEntryBit | sub, epoch);
		const FStringView label = tables.Names.Get(subs.Key[sub]);
		if (IsUnderivedRow(label, subs.SubId[sub]))
		{
			underivedRows.Insert(HashRowKey(subs.Owner[sub], MakeRowId(label)), sub, epoch);
		}
	}

	// Identity state (M4): each live record's alias, former-path, former-name and bundle lists (a new REDIRECTS row each, the
	// alias index rebuilt; RecordsByFormerPath and SFormerNameTable name ASSETS rows, which stay), and the live METAS and
	// TOMBSTONES rows with their indices and the live copies' bytes.
	CPagedColumn<SAliasEntry> aliasEntries;
	CPagedPool<uint32> formerPaths;
	CPagedPool<uint32> formerNames;
	CPagedPool<SBundleRow> bundles;
	const auto repackList = [epoch] (SPoolRange Range, const auto& From, auto& To, auto& Scratch) -> SPoolRange
	{
		Scratch.clear();
		for (uint32 i = Range.Begin; i < Range.Begin + Range.Count; ++i)
		{
			Scratch.push_back(From[i]);
		}
		return SPoolRange { Scratch.empty() ? 0u : To.Append(Scratch, epoch), Range.Count };
	};
	std::vector<SBundleRow> bundleItems;
	SRedirectsTable redirects;
	CPagedHashIndex aliasIndex;
	for (uint32 row = 0u; row < assetRows; ++row)
	{
		const uint32 redirect = assets.Redirect[row];
		if (redirect == InvalidRow)
		{
			continue;
		}
		if (assets.File[row] == InvalidRow)
		{
			assets.Redirect.Set(row, InvalidRow, epoch);
			continue;
		}
		const SPoolRange aliases = tables.Redirects.Aliases[redirect];
		const uint32 aliasBegin = aliasEntries.Size();
		for (uint32 i = aliases.Begin; i < aliases.Begin + aliases.Count; ++i)
		{
			const SAliasEntry& entry = tables.AliasEntries[i];
			aliasIndex.Insert(HashAliasKey(entry.Id), aliasEntries.Append(entry, epoch), epoch);
		}
		const uint32 compacted =
			redirects.Aliases.Append(SPoolRange { aliases.Count > 0u ? aliasBegin : 0u, aliases.Count }, epoch);
		redirects.FormerPaths.Append(
			repackList(tables.Redirects.FormerPaths[redirect], tables.FormerPaths, formerPaths, items), epoch);
		redirects.FormerNames.Append(
			repackList(tables.Redirects.FormerNames[redirect], tables.FormerNames, formerNames, items), epoch);
		redirects.Bundles.Append(
			repackList(tables.Redirects.Bundles[redirect], tables.Bundles, bundles, bundleItems), epoch);
		assets.Redirect.SetIfChanged(row, compacted, epoch);
	}
	SMetaCopiesTable metaCopies;
	CPagedHashIndex metaCopiesByGuid;
	metaCopiesByGuid.Reserve(tables.LiveMetaCopies, epoch);
	SMetaRepack metaRepack = RepackMetaCopies(tables);
	for (uint32 row = 0u, live = 0u; row < tables.MetaCopies.Guid.Size(); ++row)
	{
		const SGuid& guid = tables.MetaCopies.Guid[row];
		if (!guid.IsValid())
		{
			continue;
		}
		const uint32 compacted = metaCopies.Guid.Append(guid, epoch);
		metaCopies.Hash.Append(tables.MetaCopies.Hash[row], epoch);
		metaCopies.Bytes.Append(metaRepack.Refs[live++], epoch);
		metaCopies.SourcePath.Append(tables.MetaCopies.SourcePath[row], epoch);
		metaCopiesByGuid.Insert(HashGuid(guid), compacted, epoch);
	}
	STombstonesTable tombstones;
	CPagedHashIndex tombstonesByGuid;
	tombstonesByGuid.Reserve(tables.LiveTombstones, epoch);
	for (uint32 row = 0u; row < tables.Tombstones.Guid.Size(); ++row)
	{
		const SGuid& guid = tables.Tombstones.Guid[row];
		if (!guid.IsValid())
		{
			continue;
		}
		const uint32 compacted = tombstones.Guid.Append(guid, epoch);
		tombstones.LastPath.Append(tables.Tombstones.LastPath[row], epoch);
		tombstones.Hash.Append(tables.Tombstones.Hash[row], epoch);
		tombstones.Identity.Append(tables.Tombstones.Identity[row], epoch);
		tombstones.RemovedFileTime.Append(tables.Tombstones.RemovedFileTime[row], epoch);
		tombstonesByGuid.Insert(HashGuid(guid), compacted, epoch);
	}

	tables.SubEntries = std::move(subs);
	tables.LiveSubEntries = tables.SubEntries.Owner.Size();
	tables.Types = std::move(types);
	tables.Strings = std::move(strings);
	tables.Labels = std::move(labels);
	tables.Companions = std::move(companions);
	tables.Indices.RecordsById64 = std::move(byId64);
	tables.Indices.UnderivedRowsByKey = std::move(underivedRows);
	tables.AliasEntries = std::move(aliasEntries);
	tables.FormerPaths = std::move(formerPaths);
	tables.FormerNames = std::move(formerNames);
	tables.Bundles = std::move(bundles);
	tables.Redirects = std::move(redirects);
	tables.Indices.Aliases = std::move(aliasIndex);
	tables.MetaCopies = std::move(metaCopies);
	tables.MetaBlocks = std::move(metaRepack.Blocks);
	tables.MetaOpenFill = 0u;
	tables.MetaRawBytes = metaRepack.RawBytes;
	tables.Indices.MetaCopiesByGuid = std::move(metaCopiesByGuid);
	tables.Tombstones = std::move(tombstones);
#if FRT_WITH_DEV_TOOLS
	Writer->CandidateLists.Clear();
#endif
	tables.Indices.TombstonesByGuid = std::move(tombstonesByGuid);
	tables.GarbagePoolItems = 0u;
	tables.GarbageMetaBytes = metaRepack.GarbageBytes;
}

/**
 * Rebuilds both CSRs from the live edges: each live record's edges in row order become its BaseEdges slice;
 * the reverse CSR is a counting sort of them by target. Overflow lists and masks start empty again. The
 * columns are built anew, so views that hold the old ones keep them.
 */
void CRegistryStore::CompactGraphTables ()
{
	const SRegistryTables& tables = LiveView.Tables;
	const SAssetsTable& assets = tables.Assets;
	const uint32 assetRows = assets.File.Size();
	std::vector<SEdgeRow> edges;
	edges.reserve(tables.Graph.LiveEdges);
	std::vector<SPoolRange> ranges(assetRows);
	for (uint32 row = 0u; row < assetRows; ++row)
	{
		ranges[row].Begin = static_cast<uint32>(edges.size());
		if (assets.File[row] != InvalidRow)
		{
			ForEachLiveEdge(tables, row, [&] (uint32 EdgeRef) { edges.push_back(GetEdgeRow(tables, EdgeRef)); });
		}
		ranges[row].Count = static_cast<uint32>(edges.size()) - ranges[row].Begin;
	}
	InstallGraphTables(edges, ranges);
}

/**
 * Makes Edges the base CSR (Ranges: each ASSETS row's slice, in row order, empty for removed rows) and builds the
 * reverse CSR by a counting sort over targets; the overflow lists and masks start empty. New columns, so views
 * holding the old ones keep them. Shared by compaction and bulk adoption.
 */
void CRegistryStore::InstallGraphTables (std::span<const SEdgeRow> Edges, std::span<const SPoolRange> Ranges)
{
	SRegistryTables& tables = LiveView.Tables;
	SAssetsTable& assets = tables.Assets;
	SGraphTables& graph = tables.Graph;
	const uint32 assetRows = assets.File.Size();
	const uint32 targetRows = graph.Targets.Size();
	frt_assert(Ranges.size() == assetRows);

	std::vector<uint32> counts(targetRows + 1u, 0u);
	for (const SEdgeRow& edge : Edges)
	{
		++counts[edge.Target + 1u];
	}
	for (uint32 i = 1u; i <= targetRows; ++i)
	{
		counts[i] += counts[i - 1u];
	}
	std::vector<SReverseEdge> reverse(Edges.size());
	std::vector<uint32> cursor(counts.begin(), counts.end() - 1);
	for (uint32 row = 0u; row < assetRows; ++row)
	{
		const SPoolRange range = Ranges[row];
		for (uint32 i = range.Begin; i < range.Begin + range.Count; ++i)
		{
			SReverseEdge& entry = reverse[cursor[Edges[i].Target]++];
			entry.Source = row;
			entry.Edge = i;
		}
	}

	const uint64 epoch = Epoch;
	CPagedBitmap masked;
	masked.Grow(assetRows, epoch);
	for (uint32 row = 0u; row < assetRows; ++row)
	{
		if (assets.File[row] == InvalidRow)
		{
			masked.Set(row, true, epoch);
		}
	}
	std::vector<SPoolRange> baseReverse(targetRows);
	for (uint32 target = 0u; target < targetRows; ++target)
	{
		baseReverse[target] = SPoolRange { counts[target], counts[target + 1u] - counts[target] };
	}
	const std::vector<uint32> reverseHeads(targetRows, InvalidRow);
	const std::vector<SPoolRange> noOverflow(assetRows);

	assets.BaseEdges.Assign(Ranges, epoch);
	assets.BaseEdgesMasked = std::move(masked);
	assets.OverflowEdges.Assign(noOverflow, epoch);
	graph.BaseEdges.Assign(Edges, epoch);
	graph.OverflowEdges.Clear();
	graph.BaseReverse.Assign(baseReverse, epoch);
	graph.BaseReverseEdges.Assign(reverse, epoch);
	graph.OverflowReverseHead.Assign(reverseHeads, epoch);
	graph.OverflowReverseEdges.Clear();
	graph.LiveEdges = static_cast<uint32>(Edges.size());
	graph.GarbageEdges = 0u;
}
}
