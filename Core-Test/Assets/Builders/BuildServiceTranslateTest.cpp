// The build service's Translate step (Assets/Pipeline/BuildService.h; M9a decisions 12 and 16, piece P9), over a scratch
// project with non-ASCII paths and a DDC of its own (never the machine's). A test importer ("Test.TranslatingImporter",
// frt.GltfSettings: every field Analyze-relevant, as Model.Gltf's) gets a Translate step through the test seam
// (CScopedTranslateRowForTest, until K9b's Translate:Model.Gltf row exists); its counting Translate reads the source, a
// companion data file (ReadInputFile) and a probed texture path (ResolvePath) and writes the value "Intermediate"; two test
// builders read it through GetIntermediate - one for the record (asking GetSubAssetRemap for each part's label) and one
// for each of its two `part:` sub-assets. Invariants:
// - the importer translates once for the record's three steps, requested one after the other, and once when the three
//   are scheduled at once on 8 workers (each needs the Translate step before its builder runs; a barrier in the builders
//   holds the three until all are there); the Translate step records its BuildState entry (step { record GUID,
//   TranslateBuilder }, its value's name, its inputs and the companion's stamp) although nothing requested it, and its
//   steps key its value by output hash (§7.4 "Declared"), not the source, and run their builders once;
// - a warm start translates nothing, runs no builder and reads no source: every step - the three and the Translate step -
//   is a main-thread state hit (StateHits 4), with no DDC read and nothing appended; over a DDC that lost its records,
//   decision 36's rebuild after the main asset's failed read, which finds the intermediate gone as well, keeps its repair
//   for the run after the intermediate's: the main asset is rebuilt and its Header reads back;
// - a read-only service (as the in-place hosts open it) translates and builds from an empty DDC with no state append, the
//   owner's BuildState.log unchanged in bytes and write time;
// - a settings edit translates again and rebuilds the three steps; a `SubAssets.Remap` edit rebuilds only the step that
//   asked GetSubAssetRemap, running no other builder and translating nothing; a source edit translates again, and when
//   the intermediate's bytes do not change (a comment line) no step builds again and every output stays where it was
//   (early cutoff), while an edit of what it reads rebuilds them; an edit of the companion (a ReadInputFile input) and a
//   texture added at the probed path (a ResolvePath input that answered nothing) each translate again;
// - a step keys only the Translate values its builder reads (the cross-piece review's texture-2): with two embedded images
//   (values Image:<name>, built by the image builder from that value alone) and a label table (Labels, read by none), one
//   image repainted rebuilds that image's step alone, an edit of the intermediate rebuilds the record and its parts and no
//   image, an edit of the label table rebuilds nothing, and a warm start over it is a main-thread state hit for every step;
// - five models' steps, keyed by their own intermediates, each have a DDC manifest of their own: a start without
//   BuildState over the same DDC is all DDC hits (one manifest per builder and label, 4 input sets kept, would not be);
// - byte-identical sources in three folders each translate from their own folder's companion and texture (a Translate key
//   holds its source's mount path, the folder where what it reads and probes resolves with it), and two checkouts of one
//   project key a Translate step alike (a mount path, never a disk path), so the second translates and builds nothing;
// - `--determinism-check` over the three steps checks their Translate step too, once (§7.7: Assimp's determinism is proven
//   by it), and reports no BUILD002; over a Translate whose runs differ, it fails each of the three with BUILD002 naming
//   the Translate step, one mismatch counted; from an empty DDC over a kept BuildState (a fresh FRT_DDC_DIR, a collected DDC)
//   the intermediate its checks read, and the main asset's output a ".tupl" record's check reads through GetUpstream (the
//   test family's Test.Upstream), are state hits with no record behind them: each is repaired (decision 36) and the checks
//   that failed on it run again, kMaxUpstreamRepairRetries times at most, so every check passes;
// - a Translate failure fails each of the three once, with BUILD001 naming the Translate step, and the recorded failure
//   holds - no second translation - in this service and the next; a transient build of the record's main asset fails on
//   it too, and says why: GetFailure answers the scheduler's line and the Translate step's own failure, and each line is
//   the transient build's warning;
// - a step whose record's importer has no Translate step gets Missing from GetIntermediate, with BUILD001 naming it; a
//   Translate name with neither a BuilderVersions.inl row nor a seam has no key version: BUILD003;
// - a Translate step needs no other step: its GetUpstream answers Missing with BUILD001, and one that returns NeedInputs
//   anyway fails with BUILD001, so each of its runs ends in a commit, and a retried step that failed on it settles on the
//   Translate run planned with the Retry (within a bounded pump); the commit of a Translate run planned before a Retry, still
//   queued when a sibling's need plans the next run with the Retry, is recorded before that plan and never answers it; a
//   Retry of a step fed by its record's Translate step plans the record's other failed steps anew (DrainChanged lists them):
//   a part that failed on the record's failed Translate step is Ready once the retried main asset's Translate succeeds,
//   while a failed step of another record keeps its Failed memo; a Translate plan made after a run planned with the Retry was
//   cancelled before it committed (the record's Translate-Retry state Running) carries the Retry too (T4c);
// - M9c (decisions 29 and 30): EnsureTranslate builds the record's Translate step alone, through a step even when warm, and
//   the translate-ready hook hears of each commit of a Translate step whose importer names an external tool (the seam's
//   "FakeTool", which the fake tool stands for), with Ready or Failed, and of no other; Quiesce cancels an EnsureTranslate
//   request still queued and lets the running one commit; EnsureTranslate's answer is decided as of the oldest plan its run
//   rests on (one it joined, planned before a save, is asked again); a Retry asks a settled failure again, and a
//   LabelsPending record's Retry is its Translate step's;
// - M9c, piece S: O-MC-1's fix A (decision 52) - a rebuild after a failed read that fails in its builder publishes nothing
//   (not the location the read failed on), records no last good output beside the failure, and the chunk source forgets it;
//   a step that failed on a failed upstream says why that upstream failed; the plan rules (decisions 30 and 37) - an
//   ImporterUnavailable record of a tool importer fails each of its assets with IMP010 and builds nothing; a LabelsPending
//   record without labels answers Building and escalates its Translate step to the request's priority, then fails with that
//   step's failure; planned as another step's need, its EnsureTranslate is deferred to the next commit point (S0-8).
// Seen failing, each against a mutation of BuildService.cpp: no Upstream rule on the main thread (M8's: the warm, settings,
// Remap and source-edit cases' next starts); no upstream commit (no Translate entry, nothing warm); the steps keying their
// source (no early cutoff); no stamp fallback for a File input; GetSubAssetRemap answering none; a Translate step per
// requesting step (the 8-worker case translates 3 times, its Translate taking 100 ms so that no step finds another's value
// stored first); a read-only service's logs opened for appending; no BUILD001 naming the Translate step. The fix pass's
// cases were seen failing against P9's first tip (7fb0d928's BuildService.cpp): see each case.
// Dev builds only (the build service is a dev tool); every wait bounded (EnsureNow and PumpUntil with deadlines, a
// barrier of 10 s at most).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Builders/BusyWorkers.h"
#include "Assets/Builders/TestBuilders.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/BuildState.h"
#include "Assets/BuilderGuard.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Editing/DocumentSnapshot.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/RecordFrames.h"
#include "Assets/Registry/AssetRegistryTestAccess.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/FakeExternalTool.h"
#include "BuildConfig.h"
#include "Hash/Compression.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// ---------------- What the test pipeline counts ----------------

std::atomic<uint32> GTranslateRuns { 0u };   // the importer's Translate calls
std::atomic<uint32> GMainRuns { 0u };        // the record's builder's Build calls ...
std::atomic<uint32> GMainBuilds { 0u };      // ... that built (GetIntermediate answered)
std::atomic<uint32> GPartRuns { 0u };
std::atomic<uint32> GPartBuilds { 0u };
// The image builder's builds of each embedded image, by the image's name (the cross-piece review's texture-2 case).
std::mutex GImageBuildsMutex;
std::map<FString, uint32> GImageBuilds;
std::atomic<uint32> GSourceReads { 0u };   // ReadSource calls of any step (the service's read hook)
// The barrier the builders meet before they ask GetIntermediate: off at 0; else each of the first Expected runs waits (10 s
// at most) until all have arrived, and every later run passes.
std::atomic<uint32> GBarrierExpected { 0u };
std::atomic<uint32> GBarrierArrived { 0u };
// How long the importer's Translate takes, in ms: long enough, where a case sets it, that Translate steps made at once
// for one record would all run before any stored its value (so sharing one step is what keeps the count at 1).
std::atomic<uint32> GTranslateDelayMs { 0u };
// While set when a Translate call starts, it fails that call (BUILD001) after it reads the source - so a held Translate
// fails as it was asked when it started, whatever the toggle says when it is let go - recording no input: a failure a later
// plan finds again unless that plan carries a Retry.
std::atomic<bool> GTranslateFails { false };
// HoldTheTranslatesInTurn: the Translate run that came k-th waits until this reaches k (or GTranslateRelease).
std::atomic<uint32> GTranslateTurns { 0u };
// While set, the record's main builder fails (an error, no BUILD code) once it has read the intermediate: a builder's own
// failure, which BuildState records under the key it failed with (O-MC-1's fix A cases).
std::atomic<bool> GMainFails { false };

void ResetCounts ()
{
	for (std::atomic<uint32>* count : {
		&GTranslateRuns, &GMainRuns, &GMainBuilds, &GPartRuns, &GPartBuilds, &GSourceReads, &GBarrierExpected,
		&GBarrierArrived, &GTranslateDelayMs, &GTranslateTurns
	})
	{
		count->store(0u, std::memory_order_release);
	}
	GTranslateFails.store(false, std::memory_order_release);
	GMainFails.store(false, std::memory_order_release);
	const std::lock_guard<std::mutex> lock(GImageBuildsMutex);
	GImageBuilds.clear();
}

// How many times the image builder built the embedded image Name since the counts were reset.
uint32 ImageBuildsOf (FStringView Name)
{
	const std::lock_guard<std::mutex> lock(GImageBuildsMutex);
	const auto it = GImageBuilds.find(FString(Name));
	return it != GImageBuilds.end() ? it->second : 0u;
}

void CountSourceRead (const SBuildStepId& /*Step*/)
{
	GSourceReads.fetch_add(1u, std::memory_order_acq_rel);
}

// CountSourceRead, and the record's Translate step held inside its Translate (its ReadSource call, after its plan read the
// source) until GTranslateRelease (10 s at most, so a failed case never hangs).
std::atomic<uint32> GTranslateHeld { 0u };
std::atomic<bool> GTranslateRelease { true };

void HoldTheTranslate (const SBuildStepId& Step);
void HoldTheTranslatesInTurn (const SBuildStepId& Step);


// A case's hold of Translate steps: nothing released until the case lets go, and released however it ends.
struct SHoldTheTranslate
{
	SHoldTheTranslate ()
	{
		GTranslateHeld.store(0u, std::memory_order_release);
		GTranslateRelease.store(false, std::memory_order_release);
	}

	~SHoldTheTranslate () { GTranslateRelease.store(true, std::memory_order_release); }

	SHoldTheTranslate (const SHoldTheTranslate&) = delete;
	SHoldTheTranslate& operator= (const SHoldTheTranslate&) = delete;
};


void MeetAtTheBarrier ()
{
	const uint32 expected = GBarrierExpected.load(std::memory_order_acquire);
	if (expected == 0u || GBarrierArrived.fetch_add(1u, std::memory_order_acq_rel) >= expected)
	{
		return;
	}
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (GBarrierArrived.load(std::memory_order_acquire) < expected && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

FStringView AsText (std::span<const uint8> Bytes)
{
	return FStringView(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size()));
}

std::vector<uint8> ToBytes (FStringView Text)
{
	return std::vector<uint8>(
		reinterpret_cast<const uint8*>(Text.GetData()), reinterpret_cast<const uint8*>(Text.GetData()) + Text.Len());
}

// The lines of Text, without line breaks.
std::vector<FStringView> SplitLines (FStringView Text)
{
	std::vector<FStringView> lines;
	FStringView rest = Text;
	while (!rest.IsEmpty())
	{
		const FStringView line = rest.ConsumeToken('\n');
		if (!line.IsEmpty())
		{
			lines.push_back(line);
		}
	}
	return lines;
}


// ---------------- The importers ----------------

constexpr FStringLiteral TranslatingImporterName = "Test.TranslatingImporter";
constexpr FStringLiteral TranslateBuilderName = "Translate:Test.TranslatingImporter";
constexpr FStringLiteral TranslateVersionGuid = "7b2e9c4d1a3f4e5b8c6d0e1f2a3b4c5d";
constexpr FStringLiteral MainBuilderName = "Test.TranslatedMain";
constexpr FStringLiteral PartBuilderName = "Test.TranslatedPart";
constexpr FStringLiteral ImageBuilderName = "Test.TranslatedImage";
constexpr FStringLiteral PartLabels[] = { "part:alpha", "part:beta" };
constexpr FStringLiteral TranslatingExtensions[] = { ".tlate" };
constexpr FStringLiteral PlainExtensions[] = { ".notl" };
constexpr FStringLiteral UpstreamReaderExtensions[] = { ".tupl" };


/**
 * ".tlate" files: an frt.Raw record with the sub-assets part:alpha and part:beta, the record built by the main builder and
 * each part by the part builder. Analyze hashes the file (as Model.Gltf's reads a .gltf whole) and declares every
 * "bin <name>" line's file a companion. Translate reads the source and, line by line: "bin <name>" reads that file beside it
 * (ReadInputFile) and writes its content hash; "texture <name>" probes that path (ResolvePath) and writes the id it answers;
 * "# ..." is a comment it skips; "fail" fails it with BUILD001, "fail at <n>" while the ScaleFactor is that; "nondeterministic" writes how many Translate calls there
 * were (so no two runs write the same bytes); "upstream <mount path>" asks for that asset's Header (GetUpstream: NotReady
 * returns NeedInputs, anything but Ok fails it); "needinputs" returns NeedInputs having asked for nothing; "image <name> <text>"
 * writes the value Image:<name> with <text> (an embedded image: Analyze declares its sub-asset image:<name>, which the image
 * builder builds from that value alone) and "labels <text>" the value Labels (a tool's label table, which no builder reads),
 * neither of them in the intermediate; any other line it copies. Then the resolved ScaleFactor.
 */
class CTranslatingImporter final : public IAssetImporter
{
public:
	CTranslatingImporter ()
	{
		Desc.Name = TranslatingImporterName;
		Desc.Extensions = TranslatingExtensions;
		Desc.AnalyzeVersion = SGuid::Parse("3c1d5e7f9a2b4c6d8e0f1a2b3c4d5e6f").value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::Raw;
		Desc.SettingsType = "frt.GltfSettings";
		Desc.bAvailable = true;
	}

	virtual const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (
		const SAnalyzeInput& In,
		const SResolvedSettings& /*Settings*/,
		SAnalyzeResult& Out) const override
	{
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(In.Path);
		if (!bytes)
		{
			return false;
		}
		Out.ContentHash = hash::HashContent(*bytes);
		const FStringView folder = GetMountPathParent(In.FileMountPath);
		std::vector<FString> images;
		for (FStringView line : SplitLines(AsText(*bytes)))
		{
			if (line.RemoveFromStart("bin "))
			{
				Out.Companions.push_back(FString::Format("{}/{}", folder, line));
			}
			else if (line.RemoveFromStart("image "))
			{
				images.push_back(FString::Format("image:{}", line.ConsumeToken(' ')));
			}
		}
		for (const FStringLiteral label : PartLabels)
		{
			SSubEntryDecl& sub = Out.SubEntries.emplace_back();
			sub.Label = label;
			sub.SubId = MakeSubId(label);
			sub.Type = GetReflectedTypeOf(EAssetTypeIndex::Raw);
		}
		for (FString& label : images)
		{
			SSubEntryDecl& sub = Out.SubEntries.emplace_back();
			sub.SubId = MakeSubId(label.View());
			sub.Label = std::move(label);
			sub.Type = GetReflectedTypeOf(EAssetTypeIndex::Raw);
		}
		return true;
	}

	virtual void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
	{
		Out.push_back(SBuildRequest { MainBuilderName, 0u });
		for (const SSubEntryDecl& sub : Analysis.SubEntries)
		{
			if (sub.Label.View().StartsWith("part:"))
			{
				Out.push_back(SBuildRequest { PartBuilderName, sub.SubId });
			}
			else if (sub.Label.View().StartsWith("image:"))
			{
				Out.push_back(SBuildRequest { ImageBuilderName, sub.SubId });
			}
		}
	}

	virtual EBuildResult Translate (
		IBuildContext& Context,
		const SResolvedSettings& Settings,
		SBuildOutputs& Out) const override
	{
		GTranslateRuns.fetch_add(1u, std::memory_order_acq_rel);
		const bool bFail = GTranslateFails.load(std::memory_order_acquire);
		static std::atomic<uint32> runs { 0u };   // never reset: no two runs in the process write the same "run" line
		const uint32 run = runs.fetch_add(1u, std::memory_order_acq_rel) + 1u;
		std::this_thread::sleep_for(std::chrono::milliseconds(GTranslateDelayMs.load(std::memory_order_acquire)));
		const FStringView folder = GetMountPathParent(Context.GetAsset().MountPath);
		const std::span<const uint8> source = Context.ReadSource();
		if (bFail)
		{
			SDiagnostic diagnostic;
			diagnostic.Code = Build001;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message = "Test.TranslatingImporter: asked to fail (GTranslateFails)";
			Context.Report(diagnostic);
			return EBuildResult::Failed;
		}
		std::vector<uint8>& value = Out.Add("Intermediate");
		test::detail::AppendText(value, "intermediate\n");
		// The other values (an embedded image's, the label table), added after the intermediate is written: Out.Add moves the
		// values it holds, so the intermediate's bytes are filled first.
		std::vector<std::pair<FString, FString>> others;
		for (FStringView line : SplitLines(AsText(source)))
		{
			if (line.StartsWith('#'))
			{
				continue;
			}
			if (line == "fail")
			{
				SDiagnostic diagnostic;
				diagnostic.Code = Build001;
				diagnostic.Severity = ESeverity::Error;
				diagnostic.Message = "Test.TranslatingImporter: the source asks to fail";
				Context.Report(diagnostic);
				return EBuildResult::Failed;
			}
			if (line.RemoveFromStart("fail at "))
			{
				if (FString::Format("{}", FindSettingValue(Settings, "ScaleFactor")) == line)
				{
					return EBuildResult::Failed;
				}
				continue;
			}
			if (line.RemoveFromStart("bin "))
			{
				std::vector<uint8> bytes;
				const EInputResult read = Context.ReadInputFile(FString::Format("{}/{}", folder, line).View(), bytes);
				test::detail::AppendText(
					value,
					FString::Format(
						"bin {}: {}\n", line,
						read == EInputResult::Ok ? hash::HashContent(bytes).ToString() : FString("missing")).View());
				continue;
			}
			if (line.RemoveFromStart("texture "))
			{
				const SAssetId id = Context.ResolvePath(FString::Format("{}/{}", folder, line).View(), FStringView());
				test::detail::AppendText(
					value,
					FString::Format("texture {}: {}\n", line, id.IsValid() ? id.Guid.ToString() : FString("none"))
						.View());
				continue;
			}
			if (line == "nondeterministic")
			{
				test::detail::AppendText(value, FString::Format("run {}\n", run).View());
				continue;
			}
			if (line.RemoveFromStart("upstream "))
			{
				SBlobView blob;
				const EInputResult read = Context.GetUpstream(Context.ResolvePath(line, FStringView()), "Header", blob);
				if (read == EInputResult::NotReady)
				{
					return EBuildResult::NeedInputs;
				}
				if (read != EInputResult::Ok)
				{
					SDiagnostic diagnostic;
					diagnostic.Code = Build001;
					diagnostic.Severity = ESeverity::Error;
					diagnostic.Message = FString::Format("Test.TranslatingImporter: no upstream {}", line);
					Context.Report(diagnostic);
					return EBuildResult::Failed;
				}
				test::detail::AppendText(
					value, FString::Format("upstream {}: {}\n", line, blob.Hash.ToString()).View());
				continue;
			}
			if (line == "needinputs")
			{
				return EBuildResult::NeedInputs;
			}
			if (line.RemoveFromStart("image "))
			{
				const FStringView name = line.ConsumeToken(' ');
				others.emplace_back(FString::Format("Image:{}", name), FString(line));
				continue;
			}
			if (line.RemoveFromStart("labels "))
			{
				others.emplace_back(FString("Labels"), FString(line));
				continue;
			}
			test::detail::AppendText(value, FString::Format("{}\n", line).View());
		}
		test::detail::AppendText(
			value, FString::Format("scale {}\n", FindSettingValue(Settings, "ScaleFactor")).View());
		for (const auto& [name, text] : others)
		{
			test::detail::AppendText(Out.Add(name.View()), text.View());
		}
		return EBuildResult::Ok;
	}

private:
	SImporterDesc Desc {};
};


// ".notl" files: an frt.Raw record the part builder builds, whose importer has no Translate step.
class CPlainImporter final : public IAssetImporter
{
public:
	CPlainImporter ()
	{
		Desc.Name = "Test.PlainImporter";
		Desc.Extensions = PlainExtensions;
		Desc.AnalyzeVersion = SGuid::Parse("4d2e6f8a0b3c4d7e9f1a2b3c4d5e6f70").value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::Raw;
		Desc.bAvailable = true;
	}

	virtual const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (const SAnalyzeInput&, const SResolvedSettings&, SAnalyzeResult&) const override
	{
		return true;
	}

	virtual void GetBuilds (const SAnalyzeResult&, std::vector<SBuildRequest>& Out) const override
	{
		Out.push_back(SBuildRequest { PartBuilderName, 0u });
	}

private:
	SImporterDesc Desc {};
};


// ".tupl" files: an frt.Raw record the test family's Test.Upstream builds (TestBuilders.h): each "upstream <GUID>" line reads
// that asset's Header through GetUpstream - here the ship's main asset, a step fed by its record's Translate step.
class CUpstreamReaderImporter final : public IAssetImporter
{
public:
	CUpstreamReaderImporter ()
	{
		Desc.Name = "Test.UpstreamReaderImporter";
		Desc.Extensions = UpstreamReaderExtensions;
		Desc.AnalyzeVersion = SGuid::Parse("5e3f7a9b1c4d4e8fa0b2c3d4e5f60718").value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::Raw;
		Desc.bAvailable = true;
	}

	virtual const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (const SAnalyzeInput&, const SResolvedSettings&, SAnalyzeResult&) const override
	{
		return true;
	}

	virtual void GetBuilds (const SAnalyzeResult&, std::vector<SBuildRequest>& Out) const override
	{
		Out.push_back(SBuildRequest { test::GUpstreamTestBuilder.GetInfo().Name, 0u });
	}

private:
	SImporterDesc Desc {};
};


const CTranslatingImporter GTranslatingImporter;
const CPlainImporter GPlainImporter;
const CUpstreamReaderImporter GUpstreamReaderImporter;


// ---------------- The builders ----------------

// The intermediate into Out, or the result the builder returns (NeedInputs while the Translate step is not current).
std::optional<EBuildResult> ReadIntermediate (IBuildContext& Context, std::vector<uint8>& Out)
{
	MeetAtTheBarrier();
	SBlobView blob;
	switch (Context.GetIntermediate("Intermediate", blob))
	{
		case EInputResult::Ok: test::detail::AppendBytes(Out, blob.Bytes); return std::nullopt;
		case EInputResult::NotReady: return EBuildResult::NeedInputs;
		case EInputResult::Missing:
		case EInputResult::Failed: break;
	}
	SDiagnostic diagnostic;
	diagnostic.Severity = ESeverity::Error;
	diagnostic.Message = "the test builder has no intermediate to read";
	Context.Report(diagnostic);
	return EBuildResult::Failed;
}


// The record's step: Header = "main\n", the intermediate, then GetSubAssetRemap's answer for each part's label.
class CTranslatedMainBuilder final : public test::CTestBuilderBase
{
public:
	CTranslatedMainBuilder () noexcept
		: CTestBuilderBase(test::detail::MakeTestBuilderInfo(MainBuilderName, "8c3f0d5e2b4a4f6c9d7e1f2a3b4c5d6e"))
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		GMainRuns.fetch_add(1u, std::memory_order_acq_rel);
		std::vector<uint8> intermediate;
		if (const std::optional<EBuildResult> result = ReadIntermediate(Context, intermediate))
		{
			return *result;
		}
		if (GMainFails.load(std::memory_order_acquire))
		{
			SDiagnostic diagnostic;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message = "Test.TranslatedMain: asked to fail (GMainFails)";
			Context.Report(diagnostic);
			return EBuildResult::Failed;
		}
		std::vector<uint8>& header = Out.Add("Header");
		test::detail::AppendText(header, "main\n");
		test::detail::AppendBytes(header, intermediate);
		for (const FStringLiteral label : PartLabels)
		{
			SAssetId target;
			EAssetTypeIndex targetType = EAssetTypeIndex::Invalid;
			const bool bRemapped = Context.GetSubAssetRemap(label, target, targetType);
			test::detail::AppendText(
				header,
				FString::Format("remap {} -> {}\n", label, bRemapped ? target.Guid.ToString() : FString("none"))
					.View());
		}
		GMainBuilds.fetch_add(1u, std::memory_order_acq_rel);
		return EBuildResult::Ok;
	}
};


