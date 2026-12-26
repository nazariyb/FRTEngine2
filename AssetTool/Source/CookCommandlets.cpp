/**
 * The cook verbs (design §11.1-§11.5, §11.7, §13.2; M6 decisions 32-34, 47, 48, M7 decisions 11, 35, M8 decisions 2, 29, 30;
 * pieces I6, I7, I8, I9): cook, why and size.
 *
 * `assets cook [--target=<T>] [--loose] [--development-content] [--keep-going] [--verify]` cooks the run's mounts for each
 * target named - a target (Win64-D3D12, Win64-Headless) or a platform (Win64: every target of it); default: this build's
 * own - through Assets/Cook/Cooker.h into <root>/Local/Cooked/<Target>/ (the project's directory, or the engine's with
 * --engine), building through the run's build service (CCommandletContext::GetBuildService, the bring-up every host
 * shares). M6 writes the loose layout only (decision 33), so --loose is the default and may be given; the .frtpak container
 * is M12's. --verify instead cooks twice into <root>/Local/Cooked/<Target>.verify/, each cook with an empty DDC of its own
 * and no BuildState, and compares the two outputs byte for byte (AssetRegistry.bin, every chunk file and the metadata):
 * the nightly's determinism check (§11.4 "Cooks are reproducible"); it also reads every chunk of the first cook back from
 * its chunk file, decoded, and checks it against the raw hash and size of the DDC value the build service located for it
 * (M8 decision 2's package-side check: the cooked bytes are the builder's, a texture's mip chains and a mesh's streams
 * included), and prints each cook's translated and imports counts (M9a decision 38: from an empty DDC, each cooked glTF
 * record's once); its directory goes when everything matches and stays to look at when anything does not. From M7 the
 * cook converts materials too, from M8 textures and their `variant:` sub-assets (a Win64-Headless cook excludes them,
 * and lists their images as converted so no package of it ships them), and from M9a models with their meshes and
 * materials, each its own cooked record.
 * CookedSources.txt lists the cooked model's file and its companions (the glTF's .bin buffers). The cook prints each
 * failure (COOK001, COOK002, a cooked asset's errors, failed build steps as BUILD001), the build service's translated
 * count, the Assimp imports and the time; the first target's figures count the label resolution before it too. Before it plans, a run whose registry holds a record of a tool importer resolves its labels
 * (M9c decision 30, CPendingLabels::ResolveNow, through the run's service for the first target): every such record is
 * analyzed again first - a header read and its inputs' stats, never the tool - so one adopted from the snapshot whose
 * linked library, texture or cache changed since its export waits for its labels too (the cross-piece review's labels-2),
 * and a record whose labels wait is exported and analyzed again, so a cook never sees a .blend without sub-entries for want
 * of an export, nor one whose sub-entries its inputs' edits made stale; its registry reads the run's DDC for the label
 * index. A --verify run, whose cooks keep no BuildState, resolves on a service of its own over the run's DDC, BuildState in
 * memory, when the run's service cannot be made (its BuildState cannot be opened).
 *
 * `assets why <asset>` prints what the last builds and cooks know of one asset (a mount path, #label for a sub-asset, or a
 * unique name): each BuildState step of it (status, builder, target facet, key, inputs, diagnostics), then for every
 * target with a cook its first instigator chain and rule source from that cook's CookReport.json, or why that cook left
 * it out (excluded, or never seen).
 *
 * `assets size [--target=<T>] [--top=N]` renders each cook's CookReport.json as text: totals per asset type and per
 * chunk, then the N largest assets (default 20). `assets size --ddc` prints the DDC half of §11.7's size model instead (M8
 * decision 30): per asset type, the values the mount's BuildState points at, each once by its raw hash (count, stored and
 * raw bytes). From M9a a model's Translate step's value goes in the Intermediate bucket.
 *
 * Exit codes: 0 success; 1 a failed cook or a --verify difference (why: an asset no cook or step knows is no failure);
 * 2 a usage error (an unknown target, a malformed --top, no project, an asset that names nothing); 3 the DDC or the build
 * service could not be set up, or a cook report cannot be read.
 */
#include "Commandlet.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/BuildState.h"
#include "Assets/ByteStream.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/PendingLabels.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Targets.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Types/MeshTypes.h"
#include "Hash/Compression.h"
#include "Jobs/WorkerPool.h"
#include "Platform/BlockingFileReader.h"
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
std::optional<std::vector<assets::ETarget>> FindTargets (
	const CCommandletContext& Context,
	FStringView Verb,
	std::vector<assets::ETarget> Fallback,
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
		OutExit = Context.Fail(
			ExitUsage,
			FString::Format(
				"{}: --target={} names no target or platform (the targets: {})", Verb, *option, JoinTargetNames()));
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
	std::sort(
		files.begin(), files.end(),
		[] (const FString& A, const FString& B) { return assets::binary::CompareBytes(A.View(), B.View()) < 0; });
	return files;
}


