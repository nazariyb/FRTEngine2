#include "Assets/Pipeline/PendingLabels.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Tools/ExternalTools.h"
#include "Functional/MulticastDelegate.h"
#include "Log/Log.h"
#include "Platform/Timestamp.h"


namespace frt::assets
{
namespace
{
// What a record is asked under: its file's stat and its AnalyzeStamp (the settings and the tool's availability), so an
// edit, a settings change or the tool coming back asks again, and nothing else does.
struct SAskedStat
{
	uint64 Size = 0u;
	int64 MTime = 0;
	platform::SFileIdentity Identity;
	uint64 AnalyzeStamp = 0u;

	[[nodiscard]] bool operator== (const SAskedStat& Other) const noexcept
	{
		return Size == Other.Size && MTime == Other.MTime && AnalyzeStamp == Other.AnalyzeStamp
			&& std::memcmp(Identity.Bytes, Other.Identity.Bytes, sizeof(Identity.Bytes)) == 0;
	}
};


enum class EPendingState : uint8
{
	NotAsked,   // Tick asks it
	Asked,      // its export is requested (Tick asks again until the hook tells, so one that ended untold is made again)
	Exported,   // its export committed Ready and its re-analysis was asked for: the next commit of the record tells
	Done,       // nothing more under this stat: its export failed, or its re-analysis still found no labels
};
}


struct CPendingLabels::SImpl
{
	struct SEntry
	{
		FString MountPath;
		FString Tool;
		SAskedStat Stat;
		EPendingState State = EPendingState::NotAsked;
		// The export in flight was asked under an earlier stat (the file was saved again while it ran): what the hook tells
		// of it is that stat's, so it re-arms the entry instead of settling it.
		bool bStale = false;
	};


	CAssetRegistry& Registry;
	CBuildService& Service;
	SDelegateHandle Subscription;
	std::map<uint64, SEntry> Entries;                     // by the record's id64; ordered, so Tick asks in a stable order
	std::set<FString> ToolsMet;                           // every tool a commit brought, once each
	std::map<FString, std::set<FString>> ToolImporters;   // each tool's importers, as the commits brought their records
	// Each importer name a commit brought, with the tool its importer runs (empty: none, or no such importer): looked up once
	// per name, so a commit of thousands of records of importers without a tool costs a compare each.
	std::vector<std::pair<FString, FString>> ImporterTools;
	std::vector<FString> ToolsToTell;   // ... not drained yet


	// Decision 38's baseline: each met tool's availability, and the reason it is unavailable (the cross-piece review's
	// unavailable-2: IMP010's text, which its records hold), as this resolver last saw them (a commit's Update, ObserveTools),
	// and the tools whose availability or reason it saw change since DrainToolsChanged, each once.
	struct SToolSeen
	{
		bool bAvailable = false;
		FString Reason;
	};


	std::map<FString, SToolSeen> ToolSeen;
	std::vector<FString> ToolsChanged;
	// The records asked for a re-analysis because their status was the other availability's, with the stat they were asked
	// under: asked once per stat, so an importer whose Analyze does not follow its tool's availability is never asked in a
	// loop.
	std::map<uint64, SAskedStat> Reconciling;
	// Each input record's file stat (no AnalyzeStamp) when the tool records that read it were last asked for a re-analysis
	// (NoteInputChange): an input's edit asks them once per stat.
	std::map<uint64, SAskedStat> InputStats;
	// Each input record (its asset id64) the committed tool records read through an upstream edge, with the mount paths of
	// those readers, as their last commits here said (Update): an input's removal asks them again (NoteInputRemoved), since
	// the removed record has no referencers left to ask. A reader that no longer reads it is asked once more, nothing worse.
	std::map<uint64, std::set<FString>> ReadersOf;
	// Each companion file (a cache, a file no importer claims: by HashPortable of its mount path) the committed tool records'
	// last commits here named, with those readers' mount paths: a companion's edit commits its file row alone, which changes
	// no record, so the registry's companion ring names it (NoteCompanionChanges).
	std::map<uint64, std::set<FString>> CompanionReaders;
	SPendingLabelsCounters Counters;
	uint64 Progress = 0u;       // bumps whenever an entry moves on (ResolveNow's wait)
	uint64 SeenRevision = 0u;   // the registry revision the last change set brought this resolver to

	SImpl (CAssetRegistry& InRegistry, CBuildService& InService)
		: Registry(InRegistry)
		, Service(InService)
	{}

