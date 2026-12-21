#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Types/TextureTypes.h"
#include "Containers/String.h"


/**
 * The texture kernel (AssetManager-Design §7.3, §7.7, §14.2 "pure kernel first"; M8 decisions 20, 22; pieces S0b and K8):
 * the one image decoder (stb_image, from memory; since M9c a PSD's composite through PsdKernel.h) and the one mip filter of
 * the engine, pure - spans in, std::vector out, no
 * TArray, TRefShared, file access, std::filesystem or paths:: - so the Texture builder (TextureBuilder.h) and, until R8b,
 * CTextureManager::Decode make the same bytes. Rule 2 (no CRT transcendental on an output path) is met bit-exactly: the
 * sRGB conversions are committed tables. Any thread; compiled into every configuration (decision 20), called in dev hosts
 * and AssetTool only once the switch is in.
 *
 * S0b declares it; K8 implements it (TextureKernel.cpp).
 */
namespace frt::assets
{
// A decoded image: Width x Height RGBA8 texels, rows top to bottom, no padding.
struct STextureImage
{
	uint32 Width = 0u;
	uint32 Height = 0u;
	std::vector<uint8> Texels;   // Width * Height * 4 bytes
};

// What BuildTextureMips keeps of the full box chain (decision 22): the resolved `MaxSize` and `Mips` settings.
struct STextureMipOptions
{
	uint32 MaxSize = 0u;    // > 0: whole top mips dropped until mip 0 fits MaxSize on both axes (no resize filter); 0: all
	bool bMips = true;      // false (`Mips: None`): mip 0 alone
};

// The kept mips, tight RGBA8 (mip k: Width_k x Height_k x 4 bytes), and the mean colour of the full chain's 1x1 mip.
struct STextureMips
{
	uint32 Width = 0u;                    // the first kept mip's
	uint32 Height = 0u;
	std::vector<std::vector<uint8>> Mips;
	float MeanColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };   // Srgb: through the sRGB table; Linear and Normal: raw / 255
};

/**
 * Decodes FileBytes to RGBA8 and counts it (GetImagesDecodedCount), one decoder per format (M9c decision 9):
 * - bytes starting with `8BPS` (a Photoshop file, the Texture.Psd importer's) through the engine's PSD composite reader,
 *   DecodePsdComposite (PsdKernel.h); stb_image's PSD path is compiled out (STBI_NO_PSD);
 * - everything else (PNG, JPEG, TGA, BMP: what the Texture importer claims, and a Krita file's merged PNG) through stb_image's
 *   stbi_load_from_memory, 4 channels - the same decoder as the runtime's stbi_load_from_file.
 * False with Error saying why; then *bOutUnsupported (when given) says whether the image is one the decoders refuse by design
 * - a PSD composite CheckPsdSupported refuses, which the Texture builder reports as IMP011 - rather than a damaged one.
 */
[[nodiscard]] FRT_CORE_API bool DecodeTextureImage (std::span<const uint8> FileBytes, STextureImage& Out, FString& Error, bool* bOutUnsupported = nullptr);

/**
 * The box mip chain of Image in Space (today's Downsample: colour filtered in linear space, normals renormalised, alpha
 * linear; the chain min(ComputeTextureMipCount, MaxTextureMips) long), its mean colour, then Options' cut. False for an
 * empty image.
 */
[[nodiscard]] FRT_CORE_API bool BuildTextureMips (const STextureImage& Image, ETextureColorSpace Space, const STextureMipOptions& Options,
	STextureMips& Out);

// The images DecodeTextureImage has decoded in this process (decision 31's `images decoded`). Any thread.
[[nodiscard]] FRT_CORE_API uint64 GetImagesDecodedCount () noexcept;
}
