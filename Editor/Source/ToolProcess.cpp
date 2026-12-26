#include "ToolProcess.h"

#include <vector>

#include <Windows.h>

#include "EnginePaths.h"
#include "Containers/WideString.h"
#include "Platform/Platform.h"


namespace frt::editor
{
CToolProcess::~CToolProcess ()
{
	Cancel();
	Close();
}

bool CToolProcess::Start (FStringView CommandLine, const std::filesystem::path& WorkingDir)
{
	if (IsRunning())
	{
		return false;
	}
	Close();
	{
		std::lock_guard lock(OutputMutex);
		Output.Clear();
		PendingLine.Clear();
		ExitCode.reset();
	}

	const auto fail = [this] (const char* What)
	{
		const DWORD error = GetLastError();
		std::lock_guard lock(OutputMutex);
		Output.Append(What).Append(" (error ").AppendNumber(error).Append(")\n");
		ExitCode = -1;
		return false;
	};

	// The child writes its output and errors into one pipe; reads from NUL.
	SECURITY_ATTRIBUTES inheritable { sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
	HANDLE read = nullptr;
	HANDLE write = nullptr;
	if (!CreatePipe(&read, &write, &inheritable, 0u))
	{
		return fail("cannot create a pipe");
	}
	SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0u);
	HANDLE input =
		CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, 0u, nullptr);

	STARTUPINFOEXW startup {};
	startup.StartupInfo.cb = sizeof(startup.StartupInfo);
	startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	startup.StartupInfo.hStdInput = input;
	startup.StartupInfo.hStdOutput = write;
	startup.StartupInfo.hStdError = write;

	// Only these two reach the command. Inheriting by default would also hand it whatever inheritable handle another thread
	// holds at that moment - the write end of a tool's output pipe that the platform layer is just giving its own child
	// (RunToolProcess, SpawnToolProcess) - and the build would hold that tool's output open after the tool ended.
	HANDLE inherited[] = { input, write };
	SIZE_T attributeBytes = 0u;
	InitializeProcThreadAttributeList(nullptr, 1u, 0u, &attributeBytes);
	std::vector<uint8> attributeStorage(attributeBytes);
	const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeStorage.data());
	const bool bAttributes =
		input != INVALID_HANDLE_VALUE && InitializeProcThreadAttributeList(attributes, 1u, 0u, &attributeBytes);
	if (bAttributes
		&& UpdateProcThreadAttribute(
			attributes, 0u, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr))
	{
		startup.StartupInfo.cb = sizeof(startup);
		startup.lpAttributeList = attributes;
	}

	// MSBuild's worker nodes would otherwise stay behind after a build, holding the pipe.
	SetEnvironmentVariableW(L"MSBUILDDISABLENODEREUSE", L"1");

	// cmd.exe /s /c "<command line>": runs batch files, and keeps the command's own quotes. Its
	// console is switched to UTF-8 first, so the tools that write in the console's code page
	// (MSBuild, the compiler) write UTF-8; a line in anything else is decoded as it arrives (ReadOutput).
	FWideString command = ToWide(FString::Format("cmd.exe /d /s /c \"chcp 65001>nul & {}\"", CommandLine));
	PROCESS_INFORMATION process {};
	const BOOL started = CreateProcessW(
		nullptr, command.GetData(), nullptr, nullptr, TRUE,
		CREATE_NO_WINDOW | CREATE_SUSPENDED | (startup.lpAttributeList != nullptr ? EXTENDED_STARTUPINFO_PRESENT : 0u),
		nullptr, WorkingDir.empty() ? nullptr : WorkingDir.c_str(), &startup.StartupInfo, &process);
	if (bAttributes)
	{
		DeleteProcThreadAttributeList(attributes);
	}
	CloseHandle(write);
	if (input != INVALID_HANDLE_VALUE)
	{
		CloseHandle(input);
	}
	if (!started)
	{
		CloseHandle(read);
		return fail("cannot start the command");
	}

	// Everything it starts goes with it.
	Job = CreateJobObjectW(nullptr, nullptr);
	if (Job)
	{
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits {};
		limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		SetInformationJobObject(Job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
		AssignProcessToJobObject(Job, process.hProcess);
	}
	ResumeThread(process.hThread);
	CloseHandle(process.hThread);

	Process = process.hProcess;
	OutputRead = read;
	Reader = std::thread([this] { ReadOutput(); });
	return true;
}