	[[nodiscard]] static SAskedStat StatOf (const SStoredFile& Stored) noexcept
	{
		SAskedStat stat;
		stat.Size = Stored.Stat.Size;
		stat.MTime = Stored.Stat.MTime;
		stat.Identity = Stored.Stat.Identity;
		stat.AnalyzeStamp = Stored.AnalyzeStamp;
		return stat;
	}

	void NoteTool (FStringView Tool, FStringView Importer)
	{
		if (ToolsMet.emplace(Tool).second)
		{
			ToolsToTell.emplace_back(Tool);
		}
		ToolImporters[FString(Tool)].emplace(Importer);
	}

	// The tool Importer runs (empty for none), asked once per importer name.
	[[nodiscard]] FStringView ToolOf (FStringView Importer)
	{
		for (const auto& [name, tool] : ImporterTools)
		{
			if (name.View() == Importer)
			{
				return tool.View();
			}
		}
		const SImporterDesc* const importer = FindImporter(Importer);
		ImporterTools.emplace_back(
			FString(Importer), importer != nullptr ? FString(GetExternalTool(*importer)) : FString());
		return ImporterTools.back().second.View();
	}

	/**
	 * Whether the record Id a change set names was made by an importer that runs a tool: its importer by id (one lookup and
	 * the interned name, ToolOf's cache), never its stored file - FindStoredFile walks the record's sub-entries for its
	 * pending tags and stubs, which a commit of thousands of records of importers without a tool must not pay for each.
	 */
	[[nodiscard]] bool IsOfToolImporter (const CRegistryView& View, const SAssetId& Id)
	{
		const std::optional<SRecordId> record = View.Find(MakeAssetId64(Id));
		return record.has_value() && !ToolOf(View.GetImporterName(*record)).IsEmpty();
	}

	// Tool's availability and unavailable reason now (GetStatus: located already, never a locate again), compared with the
	// ones last seen: a change of either is kept for DrainToolsChanged - a tool missing for another reason (another bad
	// location: unavailable-2) has its records analyzed again too, so their IMP010 text follows. Returns the availability.
	bool Observe (FStringView Tool)
	{
		SToolStatus status = CExternalTools::Get().GetStatus(Tool);
		SToolSeen now { status.bAvailable, status.bAvailable ? FString() : std::move(status.Reason) };
		const auto [it, bNew] = ToolSeen.try_emplace(FString(Tool), now);
		if (!bNew && (it->second.bAvailable != now.bAvailable || it->second.Reason != now.Reason))
		{
			it->second = std::move(now);
			if (std::find(ToolsChanged.begin(), ToolsChanged.end(), it->first) == ToolsChanged.end())
			{
				ToolsChanged.push_back(it->first);
			}
		}
		return it->second.bAvailable;
	}

	/**
	 * Decision 38 for one committed record of a tool importer: a status of the tool's other availability - ImporterUnavailable
	 * while the tool is available, Analyzed while it is missing (analyzed on a worker before a Reconfigure or a start failure
	 * it commits after, or adopted from a snapshot) - asks the record's re-analysis, once per stat. An AnalyzeFailed record
	 * failed for its own bytes (Model.Blender reads the header first) and stays.
	 */
	void Reconcile (uint64 Id, const SStoredFile& Stored, bool bAvailable, FStringView MountPath)
	{
		const bool bOtherAvailability = (bAvailable && Stored.ImportStatus == EImportStatus::ImporterUnavailable)
			|| (!bAvailable && Stored.ImportStatus == EImportStatus::Analyzed);
		if (!bOtherAvailability)
		{
			Reconciling.erase(Id);
			return;
		}
		const SAskedStat stat = StatOf(Stored);
		const auto [it, bNew] = Reconciling.try_emplace(Id, stat);
		if (!bNew && it->second == stat)
		{
			return;   // asked under this stat already, and its re-analysis kept the status: asked again when the stat moves
		}
		it->second = stat;
		Counters.Reconciled += Registry.RequestAnalyze(MountPath) ? 1u : 0u;
	}

	// A record the registry no longer holds.
	void Forget (uint64 Id)
	{
		Progress += Entries.erase(Id) != 0u ? 1u : 0u;
		Reconciling.erase(Id);
		InputStats.erase(Id);
		Service.ForgetLabelExport(SAssetId64 { Id });
	}

