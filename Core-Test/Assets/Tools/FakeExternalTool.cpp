#include "Assets/Tools/FakeExternalTool.h"

#include <chrono>
#include <cstring>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Text/JsonWriter.h"


namespace frt::test
{
namespace
{
// The fake's [Tools] key (SExternalToolInfo::ExeSetting).
constexpr FStringLiteral FakeToolExeSetting = "FakeToolExe";

// FILETIME ticks (100 ns since 1601-01-01 UTC) of 1970-01-01 UTC: os.stat's st_mtime_ns counts from there.
constexpr int64 UnixEpochFileTime = 116444736000000000ll;

[[nodiscard]] FString PathKey (const std::filesystem::path& Path)
{
	return FString::FromPath(platform::NormalizePath(Path));
}
}


assets::SToolInput StatToolInput (const std::filesystem::path& Path)
{
	assets::SToolInput input;
	input.AbsolutePath = FString::FromPath(Path);
	if (const std::optional<platform::SFileStat> stat = platform::Stat(Path); stat && !stat->bDirectory)
	{
		input.bExists = true;
		input.Size = stat->Size;
		input.LastWriteTimeNs = (stat->LastWriteTime - UnixEpochFileTime) * 100;
		std::memcpy(&input.FileIndex, stat->Identity.Bytes + 8u, sizeof(input.FileIndex));   // the file id's low 64 bits
	}
	return input;
}


// ---------------- CFakeExternalTool ----------------

CFakeExternalTool::CFakeExternalTool (FStringLiteral Name, bool bDeterministic)
	: Info { Name, FakeToolExeSetting, bDeterministic }
{
	Identity.Exe = FString::Format("C:/Fake Tools/{}/{}.exe", Name, Name);
	Identity.Version = "1.0.0 000000000000 fake_exporter 1.0.0";
	Identity.ScriptHash = hash::HashContent(FStringView("the fake tool's script").AsBytes());
	Identity.BridgeVersion = assets::SGuid {
		{ 0x6f, 0x1e, 0x2a, 0x93, 0x4c, 0x55, 0x4e, 0x0b, 0x9d, 0x31, 0x70, 0xa8, 0x2b, 0xc4, 0x5e, 0x17 }
	};
}

bool CFakeExternalTool::Locate (assets::SToolIdentity& Out, FString& OutReason)
{
	const std::lock_guard lock(Mutex);
	++Locates;
	Out.ScriptHash = Identity.ScriptHash;   // the script's hash whatever the answer (IExternalTool::Locate)
	if (MissingReason.has_value())
	{
		OutReason = *MissingReason;
		return false;
	}
	if (bStartFailed)
	{
		OutReason = DescribeStartFailure();
		return false;
	}
	Out = Identity;
	if (bColdCache && !bProcessRunning)
	{
		Out.Version.Clear();
	}
	return true;
}

bool CFakeExternalTool::EnsureIdentity (assets::SToolIdentity& Out, FString& OutReason)
{
	const std::lock_guard lock(Mutex);
	if (MissingReason.has_value() || bStartFailed)
	{
		OutReason = MissingReason.value_or(DescribeStartFailure());
		return false;
	}
	if (Outcome == EFakeToolOutcome::StartFailure && OutcomeRuns > 0u)
	{
		Starts += 2u;
		bStartFailed = true;
		if (OutcomeRuns != UINT32_MAX)
		{
			--OutcomeRuns;
		}
		OutReason = DescribeStartFailure();
		return false;
	}
	StartProcess(false);
	Out = Identity;
	return true;
}

assets::EBuildResult CFakeExternalTool::Run (const assets::SToolRequest& Request, assets::SToolResult& Out)
{
	std::unique_lock lock(Mutex);
	++Runs;
	Requests.push_back(Request);
	Out = assets::SToolResult {};
	EFakeToolOutcome outcome = OutcomeRuns > 0u ? Outcome : EFakeToolOutcome::Exported;
	if (OutcomeRuns > 0u && OutcomeRuns != UINT32_MAX)
	{
		--OutcomeRuns;
	}
	if (Request.bDebugCrash)
	{
		outcome = EFakeToolOutcome::Crashed;
	}
	if (MissingReason.has_value() || bStartFailed)
	{
		Out.Log = FString::Format("{} is not available: {}", Info.Name, MissingReason.value_or(DescribeStartFailure()));
		return assets::EBuildResult::Failed;
	}
	if (outcome == EFakeToolOutcome::StartFailure)
	{
		Starts += 2u;   // the start and its one retry (decision 18)
		bStartFailed = true;
		bProcessRunning = false;
		Out.Log = DescribeStartFailure();
		return assets::EBuildResult::Failed;
	}
	StartProcess(Request.bFreshProcess);
	Out.Identity = Identity;

	// The latch (HoldExports), then the export's time: DelayMs, and the request's own on top; Abort ends either.
	const uint64 abortGeneration = AbortGeneration;
	if (bHolding)
	{
		const uint64 arrival = Arrivals++;
		++Held;
		(void)Wake.wait_for(
			lock, std::chrono::milliseconds(HoldBoundMs),
			[&] { return !bHolding || arrival < Admitted || AbortGeneration != abortGeneration; });
		--Held;
		if (AbortGeneration != abortGeneration)
		{
			Out.Log = FString::Format("{}: the request was cancelled (Abort)", Info.Name);
			return assets::EBuildResult::Cancelled;
		}
	}
	const uint32 delayMs = DelayMs + Request.DebugDelayMs;
	if (delayMs > 0u
		&& Wake.wait_for(lock, std::chrono::milliseconds(delayMs), [&] { return AbortGeneration != abortGeneration; }))
	{
		Out.Log = FString::Format("{}: the request was cancelled (Abort)", Info.Name);
		return assets::EBuildResult::Cancelled;
	}
	if (AbortGeneration != abortGeneration)
	{
		Out.Log = FString::Format("{}: the request was cancelled (Abort)", Info.Name);
		return assets::EBuildResult::Cancelled;
	}

	// Decision 24's warm-up (SToolRequest::bWarmUpIfFresh): a process that has served nothing exports the source once first,
	// and that export is dropped; the request's answer is its second export, in the same process. Only the counters see it:
	// the dropped export moves the nondeterministic and leaky bytes on, and nothing else of the request.
	const std::filesystem::path source = Request.Source.ToPath();
	FString warmUp;
	if (Request.bWarmUpIfFresh && ProcessExports == 0u)
	{
		++ExportCounter;
		++ProcessExports;
		++ExportsMade;
		warmUp = FString::Format(
			"[fake] {}: exported {} once first, in a process that had served nothing, and dropped that export (the "
			"warm-up)\n",
			Info.Name, Request.Source);
	}

	// The canned export's inputs are statted first, as the export script stats them before Blender reads them (decision 22):
	// a file Mutate changes below is reported with its stat from before the change.
	const auto canned = Exports.find(PathKey(source));
	std::vector<assets::SToolInput> inputs;
	if (canned != Exports.end())
	{
		for (const std::filesystem::path& input : canned->second.Inputs)
		{
			inputs.push_back(StatToolInput(input));
		}
	}

	// Mutate: the file changes inside the run.
	if (MutateRuns > 0u && !MutatePath.empty())
	{
		--MutateRuns;
		std::vector<uint8> bytes = platform::ReadFileBytesUncached(MutatePath).value_or(std::vector<uint8> {});
		bytes.push_back(static_cast<uint8>(MutateRuns + 1u));
		(void)platform::WriteFileBytes(MutatePath, bytes);
	}

	if (outcome == EFakeToolOutcome::Failed)
	{
		++ProcessExports;
		++ExportsMade;
		Out.Log = FString::Format("{}[fake] {}: the tool failed (as the test asked)", warmUp, Info.Name);
		return assets::EBuildResult::Failed;
	}
	if (outcome == EFakeToolOutcome::Crashed)
	{
		++Starts;   // the retry's process, which crashed too
		bProcessRunning = false;
		ProcessExports = 0u;
		Out.bCrashed = true;
		Out.Log = FString::Format(
			"{}[fake] {}: the process crashed during the request, and so did the retry's", warmUp, Info.Name);
		return assets::EBuildResult::Failed;
	}

	if (canned != Exports.end())
	{
		Out.Files = canned->second.Files;
		Out.Inputs = std::move(inputs);
		Out.PassThrough = canned->second.PassThrough;
		Out.Warnings = canned->second.Warnings;
	}
	else
	{
		std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(source);
		if (!bytes)
		{
			++ProcessExports;
			++ExportsMade;
			Out.Log = FString::Format("{}[fake] {}: cannot read {}", warmUp, Info.Name, Request.Source);
			return assets::EBuildResult::Failed;
		}
		Out.Files.push_back(assets::SToolFile { FString("export.gltf"), std::move(*bytes) });
	}
	++ExportCounter;
	if (!Out.Files.empty() && bNondeterministic)
	{
		Out.Files.front().Bytes.push_back(static_cast<uint8>(ExportCounter));
	}
	if (!Out.Files.empty() && bLeaky)
	{
		Out.Files.front().Bytes.push_back(static_cast<uint8>(ProcessExports));
	}
	++ProcessExports;
	++ExportsMade;
	Out.Log = FString::Format("{}[fake] {}: exported {}", warmUp, Info.Name, Request.Source);
	return assets::EBuildResult::Ok;
}

void CFakeExternalTool::Abort ()
{
	{
		const std::lock_guard lock(Mutex);
		++AbortGeneration;
		bProcessRunning = false;
		ProcessExports = 0u;
	}
	Wake.notify_all();
}

void CFakeExternalTool::Shutdown ()
{
	const std::lock_guard lock(Mutex);
	++Shutdowns;
	bProcessRunning = false;
	ProcessExports = 0u;
}

void CFakeExternalTool::SetIdentity (assets::SToolIdentity InIdentity)
{
	const std::lock_guard lock(Mutex);
	Identity = std::move(InIdentity);
}

assets::SToolIdentity CFakeExternalTool::GetIdentity () const
{
	const std::lock_guard lock(Mutex);
	return Identity;
}

void CFakeExternalTool::SetMissing (FString Reason)
{
	const std::lock_guard lock(Mutex);
	MissingReason = std::move(Reason);
}

void CFakeExternalTool::SetFound ()
{
	const std::lock_guard lock(Mutex);
	MissingReason.reset();
	bStartFailed = false;
}

void CFakeExternalTool::SetColdCache (bool bCold)
{
	const std::lock_guard lock(Mutex);
	bColdCache = bCold;
}

void CFakeExternalTool::SetExport (const std::filesystem::path& Source, SFakeToolExport Export)
{
	const std::lock_guard lock(Mutex);
	Exports[PathKey(Source)] = std::move(Export);
}

void CFakeExternalTool::SetDelayMs (uint32 InDelayMs)
{
	const std::lock_guard lock(Mutex);
	DelayMs = InDelayMs;
}

void CFakeExternalTool::HoldExports ()
{
	const std::lock_guard lock(Mutex);
	bHolding = true;
	Admitted = Arrivals;   // no permit left from an earlier hold
}

void CFakeExternalTool::ReleaseExports (uint32 Count)
{
	{
		const std::lock_guard lock(Mutex);
		Admitted += Count;
	}
	Wake.notify_all();
}

void CFakeExternalTool::OpenExports ()
{
	{
		const std::lock_guard lock(Mutex);
		bHolding = false;
	}
	Wake.notify_all();
}

uint32 CFakeExternalTool::GetHeld () const
{
	const std::lock_guard lock(Mutex);
	return Held;
}

void CFakeExternalTool::SetMutate (const std::filesystem::path& Path, uint32 InRuns)
{
	const std::lock_guard lock(Mutex);
	MutatePath = Path;
	MutateRuns = InRuns;
}

void CFakeExternalTool::SetNondeterministic (bool bValue)
{
	const std::lock_guard lock(Mutex);
	bNondeterministic = bValue;
}

void CFakeExternalTool::SetLeaky (bool bValue)
{
	const std::lock_guard lock(Mutex);
	bLeaky = bValue;
}

void CFakeExternalTool::SetOutcome (EFakeToolOutcome InOutcome, uint32 InRuns)
{
	const std::lock_guard lock(Mutex);
	Outcome = InOutcome;
	OutcomeRuns = InOutcome == EFakeToolOutcome::Exported ? 0u : InRuns;
}

uint32 CFakeExternalTool::GetStarts () const
{
	const std::lock_guard lock(Mutex);
	return Starts;
}

uint32 CFakeExternalTool::GetRuns () const
{
	const std::lock_guard lock(Mutex);
	return Runs;
}

uint32 CFakeExternalTool::GetLocates () const
{
	const std::lock_guard lock(Mutex);
	return Locates;
}

uint32 CFakeExternalTool::GetExports () const
{
	const std::lock_guard lock(Mutex);
	return ExportsMade;
}

uint32 CFakeExternalTool::GetShutdowns () const
{
	const std::lock_guard lock(Mutex);
	return Shutdowns;
}

bool CFakeExternalTool::IsProcessRunning () const
{
	const std::lock_guard lock(Mutex);
	return bProcessRunning;
}

std::vector<assets::SToolRequest> CFakeExternalTool::GetRequests () const
{
	const std::lock_guard lock(Mutex);
	return Requests;
}

void CFakeExternalTool::StartProcess (bool bFresh)
{
	if (bProcessRunning && !bFresh)
	{
		return;
	}
	++Starts;
	bProcessRunning = true;
	ProcessExports = 0u;
}

FString CFakeExternalTool::DescribeStartFailure () const
{
	return FString::Format("{} at {} could not start: the fake was told to fail its start", Info.Name, Identity.Exe);
}


// ---------------- CFakeToolImporter ----------------


namespace
{
constexpr FStringLiteral FakeToolExtensions[] = { ".faketool" };
}


CFakeToolImporter::CFakeToolImporter (FStringLiteral InTool)
	: Tool(InTool)
{
	Desc.Name = FakeToolImporterName;
	Desc.Extensions = FakeToolExtensions;
	Desc.AnalyzeVersion = assets::SGuid {
		{ 0x2e, 0x7c, 0x45, 0x91, 0x0a, 0xb3, 0x4d, 0x68, 0x86, 0x1f, 0xd2, 0x5e, 0x73, 0x09, 0xc4, 0xa1 }
	};
	Desc.MainType = assets::EAssetTypeIndex::Raw;
	Desc.bAvailable = true;
}

bool CFakeToolImporter::Analyze (
	const assets::SAnalyzeInput& /*In*/,
	const assets::SResolvedSettings& /*Settings*/,
	assets::SAnalyzeResult& Out) const
{
	// The record alone: its labels are the Translate's (a tool importer's Analyze reads no export).
	if (bLabelsPending.load(std::memory_order_acquire))
	{
		Out.Flags |= assets::ERecordFlags::LabelsPending;
	}
	return true;
}

void CFakeToolImporter::GetBuilds (
	const assets::SAnalyzeResult& /*Analysis*/,
	std::vector<assets::SBuildRequest>& /*Out*/) const
{}

assets::EBuildResult CFakeToolImporter::Translate (
	assets::IBuildContext& Context,
	const assets::SResolvedSettings& /*Settings*/,
	assets::SBuildOutputs& Out) const
{
	assets::SToolRequest request;
	request.Tool = Tool;
	assets::SToolResult result;
	if (Context.RunTool(request, result) != assets::EInputResult::Ok)
	{
		return assets::EBuildResult::Failed;   // RunTool reported why
	}
	std::vector<uint8>& intermediate = Out.Add(FakeToolIntermediateValueName);
	FString labels;
	for (const assets::SToolFile& file : result.Files)
	{
		const FString head = FString::Format("{}\n{}\n", file.Name, file.Bytes.size());
		const std::span<const uint8> headBytes = head.View().AsBytes();
		intermediate.insert(intermediate.end(), headBytes.begin(), headBytes.end());
		intermediate.insert(intermediate.end(), file.Bytes.begin(), file.Bytes.end());
		labels.AppendFormat(
			"{}\n", json::CJsonObject().AddString("label", FString::Format("part:{}", file.Name).View()).ToString());
	}
	for (const assets::SToolInput& input : result.Inputs)
	{
		labels.AppendFormat(
			"{}\n",
			json::CJsonObject().AddString("input", input.MountPath.View()).AddBool("exists", input.bExists).ToString());
	}
	const std::span<const uint8> labelBytes = labels.View().AsBytes();
	std::vector<uint8>& value = Out.Add(FakeToolLabelsValueName);
	value.assign(labelBytes.begin(), labelBytes.end());
	return assets::EBuildResult::Ok;
}
}
