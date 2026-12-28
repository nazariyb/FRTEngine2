#include "Assets/AssetRegistry.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <system_error>
#include <tuple>
#include <unordered_set>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Discovery/MountScanner.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/MountPaths.h"
#include "Assets/Pipeline/DataValidation.h"
#include "Assets/Pipeline/Gather.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/TreeCache.h"
#include "Assets/Registry/Journal.h"
#include "Assets/Registry/RegistryParallel.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/Snapshot.h"
#include "Containers/StringMap.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Platform/Thread.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Timestamp.h"
#include "Reflect/DataTree.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
constexpr FStringLiteral LogCategory = "assets";

double MillisecondsSince (uint64 Start) noexcept
{
	return platform::TimestampToMilliseconds(platform::ReadTimestamp() - Start);
}


/**
 * Finds labels among Keys as a table record's sub-entries meet its tree's rows (the deferred step, decision 11): the next
 * key in order first (Analyze registers a table's rows in its tree's order, so a record and its tree agree), else by a
 * hash of the key, sorted when the first label comes out of order. Keys outlive the matcher.
 */
class CRowMatcher
{
public:
	explicit CRowMatcher (std::vector<FStringView>&& Keys) noexcept
		: Keys(std::move(Keys))
	{}

	// Label's index in Keys, ~0u if absent. A duplicate key matches its next occurrence in order, else its first.
	[[nodiscard]] uint32 Find (FStringView Label)
	{
		if (Next < Keys.size() && Keys[Next] == Label)
		{
			return Next++;
		}
		if (ByHash.empty() && !Keys.empty())
		{
			ByHash.reserve(Keys.size());
			for (uint32 i = 0u; i < Keys.size(); ++i)
			{
				ByHash.emplace_back(HashExact(Keys[i]), i);
			}
			std::sort(ByHash.begin(), ByHash.end());
		}
		const uint64 hash = HashExact(Label);
		for (auto it = std::lower_bound(ByHash.begin(), ByHash.end(), std::pair(hash, uint32(0u)));
			it != ByHash.end() && it->first == hash; ++it)
		{
			if (Keys[it->second] == Label)
			{
				Next = it->second + 1u;
				return it->second;
			}
		}
		return ~0u;
	}

private:
	std::vector<FStringView> Keys;
	std::vector<std::pair<uint64, uint32>> ByHash;
	uint32 Next = 0u;
};


bool IsAtOrBelowAny (FStringView Path, std::span<const FString> Ancestors) noexcept
{
	return std::any_of(
		Ancestors.begin(), Ancestors.end(),
		[Path] (const FString& Ancestor) { return IsMountPathAtOrBelow(Path, Ancestor.View()); });
}


namespace
{
/**
 * M9c decision 38, for one conversion chunk: whether a stored record was analyzed with another availability of the external
 * tool its importer runs than the tool has now - ImporterUnavailable while the tool is available, or Analyzed while it is
 * missing (an AnalyzeFailed record failed for its own bytes, and stays) - so the scan's fast path does not skip it. While the
 * tool is missing, an ImporterUnavailable record takes the slow path too (the cross-piece review's unavailable-2): its stamp's
 * tool term holds the Reason it was analyzed with (MakeRecordAnalyzeStamp), and the slow path's stamp compare analyzes it
 * again only when the tool is missing for another reason now, so its IMP010 text follows; one missing for the same reason
 * pays the rules' resolution and nothing else. The answer per importer is cached by the view's interned importer name (one
 * FindImporter and one status per importer and chunk); an importer without a tool never asks a tool's status, so a scan that
 * meets no such record locates no tool.
 */
class CToolTerms
{
public:
	[[nodiscard]] bool Differs (const SStoredFile& Stored)
	{
		if (!Stored.Record.IsValid() || Stored.Importer.IsEmpty())
		{
			return false;
		}
		const char* const key = Stored.Importer.GetData();
		auto it = std::find_if(
			Terms.begin(), Terms.end(), [key] (const std::pair<const char*, int8>& Term) { return Term.first == key; });
		if (it == Terms.end())
		{
			const SImporterDesc* const importer = FindImporter(Stored.Importer);
			const FStringView tool = importer != nullptr ? GetExternalTool(*importer) : FStringView();
			const int8 term = tool.IsEmpty() ? int8(-1)
				: CExternalTools::Get().GetStatus(tool).bAvailable ? int8(1)
				: int8(0);
			it = Terms.insert(Terms.end(), std::pair<const char*, int8>(key, term));
		}
		return (it->second == 1 && Stored.ImportStatus == EImportStatus::ImporterUnavailable)
			|| (it->second == 0
				&& (Stored.ImportStatus == EImportStatus::Analyzed
					|| Stored.ImportStatus == EImportStatus::ImporterUnavailable));
	}

private:
	std::vector<std::pair<const char*, int8>> Terms;
};
}


// More folders of one mount than this that wait for a scan when one starts are joined (JoinWaitingScans); while a scan runs, more
// than kMaxQueuedScans, so that a new one is never compared with thousands.
constexpr size_t kMaxWaitingScans = 16u;
constexpr size_t kMaxQueuedScans = 256u;

// The folder a scan of a changed path covers: its parent, or the mount root for the root itself.
FString ScanRootOf (FStringView MountPath)
{
	const FStringView parent = GetMountPathParent(MountPath);
	return FString(parent.IsEmpty() ? MountPath : parent);
}


/**
 * Runs OnLost when destroyed before Dismiss: held by a pool completion, so work the pool drops (a cancelled group)
 * still tells the registry, which counts what is outstanding. The pool destroys completions on its owner thread,
 * the registry's.
 */
class CLostGuard
{
public:
	explicit CLostGuard (TUniqueFunction<void()> InOnLost) noexcept
		: OnLost(std::move(InOnLost))
	{}

	CLostGuard (CLostGuard&& Other) noexcept
		: OnLost(std::move(Other.OnLost))
	{
		Other.OnLost = nullptr;
	}

	CLostGuard& operator= (CLostGuard&&) = delete;

	~CLostGuard ()
	{
		if (OnLost)
		{
			OnLost();
		}
	}

	void Dismiss () noexcept { OnLost = nullptr; }

private:
	TUniqueFunction<void()> OnLost;
};


using FProblemsBySubject = std::map<FString, std::vector<SDiagnostic>, std::less<>>;

FProblemsBySubject GroupBySubject (std::vector<SDiagnostic>&& Diagnostics)
{
	FProblemsBySubject bySubject;
	for (SDiagnostic& diagnostic : Diagnostics)
	{
		bySubject[diagnostic.Subject].push_back(std::move(diagnostic));
	}
	return bySubject;
}

// Groups diagnostics by Subject into one SProblemsSet each, under Source.
void AddProblemSets (SRegistryDelta& Delta, EProblemSource Source, std::vector<SDiagnostic>&& Diagnostics)
{
	for (auto& [subject, list] : GroupBySubject(std::move(Diagnostics)))
	{
		Delta.Problems.push_back(SProblemsSet { subject, Source, std::move(list) });
	}
}

/**
 * Replaces Source's lists at or below Root (SProblemsClear's reach) with Diagnostics - nothing at all when the view
 * holds exactly those lists already, so a warm start commits no problem it had. What the view has at or below GoneFolders
 * does not count: these are removed in an earlier delta, and with a folder go the problems of its path.
 */
void ReplaceSubtreeProblems (
	SRegistryDelta& Delta,
	const CRegistryView& View,
	FStringView Root,
	std::span<const FString> GoneFolders,
	EProblemSource Source,
	std::vector<SDiagnostic>&& Diagnostics)
{
	const FStringSet gone(GoneFolders.begin(), GoneFolders.end());
	const auto isGone = [&gone] (FStringView Subject)
	{
		while (!gone.empty() && !Subject.IsEmpty() && !gone.contains(Subject))
		{
			Subject = GetMountPathParent(Subject);
		}
		return !gone.empty() && !Subject.IsEmpty();
	};
	FProblemsBySubject stored;
	View.ForEachProblem([&] (FStringView Subject, EProblemSource ProblemSource, const SDiagnostic& Diagnostic)
	{
		if (ProblemSource == Source && IsMountPathAtOrBelow(Subject, Root, true) && !isGone(Subject))
		{
			stored[FString(Subject)].push_back(Diagnostic);
		}
	});
	FProblemsBySubject found = GroupBySubject(std::move(Diagnostics));
	if (found == stored)
	{
		return;
	}
	Delta.ProblemClears.push_back(SProblemsClear { FString(Root), Source });
	for (auto& [subject, list] : found)
	{
		Delta.Problems.push_back(SProblemsSet { subject, Source, std::move(list) });
	}
}

// The RulesHash of a mount's Config/Assets.yml as a view's RULEFILES row holds it (0: no row).
uint64 GetStoredMountRulesHash (const CRegistryView& View, FStringView MountName)
{
	SRuleFileData data;
	const std::optional<uint32> row = View.FindRuleFile(MountName, FStringView());
	return row.has_value() && View.GetRuleFile(*row, data) ? data.RulesHash : 0u;
}

// Whether a delta changes what RULE002 is computed from: file rows, records (their companions) or folders.
bool ChangesFiles (const SRegistryDelta& Delta) noexcept
{
	return !Delta.FileUpserts.empty() || !Delta.FileRemoves.empty() || !Delta.FolderRemoves.empty()
		|| !Delta.FolderUpserts.empty() || !Delta.RecordUpserts.empty() || !Delta.RecordRemoves.empty();
}

template <typename T>
void AppendMoved (std::vector<T>& To, std::vector<T>& From)
{
	if (To.empty())
	{
		To = std::move(From);
		return;
	}
	To.reserve(To.size() + From.size());
	std::move(From.begin(), From.end(), std::back_inserter(To));
}

// Appends From to To, member by member, keeping the contract order within each list (one atomic delta).
void MergeDelta (SRegistryDelta& To, SRegistryDelta&& From)
{
	AppendMoved(To.Mounts, From.Mounts);
	AppendMoved(To.FolderRemoves, From.FolderRemoves);
	AppendMoved(To.FileRemoves, From.FileRemoves);
	AppendMoved(To.RecordRemoves, From.RecordRemoves);
	AppendMoved(To.RuleFileRemoves, From.RuleFileRemoves);
	AppendMoved(To.ProblemClears, From.ProblemClears);
	AppendMoved(To.FolderUpserts, From.FolderUpserts);
	AppendMoved(To.FileUpserts, From.FileUpserts);
	AppendMoved(To.RuleFileUpserts, From.RuleFileUpserts);
	AppendMoved(To.RecordUpserts, From.RecordUpserts);
	AppendMoved(To.Problems, From.Problems);
	AppendMoved(To.MetaCopies, From.MetaCopies);
	AppendMoved(To.MetaCopyRemoves, From.MetaCopyRemoves);
	AppendMoved(To.Tombstones, From.Tombstones);
	AppendMoved(To.TombstoneRemoves, From.TombstoneRemoves);
	AppendMoved(To.IdLedgers, From.IdLedgers);
	AppendMoved(To.ComputedTags, From.ComputedTags);
	// The oldest view any of them validated against.
	if (From.ValidatedAtRevision != 0u
		&& (To.ValidatedAtRevision == 0u || From.ValidatedAtRevision < To.ValidatedAtRevision))
	{
		To.ValidatedAtRevision = From.ValidatedAtRevision;
		To.ValidatedIn = std::move(From.ValidatedIn);
	}
}


// ---------------- The work of one pass (on workers) ----------------


/**
 * A meta as a conversion read it (design §5.4 step 5, M4): its raw bytes' parse and hash (FILES' MetaHash), and an Ok
 * meta's bytes for METAS. Read on a worker only when the meta changed, or when its file is analyzed or re-evaluated and
 * needs its values: from the view's METAS copy when the meta did not change and the copy verifies (no disk read), else
 * from the file; shared by the requests that use it.
 */
struct SReadMeta
{
	SMetaParseResult Parse;
	uint64 Hash = 0u;
	std::vector<uint8> Bytes;                    // an Ok meta's raw bytes (empty for a Broken one)
	bool bFromCopy = false;                      // parsed from the view's METAS copy
	std::shared_ptr<const SReadMeta> LastGood;   // a Broken meta's last good meta (ReadLastGoodMeta); null: none

	[[nodiscard]] bool IsOk () const noexcept { return Parse.State == EMetaParseState::Ok; }

	// The values the rules engine applies (SFileFacts::Meta): an Ok parse's; a Broken meta's own are meaningless, so
	// its last good meta's (§4.6: the record keeps what that meta gave it), or none.
	[[nodiscard]] const SAssetMeta* GetValues () const noexcept
	{
		return IsOk() ? &Parse.Meta : LastGood != nullptr ? LastGood->GetValues() : nullptr;
	}

	// The FILES columns of the meta's source, and of the meta's own row.
	[[nodiscard]] SFileMetaState GetColumns () const noexcept
	{
		return SFileMetaState { IsOk() ? EMetaState::Paired : EMetaState::Broken, Hash };
	}
};


// The test seams of a meta read (CAssetRegistry::SetSourceChangedForTest, SetMetaUnreadableForTest): the meta path
// whose every read changed while read, and the one that cannot be read at all (empty: none).
struct SMetaReadFaults
{
	FString KeepsChanging;
	FString Unreadable;
};


// The meta at MountPath of Mount, read race-free (platform::ReadFileChunksStable); null when it changed while read or
// cannot be read, which OutRead tells apart (Changed: written meanwhile, or gone; Failed: no access, an I/O error, a
// cloud file that cannot be fetched). The caller then commits nothing of it.
std::shared_ptr<const SReadMeta> ReadMetaFile (
	const SMount& Mount,
	FStringView MountPath,
	const SMetaReadFaults& Faults,
	platform::EStableRead& OutRead)
{
	OutRead = platform::EStableRead::Failed;
	if (!Faults.KeepsChanging.IsEmpty() && MountPath == Faults.KeepsChanging.View())
	{
		OutRead = platform::EStableRead::Changed;
		return nullptr;
	}
	FStringView mountName;
	FStringView relative;
	const bool bUnreadable = !Faults.Unreadable.IsEmpty() && MountPath == Faults.Unreadable.View();
	if (bUnreadable || !SplitMountPath(MountPath, mountName, relative))
	{
		return nullptr;
	}
	const std::optional<std::filesystem::path> path = Mount.ToAbsolute(relative);
	if (!path.has_value())
	{
		return nullptr;
	}
	FString bytes;
	OutRead = platform::ReadFileChunksStable(*path, [&bytes] (std::span<const uint8> Chunk)
	{
		bytes += FStringView(reinterpret_cast<const char*>(Chunk.data()), Chunk.size());
	});
	if (OutRead != platform::EStableRead::Stable)
	{
		return nullptr;
	}
	auto meta = std::make_shared<SReadMeta>();
	ParseMeta(bytes, meta->Parse);
	meta->Hash = HashMetaBytes(bytes);
	if (meta->IsOk())
	{
		meta->Bytes.assign(
			reinterpret_cast<const uint8*>(bytes.GetData()),
			reinterpret_cast<const uint8*>(bytes.GetData()) + bytes.Len());
	}
	return meta;
}

// The meta of a file whose meta did not change, from the view's METAS copy of its GUID (§5.3: re-evaluation and a
// pinned file's class need the meta's values, never the disk): null when there is no copy whose hash is the file's
// MetaHash, which then reads the file.
std::shared_ptr<const SReadMeta> ReadMetaCopy (const CRegistryView& View, const SStoredFile& Stored)
{
	if (!Stored.Record.IsValid() || Stored.MetaState != EMetaState::Paired)
	{
		return nullptr;
	}
	const std::optional<SMetaCopyView> copy = View.FindMetaCopy(Stored.Guid);
	auto meta = std::make_shared<SReadMeta>();
	if (!copy.has_value() || copy->Hash != Stored.MetaHash || !View.ReadMetaCopyBytes(*copy, meta->Bytes))
	{
		return nullptr;
	}
	ParseMeta(
		FStringView(reinterpret_cast<const char*>(meta->Bytes.data()), static_cast<uint32>(meta->Bytes.size())),
		meta->Parse);
	if (!meta->IsOk() || meta->Parse.Meta.Guid != Stored.Guid)
	{
		return nullptr;
	}
	meta->Hash = copy->Hash;
	meta->bFromCopy = true;
	return meta;
}

/**
 * The last good meta of a record whose meta is Broken or gone (§4.6: a broken meta blocks import until fixed, a lost
 * one never changes identity): the view's METAS copy of the record's meta-given GUID, when this file's meta wrote it
 * and it parses Ok with that GUID. Its hash is not compared with the file's MetaHash, which holds the broken bytes'
 * once a Broken read is committed. Null: none, and a Broken meta then blocks the record's import.
 */
std::shared_ptr<const SReadMeta> ReadLastGoodMeta (
	const CRegistryView& View,
	const SStoredFile& Stored,
	FStringView Path)
{
	if (!HasMetaGivenGuid(Stored, Path))
	{
		return nullptr;
	}
	const std::optional<SMetaCopyView> copy = View.FindMetaCopy(Stored.Guid);
	auto meta = std::make_shared<SReadMeta>();
	if (!copy.has_value() || copy->SourcePath != Path || !View.ReadMetaCopyBytes(*copy, meta->Bytes))
	{
		return nullptr;
	}
	ParseMeta(
		FStringView(reinterpret_cast<const char*>(meta->Bytes.data()), static_cast<uint32>(meta->Bytes.size())),
		meta->Parse);
	if (!meta->IsOk() || meta->Parse.Meta.Guid != Stored.Guid)
	{
		return nullptr;
	}
	meta->Hash = copy->Hash;
	meta->bFromCopy = true;
	return meta;
}

/**
 * The identity state a conversion commits beside a file's record (§5.3, M4): the METAS copy of an Ok meta read from the
 * file, when the view's differs (another hash or source); for a record whose meta-given GUID goes away - its file
 * removed, its GUID changed in place - a tombstone {GUID, last path, hash, identity, time} and the copy's removal, which
 * the store ignores while another live record holds the GUID. A provisional id (HasMetaGivenGuid: PendingMeta, or a
 * new file's Broken meta that salvaged none) is never tombstoned: no meta holds it.
 */
void AppendMetaCopy (const CRegistryView& View, const SReadMeta* Meta, FStringView SourcePath, SRegistryDelta& Delta)
{
	if (Meta == nullptr || !Meta->IsOk() || Meta->bFromCopy)
	{
		return;
	}
	const SGuid& guid = Meta->Parse.Meta.Guid;
	const std::optional<SMetaCopyView> stored = View.FindMetaCopy(guid);
	if (stored.has_value() && stored->Hash == Meta->Hash && stored->SourcePath == SourcePath)
	{
		return;
	}
	Delta.MetaCopies.push_back(SMetaCopy { guid, Meta->Hash, Meta->Bytes, FString(SourcePath) });
}

std::optional<STombstone> MakeTombstone (
	const CRegistryView& View,
	const SStoredFile& Stored,
	FStringView Path,
	int64 Now)
{
	if (!HasMetaGivenGuid(Stored, Path))
	{
		return std::nullopt;
	}
	// Sent whether or not another record holds the GUID (a copy, a dedupe loser re-GUIDed away from its winner): this
	// view may be older than the commit (another mount's pass, another record the same pass removes), so the store
	// decides at commit, against what is live then (RegistryDelta.h).
	SFileData file;
	(void)View.GetFile(Stored.FileRow, file);
	return STombstone { Stored.Guid, FString(Path), file.ContentHash, Stored.Stat.Identity, Now };
}

void AppendLostIdentity (std::optional<STombstone>&& Tombstone, SRegistryDelta& Delta)
{
	if (Tombstone.has_value())
	{
		Delta.MetaCopyRemoves.push_back(Tombstone->Guid);
		Delta.Tombstones.push_back(std::move(*Tombstone));
	}
}

/**
 * The rows of the files at or below each of Folders, by its index: one walk over all files, however many folders there are. None
 * of them may be in another; one that the view does not have, or spells otherwise, has none.
 */
std::vector<std::vector<uint32>> FindFilesBelow (const CRegistryView& View, std::span<const FString> Folders)
{
	struct Interval_D
	{
		MountId Mount = InvalidMountId;
		uint32 Begin = 0u;
		uint32 End = 0u;
		size_t Folder = 0u;
	};
	std::vector<Interval_D> intervals;
	for (size_t i = 0u; i < Folders.size(); ++i)
	{
		const std::optional<uint32> row = View.FindFolder(Folders[i]);
		SFolderData data;
		if (row.has_value() && View.GetFolder(*row, data) && data.MountPath == Folders[i].View())
		{
			intervals.push_back(Interval_D { data.Mount, data.PreorderBegin, data.PreorderEnd, i });
		}
	}
	std::vector<std::vector<uint32>> files(Folders.size());
	if (intervals.empty())
	{
		return files;
	}
	std::sort(intervals.begin(), intervals.end(), [] (const Interval_D& A, const Interval_D& B)
	{
		return A.Mount != B.Mount ? A.Mount < B.Mount : A.Begin < B.Begin;
	});
	const SRegistryTables& tables = GetTables(View);
	View.ForEachFile([&] (uint32 Row)
	{
		const MountId mount = tables.Files.Mount[Row];
		const uint32 at = tables.Folders.PreorderBegin[tables.Files.Folder[Row]];
		const auto next = std::upper_bound(
			intervals.begin(), intervals.end(), at, [mount] (uint32 At, const Interval_D& Interval)
		{
			return mount != Interval.Mount ? mount < Interval.Mount : At < Interval.Begin;
		});
		if (next != intervals.begin() && std::prev(next)->Mount == mount && at < std::prev(next)->End)
		{
			files[std::prev(next)->Folder].push_back(Row);
		}
	});
	return files;
}

/**
 * The tombstones of the records at or below Folders, which go with this delta: one per GUID (two copies of one asset that go
 * together leave the first's); a GUID that is registered again, or that another live record holds, loses it in the store.
 */
void AppendTombstonesBelow (
	const CRegistryView& View,
	std::span<const FString> Folders,
	int64 Now,
	std::set<SGuid>& Tombstoned,
	SRegistryDelta& Delta)
{
	for (const std::vector<uint32>& rows : FindFilesBelow(View, Folders))
	{
		for (const uint32 row : rows)
		{
			SFileData data;
			if (!View.GetFile(row, data) || !data.Record.IsValid() || data.MetaState == EMetaState::PendingMeta)
			{
				continue;
			}
			if (const std::optional<SStoredFile> stored = FindStoredFile(View, data.MountPath); stored.has_value())
			{
				std::optional<STombstone> tombstone = MakeTombstone(View, *stored, data.MountPath, Now);
				if (tombstone.has_value() && Tombstoned.insert(tombstone->Guid).second)
				{
					AppendLostIdentity(std::move(tombstone), Delta);
				}
			}
		}
	}
}

// A record of a file whose meta is gone keeps what its meta gave it (§4.6: a lost meta never changes identity), until
// the lifecycle restores the meta: with no last good copy to take its values from (ReadLastGoodMeta), at least the
// stored consolidated aliases, former paths and former names.
void KeepStoredRedirects (const CRegistryView& View, SRecordId Record, SRecordUpsert& Upsert)
{
	View.ForEachAlias(Record, [&] (const SAssetId& Alias)
	{
		if (Alias.SubId == 0u)
		{
			Upsert.Aliases.push_back(Alias);
		}
	});
	View.ForEachFormerPath(Record, [&] (FStringView FormerPath) { Upsert.FormerPaths.push_back(FString(FormerPath)); });
	Upsert.FormerNames = GetStoredFormerNames(View, Record);
}

/**
 * A record's GUID (§4.1, M4), in order: an Ok meta's; a Broken meta's salvaged one - the stored record's GUID while
 * the broken bytes still name it, else the first in file order (a GUID edited by hand); else the stored record's when
 * a meta gave it, because a lost meta never changes identity; else the provisional id of a file with no meta yet
 * (PendingMeta, or a Broken meta that salvaged none), which never reaches a written meta. A conflict between two
 * Guid: lines keeps the record's own whichever side git wrote first (a rebase puts upstream's first): flipping it
 * would tombstone the GUID the local references name and drop its last good METAS copy, which "keep A, alias B"
 * rebuilds from.
 */
SGuid ChooseRecordGuid (const SReadMeta* Meta, const std::optional<SStoredFile>& Stored, FStringView MountPath)
{
	if (Meta != nullptr && Meta->IsOk())
	{
		return Meta->Parse.Meta.Guid;
	}
	const bool bStoredGiven = Stored.has_value() && HasMetaGivenGuid(*Stored, MountPath);
	if (Meta != nullptr && !Meta->Parse.SalvagedGuids.empty())
	{
		const std::vector<SGuid>& salvaged = Meta->Parse.SalvagedGuids;
		if (bStoredGiven && std::find(salvaged.begin(), salvaged.end(), Stored->Guid) != salvaged.end())
		{
			return Stored->Guid;
		}
		return salvaged.front();
	}
	if (bStoredGiven)
	{
		return Stored->Guid;
	}
	return MakeProvisionalGuid(MountPath);
}

// A meta's own FILES row (EFileClass::Meta): its stat, and its pairing when Columns says (nullopt: keep it). Its content
// is in its MetaHash, so ContentHash stays as it was (zero for a new row).
SFileUpsert MakeMetaRow (FStringView MountPath, const SScanMeta& Meta, std::optional<SFileMetaState> Columns)
{
	SFileUpsert row;
	row.MountPath = FString(MountPath);
	row.Size = Meta.Size;
	row.MTime = Meta.MTime;
	row.Identity = Meta.Identity;
	row.Class = EFileClass::Meta;
	row.Meta = Columns;
	return row;
}


// One file to analyze: what the scan saw, the settings and the folder's scope the conversion resolved.
struct SAnalyzeRequest
{
	FString Path;
	uint32 Mount = 0u;   // index in the mount table
	SEffectiveFileSettings Settings;
	std::shared_ptr<const SScanScope> Scope;
	uint64 Size = 0u;
	int64 MTime = 0;
	platform::SFileIdentity Identity;
	EFileClass Class = EFileClass::Asset;
	bool bContentChanged = false;   // new or changed: a hash Analyze does not compute is zeroed
	uint32 Retries = 0u;
	uint64 Sequence = 0u;                        // the registry's request sequence of this file
	SGuid Guid;                                  // the record's (ChooseRecordGuid)
	std::shared_ptr<const SReadMeta> Meta;       // the file's meta as read for it; null: none (or unreadable)
	std::optional<SFileMetaState> MetaColumns;   // the file row's meta columns to write; nullopt: keep the stored ones
	std::optional<SFileUpsert> MetaRow;          // the meta's own row, committed with the record its values went into
	bool bHadRecord = false;                     // the view held a record of the file
	bool bNewGuid = false;                       // it held none, or one with another GUID
	std::vector<FString> FileRemoves;            // files of the pass this record moved from (ConvertBatch's move pairing)
	std::optional<STombstone> LostIdentity;      // the stored GUID, when the meta gave the record another one
	std::optional<SMetaCopy> MetaCopy;           // METAS: the Ok meta read from the file, when the view's copy differs
	std::vector<SAssetId> KeptAliases;           // a lost meta's: the stored consolidated aliases (KeepStoredRedirects)
	std::vector<FString> KeptFormerPaths;
	std::vector<FString> KeptFormerNames;
};


