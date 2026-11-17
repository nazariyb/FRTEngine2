// Static samplers against heap samplers. The nvrhi port moves the engine's six samplers (s0-s5,
// Core/Source/Graphics/Render/RHI/Pipelines.cpp MakeSampler) out of the root signature into a
// sampler descriptor table, and FRT.bat verify must stay byte-exact through that. This shader takes
// the same samples through each sampler - SampleLevel, SampleGrad and Sample with derivatives from
// the quad - on three views (RGBA8 UNORM and sRGB views of one typeless texture, and RGBA16F). The
// spike runs it once with the samplers static in the engine's root signature and once with nvrhi
// samplers in a binding set, and compares the two outputs bit for bit.
SamplerState s_LinearWrap : register(s0);
SamplerState s_LinearClamp : register(s1);
SamplerState s_PointClamp : register(s2);
SamplerState s_PointWrap : register(s3);
SamplerState s_AnisoWrap : register(s4);
SamplerState s_LinearBorder : register(s5);

struct SSamplerPush
{
	uint Texture0;
	uint Texture1;
	uint Texture2;
	uint OutputSlot;
	uint Count;
	uint3 Pad;
};
ConstantBuffer<SSamplerPush> g_Push : register(b0);

static const uint kTextures = 3u;
static const uint kSamplers = 6u;
static const uint kOps = 3u;

uint Pcg (uint V)
{
	const uint state = V * 747796405u + 2891336453u;
	const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

float Unit (inout uint Seed)
{
	Seed = Pcg(Seed);
	return float(Seed >> 8u) * (1.0f / 16777216.0f);
}

SamplerState PickSampler (uint Index)
{
	switch (Index)
	{
	case 0u: return s_LinearWrap;
	case 1u: return s_LinearClamp;
	case 2u: return s_PointClamp;
	case 3u: return s_PointWrap;
	case 4u: return s_AnisoWrap;
	default: return s_LinearBorder;
	}
}

uint PickTexture (uint Index)
{
	return Index == 0u ? g_Push.Texture0 : (Index == 1u ? g_Push.Texture1 : g_Push.Texture2);
}

[numthreads(64, 1, 1)]
void main (uint3 Id : SV_DispatchThreadID)
{
	// Compute-shader derivatives (SM 6.6): a 1D group forms quads of four consecutive threads, laid out
	// 2x2. Each quad steps along a random major and minor axis, so Sample sees anisotropic footprints
	// from a sixteenth of a texel to 512 texels, at UVs that leave [0,1] for the wrap, clamp and border
	// modes.
	const uint quad = Id.x / 4u;
	const uint lane = Id.x % 4u;
	const float2 offset = float2(float(lane & 1u), float(lane >> 1u));
	uint quadSeed = Pcg(quad * 9781u + 1u);
	const float2 base = float2(Unit(quadSeed), Unit(quadSeed)) * 3.5f - 1.25f;
	const float angle = Unit(quadSeed) * 6.2831853f;
	const float footprint = exp2(lerp(-4.0f, 9.0f, Unit(quadSeed))) / 256.0f;
	const float ratio = exp2(Unit(quadSeed) * 5.0f);
	const float2 major = float2(cos(angle), sin(angle)) * footprint;
	const float2 minor = float2(-major.y, major.x) / ratio;
	const float2 uv = base + major * offset.x + minor * offset.y;

	// Per-thread level and gradients for SampleLevel and SampleGrad.
	uint seed = Pcg(Id.x * 7919u + 17u);
	const float lod = lerp(-1.0f, 10.0f, Unit(seed));
	const float gradAngle = Unit(seed) * 6.2831853f;
	const float gradLength = exp2(lerp(-4.0f, 9.0f, Unit(seed))) / 256.0f;
	const float gradRatio = exp2(Unit(seed) * 5.0f);
	const float2 ddxUv = float2(cos(gradAngle), sin(gradAngle)) * gradLength;
	const float2 ddyUv = float2(-ddxUv.y, ddxUv.x) / gradRatio;

	RWStructuredBuffer<float4> output = ResourceDescriptorHeap[g_Push.OutputSlot];
	const uint first = Id.x * kTextures * kSamplers * kOps;
	[unroll]
	for (uint t = 0u; t < kTextures; ++t)
	{
		Texture2D<float4> tex = ResourceDescriptorHeap[PickTexture(t)];
		[unroll]
		for (uint s = 0u; s < kSamplers; ++s)
		{
			const SamplerState samplerState = PickSampler(s);
			const uint index = first + (t * kSamplers + s) * kOps;
			const float4 level = tex.SampleLevel(samplerState, uv, lod);
			const float4 grad = tex.SampleGrad(samplerState, uv, ddxUv, ddyUv);
			const float4 implicit = tex.Sample(samplerState, uv);
			if (Id.x < g_Push.Count)
			{
				output[index + 0u] = level;
				output[index + 1u] = grad;
				output[index + 2u] = implicit;
			}
		}
	}
}
