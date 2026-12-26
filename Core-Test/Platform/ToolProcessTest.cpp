// A long-lived tool process and its pipe (Platform/Process.h; design §8.15, M9c decisions 19 and 20), the external-tool
// bridge's platform layer. The invariants, each with a Core-Test child mode as the tool:
// - SpawnToolProcess starts it with the descriptor's environment - this process's, minus UnsetEnvironment (a name in any
//   case, or a prefix ending in '*'), plus SetEnvironment, plus TEMP and TMP for TempDir - and RunToolProcess, which shares
//   the spawn routine, does the same;
// - both its streams are drained into rings of the last OutputLines lines, so a chatty tool never blocks; the drain takes
//   the streams and the exit in turn, so a stream that always has more starves neither the other nor the exit; a line
//   longer than 64 KiB is cut by its bytes alone, never by how the reads fell;
// - it runs in a job: destroying the IToolProcess ends it and everything it started, and so does its host dying without
//   destroying it (KILL_ON_JOB_CLOSE); an unhandled exception ends it at once, never at a crash dialog, whatever error mode
//   its host gave it (DIE_ON_UNHANDLED_EXCEPTION);
// - the pipe is local, one instance, made only if no pipe of that name exists, and refuses a remote client; a client that
//   opened it before the wait is connected; only the expected process may be its client; its waits time out, and Close
//   ends them from any thread and gives the client EOF; a reader whose wait a Close ended may destroy the pipe at once.
// RunToolProcess's own tests are in ProcessTest.cpp, unchanged.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <process.h>

#include "Containers/String.h"
#include "Containers/WideString.h"
#include "Platform/FileSystem.h"
#include "Platform/Module.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

#include <Windows.h>
#include <winsvc.h>

using namespace frt;


