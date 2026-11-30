#include "Assets/Pipeline/Builders/TextureKernel.h"


// The texture kernel (TextureKernel.h; M8 decision 20). S0b's stub of K8's file: nothing decodes and nothing builds
// ("arrives with K8").
namespace frt::assets
{
bool DecodeTextureImage (std::span<const uint8> /*FileBytes*/, STextureImage& Out, FString& Error)
{
	Out = STextureImage {};
	Error = FString("the texture kernel arrives with K8");
	return false;
}

bool BuildTextureMips (const STextureImage& /*Image*/, ETextureColorSpace /*Space*/, const STextureMipOptions& /*Options*/, STextureMips& Out)
{
	Out = STextureMips {};
	return false;
}

uint64 GetImagesDecodedCount () noexcept
{
	return 0u;
}
}
