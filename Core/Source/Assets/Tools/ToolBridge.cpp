#include "Assets/Tools/ToolBridge.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>

#include "Asserts.h"
#include "Assets/Tools/ToolProtocol.h"
#include "Hash/StableHash.h"
#include "Log/Log.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Platform/Thread.h"


/**
 * CToolBridge (see ToolBridge.h). The dispatch lock (SImpl::Mutex) guards the process list, every process's state, the
 * serials, the abort epoch, the start-failure state and the counters; nothing blocks under it but a pipe's Close and the
 * test hooks. A process (SProcess) is owned by the list while it is in it, and by the thread that took it out: a Run that
 * picked it (Starting or Busy), the idle thread that closes it, a Shutdown. Finalize, once per process whoever calls it,
 * ends it: closes its pipe, waits for its exit (killing it when it does not end), joins its watcher and deletes its
 * directory. A process its kill does not end either (one stuck in the kernel: the platform's Kill gives up after 30 s) is
 * left running with an error naming it, and its watcher is stopped, so no finalizer - a worker, the idle thread, Shutdown -
 * waits on it for good. The platform's process object is called from more than one thread at once (the watcher's
 * WaitExit, the owner's TakeLines, an Abort's Kill): ProcessWindows.cpp's IToolProcess is safe for that (its calls are
 * waits on handles, TerminateJobObject, and the line rings under their lock).
 */
namespace frt::assets
{
namespace
{
using FClock = std::chrono::steady_clock;

constexpr uint32 DefaultStartWaitMs = 60000u;   // the connect, and then the hello, each (decision 20)
constexpr uint32 DefaultExitWaitMs = 10000u;    // an idle close's wait for the exit on EOF (decision 18)
constexpr size_t LastLinesKept = 50u;           // a crash's and a hang's lines per process (decision 18)
constexpr size_t StartFailureLines = 10u;       // a start failure's lines (decision 18)
constexpr size_t CrashReportLines = 50u;        // the first lines of a crash report (decision 18)
constexpr uint32 OutputLines = 2000u;           // each stream's ring (decision 20)
// How long a reply waits for its request's markers to come through the output drain (see SProcess::TakeRequestLines).
constexpr uint32 RequestLogWaitMs = 2000u;
constexpr auto RequestLogPoll = std::chrono::milliseconds(2);
// The exit watcher waits for the exit in slices this long, looking at SProcess::bStopWatch between them: the platform's
// wait has no stop of its own, and a Finalize whose kill did not end the process stops the watch so that its join returns.
constexpr uint32 ExitWatchSliceMs = 1000u;
// The most seconds a [Tools] time setting takes: their milliseconds fit the bridge's uint32 (ValidateToolTimeSettings).
constexpr uint32 MaxToolTimeSeconds = UINT32_MAX / 1000u;

// n in "\\.\pipe\frt-<host pid>-<tag>-<n>" and p<n>: process-global, so sequential bridges never reuse a pipe name.
std::atomic<uint32> NextProcessNumber { 0u };

#if FRT_WITH_DEV_TOOLS
std::mutex HooksMutex;
std::shared_ptr<const SToolBridgeTestHooks> TestHooks;

[[nodiscard]] std::shared_ptr<const SToolBridgeTestHooks> GetTestHooks ()
{
	const std::lock_guard lock(HooksMutex);
	return TestHooks;
}
#endif

[[nodiscard]] uint32 GetExitWaitMs ()
{
#if FRT_WITH_DEV_TOOLS
	if (const std::shared_ptr<const SToolBridgeTestHooks> hooks = GetTestHooks())
	{
		return hooks->ExitWaitMs;
	}
#endif
	return DefaultExitWaitMs;
}

[[nodiscard]] uint32 GetStartWaitMs ()
{
#if FRT_WITH_DEV_TOOLS
	if (const std::shared_ptr<const SToolBridgeTestHooks> hooks = GetTestHooks())
	{
		return hooks->StartWaitMs;
	}
#endif
	return DefaultStartWaitMs;
}

[[nodiscard]] uint32 MillisecondsUntil (FClock::time_point Deadline)
{
	const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(Deadline - FClock::now()).count();
	return left > 0 ? static_cast<uint32>((std::min)(left, static_cast<decltype(left)>(UINT32_MAX - 1u))) : 0u;
}

// An exit code as Windows writes the exception ones (0xC0000005), else in decimal.
[[nodiscard]] FString FormatExitCode (int32 Code)
{
	const uint32 bits = static_cast<uint32>(Code);
	return bits >= 0xC0000000u ? FString::Format("0x{:08X}", bits) : FString::Format("{}", Code);
}

[[nodiscard]] FString JoinLines (const std::vector<FString>& Lines, size_t First = 0u)
{
	FString text;
	for (size_t i = First; i < Lines.size(); ++i)
	{
		if (!text.IsEmpty())
		{
			text += "\n";
		}
		text += Lines[i];
	}
	return text;
}

enum class EProcessState : uint8
{
	Starting,   // a Run or EnsureIdentity is starting it
	Idle,       // said hello; waits for a request
	Busy,       // a Run's request is on it
};


// One process of a bridge.
struct SProcess
{
	uint32 Number = 0u;          // n
	std::filesystem::path Dir;   // p<n>
	FString PipeName;
	std::filesystem::path Exe;   // what it was started as
	std::shared_ptr<platform::IToolPipe> Pipe;
	std::shared_ptr<platform::IToolProcess> Process;
	uint32 ProcessId = 0u;
	std::thread Watcher;   // waits on its exit, then closes the pipe
	std::atomic<bool> bExited { false };
	std::atomic<bool> bStopWatch { false };   // its kill did not end it: the watcher stops waiting (Finalize)
	SToolIdentity Identity;                   // its hello's, with the script hash taken before its spawn
	uint32 Served = 0u;                       // requests it replied to
	EProcessState State = EProcessState::Starting;
	uint64 ConfigEpoch = 0u;   // the configuration it started with
	bool bListed = true;       // in the bridge's list (else its taker finalizes it)
	bool bAborted = false;     // an Abort killed it
	FClock::time_point IdleSince;
	// Its owner's alone (the thread that picked it, then the finalizer).
	std::vector<FString> PendingOut;   // drained lines not yet given to a request
	std::vector<FString> PendingErr;
	std::deque<FString> LastLines;   // its last LastLinesKept lines, both streams
	std::mutex FinalizeMutex;
	bool bFinalized = false;
	std::optional<int32> ExitCode;
	FString CrashReports;   // read before its directory goes (Finalize)

	~SProcess ()
	{
		if (Watcher.joinable())
		{
			// Only a process that was never finalized gets here (a bridge torn down by its own destructor leaks them
			// instead): end it, so the watcher returns - or, when the kill could not end it, stop the watch.
			if (Process)
			{
				Process->Kill();
			}
			bStopWatch.store(true, std::memory_order_release);
			Watcher.join();
		}
	}

	// Whatever the streams produced since the last call: pending for the next request's log, and the last lines.
	void TakeLines ()
	{
		if (!Process)
		{
			return;
		}
		for (const platform::EToolStream stream : { platform::EToolStream::Stdout, platform::EToolStream::Stderr })
		{
			std::vector<FString> lines;
			Process->TakeLines(stream, lines);
			std::vector<FString>& pending = stream == platform::EToolStream::Stdout ? PendingOut : PendingErr;
			for (FString& line : lines)
			{
				LastLines.push_back(line);
				if (LastLines.size() > LastLinesKept)
				{
					LastLines.pop_front();
				}
				pending.push_back(std::move(line));
			}
		}
	}

	/**
	 * After the reply to request Id: the lines up to its marker in both streams. The script writes each marker before its
	 * reply, but the platform drains the streams into the rings on a thread of its own, so the reply can arrive first; a
	 * TakeLines then would miss the request's last lines (a failed export's traceback among them), and the next request's
	 * send would drop them as idle output. So the rings are looked at again every 2 ms (they have no event to wait on) until
	 * both markers are in, the process ended (its last lines are then in), Deadline passes or bAborted says so.
	 */
	template <typename FAborted>
	void TakeRequestLines (uint64 Id, FClock::time_point Deadline, FAborted&& bAborted)
	{
		const FString marker = MakeToolLogMarker(Id);
		const auto hasMarker = [&marker] (const std::vector<FString>& Lines)
		{
			return std::any_of(
				Lines.begin(), Lines.end(),
				[&marker] (const FString& Line) { return Line.View().TrimEnd("\r\n") == marker.View(); });
		};
		for (;;)
		{
			TakeLines();
			if (hasMarker(PendingOut) && hasMarker(PendingErr))
			{
				return;
			}
			if (bExited.load(std::memory_order_acquire) || !Process || !Process->IsRunning())
			{
				if (Process)
				{
					(void)Process->WaitExit(0u);   // ended: this makes its last lines readable
				}
				TakeLines();
				return;
			}
			if (FClock::now() >= Deadline || bAborted())
			{
				return;
			}
			std::this_thread::sleep_for(RequestLogPoll);
		}
	}

