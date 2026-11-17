// Directly indexed bindless through the engine's root layout: reads a structured buffer and writes
// another, both found by index in ResourceDescriptorHeap, scaled and biased by the two root CBVs.
#include "Common.hlsli"

[numthreads(64, 1, 1)]
void main (uint3 Id : SV_DispatchThreadID)
{
	if (Id.x >= g_Push.Count)
	{
		return;
	}
	StructuredBuffer<float> input = ResourceDescriptorHeap[g_Push.TableBase + g_Push.InputSlot];
	RWStructuredBuffer<float> output = ResourceDescriptorHeap[g_Push.TableBase + g_Push.OutputSlot];
	output[Id.x] = input[Id.x] * g_FrameScale + g_PassBias;
}
