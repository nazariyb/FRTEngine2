#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "BuildConfig.h"
#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Tools/ExternalTool.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolIdentityCache.h"
#include "Containers/String.h"


/**
 * The persistent-process model of an external tool (design §7.12 "The external-tool bridge"; M9c decisions 14 and 17-20):
 * CToolBridge runs up to Processes processes of one tool, each through platform::SpawnToolProcess with a duplex
 * platform::IToolPipe, and speaks the pipe protocol (Assets/Tools/ToolProtocol.h) to them. Tool-independent: a tool gives
 * its facts in an SToolBridgeDesc (Blender's: Assets/Tools/BlenderTool.cpp), and a later tool speaks the same protocol
 * through the same bridge. Host code, outside every builder row and the pipeline lint (§7.3).
 *
 * - **Processes.** A request takes an idle process of the bridge, or starts one while fewer than Processes run: the
 *   export script's hash is taken right before the spawn (when the tool reads the script) - and again by every request,
 *   so an idle process that read another script than the one on disk now is stale and replaced - the pipe
 *   "\\.\pipe\frt-<host pid>-<tag>-<n>" is made first (n a process-global counter, so no two bridges of one host share a
 *   name), the process connects to it within 60 s (only the spawned process may: another client is refused and the wait
 *   goes on) and says hello within 60 s more. The hello's version string, the script hash and the BridgeVersion are the
 *   process's identity (SToolResult::Identity); a hello that differs from the identity cache's entry for the executable
 *   is stored there (<DdcRoot>/ToolIdentity.cache, decision 16).
 * - **One request per process; the bridge never queues** (decision 17). A request that finds every process busy is a
 *   programming error - more than one build service uses the tool: frt_assert in dev, otherwise Failed with "the tool is
 *   busy: more than one build service uses it". The build scheduler's per-tool admission is the only queue.
 * - **The determinism check's warm-up** (decision 24, SToolRequest::bWarmUpIfFresh): when the process a request takes -
 *   picked or started - has served nothing, the request is sent once first and that reply dropped (its log and files
 *   too; it counts as an export and as a request the process served), then sent again on the same process, whose reply
 *   is the answer; the answer's Log begins with a line that says so. Each send keeps every rule of a send below (the abort
 *   checks, the log's markers); a crash during the warm-up is the request's crash, and so is a process found gone at the
 *   second send (it ended after it exported the request's source, which the dead-before-write rule does not cover).
 * - **Start failures** (decision 18): a process that ends before a valid hello, does not connect or say hello in time,
 *   breaks the protocol, or whose hello the tool refuses (exporter arguments missing, too old) failed to start: one that
 *   ends on its own - its hello refused (it exits on its pipe's EOF), or its pipe closed before its hello (it is exiting)
 *   - is given the exit wait (10 s), and killed (the kill counted) only past it; any other is killed at once (a kill
 *   counted). One is retried at once; a second consecutive one makes the tool unavailable for the session (GetStartFailure: "<Tool> at
 *   <exe> could not start: <why and its last 10 lines>") until Configure. The request that met it fails; the tool's
 *   locate answers unavailable from then on (BlenderTool), so queued requests fail fast with IMP010.
 * - **A crash** - EOF on the pipe or the process's exit after the request was written - is retried once in a fresh
 *   process; a second one fails the request with bCrashed, the last 50 lines of both processes and the first 50 lines of
 *   each crash report the tool wrote into its temporary folder (Blender's "<file>.crash.txt"). A process found dead before
 *   the request was written (killed while idle) is replaced without counting a crash; a second one in the same request
 *   fails it, never with bCrashed (no process received it). A request too large for one frame fails without being sent.
 * - **A hang**: TimeoutMs after the request was sent the process is killed and the request fails with its last 50 lines,
 *   without a retry; the next request starts a fresh process.
 * - **Idleness**: the bridge's own thread waits on a condition variable with a deadline (no poll). IdleExitMs after a
 *   process's last reply it closes the pipe under the dispatch lock - a request arriving meanwhile starts a new process -
 *   and gives the process 10 s from that close to exit on the EOF, killing it otherwise; the thread never blocks on one
 *   process's exit (its watcher wakes it), so each process's wait is its own.
 * - **Abort** (decision 18's hard cancel): every process serving a request or starting for one is killed, with no retry,
 *   and so is every process a thread is waiting for to exit (an old one a request closed for a fresh process, a crashed
 *   one); every Run or EnsureIdentity blocked in it returns at once (Cancelled; false without a start failure), and a
 *   request that has not started its process yet starts none. A Run is
 *   abortable from the moment it is entered until it returns: one whose reply came but whose files it was still taking
 *   answers Cancelled too, with no files. An abort is not sticky: a request made after it runs.
 * - **Directories** (decision 19): the bridge's own <DdcRoot>/Tmp/Tools/<host pid, decimal>-<host start time, hex>/ (the
 *   DDC's Tmp sweep reads the decimal pid before the first '-' and never enters a live host's directory); each process its
 *   p<n>/ with temp/ (the process's TEMP and TMP), user/ (the tool's user resources) and export/; each request
 *   export/<serial>/, made fresh, its serial never reused in the bridge (it is also the request's protocol id). The request
 *   directory is deleted after the reply, the process directory after the process exits, and the bridge's own once no
 *   process remains. A delete that fails is logged and left (assets ddc gc collects it), never retried, never a failure.
 * - **Log**: both streams are drained by the platform into rings; a request's Log is each stream's lines between the
 *   previous marker and its own (TakeToolRequestLog), stdout's then stderr's. The drain runs on its own thread, so after
 *   the reply the rings are looked at again every 2 ms, for up to 2 s, until both markers are in.
 * - **Threads**: Run and EnsureIdentity on workers (one request each); Configure, Abort, Shutdown on the owner thread;
 *   the idle thread and one exit watcher per process are the bridge's own. The watcher waits on the process's exit and
 *   closes its pipe, so an exit is seen at once in every wait, the connect's included.
 * - **A process its kill does not end** (the platform's Kill gives up after 30 s: one stuck in the kernel) is left
 *   running with an error naming its id, and its watcher stops: a worker, the idle thread or Shutdown that finalizes it
 *   goes on within a second of that kill, never waiting on it for good.
 * - **Shutdown** stops every process (Abort, then the idle ones are closed as an idle close does) and joins the bridge's
 *   threads; the next request starts again. **The destructor never joins or waits**, even at a DLL's detach after
 *   ExitProcess ended the other threads mid-wait: without Shutdown it closes the idle processes' pipes (the tools exit on
 *   EOF) when the dispatch lock is free, leaves starting and busy ones to their kill-on-close jobs, leaks the bridge's
 *   state (its threads, never detached, go on with it) and logs an error.
 */
