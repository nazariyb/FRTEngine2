// Dear ImGui's draw lists (UI/ImGuiRenderer.h, ui::CImGuiRenderer), as the shaders of ImGui's DX12 backend drew them:
// each vertex moved from ImGui's display coordinates into clip space, its colour and uv passed on, and each pixel its
// colour times the command's texture, sampled linearly or by point as the draw list's sampler callbacks ask. On the
// engine's global binding contract: b0 holds the projection, the texture's bindless slot and the sampler, s1 and s2 are
// the two samplers; no b1, b2 or t0 is read.

#include "Common/Bindings.hlsli"

// b0's first 24 bytes, 6 of its 16 DWORDs, mirrored by ui::SImGuiDrawConstants. The projection of ImGui's display
// rectangle as a scale and a translation per axis, the four entries of the DX12 backend's matrix that a vertex at z 0
// reaches, then the slot of the command's texture (its ImGui id less one) and the sampler: 0 for s_LinearClamp, 1 for
// s_PointClamp.
struct SImGuiDrawConstants
{
	float2 Scale;
	float2 Translate;
	uint Texture;
	uint Sampler;
};

ConstantBuffer<SImGuiDrawConstants> g_Draw : register(b0);

struct SVertexInput
{
	float2 Position : POSITION;
	float2 Uv : TEXCOORD0;
	float4 Color : COLOR0;
};

struct SVertexOutput
{
	float4 Position : SV_Position;
	float4 Color : COLOR0;
	float2 Uv : TEXCOORD0;
};

SVertexOutput VSMain (SVertexInput In)
{
	// Each axis rounded after the multiply and again after the add, as the compiled matrix product of ImGui's DX12
	// backend is written (a mul, then a mad whose other term is a product with 0, then an add): precise keeps the two
	// from being contracted into one fused multiply-add. z is 0.5 and w 1, the matrix's.
	precise float2 scaled = In.Position * g_Draw.Scale;
	precise float2 position = scaled + g_Draw.Translate;
	SVertexOutput output;
	output.Position = float4(position, 0.5f, 1.0f);
	output.Color = In.Color;
	output.Uv = In.Uv;
	return output;
}

float4 PSMain (SVertexOutput In) : SV_Target
{
	Texture2D<float4> image = Tex2D(g_Draw.Texture);
	if (g_Draw.Sampler == 1u)
	{
		return In.Color * image.Sample(s_PointClamp, In.Uv);
	}
	return In.Color * image.Sample(s_LinearClamp, In.Uv);
}
