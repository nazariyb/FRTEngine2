#include "Assets/Catalog/RegistryCatalog.h"

#include <algorithm>
#include <cstring>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/DevCatalogView.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Functional/MulticastDelegate.h"
#include "Hash/StableHash.h"
#include "Platform/Timestamp.h"
#include "Reflect/TypeRegistry.h"


// CRegistryCatalog (RegistryCatalog.h): the registry's live view read as an ICatalog.
namespace frt::assets
{
namespace
{
[[nodiscard]] double NowSeconds () noexcept
{
	return platform::TimestampToSeconds(platform::ReadTimestamp());
}

// Record flags that change while what the asset loads from does not: its problems, deferred or stale tags, the editor's
// overlay, and LabelsPending (M9c decision 30: whether the label index held the file's labels says nothing about its
// bytes, which the file's stat covers, nor about its labels, which its sub-entries' rows do - so the re-analysis after an
// export that found the labels unchanged reloads nothing).
constexpr ERecordFlags VolatileFlags = ERecordFlags::HasProblems | ERecordFlags::StaleTags | ERecordFlags::TagsPending
	| ERecordFlags::LoadedThroughRedirect | ERecordFlags::Unsaved | ERecordFlags::LabelsPending;

// InputsOf's value for an id the view has no record of.
constexpr uint64 NoRecord = 0u;

/**
 * An upstream edge (M7 decision 13): a declared Build edge without Path - what a build step reads through
 * IBuildContext::GetUpstream, a material's `base:` (later a model material's imported base, an EntityChunk's prefab). A
 * Build|Path edge (a legacy texture path, a glTF's buffer) is a read of a file by its path, which the record's own file and
 * edges cover; a Build edge without Declared is a recorded read, no declaration.
 */
constexpr EDepFlags UpstreamRequire = EDepFlags::Build | EDepFlags::Declared;
constexpr EDepFlags UpstreamExclude = EDepFlags::Path;

[[nodiscard]] constexpr bool IsUpstreamEdge (EDepFlags Flags) noexcept
{
	return HasAllFlags(Flags, UpstreamRequire) && !HasAnyFlags(Flags, UpstreamExclude);
}


// A few words hashed as one.
class CWords
{
public:
	void Add (uint64 Word) noexcept
	{
		if (Count == std::size(Words))
		{
			Words[0] = Hash();
			Count = 1u;
		}
		Words[Count++] = Word;
	}

	// Short fixed-size bytes (a GUID, a file identity) as words of their own, the last one zero-padded.
	void AddBytes (std::span<const uint8> Bytes) noexcept
	{
		for (size_t offset = 0u; offset < Bytes.size(); offset += sizeof(uint64))
		{
			uint64 word = 0u;
			std::memcpy(&word, Bytes.data() + offset, (std::min)(sizeof(uint64), Bytes.size() - offset));
			Add(word);
		}
	}

	void AddText (FStringView Text) noexcept { Add(hash::Xxh3_64(Text.AsBytes())); }

	[[nodiscard]] uint64 Hash () const noexcept
	{
		return hash::Xxh3_64(std::span<const uint8>(reinterpret_cast<const uint8*>(Words), Count * sizeof(uint64)));
	}

private:
	uint64 Words[16] = {};
	uint32 Count = 0u;
};
}


struct CRegistryCatalog::SImpl
{
	CAssetRegistry& Registry;
	SDelegateHandle Subscription;

	// Alias id64 -> canonical id64, built from the view at AliasRevision (ResolveAlias's misses).
	mutable std::unordered_map<uint64, uint64> Aliases;
	mutable uint64 AliasRevision = ~0ull;

	// The records whose files' labels are not known, as of LabelRevision, and the ids that references declare into those files
	// and no record answers to, each with its file's asset (FindUnlabelledAsset). Both empty in a project without such files.
	mutable std::vector<SRecordId> Unlabelled;
	mutable std::unordered_map<uint64, UnlabelledAsset_D> UnlabelledIds;
	mutable uint64 LabelRevision = ~0ull;

	// DrainChanged's candidates, each once, in the order the change sets named them.
	std::vector<uint64> Changed;
	std::unordered_set<uint64> ChangedSet;
	// The revision of the last change set: the start of the window the next one covers.
	uint64 SeenRevision = 0u;
	// A window the change ring could not list (an image adopted, the ring overflowed): every record may have changed.
	bool bFullCheck = false;
	// Decision 37's filter: what each id the loader asked about (Find) loads from (InputsOf), as of its last listing.
	mutable std::unordered_map<uint64, uint64> Inputs;
	// §7.6's declared companions (Analyze's Companions, a Build input of the record: a glTF's buffers) of the files the ids it
	// follows load from: each watched owner's id64 (a followed id's file's record, or an upstream's: WatchClosure) ->
	// HashPortable of each companion path it names, and each such hash -> the owners naming it. Follow and a followed id
	// whose InputsOf moved watch its closure; NoteRecord (the record analyzed again, removed, added) and a full check read an
	// owner's list again; OnChanged maps each companion the store lists to its owners.
	mutable std::unordered_map<uint64, std::vector<uint64>> OwnerCompanions;
	mutable std::unordered_map<uint64, std::vector<uint64>> CompanionOwners;
	// What a package would hold of the registry: the runtime queries' view and the shipped records.
	CDevCatalogView DevView;
	// Each owner whose bundle the loader asked for -> which of its bundles' members ship (ShippedMembersOf), as of its last
	// listing; and the revision of the view that all of them were last compared at.
	mutable std::unordered_map<uint64, uint64> BundleOwners;
	uint64 ComparedView = 0u;

	explicit SImpl (CAssetRegistry& InRegistry)
		: Registry(InRegistry)
		, SeenRevision(InRegistry.GetRevision())
		, DevView(InRegistry)
	{}

	[[nodiscard]] const CRegistryView& View () const noexcept { return Registry.Live(); }

	[[nodiscard]] SAssetId64 IdOf (SRecordId Record) const
	{
		SAssetData data;
		return Record.IsValid() && View().GetRecord(Record, data) ? data.Id64 : SAssetId64 {};
	}