/**
 * What the run's label resolution before the cook did (M9c decision 30): its Translate runs and its Assimp imports, counted
 * once, in the first target's summary - the cook's own counters start after it (RunCook's baseline) - as is its time, the
 * first target's seconds starting before it. A .blend's export there is work the cook's own plan did before labels-2's
 * re-check moved it before the plan (the XF3-rq review's Codex 3).
 */
struct SResolved
{
	uint64 Translates = 0u;
	uint64 Imports = 0u;
};


void PrintCookResult (
	CCommandletContext& Context,
	const assets::SCookResult& Result,
	FStringView Target,
	const std::filesystem::path& Output,
	double Seconds,
	bool bWriter,
	const SResolved& Resolved = {})
{
	for (const SDiagnostic& problem : Result.Problems)
	{
		PrintProblem(Context, problem);
	}
	assets::SBuildServiceCounters builds = Result.Builds;
	builds.Translated += Resolved.Translates;
	const uint64 imports = Result.Imports + Resolved.Imports;
	const uint64 hits = builds.DdcHits + builds.StateHits + builds.WorkerStateHits;
	if (Result.bSucceeded)
	{
		Context.Print(FString::Format(
			"cooked {} asset(s) for {} into {} in {:.2f} s: {} chunk-file bytes, registry {} bytes, cook id {}; built {}, hit {} "
			"(DDC {}, BuildState {}){}; translated {}, imports {}; {} excluded; "
			"loose (the .frtpak container lands in M12){}",
			Result.Report.Assets.size(), Target, ToDisplayText(FString::FromPath(Output)), Seconds,
			Result.ChunkFileBytes, Result.RegistryBytes, Result.Report.CookId, builds.Builds, hits, builds.DdcHits,
			builds.StateHits + builds.WorkerStateHits,
			Result.Retried > 0u
				? FString::Format(", {} copy(ies) rebuilt after a DDC miss", Result.Retried)
				: FString(),
			builds.Translated, imports, Result.Report.Excluded.size(),
			bWriter ? FStringView() : FStringView("; BuildState kept in memory (read-only run)")));
	}
	else
	{
		Context.Print(FString::Format(
			"the cook for {} failed with {} problem(s) in {:.2f} s; {} is unchanged", Target, Result.Problems.size(),
			Seconds, ToDisplayText(FString::FromPath(Output))));
	}
	// M9c decision 41 in the text output too: FRT.bat package runs this cook without --json (Premake/tools.lua's -Run=Cook),
	// and verify's package step checks by this line that a template's cook located and started no tool ([15], [72]).
	{
		const assets::SExternalToolCounters tools = assets::CExternalTools::Get().GetCounters();
		Context.Print(FString::Format(
			"tools: located {} started {} exports {} retries {} kills {}", tools.Locates, tools.Starts, tools.Exports,
			tools.Retries, tools.Kills));
	}
	// M9c decision 41: the "tools" counters, last ("translated" was the cook's already).
	CJsonObject summary;
	summary.AddString("kind", "cook")
		.AddString("target", Target)
		.AddBool("succeeded", Result.bSucceeded)
		.AddString("output", FString::FromPath(Output))
		.AddUInt("assets", Result.Report.Assets.size())
		.AddUInt("problems", Result.Problems.size())
		.AddUInt("chunkFileBytes", Result.ChunkFileBytes)
		.AddUInt("registryBytes", Result.RegistryBytes)
		.AddString("cookId", Result.Report.CookId)
		.AddUInt("built", builds.Builds)
		.AddUInt("hit", hits)
		.AddUInt("ddcHits", builds.DdcHits)
		.AddUInt("stateHits", builds.StateHits + builds.WorkerStateHits)
		.AddUInt("translated", builds.Translated)
		.AddUInt("imports", imports)
		.AddUInt("retried", Result.Retried)
		.AddUInt("excluded", Result.Report.Excluded.size())
		.AddUInt("milliseconds", static_cast<uint64>(Seconds * 1000.0));
	Context.PrintJson(AddToolCounters(summary));
}


// What --verify's package-side check found (M8 decisions 2 and 29): the chunks it read back and the ones that differ.
struct SChunkCheck
{
	uint32 Assets = 0u;
	uint32 Chunks = 0u;
	std::vector<FString> Mismatches;
};


