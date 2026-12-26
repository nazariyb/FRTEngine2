// The external-tool pipe protocol (Assets/Tools/ToolProtocol.h; M9c decision 20), process-free: frames over an in-memory
// IToolPipe, the four messages through the one JSON writer and its one reader, the name checks and the log markers.
// Invariants:
// - a frame is its length (uint32, little-endian) then its bytes; a length over 64 MiB, or of zero, is refused before any
//   of its payload is read; a frame cut short by EOF is Closed, one that does not arrive in time a Timeout;
// - hello, export, exported and failed round-trip field for field (non-ASCII paths, a 64-bit inode above INT64_MAX,
//   settings in their order); export writes delay_ms and crash only when set;
// - a frame that is not a JSON object, has no type, or lacks or mistypes a field is a protocol error naming the field;
// - a reply to another request than the one sent is refused, naming both ids;
// - a written file's name is relative to the export directory: absolute, drive, colon, backslash, empty, "." and ".."
//   segments and Windows device names (CON, nul.png, COM1.bin, COM and LPT with a superscript 1-3, CONIN$, CONOUT$) are
//   refused, in IsSafeToolFileName and in a reply (files, passthrough.file); a pass-through file must be one of the files,
//   and inputs and pass-through sources must be absolute paths;
// - a request's log is the lines of a stream between the previous marker and its own "[frt-export] end <id>" (exactly
//   that id, CR ignored); an earlier request's late lines are dropped, later lines stay pending, no marker moves nothing.
// Seen failing: the cap check removed (the cap case read the payload), the id check removed (the unknown-id case parsed),
// ".." allowed (the name case accepted "a/../b"), the device check removed (the name case accepted "nul.png"), the check
// without the superscript and console names (it accepted all five of them), the marker matched as a prefix ("end 70"
// taken for 7), and the earlier marker not reset (the late lines of request 6 joined request 7's log).
// - Blender's launch (BlenderTool.h, decision 23): its command line, environment rules, temporary directory and export
//   message are one golden text that holds the BridgeVersion, so a change of any of them is seen here, beside the GUID
//   that must move with it.
// Seen failing (the golden): the command line without --offline-mode, and PYTHON* no longer removed, each changed the text;
// so did the environment rules' BLENDER_*, OCIO* and TMPDIR (decision 19's gap), with the GUID that moved with them.
// Every configuration: no process, no seam.
#include <gtest/gtest.h>

#include <cstring>
#include <span>
#include <vector>

#include "Assets/Tools/BlenderTool.h"
#include "Assets/Tools/ToolProtocol.h"
#include "Containers/String.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// An IToolPipe over bytes in memory: ReadExact serves Incoming in order and, once it runs short, answers Closed (or
// Timeout); every requested read size is recorded, so a test sees what was (not) read.
class CMemoryPipe final : public platform::IToolPipe
{
public:
	[[nodiscard]] virtual FStringView GetName () const override { return "\\\\.\\pipe\\frt-test-memory"; }
	virtual bool WaitForClient (uint32, uint32) override { return true; }

	virtual bool Write (std::span<const uint8> Bytes) override
	{
		Written.insert(Written.end(), Bytes.begin(), Bytes.end());
		return true;
	}

	virtual platform::EPipeRead ReadExact (std::span<uint8> Out, uint32) override
	{
		ReadSizes.push_back(Out.size());
		if (Incoming.size() - ReadAt < Out.size())
		{
			ReadAt = Incoming.size();
			return bTimeoutWhenShort ? platform::EPipeRead::Timeout : platform::EPipeRead::Closed;
		}
		if (!Out.empty())
		{
			std::memcpy(Out.data(), Incoming.data() + ReadAt, Out.size());
		}
		ReadAt += Out.size();
		return platform::EPipeRead::Ok;
	}

	virtual void Close () override {}

	void Feed (std::span<const uint8> Bytes) { Incoming.insert(Incoming.end(), Bytes.begin(), Bytes.end()); }

	void FeedLength (uint32 Length)
	{
		const uint8 header[4] = {
			static_cast<uint8>(Length), static_cast<uint8>(Length >> 8u), static_cast<uint8>(Length >> 16u),
			static_cast<uint8>(Length >> 24u)
		};
		Feed(header);
	}

