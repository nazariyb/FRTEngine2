#include "Graphics/Render/Scene/GpuTexturePool.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/Device.h"
#include "Graphics/Render/RHI/GpuBackend.h"
#include "Graphics/Render/RHI/GpuHeapAllocator.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Log/Log.h"
#include "Platform/IoBackend.h"


/**
 * The GpuTextures pool (GpuTexturePool.h; AssetManager-Design §8.5-§8.7, §8.9, §9.1; M8 decisions 3, 5-9, 12, 13, 16, 18, 19;
 * piece R8a).
 *
 * Its state, behind Impl: one job per admitted texture (its payload, cooked mip table and bulk blocks, its place in issue
 * order, its GPU side once created, its state Queued -> Writing -> Written -> Published, or Failed), one entry per owner slot
 * (its Current job and a reload's Replacement, and the footprint bytes the owner is charged), the issue queue (the Queued
 * jobs in SIssueOrder, decision 7), and the batches in flight in the pool's own issue order, each its own completion sink.
 *
 * The GPU tick (TickGpu, at Textures.Update's place in CGpuScene::Update):
 *  1. the reports since the last tick (DrainReports, also TickCpu's): a written group frees its bulk blocks (decision 3)
 *     and counts its tight bytes as uploaded (decision 31), a failed or refused one fails its texture (its blocks freed,
 *     its resource released, one LOAD001 or LOAD003 line naming the texture and its first requester, and the IoStagingMB
 *     remedy when the write was larger than the backend takes; in dev builds the first failure has the tick make the
 *     generated checker, decision 18, and the residency epoch moves whenever an owner's failed texture starts answering
 *     the checker, so material rows pick it up), and one the barrier's CancelAll cancelled goes back into the queue at its
 *     place with its blocks and its resource kept (decision 7; issuing it again is no new issue for the claim-order count);
 *  2. publication, in issue order: every batch whose every group was reported, front first, stopping at the first that is
 *     not (decision 9's interactive rule). Each written texture: ITextureDeviceOps::Publish (the external wait on the
 *     batch's fence, CIoDispatcher::GetGpuFence, and the transition to ShaderResource), then its SRV and mean colour are
 *     visible, the residency epoch moves (decision 13) and the publication count grows; a replacement (decision 19) switches
 *     the owner to the new texture and releases the old one;
 *  3. the resources removed since the last tick are released (ITextureDeviceOps::Release: Destroy, deferred to the frame's
 *     fence);
 *  4. issue: the queue walked in order under the upload budget (decision 7: tight bytes charged, the first texture of a tick
 *     always goes, the walk stops at the first that does not fit), a reload's replacement whose payload has not taken its
 *     owner's slot yet (AwaitsSwap: a shadow finalized in a wait - a request wait finalizes, deterministic mode too, every
 *     load keyed up to the newest waited request, §8.4 - swaps only in the next full Pump's step 7) passed over with its
 *     place kept in interactive mode, and stopping the walk in deterministic mode, so no later texture is issued ahead of
 *     it (decision 31's claim order); each texture's resource is created in COMMON at its
 *     issue (decision 6), placed in a heap of the pool's allocator (M9a decisions 28, 29: CDevice::CreateHeapAllocator
 *     ("GpuTextures"), so its memory is not zeroed), and its chunks become one group of memory-source writes (a Mip chunk
 *     one subresource, a band its rows of one, the Tail its subresource range), which cover every subresource, so nothing
 *     a released texture left in the range is published, all of the tick in one batch at Normal through
 *     CIoDispatcher::IssueGpuWrites;
 *  5. in deterministic mode, a wait on the CPU until that batch is reported (at most 30 s, then one line, and the batch is
 *     handled as in interactive mode from then on, decision 9), then publication as in 2.
 * The barriers that Publish records are flushed at the tick's end. A texture whose resource cannot be created fails in one
 * line, its LOAD001 (LOAD003 in Release) line, which carries the device's reason: the nvrhi device side logs nothing of its
 * own (cross-piece finding G3-2, as the GpuGeometry pool's buffers).
 *
 * Release rules: Remove drops a queued texture at once, one being written once its batch reported, and a published one's
 * resource in the next tick; the owner's charge drops at once (decision 49's synchronous drop). From DrainForDetach until
 * the next Attach the pool refuses Admit (decision 16). ReleaseAll after a drain that timed out drops the textures a batch
 * still writes, so their late report only releases them; a pool destroyed with that batch still in flight keeps it for good
 * and gives it the jobs it writes from, whose source bytes go at its last report (LeakInFlight, SBatch::Orphan), and abandons
 * those textures (CDevice::Abandon: kept for the process, their placed ranges never reused), since their frame fence orders
 * nothing against a DirectStorage write (cross-piece finding G3-1).
 *
 * A group the barrier's CancelAll failed says so through platform::SIoGroupStatus::bCancelled (the S0 amendment); any other
 * failure fails the texture. GetStats' ReportTimeouts counts the deterministic batches past decision 9's bound, since Attach.
 *
 * A texture whose load failed before Finalize could admit it (its build, read, Decode or Finalize failed: its slot is Failed
 * and the pool holds no entry) is Failed too (§8.9), and the pool sees it only through GetSrv. In dev builds GetSrv answers
 * such a slot the generated checker, asking the next tick to make it when none exists yet, and an owner it is asked about
 * while that owner still loads is watched (WatchUnadmitted), so the tick in which its load fails moves the residency epoch
 * and the material rows that name it pick the checker up (decisions 13, 18). Release answers no SRV, as for a failed write.
 */
namespace frt::graphics
{
namespace
{
constexpr uint64 MiB = 1024ull * 1024ull;
// Decision 9: how long the deterministic tick waits for one batch's report.
constexpr double DeterministicBatchTimeoutSeconds = 30.0;
#if FRT_WITH_DEV_TOOLS
// The wait's bound in dev builds: decision 9's 30 s unless a test shortened it (SetDeterministicBatchTimeoutForTest). Main thread.
double GDeterministicBatchTimeoutSeconds = DeterministicBatchTimeoutSeconds;
#endif

[[nodiscard]] double GetDeterministicBatchTimeoutSeconds () noexcept
{
#if FRT_WITH_DEV_TOOLS
	return GDeterministicBatchTimeoutSeconds;
#else
	return DeterministicBatchTimeoutSeconds;
#endif
}

// Decision 18: the generated placeholder of a Failed texture, 8x8, magenta and black squares of 2 texels.
constexpr uint32 CheckerSize = 8u;
constexpr uint32 CheckerSquare = 2u;
// The cancel tag of every pool write: no slot's own (an index of ~0u is no slot), so a slot's CancelSlot never reaches a
// texture's write and only the barrier's CancelAll (mask 0) does.
constexpr uint64 PoolCancelTag = ~0ull;

// The status says a Cancel alone failed the group (SIoGroupStatus::bCancelled). A backend with one status per group may say
// so for a cancelled group whose other read also failed (IoBackend.h): the re-queue then costs one more attempt.
[[nodiscard]] bool WasCancelled (const platform::SIoGroupStatus& Status) noexcept
{
	return Status.bFailed && Status.bCancelled && !Status.bRefused;
}

[[nodiscard]] constexpr uint64 KeyOf (assets::HAsset Owner) noexcept
{
	return (static_cast<uint64>(Owner.Generation) << 32u) | Owner.Index;
}

[[nodiscard]] constexpr bool HasGpu (const STextureGpu& Gpu) noexcept
{
	return Gpu.Index != ~0u;
}

#if FRT_WITH_DEV_TOOLS
// A slot on its way to Ready, Cached or Failed (the streamable manager's loading states).
[[nodiscard]] constexpr bool IsLoading (assets::EAssetState State) noexcept
{
	return State == assets::EAssetState::Queued || State == assets::EAssetState::Building
		|| State == assets::EAssetState::Reading || State == assets::EAssetState::Decoding
		|| State == assets::EAssetState::WaitingDeps || State == assets::EAssetState::Finalizing;
}
#endif


// The nvrhi device side (decision 6): textures through CDevice, placed in the heaps of the allocator the device gave the
// pool (M9a decisions 28, 29), their native resource through the backend. The allocator is the device's: a range a
// released texture leaves returns to it with the release fence, even after these ops are gone.
class CNvrhiTextureDeviceOps final : public ITextureDeviceOps
{
public:
	CNvrhiTextureDeviceOps (
		rhi::CDevice& InDevice,
		rhi::IGpuBackend& InBackend,
		rhi::CGpuHeapAllocator& InAllocator) noexcept
		: Device(InDevice)
		, Backend(InBackend)
		, Allocator(InAllocator)
	{}