namespace
{
// Straight to the handle: the CRT's stdout turns \n into \r\n, and the tests compare lines.
void WriteTo (DWORD Stream, FStringView Text)
{
	DWORD written = 0u;
	WriteFile(GetStdHandle(Stream), Text.GetData(), Text.Len(), &written, nullptr);
}

FString ModeSwitch (FStringView Mode)
{
	return FString(test::ChildModeSwitch) + Mode;
}

// The client end of a tool pipe, opened as a child opens it: synchronous, read and write.
HANDLE OpenPipeClient (FStringView Name)
{
	const FWideString name(Name);
	HANDLE pipe = CreateFileW(name.CStr(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, 0u, nullptr);
	if (pipe == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY && WaitNamedPipeW(name.CStr(), 5000u))
	{
		pipe = CreateFileW(name.CStr(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, 0u, nullptr);
	}
	return pipe;
}

// All of Count bytes, through short reads; false at the end of the pipe or on an error.
bool ReadAll (HANDLE Pipe, void* Out, uint32 Count)
{
	for (uint32 done = 0u; done < Count;)
	{
		DWORD got = 0u;
		if (!ReadFile(Pipe, static_cast<uint8*>(Out) + done, Count - done, &got, nullptr) || got == 0u)
		{
			return false;
		}
		done += got;
	}
	return true;
}

bool WriteAll (HANDLE Pipe, const void* Bytes, uint32 Count)
{
	for (uint32 done = 0u; done < Count;)
	{
		DWORD written = 0u;
		if (!WriteFile(Pipe, static_cast<const uint8*>(Bytes) + done, Count - done, &written, nullptr) || written == 0u)
		{
			return false;
		}
		done += written;
	}
	return true;
}

// "<pid>\n", the newline last: a reader that sees it knows the number is whole.
void WritePid (const std::filesystem::path& File)
{
	(void)platform::WriteFileBytes(File, FString::Format("{}\n", ::GetCurrentProcessId()).View().AsBytes());
}

std::optional<uint32> ReadPid (const std::filesystem::path& File)
{
	const std::optional<FString> text = platform::ReadFileText(File);
	if (!text.has_value() || !text->View().EndsWith("\n"))
	{
		return std::nullopt;
	}
	const std::optional<int32> pid = text->View().TrimEnd("\n").ToInt32();
	return pid.has_value() && *pid > 0 ? std::optional<uint32>(static_cast<uint32>(*pid)) : std::nullopt;
}

void SleepLong ()
{
	std::this_thread::sleep_for(std::chrono::seconds(120));
}

// "tool-pipe-echo <pipe> <exit code>": opens the pipe, sends every frame (a little-endian uint32 length, then that many
// bytes) back as it came, and at the end of its input says "eof" and exits with <exit code>.
int RunPipeEcho (std::span<const FString> Arguments)
{
	if (Arguments.size() != 2u)
	{
		return 2;
	}
	const HANDLE pipe = OpenPipeClient(Arguments[0]);
	if (pipe == INVALID_HANDLE_VALUE)
	{
		return 10;
	}
	for (;;)
	{
		uint32 length = 0u;
		if (!ReadAll(pipe, &length, sizeof(length)))
		{
			break;
		}
		std::vector<uint8> payload(length);
		if (!ReadAll(pipe, payload.data(), length) || !WriteAll(pipe, &length, sizeof(length))
			|| !WriteAll(pipe, payload.data(), length))
		{
			CloseHandle(pipe);
			return 11;
		}
	}
	CloseHandle(pipe);
	WriteTo(STD_OUTPUT_HANDLE, "eof\n");
	return Arguments[1].View().ToInt32().value_or(99);
}

const bool bPipeEchoRegistered = test::RegisterChildMode("tool-pipe-echo", &RunPipeEcho);

// "tool-pipe-early <pipe>": opens the pipe at once, says "opened", and reads until its end: a fast tool that connects before
// its host waits.
int RunPipeEarly (std::span<const FString> Arguments)
{
	const HANDLE pipe = Arguments.size() == 1u ? OpenPipeClient(Arguments[0]) : INVALID_HANDLE_VALUE;
	if (pipe == INVALID_HANDLE_VALUE)
	{
		return 10;
	}
	WriteTo(STD_OUTPUT_HANDLE, "opened\n");
	uint8 byte = 0u;
	while (ReadAll(pipe, &byte, 1u))
	{}
	CloseHandle(pipe);
	return 0;
}

const bool bPipeEarlyRegistered = test::RegisterChildMode("tool-pipe-early", &RunPipeEarly);

// "tool-spawn-env <names>...": for each name "<name>=<value>" or "<name>!" when it is not set, then "<name>#<n>", the number of
// variables of that name in any case in its environment block; last "temp-path=<the OS's temporary directory>".
int RunSpawnEnv (std::span<const FString> Arguments)
{
	std::vector<std::wstring> names;
	if (const LPWCH strings = GetEnvironmentStringsW(); strings != nullptr)
	{
		for (const wchar_t* entry = strings; *entry != L'\0'; entry += wcslen(entry) + 1u)
		{
			const wchar_t* equals = wcschr(entry + 1, L'=');
			names.emplace_back(entry, equals != nullptr ? static_cast<size_t>(equals - entry) : wcslen(entry));
		}
		FreeEnvironmentStringsW(strings);
	}
	for (const FString& name : Arguments)
	{
		const std::optional<FString> value = platform::GetEnvironmentValue(name);
		WriteTo(
			STD_OUTPUT_HANDLE,
			value.has_value() ? FString::Format("{}={}\n", name, *value) : FString::Format("{}!\n", name));
		const FWideString wide(name.View());
		const auto count = std::count_if(names.begin(), names.end(), [&wide] (const std::wstring& Entry)
		{
			return CompareStringOrdinal(
				Entry.c_str(), static_cast<int>(Entry.size()), wide.CStr(), static_cast<int>(wide.Len()), TRUE)
				== CSTR_EQUAL;
		});
		WriteTo(STD_OUTPUT_HANDLE, FString::Format("{}#{}\n", name, static_cast<int64>(count)));
	}
	std::error_code ec;
	WriteTo(
		STD_OUTPUT_HANDLE,
		FString::Format(
			"temp-path={}\n", FString::FromPath(platform::NormalizePath(std::filesystem::temp_directory_path(ec)))));
	return 0;
}

const bool bSpawnEnvRegistered = test::RegisterChildMode("tool-spawn-env", &RunSpawnEnv);

// "tool-spawn-chatty <lines>": "out <i>" on stdout and "err <i>" on stderr for each i below <lines>, in large writes, far
// past what a pipe holds; then "out end" and "err end" without a newline.
int RunSpawnChatty (std::span<const FString> Arguments)
{
	const int32 lines = Arguments.empty() ? 0 : Arguments[0].View().ToInt32().value_or(0);
	FString out;
	FString err;
	const auto flush = [&]
	{
		WriteTo(STD_OUTPUT_HANDLE, out);
		WriteTo(STD_ERROR_HANDLE, err);
		out.Clear();
		err.Clear();
	};
	for (int32 i = 0; i < lines; ++i)
	{
		out.Append(FString::Format("out {}\n", i));
		err.Append(FString::Format("err {}\r\n", i));
		if (out.Len() > 60000u)
		{
			flush();
		}
	}
	out.Append("out end");
	err.Append("err end");
	flush();
	return 0;
}

const bool bSpawnChattyRegistered = test::RegisterChildMode("tool-spawn-chatty", &RunSpawnChatty);

// "tool-spawn-sleep <pid file>": says who it is, then outlives any test that does not end it.
int RunSpawnSleep (std::span<const FString> Arguments)
{
	if (!Arguments.empty())
	{
		WritePid(Arguments[0].ToPath());
	}
	SleepLong();
	return 0;
}

const bool bSpawnSleepRegistered = test::RegisterChildMode("tool-spawn-sleep", &RunSpawnSleep);

// "tool-spawn-parent <dir>": says who it is in <dir>/parent.pid, starts a tool-spawn-sleep with plain _wspawnl - no job of
// its own, so only the job it inherits can end it (M9c [70]) - writing <dir>/child.pid, and sleeps.
int RunSpawnParent (std::span<const FString> Arguments)
{
	if (Arguments.size() != 1u)
	{
		return 2;
	}
	const std::filesystem::path dir = Arguments[0].ToPath();
	WritePid(dir / "parent.pid");
	// _wspawnl joins its arguments with spaces and quotes nothing.
	const std::wstring executable = platform::GetExecutablePath().native();
	const std::wstring quotedExecutable = L"\"" + executable + L"\"";
	const FWideString mode(ModeSwitch("tool-spawn-sleep").View());
	const std::wstring pidFile = L"\"" + (dir / "child.pid").native() + L"\"";
	const intptr_t child =
		_wspawnl(_P_NOWAIT, executable.c_str(), quotedExecutable.c_str(), mode.CStr(), pidFile.c_str(), nullptr);
	if (child == -1)
	{
		return 3;
	}
	CloseHandle(reinterpret_cast<HANDLE>(child));
	SleepLong();
	return 0;
}

const bool bSpawnParentRegistered = test::RegisterChildMode("tool-spawn-parent", &RunSpawnParent);

// "tool-spawn-host <dir>": runs a tool-spawn-parent through SpawnToolProcess and sleeps holding it, for a test to kill: no
// destructor of it ever runs.
int RunSpawnHost (std::span<const FString> Arguments)
{
	if (Arguments.size() != 1u)
	{
		return 2;
	}
	platform::SToolProcessDesc desc;
	desc.Executable = platform::GetExecutablePath();
	desc.Arguments = { ModeSwitch("tool-spawn-parent"), Arguments[0] };
	const std::unique_ptr<platform::IToolProcess> tool = platform::SpawnToolProcess(desc);
	if (tool == nullptr)
	{
		return 3;
	}
	SleepLong();
	return 0;
}

const bool bSpawnHostRegistered = test::RegisterChildMode("tool-spawn-host", &RunSpawnHost);

// "tool-spawn-job-limits": "job-limits <n>", the limit flags of the job it runs in (its innermost one), or "job-limits none".
int RunSpawnJobLimits (std::span<const FString>)
{
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
	const bool bInJob =
		QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &limits, sizeof(limits), nullptr) != 0;
	WriteTo(
		STD_OUTPUT_HANDLE,
		bInJob
			? FString::Format("job-limits {}\n", limits.BasicLimitInformation.LimitFlags)
			: FString("job-limits none\n"));
	return 0;
}

const bool bSpawnJobLimitsRegistered = test::RegisterChildMode("tool-spawn-job-limits", &RunSpawnJobLimits);

// "tool-spawn-null <pipe>": opens the pipe, waits for one byte, then dereferences null with no handler of its own (it never
// calls ExitOnCrash).
int RunSpawnNull (std::span<const FString> Arguments)
{
	const HANDLE pipe = Arguments.size() == 1u ? OpenPipeClient(Arguments[0]) : INVALID_HANDLE_VALUE;
	if (pipe == INVALID_HANDLE_VALUE)
	{
		return 10;
	}
	uint8 byte = 0u;
	if (!ReadAll(pipe, &byte, 1u))
	{
		return 11;
	}
	int* volatile nowhere = nullptr;
	*nowhere = 1;
	return 0;
}

const bool bSpawnNullRegistered = test::RegisterChildMode("tool-spawn-null", &RunSpawnNull);

// "tool-spawn-flood <seconds> [<pid file>]": says who it is in <pid file>, then floods stdout with short lines from two
// threads of its own, a pipe's worth at a time - far faster than lines can be taken, and with a writer ready whenever the
// other is not scheduled - for <seconds>; meanwhile its main thread says "marker" on stderr, once.
int RunSpawnFlood (std::span<const FString> Arguments)
{
	if (Arguments.empty())
	{
		return 2;
	}
	const int32 seconds = Arguments[0].View().ToInt32().value_or(0);
	if (Arguments.size() > 1u)
	{
		WritePid(Arguments[1].ToPath());
	}
	const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
	const auto floodMain = [end]
	{
		const FString block = FString::Repeat("x\n", 32768u);
		DWORD written = 0u;
		while (std::chrono::steady_clock::now() < end
			&& WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), block.CStr(), block.Len(), &written, nullptr))
		{}
	};
	std::thread floods[2] = { std::thread(floodMain), std::thread(floodMain) };
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	WriteTo(STD_ERROR_HANDLE, "marker\n");
	for (std::thread& flood : floods)
	{
		flood.join();
	}
	return 0;
}

const bool bSpawnFloodRegistered = test::RegisterChildMode("tool-spawn-flood", &RunSpawnFlood);

