#pragma once

#include <DirectXMath.h>

#include <memory>
#include <span>
#include <vector>

#include "BuildConfig.h"
#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetSpan.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "Containers/String.h"
#include "Graphics/Render/GraphicsCoreTypes.h"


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

namespace nvrhi
{
class IBuffer;
}

namespace nvrhi::rt
{
class IAccelStruct;
}


namespace frt::graphics
{
// The three streams of a mesh's GPU data (the dev readback's choice, decision 47).
enum class EGeometryStream : uint8
{
	Vertices,     // the raster vertex buffer: graphics::SVertex records
	Indices,      // uint32, section-local
	RtVertices,   // the RT records (assets::SRtVertexBytes each)
};

// What IGeometryDeviceOps::Create makes (decision 24): three buffers in COMMON, each at exactly its stream's byte size (placed
// memory is not zeroed: the writes cover every byte, decision 28), with today's views and usages.
struct SGeometryCreateDesc
{
	uint64 VertexBytes = 0u;     // the raster vertex buffer: a vertex buffer, no view
	uint64 IndexBytes = 0u;      // the index buffer: a raw SRV, an index buffer, a BLAS build input
	uint64 RtVertexBytes = 0u;   // the RT vertex buffer: a raw SRV, a BLAS build input
	FStringView DebugName;       // the mesh's mount path or transient name
};

/**
 * One mesh's buffers on the device side: the device ops' own index, the raw SRVs' bindless indices, the native resources for
 * I/O (what SIoRead::NativeResource takes, by EGeometryStream) and the nvrhi buffers the GPU scene draws and builds with
 * (non-owning; the device ops own them). Over a fake device the nvrhi buffers are null. A failed Create gives Index ~0u.
 */
struct SGeometryGpu
{
	uint32 Index = ~0u;
	uint32 IndexSrv = ~0u;
	uint32 RtVertexSrv = ~0u;
	void* NativeForIo[3] = { nullptr, nullptr, nullptr };
	nvrhi::IBuffer* Buffers[3] = { nullptr, nullptr, nullptr };

	[[nodiscard]] bool IsValid () const noexcept { return Index != ~0u; }
};

// What IGeometryDeviceOps::BuildBlas builds (decision 30): one geometry per section, in section order, over Geometry's index
// and RT vertex buffers; a section opaque unless its material is not (OpaqueSections[s]: 1 opaque, 0 not).
struct SBlasBuildDesc
{
	SGeometryGpu Geometry;
	std::span<const SMeshSection> Sections;
	std::span<const uint8> OpaqueSections;
	FStringView DebugName;
};

// One BLAS on the device side: the device ops' own index, its allocated bytes (getAccelStructMemoryRequirements) and the
// nvrhi structure the TLAS instances name (null over a fake device). A failed build gives Index ~0u.
struct SBlasGpu
{
	uint32 Index = ~0u;
	uint64 Bytes = 0u;
	nvrhi::rt::IAccelStruct* AccelStruct = nullptr;