	std::vector<uint8> Incoming;
	size_t ReadAt = 0u;
	std::vector<uint8> Written;
	std::vector<size_t> ReadSizes;
	bool bTimeoutWhenShort = false;
};


SToolReply MakeExported (uint64 Id)
{
	SToolReply reply;
	reply.Kind = EToolReplyKind::Exported;
	reply.Id = Id;
	reply.Files = { "export.gltf", "export.bin", "Текстура колір.png" };
	SToolInput library;
	library.AbsolutePath = "C:/Проєкт/Ресурси/lib.blend";
	library.bExists = true;
	library.Size = 123456u;
	library.LastWriteTimeNs = 1765800000123456789;
	library.FileIndex = 0xFFFF'FFFF'FFFF'FFFEull;   // above INT64_MAX: an unsigned 64-bit field, never a signed one
	SToolInput missing;
	missing.AbsolutePath = "C:/Проєкт/textures/missing.png";
	reply.Inputs = { library, missing };
	reply.PassThrough = { SToolPassThrough { "Текстура колір.png", "C:/Проєкт/textures/Текстура колір.png", {} } };
	reply.Warnings = { "scripted driver left off: Cube.location[0]", "saved by Blender 5.4, newer than this 5.3" };
	return reply;
}

void ExpectSameReply (const SToolReply& A, const SToolReply& B)
{
	EXPECT_EQ(A.Kind, B.Kind);
	EXPECT_EQ(A.Id, B.Id);
	EXPECT_EQ(A.Files, B.Files);
	ASSERT_EQ(A.Inputs.size(), B.Inputs.size());
	for (size_t i = 0u; i < A.Inputs.size(); ++i)
	{
		EXPECT_EQ(A.Inputs[i].AbsolutePath, B.Inputs[i].AbsolutePath);
		EXPECT_EQ(A.Inputs[i].bExists, B.Inputs[i].bExists);
		EXPECT_EQ(A.Inputs[i].Size, B.Inputs[i].Size);
		EXPECT_EQ(A.Inputs[i].LastWriteTimeNs, B.Inputs[i].LastWriteTimeNs);
		EXPECT_EQ(A.Inputs[i].FileIndex, B.Inputs[i].FileIndex);
	}
	ASSERT_EQ(A.PassThrough.size(), B.PassThrough.size());
	for (size_t i = 0u; i < A.PassThrough.size(); ++i)
	{
		EXPECT_EQ(A.PassThrough[i].File, B.PassThrough[i].File);
		EXPECT_EQ(A.PassThrough[i].Source, B.PassThrough[i].Source);
	}
	EXPECT_EQ(A.Warnings, B.Warnings);
	EXPECT_EQ(A.Message, B.Message);
}

// Reply's JSON with Field's value replaced by Value (Value as JSON text).
FString WithField (FStringView Json, FStringView Field, FStringView Value)
{
	const FString key = FString::Format("\"{}\":", Field);
	const uint32 at = Json.Find(key);
	EXPECT_NE(at, FStringView::NotFound) << key.CStr();
	uint32 end = at + key.Len();
	uint32 depth = 0u;
	bool bString = false;
	for (; end < Json.Len(); ++end)
	{
		const char c = Json[end];
		if (bString)
		{
			if (c == '\\')
			{
				++end;
			}
			else if (c == '"')
			{
				bString = false;
			}
			continue;
		}
		if (c == '"')
		{
			bString = true;
		}
		else if (c == '[' || c == '{')
		{
			++depth;
		}
		else if (c == ']' || c == '}')
		{
			if (depth == 0u)
			{
				break;
			}
			--depth;
		}
		else if (c == ',' && depth == 0u)
		{
			break;
		}
	}
	return FString(Json.Left(at + key.Len())) + Value + FString(Json.RightChop(end));
}
}


