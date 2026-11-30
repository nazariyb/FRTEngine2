#include "Graphics/Render/Scene/GpuTexturePool.h"

#include "Graphics/Render/RHI/RHIConstants.h"


// The GpuTextures pool (GpuTexturePool.h; M8 decisions 3, 5-9, 12, 13, 16, 18, 19). S0b's stub of R8a's file: the pool
// holds nothing and publishes nothing; Admit frees what it is given ("arrives with R8a"). Nothing installs or registers
// it before R8a and R8b.
namespace frt::graphics
{
struct CGpuTexturePool::SImpl
{
};

CGpuTexturePool::CGpuTexturePool ()
	: Impl(std::make_unique<SImpl>())
{
}

CGpuTexturePool::~CGpuTexturePool () = default;

void CGpuTexturePool::Initialize (rhi::CDevice& /*Device*/, rhi::IGpuBackend& /*Backend*/) {}
void CGpuTexturePool::Initialize (ITextureDeviceOps& /*DeviceOps*/) {}
void CGpuTexturePool::Attach (assets::CIoDispatcher& /*Dispatcher*/, const assets::SGpuResidencyDesc& /*Desc*/) {}
void CGpuTexturePool::Shutdown () {}

FStringLiteral CGpuTexturePool::GetName () const { return "GpuTextures"; }
uint64 CGpuTexturePool::GetBudgetBytes () const { return 0u; }
uint64 CGpuTexturePool::GetResidentBytes () const { return 0u; }
void CGpuTexturePool::TickCpu (const assets::SResidencyContext& /*Context*/) {}
void CGpuTexturePool::TickGpu (const assets::SResidencyContext& /*Context*/, CRenderContext& /*Render*/) {}
uint64 CGpuTexturePool::Trim (uint64 /*BytesToFree*/, assets::ETrimReason /*Reason*/) { return 0u; }
bool CGpuTexturePool::IsIdle () const { return true; }

// The GPU upload of textures arrives with R8a: the blocks are freed at once and nothing is queued.
void CGpuTexturePool::Admit (assets::HAsset /*Owner*/, assets::SIssueOrder /*Order*/, const STexture& /*Desc*/,
	std::span<const assets::SCookedTextureMip> /*Mips*/, std::vector<assets::SAssetHeapBlock>&& Bulk)
{
	Bulk.clear();
}

void CGpuTexturePool::Remove (assets::HAsset /*Owner*/) {}
void CGpuTexturePool::CancelReplacement (assets::HAsset /*Owner*/) {}
assets::STexturePoolSlotState CGpuTexturePool::GetSlotState (assets::HAsset /*Owner*/) const { return {}; }
assets::STexturePoolStats CGpuTexturePool::GetStats () const { return {}; }

uint32 CGpuTexturePool::GetSrv (assets::HAsset /*Owner*/) const { return rhi::InvalidDescriptorIndex; }
DirectX::XMFLOAT4 CGpuTexturePool::GetAverageColor (assets::HAsset /*Owner*/) const { return { 1.0f, 1.0f, 1.0f, 1.0f }; }
uint64 CGpuTexturePool::GetResidencyEpoch () const { return 0u; }
uint32 CGpuTexturePool::TakePublishedCount () { return 0u; }
bool CGpuTexturePool::DrainForDetach (double /*TimeoutSeconds*/) { return true; }
void CGpuTexturePool::ReleaseAll () {}

#if FRT_WITH_DEV_TOOLS
void CGpuTexturePool::SetBudgetBytesForTest (uint64 /*Bytes*/) {}
bool CGpuTexturePool::ReadBackTight (assets::HAsset /*Owner*/, std::vector<uint8>& Out)
{
	Out.clear();
	return false;
}
#endif
}
