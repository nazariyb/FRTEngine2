#include "Assets/Meta/AssetRepairs.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <utility>

#include "CoreUtils.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/FileHash.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/Lifecycle.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpSummary.h"
#include "Assets/Meta/OpUndo.h"
#include "Assets/MountPaths.h"
#include "Assets/OwnerLock.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Registry/Snapshot.h"
#include "Containers/StringMap.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Platform/FileSystem.h"
#include "Platform/Timestamp.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
constexpr uint64 BusyPollMs = 100u;        // §4.7: IsBusy polled every 100 ms while something is pending
constexpr uint32 MaxLifecycleCalls = 4u;   // a run, then again with the hashes, then with the committed facts
constexpr uint32 MaxCommandRounds = 6u;    // RunNow: repair, rescan, again, until nothing is planned
constexpr uint32 MaxKindRuns = 3u;         // a mount run again for the repairs a run's Kinds leave out
constexpr uint64 kPlanAgainMs = 1000u;     // a re-GUID left out (its winner's meta held open): planned again, then twice as long
constexpr uint64 kPlanAgainMaxMs = 960000u;
constexpr uint64 LfsPointerMaxBytes = 1024u;       // §13.3: a Git LFS pointer is a small text file
constexpr double kWriteDeadlineSeconds = 3600.0;   // an op that runs: its longest copy is over by then
constexpr double kWrittenDeadlineSeconds = 10.0;   // one that ended: until the watcher has told of its files
constexpr double kMaxCommitWaitSeconds = 3.0;      // for the registry to hold what the op before this one touched
constexpr double kCommitPollSeconds = 0.05;
constexpr FStringLiteral LfsPointerPrefix = "version https://git-lfs.github.com/spec/";


// What a file's FILES row says about its bytes: a cached fact holds while these do.
struct SStatKey
{
	uint64 Size = 0u;
	int64 MTime = 0;
	platform::SFileIdentity Identity;

	[[nodiscard]] bool operator== (const SStatKey& Other) const noexcept
	{
		return Size == Other.Size && MTime == Other.MTime && Identity == Other.Identity;
	}
};


struct SHashed
{
	SStatKey Stat;
	std::optional<hash::SContentHash> Hash;   // nullopt: a pointer, or it kept changing
	bool bLfsPointer = false;
};


// An orphan's or a broken meta's identity, read from its file (nothing of it is stored in the registry).
struct SMetaRead
{
	SStatKey Stat;
	EMetaParseState Parse = EMetaParseState::Broken;
	SGuid Guid;
	std::vector<SGuid> Salvaged;
	uint32 ConflictLine = 0u;
	bool bCrLf = false;
};


// Read and written only by the job in flight (there is at most one), so they need no lock.
struct SCaches
{
	TStringMap<SHashed> Hashes;
	TStringMap<SMetaRead> Metas;
};


[[nodiscard]] SStatKey GetStatKey (const SFileData& File) noexcept
{
	return SStatKey { File.Size, File.MTime, File.Identity };
}

[[nodiscard]] FString MakeActionKey (const SLifecycleAction& Action)
{
	if (Action.Kind == ELifecycleAction::PinRow)
	{
		return FString::Format("{}|{}|{}|{:016x}", enum_::ToString(Action.Kind), Action.Path, Action.Row, Action.Pin);
	}
	return FString::Format("{}|{}|{}", enum_::ToString(Action.Kind), Action.Path, Action.ToPath);
}

[[nodiscard]] bool FoldEqual (FStringView A, FStringView B) noexcept
{
	return SStringEqualIgnoreCase {}(A, B);
}

[[nodiscard]] FStringView GetAssetOf (FStringView Path) noexcept
{
	return GetMetaSource(Path).value_or(Path);
}

// Whether Action is about the file Subject names (an asset, or its meta), in either spelling.
[[nodiscard]] bool Concerns (const SLifecycleAction& Action, FStringView Subject) noexcept
{
	const FStringView asset = GetAssetOf(Subject);
	for (const FStringView path : { Action.Path.View(), Action.ToPath.View() })
	{
		if (!path.IsEmpty() && (FoldEqual(path, Subject) || FoldEqual(GetAssetOf(path), asset)))
		{
			return true;
		}
	}
	return false;
}

[[nodiscard]] bool IsInScope (FStringView Path, std::span<const FString> Paths) noexcept
{
	if (Paths.empty())
	{
		return true;
	}
	// A meta in Paths (a staged one) covers its source, as its source covers it.
	const FStringView asset = GetAssetOf(Path);
	return std::any_of(Paths.begin(), Paths.end(), [&] (const FString& Root)
	{
		return IsMountPathAtOrBelow(Path, Root.View()) || IsMountPathAtOrBelow(asset, Root.View())
			|| IsMountPathAtOrBelow(asset, GetAssetOf(Root));
	});
}

[[nodiscard]] bool HasCrLf (std::span<const uint8> Bytes) noexcept
{
	for (size_t i = 1u; i < Bytes.size(); ++i)
	{
		if (Bytes[i] == '\n' && Bytes[i - 1u] == '\r')
		{
			return true;
		}
	}
	return false;
}

// VCS003: a pair whose source StatusOf calls tracked and whose meta it does not.
[[nodiscard]] bool IsUntrackedBesideTracked (const SVcsStatus& Source, const SVcsStatus& Meta) noexcept
{
	return Source.State != EVcsState::Untracked && Meta.State == EVcsState::Untracked;
}

// The content hash of a source the lifecycle asked for, in one race-free read; a pointer of Git LFS is never hashed into a
// GUID (§4.7), so its first bytes are looked at whenever the file is small enough to be one.
[[nodiscard]] SHashed HashSource (const std::filesystem::path& Path)
{
	SHashed out;
	const std::optional<platform::SFileStat> stat = platform::Stat(Path);
	if (!stat.has_value() || stat->bDirectory)
	{
		return out;
	}
	out.Stat = SStatKey { stat->Size, stat->LastWriteTime, stat->Identity };
	hash::CContentHasher hasher;
	std::vector<uint8> head;
	const platform::EStableRead read = platform::ReadFileChunksStable(Path, [&] (std::span<const uint8> Chunk)
	{
		hasher.Update(Chunk);
		if (head.size() < LfsPointerMaxBytes)
		{
			const size_t take = std::min<size_t>(Chunk.size(), LfsPointerMaxBytes - head.size());
			head.insert(head.end(), Chunk.begin(), Chunk.begin() + static_cast<ptrdiff_t>(take));
		}
	});
	if (read != platform::EStableRead::Stable)
	{
		return out;
	}
	if (stat->Size < LfsPointerMaxBytes
		&& FStringView(reinterpret_cast<const char*>(head.data()), static_cast<uint32>(head.size()))
			.StartsWith(LfsPointerPrefix))
	{
		out.bLfsPointer = true;
		return out;
	}
	out.Hash = hasher.Finalize();
	return out;
}

[[nodiscard]] std::optional<SMetaRead> ReadMetaIdentity (const std::filesystem::path& Path, const SStatKey& Stat)
{
	FString bytes;
	const platform::EStableRead read = platform::ReadFileChunksStable(Path, [&bytes] (std::span<const uint8> Chunk)
	{
		bytes += FStringView(reinterpret_cast<const char*>(Chunk.data()), static_cast<uint32>(Chunk.size()));
	});
	if (read != platform::EStableRead::Stable)
	{
		return std::nullopt;
	}
	SMetaParseResult parsed;
	ParseMeta(bytes, parsed);
	SMetaRead out;
	out.Stat = Stat;
	out.Parse = parsed.State;
	out.Guid = parsed.State == EMetaParseState::Ok ? parsed.Meta.Guid : SGuid {};
	out.Salvaged = std::move(parsed.SalvagedGuids);
	out.ConflictLine = parsed.State == EMetaParseState::Broken ? FindConflictLine(bytes) : 0u;
	out.bCrLf = parsed.bHasCrLf;
	return out;
}

constexpr uint8 NoRoot = 0xFFu;


struct SPlannedOp
{
	SAssetOp Op;
	std::vector<SLifecycleAction> Actions;
	uint8 Root = 0u;   // the writer it runs through (SCycleInput::Writers)
};


struct SCycleInput
{
	std::shared_ptr<const CRegistryView> View;
	const CMountTable* Mounts = nullptr;
	const CRulesEngine* Rules = nullptr;
	const SLifecycleDesc* Lifecycle = nullptr;
	std::shared_ptr<SCaches> Caches;
	std::vector<IVcsProvider*> Providers;   // by MountId; null: None
	std::vector<uint8> Writable;            // by MountId: this process repairs there
	std::vector<MountId> RunMounts;
	std::vector<FString> Paths;                 // RunNow's scope; empty: the whole of each run mount
	TStringMap<uint64> Events;                  // mount path -> the time of the first tick after a pass touched it
	std::vector<SDiagnostic> MemoryProblems;    // VCS002 and VCS003 this process keeps (Subject set)
	FStringSet CrLfMetas;                       // metas known to hold CRLF (VCS001)
	FStringSet Refused;                         // MakeActionKey of the repairs the VCS refused
	std::vector<ELifecycleAction> Kinds;        // empty: all
	std::vector<const CAssetWriter*> Writers;   // by root (0: the owner root, 1: the engine root); plans when any is set
	std::vector<uint8> RootOf;                  // by MountId: the root whose writer repairs it, NoRoot for none
	std::vector<uint8> OwnerMounts;             // by MountId: the owner root's mounts (a guest's META001 names the owner)
	uint64 NowMs = 0u;
	bool bCommand = false;
	bool bHold = false;
	bool bCheckAllCrLf = false;
	bool bNoHashing = false;   // RunNow's SRepairOptions::bNoHashing
	// The id ledger (decision 16): the owner root whose ledger this live run appends (empty: none - a guest, `--ci`, a
	// read-only or a scripted run, RunNow, providers not settled yet), with the provider of its first ledger mount.
	std::filesystem::path LedgerAppendRoot;
	IVcsProvider* LedgerProvider = nullptr;


	// Each owner root with mounts whose Safety.IdLedger is on (read on the owner thread): its directory, its first mount's
	// root mount path (META010's subject) and those mounts.
	struct SLedgerRoot
	{
		std::filesystem::path Path;
		FString Subject;
		bool bEngine = false;
		std::vector<MountId> Mounts;
	};


	std::vector<SLedgerRoot> LedgerRoots;
};


struct SCycleOutput
{
	uint64 Revision = 0u;
	std::vector<MountId> RunMounts;
	SRegistryDelta Delta;
	std::vector<SLifecycleAction> FixIts;
	std::vector<SLifecycleAction> Repairs;   // the proposals that may be applied (Kinds, refusals), all of them
	std::vector<SPlannedOp> Ops;
	std::vector<SDiagnostic> Problems;       // the Lifecycle problems in scope after this run, as committed
	std::vector<SDiagnostic> PlanProblems;   // repairs that could not be planned
	std::vector<std::pair<FString, bool>> CrLfChecked;
	uint64 WakeAtMs = ~0ull;
	bool bHeld = false;
	bool bPending = false;         // held with something to decide: run again when the hold ends
	std::set<FString> PlanAgain;   // the metas whose re-GUID was left out, which no event may follow
	uint32 Runs = 0u;
	uint32 LedgerAppended = 0u;         // entries this run appended to the owner root's id ledger
	std::filesystem::path LedgerPath;   // that ledger's file
};


/**
 * One run of the lifecycle over the mounts asked for (a worker job): the facts gathered from the view and the caches, one
 * RunLifecycle per mount with what it asks for fetched in between, the States, Problems and hashes as one delta against
 * that view, and the repairs planned into ops. Edits nothing outside its output and the caches.
 */
class CCycle
{
public:
	explicit CCycle (const SCycleInput& InInput)
		: In(InInput)
		, View(*InInput.View)
		, Tables(GetTables(*InInput.View))
	{}

	[[nodiscard]] SCycleOutput Run ()
	{
		Out.Revision = View.GetRevision();
		Out.RunMounts = In.RunMounts;
		Out.bHeld = In.bHold;
		Walk();
		std::vector<SDiagnostic> problems;
		for (const MountId mount : In.RunMounts)
		{
			RunMount(mount, problems);
		}
		if (HasWriters() && !In.bHold)
		{
			Plan(Out.Repairs);
			problems.insert(
				problems.end(), std::make_move_iterator(LeftOut.begin()), std::make_move_iterator(LeftOut.end()));
		}
		AddMemoryProblems(problems);
		RunIdLedgers(problems);
		FinishProblems(problems);
		AddStates();
		return std::move(Out);
	}

private:
	struct SSourceRow
	{
		uint32 Row = InvalidRow;
		uint32 MetaRow = InvalidRow;
	};


	struct SOrphanRow
	{
		uint32 Row = InvalidRow;
		bool bSourceExcluded = false;
	};


	const SCycleInput& In;
	const CRegistryView& View;
	const SRegistryTables& Tables;
	SCycleOutput Out;

	std::vector<std::vector<SSourceRow>> SourcesByMount;
	std::vector<std::vector<SOrphanRow>> OrphansByMount;
	std::vector<SLiveGuid> LiveGuids;
	std::set<SGuid> Duplicates;
	std::vector<std::pair<FString, SDiagnostic>> CrLf;   // meta path, VCS001
	TStringMap<SHashed> NewHashes;                       // hashed in this run (committed into FILES)
	std::vector<SLifecycleState> States;
	std::vector<SDiagnostic> LeftOut;   // META003 of the ReGuids that could not be planned now
	std::vector<uint8> CopyBytes;       // scratch: a METAS copy read for its CRLF check

	[[nodiscard]] const SMount* FindMount (MountId Id) const noexcept { return In.Mounts->Find(Id); }

	[[nodiscard]] std::optional<std::filesystem::path> ToAbsolute (FStringView MountPath) const
	{
		return In.Mounts->FromMountPath(MountPath);
	}

	[[nodiscard]] bool HasEvent (FStringView Path) const { return In.Events.contains(FString(Path)); }

	[[nodiscard]] uint64 GetEventMs (FStringView Path) const
	{
		const auto found = In.Events.find(FString(Path));
		return found != In.Events.end() ? found->second : 0u;
	}

	[[nodiscard]] SGuid GetRecordGuid (const SFileData& File) const noexcept
	{
		return File.Record.IsValid() && !File.Record.IsSubEntry() ? Tables.Assets.Guid[File.Record.Value] : SGuid {};
	}

	[[nodiscard]] bool IsReadOnlyFile (FStringView MountPath) const
	{
		const std::optional<std::filesystem::path> path = ToAbsolute(MountPath);
		const std::optional<platform::SFileStat> stat = path.has_value() ? platform::Stat(*path) : std::nullopt;
		return stat.has_value() && stat->bReadOnly;
	}

	[[nodiscard]] bool IsWritableFile (MountId Mount, FStringView MountPath) const
	{
		if (Mount >= In.Writable.size() || In.Writable[Mount] == 0u)
		{
			return false;
		}
		const std::optional<std::filesystem::path> path = ToAbsolute(MountPath);
		const std::optional<platform::SFileStat> stat = path.has_value() ? platform::Stat(*path) : std::nullopt;
		return stat.has_value() && !stat->bDirectory && !stat->bReadOnly;
	}

	// The meta at Row as its file says (cached per stat): orphans and broken metas, whose GUID the registry does not hold.
	[[nodiscard]] const SMetaRead* ReadMeta (const SFileData& Meta)
	{
		const SStatKey stat = GetStatKey(Meta);
		const FString key(Meta.MountPath);
		if (const auto found = In.Caches->Metas.find(key);
			found != In.Caches->Metas.end() && found->second.Stat == stat)
		{
			return &found->second;
		}
		const std::optional<std::filesystem::path> path = ToAbsolute(Meta.MountPath);
		std::optional<SMetaRead> read = path.has_value() ? ReadMetaIdentity(*path, stat) : std::nullopt;
		if (!read.has_value())
		{
			return nullptr;
		}
		return &In.Caches->Metas.insert_or_assign(key, std::move(*read)).first->second;
	}

	void AddLive (const SGuid& Guid, FStringView MetaPath, bool bHasFile = true)
	{
		if (Guid.IsValid())
		{
			LiveGuids.push_back(SLiveGuid { Guid, FString(MetaPath), bHasFile });
		}
	}

	void CheckCrLf (FStringView MetaPath, bool bCrLf) { Out.CrLfChecked.emplace_back(FString(MetaPath), bCrLf); }

	// ---- Facts every mount needs: one walk of FILES ----

	void Walk ()
	{
		const size_t mountCount = In.Mounts->GetMounts().size();
		SourcesByMount.resize(mountCount);
		OrphansByMount.resize(mountCount);
		View.ForEachFile([&] (uint32 Row)
		{
			SFileData file;
			if (!View.GetFile(Row, file) || file.Mount >= mountCount)
			{
				return;
			}
			if (file.Class == EFileClass::Meta)
			{
				WalkMeta(Row, file);
			}
			else if (GetsMeta(file.Class))
			{
				WalkSource(Row, file);
			}
		});
		std::map<SGuid, std::vector<uint32>> byGuid;
		for (uint32 i = 0u; i < LiveGuids.size(); ++i)
		{
			byGuid[LiveGuids[i].Guid].push_back(i);
		}
		for (const auto& [guid, indices] : byGuid)
		{
			if (indices.size() >= 2u)
			{
				Duplicates.insert(guid);
			}
		}
	}

	void WalkMeta (uint32 Row, const SFileData& Meta)
	{
		const std::optional<FStringView> source = GetMetaSource(Meta.MountPath);
		if (!source.has_value())
		{
			return;
		}
		// The scan's pairing (CRegistryView::FindSourceOfMeta, FindMetaOfSource): a meta its source took is seen from the
		// source's side; one beside a file that gets no meta is validate's (META007). A second meta beside a source, equal
		// under the fold to the one it took (both spellings in a case-sensitive folder), is an orphan: its GUID is live.
		bool bBesideSource = false;
		if (const std::optional<uint32> sourceRow = View.FindSourceOfMeta(Meta.MountPath); sourceRow.has_value())
		{
			SFileData data;
			if (View.GetFile(*sourceRow, data))
			{
				if (!GetsMeta(data.Class) || View.FindMetaOfSource(data.MountPath) == std::optional<uint32>(Row))
				{
					return;
				}
				bBesideSource = true;
			}
		}
		// No source row: an orphan, or the meta of a file the rules exclude. The latter's file is not an asset, so its GUID
		// is no member of a duplicate group: were it one, a copy at a smaller path would win and re-GUID the asset.
		const std::optional<std::filesystem::path> sourcePath = ToAbsolute(*source);
		const std::optional<platform::SFileStat> sourceStat =
			bBesideSource || !sourcePath.has_value() ? std::nullopt : platform::Stat(*sourcePath);
		const bool bExcluded = sourceStat.has_value() && !sourceStat->bDirectory;
		if (const SMetaRead* read = ReadMeta(Meta); read != nullptr)
		{
			if (!bExcluded)
			{
				AddLive(read->Guid, Meta.MountPath, bBesideSource);
				for (const SGuid& guid : read->Salvaged)
				{
					AddLive(guid, Meta.MountPath, bBesideSource);
				}
			}
			if (read->bCrLf || In.CrLfMetas.contains(FString(Meta.MountPath)))
			{
				CheckCrLf(Meta.MountPath, read->bCrLf);
			}
		}
		OrphansByMount[Meta.Mount].push_back(SOrphanRow { Row, bExcluded });
	}

	void WalkSource (uint32 Row, const SFileData& Source)
	{
		SSourceRow source;
		source.Row = Row;
		// The meta the scan paired it with, whatever the mount's case rule (AssetRepairs.h, F4's facts).
		if (const std::optional<uint32> metaRow = View.FindMetaOfSource(Source.MountPath); metaRow.has_value())
		{
			SFileData meta;
			if (View.GetFile(*metaRow, meta) && meta.Class == EFileClass::Meta)
			{
				source.MetaRow = *metaRow;
				const SGuid guid = GetRecordGuid(Source);
				if (Source.MetaState == EMetaState::Broken || meta.MetaState == EMetaState::Broken)
				{
					if (const SMetaRead* read = ReadMeta(meta); read != nullptr)
					{
						for (const SGuid& salvaged : read->Salvaged)
						{
							AddLive(salvaged, meta.MountPath);
						}
						if (read->bCrLf || In.CrLfMetas.contains(FString(meta.MountPath)))
						{
							CheckCrLf(meta.MountPath, read->bCrLf);
						}
					}
				}
				else if (Source.MetaState == EMetaState::Paired)
				{
					AddLive(guid, meta.MountPath);
					const bool bAsked =
						In.bCheckAllCrLf || HasEvent(meta.MountPath) || In.CrLfMetas.contains(FString(meta.MountPath));
					if (bAsked && guid.IsValid())
					{
						const std::optional<SMetaCopyView> copy = View.FindMetaCopy(guid);
						if (copy.has_value() && copy->Hash == Source.MetaHash
							&& View.ReadMetaCopyBytes(*copy, CopyBytes))
						{
							CheckCrLf(meta.MountPath, HasCrLf(CopyBytes));
						}
					}
				}
			}
		}
		SourcesByMount[Source.Mount].push_back(source);
	}

