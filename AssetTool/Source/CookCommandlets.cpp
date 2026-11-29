/**
 * The cook verbs (design §11.1-§11.5, §13.2; M6 decisions 32-34, 47, 48, M7 decisions 11, 35; pieces I6, I7): cook, why and
 * size.
 *
 * `assets cook [--target=<T>] [--loose] [--development-content] [--keep-going] [--verify]` cooks the run's mounts for each
 * target named - a target (Win64-D3D12, Win64-Headless) or a platform (Win64: every target of it); default: this build's
 * own - through Assets/Cook/Cooker.h into <root>/Local/Cooked/<Target>/ (the project's directory, or the engine's with
 * --engine), building through the run's build service (CCommandletContext::GetBuildService, the bring-up every host
 * shares). M6 writes the loose layout only (decision 33), so --loose is the default and may be given; the .frtpak container
 * is M12's. --verify instead cooks twice into <root>/Local/Cooked/<Target>.verify/, each cook with an empty DDC of its own
 * and no BuildState, and compares the two outputs byte for byte (AssetRegistry.bin, every chunk file and the metadata):
 * the nightly's determinism check (§11.4 "Cooks are reproducible"); its directory goes when they match and stays to look
 * at when they do not. From M7 the cook converts materials too, and writes a raw record for each file of a raw-copied kind
 * (textures, models, input) that a cooked asset imports. Prints each failure (COOK001, COOK002, a cooked asset's errors,
 * failed build steps as BUILD001), then the counts (raw references, raw records) and the time.
 *
 * `assets why <asset>` prints what the last builds and cooks know of one asset (a mount path, #label for a sub-asset, or a
 * unique name): each BuildState step of it (status, builder, target facet, key, inputs, diagnostics), then for every
 * target with a cook its first instigator chain and rule source from that cook's CookReport.json, or why that cook left
 * it out (excluded, or never seen).
 *
 * `assets size [--target=<T>] [--top=N]` renders each cook's CookReport.json as text: totals per asset type and per
 * chunk, then the N largest assets (default 20).
 *
 * Exit codes: 0 success; 1 a failed cook or a --verify difference (why: an asset no cook or step knows is no failure);
 * 2 a usage error (an unknown target, a malformed --top, no project, an asset that names nothing); 3 the DDC or the build
 * service could not be set up, or a cook report cannot be read.
 */
#include "Commandlet.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <system_error>
#include <vector>

#include "Assets/AssetRegistry.h"
#include "Assets/BuildState.h"
#include "Assets/ByteStream.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Targets.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Unicode/DisplayText.h"
#include "RegistryRun.h"