	// A texture a GPU batch still wrote when the pool went (a detach whose drain gave up, and the backend's own detach too: an
	// I/O thread that never reported) is not here any more: LeakInFlight kept the batch (its source bytes until its last
	// report) and abandoned the texture (Abandon below, cross-piece finding G3-1). A texture still held here was never
	// released by the pool (a pool destroyed without its Shutdown: no engine path), so nothing writes it: it goes through
	// Destroy as every other texture does, before the device shuts down, its views and placed range retired with the
	// device's fence. Dropped here, its range would never return to the device's allocator, which reports and asserts a
	// range still placed as it goes.
	virtual ~CNvrhiTextureDeviceOps () override
	{
		if (Device.GetNvrhi() == nullptr)
		{
			return;   // the device already shut down (no engine path): nothing can retire anything any more
		}
		for (rhi::SGpuTexture& texture : Textures)
		{
			if (texture.IsValid())
			{
				Device.Destroy(texture);
			}
		}
	}

	CNvrhiTextureDeviceOps (const CNvrhiTextureDeviceOps&) = delete;
	CNvrhiTextureDeviceOps& operator= (const CNvrhiTextureDeviceOps&) = delete;

	virtual STextureGpu Create (const STextureCreateDesc& Desc) override
	{
		// RGBA8 typeless in COMMON, DirectStorage's destination state, read through an sRGB view for Srgb and a linear one
		// otherwise; named after its mount path; placed (64 KiB aligned, getTextureMemoryRequirements). Its charge stays the
		// cooked header's footprint; the allocator's figures report the placed bytes.
		nvrhi::TextureDesc desc;
		desc.setWidth(Desc.Width)
			.setHeight(Desc.Height)
			.setMipLevels(Desc.MipCount)
			.setFormat(nvrhi::Format::RGBA8_UNORM)
			.setIsTypeless(true)
			.setInitialState(nvrhi::ResourceStates::Common)
			.setKeepInitialState(false);
		desc.isShaderResource = true;
		const FString name(Desc.DebugName);
		desc.debugName = name.CStr();
		rhi::STextureViews views;
		views.SrvFormat = Desc.ColorSpace == assets::ETextureColorSpace::Srgb
			? nvrhi::Format::SRGBA8_UNORM
			: nvrhi::Format::RGBA8_UNORM;
		Failure.Clear();
		rhi::SGpuTexture texture;
		try
		{
			texture = Device.CreateTexture(desc, views, rhi::SGpuPlacement { &Allocator });
		}
		catch (const std::exception& Error)
		{
			// The texture fails in one line: the pool's, which names it and carries why (TakeFailure), as a mesh's buffers do.
			Failure = FString(Error.what());
			return {};
		}
		STextureGpu gpu;
		gpu.Srv = texture.Srv;
		gpu.NativeForIo = Backend.GetNativeTextureForIo(*texture.Texture);
		if (!Free.empty())
		{
			gpu.Index = Free.back();
			Free.pop_back();
			Textures[gpu.Index] = std::move(texture);
		}
		else
		{
			gpu.Index = static_cast<uint32>(Textures.size());
			Textures.push_back(std::move(texture));
		}
		return gpu;
	}

	virtual void Publish (STextureGpu Texture, const platform::SNativeFence& Fence, CRenderContext& Render) override
	{
		frt_assert(Texture.Index < Textures.size() && Textures[Texture.Index].IsValid());
		// The frame's list waits on the batch's fence before it runs (the renderer drains ExternalWaits right before it
		// executes the list), and the transition is recorded in the same breath: Common -> ShaderResource, replayed by
		// CBarrierBatch (the one state tracker).
		frt_assert(Render.ExternalWaits != nullptr);
		if (Render.ExternalWaits != nullptr && Fence.Fence != nullptr)
		{
			Render.ExternalWaits->push_back(Fence);
		}
		Render.Barriers.Transition(Textures[Texture.Index], nvrhi::ResourceStates::ShaderResource);
	}

	virtual void Release (STextureGpu Texture) override
	{
		if (Texture.Index >= Textures.size() || !Textures[Texture.Index].IsValid())
		{
			return;
		}
		Device.Destroy(Textures[Texture.Index]);
		Free.push_back(Texture.Index);
	}

	/**
	 * Texture is the destination of a batch whose report never came when the pool went (LeakInFlight; cross-piece finding
	 * G3-1): DirectStorage may still write it, and Release would retire it with the frame fence, which no DirectStorage write is
	 * ordered against. So it is abandoned (CDevice::Abandon: kept for the process, its placed range never reused) and its index
	 * is never handed out again. Before the device shuts down (the pool's Shutdown precedes it).
	 */
	void Abandon (STextureGpu Texture)
	{
		if (Texture.Index >= Textures.size() || !Textures[Texture.Index].IsValid() || Device.GetNvrhi() == nullptr)
		{
			return;
		}
		Device.Abandon(Textures[Texture.Index]);
	}

	// Why the last Create failed (a CDevice or nvrhi exception's text), once; empty when nothing said why. These ops log nothing
	// of their own: a texture that cannot be created is one line (the conventions' "one failure, one line", cross-piece finding
	// G3-2), the pool's, which names the texture and carries this.
	[[nodiscard]] FString TakeFailure () { return std::exchange(Failure, FString()); }