	// ---- One mount: facts, RunLifecycle, fetches ----

	void RunMount (MountId MountIdValue, std::vector<SDiagnostic>& OutProblems)
	{
		const SMount* mount = FindMount(MountIdValue);
		if (mount == nullptr || MountIdValue >= SourcesByMount.size())
		{
			return;
		}
		const bool bWritableMount = MountIdValue < In.Writable.size() && In.Writable[MountIdValue] != 0u;
		std::vector<SLifecycleSource> sources;
		std::vector<SLifecycleMeta> metas;
		std::vector<SLifecycleTombstone> tombstones;
		std::vector<SGuid> verified;

		for (const SOrphanRow& orphan : OrphansByMount[MountIdValue])
		{
			SFileData file;
			if (orphan.bSourceExcluded || !View.GetFile(orphan.Row, file) || !IsInScope(file.MountPath, In.Paths))
			{
				continue;
			}
			const SMetaRead* read = ReadMeta(file);
			if (read == nullptr)
			{
				continue;   // changing while read: the event that follows runs this again
			}
			SLifecycleMeta meta;
			meta.MountPath = FString(file.MountPath);
			meta.SourcePath = FString(GetAssetOf(file.MountPath));
			meta.Parse = read->Parse;
			meta.Guid = read->Guid;
			meta.SalvagedGuids = read->Salvaged;
			meta.ConflictLine = read->ConflictLine;
			meta.Identity = file.Identity;
			meta.FirstSeenMs = GetEventMs(file.MountPath);
			meta.bWritable = bWritableMount && IsWritableFile(MountIdValue, file.MountPath);
			meta.bReadOnly = !meta.bWritable && IsReadOnlyFile(file.MountPath);
			metas.push_back(std::move(meta));
		}

		for (const SSourceRow& row : SourcesByMount[MountIdValue])
		{
			SFileData file;
			if (!View.GetFile(row.Row, file) || !IsInScope(file.MountPath, In.Paths))
			{
				continue;
			}
			SFileData meta;
			const bool bMetaOnDisk = row.MetaRow != InvalidRow && View.GetFile(row.MetaRow, meta);
			const FString exactMeta = GetMetaPath(file.MountPath);
			const bool bCaseDiffers = bMetaOnDisk && meta.MountPath != exactMeta.View();
			// A provisional id is no identity to restore or recreate: a new file's Broken meta that salvaged no GUID,
			// once deleted, is a new file again (orphan pairing, then a derived GUID), never META008 with that id.
			const SGuid fileGuid = GetRecordGuid(file);
			const SGuid recordGuid = IsMetaGivenGuid(file.MetaState, fileGuid, file.MountPath) ? fileGuid : SGuid {};
			const bool bDirty =
				HasEvent(file.MountPath) || HasEvent(exactMeta) || (bMetaOnDisk && HasEvent(meta.MountPath));
			const bool bDuplicate = bMetaOnDisk && recordGuid.IsValid() && Duplicates.contains(recordGuid);
			const bool bBroken =
				file.MetaState == EMetaState::Broken || (bMetaOnDisk && meta.MetaState == EMetaState::Broken);
			if (file.MetaState == EMetaState::Paired && bMetaOnDisk && !bCaseDiffers && !bDirty && !bDuplicate
				&& !bBroken)
			{
				continue;   // nothing a run could decide about it
			}

			if (bMetaOnDisk && (bBroken || bDirty || bDuplicate))
			{
				SLifecycleMeta entry;
				entry.MountPath = FString(meta.MountPath);
				entry.SourcePath = FString(file.MountPath);
				entry.Identity = meta.Identity;
				entry.FirstSeenMs = GetEventMs(meta.MountPath);
				entry.bWritable = bWritableMount && IsWritableFile(MountIdValue, meta.MountPath);
				entry.bReadOnly = !entry.bWritable && IsReadOnlyFile(meta.MountPath);
				if (bBroken || !recordGuid.IsValid())
				{
					const SMetaRead* read = ReadMeta(meta);
					if (read == nullptr)
					{
						continue;
					}
					entry.Parse = read->Parse;
					entry.Guid = read->Guid;
					entry.SalvagedGuids = read->Salvaged;
					entry.ConflictLine = read->ConflictLine;
				}
				else
				{
					entry.Parse = EMetaParseState::Ok;
					entry.Guid = recordGuid;
				}
				metas.push_back(std::move(entry));
			}

			SLifecycleSource source;
			source.MountPath = FString(file.MountPath);
			source.Class = file.Class;
			source.Identity = file.Identity;
			source.RecordGuid = recordGuid;
			source.Stored = file.MetaState;
			source.bMetaOnDisk = bMetaOnDisk;
			source.bMetaCaseDiffers = bCaseDiffers;
			source.MetaSpelling = bCaseDiffers ? FString(meta.MountPath) : FString();
			if (file.ContentHash.IsValid())
			{
				source.Content = file.ContentHash;
			}
			else if (const auto cached = In.Caches->Hashes.find(source.MountPath);
				cached != In.Caches->Hashes.end() && cached->second.Stat == GetStatKey(file))
			{
				source.Content = cached->second.Hash;
				source.bLfsPointer = cached->second.bLfsPointer;
			}
			source.bWritable = bWritableMount && IsWritableFile(MountIdValue, file.MountPath)
				&& (!bMetaOnDisk || IsWritableFile(MountIdValue, meta.MountPath));
			source.bReadOnly = !source.bWritable
				&& (IsReadOnlyFile(file.MountPath) || (bMetaOnDisk && IsReadOnlyFile(meta.MountPath)));
			source.LastEventMs = GetEventMs(file.MountPath);
			source.MetaGoneMs = !bMetaOnDisk && recordGuid.IsValid() ? GetEventMs(exactMeta) : 0u;
			if (recordGuid.IsValid() && file.MetaHash != 0u)
			{
				const std::optional<SMetaCopyView> copy = View.FindMetaCopy(recordGuid);
				if (copy.has_value() && copy->Hash == file.MetaHash)
				{
					verified.push_back(recordGuid);
				}
			}
			sources.push_back(std::move(source));
		}

		View.ForEachTombstone([&] (const STombstoneView& Tombstone)
		{
			FStringView mountName;
			FStringView relative;
			if (SplitMountPath(Tombstone.LastPath, mountName, relative) && mountName == mount->Name.View())
			{
				tombstones.push_back(SLifecycleTombstone {
					Tombstone.Guid, FString(Tombstone.LastPath), Tombstone.Hash, Tombstone.Identity,
					FileTimeToLifecycleMs(Tombstone.RemovedFileTime)
				});
			}
		});

		SLifecycleFacts facts;
		facts.NowMs = In.NowMs;
		facts.Safety = In.Rules->GetSafety(mount->Name);
		facts.Times = In.Lifecycle->Settings;
		facts.Salt = GetMountAssetSalt(*mount, In.Lifecycle->ProjectSalt);
		facts.bCommand = In.bCommand;
		facts.bVcsHold = In.bHold;
		facts.bWritesMount = bWritableMount;
		facts.Tombstones = tombstones;
		facts.LiveGuids = LiveGuids;
		facts.VerifiedCopies = verified;
		std::vector<FString> committed;
		SLifecycleResult result;
		const auto run = [&]
		{
			for (uint32 call = 0u; call < MaxLifecycleCalls; ++call)
			{
				facts.Sources = sources;
				facts.Metas = metas;
				result = RunLifecycle(facts);
				++Out.Runs;
				bool bAgain = false;
				if (!result.NeedContentHash.empty() && !In.bNoHashing)
				{
					bAgain = FetchHashes(result.NeedContentHash, sources) || bAgain;
				}
				if (result.bNeedCommitted && !facts.Committed.has_value())
				{
					committed = FetchCommitted();
					facts.Committed = std::span<const FString>(committed);
					bAgain = true;
				}
				if (!bAgain)
				{
					break;
				}
			}
		};
		run();

		// A repair of a kind this run does not apply is not dropped in silence (the lifecycle reports nothing where a repair
		// is coming): its files are taken as not writable here and the mount runs again, so the condition is reported with
		// its fix-it, as for any repair this process cannot make.
		const auto isKind = [&] (ELifecycleAction Kind)
		{
			return In.Kinds.empty() || std::find(In.Kinds.begin(), In.Kinds.end(), Kind) != In.Kinds.end();
		};
		std::vector<SLifecycleAction> leftOut;
		for (uint32 again = 0u; again < MaxKindRuns; ++again)
		{
			std::vector<SLifecycleAction> excluded;
			for (const SLifecycleAction& repair : result.Repairs)
			{
				if (!isKind(repair.Kind))
				{
					excluded.push_back(repair);
				}
			}
			if (excluded.empty())
			{
				break;
			}
			const auto concernsAny = [&] (FStringView Path)
			{
				return std::any_of(
					excluded.begin(), excluded.end(),
					[&] (const SLifecycleAction& Action) { return Concerns(Action, Path); });
			};
			for (SLifecycleSource& source : sources)
			{
				source.bWritable = source.bWritable && !concernsAny(source.MountPath);
			}
			for (SLifecycleMeta& meta : metas)
			{
				meta.bWritable = meta.bWritable && !concernsAny(meta.MountPath);
			}
			leftOut.insert(leftOut.end(), excluded.begin(), excluded.end());
			run();
		}
		for (SDiagnostic& problem : result.Problems)
		{
			const auto action = std::find_if(
				leftOut.begin(), leftOut.end(),
				[&] (const SLifecycleAction& Action) { return Concerns(Action, problem.Subject); });
			if (action != leftOut.end())
			{
				problem.Message +=
					FString::Format(" ({} is not among this run's repairs)", enum_::ToString(action->Kind));
			}
		}

		Out.WakeAtMs = std::min(Out.WakeAtMs, result.WakeAtMs);
		Out.bPending = Out.bPending || (In.bHold && (!sources.empty() || !metas.empty()));
		for (SLifecycleAction& repair : result.Repairs)
		{
			if (isKind(repair.Kind) && !In.Refused.contains(MakeActionKey(repair)))
			{
				Out.Repairs.push_back(std::move(repair));
			}
		}
		for (SLifecycleAction& fixIt : result.FixIts)
		{
			Out.FixIts.push_back(std::move(fixIt));
		}
		for (SLifecycleState& state : result.States)
		{
			States.push_back(std::move(state));
		}
		for (SDiagnostic& problem : result.Problems)
		{
			OutProblems.push_back(std::move(problem));
		}
	}

	// Hashes what the lifecycle asked for; true when anything new was learned. A file whose hash cannot be read (in use,
	// denied, changing while read) is marked bHashFailed for the rest of the run, which is news too: it then waits alone,
	// with its META001, rather than holding back every other new file of the mount; the event that follows tries again.
	bool FetchHashes (std::span<const FString> Paths, std::vector<SLifecycleSource>& Sources)
	{
		bool bLearned = false;
		for (const FString& path : Paths)
		{
			const auto source = std::find_if(
				Sources.begin(), Sources.end(),
				[&] (const SLifecycleSource& Source) { return Source.MountPath == path; });
			const std::optional<std::filesystem::path> absolute = ToAbsolute(path);
			if (source == Sources.end() || !absolute.has_value())
			{
				continue;
			}
			SHashed hashed = HashSource(*absolute);
			if (!hashed.Hash.has_value() && !hashed.bLfsPointer)
			{
				bLearned = bLearned || !source->bHashFailed;
				source->bHashFailed = true;
				continue;
			}
			source->Content = hashed.Hash;
			source->bLfsPointer = hashed.bLfsPointer;
			In.Caches->Hashes.insert_or_assign(path, hashed);
			NewHashes.insert_or_assign(path, std::move(hashed));
			bLearned = true;
		}
		return bLearned;
	}

	// The metas of every duplicate group that the VCS has committed, asked of each mount's provider in one call.
	[[nodiscard]] std::vector<FString> FetchCommitted () const
	{
		std::map<MountId, std::vector<FString>> byMount;
		for (const SLiveGuid& live : LiveGuids)
		{
			FStringView mountName;
			FStringView relative;
			if (!Duplicates.contains(live.Guid) || !SplitMountPath(live.MetaPath, mountName, relative))
			{
				continue;
			}
			if (const SMount* mount = In.Mounts->Find(mountName); mount != nullptr)
			{
				byMount[mount->Id].push_back(live.MetaPath);
			}
		}
		std::vector<FString> committed;
		for (const auto& [mount, paths] : byMount)
		{
			IVcsProvider* provider = mount < In.Providers.size() ? In.Providers[mount] : nullptr;
			if (provider == nullptr)
			{
				continue;   // None: nothing is committed (duplicates resolve by smallest path)
			}
			std::vector<FString> files;
			for (const FString& path : paths)
			{
				const std::optional<std::filesystem::path> absolute = ToAbsolute(path);
				files.push_back(absolute.has_value() ? FString::FromPath(*absolute) : FString());
			}
			std::vector<bool> isCommitted;
			const SVcsResult result = provider->GetCommittedFacts(files, isCommitted);
			if (result.Error != EVcsError::None)
			{
				log::Warning(
					log::Assets, "the VCS gives no committed facts for duplicate GUIDs ({}): the smallest path wins",
					result.Message);
				continue;
			}
			for (size_t i = 0u; i < paths.size() && i < isCommitted.size(); ++i)
			{
				if (isCommitted[i])
				{
					committed.push_back(paths[i]);
				}
			}
		}
		return committed;
	}

	// ---- Problems: what this process remembers, files, Validation, and the diff against the view ----