// A part's step: Header = "part <mount path>\n", then the intermediate. A ".notl" record's step first reads its own file as
// an input file (ReadInputFile), as DataTableBuilder reads a meta: a builder's read, whose stamp no entry but a Translate
// step's records.
class CTranslatedPartBuilder final : public test::CTestBuilderBase
{
public:
	CTranslatedPartBuilder () noexcept
		: CTestBuilderBase(test::detail::MakeTestBuilderInfo(PartBuilderName, "9d4a1e6f3c5b4a7d8e0f2a3b4c5d6e7f"))
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		GPartRuns.fetch_add(1u, std::memory_order_acq_rel);
		if (const FStringView path = Context.GetAsset().MountPath; path.EndsWith(".notl"))
		{
			std::vector<uint8> bytes;
			(void)Context.ReadInputFile(path, bytes);
		}
		std::vector<uint8> intermediate;
		if (const std::optional<EBuildResult> result = ReadIntermediate(Context, intermediate))
		{
			return *result;
		}
		std::vector<uint8>& header = Out.Add("Header");
		test::detail::AppendText(header, FString::Format("part {}\n", Context.GetAsset().MountPath).View());
		test::detail::AppendBytes(header, intermediate);
		GPartBuilds.fetch_add(1u, std::memory_order_acq_rel);
		return EBuildResult::Ok;
	}
};


// An embedded image's step (`image:<name>`): Header = "image <mount path>\n", then its record's Translate value Image:<name>
// alone (the Texture builder's way, M9c decision 46) - never the intermediate.
class CTranslatedImageBuilder final : public test::CTestBuilderBase
{
public:
	CTranslatedImageBuilder () noexcept
		: CTestBuilderBase(test::detail::MakeTestBuilderInfo(ImageBuilderName, "2e7b9d1f4a6c4e8b9d0f1a3c5e7b9d2f"))
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		const FStringView path = Context.GetAsset().MountPath;
		const FStringView name = path.RightChop(path.FindLast('#') + 1u).RightChop(FStringView("image:").Len());
		SBlobView blob;
		switch (Context.GetIntermediate(FString::Format("Image:{}", name).View(), blob))
		{
			case EInputResult::Ok: break;
			case EInputResult::NotReady: return EBuildResult::NeedInputs;
			case EInputResult::Missing:
			case EInputResult::Failed:
			{
				SDiagnostic diagnostic;
				diagnostic.Severity = ESeverity::Error;
				diagnostic.Message = "the test image builder has no image to read";
				Context.Report(diagnostic);
				return EBuildResult::Failed;
			}
		}
		std::vector<uint8>& header = Out.Add("Header");
		test::detail::AppendText(header, FString::Format("image {}\n", path).View());
		test::detail::AppendBytes(header, blob.Bytes);
		const std::lock_guard<std::mutex> lock(GImageBuildsMutex);
		++GImageBuilds[FString(name)];
		return EBuildResult::Ok;
	}
};


CTranslatedMainBuilder GMainBuilder;
CTranslatedPartBuilder GPartBuilder;
CTranslatedImageBuilder GImageBuilder;

reflect::SRegisterContext MakeRegisterContext ()
{
	reflect::SRegisterContext context;
	context.ModuleName = "Core-Test.Translate";
	for (uint8& byte : context.CodeStamp.Bytes)
	{
		byte = 0x7Au;
	}
	return context;
}

SBuilderKeyVersion MakeSeamVersion ()
{
	SBuilderKeyVersion version;
	version.Version = SGuid::Parse(TranslateVersionGuid).value_or(SGuid {});
	return version;
}

std::vector<uint8> ReadBytes (const std::filesystem::path& Path)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}

// Zeroes every KeyBlob record of the BuildState.log at Path in place (as BuildServiceSettingsTest does: a crash leaves a log's
// last-written bytes zeroed on this machine). Returns how many it zeroed.
size_t ZeroKeyBlobRecords (const std::filesystem::path& Path)
{
	const std::vector<uint8> bytes = ReadBytes(Path);
	std::vector<std::pair<size_t, size_t>> blobs;
	for (size_t offset = 8u; offset < bytes.size();)
	{
		const std::optional<record_frames::SFrame> frame = record_frames::ReadFrame(bytes, offset);
		if (!frame)
		{
			ADD_FAILURE() << "no record at " << offset;
			return 0u;
		}
		if (frame->Kind == 2u)
		{
			blobs.emplace_back(offset, frame->Size);
		}
		offset += frame->Size;
	}
	std::fstream file(Path, std::ios::in | std::ios::out | std::ios::binary);
	EXPECT_TRUE(file.is_open());
	for (const auto& [offset, size] : blobs)
	{
		const std::vector<char> zeros(size, '\0');
		file.seekp(static_cast<std::streamoff>(offset));
		file.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
	}
	file.flush();
	EXPECT_TRUE(file.good());
	return blobs.size();
}

// A KeyBlob's root field of record type named Name, by its encoding (Assets/KeyWriter.h: type 3, the name's length, the name).
bool HasRecordField (std::span<const uint8> Blob, FStringView Name)
{
	std::vector<uint8> field { 3u, static_cast<uint8>(Name.Len()) };
	test::detail::AppendText(field, Name);
	return std::search(Blob.begin(), Blob.end(), field.begin(), field.end()) != Blob.end();
}

constexpr FStringLiteral ShipGuid = "0a1b2c3d4e5f46a7b8c9d0e1f2a3b4c5";
constexpr FStringLiteral TargetGuid = "1b2c3d4e5f6a47b8c9d0e1f2a3b4c5d6";
constexpr FStringLiteral ShipPath = "/Project/Моделі/Корабель.tlate";
constexpr FStringLiteral DataPath = "/Project/Моделі/Корабель дані.tdat";
constexpr FStringLiteral ProbePath = "/Project/Моделі/Зонд.png";
constexpr FStringLiteral ShipSource = "part alpha\nbin Корабель дані.tdat\ntexture Зонд.png\n";

void HoldTheTranslate (const SBuildStepId& Step)
{
	CountSourceRead(Step);
	if (Step.Builder != FStringView(TranslateBuilderName))
	{
		return;
	}
	GTranslateHeld.fetch_add(1u, std::memory_order_acq_rel);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (!GTranslateRelease.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

// CountSourceRead, and every Translate run held inside its Translate, each in the turn it came (GTranslateTurns): a case lets
// them go one at a time, a held run of one record before a later one of another. 10 s at most, so a failed case never hangs.
void HoldTheTranslatesInTurn (const SBuildStepId& Step)
{
	CountSourceRead(Step);
	if (Step.Builder != FStringView(TranslateBuilderName))
	{
		return;
	}
	const uint32 turn = GTranslateHeld.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (GTranslateTurns.load(std::memory_order_acquire) < turn && !GTranslateRelease.load(std::memory_order_acquire)
		&& std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}


// ---------------- The fixture ----------------


class BuildServiceTranslateTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP() << "the build service is a dev tool: Release hosts read cooked chunks and register no builder";
#else
		MakeTree(FStringView());
		FString error;
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath(), &error)) << error.CStr();
		Pool =
			std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 8u, .Name = "FRT Translate" });
		static const reflect::SRegisterContext context = MakeRegisterContext();
		bRegistered = true;   // TearDown unregisters whatever did register (an unregistered one is refused harmlessly)
		ASSERT_TRUE(RegisterGameImporter(GTranslatingImporter, context));
		ASSERT_TRUE(RegisterGameImporter(GPlainImporter, context));
		ASSERT_TRUE(RegisterGameImporter(GUpstreamReaderImporter, context));
		ASSERT_TRUE(CBuilderRegistry::Get().RegisterModule(GMainBuilder, context));
		ASSERT_TRUE(CBuilderRegistry::Get().RegisterModule(GPartBuilder, context));
		ASSERT_TRUE(CBuilderRegistry::Get().RegisterModule(GImageBuilder, context));
		ASSERT_TRUE(CBuilderRegistry::Get().RegisterModule(test::GUpstreamTestBuilder, context));
		Seam.emplace(TranslatingImporterName, TranslateBuilderName, MakeSeamVersion());
		ResetCounts();
		WriteShipProject();
#endif
	}

	// The scratch project's tree (Suffix: a second one's), with empty rules.
	void MakeTree (FStringView Suffix)
	{
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(
			FString::Format("Переклад 翻译 {}{}", test->line(), Suffix).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
	}

	// The ship, its companion and the remap target every case starts with.
	void WriteShipProject () const
	{
		WriteContent("Моделі/Корабель.tlate", ShipSource);
		WriteMeta("Моделі/Корабель.tlate", ShipGuid);
		WriteContent("Моделі/Корабель дані.tdat", "ship data, version 1");
		WriteContent("Цілі/Ціль.notl", "a remap target");
		WriteMeta("Цілі/Ціль.notl", TargetGuid);
	}

	virtual void TearDown () override
	{
		Services.clear();
		Chunks.clear();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Pool.reset();
		if (bRegistered)
		{
			(void)UnregisterGameImporter(GTranslatingImporter);
			(void)UnregisterGameImporter(GPlainImporter);
			(void)UnregisterGameImporter(GUpstreamReaderImporter);
			(void)CBuilderRegistry::Get().Unregister(GMainBuilder);
			(void)CBuilderRegistry::Get().Unregister(GPartBuilder);
			(void)CBuilderRegistry::Get().Unregister(GImageBuilder);
			(void)CBuilderRegistry::Get().Unregister(test::GUpstreamTestBuilder);
		}
#if FRT_WITH_DEV_TOOLS
		Seam.reset();
#endif
		ExtraDdc.Close();
		Ddc.Close();
		Tree.reset();
		FirstTree.reset();
		ResetCounts();
	}

	[[nodiscard]] std::filesystem::path ProjectDir () const { return Tree->Tree.ProjectDir(); }

	[[nodiscard]] std::filesystem::path ContentPath (FStringView Relative) const
	{
		return Tree->Tree.ProjectContent() / Relative.ToPath();
	}

	void WriteContent (FStringView Relative, FStringView Text) const
	{
		std::error_code ec;
		std::filesystem::create_directories(ContentPath(Relative).parent_path(), ec);
		ASSERT_TRUE(platform::WriteFileBytes(ContentPath(Relative), Text.AsBytes())) << FString(Relative).CStr();
	}

	void WriteMeta (FStringView Relative, FStringView Guid, FStringView Rest = {}) const
	{
		WriteContent(
			FString::Format("{}.meta", Relative).View(),
			FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, Rest).View());
	}

	void StartRegistry ()
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(Settle());
		Ship = IdOf(ShipPath);
		for (size_t i = 0u; i < std::size(PartLabels); ++i)
		{
			Parts[i] = IdOf(FString::Format("{}#{}", ShipPath, PartLabels[i]).View());
		}
	}

	bool Settle ()
	{
		return test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60));
	}

	// The registry sees the files at MountPaths (an edit, a file added) before the next service plans.
	void Rescan (std::initializer_list<FStringView> MountPaths)
	{
		std::vector<FString> paths;
		for (const FStringView path : MountPaths)
		{
			paths.emplace_back(path);
		}
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
		ASSERT_TRUE(Settle());
	}

	// MaxInFlight: steps on workers at once (0: the pool's eight).
	CBuildService& MakeService (
		bool bWriter = true,
		CDerivedDataCache* Cache = nullptr,
		float VerifyPercent = 0.0f,
		uint32 MaxInFlight = 0u)
	{
		CDerivedDataCache& ddc = Cache != nullptr ? *Cache : Ddc;
		Chunks.push_back(std::make_unique<CDdcChunkSource>(ddc.GetRoot()));
		SBuildServiceDesc desc;
		desc.Ddc = &ddc;
		desc.Registry = Registry.get();
		desc.Pool = Pool.get();
		desc.ChunkSource = Chunks.back().get();
		desc.Heap = &Heap;
		desc.StateRoot = ProjectDir();
		desc.bWriter = bWriter;
		desc.Target = ETarget::Win64_D3D12;
		desc.VerifyPercent = VerifyPercent;
		desc.MaxInFlight = MaxInFlight;
		FString error;
		std::unique_ptr<CBuildService> service = CreateBuildService(desc, &error);
		EXPECT_NE(service, nullptr) << error.CStr();
		service->SetReadSourceHookForTest(&CountSourceRead);
		Services.push_back(std::move(service));
		return *Services.back();
	}

	// Ends every service (its logs closed) and zeroes what the next one is judged by.
	void EndServices ()
	{
		Services.clear();
		Ddc.ResetCounters();
		ResetCounts();
	}

	[[nodiscard]] SAssetId64 IdOf (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		EXPECT_TRUE(record.has_value()) << FString(MountPath).CStr() << " has no record";
		return record && view.GetRecord(*record, data) ? data.Id64 : SAssetId64 {};
	}

	[[nodiscard]] std::vector<SAssetId64> Steps () const { return { Ship, Parts[0], Parts[1] }; }

	// The three steps, built by Service; each Ready.
	void BuildAll (CBuildService& Service)
	{
		for (const SAssetId64 id : Steps())
		{
			ASSERT_EQ(Service.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
				<< Failure(Service, id).CStr();
		}
	}

	// An owner service built the three cold, then ended.
	void BuildCold ()
	{
		CBuildService& cold = MakeService();
		BuildAll(cold);
		EXPECT_EQ(GTranslateRuns.load(), 1u);
		EndServices();
	}

	// The published Header's bytes, as a loader reads a stored value through the chunk source.
	[[nodiscard]] std::vector<uint8> HeaderOf (SAssetId64 Id) const
	{
		SIoChunkLocation location;
		if (!Chunks.back()->Resolve(SIoChunkId::Make(Id, 0u, EIoChunkKind::Header), location) || location.IsMemory())
		{
			return {};
		}
		FString path;
		if (!Chunks.back()->OpenFile(location.FileIndex, path))
		{
			return {};
		}
		const std::vector<uint8> file = ReadBytes(path.ToPath());
		if (location.Offset + location.StoredSize > file.size())
		{
			return {};
		}
		std::vector<uint8> stored(
			file.begin() + static_cast<ptrdiff_t>(location.Offset),
			file.begin() + static_cast<ptrdiff_t>(location.Offset + location.StoredSize));
		if (location.Codec == EChunkCodec::Zstd)
		{
			return compression::DecompressZstd(stored, location.RawSize).value_or(std::vector<uint8>());
		}
		return location.Codec == EChunkCodec::None ? stored : std::vector<uint8>();
	}

	[[nodiscard]] FString HeaderTextOf (SAssetId64 Id) const
	{
		const std::vector<uint8> header = HeaderOf(Id);
		return FString(AsText(header));
	}

	// Every step's latest BuildState entry, as a read-only run reads the owner's log.
	[[nodiscard]] std::vector<SBuildStateEntry> ReadEntries () const
	{
		std::vector<SBuildStateEntry> entries;
		(void)CBuildStateLog::ReadEntries(
			GetBuildStatePath(ProjectDir()), [&entries] (const SBuildStateEntry& Entry) { entries.push_back(Entry); },
			nullptr, EBuildStateRead::WithKeyBlob);
		return entries;
	}

	[[nodiscard]] std::optional<SBuildStateEntry> EntryOf (FStringView Builder, FStringView Label = {}) const
	{
		for (SBuildStateEntry& entry : ReadEntries())
		{
			if (entry.Step.Builder == Builder && entry.Step.Label == Label)
			{
				return std::move(entry);
			}
		}
		return std::nullopt;
	}

	static FString Failure (CBuildService& Service, SAssetId64 Id)
	{
		FString why;
		(void)Service.GetFailure(Id, why);
		return why;
	}

	/**
	 * The ship's Translate meets Line (the source's last), which no Translate run may end on but a failure: a part fails on its
	 * Translate step; retried, its next Ensure settles within a bounded pump - Failed on the Translate run planned with the
	 * Retry, with Expected among its lines - and that failure answers from then on. No builder runs: the part fails on its
	 * Translate step before its own builder, and nothing else is built.
	 */
	void ExpectARetriedPartToSettleOnItsTranslatesFailure (FStringView Line, FStringView Expected)
	{
		WriteContent("Моделі/Корабель.tlate", FString::Format("{}{}\n", ShipSource, Line).View());
		StartRegistry();
		CBuildService& service = MakeService();
		ASSERT_EQ(
			service.EnsureNow(Parts[0], EBuildPriority::Escalated, EBuildCheck::None, 10.0), EEnsureResult::Failed)
			<< "the premise: " << Failure(service, Parts[0]).CStr();
		ASSERT_EQ(GTranslateRuns.load(), 1u);

		service.Retry(Parts[0]);
		EXPECT_EQ(
			service.EnsureNow(Parts[0], EBuildPriority::Escalated, EBuildCheck::None, 10.0), EEnsureResult::Failed)
			<< "settled within 10 s; translated " << GTranslateRuns.load()
			<< " times: " << Failure(service, Parts[0]).CStr();
		const FString why = Failure(service, Parts[0]);
		EXPECT_TRUE(why.Contains("BUILD001 error: its Translate step")) << why.CStr();
		EXPECT_TRUE(why.Contains(Expected)) << why.CStr();
		EXPECT_EQ(GTranslateRuns.load(), 2u) << "translated again for the Retry, once";
		EXPECT_EQ(GPartRuns.load(), 0u) << "no builder ran: nothing built an asset the Translate named";
		EXPECT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Failed)
			<< "served: its failure answers from now on";
		EXPECT_EQ(GTranslateRuns.load(), 2u);
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::unique_ptr<test::rules::CRulesTree> FirstTree;   // a case's first checkout once Tree is its second: it holds Ddc's directory
	CDerivedDataCache Ddc;
	CDerivedDataCache ExtraDdc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	std::vector<std::unique_ptr<CDdcChunkSource>> Chunks;
	std::vector<std::unique_ptr<CBuildService>> Services;
#if FRT_WITH_DEV_TOOLS
	std::optional<CScopedTranslateRowForTest> Seam;   // the importer's Translate row until K9b's (dev only, as the seam is)
#endif
	bool bRegistered = false;
	SAssetId64 Ship;
	SAssetId64 Parts[2];
};
}