TEST(ToolProtocolTest, AFrameIsItsLittleEndianLengthThenItsBytes)
{
	const FStringView json = "{\"type\":\"hello\"}";
	const std::vector<uint8> frame = EncodeToolFrame(json);
	ASSERT_EQ(frame.size(), 4u + json.Len());
	EXPECT_EQ(frame[0], json.Len());
	EXPECT_EQ(frame[1], 0u);
	EXPECT_EQ(frame[2], 0u);
	EXPECT_EQ(frame[3], 0u);
	EXPECT_EQ(std::memcmp(frame.data() + 4, json.GetData(), json.Len()), 0);
	EXPECT_TRUE(EncodeToolFrame("").empty()) << "an empty frame is no message";

	CMemoryPipe pipe;
	ASSERT_TRUE(WriteToolFrame(pipe, json));
	EXPECT_EQ(pipe.Written, frame);
	EXPECT_FALSE(WriteToolFrame(pipe, ""));

	// Two frames back to back read back in order, a non-ASCII one included; the length counts bytes.
	const FString second = WriteToolExport(
		SToolExportMessage { 3u, "C:/Проєкт/Корабель.blend", "C:/DDC/Tmp/Tools/1-2/p1/export/3", {}, 0u, false });
	pipe.Feed(frame);
	pipe.Feed(EncodeToolFrame(second));
	FString read;
	ASSERT_EQ(ReadToolFrame(pipe, 1000u, read), EToolFrameRead::Ok);
	EXPECT_EQ(read, json);
	ASSERT_EQ(ReadToolFrame(pipe, 1000u, read), EToolFrameRead::Ok);
	EXPECT_EQ(read, second);
	EXPECT_EQ(ReadToolFrame(pipe, 1000u, read), EToolFrameRead::Closed) << "nothing more: EOF";
}

TEST(ToolProtocolTest, AFrameOverTheCapIsRefusedBeforeItsPayloadIsRead)
{
	CMemoryPipe over;
	over.FeedLength(ToolFrameMaxBytes + 1u);
	over.Feed(std::vector<uint8>(16u, uint8('x')));
	FString json;
	EXPECT_EQ(ReadToolFrame(over, 1000u, json), EToolFrameRead::TooLarge);
	EXPECT_EQ(over.ReadSizes, (std::vector<size_t> { 4u })) << "only the length was read";
	EXPECT_TRUE(json.IsEmpty());

	CMemoryPipe zero;
	zero.FeedLength(0u);
	EXPECT_EQ(ReadToolFrame(zero, 1000u, json), EToolFrameRead::TooLarge) << "an empty frame is a protocol error";

	// Exactly the cap is a frame: its payload is asked for (and here cut short by EOF).
	CMemoryPipe atCap;
	atCap.FeedLength(ToolFrameMaxBytes);
	EXPECT_EQ(ReadToolFrame(atCap, 1000u, json), EToolFrameRead::Closed);
	EXPECT_EQ(atCap.ReadSizes, (std::vector<size_t> { 4u, ToolFrameMaxBytes }));

	// The writer refuses what the reader would.
	EXPECT_TRUE(EncodeToolFrame(FString::Repeat("x", ToolFrameMaxBytes + 1u)).empty());
}

TEST(ToolProtocolTest, AShortReadIsClosedAndALateOneATimeout)
{
	FString json;
	CMemoryPipe shortPayload;
	shortPayload.FeedLength(10u);
	shortPayload.Feed(std::vector<uint8>(5u, uint8('{')));
	EXPECT_EQ(ReadToolFrame(shortPayload, 1000u, json), EToolFrameRead::Closed) << "EOF inside the payload";

	CMemoryPipe shortHeader;
	shortHeader.Feed(std::vector<uint8> { 7u, 0u });
	EXPECT_EQ(ReadToolFrame(shortHeader, 1000u, json), EToolFrameRead::Closed) << "EOF inside the length";

	CMemoryPipe late;
	late.bTimeoutWhenShort = true;
	late.FeedLength(10u);
	EXPECT_EQ(ReadToolFrame(late, 1000u, json), EToolFrameRead::Timeout);
	EXPECT_TRUE(json.IsEmpty());
}