	void Note (uint64 Id)
	{
		if (Id != 0u && ChangedSet.insert(Id).second)
		{
			Changed.push_back(Id);
		}
	}

	// A changed asset record and its sub-entries (a removed record's sub-entries are gone with it: its own id only), and the
	// record into Roots, whose upstream dependents are noted next (NoteUpstreamDependents). A watched owner's record that
	// changed (bRecordChanged) has its companion list read again (analyzed again, it may name others; a removed one names
	// none); one noted for a companion's change alone (NoteOwner) keeps it.
	void NoteRecord (const SAssetId& Id, std::vector<SAssetId>& Roots, bool bRecordChanged = true)
	{
		const uint64 id = MakeAssetId64(Id).Value;
		Note(id);
		Roots.push_back(Id);
		const CRegistryView& view = View();
		const std::optional<SRecordId> record = view.Find(Id);
		const bool bAssetRecord = record && !record->IsSubEntry() && view.IsValid(*record);
		if (bAssetRecord)
		{
			view.ForEachSubEntry(*record, [&] (SRecordId Sub) { Note(IdOf(Sub).Value); });
		}
		if (bRecordChanged && id != 0u
			&& (OwnerCompanions.contains(id) || (bAssetRecord && IsUnwatchedFollowedOwner(*record, id))))
		{
			ReadCompanions(id);
		}
	}

	// Whether a record Follow could not watch (asked about before it existed) names companions and has an id the loader
	// asked about: only a record with companions looks at its sub-entries, so a table's rows cost nothing here.
	[[nodiscard]] bool IsUnwatchedFollowedOwner (SRecordId Record, uint64 Id) const
	{
		const CRegistryView& view = View();
		bool bCompanions = false;
		view.ForEachCompanion(Record, [&] (FStringView) { bCompanions = true; });
		if (!bCompanions)
		{
			return false;
		}
		bool bFollowed = Inputs.contains(Id);
		const SRegistryTables& tables = GetTables(view);
		view.ForEachSubEntry(Record, [&] (SRecordId Sub)
		{
			bFollowed = bFollowed || Inputs.contains(tables.SubEntries.AssetId64[Sub.Value & ~SubEntryBit]);
		});
		return bFollowed;
	}

	// An owner the change ring named through a companion: its record and sub-entries as NoteRecord notes them (its id alone
	// once the record is gone), its record into Roots, so the records that reach it through upstream edges - a document whose
	// base: is one of its imported materials, held with no slot of the owner's - are noted too. Its record did not change: its
	// companion list stays.
	void NoteOwner (uint64 Owner, std::vector<SAssetId>& Roots)
	{
		SAssetData data;
		const std::optional<SRecordId> record = View().Find(SAssetId64 { Owner });
		if (record && View().GetRecord(*record, data))
		{
			NoteRecord(data.Id, Roots, false);
		}
		else
		{
			Note(Owner);
		}
	}

	// The owner's companion list read from the view again (none when the record is gone); the reverse map moves only when
	// the list changed (a record that names the same companions costs one walk of them, each path looked up once).
	void ReadCompanions (uint64 Owner) const
	{
		std::vector<uint64> now;
		std::unordered_set<uint64> seen;
		const CRegistryView& view = View();
		if (const std::optional<SRecordId> record = view.Find(SAssetId64 { Owner }); record && !record->IsSubEntry())
		{
			view.ForEachCompanion(*record, [&] (FStringView Path)
			{
				const uint64 hash = HashPortable(Path);   // the store's companion rule matches paths under the portable fold
				if (seen.insert(hash).second)
				{
					now.push_back(hash);
				}
			});
		}
		std::vector<uint64>& hashes = OwnerCompanions[Owner];
		if (hashes == now)
		{
			return;
		}
		for (const uint64 hash : hashes)
		{
			if (const auto it = CompanionOwners.find(hash); it != CompanionOwners.end())
			{
				std::erase(it->second, Owner);
				if (it->second.empty())
				{
					CompanionOwners.erase(it);
				}
			}
		}
		for (const uint64 hash : now)
		{
			CompanionOwners[hash].push_back(Owner);
		}
		hashes = std::move(now);
	}

	/**
	 * Watches the companions of every file Id loads from: its own file's record and the file's record of each record its
	 * resolved upstream edges reach, transitively (InputsOf folds those files in, companions included: a material document
	 * whose base: is a glTF's imported material builds from that glTF's Translate, which reads its buffers). Each such
	 * owner's list is read again. Follow runs it for a new id, DrainChanged for a followed id whose InputsOf moved (it
	 * appeared, its edges or upstreams changed, or a window the ring could not list hid that). A visited set ends a cycle.
	 * Read, when given, holds the owners whose lists were read in the same view already (one drain's): each is read once,
	 * however many followed ids reach it (every sub-entry of one glTF reaches its file's record).
	 */
	void WatchClosure (SAssetId64 Id, std::unordered_set<uint64>* Read = nullptr) const
	{
		const CRegistryView& view = View();
		const std::optional<SRecordId> record = view.Find(Id);
		if (!record || !view.IsValid(*record))
		{
			return;
		}
		const SRegistryTables& tables = GetTables(view);
		std::vector<SRecordId> frontier { *record };
		std::unordered_set<uint32> visited;
		std::unordered_set<uint64> local;
		std::unordered_set<uint64>& owners = Read != nullptr ? *Read : local;
		while (!frontier.empty())
		{
			const SRecordId at = frontier.back();
			frontier.pop_back();
			if (!view.IsValid(at) || !visited.insert(at.Value).second)
			{
				continue;
			}
			const uint64 owner = tables.Assets.AssetId64[view.GetOwner(at).Value];   // from its column: no record copied out
			if (owner != 0u && owners.insert(owner).second)
			{
				ReadCompanions(owner);
			}
			view.ForEachDependency(at, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
			{
				if (IsUpstreamEdge(Edge.Flags) && Edge.To.IsValid())
				{
					frontier.push_back(Edge.To);
				}
			});
		}
	}

