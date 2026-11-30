#include "Graphics/Render/RHI/GpuTestSupport.h"

#if FRT_WITH_DEV_TOOLS


// GPU test support's I/O half (RHI/GpuTestSupport.h; M8 decisions 24, 40). S0b's stubs of D8's file: no I/O test device,
// no texture, no readback ("arrives with D8", after its WARP probe).
namespace frt::graphics::rhi::gputest
{
void* GetIoTestDevice (FString* OutError)
{
	if (OutError != nullptr)
	{
		*OutError = FString("the I/O test device arrives with D8");
	}
	return nullptr;
}

bool IsIoTestDeviceHardware ()
{
	return false;
}

struct CIoTestTexture::SImpl
{
};

CIoTestTexture::CIoTestTexture (uint32 /*Width*/, uint32 /*Height*/, uint32 /*MipCount*/)
{
}

CIoTestTexture::~CIoTestTexture () = default;

bool CIoTestTexture::IsValid () const noexcept
{
	return false;
}

void* CIoTestTexture::GetNative () const noexcept
{
	return nullptr;
}

bool CIoTestTexture::ReadBackMip (uint32 /*Mip*/, const platform::SNativeFence& /*Fence*/, std::vector<uint8>& Out, FString* OutError)
{
	Out.clear();
	if (OutError != nullptr)
	{
		*OutError = FString("the I/O test texture's readback arrives with D8");
	}
	return false;
}
}

#endif