	// Decision 18: the generated checker's texels, uploaded on the frame's list through CDevice::UploadTexture (the CPU
	// path, which never writes an asset texture).
	void UploadChecker (STextureGpu Texture, CRenderContext& Render)
	{
		if (Texture.Index >= Textures.size() || !Textures[Texture.Index].IsValid() || Render.CommandList == nullptr)
		{
			return;
		}
		std::vector<uint8> texels(static_cast<size_t>(CheckerSize) * CheckerSize * 4u);
		for (uint32 y = 0u; y < CheckerSize; ++y)
		{
			for (uint32 x = 0u; x < CheckerSize; ++x)
			{
				const bool bMagenta = ((x / CheckerSquare) + (y / CheckerSquare)) % 2u == 0u;
				uint8* const texel = texels.data() + (static_cast<size_t>(y) * CheckerSize + x) * 4u;
				texel[0] = bMagenta ? 255u : 0u;
				texel[1] = 0u;
				texel[2] = bMagenta ? 255u : 0u;
				texel[3] = 255u;
			}
		}
		const void* const mip = texels.data();
		Device.UploadTexture(
			Render.CommandList, Textures[Texture.Index], &mip, 1u, nvrhi::ResourceStates::ShaderResource);
	}

#if FRT_WITH_DEV_TOOLS
	/**
	 * Decision 46: Texture's mips as the GPU holds them, each mip's rows de-pitched to tight (width x 4 bytes) and the mips
	 * concatenated. Between frames (no frame list open: this list executes on the same queue before the next one, and the
	 * texture's tracked state is restored): an nvrhi staging texture of the texture's description, the texture's round trip
	 * to CopySource and back through CBarrierBatch on a command list of its own, one copyTexture per mip, then each mip
	 * mapped (mapStagingTexture waits for the copy's submission). False when the texture is unknown or a step fails.
	 */
	bool ReadBack (STextureGpu Texture, std::vector<uint8>& Out)
	{
		Out.clear();
		if (Texture.Index >= Textures.size() || !Textures[Texture.Index].IsValid())
		{
			return false;
		}
		rhi::SGpuTexture& texture = Textures[Texture.Index];
		const nvrhi::TextureDesc desc = texture.Texture->getDesc();
		nvrhi::IDevice* const device = Device.GetNvrhi();
		nvrhi::TextureDesc stagingDesc = desc;
		stagingDesc.isVirtual = false;   // the texture is placed (its description says virtual); its staging copy is not
		stagingDesc.debugName = "FRT texture readback";
		nvrhi::StagingTextureHandle staging = device->createStagingTexture(stagingDesc, nvrhi::CpuAccessMode::Read);
		nvrhi::CommandListHandle list = staging
			? device->createCommandList(nvrhi::CommandListParameters().setEnableImmediateExecution(false))
			: nvrhi::CommandListHandle();
		if (!staging || !list)
		{
			// nvrhi has logged why, as "[nvrhi] error: ...".
			return false;
		}
		// Neither may outlive nvrhi's device: the backend's guard sees both, as it sees every nvrhi object.
		Backend.GetLiveObjects().Add(staging.Get(), "staging texture", "FRT texture readback");
		Backend.GetLiveObjects().Add(list.Get(), "command list", "FRT texture readback");
		list->open();
		list->setEnableAutomaticBarriers(false);
		rhi::CBarrierBatch barriers;
		const nvrhi::ResourceStates state = texture.State;
		barriers.Transition(texture, nvrhi::ResourceStates::CopySource);
		barriers.Flush(list.Get());
		for (uint32 mip = 0u; mip < desc.mipLevels; ++mip)
		{
			const nvrhi::TextureSlice slice = nvrhi::TextureSlice().setMipLevel(mip);
			list->copyTexture(staging, slice, texture.Texture, slice);
		}
		barriers.Transition(texture, state);
		barriers.Flush(list.Get());
		list->close();
		device->executeCommandList(list);
		bool bRead = true;
		for (uint32 mip = 0u; mip < desc.mipLevels && bRead; ++mip)
		{
			size_t rowPitch = 0u;
			const auto* const base = static_cast<const uint8*>(device->mapStagingTexture(
				staging, nvrhi::TextureSlice().setMipLevel(mip), nvrhi::CpuAccessMode::Read, &rowPitch));
			if (base == nullptr)
			{
				bRead = false;
				break;
			}
			const uint32 width = std::max(desc.width >> mip, 1u);
			const uint32 height = std::max(desc.height >> mip, 1u);
			const size_t rowBytes = static_cast<size_t>(width) * 4u;
			for (uint32 row = 0u; row < height; ++row)
			{
				const uint8* const source = base + static_cast<size_t>(row) * rowPitch;
				Out.insert(Out.end(), source, source + rowBytes);
			}
			device->unmapStagingTexture(staging);
		}
		// Through the fence-keyed queue, as everything the engine drops.
		Device.DeferRelease(staging.Get());
		Device.DeferRelease(list.Get());
		if (!bRead)
		{
			Out.clear();
		}
		return bRead;
	}
#endif

private:
	rhi::CDevice& Device;
	rhi::IGpuBackend& Backend;
	rhi::CGpuHeapAllocator& Allocator;
	std::vector<rhi::SGpuTexture> Textures;
	std::vector<uint32> Free;
	FString Failure;   // TakeFailure's
};


enum class EJobState : uint8
{
	Queued,    // in the issue queue
	Writing,   // its writes issued, not yet reported
	Written,   // its batch reported it written: published in issue order
	Published,
	Failed,
};


// One admitted texture: an owner's current texture, or a reload's replacement of it.
struct SJob
{
	assets::HAsset Owner;
	STexture Desc;
	std::vector<assets::SCookedTextureMip> Mips;
	std::vector<assets::SAssetHeapBlock> Bulk;   // until its write reports (kept across a cancelled write)
	uint64 BulkBytes = 0u;
	assets::SIssueOrder Order;
	uint64 AdmitSequence = 0u;   // ties in Order (never in a manager's loads) keep admission order
	uint64 IssueSequence = 0u;   // the batch it was last issued in
	FString Name;
	STextureGpu Gpu;
	EJobState State = EJobState::Queued;
	bool bDropped = false;      // its owner let it go while its write was in flight
	bool bIssued = false;       // issued once: issuing it again after a barrier cancel is no new issue
	bool bSupersedes = false;   // a replacement admitted while another was pending, which it dropped
	bool bAwaitsSwap = false;   // a replacement: not issued while its owner's ContentVersion is AdmittedContentVersion
	uint32 AdmittedContentVersion = 0u;
};


// The state a batch's sink shares with the pool (and outlives it, when a pool is destroyed with a batch in flight).
struct SShared
{
	std::mutex Mutex;
	std::condition_variable Reported;
};


// One issued batch, its own completion sink: one group per job, in the order of Jobs.
struct SBatch final : public platform::IIoCompletionSink
{
	std::shared_ptr<SShared> Shared;
	platform::HIoBatch Handle;
	uint64 Sequence = 0u;
	std::vector<SJob*> Jobs;          // null once a job left the batch (failed, re-queued, destroyed)
	std::vector<uint32> WriteSizes;   // per write, for the refusal line
	// Under Shared->Mutex (the I/O thread writes them).
	std::vector<platform::SIoGroupStatus> Statuses;
	std::vector<uint8> Reported;
	uint32 ReportedCount = 0u;
	// The jobs it writes from, once a pool destroyed with it in flight gave them to it (Orphan, from LeakInFlight); freed at
	// its last report. Under Shared->Mutex.
	std::vector<std::unique_ptr<SJob>> Orphans;
	bool bOrphaned = false;
	// The main thread's.
	bool bProcessed = false;

	virtual void OnGroupsComplete (
		platform::HIoBatch /*Batch*/,
		std::span<const platform::SIoGroupStatus> Groups) override
	{
		// Posts the statuses and wakes the pool; and at the last report of a batch whose pool went with it in flight,
		// frees the jobs the batch was given (Orphan: the one exception to "a sink only posts", IoBackend.h). The lock
		// is held while it notifies, so the pool, which frees this batch only after it saw every group under the same
		// lock, never frees it under this call.
		const std::lock_guard lock(Shared->Mutex);
		for (const platform::SIoGroupStatus& status : Groups)
		{
			if (status.Group < Statuses.size() && Reported[status.Group] == 0u)
			{
				Statuses[status.Group] = status;
				Reported[status.Group] = 1u;
				++ReportedCount;
			}
		}
		FreeOrphansIfReportedLocked();
		Shared->Reported.notify_all();
	}

	[[nodiscard]] bool IsReported () const
	{
		const std::lock_guard lock(Shared->Mutex);
		return ReportedCount == Statuses.size();
	}

	/**
	 * Its pool goes with it in flight (LeakInFlight): InJobs, which it writes from, become its own. Their bulk blocks stay alive
	 * while the backend may read them and go at its last report, on the thread reporting it (the one exception to "a sink only
	 * posts", as no pool is left to take the report): the backend touches nothing of a batch once it reported its last group
	 * (IoBackend.h), and a block may be freed on any thread (SAssetHeapBlock's rule), as a job's other members may (the CRT
	 * heap). Every backend reports every batch before it goes (the DirectStorage one within GpuDrainTimeout of its shutdown,
	 * CIoDispatcher's drain waits for every GPU group), so the asset heap is empty again by the process's end (cross-piece
	 * review of xf3, finding 1). A batch already reported whole frees them at once.
	 */
	void Orphan (std::vector<std::unique_ptr<SJob>> InJobs)
	{
		const std::lock_guard lock(Shared->Mutex);
		Orphans = std::move(InJobs);
		bOrphaned = true;
		FreeOrphansIfReportedLocked();
	}

private:
	void FreeOrphansIfReportedLocked ()
	{
		if (bOrphaned && ReportedCount == Statuses.size())
		{
			Orphans.clear();
		}
	}
};


struct SEntry
{
	SJob* Current = nullptr;
	SJob* Replacement = nullptr;
	uint64 Charge = 0u;   // the footprint bytes of its live jobs (decision 8)
	uint64 Id = 0u;       // its asset id (the distinct counts)
	// The texture the owner's payload describes is not the one shown, nor on its way (IsCopyCurrent, M9a amendment G4): its
	// write failed, or a replacement that superseded its pending write was cancelled. Cleared when a replacement publishes.
	bool bCopyLost = false;
};


// Decision 19, kept as the geometry pool keeps decision 33: a reload's replacement is issued only once its payload took the
// owner's slot. A shadow finalized in a Wait-scope Pump admits its texture at once, while the swap comes in the next full
// Pump's step 7 (ContentVersion + 1); a GPU tick in between would write and publish the shadow's texture for a payload the
// slot does not hold, and should the shadow then be freed unswapped, its CancelReplacement would find no replacement to
// drop (it is the owner's texture already): the owner would show a texture its payload never described, and the reload
// cutoff (M9a amendment G4), seeing the published texture as the owner's, would keep it so. So until the owner's
// ContentVersion moves past the one it was admitted under, it keeps its place in the queue unissued, and the texture
// published before stays. Only a shadow admits a replacement (the owner's own load admits once, after any Remove).
[[nodiscard]] bool AwaitsSwap (SJob& Job)
{
	if (!Job.bAwaitsSwap)
	{
		return false;
	}
	const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
	Job.bAwaitsSwap = table != nullptr && table->IsLive(Job.Owner)
		&& table->GetContentVersion(Job.Owner) == Job.AdmittedContentVersion;
	return Job.bAwaitsSwap;
}
}


struct CGpuTexturePool::SImpl
{
	ITextureDeviceOps* Ops = nullptr;
	std::unique_ptr<CNvrhiTextureDeviceOps> NvrhiOps;
	assets::CIoDispatcher* Dispatcher = nullptr;
	assets::SGpuResidencyDesc Desc;
	uint64 BudgetOverride = 0u;
	bool bRefusingAdmit = false;

	std::shared_ptr<SShared> Shared = std::make_shared<SShared>();
	std::vector<std::unique_ptr<SJob>> Jobs;
	std::unordered_map<uint64, SEntry> Entries;
	std::vector<SJob*> Queue;
	std::deque<std::unique_ptr<SBatch>> Batches;
	std::vector<STextureGpu> PendingReleases;