	// Every id the loader asked about, in id order (a stable order for the manager's reloads in deterministic mode): decision
	// 37's filter then lists those whose InputsOf moved.
	void NoteEveryFollowedId ()
	{
		std::vector<uint64> followed;
		followed.reserve(Inputs.size());
		for (const auto& [id, inputs] : Inputs)
		{
			followed.push_back(id);
		}
		std::sort(followed.begin(), followed.end());
		for (const uint64 id : followed)
		{
			Note(id);
		}
	}

	/**
	 * §7.6's declared companions: a commit of a companion's file row alone (rewritten, there again, gone) changes no record,
	 * so neither the set's lists nor the ring's records name its owners; the ring's companion entries for this window do.
	 * Each watched owner that names one (a followed record's file, or an upstream's: WatchClosure) is noted like a changed
	 * record - in a commit of file rows alone and in one that changed other records too - with the records that reach it
	 * through upstream edges, and decision 37's filter then lists the followed ids whose InputsOf, which holds the
	 * companions' stat (FileInputsOf), moved. Nothing is analyzed again. Costs the window's companion entries and the owners
	 * found, each once (a set beside the ordered list); nothing when no watched owner names a companion. False: the store
	 * dropped some of the window's companion entries.
	 */
	bool NoteCompanionOwners (std::vector<SAssetId>& Roots)
	{
		if (CompanionOwners.empty())
		{
			return true;
		}
		std::vector<uint64> owners;
		std::unordered_set<uint64> seen;
		const bool bListed = Registry.ForEachCompanionChangeSince(SeenRevision, [&] (FStringView Path)
		{
			if (const auto it = CompanionOwners.find(HashPortable(Path)); it != CompanionOwners.end())
			{
				for (const uint64 owner : it->second)
				{
					if (seen.insert(owner).second)
					{
						owners.push_back(owner);   // in the ring's order, then the order they were watched in
					}
				}
			}
		});
		for (const uint64 owner : owners)
		{
			NoteOwner(owner, Roots);
		}
		return bListed;
	}

	/**
	 * The reverse notes (M7 decision 13): every record that reaches a changed record of Roots through upstream edges,
	 * transitively (a visited set, so a cycle ends), so a base's edit lists its loaded dependents and decision 37's filter
	 * compares their InputsOf, which fold their upstreams' in. A record of the view finds its dependents through the resolved
	 * edges into it (an asset record: any sub-entry's too). A record the view lost (removed, or its id changed in place) has
	 * none any more; its referrers are in the set themselves - the store marks every record whose edges resolved to it
	 * modified (CRegistryStore's MarkReferrersDirty: their references' REF003 and DATA005 are judged again) - and their
	 * dependents are reached from them.
	 */
	void NoteUpstreamDependents (std::span<const SAssetId> Roots)
	{
		const CRegistryView& view = View();
		std::unordered_set<uint64> visited;
		std::vector<SRecordId> frontier;
		for (const SAssetId& root : Roots)
		{
			if (const std::optional<SRecordId> record = view.Find(root);
				record && visited.insert(IdOf(*record).Value).second)
			{
				frontier.push_back(*record);
			}
		}
		const auto reach = [&] (SRecordId Dependent)
		{
			const uint64 id = IdOf(Dependent).Value;
			if (id != 0u && visited.insert(id).second)
			{
				Note(id);
				frontier.push_back(Dependent);
			}
		};
		while (!frontier.empty())
		{
			const SRecordId record = frontier.back();
			frontier.pop_back();
			view.ForEachReferencer(
				record, UpstreamRequire, UpstreamExclude, [&] (const SDependencyView& Edge) { reach(Edge.From); });
		}
	}

	void OnChanged (const SAssetChangeSet& Set)
	{
		std::vector<SAssetId> roots;
		if (Set.bRefreshAll)
		{
			// The registry asks for a refresh both when its ring cannot list the window and when no record changed in it (file
			// rows, problems, a compaction). The ring, asked for this catalog's own window, tells the two apart: a window it
			// lists names every record that changed - none, for the second.
			const bool bListed = Registry.ForEachChangeSince(
				SeenRevision, [&] (const SRecordChange& Change) { NoteRecord(Change.Id, roots); });
			bFullCheck = bFullCheck || !bListed;
		}
		for (const std::vector<SAssetChange>* list : { &Set.Added, &Set.Modified, &Set.Moved, &Set.Removed })
		{
			for (const SAssetChange& change : *list)
			{
				NoteRecord(change.Id, roots);
			}
		}
		// After the records: an owner analyzed again in this window has its new companion list read already. When the store's
		// companion history dropped some of the window, every followed id is compared (its InputsOf holds the companions of
		// every file it loads from); no record changed for it, so nothing else needs a full check.
		if (!NoteCompanionOwners(roots))
		{
			NoteEveryFollowedId();
		}
		if (!roots.empty())
		{
			NoteUpstreamDependents(roots);
		}
		SeenRevision = Set.Revision;
	}

