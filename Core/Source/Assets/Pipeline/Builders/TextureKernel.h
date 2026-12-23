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
 *   stbi_load_from_memory, 4 channels - the same decoder as the runtime's stbi_load_from_file - a PNG only once
 *   CheckPngChunks passed it.
 * False with Error saying why; then *bOutUnsupported (when given) says whether the image is one the decoders refuse by design
 * - a PSD composite CheckPsdSupported refuses, which the Texture builder reports as IMP011 - rather than a damaged one.
 */
[[nodiscard]] FRT_CORE_API bool DecodeTextureImage (std::span<const uint8> FileBytes, STextureImage& Out, FString& Error, bool* bOutUnsupported = nullptr);

// How far CheckPngChunks walks: as far as the stb call it stands before does.
enum class EPngWalk : uint8
{
	Header,   // stbi_info_from_memory: to the chunk that ends its scan (the first tRNS or IDAT)
	Image,    // stbi_load_from_memory: to IEND
};

/**
 * Whether stb_image may see Bytes: true for anything but a PNG, and for a PNG whose chunks lie inside Bytes as far as Walk
 * goes. False with Error (`PNG chunk ... at byte n says m bytes, k are left`) for a chunk that claims more bytes than are
 * left - stb allocates what an IDAT claims, up to 1 GiB, before it reads, and steps past the end of any other - for bytes that
 * end before the chunk the walk is after, and for a critical chunk stb does not know, whose name stb would write into one
 * static string that every thread reads. Only files stb refuses too, so no image that decodes is lost: a chunk's CRC and
 * whatever follows IEND are not looked at, and what a chunk holds is stb's to judge. So the IHDR's dimensions still say how
 * much stb allocates for the texels, bounded by its own cap (1 << 24 a side, 1 GiB in all). Core's own; pure, any thread.
 *
 * Bytes may be a file's start: FileBytes is then the file's size, more than Bytes', and a chunk's length is held against what
 * the file has left. OutMoreMayPass says whether a longer start could pass, so whether reading on makes sense: the walk ran
 * out of Bytes and not of the file. Any other failure is the file's, however much of it was read.
 */
[[nodiscard]] bool CheckPngChunks (std::span<const uint8> Bytes, uint64 FileBytes, EPngWalk Walk, FString& Error, bool& OutMoreMayPass);
// The same of a whole file.
[[nodiscard]] bool CheckPngChunks (std::span<const uint8> Bytes, EPngWalk Walk, FString& Error);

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
