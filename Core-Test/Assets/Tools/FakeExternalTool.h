#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

#include "CoreTypes.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Tools/ExternalTool.h"
#include "Containers/String.h"


/**
 * The in-process fake of an external tool (M9c decision 54, "Fixtures"; [76]): the one IExternalTool fake, which a test sets
 * as a tool through CExternalTools::SetToolForTest - one of the code list's (a stand-in Blender) or one more ("FakeTool").
 * S's, R's and M's tool tests use it; nobody else writes an IExternalTool fake (the out-of-process fake Blender behind the
 * real bridge is T's `fake-blender` child mode). Its behaviours are deterministic and set by the test while no request runs:
 * - a settable identity (SetIdentity: what Locate, EnsureIdentity and every result report; a change bumps nothing by
 *   itself), a tool that is missing (SetMissing), or a cold identity cache (SetColdCache: Locate knows no Version until a
 *   process started);
 * - canned results per source (SetExport: files, reported inputs, pass-throughs, warnings); a source without one exports
 *   one file, "export.gltf", holding the source's bytes;
 * - DelayMs before each reply (Abort ends the wait, and the request is Cancelled), and a request's DebugDelayMs on top;
 * - the latch (HoldExports): an export in flight that the test lets go of - ReleaseExports, OpenExports - or an Abort ends
 *   (Cancelled), so a case's premise ("two exports at once", "the first export still runs") is an event the test opens,
 *   never a delay that load can outlast (log decision 22);
 * - mutate (SetMutate): before replying, the fake appends one byte to the source or a named reported input, so a change of
 *   that file always lands inside the run, for as many requests as asked - after the reported inputs were statted, so an
 *   input it changes is reported with its stat from before the change, as the script's os.stat would be (decision 22);
 * - nondeterministic (one byte more, from a counter of every export) and leaky (one byte more, the number of exports its
 *   process served before this one);
 * - outcomes (SetOutcome): exported, the tool's failure, a crash (bCrashed: the request ended two processes) and a start
 *   failure (two starts fail, and from then on the tool is unavailable: Locate and EnsureIdentity answer "could not start");
 *   a request's bDebugCrash is a crash;
 * - a request's bWarmUpIfFresh (decision 24): on a process that has served nothing, the request exports twice - the first
 *   export dropped (it moves the nondeterministic and leaky bytes on), the second its answer - and its Log says so;
 * - counters: Starts (processes started: the first request's, a bFreshProcess request's, EnsureIdentity's when none runs, a
 *   crash's retry, a failed start's two attempts), Runs (requests), Exports (exports made: a warm-up's too, a failed one's
 *   too), Locates, Shutdowns (Shutdown calls).
 * A process is a flag: it starts on demand and ends with a crash, a start failure, Abort or Shutdown.
 */
namespace frt::test
{
// What the fake answers a request of one source with (SetExport). Inputs are reported with the stat taken when the request
// starts (before SetMutate's change), as the export script takes it before Blender reads them (SToolInput: os.stat's size,
// nanoseconds since 1970 and file index), with bExists false for a path that does not exist; RunTool fills the mount paths.
struct SFakeToolExport
{
	std::vector<assets::SToolFile> Files;
	std::vector<std::filesystem::path> Inputs;
	std::vector<assets::SToolPassThrough> PassThrough;
	std::vector<FString> Warnings;
};

// How the fake's next requests end (SetOutcome).
enum class EFakeToolOutcome : uint8
{
	Exported,       // Ok, with the export
	Failed,         // the tool's own failure: Failed, its message in Log
	Crashed,        // Failed with bCrashed: the request ended its process and the retry's (decision 18)
	StartFailure,   // the process cannot start, twice: Failed, and the tool is unavailable from then on
};

// SToolInput's stat of Path as the export script reports it (os.stat): size, st_mtime_ns and st_ino (the low 64 bits of the
// file id); bExists false and zeros for a path that does not exist. MountPath empty.
[[nodiscard]] assets::SToolInput StatToolInput (const std::filesystem::path& Path);

class CFakeExternalTool final : public assets::IExternalTool
{
public:
	explicit CFakeExternalTool (FStringLiteral Name = "FakeTool", bool bDeterministic = true);