// "tool-spawn-flood-parent <dir> <seconds>": starts a tool-spawn-flood of <seconds> with plain _wspawnl, so that it floods
// this process's stdout (it inherited it) and says who it is in <dir>/child.pid; once it floods, exits with 5.
int RunSpawnFloodParent (std::span<const FString> Arguments)
{
	if (Arguments.size() != 2u)
	{
		return 2;
	}
	const std::filesystem::path dir = Arguments[0].ToPath();
	// _wspawnl joins its arguments with spaces and quotes nothing.
	const std::wstring executable = platform::GetExecutablePath().native();
	const std::wstring quotedExecutable = L"\"" + executable + L"\"";
	const FWideString mode(ModeSwitch("tool-spawn-flood").View());
	const FWideString seconds(Arguments[1].View());
	const std::wstring pidFile = L"\"" + (dir / "child.pid").native() + L"\"";
	const intptr_t child = _wspawnl(
		_P_NOWAIT, executable.c_str(), quotedExecutable.c_str(), mode.CStr(), seconds.CStr(), pidFile.c_str(), nullptr);
	if (child == -1)
	{
		return 3;
	}
	CloseHandle(reinterpret_cast<HANDLE>(child));
	if (!test::WaitUntil([&dir] { return ReadPid(dir / "child.pid").has_value(); }, std::chrono::seconds(20)))
	{
		return 4;
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	return 5;
}

const bool bSpawnFloodParentRegistered = test::RegisterChildMode("tool-spawn-flood-parent", &RunSpawnFloodParent);

// "tool-spawn-long-lines": on stdout, lines of the cut's length (64 KiB) and past it, each whole before the next, with a
// pause where a read should end:
//   65536 'a', a pause, then "\n";   65536 'b' then "\r\n";   65535 'c' then "é\n" (the cut falls inside the 'é');
//   65535 'd' then "\r", a pause, then "e\n" (that '\r' ends no line);   "end" without a newline.
int RunSpawnLongLines (std::span<const FString>)
{
	const auto pause = [] { std::this_thread::sleep_for(std::chrono::milliseconds(300)); };
	WriteTo(STD_OUTPUT_HANDLE, FString::Repeat("a", 65536u));
	pause();
	WriteTo(STD_OUTPUT_HANDLE, "\n");
	WriteTo(STD_OUTPUT_HANDLE, FString::Repeat("b", 65536u) + "\r\n");
	WriteTo(STD_OUTPUT_HANDLE, FString::Repeat("c", 65535u) + "é\n");
	WriteTo(STD_OUTPUT_HANDLE, FString::Repeat("d", 65535u) + "\r");
	pause();
	WriteTo(STD_OUTPUT_HANDLE, "e\n");
	WriteTo(STD_OUTPUT_HANDLE, "end");
	return 0;
}

const bool bSpawnLongLinesRegistered = test::RegisterChildMode("tool-spawn-long-lines", &RunSpawnLongLines);

std::atomic<uint32> gPipeCounter = 0u;

// A pipe name of this test's own: "\\.\pipe\frt-test-<pid>-<n>-<tag>".
FString MakePipeName (FStringView Tag)
{
	return FString::Format("\\\\.\\pipe\\frt-test-{}-{}-{}", ::GetCurrentProcessId(), ++gPipeCounter, Tag);
}

platform::SToolProcessDesc MakeDesc (FStringView Mode, std::vector<FString> Arguments = {})
{
	platform::SToolProcessDesc desc;
	desc.Executable = platform::GetExecutablePath();
	desc.Arguments = { ModeSwitch(Mode) };
	for (FString& argument : Arguments)
	{
		desc.Arguments.push_back(std::move(argument));
	}
	return desc;
}

// Takes Stream's lines into Lines until one equals Line, or Timeout passes.
bool WaitForLine (
	platform::IToolProcess& Process,
	platform::EToolStream Stream,
	FStringView Line,
	std::vector<FString>& Lines,
	std::chrono::milliseconds Timeout = std::chrono::seconds(20))
{
	return test::WaitUntil([&]
	{
		Process.TakeLines(Stream, Lines);
		return std::find(Lines.begin(), Lines.end(), Line) != Lines.end();
	}, Timeout);
}

FString JoinLines (const std::vector<FString>& Lines)
{
	FString text;
	for (const FString& line : Lines)
	{
		text.Append(line).Append("\n");
	}
	return text;
}

// A line short enough to print: a run of eight or more of one ASCII character as "<character>*<count>", a '\r' as "\r"
// spelled out, the rest as it is.
FString DescribeRuns (FStringView Line)
{
	FString text;
	for (uint32 at = 0u; at < Line.Len();)
	{
		const uint8 lead = static_cast<uint8>(Line[at]);
		if (lead >= 0x80u)
		{
			// A whole UTF-8 sequence (a line is valid UTF-8: FromUtf8Lossy made it).
			const uint32 length = lead >= 0xF0u ? 4u : lead >= 0xE0u ? 3u : 2u;
			text.Append(Line.Mid(at, length));
			at += length;
			continue;
		}
		uint32 run = 1u;
		while (at + run < Line.Len() && Line[at + run] == Line[at])
		{
			++run;
		}
		const uint32 shown = run >= 8u ? 1u : run;
		for (uint32 i = 0u; i < shown; ++i)
		{
			text.Append(Line[at] == '\r' ? FStringView("\\r") : Line.Mid(at, 1u));
		}
		if (run >= 8u)
		{
			text.Append(FString::Format("*{}", run));
		}
		at += run;
	}
	return text;
}


// The process's error mode for as long as it exists, then the one before: what a child started meanwhile inherits.
class CScopedErrorMode
{
public:
	explicit CScopedErrorMode (UINT Mode)
		: Previous(SetErrorMode(Mode))
	{}

	~CScopedErrorMode () { SetErrorMode(Previous); }
	CScopedErrorMode (const CScopedErrorMode&) = delete;
	CScopedErrorMode& operator= (const CScopedErrorMode&) = delete;

private:
	UINT Previous;
};


// Variables of this process for as long as it exists (empty afterwards: SetEnvironmentValue's way of dropping one).
class CScopedVariables
{
public:
	explicit CScopedVariables (std::initializer_list<std::pair<FStringView, FStringView>> Variables)
	{
		for (const auto& [name, value] : Variables)
		{
			platform::SetEnvironmentValue(name, value);
			Names.emplace_back(name);
		}
	}

	~CScopedVariables ()
	{
		for (const FString& name : Names)
		{
			platform::SetEnvironmentValue(name, "");
		}
	}

private:
	std::vector<FString> Names;
};


// A directory of this test's own with a non-ASCII name, gone afterwards.
class SpawnToolProcessTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Процес 进程 {}", ::GetCurrentProcessId()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec));
	}

	virtual void TearDown () override
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
	}

	std::filesystem::path Dir;
};
}


