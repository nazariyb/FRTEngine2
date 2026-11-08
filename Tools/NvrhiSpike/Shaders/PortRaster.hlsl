// Port check 1, PSO equivalence (Tools/NvrhiSpike/Source/PortPsoCheck.cpp). Programs shaped like the engine's raster
// programs: the depth prepass and the shading pass over the six attributes of SVertex (Raster/RasterPreview.hlsl),
// the sky and the final pass without vertices (PostProcess/FinalPass.hlsl), the shadow pass over two of the
// attributes (Raster/Shadow.hlsl). Every output depends on every attribute it reads, on the face, on the depth and
// on b0-b2, so a difference in the input layout, the rasterizer, the depth or the blend state changes the targets. The
// shading pass also samples a material texture, so the samplers are compared in a draw too.
#include "PortCommon.hlsli"

struct SVsInput
{
	float3 Position : POSITION;
	float2 Uv : TEXCOORD;
	float3 Normal : NORMAL;
	float3 Tangent : TANGENT;
	float3 Bitangent : BITANGENT;
	float4 Color : COLOR;
};

struct SVsOutput
{
	float4 Position : SV_Position;
	float2 Uv : TEXCOORD;
	float3 Normal : NORMAL;
	float4 Tangent : TANGENT;
	float4 Color : COLOR;
};

// Position is the vertex after the perspective divide: xy in NDC, z the depth, which leaves [0, 1] on purpose for some
// vertices so depth clip matters. Tangent.z gives each vertex its own w, so interpolation is perspective-correct as in
// the engine. b0's first value is a per-draw float, as the engine's draws push their own constants.
SVsOutput VsMain (SVsInput In)
{
	const float w = 1.0f + 0.5f * In.Tangent.z;
	SVsOutput o;
	o.Position = float4(In.Position * w, w);
	o.Uv = In.Uv;
	o.Normal = In.Normal;
	o.Tangent = float4(In.Tangent, dot(In.Bitangent, float3(0.25f, 0.5f, 0.75f)));
	o.Color = In.Color * g_Frame.Scale + asfloat(g_Push.Values[0].x);
	return o;
}

// The depth prepass of opaque surfaces needs no pixel work (RasterPreview.hlsl PsDepth).
void PsDepth ()
{
}

// Three targets as the shading pass writes them (Color RGBA16F, Motion RG16F, ViewZ R32F), each with its own alpha, so
// alpha blending is defined on all three; the engine writes float2 and float to the last two (PsMainEngine). Every
// target depends on the colour, which carries the draw's b0 value, so the blend pass, drawn with other values than the
// opaque pass, blends a source that differs from what is under it. Every target also depends on two samples of the
// material texture (b1's second tag is its absolute heap index): one as the engine's materials sample, SampleBias
// through s4 with a non-uniform index (RasterPreview.hlsl), and one with Sample through s0. Both take implicit
// derivatives in a draw, so today's static samplers in the graphics root signature meet the sampler table of nvrhi's
// graphics set where the R1 check compared them in compute only.
struct SPsOutput
{
	float4 Color : SV_Target0;
	float4 Motion : SV_Target1;
	float4 ViewZ : SV_Target2;
};

SPsOutput Shade (SVsOutput In, bool bFrontFace)
{
	Texture2D<float4> material = ResourceDescriptorHeap[NonUniformResourceIndex(g_Frame.Tags.y)];
	const float4 anisotropic = material.SampleBias(s_AnisoWrap, In.Uv, 0.5f);
	const float4 bilinear = material.Sample(s_LinearWrap, In.Uv * 1.75f + 0.25f);
	const float face = bFrontFace ? 1.0f : -1.0f;
	SPsOutput o;
	o.Color = float4(In.Color.rgb * (0.625f + 0.375f * face) + g_Pass.Bias.rgb + anisotropic.rgb * 0.5f, saturate(In.Color.a));
	o.Motion = float4(In.Uv * face + In.Normal.xy * 0.5f + In.Color.rg * 0.25f + bilinear.xy * 0.375f - anisotropic.w * 0.125f, 0.0f,
		saturate(In.Color.a * 0.75f + 0.125f));
	o.ViewZ = float4(dot(In.Tangent, float4(In.Normal, 1.0f)) + In.Position.z * 4.0f + In.Position.w * 0.001f + In.Color.b + bilinear.z -
		anisotropic.y, 0.0f, 0.0f, saturate(1.0f - In.Color.a));
	return o;
}