	/**
	 * A tool record whose input changed is asked to analyze again (NoteInputChange, NoteInputRemoved): asked under its
	 * current stat, and its entry, when it waits no more under that stat (Done: its export failed, or its re-analysis found
	 * no labels), asked again - the input's edit is what a new export can answer (the XF3 review's label lens 1: a library
	 * saved right after the export, a missing input created), and the file's own stat did not move to say so.
	 */
	void AskReader (FStringView ReaderPath, uint64 ReaderId)
	{
		Counters.InputsChanged += Registry.RequestAnalyze(ReaderPath) ? 1u : 0u;
		if (const auto entry = Entries.find(ReaderId);
			entry != Entries.end() && entry->second.State == EPendingState::Done)
		{
			entry->second.State = EPendingState::NotAsked;
			entry->second.bStale = false;
			++Progress;
		}
	}

	/**
	 * The XF3 review's Codex 6, a removed input, or one that moved: no reference to its place leads to it now, so each
	 * tool record whose last commit here read it (ReadersOf) is asked again - its label index entry's stamp check then misses,
	 * and the export without the input gives its labels.
	 */
	void NoteInputRemoved (uint64 Id)
	{
		const auto readers = ReadersOf.find(Id);
		if (readers == ReadersOf.end())
		{
			return;
		}
		const std::set<FString> paths = std::move(readers->second);
		ReadersOf.erase(readers);
		const CRegistryView& view = Registry.Live();
		for (const FString& path : paths)
		{
			const std::optional<SStoredFile> stored = FindStoredFile(view, path.View());
			AskReader(
				path.View(),
				stored && stored->Record.IsValid() ? MakeAssetId64(SAssetId { stored->Guid, 0u }).Value : 0u);
		}
	}

	/**
	 * The XF3 review's Codex 6, a companion: a tool record's export read a file no importer claims (a cache, a sequence frame)
	 * - its record's companion - and that file's edit commits its file row alone, which changes no record, so neither the
	 * change set nor the record ring names an owner to ask. The registry's companion ring does (ForEachCompanionChangeSince,
	 * the window since the last change set, as the catalog reads it): each tool record whose last commit here named the file
	 * (CompanionReaders) is asked again. Read before the change set's own records, so a record's first commit with its
	 * companions asks nothing for them. A window that ring cannot list analyzes every tool record again.
	 */
	void NoteCompanionChanges (uint64 Seen)
	{
		if (CompanionReaders.empty())
		{
			return;
		}
		std::vector<FString> readers;
		const bool bListed = Registry.ForEachCompanionChangeSince(Seen, [&] (FStringView Path)
		{
			if (const auto it = CompanionReaders.find(HashPortable(Path)); it != CompanionReaders.end())
			{
				for (const FString& reader : it->second)
				{
					if (std::find(readers.begin(), readers.end(), reader) == readers.end())
					{
						readers.push_back(reader);
					}
				}
			}
		});
		if (!bListed)
		{
			RecheckAll();
			return;
		}
		const CRegistryView& view = Registry.Live();
		for (const FString& reader : readers)
		{
			const std::optional<SStoredFile> stored = FindStoredFile(view, reader.View());
			AskReader(
				reader.View(),
				stored && stored->Record.IsValid() ? MakeAssetId64(SAssetId { stored->Guid, 0u }).Value : 0u);
		}
	}

	/**
	 * Every record of each tool importer met analyzed again, as ResolveNow does before a build - a header read and its inputs'
	 * stats each, never the tool - when the registry cannot say which inputs changed or went (a window its rings cannot list:
	 * an overflow, a compaction, an adopted image); and the next commit of any input asks its readers again.
	 */
	void RecheckAll ()
	{
		for (const auto& [tool, importers] : ToolImporters)
		{
			for (const FString& importer : importers)
			{
				Counters.InputsChanged += Registry.RequestAnalyzeImporter(importer.View());
			}
		}
		InputStats.clear();
	}

	// The inputs the tool record Record reads through an upstream edge (NoteInputChange's edges), noted in ReadersOf, and its
	// companions, in CompanionReaders.
	void NoteReads (const CRegistryView& View, SRecordId Record, FStringView MountPath)
	{
		View.ForEachCompanion(
			Record, [&] (FStringView Path) { CompanionReaders[HashPortable(Path)].emplace(MountPath); });
		View.ForEachDependency(
			Record, EDepFlags::Build | EDepFlags::Declared, EDepFlags::Path, [&] (const SDependencyView& Edge)
		{
			if (Edge.FromSub == 0u && Edge.To.IsValid())
			{
				ReadersOf[MakeAssetId64(SAssetId { Edge.TargetId.Guid, 0u }).Value].emplace(MountPath);
			}
		});
	}