namespace frt::assets
{
struct SToolHello;

// What one process of a tool starts with (the bridge fills it; the tool's SToolBridgeDesc turns it into its command line
// and environment).
struct SToolLaunch
{
	std::filesystem::path Exe;          // the located executable, absolute
	std::filesystem::path Script;       // the tool's script (SToolBridgeDesc::Script), absolute
	FString PipeName;                   // "\\.\pipe\frt-<host pid>-<tag>-<n>"
	std::filesystem::path ProcessDir;   // <DdcRoot>/Tmp/Tools/<host pid>-<host start, hex>/p<n>
};

// A tool's facts, for its bridge (decision 14): Blender's are BlenderTool.cpp's.
struct SToolBridgeDesc
{
	SExternalToolInfo Info;                     // the code list's entry: its Name starts every reason
	SGuid BridgeVersion;                        // decision 23: in every identity the bridge reports
	FStringView PipeTag;                        // "blender": the pipe's name part
	std::filesystem::path Script;               // absolute; hashed right before each spawn (SToolIdentity::ScriptHash)
	// The process's arguments after its executable (a test's PrependArguments come before them).
	std::vector<FString> (*MakeArguments) (const SToolLaunch& Launch) = nullptr;
	// The environment: this process's minus UnsetEnvironment (an entry ending in '*' is a prefix), plus MakeEnvironment's;
	// the OS's temporary-directory variables point at <ProcessDir>/temp.
	std::vector<FString> UnsetEnvironment;
	std::vector<std::pair<FString, FString>> (*MakeEnvironment) (const SToolLaunch& Launch) = nullptr;
	// The identity's version string from a hello (SToolIdentity::Version); false refuses the process - a start failure -
	// with OutReason saying why ("its glTF exporter lacks export_keep_originals", "it is Blender 4.1, older than 4.2").
	bool (*ReadHello) (const SToolHello& Hello, FString& OutVersion, FString& OutReason) = nullptr;
};

// Where and how the bridge runs its processes now: the tool's locate sets it (CBlenderTool).
struct SToolBridgeConfig
{
	std::filesystem::path Exe;                  // the located executable; empty: none (Run fails)
	std::vector<FString> PrependArguments;      // before the tool's own arguments (tests: Core-Test's child-mode switch)
	uint32 Processes = 1u;                      // at most this many run at once (SToolStatus::ProcessLimit)
	uint32 IdleExitMs = 300000u;                // [Tools] ToolIdleExitSec
	uint32 TimeoutMs = 600000u;                 // [Tools] ToolTimeoutSec
	std::filesystem::path DdcRoot;              // empty: Run fails with "no scratch directory"
	std::optional<SToolIdentityKey> CacheKey;   // the identity cache's key for Exe; nullopt: the cache is not used