TEST_F(SpawnToolProcessTest, ItTalksOverItsPipeAndEndsWithItsExitCode)
{
	const FString name = MakePipeName("echo");
	FString error;
	const std::unique_ptr<platform::IToolPipe> pipe = platform::CreateToolPipe(name, &error);
	ASSERT_NE(pipe, nullptr) << error.CStr();
	EXPECT_EQ(pipe->GetName(), name.View());
	const std::unique_ptr<platform::IToolProcess> process =
		platform::SpawnToolProcess(MakeDesc("tool-pipe-echo", { name, "7" }), &error);
	ASSERT_NE(process, nullptr) << error.CStr();
	EXPECT_NE(process->GetId(), 0u);
	EXPECT_TRUE(process->IsRunning());
	ASSERT_TRUE(pipe->WaitForClient(process->GetId(), 20000u));

	// A small frame, then one far past the pipe's buffers: both ends loop on short reads and writes.
	const auto roundTrip = [&pipe] (std::span<const uint8> Payload)
	{
		const uint32 length = static_cast<uint32>(Payload.size());
		ASSERT_TRUE(pipe->Write(std::span<const uint8>(reinterpret_cast<const uint8*>(&length), sizeof(length))));
		ASSERT_TRUE(pipe->Write(Payload));
		uint32 echoedLength = 0u;
		ASSERT_EQ(
			pipe->ReadExact(std::span<uint8>(reinterpret_cast<uint8*>(&echoedLength), sizeof(echoedLength)), 20000u),
			platform::EPipeRead::Ok);
		ASSERT_EQ(echoedLength, length);
		std::vector<uint8> echoed(echoedLength);
		ASSERT_EQ(pipe->ReadExact(echoed, 20000u), platform::EPipeRead::Ok);
		EXPECT_TRUE(std::equal(echoed.begin(), echoed.end(), Payload.begin(), Payload.end()));
	};
	roundTrip(FStringView("привіт 你好").AsBytes());
	std::vector<uint8> large(1u << 20u);
	for (size_t i = 0u; i < large.size(); ++i)
	{
		large[i] = static_cast<uint8>(i * 31u + 7u);
	}
	roundTrip(large);

	// Close: the child reads the end of its input, says so, and exits with its code.
	pipe->Close();
	const std::optional<int32> exitCode = process->WaitExit(20000u);
	ASSERT_TRUE(exitCode.has_value());
	EXPECT_EQ(*exitCode, 7);
	EXPECT_FALSE(process->IsRunning());
	std::vector<FString> lines;
	process->TakeLines(platform::EToolStream::Stdout, lines);
	EXPECT_EQ(lines, std::vector<FString>({ "eof" }));
	// What is closed stays closed.
	uint8 byte = 0u;
	EXPECT_EQ(pipe->ReadExact(std::span<uint8>(&byte, 1u), 100u), platform::EPipeRead::Closed);
	EXPECT_FALSE(pipe->Write(std::span<const uint8>(&byte, 1u)));
}

TEST_F(SpawnToolProcessTest, ItsEnvironmentDropsNamesAndPrefixesInAnyCaseAndSetsTheToolsOwn)
{
	const CScopedVariables variables({
		{ "FRT_SPAWN_PREFIX_A", "a" },
		{ "frt_spawn_prefix_b", "b" },
		{ "FRT_SPAWN_EXACT", "точно" },
		{ "FRT_SPAWN_EXACTLY", "лишається" },
		{ "FRT_SPAWN_KEEP", "keep 留" },
		{ "FRT_SPAWN_SET", "old" },
		{ "FRT_SPAWN_PYPATH", "py" }
	});
	platform::SToolProcessDesc desc = MakeDesc(
		"tool-spawn-env",
		{
			"FRT_SPAWN_PREFIX_A", "FRT_SPAWN_PREFIX_B", "FRT_SPAWN_EXACT", "FRT_SPAWN_EXACTLY", "FRT_SPAWN_KEEP",
			"FRT_SPAWN_SET", "FRT_SPAWN_NEW", "FRT_SPAWN_PYPATH", "FRT_SPAWN_PYSEED"
		});
	// A prefix and a name in another case than the variables'; a variable set replaces the inherited one of its name in any
	// case; a variable set survives a prefix that would drop it (decision 19: "PYTHON*" unset, PYTHONHASHSEED set).
	desc.UnsetEnvironment = { "frt_SPAWN_prefix_*", "frt_spawn_exact", "FRT_SPAWN_PY*", "FRT_SPAWN_NOT_THERE*" };
	desc.SetEnvironment = {
		{ "frt_spawn_set", "нове" },
		{ "FRT_SPAWN_NEW", "з'явилося 新" },
		{ "FRT_SPAWN_PYSEED", "0" }
	};
	FString error;
	const std::unique_ptr<platform::IToolProcess> process = platform::SpawnToolProcess(desc, &error);
	ASSERT_NE(process, nullptr) << error.CStr();
	ASSERT_EQ(process->WaitExit(20000u), std::optional<int32>(0));
	std::vector<FString> lines;
	process->TakeLines(platform::EToolStream::Stdout, lines);
	ASSERT_FALSE(lines.empty());
	lines.pop_back();   // temp-path, the next test's
	EXPECT_EQ(
		JoinLines(lines),
		"FRT_SPAWN_PREFIX_A!\nFRT_SPAWN_PREFIX_A#0\n"
		"FRT_SPAWN_PREFIX_B!\nFRT_SPAWN_PREFIX_B#0\n"
		"FRT_SPAWN_EXACT!\nFRT_SPAWN_EXACT#0\n"
		"FRT_SPAWN_EXACTLY=лишається\nFRT_SPAWN_EXACTLY#1\n"
		"FRT_SPAWN_KEEP=keep 留\nFRT_SPAWN_KEEP#1\n"
		"FRT_SPAWN_SET=нове\nFRT_SPAWN_SET#1\n"
		"FRT_SPAWN_NEW=з'явилося 新\nFRT_SPAWN_NEW#1\n"
		"FRT_SPAWN_PYPATH!\nFRT_SPAWN_PYPATH#0\n"
		"FRT_SPAWN_PYSEED=0\nFRT_SPAWN_PYSEED#1\n");
	// Only the child's: this process keeps its own.
	EXPECT_EQ(platform::GetEnvironmentValue("FRT_SPAWN_SET"), std::optional<FString>("old"));
	EXPECT_EQ(platform::GetEnvironmentValue("FRT_SPAWN_PREFIX_A"), std::optional<FString>("a"));
	EXPECT_FALSE(platform::GetEnvironmentValue("FRT_SPAWN_NEW").has_value());
}

TEST_F(SpawnToolProcessTest, ItsTempDirIsTheOperatingSystemsTemporaryDirectory)
{
	const std::filesystem::path temp = Dir / FStringView("Тимчасова 临时").ToPath();
	std::filesystem::create_directories(temp);
	platform::SToolProcessDesc desc = MakeDesc("tool-spawn-env", { "TEMP", "TMP" });
	// TempDir wins over a TEMP set by name, and is normalized: '/' separators and a trailing one are Windows' own.
	desc.SetEnvironment = { { "TEMP", "C:\\elsewhere" } };
	desc.TempDir = std::filesystem::path(FString::FromPath(temp, EPathStyle::Generic).View().ToPath()) / "";
	FString error;
	const std::unique_ptr<platform::IToolProcess> process = platform::SpawnToolProcess(desc, &error);
	ASSERT_NE(process, nullptr) << error.CStr();
	ASSERT_EQ(process->WaitExit(20000u), std::optional<int32>(0));
	std::vector<FString> lines;
	process->TakeLines(platform::EToolStream::Stdout, lines);
	const FString expected = FString::FromPath(temp);
	EXPECT_EQ(
		JoinLines(lines),
		FString::Format("TEMP={}\nTEMP#1\nTMP={}\nTMP#1\ntemp-path={}\n", expected, expected, expected));
}