/**
 * A record whose computed tags and layer-2 validators wait for the registry's main-thread step after its commit (M5
 * decision 11: its type is not bWorkerConstructible, so no worker builds an instance of it): the tree Analyze gathered
 * (upgraders applied), the document and row types, and the pool epoch of the work that made it (a module barrier drops
 * an older one at Discard and asks it again once the barrier is over).
 */
struct SDeferredGather
{
	FString Path;
	reflect::TypeId Type = reflect::InvalidTypeId;
	reflect::TypeId RowType = reflect::InvalidTypeId;
	std::shared_ptr<const reflect::CDataTree> Tree;
	std::shared_ptr<const SScanScope> Scope;   // its folder's rules (the validators' problems take its Validation overrides)
	uint64 Epoch = 0u;
	uint64 Generation = 0u;   // the registry's serial when queued: a newer item of the path supersedes it
};


// One analyzed file's delta: its file row (the stat the scan saw, the hash when Analyze computed one), record and
// Analyze problems.
struct SAnalyzedFile
{
	FString Path;
	uint64 Sequence = 0u;
	SRegistryDelta Delta;
	std::optional<SDeferredGather> Deferred;
};


struct SAnalyzeOutcome
{
	std::vector<SAnalyzedFile> Files;
	std::vector<SAnalyzeRequest> Retry;   // changed while read: again after the settle window
	uint32 Analyzed = 0u;
	uint32 Hashed = 0u;
	uint32 EngineAnalyzed = 0u;
};


// KeepsChanging: a file whose every Analyze reports bSourceChanged (CAssetRegistry::SetSourceChangedForTest; empty:
// none).
// The Types filter of one request's folder, as SAnalyzeContext asks it (the Document importer's routing).
struct STypeFilter
{
	const CRulesEngine* Rules = nullptr;
	const SScanScope* Scope = nullptr;

	static bool IsIncluded (const void* User, reflect::TypeId Type)
	{
		const STypeFilter& filter = *static_cast<const STypeFilter*>(User);
		return filter.Scope == nullptr || filter.Rules->IsTypeIncluded(*filter.Scope, Type);
	}
};


// TreeCache: the parsed documents' binary cache (null: none). View: the registry view the work was issued under, for
// layer-2 validators' lookups (null: none).
SAnalyzeOutcome RunAnalyze (
	std::vector<SAnalyzeRequest>& Requests,
	const CRulesEngine& Rules,
	const CMountTable& Mounts,
	uint32 MaxRetries,
	FStringView KeepsChanging,
	void (*AnalyzeHook)(FStringView MountPath),
	CTreeCache* TreeCache,
	const CRegistryView* View)
{
	SAnalyzeOutcome outcome;
	const reflect::SValidateLookup lookup =
		View != nullptr ? validation::MakeViewLookup(*View) : reflect::SValidateLookup {};
	for (SAnalyzeRequest& request : Requests)
	{
		if (jobs::CWorkerPool::IsCancelled())
		{
			break;
		}
		const SMount& mount = Mounts.GetMounts()[request.Mount];
		std::optional<SAnalyzeInput> input = SAnalyzeInput::FromMount(mount, request.Path);
		if (!input.has_value())
		{
			continue;
		}
		const STypeFilter filter { &Rules, request.Scope.get() };
		SAnalyzeContext context;
		context.FilterUser = &filter;
		context.IsTypeIncluded = &STypeFilter::IsIncluded;
		context.TreeCache = TreeCache;
		context.Lookup = View != nullptr ? &lookup : nullptr;
		context.Mounts = &Mounts;
		input->Context = &context;
		if (AnalyzeHook != nullptr)
		{
			AnalyzeHook(request.Path);   // Core-Test: code of a test module running inside Analyze (SetAnalyzeHookForTest)
		}
		SAnalyzeResult result;
		// The label index's key (a tool importer's Analyze, M9c decision 29) takes the settings' own AnalyzeHash (the cross-piece
		// review's unavailable-1): ConvertBatch folded the folder's analyze filter hash into the request's for the stamp, but the
		// Types filter and Validation act on Analyze's result below (RemoveSubEntries, ApplyValidation) and never on the labels,
		// and with the fold an edit of either - the documented `Validation: { IMP010: Info }` included - missed every labelled
		// record's entry, which emptied it on a machine without the tool. So a tool importer is handed the hash without the fold;
		// every other importer the stamp's, as before (the CSV importer's tree key is the record's stamp, by which the Data
		// Browser reads it).
		const uint64 filterUnfold =
			request.Settings.Importer != nullptr && !GetExternalTool(*request.Settings.Importer).IsEmpty()
				? Rules.GetAnalyzeFilterHash(*request.Scope)
				: 0u;
		request.Settings.Settings.AnalyzeHash ^= filterUnfold;
		(void)AnalyzeFile(*input, request.Settings, result);
		request.Settings.Settings.AnalyzeHash ^= filterUnfold;   // the stamp's again
		result.bSourceChanged = result.bSourceChanged || (!KeepsChanging.IsEmpty() && request.Path == KeepsChanging);
		++outcome.Analyzed;
		outcome.EngineAnalyzed += mount.Kind == EMountKind::Engine ? 1u : 0u;
		if (result.bSourceChanged && request.Retries < MaxRetries)
		{
			++request.Retries;
			outcome.Retry.push_back(std::move(request));
			continue;
		}
		if (result.bSourceChanged)
		{
			result.Status = EImportStatus::AnalyzeFailed;
			result.ContentHash.reset();
			SDiagnostic diagnostic;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Subject = request.Path;
			diagnostic.File = input->SourceFile;
			diagnostic.Message = FString::Format(
				"the file kept changing while it was read ({} attempts); it is analyzed again when it changes",
				MaxRetries + 1u);
			result.Diagnostics.push_back(std::move(diagnostic));
		}
		outcome.Hashed += result.ContentHash.has_value() ? 1u : 0u;

		// Type and Label selectors see the record's type now (their rules may set cook rule, chunk and labels, never
		// the importer or an Analyze-relevant setting, so the stamp stays the request's).
		const SScanScope& scope = *request.Scope;
		const SAssetMeta* meta = request.Meta != nullptr ? request.Meta->GetValues() : nullptr;
		SEffectiveFileSettings settings =
			Rules.ResolveFile(scope, request.Path, SFileFacts { result.Type, meta }, false);
		if (settings.Importer != request.Settings.Importer)
		{
			settings = request.Settings;
		}
		settings.Settings.AnalyzeHash = request.Settings.Settings.AnalyzeHash;   // with the filter hash ConvertBatch folded in
		const bool bTypeIncluded = Rules.IsTypeIncluded(scope, result.Type);
		const bool bLabelsUnknown = AreLabelsUnknown(result);   // before the filter, which may remove labels Analyze knew
		RemoveSubEntries(
			result, request.Path, [&] (reflect::TypeId Type) { return Rules.IsTypeIncluded(scope, Type); });
		std::optional<SDeferredGather> deferred;
		if (result.bComputedTagsDeferred && result.DeferredTree != nullptr && bTypeIncluded)
		{
			deferred = SDeferredGather {
				request.Path, result.Type, result.DeferredRowType, std::move(result.DeferredTree), request.Scope
			};
		}
		if (meta != nullptr)
		{
			ApplySubAssetOverrides(result, *input, *meta, Rules.GetMetaProvenance(scope, request.Path), bLabelsUnknown);
		}
		for (SDiagnostic& diagnostic : result.Diagnostics)
		{
			Rules.ApplyValidation(scope, diagnostic);
		}

		SAnalyzedFile& file = outcome.Files.emplace_back();
		file.Path = request.Path;
		file.Sequence = request.Sequence;
		file.Deferred = std::move(deferred);
		file.Delta.FileRemoves = request.FileRemoves;   // a move: removed in the commit that adds it
		// The file's new stat goes in with its record, never before it (ConvertBatch leaves it out of the conversion
		// for a file that has a record): a pass cut short before this delta leaves the stat the old record was made
		// from, so the next scan finds the file changed and analyzes it again.
		SFileUpsert row;
		row.MountPath = request.Path;
		row.Size = request.Size;
		row.MTime = request.MTime;
		row.Identity = request.Identity;
		if (result.ContentHash.has_value())
		{
			row.ContentHash = result.ContentHash;
		}
		else if (request.bContentChanged)
		{
			row.ContentHash = hash::SContentHash {};   // changed, not hashed (hashes are lazy, §5.4 step 5)
		}
		row.Class = bTypeIncluded ? request.Class : EFileClass::Excluded;
		row.Meta = request.MetaColumns;
		file.Delta.FileUpserts.push_back(std::move(row));
		if (request.MetaRow.has_value())
		{
			file.Delta.FileUpserts.push_back(std::move(*request.MetaRow));
		}
		AppendRecordUpsert(std::move(result), settings, request.Path, file.Delta, request.Guid, meta);
		SRecordUpsert& record = file.Delta.RecordUpserts.back();
		if (!bTypeIncluded)
		{
			record.Flags |= ERecordFlags::TypeExcluded;
		}
		if (meta == nullptr)
		{
			record.Aliases.insert(record.Aliases.end(), request.KeptAliases.begin(), request.KeptAliases.end());
			record.FormerPaths = std::move(request.KeptFormerPaths);
			record.FormerNames = std::move(request.KeptFormerNames);
		}
		AppendLostIdentity(std::move(request.LostIdentity), file.Delta);
		if (request.MetaCopy.has_value())
		{
			file.Delta.MetaCopies.push_back(std::move(*request.MetaCopy));
		}
	}
	return outcome;
}


// The folders of a pass whose RULE002 is recomputed once its deltas are committed: the files the scan classified
// Unclaimed there, with their quiet flags.
struct SUnclaimedFolder
{
	FString Path;
	std::shared_ptr<const SScanScope> Scope;
	std::vector<std::pair<FString, bool>> Candidates;
};


/**
 * RULE002 for a pass's folders, once companions are known (§3.5.2): the Unclaimed lists that changed. Reads only an
 * acquired view (every delta of the pass committed) and the folders' immutable scopes, so it runs on a worker.
 */
SRegistryDelta MakeUnclaimedDelta (
	const CRegistryView& View,
	const CRulesEngine& Rules,
	std::span<const SUnclaimedFolder> Folders)
{
	SRegistryDelta delta;
	std::vector<SUnclaimedFile> files;
	for (const SUnclaimedFolder& folder : Folders)
	{
		files.clear();
		for (const auto& [path, bQuiet] : folder.Candidates)
		{
			const std::optional<SStoredFile> stored = FindStoredFile(View, path);
			if (stored.has_value() && stored->Class == EFileClass::Unclaimed)
			{
				files.push_back(SUnclaimedFile { path.View(), bQuiet });
			}
		}
		std::vector<SDiagnostic> diagnostics = ReportUnclaimedFiles(files);
		for (SDiagnostic& diagnostic : diagnostics)
		{
			if (folder.Scope != nullptr)
			{
				Rules.ApplyValidation(*folder.Scope, diagnostic);
			}
		}
		// Only a list that changed is set: a warm start rewrites nothing.
		std::vector<SDiagnostic> stored;
		View.ForEachDiagnosticAt(folder.Path, [&] (EProblemSource Source, const SDiagnostic& Diagnostic)
		{
			if (Source == EProblemSource::Unclaimed)
			{
				stored.push_back(Diagnostic);
			}
		});
		if (stored != diagnostics)
		{
			delta.Problems.push_back(SProblemsSet { folder.Path, EProblemSource::Unclaimed, std::move(diagnostics) });
		}
	}
	return delta;
}


struct SUnclaimedJob
{
	std::shared_ptr<const CRegistryView> View;
	std::vector<SUnclaimedFolder> Folders;
	SRegistryDelta Delta;
	double Milliseconds = 0.0;
};


// Files (or folders) per conversion delta: a pass of a whole mount is committed in pieces, each well inside a frame's
// commit budget (FrameBudgetMs), never in one delta.
constexpr uint32 ConversionDeltaFiles = 256u;


struct SConversion
{
	// In commit order: the removals first, then the new folders, then the files' rows and records in batch order
	// (each file's in one delta), the subtree's Scan and Rules problems in the last.
	std::vector<SRegistryDelta> Deltas;
	// The RULEFILES rows the batch changed (the mount's Config/Assets.yml included): committed last, with RULE002,
	// once every record they cover is committed (CheckPassDone), never by a pass cut short.
	SRegistryDelta RuleFiles;
	std::vector<SAnalyzeRequest> Analyze;
	std::vector<SUnclaimedFolder> Folders;
	std::vector<FString> RemovedFolders;
	std::vector<FString> RemovedFiles;
	// Of RemovedFolders, those with files that go only with the records of their new files (Analyze's FileRemoves): they are in no
	// delta, and go when every Analyze of the pass is committed (CheckPassDone).
	std::vector<FString> MovedFolders;
	bool bMovesAssets = false;   // the view has an asset elsewhere that the batch found at a new place
	// The files left out because their meta changed while it was read, by path: read again after the settle window,
	// in the same pass (SImpl::OnConverted), so a host without a watcher still reads them in this run.
	std::vector<FString> MetaChanged;
	FString Root;   // the batch's root
	uint32 ReEvaluated = 0u;
	uint32 MetasRead = 0u;
	bool bRuleFilesChanged = false;
	double Milliseconds = 0.0;
};


struct SConvertInput
{
	SScanBatch Batch;
	std::shared_ptr<const CRegistryView> View;   // the view the scan compared against
	const CRulesEngine* Rules = nullptr;
	const SMount* Mount = nullptr;
	jobs::CWorkerPool* Pool = nullptr;   // the files are decided in chunks on it
	uint32 MountIndex = 0u;
	bool bReEvaluateAll = false;   // the mount's chain changed (mount file, engine file, RulesBasis)
	// A scan of the mount root: the RulesHash of the mount's Config/Assets.yml the scan's scopes were made with, whose
	// RULEFILES row goes into the same delta as the records it re-evaluates.
	std::optional<uint64> MountRulesHash;
	SMetaReadFaults MetaFaults;   // the test seams
	// The files whose meta changed while read on every try so far (SourceChangedRetries): a change on this read is an
	// error on the meta, "kept changing", rather than one more retry.
	FStringSet MetaRetriesUsedUp;
	uint32 MetaReadAttempts = 1u;   // the reads that makes, for the error's text
	// A re-conversion's files whose metas changed while read: worked on as a dirty rule chain's are, so their metas are
	// read again though nothing else changed. The pass's first conversion skipped them, so they missed what it did (a
	// bReEvaluateAll, which the re-conversion does not repeat for the rest of its subtree).
	FStringSet ForceConvert;
	// Files analyzed whatever changed (CAssetRegistry::RequestAnalyze: a reader's derived data of them went missing).
	FStringSet ForceAnalyze;
};


/**
 * A scan batch as deltas of bounded size and the work that follows them (the header comment's step 2). Reads only
 * the view the scan compared against and the immutable rules scopes the batch carries, so it runs on a worker.
 */