	void AddMemoryProblems (std::vector<SDiagnostic>& Problems) const
	{
		const auto inRun = [&] (FStringView Subject)
		{
			FStringView mountName;
			FStringView relative;
			const SMount* mount = SplitMountPath(Subject, mountName, relative) ? In.Mounts->Find(mountName) : nullptr;
			return mount != nullptr
				&& std::find(In.RunMounts.begin(), In.RunMounts.end(), mount->Id) != In.RunMounts.end()
				&& IsInScope(Subject, In.Paths);
		};
		// VCS001 for every meta known to hold CRLF: those this run looked at, and the others it did not look at again.
		FStringSet crLf = In.CrLfMetas;
		for (const auto& [path, bCrLf] : Out.CrLfChecked)
		{
			if (bCrLf)
			{
				crLf.insert(path);
			}
			else
			{
				crLf.erase(path);
			}
		}
		std::vector<FString> sorted(crLf.begin(), crLf.end());
		std::sort(
			sorted.begin(), sorted.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
		for (const FString& path : sorted)
		{
			if (inRun(path) && View.FindFileExact(path).has_value())
			{
				SDiagnostic problem;
				problem.Severity = ESeverity::Error;
				problem.Code = Vcs001;
				problem.Subject = path;
				problem.Message =
					"CRLF line endings in a meta, a hashed FRT text file: other machines hash other bytes. Give `*.meta` "
					"`text eol=lf` in .gitattributes and renormalize";
				Problems.push_back(std::move(problem));
			}
		}
		for (const SDiagnostic& problem : In.MemoryProblems)
		{
			if (inRun(problem.Subject))
			{
				Problems.push_back(problem);
			}
		}
	}

	/**
	 * The id ledgers (decision 16, §4.6, §13.4 META010), in a run over the whole of its mounts: for each owner root (the
	 * project directory, the engine checkout) with run mounts whose Safety.IdLedger is on, the live redirects of those
	 * mounts that its Schemas/Ids.lock.yml lacks. A live owner's run appends them (LedgerAppendRoot: UpdateIdLedger's one
	 * provider operation, CheckOut and then the write over what is there by then, on this worker; the registry reads the
	 * file again through the watcher). Whatever is still missing, in any process - a guest, `--ci`, a read-only run, the
	 * owner after a failed append - is META010 under the root's mount path, which the next run of the whole tree clears once
	 * the ledger holds it.
	 */
	void RunIdLedgers (std::vector<SDiagnostic>& Problems)
	{
		if (!In.Paths.empty())
		{
			return;
		}
		for (const SCycleInput::SLedgerRoot& ledgerRoot : In.LedgerRoots)
		{
			SCycleInput::SLedgerRoot root { ledgerRoot.Path, ledgerRoot.Subject, ledgerRoot.bEngine, {} };
			for (const MountId mount : ledgerRoot.Mounts)
			{
				if (std::find(In.RunMounts.begin(), In.RunMounts.end(), mount) != In.RunMounts.end())
				{
					root.Mounts.push_back(mount);
				}
			}
			if (root.Mounts.empty())
			{
				continue;
			}
			const FString& subject = root.Subject;
			const bool bEngine = root.bEngine;
			SIdLedger ledger;
			SDiagnostic error;
			if (!ReadIdLedger(root.Path, ledger, &error))
			{
				Problems.push_back(MakeIdLedgerGap({}, subject.View(), bEngine, error.Message.View()));
				continue;
			}
			const std::vector<SIdLedgerEntry> missing =
				FindMissingLedgerEntries(CollectLiveRedirects(View, root.Mounts), ledger);
			if (missing.empty())
			{
				continue;
			}
			FString failure;
			if (!In.LedgerAppendRoot.empty() && root.Path == In.LedgerAppendRoot && !In.bHold)
			{
				const SIdLedgerUpdate update = AppendIdLedger(root.Path, missing, In.LedgerProvider);
				if (update.Error.IsEmpty())
				{
					Out.LedgerAppended += update.Added;
					Out.LedgerPath = GetIdLedgerPath(root.Path);
					continue;
				}
				failure = update.Error;
			}
			Problems.push_back(MakeIdLedgerGap(missing, subject.View(), bEngine, failure.View()));
		}
	}

	void FinishProblems (std::vector<SDiagnostic>& Problems)
	{
		std::map<FString, std::vector<SDiagnostic>> lists;
		std::map<FString, std::shared_ptr<const SScanScope>> scopes;
		for (SDiagnostic& problem : Problems)
		{
			FStringView mountName;
			FStringView relative;
			const SMount* mount =
				SplitMountPath(problem.Subject, mountName, relative) ? In.Mounts->Find(mountName) : nullptr;
			if (mount == nullptr)
			{
				continue;
			}
			if (problem.File.IsEmpty())
			{
				problem.File = mount->GetSourceFile(relative);
			}
			// A guest names the owner, who creates the meta (§5.9).
			const bool bOwnersMount = mount->Id < In.OwnerMounts.size() && In.OwnerMounts[mount->Id] != 0u;
			const bool bRepairedHere = mount->Id < In.RootOf.size() && In.RootOf[mount->Id] != NoRoot;
			if (problem.Code == Meta001 && !In.Lifecycle->Owner.IsEmpty() && bOwnersMount && !bRepairedHere)
			{
				problem.Message +=
					FString::Format(" ({} owns /{}: it creates the meta)", In.Lifecycle->Owner, mount->Name);
			}
			const FString folder(
				GetMountPathParent(problem.Subject).IsEmpty()
					? problem.Subject.View()
					: GetMountPathParent(problem.Subject));
			std::shared_ptr<const SScanScope>& scope = scopes[folder];
			if (scope == nullptr)
			{
				std::vector<SDiagnostic> ignored;
				scope = In.Rules->OpenFolderScope(folder, ignored);
			}
			if (scope != nullptr)
			{
				In.Rules->ApplyValidation(*scope, problem);
			}
			lists[problem.Subject].push_back(std::move(problem));
		}

		std::map<FString, std::vector<SDiagnostic>> stored;
		View.ForEachProblem([&] (FStringView Subject, EProblemSource Source, const SDiagnostic& Diagnostic)
		{
			if (Source != EProblemSource::Lifecycle)
			{
				return;
			}
			FStringView mountName;
			FStringView relative;
			const SMount* mount = SplitMountPath(Subject, mountName, relative) ? In.Mounts->Find(mountName) : nullptr;
			if (mount != nullptr && std::find(In.RunMounts.begin(), In.RunMounts.end(), mount->Id) != In.RunMounts.end()
				&& IsInScope(Subject, In.Paths))
			{
				stored[FString(Subject)].push_back(Diagnostic);
			}
		});
		for (const auto& [subject, list] : stored)
		{
			if (!lists.contains(subject))
			{
				Out.Delta.Problems.push_back(SProblemsSet { subject, EProblemSource::Lifecycle, {} });
			}
		}
		for (auto& [subject, list] : lists)
		{
			const auto old = stored.find(subject);
			if (old == stored.end() || old->second != list)
			{
				Out.Delta.Problems.push_back(SProblemsSet { subject, EProblemSource::Lifecycle, list });
			}
			for (SDiagnostic& problem : list)
			{
				Out.Problems.push_back(std::move(problem));
			}
		}
	}

	// The states that differ from the rows, and the hashes learned, as FILES upserts of the rows as this view holds them.
	void AddStates ()
	{
		TStringMap<SFileUpsert> upserts;
		const auto upsertOf = [&] (FStringView Path, uint32 Row, const SFileData& File) -> SFileUpsert&
		{
			auto [it, bNew] = upserts.try_emplace(FString(Path));
			if (bNew)
			{
				SFileUpsert& upsert = it->second;
				upsert.MountPath = FString(File.MountPath);
				upsert.Size = File.Size;
				upsert.MTime = File.MTime;
				upsert.Identity = File.Identity;
				upsert.Class = Tables.Files.BaseClass[Row];
			}
			return it->second;
		};
		for (const SLifecycleState& state : States)
		{
			const std::optional<uint32> row = View.FindFileExact(state.MountPath);
			SFileData file;
			if (!row.has_value() || !View.GetFile(*row, file) || file.MetaState == state.State)
			{
				continue;
			}
			upsertOf(state.MountPath, *row, file).Meta = SFileMetaState { state.State, file.MetaHash };
		}
		for (const auto& [path, hashed] : NewHashes)
		{
			const std::optional<uint32> row = View.FindFileExact(path);
			SFileData file;
			if (!hashed.Hash.has_value() || !row.has_value() || !View.GetFile(*row, file) || file.ContentHash.IsValid()
				|| !(GetStatKey(file) == hashed.Stat))
			{
				continue;
			}
			upsertOf(path, *row, file).ContentHash = *hashed.Hash;
		}
		std::vector<FString> order;
		for (const auto& [path, upsert] : upserts)
		{
			order.push_back(path);
		}
		std::sort(order.begin(), order.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
		for (const FString& path : order)
		{
			Out.Delta.FileUpserts.push_back(std::move(upserts.at(path)));
		}
	}

	// ---- Planning ----

	[[nodiscard]] bool HasWriters () const noexcept
	{
		return std::any_of(
			In.Writers.begin(), In.Writers.end(), [] (const CAssetWriter* Writer) { return Writer != nullptr; });
	}

	// The root whose writer repairs the mount Path is in, NoRoot where nothing is written.
	[[nodiscard]] uint8 GetRootOf (FStringView Path) const noexcept
	{
		FStringView mountName;
		FStringView relative;
		const SMount* mount = SplitMountPath(Path, mountName, relative) ? In.Mounts->Find(mountName) : nullptr;
		if (mount == nullptr || mount->Id >= In.RootOf.size())
		{
			return NoRoot;
		}
		const uint8 root = In.RootOf[mount->Id];
		return root < In.Writers.size() && In.Writers[root] != nullptr ? root : NoRoot;
	}

	// Each action through the writer of its mount's root; the ReGuids of one result as one op per root (a batch's losers lie
	// in one mount, so in one root).
	void Plan (std::span<const SLifecycleAction> Actions)
	{
		if (!HasWriters())
		{
			return;
		}
		std::map<uint8, std::vector<SLifecycleAction>> reGuids;
		for (const SLifecycleAction& action : Actions)
		{
			const uint8 root = GetRootOf(action.Path);
			if (root == NoRoot)
			{
				SDiagnostic problem;
				problem.Severity = ESeverity::Warning;
				problem.Subject = action.Path;
				problem.Message = "this process does not write this mount";
				Out.PlanProblems.push_back(std::move(problem));
				continue;
			}
			if (action.Kind == ELifecycleAction::ReGuid)
			{
				reGuids[root].push_back(action);
				continue;
			}
			PlanOne(root, std::span<const SLifecycleAction>(&action, 1u));
		}
		for (const auto& [root, actions] : reGuids)
		{
			PlanOne(root, actions);
		}
	}

	void PlanOne (uint8 Root, std::span<const SLifecycleAction> Actions)
	{
		SPlannedOp planned;
		planned.Root = Root;
		std::vector<FString> leftOut;
		const bool bPlanned = PlanRepairOp(*In.Writers[Root], View, Actions, planned.Op, Out.PlanProblems, &leftOut)
			&& !planned.Op.Steps.empty();
		for (size_t i = 0u; i < Actions.size(); ++i)
		{
			if (i >= leftOut.size() || leftOut[i].IsEmpty())
			{
				planned.Actions.push_back(Actions[i]);
			}
			else
			{
				AddLeftOut(Actions[i], leftOut[i]);
			}
		}
		if (bPlanned)
		{
			Out.Ops.push_back(std::move(planned));
		}
	}

	// Shown as the duplicate it still is, with its fix-it, and tried again.
	void AddLeftOut (const SLifecycleAction& Action, const FString& Reason)
	{
		SDiagnostic problem;
		problem.Severity = ESeverity::Error;
		problem.Subject = FString(GetAssetOf(Action.Path));
		problem.Code = Meta003;
		problem.Message = FString::Format(
			"duplicate GUID {}: it gets a new one once this is over: {}",
			!Action.Remap.empty() ? Action.Remap.front().first.ToString() : FString(), Reason);
		LeftOut.push_back(std::move(problem));
		Out.FixIts.push_back(Action);
		Out.PlanAgain.insert(Action.Path);
	}
};


struct SOpResult
{
	std::vector<SLifecycleAction> Actions;
	SAssetCommandResult Result;
};


// ---------------- What a job that writes knows and tells of the ops that were left unfinished ----------------


// A queued op that stands unfinished in the journal of its root: what its end needs, whoever finishes it.
struct LeftOp_D
{
	uint64 Ticket = 0u;
	SAssetOp Op;                // as it was given to the writer
	SAssetWriteReport Report;   // of the run that left it
	bool bKeepForUndo = false;
};


// That op at its end.
struct EndedOp_D
{
	uint64 Ticket = 0u;
	SAssetOp Op;
	SAssetWriteReport Report;
	std::optional<SAssetOp> Inverse;
	FString WhyNoInverse;
};


// What a root's journal holds unfinished once a job has ended.
struct Unfinished_D
{
	SGuid Id;
	FString Verb;
	FString Why;   // empty: this job did not try to finish it
};


// The writers of a job, by root, with what stands unfinished in their journals.
struct WriterSet_D
{
	std::vector<CAssetWriter*> Writers;
	std::vector<std::shared_ptr<const LeftOp_D>> Left;

	[[nodiscard]] CAssetWriter* Find (uint8 Root) const { return Root < Writers.size() ? Writers[Root] : nullptr; }
};


struct WriterSetResult_D
{
	std::vector<EndedOp_D> Ended;
	std::vector<std::optional<Unfinished_D>> Unfinished;   // by root
	TouchedFiles_D Touched;
};


// The files of Op, and of the earlier op that its run finished first.
void AddTouched (const SAssetOp& Op, const SAssetWriteReport& Report, TouchedFiles_D& Out)
{
	if (Report.Rolled != nullptr)
	{
		AddTouched(Report.Rolled->Entry.Op, Report.Rolled->Report, Out);
	}
	if (!Report.bChangedDisk && !Report.bStale)
	{
		return;
	}
	// A stale op's own files too: the change that made it stale may not be in the registry yet, and the next plan must be
	// made from it, not from what was there before.
	for (const SAssetOpStep& step : Op.Steps)
	{
		if (!step.ToPath.IsEmpty())
		{
			Out.Came.push_back(step.ToPath);
		}
		// Not a copy's source, which stays as it is, nor the old spelling of a rename in the case only.
		if (step.Kind == EAssetOpStep::CopyFile || FoldEqual(step.Path, step.ToPath))
		{
			continue;
		}
		const bool bGoes = step.Kind == EAssetOpStep::Move || step.Kind == EAssetOpStep::Trash
			|| step.Kind == EAssetOpStep::RemoveEmptyFolder;
		// A rename inside a folder is one scan's, whatever the order.
		const bool bLeft = bGoes && GetMountPathParent(step.Path) != GetMountPathParent(step.ToPath);
		(bLeft ? Out.Left : Out.Came).push_back(step.Path);
	}
}

[[nodiscard]] EndedOp_D EndOp (
	const CAssetWriter& Writer,
	uint64 Ticket,
	SAssetOp&& Op,
	SAssetWriteReport&& Report,
	bool bKeep)
{
	EndedOp_D ended;
	ended.Ticket = Ticket;
	ended.Op = std::move(Op);
	ended.Report = std::move(Report);
	if (bKeep)
	{
		const std::filesystem::path folder = GetUndoFolder(Writer.GetOwnerRoot(), ended.Op.Id);
		if (ended.Report.bChangedDisk)
		{
			ended.Inverse = MakeInverseOp(ended.Op, ended.Report, folder, ended.WhyNoInverse);
		}
		if (!ended.Inverse.has_value() && !ended.Report.bStoppedByVcs)   // else a command may be at work yet
		{
			(void)RemoveUndoFolder(Writer.GetOwnerRoot(), folder);   // nothing will copy from it
		}
	}
	return ended;
}

// Rolled was finished by a job on the root Root: the one who had it queued is to be told.
void AddEnded (const WriterSet_D& Set, uint8 Root, const RolledOp_D& Rolled, WriterSetResult_D& Out)
{
	const std::shared_ptr<const LeftOp_D> left = Root < Set.Left.size() ? Set.Left[Root] : nullptr;
	if (left == nullptr || left->Op.Id != Rolled.Entry.Op.Id)
	{
		return;
	}
	SAssetWriteReport report = left->Report;
	AddRolledForward(left->Op, Rolled, report);
	Out.Ended.push_back(
		EndOp(*Set.Writers[Root], left->Ticket, SAssetOp(left->Op), std::move(report), left->bKeepForUndo));
}

// Whys, by root: why the op that its journal holds is not finished, where the job has tried it.
void ReadUnfinished (const WriterSet_D& Set, std::span<const FString> Whys, WriterSetResult_D& Out)
{
	Out.Unfinished.resize(Set.Writers.size());
	for (size_t root = 0u; root < Set.Writers.size(); ++root)
	{
		if (Set.Writers[root] == nullptr)
		{
			continue;
		}
		FString error;
		const std::optional<SOpJournalEntry> entry = Set.Writers[root]->GetUnfinished(&error);
		if (const FString waits = entry.has_value() ? Set.Writers[root]->GetWhyItWaits() : FString(); !waits.IsEmpty())
		{
			Out.Unfinished[root] =
				Unfinished_D { entry->Op.Id, entry->Op.Verb, DescribeWaitingOpInPanel(entry->Op, waits) };
		}
		else if (entry.has_value())
		{
			const bool bHasWhy = root < Whys.size() && !Whys[root].IsEmpty();
			Out.Unfinished[root] = Unfinished_D {
				entry->Op.Id, entry->Op.Verb,
				DescribeWaitingOpInPanel(entry->Op, bHasWhy ? Whys[root].View() : FStringView("it was interrupted"))
			};
		}
		else if (!error.IsEmpty())
		{
			Out.Unfinished[root] = Unfinished_D { SGuid(), FString(), std::move(error) };
		}
	}
}


struct SOpsOutput
{
	std::vector<SOpResult> Results;
	std::vector<SDiagnostic> Untracked;      // VCS003
	std::vector<SDiagnostic> StoppedByVcs;   // why nothing more was run, where a command of the VCS did not come to an end
	WriterSetResult_D Set;
};


// An op of a RunNow that stopped with a part written, for the next op of its writer to finish.
struct HalfwayOp_D
{
	SGuid Id;
	std::vector<SLifecycleAction> Actions;
	std::vector<SDiagnostic> Problems;   // why it stopped
};


// Each op's actions into Report's AppliedActions or RefusedActions, before ApplyOps moves the refused ones away. A
// stale op (the disk moved on since its plan) is in neither: ApplyOps counts it as neither, and the run that follows
// plans it again from what is there now, so it was not run. One that stopped halfway, which ApplyOps takes for stale too, waits
// in InOutHalfway: its actions are applied once an op of a later round has finished it.
void RecordOutcomes (const SOpsOutput& Output, SRepairReport& Report, std::vector<HalfwayOp_D>& InOutHalfway)
{
	for (const SOpResult& result : Output.Results)
	{
		if (const std::shared_ptr<const RolledOp_D>& rolled = result.Result.Report.Rolled; rolled != nullptr)
		{
			const auto finished = std::find_if(
				InOutHalfway.begin(), InOutHalfway.end(),
				[&rolled] (const HalfwayOp_D& Op) { return Op.Id == rolled->Entry.Op.Id; });
			if (finished != InOutHalfway.end())
			{
				// With a file that it left as it was, the next round plans what is still to do.
				if (!rolled->Report.bStale)
				{
					Report.Applied += static_cast<uint32>(finished->Actions.size());
					Report.AppliedActions.insert(
						Report.AppliedActions.end(), finished->Actions.begin(), finished->Actions.end());
				}
				InOutHalfway.erase(finished);
			}
		}
		if (result.Result.Report.bStale)
		{
			if (result.Result.Report.bLeftUnfinished)
			{
				InOutHalfway.push_back(HalfwayOp_D { result.Result.Op.Id, result.Actions, result.Result.Problems });
			}
			continue;
		}
		const bool bApplied = result.Result.Vcs.Error == EVcsError::None;
		std::vector<SLifecycleAction>& into = bApplied ? Report.AppliedActions : Report.RefusedActions;
		into.insert(into.end(), result.Actions.begin(), result.Actions.end());
		if (!bApplied && result.Result.Report.bRefusedByVcs)
		{
			Report.VcsRefusedActions.insert(
				Report.VcsRefusedActions.end(), result.Actions.begin(), result.Actions.end());
		}
	}
}

// The ops of one proposal set, in order, on a worker; then, with bAskForStatus, what StatusOf says of the metas they created
// (VCS003), in one call per provider: Git's StatusOf reads the status of the whole mount, so a call per meta would be one per
// file.
[[nodiscard]] SOpsOutput RunOps (const WriterSet_D& Set, std::vector<SPlannedOp>&& Ops, bool bAskForStatus)
{
	SOpsOutput out;
	std::vector<FString> whys(Set.Writers.size());
	struct SCreated
	{
		std::vector<FString> Subjects;    // the sources, as mount paths
		std::vector<FString> MetaFiles;   // each subject's meta as a diagnostic's File (relative to its owner root)
		std::vector<FString> Files;       // source and meta, absolute, two per subject
	};
	std::map<IVcsProvider*, SCreated> created;
	bool bUnfinished = false;
	for (SPlannedOp& planned : Ops)
	{
		SOpResult result;
		result.Actions = std::move(planned.Actions);
		if (Set.Find(planned.Root) == nullptr)
		{
			continue;   // planned for a writer since rebuilt without that root: proposed again by the next run
		}
		if (bUnfinished || !out.StoppedByVcs.empty())
		{
			// An op of this set was left in the journal: the next would roll it forward first and then be stale, or fail on
			// the same cause and be refused for it. Or each would wait for the VCS as long as the one before. Nothing more is
			// run; the next run plans from what is on disk then.
			result.Result.Op = std::move(planned.Op);
			result.Result.Report.bStale = true;
			result.Result.Vcs = {
				EVcsError::Failed,
				bUnfinished
					? "not run: an earlier repair of this round was left unfinished"
					: "not run: an earlier repair of this round had to wait for the version control system for too long"
			};
			out.Results.push_back(std::move(result));
			continue;
		}
		CAssetWriter& writer = *Set.Find(planned.Root);
		result.Result = RunAssetOp(writer, std::move(planned.Op));
		if (!result.Result.Report.WhyUnfinished.IsEmpty())
		{
			whys[planned.Root] = result.Result.Report.WhyUnfinished;
		}
		if (result.Result.Report.Rolled != nullptr)
		{
			AddEnded(Set, planned.Root, *result.Result.Report.Rolled, out.Set);
		}
		bUnfinished = result.Result.Report.bLeftUnfinished;
		if (bUnfinished && !result.Result.Report.bRefusedByVcs)
		{
			// A write failed halfway (a sharing violation): not the VCS's refusal, and not to wait for an event. The next run
			// plans again, and its first op rolls this one forward first and is then planned again itself; a cause that
			// persists fails that roll-forward, which refuses the next op.
			result.Result.Report.bStale = true;
		}
		else if (result.Result.Report.bStoppedByVcs && !result.Result.Report.bChangedDisk)
		{
			// Nothing refused it, so it needs no event to come again: the next run waits until the VCS is at rest.
			result.Result.Report.bStale = true;
			out.StoppedByVcs = result.Result.Problems;
		}
		const SAssetWriteReport& report = result.Result.Report;
		AddTouched(result.Result.Op, report, out.Set.Touched);
		const bool bCreated =
			result.Result.Op.Verb == FStringView("create-meta") || result.Result.Op.Verb == FStringView("restore-meta");
		if (bAskForStatus && result.Result.Vcs.Error == EVcsError::None && bCreated && writer.GetMounts() != nullptr)
		{
			for (const SAssetOpStep& step : result.Result.Op.Steps)
			{
				const std::optional<FStringView> source = GetMetaSource(step.Path);
				IVcsProvider* provider = source.has_value() ? writer.FindProvider(*source) : nullptr;
				const std::optional<std::filesystem::path> sourcePath =
					source.has_value() ? writer.GetMounts()->FromMountPath(*source) : std::nullopt;
				const std::optional<std::filesystem::path> metaPath = writer.GetMounts()->FromMountPath(step.Path);
				if (provider == nullptr || !sourcePath.has_value() || !metaPath.has_value())
				{
					continue;
				}
				SCreated& batch = created[provider];
				batch.Subjects.emplace_back(*source);
				FStringView mountName;
				FStringView relative;
				const SMount* mount =
					SplitMountPath(step.Path, mountName, relative) ? writer.GetMounts()->Find(mountName) : nullptr;
				batch.MetaFiles.push_back(mount != nullptr ? mount->GetSourceFile(relative) : FString());
				batch.Files.push_back(FString::FromPath(*sourcePath));
				batch.Files.push_back(FString::FromPath(*metaPath));
			}
		}
		out.Results.push_back(std::move(result));
	}
	for (const auto& [provider, batch] : created)
	{
		std::vector<SVcsStatus> status;
		if (provider->StatusOf(batch.Files, status).Error != EVcsError::None || status.size() != batch.Files.size())
		{
			continue;
		}
		for (size_t i = 0u; i < batch.Subjects.size(); ++i)
		{
			if (!IsUntrackedBesideTracked(status[2u * i], status[2u * i + 1u]))
			{
				continue;
			}
			SDiagnostic problem;
			problem.Severity = ESeverity::Warning;
			problem.Code = Vcs003;
			problem.Subject = batch.Subjects[i];
			problem.File = batch.MetaFiles[i];   // the half to add, as validate's VCS003 names it (Validation.h)
			const FString command = provider->GetAddCommand(batch.Files[2u * i + 1u]);
			problem.Message = command.IsEmpty()
				? FString("generated locally: commit it. Its source is tracked and its new meta is not")
				: FString::Format(
					"generated locally: commit it. Its source is tracked and its new meta is not ({})", command);
			out.Untracked.push_back(std::move(problem));
		}
	}
	ReadUnfinished(Set, whys, out.Set);
	return out;
}


// ---------------- The jobs of the queue ----------------

[[nodiscard]] SDiagnostic MakeOpProblem (ESeverity Severity, FString Message, FStringView Subject = FStringView())
{
	SDiagnostic problem;
	problem.Severity = Severity;
	problem.Subject = FString(Subject);
	problem.Message = std::move(Message);
	return problem;
}

// The registry's committed view shows File as the disk has it: whatever wrote it last, the row and its record are in.
[[nodiscard]] bool IsCommitted (const CRegistryView& View, const CMountTable& Mounts, FStringView File)
{
	const std::optional<std::filesystem::path> path = Mounts.FromMountPath(File);
	const std::optional<platform::SFileStat> stat =
		path.has_value() ? platform::Stat(*path) : std::optional<platform::SFileStat>();
	const std::optional<uint32> row = View.FindFileExact(File);
	if (!stat.has_value() || stat->bDirectory)
	{
		return !row.has_value();
	}
	SFileData file;
	return row.has_value() && View.GetFile(*row, file) && file.Size == stat->Size && file.MTime == stat->LastWriteTime;
}


struct ExpectedWrite_D
{
	std::filesystem::path Path;
	hash::SContentHash Hash;
	uint64 Size = 0u;
};


// What the watcher is told beforehand of the ops of one job.
struct Announced_D
{
	std::vector<ExpectedWrite_D> Writes;
	std::shared_ptr<OwnPaths_T> Paths = std::make_shared<OwnPaths_T>();

	// bLooks: it asks the disk how large the files are that Op copies, so not in a frame.
	void Add (const SAssetOp& Op, const CMountTable& Mounts, bool bLooks)
	{
		ForEachExpectedWrite(Op, [&] (FStringView MountPath, const hash::SContentHash& Hash, uint64 Size)
		{
			if (std::optional<std::filesystem::path> path = Mounts.FromMountPath(MountPath); path.has_value())
			{
				Writes.push_back(ExpectedWrite_D { std::move(*path), Hash, Size });
			}
		}, bLooks ? &Mounts : nullptr);
		AddOwnPaths(Op, Mounts, *Paths);
	}
};


struct MadeOp_D
{
	bool bCommitted = true;   // false: nothing was made, the registry does not hold yet what the last op touched
	bool bMade = false;
	bool bIsOver = false;   // AssetOpOutcome_D's
	SAssetOp Op;
	Announced_D Announced;
	std::vector<SDiagnostic> Problems;
};


[[nodiscard]] MadeOp_D MakeQueuedOp (
	const CAssetWriter& Writer,
	const CRegistryView& View,
	const AssetOpRequest_D& Request,
	std::span<const FString> Awaited)
{
	MadeOp_D out;
	const CMountTable& mounts = *Writer.GetMounts();
	out.bCommitted = std::all_of(
		Awaited.begin(), Awaited.end(), [&] (const FString& File) { return IsCommitted(View, mounts, File); });
	if (!out.bCommitted)
	{
		return out;
	}
	if (Request.Make)
	{
		out.bMade = Request.Make(Writer, View, out.Op, out.Problems);
	}
	else
	{
		out.Op = Request.Op;
		const FString taken = FindTakenIdentity(out.Op, mounts, View);
		out.bMade = taken.IsEmpty();
		out.bIsOver = !out.bMade;
		if (!out.bMade)
		{
			out.Problems.push_back(MakeOpProblem(
				ESeverity::Error,
				FString::Format(
					"'{}' cannot be done: '{}' has the identity by now that would come back", out.Op.Verb,
					unicode::ToDisplayText(taken)),
				taken));
		}
		else if (Request.Check)
		{
			out.bMade = Request.Check(Writer, View, out.Problems);
		}
	}
	for (const SAssetOpStep& step : out.Op.Steps)
	{
		if (out.bMade && (step.Kind == EAssetOpStep::Move || step.Kind == EAssetOpStep::Trash) && !step.Hash.IsValid())
		{
			out.bMade = false;
			out.Problems.push_back(MakeOpProblem(
				ESeverity::Error,
				FString::Format(
					"'{}' does not say what '{}' holds, so it could take away what was saved since", out.Op.Verb,
					unicode::ToDisplayText(step.Path)),
				step.Path));
		}
	}
	if (out.bMade)
	{
		out.Announced.Add(out.Op, mounts, true);
	}
	return out;
}


// What a job of the queue leaves: the run of an op, a retry or an abandoning.
struct QueuedRun_D
{
	AssetOpState_E State = AssetOpState_E::Refused;
	bool bAgain = false;   // not looked at, because it was planned before an earlier op was finished: once more, not counted
	EndedOp_D Op;
	std::vector<SDiagnostic> Problems;
	WriterSetResult_D Set;
};


// Whether Unfinished is the op Id that a person asked for; if not, Out says that it is over.
[[nodiscard]] bool IsAskedFor (const std::optional<SOpJournalEntry>& Unfinished, const SGuid& Id, QueuedRun_D& Out)
{
	if (Unfinished.has_value() && Unfinished->Op.Id == Id)
	{
		return true;
	}
	Out.Problems.push_back(MakeOpProblem(
		ESeverity::Error,
		Unfinished.has_value()
			? FString::Format("that operation is over: by now '{}' is unfinished here", Unfinished->Op.Verb)
			: FString("no operation is unfinished here")));
	return false;
}

[[nodiscard]] QueuedRun_D RetryUnfinished (const WriterSet_D& Set, uint8 Root, const SGuid& Id)
{
	QueuedRun_D out;
	CAssetWriter& writer = *Set.Find(Root);
	std::vector<FString> whys(Set.Writers.size());
	std::optional<SOpJournalEntry> entry = writer.GetUnfinished(&whys[Root]);
	if (!whys[Root].IsEmpty())
	{
		out.Problems.push_back(MakeOpProblem(ESeverity::Error, whys[Root]));
	}
	else if (IsAskedFor(entry, Id, out))
	{
		RolledOp_D rolled { std::move(*entry), {} };
		if (writer.RollForward(rolled.Report, &whys[Root]))
		{
			out.State = AssetOpState_E::Applied;
			AddEnded(Set, Root, rolled, out.Set);
		}
		else
		{
			out.State = AssetOpState_E::Unfinished;
			if (rolled.Report.bAsksPerson)
			{
				out.Problems = ListStoppedOp(rolled.Report);
			}
			else
			{
				out.Problems.push_back(MakeOpProblem(
					ESeverity::Error,
					FString::Format("'{}' could not be finished: {}", rolled.Entry.Op.Verb, whys[Root])));
			}
		}
		AddTouched(rolled.Entry.Op, rolled.Report, out.Set.Touched);
		out.Op.Op = std::move(rolled.Entry.Op);
		out.Op.Report = std::move(rolled.Report);
	}
	ReadUnfinished(Set, whys, out.Set);
	return out;
}

[[nodiscard]] QueuedRun_D RunQueuedOp (const WriterSet_D& Set, uint8 Root, uint64 Ticket, SAssetOp&& Op, bool bKeep)
{
	QueuedRun_D out;
	CAssetWriter& writer = *Set.Find(Root);
	if (const std::optional<SOpJournalEntry> unfinished = writer.GetUnfinished();
		unfinished.has_value() && unfinished->Op.Id == Op.Id)
	{
		// An undo that stopped halfway, asked for again. Begun anew it would keep the files as its first run left them, in
		// place of those that its redo is to bring back.
		out = RetryUnfinished(Set, Root, Op.Id);
		out.State = out.State == AssetOpState_E::Unfinished ? AssetOpState_E::Refused : out.State;
		return out;
	}
	std::vector<FString> whys(Set.Writers.size());
	FString why;
	if (bKeep && !KeepForUndo(Op, *writer.GetMounts(), GetUndoFolder(writer.GetOwnerRoot(), Op.Id), why))
	{
		out.Problems.push_back(MakeOpProblem(ESeverity::Error, std::move(why)));
		out.Op.Op = std::move(Op);
		ReadUnfinished(Set, whys, out.Set);
		return out;
	}
	SAssetCommandResult result = RunAssetOp(writer, std::move(Op), bKeep);
	SAssetWriteReport& report = result.Report;
	if (report.Rolled != nullptr)
	{
		AddEnded(Set, Root, *report.Rolled, out.Set);
	}
	AddTouched(result.Op, report, out.Set.Touched);
	out.bAgain = report.bStale && !report.RolledForward.empty();
	if (report.bLeftUnfinished)
	{
		out.State = AssetOpState_E::Unfinished;
	}
	else if (result.Vcs.Error == EVcsError::None)
	{
		out.State = AssetOpState_E::Applied;
	}
	else
	{
		out.State = report.bStale ? AssetOpState_E::NotApplied : AssetOpState_E::Refused;
	}
	whys[Root] = report.WhyUnfinished;
	out.Problems = std::move(result.Problems);
	// One that is left unfinished keeps its files for the end that it will have.
	out.Op = EndOp(
		writer, Ticket, std::move(result.Op), std::move(report), bKeep && out.State != AssetOpState_E::Unfinished);
	ReadUnfinished(Set, whys, out.Set);
	return out;
}

// What an abandoned op did not do, a line for each step.
[[nodiscard]] SDiagnostic DescribeStepNotDone (const SAssetOpStep& Step)
{
	const FString path = unicode::ToDisplayText(Step.Path);
	const FString to = unicode::ToDisplayText(Step.ToPath);
	FString message;
	switch (Step.Kind)
	{
		case EAssetOpStep::WriteFile: message = FString::Format("'{}' was not written", path); break;
		case EAssetOpStep::Move: message = FString::Format("'{}' was not moved to '{}'", path, to); break;
		case EAssetOpStep::Trash: message = FString::Format("'{}' was not deleted", path); break;
		case EAssetOpStep::CopyFile:
			message = IsKeptFile(Step.Path)
				? FString::Format("'{}' did not get its earlier contents back", to)
				: FString::Format("'{}' was not copied to '{}'", path, to);
			break;
		case EAssetOpStep::MakeFolder: message = FString::Format("the folder '{}' was not made", path); break;
		case EAssetOpStep::RemoveEmptyFolder: message = FString::Format("the folder '{}' was not removed", path); break;
	}
	return MakeOpProblem(
		ESeverity::Warning, std::move(message), Step.Kind == EAssetOpStep::CopyFile ? Step.ToPath : Step.Path);
}

[[nodiscard]] QueuedRun_D AbandonUnfinished (const WriterSet_D& Set, uint8 Root, const SGuid& Id)
{
	QueuedRun_D out;
	CAssetWriter& writer = *Set.Find(Root);
	std::vector<FString> whys(Set.Writers.size());
	SOpJournalEntry left;
	const std::optional<SOpJournalEntry> entry = writer.GetUnfinished(&whys[Root]);
	const bool bReadable = whys[Root].IsEmpty();
	if (bReadable && !IsAskedFor(entry, Id, out))
	{
		ReadUnfinished(Set, whys, out.Set);
		return out;
	}
	// A log that cannot be read names no op, so neither may who asks: only a damaged one can be given up so.
	if ((bReadable || !Id.IsValid()) && writer.Abandon(left, out.Op.Report, &whys[Root]))
	{
		out.State = AssetOpState_E::Abandoned;
		out.Op.Op = std::move(left.Op);
		if (!bReadable)
		{
			out.Problems.push_back(MakeOpProblem(
				ESeverity::Warning,
				"the damaged journal was emptied: nobody can say what the operation in it had not done yet"));
			if (const std::shared_ptr<const LeftOp_D> known = Root < Set.Left.size() ? Set.Left[Root] : nullptr;
				known != nullptr)
			{
				out.Op.Op = known->Op;   // it was this process's own
			}
		}
		const FStringSetIgnoreCase putAway(out.Op.Report.PutAway.begin(), out.Op.Report.PutAway.end());
		const FStringSetIgnoreCase gone(out.Op.Report.Gone.begin(), out.Op.Report.Gone.end());
		for (size_t index = 0u; index < out.Op.Op.Steps.size() && index < out.Op.Report.Results.size(); ++index)
		{
			if (out.Op.Report.Results[index] != AssetStepResult_E::NotRun)
			{
				continue;
			}
			const SAssetOpStep& step = out.Op.Op.Steps[index];
			const FString& path = putAway.contains(step.ToPath) || gone.contains(step.ToPath) ? step.ToPath : step.Path;
			const bool bPutAway = putAway.contains(path);
			out.Problems.push_back(
				bPutAway || gone.contains(path)
					? MakeOpProblem(
						ESeverity::Warning,
						FString::Format(
							"'{}' is {}", unicode::ToDisplayText(path), bPutAway ? "in the stash" : "gone"),
						path)
					: DescribeStepNotDone(step));
		}
		// Its files are not as a finished op leaves them, whoever changed them.
		SAssetWriteReport changed;
		changed.bChangedDisk = true;
		AddTouched(out.Op.Op, changed, out.Set.Touched);
	}
	else
	{
		out.Problems.push_back(MakeOpProblem(ESeverity::Error, whys[Root]));
	}
	ReadUnfinished(Set, whys, out.Set);
	return out;
}
}


uint64 GetLifecycleNowMs () noexcept
{
	return FileTimeToLifecycleMs(GetFileTimeNow());
}


namespace
{
// What the claims of this process have finished (TakeOwnership), by owner root, until the repairs of a registry take it. The
// host makes the registry long after the claim, and passes on no more than who the owner is.
struct FinishedByClaim_D
{
	std::filesystem::path Root;
	FString Text;
	std::vector<SDiagnostic> Left;
};


std::mutex gFinishedByClaimMutex;
std::vector<FinishedByClaim_D> gFinishedByClaim;

// How long the claims, and the start of the repairs that follows, have waited for commands of a VCS already: a host does all
// of that before it shows anything, so they have CAssetWriter::kStartWaitMs together.
std::atomic<uint32> gStartWaitedMs = 0u;

uint32 GetStartWaitMs () noexcept
{
	return CAssetWriter::kStartWaitMs - std::min(CAssetWriter::kStartWaitMs, gStartWaitedMs.load());
}

// An interrupted op that a start has finished.
[[nodiscard]] FString DescribeFinishedOp (const SAssetOp& Op, const SAssetWriteReport& Report)
{
	FString text = DescribeOpAsCommand(Op);
	const FString left = DescribeLeft(Report);
	if (!left.IsEmpty())
	{
		text.AppendFormat(": {}", left);
	}
	if (!Report.Binned.empty())
	{
		text.AppendFormat("{}{}", left.IsEmpty() ? ": " : ", ", DescribeBinned(Report.Binned.size()));
	}
	return text;
}

// The files that such an op left as they are, or without which it had to end.
[[nodiscard]] std::vector<SDiagnostic> ListLeftFiles (const SAssetWriteReport& Report)
{
	std::vector<SDiagnostic> problems;
	for (LeftFile_D& file : ListLeft(Report))
	{
		problems.push_back(MakeOpProblem(ESeverity::Warning, std::move(file.Why), file.Path));
	}
	return problems;
}

// Of an op that ends while the editor closes: nobody is there any more who would be told.
void LogBinned (const SAssetOp& Op, const SAssetWriteReport& Report)
{
	if (!Report.Binned.empty())
	{
		const FString op = DescribeOp(Op);
		log::Info(
			log::Assets, "{}{}: {}.", FString(op.View().Left(1u)).ToUpper(), op.View().RightChop(1u),
			DescribeBinned(Report.Binned.size()));
	}
}

void AddFinishedByClaim (const std::filesystem::path& Root, FString Text, std::vector<SDiagnostic> Left)
{
	const std::lock_guard lock(gFinishedByClaimMutex);
	gFinishedByClaim.push_back({ platform::NormalizePath(Root), std::move(Text), std::move(Left) });
}

void TakeFinishedByClaim (
	const std::filesystem::path& Root,
	std::vector<FString>& Out,
	std::vector<SDiagnostic>& OutLeft)
{
	const std::filesystem::path root = platform::NormalizePath(Root);
	const std::lock_guard lock(gFinishedByClaimMutex);
	std::erase_if(gFinishedByClaim, [&] (FinishedByClaim_D& Finished)
	{
		if (Finished.Root != root)
		{
			return false;
		}
		Out.push_back(std::move(Finished.Text));
		OutLeft.insert(OutLeft.end(), Finished.Left.begin(), Finished.Left.end());
		return true;
	});
}
}


struct CAssetRepairs::SImpl
{
	explicit SImpl (SAssetRepairsDesc InDesc)
		: Desc(std::move(InDesc))
		, Lifecycle(*Desc.Lifecycle)
		, Caches(std::make_shared<SCaches>())
	{
		const size_t mountCount = Desc.Mounts->GetMounts().size();
		Providers.assign(mountCount, nullptr);
		Settled.assign(mountCount, uint8(Lifecycle.bProvidersPending ? 0u : 1u));
		Writable.assign(mountCount, uint8(0u));
		RootOf.assign(mountCount, NoRoot);
		OwnerMounts.assign(mountCount, uint8(0u));
		for (const MountId mount : Desc.OwnedMounts)
		{
			if (mount < mountCount)
			{
				OwnerMounts[mount] = 1u;
			}
		}
		for (const auto& [mount, provider] : Lifecycle.Providers)
		{
			if (mount < mountCount)
			{
				Providers[mount] = provider;
				Settled[mount] = 1u;
			}
		}
		bProvidersPending = std::any_of(Settled.begin(), Settled.end(), [] (uint8 Value) { return Value == 0u; });
		// Root 0 is the owner root's, root 1 the engine root's in engine-owner mode (SAssetRepairsDesc::EngineRoot).
		Roots.push_back(SRoot { Desc.OwnerRoot, Desc.OwnedMounts });
		if (!Desc.EngineRoot.empty() && !Desc.EngineMounts.empty())
		{
			Roots.push_back(SRoot { Desc.EngineRoot, Desc.EngineMounts });
		}
		if (Desc.bWriter && Lifecycle.bRepairs)
		{
			for (size_t root = 0u; root < Roots.size(); ++root)
			{
				for (const MountId mount : Roots[root].Mounts)
				{
					if (mount < mountCount && RootOf[mount] == NoRoot)
					{
						Writable[mount] = 1u;
						RootOf[mount] = static_cast<uint8>(root);
					}
				}
			}
		}
		MakeWriters();
		if (Desc.Watcher != nullptr && Lifecycle.Settings.bWaitForVcs)
		{
			// The watcher's hold (edit [56]): the narrower question, any mount's tree being rewritten, so an open merge
			// holds repairs but never hot reload. Unset with WaitForVcs off: settle windows alone.
			Desc.Watcher->SetVcsBusyQuery([this] () { return IsAnyRewritingTree(); });
			bBusyQuerySet = true;
		}
	}

