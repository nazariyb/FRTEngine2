#pragma once

#include <utility>
#include <vector>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"


/**
 * External tools (design §7.12 "The external-tool bridge"; M9c decision 13): the types a tool, the build service's
 * IBuildContext::RunTool and the tool registry (Assets/Tools/ExternalTools.h) pass. A tool is host code, outside every
 * builder row and the pipeline lint (§7.3): it runs a program the machine has (Blender) as a persistent process and moves
 * bytes; what shapes an output is the tool's script, hashed into the key (SToolIdentity::ScriptHash), and the importer's
 * Translate. Tools come from one code list in ExternalTools.cpp (invariant 11): v1 has Blender alone.
 *
 * None of these types is module ABI (decision 50): a game module's IBuildContext::RunTool is answered Missing with BUILD001,
 * so their layouts are not pinned, and a field added later is no ABI event.
 */
namespace frt::assets
{
/**
 * Which tool answered (decision 16): the identity of an executable as it reports itself. Version is the tool's own
 * string, "<bpy.app.version_string> <bpy.app.build_hash[:12]> io_scene_gltf2 <exporter version>" for Blender ("5.3.1
 * 6dba84d904e6 io_scene_gltf2 5.3.43"); the executable's file version only orders candidates and is never an identity.
 * Empty while only the identity cache's warm start or nothing is known of it. ScriptHash is the BLAKE3-160 of the export
 * script's bytes, taken right before each process starts (when the tool reads it). BridgeVersion is the tool's constant
 * (decision 23), filled by its Locate: it stands in a step's key for the command line, the environment rules and the
 * protocol fields the bridge sends. Exe, Version, ScriptHash and BridgeVersion all equal: the same identity.
 */
struct SToolIdentity
{
	FString Exe;                       // where it was found, absolute: shown to the user, never in a key
	FString Version;                   // the tool's own version string; empty until a process has said it
	hash::SContentHash ScriptHash;     // BLAKE3-160 of the export script the process read
	SGuid BridgeVersion;               // the tool's bridge constant (decision 23)

