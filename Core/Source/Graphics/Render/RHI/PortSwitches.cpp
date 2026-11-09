#include "Graphics/Render/RHI/PortSwitches.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <optional>
#include <system_error>

#include "EnginePaths.h"
#include "Containers/String.h"
#include "Containers/WideString.h"
#include "Log/Log.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"


namespace frt::graphics::rhi::port
{
namespace
{
// The private data ID3D12Object::SetName writes: WKPDID_D3DDebugObjectNameW of d3dcommon.h, which only dxguid.lib
// defines.
constexpr GUID kDebugObjectNameW = { 0x4cca5fd8, 0x921f, 0x42c8, { 0x85, 0x66, 0x70, 0xca, 0xf2, 0xa9, 0xb7, 0x41 } };

SPortSwitches ReadPortSwitches ()
{
	SPortSwitches switches;
	if (const std::optional<FString> value = platform::GetEnvironmentValue("FRT_PORT_NATIVE_BARRIERS"); value && !value->IsEmpty())
	{
		const std::optional<uint32> number = value->TrimStartAndEnd().TryParse<uint32>();
		if (number && *number <= 1u)
		{
			switches.bNativeBarriers = *number == 1u;
			log::Warning("rhi", "warning: switch FRT_PORT_NATIVE_BARRIERS={} active", *value);
		}
		else
		{
			log::Warning("rhi", "warning: FRT_PORT_NATIVE_BARRIERS={} is not 0 or 1: it is ignored", *value);
		}
	}
	if (const std::optional<FString> value = platform::GetEnvironmentValue("FRT_PORT_LOG_BARRIERS"); value && !value->IsEmpty())
	{
		const std::optional<uint64> frame = value->TrimStartAndEnd().TryParse<uint64>();
		if (frame && *frame > 0u)
		{
			switches.BarrierLogFrame = *frame;
			log::Warning("rhi", "warning: switch FRT_PORT_LOG_BARRIERS={} active", *value);
		}
		else
		{
			log::Warning("rhi", "warning: FRT_PORT_LOG_BARRIERS={} is not a frame number from 1: no barrier log", *value);
		}
	}
	// A trimmed 1 or 0 and nothing else, as PortGate reads the switch: a value it calls neither, such as +1 or 01, is
	// ignored here too, so the engine checks exactly when the gate holds a run to the check's lines.
	if (const std::optional<FString> value = platform::GetEnvironmentValue("FRT_PORT_CAPTURE_CHECK"); value && !value->IsEmpty())
	{
		const FStringView trimmed = value->TrimStartAndEnd();
		if (trimmed == "1" || trimmed == "0")
		{
			switches.bCaptureCheck = trimmed == "1";
			log::Warning("rhi", "warning: switch FRT_PORT_CAPTURE_CHECK={} active", *value);
		}
		else
		{
			log::Warning("rhi", "warning: FRT_PORT_CAPTURE_CHECK={} is not 0 or 1: it is ignored", *value);
		}
	}
	return switches;
}

// The log frame's lines as they are gathered. The renderer records on one thread, but a mutex keeps the lines whole
// whatever thread logs.
struct SBarrierLog
{
	std::atomic<bool> bRecording = false;
	std::mutex Mutex;
	uint64 Frame = 0u;
	FString Text;
	uint32 Requests = 0u;
	uint32 Emitted = 0u;
	uint32 Calls = 0u;
};

SBarrierLog& GetBarrierLog ()
{
	static SBarrierLog barrierLog;
	return barrierLog;
}

// The D3D12 object's debug name as UTF-8: what SetName gave it, which for an engine resource is nvrhi's debugName
// (W0c's UTF-8 patch widens it with MultiByteToWideChar(CP_UTF8)).
FString GetDebugName (ID3D12Object* Object)
{
	if (!Object)
	{
		return FString("<null>");
	}
	// UTF-16 code units, the terminating zero SetName stores with the name included.
	constexpr UINT kUnitBytes = 2u;
	UINT bytes = 0u;
	if (FAILED(Object->GetPrivateData(kDebugObjectNameW, &bytes, nullptr)) || bytes < kUnitBytes)
	{
		return FString("<unnamed>");
	}
	// The call fills a UTF-16 buffer of that many units: an FWideString, the engine's UTF-16 temporary for D3D12 calls
	// (Containers/WideString.h), made that long from as many ASCII placeholders.
	FString placeholders;
	placeholders.Resize(bytes / kUnitBytes, ' ');
	FWideString name(placeholders);
	bytes = name.Len() * kUnitBytes;
	if (FAILED(Object->GetPrivateData(kDebugObjectNameW, &bytes, name.GetData())))
	{
		return FString("<unnamed>");
	}
	uint32 length = (std::min)(bytes / kUnitBytes, name.Len());
	while (length > 0u && name.CStr()[length - 1u] == 0)
	{
		--length;
	}
	if (length == 0u)
	{
		return FString("<unnamed>");
	}
	FString result = FString::FromWide(name.CStr(), length);
	// One field of a line of tab-separated fields: these bytes never occur inside a UTF-8 sequence.
	for (uint32 i = 0; i < result.Len(); ++i)
	{
		if (result[i] == '\t' || result[i] == '\r' || result[i] == '\n')
		{
			result[i] = ' ';
		}
	}
	return result;
}

std::filesystem::path GetLogDirectory ()
{
	std::filesystem::path root = platform::GetEnvironmentPath("FRT_USER_DATA_DIR");
	if (root.empty())
	{
		root = paths::GetLocalDir();
	}
	return root / "Logs";
}
}


const SPortSwitches& GetPortSwitches ()
{
	static const SPortSwitches switches = ReadPortSwitches();
	return switches;
}

void BeginBarrierLogFrame (uint64 Frame)
{
	const uint64 logFrame = GetPortSwitches().BarrierLogFrame;
	if (logFrame == 0u || Frame != logFrame)
	{
		return;
	}
	SBarrierLog& barrierLog = GetBarrierLog();
	std::lock_guard lock(barrierLog.Mutex);
	barrierLog.Frame = Frame;
	barrierLog.Text.Clear();
	barrierLog.Requests = 0u;
	barrierLog.Emitted = 0u;
	barrierLog.Calls = 0u;
	barrierLog.bRecording.store(true, std::memory_order_relaxed);
}

void EndBarrierLogFrame ()
{
	SBarrierLog& barrierLog = GetBarrierLog();
	if (!barrierLog.bRecording.load(std::memory_order_relaxed))
	{
		return;
	}
	FString text;
	uint64 frame = 0u;
	uint32 requests = 0u;
	uint32 emitted = 0u;
	uint32 calls = 0u;
	{
		std::lock_guard lock(barrierLog.Mutex);
		barrierLog.bRecording.store(false, std::memory_order_relaxed);
		text = std::move(barrierLog.Text);
		barrierLog.Text = FString();
		frame = barrierLog.Frame;
		requests = barrierLog.Requests;
		emitted = barrierLog.Emitted;
		calls = barrierLog.Calls;
	}

	std::filesystem::path path = GetLogDirectory() / FString::Format("Barriers-{}.log", frame).ToPath();
	std::error_code error;
	if (std::filesystem::path absolute = std::filesystem::absolute(path, error); !error)
	{
		path = std::move(absolute);
	}
	// Whole or not at all: a reader never sees a part of the frame's lines.
	FString reason;
	if (!platform::WriteFileAtomic(path, text, true, &reason))
	{
		log::Error("rhi", "error: the barrier log of frame {} could not be written to {}: {}", frame, FString::FromPath(path), reason);
		return;
	}
	// Which path emitted the frame's barriers: the replay into nvrhi's tracker, the default, or the native one.
	const char* const mode = GetPortSwitches().bNativeBarriers ? "native" : "replay";
	log::Info("rhi", "barrier log: frame {}, {}, {} requests, {} emitted barriers in {} calls: {}", frame, mode, requests, emitted,
		calls, FString::FromPath(path));
}

bool IsBarrierLogRecording ()
{
	return GetBarrierLog().bRecording.load(std::memory_order_relaxed);
}

void LogBarrierRequest (ID3D12Resource* Resource, nvrhi::ResourceStates Before, nvrhi::ResourceStates After)
{
	SBarrierLog& barrierLog = GetBarrierLog();
	const FString name = GetDebugName(Resource);
	std::lock_guard lock(barrierLog.Mutex);
	if (!barrierLog.bRecording.load(std::memory_order_relaxed))
	{
		return;
	}
	barrierLog.Text << "request\t";
	barrierLog.Text += name;
	barrierLog.Text.Appendf("\t0x%08X\t0x%08X\n", static_cast<uint32>(Before), static_cast<uint32>(After));
	++barrierLog.Requests;
}

void LogEmittedBarriers (const D3D12_RESOURCE_BARRIER* Barriers, uint32 Count)
{
	if (!Barriers || Count == 0u)
	{
		return;
	}
	SBarrierLog& barrierLog = GetBarrierLog();
	std::lock_guard lock(barrierLog.Mutex);
	if (!barrierLog.bRecording.load(std::memory_order_relaxed))
	{
		return;
	}
	const uint32 call = barrierLog.Calls++;
	for (uint32 i = 0; i < Count; ++i)
	{
		const D3D12_RESOURCE_BARRIER& barrier = Barriers[i];
		FString& text = barrierLog.Text;
		text.Appendf("emit\t%u\t", call);
		switch (barrier.Type)
		{
			case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
				text << "transition\t";
				text += GetDebugName(barrier.Transition.pResource);
				text.Appendf("\t0x%08X\t0x%08X", static_cast<uint32>(barrier.Transition.StateBefore),
					static_cast<uint32>(barrier.Transition.StateAfter));
				if (barrier.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
				{
					text.Appendf("\t%u", static_cast<uint32>(barrier.Transition.Subresource));
				}
				break;
			case D3D12_RESOURCE_BARRIER_TYPE_UAV:
				text << "uav\t";
				text += GetDebugName(barrier.UAV.pResource);
				text << "\t-\t-";
				break;
			case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
				text << "aliasing\t";
				text += GetDebugName(barrier.Aliasing.pResourceAfter);
				text << "\t-\t-";
				break;
			default:
				// D3D12 has no other legacy barrier type: kept visible rather than dropped.
				text.Appendf("type-%u\t<null>\t-\t-", static_cast<uint32>(barrier.Type));
				break;
		}
		text << '\n';
		++barrierLog.Emitted;
	}
}
}
