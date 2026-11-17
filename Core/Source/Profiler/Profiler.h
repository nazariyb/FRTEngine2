#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/StringView.h"


// Compile-time backend toggles. Override per-config in build system if needed.
//
// FRT_PROFILE_PIX        : emit nvrhi markers, beginMarker/endMarker (PIX events, visible in PIX captures).
// FRT_PROFILE_TIMESTAMPS : emit nvrhi timer queries; results readable via CGpuProfiler.
//
// Both default ON in non-shipping builds. Shipping/headless builds typically disable both.

#ifndef FRT_PROFILE_TIMESTAMPS
	#if defined(FRT_HEADLESS)
		#define FRT_PROFILE_TIMESTAMPS 0
	#else
		#define FRT_PROFILE_TIMESTAMPS 1
	#endif
#endif

#ifndef FRT_PROFILE_PIX
	#define FRT_PROFILE_PIX FRT_PROFILE_TIMESTAMPS
#endif

#define FRT_PROFILE_ANY (FRT_PROFILE_PIX || FRT_PROFILE_TIMESTAMPS)


namespace nvrhi
{
class ICommandList;
}

namespace frt::profiler
{
class CGpuProfiler;

// RAII scope that brackets a region of GPU work with both a PIX event (if enabled)
// and a timer query's pair of timestamps (if enabled). Construct on the command list;
// destructor closes both. Compiles to nothing when both backends are off.
// Name is a literal: the profiler reads it frames later. PIX shows it as ANSI, so keep it ASCII.
// On the nvrhi command list it records the marker, then the begin timestamp; then the end
// timestamp, then the marker's end.
class FRT_CORE_API CGpuScope
{
public:
	CGpuScope (nvrhi::ICommandList* CmdList, FStringLiteral Name);
	~CGpuScope ();

	CGpuScope (const CGpuScope&) = delete;
	CGpuScope& operator= (const CGpuScope&) = delete;

private:
	nvrhi::ICommandList* CommandList;
	int32 ScopeIndex;
};
}


#if FRT_PROFILE_ANY
	#define FRT_GPU_SCOPE_CAT2(a, b) a##b
	#define FRT_GPU_SCOPE_CAT(a, b) FRT_GPU_SCOPE_CAT2(a, b)
	#define FRT_GPU_SCOPE(CmdList, Name) \
		::frt::profiler::CGpuScope FRT_GPU_SCOPE_CAT(_gpuScope_, __LINE__)((CmdList), (Name))
#else
	#define FRT_GPU_SCOPE(CmdList, Name) ((void)0)
#endif
