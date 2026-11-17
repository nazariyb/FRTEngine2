#pragma once

// The renderer's API-neutral constants and integer helpers, which any renderer file may include (brief Q21): the
// bindless sentinel the shaders share, the frames in flight, and the alignment and division helpers. RHI/RHICommon.h,
// which brings D3D12, is the shader compiler's shim.

#include "Core.h"
#include "CoreTypes.h"


namespace frt::graphics::rhi
{
// Sentinel for "no bindless descriptor". Shaders test against the same value.
inline constexpr uint32 InvalidDescriptorIndex = 0xFFFFFFFFu;

// Frames the CPU may record ahead of the GPU. Every per-frame ring is sized by this.
inline constexpr uint32 MaxFramesInFlight = 2u;

constexpr uint64 AlignUp (uint64 Value, uint64 Alignment)
{
	return (Value + Alignment - 1u) & ~(Alignment - 1u);
}

constexpr uint32 DivideRoundUp (uint32 Value, uint32 Divisor)
{
	return (Value + Divisor - 1u) / Divisor;
}
}
