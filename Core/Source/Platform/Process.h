#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * The running process, as the OS knows it (design §8.15: an OS facility is a frt::platform function
 * with a Windows implementation in Platform/Windows/).
 *
 * The project writer lock names its holder by these (Assets/OwnerLock.h): a PID alone may be reused
 * by the time someone reads it, the PID with the process's start time is one process for good.
 *
 * Also a console tool run to its end (RunToolProcess), which is all the VCS providers need. It blocks, so
 * it belongs on a worker, never on a frame. And a long-lived tool process with a duplex pipe to it
 * (SpawnToolProcess, CreateToolPipe: design §8.15), which the external-tool bridge runs Blender through
 * (Assets/Tools/ExternalTools.h; M9c decisions 14 and 19), with the helpers that locate a tool's
 * executable without starting it (FindSteamRoot, GetProgramFilesDirs, GetExecutableVersion; decision 15).
 * Both kinds share one descriptor, SToolProcessDesc, and one internal spawn routine; a process's liveness
 * by id is IsProcessAlive (Platform/Module.h). No Win32 type appears here: the Windows implementation is
 * Platform/Windows/ProcessWindows.cpp.
 */
namespace frt::platform
{
// This process's OS id (Windows: GetCurrentProcessId). Never 0.
[[nodiscard]] FRT_CORE_API uint32 GetCurrentProcessId () noexcept;

// When this process started, as a file time: 100 ns ticks since 1601-01-01 UTC, the unit of
// SFileStat's times (Platform/FileSystem.h). Fixed for the life of the process. Windows: the
// creation time GetProcessTimes reports.
[[nodiscard]] FRT_CORE_API int64 GetProcessStartTime () noexcept;

// The same of the process that has this OS id now; nullopt: there is none, or this process may not query it.
[[nodiscard]] FRT_CORE_API std::optional<int64> GetProcessStartTime (uint32 ProcessId) noexcept;

/**
 * For processes that scripts run, with no one there to answer a dialog: console tools (AssetTool calls
 * it first thing in main) and scripted engine runs (CEngine::StartUp, as soon as the config says the
 * run is scripted). The process never stops at a dialog or a crash report, and a crash ends it with
 * ExitCode, which a script can tell apart from a result.
 *
 * After this call, each of these writes one line saying what happened to stderr and ends the process
 * with ExitCode: an unhandled structured exception (an access violation, a stack overflow, a failed
 * frt_assert's breakpoint), abort() (std::terminate: an exception that left a thread), and a CRT
 * function given an invalid parameter (which would otherwise end the process with a fast fail).
 * A failed C assert() (ImGui's IM_ASSERT, in Debug builds) prints and aborts, in a windowed program
 * too, where the CRT would otherwise ask Abort, Retry or Ignore in a message box. The debug CRT's
 * assertion and error reports go to stderr instead of a dialog, and so does ShowErrorMessage's text
 * (IsUnattended). Under a debugger nothing changes for exceptions: the debugger sees them first, as
 * before. It is per process, and the last call's ExitCode counts.
 *
 * Windows: SetUnhandledExceptionFilter, SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX),
 * signal(SIGABRT) with _set_abort_behavior, _set_invalid_parameter_handler, _set_error_mode(_OUT_TO_STDERR)
 * and, in Debug builds, _CrtSetReportMode / _CrtSetReportFile.
 */
FRT_CORE_API void ExitOnCrash (int32 ExitCode) noexcept;

// True once ExitOnCrash was called: the process runs for a script, and no one is there to answer a dialog.
[[nodiscard]] FRT_CORE_API bool IsUnattended () noexcept;


/**
 * How a tool process starts: RunToolProcess's (run to its end) and SpawnToolProcess's (long-lived), one descriptor for both
 * (M9c decision 19). The environment is this process's, minus UnsetEnvironment, plus SetEnvironment, plus the OS's
 * temporary-directory variables when TempDir is set.
 */
struct SToolProcessDesc
{
	std::filesystem::path Executable;   // absolute: FindOnPath, never a bare name
	std::vector<FString> Arguments;
	std::filesystem::path WorkingDir;
	uint32 TimeoutMs = 30000u;   // RunToolProcess only
	// It inherits this process's environment without these variables, named in any case; an entry ending in '*' is a
	// prefix ("PYTHON*"). Git's exact "GIT_INDEX_FILE" is unchanged.
	std::vector<FString> UnsetEnvironment;
	std::vector<std::pair<FString, FString>> SetEnvironment;   // a tool's own variables (PYTHONHASHSEED, ...)
	std::filesystem::path TempDir;                             // empty: inherited; else the OS's temporary-directory variables point here
	uint32 OutputLines = 2000u;                                // SpawnToolProcess only: each stream's ring of the last lines kept
	// RunToolProcess only, asked every few milliseconds while the tool runs: true kills it. For a tool that only reads.
	std::function<bool()> ShouldStop;
};


struct SToolProcessResult
{
	bool bStarted = false;
	bool bTimedOut = false;
	bool bStopped = false;   // ShouldStop said so
	int32 ExitCode = -1;
	std::vector<uint8> Stdout;
	FString Stderr;
};


/**
 * Runs Executable to its end, or until TimeoutMs or ShouldStop, when it is killed. No shell and no window. Both streams
 * are drained while it runs, so a chatty tool cannot block on a full pipe (`git status` easily exceeds a pipe's buffer).
 * It runs in a job that kills it when this process goes, so a killed host does not leave a git behind holding index.lock.
 * Worker-safe.
 */
[[nodiscard]] FRT_CORE_API SToolProcessResult RunToolProcess (const SToolProcessDesc& Desc);

/**
 * The executable Name resolves to on PATH alone, or empty. Never the working directory: CreateProcess's own search
 * would look there first, so a git.exe in a project folder would run.
 */
[[nodiscard]] FRT_CORE_API std::filesystem::path FindOnPath (FStringView Name);


// ---- Long-lived tool processes (design §8.15; M9c decisions 15, 19 and 20) ----


// An executable's version resource (Windows: VS_FIXEDFILEINFO's file version): "5.3" is { 5, 3, 0, 0 }. It orders a
// tool's candidates (M9c decision 15); it is never a tool's identity.
struct SFileVersion
{
	uint16 Major = 0u, Minor = 0u, Build = 0u, Revision = 0u;
};


// A tool process's output stream.
enum class EToolStream : uint8
{
	Stdout,
	Stderr,
};

// How an IToolPipe read ended: every byte asked for arrived; TimeoutMs ran out first; the other end closed (EOF); the pipe
// failed.
enum class EPipeRead : uint8
{
	Ok,
	Timeout,
	Closed,
	Error,
};


/**
 * A long-lived child process (SpawnToolProcess): started suspended and assigned to a job that kills it when this process
 * goes and ends it at once on an unhandled exception (never a crash dialog), then resumed, with no window. Both streams are
 * drained into rings of SToolProcessDesc::OutputLines lines each while it runs, so a chatty tool never blocks on a full
 * pipe; stdin is the null device. Any thread, and its members from several threads at once (the tool bridge's exit
 * watcher waits in WaitExit while the request's thread reads lines and an Abort kills it).
 */
class IToolProcess   // a long-lived child in a kill-on-close, die-on-unhandled-exception job; both streams drained
{
public:
	virtual ~IToolProcess () = default;   // kills it if it still runs
	// The process's OS id: what IToolPipe::WaitForClient expects, and what a test that kills it names.
	[[nodiscard]] virtual uint32 GetId () const = 0;
	[[nodiscard]] virtual bool IsRunning () const = 0;
	// Its exit code once it has exited, waiting up to TimeoutMs for that (0: a poll); nullopt while it runs. Once it has
	// exited this also waits for the rest of its output to be read, so that TakeLines then has its last lines: moments, or
	// about a second when a process outside its job holds its output open (one that inherited it from another
	// CreateProcess of this process).
	virtual std::optional<int32> WaitExit (uint32 TimeoutMs) = 0;
	// Ends it (its job: everything it started too) and returns once it is gone, or after 30 s, which only a process stuck in
	// the kernel takes (IsRunning then says so); a running one's exit code is then 1.
	virtual void Kill () = 0;
	// Appends to Out the lines each stream produced since the last call (the ring's newest OutputLines at most), oldest
	// first; an unended last line counts once the stream ends, and a line longer than 64 KiB comes as lines of 64 KiB at
	// most. After WaitExit or Kill, the last lines are in.
	virtual void TakeLines (EToolStream Stream, std::vector<FString>& Out) = 0;
};


/**
 * A local duplex byte pipe this process creates and one child connects to (CreateToolPipe): the external-tool protocol's
 * channel (M9c decision 20). Windows: a byte-mode named pipe, one instance, created first (FILE_FLAG_FIRST_PIPE_INSTANCE),
 * remote clients refused, the default DACL. Any thread; one reader and one writer at a time.
 */
class IToolPipe   // a local duplex byte pipe this process creates and one child connects to
{
public:
	virtual ~IToolPipe () = default;
	[[nodiscard]] virtual FStringView GetName () const = 0;   // what the child opens
	// Waits for the client; true only when the connected client is the process ExpectedPid (a fast client that
	// connected before the wait counts). Another client is disconnected; the next call listens again.
	virtual bool WaitForClient (uint32 ExpectedPid, uint32 TimeoutMs) = 0;
	// Writes all of Bytes; false when the pipe failed or the other end closed.
	virtual bool Write (std::span<const uint8> Bytes) = 0;
	// Reads exactly Out.size() bytes, waiting up to TimeoutMs for them (UINT32_MAX: no deadline). A read that ends in
	// Timeout may have taken some of them: the stream is no longer framed.
	virtual EPipeRead ReadExact (std::span<uint8> Out, uint32 TimeoutMs) = 0;
	// Closes this end, from any thread: a waiting WaitForClient, Write or ReadExact ends (false, Closed), and the child
	// reads what was written, then EOF. A Close while another runs returns once that one is done, so a thread whose wait a
	// Close ended may destroy the pipe at once; otherwise destroy it only once no other thread can still call it.
	virtual void Close () = 0;
};


// A new pipe of that name (Windows: Name is the whole "\\.\pipe\..." path); null, with the reason, when it cannot be made
// (one of that name exists).
[[nodiscard]] FRT_CORE_API std::unique_ptr<IToolPipe> CreateToolPipe (FStringView Name, FString* OutError = nullptr);
// Starts Desc's executable as a long-lived tool process (see IToolProcess); null, with the reason, when it cannot start, or
// when its job cannot be made or it cannot be created in it (a long-lived tool never exists outside one). Desc's
// TimeoutMs is RunToolProcess's alone.
[[nodiscard]] FRT_CORE_API std::unique_ptr<IToolProcess> SpawnToolProcess (
	const SToolProcessDesc& Desc,
	FString* OutError = nullptr);

// Steam's install folder (Windows: HKCU\Software\Valve\Steam\SteamPath), whose steamapps/libraryfolders.vdf lists its
// libraries; nullopt when Steam is not installed.
[[nodiscard]] FRT_CORE_API std::optional<std::filesystem::path> FindSteamRoot ();
// The folders programs install into (Windows: FOLDERID_ProgramFiles, then FOLDERID_ProgramFilesX86 when distinct).
[[nodiscard]] FRT_CORE_API std::vector<std::filesystem::path> GetProgramFilesDirs ();
// Exe's version resource; nullopt when it has none or it cannot be read.
[[nodiscard]] FRT_CORE_API std::optional<SFileVersion> GetExecutableVersion (const std::filesystem::path& Exe);
// The executable file suffix of this platform (Windows: ".exe").
[[nodiscard]] FRT_CORE_API FStringView GetExecutableSuffix () noexcept;
}
