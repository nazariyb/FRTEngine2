#pragma once

#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Tools/ExternalTool.h"
#include "Containers/String.h"


namespace frt::platform
{
class IToolPipe;
}


/**
 * The external-tool pipe protocol (design §7.12 "The external-tool bridge"; M9c decision 20): what the bridge
 * (CToolBridge, Assets/Tools/ToolBridge.h) and a tool's script (Tools/Blender/frt_export.py) say to each other over the
 * duplex byte pipe the host creates (platform::CreateToolPipe). Tool-independent: a later tool speaks the same protocol.
 *
 * - Frames: a little-endian uint32 length, then that many bytes of UTF-8 JSON, one object per frame. A length over
 *   ToolFrameMaxBytes (64 MiB) is a protocol error, refused before its payload is read; so is an empty frame.
 * - The JSON is written with CJsonObject and read with reflect::ParseJson (Text/JsonWriter.h, Reflect/DataTreeJson.h: the
 *   one writer and its one reader). Every message is an object whose "type" names it; fields a reader does not know are
 *   ignored, a missing or mistyped field it needs is a protocol error.
 * - The four messages:
 *   - hello, tool -> host, first, once per process: version_string, build_hash, exporter_version, python,
 *     hash_randomization (sys.flags.hash_randomization: 0 with PYTHONHASHSEED=0), missing_arguments (the exporter
 *     arguments the script needs that this exporter lacks: a start failure when not empty, decision 18).
 *   - export, host -> tool: id (the request's serial, never reused in a bridge), source (absolute), out_dir (absolute,
 *     created fresh by the host), settings (the importer's tool settings by name, as text), and in dev builds only
 *     delay_ms and crash (decision 18's tests: the host sends them only under FRT_WITH_DEV_TOOLS).
 *   - exported, tool -> host: id; files (written below out_dir, relative and '/'-separated); inputs (path, exists, size,
 *     mtime_ns, ino: os.stat's st_size, st_mtime_ns and the low 64 bits of st_ino, taken before the tool read the file);
 *     passthrough (file, source: a written image that is a byte-equal copy of source); warnings.
 *   - failed, tool -> host: id, message.
 * - A reply names the request it answers; one with another id, a file name that IsSafeToolFileName refuses (absolute, a
 *   drive, a colon, a backslash, an empty, "." or ".." segment, a device name), an input or pass-through source that is
 *   not absolute, or a pass-through file that is not among the files, is a protocol error (the bridge then ends the
 *   process).
 * - Log attribution: before each reply the script flushes both streams and writes MakeToolLogMarker(id) to each, so the
 *   lines of each stream between the previous marker and this one are the request's (TakeToolRequestLog).
 *
 * Pure functions but ReadToolFrame and WriteToolFrame, which move bytes through an IToolPipe; any thread.
 */
namespace frt::assets
{
// The largest frame payload either side accepts (decision 20).
inline constexpr uint32 ToolFrameMaxBytes = 64u * 1024u * 1024u;

// The four messages' "type" values.
inline constexpr FStringLiteral ToolHelloType = "hello";
inline constexpr FStringLiteral ToolExportType = "export";
inline constexpr FStringLiteral ToolExportedType = "exported";
inline constexpr FStringLiteral ToolFailedType = "failed";

// The log marker line's text before the request id: "[frt-export] end <id>".
inline constexpr FStringLiteral ToolLogMarkerPrefix = "[frt-export] end ";


// hello: what the process says of itself, first. HashRandomization is -1 until read.
struct SToolHello
{
	FString VersionString;                   // bpy.app.version_string: "5.3.1"
	FString BuildHash;                       // bpy.app.build_hash as text: "6dba84d904e6"
	FString ExporterVersion;                 // the exporter's own version: "5.3.43"
	FString Python;                          // the embedded Python's version: "3.13.13"
	int64 HashRandomization = -1;            // sys.flags.hash_randomization: 0 when PYTHONHASHSEED pins it
	std::vector<FString> MissingArguments;   // exporter arguments the script needs that this exporter lacks

	[[nodiscard]] bool operator== (const SToolHello&) const = default;
};


// export: one request. DelayMs and bCrash are written only when set (the host sets them only in dev builds).
struct SToolExportMessage
{
	uint64 Id = 0u;
	FString Source;                                      // absolute
	FString OutDir;                                      // absolute; the request's own export directory
	std::vector<std::pair<FString, FString>> Settings;   // the tool settings by name, as text, in this order
	uint32 DelayMs = 0u;
	bool bCrash = false;

