// The GBV coverage probe (Source/GbvCheck.cpp): each entry point writes one UAV, a texture or a structured
// buffer, which the check binds while the resource is in COPY_SOURCE, a state that forbids the write.

RWTexture2D<float4> g_Texture : register(u0);
RWStructuredBuffer<uint> g_Buffer : register(u1);

[numthreads(8, 8, 1)]
void WriteTexture (uint3 Id : SV_DispatchThreadID)
{
	g_Texture[Id.xy] = float4(1.0f, 0.5f, 0.25f, 1.0f);
}

[numthreads(64, 1, 1)]
void WriteBuffer (uint3 Id : SV_DispatchThreadID)
{
	g_Buffer[Id.x] = Id.x;
}