TEST_F(BuildServiceTranslateTest, TheImporterTranslatesOnceForTheThreeStepsOfItsRecord)
{
	StartRegistry();
	CBuildService& service = MakeService();
	BuildAll(service);
	EXPECT_EQ(GTranslateRuns.load(), 1u) << "once for the record and its two parts";
	EXPECT_EQ(GMainBuilds.load(), 1u);
	EXPECT_EQ(GPartBuilds.load(), 2u);
	EXPECT_EQ(GMainRuns.load(), 1u) << "built once: its step needed the Translate step before its builder ran";
	EXPECT_EQ(GPartRuns.load(), 2u) << "each part built once";
	const SBuildServiceCounters counters = service.GetCounters();
	EXPECT_EQ(counters.Translated, 1u);
	EXPECT_EQ(counters.Builds, 3u) << "each step's run that built (a restart is the scheduler's), not the importer's";
	EXPECT_EQ(counters.JournalAppends, 8u)
		<< "B and E around the Translate run (its upstream commit counts them) and each step's last run";
	EXPECT_EQ(counters.Failed, 0u);
	EXPECT_EQ(GSourceReads.load(), 1u) << "the Translate step's: no builder of its steps reads the source";

	// Each step's output holds the intermediate: the source's lines, the companion's hash, no texture yet, the scale.
	const FString main = HeaderTextOf(Ship);
	EXPECT_TRUE(main.StartsWith("main\nintermediate\npart alpha\nbin Корабель дані.tdat: ")) << main.CStr();
	EXPECT_TRUE(main.Contains("texture Зонд.png: none\nscale 1\n")) << main.CStr();
	EXPECT_TRUE(main.Contains("remap part:alpha -> none\nremap part:beta -> none\n")) << main.CStr();
	EXPECT_TRUE(
		HeaderTextOf(Parts[1]).StartsWith(FString::Format("part {}#part:beta\nintermediate\n", ShipPath).View()))
		<< HeaderTextOf(Parts[1]).CStr();

	// The Translate step's entry, recorded although nothing requested it: its step, its value, its inputs and the companion's
	// stamp, keyed with the source and the seam's version.
	const std::optional<SBuildStateEntry> translate = EntryOf(TranslateBuilderName);
	ASSERT_TRUE(translate.has_value()) << "the Translate step committed its entry";
	EXPECT_EQ(translate->Step.Asset, SGuid::Parse(ShipGuid).value_or(SGuid {}).ToString());
	EXPECT_EQ(translate->Status, EBuildStatus::Ok);
	EXPECT_EQ(translate->ValueNames, std::vector<FString> { FString("Intermediate") });
	ASSERT_EQ(translate->Locations.size(), 1u);
	EXPECT_TRUE(translate->Source.Hash.IsValid());
	EXPECT_NE(translate->AnalyzeStamp, 0u) << "the stamp of the settings it was keyed with";
	bool bFileInput = false;
	bool bPathInput = false;
	for (const SDdcInput& input : translate->Inputs)
	{
		bFileInput = bFileInput || (input.Kind == "File" && input.Name == DataPath);
		bPathInput = bPathInput || (input.Kind == "Path" && input.Name == ProbePath);
	}
	EXPECT_TRUE(bFileInput && bPathInput) << "the companion read and the texture probe, recorded";
	ASSERT_EQ(translate->FileStamps.size(), 1u) << "the companion's stat, which the registry holds no hash for";
	EXPECT_EQ(translate->FileStamps[0].Name, DataPath);
	EXPECT_TRUE(HasRecordField(translate->KeyBlob, "Source")) << "a Translate step keys its source";
	EXPECT_TRUE(AsText(translate->KeyBlob).Contains(TranslateBuilderName)) << "its Builder field";

	// Its steps read its value as an Upstream input, by content, and key it by output hash instead of the source (§7.4:
	// "Declared", a static upstream).
	for (const FStringView label : { FStringView(), FStringView(PartLabels[0]), FStringView(PartLabels[1]) })
	{
		SCOPED_TRACE(FString(label).CStr());
		const std::optional<SBuildStateEntry> entry =
			EntryOf(label.IsEmpty() ? MainBuilderName : PartBuilderName, label);
		ASSERT_TRUE(entry.has_value());
		EXPECT_FALSE(HasRecordField(entry->KeyBlob, "Source")) << "fed by the intermediate";
		EXPECT_TRUE(HasRecordField(entry->KeyBlob, "Declared")) << "the intermediate's value, keyed";
		EXPECT_TRUE(
			std::search(
				entry->KeyBlob.begin(), entry->KeyBlob.end(), std::begin(translate->Locations[0].RawHash.Bytes),
				std::end(translate->Locations[0].RawHash.Bytes)) != entry->KeyBlob.end())
			<< "by its output hash";
		const auto upstream = std::find_if(
			entry->Inputs.begin(), entry->Inputs.end(),
			[] (const SDdcInput& Input) { return Input.Kind == "Upstream"; });
		ASSERT_NE(upstream, entry->Inputs.end());
		EXPECT_EQ(upstream->Name, FString::Format("I:{:016x}/Intermediate", Ship.Value));
		EXPECT_EQ(upstream->Hash, translate->Locations[0].RawHash);
	}
}

TEST_F(BuildServiceTranslateTest, TheImporterTranslatesOnceWhenItsThreeStepsAskTogetherOnEightWorkers)
{
	StartRegistry();
	CBuildService& service = MakeService();
	GBarrierExpected.store(3u, std::memory_order_release);
	GTranslateDelayMs.store(100u, std::memory_order_release);   // three Translate steps made at once would each translate
	// The three are requested at once: each needs the Translate step at its first run, before its builder (which the barrier
	// then holds until all three are there).
	for (const SAssetId64 id : Steps())
	{
		ASSERT_EQ(service.Ensure(id, EBuildPriority::Escalated), EEnsureResult::Building);
	}
	const auto allReady = [&]
	{
		for (const SAssetId64 id : Steps())
		{
			if (service.Ensure(id, EBuildPriority::Escalated) != EEnsureResult::Ready)
			{
				return false;
			}
		}
		return true;
	};
	ASSERT_TRUE(service.PumpUntil(allReady, 30.0));
	EXPECT_GE(GBarrierArrived.load(), 3u) << "all three met at the barrier, then asked for the intermediate together";
	EXPECT_EQ(GTranslateRuns.load(), 1u) << "one Translate step for the three needs";
	EXPECT_EQ(service.GetCounters().Translated, 1u);
	EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 3u);
	EXPECT_EQ(service.GetCounters().Failed, 0u);
}

TEST_F(BuildServiceTranslateTest, AWarmStartTranslatesNothingRunsNoBuilderAndEveryStepIsAMainThreadStateHit)
{
	StartRegistry();
	BuildCold();
	std::vector<std::vector<SDdcValueLocation>> built;
	{
		CBuildService& again = MakeService();
		BuildAll(again);
		for (const SAssetId64 id : Steps())
		{
			built.push_back(again.GetLocations(id).value_or(std::vector<SDdcValueLocation>()));
		}
		EndServices();
	}
	const std::vector<uint8> logBefore = ReadBytes(GetBuildStatePath(ProjectDir()));
	CBuildService& warm = MakeService();
	for (size_t i = 0u; i < Steps().size(); ++i)
	{
		EXPECT_EQ(warm.Ensure(Steps()[i], EBuildPriority::Visible), EEnsureResult::Ready)
			<< i << ": " << Failure(warm, Steps()[i]).CStr();
		EXPECT_EQ(warm.GetLocations(Steps()[i]), std::optional<std::vector<SDdcValueLocation>>(built[i])) << i;
	}
	const SBuildServiceCounters counters = warm.GetCounters();
	EXPECT_EQ(counters.StateHits, 4u) << "the three steps and their Translate step, each judged on the main thread";
	EXPECT_EQ(counters.Steps, 0u) << "no step on a worker";
	EXPECT_EQ(counters.Builds, 0u);
	EXPECT_EQ(counters.Translated, 0u);
	EXPECT_EQ(counters.StateAppends, 0u);
	EXPECT_EQ(GTranslateRuns.load() + GMainRuns.load() + GPartRuns.load(), 0u);
	EXPECT_EQ(GSourceReads.load(), 0u) << "no source read";
	const SDdcCounters ddc = Ddc.GetCounters();
	EXPECT_EQ(ddc.ManifestHits + ddc.ManifestMisses + ddc.RecordHits + ddc.RecordMisses, 0u) << "no DDC read";
	EXPECT_TRUE(warm.IsIdle());
	EndServices();
	EXPECT_EQ(ReadBytes(GetBuildStatePath(ProjectDir())), logBefore) << "nothing appended";
}

TEST_F(BuildServiceTranslateTest, AReadOnlyServiceTranslatesAndBuildsFromAnEmptyDdcAndAppendsNoState)
{
	StartRegistry();
	{
		(void)MakeService();   // an owner made the log, with no step in it yet
		EndServices();
	}
	const std::filesystem::path logPath = GetBuildStatePath(ProjectDir());
	const std::vector<uint8> logBefore = ReadBytes(logPath);
	ASSERT_FALSE(logBefore.empty());
	const std::optional<platform::SFileStat> statBefore = platform::Stat(logPath);
	ASSERT_TRUE(statBefore.has_value());
	FString error;
	ASSERT_TRUE(ExtraDdc.Open(Tree->Tree.Root / FStringView("Порожній DDC").ToPath(), &error)) << error.CStr();

	CBuildService& readOnly = MakeService(false, &ExtraDdc);
	BuildAll(readOnly);
	EXPECT_EQ(GTranslateRuns.load(), 1u);
	EXPECT_EQ(readOnly.GetCounters().Translated, 1u);
	EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 3u);
	EXPECT_EQ(readOnly.GetCounters().StateAppends, 0u)
		<< "a read-only service appends nothing, a Translate entry included";
	EXPECT_TRUE(HeaderTextOf(Ship).StartsWith("main\nintermediate\n"));
	EndServices();
	EXPECT_EQ(ReadBytes(logPath), logBefore);
	const std::optional<platform::SFileStat> statAfter = platform::Stat(logPath);
	ASSERT_TRUE(statAfter.has_value());
	EXPECT_EQ(statAfter->LastWriteTime, statBefore->LastWriteTime) << "the log not written";
}

// The Translate step's KeyBlob lost (its blob record zeroed): it cannot key the main thread's judgement, so its steps go to
// workers once. Its own run, resolved only as their upstream, records its entry again with the blob, as a requested step's
// state hit does (M8 decision 25's self-heal), and the next start is all main-thread state hits again.
TEST_F(BuildServiceTranslateTest, ATranslateEntryWhoseKeyBlobIsLostIsRecordedAgainByItsUpstreamRun)
{
	StartRegistry();
	BuildCold();
	ASSERT_EQ(ZeroKeyBlobRecords(GetBuildStatePath(ProjectDir())), 4u) << "the three steps' and the Translate step's";
	{
		CBuildService& first = MakeService();
		BuildAll(first);
		EXPECT_EQ(GTranslateRuns.load(), 0u) << "its worker's state hit translates nothing";
		EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 0u);
		EXPECT_EQ(first.GetCounters().StateAppends, 4u)
			<< "each entry recorded again with its blob, the Translate step's included";
		EndServices();
	}
	CBuildService& second = MakeService();
	for (const SAssetId64 id : Steps())
	{
		EXPECT_EQ(second.Ensure(id, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(second, id).CStr();
	}
	EXPECT_EQ(second.GetCounters().StateHits, 4u);
	EXPECT_EQ(second.GetCounters().Steps, 0u);
}

TEST_F(BuildServiceTranslateTest, ASettingsEditTranslatesAgainAndRebuildsItsSteps)
{
	StartRegistry();
	BuildCold();
	WriteMeta("Моделі/Корабель.tlate", ShipGuid, "Settings:\n  ScaleFactor: 2\n");
	Rescan({ "/Project/Моделі" });
	{
		CBuildService& edited = MakeService();
		EXPECT_EQ(edited.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Building)
			<< "its Translate step's settings changed";
		BuildAll(edited);
		EXPECT_EQ(GTranslateRuns.load(), 1u) << "translated again";
		EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 3u) << "the three steps rebuilt over the new intermediate";
		EXPECT_TRUE(HeaderTextOf(Ship).Contains("scale 2\n")) << HeaderTextOf(Ship).CStr();
		EXPECT_TRUE(HeaderTextOf(Parts[0]).Contains("scale 2\n"));
		EndServices();
	}
	CBuildService& next = MakeService();
	for (const SAssetId64 id : Steps())
	{
		EXPECT_EQ(next.Ensure(id, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(next, id).CStr();
	}
	EXPECT_EQ(next.GetCounters().StateHits, 4u) << "the new stamp recorded: the main thread's fast path again";
	EXPECT_EQ(next.GetCounters().Steps, 0u);
}

TEST_F(BuildServiceTranslateTest, ARemapEditRebuildsOnlyTheStepThatAskedForItAndTranslatesNothing)
{
	StartRegistry();
	BuildCold();
	const FString partBefore = HeaderTextOf(Parts[0]);
	// A meta's SubAssets enter the record's AnalyzeStamp (Rules.cpp), so the edit re-analyzes it and every step of the record
	// goes to a worker once, which records the new stamp; only the record's step, which asked GetSubAssetRemap, builds, and
	// no other builder runs at all: each step needs the Translate step (a state hit) first and then judges its entry with
	// it. (Seen failing against P9's first tip: each part's builder ran once, to NeedInputs.)
	WriteMeta(
		"Моделі/Корабель.tlate", ShipGuid,
		FString::Format("SubAssets:\n  Remap:\n    \"part:alpha\": {{ $asset: {} }}\n", TargetGuid).View());
	Rescan({ "/Project/Моделі" });
	{
		CBuildService& edited = MakeService();
		EXPECT_EQ(edited.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Building) << "its Remap input changed";
		BuildAll(edited);
		EXPECT_EQ(GTranslateRuns.load(), 0u) << "the Translate step is current: Remap is no input of it";
		EXPECT_EQ(GMainBuilds.load(), 1u) << "the step that asked GetSubAssetRemap rebuilt";
		EXPECT_EQ(GMainRuns.load(), 1u) << "its builder ran once";
		EXPECT_EQ(GPartBuilds.load(), 0u) << "the parts asked nothing of Remap: their entries current";
		EXPECT_EQ(GPartRuns.load(), 0u) << "no part's builder ran";
		const FString main = HeaderTextOf(Ship);
		EXPECT_TRUE(main.Contains(FString::Format(
			"remap part:alpha -> {}\nremap part:beta -> none\n",
			SGuid::Parse(TargetGuid).value_or(SGuid {}).ToString()).View()))
			<< main.CStr();
		EXPECT_EQ(HeaderTextOf(Parts[0]), partBefore);
		const std::optional<SBuildStateEntry> entry = EntryOf(MainBuilderName);
		ASSERT_TRUE(entry.has_value());
		size_t remaps = 0u;
		for (const SDdcInput& input : entry->Inputs)
		{
			remaps += input.Kind == "Remap" ? 1u : 0u;
		}
		EXPECT_EQ(remaps, 2u) << "one Remap input per label asked, the answer none included";
		EndServices();
	}

	// The next start: the Remap answer judged on the main thread from the registry's edge, every step a state hit.
	CBuildService& next = MakeService();
	for (const SAssetId64 id : Steps())
	{
		EXPECT_EQ(next.Ensure(id, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(next, id).CStr();
	}
	EXPECT_EQ(next.GetCounters().StateHits, 4u);
	EXPECT_EQ(next.GetCounters().Steps, 0u);
}

TEST_F(BuildServiceTranslateTest, ASourceEditTranslatesAgainAndAStepWhoseIntermediateDidNotChangeIsNotRebuilt)
{
	StartRegistry();
	BuildCold();
	std::vector<std::vector<SDdcValueLocation>> before;
	{
		CBuildService& service = MakeService();
		BuildAll(service);
		for (const SAssetId64 id : Steps())
		{
			before.push_back(service.GetLocations(id).value_or(std::vector<SDdcValueLocation>()));
		}
		EndServices();
	}

	// A comment line: the source's hash moves, the intermediate's bytes do not.
	WriteContent("Моделі/Корабель.tlate", FString::Format("# a comment the importer skips\n{}", ShipSource).View());
	Rescan({ ShipPath });
	{
		CBuildService& commented = MakeService();
		EXPECT_EQ(commented.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Building)
			<< "its Translate step's source changed";
		BuildAll(commented);
		EXPECT_EQ(GTranslateRuns.load(), 1u) << "translated again";
		EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 0u) << "early cutoff: no step built again";
		for (size_t i = 0u; i < Steps().size(); ++i)
		{
			EXPECT_EQ(commented.GetLocations(Steps()[i]), std::optional<std::vector<SDdcValueLocation>>(before[i]))
				<< i << ": the same output";
		}
		EndServices();
	}
	CBuildService& warm = MakeService();
	for (const SAssetId64 id : Steps())
	{
		EXPECT_EQ(warm.Ensure(id, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(warm, id).CStr();
	}
	EXPECT_EQ(warm.GetCounters().StateHits, 4u) << "the new Translate entry recorded, the steps' still current";
	EndServices();

	// A line it reads: translated again, and every step rebuilt with it.
	WriteContent("Моделі/Корабель.tlate", "part alpha, edited\nbin Корабель дані.tdat\ntexture Зонд.png\n");
	Rescan({ ShipPath });
	CBuildService& edited = MakeService();
	BuildAll(edited);
	EXPECT_EQ(GTranslateRuns.load(), 1u);
	EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 3u);
	EXPECT_TRUE(HeaderTextOf(Parts[1]).Contains("\npart alpha, edited\n")) << HeaderTextOf(Parts[1]).CStr();
}

// The cross-piece review's texture-2: a step keys only the Translate values its builder reads (IsDeclaredValue). The ship gains
// two embedded images (image:Sail and image:Flag, whose values Image:Sail and Image:Flag the image builder reads alone) and a
// label table (Labels, which no builder reads). Repainting one image - the intermediate's bytes unchanged - translates again
// and rebuilds that image alone: the record, its parts and the other image are state hits. An edit of the intermediate with
// equal images rebuilds the record and its parts and no image; an edit of the label table alone rebuilds nothing. A warm start
// over it is a main-thread state hit for every step (DeclaredFromEntry keys as the worker did). Seen failing at 290572ee
// (every step keyed every value): the repaint rebuilt the record, both parts and the other image; the intermediate's edit
// both images; the label table's edit every step.
TEST_F(BuildServiceTranslateTest, AStepKeysOnlyTheTranslateValuesItsBuilderReads)
{
	const auto write = [this] (FStringView Sail, FStringView Part, FStringView Labels)
	{
		WriteContent(
			"Моделі/Корабель.tlate",
			FString::Format(
				"part {}\nbin Корабель дані.tdat\ntexture Зонд.png\nimage Sail {}\n"
				"image Flag прапор 1\nlabels {}\n",
				Part, Sail, Labels).View());
	};
	write("вітрило 1", "alpha", "мітки 1");
	StartRegistry();
	const SAssetId64 sail = IdOf(FString::Format("{}#image:Sail", ShipPath).View());
	const SAssetId64 flag = IdOf(FString::Format("{}#image:Flag", ShipPath).View());
	ASSERT_TRUE(sail.IsValid() && flag.IsValid()) << "the premise: the two embedded images' sub-assets";
	const std::vector<SAssetId64> steps { Ship, Parts[0], Parts[1], sail, flag };
	const auto buildAll = [&] (CBuildService& Service)
	{
		for (const SAssetId64 id : steps)
		{
			ASSERT_EQ(Service.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
				<< Failure(Service, id).CStr();
		}
	};
	{
		CBuildService& cold = MakeService();
		buildAll(cold);
		EXPECT_EQ(GTranslateRuns.load(), 1u);
		EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 3u);
		EXPECT_EQ(ImageBuildsOf("Sail") + ImageBuildsOf("Flag"), 2u);
		EXPECT_TRUE(HeaderTextOf(sail).EndsWith("вітрило 1")) << HeaderTextOf(sail).CStr();
		EXPECT_FALSE(HeaderTextOf(Ship).Contains("вітрило")) << "no image in the intermediate";
		EndServices();
	}

	// One image repainted: its step alone builds again.
	write("вітрило 2", "alpha", "мітки 1");
	Rescan({ ShipPath });
	{
		CBuildService& repainted = MakeService();
		buildAll(repainted);
		EXPECT_EQ(GTranslateRuns.load(), 1u);
		EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 0u) << "the intermediate did not change";
		EXPECT_EQ(ImageBuildsOf("Sail"), 1u);
		EXPECT_EQ(ImageBuildsOf("Flag"), 0u) << "its own value did not change";
		EXPECT_TRUE(HeaderTextOf(sail).EndsWith("вітрило 2")) << HeaderTextOf(sail).CStr();
		EndServices();
	}

	// The intermediate edited, the images as they were: the record and its parts build again, no image.
	write("вітрило 2", "alpha, edited", "мітки 1");
	Rescan({ ShipPath });
	{
		CBuildService& edited = MakeService();
		buildAll(edited);
		EXPECT_EQ(GTranslateRuns.load(), 1u);
		EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 3u);
		EXPECT_EQ(ImageBuildsOf("Sail") + ImageBuildsOf("Flag"), 0u);
		EXPECT_TRUE(HeaderTextOf(Parts[0]).Contains("\npart alpha, edited\n")) << HeaderTextOf(Parts[0]).CStr();
		EndServices();
	}

	// The label table alone: nothing builds again.
	write("вітрило 2", "alpha, edited", "мітки 2");
	Rescan({ ShipPath });
	{
		CBuildService& labelled = MakeService();
		buildAll(labelled);
		EXPECT_EQ(GTranslateRuns.load(), 1u);
		EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 0u);
		EXPECT_EQ(ImageBuildsOf("Sail") + ImageBuildsOf("Flag"), 0u);
		EndServices();
	}

	// A warm start: each of the five steps and the Translate step a main-thread state hit, no step on a worker.
	CBuildService& warm = MakeService();
	for (const SAssetId64 id : steps)
	{
		EXPECT_EQ(warm.Ensure(id, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(warm, id).CStr();
	}
	EXPECT_EQ(warm.GetCounters().StateHits, 6u);
	EXPECT_EQ(warm.GetCounters().Steps, 0u) << "no step on a worker";
	EXPECT_EQ(GTranslateRuns.load() + GMainRuns.load() + GPartRuns.load(), 0u);
}

// The XF3 review's plan lens 1: an image step keys its own Image value alone (texture-2), so the same image in several records -
// a kit's shared atlas, a library's material each .blend composes - gave their image steps one StaticKey, whose DDC manifest
// keeps 4 input sets, each naming its own record's Translate step as the Upstream input it was judged by: a fresh BuildState
// over the same DDC (another worktree, a branch switched back) missed for a fifth record and rebuilt its image, evicting
// another's set. A step that keys no intermediate keys its record now (MakeKeyBlob's Declared "Record"): five records, five
// StaticKeys, and the fresh start builds no image. Seen failing at 9e40e7e6: one StaticKey for the five, and the fresh start
// built the atlas again.
TEST_F(BuildServiceTranslateTest, TheSameEmbeddedImageInFiveRecordsKeysEachRecordsImageStepApart)
{
	std::vector<SAssetId64> atlases;
	for (uint32 i = 0u; i < 5u; ++i)
	{
		WriteContent(
			FString::Format("Набір/Ящик {}.tlate", i).View(),
			FString::Format("part ящик {}\nimage Atlas атлас 1\n", i).View());
	}
	StartRegistry();
	for (uint32 i = 0u; i < 5u; ++i)
	{
		atlases.push_back(IdOf(FString::Format("/Project/Набір/Ящик {}.tlate#image:Atlas", i).View()));
		ASSERT_TRUE(atlases.back().IsValid()) << i;
	}
	const auto buildAll = [&] (CBuildService& Service)
	{
		for (const SAssetId64 id : atlases)
		{
			ASSERT_EQ(Service.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
				<< Failure(Service, id).CStr();
		}
	};
	{
		CBuildService& cold = MakeService();
		buildAll(cold);
		EXPECT_EQ(ImageBuildsOf("Atlas"), 5u);
		EndServices();
	}
	std::vector<hash::SContentHash> keys;
	for (const SBuildStateEntry& entry : ReadEntries())
	{
		if (entry.Step.Builder == FStringView(ImageBuilderName)
			&& std::find(keys.begin(), keys.end(), entry.StaticKey) == keys.end())
		{
			keys.push_back(entry.StaticKey);
		}
	}
	EXPECT_EQ(keys.size(), 5u) << "a StaticKey per record";

	// A fresh BuildState over the same DDC: each record's image a DDC hit.
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(GetBuildStatePath(ProjectDir()), ec)) << ec.message();
	ResetCounts();
	CBuildService& fresh = MakeService();
	buildAll(fresh);
	EXPECT_EQ(ImageBuildsOf("Atlas"), 0u) << "built again: a manifest shared by the five lost a record's input set";
}

TEST_F(BuildServiceTranslateTest, AnEditOfAFileTranslateReadsAndATextureAddedAtAPathItProbedEachTranslateAgain)
{
	StartRegistry();
	BuildCold();

	// The companion it read (ReadInputFile): judged by its stamp on the main thread, then hashed again on a worker.
	WriteContent("Моделі/Корабель дані.tdat", "ship data, version 2");
	Rescan({ DataPath });
	{
		CBuildService& service = MakeService();
		EXPECT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Building)
			<< "the companion's stat moved";
		BuildAll(service);
		EXPECT_EQ(GTranslateRuns.load(), 1u);
		EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 3u);
		EXPECT_TRUE(HeaderTextOf(Ship).Contains(
			FString::Format(
				"bin Корабель дані.tdat: {}\n", hash::HashContent(ToBytes("ship data, version 2")).ToString()).View()))
			<< HeaderTextOf(Ship).CStr();
		EndServices();
	}

	// A texture at the path it probed and found nothing at (ResolvePath): a record answers now.
	WriteContent("Моделі/Зонд.png", "not a PNG: a record all the same");
	Rescan({ ProbePath });
	const SAssetId64 probe = IdOf(ProbePath);
	ASSERT_TRUE(probe.IsValid());
	CBuildService& service = MakeService();
	EXPECT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Building) << "the probe answers another id";
	BuildAll(service);
	EXPECT_EQ(GTranslateRuns.load(), 1u);
	SAssetData data;
	const std::optional<SRecordId> record = Registry->Live().FindByPath(ProbePath);
	ASSERT_TRUE(record && Registry->Live().GetRecord(*record, data));
	EXPECT_TRUE(HeaderTextOf(Ship).Contains(FString::Format("texture Зонд.png: {}\n", data.Id.Guid.ToString()).View()))
		<< HeaderTextOf(Ship).CStr();
}

