#include "Assets/Pipeline/Builders/TextureKernel.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <climits>
#include <cmath>
#include <functional>
#include <iterator>

#include "Assets/Pipeline/Builders/PsdKernel.h"

// stb_image's implementation, compiled once in the engine (M8 decision 20): here, so the Texture builder's row
// (Assets/BuilderVersions.inl), whose globs list this file and ThirdParty/Stb/stb_image.h, covers the decoder its output
// comes from; it lived in Graphics/Model.cpp until M8. The Texture importers' Analyze (stbi_info_from_memory,
// Importers/TextureImport.cpp) and the zip reader's inflate (stbi_zlib_decode_noheader_buffer, Pipeline/ZipRead.cpp) link
// against it too. Bytes only: STBI_NO_STDIO compiles out stb's file API (no FRT code opens a file through stb), and
// STBI_NO_HDR and STBI_NO_LINEAR compile out the HDR and LDR-to-float conversions, stb's only CRT transcendentals (pow),
// which no claimed extension reaches and no FRT code calls (no stbi_loadf, no stbi_is_hdr). STBI_NO_PSD (M9c decision 9)
// compiles out its PSD path: a PSD's composite is the engine's own reader's (PsdKernel.h), one decoder per format. Nothing
// calls stbi_set_*, so every decode, on any thread, reads stb's defaults.
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_PSD
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ASSERT(x) frt_assert(x)
// stb calls MSVC's __cpuid(int[4], int). Under clang (the editor's reader of this code) DirectXMath has brought in
// <cpuid.h>, where __cpuid is a macro of five arguments; without it the call reaches the function of that name. MSVC has no
// such macro, and the two pragmas do nothing there (main's c93aa156 did the same in Graphics/Model.cpp; M9c decision 11
// brings it here with the Texture row's new GUID).
#pragma push_macro("__cpuid")
#undef __cpuid
#include <stb_image.h>
#pragma pop_macro("__cpuid")


