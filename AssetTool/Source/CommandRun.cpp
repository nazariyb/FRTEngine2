#include "CommandRun.h"

#include <algorithm>

#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Unicode/DisplayText.h"


namespace frt::assettool
{
int32 OpenRegistryToWrite (CCommandletContext& Context, FStringView Verb, SRegistryRun& Out)
{
	if (Context.bReadOnly)
	{
		return Context.Fail(
			ExitUsage,
			FString::Format("{} writes assets: a read-only run (--ci, -Assets:ReadOnly=1) cannot run it", Verb));
	}
	return OpenRegistry(
		Context, Verb,
		{ .bWriter = true, .bProviders = true, .bLifecycle = true, .bRepairs = true, .bDdcIfOpens = true }, Out);
}

std::optional<assets::SAssetData> FindByGuid (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	const assets::SGuid& Guid,
	int32& OutExit)
{
	assets::SAssetData data;
	const std::optional<assets::SRecordId> record = Run.View().Find(assets::SAssetId { Guid, 0u });
	if (!record.has_value() || !Run.View().GetRecord(*record, data))
	{
		OutExit = Context.Fail(ExitUsage, FString::Format("{}: no asset has the GUID {}", Verb, Guid.ToString()));
		return std::nullopt;
	}
	if (const FString gone = assets::ExplainGoneAsset(Run.View(), Guid); !gone.IsEmpty())
	{
		OutExit = Context.Fail(ExitUsage, FString::Format("{}: {}", Verb, gone));
		return std::nullopt;
	}
	return data;
}

bool IsOwn (
	const CCommandletContext& Context,
	FStringView Verb,
	const SRegistryRun& Run,
	FStringView MountPath,
	int32& OutExit)
{
	const assets::SMount* const mount = Run.Mounts->Find(assets::GetMountNameOf(MountPath));
	if (mount != nullptr && std::ranges::find(Run.OwnMounts, mount->Id) != Run.OwnMounts.end())
	{
		return true;
	}
	OutExit = Context.Fail(
		ExitUsage,
		FString::Format(
			"{}: {} is not in this run's mounts ({}{})", Verb, unicode::ToDisplayText(MountPath),
			Context.bEngineOwner ? "/Engine" : "/Project and its plugins",
			Context.bEngineOwner ? "" : "; /Engine's need --engine"));
	return false;
}

int32 OpenCommands (CCommandletContext& Context, FStringView Verb, SRegistryRun& Run, CommandRun_T& Out)
{
	jobs::CWorkerPool& pool = Context.GetWorkerPool();
	Out.CodeUses = std::make_unique<assets::CodeUses_T>(*Run.Registry, pool);
	assets::CodeUses_T& code = *Out.CodeUses;
	code.Pump();   // first: a pool that has nothing to do ends the wait before it asks anybody
	const bool bRead = pool.PumpUntil([&code]
	{
		code.Pump();
		return code.GetSnapshot() != nullptr;
	});
	if (!bRead)
	{
		return Context.Fail(ExitInternalError, FString::Format("{}: the source code could not be read", Verb));
	}
	assets::AssetCommandsDesc_D desc;
	desc.Registry = Run.Registry.get();
	desc.WorkerPool = &pool;
	desc.Repairs = Run.Registry->GetRepairs();
	desc.CodeUses = &code;
	Out.Commands = std::make_unique<assets::AssetCommands_T>(desc);
	return ExitSuccess;
}

const assets::AssetCommandPlan_D* MakePlan (
	CommandRun_T& Run,
	const assets::SAssetCommand& Command,
	assets::AssetCommandOutcome_D& OutOutcome)
{
	const uint64 planned = Run.Commands->RequestPlan(Command);
	OutOutcome = Run.Commands->WaitFor(planned);
	const assets::AssetCommandPlan_D* const plan = Run.Commands->GetPlan(planned);
	if (plan != nullptr)
	{
		Run.Told = plan->Notes;
		Run.Told.insert(Run.Told.end(), plan->LeftBehind.begin(), plan->LeftBehind.end());
	}
	return plan;
}

void PrintProblems (
	const CCommandletContext& Context,
	const CommandRun_T& Run,
	const assets::AssetCommandOutcome_D& Outcome)
{
	for (const SDiagnostic& problem : Outcome.Problems)
	{
		const bool bTold = problem.Severity == ESeverity::Warning
			&& std::ranges::any_of(Run.Told, [&] (const FString& Told) { return problem.Message.Contains(Told); });
		if (!bTold)
		{
			PrintProblem(Context, problem);
		}
	}
}

FString GetTextWithoutNote (const assets::AssetCommandOutcome_D& Outcome)
{
	// The runner says it last, and only of a command that was done. No name of a file has a colon.
	const uint32 note =
		Outcome.State == assets::AssetCommandState_E::Applied ? Outcome.Text.Find(" Note: ") : FStringView::NotFound;
	return FString(Outcome.Text.View().Left(std::min(note, Outcome.Text.Len())));
}

void PrintSummary (
	const CCommandletContext& Context,
	FStringView Verb,
	size_t Files,
	bool bDone,
	FStringView Text,
	FStringView Note,
	size_t LeftOut)
{
	CJsonObject summary;
	summary.AddString("kind", "summary")
		.AddString("verb", Verb)
		.AddUInt("files", Files)
		.AddBool("dryRun", Context.HasOption("dry-run"))
		.AddBool("done", bDone)
		.AddString("text", Text);
	if (!Note.IsEmpty())
	{
		summary.AddString("note", Note);
	}
	if (LeftOut != 0u)
	{
		summary.AddUInt("leftOut", LeftOut);
	}
	Context.PrintJson(summary);
}
}
