#pragma once

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/Array.h"
#include "Graphics/Render/RHI/GpuResources.h"


namespace frt::graphics::rhi
{
class CDevice;
}


namespace frt::profiler
{
// Ray-counter slot layout. Mirror of the RC_* defines in Shaders/Common/RayTracing.hlsli.
// Each slot is 64-bit (low word with carry into the high word, slot * 8). Slots 0-8 keep the
// meaning they had in the profiling CSVs; new slots are only ever appended.
enum ERayCounter : uint32
{
	RC_Primary             = 0u, // camera rays
	RC_Bounce              = 1u, // BRDF indirect-bounce rays
	RC_SunShadow           = 2u, // NEE shadow rays toward the sun (Directional)
	RC_SkyShadowAttempted  = 3u, // sky-NEE samples requested (denominator)
	RC_SkyShadowPortalPass = 4u, // survived pre-filter -> TLAS dispatched
	RC_SkyShadowPortalRej  = 5u, // killed by pre-filter (the saving)
	RC_SkyShadowReachedSky = 6u, // dispatched ray escaped -> sky (useful)
	RC_SkyShadowBlocked    = 7u, // dispatched ray hit geometry (wasted TLAS)
	RC_PortalTests         = 8u, // portal-quad tests summed over all sky shadow rays (thesis E[K])
	RC_OtherShadow         = 9u, // NEE shadow rays toward emissive triangles / local lights
	RC_Escaped             = 10u, // bounce rays that left the scene (environment hits)
	RC_RussianRoulette     = 11u, // paths terminated by Russian roulette
	RC_InvalidSample       = 12u, // NaN / Inf contributions dropped

	RC_Count               = 13u
};


struct SRayCounters
{
	uint64 Values[RC_Count] = {};
};


// GPU ray counters: RC_Count 64-bit slots in one buffer, which the path tracer's shaders add to with atomics through
// its raw UAV at bindless slot 0 (CounterAdd in Common/RayTracing.hlsli), the slot b1's RayCounterBuffer names while
// the counters are on. Three kinds of CDevice buffer: the counter buffer, a zero buffer the clear copies from, and a
// readback buffer per frame slot.
//
// Per-frame lifecycle (driven by CRenderer), every frame, the counters on or off:
//   BeginFrame()    - moves to the next frame slot and reads its readback buffer, the totals of the frame FrameCount
//                     frames ago, whose fence the renderer has waited for.
//   ClearForFrame() - the frame's first GPU work: a batch transition to CopyDest, a copy of zeros from the zero buffer,
//                     a batch transition back to UnorderedAccess, each transition flushed alone.
//   ... the shaders add ...
//   ResolveFrame()  - after the back buffer's last transition: a batch transition to CopySource, a copy into the frame
//                     slot's readback buffer, a batch transition back to UnorderedAccess, each flushed alone.
//
// GetLastTotals() returns the most recent frame read back.
class FRT_CORE_API CRayCounters
{
public:
	// The counter buffer first, so that its raw UAV takes the bindless table's first slot, 0, asserted in Debug and
	// Development (the slot reaches the shaders through b1 alone, so nothing else would show it moved); then the zero
	// buffer and FrameCount readback buffers. Each comes from CDevice::CreateBuffer, which throws on a failure.
	void Init (graphics::rhi::CDevice& Device, uint32 FrameCount);
	// After the renderer's flush: the slot and the buffers go through the device's fence-keyed queue.
	void Shutdown (graphics::rhi::CDevice& Device);

	void BeginFrame ();
	void ClearForFrame (nvrhi::ICommandList* CommandList);
	void ResolveFrame (nvrhi::ICommandList* CommandList);

	// The counter buffer's raw UAV slot, which b1's RayCounterBuffer names while the counters are on.
	uint32 GetUav () const { return Counter.Uav; }
	static constexpr uint64 GetBufferBytes () { return static_cast<uint64>(RC_Count) * sizeof(uint64); }
	const SRayCounters& GetLastTotals () const { return LastTotals; }

	// The three buffers' descriptions, GetBufferBytes() each (CDevice allocates AlignUp(byteSize, 16)), which Core-Test
	// pins. The counter buffer: GPU memory with a raw UAV, created in COMMON. The zero buffer: the upload heap, in
	// GENERIC_READ for good. A readback buffer: the readback heap, in COPY_DEST for good. Neither CPU-visible kind is
	// ever transitioned or gets a view.
	static nvrhi::BufferDesc MakeCounterBufferDesc ();
	static nvrhi::BufferDesc MakeZeroBufferDesc ();
	static nvrhi::BufferDesc MakeReadbackBufferDesc ();
	// The totals in a readback buffer's GetBufferBytes() bytes: each slot's 64 bits at slot x 8, its low word first.
	static SRayCounters ReadTotals (const uint8* Data);

private:
	void ReadbackFrame (uint32 FrameSlot);

	graphics::rhi::SGpuBuffer Counter;             // the shaders' counters, in UnorderedAccess outside the copies
	graphics::rhi::SGpuBuffer Zero;                // zeroed once at Init: the clear's source
	TArray<graphics::rhi::SGpuBuffer> Readbacks;   // one per frame slot: the resolve's destination
	TArray<bool> FrameRecorded;

	SRayCounters LastTotals;

	uint32 FrameCount = 0u;
	uint32 CurrentFrame = 0u;
	bool bWarmedUp = false;
};
}