/**
 * --verify's package-side check of a cook's chunks against the DDC (M8 decision 2: a value's raw hash is checked when it is
 * read in dev, and a package does no hash check, so the cook proves its own bytes): every chunk of every cooked asset - a
 * texture's mip chains and a mesh's Vertices, Indices and RtVertices among them - is read back from its chunk file as the
 * package ships it, decoded (zstd) and hashed. Its raw hash and size must match the DDC value the build service located
 * for that chunk, and so must the cooked registry's CHUNKS entry. So the cooked bytes are the builder's.
 * Owner thread, with the cook's service still alive.
 */
SChunkCheck CheckChunksAgainstDdc (
	const assets::CBuildService& Service,
	const assets::SCookResult& Result,
	const std::filesystem::path& Output)
{
	SChunkCheck check;
	const std::filesystem::path content = Output / "Content";
	assets::CCookedRegistry registry;
	assets::SCookedMountOptions options;
	options.Target = Service.GetTarget();
	options.bRemapTypes = false;
	SDiagnostic mountError;
	const std::optional<std::vector<uint8>> registryBytes =
		platform::ReadFileBytes(content / assets::CookedRegistryFileName.ToPath());
	if (!registryBytes || !registry.MountBytes(*registryBytes, options, FString::FromPath(content), &mountError))
	{
		check.Mismatches.push_back(FString::Format("the first cook's registry does not mount: {}", mountError.Message));
		return check;
	}
	for (const assets::SCookReportAsset& asset : Result.Report.Assets)
	{
		const std::optional<uint64> id = asset.Id.View().TryParse<uint64>(16u);
		const std::optional<uint32> record = id ? registry.FindRecord(assets::SAssetId64 { *id }) : std::nullopt;
		const std::optional<std::vector<assets::SDdcValueLocation>> locations =
			id ? Service.GetLocations(assets::SAssetId64 { *id }) : std::nullopt;
		const auto [first, count] = record ? registry.GetChunkRange(*record) : std::pair<uint32, uint32>(0u, 0u);
		if (!record || !locations || locations->size() != count)
		{
			check.Mismatches.push_back(FString::Format(
				"{} has {} chunk(s) in the cooked registry and {} DDC value(s)", asset.Path, count,
				locations ? locations->size() : 0u));
			continue;
		}
		++check.Assets;
		const std::filesystem::path file = content / assets::GetLooseChunkPath(assets::SAssetId64 { *id }).ToPath();
		platform::CBlockingFileReader reader;
		FString error;
		const bool bOpen = reader.Open(file, &error);
		for (uint32 c = 0u; c < count; ++c)
		{
			const assets::SCookedChunk& chunk = registry.GetChunks()[first + c];
			const assets::SDdcValueLocation& value = (*locations)[c];
			++check.Chunks;
			std::vector<uint8> stored(chunk.StoredSize);
			std::optional<std::vector<uint8>> raw;
			if (bOpen && (chunk.StoredSize == 0u || reader.ReadExactAt(chunk.Offset, stored, &error)))
			{
				raw = chunk.Codec == assets::EChunkCodec::Zstd
					? compression::DecompressZstd(stored, chunk.RawSize)
					: std::optional(std::move(stored));
			}
			const hash::SContentHash cooked = raw ? hash::HashContent(*raw) : hash::SContentHash {};
			if (!raw || raw->size() != value.RawSize || cooked != value.RawHash || chunk.RawHash != value.RawHash)
			{
				check.Mismatches.push_back(FString::Format(
					"{} chunk {}: its cooked bytes {} (CHUNKS says {}), its DDC value's raw hash is {} ({} bytes){}",
					asset.Path, c,
					raw
						? FString::Format("hash to {} ({} bytes)", cooked.ToString(), raw->size())
						: FString("cannot be read or decoded"),
					chunk.RawHash.ToString(), value.RawHash.ToString(), value.RawSize,
					error.IsEmpty() ? FString() : FString::Format(": {}", error)));
			}
		}
	}
	return check;
}

// One --verify cook: an empty DDC of its own under Dir, no BuildState, the output in Dir/Out; with OutCheck, its chunks
// checked against that DDC's values before the service goes (CheckChunksAgainstDdc).
assets::SCookResult CookIntoEmptyDdc (
	CCommandletContext& Context,
	const assets::CAssetRegistry& Registry,
	assets::ETarget Target,
	const std::filesystem::path& Dir,
	const assets::SCookOptions& Options,
	FString& OutError,
	SChunkCheck* OutCheck = nullptr)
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
	if (OutCheck != nullptr && result.bSucceeded)
	{
		*OutCheck = CheckChunksAgainstDdc(*service, result, cook.OutputDir);
	}
	return result;
}