	/**
	 * The cross-piece review's labels-2, in a live host: decision 28's "verify locally" - the label index entry's stamps of the
	 * inputs an export read - runs only when the tool importer's record is analyzed, and nothing analyzed it when one of its
	 * inputs changed, so a library's edit left a model nobody holds with the labels of the library it read before (a held
	 * one reloads through the catalog, whose build exports it again). Now a committed record that a tool importer's record
	 * reads - an upstream edge (Build | Declared, no Path; Model.Blender's "Blender.Inputs.<n>": a linked .blend, a texture
	 * whose pixels entered the export) from that record - asks the reader's re-analysis, once per stat of the input's file:
	 * a changed input is a miss, LabelsPending, which this resolver then exports. A pass-through image's source is a Path edge,
	 * whose content never changes the labels, and asks nothing; a re-analysis that leaves the input's file as it was asks
	 * nothing again, so records that read each other never ask in a loop. One referencer lookup per changed record, and
	 * nothing while the commits brought no record of a tool importer. A companion (a cache no importer claims) changes no
	 * record, so its edit is not seen here but through the companion ring (NoteCompanionChanges).
	 */
	void NoteInputChange (const CRegistryView& View, const SAssetId& Id, FStringView MountPath)
	{
		if (ToolsMet.empty())
		{
			return;
		}
		const std::optional<SRecordId> record = View.Find(MakeAssetId64(Id));
		if (!record)
		{
			return;
		}
		std::vector<std::pair<FString, uint64>> readers;   // mount path, asset id64
		View.ForEachReferencer(
			*record, EDepFlags::Build | EDepFlags::Declared, EDepFlags::Path, [&] (const SDependencyView& Edge)
		{
			SAssetData from;
			const auto isReader = [&from] (const std::pair<FString, uint64>& Reader)
			{
				return Reader.first == from.MountPath;
			};
			if (Edge.FromSub == 0u && !ToolOf(View.GetImporterName(Edge.From)).IsEmpty()
				&& View.GetRecord(Edge.From, from)
				&& std::find_if(readers.begin(), readers.end(), isReader) == readers.end())
			{
				readers.emplace_back(std::move(from.MountPath), from.Id64.Value);
			}
		});
		SFileData file;
		const std::optional<uint32> row = readers.empty() ? std::nullopt : View.FindFileExact(MountPath);
		if (!row || !View.GetFile(*row, file))
		{
			return;
		}
		SAskedStat stat;
		stat.Size = file.Size;
		stat.MTime = file.MTime;
		stat.Identity = file.Identity;
		const auto [it, bNew] = InputStats.try_emplace(MakeAssetId64(Id).Value, stat);
		if (!bNew && it->second == stat)
		{
			return;   // its readers were asked under this stat already
		}
		it->second = stat;
		for (const auto& [reader, readerId] : readers)
		{
			AskReader(reader.View(), readerId);
		}
	}