	/**
	 * What the asset Id loads from, hashed (decision 37; NoRecord when the view has none): everything of its record and its
	 * file the build service reads to plan and key its build (BuildServicePlan.cpp) and the manager to make its slot
	 * and walk its closure - its asset type, reflected type, the flags its producer set, a table's row type (Find's), a
	 * sub-entry's label, its edges as they resolve now, a primary asset's bundle members (which bundle a target is in: a
	 * type whose field moved to another bundle changes that alone), and of its file's asset record the importer, its
	 * types and flags, the AnalyzeStamp (the importer's version and the AnalyzeHash of its settings, from the rule files
	 * and the meta) and the import status, of the file's row the stat (a save gives another write time, size or identity)
	 * and the meta's hash, and of each companion the file's record declares (§7.6) its presence and stat. Not its tags,
	 * problems, labels, paths or cook rule: a tag-only edit, a problem or a move changes no load. Code changes (a type's
	 * schema, a builder) reach a slot through the module barrier (decision 24), not through this. Owners, when given,
	 * caches the file part by asset row within one view.
	 *
	 * Its upstreams' too (M7 decision 13): its build reads their outputs (a material's base, and its base's in turn), so
	 * the own part (OwnInputsOf) of every record its resolved upstream edges reach, transitively, is folded in - a base's
	 * edit changes its dependents' InputsOf, and the manager reloads them as it reloads a saved file. Each record reached
	 * counts once, by its id, and the parts are summed: a visited set ends a cycle, reads a base that several upstreams
	 * share once (no walk per path, so a lattice of shared upstreams costs its records, not its paths), and leaves no depth
	 * cap behind which a deep base's edit would go unseen; and the value does not depend on the order the edges are
	 * visited in. A record without upstream edges has its own part alone (and allocates nothing for the walk). The record's
	 * own bundle members count, not its upstreams': a build reads no bundle, so a base whose bundles alone change is the only
	 * one to be named.
	 */
	[[nodiscard]] uint64 InputsOf (SAssetId64 Id, std::unordered_map<uint32, uint64>* Owners) const
	{
		const CRegistryView& view = View();
		const std::optional<SRecordId> record = view.Find(Id);
		if (!record || !view.IsValid(*record))
		{
			return NoRecord;
		}
		std::vector<SRecordId> frontier;
		const uint64 own = OwnInputsOf(*record, true, Owners, frontier);
		if (frontier.empty())
		{
			return own;
		}
		std::unordered_set<uint32> visited { record->Value };
		uint64 upstreamSum = 0u;
		while (!frontier.empty())
		{
			const SRecordId upstream = frontier.back();
			frontier.pop_back();
			if (!visited.insert(upstream.Value).second || !view.IsValid(upstream))
			{
				continue;
			}
			CWords fold;
			fold.Add(IdOf(upstream).Value);
			fold.Add(OwnInputsOf(upstream, false, Owners, frontier));
			upstreamSum += fold.Hash();
		}
		CWords words;
		words.Add(own);
		words.Add(upstreamSum);
		return words.Hash() | 1u;   // never NoRecord
	}

	// InputsOf's own part of one valid record, its upstreams left out (the whole InputsOf of a record without any), its bundle
	// members with bBundles; the records its resolved upstream edges reach are added to Upstreams.
	[[nodiscard]] uint64 OwnInputsOf (
		SRecordId Record,
		bool bBundles,
		std::unordered_map<uint32, uint64>* Owners,
		std::vector<SRecordId>& Upstreams) const
	{
		const CRegistryView& view = View();
		const SRegistryTables& tables = GetTables(view);
		const SRecordId owner = view.GetOwner(Record);
		CWords words;
		if (Record.IsSubEntry())
		{
			const uint32 sub = Record.Value & ~SubEntryBit;
			words.Add(static_cast<uint64>(tables.SubEntries.Type[sub]));
			words.Add(static_cast<uint64>(tables.SubEntries.Flags[sub] & ~VolatileFlags));
			words.AddText(tables.Names.Get(tables.SubEntries.Key[sub]));   // a sub-entry's label enters its build key
		}
		else
		{
			words.Add(static_cast<uint64>(view.GetRowType(Record)));
			if (bBundles)
			{
				uint64 bundleSum = 0u;   // in any order, as the edges below
				view.ForEachBundleMember(Record, [&] (const SBundleMemberView& Member)
				{
					CWords member;
					member.Add(HashPortable(Member.Bundle));
					member.AddBytes(Member.TargetId.Guid.Bytes);
					member.Add(Member.TargetId.SubId);
					member.Add(IdOf(Member.To).Value);
					member.AddText(Member.TargetPath);
					bundleSum += member.Hash();
				});
				words.Add(bundleSum);
			}
		}
		// Its edges, as they resolve now, in any order (a compaction may reorder them): a resolution that changed changes its
		// closure and its build's path inputs. What the source wrote changes with the source, which the file's stat covers.
		// The record an edge resolves to is its id (never its row, which a compaction renumbers): a GUID edge keeps its
		// declared id, flags and redirect bit when one commit hands the former GUID it names from one record to another (an
		// alias moved), and only the target tells that its closure changed.
		uint64 edgeSum = 0u;
		uint64 edgeCount = 0u;
		view.ForEachDependency(Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			CWords edge;
			edge.AddBytes(Edge.TargetId.Guid.Bytes);
			edge.Add(Edge.TargetId.SubId);
			edge.Add(Edge.TargetSub);
			edge.Add(
				!Edge.To.IsValid() ? 0u
					: Edge.To.IsSubEntry() ? tables.SubEntries.AssetId64[Edge.To.Value & ~SubEntryBit]
					: tables.Assets.AssetId64[Edge.To.Value]);
			edge.Add(Edge.FromSub);
			// A sub-asset its file does not have is another answer once the file's labels are known: Finalize took it for one
			// that is still to come (ResolveId).
			const bool bAwaited = IsLostSubAsset(Edge) && GetUnlabelled(Edge.To).bPending;
			edge.Add(
				static_cast<uint64>(Edge.Flags) | (Edge.bRedirected ? 1ull << 32u : 0u)
				| (Edge.bAmbiguous ? 1ull << 33u : 0u) | (Edge.bCompanion ? 1ull << 34u : 0u)
				| (bAwaited ? 1ull << 35u : 0u));
			edgeSum += edge.Hash();
			++edgeCount;
			if (IsUpstreamEdge(Edge.Flags) && Edge.To.IsValid())
			{
				Upstreams.push_back(Edge.To);
			}
		});
		words.Add(edgeSum);
		words.Add(edgeCount);
		words.Add(FileInputsOf(owner, Owners));
		return words.Hash() | 1u;   // never NoRecord
	}