	[[nodiscard]] std::vector<FString> GetLastLines (size_t Count) const
	{
		const size_t first = LastLines.size() > Count ? LastLines.size() - Count : 0u;
		return std::vector<FString>(LastLines.begin() + static_cast<std::ptrdiff_t>(first), LastLines.end());
	}
};


using FProcessPtr = std::shared_ptr<SProcess>;

enum class EStart : uint8
{
	Ok,
	Failed,    // a start failure (decision 18)
	Exiting,   // a start failure whose process is ending on its own: its hello refused (SToolBridgeDesc::ReadHello), so it exits
			   // on its pipe's EOF, or its pipe closed before its hello (it is exiting already)
	Aborted,   // an Abort came while it started
};

enum class ESend : uint8
{
	Replied,      // the tool replied (exported or failed)
	Unsendable,   // the request cannot be framed (over ToolFrameMaxBytes): nothing written, the process untouched
	Dead,         // the process was gone before the request was written: restart, no crash counted
	Crashed,      // it ended after the request was written
	TimedOut,     // killed by the timeout
	Broken,       // a protocol error: killed
	Aborted,      // an Abort ended it
};
}


struct CToolBridge::SImpl
{
	explicit SImpl (SToolBridgeDesc InDesc)
		: Desc(std::move(InDesc))
	{}

	SToolBridgeDesc Desc;
	mutable std::mutex Mutex;   // the dispatch lock
	std::condition_variable IdleWake;
	std::mutex CacheMutex;   // serializes this process's identity cache stores
	SToolBridgeConfig Config;
	uint64 ConfigEpoch = 0u;
	std::vector<FProcessPtr> Processes;   // listed: starting, idle, busy
	std::vector<SProcess*> Exiting;       // in Finalize's wait for their exit: an Abort kills them (it ends the wait)


	// Closed by the idle thread, awaiting their exit until Deadline (then killed): the idle thread's own.
	struct SRetiring
	{
		FProcessPtr Process;
		FClock::time_point Deadline;
	};


	std::vector<SRetiring> Retiring;
	uint64 AbortEpoch = 0u;
	uint64 RequestSerial = 0u;
	uint32 ConsecutiveStartFailures = 0u;
	std::optional<FString> StartFailure;
	std::optional<FString> SessionVersion;   // a hello of Config.Exe this session
	SExternalToolCounters Counters;
	std::thread IdleThread;
	uint64 IdleRun = 0u;                      // the running idle thread's number: another one makes it end
	std::atomic<uint32> ActiveCalls { 0u };   // Runs and EnsureIdentity calls inside the bridge now (the destructor's)


	// A Run or EnsureIdentity inside the bridge (ActiveCalls), for the destructor.
	struct SActiveCall
	{
		explicit SActiveCall (SImpl& InBridge)
			: Bridge(InBridge)
		{
			Bridge.ActiveCalls.fetch_add(1u);
		}

		~SActiveCall () { Bridge.ActiveCalls.fetch_sub(1u); }
		SActiveCall (const SActiveCall&) = delete;
		SActiveCall& operator= (const SActiveCall&) = delete;
		SImpl& Bridge;
	};


	// ---- Small helpers (Mutex held where said) ----

	[[nodiscard]] FStringView ToolName () const noexcept { return FStringView(Desc.Info.Name); }

	[[nodiscard]] bool IsAborted (uint64 Epoch) const
	{
		const std::lock_guard lock(Mutex);
		return AbortEpoch != Epoch;
	}

	// The idle thread runs once the bridge had an idle process, until a Shutdown (Mutex held). False when it cannot be made
	// (the system refused a thread): then no process may idle, since nothing would close it.
	[[nodiscard]] bool EnsureIdleThread ()
	{
		if (!IdleThread.joinable())
		{
			try
			{
				IdleThread = std::thread([this, run = IdleRun] { IdleMain(run); });
			}
			catch (const std::system_error& error)
			{
				log::Warning(
					log::Assets, "{}: its idle thread cannot be made ({}); a process that replied is closed at once",
					ToolName(), FString::FromUtf8Lossy(error.what()));
				return false;
			}
		}
		return true;
	}

	// Removes Process from the list (Mutex held); its taker finalizes it.
	void Unlist (const FProcessPtr& Process)
	{
		Process->bListed = false;
		std::erase(Processes, Process);
	}

	// The bridge's directory goes once it holds nothing (Mutex held: no process makes its directory meanwhile).
	void RemoveHostDirectoryIfEmpty ()
	{
		if (!Processes.empty() || Config.DdcRoot.empty())
		{
			return;
		}
		std::error_code ec;
		const std::filesystem::path host = GetHostDirectory(Config.DdcRoot);
		std::filesystem::remove(host, ec);   // only when empty; a failure leaves it (assets ddc gc)
	}

	void CountKill ()
	{
		const std::lock_guard lock(Mutex);
		++Counters.Kills;
	}

	// ---- Ending a process ----

	/**
	 * Ends Process once, whoever calls (Mutex not held): its pipe is closed (the tool reads EOF), the exit is awaited for
	 * ExitWaitMs (0: it is killed at once), a kill counted when bCountKill, its last lines taken, its watcher joined and
	 * its directory deleted (a failure logged and left). A process the kill did not end (the platform's Kill gives up after
	 * 30 s: one stuck in the kernel) is left running with an error naming its id, and its watcher is stopped, so the join
	 * returns within ExitWatchSliceMs: no caller waits on it for good.
	 */
	void Finalize (SProcess& Process, uint32 ExitWaitMs, bool bCountKill)
	{
		const std::lock_guard finalizeLock(Process.FinalizeMutex);
		if (Process.bFinalized)
		{
			return;
		}
		Process.bFinalized = true;
		if (Process.Pipe)
		{
			Process.Pipe->Close();
		}
		if (Process.Process)
		{
			std::optional<int32> code;
			if (ExitWaitMs > 0u)
			{
				// Listed as exiting while it waits, so an Abort ends the wait at once (a hard cancel never waits for a
				// process that ignores EOF, whoever is finalizing it).
				{
					const std::lock_guard lock(Mutex);
					Exiting.push_back(&Process);
				}
				code = Process.Process->WaitExit(ExitWaitMs);
				const std::lock_guard lock(Mutex);
				std::erase(Exiting, &Process);
			}
			else
			{
				code = Process.Process->WaitExit(0u);
			}
			if (!code)
			{
				Process.Process->Kill();
				if (bCountKill)
				{
					CountKill();
				}
				code = Process.Process->WaitExit(0u);
			}
			if (!code && Process.Process->IsRunning())
			{
				// The kill gave up: the system did not end it (stuck in the kernel: an I/O that cannot be cancelled, a hung
				// driver). Nothing waits on it any more: its watcher stops, and its platform object is kept for good - its
				// destructor would kill and wait again, another 30 s wherever its last reference goes (in the idle thread,
				// under the dispatch lock). Its job ends it with this host, if the system ever lets it go.
				log::Error(
					log::Assets,
					"{}: its process {} did not end when it was killed (stuck in the system); it is left running and the "
					"bridge goes on without it",
					ToolName(), Process.ProcessId);
				Process.bStopWatch.store(true, std::memory_order_release);
				new std::shared_ptr<platform::IToolProcess>(Process.Process);   // leaked on purpose (see above)
			}
			Process.ExitCode = code;
			Process.TakeLines();
		}
		Process.CrashReports = ReadCrashReports(Process);
		if (Process.Watcher.joinable())
		{
			Process.Watcher.join();
		}
		if (!Process.Dir.empty())
		{
			FString error;
			if (!platform::RemoveTree(Process.Dir, &error))
			{
				log::Warning(
					log::Assets,
					"{}: the directory of its process {} could not be deleted, and is left for assets ddc gc: {}",
					ToolName(), FString::FromPath(Process.Dir), error);
			}
		}
		const std::lock_guard lock(Mutex);
		RemoveHostDirectoryIfEmpty();
	}