	uint64 ResidentBytes = 0u;   // the charges (GetResidentBytes)
	uint64 StagingBytes = 0u;
	uint64 Epoch = 0u;
	uint32 PublishedSinceTake = 0u;
	uint64 NextAdmit = 0u;
	uint64 NextIssue = 0u;
	uint64 LastPublishedIssue = 0u;
	assets::SIssueOrder MaxIssuedOrder;
	bool bAnyIssued = false;

	STextureGpu Checker;
	bool bNeedChecker = false;
#if FRT_WITH_DEV_TOOLS
	// The owners GetSrv was asked about while they had no entry and still loaded: a load that fails before Finalize admits
	// its texture never reaches the pool otherwise. Watched by the GPU tick until admitted or settled (WatchUnadmitted).
	std::unordered_map<uint64, assets::HAsset> Unadmitted;
#endif

	assets::STexturePoolStats Stats;
	std::unordered_set<uint64> ClaimedIds;
	std::unordered_set<uint64> PublishedIds;

	// Why the device side's last Create failed, for the one line that failure logs (the nvrhi ops say; another device side
	// says nothing).
	[[nodiscard]] FString TakeDeviceFailure () { return NvrhiOps != nullptr ? NvrhiOps->TakeFailure() : FString(); }

	// ---- Jobs ----

	[[nodiscard]] SEntry* FindEntry (assets::HAsset Owner)
	{
		const auto it = Entries.find(KeyOf(Owner));
		return it != Entries.end() ? &it->second : nullptr;
	}

	[[nodiscard]] const SEntry* FindEntry (assets::HAsset Owner) const
	{
		const auto it = Entries.find(KeyOf(Owner));
		return it != Entries.end() ? &it->second : nullptr;
	}

	void FreeBulk (SJob& Job)
	{
		frt_assert(StagingBytes >= Job.BulkBytes);
		StagingBytes -= std::min(StagingBytes, Job.BulkBytes);
		Job.BulkBytes = 0u;
		std::vector<assets::SAssetHeapBlock>().swap(Job.Bulk);
	}

	void ReleaseGpuLater (SJob& Job)
	{
		if (HasGpu(Job.Gpu))
		{
			PendingReleases.push_back(Job.Gpu);
		}
		Job.Gpu = STextureGpu {};
	}

	// The job goes: its blocks freed, its resource released in the next GPU tick. It must be in no queue or live batch.
	void DestroyJob (SJob* Job)
	{
		FreeBulk(*Job);
		ReleaseGpuLater(*Job);
		const auto it = std::find_if(
			Jobs.begin(), Jobs.end(), [Job] (const std::unique_ptr<SJob>& Owned) { return Owned.get() == Job; });
		frt_assert(it != Jobs.end());
		if (it != Jobs.end())
		{
			std::swap(*it, Jobs.back());
			Jobs.pop_back();
		}
	}

	void QueueJob (SJob* Job)
	{
		Job->State = EJobState::Queued;
		const auto at = std::upper_bound(Queue.begin(), Queue.end(), Job, [] (const SJob* A, const SJob* B)
		{
			return A->Order != B->Order ? A->Order < B->Order : A->AdmitSequence < B->AdmitSequence;
		});
		Queue.insert(at, Job);
	}

	void Unqueue (SJob* Job) { Queue.erase(std::remove(Queue.begin(), Queue.end(), Job), Queue.end()); }

	// An owner let Job go (Remove, CancelReplacement, a newer Admit): queued, gone now; being written, once its batch
	// reports; written, at its publication's turn; published, its resource in the next tick (the epoch moves now: the
	// texture is no longer visible).
	void DropJob (SJob* Job)
	{
		if (Job == nullptr)
		{
			return;
		}
		switch (Job->State)
		{
			case EJobState::Queued:
				Unqueue(Job);
				DestroyJob(Job);
				break;
			case EJobState::Writing:
			case EJobState::Written: Job->bDropped = true; break;
			case EJobState::Published:
				++Epoch;
				DestroyJob(Job);
				break;
			case EJobState::Failed: DestroyJob(Job); break;
		}
	}

	void Uncharge (SEntry& Entry, const SJob& Job)
	{
		const uint64 bytes = std::min(Entry.Charge, Job.Desc.FootprintBytes);
		Entry.Charge -= bytes;
		ResidentBytes -= std::min(ResidentBytes, bytes);
	}

	// ---- Reports ----

	[[nodiscard]] FString DescribeRequester (assets::HAsset Owner) const
	{
		const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
		const assets::SSlotRequester requester =
			table != nullptr ? table->GetFirstRequester(Owner) : assets::SSlotRequester {};
		return requester.IsSet()
			? FString::Format(" (first requested at {}:{})", requester.File, requester.Line)
			: FString();
	}

	void FailJob (SJob* Job, const platform::SIoGroupStatus* Status, const SBatch* Batch, FStringView Why)
	{
		FreeBulk(*Job);
		ReleaseGpuLater(*Job);
		Job->State = EJobState::Failed;
		++Stats.Failed;

		FString detail(Why);
		if (Status != nullptr && Status->bRefused)
		{
			detail = FString("the I/O backend refused its GPU write");
			if (Batch != nullptr && Dispatcher != nullptr && Status->FirstFailure < Batch->WriteSizes.size())
			{
				const uint32 size = Batch->WriteSizes[Status->FirstFailure];
				const uint32 most = Dispatcher->GetBackend().GetMaxReadBytes();
				if (size > most)
				{
					detail += FString::Format(
						": a {}-byte write, more than the {} bytes the {} backend takes in one request ([Assets] IoStagingMB "
						"must be at least 16)",
						size, most, Dispatcher->GetBackend().GetName());
				}
			}
		}
		else if (Status != nullptr)
		{
			detail = FString::Format("its GPU write failed (write {} of its batch)", Status->FirstFailure);
		}
		constexpr uint32 code = FRT_WITH_DEV_TOOLS ? assets::Load001 : assets::Load003;
		SEntry* const entry = FindEntry(Job->Owner);
		if (entry != nullptr && entry->Replacement == Job)
		{
			// A reload's texture: the published one stays (decision 19).
			log::Error(
				log::Assets, "{} {}{}: {}; the texture loaded before stays", FormatDiagnosticCode(code), Job->Name,
				DescribeRequester(Job->Owner), detail);
			Uncharge(*entry, *Job);
			entry->Replacement = nullptr;
			entry->bCopyLost = true;   // the owner's payload (swapped in, or about to be) shows the old texture: a reload retries
			DestroyJob(Job);
			return;
		}
		log::Error(
			log::Assets, "{} {}{}: {}", FormatDiagnosticCode(code), Job->Name, DescribeRequester(Job->Owner), detail);
		bNeedChecker = FRT_WITH_DEV_TOOLS != 0;
		if (entry == nullptr)
		{
			DestroyJob(Job);
			return;
		}
		// The owner's texture: no GPU memory of its own any more. It stays the owner's (Failed) until a pending replacement
		// publishes, so a reload's texture never becomes the owner's before its swap (decision 19).
		Uncharge(*entry, *Job);
		entry->bCopyLost = entry->bCopyLost || entry->Current == Job;
#if FRT_WITH_DEV_TOOLS
		if (entry->Current == Job && HasGpu(Checker))
		{
			// Its SRV changes now, from none to the checker's (decision 18): the rows that name it follow the epoch (13).
			++Epoch;
		}
#endif
	}

	// Whether Job's write is issued and its batch already reported it failed (not a barrier's cancel): the next DrainReports
	// (TickCpu, in a full Pump's step 8, or TickGpu) fails it, so its copy is as good as lost already (IsCopyCurrent).
	[[nodiscard]] bool HasUntakenFailure (const SJob* Job) const
	{
		if (Job == nullptr || Job->State != EJobState::Writing)
		{
			return false;
		}
		for (const std::unique_ptr<SBatch>& owned : Batches)
		{
			const SBatch& batch = *owned;
			if (batch.bProcessed || batch.Sequence != Job->IssueSequence)
			{
				continue;
			}
			for (size_t group = 0u; group < batch.Jobs.size(); ++group)
			{
				if (batch.Jobs[group] == Job)
				{
					const std::lock_guard lock(Shared->Mutex);
					const platform::SIoGroupStatus& status = batch.Statuses[group];
					return batch.Reported[group] != 0u && status.bFailed && !WasCancelled(status);
				}
			}
		}
		return false;
	}