TEST(ToolProtocolTest, EveryMessageRoundTrips)
{
	FString error;

	SToolHello hello;
	hello.VersionString = "5.3.1";
	hello.BuildHash = "6dba84d904e6";
	hello.ExporterVersion = "5.3.43";
	hello.Python = "3.13.13";
	hello.HashRandomization = 0;
	hello.MissingArguments = { "export_keep_originals", "collection" };
	const FString helloJson = WriteToolHello(hello);
	const std::optional<FString> type = ReadToolMessageType(helloJson);
	ASSERT_TRUE(type.has_value());
	EXPECT_EQ(*type, "hello");
	SToolHello helloBack;
	ASSERT_TRUE(ParseToolHello(helloJson, helloBack, error)) << error.CStr();
	EXPECT_EQ(helloBack, hello);

	SToolExportMessage request;
	request.Id = 0xFFFF'FFFF'0000'0001ull;
	request.Source = "C:/Проєкт/Ресурси/Корабель \"нове\" \\ 1.blend";
	request.OutDir = "C:/DDC/Tmp/Tools/4242-1d9a/p1/export/7";
	request.Settings = {
		{ "Scene", "Друга сцена" },
		{ "Collection", "" },
		{ "ApplyModifiers", "true" },
		{ "IncludeHidden", "false" }
	};
	request.DelayMs = 250u;
	request.bCrash = true;
	const FString requestJson = WriteToolExport(request);
	SToolExportMessage requestBack;
	ASSERT_TRUE(ParseToolExport(requestJson, requestBack, error)) << error.CStr();
	EXPECT_EQ(requestBack, request) << requestJson.CStr();

	// The dev fields are written only when set.
	request.DelayMs = 0u;
	request.bCrash = false;
	const FString plainJson = WriteToolExport(request);
	EXPECT_FALSE(plainJson.Contains("delay_ms")) << plainJson.CStr();
	EXPECT_FALSE(plainJson.Contains("crash")) << plainJson.CStr();
	ASSERT_TRUE(ParseToolExport(plainJson, requestBack, error)) << error.CStr();
	EXPECT_EQ(requestBack, request);

	const SToolReply exported = MakeExported(7u);
	const FString exportedJson = WriteToolReply(exported);
	SToolReply exportedBack;
	ASSERT_TRUE(ParseToolReply(exportedJson, 7u, exportedBack, error)) << error.CStr();
	ExpectSameReply(exportedBack, exported);

	SToolReply failed;
	failed.Kind = EToolReplyKind::Failed;
	failed.Id = 8u;
	failed.Message = "Error: Cannot read file \"C:/Проєкт/x.blend\": No such file";
	SToolReply failedBack;
	ASSERT_TRUE(ParseToolReply(WriteToolReply(failed), 8u, failedBack, error)) << error.CStr();
	ExpectSameReply(failedBack, failed);

	// Fields a reader does not know are ignored (a later script may add some).
	SToolReply extraBack;
	ASSERT_TRUE(ParseToolReply(WithField(exportedJson, "warnings", "[],\"elapsed_ms\":12"), 7u, extraBack, error))
		<< error.CStr();
	EXPECT_TRUE(extraBack.Warnings.empty());
}

TEST(ToolProtocolTest, AMalformedFrameIsAProtocolError)
{
	FString error;
	SToolHello hello;
	SToolExportMessage request;
	SToolReply reply;
	const auto expectRefused = [&] (FStringView Json, FStringView ErrorPart)
	{
		error.Clear();
		EXPECT_FALSE(ParseToolReply(Json, 7u, reply, error)) << Json.GetData();
		EXPECT_TRUE(error.Contains(ErrorPart)) << Json.GetData() << " -> " << error.CStr();
	};
	expectRefused("{not json", "not JSON");
	expectRefused("[1,2]", "not a JSON object");
	expectRefused("{}", "'type' is missing");
	expectRefused("{\"type\":5}", "'type' is not a string");
	expectRefused("{\"type\":\"hello\",\"id\":7}", "expected an exported or failed reply");

	const FString exported = WriteToolReply(MakeExported(7u));
	expectRefused(WithField(exported, "id", "\"7\""), "'id' is not a number");
	expectRefused(WithField(exported, "id", "-7"), "'id' is not an unsigned");
	expectRefused(WithField(exported, "id", "7.5"), "'id' is not an unsigned");
	expectRefused(WithField(exported, "files", "\"export.gltf\""), "'files' is not an array");
	expectRefused(WithField(exported, "files", "[1]"), "'files' is not a string");
	expectRefused(WithField(exported, "inputs", "[\"C:/x\"]"), "not an object");
	expectRefused(WithField(exported, "exists", "\"yes\""), "'exists' is not true or false");
	expectRefused(WithField(exported, "ino", "-1"), "'ino' is not an unsigned");
	expectRefused(WithField(exported, "ino", "18446744073709551616"), "'ino' is not an unsigned");
	expectRefused(
		"{\"type\":\"exported\",\"id\":7,\"files\":[],\"inputs\":[],\"warnings\":[]}", "'passthrough' is missing");
	expectRefused("{\"type\":\"failed\",\"id\":7}", "'message' is missing");

	EXPECT_FALSE(ParseToolHello("{\"type\":\"hello\",\"version_string\":\"5.3.1\"}", hello, error));
	EXPECT_TRUE(error.Contains("'build_hash' is missing")) << error.CStr();
	SToolHello full;
	full.VersionString = "5.3.1";
	EXPECT_FALSE(ParseToolHello(WithField(WriteToolHello(full), "hash_randomization", "\"0\""), hello, error));
	EXPECT_TRUE(error.Contains("'hash_randomization'")) << error.CStr();
	EXPECT_FALSE(ParseToolHello(WriteToolExport(SToolExportMessage {}), hello, error)) << "an export is no hello";

	EXPECT_FALSE(ParseToolExport(
		WithField(WriteToolExport(SToolExportMessage { 1u, "C:/a.blend", "C:/out", {}, 0u, false }), "settings", "[]"),
		request, error));
	EXPECT_TRUE(error.Contains("'settings' is not an object")) << error.CStr();
	EXPECT_FALSE(ReadToolMessageType("{\"id\":1}").has_value());
}