	// The process's crash reports (Blender's "<file>.crash.txt" in its temporary folder): their first lines each.
	[[nodiscard]] FString ReadCrashReports (const SProcess& Process) const
	{
		FString text;
		std::error_code ec;
		const std::filesystem::path temp = Process.Dir / "temp";
		const auto flags = std::filesystem::directory_options::skip_permission_denied;
		for (std::filesystem::recursive_directory_iterator it(temp, flags, ec), end; !ec && it != end; it.increment(ec))
		{
			if (it.depth() > 1)
			{
				it.disable_recursion_pending();
			}
			const FString name = FString::FromPath(it->path().filename());
			if (!it->is_regular_file(ec) || !name.View().EndsWith<ESearchCase::IgnoreCase>(".crash.txt"))
			{
				continue;
			}
			const std::optional<FString> report = platform::ReadFileText(it->path());
			if (!report)
			{
				continue;
			}
			std::vector<FString> lines;
			for (FStringView rest = report->View(); !rest.IsEmpty() && lines.size() < CrashReportLines;)
			{
				lines.emplace_back(rest.ConsumeToken('\n').TrimEnd("\r"));
			}
			text.AppendFormat("\n{} (its first {} lines):\n{}", name, lines.size(), JoinLines(lines));
		}
		return text;
	}

	// Why Process ended, with its last lines (and crash reports): a crash's or a hang's text.
	[[nodiscard]] FString DescribeEnd (const SProcess& Process, FStringView What) const
	{
		FString text = FString::Format("{} process {} {}", ToolName(), Process.ProcessId, What);
		if (Process.ExitCode)
		{
			text.AppendFormat(" (exit code {})", FormatExitCode(*Process.ExitCode));
		}
		const std::vector<FString> lines = Process.GetLastLines(LastLinesKept);
		if (lines.empty())
		{
			text += "; it wrote nothing";
		}
		else
		{
			text.AppendFormat("; its last {} lines:\n{}", lines.size(), JoinLines(lines));
		}
		text += Process.CrashReports;
		return text;
	}

	// ---- Starting a process ----

	/**
	 * Starts Process (its taker's; Starting): directories, pipe, script hash, spawn, watcher, connect, hello. Ok: it said
	 * a hello the tool accepts, and Process.Identity is its identity. Failed: OutWhy says why (it is finalized). Exiting:
	 * a failure too, of a process that ends on its own - its hello one the tool refused (ReadHello: OutWhy says why), so it
	 * exits on its pipe's EOF, or its pipe closed before its hello (the tool is exiting: a Python error before the hello, a
	 * process still running its exit) - so it is finalized with the exit wait. Aborted: an Abort came (it is finalized).
	 */
	EStart Start (SProcess& Process, uint64 Epoch, FString& OutWhy)
	{
		SToolBridgeConfig config;
		{
			const std::lock_guard lock(Mutex);
			if (AbortEpoch != Epoch)
			{
				return EStart::Aborted;   // an Abort came while the request waited (for an old process's exit): nothing starts
			}
			config = Config;
			Process.ConfigEpoch = ConfigEpoch;
			Process.Number = NextProcessNumber.fetch_add(1u, std::memory_order_relaxed) + 1u;
			Process.Exe = config.Exe;
			Process.Dir = GetHostDirectory(config.DdcRoot) / FString::Format("p{}", Process.Number).ToPath();
			// Made under the lock, so the bridge's directory is never removed between its parent and its p<n>.
			for (const char* sub : { "temp", "user", "export" })
			{
				std::error_code ec;
				std::filesystem::create_directories(Process.Dir / sub, ec);
				if (ec)
				{
					OutWhy = FString::Format(
						"its directory {} cannot be made: {}", FString::FromPath(Process.Dir / sub),
						FString::FromUtf8Lossy(ec.message()));
					return EStart::Failed;
				}
			}
		}
		Process.PipeName =
			FString::Format("\\\\.\\pipe\\frt-{}-{}-{}", platform::GetCurrentProcessId(), Desc.PipeTag, Process.Number);
		FString error;
		std::unique_ptr<platform::IToolPipe> pipe = platform::CreateToolPipe(Process.PipeName, &error);
		if (!pipe)
		{
			OutWhy = FString::Format("its pipe {} cannot be made: {}", Process.PipeName, error);
			return EStart::Failed;
		}
		{
			const std::lock_guard lock(Mutex);   // an Abort reads it under the lock
			Process.Pipe = std::move(pipe);
		}

		// The script's hash right before the spawn: what this process reads (decision 16).
		if (!Desc.Script.empty())
		{
			const std::optional<std::vector<uint8>> script = platform::ReadFileBytes(Desc.Script);
			if (!script)
			{
				OutWhy = FString::Format("its script {} cannot be read", FString::FromPath(Desc.Script));
				return EStart::Failed;
			}
			Process.Identity.ScriptHash = hash::HashContent(*script);
		}
		Process.Identity.Exe = FString::FromPath(config.Exe, EPathStyle::Generic);
		Process.Identity.BridgeVersion = Desc.BridgeVersion;

		const SToolLaunch launch { config.Exe, Desc.Script, Process.PipeName, Process.Dir };
		platform::SToolProcessDesc desc;
		desc.Executable = config.Exe;
		desc.Arguments = config.PrependArguments;
		if (Desc.MakeArguments != nullptr)
		{
			for (FString& argument : Desc.MakeArguments(launch))
			{
				desc.Arguments.push_back(std::move(argument));
			}
		}
		desc.WorkingDir = Process.Dir;
		desc.UnsetEnvironment = Desc.UnsetEnvironment;
		if (Desc.MakeEnvironment != nullptr)
		{
			desc.SetEnvironment = Desc.MakeEnvironment(launch);
		}
		desc.TempDir = Process.Dir / "temp";
		desc.OutputLines = OutputLines;
		std::unique_ptr<platform::IToolProcess> process = platform::SpawnToolProcess(desc, &error);
		if (!process)
		{
			OutWhy = error.IsEmpty() ? FString("it cannot be started") : std::move(error);
			return EStart::Failed;
		}
#if FRT_WITH_DEV_TOOLS
		if (const std::shared_ptr<const SToolBridgeTestHooks> hooks = GetTestHooks(); hooks && hooks->WrapProcess)
		{
			process = hooks->WrapProcess(std::move(process));
		}
#endif
		bool bAborted = false;
		{
			const std::lock_guard lock(Mutex);
			++Counters.Starts;
			Process.Process = std::move(process);
			Process.ProcessId = Process.Process->GetId();
			bAborted = AbortEpoch != Epoch;
		}
		if (bAborted)
		{
			// Killed (and the kill counted) once, by the Finalize its taker runs on Aborted: a kill here too tried a process the
			// system cannot end twice, 30 s each, and counted it twice.
			return EStart::Aborted;
		}
		// The exit watcher: an exit ends every wait on the pipe at once, the connect's included. A thread the system refuses
		// is a start failure (the process is killed as one), never an exception through the worker. It waits in slices so that
		// a Finalize whose kill did not end the process can stop it (bStopWatch): then it returns, the exit never seen.
		try
		{
			Process.Watcher = std::thread([this, owner = &Process, process = Process.Process, pipe = Process.Pipe]
			{
				platform::ConfigureThread(
					FString::Format("FRT Tool Watch {}", process->GetId()), platform::EThreadPriority::Normal);
				// An exit seen without its code (WaitExit nullopt from a process no longer running: the code could not be read, the
				// wait itself failed) is an exit too: no Finalize stops a watch for a process that is not running.
				while (!process->WaitExit(ExitWatchSliceMs) && process->IsRunning())
				{
					if (owner->bStopWatch.load(std::memory_order_acquire))
					{
						return;
					}
				}
				owner->bExited.store(true, std::memory_order_release);
				pipe->Close();
				{
					const std::lock_guard lock(Mutex);
				}
				IdleWake.notify_all();
			});
		}
		catch (const std::system_error& error)
		{
			OutWhy =
				FString::Format("its exit watcher thread cannot be made: {}", FString::FromUtf8Lossy(error.what()));
			return EStart::Failed;
		}
#if FRT_WITH_DEV_TOOLS
		if (const std::shared_ptr<const SToolBridgeTestHooks> hooks = GetTestHooks(); hooks && hooks->OnSpawned)
		{
			hooks->OnSpawned(Process.ProcessId, Process.PipeName);
		}
#endif

		// The connect: only the spawned process may be the client; another one is refused, and the wait goes on.
		const uint32 startWaitMs = GetStartWaitMs();
		const FClock::time_point connectDeadline = FClock::now() + std::chrono::milliseconds(startWaitMs);
		for (;;)
		{
			if (Process.Pipe->WaitForClient(Process.ProcessId, MillisecondsUntil(connectDeadline)))
			{
				break;
			}
			if (IsAborted(Epoch))
			{
				return EStart::Aborted;
			}
			if (Process.bExited.load(std::memory_order_acquire) || !Process.Process->IsRunning())
			{
				OutWhy = "it ended before it connected to its pipe";
				return EStart::Failed;
			}
			if (FClock::now() >= connectDeadline)
			{
				OutWhy = FString::Format("it did not connect to its pipe within {} s", startWaitMs / 1000u);
				return EStart::Failed;
			}
		}

		// The hello.
		FString json;
		const EToolFrameRead read = ReadToolFrame(*Process.Pipe, startWaitMs, json);
		if (read != EToolFrameRead::Ok)
		{
			if (IsAborted(Epoch))
			{
				return EStart::Aborted;
			}
			OutWhy = read == EToolFrameRead::Timeout
					? FString::Format("it said no hello within {} s", startWaitMs / 1000u)
				: read == EToolFrameRead::TooLarge
					? FString("its hello's frame is empty or over 64 MiB (a protocol error)")
				: FString("it ended before its hello");
			// Its end of the pipe closed (EOF; the watcher's close of an exited one reads the same): the tool is ending on its own
			// - frt_export.py's pipe closes when an error before its hello unwinds, and Blender then runs its own exit - so it gets
			// the exit wait, not a kill. A timeout, an oversized frame or a pipe error says nothing of an exit: those are killed.
			return read == EToolFrameRead::Closed ? EStart::Exiting : EStart::Failed;
		}
		SToolHello hello;
		if (!ParseToolHello(json.View(), hello, error))
		{
			OutWhy = FString::Format("its hello is not one (a protocol error): {}", error);
			return EStart::Failed;
		}
		FString version;
		if (Desc.ReadHello != nullptr && !Desc.ReadHello(hello, version, error))
		{
			OutWhy = std::move(error);
			return EStart::Exiting;
		}
		Process.Identity.Version = std::move(version);
		StoreIdentity(Process, config);
		return EStart::Ok;
	}

