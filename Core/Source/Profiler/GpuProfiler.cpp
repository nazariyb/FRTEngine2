#include "Profiler/GpuProfiler.h"
#include "Profiler/Profiler.h"

#include <cmath>
#include <stdexcept>

#include "Graphics/Render/RHI/Device.h"
#include "Log/Log.h"


namespace frt::profiler
{
// ----- Singleton-ish current instance -----
// Set on Init, cleared on Shutdown. CGpuScope dispatches through it.

static CGpuProfiler* gCurrent = nullptr;

CGpuProfiler* CGpuProfiler::GetCurrent ()
{
	return gCurrent;
}


// ----- CGpuScope ctor/dtor -----

CGpuScope::CGpuScope (nvrhi::ICommandList* CmdList, [[maybe_unused]] FStringLiteral Name)
	: CommandList(CmdList)
	, ScopeIndex(-1)
{
#if FRT_PROFILE_PIX
	// nvrhi's marker is the Windows SDK's PIXBeginEvent, whose const char* overload records the ANSI event,
	// BeginEvent(PIX_EVENT_ANSI_VERSION, Name, strlen + 1): the event this scope always recorded, byte for byte, which
	// PIX and RenderDoc show without WinPixEventRuntime as a build dependency.
	CommandList->beginMarker(Name.CStr());
#endif

#if FRT_PROFILE_TIMESTAMPS
	if (CGpuProfiler* profiler = CGpuProfiler::GetCurrent())
	{
		ScopeIndex = profiler->BeginScope(CmdList, Name);
	}
#endif
}

CGpuScope::~CGpuScope ()
{
#if FRT_PROFILE_TIMESTAMPS
	if (ScopeIndex >= 0)
	{
		if (CGpuProfiler* profiler = CGpuProfiler::GetCurrent())
		{
			profiler->EndScope(CommandList, ScopeIndex);
		}
	}
#endif

#if FRT_PROFILE_PIX
	// The SDK's PIXEndEvent: EndEvent.
	CommandList->endMarker();
#endif
}


// ----- CGpuProfiler -----

void CGpuProfiler::Init (
	nvrhi::IDevice* InDevice,
	graphics::rhi::CLiveNvrhiObjects& LiveObjects,
	uint32 InMaxScopesPerFrame,
	uint32 InFrameCount)
{
	frt_assert(InDevice && InMaxScopesPerFrame > 0u && InFrameCount > 0u);

	Device = InDevice;
	MaxScopesPerFrame = InMaxScopesPerFrame;
	FrameCount = InFrameCount;
	// Pre-decrement so first BeginFrame() lands on slot 0.
	CurrentFrame = FrameCount - 1u;
	bWarmedUp = false;

	// nvrhi's first createTimerQuery creates its one timestamp heap, two timestamps for each query of its pool, and the
	// readback buffer every end resolves its pair into, 16 bytes a query; a fresh pool hands out its queries in order.
	// Each query is a pair of timestamps, so one per scope and frame slot.
	const uint32 queryCount = MaxScopesPerFrame * FrameCount;
	Queries.Clear();
	Queries.SetCapacity(queryCount);
	for (uint32 i = 0; i < queryCount; ++i)
	{
		nvrhi::TimerQueryHandle query = Device->createTimerQuery();
		if (!query)
		{
			// A null query would pass the validation layer and be dereferenced when it is recorded.
			log::Error(
				"rhi",
				"error: GPU profiler: timer query {} of {} could not be created (nvrhi's pool holds "
				"maxTimerQueries, D3D12Backend.cpp)",
				i + 1u, queryCount);
			throw std::runtime_error("nvrhi: a timer query of the GPU profiler could not be created");
		}
		LiveObjects.Add(query.Get(), "timer query", "GpuProfiler");
		Queries.Add(std::move(query));
	}

	Frames.Clear();
	for (uint32 i = 0; i < FrameCount; ++i)
	{
		SFrameData frame;
		Frames.Add(std::move(frame));
	}

	gCurrent = this;
}

void CGpuProfiler::Shutdown (graphics::rhi::CDevice& InDevice)
{
	if (gCurrent == this)
	{
		gCurrent = nullptr;
	}
	for (nvrhi::TimerQueryHandle& query : Queries)
	{
		InDevice.DeferRelease(query.Get());
	}
	Queries.Clear();
	Frames.Clear();
	LastResults.Clear();
	Device = nullptr;
	// As before Init: without slots, a BeginFrame returns at once.
	FrameCount = 0u;
	bWarmedUp = false;
}

void CGpuProfiler::BeginFrame ()
{
	if (FrameCount == 0u)
	{
		return;
	}

	// Cycle to next slot. The slot we land on holds results from FrameCount frames ago, whose fence the renderer's
	// BeginFrame has waited for: nvrhi signals its own fence right after the list's submission, before the frame's.
	CurrentFrame = (CurrentFrame + 1u) % FrameCount;

	if (bWarmedUp)
	{
		ReadbackFrame(CurrentFrame);
	}
	bWarmedUp = bWarmedUp || (CurrentFrame + 1u == FrameCount);

	SFrameData& frame = Frames[CurrentFrame];
	frame.ScopeCount = 0u;
	frame.bSubmitted = false;
	frame.ScopeNames.Clear();
	frame.ScopeViews.Clear();
	frame.ScopeEnded.Clear();
}

int32 CGpuProfiler::BeginScope (nvrhi::ICommandList* CmdList, FStringLiteral Name)
{
	if (!CmdList || Queries.IsEmpty())
	{
		return -1;
	}

	SFrameData& frame = Frames[CurrentFrame];
	if (frame.ScopeCount >= MaxScopesPerFrame)
	{
		return -1;
	}

	const int32 scopeIndex = static_cast<int32>(frame.ScopeCount);
	frame.ScopeNames.Add(Name);
	frame.ScopeViews.Add(CurrentView);
	frame.ScopeEnded.Add(false);
	++frame.ScopeCount;

	// The query's first timestamp, where the scope begins: nvrhi records it and nothing else, no barrier and no state.
	CmdList->beginTimerQuery(Queries[CurrentFrame * MaxScopesPerFrame + static_cast<uint32>(scopeIndex)]);
	return scopeIndex;
}

void CGpuProfiler::EndScope (nvrhi::ICommandList* CmdList, int32 ScopeIndex)
{
	if (!CmdList || Queries.IsEmpty() || ScopeIndex < 0)
	{
		return;
	}

	SFrameData& frame = Frames[CurrentFrame];
	frt_assert(static_cast<uint32>(ScopeIndex) < frame.ScopeCount);
	// The second timestamp, where the scope ends, then at once the resolve of the pair into nvrhi's readback buffer,
	// which nothing else reaches: no barrier and no state either.
	CmdList->endTimerQuery(Queries[CurrentFrame * MaxScopesPerFrame + static_cast<uint32>(ScopeIndex)]);
	frame.ScopeEnded[ScopeIndex] = true;
}

void CGpuProfiler::EndFrame ()
{
	if (Frames.IsEmpty())
	{
		return;
	}

	// A scope left open has no second timestamp and no resolve: its time would read 0 or the pair a scope at its pool
	// index left in an earlier frame, and neither the validation layer nor the debug layer pairs the queries.
	SFrameData& frame = Frames[CurrentFrame];
	uint32 openScopes = 0u;
	for (uint32 i = 0; i < frame.ScopeCount; ++i)
	{
		if (!frame.ScopeEnded[i])
		{
			log::Error(
				"rhi", "error: GPU profiler: scope '{}' was begun and not ended in this frame", frame.ScopeNames[i]);
			++openScopes;
		}
	}
	frt_assert(openScopes == 0u);
	frame.bSubmitted = true;
}

double CGpuProfiler::ToDurationMs (float Seconds)
{
	const double milliseconds = static_cast<double>(Seconds) * 1000.0;
	if (!std::isfinite(milliseconds))
	{
		return 0.0;
	}
	// An end before its begin wraps, far beyond 1 s, and reads 0 as the end-before-begin clamp did; only a scope longer
	// than 1 s, which no frame has, reads 0 where its time was read before.
	if (milliseconds < 0.0 || milliseconds > 1000.0)
	{
		return 0.0;
	}
	return milliseconds;
}

void CGpuProfiler::ReadbackFrame (uint32 FrameSlot)
{
	LastResults.Clear();
	SFrameData& frame = Frames[FrameSlot];
	if (!frame.bSubmitted || frame.ScopeCount == 0u)
	{
		return;
	}

	// In index order, a holder before what it holds. A submitted query's poll is true once nvrhi's fence for its list
	// has passed, which it has here: poll never waits, while the read would wait on a pending fence, or read stale
	// bytes without waiting for a query never submitted, so a false poll gives no result. Each read maps the 16 bytes
	// of its pair. The reset makes the query report nothing until its next submission.
	for (uint32 i = 0; i < frame.ScopeCount; ++i)
	{
		nvrhi::ITimerQuery* query = Queries[FrameSlot * MaxScopesPerFrame + i];
		if (Device->pollTimerQuery(query))
		{
			SGpuScopeResult& r = LastResults.Add();
			r.Name = frame.ScopeNames[i];
			r.View = frame.ScopeViews[i];
			r.DurationMs = ToDurationMs(Device->getTimerQueryTime(query));
		}
		else
		{
			log::Error(
				"rhi", "error: GPU profiler: scope '{}' read before its frame's fence passed; no result",
				frame.ScopeNames[i]);
		}
		Device->resetTimerQuery(query);
	}
}
}