TEST_F(SpawnToolProcessTest, RunToolProcessTakesTheSameEnvironment)
{
	// S0 declared the fields; the one spawn routine honours them for RunToolProcess too (M9c [19]).
	const CScopedVariables variables({ { "FRT_RUN_PREFIX_A", "a" }, { "FRT_RUN_KEEP", "k" } });
	const std::filesystem::path temp = Dir / FStringView("Тимчасова").ToPath();
	std::filesystem::create_directories(temp);
	platform::SToolProcessDesc desc = MakeDesc("tool-spawn-env", { "FRT_RUN_PREFIX_A", "FRT_RUN_KEEP", "FRT_RUN_SET" });
	desc.UnsetEnvironment = { "frt_run_prefix_*" };
	desc.SetEnvironment = { { "FRT_RUN_SET", "встановлено" } };
	desc.TempDir = temp;
	const platform::SToolProcessResult run = platform::RunToolProcess(desc);
	EXPECT_EQ(run.ExitCode, 0) << run.Stderr.CStr();
	EXPECT_EQ(
		FStringView(reinterpret_cast<const char*>(run.Stdout.data()), static_cast<uint32>(run.Stdout.size())),
		FString::Format(
			"FRT_RUN_PREFIX_A!\nFRT_RUN_PREFIX_A#0\nFRT_RUN_KEEP=k\nFRT_RUN_KEEP#1\nFRT_RUN_SET=встановлено\nFRT_RUN_SET#1\n"
			"temp-path={}\n",
			FString::FromPath(temp)).View());
}

TEST_F(SpawnToolProcessTest, AToolThatCannotStartSaysWhy)
{
	FString error;
	platform::SToolProcessDesc missing;
	missing.Executable = Dir / FStringView("Немає.exe").ToPath();
	EXPECT_EQ(platform::SpawnToolProcess(missing, &error), nullptr);
	EXPECT_TRUE(error.Contains("Немає.exe")) << error.CStr();

	// A variable no environment block can hold is the descriptor's mistake, said before anything starts.
	platform::SToolProcessDesc badName = MakeDesc("tool-spawn-env");
	badName.SetEnvironment = { { "FRT=BAD", "x" } };
	error.Clear();
	EXPECT_EQ(platform::SpawnToolProcess(badName, &error), nullptr);
	EXPECT_TRUE(error.Contains("FRT=BAD")) << error.CStr();
	const platform::SToolProcessResult run = platform::RunToolProcess(badName);
	EXPECT_FALSE(run.bStarted);
	EXPECT_TRUE(run.Stderr.Contains("FRT=BAD")) << run.Stderr.CStr();
}

TEST_F(SpawnToolProcessTest, AChattyToolNeverBlocksAndItsLastLinesAreKept)
{
	// Far more than a pipe buffers, nobody taking a line while it writes: only the drain keeps it from blocking.
	constexpr int32 Lines = 60000;
	platform::SToolProcessDesc desc = MakeDesc("tool-spawn-chatty", { FString::Format("{}", Lines) });
	desc.OutputLines = 50u;
	FString error;
	const std::unique_ptr<platform::IToolProcess> process = platform::SpawnToolProcess(desc, &error);
	ASSERT_NE(process, nullptr) << error.CStr();
	ASSERT_EQ(process->WaitExit(60000u), std::optional<int32>(0));

	// The newest 50 of each stream, oldest first; the unended last line once the stream ended; "\r\n" read as "\n".
	for (const auto [stream, prefix] : {
		std::pair(platform::EToolStream::Stdout, FStringView("out")),
		std::pair(platform::EToolStream::Stderr, FStringView("err"))
	})
	{
		std::vector<FString> expected;
		for (int32 i = Lines - 49; i < Lines; ++i)
		{
			expected.push_back(FString::Format("{} {}", prefix, i));
		}
		expected.push_back(FString::Format("{} end", prefix));
		std::vector<FString> lines;
		process->TakeLines(stream, lines);
		EXPECT_EQ(lines, expected) << FString(prefix).CStr();
		// Taken lines are gone: the next call has what came since, nothing.
		lines.clear();
		process->TakeLines(stream, lines);
		EXPECT_TRUE(lines.empty()) << FString(prefix).CStr();
	}
}

TEST_F(SpawnToolProcessTest, AStreamThatIsAlwaysReadyNeverStarvesTheOther)
{
	// The tool floods stdout from a thread of its own, far faster than its lines can be taken, and says one line on stderr
	// meanwhile: the drain takes the streams in turn, a buffer at a time, so that line arrives while stdout still floods.
	platform::SToolProcessDesc desc = MakeDesc("tool-spawn-flood", { "30" });
	desc.OutputLines = 4u;
	FString error;
	const std::unique_ptr<platform::IToolProcess> process = platform::SpawnToolProcess(desc, &error);
	ASSERT_NE(process, nullptr) << error.CStr();
	std::vector<FString> lines;
	EXPECT_TRUE(WaitForLine(*process, platform::EToolStream::Stderr, "marker", lines, std::chrono::seconds(10)))
		<< JoinLines(lines).CStr();
	EXPECT_TRUE(process->IsRunning());
	process->Kill();
	EXPECT_FALSE(process->IsRunning());
}

TEST_F(SpawnToolProcessTest, ItsExitIsSeenWhileWhatItStartedFloodsItsOutput)
{
	// The tool starts a process that floods the tool's stdout (it inherited it), then exits: the drain sees the exit however
	// busy the stream is, and ends the job, so what the tool left behind goes with it.
	platform::SToolProcessDesc desc = MakeDesc("tool-spawn-flood-parent", { FString::FromPath(Dir), "30" });
	desc.OutputLines = 4u;
	FString error;
	const std::unique_ptr<platform::IToolProcess> process = platform::SpawnToolProcess(desc, &error);
	ASSERT_NE(process, nullptr) << error.CStr();
	ASSERT_EQ(process->WaitExit(30000u), std::optional<int32>(5));
	const std::optional<uint32> child = ReadPid(Dir / "child.pid");
	ASSERT_TRUE(child.has_value());
	EXPECT_TRUE(test::WaitUntil([&] { return !platform::IsProcessAlive(*child); }, std::chrono::seconds(5)))
		<< "the process " << *child << " that floods the tool's output outlived the tool";
}

TEST_F(SpawnToolProcessTest, ALongLineIsCutTheSameWayWhateverItsReads)
{
	// A line longer than the cut (64 KiB) becomes lines of 64 KiB at most, by what the stream holds, never by how its reads
	// fell: a newline that arrives in the read after a full line ends that line and makes no empty one; a cut never splits a
	// UTF-8 sequence; only a '\r' before a '\n' is dropped.
	platform::SToolProcessDesc desc = MakeDesc("tool-spawn-long-lines");
	desc.OutputLines = 16u;
	FString error;
	const std::unique_ptr<platform::IToolProcess> process = platform::SpawnToolProcess(desc, &error);
	ASSERT_NE(process, nullptr) << error.CStr();
	ASSERT_EQ(process->WaitExit(30000u), std::optional<int32>(0));
	std::vector<FString> lines;
	process->TakeLines(platform::EToolStream::Stdout, lines);
	std::vector<FString> described;
	for (const FString& line : lines)
	{
		described.push_back(DescribeRuns(line));
	}
	EXPECT_EQ(described, std::vector<FString>({ "a*65536", "b*65536", "c*65535", "é", "d*65535\\r", "e", "end" }))
		<< JoinLines(described).CStr();
}