	// The record at MountPath as the live view holds it now: reconciled with its tool's availability, and held while it is
	// LabelsPending and its tool is available, dropped otherwise.
	void Update (FStringView MountPath)
	{
		const CRegistryView& view = Registry.Live();
		const std::optional<SStoredFile> stored = FindStoredFile(view, MountPath);
		if (!stored || !stored->Record.IsValid())
		{
			return;
		}
		const FStringView tool = ToolOf(stored->Importer);
		if (tool.IsEmpty())
		{
			return;
		}
		NoteTool(tool, stored->Importer);
		const uint64 id = MakeAssetId64(SAssetId { stored->Guid, 0u }).Value;
		NoteReads(view, stored->Record, MountPath);
		const bool bAvailable = Observe(tool);
		Reconcile(id, *stored, bAvailable, MountPath);
		if (!HasAnyFlags(stored->Flags, ERecordFlags::LabelsPending))
		{
			// Its labels were found: the export they came from no longer judges its plans (N1), so a later pending state at the
			// same stat - an input's edit, a library removed - waits for the export that state asks for.
			Service.ForgetLabelExport(SAssetId64 { id });
		}
		if (!HasAnyFlags(stored->Flags, ERecordFlags::LabelsPending) || !bAvailable)
		{
			if (Entries.erase(id) != 0u)
			{
				++Progress;   // it has its labels (or its tool went: Reconcile asked its re-analysis, ImporterUnavailable then)
			}
			return;
		}
		const SAskedStat stat = StatOf(*stored);
		const auto [it, bNew] = Entries.try_emplace(id);
		SEntry& entry = it->second;
		// The labels of an export are kept under the place where the file was, and an export of a file that is gone from there
		// fails: a file that moved is asked for again, like one that changed.
		const bool bMoved = !bNew && !entry.MountPath.Equals<ESearchCase::IgnoreCase>(MountPath);
		entry.MountPath = FString(MountPath);
		entry.Tool = FString(tool);
		if (bNew || bMoved || !(entry.Stat == stat))
		{
			entry.Stat = stat;
			if (!bNew && entry.State == EPendingState::Asked)
			{
				// Saved again while its export runs: an ask now would join that run (EnsureTranslate escalates the request still
				// open), whose answer is the earlier stat's. The hook's answer re-arms it, and the ask after it plans the new
				// stat (EnsureTranslate's answer is dated by the oldest plan its run rests on, S0-9).
				entry.bStale = true;
			}
			else
			{
				entry.State = EPendingState::NotAsked;
				entry.bStale = false;
			}
			++Progress;
		}
		else if (entry.State == EPendingState::Exported && Service.IsLabelExportStale(SAssetId64 { id }))
		{
			// The re-analysis after its export committed without its labels, and an input that export read changed since (saved
			// between the export's read and the re-analysis's stat, or a missing one created): the labels it wrote are the old
			// input's, so it is asked again, not warned of (the XF3 review's label lens 1) - the new export reads the input as it
			// is now.
			entry.State = EPendingState::NotAsked;
			entry.bStale = false;
			++Progress;
		}
		else if (entry.State == EPendingState::Exported)
		{
			// The re-analysis after its export committed, and the label index still had no entry for this stat (a key the
			// export wrote under another stat, an evicted record): one export per stat, so it waits no more. Said once, naming
			// the file (the cross-piece review's N1): its plans fail with the same words (the build service's MakePlan), and
			// AssetTool's build counts it a failure.
			entry.State = EPendingState::Done;
			++Progress;
			++Counters.LabelsNotFound;
			log::Warning(
				log::Assets,
				"{}: its export succeeded but its labels were not found by its re-analysis; it is exported again when "
				"the file or its settings change",
				MountPath);
		}
	}

	// Every record of a tool importer, once: when the registry's change ring cannot list what changed (a snapshot adopted, a
	// compaction, an overflow). Whether an importer runs a tool is asked once per importer, by its interned name.
	void UpdateAll ()
	{
		const CRegistryView& view = Registry.Live();
		std::vector<std::pair<const char*, bool>> toolImporters;
		std::vector<FString> paths;
		view.ForEachRecord([&] (SRecordId Record)
		{
			const FStringView importerName = view.GetImporterName(Record);
			auto known = std::find_if(
				toolImporters.begin(), toolImporters.end(), [&importerName] (const std::pair<const char*, bool>& Known)
			{
				return Known.first == importerName.GetData();
			});
			if (known == toolImporters.end())
			{
				const SImporterDesc* const importer = FindImporter(importerName);
				known = toolImporters.insert(
					toolImporters.end(),
					std::pair<const char*, bool>(
						importerName.GetData(), importer != nullptr && !GetExternalTool(*importer).IsEmpty()));
			}
			SAssetData data;
			if (known->second && view.GetRecord(Record, data))
			{
				paths.push_back(std::move(data.MountPath));
			}
		});
		// Held records the walk no longer finds (removed while the ring could not say) go.
		for (auto it = Entries.begin(); it != Entries.end();)
		{
			const std::optional<SRecordId> record = view.Find(SAssetId64 { it->first });
			it = record.has_value() ? std::next(it) : Entries.erase(it);
		}
		std::erase_if(
			Reconciling,
			[&view] (const auto& Reconciled) { return !view.Find(SAssetId64 { Reconciled.first }).has_value(); });
		std::erase_if(
			InputStats, [&view] (const auto& Input) { return !view.Find(SAssetId64 { Input.first }).has_value(); });
		for (const FString& path : paths)
		{
			Update(path.View());
		}
	}