// §7.9 through the record's one Translate step (M9a decision 12: every step of a record needs the same "I:<record>" step):
// a part's step starts the Translate, which reads the first source and waits; the source is saved; the main asset's step,
// requested after the save, needs the Translate step and joins it while it runs (one run of a key at once). Its commit rests
// on the Translate's older plan (the outcome's stamp), so the next Ensure plans again and translates the saved source,
// instead of answering Ready over an intermediate of the earlier bytes.
TEST_F(BuildServiceTranslateTest, AStepRequestedAfterASaveIsNotServedFromATranslateThatReadTheSourceBefore)
{
	StartRegistry();
	CBuildService& service = MakeService();
	const SHoldTheTranslate hold;
	service.SetReadSourceHookForTest(&HoldTheTranslate);
	ASSERT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "the Translate read the "
			"first source and waits";

	WriteContent(
		"Моделі/Корабель.tlate", "part alpha, saved mid-translate\nbin Корабель дані.tdat\ntexture Зонд.png\n");
	Rescan({ ShipPath });
	ASSERT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Building);
	// The main asset's step returns Need of the Translate step at once (no builder runs for that), and this thread joins it.
	(void)service.PumpUntil([] { return false; }, 1.0);
	GTranslateRelease.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	ASSERT_TRUE(HeaderTextOf(Ship).Contains("\npart alpha\n"))
		<< "the premise: the main asset's step joined the Translate that read the "
			"first source: "
		<< HeaderTextOf(Ship).CStr();
	ASSERT_EQ(GTranslateRuns.load(), 1u);

	EXPECT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Building)
		<< "planned again: its commit rests on the "
			"Translate's older plan";
	EXPECT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Ship).CStr();
	EXPECT_TRUE(HeaderTextOf(Ship).Contains("\npart alpha, saved mid-translate\n")) << HeaderTextOf(Ship).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "translated again, once";
}

// The same through a Translate step that finished and that another step of the record still holds: the part's builder waits
// at the barrier with the first intermediate in hand. The main asset's step, planned after the save, needs the Translate
// step: the finished one is older than its plan, so the record is translated anew for it and it builds the saved source.
TEST_F(BuildServiceTranslateTest, AStepRequestedAfterASaveDoesNotTakeAFinishedTranslateAnotherStepStillHolds)
{
	StartRegistry();
	CBuildService& service = MakeService();
	GBarrierExpected.store(2u, std::memory_order_release);   // the part's run waits there until the main asset's arrives
	ASSERT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GBarrierArrived.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "the part's builder "
			"holds the finished Translate step's output";
	ASSERT_EQ(GTranslateRuns.load(), 1u);

	WriteContent(
		"Моделі/Корабель.tlate",
		"part alpha, saved while a part holds the intermediate\nbin Корабель дані.tdat\ntexture Зонд.png\n");
	Rescan({ ShipPath });
	ASSERT_EQ(service.Ensure(Ship, EBuildPriority::Escalated), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	EXPECT_TRUE(HeaderTextOf(Ship).Contains("\npart alpha, saved while a part holds the intermediate\n"))
		<< "its first build, not one over "
			"the intermediate the part held: "
		<< HeaderTextOf(Ship).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "translated anew for the main asset's step";
	EXPECT_EQ(service.Ensure(Ship, EBuildPriority::Escalated), EEnsureResult::Ready)
		<< "decided as of its own plan: nothing older";
	EXPECT_EQ(service.EnsureNow(Parts[0], EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Parts[0]).CStr();
	EXPECT_TRUE(HeaderTextOf(Parts[0]).Contains("\npart alpha, saved while a part holds the intermediate\n"))
		<< "the part, decided as "
			"of the older Translate, built again over the saved source: "
		<< HeaderTextOf(Parts[0]).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 2u);
}

// A Retry is served only by runs planned with it, the record's Translate step's included (Retry arms it with any of the
// record's steps): a part's step starts the Translate of a source that asks to fail, which waits; the main asset is retried,
// and its step, planned with the Retry, needs the Translate step and joins it while it runs. That Translate failure does not
// answer the Retry: the next Ensure plans again and translates again with the Retry, once.
TEST_F(BuildServiceTranslateTest, ARetryWhoseStepJoinedATranslatePlannedWithoutItTranslatesAgainOnce)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}fail\n", ShipSource).View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SHoldTheTranslate hold;
	service.SetReadSourceHookForTest(&HoldTheTranslate);
	ASSERT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "the Translate waits";

	service.Retry(Ship);
	ASSERT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Building);
	// The main asset's step returns Need of the Translate step at once (no builder runs for that), and this thread joins it.
	(void)service.PumpUntil([] { return false; }, 1.0);
	GTranslateRelease.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	service.SetReadSourceHookForTest(nullptr);
	ASSERT_EQ(GTranslateRuns.load(), 1u)
		<< "the premise: the main asset's step failed on the Translate planned before the Retry";

	EXPECT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Building)
		<< "the Retry is not served yet: planned with it";
	EXPECT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	EXPECT_TRUE(Failure(service, Ship).Contains("BUILD001 error: its Translate step")) << Failure(service, Ship).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "translated again for the Retry, once";
	EXPECT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Failed)
		<< "served: its failure answers from now on";
	EXPECT_EQ(GTranslateRuns.load(), 2u);
}

// The record's Translate step planned anew after its last run finished, while that run's commit still waits: the
// Translate failed (F0, recorded); the main asset is retried, and a part's step plans the Translate again with the Retry
// (T2), which succeeds - and nothing commits it yet (only the pool's completions are pumped, never a service call that
// commits). The main asset's step, requested while T2 ran (after an unrelated save) and held in the queue by one step at a
// time, needs the Translate step once T2's node is gone; the one planned for it first records what T2's run found, so it
// is a state hit of T2's entry, not F0 found again. (Seen failing with neither of Resolve's two drains: the main asset
// Failed, its Translate step finding F0 again; and, once a Translate plan carries the Retry while it is Running, T3 then
// found T2's output in the DDC instead: a manifest hit.)
TEST_F(BuildServiceTranslateTest, ATranslatePlannedAnewAfterItsLastRunFinishedPlansFromWhatThatRunRecorded)
{
	StartRegistry();
	CBuildService& service = MakeService(true, nullptr, 0.0f, 1u);
	GTranslateFails.store(true, std::memory_order_release);
	ASSERT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	ASSERT_EQ(GTranslateRuns.load(), 1u) << "the premise: F0 recorded";
	GTranslateFails.store(false, std::memory_order_release);
	service.Retry(Ship);

	const SHoldTheTranslate hold;
	service.SetReadSourceHookForTest(&HoldTheTranslate);
	ASSERT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "T2, planned with the "
			"Retry for the part, waits";
	Ddc.ResetCounters();   // T2 has looked in the DDC already: what follows is the part's, the main asset's and T3's
	WriteContent("Цілі/Інше.notl", "an unrelated file");
	Rescan({ "/Project/Цілі/Інше.notl" });
	ASSERT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Building)
		<< "requested while T2 runs: queued behind it";
	GTranslateRelease.store(true, std::memory_order_release);
	// T2 ends (its commit queued), the part builds and lets T2's node go, then the main asset's step needs the Translate step.
	(void)test::WaitUntil([this]
	{
		Pool->PumpCompletions();
		return GMainBuilds.load(std::memory_order_acquire) > 0u;
	}, std::chrono::seconds(5));
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	service.SetReadSourceHookForTest(nullptr);
	EXPECT_EQ(GPartBuilds.load(), 1u) << "the premise: the part built over T2";
	EXPECT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(service, Ship).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "F0's and T2's: the Translate step planned anew found T2's entry current";
	EXPECT_EQ(Ddc.GetCounters().ManifestHits, 0u)
		<< "a state hit of T2's entry: T3 read no DDC manifest (the part and the main asset "
			"missed theirs)";
}

// A retried step that failed on a Translate step planned before its Retry is not settled by a Translate run a sibling
// plans after it: a part's step starts T1, which will fail, and T1 is held; the main asset is retried, and its step joins
// T1. T1 fails, and both steps with it (only the pool's completions are pumped: nothing commits yet); then the other part
// plans T2, which takes the Retry and succeeds, before the main asset's request commits. That commit is not answered by
// T1's failure: the latest Translate run since the Retry was taken succeeded, so a plan now would not fail - the main asset
// plans again and is Ready, translated twice. Nor is the first part, not retried itself, settled on T1's failure: it plans
// again and is Ready over T2's entry. (Seen failing on the previous commit, whose shared Retry flag T2's plan cleared:
// Failed at once; and, for the first part, at 9af89714: Failed on T1's failure.)
TEST_F(BuildServiceTranslateTest, ARetriedStepThatFailedOnATranslatePlannedBeforeItIsNotSettledByOneASiblingPlansAfter)
{
	StartRegistry();
	CBuildService& service = MakeService();
	const SHoldTheTranslate hold;
	service.SetReadSourceHookForTest(&HoldTheTranslate);
	GTranslateFails.store(true, std::memory_order_release);
	ASSERT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "T1, planned without the "
			"Retry, waits";
	service.Retry(Ship);
	ASSERT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Building);
	// The main asset's step returns Need of the Translate step at once (no builder runs for that), and this thread joins it.
	(void)service.PumpUntil([] { return false; }, 1.0);
	GTranslateRelease.store(true, std::memory_order_release);
	// T1 fails, and the two steps that needed it; only the pool's completions: their requests do not commit.
	(void)test::WaitUntil([this]
	{
		Pool->PumpCompletions();
		return false;
	}, std::chrono::seconds(1));
	GTranslateFails.store(false, std::memory_order_release);
	ASSERT_EQ(service.Ensure(Parts[1], EBuildPriority::Visible), EEnsureResult::Building);
	(void)test::WaitUntil([this]
	{
		Pool->PumpCompletions();
		return GPartBuilds.load(std::memory_order_acquire) > 0u;
	}, std::chrono::seconds(10));
	ASSERT_EQ(GPartBuilds.load(), 1u)
		<< "the premise: the other part's T2, planned with the Retry, succeeded and the part built";
	ASSERT_EQ(GTranslateRuns.load(), 2u);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	service.SetReadSourceHookForTest(nullptr);

	EXPECT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Ship).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "T1 and T2: the main asset's step found T2's entry current";
	EXPECT_EQ(GMainBuilds.load(), 1u);
	EXPECT_EQ(service.EnsureNow(Parts[0], EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Parts[0]).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "the first part's step over T2's entry too";
	EXPECT_EQ(GPartBuilds.load(), 2u) << "each part once";
}

// A Translate step reads only its source and the files it names: GetUpstream answers it Missing, with BUILD001, and asks the
// scheduler for nothing, so no Translate run returns NeedInputs and every one that is not cancelled hands its commit on
// before the scheduler hears of it - which the record's Translate-Retry state rests on. The ship's Translate asks for the
// Header of a record whose own step fails (the remap target: its importer has no Translate step). (Seen failing without the
// refusal: the Translate needed the target's step and the scheduler failed it when that failed, with no commit, so the
// record's Retry stayed Running and the retried part was planned again and again - still Building at the 10 s bound, the
// target's builder run, the Translate run many times.)
TEST_F(
	BuildServiceTranslateTest,
	ATranslateThatAsksForAnUpstreamGetsMissingWithBuild001AndARetriedStepThatFailedOnItSettles)
{
	ExpectARetriedPartToSettleOnItsTranslatesFailure(
		"upstream /Project/Цілі/Ціль.notl",
		"asked for an upstream (/Project/Цілі/Ціль.notl's 'Header' value): a Translate step reads none");
}

// The same for a Translate that returns NeedInputs having asked for nothing (an importer outside the contract): it fails
// with BUILD001 rather than name no input to the scheduler, so its failure is committed and answers the Retry. (Seen failing
// without that check in CStepRunner::Build: the scheduler failed the run - "the step needs inputs but named none" - with no
// commit, and the retried part stayed Building at the 10 s bound.)
TEST_F(BuildServiceTranslateTest, ATranslateThatReturnsNeedInputsFailsWithBuild001AndARetriedStepThatFailedOnItSettles)
{
	ExpectARetriedPartToSettleOnItsTranslatesFailure(
		"needinputs", "returned NeedInputs: a Translate step needs no input");
}

// The drain at the head of Resolve's "I:" branch: a Translate run planned before a Retry, whose commit is still queued when
// a sibling's need plans the next Translate run with the Retry, is recorded first, so its failure never counts as the run
// that ended since the Retry was taken (ETranslateRetry). Two steps on workers at most: T1, planned for a part before the
// main asset's Retry, will fail and is held; the main asset, retried, joins it; another record's Translate holds the second
// worker, so the other part, requested now, waits in the queue. T1 fails, and the two steps that needed it with it (only the
// pool's completions are pumped: no request commits, no service call drains), its node goes, and the other part, let onto a
// worker, needs the Translate step: T2 is planned with the Retry and held. The main asset's request then commits while T2
// runs - unanswered, as T2 has not ended - and its next Ensure is Ready over T2's output; so is the first part's, whose
// request committed with the main asset's and was not settled on T1's failure either. (Seen failing with that drain
// removed: T2 took the Retry first, T1's commit, recorded after, counted as the run since the take, and the main asset
// settled Failed on T1's failure though T2 succeeded; and, for the first part, at 9af89714: Failed on T1's failure.)
TEST_F(
	BuildServiceTranslateTest, ARetriedStepIsNotAnsweredByTheQueuedCommitOfATranslatePlannedBeforeTheRetryASiblingTook)
{
	WriteContent("Блок/Блок.tlate", "part block\n");
	WriteMeta("Блок/Блок.tlate", "2c3d4e5f6a7b48c9a0e1f2a3b4c5d6e7");
	StartRegistry();
	const SAssetId64 blocker = IdOf("/Project/Блок/Блок.tlate");
	CBuildService& service = MakeService(true, nullptr, 0.0f, 2u);
	const SHoldTheTranslate hold;
	service.SetReadSourceHookForTest(&HoldTheTranslatesInTurn);
	GTranslateFails.store(true, std::memory_order_release);
	ASSERT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) == 1u; }, 10.0))
		<< "T1, planned without the "
			"Retry, waits";
	GTranslateFails.store(false, std::memory_order_release);   // T1 read it as it started: it fails, and every later Translate succeeds
	service.Retry(Ship);
	ASSERT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Building);
	// The main asset's step returns Need of the Translate step at once (no builder runs for that), and this thread joins it.
	(void)service.PumpUntil([] { return false; }, 1.0);
	ASSERT_EQ(service.Ensure(blocker, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) == 2u; }, 10.0))
		<< "the other record's "
			"Translate holds the second worker";
	ASSERT_EQ(service.Ensure(Parts[1], EBuildPriority::Visible), EEnsureResult::Building) << "queued behind the two";

	GTranslateTurns.store(1u, std::memory_order_release);   // T1 goes, and fails
	ASSERT_TRUE(test::WaitUntil([this]
	{
		Pool->PumpCompletions();
		return GTranslateHeld.load(std::memory_order_acquire) == 3u;
	}, std::chrono::seconds(10))) << "T2, planned with the Retry for the other part once T1's node went, waits";
	(void)service.PumpUntil([] { return false; }, 0.5);     // the requests that failed on T1 commit, T2 still running
	GTranslateTurns.store(3u, std::memory_order_release);   // the other record's Translate and T2 go
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	service.SetReadSourceHookForTest(nullptr);
	ASSERT_EQ(GPartBuilds.load(), 1u) << "the premise: T2 succeeded and the other part built over it";
	ASSERT_EQ(GTranslateRuns.load(), 3u) << "T1, the other record's and T2";

	EXPECT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Ship).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 3u) << "the main asset's step found T2's entry current";
	EXPECT_EQ(GMainBuilds.load(), 2u) << "the other record's main asset and this one";
	EXPECT_EQ(service.EnsureNow(Parts[0], EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Parts[0]).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 3u) << "the first part's step over T2's entry too";
	EXPECT_EQ(GPartBuilds.load(), 2u) << "each part once";
}

// A step of the record that is still building when another of its steps is retried, and fails on a Translate run planned
// before that Retry, is not settled on the failure: the record's Translate step is retried with any of its steps, so a plan
// now would not find it (ETranslateRetry), while a Failed answer would hold until the registry or the builders move - the
// Retry drops only the answers settled before it came (PlanFailedSiblingsAnew). A part's step starts T1, which will fail,
// and T1 is held; the main asset is retried while the part builds; T1 fails, and the part's request with it. The part's
// next Ensure plans again: T2 takes the Retry and succeeds, the part builds over it, and the main asset is Ready over T2's
// entry. (Seen failing at 9af89714: the part answered Failed on T1's failure, translated once - cross-piece review G2-2's
// in-flight sibling.)
TEST_F(
	BuildServiceTranslateTest, AStepBuildingWhenItsRecordIsRetriedIsNotSettledOnATranslateFailurePlannedBeforeTheRetry)
{
	StartRegistry();
	CBuildService& service = MakeService();
	const SHoldTheTranslate hold;
	service.SetReadSourceHookForTest(&HoldTheTranslate);
	GTranslateFails.store(true, std::memory_order_release);
	ASSERT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "T1, planned without the "
			"Retry, waits";
	GTranslateFails.store(false, std::memory_order_release);   // T1 read it as it started: it fails, and every later Translate succeeds
	service.Retry(Ship);
	GTranslateRelease.store(true, std::memory_order_release);

	EXPECT_EQ(service.EnsureNow(Parts[0], EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Parts[0]).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "T1, and T2 planned with the Retry for the part";
	EXPECT_EQ(GPartBuilds.load(), 1u);
	EXPECT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Ship).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "the main asset's step found T2's entry current";
	EXPECT_EQ(GMainBuilds.load(), 1u);
}

