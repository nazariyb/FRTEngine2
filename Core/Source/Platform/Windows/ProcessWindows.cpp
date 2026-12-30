#include "Platform/Process.h"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include <crtdbg.h>

#include "Containers/WideString.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Thread.h"
#include "Platform/Windows/WindowsCommon.h"

#include <ShlObj.h>

// GetExecutableVersion's GetFileVersionInfoSizeExW, GetFileVersionInfoExW and VerQueryValueW (M9c decision 15, [92]).
#pragma comment(lib, "version.lib")


namespace frt::platform
{
namespace
{
std::atomic<int32> gCrashExitCode = 3;
std::atomic<bool> gUnattended = false;

// One line on stderr, written straight to the handle: whatever crashed may have been inside the CRT
// (a heap or stdio lock held), and a stack overflow leaves little stack. No allocation, no CRT.
void WriteCrashLine (const char* What, uint32 Code) noexcept
{
	char line[128];
	uint32 length = 0u;
	const auto append = [&line, &length] (const char* Text)
	{
		while (*Text != '\0' && length < sizeof(line) - 1u)
		{
			line[length++] = *Text++;
		}
	};
	append("[crash] ");
	append(What);
	if (Code != 0u)
	{
		append(" 0x");
		for (int32 shift = 28; shift >= 0; shift -= 4)
		{
			line[length++] = "0123456789ABCDEF"[(Code >> static_cast<uint32>(shift)) & 0xFu];
		}
	}
	line[length++] = '\n';

	const HANDLE stderrHandle = GetStdHandle(STD_ERROR_HANDLE);
	if (stderrHandle != nullptr && stderrHandle != INVALID_HANDLE_VALUE)
	{
		DWORD written = 0u;
		WriteFile(stderrHandle, line, length, &written, nullptr);
	}
}

[[noreturn]] void EndProcess () noexcept
{
	TerminateProcess(GetCurrentProcess(), static_cast<UINT>(gCrashExitCode.load()));
	for (;;)
	{
		// TerminateProcess on the current process does not return.
	}
}

LONG WINAPI OnUnhandledException (EXCEPTION_POINTERS* Exception)
{
	const DWORD code =
		Exception != nullptr && Exception->ExceptionRecord != nullptr ? Exception->ExceptionRecord->ExceptionCode : 0u;
	WriteCrashLine("unhandled exception", code);
	EndProcess();
}

void OnAbort (int)
{
	WriteCrashLine("abort", 0u);
	EndProcess();
}

void OnInvalidParameter (const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t)
{
	WriteCrashLine("invalid parameter passed to a CRT function", 0u);
	EndProcess();
}


// ---------------- Tool processes: the one spawn routine ----------------

using windows::CScopedHandle;

constexpr DWORD ToolPipeBufferBytes = 64u * 1024u;

// How long a tool's output may stay open after the tool ended and its job was killed, and how long a killed tool may take
// to go. Only a process outside the job can hold the output that long (one that inherited the pipe's write end from another
// thread's CreateProcess in this process); its output is not this tool's, so the wait gives up rather than last as long as
// that process does. The job's handle closing on the way out is the last word on the tool.
constexpr DWORD ToolDrainGraceMs = 1000u;

// How often RunToolProcess asks SToolProcessDesc::ShouldStop.
constexpr DWORD kToolStopPollMs = 20u;

// How long IToolProcess::Kill waits for a terminated tool to be gone: the job's termination is asynchronous, but a process
// that takes longer than this to end is stuck in the kernel, and waiting longer would hold the caller up for nothing.
constexpr DWORD ToolKillWaitMs = 30000u;

// A line of a long-lived tool's output longer than this is cut into lines of this many bytes: a tool that writes without
// ever ending a line must not grow a line without bound.
constexpr size_t ToolLineMaxBytes = 64u * 1024u;

// The local named pipes' namespace: CreateToolPipe takes only names in it (IToolPipe is a local channel).
constexpr wchar_t LocalPipePrefix[] = L"\\\\.\\pipe\\";
constexpr size_t LocalPipePrefixUnits = std::size(LocalPipePrefix) - 1u;

// UTF-16 text in the platform layer's own buffers (an environment block, FWideString): units, no terminator.
using FWideSpan = std::span<const wchar_t>;

std::atomic<uint32> gToolPipeCounter = 0u;

// One argument as CommandLineToArgvW reads it back: quoted, a quote inside escaped, the backslashes before a quote - the
// closing one too - doubled.
void AppendToolArgument (FString& Out, FStringView Argument)
{
	Out.AppendChar('"');
	uint32 backslashes = 0u;
	for (const char c : Argument)
	{
		if (c == '\\')
		{
			++backslashes;
			continue;
		}
		Out.Append(FString::Repeat("\\", c == '"' ? 2u * backslashes + 1u : backslashes));
		backslashes = 0u;
		Out.AppendChar(c);
	}
	Out.Append(FString::Repeat("\\", 2u * backslashes));
	Out.AppendChar('"');
}

// Windows reads an environment variable's name in any case, as NTFS reads a file name: CompareStringOrdinal's case-insensitive
// order, which is also the order an environment block is kept in.
[[nodiscard]] int CompareNames (FWideSpan A, FWideSpan B) noexcept
{
	if (A.empty() || B.empty())
	{
		return A.empty() && B.empty() ? CSTR_EQUAL : (A.empty() ? CSTR_LESS_THAN : CSTR_GREATER_THAN);
	}
	return CompareStringOrdinal(A.data(), static_cast<int>(A.size()), B.data(), static_cast<int>(B.size()), TRUE);
}

[[nodiscard]] FWideSpan ToSpan (const FWideString& Text) noexcept
{
	return FWideSpan(Text.CStr(), Text.Len());
}

// An UnsetEnvironment entry against a variable's name: the same name in any case, or, for an entry ending in '*', a name that
// starts with what comes before it ("PYTHON*" drops PYTHONPATH and PYTHONHOME; "*" drops every variable).
[[nodiscard]] bool MatchesUnset (FWideSpan Name, FWideSpan Entry) noexcept
{
	if (!Entry.empty() && Entry.back() == L'*')
	{
		const FWideSpan prefix = Entry.first(Entry.size() - 1u);
		return Name.size() >= prefix.size() && CompareNames(Name.first(prefix.size()), prefix) == CSTR_EQUAL;
	}
	return CompareNames(Name, Entry) == CSTR_EQUAL;
}


// One NAME=value of an environment block, without its nul.
struct SEnvironmentEntry
{
	std::vector<wchar_t> Text;
	size_t NameLength = 0u;