namespace frt::assets
{
namespace
{
/**
 * The sRGB conversions as committed tables (M8 decision 20; design §7.7 rule 2: no CRT transcendental on an output path).
 * Both were made once, on 2026-11-30, from the runtime's own std::pow formulas (Graphics/Render/Scene/TextureManager.cpp
 * before M8) compiled by MSVC 14.38 as Core's Development is (/O2, /fp:precise, SSE2, ucrtbase.dll's powf):
 *
 *   SrgbToLinear[b]           = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f), with c = b / 255.0f
 *   LinearToSrgbThresholds[b] = the smallest float of [0, 1] that the runtime's LinearToSrgb8 maps to b (0.0f for b = 0):
 *                                 L = std::clamp(L, 0.0f, 1.0f);
 *                                 s = L <= 0.0031308f ? L * 12.92f : 1.055f * std::pow(L, 1.0f / 2.4f) - 0.055f;
 *                                 byte = (uint8)std::clamp(s * 255.0f + 0.5f, 0.0f, 255.0f)
 *
 * That function never decreases over the floats of [0, 1], so the largest b whose threshold a value reaches is the byte it
 * gives, for every float there: TextureKernelTest's DISABLED_LinearToSrgbTableEqualsPowForEveryFloat checks all of them
 * against std::pow, the normal suite each threshold, the 64 floats on either side of it and every SrgbToLinear value.
 * The bits are the floats' IEEE patterns, so no compiler's decimal parsing is involved.
 */
constexpr uint32 SrgbToLinearBits[256] = {
	0x00000000u, 0x399f22b4u, 0x3a1f22b4u, 0x3a6eb40eu, 0x3a9f22b4u, 0x3ac6eb61u, 0x3aeeb40eu, 0x3b0b3e5du,
	0x3b1f22b4u, 0x3b33070bu, 0x3b46eb61u, 0x3b5b518du, 0x3b70f18du, 0x3b83e1c6u, 0x3b8fe616u, 0x3b9c87fdu,
	0x3ba9c9b7u, 0x3bb7ad6fu, 0x3bc63549u, 0x3bd56361u, 0x3be539c1u, 0x3bf5ba70u, 0x3c0373b5u, 0x3c0c6152u,
	0x3c15a703u, 0x3c1f45beu, 0x3c293e6bu, 0x3c3391f7u, 0x3c3e4149u, 0x3c494d43u, 0x3c54b6c7u, 0x3c607eb1u,
	0x3c6ca5dfu, 0x3c792d22u, 0x3c830aa8u, 0x3c89af9fu, 0x3c9085dbu, 0x3c978dc5u, 0x3c9ec7c2u, 0x3ca63433u,
	0x3cadd37du, 0x3cb5a601u, 0x3cbdac20u, 0x3cc5e639u, 0x3cce54abu, 0x3cd6f7d5u, 0x3cdfd010u, 0x3ce8ddb9u,
	0x3cf2212cu, 0x3cfb9ac1u, 0x3d02a569u, 0x3d0798dcu, 0x3d0ca7e6u, 0x3d11d2afu, 0x3d171963u, 0x3d1c7c2eu,
	0x3d21fb3cu, 0x3d2796b2u, 0x3d2d4ebbu, 0x3d332380u, 0x3d39152bu, 0x3d3f23e3u, 0x3d454fd1u, 0x3d4b991cu,
	0x3d51ffefu, 0x3d58846au, 0x3d5f26b7u, 0x3d65e6feu, 0x3d6cc564u, 0x3d73c20fu, 0x3d7add29u, 0x3d810b67u,
	0x3d84b795u, 0x3d887330u, 0x3d8c3e4au, 0x3d9018f6u, 0x3d940345u, 0x3d97fd4au, 0x3d9c0716u, 0x3da020bbu,
	0x3da44a4bu, 0x3da883d7u, 0x3daccd70u, 0x3db12728u, 0x3db59112u, 0x3dba0b3bu, 0x3dbe95b5u, 0x3dc33092u,
	0x3dc7dbe2u, 0x3dcc97b6u, 0x3dd1641fu, 0x3dd6412cu, 0x3ddb2eefu, 0x3de02d77u, 0x3de53cd5u, 0x3dea5d19u,
	0x3def8e52u, 0x3df4d091u, 0x3dfa23e8u, 0x3dff8861u, 0x3e027f07u, 0x3e054280u, 0x3e080ea3u, 0x3e0ae378u,
	0x3e0dc105u, 0x3e10a754u, 0x3e13966bu, 0x3e168e52u, 0x3e198f10u, 0x3e1c98adu, 0x3e1fab30u, 0x3e22c6a3u,
	0x3e25eb09u, 0x3e29186cu, 0x3e2c4ed0u, 0x3e2f8e41u, 0x3e32d6c4u, 0x3e362861u, 0x3e39831eu, 0x3e3ce703u,
	0x3e405416u, 0x3e43ca5fu, 0x3e4749e4u, 0x3e4ad2aeu, 0x3e4e64c2u, 0x3e520027u, 0x3e55a4e6u, 0x3e595303u,
	0x3e5d0a8bu, 0x3e60cb7cu, 0x3e6495e0u, 0x3e6869bfu, 0x3e6c4720u, 0x3e702e0cu, 0x3e741e84u, 0x3e781890u,
	0x3e7c1c38u, 0x3e8014c2u, 0x3e82203cu, 0x3e84308du, 0x3e8645bau, 0x3e885fc5u, 0x3e8a7eb2u, 0x3e8ca283u,
	0x3e8ecb3du, 0x3e90f8e1u, 0x3e932b74u, 0x3e9562f8u, 0x3e979f71u, 0x3e99e0e2u, 0x3e9c274eu, 0x3e9e72b7u,
	0x3ea0c322u, 0x3ea31892u, 0x3ea57308u, 0x3ea7d289u, 0x3eaa3718u, 0x3eaca0b7u, 0x3eaf0f69u, 0x3eb18333u,
	0x3eb3fc18u, 0x3eb67a18u, 0x3eb8fd37u, 0x3ebb8579u, 0x3ebe12e1u, 0x3ec0a571u, 0x3ec33d2du, 0x3ec5da17u,
	0x3ec87c33u, 0x3ecb2383u, 0x3ecdd00bu, 0x3ed081cdu, 0x3ed338ccu, 0x3ed5f50bu, 0x3ed8b68du, 0x3edb7d54u,
	0x3ede4965u, 0x3ee11ac1u, 0x3ee3f16bu, 0x3ee6cd67u, 0x3ee9aeb6u, 0x3eec955du, 0x3eef815du, 0x3ef272bau,
	0x3ef56976u, 0x3ef86594u, 0x3efb6717u, 0x3efe6e02u, 0x3f00bd2du, 0x3f02460eu, 0x3f03d1a7u, 0x3f055ff9u,
	0x3f06f106u, 0x3f0884cfu, 0x3f0a1b56u, 0x3f0bb49bu, 0x3f0d50a0u, 0x3f0eef67u, 0x3f1090f1u, 0x3f12353eu,
	0x3f13dc51u, 0x3f15862bu, 0x3f1732cdu, 0x3f18e239u, 0x3f1a946fu, 0x3f1c4971u, 0x3f1e0141u, 0x3f1fbbdfu,
	0x3f21794eu, 0x3f23398eu, 0x3f24fca0u, 0x3f26c286u, 0x3f288b41u, 0x3f2a56d3u, 0x3f2c253du, 0x3f2df680u,
	0x3f2fca9eu, 0x3f31a197u, 0x3f337b6cu, 0x3f355820u, 0x3f3737b3u, 0x3f391a26u, 0x3f3aff7cu, 0x3f3ce7b5u,
	0x3f3ed2d2u, 0x3f40c0d4u, 0x3f42b1beu, 0x3f44a590u, 0x3f469c4bu, 0x3f4895f1u, 0x3f4a9282u, 0x3f4c9201u,
	0x3f4e946eu, 0x3f5099cbu, 0x3f52a218u, 0x3f54ad57u, 0x3f56bb8au, 0x3f58ccb0u, 0x3f5ae0cdu, 0x3f5cf7e0u,
	0x3f5f11ecu, 0x3f612eeeu, 0x3f634eefu, 0x3f6571e9u, 0x3f6797e3u, 0x3f69c0d6u, 0x3f6beccdu, 0x3f6e1bbfu,
	0x3f704db8u, 0x3f7282afu, 0x3f74baaeu, 0x3f76f5aeu, 0x3f7933b9u, 0x3f7b74c6u, 0x3f7db8e0u, 0x3f800000u
};

constexpr uint32 LinearToSrgbThresholdBits[256] = {
	0x00000000u, 0x391f22b3u, 0x39eeb40eu, 0x3a46eb61u, 0x3a8b3e5du, 0x3ab3070bu, 0x3adacfb7u, 0x3b014c32u,
	0x3b153089u, 0x3b2914dfu, 0x3b3cf936u, 0x3b50f2d1u, 0x3b65fb9au, 0x3b7c3404u, 0x3b89d060u, 0x3b962333u,
	0x3ba314beu, 0x3bb0a731u, 0x3bbedcb6u, 0x3bcdb76cu, 0x3bdd3966u, 0x3bed64aeu, 0x3bfe3b44u, 0x3c07df90u,
	0x3c10f919u, 0x3c1a6b32u, 0x3c2436c7u, 0x3c2e5cc7u, 0x3c38de19u, 0x3c43bba3u, 0x3c4ef646u, 0x3c5a8ee2u,
	0x3c668654u, 0x3c72dd73u, 0x3c7f9512u, 0x3c865703u, 0x3c8d1490u, 0x3c940396u, 0x3c9b247cu, 0x3ca277a8u,
	0x3ca9fd79u, 0x3cb1b654u, 0x3cb9a299u, 0x3cc1c2a9u, 0x3cca16e3u, 0x3cd29fa4u, 0x3cdb5d4du, 0x3ce45034u,
	0x3ced78b6u, 0x3cf6d72fu, 0x3d0035fcu, 0x3d051bb6u, 0x3d0a1ceeu, 0x3d0f39d1u, 0x3d14728au, 0x3d19c745u,
	0x3d1f382bu, 0x3d24c56au, 0x3d2a6f24u, 0x3d303586u, 0x3d3618b9u, 0x3d3c18e6u, 0x3d423634u, 0x3d4870cbu,
	0x3d4ec8d3u, 0x3d553e74u, 0x3d5bd1d3u, 0x3d628319u, 0x3d69526au, 0x3d703feeu, 0x3d774bceu, 0x3d7e7627u,
	0x3d82df92u, 0x3d869374u, 0x3d8a56ccu, 0x3d8e29adu, 0x3d920c28u, 0x3d95fe50u, 0x3d9a0036u, 0x3d9e11ecu,
	0x3da23384u, 0x3da66510u, 0x3daaa6a0u, 0x3daef847u, 0x3db35a17u, 0x3db7cc1du, 0x3dbc4e6cu, 0x3dc0e116u,
	0x3dc5842au, 0x3dca37bau, 0x3dcefbd7u, 0x3dd3d090u, 0x3dd8b5f6u, 0x3dddac19u, 0x3de2b30au, 0x3de7cad9u,
	0x3decf395u, 0x3df22d4fu, 0x3df7781au, 0x3dfcd3feu, 0x3e012088u, 0x3e03dfafu, 0x3e06a77cu, 0x3e0977f7u,
	0x3e0c5127u, 0x3e0f3314u, 0x3e121dc6u, 0x3e151144u, 0x3e180d95u, 0x3e1b12c2u, 0x3e1e20d1u, 0x3e2137cbu,
	0x3e2457b7u, 0x3e27809au, 0x3e2ab27cu, 0x3e2ded67u, 0x3e313160u, 0x3e347e6fu, 0x3e37d49du, 0x3e3b33edu,
	0x3e3e9c68u, 0x3e420e14u, 0x3e4588fau, 0x3e490d21u, 0x3e4c9a8fu, 0x3e50314bu, 0x3e53d15cu, 0x3e577ac9u,
	0x3e5b2d99u, 0x3e5ee9d2u, 0x3e62af7cu, 0x3e667e9du, 0x3e6a5740u, 0x3e6e3963u, 0x3e722512u, 0x3e761a53u,
	0x3e7a192du, 0x3e7e21a6u, 0x3e8119e2u, 0x3e8327c8u, 0x3e853a87u, 0x3e875222u, 0x3e896e9eu, 0x3e8b8ffcu,
	0x3e8db641u, 0x3e8fe170u, 0x3e92118bu, 0x3e944696u, 0x3e968094u, 0x3e98bf89u, 0x3e9b0377u, 0x3e9d4c61u,
	0x3e9f9a4bu, 0x3ea1ed38u, 0x3ea4452au, 0x3ea6a225u, 0x3ea9042du, 0x3eab6b43u, 0x3eadd76bu, 0x3eb048a9u,
	0x3eb2bf01u, 0x3eb53a72u, 0x3eb7bb01u, 0x3eba40b2u, 0x3ebccb86u, 0x3ebf5b82u, 0x3ec1f0a7u, 0x3ec48afau,
	0x3ec72a7du, 0x3ec9cf32u, 0x3ecc791eu, 0x3ecf2842u, 0x3ed1dca2u, 0x3ed49641u, 0x3ed75521u, 0x3eda1945u,
	0x3edce2b1u, 0x3edfb167u, 0x3ee2856au, 0x3ee55ebcu, 0x3ee83d62u, 0x3eeb215cu, 0x3eee0aafu, 0x3ef0f95du,
	0x3ef3ed69u, 0x3ef6e6d6u, 0x3ef9e5a6u, 0x3efce9e0u, 0x3efff37fu, 0x3f018145u, 0x3f030b82u, 0x3f049878u,
	0x3f062827u, 0x3f07ba92u, 0x3f094fbau, 0x3f0ae79fu, 0x3f0c8244u, 0x3f0e1faau, 0x3f0fbfd2u, 0x3f1162beu,
	0x3f13086eu, 0x3f14b0e4u, 0x3f165c22u, 0x3f180a29u, 0x3f19baf9u, 0x3f1b6e95u, 0x3f1d24feu, 0x3f1ede35u,
	0x3f209a3bu, 0x3f225912u, 0x3f241abbu, 0x3f25df37u, 0x3f27a688u, 0x3f2970aeu, 0x3f2b3dacu, 0x3f2d0d84u,
	0x3f2ee033u, 0x3f30b5beu, 0x3f328e25u, 0x3f346969u, 0x3f36478cu, 0x3f38288fu, 0x3f3a0c73u, 0x3f3bf33au,
	0x3f3ddce5u, 0x3f3fc975u, 0x3f41b8ebu, 0x3f43ab48u, 0x3f45a08fu, 0x3f4798bfu, 0x3f4993dau, 0x3f4b91e2u,
	0x3f4d92d8u, 0x3f4f96bdu, 0x3f519d91u, 0x3f53a758u, 0x3f55b410u, 0x3f57c3bdu, 0x3f59d65eu, 0x3f5bebf6u,
	0x3f5e0485u, 0x3f60200du, 0x3f623e91u, 0x3f64600bu, 0x3f668486u, 0x3f68abfau, 0x3f6ad671u, 0x3f6d03e3u,
	0x3f6f345bu, 0x3f7167d0u, 0x3f739e4du, 0x3f75d7cau, 0x3f781452u, 0x3f7a53dbu, 0x3f7c9671u, 0x3f7edc0eu
};

constexpr std::array<float, 256> FloatsOf (const uint32 (&Bits)[256]) noexcept
{
	std::array<float, 256> floats {};
	for (size_t i = 0u; i < floats.size(); ++i)
	{
		floats[i] = std::bit_cast<float>(Bits[i]);
	}
	return floats;
}

constexpr std::array<float, 256> SrgbToLinear = FloatsOf(SrgbToLinearBits);
constexpr std::array<float, 256> LinearToSrgbThresholds = FloatsOf(LinearToSrgbThresholdBits);
static_assert(
	SrgbToLinear[0] == 0.0f && SrgbToLinear[255] == 1.0f && std::is_sorted(SrgbToLinear.begin(), SrgbToLinear.end()));
static_assert(
	LinearToSrgbThresholds[0] == 0.0f && LinearToSrgbThresholds[255] < 1.0f
		&& std::adjacent_find(LinearToSrgbThresholds.begin(), LinearToSrgbThresholds.end(), std::greater_equal<float>())
			== LinearToSrgbThresholds.end(),
	"the thresholds rise strictly: every byte has floats of its own");

// The images DecodeTextureImage was called for (GetImagesDecodedCount; decision 31's "images decoded"): one relaxed
// increment per call, never read by a decode. Exempt from the pipeline lint's mutable-global gate by this name.
std::atomic<uint64> ImagesDecoded { 0u };

// The runtime's LinearToSrgb8 before M8, as the largest byte whose threshold Linear reaches. Outside [0, 1] it agrees too:
// below 0 and NaN reach no threshold but byte 0's (the old clamp kept a NaN, whose conversion gave 0), above 1 all of them.
uint8 LinearToSrgb8 (float Linear) noexcept
{
	uint32 byte = 0u;
	for (uint32 step = 128u; step != 0u; step >>= 1u)
	{
		if (Linear >= LinearToSrgbThresholds[byte + step])
		{
			byte += step;
		}
	}
	return static_cast<uint8>(byte);
}

uint8 ToUnorm8 (float V) noexcept
{
	return static_cast<uint8>(std::clamp(V * 255.0f + 0.5f, 0.0f, 255.0f));
}

// The runtime's 2x2 box downsample before M8 (odd sizes clamp the last row and column): colour is filtered in linear
// space, normal maps are averaged as vectors and renormalised (a zero average becomes (0, 0, 1)), alpha is filtered
// linearly. The same float operations in the same order, so the same bytes.
void Downsample (
	const uint8* Src,
	uint32 SrcW,
	uint32 SrcH,
	uint8* Dst,
	uint32 DstW,
	uint32 DstH,
	ETextureColorSpace Space) noexcept
{
	for (uint32 y = 0; y < DstH; ++y)
	{
		for (uint32 x = 0; x < DstW; ++x)
		{
			float acc[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			for (uint32 dy = 0; dy < 2; ++dy)
			{
				const uint32 sy = (std::min)(y * 2u + dy, SrcH - 1u);
				for (uint32 dx = 0; dx < 2; ++dx)
				{
					const uint32 sx = (std::min)(x * 2u + dx, SrcW - 1u);
					const uint8* p = Src + (static_cast<size_t>(sy) * SrcW + sx) * 4u;
					if (Space == ETextureColorSpace::Srgb)
					{
						acc[0] += SrgbToLinear[p[0]];
						acc[1] += SrgbToLinear[p[1]];
						acc[2] += SrgbToLinear[p[2]];
					}
					else if (Space == ETextureColorSpace::Normal)
					{
						acc[0] += p[0] / 127.5f - 1.0f;
						acc[1] += p[1] / 127.5f - 1.0f;
						acc[2] += p[2] / 127.5f - 1.0f;
					}
					else
					{
						acc[0] += p[0] / 255.0f;
						acc[1] += p[1] / 255.0f;
						acc[2] += p[2] / 255.0f;
					}
					acc[3] += p[3] / 255.0f;
				}
			}
			uint8* o = Dst + (static_cast<size_t>(y) * DstW + x) * 4u;
			if (Space == ETextureColorSpace::Srgb)
			{
				o[0] = LinearToSrgb8(acc[0] * 0.25f);
				o[1] = LinearToSrgb8(acc[1] * 0.25f);
				o[2] = LinearToSrgb8(acc[2] * 0.25f);
			}
			else if (Space == ETextureColorSpace::Normal)
			{
				float nx = acc[0] * 0.25f, ny = acc[1] * 0.25f, nz = acc[2] * 0.25f;
				const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
				if (len > 1e-6f)
				{
					nx /= len;
					ny /= len;
					nz /= len;
				}
				else
				{
					nx = 0.0f;
					ny = 0.0f;
					nz = 1.0f;
				}
				o[0] = ToUnorm8(nx * 0.5f + 0.5f);
				o[1] = ToUnorm8(ny * 0.5f + 0.5f);
				o[2] = ToUnorm8(nz * 0.5f + 0.5f);
			}
			else
			{
				o[0] = ToUnorm8(acc[0] * 0.25f);
				o[1] = ToUnorm8(acc[1] * 0.25f);
				o[2] = ToUnorm8(acc[2] * 0.25f);
			}
			o[3] = ToUnorm8(acc[3] * 0.25f);
		}
	}
}
}


bool CheckPngChunks (std::span<const uint8> Bytes, EPngWalk Walk, FString& Error)
{
	bool bMoreMayPass = false;
	return CheckPngChunks(Bytes, Bytes.size(), Walk, Error, bMoreMayPass);
}

bool CheckPngChunks (
	std::span<const uint8> Bytes,
	uint64 FileBytes,
	EPngWalk Walk,
	FString& Error,
	bool& OutMoreMayPass)
{
	OutMoreMayPass = false;
	const uint64 whole = std::max<uint64>(FileBytes, Bytes.size());
	static constexpr uint8 Signature[] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	if (Bytes.size() < std::size(Signature) || !std::equal(std::begin(Signature), std::end(Signature), Bytes.begin()))
	{
		return true;
	}
	const auto readBigEndian = [&] (size_t Offset)
	{
		return static_cast<uint32>(Bytes[Offset]) << 24u | static_cast<uint32>(Bytes[Offset + 1u]) << 16u
			| static_cast<uint32>(Bytes[Offset + 2u]) << 8u | static_cast<uint32>(Bytes[Offset + 3u]);
	};
	constexpr auto type = [] (const char (&Name)[5])
	{
		return static_cast<uint32>(static_cast<uint8>(Name[0])) << 24u
			| static_cast<uint32>(static_cast<uint8>(Name[1])) << 16u
			| static_cast<uint32>(static_cast<uint8>(Name[2])) << 8u | static_cast<uint32>(static_cast<uint8>(Name[3]));
	};
	// A chunk's name for a message: its four bytes, one that is no printable character as \xNN.
	const auto describe = [&] (size_t Offset)
	{
		FString name;
		for (size_t i = Offset; i < Offset + 4u; ++i)
		{
			name += Bytes[i] > 0x20u && Bytes[i] < 0x7Fu
				? FString::Format("{}", static_cast<char>(Bytes[i]))
				: FString::Format("\\x{:02x}", Bytes[i]);
		}
		return name;
	};
	constexpr size_t HeaderBytes = 8u;   // the length, the type
	constexpr size_t CrcBytes = 4u;
	constexpr uint32 AncillaryBit = 1u << 29u;   // the name's first letter in lower case: a decoder may ignore the chunk
	size_t at = std::size(Signature);
	while (at <= Bytes.size() && Bytes.size() - at >= HeaderBytes)
	{
		const uint32 length = readBigEndian(at);
		const uint32 name = readBigEndian(at + 4u);
		// Where the walk ends. A whole PNG's last four bytes, IEND's CRC, may be missing: stb never asks for them.
		if (name == type("IEND") || (Walk == EPngWalk::Header && (name == type("IDAT") || name == type("tRNS"))))
		{
			return true;
		}
		const uint64 left = whole - at - HeaderBytes;
		if (length > left)
		{
			Error = FString::Format(
				"PNG chunk `{}` at byte {} says {} bytes, {} are left", describe(at + 4u), at, length, left);
			return false;
		}
		// The critical chunks stb_image reads (stbi__parse_png_file), CgBI (Apple's variant) among them.
		if ((name & AncillaryBit) == 0u && name != type("IHDR") && name != type("PLTE") && name != type("IDAT")
			&& name != type("CgBI"))
		{
			Error = FString::Format(
				"PNG chunk `{}` at byte {} is critical and unknown, so the image cannot be decoded", describe(at + 4u),
				at);
			return false;
		}
		at += HeaderBytes + length + CrcBytes;
	}
	const FStringView last = Walk == EPngWalk::Header ? FStringView("first IDAT") : FStringView("IEND");
	OutMoreMayPass = whole > Bytes.size() && at < whole && whole - at >= HeaderBytes;
	Error = OutMoreMayPass
		? FString::Format("the PNG's {} chunk is not in its first {} of {} bytes", last, Bytes.size(), whole)
		: FString::Format("the PNG ends after {} bytes, before its {} chunk", whole, last);
	return false;
}

bool DecodeTextureImage (std::span<const uint8> FileBytes, STextureImage& Out, FString& Error, bool* bOutUnsupported)
{
	Out = STextureImage {};
	if (bOutUnsupported != nullptr)
	{
		*bOutUnsupported = false;
	}
	// Every call counts, a failed one too: the count is the evidence that a run decoded nothing.
	ImagesDecoded.fetch_add(1u, std::memory_order_relaxed);
	// A Photoshop file: its composite through the engine's reader (decision 9), whatever its size.
	if (FileBytes.size() >= 4u && FileBytes[0] == '8' && FileBytes[1] == 'B' && FileBytes[2] == 'P'
		&& FileBytes[3] == 'S')
	{
		FString why;
		if (!DecodePsdComposite(FileBytes, Out, why, bOutUnsupported))
		{
			Error = FString::Format("the PSD's composite cannot be read: {}", why);
			return false;
		}
		return true;
	}
	if (FileBytes.empty() || FileBytes.size() > static_cast<size_t>(INT_MAX))
	{
		Error = FString::Format("stb_image cannot decode {} bytes: it reads 1 to {}", FileBytes.size(), INT_MAX);
		return false;
	}
	if (!CheckPngChunks(FileBytes, EPngWalk::Image, Error))
	{
		return false;
	}
	int width = 0;
	int height = 0;
	int channels = 0;
	stbi_uc* pixels =
		stbi_load_from_memory(FileBytes.data(), static_cast<int>(FileBytes.size()), &width, &height, &channels, 4);
	if (pixels == nullptr || width <= 0 || height <= 0)
	{
		const char* reason = stbi_failure_reason();
		Error = FString::Format(
			"stb_image cannot decode the image: {}",
			reason != nullptr ? FStringView(reason) : FStringView("no reason given"));
		stbi_image_free(pixels);
		return false;
	}
	Out.Width = static_cast<uint32>(width);
	Out.Height = static_cast<uint32>(height);
	Out.Texels.assign(pixels, pixels + static_cast<size_t>(width) * static_cast<size_t>(height) * TextureBytesPerTexel);
	stbi_image_free(pixels);
	return true;
}

bool BuildTextureMips (
	const STextureImage& Image,
	ETextureColorSpace Space,
	const STextureMipOptions& Options,
	STextureMips& Out)
{
	Out = STextureMips {};
	if (Image.Width == 0u || Image.Height == 0u
		|| Image.Texels.size()
			!= static_cast<size_t>(Image.Width) * static_cast<size_t>(Image.Height) * TextureBytesPerTexel)
	{
		return false;
	}

	// The full chain, as long as the runtime made it: min(ComputeTextureMipCount, MaxTextureMips).
	const uint32 mipCount = (std::min)(ComputeTextureMipCount(Image.Width, Image.Height), MaxTextureMips);
	std::vector<std::vector<uint8>> mips(mipCount);
	mips[0] = Image.Texels;
	uint32 w = Image.Width;
	uint32 h = Image.Height;
	for (uint32 mip = 1; mip < mipCount; ++mip)
	{
		const uint32 nw = (std::max)(1u, w / 2u);
		const uint32 nh = (std::max)(1u, h / 2u);
		mips[mip].resize(static_cast<size_t>(nw) * nh * 4u);
		Downsample(mips[mip - 1].data(), w, h, mips[mip].data(), nw, nh, Space);
		w = nw;
		h = nh;
	}

	// The mean colour: the chain's last mip (its 1x1 mip, unless MaxTextureMips cut a longer chain: then that mip's first
	// texel, as the runtime read it), in the filtering space - Srgb through the table, Linear and Normal raw / 255.
	const uint8* top = mips.back().data();
	if (Space == ETextureColorSpace::Srgb)
	{
		Out.MeanColor[0] = SrgbToLinear[top[0]];
		Out.MeanColor[1] = SrgbToLinear[top[1]];
		Out.MeanColor[2] = SrgbToLinear[top[2]];
	}
	else
	{
		Out.MeanColor[0] = top[0] / 255.0f;
		Out.MeanColor[1] = top[1] / 255.0f;
		Out.MeanColor[2] = top[2] / 255.0f;
	}
	Out.MeanColor[3] = top[3] / 255.0f;

	// The settings' cut (decision 22), after the mean, which is always the full chain's: MaxSize drops whole top mips until
	// mip 0 fits on both axes (the chain's last mip stays, whatever it measures); Mips: None keeps mip 0 alone.
	uint32 first = 0u;
	uint32 firstWidth = Image.Width;
	uint32 firstHeight = Image.Height;
	while (Options.MaxSize > 0u && first + 1u < mipCount
		&& (firstWidth > Options.MaxSize || firstHeight > Options.MaxSize))
	{
		++first;
		firstWidth = (std::max)(1u, firstWidth / 2u);
		firstHeight = (std::max)(1u, firstHeight / 2u);
	}
	const uint32 kept = Options.bMips ? mipCount - first : 1u;
	Out.Width = firstWidth;
	Out.Height = firstHeight;
	Out.Mips.reserve(kept);
	for (uint32 mip = first; mip < first + kept; ++mip)
	{
		Out.Mips.push_back(std::move(mips[mip]));
	}
	return true;
}

uint64 GetImagesDecodedCount () noexcept
{
	return ImagesDecoded.load(std::memory_order_relaxed);
}

// TextureKernelTest's seams of the sRGB table, in every configuration (the kernel's tests run in Release too). They are
// declared here and in the test, not in TextureKernel.h, which is an S0 header: K8a's result asks for them there.
FRT_CORE_API uint8 LinearToSrgb8ForTest (float Linear) noexcept;
FRT_CORE_API float GetLinearToSrgbThresholdForTest (uint8 Byte) noexcept;

uint8 LinearToSrgb8ForTest (float Linear) noexcept
{
	return LinearToSrgb8(Linear);
}

float GetLinearToSrgbThresholdForTest (uint8 Byte) noexcept
{
	return LinearToSrgbThresholds[Byte];
}
}