	// ---- IExternalTool ----
	[[nodiscard]] const assets::SExternalToolInfo& GetInfo () const override { return Info; }
	bool Locate (assets::SToolIdentity& Out, FString& OutReason) override;
	bool EnsureIdentity (assets::SToolIdentity& Out, FString& OutReason) override;
	assets::EBuildResult Run (const assets::SToolRequest& Request, assets::SToolResult& Out) override;
	void Abort () override;
	void Shutdown () override;

	// ---- Behaviours ----
	void SetIdentity (assets::SToolIdentity Identity);
	[[nodiscard]] assets::SToolIdentity GetIdentity () const;
	// Locate answers unavailable with Reason (empty: the plain "not found"); SetFound undoes it.
	void SetMissing (FString Reason = {});
	void SetFound ();
	// Locate reports the executable without its Version until a process started (decision 16's cold identity cache).
	void SetColdCache (bool bCold);
	// The result of requests whose Source is Source (absolute, compared as NormalizePath compares).
	void SetExport (const std::filesystem::path& Source, SFakeToolExport Export);
	void SetDelayMs (uint32 DelayMs);
	// The latch. From HoldExports on, each request waits before its export (before DelayMs) until it is let through: one
	// waiting request per permit ReleaseExports gives, in arrival order (a permit given before a request arrives lets it
	// pass), or every one once OpenExports opens the latch; an Abort ends the wait, Cancelled, as it ends a delay. A wait
	// never outlasts HoldBoundMs (60 s): then the request goes on, so a case whose code never lets go of it (a regression)
	// fails on its own assertions instead of hanging. GetHeld: the requests waiting at the latch now.
	static constexpr uint32 HoldBoundMs = 60000u;
	void HoldExports ();
	void ReleaseExports (uint32 Count = 1u);
	void OpenExports ();
	[[nodiscard]] uint32 GetHeld () const;
	// Before replying to each of the next Runs requests, Path gets one byte more (its size and write time change).
	void SetMutate (const std::filesystem::path& Path, uint32 Runs = 1u);
	void SetNondeterministic (bool bNondeterministic);
	void SetLeaky (bool bLeaky);
	// The next Runs requests end so (UINT32_MAX: every one), then Exported again.
	void SetOutcome (EFakeToolOutcome Outcome, uint32 Runs = UINT32_MAX);

	// ---- Counters, and what it was asked ----
	[[nodiscard]] uint32 GetStarts () const;
	[[nodiscard]] uint32 GetRuns () const;
	[[nodiscard]] uint32 GetLocates () const;
	// Exports made: one per request that reached an export, two for one whose warm-up ran (bWarmUpIfFresh).
	[[nodiscard]] uint32 GetExports () const;
	// Shutdown calls (CExternalTools::Shutdown forwards to the seam's tool): how a host's teardown is told from the
	// AbortRunning its drain makes first, which ends the fake's process too.
	[[nodiscard]] uint32 GetShutdowns () const;
	[[nodiscard]] bool IsProcessRunning () const;
	// The requests it ran, in order (copies of Source, Settings and the flags).
	[[nodiscard]] std::vector<assets::SToolRequest> GetRequests () const;

private:
	// Starts a process unless one runs (Mutex held); bFresh starts one anyway.
	void StartProcess (bool bFresh);
	// The reason a failed start gives, in the IMP010 text's words.
	[[nodiscard]] FString DescribeStartFailure () const;