	[[nodiscard]] FWideSpan GetName () const noexcept { return FWideSpan(Text.data(), NameLength); }
};


/**
 * The child's environment block as CreateProcessW takes it - each NAME=value ends with a nul, and one more ends the block -
 * or an empty vector when Desc changes nothing, for this process's own as it is (CreateProcessW's null). It is this
 * process's environment without the variables UnsetEnvironment names, then SetEnvironment's in order, then TEMP and TMP for
 * TempDir (so TempDir wins); a variable set replaces the one of that name in any case. A block with a variable set is sorted
 * by name, as Windows keeps one (CreateProcessW's documentation asks for it); one with variables only dropped keeps this
 * process's order. nullopt, with the reason, for what a block cannot hold: a name that is empty or has '=' or a nul in it,
 * a value with a nul.
 */
[[nodiscard]] std::optional<std::vector<wchar_t>> MakeEnvironment (const SToolProcessDesc& Desc, FString& OutError)
{
	if (Desc.UnsetEnvironment.empty() && Desc.SetEnvironment.empty() && Desc.TempDir.empty())
	{
		return std::vector<wchar_t>();
	}

	std::vector<FWideString> unset;
	unset.reserve(Desc.UnsetEnvironment.size());
	for (const FString& name : Desc.UnsetEnvironment)
	{
		unset.emplace_back(name.View());
	}

	std::vector<std::pair<FWideString, FWideString>> set;
	for (const auto& [name, value] : Desc.SetEnvironment)
	{
		if (name.IsEmpty() || name.View().Contains('=') || name.View().Contains('\0') || value.View().Contains('\0'))
		{
			OutError = FString::Format(
				"the environment variable '{}' cannot be set: its name must be non-empty without '=', and "
				"neither its name nor its value may hold a nul",
				name);
			return std::nullopt;
		}
		set.emplace_back(FWideString(name.View()), FWideString(value.View()));
	}
	if (!Desc.TempDir.empty())
	{
		const std::filesystem::path temp = NormalizePath(Desc.TempDir);
		set.emplace_back(FWideString(L"TEMP"), FWideString(temp.native()));
		set.emplace_back(FWideString(L"TMP"), FWideString(temp.native()));
	}

	std::vector<SEnvironmentEntry> entries;
	if (const LPWCH strings = GetEnvironmentStringsW(); strings != nullptr)
	{
		for (const wchar_t* entry = strings; *entry != L'\0';)
		{
			const size_t length = wcslen(entry);
			// A name may start with '=' (cmd's per-drive directories, "=C:=C:\..."): its own '=' ends nothing.
			const wchar_t* equals = wcschr(entry + 1, L'=');
			const size_t nameLength = equals != nullptr ? static_cast<size_t>(equals - entry) : length;
			bool bDrop = false;
			for (const FWideString& pattern : unset)
			{
				bDrop = bDrop || MatchesUnset(FWideSpan(entry, nameLength), ToSpan(pattern));
			}
			if (!bDrop)
			{
				entries.push_back({ std::vector<wchar_t>(entry, entry + length), nameLength });
			}
			entry += length + 1u;
		}
		FreeEnvironmentStringsW(strings);
	}

	for (const auto& [name, value] : set)
	{
		std::erase_if(entries, [&name] (const SEnvironmentEntry& Entry)
		{
			return CompareNames(Entry.GetName(), ToSpan(name)) == CSTR_EQUAL;
		});
		SEnvironmentEntry& entry = entries.emplace_back();
		entry.Text.assign(name.CStr(), name.CStr() + name.Len());
		entry.Text.push_back(L'=');
		entry.Text.insert(entry.Text.end(), value.CStr(), value.CStr() + value.Len());
		entry.NameLength = name.Len();
	}
	if (!set.empty())
	{
		std::stable_sort(entries.begin(), entries.end(), [] (const SEnvironmentEntry& A, const SEnvironmentEntry& B)
		{
			return CompareNames(A.GetName(), B.GetName()) == CSTR_LESS_THAN;
		});
	}

	std::vector<wchar_t> block;
	for (const SEnvironmentEntry& entry : entries)
	{
		block.insert(block.end(), entry.Text.begin(), entry.Text.end());
		block.push_back(L'\0');
	}
	// An empty block is two nuls.
	block.push_back(L'\0');
	if (block.size() == 1u)
	{
		block.push_back(L'\0');
	}
	return block;
}


// A started tool process: its handle and, when it is in one, its job's. Both are closed with it.
struct SStartedTool
{
	SStartedTool () = default;
	SStartedTool (const SStartedTool&) = delete;
	SStartedTool& operator= (const SStartedTool&) = delete;

	~SStartedTool ()
	{
		if (Job != nullptr)
		{
			CloseHandle(Job);
		}
		if (Process != nullptr)
		{
			CloseHandle(Process);
		}
	}