	~SImpl () { ClearBusyQuery(); }

	void ClearBusyQuery ()
	{
		if (bBusyQuerySet && Desc.Watcher != nullptr)
		{
			Desc.Watcher->SetVcsBusyQuery(nullptr);
			bBusyQuerySet = false;
		}
	}

	[[nodiscard]] bool HasWriter () const noexcept
	{
		return std::any_of(Writable.begin(), Writable.end(), [] (uint8 Value) { return Value != 0u; });
	}

	/**
	 * A live run's id ledger append (RunIdLedgers): the owner root's ledger, by a writer whose lifecycle repairs (never a
	 * guest, `--ci`, a read-only or a scripted run) once the providers are settled, and never /Engine's from engine-owner
	 * mode (only its metas are written there).
	 */
	void SetLedgerAppend (SCycleInput& Input) const
	{
		if (!Desc.bWriter || !Lifecycle.bRepairs || bProvidersPending || Roots.empty())
		{
			return;
		}
		Input.LedgerAppendRoot = Roots[0].Path;
		for (const MountId mount : Roots[0].Mounts)
		{
			const SMount* info = Desc.Mounts->Find(mount);
			if (info != nullptr && Desc.Rules->GetSafety(info->Name).bIdLedger)
			{
				Input.LedgerProvider = mount < Input.Providers.size() ? Input.Providers[mount] : nullptr;
				break;
			}
		}
	}

	// A writer exists for some root (they are made with the writable mounts, and only then).
	[[nodiscard]] bool HasWriterObject () const noexcept
	{
		return std::any_of(Roots.begin(), Roots.end(), [] (const SRoot& Root) { return Root.Writer != nullptr; });
	}

	// One writer per root with a writable mount, each with its mounts' providers known now.
	void MakeWriters ()
	{
		for (size_t root = 0u; root < Roots.size(); ++root)
		{
			SRoot& entry = Roots[root];
			const bool bWrites = std::any_of(
				entry.Mounts.begin(), entry.Mounts.end(),
				[&] (MountId Mount) { return Mount < RootOf.size() && RootOf[Mount] == root; });
			if (!bWrites)
			{
				continue;
			}
			SAssetWriterDesc desc;
			desc.Mounts = Desc.Mounts;
			desc.OwnerRoot = entry.Path;
			desc.bHoldsLock = Desc.bWriter;
			desc.bEndsWaits = &bEndsWaits;
			for (const MountId mount : entry.Mounts)
			{
				if (mount < Providers.size() && Providers[mount] != nullptr)
				{
					desc.Providers.emplace_back(mount, Providers[mount]);
				}
			}
			entry.Writer.reset();   // one writer of a root's journal at a time
			entry.Writer = std::make_unique<CAssetWriter>(std::move(desc));
		}
	}

	// By root, for a job that writes (SPlannedOp::Root).
	[[nodiscard]] WriterSet_D GetWriters () const
	{
		WriterSet_D set;
		for (const SRoot& root : Roots)
		{
			set.Writers.push_back(root.Writer.get());
			set.Left.push_back(root.Left != nullptr ? root.Left->Facts : nullptr);
		}
		return set;
	}

	// The mounts this process repairs, in mount order.
	[[nodiscard]] std::vector<MountId> GetWritableMounts () const
	{
		std::vector<MountId> mounts;
		for (size_t mount = 0u; mount < Writable.size(); ++mount)
		{
			if (Writable[mount] != 0u)
			{
				mounts.push_back(static_cast<MountId>(mount));
			}
		}
		return mounts;
	}

	// ---- The VCS hold ----

	// For the watcher; nullopt: it is not known yet, and none says so.
	[[nodiscard]] std::optional<bool> IsAnyRewritingTree () const
	{
		bool bKnown = true;
		for (size_t i = 0u; i < Providers.size(); ++i)
		{
			const std::optional<bool> rewriting =
				Settled[i] != 0u && Providers[i] != nullptr ? Providers[i]->PeekRewritingTree() : false;
			if (rewriting.value_or(false))
			{
				return true;
			}
			bKnown = bKnown && rewriting.has_value();
		}
		return bKnown ? std::optional(false) : std::nullopt;
	}

	// The provider of a mount this process repairs is busy (edit [56]: a repair waits for its own mount's VCS). Another
	// mount's never holds it: a read-only /Engine whose checkout is mid-rebase is no reason to leave a project's new file
	// without its meta. nullopt: it is not known yet (never where bWaitsForVcs). NotBefore: IVcsProvider::PeekBusy's.
	[[nodiscard]] std::optional<bool> IsAnyBusy (VcsMoment_T NotBefore = {}) const
	{
		bool bKnown = true;
		for (size_t i = 0u; i < Providers.size(); ++i)
		{
			if (i >= Writable.size() || Writable[i] == 0u || Settled[i] == 0u || Providers[i] == nullptr)
			{
				continue;
			}
			const std::optional<bool> busy = bWaitsForVcs ? Providers[i]->IsBusy() : Providers[i]->PeekBusy(NotBefore);
			if (busy.value_or(false))
			{
				return true;
			}
			bKnown = bKnown && busy.has_value();
		}
		return bKnown ? std::optional(false) : std::nullopt;
	}

