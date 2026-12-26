#pragma once

#include <nvrhi/nvrhi.h>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/Array.h"
#include "Containers/StringView.h"


namespace frt::graphics::rhi
{
class CDevice;
class CLiveNvrhiObjects;
}


namespace frt::profiler
{
// Names are literals (FStringLiteral): they are read frames after the scope was recorded.
struct SGpuScopeResult
{
	FStringLiteral Name;
	FStringLiteral View;   // render view the scope was recorded for; empty = frame-wide
	double DurationMs = 0.0;
};


// GPU profiler on nvrhi's timer queries. One timer query holds both of a scope's timestamps: beginTimerQuery records
// the first, endTimerQuery the second and at once resolves the pair into nvrhi's readback buffer. The pool holds a
// query per scope for each frame slot, slot-major, so a query is used once in its frame's command list and read before
// that slot's next frame uses it again, as nvrhi asks.
//
// Lifecycle per frame:
//   BeginFrame()        - moves to the next slot and reads the results it holds, those of the frame FrameCount frames
//                         ago, whose fence the renderer has waited for, then resets its queries.
//   BeginScope/EndScope - record the scope's timer query on the command list.
//   EndFrame()          - records nothing: marks the slot submitted and checks that every scope begun was ended.
//
// Read back results via GetLastResults() - the most recent frame whose data has been read.
class FRT_CORE_API CGpuProfiler
{
public:
	static CGpuProfiler* GetCurrent ();

	// Creates MaxScopesPerFrame x FrameCount timer queries, slot-major, each held by the backend's live-object guard as
	// well, as every nvrhi object is: a timer query's destructor uses the device's state. nvrhi's pool holds the
	// device's maxTimerQueries, and past it createTimerQuery returns null without a word: a null query logs
	// "[rhi] error: ..." and throws std::runtime_error. The device is kept for the reads.
	void Init (
		nvrhi::IDevice* Device,
		graphics::rhi::CLiveNvrhiObjects& LiveObjects,
		uint32 MaxScopesPerFrame,
		uint32 FrameCount);
	// After the renderer's flush: every query goes through the device's fence-keyed queue.
	void Shutdown (graphics::rhi::CDevice& Device);

	void BeginFrame ();

	// Returns scope index used to pair with EndScope. -1 if profiler is full this frame. Each records its timestamp on
	// CmdList, nvrhi's list, where it is called.
	int32 BeginScope (nvrhi::ICommandList* CmdList, FStringLiteral Name);
	void EndScope (nvrhi::ICommandList* CmdList, int32 ScopeIndex);

	// Tags the scopes that follow with a render view, so the same pass recorded for two views
	// stays two results. Empty = frame-wide scopes.
	void SetView (FStringLiteral View) { CurrentView = View; }

	// Call once per frame after all scopes are recorded, before the frame's command list is closed. Records nothing:
	// each scope's end resolved its pair already. Marks the slot submitted, and for a scope begun and not ended this
	// frame, whose time would read 0 or a pair an earlier frame left, logs "[rhi] error: ..." and asserts.
	void EndFrame ();

	const TArray<SGpuScopeResult>& GetLastResults () const { return LastResults; }

	// The duration of a scope whose timer query nvrhi read as Seconds: double(Seconds) x 1000 ms when that is finite,
	// not negative and at most 1000 ms, else 0. nvrhi gives float seconds from an unsigned tick difference, which wraps
	// when the end comes before the begin, to about 1.8e10 s at a 1 GHz timestamp frequency.
	static double ToDurationMs (float Seconds);

private:
	void ReadbackFrame (uint32 FrameSlot);


	struct SFrameData
	{
		TArray<FStringLiteral> ScopeNames;
		TArray<FStringLiteral> ScopeViews;
		TArray<bool> ScopeEnded;
		uint32 ScopeCount = 0u;
		bool bSubmitted = false;
	};


	// Slot-major: Queries[Slot x MaxScopesPerFrame + Scope].
	TArray<nvrhi::TimerQueryHandle> Queries;
	nvrhi::IDevice* Device = nullptr;
	TArray<SFrameData> Frames;

	TArray<SGpuScopeResult> LastResults;

	uint32 MaxScopesPerFrame = 0u;
	uint32 FrameCount = 0u;
	uint32 CurrentFrame = 0u;
	bool bWarmedUp = false;
	FStringLiteral CurrentView;
};
}