	HANDLE Process = nullptr;
	HANDLE Job = nullptr;   // null: it runs without one (StartTool's bJobRequired false only)
	uint32 ProcessId = 0u;
};


/**
 * The one spawn routine of RunToolProcess and SpawnToolProcess (M9c decision 19, [19]). Desc's executable runs with Desc's
 * arguments, working directory and environment (MakeEnvironment), with no window, and inherits exactly the three standard
 * handles given (PROC_THREAD_ATTRIBUTE_HANDLE_LIST): inheriting by default would also hand it the write end of a pipe that
 * another worker's tool has just been given, and that tool's reader would then wait for this one to end. It is created
 * suspended inside a job of its own with JobLimits (PROC_THREAD_ATTRIBUTE_JOB_LIST), then resumed: nothing it starts escapes
 * the job, and there is no moment at which it exists outside it - a host that died between CreateProcessW and an
 * AssignProcessToJobObject would leave it there, suspended, for good.
 *
 * A job that cannot be made, or that CreateProcessW will not put it in: with bJobRequired the start fails (a long-lived tool
 * never runs without one); otherwise it runs without a job, and its caller can kill only the tool itself (RunToolProcess's
 * fallback). False, with "<what> '<executable>': <reason>" in OutError, when it did not start.
 */
bool StartTool (
	const SToolProcessDesc& Desc,
	HANDLE Input,
	HANDLE Output,
	HANDLE Error,
	DWORD JobLimits,
	bool bJobRequired,
	SStartedTool& Out,
	FString& OutError)
{
	const FString executable = FString::FromPath(Desc.Executable);
	const auto fail = [&OutError, &executable] (FStringView What, DWORD Code)
	{
		OutError = FString::Format("{} '{}': {}", What, executable, GetSystemErrorMessage(Code));
		return false;
	};

	FString environmentError;
	const std::optional<std::vector<wchar_t>> environment = MakeEnvironment(Desc, environmentError);
	if (!environment.has_value())
	{
		OutError = FString::Format("Cannot start '{}': {}", executable, environmentError);
		return false;
	}

	CScopedHandle job(CreateJobObjectW(nullptr, nullptr));
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
	limits.BasicLimitInformation.LimitFlags = JobLimits;
	if (job.IsValid()
		&& !SetInformationJobObject(job.Get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
	{
		const DWORD limitsError = GetLastError();
		job.Reset();
		SetLastError(limitsError);
	}
	if (!job.IsValid() && bJobRequired)
	{
		return fail("Cannot make a job for", GetLastError());
	}

	FString commandLine;
	AppendToolArgument(commandLine, executable);
	for (const FString& argument : Desc.Arguments)
	{
		commandLine.AppendChar(' ');
		AppendToolArgument(commandLine, argument);
	}
	FWideString wideCommandLine(commandLine.View());

	// Creates it, suspended, in the job when bInJob; ERROR_SUCCESS, or the error with what failed in OutWhat.
	HANDLE inherited[] = { Input, Output, Error };
	HANDLE jobs[] = { job.Get() };
	PROCESS_INFORMATION process = {};
	const auto create = [&] (bool bInJob, FStringView& OutWhat) -> DWORD
	{
		const DWORD attributeCount = bInJob ? 2u : 1u;
		SIZE_T attributeBytes = 0u;
		InitializeProcThreadAttributeList(nullptr, attributeCount, 0u, &attributeBytes);
		std::vector<uint8> attributeStorage(attributeBytes);
		const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeStorage.data());
		if (!InitializeProcThreadAttributeList(attributes, attributeCount, 0u, &attributeBytes))
		{
			OutWhat = "Cannot prepare the handles for";
			return GetLastError();
		}
		STARTUPINFOEXW startup = {};
		startup.StartupInfo.cb = sizeof(startup);
		startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		startup.StartupInfo.hStdInput = Input;
		startup.StartupInfo.hStdOutput = Output;
		startup.StartupInfo.hStdError = Error;
		startup.lpAttributeList = attributes;
		const bool bStarted = UpdateProcThreadAttribute(
			attributes, 0u, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr)
			&& (!bInJob
				|| UpdateProcThreadAttribute(
					attributes, 0u, PROC_THREAD_ATTRIBUTE_JOB_LIST, jobs, sizeof(jobs), nullptr, nullptr))
			&& CreateProcessW(
				Desc.Executable.c_str(), wideCommandLine.GetData(), nullptr, nullptr, TRUE,
				CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
				environment->empty() ? nullptr : const_cast<wchar_t*>(environment->data()),
				Desc.WorkingDir.empty() ? nullptr : Desc.WorkingDir.c_str(), &startup.StartupInfo, &process);
		const DWORD error = bStarted ? ERROR_SUCCESS : GetLastError();
		DeleteProcThreadAttributeList(attributes);
		OutWhat = "Cannot start";
		return error;
	};
	FStringView what;
	DWORD startError = create(job.IsValid(), what);
	if (startError != ERROR_SUCCESS && job.IsValid() && !bJobRequired)
	{
		job.Reset();   // a job it cannot be created in: it runs without one
		startError = create(false, what);
	}
	if (startError != ERROR_SUCCESS)
	{
		return fail(what, startError);
	}
	const CScopedHandle thread(process.hThread);
	Out.Process = process.hProcess;
	Out.ProcessId = static_cast<uint32>(process.dwProcessId);
	Out.Job = job.Release();

	if (ResumeThread(thread.Get()) == static_cast<DWORD>(-1) && bJobRequired)
	{
		// Killed before it ran a single instruction: nothing of it to wait for but its handle.
		const DWORD resumeError = GetLastError();
		TerminateJobObject(Out.Job, 1u);
		WaitForSingleObject(Out.Process, ToolKillWaitMs);
		return fail("Cannot resume", resumeError);
	}
	return true;
}


/**
 * The read end of one of the tool's output streams. Overlapped, so that one thread can wait on both streams, the process
 * and the timeout together: with blocking reads each stream needs a thread of its own, and a stream some other process
 * holds open would keep that thread from ever being joined. While the stream is open one read is in flight, and its event
 * says when it completed - at once or later: a read that completes at once sets it too. Service then takes that read's
 * bytes and starts the next, a buffer at a time, so that a stream that always has more cannot keep its reader from the
 * other stream, the process and the clock. What it reads goes to its sink, on the thread that reads.
 */
class COutputPipe
{
public:
	using FSink = std::function<void(std::span<const uint8>)>;

	// The pipe is named only because anonymous pipes cannot be overlapped; the name is this process's own and the pipe takes
	// one client.
	explicit COutputPipe (FSink InSink)
		: Sink(std::move(InSink))
		, Buffer(ToolPipeBufferBytes)
		, Name(FString::Format("\\\\.\\pipe\\FRT-Tool-{}-{}", ::GetCurrentProcessId(), ++gToolPipeCounter).View())
		, Read(CreateNamedPipeW(
			Name.CStr(),
			PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
			PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
			1u,
			0u,
			ToolPipeBufferBytes,
			0u,
			nullptr))
		, Event(CreateEventW(nullptr, TRUE, FALSE, nullptr))
	{
		Overlapped.hEvent = Event.Get();
	}

	COutputPipe (const COutputPipe&) = delete;
	COutputPipe& operator= (const COutputPipe&) = delete;

	// The write end, inheritable, for the child's standard handles. INVALID_HANDLE_VALUE when it cannot be had.
	[[nodiscard]] HANDLE OpenWriteEnd ()
	{
		if (!Read.IsValid() || !Event.IsValid())
		{
			return INVALID_HANDLE_VALUE;
		}
		SECURITY_ATTRIBUTES security = {};
		security.nLength = sizeof(security);
		security.bInheritHandle = TRUE;
		return CreateFileW(Name.CStr(), GENERIC_WRITE, 0u, &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	}

	// Open: a read is in flight, and GetEvent says when it completed.
	[[nodiscard]] bool IsOpen () const noexcept { return bOpen; }
	[[nodiscard]] HANDLE GetEvent () const noexcept { return Event.Get(); }

	// Starts the next read (the first, once the child holds the write end); the stream has ended when it cannot.
	void StartRead ()
	{
		bOpen = ReadFile(Read.Get(), Buffer.data(), ToolPipeBufferBytes, nullptr, &Overlapped)
			|| GetLastError() == ERROR_IO_PENDING;
		// Otherwise ERROR_BROKEN_PIPE: every write end is closed.
	}

	// The reader's turn for this stream: once the read in flight has completed, its bytes go to the sink and the next read
	// starts. One buffer at most, whatever the stream holds.
	void Service ()
	{
		if (!bOpen || WaitForSingleObject(Event.Get(), 0u) != WAIT_OBJECT_0)
		{
			return;
		}
		DWORD got = 0u;
		if (!GetOverlappedResult(Read.Get(), &Overlapped, &got, FALSE))
		{
			bOpen = false;
			return;
		}
		Append(got);
		StartRead();
	}

	// Reading ends: the read in flight writes into Buffer, so it has to be over before Buffer goes. What it read counts.
	void Abandon ()
	{
		if (bOpen)
		{
			CancelIoEx(Read.Get(), &Overlapped);
			DWORD got = 0u;
			if (GetOverlappedResult(Read.Get(), &Overlapped, &got, TRUE))
			{
				Append(got);
			}
			bOpen = false;
		}
	}

private:
	void Append (DWORD Count) { Sink(std::span<const uint8>(Buffer.data(), Count)); }

	FSink Sink;
	std::vector<uint8> Buffer;
	FWideString Name;
	CScopedHandle Read;
	CScopedHandle Event;
	OVERLAPPED Overlapped = {};
	bool bOpen = false;   // a read is in flight
};


// The null device, inheritable, for a tool's input: a tool that asks a question reads the end of its input rather than
// waiting for ever.
[[nodiscard]] HANDLE OpenNullInput ()
{
	SECURITY_ATTRIBUTES security = {};
	security.nLength = sizeof(security);
	security.bInheritHandle = TRUE;
	return CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, 0u, nullptr);
}


// ---------------- SpawnToolProcess ----------------


/**
 * One output stream of a long-lived tool, as lines: the newest Capacity complete lines. A line ends at '\n', and a '\r' just
 * before it is dropped; the unended last line counts once the stream ends (Finish). A line longer than ToolLineMaxBytes is
 * cut into lines of that many bytes at most, a cut that would split a UTF-8 sequence moved back to its start. The cuts
 * depend on the stream's bytes alone, never on how its reads split them: a line is cut only once two bytes past the cut
 * have arrived, so that a '\n' or "\r\n" right after a full line still just ends it. Lines are UTF-8 as far as the bytes
 * are (FromUtf8Lossy). Not thread-safe: its owner locks.
 */
class CLineRing
{
public:
	explicit CLineRing (uint32 InCapacity)
		: Capacity(InCapacity)
	{}

	void Append (std::span<const uint8> Bytes)
	{
		const char* text = reinterpret_cast<const char*>(Bytes.data());
		const char* const end = text + Bytes.size();
		while (text < end)
		{
			const char* const newline =
				static_cast<const char*>(std::memchr(text, '\n', static_cast<size_t>(end - text)));
			Partial.insert(Partial.end(), text, newline != nullptr ? newline : end);
			// Cut as it grows, so that no line grows without bound. Once two bytes past the cut have arrived, the last byte -
			// the only one that could be the '\r' of a "\r\n" ending the line - is one the cut neither takes nor looks at, so
			// the cut falls where it would if the whole line had come at once.
			while (Partial.size() > ToolLineMaxBytes + 1u)
			{
				EmitPiece();
			}
			if (newline == nullptr)
			{
				break;
			}
			text = newline + 1;
			if (!Partial.empty() && Partial.back() == '\r')
			{
				Partial.pop_back();
			}
			EmitLine();
		}
	}

	// The stream ended: its unended last line is a line.
	void Finish ()
	{
		if (!Partial.empty())
		{
			EmitLine();
		}
	}

	// Appends the lines kept since the last call to Out, oldest first, and forgets them.
	void Take (std::vector<FString>& Out)
	{
		for (FString& line : Lines)
		{
			Out.push_back(std::move(line));
		}
		Lines.clear();
	}

private:
	// The rest of the line, an empty one included, as lines of ToolLineMaxBytes at most.
	void EmitLine ()
	{
		do
		{
			EmitPiece();
		}
		while (!Partial.empty());
	}

	// Partial's first ToolLineMaxBytes bytes, or all of it when it holds no more, as a line. A cut that would split a UTF-8
	// sequence (the byte after it a continuation byte) moves back to the sequence's first byte, unless the bytes there are no
	// UTF-8.
	void EmitPiece ()
	{
		size_t cut = Partial.size();
		if (cut > ToolLineMaxBytes)
		{
			const auto isContinuation = [this] (size_t At)
			{
				return (static_cast<uint8>(Partial[At]) & 0xC0u) == 0x80u;
			};
			cut = ToolLineMaxBytes;
			while (cut > ToolLineMaxBytes - 3u && isContinuation(cut))
			{
				--cut;
			}
			if (isContinuation(cut))
			{
				cut = ToolLineMaxBytes;
			}
		}
		if (Capacity > 0u)
		{
			Lines.push_back(FString::FromUtf8Lossy(FStringView(Partial.data(), static_cast<uint32>(cut))));
			if (Lines.size() > Capacity)
			{
				Lines.pop_front();
			}
		}
		Partial.erase(Partial.begin(), Partial.begin() + static_cast<ptrdiff_t>(cut));
	}

	uint32 Capacity;
	std::deque<FString> Lines;
	std::vector<char> Partial;
};


/**
 * SpawnToolProcess's process (IToolProcess). One drain thread per process reads both streams, overlapped, into the rings:
 * it waits on the two reads, the process and a stop event (WaitForMultipleObjects; no poll, no timeout while the tool
 * runs), and whatever woke it, the process and each stream have their turn. When the tool exits, its job is terminated, so
 * that what it left behind goes with it and cannot hold its output open, and the drain ends once both streams have ended,
 * or ToolDrainGraceMs after the exit.
 */
class CToolProcess final : public IToolProcess
{
public:
	explicit CToolProcess (uint32 OutputLines)
		: Output([this] (std::span<const uint8> Bytes) { Receive(EToolStream::Stdout, Bytes); })
		, Errors([this] (std::span<const uint8> Bytes) { Receive(EToolStream::Stderr, Bytes); })
		, StopEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr))
		, DrainedEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr))
		, Rings { CLineRing(OutputLines), CLineRing(OutputLines) }
	{}

	// Kills it and joins the drain. Only a started one has a drain: Start ends what it started when it fails.
	virtual ~CToolProcess () override
	{
		if (Drain.joinable())
		{
			Kill();
			SetEvent(StopEvent.Get());
			Drain.join();
		}
	}

	// False, with the reason, when it did not start; nothing of it runs then.
	bool Start (const SToolProcessDesc& Desc, FString& OutError)
	{
		const FString executable = FString::FromPath(Desc.Executable);
		if (!StopEvent.IsValid() || !DrainedEvent.IsValid())
		{
			OutError = FString::Format(
				"Cannot make the events for '{}': {}", executable, GetSystemErrorMessage(GetLastError()));
			return false;
		}
		CScopedHandle outputWrite(Output.OpenWriteEnd());
		CScopedHandle errorsWrite(Errors.OpenWriteEnd());
		if (!outputWrite.IsValid() || !errorsWrite.IsValid())
		{
			OutError = FString::Format(
				"Cannot create the pipes for '{}': {}", executable, GetSystemErrorMessage(GetLastError()));
			return false;
		}
		const CScopedHandle input(OpenNullInput());
		if (!input.IsValid())
		{
			OutError = FString::Format(
				"Cannot open the null device for '{}': {}", executable, GetSystemErrorMessage(GetLastError()));
			return false;
		}
		// Killed at once on an unhandled exception, never stopped at a crash dialog, whatever error mode this process has; and
		// killed with everything it started when the job's last handle closes - this process ending however it ends.
		if (!StartTool(
			Desc, input.Get(), outputWrite.Get(), errorsWrite.Get(),
			JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION, true, Tool, OutError))
		{
			return false;
		}
		// The child holds them now. Ours would keep the streams from ever ending.
		outputWrite.Reset();
		errorsWrite.Reset();
		try
		{
			Drain = std::thread([this] { DrainMain(); });
		}
		catch (const std::system_error& Error)
		{
			OutError = FString::Format(
				"Cannot start the output thread of '{}': {}", executable, FString::FromUtf8Lossy(Error.what()));
			TerminateJobObject(Tool.Job, 1u);
			WaitForSingleObject(Tool.Process, ToolKillWaitMs);
			return false;
		}
		return true;
	}

	[[nodiscard]] virtual uint32 GetId () const override { return Tool.ProcessId; }

	[[nodiscard]] virtual bool IsRunning () const override
	{
		return WaitForSingleObject(Tool.Process, 0u) == WAIT_TIMEOUT;
	}

	// Once it has exited, also waits for the drain to have read what it wrote, so that TakeLines after this has its last lines.
	virtual std::optional<int32> WaitExit (uint32 TimeoutMs) override
	{
		if (WaitForSingleObject(Tool.Process, TimeoutMs) != WAIT_OBJECT_0)
		{
			return std::nullopt;
		}
		WaitForSingleObject(DrainedEvent.Get(), 2u * ToolDrainGraceMs);
		DWORD exitCode = 0u;
		if (!GetExitCodeProcess(Tool.Process, &exitCode))
		{
			return std::nullopt;
		}
		return static_cast<int32>(exitCode);
	}

	// TerminateJobObject: the tool and everything it started. Its exit code is then 1.
	virtual void Kill () override
	{
		TerminateJobObject(Tool.Job, 1u);
		WaitForSingleObject(Tool.Process, ToolKillWaitMs);
		WaitForSingleObject(DrainedEvent.Get(), 2u * ToolDrainGraceMs);
	}

	// Appends to Out.
	virtual void TakeLines (EToolStream Stream, std::vector<FString>& Out) override
	{
		const std::lock_guard lock(RingLock);
		Rings[Stream == EToolStream::Stdout ? 0u : 1u].Take(Out);
	}