	// InputsOf's part from the file's asset record and the file's row.
	[[nodiscard]] uint64 FileInputsOf (SRecordId Owner, std::unordered_map<uint32, uint64>* Owners) const
	{
		if (Owners != nullptr)
		{
			if (const auto it = Owners->find(Owner.Value); it != Owners->end())
			{
				return it->second;
			}
		}
		const CRegistryView& view = View();
		const SRegistryTables& tables = GetTables(view);
		const uint32 row = Owner.Value;
		CWords words;
		words.AddText(view.GetImporterName(Owner));
		words.Add(static_cast<uint64>(tables.Assets.Type[row]));
		words.Add(static_cast<uint64>(tables.Assets.AssetType[row]));
		words.Add(static_cast<uint64>(tables.Assets.Flags[row] & ~VolatileFlags));
		words.Add(tables.Assets.AnalyzeStamp[row]);
		words.Add(static_cast<uint64>(tables.Assets.ImportStatus[row]));
		SFileData file;
		if (view.GetFile(tables.Assets.File[row], file))
		{
			words.Add(file.Size);
			words.Add(static_cast<uint64>(file.MTime));
			words.AddBytes(file.Identity.Bytes);
			words.Add(file.MetaHash);
		}
		// Its declared companions (§7.6: Analyze's Companions, a Build input of every step of the record - a glTF's buffers,
		// which Translate reads): each one's path, whether it is there, its stat and its content hash (what the store lists a
		// companion's row for, and what the build service's File input compares first when the row has one). Nothing here
		// when it names none.
		view.ForEachCompanion(Owner, [&] (FStringView Path)
		{
			words.AddText(Path);
			SFileData companion;
			if (const std::optional<uint32> companionRow = view.FindFile(Path);
				companionRow && view.GetFile(*companionRow, companion))
			{
				words.Add(companion.Size);
				words.Add(static_cast<uint64>(companion.MTime));
				words.AddBytes(companion.Identity.Bytes);
				words.AddBytes(companion.ContentHash.Bytes);
			}
			else
			{
				words.Add(~0ull);   // not there
			}
		});
		const uint64 hash = words.Hash();
		if (Owners != nullptr)
		{
			Owners->emplace(row, hash);
		}
		return hash;
	}

	// Find's side of the filter: an id the loader asks about is followed from the record it finds now; DrainChanged keeps it
	// current, so a later Find never moves it (a change committed but not drained yet would be lost). The companions of its
	// file's record and of its upstreams' files are watched from now on (WatchClosure, OnChanged).
	void Follow (SAssetId64 Id) const
	{
		if (!Id.IsValid() || Inputs.contains(Id.Value))
		{
			return;
		}
		Inputs.emplace(Id.Value, InputsOf(Id, nullptr));
		WatchClosure(Id);   // its file's companions and its upstreams' files' (Find's path, once per id)
	}

	void RebuildAliases () const
	{
		const CRegistryView& view = View();
		AliasRevision = view.GetRevision();
		Aliases.clear();
		std::vector<std::pair<SGuid, SRecordId>> whole;
		view.ForEachRetiredId([&] (const SAssetId& Alias)
		{
			// The view's own alias lookup picks the record (and sub-entry) the alias resolves to now.
			const std::optional<SRecordId> target = view.Find(Alias);
			const SAssetId64 canonical = target ? IdOf(*target) : SAssetId64 {};
			if (!canonical.IsValid())
			{
				return;
			}
			Aliases.emplace(MakeAssetId64(Alias).Value, canonical.Value);
			if (Alias.SubId == 0u && !target->IsSubEntry())
			{
				whole.emplace_back(Alias.Guid, *target);
			}
		});
		// A whole-GUID alias (a consolidated asset): {Alias.Guid, s} is the record's sub-entry s, after every alias that
		// names {Alias.Guid, s} itself, which wins (ResolveAlias, RegistryView.cpp).
		for (const auto& [guid, record] : whole)
		{
			view.ForEachSubEntry(record, [&] (SRecordId Sub)
			{
				SAssetData sub;
				if (view.GetRecord(Sub, sub))
				{
					Aliases.emplace(MakeAssetId64(SAssetId { guid, sub.Id.SubId }).Value, sub.Id64.Value);
				}
			});
		}
	}

	// Record's asset when its file's labels are not known.
	[[nodiscard]] UnlabelledAsset_D GetUnlabelled (SRecordId Record) const
	{
		const SRegistryTables& tables = GetTables(View());
		const bool bPending = HasAnyFlags(tables.Assets.Flags[Record.Value], ERecordFlags::LabelsPending);
		return bPending || tables.Assets.ImportStatus[Record.Value] == EImportStatus::ImporterUnavailable
			? UnlabelledAsset_D { SAssetId64 { tables.Assets.AssetId64[Record.Value] }, bPending }
			: UnlabelledAsset_D {};
	}

	// Whether an edge names a sub-asset that its file does not have (as far as the registry knows): it leads to the file's
	// asset then.
	[[nodiscard]] static bool IsLostSubAsset (const SDependencyView& Edge) noexcept
	{
		return Edge.To.IsValid() && !Edge.To.IsSubEntry() && Edge.TargetSub != 0u;
	}

	// Unlabelled as of the view.
	void FindUnlabelled () const
	{
		const CRegistryView& view = View();
		if (LabelRevision == view.GetRevision())
		{
			return;
		}
		LabelRevision = view.GetRevision();
		Unlabelled.clear();
		UnlabelledIds.clear();
		view.ForEachRecord([&] (SRecordId Record)
		{
			if (GetUnlabelled(Record).Id.IsValid())
			{
				Unlabelled.push_back(Record);
			}
		});
		for (const SRecordId record : Unlabelled)
		{
			const UnlabelledAsset_D asset = GetUnlabelled(record);
			const SGuid& guid = GetTables(view).Assets.Guid[record.Value];
			view.ForEachReferencer(record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
			{
				if (IsLostSubAsset(Edge))
				{
					// As declared (a former GUID of the asset, a former label's id) and as it leads there now.
					UnlabelledIds.emplace(MakeAssetId64(Edge.TargetId).Value, asset);
					UnlabelledIds.emplace(MakeAssetId64(SAssetId { guid, Edge.TargetSub }).Value, asset);
				}
			});
		}
	}

	// The record that a bundle's member stands for in a package: a row is its table. Member.To is valid.
	[[nodiscard]] SRecordId GetBundleMember (const SBundleMemberView& Member) const
	{
		const SRecordId owner = View().GetOwner(Member.To);
		return GetTables(View()).Assets.AssetType[owner.Value] == EAssetTypeIndex::DataTable ? owner : Member.To;
	}