	// Takes in every batch whose every group was reported since the last call (in any order: a later batch's blocks are
	// freed as soon as its writes are done).
	void DrainReports ()
	{
		for (std::unique_ptr<SBatch>& owned : Batches)
		{
			SBatch& batch = *owned;
			if (batch.bProcessed || !batch.IsReported())
			{
				continue;
			}
			batch.bProcessed = true;
			std::vector<platform::SIoGroupStatus> statuses;
			{
				const std::lock_guard lock(Shared->Mutex);
				statuses = batch.Statuses;
			}
			for (size_t group = 0u; group < batch.Jobs.size(); ++group)
			{
				SJob* const job = batch.Jobs[group];
				if (job == nullptr)
				{
					continue;
				}
				const platform::SIoGroupStatus& status = statuses[group];
				if (!status.bFailed)
				{
					// Its tight bytes are on the GPU (STexturePoolStats::UploadedBytes, decision 31's "uploaded"): counted when its
					// write reports written, so a write the barrier cancelled and issued again counts once, a failed one never.
					Stats.UploadedBytes += job->Desc.TightBytes;
				}
				if (job->bDropped)
				{
					batch.Jobs[group] = nullptr;
					DestroyJob(job);
				}
				else if (!status.bFailed)
				{
					// Written: the source memory is DirectStorage's no more (its batch reported once its fence was reached).
					FreeBulk(*job);
					job->State = EJobState::Written;
				}
				else if (WasCancelled(status))
				{
					// The barrier cancelled it: back into the queue at its place, its blocks and its resource (still in COMMON) kept.
					batch.Jobs[group] = nullptr;
					QueueJob(job);
				}
				else
				{
					batch.Jobs[group] = nullptr;
					FailJob(job, &status, &batch, {});
				}
			}
		}
	}

	// ---- Publication ----

	void PublishJob (SJob* Job, const platform::SNativeFence& Fence, CRenderContext& Render)
	{
		SEntry* const entry = FindEntry(Job->Owner);
		// Every job whose owner let it go is dropped (Remove, ReleaseAll), so a written job always has its entry.
		frt_assert(entry != nullptr);
		if (entry == nullptr)
		{
			DestroyJob(Job);
			return;
		}
		Ops->Publish(Job->Gpu, Fence, Render);
		Job->State = EJobState::Published;
		++Epoch;
		++PublishedSinceTake;
		if (Job->IssueSequence < LastPublishedIssue)
		{
			++Stats.IssueOrderBreaks;
		}
		LastPublishedIssue = std::max(LastPublishedIssue, Job->IssueSequence);
		if (entry->Replacement == Job)
		{
			// Decision 19: the owner switches to the new texture, the old one's resource goes in the next tick.
			SJob* const old = entry->Current;
			entry->Current = Job;
			entry->Replacement = nullptr;
			entry->bCopyLost = false;   // the newest texture admitted for the owner is the one shown
			if (old != nullptr)
			{
				if (old->State != EJobState::Failed)
				{
					Uncharge(*entry, *old);   // a failed texture gave its charge back when it failed
				}
				if (old->State == EJobState::Published)
				{
					DestroyJob(old);
				}
				else
				{
					DropJob(old);
				}
			}
			++Stats.Replaced;
		}
		// The owner's first publication may be its replacement's (its own texture was still on its way, or failed).
		PublishedIds.insert(entry->Id);
		Stats.Published = static_cast<uint32>(PublishedIds.size());
	}

	// Publishes every batch whose groups were all reported, front first, and stops at the first that is not.
	void PublishReported (CRenderContext& Render)
	{
		DrainReports();
		while (!Batches.empty() && Batches.front()->bProcessed)
		{
			SBatch& batch = *Batches.front();
			platform::SNativeFence fence;
			const bool bFence = Dispatcher != nullptr && Dispatcher->GetGpuFence(batch.Handle, fence);
			for (SJob*& job : batch.Jobs)
			{
				if (job == nullptr)
				{
					continue;
				}
				if (job->bDropped)
				{
					DestroyJob(job);
				}
				else if (job->State == EJobState::Written)
				{
					frt_assert(bFence);   // a reported GPU batch has its fence (IoBackend.h, the GPU-batch contract)
					PublishJob(job, bFence ? fence : platform::SNativeFence {}, Render);
				}
				job = nullptr;
			}
			Batches.pop_front();
		}
	}

	void ReleasePending ()
	{
		for (const STextureGpu& gpu : PendingReleases)
		{
			Ops->Release(gpu);
		}
		PendingReleases.clear();
	}

	// ---- Issue ----

	// Job's chunks as writes (decision 23's layout, read from its mip table): a mip's own chunk is one subresource, a
	// banded mip's chunks its rows of one subresource each, the Tail the range of the mips that share it.
	void AppendWrites (const SJob& Job, std::vector<platform::SIoRead>& Writes) const
	{
		const uint32 mipCount = static_cast<uint32>(Job.Mips.size());
		for (uint32 mip = 0u; mip < mipCount;)
		{
			const assets::SCookedTextureMip& entry = Job.Mips[mip];
			platform::SIoRead write;
			write.NativeResource = Job.Gpu.NativeForIo;
			write.CancelTag = PoolCancelTag;
			write.FirstSubresource = static_cast<uint16>(mip);
			write.SubresourceCount = 1u;
			if (entry.BulkCount > 1u)
			{
				for (uint32 band = 0u; band < entry.BulkCount; ++band)
				{
					const assets::SAssetHeapBlock& block = Job.Bulk[entry.FirstBulk + band];
					write.SourceMemory = block.GetData();
					write.Size = static_cast<uint32>(block.GetSize());
					write.RawSize = write.Size;
					write.RegionTop = band * entry.RowsPerBand;
					write.RegionBottom = std::min(write.RegionTop + entry.RowsPerBand, entry.RowCount);
					Writes.push_back(write);
				}
				++mip;
				continue;
			}
			uint32 count = 1u;
			while (mip + count < mipCount && Job.Mips[mip + count].FirstBulk == entry.FirstBulk)
			{
				++count;
			}
			const assets::SAssetHeapBlock& block = Job.Bulk[entry.FirstBulk];
			write.SourceMemory = block.GetData();
			write.Size = static_cast<uint32>(block.GetSize());
			write.RawSize = write.Size;
			write.SubresourceCount = static_cast<uint16>(count);
			Writes.push_back(write);
			mip += count;
		}
	}

	// Issues the queue's head under the upload budget as one batch (decision 7); the batch, or null when nothing went.
	// bDeterministic: the residency context's (TickGpu), which makes a replacement held for its swap hold the walk.
	SBatch* Issue (bool bDeterministic)
	{
		if (Dispatcher == nullptr || Queue.empty())
		{
			return nullptr;
		}
		const uint64 budget = static_cast<uint64>(Desc.UploadBudgetMB) * MiB;
		uint64 uploaded = 0u;
		std::vector<SJob*> selected;
		std::vector<platform::SIoRead> writes;
		std::vector<uint32> groupEnds;
		for (auto it = Queue.begin(); it != Queue.end();)
		{
			SJob* const job = *it;
			if (AwaitsSwap(*job))
			{
				// In deterministic mode it holds every later texture until the next full Pump's step 7 swaps (or frees) it, so the
				// claim order holds (M8 decision 31: ClaimOrderBreaks 0; §16.2: residency order is request order). A request wait
				// there finalizes every load keyed up to the newest waited request (§8.4), so a later first load can be admitted
				// behind a shadow that waits for its swap: issuing it first would publish it ahead of the replacement. In
				// interactive mode the walk passes over it, its place kept for a later tick.
				if (bDeterministic)
				{
					break;
				}
				++it;
				continue;
			}
			const uint64 charge = job->Desc.TightBytes;
			// Today's rule: at least one texture a tick, then stop at the first that does not fit (never skip ahead).
			if (uploaded > 0u && uploaded + charge > budget)
			{
				break;
			}
			if (!HasGpu(job->Gpu))
			{
				STextureCreateDesc create;
				create.Width = job->Desc.Width;
				create.Height = job->Desc.Height;
				create.MipCount = job->Desc.MipCount;
				create.ColorSpace = job->Desc.ColorSpace;
				create.Format = job->Desc.Format;
				create.DebugName = job->Name;
				job->Gpu = Ops->Create(create);
				if (job->Gpu.NativeForIo == nullptr || job->Gpu.Srv == rhi::InvalidDescriptorIndex)
				{
					// A texture that cannot be created fails and is not charged; the walk goes on. Its one line carries the
					// device's reason (G3-2).
					it = Queue.erase(it);
					const FString why = TakeDeviceFailure();
					FailJob(
						job, nullptr, nullptr,
						why.IsEmpty()
							? FString("its GPU texture could not be created")
							: FString::Format("its GPU texture could not be created: {}", why));
					continue;
				}
			}
			AppendWrites(*job, writes);
			groupEnds.push_back(static_cast<uint32>(writes.size()));
			selected.push_back(job);
			uploaded += charge;
			it = Queue.erase(it);
		}
		if (selected.empty())
		{
			return nullptr;
		}
		auto owned = std::make_unique<SBatch>();
		SBatch& batch = *owned;
		batch.Shared = Shared;
		batch.Sequence = ++NextIssue;
		batch.Jobs = std::move(selected);
		batch.Statuses.resize(batch.Jobs.size());
		batch.Reported.assign(batch.Jobs.size(), 0u);
		for (const platform::SIoRead& write : writes)
		{
			batch.WriteSizes.push_back(write.Size);
		}
		for (SJob* const job : batch.Jobs)
		{
			job->State = EJobState::Writing;
			job->IssueSequence = batch.Sequence;
			if (job->bIssued)
			{
				continue;   // a barrier cancel put it back: its first issue was counted (decision 31's claim-order breaks)
			}
			job->bIssued = true;
			if (bAnyIssued && job->Order < MaxIssuedOrder)
			{
				++Stats.ClaimOrderBreaks;
			}
			if (!bAnyIssued || MaxIssuedOrder < job->Order)
			{
				MaxIssuedOrder = job->Order;
			}
			bAnyIssued = true;
		}
		Batches.push_back(std::move(owned));
		// A synchronous backend reports inside the call: the batch is in Batches already, and its sink takes the reports.
		batch.Handle = Dispatcher->IssueGpuWrites(writes, groupEnds, assets::ELoadPriority::Normal, batch);
		return &batch;
	}