namespace frt::assettool
{
namespace
{
using assets::ToDisplayText;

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

/**
 * The targets --target names: a target, or a platform (every target of it, in table order). Without --target: Fallback (or
 * nothing when it is empty). nullopt, with the usage error reported (OutExit), for a name that is neither.
 */
std::optional<std::vector<assets::ETarget>> FindTargets (const CCommandletContext& Context, FStringView Verb, std::vector<assets::ETarget> Fallback,
	int32& OutExit)
{
	const std::optional<FString> option = Context.FindOption("target");
	if (!option)
	{
		return Fallback;
	}
	if (const std::optional<assets::ETarget> target = assets::FindTarget(option->View()))
	{
		return std::vector<assets::ETarget> { *target };
	}
	std::vector<assets::ETarget> targets;
	for (uint32 i = 0u; i < assets::TargetCount; ++i)
	{
		if (FStringView(assets::GetTargets()[i].Platform).Equals<ESearchCase::IgnoreCaseAscii>(option->View()))
		{
			targets.push_back(static_cast<assets::ETarget>(i));
		}
	}
	if (targets.empty())
	{
		OutExit = Context.Fail(ExitUsage, FString::Format("{}: --target={} names no target or platform (the targets: {})", Verb, *option,
			JoinTargetNames()));
		return std::nullopt;
	}
	return targets;
}

// Every file below Root, as '/'-separated relative paths in byte order.
std::optional<std::vector<FString>> ListFiles (const std::filesystem::path& Root, FString& OutError)
{
	// Through the file layer, which lists paths of any length (a cook's chunk files pass MAX_PATH from a long project root),
	// and nullopt when a directory cannot be listed: a comparison never passes over files it could not see.
	std::vector<FString> files;
	std::vector<std::pair<std::filesystem::path, FString>> pending { { Root, FString() } };   // a directory, its relative path
	while (!pending.empty())
	{
		const std::filesystem::path directory = std::move(pending.back().first);
		const FString relative = std::move(pending.back().second);
		pending.pop_back();
		const bool bListed = platform::EnumerateDirectory(directory, [&] (const platform::SDirectoryEntry& Entry)
		{
			FString path = relative.IsEmpty() ? FString(Entry.Name) : FString::Format("{}/{}", relative, Entry.Name);
			if (!Entry.Stat.bDirectory)
			{
				files.push_back(std::move(path));
			}
			else if (!Entry.bReparsePoint)
			{
				pending.emplace_back(directory / Entry.Name.ToPath(), std::move(path));
			}
		}, &OutError);
		if (!bListed)
		{
			return std::nullopt;
		}
	}
	std::sort(files.begin(), files.end(), [] (const FString& A, const FString& B) { return assets::binary::CompareBytes(A.View(), B.View()) < 0; });
	return files;
}

void PrintCookResult (CCommandletContext& Context, const assets::SCookResult& Result, FStringView Target, const std::filesystem::path& Output,
	double Seconds, bool bWriter)
{
	for (const SDiagnostic& problem : Result.Problems)
	{
		PrintProblem(Context, problem);
	}
	const assets::SBuildServiceCounters& builds = Result.Builds;
	const uint64 hits = builds.DdcHits + builds.StateHits + builds.WorkerStateHits;
	if (Result.bSucceeded)
	{
		Context.Print(FString::Format("cooked {} asset(s) for {} into {} in {:.2f} s: {} chunk-file bytes, registry {} bytes, cook id {}; built {}, hit {} "
			"(DDC {}, BuildState {}){}; {} raw reference(s), {} raw record(s), {} excluded; loose (the .frtpak container lands in M12){}",
			Result.Report.Assets.size(), Target, ToDisplayText(FString::FromPath(Output)), Seconds, Result.ChunkFileBytes, Result.RegistryBytes,
			Result.Report.CookId, builds.Builds, hits, builds.DdcHits, builds.StateHits + builds.WorkerStateHits, Result.Retried > 0u
			? FString::Format(", {} copy(ies) rebuilt after a DDC miss", Result.Retried) : FString(), Result.Report.Raw.size(), Result.RawRecords,
			Result.Report.Excluded.size(), bWriter ? FStringView() : FStringView("; BuildState kept in memory (read-only run)")));
	}
	else
	{
		Context.Print(FString::Format("the cook for {} failed with {} problem(s) in {:.2f} s; {} is unchanged", Target, Result.Problems.size(), Seconds,
			ToDisplayText(FString::FromPath(Output))));
	}
	Context.PrintJson(CJsonObject().AddString("kind", "cook").AddString("target", Target).AddBool("succeeded", Result.bSucceeded)
		.AddString("output", FString::FromPath(Output)).AddUInt("assets", Result.Report.Assets.size()).AddUInt("problems", Result.Problems.size())
		.AddUInt("chunkFileBytes", Result.ChunkFileBytes).AddUInt("registryBytes", Result.RegistryBytes).AddString("cookId", Result.Report.CookId)
		.AddUInt("built", builds.Builds).AddUInt("hit", hits).AddUInt("ddcHits", builds.DdcHits).AddUInt("stateHits", builds.StateHits + builds.WorkerStateHits)
		.AddUInt("retried", Result.Retried).AddUInt("raw", Result.Report.Raw.size()).AddUInt("rawRecords", Result.RawRecords)
		.AddUInt("excluded", Result.Report.Excluded.size())
		.AddUInt("milliseconds", static_cast<uint64>(Seconds * 1000.0)));
}

// One --verify cook: an empty DDC of its own under Dir, no BuildState, the output in Dir/Out.
assets::SCookResult CookIntoEmptyDdc (CCommandletContext& Context, const assets::CAssetRegistry& Registry, assets::ETarget Target,
	const std::filesystem::path& Dir, const assets::SCookOptions& Options, FString& OutError)
{
	assets::SCookResult result;
	assets::CDerivedDataCache ddc;
	if (!ddc.Open(Dir / "DDC", &OutError))
	{
		return result;
	}
	assets::CDdcChunkSource chunks(ddc.GetRoot());
	assets::SBuildServiceDesc desc;
	desc.Ddc = &ddc;
	desc.Registry = &Registry;
	desc.Pool = &Context.GetWorkerPool();
	desc.ChunkSource = &chunks;
	desc.bWriter = false;
	desc.Target = Target;
	std::unique_ptr<assets::CBuildService> service = assets::CreateBuildService(desc, &OutError);
	if (!service)
	{
		return result;
	}
	assets::SCookDesc cook;
	cook.Registry = &Registry;
	cook.Service = service.get();
	cook.OutputDir = Dir / "Out";
	cook.Options = Options;
	result = assets::RunCook(cook);
	return result;
}

std::optional<assets::SCookReport> ReadReport (const std::filesystem::path& CookDir, FString& OutError)
{
	const std::filesystem::path file = CookDir / "Metadata" / assets::CookReportFileName.ToPath();
	const std::optional<FString> text = platform::ReadFileText(file, ETextFileEncoding::Raw);
	if (!text)
	{
		return std::nullopt;
	}
	assets::SCookReport report;
	if (!assets::ReadCookReport(text->View(), report, &OutError))
	{
		OutError = FString::Format("{}: {}", FString::FromPath(file), OutError);
		return std::nullopt;
	}
	return report;
}
}


int32 RunCook (CCommandletContext& Context)
{
	if (!Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "cook: takes no arguments (cook [--target=<T>] [--loose] [--development-content] [--keep-going] [--verify])");
	}
	int32 exitCode = ExitSuccess;
	const std::optional<std::vector<assets::ETarget>> targets = FindTargets(Context, "cook", { assets::GetCurrentTarget() }, exitCode);
	if (!targets)
	{
		return exitCode;
	}
	const std::filesystem::path root = Context.GetMountRoot();
	if (root.empty())
	{
		return Context.Fail(ExitUsage, "cook: needs a project (--project=<file>) or --engine");
	}
	assets::SCookOptions options;
	options.bDevelopmentContent = Context.HasOption("development-content");
	options.bKeepGoing = Context.HasOption("keep-going");
	const bool bVerify = Context.HasOption("verify");

	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "cook", {}, run); result != ExitSuccess)
	{
		return result;
	}
	const SReleaseBuildService release { Context };
	bool bFailed = false;
	for (const assets::ETarget target : *targets)
	{
		const FStringView targetName = assets::GetTargetDesc(target).Name;
		const std::filesystem::path output = assets::GetCookedDir(root, target);
		const auto start = std::chrono::steady_clock::now();
		const auto seconds = [&start] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
		if (!bVerify)
		{
			FString error;
			assets::CBuildService* const service = Context.GetBuildService(*run.Registry, target, &error);
			if (service == nullptr)
			{
				return Context.Fail(ExitInternalError, FString::Format("cook: {}", error));
			}
			assets::SCookDesc desc;
			desc.Registry = run.Registry.get();
			desc.Service = service;
			desc.OutputDir = output;
			desc.Options = options;
			const assets::SCookResult result = assets::RunCook(desc);
			PrintCookResult(Context, result, targetName, output, seconds(), service->IsWriter());
			bFailed = bFailed || !result.bSucceeded;
			continue;
		}

		// --verify: two cooks, each from an empty DDC of its own, compared byte for byte. The last verify's directory goes
		// first, through the file layer (its DDC files pass MAX_PATH from a project root of about 164 characters): one that
		// stays would leave the DDCs not empty, and the comparison would prove nothing.
		std::filesystem::path verifyDir = output;
		verifyDir += ".verify";
		FString error;
		if (!platform::RemoveTree(verifyDir, &error))
		{
			return Context.Fail(ExitInternalError, FString::Format("cook --verify: the last verify's directory cannot be removed, so its "
				"DDCs would not start empty: {}", error));
		}
		const assets::SCookResult first = CookIntoEmptyDdc(Context, *run.Registry, target, verifyDir / "A", options, error);
		const assets::SCookResult second = error.IsEmpty() ? CookIntoEmptyDdc(Context, *run.Registry, target, verifyDir / "B", options, error)
			: assets::SCookResult {};
		if (!error.IsEmpty())
		{
			return Context.Fail(ExitInternalError, FString::Format("cook --verify: {}", error));
		}
		if (!first.bSucceeded || !second.bSucceeded)
		{
			PrintCookResult(Context, first.bSucceeded ? second : first, targetName, verifyDir, seconds(), false);
			bFailed = true;
			continue;
		}
		const std::optional<std::vector<FString>> listedA = ListFiles(verifyDir / "A" / "Out", error);
		const std::optional<std::vector<FString>> listedB = listedA ? ListFiles(verifyDir / "B" / "Out", error) : std::nullopt;
		if (!listedA || !listedB)
		{
			return Context.Fail(ExitInternalError, FString::Format("cook --verify: the cooks cannot be compared: {}", error));
		}
		const std::vector<FString>& filesA = *listedA;
		const std::vector<FString>& filesB = *listedB;
		std::vector<FString> differences;
		for (const FString& file : filesA)
		{
			if (std::find(filesB.begin(), filesB.end(), file) == filesB.end())
			{
				differences.push_back(FString::Format("{} is only in the first cook", file));
				continue;
			}
			const std::optional<std::vector<uint8>> a = platform::ReadFileBytes(verifyDir / "A" / "Out" / file.ToPath());
			const std::optional<std::vector<uint8>> b = platform::ReadFileBytes(verifyDir / "B" / "Out" / file.ToPath());
			if (!a || !b || *a != *b)
			{
				differences.push_back(FString::Format("{} differs ({} and {} bytes)", file, a ? a->size() : 0u, b ? b->size() : 0u));
			}
		}
		for (const FString& file : filesB)
		{
			if (std::find(filesA.begin(), filesA.end(), file) == filesA.end())
			{
				differences.push_back(FString::Format("{} is only in the second cook", file));
			}
		}
		for (const FString& difference : differences)
		{
			Context.Print(FString::Format("  DIFFERS {}", difference));
			Context.PrintJson(CJsonObject().AddString("kind", "difference").AddString("target", targetName).AddString("message", difference));
		}
		if (differences.empty())
		{
			if (!platform::RemoveTree(verifyDir, &error))
			{
				Context.PrintError(FString::Format("cook --verify: the verify's directory stays, and the next verify has to remove it: {}", error));
			}
			Context.Print(FString::Format("cook --verify for {}: two cooks from empty DDCs are byte-identical ({} files, cook id {}) in {:.2f} s", targetName,
				filesA.size(), first.Report.CookId, seconds()));
		}
		else
		{
			Context.Print(FString::Format("cook --verify for {}: {} difference(s) between two cooks from empty DDCs; both are kept in {}", targetName,
				differences.size(), ToDisplayText(FString::FromPath(verifyDir))));
			bFailed = true;
		}
		Context.PrintJson(CJsonObject().AddString("kind", "verify").AddString("target", targetName).AddUInt("files", filesA.size())
			.AddUInt("differences", differences.size()).AddString("cookId", first.Report.CookId)
			.AddUInt("milliseconds", static_cast<uint64>(seconds() * 1000.0)));
	}
	return bFailed ? ExitProblems : ExitSuccess;
}