	// A hello's version: the session's for the configured executable, and the identity cache's when it differs there.
	void StoreIdentity (const SProcess& Process, const SToolBridgeConfig& StartedWith)
	{
		{
			const std::lock_guard lock(Mutex);
			if (Process.ConfigEpoch == ConfigEpoch)
			{
				SessionVersion = Process.Identity.Version;
			}
		}
		if (!StartedWith.CacheKey || StartedWith.DdcRoot.empty() || Process.Identity.Version.IsEmpty())
		{
			return;
		}
		const std::lock_guard cacheLock(CacheMutex);
		const std::filesystem::path cache = GetToolIdentityCachePath(StartedWith.DdcRoot);
		if (FindToolIdentity(cache, *StartedWith.CacheKey) != std::optional<FString>(Process.Identity.Version))
		{
			FString error;
			if (!StoreToolIdentity(cache, *StartedWith.CacheKey, Process.Identity.Version, &error))
			{
				log::Warning(
					log::Assets, "{}: the identity cache {} could not be written: {}", ToolName(),
					FString::FromPath(cache), error);
			}
		}
	}

	/**
	 * A start, and decision 18's one retry of a failed one (Process becomes the retry's). Ok: Process (the caller's,
	 * Starting) runs and said hello. Failed: the second consecutive start failure - the tool is unavailable for the session,
	 * and OutWhy says why - or this request's own second one (the bridge's other requests' starts may have succeeded in
	 * between: one request never starts more than two processes), or another request made the tool unavailable meanwhile
	 * (nothing more is started). Aborted: an Abort came (no start failure counted).
	 */
	EStart StartWithRetry (FProcessPtr& Process, uint64 Epoch, FString& OutWhy)
	{
		for (uint32 attempt = 1u;; ++attempt)
		{
			{
				const std::lock_guard lock(Mutex);
				if (StartFailure)
				{
					// Another request's two failures made the tool unavailable since this one looked: start nothing more.
					if (Process->bListed)
					{
						Unlist(Process);
					}
					OutWhy = *StartFailure;
					return EStart::Failed;
				}
			}
			FString why;
			const EStart start = Start(*Process, Epoch, why);
			if (start == EStart::Ok)
			{
				const std::lock_guard lock(Mutex);
				if (Process->ConfigEpoch == ConfigEpoch)
				{
					ConsecutiveStartFailures = 0u;
				}
				return EStart::Ok;
			}
			{
				const std::lock_guard lock(Mutex);
				if (Process->bListed)
				{
					Unlist(Process);
				}
			}
			// A tool that ends on its own - a refused hello's exits on EOF, one whose pipe closed before its hello is exiting - gets
			// the exit wait (a kill, counted, only past it); any other failed start is killed at once - a tool that never
			// connected, said no hello in time or broke the protocol cannot be trusted to read the EOF - and the kill counted.
			Finalize(*Process, start == EStart::Exiting ? GetExitWaitMs() : 0u, true);
			if (start == EStart::Aborted)
			{
				return EStart::Aborted;
			}
			FString reason = FString::Format(
				"{} at {} could not start: {}", ToolName(), FString::FromPath(Process->Exe, EPathStyle::Generic), why);
			if (const std::vector<FString> lines = Process->GetLastLines(StartFailureLines); !lines.empty())
			{
				reason.AppendFormat("; its last lines:\n{}", JoinLines(lines));
			}
			const std::lock_guard lock(Mutex);
			++Counters.StartFailures;
			// A start of a configuration that a Configure replaced while it ran says nothing of the new one: it counts toward
			// no unavailability (the Configure began the count again).
			const bool bCurrent = Process->ConfigEpoch == ConfigEpoch;
			if (bCurrent)
			{
				++ConsecutiveStartFailures;
			}
			if (AbortEpoch != Epoch)
			{
				return EStart::Aborted;
			}
			if (bCurrent && ConsecutiveStartFailures >= 2u)
			{
				// The tool is unavailable for the session (decision 18) until a Configure tries again.
				StartFailure = reason;
				OutWhy = std::move(reason);
				return EStart::Failed;
			}
			if (attempt >= 2u)
			{
				OutWhy = std::move(reason);   // this request's one retry failed too (another request's start succeeded between)
				return EStart::Failed;
			}
			// The one retry: a fresh process in the same place in the list.
			log::Warning(log::Assets, "{}", reason);
			auto next = std::make_shared<SProcess>();
			next->State = EProcessState::Starting;
			Processes.push_back(next);
			Process = std::move(next);
		}
	}

	// The tool's script's hash now (nullopt: no script, or it cannot be read - then no process is stale for it).
	[[nodiscard]] std::optional<hash::SContentHash> HashScript () const
	{
		if (Desc.Script.empty())
		{
			return std::nullopt;
		}
		const std::optional<std::vector<uint8>> script = platform::ReadFileBytes(Desc.Script);
		return script ? std::optional<hash::SContentHash>(hash::HashContent(*script)) : std::nullopt;
	}

	// ---- Picking a process ----

	enum class EPick : uint8
	{
		Idle,    // an idle process, now the caller's (Busy)
		Start,   // a new one to start, the caller's (Starting)
		Busy,    // every process is busy: the never-queue invariant broken
	};

