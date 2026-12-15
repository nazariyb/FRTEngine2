/**
 * `assets build [--target=<T>] [--determinism-check] [--retry] [query]` (design §13.2, §7.10; M6 decision 48; piece C6):
 * builds the outputs of every matching asset into the machine's DDC through the run's build service
 * (CCommandletContext::GetBuildService, the bring-up every host shares). The query is the search syntax of `assets query`
 * (none: every record); a record whose importer is unavailable or names no build (a table's rows; a texture for a target
 * without an RHI) is skipped. --target names a row of Assets/Targets.inl (default: this build's own, Win64-D3D12 or
 * Win64-Headless); --retry clears each matching step's crash or recorded failure first (decision 54);
 * --determinism-check builds each matching step twice with the DDC bypassed and compares the outputs byte for byte, a
 * difference being BUILD002, and writes nothing. BuildState.log is appended only when the run holds the mount's writer
 * lock (not --ci or a guest).
 *
 * Before it plans, the run's pending labels are resolved (M9c decision 30, CPendingLabels::ResolveNow): a tool-backed record
 * whose labels wait (LabelsPending) is exported first and analyzed again, so its sub-assets are built too; its registry reads
 * the run's DDC for the label index the export wrote there.
 *
 * Prints each failure, then the counts: built (builder runs), hit (DDC and BuildState hits), failed, skipped. Exit codes:
 * 0 every step built or was current, 1 a step failed (BUILD002 included), 2 a usage error (an unknown target, a query that
 * does not parse), 3 the DDC or the service could not be set up.
 */
#include "Commandlet.h"

#include <vector>

#include "Assets/AssetRegistry.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/PendingLabels.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/BuildProvider.h"
#include "Assets/Targets.h"
#include "RegistryRun.h"