	[[nodiscard]] bool operator== (const SToolIdentity&) const = default;
};

// One tool of the code list (ExternalTools.cpp; invariant 11). Name and ExeSetting are stable: keys, diagnostics and the
// [Tools] section name them.
struct SExternalToolInfo
{
	FStringLiteral Name;                      // "Blender": stable, in keys and diagnostics
	FStringLiteral ExeSetting;                // "BlenderExe": the [Tools] key that names the executable (Local/UserSettings.ini)
	bool bDeterministic = true;               // false: its outputs stay in the local store (§7.7); so does a version in ToolVerdicts.txt
};

// A file the tool wrote for a request: Name is relative to the request's export directory and '/'-separated - never
// absolute, never with a drive or a ".." segment (the bridge refuses a reply that names one: decision 20).
struct SToolFile
{
	FString Name;
	std::vector<uint8> Bytes;
};

/**
 * One request (decision 13). Source is the source file's absolute path, which RunTool fills; Settings are the importer's
 * tool settings by name, as rule-file text (the export script maps them to the exporter's arguments). There is no mount
 * table: the script never maps paths, RunTool maps every reported path once, in C++ (decisions 21, 22). bFreshProcess asks
 * for a process that served no request before (the determinism check's second build, decision 24); bWarmUpIfFresh, for its
 * first build, that the export follows another one of its process: when the process that takes the request (picked or
 * started) has served none, it exports the same source once first, that export's answer is dropped, and the request is
 * sent again on the same process, whose answer is the result (its Log says so). DebugDelayMs and
 * bDebugCrash are honoured in dev builds only, and set only by Core-Test and the dev editor's smoke (decision 18's tests):
 * the tool waits that long before it exports, or ends its process in the middle of the request.
 */
struct SToolRequest
{
	FStringLiteral Tool;                                    // the code list's name ("Blender")
	FString Source;                                         // absolute; RunTool fills it
	std::vector<std::pair<FString, FString>> Settings;      // the tool settings by name, as text
	bool bFreshProcess = false;
	bool bWarmUpIfFresh = false;   // M9c decision 24: when the process that takes this request has served none, it exports the same source once first and discards that export (Log says so)
	uint32 DebugDelayMs = 0u;
	bool bDebugCrash = false;
};

/**
 * A file the tool reports it read for the request (decision 21: linked libraries, images whose pixels entered the export,
 * fonts, sounds, volumes, caches and bakes; a missing one too). Size, LastWriteTimeNs and FileIndex are the stat the tool
 * took before it read the file (Python's os.stat: st_size, st_mtime_ns - nanoseconds since 1970-01-01 UTC - and st_ino,
 * which on NTFS is the low 64 bits of the file id), all 0 for a file that does not exist. RunTool fills MountPath (empty
 * for a file outside every mount: IMP012, decision 32).
 */
struct SToolInput
{
	FString AbsolutePath;
	bool bExists = false;
	uint64 Size = 0u;
	int64 LastWriteTimeNs = 0;
	uint64 FileIndex = 0u;
	FString MountPath;
};

/**
 * A written image that is a byte-equal copy of an existing, unpacked file the source uses (decision 21): File names it among
 * SToolResult::Files, Source is the file it copies (absolute), and RunTool fills MountPath. The translation reads such an
 * image by path (a Build:Path input, as a glTF's slot texture), never through the copy (decision 26).
 */
struct SToolPassThrough
{
	FString File;
	FString Source;
	FString MountPath;
};

/**
 * What a request produced (decision 13). Identity is the identity of the process that served it - its hello, plus the
 * script hash the bridge computed before that process started - which RunTool compares with the identity the step's key
 * holds (decision 16). Log is the tool's output for the request (between its markers), and Warnings the tool's own
 * warnings, which become warning diagnostics of the step. bCrashed: the request ended two processes (decision 18), and Log
 * holds both processes' last output lines.
 */
struct SToolResult
{
	std::vector<SToolFile> Files;
	std::vector<SToolInput> Inputs;
	std::vector<SToolPassThrough> PassThrough;
	std::vector<FString> Warnings;
	SToolIdentity Identity;
	FString Log;
	bool bCrashed = false;
};

/**
 * One external tool (§7.12; decisions 13, 14 and 18). Dev hosts only; host code, outside the pipeline lint (§7.3).
 * - Locate: where the tool is and what is known of its identity, without starting it - it only stats and reads small files
 *   (the setting, the candidates' version resources, libraryfolders.vdf, the identity cache, the export script), so it runs
 *   on whichever thread first asks for the tool's status (decision 14). False means unavailable, with OutReason saying why
 *   in the IMP010 text's words ("Blender not found at <path> ([Tools] BlenderExe)", "Blender 4.1 is older than 4.2"); an
 *   empty reason is the plain "not found" (DescribeToolUnavailable writes it). Out.ScriptHash is the export script's hash
 *   whatever the answer: the script is the engine's file, and the label index's key needs it without the tool.
 * - EnsureIdentity: on a worker, the identity of a process of the tool, starting one for its hello only when none runs
 *   (decision 16: a cold identity cache); false, with the reason, when it cannot start (decision 18's start failure).
 * - Run: on a worker, one request per process at a time; Ok with Out filled, else Failed (with Out's Log and bCrashed saying
 *   why), or Cancelled after Abort.
 * - Abort: decision 18's hard cancel - every process serving a request is killed, with no retry, and every blocked Run
 *   returns Cancelled at once. Any thread.
 * - Shutdown: every process stops; the next request starts one again. Owner thread.
 */
class IExternalTool
{
public:
	virtual ~IExternalTool () = default;
	[[nodiscard]] virtual const SExternalToolInfo& GetInfo () const = 0;
	virtual bool Locate (SToolIdentity& Out, FString& OutReason) = 0;                   // any thread; false = unavailable
	virtual bool EnsureIdentity (SToolIdentity& Out, FString& OutReason) = 0;           // worker; may start a process
	virtual EBuildResult Run (const SToolRequest& Request, SToolResult& Out) = 0;       // worker; one request per process at a time
	virtual void Abort () = 0;
	virtual void Shutdown () = 0;
};
}