	// Id went from a path: removed, or moved, which is told as a removal too where a scan had found it at its new place before.
	void OnGone (const CRegistryView& View, const SAssetId& Id)
	{
		const uint64 id = MakeAssetId64(Id).Value;
		const std::optional<SRecordId> record = View.Find(Id);
		if (const auto it = Entries.find(id); record.has_value() && it != Entries.end())
		{
			// The asset is still there, and what it waits for too. While it was at both places, the export may have been asked for
			// at the one that is gone now, and failed or will: asked again.
			it->second.bStale = it->second.State == EPendingState::Asked;
			it->second.State = it->second.bStale ? EPendingState::Asked : EPendingState::NotAsked;
			++Progress;
			if (SAssetData data; View.GetRecord(*record, data))
			{
				Update(data.MountPath);
			}
		}
		else if (!record.has_value())
		{
			Forget(id);
		}
		// An input that is gone from where its readers look for it. Back there later, it is a new one to them.
		NoteInputRemoved(id);
		InputStats.erase(id);
	}

	void OnCommit (const SAssetChangeSet& Changes)
	{
		const uint64 seen = std::exchange(SeenRevision, Changes.Revision);
		if (Changes.bRefreshAll)
		{
			// Either the ring cannot list the window, or no record changed in it (file rows, problems): the ring, asked for this
			// resolver's own window, tells the two apart, so only the first walks every record.
			std::vector<SRecordChange> window;
			if (!Registry.ForEachChangeSince(
				seen, [&window] (const SRecordChange& Change) { window.push_back(Change); }))
			{
				UpdateAll();
				// The XF3 review's label lens 3: nor can it say which inputs changed or went (NoteInputChange,
				// NoteInputRemoved, NoteCompanionChanges): every tool record is analyzed again.
				RecheckAll();
				return;
			}
			NoteCompanionChanges(seen);
			const CRegistryView& view = Registry.Live();
			for (const SRecordChange& change : window)
			{
				if (change.Kind == ERecordChange::Removed)
				{
					OnGone(view, change.Id);
					continue;
				}
				if (IsOfToolImporter(view, change.Id))
				{
					Update(change.MountPath.View());
				}
				NoteInputChange(view, change.Id, change.MountPath.View());
			}
			return;
		}
		NoteCompanionChanges(seen);
		const CRegistryView& view = Registry.Live();
		for (const std::vector<SAssetChange>* list : { &Changes.Removed, &Changes.Moved })
		{
			for (const SAssetChange& gone : *list)
			{
				OnGone(view, gone.Id);
			}
		}
		for (const std::vector<SAssetChange>* list : { &Changes.Added, &Changes.Moved, &Changes.Modified })
		{
			for (const SAssetChange& change : *list)
			{
				if (IsOfToolImporter(view, change.Id))
				{
					Update(change.MountPath.View());
				}
				NoteInputChange(view, change.Id, change.MountPath.View());
			}
		}
	}

	void OnTranslateReady (SAssetId64 Record, EEnsureResult Result)
	{
		const auto it = Entries.find(Record.Value);
		if (it != Entries.end() && it->second.bStale)
		{
			// The export of an earlier stat of the file: neither its failure nor its labels are the file's now. Asked again at
			// the next Tick, under the stat it has now.
			++(Result == EEnsureResult::Ready ? Counters.Ready : Counters.Failed);
			it->second.bStale = false;
			it->second.State = EPendingState::NotAsked;
			++Progress;
			return;
		}
		if (Result != EEnsureResult::Ready)
		{
			++Counters.Failed;
			if (it != Entries.end())
			{
				it->second.State = EPendingState::Done;   // its stat is recorded: asked again only when it changes
				++Progress;
			}
			return;
		}
		++Counters.Ready;
		// Whoever asked for the export (this resolver, a load's escalation, a cook): the label index holds its labels now
		// (decision 29), so the file is analyzed again - a pending record gets them, a labelled one a changed label.
		const CRegistryView& view = Registry.Live();
		const std::optional<SRecordId> record = view.Find(Record);
		SAssetData data;
		const bool bAsked =
			record.has_value() && view.GetRecord(*record, data) && Registry.RequestAnalyze(data.MountPath.View());
		Counters.Reanalyzed += bAsked ? 1u : 0u;
		if (it != Entries.end())
		{
			it->second.State = bAsked ? EPendingState::Exported : EPendingState::Done;
			++Progress;
		}
	}