TEST_F(SpawnToolProcessTest, KillEndsItAndWaitExitSaysSo)
{
	const std::filesystem::path pidFile = Dir / "pid.txt";
	FString error;
	const std::unique_ptr<platform::IToolProcess> process =
		platform::SpawnToolProcess(MakeDesc("tool-spawn-sleep", { FString::FromPath(pidFile) }), &error);
	ASSERT_NE(process, nullptr) << error.CStr();
	ASSERT_TRUE(test::WaitUntil([&] { return ReadPid(pidFile).has_value(); }));
	EXPECT_EQ(ReadPid(pidFile), std::optional<uint32>(process->GetId()));
	EXPECT_TRUE(process->IsRunning());
	EXPECT_FALSE(process->WaitExit(0u).has_value());
	EXPECT_FALSE(process->WaitExit(50u).has_value());

	process->Kill();
	EXPECT_FALSE(process->IsRunning());
	EXPECT_EQ(process->WaitExit(0u), std::optional<int32>(1));
	EXPECT_FALSE(platform::IsProcessAlive(process->GetId()));
}

TEST_F(SpawnToolProcessTest, DestroyingItEndsTheToolAndWhatItStarted)
{
	FString error;
	std::unique_ptr<platform::IToolProcess> process =
		platform::SpawnToolProcess(MakeDesc("tool-spawn-parent", { FString::FromPath(Dir) }), &error);
	ASSERT_NE(process, nullptr) << error.CStr();
	ASSERT_TRUE(test::WaitUntil([&]
	{
		return ReadPid(Dir / "parent.pid").has_value() && ReadPid(Dir / "child.pid").has_value();
	}));
	const uint32 parent = *ReadPid(Dir / "parent.pid");
	const uint32 child = *ReadPid(Dir / "child.pid");
	EXPECT_EQ(parent, process->GetId());
	EXPECT_TRUE(platform::IsProcessAlive(parent));
	EXPECT_TRUE(platform::IsProcessAlive(child));

	process.reset();
	EXPECT_FALSE(platform::IsProcessAlive(parent));
	EXPECT_TRUE(test::WaitUntil([&] { return !platform::IsProcessAlive(child); }, std::chrono::seconds(10)))
		<< "the grandchild " << child << " outlived the tool's IToolProcess";
}

TEST_F(SpawnToolProcessTest, AHostThatDiesWithoutEndingItLeavesNoToolBehind)
{
	// The host is killed as a crash would end it: no destructor runs, and only the job's last handle closing with the host
	// (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) can end the tool and the grandchild it started with plain _wspawnl (M9c [70]).
	test::CTestProcess host;
	const FString arguments[] = { ModeSwitch("tool-spawn-host"), FString::FromPath(Dir) };
	FString error;
	ASSERT_TRUE(host.Start(platform::GetExecutablePath(), arguments, false, {}, &error)) << error.CStr();
	ASSERT_TRUE(test::WaitUntil([&]
	{
		return ReadPid(Dir / "parent.pid").has_value() && ReadPid(Dir / "child.pid").has_value();
	})) << host.ReadErrors().CStr();
	const uint32 parent = *ReadPid(Dir / "parent.pid");
	const uint32 child = *ReadPid(Dir / "child.pid");
	EXPECT_TRUE(platform::IsProcessAlive(parent));
	EXPECT_TRUE(platform::IsProcessAlive(child));

	host.Kill();
	EXPECT_TRUE(test::WaitUntil(
		[&] { return !platform::IsProcessAlive(parent) && !platform::IsProcessAlive(child); },
		std::chrono::seconds(10)))
		<< "the tool " << parent << " or its grandchild " << child << " outlived its killed host";
}

TEST_F(SpawnToolProcessTest, AnUnhandledExceptionEndsItAtOnceWhateverTheHostsErrorMode)
{
	// GoogleTest gives Core-Test SEM_NOGPFAULTERRORBOX, and a child inherits its parent's error mode: so the crashing child
	// here is started with none, as a host that never called ExitOnCrash (the editor) starts Blender, and only its job's
	// JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION stands between its crash and Windows Error Reporting's dialog (M9c [43]).
	// The job's flags are checked first, from inside a child (the flag does not show in its error mode), so that without
	// the flag no unprotected child ever crashes here and stops at a dialog on the desktop.
	FString error;
	const std::unique_ptr<platform::IToolProcess> limitsChild =
		platform::SpawnToolProcess(MakeDesc("tool-spawn-job-limits"), &error);
	ASSERT_NE(limitsChild, nullptr) << error.CStr();
	ASSERT_EQ(limitsChild->WaitExit(20000u), std::optional<int32>(0));
	std::vector<FString> lines;
	limitsChild->TakeLines(platform::EToolStream::Stdout, lines);
	ASSERT_EQ(lines.size(), 1u);
	const uint32 limits =
		static_cast<uint32>(lines[0].View().RightChop(FStringView("job-limits ").Len()).ToInt32().value_or(0));
	ASSERT_NE(limits & JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION, 0u)
		<< "a tool's job has " << lines[0].CStr() << ": its crash would stop at a dialog";
	EXPECT_NE(limits & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE, 0u) << lines[0].CStr();

	const FString name = MakePipeName("null");
	const std::unique_ptr<platform::IToolPipe> pipe = platform::CreateToolPipe(name, &error);
	ASSERT_NE(pipe, nullptr) << error.CStr();
	std::unique_ptr<platform::IToolProcess> crasher;
	{
		const CScopedErrorMode none(0u);
		crasher = platform::SpawnToolProcess(MakeDesc("tool-spawn-null", { name }), &error);
	}
	ASSERT_NE(crasher, nullptr) << error.CStr();
	ASSERT_TRUE(pipe->WaitForClient(crasher->GetId(), 20000u));
	const uint8 go = 1u;
	const auto start = std::chrono::steady_clock::now();
	ASSERT_TRUE(pipe->Write(std::span<const uint8>(&go, 1u)));
	// The host sees the end of the pipe: the child is gone, not stopped at a dialog that holds its handles.
	uint8 reply = 0u;
	EXPECT_EQ(pipe->ReadExact(std::span<uint8>(&reply, 1u), 10000u), platform::EPipeRead::Closed);
	const std::optional<int32> exitCode = crasher->WaitExit(10000u);
	const auto elapsed = std::chrono::steady_clock::now() - start;
	ASSERT_TRUE(exitCode.has_value());
	EXPECT_EQ(static_cast<uint32>(*exitCode), static_cast<uint32>(EXCEPTION_ACCESS_VIOLATION));
	EXPECT_LT(elapsed, std::chrono::seconds(2));
	std::printf(
		"[ unhandled ] the child ended %.0f ms after its crash, with 0x%08X\n",
		std::chrono::duration<double, std::milli>(elapsed).count(), static_cast<uint32>(*exitCode));
}


