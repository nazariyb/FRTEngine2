#include "CommandRun.h"

#include <algorithm>

#include "Assets/Meta/AssetCommands.h"
#include "Jobs/WorkerPool.h"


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

void PrintSummary (const CCommandletContext& Context, FStringView Verb, size_t Files, bool bDone, FStringView Text)
{
	Context.PrintJson(CJsonObject()
		.AddString("kind", "summary")
		.AddString("verb", Verb)
		.AddUInt("files", Files)
		.AddBool("dryRun", Context.HasOption("dry-run"))
		.AddBool("done", bDone)
		.AddString("text", Text));
}
}