	/**
	 * Each held record not asked under its current stat is asked; one asked already is asked again, every Tick until the
	 * hook tells of its export. EnsureTranslate escalates a request still open (at Background: nothing) and plans again one
	 * that ended without a commit the hook is told of - a request a module barrier cancelled (the scheduler's Gate, then
	 * AbortRunning), a Quiesce - or that could not be planned yet, so no record waits for an export nobody runs. Only the
	 * records in flight are asked: a few per Tick, never a poll over the registry.
	 */
	void Tick ()
	{
		for (auto& [id, entry] : Entries)
		{
			// A tool that went since the record's commit (a Reconfigure, a start failure) is asked nothing: the availability
			// watch analyzes the record again, and that commit drops it.
			if ((entry.State != EPendingState::NotAsked && entry.State != EPendingState::Asked)
				|| !CExternalTools::Get().GetStatus(entry.Tool.View()).bAvailable)
			{
				continue;
			}
			if (entry.State == EPendingState::NotAsked)
			{
				entry.State = EPendingState::Asked;
				++Counters.Asked;
				++Progress;
			}
			const EEnsureResult result = Service.EnsureTranslate(SAssetId64 { id }, EBuildPriority::Background);
			if (entry.State != EPendingState::Asked)
			{
				continue;   // the hook told of it inside the call (EnsureTranslate commits what finished first)
			}
			if (result == EEnsureResult::Failed)
			{
				++Counters.Failed;
				entry.State = EPendingState::Done;   // no Translate step, a quiesced service: nothing to wait for
				entry.bStale = false;
				++Progress;
			}
			else if (result == EEnsureResult::Ready)
			{
				// Settled with no hook told of it here (the hook told whoever asked then): its labels are in the index, so
				// analyze again.
				entry.State =
					Registry.RequestAnalyze(entry.MountPath.View()) ? EPendingState::Exported : EPendingState::Done;
				Counters.Reanalyzed += entry.State == EPendingState::Exported ? 1u : 0u;
				entry.bStale = false;
				++Progress;
			}
		}
	}

	[[nodiscard]] bool IsWaiting (EPendingState State) const noexcept { return State != EPendingState::Done; }

	[[nodiscard]] uint32 CountWaiting () const noexcept
	{
		uint32 count = 0u;
		for (const auto& [id, entry] : Entries)
		{
			count += IsWaiting(entry.State) ? 1u : 0u;
		}
		return count;
	}