	[[nodiscard]] bool IsValid () const noexcept { return Index != ~0u; }
};

/**
 * The pool's device side (decision 24), in FRT types and non-owning nvrhi pointers only, so Core-Test proves the pool over a
 * fake (Core-Test/Graphics/FakeGeometryDevice.h) without a GPU. The nvrhi implementation lives in GpuGeometryPool.cpp and
 * takes its allocator from the device (CDevice::CreateHeapAllocator("GpuGeometry"), decision 28). Main thread, inside the GPU
 * tick (CRenderContext is the frame's).
 */
class IGeometryDeviceOps
{
public:
	virtual ~IGeometryDeviceOps () = default;
	// The three buffers, placed from the device's geometry allocator, in COMMON, with their views and native resources
	// (IGpuBackend::GetNativeBufferForIo): the one creation point of asset buffers.
	[[nodiscard]] virtual SGeometryGpu Create (const SGeometryCreateDesc& Desc) = 0;
	// The external wait on Fence (appended to Render's ExternalWaits) and the three transitions to today's final states
	// (RT vertices ShaderResource, vertices VertexBuffer, indices ShaderResource | IndexBuffer) through Render's CBarrierBatch,
	// as one operation: one is never done without the other.
	virtual void Publish (const SGeometryGpu& Geometry, const platform::SNativeFence& Fence, CRenderContext& Render) = 0;
	// CDevice::Destroy of the three buffers: their objects, bindless slots and heap ranges retire with the frame's fence.
	virtual void Release (const SGeometryGpu& Geometry) = 0;
	// The build (today's flags: PreferFastTrace | AllowCompaction), a new object per build, with its compacted-size query
	// written by the build itself and copied to a readback, as today's BuildBlas does.
	[[nodiscard]] virtual SBlasGpu BuildBlas (const SBlasBuildDesc& Desc, CRenderContext& Render) = 0;
	// The compaction's request: the compacted size Blas's query read back, readable once the frame that recorded its build
	// is done (request frame + rhi::MaxFramesInFlight + 1, decision 30); 0 when the query gave none.
	[[nodiscard]] virtual uint64 RequestCompaction (const SBlasGpu& Blas) = 0;
	// A structure of exactly CompactedBytes, compacted from Blas (which the ops then release through DeferRelease).
	[[nodiscard]] virtual SBlasGpu Compact (const SBlasGpu& Blas, uint64 CompactedBytes, CRenderContext& Render) = 0;
	// DeferRelease of the structure, its query and its readback.
	virtual void ReleaseBlas (const SBlasGpu& Blas) = 0;
};

/**
 * The published version of a mesh (decision 33): its buffers, their SRVs, the ContentVersion of the payload its bytes were
 * admitted from (the owner slot's while that payload was the slot's: a version written again after a replacement's write
 * failed keeps its own, not the slot's newer one; cross-piece finding G3-5), and TAssetSpan copies of that version's
 * sections and CPU streams and its bounds, which keep its blocks alive
 * until the buffers are released. The GPU scene's EnsureModel, the BLAS, the geometry table, the stats and the emissive
 * extraction read only these, never the live payload, so a mesh whose payload swapped is drawn consistently from its old
 * version until the new one publishes.
 */
struct SGeometryBuffers
{
	SGeometryGpu Gpu;
	uint32 ContentVersion = 0u;
	assets::TAssetSpan<SMeshSection> Sections;
	assets::TAssetSpan<SVertex> Vertices;
	assets::TAssetSpan<uint32> Indices;
	DirectX::XMFLOAT3 BoundsMin = { 0.0f, 0.0f, 0.0f };
	DirectX::XMFLOAT3 BoundsMax = { 0.0f, 0.0f, 0.0f };
};

// What EnsureBlas keys a model's BLAS by (decision 30; M9b decision 15): its mesh (whose published version gives the
// sections and buffers) and the opacity of each section under the model's materials, with its signature (a hash of those
// flags, which finds the record; the flags confirm it).
struct SBlasInputs
{
	assets::HAsset Mesh;
	std::span<const uint8> OpaqueSections;   // per section of the mesh's published version: 1 opaque, 0 not
	uint64 OpacitySignature = 0u;
	FStringView DebugName;                   // the model's name, for the build and its failure line (a new record's first asker's)
};

// A BLAS record's entry (M9b decision 15): what the TLAS instances of every model that names the record name, and what it was
// built from - one record per (mesh, published version, per-section opacity), shared by those models.
struct SBlasEntry
{
	SBlasGpu Gpu;                        // invalid until ServeBlasQueue built it, or when its build failed
	assets::HAsset Mesh;                 // its mesh owner: Remove(mesh) releases it, whatever models name it
	uint32 MeshContentVersion = 0u;      // of the published version it is keyed by
	uint64 OpacitySignature = 0u;        // the signature it was found by (its first asker's)
	uint64 RequestFrame = 0u;            // the frame its build was recorded in (compaction once, at + MaxFramesInFlight + 1)
	bool bCompacted = false;
	bool bCompactionQueried = false;
};

/**
 * The GpuGeometry pool (AssetManager-Design §8.5-§8.7, §8.9, §9.1; M9a decisions 22-28, 30, 33, 44, 46; pieces S0b, R9a and
 * R9b): the renderer's residency pool of mesh buffers and BLASes, keyed by owner HAsset. The mesh type admits each finalized
 * mesh's CPU streams (Admit: no GPU object); the GPU scene adds a GPU use of a model's mesh at its first draw (AddGpuUse,
 * one per mesh per model entry, decision 25); the GPU tick (CEngineAccess::TickGpu, after GpuTextures) creates the newly
 * used meshes' buffers in use order through IGeometryDeviceOps::Create, has the I/O dispatcher write their streams from the
 * resident CPU blocks (CIoDispatcher::IssueGpuWrites: one batch a tick, one group a mesh, each stream split into writes of at
 * most the backend's GetMaxReadBytes covering [0, size) exactly, never a zero-size write), waits on the CPU until the backend
 * reports the batch (30 s, decision 26: past it one `[assets] error: GPU geometry writes not reported after 30 s` line and
 * ReportTimeouts + 1) and publishes in use order, all in the same tick; then EnsureModel asks for the model's BLAS record
 * over the published version (EnsureBlas: one record per mesh, version and per-section opacity, shared by the models that
 * ask for it, M9b decision 15; queued, never built there) and ServeBlasQueue, the one build site, builds the queue right
 * after (at most [Assets] BlasBuildsPerFrame records an Update, 16 by default, 0 unlimited, the rest first in the next, M9b
 * decision 16; today's flags, compaction at the record's build frame + 3, committed, decision 30): a model whose BLAS waits
 * or failed is drawn in raster and is an inactive TLAS instance meanwhile (M9b decision 17). A mesh's RT stream is its
 * flag's (SGeometryStreams::bHasRtStream, M9b decision 18), never inferred from its CPU copy. A use
 * count that reaches zero (the GPU scene's 600-Update rule, or 1 Update under budget pressure) releases nothing (M9b
 * decision 4): the published buffers stay, charged ("kept"), and a new use re-uses them with no write. The pool's LRU (M9b
 * decision 5) releases kept buffers only under budget pressure - in TickCpu while the pool is over budget, before the
 * manager's walk over Cached mesh slots, and in Trim up to the bytes asked - least recently used first through EvictsBefore
 * (Assets/Runtime/EvictionOrder.h), the slot staying Ready with its CPU streams, which the next use writes again. Remove, a
 * replacement's Admit over a kept version (M9b decision 8) and the detach release kept buffers too; every release goes
 * through CDevice::Destroy at the next GPU tick. Owned by CGpuScene; registered, attached and installed by
 * CRenderer::AttachAssets after the GpuTextures pool. Main thread.
 *
 * Unknown owners (a stale scene entry after Remove, a transient freed with its world): AddGpuUse, RemoveGpuUse, ReleaseBlas
 * and GetBuffers of an owner the pool does not hold, or holds under another generation, do nothing (null). An empty mesh is
 * admitted and never written: no buffer, no BLAS, GetBuffers null.
 *
 * S0b declares it; R9a implements it (GpuGeometryPool.cpp), its state behind one pointer.
 */
class FRT_CORE_API CGpuGeometryPool final : public assets::IGeometryPool
{
public:
	CGpuGeometryPool ();
	~CGpuGeometryPool () override;
	CGpuGeometryPool (const CGpuGeometryPool&) = delete;
	CGpuGeometryPool& operator= (const CGpuGeometryPool&) = delete;