// The same with a source whose every Translate fails: the part, not settled on T1's failure, plans again and T2 takes the
// Retry and fails - a failure a plan now finds again, so the part settles on it, translated twice, not again and again; and
// the main asset's Retry is answered by that same failure with no third Translate run. (Seen failing at 9af89714: the part
// settled on T1's failure, translated once; and, with the part not settled on T2's failure either, still Building at the
// 30 s bound.)
TEST_F(
	BuildServiceTranslateTest,
	AStepBuildingWhenItsRecordIsRetriedSettlesOnTheFailureOfTheTranslateRunPlannedWithTheRetry)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}fail\n", ShipSource).View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SHoldTheTranslate hold;
	service.SetReadSourceHookForTest(&HoldTheTranslate);
	ASSERT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "T1, planned without the "
			"Retry, waits";
	service.Retry(Ship);
	GTranslateRelease.store(true, std::memory_order_release);

	EXPECT_EQ(service.EnsureNow(Parts[0], EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed)
		<< Failure(service, Parts[0]).CStr();
	EXPECT_TRUE(Failure(service, Parts[0]).Contains("BUILD001 error: its Translate step"))
		<< Failure(service, Parts[0]).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "T1, and T2 planned with the Retry for the part";
	EXPECT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Failed)
		<< "settled: its failure answers from now on";
	EXPECT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed)
		<< Failure(service, Ship).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "the main asset's Retry answered by T2's failure";
	EXPECT_EQ(GPartBuilds.load() + GMainBuilds.load(), 0u);
}

// §7.9 for an unsaved edit (decision 25): a part's step starts the Translate, which reads the first source and waits; the
// source is saved; an inspector edit of the main asset builds in memory, its step joining that Translate while it runs. The
// edit's build rests on the Translate's older plan, and a registry commit (the save) landed since; nothing else builds the
// edit again while it stays unsaved (Ensure keeps it until the document's own file changes). So that build publishes
// nothing, and the same edit builds again at once, over a Translate of the saved source: published once. (Seen failing
// with no rule: the header is the first source's; and on 85547b83's publish-then-rebuild: 2 publications.)
TEST_F(
	BuildServiceTranslateTest,
	AnUnsavedEditBuiltOverATranslateThatReadTheSourceBeforeASaveBuildsAgainOverTheSavedSource)
{
	StartRegistry();
	CBuildService& service = MakeService();
	const SHoldTheTranslate hold;
	service.SetReadSourceHookForTest(&HoldTheTranslate);
	ASSERT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "the Translate read the "
			"first source and waits";

	WriteContent(
		"Моделі/Корабель.tlate", "part alpha, saved mid-translate\nbin Корабель дані.tdat\ntexture Зонд.png\n");
	Rescan({ ShipPath });
	reflect::CDataTree edit;
	ASSERT_TRUE(reflect::ParseYaml("Value: 7\n", edit));
	service.RunTransient(Ship, DocumentSnapshot_D::FromTree(edit), 1u);
	// The edit's step returns Need of the Translate step at once, and this thread joins it.
	(void)service.PumpUntil([] { return false; }, 1.0);
	GTranslateRelease.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	service.SetReadSourceHookForTest(nullptr);

	SIoChunkLocation location;
	ASSERT_TRUE(Chunks.back()->Resolve(SIoChunkId::Make(Ship, 0u, EIoChunkKind::Header), location));
	ASSERT_TRUE(location.IsMemory()) << "the edit's build, in memory";
	const std::span<const uint8> bytes = location.Memory.GetBytes();
	const FString header(FStringView(reinterpret_cast<const char*>(bytes.data()), static_cast<uint32>(bytes.size())));
	EXPECT_TRUE(header.Contains("\npart alpha, saved mid-translate\n"))
		<< "built again over the saved source: " << header.CStr();
	EXPECT_EQ(service.GetCounters().TransientBuilds, 1u)
		<< "published once: the build over the earlier Translate never was";
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "translated again for it, once";
	EXPECT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Ready) << "the unsaved edit serves";
	std::set<SAssetId64> changed;
	service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
	EXPECT_TRUE(changed.contains(Ship)) << "its publication listed";
	changed.clear();
	service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
	EXPECT_TRUE(changed.empty()) << "and nothing after it";
}

// Five models (more than the 4 input sets a DDC manifest keeps), at default settings: their steps key their own
// intermediates' values (Declared), so each step has a manifest of its own, and a start without BuildState over the same
// DDC (a fresh worktree, a lost log) finds every step there: no builder runs and nothing is translated. (Seen failing
// against P9's first tip, whose steps keyed neither the source nor the intermediate: one manifest per builder and label for
// every model, from which the latest models' input sets evicted the others', so their steps built again.)
TEST_F(BuildServiceTranslateTest, FiveModelsStepsKeyTheirOwnIntermediatesAndAllHitTheDdcWithoutBuildState)
{
	constexpr uint32 Count = 5u;
	for (uint32 i = 0u; i < Count; ++i)
	{
		const FString file = FString::Format("Флот/Корабель {}.tlate", i);
		WriteContent(file.View(), FString::Format("part {}\n", i).View());
		WriteMeta(file.View(), FString::Format("5f0e1d2c3b4a4958a7b6c5d4e3f2a1{:02x}", i).View());
	}
	StartRegistry();
	std::vector<SAssetId64> steps;
	for (uint32 i = 0u; i < Count; ++i)
	{
		const FString path = FString::Format("/Project/Флот/Корабель {}.tlate", i);
		steps.push_back(IdOf(path.View()));
		for (const FStringLiteral label : PartLabels)
		{
			steps.push_back(IdOf(FString::Format("{}#{}", path, label).View()));
		}
	}
	{
		CBuildService& cold = MakeService();
		for (const SAssetId64 id : steps)
		{
			ASSERT_EQ(cold.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
				<< Failure(cold, id).CStr();
		}
		EXPECT_EQ(GTranslateRuns.load(), Count);
		EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 3u * Count);
		EndServices();
	}

	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(GetBuildStatePath(ProjectDir()), ec)) << "BuildState lost";
	CBuildService& stateless = MakeService();
	for (const SAssetId64 id : steps)
	{
		ASSERT_EQ(stateless.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(stateless, id).CStr();
	}
	EXPECT_EQ(GTranslateRuns.load(), 0u) << "each Translate step a DDC hit";
	EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 0u) << "every step a DDC hit";
	EXPECT_EQ(stateless.GetCounters().DdcHits, 3u * Count);
}

// Byte-identical sources in three folders, each beside a companion and a texture of its own (I9's bit-exactness finding B1:
// two copies of one .gltf beside different .bin buffers): each translates from its own folder. What a Translate step reads
// and probes is named relative to its source, and Model.Gltf's intermediate stores the probed mount paths (decisions 13,
// 15), so its output follows its folder, and its key holds its source's mount path, the folder's with it (since M9c's G
// fix pass the file's own name too: GltfTranslateTest's two copies in one folder). Without it the copies share one key,
// and the DDC's manifest, which judges each recorded input by its mount path (the first folder's companion and probe, both
// unchanged), serves the first copy's intermediate to the others. The third copy's companion is byte-identical to the
// first's, so only its texture tells them apart: a key from the companions' content would still serve it the first's.
// (Seen failing against 8d60f183's BuildService.cpp, which keyed no folder: one Translate run for the three, and the second
// and third outputs the first's.)
TEST_F(BuildServiceTranslateTest, ByteIdenticalSourcesInThreeFoldersEachTranslateFromTheirOwnFolder)
{
	constexpr FStringLiteral Source = "part fleet\nbin дані.tdat\ntexture Зонд.png\n";
	constexpr FStringLiteral Folders[] = { "Флот/Перша", "Флот/Друга", "Флот/Третя" };
	constexpr FStringLiteral Data[] = {
		"the first folder's data", "the second folder's data", "the first folder's data"
	};
	for (uint32 i = 0u; i < std::size(Folders); ++i)
	{
		const FString model = FString::Format("{}/Корабель.tlate", Folders[i]);
		WriteContent(model.View(), Source);
		WriteMeta(model.View(), FString::Format("6a1f0e2d3c4b4a59b8c7d6e5f4a3b2{:02x}", i).View());
		WriteContent(FString::Format("{}/дані.tdat", Folders[i]).View(), Data[i]);
		const FString texture = FString::Format("{}/Зонд.png", Folders[i]);
		WriteContent(texture.View(), "not a PNG: a record all the same");
		WriteMeta(texture.View(), FString::Format("7b2a1f0e3d4c4b6ac9d8e7f6a5b4c3{:02x}", i).View());
	}
	StartRegistry();
	CBuildService& service = MakeService();
	std::vector<SAssetId64> models;
	for (const FStringLiteral folder : Folders)
	{
		models.push_back(IdOf(FString::Format("/Project/{}/Корабель.tlate", folder).View()));
		ASSERT_EQ(
			service.EnsureNow(models.back(), EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(service, models.back()).CStr();
	}
	EXPECT_EQ(GTranslateRuns.load(), 3u) << "each copy translated, from its own folder";
	EXPECT_EQ(service.GetCounters().Translated, 3u);
	for (uint32 i = 0u; i < std::size(Folders); ++i)
	{
		SCOPED_TRACE(Folders[i].CStr());
		SAssetData texture;
		const std::optional<SRecordId> record =
			Registry->Live().FindByPath(FString::Format("/Project/{}/Зонд.png", Folders[i]).View());
		ASSERT_TRUE(record && Registry->Live().GetRecord(*record, texture));
		const FString header = HeaderTextOf(models[i]);
		EXPECT_TRUE(header.Contains(
			FString::Format("bin дані.tdat: {}\n", hash::HashContent(ToBytes(Data[i])).ToString()).View()))
			<< "its own companion's bytes: " << header.CStr();
		EXPECT_TRUE(header.Contains(FString::Format("texture Зонд.png: {}\n", texture.Id.Guid.ToString()).View()))
			<< "its own folder's texture: " << header.CStr();
	}
}

// The source enters the key by its mount path, never a disk path: two checkouts of one project (two worktrees over the
// machine's one DDC) key the record's Translate step alike, so the second checkout translates nothing and builds nothing -
// every step a DDC hit. (Seen failing against a mutation keying the source's folder on disk: the second checkout translated
// again, under a StaticKey and a Key of its own.)
TEST_F(BuildServiceTranslateTest, TwoCheckoutsOfOneProjectKeyItsTranslateStepAlikeAndTheSecondTranslatesNothing)
{
	StartRegistry();
	BuildCold();
	const std::optional<SBuildStateEntry> first = EntryOf(TranslateBuilderName);
	ASSERT_TRUE(first.has_value());

	// The second checkout: the same files at another disk path, over the same DDC (the first tree, which holds it, stays).
	Registry->ShutDown();
	Registry.reset();
	FirstTree = std::move(Tree);
	MakeTree(" копія");
	WriteShipProject();
	StartRegistry();
	CBuildService& second = MakeService();
	BuildAll(second);
	EXPECT_EQ(GTranslateRuns.load(), 0u) << "the Translate step a DDC hit";
	EXPECT_EQ(GMainRuns.load() + GPartRuns.load(), 0u) << "every step a DDC hit";
	EXPECT_EQ(second.GetCounters().DdcHits, 3u);
	EndServices();
	const std::optional<SBuildStateEntry> other = EntryOf(TranslateBuilderName);
	ASSERT_TRUE(other.has_value()) << "the second checkout's own BuildState";
	EXPECT_EQ(other->StaticKey, first->StaticKey);
	EXPECT_EQ(other->Key, first->Key);
}

// Each step's check reads the stored intermediate (its Translate step, built once) and needs the Translate step's own check,
// which builds it twice and compares: once for the three, requested one after the other (§7.7: Assimp's determinism is
// proven by --determinism-check).
TEST_F(BuildServiceTranslateTest, TheDeterminismCheckOverItsStepsReportsNoBuild002)
{
	StartRegistry();
	CBuildService& service = MakeService(false);
	for (const SAssetId64 id : Steps())
	{
		EXPECT_EQ(
			service.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::Determinism, 30.0), EEnsureResult::Ready)
			<< Failure(service, id).CStr();
	}
	const SBuildServiceCounters counters = service.GetCounters();
	EXPECT_EQ(counters.DeterminismChecks, 4u) << "the three steps and their Translate step";
	EXPECT_EQ(counters.DeterminismMismatches, 0u) << "no BUILD002";
	EXPECT_EQ(GTranslateRuns.load(), 3u)
		<< "the intermediate the checks read, and the Translate step's check: twice, once for the three";
	EXPECT_EQ(counters.Translated, 3u);
	EXPECT_EQ(GMainBuilds.load() + GPartBuilds.load(), 6u) << "each step built twice";
}

// A Translate whose runs differ (Assimp's, were it not deterministic): its check is BUILD002, counted once, and fails the
// check of each step that needs it, naming the Translate step - the gate --determinism-check is. The steps were built first,
// so their checks read the stored intermediate through a state hit and only the Translate step's check translates. (Seen
// failing against bb896389's BuildService.cpp, whose checks read the intermediate and never built it twice: three Ready
// checks and no mismatch; and, with the check's result not kept for the service, translating twice per step.)
TEST_F(BuildServiceTranslateTest, TheDeterminismCheckOfATranslateWhoseRunsDifferFailsEachStepWithBuild002)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}nondeterministic\n", ShipSource).View());
	StartRegistry();
	BuildCold();
	const FString translateStep = SBuildStepId {
		SGuid::Parse(ShipGuid).value_or(SGuid {}).ToString(), FString(TranslateBuilderName), FString(), FString()
	}.ToString();
	test::CLogCapture capture;
	CBuildService& service = MakeService(false);
	for (const SAssetId64 id : Steps())
	{
		EXPECT_EQ(
			service.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::Determinism, 30.0), EEnsureResult::Failed);
		const FString why = Failure(service, id);
		EXPECT_TRUE(
			why.Contains(FString::Format("its Translate step {} failed its determinism check", translateStep).View()))
			<< why.CStr();
		EXPECT_TRUE(why.Contains("BUILD002: two builds differ (value 'Intermediate')")) << why.CStr();
	}
	const SBuildServiceCounters counters = service.GetCounters();
	EXPECT_EQ(counters.DeterminismChecks, 4u) << "the Translate step's and the three that failed on it";
	EXPECT_EQ(counters.DeterminismMismatches, 1u) << "the Translate step's BUILD002, once";
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "its check's two runs, once for the three";
	EXPECT_EQ(counters.Translated, 2u);
	EXPECT_EQ(GMainRuns.load() + GPartRuns.load(), 0u)
		<< "each step's check failed on the Translate step's before its builder ran";
	size_t build002 = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		build002 += entry.Level == log::ELevel::Error && entry.Line.Contains("BUILD002")
				&& entry.Line.Contains(translateStep.View())
			? 1u
			: 0u;
	}
	EXPECT_EQ(build002, 3u) << "each failed check's line names the Translate step and its BUILD002";
}

// -Ddc:Verify rebuilds the Translate step's state hit as it does a requested step's, though nothing requested it: its
// check and its mismatch are counted and the BUILD002 line logged (its upstream commit carries them to the owner). Once per
// service: the three steps, requested one after the other, each need the Translate step anew, and only the first of those
// runs rebuilds it (Assimp, for a model, is the cost -Ddc:Verify should pay once).
TEST_F(BuildServiceTranslateTest, DdcVerifyRebuildsTheTranslateStepsHitAndCountsAndLogsItsMismatch)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}nondeterministic\n", ShipSource).View());
	StartRegistry();
	BuildCold();
	test::CLogCapture capture;
	CBuildService& verifying = MakeService(true, nullptr, 100.0f);
	BuildAll(verifying);
	const SBuildServiceCounters counters = verifying.GetCounters();
	EXPECT_EQ(counters.VerifyChecks, 4u) << "the three steps' hits and their Translate step's";
	EXPECT_EQ(counters.VerifyMismatches, 1u)
		<< "the Translate step's: its runs differ; the steps' rebuilds read its stored value";
	EXPECT_EQ(counters.Translated, 1u) << "the verifying rebuild";
	EXPECT_EQ(GTranslateRuns.load(), 1u);
	size_t build002 = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		build002 += entry.Level == log::ELevel::Error && entry.Line.Contains("BUILD002")
				&& entry.Line.Contains(TranslateBuilderName)
			? 1u
			: 0u;
	}
	EXPECT_EQ(build002, 1u) << "one BUILD002 line naming the Translate step";
}

// A Translate that reads two files out of their names' order records their stamps by name, as a state hit stamps them while
// it judges the entry's (sorted) inputs: a worker's state hit over an unchanged entry - here -Ddc:Verify's, which sends
// every step to a worker - appends nothing.
TEST_F(BuildServiceTranslateTest, ATranslateReadingFilesOutOfNameOrderAppendsNothingOnAWorkerStateHit)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}bin Анкер.tdat\n", ShipSource).View());
	WriteContent("Моделі/Анкер.tdat", "anchor data");
	StartRegistry();
	BuildCold();
	const std::optional<SBuildStateEntry> cold = EntryOf(TranslateBuilderName);
	ASSERT_TRUE(cold.has_value());
	ASSERT_EQ(cold->FileStamps.size(), 2u);
	EXPECT_TRUE(cold->FileStamps[0].Name.View() < cold->FileStamps[1].Name.View())
		<< "by name, though read the other way round: " << cold->FileStamps[0].Name.CStr();
	CBuildService& verifying = MakeService(true, nullptr, 100.0f);
	BuildAll(verifying);
	EXPECT_EQ(verifying.GetCounters().VerifyChecks, 4u) << "every step a worker's state hit";
	EXPECT_EQ(verifying.GetCounters().StateAppends, 0u)
		<< "every entry unchanged, the Translate step's stamps included";
}

TEST_F(BuildServiceTranslateTest, ATranslateFailureFailsEachStepOnceWithBuild001NamingTheTranslateStep)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}fail\n", ShipSource).View());
	StartRegistry();
	const FString translateStep = SBuildStepId {
		SGuid::Parse(ShipGuid).value_or(SGuid {}).ToString(), FString(TranslateBuilderName), FString(), FString()
	}.ToString();
	{
		CBuildService& service = MakeService();
		for (const SAssetId64 id : Steps())
		{
			EXPECT_EQ(service.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
			const FString why = Failure(service, id);
			EXPECT_TRUE(
				why.Contains(FString::Format("BUILD001 error: its Translate step {} failed", translateStep).View()))
				<< why.CStr();
			EXPECT_TRUE(why.Contains("the source asks to fail")) << why.CStr();
		}
		EXPECT_EQ(GTranslateRuns.load(), 1u) << "translated once for the three";
		EXPECT_EQ(GMainRuns.load(), 0u) << "each step needed the Translate step first and failed on it: no builder ran";
		EXPECT_EQ(GPartRuns.load(), 0u);
		EXPECT_EQ(service.GetCounters().Failed, 3u);
		for (const SAssetId64 id : Steps())
		{
			EXPECT_EQ(service.Ensure(id, EBuildPriority::Visible), EEnsureResult::Failed) << "the failure holds";
		}
		EXPECT_EQ(GTranslateRuns.load() + GMainRuns.load() + GPartRuns.load(), 1u);
		const std::optional<SBuildStateEntry> entry = EntryOf(TranslateBuilderName);
		ASSERT_TRUE(entry.has_value());
		EXPECT_EQ(entry->Status, EBuildStatus::Failed) << "the Translate step's failure recorded, with what it read";
		EndServices();
	}
	CBuildService& next = MakeService();
	for (const SAssetId64 id : Steps())
	{
		EXPECT_EQ(next.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
		EXPECT_TRUE(Failure(next, id).Contains("BUILD001 error: its Translate step")) << Failure(next, id).CStr();
	}
	EXPECT_EQ(GTranslateRuns.load(), 0u) << "the recorded failure holds: no second translation";
}


namespace
{
// The non-empty lines of a failure (GetFailure joins them with a newline).
uint32 CountLines (const FString& Text)
{
	uint32 lines = 0u;
	for (const FStringView line : Text.View().Lines())
	{
		lines += line.IsEmpty() ? 0u : 1u;
	}
	return lines;
}
}


// A transient build (an unsaved edit of the record's main asset) fails on its failed Translate step without a line of its
// own - it only restarted for that input - so it says why with the scheduler's line and that step's own failure: GetFailure
// answers them (nothing Ensured the asset), every line is the transient build's warning, and nothing is published. Seen
// failing against 8d60f183's BuildService.cpp (M9a T9-fix2): no warning was logged and GetFailure answered false.
TEST_F(BuildServiceTranslateTest, AFailedTransientBuildSaysWhyWithItsFailedInputsOwnFailure)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}fail\n", ShipSource).View());
	StartRegistry();
	CBuildService& service = MakeService(false);
	reflect::CDataTree edit;
	ASSERT_TRUE(reflect::ParseYaml("Value: 7\n", edit));
	test::CLogCapture capture;
	service.RunTransient(Ship, DocumentSnapshot_D::FromTree(edit), 1u);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	const FString why = Failure(service, Ship);
	EXPECT_TRUE(why.Contains("its input 'I:")) << why.CStr();
	EXPECT_TRUE(why.Contains("Test.TranslatingImporter: the source asks to fail")) << why.CStr();
	SIoChunkLocation location;
	EXPECT_FALSE(Chunks.back()->Resolve(SIoChunkId::Make(Ship, 0u, EIoChunkKind::Header), location))
		<< "nothing published";
	uint32 warnings = 0u;
	bool bNamesTheTranslateFailure = false;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		if (entry.Level == log::ELevel::Warning
			&& entry.Line.Contains(FString::Format("transient build of {}: ", ShipPath).View()))
		{
			++warnings;
			bNamesTheTranslateFailure = bNamesTheTranslateFailure || entry.Line.Contains("the source asks to fail");
		}
	}
	EXPECT_EQ(warnings, CountLines(why)) << "every line logged";
	EXPECT_TRUE(bNamesTheTranslateFailure);

	// A later build of the edit that publishes ends it.
	WriteContent("Моделі/Корабель.tlate", ShipSource);
	Rescan({ ShipPath });
	service.RunTransient(Ship, DocumentSnapshot_D::FromTree(edit), 2u);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	EXPECT_TRUE(Chunks.back()->Resolve(SIoChunkId::Make(Ship, 0u, EIoChunkKind::Header), location))
		<< Failure(service, Ship).CStr();
	EXPECT_TRUE(Failure(service, Ship).IsEmpty()) << Failure(service, Ship).CStr();
}

