// Port check 7, the bindless table (Tools/NvrhiSpike/Source/PortBindingChecks.cpp): reads the 8x8 texture behind the
// slot written straight into the shader-visible heap, as imgui_impl_dx12 writes its font atlas during the port (W2-W10),
// and the texture behind its neighbour, written with writeDescriptorTable. The indices are absolute heap indices.
struct STablePush
{
	uint DirectIndex;
	uint NeighbourIndex;
	uint OutputIndex;
	uint Pad;
};
ConstantBuffer<STablePush> g_TablePush : register(b0);

[numthreads(64, 1, 1)]
void CsReadSlots (uint3 Id : SV_DispatchThreadID)
{
	Texture2D<float4> direct = ResourceDescriptorHeap[g_TablePush.DirectIndex];
	Texture2D<float4> neighbour = ResourceDescriptorHeap[g_TablePush.NeighbourIndex];
	RWStructuredBuffer<float4> output = ResourceDescriptorHeap[g_TablePush.OutputIndex];
	const int3 texel = int3(Id.x % 8u, Id.x / 8u, 0);
	output[Id.x] = direct.Load(texel);
	output[64u + Id.x] = neighbour.Load(texel);
}