namespace frt::assettool
{
namespace
{
// The build service goes before the run's registry, whatever way the verb returns.
struct SReleaseBuildService
{
	CCommandletContext& Context;
	~SReleaseBuildService () { Context.ReleaseBuildService(); }
};

FString JoinTargetNames ()
{
	FString names;
	for (const assets::STargetDesc& target : assets::GetTargets())
	{
		names.AppendFormat("{}{}", names.IsEmpty() ? "" : ", ", target.Name);
	}
	return names;
}
}

int32 RunBuild (CCommandletContext& Context)
{
	assets::ETarget target = assets::GetCurrentTarget();
	if (const std::optional<FString> option = Context.FindOption("target"))
	{
		const std::optional<assets::ETarget> found = assets::FindTarget(option->View());
		if (!found)
		{
			return Context.Fail(ExitUsage, FString::Format("build: --target={} names no target (the targets: {})", *option, JoinTargetNames()));
		}
		target = *found;
	}
	const bool bCheck = Context.HasOption("determinism-check");
	const bool bRetry = Context.HasOption("retry");
	FString text;
	for (const FString& argument : Context.Arguments)
	{
		text.AppendFormat("{}{}", text.IsEmpty() ? "" : " ", argument);
	}

	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "build", { .bDdc = true }, run); result != ExitSuccess)
	{
		return result;
	}
	const SReleaseBuildService release { Context };
	FString serviceError;
	assets::CBuildService* const service = Context.GetBuildService(*run.Registry, target, &serviceError);
	if (service == nullptr)
	{
		return Context.Fail(ExitInternalError, FString::Format("build: {}", serviceError));
	}
	// M9c decision 30: every record whose labels wait is exported and analyzed again first (the resolver goes before the
	// service, whose hook it holds). The records are listed after it: its commits renumber the view's revision.
	{
		assets::CPendingLabels labels(*run.Registry, *service);
		(void)labels.ResolveNow();
	}
	const assets::CRegistryView& view = run.View();
	std::vector<assets::SRecordId> records;
	if (text.IsEmpty())
	{
		view.ForEachRecord([&records] (assets::SRecordId Record) { records.push_back(Record); });
	}
	else
	{
		SDiagnostic error;
		const std::optional<uint32> count = view.RunText(text, records, &error);
		if (!count)
		{
			return Context.Fail(ExitUsage, FString::Format("build: the query \"{}\" does not parse: {} (column {})", text, error.Message, error.Column));
		}
	}

	// Every matching (sub)asset that builds, requested at once so the workers build them side by side.
	struct SItem
	{
		assets::SAssetId64 Id;
		FString MountPath;
		assets::EEnsureResult Result = assets::EEnsureResult::Building;
	};
	std::vector<SItem> items;
	uint32 skipped = 0u;
	const assets::EBuildCheck check = bCheck ? assets::EBuildCheck::Determinism : assets::EBuildCheck::None;
	for (const assets::SRecordId record : records)
	{
		assets::SAssetData data;
		if (!view.GetRecord(record, data))
		{
			continue;
		}
		if (!service->HasBuild(data.Id64))
		{
			++skipped;
			continue;
		}
		if (bRetry)
		{
			service->Retry(data.Id64);
		}
		SItem& item = items.emplace_back();
		item.Id = data.Id64;
		item.MountPath = data.MountPath;
		item.Result = service->Ensure(data.Id64, assets::EBuildPriority::Visible, check);
	}
	(void)service->PumpUntil([&] ()
	{
		bool bDone = true;
		for (SItem& item : items)
		{
			if (item.Result == assets::EEnsureResult::Building)
			{
				item.Result = service->Ensure(item.Id, assets::EBuildPriority::Visible, check);
				bDone = bDone && item.Result != assets::EEnsureResult::Building;
			}
		}
		return bDone;
	});

	uint32 failed = 0u;
	for (const SItem& item : items)
	{
		FString why;
		const bool bFailed = item.Result != assets::EEnsureResult::Ready;
		const bool bWarned = !bFailed && service->GetFailure(item.Id, why);
		if (bFailed)
		{
			++failed;
			if (!service->GetFailure(item.Id, why))
			{
				why = item.Result == assets::EEnsureResult::Building ? FString("it did not finish") : FString("it failed");
			}
		}
		if (bFailed || bWarned)
		{
			// A failure, or a step that failed again while its last good output stays in service (decision 54).
			Context.Print(FString::Format("  {} {}: {}", bFailed ? "FAILED" : "KEPT LAST GOOD", item.MountPath, why));
			Context.PrintJson(CJsonObject().AddString("kind", "build").AddString("asset", item.MountPath)
				.AddString("result", bFailed ? "failed" : "failed-kept-last-good").AddString("message", why));
			failed += bWarned ? 1u : 0u;
		}
	}

	const assets::SBuildServiceCounters counters = service->GetCounters();
	const uint64 hit = counters.DdcHits + counters.StateHits + counters.WorkerStateHits;
	const FStringView targetName = assets::GetTargetDesc(target).Name;
	if (bCheck)
	{
		Context.Print(FString::Format("{} asset(s) checked for {}: {} built twice, {} differed (BUILD002), {} failed, {} skipped (no build)",
			items.size(), targetName, counters.DeterminismChecks, counters.DeterminismMismatches, failed, skipped));
	}
	else
	{
		Context.Print(FString::Format("{} asset(s) for {}: built {}, hit {} (DDC {}, BuildState {}), failed {}, skipped {} (no build){}", items.size(),
			targetName, counters.Builds, hit, counters.DdcHits, counters.StateHits + counters.WorkerStateHits, failed, skipped,
			service->IsWriter() ? FStringView() : FStringView("; BuildState kept in memory (read-only run)")));
	}
	if (counters.VerifyMismatches > 0u)
	{
		Context.Print(FString::Format("  BUILD002: {} DDC hit(s) differ from a fresh build (-Ddc:Verify)", counters.VerifyMismatches));
	}
	CJsonObject summary;
	summary.AddString("kind", "summary").AddString("target", targetName).AddUInt("assets", items.size())
		.AddUInt("built", counters.Builds).AddUInt("hit", hit).AddUInt("ddcHits", counters.DdcHits)
		.AddUInt("stateHits", counters.StateHits + counters.WorkerStateHits).AddUInt("failed", failed).AddUInt("skipped", skipped)
		.AddUInt("checked", counters.DeterminismChecks).AddUInt("differed", counters.DeterminismMismatches)
		.AddUInt("verifyMismatches", counters.VerifyMismatches).AddBool("writer", service->IsWriter()).AddUInt("translated", counters.Translated);
	Context.PrintJson(AddToolCounters(summary));
	return failed > 0u || counters.VerifyMismatches > 0u ? ExitProblems : ExitSuccess;
}
}