	[[nodiscard]] bool AnyIn (EPendingState State) const noexcept
	{
		for (const auto& [id, entry] : Entries)
		{
			if (entry.State == State)
			{
				return true;
			}
		}
		return false;
	}
};


CPendingLabels::CPendingLabels (CAssetRegistry& Registry, CBuildService& Service)
	: Impl(std::make_unique<SImpl>(Registry, Service))
{
	SImpl* const impl = Impl.get();
	Impl->Subscription =
		Registry.OnAssetsChanged().Add([impl] (const SAssetChangeSet& Changes) { impl->OnCommit(Changes); });
	Service.SetTranslateReadyHook([impl] (SAssetId64 Record, EEnsureResult Result)
	{
		impl->OnTranslateReady(Record, Result);
	});
	// What the registry holds already (a snapshot adopted, an initial scan committed before this resolver was made).
	Impl->SeenRevision = Registry.GetRevision();
	Impl->UpdateAll();
}

CPendingLabels::~CPendingLabels ()
{
	Impl->Service.SetTranslateReadyHook(nullptr);
	(void)Impl->Registry.OnAssetsChanged().Remove(Impl->Subscription);
}

void CPendingLabels::OnCommit (const SAssetChangeSet& Changes)
{
	Impl->OnCommit(Changes);
}

void CPendingLabels::Tick ()
{
	Impl->Tick();
}

bool CPendingLabels::ResolveNow (double TimeoutSeconds)
{
	SImpl& impl = *Impl;
	const bool bDeadline = TimeoutSeconds >= 0.0;
	const uint64 deadline = bDeadline ? platform::MakeDeadline(TimeoutSeconds) : 0u;
	const auto remaining = [&] () -> double
	{
		if (!bDeadline)
		{
			return -1.0;
		}
		const uint64 now = platform::ReadTimestamp();
		return now >= deadline ? 0.0 : platform::TimestampToSeconds(deadline - now);
	};
	// The cross-piece review's labels-2: decision 28's "verify locally" (the label index entry's stamps of the inputs an export
	// read) runs only when a tool importer's record is analyzed, and a record adopted from a snapshot whose own file did not
	// change takes the scan's fast path whatever happened to its inputs, so a library edited since kept the labels of the
	// library it read before and a build or a cook planned sub-assets from them. Every record of each tool importer met is
	// analyzed again first (RequestAnalyzeImporter: a header read and its inputs' stats, never the tool), and the registry's
	// wait commits them (no path: the wait alone): an input changed since its export is a miss, LabelsPending, which this
	// resolution then exports and analyzes again.
	uint32 rechecked = 0u;
	for (const auto& [tool, importers] : impl.ToolImporters)
	{
		for (const FString& importer : importers)
		{
			rechecked += impl.Registry.RequestAnalyzeImporter(importer.View());
		}
	}
	impl.Counters.Rechecked += rechecked;
	if (rechecked != 0u && !impl.Registry.ScanPathsSynchronous(std::span<const FString>(), remaining()))
	{
		// The re-check did not commit within the time (the XF3 review's Codex 7): a record it has not analyzed yet may still
		// carry labels its inputs' edits made stale, so the resolution is not done, whatever waits now.
		impl.UpdateAll();
		return false;
	}
	impl.UpdateAll();
	uint32 idleRounds = 0u;
	for (;;)
	{
		// Asks every record not asked yet, and again every one still asked (an export cancelled without a commit is planned
		// again here).
		impl.Tick();
		if (impl.CountWaiting() == 0u)
		{
			return true;
		}
		if (bDeadline && remaining() <= 0.0)
		{
			return false;
		}
		const uint64 before = impl.Progress;
		// The exports asked for: the build service's pump, until a commit tells the hook (it runs inside the pump), or no
		// request is open any more.
		if (impl.AnyIn(EPendingState::Asked))
		{
			(void)impl.Service.PumpUntil([&] { return impl.Progress != before; }, remaining());
		}
		// The re-analyses the hook asked for: the registry's own wait, until each is committed (OnCommit moves them on).
		std::vector<FString> exported;
		for (const auto& [id, entry] : impl.Entries)
		{
			if (entry.State == EPendingState::Exported)
			{
				exported.push_back(entry.MountPath);
			}
		}
		if (!exported.empty())
		{
			(void)impl.Registry.ScanPathsSynchronous(exported, remaining());
		}
		if (impl.Progress != before)
		{
			idleRounds = 0u;
			continue;
		}
		// Nothing moved and no request is open (the pump returns early only then, or at the deadline, checked above): an
		// export ended without a commit the hook saw - cancelled - and the next round's Tick plans it again. A second such
		// round in a row means the asks make no request (an id the service cannot plan yet) and the re-analyses commit
		// nothing new: what still waits under its stat is given up, so the wait ends.
		if (++idleRounds < 2u)
		{
			continue;
		}
		for (auto& [id, entry] : impl.Entries)
		{
			if (entry.State == EPendingState::Asked || entry.State == EPendingState::Exported)
			{
				impl.Counters.Failed += entry.State == EPendingState::Asked ? 1u : 0u;
				entry.State = EPendingState::Done;
				entry.bStale = false;
				++impl.Progress;
			}
		}
		return impl.CountWaiting() == 0u;
	}
}

void CPendingLabels::ObserveTools ()
{
	std::vector<FString> tools;
	for (const auto& [tool, seen] : Impl->ToolSeen)
	{
		tools.push_back(tool);
	}
	for (const FString& tool : tools)
	{
		(void)Impl->Observe(tool.View());
	}
}

void CPendingLabels::DrainToolsChanged (TFunctionRef<void(FStringView Tool, bool bAvailable)> Visit)
{
	std::vector<FString> tools = std::move(Impl->ToolsChanged);
	Impl->ToolsChanged.clear();
	for (const FString& tool : tools)
	{
		const auto it = Impl->ToolSeen.find(tool);
		Visit(tool.View(), it != Impl->ToolSeen.end() && it->second.bAvailable);
	}
}

std::vector<FString> CPendingLabels::GetImportersOf (FStringView Tool) const
{
	const auto it = Impl->ToolImporters.find(FString(Tool));
	return it != Impl->ToolImporters.end()
		? std::vector<FString>(it->second.begin(), it->second.end())
		: std::vector<FString>();
}

uint32 CPendingLabels::GetWaitingCount () const
{
	return Impl->CountWaiting();
}

SPendingLabelsCounters CPendingLabels::GetCounters () const
{
	return Impl->Counters;
}

void CPendingLabels::DrainToolsMet (TFunctionRef<void(FStringView Tool)> Visit)
{
	std::vector<FString> tools = std::move(Impl->ToolsToTell);
	Impl->ToolsToTell.clear();
	for (const FString& tool : tools)
	{
		Visit(tool.View());
	}
}
}