	// The watcher holds back a burst, an overflow's rescan or a busy VCS's events (until VcsSettleMs after the last one):
	// the registry looks quiet then, but the tree it holds is not the final one.
	[[nodiscard]] bool IsWatcherHolding () const
	{
		return Desc.Watcher != nullptr && Desc.Watcher->IsEnabled() && Desc.Watcher->GetStats().bHolding;
	}

	// Pending providers and the watcher's hold hold everything; with WaitForVcs, so does a busy provider of a mount it
	// repairs, and VcsSettleMs after it. One of which it is not known holds too (bBusyUnknown), until the next call asks again.
	[[nodiscard]] bool ComputeHold (uint64 NowMs)
	{
		bBusyUnknown = false;
		if (bProvidersPending || IsWatcherHolding())
		{
			return true;
		}
		if (!Lifecycle.Settings.bWaitForVcs)
		{
			return false;
		}
		if (LastBusyPollMs == 0u || GetElapsedMs(NowMs, LastBusyPollMs) >= BusyPollMs || NowMs < LastBusyPollMs)
		{
			const std::optional<bool> busy = IsAnyBusy();
			bBusyUnknown = !busy.has_value();
			LastBusyPollMs = bBusyUnknown ? 0u : NowMs;
			bLastBusy = busy.value_or(true);
			if (busy.value_or(false))
			{
				LastBusyMs = NowMs;
			}
		}
		return bLastBusy || (LastBusyMs != 0u && GetElapsedMs(NowMs, LastBusyMs) < Lifecycle.Settings.VcsSettleMs);
	}

	// ---- Memory ----

	void StampEvents (uint64 NowMs)
	{
		if (PendingEvents.empty())
		{
			return;
		}
		for (const FString& path : PendingEvents)
		{
			Events.insert_or_assign(path, NowMs);
			// An event on a path ends a refusal there: the repair is proposed again. A folder's (its removal) ends every
			// refusal below it.
			const FStringView asset = GetAssetOf(path);
			std::set<uint64> ended;
			for (const SRefusedAction& refused : RefusedActions)
			{
				const SLifecycleAction& action = refused.Action;
				if (Concerns(action, path) || IsMountPathAtOrBelow(action.Path.View(), path.View())
					|| (!action.ToPath.IsEmpty() && IsMountPathAtOrBelow(action.ToPath.View(), path.View())))
				{
					ended.insert(refused.Group);
				}
			}
			EndRefusals(ended);
			std::erase_if(Refusals, [&] (const auto& Entry)
			{
				return Entry.first.View() == path.View() || Entry.first.View() == asset
					|| IsMountPathAtOrBelow(Entry.first.View(), path.View());
			});
		}
		PendingEvents.clear();
	}

	// A refused op's actions end together, with their VCS002s: one loser of a dedupe set proposed again alone would be
	// re-GUIDed with a map whose other new GUIDs no meta ever holds (the stand-ins of DerivedAutoGuids off).
	void EndRefusals (const std::set<uint64>& Groups)
	{
		if (Groups.empty())
		{
			return;
		}
		for (const SRefusedAction& refused : RefusedActions)
		{
			if (Groups.contains(refused.Group))
			{
				Refusals.erase(FString(GetAssetOf(refused.Action.Path)));
				Refusals.erase(refused.Action.Path);
			}
		}
		std::erase_if(RefusedActions, [&] (const SRefusedAction& Refused) { return Groups.contains(Refused.Group); });
		Places.reset();
	}

	// The GUID of a settled pair at Path (its source or its meta: a Paired source whose meta is spelled exactly), else
	// invalid. Such a path's arrival time decides nothing unless the GUID is a duplicate's.
	[[nodiscard]] static SGuid GetSettledGuid (const CRegistryView& View, FStringView Path, bool& bOutSource)
	{
		bOutSource = false;
		std::optional<SStoredFile> file = FindStoredFile(View, Path);
		if (!file.has_value())
		{
			return {};
		}
		if (file->Class == EFileClass::Meta)
		{
			const std::optional<FStringView> source = GetMetaSource(Path);
			file = source.has_value() ? FindStoredFile(View, *source) : std::nullopt;
			if (!file.has_value())
			{
				return {};
			}
		}
		else
		{
			bOutSource = true;
			if (!View.FindFileExact(GetMetaPath(Path)).has_value())
			{
				return {};
			}
		}
		return GetsMeta(file->Class) && file->MetaState == EMetaState::Paired ? file->Guid : SGuid {};
	}

	// An initial pass's paths, as events: a settled pair gains nothing from an arrival time, and tracking one for every
	// file would make each run of the first seconds gather the whole tree. A file without a meta keeps its creation delay,
	// a meta spelled in another case its grace, and the members of a duplicate group the pass holds their batch's delay.
	void AddInitialEvents (std::span<const FString> Dirty)
	{
		const CRegistryView& view = Desc.Host->GetLiveView();
		std::vector<std::pair<const FString*, SGuid>> settled;
		std::map<SGuid, FStringSet> sources;   // a pass lists a path once per delta that touched it
		for (const FString& path : Dirty)
		{
			bool bSource = false;
			const SGuid guid = GetSettledGuid(view, path, bSource);
			if (!guid.IsValid())
			{
				PendingEvents.push_back(path);
				continue;
			}
			settled.emplace_back(&path, guid);
			if (bSource)
			{
				sources[guid].insert(path);
			}
		}
		for (const auto& [path, guid] : settled)
		{
			if (sources[guid].size() >= 2u)
			{
				PendingEvents.push_back(*path);
			}
		}
	}

	void PruneEvents (uint64 NowMs)
	{
		const SAssetEditorSettings& times = Lifecycle.Settings;
		const uint64 keep =
			uint64(std::max({ times.MetaCreationDelayMs, times.RemoveGraceMs, times.OrphanPairWindowMs })) + 1000u;
		std::erase_if(Events, [&] (const auto& Entry) { return GetElapsedMs(NowMs, Entry.second) > keep; });
	}

	[[nodiscard]] std::vector<MountId> GetAllMounts () const
	{
		std::vector<MountId> mounts;
		for (const SMount& mount : Desc.Mounts->GetMounts())
		{
			mounts.push_back(mount.Id);
		}
		return mounts;
	}

	[[nodiscard]] std::shared_ptr<SCycleInput> MakeInput (uint64 NowMs, bool bCommand, bool bHold, bool bPlan)
	{
		auto input = std::make_shared<SCycleInput>();
		input->View = Desc.Host->AcquireView();
		input->Mounts = Desc.Mounts;
		input->Rules = Desc.Rules;
		input->Lifecycle = &Lifecycle;
		input->Caches = Caches;
		input->Providers = Providers;
		for (size_t i = 0u; i < Settled.size(); ++i)
		{
			if (Settled[i] == 0u)
			{
				input->Providers[i] = nullptr;
			}
		}
		input->Writable = Writable;
		input->RunMounts = GetAllMounts();
		for (const SMount& mount : Desc.Mounts->GetMounts())
		{
			auto root = std::find_if(
				input->LedgerRoots.begin(), input->LedgerRoots.end(),
				[&] (const SCycleInput::SLedgerRoot& Root) { return Root.Path == mount.OwnerRoot; });
			if (root == input->LedgerRoots.end())
			{
				input->LedgerRoots.push_back(SCycleInput::SLedgerRoot {
					mount.OwnerRoot, mount.GetRootMountPath(), mount.Id == EngineMountId, {}
				});
				root = input->LedgerRoots.end() - 1;
			}
			if (Desc.Rules->GetSafety(mount.Name).bIdLedger)
			{
				root->Mounts.push_back(mount.Id);
			}
		}
		std::erase_if(input->LedgerRoots, [] (const SCycleInput::SLedgerRoot& Root) { return Root.Mounts.empty(); });
		input->Events = Events;
		for (const auto& [subject, problem] : Refusals)
		{
			input->MemoryProblems.push_back(problem);
		}
		// Of a file that is gone it goes with it: nothing else takes it back.
		const CRegistryView& live = Desc.Host->GetLiveView();
		std::erase_if(Untracked, [&] (const auto& Entry) { return !live.FindFileExact(Entry.first).has_value(); });
		for (const auto& [subject, problem] : Untracked)
		{
			input->MemoryProblems.push_back(problem);
		}
		input->CrLfMetas = CrLfMetas;
		for (const SRefusedAction& refused : RefusedActions)
		{
			input->Refused.insert(MakeActionKey(refused.Action));
		}
		if (bPlan)
		{
			for (const SRoot& root : Roots)
			{
				input->Writers.push_back(root.Writer.get());
			}
		}
		input->RootOf = RootOf;
		input->OwnerMounts = OwnerMounts;
		input->NowMs = NowMs;
		input->bCommand = bCommand;
		input->bHold = bHold;
		input->bCheckAllCrLf = !bCheckedAllCrLf;
		return input;
	}

	// ---- Results, on the owner thread ----

	// RunMounts and Paths: the scope the run covered, whose fix-its it replaces (empty Paths: the whole of each run mount).
	void ApplyCycle (SCycleOutput& Output, std::span<const MountId> RunMounts, std::span<const FString> Paths)
	{
		bCheckedAllCrLf = true;
		for (const auto& [path, bCrLf] : Output.CrLfChecked)
		{
			if (bCrLf)
			{
				CrLfMetas.insert(path);
			}
			else
			{
				CrLfMetas.erase(path);
			}
		}
		const CRegistryView& live = Desc.Host->GetLiveView();
		std::erase_if(CrLfMetas, [&] (const FString& Path) { return !live.FindFileExact(Path).has_value(); });

		if (!Output.Delta.IsEmpty())
		{
			Desc.Host->CommitNow(std::move(Output.Delta));
		}
		std::erase_if(FixIts, [&] (const SLifecycleAction& Action)
		{
			FStringView mountName;
			FStringView relative;
			const SMount* mount =
				SplitMountPath(Action.Path, mountName, relative) ? Desc.Mounts->Find(mountName) : nullptr;
			return mount != nullptr && std::find(RunMounts.begin(), RunMounts.end(), mount->Id) != RunMounts.end()
				&& IsInScope(Action.Path, Paths);
		});
		for (SLifecycleAction& fixIt : Output.FixIts)
		{
			FixIts.push_back(std::move(fixIt));
		}
		Places.reset();
		WakeAtMs = Output.WakeAtMs;
		PlanAgainAtMs = ~0ull;
		if (Output.PlanAgain.empty())
		{
			PlanAgainIntervalMs = kPlanAgainMs;
		}
		else
		{
			if (bPlansAgain && Output.PlanAgain == PlannedAgain)
			{
				PlanAgainIntervalMs = std::min(PlanAgainIntervalMs * 2u, kPlanAgainMaxMs);
			}
			PlanAgainAtMs = LastNowMs + PlanAgainIntervalMs;
			WakeAtMs = std::min(WakeAtMs, PlanAgainAtMs);
		}
		PlannedAgain = std::move(Output.PlanAgain);
		bPlansAgain = false;
		bLastHeldPending = Output.bHeld && Output.bPending;
		for (const SDiagnostic& problem : Output.PlanProblems)
		{
			log::Info(log::Assets, "repair not planned: {}: {}", problem.Subject, problem.Message);
		}
		++Runs;
		++Changes;   // the fix-its were replaced, though the delta may be empty
	}

	// Each op's outcome: counted, a refusal kept as a proposal (with its VCS002), VCS003 kept for its source. A stale op
	// (the disk moved on since its plan) is neither: nothing is remembered of it, and the run that follows (bDirty, after
	// the rescan of its files) plans from what is there now.
	void ApplyOps (SOpsOutput& Output, uint32& OutApplied, uint32& OutRefused)
	{
		OutApplied = 0u;
		OutRefused = 0u;
		for (SOpResult& result : Output.Results)
		{
			const uint32 count = static_cast<uint32>(result.Actions.size());
			if (result.Result.Vcs.Error == EVcsError::None)
			{
				OutApplied += count;
				continue;
			}
			if (result.Result.Report.bStale)
			{
				log::Info(log::Assets, "repair planned again: {}", result.Result.Vcs.Message);
				continue;
			}
			OutRefused += count;
			// Every action of the op is refused, so each one's asset shows the refusal (and GetFixIts finds each): the op's
			// problem names its first asset only.
			const SDiagnostic* first = nullptr;
			for (const SDiagnostic& problem : result.Result.Problems)
			{
				first = first == nullptr && !problem.Subject.IsEmpty() && problem.Severity == ESeverity::Error
					? &problem
					: first;
			}
			if (first != nullptr)
			{
				for (const SLifecycleAction& action : result.Actions)
				{
					const FStringView asset = GetAssetOf(action.Path);
					if (asset == first->Subject.View() || Refusals.contains(FString(asset)))
					{
						continue;
					}
					SDiagnostic together = *first;
					together.Subject = FString(asset);
					together.File.Clear();
					FStringView mountName;
					FStringView relative;
					if (const SMount* mount =
						SplitMountPath(asset, mountName, relative) ? Desc.Mounts->Find(mountName) : nullptr;
						mount != nullptr)
					{
						together.File = mount->GetSourceFile(relative);
					}
					together.Message += FString::Format(" (refused together with '{}')", first->Subject);
					Refusals.insert_or_assign(together.Subject, std::move(together));
				}
			}
			const uint64 group = ++LastRefusedGroup;
			const bool bWaits = !result.Result.Report.WhyUnfinished.IsEmpty();
			for (SLifecycleAction& action : result.Actions)
			{
				RefusedActions.push_back(SRefusedAction { std::move(action), group, bWaits });
			}
			Places.reset();
			for (SDiagnostic& problem : result.Result.Problems)
			{
				if (!problem.Subject.IsEmpty())
				{
					Refusals.insert_or_assign(problem.Subject, std::move(problem));
				}
			}
		}
		for (SDiagnostic& problem : Output.Untracked)
		{
			if (!OnWritten)   // the table came while the job ran
			{
				Untracked.insert_or_assign(problem.Subject, std::move(problem));
			}
		}
		if (OnWritten && !Output.Set.Touched.IsEmpty())
		{
			OnWritten();
		}
		Desc.Host->CountRepairs(OutApplied, OutRefused);
		LastBusyPollMs = Output.StoppedByVcs.empty() ? LastBusyPollMs : 0u;
		bDirty = true;
		++Changes;
	}

	[[nodiscard]] Announced_D Announce (std::span<const SPlannedOp> Ops) const
	{
		Announced_D announced;
		for (const SPlannedOp& planned : Ops)
		{
			announced.Add(planned.Op, *Desc.Mounts, false);
		}
		return announced;
	}

	// Twice for each job that writes: before it starts, for as long as its longest copy may take, and when it has ended, for
	// as long as the watcher needs to tell of it. The second replaces the first, so an op that did not run hides nothing.
	// With them goes what an op of this process has left undone, since every job first finishes what stands in the journal: a
	// retry, the next op, a repair.
	void ExpectWrites (const Announced_D& Announced, double Seconds) const
	{
		if (Desc.Watcher == nullptr || !Desc.Watcher->IsEnabled())
		{
			return;
		}
		const uint64 deadline = platform::MakeDeadline(Seconds);
		const auto expect = [&] (const Announced_D& Job)
		{
			for (const ExpectedWrite_D& write : Job.Writes)
			{
				Desc.Watcher->ExpectWrite(write.Path, write.Hash, write.Size, deadline);
			}
			Desc.Watcher->ExpectPaths(Job.Paths, deadline);
		};
		for (const SRoot& root : Roots)
		{
			if (root.Left != nullptr)
			{
				expect(root.Left->Announced);
			}
		}
		expect(Announced);
	}

	// ---- Jobs ----

	// Live: a run on a worker; its result is applied when it arrives, if the tree is still the one it read.
	void StartCycle (std::shared_ptr<SCycleInput> Input)
	{
		bDirty = false;
		bWorking = true;
		auto output = std::make_shared<SCycleOutput>();
		Desc.Pool->Submit(
			jobs::EWorkPriority::Normal, jobs::NoCancelGroup, [Input, output] () { *output = CCycle(*Input).Run(); },
			[this, output] ()
		{
			bWorking = false;
			if (output->LedgerAppended != 0u)
			{
				log::Info(
					log::Assets, "{} entr{} appended to {}", output->LedgerAppended,
					output->LedgerAppended == 1u ? "y" : "ies",
					unicode::ToDisplayText(FString::FromPath(output->LedgerPath)));
			}
			if (bStopping)
			{
				ForgetKeptAtExit();
				return;
			}
			if (!Desc.Host->IsQuiet() || Desc.Host->GetLiveView().GetRevision() != output->Revision)
			{
				bDirty = true;   // the tree moved while it ran: run again on the final one
				return;
			}
			ApplyCycle(*output, output->RunMounts, {});
			if (!output->Ops.empty() && !output->bHeld)
			{
				OpsPlannedAt = VcsMoment_T::clock::now();
				StartOps(std::move(output->Ops));
			}
		});
	}

	void StartOps (std::vector<SPlannedOp>&& Ops)
	{
		if (Ops.empty() || bStopping)
		{
			return;
		}
		MaybeRebuildWriter();   // ops are plain data: they run through the providers known now
		if (!HasWriterObject())
		{
			return;
		}
		// Asked once more right before the writes start (edit [30]): the proposals wait, and are made again once it ends. What
		// was seen for the plan does not answer that: a merge that stopped at a conflict may have come since.
		const std::optional<bool> busy = Lifecycle.Settings.bWaitForVcs ? IsAnyBusy(OpsPlannedAt) : false;
		const bool bBusy = busy.value_or(false);
		if (bBusy || IsWatcherHolding())
		{
			LastBusyMs = bBusy ? LastNowMs : LastBusyMs;
			bLastHeldPending = true;
			bDirty = true;
			return;
		}
		if (!busy.has_value())
		{
			OpsToStart = std::move(Ops);   // for the next tick: a run that planned them again would end here as this one does
			return;
		}
		Announced_D announced = Announce(Ops);
		ExpectWrites(announced, kWriteDeadlineSeconds);
		bWorking = true;
		auto output = std::make_shared<SOpsOutput>();
		auto ops = std::make_shared<std::vector<SPlannedOp>>(std::move(Ops));
		Desc.Pool->Submit(
			jobs::EWorkPriority::Normal, jobs::NoCancelGroup,
			[ops, output, writers = GetWriters(), bAsk = !OnWritten] ()
		{
			*output = RunOps(writers, std::move(*ops), bAsk);
		}, [this, output, announced = std::move(announced)] ()
		{
			bWorking = false;
			ExpectWrites(announced, kWrittenDeadlineSeconds);
			ForgetKeptAtExit();
			uint32 applied = 0u;
			uint32 refused = 0u;
			ApplyOps(*output, applied, refused);
			TakeWriterSetResult(output->Set);
			MaybeRebuildWriter();
		});
	}

	// Blocking forms, for RunNow: the same jobs, waited for through the registry's pump loop.
	[[nodiscard]] SCycleOutput RunCycleNow (std::shared_ptr<SCycleInput> Input)
	{
		auto output = std::make_shared<SCycleOutput>();
		bool bDone = false;
		bWorking = true;
		Desc.Pool->Submit(
			jobs::EWorkPriority::High, jobs::NoCancelGroup, [Input, output] () { *output = CCycle(*Input).Run(); },
			[&bDone] () { bDone = true; });
		(void)Desc.Host->WaitUntil([&bDone] { return bDone; }, -1.0);
		bWorking = false;
		return std::move(*output);
	}

	[[nodiscard]] SOpsOutput RunOpsNow (std::vector<SPlannedOp>&& Ops)
	{
		MaybeRebuildWriter();
		const Announced_D announced = Announce(Ops);
		ExpectWrites(announced, kWriteDeadlineSeconds);
		auto output = std::make_shared<SOpsOutput>();
		auto ops = std::make_shared<std::vector<SPlannedOp>>(std::move(Ops));
		bool bDone = false;
		bWorking = true;
		Desc.Pool->Submit(
			jobs::EWorkPriority::High, jobs::NoCancelGroup, [ops, output, writers = GetWriters(), bAsk = !OnWritten] ()
		{
			*output = RunOps(writers, std::move(*ops), bAsk);
		}, [&bDone] () { bDone = true; });
		(void)Desc.Host->WaitUntil([&bDone] { return bDone; }, -1.0);
		bWorking = false;
		ExpectWrites(announced, kWrittenDeadlineSeconds);
		TakeWriterSetResult(output->Set, false);   // the caller scans at once
		return std::move(*output);
	}

	void MaybeRebuildWriter ()
	{
		if (bRebuildWriter && !bWorking)
		{
			bRebuildWriter = false;
			MakeWriters();
		}
	}

	// ---- The queue of operations ----

	enum class QueuedKind_E : uint8
	{
		Op,
		Retry,
		Abandon
	};


	struct QueuedOp_T
	{
		QueuedKind_E Kind = QueuedKind_E::Op;
		AssetOpRequest_D Request;
		SGuid Unfinished;           // Retry and Abandon: the op that is meant
		Announced_D Announced;      // Op: what its last run changes
		AssetOpOutcome_D Outcome;   // grows with each run
		uint8 Root = NoRoot;
		bool bDropped = false;                   // DropOps while its op was being made
		std::shared_ptr<const LeftOp_D> Facts;   // Unfinished: what its end needs
	};