/**
 * A service over the run's DDC - the one the run's registry reads the label index from - whose BuildState is kept in memory:
 * --verify's label resolution when the run's service cannot be made (the XF3-rq review's Codex 1). The registry opened that DDC
 * already, so GetBuildService fails only when the mount's BuildState cannot be opened, and --verify's cooks keep no
 * BuildState (each runs a service of its own), so neither does the resolution before them. Its exports' DDC values and label
 * index entries go where the run's service would put them.
 */
struct SStatelessService
{
	std::unique_ptr<assets::CDdcChunkSource> Chunks;
	std::unique_ptr<assets::CBuildService> Service;   // declared after Chunks: destroyed before it
};


void MakeStatelessService (
	CCommandletContext& Context,
	const assets::CAssetRegistry& Registry,
	assets::ETarget Target,
	SStatelessService& Out,
	FString& OutError)
{
	assets::CDerivedDataCache* const ddc = Context.GetDdc(&OutError);
	if (ddc == nullptr)
	{
		return;
	}
	Out.Chunks = std::make_unique<assets::CDdcChunkSource>(ddc->GetRoot());
	assets::SBuildServiceDesc desc;
	desc.Ddc = ddc;
	desc.Registry = &Registry;
	desc.Pool = &Context.GetWorkerPool();
	desc.ChunkSource = Out.Chunks.get();
	desc.bWriter = false;
	desc.Target = Target;
	Out.Service = assets::CreateBuildService(desc, &OutError);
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
		return Context.Fail(
			ExitUsage,
			"cook: takes no arguments (cook [--target=<T>] [--loose] [--development-content] [--keep-going] [--verify])");
	}
	int32 exitCode = ExitSuccess;
	const std::optional<std::vector<assets::ETarget>> targets =
		FindTargets(Context, "cook", { assets::GetCurrentTarget() }, exitCode);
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
	if (const int32 result = OpenRegistry(Context, "cook", { .bDdc = true }, run); result != ExitSuccess)
	{
		return result;
	}
	const SReleaseBuildService release { Context };
	auto start = std::chrono::steady_clock::now();   // the first target's: its summary counts the resolution (SResolved)
	// M9c decision 30: every record whose labels wait is exported and analyzed again before any plan, through the run's
	// service for the first target (labels are no target's); and first every record of a tool importer is analyzed again
	// (CPendingLabels::ResolveNow; the cross-piece review's labels-2: one adopted from the snapshot whose input changed since
	// its export waits for its labels too, though no record was pending when the run started). A run whose registry holds no
	// record of a tool importer makes no service for it.
	bool bToolRecords = false;
	SResolved resolved;
	run.View().ForEachRecord([&] (assets::SRecordId Record)
	{
		if (!bToolRecords)
		{
			const assets::SImporterDesc* const importer = assets::FindImporter(run.View().GetImporterName(Record));
			bToolRecords = importer != nullptr && !assets::GetExternalTool(*importer).IsEmpty();
		}
	});
	if (bToolRecords)
	{
		FString error;
		assets::CBuildService* service = Context.GetBuildService(*run.Registry, targets->front(), &error);
		SStatelessService own;   // destroyed at this block's end, after the resolver
		if (service == nullptr && bVerify)
		{
			// --verify's cooks run services of their own, without BuildState: when the run's cannot be made (its BuildState cannot
			// be opened), the resolution runs on a service over the run's DDC with BuildState in memory, so no --verify cooks the
			// labels a snapshot carried past its inputs' edits (the XF3-rq review's Codex 1).
			FString ownError;
			MakeStatelessService(Context, *run.Registry, targets->front(), own, ownError);
			service = own.Service.get();
			if (service == nullptr)
			{
				error.AppendFormat("; nor can a service without it be made: {}", ownError);
			}
		}
		if (service == nullptr)
		{
			// A cook without --verify makes this very service for its first target next; a label that waits needs it.
			return Context.Fail(ExitInternalError, FString::Format("cook: {}", error));
		}
		const uint64 translatedBefore = service->GetCounters().Translated;
		const uint64 importsBefore = assets::GetModelImportsCount();
		{
			assets::CPendingLabels labels(*run.Registry, *service);
			(void)labels.ResolveNow();
		}
		resolved.Translates = service->GetCounters().Translated - translatedBefore;
		resolved.Imports = assets::GetModelImportsCount() - importsBefore;
		if (bVerify)
		{
			Context.ReleaseBuildService();   // the verify's cooks run services of their own, each over an empty DDC
		}
	}
	// The computed tags of types no worker may construct follow the scan, and the records the resolution above analyzed
	// again: a package's queries read them, so the cook waits for them all, and refuses to cook a record that has none coming.
	std::vector<FString> pending;
	if (!run.Registry->WaitUntilSettled(-1.0, &pending))
	{
		return Context.Fail(
			ExitInternalError,
			pending.empty()
				? FString("cook: the registry's records did not settle")
				: FString::Format(
					"cook: {} still waits for its computed tags ({} record(s) in all): its type went while it was read",
					ToDisplayText(pending.front()), pending.size()));
	}
	bool bFailed = false;
	bool bFirst = true;
	for (const assets::ETarget target : *targets)
	{
		const FStringView targetName = assets::GetTargetDesc(target).Name;
		const std::filesystem::path output = assets::GetCookedDir(root, target);
		if (!std::exchange(bFirst, false))
		{
			start = std::chrono::steady_clock::now();
		}
		const auto seconds = [&start]
		{
			return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		};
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
			PrintCookResult(
				Context, result, targetName, output, seconds(), service->IsWriter(),
				std::exchange(resolved, SResolved {}));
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
			return Context.Fail(
				ExitInternalError,
				FString::Format(
					"cook --verify: the last verify's directory cannot be removed, so its "
					"DDCs would not start empty: {}",
					error));
		}
		SChunkCheck check;
		const assets::SCookResult first =
			CookIntoEmptyDdc(Context, *run.Registry, target, verifyDir / "A", options, error, &check);
		const assets::SCookResult second = error.IsEmpty()
			? CookIntoEmptyDdc(Context, *run.Registry, target, verifyDir / "B", options, error)
			: assets::SCookResult {};
		if (!error.IsEmpty())
		{
			return Context.Fail(ExitInternalError, FString::Format("cook --verify: {}", error));
		}
		if (!first.bSucceeded || !second.bSucceeded)
		{
			PrintCookResult(
				Context, first.bSucceeded ? second : first, targetName, verifyDir, seconds(), false,
				std::exchange(resolved, SResolved {}));
			bFailed = true;
			continue;
		}
		const std::optional<std::vector<FString>> listedA = ListFiles(verifyDir / "A" / "Out", error);
		const std::optional<std::vector<FString>> listedB =
			listedA ? ListFiles(verifyDir / "B" / "Out", error) : std::nullopt;
		if (!listedA || !listedB)
		{
			return Context.Fail(
				ExitInternalError, FString::Format("cook --verify: the cooks cannot be compared: {}", error));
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
			const std::optional<std::vector<uint8>> a =
				platform::ReadFileBytes(verifyDir / "A" / "Out" / file.ToPath());
			const std::optional<std::vector<uint8>> b =
				platform::ReadFileBytes(verifyDir / "B" / "Out" / file.ToPath());
			if (!a || !b || *a != *b)
			{
				differences.push_back(
					FString::Format("{} differs ({} and {} bytes)", file, a ? a->size() : 0u, b ? b->size() : 0u));
			}
		}
		for (const FString& file : filesB)
		{
			if (std::find(filesA.begin(), filesA.end(), file) == filesA.end())
			{
				differences.push_back(FString::Format("{} is only in the second cook", file));
			}
		}
		// The package-side check (M8 decision 2): the first cook's chunks are its DDC values' bytes.
		for (const FString& mismatch : check.Mismatches)
		{
			differences.push_back(FString::Format("the first cook's {}", mismatch));
		}
		for (const FString& difference : differences)
		{
			Context.Print(FString::Format("  DIFFERS {}", difference));
			Context.PrintJson(CJsonObject()
				.AddString("kind", "difference")
				.AddString("target", targetName)
				.AddString("message", difference));
		}
		if (differences.empty())
		{
			if (!platform::RemoveTree(verifyDir, &error))
			{
				Context.PrintError(FString::Format(
					"cook --verify: the verify's directory stays, and the next verify has to remove it: {}", error));
			}
			Context.Print(FString::Format(
				"cook --verify for {}: two cooks from empty DDCs are byte-identical ({} files, cook id {}), and the first "
				"cook's {} chunk(s) of {} asset(s) are its DDC values' bytes; translated {} and {}, imports {} and {}, in {:.2f} s",
				targetName, filesA.size(), first.Report.CookId, check.Chunks, check.Assets, first.Builds.Translated,
				second.Builds.Translated, first.Imports, second.Imports, seconds()));
		}
		else
		{
			Context.Print(FString::Format(
				"cook --verify for {}: {} difference(s) between two cooks from empty DDCs or between the first and its DDC "
				"values; both are kept in {}",
				targetName, differences.size(), ToDisplayText(FString::FromPath(verifyDir))));
			bFailed = true;
		}
		// Each cook's Translate runs and Assimp imports (M9a decision 38): from an empty DDC, each cooked glTF record's once.
		const CJsonObject cooks[] = {
			CJsonObject().AddUInt("translated", first.Builds.Translated).AddUInt("imports", first.Imports),
			CJsonObject().AddUInt("translated", second.Builds.Translated).AddUInt("imports", second.Imports)
		};
		CJsonObject summary;
		summary.AddString("kind", "verify")
			.AddString("target", targetName)
			.AddUInt("files", filesA.size())
			.AddUInt("differences", differences.size())
			.AddString("cookId", first.Report.CookId)
			.AddUInt("assetsChecked", check.Assets)
			.AddUInt("chunksChecked", check.Chunks)
			.AddObjectArray("cooks", cooks)
			.AddUInt("milliseconds", static_cast<uint64>(seconds() * 1000.0))
			.AddUInt(
				"translated",
				first.Builds.Translated + second.Builds.Translated + std::exchange(resolved, SResolved {}).Translates);
		Context.PrintJson(AddToolCounters(summary));
	}
	return bFailed ? ExitProblems : ExitSuccess;
}