TEST(ToolProtocolTest, AReplyWithAnUnknownIdIsRefused)
{
	FString error;
	SToolReply reply;
	EXPECT_FALSE(ParseToolReply(WriteToolReply(MakeExported(8u)), 7u, reply, error));
	EXPECT_TRUE(error.Contains("request 8")) << error.CStr();
	EXPECT_TRUE(error.Contains("request 7")) << error.CStr();

	SToolReply failed;
	failed.Kind = EToolReplyKind::Failed;
	failed.Id = 6u;
	failed.Message = "late";
	EXPECT_FALSE(ParseToolReply(WriteToolReply(failed), 7u, reply, error)) << "a failed reply too";
	EXPECT_TRUE(ParseToolReply(WriteToolReply(MakeExported(7u)), 7u, reply, error)) << error.CStr();
}

TEST(ToolProtocolTest, AFileNameOutsideTheExportDirectoryIsRefused)
{
	for (const FStringView good : {
		FStringView("export.gltf"), FStringView("textures/a b.png"), FStringView("Текстура.png"),
		FStringView("a..b.png"), FStringView(".hidden"), FStringView("x/y/z.bin"), FStringView("CONSOLE.png"),
		FStringView("com.png"), FStringView("COM10.bin"), FStringView("nul_map.png"),
		FStringView("COM\xC2\xB4.png"), FStringView("LPT\xC2\xB9\xC2\xB9.bin"), FStringView("CONIN.png"),
		FStringView("CONOUT$x.png")
	})
	{
		EXPECT_TRUE(IsSafeToolFileName(good)) << good.GetData();
	}
	for (const FStringView bad : {
		FStringView(""), FStringView("/abs.png"), FStringView("C:/x.png"), FStringView("C:x.png"),
		FStringView("\\\\server\\x.png"), FStringView("a\\b.png"), FStringView(".."), FStringView("../x.bin"),
		FStringView("a/../b"), FStringView("a/.."), FStringView("./a"), FStringView("a//b"), FStringView("a/"),
		FStringView("file.png:stream"), FStringView("a\nb"), FStringView("a\tb"), FStringView("CON"),
		FStringView("nul.png"), FStringView("textures/Aux.tar.gz"), FStringView("COM1.bin"), FStringView("lpt9"),
		FStringView("prn .png"), FStringView("COM\xC2\xB9.png"), FStringView("lpt\xC2\xB2"),
		FStringView("LPT\xC2\xB3.bin"), FStringView("conin$"), FStringView("CONOUT$.txt")
	})
	{
		EXPECT_FALSE(IsSafeToolFileName(bad)) << bad.GetData();
	}

	FString error;
	SToolReply reply;
	const FString exported = WriteToolReply(MakeExported(7u));
	for (const FStringView files : {
		FStringView("[\"../x.bin\"]"), FStringView("[\"C:/x.bin\"]"), FStringView("[\"/x.bin\"]"),
		FStringView("[\"a\\\\b.bin\"]")
	})
	{
		EXPECT_FALSE(ParseToolReply(WithField(exported, "files", files), 7u, reply, error)) << files.GetData();
		EXPECT_TRUE(error.Contains("is not relative to the export directory")) << error.CStr();
	}

	SToolReply notWritten = MakeExported(7u);
	notWritten.PassThrough[0].File = "other.png";
	EXPECT_FALSE(ParseToolReply(WriteToolReply(notWritten), 7u, reply, error))
		<< "a pass-through file must be one of the files";
	EXPECT_TRUE(error.Contains("is not one of the files written")) << error.CStr();

	SToolReply upward = MakeExported(7u);
	upward.Files.push_back("../up.png");
	upward.PassThrough[0].File = "../up.png";
	EXPECT_FALSE(ParseToolReply(WriteToolReply(upward), 7u, reply, error));

	SToolReply relativeInput = MakeExported(7u);
	relativeInput.Inputs[0].AbsolutePath = "textures/lib.blend";
	EXPECT_FALSE(ParseToolReply(WriteToolReply(relativeInput), 7u, reply, error));
	EXPECT_TRUE(error.Contains("is not an absolute path")) << error.CStr();

	SToolReply relativeSource = MakeExported(7u);
	relativeSource.PassThrough[0].Source = "textures/a.png";
	EXPECT_FALSE(ParseToolReply(WriteToolReply(relativeSource), 7u, reply, error))
		<< "the script resolves Blender's '//' paths";
	EXPECT_TRUE(error.Contains("is not an absolute path")) << error.CStr();
}

