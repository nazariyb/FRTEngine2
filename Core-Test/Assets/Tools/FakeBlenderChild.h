#pragma once

#include <chrono>
#include <filesystem>
#include <optional>
#include <utility>
#include <vector>

#include "BuildConfig.h"
#include "CoreTypes.h"
#include "Assets/Tools/ExternalTools.h"
#include "Containers/String.h"


/**
 * The out-of-process fake Blender (M9c decision 54, "Fixtures"; T): Core-Test started as
 * "Core-Test --frt-test-child=fake-blender --control <folder> <Blender's command line>" speaks decision 20's protocol on the
 * pipe Blender's command line names (-- --pipe <name>), as frt_export.py does: it connects, says hello, serves export
 * requests one at a time (writing export.gltf, export.bin and tex.png into out_dir, its log lines and the marker on both
 * streams) and ends on EOF. The real bridge runs it: CExternalTools' Blender is pointed at it through
 * SetLocatorRootsForTest's ExeOverride and PrependArguments (MakeRoots), so the code under test is the real one.
 *
 * Its control folder is where the test says how it behaves and reads what it did. behaviour.txt holds "key=value" lines,
 * read at each start and each request (Set writes them; a list is comma-separated numbers or "all"):
 * - exit-before-connect=<starts>: exits (3) before it opens the pipe; exit-before-hello=<starts>: opens it, then exits (4);
 *   connect-delay-ms=<n>: waits that long before it opens the pipe; hello-delay-ms=<n>: that long after it connected (its
 *   connected-<pid> record), before its hello;
 * - version=<version_string> (default 4.5.3), version-<start>=<one start's>; missing=<exporter arguments>;
 *   hash-randomization=<n> (default: 0 when PYTHONHASHSEED is 0, else 1);
 * - crash-exports=<exports> (an access violation), hang-exports=<exports> (sleeps until killed), fail-exports=<exports>
 *   (a failed reply), wrong-id-exports=<exports> (a reply naming another request: a protocol error);
 * - hold-exports=<exports> (after it arrived - exporting-<id>, its span's start - it writes held-<export> with its pid and
 *   waits until the test lets it through: release-<export> or release-all; log decision 22's events instead of delays;
 *   a hold never outlasts CFakeBlender::HoldBoundMs, then it writes hold-timeout-<export> and goes on, so a case whose
 *   code never lets it go fails on its assertions instead of holding its request for the bridge's ToolTimeoutSec),
 * - exit-after-exports=<exports> (writes exit-after-<pid> before its reply, then exits 0 right after the reply and its
 *   markers: a process that ends once it served a request, before the next one is written to it),
 * - late-log-exports=<exports> (writes the reply first, then 300 ms later a last line on each stream and the markers),
 *   ignore-eof=1 (sleeps after EOF until killed), keep-open=1 (holds out_dir/held.bin open without delete sharing until it
 *   exits), temp-write=1 (writes into its TEMP during each export), nondeterministic=1 (the export's index in its bytes);
 * - inputs=<absolute path>|... (reported inputs, statted as os.stat), passthrough=tex.png|<absolute source>.
 * A request's delay_ms and crash (dev builds) are honoured: the delay before the files are written, the crash at once.
 * What it did: start-<n> (claimed in start order, holding its pid), launch-<n>.txt (its arguments, one per line, then
 * "env <NAME>=<value>" for the variables the bridge sets and "inherited <NAME>" for PYTHONPATH, BLENDER_SYSTEM_SCRIPTS,
 * BLENDER_OCIO, OCIO, OCIO_ACTIVE_DISPLAYS, TMPDIR or
 * BLENDER_USER_CONFIG when it has them, which a test sets in its own environment and the bridge must remove), connected-<pid>, export-<n> (claimed per request across processes), exporting-<id> (a request
 * arrived; its pid), eof-<pid> (it read the end of its pipe), span-<id>.txt ("<pid> <start> <end>", QueryPerformanceCounter ticks around the export) and
 * temp-<id>.txt (its TEMP, and whether that folder existed when the request came).
 */