void CToolProcess::ReadOutput ()
{
	char buffer[4096];
	const auto readAvailable = [&] ()
	{
		DWORD available = 0u;
		DWORD count = 0u;
		if (!PeekNamedPipe(OutputRead, nullptr, 0u, nullptr, &available, nullptr) || available == 0u
			|| !ReadFile(OutputRead, buffer, available < sizeof(buffer) ? available : sizeof(buffer), &count, nullptr))
		{
			return false;
		}
		// Bytes, whatever they encode: a chunk may end inside a character, so only complete lines are
		// decoded (each once), and the rest waits for its '\n'.
		std::lock_guard lock(OutputMutex);
		for (DWORD i = 0u; i < count; ++i)
		{
			if (buffer[i] != '\r')
			{
				PendingLine.AppendChar(buffer[i]);
			}
		}
		const uint32 lineEnd = PendingLine.FindLast('\n');
		if (lineEnd != FString::NotFound)
		{
			Output.Append(platform::DecodeToolOutput(PendingLine.View().Left(lineEnd + 1u)));
			PendingLine.RemoveAt(0, lineEnd + 1u);
		}
		return true;
	};
	// Until the command exits - not until the pipe closes: a process it started may outlive it
	// holding the pipe (a build server), and must not keep the command running here.
	while (true)
	{
		if (readAvailable())
		{
			continue;
		}
		if (WaitForSingleObject(Process, 20u) != WAIT_TIMEOUT)
		{
			while (readAvailable())
			{}
			break;
		}
	}
	DWORD code = 1u;
	GetExitCodeProcess(Process, &code);
	std::lock_guard lock(OutputMutex);
	// The last line, which may have no '\n'.
	Output.Append(platform::DecodeToolOutput(PendingLine));
	PendingLine.Clear();
	ExitCode = static_cast<int>(code);
}

void CToolProcess::Cancel ()
{
	if (Job)
	{
		TerminateJobObject(Job, 1u);
	}
	else if (Process)
	{
		TerminateProcess(Process, 1u);
	}
}

void CToolProcess::Close ()
{
	if (Reader.joinable())
	{
		Reader.join();
	}
	for (void** handle : { &Process, &Job, &OutputRead })
	{
		if (*handle)
		{
			CloseHandle(*handle);
			*handle = nullptr;
		}
	}
}

bool CToolProcess::IsRunning () const
{
	std::lock_guard lock(OutputMutex);
	return Process != nullptr && !ExitCode.has_value();
}

std::optional<int> CToolProcess::GetExitCode () const
{
	std::lock_guard lock(OutputMutex);
	return ExitCode;
}

FString CToolProcess::GetOutput () const
{
	std::lock_guard lock(OutputMutex);
	// The line still being written shows once it is valid UTF-8 so far; one in another code page, or
	// one whose last character has not fully arrived, waits for its '\n' (or the end).
	if (PendingLine.IsEmpty() || !PendingLine.IsValidUtf8())
	{
		return Output;
	}
	return Output + PendingLine.View();
}

bool StartDetached (
	const std::filesystem::path& Executable,
	FStringView Arguments,
	const std::filesystem::path& WorkingDir)
{
	FString commandLine = QuoteArgument(Executable);
	if (!Arguments.IsEmpty())
	{
		commandLine << ' ' << Arguments;
	}
	FWideString command = ToWide(commandLine);
	STARTUPINFOW startup {};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process {};
	if (!CreateProcessW(
		Executable.c_str(), command.GetData(), nullptr, nullptr, FALSE, 0u, nullptr,
		WorkingDir.empty() ? nullptr : WorkingDir.c_str(), &startup, &process))
	{
		return false;
	}
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return true;
}

int RunAndWait (const std::filesystem::path& Executable, FStringView Arguments, const std::filesystem::path& WorkingDir)
{
	FWideString command = ToWide(QuoteArgument(Executable) + " " + Arguments);
	STARTUPINFOW startup {};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process {};
	if (!CreateProcessW(
		Executable.c_str(), command.GetData(), nullptr, nullptr, FALSE, 0u, nullptr,
		WorkingDir.empty() ? nullptr : WorkingDir.c_str(), &startup, &process))
	{
		return -1;
	}
	WaitForSingleObject(process.hProcess, INFINITE);
	DWORD code = 1u;
	GetExitCodeProcess(process.hProcess, &code);
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return static_cast<int>(code);
}

bool StartCommand (FStringView CommandLine, const std::filesystem::path& WorkingDir, bool bConsole)
{
	FWideString command = ToWide(FString::Format("cmd.exe /d /s /c \"{}\"", CommandLine));
	STARTUPINFOW startup {};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process {};
	if (!CreateProcessW(
		nullptr, command.GetData(), nullptr, nullptr, FALSE, bConsole ? CREATE_NEW_CONSOLE : CREATE_NO_WINDOW,
		nullptr, WorkingDir.empty() ? nullptr : WorkingDir.c_str(), &startup, &process))
	{
		return false;
	}
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return true;
}

bool StartEngineTool (FStringView Arguments)
{
	return StartCommand(
		QuoteArgument(paths::GetEngineDir() / "FRT.bat") + " " + Arguments, paths::GetEngineDir(), false);
}

FString QuoteArgument (const std::filesystem::path& Path)
{
	// Paths hold no quotes. Backslashes before the closing quote are doubled, or the program
	// reading the argument would take the last one as escaping the quote (a drive root, D:\).
	const FString text = FString::FromPath(Path, EPathStyle::Preferred);
	const uint32 trailing = text.Len() - text.View().TrimEnd("\\").Len();
	FString quoted;
	quoted.Reserve(text.Len() + trailing + 2u);
	quoted << '"' << text;
	quoted.AppendChars('\\', trailing);
	quoted << '"';
	return quoted;
}
}