	assets::SExternalToolInfo Info;
	mutable std::mutex Mutex;
	std::condition_variable Wake;          // Abort ends a delay
	assets::SToolIdentity Identity;
	std::optional<FString> MissingReason;  // set: Locate answers unavailable
	bool bStartFailed = false;             // a start failure happened: unavailable from then on, until SetFound
	bool bColdCache = false;
	std::map<FString, SFakeToolExport> Exports;   // by NormalizePath of the source, as text
	uint32 DelayMs = 0u;
	bool bHolding = false;                 // the latch is closed (HoldExports)
	uint64 Arrivals = 0u;                  // requests that reached the latch while it was closed, in order
	uint64 Admitted = 0u;                  // ... the first Admitted of them may pass (ReleaseExports)
	uint32 Held = 0u;                      // waiting at the latch now
	std::filesystem::path MutatePath;
	uint32 MutateRuns = 0u;
	bool bNondeterministic = false;
	bool bLeaky = false;
	EFakeToolOutcome Outcome = EFakeToolOutcome::Exported;
	uint32 OutcomeRuns = 0u;
	bool bProcessRunning = false;
	uint32 ProcessExports = 0u;            // exports the running process served
	uint64 AbortGeneration = 0u;           // Abort bumps it: a delay that sees it change ends Cancelled
	uint32 Starts = 0u;
	uint32 Runs = 0u;
	uint32 Locates = 0u;
	uint32 ExportsMade = 0u;               // GetExports
	uint32 Shutdowns = 0u;                 // GetShutdowns
	uint32 ExportCounter = 0u;             // every export, for the nondeterministic byte
	std::vector<assets::SToolRequest> Requests;
};

// The name, extension and value names of CFakeToolImporter.
inline constexpr FStringLiteral FakeToolImporterName = "Test.FakeToolImporter";
inline constexpr FStringLiteral FakeToolTranslateBuilderName = "Translate:Test.FakeToolImporter";
inline constexpr FStringLiteral FakeToolLabelsValueName = "Labels";
inline constexpr FStringLiteral FakeToolIntermediateValueName = "Intermediate";

/**
 * The test Translate importer of a tool ("Fixtures"): ".faketool" files, frt.Raw records with no sub-entries (its Analyze
 * reads nothing; SetLabelsPending flags them LabelsPending), no builds of its own. Its Translate runs Tool through
 * IBuildContext::RunTool - a test gives it its step and its tool with SetTranslateRowForTest(FakeToolImporterName,
 * FakeToolTranslateBuilderName, <version>, <tool>) - and writes the value "Intermediate" (each file the tool wrote, in
 * order: its name, a line break, its size in decimal, a line break, its bytes) and the value "Labels": JSON lines, one per
 * written file `{"label":"part:<name>"}` and one per reported input `{"input":"<mount path>","exists":true|false}`, as a
 * tool importer's label table is written (decision 27). A test registers it as a game importer (RegisterGameImporter) for
 * its scope.
 */
class CFakeToolImporter final : public assets::IAssetImporter
{
public:
	explicit CFakeToolImporter (FStringLiteral Tool = "FakeTool");

	// Analyze marks the record LabelsPending (M9c decision 30), as a tool importer's Analyze does when the label index has no
	// entry for the file's stat and settings: its labels wait for the Translate's export. Off by default.
	void SetLabelsPending (bool bPending) { bLabelsPending.store(bPending, std::memory_order_release); }

	[[nodiscard]] const assets::SImporterDesc& GetInfo () const noexcept override { return Desc; }
	bool Analyze (const assets::SAnalyzeInput& In, const assets::SResolvedSettings& Settings, assets::SAnalyzeResult& Out) const override;
	void GetBuilds (const assets::SAnalyzeResult& Analysis, std::vector<assets::SBuildRequest>& Out) const override;
	assets::EBuildResult Translate (assets::IBuildContext& Context, const assets::SResolvedSettings& Settings, assets::SBuildOutputs& Out) const override;

private:
	assets::SImporterDesc Desc {};
	FStringLiteral Tool;
	std::atomic<bool> bLabelsPending { false };
};
}