int32 RunWhy (CCommandletContext& Context)
{
	if (Context.Arguments.size() != 1u)
	{
		return Context.Fail(ExitUsage, "why: takes one asset: a mount path (with #label for a sub-asset) or a unique name");
	}
	const FString& asset = Context.Arguments[0];
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "why", {}, run); result != ExitSuccess)
	{
		return result;
	}
	const assets::CRegistryView& view = run.View();
	assets::SCompiledQuery compiled;
	SDiagnostic error;
	if (!view.Compile(assets::SAssetQuery().ReferencedBy(asset), compiled, &error))
	{
		return Context.Fail(ExitUsage, FString::Format("why: {}: {}", asset, error.Message));
	}
	const std::vector<assets::SRecordId> targets = assets::GetGraphTargets(compiled);
	assets::SAssetData data;
	if (targets.empty() || !view.GetRecord(targets.front(), data))
	{
		return Context.Fail(ExitUsage, FString::Format("why: {} names no record", asset));
	}
	const FString id = FString::Format("{:016x}", data.Id64.Value);
	Context.Print(FString::Format("{} ({}, {})", ToDisplayText(data.MountPath), id, assets::GetTypeName(data.Type)));

	// The build steps BuildState records for it (the mount's log, read without writing).
	FString stepAsset = data.Id.Guid.ToString();
	if (data.Id.SubId != 0u)
	{
		stepAsset.AppendFormat("#{:016x}", data.Id.SubId);
	}
	uint32 steps = 0u;
	(void)assets::CBuildStateLog::ReadEntries(assets::GetBuildStatePath(Context.GetMountRoot()), [&] (const assets::SBuildStateEntry& Entry)
	{
		if (Entry.Step.Asset != stepAsset)
		{
			return;
		}
		++steps;
		Context.Print(FString::Format("  step {}{}{}: {}, key {}, {} input(s), {} value(s)", Entry.Step.Builder, Entry.Step.Label.IsEmpty() ? "" : " #",
			Entry.Step.Label, assets::GetBuildStatusName(Entry.Status), Entry.Key.ToString(), Entry.Inputs.size(), Entry.Locations.size()));
		if (!Entry.Step.Target.IsEmpty())
		{
			Context.Print(FString::Format("    target facet {}", Entry.Step.Target));
		}
		for (const assets::SDdcInput& input : Entry.Inputs)
		{
			Context.Print(FString::Format("    input {} {} {}", input.Kind, input.Name, input.Hash.ToString()));
		}
		for (const FString& diagnostic : Entry.Diagnostics)
		{
			Context.Print(FString::Format("    {}", diagnostic));
		}
		Context.PrintJson(CJsonObject().AddString("kind", "step").AddString("asset", data.MountPath).AddString("builder", Entry.Step.Builder)
			.AddString("label", Entry.Step.Label).AddString("target", Entry.Step.Target).AddString("status", assets::GetBuildStatusName(Entry.Status))
			.AddString("key", Entry.Key.ToString()).AddUInt("inputs", Entry.Inputs.size()).AddStringArray("diagnostics", Entry.Diagnostics));
	});
	if (steps == 0u)
	{
		Context.Print("  no build step recorded (never built by an owner, or it has no build)");
	}

	// Each target's last cook.
	for (const assets::STargetDesc& target : assets::GetTargets())
	{
		const std::filesystem::path cookDir = assets::GetCookedDir(Context.GetMountRoot(), *assets::FindTarget(target.Name));
		FString reportError;
		const std::optional<assets::SCookReport> report = ReadReport(cookDir, reportError);
		if (!report)
		{
			if (!reportError.IsEmpty())
			{
				Context.PrintError(FString::Format("warning: why: {}", reportError));
			}
			continue;
		}
		FString chain;
		FString state = "not cooked";
		for (const assets::SCookReportAsset& entry : report->Assets)
		{
			if (entry.Id == id)
			{
				state = "cooked";
				chain = FString::Format("{} → {} (cook rule: {})", entry.Instigator, entry.Path, entry.RuleSource);
			}
		}
		for (const assets::SCookReportExcluded& entry : report->Excluded)
		{
			if (entry.Path == data.MountPath)
			{
				state = "excluded";
				chain = entry.Reason;
			}
		}
		for (const assets::SCookReportRaw& entry : report->Raw)
		{
			if (entry.Path == data.MountPath && state == "not cooked")
			{
				state = "raw";
				chain = FString::Format("copied raw by the packager: referenced by {}{}{}", entry.From, entry.Field.IsEmpty() ? "" : ".", entry.Field);
			}
		}
		Context.Print(FString::Format("  cook {}: {}{}{}", target.Name, state, chain.IsEmpty() ? "" : ": ", chain));
		Context.PrintJson(CJsonObject().AddString("kind", "cook").AddString("asset", data.MountPath).AddString("target", target.Name)
			.AddString("state", state).AddString("chain", chain));
	}
	return ExitSuccess;
}