private:
	void Receive (EToolStream Stream, std::span<const uint8> Bytes)
	{
		const std::lock_guard lock(RingLock);
		Rings[Stream == EToolStream::Stdout ? 0u : 1u].Append(Bytes);
	}

	void DrainMain ()
	{
		ConfigureThread(FString::Format("FRT Tool {}", Tool.ProcessId), EThreadPriority::Normal);
		Output.StartRead();
		Errors.StartRead();

		bool bRunning = true;
		uint64 exitTick = 0u;
		while (bRunning || Output.IsOpen() || Errors.IsOpen())
		{
			// Running: no deadline. Ended: the grace for what it left behind, however busy the streams still are.
			DWORD waitMs = INFINITE;
			if (!bRunning)
			{
				const uint64 waited = GetTickCount64() - exitTick;
				if (waited >= ToolDrainGraceMs)
				{
					break;
				}
				waitMs = static_cast<DWORD>(ToolDrainGraceMs - waited);
			}
			HANDLE waits[4] = { StopEvent.Get() };
			DWORD waitCount = 1u;
			if (bRunning)
			{
				waits[waitCount++] = Tool.Process;
			}
			for (const COutputPipe* pipe : { &Output, &Errors })
			{
				if (pipe->IsOpen())
				{
					waits[waitCount++] = pipe->GetEvent();
				}
			}
			const DWORD signalled = WaitForMultipleObjects(waitCount, waits, FALSE, waitMs);
			if (signalled == WAIT_OBJECT_0 || signalled == WAIT_FAILED)
			{
				break;   // stopped (the destructor), or WAIT_FAILED: not something waiting longer mends
			}
			// WaitForMultipleObjects names the first signalled object alone: whichever woke the drain, the process and each
			// stream have their turn, so that a stream that always has more keeps neither the other one nor the exit waiting.
			if (bRunning && WaitForSingleObject(Tool.Process, 0u) == WAIT_OBJECT_0)
			{
				// What it left behind goes with it: a process of its still holding the streams would hold up the drain.
				bRunning = false;
				exitTick = GetTickCount64();
				TerminateJobObject(Tool.Job, 1u);
			}
			Output.Service();
			Errors.Service();
		}
		Output.Abandon();
		Errors.Abandon();
		{
			const std::lock_guard lock(RingLock);
			Rings[0].Finish();
			Rings[1].Finish();
		}
		SetEvent(DrainedEvent.Get());
	}

	SStartedTool Tool;
	COutputPipe Output;
	COutputPipe Errors;
	CScopedHandle StopEvent;
	CScopedHandle DrainedEvent;
	std::mutex RingLock;
	CLineRing Rings[2];
	std::thread Drain;
};