TEST(ToolProtocolTest, TheLogBetweenTwoMarkersIsTheRequests)
{
	EXPECT_EQ(MakeToolLogMarker(7u), "[frt-export] end 7");

	std::vector<FString> pending = {
		"late line of request 6\r\n",
		"[frt-export] end 6\r\n",
		"Read blend: \"C:/Проєкт/main.blend\"\r\n",
		"[frt-export] end 70",            // another request's marker, not 7's
		"INFO Draco mesh compression is available\r",
		"[frt-export] end 7\n",
		"first line of request 8",
	};
	std::vector<FString> log;
	EXPECT_FALSE(TakeToolRequestLog(pending, 9u, log)) << "no marker of 9 yet";
	EXPECT_TRUE(log.empty());
	EXPECT_EQ(pending.size(), 7u) << "nothing moved";

	ASSERT_TRUE(TakeToolRequestLog(pending, 7u, log));
	ASSERT_EQ(log.size(), 1u) << "after the last earlier marker (70's), before 7's";
	EXPECT_EQ(log[0], "INFO Draco mesh compression is available\r");
	ASSERT_EQ(pending.size(), 1u) << "everything up to 7's marker left";
	EXPECT_EQ(pending[0], "first line of request 8");

	std::vector<FString> next = { "a", "b", "[frt-export] end 8" };
	std::vector<FString> log8;
	ASSERT_TRUE(TakeToolRequestLog(next, 8u, log8));
	EXPECT_EQ(log8, (std::vector<FString> { "a", "b" }));
	EXPECT_TRUE(next.empty());

	// Only the earlier markers cut: a log with none is whole.
	std::vector<FString> once = { "[frt-export] end 1", "x", "y", "[frt-export] end 2", "z" };
	std::vector<FString> log2;
	ASSERT_TRUE(TakeToolRequestLog(once, 2u, log2));
	EXPECT_EQ(log2, (std::vector<FString> { "x", "y" })) << "request 1's marker, then 2's lines";
	EXPECT_EQ(once, (std::vector<FString> { "z" }));
}


