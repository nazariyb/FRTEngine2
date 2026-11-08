// Port check 6, a native island and clearState (Tools/NvrhiSpike/Source/PortBindingChecks.cpp), the compute part.
// CsSample samples one texture through each of s0-s5 and records b1 and b2; nvrhi runs it with the six samplers in its
// sampler table before and after the island, and the island runs it with the engine's static samplers. CsMarker is the
// island's other program: it records a marker and what it read through b1 and b2, so a pipeline nvrhi failed to bind
// again after the island shows as markers where samples belong. It reads no texture and no sampler, so the negative
// control's stale bindings cannot fault the device. b0: output index, texture index, thread count (absolute heap
// indices).
#include "PortCommon.hlsli"

static const uint kRecordsPerThread = 8u;

[numthreads(64, 1, 1)]
void CsSample (uint3 Id : SV_DispatchThreadID)
{
	if (Id.x >= g_Push.Values[0].z)
	{
		return;
	}
	Texture2D<float4> tex = ResourceDescriptorHeap[g_Push.Values[0].y];
	RWStructuredBuffer<float4> output = ResourceDescriptorHeap[g_Push.Values[0].x];
	uint seed = PortPcg(Id.x * 7919u + 3u);
	const float2 uv = float2(PortUnit(seed), PortUnit(seed)) * 3.5f - 1.25f;
	const float lod = PortUnit(seed) * 6.0f - 0.5f;
	const uint first = Id.x * kRecordsPerThread;
	output[first + 0u] = tex.SampleLevel(s_LinearWrap, uv, lod);
	output[first + 1u] = tex.SampleLevel(s_LinearClamp, uv, lod);
	output[first + 2u] = tex.SampleLevel(s_PointClamp, uv, lod);
	output[first + 3u] = tex.SampleLevel(s_PointWrap, uv, lod);
	output[first + 4u] = tex.SampleGrad(s_AnisoWrap, uv, float2(lod * 0.01f, 0.0f), float2(0.0f, lod * 0.002f));
	output[first + 5u] = tex.SampleLevel(s_LinearBorder, uv, lod);
	output[first + 6u] = g_Frame.Scale;
	output[first + 7u] = g_Pass.Bias;
}

[numthreads(64, 1, 1)]
void CsMarker (uint3 Id : SV_DispatchThreadID)
{
	if (Id.x >= g_Push.Values[0].z)
	{
		return;
	}
	RWStructuredBuffer<float4> output = ResourceDescriptorHeap[g_Push.Values[0].x];
	const uint first = Id.x * kRecordsPerThread;
	for (uint i = 0u; i < 6u; ++i)
	{
		output[first + i] = float4(-1.0f, float(i), float(Id.x), -2.0f);
	}
	output[first + 6u] = g_Frame.Scale;
	output[first + 7u] = g_Pass.Bias;
}