	[[nodiscard]] bool operator== (const SToolExportMessage&) const = default;
};


// exported or failed: a reply. Files are names only (the bridge reads their bytes from the export directory); Inputs and
// PassThrough leave MountPath empty (RunTool fills it); Message is a failed reply's text.
enum class EToolReplyKind : uint8
{
	Exported,
	Failed,
};


struct SToolReply
{
	EToolReplyKind Kind = EToolReplyKind::Failed;
	uint64 Id = 0u;
	std::vector<FString> Files;
	std::vector<SToolInput> Inputs;
	std::vector<SToolPassThrough> PassThrough;
	std::vector<FString> Warnings;
	FString Message;
};


// How a frame read ended: Ok; the pipe's own endings (platform::EPipeRead); TooLarge: the length is over the cap or zero,
// a protocol error (nothing of the payload was read).
enum class EToolFrameRead : uint8
{
	Ok,
	Timeout,
	Closed,
	Error,
	TooLarge,
};

// ---- Framing ----

// Json's frame: its length (uint32, little-endian), then its bytes. Empty when Json is empty or over the cap.
[[nodiscard]] FRT_CORE_API std::vector<uint8> EncodeToolFrame (FStringView Json);
// Writes Json's frame; false when it is empty or over the cap, or the pipe failed (the other end closed).
FRT_CORE_API bool WriteToolFrame (platform::IToolPipe& Pipe, FStringView Json);
/**
 * Reads one frame into OutJson, waiting up to TimeoutMs for all of it (one deadline for the length and the payload).
 * Timeout, Closed and Error are the pipe's (a frame cut short by EOF is Closed); TooLarge refuses a length over
 * ToolFrameMaxBytes or of zero before reading its payload, so a hostile length never allocates.
 */
[[nodiscard]] FRT_CORE_API EToolFrameRead ReadToolFrame (platform::IToolPipe& Pipe, uint32 TimeoutMs, FString& OutJson);

// ---- The messages ----

// Each message's JSON (one object, no line break). Writers for both sides: the bridge writes export, the fake Blender
// child (Core-Test) writes hello, exported and failed, as frt_export.py does.
[[nodiscard]] FRT_CORE_API FString WriteToolHello (const SToolHello& Hello);
[[nodiscard]] FRT_CORE_API FString WriteToolExport (const SToolExportMessage& Export);
[[nodiscard]] FRT_CORE_API FString WriteToolReply (const SToolReply& Reply);

// The message's "type", or nullopt when Json is not a JSON object with a string "type" (OutError says why).
[[nodiscard]] FRT_CORE_API std::optional<FString> ReadToolMessageType (FStringView Json, FString* OutError = nullptr);
// Each message's parse; false, with OutError saying why, for anything else - a protocol error.
[[nodiscard]] FRT_CORE_API bool ParseToolHello (FStringView Json, SToolHello& Out, FString& OutError);
[[nodiscard]] FRT_CORE_API bool ParseToolExport (FStringView Json, SToolExportMessage& Out, FString& OutError);
// A reply to the request ExpectedId: exported or failed, with every name check above; another id is a protocol error.
[[nodiscard]] FRT_CORE_API bool ParseToolReply (
	FStringView Json,
	uint64 ExpectedId,
	SToolReply& Out,
	FString& OutError);

/**
 * Whether Name may name a file a tool wrote below its export directory: relative, '/'-separated segments, none empty,
 * "." or "..", none a Windows device name (CON, PRN, AUX, NUL, COM0-9, LPT0-9, COM and LPT with a superscript 1-3, CONIN$,
 * CONOUT$, with any extension), and no drive, colon (an NTFS stream), backslash or control character anywhere. So a reply
 * can never make the bridge read outside the request's export directory, or open a device (decision 20).
 */
[[nodiscard]] FRT_CORE_API bool IsSafeToolFileName (FStringView Name) noexcept;

// ---- Log attribution ----

// The marker line the script writes to both streams before replying to request Id: "[frt-export] end <Id>".
[[nodiscard]] FRT_CORE_API FString MakeToolLogMarker (uint64 Id);
/**
 * Request Id's lines of one stream: when Pending (the stream's lines in arrival order, as the bridge drained them) holds
 * Id's marker, Out gets the lines after the last earlier marker of any request and before Id's (trailing CR and LF
 * ignored when matching), every line up to and including Id's marker leaves Pending (an earlier request's late lines are
 * dropped), and the answer is true. Without Id's marker nothing moves and the answer is false.
 */
FRT_CORE_API bool TakeToolRequestLog (std::vector<FString>& Pending, uint64 Id, std::vector<FString>& Out);
}