	[[nodiscard]] bool operator== (const SToolBridgeConfig&) const = default;
};

/**
 * [Tools] ToolIdleExitSec and ToolTimeoutSec as every host reads them (the asset stage's tool settings, AssetTool's
 * ConfigureTools): 0 - which would mean at once, not never: every export killed as a hang, every process closed when it
 * replied - or more seconds than the bridge's 32-bit milliseconds hold (over 4294967) is refused with a warning naming the
 * setting and its default, and the default (SToolSettings': 300 and 600 s) is used.
 */
FRT_CORE_API void ValidateToolTimeSettings (SToolSettings& Settings);

class FRT_CORE_API CToolBridge
{
public:
	explicit CToolBridge (SToolBridgeDesc Desc);
	~CToolBridge ();

	CToolBridge (const CToolBridge&) = delete;
	CToolBridge& operator= (const CToolBridge&) = delete;

	[[nodiscard]] const SToolBridgeDesc& GetDesc () const noexcept;

	/**
	 * The configuration the next process starts with. A change of the executable, its arguments or the DDC root makes the
	 * running processes stale: an idle one is closed, a busy one once it replied, and no request goes to them again; such a
	 * change also ends a start failure's unavailability. The same configuration again changes nothing. Owner thread, or
	 * under the tool's locate.
	 */
	void Configure (const SToolBridgeConfig& Config);
	[[nodiscard]] SToolBridgeConfig GetConfig () const;

	// The version a process of the configured executable said in its hello this session, if one did (the identity's warm
	// truth, ahead of the identity cache's).
	[[nodiscard]] std::optional<FString> GetSessionVersion () const;
	// Why the tool is unavailable after two consecutive start failures, until the next Configure that changes the
	// configuration or ClearStartFailure; nullopt otherwise.
	[[nodiscard]] std::optional<FString> GetStartFailure () const;
	// The next request tries to start the tool again (a host's Configure or Reconfigure: decision 18).
	void ClearStartFailure ();