	// Decision 9: waits until Batch, the one this tick issued, is reported, at most 30 s; past that, one line naming the
	// bound, and the batch is never waited for again (a later tick waits for its own batch alone).
	void WaitForReport (SBatch& Batch)
	{
		const double bound = GetDeterministicBatchTimeoutSeconds();
		std::unique_lock lock(Shared->Mutex);
		const bool bReported = Shared->Reported.wait_for(
			lock, std::chrono::duration<double>(bound),
			[&Batch] { return Batch.ReportedCount == Batch.Statuses.size(); });
		lock.unlock();
		if (!bReported)
		{
			// What a scripted run's exit code 1 reads (STexturePoolStats::ReportTimeouts, R8b's).
			++Stats.ReportTimeouts;
			log::Error(
				log::Assets,
				"error: GPU texture writes not reported after {} s: batch {} of {} texture(s), from now on published when "
				"it reports",
				bound, Batch.Sequence, Batch.Jobs.size());
		}
	}

	void EnsureChecker (CRenderContext& Render)
	{
#if FRT_WITH_DEV_TOOLS
		if (!bNeedChecker || HasGpu(Checker))
		{
			return;
		}
		STextureCreateDesc create;
		create.Width = CheckerSize;
		create.Height = CheckerSize;
		create.MipCount = 1u;
		create.ColorSpace = assets::ETextureColorSpace::Srgb;
		create.DebugName = "FRT failed texture";
		Checker = Ops->Create(create);
		if (!HasGpu(Checker))
		{
			// No pool line names it: its own line, with the device's reason, as the device side's line said it before G3-2
			// (tried again at the next tick).
			const FString why = TakeDeviceFailure();
			if (!why.IsEmpty())
			{
				log::Error(log::Assets, "error: the GPU texture {} could not be created: {}", create.DebugName, why);
			}
		}
		else
		{
			if (NvrhiOps != nullptr)
			{
				NvrhiOps->UploadChecker(Checker, Render);
			}
			// Every failed texture answers the checker from now on instead of no SRV: the rows that name one follow the epoch
			// (decision 13), so the checker reaches a material even when a failure is the last change.
			++Epoch;
		}
#else
		(void)Render;
#endif
	}

#if FRT_WITH_DEV_TOOLS
	// GetSrv of an owner the pool holds no entry for (dev builds; decision 18): a Failed slot - its build, read, Decode or
	// Finalize failed before anything was admitted - answers the checker, or asks the next tick to make it when none exists
	// yet; an owner still loading is watched, so the tick in which its load fails moves the epoch (WatchUnadmitted). Nothing
	// is asked or watched without a device side or once a detach began (decision 16).
	uint32 AnswerUnadmitted (assets::HAsset Owner)
	{
		const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
		if (table == nullptr || !table->IsLive(Owner))
		{
			return rhi::InvalidDescriptorIndex;
		}
		const assets::EAssetState state = table->GetState(Owner);
		if (state == assets::EAssetState::Failed && HasGpu(Checker))
		{
			return Checker.Srv;
		}
		if (Ops == nullptr || bRefusingAdmit)
		{
			return rhi::InvalidDescriptorIndex;
		}
		if (state == assets::EAssetState::Failed)
		{
			bNeedChecker = true;
		}
		else if (IsLoading(state))
		{
			(void)Unadmitted.try_emplace(KeyOf(Owner), Owner);
		}
		return rhi::InvalidDescriptorIndex;
	}

	// The GPU tick's look at the watched owners (before EnsureChecker): one admitted since (its entry answers from now on),
	// freed, or settled without failing leaves the watch; one whose load failed asks for the checker and leaves it. Once the
	// checker exists, such an owner's SRV changes from none to the checker's, so the epoch moves (once a tick) and the rows
	// that name it follow (decision 13); a checker made by this tick's EnsureChecker moves it there.
	void WatchUnadmitted ()
	{
		if (Unadmitted.empty())
		{
			return;
		}
		if (bRefusingAdmit)
		{
			Unadmitted.clear();
			return;
		}
		const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
		bool bFailedNow = false;
		for (auto it = Unadmitted.begin(); it != Unadmitted.end();)
		{
			const assets::HAsset owner = it->second;
			const bool bUnadmitted = table != nullptr && table->IsLive(owner) && FindEntry(owner) == nullptr;
			const assets::EAssetState state = bUnadmitted ? table->GetState(owner) : assets::EAssetState::Registered;
			if (bUnadmitted && IsLoading(state))
			{
				++it;
				continue;
			}
			bFailedNow = bFailedNow || (bUnadmitted && state == assets::EAssetState::Failed);
			it = Unadmitted.erase(it);
		}
		if (bFailedNow)
		{
			bNeedChecker = true;
			if (HasGpu(Checker))
			{
				++Epoch;
			}
		}
	}
#endif

	// ---- Detach and teardown ----

	// The job leaves its entry (unpublished), its charge with it, and goes.
	void Forget (SJob* Job)
	{
		if (SEntry* const entry = FindEntry(Job->Owner))
		{
			if (entry->Current == Job)
			{
				entry->Current = nullptr;
				Uncharge(*entry, *Job);
			}
			else if (entry->Replacement == Job)
			{
				entry->Replacement = nullptr;
				Uncharge(*entry, *Job);
			}
		}
		DestroyJob(Job);
	}

	void DropQueue ()
	{
		std::vector<SJob*> queued;
		queued.swap(Queue);
		for (SJob* const job : queued)
		{
			Forget(job);
		}
	}

	// Batches whose every group was reported leave; their written textures are dropped unpublished.
	void DropReportedBatches ()
	{
		DrainReports();
		for (auto it = Batches.begin(); it != Batches.end();)
		{
			SBatch& batch = **it;
			if (!batch.bProcessed)
			{
				++it;
				continue;
			}
			for (SJob* const job : batch.Jobs)
			{
				if (job != nullptr)
				{
					Forget(job);
				}
			}
			it = Batches.erase(it);
		}
	}

