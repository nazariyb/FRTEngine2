#pragma once

#include <DirectXMath.h>

#include <memory>
#include <span>
#include <vector>

#include "BuildConfig.h"
#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Types/TextureType.h"
#include "Containers/String.h"
#include "Graphics/Render/TextureAsset.h"


namespace frt::assets
{
class CIoDispatcher;
struct SGpuResidencyDesc;
}


namespace frt::platform
{
struct SNativeFence;
}


namespace frt::graphics
{
class CRenderContext;
}


namespace frt::graphics::rhi
{
class CDevice;
class IGpuBackend;
}


namespace frt::graphics
{
// What ITextureDeviceOps::Create makes (decision 6): an RGBA8 typeless texture of MipCount mips in COMMON, with an SRV of
// SRGBA8 for Srgb and RGBA8 otherwise, named DebugName (the texture's mount path).
struct STextureCreateDesc
{
	uint32 Width = 0u;
	uint32 Height = 0u;
	uint32 MipCount = 1u;
	assets::ETextureColorSpace ColorSpace = assets::ETextureColorSpace::Srgb;
	assets::ETextureFormat Format = assets::ETextureFormat::Rgba8Unorm;
	FStringView DebugName;
};


// One texture on the device side: the device ops' own index, its SRV's bindless index and its native resource for I/O
// (what SIoRead::NativeResource takes). A failed Create gives Srv rhi::InvalidDescriptorIndex and NativeForIo null.
struct STextureGpu
{
	uint32 Index = ~0u;
	uint32 Srv = ~0u;
	void* NativeForIo = nullptr;
};


/**
 * The pool's device side (decision 5), in FRT types only, so Core-Test proves the pool over a fake
 * (Core-Test/Graphics/FakeTextureDevice.h) without a GPU. The nvrhi implementation lives in GpuTexturePool.cpp. Main thread,
 * inside the GPU tick (CRenderContext is the frame's).
 */
class ITextureDeviceOps
{
public:
	virtual ~ITextureDeviceOps () = default;
	// The texture in COMMON with its SRV, and its native resource through IGpuBackend::GetNativeTextureForIo: the one
	// creation point, which M9a's placement parameter changes (port brief Q20).
	[[nodiscard]] virtual STextureGpu Create (const STextureCreateDesc& Desc) = 0;
	// The external wait on Fence (appended to Render's ExternalWaits) and the transition to ShaderResource through Render's
	// CBarrierBatch, as one operation: one is never done without the other.
	virtual void Publish (STextureGpu Texture, const platform::SNativeFence& Fence, CRenderContext& Render) = 0;
	// CDevice::Destroy or DeferRelease: its bindless slot is reused once the GPU is done with it.
	virtual void Release (STextureGpu Texture) = 0;
};


/**
 * The GpuTextures pool (AssetManager-Design §8.5-§8.7, §8.9, §9.1; M8 decisions 3, 5-9, 12, 13, 16, 18, 19; pieces S0b and
 * R8a): the renderer's residency pool of textures, keyed by the owner slot's HAsset, which replaces CTextureManager. The
 * texture asset type admits each finalized texture's mip table and bulk blocks; the GPU tick (at Textures.Update's place in
 * CGpuScene::Update) creates each queued texture's resource in COMMON in issue order under the upload budget, has the I/O
 * dispatcher write its chunks from memory (CIoDispatcher::IssueGpuWrites: one batch a tick, one group a texture), and
 * publishes in issue order once the backend reported the batch (its fence reached): the external wait and the transition
 * through ITextureDeviceOps::Publish, then the SRV, the mean colour and the residency epoch; the texture's bulk blocks are
 * freed when its write reports. The streamable manager evicts its Cached textures and holds requests while it is over
 * budget (decision 49). Owned by CGpuScene; registered, attached and installed by CRenderer::AttachAssets. Main thread.
 *
 * S0b declares it; R8a implements it (GpuTexturePool.cpp), its state behind one pointer.
 */
class FRT_CORE_API CGpuTexturePool final : public assets::ITexturePool
{
public:
	CGpuTexturePool ();
	virtual ~CGpuTexturePool () override;
	CGpuTexturePool (const CGpuTexturePool&) = delete;
	CGpuTexturePool& operator= (const CGpuTexturePool&) = delete;