	/**
	 * Picks for a request (Mutex held): an idle process (one that served nothing for bFresh), else a new one while fewer
	 * than Processes run - for bFresh, an idle one that served is taken out for it (OutClose). Idle processes that exited
	 * or went stale - another configuration, or a script that is no longer ScriptHash (the process read the script at its
	 * start, decision 16) - are taken out too (OutDead: replaced, no crash counted).
	 */
	EPick Pick (
		bool bFresh,
		bool bIdentityOnly,
		const std::optional<hash::SContentHash>& ScriptHash,
		FProcessPtr& Out,
		std::vector<FProcessPtr>& OutDead)
	{
		const auto isCurrent = [this, &ScriptHash] (const SProcess& Process)
		{
			return Process.ConfigEpoch == ConfigEpoch
				&& (!ScriptHash || Process.State == EProcessState::Starting
					|| Process.Identity.ScriptHash == *ScriptHash);
		};
		for (size_t i = 0u; i < Processes.size();)
		{
			const FProcessPtr& process = Processes[i];
			if (process->State == EProcessState::Idle
				&& (process->bExited.load(std::memory_order_acquire) || !isCurrent(*process)))
			{
				OutDead.push_back(process);
				Unlist(OutDead.back());
				continue;
			}
			++i;
		}
		if (bIdentityOnly)
		{
			for (const FProcessPtr& process : Processes)
			{
				if (process->State != EProcessState::Starting && isCurrent(*process))
				{
					Out = process;
					return EPick::Idle;   // a running process's identity: no start
				}
			}
		}
		for (const FProcessPtr& process : Processes)
		{
			if (process->State == EProcessState::Idle && (!bFresh || process->Served == 0u))
			{
				process->State = EProcessState::Busy;
				Out = process;
				return EPick::Idle;
			}
		}
		const uint32 limit = (std::max)(Config.Processes, 1u);
		if (Processes.size() >= limit && bFresh)
		{
			const auto served = std::find_if(
				Processes.begin(), Processes.end(),
				[] (const FProcessPtr& Process) { return Process->State == EProcessState::Idle; });
			if (served != Processes.end())
			{
				OutDead.push_back(*served);
				Unlist(OutDead.back());
			}
		}
		if (Processes.size() >= limit)
		{
			return EPick::Busy;
		}
		Out = std::make_shared<SProcess>();
		Out->State = EProcessState::Starting;
		Processes.push_back(Out);
		return EPick::Start;
	}

	// The busy bridge's answer (decision 14): a programming error.
	[[nodiscard]] FString DescribeBusy () const
	{
		return FString::Format(
			"{} is busy: more than one build service uses it (every one of its {} processes serves a request)",
			ToolName(), (std::max)(Config.Processes, 1u));
	}

	// A process the caller took and is done with goes back to the list idle, or is finalized when it was taken out,
	// went stale or was aborted meanwhile.
	void Release (const FProcessPtr& Process, bool bServed)
	{
		bool bEnd = false;
		{
			const std::lock_guard lock(Mutex);
			if (bServed)
			{
				++Process->Served;
			}
			bEnd = !Process->bListed || Process->bAborted || Process->ConfigEpoch != ConfigEpoch
				|| Process->bExited.load(std::memory_order_acquire) || !EnsureIdleThread();
			if (bEnd)
			{
				if (Process->bListed)
				{
					Unlist(Process);
				}
			}
			else
			{
				Process->State = EProcessState::Idle;
				Process->IdleSince = FClock::now();
			}
		}
		IdleWake.notify_all();
		if (bEnd)
		{
			Finalize(*Process, GetExitWaitMs(), true);
		}
	}

	// ---- One request on one process ----

	ESend Send (
		SProcess& Process,
		const SToolRequest& Request,
		uint64 Epoch,
		bool bFirstSend,
		SToolReply& OutReply,
		std::filesystem::path& OutDir,
		FString& OutWhy)
	{
#if FRT_WITH_DEV_TOOLS
		if (const std::shared_ptr<const SToolBridgeTestHooks> hooks = GetTestHooks(); hooks && hooks->OnBeforeSend)
		{
			hooks->OnBeforeSend(Process.ProcessId);
		}
#endif
		if (Process.bExited.load(std::memory_order_acquire) || !Process.Process->IsRunning())
		{
			return ESend::Dead;
		}
		uint64 serial = 0u;
		{
			const std::lock_guard lock(Mutex);
			serial = ++RequestSerial;
		}
		OutDir = Process.Dir / "export" / FString::Format("{}", serial).ToPath();
		{
			std::error_code ec;
			std::filesystem::remove_all(OutDir, ec);
			std::filesystem::create_directories(OutDir, ec);
			if (ec)
			{
				OutWhy = FString::Format(
					"the export directory {} cannot be made: {}", FString::FromPath(OutDir),
					FString::FromUtf8Lossy(ec.message()));
				return ESend::Broken;
			}
		}
		SToolExportMessage message;
		message.Id = serial;
		message.Source = Request.Source;
		message.OutDir = FString::FromPath(OutDir);
		message.Settings = Request.Settings;
#if FRT_WITH_DEV_TOOLS
		// Decision 18's tests (dev builds only): a crash only on the request's first send, so its retry is served.
		message.DelayMs = Request.DebugDelayMs;
		message.bCrash = Request.bDebugCrash && bFirstSend;
#else
		(void)bFirstSend;
#endif
		const FString frame = WriteToolExport(message);
		if (frame.IsEmpty() || frame.Len() > ToolFrameMaxBytes)
		{
			// The bridge's own limit, not the process's fault: nothing is written, and the process serves the next request.
			std::error_code ec;
			std::filesystem::remove_all(OutDir, ec);
			OutWhy = FString::Format(
				"{}'s request for {} is {} bytes, over the pipe protocol's {} MiB frame: it was not sent", ToolName(),
				Request.Source, frame.Len(), ToolFrameMaxBytes / (1024u * 1024u));
			return ESend::Unsendable;
		}
		Process.TakeLines();   // what it said while idle is no request's
		Process.PendingOut.clear();
		Process.PendingErr.clear();
		if (!WriteToolFrame(*Process.Pipe, frame.View()))
		{
			return IsAborted(Epoch) ? ESend::Aborted : ESend::Dead;
		}
		uint32 timeoutMs = 0u;
		{
			const std::lock_guard lock(Mutex);
			timeoutMs = Config.TimeoutMs;
		}
		FString json;
		const EToolFrameRead read = ReadToolFrame(*Process.Pipe, timeoutMs, json);
		if (read == EToolFrameRead::Ok)
		{
			FString error;
			if (ParseToolReply(json.View(), serial, OutReply, error))
			{
				return ESend::Replied;
			}
			OutWhy = FString::Format("its reply is not one (a protocol error): {}", error);
			return ESend::Broken;
		}
		if (IsAborted(Epoch))
		{
			return ESend::Aborted;
		}
		switch (read)
		{
			case EToolFrameRead::Timeout: return ESend::TimedOut;
			case EToolFrameRead::TooLarge:
				OutWhy = "its reply's frame is empty or over 64 MiB (a protocol error)";
				return ESend::Broken;
			default: return ESend::Crashed;
		}
	}

	// ---- The idle thread ----