int32 RunWhy (CCommandletContext& Context)
{
	if (Context.Arguments.size() != 1u)
	{
		return Context.Fail(
			ExitUsage, "why: takes one asset: a mount path (with #label for a sub-asset) or a unique name");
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
	(void)assets::CBuildStateLog::ReadEntries(
		assets::GetBuildStatePath(Context.GetMountRoot()), [&] (const assets::SBuildStateEntry& Entry)
	{
		if (Entry.Step.Asset != stepAsset)
		{
			return;
		}
		++steps;
		Context.Print(FString::Format(
			"  step {}{}{}: {}, key {}, {} input(s), {} value(s)", Entry.Step.Builder,
			Entry.Step.Label.IsEmpty() ? "" : " #", Entry.Step.Label, assets::GetBuildStatusName(Entry.Status),
			Entry.Key.ToString(), Entry.Inputs.size(), Entry.Locations.size()));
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
		Context.PrintJson(CJsonObject()
			.AddString("kind", "step")
			.AddString("asset", data.MountPath)
			.AddString("builder", Entry.Step.Builder)
			.AddString("label", Entry.Step.Label)
			.AddString("target", Entry.Step.Target)
			.AddString("status", assets::GetBuildStatusName(Entry.Status))
			.AddString("key", Entry.Key.ToString())
			.AddUInt("inputs", Entry.Inputs.size())
			.AddStringArray("diagnostics", Entry.Diagnostics));
	});
	if (steps == 0u)
	{
		Context.Print("  no build step recorded (never built by an owner, or it has no build)");
	}

	// Each target's last cook.
	for (const assets::STargetDesc& target : assets::GetTargets())
	{
		const std::filesystem::path cookDir =
			assets::GetCookedDir(Context.GetMountRoot(), *assets::FindTarget(target.Name));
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
		Context.Print(FString::Format("  cook {}: {}{}{}", target.Name, state, chain.IsEmpty() ? "" : ": ", chain));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "cook")
			.AddString("asset", data.MountPath)
			.AddString("target", target.Name)
			.AddString("state", state)
			.AddString("chain", chain));
	}
	return ExitSuccess;
}