namespace frt::test
{
inline constexpr FStringLiteral FakeBlenderMode = "fake-blender";


// One export of the fake, as span-<id>.txt says.
struct SFakeBlenderSpan
{
	uint64 Id = 0u;
	uint32 ProcessId = 0u;
	int64 Start = 0;
	int64 End = 0;
};


class CFakeBlender
{
public:
	// Control is made (and emptied) here.
	explicit CFakeBlender (std::filesystem::path Control);

	[[nodiscard]] const std::filesystem::path& GetControl () const noexcept { return Control; }
	// Core-Test.exe's child-mode switch and this control folder: what comes before Blender's own arguments.
	[[nodiscard]] std::vector<FString> GetPrependArguments () const;
#if FRT_WITH_DEV_TOOLS
	// The locator's seam that makes Blender this fake: no Program Files or Steam roots, Core-Test.exe as the executable with
	// FileVersion as its file version.
	[[nodiscard]] assets::SToolLocatorRoots MakeRoots (platform::SFileVersion FileVersion = { 4u, 5u, 0u, 0u }) const;
#endif

	// behaviour.txt: Key's value (empty removes it).
	void Set (FStringView Key, FStringView Value);

	[[nodiscard]] uint32 GetStarts () const;
	[[nodiscard]] uint32 GetExports () const;
	// hold-exports' bound, as the in-process fake's latch (CFakeExternalTool::HoldBoundMs).
	static constexpr uint32 HoldBoundMs = 60000u;
	// hold-exports: lets the held export Export through, or every held one (and every later one) for good.
	void Release (uint32 Export) const;
	void ReleaseAll () const;
	// The exports that reached their hold (the held-<export> records, which stay after a release), (export, pid) by export;
	// and the wait until Count of them did.
	[[nodiscard]] std::vector<std::pair<uint32, uint32>> GetHeld () const;
	[[nodiscard]] bool WaitHeld (uint32 Count, std::chrono::milliseconds Timeout = std::chrono::seconds(60)) const;
	// The arguments and environment start Start (1-based) recorded.
	[[nodiscard]] std::optional<FString> ReadLaunch (uint32 Start) const;
	// Waits until request Id has arrived at a fake (exporting-<id>); its pid, or nullopt after Timeout.
	[[nodiscard]] std::optional<uint32> WaitExporting (
		uint64 Id,
		std::chrono::milliseconds Timeout = std::chrono::seconds(60)) const;
	// The first request that arrived after the ones already seen (the lowest id with exporting-<id>), waiting up to Timeout.
	[[nodiscard]] std::optional<uint64> WaitAnyExporting (
		std::chrono::milliseconds Timeout = std::chrono::seconds(60)) const;
	[[nodiscard]] bool WaitConnected (
		uint32 ProcessId,
		std::chrono::milliseconds Timeout = std::chrono::seconds(60)) const;
	// Waits until process ProcessId read the end of its pipe (eof-<pid>).
	[[nodiscard]] bool WaitEof (uint32 ProcessId, std::chrono::milliseconds Timeout = std::chrono::seconds(60)) const;
	[[nodiscard]] std::vector<SFakeBlenderSpan> GetSpans () const;
	// The most exports any moment had in flight at once, from the spans.
	[[nodiscard]] uint32 GetPeakConcurrency () const;
	[[nodiscard]] std::optional<FString> ReadTempRecord (uint64 Id) const;

private:
	std::filesystem::path Control;
};


/**
 * Lets Fake's held exports go when it leaves scope: those of Exports (Release), or every one for good when Exports is empty
 * (ReleaseAll; a case that holds exports again later names its own). A case that holds exports declares one after its
 * request threads (and after a worker pool its tasks run on), so a fatal assertion that returns before the case's own
 * release lets the held requests go before those threads are joined or that pool drained: the case fails at once, instead
 * of waiting out the hold's bound (CFakeBlender::HoldBoundMs).
 */
struct SReleaseOnExit
{
	const CFakeBlender& Fake;
	std::vector<uint32> Exports;

	~SReleaseOnExit ()
	{
		if (Exports.empty())
		{
			Fake.ReleaseAll();
		}
		for (const uint32 exportIndex : Exports)
		{
			Fake.Release(exportIndex);
		}
	}
};
}