SPsOutput PsMain (SVsOutput In, bool bFrontFace : SV_IsFrontFace)
{
	return Shade(In, bFrontFace);
}

// The shading outputs at the engine's widths (RasterPreview.hlsl SPsOutput: float2 Motion, float ViewZ), for the extra
// blend step (c'). Blending Motion and ViewZ reads a source alpha this shader never writes, which D3D12 leaves undefined
// (map R4), so the check only reports how today's PSO and nvrhi's treat it; Color stays defined.
struct SPsEngineOutput
{
	float4 Color : SV_Target0;
	float2 Motion : SV_Target1;
	float ViewZ : SV_Target2;
};

SPsEngineOutput PsMainEngine (SVsOutput In, bool bFrontFace : SV_IsFrontFace)
{
	const SPsOutput full = Shade(In, bFrontFace);
	SPsEngineOutput o;
	o.Color = full.Color;
	o.Motion = full.Motion.xy;
	o.ViewZ = full.ViewZ.x;
	return o;
}

// The sky: a full-screen triangle at the far plane of reversed Z, drawn where the prepass left depth 0.
struct SSkyVsOutput
{
	float4 Position : SV_Position;
	float2 Ndc : NDC;
};

SSkyVsOutput VsSky (uint VertexId : SV_VertexID)
{
	SSkyVsOutput o;
	const float2 uv = float2((VertexId << 1u) & 2u, VertexId & 2u);
	o.Ndc = uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);
	o.Position = float4(o.Ndc, 0.0f, 1.0f);
	return o;
}

SPsOutput PsSky (SSkyVsOutput In)
{
	SPsOutput o;
	o.Color = float4(abs(In.Ndc) * g_Frame.Scale.xy, 0.5f + g_Pass.Bias.w, 1.0f);
	o.Motion = float4(In.Ndc * 0.25f, 0.0f, 1.0f);
	o.ViewZ = float4(1e6f, 0.0f, 0.0f, 1.0f);
	return o;
}

// The final pass: a full-screen triangle into an RGBA8 target, with a dither that makes the quantisation visible.
struct SFinalVsOutput
{
	float4 Position : SV_Position;
	nointerpolation float Exposure : EXPOSURE;
};

SFinalVsOutput VsFinal (uint VertexId : SV_VertexID)
{
	SFinalVsOutput o;
	const float2 t = float2((VertexId << 1u) & 2u, VertexId & 2u);
	o.Position = float4(t * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
	o.Exposure = 1.0f + g_Pass.Bias.x;
	return o;
}

float4 PsFinal (SFinalVsOutput In) : SV_Target0
{
	const float2 pixel = In.Position.xy;
	const float noise = frac(52.9829189f * frac(dot(pixel, float2(0.06711056f, 0.00583715f))));
	const float3 color = frac(float3(pixel.x / 97.0f, pixel.y / 61.0f, (pixel.x + pixel.y) / 157.0f) * In.Exposure);
	return float4(color + (noise - 0.5f) / 255.0f, 0.75f);
}

// The shadow pass reads SVertex as position and uv (Raster/Shadow.hlsl); uv moves the depth, so the TEXCOORD element
// and the 72-byte stride both show in the depth map.
struct SShadowVsInput
{
	float3 Position : POSITION;
	float2 Uv : TEXCOORD;
};

float4 VsShadow (SShadowVsInput In) : SV_Position
{
	return float4(In.Position.xy, In.Position.z + In.Uv.x * 0.0625f, 1.0f);
}

void PsShadow ()
{
}