TEST_F(BuildServiceTranslateTest, AStepOfARecordWithoutATranslateStepGetsMissingWithBuild001)
{
	StartRegistry();
	const SAssetId64 target = IdOf("/Project/Цілі/Ціль.notl");
	CBuildService& service = MakeService();
	EXPECT_EQ(service.EnsureNow(target, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	const FString why = Failure(service, target);
	EXPECT_TRUE(why.Contains("BUILD001 error: no Translate step for Test.PlainImporter")) << why.CStr();
	EXPECT_EQ(GTranslateRuns.load(), 0u);
	EXPECT_EQ(GPartRuns.load(), 1u) << "Missing, not NotReady: no restart";

	// Its failure recorded with what it read: the file it read as an input file, with no stamp (a builder's entry records
	// none, so it is written as an M8 host writes it).
	const std::optional<SBuildStateEntry> entry = EntryOf(PartBuilderName);
	ASSERT_TRUE(entry.has_value());
	EXPECT_EQ(entry->Status, EBuildStatus::Failed);
	EXPECT_TRUE(std::any_of(
		entry->Inputs.begin(), entry->Inputs.end(),
		[] (const SDdcInput& Input) { return Input.Kind == "File" && Input.Name == "/Project/Цілі/Ціль.notl"; }));
	EXPECT_TRUE(entry->FileStamps.empty()) << "only a Translate step records its files' stamps";
}

TEST_F(BuildServiceTranslateTest, ATranslateNameWithNeitherARowNorASeamHasNoKeyVersionAndIsBuild003)
{
	SBuilderKeyVersion version;
	FString error;
	EXPECT_FALSE(FindTranslateKeyVersion("Translate:Test.NoSuchImporter", version, &error));
	EXPECT_TRUE(error.StartsWith(
		"BUILD003 error: no Assets/BuilderVersions.inl row names the Translate step 'Translate:Test.NoSuchImporter'"))
		<< error.CStr();
	EXPECT_FALSE(version.Version.IsValid());

	// The seam's name (this fixture's), as K9b's row will give Translate:Model.Gltf its own.
	error.Clear();
	ASSERT_TRUE(FindTranslateKeyVersion(TranslateBuilderName, version, &error)) << error.CStr();
	EXPECT_EQ(version, MakeSeamVersion());
	EXPECT_EQ(GetTranslateBuilder(*FindImporter(TranslatingImporterName)), FString(TranslateBuilderName));
	EXPECT_EQ(FindTranslateKeyVersion("Translate:Model.Gltf", version), FindBuilder("Translate:Model.Gltf") != nullptr)
		<< "Model.Gltf's: its BuilderVersions.inl row once K9b adds it";
#if FRT_WITH_DEV_TOOLS
	Seam.reset();
	EXPECT_FALSE(FindTranslateKeyVersion(TranslateBuilderName, version)) << "the seam withdrawn";
#endif
}

// The DDC lost every record behind a current BuildState (a collected store), so the main asset is Ready from BuildState
// and its Header does not read; its rebuild after the failed read (ReportReadFailure, decision 36) first finds the Translate
// step's intermediate gone too and fails on it. The service repairs the intermediate and runs the request once more, and
// that run still rebuilds: the Header reads back. Seen failing against 8d60f183's BuildService.cpp (M9a T9-fix2): the
// failed rebuild ended the asset's repair, so the run after the intermediate's repair took the asset's stale entry as a
// worker's state hit and published again the location the read had failed on: Ready, with no Header.
TEST_F(BuildServiceTranslateTest, ARebuildAfterAFailedReadThatFindsItsIntermediateGoneStillRebuildsOnceThatIsRepaired)
{
	StartRegistry();
	BuildCold();
	std::error_code ec;
	std::filesystem::remove_all(Ddc.GetRoot() / "Records", ec);
	ASSERT_FALSE(ec) << ec.message();
	CBuildService& service = MakeService(false);
	ASSERT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Ready) << "BuildState's entry is current";
	ASSERT_TRUE(HeaderOf(Ship).empty()) << "its record is gone";
	(void)service.ReportReadFailure(Ship);
	EXPECT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Ship).CStr();
	EXPECT_TRUE(HeaderTextOf(Ship).StartsWith("main\nintermediate\n")) << "rebuilt: " << Failure(service, Ship).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 1u) << "the intermediate repaired";
	EXPECT_EQ(GMainBuilds.load(), 1u) << "the main asset rebuilt once";
}

// O-MC-1's fix A (M9c decision 52; _m9b/O-MC-1-Investigation.md, its test T1), the cousin of the case above whose rebuild
// fails for good: the DDC lost every record behind a current BuildState, the main asset is Ready from BuildState and its
// Header does not read, and its rebuild after the failed read (ReportReadFailure, decision 36) - the intermediate repaired
// first - fails in its builder. The failure keeps no last good output: the one BuildState names is the location the read
// just failed on, so it is neither published again nor recorded beside the failure, the asset ends Failed naming the
// builder's failure (a load says why, instead of "failed to read again after a rebuild"), and the chunk source no longer
// resolves it to that record (ReportReadFailure forgets what it published). Seen failing at 7e2854a8's code (no fix A):
// Ready, the stale location published again and resolved by the chunk source.
TEST_F(BuildServiceTranslateTest, AFailedRebuildAfterAFailedReadDoesNotPublishTheLocationTheReadFailedOnAgain)
{
	StartRegistry();
	BuildCold();
	std::error_code ec;
	std::filesystem::remove_all(Ddc.GetRoot() / "Records", ec);
	ASSERT_FALSE(ec) << ec.message();
	CBuildService& service = MakeService(false);
	ASSERT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Ready) << "BuildState's entry is current";
	ASSERT_TRUE(HeaderOf(Ship).empty()) << "its record is gone";
	ASSERT_TRUE(service.GetLocations(Ship).has_value()) << "the premise: BuildState's locations are published";
	GMainFails.store(true, std::memory_order_release);
	(void)service.ReportReadFailure(Ship);
	EXPECT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed)
		<< "published again: " << Failure(service, Ship).CStr();
	const FString why = Failure(service, Ship);
	EXPECT_TRUE(why.Contains("Test.TranslatedMain: asked to fail (GMainFails)")) << why.CStr();
	EXPECT_FALSE(service.GetLocations(Ship).has_value()) << "nothing published";
	SIoChunkLocation location;
	EXPECT_FALSE(Chunks.back()->Resolve(SIoChunkId::Make(Ship, 0u, EIoChunkKind::Header), location))
		<< "the chunk source still resolves the location the read failed on";
	EXPECT_EQ(GTranslateRuns.load(), 1u) << "the intermediate repaired";
	EXPECT_EQ(GMainBuilds.load(), 0u) << "the main builder failed";
	EXPECT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Failed) << "settled";

	// Planned again after a registry commit that leaves the ship as it was (another file saved), the main thread judges the
	// recorded failure current: it keeps no last good output, so nothing is published from it.
	WriteContent("Цілі/Ціль.notl", "a remap target, saved again");
	Rescan({ "/Project/Цілі/Ціль.notl" });
	EXPECT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed)
		<< "the recorded failure "
			"kept the location the read failed on: "
		<< Failure(service, Ship).CStr();
	EXPECT_FALSE(service.GetLocations(Ship).has_value());
}

// O-MC-1's fix A, its first change (decision 52; the checker's change 1): a step that failed because the step it needs
// through GetUpstream failed (the scheduler's "its input 'A:<id64>' failed") says why that step failed, as a step fed by its
// record's failed Translate step does (BUILD001 naming it). The reader of the ship's Header fails on the ship's main
// builder, and its failure names that builder's own message. Seen failing at 7e2854a8's code: only the scheduler's line.
TEST_F(BuildServiceTranslateTest, AStepWhoseUpstreamFailedSaysWhyThatUpstreamFailed)
{
	WriteContent("Читачі/Читач.tupl", FString::Format("upstream {}\n", ShipGuid).View());
	WriteMeta("Читачі/Читач.tupl", "3d4e5f6a7b8c49d0a1b2c3d4e5f6a7b8");
	StartRegistry();
	const SAssetId64 reader = IdOf("/Project/Читачі/Читач.tupl");
	CBuildService& service = MakeService();
	GMainFails.store(true, std::memory_order_release);
	ASSERT_EQ(service.EnsureNow(reader, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	const FString why = Failure(service, reader);
	EXPECT_TRUE(why.Contains(FString::Format("its input 'A:{:016x}' failed", Ship.Value).View())) << why.CStr();
	EXPECT_TRUE(why.Contains("Test.TranslatedMain: asked to fail (GMainFails)")) << why.CStr();
}

// G2-1 (the cross-piece review): a determinism check from an empty DDC over a kept BuildState - `assets build
// --determinism-check --ci` with a fresh FRT_DDC_DIR, or after a DDC collection (V9's refix run). Each step's check reads
// its record's Translate step, a state hit of BuildState with no record behind it in this DDC; the check of a step that
// reads the main asset through GetUpstream (the Test.Upstream reader) reads a state hit of that asset's step, whose record
// is not there either. Each check reports what it found unreadable, gets decision 36's repair of it (the intermediate, then
// the main asset's output, built again into the DDC) and is requested again, at most kMaxUpstreamRepairRetries times in
// a row, as a Store step's request is (CommitStore): every check passes. The intermediate is built once more, beside its
// own check's two runs, and only the checks that ended are counted. (Seen failing at 41658316: each of the record's three
// checks Failed with "its Translate step's stored intermediate is not readable from the DDC: it is built again", and the
// reader's on its input 'A:'; the repairs were armed but no check ran again.)
TEST_F(BuildServiceTranslateTest, ADeterminismCheckFromAnEmptyDdcOverAKeptBuildStateRepairsWhatItReadsAndPasses)
{
	WriteContent("Читачі/Читач.tupl", FString::Format("upstream {}\n", ShipGuid).View());
	WriteMeta("Читачі/Читач.tupl", "3d4e5f6a7b8c49d0a1b2c3d4e5f6a7b8");
	StartRegistry();
	const SAssetId64 reader = IdOf("/Project/Читачі/Читач.tupl");
	std::vector<SAssetId64> checked = Steps();
	checked.push_back(reader);
	{
		CBuildService& cold = MakeService();
		for (const SAssetId64 id : checked)
		{
			ASSERT_EQ(cold.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
				<< Failure(cold, id).CStr();
		}
		EndServices();
	}
	FString error;
	ASSERT_TRUE(ExtraDdc.Open(Tree->Tree.Root / FStringView("Порожній DDC").ToPath(), &error)) << error.CStr();
	test::CLogCapture capture;
	CBuildService& service = MakeService(false, &ExtraDdc);
	for (const SAssetId64 id : checked)
	{
		EXPECT_EQ(
			service.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::Determinism, 30.0), EEnsureResult::Ready)
			<< Failure(service, id).CStr();
	}
	const SBuildServiceCounters counters = service.GetCounters();
	EXPECT_EQ(counters.DeterminismChecks, 5u)
		<< "the four steps' checks and the Translate step's, each once: a run requested again is not "
			"counted";
	EXPECT_EQ(counters.DeterminismMismatches, 0u);
	EXPECT_EQ(GTranslateRuns.load(), 3u)
		<< "the Translate step's check, twice, and its intermediate built again once, for the four";
	EXPECT_EQ(counters.Translated, 3u);
	uint32 intermediates = 0u;
	uint32 outputs = 0u;
	uint32 checkErrors = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		intermediates += entry.Line.Contains(
			FString::Format("build: the stored intermediate of {} is not readable", ShipPath).View())
			? 1u
			: 0u;
		outputs +=
			entry.Line.Contains(FString::Format("build: the stored output of {} is not readable", ShipPath).View())
				? 1u
				: 0u;
		checkErrors += entry.Level == log::ELevel::Error && entry.Line.Contains("determinism check:") ? 1u : 0u;
	}
	EXPECT_EQ(intermediates, 1u) << "the intermediate repaired once";
	EXPECT_EQ(outputs, 1u) << "the main asset's output repaired once, for the reader";
	EXPECT_EQ(checkErrors, 0u) << "no check failed: a run requested again logs nothing";
}

// G2-2 (the cross-piece review): a Retry of a step fed by its record's Translate step plans that record's other failed steps
// anew - they may have failed on the one Translate step the Retry builds again (M9a decision 12). The ship's Translate
// fails (recorded), failing the main asset and a part; once its cause is gone the main asset is retried: the part is listed
// as changed (DrainChanged: the manager loads it again, NeedsRetry, RestartInPlace) and its next Ensure builds it over the
// rebuilt intermediate - Ready, like the main asset, with one more Translate run. Only the record's failed steps: not the
// retried one (its retrier loads it), not a part no Ensure asked for, and not another record's failed step, which keeps
// its Failed memo. (Seen failing at 41658316: the part answered its Failed memo until the registry or the builders moved,
// and DrainChanged listed nothing.)
TEST_F(BuildServiceTranslateTest, ARetryOfAStepFedByItsRecordsTranslateStepPlansTheRecordsOtherFailedStepsAnew)
{
	WriteContent("Блок/Блок.tlate", "fail\n");
	WriteMeta("Блок/Блок.tlate", "2c3d4e5f6a7b48c9a0e1f2a3b4c5d6e7");
	StartRegistry();
	const SAssetId64 other = IdOf("/Project/Блок/Блок.tlate");
	CBuildService& service = MakeService();
	GTranslateFails.store(true, std::memory_order_release);
	ASSERT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	ASSERT_EQ(service.EnsureNow(Parts[0], EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	GTranslateFails.store(false, std::memory_order_release);
	ASSERT_EQ(service.EnsureNow(other, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed)
		<< "its source asks to fail";
	ASSERT_EQ(GTranslateRuns.load(), 2u)
		<< "the premise: the ship's Translate failed once (recorded: the part failed on it too), and "
			"the other record's";
	service.DrainChanged([] (SAssetId64 /*Id*/) {});

	service.Retry(Ship);
	std::vector<SAssetId64> changed;
	service.DrainChanged([&changed] (SAssetId64 Id) { changed.push_back(Id); });
	EXPECT_EQ(changed, std::vector<SAssetId64> { Parts[0] })
		<< "the record's other failed step, listed for the manager";
	EXPECT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Ship).CStr();
	EXPECT_EQ(service.EnsureNow(Parts[0], EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Parts[0]).CStr();
	EXPECT_EQ(GTranslateRuns.load(), 3u) << "translated again for the Retry, once, for both";
	EXPECT_EQ(GMainBuilds.load(), 1u);
	EXPECT_EQ(GPartBuilds.load(), 1u);
	EXPECT_EQ(service.Ensure(other, EBuildPriority::Visible), EEnsureResult::Failed)
		<< "another record's failure stays";
	EXPECT_EQ(GTranslateRuns.load(), 3u) << "nothing of the other record built again";
}

// T4c (G2-9, the cross-piece review): the Running carry of a record's Translate-Retry state (ETranslateRetry). A Translate
// plan that took a Retry and was let go before it committed (a load released, the panel's Retry timed out) leaves the
// Retry with the record's next Translate plan. The ship's Translate step fails its own determinism check (its runs differ:
// the result is kept for the service, CheckedTranslates), then, after a source edit, fails (F1, recorded). The ship is
// retried; a part's check needs the Translate step and the Translate step's check: T2 is planned with the Retry, taking it
// (Running), and held; the Translate step's check answers its kept failure at once, and the part's check fails on it, which
// cancels T2 before it commits. The ship's next Ensure plans the Translate step again while the state is Running: that plan,
// T3, carries the Retry and builds past F1, so the ship is Ready. (Seen failing under M4b - a Translate plan carries the
// Retry only while it is Armed: T3 found F1 current and the ship settled Failed on it.)
TEST_F(BuildServiceTranslateTest, ATranslatePlannedAfterARetriedTranslateWasCancelledStillCarriesTheRetry)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}nondeterministic\n", ShipSource).View());
	StartRegistry();
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::Determinism, 30.0), EEnsureResult::Failed)
		<< "the premise: the Translate step's own check failed (BUILD002), kept for the service";
	ASSERT_EQ(service.GetCounters().DeterminismMismatches, 1u);
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}nondeterministic\n# saved again\n", ShipSource).View());
	Rescan({ ShipPath });
	GTranslateFails.store(true, std::memory_order_release);
	ASSERT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed)
		<< "F1 recorded";
	GTranslateFails.store(false, std::memory_order_release);
	const uint32 before = GTranslateRuns.load();
	service.Retry(Ship);

	{
		const SHoldTheTranslate hold;
		service.SetReadSourceHookForTest(&HoldTheTranslate);
		ASSERT_EQ(
			service.EnsureNow(Parts[0], EBuildPriority::Escalated, EBuildCheck::Determinism, 10.0),
			EEnsureResult::Failed)
			<< "the part's check, on the Translate step's kept check failure, while T2 is held";
		EXPECT_TRUE(Failure(service, Parts[0]).Contains("failed its determinism check"))
			<< Failure(service, Parts[0]).CStr();
	}
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	service.SetReadSourceHookForTest(nullptr);
	ASSERT_LE(GTranslateRuns.load(), before + 1u) << "T2, cancelled: it ran at most up to its hold";
	ASSERT_EQ(GMainRuns.load() + GPartRuns.load(), 0u)
		<< "each check failed on the Translate step's before its builder ran";

	EXPECT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Ship).CStr();
	EXPECT_EQ(GMainBuilds.load(), 1u) << "built over T3's intermediate";
	EXPECT_TRUE(HeaderTextOf(Ship).StartsWith("main\nintermediate\n")) << HeaderTextOf(Ship).CStr();
}


// ---------------- M9c (decisions 29 and 30): a record's Translate step alone, and the translate-ready hook ----------------


namespace
{
// What the translate-ready hook was told, in order.
struct SReadyEvents
{
	std::vector<std::pair<SAssetId64, EEnsureResult>> Events;

	void Listen (CBuildService& Service)
	{
		Service.SetTranslateReadyHook([this] (SAssetId64 Record, EEnsureResult Result)
		{
			Events.emplace_back(Record, Result);
		});
	}
};


// EnsureTranslate until it answers, 30 s at most.
EEnsureResult EnsureTranslateNow (CBuildService& Service, SAssetId64 Record)
{
	EEnsureResult result = Service.EnsureTranslate(Record, EBuildPriority::Background);
	(void)Service.PumpUntil([&]
	{
		return (result = Service.EnsureTranslate(Record, EBuildPriority::Background)) != EEnsureResult::Building;
	}, 30.0);
	return result;
}

#if FRT_WITH_DEV_TOOLS
// The tool the seam's "FakeTool" names, for a case's scope: the fake tool (CExternalTools::SetToolForTest), so a tool step
// finds the tool and its identity as every tool test's does (piece S keys such a step with it); the tools reset however the
// case ends, as every tool test's TearDown resets them.
struct SFakeToolSeam
{
	SFakeToolSeam () { CExternalTools::Get().SetToolForTest(&Tool); }
	~SFakeToolSeam () { CExternalTools::Get().ResetForTest(); }
	SFakeToolSeam (const SFakeToolSeam&) = delete;
	SFakeToolSeam& operator= (const SFakeToolSeam&) = delete;

	test::CFakeExternalTool Tool;
};
#endif
}


// EnsureTranslate builds the record's Translate step and nothing else: Building, then Ready, the importer translating once and
// no builder running; asked again it answers at once. The step's importer names a tool (the seam's "FakeTool"), so its commit
// tells the hook once, with Ready - and so does a warm service's, whose step finds its entry current on its worker (EnsureTranslate
// never takes the main thread's fast path, so the commit's work happens). Seen failing with EnsureTranslate answering Ready from
// the main thread's fast path (the warm service told the hook nothing).
TEST_F(BuildServiceTranslateTest, EnsureTranslateBuildsTheTranslateStepAloneAndATooledOneTellsTheHookOnce)
{
#if FRT_WITH_DEV_TOOLS
	Seam.reset();
	Seam.emplace(TranslatingImporterName, TranslateBuilderName, MakeSeamVersion(), "FakeTool");
	const SFakeToolSeam tool;
#endif
	StartRegistry();
	CBuildService& service = MakeService();
	SReadyEvents told;
	told.Listen(service);
	EXPECT_EQ(service.EnsureTranslate(Ship, EBuildPriority::Background), EEnsureResult::Building);
	EXPECT_EQ(EnsureTranslateNow(service, Ship), EEnsureResult::Ready);
	EXPECT_EQ(GTranslateRuns.load(), 1u);
	EXPECT_EQ(GMainRuns.load() + GPartRuns.load(), 0u) << "nothing else is built";
	EXPECT_EQ(service.GetCounters().Translated, 1u);
	EXPECT_EQ(service.GetCounters().Builds, 0u);
	ASSERT_EQ(told.Events.size(), 1u);
	EXPECT_EQ(told.Events[0].first, Ship);
	EXPECT_EQ(told.Events[0].second, EEnsureResult::Ready);
	EXPECT_EQ(service.EnsureTranslate(Ship, EBuildPriority::Background), EEnsureResult::Ready)
		<< "decided: answered at once";
	EXPECT_EQ(GTranslateRuns.load(), 1u);
	EXPECT_EQ(told.Events.size(), 1u);
	ASSERT_TRUE(EntryOf(TranslateBuilderName).has_value()) << "its BuildState entry, as any Translate run's";

	// A warm service: the step finds its entry current on its worker, translates nothing, and its commit tells the hook.
	EndServices();
	CBuildService& warm = MakeService();
	SReadyEvents warmTold;
	warmTold.Listen(warm);
	EXPECT_EQ(EnsureTranslateNow(warm, Ship), EEnsureResult::Ready);
	EXPECT_EQ(GTranslateRuns.load(), 0u) << "a state hit";
	EXPECT_EQ(GMainRuns.load() + GPartRuns.load(), 0u);
	ASSERT_EQ(warmTold.Events.size(), 1u);
	EXPECT_EQ(warmTold.Events[0].second, EEnsureResult::Ready);
}