	[[nodiscard]] uint64 Queue (QueuedKind_E Kind, AssetOpRequest_D&& Request, const SGuid& Unfinished = {})
	{
		if (bStopping)
		{
			return 0u;
		}
		auto op = std::make_shared<QueuedOp_T>();
		op->Kind = Kind;
		op->Request = std::move(Request);
		op->Unfinished = Unfinished;
		op->Outcome.Ticket = ++LastOpTicket;
		op->Root = op->Request.Mount < RootOf.size() ? RootOf[op->Request.Mount] : NoRoot;
		const auto place = op->Request.bNext ? Queued.begin() : Queued.end();
		Queued.insert(place, op);
		return LastOpTicket;
	}

	void PumpOps ()
	{
		while (!bStopping && !bWorking && !bInCommand && (ActiveOp != nullptr || !Queued.empty()))
		{
			if (ActiveOp == nullptr)
			{
				ActiveOp = std::move(Queued.front());
				Queued.pop_front();
			}
			if (ActiveOp->Root == NoRoot || Roots[ActiveOp->Root].Writer == nullptr)
			{
				ActiveOp->Outcome.Problems = {
					MakeOpProblem(ESeverity::Error, GetNoWriterReason(ActiveOp->Request.Mount))
				};
				EndActiveOp(AssetOpState_E::Refused);
				continue;
			}
			MaybeRebuildWriter();   // a provider settled while a job ran
			if (!bInitialComplete || bProvidersPending)
			{
				return;
			}
			if (ActiveOp->Kind != QueuedKind_E::Op)
			{
				std::optional<FString> refusal = FString();
				if (ActiveOp->Kind == QueuedKind_E::Retry)
				{
					refusal = GetRewriteRefusal(Roots[ActiveOp->Root].Mounts, ActiveOp->Outcome.HeldMount);
				}
				if (!refusal.has_value())
				{
					return;
				}
				if (!refusal->IsEmpty())
				{
					ActiveOp->Outcome.Problems = { MakeOpProblem(ESeverity::Error, std::move(*refusal)) };
					EndActiveOp(AssetOpState_E::Refused);
					continue;
				}
				StartQueuedRun();
				return;
			}
			if (MadeWrites.has_value())
			{
				StartMadeOp();
				return;
			}
			if (HasRegistryCaughtUp())
			{
				Awaited.clear();   // if it was only too busy to say so, the op's preconditions decide
			}
			else if (platform::ReadTimestamp() < NextCommitPoll)
			{
				return;
			}
			StartMake();
			return;
		}
	}

	[[nodiscard]] bool HasRegistryCaughtUp () const
	{
		return Awaited.empty() || Desc.Host->IsQuiet() || platform::ReadTimestamp() >= AwaitedDeadline;
	}

	[[nodiscard]] const FString& GetReadOnlyReason (MountId Mount) const noexcept
	{
		return Mount == EngineMountId && !Lifecycle.WhyEngineReadOnly.IsEmpty()
			? Lifecycle.WhyEngineReadOnly
			: Lifecycle.WhyReadOnly;
	}

	[[nodiscard]] FString GetNoWriterReason (MountId Mount) const
	{
		const SMount* mount = Desc.Mounts->Find(Mount);
		const FString path = mount != nullptr ? mount->GetRootMountPath() : FString("this place");
		if (const FString& why = GetReadOnlyReason(Mount); !why.IsEmpty())
		{
			return FString::Format("{} is read-only: {}", path, why);
		}
		return Lifecycle.Owner.IsEmpty() || Mount >= OwnerMounts.size() || OwnerMounts[Mount] == 0u
			? FString::Format("this process does not write {}", path)
			: FString::Format("{} owns {}: this process does not write there", Lifecycle.Owner, path);
	}

	void StartMake ()
	{
		bWorking = true;
		bMaking = true;
		auto made = std::make_shared<MadeOp_D>();
		Desc.Pool->Submit(
			jobs::EWorkPriority::High, jobs::NoCancelGroup,
			[op = ActiveOp, made, view = Desc.Host->AcquireView(), writer = Roots[ActiveOp->Root].Writer.get(),
				awaited = Awaited] ()
			{
				*made = MakeQueuedOp(*writer, *view, op->Request, awaited);
			}, [this, made] ()
		{
			bWorking = false;
			bMaking = false;
			OnMade(*made);
		});
	}

	void OnMade (MadeOp_D& Made)
	{
		if (bStopping || ActiveOp->bDropped)
		{
			ActiveOp.reset();
			ForgetKeptAtExit();
			return;
		}
		if (!Made.bCommitted)
		{
			NextCommitPoll = platform::MakeDeadline(kCommitPollSeconds);
			return;
		}
		Awaited.clear();
		AssetOpOutcome_D& outcome = ActiveOp->Outcome;
		outcome.Op = std::move(Made.Op);
		outcome.Report = SAssetWriteReport();
		outcome.Problems = std::move(Made.Problems);
		if (!Made.bMade)
		{
			outcome.bIsOver = Made.bIsOver;
			EndActiveOp(AssetOpState_E::Refused);
			return;
		}
		if (outcome.Op.Steps.empty())
		{
			EndActiveOp(AssetOpState_E::Applied);
			return;
		}
		MadeWrites = std::move(Made.Announced);
		StartMadeOp();
	}

	// The op that is made, as soon as it is known whether its VCS rewrites the tree: until then the queue comes back here.
	void StartMadeOp ()
	{
		AssetOpOutcome_D& outcome = ActiveOp->Outcome;
		std::optional<FString> refusal = GetRewriteRefusal(GetWrittenMounts(outcome.Op), outcome.HeldMount);
		if (!refusal.has_value())
		{
			return;
		}
		Announced_D writes = std::move(*std::exchange(MadeWrites, std::nullopt));
		if (!refusal->IsEmpty())
		{
			outcome.Problems = { MakeOpProblem(ESeverity::Error, std::move(*refusal)) };
			EndActiveOp(AssetOpState_E::Refused);
			return;
		}
		const std::shared_ptr<QueuedOp_T> op = ActiveOp;
		if (op->Request.OnStart && !op->Request.OnStart(outcome.Op, outcome.Problems))
		{
			if (ActiveOp == op)
			{
				EndActiveOp(AssetOpState_E::Refused);
			}
			return;
		}
		op->Announced = std::move(writes);
		StartQueuedRun();
	}

	// The op that was made, or a retry or an abandoning.
	void StartQueuedRun ()
	{
		ExpectWrites(ActiveOp->Announced, kWriteDeadlineSeconds);
		bWorking = true;
		bRunning = true;
		auto run = std::make_shared<QueuedRun_D>();
		Desc.Pool->Submit(
			jobs::EWorkPriority::High, jobs::NoCancelGroup, [op = ActiveOp, run, writers = GetWriters()] ()
		{
			switch (op->Kind)
			{
				case QueuedKind_E::Op:
					*run = RunQueuedOp(
						writers, op->Root, op->Outcome.Ticket, SAssetOp(op->Outcome.Op), op->Request.bKeepForUndo);
					break;
				case QueuedKind_E::Retry: *run = RetryUnfinished(writers, op->Root, op->Unfinished); break;
				case QueuedKind_E::Abandon: *run = AbandonUnfinished(writers, op->Root, op->Unfinished); break;
			}
		}, [this, run, op = ActiveOp] ()
		{
			bWorking = false;
			bRunning = false;
			ExpectWrites(op->Announced, kWrittenDeadlineSeconds);
			OnRun(*run);
		});
	}

	void OnRun (QueuedRun_D& Run)
	{
		TakeWriterSetResult(Run.Set);   // an earlier op that this run finished is told of first
		if (bEndsWaits)
		{
			LogBinned(Run.Op.Op, Run.Op.Report);
		}
		if (bStopping)
		{
			ActiveOp.reset();
			ForgetKeptAtExit();
			return;
		}
		++Changes;
		SRoot& root = Roots[ActiveOp->Root];
		AssetOpOutcome_D& outcome = ActiveOp->Outcome;
		if (ActiveOp->Kind == QueuedKind_E::Abandon && Run.State == AssetOpState_E::Abandoned && root.Left != nullptr)
		{
			const std::shared_ptr<QueuedOp_T> left = std::exchange(root.Left, nullptr);
			left->Outcome.Op = Run.Op.Op;
			left->Outcome.Report = Run.Op.Report;
			left->Outcome.Problems = Run.Problems;
			Tell(*left, AssetOpState_E::Abandoned);
		}
		outcome.Op = std::move(Run.Op.Op);
		outcome.Report = std::move(Run.Op.Report);
		outcome.Problems = std::move(Run.Problems);
		AddInverse(outcome, Run.Op.Inverse, Run.Op.WhyNoInverse);
		if (ActiveOp->Kind == QueuedKind_E::Op)
		{
			if (Run.bAgain)
			{
				return;   // planned again with the next pump, and not counted: nobody but this queue was in its way
			}
			if (Run.State == AssetOpState_E::NotApplied && ActiveOp->Request.Make
				&& outcome.Replans < ActiveOp->Request.MaxReplans)
			{
				outcome.State = Run.State;
				const std::shared_ptr<QueuedOp_T> op = ActiveOp;   // whoever is asked may drop it
				const bool bWrote = outcome.Report.bChangedDisk;
				const bool bAgain = !bWrote || !op->Request.OnPart || op->Request.OnPart(outcome);
				if (bAgain || ActiveOp != op)
				{
					++outcome.Replans;
					return;
				}
			}
			if (Run.State == AssetOpState_E::Unfinished)
			{
				ActiveOp->Facts = std::make_shared<const LeftOp_D>(LeftOp_D {
					outcome.Ticket, outcome.Op, outcome.Report, ActiveOp->Request.bKeepForUndo
				});
				root.Left = ActiveOp;
				if (root.Unfinished.has_value())
				{
					root.Unfinished->Ticket = outcome.Ticket;
				}
			}
		}
		EndActiveOp(Run.State);
	}

	static void AddInverse (AssetOpOutcome_D& Outcome, std::optional<SAssetOp>& Inverse, FString& Why)
	{
		if (Inverse.has_value())
		{
			Outcome.Inverses.insert(Outcome.Inverses.begin(), std::move(*Inverse));   // the last run is taken back first
		}
		else if (!Why.IsEmpty())
		{
			Outcome.WhyNoInverse = std::move(Why);
		}
	}

	// MountPath as a diagnostic's File names it.
	[[nodiscard]] FString GetSourceFile (FStringView MountPath) const
	{
		FStringView mountName;
		FStringView relative;
		const SMount* mount = SplitMountPath(MountPath, mountName, relative) ? Desc.Mounts->Find(mountName) : nullptr;
		return mount != nullptr ? mount->GetSourceFile(relative) : FString();
	}

	// What an op that wrote something left as somebody else had made it, and what of its files is only in an undo folder: each
	// file with its reason, but not once more where a problem says it already.
	void AddLeftFiles (AssetOpOutcome_D& Outcome) const
	{
		for (const auto& [file, why] : ListLeft(Outcome.Report))
		{
			if (std::any_of(
				Outcome.Problems.begin(), Outcome.Problems.end(),
				[&why = why] (const SDiagnostic& Problem) { return Problem.Message.Contains(why); }))
			{
				continue;
			}
			SDiagnostic problem = MakeOpProblem(ESeverity::Warning, why, GetMetaSource(file).value_or(file.View()));
			problem.File = GetSourceFile(file);
			Outcome.Problems.push_back(std::move(problem));
		}
	}

	// The files are right and stay, but the person has to add them: said once, and not where RunAssetOp said it.
	void AddRefusedAdd (AssetOpOutcome_D& Outcome) const
	{
		if (!Outcome.Report.NotAdded.empty()
			&& std::none_of(
				Outcome.Problems.begin(), Outcome.Problems.end(),
				[] (const SDiagnostic& Problem) { return Problem.Code == Vcs003; }))
		{
			Outcome.Problems.push_back(MakeNotAddedProblem(*Desc.Mounts, Outcome.Op.Verb, Outcome.Report));
		}
	}

	void Tell (QueuedOp_T& Op, AssetOpState_E State) const
	{
		if (State != AssetOpState_E::Unfinished)
		{
			AddRefusedAdd(Op.Outcome);
		}
		const SAssetWriteReport& report = Op.Outcome.Report;
		if (State == AssetOpState_E::Applied || (State == AssetOpState_E::NotApplied && report.bChangedDisk)
			|| (State != AssetOpState_E::Unfinished && !(report.Kept.empty() && report.LoneMetas.empty())))
		{
			AddLeftFiles(Op.Outcome);
		}
		Op.Outcome.State = State;
		if (Op.Request.OnDone)
		{
			Op.Request.OnDone(Op.Outcome);
		}
	}

	// Last in its caller: OnDone may submit.
	void EndActiveOp (AssetOpState_E State)
	{
		const std::shared_ptr<QueuedOp_T> op = std::exchange(ActiveOp, nullptr);
		++Changes;
		Tell(*op, State);
	}

	// An op that was unfinished is over, and nothing on the disk says so to the repairs that it held up: they are proposed
	// again. Where another one still waits, they are refused again.
	void EndRefusalsOfWaiting ()
	{
		std::set<uint64> ended;
		for (const SRefusedAction& refused : RefusedActions)
		{
			if (refused.bWaits)
			{
				ended.insert(refused.Group);
			}
		}
		bDirty = bDirty || !ended.empty();
		EndRefusals(ended);
	}

	// What a job that writes tells beside its own op: the ops of earlier jobs that it finished, what is unfinished now, and
	// the files that the registry has to read again.
	void TakeWriterSetResult (WriterSetResult_D& Result, bool bRescan = true)
	{
		for (size_t index = 0u; index < Roots.size() && index < Result.Unfinished.size(); ++index)
		{
			SRoot& root = Roots[index];
			std::optional<Unfinished_D>& now = Result.Unfinished[index];
			if (!now.has_value())
			{
				if (root.Unfinished.has_value())
				{
					++Changes;
					root.Unfinished.reset();
					EndRefusalsOfWaiting();
				}
				continue;
			}
			UnfinishedOp_D line = MakeUnfinishedLine(index, *now);
			if (now->Why.IsEmpty() && root.Unfinished.has_value() && root.Unfinished->Id == now->Id)
			{
				line.Why = root.Unfinished->Why;
			}
			if (root.Unfinished != line)
			{
				++Changes;
				root.Unfinished = std::move(line);
			}
		}
		for (const EndedOp_D& ended : Result.Ended)
		{
			if (bEndsWaits)
			{
				LogBinned(ended.Op, ended.Report);
			}
		}
		if (bStopping)
		{
			return;
		}
		if (bRescan && !Result.Touched.IsEmpty())
		{
			Desc.Host->RequestRescan(Result.Touched);
			for (const std::vector<FString>* list : { &Result.Touched.Came, &Result.Touched.Left })
			{
				Awaited.insert(Awaited.end(), list->begin(), list->end());
			}
			std::sort(
				Awaited.begin(), Awaited.end(),
				[] (const FString& A, const FString& B) { return A.View() < B.View(); });
			Awaited.erase(std::unique(Awaited.begin(), Awaited.end()), Awaited.end());
			AwaitedDeadline = platform::MakeDeadline(kMaxCommitWaitSeconds);
			NextCommitPoll = 0u;
		}
		for (EndedOp_D& ended : Result.Ended)
		{
			for (SRoot& root : Roots)
			{
				if (root.Left == nullptr || root.Left->Outcome.Ticket != ended.Ticket)
				{
					continue;
				}
				const std::shared_ptr<QueuedOp_T> left = std::exchange(root.Left, nullptr);
				left->Outcome.Op = std::move(ended.Op);
				left->Outcome.Report = std::move(ended.Report);
				left->Outcome.Problems.clear();
				AddInverse(left->Outcome, ended.Inverse, ended.WhyNoInverse);
				Tell(*left, AssetOpState_E::Applied);
			}
		}
	}

	[[nodiscard]] UnfinishedOp_D MakeUnfinishedLine (size_t Root, const Unfinished_D& Op) const
	{
		const SRoot& root = Roots[Root];
		UnfinishedOp_D line;
		line.Mount = !root.Mounts.empty() ? root.Mounts.front() : InvalidMountId;
		const SMount* mount = Desc.Mounts->Find(line.Mount);
		line.Root = mount != nullptr ? mount->GetRootMountPath() : FString();
		line.Id = Op.Id;
		line.Verb = Op.Verb;
		line.Why = Op.Why;
		line.Ticket = root.Left != nullptr && root.Left->Outcome.Op.Id == Op.Id ? root.Left->Outcome.Ticket : 0u;
		return line;
	}

	// Empty: nothing is in the way. nullopt: it is not known yet (never where bWaitsForVcs).
	[[nodiscard]] std::optional<FString> GetRewriteRefusal (MountId Mount) const
	{
		const IVcsProvider* provider = Mount < Providers.size() && Settled[Mount] != 0u ? Providers[Mount] : nullptr;
		if (provider == nullptr)
		{
			return FString();
		}
		const std::optional<bool> rewriting =
			bWaitsForVcs ? provider->IsRewritingTree() : provider->PeekRewritingTree();
		if (!rewriting.has_value())
		{
			return std::nullopt;
		}
		return *rewriting
			? FString::Format("{} is changing the files right now: try again when it is done", provider->GetName())
			: FString();
	}

	// Of any of Mounts, which is OutMount then.
	template <typename TMounts>
	[[nodiscard]] std::optional<FString> GetRewriteRefusal (const TMounts& Mounts, MountId& OutMount) const
	{
		std::optional<FString> refusal = FString();
		for (const MountId mount : Mounts)
		{
			std::optional<FString> one = GetRewriteRefusal(mount);
			if (one.has_value() && !one->IsEmpty())
			{
				OutMount = mount;
				return one;
			}
			if (!one.has_value())
			{
				refusal.reset();
			}
		}
		return refusal;
	}

	// Another mount's VCS does not hold the op.
	[[nodiscard]] std::set<MountId> GetWrittenMounts (const SAssetOp& Op) const
	{
		std::set<MountId> mounts;
		for (const SAssetOpStep& step : Op.Steps)
		{
			for (const FString& path : { step.Kind != EAssetOpStep::CopyFile ? step.Path : FString(), step.ToPath })
			{
				FStringView mountName;
				FStringView relative;
				const SMount* mount =
					SplitMountPath(path, mountName, relative) ? Desc.Mounts->Find(mountName) : nullptr;
				if (mount != nullptr)
				{
					mounts.insert(mount->Id);
				}
			}
		}
		return mounts;
	}

	// The files kept for undos, of each root this process writes. Not where the journal cannot be read: whose files the
	// unfinished op there needs, nobody knows. Returns a row for each folder that stays.
	std::vector<SDiagnostic> ForgetKept () const
	{
		std::vector<SDiagnostic> stay;
		for (const SRoot& root : Roots)
		{
			FString error;
			const std::optional<SOpJournalEntry> unfinished =
				root.Writer != nullptr ? root.Writer->GetUnfinished(&error) : std::nullopt;
			if (root.Writer != nullptr && error.IsEmpty())
			{
				for (const KeptFolder_D& folder : EmptyUndoFolders(root.Path, unfinished))
				{
					stay.push_back(MakeKeptFolderProblem(folder, root.Path, *Desc.Mounts));
				}
			}
		}
		return stay;
	}

	void ForgetKeptAtExit ()
	{
		if (bStopping && !bWorking)
		{
			ForgetKept();
		}
	}

	void DropOps ()
	{
		Queued.clear();
		if (ActiveOp != nullptr && bMaking)
		{
			ActiveOp->bDropped = true;   // a worker reads it: gone when its job ends
		}
		else if (!bRunning)
		{
			ActiveOp.reset();
			MadeWrites.reset();
		}
	}

	[[nodiscard]] bool IsDue (uint64 NowMs)
	{
		if ((ActiveOp != nullptr || !Queued.empty()) && bInitialComplete && !bProvidersPending)
		{
			return true;
		}
		if (bDirty || !PendingEvents.empty() || !OpsToStart.empty() || (WakeAtMs != ~0ull && NowMs >= WakeAtMs))
		{
			return true;
		}
		return bLastHeldPending && !ComputeHold(NowMs);
	}

