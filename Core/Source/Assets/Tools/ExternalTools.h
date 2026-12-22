#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "BuildConfig.h"
#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Tools/ExternalTool.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"
#include "Platform/Process.h"


/**
 * The external tools of this process (design §7.12; M9c decisions 14-19, 38): one process-wide registry, like
 * CBuilderRegistry and CTypeRegistry, of the tools of the code list (ExternalTools.cpp; v1: Blender), each located lazily
 * and run through one tool-independent persistent-process model (CToolBridge, Assets/Tools/ToolBridge.h).
 *
 * - Locating is lazy. The first GetStatus of a tool locates it, under one mutex, on whatever thread asks (usually a
 *   registry worker's Analyze): a few stats, the version resources of the candidates, libraryfolders.vdf and the identity
 *   cache - never a tool start. So a host whose mounts hold no file of the tool's importer never locates and never starts
 *   it, and every host that analyzes such a file answers the same availability. A host that never called Configure locates
 *   by auto-detect alone, without a DdcRoot.
 * - Every host that runs a build service may start the tool: a read-only run writes only the DDC, which holds the
 *   process and export directories (<DdcRoot>/Tmp/Tools/) and the identity cache (<DdcRoot>/ToolIdentity.cache).
 * - **One build service per process runs tool steps at a time.** Each host has one that can meet such a file (the
 *   editor's and the dev hosts' project service, AssetTool's); the private /Engine service holds none, and Core-Test's tool
 *   tests make one at a time. The bridge never queues: a request that finds all ProcessLimit processes busy is a
 *   programming error - frt_assert in dev, otherwise Failed with "the tool is busy: more than one build service uses it".
 *   The build scheduler's per-tool admission (decision 17) is the only queue.
 * - Availability and identity changes bump SToolStatus::Generation, which the hosts' asset tick compares (one integer) to
 *   re-analyze exactly the files of that tool's importer (decision 38). They change on Reconfigure, on decision 18's start
 *   failure, and when a process's hello or the script's hash differs from the identity known.
 * - Threads: GetStatus on any thread; Configure, Reconfigure, AbortRunning and Shutdown on the owner (main) thread;
 *   EnsureIdentity and Run on workers. The bridge's idle thread is its own.
 * - The destructor never joins or waits: Core is a DLL in dev builds, and a join at its detach would run under the loader
 *   lock. A host calls Shutdown after its build services are gone; one that did not leaves the kill-on-close jobs to end
 *   the processes (dev builds log an error). Core-Test's main calls Shutdown after the run.
 */