// A Translate step that fails tells the hook Failed, and EnsureTranslate answers Failed; a record whose importer has no
// Translate step answers Failed at once, building nothing. Seen failing with the hook told Ready whatever the commit (the
// failed case read Ready).
TEST_F(BuildServiceTranslateTest, AFailedTooledTranslateTellsTheHookFailed)
{
#if FRT_WITH_DEV_TOOLS
	Seam.reset();
	Seam.emplace(TranslatingImporterName, TranslateBuilderName, MakeSeamVersion(), "FakeTool");
	const SFakeToolSeam tool;
#endif
	StartRegistry();
	CBuildService& service = MakeService();
	SReadyEvents told;
	told.Listen(service);
	GTranslateFails.store(true, std::memory_order_release);
	EXPECT_EQ(EnsureTranslateNow(service, Ship), EEnsureResult::Failed);
	EXPECT_EQ(GTranslateRuns.load(), 1u);
	ASSERT_EQ(told.Events.size(), 1u);
	EXPECT_EQ(told.Events[0].first, Ship);
	EXPECT_EQ(told.Events[0].second, EEnsureResult::Failed);

	EXPECT_EQ(
		service.EnsureTranslate(IdOf("/Project/Цілі/Ціль.notl"), EBuildPriority::Background), EEnsureResult::Failed)
		<< "its importer has no Translate step";
	EXPECT_EQ(GTranslateRuns.load(), 1u);
	EXPECT_EQ(GMainRuns.load() + GPartRuns.load(), 0u);
	EXPECT_EQ(told.Events.size(), 1u);
}

// The hook hears only of a Translate step whose importer names an external tool: the plain seam's importer (no tool) is
// never told of, whether its Translate step is ensured alone or built as its steps' need. Seen failing with the hook told of
// every Translate commit.
TEST_F(BuildServiceTranslateTest, AnUntooledTranslateNeverTellsTheHook)
{
	StartRegistry();
	CBuildService& service = MakeService();
	SReadyEvents told;
	told.Listen(service);
	EXPECT_EQ(EnsureTranslateNow(service, Ship), EEnsureResult::Ready);
	EXPECT_EQ(GTranslateRuns.load(), 1u);
	EndServices();
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}# edited\n", ShipSource).View());
	Rescan({ ShipPath });
	CBuildService& again = MakeService();
	told.Listen(again);
	BuildAll(again);
	EXPECT_EQ(GTranslateRuns.load(), 1u) << "translated again for the edit, as its steps' need";
	EXPECT_TRUE(told.Events.empty());
}

// Quiesce cancels an EnsureTranslate request still queued, as it cancels every queued step, and lets the running one finish
// and commit: with one step on the workers at a time, the ship's Translate runs (held) and the boat's waits in the queue;
// Quiesce, entered meanwhile, returns with the ship translated and the boat never, and EnsureTranslate answers Failed after
// it. Seen failing with Quiesce's cancels leaving EnsureTranslate's requests out (the boat translated while Quiesce waited for
// the running step).
TEST_F(BuildServiceTranslateTest, QuiesceCancelsAQueuedEnsureTranslateAndLetsTheRunningOneFinish)
{
	WriteContent("Моделі/Човен.tlate", "part boat\n");   // its own bytes: its Translate is no DDC hit of the ship's
	WriteMeta("Моделі/Човен.tlate", "2c3d4e5f6a7b48c9d0e1f2a3b4c5d6e7");
	StartRegistry();
	const SAssetId64 boat = IdOf("/Project/Моделі/Човен.tlate");
	CBuildService& service = MakeService(true, nullptr, 0.0f, 1u);
	const SHoldTheTranslate hold;
	service.SetReadSourceHookForTest(&HoldTheTranslate);
	ASSERT_EQ(service.EnsureTranslate(Ship, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "the ship's Translate "
			"runs and waits";
	ASSERT_EQ(service.EnsureTranslate(boat, EBuildPriority::Visible), EEnsureResult::Building);
	(void)service.PumpUntil([] { return false; }, 0.2);
	ASSERT_EQ(GTranslateRuns.load(), 1u)
		<< "the premise: the boat's Translate waits in the queue (one step on the workers)";

	std::thread release([]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		GTranslateRelease.store(true, std::memory_order_release);
	});
	service.Quiesce();
	release.join();
	EXPECT_EQ(GTranslateRuns.load(), 1u) << "the boat's queued Translate was cancelled, never run";
	EXPECT_EQ(service.EnsureTranslate(boat, EBuildPriority::Visible), EEnsureResult::Failed)
		<< "nothing starts after Quiesce";
	EXPECT_TRUE(EntryOf(TranslateBuilderName).has_value()) << "the ship's running Translate committed its entry";
}

// EnsureTranslate decides as of the oldest plan its run rests on: a request that joined the Translate step a part's need
// started before the source was saved (planned at the older revision) asks again at the next call, which translates the saved
// source, instead of answering Ready over an intermediate of the earlier bytes. Seen failing with the answer kept at the
// revision of EnsureTranslate's own plan (Ready at once, translated once).
TEST_F(BuildServiceTranslateTest, AnEnsureTranslateThatJoinedATranslateOfTheEarlierSourceAsksAgain)
{
	StartRegistry();
	CBuildService& service = MakeService();
	{
		const SHoldTheTranslate hold;
		service.SetReadSourceHookForTest(&HoldTheTranslate);
		ASSERT_EQ(service.Ensure(Parts[0], EBuildPriority::Visible), EEnsureResult::Building);
		ASSERT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0))
			<< "the Translate "
				"read the first source and waits";
		WriteContent(
			"Моделі/Корабель.tlate", "part alpha, saved mid-translate\nbin Корабель дані.tdat\ntexture Зонд.png\n");
		Rescan({ ShipPath });
		ASSERT_EQ(service.EnsureTranslate(Ship, EBuildPriority::Visible), EEnsureResult::Building)
			<< "it joins the running Translate";
		GTranslateRelease.store(true, std::memory_order_release);
		ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	}
	service.SetReadSourceHookForTest(&CountSourceRead);
	ASSERT_EQ(GTranslateRuns.load(), 1u) << "the premise: one Translate, of the first source";
	EXPECT_EQ(service.EnsureTranslate(Ship, EBuildPriority::Visible), EEnsureResult::Building)
		<< "asked again: its run rests on "
			"the plan before the save";
	EXPECT_EQ(EnsureTranslateNow(service, Ship), EEnsureResult::Ready);
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "the saved source translated, once";
}

// A Retry of the record asks again a failure EnsureTranslate settled on: its Translate builds again at the next call (the
// recorded failure answers nothing past the Retry). Seen failing with Retry leaving EnsureTranslate's answer as it was
// (Failed at once, translated once).
TEST_F(BuildServiceTranslateTest, ARetryAsksAgainAFailureEnsureTranslateSettledOn)
{
	StartRegistry();
	CBuildService& service = MakeService();
	GTranslateFails.store(true, std::memory_order_release);
	ASSERT_EQ(EnsureTranslateNow(service, Ship), EEnsureResult::Failed);
	GTranslateFails.store(false, std::memory_order_release);
	ASSERT_EQ(service.EnsureTranslate(Ship, EBuildPriority::Background), EEnsureResult::Failed)
		<< "the premise: settled";
	ASSERT_EQ(GTranslateRuns.load(), 1u);
	service.Retry(Ship);
	EXPECT_EQ(EnsureTranslateNow(service, Ship), EEnsureResult::Ready);
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "translated again for the Retry, once";
}

// A record whose labels wait for its tool's export (LabelsPending, no sub-entries: M9c decision 30) has no plan of its own, so
// its Retry is its Translate step's: the step that ran and failed runs again (a recorded failure, a crash refusal and
// EnsureTranslate's settled answer asked anew). The fake tool fails every export (SetOutcome; before piece S, RunTool's stub
// failed it with BUILD001). Seen failing with Retry returning before the record's Translate step (nothing ran again, the hook
// told once).
TEST_F(BuildServiceTranslateTest, ARetryOfALabelsPendingRecordRetriesItsTranslateStep)
{
#if FRT_WITH_DEV_TOOLS
	static const reflect::SRegisterContext context = MakeRegisterContext();
	static test::CFakeToolImporter importer;
	importer.SetLabelsPending(true);
	ASSERT_TRUE(RegisterGameImporter(importer, context));
	struct SUnregister
	{
		~SUnregister ()
		{
			importer.SetLabelsPending(false);
			(void)UnregisterGameImporter(importer);
		}
	} unregister;
	Seam.reset();
	Seam.emplace(test::FakeToolImporterName, test::FakeToolTranslateBuilderName, MakeSeamVersion(), "FakeTool");
	SFakeToolSeam tool;
	tool.Tool.SetOutcome(test::EFakeToolOutcome::Failed);
	WriteContent("Моделі/Шлюп.faketool", "a sloop");
	WriteMeta("Моделі/Шлюп.faketool", "3d4e5f6a7b8c49d0e1f2a3b4c5d6e7f8");
	StartRegistry();
	const SAssetId64 sloop = IdOf("/Project/Моделі/Шлюп.faketool");
	const std::optional<SRecordId> record = Registry->Live().Find(sloop);
	SAssetData data;
	ASSERT_TRUE(record && Registry->Live().GetRecord(*record, data));
	ASSERT_TRUE(HasAnyFlags(data.Flags, ERecordFlags::LabelsPending)) << "the premise: its labels wait";
	CBuildService& service = MakeService();
	SReadyEvents told;
	told.Listen(service);
	ASSERT_EQ(EnsureTranslateNow(service, sloop), EEnsureResult::Failed);
	ASSERT_EQ(told.Events.size(), 1u);
	ASSERT_EQ(service.GetCounters().Translated, 1u);
	ASSERT_EQ(service.EnsureTranslate(sloop, EBuildPriority::Background), EEnsureResult::Failed)
		<< "the premise: settled";

	service.Retry(sloop);
	EXPECT_EQ(EnsureTranslateNow(service, sloop), EEnsureResult::Failed);
	EXPECT_EQ(service.GetCounters().Translated, 2u) << "its Translate step ran again for the Retry";
	EXPECT_EQ(told.Events.size(), 2u);
#endif
}


// ---------------- M9c (decisions 30 and 37): the plan rules of a tool importer's records, in the build service ----------------


namespace
{
// The ship's record as a tool importer's Analyze leaves it (constructed, as no importer of this build produces it yet: pieces R
// and M): ImportStatus and Flags as given, its two parts while bWithParts (the labels the registry holds).
SRegistryDelta MakeShipRecord (EImportStatus Status, ERecordFlags Flags, bool bWithParts)
{
	SRecordUpsert record;
	record.FileMountPath = FString(ShipPath);
	record.Guid = SGuid::Parse(ShipGuid).value_or(SGuid {});
	record.Type = GetReflectedTypeOf(EAssetTypeIndex::Raw);
	record.Importer = FString(TranslatingImporterName);
	record.ImportStatus = Status;
	record.Flags = Flags;
	if (bWithParts)
	{
		for (const FStringLiteral label : PartLabels)
		{
			record.SubEntries.push_back(SSubEntryDecl {
				FString(label), MakeSubId(label), GetReflectedTypeOf(EAssetTypeIndex::Raw), ERecordFlags::None, {}
			});
		}
	}
	SRegistryDelta delta;
	delta.RecordUpserts.push_back(std::move(record));
	return delta;
}

// The order the record's Translate steps ran in (their records' GUIDs), each held in the turn it came (HoldTheTranslatesInTurn).
std::mutex GTranslateOrderMutex;
std::vector<FString> GTranslateOrder;

void LogAndHoldTheTranslatesInTurn (const SBuildStepId& Step)
{
	if (Step.Builder == FStringView(TranslateBuilderName))
	{
		const std::lock_guard lock(GTranslateOrderMutex);
		GTranslateOrder.push_back(Step.Asset);
	}
	HoldTheTranslatesInTurn(Step);
}
}


// Decision 37: an ImporterUnavailable record of an importer that runs an external tool (its tool missing on this machine) has no
// build for its main asset or any sub-asset the registry holds: each Ensure answers Failed with IMP010's text, and nothing is
// built or translated. Seen failing with MakePlan's failure text not the plan function's (no IMP010 in it).
TEST_F(BuildServiceTranslateTest, AnImporterUnavailableRecordsAssetsFailWithImp010AndBuildNothing)
{
#if FRT_WITH_DEV_TOOLS
	Seam.reset();
	Seam.emplace(TranslatingImporterName, TranslateBuilderName, MakeSeamVersion(), "FakeTool");
	SFakeToolSeam tool;
	tool.Tool.SetMissing();
	StartRegistry();
	SAssetRegistryTestAccess::Commit(
		*Registry, MakeShipRecord(EImportStatus::ImporterUnavailable, ERecordFlags::None, true));
	CBuildService& service = MakeService();
	for (const SAssetId64 id : Steps())
	{
		EXPECT_EQ(service.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 10.0), EEnsureResult::Failed);
		const FString why = Failure(service, id);
		EXPECT_TRUE(why.Contains("IMP010: FakeTool not found")) << why.CStr();
	}
	EXPECT_EQ(service.GetCounters().Builds, 0u);
	EXPECT_EQ(service.GetCounters().Translated, 0u);
	EXPECT_EQ(GTranslateRuns.load(), 0u);
	EXPECT_FALSE(service.HasBuild(Ship));
#endif
}

// Decision 30: a LabelsPending record without labels plans nothing yet - Ensure answers Building - and asks for its Translate
// step at the request's priority, so a blocking load raises the export the hosts asked for in the background: with one step on
// the workers (the boat's Translate held), the ship's Translate asked for at Background and the raft's at Visible, the ship's
// Escalated Ensure brings its Translate before the raft's. Once its Translate succeeded the record still waits (its labels come
// with its re-analysis). Seen failing with MakePlan asking for nothing (the ship's Translate never ran: only the boat's and the
// raft's).
TEST_F(BuildServiceTranslateTest, ALabelsPendingRecordWaitsAndEscalatesItsTranslateStepToTheRequestsPriority)
{
#if FRT_WITH_DEV_TOOLS
	Seam.reset();
	Seam.emplace(TranslatingImporterName, TranslateBuilderName, MakeSeamVersion(), "FakeTool");
	const SFakeToolSeam tool;
	WriteContent("Моделі/Човен.tlate", "part boat\n");
	WriteMeta("Моделі/Човен.tlate", "2c3d4e5f6a7b48c9d0e1f2a3b4c5d6e7");
	WriteContent("Моделі/Пліт.tlate", "part raft\n");
	WriteMeta("Моделі/Пліт.tlate", "5e6f7a8b9c0d41e2f3a4b5c6d7e8f9a0");
	StartRegistry();
	const SAssetId64 boat = IdOf("/Project/Моделі/Човен.tlate");
	const SAssetId64 raft = IdOf("/Project/Моделі/Пліт.tlate");
	// A first import: a pending result over a record that has parts keeps them (decision 30, R's keep-labels rule), so the ship
	// loses its parts first.
	SAssetRegistryTestAccess::Commit(*Registry, MakeShipRecord(EImportStatus::Analyzed, ERecordFlags::None, false));
	SAssetRegistryTestAccess::Commit(
		*Registry, MakeShipRecord(EImportStatus::Analyzed, ERecordFlags::LabelsPending, false));
	{
		const std::lock_guard lock(GTranslateOrderMutex);
		GTranslateOrder.clear();
	}
	CBuildService& service = MakeService(true, nullptr, 0.0f, 1u);
	const SHoldTheTranslate hold;
	service.SetReadSourceHookForTest(&LogAndHoldTheTranslatesInTurn);
	ASSERT_EQ(service.EnsureTranslate(boat, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) == 1u; }, 10.0))
		<< "the boat's Translate runs";
	ASSERT_EQ(service.EnsureTranslate(raft, EBuildPriority::Visible), EEnsureResult::Building);
	EXPECT_EQ(service.Ensure(Ship, EBuildPriority::Background), EEnsureResult::Building) << "its labels are pending";
	EXPECT_EQ(service.Ensure(Ship, EBuildPriority::Escalated), EEnsureResult::Building);
	for (uint32 turn = 1u; turn <= 3u; ++turn)
	{
		GTranslateTurns.store(turn, std::memory_order_release);
		ASSERT_TRUE(service.PumpUntil(
			[turn] { return GTranslateHeld.load(std::memory_order_acquire) > turn || GTranslateRuns.load() >= 3u; },
			10.0))
			<< "turn " << turn;
	}
	GTranslateRelease.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	std::vector<FString> order;
	{
		const std::lock_guard lock(GTranslateOrderMutex);
		order = GTranslateOrder;
	}
	ASSERT_EQ(order.size(), 3u);
	EXPECT_EQ(order[1], SGuid::Parse(ShipGuid).value_or(SGuid {}).ToString())
		<< "the ship's Translate, escalated, before the raft's";
	EXPECT_EQ(service.EnsureTranslate(Ship, EBuildPriority::Background), EEnsureResult::Ready);
	EXPECT_EQ(service.Ensure(Ship, EBuildPriority::Visible), EEnsureResult::Building) << "it waits for its re-analysis";
	EXPECT_EQ(GMainRuns.load(), 0u);
#endif
}

// Decision 30: once the LabelsPending record's Translate step failed for its current revision, its Ensure answers Failed with
// that failure (an IMP012 or a crash is the model's message) instead of waiting. Seen failing with the plan waiting on (Building
// after the Translate's failure: EnsureNow timed out).
TEST_F(BuildServiceTranslateTest, ALabelsPendingRecordWhoseTranslateFailedFailsWithItsMessage)
{
#if FRT_WITH_DEV_TOOLS
	Seam.reset();
	Seam.emplace(TranslatingImporterName, TranslateBuilderName, MakeSeamVersion(), "FakeTool");
	const SFakeToolSeam tool;
	StartRegistry();
	// A first import: a pending result over a record that has parts keeps them (decision 30, R's keep-labels rule), so the ship
	// loses its parts first.
	SAssetRegistryTestAccess::Commit(*Registry, MakeShipRecord(EImportStatus::Analyzed, ERecordFlags::None, false));
	SAssetRegistryTestAccess::Commit(
		*Registry, MakeShipRecord(EImportStatus::Analyzed, ERecordFlags::LabelsPending, false));
	CBuildService& service = MakeService();
	GTranslateFails.store(true, std::memory_order_release);
	ASSERT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 10.0), EEnsureResult::Failed);
	const FString why = Failure(service, Ship);
	EXPECT_TRUE(why.Contains("its labels waited for its Translate step, which failed")) << why.CStr();
	EXPECT_TRUE(why.Contains("Test.TranslatingImporter: asked to fail (GTranslateFails)")) << why.CStr();
	EXPECT_EQ(GTranslateRuns.load(), 1u);
	EXPECT_EQ(GMainRuns.load(), 0u);
#endif
}

// Decision 30 with a Retry: once an Ensure of the LabelsPending record settled on its Translate's failure, a Retry of the record
// asks again - the next Ensure plans anew (Building, not the failure it settled on) and its Translate step runs again. Seen
// failing with the Retry leaving the asset's settled failure (the next Ensure answered Failed, and nothing ran again).
TEST_F(BuildServiceTranslateTest, ARetryOfALabelsPendingRecordWhoseEnsureFailedAsksItsTranslateAgain)
{
#if FRT_WITH_DEV_TOOLS
	Seam.reset();
	Seam.emplace(TranslatingImporterName, TranslateBuilderName, MakeSeamVersion(), "FakeTool");
	const SFakeToolSeam tool;
	StartRegistry();
	// A first import: a pending result over a record that has parts keeps them (decision 30, R's keep-labels rule), so the ship
	// loses its parts first.
	SAssetRegistryTestAccess::Commit(*Registry, MakeShipRecord(EImportStatus::Analyzed, ERecordFlags::None, false));
	SAssetRegistryTestAccess::Commit(
		*Registry, MakeShipRecord(EImportStatus::Analyzed, ERecordFlags::LabelsPending, false));
	CBuildService& service = MakeService();
	GTranslateFails.store(true, std::memory_order_release);
	ASSERT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 10.0), EEnsureResult::Failed);
	GTranslateFails.store(false, std::memory_order_release);
	ASSERT_EQ(service.Ensure(Ship, EBuildPriority::Escalated), EEnsureResult::Failed) << "the premise: settled";
	ASSERT_EQ(GTranslateRuns.load(), 1u);

	service.Retry(Ship);
	EXPECT_EQ(service.Ensure(Ship, EBuildPriority::Escalated), EEnsureResult::Building)
		<< "the Retry left the settled failure";
	EXPECT_TRUE(service.PumpUntil([] { return GTranslateRuns.load() == 2u; }, 10.0))
		<< "its Translate step did not run again";
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
	EXPECT_EQ(service.EnsureTranslate(Ship, EBuildPriority::Background), EEnsureResult::Ready);
	EXPECT_EQ(GMainRuns.load(), 0u);
#endif
}

