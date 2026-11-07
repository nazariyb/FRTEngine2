// The engine's global binding layout (Core/Source/Graphics/Render/RHI/Pipelines.cpp), as the
// spike's shaders see it: b0 root constants, b1 frame constants, b2 pass constants, t0 the scene
// TLAS, and every other resource through ResourceDescriptorHeap (SM 6.6).
//
// SPIRV is defined when the program compiles for Vulkan; push constants need the attribute there.
#pragma once

#ifdef SPIRV
#define VK_PUSH_CONSTANT [[vk::push_constant]]
#else
#define VK_PUSH_CONSTANT
#endif

struct SPushConstants
{
	uint TableBase;     // first descriptor of the bindless table in the heap (0 on Vulkan)
	uint InputSlot;
	uint OutputSlot;
	uint Count;         // elements (compute) or the dispatch width (ray tracing)
	uint Height;
	uint3 Pad;
};

VK_PUSH_CONSTANT ConstantBuffer<SPushConstants> g_Push : register(b0);

cbuffer FrameConstants : register(b1)
{
	float g_FrameScale;     // the test writes 3.0
	float3 g_FramePad;
};

cbuffer PassConstants : register(b2)
{
	float g_PassBias;       // the test writes 0.5
	float3 g_PassPad;
};

RaytracingAccelerationStructure g_SceneTlas : register(t0);

// The scene: one triangle BLAS in two instances, at z = 0 (instance 0) and z = 0.5 (instance 1),
// hit by rays from z = -1 along +z. A pixel's result: 1 for a miss, 2 + instance index for a hit,
// plus 1000 if the hit distance is wrong and 10000 if the constant buffers read wrong.
static const float kExpectedT[2] = { 1.0f, 1.5f };

RayDesc MakePixelRay (uint2 Pixel)
{
	const float2 ndc = (float2(Pixel) + 0.5f) / float2(g_Push.Count, g_Push.Height) * 2.0f - 1.0f;
	RayDesc ray;
	ray.Origin = float3(ndc, -1.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.0f;
	ray.TMax = 10.0f;
	return ray;
}

uint EncodeHit (uint InstanceIndex, float T)
{
	uint value = 2u + InstanceIndex;
	if (InstanceIndex > 1u || abs(T - kExpectedT[min(InstanceIndex, 1u)]) > 1e-4f)
	{
		value += 1000u;
	}
	if (g_FrameScale != 3.0f || g_PassBias != 0.5f)
	{
		value += 10000u;
	}
	return value;
}