	void IdleMain (uint64 Run)
	{
		platform::ConfigureThread(
			FString::Format("FRT Tool Idle {}", ToolName()), platform::EThreadPriority::BelowNormal);
		std::unique_lock lock(Mutex);
		while (IdleRun == Run)
		{
			const FClock::time_point now = FClock::now();
			const auto idleFor = std::chrono::milliseconds(Config.IdleExitMs);
			std::vector<FProcessPtr> ended;     // exited, or past their exit wait: finalized now
			std::vector<FProcessPtr> closing;   // idle and stale, or idle past IdleExitMs: closed now
			bool bExpired = false;
			for (const FProcessPtr& process : Processes)
			{
				if (process->State != EProcessState::Idle)
				{
					continue;
				}
				if (process->bExited.load(std::memory_order_acquire))
				{
					ended.push_back(process);
				}
				else if (process->ConfigEpoch != ConfigEpoch)
				{
					closing.push_back(process);
				}
				else if (now - process->IdleSince >= idleFor)
				{
					closing.push_back(process);
					bExpired = true;
				}
			}
#if FRT_WITH_DEV_TOOLS
			if (bExpired)
			{
				if (const std::shared_ptr<const SToolBridgeTestHooks> hooks = GetTestHooks();
					hooks && hooks->OnIdleClose)
				{
					hooks->OnIdleClose();   // under the dispatch lock: a request made here waits, then starts a new process
				}
			}
#else
			(void)bExpired;
#endif
			// Each closed process's exit wait runs from its own close, and the thread never blocks on one: it is woken by the
			// process's exit (its watcher) or its deadline, so one that ignores EOF holds no other process's close or kill.
			const FClock::time_point exitDeadline = now + std::chrono::milliseconds(GetExitWaitMs());
			for (const FProcessPtr& process : closing)
			{
				process->Pipe->Close();   // under the dispatch lock (decision 18): the tool reads EOF and exits
				Unlist(process);
				Retiring.push_back(SRetiring { process, exitDeadline });
			}
			for (const FProcessPtr& process : ended)
			{
				Unlist(process);
			}
			for (size_t i = 0u; i < Retiring.size();)
			{
				if (Retiring[i].Process->bExited.load(std::memory_order_acquire) || now >= Retiring[i].Deadline)
				{
					ended.push_back(std::move(Retiring[i].Process));
					Retiring.erase(Retiring.begin() + static_cast<std::ptrdiff_t>(i));
					continue;
				}
				++i;
			}
			if (!ended.empty())
			{
				lock.unlock();
				for (const FProcessPtr& process : ended)
				{
					Finalize(*process, 0u, true);   // exited: its code and lines; past its exit wait: killed (a kill counted)
				}
				lock.lock();
				continue;
			}
			std::optional<FClock::time_point> next;
			for (const FProcessPtr& process : Processes)
			{
				if (process->State == EProcessState::Idle)
				{
					const FClock::time_point due = process->IdleSince + idleFor;
					next = next ? (std::min)(*next, due) : due;
				}
			}
			for (const SRetiring& retiring : Retiring)
			{
				next = next ? (std::min)(*next, retiring.Deadline) : retiring.Deadline;
			}
			if (next)
			{
				IdleWake.wait_until(lock, *next);
			}
			else
			{
				IdleWake.wait(lock);
			}
		}
	}
};


// ---------------- CToolBridge ----------------

CToolBridge::CToolBridge (SToolBridgeDesc Desc)
	: Impl(std::make_shared<SImpl>(std::move(Desc)))
{}

CToolBridge::~CToolBridge ()
{
	/*
	 * No Shutdown (decision 14): never join or wait. Core is a DLL in dev builds, and this may run at its detach, under the
	 * loader lock, after ExitProcess ended every other thread wherever it was: a worker inside its wait for a reply (holding
	 * that pipe's lock, so a Close of the pipe would wait for it for ever), a watcher inside its Close, any thread holding
	 * the dispatch lock. So the dispatch lock is taken only if it is free; only idle processes' pipes are closed - no thread
	 * uses them, and one that exited is skipped, since its watcher may be closing it - and the tools exit on that EOF;
	 * starting and busy processes are left to their kill-on-close jobs, which end with this process. Nothing is detached
	 * and nothing destroyed: the state is leaked, so each thread keeps its one owner (the idle thread, a process's
	 * watcher, a Run that finalizes what it took) and goes on, if it still runs, on valid state.
	 */
	SImpl& s = *Impl;
	std::unique_lock lock(s.Mutex, std::try_to_lock);
	if (!lock.owns_lock())
	{
		new std::shared_ptr<SImpl>(Impl);   // a thread holds the dispatch lock (or held it when it was ended): touch nothing
		return;
	}
	if (s.Processes.empty() && s.Retiring.empty() && s.Exiting.empty() && !s.IdleThread.joinable()
		&& s.ActiveCalls.load() == 0u)
	{
		return;   // nothing runs: a bridge that was shut down, or never ran
	}
#if FRT_WITH_DEV_TOOLS
	const size_t processes = s.Processes.size() + s.Retiring.size();
#endif
	for (const FProcessPtr& process : s.Processes)
	{
		if (process->State == EProcessState::Idle && process->Pipe && !process->bExited.load(std::memory_order_acquire))
		{
			process->Pipe->Close();
		}
	}
	lock.unlock();
	new std::shared_ptr<SImpl>(Impl);   // leaked on purpose: the bridge's threads may still run on it
#if FRT_WITH_DEV_TOOLS
	log::Error(
		log::Assets, "{}: the tool bridge was destroyed without Shutdown; its {} processes are left to their jobs",
		s.ToolName(), processes);
#endif
}

const SToolBridgeDesc& CToolBridge::GetDesc () const noexcept
{
	return Impl->Desc;
}

void CToolBridge::Configure (const SToolBridgeConfig& Config)
{
	SImpl& s = *Impl;
	{
		const std::lock_guard lock(s.Mutex);
		if (s.Config == Config)
		{
			return;
		}
		const bool bRestart = s.Config.Exe != Config.Exe || s.Config.PrependArguments != Config.PrependArguments
			|| s.Config.DdcRoot != Config.DdcRoot || s.Config.CacheKey != Config.CacheKey;
		if (bRestart)
		{
			++s.ConfigEpoch;   // every running process is stale: closed once idle
			s.SessionVersion.reset();
			s.StartFailure.reset();
			s.ConsecutiveStartFailures = 0u;
		}
		s.Config = Config;
	}
	s.IdleWake.notify_all();
}

SToolBridgeConfig CToolBridge::GetConfig () const
{
	const std::lock_guard lock(Impl->Mutex);
	return Impl->Config;
}

std::optional<FString> CToolBridge::GetSessionVersion () const
{
	const std::lock_guard lock(Impl->Mutex);
	return Impl->SessionVersion;
}

std::optional<FString> CToolBridge::GetStartFailure () const
{
	const std::lock_guard lock(Impl->Mutex);
	return Impl->StartFailure;
}

void CToolBridge::ClearStartFailure ()
{
	const std::lock_guard lock(Impl->Mutex);
	Impl->StartFailure.reset();
	Impl->ConsecutiveStartFailures = 0u;
}

bool CToolBridge::EnsureIdentity (SToolIdentity& Out, FString& OutReason)
{
	SImpl& s = *Impl;
	const SImpl::SActiveCall active(s);
#if FRT_WITH_DEV_TOOLS
	if (const std::shared_ptr<const SToolBridgeTestHooks> hooks = GetTestHooks(); hooks && hooks->OnRunEntered)
	{
		hooks->OnRunEntered();
	}
#endif
	FProcessPtr process;
	std::vector<FProcessPtr> dead;
	uint64 epoch = 0u;
	SImpl::EPick pick = SImpl::EPick::Busy;
	const std::optional<hash::SContentHash> scriptHash = s.HashScript();
	{
		const std::lock_guard lock(s.Mutex);
		epoch = s.AbortEpoch;
		if (s.StartFailure)
		{
			OutReason = *s.StartFailure;
			return false;
		}
		if (s.Config.Exe.empty() || s.Config.DdcRoot.empty())
		{
			OutReason = s.Config.Exe.empty()
				? FString::Format("{} was not located", s.ToolName())
				: FString::Format(
					"{} cannot start: no scratch directory (the host configured no DDC root)", s.ToolName());
			return false;
		}
		pick = s.Pick(false, true, scriptHash, process, dead);
		if (pick == SImpl::EPick::Idle)
		{
			Out = process->Identity;
		}
	}
	for (const FProcessPtr& gone : dead)
	{
		s.Finalize(*gone, GetExitWaitMs(), true);
	}
	if (pick == SImpl::EPick::Idle)
	{
		return true;
	}
	if (pick == SImpl::EPick::Busy)
	{
		OutReason = s.DescribeBusy();
		return false;
	}
	FString why;
	const EStart start = s.StartWithRetry(process, epoch, why);
	if (start != EStart::Ok)
	{
		OutReason = start == EStart::Aborted ? FString() : std::move(why);
		return false;
	}
	Out = process->Identity;
	s.Release(process, false);   // an Abort that came meanwhile ended it: Release finalizes it
	if (s.IsAborted(epoch))
	{
		OutReason.Clear();
		return false;   // the hard cancel ended the start: no start failure, the tool stays available
	}
	return true;
}

EBuildResult CToolBridge::Run (const SToolRequest& Request, SToolResult& Out)
{
	SImpl& s = *Impl;
	const SImpl::SActiveCall active(s);
	Out = SToolResult {};
#if FRT_WITH_DEV_TOOLS
	if (const std::shared_ptr<const SToolBridgeTestHooks> hooks = GetTestHooks(); hooks && hooks->OnRunEntered)
	{
		hooks->OnRunEntered();
	}
#endif
	uint64 epoch = 0u;
	{
		const std::lock_guard lock(s.Mutex);
		epoch = s.AbortEpoch;
		if (s.StartFailure)
		{
			Out.Log = *s.StartFailure;
			return EBuildResult::Failed;
		}
		if (s.Config.Exe.empty())
		{
			Out.Log = FString::Format("{} was not located", s.ToolName());
			return EBuildResult::Failed;
		}
		if (s.Config.DdcRoot.empty())
		{
			Out.Log = FString::Format(
				"{} cannot run: no scratch directory (the host configured no DDC root for its process and export "
				"directories)",
				s.ToolName());
			return EBuildResult::Failed;
		}
	}

	const std::optional<hash::SContentHash> scriptHash = s.HashScript();   // a process that read another script is stale
	std::vector<FString> crashes;                                          // each process's text that ended after the request was written to it
	std::vector<FString> deadEnds;                                         // each process's text found ended before the request was written
	FString warmUpNote;                                                    // the answer's log says that a warm-up export came first (decision 24)
	bool bFirstSend = true;
	for (;;)
	{
		FProcessPtr process;
		std::vector<FProcessPtr> dead;
		SImpl::EPick pick = SImpl::EPick::Busy;
		{
			const std::lock_guard lock(s.Mutex);
			if (s.AbortEpoch != epoch)
			{
				return EBuildResult::Cancelled;
			}
			pick = s.Pick(Request.bFreshProcess || !bFirstSend, false, scriptHash, process, dead);   // a retry's process is fresh too
		}
		for (const FProcessPtr& gone : dead)
		{
			s.Finalize(*gone, GetExitWaitMs(), true);
		}
		if (pick == SImpl::EPick::Busy)
		{
			// The bridge never queues (decision 14): one build service per process runs tool steps, and its admission is the
			// only queue. Reaching this is a programming error.
			frt_assert(!"CToolBridge::Run: every process of the tool is busy - more than one build service uses it");
			Out.Log = s.DescribeBusy();
			return EBuildResult::Failed;
		}
		if (pick == SImpl::EPick::Start)
		{
			FString why;
			const EStart start = s.StartWithRetry(process, epoch, why);
			if (start == EStart::Aborted)
			{
				return EBuildResult::Cancelled;
			}
			if (start == EStart::Failed)
			{
				Out.Log = std::move(why);
				return EBuildResult::Failed;
			}
			{
				const std::lock_guard lock(s.Mutex);
				process->State = EProcessState::Busy;
			}
		}

		// Decision 24's warm-up (SToolRequest::bWarmUpIfFresh): on a process that has served nothing - just started, or idle
		// since its start for an identity's hello - the request is sent once first and that reply is dropped, then sent again
		// on the same process, so the answer is that process's second export. Each send keeps every rule a send has: the
		// abort checks and the wait for its log's markers. A crash during the warm-up is a crash of the request: retried once
		// in a fresh process, which warms up again (it has served nothing either); a second crash, in either of its exports,
		// fails the request with bCrashed. So is a process found gone at the second send, after its warm-up's reply: it ended
		// while it served this request (it exported its source), not while idle - the dead-before-write rule is for a process
		// no request was written to - and whether its end shows before the second write (Dead) or after it (Crashed) is
		// timing alone, so both are the request's crash.
		bool bWarmUp = false;
		bool bEndedAfterWarmUp = false;
		{
			const std::lock_guard lock(s.Mutex);
			bWarmUp = Request.bWarmUpIfFresh && process->Served == 0u;
		}
		SToolReply reply;
		std::filesystem::path outDir;
		FString why;
		ESend sent = s.Send(*process, Request, epoch, bFirstSend, reply, outDir, why);
		if (bWarmUp && sent == ESend::Replied)
		{
#if FRT_WITH_DEV_TOOLS
			if (const std::shared_ptr<const SToolBridgeTestHooks> hooks = GetTestHooks(); hooks && hooks->OnReplied)
			{
				hooks->OnReplied(process->ProcessId);
			}
#endif
			// The warm-up's log is waited for and taken, so none of it reaches the answer's; its files go with its directory.
			process->TakeRequestLines(
				reply.Id, FClock::now() + std::chrono::milliseconds(RequestLogWaitMs),
				[&s, epoch] { return s.IsAborted(epoch); });
			std::vector<FString> dropped;
			(void)TakeToolRequestLog(process->PendingOut, reply.Id, dropped);
			(void)TakeToolRequestLog(process->PendingErr, reply.Id, dropped);
			FString error;
			if (!platform::RemoveTree(outDir, &error))
			{
				log::Warning(
					log::Assets, "{}: the export directory {} could not be deleted, and is left for assets ddc gc: {}",
					s.ToolName(), FString::FromPath(outDir), error);
			}
			{
				const std::lock_guard lock(s.Mutex);
				++s.Counters.Exports;
				++process->Served;
			}
			warmUpNote = FString::Format(
				"{} exported {} once first in process {}, which had served nothing, and dropped that export (the "
				"determinism check's warm-up){}{}",
				s.ToolName(), Request.Source, process->ProcessId, reply.Kind == EToolReplyKind::Failed ? ": " : "",
				reply.Kind == EToolReplyKind::Failed ? reply.Message.View() : FStringView());
			if (s.IsAborted(epoch))
			{
				s.Release(process, false);   // aborted: finalized
				return EBuildResult::Cancelled;
			}
			bFirstSend = false;   // a dev crash goes with the first send only
			reply = SToolReply {};
			outDir.clear();
			why.Clear();
			sent = s.Send(*process, Request, epoch, bFirstSend, reply, outDir, why);
			if (sent == ESend::Dead)
			{
				sent = ESend::Crashed;
				bEndedAfterWarmUp = true;
			}
		}
		switch (sent)
		{
			case ESend::Replied: break;
			case ESend::Unsendable:
				s.Release(process, false);
				Out.Log = std::move(why);
				return EBuildResult::Failed;
			case ESend::Dead:
			{
				// Found dead before the request was written (killed while idle): replaced, no crash counted (decision 18). Twice
				// in a row is no longer chance, and the request fails - but never as a crash (bCrashed): no process received
				// it, so it cannot be the file's, and the step must not be refused for the session.
				{
					const std::lock_guard lock(s.Mutex);
					if (process->bListed)
					{
						s.Unlist(process);
					}
				}
				s.Finalize(*process, 0u, false);
				deadEnds.push_back(s.DescribeEnd(*process, "was gone before the request was written"));
				if (deadEnds.size() <= 1u)
				{
					continue;
				}
				crashes.insert(crashes.end(), deadEnds.begin(), deadEnds.end());
				Out.Log = FString::Format(
					"{}\n{} could not send the request for {}: each process it took had ended before the request was written",
					FString::Join(crashes, "\n"), s.ToolName(), Request.Source);
				return EBuildResult::Failed;
			}
			case ESend::Aborted:
				s.Release(process, false);   // aborted: finalized
				return EBuildResult::Cancelled;
			case ESend::TimedOut:
			{
				{
					const std::lock_guard lock(s.Mutex);
					++s.Counters.Timeouts;
					if (process->bListed)
					{
						s.Unlist(process);
					}
				}
				s.Finalize(*process, 0u, true);
				uint32 timeoutSec = 0u;
				{
					const std::lock_guard lock(s.Mutex);
					timeoutSec = s.Config.TimeoutMs / 1000u;
				}
				Out.Log = s.DescribeEnd(
					*process,
					FString::Format(
						"did not answer within {} s ([Tools] ToolTimeoutSec) and was killed; the request is not "
						"retried",
						timeoutSec).View());
				return EBuildResult::Failed;
			}
			case ESend::Broken:
			{
				{
					const std::lock_guard lock(s.Mutex);
					if (process->bListed)
					{
						s.Unlist(process);
					}
				}
				s.Finalize(*process, 0u, true);
				Out.Log = FString::Format("{}\n{}", why, s.DescribeEnd(*process, "was killed"));
				return EBuildResult::Failed;
			}
			case ESend::Crashed:
			{
				{
					const std::lock_guard lock(s.Mutex);
					if (process->bListed)
					{
						s.Unlist(process);
					}
				}
				s.Finalize(*process, GetExitWaitMs(), false);
				if (s.IsAborted(epoch))
				{
					return EBuildResult::Cancelled;
				}
				crashes.push_back(s.DescribeEnd(
					*process,
					(bEndedAfterWarmUp
						? FString::Format(
							"ended after it exported {} once first (the determinism "
							"check's warm-up), before the request was sent to it again",
							Request.Source)
						: FString::Format("ended while it exported {}", Request.Source)).View()));
				if (crashes.size() >= 2u)
				{
					// A second crash fails the request (decision 18).
					Out.bCrashed = true;
					Out.Log = FString::Join(crashes, "\n");
					return EBuildResult::Failed;
				}
				{
					const std::lock_guard lock(s.Mutex);
					++s.Counters.Retries;
				}
				log::Warning(log::Assets, "{}; the request is retried once in a fresh process", crashes.back());
				bFirstSend = false;
				continue;
			}
		}

		// The reply: the request's log, then its files.
#if FRT_WITH_DEV_TOOLS
		if (const std::shared_ptr<const SToolBridgeTestHooks> hooks = GetTestHooks(); hooks && hooks->OnReplied)
		{
			hooks->OnReplied(process->ProcessId);
		}
#endif
		process->TakeRequestLines(
			reply.Id, FClock::now() + std::chrono::milliseconds(RequestLogWaitMs),
			[&s, epoch] { return s.IsAborted(epoch); });
		std::vector<FString> outLines;
		std::vector<FString> errLines;
		(void)TakeToolRequestLog(process->PendingOut, reply.Id, outLines);
		(void)TakeToolRequestLog(process->PendingErr, reply.Id, errLines);
		for (FString& line : errLines)
		{
			outLines.push_back(std::move(line));
		}
		Out.Log = JoinLines(outLines);
		Out.Identity = process->Identity;
		{
			const std::lock_guard lock(s.Mutex);
			++s.Counters.Exports;
		}
		EBuildResult result = EBuildResult::Ok;
		if (reply.Kind == EToolReplyKind::Failed)
		{
			Out.Log = Out.Log.IsEmpty() ? std::move(reply.Message) : FString::Format("{}\n{}", reply.Message, Out.Log);
			result = EBuildResult::Failed;
		}
		else
		{
			for (FString& name : reply.Files)
			{
				if (s.IsAborted(epoch))
				{
					break;   // a hard cancel: the files of an aborted request are not taken (see below)
				}
				const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(outDir / name.ToPath());
				if (!bytes)
				{
					Out.Files.clear();
					Out.Log = FString::Format(
						"{} reported {}, which is not in its export directory{}{}", s.ToolName(), name,
						Out.Log.IsEmpty() ? "" : "\n", Out.Log);
					result = EBuildResult::Failed;
					break;
				}
				Out.Files.push_back(SToolFile { std::move(name), *bytes });
			}
			if (result == EBuildResult::Ok)
			{
				Out.Inputs = std::move(reply.Inputs);
				Out.PassThrough = std::move(reply.PassThrough);
				Out.Warnings = std::move(reply.Warnings);
			}
		}
		if (!warmUpNote.IsEmpty())
		{
			Out.Log = Out.Log.IsEmpty() ? warmUpNote : FString::Format("{}\n{}", warmUpNote, Out.Log);
		}
		if (!crashes.empty())
		{
			Out.Log = FString::Format("{}\n{}", FString::Join(crashes, "\n"), Out.Log);
		}
		FString error;
		if (!platform::RemoveTree(outDir, &error))
		{
			log::Warning(
				log::Assets, "{}: the export directory {} could not be deleted, and is left for assets ddc gc: {}",
				s.ToolName(), FString::FromPath(outDir), error);
		}
		s.Release(process, true);
		if (s.IsAborted(epoch))
		{
			// A hard cancel that came before the result was taken ends the request too (decision 18): nothing of it is
			// answered, so nothing of it is committed.
			Out = SToolResult {};
			return EBuildResult::Cancelled;
		}
		return result;
	}
}

void CToolBridge::Abort ()
{
	SImpl& s = *Impl;
	std::vector<FProcessPtr> serving;
	std::vector<std::shared_ptr<platform::IToolProcess>> exiting;
	{
		const std::lock_guard lock(s.Mutex);
		++s.AbortEpoch;
		for (const FProcessPtr& process : s.Processes)
		{
			if (process->State != EProcessState::Idle)
			{
				process->bAborted = true;
				serving.push_back(process);
			}
		}
		// Processes a request (or the idle thread) waits for to exit: killed, so no wait outlives the abort.
		for (SProcess* const process : s.Exiting)
		{
			if (process->Process)
			{
				exiting.push_back(process->Process);
			}
		}
	}
	for (const std::shared_ptr<platform::IToolProcess>& tool : exiting)
	{
		if (tool->IsRunning())
		{
			tool->Kill();
			s.CountKill();
		}
	}
	for (const FProcessPtr& process : serving)
	{
		// A starting one that has no process yet is killed by its starter's Finalize, which sees the abort.
		std::shared_ptr<platform::IToolPipe> pipe;
		std::shared_ptr<platform::IToolProcess> tool;
		{
			const std::lock_guard lock(s.Mutex);
			pipe = process->Pipe;
			tool = process->Process;
		}
		if (pipe)
		{
			pipe->Close();
		}
		if (tool && tool->IsRunning())
		{
			tool->Kill();
			s.CountKill();
		}
	}
}

void CToolBridge::Shutdown ()
{
	SImpl& s = *Impl;
	Abort();
	std::vector<FProcessPtr> processes;
	std::thread idle;
	{
		const std::lock_guard lock(s.Mutex);
		++s.IdleRun;
		processes = std::move(s.Processes);
		s.Processes.clear();
		for (const FProcessPtr& process : processes)
		{
			process->bListed = false;
		}
		for (SImpl::SRetiring& retiring : s.Retiring)
		{
			processes.push_back(std::move(retiring.Process));   // closed already: its wait goes on below
		}
		s.Retiring.clear();
		idle = std::move(s.IdleThread);
	}
	s.IdleWake.notify_all();
	if (idle.joinable())
	{
		idle.join();
	}
	// Every pipe first, so the tools exit on EOF together; then each is awaited (killed past the wait) and cleaned up.
	for (const FProcessPtr& process : processes)
	{
		std::shared_ptr<platform::IToolPipe> pipe;
		{
			const std::lock_guard lock(s.Mutex);
			pipe = process->Pipe;
		}
		if (pipe)
		{
			pipe->Close();
		}
	}
	// One exit wait for all of them, from their closes together (not one wait after another).
	const FClock::time_point deadline = FClock::now() + std::chrono::milliseconds(GetExitWaitMs());
	for (const FProcessPtr& process : processes)
	{
		s.Finalize(*process, MillisecondsUntil(deadline), true);
	}
	const std::lock_guard lock(s.Mutex);
	s.RemoveHostDirectoryIfEmpty();
}

SExternalToolCounters CToolBridge::GetCounters () const
{
	const std::lock_guard lock(Impl->Mutex);
	return Impl->Counters;
}

void CToolBridge::ResetCounters ()
{
	const std::lock_guard lock(Impl->Mutex);
	Impl->Counters = SExternalToolCounters {};
}

uint32 CToolBridge::KillProcesses ()
{
	SImpl& s = *Impl;
	std::vector<std::shared_ptr<platform::IToolProcess>> tools;
	{
		const std::lock_guard lock(s.Mutex);
		for (const FProcessPtr& process : s.Processes)
		{
			if (process->Process)
			{
				tools.push_back(process->Process);
			}
		}
	}
	uint32 killed = 0u;
	for (const std::shared_ptr<platform::IToolProcess>& tool : tools)
	{
		if (tool->IsRunning())
		{
			tool->Kill();
			s.CountKill();
			++killed;
		}
	}
	return killed;
}

std::vector<uint32> CToolBridge::GetProcessIds () const
{
	const std::lock_guard lock(Impl->Mutex);
	std::vector<uint32> ids;
	for (const FProcessPtr& process : Impl->Processes)
	{
		if (process->ProcessId != 0u)
		{
			ids.push_back(process->ProcessId);
		}
	}
	return ids;
}

void ValidateToolTimeSettings (SToolSettings& Settings)
{
	const SToolSettings defaults;
	const auto validate = [] (FStringView Setting, uint32& Seconds, uint32 Default)
	{
		if (Seconds == 0u || Seconds > MaxToolTimeSeconds)
		{
			log::Warning(
				log::Assets, "[Tools] {}={} is refused (it must be 1 to {} seconds); the default {} s is used", Setting,
				Seconds, MaxToolTimeSeconds, Default);
			Seconds = Default;
		}
	};
	validate("ToolIdleExitSec", Settings.IdleExitSec, defaults.IdleExitSec);
	validate("ToolTimeoutSec", Settings.TimeoutSec, defaults.TimeoutSec);
}

std::filesystem::path CToolBridge::GetHostDirectory (const std::filesystem::path& DdcRoot)
{
	// The DDC's Tmp sweep reads the decimal pid before the first '-' (DerivedDataCache.cpp): never another form.
	return platform::NormalizePath(DdcRoot) / "Tmp" / "Tools" / FString::Format(
		"{}-{:x}", platform::GetCurrentProcessId(), static_cast<uint64>(platform::GetProcessStartTime())).ToPath();
}


#if FRT_WITH_DEV_TOOLS
void SetToolBridgeTestHooks (SToolBridgeTestHooks Hooks)
{
	auto hooks = std::make_shared<const SToolBridgeTestHooks>(std::move(Hooks));
	const std::lock_guard lock(HooksMutex);
	TestHooks = std::move(hooks);
}

void ResetToolBridgeTestHooks ()
{
	const std::lock_guard lock(HooksMutex);
	TestHooks.reset();
}
#endif
}
