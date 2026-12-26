#pragma once

#include "CoreTypes.h"
#include "Assets/Types/TextureTypes.h"


namespace frt::graphics
{
/**
 * frt.Texture's payload (AssetManager-Design §6.2, §8.5; M8 decision 4; piece S0b): what a texture slot holds once its
 * cooked header is finalized - its size, mips, colour space, format, mean colour and charges. A POD with no GPU object:
 * Ready means CPU-finalized, and whether the texture is on the GPU is the GpuTextures pool's state (assets::ITexturePool,
 * Assets/Types/TextureType.h), asked by the slot's handle. The texture asset type (Assets/Types/TextureType.cpp) makes it
 * in Finalize from the header (Assets/Types/TextureTypes.h); its placeholders, Loading and Failed, are STexture{}.
 *
 * Not module ABI in v9 (decision 1): no game-facing type holds it by value. Game data reaches it only through
 * TSoftAssetRef<graphics::STexture> and TAssetRef<graphics::STexture> (an 8-byte id; Reflect/Builtins.h names it
 * frt.Texture), and v10 (M9a) decides whether game code may Get() it.
 */
struct STexture
{
	uint32 Width = 0u;   // mip 0's
	uint32 Height = 0u;
	uint32 MipCount = 0u;
	assets::ETextureColorSpace ColorSpace = assets::ETextureColorSpace::Srgb;
	assets::ETextureFormat Format = assets::ETextureFormat::Rgba8Unorm;
	float MeanColor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };   // the cooked header's mean colour (white for a placeholder)
	uint64 TightBytes = 0u;                            // the upload budget's charge (decision 7)
	uint64 FootprintBytes = 0u;                        // the GPU budget's charge (decision 8)
};
}