	[[nodiscard]] std::vector<SLifecycleAction> ExpandFix (const SLifecycleAction& FixIt) const
	{
		std::vector<SLifecycleAction> actions = { FixIt };
		const auto add = [&actions] (const SLifecycleAction& Action)
		{
			const FString key = MakeActionKey(Action);
			if (std::none_of(
				actions.begin(), actions.end(),
				[&key] (const SLifecycleAction& Known) { return MakeActionKey(Known) == key; }))
			{
				actions.push_back(Action);
			}
		};
		// A refused repair is retried with the op it was refused in (EndRefusals says why).
		const FString fixKey = MakeActionKey(FixIt);
		for (const SRefusedAction& refused : RefusedActions)
		{
			if (MakeActionKey(refused.Action) != fixKey)
			{
				continue;
			}
			for (const SRefusedAction& member : RefusedActions)
			{
				if (member.Group == refused.Group)
				{
					add(member.Action);
				}
			}
		}
		if (FixIt.Kind != ELifecycleAction::ReGuid)
		{
			return actions;
		}
		// The losers of one batch are rewritten as a set (LifecycleTypes.h): every ReGuid fix-it, or refused ReGuid, that
		// shares an old GUID.
		std::set<SGuid> olds;
		for (const auto& [from, to] : FixIt.Remap)
		{
			olds.insert(from);
		}
		const auto shares = [&olds] (const SLifecycleAction& Other)
		{
			return Other.Kind == ELifecycleAction::ReGuid
				&& std::any_of(
					Other.Remap.begin(), Other.Remap.end(),
					[&] (const auto& Pair) { return olds.contains(Pair.first); });
		};
		for (const SLifecycleAction& other : FixIts)
		{
			if (shares(other))
			{
				add(other);
			}
		}
		for (const SRefusedAction& other : RefusedActions)
		{
			if (shares(other.Action))
			{
				add(other.Action);
			}
		}
		return actions;
	}

	// What FixIts apply together, none twice. That they were refused before is forgotten.
	[[nodiscard]] std::vector<SLifecycleAction> TakeFixes (std::span<const SLifecycleAction> Fixes)
	{
		std::vector<SLifecycleAction> actions;
		for (const SLifecycleAction& fixIt : Fixes)
		{
			for (SLifecycleAction& action : ExpandFix(fixIt))
			{
				const FString key = MakeActionKey(action);
				if (std::none_of(
					actions.begin(), actions.end(),
					[&key] (const SLifecycleAction& Known) { return MakeActionKey(Known) == key; }))
				{
					actions.push_back(std::move(action));
				}
			}
		}
		for (const SLifecycleAction& action : actions)
		{
			std::erase_if(
				RefusedActions,
				[&] (const SRefusedAction& Refused) { return MakeActionKey(Refused.Action) == MakeActionKey(action); });
			Places.reset();
			Refusals.erase(FString(GetAssetOf(action.Path)));
			Refusals.erase(action.Path);
		}
		Changes += actions.empty() ? 0u : 1u;
		return actions;
	}


	// The places in FixIts and in RefusedActions of the actions about one asset or its meta, in their order.
	struct ActionPlaces_D
	{
		std::vector<uint32> FixIts;
		std::vector<uint32> Refused;
	};


	// Those of the asset that Subject is, or whose meta it is, in any spelling. A problem list asks for each of its lines, and
	// both lists may be as long as it is.
	[[nodiscard]] const ActionPlaces_D& FindActions (FStringView Subject) const
	{
		if (!Places.has_value())
		{
			Places.emplace();
			const auto add =
				[this] (const SLifecycleAction& Action, std::vector<uint32> ActionPlaces_D::* List, size_t Place)
			{
				++ActionsRead;
				for (const FStringView path : { Action.Path.View(), Action.ToPath.View() })
				{
					if (path.IsEmpty())
					{
						continue;
					}
					std::vector<uint32>& places = (*Places)[FString(GetAssetOf(path))].*List;
					if (places.empty() || places.back() != Place)
					{
						places.push_back(static_cast<uint32>(Place));
					}
				}
			};
			for (size_t i = 0u; i < FixIts.size(); ++i)
			{
				add(FixIts[i], &ActionPlaces_D::FixIts, i);
			}
			for (size_t i = 0u; i < RefusedActions.size(); ++i)
			{
				add(RefusedActions[i].Action, &ActionPlaces_D::Refused, i);
			}
		}
		static const ActionPlaces_D kNone;
		const auto found = Places->find(GetAssetOf(Subject));
		return found != Places->end() ? found->second : kNone;
	}

	[[nodiscard]] std::optional<MountId> FindMount (FStringView MountPath) const
	{
		FStringView mountName;
		FStringView relative;
		const SMount* mount = SplitMountPath(MountPath, mountName, relative) ? Desc.Mounts->Find(mountName) : nullptr;
		return mount != nullptr ? std::optional(mount->Id) : std::nullopt;
	}

	SAssetRepairsDesc Desc;
	const SLifecycleDesc& Lifecycle;
	std::shared_ptr<SCaches> Caches;
	std::vector<IVcsProvider*> Providers;
	std::vector<uint8> Settled;
	std::vector<uint8> Writable;
	std::vector<uint8> RootOf;        // by MountId: the index in Roots of the writer that repairs it, NoRoot for none
	std::vector<uint8> OwnerMounts;   // by MountId: OwnerRoot's mounts
	bool bProvidersPending = false;


	struct SRoot
	{
		std::filesystem::path Path;
		std::vector<MountId> Mounts;
		std::unique_ptr<CAssetWriter> Writer;       // null: nothing of the root is written
		std::optional<UnfinishedOp_D> Unfinished;   // what its journal held when the last job ended
		std::shared_ptr<QueuedOp_T> Left;           // that op, when it was queued here
	};


	std::vector<SRoot> Roots;
	std::vector<FString> FinishedAtStart;
	std::vector<SDiagnostic> LeftAtStart;
	bool bRebuildWriter = false;
	bool bBusyQuerySet = false;

	bool bInitialComplete = false;
	bool bStopping = false;
	std::atomic<bool> bEndsWaits = false;   // the writers read it (SAssetWriterDesc)
	bool bWorking = false;
	bool bInCommand = false;   // RunNow: the registry's pump inside it must not start a live run

	bool bDirty = false;
	bool bLastHeldPending = false;
	bool bCheckedAllCrLf = false;
	uint64 WakeAtMs = ~0ull;
	uint64 LastNowMs = 0u;
	uint64 LastBusyPollMs = 0u;
	uint64 LastBusyMs = 0u;
	bool bLastBusy = false;
	bool bBusyUnknown = false;   // ComputeHold holds for nothing else than that it has no answer yet
	bool bWaitsForVcs = false;   // for a caller who asks once and goes on; the frames only peek (IVcsProvider::PeekBusy)
	uint64 Runs = 0u;
	uint64 Changes = 0u;

	std::vector<SPlannedOp> OpsToStart;   // repairs that wait only for an answer of the VCS
	VcsMoment_T OpsPlannedAt;             // when their plan was ready

	std::vector<FString> PendingEvents;
	TStringMap<uint64> Events;
	std::vector<SLifecycleAction> FixIts;


	struct SRefusedAction
	{
		SLifecycleAction Action;
		uint64 Group = 0u;     // the refused op it was in: its actions end and are retried together
		bool bWaits = false;   // refused only because an op that is unfinished has to end first
	};


	std::vector<SRefusedAction> RefusedActions;
	uint64 LastRefusedGroup = 0u;
	// FindActions' answers by asset; none: one of the two lists has changed since.
	mutable std::optional<std::unordered_map<FString, ActionPlaces_D, SStringHashIgnoreCase, SStringEqualIgnoreCase>>
		Places;
	mutable uint64 ActionsRead = 0u;
	TStringMap<SDiagnostic> Refusals;    // VCS002 (or a failure's code 0) by subject, one per action of a refused op
	std::function<void()> OnWritten;     // SetStatusTable's; empty: no table says VCS003, so Untracked does
	TStringMap<SDiagnostic> Untracked;   // VCS003 by subject
	// What the last run left out is planned again after the interval, which grows only when that wait was in vain: a run that
	// an event started says nothing about it, and there may be many of those.
	uint64 PlanAgainIntervalMs = kPlanAgainMs;
	uint64 PlanAgainAtMs = ~0ull;
	std::set<FString> PlannedAgain;
	bool bPlansAgain = false;   // the run under way was started by that wait alone
	FStringSet CrLfMetas;

	std::deque<std::shared_ptr<QueuedOp_T>> Queued;
	std::shared_ptr<QueuedOp_T> ActiveOp;    // the first of the queue, from its first plan to its end
	bool bMaking = false;                    // it is being made on a worker
	std::optional<Announced_D> MadeWrites;   // it is made, with these writes, and waits for the VCS's answer
	bool bRunning = false;                   // its job writes. Neither: it waits for the registry, or for a job of the lifecycle
	uint64 LastOpTicket = 0u;
	std::vector<FString> Awaited;   // what the last op touched, until the registry has it
	uint64 AwaitedDeadline = 0u;
	uint64 NextCommitPoll = 0u;
};


CAssetRepairs::CAssetRepairs (SAssetRepairsDesc Desc)
{
	frt_assert(
		Desc.Lifecycle != nullptr && Desc.Mounts != nullptr && Desc.Rules != nullptr && Desc.Pool != nullptr
		&& Desc.Host != nullptr);
	Impl = std::make_unique<SImpl>(std::move(Desc));
}

CAssetRepairs::~CAssetRepairs () = default;

void CAssetRepairs::Start ()
{
	SImpl& impl = *Impl;
	const WriterSet_D set = impl.GetWriters();
	std::vector<FString> whys(impl.Roots.size());
	// Each root this process writes: in engine-owner mode the engine's journal too.
	for (size_t index = 0u; index < impl.Roots.size(); ++index)
	{
		CAssetWriter* writer = impl.Roots[index].Writer.get();
		if (writer != nullptr)
		{
			TakeFinishedByClaim(writer->GetOwnerRoot(), impl.FinishedAtStart, impl.LeftAtStart);
		}
		FString& error = whys[index];
		std::optional<SOpJournalEntry> unfinished;
		if (writer == nullptr || (!(unfinished = writer->GetUnfinished(&error)).has_value() && error.IsEmpty()))
		{
			continue;
		}
		SAssetWriteReport report;
		const bool bFinished = error.IsEmpty() && writer->FinishByItself(report, &error, GetStartWaitMs());
		gStartWaitedMs += report.WaitedMs;
		if (bFinished && !report.bStoppedByVcs)
		{
			impl.FinishedAtStart.push_back(DescribeFinishedOp(unfinished->Op, report));
			const std::vector<SDiagnostic> left = ListLeftFiles(report);
			impl.LeftAtStart.insert(impl.LeftAtStart.end(), left.begin(), left.end());
			log::Info(
				log::Assets, "finished an operation a previous run left unfinished ({})",
				FString::FromPath(writer->GetJournalPath()));
		}
		else if (!bFinished)
		{
			log::Warning(
				log::Assets, "an unfinished operation in {} could not be finished: {}",
				FString::FromPath(writer->GetJournalPath()), error);
		}
	}
	WriterSetResult_D result;
	ReadUnfinished(set, whys, result);
	impl.TakeWriterSetResult(result);
	for (SDiagnostic& folder : impl.ForgetKept())
	{
		// An op that has just ended has named each of its files that are there.
		const FString inFolder = FString::Format("'{}/", folder.File);
		if (std::ranges::none_of(
			impl.LeftAtStart, [&inFolder] (const SDiagnostic& Left) { return Left.Message.Contains(inFolder); }))
		{
			impl.LeftAtStart.push_back(std::move(folder));
		}
	}
	gStartWaitedMs = 0u;   // for another start in this process
}

void CAssetRepairs::OnInitialScanComplete ()
{
	Impl->bInitialComplete = true;
	Impl->bDirty = true;
}

void CAssetRepairs::ShutDown ()
{
	Impl->DropOps();
	Impl->bStopping = true;
	Impl->bEndsWaits = true;
	Impl->ClearBusyQuery();
	Impl->ForgetKeptAtExit();
}

void CAssetRepairs::SetProvider (MountId Mount, IVcsProvider* Provider)
{
	SImpl& impl = *Impl;
	if (Mount >= impl.Providers.size())
	{
		return;
	}
	const bool bOther = std::exchange(impl.Providers[Mount], Provider) != Provider;
	impl.Settled[Mount] = 1u;
	const bool bPending =
		std::any_of(impl.Settled.begin(), impl.Settled.end(), [] (uint8 Value) { return Value == 0u; });
	if (!bPending && (impl.bProvidersPending || bOther))
	{
		impl.bProvidersPending = false;
		impl.bRebuildWriter = true;
		impl.MaybeRebuildWriter();
		impl.bDirty = true;
	}
	++impl.Changes;   // GetProvider answers differently, though no file changed
}

void CAssetRepairs::OnPassCommitted (std::span<const FString> Dirty, bool bInitial)
{
	SImpl& impl = *Impl;
	if (Dirty.empty())
	{
		return;
	}
	if (bInitial)
	{
		impl.AddInitialEvents(Dirty);
	}
	else
	{
		impl.PendingEvents.insert(impl.PendingEvents.end(), Dirty.begin(), Dirty.end());
	}
	impl.bDirty = true;
}

void CAssetRepairs::OnRulesChanged ()
{
	Impl->bDirty = true;
}

void CAssetRepairs::Tick (uint64 NowMs)
{
	SImpl& impl = *Impl;
	if (impl.bStopping)
	{
		return;
	}
	impl.LastNowMs = NowMs;
	impl.StampEvents(NowMs);
	impl.PumpOps();   // a person waits for these
	if (!impl.bInitialComplete || impl.bWorking || impl.bInCommand)
	{
		return;
	}
	impl.MaybeRebuildWriter();   // a provider settled while a job ran: what is planned now goes through it
	std::vector<SPlannedOp> ops = std::exchange(impl.OpsToStart, {});
	if (!ops.empty() && !impl.bDirty)
	{
		impl.StartOps(std::move(ops));
		return;
	}
	const bool bWake = impl.WakeAtMs != ~0ull && NowMs >= impl.WakeAtMs;
	if (!impl.bDirty && !bWake && !impl.bLastHeldPending)
	{
		return;
	}
	const bool bHold = impl.ComputeHold(NowMs);
	if (impl.bBusyUnknown)
	{
		return;   // what is due stays so
	}
	if (!impl.bDirty && !bWake && bHold)
	{
		return;   // held, as the last run was: wait for the hold to end
	}
	if (!impl.Desc.Host->IsQuiet())
	{
		impl.bDirty = true;
		return;
	}
	impl.PruneEvents(NowMs);
	impl.bPlansAgain = !impl.bDirty && NowMs >= impl.PlanAgainAtMs;
	std::shared_ptr<SCycleInput> input = impl.MakeInput(NowMs, false, bHold, true);
	impl.SetLedgerAppend(*input);
	impl.StartCycle(std::move(input));
}

bool CAssetRepairs::Settle (uint64 NowMs, double TimeoutSeconds)
{
	SImpl& impl = *Impl;
	const TGuardValue waits(impl.bWaitsForVcs, true);
	const uint64 deadline = TimeoutSeconds >= 0.0 ? platform::MakeDeadline(TimeoutSeconds) : ~0ull;
	const auto remaining = [&]
	{
		return deadline == ~0ull
			? -1.0
			: std::max(0.0, platform::TimestampToSeconds(deadline - std::min(deadline, platform::ReadTimestamp())));
	};
	for (uint32 round = 0u; round < 64u; ++round)
	{
		Tick(NowMs);
		if (!impl.Desc.Host->WaitUntil([&impl] { return !impl.bWorking && impl.Desc.Host->IsQuiet(); }, remaining()))
		{
			return false;
		}
		if (!impl.IsDue(NowMs) || impl.bStopping)
		{
			return true;
		}
		if (impl.bLastHeldPending && impl.ComputeHold(NowMs) && !impl.bDirty && impl.PendingEvents.empty())
		{
			return true;
		}
	}
	return false;
}


namespace
{
[[nodiscard]] bool HasAction (std::span<const SLifecycleAction> Actions, FStringView Key)
{
	return std::any_of(
		Actions.begin(), Actions.end(), [&] (const SLifecycleAction& Done) { return MakeActionKey(Done) == Key; });
}
}


ERepairOutcome GetRepairOutcome (const SRepairReport& Report, const SLifecycleAction& Action)
{
	const FString key = MakeActionKey(Action);
	// Applied first: an action refused in one round and applied in a later one was applied.
	if (HasAction(Report.AppliedActions, key))
	{
		return ERepairOutcome::Applied;
	}
	return HasAction(Report.RefusedActions, key) ? ERepairOutcome::Refused : ERepairOutcome::NotRun;
}

FStringView DescribeRefusal (const SRepairReport& Report, const SLifecycleAction& Action)
{
	const FString key = MakeActionKey(Action);
	return HasAction(Report.HalfwayActions, key) ? "its operation stopped halfway, and the next run finishes it"
		: HasAction(Report.VcsRefusedActions, key) ? "VCS002"
		: "its operation failed";
}

SRepairReport CAssetRepairs::RunNow (const SRepairOptions& Options)
{
	SImpl& impl = *Impl;
	SRepairReport report;
	if (impl.bStopping
		|| !impl.Desc.Host->WaitUntil([&impl] { return !impl.bWorking && impl.Desc.Host->IsQuiet(); }, -1.0))
	{
		return report;
	}
	const uint64 now = GetLifecycleNowMs();
	impl.LastNowMs = now;
	impl.StampEvents(now);
	impl.MaybeRebuildWriter();
	impl.bPlansAgain = false;
	impl.bInCommand = true;
	impl.OpsToStart.clear();   // planned anew here
	const TGuardValue waits(impl.bWaitsForVcs, true);
	// Every mount the run owns, or the mounts of the paths asked for; a reader's run covers every mount.
	std::vector<MountId> mounts;
	for (const FString& path : Options.Paths)
	{
		FStringView mountName;
		FStringView relative;
		const SMount* mount = SplitMountPath(path, mountName, relative) ? impl.Desc.Mounts->Find(mountName) : nullptr;
		if (mount != nullptr && std::find(mounts.begin(), mounts.end(), mount->Id) == mounts.end())
		{
			mounts.push_back(mount->Id);
		}
	}
	if (Options.Paths.empty())
	{
		mounts = impl.HasWriter() ? impl.GetWritableMounts() : impl.GetAllMounts();
	}
	const bool bHold = Options.bCommand ? false : impl.ComputeHold(now);
	std::vector<HalfwayOp_D> halfway;
	bool bStoppedByVcs = false;
	for (uint32 round = 0u; round < MaxCommandRounds; ++round)
	{
		std::shared_ptr<SCycleInput> input = impl.MakeInput(now, Options.bCommand, bHold, !Options.bDryRun);
		input->RunMounts = mounts;
		input->Paths = Options.Paths;
		input->Kinds = Options.Kinds;
		input->bNoHashing = Options.bNoHashing;
		SCycleOutput output = impl.RunCycleNow(input);
		impl.ApplyCycle(output, mounts, Options.Paths);
		report.Planned.insert(report.Planned.end(), output.Repairs.begin(), output.Repairs.end());
		report.Problems = output.Problems;
		report.Problems.insert(report.Problems.end(), output.PlanProblems.begin(), output.PlanProblems.end());
		if (Options.bDryRun || output.Ops.empty() || !impl.HasWriterObject() || bHold)
		{
			break;
		}
		SOpsOutput ops = impl.RunOpsNow(std::move(output.Ops));
		RecordOutcomes(ops, report, halfway);
		uint32 applied = 0u;
		uint32 refused = 0u;
		impl.ApplyOps(ops, applied, refused);
		report.Applied += applied;
		report.Refused += refused;
		if (!ops.Set.Touched.IsEmpty())
		{
			(void)impl.Desc.Host->ScanNow(ops.Set.Touched);
		}
		if (!ops.StoppedByVcs.empty())
		{
			for (SDiagnostic& problem : ops.StoppedByVcs)
			{
				problem.Severity = ESeverity::Error;
				report.Problems.push_back(std::move(problem));
			}
			bStoppedByVcs = true;
			break;
		}
	}
	for (const HalfwayOp_D& op : halfway)
	{
		bool bTold = false;
		for (const SLifecycleAction& action : op.Actions)
		{
			// The rest of it may have been planned again and refused, for it could not be finished first: the refusal says why.
			if (HasAction(report.RefusedActions, MakeActionKey(action)))
			{
				bTold = true;
			}
			else
			{
				report.RefusedActions.push_back(action);
				++report.Refused;
			}
			report.HalfwayActions.push_back(action);
		}
		// Where all that is left is no repair of its own (a document's references, once each meta has its new GUID), no later
		// round had anything to refuse.
		for (SDiagnostic problem : bTold ? std::vector<SDiagnostic>() : op.Problems)
		{
			problem.Severity = ESeverity::Error;   // also where the op was stale when it stopped: a part of it is written
			report.Problems.push_back(std::move(problem));
		}
	}
	impl.bDirty = bStoppedByVcs;   // then the rest comes by itself
	impl.bInCommand = false;
	return report;
}

void CAssetRepairs::CountRepairs (const AssetOpOutcome_D& Outcome, uint32 Repairs)
{
	Impl->Desc.Host->CountRepairs(
		Outcome.State == AssetOpState_E::Applied ? Repairs : 0u,
		Outcome.State == AssetOpState_E::Refused ? Repairs : 0u);
}

std::vector<SLifecycleAction> CAssetRepairs::GetFixIts (const SDiagnostic& Problem) const
{
	const SImpl& impl = *Impl;
	std::vector<SLifecycleAction> found;
	const auto take = [&] (std::initializer_list<ELifecycleAction> Kinds)
	{
		for (const uint32 place : impl.FindActions(Problem.Subject).FixIts)
		{
			++impl.ActionsRead;
			if (std::find(Kinds.begin(), Kinds.end(), impl.FixIts[place].Kind) != Kinds.end())
			{
				found.push_back(impl.FixIts[place]);
			}
		}
	};
	using enum ELifecycleAction;
	switch (Problem.Code)
	{
		case Meta001: take({ CreateMeta }); break;
		case Meta003: take({ ReGuid }); break;
		case Meta004: take({ KeepAliasB }); break;
		case Meta006: take({ FixMetaCase }); break;
		case Meta008: take({ RestoreMeta, CreateMeta, MoveMeta }); break;
		case Meta009: take({ MoveMeta }); break;
		case Ref002:
		{
			// The registry's problem carries its pin as data (FindRowPinFix checks it against the live view); a CSV table's
			// rows take no `$id`, so only a `.frt` table offers it.
			const std::optional<SRowPinFix> pin = FindRowPinFix(impl.Desc.Host->GetLiveView(), Problem);
			if (pin.has_value() && IsDocumentPath(pin->Table))
			{
				SLifecycleAction action;
				action.Kind = PinRow;
				action.Path = pin->Table;
				action.Row = pin->Row;
				action.Pin = pin->Pin;
				found.push_back(std::move(action));
			}
			break;
		}
		case Vcs002:
			for (const uint32 place : impl.FindActions(Problem.Subject).Refused)
			{
				++impl.ActionsRead;
				found.push_back(impl.RefusedActions[place].Action);
			}
			break;
		default: break;
	}
	return found;
}

uint64 CAssetRepairs::SubmitOp (AssetOpRequest_D Request)
{
	return Impl->Queue(SImpl::QueuedKind_E::Op, std::move(Request));
}

uint64 CAssetRepairs::SubmitRetry (
	MountId Mount,
	const SGuid& Id,
	std::function<void(const AssetOpOutcome_D& Outcome)> OnDone)
{
	AssetOpRequest_D request;
	request.Mount = Mount;
	request.OnDone = std::move(OnDone);
	return Impl->Queue(SImpl::QueuedKind_E::Retry, std::move(request), Id);
}

uint64 CAssetRepairs::SubmitAbandon (
	MountId Mount,
	const SGuid& Id,
	std::function<void(const AssetOpOutcome_D& Outcome)> OnDone)
{
	AssetOpRequest_D request;
	request.Mount = Mount;
	request.OnDone = std::move(OnDone);
	return Impl->Queue(SImpl::QueuedKind_E::Abandon, std::move(request), Id);
}

std::vector<UnfinishedOp_D> CAssetRepairs::GetUnfinishedOps () const
{
	std::vector<UnfinishedOp_D> lines;
	for (const SImpl::SRoot& root : Impl->Roots)
	{
		if (root.Unfinished.has_value())
		{
			lines.push_back(*root.Unfinished);
		}
	}
	return lines;
}

const std::vector<FString>& CAssetRepairs::GetFinishedAtStart () const noexcept
{
	return Impl->FinishedAtStart;
}

const std::vector<SDiagnostic>& CAssetRepairs::GetLeftAtStart () const noexcept
{
	return Impl->LeftAtStart;
}

std::optional<FString> CAssetRepairs::GetRewriteRefusal (MountId Mount) const
{
	return Impl->GetRewriteRefusal(Mount);
}

uint32 CAssetRepairs::CountOps () const noexcept
{
	return static_cast<uint32>(Impl->Queued.size()) + (Impl->ActiveOp != nullptr ? 1u : 0u);
}

RunningOp_D CAssetRepairs::GetRunningOp () const noexcept
{
	RunningOp_D running;
	if (Impl->ActiveOp != nullptr && Impl->bRunning)
	{
		const AssetOpOutcome_D& outcome = Impl->ActiveOp->Outcome;
		running.Ticket = outcome.Ticket;
		running.Steps = static_cast<uint32>(outcome.Op.Steps.size());
		running.StepsDone = std::min(Impl->Roots[Impl->ActiveOp->Root].Writer->GetStepsDone(), running.Steps);
	}
	return running;
}

void CAssetRepairs::DropOps ()
{
	Impl->DropOps();
}

void CAssetRepairs::EndOps ()
{
	Impl->DropOps();
	const bool bEnded = Impl->bEndsWaits.exchange(true);
	(void)WaitForOps();
	Impl->bEndsWaits = bEnded;
}

void CAssetRepairs::PumpOps ()
{
	Impl->PumpOps();
}

bool CAssetRepairs::WaitForOps (double TimeoutSeconds)
{
	return WaitForOps([this] { return CountOps() == 0u; }, TimeoutSeconds);
}

bool CAssetRepairs::WaitForOps (TFunctionRef<bool()> Done, double TimeoutSeconds)
{
	SImpl& impl = *Impl;
	const uint64 deadline = TimeoutSeconds >= 0.0 ? platform::MakeDeadline(TimeoutSeconds) : ~0ull;
	const auto canStart = [&impl] { return impl.bInitialComplete && !impl.bProvidersPending; };
	for (;;)
	{
		const uint64 now = platform::ReadTimestamp();
		double wait = deadline == ~0ull ? -1.0 : platform::TimestampToSeconds(deadline - std::min(deadline, now));
		const bool bCouldStart = canStart();
		if (bCouldStart)
		{
			// In short rounds: the registry's wait sleeps until it has something to do, which may be long after an op that
			// waits for its commit is due (a file that somebody holds is tried again only now and then).
			wait = wait < 0.0 ? kCommitPollSeconds : std::min(wait, kCommitPollSeconds);
		}
		bool bDone = false;
		const bool bChanged = impl.Desc.Host->WaitUntil([&]
		{
			impl.PumpOps();
			bDone = Done();
			return bDone || CountOps() == 0u || canStart() != bCouldStart;
		}, wait);
		if (bDone || CountOps() == 0u)
		{
			return bDone;
		}
		if (now >= deadline || impl.bStopping || (!bChanged && !bCouldStart))
		{
			return false;
		}
		if (!bChanged)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));   // the registry had nothing to wait for
		}
	}
}