	// A pool destroyed with a batch in flight (a detach that timed out): the batch stays alive for good, so the backend never
	// reports into freed memory; the jobs it writes from become the batch's, so their source bytes stay while the backend may
	// read them and go at its last report (SBatch::Orphan; cross-piece review of xf3, finding 1); and the textures it writes
	// into are abandoned (cross-piece finding G3-1: kept for the process, so a late DirectStorage write never lands in a freed
	// resource or a reused or freed heap range). Each job's texture is abandoned before the batch takes it: from then on the
	// reporting thread may free it.
	void LeakInFlight ()
	{
		if (Batches.empty())
		{
			return;
		}
		log::Warning(
			log::Assets,
			"the GpuTextures pool goes with {} GPU batch(es) still in flight: they and their destination textures are "
			"kept, their source bytes until their last report",
			Batches.size());
		for (std::unique_ptr<SBatch>& batch : Batches)
		{
			std::vector<std::unique_ptr<SJob>> written;
			for (SJob* const job : batch->Jobs)
			{
				if (job == nullptr)
				{
					continue;
				}
				if (HasGpu(job->Gpu) && NvrhiOps != nullptr)
				{
					NvrhiOps->Abandon(job->Gpu);
				}
				const auto it = std::find_if(
					Jobs.begin(), Jobs.end(),
					[job] (const std::unique_ptr<SJob>& Owned) { return Owned.get() == job; });
				if (it != Jobs.end())
				{
					written.push_back(std::move(*it));
					Jobs.erase(it);
				}
			}
			batch->Orphan(std::move(written));
			(void)batch.release();
		}
		Batches.clear();
	}
};


CGpuTexturePool::CGpuTexturePool ()
	: Impl(std::make_unique<SImpl>())
{}

CGpuTexturePool::~CGpuTexturePool ()
{
	Impl->LeakInFlight();
}

void CGpuTexturePool::Initialize (rhi::CDevice& Device, rhi::IGpuBackend& Backend)
{
	// The pool's placement allocator is the device's (M9a decision 28), which outlives these ops: it goes at the device's
	// shutdown, after the last deferred releases, so every range ReleaseAll retires returns to it first.
	Impl->NvrhiOps =
		std::make_unique<CNvrhiTextureDeviceOps>(Device, Backend, Device.CreateHeapAllocator("GpuTextures"));
	Impl->Ops = Impl->NvrhiOps.get();
}

void CGpuTexturePool::Initialize (ITextureDeviceOps& DeviceOps)
{
	Impl->NvrhiOps.reset();
	Impl->Ops = &DeviceOps;
}

void CGpuTexturePool::Attach (assets::CIoDispatcher& Dispatcher, const assets::SGpuResidencyDesc& Desc)
{
	SImpl& impl = *Impl;
	impl.Dispatcher = &Dispatcher;
	impl.Desc = Desc;
	impl.bRefusingAdmit = false;
	impl.Stats = assets::STexturePoolStats {};
	impl.ClaimedIds.clear();
	impl.PublishedIds.clear();
	impl.bAnyIssued = false;
	impl.LastPublishedIssue = impl.NextIssue;
}

void CGpuTexturePool::Shutdown ()
{
	SImpl& impl = *Impl;
	if (impl.Ops != nullptr)
	{
		(void)DrainForDetach(10.0);
		ReleaseAll();
	}
	impl.LeakInFlight();
	impl.Dispatcher = nullptr;
	impl.Ops = nullptr;
	impl.NvrhiOps.reset();
}

FStringLiteral CGpuTexturePool::GetName () const
{
	return "GpuTextures";
}

uint64 CGpuTexturePool::GetBudgetBytes () const
{
	const SImpl& impl = *Impl;
	if (impl.BudgetOverride != 0u)
	{
		return impl.BudgetOverride;
	}
	// Decision 8's (DeterministicGpuBudgetMB - IoStagingMB) x GpuTextureShare, rounded to whole KiB (0.7 of 1920 MB is 1344
	// MB exactly although 0.7f is not), through the one split of the GPU total between the GPU pools (M9a decision 24): the
	// same figure for every share in [0, 1], which the asset stage clamps it to.
	return assets::ComputeGpuPoolBudgets(impl.Desc).Textures;
}

uint64 CGpuTexturePool::GetResidentBytes () const
{
	return Impl->ResidentBytes;
}

void CGpuTexturePool::TickCpu (const assets::SResidencyContext& /*Context*/)
{
	// Its own bookkeeping: the reports since the last tick (blocks freed, failures, re-queues). Eviction and admission are
	// the manager's (decision 49).
	if (Impl->Ops != nullptr)
	{
		Impl->DrainReports();
	}
}

void CGpuTexturePool::TickGpu (const assets::SResidencyContext& Context, CRenderContext& Render)
{
	SImpl& impl = *Impl;
	if (impl.Ops == nullptr)
	{
		return;
	}
	const uint32 published = impl.PublishedSinceTake;
	impl.PublishReported(Render);
	impl.ReleasePending();
	if (!impl.bRefusingAdmit)
	{
		if (SBatch* const batch = impl.Issue(Context.bDeterministic); batch != nullptr && Context.bDeterministic)
		{
			impl.WaitForReport(*batch);
			impl.PublishReported(Render);
		}
	}
#if FRT_WITH_DEV_TOOLS
	impl.WatchUnadmitted();
#endif
	impl.EnsureChecker(Render);
	if (impl.PublishedSinceTake != published)
	{
		Render.FlushBarriers();
	}
}

uint64 CGpuTexturePool::Trim (uint64 /*BytesToFree*/, assets::ETrimReason /*Reason*/)
{
	// Eviction is the manager's (decision 49): its step 8 evicts this pool's Cached slots while it is over budget, and
	// CEngineAccess::TrimPool is the dev seam. The pool reaches neither walk, so it frees nothing on its own.
	return 0u;
}

bool CGpuTexturePool::IsIdle () const
{
	// Nothing queued, being written, or reported and not yet published.
	return Impl->Queue.empty() && Impl->Batches.empty();
}

void CGpuTexturePool::Admit (
	assets::HAsset Owner,
	assets::SIssueOrder Order,
	const STexture& Desc,
	std::span<const assets::SCookedTextureMip> Mips,
	std::vector<assets::SAssetHeapBlock>&& Bulk)
{
	SImpl& impl = *Impl;
	if (impl.bRefusingAdmit || impl.Ops == nullptr || !Owner.IsValid())
	{
		// Detaching (decision 16), or no device side: nothing is queued and the blocks go now.
		std::vector<assets::SAssetHeapBlock>().swap(Bulk);
		return;
	}
	auto owned = std::make_unique<SJob>();
	SJob* const job = owned.get();
	job->Owner = Owner;
	job->Desc = Desc;
	job->Mips.assign(Mips.begin(), Mips.end());
	job->Bulk = std::move(Bulk);
	for (const assets::SAssetHeapBlock& block : job->Bulk)
	{
		job->BulkBytes += block.GetSize();
	}
	job->Order = Order;
	job->AdmitSequence = ++impl.NextAdmit;
	const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
	const FStringView name = table != nullptr ? table->GetDebugName(Owner) : FStringView();
	const uint64 id = table != nullptr && table->IsLive(Owner) ? table->GetId64(Owner).Value : KeyOf(Owner);
	job->Name = !name.IsEmpty() ? FString(name) : FString::Format("texture {:016x}", id);
	impl.Jobs.push_back(std::move(owned));
	impl.StagingBytes += job->BulkBytes;
	impl.Stats.PeakStagingBytes = std::max(impl.Stats.PeakStagingBytes, impl.StagingBytes);

	auto [it, bNew] = impl.Entries.try_emplace(KeyOf(Owner));
	SEntry& entry = it->second;
	if (bNew)
	{
		entry.Id = id;
	}
	impl.ClaimedIds.insert(entry.Id);
	impl.Stats.Claimed = static_cast<uint32>(impl.ClaimedIds.size());

	if (entry.Current == nullptr)
	{
		entry.Current = job;
		entry.bCopyLost = false;
	}
	else
	{
		// Decision 19: a replacement, whatever the state of the owner's texture (published, on its way, or failed). That
		// texture stays the owner's until the replacement publishes, so a reload's shadow never swapped in (CancelReplacement)
		// leaves the owner the texture its payload describes. Only a shadow admits for an owner that has a texture: the
		// owner's own load admits once, after any Remove. A replacement still pending is superseded: the newer one wins.
		if (entry.Replacement != nullptr)
		{
			impl.Uncharge(entry, *entry.Replacement);
			impl.DropJob(entry.Replacement);
			// The dropped one was the copy of the payload the owner holds now (its shadow swapped in): if this one is cancelled
			// unswapped, the owner shows the texture before it (IsCopyCurrent).
			job->bSupersedes = true;
		}
		entry.Replacement = job;
		// Issued once its payload took the owner's slot (AwaitsSwap), so a shadow freed unswapped always finds it to cancel.
		job->bAwaitsSwap = table != nullptr && table->IsLive(Owner);
		job->AdmittedContentVersion = job->bAwaitsSwap ? table->GetContentVersion(Owner) : 0u;
	}
	entry.Charge += Desc.FootprintBytes;
	impl.ResidentBytes += Desc.FootprintBytes;
	impl.QueueJob(job);
}

void CGpuTexturePool::Remove (assets::HAsset Owner)
{
	SImpl& impl = *Impl;
	const auto it = impl.Entries.find(KeyOf(Owner));
	if (it == impl.Entries.end())
	{
		return;
	}
	SEntry entry = it->second;
	impl.Entries.erase(it);
	impl.ResidentBytes -= std::min(impl.ResidentBytes, entry.Charge);
	impl.DropJob(entry.Replacement);
	impl.DropJob(entry.Current);
}

void CGpuTexturePool::CancelReplacement (assets::HAsset Owner)
{
	SImpl& impl = *Impl;
	SEntry* const entry = impl.FindEntry(Owner);
	if (entry == nullptr || entry->Replacement == nullptr)
	{
		return;
	}
	SJob* const replacement = entry->Replacement;
	entry->Replacement = nullptr;
	entry->bCopyLost = entry->bCopyLost || replacement->bSupersedes;   // the pending copy it dropped is gone with it
	impl.Uncharge(*entry, *replacement);
	impl.DropJob(replacement);
}

bool CGpuTexturePool::IsCopyCurrent (assets::HAsset Owner) const
{
	// A replacement on its way is the owner's newest payload's (it is issued only after its swap, and a shadow freed unswapped
	// cancels its own); without one, the owner's texture is current unless its copy was lost. A write whose failure its batch
	// reported and the pool has not taken in yet (that happens in the next TickCpu or TickGpu) is lost already. An owner the
	// pool holds nothing for has no copy to retry.
	const SImpl& impl = *Impl;
	const SEntry* const entry = impl.FindEntry(Owner);
	if (entry == nullptr)
	{
		return true;
	}
	if (entry->Replacement != nullptr)
	{
		return !impl.HasUntakenFailure(entry->Replacement);
	}
	return !entry->bCopyLost && !impl.HasUntakenFailure(entry->Current);
}

assets::STexturePoolSlotState CGpuTexturePool::GetSlotState (assets::HAsset Owner) const
{
	assets::STexturePoolSlotState state;
	const SEntry* const entry = Impl->FindEntry(Owner);
	if (entry == nullptr)
	{
		return state;
	}
	for (const SJob* job : { entry->Current, entry->Replacement })
	{
		if (job == nullptr)
		{
			continue;
		}
		state.bQueued = state.bQueued || job->State == EJobState::Queued;
		state.bWritten = state.bWritten || job->State == EJobState::Writing || job->State == EJobState::Written;
	}
	state.bPublished = entry->Current != nullptr && entry->Current->State == EJobState::Published;
	state.bFailed = entry->Current != nullptr && entry->Current->State == EJobState::Failed;
	state.Srv = GetSrv(Owner);
	state.Bytes = entry->Charge;
	return state;
}

assets::STexturePoolStats CGpuTexturePool::GetStats () const
{
	const SImpl& impl = *Impl;
	assets::STexturePoolStats stats = impl.Stats;
	stats.ResidentCount = 0u;
	stats.ResidentBytes = 0u;
	stats.PendingCount = 0u;
	for (const auto& [key, entry] : impl.Entries)
	{
		if (entry.Current != nullptr && entry.Current->State == EJobState::Published)
		{
			++stats.ResidentCount;
			stats.ResidentBytes += entry.Current->Desc.FootprintBytes;
		}
		for (const SJob* job : { entry.Current, entry.Replacement })
		{
			if (job != nullptr && job->State != EJobState::Published && job->State != EJobState::Failed)
			{
				++stats.PendingCount;
			}
		}
	}
	stats.StagingBytes = impl.StagingBytes;
	return stats;
}

uint32 CGpuTexturePool::GetSrv (assets::HAsset Owner) const
{
	const SEntry* const entry = Owner.IsValid() ? Impl->FindEntry(Owner) : nullptr;
#if FRT_WITH_DEV_TOOLS
	if (entry == nullptr && Owner.IsValid())
	{
		// A texture never admitted: GetSrv is all the pool sees of it. Its slot Failed answers the checker (decision 18); the
		// pool notes what it needs for that (the checker asked for, a loading owner watched), so this read records.
		return Impl->AnswerUnadmitted(Owner);
	}
#endif
	if (entry == nullptr || entry->Current == nullptr)
	{
		return rhi::InvalidDescriptorIndex;
	}
	if (entry->Current->State == EJobState::Published)
	{
		return entry->Current->Gpu.Srv;
	}
#if FRT_WITH_DEV_TOOLS
	if (entry->Current->State == EJobState::Failed && HasGpu(Impl->Checker))
	{
		return Impl->Checker.Srv;
	}
#endif
	return rhi::InvalidDescriptorIndex;
}

DirectX::XMFLOAT4 CGpuTexturePool::GetAverageColor (assets::HAsset Owner) const
{
	const SEntry* const entry = Owner.IsValid() ? Impl->FindEntry(Owner) : nullptr;
	if (entry == nullptr || entry->Current == nullptr || entry->Current->State != EJobState::Published)
	{
		return { 1.0f, 1.0f, 1.0f, 1.0f };
	}
	const float* const mean = entry->Current->Desc.MeanColor;
	return { mean[0], mean[1], mean[2], mean[3] };
}

uint64 CGpuTexturePool::GetResidencyEpoch () const
{
	return Impl->Epoch;
}

uint32 CGpuTexturePool::TakePublishedCount ()
{
	return std::exchange(Impl->PublishedSinceTake, 0u);
}

bool CGpuTexturePool::DrainForDetach (double TimeoutSeconds)
{
	SImpl& impl = *Impl;
	impl.bRefusingAdmit = true;
	if (impl.Ops == nullptr)
	{
		return impl.Batches.empty();
	}
	impl.DropQueue();
	const auto deadline = std::chrono::steady_clock::now()
		+ std::chrono::duration_cast<std::chrono::steady_clock::duration>(
			std::chrono::duration<double>(std::max(TimeoutSeconds, 0.0)));
	for (;;)
	{
		impl.DropReportedBatches();
		impl.DropQueue();   // what a cancel put back
		if (impl.Batches.empty())
		{
			break;
		}
		std::unique_lock lock(impl.Shared->Mutex);
		const bool bAny = impl.Shared->Reported.wait_until(lock, deadline, [&impl]
		{
			return std::any_of(impl.Batches.begin(), impl.Batches.end(), [] (const std::unique_ptr<SBatch>& Batch)
			{
				return !Batch->bProcessed && Batch->ReportedCount == Batch->Statuses.size();
			});
		});
		if (!bAny)
		{
			break;
		}
	}
	if (!impl.Batches.empty())
	{
		log::Warning(
			log::Assets, "the GpuTextures pool's detach waited {} s: {} GPU batch(es) still in flight", TimeoutSeconds,
			impl.Batches.size());
	}
	return impl.Batches.empty();
}

void CGpuTexturePool::ReleaseAll ()
{
	SImpl& impl = *Impl;
	if (impl.Ops == nullptr)
	{
		return;
	}
	// Batches reported since the drain (a TickCpu during the detach's pump may have taken them in) leave first, their textures
	// unpublished. Every job but those a batch still in flight writes into goes now; those stay for their batch (a detach
	// that timed out), each marked dropped, so its late report only destroys it: it never publishes, fails or re-queues
	// against an entry that is gone, nor touches an entry admitted later under the same owner. Until the pool is destroyed
	// (LeakInFlight), a later tick then releases their resources once the batch reports.
	impl.DropReportedBatches();
	std::unordered_set<const SJob*> inFlight;
	for (const std::unique_ptr<SBatch>& batch : impl.Batches)
	{
		for (SJob* const job : batch->Jobs)
		{
			if (job != nullptr)
			{
				job->bDropped = true;
				inFlight.insert(job);
			}
		}
	}
	std::vector<SJob*> jobs;
	for (const std::unique_ptr<SJob>& job : impl.Jobs)
	{
		if (!inFlight.contains(job.get()))
		{
			jobs.push_back(job.get());
		}
	}
	impl.Queue.clear();
	for (SJob* const job : jobs)
	{
		impl.DestroyJob(job);
	}
	impl.Entries.clear();
	impl.ResidentBytes = 0u;
	if (HasGpu(impl.Checker))
	{
		impl.PendingReleases.push_back(impl.Checker);
		impl.Checker = STextureGpu {};
	}
	impl.bNeedChecker = false;
#if FRT_WITH_DEV_TOOLS
	impl.Unadmitted.clear();
#endif
	impl.ReleasePending();
	++impl.Epoch;
}

#if FRT_WITH_DEV_TOOLS
void CGpuTexturePool::SetBudgetBytesForTest (uint64 Bytes)
{
	Impl->BudgetOverride = Bytes;
}

// Dev test seam, declared by its test (GpuTexturePool.h is an S0 header): the deterministic tick's wait for one batch's
// report gives up after Seconds instead of decision 9's 30 s, for every pool, until set back. Returns the bound it replaced.
FRT_CORE_API double SetDeterministicBatchTimeoutForTest (double Seconds)
{
	return std::exchange(GDeterministicBatchTimeoutSeconds, Seconds);
}

// Decision 46: the published texture read back through an nvrhi staging texture (CNvrhiTextureDeviceOps::ReadBack); a fake
// device side (Core-Test) reads back nothing.
bool CGpuTexturePool::ReadBackTight (assets::HAsset Owner, std::vector<uint8>& Out)
{
	Out.clear();
	const SImpl& impl = *Impl;
	const SEntry* const entry = Owner.IsValid() ? impl.FindEntry(Owner) : nullptr;
	if (entry == nullptr || entry->Current == nullptr || entry->Current->State != EJobState::Published
		|| impl.NvrhiOps == nullptr)
	{
		return false;
	}
	return impl.NvrhiOps->ReadBack(entry->Current->Gpu, Out);
}
#endif
}