SConversion ConvertBatch (SConvertInput& In)
{
	const uint64 start = platform::ReadTimestamp();
	SConversion out;
	SScanBatch& batch = In.Batch;
	const CRegistryView& view = *In.View;
	const int64 now = GetFileTimeNow();   // the removal time of the tombstones this batch writes
	const CRulesEngine& rules = *In.Rules;
	const SMount& mount = *In.Mount;
	const FString& root = batch.RootMountPath;
	out.Root = root;
	const std::span<const FString> failed = batch.FailedFolders;
	SRegistryDelta& ruleFiles = out.RuleFiles;
	std::vector<SFolderUpsert> folderUpserts;

	if (In.MountRulesHash.has_value() && *In.MountRulesHash != GetStoredMountRulesHash(view, mount.Name))
	{
		out.bRuleFilesChanged = true;
		if (*In.MountRulesHash != 0u)
		{
			ruleFiles.RuleFileUpserts.push_back(SRuleFileUpsert { mount.Name, FString(), *In.MountRulesHash });
		}
		else
		{
			ruleFiles.RuleFileRemoves.push_back(SRuleFileUpsert { mount.Name, FString(), 0u });
		}
	}

	// Folders: rows the view lacks, RULEFILES rows, and which folders' rule chains changed (inherited downwards).
	std::vector<uint8> dirty(batch.Folders.size(), uint8(0));
	size_t knownFolders = 0u;   // batch folders the view holds (byte-exact)
	TStringMap<std::shared_ptr<const SScanScope>> scopeOf;
	FStringSet batchFolders;
	scopeOf.reserve(batch.Folders.size());
	batchFolders.reserve(batch.Folders.size());
	for (uint32 i = 0u; i < batch.Folders.size(); ++i)
	{
		const SScanFolder& folder = batch.Folders[i];
		batchFolders.insert(folder.MountPath);
		scopeOf.emplace(folder.MountPath, folder.Scope);
		const bool bParentDirty = folder.Parent != ~0u && dirty[folder.Parent] != 0u;
		if (IsAtOrBelowAny(folder.MountPath, failed))
		{
			dirty[i] = bParentDirty ? 1u : 0u;   // what is known at or below a failed folder stays
			continue;
		}
		uint64 storedHash = 0u;
		if (const std::optional<uint32> row = view.FindRuleFile(mount.Name, folder.MountPath); row.has_value())
		{
			SRuleFileData data;
			storedHash = view.GetRuleFile(*row, data) ? data.RulesHash : 0u;
		}
		const uint64 hash = folder.bHasRuleFile ? folder.RulesHash : 0u;
		if (hash != storedHash)
		{
			out.bRuleFilesChanged = true;
			if (hash != 0u)
			{
				ruleFiles.RuleFileUpserts.push_back(SRuleFileUpsert { mount.Name, folder.MountPath, hash });
			}
			else
			{
				ruleFiles.RuleFileRemoves.push_back(SRuleFileUpsert { mount.Name, folder.MountPath, 0u });
			}
		}
		dirty[i] = (In.bReEvaluateAll || hash != storedHash || bParentDirty) ? 1u : 0u;

		bool bKnown = false;
		if (const std::optional<uint32> row = view.FindFolder(folder.MountPath); row.has_value())
		{
			SFolderData data;
			bKnown = view.GetFolder(*row, data) && data.MountPath == folder.MountPath.View();
		}
		if (!bKnown)
		{
			folderUpserts.push_back(SFolderUpsert { folder.MountPath });
		}
		knownFolders += bKnown ? 1u : 0u;
		out.Folders.push_back(SUnclaimedFolder { folder.MountPath, folder.Scope, {} });
	}

	// Files, in chunks on the pool (each file's decision reads only the view and its folder's scope); the chunks'
	// results are joined in batch order into one delta per ConversionDeltaFiles files of the batch, so the deltas are
	// the same whatever the thread count.
	std::vector<uint32> unclaimedFolderOf(batch.Folders.size(), ~0u);   // batch folder -> index in out.Folders
	for (uint32 i = 0u, next = 0u; i < batch.Folders.size(); ++i)
	{
		if (next < out.Folders.size() && out.Folders[next].Path == batch.Folders[i].MountPath)
		{
			unclaimedFolderOf[i] = next++;
		}
	}
	struct SChunkOut
	{
		uint32 FirstPart = 0u;               // Parts[i] is the batch's delta FirstPart + i
		std::vector<SRegistryDelta> Parts;   // file rows, record removals and upserts
		std::vector<SAnalyzeRequest> Analyze;
		std::vector<std::pair<SGuid, uint32>> NewGuids;     // of file indices whose record gets another GUID in Parts
		std::vector<std::pair<uint32, uint32>> Unclaimed;   // (index in out.Folders, file index)
		uint32 ReEvaluated = 0u;
		uint32 MetasRead = 0u;
		uint32 Known = 0u;                      // files and metas the view holds (byte-exact)
		std::vector<FString> MetaChanged;       // SConversion::MetaChanged
		std::vector<SDiagnostic> Diagnostics;   // a meta unreadable or that kept changing (source Scan)
	};
	std::vector<FString> paths(batch.Files.size());
	// Each file's meta (SScanMeta::SourceFile): the one spelled byte-exact wins when a case-sensitive folder holds two that
	// fold to its name; a meta no file takes is converted on its own below (an orphan, or one whose source is excluded).
	std::vector<uint32> metaOfFile(batch.Files.size(), ~0u);
	std::vector<FString> metaPaths(batch.Metas.size());
	for (const bool bExact : { true, false })
	{
		for (uint32 m = 0u; m < batch.Metas.size(); ++m)
		{
			const SScanMeta& meta = batch.Metas[m];
			if (meta.SourceFile == ~0u || metaOfFile[meta.SourceFile] != ~0u)
			{
				continue;
			}
			const bool bSpelledExactly = GetMetaSource(meta.Name) == batch.Files[meta.SourceFile].Name.View()
				&& meta.Name.View().EndsWith(FStringView(MetaFileSuffix));
			if (bSpelledExactly == bExact)
			{
				metaOfFile[meta.SourceFile] = m;
			}
		}
	}
	const std::vector<SChunkRange> chunks = SplitIntoChunks(In.Pool, static_cast<uint32>(batch.Files.size()), 256u);
	std::vector<SChunkOut> chunkOuts(chunks.size());
	RunChunks(In.Pool, chunks, [&] (uint32 Chunk, uint32 Begin, uint32 End)
	{
		SChunkOut& chunkOut = chunkOuts[Chunk];
		CToolTerms toolTerms;
		chunkOut.FirstPart = Begin / ConversionDeltaFiles;
		chunkOut.Parts.resize(End > Begin ? (End - 1u) / ConversionDeltaFiles - chunkOut.FirstPart + 1u : 0u);
		for (uint32 index = Begin; index < End; ++index)
		{
			SRegistryDelta& part = chunkOut.Parts[index / ConversionDeltaFiles - chunkOut.FirstPart];
			const SScanFile& file = batch.Files[index];
			const SScanFolder& folder = batch.Folders[file.Folder];
			paths[index] = MakeChildMountPath(folder.MountPath, file.Name);
			const FString& path = paths[index];
			const bool bForceAnalyze = In.ForceAnalyze.contains(path);
			const bool bDirty = dirty[file.Folder] != 0u || In.ForceConvert.contains(path) || bForceAnalyze;
			if (file.Verdict.Class == EFileClass::Unclaimed && unclaimedFolderOf[file.Folder] != ~0u)
			{
				chunkOut.Unclaimed.emplace_back(unclaimedFolderOf[file.Folder], index);
			}
			const std::optional<SStoredFile> stored = FindStoredFile(view, path);
			chunkOut.Known += stored.has_value() ? 1u : 0u;
			// The scan's Unchanged test (ScanTypes.h), against the view.
			const EScanFileState state = ClassifyKnown(
				stored.has_value() ? std::optional<SKnownFile>(stored->Stat) : std::nullopt, file.Size, file.MTime,
				file.Identity);
			const bool bHasRecord = stored.has_value() && stored->Record.IsValid();
			bool bContentChanged = state == EScanFileState::New || state == EScanFileState::Changed;
			const bool bStatChanged = state != EScanFileState::Unchanged;
			// A record that waits for its type (pending) is StaleTags by the store's mark: it binds when the type registers
			// (OnModuleLoaded), and an Analyze without the type would lose the tags it keeps. A change of its file or
			// stamp still analyzes it.
			const bool bStale =
				bHasRecord && HasAnyFlags(stored->Flags, ERecordFlags::StaleTags) && !stored->bPendingType;
			const bool bTypeExcluded = bHasRecord && HasAnyFlags(stored->Flags, ERecordFlags::TypeExcluded);
			// The scan's verdict knows no meta: a meta's Importer pin can make the stored class differ from it, which the
			// meta read below decides.
			const bool bVerdictDiffers = stored.has_value() && stored->BaseClass != file.Verdict.Class
				&& !(bTypeExcluded && stored->BaseClass == EFileClass::Excluded);
			const bool bMissingRecord =
				stored.has_value() && !bHasRecord && file.Verdict.Class != EFileClass::Unclaimed;

			// Its meta: a FILES row of its own, compared like the file; its bytes are read only when it changed or when
			// the file is worked on and needs its values (§5.4: an unchanged meta of an unchanged file is never opened). Another
			// file in its place is a change whatever its size and time: nearly all metas have one size, a checkout writes many
			// within one tick of the clock, and an asset would keep the GUID of the one that had its name before.
			const uint32 metaIndex = metaOfFile[index];
			const SScanMeta* meta = metaIndex != ~0u ? &batch.Metas[metaIndex] : nullptr;
			std::optional<SStoredFile> storedMeta;
			EScanFileState metaState = EScanFileState::Unchanged;
			if (meta != nullptr)
			{
				metaPaths[metaIndex] = MakeChildMountPath(folder.MountPath, meta->Name);
				storedMeta = FindStoredFile(view, metaPaths[metaIndex]);
				chunkOut.Known += storedMeta.has_value() ? 1u : 0u;
				metaState = ClassifyKnown(
					storedMeta.has_value() ? std::optional<SKnownFile>(storedMeta->Stat) : std::nullopt, meta->Size,
					meta->MTime, meta->Identity);
			}
			const bool bMetaBytesChanged = meta != nullptr && metaState != EScanFileState::Unchanged;
			// M9c decision 38: last, so only a file that would take the fast path pays for it - a record of an importer that runs
			// an external tool, analyzed with the tool's other availability (or ImporterUnavailable while the tool is still
			// missing: unavailable-2), takes the slow path, where its stamp's tool term analyzes it again: a scan re-analyzes
			// such a file when its tool appears or goes, or is missing for another reason, and no other file.
			if (!bStatChanged && stored.has_value() && !bDirty && !bStale && !bVerdictDiffers && !bMissingRecord
				&& !bMetaBytesChanged && !toolTerms.Differs(*stored))
			{
				continue;   // unchanged file, unchanged meta, unchanged rule chain: nothing to do (the warm start's path)
			}

			std::shared_ptr<const SReadMeta> read;
			if (meta != nullptr)
			{
				// An unchanged meta's values from the view's METAS copy (a rule-chain change, a pinned file's class); a
				// changed one, or one with no verified copy, from the file.
				if (!bMetaBytesChanged && storedMeta.has_value() && stored.has_value())
				{
					read = ReadMetaCopy(view, *stored);
				}
				platform::EStableRead outcome = platform::EStableRead::Stable;
				if (read == nullptr)
				{
					read = ReadMetaFile(mount, metaPaths[metaIndex], In.MetaFaults, outcome);
					++chunkOut.MetasRead;
				}
				if (read == nullptr)
				{
					/**
					 * Changed while read (git or an editor writing it) or not opened: nothing of the file this pass, so
					 * its stored row and record stand, and no record is made without its meta (a provisional id, no
					 * Importer pin, a stamp the next read changes); its row keeps the stat of the last read. A change is
					 * read again after the settle window in this pass, up to SourceChangedRetries times, then reported. A
					 * meta that cannot be opened (no access, an I/O error, a cloud file not fetched) is reported at once:
					 * no event follows it, and every scan fails alike. The error is a Scan problem of this subtree, so
					 * the scan that reads the meta clears it.
					 */
					const FString& metaPath = metaPaths[metaIndex];
					if (outcome == platform::EStableRead::Changed && !In.MetaRetriesUsedUp.contains(path))
					{
						chunkOut.MetaChanged.push_back(path);
						continue;
					}
					SDiagnostic& error = chunkOut.Diagnostics.emplace_back();
					error.Severity = ESeverity::Error;
					error.Subject = metaPath;
					const FStringView leaf = GetMountPathLeaf(path);
					const FString what = bHasRecord
						? FString::Format("'{}' keeps what was registered of it", leaf)
						: FString::Format("'{}' is not registered", leaf);
					error.Message = outcome == platform::EStableRead::Changed
						? FString::Format(
							"the meta kept changing while it was read ({} attempts): {} until it settles",
							In.MetaReadAttempts, what)
						: FString::Format(
							"cannot read the meta (check its permissions, or fetch it if it is a cloud file): {} until "
							"it can be read",
							what);
					continue;
				}
			}
			const std::optional<SFileMetaState> metaColumns =
				read != nullptr ? std::optional<SFileMetaState>(read->GetColumns()) : std::nullopt;
			const SGuid guid = ChooseRecordGuid(read.get(), stored, path);
			// Another file, and by its meta another asset, as after two swapped their names: nothing that is known of the content
			// that was here is true of it.
			bContentChanged =
				bContentChanged || (state == EScanFileState::IdentityChanged && bHasRecord && stored->Guid != guid);
			// A Broken meta's values, and a lost one's, are its last good meta's while the record keeps the identity
			// that meta gave it (§4.6): its Importer pin, Settings, Targets, Cook, Chunk, Labels and SubAssets, never the
			// rules' alone. The read's columns stay Broken with the broken bytes' hash, and the copy is never replaced.
			if (bHasRecord && guid == stored->Guid && (read == nullptr || !read->IsOk()))
			{
				std::shared_ptr<const SReadMeta> lastGood = ReadLastGoodMeta(view, *stored, path);
				if (lastGood != nullptr)
				{
					if (read == nullptr)
					{
						read = std::move(lastGood);
					}
					else
					{
						auto broken = std::make_shared<SReadMeta>(*read);
						broken->LastGood = std::move(lastGood);
						read = std::move(broken);
					}
				}
			}
			const SAssetMeta* metaValues = read != nullptr ? read->GetValues() : nullptr;
			// The meta's row goes with what used its values: an unreadable meta commits nothing, so it is read again.
			std::optional<SFileUpsert> metaRow;
			if (meta != nullptr
				&& (metaState != EScanFileState::Unchanged || storedMeta->MetaState != metaColumns->State
					|| storedMeta->MetaHash != metaColumns->Hash || storedMeta->BaseClass != EFileClass::Meta))
			{
				metaRow = MakeMetaRow(metaPaths[metaIndex], *meta, metaColumns);
			}
			const auto addMetaRow = [&]
			{
				if (metaRow.has_value())
				{
					part.FileUpserts.push_back(std::move(*metaRow));
					metaRow.reset();
				}
			};
			if (metaColumns.has_value() && metaValues == nullptr && bHasRecord && HasMetaGivenGuid(*stored, path))
			{
				/**
				 * Import blocked until the meta is fixed (§4.6): a Broken meta with no last good copy leaves the record
				 * as its last good meta made it - neither analyzed nor re-evaluated nor removed under the rules alone.
				 * Only the meta's columns go in, beside the stored stat, so a content change made meanwhile is still a
				 * change once the meta is fixed. A GUID the broken bytes name instead of the record's (edited by hand)
				 * still replaces it, with the record's stored values, and tombstones the old one. A PendingMeta
				 * record holds a provisional id, which no meta gave, and is resolved under the rules as before. A file
				 * first seen with a broken meta is registered once with the rules' values (it has no record yet); from
				 * then on it is a Broken record with a GUID its meta gave and no copy, which MetaState cannot tell from
				 * a once-Paired one, so it is blocked here like any other: a later rule edit reaches it only once the
				 * meta is fixed.
				 */
				if (stored->MetaState != metaColumns->State || stored->MetaHash != metaColumns->Hash)
				{
					SFileUpsert& row = part.FileUpserts.emplace_back();
					row.MountPath = path;
					row.Size = stored->Stat.Size;
					row.MTime = stored->Stat.MTime;
					row.Identity = stored->Stat.Identity;
					row.Class = stored->BaseClass;
					row.Meta = metaColumns;
				}
				addMetaRow();
				if (stored->Guid != guid)
				{
					SRecordUpsert upsert = MakeRecordUpsertFromView(view, stored->Record);
					upsert.Guid = guid;
					for (SAssetId& alias : upsert.Aliases)
					{
						alias.Guid = alias.SubId != 0u ? guid : alias.Guid;   // a renamed sub-asset's alias: the record's id
					}
					AppendLostIdentity(MakeTombstone(view, *stored, path, now), part);
					part.RecordUpserts.push_back(std::move(upsert));
					chunkOut.NewGuids.emplace_back(guid, index);
				}
				continue;
			}

			const SScanScope& scope = *folder.Scope;
			const SFileFacts facts { bHasRecord ? stored->Type : reflect::InvalidTypeId, metaValues };
			SEffectiveFileSettings settings = rules.ResolveFile(scope, path, facts, false);
			// The stamp covers what filters Analyze's result too (the Types filter of its sub-entries, Validation of its
			// problems: GetAnalyzeFilterHash), so an edit of either analyzes the scope's files again rather than leaving
			// their records filtered by the old lists. Nothing filtered: 0, the stamp of the settings alone.
			settings.Settings.AnalyzeHash ^= rules.GetAnalyzeFilterHash(scope);
			const bool bTypeIncluded = !bHasRecord || rules.IsTypeIncluded(scope, stored->Type);
			const EFileClass fileClass = bTypeIncluded ? settings.Class : EFileClass::Excluded;
			const bool bClassDiffers = stored.has_value() && stored->BaseClass != fileClass;
			const bool bMetaColumnsDiffer = metaColumns.has_value()
				&& (!stored.has_value() || stored->MetaState != metaColumns->State
					|| stored->MetaHash != metaColumns->Hash);
			const bool bRowChanged = !stored.has_value() || bStatChanged || bClassDiffers || bMetaColumnsDiffer;
			const auto addRow = [&]
			{
				SFileUpsert& row = part.FileUpserts.emplace_back();
				row.MountPath = path;
				row.Size = file.Size;
				row.MTime = file.MTime;
				row.Identity = file.Identity;
				if (!stored.has_value() || bContentChanged)
				{
					row.ContentHash = hash::SContentHash {};   // changed, not hashed (hashes are lazy, §5.4 step 5)
				}
				row.Class = fileClass;
				row.Meta = metaColumns;
			};

			const SImporterDesc* importer = settings.Importer;
			if (importer == nullptr || settings.Class == EFileClass::Excluded
				|| settings.Class == EFileClass::Unclaimed)
			{
				if (bRowChanged)
				{
					addRow();
				}
				addMetaRow();
				if (bHasRecord)
				{
					part.RecordRemoves.push_back(path);   // its importer went away (Importers.Exclude, a rule)
					if (HasMetaGivenGuid(*stored, path))
					{
						part.MetaCopyRemoves.push_back(stored->Guid);   // unless another record holds it; the meta stays on disk
					}
				}
				continue;
			}
			const uint64 stamp = MakeRecordAnalyzeStamp(*importer, settings.Settings.AnalyzeHash);
			const bool bAnalyze = !bHasRecord || bContentChanged || bStale || bForceAnalyze
				|| stored->AnalyzeStamp != stamp || stored->Importer != importer->Name.View();
			if (bAnalyze)
			{
				// A file with a record gets its new row with its Analyze result (RunAnalyze), so what is persisted never
				// pairs a new stat with the old record; a file without one gets it now (the next scan analyzes a file
				// that has no record whatever its row says).
				if (bRowChanged && !bHasRecord)
				{
					addRow();
				}
				SAnalyzeRequest& request = chunkOut.Analyze.emplace_back();
				request.Path = path;
				request.Mount = In.MountIndex;
				request.Class = settings.Class;
				request.Settings = std::move(settings);
				request.Scope = folder.Scope;
				request.Size = file.Size;
				request.MTime = file.MTime;
				request.Identity = file.Identity;
				request.bContentChanged = !stored.has_value() || bContentChanged;
				request.bHadRecord = bHasRecord;
				request.bNewGuid = !bHasRecord || stored->Guid != guid;
				request.Guid = guid;
				if (bHasRecord && stored->Guid != guid)
				{
					request.LostIdentity = MakeTombstone(view, *stored, path, now);
				}
				if (read != nullptr && read->IsOk() && !read->bFromCopy)
				{
					SRegistryDelta copies;
					AppendMetaCopy(view, read.get(), path, copies);
					if (!copies.MetaCopies.empty())
					{
						request.MetaCopy = std::move(copies.MetaCopies.front());
					}
				}
				if (metaValues == nullptr && bHasRecord && HasMetaGivenGuid(*stored, path))
				{
					SRecordUpsert kept;
					KeepStoredRedirects(view, stored->Record, kept);
					request.KeptAliases = std::move(kept.Aliases);
					request.KeptFormerPaths = std::move(kept.FormerPaths);
					request.KeptFormerNames = std::move(kept.FormerNames);
				}
				request.Meta = std::move(read);
				request.MetaColumns = metaColumns;
				request.MetaRow = std::move(metaRow);
				continue;
			}
			if (bRowChanged)
			{
				addRow();
			}
			addMetaRow();
			AppendMetaCopy(view, read.get(), path, part);
			if (bDirty || bClassDiffers || bMetaBytesChanged)
			{
				// Re-evaluated in memory: the rules' and the meta's outputs, and the meta's GUID, against the record.
				++chunkOut.ReEvaluated;
				const ERecordFlags flags = (stored->Flags & ~ERecordFlags::TypeExcluded)
					| (bTypeIncluded ? ERecordFlags::None : ERecordFlags::TypeExcluded);
				if (RuleOutputsDiffer(view, stored->Record, settings, flags) || stored->Guid != guid
					|| (metaValues != nullptr && MetaRedirectsDiffer(view, stored->Record, *metaValues)))
				{
					SRecordUpsert upsert = MakeRecordUpsertFromView(view, stored->Record, settings, flags);
					upsert.Guid = guid;
					if (metaValues != nullptr)
					{
						SetMetaRedirects(upsert, *metaValues);
					}
					else
					{
						for (SAssetId& alias : upsert.Aliases)
						{
							alias.Guid = alias.SubId != 0u ? guid : alias.Guid;   // a renamed sub-asset's alias names its record's id
						}
					}
					if (stored->Guid != guid)
					{
						AppendLostIdentity(MakeTombstone(view, *stored, path, now), part);
						chunkOut.NewGuids.emplace_back(guid, index);
					}
					part.RecordUpserts.push_back(std::move(upsert));
				}
			}
		}
	});
	uint32 knownFiles = 0u;
	std::vector<std::pair<SGuid, uint32>> newGuids;
	std::vector<SRegistryDelta> fileDeltas((batch.Files.size() + ConversionDeltaFiles - 1u) / ConversionDeltaFiles);
	for (SChunkOut& chunkOut : chunkOuts)
	{
		for (uint32 i = 0u; i < chunkOut.Parts.size(); ++i)
		{
			MergeDelta(fileDeltas[chunkOut.FirstPart + i], std::move(chunkOut.Parts[i]));
		}
		AppendMoved(out.Analyze, chunkOut.Analyze);
		AppendMoved(newGuids, chunkOut.NewGuids);
		for (const auto& [folder, file] : chunkOut.Unclaimed)
		{
			out.Folders[folder].Candidates.emplace_back(paths[file], batch.Files[file].Verdict.bQuiet);
		}
		out.ReEvaluated += chunkOut.ReEvaluated;
		AppendMoved(out.MetaChanged, chunkOut.MetaChanged);
		AppendMoved(batch.Diagnostics, chunkOut.Diagnostics);   // the subtree's Scan problems, below
		out.MetasRead += chunkOut.MetasRead;
		knownFiles += chunkOut.Known;
	}

	// The metas no file of the batch took: orphans, and metas of files the rules exclude. Their rows keep their stat and
	// say Orphan; their bytes are not read (the lifecycle reads the few it needs).
	SRegistryDelta orphanMetas;
	for (uint32 m = 0u; m < batch.Metas.size(); ++m)
	{
		const SScanMeta& meta = batch.Metas[m];
		if (meta.SourceFile != ~0u && metaOfFile[meta.SourceFile] == m)
		{
			continue;
		}
		metaPaths[m] = MakeChildMountPath(batch.Folders[meta.Folder].MountPath, meta.Name);
		const std::optional<SStoredFile> stored = FindStoredFile(view, metaPaths[m]);
		knownFiles += stored.has_value() ? 1u : 0u;
		const EScanFileState state = ClassifyKnown(
			stored.has_value() ? std::optional<SKnownFile>(stored->Stat) : std::nullopt, meta.Size, meta.MTime,
			meta.Identity);
		const bool bBytesChanged = state != EScanFileState::Unchanged;
		const SFileMetaState columns {
			EMetaState::Orphan, bBytesChanged || !stored.has_value() ? 0u : stored->MetaHash
		};
		if (state != EScanFileState::Unchanged || stored->BaseClass != EFileClass::Meta
			|| stored->MetaState != columns.State || stored->MetaHash != columns.Hash)
		{
			orphanMetas.FileUpserts.push_back(MakeMetaRow(metaPaths[m], meta, columns));
		}
	}

	// Removals: what the view knows at or below the root that the batch does not hold, outside failed folders. Every
	// batch entry the view knows is a distinct row below the root, so when the counts agree nothing is gone and the
	// lists are not compared (a warm start).
	SFolderData rootData;
	const std::optional<uint32> rootRow = view.FindFolder(root);
	if (rootRow.has_value() && view.GetFolder(*rootRow, rootData) && rootData.MountPath == root.View()
		&& !IsAtOrBelowAny(root, failed))
	{
		std::vector<uint32> folderRows;
		view.ForEachFolder([&] (uint32 Row)
		{
			SFolderData data;
			if (view.GetFolder(Row, data) && data.Mount == rootData.Mount
				&& data.PreorderBegin >= rootData.PreorderBegin && data.PreorderBegin < rootData.PreorderEnd)
			{
				folderRows.push_back(Row);
			}
		});
		uint32 viewFiles = 0u;
		view.ForEachFileUnder(*rootRow, [&] (uint32) { ++viewFiles; });
		if (!failed.empty() || folderRows.size() != knownFolders || viewFiles != knownFiles)
		{
			FStringSet batchFiles(paths.begin(), paths.end());
			batchFiles.insert(metaPaths.begin(), metaPaths.end());
			std::vector<FString> goneFolders;
			for (const uint32 row : folderRows)
			{
				SFolderData data;
				if (view.GetFolder(row, data) && !batchFolders.contains(data.MountPath)
					&& !IsAtOrBelowAny(data.MountPath, failed))
				{
					goneFolders.emplace_back(data.MountPath);
				}
			}
			// Those whose parent is not gone too: with the parent goes what is in it.
			std::sort(
				goneFolders.begin(), goneFolders.end(),
				[] (const FString& A, const FString& B) { return A.View() < B.View(); });
			const FStringSet gone(goneFolders.begin(), goneFolders.end());
			for (FString& folder : goneFolders)
			{
				if (!gone.contains(GetMountPathParent(folder.View())))
				{
					out.RemovedFolders.push_back(std::move(folder));
				}
			}
			view.ForEachFileUnder(*rootRow, [&] (uint32 Row)
			{
				SFileData data;
				if (!view.GetFile(Row, data) || batchFiles.contains(data.MountPath)
					|| IsAtOrBelowAny(data.MountPath, failed))
				{
					return;
				}
				if (batchFolders.contains(GetMountPathParent(data.MountPath)))
				{
					out.RemovedFiles.emplace_back(data.MountPath);   // else its folder's removal takes it
				}
			});
		}
	}

	/**
	 * Moves inside the pass (a rename, or a move below its root, with the meta): a removed file whose record's GUID another
	 * file of the batch takes from its meta is removed in the delta with that file's record instead (its Analyze's, or the file
	 * delta of one that took the place of a file with the same stat). So one commit removes and adds the asset, which listeners
	 * get as one move (SAssetChangeSet::Moved) and never as two records with one id, nor as an asset that is gone until its new
	 * file is analyzed. A folder that is gone waits for such files of it, and with it its files without a record: what a model
	 * reads (its companions) is there as long as the model. Its other assets go now.
	 * A case-only rename and a move between two passes (the watcher's Moved scans both ends) stay a removal and an addition.
	 */
	std::vector<FString> fileRemoves = out.RemovedFiles;
	std::vector<FString> folderRemoves = out.RemovedFolders;
	struct NewPlace_D
	{
		FStringView Path;
		std::vector<FString>* FileRemoves = nullptr;   // of the delta with its record
	};
	std::map<SGuid, NewPlace_D> movedTo;
	for (SAnalyzeRequest& request : out.Analyze)
	{
		if (request.bNewGuid && request.Meta != nullptr && request.Guid.IsValid())
		{
			movedTo.try_emplace(request.Guid, NewPlace_D { request.Path.View(), &request.FileRemoves });
		}
	}
	for (const auto& [guid, file] : newGuids)
	{
		movedTo.try_emplace(
			guid, NewPlace_D { paths[file].View(), &fileDeltas[file / ConversionDeltaFiles].FileRemoves });
	}
	// Also where only the new places were scanned, and the old ones are still to come.
	out.bMovesAssets = std::any_of(
		movedTo.begin(), movedTo.end(),
		[&view] (const auto& Place) { return view.Find(MakeAssetId64(SAssetId { Place.first, 0u })).has_value(); });
	if (!(fileRemoves.empty() && folderRemoves.empty()) && !movedTo.empty())
	{
		const auto goesWithItsNewFile = [&] (const FString& Removed)
		{
			const std::optional<SStoredFile> stored = FindStoredFile(view, Removed);
			if (!stored.has_value() || !HasMetaGivenGuid(*stored, Removed))
			{
				return false;
			}
			const auto it = movedTo.find(stored->Guid);
			// A case-only rename keeps its removal first (the two spellings never share a commit, ConvertBatch's order).
			if (it == movedTo.end() || Removed.Equals<ESearchCase::IgnoreCase>(it->second.Path))
			{
				return false;
			}
			it->second.FileRemoves->push_back(Removed);
			movedTo.erase(it);
			return true;
		};
		std::erase_if(fileRemoves, goesWithItsNewFile);
		if (!folderRemoves.empty() && !movedTo.empty())
		{
			// A folder spelled otherwise now, or with a file in its place, goes before what the batch has there.
			std::unordered_set<uint64> batchPaths;
			for (const SScanFolder& folder : batch.Folders)
			{
				batchPaths.insert(HashPortable(folder.MountPath));
			}
			for (const FString& path : paths)
			{
				batchPaths.insert(HashPortable(path));
			}
			const std::vector<std::vector<uint32>> filesBelow = FindFilesBelow(view, folderRemoves);
			std::vector<FString> staying;
			for (size_t i = 0u; i < folderRemoves.size(); ++i)
			{
				if (batchPaths.contains(HashPortable(folderRemoves[i])))
				{
					staying.push_back(std::move(folderRemoves[i]));
					continue;
				}
				std::vector<FString> assets;
				bool bMoved = false;
				for (const uint32 row : filesBelow[i])
				{
					SFileData data;
					if (!view.GetFile(row, data) || !data.Record.IsValid())
					{
						continue;
					}
					FString path(data.MountPath);
					if (goesWithItsNewFile(path))
					{
						bMoved = true;
					}
					else
					{
						assets.push_back(std::move(path));
					}
				}
				if (bMoved)
				{
					AppendMoved(fileRemoves, assets);
				}
				(bMoved ? out.MovedFolders : staying).push_back(std::move(folderRemoves[i]));
			}
			folderRemoves = std::move(staying);
		}
	}

	// The deltas, in commit order. Removals first, as within one delta: a folder or file the batch spells otherwise
	// (a case-only rename) is removed before its new spelling is added. Then the new folders (parents first), then
	// the files.
	if (!folderRemoves.empty() || !fileRemoves.empty())
	{
		SRegistryDelta& removals = out.Deltas.emplace_back();
		// Every record that goes with a meta-given GUID leaves a tombstone (§4.6, §4.7: the lifecycle's grace, its
		// orphan pairing), one per GUID (two copies of one asset removed together leave the first's); a GUID the pass
		// registers again (a move), or another live record holds, loses it in the store.
		std::set<SGuid> tombstoned;
		const auto appendLost = [&] (std::optional<STombstone>&& Tombstone)
		{
			if (Tombstone.has_value() && tombstoned.insert(Tombstone->Guid).second)
			{
				AppendLostIdentity(std::move(Tombstone), removals);
			}
		};
		for (const FString& removed : fileRemoves)
		{
			if (const std::optional<SStoredFile> stored = FindStoredFile(view, removed); stored.has_value())
			{
				appendLost(MakeTombstone(view, *stored, removed, now));
			}
		}
		AppendTombstonesBelow(view, folderRemoves, now, tombstoned, removals);
		removals.FolderRemoves = std::move(folderRemoves);
		removals.FileRemoves = std::move(fileRemoves);
	}
	for (size_t i = 0u; i < folderUpserts.size(); i += ConversionDeltaFiles)
	{
		const size_t end = std::min(folderUpserts.size(), i + ConversionDeltaFiles);
		SRegistryDelta& folders = out.Deltas.emplace_back();
		folders.FolderUpserts.assign(
			std::make_move_iterator(folderUpserts.begin() + static_cast<ptrdiff_t>(i)),
			std::make_move_iterator(folderUpserts.begin() + static_cast<ptrdiff_t>(end)));
	}
	for (SRegistryDelta& files : fileDeltas)
	{
		if (!files.IsEmpty())
		{
			out.Deltas.push_back(std::move(files));
		}
	}
	for (size_t i = 0u; i < orphanMetas.FileUpserts.size(); i += ConversionDeltaFiles)
	{
		const size_t end = std::min(orphanMetas.FileUpserts.size(), i + ConversionDeltaFiles);
		SRegistryDelta& metas = out.Deltas.emplace_back();
		metas.FileUpserts.assign(
			std::make_move_iterator(orphanMetas.FileUpserts.begin() + static_cast<ptrdiff_t>(i)),
			std::make_move_iterator(orphanMetas.FileUpserts.begin() + static_cast<ptrdiff_t>(end)));
	}

	// Problems of the subtree: the scan's own (with Validation: severities) and the rule files'.
	for (SDiagnostic& diagnostic : batch.Diagnostics)
	{
		auto it = scopeOf.find(diagnostic.Subject);
		if (it == scopeOf.end())
		{
			it = scopeOf.find(GetMountPathParent(diagnostic.Subject));
		}
		if (it != scopeOf.end() && it->second != nullptr)
		{
			rules.ApplyValidation(*it->second, diagnostic);
		}
	}
	SRegistryDelta problems;
	const std::vector<FString> goneFolders =
		out.Deltas.empty() ? std::vector<FString>() : out.Deltas.front().FolderRemoves;
	ReplaceSubtreeProblems(problems, view, root, goneFolders, EProblemSource::Scan, std::move(batch.Diagnostics));
	ReplaceSubtreeProblems(problems, view, root, goneFolders, EProblemSource::Rules, std::move(batch.RuleDiagnostics));
	if (!problems.IsEmpty())
	{
		if (out.Deltas.empty())
		{
			out.Deltas.emplace_back();
		}
		MergeDelta(out.Deltas.back(), std::move(problems));
	}
	out.Milliseconds = MillisecondsSince(start);
	return out;
}
}


// ---------------- The service ----------------

bool IsImportBlockedByMeta (const CRegistryView& View, FStringView MountPath)
{
	const std::optional<SStoredFile> stored = FindStoredFile(View, MountPath);
	return stored && stored->Record.IsValid() && stored->MetaState == EMetaState::Broken
		&& HasMetaGivenGuid(*stored, MountPath) && ReadLastGoodMeta(View, *stored, MountPath) == nullptr;
}

bool ReadLastGoodMetaOf (const CRegistryView& View, FStringView MountPath, SMetaParseResult& Out)
{
	// The file's row first (a hash lookup): only a meta committed Broken or lost has a last good one to read.
	const std::optional<uint32> row = View.FindFileExact(MountPath);
	SFileData file;
	if (!row || !View.GetFile(*row, file)
		|| (file.MetaState != EMetaState::Broken && file.MetaState != EMetaState::MissingMeta))
	{
		return false;
	}
	const std::optional<SStoredFile> stored = FindStoredFile(View, MountPath);
	const std::shared_ptr<const SReadMeta> lastGood = stored ? ReadLastGoodMeta(View, *stored, MountPath) : nullptr;
	if (lastGood == nullptr)
	{
		return false;
	}
	Out = lastGood->Parse;
	return true;
}

void AddRecordChanges (std::span<const SRecordChange> Changes, SAssetChangeSet& Out)
{
	// Per id and path, the window's first and last change there: the id held the path before the window when its first
	// change is no Added, and holds it after when its last is no Removed.
	struct SSpan
	{
		size_t First = 0u;
		size_t Last = 0u;
	};
	std::map<std::pair<SAssetId, FStringView>, SSpan> spans;
	for (size_t i = 0u; i < Changes.size(); ++i)
	{
		const auto [it, bInserted] = spans.try_emplace(
			std::pair<SAssetId, FStringView>(Changes[i].Id, Changes[i].MountPath.View()), SSpan { i, i });
		it->second.Last = i;
	}

	// An id that left paths it held and holds paths it did not: each such pair, oldest first, is one move. The first
	// Added at the new path goes to Moved and the last Removed at the old one is dropped; every other change stays.
	enum class EUse : uint8
	{
		Listed,
		Moved,
		Dropped
	};
	std::vector<EUse> use(Changes.size(), EUse::Listed);
	std::vector<size_t> left;
	std::vector<size_t> arrived;
	for (auto it = spans.begin(); it != spans.end();)
	{
		left.clear();
		arrived.clear();
		const SAssetId id = it->first.first;
		for (; it != spans.end() && it->first.first == id; ++it)
		{
			const bool bBefore = Changes[it->second.First].Kind != ERecordChange::Added;
			const bool bAfter = Changes[it->second.Last].Kind != ERecordChange::Removed;
			if (bBefore && !bAfter)
			{
				left.push_back(it->second.Last);
			}
			else if (!bBefore && bAfter)
			{
				arrived.push_back(it->second.First);
			}
		}
		std::sort(left.begin(), left.end());
		std::sort(arrived.begin(), arrived.end());
		for (size_t k = 0u; k < left.size() && k < arrived.size(); ++k)
		{
			use[left[k]] = EUse::Dropped;
			use[arrived[k]] = EUse::Moved;
		}
	}

	for (size_t i = 0u; i < Changes.size(); ++i)
	{
		const SRecordChange& change = Changes[i];
		std::vector<SAssetChange>& list = use[i] == EUse::Moved ? Out.Moved
			: change.Kind == ERecordChange::Added ? Out.Added
			: change.Kind == ERecordChange::Removed ? Out.Removed
			: Out.Modified;
		if (use[i] != EUse::Dropped)
		{
			list.push_back(SAssetChange { change.Id, change.MountPath });
		}
	}
}