TEST(ToolProcessPipeTest, ANameOutsideTheLocalPipesIsRefused)
{
	FString error;
	EXPECT_EQ(platform::CreateToolPipe("frt-no-prefix", &error), nullptr);
	EXPECT_TRUE(error.Contains("frt-no-prefix")) << error.CStr();
	EXPECT_EQ(platform::CreateToolPipe("\\\\.\\pipe\\", &error), nullptr);
	EXPECT_EQ(platform::CreateToolPipe("C:\\pipe\\frt", &error), nullptr);
}

TEST(ToolProcessPipeTest, WaitForClientAndReadExactTimeOut)
{
	const FString name = MakePipeName("timeout");
	FString error;
	const std::unique_ptr<platform::IToolPipe> pipe = platform::CreateToolPipe(name, &error);
	ASSERT_NE(pipe, nullptr) << error.CStr();
	const uint32 self = platform::GetCurrentProcessId();

	auto start = std::chrono::steady_clock::now();
	EXPECT_FALSE(pipe->WaitForClient(self, 300u));
	auto elapsed = std::chrono::steady_clock::now() - start;
	EXPECT_GE(elapsed, std::chrono::milliseconds(250));
	EXPECT_LT(elapsed, std::chrono::seconds(10));

	// A client after the timed-out wait still connects: the cancelled wait left the pipe listening.
	const HANDLE client = OpenPipeClient(name);
	ASSERT_NE(client, INVALID_HANDLE_VALUE);
	ASSERT_TRUE(pipe->WaitForClient(self, 5000u));

	uint8 bytes[4] = {};
	start = std::chrono::steady_clock::now();
	EXPECT_EQ(pipe->ReadExact(bytes, 300u), platform::EPipeRead::Timeout);
	elapsed = std::chrono::steady_clock::now() - start;
	EXPECT_GE(elapsed, std::chrono::milliseconds(250));
	EXPECT_LT(elapsed, std::chrono::seconds(10));

	// Two of the four bytes are not enough either; the cancelled reads lost nothing that arrives after them.
	const uint8 sent[4] = { 1u, 2u, 3u, 4u };
	ASSERT_TRUE(WriteAll(client, sent, 2u));
	EXPECT_EQ(pipe->ReadExact(bytes, 300u), platform::EPipeRead::Timeout);
	ASSERT_TRUE(WriteAll(client, sent, 4u));
	EXPECT_EQ(pipe->ReadExact(bytes, 5000u), platform::EPipeRead::Ok);
	EXPECT_EQ(std::vector<uint8>(bytes, bytes + 4), std::vector<uint8>(sent, sent + 4));

	// The client's end closing is EOF, at once.
	CloseHandle(client);
	start = std::chrono::steady_clock::now();
	EXPECT_EQ(pipe->ReadExact(bytes, 20000u), platform::EPipeRead::Closed);
	EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
}

TEST(ToolProcessPipeTest, ACloseFromAnotherThreadEndsAWaitingReadAndAWaitingConnect)
{
	FString error;
	const std::unique_ptr<platform::IToolPipe> waiting =
		platform::CreateToolPipe(MakePipeName("close-connect"), &error);
	ASSERT_NE(waiting, nullptr) << error.CStr();
	std::atomic<bool> bConnected = true;
	std::thread connect([&] { bConnected = waiting->WaitForClient(platform::GetCurrentProcessId(), 60000u); });
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	auto start = std::chrono::steady_clock::now();
	waiting->Close();
	connect.join();
	EXPECT_FALSE(bConnected.load());
	EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));

	const FString name = MakePipeName("close-read");
	const std::unique_ptr<platform::IToolPipe> pipe = platform::CreateToolPipe(name, &error);
	ASSERT_NE(pipe, nullptr) << error.CStr();
	const HANDLE client = OpenPipeClient(name);
	ASSERT_NE(client, INVALID_HANDLE_VALUE);
	ASSERT_TRUE(pipe->WaitForClient(platform::GetCurrentProcessId(), 5000u));
	std::atomic<platform::EPipeRead> read = platform::EPipeRead::Ok;
	std::thread reader([&]
	{
		uint8 byte = 0u;
		read = pipe->ReadExact(std::span<uint8>(&byte, 1u), 60000u);
	});
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	start = std::chrono::steady_clock::now();
	pipe->Close();
	reader.join();
	EXPECT_EQ(read.load(), platform::EPipeRead::Closed);
	EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
	// The client reads the end of its input.
	uint8 byte = 0u;
	DWORD got = 0u;
	EXPECT_FALSE(ReadFile(client, &byte, 1u, &got, nullptr));
	EXPECT_EQ(GetLastError(), static_cast<DWORD>(ERROR_BROKEN_PIPE));
	CloseHandle(client);
}

TEST(ToolProcessPipeTest, AReaderWhoseReadACloseEndedMayDestroyThePipeAtOnce)
{
	// The bridge's hard cancel: one thread closes the pipe while another waits in ReadExact, and the reader destroys the pipe
	// as soon as its read ends Closed - while the Close that ended it may still be running. Both threads run on one processor,
	// the reader at a higher priority, so the reader runs from the moment the Close signals it and the Close goes on only once
	// the reader waits: a destructor that did not wait for that Close would free the pipe before the Close took its lock and
	// closed its handle (in a Debug build the freed lock is a crash).
	DWORD_PTR processMask = 0u;
	DWORD_PTR systemMask = 0u;
	ASSERT_TRUE(GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask));
	const DWORD_PTR processor = processMask & (~processMask + 1u);   // the lowest one this process may run on
	for (int32 round = 0; round < 20; ++round)
	{
		const FString name = MakePipeName("close-destroy");
		FString error;
		std::unique_ptr<platform::IToolPipe> pipe = platform::CreateToolPipe(name, &error);
		ASSERT_NE(pipe, nullptr) << error.CStr();
		const HANDLE client = OpenPipeClient(name);
		ASSERT_NE(client, INVALID_HANDLE_VALUE);
		ASSERT_TRUE(pipe->WaitForClient(platform::GetCurrentProcessId(), 5000u));
		platform::IToolPipe* const closing = pipe.get();
		std::atomic<platform::EPipeRead> read = platform::EPipeRead::Ok;
		std::atomic<int32> ended = 0;
		std::thread reader([&]
		{
			SetThreadAffinityMask(GetCurrentThread(), processor);
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
			uint8 byte = 0u;
			read = pipe->ReadExact(std::span<uint8>(&byte, 1u), UINT32_MAX);
			pipe.reset();
			++ended;
		});
		std::thread closer([&]
		{
			SetThreadAffinityMask(GetCurrentThread(), processor);
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			std::this_thread::sleep_for(std::chrono::milliseconds(20));   // the read waits by then
			closing->Close();
			++ended;
		});
		if (!test::WaitUntil([&] { return ended.load() == 2; }, std::chrono::seconds(20)))
		{
			// A Close left blocked on the freed pipe's lock never returns: end the run rather than hang it.
			std::printf(
				"[  FAILED  ] round %d: a Close or the reader's destroy never returned (the pipe was destroyed under a running "
				"Close)\n",
				static_cast<int>(round));
			std::fflush(stdout);
			TerminateProcess(GetCurrentProcess(), 3u);
		}
		closer.join();
		reader.join();
		EXPECT_EQ(read.load(), platform::EPipeRead::Closed) << "round " << round;
		EXPECT_EQ(pipe, nullptr);
		CloseHandle(client);
	}
}

