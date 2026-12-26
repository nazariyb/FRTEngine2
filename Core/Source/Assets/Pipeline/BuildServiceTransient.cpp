#include "Assets/Pipeline/BuildServiceImpl.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Editing/DocumentSnapshot.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Registry/RegistryRecords.h"


namespace frt::assets
{
namespace build_service
{
bool StillDecodes (const SUnsavedPublication& Unsaved)
{
	for (const SKeySchema& schema : Unsaved.Schema)
	{
		const reflect::STypeInfo* const now = FindBoundType(schema.Name);
		if (now == nullptr || now->Schema.SchemaHashCook != schema.Record.SchemaHashCook
			|| (Unsaved.bRowType && now->Schema.LayoutHash != schema.Record.LayoutHash))
		{
			return false;
		}
	}
	return true;
}
}


bool CBuildService::SImpl::KeepsUnsaved (SAssetId64 Id, const SSourceFileStamp& Stamp) const
{
	const auto unsaved = Unsaved.find(Id);
	return unsaved != Unsaved.end() && unsaved->second.Stamp == Stamp && StillDecodes(unsaved->second);
}

bool CBuildService::SImpl::HasTransientUnderway (SAssetId64 Id) const
{
	const auto transient = Transients.find(Id);
	return transient != Transients.end()
		&& (transient->second.InFlightRevision != 0u || transient->second.PendingDocument != nullptr);
}

void CBuildService::SImpl::CommitTransientBlocks (
	SAssetId64 Id,
	SStepOutcome& Out,
	const SUnsavedPublication* UnsavedPublication)
{
	++Counters.TransientBuilds;
	if (Desc.ChunkSource != nullptr && Desc.ChunkSource->PublishTransient(Id, Out.Blocks))
	{
		++Counters.Publications;
	}
	Published.erase(Id);
	if (UnsavedPublication != nullptr)
	{
		Unsaved[Id] = *UnsavedPublication;
		Changed.insert(Id);   // a transient build published
	}
	else if (Unsaved.erase(Id) > 0u)
	{
		Changed.insert(Id);   // an unsaved transient dropped for the in-memory output of the changed file
	}
	Out.Blocks.clear();
}

void CBuildService::SImpl::CommitTransient (
	SAssetId64 Id,
	uint64 Revision,
	const FString& Key,
	const SBuildOutcome& Outcome)
{
	CommitUpstreamRuns();
	STransientState& transient = Transients[Id];
	if (transient.InFlightRevision == Revision)
	{
		transient.InFlightRevision = 0u;
		transient.InFlightRequest = 0u;
	}
	std::shared_ptr<const DocumentSnapshot_D> again;
	const auto runIt = Runs.find(Key);
	// A cancelled build may still be on its worker, which writes its outcome: nothing here reads it.
	if (runIt != Runs.end() && Outcome.Outcome != EBuildOutcome::Cancelled)
	{
		SStepOutcome& out = runIt->second->Outcome;
		Counters.Builds += out.BuildCount;
		// §7.9 for an unsaved edit: its build rests on the oldest plan it consumed - its own, a `base:` or a Translate step
		// planned before a registry commit that it joined while it ran (the outcome's stamp). Its publication serves until
		// the document's own file changes (decision 25), so nothing else would build the edit again over what that commit
		// changed. So when any registry commit landed since that plan, the build publishes nothing and records no failure,
		// and the same edit builds again now, its upstreams planned anew (the scheduler's Stamps); a newer pending edit goes
		// first (below). Only a build no commit overlapped publishes: never one over older inputs, and once per edit.
		const bool bOlder = Outcome.Stamp != 0u && Outcome.Stamp < Desc.Registry->GetRevision()
			&& Revision > transient.PublishedRevision;
		if (bOlder)
		{
			out.Blocks.clear();
			if (Outcome.Outcome == EBuildOutcome::Failed)
			{
				ApplyUpstreamRepairs();   // an upstream it found unreadable is rebuilt for the build again (M8 decision 2)
			}
			again = runIt->second->Plan.TransientDocument;
		}
		else if (Outcome.Outcome == EBuildOutcome::Succeeded && out.bSucceeded
			&& Revision > transient.PublishedRevision)
		{
			// The file's stamp now, not at the request: a save the registry committed meanwhile is already in it. The schema
			// is the plan's, which the builder ran with.
			const SStepPlan& plan = runIt->second->Plan;
			const SUnsavedPublication unsaved {
				plan.FileMountPath, ReadFileStamp(plan.FileMountPath), plan.KeyParts.Schema,
				plan.Asset.RowType != reflect::InvalidTypeId
			};
			CommitTransientBlocks(Id, out, &unsaved);
			transient.PublishedRevision = Revision;
			transient.Failure.Clear();
		}
		else if (Outcome.Outcome == EBuildOutcome::Failed)
		{
			++Counters.Failed;
			// Why, every line logged and kept for GetFailure: a build that failed only because an input failed has no line
			// of its own (it restarted for that input), so the scheduler's line and that input's own failure say it.
			transient.Failure = DescribeFailure(out.Entry.Diagnostics, Outcome.Diagnostics);
			for (const FStringView line : transient.Failure.View().Lines())
			{
				log::Warning(log::Assets, "transient build of {}: {}", runIt->second->Plan.AssetMountPath, line);
			}
			// An upstream it found unreadable is rebuilt for the next edit's build (M8 decision 2); this one is not run again.
			ApplyUpstreamRepairs();
		}
	}
	// The latest pending edit builds next; else this edit again, when a registry commit overlapped its build.
	if (transient.PendingDocument && transient.InFlightRevision == 0u)
	{
		std::shared_ptr<const DocumentSnapshot_D> document = std::move(transient.PendingDocument);
		const uint64 revision = transient.PendingRevision;
		transient.PendingDocument.reset();
		StartTransient(Id, std::move(document), revision);
	}
	else if (again && transient.InFlightRevision == 0u)
	{
		StartTransient(Id, std::move(again), Revision);
	}
}

void CBuildService::SImpl::StartTransient (
	SAssetId64 Id,
	std::shared_ptr<const DocumentSnapshot_D> Document,
	uint64 Revision)
{
	if (bQuiesced)
	{
		// Decision 6's gate: no step starts after Quiesce, an unsaved edit's included (the barrier runs no builder).
		log::Verbose(
			log::Assets, "transient build of asset {} (revision {}) skipped: the build service has quiesced",
			ToHex64(Id.Value), Revision);
		return;
	}
	SPlanResult plan = MakePlan(Id, EStepKind::Transient);
	if (!plan.Run)
	{
		log::Warning(
			log::Assets, "transient build of asset {}: {}", ToHex64(Id.Value),
			plan.bNotYet ? FStringView("the registry does not know it yet") : plan.Failure.View());
		return;
	}
	plan.Run->Plan.TransientDocument = std::move(Document);
	plan.Run->Plan.Revision = Revision;
	plan.Run->Plan.SchedulerKey = MakeTransientKey(Id, Revision);
	plan.Run->Plan.bCrashed = false;   // an unsaved edit is no retry of a crash: it builds
	STransientState& transient = Transients[Id];
	transient.InFlightRevision = Revision;
	const FString key = plan.Run->Plan.SchedulerKey;
	transient.InFlightRequest = RequestStep(
		plan.Run, EBuildPriority::Escalated,
		[this, Id, Revision, key] (const SBuildOutcome& Outcome) { CommitTransient(Id, Revision, key, Outcome); });
}

void CBuildService::RunTransient (SAssetId64 Id, std::shared_ptr<const DocumentSnapshot_D> Document, uint64 Revision)
{
	frt_assert(Document != nullptr);
	SImpl::STransientState& transient = Impl->Transients[Id];
	if (Revision <= transient.PublishedRevision || Revision <= transient.InFlightRevision
		|| Revision <= transient.PendingRevision)
	{
		return;   // not newer than what is published, building or waiting
	}
	if (transient.InFlightRevision != 0u)
	{
		transient.PendingDocument = std::move(Document);   // the latest only: one in flight, one pending
		transient.PendingRevision = Revision;
		return;
	}
	Impl->StartTransient(Id, std::move(Document), Revision);
}

#if FRT_WITH_DEV_TOOLS
// The service does not keep yet how an unsaved document's newest build went, but for GetFailure's text.
TransientStatus_D CBuildService::GetTransientStatus (SAssetId64 Id) const
{
	(void)Id;
	return {};
}
#endif
}