	// The renderer's device side: the nvrhi device ops over Device and Backend (CGpuScene::Initialize).
	void Initialize (rhi::CDevice& Device, rhi::IGpuBackend& Backend);
	// Another device side (Core-Test's fake, in every configuration): DeviceOps outlives the pool's use of it.
	void Initialize (ITextureDeviceOps& DeviceOps);
	// The manager's dispatcher and GPU settings (decision 35), at CRenderer::AttachAssets once the pool is registered.
	void Attach (assets::CIoDispatcher& Dispatcher, const assets::SGpuResidencyDesc& Desc);
	// Releases every resource and forgets every texture; Initialize again before any other use.
	void Shutdown ();

	// ---- assets::IResidencyPool ----
	[[nodiscard]] virtual FStringLiteral GetName () const override;   // "GpuTextures"
	[[nodiscard]] virtual uint64 GetBudgetBytes () const override;
	[[nodiscard]] virtual uint64 GetResidentBytes () const override;
	virtual void TickCpu (const assets::SResidencyContext& Context) override;
	virtual void TickGpu (const assets::SResidencyContext& Context, CRenderContext& Render) override;
	virtual uint64 Trim (uint64 BytesToFree, assets::ETrimReason Reason) override;
	[[nodiscard]] virtual bool IsIdle () const override;
	// False from a failed write of Owner's texture (from its batch's report on, before a tick takes it in), or the cancel of
	// a replacement that had superseded its pending one, until another replacement is admitted (true while that one is on
	// its way, and from its publication on). M9a amendment G4: the reload cutoff then lets a reload of the same bytes retry
	// the upload. A replacement is issued only once its payload took Owner's slot, so a shadow freed unswapped never shows.
	[[nodiscard]] virtual bool IsCopyCurrent (assets::HAsset Owner) const override;

	// ---- assets::ITexturePool ----
	virtual void Admit (
		assets::HAsset Owner,
		assets::SIssueOrder Order,
		const STexture& Desc,
		std::span<const assets::SCookedTextureMip> Mips,
		std::vector<assets::SAssetHeapBlock>&& Bulk) override;
	virtual void Remove (assets::HAsset Owner) override;
	virtual void CancelReplacement (assets::HAsset Owner) override;
	[[nodiscard]] virtual assets::STexturePoolSlotState GetSlotState (assets::HAsset Owner) const override;
	[[nodiscard]] virtual assets::STexturePoolStats GetStats () const override;

	// Owner's SRV once published; rhi::InvalidDescriptorIndex before, and for a null HAsset (decision 10). Dev builds
	// answer a Failed texture with the generated checker's SRV (decision 18).
	[[nodiscard]] uint32 GetSrv (assets::HAsset Owner) const;
	// Owner's mean colour once published; white (1, 1, 1, 1) before, and for a null HAsset (decision 14).
	[[nodiscard]] DirectX::XMFLOAT4 GetAverageColor (assets::HAsset Owner) const;
	// Moves with every publication, replacement and removal of a published resource, and in dev builds when a failed
	// texture starts answering the checker (decision 18); not with a claim released to Cached (decision 13).
	[[nodiscard]] uint64 GetResidencyEpoch () const;
	// The publications since the last call (a tick that published anything dirties the material table, decision 13).
	[[nodiscard]] uint32 TakePublishedCount ();
	// Detach (decision 16): drops queued writes, waits for issued batches (at most TimeoutSeconds) and refuses Admit until
	// the pool is unregistered. True when nothing is left in flight.
	bool DrainForDetach (double TimeoutSeconds);
	// Releases every resource through Destroy or DeferRelease (after DrainForDetach).
	void ReleaseAll ();

#if FRT_WITH_DEV_TOOLS
	// The smoke's and the tests' budget pressure (decision 33): Bytes replaces the budget; 0 restores the configured one.
	void SetBudgetBytesForTest (uint64 Bytes);
	// Owner's published texture read back from the GPU, its mips' tight rows concatenated (decision 46). False when it is
	// not published or the readback failed.
	bool ReadBackTight (assets::HAsset Owner, std::vector<uint8>& Out);
#endif

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