// ---------------- CreateToolPipe ----------------


/**
 * CreateToolPipe's pipe (IToolPipe): the server end of a byte-mode duplex named pipe, overlapped, so that every wait has a
 * deadline and Close can end it. Each operation runs under a shared lock and waits on its own event and on ClosedEvent;
 * Close signals ClosedEvent, which ends every wait (the operation cancels its I/O and completes it), then closes the handle
 * under the exclusive lock, once no operation can still use it. So Close is safe from any thread. Every other Close - the
 * destructor's too - returns only once that one has finished (CloseEndedEvent): a reader whose wait the Close ended may
 * destroy the pipe at once, while the Close still has its lock and its handle to see to.
 */
class CToolPipe final : public IToolPipe
{
public:
	CToolPipe (FString InName, HANDLE InPipe)
		: Name(std::move(InName))
		, Pipe(InPipe)
		, ClosedEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr))
		, CloseEndedEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr))
		, ConnectEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr))
		, ReadEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr))
		, WriteEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr))
	{}

	// Closes it, or waits for the Close another thread is running to finish.
	virtual ~CToolPipe () override { Close(); }

	[[nodiscard]] bool IsReady () const noexcept
	{
		return Pipe.IsValid() && ClosedEvent.IsValid() && CloseEndedEvent.IsValid() && ConnectEvent.IsValid()
			&& ReadEvent.IsValid() && WriteEvent.IsValid();
	}

	[[nodiscard]] virtual FStringView GetName () const override { return Name.View(); }

	virtual bool WaitForClient (uint32 ExpectedPid, uint32 TimeoutMs) override
	{
		const std::shared_lock lock(Lock);
		if (bClosed.load())
		{
			return false;
		}
		OVERLAPPED overlapped = {};
		overlapped.hEvent = ConnectEvent.Get();
		ResetEvent(overlapped.hEvent);
		bool bConnected = ConnectNamedPipe(Pipe.Get(), &overlapped) != 0;
		if (!bConnected)
		{
			const DWORD error = GetLastError();
			if (error == ERROR_PIPE_CONNECTED)
			{
				bConnected = true;   // a fast client opened the pipe before this wait (M9c [102])
			}
			else if (error == ERROR_IO_PENDING)
			{
				DWORD unused = 0u;
				DWORD result = 0u;
				bConnected = Await(overlapped, ToWaitMs(TimeoutMs), unused, result) == EAwait::Done && result == 0u;
			}
			else if (error == ERROR_NO_DATA)
			{
				// A client came and closed its end already: disconnected, so that the next wait listens again.
				DisconnectNamedPipe(Pipe.Get());
			}
			// Anything else: not a pipe to wait on.
		}
		if (!bConnected)
		{
			return false;
		}
		// Only the process the caller started may speak for it (M9c [53]): another local process that opened the name first
		// is disconnected, and the next WaitForClient listens again (until then a client finds the pipe busy).
		ULONG clientPid = 0u;
		if (!GetNamedPipeClientProcessId(Pipe.Get(), &clientPid) || clientPid != ExpectedPid)
		{
			DisconnectNamedPipe(Pipe.Get());
			return false;
		}
		return true;
	}

	virtual bool Write (std::span<const uint8> Bytes) override
	{
		const std::shared_lock lock(Lock);
		size_t done = 0u;
		while (done < Bytes.size())
		{
			if (bClosed.load())
			{
				return false;
			}
			const DWORD chunk = static_cast<DWORD>(std::min<size_t>(Bytes.size() - done, 1u << 30u));
			OVERLAPPED overlapped = {};
			overlapped.hEvent = WriteEvent.Get();
			ResetEvent(overlapped.hEvent);
			if (!WriteFile(Pipe.Get(), Bytes.data() + done, chunk, nullptr, &overlapped)
				&& GetLastError() != ERROR_IO_PENDING)
			{
				return false;   // ERROR_NO_DATA, ERROR_BROKEN_PIPE: the other end closed
			}
			// No deadline: a write ends when the child has read it, has died (the pipe breaks) or Close ends the wait.
			DWORD written = 0u;
			DWORD result = 0u;
			if (Await(overlapped, INFINITE, written, result) != EAwait::Done || result != 0u || written == 0u)
			{
				return false;
			}
			done += written;
		}
		return true;
	}

	virtual EPipeRead ReadExact (std::span<uint8> Out, uint32 TimeoutMs) override
	{
		const std::shared_lock lock(Lock);
		const uint64 start = GetTickCount64();
		const DWORD totalMs = ToWaitMs(TimeoutMs);
		size_t done = 0u;
		while (done < Out.size())
		{
			if (bClosed.load())
			{
				return EPipeRead::Closed;
			}
			DWORD waitMs = INFINITE;
			if (totalMs != INFINITE)
			{
				const uint64 waited = GetTickCount64() - start;
				waitMs = waited < totalMs ? static_cast<DWORD>(totalMs - waited) : 0u;
			}
			const DWORD chunk = static_cast<DWORD>(std::min<size_t>(Out.size() - done, 1u << 30u));
			OVERLAPPED overlapped = {};
			overlapped.hEvent = ReadEvent.Get();
			ResetEvent(overlapped.hEvent);
			if (!ReadFile(Pipe.Get(), Out.data() + done, chunk, nullptr, &overlapped)
				&& GetLastError() != ERROR_IO_PENDING)
			{
				return ToPipeRead(GetLastError());
			}
			// Completed at once, or pending: either way the event says when, and a pending one is cancelled on the deadline
			// (CancelIoEx, M9c decision 20).
			DWORD got = 0u;
			DWORD result = 0u;
			switch (Await(overlapped, waitMs, got, result))
			{
				case EAwait::Timeout: return EPipeRead::Timeout;
				case EAwait::Closed: return EPipeRead::Closed;
				case EAwait::Done: break;
			}
			if (result != 0u && result != ERROR_MORE_DATA)
			{
				return ToPipeRead(result);
			}
			done += got;
		}
		return EPipeRead::Ok;
	}

	// The child reads the rest of what was written, then EOF: CloseHandle, never DisconnectNamedPipe, which would drop what it
	// has not read yet and give it an error instead of the end of its input. A Close while another runs waits for that one:
	// returning at once would let the caller destroy the pipe under it (its lock, its handle).
	virtual void Close () override
	{
		if (bClosed.exchange(true))
		{
			WaitForSingleObject(CloseEndedEvent.Get(), INFINITE);
			return;
		}
		SetEvent(ClosedEvent.Get());
		{
			const std::unique_lock lock(Lock);
			Pipe.Reset();
		}
		// This call's last use of the pipe: a waiting Close, the destructor's, may let it go once this is set.
		SetEvent(CloseEndedEvent.Get());
	}