struct CAssetRegistry::SImpl final : IAssetRepairsHost, platform::IModuleReleaseListener
{
	struct SScanRequest
	{
		FString Root;
		bool bReEvaluateAll = false;
		bool bInitial = false;
		bool bUnclaimed = false;   // RULE002 recomputed whatever the pass finds (RequestCompanionFolderScans)
		// Files left it (a removal, or the old end of a move), or something else was heard of it: of both, when requests merge.
		bool bFilesLeft = false;
		bool bFilesCame = true;
		uint32 Overtaken = 0u;   // the scans of the mount that began while it waited

		[[nodiscard]] static SScanRequest OfFiles (FString&& InRoot, bool bCame, bool bLeft)
		{
			SScanRequest request;
			request.Root = std::move(InRoot);
			request.bFilesLeft = bLeft;
			request.bFilesCame = bCame;
			return request;
		}

		// One that waits with others may be joined and put behind them: it only looks for what changed.
		[[nodiscard]] bool IsPlain () const noexcept { return !bReEvaluateAll && !bInitial; }

		void Merge (const SScanRequest& Other) noexcept
		{
			bReEvaluateAll = bReEvaluateAll || Other.bReEvaluateAll;
			bInitial = bInitial || Other.bInitial;
			bUnclaimed = bUnclaimed || Other.bUnclaimed;
			bFilesLeft = bFilesLeft || Other.bFilesLeft;
			bFilesCame = bFilesCame || Other.bFilesCame;
			Overtaken = std::max(Overtaken, Other.Overtaken);
		}
	};


	struct SMountQueue
	{
		std::deque<SScanRequest> Requests;
		uint64 ActivePass = 0u;
	};


	struct SPass
	{
		uint32 Mount = 0u;
		FString Root;
		bool bInitial = false;
		bool bReEvaluateAll = false;
		bool bUnclaimed = false;                     // SScanRequest::bUnclaimed
		std::shared_ptr<const CRegistryView> View;   // what the conversion compares the batch with
		std::optional<SScanBatch> Batch;             // scanned while the snapshots loaded: converted once they are
		std::optional<uint64> MountRulesHash;
		bool bConverted = false;
		bool bUnclaimedRunning = false;   // RULE002 on a worker
		bool bUnclaimedDone = false;      // ... asked for, or not needed
		bool bFinalQueued = false;        // the RULEFILES rows and RULE002 (CheckPassDone)
		bool bLost = false;               // cut short: a conversion or Analyze work dropped unrun
		bool bLostInRelease = false;      // ... by a module barrier: scanned again once it ends (OnModuleLoaded)
		bool bRuleFilesChanged = false;
		bool bFilesChanged = false;       // a delta of it changed files or records (RULE002 may differ)
		uint32 PendingDeltas = 0u;        // queued, not committed
		uint32 OutstandingAnalyze = 0u;   // tasks in the pool or waiting to be retried
		uint32 RescanHolds = 0u;          // of OutstandingAnalyze, the re-conversions' (SRetry::RescanRoot) holds
		std::vector<SUnclaimedFolder> Folders;
		std::vector<FString> MovedFolders;   // SConversion::MovedFolders
		bool bMovesAssets = false;           // SConversion::bMovesAssets, of any of its conversions
		SRegistryDelta RuleFiles;            // SConversion::RuleFiles
		SRegistryDelta Unclaimed;            // RULE002's lists that changed
		std::vector<FString> Dirty;          // the paths its deltas touched (the lifecycle's events), with a lifecycle only
	};


	struct SQueuedDelta
	{
		SRegistryDelta Delta;
		uint64 Pass = 0u;   // 0: belongs to no pass
		// The pool epoch the work that made it was submitted in (§6.7, decision 25): a delta of an older epoch holds tags
		// gathered with types the module barrier has since released, and Discard drops it.
		uint64 Epoch = 0u;
		std::vector<SDeferredGather> Deferred;   // the records whose main-thread step follows the commit (TagsPending)
	};


	// Analyze requests to run again, or (RescanRoot) a subtree to scan and convert again in the same pass: the files
	// whose metas changed while read (SConversion::MetaChanged). Either holds the pass open (OutstandingAnalyze).
	struct SRetry
	{
		uint64 Deadline = 0u;
		uint64 Pass = 0u;
		std::vector<SAnalyzeRequest> Requests;
		FString RescanRoot;
		std::vector<FString> Retried;   // RescanRoot's files whose metas changed while read: converted whatever else
	};


	struct SWatchEvent
	{
		uint32 Mount = 0u;
		EFileChange Kind = EFileChange::Modified;
		bool bDirectory = false;
		FString Path;
		std::optional<FString> OldPath;
	};


	struct SSnapshotJob
	{
		std::shared_ptr<const CRegistryView> View;
		std::vector<MountId> Mounts;
		std::filesystem::path Path;
		SGuid ProjectId;
		uint64 RulesBasis = 0u;
		CJournalRestart Restart;
		bool bHasRestart = false;
		bool bWritten = false;
		FString Error;
		SSnapshotWriteStats Stats;
	};


	explicit SImpl (SAssetRegistryDesc InDesc)
		: Desc(std::move(InDesc))
		, Mounts(Desc.Mounts)
		, Pool(*Desc.Pool)
		, Store(std::make_unique<CRegistryStore>())
		, Rules(std::make_unique<CRulesEngine>(*Desc.Mounts, Desc.RulesOptions))
	{
		frt_assert(Mounts != nullptr && Desc.Pool != nullptr && Pool.IsOwnerThread());
		CancelGroup = Pool.CreateCancelGroup();
		if (Desc.Ddc != nullptr)
		{
			TreeCache = std::make_unique<CTreeCache>(Desc.Ddc);
		}
		MountQueues.resize(Mounts->GetMounts().size());
		const SMount* engine = Mounts->Find(EngineMountId);
		const SMount* project = Mounts->Find(ProjectMountId);
		frt_assert(engine != nullptr);
		EngineDir = engine->OwnerRoot;
		if (Desc.Owner == EAssetRegistryOwner::Engine || project == nullptr)
		{
			Desc.Owner = EAssetRegistryOwner::Engine;
			OwnerRoot = EngineDir;
			SnapshotPath = GetEngineSnapshotPath(EngineDir);
			SnapshotMounts = { EngineMountId };
			SnapshotMountNames = { engine->Name };
			bWithEngineFallback = false;
		}
		else
		{
			OwnerRoot = project->OwnerRoot;
			SnapshotPath = GetRegistrySnapshotPath(OwnerRoot);
			for (const SMount& mount : Mounts->GetMounts())
			{
				if (mount.Kind != EMountKind::Engine)
				{
					SnapshotMounts.push_back(mount.Id);
					SnapshotMountNames.push_back(mount.Name);
				}
			}
			bWithEngineFallback = true;
		}
		if (Desc.Lifecycle != nullptr)
		{
			SAssetRepairsDesc repairs;
			repairs.Lifecycle = Desc.Lifecycle;
			repairs.Mounts = Mounts.get();
			repairs.Rules = Rules.get();
			repairs.Pool = &Pool;
			repairs.Watcher = Desc.Watcher;
			repairs.Host = this;
			repairs.OwnerRoot = OwnerRoot;
			repairs.bWriter = Desc.bWriter;
			// The mounts of the owner root: /Project and its plugins, or /Engine. Written only by a writer; a guest's problems
			// there name their owner.
			repairs.OwnedMounts = SnapshotMounts;
			if (Desc.bWriter && Desc.bEngineMetasWritable && Desc.Owner == EAssetRegistryOwner::Project)
			{
				// Engine-owner mode: metas repaired in /Engine through a writer of its own root, nothing else of it written.
				repairs.EngineRoot = EngineDir;
				repairs.EngineMounts = { EngineMountId };
			}
			Repairs = std::make_unique<CAssetRepairs>(std::move(repairs));
		}
	}

	virtual ~SImpl () override = default;

	// ---- the lifecycle's host (IAssetRepairsHost) ----

	[[nodiscard]] virtual const CRegistryView& GetLiveView () const override { return Store->Live(); }

	[[nodiscard]] virtual std::shared_ptr<const CRegistryView> AcquireView () const override
	{
		return Store->Acquire();
	}

	[[nodiscard]] virtual bool IsQuiet () const override
	{
		return State == EScanState::Ready && !bStopping && IsIdle();
	}

	virtual void CommitNow (SRegistryDelta&& Delta) override { CommitDelta(std::move(Delta)); }

	virtual void RequestRescan (const TouchedFiles_D& Files) override
	{
		for (const bool bLeft : { false, true })
		{
			for (const FString& path : bLeft ? Files.Left : Files.Came)
			{
				FStringView mountName;
				FStringView relative;
				if (const SMount* mount = SplitMountPath(path, mountName, relative) ? Mounts->Find(mountName) : nullptr;
					mount != nullptr)
				{
					RequestScan(mount->Id, SScanRequest::OfFiles(ScanRootOf(path), !bLeft, bLeft));
				}
			}
		}
	}

	virtual bool ScanNow (const TouchedFiles_D& Files) override
	{
		RequestRescan(Files);
		return WaitUntil([this] { return IsIdle(); }, -1.0);
	}

	virtual bool WaitUntil (TFunctionRef<bool()> Done, double TimeoutSeconds) override
	{
		return WaitUntilImpl(Done, TimeoutSeconds);
	}

	virtual void CountRepairs (uint32 Applied, uint32 Refused) override
	{
		Counters.RepairsApplied += Applied;
		Counters.RepairsRefused += Refused;
	}

	// ---- start-up ----

	void Start ()
	{
		frt_assert(State == EScanState::NotStarted);
		StartTimestamp = platform::ReadTimestamp();
		Rules->LoadMountRules(&MountRuleDiagnostics);
		if (Repairs != nullptr)
		{
			Repairs->Start();   // an unfinished operation is finished before anything is scanned
		}
		Subscribe();
#if FRT_WITH_DEV_TOOLS
		SubscribeSources();
#endif

		// The ids the snapshot files are tied to: a writer creates its own, a reader only reads (a cold start
		// without one).
		std::vector<SSnapshotSource> sources;
		if (Desc.bLoadSnapshots)
		{
			if (Desc.Owner == EAssetRegistryOwner::Project)
			{
				const std::optional<SGuid> engineId = ReadProjectId(EngineDir);
				sources.push_back(SSnapshotSource {
					GetEngineSnapshotPath(EngineDir), engineId.value_or(SGuid {}), false, Rules->GetRulesBasis(false)
				});
			}
		}
		std::optional<SGuid> ownId;
		if (Desc.bWriter)
		{
			FString error;
			ownId = ReadOrCreateProjectId(OwnerRoot, &error);
			if (!ownId.has_value())
			{
				log::Warning(
					LogCategory, "no registry ProjectId under {}: {}; the registry writes no snapshot this run",
					FString::FromPath(OwnerRoot), error);
			}
		}
		else
		{
			ownId = ReadProjectId(OwnerRoot);
		}
		ProjectId = ownId.value_or(SGuid {});
		if (Desc.bLoadSnapshots)
		{
			sources.push_back(
				SSnapshotSource { SnapshotPath, ProjectId, false, Rules->GetRulesBasis(bWithEngineFallback) });
		}

		// The initial scan of every mount: the scans run while the snapshots load (a batch is compared with the loaded
		// view only when it is converted), so the start-up costs the longer of the two, not their sum.
		InitialPassesLeft = static_cast<uint32>(Mounts->GetMounts().size());
		for (const SMount& mount : Mounts->GetMounts())
		{
			MountQueues[mount.Id].Requests.push_back(SScanRequest { mount.GetRootMountPath(), false, true });
		}
		const bool bAnyId = std::any_of(
			sources.begin(), sources.end(), [] (const SSnapshotSource& Source) { return Source.ProjectId.IsValid(); });
		if (!bAnyId)
		{
			OnLoaded({}, 0.0);
			return;
		}
		State = EScanState::LoadingSnapshots;
		bLoading = true;
		LoadJob = std::make_shared<SLoadJob>();
		LoadJob->Sources = std::move(sources);
		LoadJob->Mounts = MakeMountUpserts();
		SubmitLoad();
		StartPasses();
	}

	// The snapshot load on a worker. The store is handed to the worker for the load and back by the completion
	// (CRegistryStore::ReleaseOwner). A module barrier's drain may destroy the completion, run or not: Discard notes that
	// (bLoadLost) and ResumeAfterBarrier finishes the load or submits it again.
	void SubmitLoad ()
	{
		Store->ReleaseOwner();
		Pool.Submit(
			jobs::EWorkPriority::High, jobs::NoCancelGroup, [job = LoadJob, store = Store.get(), pool = &Pool] ()
		{
			const uint64 start = platform::ReadTimestamp();
			job->Result = LoadSnapshots(*store, job->Sources, job->Mounts, pool);
			store->ReleaseOwner();
			job->Milliseconds = MillisecondsSince(start);
			job->bRan.store(true, std::memory_order_release);
		}, [this, job = LoadJob] ()
		{
			LoadJob.reset();
			OnLoaded(std::move(job->Result), job->Milliseconds);
		});
	}

	[[nodiscard]] std::vector<SMountUpsert> MakeMountUpserts () const
	{
		std::vector<SMountUpsert> upserts;
		for (const SMount& mount : Mounts->GetMounts())
		{
			upserts.push_back(SMountUpsert { mount.Name, mount.Volume.bCaseSensitive, mount.Id });
		}
		return upserts;
	}

	void OnLoaded (SSnapshotLoadResult&& Result, double Milliseconds)
	{
		bLoading = false;
		if (bTypesChangedWhileLoading)
		{
			ReconcileTypeTables();
		}
		SnapshotReports = std::move(Result.Files);
		Initial.LoadMs = Milliseconds;
		for (const SSnapshotFileReport& report : SnapshotReports)
		{
			// One line for what a file could not give (a section of an older version, a damaged one, a type whose fields
			// changed) and one for its journal: they are why this start gathers records again. Silent when all was used.
			const FString name = FString::FromPath(report.Path.filename());
			if (report.State == ESnapshotFileState::Rejected || report.State == ESnapshotFileState::Unreadable)
			{
				log::Info(LogCategory, "{} not used: {}", name, report.Message);
			}
			else if (report.State == ESnapshotFileState::Loaded && !report.Message.IsEmpty())
			{
				log::Info(
					LogCategory, "{} is loaded in part, {}; what is missing is gathered again", name, report.Message);
			}
			if (!report.JournalMessage.IsEmpty())
			{
				log::Info(
					LogCategory, "{}: its journal is {}, {}; what is missing is gathered again", name,
					report.bJournalUsed ? "used in part" : "not used", report.JournalMessage);
			}
		}
		CountLoadReGathers(SnapshotReports);
		if (State == EScanState::ShutDown)
		{
			return;
		}

		// The writer's journal continues the snapshot it loaded (or starts anew).
		if (Desc.bWriter && ProjectId.IsValid())
		{
			std::optional<uint64> continueFrom;
			for (const SSnapshotFileReport& report : SnapshotReports)
			{
				if (report.State == ESnapshotFileState::Loaded && report.Path == SnapshotPath)
				{
					continueFrom = report.JournalBase;
				}
			}
			Journal.emplace();
			FString error;
			if (!Journal->Open(GetJournalPath(SnapshotPath), ProjectId, continueFrom, SnapshotMountNames, &error))
			{
				log::Warning(LogCategory, "the registry journal cannot be written: {}", error);
				Journal.reset();
			}
		}

		// The id ledgers' redirects, queued ahead of the initial scan's deltas.
		ReloadIdLedgers();

		// Which mounts re-evaluate every record: their Config/Assets.yml differs from its RULEFILES row (the engine's for
		// every mount but /Engine shows in the RulesBasis instead), or their snapshot file lost its RULEFILES rows.
		std::vector<uint8> reEvaluate(Mounts->GetMounts().size(), uint8(0));
		for (const SSnapshotFileReport& report : SnapshotReports)
		{
			if (report.bRuleFilesDropped)
			{
				for (const FString& name : report.Mounts)
				{
					if (const SMount* mount = Mounts->Find(name.View()); mount != nullptr)
					{
						reEvaluate[mount->Id] = 1u;
					}
				}
			}
		}
		for (const SMount& mount : Mounts->GetMounts())
		{
			if (Rules->GetMountRulesHash(mount.Name) != GetStoredMountRulesHash(Store->Live(), mount.Name))
			{
				reEvaluate[mount.Id] = 1u;
			}
		}
		SRegistryDelta delta;
		delta.Mounts = MakeMountUpserts();
		AddProblemSets(delta, EProblemSource::Rules, std::move(MountRuleDiagnostics));
		MountRuleDiagnostics.clear();
		CommitDelta(std::move(delta));

		State = EScanState::Scanning;
		std::vector<uint64> parked;
		for (auto& [id, pass] : Passes)
		{
			pass.bReEvaluateAll = pass.bReEvaluateAll || (pass.bInitial && reEvaluate[pass.Mount] != 0u);
			pass.View = Store->Acquire();
			if (pass.Batch.has_value())
			{
				parked.push_back(id);
			}
		}
		for (SMountQueue& queue : MountQueues)
		{
			for (SScanRequest& request : queue.Requests)
			{
				request.bReEvaluateAll =
					request.bReEvaluateAll || (request.bInitial && reEvaluate[&queue - MountQueues.data()] != 0u);
			}
		}
		for (const uint64 id : parked)
		{
			SPass& pass = Passes.at(id);
			SScanBatch batch = std::move(*pass.Batch);
			pass.Batch.reset();
			if (bStopping)
			{
				pass.bConverted = true;
				pass.bLost = true;
				CheckPassDone(id);
				continue;
			}
			SubmitConversion(id, std::move(batch));
		}
		StartPasses();
	}

	/**
	 * A module barrier ran while the snapshot load owned the store (or before its result was taken): the store's tables
	 * follow the type registry as it is now - a table whose type is not bound is Unbound, one whose type is bound again
	 * is bound, every table's TagSchemaHash is compared (dropped tables are gathered again by the initial scan, which
	 * reaches every file), and what is pending binds.
	 */
	void ReconcileTypeTables ()
	{
		bTypesChangedWhileLoading = false;
		SyncTypeTablesBound();
		const SStoreTypeRefresh refresh = Store->RefreshAllTypeTables();
		Counters.TypeTablesDropped += refresh.Dropped.size();
		Counters.PendingBound += refresh.Bound;
		CountReGathers(refresh.Dropped);
		PublishedRevision.store(Store->GetRevision(), std::memory_order_release);
	}

	// GetTypeReGatherCount's counts: the tables a refresh dropped, by their types' names now.
	void CountReGathers (std::span<const reflect::TypeId> Dropped)
	{
		for (const reflect::TypeId type : Dropped)
		{
			++ReGathers[FString(GetTypeName(type))];
		}
	}

	// ... and those a snapshot load dropped (decision 9), by the names their files stored: once per type however many of
	// the files held a table of it (the Engine and the project snapshot), since the one initial scan gathers its records
	// again. The counters count tables, per file.
	void CountLoadReGathers (std::span<const SSnapshotFileReport> Reports)
	{
		FStringSet dropped;
		for (const SSnapshotFileReport& report : Reports)
		{
			dropped.insert(report.DroppedTypeTables.begin(), report.DroppedTypeTables.end());
			Counters.TypeTablesStampDropped += report.StampDroppedTypeTables.size();
			Counters.TypeTableLayoutsRefused += report.bTypeTablesLayoutRefused ? 1u : 0u;
		}
		for (const FString& name : dropped)
		{
			++ReGathers[name];
		}
	}

	// ---- the watcher ----

	// Subscribed even while the watcher is off ([Assets] Watch=0, every scripted run), as its other subscribers are: it
	// tells nothing until it is on, and a scripted step that turns it on for its own files (the smoke test's scratch copy,
	// where it adds a file whose meta the lifecycle must create) is told about them like any other change.
	void Subscribe ()
	{
		CFileWatcherService* watcher = Desc.Watcher;
		if (watcher == nullptr)
		{
			return;
		}
		for (const SMount& mount : Mounts->GetMounts())
		{
			SWatchFilter content;
			content.bVerify = false;
			Subscriptions.push_back(watcher->Subscribe(
				mount.ContentDir, content,
				[this, index = static_cast<uint32>(mount.Id)] (std::span<const SFileChange> Changes)
			{
				OnContentChanges(index, Changes);
			}));
			SWatchFilter rules;
			rules.Prefix = FString(RuleFileName);
			rules.bVerify = false;
			Subscriptions.push_back(watcher->Subscribe(
				mount.RulesFile.parent_path(), rules,
				[this] (std::span<const SFileChange>) { bMountRulesChanged = true; }));
		}
		// Each owner root's id ledger, Schemas/Ids.lock.yml (Meta/IdLedger.h).
		for (const SLedgerRoot& root : GetLedgerRoots())
		{
			SWatchFilter ledger;
			ledger.Prefix = FString("Ids.lock.yml");
			ledger.bVerify = false;
			Subscriptions.push_back(watcher->Subscribe(
				GetIdLedgerPath(root.Path).parent_path(), ledger,
				[this] (std::span<const SFileChange>) { bIdLedgerChanged = true; }));
		}
	}

	// ---- the id ledger (Meta/IdLedger.h, decision 16) ----


	// An owner root (the engine checkout, the project directory) by its main mount's name, with its mounts.
	struct SLedgerRoot
	{
		std::filesystem::path Path;
		FString Name;
		std::vector<const SMount*> Mounts;
	};


	[[nodiscard]] std::vector<SLedgerRoot> GetLedgerRoots () const
	{
		std::vector<SLedgerRoot> roots;
		for (const SMount& mount : Mounts->GetMounts())
		{
			const auto found = std::find_if(
				roots.begin(), roots.end(), [&] (const SLedgerRoot& Root) { return Root.Path == mount.OwnerRoot; });
			if (found != roots.end())
			{
				found->Mounts.push_back(&mount);
			}
			else
			{
				roots.push_back(SLedgerRoot { mount.OwnerRoot, mount.Name, { &mount } });
			}
		}
		return roots;
	}

	/**
	 * The id ledgers into the store's alias index and former names (SRegistryDelta::IdLedgers): each owner root's file,
	 * read where a mount of the root has Safety.IdLedger on, an empty set where none has (never on, or switched off). At
	 * the start (once the snapshots are loaded), whenever the watcher reports the file and whenever the rules change. A
	 * file that does not parse is logged and counts as empty; nothing here writes it (CAssetRepairs does, on the owner).
	 * Only the roots whose set differs from the one last sent go in the delta, and no delta at all when none does: a
	 * registry with no ledger commits nothing for it.
	 */
	void ReloadIdLedgers ()
	{
		SRegistryDelta delta;
		for (const SLedgerRoot& root : GetLedgerRoots())
		{
			SIdLedgerSet set;
			set.Root = root.Name;
			const bool bOn = std::any_of(
				root.Mounts.begin(), root.Mounts.end(),
				[&] (const SMount* Mount) { return Rules->GetSafety(Mount->Name).bIdLedger; });
			if (bOn)
			{
				SIdLedger ledger;
				SDiagnostic error;
				if (ReadIdLedger(root.Path, ledger, &error))
				{
					set.Aliases = GetLedgerAliases(ledger);
					set.Names = GetLedgerNames(ledger);
				}
				else
				{
					log::Warning(
						LogCategory, "{}: {} (the ledger's ids do not resolve this run)",
						unicode::ToDisplayText(FString::FromPath(GetIdLedgerPath(root.Path))), error.Message);
				}
			}
			const auto last = LastLedgerSets.find(set.Root);
			if (last == LastLedgerSets.end()
				? set.Aliases.empty() && set.Names.empty()
				: last->second.Aliases == set.Aliases && last->second.Names == set.Names)
			{
				continue;
			}
			LastLedgerSets[set.Root] = set;
			delta.IdLedgers.push_back(std::move(set));
		}
		if (!delta.IdLedgers.empty())
		{
			Queue.push_back(SQueuedDelta { std::move(delta), 0u, Pool.GetEpoch() });
		}
	}

	void Unsubscribe ()
	{
		if (Desc.Watcher != nullptr)
		{
			for (const SDelegateHandle handle : Subscriptions)
			{
				Desc.Watcher->Unsubscribe(handle);
			}
		}
		Subscriptions.clear();
	}

#if FRT_WITH_DEV_TOOLS
	[[nodiscard]] std::vector<std::filesystem::path> GetSourceDirs () const
	{
		std::vector<std::filesystem::path> dirs;
		const bool bEngineOwner = Desc.Owner == EAssetRegistryOwner::Engine;
		if (!bEngineOwner)
		{
			dirs.push_back(OwnerRoot / "Source");
		}
		if (Desc.bWriter && (bEngineOwner || Desc.bEngineMetasWritable))
		{
			dirs.push_back(EngineDir / "Core" / "Source");
		}
		return dirs;
	}

	void SubscribeSources ()
	{
		if (Desc.Watcher == nullptr || !OnSourcesBatch)
		{
			return;
		}
		SWatchFilter filter;
		filter.bVerify = false;   // our own writes are told too, and whoever hears of them reads the files
		for (const std::filesystem::path& dir : GetSourceDirs())
		{
			SourceSubscriptions.push_back(Desc.Watcher->Subscribe(
				dir, filter, [this] (std::span<const SFileChange> Changes) { OnSourcesBatch(Changes); }));
		}
	}

	void SetBatchHooks (
		TUniqueFunction<void(std::span<const SFileChange>)> OnSources,
		TUniqueFunction<void()> OnContent)
	{
		for (const SDelegateHandle handle : SourceSubscriptions)
		{
			Desc.Watcher->Unsubscribe(handle);
		}
		SourceSubscriptions.clear();
		OnSourcesBatch = std::move(OnSources);
		OnContentBatch = std::move(OnContent);
		// Start subscribes to what was set before it.
		if (State != EScanState::NotStarted)
		{
			SubscribeSources();
		}
	}
#endif