namespace frt::assets
{
// What a host configures (decision 14), from its config ([Tools]) and its DDC.
struct SToolSettings
{
	FString BlenderExe;                    // [Tools] BlenderExe=, used as given (decision 15); empty: auto-detect
	uint32 BlenderProcesses = 1u;          // [Tools] BlenderProcesses (AssetTool's); 1 in the editor and every game dev host
	// The hosts take each of the next two as 1 to 4294967 s: 0 or more is refused, with a warning, for its default here
	// (ValidateToolTimeSettings, ToolBridge.h).
	uint32 IdleExitSec = 300u;             // [Tools] ToolIdleExitSec: a process idle this long after its last reply exits
	uint32 TimeoutSec = 600u;              // [Tools] ToolTimeoutSec: a request unanswered this long is killed, not retried
	// The machine's DDC root: process and export directories under <DdcRoot>/Tmp/Tools/ (decision 19), the identity cache
	// at <DdcRoot>/ToolIdentity.cache (decision 16). Empty: Run fails Missing with "no scratch directory".
	std::filesystem::path DdcRoot;
};

/**
 * A thread-safe snapshot of one tool's state (GetStatus). Info is the code list's entry (ExternalTools.cpp; empty for a
 * name no tool has). bAvailable: located, and not marked unavailable by a start failure this session; Exe the executable
 * found (empty when none); Identity the identity known, once a process's hello or the identity cache said its Version
 * (nullopt before: decision 16's cold cache); ScriptHash the hash of the tool's export script as the locate read it, known
 * whatever the tool's availability or identity (the script is the engine's file): decision 29's label key holds it, so
 * Analyze finds a file's labels without the tool and on a cold identity cache (zero for a tool without a script, or one
 * not read); Reason why it is unavailable (DescribeToolUnavailable's input; empty for the plain "not found"); ProcessLimit
 * how many of its processes run at once (the per-tool admission's N, decision 17); Generation the GetGeneration value of
 * its last change of availability, identity or script hash (a first locate changes nothing).
 */
struct SToolStatus
{
	SExternalToolInfo Info;
	bool bAvailable = false;
	FString Exe;
	std::optional<SToolIdentity> Identity;
	hash::SContentHash ScriptHash;
	FString Reason;
	uint32 ProcessLimit = 1u;
	uint64 Generation = 0u;
};

// What the tools did in this process, all tools together (counted from piece T on).
struct SExternalToolCounters
{
	uint64 Locates = 0u;         // locate passes (a GetStatus that found no located state, a Reconfigure)
	uint64 Starts = 0u;          // processes started
	uint64 StartFailures = 0u;   // starts that failed (decision 18): no connect or hello in time, a protocol error, an end
	                             // before a valid hello, or a hello the tool refused (exporter arguments missing, too old)
	uint64 Exports = 0u;         // the tool's replies: requests answered (exported or failed by the tool), and a determinism
	                             // check's warm-up export (SToolRequest::bWarmUpIfFresh, decision 24), which a request makes first
	                             // on a process that has served nothing
	uint64 Retries = 0u;         // requests sent again to a fresh process after a crash
	uint64 Kills = 0u;           // processes killed (timeout, hard cancel, idle close past its wait, shutdown, a failed start;
	                             // a start's process that ends on its own - a refused hello's, or one whose pipe closed
	                             // before its hello - only past its exit wait)
	uint64 Timeouts = 0u;        // requests killed by ToolTimeoutSec
};

#if FRT_WITH_DEV_TOOLS
/**
 * SetLocatorRootsForTest's roots: where auto-detect looks instead of the platform's Program Files and Steam folders. With
 * ExeOverride set, a tool of the code list is located at that executable instead, whatever the roots and its setting say,
 * and its processes start with PrependArguments before the tool's own command line - T's `fake-blender` child mode:
 * Core-Test.exe with "--frt-test-child=fake-blender", so the bridge under test is the real one. Versions gives the file
 * version a candidate reports instead of its version resource (by its path, compared as NormalizePath compares), for the
 * locate's ordering and its minimum-version check.
 */
struct SToolLocatorRoots
{
	std::vector<std::filesystem::path> ProgramFiles;
	std::optional<std::filesystem::path> SteamRoot;
	std::filesystem::path ExeOverride;
	std::vector<FString> PrependArguments;
	std::vector<std::pair<std::filesystem::path, platform::SFileVersion>> Versions;
};
#endif

class FRT_CORE_API CExternalTools
{
public:
	[[nodiscard]] static CExternalTools& Get ();

	CExternalTools (const CExternalTools&) = delete;
	CExternalTools& operator= (const CExternalTools&) = delete;

	// The code list, in its order (invariant 11).
	[[nodiscard]] static std::span<const SExternalToolInfo> GetToolInfos () noexcept;

	// The host's settings (decision 14), before its first build: stored; the next locate reads them. Owner thread.
	void Configure (const SToolSettings& Settings);
	// New settings (M11's "Set Blender location...", the smoke's Unavailable step): every tool is located again, and a
	// changed availability or identity bumps its Generation (decision 38). Owner thread.
	void Reconfigure (const SToolSettings& Settings);

