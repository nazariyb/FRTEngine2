#pragma once

#include <nvrhi/nvrhi.h>

#include "Graphics/Render/RHI/RHICommon.h"


/**
 * The nvrhi port's interim switches and the barrier log (brief N2, N4, 4.4, 4.5; removed in W11 with the native barrier
 * path and the capture check, brief 4.13). The switches are environment variables, read once, at the first call of
 * GetPortSwitches. Each switch honoured logs "[rhi] warning: switch <NAME>=<value> active" then (N4), and a value that
 * cannot be honoured is ignored with a warning, so a gate that set it fails instead of passing on the default path:
 * - FRT_PORT_NATIVE_BARRIERS=1 keeps CBarrierBatch::Flush on the native path of before W3, one ResourceBarrier call
 *   on the D3D12 list; 0 asks for the default path, the replay into nvrhi's tracker (brief 2.6).
 * - FRT_PORT_LOG_BARRIERS=<frame> writes the barrier log of one frame (below).
 * - FRT_PORT_CAPTURE_CHECK=1 has CFrameCapture also record the native readback of before W4 beside each copy into a
 *   staging texture, and compare the two before it writes the file, which comes from the staging texture either way
 *   (Passes/FrameCapture.h). The native copy records no barrier, so the barrier log is the same with the check as
 *   without it. 0 keeps the check off, which is the default.
 */
namespace frt::graphics::rhi::port
{
struct SPortSwitches
{
	// FRT_PORT_NATIVE_BARRIERS=1.
	bool bNativeBarriers = false;
	// FRT_PORT_LOG_BARRIERS: the frame whose barriers are logged, counted as the frames the renderer records from 1
	// (the automation's frame N, as a scripted run records every frame: the frame CaptureFrame=N captures and
	// FRT_DUMP_FRAME=N dumps). 0: no barrier log.
	uint64 BarrierLogFrame = 0u;
	// FRT_PORT_CAPTURE_CHECK=1.
	bool bCaptureCheck = false;
};

const SPortSwitches& GetPortSwitches ();

/**
 * The barrier log (FRT_PORT_LOG_BARRIERS=<frame>). On that frame, from BeginBarrierLogFrame to EndBarrierLogFrame, it
 * gathers two kinds of lines, in the order they happen, and EndBarrierLogFrame writes them to
 * <log directory>/Barriers-<frame>.log (UTF-8, LF), replacing the file, then logs the info line
 * "[rhi] barrier log: frame <frame>, <mode>, <R> requests, <E> emitted barriers in <C> calls: <absolute path>".
 * - "request\t<resource>\t<before>\t<after>": a request CBarrierBatch records (a transition, or a UAV barrier as
 *   it is recorded), the states the engine's nvrhi::ResourceStates as 0x%08X, in the order recorded.
 * - "emit\t<call>\t<type>\t<resource>\t<before>\t<after>[\t<subresource>]": a barrier as it reaches
 *   ResourceBarrier, in the order committed. <call> counts the frame's calls from 0; <type> is transition, uav or
 *   aliasing; <before> and <after> are a transition's D3D12_RESOURCE_STATES as 0x%08X and "-" for the other types;
 *   a transition of one subresource (not D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) carries its index, in decimal, as
 *   a seventh field. An aliasing barrier is named after the resource it makes active (pResourceAfter).
 * <resource> is the D3D12 object's debug name, the engine's name, which nvrhi's debugName sets on it (W0c's UTF-8
 * patch), read back from the object (WKPDID_D3DDebugObjectNameW) for both kinds of lines: "<unnamed>" for an object
 * without one and "<null>" for no object (a UAV barrier over every UAV access), both defects to fix. A tab or a line
 * break in a name becomes a space.
 * The log directory: <FRT_USER_DATA_DIR>/Logs when FRT_USER_DATA_DIR is set (a gate gives every process its own),
 * else <local>/Logs (paths::GetLocalDir: the project's Local, a package's user-data directory). The engine writes no
 * log file of its own: its log goes to stderr and the debugger (Log/Log.h), which a gate's runner saves.
 * <mode> is replay on the default path and native with FRT_PORT_NATIVE_BARRIERS=1. In replay mode the emitted
 * barriers are what nvrhi's commit passes to ResourceBarrier, as W0c's barrier observer reports them (the backend sets
 * it on nvrhi's device only for this switch, in replay mode), and <C> counts the observer's calls: every nvrhi commit
 * of the frame, inside CBarrierBatch::Flush, where a flush may take more than one. In native mode they are what
 * CBarrierBatch::Flush passes to ResourceBarrier, one call per flush, and <C> counts those calls. Either way the native
 * barriers the ray counters record (until W9) are not logged; the frame capture's transitions are batch requests, logged
 * as every other.
 */
void BeginBarrierLogFrame (uint64 Frame);
// After the frame's last flush, once the command list is closed.
void EndBarrierLogFrame ();
// Whether the log frame is being recorded: CBarrierBatch asks before it logs.
bool IsBarrierLogRecording ();
void LogBarrierRequest (ID3D12Resource* Resource, nvrhi::ResourceStates Before, nvrhi::ResourceStates After);
// One ResourceBarrier call's array, as one call: CBarrierBatch::Flush's in native mode, the barrier observer's in
// replay mode. Ignored outside the log frame.
void LogEmittedBarriers (const D3D12_RESOURCE_BARRIER* Barriers, uint32 Count);
}