private:
	enum class EAwait : uint8
	{
		Done,      // the operation completed, with OutResult its error (0: success)
		Timeout,   // the deadline passed first; the operation was cancelled
		Closed,    // Close was called; the operation was cancelled
	};

	// TimeoutMs as a wait takes it: UINT32_MAX waits without a deadline.
	[[nodiscard]] static DWORD ToWaitMs (uint32 TimeoutMs) noexcept
	{
		return TimeoutMs == UINT32_MAX ? INFINITE : static_cast<DWORD>(TimeoutMs);
	}

	[[nodiscard]] static EPipeRead ToPipeRead (DWORD Error) noexcept
	{
		return Error == ERROR_BROKEN_PIPE || Error == ERROR_PIPE_NOT_CONNECTED || Error == ERROR_NO_DATA
				|| Error == ERROR_OPERATION_ABORTED
			? EPipeRead::Closed
			: EPipeRead::Error;
	}

	// Waits for an operation started on Pipe with Overlapped until WaitMs or Close; one that did not complete in time is
	// cancelled. Either way the operation is over when this returns: Overlapped and the operation's buffer are the caller's
	// locals. An operation that completed while it was being cancelled counts as Done, so no byte it moved is lost.
	EAwait Await (OVERLAPPED& Overlapped, DWORD WaitMs, DWORD& OutBytes, DWORD& OutResult)
	{
		const HANDLE waits[] = { Overlapped.hEvent, ClosedEvent.Get() };
		const DWORD signalled = WaitForMultipleObjects(2u, waits, FALSE, WaitMs);
		EAwait outcome = signalled == WAIT_OBJECT_0 ? EAwait::Done
			: signalled == WAIT_TIMEOUT ? EAwait::Timeout
			: EAwait::Closed;
		if (outcome != EAwait::Done)
		{
			CancelIoEx(Pipe.Get(), &Overlapped);
		}
		OutBytes = 0u;
		const bool bOk = GetOverlappedResult(Pipe.Get(), &Overlapped, &OutBytes, TRUE) != 0;
		OutResult = bOk ? 0u : GetLastError();
		if (outcome != EAwait::Done && OutResult != ERROR_OPERATION_ABORTED)
		{
			outcome = EAwait::Done;
		}
		return outcome;
	}

	FString Name;
	CScopedHandle Pipe;
	CScopedHandle ClosedEvent;
	CScopedHandle CloseEndedEvent;   // set by the first Close once it has finished
	CScopedHandle ConnectEvent;
	CScopedHandle ReadEvent;
	CScopedHandle WriteEvent;
	std::atomic<bool> bClosed = false;
	std::shared_mutex Lock;   // operations shared, Close's handle release exclusive
};


// ---------------- Locating tools ----------------

// FOLDERID's path, or empty.
[[nodiscard]] std::filesystem::path GetKnownFolder (const KNOWNFOLDERID& Id)
{
	PWSTR text = nullptr;
	std::filesystem::path folder;
	if (SUCCEEDED(SHGetKnownFolderPath(Id, KF_FLAG_DEFAULT, nullptr, &text)) && text != nullptr)
	{
		folder = std::filesystem::path(text);
	}
	CoTaskMemFree(text);
	return folder;
}
}


uint32 GetCurrentProcessId () noexcept
{
	return static_cast<uint32>(::GetCurrentProcessId());
}