	/**
	 * Name's state, locating it first if this is its first status (see the class comment; never a start). An unknown name
	 * answers unavailable with a reason saying so. Any thread.
	 */
	[[nodiscard]] SToolStatus GetStatus (FStringView Name);
	// The process-wide count of tool changes: bumps whenever any tool's availability or identity changes (each status's
	// Generation is its value then). Never locates: the hosts' asset tick compares it, one integer (decision 38). Any thread.
	[[nodiscard]] uint64 GetGeneration () const noexcept;
	/**
	 * The identity of a running process of Name, starting one for its hello when none is known (decision 16: the worker
	 * path of a cold identity cache, whose process the export then reuses); nullopt when the tool is unavailable or cannot
	 * start (GetStatus then says why). Worker.
	 */
	[[nodiscard]] std::optional<SToolIdentity> EnsureIdentity (FStringView Name);
	/**
	 * Runs Request on a process of Request.Tool (decisions 17-20): Ok with Out filled; Failed with Out.Log (and bCrashed)
	 * saying why - the tool's failure, a crash, a hang, an unavailable tool, no DdcRoot ("no scratch directory"); Cancelled
	 * after AbortRunning. Blocks the worker for the export's duration. Each export it sends is killed TimeoutSec after it was
	 * sent; the rest adds to that - a process start (up to 60 s to connect and 60 s more for its hello, a failed start
	 * retried once), the determinism check's warm-up export (TimeoutSec more), a crash's retry in a fresh process (a start
	 * and an export more) and the exit waits (10 s) of the processes it ends - so one Run can last several times TimeoutSec.
	 * AbortRunning ends it at once. Worker.
	 */
	EBuildResult Run (const SToolRequest& Request, SToolResult& Out);

	// Decision 18's hard cancel: kills every process serving a request, with no retry, and makes every blocked Run return
	// Cancelled at once. Quiesce's window, the module barriers and Shutdown call it. Owner thread.
	void AbortRunning ();
	// Stops every process (AbortRunning, then the idle ones); hosts call it after their build services are gone. Owner thread.
	void Shutdown ();

	[[nodiscard]] SExternalToolCounters GetCounters () const;

#if FRT_WITH_DEV_TOOLS
	/**
	 * Tests (dev only): while Tool is set, the tool named like Tool->GetInfo().Name (portable fold) is Tool - one of the
	 * code list's (a fake Blender) or one more (a test's "FakeTool"). GetStatus locates through it (once, until the seam
	 * changes or a Reconfigure), and EnsureIdentity, Run, AbortRunning and Shutdown forward to it. A Run whose result names
	 * another identity than the one located updates it, and a Run that did not succeed locates again (a fake's start
	 * failure then reaches GetStatus as the bridge's would); either bumps the Generation when the status changed. Null
	 * withdraws it. The tool must outlive the seam. Owner thread, while no Run is in flight.
	 */
	void SetToolForTest (IExternalTool* Tool);
	// Tests (dev only): auto-detect looks in Roots instead of the platform's Program Files and Steam folders (and, with its
	// ExeOverride, locates every tool there; SToolLocatorRoots); nullopt gives the platform's back. A tool located before is
	// located again at once in the new roots (a change of its answer bumps the generation). Owner thread.
	void SetLocatorRootsForTest (std::optional<SToolLocatorRoots> Roots);
	// Tests (dev only): kills every process of every tool, as a crash would, and returns how many it ended.
	uint32 KillProcessesForTest ();
	// Every tool test's TearDown (dev only): Shutdown, the seams withdrawn, the settings back to SToolSettings' defaults, the
	// located state and the counters to zero. Generations keep counting up, so no snapshot taken before matches one after.
	void ResetForTest ();
#endif

	struct SImpl;

private:
	CExternalTools ();
	~CExternalTools ();

	std::unique_ptr<SImpl> Impl;
};

/**
 * The one IMP010 text (decision 14): why Status's tool is unavailable - its Reason when it has one (decision 15's "Blender
 * not found at <path> ([Tools] BlenderExe)", "Blender <v> is older than 4.2"; decision 18's "Blender at <exe> could not
 * start: <last 10 lines>", "... lacks <arguments>"), else "<Name> not found: set `[Tools] <ExeSetting>=` in
 * `Local/UserSettings.ini`". Empty for an available tool. Model.Blender's Analyze, the plan rule (GetRecordBuildPlan), the
 * cook's error and `assets status` all write it through here.
 */
[[nodiscard]] FRT_CORE_API FString DescribeToolUnavailable (const SToolStatus& Status);
}
