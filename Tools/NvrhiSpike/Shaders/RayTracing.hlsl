// A ray tracing pipeline shaped like the engine's path tracer (Core/Content/Shaders/PathTracing/
// PathTracer.hlsl): one hit group with closest hit and any hit, payload access qualifiers, and with
// FRT_SER=1 (lib_6_9) a dx::HitObject trace with MaybeReorderThread whose hit is read in ray
// generation, without invoking closest hit - as the engine's SER variant does.
#include "Common.hlsli"

struct [raypayload] SPayload
{
	uint Value : read(caller) : write(closesthit, miss);
};

[shader("raygeneration")]
void RayGen ()
{
	const uint2 pixel = DispatchRaysIndex().xy;
	const RayDesc ray = MakePixelRay(pixel);
	SPayload payload;
	uint value;
#if FRT_SER
	dx::HitObject hit = dx::HitObject::TraceRay(g_SceneTlas, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, payload);
	const uint hint = hit.IsHit() ? (hit.GetInstanceIndex() & 0x1u) : 0u;
	dx::MaybeReorderThread(hit, hint, 1u);
	value = hit.IsHit() ? EncodeHit(hit.GetInstanceIndex(), hit.GetRayTCurrent()) : 1u;
#else
	TraceRay(g_SceneTlas, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, payload);
	value = payload.Value;
#endif
	RWStructuredBuffer<uint> output = ResourceDescriptorHeap[g_Push.TableBase + g_Push.OutputSlot];
	output[pixel.y * g_Push.Count + pixel.x] = value;
}

[shader("miss")]
void Miss (inout SPayload Payload)
{
	Payload.Value = 1u;
}

[shader("closesthit")]
void ClosestHit (inout SPayload Payload, BuiltInTriangleIntersectionAttributes Attributes)
{
	Payload.Value = EncodeHit(InstanceIndex(), RayTCurrent());
}

[shader("anyhit")]
void AnyHit (inout SPayload Payload, BuiltInTriangleIntersectionAttributes Attributes)
{
	// Accepts every candidate, like an alpha test that passes.
}