	// Only queues (a watcher callback may not pump or flush); the paths are mount paths of the subscription's mount.
	void OnContentChanges (uint32 MountIndex, std::span<const SFileChange> Changes)
	{
		const SMount& mount = Mounts->GetMounts()[MountIndex];
		const FString root = mount.GetRootMountPath();
		for (const SFileChange& change : Changes)
		{
			SWatchEvent event;
			event.Mount = MountIndex;
			event.Kind = change.Kind;
			event.bDirectory = change.bDirectory;
			if (!change.RelativePath.IsEmpty())
			{
				event.Path = MakeChildMountPath(root, change.RelativePath);
			}
			else if (const std::optional<FString> path = Mounts->ToMountPath(change.Path); path.has_value())
			{
				event.Path = *path;
			}
			else
			{
				event.Path = root;
			}
			if (change.Kind == EFileChange::Moved)
			{
				event.OldPath = Mounts->ToMountPath(change.OldPath);
			}
			WatchEvents.push_back(std::move(event));
		}
#if FRT_WITH_DEV_TOOLS
		if (OnContentBatch)
		{
			OnContentBatch();
		}
#endif
	}

	void ProcessWatchEvents ()
	{
		if (bMountRulesChanged)
		{
			bMountRulesChanged = false;
			bIdLedgerChanged = false;
			ReloadMountRules();   // the ledgers too: a Safety.IdLedger switch may have moved
		}
		if (bIdLedgerChanged)
		{
			bIdLedgerChanged = false;
			ReloadIdLedgers();
			if (Repairs != nullptr)
			{
				Repairs->OnRulesChanged();   // META010 follows the file (a pull that brought entries, a hand edit)
			}
		}
		std::vector<SWatchEvent> events = std::move(WatchEvents);
		WatchEvents.clear();
		for (const SWatchEvent& event : events)
		{
			// Nobody knows what went on in a folder that is to be read whole: files may have left it too.
			const bool bWhole = event.bDirectory && event.Kind == EFileChange::Rescan;
			const bool bRemoved = event.Kind == EFileChange::Removed;
			const FString root = bWhole ? event.Path : ScanRootOf(event.Path);
			RequestScan(event.Mount, SScanRequest::OfFiles(FString(root), !bRemoved, bRemoved || bWhole));
			if (bRemoved)
			{
				continue;
			}
			FStringView mountName;
			FStringView relative;
			const SMount* const oldMount =
				event.OldPath.has_value() && SplitMountPath(*event.OldPath, mountName, relative)
					? Mounts->Find(mountName)
					: nullptr;
			// A rename inside a folder is one scan's, whatever the order.
			if (oldMount != nullptr && ScanRootOf(*event.OldPath) != root)
			{
				RequestScan(oldMount->Id, SScanRequest::OfFiles(ScanRootOf(*event.OldPath), false, true));
			}
		}
	}

	// A mount's Config/Assets.yml (or the engine's) changed: the rules again, the RULEFILES rows and mount-root Rules
	// lists, and a stat rescan of every mount whose chain changed (a membership edit can add files FILES never held).
	void ReloadMountRules ()
	{
		std::vector<SDiagnostic> diagnostics;
		std::vector<FString> changed;
		Rules->LoadMountRules(&diagnostics, &changed);
		// The RULEFILES rows of the mount files change with the rescans' last deltas, once the records they cover are
		// committed (CheckPassDone): a pass cut short never leaves a row that claims records it did not reach.
		SRegistryDelta delta;
		for (const SMount& mount : Mounts->GetMounts())
		{
			const FString root = mount.GetRootMountPath();
			std::vector<SDiagnostic> list;
			for (const SDiagnostic& diagnostic : diagnostics)
			{
				if (diagnostic.Subject == root.View())
				{
					list.push_back(diagnostic);
				}
			}
			delta.Problems.push_back(SProblemsSet { root, EProblemSource::Rules, std::move(list) });
		}
		Queue.push_back(SQueuedDelta { std::move(delta), 0u, Pool.GetEpoch() });
		for (const FString& name : changed)
		{
			if (const SMount* mount = Mounts->Find(name.View()); mount != nullptr)
			{
				RequestScan(mount->Id, mount->GetRootMountPath(), true);
			}
		}
		WriteRulesCache();
		ReloadIdLedgers();
	}

	// The mount's own spelling of its name in Path, whatever the caller's (CMountTable::Find takes every case): paths compare
	// exactly.
	static FString SpellByMount (const SMount& Mount, FStringView Path)
	{
		FString root = Mount.GetRootMountPath();
		if (IsMountPathAtOrBelow(Path, root.View()))
		{
			return FString(Path);
		}
		FStringView mountName;
		FStringView relative;
		(void)SplitMountPath(Path, mountName, relative);
		return relative.IsEmpty() ? std::move(root) : MakeChildMountPath(root, relative);
	}

	// Queues a scan of Root in its mount, merged with a queued one that covers it (or that it covers). bUnclaimed: its
	// RULE002 is recomputed even when none of its own files changed (RequestCompanionFolderScans).
	void RequestScan (
		uint32 MountIndex,
		FStringView Root,
		bool bReEvaluateAll,
		bool bUnclaimed = false,
		bool bInitialPass = false)
	{
		SScanRequest request;
		request.Root = FString(Root);
		request.bReEvaluateAll = bReEvaluateAll;
		request.bInitial = bInitialPass;
		request.bUnclaimed = bUnclaimed;
		RequestScan(MountIndex, std::move(request));
	}

	void RequestScan (uint32 MountIndex, SScanRequest&& Request)
	{
		if (bQuiesced)
		{
			return;   // never scanned: no pass starts after Quiesce
		}
		Request.Root = SpellByMount(Mounts->GetMounts()[MountIndex], Request.Root.View());
		std::deque<SScanRequest>& requests = MountQueues[MountIndex].Requests;
		for (SScanRequest& waiting : requests)
		{
			if (IsMountPathAtOrBelow(Request.Root.View(), waiting.Root.View()))
			{
				waiting.Merge(Request);
				return;
			}
		}
		std::erase_if(requests, [&Request] (const SScanRequest& Waiting)
		{
			if (!IsMountPathAtOrBelow(Waiting.Root.View(), Request.Root.View()))
			{
				return false;
			}
			Request.Merge(Waiting);
			return true;
		});
		requests.push_back(std::move(Request));
		if (requests.size() > kMaxQueuedScans)
		{
			JoinWaitingScans(requests);
		}
	}

	/**
	 * The scans of a mount run one after another, each a pass of several frames: after the move of a large selection, or a
	 * checkout, thousands would wait. So those nearest to each other are joined, into one of the folder that has them all, until
	 * at most kMaxWaitingScans are left: it finds the same files, and looks only at the sizes and times of the others there. Not
	 * those that evaluate every file again, nor the initial ones: the others there would be too.
	 */
	static void JoinWaitingScans (std::deque<SScanRequest>& Requests)
	{
		const auto getDepth = [] (FStringView Path)
		{
			uint32 depth = 0u;
			for (; !Path.IsEmpty(); Path = GetMountPathParent(Path))
			{
				++depth;
			}
			return depth;
		};
		size_t waiting = 0u;
		uint32 depth = 0u;
		for (const SScanRequest& request : Requests)
		{
			waiting += request.IsPlain() ? 1u : 0u;
			depth = std::max(depth, request.IsPlain() ? getDepth(request.Root.View()) : 0u);
		}
		// From the deepest folders up: those with the same folder above them at one depth are joined there. The mount has them all.
		while (waiting > kMaxWaitingScans && depth > 1u)
		{
			--depth;
			TStringMap<SScanRequest*> firstBelow;
			std::vector<bool> joined;
			joined.reserve(Requests.size());
			for (SScanRequest& request : Requests)
			{
				bool bJoined = false;
				if (request.IsPlain())
				{
					FStringView above = request.Root.View();
					for (uint32 i = getDepth(above); i > depth; --i)
					{
						above = GetMountPathParent(above);
					}
					const auto [it, bFirst] = firstBelow.try_emplace(FString(above), &request);
					if (!bFirst)
					{
						it->second->Root = it->first;
						it->second->Merge(request);
						bJoined = true;
						--waiting;
					}
				}
				joined.push_back(bJoined);
			}
			size_t index = 0u;
			std::erase_if(Requests, [&] (const SScanRequest&) { return joined[index++]; });
		}
	}

	/**
	 * Where files went is scanned before where they left, so that an asset that moved from one folder to another is found there
	 * before it is gone here, and its id always leads to it: folders that files only left go last. Of folders that files both
	 * left and came to, no order is right for every file, so they are scanned together. None waits for ever while files come: what
	 * was overtaken often goes by its turn.
	 */
	static void OrderWaitingScans (std::deque<SScanRequest>& Requests)
	{
		const auto getRank = [] (const SScanRequest& Request)
		{
			const bool bByTurn = !Request.IsPlain() || !Request.bFilesLeft || Request.Overtaken >= kMaxWaitingScans;
			return bByTurn ? 0u : Request.bFilesCame ? 1u : 2u;
		};
		SScanRequest both;
		uint32 bothCount = 0u;
		for (const SScanRequest& request : Requests)
		{
			if (getRank(request) != 1u)
			{
				continue;
			}
			both.Root = ++bothCount == 1u ? request.Root : both.Root;
			while (!IsMountPathAtOrBelow(request.Root.View(), both.Root.View()))
			{
				both.Root = FString(GetMountPathParent(both.Root.View()));   // the mount's root at the last, which has them all
			}
		}
		if (bothCount > 1u)
		{
			std::erase_if(Requests, [&both] (const SScanRequest& Request)
			{
				if (!Request.IsPlain() || !IsMountPathAtOrBelow(Request.Root.View(), both.Root.View()))
				{
					return false;
				}
				both.Merge(Request);
				return true;
			});
			Requests.push_back(std::move(both));
		}
		std::stable_sort(
			Requests.begin(), Requests.end(),
			[&getRank] (const SScanRequest& A, const SScanRequest& B) { return getRank(A) < getRank(B); });
	}

	// ---- passes ----

	void StartPasses ()
	{
		if (State == EScanState::ShutDown || bStopping)
		{
			return;
		}
		for (uint32 index = 0u; index < MountQueues.size(); ++index)
		{
			SMountQueue& queue = MountQueues[index];
			if (queue.ActivePass != 0u || queue.Requests.empty())
			{
				continue;
			}
			JoinWaitingScans(queue.Requests);
			OrderWaitingScans(queue.Requests);
			SScanRequest request = std::move(queue.Requests.front());
			queue.Requests.pop_front();
			for (SScanRequest& waiting : queue.Requests)
			{
				++waiting.Overtaken;
			}
			const uint64 id = NextPassId++;
			SPass& pass = Passes[id];
			pass.Mount = index;
			pass.Root = std::move(request.Root);
			pass.bInitial = request.bInitial;
			pass.bReEvaluateAll = request.bReEvaluateAll;
			pass.bUnclaimed = request.bUnclaimed;
			pass.View = Store->Acquire();   // the published view (the empty one while loading: refreshed by OnLoaded)
			const SMount& mount = Mounts->GetMounts()[index];
			if (pass.Root == mount.GetRootMountPath())
			{
				pass.MountRulesHash = Rules->GetMountRulesHash(mount.Name);
			}
			queue.ActivePass = id;
			++ScansInFlight;
			ScanPasses.emplace_back(id, false);
			CMountScanner::ScanAsync(
				Pool, Mounts->GetMounts()[index], pass.Root, *Rules, nullptr,
				[this, id] (SScanBatch&& Batch) { OnScanned(id, std::move(Batch)); });
		}
	}

	// The scan of PassId (bRescan: a re-conversion's) is no longer in flight; false when a barrier already counted it lost.
	bool TakeScan (uint64 PassId, bool bRescan)
	{
		const auto it = std::find(ScanPasses.begin(), ScanPasses.end(), std::pair(PassId, bRescan));
		if (it == ScanPasses.end())
		{
			return false;
		}
		ScanPasses.erase(it);
		--ScansInFlight;
		return true;
	}

	void OnScanned (uint64 PassId, SScanBatch&& Batch)
	{
		if (!TakeScan(PassId, false))
		{
			return;
		}
		SPass& pass = Passes.at(PassId);
		Counters.Scanned += Batch.Files.size();
		if (!Initial.bComplete)
		{
			Initial.ScanMs += Batch.Milliseconds;
		}
		if (bStopping)
		{
			pass.bConverted = true;
			pass.bLost = true;
			CheckPassDone(PassId);
			return;
		}
		if (bLoading)
		{
			pass.Batch = std::move(Batch);
			return;
		}
		SubmitConversion(PassId, std::move(Batch));
	}

	// bRetry: the re-conversion of a subtree whose metas changed while read (OnConverted), inside the pass that found
	// it; it runs under the pass's hold and releases it. Retried: those files, converted whatever else changed.
	void SubmitConversion (uint64 PassId, SScanBatch&& Batch, bool bRetry = false, std::vector<FString> Retried = {})
	{
		SPass& pass = Passes.at(PassId);
		auto job = std::make_shared<std::pair<SConvertInput, SConversion>>();
		job->first.Batch = std::move(Batch);
		job->first.View = pass.View;
		job->first.Rules = Rules.get();
		job->first.Mount = &Mounts->GetMounts()[pass.Mount];
		job->first.MountIndex = pass.Mount;
		job->first.Pool = &Pool;
		// The pass's first conversion re-evaluated the rest of the subtree; the files it left out are ForceConvert.
		job->first.bReEvaluateAll = pass.bReEvaluateAll && !bRetry;
		for (FString& path : Retried)
		{
			job->first.ForceConvert.insert(std::move(path));
		}
		job->first.MountRulesHash = bRetry ? std::nullopt : pass.MountRulesHash;
		job->first.MetaFaults = SMetaReadFaults { SourceChangedForTest, MetaUnreadableForTest };
		const FStringView root = job->first.Batch.RootMountPath.View();
		// The files a reader asked to have analyzed again (RequestAnalyze) that this batch covers: this conversion's now.
		for (auto it = AnalyzeRequests.begin(); it != AnalyzeRequests.end();)
		{
			if (IsMountPathAtOrBelow(it->View(), root))
			{
				job->first.ForceAnalyze.insert(*it);
				it = AnalyzeRequests.erase(it);
			}
			else
			{
				++it;
			}
		}
		for (const auto& [path, tries] : MetaReadRetries)
		{
			if (tries >= Desc.SourceChangedRetries && IsMountPathAtOrBelow(path.View(), root))
			{
				job->first.MetaRetriesUsedUp.insert(path);
			}
		}
		job->first.MetaReadAttempts = Desc.SourceChangedRetries + 1u;
		pass.View.reset();
		++ConversionsInFlight;
		Pool.Submit(jobs::EWorkPriority::High, CancelGroup, [job] ()
		{
			job->second = ConvertBatch(job->first);
			job->first.Batch = SScanBatch {};   // here, not on the owner's thread: a mount has many paths
		}, [this, PassId, job, bRetry, epoch = Pool.GetEpoch(),
			guard = CLostGuard([this, PassId, bRetry] { OnConversionLost(PassId, bRetry); })] () mutable
		{
			guard.Dismiss();
			OnConverted(PassId, std::move(job->second), bRetry, epoch);
		});
	}

	void OnConversionLost (uint64 PassId, bool bRetry)
	{
		--ConversionsInFlight;
		SPass& pass = Passes.at(PassId);
		pass.bConverted = true;
		pass.bLost = true;
		pass.bLostInRelease = pass.bLostInRelease || bReleasing;
		if (bRetry)
		{
			--pass.OutstandingAnalyze;   // the hold it ran under
			--pass.RescanHolds;
		}
		CheckPassDone(PassId);
	}

	void OnConverted (uint64 PassId, SConversion&& Conversion, bool bRetry, uint64 Epoch)
	{
		--ConversionsInFlight;
		SPass& pass = Passes.at(PassId);
		pass.bConverted = true;
		if (!bRetry)
		{
			pass.bRuleFilesChanged = Conversion.bRuleFilesChanged;
			pass.Folders = std::move(Conversion.Folders);
			pass.RuleFiles = std::move(Conversion.RuleFiles);
		}
		else
		{
			// A re-conversion's folders replace the first conversion's in its subtree; its RULEFILES rows join the
			// pass's (none of which is committed before the pass ends), one per rule file.
			pass.bRuleFilesChanged = pass.bRuleFilesChanged || Conversion.bRuleFilesChanged;
			const FStringView root = Conversion.Root.View();
			std::erase_if(
				pass.Folders,
				[&] (const SUnclaimedFolder& Folder) { return IsMountPathAtOrBelow(Folder.Path.View(), root); });
			AppendMoved(pass.Folders, Conversion.Folders);
			// What is gone in the subtree it has found anew: a folder that came back meanwhile stays.
			std::erase_if(
				pass.MovedFolders, [&] (const FString& Folder) { return IsMountPathAtOrBelow(Folder.View(), root); });
			using FRows = std::vector<SRuleFileUpsert>;
			const auto take = [] (FRows& To, FRows& Other, FRows& From)
			{
				for (SRuleFileUpsert& row : From)
				{
					const auto same = [&] (const SRuleFileUpsert& Stored)
					{
						return Stored.MountName == row.MountName && Stored.FolderMountPath == row.FolderMountPath;
					};
					std::erase_if(To, same);
					std::erase_if(Other, same);
					To.push_back(std::move(row));
				}
			};
			take(pass.RuleFiles.RuleFileUpserts, pass.RuleFiles.RuleFileRemoves, Conversion.RuleFiles.RuleFileUpserts);
			take(pass.RuleFiles.RuleFileRemoves, pass.RuleFiles.RuleFileUpserts, Conversion.RuleFiles.RuleFileRemoves);
		}
		AppendMoved(pass.MovedFolders, Conversion.MovedFolders);
		pass.bMovesAssets = pass.bMovesAssets || Conversion.bMovesAssets;
		// The files whose metas changed while read go again after the settle window, in this pass, each at most
		// SourceChangedRetries times (then ConvertBatch reports it); every other file of the batch's subtree was read,
		// reported, or went, so its count starts again.
		std::erase_if(MetaReadRetries, [&] (const auto& Entry)
		{
			const std::vector<FString>& changed = Conversion.MetaChanged;
			return IsMountPathAtOrBelow(Entry.first.View(), Conversion.Root.View())
				&& std::find(changed.begin(), changed.end(), Entry.first) == changed.end();
		});
		FString rescanRoot;
		for (const FString& path : Conversion.MetaChanged)
		{
			++MetaReadRetries[path];
			const FStringView folder = GetMountPathParent(path.View());
			if (rescanRoot.IsEmpty())
			{
				rescanRoot = FString(folder);
			}
			while (!IsMountPathAtOrBelow(folder, rescanRoot.View()))
			{
				const FStringView parent = GetMountPathParent(rescanRoot.View());
				if (parent.IsEmpty() || parent == rescanRoot.View())
				{
					break;
				}
				rescanRoot = FString(parent);
			}
		}
		if (!rescanRoot.IsEmpty())
		{
			++pass.OutstandingAnalyze;   // held until the re-conversion is done
			++pass.RescanHolds;
			const uint64 deadline = platform::MakeDeadline(Desc.RetryDelayMs / 1000.0);
			Retries.push_back(SRetry { deadline, PassId, {}, std::move(rescanRoot), Conversion.MetaChanged });
		}
		if (bRetry)
		{
			--pass.OutstandingAnalyze;   // the hold it ran under
			--pass.RescanHolds;
		}
		Counters.ReEvaluated += Conversion.ReEvaluated;
		Counters.MetasRead += Conversion.MetasRead;
		if (!Initial.bComplete)
		{
			Initial.ConvertMs += Conversion.Milliseconds;
		}
		for (const FString& folder : Conversion.RemovedFolders)
		{
			Rules->ForgetFolders(folder);
		}
		for (const FString& file : Conversion.RemovedFiles)
		{
			LastRequested[file] = NextRequest++;   // a result still in flight for it is stale now
		}
		for (SRegistryDelta& delta : Conversion.Deltas)
		{
			pass.bFilesChanged = pass.bFilesChanged || ChangesFiles(delta);
			Queue.push_back(SQueuedDelta { std::move(delta), PassId, Epoch });
			++pass.PendingDeltas;
		}

		std::vector<SAnalyzeRequest> chunk;
		const uint32 chunkSize = std::max(Desc.AnalyzeBatchFiles, 1u);
		for (SAnalyzeRequest& request : Conversion.Analyze)
		{
			request.Sequence = NextRequest++;
			LastRequested[request.Path] = request.Sequence;
			chunk.push_back(std::move(request));
			if (chunk.size() >= chunkSize)
			{
				SubmitAnalyze(PassId, std::move(chunk));
				chunk.clear();
			}
		}
		if (!chunk.empty())
		{
			SubmitAnalyze(PassId, std::move(chunk));
		}
		CheckPassDone(PassId);
	}

	void SubmitAnalyze (uint64 PassId, std::vector<SAnalyzeRequest>&& Requests)
	{
		SPass& pass = Passes.at(PassId);
		++pass.OutstandingAnalyze;
		++AnalyzeTasksInFlight;
		auto job = std::make_shared<std::pair<std::vector<SAnalyzeRequest>, SAnalyzeOutcome>>();
		job->first = std::move(Requests);
		std::shared_ptr<const CRegistryView> view = Store->Acquire();   // what the job's validators look things up in
		Pool.Submit(
			jobs::EWorkPriority::Normal, CancelGroup,
			[job, rules = Rules.get(), mounts = Mounts.get(), retries = Desc.SourceChangedRetries,
				changing = SourceChangedForTest, hook = AnalyzeHookForTest, treeCache = TreeCache.get(), view] ()
		{
			job->second = RunAnalyze(job->first, *rules, *mounts, retries, changing, hook, treeCache, view.get());
		}, [this, PassId, job, view, epoch = Pool.GetEpoch(),
			guard = CLostGuard([this, PassId] { OnAnalyzeLost(PassId); })] () mutable
		{
			guard.Dismiss();
			OnAnalyzed(PassId, std::move(job->second), epoch, std::move(view));
		});
	}

	void OnAnalyzeLost (uint64 PassId)
	{
		--AnalyzeTasksInFlight;
		SPass& pass = Passes.at(PassId);
		--pass.OutstandingAnalyze;
		pass.bLost = true;
		pass.bLostInRelease = pass.bLostInRelease || bReleasing;
		CheckPassDone(PassId);
	}

	// View: the view the job analyzed under (SRegistryDelta::ValidatedIn).
	void OnAnalyzed (uint64 PassId, SAnalyzeOutcome&& Outcome, uint64 Epoch, std::shared_ptr<const CRegistryView> View)
	{
		--AnalyzeTasksInFlight;
		SPass& pass = Passes.at(PassId);
		Counters.Analyzed += Outcome.Analyzed;
		Counters.Hashed += Outcome.Hashed;
		if (!Initial.bComplete)
		{
			Initial.EngineAnalyzed += Outcome.EngineAnalyzed;
		}
		SRegistryDelta delta;
		std::vector<SDeferredGather> deferred;
		for (SAnalyzedFile& file : Outcome.Files)
		{
			const auto it = LastRequested.find(file.Path);
			if (it == LastRequested.end() || it->second != file.Sequence)
			{
				continue;   // the file changed again (or went) since this was asked for: a newer result decides
			}
			LastRequested.erase(it);
			MergeDelta(delta, std::move(file.Delta));
			if (file.Deferred.has_value())
			{
				deferred.push_back(std::move(*file.Deferred));
			}
		}
		if (!delta.IsEmpty())
		{
			delta.ValidatedAtRevision = View->GetRevision();
			delta.ValidatedIn = std::move(View);
			pass.bFilesChanged = pass.bFilesChanged || ChangesFiles(delta);
			Queue.push_back(SQueuedDelta { std::move(delta), PassId, Epoch, std::move(deferred) });
			++pass.PendingDeltas;
		}
		if (!Outcome.Retry.empty())
		{
			// Still outstanding: retried after the watcher's settle window.
			Retries.push_back(
				SRetry { platform::MakeDeadline(Desc.RetryDelayMs / 1000.0), PassId, std::move(Outcome.Retry) });
			return;
		}
		--pass.OutstandingAnalyze;
		CheckPassDone(PassId);
	}

	// A re-conversion compares its subtree against what its pass committed so far, so it waits for the pass's queued deltas
	// and for every Analyze the pass asked for: a file's new row commits with its result, and a move's old path goes with its
	// new path's, so one still in flight would look changed again, be analyzed twice, or (the old path) be tombstoned on its
	// own, splitting the move into a removal and an add.
	[[nodiscard]] bool WaitsForItsPass (const SRetry& Retry) const
	{
		const SPass& pass = Passes.at(Retry.Pass);
		return !Retry.RescanRoot.IsEmpty() && (pass.PendingDeltas != 0u || pass.OutstandingAnalyze != pass.RescanHolds);
	}

	void SubmitDueRetries ()
	{
		const uint64 now = platform::ReadTimestamp();
		for (size_t i = 0u; i < Retries.size();)
		{
			if (!bStopping && (Retries[i].Deadline > now || WaitsForItsPass(Retries[i])))
			{
				++i;
				continue;
			}
			SRetry retry = std::move(Retries[i]);
			Retries.erase(Retries.begin() + static_cast<ptrdiff_t>(i));
			SPass& pass = Passes.at(retry.Pass);
			if (!retry.RescanRoot.IsEmpty() && !bStopping)
			{
				// The pass stays held until the re-conversion is done (OnConverted).
				++ScansInFlight;
				ScanPasses.emplace_back(retry.Pass, true);
				CMountScanner::ScanAsync(
					Pool, Mounts->GetMounts()[pass.Mount], retry.RescanRoot, *Rules, nullptr,
					[this, id = retry.Pass, retried = std::move(retry.Retried)] (SScanBatch&& Batch) mutable
				{
					OnRescanned(id, std::move(Batch), std::move(retried));
				});
				continue;
			}
			--pass.OutstandingAnalyze;   // SubmitAnalyze counts it again
			if (bStopping)
			{
				pass.bLost = true;
				CheckPassDone(retry.Pass);
				continue;
			}
			SubmitAnalyze(retry.Pass, std::move(retry.Requests));
		}
	}

	// A subtree scanned again for the files whose metas changed while read: converted again in its pass, against the
	// view that holds what the pass committed so far.
	void OnRescanned (uint64 PassId, SScanBatch&& Batch, std::vector<FString>&& Retried)
	{
		if (!TakeScan(PassId, true))
		{
			return;
		}
		SPass& pass = Passes.at(PassId);
		Counters.Scanned += Batch.Files.size();
		if (bStopping)
		{
			pass.bLost = true;
			--pass.OutstandingAnalyze;   // the hold
			--pass.RescanHolds;
			CheckPassDone(PassId);
			return;
		}
		pass.View = Store->Acquire();
		SubmitConversion(PassId, std::move(Batch), true, std::move(Retried));
	}

