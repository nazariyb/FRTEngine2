// The out-of-process fake Blender (FakeBlenderChild.h): the "fake-blender" child mode of Core-Test, and CFakeBlender, the
// test side of its control folder. The child speaks decision 20's protocol through Core's own message writers and readers
// (ToolProtocol.h), on the client end of the bridge's pipe, as frt_export.py does on Blender's side.
#include "Assets/Tools/FakeBlenderChild.h"

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Tools/FakeExternalTool.h"

#include <algorithm>
#include <map>
#include <span>
#include <system_error>
#include <thread>

#include "Assets/Tools/ToolProtocol.h"
#include "Containers/WideString.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

#include <Windows.h>

using namespace frt;


namespace
{
constexpr FStringLiteral BehaviourFile = "behaviour.txt";

using FBehaviour = std::map<FString, FString>;

FBehaviour ParseBehaviour (FStringView Text)
{
	FBehaviour behaviour;
	for (FStringView rest = Text; !rest.IsEmpty();)
	{
		FStringView line = rest.ConsumeToken('\n').TrimEnd("\r");
		const FStringView key = line.ConsumeToken('=');
		if (!key.IsEmpty())
		{
			behaviour[FString(key)] = FString(line);
		}
	}
	return behaviour;
}

FBehaviour ReadBehaviour (const std::filesystem::path& Control)
{
	const std::optional<FString> text = platform::ReadFileText(Control / BehaviourFile.ToPath());
	return text ? ParseBehaviour(text->View()) : FBehaviour {};
}

FStringView Find (const FBehaviour& Behaviour, FStringView Key)
{
	const auto it = Behaviour.find(FString(Key));
	return it != Behaviour.end() ? it->second.View() : FStringView();
}

// Whether a list ("all", or comma-separated numbers) names N.
bool InList (FStringView List, uint64 N)
{
	if (List == FStringView("all"))
	{
		return true;
	}
	for (FStringView rest = List; !rest.IsEmpty();)
	{
		if (rest.ConsumeToken(',').TrimStart().TrimEnd().TryParse<uint64>() == std::optional<uint64>(N))
		{
			return true;
		}
	}
	return false;
}

// The next free <Prefix>-<n> in Control, made with CREATE_NEW so that concurrent fakes never claim one twice; 0 if none.
uint32 Claim (const std::filesystem::path& Control, FStringView Prefix)
{
	for (uint32 n = 1u; n < 100000u; ++n)
	{
		const std::filesystem::path path = Control / FString::Format("{}-{}", Prefix, n).ToPath();
		const HANDLE file =
			CreateFileW(path.c_str(), GENERIC_WRITE, 0u, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file != INVALID_HANDLE_VALUE)
		{
			const FString pid = FString::Format("{}\n", GetCurrentProcessId());
			DWORD written = 0u;
			WriteFile(file, pid.GetData(), pid.Len(), &written, nullptr);
			CloseHandle(file);
			return n;
		}
		if (GetLastError() != ERROR_FILE_EXISTS)
		{
			return 0u;
		}
	}
	return 0u;
}

void WriteRecord (const std::filesystem::path& Control, FStringView Name, FStringView Text)
{
	(void)platform::WriteFileAtomic(Control / Name.ToPath(), Text);
}

// Straight to the handle: the CRT's stdout would turn \n into \r\n.
void WriteStream (DWORD Stream, FStringView Text)
{
	DWORD written = 0u;
	WriteFile(GetStdHandle(Stream), Text.GetData(), Text.Len(), &written, nullptr);
}

HANDLE OpenPipe (FStringView Name)
{
	const FWideString name(Name);
	const ULONGLONG deadline = GetTickCount64() + 20000u;
	for (;;)
	{
		const HANDLE pipe =
			CreateFileW(name.CStr(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, 0u, nullptr);
		if (pipe != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY || GetTickCount64() >= deadline)
		{
			return pipe;
		}
		WaitNamedPipeW(name.CStr(), 1000u);   // another client holds it (a test posing as the tool): wait for the next listen
	}
}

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

bool WriteFrame (HANDLE Pipe, FStringView Json)
{
	const std::vector<uint8> frame = assets::EncodeToolFrame(Json);
	return !frame.empty() && WriteAll(Pipe, frame.data(), static_cast<uint32>(frame.size()));
}

// One frame's JSON; nullopt at the end of the pipe.
std::optional<FString> ReadFrame (HANDLE Pipe)
{
	uint32 length = 0u;
	if (!ReadAll(Pipe, &length, sizeof(length)) || length == 0u || length > assets::ToolFrameMaxBytes)
	{
		return std::nullopt;
	}
	FString json;
	std::vector<char> bytes(length);
	if (!ReadAll(Pipe, bytes.data(), length))
	{
		return std::nullopt;
	}
	return FString(FStringView(bytes.data(), length));
}

int64 Ticks ()
{
	LARGE_INTEGER now {};
	QueryPerformanceCounter(&now);
	return now.QuadPart;
}

[[noreturn]] void Crash ()
{
	// An access violation, as a crash in Blender would be: the job's DIE_ON_UNHANDLED_EXCEPTION ends the process at once.
	volatile int* const nowhere = reinterpret_cast<volatile int*>(static_cast<uintptr_t>(GetTickCount64() & 0u));
	*nowhere = 1;
	TerminateProcess(GetCurrentProcess(), 0xC0000005u);
	for (;;)
	{}
}

[[noreturn]] void SleepForever ()
{
	for (;;)
	{
		Sleep(INFINITE);
	}
}

// What the bridge set, and what it should have removed but did not.
FString DescribeLaunch (std::span<const FString> Arguments)
{
	FString text;
	for (const FString& argument : Arguments)
	{
		text.AppendFormat("{}\n", argument);
	}
	for (const FStringView name : {
		FStringView("PYTHONHASHSEED"), FStringView("PYTHONNOUSERSITE"), FStringView("BLENDER_USER_RESOURCES"),
		FStringView("TEMP"), FStringView("TMP")
	})
	{
		if (const std::optional<FString> value = platform::GetEnvironmentValue(name))
		{
			text.AppendFormat("env {}={}\n", name, *value);
		}
	}
	// The variables a test sets in its own environment before it runs the tool (BlenderBridgeTest): the bridge removes them.
	for (const FStringView name : {
		FStringView("PYTHONPATH"), FStringView("BLENDER_SYSTEM_SCRIPTS"), FStringView("BLENDER_USER_CONFIG"),
		FStringView("BLENDER_OCIO"), FStringView("OCIO"), FStringView("OCIO_ACTIVE_DISPLAYS"), FStringView("TMPDIR")
	})
	{
		if (platform::GetEnvironmentValue(name).has_value())
		{
			text.AppendFormat("inherited {}\n", name);
		}
	}
	return text;
}

// "fake-blender --control <folder> <Blender's command line ...> -- --pipe <name>": see FakeBlenderChild.h.
int RunFakeBlender (std::span<const FString> Arguments)
{
	std::filesystem::path control;
	FString pipeName;
	for (size_t i = 0u; i + 1u < Arguments.size(); ++i)
	{
		if (Arguments[i] == "--control")
		{
			control = Arguments[i + 1u].ToPath();
		}
		else if (Arguments[i] == "--pipe")
		{
			pipeName = Arguments[i + 1u];
		}
	}
	if (control.empty() || pipeName.IsEmpty())
	{
		WriteStream(STD_ERROR_HANDLE, "fake-blender: no --control or --pipe\n");
		return 2;
	}
	const uint32 start = Claim(control, "start");
	FBehaviour behaviour = ReadBehaviour(control);
	WriteRecord(control, FString::Format("launch-{}.txt", start).View(), DescribeLaunch(Arguments).View());
	WriteStream(
		STD_OUTPUT_HANDLE, FString::Format("fake-blender {} starts (pid {})\n", start, GetCurrentProcessId()).View());
	if (InList(Find(behaviour, "exit-before-connect"), start))
	{
		WriteStream(STD_ERROR_HANDLE, "fake-blender: told to exit before it connects\n");
		return 3;
	}
	if (const std::optional<uint32> delay = Find(behaviour, "connect-delay-ms").TryParse<uint32>())
	{
		Sleep(*delay);
	}
	const HANDLE pipe = OpenPipe(pipeName.View());
	if (pipe == INVALID_HANDLE_VALUE)
	{
		WriteStream(
			STD_ERROR_HANDLE, FString::Format("fake-blender: cannot open {}: {}\n", pipeName, GetLastError()).View());
		return 10;
	}
	WriteRecord(control, FString::Format("connected-{}", GetCurrentProcessId()).View(), "connected\n");
	if (InList(Find(behaviour, "exit-before-hello"), start))
	{
		WriteStream(STD_ERROR_HANDLE, "fake-blender: told to exit before its hello\n");
		CloseHandle(pipe);
		return 4;
	}
	if (const std::optional<uint32> delay = Find(behaviour, "hello-delay-ms").TryParse<uint32>())
	{
		Sleep(*delay);   // a slow hello: the bridge waits in its hello read meanwhile
	}

	assets::SToolHello hello;
	const FStringView ownVersion = Find(behaviour, FString::Format("version-{}", start).View());
	hello.VersionString = !ownVersion.IsEmpty() ? FString(ownVersion)
		: !Find(behaviour, "version").IsEmpty() ? FString(Find(behaviour, "version"))
		: FString("4.5.3");
	hello.BuildHash = "0123456789abcdef";
	hello.ExporterVersion = "4.5.47";
	hello.Python = "3.11.9";
	const std::optional<FString> seed = platform::GetEnvironmentValue("PYTHONHASHSEED");
	hello.HashRandomization =
		Find(behaviour, "hash-randomization").TryParse<int64>().value_or(seed && *seed == "0" ? 0 : 1);
	for (FStringView rest = Find(behaviour, "missing"); !rest.IsEmpty();)
	{
		hello.MissingArguments.emplace_back(rest.ConsumeToken(','));
	}
	if (!WriteFrame(pipe, assets::WriteToolHello(hello).View()))
	{
		return 11;
	}

	HANDLE held = INVALID_HANDLE_VALUE;
	for (;;)
	{
		const std::optional<FString> json = ReadFrame(pipe);
		if (!json)
		{
			// EOF: the host closed the pipe.
			WriteRecord(
				control, FString::Format("eof-{}", GetCurrentProcessId()).View(),
				FString::Format("{}\n", Ticks()).View());
			if (!Find(ReadBehaviour(control), "ignore-eof").IsEmpty())
			{
				WriteStream(STD_ERROR_HANDLE, "fake-blender: ignores the end of its pipe\n");
				SleepForever();
			}
			CloseHandle(pipe);
			return 0;
		}
		assets::SToolExportMessage request;
		FString error;
		if (!assets::ParseToolExport(json->View(), request, error))
		{
			WriteStream(STD_ERROR_HANDLE, FString::Format("fake-blender: not an export request: {}\n", error).View());
			return 12;
		}
		const uint32 exportIndex = Claim(control, "export");
		behaviour = ReadBehaviour(control);
		// Its lines first: a test that sees exporting-<id> and kills it finds them in the process's last lines.
		WriteStream(STD_OUTPUT_HANDLE, FString::Format("fake-blender: exporting {}\n", request.Source).View());
		WriteStream(STD_ERROR_HANDLE, FString::Format("fake-blender: a warning of request {}\n", request.Id).View());
		WriteRecord(
			control, FString::Format("exporting-{}", request.Id).View(),
			FString::Format("{}\n", GetCurrentProcessId()).View());
		const std::filesystem::path temp = platform::GetEnvironmentPath("TEMP");
		std::error_code ec;
		WriteRecord(
			control, FString::Format("temp-{}.txt", request.Id).View(),
			FString::Format(
				"{}\n{}\n", FString::FromPath(temp), std::filesystem::is_directory(temp, ec) ? "exists" : "missing")
				.View());
		const int64 begin = Ticks();
		if (request.bCrash || InList(Find(behaviour, "crash-exports"), exportIndex))
		{
			WriteStream(STD_ERROR_HANDLE, "fake-blender: crashing now\n");
			Crash();
		}
		if (InList(Find(behaviour, "hang-exports"), exportIndex))
		{
			SleepForever();
		}
		if (InList(Find(behaviour, "hold-exports"), exportIndex))
		{
			// Held until the test lets it through (release-<export> or release-all in the control folder): an export in flight
			// that no delay decides (log decision 22). A kill or the bridge's abort ends the process meanwhile. Never longer than
			// HoldBoundMs: a case that fails before it lets the export go must not hold its request for ToolTimeoutSec.
			WriteRecord(
				control, FString::Format("held-{}", exportIndex).View(),
				FString::Format("{}\n", GetCurrentProcessId()).View());
			const std::filesystem::path release = control / FString::Format("release-{}", exportIndex).ToPath();
			const std::filesystem::path releaseAll = control / "release-all";
			const auto holdEnd =
				std::chrono::steady_clock::now() + std::chrono::milliseconds(test::CFakeBlender::HoldBoundMs);
			while (!std::filesystem::exists(release, ec) && !std::filesystem::exists(releaseAll, ec))
			{
				if (std::chrono::steady_clock::now() >= holdEnd)
				{
					WriteRecord(
						control, FString::Format("hold-timeout-{}", exportIndex).View(),
						FString::Format("{}\n", GetCurrentProcessId()).View());
					break;
				}
				Sleep(2u);
			}
		}
		if (request.DelayMs > 0u)
		{
			Sleep(request.DelayMs);
		}
		if (!Find(behaviour, "temp-write").IsEmpty())
		{
			(void)platform::WriteFileText(
				temp / FString::Format("fake-export-{}.tmp", request.Id).ToPath(), "a re-encoded image\n");
		}

		// The export: three files, as Blender's GLTF_SEPARATE writes a .gltf, its .bin and an image.
		const std::filesystem::path out = request.OutDir.ToPath();
		FString gltf = FString::Format(
			"{{\"asset\":{{\"version\":\"2.0\"}},\"source\":\"{}\",\"settings\":{}",
			FString::FromPath(std::filesystem::path(request.Source.ToPath()).filename()), request.Settings.size());
		if (!Find(behaviour, "nondeterministic").IsEmpty())
		{
			gltf.AppendFormat(",\"export\":{}", exportIndex);
		}
		gltf += "}";
		(void)platform::WriteFileText(out / "export.gltf", gltf.View());
		(void)platform::WriteFileText(out / "export.bin", "BIN0");
		(void)platform::WriteFileText(out / "tex.png", "a PNG's bytes");
		if (!Find(behaviour, "keep-open").IsEmpty())
		{
			if (held != INVALID_HANDLE_VALUE)
			{
				CloseHandle(held);
			}
			// Held without delete sharing until the next request or the exit: the bridge's delete of out_dir is refused.
			held = CreateFileW(
				(out / "held.bin").c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
				FILE_ATTRIBUTE_NORMAL, nullptr);
		}

		assets::SToolReply reply;
		reply.Id = InList(Find(behaviour, "wrong-id-exports"), exportIndex) ? request.Id + 1000u : request.Id;
		if (InList(Find(behaviour, "fail-exports"), exportIndex))
		{
			reply.Kind = assets::EToolReplyKind::Failed;
			reply.Message = FString::Format("the fake was told to fail export {}", exportIndex);
		}
		else
		{
			reply.Kind = assets::EToolReplyKind::Exported;
			reply.Files = { "export.bin", "export.gltf", "tex.png" };
			for (FStringView rest = Find(behaviour, "inputs"); !rest.IsEmpty();)
			{
				const FStringView path = rest.ConsumeToken('|');
				assets::SToolInput input = test::StatToolInput(path.ToPath());
				input.AbsolutePath = FString(path);
				reply.Inputs.push_back(std::move(input));
			}
			if (FStringView passthrough = Find(behaviour, "passthrough"); !passthrough.IsEmpty())
			{
				const FStringView file = passthrough.ConsumeToken('|');
				reply.PassThrough.push_back(
					assets::SToolPassThrough { FString(file), FString(passthrough), FString() });
			}
			reply.Warnings = { FString::Format("a warning of the fake's export {}", exportIndex) };
		}
		WriteRecord(
			control, FString::Format("span-{}.txt", request.Id).View(),
			FString::Format("{} {} {}\n", GetCurrentProcessId(), begin, Ticks()).View());
		const FString marker = FString::Format("{}\n", assets::MakeToolLogMarker(request.Id));
		const bool bLateLog = InList(Find(behaviour, "late-log-exports"), exportIndex);
		const bool bExitAfter = InList(Find(behaviour, "exit-after-exports"), exportIndex);
		if (bExitAfter)
		{
			// Before the reply: a test that has the reply knows this process is ending.
			WriteRecord(
				control, FString::Format("exit-after-{}", GetCurrentProcessId()).View(),
				FString::Format("{}\n", exportIndex).View());
		}
		if (!bLateLog)
		{
			WriteStream(STD_OUTPUT_HANDLE, marker.View());
			WriteStream(STD_ERROR_HANDLE, marker.View());
		}
		if (!WriteFrame(pipe, assets::WriteToolReply(reply).View()))
		{
			return 13;
		}
		if (bLateLog)
		{
			// The reply first, the request's last lines and its markers 300 ms later: the host's drain running late, as
			// under load (the bridge waits for the markers).
			Sleep(300u);
			WriteStream(
				STD_OUTPUT_HANDLE, FString::Format("fake-blender: a late line of request {}\n", request.Id).View());
			WriteStream(
				STD_ERROR_HANDLE, FString::Format("fake-blender: a late traceback of request {}\n", request.Id).View());
			WriteStream(STD_OUTPUT_HANDLE, marker.View());
			WriteStream(STD_ERROR_HANDLE, marker.View());
		}
		if (bExitAfter)
		{
			CloseHandle(pipe);
			return 0;   // ended right after it served the request, before the next one is written
		}
	}
}

const bool bFakeBlenderRegistered = test::RegisterChildMode(test::FakeBlenderMode, &RunFakeBlender);

uint32 CountClaims (const std::filesystem::path& Control, FStringView Prefix)
{
	uint32 count = 0u;
	while (std::filesystem::exists(Control / FString::Format("{}-{}", Prefix, count + 1u).ToPath()))
	{
		++count;
	}
	return count;
}
}


namespace frt::test
{
CFakeBlender::CFakeBlender (std::filesystem::path InControl)
	: Control(std::move(InControl))
{
	std::error_code ec;
	std::filesystem::remove_all(Control, ec);
	std::filesystem::create_directories(Control, ec);
}

std::vector<FString> CFakeBlender::GetPrependArguments () const
{
	return { FString(ChildModeSwitch) + FakeBlenderMode, "--control", FString::FromPath(Control) };
}

#if FRT_WITH_DEV_TOOLS
assets::SToolLocatorRoots CFakeBlender::MakeRoots (platform::SFileVersion FileVersion) const
{
	assets::SToolLocatorRoots roots;
	roots.ExeOverride = platform::GetExecutablePath();
	roots.PrependArguments = GetPrependArguments();
	roots.Versions = { { roots.ExeOverride, FileVersion } };
	return roots;
}
#endif

void CFakeBlender::Set (FStringView Key, FStringView Value)
{
	FBehaviour behaviour = ReadBehaviour(Control);
	if (Value.IsEmpty())
	{
		behaviour.erase(FString(Key));
	}
	else
	{
		behaviour[FString(Key)] = FString(Value);
	}
	FString text;
	for (const auto& [key, value] : behaviour)
	{
		text.AppendFormat("{}={}\n", key, value);
	}
	(void)platform::WriteFileAtomic(Control / BehaviourFile.ToPath(), text.View());
}

uint32 CFakeBlender::GetStarts () const
{
	return CountClaims(Control, "start");
}

uint32 CFakeBlender::GetExports () const
{
	return CountClaims(Control, "export");
}

void CFakeBlender::Release (uint32 Export) const
{
	(void)platform::WriteFileText(Control / FString::Format("release-{}", Export).ToPath(), "release\n");
}

void CFakeBlender::ReleaseAll () const
{
	(void)platform::WriteFileText(Control / "release-all", "release\n");
}

std::vector<std::pair<uint32, uint32>> CFakeBlender::GetHeld () const
{
	std::vector<std::pair<uint32, uint32>> held;
	std::error_code ec;
	for (std::filesystem::directory_iterator it(Control, ec), end; !ec && it != end; it.increment(ec))
	{
		const FString name = FString::FromPath(it->path().filename());
		if (!name.StartsWith("held-"))
		{
			continue;
		}
		const std::optional<FString> text = platform::ReadFileText(it->path());
		const std::optional<uint32> pid =
			text && text->View().EndsWith("\n") ? text->View().TrimEnd("\n").TryParse<uint32>() : std::nullopt;
		const std::optional<uint32> exportIndex = name.View().RightChop(5u).TryParse<uint32>();
		if (pid && exportIndex)
		{
			held.emplace_back(*exportIndex, *pid);
		}
	}
	std::sort(held.begin(), held.end());
	return held;
}

bool CFakeBlender::WaitHeld (uint32 Count, std::chrono::milliseconds Timeout) const
{
	return WaitUntil([&] () { return GetHeld().size() >= Count; }, Timeout);
}

std::optional<FString> CFakeBlender::ReadLaunch (uint32 Start) const
{
	return platform::ReadFileText(Control / FString::Format("launch-{}.txt", Start).ToPath());
}

std::optional<uint32> CFakeBlender::WaitExporting (uint64 Id, std::chrono::milliseconds Timeout) const
{
	std::optional<uint32> pid;
	const std::filesystem::path file = Control / FString::Format("exporting-{}", Id).ToPath();
	(void)WaitUntil([&] ()
	{
		if (const std::optional<FString> text = platform::ReadFileText(file); text && text->View().EndsWith("\n"))
		{
			pid = text->View().TrimEnd("\n").TryParse<uint32>();
		}
		return pid.has_value();
	}, Timeout);
	return pid;
}

std::optional<uint64> CFakeBlender::WaitAnyExporting (std::chrono::milliseconds Timeout) const
{
	std::optional<uint64> found;
	(void)WaitUntil([&] ()
	{
		std::error_code ec;
		for (std::filesystem::directory_iterator it(Control, ec), end; !ec && it != end; it.increment(ec))
		{
			const FString name = FString::FromPath(it->path().filename());
			if (name.StartsWith("exporting-"))
			{
				const std::optional<uint64> id = name.View().RightChop(10u).TryParse<uint64>();
				if (id && (!found || *id < *found))
				{
					found = id;
				}
			}
		}
		return found.has_value();
	}, Timeout);
	return found;
}

bool CFakeBlender::WaitEof (uint32 ProcessId, std::chrono::milliseconds Timeout) const
{
	const std::filesystem::path file = Control / FString::Format("eof-{}", ProcessId).ToPath();
	return WaitUntil([&] ()
	{
		std::error_code ec;
		return std::filesystem::exists(file, ec);
	}, Timeout);
}

bool CFakeBlender::WaitConnected (uint32 ProcessId, std::chrono::milliseconds Timeout) const
{
	const std::filesystem::path file = Control / FString::Format("connected-{}", ProcessId).ToPath();
	return WaitUntil([&] ()
	{
		std::error_code ec;
		return std::filesystem::exists(file, ec);
	}, Timeout);
}

std::vector<SFakeBlenderSpan> CFakeBlender::GetSpans () const
{
	std::vector<SFakeBlenderSpan> spans;
	std::error_code ec;
	for (std::filesystem::directory_iterator it(Control, ec), end; !ec && it != end; it.increment(ec))
	{
		const FString name = FString::FromPath(it->path().filename());
		if (!name.StartsWith("span-") || !name.View().EndsWith(".txt"))
		{
			continue;
		}
		const std::optional<FString> text = platform::ReadFileText(it->path());
		if (!text)
		{
			continue;
		}
		FStringView rest = text->View().TrimEnd("\n");
		SFakeBlenderSpan span;
		span.Id = name.View().RightChop(5u).LeftChop(4u).TryParse<uint64>().value_or(0u);
		span.ProcessId = rest.ConsumeToken(' ').TryParse<uint32>().value_or(0u);
		span.Start = rest.ConsumeToken(' ').TryParse<int64>().value_or(0);
		span.End = rest.TryParse<int64>().value_or(0);
		spans.push_back(span);
	}
	std::sort(
		spans.begin(), spans.end(), [] (const SFakeBlenderSpan& A, const SFakeBlenderSpan& B) { return A.Id < B.Id; });
	return spans;
}

uint32 CFakeBlender::GetPeakConcurrency () const
{
	std::vector<std::pair<int64, int32>> events;
	for (const SFakeBlenderSpan& span : GetSpans())
	{
		events.emplace_back(span.Start, 1);
		events.emplace_back(span.End, -1);
	}
	std::sort(
		events.begin(), events.end(),
		[] (const auto& A, const auto& B) { return A.first != B.first ? A.first < B.first : A.second < B.second; });
	int32 now = 0;
	int32 peak = 0;
	for (const auto& [tick, change] : events)
	{
		now += change;
		peak = (std::max)(peak, now);
	}
	return static_cast<uint32>(peak);
}

std::optional<FString> CFakeBlender::ReadTempRecord (uint64 Id) const
{
	return platform::ReadFileText(Control / FString::Format("temp-{}.txt", Id).ToPath());
}
}