int64 GetProcessStartTime () noexcept
{
	static const int64 startTime = []
	{
		FILETIME creation = {};
		FILETIME exit = {};
		FILETIME kernel = {};
		FILETIME user = {};
		return GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)
			? windows::ToFileTime(creation)
			: 0;
	}();
	return startTime;
}

std::optional<int64> GetProcessStartTime (uint32 ProcessId) noexcept
{
	const CScopedHandle process(
		ProcessId != 0u ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, ProcessId) : nullptr);
	DWORD exitCode = 0u;
	FILETIME creation = {};
	FILETIME exit = {};
	FILETIME kernel = {};
	FILETIME user = {};
	// One that has ended has its number still while somebody holds a handle of it.
	const bool bRuns =
		process.IsValid() && GetExitCodeProcess(process.Get(), &exitCode) != FALSE && exitCode == STILL_ACTIVE;
	return bRuns && GetProcessTimes(process.Get(), &creation, &exit, &kernel, &user) != FALSE
		? std::optional<int64>(windows::ToFileTime(creation))
		: std::nullopt;
}

void ExitOnCrash (int32 ExitCode) noexcept
{
	gCrashExitCode = ExitCode;
	gUnattended = true;
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
	SetUnhandledExceptionFilter(&OnUnhandledException);
	_set_abort_behavior(0u, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
	std::signal(SIGABRT, &OnAbort);
	_set_invalid_parameter_handler(&OnInvalidParameter);
	// A failed C assert() prints to stderr and aborts (above) in a windowed program as well, where the CRT
	// would ask Abort, Retry or Ignore in a message box; the CRT's runtime error messages print too.
	_set_error_mode(_OUT_TO_STDERR);
#if defined(_DEBUG)
	// The debug CRT's assertion and error reports (a debug iterator's, a failed _ASSERTE) print
	// instead of asking Abort, Retry or Ignore. The release CRT has none.
	_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
	_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
}

bool IsUnattended () noexcept
{
	return gUnattended.load();
}

SToolProcessResult RunToolProcess (const SToolProcessDesc& Desc)
{
	SToolProcessResult result;
	const auto fail = [&result, &Desc] (FStringView What, DWORD Error)
	{
		result.Stderr =
			FString::Format("{} '{}': {}", What, FString::FromPath(Desc.Executable), GetSystemErrorMessage(Error));
		return result;
	};

	std::vector<uint8> errorBytes;
	COutputPipe output([&result] (std::span<const uint8> Bytes)
	{
		result.Stdout.insert(result.Stdout.end(), Bytes.begin(), Bytes.end());
	});
	COutputPipe errors([&errorBytes] (std::span<const uint8> Bytes)
	{
		errorBytes.insert(errorBytes.end(), Bytes.begin(), Bytes.end());
	});
	CScopedHandle outputWrite(output.OpenWriteEnd());
	CScopedHandle errorsWrite(errors.OpenWriteEnd());
	if (!outputWrite.IsValid() || !errorsWrite.IsValid())
	{
		return fail("Cannot create the pipes for", GetLastError());
	}
	const CScopedHandle input(OpenNullInput());
	if (!input.IsValid())
	{
		return fail("Cannot open the null device for", GetLastError());
	}

	// Without a job (the OS refused) only the tool itself can be killed, and the drain's grace covers what it left holding
	// the pipes.
	SStartedTool tool;
	if (!StartTool(
		Desc, input.Get(), outputWrite.Get(), errorsWrite.Get(), JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE, false, tool,
		result.Stderr))
	{
		return result;
	}
	result.bStarted = true;

	// The child holds them now. Ours would keep the streams from ever ending.
	outputWrite.Reset();
	errorsWrite.Reset();
	output.StartRead();
	errors.StartRead();

	const auto kill = [&tool]
	{
		if (tool.Job != nullptr)
		{
			TerminateJobObject(tool.Job, 1u);
		}
		else
		{
			TerminateProcess(tool.Process, 1u);
		}
	};

	const uint64 startTick = GetTickCount64();
	uint64 drainStart = 0u;
	bool bRunning = true;
	while (bRunning || output.IsOpen() || errors.IsOpen())
	{
		// Running: until the timeout. Ended or killed: the grace. Both are looked at on every turn, however busy the streams
		// are.
		const bool bDraining = !bRunning || result.bTimedOut || result.bStopped;
		const uint64 waited = GetTickCount64() - (bDraining ? drainStart : startTick);
		const uint64 limit = bDraining ? ToolDrainGraceMs : Desc.TimeoutMs;
		const bool bPolled = !bDraining && Desc.ShouldStop != nullptr;
		const bool bStop = bPolled && Desc.ShouldStop();
		if (waited >= limit || bStop)
		{
			if (bDraining)
			{
				break;
			}
			(bStop ? result.bStopped : result.bTimedOut) = true;
			drainStart = GetTickCount64();
			kill();
			continue;
		}

		HANDLE waits[3];
		DWORD waitCount = 0u;
		if (bRunning)
		{
			waits[waitCount++] = tool.Process;
		}
		for (const COutputPipe* pipe : { &output, &errors })
		{
			if (pipe->IsOpen())
			{
				waits[waitCount++] = pipe->GetEvent();
			}
		}
		const uint64 patience = bPolled ? (std::min)(limit - waited, uint64 { kToolStopPollMs }) : limit - waited;
		if (WaitForMultipleObjects(waitCount, waits, FALSE, static_cast<DWORD>(patience)) == WAIT_FAILED)
		{
			// Not something waiting longer mends.
			kill();
			break;
		}
		// WaitForMultipleObjects names the first signalled object alone: whichever woke the wait, the process and each stream
		// have their turn, so that a stream that always has more keeps neither the other one, nor the exit, nor the clock
		// waiting.
		if (bRunning && WaitForSingleObject(tool.Process, 0u) == WAIT_OBJECT_0)
		{
			// What it left behind goes with it: a process of its still holding the streams would hold up this wait.
			bRunning = false;
			drainStart = GetTickCount64();
			kill();
		}
		output.Service();
		errors.Service();
	}
	output.Abandon();
	errors.Abandon();

	DWORD exitCode = 0u;
	if (!result.bTimedOut && !result.bStopped && GetExitCodeProcess(tool.Process, &exitCode))
	{
		result.ExitCode = static_cast<int32>(exitCode);
	}
	result.Stderr = FString::FromUtf8Lossy(
		FStringView(reinterpret_cast<const char*>(errorBytes.data()), static_cast<uint32>(errorBytes.size())));
	return result;
}

std::filesystem::path FindOnPath (FStringView Name)
{
	if (Name.IsEmpty() || Name.Contains('/') || Name.Contains('\\') || Name.Contains(':'))
	{
		return {};
	}
	const std::optional<FString> path = GetEnvironmentValue("PATH");
	if (!path.has_value())
	{
		return {};
	}
	// A bare name is an .exe: nothing else starts without a shell.
	const FString file = Name.EndsWith<ESearchCase::IgnoreCaseAscii>(".exe") ? FString(Name) : FString(Name) + ".exe";
	for (const FStringView entry : path->View().Split(';', EStringSplit::SkipEmpty | EStringSplit::Trim))
	{
		// A relative entry ("." is the classic) is the working directory's search this function exists to avoid.
		const std::filesystem::path directory = entry.TrimQuotes().ToPath();
		if (!directory.is_absolute())
		{
			continue;
		}
		const std::filesystem::path candidate = directory / file.ToPath();
		if (const std::optional<SFileStat> stat = Stat(candidate); stat.has_value() && !stat->bDirectory)
		{
			return candidate;
		}
	}
	return {};
}

std::unique_ptr<IToolPipe> CreateToolPipe (FStringView Name, FString* OutError)
{
	const FWideString wideName(Name);
	if (wideName.Len() <= LocalPipePrefixUnits
		|| CompareNames(ToSpan(wideName).first(LocalPipePrefixUnits), FWideSpan(LocalPipePrefix, LocalPipePrefixUnits))
			!= CSTR_EQUAL)
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format(
				"Cannot create the pipe '{}': a tool pipe's name is a local pipe's, \"\\\\.\\pipe\\<name>\"", Name);
		}
		return nullptr;
	}
	// The default DACL; one instance, and only if no pipe of that name exists (no other process can have made it first and
	// so be the one the child talks to); never a client from another machine, the SMB loopback's included (M9c decision 20).
	const HANDLE pipe = CreateNamedPipeW(
		wideName.CStr(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
		PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1u, ToolPipeBufferBytes,
		ToolPipeBufferBytes, 0u, nullptr);
	if (pipe == INVALID_HANDLE_VALUE)
	{
		const DWORD error = GetLastError();
		if (OutError != nullptr)
		{
			*OutError = FString::Format(
				"Cannot create the pipe '{}'{}: {}", Name,
				error == ERROR_ACCESS_DENIED || error == ERROR_PIPE_BUSY ? " (a pipe of that name exists)" : "",
				GetSystemErrorMessage(error));
		}
		return nullptr;
	}
	auto toolPipe = std::make_unique<CToolPipe>(FString(Name), pipe);
	if (!toolPipe->IsReady())
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format(
				"Cannot make the events of the pipe '{}': {}", Name, GetSystemErrorMessage(GetLastError()));
		}
		return nullptr;
	}
	return toolPipe;
}