	// Negative: none, or each waits for its pass, and the end of an Analyze wakes whoever waits.
	[[nodiscard]] double SecondsToNextRetry () const
	{
		uint64 next = ~0ull;
		for (const SRetry& retry : Retries)
		{
			next = WaitsForItsPass(retry) ? next : std::min(next, retry.Deadline);
		}
		if (next == ~0ull)
		{
			return -1.0;
		}
		const uint64 now = platform::ReadTimestamp();
		return next <= now ? 0.0 : platform::TimestampToSeconds(next - now);
	}

	void CheckPassDone (uint64 PassId)
	{
		SPass& pass = Passes.at(PassId);
		if (!pass.bConverted || pass.PendingDeltas != 0u || pass.OutstandingAnalyze != 0u || pass.bUnclaimedRunning)
		{
			return;
		}
		if (!pass.MovedFolders.empty() && !pass.bLost)
		{
			// Their files went with the records of the new ones. A pass cut short leaves them to the next scan.
			SRegistryDelta delta;
			std::set<SGuid> tombstoned;
			AppendTombstonesBelow(Store->Live(), pass.MovedFolders, GetFileTimeNow(), tombstoned, delta);
			delta.FolderRemoves = std::exchange(pass.MovedFolders, {});
			// With a folder go all problems of its path. What the scan says of the link that is there now stays.
			const FStringSet folders(delta.FolderRemoves.begin(), delta.FolderRemoves.end());
			std::map<FString, std::vector<SDiagnostic>> notes;
			Store->Live().ForEachProblem([&] (FStringView Subject, EProblemSource Source, const SDiagnostic& Problem)
			{
				if (Source == EProblemSource::Scan && folders.contains(Subject))
				{
					notes[FString(Subject)].push_back(Problem);
				}
			});
			for (auto& [subject, list] : notes)
			{
				delta.Problems.push_back(SProblemsSet { subject, EProblemSource::Scan, std::move(list) });
			}
			pass.bFilesChanged = true;
			Queue.push_back(SQueuedDelta { std::move(delta), PassId, Pool.GetEpoch() });
			++pass.PendingDeltas;
			return;
		}
		// RULE002 can only differ when files or records changed, or the rules did (a Validation: severity, Scan.Quiet),
		// or a record elsewhere switched a file's companion status (bUnclaimed). It is recomputed on a worker from the
		// view every delta of the pass is in (a whole mount's folders take milliseconds), then goes into the pass's last
		// delta.
		const bool bUnclaimedMayDiffer =
			pass.bFilesChanged || pass.bRuleFilesChanged || pass.bReEvaluateAll || pass.bUnclaimed;
		if (!pass.bUnclaimedDone && !pass.bLost && bUnclaimedMayDiffer)
		{
			pass.bUnclaimedDone = true;
			pass.bUnclaimedRunning = true;
			++UnclaimedTasksInFlight;
			auto job = std::make_shared<SUnclaimedJob>();
			job->View = Store->Acquire();
			job->Folders = std::move(pass.Folders);
			Pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [job, rules = Rules.get()] ()
			{
				const uint64 start = platform::ReadTimestamp();
				job->Delta = MakeUnclaimedDelta(*job->View, *rules, job->Folders);
				job->Milliseconds = MillisecondsSince(start);
			}, [this, PassId, job, guard = CLostGuard([this, PassId] { OnUnclaimed(PassId, nullptr); })] () mutable
			{
				guard.Dismiss();
				OnUnclaimed(PassId, job.get());
			});
			return;
		}
		if (!pass.bFinalQueued)
		{
			// The pass's last delta. Its RULEFILES rows only now, when every record they cover is committed, and only
			// when nothing of the pass was dropped: a pass cut short leaves the old rows, so the next start evaluates
			// (and analyzes) that interval again.
			pass.bFinalQueued = true;
			SRegistryDelta delta;
			if (!pass.bLost)
			{
				delta = std::move(pass.RuleFiles);
				MergeDelta(delta, std::move(pass.Unclaimed));
			}
			if (!delta.IsEmpty())
			{
				Queue.push_back(SQueuedDelta { std::move(delta), PassId, Pool.GetEpoch() });
				++pass.PendingDeltas;
				return;
			}
		}
		FinishPass(PassId);
	}

	// Job: null when the pool dropped it unrun (it is in no cancel group: only a drain does that).
	void OnUnclaimed (uint64 PassId, SUnclaimedJob* Job)
	{
		--UnclaimedTasksInFlight;
		SPass& pass = Passes.at(PassId);
		pass.bUnclaimedRunning = false;
		if (Job == nullptr)
		{
			pass.bLost = true;
			pass.bLostInRelease = pass.bLostInRelease || bReleasing;
		}
		else
		{
			pass.Unclaimed = std::move(Job->Delta);
			if (!Initial.bComplete)
			{
				Initial.UnclaimedMs += Job->Milliseconds;
			}
		}
		CheckPassDone(PassId);
	}

	void FinishPass (uint64 PassId)
	{
		const auto it = Passes.find(PassId);
		const SPass& pass = it->second;
		MountQueues[pass.Mount].ActivePass = 0u;
		++Counters.Passes;
		bool bInitial = pass.bInitial;
		const bool bRuleFilesChanged = pass.bRuleFilesChanged;
		const bool bReEvaluated = pass.bReEvaluateAll;
		// The exit (Quiesce) cut it short: its files are not all committed, so it completes no initial scan - a registry
		// quiesced during its initial scan keeps saying so (IsInitialScanComplete, the report, no bScanCompleted).
		const bool bCutShortByExit = bStopping && pass.bLost;
		if (pass.bLostInRelease && !bStopping)
		{
			// A module barrier dropped its work (§6.7): the subtree is scanned again, which analyzes what the dropped work
			// would have (its files' rows went with their results, so they look changed) - once the barrier is over. An
			// initial pass stays one: the initial scan is complete only when its files are. What it committed will not look
			// changed again, so RULE002 is asked for whatever the scan finds.
			const bool bUnclaimed = pass.bUnclaimed || pass.bFilesChanged || pass.bRuleFilesChanged;
			if (bReleasing)
			{
				LostInRelease.push_back(SLostPass { pass.Mount, pass.Root, pass.bReEvaluateAll, bInitial, bUnclaimed });
			}
			else
			{
				RequestScan(pass.Mount, pass.Root.View(), pass.bReEvaluateAll, bUnclaimed, bInitial);
			}
			bInitial = false;
		}
		std::vector<FString> dirty = std::move(it->second.Dirty);
		Passes.erase(it);
		if (Repairs != nullptr)
		{
			Repairs->OnPassCommitted(dirty, bInitial);
			if (bRuleFilesChanged || bReEvaluated)
			{
				Repairs->OnRulesChanged();   // unchanged files emit no rows, yet their switches or severities may differ
			}
		}
		if (bRuleFilesChanged && State == EScanState::Ready)
		{
			WriteRulesCache();
		}
		if (bInitial && !bCutShortByExit && InitialPassesLeft > 0u && --InitialPassesLeft == 0u)
		{
			CompleteInitialScan();
		}
	}

	void CompleteInitialScan ()
	{
		if (State != EScanState::Scanning)
		{
			return;
		}
		State = EScanState::Ready;
		Store->CompleteInitialScan();   // the references that lead nowhere now are missing
		PublishedRevision.store(Store->GetRevision(), std::memory_order_release);
		const CRegistryView& view = Store->Live();
		Initial.bComplete = true;
		Initial.Files = view.GetFileCount();
		Initial.Records = view.GetRecordCount();
		Initial.TotalMs = MillisecondsSince(StartTimestamp);
		Initial.Analyzed = Counters.Analyzed;
		Initial.Hashed = Counters.Hashed;
		Initial.ReEvaluated = Counters.ReEvaluated;
		bScanCompletedPending = true;
		if (Repairs != nullptr)
		{
			Repairs->OnInitialScanComplete();
		}
		if (Desc.Owner == EAssetRegistryOwner::Project && Initial.EngineAnalyzed > 0u)
		{
			const bool bLoaded = std::any_of(
				SnapshotReports.begin(), SnapshotReports.end(), [&] (const SSnapshotFileReport& Report)
			{
				return Report.State == ESnapshotFileState::Loaded && Report.Path == GetEngineSnapshotPath(EngineDir);
			});
			// The engine checkout's own FRT.bat: a project's names its project, which --engine refuses.
			log::Info(
				LogCategory, "{} ({} /Engine files analyzed): run {} assets scan --engine",
				bLoaded ? "Engine.snapshot is older than /Engine" : "no usable Engine.snapshot", Initial.EngineAnalyzed,
				FString::FromPath(EngineDir / "FRT.bat"));
		}
		WriteRulesCache();
	}


	// ---- the module barrier (§6.7, platform::IModuleReleaseListener) ----

	/**
	 * The registry needs no listener before it: its own pool work is loss-aware, and the one job that is not, its meta
	 * repairs' (FinishRepairsInFlight), it waits for at Gate. Gate notes the pool epoch; commits go on
	 * until Discard (what is queued then was gathered with types that are still loaded). If the epoch moved by Discard,
	 * the barrier drained the pool (CancelAllAndDrain), which destroys every completion: Discard drops the old epoch's
	 * queued deltas and counts as lost the scans and the snapshot load that were in flight (conversions and Analyze
	 * jobs tell it themselves, CLostGuard). Commits wait from Discard until the barrier ends; the passes it cut short are
	 * scanned again, and a lost load is finished or submitted again, once it is over (ResumeAfterBarrier: at
	 * OnModuleLoaded, or at the next Pump when no module is loaded again).
	 */
	virtual void OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& Image) override
	{
		switch (Phase)
		{
			case platform::EModuleReleasePhase::Gate:
				bReleasing = true;
				bResumePending = true;
				FinishRepairsInFlight();
				GateEpoch = Pool.GetEpoch();
				break;
			case platform::EModuleReleasePhase::Discard:
				// No commit until the module is gone: what was queued after the drain began may hold tags gathered with its types.
				bCommitsPaused = true;
				if (Pool.GetEpoch() != GateEpoch)
				{
					CountDrainedWorkLost();
				}
				DiscardOldEpochDeltas();
				DiscardOldEpochDeferred();
				break;
			case platform::EModuleReleasePhase::ReleaseTypes:
			{
				// The image's types: their tables stay (records keep their tags while the type is a stub) but are Unbound.
				UnboundTypes.clear();
				const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
				for (uint32 type = 0u; type < types.GetCount(); ++type)
				{
					const reflect::STypeInfo* info = types.Get(static_cast<reflect::TypeId>(type));
					if (info != nullptr && info->bBound && info->Desc != nullptr && Image.Contains(info->Desc))
					{
						UnboundTypes.push_back(static_cast<reflect::TypeId>(type));
					}
				}
				// While the snapshot load owns the store (or its result is not taken yet) the store is not touched here; the
				// load's end reconciles the tables with the type registry (OnLoaded).
				if (bLoading)
				{
					bTypesChangedWhileLoading = true;
				}
				else
				{
					Store->SetTypeTablesBound(UnboundTypes, false);
				}
				break;
			}
			case platform::EModuleReleasePhase::AfterUnload:
				bCommitsPaused = false;
				bReleasing = false;
				if (!bLoading)
				{
					UnbindReleasedTypeTables();
				}
				break;
			default: break;
		}
	}

	/**
	 * Gate: the meta repairs' job in flight (a run of the lifecycle, or the ops it planned) finishes before the barrier's
	 * drain. Its completion is what clears the repairs' working flag and applies what the job wrote (Meta/AssetRepairs.h);
	 * a drain that destroyed it would leave the repairs working for good - no run ever again, and ShutDown waiting for
	 * it. With no job in flight it pumps nothing: the pool's completions - some may be the module's code - are the
	 * drain's to destroy unrun (§6.7 step 3). While a job is in flight, completions are pumped (no registry Pump) until
	 * it is done: any completion due runs then, the module's too, and whatever work they submit is dropped by the drain
	 * that follows. The repairs' job is a run, then at most the ops it planned, each a finite job. A wait of more than
	 * 2 s says so once in the log.
	 */
	void FinishRepairsInFlight ()
	{
		if (Repairs == nullptr)
		{
			return;
		}
		const uint64 start = platform::ReadTimestamp();
		bool bLogged = false;
		for (;;)
		{
			if (!Repairs->IsWorking())
			{
				return;
			}
			Pool.PumpCompletions();
			if (!Repairs->IsWorking())
			{
				return;
			}
			if (!bLogged && MillisecondsSince(start) >= 2000.0)
			{
				bLogged = true;
				log::Info(LogCategory, "a module release waits for the meta repairs' job in flight");
			}
			Pool.WaitForCompletions(0.005);
		}
	}

	/**
	 * After the unload: every table whose type the release left a stub is Unbound too. ReleaseTypes knows a module's types
	 * by their descriptors inside its image (a game DLL's); a type a module registered from descriptors elsewhere (a
	 * test's scoped types) is known only once the type registry released it.
	 */
	void UnbindReleasedTypeTables () { SyncTypeTablesBound(); }

	// Every table Bound exactly while its type is bound in the type registry (a type a load brought back, whether or not
	// the load reports it as changed, and one a release left a stub).
	void SyncTypeTablesBound ()
	{
		std::vector<reflect::TypeId> bound;
		std::vector<reflect::TypeId> unbound;
		const SRegistryTables& tables = GetTables(Store->Live());
		for (uint32 type = 0u; type < tables.Types.size(); ++type)
		{
			const CTypeTable& table = tables.Types[type];
			if (table.Type != type)
			{
				continue;
			}
			const bool bNow = reflect::CTypeRegistry::Get().IsBound(static_cast<reflect::TypeId>(type));
			if (table.bBound != bNow)
			{
				(bNow ? bound : unbound).push_back(static_cast<reflect::TypeId>(type));
			}
		}
		Store->SetTypeTablesBound(bound, true);
		Store->SetTypeTablesBound(unbound, false);
	}

	// After a drain (Discard): the scans and the snapshot load still counted in flight lost their completions.
	void CountDrainedWorkLost ()
	{
		if (bLoading && LoadJob != nullptr)
		{
			bLoadLost = true;
		}
		std::vector<std::pair<uint64, bool>> lost = std::move(ScanPasses);
		ScanPasses.clear();
		for (const auto& [passId, bRescan] : lost)
		{
			--ScansInFlight;
			SPass& pass = Passes.at(passId);
			pass.bLost = true;
			pass.bLostInRelease = true;
			pass.Batch.reset();
			if (bRescan)
			{
				--pass.OutstandingAnalyze;   // the hold
				--pass.RescanHolds;
			}
			else
			{
				pass.bConverted = true;
			}
			CheckPassDone(passId);
		}
	}

	/**
	 * After a module was (re)loaded and its types finalized: the types that came back are bound again; a type that
	 * changed has its table compared with the registry (RefreshTypeTables: a changed TagSchemaHash drops it and its
	 * records are analyzed again), a type that is gone leaves its records StaleTags (analyzed schema-free by their next
	 * pass), pending records of the new types bind, and the passes the barrier cut short are scanned again.
	 */
	virtual void OnModuleLoaded (const platform::SModuleLoadInfo& Info) override
	{
		bCommitsPaused = false;
		bReleasing = false;
		UnboundTypes.clear();
		if (State == EScanState::ShutDown)
		{
			LostInRelease.clear();
			return;
		}
		if (bQuiesced)
		{
			// Nothing is gathered again after Quiesce: the tables only follow which types are bound (in memory).
			LostInRelease.clear();
			SyncTypeTablesBound();
			return;
		}
		ResumeAfterBarrier();
		// Steps parked because their type was a stub (WaitsForReleasedType) are asked again by every load, whether or not
		// a barrier preceded it here and whether or not the load reports their types as changed (an unchanged schema
		// marks no record stale, so nothing else would).
		ReissueDroppedDeferred();
		if (bLoading)
		{
			// The load runs again (or still runs): it decodes against the registry as it is now; OnLoaded reconciles.
			bTypesChangedWhileLoading = true;
			return;
		}
		const uint64 revisionBefore = Store->GetRevision();
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		SyncTypeTablesBound();

		std::vector<reflect::TypeId> changed;
		std::vector<reflect::TypeId> gone;
		for (const uint16 type : Info.ChangedTypes)
		{
			(types.IsBound(type) ? changed : gone).push_back(type);
		}
		std::vector<FString> files = Store->MarkTypesStale(gone);
		SStoreTypeRefresh refresh = Store->RefreshTypeTables(changed);
		Counters.TypeTablesDropped += refresh.Dropped.size();
		Counters.PendingBound += refresh.Bound;
		CountReGathers(refresh.Dropped);
		AppendMoved(files, refresh.StaleFiles);
		if (!changed.empty())
		{
			AppendWaitingDocuments(files);
		}
		if (Store->GetRevision() != revisionBefore)
		{
			PublishedRevision.store(Store->GetRevision(), std::memory_order_release);
		}
		if (State != EScanState::NotStarted)
		{
			RequestFoldersOf(files);
		}
	}

	/**
	 * The end of a barrier: a snapshot load whose completion the drain destroyed is finished (it ran: its result is in
	 * the store) or submitted again (it never started), and the passes the barrier cut short are scanned again.
	 */
	void ResumeAfterBarrier ()
	{
		if (!bResumePending || bReleasing)
		{
			return;
		}
		bResumePending = false;
		ReissueDroppedDeferred();
		if (bLoadLost)
		{
			bLoadLost = false;
			if (LoadJob->bRan.load(std::memory_order_acquire))
			{
				const std::shared_ptr<SLoadJob> job = std::move(LoadJob);
				OnLoaded(std::move(job->Result), job->Milliseconds);
			}
			else
			{
				SubmitLoad();   // also while stopping: OnLoaded is what ends the passes that wait for it
			}
		}
		if (State == EScanState::NotStarted || State == EScanState::ShutDown || bStopping)
		{
			LostInRelease.clear();
			return;
		}
		for (const SLostPass& lost : LostInRelease)
		{
			RequestScan(lost.Mount, lost.Root.View(), lost.bReEvaluateAll, lost.bUnclaimed, lost.bInitial);
		}
		LostInRelease.clear();
		StartPasses();
	}

	// The folders of Files scanned again (their StaleTags records analyzed): each folder once, none below another.
	void RequestFoldersOf (std::span<const FString> Files)
	{
		std::vector<FStringView> folders;
		folders.reserve(Files.size());
		for (const FString& file : Files)
		{
			folders.push_back(GetMountPathParent(file.View()));
		}
		// Shallow folders first: a folder is kept unless it or one of its ancestors already is.
		std::sort(
			folders.begin(), folders.end(),
			[] (FStringView A, FStringView B) { return A.Len() != B.Len() ? A.Len() < B.Len() : A < B; });
		folders.erase(std::unique(folders.begin(), folders.end()), folders.end());
		std::set<FStringView> keptSet;
		std::vector<FStringView> kept;
		for (const FStringView folder : folders)
		{
			bool bCovered = false;
			for (FStringView at = folder; !at.IsEmpty() && !bCovered; at = GetMountPathParent(at))
			{
				bCovered = keptSet.contains(at);
				if (GetMountPathParent(at) == at)
				{
					break;
				}
			}
			if (!bCovered)
			{
				keptSet.insert(folder);
				kept.push_back(folder);
			}
		}
		for (const FStringView folder : kept)
		{
			FStringView mountName;
			FStringView relative;
			if (!SplitMountPath(folder, mountName, relative))
			{
				continue;
			}
			if (const SMount* mount = Mounts->Find(mountName); mount != nullptr)
			{
				RequestScan(mount->Id, folder, false);
			}
		}
	}

	/**
	 * Discard: every queued delta of a pass that carries records made under an older pool epoch is dropped (the drain
	 * between Gate and Discard started a new epoch), its pass marked cut short so that its subtree is scanned again once
	 * the module is back. Deltas of no record (file rows, problems, rule files, RULE002) depend on no type and stay.
	 */
	void DiscardOldEpochDeltas ()
	{
		const uint64 epoch = Pool.GetEpoch();
		for (auto it = Queue.begin(); it != Queue.end();)
		{
			if (it->Pass != 0u && it->Epoch < epoch && !it->Delta.RecordUpserts.empty())
			{
				SPass& pass = Passes.at(it->Pass);
				pass.bLost = true;
				pass.bLostInRelease = true;
				--pass.PendingDeltas;
				++Counters.DiscardedDeltas;
				const uint64 passId = it->Pass;
				it = Queue.erase(it);
				CheckPassDone(passId);
				continue;
			}
			++it;
		}
	}

	// ---- the main-thread step of computed tags and validators (M5 decision 11) ----

	/**
	 * A record of a type that is not bWorkerConstructible commits with ERecordFlags::TagsPending and no computed columns;
	 * its step waits here, in commit order, and runs on the owner thread in slices of DeferredSliceMs per Pump (a row at a
	 * time: a temporary typed instance from the tree, its computed tags, layer 2 with lookups in Live()), then publishes
	 * one follow-up delta: the computed tags alone (SComputedTagsSet: the store writes those columns of the record and its
	 * rows in place and clears TagsPending, upserting nothing again) and the validators' problems added to the file's
	 * Analyze problems. A newer result of the file replaces its step; a step whose record no longer waits (another
	 * Analyze, StaleTags, another type) is dropped. A module barrier drops the steps of an older pool epoch at Discard
	 * (they would run the module's functions on a type the barrier releases) and asks each again, once, when the barrier
	 * is over; a step whose type a release left a stub is parked the same way until the next module load.
	 */
	static constexpr double DeferredSliceMs = 1.0;
	// A slice of WaitUntilSettled, where no frame waits: each slice ends with one commit and one published view.
	static constexpr double SettleSliceMs = 50.0;
	// What a frame keeps for its own end after the step's slice (the slice's checks fall between rows; the snapshot check
	// and Broadcast follow it), so that commit and slice together stay inside FrameBudgetMs, also when the machine is
	// busy: a 5k-row table's first frame (its TagsPending commit, the step's start and rows) ends about here.
	static constexpr double DeferredFrameMarginMs = 0.35;

	// A follow-up's commit, estimated: about 0.1 us per row (one column written in place) and a little for the commit.
	[[nodiscard]] static double EstimatePublishMs (size_t Rows) noexcept
	{
		return 0.05 + 0.0001 * static_cast<double>(Rows);
	}


	struct SDeferredRun
	{
		SDeferredGather Item;
		SAnalyzeInput Input;
		reflect::HDataNode Defaults;
		std::vector<reflect::SDataChild> Rows;   // a table's rows (a data asset: none)
		std::vector<uint64> RowSubIds;           // each row's sub-entry (its SubId), as BeginDeferred matched them
		uint32 Next = 0u;
		std::vector<STagDecl> Tags;                   // a data asset's computed tags
		std::vector<std::vector<STagDecl>> RowTags;   // each row's
		std::vector<SDiagnostic> Diagnostics;
		std::shared_ptr<const CRegistryView> BeganIn;   // the view as the step began (SRegistryDelta::ValidatedIn)
	};


	[[nodiscard]] bool HasDeferredWork () const noexcept
	{
		return !DeferredGathers.empty() || DeferredCurrent.has_value();
	}

	// Whether a slice would make progress now (no barrier between Discard and AfterUnload, no snapshot load, started).
	[[nodiscard]] bool CanRunDeferred () const noexcept
	{
		return HasDeferredWork() && !bCommitsPaused && !bLoading && State != EScanState::NotStarted
			&& State != EScanState::ShutDown && !bQuiesced;
	}

	// Whether Item is its path's newest step: a newer result of the file supersedes it, with no search of the queue.
	[[nodiscard]] bool IsLatestDeferred (const SDeferredGather& Item) const
	{
		const auto it = DeferredLatest.find(Item.Path);
		return it != DeferredLatest.end() && it->second == Item.Generation;
	}

	// Item is done with (published or dropped): its path waits for nothing, unless a newer item came since.
	void RetireDeferred (const SDeferredGather& Item)
	{
		if (const auto it = DeferredLatest.find(Item.Path); it != DeferredLatest.end() && it->second == Item.Generation)
		{
			DeferredLatest.erase(it);
		}
	}

	void QueueDeferred (std::vector<SDeferredGather>&& Items, uint64 Epoch)
	{
		for (SDeferredGather& item : Items)
		{
			item.Epoch = Epoch;
			item.Generation = ++DeferredSerial;
			DeferredLatest.insert_or_assign(item.Path, item.Generation);
			DeferredGathers.push_back(std::move(item));
		}
	}

	void DiscardOldEpochDeferred ()
	{
		const uint64 epoch = Pool.GetEpoch();
		if (DeferredCurrent.has_value() && DeferredCurrent->Item.Epoch < epoch)
		{
			if (IsLatestDeferred(DeferredCurrent->Item))
			{
				DeferredDroppedInRelease.push_back(std::move(DeferredCurrent->Item));
				++Counters.DeferredDropped;
			}
			DeferredCurrent.reset();
		}
		for (auto it = DeferredGathers.begin(); it != DeferredGathers.end();)
		{
			if (it->Epoch < epoch)
			{
				if (IsLatestDeferred(*it))
				{
					DeferredDroppedInRelease.push_back(std::move(*it));
					++Counters.DeferredDropped;
				}
				it = DeferredGathers.erase(it);
				continue;
			}
			++it;
		}
	}

	void ReissueDroppedDeferred ()
	{
		const uint64 epoch = Pool.GetEpoch();
		for (SDeferredGather& item : DeferredDroppedInRelease)
		{
			item.Epoch = epoch;
			DeferredGathers.push_back(std::move(item));
		}
		DeferredDroppedInRelease.clear();
	}

	// Whether Item's type or row type is a stub a module release left (registered, not bound): its step waits for the
	// module to load again (parked with the steps a barrier dropped), since nothing else would ask for it again.
	[[nodiscard]] static bool WaitsForReleasedType (const SDeferredGather& Item)
	{
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		const auto isStub = [&types] (reflect::TypeId Type)
		{
			return Type != reflect::InvalidTypeId && types.Get(Type) != nullptr && !types.IsBound(Type);
		};
		return isStub(Item.Type) || isStub(Item.RowType);
	}

	// Parks Item until the next module load (ReissueDroppedDeferred), as a barrier's Discard parks a dropped step (not
	// counted in DeferredDropped: that counts what barriers drop). It stays its path's latest step.
	void ParkDeferred (SDeferredGather&& Item) { DeferredDroppedInRelease.push_back(std::move(Item)); }

	// The record Item is for, while it still waits for this step (TagsPending, not StaleTags, the same bound types).
	[[nodiscard]] std::optional<SRecordId> FindWaitingRecord (const SDeferredGather& Item) const
	{
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		if (!types.IsBound(Item.Type) || (Item.RowType != reflect::InvalidTypeId && !types.IsBound(Item.RowType))
			|| Item.Tree == nullptr)
		{
			return std::nullopt;
		}
		const CRegistryView& view = Store->Live();
		const std::optional<SRecordId> record = view.FindByPath(Item.Path.View());
		SAssetData data;
		if (!record.has_value() || record->IsSubEntry() || !view.GetRecord(*record, data) || data.MountPath != Item.Path
			|| data.Type != Item.Type || !HasAnyFlags(data.Flags, ERecordFlags::TagsPending)
			|| HasAnyFlags(data.Flags, ERecordFlags::StaleTags))
		{
			return std::nullopt;
		}
		return record;
	}

	bool BeginDeferred (SDeferredGather&& Item)
	{
		if (!IsLatestDeferred(Item))
		{
			return false;   // superseded: the newer item runs (or ran) instead
		}
		if (WaitsForReleasedType(Item))
		{
			ParkDeferred(std::move(Item));   // stays its path's latest: the module's next load asks for it again
			return false;
		}
		const std::optional<SRecordId> record = FindWaitingRecord(Item);
		FStringView mountName;
		FStringView relative;
		const SMount* mount = record.has_value() && SplitMountPath(Item.Path.View(), mountName, relative)
			? Mounts->Find(mountName)
			: nullptr;
		std::optional<SAnalyzeInput> input =
			mount != nullptr ? SAnalyzeInput::FromMount(*mount, Item.Path.View()) : std::nullopt;
		if (!input.has_value())
		{
			RetireDeferred(Item);
			return false;
		}
		SDeferredRun& run = DeferredCurrent.emplace();
		run.Item = std::move(Item);
		run.BeganIn = Store->Acquire();
		run.Input = std::move(*input);
		if (run.Item.RowType != reflect::InvalidTypeId)
		{
			// Only the rows Analyze registered (the record's sub-entries of the row type): a row the gatherer refused
			// (ROW001, no map) gets no instance and no validator, as on a worker.
			// Their labels straight from SUBENTRY (GetRecord would build each one's "path#label": 5,000 for a 5k-row
			// table, in the frame that starts its step), matched to the tree's rows as PublishDeferred matches them.
			const CRegistryView& view = Store->Live();
			const SRegistryTables& tables = GetTables(view);
			std::vector<FStringView> labels;
			std::vector<uint64> subIds;
			view.ForEachSubEntry(*record, [&] (SRecordId Sub)
			{
				const uint32 sub = Sub.Value & ~SubEntryBit;
				if (view.IsValid(Sub) && tables.SubEntries.Type[sub] == run.Item.RowType)
				{
					labels.push_back(tables.Names.Get(tables.SubEntries.Key[sub]));
					subIds.push_back(tables.SubEntries.SubId[sub]);
				}
			});
			CRowMatcher registered(std::move(labels));
			const reflect::HDataNode root = run.Item.Tree->GetRoot();
			if (const reflect::HDataNode defaults = root.FindChild("Defaults");
				defaults.IsMap() && defaults.GetCount() != 0u)
			{
				run.Defaults = defaults;
			}
			if (const reflect::HDataNode rows = root.FindChild("Rows"); rows.IsMap())
			{
				for (const reflect::SDataChild& row : rows.GetChildren())
				{
					if (const uint32 index = registered.Find(row.Key); index != ~0u)
					{
						run.Rows.push_back(row);
						run.RowSubIds.push_back(subIds[index]);
					}
				}
			}
			run.RowTags.resize(run.Rows.size());
		}
		return true;
	}

	void RunDeferredObject (
		SDeferredRun& Run,
		reflect::TypeId Type,
		std::span<const reflect::HDataNode> Layers,
		FStringView Prefix,
		std::vector<STagDecl>& Tags)
	{
		// The worker's typed half, one function for both (Pipeline/Gather.h), with the live view's lookups.
		const reflect::SValidateLookup lookup = validation::MakeViewLookup(Store->Live());
		GatherTypedObject(Type, Layers, Run.Input, &lookup, Prefix, Tags, Run.Diagnostics);
	}

	/**
	 * Runs the waiting steps for about BudgetMs (< 0: until none waits), at least one row or object per call. The records
	 * finished in one call go into one follow-up delta, committed as the call ends: one journal append and one published
	 * view per slice, not per record. A step resumed from an earlier call has a commit of its own when others came since it
	 * began. A bounded call leaves a table's follow-up to the next call, which starts with it, when what is left of its
	 * budget cannot hold the follow-up's commit (EstimatePublishMs); an unbounded one publishes it at once.
	 */
	void RunDeferredSlice (double BudgetMs)
	{
		if (bLoading || State == EScanState::NotStarted || State == EScanState::ShutDown)
		{
			return;
		}
		const uint64 start = platform::ReadTimestamp();
		const auto remaining = [&] { return BudgetMs >= 0.0 ? BudgetMs - MillisecondsSince(start) : 1e30; };
		SRegistryDelta batch;
		RunDeferredSteps(remaining, BudgetMs >= 0.0, batch);
		CommitDelta(std::move(batch));
	}

	// Remaining: the slice's milliseconds left (negative once over); bBounded false runs until no step waits.
	void RunDeferredSteps (TFunctionRef<double()> Remaining, bool bBounded, SRegistryDelta& Batch)
	{
		const auto Spent = [&] { return Remaining() <= 0.0; };
		bool bDidOne = false;   // at least one row or object per call, also when a table resumes mid-way
		while (HasDeferredWork())
		{
			if (!DeferredCurrent.has_value())
			{
				SDeferredGather item = std::move(DeferredGathers.front());
				DeferredGathers.pop_front();
				if (!BeginDeferred(std::move(item)))
				{
					continue;
				}
			}
			SDeferredRun& run = *DeferredCurrent;
			if (!IsLatestDeferred(run.Item))
			{
				DeferredCurrent.reset();   // a newer result of the file came while this step was under way
				continue;
			}
			if (run.Item.RowType == reflect::InvalidTypeId)
			{
				const reflect::HDataNode layers[] = { run.Item.Tree->GetRoot() };
				RunDeferredObject(run, run.Item.Type, layers, FStringView(), run.Tags);
				bDidOne = true;
			}
			else
			{
				FString prefix;
				for (; run.Next < run.Rows.size(); ++run.Next)
				{
					if (bDidOne && Spent())
					{
						return;
					}
					const reflect::SDataChild& row = run.Rows[run.Next];
					reflect::HDataNode layers[2];
					uint32 count = 0u;
					if (run.Defaults.IsValid())
					{
						layers[count++] = run.Defaults;
					}
					if (row.Value.IsMap())
					{
						layers[count++] = row.Value;
					}
					prefix = "Rows.";
					prefix += row.Key;
					RunDeferredObject(
						run, run.Item.RowType, std::span<const reflect::HDataNode>(layers, count), prefix.View(),
						run.RowTags[run.Next]);
					bDidOne = true;
				}
				if (bDidOne && bBounded && EstimatePublishMs(run.Rows.size()) > Remaining())
				{
					// A table's follow-up writes a column per row: when what its rows left of the slice cannot hold that, the
					// next call starts with it instead of running over the frame.
					return;
				}
			}
			if (!PublishDeferred(run, Batch))
			{
				RetireDeferred(run.Item);
			}
			DeferredCurrent.reset();
			if (Batch.ValidatedIn != nullptr && Batch.ValidatedIn->GetRevision() != Store->GetRevision())
			{
				// A step resumed from an earlier call, with commits since it began. A delta's records are judged against the one
				// view it names (MarkStaleValidations), and the steps that follow begin with the present one.
				CommitDelta(std::move(Batch));
				Batch = SRegistryDelta {};
			}
			if (Spent())
			{
				return;
			}
		}
	}

	// Run's follow-up, appended to Batch: the computed tags of the record or of its rows (SComputedTagsSet, which clears
	// TagsPending), and the file's Analyze problems with the validators' (under its folder's Validation overrides). True
	// when the step was parked instead (its type a stub since its rows ran: computed again after the next load).
	bool PublishDeferred (SDeferredRun& Run, SRegistryDelta& Batch)
	{
		if (WaitsForReleasedType(Run.Item))
		{
			ParkDeferred(std::move(Run.Item));
			return true;
		}
		const std::optional<SRecordId> record = FindWaitingRecord(Run.Item);
		if (!record.has_value())
		{
			return false;
		}
		const CRegistryView& view = Store->Live();
		Batch.ValidatedAtRevision = Run.BeganIn->GetRevision();   // the same for every step of the batch (RunDeferredSteps)
		Batch.ValidatedIn = Run.BeganIn;
		SComputedTagsSet& computed = Batch.ComputedTags.emplace_back();
		computed.FileMountPath = Run.Item.Path;
		computed.Type = Run.Item.Type;
		computed.RowType = Run.Item.RowType;
		if (Run.Item.RowType == reflect::InvalidTypeId)
		{
			computed.Tags = std::move(Run.Tags);
		}
		else
		{
			computed.Rows.reserve(Run.Rows.size());
			for (uint32 row = 0u; row < Run.Rows.size(); ++row)
			{
				computed.Rows.push_back(SComputedTagRow { Run.RowSubIds[row], std::move(Run.RowTags[row]) });
			}
		}
		if (!Run.Diagnostics.empty())
		{
			SProblemsSet& problems = Batch.Problems.emplace_back();
			problems.Subject = Run.Item.Path;
			problems.Source = EProblemSource::Analyze;
			view.ForEachDiagnosticAt(Run.Item.Path.View(), [&] (EProblemSource Source, const SDiagnostic& Diagnostic)
			{
				if (Source == EProblemSource::Analyze)
				{
					problems.Diagnostics.push_back(Diagnostic);
				}
			});
			for (SDiagnostic& diagnostic : Run.Diagnostics)
			{
				diagnostic.Subject = Run.Item.Path;
				if (Run.Item.Scope != nullptr)
				{
					Rules->ApplyValidation(*Run.Item.Scope, diagnostic);   // as RunAnalyze does for a worker's problems
				}
				problems.Diagnostics.push_back(std::move(diagnostic));
			}
		}
		++Counters.DeferredGathers;
		return false;
	}

	/**
	 * The documents and CSV tables that wait for a type: analyzed while no process registered it (Schemaless | StaleTags
	 * from the Document importer, or from DataTable.Csv for an unknown RowType), or kept with their tags while a module release left their type a stub (StaleTags from
	 * MarkTypesStale). A module load may have brought their types, so their folders are scanned again (the scan analyzes
	 * those whose types are bound now).
	 */
	void AppendWaitingDocuments (std::vector<FString>& Files) const
	{
		const CRegistryView& view = Store->Live();
		view.ForEachRecord([&] (SRecordId Record)
		{
			// A CSV table names its row type in its settings (RowType), so it waits for a module the same way a document does.
			const FStringView importer = view.GetImporterName(Record);
			SAssetData data;
			if ((importer == "Document" || importer == "DataTable.Csv") && view.GetRecord(Record, data)
				&& HasAnyFlags(data.Flags, ERecordFlags::StaleTags))
			{
				Files.push_back(std::move(data.MountPath));
			}
		});
	}

	// ---- commits ----

	void CommitDelta (SRegistryDelta&& Delta)
	{
		if (Delta.IsEmpty())
		{
			return;
		}
		const uint64 start = platform::ReadTimestamp();
		// A delta of id ledger redirects alone is never journaled (every start reads the files again) and leaves the snapshot
		// as it was: no record changed.
		std::vector<SIdLedgerSet> ledgers = std::move(Delta.IdLedgers);
		const bool bLedgersOnly = Delta.IsEmpty();
		Delta.IdLedgers = std::move(ledgers);
		// Broken or not (Journal.h, protocol step 4): a broken journal keeps the commit in memory, and the restart after
		// the full write its break triggers writes it into the next journal.
		if (Journal.has_value() && !bLedgersOnly)
		{
			FString error;
			if (!Journal->Append(Delta, Store->GetRevision() + 1u, &error) && !bJournalBreakLogged)
			{
				bJournalBreakLogged = true;
				log::Warning(LogCategory, "the registry journal broke ({}): a full snapshot is written instead", error);
			}
		}
		Store->Commit(std::move(Delta));
		++Counters.Committed;
		// Records whose validators' DATA007 may be stale now (the store flagged them StaleTags): their folders are scanned
		// again, which analyzes them (open item 14).
		if (const std::vector<FString>& revalidate = Store->GetLastCommitStats().RevalidateFiles;
			!revalidate.empty() && State != EScanState::NotStarted && State != EScanState::ShutDown && !bStopping)
		{
			Counters.Revalidated += revalidate.size();
			RequestFoldersOf(revalidate);
		}
		const double milliseconds = MillisecondsSince(start);
		Counters.CommitMs += milliseconds;
		if (!Initial.bComplete)
		{
			Initial.CommitMs += milliseconds;
		}
		PublishedRevision.store(Store->GetRevision(), std::memory_order_release);
		RecordsSinceSnapshot += Store->GetLastCommitStats().RecordsChanged;
		bSnapshotDirty = bSnapshotDirty || !bLedgersOnly;
		LastCommitTimestamp = platform::ReadTimestamp();
	}

	// Returns whether it committed anything.
	bool CommitQueued (bool bUnbounded)
	{
		if (bCommitsPaused)
		{
			return false;   // a module barrier is running (Gate .. AfterUnload)
		}
		const uint64 start = platform::ReadTimestamp();
		const bool bAny = !Queue.empty();
		while (!Queue.empty())
		{
			SQueuedDelta item = std::move(Queue.front());
			Queue.pop_front();
			if (Repairs != nullptr && item.Pass != 0u)
			{
				std::vector<FString>& dirty = Passes.at(item.Pass).Dirty;
				for (const SFileUpsert& upsert : item.Delta.FileUpserts)
				{
					dirty.push_back(upsert.MountPath);
				}
				dirty.insert(dirty.end(), item.Delta.FileRemoves.begin(), item.Delta.FileRemoves.end());
				dirty.insert(dirty.end(), item.Delta.FolderRemoves.begin(), item.Delta.FolderRemoves.end());
			}
			if (item.Pass != 0u && item.Delta.ValidatedIn == nullptr)
			{
				// Records re-evaluated from the pass's view, not analyzed: a commit since that view may have flagged one, or
				// brought its main-thread step's tags.
				for (SRecordUpsert& upsert : item.Delta.RecordUpserts)
				{
					KeepLiveState(Store->Live(), upsert);
				}
			}
			CommitDelta(std::move(item.Delta));
			QueueDeferred(std::move(item.Deferred), item.Epoch);
			RequestCompanionFolderScans(item.Pass);
			if (item.Pass != 0u)
			{
				--Passes.at(item.Pass).PendingDeltas;
				CheckPassDone(item.Pass);
			}
			if (bUnbounded)
			{
				if (Store->NeedsCompaction())
				{
					Compact();
				}
			}
			else if (MillisecondsSince(start) >= Desc.FrameBudgetMs)
			{
				break;
			}
		}
		return bAny;
	}

	/**
	 * RULE002 of a folder depends on its files' classes, and a record elsewhere can switch one (a glTF that stops naming
	 * a buffer in another folder makes it Unclaimed). A folder the committing pass does not cover gets a subtree pass of
	 * its own, queued behind this one, which recomputes its RULE002 from a view that holds this pass's records.
	 */
	void RequestCompanionFolderScans (uint64 PassId)
	{
		const std::vector<FString>& changed = Store->GetLastCommitStats().CompanionClassChanges;
		if (changed.empty())
		{
			return;
		}
		const auto pass = Passes.find(PassId);
		for (const FString& file : changed)
		{
			const FStringView folder = GetMountPathParent(file);
			FStringView mountName;
			FStringView relative;
			if ((pass != Passes.end() && IsMountPathAtOrBelow(folder, pass->second.Root.View()))
				|| !SplitMountPath(file, mountName, relative))
			{
				continue;
			}
			if (const SMount* mount = Mounts->Find(mountName); mount != nullptr)
			{
				RequestScan(mount->Id, folder, false, true);
			}
		}
	}

	void Compact ()
	{
		Store->Compact();
		++Counters.Compactions;
		PublishedRevision.store(Store->GetRevision(), std::memory_order_release);
	}

	[[nodiscard]] bool HasWorkInFlight () const noexcept
	{
		return bLoading || ScansInFlight != 0u || ConversionsInFlight != 0u || AnalyzeTasksInFlight != 0u
			|| UnclaimedTasksInFlight != 0u;
	}

	[[nodiscard]] bool IsIdle () const noexcept
	{
		if (bQuiesced)
		{
			return true;   // nothing is committed any more: what is left will never be
		}
		if (HasWorkInFlight() || !Queue.empty() || !Retries.empty() || !WatchEvents.empty() || bMountRulesChanged
			|| !Passes.empty() || HasDeferredWork())
		{
			return false;
		}
		return std::all_of(
			MountQueues.begin(), MountQueues.end(), [] (const SMountQueue& Queue) { return Queue.Requests.empty(); });
	}

	// The records whose computed tags are not in (TagsPending), counted once per revision of the store. None while a worker
	// loads the snapshots: the store is that worker's then.
	[[nodiscard]] uint32 CountPendingRecords () const noexcept
	{
		if (bLoading)
		{
			return 0u;
		}
		const SRegistryTables& tables = GetTables(Store->Live());
		if (PendingCountRevision != tables.Revision)
		{
			PendingCountRevision = tables.Revision;
			PendingCount = 0u;
			for (uint32 row = 0u; row < tables.Assets.File.Size(); ++row)
			{
				PendingCount += tables.Assets.File[row] != InvalidRow
						&& HasAnyFlags(tables.Assets.Flags[row], ERecordFlags::TagsPending)
					? 1u
					: 0u;
			}
		}
		return PendingCount;
	}

	void Pump (bool bUnbounded)
	{
		if (bQuiesced)
		{
			Broadcast();   // what a barrier changed in memory (bound tables) still reaches the listeners
			return;
		}
		const uint64 frameStart = platform::ReadTimestamp();   // the step's slice counts the whole call against the frame
		ResumeAfterBarrier();                                  // a barrier no module load followed (an Unload alone)
		if (State == EScanState::NotStarted || State == EScanState::ShutDown || bLoading)
		{
			return;
		}
		if (State == EScanState::Ready && !bStopping)
		{
			ProcessWatchEvents();
		}
		SubmitDueRetries();
		StartPasses();
		const bool bCommitted = CommitQueued(bUnbounded);
		if (!bCommitsPaused && HasDeferredWork())
		{
			// The main-thread step takes what the frame's commit budget left, at most DeferredSliceMs (the per-frame gates
			// count both), and nothing when the commits used it all, so they go first. A frame that committed nothing
			// still runs one row, so that a FrameBudgetMs of 0 makes progress.
			const double remaining = Desc.FrameBudgetMs - DeferredFrameMarginMs - MillisecondsSince(frameStart);
			if (bUnbounded)
			{
				RunDeferredSlice(bSettling ? SettleSliceMs : DeferredSliceMs);
			}
			else if (remaining > 0.0 || !bCommitted)
			{
				RunDeferredSlice(std::clamp(remaining, 0.0, DeferredSliceMs));
			}
		}
		StartPasses();
		if (Repairs != nullptr && Desc.Lifecycle->bLive && State == EScanState::Ready && !bStopping)
		{
			Repairs->Tick(GetLifecycleNowMs());
		}
		if (IsIdle())
		{
			if (Store->NeedsCompaction())
			{
				Compact();
			}
			MaybeWriteSnapshot(true);
		}
		else
		{
			MaybeWriteSnapshot(false);
		}
		Broadcast();
	}

	// The pump loop of every wait: completions, unbounded commits, retry deadlines.
	bool WaitUntilImpl (TFunctionRef<bool()> Done, double TimeoutSeconds)
	{
		const uint64 deadline = TimeoutSeconds >= 0.0 ? platform::MakeDeadline(TimeoutSeconds) : ~0ull;
		for (;;)
		{
			Pool.PumpCompletions();
			Pump(true);
			if (Done())
			{
				return true;
			}
			const uint64 now = platform::ReadTimestamp();
			if (now >= deadline)
			{
				return false;
			}
			const bool bDeferredRunnable = CanRunDeferred();
			if (!HasWorkInFlight() && !bSnapshotWriteInFlight && !bRulesCacheWriteInFlight && Queue.empty()
				&& Retries.empty() && !bDeferredRunnable && !Pool.GetStats().CompletionsWaiting && Pool.IsIdle())
			{
				return Done();   // nothing could change any more
			}
			if (bDeferredRunnable)
			{
				continue;   // the main-thread step goes on in the next round's Pump, slice by slice
			}
			double wait = SecondsToNextRetry();
			if (deadline != ~0ull)
			{
				const double remaining = platform::TimestampToSeconds(deadline - now);
				wait = wait < 0.0 ? remaining : std::min(wait, remaining);
			}
			Pool.WaitForCompletions(wait);
		}
	}

	void Broadcast ()
	{
		const uint64 revision = Store->GetRevision();
		if (revision == BroadcastRevision && !bScanCompletedPending)
		{
			return;
		}
		if (AssetsChanged.IsEmpty())
		{
			BroadcastRevision = revision;   // nobody listens: no change set is built
			bScanCompletedPending = false;
			return;
		}
		SAssetChangeSet changes;
		changes.Revision = revision;
		changes.bScanCompleted = std::exchange(bScanCompletedPending, false);
		if (revision != BroadcastRevision)
		{
			std::vector<SRecordChange> window;
			const bool bComplete = Store->ForEachChangeSince(
				BroadcastRevision, [&] (const SRecordChange& Change) { window.push_back(Change); });
			if (!bComplete || window.empty())
			{
				// The ring cannot list it (an image, a compaction, an overflow) or no record changed (file rows,
				// problems): listeners re-run what they show.
				changes.bRefreshAll = true;
			}
			if (bComplete)
			{
				AddRecordChanges(window, changes);
			}
		}
		BroadcastRevision = revision;
		if (!changes.IsEmpty())
		{
			AssetsChanged.Broadcast(changes);
		}
	}

	// ---- writes (the writer only) ----

	/**
	 * Rules.cache, written on a worker like the snapshot (a flushed atomic write costs a frame on the owner thread): the
	 * worker takes the listing itself (CRulesEngine is thread-safe), so a write asked for while one runs is coalesced into
	 * one more write of the newest listing once it ends. ShutDown waits for it. IsIdle and Flush do not: whoever needs the file
	 * on disk waits for the pool too.
	 */
	void WriteRulesCache ()
	{
		if (!Desc.bWriter || bQuiesced)
		{
			return;
		}
		if (bRulesCacheWriteInFlight)
		{
			bRulesCacheDirty = true;
			return;
		}
		bRulesCacheWriteInFlight = true;
		bRulesCacheDirty = false;
		auto error = std::make_shared<std::optional<FString>>();
		Pool.Submit(
			jobs::EWorkPriority::Low, jobs::NoCancelGroup,
			[error, rules = Rules.get(), path = GetRulesCachePath(OwnerRoot)] ()
		{
			FString text;
			if (!assets::WriteRulesCache(path, rules->GetListing(), &text))
			{
				*error = std::move(text);
			}
		}, [this, error, guard = CLostGuard([this] { bRulesCacheWriteInFlight = false; })] () mutable
		{
			guard.Dismiss();
			bRulesCacheWriteInFlight = false;
			if (error->has_value())
			{
				log::Warning(LogCategory, "Rules.cache not written: {}", **error);
			}
			if (bRulesCacheDirty)
			{
				WriteRulesCache();
			}
		});
	}

	void MaybeWriteSnapshot (bool bIdle)
	{
		if (!Desc.bWriter || !ProjectId.IsValid() || bSnapshotWriteInFlight || State != EScanState::Ready
			|| !bSnapshotDirty || bStopping)
		{
			return;
		}
		const bool bBatch = RecordsSinceSnapshot >= Desc.SnapshotBatchRecords;
		const bool bIdleLong = bIdle
			&& platform::TimestampToSeconds(platform::ReadTimestamp() - LastCommitTimestamp)
				>= Desc.SnapshotIdleSeconds;
		const bool bJournalBroken = Journal.has_value() && Journal->IsBroken();
		if (bBatch || bIdleLong || bJournalBroken)
		{
			BeginSnapshotWrite(jobs::EWorkPriority::Low);
		}
	}

	void BeginSnapshotWrite (jobs::EWorkPriority Priority)
	{
		auto job = std::make_shared<SSnapshotJob>();
		job->View = Store->Acquire();
		job->Mounts = SnapshotMounts;
		job->Path = SnapshotPath;
		job->ProjectId = ProjectId;
		job->RulesBasis = Rules->GetRulesBasis(bWithEngineFallback);
		if (Journal.has_value())   // a broken one too: the restart mends it
		{
			job->Restart = Journal->BeginRestart(job->View->GetRevision());
			job->bHasRestart = true;
		}
		RecordsSinceSnapshot = 0u;
		bSnapshotDirty = false;
		bSnapshotWriteInFlight = true;
		Pool.Submit(Priority, jobs::NoCancelGroup, [job] ()
		{
			job->bWritten = WriteSnapshot(
				*job->View, job->Mounts, job->Path, job->ProjectId, job->RulesBasis, &job->Error, &job->Stats);
			if (job->bWritten && job->bHasRestart)
			{
				(void)job->Restart.Prepare();   // FinishRestart restarts on the owner thread when this failed
			}
		}, [this, job, guard = CLostGuard([this]
		{
			bSnapshotWriteInFlight = false;
			bSnapshotDirty = true;
		})] () mutable
		{
			guard.Dismiss();
			OnSnapshotWritten(*job);
		});
	}

	void OnSnapshotWritten (SSnapshotJob& Job)
	{
		bSnapshotWriteInFlight = false;
		if (!Job.bWritten)
		{
			log::Warning(LogCategory, "{} not written: {}", FString::FromPath(Job.Path.filename()), Job.Error);
			bSnapshotDirty = true;
			return;
		}
		++Counters.SnapshotsWritten;
		LastSnapshotStats = Job.Stats;
		if (Job.bHasRestart && Journal.has_value())
		{
			FString error;
			if (!Journal->FinishRestart(std::move(Job.Restart), &error) && !error.IsEmpty())
			{
				log::Warning(LogCategory, "the registry journal was not restarted: {}", error);
			}
			if (Job.Restart.HoldsFile())
			{
				// The replaced journal's handle (a stale restart's: the new one's), closed on a worker, off the frame (Journal.h).
				Pool.Submit(
					jobs::EWorkPriority::Low, jobs::NoCancelGroup,
					[replaced = std::move(Job.Restart)] () mutable { replaced = CJournalRestart(); });
			}
			if (!Journal->IsBroken())
			{
				bJournalBreakLogged = false;   // the next break is logged again
			}
		}
	}

	bool WriteSnapshotNow ()
	{
		if (!Desc.bWriter || !ProjectId.IsValid() || State == EScanState::NotStarted || State == EScanState::ShutDown
			|| bLoading || bQuiesced)
		{
			return false;
		}
		WaitUntil([&] { return !bSnapshotWriteInFlight; }, -1.0);
		const uint64 written = Counters.SnapshotsWritten;
		BeginSnapshotWrite(jobs::EWorkPriority::High);
		WaitUntil([&] { return !bSnapshotWriteInFlight; }, -1.0);
		return Counters.SnapshotsWritten > written;
	}

	// ---- quiesce and shut-down ----

	/**
	 * The exit order's registry half (decision 6). The exit snapshot is written only when nothing was left undone. A pass
	 * cut short persists nothing that claims work it did not do (a file analyzed later keeps its old row, the RULEFILES
	 * rows wait for the pass's last delta) and completes no initial scan (FinishPass), so what was committed is in the
	 * journal either way, and the next start's scan finds the rest. The deferred computed tags run before it, with the
	 * module's types bound, so the snapshot holds every game type table with its tags and the start after it gathers
	 * nothing. Afterwards bQuiesced gates every write.
	 */
	void Quiesce ()
	{
		if (bQuiesced || State == EScanState::ShutDown)
		{
			return;
		}
		if (State == EScanState::NotStarted)
		{
			bQuiesced = true;
			bStopping = true;
			return;
		}
		if (Repairs != nullptr)
		{
			// No new run or op starts; the one in flight finishes (an op is journalled either way).
			Repairs->ShutDown();
			WaitUntilImpl([this] { return !Repairs->IsWorking(); }, -1.0);
		}
		Unsubscribe();
#if FRT_WITH_DEV_TOOLS
		SetBatchHooks({}, {});
#endif
		// The main-thread steps waiting now are finished, so the records leave as complete as they were gathered.
		while (CanRunDeferred())
		{
			RunDeferredSlice(-1.0);
		}
		const bool bWasComplete = State == EScanState::Ready && IsIdle();
		bStopping = true;
		WatchEvents.clear();
		bMountRulesChanged = false;
		for (SMountQueue& queue : MountQueues)
		{
			queue.Requests.clear();
		}
		Pool.Cancel(CancelGroup);
		// Scans and the snapshot load cannot be cancelled; the cancelled tasks' completions report themselves lost.
		WaitUntil([&]
		{
			return !HasWorkInFlight() && Retries.empty() && Passes.empty() && !bSnapshotWriteInFlight
				&& !bRulesCacheWriteInFlight;
		}, -1.0);
		CommitQueued(true);
		while (CanRunDeferred())
		{
			RunDeferredSlice(-1.0);
		}
		if (bWasComplete && Desc.bSnapshotAtShutDown && Desc.bWriter && ProjectId.IsValid() && bSnapshotDirty)
		{
			BeginSnapshotWrite(jobs::EWorkPriority::High);
			WaitUntil([&] { return !bSnapshotWriteInFlight; }, -1.0);
		}
		// The last commits may have finished a pass that asked for Rules.cache: its write (and its completion, which
		// holds this) ends before the registry does.
		WaitUntil([&] { return !bRulesCacheWriteInFlight; }, -1.0);
		if (Journal.has_value())
		{
			Journal->Close();
			Journal.reset();
		}
		bQuiesced = true;
	}

	// After Quiesce (run here when nothing ran it): nothing is left to do, and nothing is written.
	void ShutDown ()
	{
		if (State == EScanState::ShutDown)
		{
			return;
		}
		Quiesce();
		State = EScanState::ShutDown;
	}

	SAssetRegistryDesc Desc;
	std::shared_ptr<const CMountTable> Mounts;
	jobs::CWorkerPool& Pool;
	std::unique_ptr<CRegistryStore> Store;
	std::unique_ptr<CRulesEngine> Rules;
	uint64 CancelGroup = 0u;
	EScanState State = EScanState::NotStarted;
	bool bLoading = false;
	bool bStopping = false;
	bool bQuiesced = false;   // Quiesce ran (decision 6): no file is written, no work starts, Pump commits nothing
	// Per stable type name: how many times its table was dropped and its records gathered again (GetTypeReGatherCount).
	TStringMap<uint32> ReGathers;

	std::filesystem::path EngineDir;
	std::filesystem::path OwnerRoot;
	std::filesystem::path SnapshotPath;
	std::vector<MountId> SnapshotMounts;
	std::vector<FString> SnapshotMountNames;
	bool bWithEngineFallback = true;
	SGuid ProjectId;
	std::optional<CRegistryJournal> Journal;
	bool bJournalBreakLogged = false;
	std::vector<SSnapshotFileReport> SnapshotReports;
	std::vector<SDiagnostic> MountRuleDiagnostics;

	std::vector<SMountQueue> MountQueues;
	std::map<uint64, SPass> Passes;
	uint64 NextPassId = 1u;
	uint32 InitialPassesLeft = 0u;
	std::deque<SQueuedDelta> Queue;
	std::vector<SRetry> Retries;
	TStringMap<uint64> LastRequested;
	uint64 NextRequest = 1u;
	uint32 ScansInFlight = 0u;
	uint32 ConversionsInFlight = 0u;
	uint32 AnalyzeTasksInFlight = 0u;
	uint32 UnclaimedTasksInFlight = 0u;

	std::vector<SDelegateHandle> Subscriptions;
