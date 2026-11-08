// Port check 5, volatile constant buffers (Tools/NvrhiSpike/Source/PortBindingChecks.cpp). Every dispatch and every
// draw writes one record of what it read: b1, b2 and its b0 tag. b0 names the records buffer (an absolute heap index)
// and the record. Three compute programs, so the three dispatches that read one write run three pipelines, as the
// denoiser's passes read the one b2 block Denoiser.cpp:533 pushes; and a graphics program whose single pixel writes
// the record, for the independence of compute and graphics b2. Check 6's graphics island records with the same
// programs and a marker.
#include "PortCommon.hlsli"

void WriteRecord (float Kind)
{
	RWStructuredBuffer<float4> records = ResourceDescriptorHeap[g_Push.Values[0].x];
	const uint first = g_Push.Values[0].y * 3u;
	records[first + 0u] = g_Frame.Scale;
	records[first + 1u] = g_Pass.Bias;
	records[first + 2u] = float4(asfloat(g_Push.Values[0].z), Kind, asfloat(g_Frame.Tags.x), asfloat(g_Pass.Tags.x));
}

[numthreads(1, 1, 1)]
void CsFirst ()
{
	WriteRecord(1.0f);
}

[numthreads(1, 1, 1)]
void CsSecond ()
{
	WriteRecord(2.0f);
}

[numthreads(1, 1, 1)]
void CsThird ()
{
	WriteRecord(3.0f);
}

// One pixel: the framebuffer is 1x1.
float4 VsRecord (uint VertexId : SV_VertexID) : SV_Position
{
	const float2 t = float2((VertexId << 1u) & 2u, VertexId & 2u);
	return float4(t * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
}

float4 PsRecord () : SV_Target0
{
	WriteRecord(4.0f);
	return float4(0.0f, 0.0f, 0.0f, 0.0f);
}

// Check 6's graphics island ends with this program, so an nvrhi draw that runs it after the island shows as kind 5. It
// reads no texture and no sampler, so even the negative control's stale bindings cannot fault the device.
float4 PsRecordMarker () : SV_Target0
{
	WriteRecord(5.0f);
	return float4(0.0f, 0.0f, 0.0f, 0.0f);
}

// Reads nothing: the unwritten volatile buffer is reported when the state is set, before any dispatch.
[numthreads(1, 1, 1)]
void CsEmpty ()
{
}