namespace
{
// A value total: how many distinct values (by raw hash), their stored and raw bytes.
struct SDdcValueTotal
{
	uint32 Values = 0u;
	uint64 StoredBytes = 0u;
	uint64 RawBytes = 0u;
	std::unordered_map<FString, bool> Seen;   // raw hashes counted

	void Add (const assets::SDdcValueLocation& Value)
	{
		if (Seen.emplace(Value.RawHash.ToString(), true).second)
		{
			++Values;
			StoredBytes += Value.StoredSize;
			RawBytes += Value.RawSize;
		}
	}
};


// The asset type of a BuildState step's asset ("<guid>" or "<guid>#<16 hex digits of the SubId>", BuildState.h) by the
// run's registry; "(no record)" when the registry no longer has it.
FString GetStepAssetType (const assets::CRegistryView& View, FStringView Asset)
{
	const uint32 hashMark = Asset.Find('#');
	const std::optional<assets::SGuid> guid =
		assets::SGuid::Parse(hashMark == FStringView::NotFound ? Asset : Asset.Left(hashMark));
	const std::optional<uint64> subId = hashMark == FStringView::NotFound
		? std::optional<uint64>(0u)
		: Asset.RightChop(hashMark + 1u).TryParse<uint64>(16u);
	assets::SAssetData data;
	const std::optional<assets::SRecordId> record =
		guid && subId ? View.Find(assets::SAssetId { *guid, *subId }) : std::nullopt;
	if (!record || !View.GetRecord(*record, data) || !assets::CAssetTypeRegistry::Get().IsValid(data.AssetType))
	{
		return "(no record)";
	}
	return FString(assets::CAssetTypeRegistry::Get().Get(data.AssetType).Name);
}

/**
 * What size --ddc counts a step's values under: an importer's Translate step (M9a decision 12: BuildState's { record GUID,
 * the builder an importer names as its TranslateBuilder }) under "Intermediate", the DDC bucket its value lives in - it is
 * no asset of its own, and every step of the file's records reads it - known by its builder alone, so the step of a record
 * the registry no longer has (a deleted model's, kept in BuildState until a GC) is counted there too; any other step under
 * its asset's type.
 */
FString GetStepBucket (const assets::CRegistryView& View, const assets::SBuildStateEntry& Entry)
{
	const FStringView asset = Entry.Step.Asset.View();
	if (asset.Find('#') == FStringView::NotFound)
	{
		for (const assets::SImporterDesc& importer : assets::GetImporters())
		{
			const FString builder = assets::GetTranslateBuilder(importer);
			if (!builder.IsEmpty() && builder == Entry.Step.Builder)
			{
				return "Intermediate";
			}
		}
	}
	return GetStepAssetType(View, asset);
}

/**
 * size --ddc (M8 decision 30; §11.7's size model, its DDC half): per asset type, the DDC values the mount's BuildState
 * points at - every step's latest record (a failed step's last good values included), read without writing - each
 * value once by its raw hash (a texture variant's mip 0 that equals its image's is one value), with its stored and raw
 * bytes; then the total over every type, each value once. What the DDC holds for the project, whichever target built it;
 * whether each value is still in the DDC is `ddc verify`'s.
 */
int32 RunSizeDdc (CCommandletContext& Context)
{
	if (Context.FindOption("target") || Context.FindOption("top"))
	{
		return Context.Fail(
			ExitUsage,
			"size --ddc: takes no --target or --top (the DDC half is the BuildState's, whatever target built it)");
	}
	const std::filesystem::path root = Context.GetMountRoot();
	if (root.empty())
	{
		return Context.Fail(ExitUsage, "size --ddc: needs a project (--project=<file>) or --engine");
	}
	const std::filesystem::path log = assets::GetBuildStatePath(root);
	if (!platform::Stat(log).has_value())
	{
		Context.Print(FString::Format(
			"size --ddc: no {}: nothing has been built for {} by its owner yet", ToDisplayText(FString::FromPath(log)),
			Context.GetMountName()));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "ddc")
			.AddString("buildState", FString::FromPath(log))
			.AddUInt("steps", 0u)
			.AddUInt("values", 0u)
			.AddUInt("storedBytes", 0u)
			.AddUInt("rawBytes", 0u));
		return ExitSuccess;
	}
	SRegistryRun run;
	if (const int32 result = OpenRegistry(Context, "size", {}, run); result != ExitSuccess)
	{
		return result;
	}
	const assets::CRegistryView& view = run.View();
	std::map<FString, SDdcValueTotal, decltype([] (const FString& A, const FString& B)
	{
		return assets::binary::CompareBytes(A.View(), B.View()) < 0;
	})> byType;
	SDdcValueTotal total;
	uint32 steps = 0u;
	FString error;
	const bool bRead = assets::CBuildStateLog::ReadEntries(log, [&] (const assets::SBuildStateEntry& Entry)
	{
		++steps;
		SDdcValueTotal& type = byType[GetStepBucket(view, Entry)];
		for (const assets::SDdcValueLocation& value : Entry.Locations)
		{
			type.Add(value);
			total.Add(value);
		}
	}, &error);
	if (!bRead)
	{
		return Context.Fail(
			ExitInternalError,
			FString::Format("size --ddc: {} cannot be read: {}", ToDisplayText(FString::FromPath(log)), error));
	}
	Context.Print(FString::Format(
		"{}: {} value(s) in the DDC, {} stored, {} raw, that the {} step(s) of {} point at (each value once, by its raw hash)",
		Context.GetMountName(), total.Values, FormatBytes(total.StoredBytes), FormatBytes(total.RawBytes), steps,
		ToDisplayText(FString::FromPath(log))));
	Context.PrintJson(CJsonObject()
		.AddString("kind", "ddc")
		.AddString("buildState", FString::FromPath(log))
		.AddUInt("steps", steps)
		.AddUInt("values", total.Values)
		.AddUInt("storedBytes", total.StoredBytes)
		.AddUInt("rawBytes", total.RawBytes));
	Context.Print("  by asset type:");
	for (const auto& [name, type] : byType)
	{
		Context.Print(FString::Format(
			"    {:<18} {:>6} value(s) {:>12} stored {:>12} raw", name, type.Values, FormatBytes(type.StoredBytes),
			FormatBytes(type.RawBytes)));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "ddcType")
			.AddString("assetType", name)
			.AddUInt("values", type.Values)
			.AddUInt("storedBytes", type.StoredBytes)
			.AddUInt("rawBytes", type.RawBytes));
	}
	return ExitSuccess;
}
}