TEST(ToolProcessPipeTest, AClientThatOpenedThePipeBeforeTheWaitIsConnected)
{
	// A fast tool opens the pipe before its host waits: ConnectNamedPipe answers ERROR_PIPE_CONNECTED, a connected client
	// (M9c [102]).
	const FString name = MakePipeName("early");
	FString error;
	const std::unique_ptr<platform::IToolPipe> pipe = platform::CreateToolPipe(name, &error);
	ASSERT_NE(pipe, nullptr) << error.CStr();
	const std::unique_ptr<platform::IToolProcess> process =
		platform::SpawnToolProcess(MakeDesc("tool-pipe-early", { name }), &error);
	ASSERT_NE(process, nullptr) << error.CStr();
	std::vector<FString> lines;
	ASSERT_TRUE(WaitForLine(*process, platform::EToolStream::Stdout, "opened", lines)) << JoinLines(lines).CStr();

	EXPECT_TRUE(pipe->WaitForClient(process->GetId(), 5000u));
	pipe->Close();
	EXPECT_EQ(process->WaitExit(20000u), std::optional<int32>(0));
}

TEST(ToolProcessPipeTest, AClientThatIsNotTheExpectedProcessIsRefused)
{
	// Any local process may open a pipe it can name; only the one the host started may speak for the tool (M9c [53]).
	const FString name = MakePipeName("pid");
	FString error;
	const std::unique_ptr<platform::IToolPipe> pipe = platform::CreateToolPipe(name, &error);
	ASSERT_NE(pipe, nullptr) << error.CStr();
	const uint32 self = platform::GetCurrentProcessId();
	const HANDLE impostor = OpenPipeClient(name);
	ASSERT_NE(impostor, INVALID_HANDLE_VALUE);
	EXPECT_FALSE(pipe->WaitForClient(self + 4u, 5000u));
	// Refused means disconnected: the impostor's end is dead.
	const uint8 byte = 0u;
	DWORD written = 0u;
	EXPECT_FALSE(WriteFile(impostor, &byte, 1u, &written, nullptr));
	CloseHandle(impostor);

	// The next wait listens again, and takes the expected client (which waits for the pipe to listen, WaitNamedPipe).
	std::atomic<bool> bConnected = false;
	std::thread wait([&] { bConnected = pipe->WaitForClient(self, 10000u); });
	const HANDLE client = OpenPipeClient(name);
	wait.join();
	ASSERT_NE(client, INVALID_HANDLE_VALUE);
	EXPECT_TRUE(bConnected.load());
	CloseHandle(client);
}

TEST(ToolProcessPipeTest, APipeOfANameThatExistsIsRefused)
{
	const FString name = MakePipeName("twice");
	FString error;
	std::unique_ptr<platform::IToolPipe> first = platform::CreateToolPipe(name, &error);
	ASSERT_NE(first, nullptr) << error.CStr();
	EXPECT_EQ(platform::CreateToolPipe(name, &error), nullptr);
	EXPECT_TRUE(error.Contains(name)) << error.CStr();
	first.reset();
	EXPECT_NE(platform::CreateToolPipe(name, &error), nullptr) << error.CStr();

	// Another server made the name first, taking any number of instances: the tool pipe is not one more of them, or the
	// child could talk to that server instead (FILE_FLAG_FIRST_PIPE_INSTANCE).
	const FString squatted = MakePipeName("squatted");
	const HANDLE squatter = CreateNamedPipeW(
		FWideString(squatted.View()).CStr(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
		PIPE_UNLIMITED_INSTANCES, 4096u, 4096u, 0u, nullptr);
	ASSERT_NE(squatter, INVALID_HANDLE_VALUE);
	EXPECT_EQ(platform::CreateToolPipe(squatted, &error), nullptr);
	EXPECT_TRUE(error.Contains(squatted)) << error.CStr();
	CloseHandle(squatter);
}


namespace
{
// Whether the Server service runs: without it there is no SMB loopback to open a pipe through.
bool IsServerServiceRunning (FString& OutState)
{
	const SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
	if (manager == nullptr)
	{
		OutState = FString::Format(
			"the service manager cannot be opened: {}", platform::GetSystemErrorMessage(GetLastError()));
		return false;
	}
	const SC_HANDLE service = OpenServiceW(manager, L"LanmanServer", SERVICE_QUERY_STATUS);
	SERVICE_STATUS status = {};
	const bool bQueried = service != nullptr && QueryServiceStatus(service, &status);
	OutState = bQueried
		? FString::Format("LanmanServer state {}", status.dwCurrentState)
		: FString("LanmanServer is not installed");
	if (service != nullptr)
	{
		CloseServiceHandle(service);
	}
	CloseServiceHandle(manager);
	return bQueried && status.dwCurrentState == SERVICE_RUNNING;
}

// "\\127.0.0.1\pipe\<name>": the same pipe reached through the SMB loopback, which the pipe sees as a remote client.
std::wstring ToLoopbackName (FStringView LocalName)
{
	return L"\\\\127.0.0.1\\pipe\\"
		+ std::wstring(FWideString(LocalName.RightChop(FStringView("\\\\.\\pipe\\").Len())).View());
}
}


TEST(ToolProcessPipeTest, ARemoteClientIsRefused)
{
	FString state;
	if (!IsServerServiceRunning(state))
	{
		GTEST_SKIP() << "the Server service is not running, so no SMB-loopback client can be made (" << state.CStr()
			<< ")";
	}

	// A pipe made without PIPE_REJECT_REMOTE_CLIENTS takes the loopback client: the client below is a remote one.
	const FString plainName = MakePipeName("remote-plain");
	const HANDLE plain = CreateNamedPipeW(
		FWideString(plainName.View()).CStr(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
		PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1u, 4096u, 4096u, 0u, nullptr);
	ASSERT_NE(plain, INVALID_HANDLE_VALUE);
	const HANDLE accepted = CreateFileW(
		ToLoopbackName(plainName).c_str(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, 0u, nullptr);
	const DWORD acceptedError = GetLastError();
	CloseHandle(plain);
	if (accepted == INVALID_HANDLE_VALUE)
	{
		// The Server service runs, but the loopback reaches no pipe all the same (the Workstation service stopped, a policy or
		// a firewall): the tool pipe's refusal below would prove nothing.
		GTEST_SKIP() << "the SMB loopback does not reach even a pipe that takes remote clients ("
			<< platform::GetSystemErrorMessage(acceptedError).CStr() << "), so no remote client can be made";
	}
	CloseHandle(accepted);

	const FString name = MakePipeName("remote");
	FString error;
	const std::unique_ptr<platform::IToolPipe> pipe = platform::CreateToolPipe(name, &error);
	ASSERT_NE(pipe, nullptr) << error.CStr();
	const HANDLE remote = CreateFileW(
		ToLoopbackName(name).c_str(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, 0u, nullptr);
	const DWORD remoteError = GetLastError();
	EXPECT_EQ(remote, INVALID_HANDLE_VALUE) << "an SMB-loopback client opened the tool pipe";
	if (remote != INVALID_HANDLE_VALUE)
	{
		CloseHandle(remote);
	}
	else
	{
		std::printf(
			"[ remote ] the loopback client was refused: %s\n", platform::GetSystemErrorMessage(remoteError).CStr());
	}
	EXPECT_FALSE(pipe->WaitForClient(platform::GetCurrentProcessId(), 200u));
}
