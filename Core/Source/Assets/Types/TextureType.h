#pragma once

#include <span>
#include <vector>

#include "Asserts.h"
#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Types/TextureTypes.h"
#include "Graphics/Render/TextureAsset.h"


/**
 * frt.Texture at run time (AssetManager-Design §6.2, §8.5, §8.7, §8.9, §9.1; M8 decisions 4, 7, 8, 13, 16, 19, 31; pieces
 * S0b and R8a): the asset type that loads a cooked texture, and the GPU pool it hands the bytes to.
 *
 * The texture asset type (GetTextureAssetType; frt.Texture's SAssetTypeInfo::Runtime from R8a, Assets/CoreAssetTypes.cpp):
 * Decode (worker) validates the cooked header (Assets/Types/TextureTypes.h) and passes the bulk blocks through; Finalize
 * (main thread) makes the graphics::STexture payload, charges its footprint bytes to the GpuTextures column and hands the
 * header's mip table and the bulk blocks to the installed pool (ITexturePool::Admit under SFinalizeContext::Owner with
 * its IssueOrder), and fails with LOAD001 (dev) or LOAD003 (package), "frt.Texture has no GPU pool in this host", when
 * none is installed; Unload tells the installed pool (Remove, or decision 19's swap and shadow cases) and never touches a
 * device, and does nothing when no pool is installed (the detach already released every resource, decision 16). Its
 * placeholders are graphics::STexture{}: GPU presence is the pool's. Asset-side: no nvrhi, no renderer header but the POD.
 *
 * The pool (decisions 5, 49): the renderer's CGpuTexturePool (Graphics/Render/Scene/GpuTexturePool.h) implements
 * ITexturePool, which is all asset code, the asset stage's exit line and the Loaded assets window see of it. The renderer
 * installs it at CRenderer::AttachAssets and removes it at detach (SetTexturePool); headless hosts install none. Eviction
 * and admission are the streamable manager's, as for CpuData. Main thread only (§8.8): every member, and the installed
 * pointer.
 */
namespace frt::assets
{
class IAssetType;

// The texture asset type: frt.Texture's loader, a stateless singleton (R8a's; until then its Decode refuses).
[[nodiscard]] FRT_CORE_API const IAssetType& GetTextureAssetType () noexcept;


// One texture's state in the pool (the Loaded assets window, tests), by its owner slot.
struct STexturePoolSlotState
{
	bool bQueued = false;      // admitted, waiting for its upload turn (a replacement's too)
	bool bWritten = false;     // its writes issued, not yet published (in flight, or reported and waiting for its turn)
	bool bPublished = false;   // its SRV and mean colour visible to the GPU scene
	bool bFailed = false;      // its writes failed or were refused (decision 18): kept, uncharged, until a replacement publishes
	uint32 Srv = ~0u;          // the published SRV's bindless index; a failed texture's the dev checker's (decision 18); ~0u otherwise
	uint64 Bytes = 0u;         // the footprint bytes it is charged (decision 8)
};


// The pool's figures: decision 31's exit line ("[assets] textures: ..."), and what decision 13's Stats and the Loaded assets
// window read. Counts since the pool was attached unless marked now.
struct STexturePoolStats
{
	uint32 Claimed = 0u;            // distinct textures admitted
	uint32 Published = 0u;          // distinct textures published (a reload's re-publication counts in Replaced)
	uint32 Replaced = 0u;           // replacements published (decision 19)
	uint32 Failed = 0u;             // textures whose writes failed or were refused
	uint32 IssueOrderBreaks = 0u;   // publications whose issue order is below an earlier publication's (always 0)
	uint32 ClaimOrderBreaks = 0u;   // issues whose first-claim order is below an earlier issue's (0 in deterministic mode)
	uint32 ReportTimeouts = 0u;     // deterministic batches not reported within decision 9's 30 s (each logged once)
	uint64 UploadedBytes = 0u;      // tight bytes written
	uint64 PeakStagingBytes = 0u;   // the most bulk bytes waiting for their write at once
	uint32 ResidentCount = 0u;      // now: published textures
	uint64 ResidentBytes = 0u;      // now: their footprint bytes
	uint32 PendingCount = 0u;       // now: admitted and not yet published (queued, written)
	uint64 StagingBytes = 0u;       // now: bulk bytes held for writes not yet reported (0 at idle)
};


/**
 * The GpuTextures pool as asset code sees it (decision 5). Admit, Remove and CancelReplacement come from the texture type's
 * Finalize and Unload (main thread, inside a Pump or a wait round); the pool's ticks come from the manager (IResidencyPool).
 */
class ITexturePool : public IResidencyPool
{
public:
	/**
	 * Owner's texture is ready to upload: Desc its payload, Mips its cooked mip table (Desc.MipCount entries), Bulk its bulk
	 * chunks' raw bytes in chunk order, which the pool now owns and frees once the write that used them reported. Order is
	 * the load's issue order: the pool's upload queue keeps it (decision 7). Admit of a published Owner is a replacement
	 * (decision 19): the old texture stays published until the new one publishes.
	 */
	virtual void Admit (
		HAsset Owner,
		SIssueOrder Order,
		const graphics::STexture& Desc,
		std::span<const SCookedTextureMip> Mips,
		std::vector<SAssetHeapBlock>&& Bulk) = 0;
	// Owner's slot unloads: a queued texture is dropped, one being written is dropped once its batch reported, a published
	// one's resource goes through DeferRelease in the next GPU tick. Its charge drops now.
	virtual void Remove (HAsset Owner) = 0;
	// A reload's shadow is unloaded unswapped (decision 19): Owner's queued replacement is dropped (its blocks freed once any
	// batch writing it reported); the published texture is untouched.
	virtual void CancelReplacement (HAsset Owner) = 0;
	[[nodiscard]] virtual STexturePoolSlotState GetSlotState (HAsset Owner) const = 0;
	[[nodiscard]] virtual STexturePoolStats GetStats () const = 0;
};


/**
 * The pool the texture type hands textures to (decision 4): the renderer installs its own at AttachAssets and removes it at
 * detach; a test installs its own through CScopedTexturePool. Null: none (Finalize fails, Unload does nothing). Main
 * thread.
 */
FRT_CORE_API void SetTexturePool (ITexturePool* Pool) noexcept;
[[nodiscard]] FRT_CORE_API ITexturePool* GetInstalledTexturePool () noexcept;


/**
 * A test's pool, installed for the scope's life (decision 40): the constructor installs Pool, the destructor puts back what
 * was installed before. Core-Test's main fails a test that leaves a pool installed. Main thread.
 */
class CScopedTexturePool
{
public:
	explicit CScopedTexturePool (ITexturePool& Pool)
		: Installed(&Pool)
		, Previous(GetInstalledTexturePool())
	{
		SetTexturePool(Installed);
	}

	~CScopedTexturePool ()
	{
		frt_assert(GetInstalledTexturePool() == Installed);
		SetTexturePool(Previous);
	}

	CScopedTexturePool (const CScopedTexturePool&) = delete;
	CScopedTexturePool& operator= (const CScopedTexturePool&) = delete;

private:
	ITexturePool* Installed = nullptr;
	ITexturePool* Previous = nullptr;
};
}
