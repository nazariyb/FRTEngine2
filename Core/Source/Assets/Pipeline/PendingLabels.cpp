#include "Assets/Pipeline/PendingLabels.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Tools/ExternalTools.h"
#include "Functional/MulticastDelegate.h"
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
	NotAsked,     // Tick asks it
	Asked,        // its export runs: the hook tells
	Exported,     // its export committed Ready and its re-analysis was asked for: the next commit of the record tells
	Done,         // nothing more under this stat: its export failed, or its re-analysis still found no labels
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
	};

	CAssetRegistry& Registry;
	CBuildService& Service;
	SDelegateHandle Subscription;
	std::map<uint64, SEntry> Entries;        // by the record's id64; ordered, so Tick asks in a stable order
	std::set<FString> ToolsMet;              // every tool a commit brought, once each
	std::map<FString, std::set<FString>> ToolImporters;   // each tool's importers, as the commits brought their records
	// Each importer name a commit brought, with the tool its importer runs (empty: none, or no such importer): looked up once
	// per name, so a commit of thousands of records of importers without a tool costs a compare each.
	std::vector<std::pair<FString, FString>> ImporterTools;
	std::vector<FString> ToolsToTell;        // ... not drained yet
	SPendingLabelsCounters Counters;
	uint64 Progress = 0u;                    // bumps whenever an entry moves on (ResolveNow's wait)
	uint64 SeenRevision = 0u;                // the registry revision the last change set brought this resolver to

	SImpl (CAssetRegistry& InRegistry, CBuildService& InService)
		: Registry(InRegistry), Service(InService)
	{
	}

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
		ImporterTools.emplace_back(FString(Importer), importer != nullptr ? FString(GetExternalTool(*importer)) : FString());
		return ImporterTools.back().second.View();
	}

	// The record at MountPath as the live view holds it now: held while it is LabelsPending and its tool is available,
	// dropped otherwise.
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
		if (!HasAnyFlags(stored->Flags, ERecordFlags::LabelsPending) || !CExternalTools::Get().GetStatus(tool).bAvailable)
		{
			if (Entries.erase(id) != 0u)
			{
				++Progress;   // it has its labels (or its tool went: the availability watch brings it back)
			}
			return;
		}
		const SAskedStat stat = StatOf(*stored);
		const auto [it, bNew] = Entries.try_emplace(id);
		SEntry& entry = it->second;
		entry.MountPath = FString(MountPath);
		entry.Tool = FString(tool);
		if (bNew || !(entry.Stat == stat))
		{
			entry.Stat = stat;
			entry.State = EPendingState::NotAsked;
			++Progress;
		}
		else if (entry.State == EPendingState::Exported)
		{
			// The re-analysis after its export committed, and the label index still had no entry for this stat (a key the
			// export wrote under another stat, an evicted record): one export per stat, so it waits no more.
			entry.State = EPendingState::Done;
			++Progress;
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
			auto known = std::find_if(toolImporters.begin(), toolImporters.end(),
				[&importerName] (const std::pair<const char*, bool>& Known) { return Known.first == importerName.GetData(); });
			if (known == toolImporters.end())
			{
				const SImporterDesc* const importer = FindImporter(importerName);
				known = toolImporters.insert(toolImporters.end(),
					std::pair<const char*, bool>(importerName.GetData(), importer != nullptr && !GetExternalTool(*importer).IsEmpty()));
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
		for (const FString& path : paths)
		{
			Update(path.View());
		}
	}

	void OnCommit (const SAssetChangeSet& Changes)
	{
		const uint64 seen = std::exchange(SeenRevision, Changes.Revision);
		if (Changes.bRefreshAll)
		{
			// Either the ring cannot list the window, or no record changed in it (file rows, problems): the ring, asked for this
			// resolver's own window, tells the two apart, so only the first walks every record.
			std::vector<SRecordChange> window;
			if (!Registry.ForEachChangeSince(seen, [&window] (const SRecordChange& Change) { window.push_back(Change); }))
			{
				UpdateAll();
				return;
			}
			for (const SRecordChange& change : window)
			{
				if (change.Kind == ERecordChange::Removed)
				{
					Progress += Entries.erase(MakeAssetId64(change.Id).Value) != 0u ? 1u : 0u;
				}
				else
				{
					Update(change.MountPath.View());
				}
			}
			return;
		}
		for (const SAssetChange& removed : Changes.Removed)
		{
			if (Entries.erase(MakeAssetId64(removed.Id).Value) != 0u)
			{
				++Progress;
			}
		}
		for (const std::vector<SAssetChange>* list : { &Changes.Added, &Changes.Moved, &Changes.Modified })
		{
			for (const SAssetChange& change : *list)
			{
				Update(change.MountPath.View());
			}
		}
	}

	void OnTranslateReady (SAssetId64 Record, EEnsureResult Result)
	{
		const auto it = Entries.find(Record.Value);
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
		const bool bAsked = record.has_value() && view.GetRecord(*record, data) && Registry.RequestAnalyze(data.MountPath.View());
		Counters.Reanalyzed += bAsked ? 1u : 0u;
		if (it != Entries.end())
		{
			it->second.State = bAsked ? EPendingState::Exported : EPendingState::Done;
			++Progress;
		}
	}

	void Tick ()
	{
		for (auto& [id, entry] : Entries)
		{
			// A tool that went since the record's commit (a Reconfigure, a start failure) is asked nothing: the availability
			// watch analyzes the record again, and that commit drops it.
			if (entry.State != EPendingState::NotAsked || !CExternalTools::Get().GetStatus(entry.Tool.View()).bAvailable)
			{
				continue;
			}
			entry.State = EPendingState::Asked;
			++Counters.Asked;
			++Progress;
			const EEnsureResult result = Service.EnsureTranslate(SAssetId64 { id }, EBuildPriority::Background);
			if (result == EEnsureResult::Failed && entry.State == EPendingState::Asked)
			{
				++Counters.Failed;
				entry.State = EPendingState::Done;   // no Translate step, a quiesced service: nothing to wait for
			}
			else if (result == EEnsureResult::Ready && entry.State == EPendingState::Asked)
			{
				// Settled before this ask (the hook told whoever asked then): its labels are in the index, so analyze again.
				entry.State = Registry.RequestAnalyze(entry.MountPath.View()) ? EPendingState::Exported : EPendingState::Done;
				Counters.Reanalyzed += entry.State == EPendingState::Exported ? 1u : 0u;
			}
		}
	}

	[[nodiscard]] bool IsWaiting (EPendingState State) const noexcept
	{
		return State != EPendingState::Done;
	}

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
	Impl->Subscription = Registry.OnAssetsChanged().Add([impl] (const SAssetChangeSet& Changes) { impl->OnCommit(Changes); });
	Service.SetTranslateReadyHook([impl] (SAssetId64 Record, EEnsureResult Result) { impl->OnTranslateReady(Record, Result); });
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
	impl.UpdateAll();
	for (;;)
	{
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
		// The exports asked for: the build service's pump, until a commit tells the hook (it runs inside the pump).
		bool bOpen = false;
		if (impl.AnyIn(EPendingState::Asked))
		{
			bOpen = impl.Service.PumpUntil([&] { return impl.Progress != before; }, remaining());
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
			continue;
		}
		// Nothing moved: an export that ended without a commit the hook saw (cancelled, the service quiesced). Its answer, once;
		// a request still open goes on, one that never runs fails, so the wait ends.
		for (auto& [id, entry] : impl.Entries)
		{
			if (entry.State != EPendingState::Asked)
			{
				continue;
			}
			const EEnsureResult result = impl.Service.EnsureTranslate(SAssetId64 { id }, EBuildPriority::Background);
			if (result == EEnsureResult::Building && bOpen)
			{
				continue;
			}
			entry.State = EPendingState::Done;
			++impl.Progress;
			if (result != EEnsureResult::Ready)
			{
				++impl.Counters.Failed;
			}
		}
		if (impl.Progress == before)
		{
			return impl.CountWaiting() == 0u;
		}
	}
}

std::vector<FString> CPendingLabels::GetImportersOf (FStringView Tool) const
{
	const auto it = Impl->ToolImporters.find(FString(Tool));
	return it != Impl->ToolImporters.end() ? std::vector<FString>(it->second.begin(), it->second.end()) : std::vector<FString>();
}

uint32 CPendingLabels::GetWaitingCount () const
{
	return Impl->CountWaiting();
}

SPendingLabelsCounters CPendingLabels::GetCounters () const
{
	return Impl->Counters;
}

void CPendingLabels::DrainToolsMet (TFunctionRef<void (FStringView Tool)> Visit)
{
	std::vector<FString> tools = std::move(Impl->ToolsToTell);
	Impl->ToolsToTell.clear();
	for (const FString& tool : tools)
	{
		Visit(tool.View());
	}
}
}