	// Which members of a record's bundles ship, as one number.
	[[nodiscard]] uint64 ShippedMembersOf (SRecordId Record) const
	{
		uint64 sum = 0u;   // in any order
		View().ForEachBundleMember(Record, [&] (const SBundleMemberView& Member)
		{
			if (Member.To.IsValid())
			{
				const SRecordId record = GetBundleMember(Member);
				CWords member;
				member.Add(HashPortable(Member.Bundle));
				member.Add(IdOf(record).Value);
				member.Add(DevView.IsShipped(record) ? 1u : 0u);
				sum += member.Hash();
			}
		});
		return sum;
	}

	// The owners of BundleOwners of whose members others ship now than at their last listing, by id. Nothing is compared while
	// the view is the same, and none before the initial scan is complete: a request waits for that one.
	[[nodiscard]] std::vector<uint64> TakeChangedBundleOwners ()
	{
		std::vector<uint64> changed;
		if (BundleOwners.empty() || !Registry.IsInitialScanComplete() || ComparedView == DevView.GetView()->Revision)
		{
			return changed;
		}
		ComparedView = DevView.GetView()->Revision;
		for (auto it = BundleOwners.begin(); it != BundleOwners.end();)
		{
			const std::optional<SRecordId> record = View().Find(SAssetId64 { it->first });
			if (!record)
			{
				it = BundleOwners.erase(it);   // its removal is a change of its own
				continue;
			}
			if (const uint64 shipped = ShippedMembersOf(*record); shipped != it->second)
			{
				it->second = shipped;
				changed.push_back(it->first);
			}
			++it;
		}
		std::sort(changed.begin(), changed.end());
		return changed;
	}

	/**
	 * The direct members of Id's bundle, by id, each once: those the cook ships, or with bOmitted the others - a record it
	 * does not ship, and an id that finds no record. A row is its table. False: no primary asset, or no such bundle.
	 */
	bool VisitBundle (
		SAssetId64 Id,
		FStringView Bundle,
		bool bOmitted,
		TFunctionRef<void(SAssetId64 Member)> Visit) const
	{
		const CRegistryView& view = View();
		const std::optional<SRecordId> record = view.Find(Id);
		if (!record || record->IsSubEntry())
		{
			return false;
		}
		bool bFound = false;
		std::vector<uint64> members;
		view.ForEachBundleMember(*record, [&] (const SBundleMemberView& Member)
		{
			if (!EqualPortable(Member.Bundle, Bundle))
			{
				return;
			}
			bFound = true;
			if (!Member.To.IsValid())
			{
				if (bOmitted && Member.TargetId.IsValid())
				{
					members.push_back(MakeAssetId64(Member.TargetId).Value);
				}
				return;
			}
			const SRecordId member = GetBundleMember(Member);
			if (DevView.IsShipped(member) != bOmitted)
			{
				members.push_back(IdOf(member).Value);
			}
		});
		if (bFound && !BundleOwners.contains(Id.Value))
		{
			BundleOwners.emplace(Id.Value, ShippedMembersOf(*record));   // compared from now on (TakeChangedBundleOwners)
		}
		std::sort(members.begin(), members.end());
		members.erase(std::unique(members.begin(), members.end()), members.end());
		for (const uint64 member : members)
		{
			if (member != 0u)
			{
				Visit(SAssetId64 { member });
			}
		}
		return bFound;
	}
};


CRegistryCatalog::CRegistryCatalog (CAssetRegistry& Registry)
	: Impl(std::make_unique<SImpl>(Registry))
{
	Impl->Subscription =
		Registry.OnAssetsChanged().Add([impl = Impl.get()] (const SAssetChangeSet& Set) { impl->OnChanged(Set); });
}

CRegistryCatalog::~CRegistryCatalog ()
{
	(void)Impl->Registry.OnAssetsChanged().Remove(Impl->Subscription);
}

SAssetId64 CRegistryCatalog::ResolveAlias (SAssetId64 Id) const
{
	if (!Id.IsValid())
	{
		return {};
	}
	const CRegistryView& view = Impl->View();
	if (view.Find(Id).has_value())
	{
		return Id;   // canonical
	}
	if (Impl->AliasRevision != view.GetRevision())
	{
		Impl->RebuildAliases();
	}
	const auto it = Impl->Aliases.find(Id.Value);
	return it != Impl->Aliases.end() ? SAssetId64 { it->second } : SAssetId64 {};
}

std::optional<SCatalogEntry> CRegistryCatalog::Find (SAssetId64 Id) const
{
	Impl->Follow(Id);   // the manager makes a slot from what Find answers: its changes are compared from now on
	const CRegistryView& view = Impl->View();
	const std::optional<SRecordId> record = view.Find(Id);
	SAssetData data;
	if (!record || !view.GetRecord(*record, data))
	{
		return std::nullopt;
	}
	SCatalogEntry entry;
	entry.AssetType = data.AssetType;
	entry.Type = data.Type;
	entry.Index = record->Value;
	entry.RowType = view.GetRowType(*record);
	return entry;
}

void CRegistryCatalog::ForEachHardDependency (
	SAssetId64 Id,
	TFunctionRef<void(SAssetId64 Target, bool bRow)> Visit) const
{
	const CRegistryView& view = Impl->View();
	const std::optional<SRecordId> record = view.Find(Id);
	if (!record)
	{
		return;
	}
	std::vector<uint64> visited;
	view.ForEachDependency(
		*record, EDepFlags::Hard, EDepFlags::EditorOnly | EDepFlags::Build, [&] (const SDependencyView& Edge)
	{
		if (!Edge.To.IsValid())
		{
			return;   // unresolved, ambiguous or a companion: nothing to load
		}
		const bool bRow = (Edge.Flags & EDepFlags::Row) == EDepFlags::Row;
		const SRecordId target = bRow ? view.GetOwner(Edge.To) : Edge.To;
		const SAssetId64 targetId = Impl->IdOf(target);
		if (!targetId.IsValid() || targetId == Id
			|| std::find(visited.begin(), visited.end(), targetId.Value) != visited.end())
		{
			return;
		}
		visited.push_back(targetId.Value);
		Visit(targetId, bRow);
	});
}