	// A running process's identity, starting one for its hello when none runs (decision 16's cold cache; the next request
	// reuses it). False, with the reason, on a start failure; false with an empty reason when an Abort ended the start.
	bool EnsureIdentity (SToolIdentity& Out, FString& OutReason);
	/**
	 * One request on one process (see the class comment): Ok with Out's files, inputs, pass-throughs, warnings, identity and
	 * log; Failed with Out.Log saying why (the tool's own failure, a crash with bCrashed, a hang, a start failure, a busy
	 * bridge, no executable or scratch directory); Cancelled after an Abort that came while it ran. Worker.
	 */
	EBuildResult Run (const SToolRequest& Request, SToolResult& Out);
	// Decision 18's hard cancel (see the class comment). Any thread.
	void Abort ();
	// Every process stops and the bridge's threads end (see the class comment). Owner thread.
	void Shutdown ();

	// Starts, start failures, exports, retries, kills and timeouts of this bridge (Locates stays 0: locating is the tool's).
	[[nodiscard]] SExternalToolCounters GetCounters () const;
	void ResetCounters ();
	// Kills every process of the bridge, busy or idle, as a crash would (a busy one's request then retries); how many.
	uint32 KillProcesses ();
	// The OS ids of the processes the bridge runs now (tests kill or watch them by these).
	[[nodiscard]] std::vector<uint32> GetProcessIds () const;
	// <DdcRoot>/Tmp/Tools/<host pid>-<host start time, hex>: the bridge's directory under Root.
	[[nodiscard]] static std::filesystem::path GetHostDirectory (const std::filesystem::path& DdcRoot);

	struct SImpl;

private:
	std::shared_ptr<SImpl> Impl;   // shared with the bridge's threads, which a destructor without Shutdown detaches
};

#if FRT_WITH_DEV_TOOLS
/**
 * Tests only (dev builds; M9c [69]): deterministic points inside every bridge of this process, and the shortened waits.
 * - ExitWaitMs: how long an idle close or a Shutdown waits for a process to exit on EOF before it kills it (10 s).
 * - StartWaitMs: how long a start waits for the process to connect, and then for its hello, each (60 s).
 * - OnSpawned: after a process was spawned and before the bridge waits for its client (its OS id and the pipe's name):
 *   a test may connect to the pipe first, as another process posing as the tool, or wait until the tool connected.
 * - OnIdleClose: the idle thread, holding the dispatch lock, about to close the processes whose idle time ran out (the
 *   request-8 hook of S0's hand-off): a request a test submits here must start a new process and be served.
 * - OnRunEntered: a Run or EnsureIdentity, before it takes the dispatch lock.
 * - OnBeforeSend: a Run, holding its process (its OS id), before it looks whether the process still runs and writes the
 *   request: a test that ends the process here has it found dead before the write.
 * - OnReplied: a Run whose process replied (its OS id), before it takes the reply's files and log: a hard cancel a test
 *   makes here comes after the reply and before the result.
 * - WrapProcess: a process just spawned, before the bridge uses it: the test gives back its own IToolProcess around it (a
 *   process its kill cannot end, as one stuck in the kernel).
 * Hooks run on the bridge's threads and must not call the bridge back on the same thread.
 */
struct SToolBridgeTestHooks
{
	uint32 ExitWaitMs = 10000u;
	uint32 StartWaitMs = 60000u;
	std::function<void (uint32 ProcessId, FStringView PipeName)> OnSpawned;
	std::function<void ()> OnIdleClose;
	std::function<void ()> OnRunEntered;
	std::function<void (uint32 ProcessId)> OnBeforeSend;
	std::function<void (uint32 ProcessId)> OnReplied;
	std::function<std::unique_ptr<platform::IToolProcess> (std::unique_ptr<platform::IToolProcess> Process)> WrapProcess;
};
// Sets every bridge's hooks; CExternalTools::ResetForTest gives the defaults back.
FRT_CORE_API void SetToolBridgeTestHooks (SToolBridgeTestHooks Hooks);
FRT_CORE_API void ResetToolBridgeTestHooks ();
#endif
}