std::vector<std::vector<SLifecycleAction>> CAssetRepairs::GroupRepairs (std::span<const SLifecycleAction> Actions)
{
	const std::vector<SLifecycleAction> actions = Impl->TakeFixes(Actions);
	std::vector<std::vector<SLifecycleAction>> groups;
	std::map<uint8, size_t> reGuids;   // by root: the losers of one batch lie in one
	std::map<FString, size_t> pins;    // by table: a second pin would be planned over the first's bytes
	for (const SLifecycleAction& action : actions)
	{
		const std::optional<MountId> mount = Impl->FindMount(action.Path);
		const uint8 root = mount.has_value() && *mount < Impl->RootOf.size() ? Impl->RootOf[*mount] : NoRoot;
		size_t group = groups.size();
		if (action.Kind == ELifecycleAction::ReGuid)
		{
			group = reGuids.try_emplace(root, group).first->second;
		}
		else if (action.Kind == ELifecycleAction::PinRow)
		{
			group = pins.try_emplace(action.Path, group).first->second;
		}
		if (group == groups.size())
		{
			groups.emplace_back();
		}
		groups[group].push_back(action);
	}
	Impl->bDirty = true;
	return groups;
}

bool CAssetRepairs::IsWorking () const noexcept
{
	return Impl->bWorking;
}

CAssetWriter* CAssetRepairs::GetWriter () noexcept
{
	return Impl->Roots.front().Writer.get();
}

bool CAssetRepairs::HasRegistryCaughtUp () const
{
	return Impl->HasRegistryCaughtUp();
}

FString CAssetRepairs::GetNoWriterReason (MountId Mount) const
{
	return Impl->GetNoWriterReason(Mount);
}

const FString& CAssetRepairs::GetReadOnlyReason (MountId Mount) const noexcept
{
	return Impl->GetReadOnlyReason(Mount);
}

CAssetWriter* CAssetRepairs::GetWriterOf (MountId Mount) noexcept
{
	const SImpl& impl = *Impl;
	return Mount < impl.RootOf.size() && impl.RootOf[Mount] < impl.Roots.size()
		? impl.Roots[impl.RootOf[Mount]].Writer.get()
		: nullptr;
}

bool CAssetRepairs::AreProvidersSettled () const noexcept
{
	return !Impl->bProvidersPending && !Impl->bRebuildWriter;
}

IVcsProvider* CAssetRepairs::GetProvider (MountId Mount) const noexcept
{
	return Mount < Impl->Providers.size() && Impl->Settled[Mount] != 0u ? Impl->Providers[Mount] : nullptr;
}

void CAssetRepairs::SetStatusTable (std::function<void()> OnWritten)
{
	SImpl& impl = *Impl;
	impl.OnWritten = std::move(OnWritten);
	if (impl.OnWritten && !impl.Untracked.empty())
	{
		impl.Untracked.clear();
		impl.bDirty = true;   // the registry still holds what was said before
	}
}

SAssetRepairsStats CAssetRepairs::GetStats () const noexcept
{
	SAssetRepairsStats stats;
	stats.Runs = Impl->Runs;
	stats.Changes = Impl->Changes;
	stats.ActionsRead = Impl->ActionsRead;
	stats.TrackedEvents = static_cast<uint32>(Impl->Events.size() + Impl->PendingEvents.size());
	return stats;
}


bool PlanRepairs (
	const CAssetWriter& Writer,
	const CRegistryView& View,
	std::span<const SLifecycleAction> Actions,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems,
	std::vector<SLifecycleAction>* OutPlanned)
{
	if (OutPlanned != nullptr)
	{
		OutPlanned->clear();
	}
	if (Actions.empty())
	{
		return false;
	}
	std::vector<bool> planned(Actions.size(), true);
	bool bPlanned = false;
	if (Actions.front().Kind == ELifecycleAction::PinRow)
	{
		std::vector<SRowPin> rows;
		for (const SLifecycleAction& action : Actions)
		{
			rows.push_back(SRowPin { action.Row, action.Pin });
		}
		bPlanned = PlanRowPins(Writer, Actions.front().Path, rows, OutOp, OutProblems, &planned);
	}
	else
	{
		bPlanned = PlanRepairOp(Writer, View, Actions, OutOp, OutProblems);
		// Only of the ReGuids of one set may some be left out: each that is not rewrites its meta.
		for (size_t i = 0u; i < Actions.size() && Actions.size() > 1u; ++i)
		{
			planned[i] = std::ranges::find(OutOp.Steps, Actions[i].Path, &SAssetOpStep::Path) != OutOp.Steps.end();
		}
	}
	for (size_t i = 0u; i < Actions.size() && bPlanned && OutPlanned != nullptr; ++i)
	{
		if (planned[i])
		{
			OutPlanned->push_back(Actions[i]);
		}
	}
	return bPlanned;
}

bool HashStepFiles (
	SAssetOp& Op,
	const CMountTable& Mounts,
	const CRegistryView* View,
	std::vector<SDiagnostic>& OutProblems)
{
	bool bOk = true;
	// What the file at Path holds; not valid, with the problem: it cannot be read.
	const auto read = [&] (const FString& Path, std::optional<std::filesystem::path> File) -> hash::SContentHash
	{
		const std::optional<platform::SFileStat> stat =
			File.has_value() ? platform::Stat(*File) : std::optional<platform::SFileStat>();
		const std::optional<uint32> row = View != nullptr ? View->FindFileExact(Path) : std::nullopt;
		SFileData known;
		if (stat.has_value() && row.has_value() && View->GetFile(*row, known) && known.ContentHash.IsValid()
			&& known.Size == stat->Size && known.MTime == stat->LastWriteTime)
		{
			return known.ContentHash;
		}
		const std::optional<hash::SContentHash> hashed =
			stat.has_value() && !stat->bDirectory ? HashFileStable(*File) : std::nullopt;
		if (!hashed.has_value())
		{
			bOk = false;
			const FString name = unicode::ToDisplayText(Path);
			const bool bInUse =
				stat.has_value() && platform::ProbeOpenSharingReadOnly(*File) == platform::EFileFailure::InUse;
			OutProblems.push_back(MakeOpProblem(
				ESeverity::Error,
				bInUse
					? FString::Format("another program has '{}' open", name)
					: FString::Format("'{}' cannot be read", name),
				Path));
		}
		return hashed.value_or(hash::SContentHash {});
	};
	for (SAssetOpStep& step : Op.Steps)
	{
		const bool bCopies = step.Kind == EAssetOpStep::CopyFile;
		const bool bReads = bCopies || step.Kind == EAssetOpStep::Move || step.Kind == EAssetOpStep::Trash;
		if (bReads && !step.Hash.IsValid())
		{
			std::optional<std::filesystem::path> file = Mounts.FromMountPath(step.Path);
			if (!file.has_value() && bCopies)
			{
				file = IsKeptFile(step.Path) ? GetKeptFilePath(step, Mounts) : step.Path.ToPath();
			}
			step.Hash = read(step.Path, std::move(file));
		}
		const bool bWrites = bCopies || step.Kind == EAssetOpStep::WriteFile;
		if (bWrites && step.Prior == EAssetOpPrior::Holds && !step.PriorHash.IsValid())
		{
			const FString& target = bCopies ? step.ToPath : step.Path;
			step.PriorHash = read(target, Mounts.FromMountPath(target));
		}
	}
	return bOk;
}


SOwnership TakeOwnership (
	const std::filesystem::path& Root,
	const CMountTable& Mounts,
	std::span<const std::pair<MountId, IVcsProvider*>> Providers,
	const std::function<void(const SAssetOp&)>& OnFinishing)
{
	return TakeOwnership(Root, Mounts, [Providers] { return Providers; }, OnFinishing);
}

SOwnership TakeOwnership (
	const std::filesystem::path& Root,
	const CMountTable& Mounts,
	const FRollForwardProviders& DetectProviders,
	const std::function<void(const SAssetOp&)>& OnFinishing)
{
	SOwnership out;
	FString owner;
	FString error;
	out.Lock = TryTakeOwnerLock(Root, &owner, &error);
	if (!out.Lock.has_value())
	{
		out.Owner = std::move(owner);
		out.Error = std::move(error);
		out.bUnfinished = HasUnfinishedOperation(Root);
		return out;
	}
	// Held: nothing writes the journal now but this process. Its providers only for an operation to finish.
	if (!HasUnfinishedOperation(Root))
	{
		return out;
	}
	SAssetWriterDesc desc;
	desc.Mounts = &Mounts;
	desc.OwnerRoot = Root;
	if (DetectProviders)
	{
		const std::span<const std::pair<MountId, IVcsProvider*>> providers = DetectProviders();
		desc.Providers.assign(providers.begin(), providers.end());
	}
	desc.bHoldsLock = true;
	CAssetWriter writer(std::move(desc));
	FString rollError;
	const std::optional<SOpJournalEntry> unfinished = writer.GetUnfinished(&rollError);
	if (!unfinished.has_value())
	{
		out.bUnfinished = !rollError.IsEmpty();
		out.Error = std::move(rollError);
		return out;
	}
	SAssetWriteReport report;
	const bool bFinished = writer.FinishByItself(report, &rollError, GetStartWaitMs(), OnFinishing);
	gStartWaitedMs += report.WaitedMs;
	if (bFinished && !report.bStoppedByVcs)
	{
		out.bRolledForward = true;
		AddFinishedByClaim(Root, DescribeFinishedOp(unfinished->Op, report), ListLeftFiles(report));
		log::Info(
			log::Assets, "finished an operation a previous run left unfinished: {} ({})", DescribeOp(unfinished->Op),
			FString::FromPath(writer.GetJournalPath()));
	}
	else if (!bFinished)
	{
		out.bUnfinished = true;
		if (report.bAsksPerson)
		{
			out.Waits = DescribeWaitingOp(unfinished->Op, rollError);
		}
		out.Error = std::move(rollError);
	}
	return out;
}

bool HasUnfinishedOperation (const std::filesystem::path& Root)
{
	SOpJournalContents contents;
	return !ReadOpJournal(GetOpJournalPath(Root), contents) || contents.Unfinished.has_value();
}


namespace
{
// TakeOwnership when the request can roll forward, else the lock alone, with an unfinished operation reported either way.
[[nodiscard]] SOwnership TakeRoot (const std::filesystem::path& Root, const SAssetOwnershipRequest& Request)
{
	if (Request.Mounts != nullptr)
	{
		return Request.DetectProviders
			? TakeOwnership(Root, *Request.Mounts, Request.DetectProviders, Request.OnFinishing)
			: TakeOwnership(Root, *Request.Mounts, Request.Providers, Request.OnFinishing);
	}
	SOwnership out;
	FString owner;
	FString error;
	out.Lock = TryTakeOwnerLock(Root, &owner, &error);
	if (!out.Lock.has_value())
	{
		out.Owner = std::move(owner);
		out.Error = std::move(error);
	}
	out.bUnfinished = HasUnfinishedOperation(Root);
	return out;
}
}


SAssetOwnership ClaimAssetOwnership (const SAssetOwnershipRequest& Request)
{
	SAssetOwnership out;
	if (Request.bReadOnly)
	{
		out.Role = EOwnerRole::ReadOnly;
		out.Root.bUnfinished = HasUnfinishedOperation(Request.Root);
		return out;
	}
	out.Root = TakeRoot(Request.Root, Request);
	if (out.Root.Lock.has_value())
	{
		out.Role = EOwnerRole::Writer;
	}
	else if (!out.Root.Owner.IsEmpty())
	{
		// Read only now: a writer never needs it, and the file may not exist.
		out.Role = ReadSafetyOfRuleFile(Request.RulesFile).bGuestProcesses ? EOwnerRole::Guest : EOwnerRole::Refused;
	}
	else
	{
		out.Role = EOwnerRole::Failed;
	}
	std::error_code ec;
	if (out.Role == EOwnerRole::Writer && !Request.EngineRoot.empty()
		&& !std::filesystem::equivalent(Request.EngineRoot, Request.Root, ec))
	{
		out.Engine = TakeRoot(Request.EngineRoot, Request);
	}
	return out;
}

bool IsEngineOwnerMode (
	const std::filesystem::path& EngineRoot,
	const std::filesystem::path& ProjectRoot,
	bool bEngineWritable)
{
	if (EngineRoot.empty() || ProjectRoot.empty())
	{
		return false;
	}
	return bEngineWritable
		|| platform::IsAtOrBelow(platform::NormalizePath(ProjectRoot), platform::NormalizePath(EngineRoot));
}

bool ClaimsEngineOwnership (bool bEngineOwnerMode, const SLifecycleDesc* Lifecycle) noexcept
{
	return bEngineOwnerMode && Lifecycle != nullptr && Lifecycle->bRepairs;
}

std::vector<FString> DescribeUnfinishedOperations (
	const SAssetOwnershipRequest& Request,
	const SAssetOwnership& Ownership,
	bool bLifecycleRollsForward)
{
	std::vector<FString> lines;
	const auto describe = [&] (const std::filesystem::path& Root, const SOwnership& Claim)
	{
		if (!Claim.bUnfinished)
		{
			return;
		}
		const FString journal = FString::FromPath(GetOpJournalPath(Root));
		SOpJournalContents contents;
		const bool bRead = ReadOpJournal(GetOpJournalPath(Root), contents) && contents.Unfinished.has_value();
		const FString what = bRead
			? FString::Format("{} is not finished (its journal is {})", DescribeOp(contents.Unfinished->Op), journal)
			: FString::Format("an unfinished operation waits in {}", journal);
		FString held = contents.Held;
		if (bRead && held.IsEmpty() && !Claim.Lock.has_value() && Request.Mounts != nullptr)
		{
			// Its owner goes on with it no more than this process does, once somebody has put its files back.
			SAssetWriterDesc desc;
			desc.Mounts = Request.Mounts;
			desc.OwnerRoot = Root;
			held = CAssetWriter(std::move(desc)).GetWhyItWaits();
		}
		if (!Claim.Waits.IsEmpty())
		{
			lines.push_back(Claim.Waits);
		}
		else if (bRead && !held.IsEmpty() && !(Claim.Lock.has_value() && bLifecycleRollsForward))
		{
			lines.push_back(DescribeWaitingOp(contents.Unfinished->Op, held));
		}
		else if (!Claim.Lock.has_value())
		{
			lines.push_back(FString::Format(
				"{}: {} finishes it", what, Claim.Owner.IsEmpty() ? FString("its owner") : Claim.Owner));
		}
		else if (!Claim.Error.IsEmpty())
		{
			lines.push_back(FString::Format("{}: it could not be finished ({})", what, Claim.Error));
		}
		else if (!bLifecycleRollsForward)
		{
			lines.push_back(FString::Format("{}: it is finished when the lifecycle starts", what));
		}
	};
	describe(Request.Root, Ownership.Root);
	if (!Request.EngineRoot.empty())
	{
		describe(Request.EngineRoot, Ownership.Engine);
	}
	return lines;
}

SSafetySwitches ApplySafetyOfRuleFile (const std::filesystem::path& RulesFile)
{
	const SSafetySwitches safety = ReadSafetyOfRuleFile(RulesFile);
	SetBuilderSourceGuardEnabled(safety.bBuilderSourceGuard);
	return safety;
}
}