#if FRT_WITH_DEV_TOOLS
	// SetBatchHooks, and the subscriptions to the source folders, made while OnSourcesBatch is set.
	TUniqueFunction<void(std::span<const SFileChange>)> OnSourcesBatch;
	TUniqueFunction<void()> OnContentBatch;
	std::vector<SDelegateHandle> SourceSubscriptions;
#endif
	std::vector<SWatchEvent> WatchEvents;
	bool bMountRulesChanged = false;
	bool bIdLedgerChanged = false;                                 // the watcher saw an owner root's Schemas/Ids.lock.yml change
	TStringMap<SIdLedgerSet> LastLedgerSets;                       // ReloadIdLedgers: the set last sent per root (none: empty)
	FString SourceChangedForTest;                                  // CAssetRegistry::SetSourceChangedForTest
	FStringSet AnalyzeRequests;                                    // CAssetRegistry::RequestAnalyze, until a conversion covers them
	void (*AnalyzeHookForTest)(FStringView MountPath) = nullptr;   // CAssetRegistry::SetAnalyzeHookForTest


	// The module barrier (§6.7): commits wait from Discard to AfterUnload; the image's types unbound at ReleaseTypes; the
	// passes it cut short, scanned again when it is over (ResumeAfterBarrier).
	struct SLostPass
	{
		uint32 Mount = 0u;
		FString Root;
		bool bReEvaluateAll = false;
		bool bInitial = false;
		bool bUnclaimed = false;
	};


	bool bCommitsPaused = false;
	bool bReleasing = false;
	bool bResumePending = false;   // a barrier began: ResumeAfterBarrier has work once it ends
	bool bListening = false;
	uint64 GateEpoch = 0u;   // the pool epoch at Gate: moved by Discard means the pool was drained
	std::vector<reflect::TypeId> UnboundTypes;
	std::vector<SLostPass> LostInRelease;
	std::vector<std::pair<uint64, bool>> ScanPasses;   // the scans in flight: (pass, a re-conversion's rescan)


	// The snapshot load in flight (kept so that a drain cannot lose it), and whether a drain destroyed its completion.
	struct SLoadJob
	{
		std::vector<SSnapshotSource> Sources;
		std::vector<SMountUpsert> Mounts;
		SSnapshotLoadResult Result;
		double Milliseconds = 0.0;
		std::atomic<bool> bRan = false;
	};


	std::shared_ptr<SLoadJob> LoadJob;
	bool bLoadLost = false;
	bool bTypesChangedWhileLoading = false;   // a barrier ran while the store was loading: OnLoaded reconciles
	FString MetaUnreadableForTest;            // CAssetRegistry::SetMetaUnreadableForTest
	TStringMap<uint32> MetaReadRetries;       // a file's re-reads of a meta that changed while read (SConversion::MetaChanged)

	SAssetRegistryCounters Counters;
	SInitialScanReport Initial;
	uint64 StartTimestamp = 0u;

	bool bSnapshotWriteInFlight = false;
	bool bSnapshotDirty = false;
	bool bRulesCacheWriteInFlight = false;
	bool bRulesCacheDirty = false;   // asked for again while one was written
	uint64 RecordsSinceSnapshot = 0u;
	uint64 LastCommitTimestamp = 0u;
	SSnapshotWriteStats LastSnapshotStats;

	TMulticastDelegate<const SAssetChangeSet&> AssetsChanged;
	uint64 BroadcastRevision = 0u;
	bool bScanCompletedPending = false;
	std::atomic<uint64> PublishedRevision = 0u;

	// The documents' binary tree cache (Desc.Ddc's; null without one) and the main-thread step's queue (decision 11).
	std::unique_ptr<CTreeCache> TreeCache;
	std::deque<SDeferredGather> DeferredGathers;
	std::vector<SDeferredGather> DeferredDroppedInRelease;
	bool bSettling = false;                        // inside WaitUntilSettled
	mutable uint64 PendingCountRevision = ~0ull;   // CountPendingRecords: the revision PendingCount was counted at
	mutable uint32 PendingCount = 0u;
	std::optional<SDeferredRun> DeferredCurrent;
	TStringMap<uint64> DeferredLatest;   // each waiting path's newest SDeferredGather::Generation
	uint64 DeferredSerial = 0u;

	// Last, so it goes first: it holds this registry as its host.
	std::unique_ptr<CAssetRepairs> Repairs;
};


