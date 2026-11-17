// The engine's global binding contract (Core/Content/Shaders/Common/Bindings.hlsli) as the port checks see it
// (Tools/NvrhiSpike/Source/PortChecks.cpp): b0 sixteen root-constant DWORDs, which nvrhi pushes as 64 bytes of push
// constants; b1 the frame constants and b2 the pass constants, root CBVs today and volatile constant buffers through
// nvrhi; s0-s5 the six samplers, static today and a sampler table through nvrhi; t0 the scene TLAS. Everything else
// is found by its absolute index in ResourceDescriptorHeap, which the checks pass in the constants.
#pragma once

struct SPortPush
{
	uint4 Values[4];
};
ConstantBuffer<SPortPush> g_Push : register(b0);

struct SPortFrame
{
	float4 Scale;
	uint4 Tags;
};
ConstantBuffer<SPortFrame> g_Frame : register(b1);

struct SPortPass
{
	float4 Bias;
	uint4 Tags;
};
ConstantBuffer<SPortPass> g_Pass : register(b2);

SamplerState s_LinearWrap : register(s0);
SamplerState s_LinearClamp : register(s1);
SamplerState s_PointClamp : register(s2);
SamplerState s_PointWrap : register(s3);
SamplerState s_AnisoWrap : register(s4);
SamplerState s_LinearBorder : register(s5);

RaytracingAccelerationStructure g_SceneTlas : register(t0);

uint PortPcg (uint V)
{
	const uint state = V * 747796405u + 2891336453u;
	const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

float PortUnit (inout uint Seed)
{
	Seed = PortPcg(Seed);
	return float(Seed >> 8u) * (1.0f / 16777216.0f);
}