int32 RunSize (CCommandletContext& Context)
{
	if (!Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "size: takes no arguments (size [--target=<T>] [--top=N])");
	}
	uint32 top = 20u;
	if (const std::optional<FString> option = Context.FindOption("top"))
	{
		const std::optional<int64> value = option->View().ToInt64();
		if (!value || *value < 0 || *value > 100000)
		{
			return Context.Fail(ExitUsage, FString::Format("size: --top={} is no count", *option));
		}
		top = static_cast<uint32>(*value);
	}
	std::vector<assets::ETarget> all;
	for (uint32 i = 0u; i < assets::TargetCount; ++i)
	{
		all.push_back(static_cast<assets::ETarget>(i));
	}
	int32 exitCode = ExitSuccess;
	const std::optional<std::vector<assets::ETarget>> targets = FindTargets(Context, "size", all, exitCode);
	if (!targets)
	{
		return exitCode;
	}
	if (Context.GetMountRoot().empty())
	{
		return Context.Fail(ExitUsage, "size: needs a project (--project=<file>) or --engine");
	}
	uint32 reports = 0u;
	for (const assets::ETarget target : *targets)
	{
		const std::filesystem::path cookDir = assets::GetCookedDir(Context.GetMountRoot(), target);
		FString error;
		const std::optional<assets::SCookReport> report = ReadReport(cookDir, error);
		if (!report)
		{
			if (!error.IsEmpty())
			{
				return Context.Fail(ExitInternalError, FString::Format("size: {}", error));
			}
			continue;
		}
		++reports;
		uint64 raw = 0u;
		uint64 stored = 0u;
		uint64 file = 0u;
		for (const assets::SCookReportAsset& asset : report->Assets)
		{
			raw += asset.RawBytes;
			stored += asset.StoredBytes;
			file += asset.FileBytes;
		}
		Context.Print(FString::Format("{}: {} asset(s), {} raw, {} stored, {} in chunk files; {} raw reference(s), {} excluded (cook id {})", report->Target,
			report->Assets.size(), FormatBytes(raw), FormatBytes(stored), FormatBytes(file), report->Raw.size(), report->Excluded.size(), report->CookId));
		Context.PrintJson(CJsonObject().AddString("kind", "cook").AddString("target", report->Target).AddUInt("assets", report->Assets.size())
			.AddUInt("rawBytes", raw).AddUInt("storedBytes", stored).AddUInt("fileBytes", file).AddString("cookId", report->CookId));
		Context.Print("  by asset type:");
		for (const assets::SCookReportTotal& total : assets::GetCookReportTypeTotals(*report))
		{
			Context.Print(FString::Format("    {:<18} {:>6} asset(s) {:>12} stored {:>12} raw", total.Name, total.Assets, FormatBytes(total.StoredBytes),
				FormatBytes(total.RawBytes)));
			Context.PrintJson(CJsonObject().AddString("kind", "type").AddString("target", report->Target).AddString("assetType", total.Name)
				.AddUInt("assets", total.Assets).AddUInt("rawBytes", total.RawBytes).AddUInt("storedBytes", total.StoredBytes));
		}
		Context.Print("  by chunk:");
		for (const assets::SCookReportTotal& total : assets::GetCookReportChunkTotals(*report))
		{
			Context.Print(FString::Format("    chunk {:<12} {:>6} asset(s) {:>12} stored {:>12} raw", total.Name, total.Assets, FormatBytes(total.StoredBytes),
				FormatBytes(total.RawBytes)));
			Context.PrintJson(CJsonObject().AddString("kind", "chunk").AddString("target", report->Target).AddString("chunk", total.Name)
				.AddUInt("assets", total.Assets).AddUInt("rawBytes", total.RawBytes).AddUInt("storedBytes", total.StoredBytes));
		}
		Context.Print(FString::Format("  the {} largest:", top));
		for (const assets::SCookReportAsset* asset : assets::GetCookReportLargest(*report, top))
		{
			Context.Print(FString::Format("    {:>12}  {}  {}", FormatBytes(asset->StoredBytes), asset->AssetType, ToDisplayText(asset->Path)));
			Context.PrintJson(CJsonObject().AddString("kind", "asset").AddString("target", report->Target).AddString("path", asset->Path)
				.AddString("assetType", asset->AssetType).AddUInt("storedBytes", asset->StoredBytes).AddUInt("rawBytes", asset->RawBytes));
		}
	}
	if (reports == 0u)
	{
		Context.Print("no cook found (FRT.bat assets cook writes Local/Cooked/<Target>/)");
	}
	return ExitSuccess;
}
}