// S0's routed request 4 (S0-8): a LabelsPending record's plan made from the resolver's "A:" branch - another step needs its main
// asset (the reader's GetUpstream) - asks for its Translate step inside the scheduler's resolve, where EnsureTranslate calls
// nothing of the scheduler: the call is deferred, and made at the next commit point outside the resolve, which translates the
// ship once (the hook told Ready). The reader's need has no step meanwhile and fails, as a need no plan answers does. Seen failing
// with the "A:" branch's MakePlan asking for nothing (no Translate ran).
TEST_F(BuildServiceTranslateTest, ALabelsPendingRecordPlannedAsANeedDefersItsEnsureTranslateToTheNextCommitPoint)
{
#if FRT_WITH_DEV_TOOLS
	Seam.reset();
	Seam.emplace(TranslatingImporterName, TranslateBuilderName, MakeSeamVersion(), "FakeTool");
	const SFakeToolSeam tool;
	WriteContent("Читачі/Читач.tupl", FString::Format("upstream {}\n", ShipGuid).View());
	WriteMeta("Читачі/Читач.tupl", "3d4e5f6a7b8c49d0a1b2c3d4e5f6a7b8");
	StartRegistry();
	const SAssetId64 reader = IdOf("/Project/Читачі/Читач.tupl");
	// A first import: a pending result over a record that has parts keeps them (decision 30, R's keep-labels rule), so the ship
	// loses its parts first.
	SAssetRegistryTestAccess::Commit(*Registry, MakeShipRecord(EImportStatus::Analyzed, ERecordFlags::None, false));
	SAssetRegistryTestAccess::Commit(
		*Registry, MakeShipRecord(EImportStatus::Analyzed, ERecordFlags::LabelsPending, false));
	CBuildService& service = MakeService();
	SReadyEvents told;
	told.Listen(service);
	EXPECT_EQ(service.EnsureNow(reader, EBuildPriority::Escalated, EBuildCheck::None, 10.0), EEnsureResult::Failed);
	EXPECT_TRUE(Failure(service, reader).Contains(FString::Format("needs 'A:{:016x}'", Ship.Value).View()))
		<< Failure(service, reader).CStr();
	ASSERT_TRUE(service.PumpUntil([] { return GTranslateRuns.load() == 1u; }, 10.0))
		<< "the deferred EnsureTranslate was never made";
	EXPECT_EQ(EnsureTranslateNow(service, Ship), EEnsureResult::Ready);
	EXPECT_EQ(GTranslateRuns.load(), 1u) << "made once";
	ASSERT_EQ(told.Events.size(), 1u);
	EXPECT_EQ(told.Events[0].first, Ship);
	EXPECT_EQ(told.Events[0].second, EEnsureResult::Ready);
#endif
}

#if FRT_WITH_DEV_TOOLS

// ---------------- Rebuilds and the problem list ----------------

// Decision 19 for a step fed by its record's Translate step: a rebuild of the record's main asset runs the Translate step and
// the main step once each, nothing of its parts, and the time is that of both.
// Fails when: the asset's step alone is built again (no translation), or the stored intermediate feeds a comparison of itself.
TEST_F(BuildServiceTranslateTest, ARebuildRunsTheTranslateStepAndTheAssetsOwnOnce)
{
	StartRegistry();
	BuildCold();
	CBuildService& service = MakeService();
	BuildAll(service);
	ASSERT_EQ(GTranslateRuns.load(), 0u);
	constexpr uint32 delayMs = 150u;
	GTranslateDelayMs.store(delayMs);
	const uint64 ticket = service.Rebuild(Ship);
	ASSERT_NE(ticket, 0u);
	ASSERT_TRUE(service.PumpUntil([&] { return service.GetRebuildResult(ticket).bDone; }, 30.0));
	const RebuildResult_D result = service.GetRebuildResult(ticket);
	EXPECT_TRUE(result.bIdentical);
	EXPECT_TRUE(result.Problems.empty());
	EXPECT_GE(result.Milliseconds, delayMs - 20u);
	EXPECT_EQ(GTranslateRuns.load(), 1u);
	EXPECT_EQ(GMainBuilds.load(), 1u);
	EXPECT_EQ(GPartRuns.load(), 0u);
	EXPECT_EQ(service.GetCounters().StateAppends, 0u);
	EXPECT_EQ(Ddc.GetCounters().RecordWrites, 0u);
	service.DrainChanged([] (SAssetId64) { ADD_FAILURE() << "nothing changed for the manager"; });
}

// ... and a Translate step that gives other bytes is BUILD002, once; what it wrote takes the old intermediate's place for the
// main step of the rebuild and for every part at its next Ensure.
// Fails when: the parts keep serving what the old intermediate gave, or the main step compares over another intermediate.
TEST_F(BuildServiceTranslateTest, ARebuildThatTranslatesOtherwiseFeedsEveryStepOfTheRecord)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}nondeterministic\n", ShipSource).View());
	StartRegistry();
	CBuildService& service = MakeService();
	BuildAll(service);
	std::vector<std::vector<uint8>> stored;
	for (const SAssetId64 id : Steps())
	{
		stored.push_back(HeaderOf(id));
	}
	const uint64 ticket = service.Rebuild(Ship);
	ASSERT_TRUE(service.PumpUntil([&] { return service.GetRebuildResult(ticket).bDone; }, 30.0));
	const RebuildResult_D result = service.GetRebuildResult(ticket);
	EXPECT_FALSE(result.bIdentical);
	ASSERT_EQ(result.Problems.size(), 1u);
	EXPECT_EQ(result.Problems[0].Code, kBuild002);
	EXPECT_EQ(
		result.Problems[0].Message,
		FString("a second build of the same inputs gave other bytes, which are stored now: the "
			"Test.TranslatingImporter importer is not deterministic"));
	std::set<SAssetId64> changed;
	service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
	EXPECT_EQ(changed, std::set<SAssetId64>({ Ship, Parts[0], Parts[1] }));
	BuildAll(service);
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "the first build's and the rebuild's";
	for (size_t i = 0u; i < stored.size(); ++i)
	{
		EXPECT_NE(HeaderOf(Steps()[i]), stored[i]) << i;
	}
}

// Decision 19: a Rebuild that Quiesce finds between its two steps ends as cancelled, and starts no other step.
// Fails when: the asset's own step is requested after Quiesce, which waits for it or loses it.
TEST_F(BuildServiceTranslateTest, ARebuildThatQuiesceFindsInItsTranslateStepIsCancelled)
{
	StartRegistry();
	CBuildService& service = MakeService();
	BuildAll(service);
	const uint32 mainRuns = GMainRuns.load();
	const SHoldTheTranslate hold;
	service.SetReadSourceHookForTest(&HoldTheTranslate);
	const uint64 ticket = service.Rebuild(Ship);
	EXPECT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0));
	std::thread release([]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		GTranslateRelease.store(true, std::memory_order_release);
	});
	service.Quiesce();
	release.join();
	const RebuildResult_D result = service.GetRebuildResult(ticket);
	EXPECT_TRUE(result.bDone);
	EXPECT_FALSE(result.bIdentical);
	ASSERT_EQ(result.Problems.size(), 1u);
	EXPECT_EQ(result.Problems[0].Message, FString("cancelled"));
	EXPECT_EQ(GMainRuns.load(), mainRuns);
}

// A model is rebuilt with its parts at once: one import serves them all, as it does when they are loaded, and its time is told
// once. A rebuild that is asked for when it is over runs it anew: whoever presses the button wants it made again.
// Fails when: each ticket runs an import of its own, or each tells of its time; or a finished import answers a new ticket.
TEST_F(BuildServiceTranslateTest, RebuildsOfOneRecordAtOnceShareItsTranslateStep)
{
	StartRegistry();
	BuildCold();
	CBuildService& service = MakeService();
	BuildAll(service);
	ASSERT_EQ(GTranslateRuns.load(), 0u);
	constexpr uint32 delayMs = 300u;
	GTranslateDelayMs.store(delayMs);
	std::vector<uint64> tickets;
	for (const SAssetId64 id : Steps())
	{
		tickets.push_back(service.Rebuild(id));
	}
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	uint32 milliseconds = 0u;
	for (const uint64 ticket : tickets)
	{
		const RebuildResult_D result = service.GetRebuildResult(ticket);
		EXPECT_TRUE(result.bDone);
		EXPECT_TRUE(result.bIdentical);
		EXPECT_TRUE(result.Problems.empty());
		milliseconds += result.Milliseconds;
	}
	EXPECT_EQ(GTranslateRuns.load(), 1u);
	EXPECT_GE(milliseconds, delayMs - 20u);
	EXPECT_LT(milliseconds, 2u * delayMs);
	EXPECT_EQ(GMainBuilds.load(), 1u);
	EXPECT_EQ(GPartBuilds.load(), 2u);
	EXPECT_EQ(Ddc.GetCounters().RecordWrites, 0u);

	const uint64 later = service.Rebuild(Parts[0]);
	ASSERT_TRUE(service.PumpUntil([&] { return service.GetRebuildResult(later).bDone; }, 30.0));
	EXPECT_TRUE(service.GetRebuildResult(later).bIdentical);
	EXPECT_EQ(GTranslateRuns.load(), 2u);
}

// ... with what came of it: other bytes, or the reason why there are none, is told to each of them.
// Fails when: a ticket that shares the import takes it for one that gave the same bytes, or builds on after its failure.
TEST_F(BuildServiceTranslateTest, WhatTheSharedTranslateStepEndedWithIsToldToEachRebuild)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}nondeterministic\n", ShipSource).View());
	StartRegistry();
	CBuildService& service = MakeService();
	BuildAll(service);
	std::vector<std::vector<uint8>> stored;
	for (const SAssetId64 id : Steps())
	{
		stored.push_back(HeaderOf(id));
	}
	const auto rebuildAll = [&]
	{
		std::vector<RebuildResult_D> results;
		std::vector<uint64> tickets;
		for (const SAssetId64 id : Steps())
		{
			tickets.push_back(service.Rebuild(id));
		}
		EXPECT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
		for (const uint64 ticket : tickets)
		{
			results.push_back(service.GetRebuildResult(ticket));
		}
		return results;
	};
	for (const RebuildResult_D& result : rebuildAll())
	{
		EXPECT_TRUE(result.bDone);
		EXPECT_FALSE(result.bIdentical);
		ASSERT_EQ(result.Problems.size(), 1u);
		EXPECT_EQ(result.Problems[0].Code, kBuild002);
	}
	EXPECT_EQ(GTranslateRuns.load(), 2u) << "the first build's and the rebuilds'";
	BuildAll(service);
	for (size_t i = 0u; i < stored.size(); ++i)
	{
		EXPECT_NE(HeaderOf(Steps()[i]), stored[i]) << i;
	}

	WriteContent("Моделі/Корабель.tlate", FString::Format("{}fail\n", ShipSource).View());
	Rescan({ ShipPath });
	const uint32 built = GMainRuns.load() + GPartRuns.load();
	for (const RebuildResult_D& result : rebuildAll())
	{
		EXPECT_TRUE(result.bDone);
		EXPECT_FALSE(result.bIdentical);
		ASSERT_EQ(result.Problems.size(), 1u);
		EXPECT_EQ(result.Problems[0].Message, FString("Test.TranslatingImporter: the source asks to fail"));
	}
	EXPECT_EQ(GTranslateRuns.load(), 3u);
	EXPECT_EQ(GMainRuns.load() + GPartRuns.load(), built);
}

// The registry moves while an import runs, and by the import itself: the file is analyzed again after each export of a tool.
// What the import does not read is no reason to run it once more.
// Fails when: a ticket shares the import only at the registry revision that the import was planned at.
TEST_F(BuildServiceTranslateTest, ARebuildSharesTheTranslateStepWhenOnlyOtherThingsChangedMeanwhile)
{
	Seam.reset();
	Seam.emplace(TranslatingImporterName, TranslateBuilderName, MakeSeamVersion(), "FakeTool");
	const SFakeToolSeam tool;
	StartRegistry();
	CBuildService& service = MakeService();
	BuildAll(service);
	ASSERT_TRUE(Settle());
	service.SetTranslateReadyHook([this] (SAssetId64, EEnsureResult) { (void)Registry->RequestAnalyze(ShipPath); });
	const uint64 first = service.Rebuild(Ship);
	ASSERT_TRUE(service.PumpUntil([&] { return service.GetRebuildResult(first).bDone; }, 30.0));
	const uint32 runs = GTranslateRuns.load();

	const SHoldTheTranslate hold;
	service.SetReadSourceHookForTest(&HoldTheTranslate);
	std::vector<uint64> tickets { service.Rebuild(Ship) };
	EXPECT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0));
	uint64 revision = Registry->GetRevision();
	ASSERT_TRUE(Settle());
	EXPECT_GT(Registry->GetRevision(), revision) << "the premise: the analysis after the first export is a commit";
	tickets.push_back(service.Rebuild(Parts[0]));
	revision = Registry->GetRevision();
	WriteContent("Цілі/Інше.notl", "of no concern to the ship");
	Rescan({ "/Project/Цілі/Інше.notl" });
	EXPECT_GT(Registry->GetRevision(), revision);
	tickets.push_back(service.Rebuild(Parts[1]));
	GTranslateRelease.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	for (const uint64 ticket : tickets)
	{
		const RebuildResult_D result = service.GetRebuildResult(ticket);
		EXPECT_TRUE(result.bDone);
		EXPECT_TRUE(result.bIdentical);
		EXPECT_TRUE(result.Problems.empty());
	}
	EXPECT_EQ(GTranslateRuns.load(), runs + 1u);
}

// An import that began before something it reads was changed is none of what the next ticket is about: neither when its source
// or a file beside it was saved, nor when a path that it asked for leads elsewhere, be it back to where the last build found it.
// Fails when: every ticket of the record joins the import that runs, or one does because the last build's inputs are back.
TEST_F(BuildServiceTranslateTest, ARebuildOfWhatWasChangedMeanwhileRunsATranslateStepOfItsOwn)
{
	StartRegistry();
	enum class Change_E : uint8
	{
		Source,
		FileBeside,
		PathGoneAgain
	};
	for (const Change_E change : { Change_E::Source, Change_E::FileBeside, Change_E::PathGoneAgain })
	{
		SCOPED_TRACE(static_cast<uint32>(change));
		CBuildService& service = MakeService();
		BuildAll(service);
		if (change == Change_E::PathGoneAgain)
		{
			WriteContent("Моделі/Зонд.png", "not a PNG: a record all the same");
			Rescan({ ProbePath });
		}
		{
			const SHoldTheTranslate hold;
			service.SetReadSourceHookForTest(&HoldTheTranslate);
			const uint64 before = service.Rebuild(Ship);
			EXPECT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0));
			if (change == Change_E::Source)
			{
				WriteContent("Моделі/Корабель.tlate", FString::Format("{}# saved\n", ShipSource).View());
				Rescan({ ShipPath });
			}
			else if (change == Change_E::FileBeside)
			{
				WriteContent("Моделі/Корабель дані.tdat", "ship data, version 2");
				Rescan({ DataPath });
			}
			else
			{
				std::error_code ec;
				ASSERT_TRUE(std::filesystem::remove(ContentPath("Моделі/Зонд.png"), ec)) << ec.message();
				Rescan({ ProbePath });
				ASSERT_FALSE(Registry->Live().FindByPath(ProbePath).has_value());
			}
			const uint64 after = service.Rebuild(Ship);
			EXPECT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 1u; }, 5.0))
				<< "it runs beside the first, which is held for 10 s";
			GTranslateRelease.store(true, std::memory_order_release);
			ASSERT_TRUE(service.PumpUntil(
				[&] { return service.GetRebuildResult(before).bDone && service.GetRebuildResult(after).bDone; }, 30.0));
			EXPECT_TRUE(change == Change_E::PathGoneAgain || service.GetRebuildResult(after).Problems.empty());
		}
		BuildAll(service);
		EndServices();
	}
}

// Quiesce ends the tickets that wait for an import with the one whose import it is, whether that has begun or not.
// Fails when: one that only waits is left open, or starts the asset's own step.
TEST_F(BuildServiceTranslateTest, RebuildsThatShareATranslateStepAllEndWithQuiesce)
{
	StartRegistry();
	for (const bool bBegun : { true, false })
	{
		CBuildService& service = MakeService();
		BuildAll(service);
		const uint32 runs = GMainRuns.load() + GPartRuns.load();
		std::optional<test::CBusyWorkers> busy;
		const SHoldTheTranslate hold;
		service.SetReadSourceHookForTest(&HoldTheTranslate);
		if (!bBegun)
		{
			ASSERT_TRUE(busy.emplace(*Pool).WaitUntilBusy());
		}
		std::vector<uint64> tickets;
		for (const SAssetId64 id : Steps())
		{
			tickets.push_back(service.Rebuild(id));
		}
		if (bBegun)
		{
			EXPECT_TRUE(service.PumpUntil([] { return GTranslateHeld.load(std::memory_order_acquire) > 0u; }, 10.0));
		}
		std::thread release([]
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
			GTranslateRelease.store(true, std::memory_order_release);
		});
		service.Quiesce();
		release.join();
		busy.reset();
		for (const uint64 ticket : tickets)
		{
			const RebuildResult_D result = service.GetRebuildResult(ticket);
			EXPECT_TRUE(result.bDone) << bBegun;
			EXPECT_FALSE(result.bIdentical);
			ASSERT_EQ(result.Problems.size(), 1u);
			EXPECT_EQ(result.Problems[0].Message, FString("cancelled"));
		}
		EXPECT_EQ(GMainRuns.load() + GPartRuns.load(), runs);
		EndServices();
	}
}

// Decision 27: the failure of a record's Translate step is one problem of the record, not one more for each asset that the step
// would have fed, and an edit of the source ends it.
// Fails when: each asset's own failure ("its input failed") is listed beside it.
TEST_F(BuildServiceTranslateTest, AFailedTranslateStepIsOneProblemOfItsRecord)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}fail\n", ShipSource).View());
	StartRegistry();
	CBuildService& service = MakeService();
	for (const SAssetId64 id : Steps())
	{
		ASSERT_EQ(service.EnsureNow(id, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	}
	const std::shared_ptr<const std::vector<SDiagnostic>> problems = service.GetBuildProblems();
	ASSERT_NE(problems, nullptr);
	ASSERT_EQ(problems->size(), 1u) << problems->at(1).Message.CStr();
	EXPECT_EQ(problems->front().Subject, FString(ShipPath));
	EXPECT_EQ(problems->front().Code, Build001);
	EXPECT_EQ(problems->front().Message, FString("Test.TranslatingImporter: the source asks to fail"));

	WriteContent("Моделі/Корабель.tlate", ShipSource);
	Rescan({ ShipPath });
	EXPECT_EQ(service.GetBuildProblems(), nullptr);
	BuildAll(service);
	EXPECT_EQ(service.GetBuildProblems(), nullptr);
}

// ... and it ends with the settings that mend it, though nobody loads the model: one build for each change of the settings tells
// whether they do.
// Fails when: the failure waits for a load to be judged, or the list asks for a build whenever it is made.
TEST_F(BuildServiceTranslateTest, AFailureThatOtherSettingsMendedEndsWithoutALoad)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}fail at 2\nfail at 3\n", ShipSource).View());
	WriteMeta("Моделі/Корабель.tlate", ShipGuid, "Settings:\n  ScaleFactor: 2\n");
	StartRegistry();
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Ship, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	const std::shared_ptr<const std::vector<SDiagnostic>> problems = service.GetBuildProblems();
	ASSERT_NE(problems, nullptr);
	EXPECT_EQ(problems->size(), 1u);
	const auto settle = [&service]
	{
		(void)service.GetBuildProblems();
		EXPECT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
		return service.GetBuildProblems();
	};
	EXPECT_EQ(settle(), problems);
	EXPECT_EQ(GTranslateRuns.load(), 1u);

	WriteMeta("Моделі/Корабель.tlate", ShipGuid, "Settings:\n  ScaleFactor: 3\n");
	Rescan({ "/Project/Моделі" });
	EXPECT_EQ(settle(), problems) << "it fails with these too";
	EXPECT_EQ(settle(), problems);
	EXPECT_EQ(GTranslateRuns.load(), 2u);
	WriteMeta("Моделі/Корабель.tlate", ShipGuid, "Settings:\n  ScaleFactor: 4\n");
	Rescan({ "/Project/Моделі" });
	EXPECT_EQ(settle(), nullptr);
	EXPECT_EQ(GTranslateRuns.load(), 3u);
}

// ... and what reads an asset of the record fails with it, for as long as the step does.
// Fails when: the asset has no problem of its own, so nothing says that its reader fails still.
TEST_F(BuildServiceTranslateTest, AReaderOfARecordWhoseTranslateStepFailedIsAProblemAsLongAsTheStepIs)
{
	WriteContent("Моделі/Корабель.tlate", FString::Format("{}fail\n", ShipSource).View());
	WriteContent("Читачі/Читач.tupl", FString::Format("upstream {}\n", ShipGuid).View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 reader = IdOf("/Project/Читачі/Читач.tupl");
	ASSERT_EQ(service.EnsureNow(reader, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	const auto listed = [&service]
	{
		std::vector<FString> lines;
		const std::shared_ptr<const std::vector<SDiagnostic>> problems = service.GetBuildProblems();
		for (const SDiagnostic& problem : problems ? *problems : std::vector<SDiagnostic> {})
		{
			lines.push_back(FString::Format("{}: {}", problem.Subject, problem.Message));
		}
		return lines;
	};
	const std::vector<FString> expected {
		FString::Format("{}: Test.TranslatingImporter: the source asks to fail", ShipPath),
		FString::Format("/Project/Читачі/Читач.tupl: its input '{}' failed", ShipPath)
	};
	EXPECT_EQ(listed(), expected);
	WriteContent("Інше/Інше.txt", "a registry commit");
	Rescan({ "/Project/Інше" });
	EXPECT_EQ(listed(), expected);

	WriteContent("Моделі/Корабель.tlate", ShipSource);
	Rescan({ ShipPath });
	EXPECT_EQ(listed(), std::vector<FString>());
	EXPECT_EQ(service.EnsureNow(reader, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, reader).CStr();
}
#endif
