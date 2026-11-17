// Inline ray tracing from a compute shader (the engine's shadow rays are inline): the same rays and
// encoding as RayTracing.hlsl, so the outputs must be identical.
#include "Common.hlsli"

[numthreads(8, 8, 1)]
void main (uint3 Id : SV_DispatchThreadID)
{
	if (Id.x >= g_Push.Count || Id.y >= g_Push.Height)
	{
		return;
	}
	RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
	query.TraceRayInline(g_SceneTlas, RAY_FLAG_NONE, 0xFF, MakePixelRay(Id.xy));
	while (query.Proceed())
	{
		if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
		{
			query.CommitNonOpaqueTriangleHit();
		}
	}
	uint value = 1u;
	if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
	{
		value = EncodeHit(query.CommittedInstanceIndex(), query.CommittedRayT());
	}
	RWStructuredBuffer<uint> output = ResourceDescriptorHeap[g_Push.TableBase + g_Push.OutputSlot];
	output[Id.y * g_Push.Count + Id.x] = value;
}