int32 RunSize (CCommandletContext& Context)
{
	if (!Context.Arguments.empty())
	{
		return Context.Fail(ExitUsage, "size: takes no arguments (size [--target=<T>] [--top=N] | size --ddc)");
	}
	if (Context.HasOption("ddc"))
	{
		return RunSizeDdc(Context);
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
		Context.Print(FString::Format(
			"{}: {} asset(s), {} raw, {} stored, {} in chunk files; {} excluded (cook id {})", report->Target,
			report->Assets.size(), FormatBytes(raw), FormatBytes(stored), FormatBytes(file), report->Excluded.size(),
			report->CookId));
		Context.PrintJson(CJsonObject()
			.AddString("kind", "cook")
			.AddString("target", report->Target)
			.AddUInt("assets", report->Assets.size())
			.AddUInt("rawBytes", raw)
			.AddUInt("storedBytes", stored)
			.AddUInt("fileBytes", file)
			.AddString("cookId", report->CookId));
		Context.Print("  by asset type:");
		for (const assets::SCookReportTotal& total : assets::GetCookReportTypeTotals(*report))
		{
			Context.Print(FString::Format(
				"    {:<18} {:>6} asset(s) {:>12} stored {:>12} raw", total.Name, total.Assets,
				FormatBytes(total.StoredBytes), FormatBytes(total.RawBytes)));
			Context.PrintJson(CJsonObject()
				.AddString("kind", "type")
				.AddString("target", report->Target)
				.AddString("assetType", total.Name)
				.AddUInt("assets", total.Assets)
				.AddUInt("rawBytes", total.RawBytes)
				.AddUInt("storedBytes", total.StoredBytes));
		}
		Context.Print("  by chunk:");
		for (const assets::SCookReportTotal& total : assets::GetCookReportChunkTotals(*report))
		{
			Context.Print(FString::Format(
				"    chunk {:<12} {:>6} asset(s) {:>12} stored {:>12} raw", total.Name, total.Assets,
				FormatBytes(total.StoredBytes), FormatBytes(total.RawBytes)));
			Context.PrintJson(CJsonObject()
				.AddString("kind", "chunk")
				.AddString("target", report->Target)
				.AddString("chunk", total.Name)
				.AddUInt("assets", total.Assets)
				.AddUInt("rawBytes", total.RawBytes)
				.AddUInt("storedBytes", total.StoredBytes));
		}
		if (!report->RegistrySections.empty())
		{
			Context.Print("  the registry, which a package keeps in memory whole, by section:");
		}
		for (const assets::SCookReportRegistrySection& section : report->RegistrySections)
		{
			Context.Print(FString::Format(
				"    {:<18} {:>6} entries {:>12}", section.Name, section.Entries, FormatBytes(section.Bytes)));
			Context.PrintJson(CJsonObject()
				.AddString("kind", "registrySection")
				.AddString("target", report->Target)
				.AddString("section", section.Name)
				.AddUInt("entries", section.Entries)
				.AddUInt("bytes", section.Bytes));
		}
		Context.Print(FString::Format("  the {} largest:", top));
		for (const assets::SCookReportAsset* asset : assets::GetCookReportLargest(*report, top))
		{
			Context.Print(FString::Format(
				"    {:>12}  {}  {}", FormatBytes(asset->StoredBytes), asset->AssetType, ToDisplayText(asset->Path)));
			Context.PrintJson(CJsonObject()
				.AddString("kind", "asset")
				.AddString("target", report->Target)
				.AddString("path", asset->Path)
				.AddString("assetType", asset->AssetType)
				.AddUInt("storedBytes", asset->StoredBytes)
				.AddUInt("rawBytes", asset->RawBytes));
		}
	}
	if (reports == 0u)
	{
		Context.Print("no cook found (FRT.bat assets cook writes Local/Cooked/<Target>/)");
	}
	return ExitSuccess;
}
}