std::optional<SAssetId64> CRegistryCatalog::ResolvePath (FStringView MountPath) const
{
	const std::optional<SRecordId> record = Impl->View().FindByPath(MountPath);
	const SAssetId64 id = record ? Impl->IdOf(*record) : SAssetId64 {};
	return id.IsValid() ? std::optional<SAssetId64>(id) : std::nullopt;
}

std::optional<SAssetId64> CRegistryCatalog::ResolvePrimary (FStringView Alias, FStringView Name) const
{
	const std::optional<SRecordId> record = Impl->View().FindPrimary(Alias, Name);
	const SAssetId64 id = record ? Impl->IdOf(*record) : SAssetId64 {};
	return id.IsValid() ? std::optional<SAssetId64>(id) : std::nullopt;
}

std::optional<SAssetId64> CRegistryCatalog::ResolveRow (SAssetId64 Table, FStringView RowKey) const
{
	const CRegistryView& view = Impl->View();
	const std::optional<SRecordId> table = view.Find(ResolveAlias(Table));
	const std::optional<SRecordId> row = table ? view.FindRowRedirected(*table, RowKey) : std::nullopt;
	const SAssetId64 id = row ? Impl->IdOf(*row) : SAssetId64 {};
	return id.IsValid() ? std::optional<SAssetId64>(id) : std::nullopt;
}

void CRegistryCatalog::GetDebugName (SAssetId64 Id, FString& Out) const
{
	const CRegistryView& view = Impl->View();
	const std::optional<SRecordId> record = view.Find(Id);
	SAssetData data;
	if (!record || !view.GetRecord(*record, data))
	{
		Out += FString::Format("{:016x}", Id.Value);
		return;
	}
	// Data the way people name it, and as a cook writes it into a package: a primary asset by its alias and name
	// ("DataTable:BlankShapes", "InputMap:IAM_Editor"), other data by its type ("Blank.SceneData:BlankScene"), files by their
	// mount path.
	if (const FStringView name = GetPrimaryName(view, *record); !name.IsEmpty())
	{
		Out += FString::Format("{}:{}", GetPrimaryAlias(data.AssetType, data.Type), name);
		return;
	}
	if (IsDataAssetKind(data.AssetType) && data.Type != reflect::InvalidTypeId)
	{
		if (const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(data.Type))
		{
			Out += FString::Format("{}:{}", info->Name, data.Name);
			return;
		}
	}
	Out += data.MountPath;
}

bool CRegistryCatalog::IsInitialScanComplete () const
{
	// After Quiesce the scan state never moves (AssetRegistry.h): what still waits for it would wait for good.
	return Impl->Registry.IsInitialScanComplete() || Impl->Registry.IsQuiesced();
}

void CRegistryCatalog::Tick (EPumpScope Scope)
{
	if (Scope == EPumpScope::Wait)
	{
		Impl->Registry.PumpUnbounded();
	}
	else
	{
		Impl->Registry.Pump();
	}
}

double CRegistryCatalog::GetNextDeadline () const
{
	const double seconds = Impl->Registry.GetSecondsToNextPump();
	return seconds < 0.0 ? -1.0 : NowSeconds() + seconds;
}

void CRegistryCatalog::DrainChanged (TFunctionRef<void(SAssetId64 Id)> Visit)
{
	SImpl& impl = *Impl;
	if (impl.Registry.IsMovingAssets())
	{
		// What a model reads is committed apart from it, before or after it: listed now, the model would be loaded from a file
		// that is gone, or without what it reads. At the end of the scan each is listed once, and only if what it loads from
		// is not what it was.
		return;
	}
	// The owners whose companion lists this drain read, the full check's included (WatchClosure): each once, in one view.
	std::unordered_set<uint64> watched;
	if (std::exchange(impl.bFullCheck, false))
	{
		// The ring could not list the changes: every record may have changed, and a followed id may have gone.
		const CRegistryView& view = impl.View();
		view.ForEachRecord([&] (SRecordId Record)
		{
			impl.Note(impl.IdOf(Record).Value);
			view.ForEachSubEntry(Record, [&] (SRecordId Sub) { impl.Note(impl.IdOf(Sub).Value); });
		});
		impl.NoteEveryFollowedId();
		// What the window held may have given an owner other companions: every watched owner's list read again.
		std::vector<uint64> owners;
		owners.reserve(impl.OwnerCompanions.size());
		for (const auto& [owner, hashes] : impl.OwnerCompanions)
		{
			owners.push_back(owner);
		}
		std::sort(owners.begin(), owners.end());
		for (const uint64 owner : owners)
		{
			// Noted as read, so a followed id whose InputsOf moved does not read it again below.
			watched.insert(owner);
			impl.ReadCompanions(owner);
		}
	}
	std::vector<uint64> changed;
	changed.swap(impl.Changed);
	impl.ChangedSet.clear();
	std::unordered_map<uint32, uint64> owners;
	std::unordered_set<uint64> visited;
	for (const uint64 id : changed)
	{
		// Decision 37: a followed id is listed only when what it loads from changed (a tag-only edit, a problem or a move is
		// not a reload); an id the loader never asked about is listed as named (a slot this catalog cannot know of - one an
		// unknown id made - may wait for it).
		if (const auto it = impl.Inputs.find(id); it != impl.Inputs.end())
		{
			const uint64 inputs = impl.InputsOf(SAssetId64 { id }, &owners);
			if (inputs == it->second)
			{
				continue;
			}
			it->second = inputs;
			// What it loads from moved - it appeared, its edges or upstreams changed, or a window the ring could not list hid
			// that - so the files whose companions are watched for it may be others now.
			impl.WatchClosure(SAssetId64 { id }, &watched);
		}
		visited.insert(id);
		Visit(SAssetId64 { id });
	}
	for (const uint64 id : impl.TakeChangedBundleOwners())
	{
		if (!visited.contains(id))
		{
			Visit(SAssetId64 { id });
		}
	}
}