CAssetRegistry::CAssetRegistry (SAssetRegistryDesc Desc)
	: Impl(std::make_unique<SImpl>(std::move(Desc)))
{
	// A module-release listener for its lifetime (§6.7): a full list is logged (ModuleRelease.h), and the registry then
	// works without the barrier's protection.
	Impl->bListening = platform::AddModuleReleaseListener(*Impl);
	if (!Impl->bListening)
	{
		log::Error(
			LogCategory,
			"the asset registry is not a module-release listener: a game module reload may leave it stale results");
	}
}

CAssetRegistry::~CAssetRegistry ()
{
	frt_assert(Impl->State == EScanState::NotStarted || Impl->State == EScanState::ShutDown);
	if (Impl->bListening)
	{
		platform::RemoveModuleReleaseListener(*Impl);
	}
}

void CAssetRegistry::Start ()
{
	Impl->Start();
}

void CAssetRegistry::Quiesce ()
{
	Impl->Quiesce();
}

bool CAssetRegistry::IsQuiesced () const noexcept
{
	return Impl->bQuiesced;
}

void CAssetRegistry::ShutDown ()
{
	Impl->ShutDown();
}

void CAssetRegistry::Pump ()
{
	Impl->Pump(false);
}

void CAssetRegistry::PumpUnbounded ()
{
	Impl->Pump(true);
}

double CAssetRegistry::GetSecondsToNextPump () const noexcept
{
	if (Impl->CanRunDeferred() || (!Impl->Queue.empty() && !Impl->bCommitsPaused && !Impl->bQuiesced))
	{
		return 0.0;   // a main-thread slice or a commit waits for the next round, as the registry's own waits go on at once
	}
	return Impl->bQuiesced ? -1.0 : Impl->SecondsToNextRetry();
}

bool CAssetRegistry::WaitForInitialScan (double TimeoutSeconds)
{
	if (Impl->State == EScanState::NotStarted || Impl->State == EScanState::ShutDown || Impl->bQuiesced)
	{
		return Impl->Initial.bComplete;   // after Quiesce the scan state never moves: nothing to wait for
	}
	return Impl->WaitUntil([this] { return Impl->State == EScanState::Ready; }, TimeoutSeconds);
}

bool CAssetRegistry::AreRecordsSettled () const noexcept
{
	return Impl->State == EScanState::Ready && Impl->IsIdle() && Impl->CountPendingRecords() == 0u;
}

std::vector<FString> CAssetRegistry::GetPendingRecords () const
{
	std::vector<FString> paths;
	if (Impl->bLoading)
	{
		return paths;   // the store is the loading worker's: nothing of it is read here
	}
	const CRegistryView& view = Impl->Store->Live();
	const SRegistryTables& tables = GetTables(view);
	for (uint32 row = 0u; row < tables.Assets.File.Size(); ++row)
	{
		if (tables.Assets.File[row] != InvalidRow && HasAnyFlags(tables.Assets.Flags[row], ERecordFlags::TagsPending))
		{
			SAssetData data;
			if (view.GetRecord(SRecordId { row, static_cast<uint32>(view.GetRevision()) }, data))
			{
				paths.push_back(std::move(data.MountPath));
			}
		}
	}
	std::sort(paths.begin(), paths.end());
	return paths;
}

bool CAssetRegistry::WaitUntilSettled (double TimeoutSeconds, std::vector<FString>* OutPending)
{
	SImpl& impl = *Impl;
	if (OutPending != nullptr)
	{
		OutPending->clear();
	}
	const uint64 start = platform::ReadTimestamp();
	bool bSettled = WaitForInitialScan(TimeoutSeconds);
	if (bSettled && impl.State == EScanState::Ready && !impl.bCommitsPaused && !impl.IsIdle())
	{
		// Not for the main-thread steps alone: a record flagged StaleTags while its step waited gets its tags from the scan
		// that follows, whose own steps come after it.
		const uint64 settling = platform::ReadTimestamp();
		const uint64 before = impl.Counters.DeferredGathers;
		impl.bSettling = true;
		bSettled = impl.WaitUntil(
			[&] { return impl.IsIdle(); },
			TimeoutSeconds >= 0.0 ? std::max(0.0, TimeoutSeconds - MillisecondsSince(start) / 1000.0) : -1.0);
		impl.bSettling = false;
		if (const uint64 completed = impl.Counters.DeferredGathers - before; completed != 0u)
		{
			log::Info(
				LogCategory, "waited {:.1f} ms for the computed tags of {} record(s)", MillisecondsSince(settling),
				completed);
		}
		else
		{
			log::Info(
				LogCategory, "waited {:.1f} ms for the scans still owed after the initial one",
				MillisecondsSince(settling));
		}
	}
	std::vector<FString> pending = GetPendingRecords();
	bSettled = bSettled && pending.empty();
	if (OutPending != nullptr)
	{
		*OutPending = std::move(pending);
	}
	return bSettled;
}

double CAssetRegistry::WaitBeforeBuildWorld ()
{
	SImpl& impl = *Impl;
	const uint64 start = platform::ReadTimestamp();
	if (impl.State != EScanState::Ready && impl.State != EScanState::NotStarted && impl.State != EScanState::ShutDown
		&& !impl.bQuiesced)
	{
		// The M3 form of §5.4's progress bar: a line now and then while the wait lasts.
		uint64 nextLine = platform::MakeDeadline(1.0);
		log::Info(LogCategory, "waiting for the initial scan of {} mount(s)", impl.Mounts->GetMounts().size());
		impl.WaitUntil([&]
		{
			if (impl.State == EScanState::Ready)
			{
				return true;
			}
			if (platform::ReadTimestamp() >= nextLine)
			{
				nextLine = platform::MakeDeadline(1.0);
				log::Info(
					LogCategory, "initial scan: {} files listed, {} analyzed so far", impl.Counters.Scanned,
					impl.Counters.Analyzed);
			}
			return false;
		}, -1.0);
	}
	if (std::vector<FString> pending;
		impl.State == EScanState::Ready && !WaitUntilSettled(-1.0, &pending) && !pending.empty())
	{
		log::Error(
			LogCategory,
			"{} record(s) still wait for their computed tags, the first {}: queries of the game do not see those tags",
			pending.size(), pending.front());
	}
	const double waited = MillisecondsSince(start);
	const SInitialScanReport& report = impl.Initial;
	log::Info(
		LogCategory,
		"initial scan: {} files, {} records, {:.1f} ms; BuildWorld waited {:.1f} ms (analyzed {}, hashed {})",
		report.Files, report.Records, report.TotalMs, waited, report.Analyzed, report.Hashed);
	return waited;
}

bool CAssetRegistry::IsInitialScanComplete () const noexcept
{
	return Impl->State == EScanState::Ready;
}

EScanState CAssetRegistry::GetScanState () const noexcept
{
	return Impl->State;
}

const SInitialScanReport& CAssetRegistry::GetInitialScanReport () const noexcept
{
	return Impl->Initial;
}

std::span<const SSnapshotFileReport> CAssetRegistry::GetSnapshotReports () const noexcept
{
	return Impl->SnapshotReports;
}

bool CAssetRegistry::ScanPathsSynchronous (std::span<const FString> MountPaths, double TimeoutSeconds)
{
	SImpl& impl = *Impl;
	if (impl.bQuiesced)
	{
		return false;   // nothing is scanned after Quiesce
	}
	const uint64 deadline = TimeoutSeconds >= 0.0 ? platform::MakeDeadline(TimeoutSeconds) : ~0ull;
	const auto remaining = [&]
	{
		return deadline == ~0ull
			? -1.0
			: std::max(0.0, platform::TimestampToSeconds(deadline - std::min(deadline, platform::ReadTimestamp())));
	};
	if (!WaitForInitialScan(remaining()))
	{
		return false;
	}
	bool bAllInMounts = true;
	for (const FString& asked : MountPaths)
	{
		FStringView mountName;
		FStringView relative;
		const SMount* mount = SplitMountPath(asked, mountName, relative) ? impl.Mounts->Find(mountName) : nullptr;
		if (mount == nullptr || !IsWellFormedMountPath(asked))
		{
			bAllInMounts = false;
			continue;
		}
		const FString path = SImpl::SpellByMount(*mount, asked);
		// A file scans its folder (its spelling then comes from the listing).
		bool bFile = impl.Store->Live().FindFileExact(path).has_value();
		if (!bFile)
		{
			const std::optional<std::filesystem::path> absolute = mount->ToAbsolute(relative);
			std::error_code ec;
			bFile = absolute.has_value() && std::filesystem::is_regular_file(*absolute, ec);
		}
		impl.RequestScan(mount->Id, bFile ? ScanRootOf(path).View() : path.View(), false);
	}
	const bool bDone = impl.WaitUntil([&] { return impl.IsIdle(); }, remaining());
	return bDone && bAllInMounts;
}

bool CAssetRegistry::RequestAnalyze (FStringView MountPath)
{
	SImpl& impl = *Impl;
	if (impl.State == EScanState::NotStarted || impl.State == EScanState::ShutDown || impl.bQuiesced)
	{
		return false;
	}
	FStringView mountName;
	FStringView relative;
	const SMount* mount = SplitMountPath(MountPath, mountName, relative) ? impl.Mounts->Find(mountName) : nullptr;
	if (mount == nullptr || !impl.Store->Live().FindFileExact(MountPath).has_value())
	{
		return false;
	}
	impl.AnalyzeRequests.insert(FString(MountPath));
	impl.RequestScan(mount->Id, ScanRootOf(MountPath).View(), false);
	return true;
}

uint32 CAssetRegistry::RequestAnalyzeImporter (FStringView Importer)
{
	SImpl& impl = *Impl;
	// While the snapshots load, a worker owns the store (SubmitLoad): its live view is not the owner thread's to walk. Nothing
	// is asked then; the scan that follows the load puts every file through the conversion, whose tool term (CToolTerms)
	// analyzes again each record of the other availability, or of another unavailable reason.
	if (impl.State == EScanState::NotStarted || impl.State == EScanState::ShutDown || impl.bQuiesced || impl.bLoading
		|| Importer.IsEmpty())
	{
		return 0u;
	}
	// One walk of the records, on an availability change of a tool only (M9c decision 38): never a frame's poll.
	const CRegistryView& view = impl.Store->Live();
	const SStringEqualIgnoreCase equal;
	std::vector<FString> paths;
	view.ForEachRecord([&] (SRecordId Record)
	{
		SAssetData data;
		if (equal(view.GetImporterName(Record), Importer) && view.GetRecord(Record, data))
		{
			paths.push_back(std::move(data.MountPath));
		}
	});
	uint32 requested = 0u;
	for (const FString& path : paths)
	{
		requested += RequestAnalyze(path.View()) ? 1u : 0u;
	}
	return requested;
}

bool CAssetRegistry::Flush (double TimeoutSeconds)
{
	SImpl& impl = *Impl;
	if (impl.bQuiesced)
	{
		return false;   // no fence file is written, and the disk is not followed any more
	}
	const uint64 deadline = platform::MakeDeadline(TimeoutSeconds);
	bool bFenced = true;
	if (impl.Desc.bWriter && impl.Desc.Watcher != nullptr && impl.Desc.Watcher->IsEnabled()
		&& !impl.Subscriptions.empty())
	{
		for (const SMount& mount : impl.Mounts->GetMounts())
		{
			// Only the mounts this writer owns get fence files (a Project owner never writes into /Engine, which may
			// be read-only); of the others, what the watcher reported already is waited for below.
			if (std::find(impl.SnapshotMounts.begin(), impl.SnapshotMounts.end(), mount.Id)
				== impl.SnapshotMounts.end())
			{
				continue;
			}
			std::error_code ec;
			if (std::filesystem::is_directory(mount.ContentDir, ec))
			{
				bFenced = impl.Desc.Watcher->Flush(mount.ContentDir, TimeoutSeconds) && bFenced;
			}
			if (std::filesystem::is_directory(mount.RulesFile.parent_path(), ec))
			{
				bFenced = impl.Desc.Watcher->Flush(mount.RulesFile.parent_path(), TimeoutSeconds) && bFenced;
			}
		}
	}
	const uint64 now = platform::ReadTimestamp();
	const double remaining = now >= deadline ? 0.0 : platform::TimestampToSeconds(deadline - now);
	if (!WaitForInitialScan(remaining))
	{
		return false;
	}
	return impl.WaitUntil([&] { return impl.IsIdle(); }, remaining) && bFenced;
}

bool CAssetRegistry::IsIdle () const noexcept
{
	return Impl->IsIdle();
}

bool CAssetRegistry::IsMovingAssets () const noexcept
{
	// After Quiesce no scan ends.
	return !Impl->bQuiesced
		&& std::any_of(
			Impl->Passes.begin(), Impl->Passes.end(), [] (const auto& Pass) { return Pass.second.bMovesAssets; });
}

bool CAssetRegistry::WriteSnapshotNow ()
{
	return Impl->WriteSnapshotNow();
}

const CRegistryView& CAssetRegistry::Live () const noexcept
{
	static const CRegistryView EmptyView;
	return Impl->bLoading ? EmptyView : Impl->Store->Live();
}

std::shared_ptr<const CRegistryView> CAssetRegistry::Acquire () const noexcept
{
	return Impl->Store->Acquire();
}

uint64 CAssetRegistry::GetRevision () const noexcept
{
	return Impl->PublishedRevision.load(std::memory_order_acquire);
}

bool CAssetRegistry::ForEachChangeSince (uint64 Revision, TFunctionRef<void(const SRecordChange&)> Visit) const
{
	if (Impl->bLoading)
	{
		return false;
	}
	return Impl->Store->ForEachChangeSince(Revision, Visit);
}

bool CAssetRegistry::ForEachCompanionChangeSince (
	uint64 Revision,
	TFunctionRef<void(FStringView MountPath)> Visit) const
{
	if (Impl->bLoading)
	{
		return false;
	}
	return Impl->Store->ForEachCompanionChangeSince(Revision, Visit);
}

EExists CAssetRegistry::Exists (const SAssetId& Id) const
{
	if (Impl->State != EScanState::Ready)
	{
		return EExists::Unknown;
	}
	return Impl->Store->Live().Exists(Id);
}

TMulticastDelegate<const SAssetChangeSet&>& CAssetRegistry::OnAssetsChanged () noexcept
{
	return Impl->AssetsChanged;
}

#if FRT_WITH_DEV_TOOLS
std::vector<std::filesystem::path> CAssetRegistry::GetSourceDirs () const
{
	return Impl->GetSourceDirs();
}

void CAssetRegistry::SetBatchHooks (
	TUniqueFunction<void(std::span<const SFileChange> Changes)> OnSources,
	TUniqueFunction<void()> OnContent)
{
	frt_assert(Impl->Pool.IsOwnerThread());
	if (!Impl->bQuiesced)
	{
		Impl->SetBatchHooks(std::move(OnSources), std::move(OnContent));
	}
}
#endif

CAssetRepairs* CAssetRegistry::GetRepairs () noexcept
{
	return Impl->Repairs.get();
}

uint32 CAssetRegistry::GetTypeReGatherCount (FStringView TypeName) const noexcept
{
	const auto found = Impl->ReGathers.find(TypeName);
	return found != Impl->ReGathers.end() ? found->second : 0u;
}

const SAssetRegistryCounters& CAssetRegistry::GetCounters () const noexcept
{
	return Impl->Counters;
}

const CMountTable& CAssetRegistry::GetMounts () const noexcept
{
	return *Impl->Mounts;
}

const CRulesEngine& CAssetRegistry::GetRules () const noexcept
{
	return *Impl->Rules;
}

bool CAssetRegistry::IsWriter () const noexcept
{
	return Impl->Desc.bWriter;
}

const CDerivedDataCache* CAssetRegistry::GetDerivedDataCache () const noexcept
{
	return Impl->TreeCache != nullptr ? Impl->TreeCache->GetStore() : nullptr;
}

EAssetRegistryOwner CAssetRegistry::GetOwner () const noexcept
{
	return Impl->Desc.Owner;
}

const std::filesystem::path& CAssetRegistry::GetSnapshotPath () const noexcept
{
	return Impl->SnapshotPath;
}

CRegistryJournal* CAssetRegistry::GetJournal () noexcept
{
	return Impl->Journal.has_value() ? &*Impl->Journal : nullptr;
}

void CAssetRegistry::SetAnalyzeHookForTest (void (*Hook)(FStringView MountPath))
{
	frt_assert(Impl->Pool.IsOwnerThread());
	Impl->AnalyzeHookForTest = Hook;
}

CRegistryStore& CAssetRegistry::GetStoreForTest () noexcept
{
	return *Impl->Store;
}

void CAssetRegistry::CommitForTest (SRegistryDelta&& Delta)
{
	frt_assert(!Impl->bLoading);
	Impl->CommitDelta(std::move(Delta));
}

void CAssetRegistry::QueueAnalyzedForTest (
	SRegistryDelta&& Delta,
	FString Path,
	reflect::TypeId Type,
	reflect::TypeId RowType,
	std::shared_ptr<const reflect::CDataTree> Tree)
{
	frt_assert(Impl->Pool.IsOwnerThread() && !Impl->bLoading);
	std::vector<SDeferredGather> deferred;
	deferred.push_back(SDeferredGather { std::move(Path), Type, RowType, std::move(Tree), nullptr });
	Impl->Queue.push_back(SImpl::SQueuedDelta { std::move(Delta), 0u, Impl->Pool.GetEpoch(), std::move(deferred) });
}

void CAssetRegistry::SetSourceChangedForTest (FString MountPath)
{
	frt_assert(Impl->State == EScanState::NotStarted);
	Impl->SourceChangedForTest = std::move(MountPath);
}

void CAssetRegistry::SetMetaUnreadableForTest (FString MountPath)
{
	frt_assert(Impl->State == EScanState::NotStarted);
	Impl->MetaUnreadableForTest = std::move(MountPath);
}
}