	// The renderer's device side: the nvrhi device ops over Device and Backend, with the device's geometry allocator
	// (CGpuScene::Initialize).
	void Initialize (rhi::CDevice& Device, rhi::IGpuBackend& Backend);
	// Another device side (Core-Test's fake, in every configuration): DeviceOps outlives the pool's use of it.
	void Initialize (IGeometryDeviceOps& DeviceOps);
	// The manager's dispatcher and GPU settings (its budget: assets::ComputeGpuPoolBudgets' Geometry), at
	// CRenderer::AttachAssets once the pool is registered.
	void Attach (assets::CIoDispatcher& Dispatcher, const assets::SGpuResidencyDesc& Desc);
	// Releases every buffer and BLAS and forgets every mesh; Initialize again before any other use.
	void Shutdown ();

	// ---- assets::IResidencyPool ----
	[[nodiscard]] FStringLiteral GetName () const override;   // "GpuGeometry"
	[[nodiscard]] uint64 GetBudgetBytes () const override;
	[[nodiscard]] uint64 GetResidentBytes () const override;
	void TickCpu (const assets::SResidencyContext& Context) override;
	void TickGpu (const assets::SResidencyContext& Context, CRenderContext& Render) override;
	uint64 Trim (uint64 BytesToFree, assets::ETrimReason Reason) override;
	// No used mesh waits to be issued, no batch is in flight and the BLAS queue is empty (M9b decision 18): it holds no record
	// ServeBlasQueue would build (one whose mesh's version went, or whose mesh has no GPU use, is dropped unbuilt: no work), so
	// records BlasBuildsPerFrame left for a later Update hold the idle until built (the capture gate waits for them). A failed
	// build is settled, and a pending compaction is not work (decision 26). Nothing counts drawn models: a hidden model asks
	// for nothing.
	[[nodiscard]] bool IsIdle () const override;
	// False from a failed write of Owner's version (from its batch's report on, before a tick takes it in), or the cancel of
	// a replacement that had superseded its pending one, until another replacement is admitted (true while that one is on
	// its way, and from its publication on). M9a amendment G4: the reload cutoff then lets a reload of the same bytes retry
	// the upload.
	[[nodiscard]] bool IsCopyCurrent (assets::HAsset Owner) const override;