std::optional<SAssetId> CRegistryCatalog::FindAssetId (SAssetId64 Id) const
{
	// The record's own id, as the view holds it (canonical ids only, as Find takes them).
	const CRegistryView& view = Impl->View();
	const std::optional<SRecordId> record = view.Find(Id);
	SAssetData data;
	if (!record || !view.GetRecord(*record, data) || !data.Id.Guid.IsValid())
	{
		return std::nullopt;
	}
	return data.Id;
}

bool CRegistryCatalog::ForEachBundleMember (
	SAssetId64 Id,
	FStringView Bundle,
	TFunctionRef<void(SAssetId64 Member)> Visit) const
{
	return Impl->VisitBundle(Id, Bundle, false, Visit);
}

void CRegistryCatalog::ForEachPrimary (
	FStringView Alias,
	TFunctionRef<void(FStringView Name, SAssetId64 Id)> Visit) const
{
	struct SPrimary
	{
		FString Folded;
		FStringView Name;
		uint64 Id = 0u;
	};
	const SRegistryTables& tables = GetTables(Impl->View());
	std::vector<SPrimary> primaries;
	uint32 aliasName = InvalidRow;   // the last entry's alias, whose comparison bAlias holds: a type's entries share it
	bool bAlias = false;
	for (uint32 entry = 0u; entry < tables.Primaries.Record.Size(); ++entry)
	{
		const uint32 row = tables.Primaries.Record[entry];
		if (row == InvalidRow)
		{
			continue;
		}
		if (tables.Primaries.Alias[entry] != aliasName)
		{
			aliasName = tables.Primaries.Alias[entry];
			bAlias = EqualPortable(tables.Names.Get(aliasName), Alias);
		}
		if (bAlias && Impl->DevView.IsShipped(SRecordId { row, static_cast<uint32>(tables.Revision) }))
		{
			const FStringView name = tables.Names.Get(tables.Primaries.Name[entry]);
			primaries.push_back(SPrimary { FString(name).FoldCase(), name, tables.Assets.AssetId64[row] });
		}
	}
	std::sort(
		primaries.begin(), primaries.end(),
		[] (const SPrimary& A, const SPrimary& B) { return A.Folded != B.Folded ? A.Folded < B.Folded : A.Id < B.Id; });
	for (const SPrimary& primary : primaries)
	{
		Visit(primary.Name, SAssetId64 { primary.Id });
	}
}

bool CRegistryCatalog::GetPrimaryId (SAssetId64 Id, SPrimaryAssetId& Out) const
{
	const CRegistryView& view = Impl->View();
	const std::optional<SRecordId> record = view.Find(Id);
	if (!record || record->IsSubEntry())
	{
		return false;
	}
	const SRegistryTables& tables = GetTables(view);
	const FStringView name = GetPrimaryName(view, *record);
	const std::optional<uint32> alias =
		FindPrimaryAlias(GetPrimaryAlias(tables.Assets.AssetType[record->Value], tables.Assets.Type[record->Value]));
	if (name.IsEmpty() || !alias)
	{
		return false;
	}
	Out.AliasId = *alias;
	Out.Name = FString(name);
	return true;
}

const SCatalogView* CRegistryCatalog::GetView () const
{
	return Impl->DevView.GetView();
}

void CRegistryCatalog::ForEachOmittedBundleMember (
	SAssetId64 Id,
	FStringView Bundle,
	TFunctionRef<void(SAssetId64 Member)> Visit) const
{
	(void)Impl->VisitBundle(Id, Bundle, true, Visit);
}

bool CRegistryCatalog::HasPathLookup () const
{
	return Impl->DevView.HasPathLookup();
}

UnlabelledAsset_D CRegistryCatalog::FindUnlabelledAsset (SAssetId64 Id, FStringView MountPath) const
{
	Impl->FindUnlabelled();
	if (Impl->Unlabelled.empty())
	{
		return {};
	}
	if (MountPath.IsEmpty())
	{
		const auto it = Impl->UnlabelledIds.find(Id.Value);
		return it != Impl->UnlabelledIds.end() ? it->second : UnlabelledAsset_D {};
	}
	// The file before a '#', the last one first, as FindByPath splits a path.
	const CRegistryView& view = Impl->View();
	for (uint32 split = MountPath.Len(); split > 1u; --split)
	{
		if (MountPath[split - 1u] != '#')
		{
			continue;
		}
		if (const std::optional<SRecordId> record = view.FindByPath(MountPath.Left(split - 1u)))
		{
			return record->IsSubEntry() ? UnlabelledAsset_D {} : Impl->GetUnlabelled(*record);
		}
	}
	return {};
}

void CRegistryCatalog::ForEachPendingHardDependency (SAssetId64 Id, TFunctionRef<void(SAssetId64 Asset)> Visit) const
{
	Impl->FindUnlabelled();
	const CRegistryView& view = Impl->View();
	const std::optional<SRecordId> record = !Impl->Unlabelled.empty() ? view.Find(Id) : std::nullopt;
	if (!record)
	{
		return;
	}
	const SRecordId owner = view.GetOwner(*record);
	std::vector<uint64> visited;
	view.ForEachDependency(
		*record, EDepFlags::Hard, EDepFlags::EditorOnly | EDepFlags::Build, [&] (const SDependencyView& Edge)
	{
		if (!SImpl::IsLostSubAsset(Edge) || Edge.To == owner)
		{
			return;
		}
		const UnlabelledAsset_D asset = Impl->GetUnlabelled(Edge.To);
		if (asset.bPending && std::find(visited.begin(), visited.end(), asset.Id.Value) == visited.end())
		{
			visited.push_back(asset.Id.Value);
			Visit(asset.Id);
		}
	});
}

bool CRegistryCatalog::HoldsChangeOf (SAssetId64 Id) const
{
	// An asset may be gone from its old place and not be at the new one yet; of what a file holds only the asset is noted then.
	return Impl->Registry.IsMovingAssets()
		&& (Impl->bFullCheck || Impl->ChangedSet.contains(Id.Value) || !Impl->View().Find(Id));
}

CAssetRegistry& CRegistryCatalog::GetRegistry () const noexcept
{
	return Impl->Registry;
}
}