std::unique_ptr<IToolProcess> SpawnToolProcess (const SToolProcessDesc& Desc, FString* OutError)
{
	auto process = std::make_unique<CToolProcess>(Desc.OutputLines);
	FString error;
	if (!process->Start(Desc, error))
	{
		if (OutError != nullptr)
		{
			*OutError = std::move(error);
		}
		return nullptr;
	}
	return process;
}

std::optional<std::filesystem::path> FindSteamRoot ()
{
	// RegGetValueW's RRF_RT_REG_SZ ends the value with a nul. Asked twice: once for its size, once for it; a value that grew
	// in between is asked for again.
	constexpr const wchar_t* Key = L"Software\\Valve\\Steam";
	constexpr const wchar_t* Value = L"SteamPath";
	std::vector<wchar_t> text;
	for (uint32 attempt = 0u; attempt < 3u; ++attempt)
	{
		DWORD bytes = 0u;
		if (RegGetValueW(HKEY_CURRENT_USER, Key, Value, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS
			|| bytes == 0u)
		{
			return std::nullopt;
		}
		text.assign(bytes / sizeof(wchar_t) + 1u, L'\0');
		bytes = static_cast<DWORD>(text.size() * sizeof(wchar_t));
		const LSTATUS status = RegGetValueW(HKEY_CURRENT_USER, Key, Value, RRF_RT_REG_SZ, nullptr, text.data(), &bytes);
		if (status == ERROR_SUCCESS)
		{
			break;
		}
		if (status != ERROR_MORE_DATA || attempt == 2u)
		{
			return std::nullopt;
		}
	}
	// "c:/program files (x86)/steam" on this machine: as Windows spells it once normalized. A value that is not an absolute
	// path, or names no folder (Steam uninstalled, its key left behind), is no Steam.
	const wchar_t* value = text.data();
	const std::filesystem::path root(value);
	if (root.empty() || !root.is_absolute())
	{
		return std::nullopt;
	}
	const std::filesystem::path normal = NormalizePath(root);
	if (const std::optional<SFileStat> stat = Stat(normal); !stat.has_value() || !stat->bDirectory)
	{
		return std::nullopt;
	}
	return normal;
}

std::vector<std::filesystem::path> GetProgramFilesDirs ()
{
	// A 64-bit process's FOLDERID_ProgramFiles is "C:\Program Files", and FOLDERID_ProgramFilesX86 "C:\Program Files (x86)";
	// on a 32-bit Windows they are one folder, listed once.
	std::vector<std::filesystem::path> folders;
	for (const KNOWNFOLDERID* id : { &FOLDERID_ProgramFiles, &FOLDERID_ProgramFilesX86 })
	{
		std::filesystem::path folder = GetKnownFolder(*id);
		if (folder.empty())
		{
			continue;
		}
		bool bListed = false;
		for (const std::filesystem::path& listed : folders)
		{
			bListed = bListed
				|| CompareNames(
					FWideSpan(listed.native().data(), listed.native().size()),
					FWideSpan(folder.native().data(), folder.native().size())) == CSTR_EQUAL;
		}
		if (!bListed)
		{
			folders.push_back(std::move(folder));
		}
	}
	return folders;
}

std::optional<SFileVersion> GetExecutableVersion (const std::filesystem::path& Exe)
{
	// The language-neutral resource, where VS_FIXEDFILEINFO is: no MUI file is looked for. Windows answers 6.2 for the
	// Major.Minor of its own files in its system folders to a process not manifested for Windows 8.1 or later (a
	// compatibility lie of GetFileVersionInfo); a tool's executable is no system file, and reads as it is.
	const std::filesystem::path win32 = windows::ToWin32Path(Exe);
	DWORD unused = 0u;
	const DWORD size = GetFileVersionInfoSizeExW(FILE_VER_GET_NEUTRAL, win32.c_str(), &unused);
	if (size == 0u)
	{
		return std::nullopt;
	}
	std::vector<uint8> data(size);
	if (!GetFileVersionInfoExW(FILE_VER_GET_NEUTRAL, win32.c_str(), 0u, size, data.data()))
	{
		return std::nullopt;
	}
	void* fixed = nullptr;
	UINT fixedBytes = 0u;
	if (!VerQueryValueW(data.data(), L"\\", &fixed, &fixedBytes) || fixed == nullptr
		|| fixedBytes < sizeof(VS_FIXEDFILEINFO))
	{
		return std::nullopt;
	}
	VS_FIXEDFILEINFO info = {};
	std::memcpy(&info, fixed, sizeof(info));
	if (info.dwSignature != VS_FFI_SIGNATURE)
	{
		return std::nullopt;
	}
	SFileVersion version;
	version.Major = HIWORD(info.dwFileVersionMS);
	version.Minor = LOWORD(info.dwFileVersionMS);
	version.Build = HIWORD(info.dwFileVersionLS);
	version.Revision = LOWORD(info.dwFileVersionLS);
	return version;
}

FStringView GetExecutableSuffix () noexcept
{
	return ".exe";
}
}