	// ---- assets::IGeometryPool ----
	void Admit (assets::HAsset Owner, assets::SIssueOrder Order, const assets::SGeometryStreams& Streams) override;
	void Remove (assets::HAsset Owner) override;
	void CancelReplacement (assets::HAsset Owner) override;
	[[nodiscard]] assets::SGeometryPoolSlotState GetSlotState (assets::HAsset Owner) const override;
	[[nodiscard]] assets::SGeometryPoolStats GetStats () const override;

	// A GPU use of Mesh (one per mesh per model entry; first-use order is the write order): its buffers are made and written
	// at the next GPU tick. An unknown owner: nothing.
	void AddGpuUse (assets::HAsset Mesh);
	// Drops one use; at zero the mesh is kept (M9b decision 4): its published buffers stay, charged, with the pool's TickSerial
	// now as its kept tick (a version being written is kept once it publishes; a queued one is unqueued), until the LRU
	// releases them under budget pressure or a new use re-uses them. It never releases. An unknown owner: nothing.
	void RemoveGpuUse (assets::HAsset Mesh);
	// Mesh's published version (decision 33), valid until the pool's next tick or a call that changes Mesh; null when it is
	// not published, empty, failed or unknown.
	[[nodiscard]] const SGeometryBuffers* GetBuffers (assets::HAsset Mesh) const;
	// Model's BLAS record for Inputs (M9b decisions 15, 16): never builds. The record of Inputs' mesh, that mesh's published
	// version (its PublishSerial) and the per-section opaque bytes - found by the opacity signature, confirmed by the bytes,
	// shared with every model that asks for that key - or a new one, unbuilt, at the BLAS queue's tail (so is a record serving
	// dropped unbuilt while its mesh had no GPU use, asked for again); Model names it from now on, and the record it named
	// before (another key) goes at once with its last model. Its entry once built (by ServeBlasQueue), else null: queued,
	// failed (settled: never built again for its key), or no published buffers with an RT stream (the version's
	// bHasRtStream, M9b decision 18; then Model names none). The GPU scene draws a model whose mesh is published and whose
	// answer is null in raster, an inactive TLAS instance (M9b decision 17).
	const SBlasEntry* EnsureBlas (assets::HAsset Model, const SBlasInputs& Inputs, CRenderContext& Render);
	// Model names no BLAS record any more (the GPU scene's 600-Update rule, or a model whose mesh changed); the record goes
	// with its last model (queued: out of the queue; built: its BLAS released at the next tick). An unknown model: nothing.
	void ReleaseBlas (assets::HAsset Model);
	// The one BLAS build site (M9b decision 16): builds the BLAS queue's records from its head, first in first out, while this
	// call's builds are under SGpuResidencyDesc::BlasBuildsPerFrame as Attach gave it (0: unlimited); what is left goes first
	// at the next call, in order. The count is the call's own (every build tried counts, a failed one too). A record whose
	// model released it, whose mesh's buffers went or whose PublishSerial is no longer its mesh's published version leaves
	// the queue unbuilt and counts nothing, as does one whose mesh has no GPU use (decision 6). A build by a later call than
	// the first after its record joined the queue waited, and counts in GetStats().BlasDeferred (decision 34). CGpuScene::Update
	// calls it once per Update, right after its EnsureModel loop, so a BLAS built this Update is in this Update's TLAS.
	// Compactions are not builds. Returns this call's builds that waited and succeeded (its BlasDeferred increments): 0 at
	// BlasBuildsPerFrame 0, for a build in the first call after its record joined the queue and for a failed build. The GPU
	// scene reports them (CGpuScene::HasDeferredBlasLanded), so the renderer restarts the path-traced histories that
	// gathered light while their models had no BLAS (M9b decision 43 item 6, K2F).
	uint32 ServeBlasQueue (CRenderContext& Render);
	// Model's BLAS as the pool holds it now (M9b decision 16): the entry of the record Model names when that record is built,
	// else null (none, queued, failed, or an unknown model). Reads only: the GPU scene's refresh after ServeBlasQueue.
	[[nodiscard]] const SBlasEntry* FindBlas (assets::HAsset Model) const;
	// Now: the BLAS records whose structure was compacted (UpdateCompaction ran for it), one per record whatever its model
	// count (M9b decision 15): the GPU scene's SSceneStats::BlasCompacted, beside the pool's BlasBytes.
	[[nodiscard]] uint32 CountCompactedBlases () const;
	// The compactions that are due (request frame + MaxFramesInFlight + 1), in use order.
	void UpdateCompaction (CRenderContext& Render);
	// The publications since the last call (a tick that published anything dirties the geometry table).
	[[nodiscard]] uint32 TakePublishedCount ();
	// Detach (M8 decision 16's order): drops queued writes and the BLAS queue (its records go unbuilt, their models naming none:
	// M9b decision 18), waits for issued batches (at most TimeoutSeconds) and refuses Admit until the pool is unregistered.
	// True when nothing is left in flight.
	bool DrainForDetach (double TimeoutSeconds);
	// Releases every buffer and BLAS through Destroy or DeferRelease (after DrainForDetach).
	void ReleaseAll ();

#if FRT_WITH_DEV_TOOLS
	// Mesh's published Stream read back from the GPU, its logical bytes only (decision 47's readback). Between frames only, once
	// the frame whose list carried the publication's transitions has run (it starts its own list from the buffer's tracked
	// state, ahead of the GPU's until then: called inside that frame, a debug-layer error). False when it is not published or
	// the readback failed.
	bool ReadBack (assets::HAsset Mesh, EGeometryStream Stream, std::vector<uint8>& Out);
	// Tests: Seconds replaces decision 26's 30-second bound on a batch's report; 0 restores it.
	void SetReportTimeoutForTest (double Seconds);
	// The smoke's geometry budget pressure (M9b decision 14), as CGpuTexturePool's seam: Bytes replaces the budget
	// (GetBudgetBytes answers it); 0 restores assets::ComputeGpuPoolBudgets' Geometry. Core-Test's pressure cases do without
	// it, so they run in Release too.
	void SetBudgetBytesForTest (uint64 Bytes);
#endif

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