// Decision 23 [40]: what a Blender process starts as and is sent, as one text holding its BridgeVersion. A change of the
// command line, the environment rules or the export message changes this text: give BlenderTool.cpp's BridgeVersion a new
// GUID (FRT.bat assets newguid) in the same commit, and this text with it.
TEST(ToolProtocolTest, TheBlenderLaunchIsItsGoldenText)
{
	SToolLaunch launch;
	launch.Exe = FStringView("G:\\SteamLibrary\\steamapps\\common\\Blender\\blender.exe").ToPath();
	launch.Script = FStringView("P:\\Engine\\Tools\\Blender\\frt_export.py").ToPath();
	launch.PipeName = "\\\\.\\pipe\\frt-4242-blender-7";
	launch.ProcessDir = FStringView("P:\\DDC\\Tmp\\Tools\\4242-1dc3e1f2a3b4c5d\\p7").ToPath();
	constexpr FStringView Golden =
		"bridge version 74b1ba5671874d4caec4c416bbd0e4fb\n"
		"command line: G:\\SteamLibrary\\steamapps\\common\\Blender\\blender.exe --background --factory-startup --disable-autoexec --offline-mode "
		"--python-use-system-env --python-exit-code 1 --python P:\\Engine\\Tools\\Blender\\frt_export.py -- --pipe \\\\.\\pipe\\frt-4242-blender-7\n"
		"unset: BLENDER_* OCIO* PYTHON* TMPDIR\n"
		"set: PYTHONHASHSEED=0 PYTHONNOUSERSITE=1 BLENDER_USER_RESOURCES=P:\\DDC\\Tmp\\Tools\\4242-1dc3e1f2a3b4c5d\\p7\\user\n"
		"temporary directory: P:\\DDC\\Tmp\\Tools\\4242-1dc3e1f2a3b4c5d\\p7\\temp\n"
		"export: {\"type\":\"export\",\"id\":7,\"source\":\"P:\\\\DDC\\\\Tmp\\\\Tools\\\\4242-1dc3e1f2a3b4c5d\\\\Ship.blend\",\"out_dir\":"
		"\"P:\\\\DDC\\\\Tmp\\\\Tools\\\\4242-1dc3e1f2a3b4c5d\\\\p7\\\\export\\\\7\",\"settings\":{\"Scene\":\"Main\",\"Collection\":\"Hull\",\"ApplyModifiers\":"
		"\"true\",\"IncludeHidden\":\"false\"}}";
	EXPECT_EQ(DescribeBlenderLaunch(launch), Golden);
	EXPECT_TRUE(DescribeBlenderLaunch(launch).Contains(GetBlenderBridgeVersion().ToString().View()))
		<< "the text holds the GUID";
}

// Decisions 16 and 18: Blender's hello becomes the identity "<version> <build[:12]> io_scene_gltf2 <exporter>"; a hello whose
// build is not printable ASCII (a hash, or "unknown") is no Blender's: refused as a start failure with its reason, never cut
// inside a character. Seen failing: with the build checked only for emptiness, a build of eleven ASCII bytes and a
// two-byte character stopped the run on the string-boundary assert (Debug, Development).
TEST(ToolProtocolTest, BlendersHelloIsItsIdentityAndABuildThatIsNoHashIsRefused)
{
	const SToolBridgeDesc desc = MakeBlenderBridgeDesc();
	ASSERT_NE(desc.ReadHello, nullptr);
	SToolHello hello;
	hello.VersionString = "5.3.1";
	hello.BuildHash = "6dba84d904e6f00d";
	hello.ExporterVersion = "5.3.43";
	hello.Python = "3.13.13";
	hello.HashRandomization = 0;
	FString version;
	FString why;
	ASSERT_TRUE(desc.ReadHello(hello, version, why)) << why.CStr();
	EXPECT_EQ(version, "5.3.1 6dba84d904e6 io_scene_gltf2 5.3.43");
	hello.BuildHash = "unknown";
	ASSERT_TRUE(desc.ReadHello(hello, version, why)) << why.CStr();
	EXPECT_EQ(version, "5.3.1 unknown io_scene_gltf2 5.3.43");

	for (const FStringView build :
		{ FStringView("6dba84d904e\xD0\x96"), FStringView("6dba 84d904e6"), FStringView("") })
	{
		hello.BuildHash = FString(build);
		version.Clear();
		why.Clear();
		EXPECT_FALSE(desc.ReadHello(hello, version, why)) << build.ToStdString();
		EXPECT_TRUE(why.Contains("names no Blender version, build or glTF exporter")) << why.CStr();
		EXPECT_TRUE(version.IsEmpty());
	}
}
